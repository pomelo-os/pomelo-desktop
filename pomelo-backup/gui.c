/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui.c — Pomelo 備份的視窗（全部自繪；用 libpomelo 的 pm_ui_run，X11 與原生 Wayland 都能跑）
 *
 * 設計原則「一眼看懂」：頂端一條橫幅先給結論（綠／橘／紅／灰＋一句白話），下面是數字卡、備份計畫清單、電腦上其他的備份跡象；
 * 建議放在發現的下方（標題、為什麼重要、建議做法、按鈕）。設定精靈一頁一件事。色彩語意與主機醫生、網路探索一致。
 *
 * 備份本身由 systemd 使用者服務（或沒有 systemd 時由獨立的 pomelo-backup --run 程序）執行；這個視窗只是「看」與「下指令」，
 * 關掉視窗不影響進行中的備份，重開可以重新接上進度（讀 ~/.cache/pomelo/backup/progress-<計畫>.json）。
 * 效能：開啟時只畫外框，資料在背景執行緒載入；閒置時每 30 秒才醒一次（有備份在跑或載入中才加快）。 */
#define _GNU_SOURCE
#include <pomelo.h>
#include "bk.h"
#include <dirent.h>
#include <grp.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#include "gui-kit.h"

enum { T_HOME, T_RESTORE, T_LOG, T_SET, T_N };
static const char *const tab_names[T_N] = { N_("備份"), N_("還原"), N_("紀錄"), N_("設定") };
static int tab = T_HOME;
static int frames;
static time_t now_;
static struct timespec t_start;
#define SIDE_W 188
static double scroll_[T_N];
static int rc_x, rc_y, rc_flag;
static char toast_msg[240];
static time_t toast_until;
static void toast(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void toast(const char *fmt, ...)
{
	va_list ap; va_start(ap, fmt); vsnprintf(toast_msg, sizeof toast_msg, fmt, ap); va_end(ap);
	toast_until = time(NULL) + 4;
}
static int rc_in(double x, double y, double w, double h) { return rc_flag && rc_x >= x && rc_x < x + w && rc_y >= y && rc_y < y + h && rc_y >= clip_top_ && rc_y < clip_bot_; }

/* ---------------------------------------------------------------- 小工具 */
static const char *fmt_ago(time_t t)
{
	static char b[4][64]; static int k;
	char *o = b[k++ & 3];
	bk_fmt_ago(t, now_, o, 64);
	return o;
}
static const char *fmt_bytes(unsigned long long v)
{
	static char b[4][32]; static int k;
	char *o = b[k++ & 3];
	bk_fmt_bytes(v, o, 32);
	return o;
}
static const char *fmt_when(time_t t)
{
	static char b[4][64]; static int k;
	char *o = b[k++ & 3];
	if (!t) { snprintf(o, 64, "—"); return o; }
	struct tm tm; localtime_r(&t, &tm);
	long d = bk_civil_day(t) - bk_civil_day(now_);
	char hm[16]; strftime(hm, sizeof hm, "%H:%M", &tm);
	if (d == 0) snprintf(o, 64, "%s %s", _("今天"), hm);
	else if (d == 1) snprintf(o, 64, "%s %s", _("明天"), hm);
	else if (d == -1) snprintf(o, 64, "%s %s", _("昨天"), hm);
	else strftime(o, 64, "%Y-%m-%d %H:%M", &tm);
	return o;
}
static const char *fmt_eta(long s)
{
	static char b[32];
	if (s <= 0) snprintf(b, sizeof b, "—");
	else if (s < 90) snprintf(b, sizeof b, _("%ld 秒"), s);
	else if (s < 5400) snprintf(b, sizeof b, _("%ld 分鐘"), s / 60);
	else snprintf(b, sizeof b, _("%ld 小時"), s / 3600);
	return b;
}
static const char *wd_name(int w)
{
	switch (w) { case 1: return _("週一"); case 2: return _("週二"); case 3: return _("週三"); case 4: return _("週四"); case 5: return _("週五"); case 6: return _("週六"); }
	return _("週日");
}
static void open_dir(const char *p)
{
	char *q = bk_esc_arg(p), cmd[BK_PATH * 2];
	snprintf(cmd, sizeof cmd, "pomelo-files %s", q);
	free(q);
	pm_spawn(cmd);
}
static void spawn_argv(const char *const *argv)
{
	pid_t p = fork();
	if (p == 0) {
		if (pm_dpy) close(ConnectionNumber(pm_dpy));
		setsid();
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
}
static const char *self_path(void)
{
	static char s[400];
	if (!s[0]) { ssize_t n = readlink("/proc/self/exe", s, sizeof s - 1); if (n > 0) s[n] = 0; else snprintf(s, sizeof s, "pomelo-backup"); }
	return s;
}
static void start_backup(const char *id)
{
	pm_ui_tick_ms(300);
	/* systemd 使用者服務優先（關掉視窗也會繼續跑）；沒有就用獨立程序 */
	char unit[96];
	snprintf(unit, sizeof unit, "pomelo-backup@%s.service", id);
	if (bk_have_systemd_user()) {
		const char *a[] = { "systemctl", "--user", "start", "--no-block", unit, NULL };
		if (bk_run_quiet(a) == 0) return;
	}
	const char *a[] = { self_path(), "--run", id, NULL };
	spawn_argv(a);
}
static int proc_is_ours(long pid)
{
	char f[64]; snprintf(f, sizeof f, "/proc/%ld/cmdline", pid);
	char *t = bk_read_file(f, 4096, NULL);
	int r = t && strstr(t, "pomelo-backup");
	free(t);
	return r;
}
static void cancel_backup(const char *id)
{
	char st[24], cur[300]; long f, t, pid, eta; unsigned long long b; double sp;
	if (bk_progress_read(id, st, sizeof st, &f, &t, &b, &sp, &eta, cur, sizeof cur, &pid) == 0 && pid > 1 && proc_is_ours(pid)) kill((pid_t)pid, SIGTERM);
}

/* ---------------------------------------------------------------- 圖示 */
cairo_surface_t *bk_app_icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	double k = size / 64.0;
	cairo_scale(cr, k, k);
	pm_rrect(cr, 2, 2, 60, 60, 14, 14);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, 64);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.30, 0.78, 0.55);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.10, 0.52, 0.38);
	cairo_set_source(cr, g); cairo_fill(cr); cairo_pattern_destroy(g);
	/* 硬碟（三層） */
	cairo_set_source_rgb(cr, 1, 1, 1);
	for (int i = 0; i < 3; i++) { pm_rrect(cr, 14, 38 + i * 6, 36, 5, 2, 2); cairo_fill(cr); }
	/* 回溯箭頭（時鐘轉一圈） */
	cairo_set_line_width(cr, 4); cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_new_sub_path(cr); cairo_arc(cr, 32, 24, 11, M_PI * 0.15, M_PI * 1.65); cairo_stroke(cr);
	cairo_move_to(cr, 40.5, 15.5); cairo_line_to(cr, 45, 22); cairo_line_to(cr, 37, 23.5); cairo_close_path(cr); cairo_fill(cr);
	cairo_set_line_width(cr, 2.6);
	cairo_move_to(cr, 32, 24); cairo_line_to(cr, 32, 18); cairo_move_to(cr, 32, 24); cairo_line_to(cr, 36.5, 26.5); cairo_stroke(cr);
	cairo_destroy(cr);
	return s;
}
int bk_gui_icon(const char *path) { return pm_ui_write_icon(bk_app_icon, path); }
static void glyph(cairo_t *cr, int i, double cx, double cy, double r, unsigned col)
{
	cairo_new_path(cr); fillc(cr, col, 1); cairo_set_line_width(cr, 1.9); cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	switch (i) {
	case T_HOME: for (int k = 0; k < 3; k++) { pm_rrect(cr, cx - r, cy - r + k * r * 0.72, r * 2, r * 0.55, 2, 2); cairo_fill(cr); } break;
	case T_RESTORE: cairo_new_sub_path(cr); cairo_arc(cr, cx, cy, r * 0.85, M_PI * 0.2, M_PI * 1.75); cairo_stroke(cr); cairo_move_to(cr, cx - r * 0.2, cy - r * 1.05); cairo_line_to(cr, cx + r * 0.55, cy - r * 0.8); cairo_line_to(cr, cx + r * 0.1, cy - r * 0.15); cairo_close_path(cr); cairo_fill(cr); break;
	case T_LOG: for (int k = 0; k < 3; k++) { cairo_move_to(cr, cx - r * 0.5, cy - r * 0.6 + k * r * 0.6); cairo_line_to(cr, cx + r * 0.9, cy - r * 0.6 + k * r * 0.6); cairo_stroke(cr); cairo_new_sub_path(cr); cairo_arc(cr, cx - r * 0.85, cy - r * 0.6 + k * r * 0.6, 1.5, 0, 7); cairo_fill(cr); } break;
	default: cairo_new_sub_path(cr); cairo_arc(cr, cx, cy, r * 0.5, 0, 7); cairo_stroke(cr); for (int k = 0; k < 8; k++) { double a = k * M_PI / 4; cairo_move_to(cr, cx + cos(a) * r * 0.75, cy + sin(a) * r * 0.75); cairo_line_to(cr, cx + cos(a) * r * 1.0, cy + sin(a) * r * 1.0); cairo_stroke(cr); } break;
	}
}
/* 小圖示：資料夾、檔案、碟 */
static void ico_folder(cairo_t *cr, double x, double yc, unsigned col) { box(cr, x, yc - 6, 7, 4, 1.5, col, 1); box(cr, x, yc - 4, 16, 11, 2.5, col, 1); }
static void ico_file(cairo_t *cr, double x, double yc, unsigned col) { box(cr, x + 2, yc - 8, 12, 15, 2, col, 0.85); box(cr, x + 4.5, yc - 3, 7, 1.4, 0.7, P.card, 1); box(cr, x + 4.5, yc + 0.5, 7, 1.4, 0.7, P.card, 1); }
static void ico_disk(cairo_t *cr, double x, double yc, unsigned col, int usb)
{
	box(cr, x, yc - 8, 22, 16, 4, col, 1);
	box(cr, x + 3, yc + 2, 10, 3, 1.5, P.card, 0.9);
	cairo_new_path(cr); fillc(cr, P.card, 0.9); cairo_arc(cr, x + 18, yc + 3.5, 1.5, 0, 7); cairo_fill(cr);
	if (usb) { box(cr, x + 6, yc - 5, 10, 2, 1, P.card, 0.6); }
}

/* ---------------------------------------------------------------- 資料（背景執行緒載入） */
typedef struct { BkPlanStatus *ps; int np; BkDet *det; int nd; BkJudge j; time_t ack; } Data;
static Data DT;
static pthread_t load_th;
static volatile int load_done, loading, have_data;
static Data *NEWD;
static int warn_days = 7;
static long last_load_t;
static void *load_main(void *a)
{
	(void)a;
	Data *d = calloc(1, sizeof *d);
	d->ps = calloc(32, sizeof *d->ps);
	d->np = bk_status_all(d->ps, 32, 0);
	d->det = calloc(128, sizeof *d->det);
	d->nd = bk_detect_with_plans(d->det, 128);
	bk_ack_read(&d->ack);
	bk_judge(d->det, d->nd, bk_now(), bk_setting_get("warn_days", 7), d->ack, &d->j);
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
static void data_free(Data *d) { free(d->ps); free(d->det); memset(d, 0, sizeof *d); }
typedef struct { char state[24], cur[300]; long files, total, eta, pid; unsigned long long bytes; double speed; int on; } Prog;
static Prog PG[32];
static int any_running;
static void poll_progress(void)
{
	any_running = 0;
	for (int i = 0; i < DT.np && i < 32; i++) {
		Prog *p = &PG[i];
		memset(p, 0, sizeof *p);
		p->on = bk_progress_read(DT.ps[i].plan.id, p->state, sizeof p->state, &p->files, &p->total, &p->bytes, &p->speed, &p->eta, p->cur, sizeof p->cur, &p->pid) == 0;
		any_running |= p->on;
	}
}

#include "gui-modal.h"
#include "gui-home.h"
#include "gui-wiz.h"
#include "gui-restore.h"

/* ---------------------------------------------------------------- 側欄、主迴圈 */
static void draw_side(cairo_t *cr)
{
	box(cr, 0, 0, SIDE_W, H_, 0, P.side, 1);
	fillc(cr, P.line, 1); cairo_rectangle(cr, SIDE_W - 1, 0, 1, H_); cairo_fill(cr);
	cairo_surface_t *ic = bk_app_icon(34);
	cairo_set_source_surface(cr, ic, 16, 16); cairo_paint(cr); cairo_surface_destroy(ic);
	txte(cr, 58, 28, SIDE_W - 66, 15, 1, P.text, _("備份"));
	txte(cr, 58, 46, SIDE_W - 66, 11, 0, P.dim, _("自動備份與還原"));
	for (int i = 0; i < T_N; i++) {
		double y = 72 + i * 38 + (i == T_SET ? 8 : 0);
		int sel = tab == i && !wiz_open, hv = hov(10, y, SIDE_W - 20, 36);
		if (sel) box(cr, 10, y, SIDE_W - 20, 36, 9, P.accent, 1); else if (hv) box(cr, 10, y, SIDE_W - 20, 36, 9, P.hover, 1);
		glyph(cr, i, 30, y + 18, 8, sel ? 0xffffff : P.dim);
		txte(cr, 48, y + 18, SIDE_W - 66, 13.5, sel, sel ? 0xffffff : P.text, _(tab_names[i]));
		if (clk(10, y, SIDE_W - 20, 36)) { if (wiz_open) wiz_close(); goto_tab(i); pm_ui_redraw(U); }
	}
	double by = H_ - 76;
	box(cr, 14, by, SIDE_W - 28, 60, 10, P.card, 1);
	int rs = any_running;
	badge(cr, rs ? S_NEW : have_data && DT.j.level == BK_LV_OK ? S_OK : have_data && DT.j.level == BK_LV_BAD ? S_BAD : S_WARN, 30, by + 20, 6);
	txte(cr, 44, by + 20, SIDE_W - 66, 11.5, 1, P.text, rs ? _("正在備份…") : bk_have_systemd_user() ? _("排程：systemd") : _("排程：手動／cron"));
	txte(cr, 24, by + 42, SIDE_W - 48, 11, 0, P.dim, _("不常駐：到時間才執行"));
}
static void build(PmUI *u)
{
	U = u;
	pal_set(pm_dark);
	cairo_t *cr = u->cr;
	W_ = u->w; H_ = u->h; mx_ = u->mx; my_ = u->my;
	now_ = bk_now();
	wheel_ = pm_ui_wheel_steps; pm_ui_wheel_steps = 0;

	pm_font(cr, 13, 0);
	fillc(cr, P.bg, 1); cairo_paint(cr);
	if (frames == 0 && getenv("POMELO_BK_DEBUG")) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); fprintf(stderr, "first-frame %ld ms\n", (t.tv_sec - t_start.tv_sec) * 1000 + (t.tv_nsec - t_start.tv_nsec) / 1000000); }
	if (frames == 1) reload_start();
	frames++;
	rc_flag = pm_ui_rclick_at(u, &rc_x, &rc_y);
	modal_open = modal != M_NONE;
	draw_side(cr);
	double cx = SIDE_W, cw = W_ - SIDE_W;
	cairo_save(cr); cairo_rectangle(cr, cx, 0, cw, H_); cairo_clip(cr);
	if (frames <= 1) txt(cr, cx + 32, 48, 14, 0, P.dim, _("載入中…"));
	else {
		int scrollable = wiz_open ? 1 : (tab == T_HOME || tab == T_SET || tab == T_LOG);
		double off = 0, ph = 0;
		int st = wiz_open ? 8 : tab;
		if (scrollable) {
			if (inside(cx, 0, cw, H_) && !modal_open) { scroll_[st % T_N] += wheel_ * 56; if (scroll_[st % T_N] < 0) scroll_[st % T_N] = 0; }
			off = scroll_[st % T_N];
			cairo_save(cr); cairo_translate(cr, 0, -off); my_ += (int)off; rc_y += (int)off;
		}
		if (wiz_open) ph = page_wizard(cr, cx, cw);
		else switch (tab) {
		case T_HOME: ph = page_home(cr, cx, cw); break;
		case T_RESTORE: page_restore(cr, cx, cw); break;
		case T_LOG: ph = page_log(cr, cx, cw); break;
		case T_SET: ph = page_set(cr, cx, cw); break;
		}
		if (scrollable) {
			cairo_restore(cr); my_ -= (int)off; rc_y -= (int)off;
			double maxs = ph - H_ + 24;
			if (maxs < 0) maxs = 0;
			if (scroll_[st % T_N] > maxs) scroll_[st % T_N] = maxs;
		}
	}
	cairo_restore(cr);
	if (toast_msg[0] && time(NULL) < toast_until) {
		pm_font(cr, 13, 0);
		double tw = pm_textw(cr, toast_msg) + 32, tx = SIDE_W + (W_ - SIDE_W - tw) / 2, ty = H_ - 58;
		box(cr, tx, ty, tw, 36, 18, P.dark ? 0x4a4e57 : 0x2b2f38, 0.96);
		txt(cr, tx + 16, ty + 18, 13, 0, 0xffffff, toast_msg);
	}
	draw_modal(cr);
	modal_open = modal != M_NONE;
}
static void tick(PmUI *u)
{
	now_ = bk_now();
	if (toast_msg[0] && time(NULL) >= toast_until) { toast_msg[0] = 0; pm_ui_redraw(u); }
	if (loading && __atomic_load_n(&load_done, __ATOMIC_ACQUIRE)) {
		pthread_join(load_th, NULL);
		loading = 0;
		data_free(&DT); DT = *NEWD; free(NEWD); NEWD = NULL; have_data = 1;
		poll_progress();
		pm_ui_redraw(u);
	}
	if (job_poll()) pm_ui_redraw(u);
	int busy = loading || tab_busy() || J.running;
	if (!busy && have_data) {
		int was = any_running;
		poll_progress();
		if (any_running || was) { if (was && !any_running) reload_start(); pm_ui_redraw(u); }
	}
	if (busy) { pm_ui_redraw(u); pm_ui_tick_ms(150); return; }
	if (any_running) { pm_ui_tick_ms(500); return; }
	/* 閒置：視窗開著時每 5 秒看一次進度檔（看有沒有別的程序（排程）開始備份）；資料每 30 秒重讀一次。視窗關掉就是 0 */
	if (!wiz_open && (long)time(NULL) - last_load_t > 30 && modal == M_NONE) reload_start();
	pm_ui_tick_ms(frames > 2 ? 5000 : 200);
}
int bk_gui_main(int argc, char **argv)
{
	clock_gettime(CLOCK_MONOTONIC, &t_start);
	setlocale(LC_ALL, "");
	const char *restore_file = NULL, *edit_id = NULL;
	int setup = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--page") && i + 1 < argc) { const char *p = argv[i + 1]; tab = !strcmp(p, "restore") ? T_RESTORE : !strcmp(p, "log") ? T_LOG : !strcmp(p, "settings") ? T_SET : T_HOME; }
		else if (!strcmp(argv[i], "--setup")) setup = 1;
		else if (!strcmp(argv[i], "--restore-file") && i + 1 < argc) restore_file = argv[i + 1];
		else if (!strcmp(argv[i], "--edit") && i + 1 < argc) edit_id = argv[i + 1];
	}
	if (restore_file && restore_file[0] == '/') { tab = T_RESTORE; restore_open_file(restore_file); }
	if (setup) wiz_open_new();
	if (edit_id) wiz_open_edit(edit_id);
	pm_ui_native = 1;
	return pm_ui_run(_("備份"), "pomelo-backup", 1180, 800, build, tick, 200, bk_app_icon);
}
