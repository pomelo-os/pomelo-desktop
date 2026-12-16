/* SPDX-License-Identifier: GPL-3.0-or-later */
/* k-clock.c — 時鐘：深色背景、大字時間與日期，慢慢漂移避免燒屏 */
#define _GNU_SOURCE
#include "saver.h"
#include <pomelo.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../pomelo-calendar/cal.h"

typedef struct { SvConf c; unsigned seed; cairo_surface_t *bg; } Clock;

static void *create(const SvConf *c, int w, int h, unsigned seed)
{
	(void)w; (void)h;
	Clock *k = calloc(1, sizeof *k);
	if (!k) return NULL;
	k->c = *c; k->seed = seed;
	return k;
}

static void accent(cairo_t *cr, unsigned rgb, double a) { cairo_set_source_rgba(cr, (rgb >> 16 & 255) / 255.0, (rgb >> 8 & 255) / 255.0, (rgb & 255) / 255.0, a); }

/* 供畫面與縮圖共用：t 是漂移用的時間；now 是要顯示的時間 */
static int draw(void *st, cairo_t *cr, int w, int h, double t)
{
	Clock *k = st;
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	unsigned rgb = sv_clock_rgb(k->c.clock_color);

	/* 背景：近黑的深藍漸層（只畫一次，之後直接貼，省 CPU） */
	if (!k->bg) {
		k->bg = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
		cairo_t *b = cairo_create(k->bg);
		cairo_pattern_t *bg = cairo_pattern_create_linear(0, 0, 0, h);
		cairo_pattern_add_color_stop_rgb(bg, 0, 0.040, 0.050, 0.095);
		cairo_pattern_add_color_stop_rgb(bg, 1, 0.008, 0.010, 0.025);
		cairo_set_source(b, bg);
		cairo_paint(b);
		cairo_pattern_destroy(bg);
		cairo_destroy(b);
	}
	cairo_set_source_surface(cr, k->bg, 0, 0);
	cairo_paint(cr);

	char tbuf[32], sbuf[8] = "", ap[16] = "", date[96], lunar[64] = "";
	if (k->c.clock_24h) strftime(tbuf, sizeof tbuf, "%H:%M", &tm);
	else {
		int hh = tm.tm_hour % 12 ? tm.tm_hour % 12 : 12;
		snprintf(tbuf, sizeof tbuf, "%d:%02d", hh, tm.tm_min);
		snprintf(ap, sizeof ap, "%s", tm.tm_hour < 12 ? _("上午") : _("下午"));
	}
	if (k->c.clock_seconds) snprintf(sbuf, sizeof sbuf, ":%02d", tm.tm_sec);
	static const char *wd[] = { N_("星期日"), N_("星期一"), N_("星期二"), N_("星期三"), N_("星期四"), N_("星期五"), N_("星期六") };
	char d0[48];
	strftime(d0, sizeof d0, _("%Y年%-m月%-d日"), &tm);
	snprintf(date, sizeof date, "%s  %s", d0, _(wd[tm.tm_wday]));
	if (k->c.clock_lunar) {
		CalLunar l;
		int days = (int)((now + tm.tm_gmtoff) / 86400) - (now + tm.tm_gmtoff < 0 && (now + tm.tm_gmtoff) % 86400 ? 1 : 0);
		if (cal_lunar_from_days(days, &l)) snprintf(lunar, sizeof lunar, _("農曆%s%s"), cal_lunar_month_name(l.m, l.leap), cal_lunar_day_name(l.d));
	}

	double big = MIN(h * 0.24, w * 0.16), small = big * 0.19, sec = big * 0.30;
	cairo_text_extents_t et, es, ed, ea, el;
	pm_font(cr, big, 0); cairo_text_extents(cr, tbuf, &et);
	pm_font(cr, sec, 0); cairo_text_extents(cr, sbuf, &es);
	pm_font(cr, small * 0.72, 0); cairo_text_extents(cr, ap, &ea);
	pm_font(cr, small, 0); cairo_text_extents(cr, date, &ed); cairo_text_extents(cr, lunar, &el);
	double apw = ap[0] ? ea.x_advance + small * 0.4 : 0;
	double tw = apw + et.x_advance + es.x_advance;
	double bw = MAX(tw, MAX(ed.x_advance, el.x_advance)) + big * 0.3;
	double th = big * 0.95, gap = big * 0.10;
	double bh = th + gap + small * 1.3 + (lunar[0] ? small * 1.5 : 0) + big * 0.15;
	double bx, by;
	double m = MIN(w, h) * 0.04;   /* 離螢幕邊緣留一點空 */
	sv_drift(t, (int)(w - 2 * m), (int)(h - 2 * m), (int)bw, (int)bh, k->seed, &bx, &by);
	bx += m; by += m;
	if (k->c.still) { bx = (w - bw) / 2; by = (h - bh) / 2; }

	/* 時間後面一圈很淡的光暈 */
	cairo_pattern_t *g = cairo_pattern_create_radial(bx + bw / 2, by + th / 2, 0, bx + bw / 2, by + th / 2, bw * 0.75);
	accent(cr, rgb, 0); cairo_pattern_add_color_stop_rgba(g, 1, (rgb >> 16 & 255) / 255.0, (rgb >> 8 & 255) / 255.0, (rgb & 255) / 255.0, 0);
	cairo_pattern_add_color_stop_rgba(g, 0, (rgb >> 16 & 255) / 255.0, (rgb >> 8 & 255) / 255.0, (rgb & 255) / 255.0, 0.075);
	cairo_set_source(cr, g);
	cairo_rectangle(cr, bx + bw / 2 - bw * 0.75, by + th / 2 - bw * 0.75, bw * 1.5, bw * 1.5);   /* 只畫光暈範圍 */
	cairo_fill(cr);
	cairo_pattern_destroy(g);

	double x0 = bx + (bw - tw) / 2, base = by + th * 0.86;
	if (ap[0]) { pm_font(cr, small * 0.72, 0); accent(cr, rgb, 0.65); cairo_move_to(cr, x0, base); cairo_show_text(cr, ap); x0 += apw; }
	pm_font(cr, big, 0); accent(cr, rgb, 0.96);
	cairo_move_to(cr, x0 - et.x_bearing * 0, base); cairo_show_text(cr, tbuf);
	if (sbuf[0]) { pm_font(cr, sec, 0); accent(cr, rgb, 0.55); cairo_move_to(cr, x0 + et.x_advance, base); cairo_show_text(cr, sbuf); }
	pm_font(cr, small, 0);
	accent(cr, rgb, 0.62);
	cairo_move_to(cr, bx + (bw - ed.x_advance) / 2, by + th + gap + small * 1.05);
	cairo_show_text(cr, date);
	if (lunar[0]) { accent(cr, rgb, 0.42); cairo_move_to(cr, bx + (bw - el.x_advance) / 2, by + th + gap + small * 2.55); cairo_show_text(cr, lunar); }
	/* 下一次重畫：有秒就每秒，沒有秒就約 0.5 秒（漂移每秒只動幾個像素） */
	return k->c.clock_seconds ? 1000 - (int)(pm_now_ms() % 1000) + 5 : 1000;
}

static void destroy(void *st) { Clock *k = st; if (k && k->bg) cairo_surface_destroy(k->bg); free(k); }

const SvKind sv_k_clock = { "clock", N_("時鐘"), N_("大字時間與日期，慢慢移動避免燒屏"), 1, create, draw, destroy };
