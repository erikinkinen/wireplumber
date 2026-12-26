/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#include "call-audio-bus.h"

#define SERVICE "org.freedesktop.WirePlumber1.CallAudio"
#define OBJECT_PATH "/org/freedesktop/WirePlumber1/CallAudio"
#define ADAPTER "org.mobian_project.CallAudio"

static const gchar xml[] =
    "<node>"
    "  <interface name='" SERVICE "'>"
    "    <property name='HandsetActive' type='b' access='read'/>"
    "    <method name='Request'>"
    "      <arg type='s' name='command' direction='in'/>"
    "      <arg type='s' name='reply' direction='out'/>"
    "    </method>"
    "  </interface>"
    "</node>";

struct _CallAudioBus {
  GDBusConnection *connection;
  GMainContext *context;
  guint registration, owner, watch;
  gboolean acquired, handset;
  gchar *client;
  CallAudioRequest *pending;
  CallAudioRequestFunc request;
  CallAudioResetFunc reset;
  gpointer data;
};

struct _CallAudioRequest {
  CallAudioBus *bus;
  GDBusMethodInvocation *invocation;
  GSource *timeout;
};

static void
finish_request (CallAudioRequest * request, const gchar * reply)
{
  static const gchar * const replies[] = {
    "idle", "active speaker=0 muted=0", "active speaker=0 muted=1",
    "active speaker=1 muted=0", "active speaker=1 muted=1", NULL
  };

  request->bus->pending = NULL;
  request->bus = NULL;
  g_source_destroy (request->timeout);
  g_source_unref (request->timeout);
  if (!reply || !g_strv_contains (replies, reply))
    reply = "unavailable";
  g_dbus_method_invocation_return_value (request->invocation,
      g_variant_new ("(s)", reply));
}

void
call_audio_request_complete (CallAudioRequest * request, const gchar * reply)
{
  if (request->bus)
    finish_request (request, reply);
  g_free (request);
}

static void
reset_policy (CallAudioBus * bus)
{
  /* Detach before calling out. The policy still owns the request token. */
  if (bus->pending)
    finish_request (bus->pending, NULL);
  if (bus->reset)
    bus->reset (bus->data);
}

static gboolean
request_timeout (gpointer data)
{
  reset_policy (data);
  return G_SOURCE_REMOVE;
}

/* The display power policy can observe the confirmed output without
 * owning the call controls or learning anything about the caller. */
static GVariant *
get_property (GDBusConnection * connection, const gchar * sender,
    const gchar * path, const gchar * interface, const gchar * name,
    GError ** error, gpointer data)
{
  CallAudioBus *bus = data;

  return g_variant_new_boolean (bus->handset);
}

void
call_audio_bus_set_handset (CallAudioBus * bus, gboolean active)
{
  GVariantBuilder changes;

  if (!bus || bus->handset == active)
    return;
  bus->handset = active;
  if (!bus->acquired)
    return;
  g_variant_builder_init (&changes, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&changes, "{sv}", "HandsetActive",
      g_variant_new_boolean (active));
  g_dbus_connection_emit_signal (bus->connection, NULL, OBJECT_PATH,
      "org.freedesktop.DBus.Properties", "PropertiesChanged",
      g_variant_new ("(sa{sv}as)", SERVICE, &changes, NULL), NULL);
}

static void
method_call (GDBusConnection * connection, const gchar * sender,
    const gchar * path, const gchar * interface, const gchar * method,
    GVariant * parameters, GDBusMethodInvocation * invocation, gpointer data)
{
  static const gchar * const commands[] = {
    "status", "speaker", "auto", "mute", "unmute", NULL
  };
  CallAudioBus *bus = data;
  CallAudioRequest *request;
  const gchar *command;

  if (!bus->acquired || !sender || g_strcmp0 (sender, bus->client) ||
      g_dbus_connection_is_closed (connection)) {
    g_dbus_method_invocation_return_error_literal (invocation, G_DBUS_ERROR,
        G_DBUS_ERROR_ACCESS_DENIED, "Not the current call audio adapter");
    return;
  }
  g_variant_get (parameters, "(&s)", &command);
  if (!g_strv_contains (commands, command)) {
    g_dbus_method_invocation_return_error_literal (invocation, G_DBUS_ERROR,
        G_DBUS_ERROR_INVALID_ARGS, "Unknown call audio command");
    return;
  }
  if (bus->pending) {
    g_dbus_method_invocation_return_value (invocation,
        g_variant_new ("(s)", "unavailable"));
    return;
  }

  /* Only one operation may change or confirm the call route at a time. */
  bus->pending = request = g_new0 (CallAudioRequest, 1);
  request->bus = bus;
  request->invocation = invocation;
  request->timeout = g_timeout_source_new (3000);
  g_source_set_callback (request->timeout, request_timeout, bus, NULL);
  g_source_attach (request->timeout, bus->context);
  bus->request (request, command, bus->data);
}

static void
name_acquired (GDBusConnection * connection, const gchar * name, gpointer data)
{
  CallAudioBus *bus = data;
  bus->acquired = TRUE;
}

static void
name_lost (GDBusConnection * connection, const gchar * name, gpointer data)
{
  CallAudioBus *bus = data;
  bus->acquired = FALSE;
  reset_policy (bus);
}

static void
client_appeared (GDBusConnection * connection, const gchar * name,
    const gchar * owner, gpointer data)
{
  CallAudioBus *bus = data;
  bus->client = g_strdup (owner);
}

static void
client_vanished (GDBusConnection * connection, const gchar * name, gpointer data)
{
  CallAudioBus *bus = data;
  /* GBus alternates vanished and appeared, including direct replacements.
   * The first notification may report no adapter before D-Bus activation. */
  if (bus->client) {
    g_clear_pointer (&bus->client, g_free);
    /* The service name loss handles a closed connection. */
    if (bus->acquired && !g_dbus_connection_is_closed (bus->connection))
      reset_policy (bus);
  }
}

CallAudioBus *
call_audio_bus_new (GDBusConnection * connection, CallAudioRequestFunc request,
    CallAudioResetFunc reset, gpointer data, GError ** error)
{
  static const GDBusInterfaceVTable vtable = {
    .method_call = method_call,
    .get_property = get_property,
  };
  g_autoptr (GDBusNodeInfo) node = NULL;
  CallAudioBus *bus;

  g_return_val_if_fail (request != NULL, NULL);

  if (!g_dbus_connection_get_unique_name (connection) ||
      g_dbus_connection_is_closed (connection)) {
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
        "No session bus connection");
    return NULL;
  }
  node = g_dbus_node_info_new_for_xml (xml, error);
  if (!node)
    return NULL;

  bus = g_new0 (CallAudioBus, 1);
  bus->registration = g_dbus_connection_register_object (connection,
      OBJECT_PATH, node->interfaces[0], &vtable, bus, NULL, error);
  if (!bus->registration) {
    g_free (bus);
    return NULL;
  }

  bus->connection = g_object_ref (connection);
  bus->context = g_main_context_ref_thread_default ();
  bus->request = request;
  bus->reset = reset;
  bus->data = data;
  bus->watch = g_bus_watch_name_on_connection (connection, ADAPTER,
      G_BUS_NAME_WATCHER_FLAGS_NONE, client_appeared, client_vanished, bus, NULL);
  bus->owner = g_bus_own_name_on_connection (connection, SERVICE,
      G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE, name_acquired, name_lost, bus, NULL);
  return bus;
}

void
call_audio_bus_free (CallAudioBus * bus)
{
  if (!bus)
    return;

  g_bus_unwatch_name (bus->watch);
  g_bus_unown_name (bus->owner);
  g_dbus_connection_unregister_object (bus->connection, bus->registration);
  if (bus->acquired)
    reset_policy (bus);
  g_clear_pointer (&bus->client, g_free);
  g_main_context_unref (bus->context);
  g_object_unref (bus->connection);
  g_free (bus);
}
