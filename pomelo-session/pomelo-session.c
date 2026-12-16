/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-session — Pomelo 工作階段管理員
 *
 * 1. 設定桌面環境變數，沒有 D-Bus 時自己開一個
 * 2. 啟動輸入法、金鑰圈、密碼認證視窗（polkit）
 * 3. 啟動 pomelo（視窗管理器），等它就緒後再啟動 pomelo-panel
 * 4. 執行自動啟動程式（~/.config/autostart、/etc/xdg/autostart、~/.config/pomelo/autostart）
 * 5. 監看 pomelo 與 pomelo-panel：當掉就重新啟動，pomelo 正常結束就登出
 *
 * 登出：pomelo-session --logout（或在選單列選「登出…」）
 * 在現有桌面中試用（例如 Xephyr）時設定 POMELO_NESTED=1：
 * 不啟動背景服務與系統的自動啟動程式，避免和原本的桌面重複。
 */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <pomelo-settings.h>

#define LEN(a) (sizeof(a) / sizeof((a)[0]))

static volatile sig_atomic_t quitting;
static char im_fw[16];   /* 實際使用的輸入法框架：fcitx5 / ibus / 空字串 */
static pid_t wm_pid, panel_pid, env_pid;

static void logmsg(const char *fmt, const char *arg)
{
	fprintf(stderr, "pomelo-session: ");
	fprintf(stderr, fmt, arg);
	fputc('\n', stderr);
}

static void on_term(int s) { (void)s; quitting = 1; }

/* PATH 裡找得到這個程式嗎 */
static int have(const char *cmd)
{
	if (strchr(cmd, '/'))
		return access(cmd, X_OK) == 0;
	const char *path = getenv("PATH");
	if (!path) path = "/usr/bin:/bin";
	char *dup = strdup(path), *save = NULL;
	int found = 0;
	for (char *d = strtok_r(dup, ":", &save); d && !found; d = strtok_r(NULL, ":", &save)) {
		char full[PATH_MAX];
		snprintf(full, sizeof full, "%s/%s", d, cmd);
		found = access(full, X_OK) == 0;
	}
	free(dup);
	return found;
}

static pid_t launch(char *const argv[])
{
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		struct sigaction sa = { .sa_handler = SIG_DFL };
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGHUP, &sa, NULL);
		sigaction(SIGCHLD, &sa, NULL);
		execvp(argv[0], argv);
		_exit(127);
	}
	return pid;
}

static pid_t launch_sh(const char *cmd)
{
	char *argv[] = { "sh", "-c", (char *)cmd, NULL };
	return launch(argv);
}

/* 等待程式結束（用於短命的設定指令） */
static void run_wait(char *const argv[])
{
	pid_t pid = launch(argv);
	if (pid > 0) waitpid(pid, NULL, 0);
}

/* 這個使用者是否已有同名的行程在執行（比對 /proc/<pid>/comm） */
static int running(const char *name)
{
	DIR *d = opendir("/proc");
	if (!d) return 0;
	struct dirent *e;
	int found = 0;
	uid_t me = getuid();
	char want[16];
	snprintf(want, sizeof want, "%s", name);   /* comm 最多 15 字元 */
	while (!found && (e = readdir(d))) {
		if (!isdigit((unsigned char)e->d_name[0])) continue;
		char p[64], comm[32] = "";
		struct stat st;
		snprintf(p, sizeof p, "/proc/%s", e->d_name);
		if (stat(p, &st) || st.st_uid != me) continue;
		snprintf(p, sizeof p, "/proc/%s/comm", e->d_name);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		if (fgets(comm, sizeof comm, f)) {
			comm[strcspn(comm, "\n")] = 0;
			found = !strcmp(comm, want);
		}
		fclose(f);
	}
	closedir(d);
	return found;
}

/* ------------------------------------------------------------------ */
/* 環境設定與背景服務                                                  */
/* ------------------------------------------------------------------ */

static int root_has(const char *prop);

static void setup_env(const char *argv0)
{
	setenv("XDG_CURRENT_DESKTOP", "Pomelo", 1);
	setenv("XDG_SESSION_DESKTOP", "pomelo", 1);
	setenv("DESKTOP_SESSION", "pomelo", 1);
	setenv("XDG_SESSION_TYPE", "x11", 0);
	char pid[24];
	snprintf(pid, sizeof pid, "%d", (int)getpid());
	setenv("POMELO_SESSION_PID", pid, 1);

	/* 從編譯目錄直接執行時，也找得到同目錄的 pomelo、pomelo-panel */
	if (strchr(argv0, '/')) {
		char dir[PATH_MAX], path[PATH_MAX * 2];
		snprintf(dir, sizeof dir, "%s", argv0);
		*strrchr(dir, '/') = 0;
		char *abs = realpath(dir, NULL);
		snprintf(path, sizeof path, "%s:%s", abs ? abs : dir, getenv("PATH") ? getenv("PATH") : "/usr/bin:/bin");
		setenv("PATH", path, 1);
		free(abs);
	}

	/* 語言與地區格式（pomelo-language 設定的，沒有就沿用登入畫面給的 LANG） */
	pm_conf_load();
	const char *lang = pm_conf_get("region.lang", NULL);
	if (lang) {
		char ll[32], language[80];
		snprintf(ll, sizeof ll, "%s", lang);
		ll[strcspn(ll, ".@")] = 0;
		if (!strcmp(ll, "C")) snprintf(language, sizeof language, "en");
		else snprintf(language, sizeof language, "%s:%.*s", ll, (int)strcspn(ll, "_"), ll);   /* 例如 zh_TW:zh、fil_PH:fil（不能只取兩個字母，fil 會變成芬蘭文 fi） */
		setenv("LANG", lang, 1);
		setenv("LANGUAGE", language, 1);
		unsetenv("LC_ALL");
		unsetenv("LC_MESSAGES");
	}
	const char *fmt = pm_conf_get("region.formats", NULL);
	if (fmt) {
		static const char *cats[] = { "LC_TIME", "LC_NUMERIC", "LC_MONETARY", "LC_PAPER", "LC_MEASUREMENT",
		                              "LC_ADDRESS", "LC_TELEPHONE", "LC_NAME" };
		for (unsigned i = 0; i < LEN(cats); i++) setenv(cats[i], fmt, 1);
	}

	/* 輸入法框架：自動時優先 Pomelo 自己的注音（pomelo-input），其次 fcitx5、ibus */
	const char *fw = pm_conf_get("input.framework", "auto");
	if (!strcmp(fw, "pomelo") || (!strcmp(fw, "auto") && have("pomelo-input"))) snprintf(im_fw, sizeof im_fw, "pomelo");
	else if (!strcmp(fw, "fcitx5") || (!strcmp(fw, "auto") && have("fcitx5"))) snprintf(im_fw, sizeof im_fw, "fcitx5");
	else if (!strcmp(fw, "ibus") || (!strcmp(fw, "auto") && have("ibus-daemon"))) snprintf(im_fw, sizeof im_fw, "ibus");
	const char *im = !strcmp(im_fw, "fcitx5") ? "fcitx" : !strcmp(im_fw, "ibus") ? "ibus" : NULL;
	if (!strcmp(im_fw, "pomelo")) {
		/* 自家的輸入法：GTK 用 xim 模組；Qt 沒有 XIM，用 Qt 內建的 IBus 外掛接 pomelo-input（它也講 IBus 的協定） */
		setenv("GTK_IM_MODULE", "xim", 1);
		setenv("XMODIFIERS", "@im=pomelo", 1);
		setenv("QT_IM_MODULE", "ibus", 1);
		unsetenv("SDL_IM_MODULE");
		/* Qt 的 IBus 外掛要在 PATH 找得到 ibus-daemon 才啟用：沒裝真的 IBus 時，用 pomelo-input 附的佔位檔（放在最後面） */
		static const char *stubs[] = { "/usr/lib/pomelo-input/qt-ibus", "/usr/local/lib/pomelo-input/qt-ibus" };
		for (unsigned i = 0; i < LEN(stubs) && !have("ibus-daemon"); i++) {
			char p[PATH_MAX + 32];
			snprintf(p, sizeof p, "%s/ibus-daemon", stubs[i]);
			if (access(p, X_OK)) continue;
			const char *old = getenv("PATH");
			char *np = malloc(strlen(old ? old : "") + strlen(stubs[i]) + 2);
			if (np) { sprintf(np, "%s:%s", old ? old : "/usr/bin:/bin", stubs[i]); setenv("PATH", np, 1); free(np); }
		}
	} else if (im) {
		char xm[32];
		snprintf(xm, sizeof xm, "@im=%s", im);
		setenv("GTK_IM_MODULE", im, 1);
		setenv("QT_IM_MODULE", im, 1);
		setenv("SDL_IM_MODULE", im, 1);
		setenv("XMODIFIERS", xm, 1);
	}

	/* 原生 Wayland（0.40 起 pomelo-dm 給了 WAYLAND_DISPLAY）：GTK、Firefox 直接用 Wayland，Pomelo 自己的程式照舊走
	 * XWayland。設定 session.wayland = 0 可以退回 0.36 那樣全部走 XWayland（遇到原生模式有問題的程式時用） */
	const char *wd = getenv("WAYLAND_DISPLAY");
	int wayland = wd && *wd;
	if (wayland && !pm_conf_int("session.wayland", 1)) {
		unsetenv("WAYLAND_DISPLAY");
		setenv("XDG_SESSION_TYPE", "x11", 1);
		wayland = 0;
	}
	/* pomelo-compositor（wlroots 的 xwm）不幫 X 視窗加父視窗：Java 要知道，不然視窗一片灰。pomelo-wm 會加，不能設 */
	if (root_has("_POMELO_COMPOSITOR")) setenv("_JAVA_AWT_WM_NONREPARENTING", "1", 0);
	if (wayland) {
		setenv("MOZ_ENABLE_WAYLAND", "1", 0);
		if (!strcmp(im_fw, "pomelo")) {
			/* GTK 不指定輸入法模組：原生 Wayland 時自動用 text-input（compositor 轉給 pomelo-input），
			 * 走 X11 的 GTK3 在中日韓語系自動用 XIM。寫成「wayland:xim」不行，X11 的 GTK3 也會挑 wayland 然後當掉 */
			unsetenv("GTK_IM_MODULE");
		}
		/* Qt 也用原生 Wayland（沒裝 Qt 的 Wayland 外掛的話自動退回 X11）。用 Pomelo 輸入法時 Qt 照樣走 IBus 協定，
		 * 原生視窗給的游標座標是相對視窗的，pomelo-input 會加上 compositor 告訴它的視窗位置 */
		setenv("QT_QPA_PLATFORM", "wayland;xcb", 0);
	}

	/* 讓透過 D-Bus / systemd 啟動的程式也拿到這些變數 */
	if (have("dbus-update-activation-environment")) {
		char *argv[] = { "dbus-update-activation-environment", "--systemd", "DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY",
		                 "XDG_CURRENT_DESKTOP", "XDG_SESSION_DESKTOP", "DESKTOP_SESSION", "XDG_SESSION_TYPE",
		                 "GTK_IM_MODULE", "QT_IM_MODULE", "SDL_IM_MODULE", "XMODIFIERS", "LANG", "LANGUAGE",
		                 "LC_TIME", "LC_NUMERIC", "LC_MONETARY", "LC_PAPER", "LC_MEASUREMENT",
		                 "QT_QPA_PLATFORM", "MOZ_ENABLE_WAYLAND", "_JAVA_AWT_WM_NONREPARENTING", NULL };
		env_pid = launch(argv);   /* 不擋面板；啟動其他程式前再等它（wait_env） */
	}

	char xres[PATH_MAX];
	snprintf(xres, sizeof xres, "%s/.Xresources", getenv("HOME") ? getenv("HOME") : "");
	if (access(xres, R_OK) == 0 && have("xrdb")) {
		char *argv[] = { "xrdb", "-merge", xres, NULL };
		run_wait(argv);
	}
}

static void start_services(int compositor)
{
	/* 顯示器：套用 pomelo-display 保存的解析度與排列。pomelo-compositor 底下 XWayland 的 RandR 改不到實體螢幕，
	 * 有 WAYLAND_DISPLAY 時 pomelo-display 改用 wlr-output-management（0.41 起）；session.wayland = 0 時就不跑 */
	if ((!compositor || getenv("WAYLAND_DISPLAY")) && have("pomelo-display")) { char *a[] = { "pomelo-display", "--apply", NULL }; run_wait(a); }
	/* 鍵盤重複速度、滑鼠與觸控板（系統設定裡調的）；面板不需要等它 */
	if (have("pomelo-system")) { char *a[] = { "pomelo-system", "--apply", NULL }; launch(a); }

	/* 鍵盤配置 */
	const char *layout = pm_conf_get("input.layout", NULL);
	if (layout && have("setxkbmap")) {
		/* 含逗號是多配置（例如 us,ara）：加 Alt+Shift 切換 */
		if (strchr(layout, ',')) { char *a[] = { "setxkbmap", "-layout", (char *)layout, "-option", "grp:alt_shift_toggle", NULL }; run_wait(a); }
		else { char *a[] = { "setxkbmap", (char *)layout, NULL }; run_wait(a); }
	}

	if (!strcmp(im_fw, "pomelo")) {
		if (!running("pomelo-input")) { char *a[] = { "pomelo-input", NULL }; launch(a); }
	} else if (!strcmp(im_fw, "fcitx5")) {
		if (!running("fcitx5")) { char *a[] = { "fcitx5", "-d", NULL }; run_wait(a); }
	} else if (!strcmp(im_fw, "ibus")) {
		if (!running("ibus-daemon")) { char *a[] = { "ibus-daemon", "-drx", NULL }; run_wait(a); }
	}

	/* 金鑰圈：輸出的 SSH_AUTH_SOCK 等變數要設到環境裡 */
	/* 鑰匙圈：優先用 Pomelo 自己的；沒裝才用 gnome-keyring */
	if (have("pomelo-keyring")) { char *a[] = { "pomelo-keyring", "--daemon", NULL }; launch(a); }
	else if (have("gnome-keyring-daemon")) {
		FILE *f = popen("gnome-keyring-daemon --start --components=secrets,pkcs11,ssh 2>/dev/null", "r");
		char line[512];
		while (f && fgets(line, sizeof line, f)) {
			line[strcspn(line, "\n")] = 0;
			char *eq = strchr(line, '=');
			if (!eq) continue;
			*eq = 0;
			setenv(line, eq + 1, 1);
		}
		if (f) pclose(f);
	}

	/* 需要管理員權限時跳出輸入密碼的視窗 */
	static const char *agents[] = {
		"/usr/libexec/pomelo-polkit", "/usr/local/libexec/pomelo-polkit",
		"/usr/lib/x86_64-linux-gnu/polkit-gnome-authentication-agent-1",
		"/usr/lib/aarch64-linux-gnu/polkit-gnome-authentication-agent-1",
		"/usr/lib/polkit-gnome/polkit-gnome-authentication-agent-1",
		"/usr/libexec/polkit-gnome-authentication-agent-1",
		"/usr/lib/policykit-1-gnome/polkit-gnome-authentication-agent-1",
		"/usr/bin/lxpolkit", "/usr/bin/lxqt-policykit-agent",
	};
	for (unsigned i = 0; i < LEN(agents); i++) {
		if (access(agents[i], X_OK)) continue;
		const char *base = strrchr(agents[i], '/') + 1;
		if (!running(base)) { char *a[] = { (char *)agents[i], NULL }; launch(a); }
		break;
	}
}

/* ------------------------------------------------------------------ */
/* 自動啟動                                                            */
/* ------------------------------------------------------------------ */

static int list_has(const char *list, const char *name)
{
	char buf[512];
	snprintf(buf, sizeof buf, "%s", list);
	char *save = NULL;
	for (char *t = strtok_r(buf, ";", &save); t; t = strtok_r(NULL, ";", &save))
		if (!strcasecmp(t, name)) return 1;
	return 0;
}

static void autostart_file(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) return;
	char line[2048], exec[2048] = "", tryexec[512] = "", only[512] = "", not[512] = "";
	int in = 0, hidden = 0, isapp = 1;
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (line[0] == '[') {
			if (in) break;
			in = !strcmp(line, "[Desktop Entry]");
			continue;
		}
		char *eq = strchr(line, '=');
		if (!in || !eq) continue;
		*eq = 0;
		const char *k = line, *v = eq + 1;
		if (!strcmp(k, "Exec")) snprintf(exec, sizeof exec, "%s", v);
		else if (!strcmp(k, "TryExec")) snprintf(tryexec, sizeof tryexec, "%s", v);
		else if (!strcmp(k, "OnlyShowIn")) snprintf(only, sizeof only, "%s", v);
		else if (!strcmp(k, "NotShowIn")) snprintf(not, sizeof not, "%s", v);
		else if (!strcmp(k, "Hidden") && !strcmp(v, "true")) hidden = 1;
		else if (!strcmp(k, "X-GNOME-Autostart-enabled") && !strcmp(v, "false")) hidden = 1;
		else if (!strcmp(k, "Type")) isapp = !strcmp(v, "Application");
	}
	fclose(f);
	if (hidden || !isapp || !exec[0]) return;
	if (only[0] && !list_has(only, "Pomelo")) return;
	if (not[0] && list_has(not, "Pomelo")) return;
	if (tryexec[0] && !have(tryexec)) return;
	/* 畫面合成（陰影、透明）Pomelo 自己處理（pomelo-compositor，或 pomelo-wm 自己帶的 picom），
	 * 裝了 picom 套件附的自動啟動會變成兩個合成器搶，啟動失敗之外還白白拖慢登入 */
	char prog[64];
	sscanf(exec, "%63s", prog);
	const char *base = strrchr(prog, '/') ? strrchr(prog, '/') + 1 : prog;
	if (!strcmp(base, "picom") || !strcmp(base, "compton") || !strcmp(base, "xcompmgr")) return;
	/* 去掉 %f %U 等參數代號 */
	char cmd[2048], *o = cmd;
	for (const char *p = exec; *p && o < cmd + sizeof cmd - 1; p++) {
		if (*p == '%' && p[1]) { if (p[1] == '%') *o++ = '%'; p++; continue; }
		*o++ = *p;
	}
	*o = 0;
	logmsg("自動啟動 %s", cmd);
	launch_sh(cmd);
}

static void autostart(void)
{
	const char *home = getenv("HOME") ? getenv("HOME") : "";
	const char *cfg = getenv("XDG_CONFIG_HOME");
	const char *sys = getenv("XDG_CONFIG_DIRS");
	char user[PATH_MAX], dirs[1024];
	if (cfg && *cfg) snprintf(user, sizeof user, "%s", cfg);
	else snprintf(user, sizeof user, "%s/.config", home);
	snprintf(dirs, sizeof dirs, "%s:%s", user, sys && *sys ? sys : "/etc/xdg");

	/* 同名檔案以使用者目錄的為準（也可用來停用系統的項目） */
	char seen[256][128];
	int nseen = 0;
	char *save = NULL;
	for (char *d = strtok_r(dirs, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
		char dir[PATH_MAX];
		snprintf(dir, sizeof dir, "%s/autostart", d);
		DIR *dp = opendir(dir);
		if (!dp) continue;
		struct dirent *e;
		while ((e = readdir(dp))) {
			size_t l = strlen(e->d_name);
			if (l < 9 || strcmp(e->d_name + l - 8, ".desktop")) continue;
			int dup = 0;
			for (int i = 0; i < nseen && !dup; i++) dup = !strcmp(seen[i], e->d_name);
			if (dup) continue;
			if (nseen < (int)LEN(seen)) snprintf(seen[nseen++], sizeof seen[0], "%s", e->d_name);
			char path[PATH_MAX];
			snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
			autostart_file(path);
		}
		closedir(dp);
	}

	char script[PATH_MAX];
	snprintf(script, sizeof script, "%s/pomelo/autostart", user);
	if (access(script, X_OK) == 0) {
		char *a[] = { script, NULL };
		launch(a);
	}
}

/* ------------------------------------------------------------------ */
/* 視窗管理器與面板                                                    */
/* ------------------------------------------------------------------ */

/* 等 pomelo 在根視窗設好 _NET_SUPPORTING_WM_CHECK（最多 5 秒；每 10 毫秒看一次，不要讓登入白等 100 毫秒的倍數） */
static void wait_wm_ready(void)
{
	Display *dpy = XOpenDisplay(NULL);
	if (!dpy) return;
	Atom check = XInternAtom(dpy, "_NET_SUPPORTING_WM_CHECK", False);
	for (int i = 0; i < 500; i++) {
		Atom type; int fmt; unsigned long n = 0, extra;
		unsigned char *p = NULL;
		int ok = XGetWindowProperty(dpy, DefaultRootWindow(dpy), check, 0, 1, False, XA_WINDOW,
		                            &type, &fmt, &n, &extra, &p) == Success && n == 1;
		if (p) XFree(p);
		if (ok) break;
		if (waitpid(wm_pid, NULL, WNOHANG) == wm_pid) { wm_pid = -1; break; }
		usleep(10000);
	}
	XCloseDisplay(dpy);
}

static pid_t start_wm(void)
{
	char *a[] = { "pomelo", NULL };
	return launch(a);
}

/* root 視窗上有沒有這個屬性 */
static int root_has(const char *prop)
{
	Display *dpy = XOpenDisplay(NULL);
	if (!dpy) return 0;
	Atom a = XInternAtom(dpy, prop, False);
	Atom type; int fmt; unsigned long n = 0, extra;
	unsigned char *p = NULL;
	int ok = XGetWindowProperty(dpy, DefaultRootWindow(dpy), a, 0, 1, False, AnyPropertyType,
	                            &type, &fmt, &n, &extra, &p) == Success && n == 1;
	if (p) XFree(p);
	XCloseDisplay(dpy);
	return ok;
}

/* 目前的顯示伺服器是不是已經有視窗管理器了：pomelo-compositor 內嵌的 XWayland 本身就是視窗
 * 管理器（wlroots 的 xwm 會自己設定 _NET_SUPPORTING_WM_CHECK），不用再另外啟動 pomelo-wm；
 * 傳統路徑（make test 的 Xephyr、或裝了別的登入管理員直接用 startx 搭配 pomelo-wm）還是要自己啟動。 */
static int wm_already_present(void) { return root_has("_NET_SUPPORTING_WM_CHECK"); }

/* 等面板第一次畫好（它會在 root 掛 _POMELO_PANEL_READY＝自己的 PID），最多 3 秒：開機後第一次
 * 登入時硬碟快取是冷的，十幾個自動啟動的程式跟面板同時搶，桌面會晚好幾秒才出來 */
static void wait_panel_ready(void)
{
	Display *dpy = XOpenDisplay(NULL);
	if (!dpy) return;
	Atom ready = XInternAtom(dpy, "_POMELO_PANEL_READY", False);
	for (int i = 0; i < 300 && panel_pid > 0; i++) {
		Atom type; int fmt; unsigned long n = 0, extra;
		unsigned char *p = NULL;
		long v = 0;
		if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), ready, 0, 1, False, XA_CARDINAL,
		                       &type, &fmt, &n, &extra, &p) == Success && p) {
			if (n == 1) v = *(long *)p;
			XFree(p);
		}
		if (v == panel_pid) break;
		usleep(10000);
	}
	XCloseDisplay(dpy);
}

/* 等 dbus-update-activation-environment 做完（最多 5 秒）：之後經由 D-Bus 啟動的程式才拿得到 DISPLAY 等變數 */
static void wait_env(void)
{
	for (int i = 0; i < 500 && env_pid > 0; i++) {
		if (waitpid(env_pid, NULL, WNOHANG) != 0) { env_pid = 0; break; }
		usleep(10000);
	}
}

static pid_t start_panel(void)
{
	char *a[] = { "pomelo-panel", NULL };
	return launch(a);
}

/* 一分鐘內當掉超過 5 次就放棄，避免無限重啟 */
static int too_many(time_t *hist)
{
	time_t now = time(NULL);
	memmove(hist + 1, hist, 4 * sizeof *hist);
	hist[0] = now;
	return hist[4] && now - hist[4] < 60;
}

static void shutdown_all(void)
{
	if (panel_pid > 0) kill(panel_pid, SIGTERM);
	if (wm_pid > 0) kill(wm_pid, SIGTERM);
	for (int i = 0; i < 20 && (panel_pid > 0 || wm_pid > 0); i++) {
		pid_t p;
		while ((p = waitpid(-1, NULL, WNOHANG)) > 0) {
			if (p == panel_pid) panel_pid = 0;
			if (p == wm_pid) wm_pid = 0;
		}
		usleep(100000);
	}
}

int main(int argc, char *argv[])
{
	if (argc > 1 && !strcmp(argv[1], "--logout")) {
		const char *p = getenv("POMELO_SESSION_PID");
		if (!p || kill(atoi(p), SIGTERM)) {
			fprintf(stderr, "pomelo-session: 找不到執行中的工作階段\n");
			return 1;
		}
		return 0;
	}
	if (argc > 1) {
		puts("用法：pomelo-session          啟動 Pomelo 桌面\n"
		     "      pomelo-session --logout 登出");
		return 0;
	}

	/* 沒有 D-Bus 工作階段（例如 startx）就自己開一個，再重新執行自己 */
	if (!getenv("DBUS_SESSION_BUS_ADDRESS") && !getenv("POMELO_DBUS") && have("dbus-run-session")) {
		setenv("POMELO_DBUS", "1", 1);
		char *a[] = { "dbus-run-session", "--", argv[0], NULL };
		execvp(a[0], a);
	}

	struct sigaction sa = { .sa_handler = on_term };
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);

	int nested = getenv("POMELO_NESTED") != NULL;
	setup_env(argv[0]);
	if (!nested)
		start_services(root_has("_POMELO_COMPOSITOR"));

	if (wm_already_present())
		logmsg("%s", "視窗管理器已經在跑了（pomelo-compositor），不用另外啟動 pomelo");
	else {
		wm_pid = start_wm();
		wait_wm_ready();
	}
	panel_pid = start_panel();
	/* 通知、電源、外接裝置自動掛載（有安裝才啟動） */
	if (have("pomelo-notify")) { char *a[] = { "pomelo-notify", NULL }; launch(a); }
	if (have("pomelo-power") && !nested) { char *a[] = { "pomelo-power", NULL }; launch(a); }
	if (have("pomelo-automount") && !nested) { char *a[] = { "pomelo-automount", NULL }; launch(a); }
	wait_panel_ready();
	wait_env();
	/* 行事曆的背景提醒（行事曆視窗沒開著也會通知）：桌面出現之後才啟動，不跟面板搶登入時的磁碟與 CPU
	 * （要等到下一個提醒才會用到，晚一兩秒沒差）；自己會檢查有沒有已經在跑的 */
	if (have("pomelo-calendar") && !nested) { char *a[] = { "pomelo-calendar", "--daemon", NULL }; launch(a); }
	/* 主機醫生的登入採樣（讀幾個數字、做完就結束，不常駐；排程由 systemd 使用者定時器負責，6 小時內採樣過就不重複）：
	 * 桌面出現之後才啟動，不跟面板搶登入時的磁碟與 CPU */
	if (have("pomelo-doctor") && !nested) { char *a[] = { "pomelo-doctor", "--sample", "--login", "--quiet", NULL }; launch(a); }
	/* 桌面上的小幫手小柚（模型已下載且設定開著時才會出現） */
	if (have("pomelo-assistant") && !nested) { char *a[] = { "pomelo-assistant", "--autostart", NULL }; launch(a); }
	if (!nested)
		autostart();

	time_t wm_hist[5] = { 0 }, panel_hist[5] = { 0 };
	while (!quitting) {
		int st;
		pid_t p = wait(&st);
		if (p < 0) {
			if (errno == EINTR) continue;
			if (errno == ECHILD) { pause(); continue; }
			break;
		}
		int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
		if (p == wm_pid) {
			wm_pid = 0;
			if (code == 0 || code == 2) {   /* 使用者登出，或 X 已關閉 */
				logmsg("%s", "pomelo 結束，登出");
				break;
			}
			if (too_many(wm_hist)) { logmsg("%s", "pomelo 反覆當掉，結束工作階段"); break; }
			logmsg("%s", "pomelo 意外結束，重新啟動");
			wm_pid = start_wm();
			wait_wm_ready();
		} else if (p == panel_pid) {
			panel_pid = 0;
			if (code == 2) break;           /* X 已關閉 */
			if (too_many(panel_hist)) { logmsg("%s", "pomelo-panel 反覆當掉，不再重新啟動"); continue; }
			logmsg("%s", "pomelo-panel 結束，重新啟動");
			panel_pid = start_panel();
		}
		/* 其他（自動啟動的程式）結束時只要回收即可 */
	}
	shutdown_all();
	return 0;
}
