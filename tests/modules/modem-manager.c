/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#include <wp/wp.h>
#include "../common/test-log.h"

#define MM "org.freedesktop.ModemManager1"
#define ROOT "/org/freedesktop/ModemManager1"
#define MODEM ROOT "/Modem/0"
#define FIRST ROOT "/Call/0"
#define SECOND ROOT "/Call/1"
#define VOICE MM ".Modem.Voice"
#define CALL MM ".Call"

static const gchar xml[] =
  "<node>"
  " <interface name='org.freedesktop.DBus.ObjectManager'>"
  "  <method name='GetManagedObjects'>"
  "   <arg type='a{oa{sa{sv}}}' direction='out'/>"
  "  </method>"
  " </interface>"
  " <interface name='" CALL "'>"
  "  <property name='State' type='i' access='read'/>"
  "  <property name='AudioPath' type='s' access='read'/>"
  " </interface>"
  " <interface name='" CALL "'>"
  "  <property name='State' type='i' access='read'/>"
  " </interface>"
  "</node>";

static void
get_objects (GDBusConnection * conn, const gchar * sender, const gchar * path,
    const gchar * iface, const gchar * method, GVariant * args,
    GDBusMethodInvocation * invocation, gpointer data)
{
  g_dbus_method_invocation_return_value (invocation, g_variant_new_parsed (
      "({objectpath '" MODEM "': {'" VOICE "': {'Calls': <[objectpath '"
      FIRST "']>}}},)"));
}

static GVariant *
get_call_property (GDBusConnection * conn, const gchar * sender,
    const gchar * path, const gchar * iface, const gchar * name,
    GError ** error, gpointer data)
{
  if (g_str_equal (name, "State"))
    return g_variant_new_int32 (4);
  return g_variant_new_string ("ip");
}

static const GDBusInterfaceVTable vtable = {
  .method_call = get_objects,
  .get_property = get_call_property,
};

static void
change (GDBusConnection * conn, const gchar * path, const gchar * iface,
    const gchar * name, GVariant * value)
{
  g_assert_true (g_dbus_connection_emit_signal (conn, NULL, path,
      "org.freedesktop.DBus.Properties", "PropertiesChanged",
      g_variant_new_parsed ("(%s, {%s: <%*>}, @as [])", iface, name, value),
      NULL));
}

static void
on_loaded (WpCore * core, GAsyncResult * res, GMainLoop * loop)
{
  g_autoptr (GError) error = NULL;
  gboolean loaded = wp_core_load_component_finish (core, res, &error);
  g_assert_no_error (error);
  g_assert_true (loaded);
  g_main_loop_quit (loop);
}

static gboolean
timed_out (gpointer data)
{
  g_error ("timed out waiting for call state");
  return G_SOURCE_REMOVE;
}

static void
expect (WpPlugin * mm, gboolean in_progress, const gchar * audio_path)
{
  guint timeout = g_timeout_add_seconds (3, timed_out, NULL);
  gboolean current;
  g_autofree gchar *path = NULL;

  g_test_message ("expect in-progress=%d path=%s", in_progress,
      audio_path ? audio_path : "(none)");
  for (;;) {
    g_object_get (mm, "voice-call-in-progress", &current,
        "voice-call-audio-path", &path, NULL);
    if (current == in_progress && g_strcmp0 (path, audio_path) == 0) {
      g_autoptr (GObject) token = NULL;
      g_object_get (mm, "voice-call-session", &token, NULL);
      g_assert_true ((token != NULL) == (audio_path != NULL));
      break;
    }
    g_clear_pointer (&path, g_free);
    g_main_context_iteration (NULL, TRUE);
  }
  g_source_remove (timeout);
}

static void
count_signal (guint * count)
{
  (*count)++;
}

static void
test_calls (void)
{
  g_autoptr (GMainLoop) loop = g_main_loop_new (NULL, FALSE);
  g_autoptr (WpCore) core = wp_core_new (NULL, NULL, NULL);
  g_autoptr (GTestDBus) bus = g_test_dbus_new (G_TEST_DBUS_NONE);
  g_autoptr (GDBusNodeInfo) node = g_dbus_node_info_new_for_xml (xml, NULL);
  g_autoptr (GDBusConnection) conn = NULL;
  g_autoptr (WpPlugin) mm = NULL;
  g_autoptr (WpSpaJson) args = wp_spa_json_new_from_string (
      "{ plugin.name = system-dbus-connection }");
  guint owner, starts = 0, stops = 0;
  g_autoptr (GObject) initial = NULL;
  g_autoptr (GObject) resumed = NULL;
  g_autoptr (GObject) replaced = NULL;
  gboolean setup;
  const gchar *paths[] = { FIRST, SECOND, NULL };

  g_test_dbus_up (bus);
  /* The module sees the system plugin name, but only the private session bus. */
  conn = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
  g_assert_nonnull (conn);
  g_assert_true (g_dbus_connection_register_object (conn, ROOT,
      node->interfaces[0], &vtable, NULL, NULL, NULL));
  g_assert_true (g_dbus_connection_register_object (conn, FIRST,
      node->interfaces[1], &vtable, NULL, NULL, NULL));
  g_assert_true (g_dbus_connection_register_object (conn, SECOND,
      node->interfaces[2], &vtable, NULL, NULL, NULL));
  owner = g_bus_own_name_on_connection (conn, MM, 0, NULL, NULL, NULL, NULL);

  wp_core_load_component (core, "libwireplumber-module-dbus-connection",
      "module", args, NULL, NULL, (GAsyncReadyCallback) on_loaded, loop);
  g_main_loop_run (loop);
  wp_core_load_component (core, "libwireplumber-module-modem-manager",
      "module", NULL, NULL, NULL, (GAsyncReadyCallback) on_loaded, loop);
  g_main_loop_run (loop);
  mm = wp_plugin_find (core, "modem-manager");
  g_assert_nonnull (mm);
  expect (mm, TRUE, "ip");
  g_object_get (mm, "voice-call-session", &initial,
      "voice-call-observed-setup", &setup, NULL);
  g_assert_nonnull (initial);
  g_assert_false (setup);
  g_signal_connect_swapped (mm, "voice-call-start", G_CALLBACK (count_signal),
      &starts);
  g_signal_connect_swapped (mm, "voice-call-stop", G_CALLBACK (count_signal),
      &stops);

  /* Hold, resume, and change the path without a corresponding state signal. */
  change (conn, FIRST, CALL, "State", g_variant_new_int32 (5));
  expect (mm, FALSE, NULL);
  change (conn, FIRST, CALL, "State", g_variant_new_int32 (4));
  expect (mm, TRUE, "ip");
  change (conn, FIRST, CALL, "AudioPath", g_variant_new_string ("modem"));
  expect (mm, TRUE, "modem");

  g_object_get (mm, "voice-call-session", &resumed, NULL);
  g_assert_true (initial == resumed);

  /* A provider may withdraw before the native call starts dialing. */
  change (conn, FIRST, CALL, "State", g_variant_new_int32 (0));
  expect (mm, FALSE, NULL);
  change (conn, FIRST, CALL, "AudioPath", g_variant_new_string ("ip"));
  change (conn, FIRST, CALL, "AudioPath", g_variant_new_string ("modem"));
  change (conn, FIRST, CALL, "State", g_variant_new_int32 (1));
  expect (mm, TRUE, NULL);
  change (conn, FIRST, CALL, "State", g_variant_new_int32 (4));
  expect (mm, TRUE, "modem");

  g_object_get (mm, "voice-call-observed-setup", &setup, NULL);
  g_assert_true (setup);

  /* The second call has no AudioPath. Ensure both calls have actually
   * loaded by holding the first and requiring the second to stay active. */
  change (conn, MODEM, VOICE, "Calls", g_variant_new_objv (paths, 2));
  expect (mm, TRUE, NULL);
  change (conn, FIRST, CALL, "State", g_variant_new_int32 (5));
  change (conn, SECOND, CALL, "State", g_variant_new_int32 (5));
  expect (mm, FALSE, NULL);
  change (conn, SECOND, CALL, "State", g_variant_new_int32 (4));
  expect (mm, TRUE, NULL);
  change (conn, FIRST, CALL, "State", g_variant_new_int32 (4));
  change (conn, MODEM, VOICE, "Calls", g_variant_new_objv (paths, 1));
  expect (mm, TRUE, "modem");
  change (conn, MODEM, VOICE, "Calls", g_variant_new_objv (paths, 0));
  expect (mm, FALSE, NULL);
  change (conn, MODEM, VOICE, "Calls", g_variant_new_objv (paths + 1, 1));
  expect (mm, TRUE, NULL);

  g_bus_unown_name (owner);
  expect (mm, FALSE, NULL);
  owner = g_bus_own_name_on_connection (conn, MM, 0, NULL, NULL, NULL, NULL);
  expect (mm, TRUE, "ip");
  g_object_get (mm, "voice-call-session", &replaced,
      "voice-call-observed-setup", &setup, NULL);
  g_assert_nonnull (replaced);
  g_assert_true (initial != replaced);
  g_assert_false (setup);
  g_bus_unown_name (owner);
  expect (mm, FALSE, NULL);
  g_assert_cmpuint (starts, ==, 5);
  g_assert_cmpuint (stops, ==, 6);

  g_clear_object (&mm);
  g_clear_object (&conn);
  g_clear_object (&core);
  g_test_dbus_down (bus);
}

int
main (gint argc, gchar *argv[])
{
  g_test_init (&argc, &argv, NULL);
  wp_init (WP_INIT_ALL);
  g_test_add_func ("/wp/modem-manager/calls", test_calls);
  return g_test_run ();
}
