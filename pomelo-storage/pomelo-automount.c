/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-automount — 外接裝置自動掛載
 *
 * 由 pomelo-session 在背景啟動。插入隨身碟、行動硬碟、記憶卡時自動掛載到 /media/<使用者>/，
 * 並跳出通知（按一下通知開啟檔案管理員）。透過 udisks2，不需要管理員權限。
 *
 * 其他程式也用它來掛載與退出：
 *   pomelo-automount --mount /dev/sdb1    掛載後在檔案管理員開啟
 *   pomelo-automount --eject /dev/sdb1    退出整顆裝置（可以安全拔除時通知）
 *
 * 設定：storage.automount（預設 1）、storage.open_on_mount（插入後自動開檔案管理員，預設 0）
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <dbus/dbus.h>
#include <sys/inotify.h>
#include <poll.h>

static DBusConnection *bus;

/* 通知 id → 要開啟的資料夾 */
static struct { dbus_uint32_t id; char path[512]; } opens[16];
static int nopens;

static dbus_uint32_t notify(const char *icon, const char *summary, const char *body, const char *open_path)
{
	if (!bus) return 0;
	if (!body) body = "";
	if (!icon) icon = "";
	DBusMessage *m = dbus_message_new_method_call("org.freedesktop.Notifications", "/org/freedesktop/Notifications",
	                                              "org.freedesktop.Notifications", "Notify");
	const char *app = pm_tr("儲存空間");
	dbus_uint32_t rep = 0;
	dbus_int32_t timeout = -1;
	DBusMessageIter it, arr, dict;
	dbus_message_iter_init_append(m, &it);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &app);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &rep);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &icon);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &summary);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &body);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &arr);
	if (open_path) {
		const char *k = "default", *label = pm_tr("開啟");
		dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &k);
		dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &label);
	}
	dbus_message_iter_close_container(&it, &arr);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
	dbus_message_iter_close_container(&it, &dict);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &timeout);
	dbus_uint32_t id = 0;
	DBusMessage *r = dbus_connection_send_with_reply_and_block(bus, m, 2000, NULL);
	dbus_message_unref(m);
	if (r) {
		dbus_message_get_args(r, NULL, DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID);
		dbus_message_unref(r);
	}
	if (id && open_path) {
		int k = nopens < (int)LEN(opens) ? nopens++ : 0;
		opens[k].id = id;
		snprintf(opens[k].path, sizeof opens[k].path, "%s", open_path);
	}
	return id;
}

static void open_files(const char *path)
{
	if (fork() == 0) {
		setsid();
		execlp("pomelo-files", "pomelo-files", path, (char *)NULL);
		execlp("pomelo-open", "pomelo-open", path, (char *)NULL);
		_exit(127);
	}
}

static void bus_connect(void)
{
	bus = dbus_bus_get(DBUS_BUS_SESSION, NULL);
	if (!bus) return;
	dbus_connection_set_exit_on_disconnect(bus, FALSE);
	dbus_bus_add_match(bus, "type='signal',interface='org.freedesktop.Notifications',member='ActionInvoked'", NULL);
}

/* ---------------- 指令模式 ---------------- */

static int cmd_mount(const char *dev)
{
	char mp[512] = "", err[512] = "", name[160];
	pm_disks_scan();
	PmVolume *v = pm_volume_by_dev(dev);
	if (v && v->mount[0]) { open_files(v->mount); return 0; }
	if (pm_volume_mount(dev, mp, sizeof mp, err, sizeof err)) {
		v = pm_volume_by_dev(dev);
		char t[256];
		snprintf(t, sizeof t, pm_tr("無法掛載「%s」"), v ? pm_volume_name(v, name, sizeof name) : dev);
		notify("dialog-error", t, err, NULL);
		return 1;
	}
	if (mp[0]) open_files(mp);
	return 0;
}

static int cmd_eject(const char *dev)
{
	char err[512] = "", name[160] = "", t[256];
	pm_disks_scan();
	PmVolume *v = pm_volume_by_dev(dev);
	if (!v || !v->d) {
		notify("dialog-error", pm_tr("找不到裝置"), dev, NULL);
		return 1;
	}
	pm_volume_name(v, name, sizeof name);
	char drive[192];
	snprintf(drive, sizeof drive, "%s", v->drive);
	if (pm_drive_eject(drive, err, sizeof err)) {
		snprintf(t, sizeof t, pm_tr("無法退出「%s」"), name);
		/* 最常見的原因：還有程式開著上面的檔案 */
		if (strstr(err, "busy") || strstr(err, "target is busy"))
			snprintf(err, sizeof err, "%s", pm_tr("還有程式正在使用上面的檔案，請先關閉後再試一次。"));
		notify("dialog-error", t, err, NULL);
		return 1;
	}
	snprintf(t, sizeof t, pm_tr("可以安全移除「%s」了"), name);
	notify("media-eject", t, NULL, NULL);
	return 0;
}

/* ---------------- 背景模式 ---------------- */

static struct { char dev[64], uuid[64]; } seen[128];
static int nseen;

static int was_seen(const PmVolume *v)
{
	for (int i = 0; i < nseen; i++)
		if (!strcmp(seen[i].dev, v->dev) && !strcmp(seen[i].uuid, v->uuid)) return 1;
	return 0;
}

static void scan(int first)
{
	if (pm_disks_scan()) return;
	pm_conf_load();
	int automount = pm_conf_int("storage.automount", 1), open_after = pm_conf_int("storage.open_on_mount", 0);
	int nv;
	PmVolume *v = pm_volumes(&nv);
	/* 新清單：已經不在的裝置從 seen 移除，之後再插入會重新掛載 */
	static struct { char dev[64], uuid[64]; } now[128];
	int nnow = 0;
	for (int i = 0; i < nv; i++) {
		PmVolume *x = &v[i];
		if (!x->external || x->ignore || (!x->is_fs && !x->crypto)) continue;
		if (nnow < (int)LEN(now)) {
			snprintf(now[nnow].dev, sizeof now[0].dev, "%s", x->dev);
			snprintf(now[nnow].uuid, sizeof now[0].uuid, "%s", x->uuid);
			nnow++;
		}
		if (was_seen(x)) continue;
		char name[160], t[256], err[512] = "", mp[512] = "";
		pm_volume_name(x, name, sizeof name);
		if (x->crypto) {
			if (!first) {
				snprintf(t, sizeof t, pm_tr("已連接加密的裝置「%s」"), name);
				notify("drive-removable-media", t, pm_tr("加密的裝置需要手動解鎖，目前不會自動掛載。"), NULL);
			}
			continue;
		}
		if (x->mount[0] || !automount || !strcmp(x->fstype, "swap")) continue;
		if (pm_volume_mount(x->dev, mp, sizeof mp, err, sizeof err)) {
			snprintf(t, sizeof t, pm_tr("無法掛載「%s」"), name);
			notify("dialog-error", t, err, NULL);
			continue;
		}
		/* 登入時已經插著的裝置：靜靜掛載就好 */
		if (!first) {
			snprintf(t, sizeof t, pm_tr("已連接「%s」"), name);
			notify("drive-removable-media", t, pm_tr("按一下在檔案管理員中開啟"), mp);
			if (open_after && mp[0]) open_files(mp);
		}
	}
	memcpy(seen, now, sizeof now[0] * nnow);
	nseen = nnow;
}

static void handle_bus(void)
{
	if (!bus) return;
	dbus_connection_read_write(bus, 0);
	DBusMessage *m;
	while ((m = dbus_connection_pop_message(bus))) {
		if (dbus_message_is_signal(m, "org.freedesktop.Notifications", "ActionInvoked")) {
			dbus_uint32_t id;
			const char *key;
			if (dbus_message_get_args(m, NULL, DBUS_TYPE_UINT32, &id, DBUS_TYPE_STRING, &key, DBUS_TYPE_INVALID))
				for (int i = 0; i < nopens; i++)
					if (opens[i].id == id) { open_files(opens[i].path); opens[i].id = 0; }
		}
		dbus_message_unref(m);
	}
}

int main(int argc, char *argv[])
{
	signal(SIGCHLD, SIG_IGN);
	pm_conf_load();
	bus_connect();
	if (argc > 2 && !strcmp(argv[1], "--mount")) return cmd_mount(argv[2]);
	if (argc > 2 && !strcmp(argv[1], "--eject")) return cmd_eject(argv[2]);
	if (argc > 1) {
		fprintf(stderr, "用法：pomelo-automount [--mount 裝置 | --eject 裝置]\n");
		return 2;
	}
	/* 只跑一份 */
	if (bus && dbus_bus_request_name(bus, "org.pomelo.Automount", DBUS_NAME_FLAG_DO_NOT_QUEUE, NULL) !=
	    DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER)
		return 0;

	/* 裝置出現或消失時 /dev 和 /dev/disk/by-uuid 會有新檔案；
	 * 檔案系統偵測要一點時間，所以事件後延遲一下再掃，再補掃一次 */
	int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (in >= 0) {
		inotify_add_watch(in, "/dev", IN_CREATE | IN_DELETE);
		inotify_add_watch(in, "/dev/disk/by-uuid", IN_CREATE | IN_DELETE);
	}
	scan(1);
	long due1 = 0, due2 = 0;
	for (;;) {
		struct pollfd p[2] = { { in, POLLIN, 0 }, { -1, POLLIN, 0 } };
		int bfd = -1;
		if (bus && dbus_connection_get_unix_fd(bus, &bfd)) p[1].fd = bfd;
		long now = pm_now_ms(), wait = 30000;   /* 沒有 inotify 時也每 30 秒補掃一次 */
		if (due1) wait = MIN(wait, MAX(0, due1 - now));
		if (due2) wait = MIN(wait, MAX(0, due2 - now));
		int r = poll(p, 2, (int)wait);
		now = pm_now_ms();
		if (r > 0 && (p[0].revents & POLLIN)) {
			char buf[4096] __attribute__((aligned(8)));
			ssize_t n;
			int relevant = 0;
			while ((n = read(in, buf, sizeof buf)) > 0)
				for (char *q = buf; q < buf + n;) {
					struct inotify_event *e = (struct inotify_event *)q;
					/* /dev 底下只看磁碟類（sd*、mmcblk*、nvme*、sr*）；by-uuid 底下都算 */
					if (!e->len || !strncmp(e->name, "sd", 2) || !strncmp(e->name, "mmcblk", 6) ||
					    !strncmp(e->name, "nvme", 4) || !strncmp(e->name, "sr", 2) || strchr(e->name, '-'))
						relevant = 1;
					q += sizeof *e + e->len;
				}
			if (relevant) { due1 = now + 800; due2 = now + 3000; }
		}
		if (r > 0 && (p[1].revents & (POLLIN | POLLHUP))) handle_bus();
		if (bus && !dbus_connection_get_is_connected(bus)) return 0;   /* 工作階段結束 */
		if ((due1 && now >= due1) || (due2 && now >= due2) || r == 0) {
			if (due1 && now >= due1) due1 = 0;
			else if (due2 && now >= due2) due2 = 0;
			scan(0);
		}
	}
}
