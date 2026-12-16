/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui.c — Pomelo VPN 的視窗（全部自繪；用 libpomelo 的 pm_ui_run）
 *
 * 設計原則「一眼看懂」：頂端一條橫幅先給結論（綠／橘／紅／灰＋一句白話），下面是兩張卡（OpenVPN 伺服器、Tailscale），
 * 注意事項放在最下方（標題、為什麼重要、建議做法）。設定精靈一頁一件事。色彩語意與主機醫生、備份一致。
 * 所有會改變系統的動作都經 pkexec 的 pomelo-vpn-admin（白名單子命令），危險動作先說明並確認。
 * 效能：不常駐；資料在背景執行緒載入；視窗開著時閒置每 10 秒才醒一次，有工作在跑才加快。 */
#define _GNU_SOURCE
#include <pomelo.h>
#include "vpn.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "gui-kit.h"

enum { PG_OVERVIEW, PG_OVPN, PG_TS, PG_INSTALL, PG_SET, PG_N };
static const char *const pg_names[PG_N] = { N_("總覽"), N_("OpenVPN"), N_("Tailscale"), N_("下載與安裝"), N_("設定") };
static int page = PG_OVERVIEW;
#define SIDE_W 188
static int frames, rc_x, rc_y, rc_flag;
static double scroll_[16];
static time_t now_;
static struct timespec t_start;
static char toast_msg[300];
static time_t toast_until;
static void toast(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void toast(const char *fmt, ...)
{
	va_list ap; va_start(ap, fmt); vsnprintf(toast_msg, sizeof toast_msg, fmt, ap); va_end(ap);
	toast_until = time(NULL) + 4;
}
static int rc_in(double x, double y, double w, double h) { return rc_flag && rc_x >= x && rc_x < x + w && rc_y >= y && rc_y < y + h && rc_y >= clip_top_ && rc_y < clip_bot_; }

/* ---------------------------------------------------------------- 小工具 */
static const char *fmt_date(time_t t)
{
	static char b[4][32]; static int k;
	char *o = b[k++ & 3];
	if (!t) { snprintf(o, 32, "—"); return o; }
	struct tm tm; gmtime_r(&t, &tm);
	strftime(o, 32, "%Y-%m-%d", &tm);
	return o;
}
static const char *fmt_bytes(long long v)
{
	static char b[4][32]; static int k;
	char *o = b[k++ & 3];
	if (v < 1024) snprintf(o, 32, "%lld B", v);
	else if (v < 1024 * 1024) snprintf(o, 32, "%.1f KB", v / 1024.0);
	else if (v < 1024LL * 1024 * 1024) snprintf(o, 32, "%.1f MB", v / 1048576.0);
	else snprintf(o, 32, "%.2f GB", v / 1073741824.0);
	return o;
}
static const char *fmt_ago(time_t t)
{
	static char b[4][48]; static int k;
	char *o = b[k++ & 3];
	long d = (long)(now_ - t);
	if (!t) snprintf(o, 48, "—");
	else if (d < 90) snprintf(o, 48, _("%ld 秒前"), d < 0 ? 0 : d);
	else if (d < 5400) snprintf(o, 48, _("%ld 分鐘前"), d / 60);
	else if (d < 172800) snprintf(o, 48, _("%ld 小時前"), d / 3600);
	else snprintf(o, 48, _("%ld 天前"), d / 86400);
	return o;
}
static void copy_text(const char *s)
{
	const char *tools[][3] = { { "wl-copy", NULL, NULL }, { "xclip", "-selection", "clipboard" }, { "xsel", "-ib", NULL } };
	for (int i = 0; i < 3; i++) {
		if (!pm_have(tools[i][0])) continue;
		int pf[2]; if (pipe(pf)) return;
		pid_t p = fork();
		if (!p) { if (pm_dpy) close(ConnectionNumber(pm_dpy)); dup2(pf[0], 0); close(pf[0]); close(pf[1]); setsid(); execlp(tools[i][0], tools[i][0], tools[i][1], tools[i][2], (char *)NULL); _exit(127); }
		close(pf[0]); if (write(pf[1], s, strlen(s)) < 0) {} close(pf[1]);
		toast("%s", _("已複製")); return;
	}
	toast("%s", _("找不到可用的剪貼簿工具"));
}
static void open_url(const char *u) { if (vp_valid_https_url(u)) pm_open(u); }

/* ---------------------------------------------------------------- 圖示 */
cairo_surface_t *vp_app_icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 64.0, size / 64.0);
	pm_rrect(cr, 2, 2, 60, 60, 14, 14);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, 64);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.35, 0.60, 0.98);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.14, 0.34, 0.80);
	cairo_set_source(cr, g); cairo_fill(cr); cairo_pattern_destroy(g);
	/* 盾牌加鑰匙孔 */
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_move_to(cr, 32, 10); cairo_line_to(cr, 49, 16); cairo_line_to(cr, 49, 31); cairo_curve_to(cr, 49, 43, 41, 51, 32, 55); cairo_curve_to(cr, 23, 51, 15, 43, 15, 31); cairo_line_to(cr, 15, 16); cairo_close_path(cr); cairo_fill(cr);
	cairo_set_source_rgb(cr, 0.14, 0.34, 0.80);
	cairo_arc(cr, 32, 28, 5.5, 0, 7); cairo_fill(cr);
	cairo_move_to(cr, 29.5, 31); cairo_line_to(cr, 34.5, 31); cairo_line_to(cr, 36, 43); cairo_line_to(cr, 28, 43); cairo_close_path(cr); cairo_fill(cr);
	cairo_destroy(cr);
	return s;
}
int vp_gui_icon(const char *path) { return pm_ui_write_icon(vp_app_icon, path); }
static void glyph(cairo_t *cr, int i, double cx, double cy, double r, unsigned col)
{
	cairo_new_path(cr); fillc(cr, col, 1); cairo_set_line_width(cr, 1.9); cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	switch (i) {
	case PG_OVERVIEW: for (int k = 0; k < 2; k++) for (int j = 0; j < 2; j++) { pm_rrect(cr, cx - r + k * r * 1.1, cy - r + j * r * 1.1, r * 0.9, r * 0.9, 2, 2); cairo_fill(cr); } break;
	case PG_OVPN: cairo_move_to(cr, cx, cy - r); cairo_line_to(cr, cx + r * 0.9, cy - r * 0.6); cairo_line_to(cr, cx + r * 0.9, cy + r * 0.1); cairo_curve_to(cr, cx + r * 0.9, cy + r * 0.7, cx + r * 0.4, cy + r * 0.95, cx, cy + r * 1.1); cairo_curve_to(cr, cx - r * 0.4, cy + r * 0.95, cx - r * 0.9, cy + r * 0.7, cx - r * 0.9, cy + r * 0.1); cairo_line_to(cr, cx - r * 0.9, cy - r * 0.6); cairo_close_path(cr); cairo_fill(cr); break;
	case PG_TS: for (int k = 0; k < 3; k++) for (int j = 0; j < 3; j++) { cairo_new_sub_path(cr); cairo_arc(cr, cx - r * 0.8 + k * r * 0.8, cy - r * 0.8 + j * r * 0.8, r * 0.26, 0, 7); cairo_fill(cr); } break;
	case PG_INSTALL: cairo_move_to(cr, cx, cy - r); cairo_line_to(cr, cx, cy + r * 0.4); cairo_stroke(cr); cairo_move_to(cr, cx - r * 0.6, cy - r * 0.2); cairo_line_to(cr, cx, cy + r * 0.5); cairo_line_to(cr, cx + r * 0.6, cy - r * 0.2); cairo_stroke(cr); cairo_move_to(cr, cx - r, cy + r * 0.95); cairo_line_to(cr, cx + r, cy + r * 0.95); cairo_stroke(cr); break;
	default: cairo_new_sub_path(cr); cairo_arc(cr, cx, cy, r * 0.5, 0, 7); cairo_stroke(cr); for (int k = 0; k < 8; k++) { double a = k * M_PI / 4; cairo_move_to(cr, cx + cos(a) * r * 0.75, cy + sin(a) * r * 0.75); cairo_line_to(cr, cx + cos(a) * r * 1.0, cy + sin(a) * r * 1.0); cairo_stroke(cr); } break;
	}
}

/* ---------------------------------------------------------------- 資料（背景執行緒載入） */
static VpnState S;
static pthread_t load_th;
static volatile int load_done, loading, have_data;
static VpnState *NEWD;
static long last_load_t;
static int want_ts_load = 1;
static void *load_main(void *a)
{
	(void)a;
	VpnState *d = calloc(1, sizeof *d);
	vp_state_load(d, want_ts_load);
	NEWD = d;
	__atomic_store_n(&load_done, 1, __ATOMIC_RELEASE);
	return NULL;
}
static void reload_start(void)
{
	if (loading) return;
	loading = 1; load_done = 0;
	last_load_t = (long)time(NULL);
	if (pthread_create(&load_th, NULL, load_main, NULL)) loading = 0;
}

/* ---------------------------------------------------------------- 背景工作（pkexec 輔助程式、套件安裝、curl…） */
typedef void (*JobDone)(int rc, const char *out);
static struct {
	pid_t pid; int fd, infd; char *buf; size_t len, cap; const char *in; size_t inoff;
	int running; char label[160]; JobDone done; int rc_pending; time_t t0;
} J;
static char job_out[8192];
static int job_rc;
static pid_t job_child;
static void job_fwd_term(int s) { (void)s; if (job_child > 0) kill(job_child, SIGTERM); }
static void job_cancel(void) { if (J.running && J.pid > 1) kill(J.pid, SIGTERM); }
static void job_free_in(void) { if (J.in) { memset((char *)J.in, 0, strlen(J.in)); free((char *)J.in); J.in = NULL; } }
static int job_start(const char *label, char *const *argv, const char *stdin_data, JobDone done)
{
	if (J.running) return -1;
	int po[2], pi[2] = { -1, -1 };
	if (pipe2(po, O_CLOEXEC)) return -1;
	if (stdin_data && pipe2(pi, O_CLOEXEC)) { close(po[0]); close(po[1]); return -1; }
	pid_t p = fork();
	if (p < 0) return -1;
	if (!p) {
		/* 中間程序：libpomelo 把 SIGCHLD 設成忽略（收不到結束碼），所以這裡自己等指令做完，
		 * 把結束碼以「\x1e<碼>」附在輸出最後面。取消時（SIGTERM）轉給指令。 */
		if (pm_dpy) close(ConnectionNumber(pm_dpy));
		setsid();
		signal(SIGCHLD, SIG_DFL);
		pid_t q = fork();
		if (!q) {
			if (stdin_data) dup2(pi[0], 0); else { int dn = open("/dev/null", O_RDONLY); dup2(dn, 0); }
			dup2(po[1], 1); dup2(po[1], 2);
			setenv("LC_ALL", "C.UTF-8", 1);
			execvp(argv[0], argv);
			_exit(127);
		}
		if (q > 0) { job_child = q; struct sigaction sa = { .sa_handler = job_fwd_term }; sigaction(SIGTERM, &sa, NULL); }
		close(pi[0]); if (stdin_data) close(pi[1]);
		int st = 0, code = 127;
		if (q > 0) { while (waitpid(q, &st, 0) < 0 && errno == EINTR) {} code = WIFEXITED(st) ? WEXITSTATUS(st) : 128; }
		char mk[24]; int ml = snprintf(mk, sizeof mk, "\x1e%d", code);
		if (write(po[1], mk, (size_t)ml) < 0) {}
		_exit(0);
	}
	close(po[1]);
	memset(&J, 0, sizeof J);
	J.pid = p; J.fd = po[0]; J.running = 1; J.done = done; J.t0 = time(NULL);
	snprintf(J.label, sizeof J.label, "%s", label);
	J.cap = 4096; J.buf = malloc(J.cap); J.buf[0] = 0;
	if (stdin_data) { J.in = strdup(stdin_data); J.infd = pi[1]; close(pi[0]); fcntl(J.infd, F_SETFL, O_NONBLOCK); }
	else J.infd = -1;
	fcntl(J.fd, F_SETFL, O_NONBLOCK);
	pm_ui_tick_ms(120);
	return 0;
}
static int job_poll(void)
{
	if (!J.running) return 0;
	for (;;) {
		if (J.infd >= 0) {
			size_t il = strlen(J.in);
			ssize_t w = write(J.infd, J.in + J.inoff, il - J.inoff);
			if (w > 0) J.inoff += (size_t)w;
			if (J.inoff >= il || (w < 0 && errno != EAGAIN)) { close(J.infd); J.infd = -1; job_free_in(); }
		}
		if (J.len + 2048 > J.cap && J.cap < (1u << 21)) { J.cap *= 2; J.buf = realloc(J.buf, J.cap); }
		ssize_t r = read(J.fd, J.buf + J.len, J.cap - J.len - 1);
		if (r > 0) { J.len += (size_t)r; J.buf[J.len] = 0; continue; }
		if (r < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
		/* EOF：中間程序已結束；結束碼在最後的 \x1e<碼> */
		J.buf[J.len] = 0;
		int rc = -1;
		char *mk = strrchr(J.buf, '\x1e');
		if (mk) { rc = atoi(mk + 1); *mk = 0; }
		close(J.fd); if (J.infd >= 0) close(J.infd); job_free_in();
		J.running = 0;
		snprintf(job_out, sizeof job_out, "%s", J.buf);
		job_rc = rc;
		JobDone d = J.done;
		char *full = J.buf; J.buf = NULL;
		if (d) d(rc, full);
		free(full);
		return 1;
	}
}
/* 輔助程式的最後一行要是 OK */
static int admin_ok(int rc, const char *out) { return rc == 0 && out && (strstr(out, "\nOK\n") || !strncmp(out, "OK\n", 3)); }
static int admin_job(const char *label, const char *sub, const char *a1, const char *a2, const char *a3, const char *stdin_data, JobDone done)
{
	char *args[8]; int k = 0;
	args[k++] = (char *)sub;
	if (a1) args[k++] = (char *)a1;
	if (a2) args[k++] = (char *)a2;
	if (a3) args[k++] = (char *)a3;
	args[k] = NULL;
	char *av[16];
	vp_admin_argv(av, 16, args);
	return job_start(label, av, stdin_data, done);
}
/* 套件安裝：沿用 libpomelo 的 pm_pkg_argv（apt／dnf、install-min 不裝建議套件），經 pkexec */
static int pkg_job(const char *label, const char *const *debs, int n, const char *action, JobDone done)
{
	char *pa[24];
	int pn = pm_pkg_argv(action, debs, n, pa, 24);
	if (!pn) return -1;
	char *av[32]; int k = 0;
	if (!getenv("POMELO_VPN_NOPKEXEC") && geteuid() != 0) { av[k++] = "pkexec"; }
	av[k++] = "env"; av[k++] = "DEBIAN_FRONTEND=noninteractive"; av[k++] = "LC_ALL=C";
	for (int i = 0; i < pn && k < 31; i++) av[k++] = pa[i];
	av[k] = NULL;
	return job_start(label, av, NULL, done);
}

/* ---------------------------------------------------------------- 對話窗 */
enum { M_NONE, M_CONFIRM, M_RESULT, M_QR, M_INPUT };
static struct {
	int kind;
	char title[160], body[3000], mono[3600], check_label[240], okl[48], cancell[48];
	int has_check, check, danger;
	void (*ok)(void);
	char inbuf[2][128]; int nin; char inlabel[2][80]; int insecret;
	int qr_n; unsigned char *qr; time_t qr_until; int qr_url;
	double mscroll;
} M;
static int modal;
static void modal_close(void) { modal = M_NONE; M.kind = M_NONE; if (M.qr) { free(M.qr); M.qr = NULL; } memset(M.inbuf, 0, sizeof M.inbuf); }
static void modal_confirm(const char *title, const char *body, const char *mono, const char *check, const char *ok, int danger, void (*fn)(void))
{
	memset(&M, 0, sizeof M);
	M.kind = M_CONFIRM; modal = M_CONFIRM;
	snprintf(M.title, sizeof M.title, "%s", title); snprintf(M.body, sizeof M.body, "%s", body ? body : "");
	snprintf(M.mono, sizeof M.mono, "%s", mono ? mono : "");
	if (check) { M.has_check = 1; snprintf(M.check_label, sizeof M.check_label, "%s", check); }
	snprintf(M.okl, sizeof M.okl, "%s", ok); snprintf(M.cancell, sizeof M.cancell, "%s", _("取消"));
	M.danger = danger; M.ok = fn;
}
static void modal_result(const char *title, const char *body, const char *mono)
{
	memset(&M, 0, sizeof M);
	M.kind = M_RESULT; modal = M_RESULT;
	snprintf(M.title, sizeof M.title, "%s", title); snprintf(M.body, sizeof M.body, "%s", body ? body : "");
	snprintf(M.mono, sizeof M.mono, "%s", mono ? mono : "");
	snprintf(M.okl, sizeof M.okl, "%s", _("確定"));
}
static void modal_input(const char *title, const char *body, const char *l1, const char *l2, int secret, const char *ok, void (*fn)(void))
{
	memset(&M, 0, sizeof M);
	M.kind = M_INPUT; modal = M_INPUT;
	snprintf(M.title, sizeof M.title, "%s", title); snprintf(M.body, sizeof M.body, "%s", body ? body : "");
	M.nin = l2 ? 2 : 1; snprintf(M.inlabel[0], sizeof M.inlabel[0], "%s", l1); if (l2) snprintf(M.inlabel[1], sizeof M.inlabel[1], "%s", l2);
	M.insecret = secret; snprintf(M.okl, sizeof M.okl, "%s", ok); snprintf(M.cancell, sizeof M.cancell, "%s", _("取消")); M.ok = fn;
	focus_id = 9100;
}
static const char *tail_text(const char *s, size_t n)
{
	size_t l = strlen(s);
	return l > n ? s + l - n : s;
}
static void draw_modal(cairo_t *cr)
{
	if (!modal) return;
	box(cr, 0, 0, W_, H_, 0, 0x000000, 0.45);
	int mono = M.mono[0] != 0;
	double mw = fmin(660, W_ - 60), pad = 26;
	double bh = para(cr, 0, 0, mw - 2 * pad, 13.5, P.text, 20, M.body, 0);
	double mh = 76 + bh + (mono ? 190 : 0) + (M.has_check ? 48 : 0) + (M.kind == M_INPUT ? 60 * M.nin : 0) + 70;
	if (M.kind == M_QR) mh = 520;
	if (mh > H_ - 40) mh = H_ - 40;
	double mx = (W_ - mw) / 2, my = (H_ - mh) / 2;
	card(cr, mx, my, mw, mh);
	/* 讓對話窗下層的點擊不穿透 */
	int saved = modal_open; modal_open = 0;
	double y = my + 28;
	txte(cr, mx + pad, y, mw - 2 * pad, 16, 1, M.danger ? P.bad : P.text, M.title);
	y += 24;
	if (M.kind == M_QR) {
		if (M.qr) {
			int n = M.qr_n; double cell = fmin(8.0, 340.0 / n), qs = cell * n;
			box(cr, mx + (mw - qs) / 2 - 12, y, qs + 24, qs + 24, 8, 0xffffff, 1);
			for (int r = 0; r < n; r++) for (int c = 0; c < n; c++) if (M.qr[r * n + c]) { fillc(cr, 0x000000, 1); cairo_rectangle(cr, mx + (mw - qs) / 2 + c * cell, y + 12 + r * cell, cell + 0.3, cell + 0.3); cairo_fill(cr); }
			y += qs + 36;
		}
		long left = (long)(M.qr_until - time(NULL));
		box(cr, mx + pad, y, mw - 2 * pad, 56, 8, M.qr_url ? P.info : P.warn, 0.16);
		para(cr, mx + pad + 12, y + 6, mw - 2 * pad - 24, 12.5, P.text, 18, M.qr_url ? _("用手機掃描這個 QR 碼，會開啟登入頁面。") : _("警告：這個 QR 碼包含你的私鑰，任何人掃到就等於拿到你的 VPN 帳號。請只在沒有別人看得到的地方使用。"), 1);
		y += 66;
		char b[120]; snprintf(b, sizeof b, _("%ld 秒後自動隱藏"), left < 0 ? 0 : left);
		txt(cr, mx + pad, y + 8, 12.5, 0, P.dim, b);
		if (button(cr, mx + mw - pad - 90, my + mh - 56, 90, 34, _("關閉"), B_PRIMARY)) modal_close();
		modal_open = saved;
		return;
	}
	double bhh = para(cr, mx + pad, y, mw - 2 * pad, 13.5, P.text, 20, M.body, 1);
	y += bhh + 10;
	if (mono) {
		double h = 170;
		box(cr, mx + pad, y, mw - 2 * pad, h, 8, P.dark ? 0x14161a : 0xf0f2f6, 1);
		cairo_save(cr); cairo_rectangle(cr, mx + pad, y, mw - 2 * pad, h); cairo_clip(cr);
		para(cr, mx + pad + 10, y + 8, mw - 2 * pad - 20, 11.5, P.text, 16, M.mono, 1);
		cairo_restore(cr);
		y += h + 12;
	}
	if (M.kind == M_INPUT) {
		for (int i = 0; i < M.nin; i++) {
			txt(cr, mx + pad, y + 8, 12.5, 0, P.dim, M.inlabel[i]);
			input_secret = M.insecret;
			input(cr, mx + pad, y + 20, mw - 2 * pad, 32, M.inbuf[i], sizeof M.inbuf[i], 9100 + i, "", 0);
			input_secret = 0;
			y += 60;
		}
	}
	if (M.has_check) { checkbox(cr, mx + pad, y + 14, M.check_label, &M.check, mw - 2 * pad); y += 44; }
	double by = my + mh - 56;
	if (M.kind == M_RESULT) {
		if (button(cr, mx + mw - pad - 90, by, 90, 34, M.okl, B_PRIMARY)) modal_close();
	} else {
		double okw = fmax(100, btn_w(cr, M.okl));
		int blocked = (M.has_check && !M.check) || (M.kind == M_INPUT && !M.inbuf[0][0]);
		if (blocked) { box(cr, mx + mw - pad - okw, by, okw, 34, 8, P.line, 1); txtc(cr, mx + mw - pad - okw / 2, by + 17, 13, 1, P.dim, M.okl); }
		else if (button(cr, mx + mw - pad - okw, by, okw, 34, M.okl, M.danger ? B_DANGER : B_PRIMARY)) { void (*f)(void) = M.ok; if (f) f(); if (modal == M_CONFIRM || modal == M_INPUT) { if (M.ok == f) modal_close(); } }
		if (button(cr, mx + mw - pad - okw - 12 - 90, by, 90, 34, M.cancell, B_NORMAL)) modal_close();
	}
	if (U->key == XK_Escape) modal_close();
	modal_open = saved;
}

#include "gui-install.h"
#include "gui-wiz.h"
#include "gui-pages.h"
#include "gui-ts.h"

/* ---------------------------------------------------------------- 側欄、主迴圈 */
static void goto_page(int p) { page = p; reload_start(); }
static void draw_side(cairo_t *cr)
{
	box(cr, 0, 0, SIDE_W, H_, 0, P.side, 1);
	fillc(cr, P.line, 1); cairo_rectangle(cr, SIDE_W - 1, 0, 1, H_); cairo_fill(cr);
	cairo_surface_t *ic = vp_app_icon(34);
	cairo_set_source_surface(cr, ic, 16, 16); cairo_paint(cr); cairo_surface_destroy(ic);
	txte(cr, 58, 28, SIDE_W - 66, 15, 1, P.text, "VPN");
	txte(cr, 58, 46, SIDE_W - 66, 11, 0, P.dim, _("伺服器精靈"));
	for (int i = 0; i < PG_N; i++) {
		double y = 72 + i * 38 + (i == PG_SET ? 8 : 0);
		int sel = page == i && !wiz_open, hv = hov(10, y, SIDE_W - 20, 36);
		if (sel) box(cr, 10, y, SIDE_W - 20, 36, 9, P.accent, 1); else if (hv) box(cr, 10, y, SIDE_W - 20, 36, 9, P.hover, 1);
		glyph(cr, i, 30, y + 18, 8, sel ? 0xffffff : P.dim);
		txte(cr, 48, y + 18, SIDE_W - 66, 13.5, sel, sel ? 0xffffff : P.text, _(pg_names[i]));
		if (clk(10, y, SIDE_W - 20, 36)) { if (wiz_open) wiz_close(); goto_page(i); pm_ui_redraw(U); }
	}
	double by = H_ - 76;
	box(cr, 14, by, SIDE_W - 28, 60, 10, P.card, 1);
	badge(cr, !have_data ? S_OFF : S.level == VP_OK ? S_OK : S.level == VP_WARN ? S_WARN : S.level == VP_BAD ? S_BAD : S_OFF, 30, by + 20, 6);
	txte(cr, 44, by + 20, SIDE_W - 66, 11.5, 1, P.text, J.running ? _("工作進行中…") : _("不常駐、不自己連網"));
	txte(cr, 24, by + 42, SIDE_W - 48, 11, 0, P.dim, _("只在需要時才執行"));
}
static void build(PmUI *u)
{
	U = u;
	pal_set(pm_dark);
	cairo_t *cr = u->cr;
	W_ = u->w; H_ = u->h; mx_ = u->mx; my_ = u->my;
	now_ = getenv("POMELO_VPN_NOW") ? (time_t)atoll(getenv("POMELO_VPN_NOW")) : time(NULL);
	wheel_ = pm_ui_wheel_steps; pm_ui_wheel_steps = 0;
	pulse_phase = (int)(time(NULL) & 3);
	pm_font(cr, 13, 0);
	fillc(cr, P.bg, 1); cairo_paint(cr);
	if (frames == 0 && getenv("POMELO_VPN_DEBUG")) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); fprintf(stderr, "first-frame %ld ms\n", (t.tv_sec - t_start.tv_sec) * 1000 + (t.tv_nsec - t_start.tv_nsec) / 1000000); }
	if (frames == 1) reload_start();
	frames++;
	rc_flag = pm_ui_rclick_at(u, &rc_x, &rc_y);
	modal_open = modal != M_NONE;
	draw_side(cr);
	double cx = SIDE_W, cw = W_ - SIDE_W;
	cairo_save(cr); cairo_rectangle(cr, cx, 0, cw, H_); cairo_clip(cr);
	if (frames <= 1) txt(cr, cx + 32, 48, 14, 0, P.dim, _("載入中…"));
	else {
		int st = wiz_open ? 9 : page;
		if (inside(cx, 0, cw, H_) && !modal_open) { scroll_[st] += wheel_ * 56; if (scroll_[st] < 0) scroll_[st] = 0; }
		double off = scroll_[st], ph = 0;
		cairo_save(cr); cairo_translate(cr, 0, -off); my_ += (int)off; rc_y += (int)off;
		if (wiz_open) ph = page_wizard(cr, cx, cw);
		else switch (page) {
		case PG_OVERVIEW: ph = page_overview(cr, cx, cw); break;
		case PG_OVPN: ph = page_ovpn(cr, cx, cw); break;
		case PG_TS: ph = page_ts(cr, cx, cw); break;
		case PG_INSTALL: ph = page_install(cr, cx, cw); break;
		case PG_SET: ph = page_set(cr, cx, cw); break;
		}
		cairo_restore(cr); my_ -= (int)off; rc_y -= (int)off;
		double maxs = ph - H_ + 24;
		if (maxs < 0) maxs = 0;
		if (scroll_[st] > maxs) scroll_[st] = maxs;
	}
	cairo_restore(cr);
	if (J.running) {   /* 工作進度條 */
		double bw = fmin(520, cw - 64), bx = cx + (cw - bw) / 2, byy = H_ - 64;
		box(cr, bx, byy, bw, 44, 12, P.dark ? 0x2b2f38 : 0x2b2f38, 0.97);
		double ph_ = fmod((double)(pm_now_ms() % 1200) / 1200.0, 1.0);
		box(cr, bx + 16, byy + 33, bw - 32, 4, 2, 0xffffff, 0.2);
		box(cr, bx + 16 + (bw - 32 - 120) * fabs(sin(ph_ * M_PI)), byy + 33, 120, 4, 2, P.accent, 1);
		txte(cr, bx + 16, byy + 16, bw - 32, 13, 0, 0xffffff, J.label);
	} else if (toast_msg[0] && time(NULL) < toast_until) {
		pm_font(cr, 13, 0);
		double tw = pm_textw(cr, toast_msg) + 32, tx = SIDE_W + (W_ - SIDE_W - tw) / 2, ty = H_ - 58;
		box(cr, tx, ty, tw, 36, 18, 0x2b2f38, 0.96);
		txt(cr, tx + 16, ty + 18, 13, 0, 0xffffff, toast_msg);
	}
	draw_modal(cr);
	modal_open = modal != M_NONE;
}
static void tick(PmUI *u)
{
	if (toast_msg[0] && time(NULL) >= toast_until) { toast_msg[0] = 0; pm_ui_redraw(u); }
	if (loading && __atomic_load_n(&load_done, __ATOMIC_ACQUIRE)) {
		pthread_join(load_th, NULL);
		loading = 0;
		S = *NEWD; free(NEWD); NEWD = NULL; have_data = 1;
		state_loaded();
		pm_ui_redraw(u);
	}
	if (J.running) { job_poll(); pm_ui_redraw(u); pm_ui_tick_ms(120); return; }
	if (job_poll()) { pm_ui_redraw(u); }
	if (modal == M_QR && time(NULL) >= M.qr_until) { modal_close(); pm_ui_redraw(u); }
	if (modal == M_QR) { pm_ui_redraw(u); pm_ui_tick_ms(1000); return; }
	if (loading) { pm_ui_redraw(u); pm_ui_tick_ms(150); return; }
	/* 閒置：視窗開著時每 10 秒讀一次狀態（視窗隱藏就是 0） */
	if (!wiz_open && modal == M_NONE && (long)time(NULL) - last_load_t > 10) reload_start();
	pm_ui_tick_ms(frames > 2 ? 5000 : 200);
}
int vp_gui_main(int argc, char **argv)
{
	clock_gettime(CLOCK_MONOTONIC, &t_start);
	setlocale(LC_ALL, "");
	int setup = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--page") && i + 1 < argc) { const char *p = argv[i + 1]; page = !strcmp(p, "openvpn") ? PG_OVPN : !strcmp(p, "tailscale") ? PG_TS : !strcmp(p, "install") ? PG_INSTALL : !strcmp(p, "settings") ? PG_SET : PG_OVERVIEW; }
		else if (!strcmp(argv[i], "--setup")) setup = 1;
		else if (!strcmp(argv[i], "--wizard-step") && i + 1 < argc) { setup = 2; wiz_step = atoi(argv[i + 1]); }
		else if (!strcmp(argv[i], "--sub") && i + 1 < argc) { ovpn_sub = atoi(argv[i + 1]); ts_sub = ovpn_sub; }
	}
	if (setup) wiz_open_new(setup == 2);
	pm_ui_native = 1;
	return pm_ui_run(_("VPN"), "pomelo-vpn", 1180, 800, build, tick, 200, vp_app_icon);
}
