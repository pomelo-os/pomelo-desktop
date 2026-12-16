/* SPDX-License-Identifier: GPL-3.0-or-later */
/* media.c — 有沒有影片或音樂正在播（MPRIS；沒有任何 MPRIS 播放器時退回看 PulseAudio／PipeWire 有沒有正在出聲的串流）
 * 只在螢幕保護程式啟動的那一瞬間查一次，不常駐、不輪詢。 */
#define _GNU_SOURCE
#include "saver.h"
#include <pomelo.h>
#include <dbus/dbus.h>
#include <stdlib.h>
#include <string.h>

static int mpris_state(DBusConnection *c, const char *name)   /* 1 = Playing */
{
	DBusMessage *m = dbus_message_new_method_call(name, "/org/mpris/MediaPlayer2", "org.freedesktop.DBus.Properties", "Get");
	const char *iface = "org.mpris.MediaPlayer2.Player", *prop = "PlaybackStatus";
	dbus_message_append_args(m, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID);
	DBusError err;
	dbus_error_init(&err);
	DBusMessage *r = dbus_connection_send_with_reply_and_block(c, m, 300, &err);
	dbus_message_unref(m);
	int playing = 0;
	if (r) {
		DBusMessageIter it, v;
		if (dbus_message_iter_init(r, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_VARIANT) {
			dbus_message_iter_recurse(&it, &v);
			if (dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_STRING) {
				const char *s = NULL;
				dbus_message_iter_get_basic(&v, &s);
				playing = s && !strcmp(s, "Playing");
			}
		}
		dbus_message_unref(r);
	}
	dbus_error_free(&err);
	return playing;
}

int sv_media_playing(void)
{
	const char *fake = getenv("SV_FAKE_MEDIA");   /* 測試用 */
	if (fake) return atoi(fake) != 0;
	int players = 0, playing = 0;
	DBusError err;
	dbus_error_init(&err);
	DBusConnection *c = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
	dbus_error_free(&err);
	if (c) {
		dbus_connection_set_exit_on_disconnect(c, FALSE);
		DBusMessage *m = dbus_message_new_method_call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "ListNames");
		DBusMessage *r = dbus_connection_send_with_reply_and_block(c, m, 300, &err);
		dbus_message_unref(m);
		dbus_error_free(&err);
		if (r) {
			DBusMessageIter it, a;
			if (dbus_message_iter_init(r, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
				dbus_message_iter_recurse(&it, &a);
				while (dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_STRING) {
					const char *n = NULL;
					dbus_message_iter_get_basic(&a, &n);
					if (n && !strncmp(n, "org.mpris.MediaPlayer2.", 23)) { players++; if (mpris_state(c, n)) playing = 1; }
					dbus_message_iter_next(&a);
				}
			}
			dbus_message_unref(r);
		}
		dbus_connection_close(c);
		dbus_connection_unref(c);
	}
	if (playing) return 1;
	if (players) return 0;
	/* 沒有 MPRIS 播放器：看有沒有「沒有暫停」的音訊串流 */
	if (pm_have("pactl")) {
		char *o = pm_run("pactl list sink-inputs");
		int p = 0;
		if (o) {
			for (char *s = o; (s = strstr(s, "Corked: ")); s += 8) if (!strncmp(s + 8, "no", 2)) { p = 1; break; }
			free(o);
		}
		return p;
	}
	return 0;
}
