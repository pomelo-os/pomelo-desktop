/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mkassets — 產生開機畫面（plymouth 的 pomelo 主題）要用的圖：
 *   bg.png            背景：跟登入畫面（pomelo-greeter 的內建漸層＋上下暗角）一模一樣，開機畫面接到登入畫面才不會跳一下
 *   robot-0..31.png   小柚：兩手輕輕擺、頭歪一歪、天線一閃一閃（用 pomelo-assistant 的 robot.c 畫，跟桌面上的小柚同一個模型）
 *   logo.png          「Pomelo」字樣
 *   bullet.png        輸入密碼（加密磁碟）時的圓點
 *   eject.png         光碟試用系統關機時的「請拔掉光碟或隨身碟，然後按 Enter」
 * 加 --grub：產生 GRUB 主題（雙系統開機選單、安裝光碟開機選單）的背景、圖示、按鍵提示、九宮格框
 * 用法：mkassets <輸出資料夾>｜mkassets --grub <輸出資料夾> */
#include <cairo.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "../pomelo-assistant/robot.h"

#define FRAMES 32          /* 一輪動畫的張數（開機畫面每 3 次更新換一張，約 2 秒一輪） */
#define SCALE 300          /* 小柚的大小（像素／模型單位）；開機畫面再依螢幕高度縮放 */
#define BG_W 1920
#define BG_H 1080

static int save(cairo_surface_t *s, const char *dir, const char *name)
{
	char path[512];
	snprintf(path, sizeof path, "%s/%s", dir, name);
	if (cairo_surface_write_to_png(s, path) != CAIRO_STATUS_SUCCESS) { fprintf(stderr, "寫不出 %s\n", path); return 1; }
	return 0;
}

/* 跟 pomelo-greeter 的 paint_gradient()（淺色）＋ make_bg() 的上下暗角相同 */
static void paint_bg(cairo_t *cr, int w, int h)
{
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, w, h);
	cairo_pattern_add_color_stop_rgb(g, 0.0, 0.20, 0.36, 0.66);
	cairo_pattern_add_color_stop_rgb(g, 0.5, 0.52, 0.42, 0.74);
	cairo_pattern_add_color_stop_rgb(g, 1.0, 0.98, 0.62, 0.48);
	cairo_set_source(cr, g);
	cairo_paint(cr);
	cairo_pattern_destroy(g);
	cairo_pattern_t *r = cairo_pattern_create_radial(w * 0.7, h * 0.35, 0, w * 0.7, h * 0.35, w * 0.55);
	cairo_pattern_add_color_stop_rgba(r, 0, 1, 1, 1, 0.22);
	cairo_pattern_add_color_stop_rgba(r, 1, 1, 1, 1, 0);
	cairo_set_source(cr, r);
	cairo_paint(cr);
	cairo_pattern_destroy(r);
	cairo_pattern_t *v = cairo_pattern_create_linear(0, 0, 0, h);
	cairo_pattern_add_color_stop_rgba(v, 0.0, 0, 0, 0, 0.30);
	cairo_pattern_add_color_stop_rgba(v, 0.30, 0, 0, 0, 0.0);
	cairo_pattern_add_color_stop_rgba(v, 0.60, 0, 0, 0, 0.0);
	cairo_pattern_add_color_stop_rgba(v, 1.0, 0, 0, 0, 0.45);
	cairo_set_source(cr, v);
	cairo_paint(cr);
	cairo_pattern_destroy(v);
}

static int make_bg(const char *dir)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, BG_W, BG_H);
	cairo_t *cr = cairo_create(s);
	paint_bg(cr, BG_W, BG_H);
	cairo_destroy(cr);
	int r2 = save(s, dir, "bg.png");
	cairo_surface_destroy(s);
	return r2;
}

/* 「Pomelo」白色粗體，下面一層淡淡的陰影 */
static int make_logo(const char *dir)
{
	/* 灰階反鋸齒：圖片會再被縮放、畫在各種背景上，次像素（RGB 分開）的反鋸齒會在字的邊緣留下彩色的邊 */
	cairo_font_options_t *fo = cairo_font_options_create();
	cairo_font_options_set_antialias(fo, CAIRO_ANTIALIAS_GRAY);
	const double size = 64;
	cairo_surface_t *probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *pc = cairo_create(probe);
	cairo_select_font_face(pc, "Noto Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(pc, size);
	cairo_text_extents_t e;
	cairo_text_extents(pc, "Pomelo", &e);
	cairo_destroy(pc);
	cairo_surface_destroy(probe);
	int w = (int)ceil(e.width) + 24, h = (int)ceil(size * 1.4) + 12;
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	cairo_t *cr = cairo_create(s);
	cairo_set_font_options(cr, fo);
	cairo_font_options_destroy(fo);
	cairo_select_font_face(cr, "Noto Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, size);
	double x = 12 - e.x_bearing, y = 6 + size * 1.05;
	for (int k = 3; k >= 1; k--) {   /* 陰影：往下一點、模糊幾層 */
		cairo_set_source_rgba(cr, 0, 0, 0, 0.07);
		for (int dx = -k; dx <= k; dx += k) { cairo_move_to(cr, x + dx, y + 2 + k); cairo_show_text(cr, "Pomelo"); }
	}
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_move_to(cr, x, y);
	cairo_show_text(cr, "Pomelo");
	cairo_destroy(cr);
	int r = save(s, dir, "logo.png");
	cairo_surface_destroy(s);
	return r;
}

/* 光碟試用系統關機時的「請拔掉光碟，然後按 Enter」（casper、live-tools 用 plymouth message 送英文訊息）：
 * 開機畫面的文字外掛不一定畫得出中文（Ubuntu 26.04 的 label-ft 不會換字型），所以先畫成圖，腳本認出訊息就顯示它 */
static int make_eject(const char *dir)
{
	static const char *const zh = "請拔掉光碟或隨身碟，然後按 Enter";
	static const char *const en = "Remove the installation medium, then press Enter";
	const double s1 = 40, s2 = 24;
	cairo_font_options_t *fo = cairo_font_options_create();
	cairo_font_options_set_antialias(fo, CAIRO_ANTIALIAS_GRAY);
	cairo_surface_t *probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *pc = cairo_create(probe);
	cairo_text_extents_t e1, e2;
	cairo_select_font_face(pc, "Noto Sans CJK TC", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(pc, s1);
	cairo_text_extents(pc, zh, &e1);
	cairo_select_font_face(pc, "Noto Sans CJK TC", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(pc, s2);
	cairo_text_extents(pc, en, &e2);
	cairo_destroy(pc);
	cairo_surface_destroy(probe);
	int w = (int)ceil(fmax(e1.x_advance, e2.x_advance)) + 24, h = (int)ceil(s1 * 1.4 + s2 * 1.5) + 12;
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	cairo_t *cr = cairo_create(s);
	cairo_set_font_options(cr, fo);
	cairo_font_options_destroy(fo);
	const struct { const char *t; double size, y, alpha; int bold; cairo_text_extents_t *e; } line[] = {
		{ zh, s1, 6 + s1 * 1.1, 1, 1, &e1 },
		{ en, s2, 6 + s1 * 1.4 + s2 * 1.15, 0.85, 0, &e2 },
	};
	for (int i = 0; i < 2; i++) {
		cairo_select_font_face(cr, "Noto Sans CJK TC", CAIRO_FONT_SLANT_NORMAL,
		                       line[i].bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
		cairo_set_font_size(cr, line[i].size);
		double x = (w - line[i].e->x_advance) / 2, y = line[i].y;
		for (int k = 3; k >= 1; k--) {   /* 陰影：跟「Pomelo」字樣一樣 */
			cairo_set_source_rgba(cr, 0, 0, 0, 0.07);
			for (int dx = -k; dx <= k; dx += k) { cairo_move_to(cr, x + dx, y + 2 + k); cairo_show_text(cr, line[i].t); }
		}
		cairo_set_source_rgba(cr, 1, 1, 1, line[i].alpha);
		cairo_move_to(cr, x, y);
		cairo_show_text(cr, line[i].t);
	}
	cairo_destroy(cr);
	int r = save(s, dir, "eject.png");
	cairo_surface_destroy(s);
	return r;
}

static int make_robot(const char *dir)
{
	int w = ROBOT_W(SCALE), h = ROBOT_H(SCALE);
	for (int f = 0; f < FRAMES; f++) {
		double t = (double)f / FRAMES * 2 * M_PI;
		RobotPose p;
		memset(&p, 0, sizeof p);
		p.yaw = 0.22;                       /* 稍微側一點，看得出是立體的 */
		p.expr = 1;                         /* 開心 */
		p.eye_open = 1;                     /* 開心的眼睛是「^ ^」，不眨眼 */
		p.eye_dy = -0.15;
		/* 模型的手臂只能往前抬，舉太高會躲到身體後面、看不出揮手；改成兩手一前一後輕輕擺、頭跟著歪，開心的樣子 */
		p.arm_r = 0.45 + 0.40 * sin(t * 2);
		p.arm_l = 0.45 - 0.40 * sin(t * 2);
		p.head_roll = 0.06 * sin(t * 2);
		p.head_yaw = 0.05;
		p.glow = 0.55 + 0.45 * sin(t);      /* 天線慢慢亮暗 */
		p.bob = 0.008 * sin(t * 2);
		cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
		robot_render(s, SCALE, &p);
		char name[32];
		snprintf(name, sizeof name, "robot-%d.png", f);   /* 不補零：plymouth 的腳本用 "robot-" + i 組檔名 */
		int r = save(s, dir, name);
		cairo_surface_destroy(s);
		if (r) return r;
	}
	return 0;
}

static int make_bullet(const char *dir)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 18, 18);
	cairo_t *cr = cairo_create(s);
	cairo_arc(cr, 9, 9, 7, 0, 2 * M_PI);
	cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
	cairo_fill(cr);
	cairo_destroy(cr);
	int r = save(s, dir, "bullet.png");
	cairo_surface_destroy(s);
	return r;
}

/* ------------------------------------------------------------------ */
/* GRUB 主題（雙系統的開機選單、安裝光碟的開機選單）                      */
/* ------------------------------------------------------------------ */

static void rrect(cairo_t *cr, double x, double y, double w, double h, double r)
{
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
	cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
	cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
	cairo_close_path(cr);
}

/* GRUB 的「九宮格」框：prefix_nw/n/ne/w/c/e/sw/s/se.png，角是 r×r 的圓角，邊和中間會被拉長 */
static int slice9(const char *dir, const char *prefix, int r, double cr_, double cg, double cb, double ca)
{
	int n = 2 * r + 1;
	cairo_surface_t *full = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, n, n);
	cairo_t *c = cairo_create(full);
	rrect(c, 0, 0, n, n, r);
	cairo_set_source_rgba(c, cr_, cg, cb, ca);
	cairo_fill(c);
	cairo_destroy(c);
	static const struct { const char *pos; int x, y, w, h; } parts[] = {
		{ "nw", 0, 0, 1, 1 }, { "n", 1, 0, 0, 1 }, { "ne", 2, 0, 1, 1 },
		{ "w", 0, 1, 1, 0 },  { "c", 1, 1, 0, 0 }, { "e", 2, 1, 1, 0 },
		{ "sw", 0, 2, 1, 1 }, { "s", 1, 2, 0, 1 }, { "se", 2, 2, 1, 1 },
	};
	for (unsigned i = 0; i < sizeof parts / sizeof parts[0]; i++) {
		/* x/y：0＝左（上）邊 r 寬、1＝中間 1 像素、2＝右（下）邊 r 寬 */
		int px = parts[i].x == 0 ? 0 : parts[i].x == 1 ? r : r + 1;
		int py = parts[i].y == 0 ? 0 : parts[i].y == 1 ? r : r + 1;
		int pw = parts[i].x == 1 ? 1 : r, ph = parts[i].y == 1 ? 1 : r;
		cairo_surface_t *p = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
		cairo_t *pc = cairo_create(p);
		cairo_set_source_surface(pc, full, -px, -py);
		cairo_paint(pc);
		cairo_destroy(pc);
		char name[64];
		snprintf(name, sizeof name, "%s_%s.png", prefix, parts[i].pos);
		int e = save(p, dir, name);
		cairo_surface_destroy(p);
		if (e) { cairo_surface_destroy(full); return e; }
	}
	cairo_surface_destroy(full);
	return 0;
}

/* 選單項目的圖示（64×64）：pomelo＝柚子、windows＝一般的視窗（不用微軟的商標）、os＝其他系統 */
static int make_icons(const char *dir)
{
	const int S = 64;
	for (int k = 0; k < 3; k++) {
		cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, S, S);
		cairo_t *cr = cairo_create(s);
		if (k == 0) {   /* 柚子：橘色圓＋白圈＋葉子（跟安裝程式左上角一樣） */
			cairo_arc(cr, 32, 35, 25, 0, 2 * M_PI); cairo_set_source_rgb(cr, 1.0, 0.62, 0.22); cairo_fill(cr);
			cairo_arc(cr, 32, 35, 17, 0, 2 * M_PI); cairo_set_source_rgb(cr, 1, 1, 1); cairo_fill(cr);
			cairo_arc(cr, 32, 35, 11, 0, 2 * M_PI); cairo_set_source_rgb(cr, 1.0, 0.62, 0.22); cairo_fill(cr);
			cairo_save(cr); cairo_translate(cr, 44, 10); cairo_rotate(cr, -0.6); cairo_scale(cr, 1, 0.5);
			cairo_arc(cr, 0, 0, 10, 0, 2 * M_PI); cairo_restore(cr); cairo_set_source_rgb(cr, 0.36, 0.72, 0.36); cairo_fill(cr);
		} else if (k == 1) {   /* 一般的應用程式視窗：藍色標題列＋白色內容 */
			rrect(cr, 6, 10, 52, 44, 7); cairo_set_source_rgb(cr, 1, 1, 1); cairo_fill(cr);
			cairo_save(cr); rrect(cr, 6, 10, 52, 44, 7); cairo_clip(cr);
			cairo_rectangle(cr, 6, 10, 52, 12); cairo_set_source_rgb(cr, 0.04, 0.47, 0.84); cairo_fill(cr); cairo_restore(cr);
			cairo_set_source_rgb(cr, 0.80, 0.86, 0.94);
			cairo_rectangle(cr, 13, 28, 38, 5); cairo_fill(cr); cairo_rectangle(cr, 13, 37, 28, 5); cairo_fill(cr); cairo_rectangle(cr, 13, 46, 33, 4); cairo_fill(cr);
		} else {   /* 其他作業系統：灰色螢幕 */
			rrect(cr, 6, 10, 52, 36, 6); cairo_set_source_rgb(cr, 0.92, 0.92, 0.94); cairo_fill(cr);
			rrect(cr, 11, 15, 42, 26, 3); cairo_set_source_rgb(cr, 0.35, 0.38, 0.45); cairo_fill(cr);
			cairo_rectangle(cr, 26, 46, 12, 6); cairo_set_source_rgb(cr, 0.92, 0.92, 0.94); cairo_fill(cr);
			rrect(cr, 18, 51, 28, 5, 2); cairo_fill(cr);
		}
		cairo_destroy(cr);
		static const char *const names[] = { "icons/pomelo.png", "icons/windows.png", "icons/os.png" };   /* GRUB 到主題的 icons/ 找 <class>.png */
		int e = save(s, dir, names[k]);
		cairo_surface_destroy(s);
		if (e) return e;
	}
	return 0;
}

/* 下面的按鍵提示「↑ ↓　Enter」：畫成按鍵的樣子，不用文字說明，什麼語言都看得懂 */
static int make_keys(const char *dir)
{
	const char *keys[] = { "↑", "↓", "Enter" };
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 300, 48);
	cairo_t *cr = cairo_create(s);
	cairo_font_options_t *fo = cairo_font_options_create();
	cairo_font_options_set_antialias(fo, CAIRO_ANTIALIAS_GRAY);
	cairo_set_font_options(cr, fo);
	cairo_font_options_destroy(fo);
	cairo_select_font_face(cr, "Noto Sans CJK TC", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, 20);
	double x = 4;
	for (int i = 0; i < 3; i++) {
		cairo_text_extents_t e;
		cairo_text_extents(cr, keys[i], &e);
		double w = (e.x_advance > 20 ? e.x_advance : 20) + 26;
		if (i == 2) x += 22;   /* 「選擇」和「開機」兩組之間空開一點 */
		rrect(cr, x, 6, w, 36, 8);
		cairo_set_source_rgba(cr, 1, 1, 1, 0.22); cairo_fill_preserve(cr);
		cairo_set_source_rgba(cr, 1, 1, 1, 0.65); cairo_set_line_width(cr, 1.5); cairo_stroke(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_move_to(cr, x + (w - e.x_advance) / 2, 24 - e.y_bearing - e.height / 2);
		cairo_show_text(cr, keys[i]);
		x += w + 10;
	}
	cairo_destroy(cr);
	int r = save(s, dir, "keys.png");
	cairo_surface_destroy(s);
	return r;
}

/* 背景：跟開機畫面同一張漸層，左邊大大的小柚＋「Pomelo」字樣，右邊留給選單 */
static int make_grub_bg(const char *dir)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, BG_W, BG_H);
	cairo_t *cr = cairo_create(s);
	paint_bg(cr, BG_W, BG_H);
	RobotPose p;
	memset(&p, 0, sizeof p);
	p.yaw = 0.35; p.expr = 1; p.eye_open = 1; p.eye_dx = 0.4; p.glow = 1; p.arm_r = 0.5; p.arm_l = 0.2; p.head_roll = 0.05;
	const double sc = 340;
	int rw = ROBOT_W(sc), rh = ROBOT_H(sc);
	cairo_surface_t *rb = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, rw, rh);
	robot_render(rb, sc, &p);
	double rx = BG_W * 0.27 - rw / 2.0, ry = BG_H * 0.44 - rh / 2.0;
	cairo_set_source_surface(cr, rb, rx, ry);
	cairo_paint(cr);
	cairo_surface_destroy(rb);
	cairo_font_options_t *fo = cairo_font_options_create();
	cairo_font_options_set_antialias(fo, CAIRO_ANTIALIAS_GRAY);
	cairo_set_font_options(cr, fo);
	cairo_font_options_destroy(fo);
	cairo_select_font_face(cr, "Noto Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, 76);
	cairo_text_extents_t e;
	cairo_text_extents(cr, "Pomelo", &e);
	double tx = BG_W * 0.27 - e.x_advance / 2, ty = ry + rh + 70;
	cairo_set_source_rgba(cr, 0, 0, 0, 0.18);
	cairo_move_to(cr, tx + 2, ty + 4); cairo_show_text(cr, "Pomelo");
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_move_to(cr, tx, ty); cairo_show_text(cr, "Pomelo");
	cairo_destroy(cr);
	int r = save(s, dir, "background.png");
	cairo_surface_destroy(s);
	return r;
}

/* 選到的那一項：白色膠囊，只有左、中、右三塊、每塊都剛好一個項目高（ITEM_H，要跟主題的 item_height 一樣）。
 * GRUB 會把選到的那一項的文字往下推「上邊框」那麼多，九宮格有上下邊框的話選到的字就跟其他行對不齊 */
static int make_select(const char *dir, const char *prefix, int ITEM_H, double radius)
{
	const int r = ITEM_H / 2;
	cairo_surface_t *full = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 2 * r + 1, ITEM_H);
	cairo_t *c = cairo_create(full);
	rrect(c, 0, 0, 2 * r + 1, ITEM_H, radius);
	cairo_set_source_rgba(c, 1, 1, 1, 0.92);
	cairo_fill(c);
	cairo_destroy(c);
	static const struct { const char *name; int x, w; } parts[] = { { "w", 0, 0 }, { "c", 1, 1 }, { "e", 2, 0 } };
	for (int i = 0; i < 3; i++) {
		char name[64];
		snprintf(name, sizeof name, "%s_%s.png", prefix, parts[i].name);
		int px = parts[i].x == 0 ? 0 : parts[i].x == 1 ? r : r + 1, pw = parts[i].w ? 1 : r;
		cairo_surface_t *p = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ITEM_H);
		cairo_t *pc = cairo_create(p);
		cairo_set_source_surface(pc, full, -px, 0);
		cairo_paint(pc);
		cairo_destroy(pc);
		int e = save(p, dir, name);
		cairo_surface_destroy(p);
		if (e) { cairo_surface_destroy(full); return e; }
	}
	cairo_surface_destroy(full);
	return 0;
}

static int make_grub(const char *dir)
{
	char icons[512];
	snprintf(icons, sizeof icons, "%s/icons", dir);
	mkdir(icons, 0755);
	return make_grub_bg(dir) || make_icons(dir) || make_keys(dir)
	    || slice9(dir, "menu", 24, 0.10, 0.08, 0.22, 0.38)     /* 選單的底：半透明深色圓角 */
	    || make_select(dir, "select", 56, 14)                  /* 選到的那一項：白色膠囊（theme.txt，item_height 56） */
	    || make_select(dir, "selsb", 40, 10)                   /* Secure Boot 用內建字型時的版面（theme-sb.txt，item_height 40） */
	    || slice9(dir, "bar", 4, 1, 1, 1, 0.25)                /* 倒數進度條的軌道 */
	    || slice9(dir, "hl", 4, 1, 1, 1, 0.95);                /* 倒數進度條本身 */
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "--grub")) return make_grub(argv[2]);
	if (argc < 2) { fprintf(stderr, "用法：mkassets <輸出資料夾>｜mkassets --grub <輸出資料夾>\n"); return 2; }
	return make_bg(argv[1]) || make_logo(argv[1]) || make_eject(argv[1]) || make_bullet(argv[1]) || make_robot(argv[1]);
}
