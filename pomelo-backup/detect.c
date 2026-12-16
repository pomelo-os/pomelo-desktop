/* SPDX-License-Identifier: GPL-3.0-or-later */
/* detect.c — 偵測電腦上既有的備份跡象（唯讀）並判斷「有沒有備份」
 *
 * 誠實原則：「偵測到備份工具的設定」不等於「備份有效」。每一筆都標明最後一次備份的時間（取得不到就是未知）、
 * 是否與系統同一顆硬碟、是否算備份（雲端同步資料夾不算：刪掉一邊，另一邊也跟著沒了）。
 * 測試：POMELO_BACKUP_ROOT 指到假的根目錄（讀 /etc、/proc、/sys、/timeshift 都從那裡讀），指令用 PATH 前面的假程式。 */
#include "bk.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct { BkDet *v; int n, max; } Out;
static BkDet *add(Out *o, const char *id, const char *name, int kind, const char *where, time_t last, int counts)
{
	if (o->n >= o->max) return NULL;
	BkDet *d = &o->v[o->n++];
	memset(d, 0, sizeof *d);
	bk_cpy(d->id, sizeof d->id, id); bk_cpy(d->name, sizeof d->name, name); bk_cpy(d->where, sizeof d->where, where);
	d->kind = kind; d->last = last; d->ok = -1; d->same_disk = -1; d->counts = counts;
	/* 與家目錄同一顆硬碟（同一個 st_dev）？ */
	struct stat a, b;
	if (where[0] == '/' && !stat(where, &a) && !stat(bk_home(), &b)) d->same_disk = a.st_dev == b.st_dev;
	return d;
}
static int exists(const char *p) { return access(p, F_OK) == 0; }
static int nonempty_dir(const char *p)
{
	DIR *D = opendir(p);
	if (!D) return 0;
	struct dirent *e; int has = 0;
	while ((e = readdir(D))) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) { has = 1; break; }
	closedir(D);
	return has;
}
/* 一個資料夾裡最新的項目的修改時間（不遞迴）；沒有項目回傳 0 */
static time_t newest_child(const char *dir, int *count)
{
	DIR *D = opendir(dir);
	if (!D) return 0;
	time_t best = 0; int c = 0;
	struct dirent *e;
	while ((e = readdir(D))) {
		if (e->d_name[0] == '.') continue;
		struct stat st;
		if (fstatat(dirfd(D), e->d_name, &st, AT_SYMLINK_NOFOLLOW)) continue;
		c++;
		if (st.st_mtime > best) best = st.st_mtime;
	}
	closedir(D);
	if (count) *count = c;
	return best;
}
static int has_word(const char *text, const char *const *words)
{
	char *low = strdup(text);
	for (char *p = low; *p; p++) *p = (char)tolower((unsigned char)*p);
	int hit = 0;
	for (int i = 0; words[i] && !hit; i++) hit = strstr(low, words[i]) != NULL;
	free(low);
	return hit;
}
static const char *const BK_WORDS[] = { "rsync", "restic", "borg", "duplicity", "rclone", "rdiff-backup", "backup", "snapper", "timeshift", "tar -c", "tar c", "kopia", NULL };

/* 掛載點（外接碟、網路磁碟）：/media、/run/media、/mnt 底下 */
static int ext_mounts(char mnts[][BK_PATH], int max)
{
	char f[BK_PATH];
	bk_path(f, sizeof f, "/proc/self/mountinfo");
	char *t = bk_read_file(f, 4 << 20, NULL);
	int n = 0;
	if (!t) return 0;
	char *sv = NULL;
	for (char *l = strtok_r(t, "\n", &sv); l && n < max; l = strtok_r(NULL, "\n", &sv)) {
		char a[24], root[BK_PATH], mnt[BK_PATH];
		int id, par;
		if (sscanf(l, "%d %d %23s %1023s %1023s", &id, &par, a, root, mnt) != 5) continue;
		for (char *s = mnt, *o = mnt; ; s++) { if (s[0] == '\\' && s[1] == '0' && s[2] == '4' && s[3] == '0') { *o++ = ' '; s += 3; } else if (!(*o++ = *s)) break; }
		const char *pre[] = { "/media/", "/run/media/", "/mnt/" };
		for (int i = 0; i < 3; i++) if (!strncmp(mnt, pre[i], strlen(pre[i]))) { bk_cpy(mnts[n++], BK_PATH, mnt); break; }
	}
	free(t);
	return n;
}
static int is_restic_repo(const char *d) { char p[BK_PATH + 32]; snprintf(p, sizeof p, "%s/config", d); if (!exists(p)) return 0; snprintf(p, sizeof p, "%s/keys", d); if (!exists(p)) return 0; snprintf(p, sizeof p, "%s/snapshots", d); return exists(p); }
static int is_borg_repo(const char *d)
{
	char p[BK_PATH + 32]; snprintf(p, sizeof p, "%s/README", d);
	char *t = bk_read_file(p, 4096, NULL);
	int r = t && strstr(t, "Borg Backup repository");
	free(t);
	return r;
}
static void scan_repos(Out *o, const char *dir, int depth)
{
	DIR *D = opendir(dir);
	if (!D) return;
	struct dirent *e;
	while ((e = readdir(D))) {
		if (e->d_name[0] == '.') continue;
		char f[BK_PATH * 2];
		snprintf(f, sizeof f, "%s/%s", dir, e->d_name);
		struct stat st;
		if (lstat(f, &st) || !S_ISDIR(st.st_mode)) continue;
		char sn[BK_PATH * 2 + 16];
		if (is_restic_repo(f)) { snprintf(sn, sizeof sn, "%s/snapshots", f); BkDet *d = add(o, "restic", "restic", BK_DET_EXTDRIVE, f, newest_child(sn, NULL), 1); if (d) bk_cpy(d->note, sizeof d->note, _("在外接硬碟或網路位置上找到 restic 備份庫")); }
		else if (is_borg_repo(f)) { BkDet *d = add(o, "borg", "BorgBackup", BK_DET_EXTDRIVE, f, newest_child(f, NULL), 1); if (d) { char dd[BK_PATH * 2 + 8]; snprintf(dd, sizeof dd, "%s/data", f); time_t t = newest_child(dd, NULL); if (t > d->last) d->last = t; bk_cpy(d->note, sizeof d->note, _("在外接硬碟或網路位置上找到 Borg 備份庫")); } }
		else if (!strcmp(e->d_name, "timeshift")) { snprintf(sn, sizeof sn, "%s/snapshots", f); BkDet *d = add(o, "timeshift", "Timeshift", BK_DET_EXTDRIVE, f, newest_child(sn, NULL), 1); if (d) bk_cpy(d->note, sizeof d->note, _("在外接硬碟上找到 Timeshift 快照")); }
		else if (!strcmp(e->d_name, "pomelo-backup")) { /* 本工具的：由計畫那邊報告 */ }
		else if (depth < 1) scan_repos(o, f, depth + 1);
	}
	closedir(D);
}

/* 啟動時間：systemctl show 的時間戳（--timestamp=unix） */
static time_t unit_last(const char *unit, int user, int *ok)
{
	const char *a1[] = { "systemctl", "show", "--timestamp=unix", "-p", "ExecMainExitTimestamp", "-p", "Result", "-p", "ExecMainStatus", unit, NULL };
	const char *a2[] = { "systemctl", "--user", "show", "--timestamp=unix", "-p", "ExecMainExitTimestamp", "-p", "Result", "-p", "ExecMainStatus", unit, NULL };
	int rc = 0;
	char *o = bk_capture(user ? a2 : a1, 5, &rc);
	time_t t = 0;
	if (ok) *ok = -1;
	if (o && !rc) {
		char *sv = NULL;
		for (char *l = strtok_r(o, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
			if (!strncmp(l, "ExecMainExitTimestamp=@", 23)) t = (time_t)atol(l + 23);
			else if (!strncmp(l, "Result=", 7) && ok && t >= 0) *ok = !strcmp(l + 7, "success");
		}
	}
	free(o);
	return t;
}
static void scan_units(Out *o, const char *dir, int user)
{
	DIR *D = opendir(dir);
	if (!D) return;
	struct dirent *e;
	while ((e = readdir(D))) {
		size_t l = strlen(e->d_name);
		if (l < 9 || strcmp(e->d_name + l - 8, ".service") || !strncmp(e->d_name, "pomelo-backup", 13)) continue;
		char f[BK_PATH * 2];
		snprintf(f, sizeof f, "%s/%s", dir, e->d_name);
		char *t = bk_read_file(f, 65536, NULL);
		if (!t) continue;
		char *ex = strstr(t, "ExecStart=");
		int hit = (ex && has_word(ex, BK_WORDS)) || has_word(e->d_name, BK_WORDS);
		free(t);
		if (!hit) continue;
		char tm[BK_PATH * 2];
		snprintf(tm, sizeof tm, "%.*s.timer", (int)(strlen(f) - 8), f);
		if (access(tm, F_OK)) continue;                       /* 沒有對應的定時器：不是排程 */
		int ok; time_t last = unit_last(e->d_name, user, &ok);
		BkDet *d = add(o, "timer", e->d_name, BK_DET_TIMER, f, last, 1);
		if (d) { d->ok = ok; d->same_disk = -1; bk_cpy(d->note, sizeof d->note, _("systemd 定時器裡有備份用的排程（只能確認有排程，不能確認備份內容）")); }
	}
	closedir(D);
}
static void scan_cron_text(Out *o, const char *text, const char *where)
{
	char *c = strdup(text), *sv = NULL;
	for (char *l = strtok_r(c, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
		while (*l == ' ' || *l == '\t') l++;
		if (!*l || *l == '#') continue;
		if (!has_word(l, BK_WORDS) || strstr(l, "pomelo-backup")) continue;
		BkDet *d = add(o, "cron", "cron", BK_DET_CRON, where, 0, 1);
		if (d) { bk_cpy(d->note, sizeof d->note, l); }
		break;
	}
	free(c);
}
static void scan_cron(Out *o)
{
	const char *files[] = { "/etc/crontab" };
	char p[BK_PATH];
	for (size_t i = 0; i < LEN_(files); i++) { char *t = bk_read_file(bk_path(p, sizeof p, files[i]), 65536, NULL); if (t) { scan_cron_text(o, t, files[i]); free(t); } }
	const char *dirs[] = { "/etc/cron.d", "/etc/cron.daily", "/etc/cron.weekly", "/etc/cron.hourly", "/etc/cron.monthly", "/var/spool/cron", "/var/spool/cron/crontabs" };
	for (size_t i = 0; i < LEN_(dirs); i++) {
		bk_path(p, sizeof p, dirs[i]);
		DIR *D = opendir(p);
		if (!D) continue;
		struct dirent *e;
		while ((e = readdir(D))) {
			if (e->d_name[0] == '.') continue;
			char f[BK_PATH * 2]; snprintf(f, sizeof f, "%s/%s", p, e->d_name);
			char *t = bk_read_file(f, 65536, NULL);
			if (!t) continue;
			char w[BK_PATH * 2]; snprintf(w, sizeof w, "%s/%s", dirs[i], e->d_name);
			if (strstr(dirs[i], "cron.daily") || strstr(dirs[i], "cron.weekly") || strstr(dirs[i], "cron.hourly") || strstr(dirs[i], "cron.monthly")) {
				if (has_word(e->d_name, BK_WORDS) || has_word(t, BK_WORDS)) { BkDet *d = add(o, "cron", "cron", BK_DET_CRON, w, 0, 1); if (d) bk_cpy(d->note, sizeof d->note, _("cron 排程裡有備份用的指令碼")); }
			} else scan_cron_text(o, t, w);
			free(t);
		}
		closedir(D);
	}
	const char *a[] = { "crontab", "-l", NULL };
	int rc = 0;
	char *t = bk_capture(a, 5, &rc);
	if (t && !rc) scan_cron_text(o, t, "crontab -l");
	free(t);
}
static time_t parse_lvtime(const char *s)
{
	struct tm tm; memset(&tm, 0, sizeof tm);
	if (!strptime(s, "%Y-%m-%d %H:%M:%S", &tm)) return 0;
	tm.tm_isdst = -1;
	return mktime(&tm);
}
static void scan_fs_snapshots(Out *o)
{
	const char *zf[] = { "zfs", "list", "-t", "snapshot", "-H", "-p", "-o", "name,creation", "-s", "creation", NULL };
	int rc = 0;
	char *t = bk_capture(zf, 10, &rc);
	if (t && !rc && t[0]) {
		time_t last = 0; char name[300] = "";
		char *sv = NULL;
		for (char *l = strtok_r(t, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) { char nm[300]; long c; if (sscanf(l, "%299s %ld", nm, &c) == 2) { if (c > last) { last = c; bk_cpy(name, sizeof name, nm); } } }
		if (last) { BkDet *d = add(o, "zfs", "ZFS", BK_DET_SNAP, name, last, 1); if (d) { d->same_disk = 1; bk_cpy(d->note, sizeof d->note, _("ZFS 快照在同一個儲存池上；硬碟壞掉時快照也一起不見，不是異地備份")); } }
	}
	free(t);
	const char *lv[] = { "lvs", "--noheadings", "--separator", ",", "-o", "lv_name,lv_attr,lv_time", NULL };
	t = bk_capture(lv, 10, &rc);
	if (t && !rc) {
		time_t last = 0; char name[100] = "";
		char *sv = NULL;
		for (char *l = strtok_r(t, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
			while (*l == ' ') l++;
			char *c1 = strchr(l, ','); if (!c1) continue;
			*c1++ = 0;
			char *c2 = strchr(c1, ','); if (!c2) continue;
			*c2++ = 0;
			if (c1[0] != 's' && c1[0] != 'S') continue;                    /* 快照 */
			time_t tt = parse_lvtime(c2);
			if (tt > last) { last = tt; bk_cpy(name, sizeof name, l); }
		}
		if (last) { BkDet *d = add(o, "lvm", "LVM", BK_DET_SNAP, name, last, 1); if (d) { d->same_disk = 1; bk_cpy(d->note, sizeof d->note, _("LVM 快照在同一組硬碟上，不是異地備份")); } }
	}
	free(t);
}

int bk_detect(BkDet *out, int max)
{
	Out o = { out, 0, max };
	char p[BK_PATH], q[BK_PATH * 2];
	const char *h = bk_home();
	/* Timeshift */
	if (exists(bk_path(p, sizeof p, "/etc/timeshift/timeshift.json")) || exists(bk_path(p, sizeof p, "/timeshift/snapshots"))) {
		bk_path(p, sizeof p, "/timeshift/snapshots");
		int c = 0; time_t t = newest_child(p, &c);
		BkDet *d = add(&o, "timeshift", "Timeshift", BK_DET_SNAP, "/timeshift/snapshots", t, 1);
		if (d) { struct stat a, b; if (!stat(p, &a) && !stat(bk_path(q, sizeof q, "/"), &b)) d->same_disk = a.st_dev == b.st_dev; bk_cpy(d->note, sizeof d->note, c ? _("Timeshift 只備份系統檔案（不含個人資料夾），而且通常和系統在同一顆硬碟上") : _("找到 Timeshift 的設定，但沒有快照")); }
	}
	/* snapper */
	bk_path(p, sizeof p, "/etc/snapper/configs");
	if (nonempty_dir(p)) {
		time_t t = 0; const char *sd[] = { "/.snapshots", "/home/.snapshots" };
		for (int i = 0; i < 2; i++) { char s[BK_PATH]; time_t x = newest_child(bk_path(s, sizeof s, sd[i]), NULL); if (x > t) t = x; }
		BkDet *d = add(&o, "snapper", "snapper", BK_DET_SNAP, "/.snapshots", t, 1);
		if (d) { d->same_disk = 1; bk_cpy(d->note, sizeof d->note, _("btrfs 快照在同一顆硬碟上，不是異地備份")); }
	}
	/* restic */
	snprintf(q, sizeof q, "%s/.config/restic", h);
	if (exists(q) || exists(bk_path(p, sizeof p, "/etc/restic")) || exists(bk_path(p, sizeof p, "/usr/local/bin/restic-backup.sh"))) { BkDet *d = add(&o, "restic", "restic", BK_DET_TOOL, q, 0, 0); if (d) bk_cpy(d->note, sizeof d->note, _("偵測到 restic 的設定，但找不到備份庫；請確認備份真的有在跑")); }
	/* borg／borgmatic */
	snprintf(q, sizeof q, "%s/.config/borgmatic", h);
	if (exists(q) || exists(bk_path(p, sizeof p, "/etc/borgmatic/config.yaml")) || exists(bk_path(p, sizeof p, "/etc/borgmatic.d"))) { BkDet *d = add(&o, "borgmatic", "borgmatic", BK_DET_TOOL, q, 0, 0); if (d) bk_cpy(d->note, sizeof d->note, _("偵測到 borgmatic 的設定；備份庫的最近時間要看 systemd 定時器或外接硬碟")); }
	/* rsnapshot */
	bk_path(p, sizeof p, "/etc/rsnapshot.conf");
	char *rs = bk_read_file(p, 1 << 20, NULL);
	if (rs) {
		char root[BK_PATH] = "";
		char *sv = NULL;
		for (char *l = strtok_r(rs, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) if (!strncmp(l, "snapshot_root", 13)) { char *v = l + 13; while (*v == ' ' || *v == '\t') v++; bk_cpy(root, sizeof root, v); size_t n = strlen(root); while (n && (root[n - 1] == '/' || root[n - 1] == ' ' || root[n - 1] == '\t')) root[--n] = 0; }
		char s[BK_PATH * 2]; bk_path(s, sizeof s, root);
		time_t t = root[0] ? newest_child(s, NULL) : 0;
		BkDet *d = add(&o, "rsnapshot", "rsnapshot", BK_DET_TOOL, root[0] ? root : "/etc/rsnapshot.conf", t, 1);
		if (d) bk_cpy(d->note, sizeof d->note, t ? _("找到 rsnapshot 的快照資料夾") : _("找到 rsnapshot 的設定，但快照資料夾是空的"));
		free(rs);
	}
	/* Déjà Dup／Duplicity */
	snprintf(q, sizeof q, "%s/.cache/deja-dup", h);
	char q2[BK_PATH * 2]; snprintf(q2, sizeof q2, "%s/.cache/duplicity", h);
	if (exists(q) || exists(q2)) {
		time_t t = newest_child(exists(q) ? q : q2, NULL), t2 = newest_child(q2, NULL);
		if (t2 > t) t = t2;
		BkDet *d = add(&o, "duplicity", "Déjà Dup／Duplicity", BK_DET_TOOL, exists(q) ? q : q2, t, 1);
		if (d) bk_cpy(d->note, sizeof d->note, _("從快取資料夾推測最近一次執行時間；備份實際放在哪裡要看它的設定"));
	}
	/* Back In Time */
	snprintf(q, sizeof q, "%s/.config/backintime/config", h);
	char *bit = bk_read_file(q, 1 << 20, NULL);
	if (bit) {
		char path[BK_PATH] = "";
		char *sv = NULL;
		for (char *l = strtok_r(bit, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) if (strstr(l, "snapshots.path=")) bk_cpy(path, sizeof path, strstr(l, "snapshots.path=") + 15);
		char sd[BK_PATH * 2]; snprintf(sd, sizeof sd, "%s/backintime", path);
		time_t t = path[0] ? newest_child(sd, NULL) : 0;
		BkDet *d = add(&o, "backintime", "Back In Time", BK_DET_TOOL, path[0] ? path : q, t, 1);
		if (d) bk_cpy(d->note, sizeof d->note, t ? _("找到 Back In Time 的快照資料夾") : _("找到 Back In Time 的設定，但沒有找到快照"));
		free(bit);
	}
	/* Bacula／Bareos 用戶端 */
	const char *bb[] = { "/etc/bacula/bacula-fd.conf", "/etc/bareos/bareos-fd.conf", "/etc/bareos/bareos-fd.d" };
	for (int i = 0; i < 3; i++) if (exists(bk_path(p, sizeof p, bb[i]))) { BkDet *d = add(&o, "bacula", i ? "Bareos" : "Bacula", BK_DET_TOOL, bb[i], 0, 1); if (d) bk_cpy(d->note, sizeof d->note, _("這台電腦有備份伺服器的用戶端；最近一次備份要到伺服器上看，這裡無法判斷")); break; }
	/* rclone（設定了雲端帳號不等於在備份） */
	snprintf(q, sizeof q, "%s/.config/rclone/rclone.conf", h);
	if (exists(q)) { BkDet *d = add(&o, "rclone", "rclone", BK_DET_SYNC, q, 0, 0); if (d) bk_cpy(d->note, sizeof d->note, _("只是設定了雲端帳號；有沒有排程在同步，看下面的 systemd 與 cron")); }
	/* 雲端同步資料夾：不算備份 */
	static const struct { const char *id, *name, *path; } syn[] = {
		{ "nextcloud", "Nextcloud", "%s/.config/Nextcloud/nextcloud.cfg" }, { "dropbox", "Dropbox", "%s/.dropbox" },
		{ "onedrive", "OneDrive", "%s/.config/onedrive" }, { "syncthing", "Syncthing", "%s/.config/syncthing" },
		{ "syncthing", "Syncthing", "%s/.local/state/syncthing" }, { "mega", "MEGA", "%s/.local/share/data/Mega Limited" }, { "insync", "Insync", "%s/.config/Insync" } };
	for (size_t i = 0; i < LEN_(syn); i++) {
		snprintf(q, sizeof q, syn[i].path, h);
		if (!exists(q)) continue;
		int dup = 0; for (int k = 0; k < o.n; k++) if (!strcmp(o.v[k].id, syn[i].id)) dup = 1;
		if (dup) continue;
		BkDet *d = add(&o, syn[i].id, syn[i].name, BK_DET_SYNC, q, 0, 0);
		if (d) bk_cpy(d->note, sizeof d->note, _("這是「同步」不是「備份」：在一邊刪掉或被勒索軟體加密，另一邊也會跟著變"));
	}
	/* 排程：systemd 與 cron */
	bk_path(p, sizeof p, "/etc/systemd/system");
	scan_units(&o, p, 0);
	snprintf(q, sizeof q, "%s/.config/systemd/user", h);
	scan_units(&o, q, 1);
	scan_cron(&o);
	/* 外接硬碟與網路磁碟上的備份庫 */
	char (*mnts)[BK_PATH] = malloc(32 * BK_PATH);
	int nm = mnts ? ext_mounts(mnts, 32) : 0;
	for (int i = 0; i < nm; i++) { char real[BK_PATH]; bk_path(real, sizeof real, mnts[i]); scan_repos(&o, real, 0); }
	free(mnts);
	scan_fs_snapshots(&o);
	return o.n;
}

/* ---------------------------------------------------------------- Pomelo 自己的備份併入偵測結果 */
int bk_detect_with_plans(BkDet *out, int max)
{
	int n = bk_detect(out, max);
	BkPlanStatus *ps = calloc(32, sizeof *ps);
	int np = ps ? bk_status_all(ps, 32, 1) : 0;
	for (int i = 0; i < np && n < max; i++) {
		BkDet *d = &out[n++];
		memset(d, 0, sizeof *d);
		bk_cpy(d->id, sizeof d->id, "pomelo"); snprintf(d->name, sizeof d->name, "Pomelo %s", ps[i].plan.name);
		d->kind = BK_DET_POMELO; d->counts = 1; d->last = ps[i].last_ok; d->bytes = ps[i].bytes;
		d->ok = ps[i].last_status == BK_EXIT_OK || ps[i].last_status == BK_EXIT_WARN ? 1 : ps[i].last_status == BK_EXIT_UNAVAIL ? -1 : (ps[i].last_try ? 0 : -1);
		d->same_disk = -1;
		if (ps[i].plan.kind == BK_KIND_LOCAL || ps[i].plan.kind == BK_KIND_USB || ps[i].plan.kind == BK_KIND_NET) {
			bk_cpy(d->where, sizeof d->where, ps[i].plan.dest);
			BkDest ds; bk_dest_probe(ps[i].plan.dest, &ps[i].plan, &ds);
			d->same_disk = ps[i].plan.kind == BK_KIND_LOCAL ? ds.same_dev_as_src : 0;
			if (ps[i].plan.kind == BK_KIND_LOCAL && !ds.removable) { struct stat a, b; if (!stat(bk_home(), &a) && !stat(ps[i].plan.dest, &b) && a.st_dev == b.st_dev) d->same_disk = 1; }
			if (ps[i].plan.dest_label[0]) snprintf(d->note, sizeof d->note, "%s", ps[i].plan.dest_label);
			else if (ds.label[0]) snprintf(d->note, sizeof d->note, "%s", ds.label);
		}
		if (ps[i].plan.paused) bk_cpy(d->note, sizeof d->note, _("已暫停"));
	}
	free(ps);
	return n;
}

/* ---------------------------------------------------------------- 判斷 */
static void ack_path(char *out, size_t n) { char d[BK_PATH]; snprintf(out, n, "%s/ack", bk_cfgdir(d, sizeof d)); }
int bk_ack_read(time_t *until)
{
	char f[BK_PATH + 8];
	ack_path(f, sizeof f);
	char *t = bk_read_file(f, 64, NULL);
	if (!t) { *until = 0; return 0; }
	*until = (time_t)atol(t);
	free(t);
	return *until > 0;
}
int bk_ack_set(int days)
{
	char d[BK_PATH], f[BK_PATH + 8];
	ack_path(f, sizeof f);
	if (days <= 0) return unlink(f);
	bk_cfgdir(d, sizeof d);
	bk_mkdir_p(d, 0700);
	char b[32]; int n = snprintf(b, sizeof b, "%ld\n", (long)(bk_now() + days * 86400L));
	return bk_write_atomic(f, b, (size_t)n, 0600);
}
static const char *ADVICE_WHY = N_("硬碟故障、誤刪、勒索軟體、被入侵時，備份是唯一能救回資料的方法。");
void bk_judge(const BkDet *d, int nd, time_t now, int warn_days, time_t ack_until, BkJudge *j)
{
	memset(j, 0, sizeof *j);
	if (warn_days <= 0) warn_days = 7;
	const BkDet *best = NULL, *recent_good = NULL, *recent_same = NULL, *unknown = NULL;
	int ncount = 0, nsync = 0;
	for (int i = 0; i < nd; i++) {
		if (!d[i].counts) { if (d[i].kind == BK_DET_SYNC) nsync++; continue; }
		ncount++;
		if (d[i].last > 0) {
			if (!best || d[i].last > best->last) best = &d[i];
			long days = (long)((now - d[i].last) / 86400);
			if (days <= warn_days && d[i].ok != 0) {
				if (d[i].same_disk == 1) { if (!recent_same || d[i].last > recent_same->last) recent_same = &d[i]; }
				else if (!recent_good || d[i].last > recent_good->last) recent_good = &d[i];
			}
		} else if (!unknown) unknown = &d[i];
	}
	char when[64], ago[64];
	const BkDet *pick = recent_good ? recent_good : recent_same ? recent_same : best;
	if (pick) { bk_fmt_date(pick->last, when, sizeof when); bk_fmt_ago(pick->last, now, ago, sizeof ago); j->last = pick->last; j->days = (int)((now - pick->last) / 86400); bk_cpy(j->where, sizeof j->where, pick->where); j->ok = pick->ok; }
	char why[300];
	snprintf(why, sizeof why, "%s", _(ADVICE_WHY));
	char sfx[400];
	snprintf(sfx, sizeof sfx, "%s", _("建議做法：設定自動備份，並遵守 3-2-1 原則——3 份資料、2 種儲存媒體、1 份放在異地（例如另一棟房子或雲端）。按「設定備份」用精靈建立。"));
	if (recent_good) {
		const BkDet *g = recent_good;
		if (g->bytes && g->bytes < (1u << 20)) {
			j->level = BK_LV_WARN;
			snprintf(j->title, sizeof j->title, "%s", _("備份幾乎是空的"));
			snprintf(j->detail, sizeof j->detail, _("%s（%s）最後一次備份是 %s，但裡面只有一點點資料。"), g->name, g->where, when);
			snprintf(j->advice, sizeof j->advice, "%s\n%s", _("為什麼重要：備份是空的，等於沒有備份。請檢查備份的來源資料夾有沒有設對。"), sfx);
			goto ack;
		}
		j->level = BK_LV_OK;
		const char *what = g->note[0] && g->kind == BK_DET_POMELO ? g->note : "";
		const char *loc = what[0] ? what : g->where;
		if (what[0]) snprintf(j->title, sizeof j->title, _("有備份，最後一次是 %s，存在 %s"), ago, what);
		else snprintf(j->title, sizeof j->title, _("有備份，最後一次是 %s"), ago);
		if (g->kind == BK_DET_POMELO) snprintf(j->detail, sizeof j->detail, _("%s：%s，存在 %s。每次備份後會自動驗證。"), g->name, when, loc);
		else snprintf(j->detail, sizeof j->detail, _("%s：%s（%s）。偵測到備份工具或排程，不代表備份內容一定能還原；建議偶爾試著還原一個檔案。"), g->name, when, loc);
		goto ack;
	}
	if (recent_same) {
		j->level = BK_LV_WARN;
		snprintf(j->title, sizeof j->title, "%s", _("備份和原始資料在同一顆硬碟上，不是真正的備份"));
		snprintf(j->detail, sizeof j->detail, _("%s 最後一次是 %s，但放在同一顆硬碟上（%s）。硬碟壞掉時，資料和備份會一起不見。"), recent_same->name, when, recent_same->where);
		snprintf(j->advice, sizeof j->advice, "%s\n%s", why, _("建議做法：把備份改存到外接硬碟、另一台電腦或網路位置。"));
		goto ack;
	}
	if (best) {
		long days = (long)((now - best->last) / 86400);
		j->level = BK_LV_WARN;
		if (best->ok == 0) snprintf(j->title, sizeof j->title, _("最近一次備份失敗了（%s）"), ago);
		else snprintf(j->title, sizeof j->title, _("已經 %ld 天沒有備份了"), days);
		snprintf(j->detail, sizeof j->detail, _("最後一次成功的備份是 %s（%s，%s）。"), when, best->name, best->kind == BK_DET_POMELO && best->note[0] ? best->note : best->where);
		snprintf(j->advice, sizeof j->advice, "%s\n%s", why, sfx);
		goto ack;
	}
	if (unknown) {
		j->level = BK_LV_UNKNOWN;
		snprintf(j->title, sizeof j->title, _("偵測到 %s，但無法判斷最近一次備份是什麼時候"), unknown->name);
		snprintf(j->detail, sizeof j->detail, "%s　%s", unknown->where, unknown->note);
		snprintf(j->advice, sizeof j->advice, "%s\n%s", _("請打開那個備份工具確認最近一次備份的時間；確定有在備份的話，可以按「標為正常」。"), sfx);
		goto ack;
	}
	j->level = BK_LV_BAD;
	snprintf(j->title, sizeof j->title, "%s", _("沒有偵測到任何備份"));
	if (nsync && !ncount) snprintf(j->detail, sizeof j->detail, "%s", _("只找到雲端同步工具。同步不是備份：在一邊刪掉檔案、或被勒索軟體加密，另一邊也會跟著變。"));
	else snprintf(j->detail, sizeof j->detail, "%s", _("沒有找到備份工具、備份排程、快照或外接硬碟上的備份。"));
	snprintf(j->advice, sizeof j->advice, "%s\n%s", why, sfx);
ack:
	if (ack_until > now && j->level != BK_LV_OK) {
		char dt[64]; bk_fmt_date(ack_until, dt, sizeof dt);
		j->level = BK_LV_OK;
		snprintf(j->title, sizeof j->title, _("已標為正常（我用其他方式備份），%s 前不再提醒"), dt);
		j->detail[0] = 0;
	}
}
