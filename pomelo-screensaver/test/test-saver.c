/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test-saver.c — 螢幕保護程式的單元測試（不需要顯示器）：
 *  設定驗證、閒置時間表與衝突提示、隨機挑選、時鐘漂移（防燒屏）、幻燈片排程與洗牌、
 *  資料夾掃描、圖片載入的錯誤處理（含壞檔、截斷、巨大尺寸、亂改位元組的模糊測試）、電池偵測
 * 用法：test-saver 夾具資料夾（test/fixtures，由 gen-fixtures.py 產生） */
#define _GNU_SOURCE
#include "../saver.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("  失敗 %s:%d：%s\n", __FILE__, __LINE__, #c); } } while (0)

/* conf.c 需要的種類清單（測試不連 libpomelo 的繪圖，只要名字） */
#define KK(n) { .id = n }
static const SvKind K[] = { KK("clock"), KK("photos"), KK("pet"), KK("flow"), KK("stars"), KK("bubbles"), KK("text"), KK("black") };
const SvKind *const sv_kinds[] = { &K[0], &K[1], &K[2], &K[3], &K[4], &K[5], &K[6], &K[7], NULL };
const SvKind *sv_kind_find(const char *id) { for (int i = 0; sv_kinds[i]; i++) if (!strcmp(sv_kinds[i]->id, id)) return sv_kinds[i]; return NULL; }

/* 假的設定檔 */
static const char *kv[64][2];
static int nkv;
static void setkv(const char *k, const char *v) { for (int i = 0; i < nkv; i++) if (!strcmp(kv[i][0], k)) { kv[i][1] = v; return; } kv[nkv][0] = k; kv[nkv][1] = v; nkv++; }
static const char *get(const char *k, const char *def) { for (int i = 0; i < nkv; i++) if (!strcmp(kv[i][0], k)) return kv[i][1]; return def; }

static void test_conf(void)
{
	puts("設定驗證");
	SvConf c;
	nkv = 0;
	sv_conf_load(&c, get);
	CHECK(c.enable == 1 && c.after == 5 && !strcmp(c.kind, "clock") && c.require_pw == SV_PW_FOLLOW);
	CHECK(c.battery == SV_BAT_BLACK && c.skip_playing == 1 && c.jitter == 12 && c.photos_interval == 10 && !strcmp(c.text, "Pomelo"));
	CHECK(c.lock_after == 10 && c.off_after == 15 && c.susp_ac == 0 && c.susp_bat == 30);
	CHECK(sv_conf_valid(&c));
	/* 亂七八糟的值 */
	setkv("saver.after", "7"); setkv("saver.kind", "nonexistent"); setkv("saver.require_password", "9"); setkv("saver.skip_on_battery", "-3");
	setkv("saver.jitter", "100000"); setkv("saver.photos.interval", "17"); setkv("saver.text", ""); setkv("saver.clock.color", "99");
	sv_conf_load(&c, get);
	CHECK(c.after == 5);                      /* 7 不在選項裡 → 預設 */
	CHECK(!strcmp(c.kind, "clock"));          /* 不存在的種類 → 時鐘 */
	CHECK(c.require_pw == SV_PW_FOLLOW && c.battery == SV_BAT_NORMAL);   /* 夾在範圍內（9 → 2＝依鎖定時間，-3 → 0） */
	CHECK(c.jitter == 200 && c.photos_interval == 10 && !strcmp(c.text, "Pomelo") && c.clock_color == sv_clock_ncolors() - 1);
	CHECK(sv_conf_valid(&c));
	setkv("saver.kind", "random"); setkv("saver.after", "0"); setkv("saver.enable", "0");
	sv_conf_load(&c, get);
	CHECK(!strcmp(c.kind, "random") && c.after == 0 && c.enable == 0);
	SvConf bad = c; bad.after = 3; CHECK(!sv_conf_valid(&bad));
	bad = c; strcpy(bad.kind, "zzz"); CHECK(!sv_conf_valid(&bad));
	for (int i = 0; i < 7; i++) { static const int ok[] = { 0, 1, 2, 5, 10, 15, 30 }; CHECK(sv_after_valid(ok[i])); }
	CHECK(!sv_after_valid(3) && !sv_after_valid(-1) && !sv_after_valid(60));
}

static void test_idle(void)
{
	puts("閒置時間表與衝突提示");
	SvIdle t = { 1, 5, 10, 15, 0 };
	CHECK(sv_idle_saver_runs(&t) && sv_idle_warn(&t) == 0);
	t = (SvIdle){ 1, 5, 5, 15, 0 };   /* 鎖定與保護程式同時 */
	CHECK(!sv_idle_saver_runs(&t) && sv_idle_warn(&t) == SVW_LOCK_FIRST);
	t = (SvIdle){ 1, 10, 5, 15, 0 };
	CHECK(sv_idle_warn(&t) == SVW_LOCK_FIRST);
	t = (SvIdle){ 1, 10, 0, 5, 0 };   /* 關螢幕比較早 */
	CHECK(sv_idle_warn(&t) == SVW_OFF_FIRST && !sv_idle_saver_runs(&t));
	t = (SvIdle){ 1, 10, 30, 30, 5 };
	CHECK(sv_idle_warn(&t) == SVW_SUSP_FIRST);
	t = (SvIdle){ 1, 10, 5, 5, 5 };
	CHECK(sv_idle_warn(&t) == (SVW_LOCK_FIRST | SVW_OFF_FIRST | SVW_SUSP_FIRST));
	t = (SvIdle){ 0, 10, 5, 5, 5 };     /* 沒啟用：沒有矛盾，也不會出現 */
	CHECK(sv_idle_warn(&t) == 0 && !sv_idle_saver_runs(&t));
	t = (SvIdle){ 1, 0, 5, 5, 5 };      /* 從不 */
	CHECK(sv_idle_warn(&t) == 0 && !sv_idle_saver_runs(&t));
	t = (SvIdle){ 1, 5, 0, 0, 0 };      /* 鎖定、關螢幕、睡眠都從不：保護程式照常 */
	CHECK(sv_idle_saver_runs(&t) && sv_idle_warn(&t) == 0);
	char s[300];
	t = (SvIdle){ 1, 5, 10, 15, 30 };
	sv_idle_sentence(&t, s, sizeof s, "S%d", "L%d", "O%d", "Z%d", "none", ">", ".");
	CHECK(!strcmp(s, "S5>L10>O15>Z30."));
	t = (SvIdle){ 1, 10, 5, 15, 0 };    /* 鎖定先：保護程式不會出現，句子裡不列 */
	sv_idle_sentence(&t, s, sizeof s, "S%d", "L%d", "O%d", "Z%d", "none", ">", ".");
	CHECK(!strcmp(s, "L5>O15."));
	t = (SvIdle){ 0, 0, 0, 0, 0 };
	sv_idle_sentence(&t, s, sizeof s, "S%d", "L%d", "O%d", "Z%d", "none", ">", ".");
	CHECK(!strcmp(s, "none"));
	sv_idle_sentence(&t, s, 4, "S%d", "L%d", "O%d", "Z%d", "none", ">", ".");   /* 緩衝區很小也不能破 */
	t = (SvIdle){ 1, 5, 10, 15, 30 };
	sv_idle_sentence(&t, s, 6, "S%d", "L%d", "O%d", "Z%d", "none", ">", ".");
	CHECK(strlen(s) < 6);
	/* 從設定檔算 */
	SvConf c; nkv = 0; setkv("power.lock_after", "3"); setkv("saver.after", "5");
	sv_conf_load(&c, get);
	SvIdle u; sv_conf_idle(&c, 0, &u);
	CHECK(u.saver_min == 5 && u.lock_min == 3 && u.off_min == 15 && u.susp_min == 0);
	sv_conf_idle(&c, 1, &u);
	CHECK(u.susp_min == 30);   /* 用電池 → 電池的休眠時間 */
}

static void test_random(void)
{
	puts("隨機挑選");
	int seen[8] = { 0 };
	for (unsigned r = 0; r < 2000; r++) {
		const char *k = sv_pick_random("clock,stars,black,nonexistent", r * 977);
		CHECK(k && (!strcmp(k, "clock") || !strcmp(k, "stars")));   /* 不挑 black、不挑不存在的 */
		if (!strcmp(k, "clock")) seen[0]++; else seen[1]++;
	}
	CHECK(seen[0] > 600 && seen[1] > 600);
	for (unsigned r = 0; r < 200; r++) { const char *k = sv_pick_random("", r); CHECK(k && strcmp(k, "black")); }
	for (unsigned r = 0; r < 200; r++) { const char *k = sv_pick_random("garbage,,x", r); CHECK(k && strcmp(k, "black")); }
	CHECK(!strcmp(sv_pick_random("text", 12345), "text"));
	CHECK(sv_pick_random(NULL, 3) != NULL);
}

static void test_drift(void)
{
	puts("時鐘漂移（防燒屏）");
	int w = 1920, h = 1080, bw = 700, bh = 300;
	unsigned cover[24 * 14] = { 0 };
	double lx = -1, ly = -1, maxstep = 0;
	int inb = 1;
	for (int s = 0; s <= 7200; s++) {   /* 兩小時，每秒一格 */
		double x, y;
		sv_drift(s, w, h, bw, bh, 12345, &x, &y);
		if (x < -0.001 || y < -0.001 || x + bw > w + 0.001 || y + bh > h + 0.001) inb = 0;
		if (lx >= 0) { double d = hypot(x - lx, y - ly); if (d > maxstep) maxstep = d; }
		lx = x; ly = y;
		if (s <= 3600) cover[(int)(y / (h - bh + 1) * 14) * 24 + (int)(x / (w - bw + 1) * 24)]++;
	}
	CHECK(inb);
	CHECK(maxstep < 6);           /* 每秒最多移動幾個像素：看起來是慢慢飄 */
	int hit = 0;
	for (unsigned i = 0; i < sizeof cover / sizeof *cover; i++) if (cover[i]) hit++;
	printf("  一小時掃過 %d / %d 格，最大每秒位移 %.2f 像素\n", hit, (int)(sizeof cover / sizeof *cover), maxstep);
	CHECK(hit > (int)(sizeof cover / sizeof *cover) * 0.30);   /* 兩條不相干的週期，一小時內至少掃過三成格子 */
	/* 每個像素最久連續不動：位置必須一直變 */
	double x1, y1, x2, y2;
	sv_drift(100, w, h, bw, bh, 1, &x1, &y1);
	sv_drift(160, w, h, bw, bh, 1, &x2, &y2);
	CHECK(hypot(x2 - x1, y2 - y1) > 20);   /* 一分鐘至少移動 20 像素以上（週期最慢的相位附近除外，這裡取中段） */
	/* 不同 seed 起點不同；相同 seed 可重現 */
	sv_drift(0, w, h, bw, bh, 1, &x1, &y1); sv_drift(0, w, h, bw, bh, 2, &x2, &y2);
	CHECK(fabs(x1 - x2) + fabs(y1 - y2) > 1);
	sv_drift(50, w, h, bw, bh, 7, &x1, &y1); sv_drift(50, w, h, bw, bh, 7, &x2, &y2);
	CHECK(x1 == x2 && y1 == y2);
	/* 方塊比螢幕還大：不能出現負數或 NaN */
	sv_drift(10, 100, 100, 500, 500, 3, &x1, &y1);
	CHECK(x1 == 0 && y1 == 0);
	sv_drift(1e9, w, h, bw, bh, 3, &x1, &y1);
	CHECK(x1 >= 0 && x1 <= w - bw && y1 >= 0 && y1 <= h - bh);
}

static void test_slides(void)
{
	puts("幻燈片排程");
	int slot; double a, p;
	sv_slide_phase(0, 10, 1.6, &slot, &a, &p);
	CHECK(slot == 0 && a == 0 && p == 0);
	sv_slide_phase(0.8, 10, 1.6, &slot, &a, &p);
	CHECK(slot == 0 && fabs(a - 0.5) < 1e-9);
	sv_slide_phase(5, 10, 1.6, &slot, &a, &p);
	CHECK(slot == 0 && a == 1 && fabs(p - 0.5) < 1e-9);
	sv_slide_phase(10.0, 10, 1.6, &slot, &a, &p);
	CHECK(slot == 1 && a == 0);
	sv_slide_phase(10.8, 10, 1.6, &slot, &a, &p);
	CHECK(slot == 1 && fabs(a - 0.5) < 1e-9);
	sv_slide_phase(3600, 5, 1.6, &slot, &a, &p);
	CHECK(slot == 720);
	sv_slide_phase(-5, 10, 1.6, &slot, &a, &p);   /* 時間倒退（時鐘被調整）不能壞 */
	CHECK(slot == 0 && a >= 0 && a <= 1);
	sv_slide_phase(7, 2, 5, &slot, &a, &p);        /* 淡入時間比間隔還長：被限制成間隔的一半 */
	CHECK(slot == 3 && a == 1);
	double prev = -1;
	for (double t = 0; t < 30; t += 0.05) { sv_slide_phase(t, 10, 1.6, &slot, &a, &p); CHECK(p >= 0 && p < 1 && a >= 0 && a <= 1); (void)prev; }
	puts("幻燈片順序與洗牌");
	int idx;
	for (int s = 0; s < 25; s++) { sv_slide_order(5, s, 0, 1, &idx); CHECK(idx == s % 5); }
	sv_slide_order(0, 0, 1, 1, &idx); CHECK(idx == -1);
	for (int s = 0; s < 9; s++) { sv_slide_order(1, s, 1, 1, &idx); CHECK(idx == 0); }
	for (unsigned seed = 1; seed < 40; seed++) {
		for (int n = 2; n <= 9; n++) {
			int last = -1;
			for (int round = 0; round < 6; round++) {
				int seen[16] = { 0 };
				for (int k = 0; k < n; k++) {
					sv_slide_order(n, round * n + k, 1, seed, &idx);
					CHECK(idx >= 0 && idx < n && !seen[idx]);   /* 每一輪每張恰好一次 */
					seen[idx]++;
					CHECK(idx != last);                         /* 任何時候都不會連續兩張一樣（含輪與輪之間） */
					last = idx;
				}
			}
		}
	}
	/* 隨機真的有變化 */
	int diff = 0;
	for (int s = 0; s < 8; s++) { int i1, i2; sv_slide_order(8, s, 1, 1, &i1); sv_slide_order(8, s, 1, 2, &i2); if (i1 != i2) diff++; }
	CHECK(diff >= 3);
}

static char fx[512];
static const char *path(const char *n) { snprintf(fx, sizeof fx, "%s/%s", getenv("FIXTURES"), n); return fx; }

static void test_scan(void)
{
	puts("資料夾掃描");
	SvPhotoList l; int fb = -1;
	sv_photos_scan(&l, getenv("FIXTURES"), &fb);
	CHECK(fb == 0 && l.n >= 8);   /* jpg png gif webp 都算，壞檔也先列進去（載入時才丟掉） */
	int has_webp = 0, has_gif = 0, has_txt = 0;
	for (int i = 0; i < l.n; i++) { if (strstr(l.path[i], ".webp")) has_webp = 1; if (strstr(l.path[i], ".gif")) has_gif = 1; if (strstr(l.path[i], "not-an")) has_txt = 1; }
	CHECK(has_webp && has_gif && has_txt);
	for (int i = 0; i + 1 < l.n; i++) CHECK(strcmp(l.path[i], l.path[i + 1]) < 0);   /* 依名稱排序（依序播放時順序固定） */
	sv_photos_free(&l);
	CHECK(l.n == 0 && l.path == NULL);
	/* 不存在、空資料夾 → 改用內建桌布 */
	sv_photos_scan(&l, "/nonexistent/dir/zzz", &fb);
	CHECK(fb == 1);
	sv_photos_free(&l);
	char tmp[256];
	snprintf(tmp, sizeof tmp, "%s/empty-dir", getenv("TESTTMP"));
	mkdir(tmp, 0700);
	sv_photos_scan(&l, tmp, &fb);
	CHECK(fb == 1);
	sv_photos_free(&l);
	/* 多個資料夾（冒號分隔）＋隱藏檔與子資料夾 */
	char sub[300], d2[300], multi[700];
	snprintf(d2, sizeof d2, "%s/dir2", getenv("TESTTMP"));
	mkdir(d2, 0700);
	snprintf(sub, sizeof sub, "%s/sub", d2);
	mkdir(sub, 0700);
	char f1[400], f2[400], f3[400];
	snprintf(f1, sizeof f1, "%s/a.jpg", d2); snprintf(f2, sizeof f2, "%s/.hidden.jpg", d2); snprintf(f3, sizeof f3, "%s/deep.png", sub);
	FILE *f = fopen(f1, "w"); if (f) { fputs("x", f); fclose(f); }
	f = fopen(f2, "w"); if (f) { fputs("x", f); fclose(f); }
	f = fopen(f3, "w"); if (f) { fputs("x", f); fclose(f); }
	snprintf(multi, sizeof multi, "%s:%s", tmp, d2);
	sv_photos_scan(&l, multi, &fb);
	CHECK(fb == 0 && l.n == 2);   /* a.jpg、sub/deep.png；隱藏檔不算 */
	sv_photos_free(&l);
}

static int pixel_nonblack(cairo_surface_t *s)
{
	cairo_surface_flush(s);
	unsigned char *d = cairo_image_surface_get_data(s);
	int w = cairo_image_surface_get_width(s), h = cairo_image_surface_get_height(s), st = cairo_image_surface_get_stride(s), n = 0;
	for (int y = 0; y < h; y += 7) for (int x = 0; x < w; x += 7) { unsigned v = ((uint32_t *)(d + (size_t)y * st))[x] & 0xffffff; if (v) n++; }
	return n;
}

static void test_images(void)
{
	puts("圖片載入與錯誤處理");
	static const char *good[] = { "dawn.jpg", "day.png", "dusk-portrait.jpg", "night-wide.jpg", "small.gif", "interlaced.gif" };
	for (unsigned i = 0; i < sizeof good / sizeof *good; i++) {
		cairo_surface_t *s = sv_image_load(path(good[i]), 800, 600);
		CHECK(s != NULL);
		if (!s) continue;
		int w = cairo_image_surface_get_width(s), h = cairo_image_surface_get_height(s);
		CHECK(w <= 800 && h <= 600 && (w == 800 || h == 600));   /* 等比例、長邊貼齊 */
		CHECK(pixel_nonblack(s) > 50);
		cairo_surface_destroy(s);
	}
	/* 大圖縮小載入：記憶體只看輸出大小 */
	cairo_surface_t *s = sv_image_load(path("night-wide.jpg"), 300, 300);
	CHECK(s && cairo_image_surface_get_width(s) == 300 && cairo_image_surface_get_height(s) == 100);
	if (s) cairo_surface_destroy(s);
	/* 交錯 GIF 與一般 GIF 解出來的畫面要跟 PIL 存的一樣大 */
	s = sv_image_load(path("small.gif"), 640, 400);
	CHECK(s && cairo_image_surface_get_width(s) == 640 && cairo_image_surface_get_height(s) == 400);
	if (s) cairo_surface_destroy(s);
	/* WebP：有 libwebp 才載得到，沒有就是 NULL（不能當掉） */
	s = sv_image_load(path("dusk.webp"), 800, 600);
	printf("  WebP：%s\n", s ? "載入成功（有 libwebp）" : "沒有 libwebp，跳過這張（預期行為）");
	if (s) { CHECK(pixel_nonblack(s) > 50); cairo_surface_destroy(s); }
	/* 壞檔 */
	static const char *bad[] = { "broken.jpg", "truncated.png", "empty.png", "not-an-image.jpg", "huge.png", "nonexistent.png" };
	for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
		s = sv_image_load(path(bad[i]), 800, 600);
		if (s) { printf("  警告：%s 竟然載入了（%dx%d）\n", bad[i], cairo_image_surface_get_width(s), cairo_image_surface_get_height(s)); cairo_surface_destroy(s); }
		else printf("  %s → NULL（預期）\n", bad[i]);
		if (strcmp(bad[i], "truncated.png")) CHECK(s == NULL);   /* 截斷的 PNG 若 cairo 讀得出半張也算沒壞，只要不當掉 */
	}
	/* 模糊測試：每種格式亂改 / 截斷幾百次，只要求不當掉、不洩漏、不超出邊界（用 ASAN 另跑一次更確實） */
	static const char *fz[] = { "small.gif", "interlaced.gif", "dawn.jpg", "dusk.webp", "day.png" };
	char mut[600];
	snprintf(mut, sizeof mut, "%s/fuzz.bin", getenv("TESTTMP"));
	int ok = 0, nul = 0;
	srand(7);
	for (unsigned i = 0; i < sizeof fz / sizeof *fz; i++) {
		FILE *f = fopen(path(fz[i]), "rb");
		fseek(f, 0, SEEK_END);
		long n = ftell(f);
		rewind(f);
		unsigned char *buf = malloc((size_t)n);
		if (fread(buf, 1, (size_t)n, f) != (size_t)n) n = 0;
		fclose(f);
		const char *ext = strrchr(fz[i], '.');
		char mp[700];
		snprintf(mp, sizeof mp, "%s%s", mut, ext);
		for (int k = 0; k < 160 && n > 0; k++) {
			unsigned char *m = malloc((size_t)n);
			memcpy(m, buf, (size_t)n);
			long len = n;
			switch (k % 3) {
			case 0: for (int j = 0; j < 1 + k % 12; j++) m[(size_t)rand() % (size_t)(k % 4 == 0 ? (n < 64 ? n : 64) : n)] = (unsigned char)rand(); break;   /* 改位元組（一半針對檔頭） */
			case 1: len = (long)((size_t)rand() % (size_t)n); break;                                             /* 截斷 */
			case 2: for (int j = 0; j < 40; j++) m[(size_t)rand() % (size_t)n] ^= (unsigned char)(1 << (rand() % 8)); break;   /* 翻位元 */
			}
			f = fopen(mp, "wb");
			fwrite(m, 1, (size_t)len, f);
			fclose(f);
			free(m);
			cairo_surface_t *r = sv_image_load(mp, 400, 300);
			if (r) { ok++; cairo_surface_destroy(r); } else nul++;
		}
		free(buf);
	}
	printf("  模糊測試 800 次：成功 %d、拒絕 %d、沒有當掉\n", ok, nul);
	CHECK(ok + nul == 800);
}

static void test_battery(void)
{
	puts("電池偵測");
	char d[300], p[400];
	snprintf(d, sizeof d, "%s/ps", getenv("TESTTMP"));
	mkdir(d, 0700);
	setenv("SV_POWER_SUPPLY_DIR", d, 1);
	CHECK(sv_on_battery() == 0);   /* 沒有任何電源裝置（桌機） */
	snprintf(p, sizeof p, "%s/AC", d); mkdir(p, 0700);
	snprintf(p, sizeof p, "%s/AC/type", d); FILE *f = fopen(p, "w"); fputs("Mains\n", f); fclose(f);
	CHECK(sv_on_battery() == 0);
	snprintf(p, sizeof p, "%s/BAT0", d); mkdir(p, 0700);
	snprintf(p, sizeof p, "%s/BAT0/type", d); f = fopen(p, "w"); fputs("Battery\n", f); fclose(f);
	snprintf(p, sizeof p, "%s/BAT0/status", d);
	f = fopen(p, "w"); fputs("Discharging\n", f); fclose(f); CHECK(sv_on_battery() == 1);
	f = fopen(p, "w"); fputs("Charging\n", f); fclose(f); CHECK(sv_on_battery() == 0);
	f = fopen(p, "w"); fputs("Full\n", f); fclose(f); CHECK(sv_on_battery() == 0);
	f = fopen(p, "w"); fputs("Not charging\n", f); fclose(f); CHECK(sv_on_battery() == 0);
	unsetenv("SV_POWER_SUPPLY_DIR");
}

int main(int argc, char **argv)
{
	if (argc < 2) { fprintf(stderr, "用法：test-saver 夾具資料夾\n"); return 2; }
	setenv("FIXTURES", argv[1], 1);
	const char *tt = getenv("TESTTMP");
	char tmp[256];
	if (!tt) { snprintf(tmp, sizeof tmp, "%s/.test-tmp", argv[1]); mkdir(tmp, 0700); setenv("TESTTMP", tmp, 1); }
	test_conf(); test_idle(); test_random(); test_drift(); test_slides(); test_scan(); test_images(); test_battery();
	printf("\n%d 項檢查，%d 項失敗\n", checks, fails);
	return fails ? 1 : 0;
}
