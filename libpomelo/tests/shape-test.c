/* SPDX-License-Identifier: GPL-3.0-or-later */
/* shape.c 的單元測試：快速路徑不變、連寫字形、BiDi 視覺順序、索引 API 來回一致、無字型不當機、效能量測。
 * 用法：shape-test [perf]；內部用 "nofont" 參數重新執行自己，測試完全沒有字型時的行為。 */
#define POMELO_NO_TEXT_FALLBACK
#include <pomelo.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <stdlib.h>
#include <sys/wait.h>

static int fails, total;
#define CHECK(c, ...) do { total++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static cairo_t *mk(void)
{
	cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 800, 100);
	cairo_t *cr = cairo_create(sf);
	pm_font(cr, 20, 0);
	cairo_move_to(cr, 10, 50);
	return cr;
}

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int ink(cairo_t *cr)
{
	cairo_surface_t *sf = cairo_get_target(cr);
	cairo_surface_flush(sf);
	unsigned char *d = cairo_image_surface_get_data(sf);
	int w = cairo_image_surface_get_width(sf), h = cairo_image_surface_get_height(sf), st = cairo_image_surface_get_stride(sf), n = 0;
	for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) if (d[y * st + x * 4] != 255) n++;
	return n;
}

static void test_fast(void)
{
	const char *simple[] = { "Hello, world", "設定與檔案", "ファイル　한국어", "Привет Ελληνικά", "Tiếng Việt ạ ằ ẵ ỳ ỹ ế ộ", "😀 emoji", "", NULL };
	for (int i = 0; simple[i]; i++) {
		cairo_t *cr = mk();
		CHECK(!pm_text_complex(simple[i]), "快速路徑誤判：%s", simple[i]);
		cairo_text_extents_t a, b;
		cairo_text_extents(cr, simple[i], &a);
		pm_text_extents(cr, simple[i], &b);
		CHECK(!memcmp(&a, &b, sizeof a), "extents 與 cairo 不同：%s", simple[i]);
		pm_show_text(cr, simple[i]);
		double x, y; cairo_get_current_point(cr, &x, &y);
		CHECK(fabs(x - 10 - a.x_advance) < 1e-6, "current point：%s", simple[i]);
		cairo_t *c2 = mk();
		cairo_show_text(c2, simple[i]);
		CHECK(ink(cr) == ink(c2), "畫出來的像素與 cairo 不同：%s", simple[i]);
		cairo_destroy(cr); cairo_destroy(c2);
	}
	const char *cx[] = { "مرحبا", "שלום", "हिन्दी", "বাংলা", "สวัสดี", "a\xcc\x80", "a\xe2\x80\x8f" "b", NULL };
	for (int i = 0; cx[i]; i++) CHECK(pm_text_complex(cx[i]), "應走完整排版：%s", cx[i]);
}

/* 主字型（目前 cairo 字型）對越南文全部字母都有字形 */
static void test_vi_coverage(void)
{
	cairo_t *cr = mk();
	cairo_scaled_font_t *sf = cairo_get_scaled_font(cr);
	int miss = 0;
	for (unsigned c = 0x1EA0; c <= 0x1EF9; c++) {
		char b[5] = {0};
		b[0] = 0xe0 | c >> 12; b[1] = 0x80 | ((c >> 6) & 0x3f); b[2] = 0x80 | (c & 0x3f);
		cairo_glyph_t *g = NULL; int ng = 0;
		cairo_scaled_font_text_to_glyphs(sf, 0, 0, b, -1, &g, &ng, NULL, NULL, NULL);
		if (ng < 1 || !g[0].index) { miss++; printf("  越南文缺字 U+%04X\n", c); }
		cairo_glyph_free(g);
	}
	const char *extra[] = { "Ă", "ă", "Â", "â", "Ê", "ê", "Ô", "ô", "Ơ", "ơ", "Ư", "ư", "Đ", "đ", NULL };
	for (int i = 0; extra[i]; i++) {
		cairo_glyph_t *g = NULL; int ng = 0;
		cairo_scaled_font_text_to_glyphs(sf, 0, 0, extra[i], -1, &g, &ng, NULL, NULL, NULL);
		if (ng < 1 || !g[0].index) { miss++; printf("  越南文缺字 %s\n", extra[i]); }
		cairo_glyph_free(g);
	}
	CHECK(!miss, "主字型缺 %d 個越南文字形", miss);
	cairo_destroy(cr);
}

static void test_arabic(void)
{
	cairo_t *cr = mk();
	unsigned long iso[8], four[8], two[8];
	int a = pm_text_glyph_ids(cr, "ب", iso, 8);
	int b = pm_text_glyph_ids(cr, "بببب", four, 8);
	int c = pm_text_glyph_ids(cr, "بب", two, 8);
	CHECK(a == 1 && b == 4 && c == 2, "字形數 %d %d %d", a, b, c);
	if (a == 1 && b == 4 && c == 2) {
		/* 視覺順序（左到右）：尾、中、中、頭 */
		CHECK(four[0] != iso[0] && four[3] != iso[0], "頭／尾字形應不同於獨立形");
		CHECK(four[1] == four[2] && four[1] != four[0] && four[1] != four[3] && four[0] != four[3], "頭中尾字形應互異且兩個中間形相同");
		CHECK(two[0] == four[0] && two[1] == four[3], "兩字連寫的尾形與頭形");
	}
	/* 連字：لا 是一個字形 */
	unsigned long lam[8];
	int n = pm_text_glyph_ids(cr, "لا", lam, 8);
	CHECK(n == 1, "لا 應連成一個字形（得到 %d）", n);
	/* 天城文 क्ष 連成少於 3 個字形 */
	n = pm_text_glyph_ids(cr, "क्ष", lam, 8);
	CHECK(n >= 1 && n < 3, "क्ष 字形數 %d", n);
	/* 孟加拉文 ক্ষ */
	n = pm_text_glyph_ids(cr, "ক্ষ", lam, 8);
	CHECK(n >= 1 && n < 3, "ক্ষ 字形數 %d", n);
	/* 天城文「कि」的短 i 母音排在子音前面（字形順序：先 ि 後 क），字形數仍是 2 */
	n = pm_text_glyph_ids(cr, "कि", lam, 8);
	CHECK(n == 2, "कि 字形數 %d", n);
	cairo_destroy(cr);
}

static void test_bidi(void)
{
	cairo_t *cr = mk();
	/* 希伯來字母 אבג：邏輯第一個在最右邊 */
	const char *h = "אבג";
	double x0 = pm_text_caret_x(cr, h, 0), x1 = pm_text_caret_x(cr, h, 2), x3 = pm_text_caret_x(cr, h, 6);
	CHECK(x0 > x1 && x1 > x3, "RTL 邊界應由右往左：%.1f %.1f %.1f", x0, x1, x3);
	cairo_text_extents_t e; pm_text_extents(cr, h, &e);
	CHECK(fabs(x0 - e.x_advance) < 0.01 && fabs(x3) < 0.01, "RTL 兩端應等於寬度與 0");
	/* 混排：abc אבג def（LTR 底）：a 在最左、d 在希伯來字右邊 */
	const char *m = "abc אבג def";
	double xa = pm_text_caret_x(cr, m, 0), xalef = pm_text_caret_x(cr, m, 4), xbet = pm_text_caret_x(cr, m, 6), xgimel = pm_text_caret_x(cr, m, 8), xd = pm_text_caret_x(cr, m, 11);
	CHECK(xa < xgimel && xgimel < xbet && xbet < xalef && xalef <= xd, "混排順序 %.1f %.1f %.1f %.1f %.1f", xa, xgimel, xbet, xalef, xd);
	CHECK(pm_text_is_rtl_at(cr, m, 4) == 1 && pm_text_is_rtl_at(cr, m, 0) == 0, "RTL 旗標");
	/* 阿拉伯文中的數字維持由左到右：「ب 123 ب」中 1 在 3 的左邊 */
	const char *n = "ب 123 ب";
	size_t i1 = strchr(n, '1') - n, i3 = strchr(n, '3') - n;
	CHECK(pm_text_caret_x(cr, n, i1) < pm_text_caret_x(cr, n, i3), "數字應由左到右");
	/* 括號鏡射：渲染 "(א)" 與 "(a)" 都不會爆；視覺上 "(" 在最右 */
	const char *p = "א (ב) ג";
	size_t lp = strchr(p, '(') - p, rp = strchr(p, ')') - p;
	CHECK(pm_text_caret_x(cr, p, lp) > pm_text_caret_x(cr, p, rp), "RTL 括號：開括號應在右邊");
	/* POMELO_FORCE_RTL 型旗標：RTL 底下 "abc" 仍是由左到右 */
	pm_set_rtl(1);
	const char *t = "abc אבג";
	double a1 = pm_text_caret_x(cr, t, 0), a2 = pm_text_caret_x(cr, t, 4);
	CHECK(a1 > a2, "RTL 底：abc 應在希伯來字的右邊 (%.1f %.1f)", a1, a2);
	pm_set_rtl(0);
	cairo_destroy(cr);
}

static void test_index(void)
{
	cairo_t *cr = mk();
	const char *ss[] = { "abc אבג def", "مرحبا بالعالم 123", "हिन्दी भाषा क्षत्रज्ञ", "বাংলা ক্ষ", "สวัสดี ผู้ชาย น้ำ", "Hello 世界", NULL };
	for (int k = 0; ss[k]; k++) {
		const char *s = ss[k];
		size_t len = strlen(s);
		for (size_t b = 0; b <= len; b++) {
			if (b < len && ((unsigned char)s[b] & 0xc0) == 0x80) continue;
			double x = pm_text_caret_x(cr, s, b);
			size_t i = pm_text_index_at(cr, s, x);
			double x2 = pm_text_caret_x(cr, s, i);
			CHECK(fabs(x - x2) < 0.6, "來回不一致 '%s' 邊界 %zu → x=%.2f → 邊界 %zu x=%.2f", s, b, x, i, x2);
		}
		/* 游標只落在字元邊界；連字中間 x 也會對到合法邊界 */
		for (double x = -5; x < 400; x += 1.7) {
			size_t i = pm_text_index_at(cr, s, x);
			CHECK(i <= len && (i == len || ((unsigned char)s[i] & 0xc0) != 0x80), "索引不在字元邊界");
		}
		/* 視覺移動：從最左邊一路向右，x 單調遞增，最後停住 */
		size_t cur = pm_text_index_at(cr, s, -100);
		double lastx = pm_text_caret_x(cr, s, cur);
		int steps = 0;
		for (;;) {
			size_t nx = pm_text_move(cr, s, cur, 1);
			if (nx == cur || steps > 200) break;
			double x = pm_text_caret_x(cr, s, nx);
			CHECK(x > lastx, "視覺右移 x 沒增加");
			lastx = x; cur = nx; steps++;
		}
		CHECK(steps >= 1 && steps < 200, "視覺右移步數 %d", steps);
	}
	/* 連字內只落在 cluster 邊界：天城文 क्ष（3 碼）寬度被平均分，index_at 仍回傳合法邊界 */
	cairo_destroy(cr);
}

static void test_draw(void)
{
	cairo_t *cr = mk();
	const char *ss[] = { "مرحبا", "שלום", "हिन्दी", "বাংলা", "สวัสดี", "a\xcc\x80\xcc\x82", NULL };
	for (int i = 0; ss[i]; i++) {
		cairo_t *c = mk();
		cairo_text_extents_t e; pm_text_extents(c, ss[i], &e);
		pm_show_text(c, ss[i]);
		double x, y; cairo_get_current_point(c, &x, &y);
		CHECK(fabs(x - 10 - e.x_advance) < 0.02, "current point 應前進 advance：%s", ss[i]);
		CHECK(ink(c) > 20, "沒有畫出字：%s", ss[i]);
		CHECK(e.width > 0 && e.x_advance > 0, "extents：%s", ss[i]);
		cairo_destroy(c);
	}
	/* 壞掉的 UTF-8 與極端輸入不當機 */
	pm_show_text(cr, "\xff\xfe" "\xd8\x80" "ab" "\xd8");
	pm_show_text(cr, "\xe0\xa4");
	char big[4000]; for (int i = 0; i < 3990; i += 2) { big[i] = 0xd8; big[i + 1] = 0xa8; } big[3990] = 0;
	cairo_text_extents_t e; pm_text_extents(cr, big, &e);
	CHECK(e.x_advance > 100, "長字串");
	CHECK(pm_text_index_at(cr, "", 5) == 0 && pm_text_caret_x(cr, "", 0) == 0, "空字串");
	cairo_destroy(cr);
}

/* RTL 介面：純拉丁字串也走完整路徑，標點依 BiDi 規則；東阿拉伯數字只換顯示 */
static void test_rtl_latin(void)
{
	cairo_t *cr = mk();
	pm_set_rtl(1);
	CHECK(pm_text_complex("Hello!"), "RTL 底下拉丁字串應走完整路徑");
	double x5 = pm_text_caret_x(cr, "Hello!", 5), x4 = pm_text_caret_x(cr, "Hello!", 4);
	CHECK(x5 < x4, "RTL 底下驚嘆號應在字的左邊 (%.1f %.1f)", x5, x4);
	cairo_text_extents_t a, b;
	pm_text_extents(cr, "Wi-Fi 6", &a);
	pm_set_rtl(0);
	pm_text_extents(cr, "Wi-Fi 6", &b);
	CHECK(fabs(a.x_advance - b.x_advance) < 1.5, "RTL 與 LTR 的拉丁字串寬度應一致 (%.1f %.1f)", a.x_advance, b.x_advance);
	cairo_destroy(cr);
}

/* 編輯器用的 API：段落方向、有沒有由右到左字元、基本方向、單字元範圍 */
static void test_edit_api(void)
{
	cairo_t *cr = mk();
	const char *he = "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d";   /* שלום */
	char mix[64];
	snprintf(mix, sizeof mix, "abc %s def", he);
	CHECK(!pm_text_has_rtl("hello 中文 123", 14), "純 LTR 不應有 RTL 字元");
	CHECK(pm_text_has_rtl(mix, strlen(mix)), "混排應有 RTL 字元");
	CHECK(!pm_text_has_rtl(mix, 4), "只看前 4 個位元組沒有 RTL");
	CHECK(!pm_text_para_rtl(mix, strlen(mix)), "第一個強方向是拉丁字母＝LTR 段落");
	CHECK(pm_text_para_rtl(he, strlen(he)), "希伯來文開頭＝RTL 段落");
	CHECK(pm_text_para_rtl("123 \xd7\xa9", 6), "數字不是強方向，跳過後看到希伯來文＝RTL");
	CHECK(!pm_text_para_rtl("", 0), "空字串預設 LTR");
	/* 基本方向：RTL 段落裡純拉丁字串的標點在左邊；LTR 段落在右邊 */
	pm_text_set_base(2);
	double r5 = pm_text_caret_x(cr, "Hello!", 5), r4 = pm_text_caret_x(cr, "Hello!", 4);
	pm_text_set_base(1);
	double l5 = pm_text_caret_x(cr, "Hello!", 5), l4 = pm_text_caret_x(cr, "Hello!", 4);
	pm_text_set_base(0);
	CHECK(r5 < r4, "RTL 基本方向：! 在 o 的左邊");
	CHECK(l5 > l4, "LTR 基本方向：! 在 o 的右邊");
	/* 單字元範圍：RTL 字元的範圍左右正確，各字元不重疊 */
	double a, b, c, d;
	CHECK(pm_text_char_box(cr, mix, 4, &a, &b) && pm_text_char_box(cr, mix, 6, &c, &d), "取得字元範圍");
	CHECK(a > c && b > d && fabs(d - a) < 1.5, "ש 在 ל 的右邊並且相鄰（%.1f-%.1f, %.1f-%.1f）", a, b, c, d);
	CHECK(!pm_text_char_box(cr, mix, 5, &a, &b), "字元中間（5）不是邊界");
	CHECK(!pm_text_char_box(cr, mix, strlen(mix), &a, &b), "結尾沒有字元");
	/* 視覺移動：LTR 段落裡經過 RTL 字串，往右走時 RTL 字元的位移遞減 */
	size_t i = 3; int dec_steps = 0;
	pm_text_set_base(1);
	for (int k = 0; k < 8; k++) { size_t n = pm_text_move(cr, mix, i, 1); if (n < i) dec_steps++; i = n; }
	pm_text_set_base(0);
	CHECK(dec_steps >= 3, "視覺往右走過希伯來文時位移遞減（%d 步）", dec_steps);
	cairo_destroy(cr);
}

static void test_digits_child(void)
{
	cairo_t *cr = mk();
	unsigned long a[8], b[8];
	int na = pm_text_glyph_ids(cr, "123", a, 8), nb = pm_text_glyph_ids(cr, "\xd9\xa1\xd9\xa2\xd9\xa3", b, 8);
	CHECK(na == 3 && nb == 3 && !memcmp(a, b, sizeof a[0] * 3), "東阿拉伯數字選項：123 應畫成 ١٢٣");
	cairo_text_extents_t e;
	pm_text_extents(cr, "123", &e);   /* 字串本身不變：索引仍是 3 個位元組 */
	CHECK(pm_text_index_at(cr, "123", 1e6) == 3, "索引不變");
	cairo_destroy(cr);
	printf("digits 子行程完成\n");
}

static void test_nofont(void)
{
	/* 子行程：沒有任何字型（FONTCONFIG_FILE 指到空設定）也不能當機，畫出來的可以是方塊 */
	cairo_t *cr = mk();
	pm_show_text(cr, "مرحبا بالعالم");
	pm_show_text(cr, "हिन्दी שלום สวัสดี");
	cairo_text_extents_t e; pm_text_extents(cr, "مرحبا", &e);
	pm_text_caret_x(cr, "مرحبا", 4);
	pm_text_index_at(cr, "שלום", 10);
	printf("nofont 子行程正常結束（advance=%.1f）\n", e.x_advance);
	cairo_destroy(cr);
}

static void perf(void)
{
	cairo_t *cr = mk();
	const char *lat = "Pomelo 設定：顯示器與桌布 (Ctrl+S) 25%";
	const char *ar = "حفظ الملف (Ctrl+S) — اكتمل 25٪";
	int N = 200000;
	double t0 = now();
	for (int i = 0; i < N; i++) { cairo_move_to(cr, 10, 50); cairo_show_text(cr, lat); }
	double t1 = now();
	for (int i = 0; i < N; i++) { cairo_move_to(cr, 10, 50); pm_show_text(cr, lat); }
	double t2 = now();
	for (int i = 0; i < N; i++) { cairo_text_extents_t e; pm_text_extents(cr, lat, &e); }
	double t3 = now();
	for (int i = 0; i < N; i++) { cairo_text_extents_t e; cairo_text_extents(cr, lat, &e); }
	double t4 = now();
	printf("快速路徑 show_text：cairo %.0f ns／次，pm_show_text %.0f ns／次（差 %.0f ns）\n", (t1 - t0) / N * 1e9, (t2 - t1) / N * 1e9, ((t2 - t1) - (t1 - t0)) / N * 1e9);
	printf("快速路徑 extents：cairo %.0f ns／次，pm_text_extents %.0f ns／次\n", (t4 - t3) / N * 1e9, (t3 - t2) / N * 1e9);
	int M = 20000;
	t0 = now();
	for (int i = 0; i < M; i++) { cairo_move_to(cr, 10, 50); pm_show_text(cr, ar); }
	t1 = now();
	printf("完整路徑（阿拉伯文混排，快取命中）：%.0f ns／次\n", (t1 - t0) / M * 1e9);
	pm_set_rtl(1);
	t0 = now();
	for (int i = 0; i < N; i++) { cairo_move_to(cr, 10, 50); pm_show_text(cr, lat); }
	t1 = now();
	printf("RTL 介面下的拉丁／中文字串（一律走完整路徑，快取命中）：%.0f ns／次\n", (t1 - t0) / N * 1e9);
	pm_set_rtl(0);
	/* 快取失效：每次都不同的字串 */
	char buf[128];
	t0 = now();
	for (int i = 0; i < 2000; i++) { snprintf(buf, sizeof buf, "حفظ الملف %d اكتمل", i); cairo_move_to(cr, 10, 50); pm_show_text(cr, buf); }
	t1 = now();
	printf("完整路徑（每次都要重新排版）：%.1f µs／次\n", (t1 - t0) / 2000 * 1e6);
	/* 一個畫面約 60 個字串 */
	cairo_destroy(cr);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "nofont")) { test_nofont(); return 0; }
	if (argc > 1 && !strcmp(argv[1], "perf")) { perf(); return 0; }
	if (argc > 1 && !strcmp(argv[1], "digits")) { test_digits_child(); printf("shape-test digits：%d 項，失敗 %d\n", total, fails); return fails ? 1 : 0; }
	test_fast();
	test_vi_coverage();
	test_arabic();
	test_bidi();
	test_index();
	test_draw();
	test_rtl_latin();
	test_edit_api();
	{   /* 東阿拉伯數字：子行程（選項在行程內只讀一次）；LANG=ar 才有效 */
		pid_t p = fork();
		if (!p) { setenv("POMELO_ARABIC_INDIC_DIGITS", "1", 1); setenv("LANG", "ar_SA.UTF-8", 1); unsetenv("LANGUAGE"); unsetenv("LC_ALL"); unsetenv("POMELO_FORCE_RTL"); execl("/proc/self/exe", argv[0], "digits", (char *)NULL); _exit(127); }
		int st = 0;
		waitpid(p, &st, 0);
		CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "digits 子行程失敗 status=%d", st);
	}
	/* 無字型子行程 */
	char conf[] = "/tmp/pm-nofont-XXXXXX";
	int fd = mkstemp(conf);
	if (fd >= 0) {
		const char *x = "<?xml version=\"1.0\"?><fontconfig></fontconfig>\n";
		if (write(fd, x, strlen(x)) < 0) {}
		close(fd);
		pid_t p = fork();
		if (!p) { setenv("FONTCONFIG_FILE", conf, 1); execl("/proc/self/exe", argv[0], "nofont", (char *)NULL); _exit(127); }
		int st = 0;
		waitpid(p, &st, 0);
		CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "無字型子行程異常結束 status=%d", st);
		unlink(conf);
	}
	printf("shape-test：%d 項，失敗 %d\n", total, fails);
	return fails ? 1 : 0;
}
