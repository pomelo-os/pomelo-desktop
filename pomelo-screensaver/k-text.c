/* SPDX-License-Identifier: GPL-3.0-or-later */
/* k-text.c — 文字訊息（預設「Pomelo」）：漸層文字加柔光，漂浮或固定（固定也會每隔一陣子微微挪動，避免燒屏）；
 * 另含純黑畫面。 */
#include "saver.h"
#include <math.h>
#include <pomelo.h>
#include <stdlib.h>
#include <string.h>

typedef struct { SvConf c; unsigned seed; cairo_surface_t *bg; } Text;

static void *create(const SvConf *c, int w, int h, unsigned seed) { (void)w; (void)h; Text *t = calloc(1, sizeof *t); if (t) { t->c = *c; t->seed = seed; } return t; }

static int draw(void *st, cairo_t *cr, int w, int h, double t)
{
	Text *k = st;
	if (!k->bg) {   /* 背景只畫一次 */
		k->bg = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
		cairo_t *b = cairo_create(k->bg);
		cairo_pattern_t *bg = cairo_pattern_create_linear(0, 0, w, h);
		cairo_pattern_add_color_stop_rgb(bg, 0, 0.075, 0.035, 0.12);
		cairo_pattern_add_color_stop_rgb(bg, 1, 0.02, 0.04, 0.10);
		cairo_set_source(b, bg);
		cairo_paint(b);
		cairo_pattern_destroy(bg);
		cairo_destroy(b);
	}
	cairo_set_source_surface(cr, k->bg, 0, 0);
	cairo_paint(cr);

	/* 把輸入的 \n（兩個字元）也當換行；最多三行 */
	char buf[220], *lines[3] = { NULL }, *p;
	snprintf(buf, sizeof buf, "%s", k->c.text);
	int nl = 0;
	for (p = buf; *p && nl < 3;) {
		lines[nl++] = p;
		char *e = p;
		while (*e && *e != '\n' && !(e[0] == '\\' && e[1] == 'n')) e++;
		if (!*e) break;
		if (*e == '\n') { *e = 0; p = e + 1; } else { *e = 0; p = e + 2; }
	}
	if (!nl) { lines[0] = buf; nl = 1; }
	double size = MIN(h * 0.17, w * 0.13);
	double maxw = 0;
	cairo_text_extents_t ex[3];
	for (int tries = 0; tries < 12; tries++) {
		maxw = 0;
		pm_font(cr, size, 1);
		for (int i = 0; i < nl; i++) { cairo_text_extents(cr, lines[i], &ex[i]); if (ex[i].x_advance > maxw) maxw = ex[i].x_advance; }
		if (maxw <= w * 0.82) break;
		size *= 0.85;
	}
	double lh = size * 1.25, bw = maxw + size * 0.4, bh = lh * nl + size * 0.3;
	double bx, by;
	if (k->c.text_float) {
		double m = MIN(w, h) * 0.04;
		sv_drift(t, (int)(w - 2 * m), (int)(h - 2 * m), (int)bw, (int)bh, k->seed, &bx, &by);
		bx += m; by += m;
	}
	else {
		double dx, dy;   /* 固定：中央，每 20 秒在 ±2% 的範圍裡換一個位置 */
		sv_drift(floor(t / 20.0) * 20.0, w, h, (int)(w * 0.96), (int)(h * 0.96), k->seed, &dx, &dy);
		bx = (w - bw) / 2 + (dx / (w * 0.04) - 0.5) * w * 0.04;
		by = (h - bh) / 2 + (dy / (h * 0.04) - 0.5) * h * 0.04;
	}
	if (k->c.still) { bx = (w - bw) / 2; by = (h - bh) / 2; }
	double breath = 0.85 + 0.15 * sin(t * 0.7);
	{   /* 文字後面一團柔和的暖光 */
		double gx = bx + bw / 2, gy = by + bh / 2, gr = bw * 0.62;
		cairo_pattern_t *gl = cairo_pattern_create_radial(gx, gy, 0, gx, gy, gr);
		cairo_pattern_add_color_stop_rgba(gl, 0, 1.0, 0.55, 0.55, 0.16 * breath);
		cairo_pattern_add_color_stop_rgba(gl, 1, 0.6, 0.4, 1.0, 0);
		cairo_save(cr);
		cairo_translate(cr, 0, gy);
		cairo_scale(cr, 1, MAX(0.3, bh / bw * 1.6));
		cairo_translate(cr, 0, -gy);
		cairo_set_source(cr, gl);
		cairo_rectangle(cr, gx - gr, gy - gr / MAX(0.3, bh / bw * 1.6), gr * 2, gr * 2 / MAX(0.3, bh / bw * 1.6));
		cairo_fill(cr);
		cairo_restore(cr);
		cairo_pattern_destroy(gl);
	}
	for (int i = 0; i < nl; i++) {
		double x = bx + (bw - ex[i].x_advance) / 2, y = by + size * 0.15 + lh * (i + 0.8);
		pm_font(cr, size, 1);
		cairo_save(cr);
		cairo_move_to(cr, x, y);
		cairo_text_path(cr, lines[i]);
		cairo_pattern_t *g = cairo_pattern_create_linear(x, y - size, x + ex[i].x_advance, y);
		cairo_pattern_add_color_stop_rgb(g, 0, 1.0, 0.80, 0.30);
		cairo_pattern_add_color_stop_rgb(g, 0.5, 1.0, 0.52, 0.64);
		cairo_pattern_add_color_stop_rgb(g, 1, 0.65, 0.55, 1.0);
		cairo_set_source(cr, g);
		cairo_fill(cr);
		cairo_pattern_destroy(g);
		cairo_restore(cr);
	}
	return k->c.text_float ? 500 : 20000;
}

static void destroy(void *st) { Text *k = st; if (k && k->bg) cairo_surface_destroy(k->bg); free(k); }
const SvKind sv_k_text = { "text", N_("文字訊息"), N_("一句你想說的話，漂浮在夜空裡"), 2, create, draw, destroy };

/* ---- 純黑（省電）：畫一次就不再重畫 ---- */
static void *bcreate(const SvConf *c, int w, int h, unsigned seed) { (void)c; (void)w; (void)h; (void)seed; return calloc(1, sizeof(Text)); }   /* 與 destroy 共用，要跟 Text 一樣大（否則 destroy 會讀到範圍外的 bg） */
static int bdraw(void *st, cairo_t *cr, int w, int h, double t) { (void)st; (void)w; (void)h; (void)t; cairo_set_source_rgb(cr, 0, 0, 0); cairo_paint(cr); return -1; }
const SvKind sv_k_black = { "black", N_("純黑"), N_("整個畫面全黑，最省電"), 0, bcreate, bdraw, destroy };
