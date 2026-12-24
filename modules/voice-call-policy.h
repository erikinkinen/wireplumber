/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <glib-object.h>
#include "voice-call-mixer.h"

typedef struct {
  gboolean muted;
  gboolean speaker;
} CallPreferences;

typedef struct {
  GObject *session;
  GObject *authority;
  CallPreferences *prefs;
  gboolean in_progress;
  WpVoiceCallRoute target;
  WpVoiceCallRoute profile;
  gboolean profile_known;
  gboolean mixer_known;
  gboolean confirmed_open;
  gboolean unmute_pending;
  WpVoiceCallMixerState mixer;
} CallPolicy;

typedef enum {
  CALL_WAIT,
  CALL_CLOSE,
  CALL_SELECT,
  CALL_OPEN,
  CALL_SETTLED,
} CallAction;

void call_policy_session (CallPolicy *policy, gboolean in_progress,
    GObject *session, gboolean observed_setup);
void call_policy_reset (CallPolicy *policy);
void call_policy_confirm_capture (CallPolicy *policy, gboolean open);
gboolean call_policy_request (CallPolicy *policy, const gchar *command);
CallAction call_policy_next (CallPolicy *policy);
const gchar * call_policy_status (const CallPolicy *policy);
