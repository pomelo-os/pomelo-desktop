/* SPDX-License-Identifier: GPL-3.0-or-later */
/* retain.c — 保留策略（每小時／每日／每週／每月，GFS 式）與安全刪除
 *
 * 規則：每個「桶」（小時、曆日、ISO 週、月）只留最新的一份；最近 N 個桶有效。最新的一份永遠保留。
 * 日期用「本地曆日編號」計算（與時區、夏令時間無關的整數）。 */
#include "bk.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

/* Howard Hinnant 的 days_from_civil */
static long days_from_civil(long y, unsigned m, unsigned d)
{
	y -= m <= 2;
	long era = (y >= 0 ? y : y - 399) / 400;
	unsigned yoe = (unsigned)(y - era * 400);
	unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + (long)doe - 719468;
}
long bk_civil_day(time_t t)
{
	struct tm tm; localtime_r(&t, &tm);
	return days_from_civil(tm.tm_year + 1900, (unsigned)tm.tm_mon + 1, (unsigned)tm.tm_mday);
}
static long bucket(time_t t, int kind)
{
	struct tm tm; localtime_r(&t, &tm);
	long cd = days_from_civil(tm.tm_year + 1900, (unsigned)tm.tm_mon + 1, (unsigned)tm.tm_mday);
	switch (kind) {
	case 0: return cd * 24 + tm.tm_hour;
	case 1: return cd;
	case 2: return (cd + 3) / 7;                   /* 週一開始的週編號（1970-01-01 是週四） */
	default: return (tm.tm_year + 1900) * 12L + tm.tm_mon;
	}
}
void bk_retain(const time_t *ts, int n, time_t now, const BkKeep *k, int *keep)
{
	int *ord = malloc(sizeof(int) * (size_t)(n > 0 ? n : 1));
	for (int i = 0; i < n; i++) { ord[i] = i; keep[i] = 0; }
	for (int i = 1; i < n; i++) { int v = ord[i], j = i - 1; while (j >= 0 && ts[ord[j]] < ts[v]) { ord[j + 1] = ord[j]; j--; } ord[j + 1] = v; }   /* 新 → 舊 */
	if (n > 0) keep[ord[0]] = 1;
	const int lim[4] = { k->keep_h, k->keep_d, k->keep_w, k->keep_m };
	/* 桶用「有快照的」不同的小時／日／週／月計：最近 N 個有快照的桶各留最新一份。
	 * 備份暫停很久（例如外接硬碟一個月沒接）也不會因為時間過去就把舊的刪光——跟 restic 的 --keep-daily 同一個意思 */
	for (int kind = 0; kind < 4; kind++) {
		if (lim[kind] <= 0) continue;
		long last = LONG_MIN;
		int have = 0, nb = 0;
		for (int a = 0; a < n; a++) {
			int i = ord[a];
			long b = bucket(ts[i], kind);
			if (have && b == last) continue;            /* 同一個桶，已經留了較新的 */
			if (nb >= lim[kind]) break;
			keep[i] = 1; last = b; have = 1; nb++;
		}
	}
	free(ord);
}

int bk_snap_name_parse(const char *name, time_t *t)
{
	int y, mo, d, h, mi, s, n = 0;
	if (sscanf(name, "%4d-%2d-%2d_%2d%2d%2d%n", &y, &mo, &d, &h, &mi, &s, &n) != 6 || n != 17) return -1;
	if (name[4] != '-' || name[7] != '-' || name[10] != '_') return -1;
	for (int i = 0; i < 17; i++) if (i != 4 && i != 7 && i != 10 && (name[i] < '0' || name[i] > '9')) return -1;
	const char *suf = name + 17;
	if (*suf && strcmp(suf, ".partial") && strcmp(suf, ".deleting") && strcmp(suf, ".tar.zst") && strcmp(suf, ".tar.gz") && strcmp(suf, ".tar.zst.gpg") && strcmp(suf, ".tar.gz.gpg") && strcmp(suf, ".meta")) return -1;
	if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || s > 60 || y < 1970) return -1;
	struct tm tm = { .tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d, .tm_hour = h, .tm_min = mi, .tm_sec = s, .tm_isdst = -1 };
	if (t) *t = mktime(&tm);
	return 0;
}
void bk_snap_name(time_t t, char *out, size_t n)
{
	struct tm tm; localtime_r(&t, &tm);
	strftime(out, n, "%Y-%m-%d_%H%M%S", &tm);
}

/* ---- 刪除（不跟隨符號連結；不跨檔案系統） ---- */
static int rm_at(int pfd, const char *name, dev_t dev, int depth)
{
	struct stat st;
	if (fstatat(pfd, name, &st, AT_SYMLINK_NOFOLLOW)) return errno == ENOENT ? 0 : -1;
	if (!S_ISDIR(st.st_mode)) return unlinkat(pfd, name, 0) && errno != ENOENT ? -1 : 0;   /* 符號連結、檔案：只解除連結本身 */
	if (depth > 200 || st.st_dev != dev) return -1;
	int fd = openat(pfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) return -1;
	struct stat s2;
	if (fstat(fd, &s2) || s2.st_ino != st.st_ino || s2.st_dev != st.st_dev) { close(fd); return -1; }   /* 開啟的不是剛剛看到的（被換掉） */
	fchmod(fd, 0700);                                                                                    /* 快照裡的唯讀資料夾也要能清掉 */
	DIR *D = fdopendir(fd);
	if (!D) { close(fd); return -1; }
	int bad = 0;
	struct dirent *e;
	while ((e = readdir(D))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
		if (rm_at(dirfd(D), e->d_name, dev, depth + 1)) bad = 1;
	}
	closedir(D);
	if (unlinkat(pfd, name, AT_REMOVEDIR)) bad = 1;
	return bad ? -1 : 0;
}
int bk_rmtree_nofollow(const char *path, int depth)
{
	struct stat st;
	if (lstat(path, &st)) return errno == ENOENT ? 0 : -1;
	if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return unlink(path);
	char par[BK_PATH + 8], *sl;
	bk_cpy(par, sizeof par, path);
	sl = strrchr(par, '/');
	if (!sl || sl == par) return -1;
	*sl = 0;
	int pfd = open(par, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (pfd < 0) return -1;
	int r = rm_at(pfd, sl + 1, st.st_dev, depth);
	close(pfd);
	return r;
}

/* 只刪「本工具建立」的快照：計畫根目錄要有 .pomelo-plan、名稱要符合日期格式、完成的快照要有 .pomelo-backup；
 * 先改名成 .deleting 再刪（刪到一半被中斷，不會留下一份看起來完整的壞快照） */
int bk_rmtree_safe(const char *planroot, const char *name, char *err, size_t en)
{
	#define FAIL(m) do { if (err) snprintf(err, en, "%s", m); return -1; } while (0)
	char root[PATH_MAX], mk[BK_PATH + 64], tgt[BK_PATH + 80], real[PATH_MAX], par[PATH_MAX];
	struct stat st;
	time_t t;
	if (strchr(name, '/') || bk_snap_name_parse(name, &t)) FAIL(_("名稱不是備份快照"));
	const char *suf = name + 17;
	if (*suf && strcmp(suf, ".partial") && strcmp(suf, ".deleting")) FAIL(_("名稱不是備份快照"));
	if (!realpath(planroot, root)) FAIL(_("找不到備份資料夾"));
	snprintf(mk, sizeof mk, "%s/.pomelo-plan", root);
	if (lstat(mk, &st) || !S_ISREG(st.st_mode)) FAIL(_("這個資料夾不是 Pomelo 備份建立的（沒有標記檔），不會刪除"));
	snprintf(tgt, sizeof tgt, "%s/%s", root, name);
	if (lstat(tgt, &st)) FAIL(_("找不到這份快照"));
	if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) FAIL(_("快照不是資料夾（或是符號連結），不會刪除"));
	if (!realpath(tgt, real)) FAIL(_("找不到這份快照"));
	bk_cpy(par, sizeof par, real);
	char *sl = strrchr(par, '/');
	if (!sl) FAIL(_("路徑不合法"));
	*sl = 0;
	if (strcmp(par, root) || strcmp(sl + 1, name)) FAIL(_("快照路徑跑出備份資料夾之外，不會刪除"));
	if (!*suf) {
		char m2[BK_PATH + 96];
		snprintf(m2, sizeof m2, "%s/.pomelo-backup", tgt);
		if (lstat(m2, &st) || !S_ISREG(st.st_mode)) FAIL(_("這份快照沒有 Pomelo 備份的標記檔，不會刪除"));
		char dl[BK_PATH + 96];
		snprintf(dl, sizeof dl, "%s/%.17s.deleting", root, name);
		if (rename(tgt, dl)) FAIL(_("無法刪除這份快照"));
		bk_cpy(tgt, sizeof tgt, dl);
	}
	if (bk_rmtree_nofollow(tgt, 0)) FAIL(_("刪除快照時發生錯誤"));
	return 0;
	#undef FAIL
}
