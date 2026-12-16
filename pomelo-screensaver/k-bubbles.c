/* SPDX-License-Identifier: GPL-3.0-or-later */
/* k-bubbles.c — 氣泡：深海藍綠的背景，大大小小的氣泡左右搖擺慢慢升起 */
#include "saver.h"
#include <math.h>
#include <stdlib.h>

#define NBUB 34
typedef struct { double x, y, r, vy, amp, fq, ph; } Bub;
typedef struct {
	int w, h;
	Bub b[NBUB];
	cairo_surface_t *bg, *sprite;
	SvRng rng;
	double last;
} Bubbles;

static void reset(Bubbles *s, Bub *b, int init)
{
	double k = sv_randf(&s->rng);
	b->r = (6 + 54 * k * k) * s->h / 1080.0 + 3;
	b->x = sv_randf(&s->rng) * s->w;
	b->y = init ? sv_randf(&s->rng) * (s->h + 200) - 100 : s->h + b->r + sv_randf(&s->rng) * 120;
	b->vy = (18 + 70 * sqrt(k)) * s->h / 1080.0;   /* 大的升得快 */
	b->amp = 6 + 26 * sv_randf(&s->rng);
	b->fq = 0.25 + 0.6 * sv_randf(&s->rng);
	b->ph = sv_randf(&s->rng) * 6.283;
}

static void *create(const SvConf *c, int w, int h, unsigned seed)
{
	(void)c;
	Bubbles *s = calloc(1, sizeof *s);
	if (!s) return NULL;
	s->w = w; s->h = h; s->rng.s = seed ? seed : 4242;
	for (int i = 0; i < NBUB; i++) reset(s, &s->b[i], 1);
	/* 背景：由上而下 青藍→深藍，斜斜的幾道光 */
	s->bg = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
	cairo_t *cr = cairo_create(s->bg);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, h);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.04, 0.34, 0.45);
	cairo_pattern_add_color_stop_rgb(g, 0.55, 0.02, 0.17, 0.30);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.005, 0.05, 0.13);
	cairo_set_source(cr, g);
	cairo_paint(cr);
	cairo_pattern_destroy(g);
	{   /* 光束：先畫在小圖上再放大，邊緣自然柔和 */
		int bw_ = 120, bh_ = MAX(1, 120 * h / w);
		cairo_surface_t *sm = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, bw_, bh_);
		cairo_t *m = cairo_create(sm);
		for (int i = 0; i < 5; i++) {
			double x0 = bw_ * (0.08 + 0.21 * i + 0.04 * sin(i * 3.1)), wd = bw_ * (0.035 + 0.03 * ((i * 7) % 3));
			cairo_pattern_t *p = cairo_pattern_create_linear(0, 0, 0, bh_ * 0.95);
			cairo_pattern_add_color_stop_rgba(p, 0, 0.7, 0.95, 1, 0.10);
			cairo_pattern_add_color_stop_rgba(p, 1, 0.7, 0.95, 1, 0);
			cairo_set_source(m, p);
			cairo_move_to(m, x0, 0); cairo_line_to(m, x0 + wd, 0);
			cairo_line_to(m, x0 + wd - bw_ * 0.20, bh_); cairo_line_to(m, x0 - bw_ * 0.22, bh_);
			cairo_close_path(m);
			cairo_fill(m);
			cairo_pattern_destroy(p);
		}
		cairo_destroy(m);
		cairo_save(cr);
		cairo_scale(cr, (double)w / bw_, (double)h / bh_);
		cairo_set_source_surface(cr, sm, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
		cairo_paint(cr);
		cairo_restore(cr);
		cairo_surface_destroy(sm);
	}
	cairo_destroy(cr);
	/* 氣泡的圖：透明的中心、亮的邊、左上一小塊高光 */
	int S = 192;
	s->sprite = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, S, S);
	cairo_t *c2 = cairo_create(s->sprite);
	double m = S / 2.0;
	cairo_pattern_t *p = cairo_pattern_create_radial(m, m, m * 0.55, m, m, m * 0.98);
	cairo_pattern_add_color_stop_rgba(p, 0, 0.75, 0.95, 1, 0.02);
	cairo_pattern_add_color_stop_rgba(p, 0.8, 0.8, 0.97, 1, 0.16);
	cairo_pattern_add_color_stop_rgba(p, 1, 0.9, 1, 1, 0.55);
	cairo_set_source(c2, p);
	cairo_arc(c2, m, m, m * 0.98, 0, 2 * M_PI);
	cairo_fill(c2);
	cairo_pattern_destroy(p);
	cairo_set_source_rgba(c2, 1, 1, 1, 0.8);
	cairo_set_line_width(c2, 1.6);
	cairo_arc(c2, m, m, m * 0.96, 0, 2 * M_PI);
	cairo_stroke(c2);
	cairo_save(c2);
	cairo_translate(c2, m * 0.62, m * 0.58);
	cairo_rotate(c2, -0.7);
	cairo_scale(c2, 1, 0.5);
	cairo_arc(c2, 0, 0, m * 0.25, 0, 2 * M_PI);
	cairo_restore(c2);
	cairo_set_source_rgba(c2, 1, 1, 1, 0.7);
	cairo_fill(c2);
	cairo_destroy(c2);
	return s;
}

static int draw(void *st, cairo_t *cr, int w, int h, double t)
{
	Bubbles *s = st;
	double dt = s->last > 0 && t > s->last ? MIN(t - s->last, 0.25) : 0.066;
	s->last = t;
	cairo_set_source_surface(cr, s->bg, 0, 0);
	cairo_paint(cr);
	for (int i = 0; i < NBUB; i++) {
		Bub *b = &s->b[i];
		b->y -= b->vy * dt;
		if (b->y < -b->r * 2) reset(s, b, 0);
		double x = b->x + b->amp * sin(t * b->fq + b->ph);
		double d = b->r * 2, al = 0.35 + 0.65 * MIN(1.0, b->r / 40.0);
		/* 接近水面時淡出 */
		if (b->y < h * 0.15) al *= MAX(0.0, b->y / (h * 0.15));
		cairo_save(cr);
		cairo_translate(cr, x - b->r, b->y - b->r);
		cairo_scale(cr, d / 192.0, d / 192.0);
		cairo_set_source_surface(cr, s->sprite, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
		cairo_paint_with_alpha(cr, al);
		cairo_restore(cr);
	}
	(void)w;
	return 0;
}

static void destroy(void *st) { Bubbles *s = st; if (s) { cairo_surface_destroy(s->bg); cairo_surface_destroy(s->sprite); free(s); } }

const SvKind sv_k_bubbles = { "bubbles", N_("氣泡"), N_("透明的氣泡在深藍色的水裡慢慢升起"), 20, create, draw, destroy };
