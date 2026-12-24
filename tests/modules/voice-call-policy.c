/* SPDX-License-Identifier: MIT */

#include "voice-call-policy.h"

#define OFF WP_VOICE_CALL_ROUTE_OFF
#define EAR WP_VOICE_CALL_ROUTE_EARPIECE
#define JACK WP_VOICE_CALL_ROUTE_HEADSET
#define SPK WP_VOICE_CALL_ROUTE_SPEAKER
#define STEP(a) g_assert_cmpint (call_policy_next (&p), ==, a)
#define STATUS(s) g_assert_cmpstr (call_policy_status (&p), ==, s)
#define WANT(c) g_assert_true (call_policy_request (&p, c))
#define DENY(c) g_assert_false (call_policy_request (&p, c))

static void
test_calls (void)
{
  g_autoptr (GObject) first = g_object_new (G_TYPE_OBJECT, NULL);
  g_autoptr (GObject) second = g_object_new (G_TYPE_OBJECT, NULL);
  CallPolicy p = { 0 };

  STATUS ("idle");
  DENY ("unmute");
  DENY ("speaker");
  WANT ("status");
  call_policy_session (&p, TRUE, NULL, FALSE);
  STATUS ("unavailable");
  DENY ("unmute");
  /* New call, jack disconnected. */
  call_policy_session (&p, TRUE, first, TRUE);
  STEP (CALL_WAIT);
  p.mixer_known = TRUE;
  STEP (CALL_SELECT);
  g_assert_cmpint (p.target, ==, EAR);
  STEP (CALL_WAIT);
  p.profile_known = TRUE;
  p.profile = EAR;
  STEP (CALL_WAIT);
  STATUS ("unavailable");
  p.mixer.route = EAR;
  STEP (CALL_OPEN);
  STATUS ("unavailable");
  p.mixer.capture = p.mixer.afe_capture = TRUE;
  STEP (CALL_SETTLED);
  STATUS ("active speaker=0 muted=0");

  WANT ("speaker");
  STEP (CALL_CLOSE);
  STATUS ("unavailable");
  p.mixer.capture = p.mixer.afe_capture = FALSE;
  STEP (CALL_SELECT);
  g_assert_cmpint (p.target, ==, SPK);
  p.mixer.route = SPK;
  STEP (CALL_WAIT);
  p.profile = SPK;
  STEP (CALL_OPEN);
  p.mixer.capture = p.mixer.afe_capture = TRUE;
  STATUS ("active speaker=1 muted=0");
  /* Stop at the first contact of a plug, including three-pole headphones. */
  p.mixer.headphone = TRUE;
  STEP (CALL_CLOSE);
  p.mixer.capture = p.mixer.afe_capture = FALSE;
  STEP (CALL_SELECT);
  g_assert_cmpint (p.target, ==, OFF);
  STEP (CALL_WAIT);
  DENY ("unmute");
  DENY ("speaker");
  p.mixer.microphone = TRUE;
  STEP (CALL_SELECT);
  g_assert_cmpint (p.target, ==, JACK);
  p.mixer.route = p.profile = JACK;
  STEP (CALL_OPEN);
  p.mixer.capture = p.mixer.afe_capture = TRUE;
  DENY ("speaker");
  WANT ("mute");
  STEP (CALL_CLOSE);
  p.mixer.capture = p.mixer.afe_capture = FALSE;
  STEP (CALL_SETTLED);
  STATUS ("active speaker=0 muted=1");
  /* Hold, resume and unplug. Never return to the loudspeaker. */
  call_policy_session (&p, FALSE, NULL, FALSE);
  DENY ("unmute");
  call_policy_session (&p, TRUE, first, TRUE);
  p.profile_known = p.mixer_known = TRUE;
  p.mixer.headphone = p.mixer.microphone = FALSE;
  STEP (CALL_SELECT);
  g_assert_cmpint (p.target, ==, EAR);
  p.mixer.route = p.profile = EAR;
  STEP (CALL_SETTLED);
  STATUS ("active speaker=0 muted=1");
  WANT ("unmute");
  STEP (CALL_OPEN);
  p.mixer.capture = TRUE;
  STEP (CALL_CLOSE);
  p.mixer.capture = FALSE;
  STEP (CALL_SETTLED);
  STATUS ("active speaker=0 muted=1");

  /* A session attaching to an ongoing call must not clear a prior mute. */
  call_policy_session (&p, TRUE, second, FALSE);
  p.profile_known = p.mixer_known = TRUE;
  STEP (CALL_SELECT);
  STEP (CALL_SETTLED);
  STATUS ("active speaker=0 muted=1");
  WANT ("unmute");
  STEP (CALL_OPEN);
  p.mixer.capture = p.mixer.afe_capture = TRUE;
  call_policy_reset (&p);
  STEP (CALL_CLOSE);
  p.mixer.capture = p.mixer.afe_capture = FALSE;
  STEP (CALL_SETTLED);
  STATUS ("active speaker=0 muted=1");
  DENY ("bogus");
  call_policy_session (&p, FALSE, NULL, FALSE);
  STATUS ("idle");
}

static void
test_hold (void)
{
  g_autoptr (GObject) session = g_object_new (G_TYPE_OBJECT, NULL);
  CallPolicy p = { 0 };

  call_policy_session (&p, TRUE, session, TRUE);
  p.profile_known = p.mixer_known = TRUE;
  p.mixer.route = p.profile = EAR;
  STEP (CALL_SELECT);
  STEP (CALL_OPEN);
  p.mixer.capture = p.mixer.afe_capture = TRUE;
  STEP (CALL_SETTLED);

  /* Normal hold and resume preserve an authorized open microphone. */
  call_policy_session (&p, FALSE, NULL, FALSE);
  p.mixer.capture = p.mixer.afe_capture = FALSE;
  call_policy_session (&p, TRUE, session, TRUE);
  p.profile_known = p.mixer_known = TRUE;
  STEP (CALL_SELECT);
  STEP (CALL_OPEN);
  p.mixer.capture = p.mixer.afe_capture = TRUE;
  STEP (CALL_SETTLED);

  /* Losing the owner while held must revoke parked capture permission. */
  call_policy_session (&p, FALSE, NULL, FALSE);
  call_policy_reset (&p);
  p.mixer.capture = p.mixer.afe_capture = FALSE;
  call_policy_session (&p, TRUE, session, TRUE);
  p.profile_known = p.mixer_known = TRUE;
  STEP (CALL_SELECT);
  STEP (CALL_SETTLED);
  STATUS ("active speaker=0 muted=1");

  /* A queued unmute must not change the parked call's permissions. */
  WANT ("unmute");
  STEP (CALL_OPEN);
  STATUS ("unavailable");
  call_policy_session (&p, FALSE, NULL, FALSE);
  call_policy_session (&p, TRUE, session, TRUE);
  p.profile_known = p.mixer_known = TRUE;
  STEP (CALL_SELECT);
  STEP (CALL_SETTLED);
  STATUS ("active speaker=0 muted=1");

  /* A confirmed unmute by the new owner survives its own hold. */
  WANT ("unmute");
  STEP (CALL_OPEN);
  p.mixer.capture = p.mixer.afe_capture = TRUE;
  STEP (CALL_SETTLED);
  STATUS ("active speaker=0 muted=0");
  call_policy_session (&p, FALSE, NULL, FALSE);
  p.mixer.capture = p.mixer.afe_capture = FALSE;
  call_policy_session (&p, TRUE, session, TRUE);
  p.profile_known = p.mixer_known = TRUE;
  STEP (CALL_SELECT);
  STEP (CALL_OPEN);
  call_policy_reset (&p);
  call_policy_session (&p, FALSE, NULL, FALSE);
}

static void
test_link_confirmation (void)
{
  g_autoptr (GObject) session = g_object_new (G_TYPE_OBJECT, NULL);
  CallPolicy p = { 0 };

  /* Discovering an active call does not authorize capture. */
  call_policy_session (&p, TRUE, session, FALSE);
  call_policy_confirm_capture (&p, TRUE);
  g_assert_true (p.prefs->muted);
  p.unmute_pending = TRUE;
  call_policy_confirm_capture (&p, FALSE);
  g_assert_false (p.unmute_pending);
  g_assert_true (p.prefs->muted);
  p.unmute_pending = TRUE;
  call_policy_confirm_capture (&p, TRUE);
  g_assert_false (p.unmute_pending);
  g_assert_false (p.prefs->muted);

  call_policy_session (&p, FALSE, NULL, FALSE);
  call_policy_session (&p, TRUE, session, FALSE);
  g_assert_false (p.prefs->muted);
  WANT ("mute");
  p.unmute_pending = TRUE;
  call_policy_reset (&p);
  call_policy_confirm_capture (&p, TRUE);
  g_assert_true (p.prefs->muted);
  call_policy_session (&p, FALSE, NULL, FALSE);
}

static void
test_matrix (void)
{
  g_autoptr (GObject) session = g_object_new (G_TYPE_OBJECT, NULL);
  guint combinations = 0, open = 0;
  for (int j = 0; j < 4; j++)
    for (int pidx = 0; pidx < 4; pidx++)
      for (int r = 0; r < 4; r++)
        for (int t = 0; t < 4; t++)
          for (int flags = 0; flags < 256; flags++) {
            CallPreferences prefs = { flags & 1, (flags >> 1) & 1 };
            CallPolicy p = {
              .session = (flags & 4) ? session : NULL,
              .prefs = (flags & 4) ? &prefs : NULL,
              .in_progress = TRUE,
              .target = t,
              .profile = pidx,
              .profile_known = (flags >> 3) & 1,
              .mixer_known = (flags >> 4) & 1,
              .mixer = { r, j & 1, j >> 1, (flags >> 5) & 1, (flags >> 6) & 1 }
            };
            if (flags & 128)
              call_policy_reset (&p);
            CallAction action = call_policy_next (&p);
            combinations++;
            if (action == CALL_OPEN) {
              g_assert ((flags & 0xfd) == 0x1c);
              g_assert (j == 0 || j == 3);
              g_assert_cmpint (r, ==, pidx);
              g_assert_cmpint (r, ==, t);
              g_assert_cmpint (t, ==, j == 3 ? JACK : flags & 2 ? SPK : EAR);
              open++;
            }
            if (action == CALL_SELECT)
              g_assert (!(flags & 96));
            if ((flags & 16) && (flags & 96) && action != CALL_SETTLED)
              g_assert_cmpint (action, ==, CALL_CLOSE);
          }
  g_assert_cmpuint (open, ==, 4);
  g_print ("PASS %u input combinations and %u valid open transitions\n", combinations, open);
}

int main (void)
{
  test_calls ();
  g_print ("PASS active handset, speaker, jack, mute, hold/resume, owner change and mismatched gates\n");
  test_hold ();
  g_print ("PASS owner loss on hold, canceled unmute and same-owner resume\n");
  test_link_confirmation ();
  g_print ("PASS microphone link confirmation and revoked capture permission\n");
  test_matrix ();
}
