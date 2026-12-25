/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include <spa/pod/iter.h>
#include "voice-call-volume.h"

WP_DEFINE_LOCAL_LOG_TOPIC ("m-voice-call-volume")

/* Hardware speech has no host PCM. A disposable null sink lets desktop
 * controls adjust that path without opening a stream on the sound card. */
struct _CallVolume {
  WpNode *node;
  WpObjectManager *nodes;
  WpEventDispatcher *dispatcher;
  WpEventHook *hook;
  GCancellable *cancel;
  GSource *settle;
  GSource *remute;
  GSource *startup;
  CallVolumeChangedFunc changed;
  CallVolumeReadyFunc ready_changed;
  gpointer data;
  gchar *name;
  guint max_level;
  guint level;
  gboolean muted;
  gboolean ready;
  gboolean syncing;
  gboolean retried;
  gfloat target;
};

/* Pulse presents the cube root of the linear channel gain. Keep a positive
 * setting for level zero; zero sink volume means actual playback mute. */
static gfloat
gain_for_level (guint level, guint max_level)
{
  gdouble value = (level + 1.0) / (max_level + 1.0);
  return value * value * value;
}

static guint
level_for_gain (gfloat gain, guint max_level)
{
  guint lo = 0, hi = max_level;

  while (lo < hi) {
    guint mid = lo + (hi - lo) / 2;
    gdouble boundary = (mid + 1.5) / (max_level + 1.0);
    if (gain < boundary * boundary * boundary)
      hi = mid;
    else
      lo = mid + 1;
  }
  return lo;
}

static gboolean
read_props (CallVolume *self, gfloat *gain, gboolean *muted)
{
  g_autoptr (WpIterator) it = NULL;
  g_auto (GValue) val = G_VALUE_INIT;
  g_autoptr (WpSpaPod) volumes = NULL;
  gfloat channels[2];

  if (!wp_object_test_active_features (WP_OBJECT (self->node),
          WP_PIPEWIRE_OBJECT_FEATURE_PARAM_PROPS))
    return FALSE;
  it = wp_pipewire_object_enum_params_sync (
      WP_PIPEWIRE_OBJECT (self->node), "Props", NULL);
  if (!it || !wp_iterator_next (it, &val) ||
      !wp_spa_pod_get_object (g_value_get_boxed (&val), NULL,
          "mute", "b", muted, "channelVolumes", "P", &volumes, NULL) ||
      !volumes || spa_pod_copy_array (wp_spa_pod_get_spa_pod (volumes),
          SPA_TYPE_Float, channels, G_N_ELEMENTS (channels)) != 1 ||
      !isfinite (channels[0]) || channels[0] < 0)
    return FALSE;
  *gain = channels[0];
  return TRUE;
}

static void
write_props (CallVolume *self, gfloat gain)
{
  self->target = gain;
  wp_pipewire_object_set_param (WP_PIPEWIRE_OBJECT (self->node), "Props", 0,
      wp_spa_pod_new_object ("Spa:Pod:Object:Param:Props", "Props",
          "channelVolumes", "a", sizeof (float), SPA_TYPE_Float, 1, &gain,
          "mute", "b", self->muted, NULL));
}

static void
cancel_timer (GSource **timer)
{
  if (*timer) {
    g_source_destroy (*timer);
    g_clear_pointer (timer, g_source_unref);
  }
}

static void
report_ready (CallVolume *self, gboolean ready)
{
  cancel_timer (&self->startup);
  if (self->ready_changed)
    self->ready_changed (ready, self->data);
}

/* A factory's creating proxy is distinct from the registry proxy. The
 * former may stay bound when another client removes the published sink. */
static void
check_ready (CallVolume *self)
{
  g_autoptr (WpNode) node = NULL;
  const gchar *serial;

  if (!self->nodes || !self->ready || self->syncing)
    return;
  if (self->startup && !wp_object_manager_get_n_objects (self->nodes))
    return;
  serial = wp_pipewire_object_get_property (WP_PIPEWIRE_OBJECT (self->node),
      "object.serial");
  if (serial && wp_object_manager_get_n_objects (self->nodes) == 1)
    node = wp_object_manager_lookup (self->nodes, WP_TYPE_NODE,
        WP_CONSTRAINT_TYPE_PW_GLOBAL_PROPERTY, "object.serial", "=s", serial,
        NULL);
  if (!node || self->startup)
    report_ready (self, node != NULL);
}

static gboolean
startup_timeout (gpointer data)
{
  CallVolume *self = data;
  g_clear_pointer (&self->startup, g_source_unref);
  report_ready (self, FALSE);
  return G_SOURCE_REMOVE;
}

static void
on_nodes_installed (GObject *object, GAsyncResult *res, gpointer data)
{
  g_autoptr (GError) error = NULL;

  if (!wp_object_activate_finish (WP_OBJECT (object), res, &error))
    wp_warning_object (object, "Failed to watch call volume: %s", error->message);
}

void
call_volume_watch_ready (CallVolume *self, CallVolumeReadyFunc callback)
{
  g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (self->node));

  self->ready_changed = callback;
  if (!core) {
    report_ready (self, FALSE);
    return;
  }
  self->nodes = wp_object_manager_new (core);
  wp_object_manager_add_interest (self->nodes, WP_TYPE_NODE,
      WP_CONSTRAINT_TYPE_PW_GLOBAL_PROPERTY, "node.name", "=s", self->name,
      NULL);
  g_signal_connect_swapped (self->nodes, "objects-changed",
      G_CALLBACK (check_ready), self);
  wp_context_timeout_add (WP_CONTEXT (wp_core_get_main_context (core)),
      &self->startup, 1000, startup_timeout, self, NULL);
  wp_object_activate (WP_OBJECT (self->nodes),
      WP_OBJECT_MANAGER_FEATURE_INSTALLED, NULL, on_nodes_installed, NULL);
}

/* A volume-up key may unmute before it sets a positive volume. Keep the
 * modem silent at zero, but give the second property time to arrive before
 * correcting the mute icon. Never unmute on the client's behalf. */
static gboolean
restore_zero_mute (gpointer data)
{
  CallVolume *self = data;
  gfloat gain;
  gboolean muted;

  g_clear_pointer (&self->remute, g_source_unref);
  if (self->muted && read_props (self, &gain, &muted) && !muted && gain == 0)
    write_props (self, 0);
  return G_SOURCE_REMOVE;
}

static gboolean
apply_changes (gpointer data)
{
  CallVolume *self = data;
  gfloat gain;
  gboolean muted;
  guint level;

  g_clear_pointer (&self->settle, g_source_unref);
  if (!read_props (self, &gain, &muted))
    return G_SOURCE_REMOVE;

  /* A simultaneous startup change may have replaced the first echo in
   * the parameter cache. Reassert the verified hardware state once. */
  if (self->syncing) {
    if (!self->retried) {
      self->retried = TRUE;
      write_props (self, self->target);
    }
    return G_SOURCE_REMOVE;
  }

  level = level_for_gain (gain, self->max_level);
  if (!muted && gain == 0) {
    g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (self->node));
    if (core && !self->remute)
      wp_context_timeout_add (WP_CONTEXT (wp_core_get_main_context (core)),
          &self->remute, 250, restore_zero_mute, self, NULL);
    muted = TRUE;
  }
  if (level != self->level || muted != self->muted) {
    self->level = level;
    self->muted = muted;
    self->changed (level, muted, self->data);
  }
  return G_SOURCE_REMOVE;
}

static void
params_changed (WpNode *node, const gchar *id, CallVolume *self)
{
  g_autoptr (WpCore) core = NULL;
  gfloat gain;
  gboolean muted;

  if (!g_str_equal (id, "Props") || !read_props (self, &gain, &muted))
    return;
  if (self->syncing && gain == self->target && muted == self->muted) {
    /* Only startup needs an explicit echo. Later readbacks can coalesce
     * with a new user request, so compare the settled state instead. */
    self->syncing = FALSE;
    cancel_timer (&self->settle);
    check_ready (self);
    return;
  }
  if (gain > 0 || muted)
    cancel_timer (&self->remute);

  /* Clients can set volume and mute separately, in either order. */
  core = wp_object_get_core (WP_OBJECT (node));
  if (core && !self->settle)
    wp_context_timeout_add (WP_CONTEXT (wp_core_get_main_context (core)),
        &self->settle, 30, apply_changes, self, NULL);
}

void
call_volume_sync (CallVolume *self, guint level, gboolean muted)
{
  gboolean update;
  gboolean ignored;
  gfloat gain;

  if (!self || level > self->max_level)
    return;
  muted = !!muted;
  update = level != self->level || muted != self->muted;
  self->level = level;
  self->muted = muted;
  if (!update || !self->ready ||
      !wp_object_test_active_features (WP_OBJECT (self->node),
          WP_PIPEWIRE_OBJECT_FEATURE_PARAM_PROPS))
    return;

  /* Keep small desktop steps within a hardware interval. The cached mute
   * can predate an earlier write, so always publish the latest change. */
  cancel_timer (&self->settle);
  if (!read_props (self, &gain, &ignored) || gain == 0 ||
      level_for_gain (gain, self->max_level) != level)
    gain = gain_for_level (level, self->max_level);
  write_props (self, gain);
}

static void
activated (WpNode *node, GAsyncResult *res, CallVolume *self)
{
  if (wp_object_activate_finish (WP_OBJECT (node), res, NULL) && self->node) {
    gfloat gain;
    gboolean muted;
    gfloat target = gain_for_level (self->level, self->max_level);

    self->ready = TRUE;
    g_signal_connect (node, "params-changed", G_CALLBACK (params_changed), self);
    if (!read_props (self, &gain, &muted) || gain != target || muted != self->muted) {
      self->syncing = TRUE;
      write_props (self, target);
    } else
      check_ready (self);
  } else if (self->node)
    report_ready (self, FALSE);
  g_rc_box_release (self);
}

/* Override this default selection only. Neither write default.configured.*
 * nor change the user's saved device history. Removing the sink schedules
 * the ordinary rescan, including any selections made during the call. */
static void
select_sink (WpEvent *event, CallVolume *self)
{
  const GValue *available = wp_event_get_data (event, "available-streams");
  g_autoptr (GObject) source = wp_event_get_source (event);
  g_autoptr (WpObjectManager) streams = NULL;
  g_autoptr (WpStream) found = NULL;
  g_auto (GValue) selected = G_VALUE_INIT;
  g_auto (GValue) val = G_VALUE_INIT;
  g_autoptr (WpIterator) it = NULL;
  const gchar *serial;

  if (!self->node || !available || !G_VALUE_HOLDS (available, WP_TYPE_SPA_JSON) ||
      !wp_object_test_active_features (WP_OBJECT (self->node),
          WP_PIPEWIRE_OBJECT_FEATURE_INFO))
    return;
  serial = wp_pipewire_object_get_property (WP_PIPEWIRE_OBJECT (self->node),
      "object.serial");
  if (!serial || !source)
    return;
  g_signal_emit_by_name (source, "get-object-manager", "stream", &streams);
  if (!streams)
    return;
  it = wp_spa_json_new_iterator (g_value_get_boxed (available));
  for (; it && wp_iterator_next (it, &val); g_value_unset (&val)) {
    g_autoptr (WpStream) stream = NULL;
    gint id;

    if (!wp_spa_json_parse_int (g_value_get_boxed (&val), &id) || id < 0)
      continue;
    stream = wp_object_manager_lookup (streams, WP_TYPE_AUDIO_STREAM,
        WP_CONSTRAINT_TYPE_G_PROPERTY, "id", "=u", (guint) id, NULL);
    if (!stream || wp_stream_get_shape (stream) != WP_STREAM_SHAPE_SINK ||
        g_strcmp0 (wp_stream_object_get_property (stream, "node.name"), self->name))
      continue;
    if (found || g_strcmp0 (wp_stream_object_get_property (stream,
            "object.serial"), serial))
      return;
    found = g_steal_pointer (&stream);
  }
  if (found) {
    g_value_init (&selected, WP_TYPE_STREAM);
    g_value_set_object (&selected, found);
    wp_event_set_data (event, "selected-stream", &selected);
  }
}

static void
hook_destroyed (gpointer data, GClosure *closure)
{
  g_rc_box_release (data);
}

CallVolume *
call_volume_new (WpCore *core, guint max_level, guint level, gboolean muted,
    CallVolumeChangedFunc changed, gpointer data)
{
  const gchar *before[] = { "default-streams/apply-default-stream", NULL };
  const gchar *after[] = { "default-streams/find-best-default-stream", NULL };
  CallVolume *self;

  if (!core || !wp_object_test_active_features (WP_OBJECT (core),
          WP_CORE_FEATURE_CONNECTED) || !max_level || level > max_level ||
      !changed)
    return NULL;

  self = g_rc_box_new0 (CallVolume);
  self->name = g_strdup_printf ("voice-call-volume.%08x", g_random_int ());
  self->max_level = max_level;
  self->level = level;
  self->muted = !!muted;
  self->changed = changed;
  self->data = data;
  self->node = wp_node_new_from_factory (core, "adapter", wp_properties_new (
      "factory.name", "support.null-audio-sink",
      "node.name", self->name,
      "node.description", "Voice Call",
      "node.virtual", "true",
      "media.class", "Audio/Sink",
      "audio.channels", "1",
      "audio.position", "[ MONO ]",
      "state.restore-props", "false",
      "state.restore-target", "false",
      NULL));
  if (!self->node) {
    call_volume_free (self);
    return NULL;
  }

  self->dispatcher = wp_event_dispatcher_get_instance (core);
  self->hook = wp_simple_event_hook_new ("default-streams/select-call-volume",
      before, after, g_cclosure_new (G_CALLBACK (select_sink),
          g_rc_box_acquire (self), hook_destroyed));
  wp_interest_event_hook_add_interest (WP_INTEREST_EVENT_HOOK (self->hook),
      WP_CONSTRAINT_TYPE_PW_PROPERTY, "event.type", "=s", "select-default-stream",
      WP_CONSTRAINT_TYPE_PW_PROPERTY, "default-stream.type", "=s", "audio.sink",
      NULL);
  wp_event_dispatcher_register_hook (self->dispatcher, self->hook);
  self->cancel = g_cancellable_new ();
  wp_object_activate (WP_OBJECT (self->node),
      WP_PIPEWIRE_OBJECT_FEATURES_MINIMAL | WP_PIPEWIRE_OBJECT_FEATURE_PARAM_PROPS,
      self->cancel, (GAsyncReadyCallback) activated, g_rc_box_acquire (self));
  return self;
}

void
call_volume_free (CallVolume *self)
{
  if (!self)
    return;
  cancel_timer (&self->settle);
  cancel_timer (&self->remute);
  cancel_timer (&self->startup);
  if (self->nodes) {
    g_signal_handlers_disconnect_by_data (self->nodes, self);
    g_clear_object (&self->nodes);
  }
  if (self->hook) {
    wp_event_dispatcher_unregister_hook (self->dispatcher, self->hook);
    g_clear_object (&self->hook);
  }
  g_clear_object (&self->dispatcher);
  if (self->node)
    g_signal_handlers_disconnect_by_data (self->node, self);
  g_clear_object (&self->node);
  g_cancellable_cancel (self->cancel);
  g_clear_object (&self->cancel);
  g_free (self->name);
  g_rc_box_release (self);
}
