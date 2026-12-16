/* SPDX-License-Identifier: GPL-3.0-or-later */
/* design.c — 設計主題（見 design.h）。每個主題一支繪圖函式，role＝DESIGN_COVER（標題投影片）或
 * DESIGN_CONTENT（內容投影片）；座標用 pt，w×h 是投影片大小（預設 960×540），所以 4:3 的簡報也排得好。 */
#define _GNU_SOURCE
#include "design.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 標記「這個字串要翻譯」給 libpomelo/i18n/check.py 看；實際翻譯在 pomelo-slides.c 顯示主題名稱時才查 */
#define N_(s) (s)

#define SANS "Noto Sans CJK TC"
#define SERIF "Noto Serif CJK TC"

/* ---- 小工具 ---- */

static void rgb(cairo_t *cr, unsigned c) { cairo_set_source_rgb(cr, (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0); }
static void rgba(cairo_t *cr, unsigned c, double a) { cairo_set_source_rgba(cr, (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0, a); }
static void stop(cairo_pattern_t *p, double o, unsigned c, double a) { cairo_pattern_add_color_stop_rgba(p, o, (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0, a); }

static void fill_all(cairo_t *cr, unsigned c, double w, double h) { rgb(cr, c); cairo_rectangle(cr, 0, 0, w, h); cairo_fill(cr); }

/* 兩色（或三色）的線性漸層填滿目前路徑 */
static void lin3(cairo_t *cr, double x0, double y0, double x1, double y1, unsigned a, unsigned b, unsigned c)
{
	cairo_pattern_t *p = cairo_pattern_create_linear(x0, y0, x1, y1);
	stop(p, 0, a, 1);
	if (c != b) { stop(p, 0.55, b, 1); stop(p, 1, c, 1); } else stop(p, 1, b, 1);
	cairo_set_source(cr, p);
	cairo_fill(cr);
	cairo_pattern_destroy(p);
}

/* 柔和的光暈：中心 alpha，往外淡到 0 */
static void glow(cairo_t *cr, double cx, double cy, double r, unsigned c, double alpha)
{
	cairo_pattern_t *p = cairo_pattern_create_radial(cx, cy, 0, cx, cy, r);
	stop(p, 0, c, alpha);
	stop(p, 0.5, c, alpha * 0.45);
	stop(p, 1, c, 0);
	cairo_set_source(cr, p);
	cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
	cairo_fill(cr);
	cairo_pattern_destroy(p);
}

static void disc(cairo_t *cr, double cx, double cy, double r, unsigned c, double a) { rgba(cr, c, a); cairo_new_sub_path(cr); cairo_arc(cr, cx, cy, r, 0, 2 * M_PI); cairo_fill(cr); }
static void ring(cairo_t *cr, double cx, double cy, double r, double lw, unsigned c, double a) { rgba(cr, c, a); cairo_set_line_width(cr, lw); cairo_new_sub_path(cr); cairo_arc(cr, cx, cy, r, 0, 2 * M_PI); cairo_stroke(cr); }
static void box(cairo_t *cr, double x, double y, double w, double h, unsigned c, double a) { rgba(cr, c, a); cairo_rectangle(cr, x, y, w, h); cairo_fill(cr); }

static void poly(cairo_t *cr, const double *pt, int n)
{
	cairo_new_path(cr);
	for (int i = 0; i < n; i++) (i ? cairo_line_to : cairo_move_to)(cr, pt[i * 2], pt[i * 2 + 1]);
	cairo_close_path(cr);
}

/* 從左到右的波浪，下面封到投影片底部 */
static void wave(cairo_t *cr, double w, double h, double base, double amp, double phase, double waves)
{
	cairo_new_path(cr);
	cairo_move_to(cr, 0, h);
	int n = 48;
	for (int i = 0; i <= n; i++) {
		double x = w * i / n;
		cairo_line_to(cr, x, base + amp * sin(phase + waves * 2 * M_PI * i / n));
	}
	cairo_line_to(cr, w, h);
	cairo_close_path(cr);
}

/* 固定種子的亂數（每次畫出來都一樣） */
static unsigned rnd_state;
static double rnd(void) { rnd_state = rnd_state * 1103515245u + 12345u; return (rnd_state >> 8 & 0xffff) / 65535.0; }

/* ---- 各主題 ---- */

static void d_minimal(cairo_t *cr, int role, double w, double h)
{
	fill_all(cr, 0xffffff, w, h);
	if (role == DESIGN_COVER) {
		box(cr, w * 0.07, h * 0.33, w * 0.008, h * 0.30, 0x2563eb, 1);
		for (int r = 0; r < 4; r++)
			for (int c = 0; c < 6; c++) disc(cr, w * 0.80 + c * w * 0.022, h * 0.12 + r * w * 0.022, w * 0.0035, 0xcbd5e1, 1);
		box(cr, w * 0.07, h * 0.86, w * 0.86, 1, 0xe5e7eb, 1);
		box(cr, w * 0.07, h * 0.86 - 1, w * 0.10, 3, 0x2563eb, 1);
	} else {
		box(cr, w * 0.06, h * 0.205, w * 0.06, h * 0.008, 0x2563eb, 1);
		box(cr, w * 0.06, h * 0.93, w * 0.88, 1, 0xe5e7eb, 1);
		box(cr, w * 0.94 - h * 0.012, h * 0.93 - h * 0.006, h * 0.012, h * 0.012, 0x2563eb, 1);
	}
}

static void d_classic(cairo_t *cr, int role, double w, double h)
{
	if (role == DESIGN_COVER) {
		cairo_rectangle(cr, 0, 0, w, h);
		lin3(cr, 0, 0, w, h, 0x0b2a5b, 0x1e40af, 0x2563eb);
		disc(cr, w * 0.86, h * 0.98, h * 0.48, 0xffffff, 0.07);
		disc(cr, w * 1.0, h * 0.10, h * 0.30, 0xffffff, 0.06);
		disc(cr, w * 0.70, h * 1.05, h * 0.22, 0xffffff, 0.05);
		ring(cr, w * 0.80, h * 0.28, h * 0.13, 1.5, 0xffffff, 0.22);
		ring(cr, w * 0.80, h * 0.28, h * 0.19, 1, 0xffffff, 0.10);
		box(cr, w * 0.08, h * 0.30, w * 0.05, h * 0.008, 0x60a5fa, 1);
	} else {
		fill_all(cr, 0xffffff, w, h);
		cairo_rectangle(cr, 0, 0, w * 0.014, h);
		lin3(cr, 0, 0, 0, h, 0x0b2a5b, 0x2563eb, 0x2563eb);
		box(cr, w * 0.06, h * 0.212, w * 0.88, 1.2, 0xdbeafe, 1);
		box(cr, w * 0.06, h * 0.205, w * 0.07, h * 0.008, 0x1d4ed8, 1);
		double pt[] = { w, h, w - w * 0.16, h, w, h - h * 0.26 };
		poly(cr, pt, 3);
		lin3(cr, w, h, w * 0.88, h * 0.82, 0x1e40af, 0x60a5fa, 0x60a5fa);
		double pt2[] = { w, h, w - w * 0.08, h, w, h - h * 0.13 };
		poly(cr, pt2, 3);
		rgb(cr, 0x0b2a5b);
		cairo_fill(cr);
	}
}

static void d_night(cairo_t *cr, int role, double w, double h)
{
	cairo_rectangle(cr, 0, 0, w, h);
	lin3(cr, 0, 0, 0, h, 0x0b1020, 0x111827, 0x0f172a);
	int cover = role == DESIGN_COVER;
	glow(cr, w * 0.86, h * 0.16, h * (cover ? 0.62 : 0.45), 0x6366f1, cover ? 0.40 : 0.28);
	glow(cr, w * 0.08, h * 0.98, h * (cover ? 0.55 : 0.35), 0x06b6d4, cover ? 0.30 : 0.18);
	if (cover) glow(cr, w * 0.55, h * 0.55, h * 0.45, 0x8b5cf6, 0.10);
	rnd_state = 7;
	for (int i = 0; i < (cover ? 60 : 30); i++) {
		double x = rnd() * w, y = rnd() * h * (cover ? 1 : 0.5), r = 0.4 + rnd() * 1.1;
		disc(cr, x, y, r, 0xffffff, 0.15 + rnd() * 0.45);
	}
	if (cover) box(cr, w * 0.46, h * 0.545, w * 0.08, 2.5, 0x22d3ee, 1);
	else box(cr, w * 0.06, h * 0.205, w * 0.06, 2.5, 0x22d3ee, 1);
}

static void d_vibrant(cairo_t *cr, int role, double w, double h)
{
	fill_all(cr, 0xfff7ed, w, h);
	if (role == DESIGN_COVER) {
		double p1[] = { w * 0.64, 0, w, 0, w, h, w * 0.80, h };
		poly(cr, p1, 4); lin3(cr, w * 0.64, 0, w, h, 0xfb923c, 0xf97316, 0xea580c);
		double p2[] = { w * 0.76, 0, w, 0, w, h * 0.62 };
		poly(cr, p2, 3); rgba(cr, 0xfbbf24, 0.88); cairo_fill(cr);
		double p3[] = { w * 0.86, h, w, h * 0.42, w, h };
		poly(cr, p3, 3); rgba(cr, 0xc2410c, 0.92); cairo_fill(cr);
		double p4[] = { w * 0.58, h, w * 0.70, h * 0.70, w * 0.80, h };
		poly(cr, p4, 3); rgba(cr, 0xfdba74, 0.85); cairo_fill(cr);
		disc(cr, w * 0.70, h * 0.18, h * 0.035, 0xf97316, 1);
		ring(cr, w * 0.62, h * 0.32, h * 0.05, 2, 0xfb923c, 1);
		box(cr, w * 0.07, h * 0.29, w * 0.06, h * 0.012, 0xf97316, 1);
	} else {
		double p1[] = { w * 0.86, 0, w, 0, w, h * 0.24 };
		poly(cr, p1, 3); lin3(cr, w * 0.86, 0, w, h * 0.24, 0xfb923c, 0xf97316, 0xea580c);
		double p2[] = { w * 0.93, 0, w, 0, w, h * 0.11 };
		poly(cr, p2, 3); rgba(cr, 0xfbbf24, 0.92); cairo_fill(cr);
		box(cr, w * 0.06, h * 0.205, w * 0.06, h * 0.01, 0xf97316, 1);
		box(cr, w * 0.06, h * 0.93, w * 0.10, h * 0.008, 0xfdba74, 1);
	}
}

static void d_forest(cairo_t *cr, int role, double w, double h)
{
	fill_all(cr, 0xf5f8f0, w, h);
	if (role == DESIGN_COVER) {
		glow(cr, w * 0.82, h * 0.18, h * 0.40, 0xd9e8c4, 0.9);
		wave(cr, w, h, h * 0.70, h * 0.045, 0.3, 1.2); rgb(cr, 0xb7d2ab); cairo_fill(cr);
		wave(cr, w, h, h * 0.78, h * 0.05, 2.1, 1.0); rgb(cr, 0x6f9e66); cairo_fill(cr);
		wave(cr, w, h, h * 0.87, h * 0.04, 4.0, 1.4); rgb(cr, 0x2f5d34); cairo_fill(cr);
		/* 幾片葉子 */
		static const double lf[][3] = { { 0.86, 0.14, 0.6 }, { 0.91, 0.24, -0.4 }, { 0.80, 0.27, 1.2 } };
		for (int i = 0; i < 3; i++) {
			cairo_save(cr);
			cairo_translate(cr, w * lf[i][0], h * lf[i][1]);
			cairo_rotate(cr, lf[i][2]);
			cairo_scale(cr, h * 0.07, h * 0.028);
			cairo_arc(cr, 0, 0, 1, 0, 2 * M_PI);
			cairo_restore(cr);
			rgba(cr, i == 1 ? 0x6f9e66 : 0x8fb486, 0.85);
			cairo_fill(cr);
		}
	} else {
		wave(cr, w, h, h * 0.935, h * 0.015, 0.8, 1.5); rgb(cr, 0xb7d2ab); cairo_fill(cr);
		wave(cr, w, h, h * 0.96, h * 0.012, 3.0, 1.2); rgb(cr, 0x2f5d34); cairo_fill(cr);
		box(cr, w * 0.06, h * 0.205, w * 0.05, h * 0.007, 0x6f9e66, 1);
	}
}

static void d_pastel(cairo_t *cr, int role, double w, double h)
{
	fill_all(cr, role == DESIGN_COVER ? 0xfff1f5 : 0xfffafc, w, h);
	if (role == DESIGN_COVER) {
		disc(cr, w * 0.02, h * 0.02, h * 0.46, 0xfbcfe8, 0.95);
		disc(cr, w * 0.98, h * 1.02, h * 0.55, 0xfde68a, 0.65);
		disc(cr, w * 0.90, h * 0.12, h * 0.20, 0xc4b5fd, 0.60);
		disc(cr, w * 0.14, h * 0.92, h * 0.12, 0xfdba74, 0.55);
		disc(cr, w * 0.78, h * 0.72, h * 0.07, 0xf9a8d4, 0.70);
		ring(cr, w * 0.24, h * 0.30, h * 0.05, 2, 0xf472b6, 0.6);
	} else {
		disc(cr, w * 1.01, h * -0.04, h * 0.24, 0xfbcfe8, 0.95);
		disc(cr, w * 0.93, h * 0.06, h * 0.08, 0xc4b5fd, 0.65);
		disc(cr, w * -0.02, h * 1.04, h * 0.16, 0xfde68a, 0.7);
		box(cr, w * 0.06, h * 0.205, w * 0.05, h * 0.009, 0xf472b6, 1);
	}
}

static void d_purple(cairo_t *cr, int role, double w, double h)
{
	if (role == DESIGN_COVER) {
		cairo_rectangle(cr, 0, 0, w, h);
		lin3(cr, 0, 0, w, h, 0x3b0764, 0x7e22ce, 0xdb2777);
		for (int i = 0; i < 4; i++) {
			double x = w * (0.30 + i * 0.17), d = w * (0.05 + 0.03 * (i & 1));
			double pt[] = { x, 0, x + d, 0, x + d - w * 0.30, h, x - w * 0.30, h };
			poly(cr, pt, 4);
			rgba(cr, 0xffffff, 0.05 + 0.03 * (i % 3));
			cairo_fill(cr);
		}
		glow(cr, w * 0.5, h * 0.45, h * 0.6, 0xf0abfc, 0.18);
		box(cr, w * 0.46, h * 0.545, w * 0.08, 2.5, 0xf9a8d4, 1);
	} else {
		fill_all(cr, 0xffffff, w, h);
		cairo_rectangle(cr, 0, 0, w, h * 0.20);
		lin3(cr, 0, 0, w, 0, 0x4c1d95, 0x7e22ce, 0xa21caf);
		for (int i = 0; i < 3; i++) {
			double x = w * (0.70 + i * 0.09);
			double pt[] = { x, 0, x + w * 0.04, 0, x - w * 0.02, h * 0.20, x - w * 0.06, h * 0.20 };
			poly(cr, pt, 4);
			rgba(cr, 0xffffff, 0.08);
			cairo_fill(cr);
		}
		box(cr, 0, h * 0.20, w, h * 0.008, 0xf472b6, 1);
	}
}

static void d_business(cairo_t *cr, int role, double w, double h)
{
	if (role == DESIGN_COVER) {
		fill_all(cr, 0xf3f4f6, w, h);
		box(cr, 0, 0, w * 0.36, h, 0x1f2937, 1);
		box(cr, w * 0.36, 0, w * 0.012, h, 0xf59e0b, 1);
		box(cr, w * 0.05, h * 0.12, w * 0.05, h * 0.008, 0xf59e0b, 1);
		rgba(cr, 0xffffff, 0.10);
		cairo_set_line_width(cr, 1);
		for (int i = 0; i < 6; i++) { cairo_move_to(cr, w * 0.05, h * (0.70 + i * 0.04)); cairo_line_to(cr, w * (0.31 - i * 0.03), h * (0.70 + i * 0.04)); }
		cairo_stroke(cr);
		ring(cr, w * 0.27, h * 0.30, h * 0.08, 1.2, 0xffffff, 0.18);
		box(cr, w * 0.42, h * 0.86, w * 0.52, 1, 0xd1d5db, 1);
	} else {
		fill_all(cr, 0xffffff, w, h);
		box(cr, 0, 0, w * 0.022, h, 0x1f2937, 1);
		box(cr, w * 0.022, 0, w * 0.006, h, 0xf59e0b, 1);
		box(cr, w * 0.07, h * 0.212, w * 0.86, 1, 0xd1d5db, 1);
		box(cr, w * 0.07, h * 0.93, w * 0.86, 1, 0xe5e7eb, 1);
		box(cr, w * 0.93 - h * 0.012, h * 0.93 - h * 0.006, h * 0.012, h * 0.012, 0xf59e0b, 1);
	}
}

static void d_ocean(cairo_t *cr, int role, double w, double h)
{
	if (role == DESIGN_COVER) {
		cairo_rectangle(cr, 0, 0, w, h);
		lin3(cr, 0, 0, 0, h, 0xdff4ff, 0xf3fbff, 0xffffff);
		glow(cr, w * 0.85, h * 0.20, h * 0.30, 0xfef3c7, 0.9);
		wave(cr, w, h, h * 0.68, h * 0.05, 0.0, 1.3); rgba(cr, 0x7dd3fc, 0.55); cairo_fill(cr);
		wave(cr, w, h, h * 0.75, h * 0.05, 1.7, 1.1); rgba(cr, 0x38bdf8, 0.75); cairo_fill(cr);
		wave(cr, w, h, h * 0.83, h * 0.045, 3.3, 1.5); rgb(cr, 0x0284c7); cairo_fill(cr);
		wave(cr, w, h, h * 0.91, h * 0.035, 5.1, 1.2); rgb(cr, 0x075985); cairo_fill(cr);
	} else {
		fill_all(cr, 0xffffff, w, h);
		wave(cr, w, h, h * 0.925, h * 0.018, 0.5, 1.4); rgba(cr, 0x7dd3fc, 0.7); cairo_fill(cr);
		wave(cr, w, h, h * 0.955, h * 0.014, 2.8, 1.1); rgb(cr, 0x0284c7); cairo_fill(cr);
		box(cr, w * 0.06, h * 0.205, w * 0.05, h * 0.008, 0x0ea5e9, 1);
	}
}

static void d_geometric(cairo_t *cr, int role, double w, double h)
{
	fill_all(cr, 0xfaf7f0, w, h);
	if (role == DESIGN_COVER) {
		disc(cr, w * 0.77, h * 0.42, h * 0.25, 0x1e3a8a, 1);
		cairo_new_path(cr); cairo_arc(cr, w * 0.62, h, h * 0.22, M_PI, 2 * M_PI); cairo_close_path(cr); rgb(cr, 0xf2b134); cairo_fill(cr);
		cairo_new_path(cr); cairo_move_to(cr, w, 0); cairo_arc(cr, w, 0, h * 0.28, M_PI / 2, M_PI); cairo_close_path(cr); rgb(cr, 0xe4572e); cairo_fill(cr);
		box(cr, w * 0.89, h * 0.60, w * 0.07, h * 0.32, 0x17a398, 1);
		disc(cr, w * 0.585, h * 0.20, h * 0.028, 0x111827, 1);
		cairo_new_path(cr); cairo_arc(cr, w * 0.77, h * 0.42, h * 0.25, -M_PI / 2, M_PI / 2); cairo_close_path(cr); rgba(cr, 0x3b82f6, 0.35); cairo_fill(cr);
		rgba(cr, 0x111827, 0.85); cairo_set_line_width(cr, 2);
		cairo_rectangle(cr, w * 0.55, h * 0.62, h * 0.10, h * 0.10); cairo_stroke(cr);
		box(cr, w * 0.07, h * 0.27, w * 0.045, h * 0.014, 0xe4572e, 1);
	} else {
		cairo_new_path(cr); cairo_move_to(cr, w, 0); cairo_arc(cr, w, 0, h * 0.16, M_PI / 2, M_PI); cairo_close_path(cr); rgb(cr, 0xe4572e); cairo_fill(cr);
		disc(cr, w * 0.895, h * 0.10, h * 0.035, 0x1e3a8a, 1);
		box(cr, w * 0.945, h * 0.20, w * 0.016, h * 0.10, 0xf2b134, 1);
		box(cr, w * 0.06, h * 0.205, w * 0.045, h * 0.012, 0xe4572e, 1);
		box(cr, 0, h * 0.94, w * 0.18, h * 0.06, 0xf2b134, 1);
		box(cr, w * 0.18, h * 0.94, w * 0.05, h * 0.06, 0x17a398, 1);
	}
}

static void circuit(cairo_t *cr, double w, double h, double x0, double y0, double s, unsigned c, double a)
{
	/* 電路板般的折線，底下先畫一層寬的半透明當光暈 */
	static const double path[][2] = { { 0, 0 }, { 0.10, 0 }, { 0.16, 0.08 }, { 0.40, 0.08 }, { 0.46, 0.16 }, { 0.70, 0.16 } };
	for (int pass = 0; pass < 2; pass++) {
		cairo_new_path(cr);
		for (int i = 0; i < 6; i++) (i ? cairo_line_to : cairo_move_to)(cr, x0 + path[i][0] * w * s, y0 + path[i][1] * h * s);
		rgba(cr, c, pass ? a : a * 0.25);
		cairo_set_line_width(cr, pass ? 1.6 : 6);
		cairo_stroke(cr);
	}
	disc(cr, x0, y0, 3.2, c, a);
	disc(cr, x0 + 0.70 * w * s, y0 + 0.16 * h * s, 3.2, c, a);
}

static void d_tech(cairo_t *cr, int role, double w, double h)
{
	cairo_rectangle(cr, 0, 0, w, h);
	lin3(cr, 0, 0, w, h, 0x0a0f1f, 0x0b1430, 0x0a0f1f);
	int cover = role == DESIGN_COVER;
	double step = w * 0.035;
	for (double y = step / 2; y < h; y += step)
		for (double x = step / 2; x < w; x += step) disc(cr, x, y, 0.9, 0x334155, cover ? 0.9 : 0.55);
	if (cover) {
		glow(cr, w * 0.80, h * 0.45, h * 0.55, 0x0ea5e9, 0.22);
		circuit(cr, w, h, w * 0.58, h * 0.20, 0.55, 0x22d3ee, 0.95);
		circuit(cr, w, h, w * 0.66, h * 0.62, 0.45, 0xe879f9, 0.9);
		circuit(cr, w, h, w * 0.54, h * 0.80, 0.60, 0x22d3ee, 0.6);
		box(cr, w * 0.07, h * 0.30, w * 0.006, h * 0.30, 0x22d3ee, 1);
	} else {
		circuit(cr, w, h, w * 0.80, h * 0.06, 0.25, 0x22d3ee, 0.8);
		box(cr, w * 0.06, h * 0.205, w * 0.06, 2.5, 0x22d3ee, 1);
		box(cr, w * 0.12, h * 0.205, w * 0.03, 2.5, 0xe879f9, 1);
	}
}

static void dawn_grad(cairo_t *cr, double x0, double y0, double x1, double y1)
{
	cairo_pattern_t *p = cairo_pattern_create_linear(x0, y0, x1, y1);
	stop(p, 0, 0xff9a8b, 1);
	stop(p, 0.5, 0xff6a88, 1);
	stop(p, 1, 0xa18cd1, 1);
	cairo_set_source(cr, p);
	cairo_fill(cr);
	cairo_pattern_destroy(p);
}

static void d_dawn(cairo_t *cr, int role, double w, double h)
{
	if (role == DESIGN_COVER) {
		cairo_rectangle(cr, 0, 0, w, h);
		dawn_grad(cr, 0, 0, w, h);
		glow(cr, w * 0.20, h * 0.15, h * 0.55, 0xfad0c4, 0.55);
		for (int i = 0; i < 3; i++) {
			cairo_new_path(cr);
			double y = h * (0.62 + i * 0.09);
			cairo_move_to(cr, 0, y);
			cairo_curve_to(cr, w * 0.30, y - h * 0.18, w * 0.62, y + h * 0.14, w, y - h * 0.08);
			cairo_line_to(cr, w, h);
			cairo_line_to(cr, 0, h);
			cairo_close_path(cr);
			rgba(cr, 0xffffff, 0.08 + 0.04 * i);
			cairo_fill(cr);
		}
		box(cr, w * 0.46, h * 0.545, w * 0.08, 2.5, 0xffffff, 0.9);
	} else {
		fill_all(cr, 0xffffff, w, h);
		cairo_rectangle(cr, 0, 0, w * 0.018, h);
		dawn_grad(cr, 0, 0, 0, h);
		cairo_rectangle(cr, w * 0.06, h * 0.205, w * 0.10, h * 0.008);
		dawn_grad(cr, w * 0.06, 0, w * 0.16, 0);
		glow(cr, w * 0.97, h * 0.05, h * 0.25, 0xffd1dc, 0.7);
	}
}

/* ---- 主題清單 ---- */

#define COVER_L(ty, sy) { 0.10, ty, 0.80, 0.20 }, { 0.10, sy, 0.80, 0.11 }
#define CONTENT_STD { 0.06, 0.06, 0.88, 0.14 }, { 0.06, 0.26, 0.88, 0.64 }

const SlideDesign slide_designs[N_SLIDE_DESIGNS] = {
	{ "minimal", N_("簡約白"), SANS, SANS, 0x111827, 0x6b7280, 0x111827, 0x374151, 0x2563eb, SALIGN_LEFT, SALIGN_LEFT, 48, 22, 32, 20,
	  { 0.10, 0.33, 0.70, 0.20 }, { 0.10, 0.55, 0.70, 0.11 }, CONTENT_STD, d_minimal },
	{ "classic", N_("經典藍"), SANS, SANS, 0xffffff, 0xbfdbfe, 0x0b2a5b, 0x1f2937, 0x1d4ed8, SALIGN_LEFT, SALIGN_LEFT, 48, 22, 32, 20,
	  { 0.08, 0.34, 0.62, 0.20 }, { 0.08, 0.56, 0.62, 0.11 }, CONTENT_STD, d_classic },
	{ "night", N_("暗夜"), SANS, SANS, 0xffffff, 0x94a3b8, 0xffffff, 0xcbd5e1, 0x6366f1, SALIGN_CENTER, SALIGN_LEFT, 50, 22, 32, 20,
	  { 0.10, 0.33, 0.80, 0.20 }, { 0.12, 0.58, 0.76, 0.11 }, CONTENT_STD, d_night },
	{ "vibrant", N_("活力橘"), SANS, SANS, 0x431407, 0x9a3412, 0xc2410c, 0x431407, 0xf97316, SALIGN_LEFT, SALIGN_LEFT, 46, 22, 32, 20,
	  { 0.07, 0.32, 0.52, 0.24 }, { 0.07, 0.58, 0.50, 0.11 }, { 0.06, 0.06, 0.78, 0.14 }, { 0.06, 0.26, 0.86, 0.62 }, d_vibrant },
	{ "forest", N_("森綠"), SERIF, SANS, 0x1f3d22, 0x4b6b4e, 0x2f5d34, 0x33402f, 0x4f7f48, SALIGN_CENTER, SALIGN_LEFT, 46, 22, 32, 20,
	  { 0.10, 0.20, 0.80, 0.20 }, { 0.14, 0.42, 0.72, 0.11 }, { 0.06, 0.06, 0.88, 0.14 }, { 0.06, 0.26, 0.88, 0.60 }, d_forest },
	{ "pastel", N_("柔粉"), SANS, SANS, 0x9d174d, 0xa8577e, 0x9d174d, 0x4a3b42, 0xec4899, SALIGN_CENTER, SALIGN_LEFT, 48, 22, 32, 20,
	  { 0.14, 0.35, 0.72, 0.20 }, { 0.16, 0.57, 0.68, 0.11 }, { 0.06, 0.06, 0.80, 0.14 }, { 0.06, 0.26, 0.88, 0.62 }, d_pastel },
	{ "purple", N_("深紫"), SANS, SANS, 0xffffff, 0xf5d0fe, 0xffffff, 0x2e1065, 0x7e22ce, SALIGN_CENTER, SALIGN_LEFT, 50, 22, 30, 20,
	  { 0.10, 0.33, 0.80, 0.20 }, { 0.12, 0.58, 0.76, 0.11 }, { 0.06, 0.04, 0.62, 0.13 }, { 0.06, 0.27, 0.88, 0.63 }, d_purple },
	{ "business", N_("商務灰"), SERIF, SANS, 0x111827, 0x4b5563, 0x111827, 0x374151, 0xf59e0b, SALIGN_LEFT, SALIGN_LEFT, 42, 20, 30, 20,
	  { 0.42, 0.30, 0.52, 0.26 }, { 0.42, 0.58, 0.52, 0.11 }, { 0.07, 0.06, 0.86, 0.14 }, { 0.07, 0.26, 0.86, 0.62 }, d_business },
	{ "ocean", N_("海洋"), SANS, SANS, 0x075985, 0x0e7490, 0x075985, 0x1e3a4c, 0x0284c7, SALIGN_CENTER, SALIGN_LEFT, 48, 22, 32, 20,
	  { 0.10, 0.20, 0.80, 0.20 }, { 0.14, 0.42, 0.72, 0.11 }, { 0.06, 0.06, 0.88, 0.14 }, { 0.06, 0.26, 0.88, 0.60 }, d_ocean },
	{ "geometric", N_("幾何"), SANS, SANS, 0x111827, 0x374151, 0x1e3a8a, 0x1f2937, 0xe4572e, SALIGN_LEFT, SALIGN_LEFT, 46, 22, 32, 20,
	  { 0.07, 0.31, 0.46, 0.25 }, { 0.07, 0.58, 0.44, 0.11 }, { 0.06, 0.06, 0.76, 0.14 }, { 0.06, 0.26, 0.86, 0.62 }, d_geometric },
	{ "tech", N_("科技"), SANS, SANS, 0xffffff, 0x7dd3fc, 0xffffff, 0xcbd5e1, 0x22d3ee, SALIGN_LEFT, SALIGN_LEFT, 46, 22, 32, 20,
	  { 0.10, 0.30, 0.48, 0.22 }, { 0.10, 0.54, 0.46, 0.11 }, { 0.06, 0.06, 0.72, 0.14 }, { 0.06, 0.26, 0.88, 0.64 }, d_tech },
	{ "dawn", N_("晨曦"), SANS, SANS, 0xffffff, 0xfff1f2, 0xbe123c, 0x3f3f46, 0xff6a88, SALIGN_CENTER, SALIGN_LEFT, 50, 22, 32, 20,
	  { 0.10, 0.33, 0.80, 0.20 }, { 0.12, 0.58, 0.76, 0.11 }, CONTENT_STD, d_dawn },
};
const int n_slide_designs = sizeof slide_designs / sizeof slide_designs[0];

/* 沒有主題：0.34 起原本的版面（白底黑字、標題置中） */
const SlideDesign design_plain = {
	"", "", "", "", 0x000000, 0x555555, 0x000000, 0x000000, 0x4a90d9, SALIGN_CENTER, SALIGN_LEFT, 40, 22, 32, 20,
	{ 0.10, 0.35, 0.80, 0.18 }, { 0.15, 0.56, 0.70, 0.12 }, { 0.06, 0.05, 0.88, 0.15 }, { 0.06, 0.24, 0.88, 0.68 }, NULL,
};

const SlideDesign *design_find(const char *id)
{
	if (!id || !id[0]) return NULL;
	for (int i = 0; i < n_slide_designs; i++) if (!strcmp(slide_designs[i].id, id)) return &slide_designs[i];
	return NULL;
}

int design_index(const char *id)
{
	const SlideDesign *d = design_find(id);
	return d ? (int)(d - slide_designs) : -1;
}

const SlideDesign *design_of(const Slide *s)
{
	const SlideDesign *d = design_find(s->design);
	return d ? d : &design_plain;
}

void design_paint(cairo_t *cr, const SlideDesign *d, int role, double page_w, double page_h, double x, double y, double w, double h)
{
	cairo_save(cr);
	cairo_rectangle(cr, x, y, w, h);
	cairo_clip(cr);
	if (!d || !d->draw) {
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_paint(cr);
	} else {
		cairo_translate(cr, x, y);
		cairo_scale(cr, w / page_w, h / page_h);
		cairo_new_path(cr);
		d->draw(cr, role, page_w, page_h);
	}
	cairo_restore(cr);
}

void design_draw_bg(cairo_t *cr, const Slide *s, double page_w, double page_h, double x, double y, double w, double h)
{
	if (s->bg_color != SCOLOR_NONE) {
		rgb(cr, s->bg_color);
		cairo_rectangle(cr, x, y, w, h);
		cairo_fill(cr);
		return;
	}
	design_paint(cr, design_find(s->design), s->design_role, page_w, page_h, x, y, w, h);
}

/* ---- 套用主題 ---- */

void design_style_text(Shape *sh, const SlideDesign *d, int cover, double page_w, double page_h, int move, const DBox *box)
{
	if (sh->kind != SHAPE_TEXT) return;
	int title = sh->role == ROLE_TITLE, sub = sh->role == ROLE_SUBTITLE;
	snprintf(sh->style.font, sizeof sh->style.font, "%s", title ? d->title_font : d->body_font);
	if (title) sh->style.color = cover ? d->cover_title : d->title;
	else if (cover) sh->style.color = d->cover_sub;
	else sh->style.color = d->body;
	if (!move) return;
	const DBox *b = box;
	if (!b) b = title ? (cover ? &d->cover_title_box : &d->title_box) : sub || cover ? &d->cover_sub_box : &d->body_box;
	sh->x = b->x * page_w; sh->y = b->y * page_h; sh->w = b->w * page_w; sh->h = b->h * page_h;
	sh->style.bold = title;
	sh->style.italic = 0;
	sh->style.size = title ? (cover ? d->cover_title_size : d->title_size) : sub || cover ? d->cover_sub_size : d->body_size;
	sh->style.align = cover ? d->cover_align : title ? d->title_align : SALIGN_LEFT;
}

/* 這張投影片哪個文字方塊是標題：有記角色就用；沒有就找最大的粗體字（再沒有就最上面、28 點以上的） */
static int find_title(const Slide *s)
{
	int best = -1;
	double best_size = -1;
	for (int j = 0; j < s->nshape; j++) if (s->shape[j].kind == SHAPE_TEXT && s->shape[j].role == ROLE_TITLE) return j;
	for (int j = 0; j < s->nshape; j++) {
		const Shape *sh = &s->shape[j];
		if (sh->kind == SHAPE_TEXT && sh->style.bold && sh->style.size > best_size) { best_size = sh->style.size; best = j; }
	}
	if (best >= 0) return best;
	double top = 1e9;
	for (int j = 0; j < s->nshape; j++) {
		const Shape *sh = &s->shape[j];
		if (sh->kind == SHAPE_TEXT && sh->style.size >= 28 && sh->y < top) { top = sh->y; best = j; }
	}
	return best;
}

static int is_old_accent(unsigned c)
{
	if (c == design_plain.accent) return 1;
	for (int i = 0; i < n_slide_designs; i++) if (slide_designs[i].accent == c) return 1;
	return 0;
}

static void apply_one(Presentation *p, int si, const SlideDesign *d)
{
	Slide *s = &p->slide[si];
	const SlideDesign *dd = d ? d : &design_plain;
	int title = find_title(s);
	int ntext = 0, nother = 0, nbody_role = 0;
	for (int j = 0; j < s->nshape; j++) {
		if (s->shape[j].kind == SHAPE_TEXT) { ntext++; if (s->shape[j].role == ROLE_BODY) nbody_role++; }
		else nother++;
	}
	/* 標題投影片還是內容投影片：已經套過主題的照舊；第一次套就看標題的位置（在畫面中間的是封面） */
	int cover;
	if (s->design[0]) cover = s->design_role == DESIGN_COVER;
	else {
		int has_sub = 0;
		for (int j = 0; j < s->nshape; j++) if (s->shape[j].kind == SHAPE_TEXT && s->shape[j].role == ROLE_SUBTITLE) has_sub = 1;
		double cy = title >= 0 ? s->shape[title].y + s->shape[title].h / 2 : 0;
		cover = has_sub || (title >= 0 && ntext <= 2 && nother == 0 && (cy > p->page_h * 0.28 || si == 0));
	}
	snprintf(s->design, sizeof s->design, "%s", d ? d->id : "");
	s->design_role = cover ? DESIGN_COVER : DESIGN_CONTENT;
	s->bg_color = SCOLOR_NONE;

	/* 角色：標題；封面上另一個文字方塊是副標題；內容頁只有一個文字方塊時是內文（兩欄版面兩個都是內文） */
	for (int j = 0; j < s->nshape; j++) {
		Shape *sh = &s->shape[j];
		if (sh->kind != SHAPE_TEXT) continue;
		if (j == title) sh->role = ROLE_TITLE;
		else if (sh->role == ROLE_TITLE) sh->role = ROLE_NONE;
		else if (sh->role == ROLE_NONE && title >= 0 && ntext == 2) sh->role = cover ? ROLE_SUBTITLE : ROLE_BODY;
	}
	/* 只有文字方塊（沒有圖片、圖形）的投影片才搬位置；有自己排過的圖文就只換字型和顏色 */
	int simple = nother == 0 && ntext <= 3;
	int col = 0;
	for (int j = 0; j < s->nshape; j++) {
		Shape *sh = &s->shape[j];
		if (sh->kind != SHAPE_TEXT) {
			if ((sh->kind == SHAPE_RECT || sh->kind == SHAPE_OVAL) && is_old_accent(sh->fill_color)) sh->fill_color = dd->accent;
			continue;
		}
		int move = simple && sh->role != ROLE_NONE;
		if (move && !cover && sh->role == ROLE_BODY && nbody_role == 2) {
			DBox b = dd->body_box;
			b.w = (b.w - 0.04) / 2;
			b.x += col++ * (b.w + 0.04);
			design_style_text(sh, dd, cover, p->page_w, p->page_h, 1, &b);
		} else design_style_text(sh, dd, cover, p->page_w, p->page_h, move, NULL);
	}
}

void design_apply(Presentation *p, int slide, const SlideDesign *d)
{
	for (int i = 0; i < p->nslide; i++) if (slide < 0 || i == slide) apply_one(p, i, d);
}

/* ---- 存檔／讀檔 ---- */

typedef struct { unsigned char *d; size_t n, cap; } Buf;
static cairo_status_t buf_write(void *cl, const unsigned char *data, unsigned int len)
{
	Buf *b = cl;
	if (b->n + len > b->cap) { b->cap = (b->n + len) * 2; b->d = realloc(b->d, b->cap); }
	memcpy(b->d + b->n, data, len);
	b->n += len;
	return CAIRO_STATUS_SUCCESS;
}

static unsigned char *render_png(const SlideDesign *d, int role, double pw, double ph, size_t *len, int *px_w, int *px_h)
{
	/* 1920 像素寬：投影機、大螢幕上也清楚 */
	int W = 1920, H = (int)(1920 * ph / pw + 0.5);
	cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, W, H);
	cairo_t *cr = cairo_create(sf);
	design_paint(cr, d, role, pw, ph, 0, 0, W, H);
	cairo_destroy(cr);
	Buf b = { 0 };
	cairo_surface_write_to_png_stream(sf, buf_write, &b);
	cairo_surface_destroy(sf);
	*len = b.n; *px_w = W; *px_h = H;
	return b.d;
}

Presentation *design_export(const Presentation *p)
{
	Presentation *x = pres_clone(p);
	struct { const SlideDesign *d; int role; unsigned char *png; size_t len; int w, h; } cache[2 * 64];
	int nc = 0;
	for (int i = 0; i < x->nslide; i++) {
		Slide *s = &x->slide[i];
		const SlideDesign *d = design_find(s->design);
		if (!d || s->bg_color != SCOLOR_NONE) continue;
		int k;
		for (k = 0; k < nc; k++) if (cache[k].d == d && cache[k].role == s->design_role) break;
		if (k == nc) {
			if (nc == (int)(sizeof cache / sizeof cache[0])) continue;
			cache[k].d = d; cache[k].role = s->design_role;
			cache[k].png = render_png(d, s->design_role, x->page_w, x->page_h, &cache[k].len, &cache[k].w, &cache[k].h);
			nc++;
		}
		if (!cache[k].png) continue;
		/* 加在最後再移到最底層 */
		Shape *sh = slide_add_shape(s, SHAPE_IMAGE);
		sh->x = 0; sh->y = 0; sh->w = x->page_w; sh->h = x->page_h;
		sh->img_data = malloc(cache[k].len);
		memcpy(sh->img_data, cache[k].png, cache[k].len);
		sh->img_len = cache[k].len;
		sh->img_is_png = 1;
		sh->img_pw = cache[k].w; sh->img_ph = cache[k].h;
		snprintf(sh->tag, sizeof sh->tag, "pomelo-design:%s:%d", d->id, s->design_role);
		Shape tmp = s->shape[s->nshape - 1];
		memmove(&s->shape[1], &s->shape[0], (size_t)(s->nshape - 1) * sizeof(Shape));
		s->shape[0] = tmp;
	}
	for (int k = 0; k < nc; k++) free(cache[k].png);
	return x;
}

static int prefix(const char *s, const char *p) { return !strncasecmp(s, p, strlen(p)); }

void design_import(Presentation *p)
{
	for (int i = 0; i < p->nslide; i++) {
		Slide *s = &p->slide[i];
		for (int j = 0; j < s->nshape; j++) {
			Shape *sh = &s->shape[j];
			if (sh->kind == SHAPE_IMAGE && !strncmp(sh->tag, "pomelo-design:", 14)) {
				char id[24] = "";
				int role = 0;
				const char *a = sh->tag + 14, *c = strchr(a, ':');
				size_t n = c ? (size_t)(c - a) : strlen(a);
				if (n < sizeof id) { memcpy(id, a, n); id[n] = 0; }
				if (c) role = atoi(c + 1);
				if (design_find(id)) {
					snprintf(s->design, sizeof s->design, "%s", id);
					s->design_role = role == DESIGN_COVER ? DESIGN_COVER : DESIGN_CONTENT;
					slide_delete_shape(s, j--);
					continue;
				}
			}
			if (sh->kind != SHAPE_TEXT || sh->role != ROLE_NONE || !sh->tag[0]) continue;
			/* 我們寫的名稱（Title／Subtitle／Content），也認得 PowerPoint、LibreOffice 的版面配置區 */
			if (prefix(sh->tag, "Subtitle") || prefix(sh->tag, "subTitle")) sh->role = ROLE_SUBTITLE;
			else if (prefix(sh->tag, "Title") || prefix(sh->tag, "ctrTitle")) sh->role = ROLE_TITLE;
			else if (prefix(sh->tag, "Content") || prefix(sh->tag, "Text Placeholder") || prefix(sh->tag, "body") || prefix(sh->tag, "outline")) sh->role = ROLE_BODY;
		}
	}
}
