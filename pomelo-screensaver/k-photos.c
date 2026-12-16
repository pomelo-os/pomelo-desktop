/* SPDX-License-Identifier: GPL-3.0-or-later */
/* k-photos.c — 照片幻燈片：淡入淡出、緩慢縮放平移（Ken Burns）
 * 下一張在背景執行緒先載好；壞圖自動丟掉、跳下一張；沒有任何圖就用內建桌布。
 * 大圖載入時就縮成螢幕大小附近，記憶體只有「目前＋下一張」兩張。 */
#define _GNU_SOURCE
#include "saver.h"
#include <pomelo.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct { cairo_surface_t *im, *back; char name[160]; double dir; int contain; } Pic;

typedef struct {
	SvConf c;
	SvPhotoList list;
	int fallback, w, h, nfail;
	unsigned seed;
	Pic cur, prev, next;
	int cur_slot, next_slot;     /* cur 是哪一個時間槽（-1 = 還沒有） */
	int loading, started;
	pthread_t th;
	int builtin;                 /* 沒有可用的圖：只顯示內建桌布 */
	double t_last;
} Photos;

static void pic_free(Pic *p) { if (p->im) cairo_surface_destroy(p->im); if (p->back) cairo_surface_destroy(p->back); memset(p, 0, sizeof *p); }

/* 圖的比例跟螢幕差太多：完整顯示，後面墊一張縮小再放大的模糊暗化背景 */
static cairo_surface_t *make_backdrop(cairo_surface_t *im, int w, int h)
{
	int sw = 48, sh = MAX(1, 48 * h / w);
	cairo_surface_t *small = cairo_image_surface_create(CAIRO_FORMAT_RGB24, sw, sh);
	cairo_t *c = cairo_create(small);
	double iw = cairo_image_surface_get_width(im), ih = cairo_image_surface_get_height(im);
	double k = MAX(sw / iw, sh / ih);
	cairo_translate(c, (sw - iw * k) / 2, (sh - ih * k) / 2);
	cairo_scale(c, k, k);
	cairo_set_source_surface(c, im, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(c), CAIRO_FILTER_GOOD);
	cairo_paint(c);
	cairo_destroy(c);
	cairo_surface_t *big = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
	c = cairo_create(big);
	cairo_scale(c, (double)w / sw, (double)h / sh);
	cairo_set_source_surface(c, small, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(c), CAIRO_FILTER_BILINEAR);
	cairo_pattern_set_extend(cairo_get_source(c), CAIRO_EXTEND_PAD);
	cairo_paint(c);
	cairo_identity_matrix(c);
	cairo_set_source_rgba(c, 0, 0, 0, 0.52);
	cairo_paint(c);
	cairo_destroy(c);
	cairo_surface_destroy(small);
	return big;
}

/* 載入某個時間槽的照片；壞圖從清單移除並換下一張，最多試 8 張。回傳 0 = 全壞或沒圖 */
static int load_slot(Photos *p, int slot, Pic *out)
{
	memset(out, 0, sizeof *out);
	for (int tries = 0; tries < 8 && p->list.n > 0; tries++) {
		int idx;
		sv_slide_order(p->list.n, slot + tries, p->c.photos_random, p->seed, &idx);
		if (idx < 0) break;
		cairo_surface_t *im = sv_image_load(p->list.path[idx], (int)(p->w * 1.15), (int)(p->h * 1.15));
		if (!im) {   /* 壞檔：丟掉，不再碰 */
			free(p->list.path[idx]);
			memmove(p->list.path + idx, p->list.path + idx + 1, sizeof(char *) * (size_t)(p->list.n - idx - 1));
			p->list.n--;
			p->nfail++;
			continue;
		}
		const char *b = strrchr(p->list.path[idx], '/');
		snprintf(out->name, sizeof out->name, "%s", b ? b + 1 : p->list.path[idx]);
		char *dot = strrchr(out->name, '.');
		if (dot) *dot = 0;
		out->im = im;
		double iw = cairo_image_surface_get_width(im), ih = cairo_image_surface_get_height(im);
		double ra = (iw / ih) / ((double)p->w / p->h);
		out->contain = ra < 0.72 || ra > 1.38;
		if (out->contain) out->back = make_backdrop(im, p->w, p->h);
		out->dir = (slot % 4);
		return 1;
	}
	return 0;
}

static void *loader(void *a)
{
	Photos *p = a;
	Pic n;
	load_slot(p, p->next_slot, &n);
	p->next = n;
	return NULL;
}

static void *create(const SvConf *c, int w, int h, unsigned seed)
{
	Photos *p = calloc(1, sizeof *p);
	if (!p) return NULL;
	p->c = *c; p->w = w; p->h = h; p->seed = seed ? seed : 1; p->cur_slot = -1; p->next_slot = -1;
	sv_photos_scan(&p->list, c->photos_dirs, &p->fallback);
	if (!load_slot(p, 0, &p->cur)) {
		p->builtin = 1;
		cairo_surface_t *d = pm_desktop_image(w, h);
		if (d) { p->cur.im = d; p->cur.contain = 0; }
	} else p->cur_slot = 0;
	return p;
}

static void paint_pic(cairo_t *cr, const Pic *pic, int w, int h, double prog, double alpha, int names, int builtin)
{
	if (!pic->im) return;
	if (pic->back) { cairo_set_source_surface(cr, pic->back, 0, 0); cairo_paint_with_alpha(cr, alpha); }
	double iw = cairo_image_surface_get_width(pic->im), ih = cairo_image_surface_get_height(pic->im);
	double s = pic->contain ? MIN(w / iw, h / ih) : MAX(w / iw, h / ih);
	int out = ((int)pic->dir) & 1;
	double z = out ? 1.08 - 0.08 * MIN(prog, 1.2) : 1.0 + 0.08 * MIN(prog, 1.2);
	double dw = iw * s * z, dh = ih * s * z;
	double px = (dw - w) / 2, py = (dh - h) / 2;       /* 能平移的範圍（contain 時 <0 就不平移） */
	double ux = px > 0 ? px * (((int)pic->dir) & 2 ? 1 : -1) * (prog - 0.5) * 1.0 : 0;
	double uy = py > 0 ? py * (((int)pic->dir) & 2 ? -1 : 1) * (prog - 0.5) * 1.0 : 0;
	cairo_save(cr);
	cairo_translate(cr, (w - dw) / 2 + ux, (h - dh) / 2 + uy);
	cairo_scale(cr, dw / iw, dh / ih);
	cairo_set_source_surface(cr, pic->im, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
	cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
	cairo_paint_with_alpha(cr, alpha);
	cairo_restore(cr);
	if (names && pic->name[0] && !builtin) {
		double sz = MAX(14, h / 56.0);
		pm_font(cr, sz, 0);
		cairo_text_extents_t e;
		cairo_text_extents(cr, pic->name, &e);
		double x = h / 30.0, y = h - h / 24.0, pad = sz * 0.6;
		pm_rrect(cr, x, y - sz - pad * 0.3, e.x_advance + pad * 2, sz + pad * 1.4, sz * 0.6, sz * 0.6);
		cairo_set_source_rgba(cr, 0, 0, 0, 0.45 * alpha);
		cairo_fill(cr);
		cairo_set_source_rgba(cr, 1, 1, 1, 0.9 * alpha);
		cairo_move_to(cr, x + pad, y);
		cairo_show_text(cr, pic->name);
	}
}

static int draw(void *st, cairo_t *cr, int w, int h, double t)
{
	Photos *p = st;
	cairo_set_source_rgb(cr, 0, 0, 0);
	cairo_paint(cr);
	int slot;
	double alpha, prog, interval = p->c.photos_interval, fade = 1.6;
	sv_slide_phase(t, interval, fade, &slot, &alpha, &prog);
	if (p->builtin) {   /* 內建桌布：只做緩慢縮放，不換圖 */
		paint_pic(cr, &p->cur, w, h, fmod(t / (interval * 3), 1.0), MIN(1.0, t / fade), 0, 1);
		return 0;
	}
	if (slot != p->cur_slot) {
		/* 換下一張：背景執行緒載好了就直接用，沒好就等它（一般圖幾十毫秒） */
		if (p->started) { pthread_join(p->th, NULL); p->started = 0; }
		pic_free(&p->prev);
		if (p->next.im && p->next_slot == slot) { p->prev = p->cur; p->cur = p->next; memset(&p->next, 0, sizeof p->next); }
		else {
			pic_free(&p->next);
			Pic n;
			if (load_slot(p, slot, &n)) { p->prev = p->cur; p->cur = n; }   /* 沒載到就繼續顯示原來那張 */
			else if (!p->cur.im) p->builtin = 1;
		}
		p->cur_slot = slot;
		p->next_slot = -1;
	}
	if (p->next_slot < 0 && prog > 0.25 && p->list.n > 1) {   /* 下一張的預載：開始之後四分之一 */
		p->next_slot = slot + 1;
		memset(&p->next, 0, sizeof p->next);
		if (pthread_create(&p->th, NULL, loader, p) == 0) p->started = 1; else p->next_slot = -1;
	}
	double in = prog * interval;
	if (alpha < 1 && p->prev.im) paint_pic(cr, &p->prev, w, h, 1.0 + in / interval, 1.0, 0, 0);
	paint_pic(cr, &p->cur, w, h, prog, alpha, p->c.photos_names, 0);
	if (alpha >= 1) pic_free(&p->prev);   /* 淡入完成就放掉上一張 */
	return 0;
}

static void destroy(void *st)
{
	Photos *p = st;
	if (!p) return;
	if (p->started) pthread_join(p->th, NULL);
	pic_free(&p->cur); pic_free(&p->prev); pic_free(&p->next);
	sv_photos_free(&p->list);
	free(p);
}

const SvKind sv_k_photos = { "photos", N_("照片幻燈片"), N_("淡入淡出播放你的照片，緩慢推近"), 12, create, draw, destroy };
