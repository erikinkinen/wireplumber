/* WirePlumber
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <wp/wp.h>

G_BEGIN_DECLS

typedef struct _CallVolume CallVolume;
typedef void (*CallVolumeChangedFunc) (guint level, gboolean muted, gpointer data);
typedef void (*CallVolumeReadyFunc) (gboolean ready, gpointer data);

/* A temporary volume target for one active call. All operations and
 * callbacks run on the core's main context. Both level endpoints are audible.
 * The caller owns the callback data until call_volume_free(). */
CallVolume * call_volume_new (WpCore *core, guint max_level, guint level,
    gboolean muted, CallVolumeChangedFunc changed, gpointer data);

/* Optional for paths that require a working slider before opening audio.
 * TRUE follows verification of the initial gain and mute. FALSE indicates
 * startup failure or loss of the sink. Uses the constructor's user data. */
void call_volume_watch_ready (CallVolume *self, CallVolumeReadyFunc callback);

/* Publish verified state after the latest request settles. Never feed an
 * earlier worker completion back into a more recent volume request. */
void call_volume_sync (CallVolume *self, guint level, gboolean muted);
void call_volume_free (CallVolume *self);

G_END_DECLS
