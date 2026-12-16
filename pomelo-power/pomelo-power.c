/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-power — Pomelo 電源管理
 *
 *  - 閒置一段時間後：螢幕保護程式 → 鎖定螢幕 → 關閉螢幕 → 休眠（時間在系統設定調整）
 *    螢幕保護程式（pomelo-screensaver）只在時間到的那一刻啟動、結束就消失；這裡沒有為它新增任何計時器或輪詢，
 *    跟原本的鎖定、關螢幕共用同一個「睡到下一個門檻」的排程。鎖定時間到了而保護程式正在跑，就請它（SIGUSR1）
 *    先蓋住、啟動鎖定畫面、鎖好才放手，桌面不會閃現；要關螢幕或休眠時（SIGTERM）直接請它結束。
 *  - 休眠前先鎖定螢幕：向 systemd-logind 登記「延遲休眠」，鎖好才放行
 *  - loginctl lock-session 也會鎖定螢幕
 *  - 電池電量低時發出通知
 *
 * 設定（~/.config/pomelo/settings.conf，單位：分鐘，0 = 從不）：
 *   power.lock_after = 10        power.screen_off_after = 15
 *   power.suspend_after = 0      power.suspend_after_battery = 30
 *   saver.enable = 1             saver.after = 5
 *
 * Wayland 工作階段（pomelo-compositor）：閒置偵測用 ext-idle-notify（compositor 把輸入與各程式的防止閒置都算進去），
 * 不開 X 連線（只有看「螢幕鎖好了沒」的 _POMELO_LOCKED 才臨時連 XWayland）；X11 工作階段仍用 X 的 IDLETIME。
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <pomelo-wl.h>
#include <dbus/dbus.h>
#include <dirent.h>
#include <X11/extensions/sync.h>
#include <X11/extensions/dpms.h>
#include <sys/select.h>
#include <poll.h>
#include <signal.h>
#include "../pomelo-screensaver/saver-idle.h"

static XSyncCounter idle_counter;
static DBusConnection *sysbus, *sesbus;
static int inhibit_fd = -1;
static Atom a_locked;
static int native;              /* 原生 Wayland：閒置用 ext-idle-notify，沒有 X 連線 */
static Display *xd;             /* 原生時為了看 _POMELO_LOCKED 才臨時開的 X 連線（開不了就當沒鎖） */
static int idle_ids[4];         /* 原生：四個步驟各自的閒置監看編號（0＝沒有登記） */
static int lock_after, off_after, susp_ac, susp_bat, saver_on, saver_after;
static int did_saver, did_lock, did_off, did_susp, warned;
static pid_t saver_pid;
static long minute_ms = 60000;

static int xerror(Display *d, XErrorEvent *e) { (void)d; (void)e; return 0; }

static void load_settings(void)
{
	lock_after = pm_conf_int("power.lock_after", 10);
	off_after = pm_conf_int("power.screen_off_after", 15);
	susp_ac = pm_conf_int("power.suspend_after", 0);
	susp_bat = pm_conf_int("power.suspend_after_battery", 30);
	saver_on = pm_conf_int("saver.enable", 1);
	saver_after = pm_conf_int("saver.after", 5);
	if (!sv_after_valid(saver_after)) saver_after = 5;
}

/* 使用者已經閒置多少毫秒（X 的 IDLETIME 計數器） */
static long idle_ms(void)
{
	XSyncValue v;
	if (!idle_counter || !XSyncQueryCounter(dpy, idle_counter, &v)) return 0;
	return (long)XSyncValueLow32(v) + ((long)XSyncValueHigh32(v) << 32);
}

static int is_locked(void)
{
	Atom type; int fmt; unsigned long n = 0, extra;
	unsigned char *p = NULL;
	Display *D = dpy;
	Window root = pm_root;
	if (!D) {   /* 原生：compositor 把鎖定狀態寫在 XWayland 根視窗的 _POMELO_LOCKED */
		if (!xd && getenv("DISPLAY")) xd = XOpenDisplay(NULL);
		if (!xd) return 0;
		D = xd;
		root = DefaultRootWindow(xd);
		a_locked = XInternAtom(xd, "_POMELO_LOCKED", False);
	}
	int r = XGetWindowProperty(D, root, a_locked, 0, 1, False, XA_CARDINAL, &type, &fmt, &n, &extra, &p) == Success && n;
	if (p) XFree(p);
	return r;
}

/* ------------------------------------------------------------------ */
/* 螢幕保護程式                                                        */
/* ------------------------------------------------------------------ */

/* 我們啟動的螢幕保護程式還在跑嗎（不用 waitpid：SIGCHLD 已設成自動回收；用 /proc 確認不是 pid 被別人用掉） */
static int saver_alive(void)
{
	if (saver_pid <= 1 || kill(saver_pid, 0) != 0) { saver_pid = 0; return 0; }
	char p[64], comm[32] = "";
	snprintf(p, sizeof p, "/proc/%ld/comm", (long)saver_pid);
	FILE *f = fopen(p, "r");
	if (f) { if (!fgets(comm, sizeof comm, f)) comm[0] = 0; fclose(f); }
	if (strncmp(comm, "pomelo-screensa", 15)) { saver_pid = 0; return 0; }
	return 1;
}

static void start_saver(void)
{
	if (saver_alive() || is_locked()) return;
	pid_t pid = fork();
	if (pid == 0) {
		if (dpy) close(ConnectionNumber(dpy));
		if (xd) close(ConnectionNumber(xd));
		setsid();
		execlp("pomelo-screensaver", "pomelo-screensaver", "--auto", (char *)NULL);
		_exit(127);
	}
	if (pid > 0) saver_pid = pid;
}

static void stop_saver(void)
{
	if (saver_alive()) { kill(saver_pid, SIGTERM); saver_pid = 0; }
}

/* 這組設定下，螢幕保護程式會出現嗎（鎖定、關螢幕、休眠比它早或同時，就不啟動） */
static int saver_enabled_now(int susp)
{
	SvIdle t = { saver_on, saver_after, lock_after, off_after, susp };
	return sv_idle_saver_runs(&t);
}

/* 啟動鎖定畫面；wait = 等到真的鎖好（最多 2 秒）。螢幕保護程式正在跑時，交給它：它會先蓋住、啟動鎖定畫面、
 * 鎖好才放手（不會閃出桌面） */
static void lock_screen(int wait)
{
	if (is_locked()) return;
	if (saver_alive()) kill(saver_pid, SIGUSR1);
	else pm_spawn("pomelo-lock");
	for (int i = 0; wait && i < 40 && !is_locked(); i++) usleep(50000);
}

/* ------------------------------------------------------------------ */
/* 電池                                                                */
/* ------------------------------------------------------------------ */

/* 回傳電量（%），沒有電池回傳 -1；*discharging 表示正在用電池 */
static int battery(int *discharging)
{
	DIR *d = opendir("/sys/class/power_supply");
	struct dirent *e;
	int cap = -1;
	*discharging = 0;
	while (d && (e = readdir(d))) {
		char p[512], buf[64] = "";
		snprintf(p, sizeof p, "/sys/class/power_supply/%s/type", e->d_name);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		if (!fgets(buf, sizeof buf, f)) buf[0] = 0;
		fclose(f);
		if (strncmp(buf, "Battery", 7)) continue;
		snprintf(p, sizeof p, "/sys/class/power_supply/%s/capacity", e->d_name);
		if ((f = fopen(p, "r"))) { if (fscanf(f, "%d", &cap) != 1) cap = -1; fclose(f); }
		snprintf(p, sizeof p, "/sys/class/power_supply/%s/status", e->d_name);
		if ((f = fopen(p, "r"))) { if (fgets(buf, sizeof buf, f)) *discharging = !strncmp(buf, "Discharging", 11); fclose(f); }
		break;
	}
	if (d) closedir(d);
	return cap;
}

static void notify(const char *summary, const char *body, int urgent)
{
	if (!sesbus) return;
	DBusMessage *m = dbus_message_new_method_call("org.freedesktop.Notifications", "/org/freedesktop/Notifications",
	                                              "org.freedesktop.Notifications", "Notify");
	const char *app = _("電源"), *icon = "battery-caution";
	dbus_uint32_t rep = 0;
	dbus_int32_t timeout = -1;
	DBusMessageIter it, arr, dict, ent, var;
	dbus_message_iter_init_append(m, &it);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &app);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &rep);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &icon);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &summary);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &body);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &arr);
	dbus_message_iter_close_container(&it, &arr);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
	const char *key = "urgency";
	unsigned char u = urgent ? 2 : 1;
	dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &ent);
	dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &key);
	dbus_message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "y", &var);
	dbus_message_iter_append_basic(&var, DBUS_TYPE_BYTE, &u);
	dbus_message_iter_close_container(&ent, &var);
	dbus_message_iter_close_container(&dict, &ent);
	dbus_message_iter_close_container(&it, &dict);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &timeout);
	dbus_connection_send(sesbus, m, NULL);
	dbus_connection_flush(sesbus);
	dbus_message_unref(m);
}

static void check_battery(void)
{
	int dis, cap = battery(&dis);
	if (cap < 0 || !dis) { warned = 0; return; }
	if (cap <= 5 && warned < 2) {
		notify(_("電池電量極低"), _("電量剩不到 5%，請立刻接上電源，否則電腦會關機。"), 1);
		warned = 2;
	} else if (cap <= 10 && warned < 1) {
		notify(_("電池電量低"), _("電量剩不到 10%，請接上電源。"), 0);
		warned = 1;
	}
}

/* ------------------------------------------------------------------ */
/* systemd-logind                                                      */
/* ------------------------------------------------------------------ */

/* 登記「延遲休眠」：休眠前 logind 會先通知我們，等我們鎖好螢幕才繼續 */
static void take_inhibitor(void)
{
	if (!sysbus || inhibit_fd >= 0) return;
	DBusMessage *m = dbus_message_new_method_call("org.freedesktop.login1", "/org/freedesktop/login1",
	                                              "org.freedesktop.login1.Manager", "Inhibit");
	const char *what = "sleep", *who = "Pomelo", *why = _("休眠前先鎖定螢幕"), *mode = "delay";
	dbus_message_append_args(m, DBUS_TYPE_STRING, &what, DBUS_TYPE_STRING, &who, DBUS_TYPE_STRING, &why,
	                         DBUS_TYPE_STRING, &mode, DBUS_TYPE_INVALID);
	DBusError err;
	dbus_error_init(&err);
	DBusMessage *r = dbus_connection_send_with_reply_and_block(sysbus, m, 2000, &err);
	dbus_message_unref(m);
	if (!r) { dbus_error_free(&err); return; }
	int fd = -1;
	if (dbus_message_get_args(r, &err, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_INVALID)) inhibit_fd = fd;
	dbus_error_free(&err);
	dbus_message_unref(r);
}

/* 找出自己所在的登入工作階段，訂閱它的 Lock 訊號 */
static void watch_session_lock(void)
{
	DBusMessage *m = dbus_message_new_method_call("org.freedesktop.login1", "/org/freedesktop/login1",
	                                              "org.freedesktop.login1.Manager", "GetSessionByPID");
	dbus_uint32_t pid = (dbus_uint32_t)getpid();
	dbus_message_append_args(m, DBUS_TYPE_UINT32, &pid, DBUS_TYPE_INVALID);
	DBusError err;
	dbus_error_init(&err);
	DBusMessage *r = dbus_connection_send_with_reply_and_block(sysbus, m, 2000, &err);
	dbus_message_unref(m);
	if (!r) { dbus_error_free(&err); return; }
	const char *path = NULL;
	if (dbus_message_get_args(r, &err, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_INVALID) && path) {
		char rule[512];
		snprintf(rule, sizeof rule, "type='signal',interface='org.freedesktop.login1.Session',path='%s'", path);
		dbus_bus_add_match(sysbus, rule, NULL);
	}
	dbus_error_free(&err);
	dbus_message_unref(r);
}

static void handle_system(DBusMessage *msg)
{
	if (dbus_message_is_signal(msg, "org.freedesktop.login1.Manager", "PrepareForSleep")) {
		dbus_bool_t going = 0;
		dbus_message_get_args(msg, NULL, DBUS_TYPE_BOOLEAN, &going, DBUS_TYPE_INVALID);
		if (going) {
			lock_screen(1);
			stop_saver();   /* 鎖好了（保護程式已交棒）；沒鎖成功也不要讓它在睡醒後還蓋著畫面 */
			if (dpy) XSync(dpy, False);
			if (inhibit_fd >= 0) { close(inhibit_fd); inhibit_fd = -1; }   /* 放行休眠 */
		} else {
			take_inhibitor();   /* 醒來後重新登記 */
			did_saver = did_lock = did_off = did_susp = 0;
		}
	} else if (dbus_message_is_signal(msg, "org.freedesktop.login1.Session", "Lock")) {
		lock_screen(0);
	}
}

/* ------------------------------------------------------------------ */
/* 主迴圈                                                              */
/* ------------------------------------------------------------------ */

static int dpms, wl_power;

/* 步驟 0 螢幕保護程式、1 鎖定、2 關螢幕、3 休眠 */
static void run_step(int i)
{
	if (i == 0) start_saver();
	else if (i == 1) lock_screen(0);
	else if (i == 2) {
		stop_saver();   /* 螢幕都要關了，保護程式不要再畫 */
		if (wl_power) pmwl_screens_power(0);
		else if (dpms && dpy) DPMSForceLevel(dpy, DPMSModeOff);
	} else if (i == 3) { stop_saver(); pm_spawn("systemctl suspend"); }
}

/* 這一刻各步驟的分鐘數：保護程式在鎖定、關螢幕、休眠比它早或同時時不會出現（0＝不做） */
static void step_minutes(int susp, int *min)
{
	min[0] = saver_enabled_now(susp) ? saver_after : 0;
	min[1] = lock_after;
	min[2] = off_after;
	min[3] = susp;
}

/* 原生：依目前設定重新登記閒置監看（設定改了、電池／市電換了） */
static int cur_susp = -1;
static void idle_register(int susp)
{
	int min[4];
	step_minutes(susp, min);
	pmwl_idle_clear();
	for (int i = 0; i < 4; i++) idle_ids[i] = min[i] > 0 ? pmwl_idle_watch(min[i] * minute_ms) : 0;
	cur_susp = susp;
}

int main(int argc, char *argv[])
{
	(void)argv;
	if (argc > 1) { puts(_("用法：pomelo-power    （由 pomelo-session 啟動的電源管理服務）")); return 0; }
	setlocale(LC_ALL, "");
	/* Wayland 工作階段（POMELO_BACKEND=x11 可強制走 X）：閒置用 ext-idle-notify，不開 X 連線 */
	native = pmwl_connect() && pmwl_can_idle();
	if (!native && !(dpy = XOpenDisplay(NULL))) { fputs(_("pomelo-power: 無法開啟 X display\n"), stderr); return 2; }
	if (dpy) XSetErrorHandler(xerror);
	struct sigaction sa = { .sa_handler = SIG_IGN, .sa_flags = SA_NOCLDWAIT };
	sigaction(SIGCHLD, &sa, NULL);
	pm_init("Noto Sans CJK TC", 13, 0, "Yaru");
	pm_conf_load();
	if (!native) pm_conf_watch(dpy);   /* 原生：設定改了由 PMW_CONF 通知 */
	load_settings();
	if (getenv("POMELO_POWER_MINUTE_MS") && atol(getenv("POMELO_POWER_MINUTE_MS")) > 0) minute_ms = atol(getenv("POMELO_POWER_MINUTE_MS"));
	if (dpy) a_locked = XInternAtom(dpy, "_POMELO_LOCKED", False);

	int ev, er, maj, min;
	if (!native) {
		int nc = 0;
		if (XSyncQueryExtension(dpy, &ev, &er) && XSyncInitialize(dpy, &maj, &min)) {
			XSyncSystemCounter *cs = XSyncListSystemCounters(dpy, &nc);
			for (int i = 0; i < nc; i++)
				if (!strcmp(cs[i].name, "IDLETIME")) idle_counter = cs[i].counter;
			if (cs) XSyncFreeSystemCounterList(cs);
		}
		if (!idle_counter) fputs(_("pomelo-power: X 伺服器不支援 IDLETIME，閒置功能停用\n"), stderr);
		dpms = DPMSQueryExtension(dpy, &ev, &er) && DPMSCapable(dpy);
		if (dpms) DPMSEnable(dpy);
	}
	/* Wayland 工作階段：XWayland 的 DPMS 管不到真正的螢幕，關螢幕改請 compositor 做（wlr-output-power-management；
	 * 順便確認支援：打開螢幕不會有副作用）。有人動滑鼠鍵盤時 compositor 自己會打開 */
	wl_power = (native || getenv("WAYLAND_DISPLAY")) && pmwl_screens_power(1);

	DBusError err;
	dbus_error_init(&err);
	sysbus = dbus_bus_get(DBUS_BUS_SYSTEM, &err);
	dbus_error_free(&err);
	if (sysbus) {
		dbus_bus_add_match(sysbus, "type='signal',interface='org.freedesktop.login1.Manager',member='PrepareForSleep'", NULL);
		take_inhibitor();
		watch_session_lock();
	} else {
		fputs(_("pomelo-power: 沒有系統 D-Bus（systemd-logind），休眠前鎖定功能停用\n"), stderr);
	}
	sesbus = dbus_bus_get(DBUS_BUS_SESSION, &err);
	dbus_error_free(&err);

	int xfd = dpy ? ConnectionNumber(dpy) : -1, sfd = -1;
	if (sysbus) dbus_connection_get_unix_fd(sysbus, &sfd);
	long last_battery = 0;
	for (;;) {
		long wait = minute_ms;
		int dis = 0, susp;
		if (dpy) {
			while (XPending(dpy)) {
				XEvent e;
				XNextEvent(dpy, &e);
				if (pm_conf_changed(dpy, &e)) load_settings();
			}
		}
		if (sysbus) {
			dbus_connection_read_write(sysbus, 0);
			DBusMessage *m;
			while ((m = dbus_connection_pop_message(sysbus))) { handle_system(m); dbus_message_unref(m); }
		}
		long now = pm_now_ms();
		if (now - last_battery > 60000) { check_battery(); last_battery = now; }
		battery(&dis);
		susp = dis ? susp_bat : susp_ac;

		if (native) {
			/* 閒置由 compositor 通知：到了某個步驟的時間就收到 PMW_IDLE，有輸入就收到「回來了」 */
			if (cur_susp != susp) idle_register(susp);
			struct pollfd pf = { sfd, POLLIN, 0 };
			PmwEvent pe;
			int got = pmwl_next_fds(&pe, MIN(minute_ms, 60000), &pf, sfd >= 0 ? 1 : 0);
			if (got) {
				if (pe.type == PMW_CONF) { pm_conf_load(); load_settings(); cur_susp = -1; }
				else if (pe.type == PMW_IDLE && pe.x) {
					int *nd[4] = { &did_saver, &did_lock, &did_off, &did_susp };
					for (int i = 0; i < 4; i++)
						if (idle_ids[i] == pe.button && !*nd[i]) { *nd[i] = 1; run_step(i); }
				} else if (pe.type == PMW_IDLE) did_saver = did_lock = did_off = did_susp = 0;   /* 使用者回來了 */
			}
			continue;
		}

		/* X：依閒置時間決定動作，並算出下次需要醒來的時間 */
		long idle = idle_ms();
		if (idle < (minute_ms < 60000 ? 700 : 5000)) did_saver = did_lock = did_off = did_susp = 0;   /* 使用者回來了 */
		int mins[4];
		step_minutes(susp, mins);
		int *dones[4] = { &did_saver, &did_lock, &did_off, &did_susp };
		for (int i = 0; i < 4 && idle_counter; i++) {
			if (mins[i] <= 0) continue;
			long at = mins[i] * minute_ms;
			if (idle >= at && !*dones[i]) {
				*dones[i] = 1;
				run_step(i);
			} else if (idle < at) {
				wait = MIN(wait, at - idle + 200);
			}
		}
		XFlush(dpy);
		fd_set fds;
		FD_ZERO(&fds);
		FD_SET(xfd, &fds);
		if (sfd >= 0) FD_SET(sfd, &fds);
		struct timeval tv = { wait / 1000, (wait % 1000) * 1000 };
		select(MAX(xfd, sfd) + 1, &fds, NULL, NULL, &tv);
	}
}
