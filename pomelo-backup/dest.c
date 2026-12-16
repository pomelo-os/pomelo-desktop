/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dest.c — 備份位置：掛載資訊、可寫入與硬連結測試、剩餘空間、是否與來源同一顆硬碟、可否移除、重疊檢查、電源、大小估計、鎖 */
#include "bk.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

static void unesc(char *s)   /* mountinfo 的 \040 */
{
	char *o = s;
	for (; *s; s++) {
		if (s[0] == '\\' && s[1] >= '0' && s[1] <= '7' && s[2] >= '0' && s[2] <= '7' && s[3] >= '0' && s[3] <= '7') { *o++ = (char)((s[1] - '0') * 64 + (s[2] - '0') * 8 + (s[3] - '0')); s += 3; }
		else *o++ = *s;
	}
	*o = 0;
}
typedef struct { char mnt[BK_PATH], fstype[32], src[128], majmin[24]; } MI;
/* 找出路徑所在的掛載（最長的掛載點前綴） */
static int mount_of(const char *path, MI *out, int exact)
{
	char f[BK_PATH], real[PATH_MAX];
	bk_path(f, sizeof f, "/proc/self/mountinfo");
	char *t = bk_read_file(f, 4 << 20, NULL);
	if (!t) return -1;
	bk_realpath_loose(path, real, sizeof real);
	size_t best = 0; int found = 0;
	char *sv = NULL;
	for (char *l = strtok_r(t, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
		char mm[24], root[BK_PATH], mnt[BK_PATH], opts[200], fs[32], src[128];
		int id, par, n = 0;
		if (sscanf(l, "%d %d %23s %1023s %1023s %199s %n", &id, &par, mm, root, mnt, opts, &n) < 6) continue;
		char *dash = strstr(l + n, "- ");
		if (!dash) continue;
		if (sscanf(dash + 2, "%31s %127s", fs, src) < 2) continue;
		unesc(mnt); unesc(src);
		size_t ml = strlen(mnt);
		if (exact) { if (strcmp(mnt, real)) continue; }
		else if (strcmp(mnt, "/") && !(!strncmp(real, mnt, ml) && (real[ml] == 0 || real[ml] == '/'))) continue;
		if (ml >= best) { best = ml; found = 1; bk_cpy(out->mnt, sizeof out->mnt, mnt); bk_cpy(out->fstype, sizeof out->fstype, fs); bk_cpy(out->src, sizeof out->src, src); bk_cpy(out->majmin, sizeof out->majmin, mm); }
	}
	free(t);
	return found ? 0 : -1;
}
static void dev_ids(const char *dev, char *label, size_t ln, char *uuid, size_t un)
{
	for (int k = 0; k < 2; k++) {
		char d[BK_PATH];
		bk_path(d, sizeof d, k ? "/dev/disk/by-label" : "/dev/disk/by-uuid");
		DIR *D = opendir(d);
		if (!D) continue;
		struct dirent *e;
		while ((e = readdir(D))) {
			if (e->d_name[0] == '.') continue;
			char l[BK_PATH + 300], tg[PATH_MAX], tg2[PATH_MAX];
			snprintf(l, sizeof l, "%s/%s", d, e->d_name);
			if (!realpath(l, tg)) continue;
			char dv[PATH_MAX]; bk_path(dv, sizeof dv, dev);
			if (!realpath(dv, tg2)) bk_cpy(tg2, sizeof tg2, dev);
			if (!strcmp(tg, tg2) || !strcmp(tg, dev)) {
				if (k) { char *o = e->d_name; size_t i = 0; char tmp[96]; while (*o && i < sizeof tmp - 1) { if (o[0] == '\\' && o[1] == 'x' && o[2] && o[3]) { char h[3] = { o[2], o[3], 0 }; tmp[i++] = (char)strtol(h, NULL, 16); o += 4; } else tmp[i++] = *o++; } tmp[i] = 0; bk_cpy(label, ln, tmp); }
				else bk_cpy(uuid, un, e->d_name);
			}
		}
		closedir(D);
	}
}
static int is_removable(const char *majmin)
{
	char p[BK_PATH], real[PATH_MAX];
	snprintf(p, sizeof p, "%s/sys/dev/block/%s", bk_root(), majmin);
	if (!realpath(p, real)) return 0;
	if (strstr(real, "/usb")) return 1;
	/* 分割區的上一層才是整顆磁碟，有 removable 檔 */
	char f[PATH_MAX + 32];
	snprintf(f, sizeof f, "%s/removable", real);
	char *t = bk_read_file(f, 16, NULL);
	if (!t) { char *sl = strrchr(real, '/'); if (sl) { *sl = 0; snprintf(f, sizeof f, "%s/removable", real); t = bk_read_file(f, 16, NULL); } }
	int r = t && t[0] == '1';
	free(t);
	return r;
}
static void nearest_existing(const char *path, char *out, size_t n)
{
	bk_cpy(out, n, path);
	struct stat st;
	while (stat(out, &st)) { char *sl = strrchr(out, '/'); if (!sl || sl == out) { bk_cpy(out, n, "/"); break; } *sl = 0; }
}
int bk_dest_probe(const char *path, const BkPlan *p, BkDest *d)
{
	memset(d, 0, sizeof *d);
	char ex[BK_PATH];
	nearest_existing(path, ex, sizeof ex);
	struct statvfs sv;
	if (statvfs(ex, &sv) == 0) { d->avail = (unsigned long long)sv.f_bavail * sv.f_frsize; d->total = (unsigned long long)sv.f_blocks * sv.f_frsize; }
	d->writable = access(ex, W_OK) == 0;
	MI mi;
	if (mount_of(ex, &mi, 0) == 0) {
		bk_cpy(d->fstype, sizeof d->fstype, mi.fstype); bk_cpy(d->dev, sizeof d->dev, mi.src); bk_cpy(d->mnt, sizeof d->mnt, mi.mnt);
		d->removable = is_removable(mi.majmin);
		if (!strncmp(mi.src, "/dev/", 5)) dev_ids(mi.src, d->label, sizeof d->label, d->uuid, sizeof d->uuid);
	}
	/* 硬連結與權限：實際試一次（檔案系統名稱不可靠，例如 fuseblk 可能是 ntfs 也可能是別的） */
	if (d->writable) {
		char a[BK_PATH + 64], b[BK_PATH + 64];
		snprintf(a, sizeof a, "%s/.pomelo-probe-%d-a", ex, (int)getpid());
		snprintf(b, sizeof b, "%s/.pomelo-probe-%d-b", ex, (int)getpid());
		int fd = open(a, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0640);
		if (fd >= 0) {
			close(fd);
			struct stat st;
			if (chmod(a, 0640) == 0 && stat(a, &st) == 0 && (st.st_mode & 0777) == 0640) d->perms = 1;
			if (link(a, b) == 0) { d->hardlink = 1; unlink(b); }
			unlink(a);
		}
	}
	/* 測試用：POMELO_BACKUP_TEST_NOLINK=1 假裝這個位置不支援硬連結與權限（沒有真的 FAT 檔案系統可用時，驗證「改用封存模式」的流程） */
	if (getenv("POMELO_BACKUP_TEST_NOLINK")) { d->hardlink = 0; d->perms = 0; }
	/* 測試用：POMELO_BACKUP_TEST_SEPARATE=路徑1:路徑2 底下的路徑當作「另一顆、可移除的硬碟」（開發機沒有真的外接碟可插） */
	const char *sep = getenv("POMELO_BACKUP_TEST_SEPARATE");
	int test_sep = 0;
	if (sep && *sep) {
		char *cp = strdup(sep), *sv = NULL;
		for (char *q = strtok_r(cp, ":", &sv); q; q = strtok_r(NULL, ":", &sv)) if (bk_path_within(path, q)) test_sep = 1;
		free(cp);
		if (test_sep) { d->removable = 1; if (!d->fstype[0]) bk_cpy(d->fstype, sizeof d->fstype, "ext4"); }
	}
	if (p && !test_sep) {
		struct stat sd;
		if (stat(ex, &sd) == 0)
			for (int i = 0; i < p->nsrc; i++) { struct stat ss; if (stat(p->src[i], &ss) == 0 && ss.st_dev == sd.st_dev) d->same_dev_as_src = 1; }
	}
	return 0;
}
int bk_dest_available(const BkPlan *p, char *why, size_t wn)
{
	if (p->kind == BK_KIND_SSH) { snprintf(why, wn, "%s", _("SSH 備份位置目前還不支援")); return 0; }
	if (p->kind == BK_KIND_USB || p->kind == BK_KIND_NET) {
		MI mi;
		if (mount_of(p->dest_mount, &mi, 1)) { snprintf(why, wn, p->kind == BK_KIND_USB ? _("備份用的外接硬碟（%s）沒有接上") : _("備份用的網路位置（%s）沒有連上"), p->dest_label[0] ? p->dest_label : p->dest_mount); return 0; }
		if (p->dest_uuid[0]) {
			char lb[96] = "", uu[64] = "";
			dev_ids(mi.src, lb, sizeof lb, uu, sizeof uu);
			if (uu[0] && strcmp(uu, p->dest_uuid)) { snprintf(why, wn, "%s", _("掛載點上接的不是原本設定的那顆硬碟")); return 0; }
		}
		return 1;
	}
	char parent[BK_PATH], *sl;
	bk_cpy(parent, sizeof parent, p->dest);
	if (bk_is_dir(parent)) return 1;
	sl = strrchr(parent, '/');
	if (sl && sl != parent) { *sl = 0; if (bk_is_dir(parent)) return 1; }
	snprintf(why, wn, _("備份資料夾不存在：%s"), p->dest);
	return 0;
}
int bk_check_overlap(const BkPlan *p, char *err, size_t en)
{
	if (p->kind == BK_KIND_SSH) return 0;
	for (int i = 0; i < p->nsrc; i++) {
		if (bk_path_within(p->dest, p->src[i])) { snprintf(err, en, _("備份位置（%s）在要備份的資料夾（%s）裡面，會一直備份自己；請換一個位置"), p->dest, p->src[i]); return -1; }
		if (bk_path_within(p->src[i], p->dest)) { snprintf(err, en, _("要備份的資料夾（%s）在備份位置裡面；請換一個位置"), p->src[i]); return -1; }
	}
	return 0;
}
int bk_on_ac(void)
{
	char d[BK_PATH];
	bk_path(d, sizeof d, "/sys/class/power_supply");
	DIR *D = opendir(d);
	if (!D) return 1;
	int bat = 0, ac = 0;
	struct dirent *e;
	while ((e = readdir(D))) {
		if (e->d_name[0] == '.') continue;
		char f[BK_PATH + 300];
		snprintf(f, sizeof f, "%s/%s/type", d, e->d_name);
		char *t = bk_read_file(f, 64, NULL);
		if (!t) continue;
		if (!strncmp(t, "Battery", 7)) bat = 1;
		else if (!strncmp(t, "Mains", 5) || !strncmp(t, "USB", 3)) {
			char g[BK_PATH + 300];
			snprintf(g, sizeof g, "%s/%s/online", d, e->d_name);
			char *o = bk_read_file(g, 16, NULL);
			if (o && o[0] == '1') ac = 1;
			free(o);
		}
		free(t);
	}
	closedir(D);
	return !bat || ac;
}

/* ---- 節制的大小估計：到時間就停，不卡畫面（呼叫端放在背景執行緒，可取消） ---- */
typedef struct { const BkPlan *p; volatile int *cancel; struct timespec t0; long limit_ms; unsigned long long bytes; int complete; long count; } Est;
static long ms_since(const struct timespec *t0) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (t.tv_sec - t0->tv_sec) * 1000 + (t.tv_nsec - t0->tv_nsec) / 1000000; }
static void est_walk(Est *e, int dfd, const char *rel, int depth)
{
	if (!e->complete || depth > 60) return;
	DIR *D = fdopendir(dfd);
	if (!D) { close(dfd); return; }
	struct dirent *de;
	while ((de = readdir(D))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		if ((++e->count & 255) == 0 && ((e->cancel && *e->cancel) || (e->limit_ms > 0 && ms_since(&e->t0) > e->limit_ms))) { e->complete = 0; break; }
		struct stat st;
		if (fstatat(dirfd(D), de->d_name, &st, AT_SYMLINK_NOFOLLOW)) continue;
		char r2[BK_PATH];
		snprintf(r2, sizeof r2, "%s%s%s", rel, rel[0] ? "/" : "", de->d_name);
		if (e->p && bk_excluded(e->p, r2, S_ISDIR(st.st_mode))) continue;
		if (S_ISDIR(st.st_mode)) {
			int nfd = openat(dirfd(D), de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
			if (nfd >= 0) est_walk(e, nfd, r2, depth + 1);
		} else if (S_ISREG(st.st_mode)) {
			if (e->p && e->p->maxsize_mb && st.st_size > e->p->maxsize_mb * 1048576L) continue;
			e->bytes += (unsigned long long)st.st_size;
		}
	}
	closedir(D);
}
unsigned long long bk_dir_estimate(const char *path, const BkPlan *p, volatile int *cancel, long limit_ms, int *complete)
{
	Est e = { p, cancel, {0, 0}, limit_ms, 0, 1, 0 };
	clock_gettime(CLOCK_MONOTONIC, &e.t0);
	int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd >= 0) est_walk(&e, fd, "", 0);
	if (complete) *complete = e.complete;
	return e.bytes;
}

/* ---- 同時只允許一個備份 ---- */
int bk_lock(const char *id)
{
	char d[BK_PATH], f[BK_PATH + 80];
	bk_cachedir(d, sizeof d);
	bk_mkdir_p(d, 0700);
	snprintf(f, sizeof f, "%s/lock-%s", d, id);
	int fd = open(f, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0) return -1;
	if (flock(fd, LOCK_EX | LOCK_NB)) { close(fd); return -1; }
	return fd;
}
void bk_unlock(int fd) { if (fd >= 0) { flock(fd, LOCK_UN); close(fd); } }
