/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#include "voice-call-policy.h"

#define PREFS_KEY "wp-voice-call-preferences"
#define AUTHORITY_KEY "wp-voice-call-authority"

/* A reset must revoke capture permission even on calls parked on hold.
 * The marker contains no client identity and keeps no call alive. */
static void
allow_capture (CallPolicy *p)
{
  if (!p->authority)
    p->authority = g_object_new (G_TYPE_OBJECT, NULL);
  g_object_set_data_full (p->session, AUTHORITY_KEY,
      g_object_ref (p->authority), g_object_unref);
  p->prefs->muted = FALSE;
}

/* A session is an opaque object owned by the call tracker. Do not retain
 * proxy data or a subscriber identity. Hold/resume preserves microphone
 * mute on the same call. Speaker selection never carries over. */
void
call_policy_session (CallPolicy *p, gboolean in_progress, GObject *session,
    gboolean observed_setup)
{
  p->in_progress = in_progress;
  if (!in_progress)
    session = NULL;
  if (session == p->session)
    return;

  if (p->prefs)
    p->prefs->speaker = FALSE;
  p->prefs = NULL;
  g_set_object (&p->session, session);
  p->target = WP_VOICE_CALL_ROUTE_OFF;
  p->profile_known = FALSE;
  p->mixer_known = FALSE;
  p->confirmed_open = FALSE;
  p->unmute_pending = FALSE;
  if (session) {
    p->prefs = g_object_get_data (session, PREFS_KEY);
    if (!p->prefs) {
      p->prefs = g_new0 (CallPreferences, 1);
      /* On session-manager restart an existing call may have been muted. */
      p->prefs->muted = TRUE;
      g_object_set_data_full (session, PREFS_KEY, p->prefs, g_free);
      if (observed_setup)
        allow_capture (p);
    } else if (!p->authority ||
        g_object_get_data (session, AUTHORITY_KEY) != p->authority)
      p->prefs->muted = TRUE;
  }
}

void
call_policy_reset (CallPolicy *p)
{
  g_clear_object (&p->authority);
  p->confirmed_open = FALSE;
  p->unmute_pending = FALSE;
  if (p->prefs) {
    p->prefs->muted = TRUE;
    p->prefs->speaker = FALSE;
  }
}

/* Hardware uses the paired TX gates for confirmation. A software call
 * has a separate microphone link and must wait for graph readback. */
void
call_policy_confirm_capture (CallPolicy *p, gboolean open)
{
  if (p->unmute_pending && p->session && open)
    allow_capture (p);
  p->unmute_pending = FALSE;
}

/* Neither an idle request nor the appearance of a new adapter can select
 * a route. A status query is observational, including while transitioning. */
gboolean
call_policy_request (CallPolicy *p, const gchar *command)
{
  if (g_str_equal (command, "status"))
    return TRUE;
  if (!p->session)
    return FALSE;
  if (g_str_equal (command, "mute")) {
    p->unmute_pending = FALSE;
    p->prefs->muted = TRUE;
    return TRUE;
  }
  if (!p->mixer_known || !p->profile_known ||
      p->mixer.headphone != p->mixer.microphone)
    return FALSE;

  if (g_str_equal (command, "unmute")) {
    if (p->target == WP_VOICE_CALL_ROUTE_OFF || p->profile != p->target ||
        p->mixer.route != p->target)
      return FALSE;
    /* Commit to the session only after both gates are confirmed open.
     * A pending request must not survive hold, a jack change or teardown. */
    p->unmute_pending = p->prefs->muted;
  } else if (g_str_equal (command, "speaker")) {
    if (p->mixer.headphone)
      return FALSE;
    p->prefs->speaker = TRUE;
  } else if (g_str_equal (command, "auto"))
    p->prefs->speaker = FALSE;
  else
    return FALSE;
  return TRUE;
}

static WpVoiceCallRoute
desired_route (const CallPolicy *p)
{
  if (!p->session || !p->mixer_known ||
      p->mixer.headphone != p->mixer.microphone)
    return WP_VOICE_CALL_ROUTE_OFF;
  if (p->mixer.headphone)
    return WP_VOICE_CALL_ROUTE_HEADSET;
  return p->prefs->speaker ? WP_VOICE_CALL_ROUTE_SPEAKER :
      WP_VOICE_CALL_ROUTE_EARPIECE;
}

/* Return at most one action for each confirmed observation. Close both
 * TX gates before requesting a route change. Only open after both the
 * PipeWire profile and the physical ALSA route agree with the new jack. */
CallAction
call_policy_next (CallPolicy *p)
{
  WpVoiceCallRoute desired = desired_route (p);
  gboolean ready = desired != WP_VOICE_CALL_ROUTE_OFF && p->profile_known &&
      p->profile == desired && p->mixer.route == desired &&
      p->target == desired;

  if (p->prefs && p->mixer_known && p->mixer.headphone)
    p->prefs->speaker = FALSE;

  if (!ready)
    p->unmute_pending = FALSE;
  if (!p->mixer_known)
    return CALL_WAIT;
  /* Do not undo a hardware or external mixer mute on a live route. */
  if (ready && p->confirmed_open && !p->mixer.capture)
    p->prefs->muted = TRUE;
  p->confirmed_open = FALSE;
  if (p->mixer.capture || p->mixer.afe_capture) {
    if (p->mixer.capture != p->mixer.afe_capture)
      call_policy_reset (p);
    else if (p->unmute_pending)
      call_policy_confirm_capture (p, TRUE);
    if (!ready || p->prefs->muted)
      return CALL_CLOSE;
  }
  if (p->target != desired) {
    p->target = desired;
    return CALL_SELECT;
  }
  if (!ready)
    return CALL_WAIT;
  if ((!p->prefs->muted || p->unmute_pending) && !p->mixer.capture)
    return CALL_OPEN;
  p->confirmed_open = p->mixer.capture;
  return CALL_SETTLED;
}

const gchar *
call_policy_status (const CallPolicy *p)
{
  if (!p->session)
    return p->in_progress ? "unavailable" : "idle";
  if (p->unmute_pending || !p->mixer_known || !p->profile_known ||
      p->target == WP_VOICE_CALL_ROUTE_OFF ||
      p->target != desired_route (p) || p->profile != p->target ||
      p->mixer.route != p->target || p->mixer.capture != p->mixer.afe_capture ||
      p->mixer.capture == p->prefs->muted)
    return "unavailable";
  if (p->target == WP_VOICE_CALL_ROUTE_SPEAKER)
    return p->mixer.capture ? "active speaker=1 muted=0" : "active speaker=1 muted=1";
  return p->mixer.capture ? "active speaker=0 muted=0" : "active speaker=0 muted=1";
}
