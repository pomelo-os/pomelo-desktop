/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui.c — 顯卡監視的視窗（全部自繪；用 libpomelo 的 pm_ui_run，X11 與原生 Wayland 都能跑）
 *
 * 設計原則「一眼看懂」：總覽第一個畫面就是結論——頂端橫幅（綠／橘／紅＋一句話）與彙總（總顯示記憶體、總功耗、載入的模型數），
 * 每張顯卡一張卡片（顯示記憶體圓環、使用率、溫度、功耗、時脈），建議放在下方（標題、為什麼重要、建議做法、按鈕）。
 * 色彩語意：綠＝正常、橘＝注意、紅＝問題；每種狀態另有文字，不只靠顏色。
 *
 * 效能：開啟時只畫外框，取樣在背景執行緒（NVML 或長駐的 nvidia-smi）；視窗不可見（或暫停）就停止取樣；
 * 模型偵測（連本機服務，逾時 1 秒）在另一條背景執行緒，UI 不會被卡住。 */
#define _GNU_SOURCE
#include "gpu.h"
#include <pomelo.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/wait.h>

typedef struct { unsigned bg, side, card, line, text, dim, accent, good, warn, bad, hover, track; int dark; } Pal;
static Pal P;
static PmUI *U;
static int W_, H_, mx_, my_;
enum { T_OVER, T_PROC, T_MODEL, T_GUIDE, T_SET, T_N };
static const char *const tab_names[T_N] = { N_("總覽"), N_("處理程序"), N_("AI 模型"), N_("驅動說明"), N_("{顯卡監視}設定") };
#define SIDE_W 224
static int tab = T_OVER, sel_gpu = -1, frames;
static int scroll_[T_N + 1];
static double content_h;
static int wheel_;

/* 資料 */
static Collector *C;
static Snap S;
static GHist HI;
static unsigned seq;
static AlertSet AL;
static GpCfg CFG;
static int have_data;
static char status[300];
static time_t status_until, now_;

/* 模型（背景執行緒） */
static pthread_mutex_t ms_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ms_cv = PTHREAD_COND_INITIALIZER;
static pthread_t ms_th;
static ModelSet MS, MSW;
static unsigned ms_gen, ms_seen;
static int ms_started, ms_stop, ms_want, ms_refresh_installed = 1, ms_visible = 1;
static Snap MSsnap;

/* 設定與操作狀態 */
static int hist_view, paused, metric_mask = (1 << M_UTIL) | (1 << M_VRAM) | (1 << M_TEMP);
static Guide GD;
static int guide_distro;      /* 0 = 這台電腦、1 Ubuntu 2 Debian 3 Fedora 4 Rocky */
static int guide_dirty = 1;
static int proc_expand = -1, proc_filter_pid, proc_filter_gpu = -1;
static char proc_filter_name[64];
static int model_sel = -1;
static char menu_text[1200];
static int menu_pid, menu_gpu;
static int vis_prev = 1;
static char admin_out[8192];
static int admin_busy, admin_done;
static pthread_t admin_th;
static char show_params[32], show_quant[32], show_family[32], show_name[128];
static pthread_t show_th;
static volatile int show_busy, show_done;
static char settings_dirs[400];
static int rc_x, rc_y, rc_flag;
static double clip_top_;
static int ptr_x = -1, ptr_y = -1, ptr_ok;
static double chart_x, chart_y, chart_w, chart_h;      /* 折線圖在視窗中的位置（滑鼠在上面時加快更新，懸停提示才跟得上） */

/* ---------------------------------------------------------------- 繪圖小工具（同 netscan 的風格） */
static void pal_set(int dark)
{
	if (dark) P = (Pal){ .bg = 0x17191d, .side = 0x1f2227, .card = 0x23262c, .line = 0x383d46, .text = 0xe8eaee, .dim = 0x9aa1ad, .accent = 0x5aa2ff, .good = 0x4cc57d, .warn = 0xffa93a, .bad = 0xff6b6b, .hover = 0x2d3139, .track = 0x363b44, .dark = 1 };
	else P = (Pal){ .bg = 0xf4f6f9, .side = 0xe9edf2, .card = 0xffffff, .line = 0xd6dbe3, .text = 0x1b1f27, .dim = 0x626a77, .accent = 0x2468d1, .good = 0x1f8a4c, .warn = 0xc77412, .bad = 0xc92a2a, .hover = 0xe6eaf0, .track = 0xe3e7ee, .dark = 0 };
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
	pm_rrect(cr, x, y, w, h, r, r);
	fillc(cr, c, a);
	cairo_fill(cr);
}
static void card(cairo_t *cr, double x, double y, double w, double h)
{
	box(cr, x - 0.5, y - 0.5, w + 1, h + 1, 12, P.line, 1);
	box(cr, x, y, w, h, 11.5, P.card, 1);
}
/* 文字一律先檢查 UTF-8：固定長度的緩衝區把泰文、俄文等多位元組字元切在中間時，cairo 會把整個 context 設成錯誤狀態，
 * 之後所有東西都畫不出來。這裡只取到合法的前綴。 */
static const char *u8ok(const char *s, char *buf, size_t n)
{
	size_t i = 0, o = 0;
	while (s[i] && o + 5 < n) {
		unsigned char c = (unsigned char)s[i];
		size_t l = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
		int ok = l != 0;
		for (size_t k = 1; ok && k < l; k++) if (((unsigned char)s[i + k] & 0xC0) != 0x80) ok = 0;
		if (!ok) break;
		memcpy(buf + o, s + i, l);
		o += l; i += l;
	}
	buf[o] = 0;
	return buf;
}
static void txt(cairo_t *cr, double x, double yc, double size, int bold, unsigned col, const char *s)
{
	char u[1200];
	pm_font(cr, size, bold);
	fillc(cr, col, 1);
	pm_text(cr, x, yc, u8ok(s, u, sizeof u));
}
static void txtr(cairo_t *cr, double xr, double yc, double size, int bold, unsigned col, const char *s)
{
	char u[1200];
	s = u8ok(s, u, sizeof u);
	pm_font(cr, size, bold);
	fillc(cr, col, 1);
	pm_text(cr, xr - pm_textw(cr, s), yc, s);
}
static void txtc(cairo_t *cr, double xc, double yc, double size, int bold, unsigned col, const char *s)
{
	char u[1200];
	s = u8ok(s, u, sizeof u);
	pm_font(cr, size, bold);
	fillc(cr, col, 1);
	pm_text(cr, xc - pm_textw(cr, s) / 2, yc, s);
}
static void txte(cairo_t *cr, double x, double yc, double w, double size, int bold, unsigned col, const char *s)
{
	char b[400], u[1200];
	pm_font(cr, size, bold);
	pm_ellipsize(cr, u8ok(s, u, sizeof u), w, b, sizeof b);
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
static int inside(double x, double y, double w, double h) { return mx_ >= x && mx_ < x + w && my_ >= y && my_ < y + h && my_ >= clip_top_; }
static int hov(double x, double y, double w, double h) { return inside(x, y, w, h); }
static int clk(double x, double y, double w, double h)
{
	if (!U->clicked || U->claimed || !inside(x, y, w, h)) return 0;
	U->claimed = 1;
	return 1;
}
/* 右鍵：在這個區域按右鍵就回傳 1 */
static int rc_used;
static int rclk(double x, double y, double w, double h)
{
	if (!(rc_flag && !rc_used && rc_x >= x && rc_x < x + w && rc_y >= y && rc_y < y + h)) return 0;
	rc_used = 1;
	U->mx = rc_x + 22; U->my = rc_y + 12;      /* pm_ui_menu 會往左上退 (20, 10)，見 libpomelo 的 pm_ui_item_rclick */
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
	for (int i = 0; i < n; i++) { pm_font(cr, 13, 0); ws[i] = pm_textw(cr, labels[i]) + 24; tot += ws[i]; }
	box(cr, x, y, tot + 4, h, 9, P.dark ? 0x353941 : 0xe2e6ec, 1);
	double xx = x + 2;
	int ch = 0;
	for (int i = 0; i < n; i++) {
		int sel = *v == i;
		if (sel) box(cr, xx, y + 2, ws[i], h - 4, 7, P.dark ? 0x5b616d : 0xffffff, 1);
		txtc(cr, xx + ws[i] / 2, y + h / 2, 13, sel, sel ? P.text : P.dim, labels[i]);
		if (clk(xx, y, ws[i], h) && *v != i) { *v = i; ch = 1; }
		xx += ws[i];
	}
	return ch;
}
static double seg_w(cairo_t *cr, const char *const *labels, int n)
{
	double t = 4;
	pm_font(cr, 13, 0);
	for (int i = 0; i < n; i++) t += pm_textw(cr, labels[i]) + 24;
	return t;
}
static void chip(cairo_t *cr, double x, double yc, const char *s, unsigned col, double *wout)
{
	pm_font(cr, 11.5, 1);
	double w = pm_textw(cr, s) + 18;
	box(cr, x, yc - 11, w, 22, 11, col, P.dark ? 0.22 : 0.14);
	txt(cr, x + 9, yc, 11.5, 1, col, s);
	if (wout) *wout = w;
}
static void toast(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void toast(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(status, sizeof status, fmt, ap);
	va_end(ap);
	status_until = time(NULL) + 5;
}
static void copy_text(const char *t)
{
	int pf[2];
	if (pipe(pf)) return;
	if (fork() == 0) { dup2(pf[0], 0); close(pf[1]); execlp("sh", "sh", "-c", "wl-copy 2>/dev/null || xclip -selection clipboard 2>/dev/null", (char *)NULL); _exit(127); }
	close(pf[0]);
	if (write(pf[1], t, strlen(t))) {}
	close(pf[1]);
	toast("%s", _("已複製"));
}

/* ---------------------------------------------------------------- 資料格式 */
static unsigned sev_col(int sev) { return sev == SEV_BAD ? P.bad : sev == SEV_WARN ? P.warn : P.good; }
static unsigned temp_col(double t) { return t >= CFG.temp_crit ? P.bad : t >= CFG.temp_warn ? P.warn : P.good; }
static unsigned mem_col(double pct) { return pct >= CFG.mem_crit ? P.bad : pct >= CFG.mem_warn ? P.warn : P.accent; }
static const char *kind_name(int k) { return k == GK_INTEGRATED ? _("內建") : k == GK_VIRTUAL ? _("虛擬") : _("獨立"); }
static void f_pct(char *b, size_t n, double v) { if (v < 0) gp_cpy(b, n, "—"); else snprintf(b, n, "%.0f%%", v); }
static void f_vram(char *b, size_t n, const Gpu *g)
{
	char a[24], c[24];
	if (g->vtotal <= 0) { gp_cpy(b, n, _("與系統共用")); return; }
	gp_human(a, sizeof a, (double)g->vused); gp_human(c, sizeof c, (double)g->vtotal);
	snprintf(b, n, "%s / %s", a, c);
}
static double vram_pct(const Gpu *g) { return g->vtotal > 0 && g->vused >= 0 ? 100.0 * (double)g->vused / (double)g->vtotal : -1; }

static cairo_surface_t *app_icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	pm_rrect(cr, 8, 8, 112, 112, 26, 26);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 8, 0, 120);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.17, 0.19, 0.24);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.07, 0.08, 0.11);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	pm_rrect(cr, 20, 36, 88, 54, 7, 7);               /* 顯示卡本體 */
	cairo_set_source_rgb(cr, 0.13, 0.55, 0.38);
	cairo_fill(cr);
	pm_rrect(cr, 24, 40, 80, 46, 5, 5);
	cairo_set_source_rgb(cr, 0.10, 0.12, 0.15);
	cairo_fill(cr);
	for (int i = 0; i < 2; i++) {                      /* 兩顆風扇 */
		double cx = 46 + i * 36, cy = 63;
		cairo_arc(cr, cx, cy, 15, 0, 2 * M_PI);
		cairo_set_source_rgb(cr, 0.20, 0.23, 0.28);
		cairo_fill(cr);
		cairo_set_source_rgb(cr, 0.19, 0.82, 0.35);
		cairo_set_line_width(cr, 3.2);
		for (int k = 0; k < 5; k++) { double a = k * 2 * M_PI / 5 + i * 0.5; cairo_move_to(cr, cx, cy); cairo_arc(cr, cx, cy, 12, a, a + 0.7); cairo_close_path(cr); cairo_fill(cr); }
		cairo_arc(cr, cx, cy, 3.2, 0, 2 * M_PI);
		cairo_set_source_rgb(cr, 0.10, 0.12, 0.15);
		cairo_fill(cr);
	}
	cairo_set_source_rgb(cr, 0.85, 0.7, 0.25);         /* 金手指 */
	for (int i = 0; i < 9; i++) { cairo_rectangle(cr, 28 + i * 8, 94, 5, 8); cairo_fill(cr); }
	cairo_destroy(cr);
	return s;
}

/* ---------------------------------------------------------------- 背景工作 */
static void *ms_loop(void *a)
{
	static ModelSet W;
	int cycle = 0;
	(void)a;
	pthread_mutex_lock(&ms_mu);
	while (!ms_stop) {
		while (!ms_stop && !ms_visible) pthread_cond_wait(&ms_cv, &ms_mu);
		if (ms_stop) break;
		static Snap sn;
		sn = MSsnap;
		int inst = ms_refresh_installed || cycle % 6 == 0;
		ms_refresh_installed = 0;
		ms_want = 0;
		pthread_mutex_unlock(&ms_mu);
		if (cycle % 6 == 0) gp_container_names();
		if (inst) { gp_models_detect(&sn, &CFG, &W); gp_models_installed(&sn, &CFG, &W); }
		else { ModelSet keep = W; gp_models_detect(&sn, &CFG, &W); memcpy(W.i, keep.i, sizeof keep.i); W.ni = keep.ni; for (int i = 0; i < W.ni; i++) { W.i[i].loaded = 0; for (int k = 0; k < W.nl; k++) if (!strcmp(W.l[k].name, W.i[i].name)) W.i[i].loaded = 1; W.i[i].fit = gp_fit(W.i[i].size, &sn); } }
		cycle++;
		pthread_mutex_lock(&ms_mu);
		MSW = W;
		ms_gen++;
		if (ms_stop) break;
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += 5;
		while (!ms_stop && !ms_want && ms_visible) { if (pthread_cond_timedwait(&ms_cv, &ms_mu, &ts) == ETIMEDOUT) break; }
	}
	pthread_mutex_unlock(&ms_mu);
	return NULL;
}
static void ms_kick(void)
{
	pthread_mutex_lock(&ms_mu);
	ms_want = 1;
	ms_refresh_installed = 1;
	pthread_cond_broadcast(&ms_cv);
	pthread_mutex_unlock(&ms_mu);
}

static void *admin_run(void *a)
{
	(void)a;
	const char *h = getenv("POMELO_GPU_ADMIN");
	char cmd[300];
	snprintf(cmd, sizeof cmd, "pkexec %s", h && *h ? h : "/usr/libexec/pomelo/pomelo-gpu-admin");
	char *o = h && *h ? pm_run(h) : pm_run(cmd);
	snprintf(admin_out, sizeof admin_out, "%s", o ? o : "");
	free(o);
	admin_done = 1;
	return NULL;
}
static void *show_run(void *a)
{
	(void)a;
	if (gp_ollama_show(show_name, show_params, sizeof show_params, show_quant, sizeof show_quant, show_family, sizeof show_family) != 0) show_params[0] = 0, show_quant[0] = 0;
	show_done = 1;
	return NULL;
}

/* 視窗看得到嗎？X11 看 map 狀態與 _NET_WM_STATE_HIDDEN；原生 Wayland 沒有這個資訊，視為看得到 */
static int window_visible(PmUI *u)
{
	if (u->wl || !dpy || !u->win) return 1;
	XWindowAttributes wa;
	if (!XGetWindowAttributes(dpy, u->win, &wa) || wa.map_state != IsViewable) return 0;
	Atom st = XInternAtom(dpy, "_NET_WM_STATE", True), hid = XInternAtom(dpy, "_NET_WM_STATE_HIDDEN", True), type;
	int fmt;
	unsigned long n, rest;
	unsigned char *d = NULL;
	int vis = 1;
	if (st && hid && XGetWindowProperty(dpy, u->win, st, 0, 32, False, XA_ATOM, &type, &fmt, &n, &rest, &d) == Success && d) {
		for (unsigned long i = 0; i < n; i++) if (((Atom *)d)[i] == hid) vis = 0;
		XFree(d);
	}
	return vis;
}

/* 通知（選用）：同一警示 30 分鐘內一次 */
static struct { char key[40]; time_t t; } notified[32];
static void notify_alerts(void)
{
	if (!CFG.notify) return;
	for (int i = 0; i < AL.n; i++) {
		char key[40];
		snprintf(key, sizeof key, "%s/%d", AL.a[i].id, AL.a[i].gpu);
		int slot = -1;
		for (int k = 0; k < 32; k++) if (!strcmp(notified[k].key, key)) slot = k;
		if (slot < 0) for (int k = 0; k < 32; k++) if (!notified[k].key[0]) { slot = k; break; }
		if (slot < 0) slot = 0;
		if (!strcmp(notified[slot].key, key) && now_ - notified[slot].t < 1800) continue;
		gp_cpy(notified[slot].key, sizeof notified[slot].key, key);
		notified[slot].t = now_;
		if (fork() == 0) {
			if (dpy) close(ConnectionNumber(dpy));
			execlp("notify-send", "notify-send", "-a", "pomelo-gpu", "-u", AL.a[i].sev == SEV_BAD ? "critical" : "normal", AL.a[i].title, AL.a[i].detail, (char *)NULL);
			_exit(127);
		}
	}
}

static void cfg_reload(void)
{
	gp_cfg_load(&CFG);
	if (C) gp_collect_reload(C);
}
static void cfg_set_int(const char *k, int v) { char key[64]; snprintf(key, sizeof key, "gpu.%s", k); pm_conf_set_int(key, v); cfg_reload(); }
static void cfg_set_str(const char *k, const char *v) { char key[64]; snprintf(key, sizeof key, "gpu.%s", k); pm_conf_set(key, v); cfg_reload(); }
static int rule_off(const char *id) { size_t l = strlen(id); for (const char *p = CFG.off; *p && (p = strstr(p, id)); p += l) if ((p == CFG.off || p[-1] == ',') && (p[l] == ',' || !p[l])) return 1; return 0; }
static void rule_set(const char *id, int off)
{
	char nw[300] = "", t[300];
	gp_cpy(t, sizeof t, CFG.off);
	for (char *sv, *p = strtok_r(t, ",", &sv); p; p = strtok_r(NULL, ",", &sv)) if (strcmp(p, id)) { if (nw[0]) strcat(nw, ","); strncat(nw, p, sizeof nw - strlen(nw) - 2); }
	if (off) { if (nw[0]) strcat(nw, ","); strncat(nw, id, sizeof nw - strlen(nw) - 2); }
	cfg_set_str("off", nw);
}

static void data_update(void)
{
	Snap ns;
	static GHist nh;
	static Snap tmp;
	(void)ns;
	if (!C) return;
	if (gp_collect_get(C, &tmp, &nh, &seq)) {
		S = tmp; HI = nh;
		if (!have_data) ms_kick();                  /* 第一筆資料到了：用真的顯卡資料重新判斷模型放不放得下 */
		have_data = 1;
		gp_alerts(&S, &CFG, &AL);
		guide_dirty = 1;
		pthread_mutex_lock(&ms_mu);
		MSsnap = S;
		pthread_mutex_unlock(&ms_mu);
		notify_alerts();
		if (sel_gpu >= S.n) sel_gpu = -1;
		U->again = 0;
		pm_ui_redraw(U);
	}
	pthread_mutex_lock(&ms_mu);
	if (ms_gen != ms_seen) { MS = MSW; ms_seen = ms_gen; pm_ui_redraw(U); }
	pthread_mutex_unlock(&ms_mu);
}

/* ---------------------------------------------------------------- 側欄 */
static void glyph(cairo_t *cr, int i, double cx, double cy, double s, unsigned col)
{
	cairo_new_path(cr);
	fillc(cr, col, 1);
	cairo_set_line_width(cr, 1.8);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	switch (i) {
	case T_OVER: pm_rrect(cr, cx - s / 2, cy - s / 3, s, s * 0.66, 3, 3); cairo_stroke(cr); cairo_arc(cr, cx - s * 0.18, cy, s * 0.17, 0, 2 * M_PI); cairo_stroke(cr); cairo_arc(cr, cx + s * 0.18, cy, s * 0.17, 0, 2 * M_PI); cairo_stroke(cr); break;
	case T_PROC: for (int k = 0; k < 3; k++) { cairo_move_to(cr, cx - s / 2, cy - s / 3 + k * s / 3); cairo_line_to(cr, cx + s / 2, cy - s / 3 + k * s / 3); cairo_stroke(cr); } break;
	case T_MODEL: cairo_move_to(cr, cx, cy - s / 2); cairo_line_to(cr, cx + s / 2, cy - s / 5); cairo_line_to(cr, cx + s / 2, cy + s / 5); cairo_line_to(cr, cx, cy + s / 2); cairo_line_to(cr, cx - s / 2, cy + s / 5); cairo_line_to(cr, cx - s / 2, cy - s / 5); cairo_close_path(cr); cairo_stroke(cr); break;
	case T_GUIDE: cairo_arc(cr, cx, cy, s / 2, 0, 2 * M_PI); cairo_stroke(cr); pm_font(cr, s, 1); pm_text(cr, cx - pm_textw(cr, "?") / 2, cy, "?"); break;
	default: cairo_arc(cr, cx, cy, s / 2.6, 0, 2 * M_PI); cairo_stroke(cr); for (int k = 0; k < 8; k++) { double a = k * M_PI / 4; cairo_move_to(cr, cx + cos(a) * s / 2.6, cy + sin(a) * s / 2.6); cairo_line_to(cr, cx + cos(a) * s / 2, cy + sin(a) * s / 2); cairo_stroke(cr); }
	}
}

static int guide_needed(void)
{
	if (!have_data) return 0;
	for (int i = 0; i < S.n; i++) if (S.g[i].vendor == GV_NVIDIA && S.g[i].status != GS_OK) return 1;
	return S.smi_fail;
}

static void draw_side(cairo_t *cr)
{
	box(cr, 0, 0, SIDE_W, H_, 0, P.side, 1);
	fillc(cr, P.line, 1);
	cairo_rectangle(cr, SIDE_W - 1, 0, 1, H_);
	cairo_fill(cr);
	cairo_surface_t *ic = app_icon(34);
	cairo_set_source_surface(cr, ic, 16, 16);
	cairo_paint(cr);
	cairo_surface_destroy(ic);
	txt(cr, 58, 28, 15, 1, P.text, _("顯卡監視"));
	txte(cr, 58, 46, SIDE_W - 66, 11, 0, P.dim, _("用量 · 溫度 · AI 模型"));
	for (int i = 0; i < T_N; i++) {
		double y = 74 + i * 38 + (i == T_SET ? 8 : 0);
		int sel = tab == i, hv = hov(10, y, SIDE_W - 20, 36);
		if (sel) box(cr, 10, y, SIDE_W - 20, 36, 9, P.accent, 1);
		else if (hv) box(cr, 10, y, SIDE_W - 20, 36, 9, P.hover, 1);
		glyph(cr, i, 30, y + 18, 16, sel ? 0xffffff : P.dim);
		txte(cr, 48, y + 18, SIDE_W - 74, 13.5, sel, sel ? 0xffffff : P.text, _(tab_names[i]));
		if (i == T_GUIDE && guide_needed()) { cairo_arc(cr, SIDE_W - 26, y + 18, 5, 0, 2 * M_PI); fillc(cr, sel ? 0xffffff : P.bad, 1); cairo_fill(cr); }
		if (i == T_MODEL && MS.nl) { char b[16]; snprintf(b, sizeof b, "%d", MS.nl); box(cr, SIDE_W - 44, y + 9, 26, 18, 9, sel ? 0xffffff : P.accent, 1); txtc(cr, SIDE_W - 31, y + 18, 11, 1, sel ? P.accent : 0xffffff, b); }
		if (clk(10, y, SIDE_W - 20, 36)) {
			tab = i;
			if (i == T_OVER) sel_gpu = -1;
			if (i == T_MODEL) ms_kick();
			pm_ui_redraw(U);
		}
	}
	/* 底部：資料來源與狀態 */
	const char *sr = have_data ? S.source : "";
	if (sr[0]) {
		txt(cr, 18, H_ - 62, 11, 1, P.dim, _("資料來源"));
		char b[300];
		pm_font(cr, 11, 0);
		pm_ellipsize(cr, sr, SIDE_W - 30, b, sizeof b);
		txt(cr, 18, H_ - 44, 11, 0, P.text, b);
		if (!strncmp(sr, "nvidia-smi", 10) && strlen(sr) > 30) { const char *pp = strstr(sr, "（"); if (pp) { pm_ellipsize(cr, pp, SIDE_W - 30, b, sizeof b); txt(cr, 18, H_ - 28, 10.5, 0, P.dim, b); } }
	}
	if (paused) txt(cr, 18, H_ - 82, 11.5, 1, P.warn, _("已暫停"));
}

/* ---------------------------------------------------------------- 總覽 */
static void ring(cairo_t *cr, double cx, double cy, double r, double pct, unsigned col)
{
	cairo_set_line_width(cr, 10);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_new_path(cr);
	cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
	fillc(cr, P.track, 1);
	cairo_stroke(cr);
	if (pct > 0) {
		double f = pct > 100 ? 1 : pct / 100;
		cairo_new_path(cr);
		cairo_arc(cr, cx, cy, r, -M_PI / 2, -M_PI / 2 + f * 2 * M_PI);
		fillc(cr, col, 1);
		cairo_stroke(cr);
	}
}
static void bar(cairo_t *cr, double x, double y, double w, double h, double frac, unsigned col)
{
	box(cr, x, y, w, h, h / 2, P.track, 1);
	if (frac > 0) box(cr, x, y, w * (frac > 1 ? 1 : frac) < h ? h : w * (frac > 1 ? 1 : frac), h, h / 2, col, 1);
}
static int gpu_sev(int gi) { int s = SEV_OK; for (int i = 0; i < AL.n; i++) if (AL.a[i].gpu == gi && AL.a[i].sev > s) s = AL.a[i].sev; return s; }

static void stat_row(cairo_t *cr, double x, double y, double w, const char *label, const char *val, double frac, unsigned col)
{
	txt(cr, x, y, 12, 0, P.dim, label);
	txtr(cr, x + w, y, 12.5, 1, P.text, val);
	bar(cr, x, y + 11, w, 5, frac, col);
}

static void open_detail(int gi)
{
	sel_gpu = gi;
	scroll_[T_OVER] = 0;
	const Gpu *g = &S.g[gi];
	int mk = 0;
	static const int pick[] = { M_UTIL, M_VRAM, M_TEMP, M_POWER };
	for (size_t i = 0; i < LEN_(pick); i++) if (gp_metric(g, pick[i]) >= 0) mk |= 1 << pick[i];
	if (!mk) mk = 1 << M_CLOCK;
	metric_mask = mk;
}
static void gpu_menu_fn(const Arg *a)
{
	if (a->i == 0) copy_text(menu_text);
	else if (a->i == 1) { open_detail(menu_gpu); pm_ui_redraw(U); }
	else if (a->i == 2) { ms_kick(); toast("%s", _("重新整理中…")); }
	else if (a->i == 3) { paused = !paused; gp_collect_pause(C, paused); }
	else if (a->i == 4) { tab = T_SET; pm_ui_redraw(U); }
}
static void summary_text(int gi, char *out, size_t n)
{
	char vr[80], th[120];
	const Gpu *g = &S.g[gi];
	f_vram(vr, sizeof vr, g);
	gp_throttle_text(g->throttle, th, sizeof th);
	snprintf(out, n, "%s  [%s %s]  GPU %.0f%%  %s %s  %.0f°C  %.0f W  %.0f MHz%s%s", g->name, g->driver, g->drvver, g->util, _("顯示記憶體"), vr, g->temp, g->power, g->gclk, th[0] ? "  " : "", th);
}

static void gpu_card(cairo_t *cr, double x, double y, double w, double h, int gi, int compact)
{
	const Gpu *g = &S.g[gi];
	int hv = hov(x, y, w, h);
	card(cr, x, y, w, h);
	if (hv) { box(cr, x - 1, y - 1, w + 2, h + 2, 12.5, P.accent, 0.35); box(cr, x, y, w, h, 11.5, P.card, 1); }
	int sv = g->status != GS_OK ? SEV_BAD : gpu_sev(gi);
	if (g->status == GS_NODRV && !strcmp(g->note, "nouveau")) sv = SEV_WARN;
	/* 標頭 */
	txte(cr, x + 18, y + 24, w - 130, 15, 1, P.text, g->name);
	char sub[220];
	snprintf(sub, sizeof sub, "%s · %s%s%s%s%s", kind_name(g->kind), g->driver[0] ? g->driver : "—", g->drvver[0] ? " " : "", g->drvver, g->pci[0] ? " · PCI " : "", g->pci);
	txte(cr, x + 18, y + 44, w - 36, 11.5, 0, P.dim, sub);
	{
		const char *st = sv == SEV_BAD ? _("問題") : sv == SEV_WARN ? _("{狀態}注意") : _("正常");
		pm_font(cr, 11.5, 1);
		double cw = pm_textw(cr, st) + 34;
		unsigned col = sev_col(sv);
		box(cr, x + w - cw - 14, y + 13, cw, 22, 11, col, P.dark ? 0.22 : 0.14);
		cairo_arc(cr, x + w - cw - 14 + 12, y + 24, 3.5, 0, 2 * M_PI);
		fillc(cr, col, 1);
		cairo_fill(cr);
		txt(cr, x + w - cw - 14 + 22, y + 24, 11.5, 1, col, st);
	}
	double top = y + 66;
	if (g->status != GS_OK) {
		const char *msg = g->status == GS_LOST ? _("顯卡失去連線") : g->status == GS_COMM ? _("無法與 NVIDIA 驅動通訊") : gp_note_text(g->note);
		para(cr, x + 18, top, w - 36, 13, P.text, 19, msg, 1);
		if (g->status != GS_LOST && button(cr, x + 18, y + h - 46, btn_w(cr, _("查看驅動說明")), 30, _("查看驅動說明"), B_PRIMARY)) { tab = T_GUIDE; }
		goto done;
	}
	/* 顯示記憶體圓環 */
	double pct = vram_pct(g);
	double rcx = x + 18 + 44, rcy = top + 46;
	if (pct >= 0) {
		ring(cr, rcx, rcy, 36, pct, mem_col(pct));
		char b[16];
		snprintf(b, sizeof b, "%.0f%%", pct);
		txtc(cr, rcx, rcy - 4, 19, 1, P.text, b);
		txtc(cr, rcx, rcy + 14, 10.5, 0, P.dim, _("顯示記憶體"));
		char a[24], c[24], bb[60];
		gp_human(a, sizeof a, (double)g->vused); gp_human(c, sizeof c, (double)g->vtotal);
		snprintf(bb, sizeof bb, "%s / %s", a, c);
		txtc(cr, rcx, rcy + 54, 11.5, 0, P.text, bb);
	} else {
		box(cr, x + 18, top + 4, 88, 88, 12, P.track, 1);
		txtc(cr, rcx, rcy - 6, 11.5, 1, P.dim, _("顯示記憶體"));
		txtc(cr, rcx, rcy + 12, 11, 0, P.dim, g->kind == GK_VIRTUAL ? _("沒有資料") : _("與系統共用"));
	}
	/* 右邊的數值列 */
	double rx = x + 132, rw = w - 132 - 18, ry = top + 4, step = compact ? 28 : 30;
	char v[64];
	int nrow = 0;
	if (g->util >= 0) { f_pct(v, sizeof v, g->util); stat_row(cr, rx, ry, rw, _("使用率"), v, g->util / 100, P.accent); ry += step; nrow++; }
	if (g->temp >= 0) { snprintf(v, sizeof v, "%.0f °C", g->temp); stat_row(cr, rx, ry, rw, _("溫度"), v, g->temp / 105, temp_col(g->temp)); ry += step; nrow++; }
	if (g->power >= 0) {
		if (g->plimit > 0) snprintf(v, sizeof v, "%.0f / %.0f W", g->power, g->plimit); else snprintf(v, sizeof v, "%.0f W", g->power);
		stat_row(cr, rx, ry, rw, _("功耗"), v, g->plimit > 0 ? g->power / g->plimit : g->power / 400, g->plimit > 0 && g->power / g->plimit > 0.95 ? P.warn : P.accent);
		ry += step; nrow++;
	}
	if (g->gclk >= 0) {
		if (g->gclk_max > 0) snprintf(v, sizeof v, "%.0f / %.0f MHz", g->gclk, g->gclk_max); else snprintf(v, sizeof v, "%.0f MHz", g->gclk);
		stat_row(cr, rx, ry, rw, _("圖形時脈"), v, g->gclk_max > 0 ? g->gclk / g->gclk_max : 0, P.accent);
		ry += step; nrow++;
	}
	if (g->fan >= 0 || g->fan_rpm >= 0) {
		if (g->fan >= 0) snprintf(v, sizeof v, "%.0f%%", g->fan); else snprintf(v, sizeof v, "%.0f RPM", g->fan_rpm);
		stat_row(cr, rx, ry, rw, _("風扇"), v, g->fan >= 0 ? g->fan / 100 : g->fan_rpm / 3000, P.accent);
		nrow++;
	}
	if (nrow < 3 && gp_note_text(g->note)[0]) para(cr, rx, ry + 4, rw, 12, P.dim, 18, gp_note_text(g->note), 1);
	(void)compact;
	/* 小標籤 */
	{
		double cx2 = x + 18, cy2 = y + h - 20, cwid;
		char b[200], th[160];
		if (g->gen > 0) { snprintf(b, sizeof b, "PCIe Gen%d x%d", g->gen, g->width); chip(cr, cx2, cy2, b, g->width_max > 0 && g->width < g->width_max ? P.warn : P.dim, &cwid); cx2 += cwid + 6; }
		if (g->pstate >= 0) { chip(cr, cx2, cy2, gp_pstate_name(g->pstate), P.dim, &cwid); cx2 += cwid + 6; }
		gp_throttle_text(g->throttle, th, sizeof th);
		if (th[0]) { snprintf(b, sizeof b, "%s：%s", _("降頻"), th); pm_font(cr, 11.5, 1); if (cx2 + pm_textw(cr, b) + 24 < x + w) { chip(cr, cx2, cy2, b, P.warn, &cwid); cx2 += cwid + 6; } }
		if (g->ecc == 1) { chip(cr, cx2, cy2, "ECC", g->ecc_err > 0 ? P.warn : P.dim, &cwid); cx2 += cwid + 6; }
		if (g->mig == 1) { chip(cr, cx2, cy2, "MIG", P.accent, &cwid); cx2 += cwid + 6; }
		if (g->outputs[0] && cx2 + 90 < x + w) { snprintf(b, sizeof b, "%s", g->outputs); txte(cr, cx2 + 4, cy2, x + w - cx2 - 22, 11, 0, P.dim, b); }
	}
done:
	if (clk(x, y, w, h)) { open_detail(gi); pm_ui_redraw(U); }
	if (rclk(x, y, w, h)) {
		summary_text(gi, menu_text, sizeof menu_text);
		menu_gpu = gi;
		static MenuItem m[5];
		m[0] = (MenuItem){ N_("複製摘要"), gpu_menu_fn, { .i = 0 } };
		m[1] = (MenuItem){ N_("查看詳情"), gpu_menu_fn, { .i = 1 } };
		m[2] = (MenuItem){ N_("重新整理"), gpu_menu_fn, { .i = 2 } };
		m[3] = (MenuItem){ paused ? N_("繼續取樣") : N_("暫停取樣"), gpu_menu_fn, { .i = 3 } };
		m[4] = (MenuItem){ N_("設定…"), gpu_menu_fn, { .i = 4 } };
		pm_ui_menu(U, m, 5);
	}
}

static void banner(cairo_t *cr, double x, double y, double w)
{
	int sev = !have_data || S.n == 0 ? (S.smi_fail ? SEV_BAD : SEV_OK) : AL.sev;
	char hl[300];
	if (!have_data) gp_cpy(hl, sizeof hl, _("讀取顯卡資料中…"));
	else gp_headline(&S, &AL, hl, sizeof hl);
	unsigned col = !have_data || S.n == 0 ? P.dim : sev_col(sev);
	box(cr, x - 0.5, y - 0.5, w + 1, 96 + 1, 14.5, col, 0.55);
	box(cr, x, y, w, 96, 14, mix(P.card, col, P.dark ? 0.16 : 0.08), 1);
	cairo_arc(cr, x + 48, y + 48, 24, 0, 2 * M_PI);
	fillc(cr, col, 1);
	cairo_fill(cr);
	cairo_set_line_width(cr, 4);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	fillc(cr, 0xffffff, 1);
	if (have_data && S.n && sev == SEV_OK) { cairo_move_to(cr, x + 38, y + 49); cairo_line_to(cr, x + 45, y + 56); cairo_line_to(cr, x + 59, y + 40); cairo_stroke(cr); }
	else if (have_data && sev == SEV_WARN) { cairo_move_to(cr, x + 48, y + 36); cairo_line_to(cr, x + 48, y + 52); cairo_stroke(cr); cairo_arc(cr, x + 48, y + 60, 2.4, 0, 2 * M_PI); cairo_fill(cr); }
	else if (have_data && sev == SEV_BAD) { cairo_move_to(cr, x + 39, y + 39); cairo_line_to(cr, x + 57, y + 57); cairo_move_to(cr, x + 57, y + 39); cairo_line_to(cr, x + 39, y + 57); cairo_stroke(cr); }
	else { cairo_arc(cr, x + 48, y + 48, 8, 0, 2 * M_PI); cairo_stroke(cr); }
	/* 右側彙總 */
	double bx = x + w - 20;
	long long ut = 0, tt = 0;
	double pw = 0;
	for (int i = 0; have_data && i < S.n; i++) { if (S.g[i].vtotal > 0 && S.g[i].kind != GK_VIRTUAL) { ut += S.g[i].vused > 0 ? S.g[i].vused : 0; tt += S.g[i].vtotal; } if (S.g[i].power > 0) pw += S.g[i].power; }
	char b1[40], b2[40], b3[40], a[24], c[24];
	gp_human(a, sizeof a, (double)ut); gp_human(c, sizeof c, (double)tt);
	snprintf(b1, sizeof b1, "%s / %s", a, c);
	snprintf(b2, sizeof b2, "%.0f W", pw);
	snprintf(b3, sizeof b3, "%d", MS.nl);
	const char *lb[3] = { _("顯示記憶體"), _("總功耗"), _("載入的模型") };
	const char *vl[3] = { tt ? b1 : "—", pw > 0 ? b2 : "—", b3 };
	double sx = bx;
	int ns = w > 880 ? 3 : w > 640 ? 2 : 0;
	for (int i = ns - 1; i >= 0; i--) {
		pm_font(cr, 18, 1);
		double ww = pm_textw(cr, vl[i]);
		pm_font(cr, 11.5, 0);
		double lw = pm_textw(cr, lb[i]);
		if (lw > ww) ww = lw;
		sx -= ww;
		txt(cr, sx, y + 40, 18, 1, P.text, vl[i]);
		txt(cr, sx, y + 62, 11.5, 0, P.dim, lb[i]);
		sx -= 30;
	}
	double tw = sx - (x + 92) - 10;
	txte(cr, x + 88, y + 36, tw, 20, 1, P.text, hl);
	char sub[360] = "";
	if (have_data && S.n) {
		const char *src = S.backend[0] ? S.backend : "sysfs";
		snprintf(sub, sizeof sub, "%s：%s%s%s%s%s", _("資料來源"), src, S.drvver[0] ? " ｜ " : "", S.drvver[0] ? _("NVIDIA 驅動") : "", S.drvver[0] ? " " : "", S.drvver);
		if (S.cudaver[0]) { size_t l = strlen(sub); snprintf(sub + l, sizeof sub - l, " ｜ CUDA %s", S.cudaver); }
	} else if (have_data) gp_cpy(sub, sizeof sub, S.smi_fail ? S.err : _("沒有偵測到顯示卡"));
	if (have_data && S.probing) gp_cpy(sub, sizeof sub, _("正在檢查 NVIDIA 驅動（nvidia-smi）…"));
	txte(cr, x + 88, y + 62, tw, 12.5, 0, P.dim, sub);
}

static void alert_actions(cairo_t *cr, const GAlert *a, double bx, double by)
{
	const char *id = a->id;
	double x = bx;
	if (!strcmp(id, "nodrv") || !strcmp(id, "nouveau") || !strcmp(id, "comm") || !strcmp(id, "lost")) {
		const char *l = _("查看驅動說明");
		double w = btn_w(cr, l);
		if (button(cr, x, by, w, 30, l, B_PRIMARY)) tab = T_GUIDE;
		x += w + 8;
	}
	if (!strncmp(id, "vram", 4)) {
		const char *l1 = _("查看處理程序"), *l2 = _("查看 AI 模型");
		double w = btn_w(cr, l1);
		if (button(cr, x, by, w, 30, l1, B_PRIMARY)) { tab = T_PROC; proc_filter_gpu = a->gpu; }
		x += w + 8;
		w = btn_w(cr, l2);
		if (button(cr, x, by, w, 30, l2, B_NORMAL)) { tab = T_MODEL; ms_kick(); }
		x += w + 8;
	}
	if (!strncmp(id, "temp", 4) || !strncmp(id, "throttle", 8) || !strcmp(id, "fan_stop") || !strcmp(id, "ecc") || !strcmp(id, "pcie_width")) {
		const char *l = _("查看詳情與趨勢");
		double w = btn_w(cr, l);
		if (a->gpu >= 0 && button(cr, x, by, w, 30, l, B_NORMAL)) open_detail(a->gpu);
		x += w + 8;
	}
}

static double alerts_block(cairo_t *cr, double x, double y, double w)
{
	if (!AL.n) return 0;
	double y0 = y;
	txt(cr, x, y + 10, 15, 1, P.text, _("{標題}建議"));
	y += 28;
	for (int i = 0; i < AL.n && i < 8; i++) {
		const GAlert *a = &AL.a[i];
		double tw = w - 44;
		double h1 = para(cr, x + 22, 0, tw, 12.5, P.dim, 18, gp_rule_why(a->id), 0);
		double h2 = para(cr, x + 22, 0, tw, 12.5, P.text, 18, gp_rule_fix(a->id), 0);
		double h = 16 + 22 + 20 + 8 + 16 + h1 + 8 + 16 + h2 + 12 + 40;
		card(cr, x, y, w, h);
		box(cr, x, y + 10, 5, h - 20, 2.5, sev_col(a->sev), 1);
		char t[420];
		if (a->gpu >= 0 && a->gpu < S.n && S.n > 1) snprintf(t, sizeof t, "%s（%s）", a->title, S.g[a->gpu].name); else gp_cpy(t, sizeof t, a->title);
		txte(cr, x + 22, y + 24, tw, 14.5, 1, P.text, t);
		txte(cr, x + 22, y + 46, tw, 12.5, 0, sev_col(a->sev), a->detail);
		double yy = y + 66;
		txt(cr, x + 22, yy, 11.5, 1, P.dim, _("為什麼重要"));
		para(cr, x + 22, yy + 10, tw, 12.5, P.dim, 18, gp_rule_why(a->id), 1);
		yy += 18 + h1 + 8;
		txt(cr, x + 22, yy, 11.5, 1, P.dim, _("建議做法"));
		para(cr, x + 22, yy + 10, tw, 12.5, P.text, 18, gp_rule_fix(a->id), 1);
		yy += 18 + h2 + 10;
		alert_actions(cr, a, x + 22, yy - 4);
		y += h + 12;
	}
	return y - y0;
}

static void page_overview(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22 - scroll_[T_OVER];
	banner(cr, x, y, w);
	y += 96 + 18;
	if (!have_data) { txt(cr, x, y + 10, 14, 0, P.dim, _("載入中…")); return; }
	if (S.n == 0) {
		card(cr, x, y, w, 120);
		para(cr, x + 24, y + 22, w - 48, 14, P.text, 22, S.smi_fail ? _("有 nvidia-smi，但它無法與驅動通訊；沒有偵測到其他顯示卡。") : _("沒有偵測到任何顯示卡。如果這是虛擬機器，可能沒有提供顯示卡。"), 1);
		const char *l = _("查看驅動說明");
		if (button(cr, x + 24, y + 72, btn_w(cr, l), 32, l, B_PRIMARY)) tab = T_GUIDE;
		y += 140;
	} else {
		int cols = w >= 860 ? 2 : 1;
		int compact = 0;
		double gap = 16, ch = 244, cwid = (w - gap * (cols - 1)) / cols;
		/* 只有一張卡且很寬：卡片不要拉太寬 */
		if (S.n == 1 && cols == 2) cwid = (w - gap) / 2;
		for (int i = 0; i < S.n; i++) {
			double xx = x + (i % cols) * (cwid + gap), yy = y + (i / cols) * (ch + gap);
			if (yy + ch > 0 && yy < H_) gpu_card(cr, xx, yy, cwid, ch, i, compact);
		}
		y += ((S.n + cols - 1) / cols) * (ch + gap) + 6;
	}
	y += alerts_block(cr, x, y, w);
	if (S.procs_limited) { para(cr, x, y, w, 12, P.dim, 18, _("需要管理員權限才能看到全部處理程序（到「處理程序」頁可以用管理員權限檢視）"), 1); y += 26; }
	content_h = y + scroll_[T_OVER] + 10;
}

/* ---------------------------------------------------------------- 詳情：折線圖 */
static const unsigned MCOL[M_N] = { 0x3b82f6, 0x8b5cf6, 0x14b8a6, 0xf97316, 0xeab308, 0x22c55e, 0x94a3b8 };
static const char *mfmt(int m, double v, char *b, size_t n)
{
	if (v < 0) { gp_cpy(b, n, "—"); return b; }
	switch (m) {
	case M_TEMP: snprintf(b, n, "%.0f °C", v); break;
	case M_POWER: snprintf(b, n, "%.0f W", v); break;
	case M_CLOCK: snprintf(b, n, "%.0f MHz", v); break;
	default: snprintf(b, n, "%.0f%%", v);
	}
	return b;
}
static const char *mfmt_s(int m, double v, char *b, size_t n)
{
	if (v < 0) { gp_cpy(b, n, "—"); return b; }
	if (m == M_TEMP || m == M_POWER || m == M_CLOCK) snprintf(b, n, "%.0f", v); else snprintf(b, n, "%.0f%%", v);
	return b;
}
static int series(int gi, int m, const double **d, int *n)
{
	if (hist_view == 0) { *n = HI.nhi; *d = HI.hi[gi][m] + (GP_HI - HI.nhi); return *n; }
	*n = HI.nlo; *d = HI.lo[gi][m] + (GP_LO - HI.nlo); return *n;
}
static double mref(int gi, int m, const double *d, int n)
{
	const Gpu *g = &S.g[gi];
	double mx = 0;
	for (int i = 0; i < n; i++) if (d[i] > mx) mx = d[i];
	switch (m) {
	case M_TEMP: return 110;
	case M_POWER: return g->plimit > 0 ? g->plimit : (mx * 1.2 < 50 ? 50 : mx * 1.2);
	case M_CLOCK: return g->gclk_max > 0 ? g->gclk_max : (mx * 1.1 < 500 ? 500 : mx * 1.1);
	default: return 100;
	}
}

static void draw_chart(cairo_t *cr, double x, double y, double w, double h, int gi, int hover_ok)
{
	card(cr, x, y, w, h);
	double px = x + 52, py = y + 16, pw = w - 52 - 18, ph = h - 16 - 34;
	if (hover_ok) { chart_x = x; chart_y = y; chart_w = w; chart_h = h; }
	int nsamp = hist_view == 0 ? GP_HI : GP_LO;
	for (int k = 0; k <= 4; k++) {
		double yy = py + ph - ph * k / 4;
		fillc(cr, P.line, k == 0 ? 1 : 0.55);
		cairo_set_line_width(cr, 1);
		cairo_move_to(cr, px, yy + 0.5);
		cairo_line_to(cr, px + pw, yy + 0.5);
		cairo_stroke(cr);
		char b[8];
		snprintf(b, sizeof b, "%d%%", k * 25);
		txtr(cr, px - 8, yy, 10.5, 0, P.dim, b);
	}
	txt(cr, px, y + h - 14, 10.5, 0, P.dim, hist_view == 0 ? _("{時間}60 秒前") : _("{時間}10 分鐘前"));
	txtr(cr, px + pw, y + h - 14, 10.5, 0, P.dim, _("現在"));
	int hi_idx = -1;
	if (hover_ok && inside(px, py, pw, ph)) { hi_idx = (int)((mx_ - px) / pw * (nsamp - 1) + 0.5); if (hi_idx < 0) hi_idx = 0; if (hi_idx >= nsamp) hi_idx = nsamp - 1; }
	int any = 0;
	for (int m = 0; m < M_N; m++) {
		if (!(metric_mask & (1 << m))) continue;
		const double *d;
		int n;
		if (!series(gi, m, &d, &n) || n < 2) continue;
		double ref = mref(gi, m, d, n);
		cairo_set_line_width(cr, 2);
		cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
		int pen = 0;
		double lx = 0;
		for (int i = 0; i < n; i++) {
			double xx = px + pw * (nsamp - n + i) / (nsamp - 1.0);
			if (d[i] < 0) { pen = 0; continue; }
			double v = d[i] / ref;
			double yy = py + ph - ph * (v > 1 ? 1 : v);
			if (!pen) { cairo_move_to(cr, xx, yy); pen = 1; } else cairo_line_to(cr, xx, yy);
			lx = xx; any = 1;
		}
		(void)lx;
		fillc(cr, MCOL[m], 1);
		cairo_stroke(cr);
	}
	if (!any) txtc(cr, px + pw / 2, py + ph / 2, 13, 0, P.dim, !HI.nhi ? _("資料收集中…") : _("沒有可畫的資料（選擇下方的指標）"));
	if (hi_idx >= 0 && any) {
		double xx = px + pw * hi_idx / (nsamp - 1.0);
		fillc(cr, P.dim, 0.6);
		cairo_set_line_width(cr, 1);
		cairo_move_to(cr, xx + 0.5, py);
		cairo_line_to(cr, xx + 0.5, py + ph);
		cairo_stroke(cr);
		char lines[M_N + 1][80];
		int nl = 0;
		unsigned cols[M_N + 1];
		int sec = 0;
		for (int m = 0; m < M_N; m++) {
			if (!(metric_mask & (1 << m))) continue;
			const double *d;
			int n;
			if (!series(gi, m, &d, &n)) continue;
			int idx = hi_idx - (nsamp - n);
			if (idx < 0 || idx >= n) continue;
			char v[32];
			snprintf(lines[nl], sizeof lines[0], "%s  %s", gp_metric_name(m), mfmt(m, d[idx], v, sizeof v));
			cols[nl++] = MCOL[m];
			sec = hist_view == 0 ? (nsamp - 1 - hi_idx) : (nsamp - 1 - hi_idx) * 5;
		}
		if (nl) {
			double tw = 0;
			pm_font(cr, 12, 0);
			for (int i = 0; i < nl; i++) { double t = pm_textw(cr, lines[i]) + 22; if (t > tw) tw = t; }
			char tb[40];
			if (sec == 0) gp_cpy(tb, sizeof tb, _("現在"));
			else if (hist_view == 1 && sec >= 60) snprintf(tb, sizeof tb, _("{時間}%d 分鐘前"), sec / 60);
			else snprintf(tb, sizeof tb, _("{時間}%d 秒前"), sec);
			double bw = tw + 20 > 150 ? tw + 20 : 150, bh = 26 + nl * 20, bx = xx + 12 + bw > px + pw ? xx - 12 - bw : xx + 12, by = py + 6;
			box(cr, bx, by, bw, bh, 8, P.dark ? 0x2d3139 : 0xffffff, 0.97);
			box(cr, bx - 0.5, by - 0.5, bw + 1, bh + 1, 8, P.line, 0.5);
			txt(cr, bx + 10, by + 14, 11, 1, P.dim, tb);
			for (int i = 0; i < nl; i++) { box(cr, bx + 10, by + 30 + i * 20 - 4, 8, 8, 4, cols[i], 1); txt(cr, bx + 24, by + 30 + i * 20, 12, 0, P.text, lines[i]); }
		}
	}
}

static void export_csv(void)
{
	char out[PATH_MAX];
	const char *home = getenv("HOME");
	if (pm_file_dialog(_("匯出 CSV"), "pomelo-gpu", app_icon, 1, home, "gpu.csv", NULL, 0, NULL, out, sizeof out)) {
		if (gp_hist_csv(&HI, &S, out) == 0) toast(_("已匯出到 %s"), out); else toast("%s", _("匯出失敗"));
	}
}
static void export_png(int gi)
{
	char out[PATH_MAX];
	const char *home = getenv("HOME");
	if (!pm_file_dialog(_("匯出圖片"), "pomelo-gpu", app_icon, 1, home, "gpu.png", NULL, 0, NULL, out, sizeof out)) return;
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1000, 420);
	cairo_t *c2 = cairo_create(s);
	Pal keep = P;
	int mx = mx_, my = my_;
	mx_ = my_ = -1000;
	pal_set(0);
	fillc(c2, P.bg, 1);
	cairo_paint(c2);
	draw_chart(c2, 10, 10, 980, 400, gi, 0);
	P = keep; mx_ = mx; my_ = my;
	cairo_destroy(c2);
	if (cairo_surface_write_to_png(s, out) == CAIRO_STATUS_SUCCESS) toast(_("已匯出到 %s"), out); else toast("%s", _("匯出失敗"));
	cairo_surface_destroy(s);
}

static void kv(cairo_t *cr, double x, double y, double w, const char *k, const char *v)
{
	txt(cr, x, y, 12, 0, P.dim, k);
	txte(cr, x + 132, y, w - 132, 12.5, 0, P.text, v);
}

static void page_detail(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22 - scroll_[T_OVER];
	int gi = sel_gpu;
	const Gpu *g = &S.g[gi];
	{
		const char *l = _("‹ 總覽");
		double bw = btn_w(cr, l);
		if (button(cr, x, y, bw, 30, l, B_NORMAL)) { sel_gpu = -1; scroll_[T_OVER] = 0; return; }
		txte(cr, x + bw + 16, y + 15, w - bw - 16, 19, 1, P.text, g->name);
	}
	y += 46;
	char b[160];
	snprintf(b, sizeof b, "%s · %s · %s %s", gp_vendor_name(g->vendor), kind_name(g->kind), g->driver, g->drvver);
	txt(cr, x, y + 4, 12.5, 0, P.dim, b);
	y += 24;
	if (g->status != GS_OK) {
		card(cr, x, y, w, 100);
		para(cr, x + 20, y + 18, w - 40, 13.5, P.text, 20, g->status == GS_NODRV ? gp_note_text(g->note) : _("無法與驅動通訊"), 1);
		const char *l = _("查看驅動說明");
		if (button(cr, x + 20, y + 58, btn_w(cr, l), 30, l, B_PRIMARY)) tab = T_GUIDE;
		y += 116;
	}
	/* 圖表工具列 */
	{
		const char *vo[2] = { _("最近 60 秒"), _("最近 10 分鐘") };
		segment(cr, x, y, 32, vo, 2, &hist_view);
		double bx = x + w, bw;
		const char *l3 = _("匯出 PNG"), *l2 = _("匯出 CSV"), *l1 = paused ? _("繼續") : _("暫停");
		bw = btn_w(cr, l3); bx -= bw; if (button(cr, bx, y, bw, 32, l3, B_NORMAL)) export_png(gi);
		bw = btn_w(cr, l2); bx -= bw + 8; if (button(cr, bx, y, bw, 32, l2, B_NORMAL)) export_csv();
		bw = btn_w(cr, l1); bx -= bw + 8; if (button(cr, bx, y, bw, 32, l1, paused ? B_PRIMARY : B_NORMAL)) { paused = !paused; gp_collect_pause(C, paused); }
	}
	y += 44;
	draw_chart(cr, x, y, w, 270, gi, 1);
	y += 270 + 12;
	/* 指標選擇與數值（兼圖例） */
	{
		int per = w >= 900 ? 7 : 4;
		double gw = 8, cwid = (w - gw * (per - 1)) / per, chh = 64;
		for (int m = 0; m < M_N; m++) {
			double xx = x + (m % per) * (cwid + gw), yy = y + (m / per) * (chh + 8);
			int on = metric_mask & (1 << m);
			box(cr, xx - 0.5, yy - 0.5, cwid + 1, chh + 1, 10.5, on ? MCOL[m] : P.line, on ? 0.9 : 1);
			box(cr, xx, yy, cwid, chh, 10, P.card, 1);
			box(cr, xx + 10, yy + 12, 8, 8, 4, on ? MCOL[m] : P.track, 1);
			txte(cr, xx + 24, yy + 16, cwid - 32, 11.5, 1, on ? P.text : P.dim, gp_metric_name(m));
			const double *d;
			int n;
			char v[32], av[32], mxv[32], s2[240];
			double cur = gp_metric(g, m), sum = 0, mx = -1;
			int cnt = 0;
			if (series(gi, m, &d, &n)) for (int i = 0; i < n; i++) if (d[i] >= 0) { sum += d[i]; cnt++; if (d[i] > mx) mx = d[i]; }
			txt(cr, xx + 10, yy + 38, 16, 1, on ? P.text : P.dim, mfmt(m, cur, v, sizeof v));
			snprintf(s2, sizeof s2, "%s %s · %s %s", _("平均"), mfmt_s(m, cnt ? sum / cnt : -1, av, sizeof av), _("最大"), mfmt_s(m, mx, mxv, sizeof mxv));
			txte(cr, xx + 10, yy + 55, cwid - 16, 10, 0, P.dim, s2);
			if (clk(xx, yy, cwid, chh)) metric_mask ^= 1 << m;
		}
		y += ((M_N + per - 1) / per) * (chh + 8) + 10;
	}
	/* 全部欄位 */
	txt(cr, x, y + 8, 15, 1, P.text, _("全部欄位"));
	y += 28;
	{
		struct { const char *k; char v[200]; } it[40];
		int ni = 0;
#define ADD(K, ...) do { if (ni < 40) { it[ni].k = K; snprintf(it[ni].v, sizeof it[0].v, __VA_ARGS__); ni++; } } while (0)
		char t1[24], t2[24], t3[24], th[160];
		ADD(_("型號"), "%s", g->name);
		ADD(_("廠商"), "%s", gp_vendor_name(g->vendor));
		ADD(_("類型"), "%s", kind_name(g->kind));
		ADD(_("驅動"), "%s %s", g->driver, g->drvver);
		if (g->cuda[0]) ADD(_("CUDA（驅動支援）"), "%s", g->cuda);
		if (g->ccap[0]) ADD(_("運算能力"), "%s", g->ccap);
		if (g->uuid[0]) ADD("UUID", "%s", g->uuid);
		if (g->pci[0]) ADD(_("PCI 位址"), "%s", g->pci);
		if (g->vbios[0]) ADD(_("VBIOS 版本"), "%s", g->vbios);
		if (g->card[0]) ADD(_("DRM 裝置"), "%s", g->card);
		if (g->vtotal > 0) { gp_human(t1, sizeof t1, (double)g->vused); gp_human(t2, sizeof t2, (double)g->vtotal); gp_human(t3, sizeof t3, (double)g->vfree); ADD(_("顯示記憶體"), "%s / %s（%s %s）", t1, t2, _("剩餘"), t3); }
		if (g->gtt_total > 0) { gp_human(t1, sizeof t1, (double)g->gtt_used); gp_human(t2, sizeof t2, (double)g->gtt_total); ADD(_("GTT（系統記憶體）"), "%s / %s", t1, t2); }
		if (g->util >= 0) ADD(_("GPU 使用率"), "%.0f%%", g->util);
		if (g->mutil >= 0) ADD(_("記憶體控制器"), "%.0f%%", g->mutil);
		if (g->enc >= 0) ADD(_("編碼器使用率"), "%d%%", g->enc);
		if (g->dec >= 0) ADD(_("解碼器使用率"), "%d%%", g->dec);
		if (g->temp >= 0) ADD(_("溫度"), "%.0f °C", g->temp);
		if (g->fan >= 0) ADD(_("風扇"), "%.0f%%", g->fan);
		if (g->fan_rpm >= 0) ADD(_("風扇轉速"), "%.0f RPM", g->fan_rpm);
		if (g->power >= 0) ADD(_("功耗"), "%.1f W%s", g->power, g->plimit > 0 ? "" : "");
		if (g->plimit > 0) ADD(_("功耗上限"), "%.0f W", g->plimit);
		if (g->gclk >= 0) ADD(_("圖形時脈"), "%.0f MHz%s", g->gclk, g->gclk_max > 0 ? "" : "");
		if (g->gclk_max > 0) ADD(_("圖形時脈上限"), "%.0f MHz", g->gclk_max);
		if (g->smclk >= 0) ADD(_("SM 時脈"), "%.0f MHz", g->smclk);
		if (g->mclk >= 0) ADD(_("記憶體時脈"), "%.0f MHz", g->mclk);
		if (g->mclk_max > 0) ADD(_("記憶體時脈上限"), "%.0f MHz", g->mclk_max);
		if (g->pstate >= 0) ADD(_("效能狀態"), "%s", gp_pstate_name(g->pstate));
		if (g->gen > 0) ADD("PCIe", "Gen%d x%d（%s Gen%d x%d）", g->gen, g->width, _("最大"), g->gen_max, g->width_max);
		if (g->tx >= 0) ADD(_("PCIe 吞吐量"), "TX %.1f MB/s ｜ RX %.1f MB/s", g->tx / 1000.0, g->rx / 1000.0);
		if (g->ecc >= 0) ADD("ECC", "%s%s", g->ecc ? _("{狀態}啟用") : _("{狀態}停用"), g->ecc && g->ecc_err >= 0 ? "" : "");
		if (g->ecc == 1 && g->ecc_err >= 0) ADD(_("ECC 無法修正錯誤"), "%d", g->ecc_err);
		if (g->mig >= 0) ADD("MIG", "%s", g->mig ? _("{狀態}啟用") : _("{狀態}停用"));
		gp_throttle_text(g->throttle, th, sizeof th);
		if (g->throttle != ~0ULL) ADD(_("降頻原因"), "%s", th[0] ? th : _("沒有"));
		if (g->outputs[0]) ADD(_("連接的螢幕"), "%s", g->outputs);
		if (g->note[0] && gp_note_text(g->note)[0]) ADD(_("備註"), "%s", gp_note_text(g->note));
		int rows = (ni + 1) / 2;
		card(cr, x, y, w, rows * 28 + 20);
		for (int i = 0; i < ni; i++) {
			int col = i / rows, r = i % rows;
			double cw2 = (w - 40) / 2;
			kv(cr, x + 20 + col * (cw2 + 0), y + 24 + r * 28, cw2 - 12, it[i].k, it[i].v);
		}
		y += rows * 28 + 36;
		/* MIG 實例 */
		if (g->mig == 1 && g->nmig > 0) {
			txt(cr, x, y + 8, 15, 1, P.text, _("MIG 實例"));
			y += 28;
			card(cr, x, y, w, g->nmig * 28 + 16);
			for (int i = 0; i < g->nmig; i++) {
				char a[24], c[24], v[80];
				gp_human(a, sizeof a, (double)g->mig_used[i]); gp_human(c, sizeof c, (double)g->mig_total[i]);
				snprintf(v, sizeof v, "%s / %s", a, c);
				kv(cr, x + 20, y + 22 + i * 28, w - 40, g->mig_name[i], v);
			}
			y += g->nmig * 28 + 32;
		}
	}
	/* 使用這張卡的處理程序 */
	txt(cr, x, y + 8, 15, 1, P.text, _("使用這張卡的處理程序"));
	y += 28;
	int cnt = 0;
	for (int i = 0; i < S.np; i++) if (S.p[i].gpu == gi) cnt++;
	card(cr, x, y, w, (cnt ? cnt > 8 ? 8 : cnt : 1) * 30 + 16);
	if (!cnt) txt(cr, x + 20, y + 24, 12.5, 0, P.dim, _("沒有處理程序在使用這張卡"));
	int row = 0;
	for (int i = 0; i < S.np && row < 8; i++) {
		const GProc *p = &S.p[i];
		if (p->gpu != gi) continue;
		double yy = y + 24 + row * 30;
		char v[32], pid[16];
		gp_human(v, sizeof v, (double)p->vram);
		snprintf(pid, sizeof pid, "%d", p->pid);
		txt(cr, x + 20, yy, 12.5, 0, P.dim, pid);
		txte(cr, x + 90, yy, w * 0.3, 12.5, 1, P.text, p->name);
		txte(cr, x + 90 + w * 0.3 + 10, yy, w * 0.3, 12, 0, P.dim, p->container[0] ? p->container : p->user);
		txtr(cr, x + w - 20, yy, 12.5, 1, P.text, p->vram >= 0 ? v : "—");
		row++;
	}
	y += (cnt ? (cnt > 8 ? 8 : cnt) : 1) * 30 + 30;
	content_h = y + scroll_[T_OVER];
}

/* ---------------------------------------------------------------- 處理程序 */
static int confirm(const char *msg, const char *ok)
{
	const char *b[] = { _("取消"), ok };
	return pm_ask(_("顯卡監視"), "pomelo-gpu", app_icon, msg, b, 2, 0, 0) == 1;
}
static void proc_menu_fn(const Arg *a)
{
	char m[400], err[160];
	switch (a->i) {
	case 0: snprintf(m, sizeof m, "%d", menu_pid); copy_text(m); break;
	case 1: copy_text(menu_text); break;
	case 2: case 3: {
		int sig = a->i == 2 ? SIGTERM : SIGKILL, mine = 0;
		const char *nm = "?";
		for (int i = 0; i < S.np; i++) if (S.p[i].pid == menu_pid) { mine = S.p[i].mine; nm = S.p[i].name; }
		snprintf(m, sizeof m, a->i == 2 ? _("要結束 %s（PID %d）嗎？\n\n程式會收到結束要求（SIGTERM），可以先儲存資料再離開。") : _("要強制結束 %s（PID %d）嗎？\n\n這會立刻中止它（SIGKILL），沒有儲存的資料會遺失。"), nm, menu_pid);
		if (!confirm(m, a->i == 2 ? _("結束") : _("強制結束"))) break;
		if (a->i == 3 && !confirm(_("再確認一次：強制結束可能造成資料遺失，確定要這麼做嗎？"), _("確定強制結束"))) break;
		if (mine) { if (gp_kill(menu_pid, sig, err, sizeof err) == 0) toast("%s", _("已送出")); else toast("%s", err); }
		else {
			if (!confirm(_("這是別人（或系統）的處理程序，需要管理員權限，驗證後才會結束它。要繼續嗎？"), _("使用管理員權限"))) break;
			if (fork() == 0) { if (dpy) close(ConnectionNumber(dpy)); char sg[8], pd[16]; snprintf(sg, sizeof sg, "-%d", sig); snprintf(pd, sizeof pd, "%d", menu_pid); execlp("pkexec", "pkexec", "kill", sg, pd, (char *)NULL); _exit(127); }
			toast("%s", _("已送出（等待管理員驗證）"));
		}
		break;
	}
	case 4: if (fork() == 0) { if (dpy) close(ConnectionNumber(dpy)); execlp("pomelo-monitor", "pomelo-monitor", (char *)NULL); _exit(127); } break;
	case 5: if (fork() == 0) { if (dpy) close(ConnectionNumber(dpy)); execlp("pomelo-docker", "pomelo-docker", (char *)NULL); _exit(127); } break;
	case 6: proc_filter_pid = menu_pid; for (int i = 0; i < S.np; i++) if (S.p[i].pid == menu_pid) gp_cpy(proc_filter_name, sizeof proc_filter_name, S.p[i].name); break;
	case 7: proc_filter_pid = 0; proc_filter_name[0] = 0; proc_filter_gpu = -1; break;
	}
}

static void page_procs(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22 - scroll_[T_PROC];
	txt(cr, x, y + 14, 20, 1, P.text, _("處理程序"));
	y += 38;
	txt(cr, x, y + 4, 12.5, 0, P.dim, _("正在使用顯卡的處理程序（NVIDIA 取自驅動，AMD／Intel 取自 /proc 的 fdinfo）"));
	y += 26;
	/* 過濾標籤 */
	if (proc_filter_pid || proc_filter_gpu >= 0) {
		char b[160];
		if (proc_filter_pid) snprintf(b, sizeof b, "%s：%s（PID %d）  ✕", _("只顯示"), proc_filter_name, proc_filter_pid);
		else snprintf(b, sizeof b, "%s：GPU %d  ✕", _("只顯示"), proc_filter_gpu);
		pm_font(cr, 12.5, 1);
		double cwid = pm_textw(cr, b) + 24;
		box(cr, x, y, cwid, 28, 14, P.accent, 0.18);
		txt(cr, x + 12, y + 14, 12.5, 1, P.accent, b);
		if (clk(x, y, cwid, 28)) { proc_filter_pid = 0; proc_filter_gpu = -1; }
		y += 38;
	}
	if (S.procs_limited || admin_done) {
		double hh = admin_done ? 60 : 56;
		card(cr, x, y, w, hh);
		box(cr, x, y + 8, 5, hh - 16, 2.5, P.warn, 1);
		const char *m = admin_done ? _("已用管理員權限讀取（只有 PID、名稱與顯示記憶體）") : _("需要管理員權限才能看到全部處理程序");
		txte(cr, x + 22, y + hh / 2, w - 260, 13, 1, P.text, m);
		const char *l = admin_busy ? _("等待驗證…") : _("以管理員權限檢視");
		double bw = btn_w(cr, l);
		if (button(cr, x + w - bw - 16, y + (hh - 30) / 2, bw, 30, l, B_PRIMARY) && !admin_busy) { admin_busy = 1; admin_done = 0; pthread_create(&admin_th, NULL, admin_run, NULL); pthread_detach(admin_th); }
		y += hh + 12;
	}
	/* 表頭 */
	int multi = S.n > 1;
	double cols[8] = { 0 };
	double cx0 = x + 16;
	double widths[7] = { multi ? 44 : 0, 70, 150, 90, 80, 170, 60 };
	double acc = cx0;
	for (int i = 0; i < 7; i++) { cols[i] = acc; acc += widths[i]; }
	double rest = x + w - 16 - acc;
	const char *hd[7] = { "GPU", "PID", _("名稱"), _("{欄位}使用者"), _("類型"), _("顯示記憶體"), _("佔比") };
	card(cr, x, y, w, 36);
	for (int i = 0; i < 7; i++) if (widths[i]) txt(cr, cols[i], y + 18, 11.5, 1, P.dim, hd[i]);
	txt(cr, acc, y + 18, 11.5, 1, P.dim, _("容器／服務"));
	y += 40;
	int shown = 0;
	for (int i = 0; i < S.np; i++) {
		const GProc *p = &S.p[i];
		if (proc_filter_pid && p->pid != proc_filter_pid) continue;
		if (proc_filter_gpu >= 0 && p->gpu != proc_filter_gpu) continue;
		double rh = 38, ex = 0;
		if (proc_expand == p->pid) ex = para(cr, x + 16, 0, w - 32, 12, P.dim, 17, p->cmd[0] ? p->cmd : "—", 0) + 12;
		int hv = hov(x, y, w, rh);
		card(cr, x, y, w, rh + ex);
		if (hv) box(cr, x, y, w, rh + ex, 11.5, P.hover, 0.5);
		double yc = y + rh / 2;
		char b[48];
		if (multi) { snprintf(b, sizeof b, "%d", p->gpu); txt(cr, cols[0], yc, 12.5, 0, P.dim, b); }
		snprintf(b, sizeof b, "%d", p->pid);
		txt(cr, cols[1], yc, 12.5, 0, P.dim, b);
		txte(cr, cols[2], yc, widths[2] - 8, 13, 1, P.text, p->name);
		txte(cr, cols[3], yc, widths[3] - 8, 12.5, 0, p->mine ? P.text : P.dim, p->user);
		txt(cr, cols[4], yc, 12, 0, P.dim, p->type == 3 ? _("運算＋圖形") : p->type == 2 ? _("圖形") : _("運算"));
		char v[32];
		gp_human(v, sizeof v, (double)p->vram);
		const Gpu *g = p->gpu < S.n ? &S.g[p->gpu] : NULL;
		double frac = g && g->vtotal > 0 && p->vram >= 0 ? (double)p->vram / (double)g->vtotal : -1;
		if (p->vram >= 0) { txt(cr, cols[5], yc - 1, 12.5, 1, P.text, v); if (frac >= 0) bar(cr, cols[5], yc + 8, 110, 4, frac, P.accent); }
		else txt(cr, cols[5], yc, 12.5, 0, P.dim, "—");
		if (frac >= 0) { snprintf(b, sizeof b, "%.1f%%", frac * 100); txt(cr, cols[6], yc, 12.5, 0, P.text, b); }
		const char *cs = p->container[0] ? p->container : p->service;
		if (p->container[0]) { char t[120]; snprintf(t, sizeof t, "%s %s", p->ckind, cs); txte(cr, acc, yc, rest, 12, 0, P.text, t); }
		else txte(cr, acc, yc, rest, 12, 0, P.dim, cs[0] ? cs : "—");
		if (ex > 0) para(cr, x + 16, y + rh - 4, w - 32, 12, P.dim, 17, p->cmd[0] ? p->cmd : "—", 1);
		if (clk(x, y, w, rh)) proc_expand = proc_expand == p->pid ? -1 : p->pid;
		if (rclk(x, y, w, rh + ex)) {
			menu_pid = p->pid;
			gp_cpy(menu_text, sizeof menu_text, p->cmd);
			static MenuItem m[8];
			int k = 0;
			m[k++] = (MenuItem){ N_("複製 PID"), proc_menu_fn, { .i = 0 } };
			m[k++] = (MenuItem){ N_("複製指令行"), proc_menu_fn, { .i = 1 } };
			m[k++] = (MenuItem){ N_("結束處理程序…"), proc_menu_fn, { .i = 2 } };
			m[k++] = (MenuItem){ N_("強制結束…"), proc_menu_fn, { .i = 3 } };
			m[k++] = (MenuItem){ N_("在活動監視器中查看"), proc_menu_fn, { .i = 4 } };
			if (p->container[0] && pm_have("pomelo-docker")) m[k++] = (MenuItem){ N_("查看所屬容器"), proc_menu_fn, { .i = 5 } };
			m[k++] = (MenuItem){ proc_filter_pid ? N_("清除過濾") : N_("只顯示這個處理程序"), proc_menu_fn, { .i = proc_filter_pid ? 7 : 6 } };
			pm_ui_menu(U, m, k);
		}
		y += rh + ex + 6;
		shown++;
	}
	if (!shown) {
		card(cr, x, y, w, 80);
		txtc(cr, x + w / 2, y + 40, 13.5, 0, P.dim, S.np ? _("沒有符合的處理程序") : _("目前沒有處理程序在使用顯卡"));
		y += 90;
	}
	if (admin_done && admin_out[0]) {
		y += 10;
		txt(cr, x, y + 8, 14, 1, P.text, _("管理員檢視（只有 PID、名稱、顯示記憶體）"));
		y += 28;
		char t[sizeof admin_out];
		gp_cpy(t, sizeof t, admin_out);
		int n = 0;
		for (char *sv, *l = strtok_r(t, "\n", &sv); l && n < 40; l = strtok_r(NULL, "\n", &sv), n++) {
			char *f[4];
			int nf = 0;
			for (char *p2 = l; nf < 4;) { f[nf++] = p2; char *tb = strchr(p2, '\t'); if (!tb) break; *tb = 0; p2 = tb + 1; }
			if (nf < 4) continue;
			card(cr, x, y, w, 32);
			txt(cr, x + 16, y + 16, 12.5, 0, P.dim, f[1]);
			txte(cr, x + 90, y + 16, 260, 12.5, 1, P.text, f[2]);
			char v[32];
			gp_human(v, sizeof v, atof(f[3]) * 1048576.0);
			txtr(cr, x + w - 16, y + 16, 12.5, 1, P.text, atof(f[3]) > 0 ? v : "—");
			y += 38;
		}
	}
	content_h = y + scroll_[T_PROC] + 10;
}

/* ---------------------------------------------------------------- AI 模型 */
static void model_menu_fn(const Arg *a)
{
	if (a->i == 0) copy_text(menu_text);
	else if (a->i == 1) { char d[PATH_MAX]; gp_cpy(d, sizeof d, menu_text); char *s = strrchr(d, '/'); if (s && s != d) *s = 0; pm_open(d); }
}
static void unload_fn(const Arg *a)
{
	(void)a;
}

static void page_models(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22 - scroll_[T_MODEL];
	txt(cr, x, y + 14, 20, 1, P.text, _("AI 模型"));
	{
		const char *l = _("重新整理");
		double bw = btn_w(cr, l);
		if (button(cr, x + w - bw, y, bw, 30, l, B_NORMAL)) { ms_kick(); toast("%s", _("重新整理中…")); }
	}
	y += 40;
	long long tv = 0;
	for (int i = 0; i < MS.nl; i++) if (MS.l[i].vram > 0) tv += MS.l[i].vram;
	char hl[200], gb[24];
	gp_human(gb, sizeof gb, (double)tv);
	if (tv > 0) snprintf(hl, sizeof hl, _("目前載入：%d 個模型，共佔 %s 顯示記憶體"), MS.nl, gb);
	else snprintf(hl, sizeof hl, _("目前載入：%d 個模型（顯示記憶體用量未知）"), MS.nl);
	unsigned hc = MS.nl ? P.accent : P.dim;
	box(cr, x - 0.5, y - 0.5, w + 1, 72 + 1, 14.5, hc, 0.5);
	box(cr, x, y, w, 72, 14, mix(P.card, hc, P.dark ? 0.14 : 0.07), 1);
	txte(cr, x + 24, y + 28, w - 48, 18, 1, P.text, hl);
	{
		const char *os = !strcmp(MS.ollama_state, "run") ? _("Ollama：運作中") : !strcmp(MS.ollama_state, "noresp") ? _("Ollama：服務已啟動但沒有回應") : !strcmp(MS.ollama_state, "stopped") ? _("Ollama：已安裝，未啟動") : _("沒有偵測到 Ollama 服務；只查本機（127.0.0.1 與 UNIX socket），不掃描網路");
		txte(cr, x + 24, y + 52, w - 48, 12, 0, P.dim, os);
	}
	y += 90;
	if (!MS.ts) { txt(cr, x, y + 10, 13.5, 0, P.dim, _("偵測中…")); content_h = y + 40; return; }
	if (!MS.nl) {
		card(cr, x, y, w, 70);
		txtc(cr, x + w / 2, y + 35, 13.5, 0, P.dim, _("沒有偵測到載入中的模型"));
		y += 86;
	}
	int cols = w >= 900 ? 2 : 1;
	double gap = 14, cwd = (w - gap * (cols - 1)) / cols, chh = 132;
	for (int i = 0; i < MS.nl; i++) {
		const GLoaded *l = &MS.l[i];
		double xx = x + (i % cols) * (cwd + gap), yy = y + (i / cols) * (chh + gap);
		card(cr, xx, yy, cwd, chh);
		txte(cr, xx + 18, yy + 24, cwd - 36, 15, 1, P.text, l->name);
		double cwid;
		chip(cr, xx + 18, yy + 52, l->source, P.accent, &cwid);
		char cb[40];
		gp_cpy(cb, sizeof cb, l->conf == 0 ? _("服務回報") : l->conf == 1 ? _("指令行判斷") : _("推斷"));
		chip(cr, xx + 18 + cwid + 6, yy + 52, cb, l->conf == 0 ? P.good : l->conf == 1 ? P.accent : P.warn, NULL);
		char v[32], t[200];
		gp_human(v, sizeof v, (double)l->vram);
		snprintf(t, sizeof t, "%s  %s", _("顯示記憶體"), l->vram >= 0 ? v : _("未知"));
		txt(cr, xx + 18, yy + 80, 13, 1, P.text, t);
		const char *gn = l->gpu >= 0 && l->gpu < S.n ? S.g[l->gpu].name : _("未知");
		snprintf(t, sizeof t, "%s：%s", _("所在顯卡"), gn);
		txte(cr, xx + 18, yy + 100, cwd - 36 - 100, 12, 0, P.dim, t);
		if (l->expires_at) {
			if (l->expires_at < 0) snprintf(t, sizeof t, "%s", _("常駐"));
			else { long left = (long)(l->expires_at - now_); if (left < 0) left = 0; snprintf(t, sizeof t, left >= 120 ? _("%ld 分鐘後卸載") : _("%ld 秒後卸載"), left >= 120 ? left / 60 : left); }
			txtr(cr, xx + cwd - 18, yy + 24, 12, 0, P.dim, t);
		}
		if (l->ctx > 0) { snprintf(t, sizeof t, "context %d", l->ctx); txtr(cr, xx + cwd - 18, yy + 80, 12, 0, P.dim, t); }
		if (l->detail[0]) txte(cr, xx + 18, yy + 118, cwd - 36 - (l->unloadable ? 90 : 0), 11, 0, P.dim, l->detail);
		if (l->unloadable) {
			const char *ul = _("卸載");
			double bw = btn_w(cr, ul);
			if (button(cr, xx + cwd - bw - 14, yy + chh - 38, bw, 28, ul, B_NORMAL)) {
				char m[300], err[100];
				snprintf(m, sizeof m, _("要卸載 %s 嗎？\n\n這會請 Ollama 把它從顯示記憶體移除（keep_alive=0），不會刪除模型檔。"), l->name);
				if (confirm(m, _("卸載"))) { if (gp_ollama_unload(l->name, err, sizeof err) == 0) { toast("%s", _("已卸載")); ms_kick(); } else toast("%s", err); }
			}
		}
		if (rclk(xx, yy, cwd, chh)) { snprintf(menu_text, sizeof menu_text, "%s", l->path[0] ? l->path : l->name); static MenuItem m[3]; int k = 0; m[k++] = (MenuItem){ l->path[0] ? N_("複製路徑") : N_("複製名稱"), model_menu_fn, { .i = 0 } }; if (l->path[0]) m[k++] = (MenuItem){ N_("在檔案管理員中顯示"), model_menu_fn, { .i = 1 } }; pm_ui_menu(U, m, k); }
	}
	if (MS.nl) y += ((MS.nl + cols - 1) / cols) * (chh + gap) + 8;
	(void)unload_fn;
	/* 已安裝 */
	int ninst = 0;
	for (int i = 0; i < MS.ni; i++) if (!MS.i[i].loaded) ninst++;
	char t[160];
	snprintf(t, sizeof t, _("已安裝（未載入）：%d"), ninst);
	txt(cr, x, y + 10, 15, 1, P.text, t);
	y += 32;
	if (!ninst) { card(cr, x, y, w, 60); txtc(cr, x + w / 2, y + 30, 13, 0, P.dim, _("沒有找到已安裝的模型（Ollama、Hugging Face、.gguf 資料夾、LM Studio）")); y += 76; }
	for (int i = 0; i < MS.ni && i < 120; i++) {
		const GInst *n = &MS.i[i];
		if (n->loaded) continue;
		int open = model_sel == i;
		double rh = open ? 104 : 60;
		if (y + rh > -10 && y < H_ + 10) {
			card(cr, x, y, w, rh);
			if (hov(x, y, w, rh)) box(cr, x, y, w, rh, 11.5, P.hover, 0.5);
			txte(cr, x + 18, y + 22, w - 420, 13.5, 1, P.text, n->name);
			char d[160];
			snprintf(d, sizeof d, "%s%s%s%s%s%s%s", n->source, n->format[0] ? " · " : "", n->format, n->quant[0] ? " · " : "", n->quant, n->params[0] ? " · " : "", n->params);
			txte(cr, x + 18, y + 42, w - 420, 11.5, 0, P.dim, d);
			char sz[24];
			gp_human(sz, sizeof sz, (double)n->size);
			txtr(cr, x + w - 18, y + 22, 13, 1, P.text, sz);
			const char *fs = n->fit == 0 ? _("可能放得下") : n->fit == 1 ? _("單卡放不下，可能分到多卡") : n->fit == 2 ? _("可能放不下（需 CPU 卸載）") : _("不知道");
			unsigned fc = n->fit == 0 ? P.good : n->fit == 3 ? P.dim : P.warn;
			pm_font(cr, 11.5, 1);
			double fw = pm_textw(cr, fs) + 18;
			chip(cr, x + w - 18 - fw, y + 42, fs, fc, NULL);
			struct tm tm;
			time_t mt = n->mtime;
			localtime_r(&mt, &tm);
			char ds[40];
			strftime(ds, sizeof ds, "%Y-%m-%d", &tm);
			txtr(cr, x + w - 18 - fw - 160 + 150, y + 20, 11.5, 0, P.dim, "");
			txt(cr, x + w - 330, y + 22, 11.5, 0, P.dim, ds);
			if (open) {
				txte(cr, x + 18, y + 68, w - 36 - 190, 11.5, 0, P.dim, n->path);
				const char *note = _("估計只是粗估：模型大小加約 10% 與 512 MiB 的 KV cache 餘量，對照目前剩餘的顯示記憶體；實際還要看 context 長度與批次大小。");
				txte(cr, x + 18, y + 88, w - 36, 11, 0, P.dim, note);
				if (!strcmp(n->source, "Ollama") && show_done && !strcmp(show_name, n->name) && show_params[0]) {
					char dd[100];
					snprintf(dd, sizeof dd, "%s %s %s", show_family, show_params, show_quant);
					txtr(cr, x + w - 18, y + 68, 12, 1, P.accent, dd);
				}
			}
			if (clk(x, y, w, rh)) {
				model_sel = open ? -1 : i;
				if (!open && !strcmp(n->source, "Ollama") && !show_busy) { gp_cpy(show_name, sizeof show_name, n->name); show_done = 0; show_busy = 1; pthread_create(&show_th, NULL, show_run, NULL); pthread_detach(show_th); }
			}
			if (rclk(x, y, w, rh)) {
				snprintf(menu_text, sizeof menu_text, "%s", n->path);
				static MenuItem m[2] = { { N_("複製路徑"), model_menu_fn, { .i = 0 } }, { N_("在檔案管理員中顯示"), model_menu_fn, { .i = 1 } } };
				pm_ui_menu(U, m, 2);
			}
		}
		y += rh + 6;
	}
	para(cr, x, y + 6, w, 11.5, P.dim, 16, _("全部只讀：只讀取檔名與大小，不讀模型內容，也不會載入或刪除模型。偵測只連本機（127.0.0.1 與 UNIX socket），逾時 1 秒。"), 1);
	y += 44;
	content_h = y + scroll_[T_MODEL] + 10;
}

/* ---------------------------------------------------------------- 驅動說明 */
static void code_box(cairo_t *cr, double x, double *y, double w, const char *title, const char *text)
{
	int lines = 1;
	for (const char *p = text; *p; p++) if (*p == '\n') lines++;
	double h = lines * 22 + 56;
	card(cr, x, *y, w, h);
	txt(cr, x + 18, *y + 20, 12.5, 1, P.dim, title);
	const char *l = _("複製指令");
	double bw = btn_w(cr, l);
	if (button(cr, x + w - bw - 14, *y + 8, bw, 26, l, B_NORMAL)) copy_text(text);
	box(cr, x + 14, *y + 40, w - 28, lines * 22 + 6, 8, P.dark ? 0x15171a : 0xf0f2f6, 1);
	char t[1600];
	gp_cpy(t, sizeof t, text);
	int i = 0;
	for (char *sv, *ln = strtok_r(t, "\n", &sv); ln; ln = strtok_r(NULL, "\n", &sv), i++) txte(cr, x + 24, *y + 54 + i * 22, w - 48, 12.5, 0, ln[0] == '#' ? P.dim : P.text, ln);
	*y += h + 12;
}
static void page_guide(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22 - scroll_[T_GUIDE];
	if (guide_dirty) { gp_guide_distro(&S, &GD, guide_distro ? (const char *[]){ "", "ubuntu", "debian", "fedora", "rocky" }[guide_distro] : NULL); guide_dirty = 0; }
	txt(cr, x, y + 14, 20, 1, P.text, _("驅動說明"));
	y += 40;
	int bad = guide_needed();
	unsigned col = bad ? P.bad : P.good;
	double th = para(cr, x + 24, 0, w - 48, 13.5, P.text, 21, bad ? GD.text : _("NVIDIA 驅動沒有問題，或這台電腦沒有 NVIDIA 顯卡。下面是需要時可以用的檢查指令。"), 0);
	box(cr, x - 0.5, y - 0.5, w + 1, th + 40 + 1, 14.5, col, 0.5);
	box(cr, x, y, w, th + 40, 14, mix(P.card, col, P.dark ? 0.14 : 0.07), 1);
	para(cr, x + 24, y + 20, w - 48, 13.5, P.text, 21, bad ? GD.text : _("NVIDIA 驅動沒有問題，或這台電腦沒有 NVIDIA 顯卡。下面是需要時可以用的檢查指令。"), 1);
	y += th + 56;
	if (bad && GD.cmds[0]) {
		const char *dn[5] = { _("這台電腦"), "Ubuntu", "Debian", "Fedora", "Rocky" };
		txt(cr, x, y + 12, 15, 1, P.text, _("各發行版的官方安裝方式"));
		double sw = seg_w(cr, dn, 5);
		if (segment(cr, x + w - sw, y, 32, dn, 5, &guide_distro)) guide_dirty = 1;
		y += 42;
		char t[200];
		snprintf(t, sizeof t, "%s%s%s", GD.distro, GD.src[0] ? " · " : "", GD.src);
		code_box(cr, x, &y, w, t, GD.cmds);
	}
	if (GD.secureboot >= 0) {
		char t[200];
		snprintf(t, sizeof t, _("Secure Boot：%s"), GD.secureboot ? _("{狀態}開啟") : _("{狀態}關閉"));
		txt(cr, x, y + 6, 12.5, 1, GD.secureboot ? P.warn : P.dim, t);
		y += 26;
	}
	code_box(cr, x, &y, w, _("檢查指令（只提供文字，不會自動執行）"), GD.verify);
	para(cr, x, y, w, 12, P.dim, 18, _("NVIDIA 專有驅動不是自由軟體：Pomelo 不隨附、不打包、不下載，也不會在安裝流程自動安裝；是否安裝由你自己決定。指令只供複製，不會由本程式執行。"), 1);
	y += 52;
	content_h = y + scroll_[T_GUIDE] + 10;
}

/* ---------------------------------------------------------------- 設定 */
static int stepper(cairo_t *cr, double x, double y, int *v, int lo, int hi, const char *unit)
{
	int ch = 0;
	char b[24];
	snprintf(b, sizeof b, "%d %s", *v, unit);
	box(cr, x - 0.5, y - 0.5, 138 + 1, 30 + 1, 8.5, P.line, 1);
	box(cr, x, y, 138, 30, 8, P.card, 1);
	txtc(cr, x + 14, y + 15, 16, 1, P.accent, "−");
	txtc(cr, x + 69, y + 15, 13, 1, P.text, b);
	txtc(cr, x + 124, y + 15, 16, 1, P.accent, "+");
	if (clk(x, y, 30, 30) && *v > lo) { (*v)--; ch = 1; }
	if (clk(x + 108, y, 30, 30) && *v < hi) { (*v)++; ch = 1; }
	return ch;
}
static void set_row(cairo_t *cr, double x, double y, double w, const char *label, const char *sub)
{
	txt(cr, x + 20, y + (sub ? 20 : 28), 13.5, 0, P.text, label);
	if (sub) txte(cr, x + 20, y + 40, w - 330, 11.5, 0, P.dim, sub);
}
static void page_settings(cairo_t *cr, double cx, double cw)
{
	double x = cx + 24, w = cw - 48, y = 22 - scroll_[T_SET];
	txt(cr, x, y + 14, 20, 1, P.text, _("{顯卡監視}設定"));
	y += 44;
	/* 取樣 */
	txt(cr, x, y + 6, 12, 1, P.dim, _("取樣"));
	y += 22;
	card(cr, x, y, w, 56 * 2);
	set_row(cr, x, y + 4, w, _("取樣間隔"), NULL);
	{
		static const int iv[4] = { 500, 1000, 2000, 5000 };
		const char *lb[4] = { "0.5 s", "1 s", "2 s", "5 s" };
		int cur = 1;
		for (int i = 0; i < 4; i++) if (iv[i] == CFG.interval_ms) cur = i;
		double sw = seg_w(cr, lb, 4);
		if (segment(cr, x + w - sw - 20, y + 12, 32, lb, 4, &cur)) cfg_set_int("interval", iv[cur]);
	}
	set_row(cr, x, y + 56, w, _("資料來源"), _("自動：先用 NVML（效率高），沒有或失敗再用 nvidia-smi"));
	{
		const char *lb[3] = { _("自動"), _("只用 NVML"), _("只用 nvidia-smi") };
		int cur = CFG.backend;
		double sw = seg_w(cr, lb, 3);
		if (segment(cr, x + w - sw - 20, y + 56 + 12, 32, lb, 3, &cur)) cfg_set_str("backend", cur == 1 ? "nvml" : cur == 2 ? "smi" : "auto");
	}
	y += 56 * 2 + 20;
	/* 門檻 */
	txt(cr, x, y + 6, 12, 1, P.dim, _("警示門檻"));
	y += 22;
	card(cr, x, y, w, 56 * 4);
	struct { const char *k, *name; int *v; int lo, hi; const char *unit; } th[4] = {
		{ "temp_warn", _("溫度：注意（橘）"), &CFG.temp_warn, 50, 110, "°C" }, { "temp_crit", _("溫度：嚴重（紅）"), &CFG.temp_crit, 50, 120, "°C" },
		{ "mem_warn", _("顯示記憶體：注意（橘）"), &CFG.mem_warn, 50, 100, "%" }, { "mem_crit", _("顯示記憶體：嚴重（紅）"), &CFG.mem_crit, 50, 100, "%" } };
	for (int i = 0; i < 4; i++) {
		set_row(cr, x, y + i * 56 + 4, w, th[i].name, NULL);
		int v = *th[i].v;
		if (stepper(cr, x + w - 158, y + i * 56 + 13, &v, th[i].lo, th[i].hi, th[i].unit)) cfg_set_int(th[i].k, v);
	}
	y += 56 * 4 + 20;
	/* 警示開關 */
	txt(cr, x, y + 6, 12, 1, P.dim, _("要提醒的項目"));
	y += 22;
	int nr = gp_alert_rules();
	card(cr, x, y, w, nr * 44 + 8);
	for (int i = 0; i < nr; i++) {
		const char *id = gp_rule_id(i);
		int on = !rule_off(id);
		txt(cr, x + 20, y + 26 + i * 44, 13, 0, P.text, gp_rule_name(id));
		if (toggle(cr, x + w - 62, y + 14 + i * 44, &on)) rule_set(id, !on);
	}
	y += nr * 44 + 28;
	/* 通知 */
	txt(cr, x, y + 6, 12, 1, P.dim, _("通知"));
	y += 22;
	card(cr, x, y, w, 56 * 2);
	set_row(cr, x, y + 4, w, _("警示時用桌面通知提醒"), _("同一個警示 30 分鐘內只通知一次；只在視窗開著時檢查"));
	{ int on = CFG.notify; if (toggle(cr, x + w - 62, y + 16, &on)) cfg_set_int("notify", on); }
	set_row(cr, x, y + 56 + 4, w, _("視窗關著時也定期檢查（選用）"), "systemctl --user enable --now pomelo-gpu-check.timer");
	{ const char *l = _("複製指令"); double bw = btn_w(cr, l); if (button(cr, x + w - bw - 20, y + 56 + 14, bw, 30, l, B_NORMAL)) copy_text("systemctl --user enable --now pomelo-gpu-check.timer"); }
	y += 56 * 2 + 20;
	/* 模型 */
	txt(cr, x, y + 6, 12, 1, P.dim, _("AI 模型"));
	y += 22;
	card(cr, x, y, w, 56 * 3);
	set_row(cr, x, y + 4, w, _("掃描本機常見的 AI 服務埠"), _("8000、8080、1234、5000、7860；預設只查 Ollama 與已知處理程序的埠"));
	{ int on = CFG.scan_ports; if (toggle(cr, x + w - 62, y + 16, &on)) cfg_set_int("scan_ports", on); }
	set_row(cr, x, y + 56 + 4, w, _("允許管理 Ollama 模型"), _("開啟後才會出現「卸載」按鈕（需確認；不提供刪除）"));
	{ int on = CFG.ollama_manage; if (toggle(cr, x + w - 62, y + 56 + 16, &on)) cfg_set_int("ollama_manage", on); }
	set_row(cr, x, y + 112 + 4, w, _("額外的模型資料夾"), _("多個用冒號分隔"));
	{
		static int focus;
		if (!settings_dirs[0] && CFG.model_dirs[0] && !focus) gp_cpy(settings_dirs, sizeof settings_dirs, CFG.model_dirs);
		double ix = x + w - 340, iy = y + 112 + 12, iw = 320;
		box(cr, ix - 1, iy - 1, iw + 2, 34, 8, focus ? P.accent : P.line, 1);
		box(cr, ix, iy, iw, 32, 7, P.card, 1);
		if (clk(ix, iy, iw, 32)) focus = 1;
		else if (U->clicked && !U->claimed && !inside(ix, iy, iw, 32)) focus = 0;
		if (focus && U->keylen > 0 && !(U->keystate & (ControlMask | Mod1Mask))) {
			size_t l = strlen(settings_dirs);
			if (U->key == XK_BackSpace) { while (l > 0 && ((unsigned char)settings_dirs[l - 1] & 0xC0) == 0x80) l--; if (l) l--; settings_dirs[l] = 0; cfg_set_str("model_dirs", settings_dirs); }
			else if ((unsigned char)U->keybuf[0] >= 32 && l + (size_t)U->keylen < sizeof settings_dirs) { strncat(settings_dirs, U->keybuf, (size_t)U->keylen); cfg_set_str("model_dirs", settings_dirs); }
		} else if (focus && U->key == XK_BackSpace) { size_t l = strlen(settings_dirs); while (l > 0 && ((unsigned char)settings_dirs[l - 1] & 0xC0) == 0x80) l--; if (l) l--; settings_dirs[l] = 0; cfg_set_str("model_dirs", settings_dirs); }
		txte(cr, ix + 10, iy + 16, iw - 20, 13, 0, settings_dirs[0] ? P.text : P.dim, settings_dirs[0] ? settings_dirs : "~/my-models");
	}
	y += 56 * 3 + 20;
	para(cr, x, y, w, 12, P.dim, 18, _("這個程式全部只讀：不會調整風扇、功耗上限或時脈，所有資料只在本機，不會上傳。"), 1);
	y += 44;
	content_h = y + scroll_[T_SET] + 10;
}

/* ---------------------------------------------------------------- 主迴圈 */
static void build(PmUI *u)
{
	U = u;
	pal_set(pm_dark);
	cairo_t *cr = u->cr;
	W_ = u->w; H_ = u->h; mx_ = u->mx; my_ = u->my;
	/* libpomelo 只在按下按鍵時更新 u->mx；X11 上自己問游標位置，懸停（折線圖提示、按鈕亮起）才會動 */
	if (ptr_ok && !u->clicked && !u->down) { mx_ = ptr_x; my_ = ptr_y; }
	now_ = time(NULL);
	wheel_ = pm_ui_wheel_steps;
	pm_ui_wheel_steps = 0;
	rc_flag = pm_ui_rclick_at(u, &rc_x, &rc_y);
	rc_used = 0;
	int key = tab;
	if (wheel_) { scroll_[key] += wheel_ * 60; }
	{ int mx = (int)content_h - H_ + 30; if (mx < 0) mx = 0; if (scroll_[key] > mx) scroll_[key] = mx; if (scroll_[key] < 0) scroll_[key] = 0; }
	pm_font(cr, 13, 0);
	fillc(cr, P.bg, 1);
	cairo_paint(cr);
	frames++;
	double cx = SIDE_W, cw = W_ - SIDE_W;
	cairo_save(cr);
	cairo_rectangle(cr, cx, 0, cw, H_);
	cairo_clip(cr);
	if (frames <= 1) txt(cr, cx + 32, 48, 14, 0, P.dim, _("載入中…"));
	else switch (tab) {
	case T_OVER: if (sel_gpu >= 0 && sel_gpu < S.n && have_data) page_detail(cr, cx, cw); else page_overview(cr, cx, cw); break;
	case T_PROC: page_procs(cr, cx, cw); break;
	case T_MODEL: page_models(cr, cx, cw); break;
	case T_GUIDE: page_guide(cr, cx, cw); break;
	case T_SET: page_settings(cr, cx, cw); break;
	}
	cairo_restore(cr);
	draw_side(cr);
	/* 內容上方空白處的右鍵：重新整理／暫停／設定 */
	if (rc_flag && !rc_used && rc_x > SIDE_W) {
		U->mx = rc_x + 22; U->my = rc_y + 12;
		static MenuItem m[3] = { { N_("重新整理"), gpu_menu_fn, { .i = 2 } }, { N_("暫停取樣"), gpu_menu_fn, { .i = 3 } }, { N_("設定…"), gpu_menu_fn, { .i = 4 } } };
		m[1].label = paused ? N_("繼續取樣") : N_("暫停取樣");
		pm_ui_menu(U, m, 3);
	}
	if (status[0] && now_ < status_until) {
		pm_font(cr, 13, 0);
		double tw = pm_textw(cr, status) + 32, tx = cx + (cw - tw) / 2, ty = H_ - 54;
		box(cr, tx, ty, tw, 36, 18, P.dark ? 0x4a4e57 : 0x2b2f38, 0.96);
		txt(cr, tx + 16, ty + 18, 13, 0, 0xffffff, status);
	}
	if (u->key == XK_Escape && sel_gpu >= 0 && tab == T_OVER) { sel_gpu = -1; scroll_[T_OVER] = 0; u->again = 1; }
	if (u->key == XK_BackSpace && sel_gpu >= 0 && tab == T_OVER && !u->keylen) { sel_gpu = -1; u->again = 1; }
}

static void tick(PmUI *u)
{
	U = u;
	now_ = time(NULL);
	if (status[0] && now_ >= status_until) { status[0] = 0; pm_ui_redraw(u); }
	if (frames < 2) { pm_ui_tick_ms(30); return; }
	if (!C) {
		C = gp_collector_new();
		gp_cfg_load(&CFG);
		gp_collect_reload(C);
		gp_collect_start(C, CFG.interval_ms);
		if (!ms_started) { pthread_create(&ms_th, NULL, ms_loop, NULL); ms_started = 1; }
		pm_ui_tick_ms(100);
		return;
	}
	int vis = window_visible(u);
	int moved = 0;
	if (!u->wl && dpy && u->win && vis) {
		Window rw, cw;
		int rx, ry, wx, wy;
		unsigned km;
		if (XQueryPointer(dpy, u->win, &rw, &cw, &rx, &ry, &wx, &wy, &km)) {
			if (wx != ptr_x || wy != ptr_y) { ptr_x = wx; ptr_y = wy; moved = 1; }
			ptr_ok = 1;
		}
	}
	if (vis != vis_prev) {
		vis_prev = vis;
		gp_collect_visible(C, vis);
		pthread_mutex_lock(&ms_mu);
		ms_visible = vis;
		pthread_cond_broadcast(&ms_cv);
		pthread_mutex_unlock(&ms_mu);
		if (vis) pm_ui_redraw(u);
	}
	if (!vis) { pm_ui_tick_ms(3000); return; }                 /* 看不到：不取樣、不重畫，只偶爾確認是不是又看得到了 */
	data_update();
	if (admin_done && admin_busy) { admin_busy = 0; pm_ui_redraw(u); }
	if (show_done && show_busy) { show_busy = 0; pm_ui_redraw(u); }
	if (tab == T_MODEL && MS.nl) pm_ui_redraw(u);               /* 到期倒數 */
	int iv = CFG.interval_ms;
	int on_chart = tab == T_OVER && sel_gpu >= 0 && ptr_ok && ptr_x >= chart_x && ptr_x < chart_x + chart_w && ptr_y >= chart_y && ptr_y < chart_y + chart_h;
	if (moved && on_chart) pm_ui_redraw(u);
	pm_ui_tick_ms(!have_data ? 100 : on_chart ? 120 : iv < 250 ? 250 : iv);
}

static void tab_from_name(const char *p)
{
	if (!strcmp(p, "processes")) tab = T_PROC;
	else if (!strcmp(p, "models")) tab = T_MODEL;
	else if (!strcmp(p, "guide")) tab = T_GUIDE;
	else if (!strcmp(p, "settings")) tab = T_SET;
	else if (!strcmp(p, "detail")) { tab = T_OVER; sel_gpu = gp_opt_gpu >= 0 ? gp_opt_gpu : 0; }
}

int gp_gui_main(int argc, char **argv)
{
	(void)argc; (void)argv;
	setlocale(LC_ALL, "");
	setlocale(LC_NUMERIC, "C");
	pm_conf_load();
	gp_cfg_load(&CFG);
	if (gp_opt_page[0]) tab_from_name(gp_opt_page);
	if (getenv("POMELO_GPU_DETAIL")) sel_gpu = atoi(getenv("POMELO_GPU_DETAIL"));
	pm_ui_native = 1;
	return pm_ui_run(_("顯卡監視"), "pomelo-gpu", 1240, 800, build, tick, 30, app_icon);
}
int gp_gui_icon(const char *path) { return pm_ui_write_icon(app_icon, path); }
