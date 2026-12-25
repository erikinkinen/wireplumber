/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#include "voice-call-ucm.h"

#include <alsa/asoundlib.h>
#include <alsa/use-case.h>
#include <math.h>

/* The verb advertises the hostless control protocol. A card merely having
 * a VoiceCall verb (e.g. a conventional PCM call) is not sufficient. */
typedef struct {
  const gchar *key;
  const gchar *value;
} Control;

static const Control modem_controls[] = {
  { "route", "=CallRouteControl//VoiceCall" },
  { "alsa.card.id", "=CallCardId//VoiceCall" },
  { "route.off", "=CallRouteOff//VoiceCall" },
  { "route.earpiece", "=CallRouteEarpiece//VoiceCall" },
  { "route.headset", "=CallRouteHeadset//VoiceCall" },
  { "route.speaker", "=CallRouteSpeaker//VoiceCall" },
  { "jack", "=JackControl/Headset/VoiceCall" },
  { "mic-jack", "=CallMicrophoneJack//VoiceCall" },
  { "capture", "=CallCaptureSwitch//VoiceCall" },
  { "capture-afe", "=CallCaptureGate//VoiceCall" },
  { "volume", "=CallPlaybackVolume//VoiceCall" },
  { "playback", "=CallPlaybackSwitch//VoiceCall" },
};

static const Control ip_controls[] = {
  { "alsa.card.id", "=CallCardId//VoiceCallIP" },
  { "jack", "=JackControl/Headset/VoiceCallIP" },
  { "mic-jack", "=CallMicrophoneJack//VoiceCallIP" },
  { "ip.levels", "=CallPlaybackLevels//VoiceCallIP" },
};

static gboolean
read_controls (snd_use_case_mgr_t *ucm, WpProperties *args, const Control *keys,
    guint n_keys)
{
  for (guint i = 0; i < n_keys; i++) {
    const char *value = NULL;
    if (snd_use_case_get (ucm, keys[i].value, &value) < 0)
      return FALSE;
    wp_properties_set (args, keys[i].key, value);
    free ((char *) value);
  }
  return TRUE;
}

static gboolean
read_profiles (snd_use_case_mgr_t *ucm, WpProperties *args, const gchar *verb,
    const gchar *prefix)
{
  static const gchar *devices[] = { "Earpiece", "Speaker", "Headset" };
  g_autofree gchar *id = g_strconcat ("_devices/", verb, NULL);
  const char **list = NULL;
  gint count = snd_use_case_get_list (ucm, id, &list);
  guint found = 0;

  if (count < 0)
    return FALSE;
  for (gint i = 0; i + 1 < count; i += 2) {
    for (guint j = 0; j < G_N_ELEMENTS (devices); j++) {
      if (!g_str_equal (list[i], devices[j]))
        continue;
      g_autofree gchar *suffix = g_ascii_strdown (list[i], -1);
      g_autofree gchar *key = g_strconcat (prefix, suffix, NULL);
      /* ACP exposes mutually exclusive UCM devices as separate profiles.
       * The profile selector still verifies each name against EnumProfile. */
      wp_properties_setf (args, key, "%s (%s)", verb, list[i]);
      found |= 1u << j;
    }
  }
  snd_use_case_free_list (list, count);
  return found == (1u << G_N_ELEMENTS (devices)) - 1;
}

static gboolean
read_curve (WpProperties *args)
{
  g_auto (GStrv) levels = g_strsplit (wp_properties_get (args, "ip.levels"),
      " ", -1);
  guint n = g_strv_length (levels);
  gdouble previous = -INFINITY;

  if (n < 2 || n > 256)
    return FALSE;
  for (guint i = 0; i < n; i++) {
    gchar *end;
    gdouble db = g_ascii_strtod (levels[i], &end);
    if (end == levels[i] || *end || !isfinite (db) || db <= previous || db > 0)
      return FALSE;
    previous = db;
  }
  wp_properties_setf (args, "ip.volume.steps", "%u", n);
  return previous == 0;
}

WpProperties *
wp_voice_call_ucm_probe (WpProperties *device)
{
  const gchar *index = wp_properties_get (device, "api.alsa.card");
  const gchar *name = wp_properties_get (device, "api.alsa.card.name");
  const gchar *dev = wp_properties_get (device, "device.name");
  guint64 card;
  g_autofree gchar *hw = NULL;
  snd_use_case_mgr_t *ucm = NULL;
  g_autoptr (WpProperties) args = NULL, modem = NULL, ip = NULL;
  gboolean has_modem, has_ip;

  if (!name || !*name || !dev || !*dev || !index ||
      !g_ascii_string_to_unsigned (index, 10, 0, G_MAXINT, &card, NULL))
    return NULL;
  hw = g_strdup_printf ("hw:%u", (guint) card);
  /* Read values by exact verb. Never set a verb, device or boot sequence
   * on this handle. ACP owns the active UCM state. */
  if (snd_use_case_mgr_open (&ucm, hw) < 0)
    return NULL;
  modem = wp_properties_new_empty ();
  ip = wp_properties_new ("ip.headset", "true", "ip.speaker", "true", NULL);
  has_modem = read_controls (ucm, modem, modem_controls, G_N_ELEMENTS (modem_controls)) &&
      read_profiles (ucm, modem, "VoiceCall", "profile.");
  has_ip = read_controls (ucm, ip, ip_controls, G_N_ELEMENTS (ip_controls)) &&
      read_profiles (ucm, ip, "VoiceCallIP", "ip.profile.") && read_curve (ip);
  snd_use_case_mgr_close (ucm);
  if (!has_modem && !has_ip)
    return NULL;
  if (has_modem && has_ip) {
    const gchar *shared[] = { "alsa.card.id", "jack", "mic-jack" };
    for (guint i = 0; i < G_N_ELEMENTS (shared); i++)
      if (g_strcmp0 (wp_properties_get (modem, shared[i]),
              wp_properties_get (ip, shared[i])))
        return NULL;
  }
  args = wp_properties_new ("device.name", dev, "alsa.card.name", name, NULL);
  if (has_modem)
    wp_properties_update (args, modem);
  if (has_ip)
    wp_properties_update (args, ip);
  return g_steal_pointer (&args);
}
