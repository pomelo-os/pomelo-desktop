/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui.c — 封包分析器的視窗（全部自繪；用 libpomelo 的 pm_ui_run，X11 與原生 Wayland 都能跑）
 *
 * 設計原則「一眼看懂」：開啟檔案或擷取後，第一個畫面是「摘要」——封包數、時間範圍、協定分布、主要對話、
 * 專家警告、RTP 串流品質（綠＝正常、橘＝注意、紅＝問題，與網路探索一致，同時有不同形狀的徽章與文字，色盲友善），
 * 再進入細節。封包列表是虛擬捲動：只解析可見的列；顯示過濾、載入與分析在背景執行緒。
 *
 * 法律與隱私：第一次使用要同意使用須知；預設只做統計；還原成可聽音訊要在該工作階段勾選授權並寫入稽核紀錄；
 * 不自動儲存任何封包；去識別化可選。 */
#define _GNU_SOURCE
#include "pk.h"
#include "cli.h"
#include "capture.h"
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <sys/stat.h>

/* ---------------------------------------------------------------- 狀態 */
typedef struct { unsigned bg, side, card, line, text, dim, accent, good, warn, bad, hover, info, purple, sel; int dark; } Pal;
static Pal P;
static PmUI *U;
static int W_, H_, mx_, my_;
enum { T_SUM, T_CAP, T_STAT, T_EXP, T_VOIP, T_SET, T_N };
static const char *tab_names[T_N] = { N_("摘要"), N_("擷取"), N_("統計"), N_("專家資訊"), N_("VoIP"), N_("設定") };
static int tab = T_SUM;
static PkCap CAP; static PkAn AN; static int have_data;
static PkFilter *FLT; static char flt_err[200]; static int flt_errpos;
static uint32_t *VIEW; static size_t NV; static int view_all = 1;       /* view_all：沒有過濾也沒排序，列 i＝封包 i */
static char flt_buf[400], flt_applied[400], flt_hist[10][400]; static int nhist, hist_pos = -1;
static int focus_id, modal_open, frames, rc_x, rc_y, rc_flag, wheel_, pulse_phase;
static char status[300]; static time_t status_until, now_;
static double clip_top_;
static int anon;                                   /* 去識別化顯示 */
static int dflag;                                  /* 目前畫的是不是「資料」（封包內容）：只有資料才遮蔽，介面文字不遮蔽 */
static PkAuth AUTH;                                /* 這個工作階段的授權（開新檔案就重設） */
static int notice_ok, notice_chk, prep_banner;
static char cur_path[600];

/* 背景工作 */
static pthread_t job_th; static volatile int job_busy, job_done; static volatile double job_prog; static int job_kind; static char job_arg[600], job_err[200];
static PkCap *NEWCAP; static PkAn *NEWAN; static uint32_t *NVIEW; static size_t NNV; static int NVIEW_ALL;
/* 擷取 */
static PkCapture CP; static int capturing, cap_ever; static PkIface IFS[24]; static int nifs, sel_if; static char cap_bpf[400], cap_err[300];
static size_t an_done; static int cap_base_seen;
static int set_promisc, set_ring_mb = 256, set_snap = 262144, set_jb = 0;
static double set_mos_warn = 4.0, set_mos_bad = 3.6;
static int priv_mode = -2;

/* 封包列表 */
static int sel_row = -1, list_scroll_px, sort_col = 0, sort_desc, detail_scroll, hex_scroll;
static int64_t sel_pkt = -1;
static PkTree DT; static unsigned char *collapsed; static int sel_field = -1; static int hex_off = -1, hex_len;
static double split1 = 0.46, split2 = 0.72; static int drag_split;
static int64_t ref_pkt = -1;
/* 統計 */
static int stat_sub, stat_scroll, io_metric, io_zoom_lo, io_zoom_hi = 1000; static char io_filter[200]; static PkFilter *IOF; static double *io_bins; static int io_n; static int io_dirty = 1;
static int exp_scroll;
/* VoIP */
static int voip_sub, voip_scroll, sel_call = -1, sel_rtp = -1, voip_det_scroll;
static PkAudio AUD[2]; static int aud_have, aud_pid; static int auth_dialog, auth_chk, play_pos_ms;
static int auth_pending_action;                      /* 授權確認之後要做的事：1 播放、2 匯出 WAV、3 匯出原始負載、4 匯出影像 */
/* 追蹤串流 */
static PkFollow FOL; static int fol_open, fol_scroll, fol_mode, fol_id, fol_udp, fol_have;
/* 設定 */
static int audit_view, audit_scroll; static char *audit_txt; static int set_scroll;
static char comment_buf[300]; static int comment_open; static int64_t comment_pkt;
/* 顏色規則 */
typedef struct { const char *name; unsigned lite, dark; int on; } ColorRule;
static ColorRule CR[] = {
	{ N_("錯誤與重傳"), 0xfde0e0, 0x5a2a2c, 1 }, { N_("TCP SYN／FIN／RST"), 0xe9e4f5, 0x3b3552, 1 }, { "DNS", 0xe0eefc, 0x233a55, 1 }, { "HTTP", 0xe2f5e4, 0x24422b, 1 }, { "TLS", 0xeae6fb, 0x34305a, 1 },
	{ "ARP", 0xfdf3d6, 0x4a4023, 1 }, { "ICMP", 0xfbe3f1, 0x502a43, 1 }, { "RTP", 0xdff6f6, 0x20434a, 1 }, { "SIP", 0xd8f1ea, 0x1f4a40, 1 },
};
enum { CR_ERR, CR_TCPF, CR_DNS, CR_HTTP, CR_TLS, CR_ARP, CR_ICMP, CR_RTP, CR_SIP };
static int has_netscan;

/* ---------------------------------------------------------------- 繪圖小工具 */
static void pal_set(int dark)
{
	if (dark) P = (Pal){ .bg = 0x17191d, .side = 0x1f2227, .card = 0x23262c, .line = 0x383d46, .text = 0xe8eaee, .dim = 0x9aa1ad, .accent = 0x5aa2ff, .good = 0x4cc57d, .warn = 0xffa93a, .bad = 0xff6b6b, .hover = 0x2d3139, .info = 0x5aa2ff, .purple = 0xb08cf5, .sel = 0x2b4a78, .dark = 1 };
	else P = (Pal){ .bg = 0xf4f6f9, .side = 0xe9edf2, .card = 0xffffff, .line = 0xd6dbe3, .text = 0x1b1f27, .dim = 0x626a77, .accent = 0x2468d1, .good = 0x1f8a4c, .warn = 0xc77412, .bad = 0xc92a2a, .hover = 0xe6eaf0, .info = 0x2468d1, .purple = 0x7a49c4, .sel = 0xcfe0fb, .dark = 0 };
}
static void fillc(cairo_t *cr, unsigned c, double a) { cairo_set_source_rgba(cr, ((c >> 16) & 255) / 255.0, ((c >> 8) & 255) / 255.0, (c & 255) / 255.0, a); }
static unsigned mix(unsigned a, unsigned b, double t)
{
	int r = (int)(((a >> 16) & 255) * (1 - t) + ((b >> 16) & 255) * t), g = (int)(((a >> 8) & 255) * (1 - t) + ((b >> 8) & 255) * t), bl = (int)((a & 255) * (1 - t) + (b & 255) * t);
	return (unsigned)(r << 16 | g << 8 | bl);
}
static void box(cairo_t *cr, double x, double y, double w, double h, double r, unsigned c, double a)
{
	if (w <= 0 || h <= 0) return;
	pm_rrect(cr, x, y, w, h, r, r); fillc(cr, c, a); cairo_fill(cr);
}
static void card(cairo_t *cr, double x, double y, double w, double h) { box(cr, x - 0.5, y - 0.5, w + 1, h + 1, 12, P.line, 1); box(cr, x, y, w, h, 11.5, P.card, 1); }
static void hline(cairo_t *cr, double x, double y, double w) { fillc(cr, P.line, 1); cairo_rectangle(cr, x, y, w, 1); cairo_fill(cr); }
/* 顯示用字串：控制字元換成空白；去識別化時遮蔽 */
static char *cpy(char *o, size_t n, const char *s)
{
	size_t k = 0;
	for (; *s && k + 1 < n; s++) o[k++] = (unsigned char)*s < 32 ? ' ' : *s;
	o[k] = 0;
	if (anon && dflag) pk_anon_text(o, n);
	return o;
}
static void ptext(cairo_t *cr, double x, double yc, const char *s) { char b[1200]; cpy(b, sizeof b, s); pm_text(cr, x, yc, b); }
static void txt(cairo_t *cr, double x, double yc, double size, int bold, unsigned col, const char *s) { pm_font(cr, size, bold); fillc(cr, col, 1); ptext(cr, x, yc, s); }
static void txtr(cairo_t *cr, double xr, double yc, double size, int bold, unsigned col, const char *s) { pm_font(cr, size, bold); fillc(cr, col, 1); char b[600]; cpy(b, sizeof b, s); pm_text(cr, xr - pm_textw(cr, b), yc, b); }
static void txtc(cairo_t *cr, double xc, double yc, double size, int bold, unsigned col, const char *s) { pm_font(cr, size, bold); fillc(cr, col, 1); char b[600]; cpy(b, sizeof b, s); pm_text(cr, xc - pm_textw(cr, b) / 2, yc, b); }
static void txte(cairo_t *cr, double x, double yc, double w, double size, int bold, unsigned col, const char *s)
{
	char b[500], c2[700]; pm_font(cr, size, bold); cpy(c2, sizeof c2, s); pm_ellipsize(cr, c2, w, b, sizeof b); fillc(cr, col, 1); pm_text(cr, x, yc, b);
}
static void mono(cairo_t *cr, double size) { cairo_select_font_face(cr, "monospace", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL); cairo_set_font_size(cr, size); }
static double para(cairo_t *cr, double x, double y, double w, double size, unsigned col, double lh, const char *s, int draw)
{
	pm_font(cr, size, 0);
	double yy = y; const char *p = s;
	while (*p) {
		size_t ll = strcspn(p, "\n"), done = 0;
		if (ll == 0) { yy += lh * 0.6; p++; continue; }
		while (done < ll) {
			size_t k = pm_text_fit(cr, p + done, ll - done, w);
			if (draw) { char b[500]; snprintf(b, sizeof b, "%.*s", (int)(k < sizeof b - 1 ? k : sizeof b - 1), p + done); fillc(cr, col, 1); ptext(cr, x, yy + lh / 2, b); }
			yy += lh; done += k;
			while (done < ll && p[done] == ' ') done++;
		}
		p += ll; if (*p) p++;
	}
	return yy - y;
}
static int inside(double x, double y, double w, double h) { return mx_ >= x && mx_ < x + w && my_ >= y && my_ < y + h && my_ >= clip_top_; }
static int hov(double x, double y, double w, double h) { return !modal_open && inside(x, y, w, h); }
static int clk(double x, double y, double w, double h) { if (modal_open || !U->clicked || U->claimed || !inside(x, y, w, h)) return 0; U->claimed = 1; return 1; }
static int mclk(double x, double y, double w, double h) { if (!U->clicked || U->claimed || !inside(x, y, w, h)) return 0; U->claimed = 1; return 1; }       /* 對話框內的點擊 */
enum { B_NORMAL, B_PRIMARY, B_DANGER, B_GHOST };
static int btn_gen(cairo_t *cr, double x, double y, double w, double h, const char *label, int style, int modal)
{
	int hv = modal ? inside(x, y, w, h) : hov(x, y, w, h);
	unsigned bg = style == B_PRIMARY ? P.accent : style == B_DANGER ? P.bad : P.card;
	if (style == B_GHOST) { if (hv) box(cr, x, y, w, h, 8, P.hover, 1); }
	else { if (style == B_NORMAL) box(cr, x - 0.5, y - 0.5, w + 1, h + 1, 8.5, P.line, 1); box(cr, x, y, w, h, 8, hv ? mix(bg, P.dark ? 0xffffff : 0x000000, 0.1) : bg, 1); }
	txtc(cr, x + w / 2, y + h / 2, 13, style == B_PRIMARY || style == B_DANGER, style == B_PRIMARY || style == B_DANGER ? 0xffffff : style == B_GHOST ? P.accent : P.text, label);
	return modal ? mclk(x, y, w, h) : clk(x, y, w, h);
}
static int button(cairo_t *cr, double x, double y, double w, double h, const char *l, int style) { return btn_gen(cr, x, y, w, h, l, style, 0); }
static int mbutton(cairo_t *cr, double x, double y, double w, double h, const char *l, int style) { return btn_gen(cr, x, y, w, h, l, style, 1); }
static double btn_w(cairo_t *cr, const char *l) { pm_font(cr, 13, 0); return pm_textw(cr, l) + 28; }
static int checkbox(cairo_t *cr, double x, double y, const char *label, int *v, int modal)
{
	box(cr, x, y, 20, 20, 5, *v ? P.accent : P.card, 1);
	if (!*v) { box(cr, x + 1.5, y + 1.5, 17, 17, 4, P.card, 1); fillc(cr, P.line, 1); cairo_set_line_width(cr, 1.5); pm_rrect(cr, x + 1, y + 1, 18, 18, 4.5, 4.5); cairo_stroke(cr); }
	else { cairo_set_source_rgb(cr, 1, 1, 1); cairo_set_line_width(cr, 2.2); cairo_move_to(cr, x + 5, y + 10.5); cairo_line_to(cr, x + 9, y + 14.5); cairo_line_to(cr, x + 15.5, y + 5.5); cairo_stroke(cr); }
	pm_font(cr, 13, 0); double w = pm_textw(cr, label) + 30;
	txt(cr, x + 30, y + 10, 13, 0, P.text, label);
	if (modal ? mclk(x, y - 4, w, 28) : clk(x, y - 4, w, 28)) { *v = !*v; return 1; }
	return 0;
}
static int toggle(cairo_t *cr, double x, double y, int *v)
{
	box(cr, x, y, 42, 24, 12, *v ? P.good : (P.dark ? 0x48484c : 0xcfd3da), 1);
	cairo_arc(cr, x + (*v ? 30 : 12), y + 12, 9.5, 0, 2 * M_PI); fillc(cr, 0xffffff, 1); cairo_fill(cr);
	if (clk(x, y, 42, 24)) { *v = !*v; return 1; }
	return 0;
}
static int segment(cairo_t *cr, double x, double y, double h, const char *const *labels, int n, int *v)
{
	double ws[8], tot = 0;
	for (int i = 0; i < n; i++) { pm_font(cr, 13, 0); ws[i] = pm_textw(cr, _(labels[i])) + 24; tot += ws[i]; }
	box(cr, x, y, tot + 4, h, 9, P.dark ? 0x353941 : 0xe2e6ec, 1);
	double xx = x + 2; int ch = 0;
	for (int i = 0; i < n; i++) {
		int sel = *v == i;
		if (sel) box(cr, xx, y + 2, ws[i], h - 4, 7, P.dark ? 0x5b616d : 0xffffff, 1);
		txtc(cr, xx + ws[i] / 2, y + h / 2, 13, sel, sel ? P.text : P.dim, _(labels[i]));
		if (clk(xx, y, ws[i], h) && *v != i) { *v = i; ch = 1; }
		xx += ws[i];
	}
	return ch;
}
static void utf8_bs(char *buf) { size_t l = strlen(buf); if (!l) return; while (l > 0 && ((unsigned char)buf[l - 1] & 0xC0) == 0x80) l--; if (l) l--; buf[l] = 0; }
/* 單行輸入框；回傳 1＝內容改變、2＝按了 Enter */
static int input(cairo_t *cr, double x, double y, double w, double h, char *buf, size_t n, int id, const char *hint, unsigned border)
{
	int foc = focus_id == id, ch = 0;
	box(cr, x - 1, y - 1, w + 2, h + 2, 8, border ? border : foc ? P.accent : P.line, 1);
	box(cr, x, y, w, h, 7, P.card, 1);
	if (clk(x, y, w, h)) { focus_id = id; foc = 1; }
	else if (U->clicked && !U->claimed && !inside(x, y, w, h) && focus_id == id) focus_id = 0;
	if (foc && !modal_open) {
		if (U->key == XK_BackSpace) { utf8_bs(buf); ch = 1; }
		else if (U->key == XK_Return || U->key == XK_KP_Enter) ch = 2;
		else if (U->keylen > 0 && !(U->keystate & (ControlMask | Mod1Mask)) && (unsigned char)U->keybuf[0] >= 32 && strlen(buf) + (size_t)U->keylen < n) { strncat(buf, U->keybuf, (size_t)U->keylen); ch = 1; }
	}
	if (!buf[0] && !foc) txte(cr, x + 10, y + h / 2, w - 20, 13, 0, P.dim, hint);
	else { pm_font(cr, 13, 0); char c2[500]; snprintf(c2, sizeof c2, "%s", buf); char sh[500]; pm_ellipsize(cr, c2, w - 20, sh, sizeof sh); (void)sh; txt(cr, x + 10, y + h / 2, 13, 0, P.text, buf); }
	if (foc && (pulse_phase & 2)) { pm_font(cr, 13, 0); double tw = pm_textw(cr, buf); if (tw < w - 24) { fillc(cr, P.text, 1); cairo_rectangle(cr, x + 11 + tw, y + 7, 1.5, h - 14); cairo_fill(cr); } }
	return ch;
}
static void toast(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void toast(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vsnprintf(status, sizeof status, fmt, ap); va_end(ap); status_until = time(NULL) + 6; }

/* 燈號：形狀不同（色盲友善）：綠＝圓＋勾、橘＝三角＋驚嘆號、紅＝方形＋叉 */
static unsigned lamp_col(int l) { return l == 0 ? P.good : l == 1 ? P.warn : P.bad; }
static void lamp(cairo_t *cr, int l, double cx, double cy, double r)
{
	unsigned c = lamp_col(l); cairo_new_path(cr); fillc(cr, c, 1);
	if (l == 0) { cairo_arc(cr, cx, cy, r, 0, 7); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_set_line_width(cr, r * .28); cairo_move_to(cr, cx - r * .45, cy); cairo_line_to(cr, cx - r * .1, cy + r * .4); cairo_line_to(cr, cx + r * .5, cy - r * .4); cairo_stroke(cr); }
	else if (l == 1) { cairo_move_to(cr, cx, cy - r * 1.1); cairo_line_to(cr, cx + r * 1.1, cy + r * .9); cairo_line_to(cr, cx - r * 1.1, cy + r * .9); cairo_close_path(cr); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_rectangle(cr, cx - r * .12, cy - r * .35, r * .24, r * .6); cairo_fill(cr); }
	else { pm_rrect(cr, cx - r, cy - r, r * 2, r * 2, r * .3, r * .3); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_set_line_width(cr, r * .28); cairo_move_to(cr, cx - r * .45, cy - r * .45); cairo_line_to(cr, cx + r * .45, cy + r * .45); cairo_move_to(cr, cx + r * .45, cy - r * .45); cairo_line_to(cr, cx - r * .45, cy + r * .45); cairo_stroke(cr); }
}
static const char *lamp_name(int l) { return l == 0 ? _("良好") : l == 1 ? _("注意") : _("不佳"); }

cairo_surface_t *pk_app_icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s); double k = size / 64.0; cairo_scale(cr, k, k);
	pm_rrect(cr, 2, 2, 60, 60, 14, 14);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, 64);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.18, 0.72, 0.60); cairo_pattern_add_color_stop_rgb(g, 1, 0.08, 0.42, 0.62);
	cairo_set_source(cr, g); cairo_fill(cr); cairo_pattern_destroy(g);
	cairo_set_source_rgb(cr, 1, 1, 1); cairo_set_line_width(cr, 3);
	/* 封包波形：三個封包方塊與一條心跳線 */
	cairo_move_to(cr, 10, 36); cairo_line_to(cr, 20, 36); cairo_line_to(cr, 25, 20); cairo_line_to(cr, 32, 48); cairo_line_to(cr, 38, 28); cairo_line_to(cr, 42, 36); cairo_line_to(cr, 54, 36); cairo_stroke(cr);
	for (int i = 0; i < 3; i++) { pm_rrect(cr, 12 + i * 15, 9, 10, 8, 2, 2); cairo_fill(cr); }
	cairo_destroy(cr); return s;
}
int pk_gui_icon(const char *path) { return pm_ui_write_icon(pk_app_icon, path); }

/* ---------------------------------------------------------------- 資料層：載入、過濾、排序、分析 */
static void sel_clear(void) { sel_pkt = -1; sel_row = -1; pk_tree_free(&DT); free(collapsed); collapsed = NULL; sel_field = -1; hex_off = -1; }
static void state_reset(void)
{
	sel_clear(); free(VIEW); VIEW = NULL; NV = 0; view_all = 1; pk_filter_free(FLT); FLT = NULL; flt_applied[0] = 0; flt_err[0] = 0;
	pk_follow_free(&FOL); fol_open = 0; sel_call = sel_rtp = -1; free(io_bins); io_bins = NULL; io_dirty = 1; list_scroll_px = 0;
	for (int i = 0; i < 2; i++) pk_audio_free(&AUD[i]);
	aud_have = 0; AUTH.granted = 0; auth_dialog = 0;
}
static void progress_cb(void *u, double f) { (void)u; job_prog = f; }

static void *job_main(void *arg)
{
	(void)arg;
	if (job_kind == 1) {                                    /* 載入檔案並分析 */
		NEWCAP = calloc(1, sizeof *NEWCAP); pk_cap_init(NEWCAP); NEWAN = calloc(1, sizeof *NEWAN);
		if (pk_open(NEWCAP, job_arg, job_err, sizeof job_err)) { pk_cap_free(NEWCAP); free(NEWCAP); NEWCAP = NULL; free(NEWAN); NEWAN = NULL; job_done = 1; return NULL; }
		pk_an_init(NEWAN); NEWAN->mos_warn = set_mos_warn; NEWAN->mos_bad = set_mos_bad;
		pk_an_run(NEWAN, NEWCAP, 0, NEWCAP->n, progress_cb, NULL);
	} else if (job_kind == 2) {                             /* 顯示過濾（可含排序）：NVIEW */
		PkFilter *f = NULL; char er[200]; int ep;
		if (job_arg[0]) f = pk_filter_compile(job_arg, er, sizeof er, &ep);
		NVIEW = malloc((CAP.n + 1) * sizeof *NVIEW); NNV = 0;
		PkDis *d = malloc(sizeof *d);
		for (size_t i = 0; i < CAP.n; i++) {
			if (f) { pk_dissect(&AN.reg, &CAP.rec[i], pk_data(&CAP, i), d, NULL); if (!pk_filter_eval(f, d)) continue; }
			NVIEW[NNV++] = (uint32_t)i;
			if ((i & 0xffff) == 0) job_prog = (double)i / (double)CAP.n;
		}
		free(d); pk_filter_free(f); NVIEW_ALL = !f;
	}
	job_done = 1;
	return NULL;
}
static void job_start(int kind, const char *arg)
{
	if (job_busy) return;
	job_kind = kind; snprintf(job_arg, sizeof job_arg, "%s", arg ? arg : ""); job_err[0] = 0; job_prog = 0; job_done = 0; job_busy = 1; NVIEW = NULL; NEWCAP = NULL; NEWAN = NULL;
	pthread_create(&job_th, NULL, job_main, NULL);
}
static int cmp_col; static int cmp_desc;
static int cmp_view(const void *x, const void *y)
{
	uint32_t a = *(const uint32_t *)x, b = *(const uint32_t *)y; int64_t r = 0;
	switch (cmp_col) {
	case 0: r = (int64_t)a - (int64_t)b; break;
	case 1: r = (int64_t)CAP.rec[a].ts - (int64_t)CAP.rec[b].ts; break;
	case 2: r = (int64_t)AN.meta[a].sk - (int64_t)AN.meta[b].sk; break;
	case 3: r = (int64_t)AN.meta[a].dk - (int64_t)AN.meta[b].dk; break;
	case 4: r = (int)AN.meta[a].proto - (int)AN.meta[b].proto; break;
	case 5: r = (int64_t)CAP.rec[a].len - (int64_t)CAP.rec[b].len; break;
	default: r = (int64_t)a - (int64_t)b;
	}
	if (!r) r = (int64_t)a - (int64_t)b;
	return cmp_desc ? (r < 0) - (r > 0) : (r > 0) - (r < 0);
}
static void view_sort(void)
{
	if (sort_col == 0 && !sort_desc && !NVIEW_ALL && 0) return;
	if (view_all) {                                          /* 先展開成索引陣列 */
		free(VIEW); VIEW = malloc((CAP.n + 1) * sizeof *VIEW); for (size_t i = 0; i < CAP.n; i++) VIEW[i] = (uint32_t)i; NV = CAP.n; view_all = 0;
	}
	cmp_col = sort_col; cmp_desc = sort_desc; qsort(VIEW, NV, sizeof *VIEW, cmp_view);
	if (sort_col == 0 && !sort_desc && NV == CAP.n) { free(VIEW); VIEW = NULL; view_all = 1; }
}
static size_t view_n(void) { return view_all ? CAP.n : NV; }
static uint32_t view_at(size_t row) { return view_all ? (uint32_t)row : VIEW[row]; }

static void install_loaded(const char *path)
{
	if (capturing) { pk_capture_stop(&CP); capturing = 0; }
	state_reset();
	if (have_data) { pk_an_free(&AN); pk_cap_free(&CAP); }
	CAP = *NEWCAP; AN = *NEWAN;                                   /* 搬移所有權（pthread mutex 重新初始化） */
	pthread_mutex_init(&CAP.mu, NULL); free(NEWCAP); free(NEWAN); NEWCAP = NULL; NEWAN = NULL;
	have_data = 1; an_done = CAP.n; cap_base_seen = 0;
	snprintf(cur_path, sizeof cur_path, "%s", path);
	tab = T_SUM;
}
static void set_filter(const char *expr)
{
	char er[200] = ""; int ep = 0; flt_err[0] = 0;
	PkFilter *f = pk_filter_compile(expr, er, sizeof er, &ep);
	if (!f && *expr) { snprintf(flt_err, sizeof flt_err, "%s", er); flt_errpos = ep; return; }
	pk_filter_free(f);
	snprintf(flt_applied, sizeof flt_applied, "%s", expr);
	if (*expr) { int dup = nhist && !strcmp(flt_hist[0], expr); if (!dup) { memmove(flt_hist[1], flt_hist[0], sizeof flt_hist[0] * 9); snprintf(flt_hist[0], sizeof flt_hist[0], "%s", expr); if (nhist < 10) nhist++; } }
	hist_pos = -1;
	if (have_data) job_start(2, expr);
}
static void open_file(const char *path) { if (job_busy) return; if (!pk_notice_accepted() && 0) return; job_start(1, path); snprintf(flt_buf, sizeof flt_buf, "%s", ""); }

static void analysis_pump(void)                                 /* 擷取中：在主執行緒增量分析新封包（受時間預算限制） */
{
	if (!have_data) return;
	pthread_mutex_lock(&CAP.mu);
	if (CAP.base != (size_t)cap_base_seen) {                    /* 環形緩衝丟了舊封包：索引位移，重新分析 */
		cap_base_seen = (int)CAP.base; pk_an_free(&AN); pk_an_init(&AN); an_done = 0; free(VIEW); VIEW = NULL; NV = 0; view_all = 1; sel_clear();
	}
	size_t to = CAP.n;
	if (to > an_done + 20000) to = an_done + 20000;
	if (to > an_done) { pk_an_run(&AN, &CAP, an_done, to, NULL, NULL); an_done = to; }
	pthread_mutex_unlock(&CAP.mu);
}

static int load_ifaces(void) { nifs = pk_ifaces(IFS, 24); int k = 0; for (int i = 0; i < nifs; i++) if (strcmp(IFS[i].name, "lo") && !strncmp(IFS[i].state, "up", 2)) { k = i; break; } if (sel_if >= nifs) sel_if = k; return nifs; }
static void start_capture(void)
{
	char err[300];
	if (job_busy || capturing) return;
	if (!notice_ok) { toast("%s", _("請先閱讀並同意使用須知")); return; }
	if (!nifs) load_ifaces();
	if (!nifs) { toast("%s", _("找不到網卡")); return; }
	if (have_data) { state_reset(); pk_an_free(&AN); pk_cap_free(&CAP); have_data = 0; }
	pk_cap_init(&CAP); pk_an_init(&AN); AN.mos_warn = set_mos_warn; AN.mos_bad = set_mos_bad; have_data = 1; an_done = 0; cap_base_seen = 0; cur_path[0] = 0;
	if (pk_capture_start(&CP, &CAP, IFS[sel_if].name, cap_bpf, set_snap, set_promisc, 0, 0, 0, (size_t)set_ring_mb << 20, err, sizeof err)) { snprintf(cap_err, sizeof cap_err, "%s", err); pk_an_free(&AN); pk_cap_free(&CAP); have_data = 0; toast("%s", err); return; }
	pk_audit("capture-start", IFS[sel_if].name, cap_bpf);
	capturing = 1; cap_ever = 1; cap_err[0] = 0; tab = T_CAP;
}
static void stop_capture(void)
{
	if (!capturing) return;
	pk_capture_stop(&CP); capturing = 0; pk_audit("capture-stop", have_data ? "" : "", "");
	pthread_mutex_lock(&CAP.mu); if (CAP.n > an_done) { pk_an_run(&AN, &CAP, an_done, CAP.n, NULL, NULL); an_done = CAP.n; } pthread_mutex_unlock(&CAP.mu);
	if (CP.err[0]) snprintf(cap_err, sizeof cap_err, "%s", CP.err);
}

/* 儲存（不自動儲存；使用者明確選擇） */
static void do_save(int fmt, int selected_only)
{
	if (!have_data || !CAP.n) return;
	static const PmFileType ty[] = { { "pcap（奈秒）", "pcap" }, { "pcapng", "pcapng" } };
	char out[600]; int t = fmt;
	if (!pm_file_dialog(_("儲存封包"), "pomelo-packets", pk_app_icon, 1, NULL, "capture.pcapng", ty, 2, &t, out, sizeof out)) return;
	size_t n = selected_only ? view_n() : CAP.n; uint32_t *idx = NULL;
	if (selected_only) { idx = malloc((n + 1) * sizeof *idx); for (size_t i = 0; i < n; i++) idx[i] = view_at(i); }
	char err[200];
	int r = pk_write(&CAP, out, idx, n, t == 1 ? PK_FMT_PCAPNG : PK_FMT_PCAPNS, 0, err, sizeof err);
	free(idx);
	if (r) toast("%s", err); else { toast(_("已儲存 %zu 個封包到 %s（權限 0600）"), n, out); pk_audit("save-capture", out, ""); }
}
static void do_open_dialog(void)
{
	static const PmFileType ty[] = { { "pcap／pcapng", "pcap;pcapng;gz;cap" } };
	char out[600]; int t = 0;
	if (pm_file_dialog(_("開啟封包檔"), "pomelo-packets", pk_app_icon, 0, NULL, NULL, ty, 1, &t, out, sizeof out)) open_file(out);
}

/* ---------------------------------------------------------------- 小工具：複製、啟動網路探索、運算式 */
static void copy_text(const char *t)
{
	int pf[2]; if (pipe(pf)) return;
	if (fork() == 0) { dup2(pf[0], 0); close(pf[1]); execlp("sh", "sh", "-c", "wl-copy 2>/dev/null || xclip -selection clipboard 2>/dev/null", (char *)NULL); _exit(127); }
	close(pf[0]); if (write(pf[1], t, strlen(t))) {} close(pf[1]);
	toast("%s", _("已複製"));
}
static int safe_addr(const char *s)         /* IPv4（四段數字）或含冒號的 IPv6／MAC；只允許十六進位字元與 . : */
{
	size_t n = strlen(s); int dots = 0, colons = 0; if (n < 7 || n > 45) return 0;
	for (; *s; s++) { if (*s == '.') dots++; else if (*s == ':') colons++; else if (!isxdigit((unsigned char)*s)) return 0; }
	return dots == 3 || colons >= 2;
}
/* 網路探索聯動：用 argv 陣列啟動，不經 shell */
static void netscan_cmd(const char *a, const char *b)
{
	if (!safe_addr(b) && strcmp(a, "--show-findings")) return;
	pid_t p = fork();
	if (p == 0) { setsid(); int dn = open("/dev/null", O_RDWR); dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); execlp("pomelo-netscan", "pomelo-netscan", a, b, (char *)NULL); _exit(127); }
	if (p > 0) { signal(SIGCHLD, SIG_IGN); }
}
static int have_cmd(const char *c) { const char *path = getenv("PATH"); if (!path) return 0; char *d = strdup(path), *s = d, *t; int ok = 0; while ((t = strsep(&s, ":"))) { char p[700]; snprintf(p, sizeof p, "%s/%s", *t ? t : ".", c); if (!access(p, X_OK)) { ok = 1; break; } } free(d); return ok; }

static PkDis CD; static int cd_ok;      /* 目前選取封包的解析結果 */
static void select_packet(int64_t pkt)
{
	sel_clear();
	if (pkt < 0 || (size_t)pkt >= CAP.n) return;
	sel_pkt = pkt;
	pk_dissect(&AN.reg, &CAP.rec[pkt], pk_data(&CAP, (size_t)pkt), &CD, &DT); cd_ok = 1;
	collapsed = calloc((size_t)DT.n + 1, 1); detail_scroll = 0; hex_scroll = 0;
}
static const char *proto_key(const PkDis *d) { return d->layers & PL_RTP ? "rtp" : d->layers & PL_SIP ? "sip" : d->layers & PL_DNS ? "dns" : d->layers & PL_HTTP ? "http" : d->layers & PL_TLS ? "tls" : d->layers & PL_TCP ? "tcp" : d->layers & PL_UDP ? "udp" : d->layers & PL_ARP ? "arp" : d->layers & PL_ICMP ? "icmp" : "eth"; }
/* 「選取」對應的過濾運算式：有選欄位就用欄位，否則用封包的對話 */
static void make_expr(char *o, size_t n)
{
	o[0] = 0;
	if (sel_field >= 0 && sel_field < DT.n && DT.f[sel_field].key[0] && DT.f[sel_field].fv[0]) { snprintf(o, n, "%s == %s", DT.f[sel_field].key, DT.f[sel_field].fv); return; }
	if (!cd_ok) return;
	char a[48], b[48];
	if (cd_ok && (CD.layers & PL_IP) && (CD.layers & (PL_TCP | PL_UDP))) { pk_ip_str(4, CD.sip, a, sizeof a); pk_ip_str(4, CD.dip, b, sizeof b); snprintf(o, n, "ip.addr == %s and ip.addr == %s and %s.port == %u and %s.port == %u", a, b, CD.layers & PL_TCP ? "tcp" : "udp", CD.sport, CD.layers & PL_TCP ? "tcp" : "udp", CD.dport); }
	else if (CD.layers & PL_IP) { pk_ip_str(4, CD.sip, a, sizeof a); pk_ip_str(4, CD.dip, b, sizeof b); snprintf(o, n, "ip.addr == %s and ip.addr == %s", a, b); }
	else snprintf(o, n, "%s", proto_key(&CD));
}
static void apply_filter_mode(int mode)       /* 0 選取、1 不是選取、2 且選取、3 或選取 */
{
	char e[400], r[900]; make_expr(e, sizeof e); if (!e[0]) return;
	const char *cur = flt_buf;
	if (mode == 0) snprintf(r, sizeof r, "%s", e);
	else if (mode == 1) snprintf(r, sizeof r, "!(%s)", e);
	else if (mode == 2) snprintf(r, sizeof r, cur[0] ? "(%s) and (%s)" : "%s%s", cur[0] ? cur : "", e);
	else snprintf(r, sizeof r, cur[0] ? "(%s) or (%s)" : "%s%s", cur[0] ? cur : "", e);
	snprintf(flt_buf, sizeof flt_buf, "%s", r); set_filter(flt_buf);
}
static void m_flt(const Arg *a) { apply_filter_mode(a->i); }
static void m_follow(const Arg *a)
{
	if (sel_pkt < 0) return;
	uint32_t st = AN.meta[sel_pkt].stream; int udp = !(CD.layers & PL_TCP);
	pk_follow_free(&FOL);
	fol_have = (udp ? pk_follow_udp(&AN, &CAP, st, &FOL) : pk_follow_tcp(&AN, &CAP, st, &FOL)) == 0;
	fol_open = fol_have; fol_id = (int)st; fol_udp = udp; fol_scroll = 0; fol_mode = a->i;
}
static void m_copy_summary(const Arg *a) { char t[40], s[48], d[48], l[600]; PkDis x; pk_dissect(&AN.reg, &CAP.rec[sel_pkt], pk_data(&CAP, (size_t)sel_pkt), &x, NULL); pk_ts_str(x.ts, t, sizeof t); pk_ip_str(x.af, x.sip, s, sizeof s); pk_ip_str(x.af, x.dip, d, sizeof d); snprintf(l, sizeof l, "%lld\t%s\t%s\t%s\t%s\t%u\t%s", (long long)sel_pkt + 1, t, s, d, pk_proto_name(x.proto), x.len, x.info); if (anon) pk_anon_text(l, sizeof l); copy_text(l); }
static void m_copy_hex(const Arg *a) { if (sel_pkt < 0) return; size_t n = CAP.rec[sel_pkt].cap; char *b = malloc(n * 5 + 400); pk_hexdump(pk_data(&CAP, (size_t)sel_pkt), n, b, n * 5 + 400); copy_text(b); free(b); }
static void m_copy_field(const Arg *a) { if (sel_field >= 0 && sel_field < DT.n) { char b[300]; snprintf(b, sizeof b, "%s", DT.f[sel_field].text); if (a->i == 1 && DT.f[sel_field].fv[0]) snprintf(b, sizeof b, "%s", DT.f[sel_field].fv); if (anon) pk_anon_text(b, sizeof b); copy_text(b); } }
static void m_copy_json(const Arg *a)
{
	if (sel_pkt < 0) return; char *b = malloc((size_t)DT.n * 400 + 100); size_t o = (size_t)snprintf(b, 100, "{\"packet\": %lld, \"fields\": [", (long long)sel_pkt + 1);
	for (int i = 0; i < DT.n; i++) { char t[300]; size_t k = 0; for (const char *s = DT.f[i].text; *s && k < 280; s++) { if (*s == '"' || *s == '\\') t[k++] = '\\'; t[k++] = (unsigned char)*s < 32 ? ' ' : *s; } t[k] = 0; if (anon) pk_anon_text(t, sizeof t); o += (size_t)snprintf(b + o, 400, "%s{\"depth\": %d, \"text\": \"%s\"}", i ? ", " : "", DT.f[i].depth, t); }
	snprintf(b + o, 8, "]}"); copy_text(b); free(b);
}
static void m_book(const Arg *a) { if (sel_pkt >= 0) CAP.rec[sel_pkt].flags ^= a->i; }
static void m_ref(const Arg *a) { ref_pkt = ref_pkt == sel_pkt ? -1 : sel_pkt; }
static void m_comment(const Arg *a) { comment_open = 1; comment_pkt = sel_pkt; const char *c = pk_comment_get(&CAP, (uint32_t)sel_pkt); snprintf(comment_buf, sizeof comment_buf, "%s", c ? c : ""); focus_id = 77; }
static void m_decode_as(const Arg *a)
{
	if (sel_pkt < 0 || !(CD.layers & PL_UDP) || AN.reg.ndec >= 16) return;
	AN.reg.decode_as[AN.reg.ndec][0] = CD.dport; AN.reg.decode_as[AN.reg.ndec][1] = (uint16_t)a->i; AN.reg.ndec++;
	AN.reg.decode_as[AN.reg.ndec][0] = CD.sport; AN.reg.decode_as[AN.reg.ndec][1] = (uint16_t)a->i; AN.reg.ndec++;
	PkReg keep = AN.reg; memset(&AN.reg, 0, sizeof AN.reg); pk_an_free(&AN); pk_an_init(&AN); AN.mos_warn = set_mos_warn; AN.mos_bad = set_mos_bad;
	AN.reg.decode_as[0][0] = keep.decode_as[0][0]; memcpy(AN.reg.decode_as, keep.decode_as, sizeof keep.decode_as); AN.reg.ndec = keep.ndec; pk_reg_free(&keep);
	pk_an_run(&AN, &CAP, 0, CAP.n, NULL, NULL); an_done = CAP.n; select_packet(sel_pkt); toast(_("已將 UDP 埠 %u 解碼為 %s"), CD.dport, pk_proto_name(a->i));
}
static void m_export_view(const Arg *a) { do_save(1, 1); }
static void m_ns_dev(const Arg *a) { netscan_cmd("--show-device", a->s); }
static void m_ns_conf(const Arg *a) { netscan_cmd("--show-findings", "conflicts"); }
static char ns_addr[2][48];
static void packet_menu(int x, int y)
{
	if (sel_pkt < 0) return;
	static MenuItem m[32]; int n = 0; static char l1[96], l2[96];
	char e[400]; make_expr(e, sizeof e);
	m[n++] = (MenuItem){ N_("套用為過濾：選取"), m_flt, { .i = 0 } }; m[n++] = (MenuItem){ N_("套用為過濾：不是選取"), m_flt, { .i = 1 } };
	m[n++] = (MenuItem){ N_("套用為過濾：且選取"), m_flt, { .i = 2 } }; m[n++] = (MenuItem){ N_("套用為過濾：或選取"), m_flt, { .i = 3 } };
	if (CD.layers & (PL_TCP | PL_UDP)) m[n++] = (MenuItem){ (CD.layers & PL_TCP) ? N_("追蹤 TCP 串流") : N_("追蹤 UDP 串流"), m_follow, { .i = 0 } };
	m[n++] = (MenuItem){ N_("複製：摘要"), m_copy_summary, { 0 } }; m[n++] = (MenuItem){ N_("複製：十六進位"), m_copy_hex, { 0 } }; m[n++] = (MenuItem){ N_("複製：欄位文字"), m_copy_field, { .i = 0 } }; m[n++] = (MenuItem){ N_("複製：JSON"), m_copy_json, { 0 } };
	m[n++] = (MenuItem){ (CAP.rec[sel_pkt].flags & PKF_BOOK) ? N_("移除書籤") : N_("加書籤"), m_book, { .i = PKF_BOOK } }; m[n++] = (MenuItem){ (CAP.rec[sel_pkt].flags & PKF_MARK) ? N_("取消標記") : N_("標記封包"), m_book, { .i = PKF_MARK } };
	m[n++] = (MenuItem){ ref_pkt == sel_pkt ? N_("取消時間參考點") : N_("設為時間參考點"), m_ref, { 0 } }; m[n++] = (MenuItem){ N_("加註解…"), m_comment, { 0 } };
	if (CD.layers & PL_UDP) { m[n++] = (MenuItem){ N_("解碼為…RTP"), m_decode_as, { .i = PKP_RTP } }; m[n++] = (MenuItem){ N_("解碼為…SIP"), m_decode_as, { .i = PKP_SIP } }; m[n++] = (MenuItem){ N_("解碼為…DNS"), m_decode_as, { .i = PKP_DNS } }; }
	m[n++] = (MenuItem){ N_("匯出目前顯示的封包…"), m_export_view, { 0 } };
	if (has_netscan && CD.af == 4) {
		pk_ip_str(4, CD.sip, ns_addr[0], sizeof ns_addr[0]); pk_ip_str(4, CD.dip, ns_addr[1], sizeof ns_addr[1]);
		snprintf(l1, sizeof l1, "%s", ns_addr[0]); snprintf(l2, sizeof l2, "%s", ns_addr[1]);
		m[n++] = (MenuItem){ N_("在網路探索中查看這台設備（來源）"), m_ns_dev, { .s = ns_addr[0] } };
		if (strcmp(ns_addr[0], ns_addr[1])) m[n++] = (MenuItem){ N_("在網路探索中查看這台設備（目的）"), m_ns_dev, { .s = ns_addr[1] } };
		if ((CD.layers & PL_ARP) || (CD.layers & PL_DHCP) || (sel_pkt >= 0 && (AN.meta[sel_pkt].ex & EX_ARPDUP))) m[n++] = (MenuItem){ N_("在網路探索中查看衝突"), m_ns_conf, { 0 } };
	}
	U->mx = x + 22; U->my = y + 12; pm_ui_menu(U, m, n);
}

/* ---------------------------------------------------------------- 工具列、分頁、狀態列 */
#define TB_H 56
#define TAB_H 40
#define SB_H 28
static int rule_of(const PkDis *d, uint16_t ex)
{
	if (ex & (EX_RETRANS | EX_FAST | EX_RST | EX_SYNFAIL | EX_ZEROWIN | EX_OOO | EX_DNSERR | EX_HTTPERR | EX_SIPERR | EX_ICMPERR | EX_TLSALERT | EX_ARPDUP)) return CR_ERR;
	if (d->layers & PL_SIP) return CR_SIP; if (d->layers & PL_RTP) return CR_RTP; if (d->layers & PL_DNS) return CR_DNS; if (d->layers & PL_HTTP) return CR_HTTP; if (d->layers & PL_TLS) return CR_TLS;
	if ((d->layers & PL_TCP) && (d->tflags & 7)) return CR_TCPF; if (d->layers & PL_ARP) return CR_ARP; if (d->layers & (PL_ICMP | PL_ICMP6)) return CR_ICMP;
	return -1;
}
static unsigned rule_col(int r) { return r >= 0 && CR[r].on ? (P.dark ? CR[r].dark : CR[r].lite) : 0; }

static void draw_toolbar(cairo_t *cr)
{
	box(cr, 0, 0, W_, TB_H, 0, P.side, 1); hline(cr, 0, TB_H - 1, W_);
	cairo_surface_t *ic = pk_app_icon(32); cairo_set_source_surface(cr, ic, 14, 12); cairo_paint(cr); cairo_surface_destroy(ic);
	txt(cr, 54, 20, 15, 1, P.text, _("封包分析器")); txt(cr, 54, 38, 11, 0, P.dim, _("擷取 · 分析 · VoIP 品質"));
	double x = 190;
	pm_font(cr, 13, 0);
	const char *lo = _("開啟"), *ls = _("儲存");
	double w1 = btn_w(cr, lo), w2 = btn_w(cr, ls);
	if (button(cr, x, 10, w1, 36, lo, B_NORMAL)) do_open_dialog();
	x += w1 + 8;
	if (button(cr, x, 10, w2, 36, ls, B_NORMAL)) { if (have_data && CAP.n) do_save(1, 0); }
	x += w2 + 8;
	const char *lc = capturing ? _("■ 停止擷取") : _("● 開始擷取"); double w3 = btn_w(cr, lc) + 8;
	if (button(cr, x, 10, w3, 36, lc, capturing ? B_DANGER : B_PRIMARY)) { if (capturing) stop_capture(); else { tab = T_CAP; start_capture(); } }
	x += w3 + 14;
	pm_font(cr, 12, 0); const char *lan = _("去識別化"), *lb = _("書籤");
	double lanw = pm_textw(cr, lan), bw_ = btn_w(cr, lb), tx = W_ - (lanw + 8 + 42 + 14 + bw_ + 14) - 0, fw = tx - x - 8;
	if (fw > 140) {
		int r = input(cr, x, 10, fw - 70, 36, flt_buf, sizeof flt_buf, 1, _("顯示過濾，例如：ip.addr == 10.0.0.1 and tcp.port == 80"), flt_err[0] ? P.bad : 0);
		if (r == 2 || button(cr, x + fw - 62, 10, 62, 36, _("套用"), B_NORMAL)) { if (have_data) set_filter(flt_buf); }
		/* 即時驗證：輸入時就檢查語法 */
		if (r == 1 || (r == 0 && frames == 2)) { char er[200]; int ep; PkFilter *f = pk_filter_compile(flt_buf, er, sizeof er, &ep); if (!f && flt_buf[0]) { snprintf(flt_err, sizeof flt_err, "%s", er); flt_errpos = ep; } else flt_err[0] = 0; pk_filter_free(f); }
		if (focus_id == 1 && !modal_open) {
			if (U->key == XK_Up && nhist) { hist_pos = hist_pos + 1 < nhist ? hist_pos + 1 : nhist - 1; snprintf(flt_buf, sizeof flt_buf, "%s", flt_hist[hist_pos]); U->again = 1; }
			if (U->key == XK_Down && hist_pos >= 0) { hist_pos--; snprintf(flt_buf, sizeof flt_buf, "%s", hist_pos >= 0 ? flt_hist[hist_pos] : ""); U->again = 1; }
			if (U->key == XK_Escape) { flt_buf[0] = 0; flt_err[0] = 0; if (flt_applied[0] && have_data) set_filter(""); }
			if (U->key == XK_Tab) {                               /* 自動完成最後一個詞 */
				char *w = strrchr(flt_buf, ' '); w = w ? w + 1 : flt_buf; size_t wl = strlen(w);
				if (wl) for (int i = 0; i < pk_filter_nfields(); i++) { const char *k; const char *nm = pk_filter_field_name(i, &k); if (!strncmp(nm, w, wl)) { snprintf(w, sizeof flt_buf - (size_t)(w - flt_buf), "%s", nm); break; } }
			}
		}
	}
	txt(cr, tx + 6, 28, 12, 0, P.dim, lan);
	toggle(cr, tx + 6 + lanw + 8, 16, &anon);
	if (hov(tx + 6, 10, 110, 36) && 0) {}
	/* 書籤：跳到下一個書籤 */
	if (button(cr, W_ - bw_ - 14, 10, bw_, 36, lb, B_NORMAL) && have_data) {
		size_t n = view_n(); for (size_t k = 1; k <= n; k++) { size_t r = ((size_t)(sel_row < 0 ? 0 : sel_row) + k) % (n ? n : 1); if (CAP.rec[view_at(r)].flags & PKF_BOOK) { sel_row = (int)r; select_packet(view_at(r)); tab = T_CAP; list_scroll_px = (int)r * 22 - 100; break; } }
	}
}
static void draw_tabs(cairo_t *cr)
{
	double x = 14, y = TB_H + 6;
	for (int i = 0; i < T_N; i++) {
		pm_font(cr, 13.5, tab == i); double w = pm_textw(cr, _(tab_names[i])) + 34, h = 30;
		int sel = tab == i, hv = hov(x, y, w, h);
		if (sel) box(cr, x, y, w, h, 15, P.accent, 1); else if (hv) box(cr, x, y, w, h, 15, P.hover, 1);
		txtc(cr, x + w / 2, y + h / 2, 13.5, sel, sel ? 0xffffff : P.text, _(tab_names[i]));
		if (i == T_EXP && have_data && AN.nex) { char b[16]; snprintf(b, sizeof b, "%d", AN.nex > 999 ? 999 : AN.nex); box(cr, x + w - 30, y - 4, 26, 16, 8, P.warn, 1); txtc(cr, x + w - 17, y + 4, 10, 1, 0xffffff, b); }
		if (clk(x, y, w, h)) { tab = i; if (i == T_SET) { free(audit_txt); audit_txt = NULL; } }
		x += w + 6;
	}
	hline(cr, 0, TB_H + TAB_H + 2, W_);
}
static void draw_status(cairo_t *cr)
{
	double y = H_ - SB_H; box(cr, 0, y, W_, SB_H, 0, P.side, 1); hline(cr, 0, y, W_);
	char b[400] = "";
	if (job_busy) snprintf(b, sizeof b, job_kind == 1 ? _("載入與分析中… %d%%") : _("過濾中… %d%%"), (int)(job_prog * 100));
	else if (have_data) {
		size_t n = view_n();
		if (capturing) snprintf(b, sizeof b, _("擷取中　已收 %zu 個封包　已丟棄 %llu 個　顯示 %zu"), CAP.n, (unsigned long long)CP.drops, n);
		else snprintf(b, sizeof b, _("%zu 個封包（顯示 %zu）%s%s　%s"), CAP.n, n, CAP.dropped ? _("　核心丟棄 ") : "", CAP.dropped ? "…" : "", cur_path[0] ? cur_path : _("未儲存的擷取"));
		if (CAP.truncated)  strncat(b, _("　（檔案有損毀或超過上限，只載入一部分）"), sizeof b - strlen(b) - 1);
	} else snprintf(b, sizeof b, "%s", _("尚未開啟檔案或擷取"));
	txte(cr, 14, y + SB_H / 2, W_ - 340, 12, 0, P.dim, b);
	if (anon) txtr(cr, W_ - 14, y + SB_H / 2, 12, 1, P.purple, _("去識別化：開"));
	if (capturing && CP.drops) { char d[80]; snprintf(d, sizeof d, _("已丟棄 %llu 個封包"), (unsigned long long)CP.drops); txtr(cr, W_ - 150, y + SB_H / 2, 12, 1, P.warn, d); }
}

/* ---------------------------------------------------------------- 摘要首頁 */
static int cmp_idx_by_bytes(const void *x, const void *y) { const PkConv *a = &AN.conv[*(const int *)x], *b = &AN.conv[*(const int *)y]; uint64_t ta = a->by[0] + a->by[1], tb = b->by[0] + b->by[1]; return ta < tb ? 1 : ta > tb ? -1 : 0; }
static int cmp_hier_idx(const void *x, const void *y) { uint64_t a = AN.hier[*(const int *)x].pk, b = AN.hier[*(const int *)y].pk; return a < b ? 1 : a > b ? -1 : 0; }
static void fmt_bytes(char *o, size_t n, double v) { if (v < 1024) snprintf(o, n, "%.0f B", v); else if (v < 1048576) snprintf(o, n, "%.1f KB", v / 1024); else if (v < 1073741824.0) snprintf(o, n, "%.1f MB", v / 1048576); else snprintf(o, n, "%.2f GB", v / 1073741824.0); }
static void goto_filter(const char *e) { if (e != flt_buf) snprintf(flt_buf, sizeof flt_buf, "%s", e); /* e 常常就是 flt_buf：重疊的 snprintf 在 FORTIFY 下會變成空字串 */ tab = T_CAP; set_filter(e); }
static void stat_card(cairo_t *cr, double x, double y, double w, double h, const char *label, const char *val, unsigned col)
{
	card(cr, x, y, w, h); txt(cr, x + 16, y + 22, 12, 0, P.dim, label); txte(cr, x + 16, y + 52, w - 28, 22, 1, col, val);
}
static double draw_prep_banner(cairo_t *cr, double x, double y, double w)
{
	if (!prep_banner) return y;
	char b[900]; snprintf(b, sizeof b, _("由網路探索帶入：%s%s%s%s%s"), g_prep.iface[0] ? g_prep.iface : "", g_prep.since[0] ? _("　時間 ") : "", g_prep.since, g_prep.until[0] ? " ～ " : "", g_prep.until);
	box(cr, x, y, w, 52, 12, P.accent, 0.14); box(cr, x, y, 5, 52, 2, P.accent, 1);
	txte(cr, x + 20, y + 18, w - 40, 13, 1, P.accent, b);
	txte(cr, x + 20, y + 38, w - 40, 12, 0, P.text, g_prep.note[0] ? g_prep.note : _("已預填過濾條件。不會自動開始擷取：請先同意使用須知，再自己按「開始擷取」，或開啟已有的 pcap 檔。"));
	return y + 64;
}
static void page_summary(cairo_t *cr, double cx, double cw, double cy)
{
	double x = cx + 24, w = cw - 48, y = cy + 14;
	y = draw_prep_banner(cr, x, y, w);
	if (!have_data) {
		card(cr, x, y, w, 330);
		cairo_surface_t *ic = pk_app_icon(84); cairo_set_source_surface(cr, ic, x + w / 2 - 42, y + 24); cairo_paint(cr); cairo_surface_destroy(ic);
		txtc(cr, x + w / 2, y + 140, 20, 1, P.text, _("開啟封包檔，或開始擷取"));
		para(cr, x + 80, y + 160, w - 160, 13, P.dim, 20, _("分析 pcap／pcapng 檔，或在你有權管理的網路上擷取封包。預設只做品質與統計分析（RTP 的抖動、遺失、MOS 估計、SIP 呼叫流程）；不會把通話還原成可聽的聲音。"), 1);
		double bw1 = 150, bw2 = 150, bx = x + w / 2 - (bw1 + bw2 + 12) / 2;
		if (button(cr, bx, y + 234, bw1, 40, _("開啟檔案…"), B_PRIMARY)) do_open_dialog();
		if (button(cr, bx + bw1 + 12, y + 234, bw2, 40, _("開始擷取"), B_NORMAL)) { tab = T_CAP; if (!nifs) load_ifaces(); }
		if (priv_mode == -2) priv_mode = pk_priv_mode();
		const char *pm = priv_mode == 0 ? _("擷取權限：可用（輔助程式已有權限）") : priv_mode == 1 ? _("擷取權限：按「開始擷取」時會向系統要求管理員權限（pkexec）") : _("沒有擷取權限：無法擷取，但仍可開啟已有的 pcap 檔做分析。管理員可執行 setcap cap_net_raw+ep 授權輔助程式。");
		txtc(cr, x + w / 2, y + 296, 12, 0, priv_mode < 0 ? P.warn : P.dim, pm);
		return;
	}
	int nbad = 0, nwarn = 0; for (int i = 0; i < AN.nrtp; i++) { if (AN.rtp[i]->lamp == 2) nbad++; else if (AN.rtp[i]->lamp == 1) nwarn++; }
	int nex = AN.nex, sev = nbad ? 3 : (nwarn || nex) ? 2 : 1;
	unsigned bc = sev == 3 ? P.bad : sev == 2 ? P.warn : P.good;
	box(cr, x, y, w, 72, 14, bc, 1); cairo_arc(cr, x + 38, y + 36, 24, 0, 7); fillc(cr, 0xffffff, 1); cairo_fill(cr); lamp(cr, sev == 3 ? 2 : sev == 2 ? 1 : 0, x + 38, y + 36, 15);
	char t1[200], t2[300];
	if (sev == 1) { snprintf(t1, sizeof t1, "%s", _("這份擷取看起來正常")); snprintf(t2, sizeof t2, "%s", _("沒有專家警告，也沒有品質不佳的 RTP 串流。")); }
	else if (sev == 3) { snprintf(t1, sizeof t1, _("有 %d 條 RTP 串流品質不佳"), nbad); snprintf(t2, sizeof t2, _("另有 %d 項專家警告。到 VoIP 頁看遺失、抖動與建議。"), nex); }
	else { snprintf(t1, sizeof t1, _("有 %d 項專家警告、%d 條 RTP 串流需要注意"), nex, nwarn); snprintf(t2, sizeof t2, "%s", _("到專家資訊頁看哪些封包有問題。")); }
	txt(cr, x + 70, y + 26, 17, 1, 0xffffff, t1); txte(cr, x + 70, y + 50, w - 90, 13, 0, 0xffffff, t2);
	y += 88;
	double cw5 = (w - 4 * 12) / 5; char v[5][60]; char dur[40];
	double ds = (double)(AN.t1 - AN.t0) / 1e9; if (ds < 60) snprintf(dur, sizeof dur, "%.2f s", ds); else snprintf(dur, sizeof dur, "%d:%02d:%02d", (int)ds / 3600, (int)ds / 60 % 60, (int)ds % 60);
	snprintf(v[0], 60, "%zu", CAP.n); fmt_bytes(v[1], 60, (double)AN.tot_bytes); snprintf(v[2], 60, "%s", dur); snprintf(v[3], 60, "%d", AN.nconv); snprintf(v[4], 60, "%d", AN.ncall);
	const char *lb[5] = { _("封包數"), _("資料量"), _("持續時間"), _("對話數"), _("VoIP 呼叫") };
	for (int i = 0; i < 5; i++) { stat_card(cr, x + i * (cw5 + 12), y, cw5, 76, lb[i], v[i], P.text); if (clk(x + i * (cw5 + 12), y, cw5, 76)) tab = i == 3 ? T_STAT : i == 4 ? T_VOIP : tab; }
	y += 88;
	char t0[40], t1s[40]; pk_ts_str(AN.t0, t0, sizeof t0); pk_ts_str(AN.t1, t1s, sizeof t1s);
	{ char b[200]; snprintf(b, sizeof b, _("時間範圍：%s ～ %s"), t0, t1s); txt(cr, x, y + 6, 12, 0, P.dim, b); }
	y += 22;
	double colw = (w - 24) / 3, ch = H_ - SB_H - y - 18; if (ch < 260) ch = 260;
	/* 協定分布 */
	card(cr, x, y, colw, ch); txt(cr, x + 16, y + 24, 14, 1, P.text, _("協定分布"));
	int ids[PKP_N]; for (int i = 0; i < PKP_N; i++) ids[i] = i; ids[PKP_FRAME] = PKP_N - 1; AN.hier[PKP_N - 1].pk = 0;
	qsort(ids, PKP_N, sizeof ids[0], cmp_hier_idx);
	uint64_t mx = AN.hier[ids[0]].pk ? AN.hier[ids[0]].pk : 1;
	for (int i = 0, k = 0; i < PKP_N && k < 9; i++) { int id = ids[i]; if (!AN.hier[id].pk) break; double yy = y + 54 + k * 34;
		txt(cr, x + 16, yy + 6, 12.5, 0, P.text, pk_proto_name(id)); box(cr, x + 100, yy, colw - 190, 12, 6, P.hover, 1); box(cr, x + 100, yy, (colw - 190) * (double)AN.hier[id].pk / (double)mx, 12, 6, P.accent, 1);
		char b[40]; snprintf(b, sizeof b, "%llu", (unsigned long long)AN.hier[id].pk); txtr(cr, x + colw - 16, yy + 6, 12, 0, P.dim, b);
		char fe[40]; snprintf(fe, sizeof fe, "%s", id == PKP_DATA ? "data" : id == PKP_IP ? "ip" : id == PKP_IPV6 ? "ipv6" : id == PKP_ETH ? "eth" : id == PKP_ICMP6 ? "icmpv6" : id == PKP_DHCP6 ? "dhcpv6" : id == PKP_LLMNR ? "llmnr" : id == PKP_SRTP ? "srtp" : id == PKP_VXLAN ? "vxlan" : id == PKP_WG ? "wg" : id == PKP_OTHER || id == PKP_80211 ? "" : pk_proto_name(id));
		for (char *c = fe; *c; c++) *c = (char)tolower((unsigned char)*c);
		if (fe[0] && clk(x + 8, yy - 8, colw - 16, 30)) goto_filter(fe);
		k++; }
	/* 主要對話 */
	double x2 = x + colw + 12; card(cr, x2, y, colw, ch); txt(cr, x2 + 16, y + 24, 14, 1, P.text, _("主要對話"));
	int *ci = malloc((size_t)(AN.nconv + 1) * sizeof *ci); for (int i = 0; i < AN.nconv; i++) ci[i] = i; qsort(ci, (size_t)AN.nconv, sizeof *ci, cmp_idx_by_bytes);
	for (int k = 0; k < AN.nconv && k < 7; k++) {
		PkConv *c = &AN.conv[ci[k]]; double yy = y + 48 + k * 42; char a[48], b[48], l[160], r[40];
		pk_ip_str(c->af, c->a, a, sizeof a); pk_ip_str(c->af, c->b, b, sizeof b);
		if (c->pa || c->pb) snprintf(l, sizeof l, "%s:%u ↔ %s:%u", a, c->pa, b, c->pb); else snprintf(l, sizeof l, "%s ↔ %s", a, b); fmt_bytes(r, sizeof r, (double)(c->by[0] + c->by[1]));
		if (hov(x2 + 6, yy - 2, colw - 12, 40)) box(cr, x2 + 6, yy - 2, colw - 12, 40, 8, P.hover, 1);
		txte(cr, x2 + 16, yy + 10, colw - 100, 12.5, 0, P.text, l);
		char sub[100]; snprintf(sub, sizeof sub, "%s　%llu %s", c->proto == 6 ? "TCP" : c->proto == 17 ? "UDP" : "IP", (unsigned long long)(c->pk[0] + c->pk[1]), _("封包"));
		txt(cr, x2 + 16, yy + 28, 11, 0, P.dim, sub); txtr(cr, x2 + colw - 16, yy + 10, 12, 1, P.dim, r);
		if (has_netscan && c->af == 4) { char lk[80]; snprintf(lk, sizeof lk, "%s", _("在網路探索中查看")); pm_font(cr, 11, 0); double lw = pm_textw(cr, lk); txt(cr, x2 + colw - 16 - lw, yy + 28, 11, 0, P.accent, lk);
			if (clk(x2 + colw - 20 - lw, yy + 18, lw + 8, 20)) { char ip[48]; pk_ip_str(4, c->a, ip, sizeof ip); netscan_cmd("--show-device", ip); continue; } }
		if (clk(x2 + 6, yy - 2, colw - 12, 40)) { char e[300]; if (c->pa || c->pb) snprintf(e, sizeof e, "ip.addr == %s and ip.addr == %s and %s.port == %u and %s.port == %u", a, b, c->proto == 6 ? "tcp" : "udp", c->pa, c->proto == 6 ? "tcp" : "udp", c->pb); else snprintf(e, sizeof e, "ip.addr == %s and ip.addr == %s", a, b); goto_filter(e); }
	}
	free(ci);
	/* 專家警告與 RTP 品質 */
	double x3 = x2 + colw + 12; card(cr, x3, y, colw, ch / 2 - 6); txt(cr, x3 + 16, y + 24, 14, 1, P.text, _("專家警告"));
	int row = 0;
	for (int k = 0; k < 16 && row < 5; k++) if (AN.ex_counts[k]) { double yy = y + 48 + row * 26; lamp(cr, k == 5 || k == 6 || k == 7 ? 2 : 1, x3 + 24, yy + 6, 7); txte(cr, x3 + 40, yy + 6, colw - 100, 12.5, 0, P.text, pk_expert_name(1 << k)); char b[16]; snprintf(b, sizeof b, "%d", AN.ex_counts[k]); txtr(cr, x3 + colw - 16, yy + 6, 12.5, 1, P.dim, b); if (clk(x3 + 8, yy - 6, colw - 16, 24)) tab = T_EXP; row++; }
	if (!row) { lamp(cr, 0, x3 + 24, y + 56, 8); txt(cr, x3 + 42, y + 56, 12.5, 0, P.dim, _("沒有專家警告")); }
	double y4 = y + ch / 2 + 6; card(cr, x3, y4, colw, ch / 2 - 6); txt(cr, x3 + 16, y4 + 24, 14, 1, P.text, _("RTP 串流品質"));
	if (!AN.nrtp) txt(cr, x3 + 16, y4 + 56, 12.5, 0, P.dim, _("沒有 RTP 串流"));
	int *ri = malloc((size_t)(AN.nrtp + 1) * sizeof *ri); for (int i = 0; i < AN.nrtp; i++) ri[i] = i;
	for (int i = 0; i < AN.nrtp; i++) for (int j = i + 1; j < AN.nrtp; j++) if (AN.rtp[ri[j]]->mos < AN.rtp[ri[i]]->mos) { int t = ri[i]; ri[i] = ri[j]; ri[j] = t; }
	for (int k = 0; k < AN.nrtp && k < 4; k++) { PkRtp *s = AN.rtp[ri[k]]; double yy = y4 + 46 + k * 30; char a[48], b[120]; pk_ip_str(s->af, s->sip, a, sizeof a); snprintf(b, sizeof b, "%s → #%d　%s", a, s->id, s->codec);
		lamp(cr, s->lamp, x3 + 24, yy + 8, 8); txte(cr, x3 + 42, yy + 8, colw - 120, 12, 0, P.text, b); char m[40]; snprintf(m, sizeof m, "MOS %.2f", s->mos); txtr(cr, x3 + colw - 16, yy + 8, 12, 1, lamp_col(s->lamp), m);
		if (clk(x3 + 8, yy - 6, colw - 16, 28)) { tab = T_VOIP; voip_sub = 1; sel_rtp = s->id; } }
	free(ri);
}

/* ---------------------------------------------------------------- 擷取頁：設定卡與三窗格 */
static int tail_follow = 1;
static void page_capture_setup(cairo_t *cr, double cx, double cw, double cy)
{
	double x = cx + 24, w = cw - 48, y = cy + 18;
	if (!nifs) load_ifaces();
	y = draw_prep_banner(cr, x, y, w);
	card(cr, x, y, w, 520);
	txt(cr, x + 20, y + 28, 16, 1, P.text, _("開始擷取")); txt(cr, x + 20, y + 52, 12, 0, P.dim, _("選一張網卡；擷取需要管理員權限，只讀取封包，不會送出任何封包。"));
	for (int i = 0; i < nifs && i < 7; i++) {
		double yy = y + 74 + i * 40; int sel = sel_if == i;
		box(cr, x + 20, yy, w - 40, 36, 9, sel ? P.sel : hov(x + 20, yy, w - 40, 36) ? P.hover : P.card, 1);
		if (sel) { fillc(cr, P.accent, 1); cairo_rectangle(cr, x + 20, yy + 6, 3, 24); cairo_fill(cr); }
		lamp(cr, !strncmp(IFS[i].state, "up", 2) ? 0 : 1, x + 40, yy + 18, 6);
		txt(cr, x + 58, yy + 18, 13.5, 1, P.text, IFS[i].name);
		char b[400]; snprintf(b, sizeof b, "%s　%s%s　%s　%s", IFS[i].state, IFS[i].speed[0] && strcmp(IFS[i].speed, "-") ? IFS[i].speed : "", IFS[i].speed[0] && strcmp(IFS[i].speed, "-") ? " Mb/s" : "", IFS[i].mac, IFS[i].addrs);
		txte(cr, x + 170, yy + 18, w - 220, 12, 0, P.dim, b);
		if (clk(x + 20, yy, w - 40, 36)) sel_if = i;
	}
	double y2 = y + 74 + (nifs < 7 ? nifs : 7) * 40 + 14;
	txt(cr, x + 20, y2 + 12, 12, 1, P.dim, _("擷取過濾（BPF，可留空）"));
	int r = input(cr, x + 20, y2 + 26, w - 40, 36, cap_bpf, sizeof cap_bpf, 2, _("例如：host 10.0.0.5 and port 5060"), 0);
	char er[200] = ""; if (cap_bpf[0]) { PkBpfInsn pr[400]; if (pk_bpf_compile(cap_bpf, pr, 400, er, sizeof er) < 0) txt(cr, x + 20, y2 + 76, 12, 0, P.bad, er); }
	(void)r;
	double y3 = y2 + 92;
	checkbox(cr, x + 20, y3, _("混雜模式（接收不是給本機的封包；預設關）"), &set_promisc, 0);
	static const char *rl[] = { N_("64 MB"), N_("256 MB"), N_("1 GB") }; int rv = set_ring_mb <= 64 ? 0 : set_ring_mb <= 256 ? 1 : 2;
	txt(cr, x + 20, y3 + 46, 12, 0, P.dim, _("環形緩衝（只保留最後這麼多資料）")); if (segment(cr, x + 300, y3 + 32, 30, rl, 3, &rv)) set_ring_mb = rv == 0 ? 64 : rv == 1 ? 256 : 1024;
	para(cr, x + 20, y3 + 74, w - 40, 12, P.dim, 18, _("擷取範圍：在交換式網路上，預設只看得到進出本機的流量與廣播／多播；要看整段網路需要交換器的鏡像埠或混雜模式。擷取他人的通訊可能違法，請只在你有權管理或已取得授權的網路上使用。"), 1);
	double by = y3 + 134;
	if (button(cr, x + 20, by, 150, 40, _("● 開始擷取"), B_PRIMARY)) start_capture();
	if (button(cr, x + 182, by, 130, 40, _("重新整理網卡"), B_NORMAL)) { nifs = 0; load_ifaces(); }
	if (cap_err[0]) para(cr, x + 330, by - 2, w - 360, 12, P.bad, 18, cap_err, 1);
	if (priv_mode == -2) priv_mode = pk_priv_mode();
	if (priv_mode < 0) para(cr, x + 330, by - 2, w - 360, 12, P.warn, 18, _("沒有擷取權限：無法擷取。仍可「開啟」已有的 pcap 檔做分析。管理員可執行 setcap cap_net_raw+ep 授權輔助程式，或安裝 pkexec。"), 1);
}

static const char *COLN[7] = { N_("編號"), N_("時間"), N_("來源"), N_("目的"), N_("協定"), N_("長度"), N_("資訊") };
static void list_cols(double w, double *cx, double *cwid)
{
	double fw[6] = { 70, 120, 150, 150, 84, 62 }, x = 0;
	for (int i = 0; i < 6; i++) { cx[i] = x; cwid[i] = fw[i]; x += fw[i]; }
	cx[6] = x; cwid[6] = w - x > 120 ? w - x : 120;
}
static void draw_list(cairo_t *cr, double x0, double y0, double w, double h)
{
	size_t n = view_n(); const double RH = 22, HH = 26;
	card(cr, x0, y0, w, h);
	cairo_save(cr); pm_rrect(cr, x0, y0, w, h, 11, 11); cairo_clip(cr);
	double cx_[7], cw_[7]; list_cols(w - 12, cx_, cw_);
	box(cr, x0, y0, w, HH, 0, P.side, 1);
	for (int i = 0; i < 7; i++) {
		char lb[40]; snprintf(lb, sizeof lb, "%s%s", _(COLN[i]), i < 6 && sort_col == i ? (sort_desc ? " ▼" : " ▲") : ""); txte(cr, x0 + 8 + cx_[i], y0 + HH / 2, cw_[i] - 10, 12, 1, P.dim, lb);
		if (i < 6 && clk(x0 + cx_[i], y0, cw_[i], HH) && !job_busy) { if (sort_col == i) sort_desc = !sort_desc; else { sort_col = i; sort_desc = 0; } view_sort(); }
	}
	hline(cr, x0, y0 + HH, w);
	double ly = y0 + HH + 1, lh = h - HH - 2; int vis = (int)(lh / RH);
	double maxs = (double)n * RH - lh; if (maxs < 0) maxs = 0;
	if (inside(x0, y0, w, h) && !modal_open && wheel_) { list_scroll_px += wheel_ * 66; if (wheel_ < 0) tail_follow = 0; }
	if (capturing && tail_follow) list_scroll_px = (int)maxs;
	if (list_scroll_px < 0) list_scroll_px = 0; if (list_scroll_px > maxs) { list_scroll_px = (int)maxs; if (capturing) tail_follow = 1; }
	int first = (int)(list_scroll_px / RH); double off = list_scroll_px - first * RH;
	pthread_mutex_lock(&CAP.mu);
	cairo_save(cr); cairo_rectangle(cr, x0, ly, w, lh); cairo_clip(cr);
	PkDis d; char ts[40], s[64], dd[64], ln[16], no[16]; uint64_t t0 = AN.t0 ? AN.t0 : (CAP.n ? CAP.rec[0].ts : 0);
	if (ref_pkt >= 0 && (size_t)ref_pkt < CAP.n) t0 = CAP.rec[ref_pkt].ts;
	for (int r = first; r <= first + vis + 1 && (size_t)r < n; r++) {
		double yy = ly + (r - first) * RH - off; uint32_t idx = view_at((size_t)r);
		if (idx >= CAP.n) break;
		pk_dissect(&AN.reg, &CAP.rec[idx], pk_data(&CAP, idx), &d, NULL);
		uint16_t ex = idx < AN.nmeta ? AN.meta[idx].ex : 0;
		unsigned bgc = rule_col(rule_of(&d, ex)); int selr = sel_pkt == (int64_t)idx;
		if (selr) box(cr, x0, yy, w, RH, 0, P.sel, 1); else if (bgc) box(cr, x0, yy, w, RH, 0, bgc, 1); else if (hov(x0, yy, w - 12, RH)) box(cr, x0, yy, w, RH, 0, P.hover, 1);
		double ds = ((double)CAP.rec[idx].ts - (double)t0) / 1e9; snprintf(ts, sizeof ts, "%.6f", ds);
		pk_ip_str(d.af, d.sip, s, sizeof s); pk_ip_str(d.af, d.dip, dd, sizeof dd);
		if (!d.af) { if (d.layers & PL_ETH) { pk_mac_str(d.smac, s, sizeof s); pk_mac_str(d.dmac, dd, sizeof dd); } else { s[0] = dd[0] = 0; } }
		snprintf(no, sizeof no, "%zu", (size_t)idx + 1 + CAP.base); snprintf(ln, sizeof ln, "%u", d.len);
		unsigned tc = P.text; double yc = yy + RH / 2;
		if (CAP.rec[idx].flags & PKF_BOOK) txt(cr, x0 + 3, yc, 11, 1, P.warn, "★");
		txte(cr, x0 + 14 + cx_[0], yc, cw_[0] - 12, 12, (CAP.rec[idx].flags & PKF_MARK) != 0, tc, no);
		txte(cr, x0 + 8 + cx_[1], yc, cw_[1] - 10, 12, 0, tc, (int64_t)idx == ref_pkt ? "*REF*" : ts);
		txte(cr, x0 + 8 + cx_[2], yc, cw_[2] - 10, 12, 0, tc, s); txte(cr, x0 + 8 + cx_[3], yc, cw_[3] - 10, 12, 0, tc, dd);
		txte(cr, x0 + 8 + cx_[4], yc, cw_[4] - 10, 12, 1, tc, pk_proto_name(d.proto)); txte(cr, x0 + 8 + cx_[5], yc, cw_[5] - 10, 12, 0, tc, ln);
		char info[260]; snprintf(info, sizeof info, "%s", d.info); if (ex) { for (int k = 0; k < 16; k++) if (ex & (1 << k)) { char t[80]; snprintf(t, sizeof t, "  [%s]", pk_expert_name(1 << k)); strncat(info, t, sizeof info - strlen(info) - 1); break; } }
		if (CAP.ncom && pk_comment_get(&CAP, idx)) { strncat(info, "  ✎", sizeof info - strlen(info) - 1); }
		txte(cr, x0 + 8 + cx_[6], yc, cw_[6] - 12, 12, 0, ex ? P.bad : tc, info);
		if (clk(x0, yy, w - 12, RH) && yy >= ly - 1) { sel_row = r; select_packet(idx); }
		if (rc_flag && rc_x >= x0 && rc_x < x0 + w - 12 && rc_y >= yy && rc_y < yy + RH && rc_y >= ly) { rc_flag = 0; if (sel_pkt != (int64_t)idx) { sel_row = r; select_packet(idx); } packet_menu(rc_x, rc_y); }
	}
	pthread_mutex_unlock(&CAP.mu);
	cairo_restore(cr);
	if (maxs > 0) { double th = lh * lh / (lh + maxs); if (th < 24) th = 24; box(cr, x0 + w - 8, ly + (lh - th) * list_scroll_px / maxs, 5, th, 2.5, P.line, 1); }
	if (!n) txtc(cr, x0 + w / 2, y0 + h / 2, 14, 0, P.dim, have_data && flt_applied[0] ? _("沒有符合過濾的封包") : _("等待封包…"));
	cairo_restore(cr);
}
static int key_nav(size_t n, int vis)
{
	if (focus_id || modal_open || !n || !U->key) return 0;
	int d = 0; KeySym k = U->key;
	if (k == XK_Down) d = 1; else if (k == XK_Up) d = -1; else if (k == XK_Next) d = vis; else if (k == XK_Prior) d = -vis; else if (k == XK_Home) d = -1000000000; else if (k == XK_End) d = 1000000000; else return 0;
	long r = (sel_row < 0 ? 0 : sel_row) + d; if (sel_row < 0 && d > 0) r = 0; if (r < 0) r = 0; if (r >= (long)n) r = (long)n - 1;
	sel_row = (int)r; select_packet(view_at((size_t)r)); tail_follow = 0;
	if (r * 22 < list_scroll_px) list_scroll_px = (int)r * 22; if (r * 22 > list_scroll_px + (vis - 1) * 22) list_scroll_px = (int)(r - vis + 2) * 22;
	return 1;
}
static void draw_details(cairo_t *cr, double x0, double y0, double w, double h)
{
	card(cr, x0, y0, w, h); cairo_save(cr); pm_rrect(cr, x0, y0, w, h, 11, 11); cairo_clip(cr);
	if (sel_pkt < 0 || !DT.n) { txtc(cr, x0 + w / 2, y0 + h / 2, 13, 0, P.dim, _("選一個封包，這裡會逐層展開")); cairo_restore(cr); return; }
	const double RH = 20; int skip_depth = -1; double yy = y0 + 6 - detail_scroll; int shown = 0;
	if (inside(x0, y0, w, h) && !modal_open && wheel_) detail_scroll += wheel_ * 60;
	for (int i = 0; i < DT.n; i++) {
		PkField *f = &DT.f[i];
		if (skip_depth >= 0 && f->depth > skip_depth) continue; skip_depth = -1;
		int has_kids = i + 1 < DT.n && DT.f[i + 1].depth > f->depth;
		if (collapsed[i] && has_kids) skip_depth = f->depth;
		shown++;
		if (yy + RH >= y0 && yy < y0 + h) {
			int selr = sel_field == i; double xx = x0 + 10 + f->depth * 16;
			if (selr) box(cr, x0 + 2, yy, w - 4, RH, 5, P.sel, 1); else if (hov(x0, yy, w, RH)) box(cr, x0 + 2, yy, w - 4, RH, 5, P.hover, 1);
			if (has_kids) { fillc(cr, P.dim, 1); cairo_move_to(cr, xx, yy + 5); if (collapsed[i]) { cairo_line_to(cr, xx + 7, yy + 10); cairo_line_to(cr, xx, yy + 15); } else { cairo_line_to(cr, xx + 8, yy + 5); cairo_line_to(cr, xx + 4, yy + 12); } cairo_close_path(cr); cairo_fill(cr); }
			txte(cr, xx + 14, yy + RH / 2, w - xx + x0 - 24, 12.5, f->depth == 0 || has_kids, f->depth == 0 ? P.accent : P.text, f->text);
			if (clk(x0 + 2, yy, w - 4, RH)) { sel_field = i; if (has_kids && mx_ < xx + 14) collapsed[i] = !collapsed[i]; hex_off = f->off; hex_len = f->len; if (hex_off >= 0) { int row = hex_off / 16; if (row * 16 < hex_scroll || row * 16 > hex_scroll + 120) hex_scroll = row * 16; } }
			if (rc_flag && rc_x >= x0 && rc_x < x0 + w && rc_y >= yy && rc_y < yy + RH) {
				rc_flag = 0; sel_field = i; hex_off = f->off; hex_len = f->len;
				static MenuItem m[8]; int n = 0;
				if (f->key[0] && f->fv[0]) { m[n++] = (MenuItem){ N_("套用為過濾：選取"), m_flt, { .i = 0 } }; m[n++] = (MenuItem){ N_("套用為過濾：不是選取"), m_flt, { .i = 1 } }; m[n++] = (MenuItem){ N_("套用為過濾：且選取"), m_flt, { .i = 2 } }; m[n++] = (MenuItem){ N_("套用為過濾：或選取"), m_flt, { .i = 3 } }; }
				m[n++] = (MenuItem){ N_("複製：欄位文字"), m_copy_field, { .i = 0 } }; if (f->fv[0]) m[n++] = (MenuItem){ N_("複製：值"), m_copy_field, { .i = 1 } };
				U->mx = rc_x + 22; U->my = rc_y + 12; pm_ui_menu(U, m, n);
			}
		}
		yy += RH;
	}
	double total = shown * RH + 12; if (detail_scroll < 0) detail_scroll = 0; if (detail_scroll > total - h && total > h) detail_scroll = (int)(total - h); if (total <= h) detail_scroll = 0;
	cairo_restore(cr);
}
static void draw_hex(cairo_t *cr, double x0, double y0, double w, double h)
{
	card(cr, x0, y0, w, h); cairo_save(cr); pm_rrect(cr, x0, y0, w, h, 11, 11); cairo_clip(cr);
	if (sel_pkt < 0) { txtc(cr, x0 + w / 2, y0 + h / 2, 13, 0, P.dim, _("十六進位與 ASCII 視圖")); cairo_restore(cr); return; }
	const uint8_t *p = pk_data(&CAP, (size_t)sel_pkt); size_t n = CAP.rec[sel_pkt].cap; const double RH = 17;
	if (inside(x0, y0, w, h) && !modal_open && wheel_) hex_scroll += wheel_ * 51;
	double total = (double)((n + 15) / 16) * RH + 10; if (hex_scroll < 0) hex_scroll = 0; if (total > h && hex_scroll > total - h) hex_scroll = (int)(total - h); if (total <= h) hex_scroll = 0;
	mono(cr, 12); double cw1 = 7.25;
	for (size_t row = 0; row * 16 < n; row++) {
		double yy = y0 + 6 + (double)row * RH - hex_scroll; if (yy + RH < y0 || yy > y0 + h) continue;
		char b[12]; snprintf(b, sizeof b, "%04zx", row * 16); fillc(cr, P.dim, 1); cairo_move_to(cr, x0 + 12, yy + 12); cairo_show_text(cr, b);
		for (int j = 0; j < 16 && row * 16 + (size_t)j < n; j++) {
			size_t o = row * 16 + (size_t)j; double hx = x0 + 62 + j * cw1 * 3 + (j >= 8 ? 8 : 0), ax = x0 + 62 + 16 * cw1 * 3 + 24 + j * cw1;
			int hi = hex_off >= 0 && (int)o >= hex_off && (int)o < hex_off + (hex_len > 0 ? hex_len : 0);
			if (hi) { box(cr, hx - 2, yy, cw1 * 2 + 4, RH - 1, 3, P.accent, 0.85); box(cr, ax - 1, yy, cw1 + 2, RH - 1, 3, P.accent, 0.85); }
			char t[4]; snprintf(t, sizeof t, "%02x", p[o]); fillc(cr, hi ? 0xffffff : P.text, 1); cairo_move_to(cr, hx, yy + 12); cairo_show_text(cr, t);
			char a[2] = { isprint(p[o]) ? (char)p[o] : '.', 0 }; cairo_move_to(cr, ax, yy + 12); cairo_show_text(cr, a);
		}
	}
	cairo_restore(cr);
}
static void page_capture(cairo_t *cr, double cx, double cw, double cy, double ch)
{
	if (!have_data || (!capturing && !CAP.n && !cap_ever && !job_busy)) { page_capture_setup(cr, cx, cw, cy); return; }
	double x = cx + 12, w = cw - 24, y = cy + 10, h = ch - 20;
	double h1 = h * split1, h2 = h * (split2 - split1) , h3 = h - h1 - h2 - 12;
	/* 分隔線拖曳 */
	double sy1 = y + h1 + 2, sy2 = y + h1 + 6 + h2;
	if (U->down && !drag_split && !modal_open) { if (fabs(my_ - (y + h1 + 3)) < 5 && mx_ > x && mx_ < x + w) drag_split = 1; else if (fabs(my_ - (y + h1 + h2 + 9)) < 5 && mx_ > x && mx_ < x + w) drag_split = 2; }
	if (!U->down) drag_split = 0;
	if (drag_split == 1) { split1 = CLAMP((my_ - y) / h, 0.15, split2 - 0.12); U->again = 1; }
	if (drag_split == 2) { split2 = CLAMP((my_ - y) / h, split1 + 0.12, 0.92); U->again = 1; }
	(void)sy1; (void)sy2;
	draw_list(cr, x, y, w, h1);
	if (sel_pkt >= 0 && 0) {}
	draw_details(cr, x, y + h1 + 6, w, h2); draw_hex(cr, x, y + h1 + h2 + 12, w, h3);
	key_nav(view_n(), (int)((h1 - 28) / 22));
	if (hov(x, y + h1 - 1, w, 8) || hov(x, y + h1 + h2 + 5, w, 8)) {}
	if (job_busy) { box(cr, x, y, w, h, 12, P.bg, 0.55); double bw = 320; card(cr, x + w / 2 - bw / 2, y + h / 2 - 30, bw, 60); box(cr, x + w / 2 - bw / 2 + 20, y + h / 2 + 8, bw - 40, 8, 4, P.hover, 1); box(cr, x + w / 2 - bw / 2 + 20, y + h / 2 + 8, (bw - 40) * job_prog, 8, 4, P.accent, 1); txtc(cr, x + w / 2, y + h / 2 - 8, 13, 1, P.text, job_kind == 1 ? _("載入與分析中…") : _("過濾中…")); }
}

/* ---------------------------------------------------------------- 統計頁 */
static void io_compute(void)
{
	free(io_bins); io_bins = NULL; io_n = 0; io_dirty = 0;
	if (!have_data || !CAP.n) return;
	double span = (double)(AN.t1 - AN.t0) / 1e9; if (span <= 0) span = 1;
	int nb = 200; double bw = span / nb; if (bw < 0.001) { bw = 0.001; nb = (int)(span / bw) + 1; if (nb > 2000) nb = 2000; }
	io_bins = calloc((size_t)nb + 1, sizeof(double)); io_n = nb;
	pk_filter_free(IOF); IOF = io_filter[0] ? pk_filter_compile(io_filter, NULL, 0, NULL) : NULL;
	PkDis *d = malloc(sizeof *d);
	for (size_t i = 0; i < CAP.n; i++) {
		if (IOF) { pk_dissect(&AN.reg, &CAP.rec[i], pk_data(&CAP, i), d, NULL); if (!pk_filter_eval(IOF, d)) continue; }
		int b = (int)(((double)(CAP.rec[i].ts - AN.t0) / 1e9) / bw); if (b >= nb) b = nb - 1; if (b < 0) b = 0;
		io_bins[b] += io_metric == 0 ? 1.0 / bw : io_metric == 1 ? CAP.rec[i].len * 8.0 / bw : CAP.rec[i].len / bw;
	}
	free(d);
}
static void chart_axes(cairo_t *cr, double x, double y, double w, double h, double ymax, const char *unit, double t_lo, double t_hi)
{
	pm_font(cr, 11, 0);
	for (int i = 0; i <= 4; i++) { double yy = y + h - h * i / 4; fillc(cr, P.line, 0.7); cairo_rectangle(cr, x, yy, w, 1); cairo_fill(cr); char b[40]; double v = ymax * i / 4; snprintf(b, sizeof b, v >= 1e6 ? "%.1fM" : v >= 1e3 ? "%.1fk" : v >= 10 ? "%.0f" : "%.1f", v >= 1e6 ? v / 1e6 : v >= 1e3 ? v / 1e3 : v); txtr(cr, x - 6, yy, 11, 0, P.dim, b); }
	for (int i = 0; i <= 5; i++) { char b[40]; snprintf(b, sizeof b, "%.1fs", t_lo + (t_hi - t_lo) * i / 5); txtc(cr, x + w * i / 5, y + h + 14, 11, 0, P.dim, b); }
	txt(cr, x, y - 10, 11, 0, P.dim, unit);
}
static void trow_hdr(cairo_t *cr, double x, double y, double w, int n, const double *cx, const double *cw, const char *const *lb)
{
	box(cr, x, y, w, 28, 0, P.side, 1);
	for (int i = 0; i < n; i++) txte(cr, x + 10 + cx[i], y + 14, cw[i] - 12, 12, 1, P.dim, lb[i]);
	hline(cr, x, y + 28, w);
}
static void stat_apply(const Arg *a) { goto_filter(flt_buf); }
static void stat_menu_conv(int ci, int x, int y)
{
	static MenuItem m[6]; int n = 0; static char ip0[48], ip1[48]; PkConv *c = &AN.conv[ci];
	pk_ip_str(c->af, c->a, ip0, sizeof ip0); pk_ip_str(c->af, c->b, ip1, sizeof ip1);
	if (c->pa || c->pb) snprintf(flt_buf, sizeof flt_buf, "ip.addr == %s and ip.addr == %s and %s.port == %u and %s.port == %u", ip0, ip1, c->proto == 6 ? "tcp" : "udp", c->pa, c->proto == 6 ? "tcp" : "udp", c->pb); else snprintf(flt_buf, sizeof flt_buf, "ip.addr == %s and ip.addr == %s", ip0, ip1);
	m[n++] = (MenuItem){ N_("套用為過濾"), stat_apply, { 0 } };
	if (has_netscan && c->af == 4) { m[n++] = (MenuItem){ N_("在網路探索中查看這台設備（來源）"), m_ns_dev, { .s = ip0 } }; m[n++] = (MenuItem){ N_("在網路探索中查看這台設備（目的）"), m_ns_dev, { .s = ip1 } }; }
	U->mx = x + 22; U->my = y + 12; pm_ui_menu(U, m, n);
}
static void stat_menu_end(int ei, int x, int y)
{
	static MenuItem m[4]; int n = 0; static char ip0[48]; PkEnd *e = &AN.end[ei]; pk_ip_str(e->af, e->a, ip0, sizeof ip0);
	snprintf(flt_buf, sizeof flt_buf, "%s.addr == %s", e->af == 4 ? "ip" : "ipv6", ip0);
	m[n++] = (MenuItem){ N_("套用為過濾"), stat_apply, { 0 } };
	if (has_netscan && e->af == 4) m[n++] = (MenuItem){ N_("在網路探索中查看這台設備"), m_ns_dev, { .s = ip0 } };
	U->mx = x + 22; U->my = y + 12; pm_ui_menu(U, m, n);
}
static void page_stats(cairo_t *cr, double cx, double cw, double cy, double ch)
{
	double x = cx + 24, w = cw - 48, y = cy + 14;
	static const char *subs[] = { N_("對話"), N_("端點"), N_("協定階層"), N_("封包長度"), N_("I/O 圖") };
	segment(cr, x, y, 34, subs, 5, &stat_sub); y += 46;
	if (!have_data) { txtc(cr, cx + cw / 2, cy + ch / 2, 14, 0, P.dim, _("先開啟檔案或開始擷取")); return; }
	double h = cy + ch - y - 12;
	card(cr, x, y, w, h); cairo_save(cr); pm_rrect(cr, x, y, w, h, 11, 11); cairo_clip(cr);
	if (inside(x, y, w, h) && !modal_open && wheel_) stat_scroll += wheel_ * 66;
	if (stat_scroll < 0) stat_scroll = 0;
	if (stat_sub == 0) {
		static const char *hd[] = { N_("協定"), N_("位址 A"), N_("位址 B"), N_("封包"), N_("位元組"), N_("A→B"), N_("B→A"), N_("時間(s)"), "RTT(ms)" };
		double fx[9] = { 0, 56, 250, 440, 520, 610, 700, 790, 870 }, fw[9] = { 54, 190, 190, 78, 88, 88, 88, 78, 80 }; const char *lb[9]; for (int i = 0; i < 9; i++) lb[i] = _(hd[i]);
		trow_hdr(cr, x, y, w, 9, fx, fw, lb);
		int mxs = (int)((h - 30) / 24); if (stat_scroll > AN.nconv * 24 - (int)h + 60) stat_scroll = AN.nconv * 24 - (int)h + 60 > 0 ? AN.nconv * 24 - (int)h + 60 : 0;
		int first = stat_scroll / 24;
		for (int k = first; k < AN.nconv && k < first + mxs + 2; k++) {
			PkConv *c = &AN.conv[k]; double yy = y + 30 + (k - first) * 24 - stat_scroll % 24; char a[64], b[64], t[12][40];
			if (hov(x, yy, w, 24)) box(cr, x, yy, w, 24, 0, P.hover, 1);
			pk_ip_str(c->af, c->a, a, sizeof a); pk_ip_str(c->af, c->b, b, sizeof b); if (c->pa || c->pb) { size_t l = strlen(a); snprintf(a + l, sizeof a - l, ":%u", c->pa); l = strlen(b); snprintf(b + l, sizeof b - l, ":%u", c->pb); }
			snprintf(t[0], 40, "%llu", (unsigned long long)(c->pk[0] + c->pk[1])); fmt_bytes(t[1], 40, (double)(c->by[0] + c->by[1])); fmt_bytes(t[2], 40, (double)c->by[0]); fmt_bytes(t[3], 40, (double)c->by[1]); snprintf(t[4], 40, "%.3f", (double)(c->t1 - c->t0) / 1e9); snprintf(t[5], 40, "%s", c->rtt >= 0 ? "" : "-"); if (c->rtt >= 0) snprintf(t[5], 40, "%.2f", c->rtt);
			const char *cells[9] = { c->proto == 6 ? "TCP" : c->proto == 17 ? "UDP" : c->proto == 1 ? "ICMP" : "IP", a, b, t[0], t[1], t[2], t[3], t[4], t[5] };
			for (int i = 0; i < 9; i++) txte(cr, x + 10 + fx[i], yy + 12, fw[i] - 12, 12, 0, P.text, cells[i]);
			if (clk(x, yy, w, 24) && yy > y + 28) { snprintf(flt_buf, sizeof flt_buf, "%s", ""); stat_menu_conv(k, mx_, my_); }
			if (rc_flag && rc_x >= x && rc_x < x + w && rc_y >= yy && rc_y < yy + 24 && rc_y > y + 28) { rc_flag = 0; stat_menu_conv(k, rc_x, rc_y); }
		}
	} else if (stat_sub == 1) {
		static const char *hd[] = { N_("位址"), N_("送出封包"), N_("收到封包"), N_("送出位元組"), N_("收到位元組") };
		double fx[5] = { 0, 300, 410, 520, 650 }, fw[5] = { 290, 100, 100, 120, 120 }; const char *lb[5]; for (int i = 0; i < 5; i++) lb[i] = _(hd[i]);
		trow_hdr(cr, x, y, w, 5, fx, fw, lb);
		int mxs = (int)((h - 30) / 24), first = stat_scroll / 24;
		for (int k = first; k < AN.nend && k < first + mxs + 2; k++) {
			PkEnd *e = &AN.end[k]; double yy = y + 30 + (k - first) * 24 - stat_scroll % 24; char a[64], t[4][40]; pk_ip_str(e->af, e->a, a, sizeof a);
			if (hov(x, yy, w, 24)) box(cr, x, yy, w, 24, 0, P.hover, 1);
			snprintf(t[0], 40, "%llu", (unsigned long long)e->txp); snprintf(t[1], 40, "%llu", (unsigned long long)e->rxp); fmt_bytes(t[2], 40, (double)e->txb); fmt_bytes(t[3], 40, (double)e->rxb);
			const char *cells[5] = { a, t[0], t[1], t[2], t[3] }; for (int i = 0; i < 5; i++) txte(cr, x + 10 + fx[i], yy + 12, fw[i] - 12, 12, 0, P.text, cells[i]);
			if (rc_flag && rc_x >= x && rc_x < x + w && rc_y >= yy && rc_y < yy + 24 && rc_y > y + 28) { rc_flag = 0; stat_menu_end(k, rc_x, rc_y); }
			if (clk(x, yy, w, 24) && yy > y + 28) { snprintf(flt_buf, sizeof flt_buf, "%s.addr == %s", e->af == 4 ? "ip" : "ipv6", a); goto_filter(flt_buf); }
		}
	} else if (stat_sub == 2) {
		int ids[PKP_N], k = 0; for (int i = 0; i < PKP_N; i++) if (AN.hier[i].pk) ids[k++] = i;
		for (int i = 0; i < k; i++) for (int j = i + 1; j < k; j++) if (AN.hier[ids[j]].pk > AN.hier[ids[i]].pk) { int t = ids[i]; ids[i] = ids[j]; ids[j] = t; }
		static const char *hd[] = { N_("協定"), N_("封包"), N_("占封包比例"), N_("位元組") }; double fx[4] = { 0, 200, 300, 560 }, fw[4] = { 190, 90, 250, 140 }; const char *lb[4]; for (int i = 0; i < 4; i++) lb[i] = _(hd[i]);
		trow_hdr(cr, x, y, w, 4, fx, fw, lb);
		uint64_t tot = AN.hier[PKP_FRAME].pk ? AN.hier[PKP_FRAME].pk : 1;
		for (int i = 0; i < k; i++) { double yy = y + 34 + i * 28; PkHier *hh = &AN.hier[ids[i]]; char a[40], b[40]; snprintf(a, sizeof a, "%llu", (unsigned long long)hh->pk); fmt_bytes(b, sizeof b, (double)hh->by);
			txt(cr, x + 10, yy + 12, 12.5, ids[i] == PKP_FRAME, P.text, ids[i] == PKP_FRAME ? _("全部（Frame）") : pk_proto_name(ids[i])); txt(cr, x + 210, yy + 12, 12.5, 0, P.text, a);
			box(cr, x + 310, yy + 5, 200, 12, 6, P.hover, 1); box(cr, x + 310, yy + 5, 200.0 * (double)hh->pk / (double)tot, 12, 6, P.accent, 1); char pc[20]; snprintf(pc, sizeof pc, "%.1f%%", 100.0 * (double)hh->pk / (double)tot); txt(cr, x + 520, yy + 12, 12, 0, P.dim, pc); txt(cr, x + 570, yy + 12, 12.5, 0, P.text, b); }
	} else if (stat_sub == 3) {
		static const char *lbl[] = { "<64", "64–127", "128–255", "256–511", "512–1023", "1024–1279", "1280–1518", "≥1519" };
		uint32_t mxv = 1; for (int i = 0; i < 8; i++) if (AN.len_hist[i] > mxv) mxv = AN.len_hist[i];
		txt(cr, x + 20, y + 24, 14, 1, P.text, _("封包長度分佈（位元組）"));
		double bx = x + 70, bw = w - 100, by = y + 50, bh = h - 100;
		for (int i = 0; i < 8; i++) { double bwid = bw / 8 - 12, bxx = bx + i * bw / 8 + 6, hh = bh * AN.len_hist[i] / mxv; box(cr, bxx, by + bh - hh, bwid, hh, 6, P.accent, 1); char b[30]; snprintf(b, sizeof b, "%u", AN.len_hist[i]); txtc(cr, bxx + bwid / 2, by + bh - hh - 10, 11, 0, P.dim, b); txtc(cr, bxx + bwid / 2, by + bh + 14, 11, 0, P.dim, lbl[i]); }
	} else {
		if (io_dirty) io_compute();
		static const char *ml[] = { N_("封包/秒"), N_("位元/秒"), N_("位元組/秒") };
		if (segment(cr, x + 14, y + 10, 30, ml, 3, &io_metric)) io_dirty = 1;
		int r = input(cr, x + 360, y + 10, w - 380, 30, io_filter, sizeof io_filter, 3, _("這張圖的過濾（可留空）"), 0); if (r == 2 || r == 1) io_dirty = 1;
		double gx = x + 70, gy = y + 70, gw = w - 100, gh = h - 120; double mxv = 1e-9;
		int lo = io_n * io_zoom_lo / 1000, hi = io_n * io_zoom_hi / 1000; if (hi - lo < 4) { lo = 0; hi = io_n; }
		for (int i = lo; i < hi; i++) if (io_bins && io_bins[i] > mxv) mxv = io_bins[i];
		if (inside(gx, gy, gw, gh) && !modal_open && wheel_) { int c = (io_zoom_lo + io_zoom_hi) / 2, half = (io_zoom_hi - io_zoom_lo) / 2; half = wheel_ < 0 ? half * 4 / 5 : half * 5 / 4; if (half < 20) half = 20; if (half > 500) half = 500; io_zoom_lo = c - half; io_zoom_hi = c + half; if (io_zoom_lo < 0) { io_zoom_hi -= io_zoom_lo; io_zoom_lo = 0; } if (io_zoom_hi > 1000) { io_zoom_lo -= io_zoom_hi - 1000; io_zoom_hi = 1000; if (io_zoom_lo < 0) io_zoom_lo = 0; } }
		double span = (double)(AN.t1 - AN.t0) / 1e9;
		chart_axes(cr, gx, gy, gw, gh, mxv, io_metric == 0 ? _("封包/秒") : io_metric == 1 ? _("位元/秒") : _("位元組/秒"), span * lo / (io_n ? io_n : 1), span * hi / (io_n ? io_n : 1));
		if (io_bins && hi > lo) {
			cairo_new_path(cr); cairo_move_to(cr, gx, gy + gh);
			for (int i = lo; i < hi; i++) cairo_line_to(cr, gx + gw * (i - lo + 0.5) / (hi - lo), gy + gh - gh * io_bins[i] / mxv);
			cairo_line_to(cr, gx + gw, gy + gh); cairo_close_path(cr); fillc(cr, P.accent, 0.18); cairo_fill_preserve(cr); cairo_new_path(cr);
			for (int i = lo; i < hi; i++) { double px = gx + gw * (i - lo + 0.5) / (hi - lo), py = gy + gh - gh * io_bins[i] / mxv; if (i == lo) cairo_move_to(cr, px, py); else cairo_line_to(cr, px, py); }
			fillc(cr, P.accent, 1); cairo_set_line_width(cr, 1.8); cairo_stroke(cr);
		}
		txt(cr, x + 14, y + h - 18, 11, 0, P.dim, _("滾輪縮放時間範圍"));
		if (io_zoom_lo > 0 || io_zoom_hi < 1000) { if (button(cr, x + w - 100, y + h - 36, 86, 26, _("重設縮放"), B_GHOST)) { io_zoom_lo = 0; io_zoom_hi = 1000; } }
	}
	cairo_restore(cr);
}

/* ---------------------------------------------------------------- 專家資訊頁 */
static void page_expert(cairo_t *cr, double cx, double cw, double cy, double ch)
{
	double x = cx + 24, w = cw - 48, y = cy + 14;
	if (!have_data) { txtc(cr, cx + cw / 2, cy + ch / 2, 14, 0, P.dim, _("先開啟檔案或開始擷取")); return; }
	txt(cr, x, y + 12, 18, 1, P.text, _("專家資訊")); 
	{ char b[100]; snprintf(b, sizeof b, _("%d 項"), AN.nex); txt(cr, x + 120, y + 14, 13, 0, P.dim, b); }
	/* 摘要列：各類型計數（點了套用過濾沒有意義，所以點了只篩選清單） */
	double xx = x, yy = y + 36;
	static int only = 0;
	for (int k = 0; k < 16; k++) if (AN.ex_counts[k]) { char b[100]; snprintf(b, sizeof b, "%s  %d", pk_expert_name(1 << k), AN.ex_counts[k]); pm_font(cr, 12, 0); double bw = pm_textw(cr, b) + 36; int on = only == (1 << k);
		box(cr, xx, yy, bw, 28, 14, on ? P.accent : P.card, 1); lamp(cr, k >= 5 && k <= 7 ? 2 : 1, xx + 16, yy + 14, 6); txt(cr, xx + 28, yy + 14, 12, on, on ? 0xffffff : P.text, b);
		if (clk(xx, yy, bw, 28)) { only = on ? 0 : (1 << k); exp_scroll = 0; } xx += bw + 8; if (xx > x + w - 200) { xx = x; yy += 34; } }
	yy += 42;
	double h = cy + ch - yy - 12; card(cr, x, yy, w, h); cairo_save(cr); pm_rrect(cr, x, yy, w, h, 11, 11); cairo_clip(cr);
	if (inside(x, yy, w, h) && !modal_open && wheel_) exp_scroll += wheel_ * 66; if (exp_scroll < 0) exp_scroll = 0;
	int n = 0; static int *lst; static int cap_l; if (cap_l < AN.nex + 1) { cap_l = AN.nex + 64; lst = realloc(lst, (size_t)cap_l * sizeof *lst); }
	for (int i = 0; i < AN.nex; i++) if (!only || (AN.ex[i].ex & only)) lst[n++] = i;
	if (exp_scroll > n * 28 - (int)h + 20) exp_scroll = n * 28 - (int)h + 20 > 0 ? n * 28 - (int)h + 20 : 0;
	int first = exp_scroll / 28;
	for (int k = first; k < n && k < first + (int)(h / 28) + 2; k++) {
		PkExpert *e = &AN.ex[lst[k]]; double ry = yy + 4 + (k - first) * 28 - exp_scroll % 28; char b[60]; snprintf(b, sizeof b, "#%zu", (size_t)e->pkt + 1 + CAP.base);
		if (hov(x, ry, w, 28)) box(cr, x + 2, ry, w - 4, 28, 6, P.hover, 1);
		lamp(cr, (e->ex & (EX_RST | EX_SYNFAIL | EX_DNSERR | EX_HTTPERR | EX_SIPERR)) ? 2 : 1, x + 22, ry + 14, 7); txt(cr, x + 40, ry + 14, 12.5, 1, P.dim, b); txte(cr, x + 120, ry + 14, w - 140, 12.5, 0, P.text, e->text);
		if (clk(x, ry, w, 28)) { tab = T_CAP; if (!view_all) { flt_buf[0] = 0; set_filter(""); } sel_row = (int)e->pkt; select_packet(e->pkt); list_scroll_px = (int)e->pkt * 22 - 80; tail_follow = 0; }
	}
	if (!n) txtc(cr, x + w / 2, yy + h / 2, 14, 0, P.dim, _("沒有專家資訊：沒有發現重傳、重設或其他異常"));
	cairo_restore(cr);
}

/* ---------------------------------------------------------------- VoIP：呼叫、RTP 串流、流程圖、分析圖、授權與播放 */
static int sip_open_pkt = -1; static int sip_scroll;
static double *sq_t; static uint32_t *sq_s; static int sq_n, sq_for = -2;
static const char *short_uri(const char *u, char *o, size_t n)       /* <sip:user@host>;tag=x → user@host */
{
	const char *p = strstr(u, "sip:"); if (!p) p = strstr(u, "sips:"); if (!p) p = strstr(u, "tel:");
	if (!p) { snprintf(o, n, "%s", u); return o; }
	p = strchr(p, ':') + 1; size_t k = 0; while (p[k] && p[k] != '>' && p[k] != ';' && p[k] != ' ' && k + 1 < n) { o[k] = p[k]; k++; } o[k] = 0; return o;
}
static PkRtp *rev_of(PkRtp *s)
{
	for (int k = 0; k < AN.nrtp; k++) { PkRtp *o = AN.rtp[k]; if (o != s && o->af == s->af && o->sport == s->dport && o->dport == s->sport) return o; }
	for (int k = 0; k < AN.nrtp; k++) { PkRtp *o = AN.rtp[k]; if (o != s && s->call >= 0 && o->call == s->call && o->ssrc != s->ssrc) return o; }
	return NULL;
}
static void ep_str(char *o, size_t n, int af, const uint8_t *ip, uint16_t port) { char a[48]; pk_ip_str(af, ip, a, sizeof a); snprintf(o, n, "%s:%u", a, port); }
static void seq_load(PkRtp *s)
{
	free(sq_t); free(sq_s); sq_t = NULL; sq_s = NULL; sq_n = 0; sq_for = s ? s->id : -1; if (!s) return;
	sq_t = malloc((s->npk + 1) * sizeof *sq_t); sq_s = malloc((s->npk + 1) * sizeof *sq_s); PkDis *d = malloc(sizeof *d); uint32_t cyc = 0; uint16_t last = 0; int have = 0;
	for (size_t i = 0; i < s->npk; i++) {
		pk_dissect(&AN.reg, &CAP.rec[s->pkts[i]], pk_data(&CAP, s->pkts[i]), d, NULL); if (!(d->layers & PL_RTP)) continue;
		if (have && d->rtp_seq < 0x1000 && last > 0xf000) cyc += 65536; have = 1; last = d->rtp_seq;
		sq_t[sq_n] = (double)(CAP.rec[s->pkts[i]].ts - s->t0) / 1e9; sq_s[sq_n] = cyc + d->rtp_seq; sq_n++;
	}
	free(d);
}
static void line_chart(cairo_t *cr, double x, double y, double w, double h, const float *v, int n, unsigned col, const char *title, const char *unit, double warn)
{
	card(cr, x, y, w, h); txte(cr, x + 14, y + 18, w - 28, 12.5, 1, P.text, title);
	double mx = 1e-9; for (int i = 0; i < n; i++) if (v[i] > mx) mx = v[i]; if (warn > 0 && mx < warn * 1.2) mx = warn * 1.2;
	double gx = x + 54, gy = y + 46, gw = w - 70, gh = h - 68;
	chart_axes(cr, gx, gy, gw, gh, mx, unit, 0, n / 10.0);
	if (warn > 0) { double yy = gy + gh - gh * warn / mx; fillc(cr, P.warn, 0.8); cairo_set_line_width(cr, 1); double dash[] = { 4, 4 }; cairo_set_dash(cr, dash, 2, 0); cairo_move_to(cr, gx, yy); cairo_line_to(cr, gx + gw, yy); cairo_stroke(cr); cairo_set_dash(cr, NULL, 0, 0); }
	for (int i = 0; i < n; i++) if (warn > 0 && v[i] > warn) { fillc(cr, P.bad, 0.18); cairo_rectangle(cr, gx + gw * i / n, gy, gw / n + 1, gh); cairo_fill(cr); }
	if (n > 1) { cairo_new_path(cr); for (int i = 0; i < n; i++) { double px = gx + gw * (i + 0.5) / n, py = gy + gh - gh * v[i] / mx; if (!i) cairo_move_to(cr, px, py); else cairo_line_to(cr, px, py); } fillc(cr, col, 1); cairo_set_line_width(cr, 1.6); cairo_stroke(cr); }
}
static void bar_chart_u16(cairo_t *cr, double x, double y, double w, double h, const uint16_t *v, int n, const char *title)
{
	card(cr, x, y, w, h); txte(cr, x + 14, y + 18, w - 28, 12.5, 1, P.text, title);
	double mx = 1; for (int i = 0; i < n; i++) if (v[i] > mx) mx = v[i];
	double gx = x + 54, gy = y + 46, gw = w - 70, gh = h - 68; chart_axes(cr, gx, gy, gw, gh, mx, _("遺失封包數"), 0, n / 10.0);
	for (int i = 0; i < n; i++) if (v[i]) { double bx = gx + gw * i / n, bwid = gw / n < 2 ? 2 : gw / n; box(cr, bx, gy + gh - gh * v[i] / mx, bwid, gh * v[i] / mx, 0, P.bad, 0.9); }
}
static void seq_chart(cairo_t *cr, double x, double y, double w, double h, PkRtp *s)
{
	card(cr, x, y, w, h); txte(cr, x + 14, y + 18, w - 28, 12.5, 1, P.text, _("序號與時間的連續性（斷點＝遺失，向下折＝亂序）"));
	if (sq_for != s->id) seq_load(s);
	if (sq_n < 2) return;
	double gx = x + 54, gy = y + 46, gw = w - 70, gh = h - 68, tmax = sq_t[sq_n - 1] > 0 ? sq_t[sq_n - 1] : 1; uint32_t lo = ~0u, hi = 0; for (int i = 0; i < sq_n; i++) { if (sq_s[i] < lo) lo = sq_s[i]; if (sq_s[i] > hi) hi = sq_s[i]; } if (hi == lo) hi = lo + 1;
	chart_axes(cr, gx, gy, gw, gh, (double)(hi - lo), "seq", 0, tmax);
	int step = sq_n > 3000 ? sq_n / 3000 : 1;
	for (int i = 0; i < sq_n; i += step) { double px = gx + gw * sq_t[i] / tmax, py = gy + gh - gh * (double)(sq_s[i] - lo) / (double)(hi - lo); int ooo = i && sq_s[i] < sq_s[i - 1]; int gap = i && sq_s[i] > sq_s[i - 1] + 1; fillc(cr, ooo ? P.warn : gap ? P.bad : P.accent, 1); cairo_arc(cr, px, py, ooo || gap ? 3 : 1.4, 0, 7); cairo_fill(cr); }
}
static void do_play_start(void);
static void request_action(int act)                                  /* 需要授權的動作：沒授權就先跳確認視窗 */
{
	if (!AUTH.granted) { auth_dialog = 1; auth_chk = 0; auth_pending_action = act; return; }
	auth_pending_action = act;
}
static void run_action(PkRtp *s)
{
	int act = auth_pending_action; auth_pending_action = 0; if (!act || !s) return;
	char err[300], name[200], meta[300], tb[40], dir[40]; pk_ts_str(s->t0, tb, sizeof tb); for (char *c = tb; *c; c++) if (*c == ' ' || *c == ':') *c = '-'; tb[19] = 0; (void)dir;
	snprintf(meta, sizeof meta, "pomelo-packets %s; source=%s; stream=%d ssrc=0x%08x; capture-time=%s; contains call content - handle with authorization", PK_VERSION, cur_path[0] ? cur_path : "live-capture", s->id, s->ssrc, tb);
	if (act == 1) { do_play_start(); return; }
	if (act == 2 || act == 3 || act == 4) {
		static PmFileType wty[] = { { "WAV", "wav" } }, rty[] = { { "raw", "raw" } }, vty[] = { { "H.264／IVF", "h264;ivf" } }; int t = 0;
		int vid = !strcasecmp(s->codec, "H264") || !strcasecmp(s->codec, "VP8");
		snprintf(name, sizeof name, "pomelo-rtp_%08x_%s.%s", s->ssrc, tb, act == 2 ? "wav" : act == 3 ? "raw" : !strcasecmp(s->codec, "VP8") ? "ivf" : "h264"); char out[600];
		if (!pm_file_dialog(act == 2 ? _("匯出 WAV（含通話內容）") : act == 3 ? _("匯出原始負載") : _("匯出影像"), "pomelo-packets", pk_app_icon, 1, NULL, name, act == 2 ? wty : act == 3 ? rty : vty, 1, &t, out, sizeof out)) return;
		int r;
		if (act == 2) {
			PkAudio A, B; memset(&B, 0, sizeof B); PkRtp *rv = rev_of(s); r = pk_media_audio(&AN, &CAP, s, &AUTH, set_jb, &A);
			if (!r) { int hb = rv && !pk_media_audio(&AN, &CAP, rv, &AUTH, set_jb, &B); r = pk_media_wav(&A, hb ? &B : NULL, hb ? PK_MIX_STEREO : PK_MIX_A, out, meta, &AUTH, err, sizeof err); pk_audio_free(&A); pk_audio_free(&B); }
			else snprintf(err, sizeof err, "%s", A.why[0] ? A.why : _("無法解碼"));
		} else if (act == 3) r = pk_media_payload(&AN, &CAP, s, &AUTH, out, err, sizeof err);
		else r = vid ? pk_media_video(&AN, &CAP, s, &AUTH, out, err, sizeof err) : (snprintf(err, sizeof err, "%s", _("這條串流不是 H.264 或 VP8")), -2);
		if (r) toast("%s", err); else toast(_("已匯出到 %s（內容含通話，請妥善保管）"), out);
	}
}
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static double play_t0, play_off_ms; static int play_paused, play_dir;      /* play_dir：0 混音 1 只播 A 2 只播 B */
static PkRtp *play_stream;
static void play_stop(void) { if (aud_pid > 0) { kill(-aud_pid, SIGKILL); kill(aud_pid, SIGKILL); waitpid(aud_pid, NULL, WNOHANG); } aud_pid = 0; play_paused = 0; }
static void play_from(double ms)
{
	play_stop(); if (!aud_have) return;
	size_t n = MAX(AUD[0].n, AUD[1].n); int rate = AUD[0].rate ? AUD[0].rate : AUD[1].rate; size_t off = (size_t)(ms * rate / 1000.0); if (off >= n) return;
	PkAudio m; memset(&m, 0, sizeof m); m.rate = rate; m.n = n - off; m.pcm = malloc(m.n * 2 + 2);
	for (size_t i = 0; i < m.n; i++) { int a = (play_dir != 2 && off + i < AUD[0].n) ? AUD[0].pcm[off + i] : 0, b = (play_dir != 1 && off + i < AUD[1].n && AUD[1].pcm) ? AUD[1].pcm[off + i] : 0; int s = a + b; m.pcm[i] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s); }
	pk_audit("play-audio", "stream", play_stream ? "" : ""); int pid = 0; if (!pk_audio_play(&m, &pid)) { aud_pid = pid; play_t0 = now_s(); play_off_ms = ms; }
	pk_audio_free(&m);
}
static void do_play_start(void)
{
	PkRtp *s = play_stream; if (!s) return; char err[200]; (void)err;
	for (int i = 0; i < 2; i++) pk_audio_free(&AUD[i]); aud_have = 0;
	int r = pk_media_audio(&AN, &CAP, s, &AUTH, set_jb, &AUD[0]);
	if (r) { toast("%s", AUD[0].why[0] ? AUD[0].why : _("無法解碼")); return; }
	PkRtp *rv = rev_of(s); if (rv) { if (pk_media_audio(&AN, &CAP, rv, &AUTH, set_jb, &AUD[1])) memset(&AUD[1], 0, sizeof AUD[1]); }
	aud_have = 1; play_dir = 0; play_pos_ms = 0; play_from(0);
}
static void draw_wave(cairo_t *cr, double x, double y, double w, double h)
{
	card(cr, x, y, w, h); txt(cr, x + 14, y + 18, 12.5, 1, P.text, _("播放器與波形（A＝本串流方向，B＝反方向）"));
	size_t n = MAX(AUD[0].n, AUD[1].n); int rate = AUD[0].rate ? AUD[0].rate : AUD[1].rate ? AUD[1].rate : 8000; if (!n) return;
	double gx = x + 14, gw = w - 28, gy = y + 34, gh = h - 100, dur_ms = (double)n * 1000.0 / rate;
	for (int ch = 0; ch < 2; ch++) {
		if (!AUD[ch].pcm) continue; double cy2 = gy + gh * (ch + 0.5) / 2, hh = gh / 4 - 4; unsigned col = ch ? P.purple : P.accent;
		for (int px = 0; px < (int)gw; px++) { size_t a = (size_t)((double)px / gw * (double)AUD[ch].n), b = (size_t)((double)(px + 1) / gw * (double)AUD[ch].n); if (b <= a) b = a + 1; int mxv = 0; for (size_t i = a; i < b && i < AUD[ch].n; i += (b - a > 64 ? (b - a) / 64 : 1)) { int v = abs(AUD[ch].pcm[i]); if (v > mxv) mxv = v; }
			double amp = hh * mxv / 32768.0; if (mxv < 200) { fillc(cr, P.dim, 0.35); cairo_rectangle(cr, gx + px, cy2 - 1, 1, 2); cairo_fill(cr); } else { fillc(cr, col, 0.9); cairo_rectangle(cr, gx + px, cy2 - amp, 1, amp * 2); cairo_fill(cr); } }
		txt(cr, gx + 2, cy2 - hh - 2, 10.5, 1, col, ch ? "B" : "A");
		/* DTMF 標示 */
		for (size_t k = 0; k < AUD[ch].dtmf_n; k++) { double px = gx + gw * (double)AUD[ch].dtmf_t[k] / dur_ms; box(cr, px - 9, gy + gh * (ch + 0.5) / 2 - hh - 14, 18, 16, 4, P.warn, 1); char b[2] = { AUD[ch].dtmf[k], 0 }; txtc(cr, px, gy + gh * (ch + 0.5) / 2 - hh - 6, 11, 1, 0xffffff, b); }
	}
	double el = aud_pid > 0 ? (play_paused ? play_pos_ms : play_off_ms + (now_s() - play_t0) * 1000.0) : play_pos_ms; if (aud_pid > 0 && !play_paused) play_pos_ms = (int)el; if (el > dur_ms) { el = dur_ms; if (aud_pid > 0) { int st; if (waitpid(aud_pid, &st, WNOHANG) != 0) aud_pid = 0; } }
	{ fillc(cr, P.bad, 1); cairo_rectangle(cr, gx + gw * el / dur_ms, gy, 2, gh); cairo_fill(cr); }
	if (inside(gx, gy, gw, gh) && U->clicked && !modal_open) { U->claimed = 1; play_pos_ms = (int)((mx_ - gx) / gw * dur_ms); if (aud_pid > 0 || 1) play_from(play_pos_ms); }
	double by = y + h - 56;
	if (button(cr, x + 14, by, 90, 34, aud_pid > 0 && !play_paused ? _("暫停") : aud_pid > 0 ? _("繼續") : _("播放"), B_PRIMARY)) { if (aud_pid > 0) { kill(aud_pid, play_paused ? SIGCONT : SIGSTOP); if (!play_paused) play_pos_ms = (int)el; else { play_t0 = now_s(); play_off_ms = play_pos_ms; } play_paused = !play_paused; } else play_from(play_pos_ms); }
	if (button(cr, x + 112, by, 80, 34, _("停止"), B_NORMAL)) { play_stop(); play_pos_ms = 0; }
	static const char *dl[] = { N_("混音"), N_("只聽 A"), N_("只聽 B") }; if (segment(cr, x + 204, by + 2, 30, dl, 3, &play_dir) && aud_pid > 0) play_from(el);
	char b[200]; snprintf(b, sizeof b, _("%.1f／%.1f 秒　補洞 %zu 樣本　遲到丟棄 %zu"), el / 1000, dur_ms / 1000, AUD[0].lost_fill, AUD[0].late); txt(cr, x + 470, by + 17, 12, 0, P.dim, b);
	if (AUD[0].dtmf_n) { char d[100]; snprintf(d, sizeof d, "DTMF A：%s", AUD[0].dtmf); txt(cr, x + 470, by + 36, 11, 1, P.warn, d); }
	if (aud_pid > 0) pm_ui_redraw(U);
}

static void page_voip_calls(cairo_t *cr, double x, double y, double w, double h)
{
	double lh = h * 0.34; card(cr, x, y, w, lh); cairo_save(cr); pm_rrect(cr, x, y, w, lh, 11, 11); cairo_clip(cr);
	static const char *hd[] = { N_("狀態"), N_("起始時間"), N_("來電者"), N_("被叫者"), N_("持續"), N_("編碼"), N_("品質") }; double fx[7] = { 0, 110, 290, 480, 670, 740, 830 }, fw[7] = { 100, 170, 180, 180, 60, 80, 120 }; const char *lb[7]; for (int i = 0; i < 7; i++) lb[i] = _(hd[i]);
	trow_hdr(cr, x, y, w, 7, fx, fw, lb);
	if (!AN.ncall) txtc(cr, x + w / 2, y + lh / 2 + 10, 13, 0, P.dim, _("沒有找到 SIP 呼叫（這份擷取沒有訊令，RTP 串流在「RTP 串流」頁）"));
	int vis = (int)((lh - 30) / 28); if (voip_scroll > AN.ncall * 28 - (int)lh + 40) voip_scroll = 0; if (voip_scroll < 0) voip_scroll = 0;
	if (inside(x, y, w, lh) && !modal_open && wheel_) voip_scroll += wheel_ * 56;
	for (int k = voip_scroll / 28; k < AN.ncall && k < voip_scroll / 28 + vis + 2; k++) {
		PkCall *c = &AN.call[k]; double yy = y + 30 + k * 28 - voip_scroll; if (yy < y + 28) continue; char t0[40], du[40], mos[40] = "-"; pk_ts_str(c->t0, t0, sizeof t0);
		double ds = c->t_ans ? (double)(pk_call_end(&AN, c) - c->t_ans) / 1e9 : 0; snprintf(du, sizeof du, "%d:%02d", (int)ds / 60, (int)ds % 60);
		double worst = 9; int wl = 0; for (int q = 0; q < c->nrtp; q++) { PkRtp *s = AN.rtp[c->rtp[q]]; if (s->mos < worst) { worst = s->mos; wl = s->lamp; } }
		if (c->nrtp) snprintf(mos, sizeof mos, "MOS %.2f", worst);
		int sel = sel_call == k; if (sel) box(cr, x + 2, yy, w - 4, 28, 6, P.sel, 1); else if (hov(x, yy, w, 28)) box(cr, x + 2, yy, w - 4, 28, 6, P.hover, 1);
		int sl = c->state == 1 || c->state == 6 ? 0 : c->state == 4 || c->state == 2 || c->state == 5 ? 1 : 2; lamp(cr, sl, x + 16, yy + 14, 6); txt(cr, x + 30, yy + 14, 12.5, 1, P.text, pk_call_state_name(c->state));
		char fa[100], ta2[100]; short_uri(c->from, fa, sizeof fa); short_uri(c->to, ta2, sizeof ta2);
		const char *cells[6] = { t0 + 11, fa, ta2, du, c->codec[0] ? c->codec : "-", mos }; for (int i = 0; i < 6; i++) txte(cr, x + 10 + fx[i + 1] - (i == 0 ? 0 : 0), yy + 14, fw[i + 1] - 10, 12, 0, P.text, cells[i]);
		if (c->nrtp) lamp(cr, wl, x + fx[6] - 12 + 10, yy + 14, 6);
		if (clk(x, yy, w, 28)) { sel_call = k; sip_open_pkt = -1; voip_det_scroll = 0; }
		if (rc_flag && rc_x >= x && rc_x < x + w && rc_y >= yy && rc_y < yy + 28) { rc_flag = 0; sel_call = k;
			static MenuItem m[6]; int n = 0; static char ip0[48], ip1[48], fe[200]; pk_ip_str(c->af, c->caller, ip0, sizeof ip0); pk_ip_str(c->af, c->callee, ip1, sizeof ip1);
			snprintf(flt_buf, sizeof flt_buf, "sip.Call-ID == \"%s\"", c->callid); (void)fe;
			m[n++] = (MenuItem){ N_("準備過濾（這通呼叫的 SIP）"), stat_apply, { 0 } };
			if (has_netscan && c->af == 4) { m[n++] = (MenuItem){ N_("在網路探索中查看這台設備（來電者）"), m_ns_dev, { .s = ip0 } }; m[n++] = (MenuItem){ N_("在網路探索中查看這台設備（被叫者）"), m_ns_dev, { .s = ip1 } }; }
			U->mx = rc_x + 22; U->my = rc_y + 12; pm_ui_menu(U, m, n); }
	}
	cairo_restore(cr);
	/* 詳情：流程圖 + 發現 */
	double dy = y + lh + 10, dh = h - lh - 10;
	if (sel_call < 0 || sel_call >= AN.ncall) { card(cr, x, dy, w, dh); txtc(cr, x + w / 2, dy + dh / 2, 14, 0, P.dim, _("選一通呼叫，看 SIP 流程圖、雙向 RTP 品質與建議")); return; }
	PkCall *c = &AN.call[sel_call]; double fwid = w * 0.56;
	card(cr, x, dy, fwid, dh); cairo_save(cr); pm_rrect(cr, x, dy, fwid, dh, 11, 11); cairo_clip(cr);
	char ca[60], ce[60]; ep_str(ca, sizeof ca, c->af, c->caller, 5060); { char a[48]; pk_ip_str(c->af, c->caller, a, sizeof a); snprintf(ca, sizeof ca, "%s", a); pk_ip_str(c->af, c->callee, a, sizeof a); snprintf(ce, sizeof ce, "%s", a); }
	double lx = x + 90, rx = x + fwid - 90;
	box(cr, lx - 60, dy + 8, 120, 28, 8, P.accent, 1); txtc(cr, lx, dy + 22, 12, 1, 0xffffff, ca); box(cr, rx - 60, dy + 8, 120, 28, 8, P.purple, 1); txtc(cr, rx, dy + 22, 12, 1, 0xffffff, ce);
	if (inside(x, dy, fwid, dh) && !modal_open && wheel_) voip_det_scroll += wheel_ * 52; if (voip_det_scroll < 0) voip_det_scroll = 0;
	fillc(cr, P.line, 1); cairo_set_line_width(cr, 2); cairo_move_to(cr, lx, dy + 38); cairo_line_to(cr, lx, dy + dh - 8); cairo_move_to(cr, rx, dy + 38); cairo_line_to(cr, rx, dy + dh - 8); cairo_stroke(cr);
	int nrows = c->nmsg + (c->nrtp ? 1 : 0); double rh = 40, yy0 = dy + 56 - voip_det_scroll;
	for (int i = 0; i < c->nmsg + (c->nrtp ? 1 : 0); i++) {
		double yy = yy0 + i * rh; if (yy < dy + 40 || yy > dy + dh - 10) continue;
		if (i == c->nmsg) {                                             /* RTP 區段 */
			box(cr, lx + 20, yy - 8, rx - lx - 40, 22, 11, P.good, 0.18); txtc(cr, (lx + rx) / 2, yy + 3, 12, 1, P.good, _("RTP 語音（雙向）")); continue;
		}
		PkSipMsg *m = &c->msg[i]; int right = m->dir == 0; double x1 = right ? lx : rx, x2 = right ? rx : lx;
		int err = !m->kind && atoi(m->text) >= 400; unsigned col = err ? P.bad : (!m->kind && atoi(m->text) >= 200) ? P.good : P.text;
		fillc(cr, col, 1); cairo_set_line_width(cr, 1.6); cairo_move_to(cr, x1, yy); cairo_line_to(cr, x2 + (right ? -7 : 7), yy); cairo_stroke(cr);
		cairo_move_to(cr, x2, yy); cairo_line_to(cr, x2 + (right ? -9 : 9), yy - 5); cairo_line_to(cr, x2 + (right ? -9 : 9), yy + 5); cairo_close_path(cr); cairo_fill(cr);
		char t[40]; double tt = (double)(m->t - c->t0) / 1e9; snprintf(t, sizeof t, "+%.3fs", tt); txte(cr, (lx + rx) / 2 - 90, yy - 9, 180, 12.5, 1, col, m->text); txt(cr, x + 10, yy, 10.5, 0, P.dim, t);
		if (clk(lx - 20, yy - 14, rx - lx + 40, 28)) sip_open_pkt = (int)m->pkt;
		if (sip_open_pkt == (int)m->pkt) { fillc(cr, P.accent, 0.12); cairo_rectangle(cr, x + 4, yy - 16, fwid - 8, 32); cairo_fill(cr); }
	}
	(void)nrows; cairo_restore(cr);
	double rx0 = x + fwid + 10, rw = w - fwid - 10; card(cr, rx0, dy, rw, dh); cairo_save(cr); pm_rrect(cr, rx0, dy, rw, dh, 11, 11); cairo_clip(cr);
	double ty = dy + 22; char hb[200]; snprintf(hb, sizeof hb, "%s　%s", pk_call_state_name(c->state), c->final_code ? "" : ""); txt(cr, rx0 + 16, ty, 15, 1, P.text, hb);
	{ char b[200]; snprintf(b, sizeof b, _("%d 則 SIP 訊息　%d 條 RTP 串流"), c->nmsg, c->nrtp); txt(cr, rx0 + 16, ty + 22, 12, 0, P.dim, b); }
	ty += 44;
	for (int q = 0; q < c->nrtp; q++) { PkRtp *s = AN.rtp[c->rtp[q]]; char a[48], b[200]; pk_ip_str(s->af, s->sip, a, sizeof a); snprintf(b, sizeof b, "%s → %s  MOS %.2f  %s", a, s->codec, s->mos, lamp_name(s->lamp));
		lamp(cr, s->lamp, rx0 + 24, ty + 10, 8); txte(cr, rx0 + 42, ty + 10, rw - 60, 12.5, 0, P.text, b); if (clk(rx0 + 8, ty - 4, rw - 16, 28)) { voip_sub = 1; sel_rtp = s->id; } ty += 30; }
	/* 發現：標題、為什麼重要、建議做法 */
	for (char *h2 = c->hint, *nl; *h2 && (nl = strchr(h2, '\n')); h2 = nl + 1) {
		char ln[700]; size_t L = (size_t)(nl - h2); if (L >= sizeof ln) L = sizeof ln - 1; memcpy(ln, h2, L); ln[L] = 0;
		char *w1 = strchr(ln, '\t'), *w2 = w1 ? strchr(w1 + 1, '\t') : NULL; if (!w1 || !w2) continue; *w1 = 0; *w2 = 0;
		box(cr, rx0 + 12, ty - 4, rw - 24, 8, 0, 0, 0); lamp(cr, 1, rx0 + 24, ty + 8, 7); txte(cr, rx0 + 42, ty + 8, rw - 60, 13, 1, P.text, ln); ty += 26;
		txt(cr, rx0 + 18, ty + 4, 11, 1, P.dim, _("為什麼重要")); ty += 16; ty += (int)para(cr, rx0 + 18, ty, rw - 36, 12, P.text, 17, w1 + 1, 1) + 8;
		txt(cr, rx0 + 18, ty + 4, 11, 1, P.dim, _("建議做法")); ty += 16; ty += (int)para(cr, rx0 + 18, ty, rw - 36, 12, P.text, 17, w2 + 1, 1) + 12;
	}
	cairo_restore(cr);
	if (sip_open_pkt >= 0 && (size_t)sip_open_pkt < CAP.n) {                 /* 單一 SIP 訊息內容 */
		PkDis d; pk_dissect(&AN.reg, &CAP.rec[sip_open_pkt], pk_data(&CAP, (size_t)sip_open_pkt), &d, NULL);
		double pw = 560, ph = 300, px = x + (w - pw) / 2, py = dy + dh - ph - 10; card(cr, px, py, pw, ph); txt(cr, px + 14, py + 20, 13, 1, P.text, _("SIP 訊息內容"));
		if (button(cr, px + pw - 80, py + 8, 66, 28, _("關閉"), B_GHOST)) sip_open_pkt = -1;
		cairo_save(cr); cairo_rectangle(cr, px + 8, py + 44, pw - 16, ph - 52); cairo_clip(cr); mono(cr, 11.5); double ly = py + 58 - sip_scroll; const uint8_t *p = d.l4; uint32_t n = d.l4len; uint32_t s = 0;
		if (inside(px, py, pw, ph) && wheel_) sip_scroll += wheel_ * 34; if (sip_scroll < 0) sip_scroll = 0;
		while (s < n && ly < py + ph) { uint32_t e = s; while (e < n && p[e] != '\n') e++; char b[200]; size_t L = e - s; if (L > 0 && p[s + L - 1] == '\r') L--; snprintf(b, sizeof b, "%.*s", (int)(L < 199 ? L : 199), p + s); for (char *q = b; *q; q++) if ((unsigned char)*q < 32) *q = ' '; if (anon) pk_anon_text(b, sizeof b); fillc(cr, P.text, 1); cairo_move_to(cr, px + 16, ly); cairo_show_text(cr, b); ly += 15; s = e + 1; }
		cairo_restore(cr);
	}
}
static void page_voip_streams(cairo_t *cr, double x, double y, double w, double h)
{
	double lh = sel_rtp >= 0 ? h * 0.30 : h; card(cr, x, y, w, lh); cairo_save(cr); pm_rrect(cr, x, y, w, lh, 11, 11); cairo_clip(cr);
	static const char *hd[] = { N_("來源"), N_("目的"), "SSRC", N_("編碼"), N_("封包"), N_("遺失"), N_("亂序／重複"), N_("抖動 max/平均"), "delta max", "MOS*", N_("品質") };
	double fx[11] = { 0, 150, 300, 410, 470, 530, 630, 710, 820, 900, 960 }, fw[11] = { 145, 145, 108, 58, 58, 98, 78, 108, 78, 56, 120 }; const char *lb[11]; for (int i = 0; i < 11; i++) lb[i] = _(hd[i]);
	trow_hdr(cr, x, y, w, 11, fx, fw, lb);
	if (!AN.nrtp) txtc(cr, x + w / 2, y + lh / 2 + 10, 13, 0, P.dim, _("沒有 RTP 串流"));
	if (inside(x, y, w, lh) && !modal_open && wheel_) voip_scroll += wheel_ * 56; if (voip_scroll < 0) voip_scroll = 0; if (voip_scroll > AN.nrtp * 30) voip_scroll = 0;
	for (int k = voip_scroll / 30; k < AN.nrtp; k++) {
		PkRtp *s = AN.rtp[k]; double yy = y + 30 + k * 30 - voip_scroll; if (yy < y + 28) continue; if (yy > y + lh) break; char a[64], b[64], t[8][40];
		ep_str(a, sizeof a, s->af, s->sip, s->sport); ep_str(b, sizeof b, s->af, s->dip, s->dport);
		double lp = s->expected > 0 ? 100.0 * (double)s->lost / (double)s->expected : 0;
		snprintf(t[0], 40, "0x%08x", s->ssrc); snprintf(t[1], 40, "%llu", (unsigned long long)s->pk); snprintf(t[2], 40, "%lld (%.1f%%)", (long long)s->lost, lp); snprintf(t[3], 40, "%u／%u", s->ooo, s->dup); snprintf(t[4], 40, "%.1f／%.1f ms", s->jitter_max, s->jit_n ? s->jitter_sum / (double)s->jit_n : 0); snprintf(t[5], 40, "%.1f ms", s->delta_max); snprintf(t[6], 40, "%.2f", s->mos);
		int sel = sel_rtp == s->id; if (sel) box(cr, x + 2, yy, w - 4, 30, 6, P.sel, 1); else if (hov(x, yy, w, 30)) box(cr, x + 2, yy, w - 4, 30, 6, P.hover, 1);
		const char *cells[10] = { a, b, t[0], s->codec, t[1], t[2], t[3], t[4], t[5], t[6] }; for (int i = 0; i < 10; i++) txte(cr, x + 10 + fx[i], yy + 15, fw[i] - 10, 11.5, 0, P.text, cells[i]);
		lamp(cr, s->lamp, x + 24 + fx[10] - 6, yy + 15, 7); txte(cr, x + 40 + fx[10] - 6, yy + 15, 90, 12, 1, lamp_col(s->lamp), lamp_name(s->lamp));
		if (s->heur) txt(cr, x + 10 + fx[3], yy + 26, 9, 0, P.warn, _("啟發式")); if (s->srtp) txt(cr, x + 10 + fx[3] + 0, yy + 26, 9, 0, P.purple, "SRTP");
		if (clk(x, yy, w, 30)) { sel_rtp = s->id; if (sq_for != s->id) seq_load(NULL); }
		if (rc_flag && rc_x >= x && rc_x < x + w && rc_y >= yy && rc_y < yy + 30) { rc_flag = 0; sel_rtp = s->id; static MenuItem m[8]; int n = 0; static char ip0[48], ip1[48];
			snprintf(flt_buf, sizeof flt_buf, "rtp.ssrc == 0x%08x", s->ssrc); pk_ip_str(s->af, s->sip, ip0, sizeof ip0); pk_ip_str(s->af, s->dip, ip1, sizeof ip1);
			m[n++] = (MenuItem){ N_("準備過濾（這條串流的 RTP）"), stat_apply, { 0 } };
			if (has_netscan && s->af == 4) { m[n++] = (MenuItem){ N_("在網路探索中查看這台設備（來源）"), m_ns_dev, { .s = ip0 } }; m[n++] = (MenuItem){ N_("在網路探索中查看這台設備（目的）"), m_ns_dev, { .s = ip1 } }; }
			U->mx = rc_x + 22; U->my = rc_y + 12; pm_ui_menu(U, m, n); }
	}
	cairo_restore(cr);
	if (sel_rtp < 0 || sel_rtp >= AN.nrtp) { if (AN.nrtp) txt(cr, x + 4, y + lh + 18, 11, 0, P.dim, _("* MOS 是依 E-model 簡化版的估計值，不是實際聆聽測試。選一條串流看分析圖。")); return; }
	PkRtp *s = AN.rtp[sel_rtp]; double dy = y + lh + 10, dh = h - lh - 10, cw3 = (w - 20) / 3;
	/* 圖：抖動、delta、遺失 */
	int nb = s->nbin; int used = nb; while (used > 1 && s->ts_delta[used - 1] == 0 && s->ts_jit[used - 1] == 0) used--;
	double chh = dh * 0.40;
	line_chart(cr, x, dy, cw3, chh, s->ts_jit, used, P.accent, _("抖動（每 100 ms 的最大值）"), "ms", 30);
	line_chart(cr, x + cw3 + 10, dy, cw3, chh, s->ts_delta, used, P.purple, _("封包間隔 delta"), "ms", 60);
	bar_chart_u16(cr, x + 2 * (cw3 + 10), dy, cw3, chh, s->ts_loss, used, _("遺失（問題時段以紅色標示）"));
	double y2 = dy + chh + 10, h2 = dh - chh - 10; double sw = w * 0.34; seq_chart(cr, x, y2, sw, h2, s);
	/* 摘要與按鈕 */
	double ix = x + sw + 10, iw = w - sw - 10; card(cr, ix, y2, iw, h2);
	char b[300]; snprintf(b, sizeof b, "SSRC 0x%08x　%s　%llu %s　%.1f s", s->ssrc, s->codec, (unsigned long long)s->pk, _("封包"), (double)(s->t1 - s->t0) / 1e9); txt(cr, ix + 14, y2 + 20, 13, 1, P.text, b);
	lamp(cr, s->lamp, ix + 22, y2 + 46, 9); snprintf(b, sizeof b, "MOS* %.2f（R=%.0f）　%s", s->mos, s->rfactor, lamp_name(s->lamp)); txt(cr, ix + 40, y2 + 46, 13, 1, lamp_col(s->lamp), b);
	if (s->rtcp_rr || s->sr_seen) { snprintf(b, sizeof b, _("RTCP 回報：遺失 %.1f%%、抖動 %.1f ms（%d 份報告）→ 與上面統計%s"), s->rtcp_loss_pct, s->rtcp_jitter_ms, s->rtcp_rr, fabs(s->rtcp_loss_pct - (s->expected ? 100.0 * (double)s->lost / (double)s->expected : 0)) < 3 ? _("相符") : _("有差異")); txt(cr, ix + 14, y2 + 70, 11.5, 0, P.text, b); }
	else txt(cr, ix + 14, y2 + 70, 11.5, 0, P.dim, _("沒有 RTCP 報告可對照"));
	para(cr, ix + 14, y2 + 82, iw - 28, 11, P.dim, 15.5, _("擷取點視角：在接收端看到的遺失與抖動最接近使用者感受；在發送端只能看到送出的樣子；在中間點只代表那一段。MOS* 是估計值。"), 1);
	{ /* 問題時段：遺失爆發與抖動尖峰 */
		double py2 = y2 + 148; int shown = 0; txt(cr, ix + 14, py2, 12, 1, P.text, _("問題時段"));
		for (int i = 0; i < nb && shown < 4; i++) {
			if (s->ts_loss[i] >= 3) { char t2[160]; snprintf(t2, sizeof t2, _("遺失爆發：約 %.1f 秒處，%u 個封包"), i / 10.0, s->ts_loss[i]); lamp(cr, 2, ix + 22, py2 + 20 + shown * 20, 6); txt(cr, ix + 38, py2 + 20 + shown * 20, 12, 0, P.text, t2); shown++; while (i + 1 < nb && s->ts_loss[i + 1] >= 3) i++; }
			else if (s->ts_jit[i] > 30) { char t2[160]; snprintf(t2, sizeof t2, _("抖動尖峰：約 %.1f 秒處，%.0f ms"), i / 10.0, (double)s->ts_jit[i]); lamp(cr, 1, ix + 22, py2 + 20 + shown * 20, 6); txt(cr, ix + 38, py2 + 20 + shown * 20, 12, 0, P.text, t2); shown++; while (i + 1 < nb && s->ts_jit[i + 1] > 30) i++; }
		}
		if (!shown) { lamp(cr, 0, ix + 22, py2 + 20, 6); txt(cr, ix + 38, py2 + 20, 12, 0, P.dim, _("沒有明顯的遺失爆發或抖動尖峰")); }
	}
	double by = y2 + h2 - 44; double bx = ix + 14; pm_font(cr, 12, 0);
	const char *l1 = _("播放…（需授權）"), *l2 = _("匯出 WAV…"), *l3 = _("匯出原始負載…"), *l4 = _("匯出影像…"), *l5 = _("準備過濾");
	double w1 = btn_w(cr, l1) - 6;
	int can_audio = !s->srtp && (!strcasecmp(s->codec, "PCMU") || !strcasecmp(s->codec, "PCMA") || !strcasecmp(s->codec, "L16") || !strcasecmp(s->codec, "opus")); int vid = !strcasecmp(s->codec, "H264") || !strcasecmp(s->codec, "VP8");
	if (!can_audio && !vid) { char t[160]; snprintf(t, sizeof t, s->srtp ? _("SRTP 已加密：只統計，不解密") : _("不支援解碼（編碼：%s）；可匯出原始負載"), s->codec); txt(cr, ix + 14, by - 8, 11.5, 0, P.warn, t); }
	if (can_audio && button(cr, bx, by, w1, 32, l1, B_PRIMARY)) { play_stream = s; request_action(1); if (AUTH.granted) run_action(s); }
	if (can_audio) bx += w1 + 6;
	if (can_audio && button(cr, bx, by, btn_w(cr, l2) - 6, 32, l2, B_NORMAL)) { play_stream = s; request_action(2); if (AUTH.granted) run_action(s); }
	if (can_audio) bx += btn_w(cr, l2);
	if (vid && button(cr, bx, by, btn_w(cr, l4) - 6, 32, l4, B_NORMAL)) { play_stream = s; request_action(4); if (AUTH.granted) run_action(s); }
	if (vid) bx += btn_w(cr, l4);
	if (!s->srtp && button(cr, bx, by, btn_w(cr, l3) - 6, 32, l3, B_NORMAL)) { play_stream = s; request_action(3); if (AUTH.granted) run_action(s); }
	if (!s->srtp) bx += btn_w(cr, l3);
	if (button(cr, bx, by, btn_w(cr, l5) - 6, 32, l5, B_NORMAL)) { snprintf(flt_buf, sizeof flt_buf, "rtp.ssrc == 0x%08x", s->ssrc); goto_filter(flt_buf); }
	if (aud_have && play_stream == s) { box(cr, x, y2, w, h2, 12, P.bg, 1); draw_wave(cr, x, y2, w, h2); if (button(cr, x + w - 96, y2 + 6, 82, 28, _("返回分析"), B_GHOST)) { play_stop(); aud_have = 0; for (int i = 0; i < 2; i++) pk_audio_free(&AUD[i]); } }
}
static void page_voip(cairo_t *cr, double cx, double cw, double cy, double ch)
{
	double x = cx + 20, w = cw - 40, y = cy + 12;
	if (!have_data) { txtc(cr, cx + cw / 2, cy + ch / 2, 14, 0, P.dim, _("先開啟檔案或開始擷取")); return; }
	static const char *subs[] = { N_("呼叫"), N_("RTP 串流") }; segment(cr, x, y, 34, subs, 2, &voip_sub);
	char b[200]; snprintf(b, sizeof b, _("%d 通呼叫　%d 條 RTP 串流"), AN.ncall, AN.nrtp); txt(cr, x + 230, y + 17, 12, 0, P.dim, b);
	if (AUTH.granted) { box(cr, x + w - 330, y + 2, 330, 30, 15, P.warn, 0.18); txtc(cr, x + w - 165, y + 17, 12, 1, P.warn, _("本工作階段已授權還原音訊（已記入稽核紀錄）")); }
	else txtr(cr, x + w, y + 17, 12, 0, P.dim, _("預設只統計；還原成可聽音訊需要授權"));
	y += 44; double h = cy + ch - y - 12;
	if (voip_sub == 0) page_voip_calls(cr, x, y, w, h); else page_voip_streams(cr, x, y, w, h);
}

/* ---------------------------------------------------------------- 設定頁 */
static void save_settings(void)
{
	char b[40];
	pk_conf_set("promisc", set_promisc ? "1" : "0"); snprintf(b, sizeof b, "%d", set_ring_mb); pk_conf_set("ring_mb", b); snprintf(b, sizeof b, "%d", set_snap); pk_conf_set("snaplen", b); snprintf(b, sizeof b, "%d", set_jb); pk_conf_set("jb_ms", b);
	snprintf(b, sizeof b, "%.2f", set_mos_warn); pk_conf_set("mos_warn", b); snprintf(b, sizeof b, "%.2f", set_mos_bad); pk_conf_set("mos_bad", b); pk_conf_set("anon_default", anon ? "1" : "0");
	char cb[32] = ""; for (size_t i = 0; i < PK_LEN(CR); i++) strcat(cb, CR[i].on ? "1" : "0"); pk_conf_set("color_rules", cb);
	if (nifs && sel_if < nifs) pk_conf_set("iface", IFS[sel_if].name);
}
static void load_settings(void)
{
	set_promisc = pk_conf_int("promisc", 0); set_ring_mb = pk_conf_int("ring_mb", 256); set_snap = pk_conf_int("snaplen", 262144); set_jb = pk_conf_int("jb_ms", 0);
	set_mos_warn = atof(pk_conf_get("mos_warn", "4.0")); set_mos_bad = atof(pk_conf_get("mos_bad", "3.6")); anon = pk_conf_int("anon_default", 0);
	const char *cb = pk_conf_get("color_rules", ""); for (size_t i = 0; i < PK_LEN(CR) && cb[i]; i++) CR[i].on = cb[i] == '1';
	notice_ok = pk_notice_accepted();
}
static int stepper(cairo_t *cr, double x, double y, double *v, double lo, double hi, double st, const char *fmt)
{
	char b[40]; snprintf(b, sizeof b, fmt, *v); int ch = 0;
	if (button(cr, x, y, 32, 30, "−", B_NORMAL) && *v - st >= lo - 1e-9) { *v -= st; ch = 1; }
	txtc(cr, x + 32 + 34, y + 15, 13, 1, P.text, b);
	if (button(cr, x + 100, y, 32, 30, "+", B_NORMAL) && *v + st <= hi + 1e-9) { *v += st; ch = 1; }
	return ch;
}
static void page_settings(cairo_t *cr, double cx, double cw, double cy, double ch)
{
	double x = cx + 24, w = cw - 48, y = cy + 14 - set_scroll; double top = cy;
	if (inside(cx, cy, cw, ch) && !modal_open && wheel_) set_scroll += wheel_ * 60; if (set_scroll < 0) set_scroll = 0;
	cairo_save(cr); cairo_rectangle(cr, cx, cy, cw, ch); cairo_clip(cr); clip_top_ = top;
	int ch1 = 0;
	/* 使用須知 */
	card(cr, x, y, w, 76); txt(cr, x + 20, y + 26, 14, 1, P.text, _("使用須知")); txt(cr, x + 20, y + 52, 12, 0, P.dim, notice_ok ? _("已同意（改版時會再問一次）") : _("尚未同意：不能開始擷取"));
	if (button(cr, x + w - 150, y + 20, 130, 36, _("重新閱讀"), B_NORMAL)) { notice_ok = 0; notice_chk = 0; }
	y += 90;
	/* 擷取 */
	card(cr, x, y, w, 232); txt(cr, x + 20, y + 26, 14, 1, P.text, _("擷取"));
	txt(cr, x + 20, y + 62, 13, 0, P.text, _("預設網卡")); txt(cr, x + 220, y + 62, 13, 1, P.accent, nifs && sel_if < nifs ? IFS[sel_if].name : "-");
	if (button(cr, x + 340, y + 46, 90, 32, _("下一張"), B_NORMAL) && nifs) { sel_if = (sel_if + 1) % nifs; ch1 = 1; }
	txt(cr, x + 20, y + 106, 13, 0, P.text, _("混雜模式")); if (toggle(cr, x + 220, y + 94, &set_promisc)) ch1 = 1;
	static const char *rl[] = { N_("64 MB"), N_("256 MB"), N_("1 GB") }; int rv = set_ring_mb <= 64 ? 0 : set_ring_mb <= 256 ? 1 : 2;
	txt(cr, x + 20, y + 148, 13, 0, P.text, _("環形緩衝大小")); if (segment(cr, x + 220, y + 134, 30, rl, 3, &rv)) { set_ring_mb = rv == 0 ? 64 : rv == 1 ? 256 : 1024; ch1 = 1; }
	static const char *sl[] = { N_("完整"), N_("1518"), N_("128") }; int sv = set_snap > 2000 ? 0 : set_snap > 200 ? 1 : 2;
	txt(cr, x + 20, y + 190, 13, 0, P.text, _("快照長度（snaplen）")); if (segment(cr, x + 220, y + 176, 30, sl, 3, &sv)) { set_snap = sv == 0 ? 262144 : sv == 1 ? 1518 : 128; ch1 = 1; }
	y += 246;
	/* VoIP */
	card(cr, x, y, w, 232); txt(cr, x + 20, y + 26, 14, 1, P.text, _("VoIP 品質與還原"));
	static const char *jl[] = { N_("自適應"), "40 ms", "80 ms", "200 ms" }; int jv = set_jb == 0 ? 0 : set_jb <= 40 ? 1 : set_jb <= 80 ? 2 : 3;
	txt(cr, x + 20, y + 66, 13, 0, P.text, _("抖動緩衝（還原時的模擬）")); if (segment(cr, x + 300, y + 52, 30, jl, 4, &jv)) { set_jb = jv == 0 ? 0 : jv == 1 ? 40 : jv == 2 ? 80 : 200; ch1 = 1; }
	txt(cr, x + 20, y + 112, 13, 0, P.text, _("MOS 門檻：高於此值＝綠燈")); if (stepper(cr, x + 300, y + 97, &set_mos_warn, 3.0, 4.4, 0.1, "%.1f")) { ch1 = 1; for (int i = 0; i < AN.nrtp; i++) AN.rtp[i]->lamp = AN.rtp[i]->mos >= set_mos_warn ? 0 : AN.rtp[i]->mos >= set_mos_bad ? 1 : 2; AN.mos_warn = set_mos_warn; }
	txt(cr, x + 20, y + 156, 13, 0, P.text, _("MOS 門檻：低於此值＝紅燈")); if (stepper(cr, x + 300, y + 141, &set_mos_bad, 2.0, 4.0, 0.1, "%.1f")) { ch1 = 1; for (int i = 0; i < AN.nrtp; i++) AN.rtp[i]->lamp = AN.rtp[i]->mos >= set_mos_warn ? 0 : AN.rtp[i]->mos >= set_mos_bad ? 1 : 2; AN.mos_bad = set_mos_bad; }
	para(cr, x + 20, y + 186, w - 40, 11.5, P.dim, 16, _("MOS 是依 E-model 簡化版算出的估計值。還原成可聽音訊永遠需要在該工作階段另外勾選「我已取得授權」。"), 1);
	y += 246;
	/* 顏色規則 */
	card(cr, x, y, w, 70 + (int)PK_LEN(CR) / 3 * 36); txt(cr, x + 20, y + 26, 14, 1, P.text, _("封包列表顏色規則"));
	for (size_t i = 0; i < PK_LEN(CR); i++) { double cxx = x + 20 + (double)(i % 3) * (w - 40) / 3, cyy = y + 48 + (double)(i / 3) * 36;
		box(cr, cxx, cyy, 22, 22, 5, P.dark ? CR[i].dark : CR[i].lite, 1); fillc(cr, P.line, 1); pm_rrect(cr, cxx, cyy, 22, 22, 5, 5); cairo_set_line_width(cr, 1); cairo_stroke(cr);
		txte(cr, cxx + 32, cyy + 11, 140, 13, 0, P.text, _(CR[i].name)); if (toggle(cr, cxx + 190 > x + w - 60 ? x + w - 60 : cxx + 190, cyy - 1, &CR[i].on)) ch1 = 1; }
	y += 84 + (int)PK_LEN(CR) / 3 * 36;
	/* 隱私 */
	card(cr, x, y, w, 190); txt(cr, x + 20, y + 26, 14, 1, P.text, _("隱私與稽核紀錄"));
	txt(cr, x + 20, y + 66, 13, 0, P.text, _("去識別化（預設開啟與否）")); if (toggle(cr, x + 300, y + 54, &anon)) ch1 = 1;
	para(cr, x + 20, y + 90, w - 40, 11.5, P.dim, 16, _("開啟後，畫面、複製與匯出會遮蔽 IP 末段、MAC 後半、SIP 帳號與電話號碼中間數字、主機名稱。"), 1);
	if (button(cr, x + 20, y + 134, 150, 36, _("查看稽核紀錄"), B_NORMAL)) { free(audit_txt); audit_txt = pk_audit_read(); audit_view = 1; audit_scroll = 0; }
	if (button(cr, x + 182, y + 134, 150, 36, _("清除稽核紀錄"), B_NORMAL)) { pk_audit_clear(); free(audit_txt); audit_txt = pk_audit_read(); toast("%s", _("已清除稽核紀錄")); }
	if (button(cr, x + 344, y + 134, 190, 36, _("清除目前擷取資料"), B_DANGER)) {
		if (capturing) stop_capture(); state_reset(); if (have_data) { pk_an_free(&AN); pk_cap_free(&CAP); } have_data = 0; cap_ever = 0; cur_path[0] = 0; toast("%s", _("已清除記憶體中的封包資料"));
	}
	y += 204;
	cairo_restore(cr); clip_top_ = 0;
	double total = y + set_scroll - cy; if (set_scroll > total - ch + 20) set_scroll = total - ch + 20 > 0 ? (int)(total - ch + 20) : 0;
	if (ch1) save_settings();
}
static void audit_modal(cairo_t *cr)
{
	double pw = W_ * 0.8, ph = H_ * 0.75, px = (W_ - pw) / 2, py = (H_ - ph) / 2; box(cr, 0, 0, W_, H_, 0, 0x000000, 0.45); card(cr, px, py, pw, ph);
	txt(cr, px + 20, py + 28, 16, 1, P.text, _("稽核紀錄")); txt(cr, px + 20, py + 50, 12, 0, P.dim, _("只記錄時間、動作與串流，不含封包或通話內容；只存在本機（權限 0600）。"));
	if (mbutton(cr, px + pw - 100, py + 14, 80, 32, _("關閉"), B_NORMAL)) audit_view = 0;
	cairo_save(cr); cairo_rectangle(cr, px + 10, py + 66, pw - 20, ph - 76); cairo_clip(cr); mono(cr, 11.5);
	if (inside(px, py, pw, ph) && wheel_) audit_scroll += wheel_ * 45; if (audit_scroll < 0) audit_scroll = 0;
	double ly = py + 84 - audit_scroll; const char *p = audit_txt ? audit_txt : ""; int nl = 0; for (const char *q = p; *q; q++) if (*q == '\n') nl++;
	if (!nl) { cairo_restore(cr); txtc(cr, px + pw / 2, py + ph / 2, 13, 0, P.dim, _("沒有紀錄")); return; }
	/* 由新到舊 */
	const char *e = p + strlen(p);
	while (e > p) { const char *s = e - 1; if (*s == '\n') { e = s; s = e; } while (s > p && s[-1] != '\n') s--; if (e > s) { char b[300]; snprintf(b, sizeof b, "%.*s", (int)(e - s < 299 ? e - s : 299), s); for (char *q = b; *q; q++) if (*q == '\t') *q = ' '; if (ly > py + 60 && ly < py + ph) { fillc(cr, P.text, 1); cairo_move_to(cr, px + 18, ly); cairo_show_text(cr, b); } ly += 16; } e = s > p ? s - 1 : p; if (s == p) break; }
	cairo_restore(cr);
	if (audit_scroll > (int)(nl * 16 - ph + 80) && nl * 16 > ph - 80) audit_scroll = (int)(nl * 16 - ph + 80);
}

/* ---------------------------------------------------------------- 對話框：使用須知、授權確認、追蹤串流、註解 */
static void notice_modal(cairo_t *cr)
{
	box(cr, 0, 0, W_, H_, 0, 0x000000, 0.5);
	double pw = MIN(W_ - 40, 780), ph = MIN(H_ - 30, 640), px = (W_ - pw) / 2, py = (H_ - ph) / 2; card(cr, px, py, pw, ph);
	cairo_surface_t *ic = pk_app_icon(40); cairo_set_source_surface(cr, ic, px + 24, py + 20); cairo_paint(cr); cairo_surface_destroy(ic);
	txt(cr, px + 76, py + 36, 18, 1, P.text, _("使用須知（請先閱讀）"));
	box(cr, px + 24, py + 76, pw - 48, 62, 10, P.warn, 0.16); box(cr, px + 24, py + 76, 4, 62, 2, P.warn, 1);
	para(cr, px + 42, py + 82, pw - 84, 13.5, P.text, 20, _("擷取並重組網路通訊，等於監聽通訊。各國與地區對於擷取他人通訊有嚴格規範，未經授權可能違法。"), 1);
	double y = py + 156; const char *t[] = {
		_("請只在你自己有權管理、或已取得授權的網路與設備上使用。建議在公司或組織內先取得書面授權。"),
		_("預設只做品質與統計分析（RTP 的抖動、遺失、MOS 估計、SIP 呼叫流程）；不會把通話還原成可聽的聲音或影像。"),
		_("要還原成可聽音訊或影像檔，每個工作階段都要另外勾選「我已取得授權」並確認；播放與匯出都會寫入本機的稽核紀錄（時間、串流、動作，不含內容）。"),
		_("不會自動儲存或上傳任何封包；擷取需要你明確按下開始，結束時會詢問是否儲存。加密的流量（TLS、SRTP）不會被破解，只做統計。"),
		_("擷取範圍：在交換式網路上，預設只看得到進出本機的流量與廣播／多播；整段網路需要交換器的鏡像埠或混雜模式。沒有權限時不能擷取，但仍可開啟已有的 pcap 檔做分析。"),
	};
	for (int i = 0; i < 5; i++) { cairo_new_path(cr); fillc(cr, P.accent, 1); cairo_arc(cr, px + 34, y + 10, 3, 0, 7); cairo_fill(cr); y += para(cr, px + 48, y, pw - 80, 13, P.text, 19, t[i], 1) + 10; }
	double by = py + ph - 62;
	checkbox(cr, px + 28, by - 40, _("我已閱讀並了解，只會在有權限或已取得授權的網路上使用"), &notice_chk, 1);
	if (mbutton(cr, px + pw - 330, by, 130, 40, _("離開"), B_NORMAL)) pm_ui_close(U);
	box(cr, px + pw - 190, by, 166, 40, 8, notice_chk ? P.accent : P.line, 1); txtc(cr, px + pw - 107, by + 20, 13, 1, notice_chk ? 0xffffff : P.dim, _("同意並繼續"));
	if (notice_chk && mclk(px + pw - 190, by, 166, 40)) { notice_ok = 1; pk_notice_accept(); }
}
static void auth_modal(cairo_t *cr)
{
	box(cr, 0, 0, W_, H_, 0, 0x000000, 0.5);
	double pw = MIN(W_ - 40, 640), ph = 360, px = (W_ - pw) / 2, py = (H_ - ph) / 2; card(cr, px, py, pw, ph);
	lamp(cr, 1, px + 44, py + 44, 16); txt(cr, px + 74, py + 44, 18, 1, P.text, _("還原成可聽的內容需要授權"));
	double y = py + 80;
	y += para(cr, px + 28, y, pw - 56, 13.5, P.text, 20, _("把 RTP 還原成可播放的聲音或影像，等於還原通話內容。這可能涉及他人的通訊，未經授權可能違法。"), 1) + 10;
	y += para(cr, px + 28, y, pw - 56, 13, P.dim, 19, _("這個選擇只對目前的擷取檔（工作階段）有效。播放與匯出都會寫入本機稽核紀錄（時間、串流、動作；不含內容），匯出的檔名與中繼資料會標示來源與時間。SRTP 等加密內容不會被解密。"), 1) + 14;
	checkbox(cr, px + 28, y + 4, _("我已取得授權（自己的通話，或已有書面授權的測試與障礙排除）"), &auth_chk, 1);
	double by = py + ph - 62;
	if (mbutton(cr, px + pw - 330, by, 130, 40, _("取消"), B_NORMAL)) { auth_dialog = 0; auth_pending_action = 0; pk_audit("authorization-cancelled", "session", ""); }
	box(cr, px + pw - 190, by, 166, 40, 8, auth_chk ? P.accent : P.line, 1); txtc(cr, px + pw - 107, by + 20, 13, 1, auth_chk ? 0xffffff : P.dim, _("確認並繼續"));
	if (auth_chk && mclk(px + pw - 190, by, 166, 40)) { AUTH.granted = 1; snprintf(AUTH.who, sizeof AUTH.who, "gui"); pk_audit("authorization-granted", cur_path[0] ? cur_path : "live-capture", "session"); auth_dialog = 0; }
}
typedef struct { int dir, gap; char t[170]; } FLine; static FLine *fl; static int nfl, flcap, fl_mode = -1;
static void follow_build(void)
{
	free(fl); fl = NULL; nfl = flcap = 0; fl_mode = fol_mode;
	for (int k = 0; k < FOL.n && nfl < 30000; k++) {
		PkSeg *s = &FOL.s[k];
		if (nfl + 2 >= flcap) { flcap = flcap ? flcap * 2 : 512; fl = realloc(fl, (size_t)flcap * sizeof *fl); }
		if (s->gap) { fl[nfl].dir = s->dir; fl[nfl].gap = s->gap; snprintf(fl[nfl].t, sizeof fl[nfl].t, _("［缺口：缺 %d 位元組］"), s->gap); nfl++; continue; }
		if (fol_mode == 1) { for (uint32_t o = 0; o < s->len && nfl < 30000; o += 16) { if (nfl + 2 >= flcap) { flcap *= 2; fl = realloc(fl, (size_t)flcap * sizeof *fl); } char b[100]; int q = snprintf(b, sizeof b, "%04x  ", o); for (uint32_t j = 0; j < 16; j++) q += o + j < s->len ? snprintf(b + q, sizeof b - (size_t)q, "%02x ", s->p[o + j]) : snprintf(b + q, sizeof b - (size_t)q, "   "); q += snprintf(b + q, sizeof b - (size_t)q, " "); for (uint32_t j = 0; j < 16 && o + j < s->len; j++) b[q++] = isprint(s->p[o + j]) ? (char)s->p[o + j] : '.'; b[q] = 0; fl[nfl].dir = s->dir; fl[nfl].gap = 0; snprintf(fl[nfl].t, sizeof fl[nfl].t, "%s", b); nfl++; } }
		else { uint32_t st = 0; for (uint32_t o = 0; o <= s->len && nfl < 30000; o++) if (o == s->len || s->p[o] == '\n' || o - st >= 150) { if (nfl + 2 >= flcap) { flcap *= 2; fl = realloc(fl, (size_t)flcap * sizeof *fl); } size_t L = o - st; if (L > 150) L = 150; char b[170]; size_t q = 0; for (size_t j = 0; j < L; j++) { unsigned char ch = s->p[st + j]; b[q++] = fol_mode == 2 ? (char)(isprint(ch) ? ch : '.') : (isprint(ch) || ch >= 0x80 ? (char)ch : ch == '\t' ? ' ' : ch == '\r' ? ' ' : '.'); } b[q] = 0; if (o < s->len || L) { fl[nfl].dir = s->dir; fl[nfl].gap = 0; snprintf(fl[nfl].t, sizeof fl[nfl].t, "%s", b); nfl++; } st = o + (o < s->len && s->p[o] == '\n' ? 1 : 0); } }
	}
}
static void follow_export(void)
{
	static const PmFileType ty[] = { { "raw", "raw" } }; char out[600]; int t = 0;
	if (!pm_file_dialog(_("匯出串流"), "pomelo-packets", pk_app_icon, 1, NULL, "stream.raw", ty, 1, &t, out, sizeof out)) return;
	int fd = open(out, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600); if (fd < 0) { toast("%s", _("無法寫入")); return; }
	for (int k = 0; k < FOL.n; k++) if (!FOL.s[k].gap) { if (write(fd, FOL.s[k].p, FOL.s[k].len) < 0) break; }
	close(fd); pk_audit("export-stream", out, ""); toast(_("已匯出到 %s"), out);
}
static void follow_modal(cairo_t *cr)
{
	if (fl_mode != fol_mode) follow_build();
	box(cr, 0, 0, W_, H_, 0, 0x000000, 0.5);
	double pw = W_ - 80, ph = H_ - 70, px = 40, py = 30; card(cr, px, py, pw, ph);
	char b[300]; snprintf(b, sizeof b, "%s %s  ⇄  %s", fol_udp ? _("追蹤 UDP 串流") : _("追蹤 TCP 串流"), FOL.ends[0], FOL.ends[1]); txte(cr, px + 20, py + 28, pw - 400, 15, 1, P.text, b);
	snprintf(b, sizeof b, _("%s → %s：%llu 位元組　%s → %s：%llu 位元組%s"), FOL.ends[0], FOL.ends[1], (unsigned long long)FOL.bytes[0], FOL.ends[1], FOL.ends[0], (unsigned long long)FOL.bytes[1], FOL.gaps ? _("　（有缺口：封包遺失或沒擷取到）") : ""); txte(cr, px + 20, py + 52, pw - 40, 12, 0, FOL.gaps ? P.warn : P.dim, b);
	static const char *ml[] = { "ASCII", N_("十六進位"), N_("原始") }; 
	double sx = px + pw - 460; for (int i = 0; i < 3; i++) { double bw = 80; box(cr, sx + i * (bw + 4), py + 14, bw, 30, 8, fol_mode == i ? P.accent : P.hover, 1); txtc(cr, sx + i * (bw + 4) + bw / 2, py + 29, 12.5, fol_mode == i, fol_mode == i ? 0xffffff : P.text, _(ml[i])); if (mclk(sx + i * (bw + 4), py + 14, bw, 30)) { fol_mode = i; fol_scroll = 0; } }
	if (mbutton(cr, px + pw - 190, py + 14, 80, 30, _("匯出…"), B_NORMAL)) follow_export();
	if (mbutton(cr, px + pw - 100, py + 14, 80, 30, _("關閉"), B_NORMAL)) { fol_open = 0; }
	cairo_save(cr); cairo_rectangle(cr, px + 8, py + 70, pw - 16, ph - 78); cairo_clip(cr); mono(cr, 12);
	if (inside(px, py, pw, ph) && wheel_) fol_scroll += wheel_ * 51; if (fol_scroll < 0) fol_scroll = 0; if (fol_scroll > nfl * 16 - (int)(ph - 90)) fol_scroll = nfl * 16 - (int)(ph - 90) > 0 ? nfl * 16 - (int)(ph - 90) : 0;
	for (int i = fol_scroll / 16; i < nfl; i++) { double yy = py + 82 + i * 16 - fol_scroll; if (yy > py + ph) break; if (yy < py + 70) continue;
		box(cr, px + 10, yy - 12, pw - 20, 16, 0, fl[i].gap ? P.warn : fl[i].dir ? P.info : P.bad, fl[i].gap ? 0.2 : 0.12);
		char t[180]; snprintf(t, sizeof t, "%s", fl[i].t); if (anon) pk_anon_text(t, sizeof t); fillc(cr, P.text, 1); cairo_move_to(cr, px + 16, yy); cairo_show_text(cr, t); }
	cairo_restore(cr);
	if (!nfl) txtc(cr, px + pw / 2, py + ph / 2, 14, 0, P.dim, _("這條串流沒有資料"));
	txt(cr, px + 20, py + ph - 10, 11, 0, P.dim, _("紅＝第一個位址送出、藍＝對方送出（依序號重組，處理重傳與重疊）"));
}
static void comment_modal(cairo_t *cr)
{
	box(cr, 0, 0, W_, H_, 0, 0x000000, 0.4);
	double pw = 520, ph = 190, px = (W_ - pw) / 2, py = (H_ - ph) / 2; card(cr, px, py, pw, ph);
	txt(cr, px + 24, py + 30, 15, 1, P.text, _("封包註解"));
	int saved = modal_open; modal_open = 0; int r = input(cr, px + 24, py + 52, pw - 48, 38, comment_buf, sizeof comment_buf, 77, _("輸入註解…"), 0); modal_open = saved;
	if (mbutton(cr, px + pw - 270, py + ph - 60, 120, 38, _("取消"), B_NORMAL)) comment_open = 0;
	if (mbutton(cr, px + pw - 140, py + ph - 60, 116, 38, _("儲存"), B_PRIMARY) || r == 2) { pk_comment_set(&CAP, (uint32_t)comment_pkt, comment_buf); comment_open = 0; }
}

/* ---------------------------------------------------------------- 主迴圈 */
static char pending_filter[1100]; static int pending_open, menu_kind, menu_wait;
static void start_prepare(void)
{
	if (g_prep.bpf[0]) snprintf(cap_bpf, sizeof cap_bpf, "%s", g_prep.bpf);
	if (g_prep.iface[0]) { load_ifaces(); for (int i = 0; i < nifs; i++) if (!strcmp(IFS[i].name, g_prep.iface)) sel_if = i; }
	if (g_prep.active) {
		prep_banner = 1;
		char f[1100]; snprintf(f, sizeof f, "%s", g_prep.dfilter);
		time_t a, b; char t[200];
		if (g_prep.since[0] && pk_valid_iso(g_prep.since, &a)) { snprintf(t, sizeof t, "frame.time_epoch >= %lld", (long long)a); size_t L = strlen(f); snprintf(f + L, sizeof f - L, "%s%s%s%s", L ? " and (" : "", L ? "" : "", t, ""); if (L) strncat(f, ")", sizeof f - strlen(f) - 1); }
		if (g_prep.until[0] && pk_valid_iso(g_prep.until, &b)) { snprintf(t, sizeof t, "frame.time_epoch <= %lld", (long long)b); size_t L = strlen(f); snprintf(f + L, sizeof f - L, "%s(%s)", L ? " and " : "", t); }
		snprintf(flt_buf, sizeof flt_buf, "%s", f); snprintf(pending_filter, sizeof pending_filter, "%s", f);
		if (g_prep.dfilter[0] && !g_prep.file[0]) { tab = T_CAP; }
	}
	if (g_prep.file[0]) { snprintf(cur_path, sizeof cur_path, "%s", g_prep.file); pending_open = 1; }
}
static void build(PmUI *u)
{
	U = u; pal_set(pm_dark); cairo_t *cr = u->cr; W_ = u->w; H_ = u->h; mx_ = u->mx; my_ = u->my; now_ = time(NULL);
	wheel_ = pm_ui_wheel_steps; pm_ui_wheel_steps = 0;
	if (getenv("PK_TEST_MOUSE")) sscanf(getenv("PK_TEST_MOUSE"), "%d,%d", &mx_, &my_);
	frames++;
	if (frames == 1) { load_settings(); has_netscan = have_cmd("pomelo-netscan"); start_prepare(); }
	pm_font(cr, 13, 0); fillc(cr, P.bg, 1); cairo_paint(cr);
	rc_flag = pm_ui_rclick_at(u, &rc_x, &rc_y);
	modal_open = !notice_ok || auth_dialog || fol_open || comment_open || audit_view;
	double cy = TB_H + TAB_H + 3, ch = H_ - cy - SB_H; double cx = 0, cw = W_;
	if (frames > 1 && pending_open && !job_busy && notice_ok) { pending_open = 0; job_start(1, g_prep.file); }
	if (tab == T_CAP && have_data == 0 && !modal_open && 0) {}
	cairo_save(cr); cairo_rectangle(cr, 0, cy, W_, ch); cairo_clip(cr); clip_top_ = cy; dflag = tab != T_SET;
	switch (tab) {
	case T_SUM: page_summary(cr, cx, cw, cy); break;
	case T_CAP: page_capture(cr, cx, cw, cy, ch); break;
	case T_STAT: page_stats(cr, cx, cw, cy, ch); break;
	case T_EXP: page_expert(cr, cx, cw, cy, ch); break;
	case T_VOIP: page_voip(cr, cx, cw, cy, ch); break;
	case T_SET: page_settings(cr, cx, cw, cy, ch); break;
	}
	cairo_restore(cr); clip_top_ = 0; dflag = 0;
	draw_toolbar(cr); draw_tabs(cr); draw_status(cr);
	/* 篩選錯誤提示（紅字說明哪裡錯）與自動完成 */
	if (flt_err[0] && focus_id == 1) {
		char b[300]; snprintf(b, sizeof b, _("第 %d 個字元附近：%s"), flt_errpos + 1, flt_err); pm_font(cr, 12, 0); double bw = pm_textw(cr, b) + 28;
		box(cr, 238, TB_H + 2, bw, 30, 8, P.bad, 1); txt(cr, 252, TB_H + 17, 12, 1, 0xffffff, b);
	} else if (focus_id == 1 && flt_buf[0]) {
		char *w = strrchr(flt_buf, ' '); w = w ? w + 1 : flt_buf; size_t wl = strlen(w); int k = 0;
		if (wl >= 2) for (int i = 0; i < pk_filter_nfields() && k < 6; i++) { const char *kind; const char *nm = pk_filter_field_name(i, &kind); if (!strncmp(nm, w, wl) && strcmp(nm, w)) { if (!k) { box(cr, 238, TB_H + 2, 330, 8 + 24 * 6, 8, P.card, 1); } txt(cr, 250, TB_H + 18 + k * 24, 12, 0, P.text, nm); txtr(cr, 556, TB_H + 18 + k * 24, 11, 0, P.dim, kind); k++; } }
		if (k) txt(cr, 250, TB_H + 18 + k * 24, 10.5, 0, P.dim, _("按 Tab 自動完成"));
	}
	if (status[0] && now_ < status_until) {
		pm_font(cr, 13, 0); double tw = pm_textw(cr, status) + 32, tx = (W_ - tw) / 2, ty = H_ - SB_H - 54;
		box(cr, tx, ty, tw, 36, 18, P.dark ? 0x4a4e57 : 0x2b2f38, 0.96); txt(cr, tx + 16, ty + 18, 13, 0, 0xffffff, status);
	}
	/* 對話框（最上層） */
	dflag = fol_open;
	if (!notice_ok) notice_modal(cr);
	else if (auth_dialog) auth_modal(cr);
	else if (fol_open) follow_modal(cr);
	else if (comment_open) comment_modal(cr);
	else if (audit_view) audit_modal(cr);
	dflag = 0;
	if (auth_pending_action && AUTH.granted && !auth_dialog) { PkRtp *s = sel_rtp >= 0 && sel_rtp < AN.nrtp ? AN.rtp[sel_rtp] : NULL; run_action(s); }
	if (U->key == XK_Escape && !modal_open && focus_id != 1) { sel_row = -1; }
	if (U->key == XK_Escape) { if (fol_open) fol_open = 0; else if (audit_view) audit_view = 0; else if (comment_open) comment_open = 0; }
	if (getenv("PK_TEST_ACTIONS")) {                                   /* 測試用：截圖腳本以環境變數指定初始畫面（Xvfb 沒有真人操作） */
		static int done; if (!done && frames > 1 && !job_busy && (have_data || !g_prep.file[0])) { done = 1; const char *a = getenv("PK_TEST_ACTIONS"); char *c = strdup(a), *s = c, *t;
			while ((t = strsep(&s, ";"))) { if (!strncmp(t, "tab=", 4)) tab = atoi(t + 4); else if (!strncmp(t, "sub=", 4)) { voip_sub = atoi(t + 4); stat_sub = atoi(t + 4); } else if (!strncmp(t, "call=", 5)) sel_call = atoi(t + 5); else if (!strncmp(t, "rtp=", 4)) sel_rtp = atoi(t + 4);
				else if (!strncmp(t, "pkt=", 4)) { int p = atoi(t + 4); sel_row = p; select_packet(p); } else if (!strncmp(t, "field=", 6) && sel_pkt >= 0) { int f = atoi(t + 6); if (f < DT.n) { sel_field = f; hex_off = DT.f[f].off; hex_len = DT.f[f].len; } }
				else if (!strncmp(t, "filter=", 7)) { snprintf(flt_buf, sizeof flt_buf, "%s", t + 7); set_filter(flt_buf); } else if (!strncmp(t, "follow=", 7)) { fol_id = atoi(t + 7); pk_follow_free(&FOL); fol_have = pk_follow_tcp(&AN, &CAP, (uint32_t)fol_id, &FOL) == 0; fol_open = fol_have; fol_udp = 0; fol_mode = 0; }
				else if (!strcmp(t, "auth")) { auth_dialog = 1; auth_chk = 1; auth_pending_action = 0; } else if (!strcmp(t, "grant")) { AUTH.granted = 1; } else if (!strncmp(t, "play=", 5)) { sel_rtp = atoi(t + 5); play_stream = AN.rtp[sel_rtp]; AUTH.granted = 1; for (int i = 0; i < 2; i++) pk_audio_free(&AUD[i]); if (!pk_media_audio(&AN, &CAP, play_stream, &AUTH, set_jb, &AUD[0])) { PkRtp *rv = rev_of(play_stream); if (rv) pk_media_audio(&AN, &CAP, rv, &AUTH, set_jb, &AUD[1]); aud_have = 1; } }
				else if (!strcmp(t, "anon")) anon = 1; else if (!strcmp(t, "audit")) { audit_txt = pk_audit_read(); audit_view = 1; } else if (!strncmp(t, "menu=", 5)) { menu_kind = !strcmp(t + 5, "pkt") ? 1 : !strcmp(t + 5, "stream") ? 2 : 0; }
				else if (!strncmp(t, "ns=", 3)) netscan_cmd("--show-device", t + 3); else if (!strcmp(t, "nsconf")) netscan_cmd("--show-findings", "conflicts"); else if (!strncmp(t, "sip=", 4)) sip_open_pkt = atoi(t + 4); else if (!strcmp(t, "notice")) { notice_ok = 0; } }
			free(c); U->again = 1; } }
	if (menu_kind && ++menu_wait > 3) { int k = menu_kind; menu_kind = 0; if (getenv("PK_DEBUG")) fprintf(stderr, "menu k=%d sel=%lld\n", k, (long long)sel_pkt); if (k == 1) packet_menu(300, 200); }

	if (frames == 3 && getenv("PK_DEBUG")) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); extern long pk_t_start_ms; fprintf(stderr, "first-frame-ms=%ld\n", ts.tv_sec * 1000L + ts.tv_nsec / 1000000L - pk_t_start_ms); }
	if (frames == 1 && getenv("PK_DEBUG")) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); extern long pk_t_start_ms; fprintf(stderr, "first-build-done-ms=%ld\n", ts.tv_sec * 1000L + ts.tv_nsec / 1000000L - pk_t_start_ms); }
}
static void tick(PmUI *u)
{
	now_ = time(NULL); int busy = 0;
	if (status[0] && now_ >= status_until) { status[0] = 0; pm_ui_redraw(u); }
	if (job_done) {
		job_done = 0; pthread_join(job_th, NULL); job_busy = 0;
		if (job_kind == 1) {
			if (NEWCAP) { install_loaded(job_arg); if (pending_filter[0]) { snprintf(flt_buf, sizeof flt_buf, "%s", pending_filter); set_filter(pending_filter); pending_filter[0] = 0; } if (g_prep.active) tab = pending_filter[0] || flt_buf[0] ? T_CAP : T_SUM; }
			else { toast("%s", job_err[0] ? job_err : _("無法開啟")); cur_path[0] = 0; }
		} else if (job_kind == 2) { free(VIEW); VIEW = NVIEW; NV = NNV; view_all = NVIEW_ALL; NVIEW = NULL; sel_row = -1; list_scroll_px = 0; if (view_all && VIEW) { free(VIEW); VIEW = NULL; } if (!view_all && sort_col) view_sort(); }
		pm_ui_redraw(u);
	}
	if (job_busy || menu_kind) { busy = 1; pm_ui_redraw(u); }
	if (capturing) {
		busy = 1; analysis_pump();
		if (!CP.running) { stop_capture(); toast("%s", CP.err[0] ? CP.err : _("擷取結束")); }
		if (view_all == 0 && flt_applied[0] && 0) {}
		pm_ui_redraw(u);
	}
	if (focus_id) { pulse_phase++; pm_ui_redraw(u); busy = 1; }
	pm_ui_tick_ms(busy ? (capturing ? 250 : 120) : (aud_pid > 0 ? 200 : 1500));
}
long pk_t_start_ms;
int pk_gui_main(int argc, char **argv)
{
	(void)argc; (void)argv;
	setlocale(LC_ALL, "");
	pm_ui_native = 1;
	int r = pm_ui_run(_("封包分析器"), "pomelo-packets", 1280, 820, build, tick, 1500, pk_app_icon);
	play_stop();
	if (capturing) { pk_capture_stop(&CP); capturing = 0; }
	if (have_data && CAP.n && !cur_path[0] && !getenv("PK_NO_SAVE_PROMPT")) {          /* 結束時詢問是否儲存：不自動儲存任何封包 */
		const char *b[] = { _("不儲存"), _("儲存…") };
		if (pm_ask(_("尚未儲存的擷取"), "pomelo-packets", pk_app_icon, _("這次擷取的封包只在記憶體裡，關閉後就會消失。要儲存嗎？"), b, 2, 0, 0) == 1) do_save(1, 0);
	}
	return r;
}
