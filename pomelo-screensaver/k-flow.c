/* SPDX-License-Identifier: GPL-3.0-or-later */
/* k-flow.c — 流動色彩：幾團柔和的色塊在深色底上慢慢飄動。
 * 在 1/8 大小的小畫布上畫（色塊本來就是模糊的），再用雙線性放大到全螢幕：不用 GPU，CPU 很低。 */
#include "saver.h"
#include <math.h>
#include <stdlib.h>

#define NB 7
typedef struct {
	int lw, lh;
	cairo_surface_t *small;
	double fx[NB], fy[NB], px[NB], py[NB], fr[NB], pr[NB];
	unsigned col[NB];
	unsigned seed;
} Flow;

static const unsigned cols[] = { 0xff8a3d, 0xff5e9c, 0x8a63ff, 0x2ec4e6, 0xffc857, 0x4f7cff, 0xff6f59, 0x36d6a5 };

static void *create(const SvConf *c, int w, int h, unsigned seed)
{
	(void)c;
	Flow *f = calloc(1, sizeof *f);
	if (!f) return NULL;
	f->lw = w / 8 > 48 ? w / 8 : 48;
	f->lh = h / 8 > 28 ? h / 8 : 28;
	f->seed = seed;
	f->small = cairo_image_surface_create(CAIRO_FORMAT_RGB24, f->lw, f->lh);
	SvRng r = { seed ? seed : 7 };
	for (int i = 0; i < NB; i++) {
		f->fx[i] = 0.011 + sv_randf(&r) * 0.018;   /* 週期 6～9 分鐘，很慢 */
		f->fy[i] = 0.009 + sv_randf(&r) * 0.018;
		f->px[i] = sv_randf(&r) * 6.283; f->py[i] = sv_randf(&r) * 6.283;
		f->fr[i] = 0.02 + sv_randf(&r) * 0.03; f->pr[i] = sv_randf(&r) * 6.283;
		f->col[i] = cols[(sv_rand(&r) + (unsigned)i * 3) % (sizeof cols / sizeof *cols)];
	}
	return f;
}

static int draw(void *st, cairo_t *cr, int w, int h, double t)
{
	Flow *f = st;
	cairo_t *c = cairo_create(f->small);
	int lw = f->lw, lh = f->lh;
	/* 底色：深靛藍，顏色隨時間微微偏移 */
	double sh = 0.5 + 0.5 * sin(t * 0.013);
	cairo_pattern_t *bg = cairo_pattern_create_linear(0, 0, lw, lh);
	cairo_pattern_add_color_stop_rgb(bg, 0, 0.07 + 0.03 * sh, 0.05, 0.17);
	cairo_pattern_add_color_stop_rgb(bg, 1, 0.03, 0.06 + 0.03 * (1 - sh), 0.15);
	cairo_set_source(c, bg);
	cairo_paint(c);
	cairo_pattern_destroy(bg);
	double big = lw > lh ? lw : lh;
	for (int i = 0; i < NB; i++) {
		double x = lw * (0.5 + 0.42 * sin(t * f->fx[i] * 6.283 + f->px[i]));
		double y = lh * (0.5 + 0.42 * cos(t * f->fy[i] * 6.283 + f->py[i]));
		double r = big * (0.34 + 0.12 * sin(t * f->fr[i] * 6.283 + f->pr[i]));
		double R = (f->col[i] >> 16 & 255) / 255.0, G = (f->col[i] >> 8 & 255) / 255.0, B = (f->col[i] & 255) / 255.0;
		cairo_pattern_t *g = cairo_pattern_create_radial(x, y, 0, x, y, r);
		cairo_pattern_add_color_stop_rgba(g, 0, R, G, B, 0.62);
		cairo_pattern_add_color_stop_rgba(g, 0.55, R, G, B, 0.22);
		cairo_pattern_add_color_stop_rgba(g, 1, R, G, B, 0);
		cairo_set_source(c, g);
		cairo_paint(c);
		cairo_pattern_destroy(g);
	}
	/* 邊緣壓暗 */
	cairo_pattern_t *v = cairo_pattern_create_radial(lw / 2.0, lh / 2.0, big * 0.25, lw / 2.0, lh / 2.0, big * 0.75);
	cairo_pattern_add_color_stop_rgba(v, 0, 0, 0, 0.05, 0);
	cairo_pattern_add_color_stop_rgba(v, 1, 0, 0, 0.05, 0.55);
	cairo_set_source(c, v);
	cairo_paint(c);
	cairo_pattern_destroy(v);
	cairo_destroy(c);
	cairo_surface_flush(f->small);
	cairo_save(cr);
	cairo_scale(cr, (double)w / lw, (double)h / lh);
	cairo_set_source_surface(cr, f->small, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
	cairo_paint(cr);
	cairo_restore(cr);
	return 0;
}

static void destroy(void *st) { Flow *f = st; if (f) { cairo_surface_destroy(f->small); free(f); } }

const SvKind sv_k_flow = { "flow", N_("流動色彩"), N_("柔和的色塊與光暈緩慢飄動"), 15, create, draw, destroy };
