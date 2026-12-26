/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#include "call-audio-bus.h"

#define SERVICE "org.freedesktop.WirePlumber1.CallAudio"
#define OBJECT_PATH "/org/freedesktop/WirePlumber1/CallAudio"
#define ADAPTER "org.mobian_project.CallAudio"
#define DAEMON "org.freedesktop.DBus"
#define DAEMON_PATH "/org/freedesktop/DBus"
#define MUTED "active speaker=0 muted=1"
#define LIVE "active speaker=1 muted=0"

typedef struct {
  guint requests, resets;
  const gchar *expected, *reply;
  gboolean defer, cancel;
  CallAudioRequest *token;
} Policy;

static void
request (CallAudioRequest * token, const gchar * command, gpointer data)
{
  Policy *p = data;
  g_assert_cmpstr (command, ==, p->expected);
  p->requests++;
  if (p->defer) {
    g_assert_null (p->token);
    p->token = token;
  } else {
    call_audio_request_complete (token, p->reply);
  }
}

static void
reset (gpointer data)
{
  Policy *p = data;
  p->resets++;
  if (p->cancel && p->token)
    call_audio_request_complete (g_steal_pointer (&p->token), NULL);
}

static GDBusConnection *
connect_peer (GTestDBus * daemon)
{
  g_autoptr (GError) error = NULL;
  GDBusConnection *peer = g_dbus_connection_new_for_address_sync (
      g_test_dbus_get_bus_address (daemon),
      G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
      G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);
  g_assert_no_error (error);
  g_dbus_connection_set_exit_on_close (peer, FALSE);
  return peer;
}

static void
adapter_name (GDBusConnection * peer, gboolean own)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) value = g_dbus_connection_call_sync (peer, DAEMON,
      DAEMON_PATH, DAEMON, own ? "RequestName" : "ReleaseName",
      own ? g_variant_new ("(su)", ADAPTER, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE |
          G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT |
          G_BUS_NAME_OWNER_FLAGS_REPLACE) : g_variant_new ("(s)", ADAPTER),
      G_VARIANT_TYPE ("(u)"), G_DBUS_CALL_FLAGS_NO_AUTO_START,
      1000, NULL, &error);
  guint result;
  g_assert_no_error (error);
  g_variant_get (value, "(u)", &result);
  g_assert_cmpuint (result, ==, 1);
}

/* Use a non-default context to catch timers attached to the wrong loop. */
#define WAIT_FOR(condition) G_STMT_START { \
    gint64 end = g_get_monotonic_time () + 6 * G_TIME_SPAN_SECOND; \
    while (!(condition) && g_get_monotonic_time () < end) { \
      if (!g_main_context_iteration (g_main_context_get_thread_default (), FALSE)) \
        g_usleep (1000); \
    } \
    g_assert_true (condition); \
  } G_STMT_END

static void
done (GObject * source, GAsyncResult * result, gpointer data)
{
  GAsyncResult **slot = data;
  g_assert_null (*slot);
  *slot = g_object_ref (result);
}

/* RequestName and GetNameOwner are asynchronous. Send a message behind
 * both on the same connection before addressing its well-known name. */
static void
barrier (GDBusConnection * wp)
{
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GVariant) value = NULL;
  g_autoptr (GError) error = NULL;

  g_dbus_connection_call (wp, DAEMON, DAEMON_PATH, DAEMON, "GetId", NULL,
      G_VARIANT_TYPE ("(s)"), G_DBUS_CALL_FLAGS_NO_AUTO_START,
      5000, NULL, done, &result);
  WAIT_FOR (result != NULL);
  value = g_dbus_connection_call_finish (wp, result, &error);
  g_assert_no_error (error);
}

static void
start (GDBusConnection * peer, const gchar * destination, const gchar * command,
    GAsyncResult ** slot)
{
  g_dbus_connection_call (peer, destination, OBJECT_PATH, SERVICE, "Request",
      g_variant_new ("(s)", command), G_VARIANT_TYPE ("(s)"),
      G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000, NULL, done, slot);
}

static void
expect (GDBusConnection * peer, GAsyncResult ** slot, const gchar * reply,
    gint error_code)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) value = NULL;
  const gchar *actual;

  WAIT_FOR (*slot != NULL);
  value = g_dbus_connection_call_finish (peer, *slot, &error);
  g_clear_object (slot);
  if (!reply) {
    g_assert_error (error, G_DBUS_ERROR, error_code);
    return;
  }
  g_assert_no_error (error);
  g_variant_get (value, "(&s)", &actual);
  g_assert_cmpstr (actual, ==, reply);
}

static void
check (GDBusConnection * peer, const gchar * command, const gchar * reply,
    gint error_code)
{
  GAsyncResult *result = NULL;
  start (peer, SERVICE, command, &result);
  expect (peer, &result, reply, error_code);
}

static gboolean
handset (GDBusConnection *peer)
{
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GVariant) value = NULL, flag = NULL;
  g_autoptr (GError) error = NULL;

  g_dbus_connection_call (peer, SERVICE, OBJECT_PATH,
      "org.freedesktop.DBus.Properties", "Get",
      g_variant_new ("(ss)", SERVICE, "HandsetActive"), G_VARIANT_TYPE ("(v)"),
      G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, NULL, done, &result);
  WAIT_FOR (result != NULL);
  value = g_dbus_connection_call_finish (peer, result, &error);
  g_assert_no_error (error);
  g_variant_get (value, "(v)", &flag);
  return g_variant_get_boolean (flag);
}

static void
changed (GDBusConnection *connection, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *name, GVariant *params, gpointer data)
{
  guint *count = data;
  g_autoptr (GVariant) dict = g_variant_get_child_value (params, 1);
  gboolean active;

  g_assert_true (g_variant_lookup (dict, "HandsetActive", "b", &active));
  g_assert_cmpint (active, ==, *count == 0);
  (*count)++;
}

static void
test_bus (GTestDBus * daemon)
{
  g_autoptr (GDBusConnection) wp = connect_peer (daemon);
  g_autoptr (GDBusConnection) first = connect_peer (daemon);
  g_autoptr (GDBusConnection) second = connect_peer (daemon);
  g_autoptr (GDBusConnection) other = connect_peer (daemon);
  g_autoptr (GError) error = NULL;
  GAsyncResult *pending = NULL, *result = NULL;
  Policy p = { .expected = "status", .reply = "idle" }, losing = { 0 };
  CallAudioBus *bus, *conflict;
  CallAudioRequest *stale;
  guint resets;

  bus = call_audio_bus_new (wp, request, reset, &p, &error);
  g_assert_no_error (error);
  g_assert_nonnull (bus);
  barrier (wp);
  guint count = 0;
  guint watch = g_dbus_connection_signal_subscribe (second, SERVICE,
      "org.freedesktop.DBus.Properties", "PropertiesChanged", OBJECT_PATH,
      SERVICE, G_DBUS_SIGNAL_FLAGS_NONE, changed, &count, NULL);
  g_assert_false (handset (second));
  call_audio_bus_set_handset (bus, TRUE);
  call_audio_bus_set_handset (bus, TRUE);
  g_assert_true (handset (second));
  call_audio_bus_set_handset (bus, FALSE);
  g_assert_false (handset (second));
  WAIT_FOR (count == 2);
  g_dbus_connection_signal_unsubscribe (second, watch);
  g_test_message ("Read-only handset state, one signal per transition");
  g_assert_null (call_audio_bus_new (wp, request, reset, &p, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS);
  g_clear_error (&error);
  check (first, "status", NULL, G_DBUS_ERROR_ACCESS_DENIED);
  g_assert_cmpuint (p.requests, ==, 0);
  g_assert_cmpuint (p.resets, ==, 0);

  adapter_name (first, TRUE);
  start (first, g_dbus_connection_get_unique_name (wp), "status", &result);
  expect (first, &result, "idle", 0);
  check (second, "unmute", NULL, G_DBUS_ERROR_ACCESS_DENIED);
  check (first, "unmute ", NULL, G_DBUS_ERROR_INVALID_ARGS);
  g_assert_cmpuint (p.requests, ==, 1);
  p.expected = "speaker";
  p.reply = LIVE;
  check (first, "speaker", LIVE, 0);
  p.expected = "mute";
  p.reply = "active speaker=1 muted=1";
  check (first, "mute", p.reply, 0);
  p.expected = "auto";
  p.reply = NULL;
  check (first, "auto", "unavailable", 0);
  p.reply = "active speaker=1 muted=2";
  check (first, "auto", "unavailable", 0);
  g_test_message ("Owner only, strict commands and confirmed replies");

  /* A name conflict must not be bypassed by addressing the unique name. */
  conflict = call_audio_bus_new (other, request, reset, &losing, &error);
  g_assert_no_error (error);
  WAIT_FOR (losing.resets == 1);
  start (first, g_dbus_connection_get_unique_name (other), "status", &result);
  expect (first, &result, NULL, G_DBUS_ERROR_ACCESS_DENIED);
  g_assert_cmpuint (losing.requests, ==, 0);

  p.defer = TRUE;
  p.expected = "unmute";
  start (first, SERVICE, "unmute", &pending);
  WAIT_FOR (p.token != NULL);
  check (first, "speaker", "unavailable", 0);
  g_assert_null (pending);
  stale = g_steal_pointer (&p.token);
  adapter_name (second, TRUE);
  check (first, "unmute", NULL, G_DBUS_ERROR_ACCESS_DENIED);
  expect (first, &pending, "unavailable", 0);
  g_assert_cmpuint (p.resets, ==, 1);

  p.expected = "mute";
  start (second, SERVICE, "mute", &pending);
  WAIT_FOR (p.token != NULL);
  call_audio_request_complete (stale, LIVE);
  check (second, "status", "unavailable", 0);
  g_assert_null (pending);
  call_audio_request_complete (g_steal_pointer (&p.token), MUTED);
  expect (second, &pending, MUTED, 0);
  g_test_message ("Busy, owner replacement and stale asynchronous completion");

  p.cancel = TRUE;
  start (second, SERVICE, "mute", &pending);
  WAIT_FOR (p.token != NULL);
  adapter_name (second, FALSE);
  expect (second, &pending, "unavailable", 0);
  g_assert_null (p.token);
  g_assert_cmpuint (p.resets, ==, 2);
  check (second, "mute", NULL, G_DBUS_ERROR_ACCESS_DENIED);
  adapter_name (first, TRUE);
  start (first, SERVICE, "mute", &pending);
  WAIT_FOR (p.token != NULL);
  expect (first, &pending, "unavailable", 0);
  g_assert_null (p.token);
  g_assert_cmpuint (p.resets, ==, 3);
  g_test_message ("Owner release and 3-second deadline cancel pending work");

  p.cancel = FALSE;
  start (first, SERVICE, "mute", &pending);
  WAIT_FOR (p.token != NULL);
  call_audio_bus_free (bus);
  expect (first, &pending, "unavailable", 0);
  g_assert_cmpuint (p.resets, ==, 4);
  call_audio_request_complete (g_steal_pointer (&p.token), LIVE);
  check (first, "status", NULL, G_DBUS_ERROR_NAME_HAS_NO_OWNER);
  call_audio_bus_free (conflict);

  /* Re-register with a pre-existing adapter and kill the session transport. */
  bus = call_audio_bus_new (wp, request, reset, &p, &error);
  g_assert_no_error (error);
  barrier (wp);
  start (first, SERVICE, "mute", &pending);
  WAIT_FOR (p.token != NULL);
  resets = p.resets;
  g_assert_true (g_dbus_connection_close_sync (wp, NULL, &error));
  g_assert_no_error (error);
  WAIT_FOR (p.resets > resets);
  expect (first, &pending, NULL, G_DBUS_ERROR_NO_REPLY);
  call_audio_bus_free (bus);
  g_assert_cmpuint (p.resets, ==, resets + 1);
  call_audio_request_complete (g_steal_pointer (&p.token), LIVE);
  g_assert_null (call_audio_bus_new (wp, request, reset, &p, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED);
  g_test_message ("Conflict, teardown, late reply, reconnect and bus loss");

  g_clear_error (&error);
  bus = call_audio_bus_new (other, request, reset, &p, &error);
  g_assert_no_error (error);
  barrier (other);
  resets = p.resets;
  g_assert_true (g_dbus_connection_close_sync (first, NULL, &error));
  g_assert_no_error (error);
  WAIT_FOR (p.resets == resets + 1);
  check (second, "unmute", NULL, G_DBUS_ERROR_ACCESS_DENIED);
  call_audio_bus_free (bus);
  bus = call_audio_bus_new (other, request, reset, &p, &error);
  g_assert_no_error (error);
  call_audio_bus_free (bus);
  barrier (other);
  check (second, "status", NULL, G_DBUS_ERROR_NAME_HAS_NO_OWNER);
  g_test_message ("Client disconnect and teardown during registration");
}

static void
test_private (void)
{
  g_autoptr (GTestDBus) daemon = NULL;
  g_autoptr (GMainContext) context = g_main_context_new ();

  daemon = g_test_dbus_new (G_TEST_DBUS_NONE);
  if (g_getenv ("TEST_SERVICES"))
    g_test_dbus_add_service_dir (daemon, g_getenv ("TEST_SERVICES"));
  g_test_dbus_up (daemon);
  g_main_context_push_thread_default (context);
  test_bus (daemon);
  while (g_main_context_iteration (context, FALSE))
    ;
  g_main_context_pop_thread_default (context);
  g_test_dbus_down (daemon);
}

int
main (int argc, char ** argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/call-audio/private", test_private);
  return g_test_run ();
}
