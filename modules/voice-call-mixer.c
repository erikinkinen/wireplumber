/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#include "voice-call-mixer.h"

#include <alsa/asoundlib.h>
#include <errno.h>

static int
open_card (const WpVoiceCallMixerConfig * c, gboolean writable, snd_ctl_t ** ctl)
{
  snd_ctl_card_info_t *info;
  g_autofree gchar *name = NULL;
  int res;

  if (!c || !c->card_id || !*c->card_id || !c->card_name || !*c->card_name)
    return -EINVAL;
  for (const gchar *p = c->card_id; *p; p++)
    if (!g_ascii_isalnum (*p) && *p != '_' && *p != '-')
      return -EINVAL;

  name = g_strconcat ("hw:", c->card_id, NULL);
  res = snd_ctl_open (ctl, name, SND_CTL_NONBLOCK |
      (writable ? 0 : SND_CTL_READONLY));
  if (res < 0)
    return res;

  snd_ctl_card_info_alloca (&info);
  res = snd_ctl_card_info (*ctl, info);
  if (res < 0 || g_strcmp0 (snd_ctl_card_info_get_id (info), c->card_id) ||
      g_strcmp0 (snd_ctl_card_info_get_name (info), c->card_name)) {
    snd_ctl_close (*ctl);
    return res < 0 ? res : -ENODEV;
  }
  return 0;
}

/* Resolve by exact interface and name on this handle. Refuse truncated names,
 * user-created controls, inactive elements and multi-channel switches. */
static int
lookup (snd_ctl_t * ctl, snd_ctl_elem_iface_t iface, const gchar * name,
    snd_ctl_elem_type_t type, gboolean write, snd_ctl_elem_info_t * info,
    snd_ctl_elem_value_t * value)
{
  snd_ctl_elem_id_t *id;
  int res;

  if (!name || !*name)
    return -EINVAL;
  snd_ctl_elem_id_alloca (&id);
  snd_ctl_elem_id_set_interface (id, iface);
  snd_ctl_elem_id_set_name (id, name);
  if (g_strcmp0 (snd_ctl_elem_id_get_name (id), name))
    return -EINVAL;
  snd_ctl_elem_info_set_id (info, id);
  res = snd_ctl_elem_info (ctl, info);
  if (res < 0)
    return res;
  if (snd_ctl_elem_info_get_type (info) != type ||
      snd_ctl_elem_info_get_count (info) != 1 ||
      snd_ctl_elem_info_is_user (info) || snd_ctl_elem_info_is_inactive (info) ||
      !snd_ctl_elem_info_is_readable (info) ||
      (write && !snd_ctl_elem_info_is_writable (info)))
    return -EINVAL;
  snd_ctl_elem_value_set_id (value, id);
  return 0;
}

static int
read_switch (snd_ctl_t * ctl, snd_ctl_elem_iface_t iface, const gchar * name,
    gboolean * enabled)
{
  snd_ctl_elem_info_t *info;
  snd_ctl_elem_value_t *value;
  int res;

  snd_ctl_elem_info_alloca (&info);
  snd_ctl_elem_value_alloca (&value);
  res = lookup (ctl, iface, name, SND_CTL_ELEM_TYPE_BOOLEAN, FALSE, info, value);
  if (res < 0 || (res = snd_ctl_elem_read (ctl, value)) < 0)
    return res;
  *enabled = snd_ctl_elem_value_get_boolean (value, 0);
  return (*enabled == 0 || *enabled == 1) ? 0 : -EIO;
}

static int
write_switch (snd_ctl_t * ctl, const gchar * name, gboolean enable)
{
  snd_ctl_elem_info_t *info;
  snd_ctl_elem_value_t *value;
  int res;

  snd_ctl_elem_info_alloca (&info);
  snd_ctl_elem_value_alloca (&value);
  res = lookup (ctl, SND_CTL_ELEM_IFACE_MIXER, name, SND_CTL_ELEM_TYPE_BOOLEAN,
      TRUE, info, value);
  if (res < 0)
    return res;
  snd_ctl_elem_value_set_boolean (value, 0, enable);
  return snd_ctl_elem_write (ctl, value);
}

/* Never select an active route here. UCM owns route selection. */
static int
route_control (snd_ctl_t * ctl, const WpVoiceCallMixerConfig * c,
    WpVoiceCallRoute * route)
{
  snd_ctl_elem_info_t *info;
  snd_ctl_elem_value_t *value;
  guint current = 0, off = 0, seen = 0;
  int res;

  snd_ctl_elem_info_alloca (&info);
  snd_ctl_elem_value_alloca (&value);
  res = lookup (ctl, SND_CTL_ELEM_IFACE_MIXER, c->route,
      SND_CTL_ELEM_TYPE_ENUMERATED, !route, info, value);
  if (res < 0)
    return res;
  if (snd_ctl_elem_info_get_items (info) != WP_VOICE_CALL_N_ROUTES)
    return -EINVAL;
  if (route) {
    if ((res = snd_ctl_elem_read (ctl, value)) < 0)
      return res;
    current = snd_ctl_elem_value_get_enumerated (value, 0);
    if (current >= WP_VOICE_CALL_N_ROUTES)
      return -EIO;
  }

  for (guint i = 0; i < WP_VOICE_CALL_N_ROUTES; i++) {
    snd_ctl_elem_info_set_item (info, i);
    if ((res = snd_ctl_elem_info (ctl, info)) < 0)
      return res;
    for (guint j = 0; j < WP_VOICE_CALL_N_ROUTES; j++) {
      if (!g_strcmp0 (snd_ctl_elem_info_get_item_name (info), c->routes[j])) {
        seen |= 1u << j;
        if (j == WP_VOICE_CALL_ROUTE_OFF)
          off = i;
        if (route && current == i)
          *route = j;
        break;
      }
    }
  }
  if (seen != (1u << WP_VOICE_CALL_N_ROUTES) - 1)
    return -EINVAL;
  if (route)
    return 0;
  snd_ctl_elem_value_set_enumerated (value, 0, off);
  return snd_ctl_elem_write (ctl, value);
}

/* A hostless call has discrete calibrated levels. Zero is a valid, audible
 * level, so require a separate playback switch. */
static int
volume_control (snd_ctl_t *ctl, const gchar *name, gboolean write,
    WpVoiceCallMixerState *state)
{
  snd_ctl_elem_info_t *info;
  snd_ctl_elem_value_t *value;
  long max, level;
  int res;

  snd_ctl_elem_info_alloca (&info);
  snd_ctl_elem_value_alloca (&value);
  res = lookup (ctl, SND_CTL_ELEM_IFACE_MIXER, name,
      SND_CTL_ELEM_TYPE_INTEGER, TRUE, info, value);
  if (res < 0)
    return res;
  max = snd_ctl_elem_info_get_max (info);
  if (snd_ctl_elem_info_get_min (info) != 0 || max < 1 || max > G_MAXINT ||
      snd_ctl_elem_info_get_step (info) > 1)
    return -EINVAL;
  if (write) {
    if (state->level > max || state->max_level != max)
      return -ERANGE;
    snd_ctl_elem_value_set_integer (value, 0, state->level);
    return snd_ctl_elem_write (ctl, value);
  }
  if ((res = snd_ctl_elem_read (ctl, value)) < 0)
    return res;
  level = snd_ctl_elem_value_get_integer (value, 0);
  if (level < 0 || level > max)
    return -ERANGE;
  state->level = level;
  state->max_level = max;
  return 0;
}

static int
read_jack (snd_ctl_t * ctl, const WpVoiceCallMixerConfig * c,
    WpVoiceCallMixerState * state)
{
  const snd_ctl_elem_iface_t card = SND_CTL_ELEM_IFACE_CARD;
  int res;

  if (!g_strcmp0 (c->headphone, c->microphone))
    return -EINVAL;
  if ((res = read_switch (ctl, card, c->headphone, &state->headphone)) < 0)
    return res;
  return read_switch (ctl, card, c->microphone, &state->microphone);
}

int
wp_voice_call_mixer_read_jack (const WpVoiceCallMixerConfig * config,
    WpVoiceCallMixerState * state)
{
  snd_ctl_t *ctl;
  int res;

  if (!state)
    return -EINVAL;
  res = open_card (config, FALSE, &ctl);
  if (res < 0)
    return res;
  res = read_jack (ctl, config, state);
  snd_ctl_close (ctl);
  return res;
}

static int
read_state (snd_ctl_t * ctl, const WpVoiceCallMixerConfig * c,
    WpVoiceCallMixerState * state)
{
  const snd_ctl_elem_iface_t mixer = SND_CTL_ELEM_IFACE_MIXER;
  int res;

  if (!g_strcmp0 (c->capture, c->afe_capture))
    return -EINVAL;
  if ((res = read_switch (ctl, mixer, c->capture, &state->capture)) < 0 ||
      (res = read_switch (ctl, mixer, c->afe_capture, &state->afe_capture)) < 0 ||
      (res = read_jack (ctl, c, state)) < 0)
    return res;
  /* A missing optional playback control, e.g. on an older kernel, must
   * never prevent microphone shutdown. */
  state->max_level = 0;
  if (c->volume && c->playback &&
      g_strcmp0 (c->playback, c->capture) &&
      g_strcmp0 (c->playback, c->afe_capture) &&
      read_switch (ctl, mixer, c->playback, &state->playback) == 0)
    volume_control (ctl, c->volume, FALSE, state);
  return route_control (ctl, c, &state->route);
}

int
wp_voice_call_mixer_read (const WpVoiceCallMixerConfig * config,
    WpVoiceCallMixerState * state)
{
  snd_ctl_t *ctl;
  int res;

  if (!state)
    return -EINVAL;
  res = open_card (config, FALSE, &ctl);
  if (res < 0)
    return res;
  res = read_state (ctl, config, state);
  snd_ctl_close (ctl);
  return res;
}

static gboolean
matches (const WpVoiceCallMixerState * state, WpVoiceCallRoute expected)
{
  gboolean headset = expected == WP_VOICE_CALL_ROUTE_HEADSET;
  return expected != WP_VOICE_CALL_ROUTE_OFF && state->route == expected &&
      state->headphone == headset && state->microphone == headset;
}

static gboolean
gates_muted (snd_ctl_t * ctl, const WpVoiceCallMixerConfig * c)
{
  gboolean capture, afe;

  return read_switch (ctl, SND_CTL_ELEM_IFACE_MIXER, c->capture, &capture) == 0 &&
      read_switch (ctl, SND_CTL_ELEM_IFACE_MIXER, c->afe_capture, &afe) == 0 &&
      !capture && !afe;
}

int
wp_voice_call_mixer_set_playback (const WpVoiceCallMixerConfig *config,
    WpVoiceCallRoute expected, guint level, gboolean muted,
    WpVoiceCallMixerState *state)
{
  WpVoiceCallMixerState now = { 0 };
  snd_ctl_t *ctl;
  int res;

  res = open_card (config, TRUE, &ctl);
  if (res < 0)
    return res;
  if ((res = read_state (ctl, config, &now)) < 0)
    goto out;
  if (!matches (&now, expected) || !now.max_level || level > now.max_level) {
    res = -ESTALE;
    goto out;
  }
  /* Mute before lowering the gain. Only unmute after confirming the
   * requested level on the same route. Never write a capture control. */
  if (muted && now.playback &&
      (res = write_switch (ctl, config->playback, FALSE)) < 0)
    goto out;
  if (level != now.level) {
    now.level = level;
    if ((res = volume_control (ctl, config->volume, TRUE, &now)) < 0)
      goto out;
  }
  if ((res = read_state (ctl, config, &now)) < 0)
    goto out;
  if (!matches (&now, expected) || !now.max_level || now.level != level) {
    res = -ESTALE;
    goto out;
  }
  if (!muted && !now.playback) {
    if ((res = write_switch (ctl, config->playback, TRUE)) < 0 ||
        (res = read_state (ctl, config, &now)) < 0)
      goto out;
  }
  if (!matches (&now, expected) || !now.max_level ||
      now.level != level || now.playback == !!muted)
    res = -ESTALE;
  else if (state)
    *state = now;
out:
  snd_ctl_close (ctl);
  return res;
}

int
wp_voice_call_mixer_set_capture (const WpVoiceCallMixerConfig * config,
    WpVoiceCallRoute expected, gboolean enable, WpVoiceCallMixerState * state)
{
  snd_ctl_t *ctl;
  WpVoiceCallMixerState now = { 0 };
  int res;

  res = open_card (config, TRUE, &ctl);
  if (res < 0)
    return res;

  if (enable) {
    if ((res = read_state (ctl, config, &now)) < 0)
      goto mute;
    if (!matches (&now, expected) || now.capture != now.afe_capture) {
      res = -ESTALE;
      goto mute;
    }
  }

  /* Never open the raw secondary gate. The managed switch coordinates
   * the modem mute state with the local transmit slot. */
  res = write_switch (ctl, config->capture, !!enable);
  if (res < 0 || (res = read_state (ctl, config, &now)) < 0)
    goto mute;
  if (now.capture != !!enable || now.afe_capture != !!enable ||
      ((enable || expected != WP_VOICE_CALL_ROUTE_OFF) &&
          !matches (&now, expected))) {
    res = -ESTALE;
    goto mute;
  }
  if (state)
    *state = now;
  snd_ctl_close (ctl);
  return 0;

mute:
  /* A failed write can have changed hardware. Try both gates even if other
   * controls disappeared. A claimed path may reject a direct AFE mute. */
  write_switch (ctl, config->capture, FALSE);
  if (!gates_muted (ctl, config)) {
    write_switch (ctl, config->afe_capture, FALSE);
    if (!gates_muted (ctl, config)) {
      route_control (ctl, config, NULL);
      if (!gates_muted (ctl, config))
        res = -EIO;
    }
  }
  snd_ctl_close (ctl);
  return res;
}
