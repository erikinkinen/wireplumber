/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#include "bluez-reconnect.h"

#define DEVICE "org.bluez.Device1"
#define ADAPTER "org.bluez.Adapter1"
#define SINK "0000110b-0000-1000-8000-00805f9b34fb"

/* Delays between attempts, in seconds. Leave time for a BR/EDR page to
 * complete. No discovery, periodic polling or wake alarms. */
static const guint delays[] = { 3, 20, 45, 90 };

typedef enum {
  RETRY_ALLOWED, WAIT_REASON, STOPPED, WAIT_POWER_OFF, WAIT_POWER_ON
} RetryState;

typedef enum {
  POWER_MISSING, POWER_OFF, POWER_DISABLING, POWER_OTHER, POWER_ON, POWER_LEGACY
} AdapterPower;

typedef struct {
  gchar *path;
  guint attempts, initial_delay;
  gboolean powered, connected, resume, sighting_used;
  RetryState retry;
  gint64 connected_since, last_attempt;
} Speaker;

struct _BluezReconnect {
  GMainContext *context;
  GDBusObjectManager *manager;
  GHashTable *devices;
  GSource *timer;
  Speaker *target;
  guint sleep_id;
  gboolean sleeping;
};

static void update (BluezReconnect *self);

static void
cancel (BluezReconnect *self)
{
  if (self->timer) {
    g_source_destroy (self->timer);
    g_clear_pointer (&self->timer, g_source_unref);
  }
  self->target = NULL;
}

static gboolean
flag (GDBusProxy *proxy, const gchar *name, gboolean expected)
{
  g_autoptr (GVariant) value = g_dbus_proxy_get_cached_property (proxy, name);

  return value && g_variant_is_of_type (value, G_VARIANT_TYPE_BOOLEAN) &&
      g_variant_get_boolean (value) == expected;
}

static AdapterPower
adapter_power (BluezReconnect *self, GDBusProxy *device)
{
  g_autoptr (GVariant) path = g_dbus_proxy_get_cached_property (device, "Adapter");
  g_autoptr (GVariant) state = NULL;
  g_autoptr (GDBusInterface) adapter = NULL;
  GDBusProxy *proxy;
  const gchar *name;

  if (!path || !g_variant_is_of_type (path, G_VARIANT_TYPE_OBJECT_PATH))
    return POWER_MISSING;
  adapter = g_dbus_object_manager_get_interface (self->manager,
      g_variant_get_string (path, NULL), ADAPTER);
  if (!adapter)
    return POWER_MISSING;
  proxy = G_DBUS_PROXY (adapter);
  if (!flag (proxy, "Powered", TRUE))
    return flag (proxy, "Powered", FALSE) ? POWER_OFF : POWER_MISSING;
  state = g_dbus_proxy_get_cached_property (proxy, "PowerState");
  if (!state)
    return POWER_LEGACY;
  if (!g_variant_is_of_type (state, G_VARIANT_TYPE_STRING))
    return POWER_OTHER;
  name = g_variant_get_string (state, NULL);
  if (g_str_equal (name, "on-disabling"))
    return POWER_DISABLING;
  return g_str_equal (name, "on") ? POWER_ON : POWER_OTHER;
}

static gboolean
is_sink (GDBusProxy *device)
{
  g_autoptr (GVariant) uuids = g_dbus_proxy_get_cached_property (device, "UUIDs");
  GVariantIter iter;
  const gchar *uuid;

  if (!uuids || !g_variant_is_of_type (uuids, G_VARIANT_TYPE_STRING_ARRAY))
    return FALSE;
  g_variant_iter_init (&iter, uuids);
  while (g_variant_iter_next (&iter, "&s", &uuid))
    if (g_ascii_strcasecmp (uuid, SINK) == 0)
      return TRUE;
  return FALSE;
}

/* A speaker managed by an explicit SPA rule, or still awaiting enumeration,
 * must not become a target here. Its active link still vetoes another page. */
static gboolean
has_connected_sink (BluezReconnect *self)
{
  g_autolist (GDBusObject) objects =
      g_dbus_object_manager_get_objects (self->manager);

  for (GList *l = objects; l; l = l->next) {
    g_autoptr (GDBusInterface) iface =
        g_dbus_object_get_interface (l->data, DEVICE);
    if (iface && flag (G_DBUS_PROXY (iface), "Connected", TRUE) &&
        is_sink (G_DBUS_PROXY (iface)))
      return TRUE;
  }
  return FALSE;
}

/* Only consider devices admitted by the active SPA monitor and its rules.
 * If several trusted sinks exist, let the user choose one. */
static Speaker *
candidate (BluezReconnect *self)
{
  GHashTableIter iter;
  gpointer value;
  Speaker *only = NULL;
  guint sinks = 0;
  gint64 now = g_get_monotonic_time ();

  if (!self->manager || self->sleeping)
    return NULL;
  g_hash_table_iter_init (&iter, self->devices);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    Speaker *s = value;
    g_autoptr (GDBusInterface) iface = g_dbus_object_manager_get_interface (
        self->manager, s->path, DEVICE);
    GDBusProxy *device = iface ? G_DBUS_PROXY (iface) : NULL;
    AdapterPower power = device ? adapter_power (self, device) : POWER_MISSING;

    /* BlueZ queues on-disabling before requesting power down. Only a
     * speaker still connected at that point can survive a Local reason.
     * Require an actual off/on cycle, as the request can also fail. */
    if (power == POWER_DISABLING && s->connected && s->retry == WAIT_REASON)
      s->retry = WAIT_POWER_OFF;
    if (power == POWER_DISABLING || power == POWER_OTHER)
      continue;
    if ((power == POWER_MISSING || power == POWER_LEGACY) &&
        (s->retry == WAIT_POWER_ON || s->retry == WAIT_POWER_OFF))
      s->retry = STOPPED;
    if (power == POWER_MISSING || power == POWER_OFF) {
      if (s->retry == WAIT_POWER_OFF)
        s->retry = WAIT_POWER_ON;
      else if (s->connected && s->retry == WAIT_REASON)
        s->retry = RETRY_ALLOWED;
      s->powered = s->connected = FALSE;
      continue;
    }
    if (s->retry == WAIT_POWER_ON) {
      s->initial_delay = 0;
      s->retry = RETRY_ALLOWED;
    } else if (s->retry == WAIT_POWER_OFF) {
      s->retry = WAIT_REASON;
    }
    if (!s->powered) {
      s->attempts = 0;
      s->sighting_used = FALSE;
      s->powered = TRUE;
    }
    if (!is_sink (device))
      continue;
    if (flag (device, "Connected", TRUE)) {
      if (!s->connected) {
        s->connected = TRUE;
        s->connected_since = now;
        /* Wait for BlueZ to distinguish link loss from a local disconnect. */
        s->retry = WAIT_REASON;
      }
      sinks++;
      continue;
    }
    if (!flag (device, "Connected", FALSE))
      continue;
    if (s->connected && now - s->connected_since >= 30 * G_TIME_SPAN_SECOND) {
      s->attempts = 0;
      s->sighting_used = FALSE;
    }
    s->connected = FALSE;
    if (!flag (device, "Paired", TRUE) || !flag (device, "Bonded", TRUE) ||
        !flag (device, "Trusted", TRUE) || !flag (device, "Blocked", FALSE))
      continue;
    sinks++;
    only = s;
  }
  return sinks == 1 && only && only->retry == RETRY_ALLOWED &&
      only->attempts < G_N_ELEMENTS (delays) &&
      !has_connected_sink (self) ? only : NULL;
}

static gboolean
attempt (gpointer data)
{
  BluezReconnect *self = data;
  Speaker *s = self->target;
  g_autofree gchar *owner = NULL;

  cancel (self);
  if (s && candidate (self) == s) {
    GDBusObjectManagerClient *manager = G_DBUS_OBJECT_MANAGER_CLIENT (self->manager);
    owner = g_dbus_object_manager_client_get_name_owner (manager);
    if (!owner)
      return G_SOURCE_REMOVE;
    s->attempts++;
    s->initial_delay = 0;
    s->last_attempt = g_get_monotonic_time ();
    /* A reply alone does not mean that audio is usable. Connected and
     * Disconnected from this owner govern cancellation and retries. */
    g_dbus_connection_call (g_dbus_object_manager_client_get_connection (manager),
        owner, s->path, DEVICE, "ConnectProfile", g_variant_new ("(s)", SINK),
        NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 15000, NULL, NULL, NULL);
  }
  update (self);
  return G_SOURCE_REMOVE;
}

static void
update (BluezReconnect *self)
{
  Speaker *s = candidate (self);
  guint delay;

  if (s == self->target)
    return;
  cancel (self);
  if (!s)
    return;
  delay = MAX (s->sighting_used ? delays[0] : delays[s->attempts],
      s->initial_delay);
  self->target = s;
  self->timer = g_timeout_source_new_seconds (delay);
  g_source_set_callback (self->timer, attempt, self, NULL);
  g_source_attach (self->timer, self->context);
}

static Speaker *
find_speaker (BluezReconnect *self, GDBusProxy *device)
{
  GHashTableIter iter;
  gpointer value;

  g_hash_table_iter_init (&iter, self->devices);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    Speaker *s = value;
    if (g_str_equal (s->path, g_dbus_proxy_get_object_path (device)))
      return s;
  }
  return NULL;
}

static void
changed (GDBusObjectManagerClient *manager, GDBusObjectProxy *object,
    GDBusProxy *proxy, GVariant *changes, const gchar *const *invalidated,
    BluezReconnect *self)
{
  const gchar *iface = g_dbus_proxy_get_interface_name (proxy);
  gint16 rssi;

  if (g_str_equal (iface, DEVICE)) {
    Speaker *s = find_speaker (self, proxy);
    /* A later sighting during someone else's discovery can justify one
     * additional attempt. Never start discovery or override a local stop. */
    if (s && s->attempts == G_N_ELEMENTS (delays) && !s->sighting_used &&
        g_variant_lookup (changes, "RSSI", "n", &rssi) &&
        g_get_monotonic_time () - s->last_attempt >= 5 * G_TIME_SPAN_MINUTE) {
      s->sighting_used = TRUE;
      s->attempts--;
    }
  } else if (!g_str_equal (iface, ADAPTER)) {
    return;
  }
  update (self);
}

static void
disconnected (GDBusObjectManagerClient *manager, GDBusObjectProxy *object,
    GDBusProxy *proxy, const gchar *sender, const gchar *signal,
    GVariant *parameters, BluezReconnect *self)
{
  const gchar *reason;
  Speaker *s;

  if (!g_str_equal (signal, "Disconnected") ||
      !g_str_equal (g_dbus_proxy_get_interface_name (proxy), DEVICE) ||
      !g_variant_is_of_type (parameters, G_VARIANT_TYPE ("(ss)")))
    return;
  s = find_speaker (self, proxy);
  if (!s || s->retry == STOPPED)
    return;
  g_variant_get_child (parameters, 0, "&s", &reason);
  if (g_str_equal (reason, "org.bluez.Reason.Remote"))
    s->initial_delay = 3;
  else if (g_str_equal (reason, "org.bluez.Reason.Suspend"))
    s->initial_delay = 12;
  else if (g_str_equal (reason, "org.bluez.Reason.Timeout"))
    s->initial_delay = 240; /* BlueZ's policy already handles supervision loss */
  else {
    if (!g_str_equal (reason, "org.bluez.Reason.Local") ||
        (s->retry != WAIT_POWER_OFF && s->retry != WAIT_POWER_ON))
      s->retry = STOPPED;
    s->resume = FALSE;
    update (self);
    return;
  }
  s->retry = RETRY_ALLOWED;
  /* A late reason can arrive after resume has armed a shorter fallback.
   * Extend that deadline without bringing an existing backoff forward. */
  if (s == self->target) {
    gint64 until = g_get_monotonic_time () + s->initial_delay * G_TIME_SPAN_SECOND;
    if (g_source_get_ready_time (self->timer) < until)
      g_source_set_ready_time (self->timer, until);
  }
  update (self);
}

static void
sleep_changed (GDBusConnection *conn, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *name, GVariant *args, gpointer data)
{
  BluezReconnect *self = data;
  GHashTableIter iter;
  gpointer value;
  gboolean sleep;

  if (!g_variant_is_of_type (args, G_VARIANT_TYPE ("(b)")))
    return;
  g_variant_get (args, "(b)", &sleep);
  if (self->sleeping == sleep)
    return;
  self->sleeping = sleep;
  g_hash_table_iter_init (&iter, self->devices);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    Speaker *s = value;
    if (sleep) {
      s->resume = s->connected && s->retry == WAIT_REASON;
    } else if (s->resume) {
      s->retry = RETRY_ALLOWED;
      s->resume = FALSE;
      s->connected = FALSE; /* Re-check a retained link after the sleep gap. */
      s->attempts = 0;
      s->sighting_used = FALSE;
      s->initial_delay = MAX (s->initial_delay, 12u);
    }
  }
  update (self);
}

void
bluez_reconnect_set_manager (BluezReconnect *self, GDBusObjectManager *manager)
{
  GDBusConnection *bus;

  cancel (self);
  if (self->manager) {
    GHashTableIter iter;
    gpointer value;

    /* A replacement bus cannot complete the previous owner's transition. */
    g_hash_table_iter_init (&iter, self->devices);
    while (g_hash_table_iter_next (&iter, NULL, &value)) {
      Speaker *s = value;
      if (s->retry == WAIT_POWER_OFF || s->retry == WAIT_POWER_ON)
        s->retry = STOPPED;
    }
    bus = g_dbus_object_manager_client_get_connection (
        G_DBUS_OBJECT_MANAGER_CLIENT (self->manager));
    g_dbus_connection_signal_unsubscribe (bus, self->sleep_id);
    g_signal_handlers_disconnect_by_data (self->manager, self);
    g_clear_object (&self->manager);
    self->sleeping = FALSE;
  }
  if (!manager)
    return;
  self->manager = g_object_ref (manager);
  bus = g_dbus_object_manager_client_get_connection (
      G_DBUS_OBJECT_MANAGER_CLIENT (manager));
  self->sleep_id = g_dbus_connection_signal_subscribe (bus,
      "org.freedesktop.login1", "org.freedesktop.login1.Manager",
      "PrepareForSleep", "/org/freedesktop/login1", NULL,
      G_DBUS_SIGNAL_FLAGS_NONE, sleep_changed, self, NULL);
  g_signal_connect_swapped (manager, "object-added", G_CALLBACK (update), self);
  g_signal_connect_swapped (manager, "object-removed", G_CALLBACK (update), self);
  g_signal_connect_swapped (manager, "notify::name-owner", G_CALLBACK (update), self);
  g_signal_connect (manager, "interface-proxy-properties-changed",
      G_CALLBACK (changed), self);
  g_signal_connect (manager, "interface-proxy-signal",
      G_CALLBACK (disconnected), self);
  update (self);
}

static void
speaker_free (gpointer data)
{
  Speaker *s = data;
  g_free (s->path);
  g_free (s);
}

BluezReconnect *
bluez_reconnect_new (GMainContext *context)
{
  BluezReconnect *self = g_new0 (BluezReconnect, 1);
  self->context = g_main_context_ref (context);
  self->devices = g_hash_table_new_full (NULL, NULL, NULL, speaker_free);
  return self;
}

void
bluez_reconnect_device (BluezReconnect *self, guint id, const gchar *path)
{
  gpointer key = GUINT_TO_POINTER (id);
  Speaker *s = g_hash_table_lookup (self->devices, key);

  if (s && g_str_equal (s->path, path))
    return;
  if (s && self->target == s)
    cancel (self);
  g_hash_table_remove (self->devices, key);
  if (g_variant_is_object_path (path) && g_str_has_prefix (path, "/org/bluez/")) {
    s = g_new0 (Speaker, 1);
    s->path = g_strdup (path);
    g_hash_table_insert (self->devices, key, s);
  }
  update (self);
}

void
bluez_reconnect_clear (BluezReconnect *self)
{
  cancel (self);
  g_hash_table_remove_all (self->devices);
}

void
bluez_reconnect_free (BluezReconnect *self)
{
  bluez_reconnect_set_manager (self, NULL);
  g_hash_table_unref (self->devices);
  g_main_context_unref (self->context);
  g_free (self);
}
