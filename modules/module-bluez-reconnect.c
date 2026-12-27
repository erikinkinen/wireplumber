/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#include <wp/wp.h>
#include "bluez-reconnect.h"
#include "dbus-connection-state.h"

WP_DEFINE_LOCAL_LOG_TOPIC ("m-bluez-reconnect")

struct _WpBluezReconnect {
  WpPlugin parent;
  WpPlugin *dbus;
  GCancellable *loading;
  BluezReconnect *policy;
};

G_DECLARE_FINAL_TYPE (WpBluezReconnect, wp_bluez_reconnect,
    WP, BLUEZ_RECONNECT, WpPlugin)
G_DEFINE_TYPE (WpBluezReconnect, wp_bluez_reconnect, WP_TYPE_PLUGIN)

static void
manager_ready (GObject *object, GAsyncResult *res, gpointer data)
{
  g_autoptr (WpBluezReconnect) self = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GDBusObjectManager) manager =
      g_dbus_object_manager_client_new_finish (res, &error);
  g_autoptr (GDBusConnection) conn = NULL;

  if (!self->dbus || !manager)
    return;
  g_object_get (self->dbus, "connection", &conn, NULL);
  if (conn == g_dbus_object_manager_client_get_connection (
          G_DBUS_OBJECT_MANAGER_CLIENT (manager)))
    bluez_reconnect_set_manager (self->policy, manager);
}

static void
bus_changed (WpBluezReconnect *self)
{
  WpDBusConnectionState state;
  g_autoptr (GDBusConnection) conn = NULL;

  g_cancellable_cancel (self->loading);
  g_clear_object (&self->loading);
  bluez_reconnect_set_manager (self->policy, NULL);
  g_object_get (self->dbus, "state", &state, "connection", &conn, NULL);
  if (state == WP_DBUS_CONNECTION_STATE_CONNECTED && conn) {
    self->loading = g_cancellable_new ();
    g_dbus_object_manager_client_new (conn,
        G_DBUS_OBJECT_MANAGER_CLIENT_FLAGS_DO_NOT_AUTO_START,
        "org.bluez", "/", NULL, NULL, NULL, self->loading,
        manager_ready, g_object_ref (self));
  }
}

static void
enable (WpPlugin *plugin, WpTransition *transition)
{
  WpBluezReconnect *self = WP_BLUEZ_RECONNECT (plugin);
  g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (plugin));

  self->dbus = wp_plugin_find (core, "system-dbus-connection");
  if (!self->dbus) {
    wp_transition_return_error (transition, g_error_new_literal (
        WP_DOMAIN_LIBRARY, WP_LIBRARY_ERROR_INVARIANT,
        "Bluetooth reconnection requires the system bus"));
    return;
  }
  self->policy = bluez_reconnect_new (wp_context_get_g_main_context (
      WP_CONTEXT (wp_core_get_main_context (core))));
  g_signal_connect_object (self->dbus, "notify::state", G_CALLBACK (bus_changed),
      self, G_CONNECT_SWAPPED);
  bus_changed (self);
  wp_object_update_features (WP_OBJECT (self), WP_PLUGIN_FEATURE_ENABLED, 0);
}

static void
disable (WpPlugin *plugin)
{
  WpBluezReconnect *self = WP_BLUEZ_RECONNECT (plugin);

  if (self->dbus)
    g_signal_handlers_disconnect_by_data (self->dbus, self);
  g_clear_object (&self->dbus);
  g_cancellable_cancel (self->loading);
  g_clear_object (&self->loading);
  g_clear_pointer (&self->policy, bluez_reconnect_free);
}

static void
set_device (WpBluezReconnect *self, guint id, const gchar *path)
{
  if (self->policy && path)
    bluez_reconnect_device (self->policy, id, path);
}

static void
clear_devices (WpBluezReconnect *self)
{
  if (self->policy)
    bluez_reconnect_clear (self->policy);
}

static void
wp_bluez_reconnect_init (WpBluezReconnect *self)
{
}

static void
wp_bluez_reconnect_class_init (WpBluezReconnectClass *klass)
{
  WpPluginClass *plugin_class = WP_PLUGIN_CLASS (klass);
  plugin_class->enable = enable;
  plugin_class->disable = disable;
  g_signal_new_class_handler ("set-device", G_TYPE_FROM_CLASS (klass),
      G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION, G_CALLBACK (set_device),
      NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_UINT, G_TYPE_STRING);
  g_signal_new_class_handler ("clear-devices", G_TYPE_FROM_CLASS (klass),
      G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION, G_CALLBACK (clear_devices),
      NULL, NULL, NULL, G_TYPE_NONE, 0);
}

WP_PLUGIN_EXPORT WpPlugin *
wireplumber__module_init (WpCore *core, WpSpaJson *args, GError **error)
{
  return WP_PLUGIN (g_object_new (wp_bluez_reconnect_get_type (),
      "name", "bluez-reconnect", "core", core, NULL));
}
