/* SPDX-License-Identifier: GPL-3.0-or-later */
/* util.c — 不需要顯示器也不需要 libpomelo 的純計算：漂移、幻燈片排程、洗牌、調色盤、資料夾掃描 */
#include "saver.h"
#include <dirent.h>
#include <math.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static unsigned mix(unsigned x) { x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16; return x; }

void sv_drift(double t, int w, int h, int bw, int bh, unsigned seed, double *x, double *y)
{
	/* 兩個軸用不同的（質數）週期，軌跡不會重複，一小時內幾乎掃過整個螢幕；每秒只移動幾個像素 */
	double px = 907.0, py = 601.0;
	double ox = (mix(seed * 2654435761u + 1) % 100000) / 100000.0 * px, oy = (mix(seed + 0x9e3779b9u) % 100000) / 100000.0 * py;
	double fx = 0.5 - 0.5 * cos(2 * M_PI * (t + ox) / px), fy = 0.5 - 0.5 * cos(2 * M_PI * (t + oy) / py);
	*x = (w > bw ? w - bw : 0) * fx;
	*y = (h > bh ? h - bh : 0) * fy;
}

void sv_slide_phase(double t, double interval, double fade, int *slot, double *alpha, double *prog)
{
	if (interval < 1) interval = 1;
	if (fade > interval / 2) fade = interval / 2;
	if (t < 0) t = 0;
	int s = (int)(t / interval);
	double in = t - s * interval;
	*slot = s;
	*prog = in / interval;
	/* 第一張從黑色淡入，之後與上一張交叉淡入 */
	*alpha = fade > 0 && in < fade ? in / fade : 1;
}

static void perm(int *p, int n, int round, unsigned seed, int avoid_first)
{
	for (int i = 0; i < n; i++) p[i] = i;
	SvRng r = { mix(seed * 2654435761u + (unsigned)round * 40503u + 1) };
	for (int i = n - 1; i > 0; i--) { int j = (int)(sv_rand(&r) % (unsigned)(i + 1)); int x = p[i]; p[i] = p[j]; p[j] = x; }
	if (n > 1 && avoid_first >= 0 && p[0] == avoid_first) { int x = p[0]; p[0] = p[1]; p[1] = x; }
}

void sv_slide_order(int n, int slot, int random, unsigned seed, int *index)
{
	if (n <= 0) { *index = -1; return; }
	if (!random || n == 1) { *index = slot % n; return; }
	int *p = malloc(sizeof(int) * (size_t)n);
	if (!p) { *index = slot % n; return; }
	int round = slot / n, last = -1;
	for (int r = 0; r <= round; r++) {
		perm(p, n, r, seed, last);
		last = p[n - 1];
	}
	*index = p[slot % n];
	free(p);
}

static const unsigned palette[] = { 0xf2f2f7, 0xffb340, 0x63e6be, 0x64b5ff, 0xff9ec7, 0xb79cff };
unsigned sv_clock_rgb(int i) { return palette[i < 0 || i >= (int)(sizeof palette / sizeof *palette) ? 0 : i]; }
int sv_clock_ncolors(void) { return (int)(sizeof palette / sizeof *palette); }

/* ---- 資料夾掃描 ---- */
static int is_image_name(const char *n)
{
	const char *d = strrchr(n, '.');
	if (!d || n[0] == '.') return 0;
	return !strcasecmp(d, ".jpg") || !strcasecmp(d, ".jpeg") || !strcasecmp(d, ".png") || !strcasecmp(d, ".webp") || !strcasecmp(d, ".gif");
}

static void add(SvPhotoList *l, const char *p)
{
	if (l->n >= 4000) return;
	char **np = realloc(l->path, sizeof(char *) * (size_t)(l->n + 1));
	if (!np) return;
	l->path = np;
	l->path[l->n++] = strdup(p);
}

static void scan_dir(SvPhotoList *l, const char *dir, int depth)
{
	DIR *d = opendir(dir);
	struct dirent *e;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char p[4096];
		snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
		struct stat st;
		if (stat(p, &st)) continue;
		if (S_ISDIR(st.st_mode)) { if (depth < 2) scan_dir(l, p, depth + 1); }
		else if (S_ISREG(st.st_mode) && st.st_size > 0 && is_image_name(e->d_name)) add(l, p);
	}
	if (d) closedir(d);
}

static int cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

void sv_photos_scan(SvPhotoList *l, const char *dirs, int *fallback)
{
	memset(l, 0, sizeof *l);
	char buf[1100], *save = NULL;
	snprintf(buf, sizeof buf, "%s", dirs ? dirs : "");
	if (!buf[0]) {
		/* 預設「圖片」資料夾：xdg 的 user-dirs，找不到就試 ~/Pictures、~/圖片 */
		const char *home = getenv("HOME");
		if (home) {
			char p[600];
			snprintf(p, sizeof p, "%s/Pictures:%s/圖片", home, home);
			snprintf(buf, sizeof buf, "%s", p);
		}
	}
	for (char *t = strtok_r(buf, ":", &save); t; t = strtok_r(NULL, ":", &save)) scan_dir(l, t, 0);
	if (fallback) *fallback = 0;
	if (!l->n) {
		if (fallback) *fallback = 1;
		scan_dir(l, "/usr/share/backgrounds", 1);
	}
	if (l->n > 1) qsort(l->path, (size_t)l->n, sizeof(char *), cmp);
}

void sv_photos_free(SvPhotoList *l)
{
	for (int i = 0; i < l->n; i++) free(l->path[i]);
	free(l->path);
	memset(l, 0, sizeof *l);
}

unsigned sv_hash(const char *s) { unsigned h = 2166136261u; while (*s) h = (h ^ (unsigned char)*s++) * 16777619u; return h; }

/* ---- 電池 ---- */
int sv_on_battery(void)
{
	const char *base = getenv("SV_POWER_SUPPLY_DIR");
	if (!base) base = "/sys/class/power_supply";
	DIR *d = opendir(base);
	struct dirent *e;
	int dis = 0;
	while (d && (e = readdir(d))) {
		char p[512], buf[64] = "";
		snprintf(p, sizeof p, "%s/%s/type", base, e->d_name);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		if (!fgets(buf, sizeof buf, f)) buf[0] = 0;
		fclose(f);
		if (strncmp(buf, "Battery", 7)) continue;
		snprintf(p, sizeof p, "%s/%s/status", base, e->d_name);
		buf[0] = 0;
		if ((f = fopen(p, "r"))) { if (!fgets(buf, sizeof buf, f)) buf[0] = 0; fclose(f); }
		if (!strncmp(buf, "Discharging", 11)) dis = 1;
	}
	if (d) closedir(d);
	return dis;
}
