/* SPDX-License-Identifier: MIT */
#pragma once

#include <gio/gio.h>

typedef struct _BluezReconnect BluezReconnect;

BluezReconnect * bluez_reconnect_new (GMainContext *context);
void bluez_reconnect_set_manager (BluezReconnect *self, GDBusObjectManager *manager);
void bluez_reconnect_device (BluezReconnect *self, guint id, const gchar *path);
void bluez_reconnect_clear (BluezReconnect *self);
void bluez_reconnect_free (BluezReconnect *self);
