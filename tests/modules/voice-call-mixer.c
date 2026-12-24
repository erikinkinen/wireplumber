/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

/* libasound's in-memory control plugin. No card, mixer or PCM is opened. */
#include "voice-call-mixer.h"

#include <alsa/asoundlib.h>
#include <alsa/control_external.h>
#include <errno.h>

#define OFF WP_VOICE_CALL_ROUTE_OFF
#define EAR WP_VOICE_CALL_ROUTE_EARPIECE
#define JACK WP_VOICE_CALL_ROUTE_HEADSET
#define SPK WP_VOICE_CALL_ROUTE_SPEAKER

static const WpVoiceCallMixerConfig config = {
  .card_id = "Yggdrasil", .card_name = "Yggdrasil",
  .headphone = "Headphone Jack", .microphone = "Headset Mic Jack",
  .route = "MD1 Speech Route",
  .capture = "MD1 Voice Capture Switch", .afe_capture = "MD1 Capture Switch",
  .volume = "MD1 Voice Playback Volume", .playback = "MD1 Voice Playback Switch",
  .routes = { "Off", "Earpiece", "Headset", "Speaker" },
};

enum { ROUTE, HP, MIC, CAP, AFE, VOL, PLAY, N_CONTROLS };
enum { OK, WRONG_ID, WRONG_NAME, LOST_JACK, LOST_MIC, MOVED, STALE_CAPTURE,
  STALE_AFE, WRITE_FAILED, FAILED_READBACK, STUCK_MANAGED, BOTH_STUCK,
  NO_ROUTE_OFF, WRONG_TYPE, INACTIVE, WIDE, DISAPPEARED, READONLY, BAD_ITEM,
  MISSING_VOLUME, STALE_VOLUME, MOVED_VOLUME, READONLY_VOLUME };
/* Deliberately different hardware and policy route ordering. */
static const WpVoiceCallRoute order[] = { SPK, OFF, JACK, EAR };
static struct {
  snd_ctl_ext_t ext;
  int fault;
  guint route;
  gboolean hp, mic, capture, afe, readonly;
  guint opens, closes, enable, mute, raw, off;
  guint level, volume_writes;
  gboolean playback;
} card;

static const char *
control_name (guint key)
{
  const char *names[] = { config.route, config.headphone, config.microphone,
    config.capture, config.afe_capture, config.volume, config.playback };
  return names[key];
}

static void
close_card (snd_ctl_ext_t * ctl)
{
  card.closes++;
}

static int
count (snd_ctl_ext_t * ctl)
{
  return N_CONTROLS;
}

static int
list (snd_ctl_ext_t * ctl, guint key, snd_ctl_elem_id_t * id)
{
  if (key >= N_CONTROLS)
    return -EINVAL;
  snd_ctl_elem_id_set_interface (id, key == HP || key == MIC ?
      SND_CTL_ELEM_IFACE_CARD : SND_CTL_ELEM_IFACE_MIXER);
  snd_ctl_elem_id_set_name (id, control_name (key));
  return 0;
}

static snd_ctl_ext_key_t
find (snd_ctl_ext_t * ctl, const snd_ctl_elem_id_t * id)
{
  for (guint key = 0; key < N_CONTROLS; key++)
    if (g_str_equal (snd_ctl_elem_id_get_name (id), control_name (key))) {
      g_assert_cmpint (snd_ctl_elem_id_get_interface (id), ==,
          key == HP || key == MIC ? SND_CTL_ELEM_IFACE_CARD :
          SND_CTL_ELEM_IFACE_MIXER);
      if (key == MIC && card.fault == DISAPPEARED)
        break;
      if (key == VOL && card.fault == MISSING_VOLUME)
        break;
      return key;
    }
  return SND_CTL_EXT_KEY_NOT_FOUND;
}

static int
attribute (snd_ctl_ext_t * ctl, snd_ctl_ext_key_t key, int * type, guint * access,
    guint * size)
{
  *type = key == ROUTE ? SND_CTL_ELEM_TYPE_ENUMERATED :
      key == VOL ? SND_CTL_ELEM_TYPE_INTEGER : SND_CTL_ELEM_TYPE_BOOLEAN;
  *access = key == HP || key == MIC ? SND_CTL_EXT_ACCESS_READ :
      SND_CTL_EXT_ACCESS_READWRITE;
  *size = 1;
  if (key == MIC && card.fault == WRONG_TYPE)
    *type = SND_CTL_ELEM_TYPE_BYTES;
  if (key == CAP && card.fault == READONLY)
    *access = SND_CTL_EXT_ACCESS_READ;
  if (key == VOL && card.fault == READONLY_VOLUME)
    *access = SND_CTL_EXT_ACCESS_READ;
  if (key == HP && card.fault == INACTIVE)
    *access |= SND_CTL_EXT_ACCESS_INACTIVE;
  if (key == HP && card.fault == WIDE)
    *size = 2;
  return 0;
}

static int
items (snd_ctl_ext_t * ctl, snd_ctl_ext_key_t key, guint * n)
{
  *n = G_N_ELEMENTS (order);
  return 0;
}

static int
item (snd_ctl_ext_t * ctl, snd_ctl_ext_key_t key, guint index,
    char * name, size_t max)
{
  if (index >= G_N_ELEMENTS (order))
    return -EINVAL;
  g_strlcpy (name, config.routes[order[index]], max);
  return 0;
}

static int
read_route (snd_ctl_ext_t * ctl, snd_ctl_ext_key_t key, guint * value)
{
  g_assert_cmpuint (key, ==, ROUTE);
  for (guint i = 0; i < G_N_ELEMENTS (order); i++)
    if (order[i] == card.route) {
      *value = card.fault == BAD_ITEM ? G_N_ELEMENTS (order) : i;
      return 0;
    }
  g_assert_not_reached ();
}

static int
write_route (snd_ctl_ext_t * ctl, snd_ctl_ext_key_t key, guint * value)
{
  g_assert_false (card.readonly);
  g_assert_cmpuint (key, ==, ROUTE);
  g_assert_cmpuint (*value, <, G_N_ELEMENTS (order));
  g_assert_cmpuint (order[*value], ==, OFF);
  card.off++;
  if (card.fault == NO_ROUTE_OFF)
    return -EBUSY;
  card.capture = card.afe = FALSE;
  card.route = OFF;
  return 1;
}

static int
integer_info (snd_ctl_ext_t * ctl, snd_ctl_ext_key_t key, long *min, long *max,
    long *step)
{
  *min = 0;
  *max = key == VOL ? 6 : 1;
  *step = 1;
  return 0;
}

static int
read_bit (snd_ctl_ext_t * ctl, snd_ctl_ext_key_t key, long * value)
{
  const long bits[] = { FALSE, card.hp, card.mic, card.capture, card.afe,
    card.level, card.playback };
  if (key == MIC && card.enable && card.fault == FAILED_READBACK)
    return -ENODEV;
  *value = bits[key];
  return 0;
}

static int
write_bit (snd_ctl_ext_t * ctl, snd_ctl_ext_key_t key, long * value)
{
  g_assert_false (card.readonly);
  if (key == VOL) {
    g_assert_cmpuint (*value, <=, 6);
    card.volume_writes++;
    if (card.fault != STALE_VOLUME)
      card.level = *value;
    if (card.fault == MOVED_VOLUME)
      card.route = SPK;
    return 1;
  }
  if (key == PLAY) {
    card.playback = *value;
    return 1;
  }
  if (key == AFE) {
    g_assert_false (*value);
    card.raw++;
    if (card.fault == BOTH_STUCK || card.fault == NO_ROUTE_OFF)
      return -EBUSY;
    card.afe = FALSE;
    return 1;
  }
  g_assert_cmpuint (key, ==, CAP);
  if (!*value) {
    card.mute++;
    card.capture = FALSE;
    if (card.fault != STUCK_MANAGED && card.fault != BOTH_STUCK &&
        card.fault != NO_ROUTE_OFF)
      card.afe = FALSE;
    return 1;
  }

  card.enable++;
  card.capture = card.afe = TRUE;
  switch (card.fault) {
    case LOST_JACK: card.hp = FALSE; break;
    case LOST_MIC: card.mic = FALSE; break;
    case MOVED: card.route = SPK; break;
    case STALE_CAPTURE: card.capture = FALSE; break;
    case STALE_AFE: card.afe = FALSE; break;
    case WRITE_FAILED: return -EPIPE;
  }
  return 1;
}

static const snd_ctl_ext_callback_t callbacks = {
  .close = close_card, .elem_count = count, .elem_list = list,
  .find_elem = find, .get_attribute = attribute,
  .get_integer_info = integer_info,
  .get_enumerated_info = items, .get_enumerated_name = item,
  .read_enumerated = read_route, .write_enumerated = write_route,
  .read_integer = read_bit, .write_integer = write_bit,
};

int
__wrap_snd_ctl_open (snd_ctl_t ** handle, const char * name, int mode)
{
  snd_ctl_ext_t *ext = &card.ext;
  int res;

  g_assert_cmpstr (name, ==, "hw:Yggdrasil");
  g_assert_cmpuint (card.opens, ==, card.closes);
  g_assert_true (mode & SND_CTL_NONBLOCK);
  card.readonly = mode & SND_CTL_READONLY;
  *ext = (snd_ctl_ext_t) { .version = SND_CTL_EXT_VERSION, .poll_fd = -1,
    .callback = &callbacks };
  g_strlcpy (ext->id, card.fault == WRONG_ID ? "Other" : config.card_id,
      sizeof (ext->id));
  g_strlcpy (ext->name, card.fault == WRONG_NAME ? "Other" : config.card_name,
      sizeof (ext->name));
  res = snd_ctl_ext_create (ext, name, mode);
  if (!res) {
    *handle = ext->handle;
    card.opens++;
  }
  return res;
}

static void
reset (int fault, guint route, gboolean hp, gboolean mic)
{
  g_assert_cmpuint (card.opens, ==, card.closes);
  memset (&card, 0, sizeof (card));
  card.fault = fault;
  card.route = route;
  card.hp = hp;
  card.mic = mic;
}

int
main (void)
{
  WpVoiceCallMixerState state = { 0 };
  WpVoiceCallMixerConfig bad;
  int res;

  reset (OK, OFF, TRUE, FALSE);
  g_assert_cmpint (wp_voice_call_mixer_read (&config, &state), ==, 0);
  g_assert_true (card.readonly && state.headphone && !state.microphone &&
      !state.capture && !state.afe_capture && state.route == OFF);
  g_assert_false (card.enable || card.mute || card.raw || card.off);
  g_print ("PASS read-only snapshot, idle three-pole jack, reordered route labels\n");

  /* IP calls need no MD1 controls. A partial jack is a real observation,
   * while a missing or aliased mic control is an error. */
  bad = config;
  bad.route = bad.capture = bad.afe_capture = NULL;
  for (guint bits = 0; bits < 4; bits++) {
    reset (OK, OFF, !!(bits & 1), !!(bits & 2));
    g_assert_cmpint (wp_voice_call_mixer_read_jack (&bad, &state), ==, 0);
    g_assert_true (card.readonly && state.headphone == card.hp &&
        state.microphone == card.mic);
    g_assert_cmpuint (card.opens, ==, card.closes);
  }
  bad.microphone = bad.headphone;
  g_assert_cmpint (wp_voice_call_mixer_read_jack (&bad, &state), <, 0);
  bad.microphone = "Missing Mic Jack";
  g_assert_cmpint (wp_voice_call_mixer_read_jack (&bad, &state), <, 0);
  reset (WRONG_ID, OFF, TRUE, TRUE);
  g_assert_cmpint (wp_voice_call_mixer_read_jack (&config, &state), <, 0);
  g_print ("PASS jack-only reads, all combinations, control and card identity\n");

  for (guint route = 0; route < WP_VOICE_CALL_N_ROUTES; route++)
    for (guint want = 0; want < WP_VOICE_CALL_N_ROUTES; want++)
      for (guint flags = 0; flags < 4; flags++) {
        gboolean ok = route == want && route != OFF &&
            flags == (route == JACK ? 3u : 0u);
        reset (OK, route, flags & 1, (flags >> 1) & 1);
        card.capture = card.afe = !ok;
        res = wp_voice_call_mixer_set_capture (&config, want, TRUE, &state);
        g_assert_cmpint (res == 0, ==, ok);
        g_assert_cmpuint (card.enable, ==, ok);
        g_assert_true (card.capture == ok && card.afe == ok);
        if (ok) {
          g_assert_true (state.capture && state.afe_capture && state.route == route);
          res = wp_voice_call_mixer_set_capture (&config, want, FALSE, &state);
          g_assert_cmpint (res, ==, 0);
          g_assert_false (state.capture || state.afe_capture);
        }
      }
  g_print ("PASS 64 expected/actual route and jack combinations, 3 valid duplex routes\n");

  for (int fault = WRONG_ID; fault <= WRONG_NAME; fault++) {
    reset (fault, EAR, FALSE, FALSE);
    res = wp_voice_call_mixer_set_capture (&config, EAR, TRUE, &state);
    g_assert_cmpint (res, ==, -ENODEV);
    g_assert_false (card.enable || card.mute || card.raw || card.off);
  }
  reset (OK, EAR, FALSE, FALSE);
  bad = config;
  bad.card_id = "Yggdrasil,0";
  g_assert_cmpint (wp_voice_call_mixer_set_capture (&bad, EAR, TRUE, &state),
      ==, -EINVAL);
  g_assert_cmpuint (card.opens, ==, 0);
  g_print ("PASS mismatched card ID/name and malformed hardware selector, no writes\n");

  for (int fault = LOST_JACK; fault <= FAILED_READBACK; fault++) {
    reset (fault, JACK, TRUE, TRUE);
    res = wp_voice_call_mixer_set_capture (&config, JACK, TRUE, &state);
    g_assert_cmpint (res, <, 0);
    g_assert_true (card.enable && card.mute && !card.capture && !card.afe);
  }
  g_print ("PASS post-write jack, mic, route, TX disagreement, I/O and metadata errors force mute\n");

  for (int fault = WRONG_TYPE; fault <= BAD_ITEM; fault++) {
    reset (fault, EAR, FALSE, FALSE);
    res = wp_voice_call_mixer_set_capture (&config, EAR, TRUE, &state);
    g_assert_cmpint (res, <, 0);
    g_assert_false (card.enable || card.capture || card.afe);
  }
  g_print ("PASS invalid type, inactive, multichannel, absent, read-only and invalid enum rejected\n");

  for (int fault = STUCK_MANAGED; fault <= NO_ROUTE_OFF; fault++) {
    reset (fault, EAR, FALSE, FALSE);
    card.afe = TRUE;
    res = wp_voice_call_mixer_set_capture (&config, EAR, TRUE, &state);
    g_assert_cmpint (res, <, 0);
    g_assert_true (!card.enable && card.mute && card.raw);
    g_assert_cmpuint (card.off, ==, fault != STUCK_MANAGED);
    g_assert_cmpint (card.afe, ==, fault == NO_ROUTE_OFF);
    if (fault == NO_ROUTE_OFF)
      g_assert_cmpint (res, ==, -EIO);
  }
  g_print ("PASS secondary TX mute, claimed AFE fallback to Off and unverified mute error\n");

  reset (OK, SPK, TRUE, TRUE);
  card.capture = card.afe = TRUE;
  res = wp_voice_call_mixer_set_capture (&config, OFF, FALSE, &state);
  g_assert_cmpint (res, ==, 0);
  g_assert_false (card.capture || card.afe || card.enable || card.off);
  g_assert_cmpuint (card.opens, ==, card.closes);
  g_print ("PASS unconditional mute despite changed route and jack, temporary handles released\n");

  for (guint route = EAR; route <= SPK; route++) {
    reset (OK, route, route == JACK, route == JACK);
    card.capture = card.afe = TRUE;
    for (guint level = 0; level <= 6; level++) {
      for (guint mute = 0; mute <= 1; mute++) {
        res = wp_voice_call_mixer_set_playback (&config, route, level, mute, &state);
        g_assert_cmpint (res, ==, 0);
        g_assert_cmpuint (state.max_level, ==, 6);
        g_assert_cmpuint (state.level, ==, level);
        g_assert_cmpint (state.playback, ==, !mute);
        g_assert_true (state.capture && state.afe_capture);
        g_assert_false (card.enable || card.raw || card.mute || card.off);
      }
    }
    g_assert_cmpuint (card.volume_writes, ==, 6);
    g_assert_cmpint (wp_voice_call_mixer_set_playback (&config, route, 7,
            FALSE, &state), <, 0);
    g_assert_false (card.playback);
  }
  g_print ("PASS independent voice volume and output mute on all three routes\n");
  for (int fault = MISSING_VOLUME; fault <= READONLY_VOLUME; fault++) {
    reset (fault, EAR, FALSE, FALSE);
    res = wp_voice_call_mixer_set_playback (&config, EAR, 4, FALSE, &state);
    g_assert_cmpint (res, <, 0);
    g_assert_false (card.playback || card.enable || card.raw || card.mute);
    g_assert_cmpint (wp_voice_call_mixer_set_capture (&config, OFF, FALSE, &state), ==, 0);
    g_assert_cmpuint (card.opens, ==, card.closes);
  }
  reset (OK, EAR, FALSE, FALSE);
  bad = config;
  bad.playback = config.capture;
  g_assert_cmpint (wp_voice_call_mixer_set_playback (&bad, EAR, 4, FALSE, &state), <, 0);
  g_assert_cmpint (wp_voice_call_mixer_set_playback (&config, SPK, 4, FALSE, &state), <, 0);
  g_assert_false (card.playback || card.enable || card.volume_writes);
  g_print ("PASS unavailable, stale, mismatched and aliased volume controls\n");
  return 0;
}
