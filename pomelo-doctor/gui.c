/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui.c — 主機醫生的視窗：總覽、趨勢、診斷、安全、設定（全部自己畫；用 libpomelo 的 pm_ui_run，X11 與原生 Wayland 都能跑）
 *
 * 效能：第一個畫面先畫外框，歷史在第二幀才載入；趨勢圖只有在趨勢頁才算；完整體檢、診斷、安全掃描都在背景執行緒，
 * 結果由 tick 取回；沒有事情做的時候 tick 是 1 秒一次（只看有沒有工作完成與有沒有過分鐘）。 */
#define _GNU_SOURCE
#include <pthread.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <poll.h>
#include "ui.h"
#include <pomelo-check.h>
#include "gui.h"

/* ---------------------------------------------------------------- 狀態 */

static DrPal P;
static PmUI *U;
static int W_, H_, mx_, my_;
enum { T_OVER, T_CHECK, T_TREND, T_DIAG, T_SEC, T_VIRUS, T_SBOM, T_SET, T_INTR, T_LOGS, T_RESP, T_HARD, T_N };   /* T_INTR 以後是入侵檢查／日誌／處置（編號接在最後，原有的 --page 編號不變） */
static int tab = T_OVER;
static DrConf conf;
static DrHist H;
static int loaded, frames;
static DrItem *items;                 /* 最近一次完整體檢（含修正動作） */
static int nitems;
static time_t items_ts;
static char status[300];
static time_t status_until;
static time_t now_;
static double ring_bs = 34, ring_ss = 12, ring_so = 26;   /* ring() 的字體大小與位置 */

static void toast(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void toast(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(status, sizeof status, fmt, ap);
	va_end(ap);
	status_until = time(NULL) + 6;
}

/* ---------------------------------------------------------------- 繪圖小工具 */

static void box(cairo_t *cr, double x, double y, double w, double h, double r, unsigned c, double a)
{
	if (w <= 0 || h <= 0) return;
	pm_rrect(cr, x, y, w, h, r, r);
	dr_fillc(cr, c, a);
	cairo_fill(cr);
}

static void card(cairo_t *cr, double x, double y, double w, double h)
{
	box(cr, x - 0.5, y - 0.5, w + 1, h + 1, 12, P.line, 1);
	box(cr, x, y, w, h, 11.5, P.card, 1);
}

static void txt(cairo_t *cr, double x, double yc, double size, int bold, unsigned col, const char *s)
{
	pm_font(cr, size, bold);
	dr_fillc(cr, col, 1);
	pm_text(cr, x, yc, s);
}
static void txtr(cairo_t *cr, double xr, double yc, double size, int bold, unsigned col, const char *s)
{
	pm_font(cr, size, bold);
	dr_fillc(cr, col, 1);
	pm_text(cr, xr - pm_textw(cr, s), yc, s);
}
static void txtc(cairo_t *cr, double xc, double yc, double size, int bold, unsigned col, const char *s)
{
	pm_font(cr, size, bold);
	dr_fillc(cr, col, 1);
	pm_text(cr, xc - pm_textw(cr, s) / 2, yc, s);
}
static void txte(cairo_t *cr, double x, double yc, double w, double size, int bold, unsigned col, const char *s)
{
	char b[400];
	pm_font(cr, size, bold);
	pm_ellipsize(cr, s, w, b, sizeof b);
	dr_fillc(cr, col, 1);
	pm_text(cr, x, yc, b);
}

/* 自動換行的段落；draw＝0 只量高度。回傳高度 */
static double para(cairo_t *cr, double x, double y, double w, double size, unsigned col, double lh, const char *s, int draw)
{
	pm_font(cr, size, 0);
	double yy = y;
	const char *p = s;
	while (*p) {
		size_t ll = strcspn(p, "\n"), done = 0;
		if (ll == 0) { yy += lh; p++; continue; }
		while (done < ll) {
			size_t k = pm_text_fit(cr, p + done, ll - done, w);
			if (draw) {
				char b[400];
				snprintf(b, sizeof b, "%.*s", (int)(k < sizeof b - 1 ? k : sizeof b - 1), p + done);
				dr_fillc(cr, col, 1);
				pm_text(cr, x, yy + lh / 2, b);
			}
			yy += lh;
			done += k;
			while (done < ll && p[done] == ' ') done++;
		}
		p += ll;
		if (*p) p++;
	}
	return yy - y;
}

static double clip_top_;   /* 捲動區上緣：滑鼠在它上面時，捲到上面去（看不見）的元件不接受點擊 */
static int inside(double x, double y, double w, double h) { return mx_ >= x && mx_ < x + w && my_ >= y && my_ < y + h && my_ >= clip_top_; }
static int modal_open;   /* 確認視窗開著的時候，底下的東西不接受點擊與 hover */
static int hov(double x, double y, double w, double h) { return !modal_open && inside(x, y, w, h); }
static int clk(double x, double y, double w, double h)
{
	if (modal_open || !U->clicked || U->claimed || !inside(x, y, w, h)) return 0;
	U->claimed = 1;
	return 1;
}

enum { B_NORMAL, B_PRIMARY, B_DANGER, B_GHOST };
static double btn_w(cairo_t *cr, const char *label) { pm_font(cr, 13, 0); return pm_textw(cr, label) + 28; }
static int button(cairo_t *cr, double x, double y, double w, double h, const char *label, int style)
{
	int hv = hov(x, y, w, h);
	unsigned bg = style == B_PRIMARY ? P.accent : style == B_DANGER ? P.bad : P.card;
	if (style == B_GHOST) { if (hv) box(cr, x, y, w, h, 8, P.hover, 1); }
	else {
		if (style == B_NORMAL) box(cr, x - 0.5, y - 0.5, w + 1, h + 1, 8.5, P.line, 1);
		box(cr, x, y, w, h, 8, hv ? dr_mix(bg, P.dark ? 0xffffff : 0x000000, style == B_NORMAL ? 0.06 : 0.12) : bg, 1);
	}
	txtc(cr, x + w / 2, y + h / 2, 13, style != B_NORMAL && style != B_GHOST, style == B_PRIMARY || style == B_DANGER ? 0xffffff : style == B_GHOST ? P.accent : P.text, label);
	return clk(x, y, w, h);
}

static int segment(cairo_t *cr, double x, double y, double h, const char *const *labels, int n, int *v, double minw)
{
	double ws[8], tot = 0;
	for (int i = 0; i < n; i++) { pm_font(cr, 13, 0); ws[i] = pm_textw(cr, labels[i]) + 26; if (ws[i] < minw) ws[i] = minw; tot += ws[i]; }
	box(cr, x, y, tot + 4, h, 9, P.dark ? 0x3a3a3d : 0xe3e3e8, 1);
	double xx = x + 2;
	int ch = 0;
	for (int i = 0; i < n; i++) {
		int sel = *v == i;
		if (sel) { box(cr, xx, y + 2, ws[i], h - 4, 7, P.dark ? 0x636366 : 0xffffff, 1); }
		txtc(cr, xx + ws[i] / 2, y + h / 2, 13, sel, sel ? P.text : P.dim, labels[i]);
		if (clk(xx, y, ws[i], h) && *v != i) { *v = i; ch = 1; }
		xx += ws[i];
	}
	return ch;
}

static int toggle(cairo_t *cr, double x, double y, int *v)
{
	int on = *v;
	box(cr, x, y, 42, 24, 12, on ? P.good : (P.dark ? 0x48484c : 0xd0d0d5), 1);
	cairo_arc(cr, x + (on ? 30 : 12), y + 12, 9.5, 0, 2 * M_PI);
	dr_fillc(cr, 0xffffff, 1);
	cairo_fill(cr);
	if (clk(x, y, 42, 24)) { *v = !*v; return 1; }
	return 0;
}

static unsigned level_col(int lv) { return lv >= 3 ? P.bad : lv == 2 ? P.warn : lv == 1 ? P.accent : P.good; }
static unsigned sev_col(int sev) { return sev >= DR_SEV_HIGH ? P.bad : sev == DR_SEV_MED ? P.warn : sev == DR_SEV_LOW ? P.accent : P.dim; }
static unsigned score_col(int s) { return s >= 85 ? P.good : s >= 60 ? P.warn : P.bad; }

static void dot(cairo_t *cr, double x, double y, double r, unsigned c)
{
	cairo_arc(cr, x, y, r, 0, 2 * M_PI);
	dr_fillc(cr, c, 1);
	cairo_fill(cr);
}

static void fmt_when(time_t t, char *out, size_t n)
{
	struct tm tm;
	localtime_r(&t, &tm);
	snprintf(out, n, "%d/%d %02d:%02d", tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
}

/* ---------------------------------------------------------------- 圖示 */

static void ix_glyph(cairo_t *cr, int which);
static void glyph(cairo_t *cr, int which, double cx, double cy, double s, unsigned col)
{
	cairo_save(cr);
	cairo_translate(cr, cx, cy);
	cairo_scale(cr, s / 20.0, s / 20.0);
	dr_fillc(cr, col, 1);
	cairo_set_line_width(cr, 1.9);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	switch (which) {
	case T_OVER:   /* 心電圖 */
		cairo_move_to(cr, -9, 1); cairo_line_to(cr, -4, 1); cairo_line_to(cr, -2, -6); cairo_line_to(cr, 1, 7); cairo_line_to(cr, 3, -2); cairo_line_to(cr, 4, 1); cairo_line_to(cr, 9, 1);
		cairo_stroke(cr);
		break;
	case T_CHECK:   /* 打勾的清單 */
		cairo_rectangle(cr, -7, -9, 14, 18); cairo_stroke(cr);
		cairo_move_to(cr, -3, 0); cairo_line_to(cr, -1, 3); cairo_line_to(cr, 4, -4); cairo_stroke(cr);
		break;
	case T_VIRUS:   /* 盾牌加叉（病毒） */
		cairo_new_sub_path(cr); cairo_arc(cr, 0, 0, 7, 0, 2 * M_PI); cairo_stroke(cr);
		for (int k = 0; k < 4; k++) { double an = k * M_PI / 2 + M_PI / 4; cairo_move_to(cr, 7 * cos(an), 7 * sin(an)); cairo_line_to(cr, 10 * cos(an), 10 * sin(an)); }
		cairo_stroke(cr);
		break;
	case T_SBOM:    /* 方塊（套件） */
		cairo_move_to(cr, 0, -9); cairo_line_to(cr, 8, -4.5); cairo_line_to(cr, 8, 5); cairo_line_to(cr, 0, 9.5); cairo_line_to(cr, -8, 5); cairo_line_to(cr, -8, -4.5); cairo_close_path(cr); cairo_stroke(cr);
		cairo_move_to(cr, -8, -4.5); cairo_line_to(cr, 0, 0); cairo_line_to(cr, 8, -4.5); cairo_move_to(cr, 0, 0); cairo_line_to(cr, 0, 9.5); cairo_stroke(cr);
		break;
	case T_TREND:
		cairo_move_to(cr, -9, 6); cairo_line_to(cr, -3, 0); cairo_line_to(cr, 1, 3); cairo_line_to(cr, 9, -7);
		cairo_stroke(cr);
		cairo_move_to(cr, 5, -7); cairo_line_to(cr, 9, -7); cairo_line_to(cr, 9, -3);
		cairo_stroke(cr);
		break;
	case T_DIAG:   /* 放大鏡＋問號感：放大鏡 */
		cairo_new_sub_path(cr); cairo_arc(cr, -2, -2, 6.5, 0, 2 * M_PI); cairo_stroke(cr);
		cairo_move_to(cr, 3, 3); cairo_line_to(cr, 9, 9); cairo_stroke(cr);
		break;
	case T_SEC:    /* 盾牌 */
		cairo_move_to(cr, 0, -9); cairo_line_to(cr, 8, -6); cairo_curve_to(cr, 8, 3, 5, 7, 0, 10); cairo_curve_to(cr, -5, 7, -8, 3, -8, -6); cairo_close_path(cr);
		cairo_stroke(cr);
		break;
	case T_INTR: case T_LOGS: case T_RESP: ix_glyph(cr, which); break;
	case T_HARD:   /* 鎖頭 */
		cairo_rectangle(cr, -7, -1, 14, 10); cairo_stroke(cr);
		cairo_new_sub_path(cr); cairo_arc(cr, 0, -3, 4.5, M_PI, 2 * M_PI); cairo_stroke(cr);
		cairo_arc(cr, 0, 4, 1.4, 0, 2 * M_PI); cairo_fill(cr);
		break;
	case T_SET:    /* 滑桿 */
		cairo_move_to(cr, -9, -5); cairo_line_to(cr, 9, -5); cairo_move_to(cr, -9, 5); cairo_line_to(cr, 9, 5); cairo_stroke(cr);
		cairo_arc(cr, -3, -5, 2.8, 0, 2 * M_PI); cairo_fill(cr);
		cairo_arc(cr, 4, 5, 2.8, 0, 2 * M_PI); cairo_fill(cr);
		break;
	}
	cairo_restore(cr);
}

cairo_surface_t *dr_app_icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	double k = size / 256.0;
	cairo_scale(cr, k, k);
	pm_rrect(cr, 12, 12, 232, 232, 54, 54);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 12, 0, 244);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.36, 0.85, 0.55);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.10, 0.62, 0.38);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	/* 白色十字加心電圖 */
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_set_line_width(cr, 14);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	cairo_move_to(cr, 48, 138); cairo_line_to(cr, 98, 138); cairo_line_to(cr, 116, 80); cairo_line_to(cr, 142, 188); cairo_line_to(cr, 160, 120); cairo_line_to(cr, 172, 138); cairo_line_to(cr, 208, 138);
	cairo_stroke(cr);
	cairo_set_line_width(cr, 11);
	cairo_move_to(cr, 128, 40); cairo_line_to(cr, 128, 66); cairo_move_to(cr, 115, 53); cairo_line_to(cr, 141, 53);
	cairo_stroke(cr);
	cairo_destroy(cr);
	return s;
}

/* ---------------------------------------------------------------- 背景工作（執行緒） */

typedef struct {
	pthread_t th;
	volatile int running, done;
	volatile int progress;
	DrCheck chk;
	DrItem *items; int nitems;
} CheckJob;
static CheckJob cj;

static void *check_main(void *a)
{
	(void)a;
	dr_check_all(0, 0, &cj.progress, &cj.chk, &cj.items, &cj.nitems);
	__atomic_store_n(&cj.done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void check_start(void)
{
	if (cj.running) return;
	memset(&cj, 0, sizeof cj);
	cj.running = 1;
	if (pthread_create(&cj.th, NULL, check_main, NULL)) { cj.running = 0; toast("%s", _("無法開始體檢")); }
}

#include "gui-fix.h"
#include "gui-pages.h"

/* ---------------------------------------------------------------- 主畫面 */

static const char *const tab_names[T_N] = { N_("總覽"), N_("體檢"), N_("趨勢"), N_("診斷"), N_("安全"), N_("病毒掃描"), N_("套件與漏洞"), N_("設定"), N_("入侵檢查"), N_("日誌"), N_("處置"), N_("安全強化") };
/* 側邊欄的顯示順序（編號不變；入侵檢查、日誌、處置排在安全後面） */
static const int side_order[T_N] = { T_OVER, T_CHECK, T_TREND, T_DIAG, T_SEC, T_HARD, T_INTR, T_LOGS, T_RESP, T_VIRUS, T_SBOM, T_SET };
static const int SIDE_W = 236;

static void draw_side(cairo_t *cr)
{
	box(cr, 0, 0, SIDE_W, H_, 0, P.side, 1);
	dr_fillc(cr, P.line, 1);
	cairo_rectangle(cr, SIDE_W - 1, 0, 1, H_);
	cairo_fill(cr);
	cairo_surface_t *ic = dr_app_icon(36);
	cairo_set_source_surface(cr, ic, 18, 18);
	cairo_paint(cr);
	cairo_surface_destroy(ic);
	txt(cr, 62, 30, 15, 1, P.text, _("主機醫生"));
	txte(cr, 62, 48, SIDE_W - 70, 11, 0, P.dim, _("體檢 · 診斷 · 安全"));
	for (int k = 0; k < T_N; k++) {
		int i = side_order[k];
		double y = 84 + k * 40 + (i == T_SET ? 14 : 0);
		if (i == T_SET) { dr_fillc(cr, P.line, 1); cairo_rectangle(cr, 18, y - 12, SIDE_W - 36, 1); cairo_fill(cr); }
		int sel = tab == i, hv = hov(10, y, SIDE_W - 20, 36);
		if (sel) box(cr, 10, y, SIDE_W - 20, 36, 9, P.accent, 1);
		else if (hv) box(cr, 10, y, SIDE_W - 20, 36, 9, P.hover, 1);
		glyph(cr, i, 32, y + 18, 18, sel ? 0xffffff : P.dim);
		txte(cr, 52, y + 18, SIDE_W - 62, 13.5, sel, sel ? 0xffffff : P.text, _(tab_names[i]));
		if (clk(10, y, SIDE_W - 20, 36)) { tab = i; U->scroll = 0; pm_ui_redraw(U); }
	}
	char b[120] = "";
	if (loaded) snprintf(b, sizeof b, _("歷史：%d 筆採樣"), H.ns);
	txt(cr, 20, H_ - 40, 11, 0, P.dim, b);
	if (loaded && H.ns) {
		char a[64], b2[80];
		dr_fmt_ago(H.s[H.ns - 1].ts, now_, a, sizeof a);
		snprintf(b2, sizeof b2, _("上次採樣：%s"), a);
		txt(cr, 20, H_ - 22, 11, 0, P.dim, b2);
	}
}

static void build(PmUI *u)
{
	U = u;
	dr_pal_set(&P, pm_dark);
	cairo_t *cr = u->cr;
	W_ = u->w; H_ = u->h; mx_ = u->mx; my_ = u->my;
	now_ = time(NULL);
	modal_open = fix_modal_open() || rs_ask.on || hd_modal_open();
	wheel_ = pm_ui_wheel_steps;
	pm_ui_wheel_steps = 0;
	pm_font(cr, 13, 0);
	dr_fillc(cr, P.bg, 1);
	cairo_paint(cr);
	if (frames == 1) { load_history(); }
	frames++;
	int rx, ry;
	int rc = pm_ui_rclick_at(u, &rx, &ry);
	draw_side(cr);
	double cx = SIDE_W, cw = W_ - SIDE_W;
	cairo_save(cr);
	cairo_rectangle(cr, cx, 0, cw, H_);
	cairo_clip(cr);
	if (!loaded) {
		txt(cr, cx + 32, 48, 14, 0, P.dim, _("載入中…"));
		if (frames == 1) pm_ui_redraw(u);
	} else switch (tab) {
	case T_OVER: page_overview(cr, cx, cw); break;
	case T_CHECK: page_check(cr, cx, cw); break;
	case T_TREND: page_trend(cr, cx, cw, rc, rx, ry); break;
	case T_DIAG: page_diag(cr, cx, cw); break;
	case T_SEC: page_sec(cr, cx, cw); break;
	case T_HARD: page_hard(cr, cx, cw); break;
	case T_INTR: page_intr(cr, cx, cw, rc, rx, ry); break;
	case T_LOGS: page_logs(cr, cx, cw, rc, rx, ry); break;
	case T_RESP: page_resp(cr, cx, cw); break;
	case T_VIRUS: page_virus(cr, cx, cw); break;
	case T_SBOM: page_sbom(cr, cx, cw); break;
	case T_SET: page_settings(cr, cx, cw); break;
	}
	cairo_restore(cr);
	if (status[0] && now_ < status_until) {
		pm_font(cr, 13, 0);
		double tw = pm_textw(cr, status) + 32, tx = cx + (cw - tw) / 2, ty = H_ - 54;
		box(cr, tx, ty, tw, 36, 18, P.dark ? 0x4a4a4e : 0x2b2b30, 0.96);
		txt(cr, tx + 16, ty + 18, 13, 0, 0xffffff, status);
	}
	fix_draw_modal(cr);
	rs_modal(cr);
	hd_draw_modal(cr);
	if (frames == 1) pm_ui_redraw(u);
}

static void tick(PmUI *u)
{
	now_ = time(NULL);
	if (status[0] && now_ >= status_until) { status[0] = 0; pm_ui_redraw(u); }
	if (!loaded) return;
	int r = jobs_tick(u);
	if (tab == T_LOGS) pm_ui_tick_ms(lg_busy() ? 250 : 1000);
	static time_t last_min;
	if (now_ / 60 != last_min) { last_min = now_ / 60; pm_ui_redraw(u); }
	if (r) pm_ui_redraw(u);
	if (tab != T_LOGS || !lg_busy()) pm_ui_tick_ms(jobs_busy() ? 200 : 1000);
}

const char *g_check_cat, *g_vs_path;
int dr_gui_main(int page, int dark_force, const char *check_cat)
{
	g_check_cat = check_cat;
	if (g_vs_path && g_vs_path[0] == '/') { snprintf(vs_start_path, sizeof vs_start_path, "%s", g_vs_path); vs_scope = 3; }
	setlocale(LC_ALL, "");
	dr_conf_load(&conf);
	(void)dark_force;
	if (page >= 0 && page < T_N) tab = page;
	pm_ui_native = 1;
	return pm_ui_run(_("主機醫生"), "pomelo-doctor", 1120, 780, build, tick, 1000, dr_app_icon);
}
