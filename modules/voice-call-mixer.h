/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

typedef enum {
  WP_VOICE_CALL_ROUTE_OFF,
  WP_VOICE_CALL_ROUTE_EARPIECE,
  WP_VOICE_CALL_ROUTE_HEADSET,
  WP_VOICE_CALL_ROUTE_SPEAKER,
  WP_VOICE_CALL_N_ROUTES,
} WpVoiceCallRoute;

/* Borrowed strings. Use the bare ALSA card ID and exact element/item names. */
typedef struct {
  const gchar *card_id;
  const gchar *card_name;
  const gchar *route;
  const gchar *headphone;
  const gchar *microphone;
  const gchar *capture;
  const gchar *afe_capture;
  const gchar *routes[WP_VOICE_CALL_N_ROUTES];
  const gchar *volume;
  const gchar *playback;
} WpVoiceCallMixerConfig;

typedef struct {
  WpVoiceCallRoute route;
  gboolean headphone;
  gboolean microphone;
  gboolean capture;
  gboolean afe_capture;
  guint max_level;
  guint level;
  gboolean playback;
} WpVoiceCallMixerState;

/* Call serially from a worker. Each operation opens its own temporary handle.
 * Returns zero or negative errno. Only use the output on success. */
int wp_voice_call_mixer_read (const WpVoiceCallMixerConfig * config,
    WpVoiceCallMixerState * state);

/* Read just the two jack bits, independent of the modem speech controls. */
int wp_voice_call_mixer_read_jack (const WpVoiceCallMixerConfig * config,
    WpVoiceCallMixerState * state);

/* The caller verifies the active call and profile. OFF with enable=FALSE
 * requests unconditional mute, even if the selected route has changed. */
int wp_voice_call_mixer_set_capture (const WpVoiceCallMixerConfig * config,
    WpVoiceCallRoute expected, gboolean enable, WpVoiceCallMixerState * state);

int wp_voice_call_mixer_set_playback (const WpVoiceCallMixerConfig * config,
    WpVoiceCallRoute expected, guint level, gboolean muted,
    WpVoiceCallMixerState * state);

G_END_DECLS
