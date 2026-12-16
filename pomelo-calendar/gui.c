/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui.c — pomelo-calendar 的視窗：月、週、日、議程四種檢視，側欄迷你月曆與行事曆清單，拖曳建立／移動／調整長度，
 * 行程編輯、設定、搜尋、匯入。用 libpomelo 的 pm_ui_run（X11 與原生 Wayland 都能跑）；畫面全部自己畫。 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <pomelo-wl.h>
#include <cairo/cairo-pdf.h>
#include "app.h"

enum { V_MONTH, V_WEEK, V_DAY, V_AGENDA };

/* ---------------------------------------------------------------- 狀態 */

static int view = V_MONTH;
static int cur_day;                 /* 目前選到的日期（天數） */
static int week_start;              /* 0 = 週日、1 = 週一 */
static int opt_weeknum, opt_lunar = 1, opt_holiday = 1;
static int sidebar_on = 1;
static int vscroll = -1;            /* 週／日檢視的捲動（像素）；-1 = 還沒決定 */
static int agenda_scroll;
static int dirty = 1;               /* 行程快取要重建 */
static CalInstList L;
static int L_from, L_to;            /* 快取的日期範圍（to 為排他） */
static unsigned char marks[42];     /* 迷你月曆各天有沒有行程 */
static int mini_first;              /* 迷你月曆第一格的日期 */
static char status[240];            /* 底部（側欄）狀態文字 */
static time_t status_until;

/* 選取：用 uid ＋ 開始時刻記，行程重讀之後指標會失效 */
static char sel_uid[400];
static time_t sel_start;
static int sel_on;

static int clip_on;
static CalEvent *clip_ev;

/* 配色 */
typedef struct { unsigned bg, side, line, text, dim, faint, hol, card, accent, today_txt, weekend; } Pal;
static Pal P;

static unsigned mix(unsigned a, unsigned b, double t)
{
	int ar = a >> 16 & 255, ag = a >> 8 & 255, ab = a & 255, br = b >> 16 & 255, bg = b >> 8 & 255, bb = b & 255;
	return ((int)(ar + (br - ar) * t) << 16) | ((int)(ag + (bg - ag) * t) << 8) | (int)(ab + (bb - ab) * t);
}

static void pal_set(int dark)
{
	if (dark) {
		P = (Pal){ .bg = 0x1c1c1e, .side = 0x252527, .line = 0x38383a, .text = 0xf2f2f2, .dim = 0x98989d, .faint = 0x232325,
		           .hol = 0xff7a70, .card = 0x2c2c2e, .weekend = 0xc8c8cc };
	} else {
		P = (Pal){ .bg = 0xffffff, .side = 0xf5f5f7, .line = 0xe2e2e7, .text = 0x1d1d1f, .dim = 0x86868b, .faint = 0xfafafb,
		           .hol = 0xd93025, .card = 0xffffff, .weekend = 0x5a5a60 };
	}
	P.accent = T ? T->sel : 0x0a84ff;
}

static void fillc(cairo_t *cr, unsigned c, double a)
{
	cairo_set_source_rgba(cr, (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0, a);
}

static void box(cairo_t *cr, double x, double y, double w, double h, double r, unsigned c, double a)
{
	if (w <= 0 || h <= 0) return;
	if (r > 0) pm_rrect(cr, x, y, w, h, r, r); else cairo_rectangle(cr, x, y, w, h);
	fillc(cr, c, a);
	cairo_fill(cr);
}

static void hline(cairo_t *cr, double x, double y, double w, unsigned c)
{
	cairo_rectangle(cr, x, y, w, 1);
	fillc(cr, c, 1);
	cairo_fill(cr);
}
static void vline(cairo_t *cr, double x, double y, double h, unsigned c)
{
	cairo_rectangle(cr, x, y, 1, h);
	fillc(cr, c, 1);
	cairo_fill(cr);
}

/* 在 maxw 內畫文字（太長加…），回傳畫出的寬度 */
static double ptext(cairo_t *cr, double x, double yc, double maxw, const char *s, unsigned col, double size, int bold)
{
	pm_font(cr, size, bold);
	char buf[512];
	pm_ellipsize(cr, s, maxw, buf, sizeof buf);
	fillc(cr, col, 1);
	pm_text(cr, x, yc, buf);
	return pm_textw(cr, buf);
}
static double ptext_r(cairo_t *cr, double xr, double yc, double maxw, const char *s, unsigned col, double size, int bold)
{
	pm_font(cr, size, bold);
	char buf[512];
	pm_ellipsize(cr, s, maxw, buf, sizeof buf);
	double w = pm_textw(cr, buf);
	fillc(cr, col, 1);
	pm_text(cr, xr - w, yc, buf);
	return w;
}
static void pcenter(cairo_t *cr, double cx, double yc, const char *s, unsigned col, double size, int bold)
{
	pm_font(cr, size, bold);
	fillc(cr, col, 1);
	pm_text(cr, cx - pm_textw(cr, s) / 2, yc, s);
}

/* ---------------------------------------------------------------- 日期文字 */

static const char *wd_short(int w)
{
	switch (w) { case 0: return _("{星期簡稱}日"); case 1: return _("{星期簡稱}一"); case 2: return _("{星期簡稱}二"); case 3: return _("{星期簡稱}三"); case 4: return _("{星期簡稱}四"); case 5: return _("{星期簡稱}五"); default: return _("{星期簡稱}六"); }
}
static const char *wd_mid(int w)
{
	switch (w) { case 0: return _("週日"); case 1: return _("週一"); case 2: return _("週二"); case 3: return _("週三"); case 4: return _("週四"); case 5: return _("週五"); default: return _("週六"); }
}
static const char *wd_long(int w)
{
	switch (w) { case 0: return _("星期日"); case 1: return _("星期一"); case 2: return _("星期二"); case 3: return _("星期三"); case 4: return _("星期四"); case 5: return _("星期五"); default: return _("星期六"); }
}

static int today_day(void) { return cal_local_day(time(NULL)); }

static void strf_day(char *out, size_t n, const char *fmt, int day)
{
	int y, m, d;
	cal_civil_from_days(day, &y, &m, &d);
	struct tm tm = { .tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d, .tm_wday = cal_weekday(day) };
	strftime(out, n, fmt, &tm);
}

static int week_first(int day) { return day - (cal_weekday(day) - week_start + 7) % 7; }

static int add_months(int day, int k)
{
	int y, m, d;
	cal_civil_from_days(day, &y, &m, &d);
	int mo = y * 12 + (m - 1) + k;
	y = mo / 12; m = mo % 12 + 1;
	int dim = cal_days_in_month(y, m);
	return cal_days_from_civil(y, m, d > dim ? dim : d);
}

/* 這天的備註：國定假日、節氣、農曆。回傳 1 = 假日（紅色） */
typedef struct { char text[48]; int holiday; int term; int lunar1; char holname[64]; int makeup_work; } DayInfo;

static void day_info(int day, DayInfo *di)
{
	memset(di, 0, sizeof *di);
	CalHoliday h;
	if (opt_holiday) {
		if (cal_holiday_tw(day, &h)) {
			di->holiday = 1;
			snprintf(di->holname, sizeof di->holname, "%s", h.makeup ? _("補假") : h.name);
			snprintf(di->text, sizeof di->text, "%s", di->holname);
			return;
		}
		const char *nm;
		if (cal_workday_makeup(day, &nm)) {
			di->makeup_work = 1;
			snprintf(di->text, sizeof di->text, "%s", _("補班"));
			return;
		}
	}
	if (opt_lunar) {
		int t = cal_solar_term(day);
		CalLunar l;
		if (t >= 0) { di->term = 1; snprintf(di->text, sizeof di->text, "%s", cal_solar_term_name(t)); }
		else if (cal_lunar_from_days(day, &l)) {
			if (l.d == 1) { snprintf(di->text, sizeof di->text, "%s", cal_lunar_month_name(l.m, l.leap)); di->lunar1 = 1; }
			else snprintf(di->text, sizeof di->text, "%s", cal_lunar_day_name(l.d));
		}
	}
}

/* ---------------------------------------------------------------- 行程快取 */

static int inst_first_day(const CalInst *in) { return in->e->allday ? in->sday : cal_local_day(in->s); }
static int inst_last_day(const CalInst *in)
{
	if (in->e->allday) return in->eday - 1 < in->sday ? in->sday : in->eday - 1;
	if (in->t <= in->s) return cal_local_day(in->s);
	return cal_local_day(in->t - 1);
}
static int inst_multiday(const CalInst *in) { return in->e->allday || inst_last_day(in) > inst_first_day(in); }

static int cmp_inst(const void *a, const void *b)
{
	const CalInst *x = a, *y = b;
	int mx = inst_multiday(x), my = inst_multiday(y);
	if (mx != my) return my - mx;                 /* 全天／跨日的在前 */
	if (mx) {
		int fx = inst_first_day(x), fy = inst_first_day(y);
		if (fx != fy) return fx - fy;
		int lx = inst_last_day(x), ly = inst_last_day(y);
		if (lx != ly) return ly - lx;
	}
	if (x->s != y->s) return x->s < y->s ? -1 : 1;
	if (x->t != y->t) return x->t < y->t ? -1 : 1;
	return strcmp(x->e->summary ? x->e->summary : "", y->e->summary ? y->e->summary : "");
}

static void range_for_view(int *from, int *to)
{
	switch (view) {
	case V_MONTH: {
		int y, m, d;
		cal_civil_from_days(cur_day, &y, &m, &d);
		*from = week_first(cal_days_from_civil(y, m, 1));
		*to = *from + 42;
		break;
	}
	case V_WEEK: *from = week_first(cur_day); *to = *from + 7; break;
	case V_DAY: *from = cur_day; *to = cur_day + 1; break;
	default: *from = cur_day; *to = cur_day + 120; break;
	}
}

static void list_range(CalInstList *l, int from, int to, int sorted)
{
	time_t f = cal_local_midnight(from), t = cal_local_midnight(to);
	for (int c = 0; c < g_ncal; c++) {
		if (!g_cals[c].visible) continue;
		for (int i = 0; i < g_cals[c].nev; i++) cal_expand(g_cals[c].ev[i], f, t, l);
	}
	if (sorted && l->n) qsort(l->v, l->n, sizeof(CalInst), cmp_inst);
}

static void rebuild(void)
{
	cal_list_free(&L);
	range_for_view(&L_from, &L_to);
	list_range(&L, L_from, L_to, 1);
	/* 迷你月曆的標記 */
	int y, m, d;
	cal_civil_from_days(cur_day, &y, &m, &d);
	mini_first = week_first(cal_days_from_civil(y, m, 1));
	CalInstList ml = { 0 };
	list_range(&ml, mini_first, mini_first + 42, 0);
	memset(marks, 0, sizeof marks);
	for (int i = 0; i < ml.n; i++) {
		int a = inst_first_day(&ml.v[i]), b = inst_last_day(&ml.v[i]);
		for (int k = a; k <= b; k++) if (k >= mini_first && k < mini_first + 42) marks[k - mini_first] = 1;
	}
	cal_list_free(&ml);
	dirty = 0;
}

static int sel_match(const CalInst *in)
{
	return sel_on && in->e->uid && !strcmp(in->e->uid, sel_uid) && in->s == sel_start;
}
static void sel_set(const CalInst *in)
{
	snprintf(sel_uid, sizeof sel_uid, "%s", in->e->uid);
	sel_start = in->s;
	sel_on = 1;
}

/* ---------------------------------------------------------------- 點擊區 */

enum { H_NONE, H_TODAY, H_PREV, H_NEXT, H_VIEW, H_NEW, H_SEARCH, H_MENU, H_MINI_DAY, H_MINI_PREV, H_MINI_NEXT, H_CAL, H_CAL_ADD,
       H_CELL, H_EVENT, H_MORE, H_GRID, H_ALLDAY, H_AGENDA, H_RESIZE, H_SYNC, H_SETTINGS, H_WEEKNUM, H_SIDEBAR };
typedef struct { int x, y, w, h, kind, a, b; } Hit;
static Hit hits[3000], prev_hits[3000];
static int nhits, nprev;
static int rec_hits = 1;

static void hit_add(double x, double y, double w, double h, int kind, int a, int b)
{
	if (!rec_hits || nhits >= (int)LEN(hits) || w <= 0 || h <= 0) return;
	hits[nhits++] = (Hit){ (int)x, (int)y, (int)w, (int)h, kind, a, b };
}

static const Hit *hit_at(int x, int y)
{
	for (int i = nprev - 1; i >= 0; i--) {
		const Hit *h = &prev_hits[i];
		if (x >= h->x && x < h->x + h->w && y >= h->y && y < h->y + h->h) return h;
	}
	return NULL;
}

/* 時間格的幾何（週、日檢視）；畫的時候填，拖曳時用 */
static struct { int x0, colw, ncol, y0, hour_h, first_day, y_top, y_bot; } G;

static int minute_at(int y, int snap)
{
	double m = (y - G.y0 + vscroll) * 60.0 / G.hour_h;
	int mm = (int)(m / snap + 0.5) * snap;
	if (mm < 0) mm = 0;
	if (mm > 24 * 60) mm = 24 * 60;
	return mm;
}
static int minute_at_floor(int y, int snap)
{
	double m = (y - G.y0 + vscroll) * 60.0 / G.hour_h;
	int mm = (int)(m / snap) * snap;
	if (mm < 0) mm = 0;
	if (mm > 24 * 60 - snap) mm = 24 * 60 - snap;
	return mm;
}

static time_t day_min_time(int day, int minute)
{
	int y, m, d;
	cal_civil_from_days(day, &y, &m, &d);
	if (minute >= 24 * 60) { cal_civil_from_days(day + 1, &y, &m, &d); minute -= 24 * 60; }
	return cal_tz_make(NULL, y, m, d, minute / 60, minute % 60, 0);
}

/* ---------------------------------------------------------------- 拖曳 */

enum { DR_NONE, DR_CREATE, DR_PEND, DR_MOVE, DR_RESIZE };
static struct {
	int mode;
	int x0, y0;                  /* 按下去的位置 */
	int moved;
	int day0, min0;              /* 按下去那格的日期與分鐘（週日檢視） */
	int day1, min1;              /* 現在的 */
	int in_grid;                 /* 是時間格（否則是月檢視的日期格或全天列） */
	int allday_row;
	char uid[400];
	time_t start, end;
	int has_rid;
	int ci, grab_off;            /* 抓取點離行程開頭的分鐘數 */
	int sday, eday, allday;
} dr;

static void dr_reset(void) { memset(&dr, 0, sizeof dr); }

/* ---------------------------------------------------------------- 對話窗函式（後面定義） */

typedef struct { int ci; CalEvent *ev; } EditCtx;
static void do_new_event(int day, int minute, int allday, int day2);
static void do_edit_instance(const CalInst *in);
static void do_delete_instance(const CalInst *in);
static void do_settings(void);
static void do_search(void);
static void do_import_dialog(const char *path);
static void do_cal_dialog(int ci);
static void do_new_calendar(void);
static void do_export_pdf(void);
static void do_copy_instance(const CalInst *in);
static void do_paste(int day, int minute);
static void do_duplicate(const CalInst *in);
static void do_pick_color(int ci);
static void do_sync(void);
static void apply_drag(void);
static int create_end_min = -1;   /* 拖曳建立的結束分鐘（-1 = 用預設長度） */
static void set_status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#include <stdarg.h>
static void set_status(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(status, sizeof status, fmt, ap);
	va_end(ap);
	status_until = time(NULL) + 8;
}

static int ev_color(const CalEvent *e) { return g_cals[e->cal].color; }
static const char *ev_title(const CalEvent *e) { return e->summary && *e->summary ? e->summary : _("（無標題）"); }

static void clamp_scroll(int viewport_h)
{
	int total = 24 * G.hour_h;
	if (vscroll > total - viewport_h) vscroll = total - viewport_h;
	if (vscroll < 0) vscroll = 0;
}

static void invalidate(void)
{
	cal_list_free(&L);
	nprev = nhits = 0;
	dirty = 1;
	dr_reset();
}

/* ---------------------------------------------------------------- 行程的顏色 */

static unsigned chip_bg(unsigned c) { return pm_dark ? mix(P.bg, c, 0.42) : mix(0xffffff, c, 0.20); }
static unsigned chip_fg(unsigned c) { return pm_dark ? mix(c, 0xffffff, 0.70) : mix(c, 0x000000, 0.52); }

/* ---------------------------------------------------------------- 月檢視 */

static struct { double x, y, w, h, wn_w, cw, rh, hdr; int start, rows, first_of_month, month_days; } MG;

static int month_day_at(int mx, int my)
{
	int c = (int)((mx - MG.x - MG.wn_w) / MG.cw), r = (int)((my - MG.y - MG.hdr) / MG.rh);
	c = CLAMP(c, 0, 6);
	r = CLAMP(r, 0, MG.rows - 1);
	return MG.start + r * 7 + c;
}

typedef struct { int idx, sc, ec, lane, cl, cr_; } Seg;

static void draw_month(cairo_t *cr, double X, double Y, double Wd, double Ht, int rec)
{
	rec_hits = rec;
	int y, m, d;
	cal_civil_from_days(cur_day, &y, &m, &d);
	int first = cal_days_from_civil(y, m, 1), dim = cal_days_in_month(y, m);
	int start = week_first(first);
	int rows = (first - start + dim + 6) / 7;
	double hdr = 28, wn_w = opt_weeknum ? 34 : 0;
	double cw = (Wd - wn_w) / 7, rh = (Ht - hdr) / rows;
	MG = (typeof(MG)){ X, Y, Wd, Ht, wn_w, cw, rh, hdr, start, rows, first, dim };
	int today = today_day();
	box(cr, X, Y, Wd, Ht, 0, P.bg, 1);
	/* 星期標題 */
	for (int c = 0; c < 7; c++) {
		int wd = (week_start + c) % 7;
		pcenter(cr, X + wn_w + c * cw + cw / 2, Y + hdr / 2, wd_mid(wd), wd == 0 || wd == 6 ? P.weekend : P.dim, 12, 0);
	}
	if (opt_weeknum) pcenter(cr, X + wn_w / 2, Y + hdr / 2, _("{週數}週"), P.dim, 11, 0);
	hline(cr, X, Y + hdr - 1, Wd, P.line);
	int maxlane_h = 19;
	for (int r = 0; r < rows; r++) {
		double ry = Y + hdr + r * rh;
		int ws = start + r * 7;
		if (opt_weeknum) {
			int iy;
			char b[8];
			snprintf(b, sizeof b, "%d", cal_iso_week(ws + (4 - cal_weekday(ws) + 7) % 7, &iy));
			pcenter(cr, X + wn_w / 2, ry + 15, b, P.dim, 10.5, 0);
		}
		/* 格子 */
		for (int c = 0; c < 7; c++) {
			int day = ws + c;
			double cx = X + wn_w + c * cw;
			int inm = day >= first && day < first + dim;
			DayInfo di;
			day_info(day, &di);
			if (!inm) box(cr, cx, ry, cw, rh, 0, P.faint, 1);
			if (di.holiday) box(cr, cx, ry, cw, rh, 0, P.hol, pm_dark ? 0.08 : 0.045);
			if (day == cur_day) box(cr, cx, ry, cw, rh, 0, P.accent, pm_dark ? 0.16 : 0.09);
			vline(cr, cx, ry, rh, P.line);
			hit_add(cx, ry, cw, rh, H_CELL, day, 0);
			/* 日期數字 */
			int yy, mm, dd;
			cal_civil_from_days(day, &yy, &mm, &dd);
			char nb[16];
			if (dd == 1 && !(day == first && 0)) snprintf(nb, sizeof nb, "%d/%d", mm, dd); else snprintf(nb, sizeof nb, "%d", dd);
			int wdk = cal_weekday(day);
			if (day == today) {
				pm_font(cr, 12.5, 1);
				double tw = pm_textw(cr, nb), cwid = MAX(24, tw + 12);
				box(cr, cx + 5, ry + 3, cwid, 24, 12, P.accent, 1);
				pcenter(cr, cx + 5 + cwid / 2, ry + 15, nb, 0xffffff, 12.5, 1);
			} else {
				unsigned col = !inm ? mix(P.dim, P.bg, 0.35) : di.holiday ? P.hol : wdk == 0 || wdk == 6 ? P.weekend : P.text;
				ptext(cr, cx + 10, ry + 15, 50, nb, col, 12.5, inm);
			}
			/* 假日／節氣／農曆 */
			if (di.text[0]) {
				unsigned col = di.holiday ? P.hol : di.makeup_work ? 0xe08a00 : di.term ? P.accent : di.lunar1 ? P.text : P.dim;
				if (!inm && !di.holiday) col = mix(col, P.bg, 0.4);
				ptext_r(cr, cx + cw - 6, ry + 15, cw - 46, di.text, col, 10.5, di.holiday || di.term);
			}
		}
		hline(cr, X, ry + rh - 1, Wd, P.line);
		/* 這一週的行程片段 */
		Seg segs[300];
		int ns = 0;
		unsigned lanes[40] = { 0 };
		int maxlane = -1;
		for (int i = 0; i < L.n && ns < 300; i++) {
			const CalInst *in = &L.v[i];
			int fd = inst_first_day(in), ld = inst_last_day(in);
			if (ld < ws || fd > ws + 6) continue;
			int sc = MAX(fd, ws) - ws, ec = MIN(ld, ws + 6) - ws;
			unsigned bits = ((1u << (ec + 1)) - 1) & ~((1u << sc) - 1);
			int lane = 0;
			while (lane < 39 && (lanes[lane] & bits)) lane++;
			lanes[lane] |= bits;
			segs[ns++] = (Seg){ i, sc, ec, lane, fd < ws, ld > ws + 6 };
			if (lane > maxlane) maxlane = lane;
		}
		int avail = (int)((rh - 30) / maxlane_h);
		if (avail < 1) avail = 1;
		int eff = maxlane + 1 > avail ? avail - 1 : avail;
		if (eff < 0) eff = 0;
		int hidden[7] = { 0 };
		for (int k = 0; k < ns; k++)
			if (segs[k].lane >= eff)
				for (int c = segs[k].sc; c <= segs[k].ec; c++) hidden[c]++;
		for (int k = 0; k < ns; k++) {
			Seg *sg = &segs[k];
			if (sg->lane >= eff) continue;
			const CalInst *in = &L.v[sg->idx];
			double x = X + wn_w + sg->sc * cw + (sg->cl ? 0 : 3), w = (sg->ec - sg->sc + 1) * cw - (sg->cl ? 0 : 3) - (sg->cr_ ? 0 : 3);
			double yy2 = ry + 29 + sg->lane * maxlane_h;
			unsigned col = ev_color(in->e);
			int selected = sel_match(in);
			if (inst_multiday(in)) {
				double rl = sg->cl ? 0 : 4, rr = sg->cr_ ? 0 : 4;
				pm_rrect(cr, x, yy2, w, maxlane_h - 2, rl, rr);
				fillc(cr, col, 1);
				cairo_fill(cr);
				if (selected) { pm_rrect(cr, x + 0.5, yy2 + 0.5, w - 1, maxlane_h - 3, rl, rr); fillc(cr, 0xffffff, 1); cairo_set_line_width(cr, 2); cairo_stroke(cr); }
				ptext(cr, x + 6, yy2 + (maxlane_h - 2) / 2.0, w - 10, ev_title(in->e), 0xffffff, 11.5, 0);
			} else {
				if (selected) box(cr, x, yy2, w, maxlane_h - 2, 4, col, 0.28);
				box(cr, x + 5, yy2 + (maxlane_h - 2) / 2.0 - 3.5, 7, 7, 3.5, col, 1);
				char t[8];
				cal_fmt_hhmm(in->s, t, sizeof t);
				double tw = 0;
				if (w > 90) tw = ptext(cr, x + 16, yy2 + (maxlane_h - 2) / 2.0, 40, t, P.dim, 10.5, 0) + 4;
				ptext(cr, x + 16 + tw, yy2 + (maxlane_h - 2) / 2.0, w - 20 - tw, ev_title(in->e), P.text, 11.5, 0);
			}
			hit_add(x, yy2, w, maxlane_h - 2, H_EVENT, sg->idx, 0);
		}
		for (int c = 0; c < 7; c++)
			if (hidden[c]) {
				char b[48];
				snprintf(b, sizeof b, _("還有 %d 項"), hidden[c]);
				double x = X + wn_w + c * cw + 6, yy2 = ry + 29 + eff * maxlane_h;
				ptext(cr, x, yy2 + 8, cw - 10, b, P.dim, 10.5, 1);
				hit_add(x - 3, yy2, cw - 6, maxlane_h - 2, H_MORE, ws + c, 0);
			}
	}
	vline(cr, X + wn_w, Y + hdr, Ht - hdr, P.line);
	/* 拖曳的預覽 */
	if (rec && (dr.mode == DR_CREATE || dr.mode == DR_MOVE) && !dr.in_grid && dr.moved) {
		int a, b;
		if (dr.mode == DR_CREATE) { a = MIN(dr.day0, dr.day1); b = MAX(dr.day0, dr.day1); }
		else { int delta = dr.day1 - dr.day0; a = dr.sday + delta; b = dr.eday - 1 + delta; if (b < a) b = a; }
		for (int day = a; day <= b; day++) {
			if (day < start || day >= start + rows * 7) continue;
			int r = (day - start) / 7, c = (day - start) % 7;
			box(cr, X + wn_w + c * cw + 1, Y + hdr + r * rh + 1, cw - 2, rh - 2, 5, P.accent, 0.22);
			cairo_rectangle(cr, X + wn_w + c * cw + 1.5, Y + hdr + r * rh + 1.5, cw - 3, rh - 3);
			fillc(cr, P.accent, 0.9);
			cairo_set_line_width(cr, 1.5);
			cairo_stroke(cr);
		}
	}
}

/* ---------------------------------------------------------------- 週／日檢視 */

typedef struct { int idx, smin, emin, col, ncols; } TSeg;

static int cmp_tseg(const void *a, const void *b)
{
	const TSeg *x = a, *y = b;
	if (x->smin != y->smin) return x->smin - y->smin;
	return y->emin - x->emin;
}

static void draw_block(cairo_t *cr, double x, double y, double w, double h, const CalInst *in, int selected, int ghost, const char *override_time)
{
	unsigned col = ev_color(in->e);
	double a = ghost ? 0.7 : 1;
	box(cr, x, y, w, h, 5, ghost ? P.bg : P.bg, 1);
	box(cr, x, y, w, h, 5, chip_bg(col), a);
	cairo_save(cr);
	pm_rrect(cr, x, y, w, h, 5, 5);
	cairo_clip(cr);
	box(cr, x, y, 3.5, h, 0, col, a);
	cairo_restore(cr);
	if (selected) {
		pm_rrect(cr, x + 0.75, y + 0.75, w - 1.5, h - 1.5, 5, 5);
		fillc(cr, col, 1);
		cairo_set_line_width(cr, 1.8);
		cairo_stroke(cr);
	}
	unsigned fg = chip_fg(col);
	char t[48];
	if (override_time) snprintf(t, sizeof t, "%s", override_time);
	else app_fmt_range(in, t, sizeof t);
	if (h >= 34) {
		ptext(cr, x + 8, y + 10, w - 12, ev_title(in->e), fg, 11.5, 1);
		ptext(cr, x + 8, y + 25, w - 12, t, mix(fg, pm_dark ? 0x000000 : 0xffffff, 0.25), 10.5, 0);
		if (h >= 58 && in->e->location) ptext(cr, x + 8, y + 40, w - 12, in->e->location, mix(fg, pm_dark ? 0x000000 : 0xffffff, 0.3), 10.5, 0);
	} else {
		pm_font(cr, 11, 1);
		char one[300];
		snprintf(one, sizeof one, "%s", ev_title(in->e));
		double tw = 0;
		if (w > 120) { char hm[8]; cal_fmt_hhmm(in->s, hm, sizeof hm); tw = ptext(cr, x + 8, y + h / 2, 40, hm, mix(fg, pm_dark ? 0x000000 : 0xffffff, 0.25), 10.5, 0) + 5; }
		ptext(cr, x + 8 + tw, y + h / 2, w - 12 - tw, one, fg, 11.5, 1);
	}
}

static void draw_week(cairo_t *cr, double X, double Y, double Wd, double Ht, int rec)
{
	rec_hits = rec;
	int ncol = view == V_DAY ? 1 : 7;
	int first = view == V_DAY ? cur_day : week_first(cur_day);
	double gutter = 54, colw = (Wd - gutter - 10) / ncol;
	int today = today_day();
	box(cr, X, Y, Wd, Ht, 0, P.bg, 1);
	double hdr = 66;
	/* 標題列 */
	for (int c = 0; c < ncol; c++) {
		int day = first + c, y, m, d;
		cal_civil_from_days(day, &y, &m, &d);
		double cx = X + gutter + c * colw;
		DayInfo di;
		day_info(day, &di);
		int wd = cal_weekday(day);
		if (day == cur_day && ncol > 1) box(cr, cx, Y, colw, hdr, 0, P.accent, pm_dark ? 0.12 : 0.06);
		char nb[16];
		snprintf(nb, sizeof nb, "%d", d);
		pcenter(cr, cx + colw / 2, Y + 13, ncol == 1 ? wd_long(wd) : wd_mid(wd), day == today ? P.accent : wd == 0 || wd == 6 ? P.weekend : P.dim, 11.5, 0);
		if (day == today) box(cr, cx + colw / 2 - 15, Y + 24, 30, 28, 14, P.accent, 1);
		pcenter(cr, cx + colw / 2, Y + 38, nb, day == today ? 0xffffff : di.holiday ? P.hol : P.text, 17, 0);
		if (di.text[0]) pcenter(cr, cx + colw / 2, Y + 58, di.text,
		                        di.holiday ? P.hol : di.makeup_work ? 0xe08a00 : di.term ? P.accent : P.dim, 10.5, di.holiday);
		if (c) vline(cr, cx, Y, hdr, P.line);
		hit_add(cx, Y, colw, hdr, H_CELL, day, 1);
	}
	if (opt_weeknum) {
		int iy;
		char b[24];
		snprintf(b, sizeof b, _("第 %d 週"), cal_iso_week(first + (4 - cal_weekday(first) + 7) % 7, &iy));
		pcenter(cr, X + gutter / 2, Y + 14, b, P.dim, 10, 0);
	}
	/* 全天列 */
	Seg segs[200];
	int ns = 0, maxlane = -1;
	unsigned lanes[40] = { 0 };
	for (int i = 0; i < L.n && ns < 200; i++) {
		const CalInst *in = &L.v[i];
		if (!in->e->allday) continue;
		int fd = inst_first_day(in), ld = inst_last_day(in);
		if (ld < first || fd > first + ncol - 1) continue;
		int sc = MAX(fd, first) - first, ec = MIN(ld, first + ncol - 1) - first;
		unsigned bits = ((1u << (ec + 1)) - 1) & ~((1u << sc) - 1);
		int lane = 0;
		while (lane < 39 && (lanes[lane] & bits)) lane++;
		lanes[lane] |= bits;
		segs[ns++] = (Seg){ i, sc, ec, lane, fd < first, ld > first + ncol - 1 };
		if (lane > maxlane) maxlane = lane;
	}
	int shown = MIN(maxlane + 1, 4);
	int overflow = maxlane + 1 > 4;
	int lane_h = 21;
	double strip = 8 + MAX(1, shown) * lane_h + (overflow ? 0 : 0);
	hline(cr, X, Y + hdr, Wd, P.line);
	if (!(ncol == 1 && 0)) {
		fillc(cr, P.dim, 1);
		pm_font(cr, 10, 0);
		pm_text(cr, X + 8, Y + hdr + 14, _("全天"));
	}
	for (int c = 0; c < ncol; c++) {
		double cx = X + gutter + c * colw;
		if (c) vline(cr, cx, Y + hdr, strip, P.line);
		hit_add(cx, Y + hdr, colw, strip, H_ALLDAY, first + c, 0);
	}
	int hid[7] = { 0 };
	for (int k = 0; k < ns; k++) {
		Seg *sg = &segs[k];
		if (sg->lane >= shown) { for (int c = sg->sc; c <= sg->ec; c++) hid[c]++; continue; }
		const CalInst *in = &L.v[sg->idx];
		double x = X + gutter + sg->sc * colw + 2, w = (sg->ec - sg->sc + 1) * colw - 4, yy = Y + hdr + 4 + sg->lane * lane_h;
		unsigned col = ev_color(in->e);
		pm_rrect(cr, x, yy, w, lane_h - 2, sg->cl ? 0 : 4, sg->cr_ ? 0 : 4);
		fillc(cr, col, 1);
		cairo_fill(cr);
		if (sel_match(in)) { pm_rrect(cr, x + 0.5, yy + 0.5, w - 1, lane_h - 3, 4, 4); fillc(cr, 0xffffff, 1); cairo_set_line_width(cr, 2); cairo_stroke(cr); }
		ptext(cr, x + 6, yy + (lane_h - 2) / 2.0, w - 10, ev_title(in->e), 0xffffff, 11.5, 0);
		hit_add(x, yy, w, lane_h - 2, H_EVENT, sg->idx, 0);
	}
	for (int c = 0; c < ncol; c++)
		if (hid[c]) {
			char b[40];
			snprintf(b, sizeof b, _("+%d"), hid[c]);
			ptext_r(cr, X + gutter + (c + 1) * colw - 6, Y + hdr + strip - 11, 40, b, P.dim, 10.5, 1);
		}
	double ytop = Y + hdr + strip;
	hline(cr, X, ytop, Wd, P.line);
	double vh = Y + Ht - ytop;
	G.hour_h = 48;
	G.x0 = (int)(X + gutter); G.colw = (int)colw; G.ncol = ncol; G.y0 = (int)ytop; G.first_day = first; G.y_top = (int)ytop; G.y_bot = (int)(Y + Ht);
	if (vscroll < 0) {   /* 第一次：捲到今天的上班時間（或現在前一小時） */
		time_t now = time(NULL);
		struct tm tm;
		localtime_r(&now, &tm);
		int h = first <= today && today < first + ncol ? tm.tm_hour - 1 : 7;
		vscroll = MAX(0, h) * G.hour_h;
	}
	clamp_scroll((int)vh);
	cairo_save(cr);
	cairo_rectangle(cr, X, ytop, Wd, vh);
	cairo_clip(cr);
	/* 小時線與標籤 */
	for (int h = 0; h <= 24; h++) {
		double yy = ytop + h * G.hour_h - vscroll;
		if (yy < ytop - 20 || yy > ytop + vh + 20) continue;
		hline(cr, X + gutter - 4, yy, Wd - gutter + 4 - 10, h % 1 == 0 ? mix(P.line, P.bg, pm_dark ? 0.0 : 0.2) : P.line);
		if (h > 0 && h < 24) {
			char b[8];
			snprintf(b, sizeof b, "%02d:00", h);
			ptext_r(cr, X + gutter - 8, yy, 44, b, P.dim, 10.5, 0);
		}
		if (h < 24) {   /* 半點虛線 */
			double hy = yy + G.hour_h / 2.0;
			cairo_rectangle(cr, X + gutter, hy, Wd - gutter - 10, 1);
			fillc(cr, P.line, 0.45);
			cairo_fill(cr);
		}
	}
	for (int c = 0; c < ncol; c++) {
		double cx = X + gutter + c * colw;
		int day = first + c;
		DayInfo di;
		day_info(day, &di);
		if (di.holiday) box(cr, cx, ytop, colw, vh, 0, P.hol, pm_dark ? 0.06 : 0.03);
		if (day == today) box(cr, cx, ytop, colw, vh, 0, P.accent, pm_dark ? 0.07 : 0.035);
		vline(cr, cx, ytop, vh, P.line);
		hit_add(cx, ytop, colw, vh, H_GRID, day, c);
	}
	vline(cr, X + gutter + ncol * colw, ytop, vh, P.line);
	/* 每天的行程區塊 */
	for (int c = 0; c < ncol; c++) {
		int day = first + c;
		double cx = X + gutter + c * colw;
		TSeg ts[200];
		int nt = 0;
		time_t d0 = cal_local_midnight(day), d1 = cal_local_midnight(day + 1);
		for (int i = 0; i < L.n && nt < 200; i++) {
			const CalInst *in = &L.v[i];
			if (in->e->allday) continue;
			time_t s = in->s, t = in->t;
			if (t <= s) t = s + 15 * 60;
			if (s >= d1 || t <= d0) continue;
			if (s < d0) s = d0;
			if (t > d1) t = d1;
			int sm = (int)((s - d0) / 60), em = (int)((t - d0) / 60);
			if (d1 - d0 != 86400 && t == d1) em = (int)((d1 - d0) / 60);
			ts[nt++] = (TSeg){ i, sm, MAX(em, sm + 15), 0, 1 };
		}
		qsort(ts, nt, sizeof(TSeg), cmp_tseg);
		/* 把重疊的排成幾欄 */
		for (int a = 0; a < nt;) {
			int b = a, maxend = ts[a].emin;
			int ends[16] = { 0 };
			int ncols = 0;
			while (b < nt && ts[b].smin < maxend) {
				int col = 0;
				while (col < 15 && ends[col] > ts[b].smin) col++;
				ends[col] = ts[b].emin;
				ts[b].col = col;
				if (col + 1 > ncols) ncols = col + 1;
				if (ts[b].emin > maxend) maxend = ts[b].emin;
				b++;
			}
			for (int k = a; k < b; k++) ts[k].ncols = ncols;
			a = b;
		}
		for (int k = 0; k < nt; k++) {
			const CalInst *in = &L.v[ts[k].idx];
			double w = (colw - 8) / ts[k].ncols, x = cx + 3 + ts[k].col * w;
			double y1 = ytop + ts[k].smin * G.hour_h / 60.0 - vscroll, h = MAX(18.0, (ts[k].emin - ts[k].smin) * G.hour_h / 60.0) - 1;
			int ghosted = rec && (dr.mode == DR_MOVE || dr.mode == DR_RESIZE) && dr.moved && !strcmp(dr.uid, in->e->uid) && dr.start == in->s;
			draw_block(cr, x, y1, w - 2, h, in, sel_match(in), ghosted ? 0 : 0, NULL);
			if (ghosted) box(cr, x, y1, w - 2, h, 5, P.bg, 0.55);
			hit_add(x, y1, w - 2, h, H_EVENT, ts[k].idx, c);
			if (h > 24) hit_add(x, y1 + h - 6, w - 2, 7, H_RESIZE, ts[k].idx, c);
		}
	}
	/* 現在時刻 */
	if (today >= first && today < first + ncol) {
		time_t now = time(NULL);
		double yy = ytop + (now - cal_local_midnight(today)) / 60.0 * G.hour_h / 60.0 - vscroll;
		double cx = X + gutter + (today - first) * colw;
		box(cr, cx, yy - 1, colw, 2, 0, 0xff3b30, 1);
		box(cr, cx - 4, yy - 4, 8, 8, 4, 0xff3b30, 1);
	}
	/* 拖曳的預覽 */
	if (rec && dr.moved && dr.in_grid) {
		if (dr.mode == DR_CREATE) {
			int a = MIN(dr.min0, dr.min1), b = MAX(dr.min0, dr.min1);
			if (a == b) b = a + 30;
			double cx = X + gutter + (dr.day0 - first) * colw;
			if (dr.day0 >= first && dr.day0 < first + ncol) {
				double y1 = ytop + a * G.hour_h / 60.0 - vscroll, h = (b - a) * G.hour_h / 60.0;
				box(cr, cx + 3, y1, colw - 8, h, 5, P.accent, 0.35);
				pm_rrect(cr, cx + 3.5, y1 + 0.5, colw - 9, h - 1, 5, 5);
				fillc(cr, P.accent, 1);
				cairo_set_line_width(cr, 1.5);
				cairo_stroke(cr);
				char t[24];
				snprintf(t, sizeof t, "%02d:%02d–%02d:%02d", a / 60, a % 60, b / 60 % 24, b % 60);
				ptext(cr, cx + 9, y1 + 10, colw - 16, t, P.accent, 11, 1);
			}
		} else if (dr.mode == DR_MOVE || dr.mode == DR_RESIZE) {
			int dur = (int)((dr.end - dr.start) / 60);
			int smin, emin, day;
			if (dr.mode == DR_MOVE) { smin = dr.min1 - dr.grab_off; smin = (smin + 7) / 15 * 15; if (smin < 0) smin = 0; emin = smin + dur; day = dr.day1; }
			else {
				struct tm tm; localtime_r(&dr.start, &tm);
				smin = tm.tm_hour * 60 + tm.tm_min; day = cal_local_day(dr.start);
				emin = MAX(smin + 15, dr.min1);
			}
			if (day >= first && day < first + ncol) {
				double cx = X + gutter + (day - first) * colw;
				double y1 = ytop + smin * G.hour_h / 60.0 - vscroll, h = MAX(18.0, (emin - smin) * G.hour_h / 60.0);
				CalInst fake = { .e = NULL };
				int ci = dr.ci;
				(void)fake; (void)ci;
				box(cr, cx + 3, y1, colw - 8, h, 5, P.accent, 0.3);
				pm_rrect(cr, cx + 3.5, y1 + 0.5, colw - 9, h - 1, 5, 5);
				fillc(cr, P.accent, 1);
				cairo_set_line_width(cr, 1.8);
				cairo_stroke(cr);
				char t[24];
				snprintf(t, sizeof t, "%02d:%02d–%02d:%02d", smin / 60 % 24, smin % 60, emin / 60 % 24, emin % 60);
				ptext(cr, cx + 9, y1 + 10, colw - 16, t, P.accent, 11, 1);
			}
		}
	}
	cairo_restore(cr);
	/* 捲軸 */
	double total = 24 * G.hour_h;
	if (total > vh) {
		double bh = MAX(24.0, vh * vh / total), by = ytop + (vh - bh) * vscroll / (total - vh);
		box(cr, X + Wd - 7, by, 4, bh, 2, P.dim, 0.4);
	}
}

/* 重複行程的小圖示（兩個繞圈的箭頭） */
static void draw_repeat_icon(cairo_t *cr, double cx, double cy, unsigned col)
{
	fillc(cr, col, 1);
	cairo_set_line_width(cr, 1.5);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_new_path(cr);
	cairo_arc(cr, cx, cy, 4.5, -0.4, 3.9);
	cairo_stroke(cr);
	cairo_move_to(cr, cx + 5.8, cy - 3.6);
	cairo_line_to(cr, cx + 4.2, cy - 0.6);
	cairo_line_to(cr, cx + 7.2, cy - 1);
	cairo_close_path(cr);
	cairo_fill(cr);
}

/* ---------------------------------------------------------------- 議程檢視 */

static int agenda_total;

static void draw_agenda(cairo_t *cr, double X, double Y, double Wd, double Ht, int rec)
{
	rec_hits = rec;
	box(cr, X, Y, Wd, Ht, 0, P.bg, 1);
	cairo_save(cr);
	cairo_rectangle(cr, X, Y, Wd, Ht);
	cairo_clip(cr);
	int y = (int)Y + 8 - agenda_scroll, today = today_day();
	int i = 0, shown_days = 0;
	double pad = 24;
	for (int day = cur_day; day < L_to && shown_days < 90; day++) {
		int first_i = i;
		while (i < L.n && inst_first_day(&L.v[i]) < day) i++;   /* 跨日的開頭在前面的天（已經顯示過） */
		(void)first_i;
		/* 這天的行程：開始日是這天，或（全天／跨日）在 cur_day 之前就開始而 day == cur_day */
		int idxs[400], n = 0;
		for (int k = 0; k < L.n && n < 400; k++) {
			int fd = inst_first_day(&L.v[k]), ld = inst_last_day(&L.v[k]);
			if (day >= fd && day <= ld && (day == fd || day == cur_day)) idxs[n++] = k;
		}
		DayInfo di;
		day_info(day, &di);
		if (!n && !(di.holiday && day < cur_day + 60)) continue;
		shown_days++;
		int yy, mm, dd;
		cal_civil_from_days(day, &yy, &mm, &dd);
		char head[120];
		snprintf(head, sizeof head, _("%d 月 %d 日　%s"), mm, dd, wd_long(cal_weekday(day)));
		unsigned hc = day == today ? P.accent : P.text;
		if (y > Y - 60 && y < Y + Ht + 20) {
			box(cr, X + pad, y + 8, Wd - 2 * pad, 28, 0, P.bg, 0);
			double w = ptext(cr, X + pad, y + 18, Wd - 2 * pad, head, hc, 14, 1);
			if (day == today) ptext(cr, X + pad + w + 10, y + 18, 60, _("今天"), P.accent, 11.5, 0);
			if (di.text[0]) ptext_r(cr, X + Wd - pad, y + 18, 200, di.text, di.holiday ? P.hol : P.dim, 11.5, di.holiday);
			hline(cr, X + pad, y + 34, Wd - 2 * pad, P.line);
		}
		y += 40;
		if (!n && di.holiday) {
			y += 4;
		}
		for (int k = 0; k < n; k++) {
			const CalInst *in = &L.v[idxs[k]];
			if (y > Y - 60 && y < Y + Ht + 10) {
				int selected = sel_match(in);
				if (selected) box(cr, X + pad - 8, y - 2, Wd - 2 * pad + 16, 44, 8, P.accent, pm_dark ? 0.22 : 0.12);
				unsigned col = ev_color(in->e);
				box(cr, X + pad, y + 2, 4, 36, 2, col, 1);
				char t[48];
				app_fmt_range(in, t, sizeof t);
				if (in->e->allday && inst_last_day(in) > inst_first_day(in)) {
					int a, b, c2, a2, b2, c3;
					cal_civil_from_days(in->sday, &a, &b, &c2);
					cal_civil_from_days(in->eday - 1, &a2, &b2, &c3);
					snprintf(t, sizeof t, "%d/%d–%d/%d", b, c2, b2, c3);
				}
				ptext(cr, X + pad + 14, y + 12, 104, t, P.dim, 12, 0);
				double tw = ptext(cr, X + pad + 124, y + 12, Wd - 2 * pad - 260, ev_title(in->e), P.text, 13, 1);
				if (in->recur || in->e->rrule) draw_repeat_icon(cr, X + pad + 134 + tw, y + 12, P.dim);
				if (in->e->location && *in->e->location) ptext(cr, X + pad + 124, y + 29, Wd - 2 * pad - 260, in->e->location, P.dim, 11.5, 0);
				else if (in->e->desc && *in->e->desc) {
					char one[200];
					snprintf(one, sizeof one, "%.*s", (int)strcspn(in->e->desc, "\n"), in->e->desc);
					ptext(cr, X + pad + 124, y + 29, Wd - 2 * pad - 260, one, P.dim, 11.5, 0);
				}
				ptext_r(cr, X + Wd - pad - 4, y + 12, 140, g_cals[in->e->cal].name, P.dim, 11, 0);
				box(cr, X + Wd - pad - 14 - 0, y + 24, 0, 0, 0, col, 0);
				hit_add(X + pad - 8, y - 2, Wd - 2 * pad + 16, 44, H_AGENDA, idxs[k], day);
			}
			y += 46;
		}
		y += 6;
	}
	if (!shown_days) {
		pcenter(cr, X + Wd / 2, Y + Ht / 2 - 10, _("沒有即將到來的行程"), P.dim, 15, 0);
		pcenter(cr, X + Wd / 2, Y + Ht / 2 + 16, _("按 N 或右上角的「＋」新增行程"), P.dim, 12, 0);
	}
	agenda_total = y + agenda_scroll - (int)Y + 12;
	cairo_restore(cr);
	int maxs = MAX(0, agenda_total - (int)Ht);
	if (agenda_scroll > maxs) agenda_scroll = maxs;
	if (agenda_scroll < 0) agenda_scroll = 0;
	if (maxs > 0) {
		double bh = MAX(24.0, Ht * Ht / agenda_total), by = Y + (Ht - bh) * agenda_scroll / maxs;
		box(cr, X + Wd - 7, by, 4, bh, 2, P.dim, 0.4);
	}
}

/* ---------------------------------------------------------------- 標題列與側欄 */

static int W_, H_, side_w;
enum { TB_H = 56 };

static void title_text(char *out, size_t n)
{
	char a[96], b[96];
	switch (view) {
	case V_MONTH: strf_day(out, n, _("%Y 年 %-m 月"), cur_day); break;
	case V_WEEK: {
		int f = week_first(cur_day);
		strf_day(a, sizeof a, _("%Y 年 %-m 月 %-d 日"), f);
		strf_day(b, sizeof b, _("%-m 月 %-d 日"), f + 6);
		snprintf(out, n, "%s – %s", a, b);
		break;
	}
	case V_DAY:
		strf_day(a, sizeof a, _("%Y 年 %-m 月 %-d 日"), cur_day);
		snprintf(out, n, "%s　%s", a, wd_long(cal_weekday(cur_day)));
		break;
	default:
		strf_day(a, sizeof a, _("%Y 年 %-m 月 %-d 日"), cur_day);
		snprintf(out, n, _("%s 起的行程"), a);
	}
}

static double btn(cairo_t *cr, double x, double y, double w, double h, const char *label, int kind, int hkind, int ha, double size)
{
	/* kind：0 一般、1 主要（強調色） */
	pm_rrect(cr, x, y, w, h, 7, 7);
	if (kind == 1) fillc(cr, P.accent, 1);
	else fillc(cr, pm_dark ? 0x3a3a3c : 0xececf0, 1);
	cairo_fill(cr);
	pcenter(cr, x + w / 2, y + h / 2, label, kind == 1 ? 0xffffff : P.text, size, 0);
	hit_add(x, y, w, h, hkind, ha, 0);
	return x + w;
}

static void draw_icon_search(cairo_t *cr, double cx, double cy, unsigned col)
{
	fillc(cr, col, 1);
	cairo_set_line_width(cr, 1.8);
	cairo_arc(cr, cx - 1.5, cy - 1.5, 5.2, 0, 2 * M_PI);
	cairo_stroke(cr);
	cairo_move_to(cr, cx + 2.5, cy + 2.5);
	cairo_line_to(cr, cx + 7, cy + 7);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_stroke(cr);
}

static void draw_toolbar(cairo_t *cr, double X, double Wd)
{
	box(cr, X, 0, Wd, TB_H, 0, P.bg, 1);
	hline(cr, X, TB_H - 1, Wd, P.line);
	double y = 13, h = 30, x = X + 14;
	/* 上一個、今天、下一個 */
	btn(cr, x, y, 30, h, "‹", 0, H_PREV, 0, 18);
	double x2 = btn(cr, x + 34, y, 58, h, _("今天"), 0, H_TODAY, 0, 13);
	btn(cr, x2 + 4, y, 30, h, "›", 0, H_NEXT, 0, 18);
	double tx = x2 + 4 + 30 + 18;
	/* 右邊：檢視切換、新增、搜尋、選單 */
	double r = X + Wd - 14;
	btn(cr, r - 32, y, 32, h, "⋯", 0, H_MENU, 0, 16);
	r -= 36;
	pm_rrect(cr, r - 32, y, 32, h, 7, 7);
	fillc(cr, pm_dark ? 0x3a3a3c : 0xececf0, 1);
	cairo_fill(cr);
	draw_icon_search(cr, r - 16, y + h / 2, P.text);
	hit_add(r - 32, y, 32, h, H_SEARCH, 0, 0);
	r -= 36;
	pm_font(cr, 13, 0);
	const char *nl = _("＋ 新增");
	double nw = pm_textw(cr, nl) + 28;
	btn(cr, r - nw, y, nw, h, nl, 1, H_NEW, 0, 13);
	r -= nw + 10;
	const char *vn[4] = { _("{檢視}月"), _("{檢視}週"), _("{檢視}日"), _("議程") };
	double vw[4], tot = 0;
	for (int i = 0; i < 4; i++) { vw[i] = i == 3 ? 58 : 44; tot += vw[i]; }
	double vx = r - tot;
	pm_rrect(cr, vx, y, tot, h, 8, 8);
	fillc(cr, pm_dark ? 0x3a3a3c : 0xececf0, 1);
	cairo_fill(cr);
	double cx = vx;
	for (int i = 0; i < 4; i++) {
		if (view == i) {
			pm_rrect(cr, cx + 2, y + 2, vw[i] - 4, h - 4, 6, 6);
			fillc(cr, pm_dark ? 0x636366 : 0xffffff, 1);
			cairo_fill(cr);
		}
		pcenter(cr, cx + vw[i] / 2, y + h / 2, vn[i], P.text, 13, view == i);
		hit_add(cx, y, vw[i], h, H_VIEW, i, 0);
		cx += vw[i];
	}
	char t[160];
	title_text(t, sizeof t);
	double avail = vx - 14 - tx;
	if (avail > 60) ptext(cr, tx, TB_H / 2.0 - 1, avail, t, P.text, 18, 1);
}

static void draw_sidebar(cairo_t *cr, double Ht)
{
	box(cr, 0, 0, side_w, Ht, 0, P.side, 1);
	vline(cr, side_w - 1, 0, Ht, P.line);
	/* 迷你月曆 */
	int y0, m0, d0;
	cal_civil_from_days(cur_day, &y0, &m0, &d0);
	int first = cal_days_from_civil(y0, m0, 1), start = week_first(first);
	int today = today_day();
	double cw = 28, mx0 = (side_w - 7 * cw) / 2, y = 14;
	char t[64];
	strf_day(t, sizeof t, _("%Y 年 %-m 月"), cur_day);
	ptext(cr, mx0 + 4, y + 12, 120, t, P.text, 14, 1);
	btn(cr, side_w - mx0 - 62, y, 28, 24, "‹", 0, H_MINI_PREV, 0, 16);
	btn(cr, side_w - mx0 - 30, y, 28, 24, "›", 0, H_MINI_NEXT, 0, 16);
	y += 34;
	for (int c = 0; c < 7; c++) pcenter(cr, mx0 + c * cw + cw / 2, y + 8, wd_short((week_start + c) % 7), P.dim, 11, 0);
	y += 20;
	for (int r = 0; r < 6; r++)
		for (int c = 0; c < 7; c++) {
			int day = start + r * 7 + c, yy, mm, dd;
			cal_civil_from_days(day, &yy, &mm, &dd);
			double cx = mx0 + c * cw, cy = y + r * 26;
			int inm = mm == m0;
			if (day == cur_day && day != today) box(cr, cx + 2, cy + 1, cw - 4, 24, 12, P.accent, pm_dark ? 0.35 : 0.2);
			if (day == today) box(cr, cx + 2, cy + 1, cw - 4, 24, 12, P.accent, 1);
			char nb[8];
			snprintf(nb, sizeof nb, "%d", dd);
			DayInfo di;
			unsigned col = day == today ? 0xffffff : !inm ? mix(P.dim, P.side, 0.45) : P.text;
			if (inm && day != today) { day_info(day, &di); if (di.holiday) col = P.hol; }
			pcenter(cr, cx + cw / 2, cy + 13, nb, col, 12, day == today);
			if (day - start >= 0 && day - start < 42 && marks[day - mini_first] && day != today) box(cr, cx + cw / 2 - 1.5, cy + 22, 3, 3, 1.5, inm ? P.dim : mix(P.dim, P.side, 0.5), 1);
			hit_add(cx, cy, cw, 26, H_MINI_DAY, day, 0);
		}
	y += 6 * 26 + 14;
	/* 行事曆清單 */
	ptext(cr, 18, y + 8, side_w - 36, _("{清單}行事曆"), P.dim, 11.5, 1);
	y += 22;
	for (int i = 0; i < g_ncal; i++) {
		CalCal *c = &g_cals[i];
		double cy = y + i * 28;
		if (cy + 28 > Ht - 100) break;
		int on = c->visible;
		box(cr, 18, cy + 7, 14, 14, 7, c->color, on ? 1 : 0.0);
		pm_rrect(cr, 18.75, cy + 7.75, 12.5, 12.5, 6.25, 6.25);
		fillc(cr, c->color, 1);
		cairo_set_line_width(cr, 1.6);
		cairo_stroke(cr);
		if (on) {
			cairo_set_line_width(cr, 1.8);
			cairo_move_to(cr, 21.5, cy + 14.5);
			cairo_line_to(cr, 24.5, cy + 17.5);
			cairo_line_to(cr, 29, cy + 11.5);
			fillc(cr, 0xffffff, 1);
			cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
			cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
			cairo_stroke(cr);
		}
		ptext(cr, 40, cy + 14, side_w - 40 - (c->remote && *c->remote ? 36 : 16), c->name, on ? P.text : P.dim, 13, 0);
		if (c->remote && *c->remote) ptext_r(cr, side_w - 14, cy + 14, 30, "CalDAV", P.dim, 8.5, 0);
		hit_add(8, cy, side_w - 16, 28, H_CAL, i, 0);
	}
	double ay = y + g_ncal * 28;
	if (ay + 28 < Ht - 90) {
		ptext(cr, 18, ay + 14, side_w - 30, _("＋ 新增行事曆"), P.accent, 12.5, 0);
		hit_add(8, ay, side_w - 16, 28, H_CAL_ADD, 0, 0);
	}
	/* 底部：狀態與設定 */
	if (status[0] && time(NULL) < status_until) {
		pm_font(cr, 11, 0);
		char b[240];
		pm_ellipsize(cr, status, side_w - 30, b, sizeof b);
		fillc(cr, P.dim, 1);
		pm_text(cr, 16, Ht - 56, b);
	}
	hline(cr, 12, Ht - 44, side_w - 24, P.line);
	ptext(cr, 18, Ht - 22, side_w - 90, _("{行事曆}設定"), P.text, 12.5, 0);
	hit_add(8, Ht - 40, 90, 36, H_SETTINGS, 0, 0);
	int have_remote = 0;
	for (int i = 0; i < g_ncal; i++) if (g_cals[i].remote && *g_cals[i].remote) have_remote = 1;
	if (have_remote) {
		ptext_r(cr, side_w - 16, Ht - 22, 80, _("立即同步"), P.accent, 12.5, 0);
		hit_add(side_w - 100, Ht - 40, 92, 36, H_SYNC, 0, 0);
	}
}

/* ---------------------------------------------------------------- 選單與指令 */

enum { C_NONE, C_EDIT, C_COPY, C_DUP, C_DEL, C_COLOR, C_NEW_HERE, C_PASTE, C_TODAY, C_CAL_EDIT, C_CAL_COLOR, C_CAL_SOLO, C_CAL_EXPORT,
       C_CAL_DELETE, C_CAL_NEW, C_IMPORT, C_EXPORT, C_PDF, C_SETTINGS, C_SYNC, C_VIEW0, C_VIEW1, C_VIEW2, C_VIEW3, C_SIDEBAR, C_NEW_ALLDAY };
static int pending;
static struct { char uid[400]; time_t start; int has_rid; time_t rid; int day, minute, ci; } ctx;

static void mi_cmd(const Arg *a) { pending = a->i; }


/* 依目前的選取找出那一筆（回傳實體，in 填好） */
static int find_selected(CalInst *out)
{
	if (!sel_on) return 0;
	for (int i = 0; i < L.n; i++) if (sel_match(&L.v[i])) { *out = L.v[i]; return 1; }
	return 0;
}

static void export_cal_dialog(int ci);
static void delete_calendar(int ci);

static void run_pending(void)
{
	int c = pending;
	pending = 0;
	if (!c) return;
	CalInst in;
	switch (c) {
	case C_EDIT: if (find_selected(&in)) do_edit_instance(&in); break;
	case C_COPY: if (find_selected(&in)) do_copy_instance(&in); break;
	case C_DUP: if (find_selected(&in)) do_duplicate(&in); break;
	case C_DEL: if (find_selected(&in)) do_delete_instance(&in); break;
	case C_COLOR: if (find_selected(&in)) do_pick_color(in.e->cal); break;
	case C_NEW_HERE: do_new_event(ctx.day, ctx.minute, ctx.minute < 0, ctx.day); break;
	case C_NEW_ALLDAY: do_new_event(ctx.day, -1, 1, ctx.day); break;
	case C_PASTE: do_paste(ctx.day, ctx.minute); break;
	case C_TODAY: cur_day = today_day(); vscroll = -1; break;
	case C_CAL_EDIT: do_cal_dialog(ctx.ci); break;
	case C_CAL_COLOR: do_pick_color(ctx.ci); break;
	case C_CAL_SOLO:
		for (int i = 0; i < g_ncal; i++) g_cals[i].visible = i == ctx.ci;
		app_save_hidden_to_conf();
		invalidate();
		break;
	case C_CAL_EXPORT: export_cal_dialog(ctx.ci); break;
	case C_CAL_DELETE: delete_calendar(ctx.ci); break;
	case C_CAL_NEW: do_new_calendar(); break;
	case C_IMPORT: do_import_dialog(NULL); break;
	case C_EXPORT: export_cal_dialog(-1); break;
	case C_PDF: do_export_pdf(); break;
	case C_SETTINGS: do_settings(); break;
	case C_SYNC: do_sync(); break;
	case C_VIEW0: case C_VIEW1: case C_VIEW2: case C_VIEW3: view = c - C_VIEW0; pm_conf_set_int("calendar.view", view); dirty = 1; break;
	case C_SIDEBAR: sidebar_on = !sidebar_on; pm_conf_set_int("calendar.sidebar", sidebar_on); break;
	}
}

static void context_menu(PmUI *u, int x, int y)
{
	const Hit *h = hit_at(x, y);
	if (!h) return;
	u->mx = x + 22; u->my = y + 12;
	memset(&ctx, 0, sizeof ctx);
	ctx.ci = 0;
	if (h->kind == H_EVENT || h->kind == H_RESIZE || h->kind == H_AGENDA) {
		if (h->a < 0 || h->a >= L.n) return;
		sel_set(&L.v[h->a]);
		MenuItem m[] = {
			{ "編輯\tEnter", mi_cmd, { .i = C_EDIT } },
			{ "複製\tCtrl+C", mi_cmd, { .i = C_COPY } },
			{ "建立副本\tCtrl+D", mi_cmd, { .i = C_DUP } },
			{ "刪除\tDelete", mi_cmd, { .i = C_DEL } },
			{ NULL, NULL, { 0 } },
			{ "更換行事曆顏色…", mi_cmd, { .i = C_COLOR } },
		};
		pm_ui_menu(u, m, LEN(m));
	} else if (h->kind == H_CAL) {
		ctx.ci = h->a;
		MenuItem m[] = {
			{ "編輯行事曆…", mi_cmd, { .i = C_CAL_EDIT } },
			{ "更換顏色…", mi_cmd, { .i = C_CAL_COLOR } },
			{ "只顯示這個行事曆", mi_cmd, { .i = C_CAL_SOLO } },
			{ "匯出為 .ics…", mi_cmd, { .i = C_CAL_EXPORT } },
			{ NULL, NULL, { 0 } },
			{ "刪除行事曆…", g_ncal > 1 ? mi_cmd : pm_menu_off, { .i = C_CAL_DELETE } },
		};
		pm_ui_menu(u, m, LEN(m));
	} else if (h->kind == H_CELL || h->kind == H_GRID || h->kind == H_ALLDAY || h->kind == H_MINI_DAY || h->kind == H_MORE) {
		ctx.day = h->a;
		ctx.minute = h->kind == H_GRID ? minute_at_floor(y, 30) : -1;
		if (h->kind == H_GRID) cur_day = h->a;
		else if (h->kind != H_MINI_DAY) cur_day = h->a;
		MenuItem m[] = {
			{ "在此新增行程", mi_cmd, { .i = C_NEW_HERE } },
			{ "新增全天行程", mi_cmd, { .i = C_NEW_ALLDAY } },
			{ "貼上行程\tCtrl+V", clip_on ? mi_cmd : pm_menu_off, { .i = C_PASTE } },
			{ NULL, NULL, { 0 } },
			{ "前往今天\tT", mi_cmd, { .i = C_TODAY } },
		};
		pm_ui_menu(u, m, LEN(m));
	} else if (h->kind == H_SETTINGS || h->kind == H_SIDEBAR) {
		MenuItem m[] = { { "新增行事曆…", mi_cmd, { .i = C_CAL_NEW } }, { "設定…", mi_cmd, { .i = C_SETTINGS } } };
		pm_ui_menu(u, m, LEN(m));
	} else return;
	run_pending();
}

static void main_menu(PmUI *u, int x, int y)
{
	u->mx = x; u->my = y;
	MenuItem m[] = {
		{ "匯入 .ics…", mi_cmd, { .i = C_IMPORT } },
		{ "匯出行事曆…", mi_cmd, { .i = C_EXPORT } },
		{ "匯出本月為 PDF…\tCtrl+P", mi_cmd, { .i = C_PDF } },
		{ NULL, NULL, { 0 } },
		{ sidebar_on ? "隱藏側欄" : "顯示側欄", mi_cmd, { .i = C_SIDEBAR } },
		{ "立即同步 CalDAV", mi_cmd, { .i = C_SYNC } },
		{ "設定…\tCtrl+,", mi_cmd, { .i = C_SETTINGS } },
	};
	pm_ui_menu(u, m, LEN(m));
	run_pending();
}

/* ---------------------------------------------------------------- 輸入 */

static void nav(int dir)
{
	switch (view) {
	case V_MONTH: cur_day = add_months(cur_day, dir); break;
	case V_WEEK: cur_day += 7 * dir; break;
	case V_DAY: cur_day += dir; break;
	default: cur_day += 7 * dir; agenda_scroll = 0;
	}
}

static void set_view(int v)
{
	view = v;
	pm_conf_set_int("calendar.view", view);
	dirty = 1;
	agenda_scroll = 0;
}

static void drag_update(PmUI *u)
{
	int mx = u->mx, my = u->my;
	if (!dr.moved && (abs(mx - dr.x0) > 4 || abs(my - dr.y0) > 4)) {
		dr.moved = 1;
		if (dr.mode == DR_PEND) dr.mode = DR_MOVE;
	}
	if (!dr.moved) return;
	if (dr.in_grid) {
		int c = CLAMP((mx - G.x0) / MAX(1, G.colw), 0, G.ncol - 1);
		dr.day1 = G.first_day + c;
		dr.min1 = dr.mode == DR_CREATE ? minute_at(my, 15) : minute_at(my, 15);
		if (dr.mode == DR_MOVE) dr.min1 = (int)((my - G.y0 + vscroll) * 60.0 / G.hour_h);   /* 移動：不先對齊，扣掉抓取點之後再對齊 */
		if (my < G.y_top + 18) vscroll -= 10;
		if (my > G.y_bot - 18) vscroll += 10;
		if (dr.mode == DR_CREATE) dr.day1 = dr.day0;   /* 時間格只能在同一天裡拖 */
	} else if (dr.allday_row) {
		int c = CLAMP((mx - G.x0) / MAX(1, G.colw), 0, G.ncol - 1);
		dr.day1 = G.first_day + c;
	} else dr.day1 = month_day_at(mx, my);
}

static void start_create(int in_grid, int day, int min, int allday_row, int mx, int my)
{
	dr_reset();
	dr.mode = DR_CREATE;
	dr.in_grid = in_grid; dr.allday_row = allday_row;
	dr.day0 = dr.day1 = day;
	dr.min0 = dr.min1 = min;
	dr.x0 = mx; dr.y0 = my;
}

static void start_event_drag(const CalInst *in, int mode, int in_grid, int mx, int my)
{
	dr_reset();
	dr.mode = mode == DR_RESIZE ? DR_RESIZE : DR_PEND;
	if (mode == DR_RESIZE) dr.mode = DR_RESIZE;
	dr.in_grid = in_grid;
	dr.x0 = mx; dr.y0 = my;
	snprintf(dr.uid, sizeof dr.uid, "%s", in->e->uid);
	dr.start = in->s; dr.end = in->t;
	dr.has_rid = in->e->has_recurid;
	dr.sday = in->e->allday ? in->sday : cal_local_day(in->s);
	dr.eday = in->e->allday ? in->eday : inst_last_day(in) + 1;
	dr.allday = in->e->allday;
	dr.ci = in->e->cal;
	if (in_grid) {
		int c = CLAMP((mx - G.x0) / MAX(1, G.colw), 0, G.ncol - 1);
		dr.day0 = dr.day1 = G.first_day + c;
		int pm_min = (int)((my - G.y0 + vscroll) * 60.0 / G.hour_h);
		int sm = (int)((in->s - cal_local_midnight(dr.day0)) / 60);
		if (sm < 0) sm = 0;
		dr.min0 = dr.min1 = pm_min;
		dr.grab_off = pm_min - sm;
	} else {
		dr.allday_row = in->e->allday && (view == V_WEEK || view == V_DAY);
		dr.day0 = dr.day1 = dr.allday_row ? G.first_day + CLAMP((mx - G.x0) / MAX(1, G.colw), 0, G.ncol - 1) : month_day_at(mx, my);
	}
}

static void press(PmUI *u)
{
	int mx = u->mx, my = u->my;
	const Hit *h = hit_at(mx, my);
	if (!h) return;
	u->claimed = 1;
	switch (h->kind) {
	case H_TODAY: cur_day = today_day(); vscroll = -1; agenda_scroll = 0; break;
	case H_PREV: nav(-1); break;
	case H_NEXT: nav(1); break;
	case H_VIEW: set_view(h->a); break;
	case H_NEW: {
		int minute = -1;
		time_t now = time(NULL);
		struct tm tm;
		localtime_r(&now, &tm);
		minute = cur_day == today_day() ? MIN(23 * 60, (tm.tm_hour + 1) * 60) : 9 * 60;
		do_new_event(cur_day, minute, 0, cur_day);
		break;
	}
	case H_SEARCH: do_search(); break;
	case H_MENU: main_menu(u, mx, my + 14); break;
	case H_MINI_DAY: cur_day = h->a; break;
	case H_MINI_PREV: cur_day = add_months(cur_day, -1); break;
	case H_MINI_NEXT: cur_day = add_months(cur_day, 1); break;
	case H_CAL:
		g_cals[h->a].visible = !g_cals[h->a].visible;
		app_save_hidden_to_conf();
		dirty = 1;
		break;
	case H_CAL_ADD: do_new_calendar(); break;
	case H_SETTINGS: do_settings(); break;
	case H_SYNC: do_sync(); break;
	case H_MORE: cur_day = h->a; view = V_DAY; dirty = 1; break;
	case H_CELL:
		cur_day = h->a;
		if (h->b == 1) { if (u->dbl) { view = V_DAY; dirty = 1; } break; }
		if (u->dbl) { do_new_event(h->a, 9 * 60, 0, h->a); break; }
		start_create(0, h->a, 0, 0, mx, my);
		break;
	case H_GRID:
		cur_day = view == V_DAY ? cur_day : h->a;
		if (view == V_WEEK && cur_day != h->a) cur_day = h->a;
		if (u->dbl) { do_new_event(h->a, minute_at_floor(my, 30), 0, h->a); break; }
		start_create(1, h->a, minute_at_floor(my, 15), 0, mx, my);
		break;
	case H_ALLDAY:
		cur_day = h->a;
		if (u->dbl) { do_new_event(h->a, -1, 1, h->a); break; }
		start_create(0, h->a, 0, 1, mx, my);
		break;
	case H_EVENT: case H_RESIZE: case H_AGENDA: {
		if (h->a < 0 || h->a >= L.n) break;
		CalInst in = L.v[h->a];
		sel_set(&in);
		int d = h->kind == H_AGENDA ? h->b : in.e->allday ? in.sday : cal_local_day(in.s);
		if (view != V_AGENDA) { if (view == V_MONTH) cur_day = cur_day; else cur_day = cur_day; }
		(void)d;
		if (u->dbl) { do_edit_instance(&in); break; }
		if (h->kind == H_AGENDA) break;
		int in_grid = (view == V_WEEK || view == V_DAY) && !in.e->allday;
		start_event_drag(&in, h->kind == H_RESIZE ? DR_RESIZE : DR_PEND, in_grid, mx, my);
		break;
	}
	}
	dirty = dirty || 0;
}

static void release(PmUI *u)
{
	(void)u;
	int mode = dr.mode, moved = dr.moved;
	if (mode == DR_CREATE && moved) {
		if (dr.in_grid) {
			int a = MIN(dr.min0, dr.min1), b = MAX(dr.min0, dr.min1);
			if (b - a < 15) b = a + 30;
			int day = dr.day0;
			dr_reset();
			create_end_min = b;
			do_new_event(day, a, 0, day);
			return;
		}
		int a = MIN(dr.day0, dr.day1), b = MAX(dr.day0, dr.day1);
		int allday_row = dr.allday_row;
		dr_reset();
		if (a == b && !allday_row) return;
		do_new_event(a, -1, 1, b);
		return;
	}
	if ((mode == DR_MOVE || mode == DR_RESIZE) && moved) { apply_drag(); }
	dr_reset();
}

static void handle_key(PmUI *u)
{
	KeySym k = u->key;
	int ctrl = u->keystate & ControlMask;
	CalInst in;
	if (ctrl) {
		switch (k) {
		case XK_1: set_view(V_MONTH); break;
		case XK_2: set_view(V_WEEK); break;
		case XK_3: set_view(V_DAY); break;
		case XK_4: set_view(V_AGENDA); break;
		case XK_f: case XK_F: do_search(); break;
		case XK_n: case XK_N: do_new_event(cur_day, 9 * 60, 0, cur_day); break;
		case XK_c: if (find_selected(&in)) do_copy_instance(&in); break;
		case XK_v: do_paste(cur_day, 9 * 60); break;
		case XK_d: if (find_selected(&in)) do_duplicate(&in); break;
		case XK_o: case XK_i: do_import_dialog(NULL); break;
		case XK_p: do_export_pdf(); break;
		case XK_comma: do_settings(); break;
		default: return;
		}
		u->key = 0;
		return;
	}
	int handled = 1;
	switch (k) {
	case XK_Left: cur_day -= 1; break;
	case XK_Right: cur_day += 1; break;
	case XK_Up: if (view == V_MONTH || view == V_AGENDA) cur_day -= 7; else if (view == V_WEEK) cur_day -= 7; else vscroll -= 48; break;
	case XK_Down: if (view == V_MONTH || view == V_AGENDA) cur_day += 7; else if (view == V_WEEK) cur_day += 7; else vscroll += 48; break;
	case XK_Prior: nav(-1); break;
	case XK_Next: nav(1); break;
	case XK_Home: cur_day = today_day(); vscroll = -1; break;
	case XK_t: case XK_T: cur_day = today_day(); vscroll = -1; break;
	case XK_n: case XK_N: do_new_event(cur_day, 9 * 60, 0, cur_day); break;
	case XK_Delete: case XK_BackSpace: if (find_selected(&in)) do_delete_instance(&in); break;
	case XK_Return: case XK_KP_Enter: case XK_F2: if (find_selected(&in)) do_edit_instance(&in); break;
	case XK_Escape: sel_on = 0; break;
	case XK_F1: pm_spawn("pomelo-calendar --help"); break;
	default: handled = 0;
	}
	if (handled) u->key = 0;
}

static void input(PmUI *u)
{
	if (pending) run_pending();
	if (pm_ui_wheel_steps) {
		int st = pm_ui_wheel_steps;
		pm_ui_wheel_steps = 0;
		if (view == V_MONTH) { static long last; long now = pm_now_ms(); if (now - last > 180) { nav(st > 0 ? 1 : -1); last = now; } }
		else if (view == V_AGENDA) agenda_scroll += st * 46;
		else vscroll += st * 40;
	}
	int rx, ry;
	if (pm_ui_rclick_at(u, &rx, &ry)) context_menu(u, rx, ry);
	if (u->clicked && !u->claimed) press(u);
	if (dr.mode && u->down) { drag_update(u); u->active = 77; }
	if (u->released) { if (dr.mode) release(u); u->released = 1; }
	if (u->key) handle_key(u);
	if (dr.mode && !u->down && !u->released) dr_reset();
}

/* ================================================================ 對話窗 ================================================================ */

/* 巢狀的對話窗：X11 的視窗在 pm_ui_run 回來之後要自己收掉（原生 Wayland 的由函式庫收） */
static Window dlg_win;
static void note_win(PmUI *u) { if (!u->wl) dlg_win = u->win; pm_ui_wheel_steps = 0; }   /* 對話窗裡的滾輪不要讓主視窗翻頁 */
static void dialog_run(const char *title, int w, int h, PmBuild b)
{
	dlg_win = 0;
	pm_ui_native = 1;
	pm_ui_run(title, "pomelo-calendar", w, h, b, NULL, 0, app_icon);
	if (dlg_win && dpy) { XDestroyWindow(dpy, dlg_win); XFlush(dpy); }
	dlg_win = 0;
}

static int file_dialog(const char *title, const char *wmclass, cairo_surface_t *(*icon)(int size), int save, const char *dir, const char *name,
                       const PmFileType *types, int ntype, int *type, char *out, size_t outn)
{
	int r = pm_file_dialog(title, wmclass, icon, save, dir, name, types, ntype, type, out, outn);
	pm_ui_wheel_steps = 0;
	return r;
}

static int dlg_ask3(const char *msg, const char *b0, const char *b1, const char *b2, int def)
{
	const char *b[3] = { b0, b1, b2 };
	int r = pm_ask(_("行事曆"), "pomelo-calendar", app_icon, msg, b, b2 ? 3 : 2, def, 0);
	pm_ui_wheel_steps = 0;
	return r;
}

/* 重複行程：要改／刪「這一次」還是「所有」。回傳 0 = 取消、1 = 這一次、2 = 全部 */
static int ask_scope(const char *msg, const char *this_label, const char *all_label)
{
	int r = dlg_ask3(msg, _("取消"), this_label, all_label, 1);
	return r;
}

/* ---- 日期時間輸入的解析 ---- */

static int parse_date(const char *s, int *days)
{
	int y, m, d;
	time_t now = time(NULL);
	struct tm nt;
	localtime_r(&now, &nt);
	while (*s == ' ') s++;
	if (sscanf(s, "%d-%d-%d", &y, &m, &d) == 3 || sscanf(s, "%d/%d/%d", &y, &m, &d) == 3 || sscanf(s, "%d.%d.%d", &y, &m, &d) == 3) {}
	else if (strlen(s) == 8 && strspn(s, "0123456789") == 8) { sscanf(s, "%4d%2d%2d", &y, &m, &d); }
	else if (sscanf(s, "%d/%d", &m, &d) == 2 || sscanf(s, "%d-%d", &m, &d) == 2) y = nt.tm_year + 1900;
	else return 0;
	if (y < 1900 || y > 2200 || m < 1 || m > 12 || d < 1 || d > cal_days_in_month(y, m)) return 0;
	*days = cal_days_from_civil(y, m, d);
	return 1;
}

static int parse_time(const char *s, int *minute)
{
	int h, m = 0;
	while (*s == ' ') s++;
	if (sscanf(s, "%d:%d", &h, &m) >= 1 && strchr(s, ':')) {}
	else if (strlen(s) == 4 && strspn(s, "0123456789") == 4) { h = (s[0] - '0') * 10 + s[1] - '0'; m = (s[2] - '0') * 10 + s[3] - '0'; }
	else if (strspn(s, "0123456789") == strlen(s) && *s) h = atoi(s);
	else return 0;
	if (h < 0 || h > 24 || m < 0 || m > 59 || (h == 24 && m)) return 0;
	*minute = h * 60 + m;
	return 1;
}

static void fmt_date(int days, char *out, size_t n)
{
	int y, m, d;
	cal_civil_from_days(days, &y, &m, &d);
	snprintf(out, n, "%04d-%02d-%02d", y, m, d);
}

/* ---- 行程表單 ---- */

static const int rem_presets[] = { 0, 300, 600, 900, 1800, 3600, 7200, 86400, 172800, 604800 };
#define NPRESET ((int)LEN(rem_presets))
#define MAXREM 8

typedef struct {
	char title[256], loc[256], notes[1024], att[512];
	char sdate[16], stime[8], edate[16], etime[8];
	int allday, tzsel, ntz;
	char tzname[20][96];
	int rep, interval_n, wdmask, monthly_mode, endmode;
	char interval[8], until[16], count[8];
	int nrem, remsecs[MAXREM], remsel[MAXREM];
	int calsel, ncal_opts;
	int is_new, is_override, can_delete, complex_rule, notes_has_nl;
	char notes_disp0[1024];
	char err[200];
	int result;
	char complex_text[200];
	int calsel_locked;
} Form;
static Form F;
static CalEvent *FE;
static char fl_tz_lbl[20][110];
static const char *fl_tz_opts[20];
static char fl_cal_buf[32][170];
static const char *fl_cal_opts[32];
static char fl_rem_buf[MAXREM][14][48];
static const char *fl_rem_opts[MAXREM][14];
static int fl_rem_vals[MAXREM][14];

static void rem_label(int secs, char *out, size_t n)
{
	if (secs == 0) snprintf(out, n, "%s", _("事件開始時"));
	else if (secs < 0) snprintf(out, n, _("開始後 %d 分鐘"), -secs / 60);
	else if (secs % 604800 == 0) snprintf(out, n, _("%d 週前"), secs / 604800);
	else if (secs % 86400 == 0) snprintf(out, n, _("%d 天前"), secs / 86400);
	else if (secs % 3600 == 0) snprintf(out, n, _("%d 小時前"), secs / 3600);
	else snprintf(out, n, _("%d 分鐘前"), secs / 60);
}

static void form_open(CalEvent *e, int ci, int is_new, int is_override, int can_delete)
{
	memset(&F, 0, sizeof F);
	FE = e;
	F.is_new = is_new; F.is_override = is_override; F.can_delete = can_delete;
	snprintf(F.title, sizeof F.title, "%s", e->summary ? e->summary : "");
	snprintf(F.loc, sizeof F.loc, "%s", e->location ? e->location : "");
	if (e->desc) {
		snprintf(F.notes, sizeof F.notes, "%s", e->desc);
		for (char *p = F.notes; *p; p++) if (*p == '\n') { *p = ' '; F.notes_has_nl = 1; }
		snprintf(F.notes_disp0, sizeof F.notes_disp0, "%s", F.notes);
	}
	char *a = F.att;
	for (int i = 0; i < e->natt; i++) { a += snprintf(a, sizeof F.att - (a - F.att), "%s%s", i ? "; " : "", e->att[i]); }
	F.allday = e->allday;
	if (e->allday) {
		fmt_date(e->sday, F.sdate, sizeof F.sdate);
		fmt_date(e->eday - 1, F.edate, sizeof F.edate);
		snprintf(F.stime, sizeof F.stime, "09:00");
		snprintf(F.etime, sizeof F.etime, "10:00");
	} else {
		struct tm a1, b1;
		cal_tz_break(e->tzid, e->start, &a1);
		cal_tz_break(e->tzid, e->end, &b1);
		snprintf(F.sdate, sizeof F.sdate, "%04d-%02d-%02d", a1.tm_year + 1900, a1.tm_mon + 1, a1.tm_mday);
		snprintf(F.stime, sizeof F.stime, "%02d:%02d", a1.tm_hour, a1.tm_min);
		snprintf(F.edate, sizeof F.edate, "%04d-%02d-%02d", b1.tm_year + 1900, b1.tm_mon + 1, b1.tm_mday);
		snprintf(F.etime, sizeof F.etime, "%02d:%02d", b1.tm_hour, b1.tm_min);
	}
	/* 時區清單 */
	const char *common[] = { "UTC", "Asia/Taipei", "Asia/Tokyo", "Asia/Seoul", "Asia/Shanghai", "Asia/Hong_Kong", "Asia/Singapore", "Asia/Bangkok",
	                         "Europe/London", "Europe/Berlin", "Europe/Paris", "America/New_York", "America/Chicago", "America/Los_Angeles", "Australia/Sydney" };
	const char *sys = cal_tz_system();
	int n = 0;
	snprintf(F.tzname[n], sizeof F.tzname[0], "%s", sys);
	snprintf(fl_tz_lbl[n], sizeof fl_tz_lbl[0], sys[0] ? _("系統時區（%s）") : _("系統時區"), sys);
	n++;
	snprintf(F.tzname[n], sizeof F.tzname[0], "%s", "");
	snprintf(fl_tz_lbl[n], sizeof fl_tz_lbl[0], "%s", _("浮動時間（不固定時區）"));
	n++;
	for (unsigned i = 0; i < LEN(common); i++) {
		if (!strcmp(common[i], sys)) continue;
		snprintf(F.tzname[n], sizeof F.tzname[0], "%s", common[i]);
		snprintf(fl_tz_lbl[n], sizeof fl_tz_lbl[0], "%s", common[i]);
		n++;
	}
	F.tzsel = e->floating || !e->tzid ? (sys[0] && e->allday ? 0 : e->floating && !e->allday ? 1 : 0) : -1;
	if (e->tzid) {
		for (int i = 0; i < n; i++) if (F.tzname[i][0] && !strcmp(F.tzname[i], e->tzid)) F.tzsel = i;
		if (F.tzsel < 0) {
			if (n < 20) { snprintf(F.tzname[n], sizeof F.tzname[0], "%s", e->tzid); snprintf(fl_tz_lbl[n], sizeof fl_tz_lbl[0], "%s", e->tzid); F.tzsel = n++; }
			else F.tzsel = 0;
		}
	}
	F.ntz = n;
	for (int i = 0; i < n; i++) fl_tz_opts[i] = fl_tz_lbl[i];
	/* 重複 */
	F.interval_n = 1;
	snprintf(F.interval, sizeof F.interval, "1");
	int sday = e->allday ? e->sday : cal_local_day(e->start);
	F.wdmask = 1 << cal_weekday(sday);
	snprintf(F.count, sizeof F.count, "10");
	snprintf(F.until, sizeof F.until, "%s", F.sdate);
	if (e->rrule && *e->rrule) {
		CalRule r;
		cal_rule_parse(e->rrule, e->tzid, &r);
		F.rep = r.freq;
		snprintf(F.interval, sizeof F.interval, "%d", r.interval);
		if (r.freq == 2 && r.nbyday) { F.wdmask = 0; for (int i = 0; i < r.nbyday; i++) F.wdmask |= 1 << r.byday[i].wd; }
		if (r.freq == 3 && r.nbyday) F.monthly_mode = 1;
		if (r.count) { F.endmode = 2; snprintf(F.count, sizeof F.count, "%d", r.count); }
		else if (r.until_x) {
			F.endmode = 1;
			struct tm tm;
			cal_tz_break(e->allday ? NULL : e->tzid, r.until_x - 1, &tm);
			snprintf(F.until, sizeof F.until, "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
		}
		/* 表單能不能完整表達這個規則：重新產生再比對 */
		int cnt = r.count, uday = 0;
		time_t ux = 0;
		if (r.until_x) {
			struct tm tm;
			cal_tz_break(e->allday ? NULL : e->tzid, r.until_x - 1, &tm);
			if (e->allday) uday = cal_days_from_civil(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
			else ux = cal_tz_make(e->tzid, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, 23, 59, 59);
		}
		char *re = cal_rule_make(r.freq, r.interval, F.wdmask, cnt, ux, uday, F.monthly_mode, sday);
		char *o1 = strdup(e->rrule);
		for (char *p = o1; *p; p++) *p = toupper((unsigned char)*p);
		if (strcmp(re, o1) && !(r.freq == 2 && !r.nbyday)) {
			/* 欄位順序不同也算相同：比對排序後的片段 */
			int same = strlen(re) == strlen(o1);
			if (same) {
				char *x1 = strdup(re), *x2 = strdup(o1);
				for (int pass = 0; pass < 2 && same; pass++) {
					char *s = pass ? x2 : x1, *tok, *sv = NULL;
					char cnt_l[40][80];
					int nt = 0;
					for (tok = strtok_r(s, ";", &sv); tok && nt < 40; tok = strtok_r(NULL, ";", &sv)) snprintf(cnt_l[nt++], 80, "%s", tok);
					for (int i = 0; i < nt; i++) for (int j = i + 1; j < nt; j++) if (strcmp(cnt_l[i], cnt_l[j]) > 0) { char t[80]; strcpy(t, cnt_l[i]); strcpy(cnt_l[i], cnt_l[j]); strcpy(cnt_l[j], t); }
					char *dst = pass ? x2 : x1;
					dst[0] = 0;
					for (int i = 0; i < nt; i++) { strcat(dst, cnt_l[i]); strcat(dst, ";"); }
				}
				same = !strcmp(x1, x2);
				free(x1); free(x2);
			}
			if (!same) { F.complex_rule = 1; snprintf(F.complex_text, sizeof F.complex_text, "%s", e->rrule); }
		}
		if (r.unsupported || r.nbysp) { F.complex_rule = 1; snprintf(F.complex_text, sizeof F.complex_text, "%s", e->rrule); }
		free(re); free(o1);
		if (F.complex_rule) F.rep = 5;
	}
	/* 提醒 */
	for (int i = 0; i < e->nal && F.nrem < MAXREM; i++) if (!e->al[i].has_abs) F.remsecs[F.nrem++] = e->al[i].secs_before;
	F.calsel = ci;
	F.calsel_locked = is_override;
}

static int form_apply(CalEvent *e)
{
	F.err[0] = 0;
	int sd, ed = 0, sm = 0, em = 0;
	if (!parse_date(F.sdate, &sd)) { snprintf(F.err, sizeof F.err, "%s", _("開始日期的格式不對（例：2026-11-14）")); return -1; }
	if (!parse_date(F.edate, &ed)) {
		if (F.allday) { snprintf(F.err, sizeof F.err, "%s", _("結束日期的格式不對（例：2026-11-14）")); return -1; }
		ed = sd;
	}
	if (F.allday) {
		if (ed < sd) { snprintf(F.err, sizeof F.err, "%s", _("結束日期比開始日期早")); return -1; }
		cal_ev_set_allday(e, sd, ed + 1);
	} else {
		if (!parse_time(F.stime, &sm)) { snprintf(F.err, sizeof F.err, "%s", _("開始時間的格式不對（例：14:30）")); return -1; }
		if (!parse_time(F.etime, &em)) { snprintf(F.err, sizeof F.err, "%s", _("結束時間的格式不對（例：15:30）")); return -1; }
		const char *tz = F.tzname[F.tzsel][0] ? F.tzname[F.tzsel] : NULL;
		if (!cal_tz_known(tz)) tz = NULL;
		int y, m, d;
		cal_civil_from_days(sd, &y, &m, &d);
		time_t s = cal_tz_make(tz, y, m, d, sm / 60 % 24, sm % 60, 0);
		if (sm == 24 * 60) s = cal_tz_make(tz, y, m, d, 23, 59, 59) + 1;
		cal_civil_from_days(ed, &y, &m, &d);
		time_t t = cal_tz_make(tz, y, m, d, em / 60 % 24, em % 60, 0);
		if (em == 24 * 60) t = cal_tz_make(tz, y, m, d, 23, 59, 59) + 1;
		if (t < s) { snprintf(F.err, sizeof F.err, "%s", _("結束時間比開始時間早")); return -1; }
		cal_ev_set_times(e, tz, s, t);
	}
	cal_ev_set(&e->summary, F.title);
	cal_ev_set(&e->location, F.loc);
	if (!(F.notes_has_nl && !strcmp(F.notes, F.notes_disp0))) cal_ev_set(&e->desc, F.notes);
	for (int i = 0; i < e->natt; i++) free(e->att[i]);
	free(e->att); e->att = NULL; e->natt = 0;
	{
		char *p = strdup(F.att), *save = NULL;
		for (char *t = strtok_r(p, ";；", &save); t; t = strtok_r(NULL, ";；", &save)) {
			while (*t == ' ') t++;
			char *end = t + strlen(t);
			while (end > t && end[-1] == ' ') *--end = 0;
			if (*t) cal_ev_add_att(e, t);
		}
		free(p);
	}
	/* 重複 */
	if (!F.is_override && F.rep != 5) {
		free(e->rrule);
		e->rrule = NULL;
		if (F.rep >= 1 && F.rep <= 4) {
			int iv = atoi(F.interval);
			if (iv < 1) iv = 1;
			int cnt = 0, uday = 0;
			time_t ux = 0;
			if (F.endmode == 2) { cnt = atoi(F.count); if (cnt < 1) { snprintf(F.err, sizeof F.err, "%s", _("重複次數要大於 0")); return -1; } }
			if (F.endmode == 1) {
				int ud;
				if (!parse_date(F.until, &ud)) { snprintf(F.err, sizeof F.err, "%s", _("重複的結束日期格式不對")); return -1; }
				if (ud < sd) { snprintf(F.err, sizeof F.err, "%s", _("重複的結束日期比開始日期早")); return -1; }
				int y, m, d;
				cal_civil_from_days(ud, &y, &m, &d);
				if (e->allday) uday = ud; else ux = cal_tz_make(e->tzid, y, m, d, 23, 59, 59);
			}
			int wds = F.rep == 2 ? (F.wdmask ? F.wdmask : 1 << cal_weekday(sd)) : 0;
			e->rrule = cal_rule_make(F.rep, iv, wds, cnt, ux, uday, F.rep == 3 && F.monthly_mode, sd);
		}
	}
	/* 提醒 */
	for (int i = 0; i < e->nal; i++) free(e->al[i].desc);
	int keep_abs = 0;
	CalAlarm abs_al[4];
	for (int i = 0; i < e->nal && keep_abs < 4; i++) if (e->al[i].has_abs) { abs_al[keep_abs] = e->al[i]; abs_al[keep_abs++].desc = NULL; }
	free(e->al); e->al = NULL; e->nal = 0;
	for (int i = 0; i < F.nrem; i++) cal_ev_add_alarm(e, F.remsecs[i]);
	for (int i = 0; i < keep_abs; i++) { e->al = realloc(e->al, sizeof(CalAlarm) * (e->nal + 1)); e->al[e->nal++] = abs_al[i]; }
	return 0;
}

static const char *rep_opts5[] = { N_("不重複"), N_("每天"), N_("每週"), N_("每月"), N_("每年") };
static const char *rep_opts6[] = { N_("不重複"), N_("每天"), N_("每週"), N_("每月"), N_("每年"), N_("保留原有規則") };

static void form_buttons(PmUI *u)
{
	const char *bl3[] = { N_("刪除"), N_("取消"), N_("儲存") };
	const char *bl2[] = { N_("取消"), N_("儲存") };
	int r;
	if (F.can_delete) r = pm_ui_buttons(u, bl3, 3, 2);
	else r = pm_ui_buttons(u, bl2, 2, 1);
	int act = F.can_delete ? r : (r < 0 ? -1 : r + 1);   /* 0 刪除、1 取消、2 儲存 */
	if (act < 0 && u->key == XK_Return && !F.title[0]) act = -1;
	if (act == 2) {
		CalEvent *probe = cal_ev_dup(FE);
		if (form_apply(probe) == 0) { F.result = 1; pm_ui_close(u); }
		cal_ev_free(probe);
	} else if (act == 1) { F.result = 0; pm_ui_close(u); }
	else if (act == 0) { F.result = 2; pm_ui_close(u); }
}

static void form_build(PmUI *u)
{
	note_win(u);
	pm_ui_title(u, F.is_new ? _("新增行程") : _("編輯行程"), F.is_override ? _("只修改重複行程中的這一次") : NULL);
	form_buttons(u);
	if (F.err[0]) {
		pm_font(u->cr, 12.5, 1);
		pm_rgb(u->cr, 0xd93025);
		pm_text(u->cr, u->x + 4, u->y + 6, F.err);
		u->y += 28;
	}
	pm_ui_space(u, 6);
	pm_ui_group(u, NULL);
	pm_ui_entry(u, _("標題"), F.title, sizeof F.title, 0);
	pm_ui_entry(u, _("地點"), F.loc, sizeof F.loc, 0);
	pm_ui_end(u);
	pm_ui_group(u, _("時間"));
	pm_ui_switch(u, _("全天"), &F.allday);
	pm_ui_entry(u, _("開始日期"), F.sdate, sizeof F.sdate, 0);
	if (!F.allday) pm_ui_entry(u, _("開始時間"), F.stime, sizeof F.stime, 0);
	pm_ui_entry(u, _("結束日期"), F.edate, sizeof F.edate, 0);
	if (!F.allday) pm_ui_entry(u, _("結束時間"), F.etime, sizeof F.etime, 0);
	if (!F.allday) pm_ui_choice(u, _("時區"), fl_tz_opts, F.ntz, &F.tzsel);
	pm_ui_end(u);
	if (!F.is_override) {
		pm_ui_group(u, _("重複"));
		pm_ui_choice(u, _("重複"), F.complex_rule ? rep_opts6 : rep_opts5, F.complex_rule ? 6 : 5, &F.rep);
		if (F.rep == 5) pm_ui_info(u, _("原有規則"), F.complex_text);
		if (F.rep >= 1 && F.rep <= 4) {
			pm_ui_entry(u, F.rep == 1 ? _("每幾天") : F.rep == 2 ? _("每幾週") : F.rep == 3 ? _("每幾個月") : _("每幾年"), F.interval, sizeof F.interval, 0);
			if (F.rep == 2) {
				pm_ui_end(u);
				/* 週幾：七個小按鈕 */
				double h = 56;
				double y = u->y;
				pm_rrect(u->cr, u->x, y, u->cw, h, 10, 10);
				pm_rgb(u->cr, pm_dark ? 0x2c2c2e : 0xffffff);
				cairo_fill(u->cr);
				pm_font(u->cr, 12, 0);
				pm_rgb(u->cr, pm_dark ? 0x98989d : 0x8e8e93);
				pm_text(u->cr, u->x + 16, y + 12, _("重複的星期"));
				double bw = (u->cw - 32 - 6 * 6) / 7.0;
				for (int i = 0; i < 7; i++) {
					int wd = (week_start + i) % 7;
					double bx = u->x + 16 + i * (bw + 6), by = y + 22;
					int on = F.wdmask >> wd & 1;
					if (u->clicked && !u->claimed && u->mx >= bx && u->mx < bx + bw && u->my >= by && u->my < by + 26) { u->claimed = 1; F.wdmask ^= 1 << wd; u->again = 1; }
					pm_rrect(u->cr, bx, by, bw, 26, 7, 7);
					pm_rgb(u->cr, on ? T->sel : (pm_dark ? 0x48484a : 0xe5e5ea));
					cairo_fill(u->cr);
					pm_rgb(u->cr, on ? 0xffffff : (pm_dark ? 0xf2f2f2 : 0x1d1d1f));
					const char *t = wd_short(wd);
					pm_font(u->cr, 12.5, 0);
					pm_text(u->cr, bx + (bw - pm_textw(u->cr, t)) / 2, by + 13, t);
				}
				u->id++;
				u->y += (int)h + 10;
				pm_ui_group(u, NULL);
			}
			if (F.rep == 3) {
				int sd = 0;
				parse_date(F.sdate, &sd);
				int y, m, d;
				cal_civil_from_days(sd ? sd : cur_day, &y, &m, &d);
				static char o0[64], o1[64];
				snprintf(o0, sizeof o0, _("每月 %d 日"), d);
				int nth = (d - 1) / 7 + 1;
				if (nth == 5) snprintf(o1, sizeof o1, _("每月最後一個%s"), wd_mid(cal_weekday(sd)));
				else snprintf(o1, sizeof o1, _("每月第 %d 個%s"), nth, wd_mid(cal_weekday(sd)));
				const char *mo[2] = { o0, o1 };
				pm_ui_segment(u, _("每月的"), mo, 2, &F.monthly_mode);
			}
			static const char *em[] = { N_("永不結束"), N_("於日期"), N_("重複次數") };
			pm_ui_segment(u, _("{行事曆}結束"), em, 3, &F.endmode);
			if (F.endmode == 1) pm_ui_entry(u, _("結束日期"), F.until, sizeof F.until, 0);
			if (F.endmode == 2) pm_ui_entry(u, _("重複次數"), F.count, sizeof F.count, 0);
		}
		pm_ui_end(u);
	}
	pm_ui_group(u, _("{行事曆}提醒"));
	for (int i = 0; i < F.nrem; i++) {
		int n = 0, cur = -1;
		for (int k = 0; k < NPRESET; k++) {
			rem_label(rem_presets[k], fl_rem_buf[i][n], sizeof fl_rem_buf[0][0]);
			fl_rem_vals[i][n] = rem_presets[k];
			if (rem_presets[k] == F.remsecs[i]) cur = n;
			fl_rem_opts[i][n] = fl_rem_buf[i][n];
			n++;
		}
		if (F.allday) {
			int ex[2] = { -32400, 54000 };
			const char *lb[2] = { _("當天 09:00"), _("前一天 09:00") };
			for (int k = 0; k < 2; k++) {
				snprintf(fl_rem_buf[i][n], sizeof fl_rem_buf[0][0], "%s", lb[k]);
				fl_rem_vals[i][n] = ex[k];
				if (ex[k] == F.remsecs[i]) cur = n;
				fl_rem_opts[i][n] = fl_rem_buf[i][n];
				n++;
			}
		}
		if (cur < 0) {
			rem_label(F.remsecs[i], fl_rem_buf[i][n], sizeof fl_rem_buf[0][0]);
			fl_rem_vals[i][n] = F.remsecs[i];
			fl_rem_opts[i][n] = fl_rem_buf[i][n];
			cur = n++;
		}
		snprintf(fl_rem_buf[i][n], sizeof fl_rem_buf[0][0], "%s", _("移除這個提醒"));
		fl_rem_opts[i][n] = fl_rem_buf[i][n];
		int rm = n++;
		int v = cur;
		char lab[40];
		snprintf(lab, sizeof lab, _("提醒 %d"), i + 1);
		if (pm_ui_choice(u, lab, fl_rem_opts[i], n, &v)) {
			if (v == rm) {
				for (int k = i; k + 1 < F.nrem; k++) F.remsecs[k] = F.remsecs[k + 1];
				F.nrem--;
				i--;
			} else F.remsecs[i] = fl_rem_vals[i][v];
		}
	}
	if (F.nrem < MAXREM && pm_ui_button(u, F.nrem ? NULL : _("沒有提醒"), _("＋ 新增提醒"))) F.remsecs[F.nrem++] = F.nrem ? 600 : 600;
	pm_ui_end(u);
	pm_ui_group(u, _("其他"));
	if (!F.calsel_locked) {
		for (int i = 0; i < g_ncal && i < 32; i++) { snprintf(fl_cal_buf[i], sizeof fl_cal_buf[0], "%s", g_cals[i].name); fl_cal_opts[i] = fl_cal_buf[i]; }
		pm_ui_choice(u, _("行事曆"), fl_cal_opts, MIN(g_ncal, 32), &F.calsel);
	}
	pm_ui_entry(u, _("參與者（用分號分隔）"), F.att, sizeof F.att, 0);
	pm_ui_entry(u, _("備註"), F.notes, sizeof F.notes, 0);
	pm_ui_end(u);
}

/* 回傳 0 = 取消、1 = 儲存（e 已改好，*ci 是選的行事曆）、2 = 刪除 */
static int edit_dialog(CalEvent *e, int *ci, int is_new, int is_override, int can_delete)
{
	form_open(e, *ci, is_new, is_override, can_delete);
	dialog_run(is_new ? _("新增行程") : _("編輯行程"), 560, 800, form_build);
	if (F.result == 1) {
		if (form_apply(e)) return 0;
		*ci = F.calsel;
	}
	return F.result;
}

/* ---------------------------------------------------------------- 新增、編輯、刪除 */

static int default_cal(void)
{
	int ci = app_cal_index(pm_conf_get("calendar.default", ""));
	if (ci >= 0 && g_cals[ci].visible) return ci;
	ci = app_cal_index("personal");
	if (ci >= 0 && g_cals[ci].visible) return ci;
	for (int i = 0; i < g_ncal; i++) if (g_cals[i].visible) return i;
	return ci >= 0 ? ci : 0;
}

static void after_change(const CalEvent *e, time_t start)
{
	invalidate();
	if (e && e->uid) {
		snprintf(sel_uid, sizeof sel_uid, "%s", e->uid);
		sel_start = start;
		sel_on = 1;
	}
}

static void do_new_event(int day, int minute, int allday, int day2)
{
	int ce = create_end_min;
	create_end_min = -1;
	CalEvent *e = cal_ev_new();
	cal_ev_gen_uid(e);
	const char *sys = cal_tz_system();
	if (allday || minute < 0) cal_ev_set_allday(e, MIN(day, day2), MAX(day, day2) + 1);
	else {
		time_t s = day_min_time(day, minute);
		time_t t = ce > minute ? day_min_time(day, ce) : s + 60 * pm_conf_int("calendar.duration", 60);
		cal_ev_set_times(e, sys[0] ? sys : NULL, s, t);
		int rm = pm_conf_int("calendar.remind", 10);
		if (rm >= 0) cal_ev_add_alarm(e, rm * 60);
	}
	int ci = default_cal();
	int r = edit_dialog(e, &ci, 1, 0, 0);
	if (r == 1) {
		if (app_put_event(ci, e)) set_status("%s", _("儲存失敗"));
		else { set_status(_("已新增「%s」"), ev_title(e)); g_cals[ci].visible = 1; }
		after_change(e, e->start);
	}
	cal_ev_free(e);
}

static void apply_cal_change(CalEvent *e, int old_ci, int new_ci)
{
	if (new_ci != old_ci) app_move_event(old_ci, new_ci, e);
	else app_put_event(old_ci, e);
}

/* 以 e（目前的原行程）為底，做出重複行程中某一次的修改版 */
static CalEvent *make_override(const CalEvent *master, const CalInst *in)
{
	CalEvent *ov = cal_ev_dup(master);
	free(ov->rrule); ov->rrule = NULL;
	free(ov->ex); ov->ex = NULL; ov->nex = 0;
	ov->has_recurid = 1;
	ov->recurid = in->s;
	if (master->allday) cal_ev_set_allday(ov, in->sday, in->eday);
	else { ov->start = in->s; ov->end = in->t; }
	return ov;
}

static void do_edit_instance(const CalInst *in)
{
	CalEvent *src = in->e;
	int ci = src->cal;
	char uid[400];
	snprintf(uid, sizeof uid, "%s", src->uid);
	CalInst inc = *in;
	if (src->rrule && !src->has_recurid) {
		int sc = ask_scope(_("這是重複行程。要修改哪些？"), _("只改這一次"), _("改所有行程"));
		if (sc == 0) return;
		if (sc == 1) {
			CalEvent *ov = make_override(src, &inc);
			int nci = ci;
			int r = edit_dialog(ov, &nci, 0, 1, 1);
			if (r == 1) { app_put_event(ci, ov); set_status("%s", _("已修改這一次")); after_change(ov, ov->start); }
			else if (r == 2) { app_delete_occurrence(ci, uid, inc.s); sel_on = 0; invalidate(); }
			cal_ev_free(ov);
			return;
		}
	}
	CalEvent *e = cal_ev_dup(src);
	int nci = ci;
	int r = edit_dialog(e, &nci, 0, src->has_recurid, 1);
	if (r == 1) {
		if (src->has_recurid) app_put_event(ci, e);
		else apply_cal_change(e, ci, nci);
		set_status("%s", _("已儲存"));
		after_change(e, e->start);
	} else if (r == 2) {
		cal_ev_free(e);
		/* 刪除：沿用右鍵刪除的詢問（in 的指標仍有效） */
		CalInst again = inc;
		again.e = app_find_event(uid, src->has_recurid, src->recurid, NULL);
		if (again.e) do_delete_instance(&again);
		return;
	}
	cal_ev_free(e);
}

static void do_delete_instance(const CalInst *in)
{
	CalEvent *e = in->e;
	int ci = e->cal;
	char uid[400], msg[600];
	snprintf(uid, sizeof uid, "%s", e->uid);
	time_t recurid = e->recurid;
	int has_rid = e->has_recurid, recurring = e->rrule && !e->has_recurid;
	snprintf(msg, sizeof msg, _("刪除「%s」？"), ev_title(e));
	if (recurring) {
		int sc = ask_scope(_("這是重複行程。要刪除哪些？"), _("只刪這一次"), _("刪除所有行程"));
		if (sc == 0) return;
		if (sc == 1) app_delete_occurrence(ci, uid, in->s);
		else app_delete_event(ci, uid);
	} else if (has_rid) {
		int r = dlg_ask3(msg, _("取消"), _("刪除"), NULL, 1);
		if (r != 1) return;
		app_delete_occurrence(ci, uid, recurid);
	} else {
		int r = dlg_ask3(msg, _("取消"), _("刪除"), NULL, 1);
		if (r != 1) return;
		app_delete_event(ci, uid);
	}
	sel_on = 0;
	set_status("%s", _("已刪除"));
	invalidate();
}

static void do_copy_instance(const CalInst *in)
{
	cal_ev_free(clip_ev);
	clip_ev = cal_ev_dup(in->e);
	if (in->e->rrule && !in->e->has_recurid) {   /* 重複行程：只複製這一次的時間 */
		free(clip_ev->rrule); clip_ev->rrule = NULL;
		free(clip_ev->ex); clip_ev->ex = NULL; clip_ev->nex = 0;
		if (in->e->allday) cal_ev_set_allday(clip_ev, in->sday, in->eday);
		else { clip_ev->start = in->s; clip_ev->end = in->t; }
	}
	clip_ev->has_recurid = 0;
	clip_on = 1;
	set_status("%s", _("已複製行程（用「貼上行程」放到別的時間）"));
}

static void paste_at(int day, int minute, int ci)
{
	if (!clip_ev) return;
	CalEvent *e = cal_ev_dup(clip_ev);
	cal_ev_gen_uid(e);
	if (e->allday) {
		int len = e->eday - e->sday;
		cal_ev_set_allday(e, day, day + len);
	} else {
		time_t dur = e->end - e->start;
		time_t s = day_min_time(day, minute < 0 ? 9 * 60 : minute);
		e->start = s; e->end = s + dur;
	}
	app_put_event(ci, e);
	after_change(e, e->start);
	cal_ev_free(e);
}

static void do_paste(int day, int minute)
{
	if (!clip_ev) return;
	paste_at(day, minute, clip_ev->cal < g_ncal ? clip_ev->cal : default_cal());
	set_status("%s", _("已貼上"));
}

static void do_duplicate(const CalInst *in)
{
	do_copy_instance(in);
	if (!clip_ev) return;
	int day = in->e->allday ? in->sday : cal_local_day(in->s);
	int minute = 0;
	if (!in->e->allday) { struct tm tm; localtime_r(&in->s, &tm); minute = tm.tm_hour * 60 + tm.tm_min; }
	paste_at(day, minute, in->e->cal);
	set_status("%s", _("已建立副本"));
}

/* ---- 拖曳之後套用 ---- */

static void shift_wall(CalEvent *e, long dsecs, int ddays)
{
	if (e->allday) { cal_ev_set_allday(e, e->sday + ddays, e->eday + ddays); return; }
	struct tm tm;
	cal_tz_break(e->tzid, e->start, &tm);
	time_t wall = timegm(&tm) + dsecs;
	time_t dur = e->end - e->start;
	struct tm w;
	gmtime_r(&wall, &w);
	e->start = cal_tz_make(e->tzid, w.tm_year + 1900, w.tm_mon + 1, w.tm_mday, w.tm_hour, w.tm_min, w.tm_sec);
	e->end = e->start + dur;
}

static void rotate_byday(CalEvent *e, int ddays)
{
	if (!e->rrule || strncmp(e->rrule, "FREQ=WEEKLY", 11) || !strstr(e->rrule, "BYDAY=")) return;
	CalRule r;
	cal_rule_parse(e->rrule, e->tzid, &r);
	if (!r.nbyday) return;
	int mask = 0;
	for (int i = 0; i < r.nbyday; i++) mask |= 1 << (((r.byday[i].wd + ddays) % 7 + 7) % 7);
	char *nr = cal_rule_make(2, r.interval, mask, r.count, 0, 0, 0, 0);
	/* 保留原本的結束條件 */
	const char *u = strstr(e->rrule, "UNTIL=");
	if (u) {
		char *base = nr;
		size_t l = strlen(base) + strlen(u) + 2;
		nr = malloc(l);
		snprintf(nr, l, "%s;%.*s", base, (int)strcspn(u, ";"), u);
		free(base);
	}
	free(e->rrule);
	e->rrule = nr;
}

static void apply_drag(void)
{
	CalCal *dummy = NULL; (void)dummy;
	int ci;
	CalEvent *e = app_find_event(dr.uid, dr.has_rid, 0, &ci);
	if (dr.has_rid) {   /* 修改版：用開始時刻找 */
		e = NULL;
		for (int i = 0; i < g_ncal && !e; i++)
			for (int j = 0; j < g_cals[i].nev; j++) {
				CalEvent *x = g_cals[i].ev[j];
				if (x->has_recurid && !strcmp(x->uid, dr.uid) && x->start == dr.start) { e = x; ci = i; break; }
			}
	}
	if (!e) return;
	time_t ns = dr.start, ne = dr.end;
	int nsday = dr.sday, neday = dr.eday;
	if (dr.mode == DR_MOVE) {
		if (dr.allday) { int dd = dr.day1 - dr.day0; nsday += dd; neday += dd; }
		else if (dr.in_grid) {
			int sm = dr.min1 - dr.grab_off;
			sm = (sm + 7) / 15 * 15;
			if (sm < 0) sm = 0;
			if (sm > 24 * 60 - 15) sm = 24 * 60 - 15;
			ns = day_min_time(dr.day1, sm);
			ne = ns + (dr.end - dr.start);
		} else {
			int dd = dr.day1 - dr.day0;
			struct tm tm;
			localtime_r(&dr.start, &tm);
			int d0 = cal_days_from_civil(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday) + dd;
			int y, m, d;
			cal_civil_from_days(d0, &y, &m, &d);
			ns = cal_tz_make(NULL, y, m, d, tm.tm_hour, tm.tm_min, tm.tm_sec);
			ne = ns + (dr.end - dr.start);
		}
	} else {   /* 調整長度 */
		int endmin = MAX(dr.min1, 0);
		endmin = (endmin + 7) / 15 * 15;
		int day = dr.day1;
		time_t t = day_min_time(day, MIN(endmin, 24 * 60));
		if (t < dr.start + 15 * 60) t = dr.start + 15 * 60;
		ne = t;
	}
	if (!dr.allday && ns == dr.start && ne == dr.end) return;
	if (dr.allday && nsday == dr.sday && neday == dr.eday) return;
	int recurring = e->rrule && !e->has_recurid;
	CalInst in = { .e = e, .s = dr.start, .t = dr.end, .sday = dr.sday, .eday = dr.eday };
	if (recurring) {
		int sc = ask_scope(_("這是重複行程。要移動哪些？"), _("只改這一次"), _("改所有行程"));
		if (sc == 0) return;
		if (sc == 1) {
			CalEvent *ov = make_override(e, &in);
			if (dr.allday) cal_ev_set_allday(ov, nsday, neday);
			else { ov->start = ns; ov->end = ne; }
			app_put_event(ci, ov);
			after_change(ov, ov->allday ? ov->start : ns);
			cal_ev_free(ov);
			return;
		}
		CalEvent *cp = cal_ev_dup(e);
		if (dr.mode == DR_RESIZE) {
			if (dr.allday) cal_ev_set_allday(cp, cp->sday, cp->sday + (neday - nsday));
			else cp->end = cp->start + (ne - ns);
		} else {
			int ddays = dr.allday ? nsday - dr.sday : cal_local_day(ns) - cal_local_day(dr.start);
			long dsecs = (long)(ns - dr.start);
			if (dr.allday) shift_wall(cp, 0, ddays);
			else {
				/* 牆上時間差：(新的日期差)×86400 + 時刻差，用系統時區的牆上時間算 */
				struct tm a, b;
				localtime_r(&dr.start, &a);
				localtime_r(&ns, &b);
				dsecs = (long)ddays * 86400 + (b.tm_hour - a.tm_hour) * 3600 + (b.tm_min - a.tm_min) * 60 + (b.tm_sec - a.tm_sec);
				shift_wall(cp, dsecs, ddays);
			}
			rotate_byday(cp, ddays);
			if (dr.mode == DR_RESIZE) cp->end = cp->start + (ne - ns);
		}
		app_put_event(ci, cp);
		after_change(cp, ns);
		cal_ev_free(cp);
		return;
	}
	CalEvent *cp = cal_ev_dup(e);
	if (dr.allday) cal_ev_set_allday(cp, nsday, neday);
	else { cp->start = ns; cp->end = ne; }
	app_put_event(ci, cp);
	after_change(cp, cp->allday ? cp->start : ns);
	cal_ev_free(cp);
}

/* ---- 顏色 ---- */

static const unsigned cal_colors[] = { 0x3B82F6, 0xEF4444, 0x10B981, 0xF59E0B, 0x8B5CF6, 0xEC4899, 0x14B8A6, 0xF97316, 0x64748B, 0x84CC16 };
static int pc_ci, pc_sel;

static void pick_build(PmUI *u)
{
	note_win(u);
	pm_ui_title(u, _("行事曆顏色"), g_cals[pc_ci].name);
	pm_ui_group(u, NULL);
	if (pm_ui_swatches(u, _("顏色"), cal_colors, LEN(cal_colors), &pc_sel)) {
		g_cals[pc_ci].color = cal_colors[pc_sel];
		app_save_cal_meta(pc_ci);
		invalidate();
		pm_ui_close(u);
	}
	pm_ui_end(u);
	pm_ui_note(u, _("這個行事曆裡所有行程的顏色都會一起換。"));
}

static void do_pick_color(int ci)
{
	pc_ci = ci;
	pc_sel = -1;
	for (unsigned i = 0; i < LEN(cal_colors); i++) if (cal_colors[i] == g_cals[ci].color) pc_sel = i;
	dialog_run(_("行事曆顏色"), 520, 260, pick_build);
}

/* ---- 行事曆的名稱與顏色 ---- */

static struct { char name[160]; int color, ci, is_new, result; } CD;

static void cal_build(PmUI *u)
{
	note_win(u);
	pm_ui_title(u, CD.is_new ? _("新增行事曆") : _("編輯行事曆"), NULL);
	pm_ui_group(u, NULL);
	pm_ui_entry(u, _("名稱"), CD.name, sizeof CD.name, 0);
	pm_ui_swatches(u, _("顏色"), cal_colors, LEN(cal_colors), &CD.color);
	pm_ui_end(u);
	if (!CD.is_new && g_cals[CD.ci].remote && *g_cals[CD.ci].remote) {
		pm_ui_group(u, _("CalDAV"));
		pm_ui_info(u, _("遠端位址"), g_cals[CD.ci].remote);
		pm_ui_info(u, _("{行事曆}帳號"), g_cals[CD.ci].account ? g_cals[CD.ci].account : "");
		pm_ui_end(u);
	}
	const char *b3[] = { N_("刪除行事曆"), N_("取消"), N_("儲存") };
	const char *b2[] = { N_("取消"), N_("儲存") };
	int r = CD.is_new || g_ncal < 2 ? pm_ui_buttons(u, b2, 2, 1) : pm_ui_buttons(u, b3, 3, 2);
	if (r >= 0) {
		int act = CD.is_new || g_ncal < 2 ? r + 1 : r;   /* 0 刪除、1 取消、2 儲存 */
		if (act == 2 && CD.name[0]) CD.result = 1;
		else if (act == 0) CD.result = 2;
		if (act != 2 || CD.name[0]) pm_ui_close(u);
	}
}

static void delete_calendar(int ci)
{
	if (g_ncal < 2) return;
	char msg[500];
	snprintf(msg, sizeof msg, _("刪除行事曆「%s」與其中的 %d 個行程？\n\n檔案會改名成 .deleted 留著，需要時可以救回來。"), g_cals[ci].name, g_cals[ci].nev);
	if (dlg_ask3(msg, _("取消"), _("刪除"), NULL, 0) != 1) return;
	int fd = cal_store_lock();
	cal_delete_file(&g_cals[ci]);
	cal_store_unlock(fd);
	invalidate();
	cal_free(&g_cals[ci]);
	memmove(&g_cals[ci], &g_cals[ci + 1], sizeof(CalCal) * (g_ncal - ci - 1));
	g_ncal--;
	for (int i = 0; i < g_ncal; i++) for (int j = 0; j < g_cals[i].nev; j++) g_cals[i].ev[j]->cal = i;
	app_save_hidden_to_conf();
	set_status("%s", _("已刪除行事曆"));
}

static void do_cal_dialog(int ci)
{
	memset(&CD, 0, sizeof CD);
	CD.ci = ci;
	snprintf(CD.name, sizeof CD.name, "%s", g_cals[ci].name);
	CD.color = -1;
	for (unsigned i = 0; i < LEN(cal_colors); i++) if (cal_colors[i] == g_cals[ci].color) CD.color = i;
	dialog_run(_("編輯行事曆"), 520, 360, cal_build);
	if (CD.result == 1) {
		snprintf(g_cals[ci].name, sizeof g_cals[ci].name, "%s", CD.name);
		if (CD.color >= 0) g_cals[ci].color = cal_colors[CD.color];
		app_save_cal_meta(ci);
		invalidate();
	} else if (CD.result == 2) delete_calendar(ci);
}

static void do_new_calendar(void)
{
	memset(&CD, 0, sizeof CD);
	CD.is_new = 1;
	CD.color = g_ncal % (int)LEN(cal_colors);
	dialog_run(_("新增行事曆"), 520, 300, cal_build);
	if (CD.result == 1) {
		CalCal *c = cal_new(&g_cals, &g_ncal, CD.name, cal_colors[CD.color]);
		/* realloc 之後每個行事曆裡行程的 cal 欄位是索引，不受影響；但 master 與修改版的指標是行程本身，也不變 */
		int fd = cal_store_lock();
		cal_store_save(c);
		cal_store_unlock(fd);
		invalidate();
		set_status(_("已新增行事曆「%s」"), CD.name);
	}
}

static void export_cal_dialog(int ci)
{
	char out[PATH_MAX];
	PmFileType ft[] = { { "iCalendar（.ics）", "ics" } };
	int t = 0;
	char name[200];
	snprintf(name, sizeof name, "%s.ics", ci >= 0 ? g_cals[ci].name : "pomelo-calendar");
	const char *home = getenv("HOME");
	if (!file_dialog(_("匯出行事曆"), "pomelo-calendar", app_icon, 1, home, name, ft, 1, &t, out, sizeof out)) return;
	if (ci >= 0) {
		if (cal_export_file(&g_cals[ci], out)) set_status("%s", _("匯出失敗"));
		else set_status(_("已匯出到 %s"), out);
		return;
	}
	CalCal all = { 0 };
	snprintf(all.name, sizeof all.name, "Pomelo");
	for (int i = 0; i < g_ncal; i++)
		for (int j = 0; j < g_cals[i].nev; j++) {
			if (all.nev == all.cap) { all.cap = all.cap ? all.cap * 2 : 64; all.ev = realloc(all.ev, sizeof(CalEvent *) * all.cap); }
			all.ev[all.nev++] = g_cals[i].ev[j];
		}
	int r = cal_export_file(&all, out);
	free(all.ev);
	if (r) set_status("%s", _("匯出失敗"));
	else set_status(_("已匯出全部行事曆到 %s"), out);
}

/* ---- 匯入 ---- */

static struct { char path[PATH_MAX], fname[200], name[160]; int nev, target, ncal_opts, result; unsigned color; } IM;
static char im_opts_buf[33][170];
static const char *im_opts[33];

static void import_build(PmUI *u)
{
	note_win(u);
	pm_ui_title(u, _("匯入行事曆檔案"), IM.fname);
	pm_ui_group(u, NULL);
	char b[200];
	snprintf(b, sizeof b, _("%d 筆行程"), IM.nev);
	pm_ui_info(u, _("檔案內容"), b);
	pm_ui_choice(u, _("匯入到"), im_opts, IM.ncal_opts, &IM.target);
	pm_ui_end(u);
	pm_ui_note(u, _("UID 相同的行程會被取代，不會重複。"));
	const char *bl[] = { N_("取消"), N_("匯入") };
	int r = pm_ui_buttons(u, bl, 2, 1);
	if (r >= 0) { IM.result = r; pm_ui_close(u); }
}

static void do_import_dialog(const char *path)
{
	memset(&IM, 0, sizeof IM);
	if (path) snprintf(IM.path, sizeof IM.path, "%s", path);
	else {
		PmFileType ft[] = { { "iCalendar（.ics）", "ics;ical;ifb;icalendar" } };
		int t = 0;
		if (!file_dialog(_("匯入行事曆檔案"), "pomelo-calendar", app_icon, 0, getenv("HOME"), NULL, ft, 1, &t, IM.path, sizeof IM.path)) return;
	}
	/* 先讀進來看看有幾筆 */
	FILE *f = fopen(IM.path, "rb");
	if (!f) { set_status("%s", _("讀不到這個檔案")); return; }
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *txt = malloc(n + 1);
	n = (long)fread(txt, 1, n, f);
	fclose(f);
	CalCal probe = { 0 };
	IM.nev = cal_ics_parse(&probe, txt, n);
	free(txt);
	snprintf(IM.name, sizeof IM.name, "%s", probe.name);
	IM.color = probe.color;
	cal_free(&probe);
	const char *base = strrchr(IM.path, '/');
	snprintf(IM.fname, sizeof IM.fname, "%s", base ? base + 1 : IM.path);
	if (!IM.nev) { set_status("%s", _("這個檔案裡沒有行程")); return; }
	IM.ncal_opts = 0;
	for (int i = 0; i < g_ncal && i < 31; i++) { snprintf(im_opts_buf[IM.ncal_opts], sizeof im_opts_buf[0], "%s", g_cals[i].name); im_opts[IM.ncal_opts] = im_opts_buf[IM.ncal_opts]; IM.ncal_opts++; }
	char nn[170], fn[200];
	snprintf(fn, sizeof fn, "%s", IM.fname);
	char *dot = strrchr(fn, '.');
	if (dot) *dot = 0;
	snprintf(nn, sizeof nn, _("新增行事曆「%s」"), IM.name[0] ? IM.name : fn);
	snprintf(im_opts_buf[IM.ncal_opts], sizeof im_opts_buf[0], "%s", nn);
	im_opts[IM.ncal_opts] = im_opts_buf[IM.ncal_opts];
	IM.ncal_opts++;
	IM.target = IM.nev > 50 || IM.name[0] ? IM.ncal_opts - 1 : default_cal();
	dialog_run(_("匯入"), 520, 320, import_build);
	if (IM.result != 1) return;
	int ci = IM.target;
	if (ci >= g_ncal) {
		CalCal *c = cal_new(&g_cals, &g_ncal, IM.name[0] ? IM.name : fn, IM.color);
		ci = (int)(c - g_cals);
		int fd = cal_store_lock();
		cal_store_save(c);
		cal_store_unlock(fd);
	}
	int got = app_import(ci, IM.path);
	invalidate();
	if (got < 0) set_status("%s", _("匯入失敗"));
	else { set_status(_("已匯入 %d 筆行程到「%s」"), got, g_cals[ci].name); g_cals[ci].visible = 1; }
}

/* ---------------------------------------------------------------- 搜尋 */

typedef struct { char uid[400]; time_t start; time_t end; int allday, ci, sday; char title[200], where[200]; } Hitrow;
static struct { char q[200]; Hitrow *rows; int n, cap; char lastq[200]; int jump; Hitrow target; } SR;

static int icontains(const char *h, const char *n)
{
	if (!h || !*n) return 0;
	return strcasestr(h, n) != NULL;
}

static int cmp_hitrow(const void *a, const void *b)
{
	const Hitrow *x = a, *y = b;
	return x->start < y->start ? -1 : x->start > y->start;
}

static void search_run(void)
{
	SR.n = 0;
	if (!SR.q[0]) return;
	time_t now = time(NULL);
	time_t from = now - 120 * 86400L, to = now + 400 * 86400L;
	for (int c = 0; c < g_ncal; c++)
		for (int i = 0; i < g_cals[c].nev; i++) {
			CalEvent *e = g_cals[c].ev[i];
			if (!(icontains(e->summary, SR.q) || icontains(e->location, SR.q) || icontains(e->desc, SR.q))) {
				int hit = 0;
				for (int k = 0; k < e->natt && !hit; k++) hit = icontains(e->att[k], SR.q);
				if (!hit) continue;
			}
			CalInstList l = { 0 };
			cal_expand(e, from, to, &l);
			if (!l.n) {   /* 範圍外的單次行程：直接列出 */
				CalInst one = { .e = e, .s = e->start, .t = e->end, .sday = e->sday, .eday = e->eday };
				cal_list_free(&l);
				l.v = malloc(sizeof one); l.v[0] = one; l.n = 1; l.cap = 1;
			}
			for (int k = 0; k < l.n && k < 4; k++) {
				if (SR.n == SR.cap) { SR.cap = SR.cap ? SR.cap * 2 : 64; SR.rows = realloc(SR.rows, sizeof(Hitrow) * SR.cap); }
				Hitrow *r = &SR.rows[SR.n++];
				snprintf(r->uid, sizeof r->uid, "%s", e->uid);
				r->start = l.v[k].s; r->end = l.v[k].t; r->allday = e->allday; r->ci = c; r->sday = l.v[k].sday;
				snprintf(r->title, sizeof r->title, "%s", ev_title(e));
				snprintf(r->where, sizeof r->where, "%s", e->location ? e->location : "");
			}
			cal_list_free(&l);
			if (SR.n > 300) break;
		}
	qsort(SR.rows, SR.n, sizeof(Hitrow), cmp_hitrow);
}

static void search_build(PmUI *u)
{
	note_win(u);
	pm_ui_input(u, _("搜尋行程（標題、地點、備註、參與者）"), SR.q, sizeof SR.q);
	pm_ui_space(u, 8);
	if (strcmp(SR.q, SR.lastq)) { snprintf(SR.lastq, sizeof SR.lastq, "%s", SR.q); search_run(); }
	if (!SR.q[0]) { pm_ui_note(u, _("輸入關鍵字，找過去四個月到未來一年的行程。")); return; }
	if (!SR.n) { pm_ui_note(u, _("找不到符合的行程")); return; }
	pm_ui_group(u, NULL);
	for (int i = 0; i < SR.n && i < 80; i++) {
		Hitrow *r = &SR.rows[i];
		char when[100], sub[300];
		struct tm tm;
		localtime_r(&r->start, &tm);
		if (r->allday) snprintf(when, sizeof when, _("%d 月 %d 日 全天"), tm.tm_mon + 1, tm.tm_mday);
		else snprintf(when, sizeof when, "%d/%d %02d:%02d", tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
		snprintf(sub, sizeof sub, "%s%s%s", when, r->where[0] ? "　@" : "", r->where);
		if (pm_ui_item(u, NULL, r->title, sub, g_cals[r->ci].name, 0)) {
			SR.jump = 1;
			SR.target = *r;
			pm_ui_close(u);
		}
	}
	pm_ui_end(u);
}

static void do_search(void)
{
	memset(&SR.q, 0, sizeof SR.q);
	SR.lastq[0] = 0;
	SR.jump = 0;
	SR.n = 0;
	dialog_run(_("搜尋行程"), 560, 560, search_build);
	if (SR.jump) {
		Hitrow *t = &SR.target;
		cur_day = t->allday ? t->sday : cal_local_day(t->start);
		if (view == V_AGENDA && 0) {}
		snprintf(sel_uid, sizeof sel_uid, "%s", t->uid);
		sel_start = t->start;
		sel_on = 1;
		vscroll = -1;
		dirty = 1;
	}
}

/* ---------------------------------------------------------------- 設定 */

static int st_ws, st_wn, st_lunar, st_hol, st_dur, st_rem, st_defcal, st_sidebar, st_tab;
static char st_acc_msg[200];
static const char *dur_opts[] = { N_("30 分鐘"), N_("45 分鐘"), N_("1 小時"), N_("1.5 小時"), N_("2 小時"), N_("3 小時") };
static const int dur_vals[] = { 30, 45, 60, 90, 120, 180 };
static const char *rem_opts[] = { N_("不提醒"), N_("事件開始時"), N_("5 分鐘前"), N_("10 分鐘前"), N_("15 分鐘前"), N_("30 分鐘前"), N_("1 小時前"), N_("1 天前") };
static const int rem_vals[] = { -1, 0, 5, 10, 15, 30, 60, 1440 };
static char st_cal_buf[32][170];
static const char *st_cal_opts[32];

static CalAccount st_acc[8];
static int st_nacc;
static struct { CalAccount a; int is_new, idx, result; char msg[300]; CalRemote remote[24]; int nrem, rsel; } AC;

static void account_build(PmUI *u)
{
	note_win(u);
	pm_ui_title(u, AC.is_new ? _("新增 CalDAV 帳號") : _("編輯 CalDAV 帳號"), _("Nextcloud、Radicale、Synology、Fastmail 等標準 CalDAV 伺服器"));
	pm_ui_group(u, NULL);
	pm_ui_entry(u, _("名稱"), AC.a.name, sizeof AC.a.name, 0);
	pm_ui_entry(u, _("伺服器網址（https://…）"), AC.a.url, sizeof AC.a.url, 0);
	pm_ui_entry(u, _("{行事曆}帳號"), AC.a.user, sizeof AC.a.user, 0);
	pm_ui_entry(u, _("密碼"), AC.a.pass, sizeof AC.a.pass, 1);
	pm_ui_end(u);
	if (AC.msg[0]) pm_ui_note(u, AC.msg);
	if (AC.nrem) {
		pm_ui_group(u, _("找到的行事曆（選一個訂閱）"));
		for (int i = 0; i < AC.nrem; i++) {
			if (pm_ui_item(u, NULL, AC.remote[i].name, AC.remote[i].url, NULL, AC.rsel == i)) AC.rsel = i;
		}
		pm_ui_end(u);
	}
	const char *bl[] = { N_("取消"), N_("測試連線"), AC.nrem ? N_("儲存並訂閱") : N_("儲存") };
	int r = pm_ui_buttons(u, bl, 3, 2);
	if (r == 0) { AC.result = 0; pm_ui_close(u); }
	else if (r == 1) {
		AC.a.enabled = 1;
		AC.nrem = caldav_discover(&AC.a, AC.remote, 24, AC.msg, sizeof AC.msg);
		if (AC.nrem < 0) AC.nrem = 0;
		AC.rsel = 0;
	} else if (r == 2) {
		if (!AC.a.url[0]) snprintf(AC.msg, sizeof AC.msg, "%s", _("請填伺服器網址"));
		else if (strncmp(AC.a.url, "https://", 8) && strncmp(AC.a.url, "http://localhost", 16) && strncmp(AC.a.url, "http://127.0.0.1", 16)) snprintf(AC.msg, sizeof AC.msg, "%s", _("網址要用 https://（只有本機測試可以用 http://localhost）"));
		else { AC.result = 1; pm_ui_close(u); }
	}
}

static void edit_account(int idx)
{
	memset(&AC, 0, sizeof AC);
	AC.is_new = idx < 0;
	AC.idx = idx;
	if (idx >= 0) AC.a = st_acc[idx];
	AC.a.enabled = 1;
	dialog_run(_("CalDAV 帳號"), 560, 640, account_build);
	if (AC.result != 1) return;
	if (idx < 0) { if (st_nacc >= 8) return; idx = st_nacc++; }
	st_acc[idx] = AC.a;
	caldav_save_accounts(st_acc, st_nacc);
	if (AC.nrem && AC.rsel < AC.nrem) {   /* 訂閱選到的行事曆：建立本機行事曆並設遠端位址 */
		CalCal *c = cal_new(&g_cals, &g_ncal, AC.remote[AC.rsel].name[0] ? AC.remote[AC.rsel].name : AC.a.name, 0);
		free(c->remote); c->remote = strdup(AC.remote[AC.rsel].url);
		free(c->account); c->account = strdup(AC.a.name);
		int fd = cal_store_lock();
		cal_store_save(c);
		cal_store_unlock(fd);
		int ci = (int)(c - g_cals);
		char msg[300];
		caldav_sync(ci, msg, sizeof msg);
		snprintf(st_acc_msg, sizeof st_acc_msg, "%s", msg);
		invalidate();
	}
}

static void settings_build(PmUI *u)
{
	note_win(u);
	pm_ui_title(u, _("行事曆設定"), NULL);
	static const char *tabs[] = { N_("一般"), N_("行事曆"), "CalDAV", N_("關於") };
	pm_ui_segment(u, NULL, tabs, 4, &st_tab);
	pm_ui_space(u, 6);
	if (st_tab == 0) {
		pm_ui_group(u, _("顯示"));
		static const char *ws[] = { N_("週日"), N_("週一") };
		if (pm_ui_segment(u, _("每週從"), ws, 2, &st_ws)) { week_start = st_ws; pm_conf_set_int("calendar.weekstart", st_ws); dirty = 1; }
		if (pm_ui_switch(u, _("顯示週數"), &st_wn)) { opt_weeknum = st_wn; pm_conf_set_int("calendar.weeknum", st_wn); }
		if (pm_ui_switch(u, _("顯示農曆與節氣"), &st_lunar)) { opt_lunar = st_lunar; pm_conf_set_int("calendar.lunar", st_lunar); }
		if (pm_ui_switch(u, _("顯示台灣國定假日與補假"), &st_hol)) { opt_holiday = st_hol; pm_conf_set_int("calendar.holiday", st_hol); }
		if (pm_ui_switch(u, _("顯示側欄"), &st_sidebar)) { sidebar_on = st_sidebar; pm_conf_set_int("calendar.sidebar", st_sidebar); }
		pm_ui_end(u);
		pm_ui_group(u, _("新增行程時的預設值"));
		if (pm_ui_choice(u, _("行程長度"), dur_opts, LEN(dur_opts), &st_dur)) pm_conf_set_int("calendar.duration", dur_vals[st_dur]);
		if (pm_ui_choice(u, _("{行事曆}提醒"), rem_opts, LEN(rem_opts), &st_rem)) pm_conf_set_int("calendar.remind", rem_vals[st_rem]);
		for (int i = 0; i < g_ncal && i < 32; i++) { snprintf(st_cal_buf[i], sizeof st_cal_buf[0], "%s", g_cals[i].name); st_cal_opts[i] = st_cal_buf[i]; }
		if (pm_ui_choice(u, _("行事曆"), st_cal_opts, MIN(g_ncal, 32), &st_defcal)) pm_conf_set("calendar.default", g_cals[st_defcal].id);
		pm_ui_end(u);
		pm_ui_note(u, _("提醒由背景程式 pomelo-calendar --daemon 負責（登入桌面時自動啟動），行事曆視窗沒開著也會通知。"));
	} else if (st_tab == 1) {
		pm_ui_group(u, _("我的行事曆"));
		for (int i = 0; i < g_ncal; i++) {
			char sub[100];
			snprintf(sub, sizeof sub, _("%d 個行程"), g_cals[i].nev);
			if (pm_ui_item(u, NULL, g_cals[i].name, sub, g_cals[i].remote && *g_cals[i].remote ? "CalDAV" : NULL, g_cals[i].visible)) { do_cal_dialog(i); }
		}
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, _("建立新的行事曆"), _("新增…"))) do_new_calendar();
		if (pm_ui_button(u, _("從 .ics 檔匯入"), _("匯入…"))) do_import_dialog(NULL);
		if (pm_ui_button(u, _("把全部行事曆存成 .ics"), _("匯出…"))) export_cal_dialog(-1);
		pm_ui_end(u);
	} else if (st_tab == 2) {
		pm_ui_group(u, _("CalDAV 帳號"));
		for (int i = 0; i < st_nacc; i++) {
			if (pm_ui_item(u, NULL, st_acc[i].name[0] ? st_acc[i].name : st_acc[i].url, st_acc[i].url, st_acc[i].user, 0)) edit_account(i);
		}
		if (!st_nacc) pm_ui_info(u, _("尚未設定帳號"), "");
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, _("連到 Nextcloud、Radicale、Synology 等伺服器"), _("新增帳號…"))) edit_account(-1);
		if (st_nacc && pm_ui_button(u, _("移除最後一個帳號（已訂閱的行事曆留在本機）"), _("移除"))) { st_nacc--; caldav_save_accounts(st_acc, st_nacc); }
		pm_ui_end(u);
		if (st_acc_msg[0]) pm_ui_note(u, st_acc_msg);
		pm_ui_note(u, _("密碼存在 ~/.config/pomelo/calendar/accounts.conf（只有你自己讀得到，權限 0600），不會出現在命令列或日誌；連線一律驗證憑證。"));
	} else {
		pm_ui_group(u, NULL);
		pm_ui_info(u, _("版本"), POMELO_VERSION);
		pm_ui_info(u, _("行程存放位置"), cal_dir());
		pm_ui_info(u, _("格式"), "iCalendar（RFC 5545，.ics）");
		pm_ui_info(u, _("提醒狀態"), cal_state_dir());
		pm_ui_end(u);
		pm_ui_note(u, _("國定假日：2017～2027 年用行政院人事行政總處「政府行政機關辦公日曆表」（政府資料開放授權條款－第1版）；其他年份依法規推算，補班與臨時調整以政府公告為準。"));
		pm_ui_note(u, _("農曆與節氣用天文演算法推算（1901～2100 年），以東八區日期為準。"));
	}
}

static void do_settings(void)
{
	st_ws = week_start; st_wn = opt_weeknum; st_lunar = opt_lunar; st_hol = opt_holiday; st_sidebar = sidebar_on;
	st_dur = 2;
	int dv = pm_conf_int("calendar.duration", 60);
	for (unsigned i = 0; i < LEN(dur_vals); i++) if (dur_vals[i] == dv) st_dur = i;
	st_rem = 3;
	int rv = pm_conf_int("calendar.remind", 10);
	for (unsigned i = 0; i < LEN(rem_vals); i++) if (rem_vals[i] == rv) st_rem = i;
	st_defcal = default_cal();
	st_nacc = caldav_accounts(st_acc, 8);
	if (st_nacc < 0) st_nacc = 0;
	st_acc_msg[0] = 0;
	dialog_run(_("行事曆設定"), 620, 640, settings_build);
	invalidate();
}

/* ---------------------------------------------------------------- 同步 */

static void do_sync(void)
{
	char msg[400];
	set_status("%s", _("同步中…"));
	int r = caldav_push_all(msg, sizeof msg);
	(void)r;
	set_status("%s", msg);
	app_refresh();
	invalidate();
}

/* ---------------------------------------------------------------- PDF */

static void do_export_pdf(void)
{
	char out[PATH_MAX], name[100];
	PmFileType ft[] = { { "PDF", "pdf" } };
	int t = 0, y, m, d;
	cal_civil_from_days(cur_day, &y, &m, &d);
	snprintf(name, sizeof name, "%04d-%02d.pdf", y, m);
	if (!file_dialog(_("匯出本月為 PDF"), "pomelo-calendar", app_icon, 1, getenv("HOME"), name, ft, 1, &t, out, sizeof out)) return;
	double pw = 842, ph = 595;   /* A4 橫向，單位 pt */
	cairo_surface_t *s = cairo_pdf_surface_create(out, pw, ph);
	cairo_t *cr = cairo_create(s);
	int old_dark = pm_dark, old_view = view;
	pal_set(0);
	pm_dark = 0;
	view = V_MONTH;
	CalInstList keep = L;
	int kf = L_from, kt = L_to;
	L = (CalInstList){ 0 };
	rebuild();
	cairo_save(cr);
	/* 標題 */
	char title[100];
	strf_day(title, sizeof title, _("%Y 年 %-m 月"), cur_day);
	ptext(cr, 36, 38, pw - 72, title, 0x1d1d1f, 24, 1);
	cairo_translate(cr, 36, 60);
	int sv = rec_hits;
	draw_month(cr, 0, 0, pw - 72, ph - 96, 0);
	rec_hits = sv;
	cairo_restore(cr);
	cairo_show_page(cr);
	cairo_destroy(cr);
	cairo_surface_finish(s);
	cairo_surface_destroy(s);
	pm_dark = old_dark;
	pal_set(pm_dark);
	view = old_view;
	cal_list_free(&L);
	L = keep; L_from = kf; L_to = kt;
	dirty = 1;
	set_status(_("已匯出 %s"), out);
}

/* ---------------------------------------------------------------- 圖示 */

cairo_surface_t *app_icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	/* 紙張（淡淡的陰影） */
	pm_rrect(cr, 14, 16, 100, 100, 18, 18);
	cairo_set_source_rgba(cr, 0, 0, 0, 0.18);
	cairo_fill(cr);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 10, 0, 112);
	cairo_pattern_add_color_stop_rgb(g, 0, 1, 1, 1);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.93, 0.94, 0.96);
	pm_rrect(cr, 14, 12, 100, 100, 18, 18);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	/* 上面的色帶（柚子色） */
	cairo_save(cr);
	pm_rrect(cr, 14, 12, 100, 100, 18, 18);
	cairo_clip(cr);
	cairo_rectangle(cr, 14, 12, 100, 32);
	cairo_pattern_t *g2 = cairo_pattern_create_linear(0, 12, 0, 44);
	cairo_pattern_add_color_stop_rgb(g2, 0, 0.99, 0.64, 0.18);
	cairo_pattern_add_color_stop_rgb(g2, 1, 0.96, 0.46, 0.10);
	cairo_set_source(cr, g2);
	cairo_fill(cr);
	cairo_pattern_destroy(g2);
	cairo_restore(cr);
	/* 裝訂環 */
	for (int i = 0; i < 2; i++) {
		pm_rrect(cr, 38 + i * 44, 4, 8, 18, 4, 4);
		cairo_set_source_rgb(cr, 0.35, 0.35, 0.38);
		cairo_fill(cr);
	}
	/* 日期數字 */
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	char b[8];
	snprintf(b, sizeof b, "%d", tm.tm_mday);
	cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, 54);
	cairo_text_extents_t te;
	cairo_text_extents(cr, b, &te);
	cairo_set_source_rgb(cr, 0.16, 0.16, 0.18);
	cairo_move_to(cr, 64 - te.x_advance / 2, 98);
	cairo_show_text(cr, b);
	cairo_destroy(cr);
	return s;
}

static cairo_surface_t *icon_fixed(int size)
{
	/* 檔案用的圖示：固定畫「14」，不跟著日期變 */
	cairo_surface_t *s = app_icon(size);
	return s;
}

/* ---------------------------------------------------------------- 主畫面 */

static const char *startup_import;
static const char *startup_show_uid;
static time_t startup_show_time;

static void startup_actions(void)
{
	if (startup_show_uid) {
		CalEvent *e = app_find_event(startup_show_uid, 0, 0, NULL);
		if (e) {
			cur_day = e->allday ? e->sday : cal_local_day(startup_show_time ? startup_show_time : e->start);
			snprintf(sel_uid, sizeof sel_uid, "%s", e->uid);
			sel_start = startup_show_time ? startup_show_time : e->start;
			sel_on = 1;
			vscroll = -1;
			if (view == V_MONTH) view = V_DAY;
			dirty = 1;
		}
		startup_show_uid = NULL;
	}
	if (startup_import) { const char *p = startup_import; startup_import = NULL; do_import_dialog(p); }
}

static void build(PmUI *u)
{
	pal_set(pm_dark);
	cairo_t *cr = u->cr;
	W_ = u->w; H_ = u->h;
	side_w = sidebar_on && W_ >= 780 ? 232 : 0;
	if (pending) run_pending();
	input(u);
	{
		int f, t;
		range_for_view(&f, &t);
		int y, m, d;
		cal_civil_from_days(cur_day, &y, &m, &d);
		static int mini_key;
		if (f != L_from || t != L_to || mini_key != y * 12 + m) { dirty = 1; mini_key = y * 12 + m; }
	}
	if (dirty) rebuild();
	nhits = 0;
	rec_hits = 1;
	double cx = side_w, cw = W_ - side_w;
	/* 內容區 */
	cairo_save(cr);
	switch (view) {
	case V_MONTH: draw_month(cr, cx, TB_H, cw, H_ - TB_H, 1); break;
	case V_AGENDA: draw_agenda(cr, cx, TB_H, cw, H_ - TB_H, 1); break;
	default: draw_week(cr, cx, TB_H, cw, H_ - TB_H, 1);
	}
	cairo_restore(cr);
	draw_toolbar(cr, cx, cw);
	if (side_w) draw_sidebar(cr, H_);
	else {
		/* 沒有側欄：左下角放設定 */
	}
	memcpy(prev_hits, hits, sizeof(Hit) * nhits);
	nprev = nhits;
	if (dr.mode && u->down) u->active = 77;
	u->y = -u->scroll;   /* 自己處理捲動：讓函式庫的內容高度不超過視窗 */
	/* 從命令列帶進來的動作（--show、匯入 .ics）等主畫面先畫出來之後再做 */
	static int first_frame = 1;
	if (first_frame) { first_frame = 0; if (startup_import || startup_show_uid) pm_ui_redraw(u); }
	else if (startup_import || startup_show_uid) startup_actions();
}

static void tick(PmUI *u)
{
	if (app_refresh()) { invalidate(); pm_ui_redraw(u); }
	static time_t last_min;
	time_t now = time(NULL);
	if (now / 60 != last_min) { last_min = now / 60; pm_ui_redraw(u); }
	if (status[0] && now >= status_until) { status[0] = 0; pm_ui_redraw(u); }
}

/* ---------------------------------------------------------------- 彈出式迷你月曆（點選單列的時間） */

static int pop_cur, pop_sel;
static unsigned char pop_marks[42];
static int pop_marks_for;

static void pop_marks_update(void)
{
	int y, m, d;
	cal_civil_from_days(pop_cur, &y, &m, &d);
	int first = week_first(cal_days_from_civil(y, m, 1));
	if (pop_marks_for == first) return;
	pop_marks_for = first;
	CalInstList ml = { 0 };
	list_range(&ml, first, first + 42, 0);
	memset(pop_marks, 0, sizeof pop_marks);
	for (int i = 0; i < ml.n; i++) {
		int a = inst_first_day(&ml.v[i]), b = inst_last_day(&ml.v[i]);
		for (int k = a; k <= b; k++) if (k >= first && k < first + 42) pop_marks[k - first] = 1;
	}
	cal_list_free(&ml);
}

static void pop_build(PmUI *u)
{
	pal_set(pm_dark);
	cairo_t *cr = u->cr;
	pop_marks_update();
	int y0, m0, d0;
	cal_civil_from_days(pop_cur, &y0, &m0, &d0);
	int first = cal_days_from_civil(y0, m0, 1), start = week_first(first), today = today_day();
	double cw = u->cw / 7.0, x0 = u->x, y = u->y;
	char t[64];
	strf_day(t, sizeof t, _("%Y 年 %-m 月"), pop_cur);
	ptext(cr, x0 + 4, y + 14, u->cw - 90, t, P.text, 16, 1);
	/* 上一月、下一月、今天 */
	struct { double x; const char *l; int d; } nb[3] = { { x0 + u->cw - 84, "‹", -1 }, { x0 + u->cw - 56, "•", 0 }, { x0 + u->cw - 28, "›", 1 } };
	for (int i = 0; i < 3; i++) {
		box(cr, nb[i].x, y + 2, 26, 24, 6, pm_dark ? 0x3a3a3c : 0xececf0, 1);
		pcenter(cr, nb[i].x + 13, y + 14, nb[i].l, P.text, 15, 0);
		if (u->clicked && !u->claimed && u->mx >= nb[i].x && u->mx < nb[i].x + 26 && u->my >= y + 2 && u->my < y + 26) {
			u->claimed = 1;
			pop_cur = nb[i].d ? add_months(pop_cur, nb[i].d) : today;
			if (!nb[i].d) pop_sel = today;
			pm_ui_redraw(u);
		}
	}
	y += 36;
	for (int c = 0; c < 7; c++) pcenter(cr, x0 + c * cw + cw / 2, y + 8, wd_short((week_start + c) % 7), P.dim, 11, 0);
	y += 20;
	for (int r = 0; r < 6; r++)
		for (int c = 0; c < 7; c++) {
			int day = start + r * 7 + c, yy, mm, dd;
			cal_civil_from_days(day, &yy, &mm, &dd);
			double cx = x0 + c * cw, cy = y + r * 31;
			int inm = mm == m0;
			if (day == pop_sel && day != today) box(cr, cx + 3, cy + 1, cw - 6, 29, 9, P.accent, 0.22);
			if (day == today) box(cr, cx + 3, cy + 1, cw - 6, 29, 9, P.accent, 1);
			char nb2[8];
			snprintf(nb2, sizeof nb2, "%d", dd);
			DayInfo di;
			day_info(day, &di);
			unsigned col = day == today ? 0xffffff : !inm ? mix(P.dim, P.card, 0.4) : di.holiday ? P.hol : P.text;
			pcenter(cr, cx + cw / 2, cy + 11, nb2, col, 12.5, day == today);
			if (di.text[0]) pcenter(cr, cx + cw / 2, cy + 23, di.text, day == today ? 0xffffff : inm ? (di.holiday ? P.hol : P.dim) : mix(P.dim, P.card, 0.5), 8.5, 0);
			if (pop_marks[day - start] && day != today) box(cr, cx + cw - 10, cy + 5, 4, 4, 2, P.accent, 1);
			if (u->clicked && !u->claimed && u->mx >= cx && u->mx < cx + cw && u->my >= cy && u->my < cy + 31) {
				u->claimed = 1;
				pop_sel = day;
				if (!inm) pop_cur = day;
				pm_ui_redraw(u);
			}
		}
	u->y = (int)(y + 6 * 31 + 6);
	pm_ui_group(u, NULL);
	u->y -= 4;
	/* 選到那天的行程 */
	CalInstList l = { 0 };
	list_range(&l, pop_sel, pop_sel + 1, 1);
	char head[120];
	DayInfo di;
	day_info(pop_sel, &di);
	int yy, mm, dd;
	cal_civil_from_days(pop_sel, &yy, &mm, &dd);
	snprintf(head, sizeof head, _("%d 月 %d 日　%s"), mm, dd, wd_long(cal_weekday(pop_sel)));
	if (pop_sel == today) { size_t n = strlen(head); snprintf(head + n, sizeof head - n, "　%s", _("今天")); }
	pm_ui_end(u);
	u->y += -6;
	ptext(cr, x0 + 4, u->y + 8, u->cw - 8, head, P.text, 13.5, 1);
	if (di.text[0]) ptext_r(cr, x0 + u->cw - 4, u->y + 8, 140, di.text, di.holiday ? P.hol : P.dim, 11.5, di.holiday);
	u->y += 26;
	if (!l.n) {
		pm_ui_note(u, _("這天沒有行程"));
	} else {
		pm_ui_group(u, NULL);
		for (int i = 0; i < l.n && i < 4; i++) {
			char rng[40];
			app_fmt_range(&l.v[i], rng, sizeof rng);
			if (pm_ui_item(u, NULL, ev_title(l.v[i].e), l.v[i].e->location && *l.v[i].e->location ? l.v[i].e->location : g_cals[l.v[i].e->cal].name, rng, 0)) {
				char cmd[600];
				snprintf(cmd, sizeof cmd, "pomelo-calendar --show '%s@%ld'", l.v[i].e->uid, (long)l.v[i].s);
				pm_spawn(cmd);
				pm_ui_close(u);
			}
		}
		pm_ui_end(u);
		if (l.n > 4) { char b[60]; snprintf(b, sizeof b, _("還有 %d 項…"), l.n - 4); pm_ui_note(u, b); }
	}
	cal_list_free(&l);
	pm_ui_group(u, NULL);
	if (pm_ui_button(u, NULL, _("開啟行事曆"))) { pm_spawn("pomelo-calendar"); pm_ui_close(u); }
	pm_ui_end(u);
}

/* ---------------------------------------------------------------- 進入點 */

int gui_main(int argc, char **argv, const char *import_file, const char *show_uid, time_t show_time, int popover, int pop_x, int pop_y)
{
	(void)argc; (void)argv;
	setlocale(LC_ALL, "");
	pm_conf_load();
	app_load();
	view = CLAMP(pm_conf_int("calendar.view", 0), 0, 3);
	week_start = pm_conf_int("calendar.weekstart", 0) ? 1 : 0;
	opt_weeknum = pm_conf_int("calendar.weeknum", 0);
	opt_lunar = pm_conf_int("calendar.lunar", 1);
	opt_holiday = pm_conf_int("calendar.holiday", 1);
	sidebar_on = pm_conf_int("calendar.sidebar", 1);
	cur_day = today_day();
	pal_set(pm_conf_int("appearance.dark", 0));
	pm_ui_native = 1;
	if (popover) {
		pop_cur = pop_sel = cur_day;
		pm_ui_popover(pop_x, pop_y);
		return pm_ui_run(_("行事曆"), "pomelo-calendar-popover", 340, 420, pop_build, NULL, 0, NULL);
	}
	startup_import = import_file;
	startup_show_uid = show_uid;
	startup_show_time = show_time;
	int r = pm_ui_run(_("行事曆"), "pomelo-calendar", 1180, 760, build, tick, 1000, app_icon);
	(void)icon_fixed;
	return r;
}

int gui_write_icon(const char *path) { return pm_ui_write_icon(app_icon, path); }

/* 給翻譯檢查工具看：選單項目的名稱是執行時才翻譯的（pm_popup 會處理 \t 後面的快捷鍵），這裡登記一次 */
static const char *const i18n_menu_names[] __attribute__((unused)) = {
	N_("刪除"), N_("刪除行事曆…"), N_("前往今天"), N_("匯入 .ics…"), N_("匯出本月為 PDF…"), N_("匯出為 .ics…"), N_("匯出行事曆…"),
	N_("只顯示這個行事曆"), N_("在此新增行程"), N_("建立副本"), N_("新增全天行程"), N_("新增行事曆…"), N_("更換行事曆顏色…"),
	N_("更換顏色…"), N_("立即同步 CalDAV"), N_("編輯"), N_("編輯行事曆…"), N_("複製"), N_("設定…"), N_("貼上行程"), N_("隱藏側欄"), N_("顯示側欄"),
};
