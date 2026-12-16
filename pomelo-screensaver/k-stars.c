/* SPDX-License-Identifier: GPL-3.0-or-later */
/* k-stars.c — 星空：繞著天極慢慢轉的星星、閃爍、偶爾一顆流星；背景是預先畫好的夜空與淡淡的銀河 */
#include "saver.h"
#include <math.h>
#include <stdlib.h>

typedef struct { double r, a, size, bri, fq, ph; unsigned col; } Star;
typedef struct {
	int w, h, n;
	Star *s;
	cairo_surface_t *bg, *glow;
	double cx, cy;
	SvRng rng;
	double shoot_at, shoot_t0, sx, sy, sdx, sdy;
	double last_t;
} Stars;

static void make_bg(Stars *s)
{
	int w = s->w, h = s->h;
	s->bg = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
	cairo_t *c = cairo_create(s->bg);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, h);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.012, 0.020, 0.055);
	cairo_pattern_add_color_stop_rgb(g, 0.65, 0.020, 0.030, 0.085);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.045, 0.040, 0.095);
	cairo_set_source(c, g);
	cairo_paint(c);
	cairo_pattern_destroy(g);
	/* 銀河：沿一條斜線撒很多很淡的大光點（先畫在小圖上再放大，天然模糊） */
	int sw = 160, sh = MAX(1, 160 * h / w);
	cairo_surface_t *sm = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sw, sh);
	cairo_t *m = cairo_create(sm);
	SvRng r = { 99173 };
	for (int i = 0; i < 220; i++) {
		double u = sv_randf(&r);
		double x = sw * (-0.05 + 1.1 * u), y = sh * (0.85 - 0.7 * u) + (sv_randf(&r) - 0.5) * sh * 0.30 * (0.5 + sv_randf(&r));
		double rad = sw * (0.035 + 0.06 * sv_randf(&r));
		cairo_pattern_t *p = cairo_pattern_create_radial(x, y, 0, x, y, rad);
		double warm = sv_randf(&r);
		cairo_pattern_add_color_stop_rgba(p, 0, 0.55 + 0.25 * warm, 0.6, 0.85 - 0.2 * warm, 0.04);
		cairo_pattern_add_color_stop_rgba(p, 1, 0.4, 0.5, 0.9, 0);
		cairo_set_source(m, p);
		cairo_paint(m);
		cairo_pattern_destroy(p);
	}
	cairo_destroy(m);
	cairo_save(c);
	cairo_scale(c, (double)w / sw, (double)h / sh);
	cairo_set_source_surface(c, sm, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(c), CAIRO_FILTER_BILINEAR);
	cairo_paint(c);
	cairo_restore(c);
	cairo_surface_destroy(sm);
	/* 地平線方向微微泛光 */
	cairo_pattern_t *hz = cairo_pattern_create_linear(0, h * 0.8, 0, h);
	cairo_pattern_add_color_stop_rgba(hz, 0, 0.35, 0.25, 0.5, 0);
	cairo_pattern_add_color_stop_rgba(hz, 1, 0.35, 0.25, 0.5, 0.10);
	cairo_set_source(c, hz);
	cairo_paint(c);
	cairo_pattern_destroy(hz);
	cairo_destroy(c);
	/* 亮星的光暈 */
	s->glow = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 48, 48);
	cairo_t *gc = cairo_create(s->glow);
	cairo_pattern_t *p = cairo_pattern_create_radial(24, 24, 0, 24, 24, 24);
	cairo_pattern_add_color_stop_rgba(p, 0, 1, 1, 1, 0.55);
	cairo_pattern_add_color_stop_rgba(p, 0.25, 1, 1, 1, 0.14);
	cairo_pattern_add_color_stop_rgba(p, 1, 1, 1, 1, 0);
	cairo_set_source(gc, p);
	cairo_paint(gc);
	cairo_pattern_destroy(p);
	cairo_destroy(gc);
}

static void *create(const SvConf *c, int w, int h, unsigned seed)
{
	(void)c;
	Stars *s = calloc(1, sizeof *s);
	if (!s) return NULL;
	s->w = w; s->h = h;
	s->cx = w * 0.62; s->cy = -h * 0.15;   /* 天極在畫面外上方：星星大致往一個方向弧形移動 */
	s->rng.s = seed ? seed : 12345;
	double R = hypot(MAX(s->cx, w - s->cx), MAX(fabs(s->cy), h - s->cy));
	double area = M_PI * R * R * 0.5;
	s->n = (int)MIN(2600.0, MAX(300.0, (double)w * h / 2000.0 * (area / ((double)w * h)) * 0.9));
	s->s = calloc((size_t)s->n, sizeof *s->s);
	if (!s->s) { free(s); return NULL; }
	static const unsigned tint[] = { 0xffffff, 0xdbe8ff, 0xfff0d6, 0xffd9c2, 0xc9d9ff };
	for (int i = 0; i < s->n; i++) {
		Star *t = &s->s[i];
		t->r = R * sqrt(sv_randf(&s->rng));
		t->a = sv_randf(&s->rng) * 2 * M_PI;
		double b = sv_randf(&s->rng);
		t->bri = 0.25 + 0.75 * b * b;
		t->size = 0.6 + 1.7 * b * b * b;
		t->fq = 0.5 + 2.5 * sv_randf(&s->rng);
		t->ph = sv_randf(&s->rng) * 6.283;
		t->col = tint[sv_rand(&s->rng) % 5];
	}
	s->shoot_at = 6 + sv_randf(&s->rng) * 8;
	make_bg(s);
	return s;
}

static int draw(void *st, cairo_t *cr, int w, int h, double t)
{
	Stars *s = st;
	cairo_set_source_surface(cr, s->bg, 0, 0);
	cairo_paint(cr);
	double rot = t * 0.0035;   /* rad/s：約 30 分鐘轉 6 度，肉眼看得出在動 */
	for (int i = 0; i < s->n; i++) {
		Star *t0 = &s->s[i];
		double a = t0->a + rot;
		double x = s->cx + t0->r * cos(a), y = s->cy + t0->r * sin(a);
		if (x < -4 || y < -4 || x > w + 4 || y > h + 4) continue;
		double tw = 0.72 + 0.28 * sin(t * t0->fq + t0->ph);
		double al = t0->bri * tw;
		double R = (t0->col >> 16 & 255) / 255.0, G = (t0->col >> 8 & 255) / 255.0, B = (t0->col & 255) / 255.0;
		if (t0->size > 1.45) {
			double k = t0->size * 5.5;
			cairo_save(cr);
			cairo_translate(cr, x - k / 2, y - k / 2);
			cairo_scale(cr, k / 48, k / 48);
			cairo_set_source_surface(cr, s->glow, 0, 0);
			cairo_paint_with_alpha(cr, al);
			cairo_restore(cr);
		}
		cairo_set_source_rgba(cr, R, G, B, al);
		if (t0->size < 0.9) cairo_rectangle(cr, floor(x), floor(y), 1, 1);
		else cairo_arc(cr, x, y, t0->size * 0.75, 0, 2 * M_PI);
		cairo_fill(cr);
	}
	/* 流星 */
	if (t >= s->shoot_at && s->shoot_t0 == 0) {
		s->shoot_t0 = t;
		s->sx = w * (0.2 + 0.6 * sv_randf(&s->rng)); s->sy = h * (0.05 + 0.3 * sv_randf(&s->rng));
		double ang = 0.35 + 0.35 * sv_randf(&s->rng);
		s->sdx = cos(ang) * (sv_rand(&s->rng) & 1 ? 1 : -1); s->sdy = sin(ang);
	}
	if (s->shoot_t0 > 0) {
		double u = (t - s->shoot_t0) / 1.1;
		if (u >= 1) { s->shoot_t0 = 0; s->shoot_at = t + 12 + sv_randf(&s->rng) * 18; }
		else {
			double len = w * 0.14, hx = s->sx + s->sdx * w * 0.35 * u, hy = s->sy + s->sdy * w * 0.35 * u;
			double al = sin(u * M_PI);
			cairo_pattern_t *g = cairo_pattern_create_linear(hx, hy, hx - s->sdx * len, hy - s->sdy * len);
			cairo_pattern_add_color_stop_rgba(g, 0, 1, 1, 1, 0.9 * al);
			cairo_pattern_add_color_stop_rgba(g, 1, 0.7, 0.8, 1, 0);
			cairo_set_source(cr, g);
			cairo_set_line_width(cr, 1.6);
			cairo_move_to(cr, hx, hy);
			cairo_line_to(cr, hx - s->sdx * len, hy - s->sdy * len);
			cairo_stroke(cr);
			cairo_pattern_destroy(g);
		}
	}
	return 0;
}

static void destroy(void *st)
{
	Stars *s = st;
	if (!s) return;
	cairo_surface_destroy(s->bg); cairo_surface_destroy(s->glow);
	free(s->s); free(s);
}

const SvKind sv_k_stars = { "stars", N_("星空"), N_("緩緩轉動、閃爍的星星，偶爾劃過流星"), 15, create, draw, destroy };
