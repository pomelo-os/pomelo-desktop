/* SPDX-License-Identifier: GPL-3.0-or-later */
/* chart.c — 折線圖（cairo）：格線、日期軸、漸層面積、預測虛線與信賴帶、異常點、選取日、指到的點的提示 */
#include "ui.h"

unsigned dr_mix(unsigned a, unsigned b, double t)
{
	int ar = a >> 16 & 255, ag = a >> 8 & 255, ab = a & 255, br = b >> 16 & 255, bg = b >> 8 & 255, bb = b & 255;
	return ((int)(ar + (br - ar) * t) << 16) | ((int)(ag + (bg - ag) * t) << 8) | (int)(ab + (bb - ab) * t);
}

void dr_fillc(cairo_t *cr, unsigned c, double a)
{
	cairo_set_source_rgba(cr, (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0, a);
}

void dr_pal_set(DrPal *p, int dark)
{
	p->dark = dark;
	if (dark) {
		*p = (DrPal){ .bg = 0x1c1c1e, .side = 0x252527, .card = 0x2a2a2d, .line = 0x3a3a3d, .text = 0xf2f2f2, .dim = 0x9a9aa0, .faint = 0x232325,
		              .accent = 0x0a84ff, .good = 0x32d74b, .warn = 0xff9f0a, .bad = 0xff453a, .grid = 0x35353a, .hover = 0x333337, .dark = 1 };
	} else {
		*p = (DrPal){ .bg = 0xf5f5f7, .side = 0xebebee, .card = 0xffffff, .line = 0xe0e0e5, .text = 0x1d1d1f, .dim = 0x6e6e73, .faint = 0xf0f0f3,
		              .accent = 0x0a84ff, .good = 0x1fa84a, .warn = 0xe08600, .bad = 0xd93025, .grid = 0xeaeaee, .hover = 0xededf1, .dark = 0 };
	}
}

void dr_fmt_value(int fmt, double v, char *out, size_t n)
{
	switch (fmt) {
	case DR_FMT_PCT: snprintf(out, n, "%.0f%%", v); break;
	case DR_FMT_SEC: snprintf(out, n, v >= 60 ? "%.0f%s" : "%.1f%s", v, _("秒")); break;
	case DR_FMT_INT: snprintf(out, n, "%.0f", v); break;
	default: snprintf(out, n, "%.1f", v);
	}
}

void dr_fmt_ago(time_t t, time_t now, char *out, size_t n)
{
	long d = (long)(now - t);
	if (t <= 0) snprintf(out, n, "%s", _("從來沒有"));
	else if (d < 90) snprintf(out, n, "%s", _("剛剛"));
	else if (d < 3600) snprintf(out, n, _("%ld 分鐘前"), d / 60);
	else if (d < 86400) snprintf(out, n, _("%ld 小時前"), d / 3600);
	else snprintf(out, n, _("%ld 天前"), d / 86400);
}

static void txt(cairo_t *cr, double x, double yc, double size, int bold, unsigned col, double a, const char *s)
{
	pm_font(cr, size, bold);
	dr_fillc(cr, col, a);
	pm_text(cr, x, yc, s);
}
static void txtr(cairo_t *cr, double x, double yc, double size, int bold, unsigned col, double a, const char *s)
{
	pm_font(cr, size, bold);
	dr_fillc(cr, col, a);
	pm_text(cr, x - pm_textw(cr, s), yc, s);
}

static double nice_step(double range, int ticks)
{
	double raw = range / ticks, mag = pow(10, floor(log10(raw)));
	double f = raw / mag;
	return (f < 1.5 ? 1 : f < 3 ? 2 : f < 7 ? 5 : 10) * mag;
}

typedef struct { double px0, py0, pw, ph, xmin, xmax, ymin, ymax; } Geo;
static double gx(const Geo *g, double t) { return g->px0 + (t - g->xmin) / (g->xmax - g->xmin) * g->pw; }
static double gy(const Geo *g, double v) { return g->py0 + g->ph - (v - g->ymin) / (g->ymax - g->ymin) * g->ph; }

static void geometry(const DrChart *c, double x, double y, double w, double h, Geo *g)
{
	double top = c->big ? 44 : 38;
	g->px0 = x + (c->big ? 52 : 46); g->py0 = y + top; g->pw = w - (c->big ? 52 : 46) - 14; g->ph = h - top - 26;
	g->xmin = (double)c->from;
	g->xmax = (double)c->to + (c->fc_on ? c->fc_future * 86400.0 : 0);
	if (g->xmax <= g->xmin) g->xmax = g->xmin + 1;
	double lo = 1e18, hi = -1e18;
	for (int i = 0; i < c->n; i++) { if (c->y[i] < lo) lo = c->y[i]; if (c->y[i] > hi) hi = c->y[i]; }
	if (c->n == 0) { lo = 0; hi = 1; }
	if (c->ymin != c->ymax) { lo = c->ymin; hi = c->ymax; }
	else {
		if (c->ref > 0) { if (c->ref < lo) lo = c->ref; if (c->ref > hi) hi = c->ref; }
		if (c->limit > 0 && c->fc_on) hi = c->limit;
		double pad = (hi - lo) * 0.12;
		if (pad < 1e-6) pad = hi * 0.1 + 1;
		lo -= pad; hi += pad;
		if (lo < 0 && c->fmt != DR_FMT_NUM) lo = 0;
		if (lo > 0 && lo < (hi - lo) * 0.6) lo = 0;   /* 離 0 不遠就從 0 開始，避免把小變化放大成劇烈起伏 */
	}
	if (hi - lo < 1e-6) hi = lo + 1;
	g->ymin = lo; g->ymax = hi;
}

int dr_chart_nearest(const DrChart *c, double x, double y, double w, double h, double mx, double my)
{
	Geo g;
	geometry(c, x, y, w, h, &g);
	if (mx < g.px0 - 6 || mx > g.px0 + g.pw + 6 || my < y || my > y + h) return -1;
	int best = -1;
	double bd = 1e9;
	for (int i = 0; i < c->n; i++) {
		double d = fabs(gx(&g, (double)c->t[i]) - mx);
		if (d < bd) { bd = d; best = i; }
	}
	return bd < 28 ? best : -1;
}

void dr_chart_draw(cairo_t *cr, const DrPal *p, double x, double y, double w, double h, const DrChart *c)
{
	Geo g;
	geometry(c, x, y, w, h, &g);
	double fs = c->big ? 13 : 12;
	/* 標題 */
	txt(cr, x + 14, y + 17, c->big ? 15 : 14, 1, p->text, 1, c->title);
	if (c->subtitle) txtr(cr, x + w - 14, y + 17, 12, 0, p->dim, 1, c->subtitle);
	if (c->n == 0) {
		txt(cr, x + w / 2 - pm_textw(cr, c->empty ? c->empty : _("還沒有資料")) / 2, y + h / 2 + 6, 13, 0, p->dim, 1, c->empty ? c->empty : _("還沒有資料"));
		return;
	}
	/* 格線與 Y 軸標籤 */
	double step = nice_step(g.ymax - g.ymin, 4);
	cairo_set_line_width(cr, 1);
	for (double v = ceil(g.ymin / step) * step; v <= g.ymax + 1e-9; v += step) {
		double yy = floor(gy(&g, v)) + 0.5;
		dr_fillc(cr, p->grid, 1);
		cairo_move_to(cr, g.px0, yy); cairo_line_to(cr, g.px0 + g.pw, yy);
		cairo_stroke(cr);
		char b[32];
		dr_fmt_value(c->fmt, v, b, sizeof b);
		txtr(cr, g.px0 - 8, yy, 11, 0, p->dim, 1, b);
	}
	/* X 軸：日期（月/日） */
	double span_days = (g.xmax - g.xmin) / 86400.0;
	int every = span_days <= 10 ? 1 : span_days <= 21 ? 3 : span_days <= 45 ? 7 : span_days <= 100 ? 14 : span_days <= 200 ? 30 : 60;
	time_t d0 = dr_day_start((time_t)g.xmin);
	int k = 0;
	for (time_t t = d0; t <= (time_t)g.xmax; t += DR_DAY, k++) {
		if (k % every) continue;
		if ((double)t < g.xmin - 1) continue;
		struct tm tm;
		localtime_r(&t, &tm);
		char b[16];
		snprintf(b, sizeof b, "%d/%d", tm.tm_mon + 1, tm.tm_mday);
		double xx = gx(&g, (double)t);
		if (xx > g.px0 + g.pw - 8) continue;
		txt(cr, xx - pm_textw(cr, b) / 2, y + h - 9, 11, 0, p->dim, 1, b);
	}
	if (c->fc_on) {
		/* 「現在」的分隔線與預測區底色 */
		double xn = gx(&g, (double)c->to);
		dr_fillc(cr, p->accent, 0.05);
		cairo_rectangle(cr, xn, g.py0, g.px0 + g.pw - xn, g.ph);
		cairo_fill(cr);
		txt(cr, xn + 6, g.py0 + 10, 11, 0, p->dim, 1, _("預測"));
	}
	/* 上限線 */
	if (c->limit > 0 && c->limit <= g.ymax) {
		double yy = gy(&g, c->limit);
		double dash[] = { 5, 4 };
		cairo_set_dash(cr, dash, 2, 0);
		dr_fillc(cr, p->bad, 0.7);
		cairo_move_to(cr, g.px0, yy); cairo_line_to(cr, g.px0 + g.pw, yy);
		cairo_stroke(cr);
		cairo_set_dash(cr, NULL, 0, 0);
	}
	/* 平常的水準 */
	if (c->ref > 0) {
		double yy = gy(&g, c->ref);
		double dash[] = { 2, 4 };
		cairo_set_dash(cr, dash, 2, 0);
		dr_fillc(cr, p->dim, 0.7);
		cairo_move_to(cr, g.px0, yy); cairo_line_to(cr, g.px0 + g.pw, yy);
		cairo_stroke(cr);
		cairo_set_dash(cr, NULL, 0, 0);
		char b[48], v[24];
		dr_fmt_value(c->fmt, c->ref, v, sizeof v);
		snprintf(b, sizeof b, _("平常 %s"), v);
		txtr(cr, g.px0 + g.pw - 4, yy - 8, 10.5, 0, p->dim, 1, b);
	}
	/* 選取日 */
	if (c->sel) {
		double xx = gx(&g, (double)c->sel);
		if (xx >= g.px0 && xx <= g.px0 + g.pw) {
			dr_fillc(cr, p->accent, 0.12);
			cairo_rectangle(cr, xx - 0.5 * g.pw / (span_days > 1 ? span_days : 1), g.py0, g.pw / (span_days > 1 ? span_days : 1), g.ph);
			cairo_fill(cr);
		}
	}
	/* 面積與線 */
	cairo_save(cr);
	cairo_rectangle(cr, g.px0 - 4, g.py0 - 6, g.pw + 8, g.ph + 12);
	cairo_clip(cr);
	if (c->n > 1) {
		cairo_pattern_t *pt = cairo_pattern_create_linear(0, g.py0, 0, g.py0 + g.ph);
		cairo_pattern_add_color_stop_rgba(pt, 0, (c->color >> 16 & 255) / 255.0, (c->color >> 8 & 255) / 255.0, (c->color & 255) / 255.0, p->dark ? 0.30 : 0.22);
		cairo_pattern_add_color_stop_rgba(pt, 1, (c->color >> 16 & 255) / 255.0, (c->color >> 8 & 255) / 255.0, (c->color & 255) / 255.0, 0.0);
		cairo_move_to(cr, gx(&g, (double)c->t[0]), g.py0 + g.ph);
		for (int i = 0; i < c->n; i++) cairo_line_to(cr, gx(&g, (double)c->t[i]), gy(&g, c->y[i]));
		cairo_line_to(cr, gx(&g, (double)c->t[c->n - 1]), g.py0 + g.ph);
		cairo_close_path(cr);
		cairo_set_source(cr, pt);
		cairo_fill(cr);
		cairo_pattern_destroy(pt);
	}
	/* 預測：信賴帶＋中線 */
	if (c->fc_on && c->n) {
		double x0 = gx(&g, (double)c->to), fut = c->fc_future;
		double yp = c->fc_y0;
		double yh1 = yp + c->fc_slope_lo * fut, yh2 = yp + c->fc_slope_hi * fut, ym = yp + c->fc_slope * fut;
		double x1 = gx(&g, g.xmax);
		cairo_move_to(cr, x0, gy(&g, yp));
		cairo_line_to(cr, x1, gy(&g, yh1));
		cairo_line_to(cr, x1, gy(&g, yh2));
		cairo_close_path(cr);
		dr_fillc(cr, c->color, 0.22);
		cairo_fill(cr);
		double dash[] = { 6, 4 };
		cairo_set_dash(cr, dash, 2, 0);
		cairo_set_line_width(cr, 2);
		dr_fillc(cr, c->color, 0.9);
		cairo_move_to(cr, x0, gy(&g, yp));
		cairo_line_to(cr, x1, gy(&g, ym));
		cairo_stroke(cr);
		cairo_set_dash(cr, NULL, 0, 0);
	}
	cairo_set_line_width(cr, c->n > 120 ? 1.6 : 2.2);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	dr_fillc(cr, c->color, 1);
	for (int i = 0; i < c->n; i++) {
		double px = gx(&g, (double)c->t[i]), py = gy(&g, c->y[i]);
		if (i) cairo_line_to(cr, px, py); else cairo_move_to(cr, px, py);
	}
	cairo_stroke(cr);
	cairo_restore(cr);
	/* 點（資料少的時候每個點都標出來） */
	if (c->n <= 45)
		for (int i = 0; i < c->n; i++) {
			cairo_arc(cr, gx(&g, (double)c->t[i]), gy(&g, c->y[i]), 2.6, 0, 2 * M_PI);
			dr_fillc(cr, p->card, 1); cairo_fill_preserve(cr);
			dr_fillc(cr, c->color, 1); cairo_set_line_width(cr, 1.6); cairo_stroke(cr);
		}
	/* 異常點 */
	for (int k2 = 0; k2 < c->nanom; k2++) {
		int i = c->anom[k2];
		if (i < 0 || i >= c->n) continue;
		double px = gx(&g, (double)c->t[i]), py = gy(&g, c->y[i]);
		cairo_arc(cr, px, py, 9, 0, 2 * M_PI);
		dr_fillc(cr, p->bad, 0.18); cairo_fill(cr);
		cairo_arc(cr, px, py, 4.2, 0, 2 * M_PI);
		dr_fillc(cr, p->bad, 1); cairo_fill_preserve(cr);
		dr_fillc(cr, p->card, 1); cairo_set_line_width(cr, 1.5); cairo_stroke(cr);
	}
	/* 指到的點 */
	if (c->hover >= 0 && c->hover < c->n) {
		int i = c->hover;
		double px = gx(&g, (double)c->t[i]), py = gy(&g, c->y[i]);
		dr_fillc(cr, p->dim, 0.35);
		cairo_set_line_width(cr, 1);
		cairo_move_to(cr, floor(px) + 0.5, g.py0); cairo_line_to(cr, floor(px) + 0.5, g.py0 + g.ph);
		cairo_stroke(cr);
		cairo_arc(cr, px, py, 5, 0, 2 * M_PI);
		dr_fillc(cr, c->color, 1); cairo_fill_preserve(cr);
		dr_fillc(cr, p->card, 1); cairo_set_line_width(cr, 2); cairo_stroke(cr);
		char v[32], d[32], b[80];
		dr_fmt_value(c->fmt, c->y[i], v, sizeof v);
		struct tm tm;
		time_t tt = c->t[i];
		localtime_r(&tt, &tm);
		snprintf(d, sizeof d, "%d/%d %02d:%02d", tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
		snprintf(b, sizeof b, "%s  %s", d, v);
		pm_font(cr, 12, 1);
		double tw = pm_textw(cr, b) + 20, th = 26;
		double bx = px + 12, by = py - th - 10;
		if (bx + tw > x + w - 4) bx = px - 12 - tw;
		if (by < y + 4) by = py + 12;
		pm_rrect(cr, bx, by, tw, th, 7, 7);
		dr_fillc(cr, p->dark ? 0x48484c : 0x2b2b30, 0.96); cairo_fill(cr);
		txt(cr, bx + 10, by + th / 2, 12, 1, 0xffffff, 1, b);
	}
	(void)fs;
}

/* 畫成 PNG（命令列與報告用；不需要顯示器） */
int dr_png_chart(const char *path, const DrHist *h, int metric, const char *mnt, int days)
{
	time_t now = time(NULL), from = now - (time_t)days * DR_DAY;
	int cap = h->ns + 1;
	time_t *t = malloc(cap * sizeof *t);
	double *y = malloc(cap * sizeof *y);
	int n = dr_series(h, metric, mnt, from, now, t, y, cap);
	DrPal p;
	dr_pal_set(&p, 0);
	DrChart c = { .title = dr_metric_name(metric), .fmt = metric == DR_M_BOOT ? DR_FMT_SEC : metric == DR_M_DISK || metric == DR_M_MEM || metric == DR_M_SWAP || metric == DR_M_BAT ? DR_FMT_PCT : DR_FMT_NUM,
	              .t = t, .y = y, .n = n, .from = from, .to = now, .color = p.accent, .hover = -1, .big = 1 };
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1000, 420);
	cairo_t *cr = cairo_create(s);
	dr_fillc(cr, p.card, 1);
	cairo_paint(cr);
	dr_chart_draw(cr, &p, 0, 0, 1000, 420, &c);
	cairo_destroy(cr);
	int rc = cairo_surface_write_to_png(s, path) == CAIRO_STATUS_SUCCESS ? 0 : -1;
	cairo_surface_destroy(s);
	free(t); free(y);
	return rc;
}
