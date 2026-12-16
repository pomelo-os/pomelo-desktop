/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui.c — 網路探索的視窗（全部自繪；用 libpomelo 的 pm_ui_run，X11 與原生 Wayland 都能跑）
 *
 * 設計原則「一眼看懂」：掃描完成後第一個畫面是「網路總覽」——頂端狀態橫幅（綠／橘／紅＋一句白話）、
 * 一排數字卡（點了過濾）、縮放到剛好的拓樸圖（有問題的節點放大加光暈、正常的淡化）、右邊待處理清單（依嚴重度）。
 * 色彩語意全程一致：綠＝正常、藍＝新出現、橘＝注意、紅＝衝突或問題、灰＝離線／消失、紫＝不明設備；
 * 每種狀態同時有不同形狀的徽章與文字（色盲友善）。
 *
 * 效能：開啟時只畫外框，歷史快照在第二幀才載入；掃描、封包監聽都在背景執行緒；沒事做時 tick 是 1 秒一次，
 * 只有總覽有紅橘問題且視窗可見時才以低影格率（約 4 fps）做光暈脈動。 */
#define _GNU_SOURCE
#include "ns.h"
#include "topo.h"
#include "pkt.h"
#include "ext.h"
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>

/* ---------------------------------------------------------------- 狀態 */
typedef struct { unsigned bg, side, card, line, text, dim, accent, good, warn, bad, hover, info, purple; int dark; } Pal;
static Pal P;
static PmUI *U;
static int W_, H_, mx_, my_;
enum { T_OVER, T_DEV, T_TOPO, T_ISSUE, T_ASSESS, T_POLICY, T_TOOLS, T_SCAN, T_EXT, T_SET, T_N };
static int tab = T_OVER;
static NsDevs *D, *PREV;
static NsFindings F;
static NsScore SC;
static NsCounts CN;
static NsDiff DF;
static Policy POL;
static int have_pol;
static TGraph G;
static TView V;
static int graph_mode, graph_built, ov_built;
static TGraph GO;                          /* 總覽用：只留問題節點與上游路徑 */
static int loaded, frames, modal_open, notice_ok_, first_run_checked;
static char status[300];
static time_t status_until, now_;
static int sel_dev = -1, sel_find = -1, sel_node = -1, dev_view;       /* dev_view：1＝設備詳情 */
static int issue_kind = -1, dev_filter, dev_cat = -1;
static char search[64];
static int focus_id;
static int scroll_[T_N];
static int wheel_;
static double clip_top_;
static int rc_x, rc_y, rc_flag;
/* 拓樸圖互動：節點拖曳（位置會記住）、框選與批次動作 */
static int drag_kind, press_h = -1, topo_tool;              /* drag_kind：0 平移、1 拖節點、2 框選；topo_tool：0 平移、1 框選 */
static unsigned char *selmask; static int selcap, nsel;
static double *drag_orig; static int drag_orig_n;
static double last_zoom = 1, last_px, last_py, last_gw = 800, last_gh = 500;
static char batch_loc[96];
/* 時間滑桿：檢視歷史快照（唯讀）；hist_idx 0＝最近一次（即時資料） */
static int hist_idx, hist_n, cmp_on;
static time_t hist_ts[64];
static NsDevs *HD, *HP;
static NsFindings HF;
static NsScore HSC;
static void sel_clear(void) { if (selmask) memset(selmask, 0, (size_t)selcap); nsel = 0; }
static void sel_fit(void) { if (selcap < G.nn + 1) { free(selmask); selcap = G.nn + 64; selmask = calloc((size_t)selcap, 1); nsel = 0; } }
static void sel_recount(void) { nsel = 0; for (int i = 0; i < G.nn && selmask; i++) if (selmask[i]) nsel++; }
static void sel_toggle(int i) { sel_fit(); if (i < 0 || i >= G.nn) return; selmask[i] = !selmask[i]; sel_recount(); }

static char fix_text[600];
static char nf_dev[64];
static int show_applied;                                     /* --show-device 找不到的設備（顯示提示用） */
/* 網路工具頁的背景工作：找空 IP、為什麼連不上（都會送探測封包，所以放背景執行緒） */
static pthread_t job_th;
static volatile int job_busy, job_done_flag;
static int job_kind, job_nfree, job_nwhy, job_asked;       /* job_asked：位元 0＝找空 IP 有結果、位元 1＝為什麼連不上有結果 */
static NsFreeIp job_free[8];
static NsWhyStep job_why[12];
static char job_ip[40] = "", plan_buf[9000], hist_buf[6000];
static int plan_ok, hist_ok;
static void copy_text(const char *t)
{
	int pf[2];
	if (pipe(pf)) return;
	if (fork() == 0) { dup2(pf[0], 0); close(pf[1]); execlp("sh", "sh", "-c", "wl-copy 2>/dev/null || xclip -selection clipboard 2>/dev/null", (char *)NULL); _exit(127); }
	close(pf[0]);
	if (write(pf[1], t, strlen(t))) {}
	close(pf[1]);
}

/* 掃描工作 */
static pthread_t scan_th;
static volatile int scanning, scan_done;
static NsProgress PG;
static NsScanOpt OPT;
static NsDevs *NEWD, *NEWPREV, *NEWBASE;
static NsFindings NEWF;
static NsScore NEWSC;
static NsDiff NEWDF;
static char opt_range[64] = "", opt_ports[128] = "common", opt_comm[96] = "";
static char opt_v3user[64] = "", opt_v3ap[96] = "", opt_v3pp[96] = "";
static int opt_snmpv, opt_v3auth, opt_v3priv;          /* 0＝v2c、1＝v3；驗證／加密選單索引 */
static const int v3auth_map[] = { 0, 4, 5, 6, 2, 1 };  /* 無、SHA-256、SHA-384、SHA-512、SHA-1、MD5（不安全） */
static int opt_speed, opt_snmp, opt_pkexec, opt_deep, opt_notify, opt_auto_topo = 1;
static int pulse_phase;
static time_t pulse_until;                  /* 光暈只脈動前 20 秒，之後靜止（不空轉） */
extern long ns_t_start_ms;

static void graphs_dirty(void);
static void toast(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void toast(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(status, sizeof status, fmt, ap);
	va_end(ap);
	status_until = time(NULL) + 6;
}

static void pal_set(int dark)
{
	if (dark) P = (Pal){ .bg = 0x17191d, .side = 0x1f2227, .card = 0x23262c, .line = 0x383d46, .text = 0xe8eaee, .dim = 0x9aa1ad, .accent = 0x5aa2ff, .good = 0x4cc57d, .warn = 0xffa93a, .bad = 0xff6b6b, .hover = 0x2d3139, .info = 0x5aa2ff, .purple = 0xb08cf5, .dark = 1 };
	else P = (Pal){ .bg = 0xf4f6f9, .side = 0xe9edf2, .card = 0xffffff, .line = 0xd6dbe3, .text = 0x1b1f27, .dim = 0x626a77, .accent = 0x2468d1, .good = 0x1f8a4c, .warn = 0xc77412, .bad = 0xc92a2a, .hover = 0xe6eaf0, .info = 0x2468d1, .purple = 0x7a49c4, .dark = 0 };
}

/* ---------------------------------------------------------------- 繪圖小工具 */
static void fillc(cairo_t *cr, unsigned c, double a) { cairo_set_source_rgba(cr, ((c >> 16) & 255) / 255.0, ((c >> 8) & 255) / 255.0, (c & 255) / 255.0, a); }
static unsigned mix(unsigned a, unsigned b, double t)
{
	int r = (int)(((a >> 16) & 255) * (1 - t) + ((b >> 16) & 255) * t), g = (int)(((a >> 8) & 255) * (1 - t) + ((b >> 8) & 255) * t), bl = (int)((a & 255) * (1 - t) + (b & 255) * t);
	return (unsigned)(r << 16 | g << 8 | bl);
}
static void box(cairo_t *cr, double x, double y, double w, double h, double r, unsigned c, double a)
{
	if (w <= 0 || h <= 0) return;
	pm_rrect(cr, x, y, w, h, r, r);
	fillc(cr, c, a);
	cairo_fill(cr);
}
static void card(cairo_t *cr, double x, double y, double w, double h)
{
	box(cr, x - 0.5, y - 0.5, w + 1, h + 1, 12, P.line, 1);
	box(cr, x, y, w, h, 11.5, P.card, 1);
}
static void ptext(cairo_t *cr, double x, double yc, const char *s)
{
	char b[1200];
	ns_cpy(b, sizeof b, s);
	pm_text(cr, x, yc, b);
}
static void txt(cairo_t *cr, double x, double yc, double size, int bold, unsigned col, const char *s)
{
	pm_font(cr, size, bold);
	fillc(cr, col, 1);
	ptext(cr, x, yc, s);
}
static void txtr(cairo_t *cr, double xr, double yc, double size, int bold, unsigned col, const char *s)
{
	pm_font(cr, size, bold);
	fillc(cr, col, 1);
	ptext(cr, xr - pm_textw(cr, s), yc, s);
}
static void txtc(cairo_t *cr, double xc, double yc, double size, int bold, unsigned col, const char *s)
{
	pm_font(cr, size, bold);
	fillc(cr, col, 1);
	ptext(cr, xc - pm_textw(cr, s) / 2, yc, s);
}
static void txte(cairo_t *cr, double x, double yc, double w, double size, int bold, unsigned col, const char *s)
{
	char b[400];
	pm_font(cr, size, bold);
	{ char c2[600]; ns_cpy(c2, sizeof c2, s); pm_ellipsize(cr, c2, w, b, sizeof b); }
	fillc(cr, col, 1);
	pm_text(cr, x, yc, b);
}
static double para(cairo_t *cr, double x, double y, double w, double size, unsigned col, double lh, const char *s, int draw)
{
	pm_font(cr, size, 0);
	double yy = y;
	const char *p = s;
	while (*p) {
		size_t ll = strcspn(p, "\n"), done = 0;
		if (ll == 0) { yy += lh * 0.6; p++; continue; }
		while (done < ll) {
			size_t k = pm_text_fit(cr, p + done, ll - done, w);
			if (draw) {
				char b[400];
				snprintf(b, sizeof b, "%.*s", (int)(k < sizeof b - 1 ? k : sizeof b - 1), p + done);
				fillc(cr, col, 1);
				ptext(cr, x, yy + lh / 2, b);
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
static int inside(double x, double y, double w, double h) { return mx_ >= x && mx_ < x + w && my_ >= y && my_ < y + h && my_ >= clip_top_; }
static int hov(double x, double y, double w, double h) { return !modal_open && inside(x, y, w, h); }
static int clk(double x, double y, double w, double h)
{
	if (modal_open || !U->clicked || U->claimed || !inside(x, y, w, h)) return 0;
	U->claimed = 1;
	return 1;
}
enum { B_NORMAL, B_PRIMARY, B_DANGER, B_GHOST };
static double btn_w(cairo_t *cr, const char *l) { pm_font(cr, 13, 0); return pm_textw(cr, l) + 28; }
static int button(cairo_t *cr, double x, double y, double w, double h, const char *label, int style)
{
	int hv = hov(x, y, w, h);
	unsigned bg = style == B_PRIMARY ? P.accent : style == B_DANGER ? P.bad : P.card;
	if (style == B_GHOST) { if (hv) box(cr, x, y, w, h, 8, P.hover, 1); }
	else {
		if (style == B_NORMAL) box(cr, x - 0.5, y - 0.5, w + 1, h + 1, 8.5, P.line, 1);
		box(cr, x, y, w, h, 8, hv ? mix(bg, P.dark ? 0xffffff : 0x000000, 0.1) : bg, 1);
	}
	txtc(cr, x + w / 2, y + h / 2, 13, style == B_PRIMARY || style == B_DANGER, style == B_PRIMARY || style == B_DANGER ? 0xffffff : style == B_GHOST ? P.accent : P.text, label);
	return clk(x, y, w, h);
}
static int toggle(cairo_t *cr, double x, double y, int *v)
{
	box(cr, x, y, 42, 24, 12, *v ? P.good : (P.dark ? 0x48484c : 0xcfd3da), 1);
	cairo_arc(cr, x + (*v ? 30 : 12), y + 12, 9.5, 0, 2 * M_PI);
	fillc(cr, 0xffffff, 1);
	cairo_fill(cr);
	if (clk(x, y, 42, 24)) { *v = !*v; return 1; }
	return 0;
}
static int segment(cairo_t *cr, double x, double y, double h, const char *const *labels, int n, int *v)
{
	double ws[8], tot = 0;
	for (int i = 0; i < n; i++) { pm_font(cr, 13, 0); ws[i] = pm_textw(cr, _(labels[i])) + 24; tot += ws[i]; }
	box(cr, x, y, tot + 4, h, 9, P.dark ? 0x353941 : 0xe2e6ec, 1);
	double xx = x + 2;
	int ch = 0;
	for (int i = 0; i < n; i++) {
		int sel = *v == i;
		if (sel) box(cr, xx, y + 2, ws[i], h - 4, 7, P.dark ? 0x5b616d : 0xffffff, 1);
		txtc(cr, xx + ws[i] / 2, y + h / 2, 13, sel, sel ? P.text : P.dim, _(labels[i]));
		if (clk(xx, y, ws[i], h) && *v != i) { *v = i; ch = 1; }
		xx += ws[i];
	}
	return ch;
}
/* 單行輸入框 */
static int input(cairo_t *cr, double x, double y, double w, double h, char *buf, size_t n, int id, const char *hint, int secret)
{
	int foc = focus_id == id, ch = 0;
	box(cr, x - 1, y - 1, w + 2, h + 2, 8, foc ? P.accent : P.line, 1);
	box(cr, x, y, w, h, 7, P.card, 1);
	if (clk(x, y, w, h)) { focus_id = id; foc = 1; }
	else if (U->clicked && !U->claimed && !inside(x, y, w, h) && focus_id == id) focus_id = 0;
	if (foc && U->keylen > 0 && !(U->keystate & (ControlMask | Mod1Mask))) {
		if (U->key == XK_BackSpace) { size_t l = strlen(buf); if (l) { while (l > 0 && ((unsigned char)buf[l - 1] & 0xC0) == 0x80) l--; if (l) l--; while (l > 0 && ((unsigned char)buf[l] & 0xC0) == 0x80) l--; buf[l] = 0; ch = 1; } }
		else if ((unsigned char)U->keybuf[0] >= 32 && strlen(buf) + (size_t)U->keylen < n) { strncat(buf, U->keybuf, (size_t)U->keylen); ch = 1; }
	} else if (foc && U->key == XK_BackSpace) { size_t l = strlen(buf); if (l) { while (l > 0 && ((unsigned char)buf[l - 1] & 0xC0) == 0x80) l--; if (l) l--; while (l > 0 && ((unsigned char)buf[l] & 0xC0) == 0x80) l--; buf[l] = 0; ch = 1; } }
	char show[200];
	if (secret) { size_t k = strlen(buf); if (k > 150) k = 150; memset(show, '*', k); show[k] = 0; } else ns_cpy(show, sizeof show, buf);
	if (!show[0] && !foc) txte(cr, x + 10, y + h / 2, w - 20, 13, 0, P.dim, hint);
	else txte(cr, x + 10, y + h / 2, w - 20, 13, 0, P.text, show);
	if (foc && (pulse_phase & 2)) { pm_font(cr, 13, 0); double tw = pm_textw(cr, show); fillc(cr, P.text, 1); cairo_rectangle(cr, x + 11 + tw, y + 7, 1.5, h - 14); cairo_fill(cr); }
	return ch;
}
static unsigned sev_col(int sev) { return sev >= 4 ? P.bad : sev == 3 ? P.warn : sev == 2 ? P.info : P.dim; }
static unsigned state_col(int st)
{
	static const unsigned lite[6] = { 0x1f8a4c, 0x2468d1, 0xc77412, 0xc92a2a, 0x7a808a, 0x7a49c4 }, dark[6] = { 0x4cc57d, 0x5aa2ff, 0xffa93a, 0xff6b6b, 0xa0a6b0, 0xb08cf5 };
	return (P.dark ? dark : lite)[st < 0 || st > 5 ? 0 : st];
}
static const char *sev_name(int s) { return s >= 5 ? _("嚴重") : s == 4 ? _("問題") : s == 3 ? _("警告") : s == 2 ? _("注意") : _("資訊"); }
static const char *kind_name(int k) { static const char *const n[] = { N_("衝突"), N_("異常設備"), N_("埠政策"), N_("封包異常"), N_("安全評估"), N_("建議") }; return k >= 0 && k < 6 ? _(n[k]) : ""; }

/* 狀態徽章（和拓樸圖一樣的形狀）：借 topo-draw 的 tg_state_color，這裡畫小形狀 */
static void badge(cairo_t *cr, int st, double cx, double cy, double r)
{
	unsigned c = state_col(st);
	cairo_new_path(cr);
	fillc(cr, c, 1);
	switch (st) {
	case TS_OK: cairo_arc(cr, cx, cy, r, 0, 7); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_set_line_width(cr, r * .28); cairo_move_to(cr, cx - r * .45, cy); cairo_line_to(cr, cx - r * .1, cy + r * .4); cairo_line_to(cr, cx + r * .5, cy - r * .4); cairo_stroke(cr); break;
	case TS_NEW: for (int i = 0; i < 10; i++) { double a = -M_PI / 2 + i * M_PI / 5, rr = i % 2 ? r * .45 : r * 1.15; if (!i) cairo_move_to(cr, cx + rr * cos(a), cy + rr * sin(a)); else cairo_line_to(cr, cx + rr * cos(a), cy + rr * sin(a)); } cairo_close_path(cr); cairo_fill(cr); break;
	case TS_WARN: cairo_move_to(cr, cx, cy - r * 1.1); cairo_line_to(cr, cx + r * 1.1, cy + r * .9); cairo_line_to(cr, cx - r * 1.1, cy + r * .9); cairo_close_path(cr); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_rectangle(cr, cx - r * .12, cy - r * .35, r * .24, r * .6); cairo_fill(cr); break;
	case TS_BAD: pm_rrect(cr, cx - r, cy - r, r * 2, r * 2, r * .3, r * .3); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_set_line_width(cr, r * .28); cairo_move_to(cr, cx - r * .45, cy - r * .45); cairo_line_to(cr, cx + r * .45, cy + r * .45); cairo_move_to(cr, cx + r * .45, cy - r * .45); cairo_line_to(cr, cx - r * .45, cy + r * .45); cairo_stroke(cr); break;
	case TS_GONE: cairo_arc(cr, cx, cy, r, 0, 7); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_rectangle(cr, cx - r * .55, cy - r * .13, r * 1.1, r * .26); cairo_fill(cr); break;
	default: cairo_move_to(cr, cx, cy - r * 1.2); cairo_line_to(cr, cx + r, cy); cairo_line_to(cr, cx, cy + r * 1.2); cairo_line_to(cr, cx - r, cy); cairo_close_path(cr); cairo_fill(cr); break;
	}
}

/* ---------------------------------------------------------------- 資料載入與分析 */
static void graphs_dirty(void) { graph_built = 0; ov_built = 0; plan_ok = 0; hist_ok = 0; }
static void hist_load(int idx)
{
	if (HD) { nd_free(HD); free(HD); HD = NULL; }
	if (HP) { nd_free(HP); free(HP); HP = NULL; }
	fnd_free(&HF); memset(&HF, 0, sizeof HF);
	hist_idx = 0;
	if (idx <= 0) return;
	HD = calloc(1, sizeof *HD); HP = calloc(1, sizeof *HP);
	nd_init(HD); nd_init(HP);
	if (ns_load_at(HD, HP, idx)) { nd_free(HD); free(HD); HD = NULL; nd_free(HP); free(HP); HP = NULL; return; }
	ns_analyze(HD, HP, NULL, &HF, &HSC, 0);
	hist_idx = idx;
}
static void rebuild_graph(void)
{
	if (!D) return;
	NsDevs *dv = hist_idx && HD ? HD : D;
	tg_build(&G, dv, hist_idx && HD ? &HF : &F, graph_mode);
	tg_layout(&G, 0);
	if (!hist_idx) tg_pos_apply(&G, dv);                  /* 使用者拖曳過的位置（原子寫入的 topo-pos） */
	graph_built = 1;
	hist_n = store_snap_list(hist_ts, 64);
	V.zoom = 0;
	sel_clear();
	sel_node = -1;
	V.focus_dev = -1;
}
static void reanalyze(void)
{
	if (!D) return;
	fnd_free(&F);
	have_pol = policy_load(&POL) == 0;
	ns_analyze(D, PREV, NULL, &F, &SC, 0);
	ns_counts(D, &F, &CN);
	graphs_dirty();
}
static void load_cached(void)
{
	D = calloc(1, sizeof *D); PREV = calloc(1, sizeof *PREV);
	nd_init(D); nd_init(PREV);
	if (ns_load_cached(D, PREV) == 0) {
		memset(&DF, 0, sizeof DF);
		for (int i = 0; i < D->n; i++) { if (D->d[i]->flags & NS_F_NEW) DF.nnew++; if (D->d[i]->flags & NS_F_GONE) DF.ngone++; if (D->d[i]->flags & NS_F_IPCHG) DF.nipchg++; }
		NsDevs base;
		nd_init(&base);
		store_baseline_load(&base);
		load_pkt_events(D);                  /* 封包監看記錄（packet-events.tsv）：封包異常項目與「在封包分析器中查看」要用 */
		fnd_free(&F);
		have_pol = policy_load(&POL) == 0;
		ns_analyze(D, PREV, &base, &F, &SC, 0);
		nd_free(&base);
		ns_counts(D, &F, &CN);
	}
	notice_ok_ = ns_conf_int("netscan.notice_ok", 0);
	pulse_until = time(NULL) + 20;
	if (getenv("NS_TEST_JOBS")) {          /* 截圖用：不探測，直接放範例結果（實際功能由命令列在實驗室驗證過） */
		snprintf(job_free[0].ip, sizeof job_free[0].ip, "172.29.77.250"); snprintf(job_free[1].ip, sizeof job_free[1].ip, "172.29.77.249"); snprintf(job_free[2].ip, sizeof job_free[2].ip, "172.29.77.248");
		for (int i = 0; i < 3; i++) job_free[i].how = 1;
		job_nfree = 3; job_asked = 3; snprintf(job_ip, sizeof job_ip, "172.29.77.20");
		static const struct { int ok; const char *s, *d; } w[] = { { 1, "同網段檢查", "這個 IP 和本機在同一個網段，可以直接用 ARP 找到" }, { 1, "閘道可達", "預設閘道 172.29.77.3 有回應" }, { 1, "ARP（二層）", "找到 MAC 位址，設備在網路上而且回應 ARP" }, { 0, "ICMP ping", "ARP 有但 ping 沒回應：設備或防火牆擋掉 ping（正常的防護，不代表壞了）" }, { 1, "TCP 埠", "有開放的埠，服務正常" }, { 0, "IP 衝突", "這個 IP 有衝突紀錄（兩個 MAC 搶用），請看衝突頁" } };
		for (int i = 0; i < 6; i++) { job_why[i].ok = w[i].ok; snprintf(job_why[i].step, sizeof job_why[i].step, "%s", _(w[i].s)); snprintf(job_why[i].detail, sizeof job_why[i].detail, "%s", _(w[i].d)); }
		job_nwhy = 6;
	}
	opt_auto_topo = ns_conf_int("netscan.auto_topo", 1);
	opt_notify = ns_conf_int("netscan.notify", 0);
	opt_deep = 0;
	if (!opt_range[0]) {
		NsIface ifs[8];
		if (ns_ifaces(ifs, 8) > 0) { int pr = ifs[0].prefix < 24 ? 24 : ifs[0].prefix; uint32_t m = ~(0xffffffffu >> pr); char b[16]; ns_ip_str(ifs[0].addr & m, b); snprintf(opt_range, sizeof opt_range, "%s/%d", b, pr); }
	}
	if (D->env.range[0]) ns_cpy(opt_range, sizeof opt_range, D->env.range);
}

static void *scan_main(void *a)
{
	(void)a;
	ns_run_full(NEWD, NEWPREV, NEWBASE, &OPT, &PG, &NEWF, &NEWSC, &NEWDF);
	__atomic_store_n(&scan_done, 1, __ATOMIC_RELEASE);
	return NULL;
}
static void scan_start(int only_ip_idx)
{
	if (scanning) return;
	if (!notice_ok_) { toast("%s", _("請先到「設定」同意使用須知")); return; }
	NsCidr c;
	ns_scan_opt_default(&OPT);
	ns_cpy(OPT.range, sizeof OPT.range, opt_range);
	OPT.speed = opt_speed;
	ns_cpy(OPT.ports, sizeof OPT.ports, opt_ports);
	OPT.use_pkexec = opt_pkexec;
	if (only_ip_idx >= 0 && D && only_ip_idx < D->n) { OPT.only_ip_set = 1; ns_cpy(OPT.only_ip, sizeof OPT.only_ip, D->d[only_ip_idx]->ip); snprintf(OPT.range, sizeof OPT.range, "%s/32", D->d[only_ip_idx]->ip); }
	if (ns_range_parse(OPT.range, &c)) { toast("%s", _("範圍格式不對")); return; }
	int chk = ns_range_check(&c);
	if (chk == NS_R_PUBLIC) { toast("%s", _("拒絕：這不是私有網段，本工具不掃描公網位址")); return; }
	if (chk == NS_R_TOOBIG || chk == NS_R_BAD) { toast("%s", _("拒絕：範圍太大（最大 /22）")); return; }
	if (chk == NS_R_CONFIRM) {
		const char *b[] = { _("取消"), _("我有權限，開始掃描") };
		if (pm_ask(_("確認掃描範圍"), "pomelo-netscan", NULL, _("這個範圍超過 /24。請確認這是你有權限掃描的網路。"), b, 2, 0, 0) != 1) return;
	}
	if (opt_snmp && opt_snmpv == 1 && opt_v3user[0]) {
		OPT.do_snmp = 1; OPT.snmp.ver = 3;
		ns_cpy(OPT.snmp.user, sizeof OPT.snmp.user, opt_v3user);
		OPT.snmp.auth = v3auth_map[opt_v3auth]; OPT.snmp.priv = opt_v3priv;
		ns_cpy(OPT.snmp.authpass, sizeof OPT.snmp.authpass, opt_v3ap); ns_cpy(OPT.snmp.privpass, sizeof OPT.snmp.privpass, opt_v3pp);
	} else if (opt_snmp && opt_comm[0]) { OPT.do_snmp = 1; ns_cpy(OPT.snmp.community, sizeof OPT.snmp.community, opt_comm); OPT.snmp.ver = 1; }
	NEWD = calloc(1, sizeof *NEWD); NEWPREV = calloc(1, sizeof *NEWPREV); NEWBASE = calloc(1, sizeof *NEWBASE);
	nd_init(NEWD); nd_init(NEWPREV); nd_init(NEWBASE);
	NEWD->env.tls_deep = opt_deep;
	memset(&NEWF, 0, sizeof NEWF);
	memset(&PG, 0, sizeof PG);
	scan_done = 0;
	scanning = 1;
	if (pthread_create(&scan_th, NULL, scan_main, NULL)) { scanning = 0; toast("%s", _("無法開始掃描")); }
}
static void scan_finish(void)
{
	pthread_join(scan_th, NULL);
	scanning = 0;
	if (PG.msg[0] && !NEWD->n) { toast("%s", PG.msg); nd_free(NEWD); nd_free(NEWPREV); nd_free(NEWBASE); free(NEWD); free(NEWPREV); free(NEWBASE); return; }
	if (OPT.only_ip_set) {                      /* 重新掃描單一設備：只更新那一台 */
		NsDev *nw = nd_find_ip(NEWD, OPT.only_ip), *old = D ? nd_find_ip(D, OPT.only_ip) : NULL;
		if (nw && old) { time_t fs = old->first_seen; int fl = old->flags; *old = *nw; old->first_seen = fs; old->flags |= fl & (NS_F_KNOWN | NS_F_NEW); }
		nd_free(NEWD); nd_free(NEWPREV); nd_free(NEWBASE); free(NEWD); free(NEWPREV); free(NEWBASE);
		reanalyze();
		toast("%s", _("已重新掃描這台設備"));
		return;
	}
	nd_free(D); nd_free(PREV); fnd_free(&F);
	free(D); free(PREV);
	D = NEWD; PREV = NEWPREV;
	nd_free(NEWBASE); free(NEWBASE);
	F = NEWF; SC = NEWSC; DF = NEWDF;
	ns_counts(D, &F, &CN);
	have_pol = policy_load(&POL) == 0;
	graphs_dirty();
	if (opt_auto_topo) tab = T_OVER;
	sel_find = -1; sel_dev = -1; dev_view = 0;
	toast(_("掃描完成：%d 台設備，%d 個待處理項目"), CN.total, SC.ncrit + SC.nhigh + SC.nmed);
}

/* ---------------------------------------------------------------- 文字組合 */
static void dev_sentence(const NsDev *d, char *out, size_t n)
{
	char what[200], where[260], ports[120] = "", prob[80];
	const char *model = d->model[0] ? d->model : d->make[0] ? d->make : "";
	if (model[0]) snprintf(what, sizeof what, _("這是一台 %s（%s）"), model, ns_cat_name(d->cat));
	else snprintf(what, sizeof what, _("這是一台%s"), ns_cat_name(d->cat));
	ns_dev_where(d, where, sizeof where);
	size_t k = 0;
	for (int i = 0; i < d->nport && i < 6; i++) k += (size_t)snprintf(ports + k, sizeof ports - k, "%s%d", k ? "／" : "", d->ports[i].port);
	int nf = 0;
	for (int i = 0; i < F.n; i++) { const NsFinding *f = &F.f[i]; if (f->ignored || f->sev < 3) continue; for (int q = 0; q < f->ndev; q++) if (!strcmp(f->macs[q], d->mac) && !strcmp(f->ips[q], d->ip)) nf++; }
	if (nf) snprintf(prob, sizeof prob, _("有 %d 項問題需要處理"), nf); else snprintf(prob, sizeof prob, "%s", _("沒有發現問題"));
	snprintf(out, n, _("%s，%s。作業系統 %s（可信度 %d%%）%s%s，%s。"), what, where, d->os, d->os_conf, ports[0] ? _("，開放 ") : "", ports, prob);
}
static int dev_state_of(const NsDev *d)
{
	if (d->flags & NS_F_GONE) return TS_GONE;
	for (int i = 0; i < F.n; i++) { const NsFinding *f = &F.f[i]; if (f->ignored || f->sev < 3) continue; for (int q = 0; q < f->ndev; q++) if (!strcmp(f->macs[q], d->mac) && !strcmp(f->ips[q], d->ip)) return f->sev >= 4 ? TS_BAD : TS_WARN; }
	if (d->anom_score >= 50 && !(d->flags & NS_F_KNOWN)) return TS_UNKNOWN;
	if (d->pol_bad) return TS_WARN;
	if (d->flags & NS_F_NEW) return TS_NEW;
	return TS_OK;
}
static int find_dev_index(const char *mac, const char *ip)
{
	if (!D) return -1;
	for (int i = 0; i < D->n; i++) if ((mac[0] && !strcmp(D->d[i]->mac, mac) && !strcmp(D->d[i]->ip, ip)) || (!mac[0] && !strcmp(D->d[i]->ip, ip))) return i;
	for (int i = 0; i < D->n; i++) if (ip[0] && !strcmp(D->d[i]->ip, ip)) return i;
	return -1;
}
static int find_dev_by(const char *key) { if (!D || !key[0]) return -1; for (int i = 0; i < D->n; i++) if (!strcasecmp(D->d[i]->mac, key) || !strcmp(D->d[i]->ip, key)) return i; return -1; }
static __attribute__((unused)) int node_of_dev(int di) { for (int i = 0; i < G.nn; i++) if (G.n[i].dev == di) return i; return -1; }
static int node_of_dev_in(const TGraph *g, int di) { for (int i = 0; i < g->nn; i++) if (g->n[i].dev == di) return i; return -1; }

/* ---------------------------------------------------------------- 側邊欄 */
static const char *const tab_names[T_N] = { N_("網路總覽"), N_("設備"), N_("拓樸圖"), N_("待處理"), N_("安全評估"), N_("埠政策"), N_("網路工具"), N_("掃描"), N_("外部檢測"), N_("設定") };
static const int SIDE_W = 200;
static void glyph(cairo_t *cr, int i, double cx, double cy, double s, unsigned col)
{
	cairo_new_path(cr);
	cairo_save(cr);
	cairo_translate(cr, cx, cy);
	cairo_scale(cr, s / 20.0, s / 20.0);
	fillc(cr, col, 1);
	cairo_set_line_width(cr, 1.9);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	switch (i) {
	case T_OVER: pm_rrect(cr, -9, -8, 8, 7, 2, 2); cairo_stroke(cr); pm_rrect(cr, 1, -8, 8, 7, 2, 2); cairo_stroke(cr); pm_rrect(cr, -9, 1, 8, 7, 2, 2); cairo_stroke(cr); pm_rrect(cr, 1, 1, 8, 7, 2, 2); cairo_stroke(cr); break;
	case T_DEV: pm_rrect(cr, -9, -7, 18, 11, 2, 2); cairo_stroke(cr); cairo_move_to(cr, -5, 8); cairo_line_to(cr, 5, 8); cairo_stroke(cr); break;
	case T_TOPO: cairo_arc(cr, 0, -6, 3, 0, 7); cairo_fill(cr); cairo_arc(cr, -7, 6, 3, 0, 7); cairo_fill(cr); cairo_arc(cr, 7, 6, 3, 0, 7); cairo_fill(cr); cairo_move_to(cr, 0, -3); cairo_line_to(cr, -7, 3); cairo_move_to(cr, 0, -3); cairo_line_to(cr, 7, 3); cairo_stroke(cr); break;
	case T_ISSUE: cairo_move_to(cr, 0, -9); cairo_line_to(cr, 9, 7); cairo_line_to(cr, -9, 7); cairo_close_path(cr); cairo_stroke(cr); cairo_move_to(cr, 0, -3); cairo_line_to(cr, 0, 2); cairo_stroke(cr); cairo_arc(cr, 0, 5, 0.9, 0, 7); cairo_fill(cr); break;
	case T_ASSESS: cairo_move_to(cr, 0, -9); cairo_line_to(cr, 8, -5); cairo_line_to(cr, 7, 3); cairo_curve_to(cr, 5, 7, 2, 8, 0, 9); cairo_curve_to(cr, -2, 8, -5, 7, -7, 3); cairo_line_to(cr, -8, -5); cairo_close_path(cr); cairo_stroke(cr); break;
	case T_POLICY: pm_rrect(cr, -7, -9, 14, 18, 2, 2); cairo_stroke(cr); cairo_move_to(cr, -3, -3); cairo_line_to(cr, 3, -3); cairo_move_to(cr, -3, 1); cairo_line_to(cr, 3, 1); cairo_move_to(cr, -3, 5); cairo_line_to(cr, 1, 5); cairo_stroke(cr); break;
	case T_TOOLS: cairo_move_to(cr, -8, 8); cairo_line_to(cr, 3, -3); cairo_stroke(cr); cairo_arc(cr, 5, -5, 4, 0, 7); cairo_stroke(cr); cairo_move_to(cr, -1, 8); cairo_line_to(cr, 8, 8); cairo_stroke(cr); break;
	case T_EXT: cairo_arc(cr, 0, 0, 8, 0, 7); cairo_stroke(cr); cairo_move_to(cr, -8, 0); cairo_line_to(cr, 8, 0); cairo_stroke(cr); cairo_save(cr); cairo_scale(cr, 0.45, 1); cairo_arc(cr, 0, 0, 8, 0, 7); cairo_restore(cr); cairo_stroke(cr); break;
	case T_SCAN: cairo_arc(cr, 0, 0, 8, 0, 7); cairo_stroke(cr); cairo_arc(cr, 0, 0, 3.5, 0, 7); cairo_stroke(cr); cairo_move_to(cr, 0, 0); cairo_line_to(cr, 7, -6); cairo_stroke(cr); break;
	default: cairo_arc(cr, 0, 0, 3, 0, 7); cairo_stroke(cr); for (int k = 0; k < 8; k++) { double a = k * M_PI / 4; cairo_move_to(cr, 6 * cos(a), 6 * sin(a)); cairo_line_to(cr, 9 * cos(a), 9 * sin(a)); } cairo_stroke(cr); break;
	}
	cairo_restore(cr);
}
cairo_surface_t *ns_app_icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	double k = size / 64.0;
	cairo_scale(cr, k, k);
	pm_rrect(cr, 2, 2, 60, 60, 14, 14);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, 64);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.30, 0.62, 1.0);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.12, 0.38, 0.85);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_set_line_width(cr, 3);
	cairo_move_to(cr, 32, 20); cairo_line_to(cr, 16, 44); cairo_move_to(cr, 32, 20); cairo_line_to(cr, 48, 44); cairo_move_to(cr, 16, 44); cairo_line_to(cr, 48, 44); cairo_stroke(cr);
	for (int i = 0; i < 3; i++) { double x = i == 0 ? 32 : i == 1 ? 16 : 48, y = i == 0 ? 20 : 44; cairo_arc(cr, x, y, 6.5, 0, 7); cairo_fill(cr); }
	cairo_set_source_rgba(cr, 0.12, 0.38, 0.85, 1);
	cairo_arc(cr, 32, 20, 2.5, 0, 7); cairo_fill(cr);
	cairo_destroy(cr);
	return s;
}
static void draw_side(cairo_t *cr)
{
	box(cr, 0, 0, SIDE_W, H_, 0, P.side, 1);
	fillc(cr, P.line, 1);
	cairo_rectangle(cr, SIDE_W - 1, 0, 1, H_);
	cairo_fill(cr);
	cairo_surface_t *ic = ns_app_icon(34);
	cairo_set_source_surface(cr, ic, 16, 16);
	cairo_paint(cr);
	cairo_surface_destroy(ic);
	txt(cr, 58, 28, 15, 1, P.text, _("網路探索"));
	txte(cr, 58, 46, SIDE_W - 66, 11, 0, P.dim, _("盤點 · 診斷 · 安全"));
	for (int i = 0; i < T_N; i++) {
		double y = 70 + i * 38 + (i == T_SET ? 8 : 0);
		int sel = tab == i, hv = hov(10, y, SIDE_W - 20, 36);
		if (sel) box(cr, 10, y, SIDE_W - 20, 36, 9, P.accent, 1);
		else if (hv) box(cr, 10, y, SIDE_W - 20, 36, 9, P.hover, 1);
		glyph(cr, i, 30, y + 18, 17, sel ? 0xffffff : P.dim);
		txte(cr, 48, y + 18, SIDE_W - 90, 13.5, sel, sel ? 0xffffff : P.text, _(tab_names[i]));
		int cnt = i == T_ISSUE ? fnd_pending_count(&F) : 0;      /* 與「待處理」清單的項數一致 */
		if (cnt && i == T_ISSUE) { char b[16]; snprintf(b, sizeof b, "%d", cnt); box(cr, SIDE_W - 44, y + 9, 26, 18, 9, sel ? 0xffffff : (SC.ncrit + SC.nhigh ? P.bad : P.warn), 1); txtc(cr, SIDE_W - 31, y + 18, 11, 1, sel ? P.accent : 0xffffff, b); }
		if (clk(10, y, SIDE_W - 20, 36)) { tab = i; dev_view = 0; V.focus_dev = -1; sel_node = -1; V.sel = -1; pulse_until = time(NULL) + 20; pm_ui_redraw(U); }
	}
	/* 常駐圖例（色彩語意） */
	double ly = H_ - 148;
	txt(cr, 18, ly, 11, 1, P.dim, _("圖例"));
	static const int order[6] = { TS_OK, TS_NEW, TS_WARN, TS_BAD, TS_GONE, TS_UNKNOWN };
	for (int i = 0; i < 6; i++) {
		double x = 18 + (i % 2) * 90, y = ly + 20 + (i / 2) * 20;
		badge(cr, order[i], x + 5, y, 5);
		txte(cr, x + 15, y + 1, i % 2 ? SIDE_W - x - 20 : 70, 11, 0, P.text, tg_state_name(order[i]));      /* 翻譯後較長：超出就用刪節號，不蓋到旁邊那欄 */
	}
	char b[100] = "";
	if (D && D->env.scan_time) { struct tm tm; time_t t = D->env.scan_time; localtime_r(&t, &tm); snprintf(b, sizeof b, _("上次掃描 %d/%d %02d:%02d"), tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min); }
	txte(cr, 18, H_ - 22, SIDE_W - 28, 11, 0, P.dim, b);
}

/* ---------------------------------------------------------------- 總覽 */
static int status_level(void) { return SC.ncrit || SC.nhigh ? 3 : SC.nmed ? 2 : 1; }
static void goto_issue(int kind) { tab = T_ISSUE; issue_kind = kind; sel_find = -1; }
static void page_overview(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22;
	if (!D || !D->n) {
		card(cr, x, y, w, 260);
		fillc(cr, P.accent, 1);
		cairo_surface_t *ic = ns_app_icon(72);
		cairo_set_source_surface(cr, ic, x + w / 2 - 36, y + 26);
		cairo_paint(cr);
		cairo_surface_destroy(ic);
		if (scanning) {
			txtc(cr, x + w / 2, y + 128, 20, 1, P.text, _("掃描中…"));
			char b[200];
			snprintf(b, sizeof b, "%s　%s", PG.phase_name, PG.msg);
			txtc(cr, x + w / 2, y + 156, 13, 0, P.dim, b);
		} else {
			txtc(cr, x + w / 2, y + 128, 20, 1, P.text, _("還沒有掃描過這個網路"));
			para(cr, x + 80, y + 150, w - 160, 13, P.dim, 20, _("按下「開始掃描」，會盤點你目前網段的設備、開放的埠、作業系統與型號，並檢查衝突與安全問題。只做唯讀探測，結果只存在這台電腦。"), 1);
			if (button(cr, x + w / 2 - 70, y + 206, 140, 38, _("開始掃描"), B_PRIMARY)) { tab = T_SCAN; }
		}
		return;
	}
	int lv = status_level();
	unsigned bc = lv == 3 ? P.bad : lv == 2 ? P.warn : P.good;
	box(cr, x, y, w, 80, 14, bc, 1);
	badge(cr, lv == 3 ? TS_BAD : lv == 2 ? TS_WARN : TS_OK, x + 40, y + 40, 18);
	fillc(cr, 0xffffff, 1);
	char t[200], one[300] = "";
	int nprob = SC.ncrit + SC.nhigh;
	if (nprob) snprintf(t, sizeof t, _("有 %d 個問題需要處理"), nprob);
	else if (SC.nmed) snprintf(t, sizeof t, _("有 %d 件需要注意"), SC.nmed);
	else snprintf(t, sizeof t, "%s", _("一切正常"));
	txt(cr, x + 74, y + 28, 22, 1, 0xffffff, t);
	for (int i = 0; i < F.n; i++) if (!F.f[i].ignored && F.f[i].sev >= 2 && F.f[i].kind != FK_HINT) { ns_cpy(one, sizeof one, F.f[i].title); break; }
	if (!one[0]) ns_cpy(one, sizeof one, _("沒有發現衝突、異常設備或需要處理的安全問題。"));
	txte(cr, x + 74, y + 56, w - 74 - 130, 13.5, 0, 0xffffff, one);
	char g[24];
	snprintf(g, sizeof g, "%c", SC.grade);
	box(cr, x + w - 110, y + 12, 96, 56, 12, mix(bc, 0x000000, 0.18), 1);
	txtc(cr, x + w - 80, y + 38, 32, 1, 0xffffff, g);
	char sc[24];
	snprintf(sc, sizeof sc, "%d", SC.overall);
	txtc(cr, x + w - 38, y + 30, 18, 1, 0xffffff, sc);
	txtc(cr, x + w - 38, y + 50, 10, 0, 0xffffff, _("/ 100"));
	if (clk(x, y, w, 80)) tab = T_ASSESS;
	y += 90;
	/* 與上次比較一行 */
	char cmp[200];
	if (PREV && PREV->n) snprintf(cmp, sizeof cmp, _("比上次：多 %d 台、少 %d 台、%d 台換了 IP"), DF.nnew, DF.ngone, DF.nipchg);
	else snprintf(cmp, sizeof cmp, "%s", _("這是第一次掃描：下次掃描會顯示與這次的差異。建立基準可以偵測更多異常。"));
	txt(cr, x + 4, y + 8, 12.5, 0, P.dim, cmp);
	if (!have_pol) txtr(cr, x + w, y + 8, 12, 0, P.dim, _("尚未建立埠政策"));
	y += 26;
	/* 數字卡 */
	static const struct { const char *l; int *v; int kind; int st; } dummy[1] = { { 0, 0, 0, 0 } };
	(void)dummy;
	struct { const char *l; int v; int st; int act; } cs[] = {
		{ N_("設備"), CN.total, TS_OK, 1 }, { N_("新出現"), CN.nnew, TS_NEW, 2 }, { N_("消失"), CN.ngone, TS_GONE, 3 }, { N_("衝突"), CN.nconf, TS_BAD, 4 },
		{ N_("不明設備"), CN.nunknown, TS_UNKNOWN, 5 }, { N_("危險埠"), CN.ndanger, TS_WARN, 6 }, { N_("DHCP 伺服器"), CN.ndhcp, CN.ndhcp > 1 ? TS_BAD : TS_OK, 7 },
		{ N_("埠政策違規"), CN.npol, TS_WARN, 8 }, { N_("封包異常"), CN.npkt, TS_WARN, 9 } };
	int ncs = 9;
	double cw2 = (w - (ncs - 1) * 8) / ncs;
	for (int i = 0; i < ncs; i++) {
		double xx = x + i * (cw2 + 8);
		int hot = cs[i].v > 0 && cs[i].st != TS_OK && cs[i].st != TS_GONE && cs[i].act != 1;
		int hv = hov(xx, y, cw2, 66);
		card(cr, xx, y, cw2, 66);
		if (hv) box(cr, xx, y, cw2, 66, 11.5, P.hover, 1);
		if (hot) { fillc(cr, state_col(cs[i].st), 1); cairo_rectangle(cr, xx + 12, y, cw2 - 24, 3); cairo_fill(cr); }
		char b[16];
		snprintf(b, sizeof b, "%d", cs[i].v);
		txt(cr, xx + 12, y + 28, 24, 1, hot ? state_col(cs[i].st) : P.text, b);
		txte(cr, xx + 12, y + 51, cw2 - 18, 11.5, 0, P.dim, _(cs[i].l));
		if (hot) badge(cr, cs[i].st, xx + cw2 - 16, y + 18, 5);
		if (clk(xx, y, cw2, 66)) {
			switch (cs[i].act) {
			case 1: tab = T_DEV; dev_filter = 0; break; case 2: tab = T_DEV; dev_filter = 1; break; case 3: tab = T_DEV; dev_filter = 2; break;
			case 4: goto_issue(FK_CONFLICT); break; case 5: goto_issue(FK_ANOMALY); break; case 6: goto_issue(FK_POLICY); break; case 7: goto_issue(FK_CONFLICT); break;
			case 8: goto_issue(FK_POLICY); break; case 9: goto_issue(FK_PACKET); break;
			}
			dev_view = 0;
		}
	}
	y += 78;
	/* 中央：拓樸圖（左）＋待處理清單（右） */
	double lw = w * 0.66, rw = w - lw - 14, hh = H_ - y - 22;
	if (hh < 220) hh = 220;
	if (!ov_built) { tg_build_problems(&GO, D, &F); tg_layout(&GO, 0); ov_built = 1; V.focus_dev = -1; }
	card(cr, x, y, lw, hh);
	cairo_save(cr);
	pm_rrect(cr, x, y, lw, hh, 12, 12);
	cairo_clip(cr);
	cairo_translate(cr, x, y);
	V.only_cat = -1; V.show_legend = 0; V.emph = 1; V.zoom = 0; V.pulse = (pulse_phase & 1) ? 1.0 : 0.0;
	V.query[0] = 0; V.only_bad = 0; V.only_new = 0;
	tg_draw(cr, &GO, D, &V, lw, hh, P.dark, pm_family);
	cairo_restore(cr);
	txt(cr, x + 16, y + 18, 12.5, 1, P.dim, _("問題節點與它們的上游（點待處理項目會標出路徑）"));
	if (hov(x, y, lw, hh) && clk(x, y, lw, hh)) {}
	if (button(cr, x + lw - 120, y + 8, 108, 28, _("開啟拓樸圖"), B_GHOST)) tab = T_TOPO;
	/* 待處理清單 */
	double rx = x + lw + 14;
	card(cr, rx, y, rw, hh);
	{ char hb[100]; snprintf(hb, sizeof hb, "%s（%d）", _("待處理清單"), fnd_pending_count(&F)); txt(cr, rx + 16, y + 20, 14, 1, P.text, hb); }
	double yy = y + 40;
	int shown = 0;
	for (int i = 0; i < F.n && yy + 54 < y + hh; i++) {
		NsFinding *f = &F.f[i];
		if (f->ignored || f->sev <= 1 || f->kind == FK_HINT) continue;
		int hv = hov(rx + 6, yy, rw - 12, 50);
		if (hv || sel_find == i) box(cr, rx + 6, yy, rw - 12, 50, 8, P.hover, 1);
		badge(cr, f->sev >= 4 ? TS_BAD : f->sev == 3 ? TS_WARN : f->kind == FK_ANOMALY ? TS_UNKNOWN : TS_WARN, rx + 22, yy + 17, 6);
		txte(cr, rx + 38, yy + 15, rw - 56, 12.5, 1, P.text, f->title);
		char sub[200];
		snprintf(sub, sizeof sub, "%s · %s", kind_name(f->kind), f->how[0] ? f->how : "");
		txte(cr, rx + 38, yy + 35, rw - 56, 11, 0, P.dim, sub);
		if (clk(rx + 6, yy, rw - 12, 50)) {
			sel_find = i;
			int di = f->ndev ? find_dev_index(f->macs[0], f->ips[0]) : -1;
			int nd = di >= 0 ? node_of_dev_in(&GO, di) : -1;
			V.focus_dev = nd;
			if (nd < 0 && f->ndev) { /* 沒有節點：直接到待處理頁 */ }
			pm_ui_redraw(U);
		}
		yy += 54; shown++;
	}
	if (!shown) txt(cr, rx + 16, y + 60, 13, 0, P.dim, _("沒有待處理項目"));
	if (sel_find >= 0 && sel_find < F.n && yy + 20 < y + hh) {
		/* 選到的項目：一句建議 */
	}
	if (shown && button(cr, rx + rw - 132, y + hh - 40, 120, 30, _("查看全部"), B_GHOST)) goto_issue(-1);
}

/* ---------------------------------------------------------------- 設備清單與詳情 */
static int dev_pass(const NsDev *d)
{
	if (dev_filter == 1 && !(d->flags & NS_F_NEW)) return 0;
	if (dev_filter == 2 && !(d->flags & NS_F_GONE)) return 0;
	if (dev_filter == 3 && !d->pol_bad) return 0;
	if (d->flags & NS_F_HIDDEN) return 0;
	if (dev_cat >= 0 && d->cat != dev_cat) return 0;
	if (search[0]) {
		char b[400];
		snprintf(b, sizeof b, "%s %s %s %s %s %s %s", d->name, d->l_name, d->ip, d->mac, d->vendor, d->model, d->os);
		if (!strcasestr(b, search) && !strcasestr(ns_cat_name(d->cat), search) && !strcasestr(d->l_loc, search)) return 0;
	}
	return 1;
}
static void act_label(const Arg *a)
{
	(void)a;
	if (sel_dev < 0 || !D || sel_dev >= D->n) return;
	NsDev *d = D->d[sel_dev];
	if (!d->mac[0]) { toast("%s", _("這台設備沒有 MAC，無法標註")); return; }
	/* 簡化：用 pm_ask 選常見位置；自訂位置請用命令列 --label MAC=位置 或在設定頁輸入框 */
	static const char *const locs[] = { N_("1 樓大廳"), N_("2 樓辦公室"), N_("3 樓機房"), N_("櫃台"), N_("清除標註") };
	const char *b[] = { _("取消"), _(locs[0]), _(locs[1]), _(locs[2]), _(locs[3]), _(locs[4]) };
	int r = pm_ask(_("標註位置"), "pomelo-netscan", NULL, _("這台設備放在哪裡？（標註只存在這台電腦；同一個交換器埠或同一個 AP 下的設備會被推論在附近）"), b, 6, 3, 0);
	if (r <= 0) return;
	NsLabel l;
	memset(&l, 0, sizeof l);
	store_label_get(d->mac, &l);
	store_label_set(d->mac, r == 5 ? "" : locs[r - 1], l.name, l.owner, l.note);
	store_labels_apply(D);
	topo_labels_infer(D);
	reanalyze();
	toast("%s", r == 5 ? _("已清除標註") : _("已標註位置"));
}
static void act_known(const Arg *a) { if (sel_dev >= 0 && D && sel_dev < D->n) { NsDev *d = D->d[sel_dev]; int on = !(d->flags & NS_F_KNOWN); store_known_set(d->mac, on); if (on) d->flags |= NS_F_KNOWN; else d->flags &= ~NS_F_KNOWN; reanalyze(); toast("%s", on ? _("已加入已知設備") : _("已移除已知設備")); } (void)a; }
static void act_hide(const Arg *a) { if (sel_dev >= 0 && D && sel_dev < D->n) { store_hidden_set(D->d[sel_dev]->mac, 1); D->d[sel_dev]->flags |= NS_F_HIDDEN; graphs_dirty(); toast("%s", _("已隱藏（設定頁可顯示隱藏的設備）")); } (void)a; }
static void act_rescan(const Arg *a) { (void)a; if (sel_dev >= 0) scan_start(sel_dev); }
static void act_normal(const Arg *a)
{
	(void)a;
	if (sel_dev < 0 || !D) return;
	char k[100];
	snprintf(k, sizeof k, "anomaly:%s", D->d[sel_dev]->mac[0] ? D->d[sel_dev]->mac : D->d[sel_dev]->ip);
	store_ignore_set(k, 0, "marked normal");
	store_known_set(D->d[sel_dev]->mac, 1);
	D->d[sel_dev]->flags |= NS_F_KNOWN;
	reanalyze();
	toast("%s", _("已標為正常並加入已知設備"));
}
static void act_copy_ip(const Arg *a)
{
	(void)a;
	if (sel_dev < 0 || !D) return;
	int pf[2];
	if (pipe(pf)) return;
	if (fork() == 0) { dup2(pf[0], 0); close(pf[1]); execlp("xclip", "xclip", "-selection", "clipboard", (char *)NULL); _exit(127); }
	close(pf[0]);
	if (write(pf[1], D->d[sel_dev]->ip, strlen(D->d[sel_dev]->ip))) {}
	close(pf[1]);
	toast("%s", _("已複製 IP"));
}
static void act_copy_mac(const Arg *a)
{
	(void)a;
	if (sel_dev < 0 || !D) return;
	int pf[2];
	if (pipe(pf)) return;
	if (fork() == 0) { dup2(pf[0], 0); close(pf[1]); execlp("xclip", "xclip", "-selection", "clipboard", (char *)NULL); _exit(127); }
	close(pf[0]);
	if (write(pf[1], D->d[sel_dev]->mac, strlen(D->d[sel_dev]->mac))) {}
	close(pf[1]);
	toast("%s", _("已複製 MAC"));
}
static void act_web(const Arg *a)
{
	(void)a;
	if (sel_dev < 0 || !D) return;
	NsDev *d = D->d[sel_dev];
	char u[120];
	snprintf(u, sizeof u, "%s://%s/", nd_find_port(d, 443, 0) ? "https" : "http", d->ip);
	pm_open(u);
}
static void act_ping(const Arg *a)
{
	(void)a;
	if (sel_dev < 0 || !D) return;
	char c[200];
	snprintf(c, sizeof c, "pomelo-terminal -e sh -c 'ping -c 4 %s; traceroute -n %s 2>/dev/null; read x'", D->d[sel_dev]->ip, D->d[sel_dev]->ip);
	pm_spawn(c);
}
static void act_export_dev(const Arg *a)
{
	(void)a;
	if (sel_dev < 0 || !D) return;
	char p[700];
	snprintf(p, sizeof p, "%s/device-%s.json", ns_data_dir(), D->d[sel_dev]->ip);
	FILE *f = fopen(p, "w");
	if (f) { export_dev_json(D->d[sel_dev], f, 0); fclose(f); toast(_("已匯出：%s"), p); }
}
static void act_forget(const Arg *a)
{
	(void)a;
	if (sel_dev < 0 || !D) return;
	store_forget(D->d[sel_dev]->mac);
	D->d[sel_dev]->flags |= NS_F_HIDDEN;
	toast("%s", _("已刪除這台的紀錄"));
}
/* ---- 與封包分析器（pomelo-packets）關聯：PATH 有它才顯示入口；只「準備」，擷取要使用者在那個視窗內自己同意後才開始 ---- */
#define PKT_NOTE N_("這會開啟封包分析器，需要你自己確認後才開始擷取")
static void packets_after(int rc, const char *what)
{
	if (rc == 0) toast(_("已開啟封包分析器（%s）：請在該視窗內確認使用須知，才會開始擷取"), what);
	else toast("%s", _("無法開啟封包分析器（找不到對應的網卡或程式）"));
}
static void act_pkt_dev(const Arg *a)
{
	(void)a;
	if (sel_dev < 0 || !D || sel_dev >= D->n) return;
	NsDev *d = D->d[sel_dev];
	char iface[24], cap[96], nm[100], note[200];
	if (!ns_valid_ip(d->ip) || ns_iface_for_ip(D, d->ip, iface, sizeof iface)) { packets_after(-1, ""); return; }
	snprintf(cap, sizeof cap, "host %s", d->ip);
	ns_dev_title(d, nm, sizeof nm);
	snprintf(note, sizeof note, "由網路探索帶入：%s", nm);
	packets_after(ns_packets_prepare(iface, cap, NULL, 0, 0, note), d->ip);
}
static int find_pev_time(const NsFinding *f, time_t *t0)
{
	if (!D) return 0;
	for (int i = 0; i < D->env.npev; i++) if (!strcmp(D->env.pev[i].rule, f->ctype) && strstr(f->title, D->env.pev[i].src)) { *t0 = D->env.pev[i].ts; return 1; }
	return 0;
}
static int finding_pkt_filters(const NsFinding *f, char *cap, size_t cn, char *disp, size_t dn)
{
	cap[0] = disp[0] = 0;
	if (f->kind == FK_PACKET) {
		char src[64] = "", dst[64] = "";
		for (int i = 0; D && i < D->env.npev; i++) if (!strcmp(D->env.pev[i].rule, f->ctype) && strstr(f->title, D->env.pev[i].src)) { ns_cpy(src, sizeof src, D->env.pev[i].src); ns_cpy(dst, sizeof dst, D->env.pev[i].dst); break; }
		return ns_bpf_for_rule(f->ctype, src, dst, cap, cn, disp, dn);
	}
	if (f->kind == FK_CONFLICT && f->ndev && f->ips[0][0] && !strncmp(f->id, "conflict-ip", 11)) return ns_bpf_for_ip_conflict(f->ips[0], cap, cn, disp, dn);
	if (f->kind == FK_CONFLICT && f->ndev && f->ips[0][0]) return ns_bpf_for_ip_conflict(f->ips[0], cap, cn, disp, dn);
	return 0;
}
static void act_pkt_find(const Arg *a)
{
	(void)a;
	if (sel_find < 0 || sel_find >= F.n) return;
	NsFinding *f = &F.f[sel_find];
	char cap[96], disp[96], iface[24], note[200];
	if (!finding_pkt_filters(f, cap, sizeof cap, disp, sizeof disp)) return;
	const char *ip = f->ips[0][0] ? f->ips[0] : (D && D->env.self_ip[0] ? D->env.self_ip : "");
	if (ns_iface_for_ip(D, ip, iface, sizeof iface)) { packets_after(-1, ""); return; }
	time_t t0 = 0;
	int have = find_pev_time(f, &t0);
	if (!have && f->first_seen) { t0 = f->first_seen; have = 1; }
	snprintf(note, sizeof note, "由網路探索帶入：%s", f->title);
	packets_after(ns_packets_prepare(iface, cap, disp, have ? t0 - 30 : 0, have ? t0 + 90 : 0, note), f->ctype[0] ? f->ctype : f->id);
}
static int finding_has_pkt(const NsFinding *f) { char c[96], d[96]; return ns_packets_available() && finding_pkt_filters(f, c, sizeof c, d, sizeof d); }
static void dev_menu(int di)
{
	sel_dev = di;
	NsDev *d = D->d[di];
	static MenuItem m[18];
	int n = 0;
	m[n++] = (MenuItem){ _("複製 IP"), act_copy_ip, { 0 } };
	m[n++] = (MenuItem){ _("複製 MAC"), act_copy_mac, { 0 } };
	m[n++] = (MenuItem){ _("重新掃描這台"), act_rescan, { 0 } };
	m[n++] = (MenuItem){ _("標註位置…"), act_label, { 0 } };
	m[n++] = (MenuItem){ (d->flags & NS_F_KNOWN) ? _("從已知設備移除") : _("加入已知設備"), act_known, { 0 } };
	if (d->anom_score >= 30) m[n++] = (MenuItem){ _("標為正常（學習）"), act_normal, { 0 } };
	if (nd_find_port(d, 80, 0) || nd_find_port(d, 443, 0)) m[n++] = (MenuItem){ _("開啟網頁介面"), act_web, { 0 } };
	m[n++] = (MenuItem){ _("在終端機 ping／traceroute"), act_ping, { 0 } };
	if (ns_packets_available()) m[n++] = (MenuItem){ _("擷取這台的封包…"), act_pkt_dev, { 0 } };
	m[n++] = (MenuItem){ _("匯出這台"), act_export_dev, { 0 } };
	m[n++] = (MenuItem){ _("隱藏"), act_hide, { 0 } };
	m[n++] = (MenuItem){ _("刪除紀錄"), act_forget, { 0 } };
	pm_ui_menu(U, m, n);
}
static void act_rescan_all(const Arg *a) { (void)a; scan_start(-1); }
static void act_export_csv(const Arg *a)
{
	(void)a;
	char p[700];
	snprintf(p, sizeof p, "%s/devices.csv", ns_data_dir());
	FILE *f = fopen(p, "w");
	if (f && D) { export_csv(D, f, 0); fclose(f); toast(_("已匯出：%s"), p); }
}
static void act_export_html(const Arg *a)
{
	(void)a;
	char p[700];
	snprintf(p, sizeof p, "%s/report.html", ns_data_dir());
	FILE *f = fopen(p, "w");
	if (f && D) { report_html(D, &F, &SC, f, a->i, 1); fclose(f); toast(_("已匯出：%s"), p); }
}
static void act_export_pdf(const Arg *a) { char p[700]; snprintf(p, sizeof p, "%s/report.pdf", ns_data_dir()); if (D && !report_pdf(D, &F, &SC, p, a->i)) toast(_("已匯出：%s"), p); }
static void act_show_hidden(const Arg *a)
{
	(void)a;
	if (!D) return;
	for (int i = 0; i < D->n; i++) { if (D->d[i]->flags & NS_F_HIDDEN) { D->d[i]->flags &= ~NS_F_HIDDEN; store_hidden_set(D->d[i]->mac, 0); } }
	graphs_dirty();
}
static void blank_menu(void)
{
	static MenuItem m[8];
	int n = 0;
	m[n++] = (MenuItem){ _("重新掃描全部"), act_rescan_all, { 0 } };
	m[n++] = (MenuItem){ _("匯出設備清單（CSV）"), act_export_csv, { 0 } };
	m[n++] = (MenuItem){ _("匯出報告（HTML）"), act_export_html, { .i = 0 } };
	m[n++] = (MenuItem){ _("匯出報告（HTML，去識別化）"), act_export_html, { .i = 1 } };
	m[n++] = (MenuItem){ _("顯示隱藏的設備"), act_show_hidden, { 0 } };
	pm_ui_menu(U, m, n);
}
static void ports_row_text(const NsDev *d, char *o, size_t n)
{
	size_t k = 0;
	o[0] = 0;
	for (int i = 0; i < d->nport && k + 8 < n; i++) k += (size_t)snprintf(o + k, n - k, "%s%d", k ? "," : "", d->ports[i].port);
}
static void page_devices(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22;
	txt(cr, x, y + 14, 20, 1, P.text, _("設備"));
	if (nf_dev[0]) {                                              /* --show-device 找不到：明說，並提供「現在掃描這台」 */
		int di = D ? find_dev_by(nf_dev) : -1;
		if (di >= 0) { nf_dev[0] = 0; sel_dev = di; dev_view = 1; }
		else {
			card(cr, x, y + 40, w, 150);
			badge(cr, TS_UNKNOWN, x + 34, y + 84, 14);
			txt(cr, x + 64, y + 80, 17, 1, P.text, _("尚未掃描到這台設備"));
			char b[200];
			snprintf(b, sizeof b, _("掃描歷史裡沒有 %s。你可以現在掃描這一台（只對它做唯讀探測），或回到設備清單。"), nf_dev);
			para(cr, x + 64, y + 96, w - 100, 12.5, P.dim, 18, b, 1);
			uint32_t t4;
			if (ns_ip_parse(nf_dev, &t4) == 0 && ns_ip_private(t4) && !scanning) {
				if (button(cr, x + 64, y + 136, 150, 34, _("現在掃描這台"), B_PRIMARY)) { snprintf(opt_range, sizeof opt_range, "%s/32", nf_dev); scan_start(-1); }
			} else txt(cr, x + 64, y + 156, 12, 0, P.dim, _("只能掃描私有網段的 IP；MAC 位址請先掃描整個網段。"));
			if (button(cr, x + 232, y + 136, 120, 34, _("設備清單"), B_NORMAL)) nf_dev[0] = 0;
			return;
		}
	}
	if (!D || !D->n) { txt(cr, x, y + 60, 14, 0, P.dim, _("還沒有資料：到「掃描」頁掃描一次。")); return; }
	/* 篩選列 */
	static const char *const flt[] = { N_("全部"), N_("新出現"), N_("消失"), N_("違規埠") };
	y += 40;
	segment(cr, x, y, 32, flt, 4, &dev_filter);
	double sx = x + 380;
	input(cr, sx, y, 240, 32, search, sizeof search, 11, _("搜尋 IP／名稱／廠商／類別"), 0);
	static const char *const cats[] = { N_("全部類別"), N_("路由器"), N_("交換器"), N_("基地台"), N_("印表機"), N_("攝影機"), N_("NAS"), N_("電腦") };
	int ci = dev_cat < 0 ? 0 : dev_cat <= 6 ? dev_cat : 7;
	int old = ci;
	segment(cr, sx + 252, y, 32, cats, 8 > (int)(w > 1000 ? 8 : 5) ? (w > 1000 ? 8 : 5) : 8, &ci);
	if (ci != old) dev_cat = ci == 0 ? -1 : ci >= 7 ? NS_CAT_PC_WIN : ci;
	y += 46;
	if (dev_view && sel_dev >= 0 && sel_dev < D->n) {
		/* 設備詳情 */
		NsDev *d = D->d[sel_dev];
		if (button(cr, x, y - 6, 80, 28, _("‹ 返回"), B_GHOST)) dev_view = 0;
		char nm[100];
		ns_dev_title(d, nm, sizeof nm);
		double top = y + 28;
		card(cr, x, top, w, 96);
		badge(cr, dev_state_of(d), x + 30, top + 28, 12);
		txt(cr, x + 56, top + 26, 18, 1, P.text, nm);
		char sentence[600];
		dev_sentence(d, sentence, sizeof sentence);
		para(cr, x + 56, top + 40, w - 80, 12.5, P.dim, 18, sentence, 1);
		double by = top + 108;
		double bx = x;
		const struct { const char *l; void (*f)(const Arg *); } bt[] = { { N_("重新掃描這台"), act_rescan }, { N_("標註位置…"), act_label }, { N_("加入已知"), act_known }, { N_("標為正常"), act_normal }, { N_("匯出"), act_export_dev } };
		for (size_t i = 0; i < LEN_(bt); i++) { double bw = btn_w(cr, _(bt[i].l)); if (button(cr, bx, by, bw, 30, _(bt[i].l), B_NORMAL)) bt[i].f(NULL); bx += bw + 8; }
		if (ns_packets_available()) { double bw = btn_w(cr, _("擷取這台的封包…")); if (button(cr, bx, by, bw, 30, _("擷取這台的封包…"), B_NORMAL)) act_pkt_dev(NULL); bx += bw + 8; txt(cr, bx + 4, by + 20, 11, 0, P.dim, _(PKT_NOTE)); }
		by += 44;
		/* 左：資訊（來源）、右：埠表 */
		double lw = w * 0.42, rw = w - lw - 14;
		card(cr, x, by, lw, H_ - by - 20);
		double yy = by + 22;
		txt(cr, x + 16, yy, 13, 1, P.text, _("基本資料與證據來源"));
		yy += 26;
		const struct { const char *k; char v[200]; const char *src; } rows[] = {
			{ N_("IP／MAC"), "", "" }, { N_("廠商"), "", "OUI" }, { N_("型號"), "", "" }, { N_("作業系統"), "", "" }, { N_("類別"), "", "" }, { N_("位置"), "", "" }, { N_("上游"), "", "" } };
		(void)rows;
		char v[200];
		struct { const char *k; const char *src; } kv[] = { { N_("IP／MAC"), "ARP" }, { N_("廠商"), "OUI" }, { N_("型號"), "" }, { N_("作業系統"), "" }, { N_("類別"), "" }, { N_("位置"), "" }, { N_("上游"), "" }, { N_("TTL／跳數"), "ICMP" } };
		for (size_t i = 0; i < LEN_(kv); i++) {
			v[0] = 0;
			const char *src = kv[i].src;
			switch (i) {
			case 0: snprintf(v, sizeof v, "%s　%s", d->ip, d->mac); break;
			case 1: snprintf(v, sizeof v, "%s", d->vendor[0] ? d->vendor : _("未知")); break;
			case 2: snprintf(v, sizeof v, "%s", d->model[0] ? d->model : _("未知")); src = d->model_src; break;
			case 3: snprintf(v, sizeof v, "%s（%d%%）", d->os, d->os_conf); src = _("TTL／埠／banner"); break;
			case 4: snprintf(v, sizeof v, "%s（%d%%）", ns_cat_name(d->cat), d->cat_conf); src = d->cat_why[0] ? d->cat_why : ""; break;
			case 5: ns_dev_where(d, v, sizeof v); break;
			case 6: snprintf(v, sizeof v, "%s", d->uplink[0] ? d->uplink : _("未知")); src = d->uplink[0] ? "SNMP／LLDP" : ""; break;
			case 7: snprintf(v, sizeof v, "%d／%d", d->ttl, d->hops); break;
			}
			txt(cr, x + 16, yy, 12, 0, P.dim, _(kv[i].k));
			txte(cr, x + 96, yy, lw - 112, 12.5, 0, P.text, v);
			if (src && src[0] && *src != ' ') { char sb[100]; snprintf(sb, sizeof sb, "← %s", src); txte(cr, x + 96, yy + 15, lw - 112, 10.5, 0, P.accent, sb); yy += 14; }
			yy += 26;
			if (yy > H_ - 70) break;
		}
		yy += 6;
		txt(cr, x + 16, yy, 13, 1, P.text, _("證據（來源／欄位）"));
		yy += 22;
		for (int i = 0; i < d->nev && yy < H_ - 40; i++) {
			if (!strcmp(d->ev[i].src, "推斷") || !strcmp(d->ev[i].src, "OUI")) continue;
			char b[240];
			snprintf(b, sizeof b, "%s·%s", d->ev[i].src, d->ev[i].key);
			txte(cr, x + 16, yy, 120, 10.5, 1, P.accent, b);
			txte(cr, x + 140, yy, lw - 156, 10.5, 0, P.text, d->ev[i].val);
			yy += 16;
		}
		/* 埠表 */
		double px = x + lw + 14;
		card(cr, px, by, rw, H_ - by - 20);
		txt(cr, px + 16, by + 22, 13, 1, P.text, _("開放的埠與政策判定"));
		static const char *const hd[] = { N_("埠／協定"), N_("服務"), N_("用途"), N_("風險"), N_("政策"), N_("資訊") };
		double colx[6] = { 16, 90, 176, 296, 340, 430 };
		for (int i = 0; i < 6; i++) txt(cr, px + colx[i], by + 48, 11, 1, P.dim, _(hd[i]));
		double ry = by + 62;
		for (int i = 0; i < d->nport && ry + 28 < H_ - 30; i++) {
			NsPort *p = &d->ports[i];
			PolVerdict v2 = have_pol ? policy_eval(&POL, d, p->port, p->udp, now_) : (PolVerdict){ 0 };
			char risk[120];
			int rl = ns_port_risk(p->port, p->udp, risk, sizeof risk);
			if (v2.verdict == PV_DENY) box(cr, px + 6, ry - 3, rw - 12, 28, 6, P.bad, 0.10);
			char b[40];
			snprintf(b, sizeof b, "%d/%s", p->port, p->udp ? "UDP" : "TCP");
			txt(cr, px + colx[0], ry + 10, 12.5, 1, P.text, b);
			txte(cr, px + colx[1], ry + 10, 80, 12, 0, P.text, p->svc);
			txte(cr, px + colx[2], ry + 10, 120, 11.5, 0, P.dim, ns_port_purpose(p->port));
			if (rl >= 2) { badge(cr, TS_BAD, px + colx[3] + 6, ry + 10, 5); txt(cr, px + colx[3] + 16, ry + 10, 11, 0, P.bad, _("高")); }
			else if (rl == 1) { badge(cr, TS_WARN, px + colx[3] + 6, ry + 10, 5); txt(cr, px + colx[3] + 16, ry + 10, 11, 0, P.warn, _("中")); }
			else txt(cr, px + colx[3], ry + 10, 11, 0, P.dim, _("低"));
			if (v2.verdict == PV_DENY) { badge(cr, TS_BAD, px + colx[4] + 6, ry + 10, 6); txt(cr, px + colx[4] + 16, ry + 10, 11, 1, P.bad, _("不允許")); }
			else if (v2.verdict == PV_ALLOW) { badge(cr, TS_OK, px + colx[4] + 6, ry + 10, 6); txt(cr, px + colx[4] + 16, ry + 10, 11, 0, P.good, _("允許")); }
			else txt(cr, px + colx[4], ry + 10, 11, 0, P.dim, _("未規範"));
			txte(cr, px + colx[5], ry + 10, rw - colx[5] - 14, 11, 0, P.dim, p->info);
			if (v2.verdict == PV_DENY && v2.why[0]) { txte(cr, px + colx[0], ry + 23, rw - 40, 10, 0, P.bad, v2.why); ry += 12; }
			ry += 28;
		}
		if (!d->nport) txt(cr, px + 16, by + 80, 12.5, 0, P.dim, _("沒有偵測到開放的 TCP 埠（可能是防火牆擋住，或這台沒有提供服務）"));
		return;
	}
	/* 清單 */
	double hy = y;
	static const char *const hd[] = { N_("名稱"), "IP", "MAC", N_("廠商"), N_("類別／型號"), N_("OS"), N_("開放埠"), N_("位置推斷") };
	double fx[8] = { 0.0, 0.17, 0.27, 0.40, 0.50, 0.68, 0.80, 0.90 };
	card(cr, x, hy, w, H_ - hy - 20);
	for (int i = 0; i < 8; i++) txt(cr, x + 40 + fx[i] * (w - 50), hy + 18, 11, 1, P.dim, _(hd[i]));
	double ry = hy + 36;
	int count = 0, idx_vis[512], nv = 0;
	for (int i = 0; i < D->n && nv < 512; i++) { NsDev *d = D->d[i]; if (dev_pass(d)) idx_vis[nv++] = i; }
	if (getenv("NS_DEBUG")) fprintf(stderr, "devs n=%d nv=%d filter=%d cat=%d search='%s'\n", D->n, nv, dev_filter, dev_cat, search);
	clip_top_ = hy + 30;
	cairo_save(cr);
	cairo_rectangle(cr, x, hy + 30, w, H_ - hy - 50);
	cairo_clip(cr);
	int maxscroll = nv * 40 - (H_ - hy - 70);
	if (maxscroll < 0) maxscroll = 0;
	scroll_[T_DEV] = CLAMP(scroll_[T_DEV] + wheel_ * 40, 0, maxscroll);
	ry -= scroll_[T_DEV];
	for (int k = 0; k < nv; k++, ry += 40) {
		int i = idx_vis[k];
		NsDev *d = D->d[i];
		if (ry + 40 < hy + 30 || ry > H_) continue;
		count++;
		if (getenv("NS_DEBUG")) fprintf(stderr, "row k=%d i=%d ry=%.0f wheel=%d scroll=%d\n", k, i, ry, wheel_, scroll_[T_DEV]);
		int hv = hov(x + 6, ry, w - 12, 38);
		if (hv) box(cr, x + 6, ry, w - 12, 38, 8, P.hover, 1);
		int st = dev_state_of(d);
		badge(cr, st, x + 22, ry + 19, 5.5);
		char nm[100], pt[100], ck[100], os[120], lc[200], tm[160];
		ns_dev_title(d, nm, sizeof nm);
		ports_row_text(d, pt, sizeof pt);
		snprintf(ck, sizeof ck, "%s%s%s", ns_cat_name(d->cat), d->model[0] ? " · " : "", d->model);
		snprintf(os, sizeof os, d->os_conf ? "%s (%d%%)" : "%s", d->os, d->os_conf);
		if (d->l_loc[0]) snprintf(lc, sizeof lc, "%s", d->l_loc);
		else if (d->loc_guess[0]) snprintf(lc, sizeof lc, "~ %s (%d%%)", d->loc_guess, d->loc_conf);
		else if (d->loc_self[0]) snprintf(lc, sizeof lc, "%s", d->loc_self);
		else lc[0] = 0;
		(void)tm;
		double bx = x + 40;
		txte(cr, bx + fx[0] * (w - 50), ry + 19, fx[1] * (w - 50) - 8, 12.5, 1, P.text, nm);
		txte(cr, bx + fx[1] * (w - 50), ry + 19, (fx[2] - fx[1]) * (w - 50) - 6, 12, 0, P.text, d->ip);
		txte(cr, bx + fx[2] * (w - 50), ry + 19, (fx[3] - fx[2]) * (w - 50) - 6, 11, 0, P.dim, d->mac);
		txte(cr, bx + fx[3] * (w - 50), ry + 19, (fx[4] - fx[3]) * (w - 50) - 6, 12, 0, P.text, d->vendor);
		txte(cr, bx + fx[4] * (w - 50), ry + 19, (fx[5] - fx[4]) * (w - 50) - 6, 12, 0, P.text, ck);
		txte(cr, bx + fx[5] * (w - 50), ry + 19, (fx[6] - fx[5]) * (w - 50) - 6, 12, 0, P.dim, os);
		unsigned pc = d->pol_bad ? P.bad : P.dim;
		txte(cr, bx + fx[6] * (w - 50), ry + 19, (fx[7] - fx[6]) * (w - 50) - 6, 12, d->pol_bad != 0, pc, pt);
		txte(cr, bx + fx[7] * (w - 50), ry + 19, (1 - fx[7]) * (w - 50) - 6, 11.5, 0, d->loc_guess[0] && !d->l_loc[0] ? P.accent : P.dim, lc);
		if (clk(x + 6, ry, w - 12, 38)) { sel_dev = i; dev_view = 1; scroll_[T_DEV] = 0; }
		if (rc_flag && rc_x >= x + 6 && rc_x < x + w - 6 && rc_y >= ry && rc_y < ry + 38 && rc_y >= clip_top_) { rc_flag = 0; dev_menu(i); }
	}
	cairo_restore(cr);
	clip_top_ = 0;
	(void)count;
	if (rc_flag && rc_x >= x && rc_x < x + w) { rc_flag = 0; blank_menu(); }
}

/* ---------------------------------------------------------------- 拓樸圖頁 */
static int drag_on, drag_moved;

static double drag_x, drag_y, drag_px, drag_py;
static void tg_to_world(double sx, double sy, double zoom, double px, double py, double *wx, double *wy) { *wx = (sx - px) / zoom; *wy = (sy - py) / zoom; }
static void act_view(const Arg *a) { graph_mode = a->i; rebuild_graph(); }
static void act_fit(const Arg *a) { (void)a; V.zoom = 0; V.panx = V.pany = 0; }
static void act_legend(const Arg *a) { (void)a; V.show_legend = !V.show_legend; }
static void act_expo(const Arg *a)
{
	static const char *const fm[] = { "png", "svg", "pdf", "json" };
	char p[700];
	snprintf(p, sizeof p, "%s/topology.%s", ns_data_dir(), fm[a->i & 3]);
	TView v = V;
	v.anonymize = a->i >= 4;
	v.emph = 1; v.focus_dev = -1; v.zoom = 0;
	if (!tg_export(&G, D, &v, p, fm[a->i & 3], NULL)) toast(_("已匯出：%s"), p);
}
static void act_path(const Arg *a) { (void)a; if (sel_node >= 0) V.focus_dev = sel_node; }
/* ---- 批次動作（對框選的設備） */
static int sel_devs(int *out, int max)
{
	int n = 0;
	for (int i = 0; i < G.nn && selmask && n < max; i++) if (selmask[i] && G.n[i].dev >= 0 && G.n[i].dev < D->n) out[n++] = G.n[i].dev;
	return n;
}
static void batch_label(const char *loc)
{
	int ds[2048], n = sel_devs(ds, 2048), done = 0;
	for (int k = 0; k < n; k++) {
		NsDev *d = D->d[ds[k]];
		if (!d->mac[0]) continue;
		NsLabel l;
		memset(&l, 0, sizeof l);
		store_label_get(d->mac, &l);
		store_label_set(d->mac, loc, l.name, l.owner, l.note);
		done++;
	}
	store_labels_apply(D);
	topo_labels_infer(D);
	reanalyze();
	toast(loc[0] ? _("已為 %d 台標註位置") : _("已清除 %d 台的位置標註"), done);
	U->again = 1;                    /* 圖要重建：同一個畫面再畫一遍（函式庫在 frame 結束時會清掉 need_redraw） */
}
static void batch_known(int on)
{
	int ds[2048], n = sel_devs(ds, 2048);
	for (int k = 0; k < n; k++) { NsDev *d = D->d[ds[k]]; if (!d->mac[0]) continue; store_known_set(d->mac, on); if (on) d->flags |= NS_F_KNOWN; else d->flags &= ~NS_F_KNOWN; }
	reanalyze();
	toast(on ? _("已把 %d 台加入已知設備") : _("已把 %d 台移出已知設備"), n);
	U->again = 1;                    /* 圖要重建：同一個畫面再畫一遍（函式庫在 frame 結束時會清掉 need_redraw） */
}
static void batch_hide(void)
{
	int ds[2048], n = sel_devs(ds, 2048);
	for (int k = 0; k < n; k++) { NsDev *d = D->d[ds[k]]; if (!d->mac[0]) continue; store_hidden_set(d->mac, 1); d->flags |= NS_F_HIDDEN; }
	graphs_dirty();
	toast(_("已隱藏 %d 台（設定頁可顯示隱藏的設備）"), n);
	U->again = 1;                    /* 圖要重建：同一個畫面再畫一遍（函式庫在 frame 結束時會清掉 need_redraw） */
}
static void batch_export(void)
{
	char p[700];
	snprintf(p, sizeof p, "%s/topology-selected.png", ns_data_dir());
	TView v = V;
	v.selmask = selmask; v.sel_only = 1; v.emph = 1; v.focus_dev = -1; v.zoom = 0; v.sel = -1; v.drop1 = 0; v.box_on = 0;
	if (!tg_export(&G, D, &v, p, "png", NULL)) toast(_("已匯出選取的 %d 個節點：%s"), nsel, p);
}
static void act_b_label(const Arg *a) { (void)a; focus_id = 22; }
static void act_b_known(const Arg *a) { batch_known(a->i); }
static void act_b_hide(const Arg *a) { (void)a; batch_hide(); }
static void act_b_export(const Arg *a) { (void)a; batch_export(); }
static void act_b_clear(const Arg *a) { (void)a; sel_clear(); }
static void act_sel_all(const Arg *a) { (void)a; sel_fit(); for (int i = 0; i < G.nn; i++) selmask[i] = G.n[i].dev >= 0 && !G.n[i].hidden; sel_recount(); }
static void act_tool(const Arg *a) { topo_tool = a->i; }
static void act_relayout(const Arg *a)
{
	(void)a;
	tg_pos_clear(graph_mode, NULL);
	rebuild_graph();
	toast("%s", _("已重新排列（自訂位置已清除）"));
}
static void act_unpin(const Arg *a)
{
	(void)a;
	char key[100];
	if (sel_node >= 0 && sel_node < G.nn && tg_node_key(&G, D, sel_node, key, sizeof key)) { tg_pos_clear(graph_mode, key); rebuild_graph(); toast("%s", _("已取消這個節點的自訂位置")); }
}
static void act_msel(const Arg *a) { (void)a; sel_toggle(sel_node); }
static void act_focus_search(const Arg *a) { (void)a; focus_id = 21; }
static void node_menu(int nd)
{
	TNode *n = &G.n[nd];
	static MenuItem m[20];
	int k = 0;
	if (n->dev >= 0) {
		sel_dev = n->dev;
		m[k++] = (MenuItem){ _("複製 IP"), act_copy_ip, { 0 } };
		m[k++] = (MenuItem){ _("複製 MAC"), act_copy_mac, { 0 } };
		m[k++] = (MenuItem){ _("重新掃描這台"), act_rescan, { 0 } };
		m[k++] = (MenuItem){ _("標註位置…"), act_label, { 0 } };
		m[k++] = (MenuItem){ _("聚焦這台的上游路徑"), act_path, { 0 } };
		m[k++] = (MenuItem){ _("標為已知設備（切換）"), act_known, { 0 } };
		m[k++] = (MenuItem){ selmask && nd < selcap && selmask[nd] ? _("從多選移除") : _("加入多選"), act_msel, { 0 } };
		if (ns_packets_available()) m[k++] = (MenuItem){ _("擷取這台的封包…"), act_pkt_dev, { 0 } };
		m[k++] = (MenuItem){ _("隱藏"), act_hide, { 0 } };
	}
	if (n->pinned) m[k++] = (MenuItem){ _("取消自訂位置（回到自動排列）"), act_unpin, { 0 } };
	if (nsel > 0) {
		m[k++] = (MenuItem){ _("批次：標註位置…"), act_b_label, { 0 } };
		m[k++] = (MenuItem){ _("批次：標為已知設備"), act_b_known, { .i = 1 } };
		m[k++] = (MenuItem){ _("批次：隱藏"), act_b_hide, { 0 } };
		m[k++] = (MenuItem){ _("批次：匯出選取的節點"), act_b_export, { 0 } };
	}
	if (k) pm_ui_menu(U, m, k);
}
static void blank_graph_menu(void)
{
	static MenuItem m[20];
	int k = 0;
	m[k++] = (MenuItem){ _("適應視窗"), act_fit, { 0 } };
	m[k++] = (MenuItem){ _("重新排列（清除自訂位置）"), act_relayout, { 0 } };
	m[k++] = (MenuItem){ _("顯示／隱藏圖例"), act_legend, { 0 } };
	m[k++] = (MenuItem){ _("網路階層視圖"), act_view, { .i = 0 } };
	m[k++] = (MenuItem){ _("位置視圖"), act_view, { .i = 1 } };
	m[k++] = (MenuItem){ topo_tool ? _("切換成平移模式") : _("切換成框選模式"), act_tool, { .i = !topo_tool } };
	m[k++] = (MenuItem){ _("全選設備"), act_sel_all, { 0 } };
	if (nsel > 0) {
		m[k++] = (MenuItem){ _("取消選取"), act_b_clear, { 0 } };
		m[k++] = (MenuItem){ _("批次：標註位置…"), act_b_label, { 0 } };
		m[k++] = (MenuItem){ _("批次：匯出選取的節點"), act_b_export, { 0 } };
	}
	m[k++] = (MenuItem){ _("搜尋（/）"), act_focus_search, { 0 } };
	m[k++] = (MenuItem){ _("匯出 PNG"), act_expo, { .i = 0 } };
	m[k++] = (MenuItem){ _("匯出 SVG"), act_expo, { .i = 1 } };
	m[k++] = (MenuItem){ _("匯出 PDF（A3）"), act_expo, { .i = 2 } };
	m[k++] = (MenuItem){ _("匯出 PNG（去識別化）"), act_expo, { .i = 4 } };
	pm_ui_menu(U, m, k);
}
static void page_topo(cairo_t *cr, double cx, double cw)
{
	NsDevs *const Dv = (hist_idx && HD) ? HD : D;
	const int ro = hist_idx != 0;
	double x = cx + 20, w = cw - 40, y = 18;
	txt(cr, x, y + 14, 20, 1, P.text, _("拓樸圖"));
	if (!Dv || !Dv->n) { txt(cr, x, y + 60, 14, 0, P.dim, _("還沒有資料：到「掃描」頁掃描一次。")); return; }
	if (!graph_built) rebuild_graph();
	/* 工具列 */
	double ty = y + 34;
	static const char *const vm[] = { N_("網路階層"), N_("位置") };
	int ov = graph_mode;
	segment(cr, x, ty, 30, vm, 2, &graph_mode);
	if (ov != graph_mode) rebuild_graph();
	static const char *const ft[] = { N_("全部"), N_("有問題"), N_("新設備") };
	int fsel = V.only_bad ? 1 : V.only_new ? 2 : 0, of = fsel;
	segment(cr, x + 170, ty, 30, ft, 3, &fsel);
	if (fsel != of) { V.only_bad = fsel == 1; V.only_new = fsel == 2; }
	input(cr, x + 380, ty, 150, 30, V.query, sizeof V.query, 21, _("搜尋（/）"), 0);
	static const char *const tl[] = { N_("平移"), N_("框選") };
	segment(cr, x + 542, ty, 30, tl, 2, &topo_tool);
	double bx = x + 668;
	const char *bl[] = { N_("適應"), N_("圖例"), N_("重新排列"), N_("匯出 PNG") };
	for (int i = 0; i < 4; i++) { double bw = btn_w(cr, _(bl[i])); if (button(cr, bx, ty, bw, 30, _(bl[i]), B_NORMAL)) { Arg a = { .i = 0 }; if (i == 0) act_fit(&a); else if (i == 1) act_legend(&a); else if (i == 2) act_relayout(&a); else act_expo(&a); } bx += bw + 6; }
	if (hist_n >= 2 && graph_mode == 0) {
		double ry = ty + 38;
		V.compare = cmp_on;
		toggle(cr, x, ry + 2, &cmp_on);
		txt(cr, x + 56, ry + 20, 12.5, 0, P.text, _("與上一份掃描比較"));
		double sx0 = x + 250, sx1 = x + w - 24, ty2 = ry + 16;
		box(cr, sx0, ty2 - 2, sx1 - sx0, 4, 2, P.line, 1);
		int nt = hist_n > 30 ? 30 : hist_n;
		for (int i = 0; i < nt; i++) { double tx = sx0 + (sx1 - sx0) * (nt - 1 - i) / (nt > 1 ? nt - 1 : 1); box(cr, tx - 1.5, ty2 - 6, 3, 12, 1.5, i == hist_idx ? P.accent : P.dim, i == hist_idx ? 1 : 0.55); }
		if (U->clicked && !U->claimed && inside(sx0 - 10, ry, sx1 - sx0 + 20, 34)) { U->claimed = 1; U->active = 9002; }
		if (U->active == 9002 && U->down) {
			int ni = (int)((double)(nt - 1) * (1.0 - (mx_ - sx0) / (sx1 - sx0)) + 0.5);
			ni = ni < 0 ? 0 : ni > nt - 1 ? nt - 1 : ni;
			if (ni != hist_idx) { hist_load(ni); graph_built = 0; V.zoom = 0; U->again = 1; }
		}
		double kx = sx0 + (sx1 - sx0) * (nt - 1 - hist_idx) / (nt > 1 ? nt - 1 : 1);
		box(cr, kx - 8, ty2 - 8, 16, 16, 8, P.accent, 1);
		char tl[160];
		struct tm tmv;
		time_t tsv = hist_ts[hist_idx < hist_n ? hist_idx : 0];
		localtime_r(&tsv, &tmv);
		char tb[40];
		strftime(tb, sizeof tb, "%Y-%m-%d %H:%M", &tmv);
		snprintf(tl, sizeof tl, hist_idx ? _("%s（第 %d 份／共 %d 份，唯讀）") : _("%s（最近一次）"), tb, hist_idx + 1, hist_n);
		txtr(cr, sx1, ry + 38 - 2, 11.5, 0, hist_idx ? P.warn : P.dim, tl);
	}
	double gy = ty + 42 + (hist_n >= 2 && graph_mode == 0 ? 46 : 0), gh = H_ - gy - 16, sidew = sel_node >= 0 ? 300 : 0, gw = w - sidew - (sidew ? 12 : 0);
	card(cr, x, gy, gw, gh);
	double zoom = V.zoom, px = V.panx, py = V.pany;
	if (zoom <= 0) tg_fit(&G, gw, gh - 6, &zoom, &px, &py);
	/* 互動：滾輪縮放（以游標為中心）；拖曳空白處平移（框選模式＝框選）；拖曳節點＝移動並記住位置（選取中的節點一起動）；位置視圖把設備拖到位置方塊上＝標註位置；點選 */
	last_zoom = zoom; last_px = px; last_py = py; last_gw = gw; last_gh = gh;
	sel_fit();
	double pw = 660, ph = 92, pxx = x + (gw - pw) / 2, pyy = gy + gh - ph - 12;
	int in_panel = nsel > 0 && inside(pxx, pyy, pw, ph);
	if (inside(x, gy, gw, gh) && !modal_open && !in_panel) {
		if (wheel_) {
			pm_ui_redraw(U);
			double wx, wy;
			tg_to_world(mx_ - x, my_ - gy, zoom, px, py, &wx, &wy);
			double nz = CLAMP(zoom * (wheel_ < 0 ? 1.15 : 1 / 1.15), 0.12, 3.0);
			if (wheel_ > 1 || wheel_ < -1) nz = CLAMP(zoom * pow(wheel_ < 0 ? 1.15 : 1 / 1.15, abs(wheel_)), 0.12, 3.0);
			px = (mx_ - x) - wx * nz; py = (my_ - gy) - wy * nz; zoom = nz;
			V.zoom = zoom; V.panx = px; V.pany = py;
		}
		if (U->clicked && !U->claimed) {
			drag_on = 1; drag_moved = 0; drag_x = mx_; drag_y = my_; drag_px = px; drag_py = py;
			U->active = 9001;                  /* 按住期間讓 libpomelo 在滑鼠移動時重畫（不然拖曳看不到過程）；放開後由函式庫清掉 */
			double wx, wy;
			tg_to_world(mx_ - x, my_ - gy, zoom, px, py, &wx, &wy);
			press_h = tg_hit(&G, wx, wy);
			drag_kind = 0;
			if (!ro && press_h >= 0 && (G.n[press_h].dev >= 0 || G.n[press_h].kind == TK_GROUP)) {
				drag_kind = 1;
				free(drag_orig);
				drag_orig = malloc((size_t)(G.nn + 1) * 2 * sizeof *drag_orig);
				drag_orig_n = G.nn;
				for (int i = 0; i < G.nn && drag_orig; i++) { drag_orig[2 * i] = G.n[i].x; drag_orig[2 * i + 1] = G.n[i].y; }
			} else if (!ro && press_h < 0 && topo_tool == 1) { drag_kind = 2; V.box[0] = V.box[2] = wx; V.box[1] = V.box[3] = wy; }
		}
	}
	if (getenv("NS_DEBUG") && (drag_on || U->clicked)) fprintf(stderr, "drag on=%d down=%d clicked=%d claimed=%d kind=%d moved=%d mx=%d my=%d ph=%d\n", drag_on, U->down, U->clicked, U->claimed, drag_kind, drag_moved, mx_, my_, press_h);
	if (drag_on && U->down) {
		pm_ui_redraw(U);
		if (fabs(mx_ - drag_x) + fabs(my_ - drag_y) > 4) drag_moved = 1;
		if (drag_moved && drag_kind == 0) { V.zoom = zoom; V.panx = drag_px + (mx_ - drag_x); V.pany = drag_py + (my_ - drag_y); px = V.panx; py = V.pany; }
		if (drag_moved && drag_kind == 1 && drag_orig && drag_orig_n == G.nn) {
			double dx = (mx_ - drag_x) / zoom, dy = (my_ - drag_y) / zoom;
			int group_move = nsel > 0 && selmask[press_h];
			for (int i = 0; i < G.nn; i++) if (i == press_h || (group_move && selmask[i] && G.n[i].dev >= 0)) { G.n[i].x = drag_orig[2 * i] + dx; G.n[i].y = drag_orig[2 * i + 1] + dy; G.n[i].pinned = 1; }
			V.zoom = zoom; V.panx = px; V.pany = py;                 /* 拖節點時不要讓「適應」重新計算縮放 */
			V.drop1 = 0;
			if (graph_mode == 1 && G.n[press_h].dev >= 0) {
				double wx, wy;
				tg_to_world(mx_ - x, my_ - gy, zoom, px, py, &wx, &wy);
				for (int i = 0; i < G.nn; i++) if (G.n[i].kind == TK_GROUP && strcmp(G.n[i].label, _("未知位置")) && wx >= G.n[i].x && wx <= G.n[i].x + G.n[i].w && wy >= G.n[i].y && wy <= G.n[i].y + G.n[i].h) V.drop1 = i + 1;
			}
		}
		if (drag_moved && drag_kind == 2) { double wx, wy; tg_to_world(mx_ - x, my_ - gy, zoom, px, py, &wx, &wy); V.box[2] = wx; V.box[3] = wy; V.box_on = 1; }
	}
	if (drag_on && !U->down) {
		if (drag_moved && drag_kind == 1 && drag_orig && drag_orig_n == G.nn) {
			int moved[2048], nm = 0;
			int group_move = nsel > 0 && selmask[press_h];
			for (int i = 0; i < G.nn && nm < 2048; i++) if (i == press_h || (group_move && selmask[i] && G.n[i].dev >= 0)) moved[nm++] = i;
			if (V.drop1 > 0 && G.n[press_h].dev >= 0) {
				/* 放到位置方塊上：標註位置（拖的是選取的設備就整批） */
				char loc[96];
				ns_cpy(loc, sizeof loc, G.n[V.drop1 - 1].label);
				if (!group_move) { sel_clear(); selmask[press_h] = 1; sel_recount(); }
				for (int i = 0; i < nm; i++) { char k[100]; if (tg_node_key(&G, Dv, moved[i], k, sizeof k)) tg_pos_clear(graph_mode, k); }
				V.drop1 = 0;
				batch_label(loc);
			} else {
				tg_pos_set(&G, Dv, moved, nm);
				tg_bounds(&G);
				toast(nm > 1 ? _("已記住 %d 個節點的位置（右鍵「重新排列」可還原）") : _("已記住位置（右鍵「重新排列」可還原）"), nm);
			}
		} else if (drag_moved && drag_kind == 2) {
			double bx0 = fmin(V.box[0], V.box[2]), bx1 = fmax(V.box[0], V.box[2]), by0 = fmin(V.box[1], V.box[3]), by1 = fmax(V.box[1], V.box[3]);
			sel_clear();
			for (int i = 0; i < G.nn; i++) { const TNode *nd = &G.n[i]; double cxx = nd->x + nd->w / 2, cyy = nd->y + nd->h / 2; if (nd->dev >= 0 && !nd->hidden && cxx >= bx0 && cxx <= bx1 && cyy >= by0 && cyy <= by1) selmask[i] = 1; }
			sel_recount();
			V.box_on = 0;
			pm_ui_redraw(U);
		} else if (!drag_moved && inside(x, gy, gw, gh)) {
			int h = press_h;
			sel_node = h;
			V.sel = h;
			if (h >= 0 && topo_tool == 1 && G.n[h].dev >= 0) sel_toggle(h);
			else if (h < 0) sel_clear();
			if (U->dbl && h >= 0) V.focus_dev = h;
			else if (h < 0) V.focus_dev = -1;
			pm_ui_redraw(U);
		}
		V.box_on = 0; V.drop1 = 0;
		drag_on = 0; drag_kind = 0;
	}
	if (rc_flag && rc_x >= x && rc_x < x + gw && rc_y >= gy && rc_y < gy + gh) {
		double wx, wy;
		tg_to_world(rc_x - x, rc_y - gy, zoom, px, py, &wx, &wy);
		int h = tg_hit(&G, wx, wy);
		rc_flag = 0;
		if (ro) {} else if (h >= 0) { sel_node = h; V.sel = h; node_menu(h); } else blank_graph_menu();
	}
	cairo_save(cr);
	pm_rrect(cr, x, gy, gw, gh, 12, 12);
	cairo_clip(cr);
	cairo_translate(cr, x, gy);
	TView v = V;
	v.zoom = zoom; v.panx = px; v.pany = py; v.emph = 0;
	v.selmask = nsel > 0 ? selmask : NULL;
	if (G.nn) tg_draw(cr, &G, Dv, &v, gw, gh, P.dark, pm_family);
	cairo_restore(cr);
	if (!drag_moved && inside(x, gy, gw, gh) && !modal_open) {      /* 提示：完整名稱與重點（節點上的名稱在密集時會縮短） */
		double wx, wy;
		tg_to_world(mx_ - x, my_ - gy, zoom, px, py, &wx, &wy);
		int h = tg_hit(&G, wx, wy);
		if (h >= 0) {
			TNode *n = &G.n[h];
			char l1[200], l2[300], l3[300];
			snprintf(l1, sizeof l1, "%s", n->label);
			l2[0] = l3[0] = 0;
			if (n->dev >= 0) {
				NsDev *d = Dv->d[n->dev];
				snprintf(l1, sizeof l1, "%s", d->l_name[0] ? d->l_name : d->name[0] ? d->name : n->label);
				snprintf(l2, sizeof l2, "%s  %s", d->ip, d->mac);
				snprintf(l3, sizeof l3, "%s · %s · %s", ns_cat_name(d->cat), d->model[0] ? d->model : d->vendor, d->os);
			} else snprintf(l2, sizeof l2, "%s", n->sub);
			pm_font(cr, 12.5, 1);
			double tw = MAX(pm_textw(cr, l1), MAX(pm_textw(cr, l2), pm_textw(cr, l3))) + 28;
			if (tw > 480) tw = 480;
			double tx = MIN(mx_ - x + 14, gw - tw - 6), ty = MIN(my_ - gy + 16, gh - 82);
			cairo_save(cr);
			cairo_translate(cr, x, gy);
			box(cr, tx, ty, tw, 70, 9, P.dark ? 0x3a3f49 : 0x2b2f38, 0.96);
			txte(cr, tx + 14, ty + 18, tw - 24, 12.5, 1, 0xffffff, l1);
			txte(cr, tx + 14, ty + 38, tw - 24, 11.5, 0, 0xd8dbe2, l2);
			txte(cr, tx + 14, ty + 56, tw - 24, 11.5, 0, 0xd8dbe2, l3);
			cairo_restore(cr);
		}
	}
	if (nsel > 0 && !ro) {                                         /* 批次動作面板（框選後） */
		box(cr, pxx - 1, pyy - 1, pw + 2, ph + 2, 13, P.line, 1);
		box(cr, pxx, pyy, pw, ph, 12, P.card, 0.98);
		char bt[120];
		snprintf(bt, sizeof bt, _("已選取 %d 個設備"), nsel);
		txt(cr, pxx + 18, pyy + 26, 13.5, 1, P.text, bt);
		txt(cr, pxx + 18 + pm_textw(cr, bt) + 14, pyy + 26, 11.5, 0, P.dim, _("（拖曳其中一個可整批移動）"));
		if (button(cr, pxx + pw - 108, pyy + 8, 92, 28, _("清除選取"), B_GHOST)) sel_clear();
		input(cr, pxx + 18, pyy + 46, 200, 32, batch_loc, sizeof batch_loc, 22, _("位置，例如 3 樓機房"), 0);
		double bx2 = pxx + 228;
		if (button(cr, bx2, pyy + 46, 92, 32, _("套用位置"), B_PRIMARY) && batch_loc[0]) batch_label(batch_loc);
		bx2 += 100;
		if (button(cr, bx2, pyy + 46, 100, 32, _("標為已知"), B_NORMAL)) batch_known(1);
		bx2 += 108;
		if (button(cr, bx2, pyy + 46, 64, 32, _("隱藏"), B_NORMAL)) batch_hide();
		bx2 += 72;
		if (button(cr, bx2, pyy + 46, 112, 32, _("匯出選取"), B_NORMAL)) batch_export();
	}
	char zs[40];
	snprintf(zs, sizeof zs, "%d%%", (int)(zoom * 100));
	txtr(cr, x + gw - 14, gy + gh - 12, 11, 0, P.dim, zs);
	/* 側欄：點節點看詳情 */
	if (sel_node >= 0 && sel_node < G.nn) {
		TNode *n = &G.n[sel_node];
		double sx = x + gw + 12;
		card(cr, sx, gy, sidew, gh);
		badge(cr, n->state, sx + 26, gy + 28, 9);
		txte(cr, sx + 44, gy + 26, sidew - 56, 15, 1, P.text, n->label);
		txt(cr, sx + 44, gy + 44, 11.5, 0, state_col(n->state), tg_state_name(n->state));
		if (n->dev >= 0) {
			NsDev *d = Dv->d[n->dev];
			char s[500];
			dev_sentence(d, s, sizeof s);
			double h2 = para(cr, sx + 16, gy + 62, sidew - 32, 12, P.text, 17, s, 1);
			double yy = gy + 74 + h2;
			char b[200];
			snprintf(b, sizeof b, "%s  %s", d->ip, d->mac);
			txte(cr, sx + 16, yy, sidew - 32, 11.5, 0, P.dim, b); yy += 18;
			if (d->anom_why[0][0]) { txt(cr, sx + 16, yy, 12, 1, P.purple, _("可疑原因")); yy += 18; for (int k = 0; k < 3 && d->anom_why[k][0]; k++) yy += para(cr, sx + 16, yy - 6, sidew - 32, 11.5, P.dim, 16, d->anom_why[k], 1); }
			if (!ro && button(cr, sx + 16, gy + gh - 46, sidew - 32, 32, _("開啟設備詳情"), B_PRIMARY)) { sel_dev = n->dev; dev_view = 1; tab = T_DEV; }
		} else {
			txte(cr, sx + 16, gy + 70, sidew - 32, 12, 0, P.dim, n->sub);
			para(cr, sx + 16, gy + 90, sidew - 32, 12, P.dim, 17, n->kind == TK_HUB ? _("這是推論出來的節點：交換器的這個埠下學到多個 MAC，表示後面接了集線器或無線基地台。純集線器沒有 MAC 與 IP，無法直接掃描。") : n->kind == TK_UNKNOWN_UP ? _("沒有 SNMP／LLDP 資訊，不知道這些設備接在哪個交換器。") : "", 1);
		}
	}
}

/* ---------------------------------------------------------------- 待處理頁 */
static void act_ignore(const Arg *a)
{
	(void)a;
	if (sel_find < 0 || sel_find >= F.n) return;
	char k[100];
	snprintf(k, sizeof k, "finding:%s", F.f[sel_find].id);
	store_ignore_set(k, time(NULL) + 30 * 86400, _("使用者忽略 30 天"));
	reanalyze();
	sel_find = -1;
	toast("%s", _("已忽略 30 天（不計分，報告仍會列出）"));
}
static void act_ignore_forever(const Arg *a)
{
	(void)a;
	if (sel_find < 0 || sel_find >= F.n) return;
	char k[100];
	snprintf(k, sizeof k, "finding:%s", F.f[sel_find].id);
	store_ignore_set(k, 0, _("使用者選擇不再提示"));
	reanalyze();
	sel_find = -1;
	toast("%s", _("已設為不再提示（不計分，報告仍會列出）"));
}
static void page_issues(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22;
	txt(cr, x, y + 14, 20, 1, P.text, _("待處理"));
	if (!D || !D->n) { txt(cr, x, y + 60, 14, 0, P.dim, _("還沒有資料。")); return; }
	y += 40;
	static const char *const tabs[] = { N_("全部"), N_("衝突"), N_("異常設備"), N_("埠政策"), N_("封包異常"), N_("安全評估") };
	int sel = issue_kind < 0 ? 0 : issue_kind + 1, os = sel;
	segment(cr, x, y, 32, tabs, 6, &sel);
	if (sel != os) { issue_kind = sel == 0 ? -1 : sel - 1; sel_find = -1; }
	{
		int nign = 0;
		for (int i = 0; i < F.n; i++) if (F.f[i].ignored == 1) nign++;
		char hb[200];
		snprintf(hb, sizeof hb, _("共 %d 項待處理（紅 %d、橘 %d）；已忽略 %d 項，報告仍會列出"), fnd_pending_count(&F), SC.ncrit + SC.nhigh, SC.nmed, nign);
		txtr(cr, x + w, y - 4, 12, 0, P.dim, hb);        /* 放在標題列右側：翻譯後頁籤很長時不會互相蓋住 */
	}
	y += 46;
	double lw = w * 0.45, ly = y;
	card(cr, x, ly, lw, H_ - ly - 20);
	int total_vis = 0;
	for (int i = 0; i < F.n; i++) { NsFinding *f = &F.f[i]; if (f->ignored) continue; if (issue_kind >= 0 && f->kind != issue_kind && !(issue_kind == FK_SECURITY && f->kind == FK_HINT)) continue; if ((f->sev <= 1 || f->kind == FK_HINT) && issue_kind < 0) continue; total_vis++; }
	int viewh = (int)(H_ - ly - 40), maxs = total_vis * 52 + 16 - viewh;
	scroll_[T_ISSUE] = CLAMP(scroll_[T_ISSUE] + (inside(x, ly, lw, H_ - ly) ? wheel_ * 52 : 0), 0, maxs > 0 ? maxs : 0);
	cairo_save(cr);
	cairo_rectangle(cr, x, ly + 2, lw, H_ - ly - 24);
	cairo_clip(cr);
	double yy = ly + 8 - scroll_[T_ISSUE];
	int shown = 0;
	for (int i = 0; i < F.n; i++) {
		NsFinding *f = &F.f[i];
		if (f->ignored) continue;
		if (issue_kind >= 0 && f->kind != issue_kind && !(issue_kind == FK_SECURITY && f->kind == FK_HINT)) continue;
		if ((f->sev <= 1 || f->kind == FK_HINT) && issue_kind < 0) continue;
		int hv = hov(x + 6, yy, lw - 12, 50);
		if (hv || sel_find == i) box(cr, x + 6, yy, lw - 12, 50, 8, P.hover, 1);
		badge(cr, f->ignored ? TS_GONE : f->sev >= 4 ? TS_BAD : f->sev == 3 ? TS_WARN : f->kind == FK_ANOMALY ? TS_UNKNOWN : TS_WARN, x + 24, yy + 18, 6.5);
		txte(cr, x + 42, yy + 16, lw - 62, 12.5, 1, f->ignored ? P.dim : P.text, f->title);
		char sub[160];
		snprintf(sub, sizeof sub, "%s · %s · %d%%%s", sev_name(f->sev), kind_name(f->kind), f->conf, f->ignored ? _(" · 已忽略") : "");
		txt(cr, x + 42, yy + 36, 11, 0, P.dim, sub);
		if (clk(x + 6, yy, lw - 12, 50) && yy + 50 > ly) sel_find = i;
		yy += 52; shown++;
	}
	cairo_restore(cr);
	if (!shown) txt(cr, x + 18, ly + 40, 13, 0, P.dim, _("這一類沒有項目。"));
	double dx = x + lw + 14, dw = w - lw - 14;
	card(cr, dx, ly, dw, H_ - ly - 20);
	if (sel_find >= 0 && sel_find < F.n) {
		NsFinding *f = &F.f[sel_find];
		badge(cr, f->sev >= 4 ? TS_BAD : f->sev == 3 ? TS_WARN : TS_UNKNOWN, dx + 26, ly + 28, 9);
		double hh = para(cr, dx + 46, ly + 14, dw - 62, 15, P.text, 21, f->title, 0);
		pm_font(cr, 15, 1);
		para(cr, dx + 46, ly + 14, dw - 62, 15, P.text, 21, f->title, 1);
		double yy2 = ly + 20 + hh + 8;
		char hd[200];
		snprintf(hd, sizeof hd, "%s · %s · %s %d%%", sev_name(f->sev), kind_name(f->kind), _("可信度"), f->conf);
		txt(cr, dx + 46, yy2, 11.5, 0, sev_col(f->sev), hd);
		yy2 += 22;
		struct { const char *k; const char *v; } secs[] = { { N_("為什麼會這樣"), f->why }, { N_("怎麼找到它"), f->where }, { N_("建議的處理步驟"), f->how }, { N_("證據"), f->evidence } };
		for (int i = 0; i < 4; i++) {
			if (!secs[i].v[0]) continue;
			txt(cr, dx + 20, yy2 + 4, 12.5, 1, P.accent, _(secs[i].k));
			yy2 += 18;
			yy2 += para(cr, dx + 20, yy2, dw - 40, 12.5, P.text, 18, secs[i].v, 1) + 10;
			if (yy2 > H_ - 90) break;
		}
		double by = H_ - 62;
		double bx = dx + 20;
		if (f->adv) { box(cr, bx, by - 30, 150, 20, 6, P.warn, 0.18); txt(cr, bx + 8, by - 20, 11, 0, P.warn, _("進階探測的結果")); }
		if (button(cr, bx, by, 120, 32, _("忽略 30 天"), B_NORMAL)) act_ignore(NULL);
		bx += 128;
		if (!strcmp(f->ctype, "cve-banner")) { if (button(cr, bx, by, 100, 32, _("不再提示"), B_NORMAL)) act_ignore_forever(NULL); bx += 108; }
		if (f->kind == FK_ANOMALY && f->ndev) {
			if (button(cr, bx, by, 100, 32, _("標為正常"), B_NORMAL)) { sel_dev = find_dev_index(f->macs[0], f->ips[0]); act_normal(NULL); }
			bx += 108;
		}
		if (f->ndev && button(cr, bx, by, 120, 32, _("看設備"), B_NORMAL)) { int di = find_dev_index(f->macs[0], f->ips[0]); if (di >= 0) { sel_dev = di; dev_view = 1; tab = T_DEV; } }
		bx += 128;
		if (finding_has_pkt(f)) {
			double bw = btn_w(cr, _("在封包分析器中查看"));
			if (button(cr, bx, by, bw, 32, _("在封包分析器中查看"), B_NORMAL)) act_pkt_find(NULL);
			txt(cr, dx + 20, by - 40 + (f->adv ? 0 : 0), 11, 0, P.dim, _(PKT_NOTE));
			bx += bw + 8;
		}
		if (f->kind == FK_CONFLICT && f->ndev) {
			/* 本機側修復：預設只顯示建議；POMELO_NETSCAN_FIX_WRITE=1 才有套用按鈕 */
			if (button(cr, bx, by, 150, 32, _("本機：重新取得 IP"), B_NORMAL)) { local_fix_plan("renew", fix_text, sizeof fix_text); modal_open = 1; }
		}
	} else txt(cr, dx + 24, ly + 40, 13, 0, P.dim, _("點左邊的項目，看原因、怎麼找到它與建議步驟。"));
}

/* ---------------------------------------------------------------- 安全評估頁 */
static void page_assess(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22;
	txt(cr, x, y + 14, 20, 1, P.text, _("安全評估"));
	txtr(cr, x + w, y + 14, 12, 0, P.dim, _("整個網路的安全狀態（本機的主機安全請看主機醫生）"));
	if (!D || !D->n) { txt(cr, x, y + 60, 14, 0, P.dim, _("還沒有資料。")); return; }
	y += 40;
	int lv = status_level();
	unsigned bc = lv == 3 ? P.bad : lv == 2 ? P.warn : P.good;
	card(cr, x, y, w, 130);
	box(cr, x + 16, y + 16, 98, 98, 16, bc, 1);
	char g[8];
	snprintf(g, sizeof g, "%c", SC.grade);
	txtc(cr, x + 65, y + 56, 54, 1, 0xffffff, g);
	char sc[24];
	snprintf(sc, sizeof sc, _("%d 分"), SC.overall);
	txtc(cr, x + 65, y + 98, 13, 1, 0xffffff, sc);
	txt(cr, x + 134, y + 36, 18, 1, P.text, SC.headline);
	char b[300];
	snprintf(b, sizeof b, _("嚴重 %d · 問題 %d · 警告 %d · 注意 %d　（分數公式在下方，每項扣分都看得到）"), SC.ncrit, SC.nhigh, SC.nmed, SC.nlow);
	txt(cr, x + 134, y + 62, 12.5, 0, P.dim, b);
	/* 分數趨勢（來自 score-history） */
	char hp[700];
	snprintf(hp, sizeof hp, "%s/score-history.tsv", ns_data_dir());
	char *ht = ns_read_file(hp, NULL);
	double pts[60];
	int np = 0;
	if (ht) { for (char *l = strtok(ht, "\n"); l && np < 60; l = strtok(NULL, "\n")) { char *t = strchr(l, '\t'); if (t) pts[np++] = atof(t + 1); } free(ht); }
	if (np >= 2) {
		double gx = x + 134, gy = y + 80, gw2 = w - 160, gh2 = 36;
		fillc(cr, P.line, 1); cairo_rectangle(cr, gx, gy + gh2, gw2, 1); cairo_fill(cr);
		fillc(cr, P.accent, 1); cairo_set_line_width(cr, 2);
		for (int i = 0; i < np; i++) { double px = gx + gw2 * i / (np - 1), py = gy + gh2 - gh2 * pts[i] / 100; if (!i) cairo_move_to(cr, px, py); else cairo_line_to(cr, px, py); }
		cairo_stroke(cr);
		txt(cr, gx, gy - 2, 10.5, 0, P.dim, _("分數走勢"));
	}
	y += 144;
	/* 分類 */
	card(cr, x, y, w * 0.56, H_ - y - 20);
	txt(cr, x + 18, y + 22, 14, 1, P.text, _("分類分數與最重要的一件事"));
	double yy = y + 46;
	for (int a = 0; a < AC_N && yy + 44 < H_ - 30; a++) {
		txte(cr, x + 18, yy + 8, 140, 12.5, 1, P.text, ns_cat_assess_name(a));
		double bw = w * 0.56 - 200;
		box(cr, x + 160, yy, bw, 10, 5, P.dark ? 0x353941 : 0xe2e6ec, 1);
		if (SC.has[a]) { unsigned c = SC.cat[a] >= 85 ? P.good : SC.cat[a] >= 65 ? P.warn : P.bad; box(cr, x + 160, yy, bw * SC.cat[a] / 100.0, 10, 5, c, 1); char s2[16]; snprintf(s2, sizeof s2, "%d", SC.cat[a]); txtr(cr, x + w * 0.56 - 16, yy + 6, 12.5, 1, c, s2); }
		else txtr(cr, x + w * 0.56 - 16, yy + 6, 11.5, 0, P.dim, _("無資料"));
		if (SC.top[a][0]) txte(cr, x + 18, yy + 28, w * 0.56 - 36, 11.5, 0, P.dim, SC.top[a]);
		else txt(cr, x + 18, yy + 28, 11.5, 0, P.dim, SC.has[a] ? _("沒有發現問題") : _("沒有資料（例如沒有無線網卡、沒有監聽封包）"));
		yy += 56;
	}
	double rx = x + w * 0.56 + 14, rw = w - w * 0.56 - 14;
	card(cr, rx, y, rw, H_ - y - 20);
	txt(cr, rx + 18, y + 22, 14, 1, P.text, _("前五大風險"));
	yy = y + 44;
	int sh = 0;
	for (int i = 0; i < F.n && sh < 5; i++) {
		NsFinding *f = &F.f[i];
		if (f->ignored || f->sev < 2 || f->kind == FK_HINT) continue;
		badge(cr, f->sev >= 4 ? TS_BAD : TS_WARN, rx + 24, yy + 9, 5.5);
		double h2 = para(cr, rx + 40, yy - 2, rw - 56, 12.5, P.text, 17, f->title, 1);
		yy += h2 + 4;
		yy += para(cr, rx + 40, yy - 2, rw - 56, 11.5, P.dim, 16, f->how, 1) + 10;
		sh++;
		if (yy > H_ - 140) break;
	}
	if (!sh) txt(cr, rx + 18, y + 60, 13, 0, P.dim, _("沒有待處理的風險。"));
	double by = H_ - 56;
	if (button(cr, rx + 18, by, 110, 32, _("匯出 HTML"), B_NORMAL)) { Arg a = { .i = 0 }; act_export_html(&a); }
	if (button(cr, rx + 136, by, 110, 32, _("匯出 PDF"), B_NORMAL)) { Arg a = { .i = 0 }; act_export_pdf(&a); }
	if (button(cr, rx + 254, by, 130, 32, _("去識別化 PDF"), B_NORMAL)) { Arg a = { .i = 1 }; act_export_pdf(&a); }
}

/* ---------------------------------------------------------------- 埠政策頁 */
static void tpl_apply(int i)
{
	const char *t;
	const char *id = policy_template_name(i, &t);
	Policy p;
	if (id && !policy_template(id, &p)) { policy_save(&p, id); have_pol = 1; POL = p; reanalyze(); toast(_("已套用範本：%s"), t); }
}
static int pol_view;
static void page_policy(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22;
	txt(cr, x, y + 14, 20, 1, P.text, _("埠政策"));
	y += 38;
	para(cr, x, y, w, 12.5, P.dim, 18, _("定義哪些埠「允許」、哪些「不允許」。範本只是建議，不是預設強制；沒有政策時只提示常見高風險埠。評估規則：範圍越具體越優先（設備 > 標籤 > 類別 > 網段 > 全部），同層「禁止」贏過「允許」；較具體範圍的允許清單可蓋掉較不具體範圍的禁止。"), 1);
	y += 62;
	txt(cr, x, y + 10, 13, 1, P.text, _("建議範本"));
	double bx = x + 90;
	for (int i = 0; i < 5; i++) {
		const char *t;
		policy_template_name(i, &t);
		double bw = btn_w(cr, t);
		if (button(cr, bx, y - 4, bw, 30, t, B_NORMAL)) tpl_apply(i);
		bx += bw + 8;
	}
	if (button(cr, bx + 8, y - 4, 120, 30, _("編輯政策檔"), B_GHOST)) { char p[700]; snprintf(p, sizeof p, "%s/policy.txt", ns_data_dir()); pm_open(p); }
	y += 40;
	static const char *const pv[] = { N_("依規則"), N_("依埠看違規"), N_("依設備看違規") };
	segment(cr, x, y, 32, pv, 3, &pol_view);
	y += 44;
	card(cr, x, y, w, H_ - y - 20);
	double yy = y + 26;
	if (pol_view == 0) {
		if (!have_pol) { txt(cr, x + 20, yy, 13, 0, P.dim, _("目前沒有政策。套用上面的範本開始，或用命令列 --policy-import。")); return; }
		char hd[120];
		snprintf(hd, sizeof hd, _("政策：%s（%d 條規則）"), POL.name, POL.n);
		txt(cr, x + 20, yy, 13.5, 1, P.text, hd);
		yy += 26;
		static const char *const sk[] = { "all", "cidr", "cat", "mac", "label" };
		for (int i = 0; i < POL.n && yy + 40 < H_ - 30; i++) {
			PolRule *r = &POL.r[i];
			char b[300];
			snprintf(b, sizeof b, "%d. [%s%s%s] %s %s", i + 1, sk[r->scope_kind], r->scope_arg[0] ? ":" : "", r->scope_arg, r->allow_only ? _("只允許") : _("禁止"), r->ports);
			txte(cr, x + 20, yy, w - 160, 12.5, 1, P.text, b);
			badge(cr, r->sev >= 3 ? TS_BAD : r->sev == 2 ? TS_WARN : TS_NEW, x + w - 40, yy - 3, 5);
			txte(cr, x + 34, yy + 17, w - 60, 11.5, 0, P.dim, r->note);
			yy += 42;
		}
	} else if (pol_view == 1) {
		/* 依埠：每個違規埠有幾台設備開放 */
		int ports[64], cnt[64], np = 0;
		for (int i = 0; D && i < D->n; i++) {
			NsDev *d = D->d[i];
			for (int k = 0; k < d->nport; k++) {
				PolVerdict v = have_pol ? policy_eval(&POL, d, d->ports[k].port, d->ports[k].udp, now_) : (PolVerdict){ 0 };
				if (v.verdict != PV_DENY) continue;
				int f = -1;
				for (int q = 0; q < np; q++) if (ports[q] == d->ports[k].port) f = q;
				if (f < 0 && np < 64) { f = np++; ports[f] = d->ports[k].port; cnt[f] = 0; }
				if (f >= 0) cnt[f]++;
			}
		}
		if (!np) txt(cr, x + 20, yy, 13, 0, P.dim, have_pol ? _("沒有設備違反政策。") : _("還沒有政策。"));
		for (int q = 0; q < np && yy + 52 < H_ - 30; q++) {
			char b[200];
			snprintf(b, sizeof b, _("%d 埠（%s）：%d 台設備開放"), ports[q], ns_port_name(ports[q], 0), cnt[q]);
			txt(cr, x + 20, yy, 13, 1, P.bad, b);
			char who[300] = "";
			for (int i = 0; D && i < D->n; i++) if (nd_find_port(D->d[i], ports[q], 0)) { PolVerdict v = policy_eval(&POL, D->d[i], ports[q], 0, now_); if (v.verdict == PV_DENY) { size_t l = strlen(who); char nm[100]; snprintf(who + l, sizeof who - l, "%s%s", l ? "、" : "", ns_dev_title(D->d[i], nm, sizeof nm)); } }
			txte(cr, x + 34, yy + 19, w - 60, 11.5, 0, P.dim, who);
			yy += 50;
		}
	} else {
		int any = 0;
		for (int i = 0; D && i < D->n && yy + 40 < H_ - 30; i++) {
			NsDev *d = D->d[i];
			if (!d->pol_bad) continue;
			any = 1;
			char nm[100], b[200];
			ns_dev_title(d, nm, sizeof nm);
			snprintf(b, sizeof b, _("%s（%s）：%d 個不允許的埠%s"), nm, d->ip, d->pol_bad, d->pol_new ? _("，其中有新增違規") : "");
			badge(cr, TS_BAD, x + 28, yy - 3, 6);
			txt(cr, x + 44, yy, 13, 1, P.text, b);
			char w2[200];
			ns_dev_where(d, w2, sizeof w2);
			txte(cr, x + 44, yy + 19, w - 70, 11.5, 0, P.dim, w2);
			if (clk(x + 10, yy - 14, w - 20, 40)) { sel_dev = i; dev_view = 1; tab = T_DEV; }
			yy += 48;
		}
		if (!any) txt(cr, x + 20, yy, 13, 0, P.dim, have_pol ? _("沒有設備違反政策。") : _("還沒有政策。"));
	}
}


/* ---------------------------------------------------------------- 網路工具頁：找空 IP、IP 規劃表、為什麼連不上、衝突歷史 */
static void *job_main(void *a)
{
	(void)a;
	if (job_kind == 0) {
		NsCidr c;
		job_nfree = ns_range_parse(opt_range, &c) ? 0 : free_ip_find(D, &c, 3, job_free, 0, NULL);
	} else job_nwhy = why_unreachable(job_ip, D, job_why, 12);
	__atomic_store_n(&job_done_flag, 1, __ATOMIC_RELEASE);
	return NULL;
}
static void job_start(int kind)
{
	if (job_busy || scanning || !D) return;
	if (!notice_ok_) { toast("%s", _("請先到「設定」同意使用須知")); return; }
	job_kind = kind; job_asked |= 1 << kind; job_done_flag = 0;
	job_busy = 1;
	if (pthread_create(&job_th, NULL, job_main, NULL)) { job_busy = 0; toast("%s", _("無法開始")); }
}
static void page_tools(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22;
	txt(cr, x, y + 14, 20, 1, P.text, _("網路工具"));
	txtr(cr, x + w, y + 14, 12, 0, P.dim, _("都是唯讀：不會改動任何設備"));
	if (!D || !D->n) { txt(cr, x, y + 60, 14, 0, P.dim, _("還沒有資料：先到「掃描」頁掃描一次。")); return; }
	y += 40;
	double cw2 = (w - 14) / 2, ch = (H_ - y - 20 - 14) / 2;
	/* 找空 IP */
	card(cr, x, y, cw2, ch);
	txt(cr, x + 18, y + 24, 14, 1, P.text, _("找一個沒人用的 IP"));
	para(cr, x + 18, y + 36, cw2 - 36, 11.5, P.dim, 16, _("避開已知設備與 DHCP 範圍（設定 netscan.dhcp_range），再用 ping、TCP 與 ARP 確認沒人回應。"), 1);
	if (button(cr, x + 18, y + 80, 130, 32, job_busy && job_kind == 0 ? _("找找看…") : _("找 3 個"), B_PRIMARY)) job_start(0);
	double yy = y + 130;
	if (!job_busy && (job_asked & 1)) {
		if (!job_nfree) txt(cr, x + 18, yy, 12.5, 0, P.dim, _("找不到（這個範圍已經很滿，或探測被擋）"));
		for (int i = 0; i < job_nfree; i++) {
			txt(cr, x + 18, yy + 4, 14, 1, P.text, job_free[i].ip);
			txt(cr, x + 150, yy + 4, 11.5, 0, P.good, job_free[i].how ? _("已確認沒人使用") : _("未確認"));
			if (button(cr, x + cw2 - 98, yy - 12, 80, 28, _("複製"), B_GHOST)) { copy_text(job_free[i].ip); toast("%s", _("已複製")); }
			yy += 34;
		}
	}
	/* IP 規劃表 */
	double x2 = x + cw2 + 14;
	card(cr, x2, y, cw2, ch);
	txt(cr, x2 + 18, y + 24, 14, 1, P.text, _("IP 規劃表"));
	if (!plan_ok) { ip_plan_text(D, plan_buf, sizeof plan_buf, 0); plan_ok = 1; }
	para(cr, x2 + 18, y + 36, cw2 - 36, 11.5, P.text, 16, plan_buf, 1);
	if (button(cr, x2 + cw2 - 130, y + 10, 112, 28, _("匯出 CSV"), B_GHOST)) {
		char *b = malloc(60000), p[700];
		ip_plan_text(D, b, 60000, 1);
		snprintf(p, sizeof p, "%s/ip-plan.csv", ns_data_dir());
		if (!ns_atomic_write(p, b, strlen(b))) toast(_("已匯出：%s"), p);
		free(b);
	}
	/* 為什麼連不上 */
	double y2 = y + ch + 14;
	card(cr, x, y2, cw2, ch);
	txt(cr, x + 18, y2 + 24, 14, 1, P.text, _("為什麼連不上這台？"));
	input(cr, x + 18, y2 + 40, 180, 30, job_ip, sizeof job_ip, 41, "192.168.1.20", 0);
	if (button(cr, x + 208, y2 + 40, 100, 30, job_busy && job_kind == 1 ? _("檢查中…") : _("檢查"), B_PRIMARY)) job_start(1);
	yy = y2 + 90;
	if (!job_busy && (job_asked & 2))
		for (int i = 0; i < job_nwhy && yy + 30 < y2 + ch; i++) {
			badge(cr, job_why[i].ok ? TS_OK : TS_BAD, x + 28, yy + 4, 6);
			txt(cr, x + 44, yy + 4, 12.5, 1, P.text, job_why[i].step);
			double hh = para(cr, x + 44, yy + 12, cw2 - 66, 11, P.dim, 15, job_why[i].detail, 1);
			yy += 20 + hh;
		}
	/* 衝突歷史 */
	card(cr, x2, y2, cw2, ch);
	txt(cr, x2 + 18, y2 + 24, 14, 1, P.text, _("衝突歷史"));
	if (!hist_ok) { conflict_hist_list(hist_buf, sizeof hist_buf); hist_ok = 1; }
	para(cr, x2 + 18, y2 + 36, cw2 - 36, 11.5, P.text, 17, hist_buf, 1);
}

/* ---------------------------------------------------------------- 掃描頁 */
static void page_scan(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22;
	txt(cr, x, y + 14, 20, 1, P.text, _("掃描"));
	y += 40;
	/* 權限橫幅（降級說明） */
	NsHelperInfo hi;
	static int hchk;
	static NsHelperInfo hic;
	if (!hchk) { helper_available(&hic); hchk = 1; }
	hi = hic;
	if (!hi.ok) {
		box(cr, x, y, w, 66, 12, P.warn, 0.16);
		badge(cr, TS_WARN, x + 26, y + 22, 9);
		txt(cr, x + 48, y + 20, 13, 1, P.warn, _("沒有進階權限：以降級模式掃描"));
		para(cr, x + 48, y + 30, w - 200, 11.5, P.text, 16, _("受限：沒有精確的 ARP 探測（看不到 IP 衝突的兩個 MAC）、沒有 LLDP／CDP 聆聽、沒有 DHCP 伺服器探測與封包監聽。提升：勾選下方「使用 pkexec 取得權限」，或請管理員 setcap cap_net_raw+ep。"), 1);
		y += 78;
	}
	int v3rows = opt_snmp && opt_snmpv == 1, v3h = v3rows ? 46 + (opt_v3auth ? 46 : 0) : 0;
	card(cr, x, y, w, 330 + v3h);
	double yy = y + 24;
	txt(cr, x + 20, yy, 13, 1, P.text, _("範圍"));
	input(cr, x + 130, yy - 14, 260, 30, opt_range, sizeof opt_range, 31, "192.168.1.0/24", 0);
	txt(cr, x + 410, yy, 11.5, 0, P.dim, _("只掃描私有網段；最大 /22，超過 /24 會要你確認"));
	yy += 46;
	txt(cr, x + 20, yy, 13, 1, P.text, _("速度"));
	static const char *const sp[] = { N_("溫和"), N_("標準"), N_("快速") };
	segment(cr, x + 130, yy - 14, 30, sp, 3, &opt_speed);
	txt(cr, x + 410, yy, 11.5, 0, P.dim, opt_speed == 0 ? _("每秒最多 40 個探測，同時 2 條連線／台") : opt_speed == 1 ? _("每秒最多 150 個探測") : _("每秒最多 400 個探測（仍有上限，不是洪水）"));
	yy += 46;
	txt(cr, x + 20, yy, 13, 1, P.text, _("埠清單"));
	input(cr, x + 130, yy - 14, 260, 30, opt_ports, sizeof opt_ports, 32, "common", 0);
	txt(cr, x + 410, yy, 11.5, 0, P.dim, _("common（約 100 個）、top1000，或 1-1024,8080；政策提到的埠會一併探測"));
	yy += 46;
	txt(cr, x + 20, yy, 13, 1, P.text, _("SNMP"));
	toggle(cr, x + 130, yy - 14, &opt_snmp);
	static const char *const vsel[] = { "v2c", "v3" };
	if (opt_snmp) segment(cr, x + 190, yy - 14, 30, vsel, 2, &opt_snmpv);
	if (opt_snmp && opt_snmpv == 1) {
		input(cr, x + 290, yy - 14, 190, 30, opt_v3user, sizeof opt_v3user, 34, _("使用者名稱"), 0);
		txt(cr, x + 500, yy, 11.5, 0, P.dim, _("唯讀帳號；不會猜帳密"));
		yy += 46;
		static const char *const asel[] = { N_("無"), "SHA-256", "SHA-384", "SHA-512", "SHA-1", N_("MD5（不安全）") };
		txt(cr, x + 20, yy, 13, 1, P.text, _("驗證"));
		segment(cr, x + 130, yy - 14, 30, asel, 6, &opt_v3auth);
		if (opt_v3auth) input(cr, x + 640, yy - 14, 250, 30, opt_v3ap, sizeof opt_v3ap, 35, _("驗證密碼（至少 8 字元）"), 1);
		else opt_v3priv = 0;
		yy += 46;
		if (opt_v3auth) {
			static const char *const psel[] = { N_("不加密"), "AES-128", "AES-192", "AES-256" };
			txt(cr, x + 20, yy, 13, 1, P.text, _("加密"));
			segment(cr, x + 130, yy - 14, 30, psel, 4, &opt_v3priv);
			if (opt_v3priv) input(cr, x + 440, yy - 14, 250, 30, opt_v3pp, sizeof opt_v3pp, 36, _("加密密碼（至少 8 字元）"), 1);
			if (v3auth_map[opt_v3auth] == 1) txt(cr, x + 700, yy, 11.5, 0, P.warn, _("MD5 已不安全，只為相容舊設備"));
			yy += 46;
		}
		yy -= 46;
	} else {
		input(cr, x + 190 + (opt_snmp ? 110 : 0), yy - 14, opt_snmp ? 200 : 200, 30, opt_comm, sizeof opt_comm, 33, _("你的團體字串（v2c）"), 1);
		txt(cr, x + 410 + (opt_snmp ? 110 : 0), yy, 11.5, 0, P.dim, _("只在你輸入時才送；不會嘗試預設字串"));
	}
	yy += 46;
	txt(cr, x + 20, yy, 13, 1, P.text, _("進階"));
	toggle(cr, x + 130, yy - 14, &opt_pkexec);
	txt(cr, x + 180, yy, 12.5, 0, P.text, _("使用 pkexec 取得進階權限"));
	toggle(cr, x + 420, yy - 14, &opt_deep);
	txt(cr, x + 470, yy, 12.5, 0, P.text, _("測試 TLS 1.0／1.1（進階探測，會多送握手）"));
	yy += 50;
	if (!scanning) {
		if (button(cr, x + 20, yy - 16, 140, 38, _("開始掃描"), B_PRIMARY)) scan_start(-1);
		char pe[200];
		uint16_t extra[256];
		int ne = have_pol ? policy_ports(&POL, extra, 256) : 0;
		if (ne) { snprintf(pe, sizeof pe, _("因為埠政策，這次會額外探測 %d 個埠"), ne); txt(cr, x + 180, yy + 3, 11.5, 0, P.dim, pe); }
	} else {
		if (button(cr, x + 20, yy - 16, 140, 38, _("停止"), B_DANGER)) PG.stop = 1;
	}
	/* 進度 */
	y += 342 + v3h;
	card(cr, x, y, w, 96);
	if (scanning) {
		char b[300];
		snprintf(b, sizeof b, "%s　%s", PG.phase_name, PG.msg);
		txt(cr, x + 20, y + 26, 13.5, 1, P.text, b);
		double frac = PG.total > 0 ? (double)PG.done / PG.total : 0;
		if (frac > 1) frac = 1;
		box(cr, x + 20, y + 44, w - 40, 10, 5, P.dark ? 0x353941 : 0xe2e6ec, 1);
		box(cr, x + 20, y + 44, (w - 40) * frac, 10, 5, P.accent, 1);
		long el = (ns_ms() - PG.t_start) / 1000;
		long eta = frac > 0.05 ? (long)(el / frac - el) : -1;
		snprintf(b, sizeof b, _("已發現 %d 台，已掃 %d／%d，經過 %ld 秒%s"), D && 0 ? 0 : NEWD ? NEWD->n : 0, PG.done, PG.total, el, eta >= 0 ? "" : "");
		txt(cr, x + 20, y + 72, 12, 0, P.dim, b);
		if (eta >= 0) { snprintf(b, sizeof b, _("預估剩餘約 %ld 秒"), eta); txtr(cr, x + w - 20, y + 72, 12, 0, P.dim, b); }
	} else if (D && D->env.scan_time) {
		char b[300];
		snprintf(b, sizeof b, _("上次掃描：%s，%d 台設備；%s"), D->env.range, CN.total, D->env.raw_ok ? _("使用了進階權限（ARP 探測、LLDP）") : _("降級模式"));
		txt(cr, x + 20, y + 30, 13, 0, P.text, b);
		para(cr, x + 20, y + 44, w - 40, 11.5, P.dim, 16, _("探測方法：ARP 探測／鄰居表、ICMP、TCP 連線、mDNS、SSDP、NetBIOS、IPP、SNMP（你提供團體字串時）、被動 LLDP／CDP。UDP 只對少數知名服務做，沒有回應不代表關閉。"), 1);
	} else txt(cr, x + 20, y + 30, 13, 0, P.dim, _("還沒有掃描過。"));
	/* 附近的無線基地台（本機無線網卡被動看到的；距離只是依訊號強度的「粗估」，只估本機到基地台，不定位別人） */
	if (D && D->env.nwifi > 0) {
		y += 108;
		double hh = 44 + MIN(D->env.nwifi, 5) * 26;
		if (y + hh < H_ - 10) {
			card(cr, x, y, w, hh);
			txt(cr, x + 20, y + 24, 13, 1, P.text, _("附近的無線基地台（本機無線網卡）"));
			txtr(cr, x + w - 20, y + 24, 11, 0, P.dim, _("距離是依訊號強度的粗估（牆壁、天線都會影響），只估本機到基地台"));
			for (int i = 0; i < D->env.nwifi && i < 5; i++) {
				NsWifiApX *a = &D->env.wifi[i];
				double d = wifi_est_distance(a->signal, a->freq);
				char b[200];
				txte(cr, x + 20, y + 52 + i * 26, 220, 12.5, a->active, a->active ? P.accent : P.text, a->ssid[0] ? a->ssid : _("（隱藏）"));
				txte(cr, x + 250, y + 52 + i * 26, 150, 11.5, 0, P.dim, a->bssid);
				snprintf(b, sizeof b, "%d%%　%s", a->signal, a->sec[0] && strcmp(a->sec, "--") ? a->sec : _("沒有加密"));
				txte(cr, x + 420, y + 52 + i * 26, 200, 11.5, 0, (!a->sec[0] || !strcmp(a->sec, "--")) ? P.bad : P.dim, b);
				snprintf(b, sizeof b, d > 0 ? _("約 %.0f 公尺（粗估）") : "", d);
				txtr(cr, x + w - 20, y + 52 + i * 26, 11.5, 0, P.dim, b);
			}
		}
	}
}

/* ---------------------------------------------------------------- 設定頁 */
static void page_settings(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22;
	txt(cr, x, y + 14, 20, 1, P.text, _("設定與使用須知"));
	y += 40;
	card(cr, x, y, w, 250);
	double yy = y + 28;
	txt(cr, x + 20, yy, 13, 1, P.text, _("使用須知"));
	para(cr, x + 20, yy + 8, w - 40, 12, P.dim, 17, ns_notice_text(), 1);
	yy += 148;
	txt(cr, x + 20, yy, 13, 0, P.text, notice_ok_ ? _("你已同意使用須知") : _("同意使用須知，才能掃描"));
	if (toggle(cr, x + w - 62, yy - 14, &notice_ok_)) ns_conf_set("netscan.notice_ok", notice_ok_ ? "1" : "0");
	y += 262;
	card(cr, x, y, w, 400);
	yy = y + 28;
	struct { const char *k; int *v; const char *ck; } opts[] = {
		{ N_("掃描完成後自動顯示總覽（拓樸圖）"), &opt_auto_topo, "netscan.auto_topo" },
		{ N_("新的問題用通知提醒（節流：同一件事 24 小時一次）"), &opt_notify, "netscan.notify" } };
	for (size_t i = 0; i < LEN_(opts); i++) {
		txt(cr, x + 20, yy, 13, 0, P.text, _(opts[i].k));
		if (toggle(cr, x + w - 62, yy - 14, opts[i].v)) ns_conf_set(opts[i].ck, *opts[i].v ? "1" : "0");
		yy += 42;
	}
	{
		static int wk = -1;
		if (wk < 0) { char *o = pm_run("systemctl --user is-enabled pomelo-netscan-assess.timer 2>/dev/null"); wk = o && !strncmp(o, "enabled", 7); free(o); }
		int old = wk;
		txt(cr, x + 20, yy, 13, 0, P.text, _("每週自動做一次低速的安全評估（預設關閉）"));
		toggle(cr, x + w - 62, yy - 14, &wk);
		if (wk != old) { pm_run(wk ? "systemctl --user enable --now pomelo-netscan-assess.timer 2>&1" : "systemctl --user disable --now pomelo-netscan-assess.timer 2>&1"); toast("%s", wk ? _("已開啟每週評估") : _("已關閉每週評估")); }
		para(cr, x + 20, yy + 10, w - 120, 11, P.dim, 15, _("開啟後每週一次、溫和速度，對你目前的網段做 ARP（需要輔助程式權限，沒有就略過）、ping、約 100 個常見埠的 TCP 連線、mDNS 與 SSDP 詢問，不使用 SNMP、不做進階探測；有 C 以下的結果會發通知。只有你同意使用須知才會執行。"), 1);
		yy += 72;
	}
	char src[300];
	ns_oui_source(src, sizeof src);
	ns_oui_release();
	txt(cr, x + 20, yy, 13, 1, P.text, _("廠商資料（OUI）"));
	para(cr, x + 20, yy + 6, w - 40, 12, P.dim, 17, src, 1);
	yy += 54;
	txt(cr, x + 20, yy, 13, 1, P.text, _("封包監聽的觀察範圍"));
	para(cr, x + 20, yy + 6, w - 40, 12, P.dim, 17, _("在交換式網路上，預設只看得到進出本機的流量與廣播／多播；要看整個網段需要鏡像埠（SPAN）或混雜模式搭配。只分析標頭與統計，不儲存封包內容；命令列 pomelo-netscan --watch 啟動，需要輔助程式權限。"), 1);
	yy += 76;
	txt(cr, x + 20, yy, 13, 1, P.text, _("資料位置"));
	txte(cr, x + 20, yy + 20, w - 40, 12, 0, P.dim, ns_data_dir());
	txt(cr, x + 20, yy + 44, 12, 0, P.dim, _("所有結果只存在本機；沒有任何上傳。"));
}

/* ---------------------------------------------------------------- 主畫面 */
#include "ext_gui.inc"
static void notice_modal(cairo_t *cr)
{
	if (notice_ok_ || first_run_checked == 2) return;
	modal_open = 1;
	box(cr, 0, 0, W_, H_, 0, 0x000000, 0.45);
	double w = 560, h = 330, x = (W_ - w) / 2, y = (H_ - h) / 2;
	card(cr, x, y, w, h);
	txt(cr, x + 26, y + 36, 18, 1, P.text, _("使用須知"));
	para(cr, x + 26, y + 52, w - 52, 13, P.text, 20, ns_notice_text(), 1);
	modal_open = 0;
	if (button(cr, x + w - 26 - 150, y + h - 56, 150, 36, _("同意並繼續"), B_PRIMARY)) { notice_ok_ = 1; ns_conf_set("netscan.notice_ok", "1"); }
	if (button(cr, x + w - 26 - 150 - 100, y + h - 56, 90, 36, _("先看看"), B_NORMAL)) first_run_checked = 2;
	modal_open = 1;
}
static void fix_modal(cairo_t *cr)
{
	if (!fix_text[0] || !modal_open) return;
	box(cr, 0, 0, W_, H_, 0, 0x000000, 0.45);
	double w = 560, h = 260, x = (W_ - w) / 2, y = (H_ - h) / 2;
	card(cr, x, y, w, h);
	txt(cr, x + 24, y + 34, 16, 1, P.text, _("本機側處理：確認"));
	para(cr, x + 24, y + 48, w - 48, 12.5, P.text, 19, fix_text, 1);
	int wr = getenv("POMELO_NETSCAN_FIX_WRITE") && !strcmp(getenv("POMELO_NETSCAN_FIX_WRITE"), "1");
	modal_open = 0;
	if (!wr) txt(cr, x + 24, y + h - 70, 11.5, 0, P.warn, _("修改本機網路的功能預設關閉（POMELO_NETSCAN_FIX_WRITE=1 才會啟用），目前只顯示建議。"));
	if (button(cr, x + w - 24 - 100, y + h - 52, 100, 34, _("取消"), B_NORMAL)) { fix_text[0] = 0; }
	else if (wr && button(cr, x + w - 24 - 100 - 120, y + h - 52, 110, 34, _("確認套用"), B_DANGER)) { char o[400]; local_fix_apply("renew", o, sizeof o); toast("%s", o); fix_text[0] = 0; }
	modal_open = fix_text[0] != 0;
}

static void build(PmUI *u)
{
	struct timespec ft0;
	clock_gettime(CLOCK_MONOTONIC, &ft0);
	U = u;
	pal_set(pm_dark);
	cairo_t *cr = u->cr;
	W_ = u->w; H_ = u->h; mx_ = u->mx; my_ = u->my;
	if (getenv("NS_TEST_HOVER") && tab == T_TOPO) sscanf(getenv("NS_TEST_HOVER"), "%d,%d", &mx_, &my_);      /* 測試用：Xvfb 的 xdotool 不會送出沒按鍵的滑鼠移動事件 */
	now_ = time(NULL);
	wheel_ = pm_ui_wheel_steps;
	pm_ui_wheel_steps = 0;
	pm_font(cr, 13, 0);
	fillc(cr, P.bg, 1);
	cairo_paint(cr);
	if (frames == 1) load_cached();
	frames++;
	rc_flag = pm_ui_rclick_at(u, &rc_x, &rc_y);
	if (!V.only_cat && 0) {}
	if (V.only_cat == 0 && !V.focus_dev && !V.zoom && !graph_built) { V.only_cat = -1; V.focus_dev = -1; }
	draw_side(cr);
	double cx = SIDE_W, cw = W_ - SIDE_W;
	cairo_save(cr);
	cairo_rectangle(cr, cx, 0, cw, H_);
	cairo_clip(cr);
	if (!loaded && frames <= 1) txt(cr, cx + 32, 48, 14, 0, P.dim, _("載入中…"));
	else {
		modal_open = (!notice_ok_ && first_run_checked != 2) || fix_text[0];
		if (D && !show_applied) {
			show_applied = 1;
			if (ns_show_device[0]) {
				int di = find_dev_by(ns_show_device);
				tab = T_DEV;
				if (di >= 0) { sel_dev = di; dev_view = 1; } else ns_cpy(nf_dev, sizeof nf_dev, ns_show_device);
			}
			if (ns_show_findings[0]) {
				static const struct { const char *n; int k; } mp[] = { { "conflicts", FK_CONFLICT }, { "anomalies", FK_ANOMALY }, { "packets", FK_PACKET }, { "policy", FK_POLICY }, { "assess", FK_SECURITY } };
				for (size_t i = 0; i < LEN_(mp); i++) if (!strcmp(ns_show_findings, mp[i].n)) { tab = T_ISSUE; issue_kind = mp[i].k; sel_find = -1; }
			}
		}
		switch (tab) {
		case T_OVER: page_overview(cr, cx, cw); break;
		case T_DEV: page_devices(cr, cx, cw); break;
		case T_TOPO: page_topo(cr, cx, cw); break;
		case T_ISSUE: page_issues(cr, cx, cw); break;
		case T_ASSESS: page_assess(cr, cx, cw); break;
		case T_POLICY: page_policy(cr, cx, cw); break;
		case T_TOOLS: page_tools(cr, cx, cw); break;
		case T_SCAN: page_scan(cr, cx, cw); break;
		case T_EXT: page_ext(cr, cx, cw); break;
		case T_SET: page_settings(cr, cx, cw); break;
		}
	}
	cairo_restore(cr);
	if (status[0] && now_ < status_until) {
		pm_font(cr, 13, 0);
		double tw = pm_textw(cr, status) + 32, tx = cx + (cw - tw) / 2, ty = H_ - 54;
		box(cr, tx, ty, tw, 36, 18, P.dark ? 0x4a4e57 : 0x2b2f38, 0.96);
		txt(cr, tx + 16, ty + 18, 13, 0, 0xffffff, status);
	}
	if (!loaded && frames == 1) { loaded = 1; pm_ui_redraw(u); }
	if (frames == 3 && getenv("NS_DEBUG")) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); fprintf(stderr, "first-frame-ms=%ld (自 main 起，含載入快取與分析)\n", ts.tv_sec * 1000L + ts.tv_nsec / 1000000L - ns_t_start_ms); }
	if (frames == 1 && getenv("NS_DEBUG")) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); fprintf(stderr, "first-build-done-ms=%ld\n", ts.tv_sec * 1000L + ts.tv_nsec / 1000000L - ns_t_start_ms); }
	if (tab == T_EXT && !fix_text[0] && notice_ok_) x_modal_confirm(cr);
	modal_open = (!notice_ok_ && first_run_checked != 2) || fix_text[0] || (tab == T_EXT && x_confirm);
	if (fix_text[0]) fix_modal(cr);
	else if (!notice_ok_ && first_run_checked != 2 && frames > 2) notice_modal(cr);
	if (U->key == XK_Escape) { fix_text[0] = 0; sel_find = -1; V.focus_dev = -1; sel_node = -1; if (tab == T_TOPO) { sel_clear(); V.query[0] = 0; V.only_bad = V.only_new = 0; focus_id = 0; } U->again = 1; }
	if (getenv("NS_FRAMETIME")) { struct timespec ft1; clock_gettime(CLOCK_MONOTONIC, &ft1); fprintf(stderr, "frame tab=%d ms=%.1f nodes=%d\n", tab, (ft1.tv_sec - ft0.tv_sec) * 1000.0 + (ft1.tv_nsec - ft0.tv_nsec) / 1e6, G.nn); }
	if (!scanning && !fix_text[0] && tab == T_TOPO && focus_id == 0 && (U->key || U->keylen)) {
		/* 鍵盤：方向鍵平移、＋／－縮放、0 適應、F 聚焦上游路徑、/ 搜尋、Esc 清除、Ctrl+A 全選、B 切換框選 */
		if (V.zoom <= 0) { V.zoom = last_zoom; V.panx = last_px; V.pany = last_py; }
		int used = 1;
		KeySym k = U->key;
		int ctrl = (U->keystate & ControlMask) != 0;
		if (k == XK_Left) V.panx += 80;
		else if (k == XK_Right) V.panx -= 80;
		else if (k == XK_Up) V.pany += 80;
		else if (k == XK_Down) V.pany -= 80;
		else if (ctrl && (k == XK_a || k == XK_A)) { Arg a0 = { 0 }; act_sel_all(&a0); }
		else if (U->keylen == 1 && (U->keybuf[0] == '+' || U->keybuf[0] == '=')) { double nz = CLAMP(V.zoom * 1.2, 0.12, 3.0), r = nz / V.zoom; V.panx = last_gw / 2 - (last_gw / 2 - V.panx) * r; V.pany = last_gh / 2 - (last_gh / 2 - V.pany) * r; V.zoom = nz; }
		else if (U->keylen == 1 && (U->keybuf[0] == '-' || U->keybuf[0] == '_')) { double nz = CLAMP(V.zoom / 1.2, 0.12, 3.0), r = nz / V.zoom; V.panx = last_gw / 2 - (last_gw / 2 - V.panx) * r; V.pany = last_gh / 2 - (last_gh / 2 - V.pany) * r; V.zoom = nz; }
		else if (U->keylen == 1 && U->keybuf[0] == '0') { V.zoom = 0; V.panx = V.pany = 0; }
		else if (U->keylen == 1 && (U->keybuf[0] == 'f' || U->keybuf[0] == 'F') && sel_node >= 0) V.focus_dev = sel_node;
		else if (U->keylen == 1 && U->keybuf[0] == '/') { focus_id = 21; U->key = 0; U->keylen = 0; }
		else if (U->keylen == 1 && (U->keybuf[0] == 'b' || U->keybuf[0] == 'B')) topo_tool = !topo_tool;
		else used = 0;
		if (used) U->again = 1;           /* 在畫面尾端改的狀態：同一個 frame 再畫一遍（pm_ui_redraw 會在 frame 結束時被清掉） */
	}
}

/* tick：沒事的時候 30 秒才醒一次；掃描中 250 ms；提示訊息顯示中 1 秒；總覽有紅橘問題且在脈動期（前 20 秒）約 3 fps。
 * 滑鼠移動本身不會讓 libpomelo 重畫（只有按住元件時才會），所以拓樸圖的游標提示只在「有任何重畫」時更新（點擊、滾輪、按鍵），
 * 靜止時 0 喚醒；不為了提示去輪詢。 */
static void tick(PmUI *u)
{
	now_ = time(NULL);
	if (getenv("NS_TICKLOG")) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); fprintf(stderr, "tick %ld.%03ld tab=%d D=%p n=%d sc=%d/%d/%d until=%ld now=%ld\n", (long)ts.tv_sec % 1000, ts.tv_nsec / 1000000, tab, (void *)D, D ? D->n : -1, SC.ncrit, SC.nhigh, SC.nmed, (long)pulse_until, (long)time(NULL)); }
	if (status[0] && now_ >= status_until) { status[0] = 0; pm_ui_redraw(u); }
	if (!D) { pm_ui_redraw(u); pm_ui_tick_ms(40); return; }      /* 第一個畫面先出來，資料在下一幀載入：不要等 1 秒 */
	if (scanning) {
		if (__atomic_load_n(&scan_done, __ATOMIC_ACQUIRE)) { scan_finish(); pm_ui_redraw(u); }
		else pm_ui_redraw(u);
		pm_ui_tick_ms(250);
		return;
	}
	if (x_busy) { pm_ui_redraw(u); pm_ui_tick_ms(250); return; }
	if (job_busy || job_done_flag) { if (job_done_flag) { job_done_flag = 0; if (job_busy) { pthread_join(job_th, NULL); job_busy = 0; } } pm_ui_redraw(u); pm_ui_tick_ms(job_busy ? 250 : 1000); return; }
	int pulse = tab == T_OVER && D && D->n && (SC.ncrit + SC.nhigh + SC.nmed > 0) && now_ < pulse_until;
	if (pulse || (focus_id && 0)) { pulse_phase++; pm_ui_redraw(u); pm_ui_tick_ms(330); return; }
	if (focus_id) { pulse_phase++; pm_ui_redraw(u); pm_ui_tick_ms(500); return; }     /* 輸入框有焦點時游標閃爍 */
	if (status[0]) { pm_ui_tick_ms(1000); return; }
	pm_ui_tick_ms(30000);
}

int ns_gui_main(int argc, char **argv)
{
	(void)argc; (void)argv;
	setlocale(LC_ALL, "");
	V.only_cat = -1; V.focus_dev = -1; V.show_legend = 1; V.sel = -1;
	pm_ui_native = 1;
	return pm_ui_run(_("網路探索"), "pomelo-netscan", 1240, 800, build, tick, 1000, ns_app_icon);
}
int ns_gui_icon(const char *path) { return pm_ui_write_icon(ns_app_icon, path); }
