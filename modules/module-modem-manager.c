/* WirePlumber
 *
 * Copyright (C) 2025 Richard Acayan and contributors
 *    @author: Richard Acayan
 *
 * SPDX-License-Identifier: MIT
 */

#include <gio/gio.h>
#include <wp/wp.h>

#include "dbus-connection-state.h"

#define WP_TYPE_MODEM_MANAGER wp_modem_manager_get_type ()

WP_DEFINE_LOCAL_LOG_TOPIC ("m-modem-manager")

struct _WpModemManager {
  WpPlugin parent;
  WpPlugin *dbus;
  GDBusObjectManager *manager;
  GHashTable *calls;
  gboolean in_progress;
  gboolean present;
  gchar *audio_path;
  GObject *session;
  gboolean observed_setup;
};

enum {
  SIGNAL_CALL_START,
  SIGNAL_CALL_STOP,
  N_SIGNALS,
};

/* see ModemManager-enums.h */
enum MMCallState {
  MM_CALL_STATE_DIALING     = 1,
  MM_CALL_STATE_RINGING_OUT = 2,
  MM_CALL_STATE_RINGING_IN  = 3,
  MM_CALL_STATE_ACTIVE      = 4,
  MM_CALL_STATE_HELD        = 5,
  MM_CALL_STATE_WAITING     = 6,
  MM_CALL_STATE_TERMINATED  = 7,
};

static guint signals[N_SIGNALS];

G_DECLARE_FINAL_TYPE (WpModemManager, wp_modem_manager,
                      WP, MODEM_MANAGER, WpPlugin)

G_DEFINE_TYPE (WpModemManager, wp_modem_manager, WP_TYPE_PLUGIN)

#define MM_VOICE "org.freedesktop.ModemManager1.Modem.Voice"
#define MM_CALL "org.freedesktop.ModemManager1.Call"

enum {
  PROP_0,
  PROP_IN_PROGRESS,
  PROP_PRESENT,
  PROP_AUDIO_PATH,
  PROP_SESSION,
  PROP_OBSERVED_SETUP,
  N_PROPS,
};

static GParamSpec *properties[N_PROPS];

static void
wp_modem_manager_init (WpModemManager * self)
{
  self->calls = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
      g_object_unref);
}

static void
wp_modem_manager_finalize (GObject * object)
{
  WpModemManager *self = WP_MODEM_MANAGER (object);
  g_hash_table_unref (self->calls);
  g_clear_object (&self->session);
  g_free (self->audio_path);
  G_OBJECT_CLASS (wp_modem_manager_parent_class)->finalize (object);
}

static void
wp_modem_manager_get_property (GObject * object, guint id, GValue * value,
    GParamSpec * pspec)
{
  WpModemManager *self = WP_MODEM_MANAGER (object);

  switch (id) {
    case PROP_IN_PROGRESS:
      g_value_set_boolean (value, self->in_progress);
      break;
    case PROP_PRESENT:
      g_value_set_boolean (value, self->present);
      break;
    case PROP_AUDIO_PATH:
      g_value_set_string (value, self->audio_path);
      break;
    case PROP_SESSION:
      g_value_set_object (value, self->session);
      break;
    case PROP_OBSERVED_SETUP:
      g_value_set_boolean (value, self->observed_setup);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec);
  }
}

/* Keep the original start/stop semantics, including outgoing ringback.
 * An explicit media path is safe to select only after answer. */
static void
update_state (WpModemManager * self)
{
  GHashTableIter iter;
  gpointer call;
  guint active = 0;
  gboolean in_progress = FALSE, complete = TRUE, present = FALSE;
  g_autoptr (GVariant) path = NULL;
  const gchar *audio_path = NULL;
  GObject *session = NULL;
  gboolean observed_setup = FALSE;

  g_hash_table_iter_init (&iter, self->calls);
  while (g_hash_table_iter_next (&iter, NULL, &call)) {
    g_autoptr (GVariant) state = g_dbus_proxy_get_cached_property (call, "State");
    if (!state || !g_variant_is_of_type (state, G_VARIANT_TYPE_INT32)) {
      complete = FALSE;
      continue;
    }

    if (g_variant_get_int32 (state) != MM_CALL_STATE_TERMINATED)
      present = TRUE;
    switch (g_variant_get_int32 (state)) {
      case MM_CALL_STATE_ACTIVE:
        if (++active == 1) {
          path = g_dbus_proxy_get_cached_property (call, "AudioPath");
          /* The opaque token follows this proxy across hold and resume.
           * Do not pass D-Bus identifiers or call properties to consumers. */
          session = g_object_get_data (call, "wp-active-session");
          if (!session) {
            session = g_object_new (G_TYPE_OBJECT, NULL);
            g_object_set_data_full (call, "wp-active-session", session,
                g_object_unref);
          }
          observed_setup = g_object_get_data (call, "wp-observed-setup") != NULL;
        }
        in_progress = TRUE;
        break;
      case MM_CALL_STATE_DIALING:
      case MM_CALL_STATE_RINGING_OUT:
        in_progress = TRUE;
        G_GNUC_FALLTHROUGH;
      case MM_CALL_STATE_RINGING_IN:
      case MM_CALL_STATE_WAITING:
        g_object_set_data (call, "wp-observed-setup", GINT_TO_POINTER (1));
        break;
      case MM_CALL_STATE_TERMINATED:
        g_object_set_data (call, "wp-active-session", NULL);
        g_object_set_data (call, "wp-observed-setup", NULL);
        break;
      case MM_CALL_STATE_HELD:
        break;
      default:
        complete = FALSE;
        break;
    }
  }

  if (complete && active == 1 && path &&
      g_variant_is_of_type (path, G_VARIANT_TYPE_STRING))
    audio_path = g_variant_get_string (path, NULL);

  if (!audio_path || !*audio_path) {
    session = NULL;
    observed_setup = FALSE;
  }

  g_object_freeze_notify (G_OBJECT (self));
  /* Do not treat held, waiting or unclassified calls as an invitation to
   * route a new communication stream to the phone's microphone. */
  if (self->present != (present || !complete)) {
    self->present = present || !complete;
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_PRESENT]);
  }
  if (g_set_object (&self->session, session))
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_SESSION]);
  if (self->observed_setup != observed_setup) {
    self->observed_setup = observed_setup;
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_OBSERVED_SETUP]);
  }
  if (g_strcmp0 (self->audio_path, audio_path)) {
    g_free (self->audio_path);
    self->audio_path = g_strdup (audio_path);
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_AUDIO_PATH]);
  }
  if (self->in_progress != in_progress) {
    self->in_progress = in_progress;
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_IN_PROGRESS]);
    g_signal_emit (self, signals[in_progress ? SIGNAL_CALL_START : SIGNAL_CALL_STOP], 0);
  }
  g_object_thaw_notify (G_OBJECT (self));
}

static void
bind_call (GObject * obj, GAsyncResult * res, gpointer data)
{
  g_autoptr (WpModemManager) self = data;
  g_autoptr (GError) error = NULL;
  const gchar *path = g_dbus_proxy_get_object_path (G_DBUS_PROXY (obj));
  gboolean ok = g_async_initable_init_finish (G_ASYNC_INITABLE (obj), res,
      &error);

  /* The owner or the call may have disappeared while GetAll was pending.
   * A new call may even have reused the same path. */
  if (g_hash_table_lookup (self->calls, path) != obj)
    return;

  if (!ok) {
    wp_warning_object (self, "Failed to get call: %s", error->message);
    return;
  }
  g_signal_connect_object (obj, "g-properties-changed",
      G_CALLBACK (update_state), self, G_CONNECT_SWAPPED);
  update_state (self);
}

/* Voice.Calls is the authoritative list for both existing and new calls.
 * Call objects themselves are outside the modem ObjectManager. */
static void
sync_calls (WpModemManager * self)
{
  GDBusObjectManagerClient *manager = G_DBUS_OBJECT_MANAGER_CLIENT (self->manager);
  g_autofree gchar *owner = g_dbus_object_manager_client_get_name_owner (manager);
  g_autoptr (GHashTable) calls = g_hash_table_new_full (g_str_hash, g_str_equal,
      g_free, g_object_unref);
  g_autolist (GDBusObject) objects = NULL;

  if (owner)
    objects = g_dbus_object_manager_get_objects (self->manager);

  for (GList *l = objects; l; l = l->next) {
    g_autoptr (GDBusInterface) voice = g_dbus_object_get_interface (l->data, MM_VOICE);
    g_autoptr (GVariant) paths = NULL;
    GVariantIter iter;
    const gchar *path;

    if (!voice)
      continue;
    paths = g_dbus_proxy_get_cached_property (G_DBUS_PROXY (voice), "Calls");
    if (!paths || !g_variant_is_of_type (paths, G_VARIANT_TYPE_OBJECT_PATH_ARRAY))
      continue;

    g_variant_iter_init (&iter, paths);
    while (g_variant_iter_next (&iter, "&o", &path)) {
      GDBusProxy *call = g_hash_table_lookup (self->calls, path);

      if (g_hash_table_contains (calls, path))
        continue;
      if (call && g_str_equal (g_dbus_proxy_get_name (call), owner)) {
        g_hash_table_insert (calls, g_strdup (path), g_object_ref (call));
        continue;
      }

      call = g_object_new (G_TYPE_DBUS_PROXY,
          "g-connection", g_dbus_object_manager_client_get_connection (manager),
          "g-name", owner, "g-object-path", path, "g-interface-name", MM_CALL,
          NULL);
      g_hash_table_insert (calls, g_strdup (path), call);
      g_async_initable_init_async (G_ASYNC_INITABLE (call), G_PRIORITY_DEFAULT,
          NULL, bind_call, g_object_ref (self));
    }
  }

  g_hash_table_unref (self->calls);
  self->calls = g_steal_pointer (&calls);
  update_state (self);
}

static void
on_properties_changed (GDBusObjectManagerClient * manager,
    GDBusObjectProxy * object, GDBusProxy * iface, GVariant * changed,
    const gchar *const * invalidated, WpModemManager * self)
{
  if (g_str_equal (g_dbus_proxy_get_interface_name (iface), MM_VOICE))
    sync_calls (self);
}

static void
clear_manager (WpModemManager * self)
{
  if (self->manager)
    g_signal_handlers_disconnect_by_data (self->manager, self);
  g_clear_object (&self->manager);
  g_hash_table_remove_all (self->calls);
  update_state (self);
}

static void
on_modemmanager_get (GObject * obj, GAsyncResult * res, gpointer data)
{
  WpTransition *transition = NULL;
  g_autoptr (GError) err = NULL;
  WpModemManager *wpmm;
  g_autoptr (WpModemManager) reconnect = NULL;
  g_autoptr (GDBusObjectManager) manager = NULL;
  g_autoptr (GDBusConnection) conn = NULL;
  static const gchar *events[] = {
    "object-added", "object-removed", "interface-added", "interface-removed",
    "notify::name-owner",
  };

  if (WP_IS_TRANSITION (data)) {
    // from wp_modem_manager_enable
    transition = WP_TRANSITION (data);
    wpmm = wp_transition_get_source_object (transition);
  } else {
    // from on_dbus_state_changed
    wpmm = reconnect = WP_MODEM_MANAGER (data);
  }

  manager = g_dbus_object_manager_client_new_finish (res, &err);
  if (reconnect) {
    if (wpmm->dbus)
      g_object_get (wpmm->dbus, "connection", &conn, NULL);
    if (!conn || (manager && conn != g_dbus_object_manager_client_get_connection (
            G_DBUS_OBJECT_MANAGER_CLIENT (manager))))
      return;
  }
  if (!manager) {
    g_prefix_error (&err, "Failed to connect to ModemManager: ");
    wp_warning_object (wpmm, "%s", err->message);

    if (transition) {
      /* the plugin is not enabled, so stop monitoring the dbus connection;
       * on the reconnect path the handler must stay connected */
      g_signal_handlers_disconnect_by_data (wpmm->dbus, wpmm);
      g_clear_object (&wpmm->dbus);
      wp_transition_return_error (transition, g_steal_pointer (&err));
    }

    return;
  }

  clear_manager (wpmm);
  wpmm->manager = g_steal_pointer (&manager);
  for (guint i = 0; i < G_N_ELEMENTS (events); i++)
    g_signal_connect_object (wpmm->manager, events[i], G_CALLBACK (sync_calls),
        wpmm, G_CONNECT_SWAPPED);
  g_signal_connect_object (wpmm->manager, "interface-proxy-properties-changed",
      G_CALLBACK (on_properties_changed), wpmm, 0);
  sync_calls (wpmm);

  if (transition)
    wp_object_update_features (WP_OBJECT (wpmm), WP_PLUGIN_FEATURE_ENABLED, 0);
}

static void
on_dbus_state_changed (GObject * dbus, GParamSpec * spec, gpointer data)
{
  WpDBusConnectionState state;
  WpModemManager *wpmm = WP_MODEM_MANAGER (data);
  g_autoptr (GDBusConnection) conn = NULL;

  g_object_get (wpmm->dbus, "state", &state, NULL);

  switch (state) {
    case WP_DBUS_CONNECTION_STATE_CONNECTED:
      g_object_get (wpmm->dbus, "connection", &conn, NULL);
      g_dbus_object_manager_client_new (conn,
                                        G_DBUS_OBJECT_MANAGER_CLIENT_FLAGS_DO_NOT_AUTO_START,
                                        "org.freedesktop.ModemManager1",
                                        "/org/freedesktop/ModemManager1",
                                        NULL, NULL, NULL, NULL,
                                        on_modemmanager_get, g_object_ref (wpmm));
      break;

    case WP_DBUS_CONNECTION_STATE_CONNECTING:
    case WP_DBUS_CONNECTION_STATE_CLOSED:
      clear_manager (wpmm);
      break;

    default:
      g_assert_not_reached ();
      break;
  }
}

static void
wp_modem_manager_enable (WpPlugin * self, WpTransition * transition)
{
  WpModemManager *wpmm = WP_MODEM_MANAGER (self);
  g_autoptr (WpCore) core = NULL;
  GError *err;
  g_autoptr (GDBusConnection) conn = NULL;

  g_object_get (self, "core", &core, NULL);

  wpmm->dbus = wp_plugin_find (core, "system-dbus-connection");
  if (!wpmm->dbus) {
    err = g_error_new (WP_DOMAIN_LIBRARY, WP_LIBRARY_ERROR_INVARIANT,
                       "dbus-connection module must be loaded before modem-manager");
    wp_transition_return_error (transition, err);
    return;
  }

  g_signal_connect_object (wpmm->dbus, "notify::state",
       G_CALLBACK (on_dbus_state_changed), wpmm, 0);

  g_object_get (wpmm->dbus, "connection", &conn, NULL);
  g_dbus_object_manager_client_new (conn,
                                    G_DBUS_OBJECT_MANAGER_CLIENT_FLAGS_DO_NOT_AUTO_START,
                                    "org.freedesktop.ModemManager1",
                                    "/org/freedesktop/ModemManager1",
                                    NULL, NULL, NULL, NULL,
                                    on_modemmanager_get, transition);
}

static void
wp_modem_manager_disable (WpPlugin * self)
{
  WpModemManager *wpmm = WP_MODEM_MANAGER (self);

  if (wpmm->dbus)
    g_signal_handlers_disconnect_by_data (wpmm->dbus, wpmm);
  clear_manager (wpmm);
  g_clear_object (&wpmm->dbus);
}

static void
wp_modem_manager_class_init (WpModemManagerClass * klass)
{
  WpPluginClass *wpplugin_class = (WpPluginClass *) klass;
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = wp_modem_manager_get_property;
  object_class->finalize = wp_modem_manager_finalize;
  properties[PROP_IN_PROGRESS] = g_param_spec_boolean ("voice-call-in-progress",
      NULL, NULL, FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_PRESENT] = g_param_spec_boolean ("voice-call-present",
      NULL, NULL, FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_AUDIO_PATH] = g_param_spec_string ("voice-call-audio-path",
      NULL, NULL, NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_SESSION] = g_param_spec_object ("voice-call-session",
      NULL, NULL, G_TYPE_OBJECT, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_OBSERVED_SETUP] = g_param_spec_boolean (
      "voice-call-observed-setup", NULL, NULL, FALSE,
      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  g_object_class_install_properties (object_class, N_PROPS, properties);

  wpplugin_class->enable = wp_modem_manager_enable;
  wpplugin_class->disable = wp_modem_manager_disable;

  signals[SIGNAL_CALL_START] = g_signal_new ("voice-call-start",
                                             WP_TYPE_MODEM_MANAGER,
                                             G_SIGNAL_RUN_LAST,
                                             0, NULL, NULL, NULL,
                                             G_TYPE_NONE,
                                             0);
  signals[SIGNAL_CALL_STOP] = g_signal_new ("voice-call-stop",
                                            WP_TYPE_MODEM_MANAGER,
                                            G_SIGNAL_RUN_LAST,
                                            0, NULL, NULL, NULL,
                                            G_TYPE_NONE,
                                            0);
}

WP_PLUGIN_EXPORT WpPlugin *
wireplumber__module_init (WpCore * core, WpSpaJson * json, GError ** err)
{
  return WP_PLUGIN (g_object_new (wp_modem_manager_get_type (),
      "name", "modem-manager",
      "core", core,
      NULL));
}
