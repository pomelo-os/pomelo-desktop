/* SPDX-License-Identifier: GPL-3.0-or-later */
/* notify.c — 通知（freedesktop Notifications；同一件事 24 小時只通知一次）。沒有常駐行程：送出後只留一個子行程等最多 40 秒的點擊 */
#include "bk.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#ifdef BK_DBUS
#include <dbus/dbus.h>
#endif

int bk_notify_throttle(const char *key, time_t now, int hours)
{
	char d[BK_PATH], f[BK_PATH + 120], k[64];
	size_t j = 0;
	for (const char *p = key; *p && j < sizeof k - 1; p++) k[j++] = (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-' ? *p : '_';
	k[j] = 0;
	bk_cachedir(d, sizeof d);
	bk_mkdir_p(d, 0700);
	snprintf(f, sizeof f, "%s/notify-%s", d, k);
	char *t = bk_read_file(f, 32, NULL);
	if (t) { time_t last = (time_t)atol(t); free(t); if (now - last < hours * 3600L && now >= last) return 0; }
	char b[32]; int n = snprintf(b, sizeof b, "%ld\n", (long)now);
	bk_write_atomic(f, b, (size_t)n, 0600);
	return 1;
}
int bk_notify(const char *key, const char *title, const char *body, const char *page)
{
	if (!bk_notify_throttle(key, bk_now(), 24)) return 0;
	const char *log = getenv("POMELO_BACKUP_NOTIFY_LOG");
	if (log && *log) {                                   /* 測試：寫進檔案，不碰 D-Bus */
		FILE *f = fopen(log, "a");
		if (f) { fprintf(f, "%s\t%s\t%s\t%s\n", key, title, body, page ? page : ""); fclose(f); }
		return 1;
	}
#ifdef BK_DBUS
	DBusError err;
	dbus_error_init(&err);
	DBusConnection *bus = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
	if (!bus) { dbus_error_free(&err); return 1; }
	dbus_connection_set_exit_on_disconnect(bus, FALSE);
	DBusMessage *m = dbus_message_new_method_call("org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "Notify");
	const char *app = "pomelo-backup", *icon = "pomelo-backup";
	dbus_uint32_t rep = 0;
	dbus_int32_t timeout = 30000;
	DBusMessageIter it, arr, dict;
	dbus_message_iter_init_append(m, &it);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &app);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &rep);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &icon);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &title);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &body);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &arr);
	const char *k = "default", *lbl = "open";
	dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &k);
	dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &lbl);
	dbus_message_iter_close_container(&it, &arr);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
	dbus_message_iter_close_container(&it, &dict);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &timeout);
	DBusMessage *r = dbus_connection_send_with_reply_and_block(bus, m, 3000, &err);
	dbus_message_unref(m);
	if (!r) { dbus_error_free(&err); dbus_connection_close(bus); dbus_connection_unref(bus); return 1; }
	dbus_uint32_t id = 0;
	dbus_message_get_args(r, NULL, DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID);
	dbus_message_unref(r);
	pid_t p = fork();
	if (p == 0) {
		setsid();
		dbus_bus_add_match(bus, "type='signal',interface='org.freedesktop.Notifications'", NULL);
		dbus_connection_flush(bus);
		time_t end = time(NULL) + 40;
		int clicked = 0;
		while (time(NULL) < end && !clicked) {
			dbus_connection_read_write(bus, 1000);
			DBusMessage *msg;
			while ((msg = dbus_connection_pop_message(bus))) {
				if (dbus_message_is_signal(msg, "org.freedesktop.Notifications", "ActionInvoked")) {
					dbus_uint32_t nid = 0; const char *key2 = NULL;
					dbus_message_get_args(msg, NULL, DBUS_TYPE_UINT32, &nid, DBUS_TYPE_STRING, &key2, DBUS_TYPE_INVALID);
					if (nid == id) clicked = 1;
				} else if (dbus_message_is_signal(msg, "org.freedesktop.Notifications", "NotificationClosed")) {
					dbus_uint32_t nid = 0;
					dbus_message_get_args(msg, NULL, DBUS_TYPE_UINT32, &nid, DBUS_TYPE_INVALID);
					if (nid == id) end = 0;
				}
				dbus_message_unref(msg);
			}
		}
		if (clicked) {
			char self[400] = "pomelo-backup";
			ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
			if (n > 0) self[n] = 0;
			execl(self, self, "--page", page && *page ? page : "backup", (char *)NULL);
		}
		_exit(0);
	}
	dbus_connection_close(bus);
	dbus_connection_unref(bus);
#else
	(void)page;
	const char *a[] = { "notify-send", "-a", "pomelo-backup", title, body, NULL };
	bk_run_quiet(a);
#endif
	return 1;
}
