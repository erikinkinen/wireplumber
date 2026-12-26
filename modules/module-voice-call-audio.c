/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#include <gio/gio.h>
#include <wp/wp.h>
#include "voice-call-policy.h"
#include "voice-call-ucm.h"
#include "voice-call-volume.h"
#include "call-audio-bus.h"
#include "dbus-connection-state.h"

WP_DEFINE_LOCAL_LOG_TOPIC ("m-voice-call-audio")

#define WP_TYPE_VOICE_CALL_AUDIO (wp_voice_call_audio_get_type ())
G_DECLARE_FINAL_TYPE (WpVoiceCallAudio, wp_voice_call_audio,
    WP, VOICE_CALL_AUDIO, WpPlugin)

enum {
  PROP_ZERO, PROP_DEVICE, PROP_DEVICE_ID, PROP_PROFILE, PROP_IP_LEVELS,
  PROP_IP_ACTIVE, PROP_IP_READY, PROP_IP_STEPS, PROP_IP_LEVEL, PROP_IP_MUTED,
  PROP_IP_CAPTURE, PROP_IP_SERIAL, PROP_IP_SPEAKER,
  PROP_IP_HEADSET, PROP_IP_ROUTE_AVAILABLE, N_PROPS
};
static GParamSpec *properties[N_PROPS];

struct _WpVoiceCallAudio {
  WpPlugin parent;
  WpPlugin *mm;
  WpPlugin *dbus;
  WpObjectManager *om;
  WpProperties *args;
  gboolean discover;
  guint device_id;
  const gchar *device;
  const gchar *profiles[WP_VOICE_CALL_N_ROUTES];
  WpVoiceCallMixerConfig config;
  CallVolume *volume;
  guint level;
  gboolean muted, volume_pending;
  CallVolume *ip_volume;
  GObject *communication;
  gboolean observed, used_in_call, pair_retired;
  CallPolicy ip;
  CallAudioRequest *ip_request;
  GSource *ip_switch;
  guint ip_serial;
  gboolean ip_verified, ip_speaker;
  gboolean ip_use_jack, ip_headset, ip_available;
  guint ip_steps, ip_level;
  gboolean ip_muted, ip_ready;
  CallAudioBus *bus;
  CallAudioRequest *pending;
  CallPolicy policy;
  GSource *timer;
  gint generation;
  gboolean running, reading_jack, closing, enabled, faulted;
  gboolean mute_unverified;
  GMutex io;
};

G_DEFINE_TYPE (WpVoiceCallAudio, wp_voice_call_audio, WP_TYPE_PLUGIN)

typedef enum {
  MIXER_READ,
  MIXER_JACK,
  MIXER_CLOSE,
  MIXER_OPEN,
  MIXER_PLAYBACK,
} MixerAction;

typedef struct {
  gint generation;
  MixerAction action;
  WpVoiceCallRoute target;
  WpVoiceCallMixerState state;
  gboolean muted;
  guint level;
} MixerJob;

static void check_now (WpVoiceCallAudio *self);
static void submit (WpVoiceCallAudio *self, MixerAction action);
static gboolean parse_config (WpVoiceCallAudio *self, GError **err);

static void
clear_volume (WpVoiceCallAudio *self)
{
  self->volume_pending = FALSE;
  g_clear_pointer (&self->volume, call_volume_free);
}

/* Collect slider motion while the worker is busy. Only the most recent
 * value is applied after verifying the route on the next policy tick. */
static void
volume_changed (guint level, gboolean muted, gpointer data)
{
  WpVoiceCallAudio *self = data;

  self->level = level;
  self->muted = muted;
  self->volume_pending = TRUE;
}

static void
sync_volume (WpVoiceCallAudio *self)
{
  WpVoiceCallMixerState *s = &self->policy.mixer;

  if (!s->max_level) {
    clear_volume (self);
  } else if (!self->volume) {
    g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (self));
    self->volume = call_volume_new (core, s->max_level, s->level,
        !s->playback, volume_changed, self);
  } else if (self->volume_pending) {
    submit (self, MIXER_PLAYBACK);
  } else {
    call_volume_sync (self->volume, s->level, !s->playback);
  }
}

static void
reply (WpVoiceCallAudio *self, const gchar *result)
{
  if (self->pending)
    call_audio_request_complete (g_steal_pointer (&self->pending), result);
}

static void
notify_profile (WpVoiceCallAudio *self)
{
  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_PROFILE]);
}

static gboolean
ip_capture (WpVoiceCallAudio *self)
{
  return self->ip.prefs &&
      (!self->ip.prefs->muted || self->ip.unmute_pending);
}

static const gchar *
ip_status (WpVoiceCallAudio *self)
{
  if (!self->ip_ready || !self->ip_verified || !self->ip.prefs)
    return NULL;
  if (self->ip_speaker)
    return self->ip.prefs->muted ? "active speaker=1 muted=1" :
        "active speaker=1 muted=0";
  return self->ip.prefs->muted ? "active speaker=0 muted=1" :
      "active speaker=0 muted=0";
}

/* Publish the confirmed earpiece, never the requested speaker setting.
 * Muting the microphone doesn't change the output route. */
static void
publish_handset (WpVoiceCallAudio *self)
{
  CallPolicy *p = &self->policy;
  gboolean active;

  if (self->ip.session)
    active = self->ip_ready && self->ip_verified && self->ip_available &&
        !self->ip_speaker && !self->ip_headset;
  else
    active = p->session && p->profile_known && p->mixer_known &&
        p->profile == WP_VOICE_CALL_ROUTE_EARPIECE &&
        p->mixer.route == p->profile && !p->mixer.headphone;
  call_audio_bus_set_handset (self->bus, active);
}

static void
ip_reply (WpVoiceCallAudio *self)
{
  if (self->ip_switch) {
    g_source_destroy (self->ip_switch);
    g_clear_pointer (&self->ip_switch, g_source_unref);
  }
  if (self->ip_request)
    call_audio_request_complete (g_steal_pointer (&self->ip_request),
        ip_status (self));
}

/* The link policy completes only the command that it actually verified.
 * A delayed graph callback must not grant permission after hold or reset. */
static void
ip_report (WpVoiceCallAudio *self, guint serial, gint capture)
{
  if (serial != self->ip_serial || !self->ip_ready || !self->ip.session ||
      !self->ip_available)
    return;

  self->ip_verified = capture == ip_capture (self);
  publish_handset (self);
  call_policy_confirm_capture (&self->ip, self->ip_verified && capture == 1);
  /* The old ports can disappear before the new profile is ready. */
  if (!self->ip_verified && self->ip_switch)
    return;
  ip_reply (self);
}

static void
update_ip_route (WpVoiceCallAudio *self)
{
  CallPolicy *p = &self->ip;
  gboolean available = !self->ip_use_jack || (p->mixer_known &&
      p->mixer.headphone == p->mixer.microphone);
  gboolean headset = available && self->ip_use_jack && p->mixer.headphone;
  gboolean speaker = available && !headset && p->prefs && p->prefs->speaker;
  gboolean speaker_changed = self->ip_speaker != speaker;
  gboolean headset_changed = self->ip_headset != headset;
  gboolean available_changed = self->ip_available != available;

  self->ip_verified = FALSE;
  self->ip_speaker = speaker;
  self->ip_headset = headset;
  self->ip_available = available;
  if (speaker_changed || headset_changed || available_changed || !p->session)
    publish_handset (self);
  self->ip_serial++;
  /* Retire links to the old route before requesting another profile. */
  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_IP_SERIAL]);
  if (speaker_changed)
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_IP_SPEAKER]);
  if (headset_changed)
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_IP_HEADSET]);
  if (available_changed)
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_IP_ROUTE_AVAILABLE]);
}

static void
ip_jack_changed (WpVoiceCallAudio *self, const WpVoiceCallMixerState *state)
{
  CallPolicy *p = &self->ip;

  if (!state) {
    /* A failed read revokes capture even if the same jack later returns. */
    if (!p->mixer_known && p->prefs->muted && !p->unmute_pending)
      return;
    p->mixer_known = FALSE;
    publish_handset (self);
    call_policy_reset (p);
  } else {
    if (p->mixer_known && state->headphone == p->mixer.headphone &&
        state->microphone == p->mixer.microphone)
      return;
    p->mixer = *state;
    p->mixer_known = TRUE;
    /* An incomplete jack report parks the card while the codec checks
     * the mic with capture powered down. Never resume on speaker. */
    p->prefs->speaker = FALSE;
    p->unmute_pending = FALSE;
  }
  self->ip_verified = FALSE;
  ip_reply (self);
  update_ip_route (self);
}

static gboolean
ip_switch_timeout (gpointer data)
{
  WpVoiceCallAudio *self = data;

  /* A missing route must never select the loudspeaker later. Keep the
   * user's microphone preference when reverting to the primary route. */
  g_clear_pointer (&self->ip_switch, g_source_unref);
  self->ip.prefs->speaker = FALSE;
  self->ip_verified = FALSE;
  ip_reply (self);
  update_ip_route (self);
  return G_SOURCE_REMOVE;
}

static void
reset (gpointer data)
{
  WpVoiceCallAudio *self = data;
  CallPolicy *p = &self->policy;

  call_audio_bus_set_handset (self->bus, FALSE);
  reply (self, NULL);
  call_policy_reset (&self->ip);
  self->ip_verified = FALSE;
  ip_reply (self);
  if (self->ip.session)
    update_ip_route (self);
  clear_volume (self);
  call_policy_reset (p);
  g_atomic_int_inc (&self->generation);
  if (!p->session && (!self->running || self->reading_jack))
    return;
  self->closing = TRUE;
  p->mixer_known = FALSE;
  check_now (self);
}

/* Read the actual selected profile. Neither a requested profile nor
 * the availability of an output port confirms that it is active. */
static void
read_profile (WpVoiceCallAudio *self)
{
  CallPolicy *p = &self->policy;
  g_autoptr (WpIterator) it = NULL;
  g_autoptr (WpPipewireObject) card = NULL;
  g_auto (GValue) val = G_VALUE_INIT;
  const gchar *name = NULL;

  p->profile_known = FALSE;
  if (!self->om || wp_object_manager_get_n_objects (self->om) != 1)
    return;
  card = wp_object_manager_lookup (self->om, WP_TYPE_DEVICE, NULL);
  if (!card)
    return;
  it = wp_pipewire_object_enum_params_sync (card, "Profile", NULL);
  if (!it || !wp_iterator_next (it, &val) ||
      !wp_spa_pod_get_object (g_value_get_boxed (&val), NULL,
          "name", "s", &name, NULL) || !name)
    return;

  p->profile = WP_VOICE_CALL_ROUTE_OFF;
  for (guint i = 1; i < WP_VOICE_CALL_N_ROUTES; i++)
    if (g_str_equal (name, self->profiles[i]))
      p->profile = i;
  g_value_unset (&val);
  p->profile_known = !wp_iterator_next (it, &val);
}

/* A departing call has no polling timer. Complete bounded mute retries in
 * the worker, even if the session has already been removed. */
static int
mute_capture (WpVoiceCallAudio *self, WpVoiceCallMixerState *state)
{
  int result;

  for (guint attempt = 0; attempt < 3; attempt++) {
    if (attempt)
      g_usleep (25 * 1000);
    result = wp_voice_call_mixer_set_capture (&self->config,
        WP_VOICE_CALL_ROUTE_OFF, FALSE, state);
    if (result == 0)
      break;
  }
  return result;
}

/* One worker operation per controller. A call or owner change invalidates
 * pending work. A write that raced teardown is followed by a forced mute. */
static void
worker (GTask *task, gpointer object, gpointer data, GCancellable *cancel)
{
  WpVoiceCallAudio *self = object;
  MixerJob *job = data;
  int result;
  g_autoptr (GMutexLocker) lock = g_mutex_locker_new (&self->io);

  if (job->action == MIXER_CLOSE)
    result = mute_capture (self, &job->state);
  else if (job->action == MIXER_JACK)
    result = wp_voice_call_mixer_read_jack (&self->config, &job->state);
  else if (job->action == MIXER_READ)
    result = wp_voice_call_mixer_read (&self->config, &job->state);
  else if (job->generation != g_atomic_int_get (&self->generation))
    result = -ECANCELED;
  else if (job->action == MIXER_PLAYBACK) {
    result = wp_voice_call_mixer_set_playback (&self->config,
        job->target, job->level, job->muted, &job->state);
    if (result < 0) {
      wp_warning_object (self, "Could not apply call playback volume: %s",
          g_strerror (-result));
      result = wp_voice_call_mixer_read (&self->config, &job->state);
    }
  } else {
    result = wp_voice_call_mixer_set_capture (&self->config, job->target,
        TRUE, &job->state);
    if (job->generation != g_atomic_int_get (&self->generation)) {
      mute_capture (self, &job->state);
      result = -ECANCELED;
    }
  }
  g_task_return_int (task, result);
}

static void
done (GObject *object, GAsyncResult *res, gpointer data)
{
  WpVoiceCallAudio *self = WP_VOICE_CALL_AUDIO (object);
  MixerJob *job = g_task_get_task_data (G_TASK (res));
  CallPolicy *p = &self->policy;
  int result = g_task_propagate_int (G_TASK (res), NULL);

  self->running = FALSE;
  self->reading_jack = FALSE;
  if (job->generation != g_atomic_int_get (&self->generation)) {
    check_now (self);
    return;
  }
  if (job->action == MIXER_JACK) {
    if (self->enabled && self->ip.session)
      ip_jack_changed (self, result < 0 ? NULL : &job->state);
    return;
  }
  if (job->action == MIXER_CLOSE) {
    self->closing = FALSE;
    self->mute_unverified = result < 0;
    if (self->mute_unverified)
      wp_warning_object (self, "Could not verify capture shutdown");
  }
  if (result < 0) {
    clear_volume (self);
    self->faulted = TRUE;
    p->mixer_known = FALSE;
    publish_handset (self);
    call_policy_reset (p);
    p->target = WP_VOICE_CALL_ROUTE_OFF;
    notify_profile (self);
    reply (self, NULL);
    if (job->action != MIXER_CLOSE)
      submit (self, MIXER_CLOSE);
    return;
  }
  if (!self->enabled || self->faulted || !p->session)
    return;
  p->mixer = job->state;
  p->mixer_known = TRUE;
  read_profile (self);
  publish_handset (self);
  switch (call_policy_next (p)) {
    case CALL_CLOSE:
      submit (self, MIXER_CLOSE);
      break;
    case CALL_SELECT:
      clear_volume (self);
      notify_profile (self);
      break;
    case CALL_OPEN:
      submit (self, MIXER_OPEN);
      break;
    case CALL_SETTLED:
      reply (self, call_policy_status (p));
      sync_volume (self);
      break;
    case CALL_WAIT:
      clear_volume (self);
      break;
  }
}

static void
submit (WpVoiceCallAudio *self, MixerAction action)
{
  g_autoptr (GTask) task = g_task_new (self, NULL, done, NULL);
  MixerJob *job = g_new0 (MixerJob, 1);

  g_assert (!self->running);
  self->running = TRUE;
  self->reading_jack = action == MIXER_JACK;
  job->generation = g_atomic_int_get (&self->generation);
  job->action = action;
  job->target = self->policy.target;
  if (action == MIXER_PLAYBACK) {
    job->level = self->level;
    job->muted = self->muted;
    self->volume_pending = FALSE;
  }
  g_task_set_task_data (task, job, g_free);
  g_task_run_in_thread (task, worker);
}

static void
check_now (WpVoiceCallAudio *self)
{
  if (!self->enabled || self->running)
    return;
  if (self->closing)
    submit (self, MIXER_CLOSE);
  else if (self->ip_use_jack && self->ip.session)
    submit (self, MIXER_JACK);
  else if (self->enabled && !self->faulted && self->policy.session)
    submit (self, MIXER_READ);
}

static gboolean
tick (gpointer data)
{
  check_now (data);
  return G_SOURCE_CONTINUE;
}

static void
request_ip (WpVoiceCallAudio *self, CallAudioRequest *req, const gchar *cmd)
{
  gboolean unmute = g_str_equal (cmd, "unmute");
  gboolean speaker = g_str_equal (cmd, "speaker");

  if (g_str_equal (cmd, "status")) {
    call_audio_request_complete (req, ip_status (self));
    return;
  }
  if (speaker || g_str_equal (cmd, "auto")) {
    if (self->ip_request || !self->ip_verified ||
        (speaker && (self->ip_headset || g_strcmp0 (
            wp_properties_get (self->args, "ip.speaker"), "true")))) {
      call_audio_request_complete (req, NULL);
    } else if (self->ip_speaker == speaker) {
      call_audio_request_complete (req, ip_status (self));
    } else {
      g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (self));

      self->ip_request = req;
      self->ip.prefs->speaker = speaker;
      wp_context_timeout_add (WP_CONTEXT (wp_core_get_main_context (core)),
          &self->ip_switch, 1800, ip_switch_timeout, self, NULL);
      update_ip_route (self);
    }
    return;
  }

  /* Latch an early mute even if the profile is still being activated.
   * Opening the microphone requires a previously verified route. */
  if (self->ip_request || (!unmute && !g_str_equal (cmd, "mute")) ||
      (unmute && !self->ip_verified)) {
    call_audio_request_complete (req, NULL);
    return;
  }
  if (self->ip_verified && ip_capture (self) == unmute) {
    call_audio_request_complete (req, ip_status (self));
    return;
  }

  self->ip_request = req;
  if (unmute)
    self->ip.unmute_pending = TRUE;
  else
    call_policy_request (&self->ip, "mute");
  update_ip_route (self);
}

static void
request (CallAudioRequest *req, const gchar *cmd, gpointer data)
{
  WpVoiceCallAudio *self = data;
  CallPolicy *p = &self->policy;

  if (self->ip.session) {
    request_ip (self, req, cmd);
    return;
  }

  if (g_str_equal (cmd, "status")) {
    call_audio_request_complete (req, self->closing || self->mute_unverified ?
        NULL : call_policy_status (p));
    return;
  }
  if (self->pending || self->closing || self->faulted || !call_policy_request (p, cmd)) {
    call_audio_request_complete (req, NULL);
    return;
  }
  self->pending = req;
  if (g_str_equal (cmd, "mute")) {
    g_atomic_int_inc (&self->generation);
    self->closing = TRUE;
  }
  check_now (self);
}

static void
set_call (WpVoiceCallAudio *self, gboolean active, GObject *session, gboolean setup)
{
  if (self->policy.session != session) {
    g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (self));

    reply (self, NULL);
    clear_volume (self);
    g_atomic_int_inc (&self->generation);
    self->closing = TRUE;
    self->faulted = FALSE;
    if (self->timer) {
      g_source_destroy (self->timer);
      g_clear_pointer (&self->timer, g_source_unref);
    }
    if (session)
      wp_context_timeout_add (WP_CONTEXT (wp_core_get_main_context (core)),
          &self->timer, 200, tick, self, NULL);
    call_policy_session (&self->policy, active, session, setup);
    publish_handset (self);
    notify_profile (self);
    check_now (self);
  } else
    self->policy.in_progress = active;
}

static void
ip_changed (guint level, gboolean muted, gpointer data)
{
  WpVoiceCallAudio *self = data;

  if (!self->ip_ready || level >= self->ip_steps)
    return;

  /* The observer reads both properties on either notification. */
  g_object_freeze_notify (G_OBJECT (self));
  if (self->ip_level != level) {
    self->ip_level = level;
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_IP_LEVEL]);
  }
  if (self->ip_muted != muted) {
    self->ip_muted = muted;
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_IP_MUTED]);
  }
  g_object_thaw_notify (G_OBJECT (self));
}

static void
ip_ready_changed (gboolean ready, gpointer data)
{
  WpVoiceCallAudio *self = data;

  /* Keep the same session token after failure. An unrelated notification
   * must not recreate the slider and reopen the microphone. */
  if (!ready) {
    self->ip_verified = FALSE;
    self->ip.unmute_pending = FALSE;
    ip_reply (self);
    g_clear_pointer (&self->ip_volume, call_volume_free);
  }
  if (self->ip_ready != ready) {
    self->ip_ready = ready;
    publish_handset (self);
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_IP_READY]);
  }
}

/* Software playback has no PCM2 mixer job. Keep its slider independent
 * of any hardware shutdown still in flight during a path change. */
static void
set_ip_session (WpVoiceCallAudio *self, GObject *session, gboolean setup)
{
  if (!self->ip_steps || self->ip.session == session)
    return;

  ip_ready_changed (FALSE, self);
  if (self->ip_use_jack) {
    g_atomic_int_inc (&self->generation);
    if (self->timer) {
      g_source_destroy (self->timer);
      g_clear_pointer (&self->timer, g_source_unref);
    }
  }
  call_policy_session (&self->ip, session != NULL, session, setup);
  update_ip_route (self);
  if (session) {
    g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (self));
    if (self->ip_use_jack) {
      wp_context_timeout_add (WP_CONTEXT (wp_core_get_main_context (core)),
          &self->timer, 200, tick, self, NULL);
      check_now (self);
    }
    self->ip_volume = call_volume_new (core, self->ip_steps - 1,
        self->ip_level, self->ip_muted, ip_changed, self);
    if (self->ip_volume)
      call_volume_watch_ready (self->ip_volume, ip_ready_changed);
  }
  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_IP_ACTIVE]);
}

static void
on_call (WpVoiceCallAudio *self)
{
  g_autoptr (GObject) session = NULL;
  g_autofree gchar *path = NULL;
  gboolean active = FALSE, setup = FALSE, present = FALSE;

  if (self->discover && !self->device_id) {
    set_ip_session (self, NULL, FALSE);
    set_call (self, FALSE, NULL, FALSE);
    return;
  }
  if (self->mm)
    g_object_get (self->mm, "voice-call-in-progress", &active,
        "voice-call-present", &present, "voice-call-session", &session,
        "voice-call-observed-setup", &setup, "voice-call-audio-path", &path, NULL);
  if (!present)
    self->pair_retired = FALSE;

  if (active && session && g_strcmp0 (path, "ip") == 0 &&
      self->communication && !self->pair_retired) {
    /* Only the session token carries mute across hold. A replacement pair
     * must never inherit an active call's permission to capture. */
    self->used_in_call = TRUE;
    set_call (self, active, NULL, setup);
    set_ip_session (self, session, setup && self->observed);
  } else if (!present && self->communication && !self->used_in_call) {
    set_call (self, FALSE, NULL, FALSE);
    set_ip_session (self, self->communication, self->observed);
  } else {
    set_ip_session (self, NULL, FALSE);
    set_call (self, active,
        active && self->config.route && g_strcmp0 (path, "modem") == 0 ?
        session : NULL, setup);
  }
}

static void
set_communication (WpVoiceCallAudio *self, gboolean active, gboolean observed)
{
  if (!self->enabled || active == (self->communication != NULL))
    return;
  if (active) {
    self->communication = g_object_new (G_TYPE_OBJECT, NULL);
    self->observed = observed;
  } else {
    if (self->used_in_call)
      self->pair_retired = TRUE;
    self->used_in_call = FALSE;
    g_clear_object (&self->communication);
  }
  on_call (self);
}

static void
on_bus (WpVoiceCallAudio *self)
{
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GError) error = NULL;

  WpDBusConnectionState state;

  call_audio_bus_free (g_steal_pointer (&self->bus));
  g_object_get (self->dbus, "state", &state, "connection", &connection, NULL);
  if (state != WP_DBUS_CONNECTION_STATE_CONNECTED || !connection ||
      (self->discover && !self->device_id))
    return;
  self->bus = call_audio_bus_new (connection, request, reset, self, &error);
  publish_handset (self);
  if (!self->bus)
    wp_warning_object (self, "Cannot register call controls: %s", error->message);
}

static void
devices_changed (WpVoiceCallAudio *self)
{
  g_autoptr (WpDevice) device = NULL;
  guint id = 0;

  if (wp_object_manager_get_n_objects (self->om) == 1) {
    device = wp_object_manager_lookup (self->om, WP_TYPE_DEVICE, NULL);
    if (device)
      id = wp_proxy_get_bound_id (WP_PROXY (device));
  }
  if (id == self->device_id)
    return;
  self->device_id = id;
  on_bus (self);
  on_call (self);
  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_DEVICE_ID]);
}

static void
on_devices_installed (GObject *object, GAsyncResult *res, gpointer data)
{
  g_autoptr (GError) error = NULL;

  if (!wp_object_activate_finish (WP_OBJECT (object), res, &error))
    wp_warning_object (object, "Failed to watch call devices: %s", error->message);
}

static void
watch_device (WpVoiceCallAudio *self)
{
  g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (self));
  self->om = wp_object_manager_new (core);
  if (self->discover) {
    wp_object_manager_add_interest (self->om, WP_TYPE_DEVICE,
        WP_CONSTRAINT_TYPE_PW_PROPERTY, "device.api", "=s", "alsa",
        WP_CONSTRAINT_TYPE_PW_PROPERTY, "device.name", "=s", self->device,
        WP_CONSTRAINT_TYPE_PW_PROPERTY, "device.voice-call.managed", "=s", "true",
        WP_CONSTRAINT_TYPE_PW_PROPERTY, "device.voice-call.card-id", "=s",
        self->config.card_id,
        WP_CONSTRAINT_TYPE_PW_PROPERTY, "api.alsa.card.name", "=s",
        self->config.card_name, NULL);
    g_signal_connect_object (self->om, "objects-changed",
        G_CALLBACK (devices_changed), self, G_CONNECT_SWAPPED);
  } else {
    wp_object_manager_add_interest (self->om, WP_TYPE_DEVICE,
        WP_CONSTRAINT_TYPE_PW_PROPERTY, "device.name", "=s", self->device,
        WP_CONSTRAINT_TYPE_PW_PROPERTY, "device.api", "=s", "alsa", NULL);
  }
  wp_object_manager_request_object_features (self->om, WP_TYPE_DEVICE,
      WP_PIPEWIRE_OBJECT_FEATURES_MINIMAL | WP_PIPEWIRE_OBJECT_FEATURE_PARAM_PROFILE);
  wp_object_activate (WP_OBJECT (self->om),
      WP_OBJECT_MANAGER_FEATURE_INSTALLED, NULL, on_devices_installed, NULL);
}

/* Called by the ALSA monitor before the card is published. Only accept
 * hardware metadata from the local UCM files, never from client nodes. */
static WpProperties *
prepare_card (WpVoiceCallAudio *self, WpProperties *device)
{
  g_autoptr (WpProperties) config = NULL;
  g_autoptr (GError) error = NULL;
  WpProperties *props = wp_properties_new_empty ();

  if (!self->enabled || !self->discover)
    return props;
  config = wp_voice_call_ucm_probe (device);
  if (!config)
    return props;
  if (!self->om) {
    /* A rejected probe must leave no pointers into its argument table
     * behind when a subsequent, potentially IP-only, card is found. */
    self->config = (WpVoiceCallMixerConfig) { 0 };
    self->device = NULL;
    for (guint i = 0; i < WP_VOICE_CALL_N_ROUTES; i++)
      self->profiles[i] = NULL;
    self->ip_steps = 0;
    g_clear_pointer (&self->args, wp_properties_unref);
    self->args = wp_properties_ref (config);
    if (!parse_config (self, &error)) {
      wp_warning_object (self, "Invalid UCM call controls: %s", error->message);
      return props;
    }
    watch_device (self);
  }

  /* Keep a single physical mixer for the lifetime of the controller.
   * Other managed cards must also keep their call PCMs private. */
  wp_properties_set (props, "device.voice-call.managed", "true");
  wp_properties_set (props, "device.voice-call.card-id",
      wp_properties_get (config, "alsa.card.id"));
  if (wp_properties_get (config, "ip.volume.steps"))
    wp_properties_set (props, "device.voice-call.ip.sink-volume", "1.0");
  wp_properties_set (props, "device.voice-call.profile.modem",
      wp_properties_get (config, "profile.earpiece"));
  wp_properties_set (props, "device.voice-call.profile.modem.headset",
      wp_properties_get (config, "profile.headset"));
  wp_properties_set (props, "device.voice-call.profile.modem.speaker",
      wp_properties_get (config, "profile.speaker"));
  wp_properties_set (props, "device.voice-call.profile.ip",
      wp_properties_get (config, "ip.profile.earpiece"));
  wp_properties_set (props, "device.voice-call.profile.ip.headset",
      wp_properties_get (config, "ip.profile.headset"));
  wp_properties_set (props, "device.voice-call.profile.ip.speaker",
      wp_properties_get (config, "ip.profile.speaker"));
  return props;
}

static void
enable (WpPlugin *plugin, WpTransition *transition)
{
  WpVoiceCallAudio *self = WP_VOICE_CALL_AUDIO (plugin);
  g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (self));

  self->mm = wp_plugin_find (core, "modem-manager");
  self->dbus = wp_plugin_find (core, "dbus-connection");
  if (!self->dbus || (self->mm && !g_object_class_find_property (
          G_OBJECT_GET_CLASS (self->mm), "voice-call-present"))) {
    g_clear_object (&self->mm);
    g_clear_object (&self->dbus);
    wp_transition_return_error (transition, g_error_new_literal (
        WP_DOMAIN_LIBRARY, WP_LIBRARY_ERROR_INVARIANT,
        "A session bus and compatible call policy are required"));
    return;
  }
  self->enabled = TRUE;
  if (!self->discover)
    watch_device (self);
  if (self->mm) {
    g_signal_connect_object (self->mm, "notify::voice-call-in-progress",
        G_CALLBACK (on_call), self, G_CONNECT_SWAPPED);
    g_signal_connect_object (self->mm, "notify::voice-call-present",
        G_CALLBACK (on_call), self, G_CONNECT_SWAPPED);
    g_signal_connect_object (self->mm, "notify::voice-call-session",
        G_CALLBACK (on_call), self, G_CONNECT_SWAPPED);
    g_signal_connect_object (self->mm, "notify::voice-call-audio-path",
        G_CALLBACK (on_call), self, G_CONNECT_SWAPPED);
  }
  g_signal_connect_object (self->dbus, "notify::state",
      G_CALLBACK (on_bus), self, G_CONNECT_SWAPPED);
  on_bus (self);
  on_call (self);
  wp_object_update_features (WP_OBJECT (self), WP_PLUGIN_FEATURE_ENABLED, 0);
}

static void
disable (WpPlugin *plugin)
{
  WpVoiceCallAudio *self = WP_VOICE_CALL_AUDIO (plugin);
  self->enabled = FALSE;
  set_ip_session (self, NULL, FALSE);
  g_clear_object (&self->communication);
  self->used_in_call = self->pair_retired = FALSE;
  call_policy_reset (&self->ip);
  clear_volume (self);
  if (self->timer) {
    g_source_destroy (self->timer);
    g_clear_pointer (&self->timer, g_source_unref);
  }
  if (self->mm)
    g_signal_handlers_disconnect_by_data (self->mm, self);
  if (self->dbus)
    g_signal_handlers_disconnect_by_data (self->dbus, self);
  if (self->om)
    g_signal_handlers_disconnect_by_data (self->om, self);
  call_audio_bus_free (g_steal_pointer (&self->bus));
  reply (self, NULL);
  g_atomic_int_inc (&self->generation);
  if (self->closing || (self->running && !self->reading_jack) ||
      self->policy.session || self->mute_unverified) {
    WpVoiceCallMixerState state;
    g_autoptr (GMutexLocker) lock = g_mutex_locker_new (&self->io);
    /* There may be no further iterations of the main loop. Drain an
     * outstanding write and close TX before returning from disable. */
    self->mute_unverified = mute_capture (self, &state) < 0;
    if (self->mute_unverified)
      wp_warning_object (self, "Could not verify capture shutdown");
  }
  self->closing = FALSE;
  call_policy_reset (&self->policy);
  call_policy_session (&self->policy, FALSE, NULL, FALSE);
  g_clear_object (&self->om);
  self->device_id = 0;
  g_clear_object (&self->mm);
  g_clear_object (&self->dbus);
  wp_object_update_features (WP_OBJECT (self), 0, WP_PLUGIN_FEATURE_ENABLED);
}

static void
finalize (GObject *object)
{
  WpVoiceCallAudio *self = WP_VOICE_CALL_AUDIO (object);
  g_mutex_clear (&self->io);
  g_clear_pointer (&self->args, wp_properties_unref);
  G_OBJECT_CLASS (wp_voice_call_audio_parent_class)->finalize (object);
}

static void
get_property (GObject *object, guint prop, GValue *value, GParamSpec *pspec)
{
  WpVoiceCallAudio *self = WP_VOICE_CALL_AUDIO (object);
  switch (prop) {
    case PROP_DEVICE:
      g_value_set_string (value, self->device);
      break;
    case PROP_DEVICE_ID:
      g_value_set_uint (value, self->device_id);
      break;
    case PROP_IP_LEVELS:
      g_value_set_string (value, wp_properties_get (self->args, "ip.levels"));
      break;
    case PROP_IP_ACTIVE:
      g_value_set_boolean (value, self->ip.session != NULL);
      break;
    case PROP_PROFILE:
      g_value_set_string (value, self->profiles[self->policy.target]);
      break;
    case PROP_IP_READY:
      g_value_set_boolean (value, self->ip_ready);
      break;
    case PROP_IP_STEPS:
      g_value_set_uint (value, self->ip_steps);
      break;
    case PROP_IP_LEVEL:
      g_value_set_uint (value, self->ip_level);
      break;
    case PROP_IP_MUTED:
      g_value_set_boolean (value, self->ip_muted);
      break;
    case PROP_IP_CAPTURE:
      g_value_set_boolean (value, ip_capture (self));
      break;
    case PROP_IP_SERIAL:
      g_value_set_uint (value, self->ip_serial);
      break;
    case PROP_IP_SPEAKER:
      g_value_set_boolean (value, self->ip_speaker);
      break;
    case PROP_IP_HEADSET:
      g_value_set_boolean (value, self->ip_headset);
      break;
    case PROP_IP_ROUTE_AVAILABLE:
      g_value_set_boolean (value, self->ip_available);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop, pspec);
  }
}

static void
wp_voice_call_audio_class_init (WpVoiceCallAudioClass *klass)
{
  WpPluginClass *plugin = WP_PLUGIN_CLASS (klass);
  GObjectClass *object = G_OBJECT_CLASS (klass);
  plugin->enable = enable;
  plugin->disable = disable;
  object->get_property = get_property;
  object->finalize = finalize;
  properties[PROP_DEVICE] = g_param_spec_string ("device-name", NULL,
      NULL, NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_DEVICE_ID] = g_param_spec_uint ("device-id", NULL,
      NULL, 0, G_MAXUINT, 0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_IP_LEVELS] = g_param_spec_string ("ip-volume-levels", NULL,
      NULL, NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_IP_ACTIVE] = g_param_spec_boolean ("ip-active", NULL,
      NULL, FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_PROFILE] = g_param_spec_string ("target-profile", NULL,
      NULL, "off", G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_IP_READY] = g_param_spec_boolean ("ip-volume-ready", NULL,
      NULL, FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_IP_STEPS] = g_param_spec_uint ("ip-volume-steps", NULL,
      NULL, 0, 256, 0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_IP_LEVEL] = g_param_spec_uint ("ip-volume-level", NULL,
      NULL, 0, 255, 0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_IP_MUTED] = g_param_spec_boolean ("ip-volume-muted", NULL,
      NULL, FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_IP_CAPTURE] = g_param_spec_boolean ("ip-capture-enabled",
      NULL, NULL, FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_IP_SERIAL] = g_param_spec_uint ("ip-capture-serial", NULL,
      NULL, 0, G_MAXUINT, 0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_IP_SPEAKER] = g_param_spec_boolean ("ip-speaker", NULL,
      NULL, FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_IP_HEADSET] = g_param_spec_boolean ("ip-headset", NULL,
      NULL, FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_IP_ROUTE_AVAILABLE] = g_param_spec_boolean (
      "ip-route-available", NULL, NULL, TRUE,
      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  g_object_class_install_properties (object, N_PROPS, properties);
  g_signal_new_class_handler ("set-communication", G_TYPE_FROM_CLASS (klass),
      G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION, G_CALLBACK (set_communication),
      NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_BOOLEAN, G_TYPE_BOOLEAN);
  g_signal_new_class_handler ("prepare-card", G_TYPE_FROM_CLASS (klass),
      G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION, G_CALLBACK (prepare_card), NULL, NULL,
      NULL, WP_TYPE_PROPERTIES, 1, WP_TYPE_PROPERTIES);
  g_signal_new_class_handler ("report-ip-capture", G_TYPE_FROM_CLASS (klass),
      G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION, G_CALLBACK (ip_report), NULL, NULL,
      NULL, G_TYPE_NONE, 2, G_TYPE_UINT, G_TYPE_INT);
}

static void
wp_voice_call_audio_init (WpVoiceCallAudio *self)
{
  g_mutex_init (&self->io);
}

static gboolean
parse_config (WpVoiceCallAudio *self, GError **err)
{
  WpVoiceCallMixerConfig *c = &self->config;

  self->ip_use_jack = !g_strcmp0 (wp_properties_get (self->args, "ip.headset"),
      "true");
  self->ip_available = !self->ip_use_jack;
  const gchar *steps = wp_properties_get (self->args, "ip.volume.steps");
  if (steps) {
    guint64 n;
    if (!g_ascii_string_to_unsigned (steps, 10, 2, 256, &n, err))
      return FALSE;
    self->ip_steps = n;
  }
#define REQUIRE(key,field) G_STMT_START { \
    field = wp_properties_get (self->args, key); \
    if (!field || !*field) { \
      g_set_error_literal (err, WP_DOMAIN_LIBRARY, WP_LIBRARY_ERROR_INVARIANT, \
          "Missing call audio option " key); \
      return FALSE; \
    } \
  } G_STMT_END
  REQUIRE ("device.name", self->device);
  REQUIRE ("alsa.card.id", c->card_id);
  REQUIRE ("alsa.card.name", c->card_name);
  REQUIRE ("jack", c->headphone);
  REQUIRE ("mic-jack", c->microphone);
  self->profiles[0] = "off";
  if (self->discover && self->ip_steps && !wp_properties_get (self->args, "route"))
    return TRUE;
  REQUIRE ("route", c->route);
  REQUIRE ("capture", c->capture);
  REQUIRE ("capture-afe", c->afe_capture);
  if (g_str_equal (c->capture, c->afe_capture)) {
    g_set_error_literal (err, WP_DOMAIN_LIBRARY, WP_LIBRARY_ERROR_INVARIANT,
        "Expected two independent capture gates");
    return FALSE;
  }
  if (wp_properties_get (self->args, "volume") ||
      wp_properties_get (self->args, "playback")) {
    REQUIRE ("volume", c->volume);
    REQUIRE ("playback", c->playback);
    if (g_str_equal (c->playback, c->capture) ||
        g_str_equal (c->playback, c->afe_capture)) {
      g_set_error_literal (err, WP_DOMAIN_LIBRARY, WP_LIBRARY_ERROR_INVARIANT,
          "Playback switch must be independent of capture");
      return FALSE;
    }
  }
  REQUIRE ("route.off", c->routes[0]);
  REQUIRE ("route.earpiece", c->routes[1]);
  REQUIRE ("route.headset", c->routes[2]);
  REQUIRE ("route.speaker", c->routes[3]);
  REQUIRE ("profile.earpiece", self->profiles[1]);
  REQUIRE ("profile.headset", self->profiles[2]);
  REQUIRE ("profile.speaker", self->profiles[3]);
#undef REQUIRE
  for (guint i = 0; i < WP_VOICE_CALL_N_ROUTES; i++)
    for (guint j = 0; j < i; j++)
      if (g_str_equal (self->profiles[i], self->profiles[j]) ||
          g_str_equal (c->routes[i], c->routes[j])) {
        g_set_error_literal (err, WP_DOMAIN_LIBRARY, WP_LIBRARY_ERROR_INVARIANT,
            "Expected distinct profiles and route values");
        return FALSE;
      }

  return TRUE;
}

WP_PLUGIN_EXPORT WpPlugin *
wireplumber__module_init (WpCore *core, WpSpaJson *json, GError **err)
{
  g_autoptr (WpVoiceCallAudio) self = g_object_new (WP_TYPE_VOICE_CALL_AUDIO,
      "name", "voice-call-audio", "core", core, NULL);
  g_autofree gchar *str = json ? wp_spa_json_to_string (json) : NULL;

  self->args = str ? wp_properties_new_string (str) : wp_properties_new_empty ();
  self->discover = !g_strcmp0 (wp_properties_get (self->args, "discover"), "true");
  if (!self->discover && !parse_config (self, err))
    return NULL;
  return WP_PLUGIN (g_steal_pointer (&self));
}
