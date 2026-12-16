/* SPDX-License-Identifier: GPL-3.0-or-later */
/* main.c — pomelo-screensaver：螢幕保護程式（啟動才存在、結束就消失；沒有常駐行程、沒有輪詢）
 *
 *   pomelo-screensaver [--preview] [--kind 名稱] [--settings] [--list] [--lock-now] [--auto] [--help]
 *
 * 由 pomelo-power 在閒置到時間時用 --auto 啟動（--auto 會先檢查：有沒有啟用、電池、全螢幕視窗、有沒有在播影音）。
 * 信號：SIGTERM／SIGINT／SIGHUP＝直接結束；SIGUSR1＝交給鎖定畫面（pomelo-power 的鎖定時間到了）。
 *
 * 喚醒：任何鍵盤、按鈕、滾輪，或滑鼠移動超過容許量（saver.jitter 像素）。需要密碼時（saver.require_password）
 * 先啟動 pomelo-lock、等它蓋好，才放掉保護畫面，桌面不會閃現。程式萬一當掉，也會先去啟動 pomelo-lock。
 */
#define _GNU_SOURCE
#include "saver.h"
#include "backend.h"
#include <pomelo.h>
#include <pomelo-wl.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int ui_main(int argc, char **argv);   /* ui.c */

#define MAXO 8
static SvConf cf;
static const SvKind *kind, *want_kind;
static void *inst[MAXO];
static double next_due[MAXO];          /* 毫秒（CLOCK_MONOTONIC）；< 0 = 不需要再畫 */
static int need_lock_on_exit;
static const char *log_path;

static double mono_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6; }

static void dbg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void dbg(const char *fmt, ...)
{
	if (!log_path) return;
	FILE *f = fopen(log_path, "a");
	if (!f) return;
	fprintf(f, "%.3f ", mono_ms());
	va_list ap;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fclose(f);
}

static void usage(void)
{
	puts(_("用法：pomelo-screensaver [選項]\n"
	       "  --preview        預覽目前選的螢幕保護程式（按任意鍵離開）\n"
	       "  --kind 名稱      指定種類（搭配 --preview；名稱見 --list）\n"
	       "  --settings       開啟設定視窗\n"
	       "  --list           列出所有種類\n"
	       "  --lock-now       立刻啟動螢幕保護程式；離開時要輸入密碼（先蓋住畫面、再鎖定，桌面不會露出來）\n"
	       "  --help           顯示這段說明\n"
	       "平常由 pomelo-power 在閒置時自動啟動（內部用 --auto）。"));
}

/* ---- 單一執行個體 ---- */
static char pidfile[512];
static int take_pidfile(void)
{
	const char *rt = getenv("XDG_RUNTIME_DIR");
	snprintf(pidfile, sizeof pidfile, "%s/pomelo-screensaver.pid", rt && *rt ? rt : "/tmp");
	FILE *f = fopen(pidfile, "r");
	if (f) {
		long pid = 0;
		if (fscanf(f, "%ld", &pid) != 1) pid = 0;
		fclose(f);
		if (pid > 1 && pid != getpid() && kill((pid_t)pid, 0) == 0) {
			char p[64], comm[64] = "";
			snprintf(p, sizeof p, "/proc/%ld/comm", pid);
			FILE *c = fopen(p, "r");
			if (c) { if (!fgets(comm, sizeof comm, c)) comm[0] = 0; fclose(c); }
			if (!strncmp(comm, "pomelo-screensa", 15)) return 0;   /* 已經在跑 */
		}
	}
	if ((f = fopen(pidfile, "w"))) { fprintf(f, "%ld\n", (long)getpid()); fclose(f); }
	return 1;
}

/* ---- 鎖定 ---- */
static int xerr(Display *d, XErrorEvent *e) { (void)d; (void)e; return 0; }   /* 這裡的 X 連線只讀一兩個屬性，錯誤一律忽略 */

static int locked_now(void)
{
	if (!dpy) return 0;
	Atom a = XInternAtom(dpy, "_POMELO_LOCKED", False), type;
	int fmt;
	unsigned long n = 0, extra;
	unsigned char *p = NULL;
	int r = XGetWindowProperty(dpy, DefaultRootWindow(dpy), a, 0, 1, False, XA_CARDINAL, &type, &fmt, &n, &extra, &p) == Success && n;
	if (p) XFree(p);
	return r;
}

static void spawn_lock(void)
{
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		signal(SIGCHLD, SIG_DFL);
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		execlp("pomelo-lock", "pomelo-lock", (char *)NULL);
		_exit(127);
	}
}

/* 交給鎖定畫面：先鎖、等它蓋好，才放掉保護畫面。最多等 3 秒 */
static void handoff_lock(void)
{
	dbg("handoff");
	if (!getenv("SV_NO_LOCK")) {   /* 測試用：不真的啟動鎖定，改只記錄 */
		be_release_grabs();   /* X11：鎖定畫面要自己抓鍵盤 */
		if (!dpy && getenv("DISPLAY")) { dpy = XOpenDisplay(NULL); XSetErrorHandler(xerr); }   /* 看 _POMELO_LOCKED（Wayland 的 compositor 也寫在 XWayland 根視窗） */
		if (!locked_now()) {
			spawn_lock();
			int ok = 0;
			if (dpy) { for (int i = 0; i < 120 && !(ok = locked_now()); i++) usleep(25000); }
			else usleep(700000);
			if (ok) usleep(60000);   /* 鎖定畫面第一張畫好 */
		}
	}
	dbg("handoff-done");
}

static void crash(int sig)
{
	/* 當掉：保護畫面沒了、桌面會露出來——需要鎖定的話先去鎖 */
	if (need_lock_on_exit && !getenv("SV_NO_LOCK")) {
		pid_t p = fork();
		if (p == 0) { execlp("pomelo-lock", "pomelo-lock", (char *)NULL); _exit(127); }
		usleep(300000);
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

/* ---- 全螢幕視窗偵測 ---- */
static int fullscreen_active(void)
{
	const char *f = getenv("SV_FAKE_FULLSCREEN");
	if (f) return atoi(f) != 0;
	if (getenv("WAYLAND_DISPLAY") && pmwl_connect() && pmwl_toplevels_start()) {
		PmwToplevel tl[64];
		int n = pmwl_toplevels(tl, 64);
		for (int i = 0; i < n; i++) if (tl[i].fullscreen && !tl[i].minimized) return 1;
		return 0;
	}
	if (!dpy && getenv("DISPLAY")) { dpy = XOpenDisplay(NULL); XSetErrorHandler(xerr); }
	if (!dpy) return 0;
	Atom act = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False), st = XInternAtom(dpy, "_NET_WM_STATE", False),
	     fs = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False), type;
	int fmt;
	unsigned long n = 0, extra;
	unsigned char *p = NULL;
	int r = 0;
	if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), act, 0, 1, False, XA_WINDOW, &type, &fmt, &n, &extra, &p) == Success && n && p) {
		Window w = *(Window *)p;
		XFree(p); p = NULL;
		Atom states[32];
		int k = w ? pm_getatoms(w, st, states, 32) : 0;
		for (int i = 0; i < k; i++) if (states[i] == fs) r = 1;
	} else if (p) XFree(p);
	return r;
}

/* ---- 畫面 ---- */
static int out_w[MAXO], out_h[MAXO], nout;
static double t0;
static int hint_mode;

static void free_inst(void) { for (int i = 0; i < MAXO; i++) if (inst[i]) { kind->destroy(inst[i]); inst[i] = NULL; } }

static int make_inst(const SvKind *k, unsigned seed)
{
	kind = k;
	nout = be_count();
	for (int i = 0; i < nout; i++) {
		be_size(i, &out_w[i], &out_h[i]);
		inst[i] = k->create(&cf, out_w[i], out_h[i], seed + (unsigned)i * 7919u);
		next_due[i] = 0;
	}
	return nout;
}

static void draw_hint(cairo_t *cr, int w, int h, double t)
{
	if (t > 4) return;
	double a = t < 3 ? 1 : 4 - t;
	const char *s = _("按任意鍵或移動滑鼠離開預覽");
	double sz = MAX(15.0, h / 48.0);
	pm_font(cr, sz, 0);
	cairo_text_extents_t e;
	cairo_text_extents(cr, s, &e);
	double bw = e.x_advance + sz * 2.4, bh = sz * 2.2, x = (w - bw) / 2, y = h - bh - h * 0.05;
	pm_rrect(cr, x, y, bw, bh, bh / 2, bh / 2);
	cairo_set_source_rgba(cr, 0, 0, 0, 0.62 * a);
	cairo_fill(cr);
	cairo_set_source_rgba(cr, 1, 1, 1, 0.92 * a);
	cairo_move_to(cr, x + sz * 1.2, y + bh / 2 + sz * 0.35);
	cairo_show_text(cr, s);
}

static void paint(int i)
{
	int w, h;
	cairo_t *cr = be_begin(i, &w, &h);
	if (!cr) return;
	double t = (mono_ms() - t0) / 1000.0;
	int d = kind->draw(inst[i], cr, w, h, t);
	if (hint_mode) draw_hint(cr, w, h, t);
	be_end(i, cr);
	int fps = kind->fps > 0 ? kind->fps : 1;
	if (cf.fps_save && fps > 10) fps = 10;
	double now = mono_ms();
	if (d < 0) next_due[i] = -1;
	else {
		double ms = d > 0 ? d : 1000.0 / fps;
		if (cf.fps_save && ms < 100) ms = 100;
		if (ms < 33) ms = 33;
		next_due[i] = now + ms;
	}
	if (hint_mode && t < 4.1) {   /* 提示淡出前要持續重畫，之後再畫一次把它擦掉 */
		double hd = now + (t < 3 ? (3 - t) * 1000 : 100);
		if (t < 3) hd = now + MIN((3 - t) * 1000, 400);
		if (next_due[i] < 0 || next_due[i] > hd) next_due[i] = hd;
	}
}

static void use_kind(const SvKind *k)
{
	free_inst();
	make_inst(k, (unsigned)(time(NULL) * 2654435761u));
	for (int i = 0; i < nout; i++) paint(i);
}

static int run(int preview, const char *kind_arg, int lock_now, int autostart)
{
	setlocale(LC_ALL, "");
	log_path = getenv("SV_LOG");
	int native = be_choose();
	if (!native && !dpy) { fputs(_("pomelo-screensaver: 無法連上 X 或 Wayland 顯示\n"), stderr); return 1; }
	pm_conf_load();
	sv_conf_load(&cf, pm_conf_get);
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), 13, 1, "Yaru");
	int bat = sv_on_battery();

	if (!preview && !lock_now) {
		if (!cf.enable || cf.after <= 0) { if (autostart) return 0; }
	}
	if (lock_now && !cf.enable) { execlp("pomelo-lock", "pomelo-lock", (char *)NULL); return 1; }   /* 保護程式關閉：直接鎖定 */
	if (autostart) {
		if (cf.battery == SV_BAT_SKIP && bat) { dbg("skip battery"); return 0; }
		if (cf.skip_playing && (fullscreen_active() || sv_media_playing())) { dbg("skip playing"); return 0; }
	}
	if (!take_pidfile()) return 0;

	int need_lock = lock_now || (!preview && cf.require_pw == SV_PW_YES);
	need_lock_on_exit = need_lock;
	/* 種類：--kind > 設定；隨機 > 每次挑；電池且設成降級 → 純黑 */
	const char *id = kind_arg ? kind_arg : cf.kind;
	if (!strcmp(id, "random")) id = sv_pick_random(cf.random_set, (unsigned)(time(NULL) * 2654435761u >> 7) % 1000000u);
	const SvKind *k = sv_kind_find(id);
	if (!k) k = sv_kind_find("clock");
	want_kind = k;
	if (!preview && cf.battery == SV_BAT_BLACK && bat) k = sv_kind_find("black");

	be_block_signals();
	struct sigaction sa = { .sa_handler = crash };
	sigaction(SIGSEGV, &sa, NULL); sigaction(SIGABRT, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGFPE, &sa, NULL);
	signal(SIGCHLD, SIG_IGN);
	hint_mode = preview;
	if (!be_open(native)) { fputs(_("pomelo-screensaver: 無法建立全螢幕視窗\n"), stderr); unlink(pidfile); return 1; }
	dbg("start kind=%s outputs=%d native=%d", k->id, be_count(), be_native());
	t0 = mono_ms();
	use_kind(k);

	double start = mono_ms(), next_bat = start + 15000;
	int base_x[MAXO], base_y[MAXO], have_base[MAXO] = { 0 };
	int rc = 0, handoff = 0;
	if (!preview && cf.battery == SV_BAT_NORMAL) next_bat = -1;
	for (;;) {
		double now = mono_ms(), due = -1;
		for (int i = 0; i < nout; i++) if (next_due[i] >= 0 && (due < 0 || next_due[i] < due)) due = next_due[i];
		if (next_bat >= 0 && (due < 0 || next_bat < due)) due = next_bat;
		int to = due < 0 ? -1 : (int)MAX(0.0, due - now);
		BeEvent ev;
		if (be_wait(&ev, to)) {
			int grace = mono_ms() - start < 350;   /* 剛啟動：按鈕放開、滑鼠位置初始化的事件不算 */
			if (ev.type == BE_SIGNAL) {
				dbg("signal %d", ev.sig);
				if (ev.sig == SIGUSR1) handoff = 1;
				break;
			}
			if (ev.type == BE_ACTIVITY && !grace) { dbg("wake key/button"); handoff = need_lock; break; }
			if (ev.type == BE_MOTION && ev.out < MAXO) {
				int o = ev.out;
				dbg("motion out=%d sig=%d x=%d y=%d grace=%d", o, ev.sig, ev.x, ev.y, grace);
				/* 游標進入視窗（sig = 1）：Wayland 要等到第一次移動才送「進入」，所以第一個位置只能當基準點
				 * （容許量是 0 時直接算移動）；之後每次移動量都跟基準點比，超過容許量才喚醒 */
				if (!have_base[o]) {
					base_x[o] = ev.x; base_y[o] = ev.y; have_base[o] = 1;
					if (!grace && cf.jitter == 0) { dbg("wake motion (enter)"); handoff = need_lock; break; }
				} else if (!grace) {
					double d = hypot(ev.x - base_x[o], ev.y - base_y[o]);
					if (d > cf.jitter) { dbg("wake motion %.0f", d); handoff = need_lock; break; }
				}
			}
			if (ev.type == BE_EXPOSE && ev.out < nout) paint(ev.out);
			if (ev.type == BE_OUTPUTS) {   /* 螢幕插拔：全部重開 */
				free_inst();
				be_close();
				if (!be_open(native)) { rc = 1; break; }
				memset(have_base, 0, sizeof have_base);
				use_kind(kind);
			}
			continue;
		}
		now = mono_ms();
		for (int i = 0; i < nout; i++) if (next_due[i] >= 0 && next_due[i] <= now + 1) paint(i);
		if (next_bat >= 0 && now >= next_bat) {   /* 接上／拔掉電源 */
			next_bat = now + 15000;
			int b = sv_on_battery();
			if (b != bat) {
				bat = b;
				dbg("battery %d", b);
				if (cf.battery == SV_BAT_SKIP && b) break;
				if (cf.battery == SV_BAT_BLACK) use_kind(b ? sv_kind_find("black") : want_kind);
			}
		}
	}
	if (handoff) handoff_lock();
	free_inst();
	be_close();
	dbg("exit");
	unlink(pidfile);
	return rc;
}

int main(int argc, char **argv)
{
	int preview = 0, lock_now = 0, autostart = 0, settings = 0;
	const char *kind_arg = NULL;
	setlocale(LC_ALL, "");
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(); return 0; }
		else if (!strcmp(argv[i], "--list")) {
			for (int k = 0; sv_kinds[k]; k++) printf("%s\t%s\n", sv_kinds[k]->id, _(sv_kinds[k]->name));
			printf("random\t%s\n", _("隨機"));
			return 0;
		}
		else if (!strcmp(argv[i], "--preview")) preview = 1;
		else if (!strcmp(argv[i], "--kind") && i + 1 < argc) kind_arg = argv[++i];
		else if (!strcmp(argv[i], "--lock-now")) lock_now = 1;
		else if (!strcmp(argv[i], "--auto")) autostart = 1;
		else if (!strcmp(argv[i], "--settings")) settings = 1;
		else if (!strcmp(argv[i], "--icon") && i + 1 < argc) return ui_main(argc, argv);
		else { fprintf(stderr, _("pomelo-screensaver: 不認得的選項「%s」（--help 看說明）\n"), argv[i]); return 2; }
	}
	if (kind_arg && strcmp(kind_arg, "random") && !sv_kind_find(kind_arg)) {
		fprintf(stderr, _("pomelo-screensaver: 沒有「%s」這種螢幕保護程式（--list 看清單）\n"), kind_arg);
		return 2;
	}
	if (settings) return ui_main(argc, argv);
	return run(preview, kind_arg, lock_now, autostart);
}
