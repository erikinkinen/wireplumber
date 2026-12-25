/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#include "voice-call-ucm.h"

#include <alsa/asoundlib.h>
#include <alsa/use-case.h>
#include <glib/gstdio.h>

WP_DEFINE_LOCAL_LOG_TOPIC ("test-voice-call-ucm")

/* Exercise real alsa-lib value resolution, without touching a sound card. */
int __real_snd_use_case_mgr_open (snd_use_case_mgr_t **mgr, const char *card);
int __wrap_snd_use_case_mgr_open (snd_use_case_mgr_t **mgr, const char *card);

int
__wrap_snd_use_case_mgr_open (snd_use_case_mgr_t **mgr, const char *card)
{
  g_assert_cmpstr (card, ==, "hw:42");
  return __real_snd_use_case_mgr_open (mgr, "strict:CallAudio");
}

static void
test_discovery (void)
{
  g_autofree gchar *dir = g_dir_make_tmp ("wp-test-ucm-XXXXXX", NULL);
  g_autofree gchar *conf = g_build_filename (dir, "ucm.conf", NULL);
  g_autofree gchar *card = g_build_filename (dir, "Card.conf", NULL);
  g_autofree gchar *voice = g_build_filename (dir, "Voice.conf", NULL);
  g_autofree gchar *ip = g_build_filename (dir, "IP.conf", NULL);
  g_autoptr (WpProperties) device = wp_properties_new (
      "api.alsa.card", "42", "api.alsa.card.name", "Test Card",
      "device.name", "alsa_card.renamed.2", NULL);
  g_autoptr (WpProperties) args = NULL;
  const gchar *devices =
      "SectionDevice.Earpiece.Value.PlaybackPCM \"null\"\n"
      "SectionDevice.Speaker.Value.PlaybackPCM \"null\"\n"
      "SectionDevice.Headset.Value.PlaybackPCM \"null\"\n"
      "SectionDevice.Headset.Value.JackControl \"Analog Jack\"\n";
  g_autofree gchar *controls = g_strconcat (
      "SectionVerb.Value {\n"
      " CallCardId \"Test\"\n"
      " CallRouteControl \"Speech Route\"\n"
      " CallRouteOff \"Off\"\n"
      " CallRouteEarpiece \"Receiver\"\n"
      " CallRouteHeadset \"Wired\"\n"
      " CallRouteSpeaker \"Speaker\"\n"
      " CallMicrophoneJack \"Mic Jack\"\n"
      " CallCaptureSwitch \"TX\"\n"
      " CallCaptureGate \"TX Gate\"\n"
      " CallPlaybackVolume \"RX Gain\"\n"
      " CallPlaybackSwitch \"RX\"\n"
      "}\n", devices, NULL);

  g_assert_nonnull (dir);
  g_setenv ("ALSA_CONFIG_UCM2", dir, TRUE);
  g_assert_true (g_file_set_contents (conf,
      "Syntax 4\nUseCasePath.test { Directory \".\" File \"Card.conf\" }\n",
      -1, NULL));
  g_assert_true (g_file_set_contents (card,
      "Syntax 4\nSectionUseCase.VoiceCall.File \"Voice.conf\"\n"
      "SectionUseCase.VoiceCallIP.File \"IP.conf\"\n", -1, NULL));
  g_assert_true (g_file_set_contents (voice, controls, -1, NULL));
  const gchar *curves[] = { "-12 -6 0", "-6 -12 0", "0 +3", "-6 -3", "0" };
  for (guint i = 0; i < G_N_ELEMENTS (curves); i++) {
    g_autofree gchar *profile = g_strdup_printf (
        "SectionVerb.Value.CallCardId \"Test\"\n"
        "SectionVerb.Value.CallMicrophoneJack \"Mic Jack\"\n"
        "SectionVerb.Value.CallPlaybackLevels \"%s\"\n%s", curves[i], devices);
    g_assert_true (g_file_set_contents (ip, profile, -1, NULL));
    args = wp_voice_call_ucm_probe (device);
    g_assert_nonnull (args);
    g_assert_cmpstr (wp_properties_get (args, "profile.headset"), ==,
        "VoiceCall (Headset)");
    if (i > 0) {
      g_assert_null (wp_properties_get (args, "ip.volume.steps"));
      g_clear_pointer (&args, wp_properties_unref);
      continue;
    }
    g_assert_cmpstr (wp_properties_get (args, "alsa.card.id"), ==, "Test");
    g_assert_cmpstr (wp_properties_get (args, "jack"), ==, "Analog Jack");
    g_assert_cmpstr (wp_properties_get (args, "ip.volume.steps"), ==, "3");
    g_assert_cmpstr (wp_properties_get (args, "ip.profile.speaker"), ==,
        "VoiceCallIP (Speaker)");
    g_clear_pointer (&args, wp_properties_unref);
    g_assert_true (g_file_set_contents (voice, devices, -1, NULL));
    args = wp_voice_call_ucm_probe (device);
    g_assert_nonnull (args);
    g_assert_cmpstr (wp_properties_get (args, "ip.volume.steps"), ==, "3");
    g_assert_null (wp_properties_get (args, "profile.headset"));
    g_clear_pointer (&args, wp_properties_unref);
    g_assert_true (g_file_set_contents (voice, controls, -1, NULL));
  }
  g_assert_true (g_file_set_contents (voice, devices, -1, NULL));
  g_assert_null (wp_voice_call_ucm_probe (device));
  wp_properties_set (device, "api.alsa.card", "42,0");
  g_assert_null (wp_voice_call_ucm_probe (device));
  g_remove (ip);
  g_remove (voice);
  g_remove (card);
  g_remove (conf);
  g_rmdir (dir);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  wp_init (WP_INIT_ALL);
  g_test_add_func ("/voice-call/ucm", test_discovery);
  return g_test_run ();
}
