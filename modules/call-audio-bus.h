/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

typedef struct _CallAudioBus CallAudioBus;
typedef struct _CallAudioRequest CallAudioRequest;

/* All callbacks and completions run on the registering main context. The
 * command is borrowed. Complete every request once, immediately or later.
 * On reset, cancel pending policy work and close capture. Late completions
 * still release their token, but cannot reply or affect the next request. */
typedef void (*CallAudioRequestFunc) (CallAudioRequest * request,
    const gchar * command, gpointer data);
typedef void (*CallAudioResetFunc) (gpointer data);

CallAudioBus *call_audio_bus_new (GDBusConnection * connection,
    CallAudioRequestFunc request, CallAudioResetFunc reset, gpointer data,
    GError ** error);
void call_audio_bus_set_handset (CallAudioBus * bus, gboolean active);
void call_audio_bus_free (CallAudioBus * bus);

/* Takes the request. Pass NULL unless the actual state can be verified. */
void call_audio_request_complete (CallAudioRequest * request,
    const gchar * reply);

G_END_DECLS
