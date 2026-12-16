/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-panel — Pomelo 的頂端選單列與 Dock
 *
 * 獨立程式，透過 EWMH 跟視窗管理器溝通：
 *   讀取 _NET_CLIENT_LIST / _NET_ACTIVE_WINDOW / _NET_WM_STATE 得知視窗狀態，
 *   送出 _NET_ACTIVE_WINDOW / WM_CHANGE_STATE / _NET_CLOSE_WINDOW 控制視窗，
 *   以 _NET_WM_STRUT_PARTIAL 告訴 WM 要保留的螢幕空間。
 * 搭配 pomelo 時還能用 _POMELO_ACTION 叫出 Spotlight、視窗總覽等功能。
 *
 * 選單列右側是狀態列：系統匣（XEmbed，fcitx5 等程式的圖示）、網路、音量、電池、控制中心、時鐘。
 * Dock 固定的程式存在設定 dock.apps（.desktop 檔名清單），可在 Dock 上按右鍵調整。
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <sys/inotify.h>
#include <malloc.h>
#include <X11/extensions/sync.h>
#include <pomelo-wl.h>
#include <sys/stat.h>

enum { ACT_SPOTLIGHT = 1, ACT_OVERVIEW, ACT_RESTART, ACT_QUIT, ACT_CYCLE };

static void spawn(const Arg *a) { pm_spawn(a->s); }
static void action(const Arg *a);
static void power(const Arg *a);
static void about(const Arg *a);
static void win_minimize(const Arg *a);
static void win_zoom(const Arg *a);
static void win_fullscreen(const Arg *a);
static void win_close(const Arg *a);

#include "panel-config.h"
#include "sni.h"

/* 原生 Wayland（layer-shell）模式：選單列、Dock、桌布都是 Wayland 的 layer 視窗，視窗清單用 wlr-foreign-toplevel；
 * X 連線（有的話）只拿來跟還在 X 上的程式互通（pomelo-input 的中英狀態、播放器、錄影、compositor 的 _POMELO_SPAWN）。
 * 實作在 panel-wl.c（main 之前 #include） */
static int native;
static void popup(const MenuItem *m, int n, int gx, int gy);
static void wl_popup(const MenuItem *m, int n, int gx, int gy);
static void wl_draw_bars(void), wl_draw_dock(void), wl_tip_show(int i, int w, int h), wl_tip_hide(void);
static void wl_dock_update(void), wl_dock_show(void), wl_dock_hide(void), wl_place_hots(void), wl_place_dock(void), wl_place_bar(void), wl_draw_desktop(void);
static void update_wins_wl(void);
static int wl_main(void);

/* 執行時的設定（從 settings.conf 讀取，沒有就用 panel-config.h 的預設值） */
static int dock_icon, dock_show, dock_autohide, dock_all_ws;
/* 多桌面（原生模式；compositor 的 pomelo_workspace_v1）：桌面數量與目前的桌面，ws_n＝0 表示沒有這個功能 */
static int ws_n, ws_cur;
static int ws_x0, ws_x1, ws_ov_x0, ws_ov_x1, ws_dot_x[10];   /* 選單列上的桌面指示：整組、總覽按鈕、各桌面圓點的左緣（0 = 沒畫） */
static const char *clock_fmt;

enum { NetClientList, NetActiveWindow, NetWMName, NetWMIcon, NetWMState, NetWMStateHidden,
       NetWMStateSkipTaskbar, NetWMStateFS, NetWMStateMaxV, NetWMStateMaxH, NetCloseWindow,
       WMChangeState, NetWMWindowType, NetWMTypeDock, NetWMTypeDialog, NetWMStrut,
       NetWMStrutPartial, PomeloAction, PomeloSpawn, Utf8String, TrayOpcode, TrayOrientation, TrayVisual,
       Manager, XEmbed, WlClients, WlActive, AtomLast };
static const char *atomnames[AtomLast] = {
	"_NET_CLIENT_LIST", "_NET_ACTIVE_WINDOW", "_NET_WM_NAME", "_NET_WM_ICON", "_NET_WM_STATE",
	"_NET_WM_STATE_HIDDEN", "_NET_WM_STATE_SKIP_TASKBAR", "_NET_WM_STATE_FULLSCREEN",
	"_NET_WM_STATE_MAXIMIZED_VERT", "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_CLOSE_WINDOW",
	"WM_CHANGE_STATE", "_NET_WM_WINDOW_TYPE", "_NET_WM_WINDOW_TYPE_DOCK",
	"_NET_WM_WINDOW_TYPE_DIALOG", "_NET_WM_STRUT", "_NET_WM_STRUT_PARTIAL", "_POMELO_ACTION",
	"_POMELO_SPAWN", "UTF8_STRING", "_NET_SYSTEM_TRAY_OPCODE", "_NET_SYSTEM_TRAY_ORIENTATION", "_NET_SYSTEM_TRAY_VISUAL",
	"MANAGER", "_XEMBED", "_POMELO_WL_CLIENTS", "_POMELO_WL_ACTIVE",
};
static Atom atom[AtomLast], a_tray_sel;

/* 目前開著的視窗（依 _NET_CLIENT_LIST 順序） */
typedef struct {
	Window w;
	char cls[64], inst[64], title[256];
	cairo_surface_t *icon;
	PmApp *app;          /* 對應的應用程式（可能是 NULL） */
	int hidden, skip, maxed, fs;   /* maxed／fs 只有原生模式會填（X 用 _NET_WM_STATE 的切換訊息） */
	int ws;              /* 所在的桌面（0 起算）；-1 在所有桌面顯示、-2 不知道（多桌面只有原生模式有） */
} Win;
static Win wins[256];
static int nwins;
static Window active;
static Window mru[256];       /* 最近使用順序，Dock 切換視窗時用 */
static int nmru;

/* Dock 固定的程式 */
typedef struct { char id[128]; PmApp *app; cairo_surface_t *icon; } Pin;
static Pin pins[32];
static int npins;

static Window barwin, dockwin, tipwin, tray_owner;
/* 多螢幕：主要顯示器的選單列是 barwin（傳統系統匣的圖示在這裡）；其他螢幕各一條 xbars。
 * Dock 在 dmon 這個螢幕，滑鼠碰到別的螢幕的底邊（hots）就搬過去；自動隱藏時 dmon 的 hots 叫出 Dock */
static Window xbars[15], hots[16];
static int xbar_mon[15], nxbars, nhots;
static int bmon, dmon = -1, last_pmon = -1;   /* bmon：正在畫或剛點的選單列在哪個螢幕 */
static int clk_x0, clk_x1;   /* 時鐘的位置（點下去開行事曆的迷你月曆） */
static int logo_x1, app_x0, app_x1, cc_x0, cc_x1, vol_x0, vol_x1, net_x0, net_x1, sys_x0, sys_x1, media_x0, media_x1, im_x0, im_x1, rec_x0, rec_x1;
static long rec_since;   /* 螢幕錄影開始的時間（pomelo-screenshot 寫在根視窗的 _POMELO_RECORDING）；0 = 沒有在錄 */
static int rec_paused;    /* 錄影暫停中（計時停在 rec_frozen 秒） */
static long rec_frozen;
/* 影音播放器（pomelo-player 寫在根視窗的 _POMELO_PLAYER_STATE：「pid<Tab>playing|paused|stopped<Tab>歌名<Tab>歌手」） */
static int play_x0, play_x1, play_state;   /* play_state：0 沒有、1 播放中、2 暫停 */
static char play_title[256], play_artist[256];

/* 已掛載的外接裝置（/media/…），有的話選單列顯示 ⏏ */
static struct { char dev[64], dir[256], name[128]; } media[8];
static int nmedia;

static int read_media(void)
{
	int old = nmedia;
	char before[sizeof media];
	memcpy(before, media, sizeof media);
	nmedia = 0;
	memset(media, 0, sizeof media);
	/* POMELO_MOUNTS：測試用，讀另一份掛載表 */
	const char *mt = getenv("POMELO_MOUNTS");
	FILE *f = fopen(mt && *mt ? mt : "/proc/self/mounts", "r");
	char dev[256], dir[512];
	while (f && nmedia < (int)LEN(media) && fscanf(f, "%255s %511s %*s %*s %*d %*d\n", dev, dir) == 2) {
		if (strncmp(dir, "/media/", 7) && strncmp(dir, "/run/media/", 11)) continue;
		if (strncmp(dev, "/dev/", 5)) continue;
		/* /proc/mounts 的空白寫成 \040 */
		char *o = media[nmedia].dir;
		for (char *q = dir; *q && o < media[nmedia].dir + sizeof media[0].dir - 1; q++) {
			if (q[0] == '\\' && q[1] >= '0' && q[1] <= '7' && q[2] && q[3]) {
				*o++ = (char)((q[1] - '0') * 64 + (q[2] - '0') * 8 + (q[3] - '0'));
				q += 3;
			} else *o++ = *q;
		}
		snprintf(media[nmedia].dev, sizeof media[0].dev, "%s", dev);
		const char *b = strrchr(media[nmedia].dir, '/');
		snprintf(media[nmedia].name, sizeof media[0].name, "%s", b ? b + 1 : media[nmedia].dir);
		nmedia++;
	}
	if (f) fclose(f);
	return old != nmedia || memcmp(before, media, sizeof media);
}

static void draw_eject_raw(cairo_t *cr, double cx, double cy)
{
	cairo_new_path(cr);
	cairo_move_to(cr, cx, cy - 6);
	cairo_line_to(cr, cx + 6.5, cy + 1);
	cairo_line_to(cr, cx - 6.5, cy + 1);
	cairo_close_path(cr);
	cairo_fill(cr);
	cairo_rectangle(cr, cx - 6.5, cy + 3.5, 13, 2.2);
	cairo_fill(cr);
}
static int dock_visible, tip_item = -1;
static long hide_at, last_rescan;

/* 狀態列 */
static Window tray[32];
static int ntray;
static int sni_x0[48], sni_x1[48], nsni;   /* 新式系統匣（sni.c）的圖示在選單列上的位置 */
static int net_kind, net_signal;      /* 0 未連線、1 有線、2 Wi-Fi */
static int vol = -1, vol_mute;        /* -1 = 沒有音效伺服器 */
static FILE *pactl_sub;
static pid_t pactl_pid;
static long pactl_retry;

static int xerror(Display *d, XErrorEvent *e) { (void)d; (void)e; return 0; }

static int dock_h(void) { return dock_icon + 18; }
static int dock_gap(void) { return dock_autohide ? 0 : 4; }

static void load_settings(void)
{
	dock_icon = CLAMP(pm_conf_int("dock.size", def_dock_icon), 32, 96);
	dock_show = pm_conf_int("dock.show", def_dock_show);
	dock_autohide = pm_conf_int("dock.autohide", def_dock_autohide);
	dock_all_ws = pm_conf_int("workspace.dock_all", 0);   /* Dock 也列別的桌面的視窗 */
	clock_fmt = pm_conf_get("bar.clock_format", _(def_clock_fmt));
	pm_size = pm_conf_num("appearance.font_size", def_font_size);
	pm_family = pm_conf_get("appearance.font", def_font_family);
	pm_icon_theme = pm_conf_get("appearance.icon_theme", def_icon_theme);
	pm_set_theme(pm_conf_int("appearance.dark", def_dark_mode), pm_conf_color("appearance.accent", 0));
}

/* ------------------------------------------------------------------ */
/* 視窗資訊                                                            */
/* ------------------------------------------------------------------ */

static Win *find_win(Window w)
{
	for (int i = 0; i < nwins; i++)
		if (wins[i].w == w)
			return &wins[i];
	return NULL;
}

/* Dock 上要不要列這個視窗：預設只列目前桌面的（含在所有桌面顯示的）；設定「Dock 顯示所有桌面的視窗」就全列 */
static int win_shown(const Win *x)
{
	return dock_all_ws || !ws_n || x->ws < 0 || x->ws == ws_cur;
}

static void read_state(Win *x)
{
	Atom st[16];
	int n = pm_getatoms(x->w, atom[NetWMState], st, 16);
	x->hidden = x->skip = 0;
	for (int i = 0; i < n; i++) {
		if (st[i] == atom[NetWMStateHidden]) x->hidden = 1;
		if (st[i] == atom[NetWMStateSkipTaskbar]) x->skip = 1;
	}
	Window tr = None;
	if (XGetTransientForHint(dpy, x->w, &tr) && tr)
		x->skip = 1;
}

static void read_icon(Win *x)
{
	if (x->icon) cairo_surface_destroy(x->icon);
	x->icon = native ? NULL : pm_net_icon(x->w, dock_icon * 2);
	if (!x->icon && x->app && x->app->icon) x->icon = pm_icon_load(x->app->icon, dock_icon * 2);
	const char *tail = strrchr(x->cls, '.');
	const char *names[] = { x->inst, x->cls, tail ? tail + 1 : "" };
	for (unsigned i = 0; i < LEN(names) && !x->icon; i++) {
		if (!names[i][0]) continue;
		char lc[64];
		snprintf(lc, sizeof lc, "%s", names[i]);
		for (char *q = lc; *q; q++) *q = (char)tolower((unsigned char)*q);
		x->icon = pm_icon_load(lc, dock_icon * 2);
	}
}

/* 視窗所屬程式的顯示名稱 */
static const char *win_app_name(Win *x)
{
	return x->app ? x->app->name : x->cls[0] ? x->cls : x->title;
}

static const char *active_app_name(void)
{
	for (int i = 0; i < nwins; i++)
		if (wins[i].w == active && !wins[i].skip) return win_app_name(&wins[i]);
	return NULL;
}

/* 重新讀取 Dock 固定的程式 */
static void load_pins(void)
{
	for (int i = 0; i < npins; i++) if (pins[i].icon) cairo_surface_destroy(pins[i].icon);
	npins = 0;
	char list[2048];
	snprintf(list, sizeof list, "%s", pm_conf_get("dock.apps", def_dock_apps));
	char *save = NULL;
	for (char *id = strtok_r(list, ",", &save); id && npins < (int)LEN(pins); id = strtok_r(NULL, ",", &save)) {
		while (*id == ' ') id++;
		PmApp *a = pm_app_by_id(id);
		if (!a) continue;   /* 沒安裝就略過 */
		int dup = 0;
		for (int k = 0; k < npins; k++) if (pins[k].app == a) dup = 1;
		if (dup) continue;
		Pin *p = &pins[npins++];
		snprintf(p->id, sizeof p->id, "%s", id);
		p->app = a;
		p->icon = a->icon ? pm_icon_load(a->icon, dock_icon * 2) : NULL;
	}
}

static void save_pins(void)
{
	char list[2048] = "";
	for (int i = 0; i < npins; i++) {
		size_t l = strlen(list);
		snprintf(list + l, sizeof list - l, "%s%s", i ? "," : "", pins[i].id);
	}
	pm_conf_set("dock.apps", list);   /* 設定變更通知會讓我們重新載入 */
}

/* 應用程式清單可能有變（剛安裝新軟體）：重新掃描並重新對應 */
static void rescan_apps(void)
{
	pm_apps_free();
	for (int i = 0; i < nwins; i++) wins[i].app = pm_app_by_class(wins[i].cls, wins[i].inst);
	load_pins();
	last_rescan = pm_now_ms();
}

static void update_wins(void)
{
	if (native) { update_wins_wl(); return; }
	Atom type; int fmt; unsigned long n = 0, extra;
	unsigned char *p = NULL;
	Window list[256];
	int cnt = 0;
	/* X 程式的視窗，加上 pomelo-compositor 替原生 Wayland 視窗放的替身（見 pomelo-compositor/xbridge.c） */
	const int lists[] = { NetClientList, WlClients };
	for (unsigned k = 0; k < LEN(lists); k++) {
		p = NULL; n = 0;
		if (XGetWindowProperty(dpy, pm_root, atom[lists[k]], 0, 256, False, XA_WINDOW,
		                       &type, &fmt, &n, &extra, &p) == Success && p) {
			for (unsigned long i = 0; i < n && cnt < (int)LEN(list); i++)
				list[cnt++] = ((Window *)p)[i];
			XFree(p);
		}
	}
	Win nw[256];
	int nn = 0, unknown = 0;
	for (int i = 0; i < cnt; i++) {
		Win *old = find_win(list[i]);
		if (old) {
			nw[nn++] = *old;
			old->icon = NULL;   /* 已移到新陣列 */
			continue;
		}
		/* 面板類視窗（我們自己的選單列、Dock，還有小柚）跟選單、鎖定畫面這類 override-redirect
		 * 視窗都不是「程式視窗」，跳過。pomelo-wm 不會把它們放進 _NET_CLIENT_LIST，但
		 * pomelo-compositor 用的 wlroots 視窗管理器會；沒跳過的話，Dock 上會多出灰色的「P」，
		 * 而且下面那行 XSelectInput 會把我們在自己選單列／Dock 上登記的 ButtonPress/Expose
		 * 整個換掉（XSelectInput 是取代、不是加上），點擊就全部失效。 */
		Atom types[8];
		int nt = pm_getatoms(list[i], atom[NetWMWindowType], types, (int)LEN(types)), panel = 0;
		for (int j = 0; j < nt; j++) if (types[j] == atom[NetWMTypeDock]) panel = 1;
		XWindowAttributes wa;
		if (panel || !XGetWindowAttributes(dpy, list[i], &wa) || wa.override_redirect) continue;
		Win x = { .w = list[i] };
		XSelectInput(dpy, x.w, PropertyChangeMask);
		XClassHint ch = { 0 };
		if (XGetClassHint(dpy, x.w, &ch)) {
			if (ch.res_class) { snprintf(x.cls, sizeof x.cls, "%s", ch.res_class); XFree(ch.res_class); }
			if (ch.res_name) { snprintf(x.inst, sizeof x.inst, "%s", ch.res_name); XFree(ch.res_name); }
		}
		pm_title(x.w, x.title, sizeof x.title);
		read_state(&x);
		x.app = pm_app_by_class(x.cls, x.inst);
		if (!x.app && !x.skip) unknown = 1;
		read_icon(&x);
		nw[nn++] = x;
	}
	for (int i = 0; i < nwins; i++)
		if (wins[i].icon) cairo_surface_destroy(wins[i].icon);
	memcpy(wins, nw, nn * sizeof *wins);
	nwins = nn;
	int k = 0;
	for (int i = 0; i < nmru; i++)
		if (find_win(mru[i])) mru[k++] = mru[i];
	nmru = k;
	/* 有不認得的程式：可能是剛安裝的，最多每 30 秒重新掃描一次 */
	if (unknown && pm_now_ms() - last_rescan > 30000) rescan_apps();
}


/* ------------------------------------------------------------------ */
/* 螢幕使用時間：記錄每個程式在前景的時間                               */
/* ~/.local/share/pomelo/screentime/YYYY-MM-DD，每行「程式名稱<TAB>秒數」 */
/* 閒置超過 5 分鐘不算；設定 screentime.enabled = 0 可以關閉            */
/* ------------------------------------------------------------------ */

static XSyncCounter idle_counter;
static struct { char name[96]; long sec; } st[128];
static int nst;
static char st_day[16], st_app[96];
static time_t st_mark;

static long idle_sec(void)
{
	XSyncValue v;
	if (!idle_counter || !XSyncQueryCounter(dpy, idle_counter, &v)) return 0;
	return ((long)XSyncValueLow32(v) + ((long)XSyncValueHigh32(v) << 32)) / 1000;
}

static void st_file(char *out, size_t n, const char *day)
{
	const char *d = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
	if (d && *d) snprintf(out, n, "%s/pomelo/screentime/%s", d, day);
	else snprintf(out, n, "%s/.local/share/pomelo/screentime/%s", h ? h : "/tmp", day);
}

static void st_save(void)
{
	if (!st_day[0] || !nst) return;
	char p[PATH_MAX], tmp[PATH_MAX + 8];
	st_file(p, sizeof p, st_day);
	/* 建立資料夾 */
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", p);
	for (char *c = dir + 1; *c; c++) if (*c == '/') { *c = 0; mkdir(dir, 0700); *c = '/'; }
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	for (int i = 0; i < nst; i++) fprintf(f, "%s\t%ld\n", st[i].name, st[i].sec);
	fclose(f);
	rename(tmp, p);
}

static void st_load(const char *day)
{
	nst = 0;
	snprintf(st_day, sizeof st_day, "%s", day);
	char p[PATH_MAX], line[256];
	st_file(p, sizeof p, day);
	FILE *f = fopen(p, "r");
	while (f && nst < (int)LEN(st) && fgets(line, sizeof line, f)) {
		char *tab = strchr(line, '\t');
		if (!tab) continue;
		*tab = 0;
		snprintf(st[nst].name, sizeof st[0].name, "%s", line);
		st[nst].sec = atol(tab + 1);
		nst++;
	}
	if (f) fclose(f);
}

static void st_add(const char *name, long sec)
{
	for (int i = 0; i < nst; i++)
		if (!strcmp(st[i].name, name)) { st[i].sec += sec; return; }
	if (nst < (int)LEN(st)) {
		snprintf(st[nst].name, sizeof st[0].name, "%s", name);
		st[nst++].sec = sec;
	}
}

static const char *active_app_name(void);

/* 視窗切換或每分鐘呼叫：把上一段時間記給上一個程式 */
static void st_tick(void)
{
	time_t now = time(NULL);
	char day[16];
	strftime(day, sizeof day, "%Y-%m-%d", localtime(&now));
	if (strcmp(day, st_day)) { st_save(); st_load(day); }   /* 跨日 */
	if (st_mark && st_app[0] && pm_conf_int("screentime.enabled", 1)) {
		long dt = now - st_mark, idle = idle_sec();
		if (idle > 300) dt -= idle;           /* 閒置的那段不算 */
		if (dt > 0 && dt < 3600) st_add(st_app, dt);
	}
	st_mark = now;
	const char *a = active_app_name();
	snprintf(st_app, sizeof st_app, "%s", a ? a : "");
}

static void mru_touch(Window w)
{
	int k = 0;
	for (int i = 0; i < nmru; i++)
		if (mru[i] != w) mru[k++] = mru[i];
	memmove(mru + 1, mru, k * sizeof *mru);
	mru[0] = w;
	nmru = MIN(k + 1, (int)LEN(mru));
}

static void update_active(void)
{
	if (native) return;   /* 原生：目前的視窗跟著視窗清單一起來（update_wins_wl） */
	Atom type; int fmt; unsigned long n = 0, extra;
	unsigned char *p = NULL;
	active = None;
	/* 焦點在原生 Wayland 視窗時 _NET_ACTIVE_WINDOW 是 None，pomelo-compositor 把它的替身放在 _POMELO_WL_ACTIVE */
	const int props[] = { NetActiveWindow, WlActive };
	for (unsigned k = 0; k < LEN(props) && !active; k++) {
		p = NULL; n = 0;
		if (XGetWindowProperty(dpy, pm_root, atom[props[k]], 0, 1, False, XA_WINDOW,
		                       &type, &fmt, &n, &extra, &p) == Success && p) {
			if (n) active = *(Window *)p;
			XFree(p);
		}
	}
	if (active) mru_touch(active);
}

static int mru_rank(Window w)
{
	for (int i = 0; i < nmru; i++)
		if (mru[i] == w) return i;
	return 1 << 20;
}

/* ------------------------------------------------------------------ */
/* 對視窗管理器下指令                                                  */
/* ------------------------------------------------------------------ */

static void activate(Window w)
{
	if (native) pmwl_toplevel_do((unsigned)w, PMWL_TL_ACTIVATE);
	else pm_send(pm_root, w, atom[NetActiveWindow], 2, CurrentTime, 0);
}

/* pomelo-compositor 在 pomelo-dm 底下是 root，快捷鍵（Super+Enter 終端機、音量鍵、截圖…）的指令
 * 不自己執行，放在 root 的 _POMELO_SPAWN（\0 分隔）交給這裡用使用者的身分與環境執行 */
static void run_spawns(void)
{
	if (!dpy) return;
	Atom type;
	int fmt;
	unsigned long n = 0, extra;
	unsigned char *p = NULL;
	if (XGetWindowProperty(dpy, pm_root, atom[PomeloSpawn], 0, 16384, True, atom[Utf8String],
	                       &type, &fmt, &n, &extra, &p) != Success || !p) return;
	if (fmt == 8)
		for (unsigned long i = 0; i < n; i += strlen((char *)p + i) + 1)
			if (p[i]) pm_spawn((char *)p + i);
	XFree(p);
}

/* 選單的「重新啟動 Pomelo」：pomelo-compositor 重新啟動會把 XWayland 連同所有視窗一起關掉，
 * 所以在它底下只重開面板自己（pomelo-wm 重開的是視窗管理器，視窗都會留著）。
 * 由 pomelo-session 啟動的就直接結束、讓它重新啟動；不是的話自己重新執行一次。 */
static void restart_panel(void)
{
	if (pactl_pid > 0) kill(pactl_pid, SIGTERM);
	const char *s = getenv("POMELO_SESSION_PID");
	if (s && atoi(s) == (int)getppid()) exit(0);
	if (dpy) XCloseDisplay(dpy);
	execlp("pomelo-panel", "pomelo-panel", (char *)NULL);
	_exit(1);
}

static void action(const Arg *a)
{
	if (a->i == ACT_QUIT) pm_logout();
	else if (a->i == ACT_RESTART && (native || pm_under_compositor())) restart_panel();
	else if (dpy) pm_send(pm_root, pm_root, atom[PomeloAction], a->i, 0, 0);   /* 啟動器、總覽、切換視窗：交給 compositor */
}

static void launch_app(const Arg *a)
{
	PmApp *p = pm_app_by_id(a->s);
	if (p) pm_app_launch(p);
}

/* 左上角的 Pomelo 選單：每次點開都重新讀 menu.conf，改了馬上生效 */
static void logo_menu(void)
{
	static PmMenuEntry e[PM_MENU_MAX];
	static MenuItem m[PM_MENU_MAX];
	int n = pm_menu_load(e, PM_MENU_MAX), k = 0;
	for (int i = 0; i < n; i++) {
		const char *label = e[i].label[0] ? e[i].label : NULL;
		if (e[i].kind == PM_MENU_SEP) {
			if (k && m[k - 1].label) m[k++] = (MenuItem){ NULL, NULL, { 0 } };   /* 不要連續或開頭的分隔線 */
		} else if (e[i].kind == PM_MENU_ITEM) {
			for (unsigned j = 0; j < LEN(logo_actions); j++)
				if (!strcmp(logo_actions[j].id, e[i].arg)) {
					m[k++] = (MenuItem){ label ? label : pm_menu_builtin_label(e[i].arg), logo_actions[j].fn, logo_actions[j].arg };
					break;
				}
		} else if (e[i].kind == PM_MENU_APP) {
			PmApp *a = pm_app_by_id(e[i].arg);   /* 沒裝（或已移除）的程式不顯示 */
			if (a) m[k++] = (MenuItem){ label ? label : a->name, launch_app, { .s = e[i].arg } };
		} else if (e[i].kind == PM_MENU_CMD && e[i].arg[0]) {
			m[k++] = (MenuItem){ label ? label : e[i].arg, spawn, { .s = e[i].arg } };
		}
	}
	while (k && !m[k - 1].label) k--;
	if (!k) m[k++] = (MenuItem){ N_("編輯選單…"), spawn, { .s = "pomelo-theme --page menubar" } };
	popup(m, k, mons[bmon].x + 8, mons[bmon].y + bar_h);
}

static void win_minimize(const Arg *a)
{
	(void)a;
	if (!active) return;
	if (native) pmwl_toplevel_do((unsigned)active, PMWL_TL_MINIMIZE);
	else pm_send(pm_root, active, atom[WMChangeState], IconicState, 0, 0);
}

static void win_zoom(const Arg *a)
{
	(void)a;
	if (!active) return;
	Win *x = find_win(active);
	if (native) pmwl_toplevel_do((unsigned)active, x && x->maxed ? PMWL_TL_UNMAXIMIZE : PMWL_TL_MAXIMIZE);
	else pm_send(pm_root, active, atom[NetWMState], 2, atom[NetWMStateMaxV], atom[NetWMStateMaxH]);
}

static void win_fullscreen(const Arg *a)
{
	(void)a;
	if (!active) return;
	Win *x = find_win(active);
	if (native) pmwl_toplevel_do((unsigned)active, x && x->fs ? PMWL_TL_UNFULLSCREEN : PMWL_TL_FULLSCREEN);
	else pm_send(pm_root, active, atom[NetWMState], 2, atom[NetWMStateFS], 0);
}

static void win_close(const Arg *a)
{
	(void)a;
	if (!active) return;
	if (native) pmwl_toplevel_do((unsigned)active, PMWL_TL_CLOSE);
	else pm_send(pm_root, active, atom[NetCloseWindow], CurrentTime, 2, 0);
}

static void power(const Arg *a)
{
	static const char *labels[] = { N_("立即登出"), N_("立即重新開機"), N_("立即關機") };
	static const Arg cmds[] = { { .i = ACT_QUIT }, { .s = "systemctl reboot" }, { .s = "systemctl poweroff" } };
	int i = CLAMP(a->i, 0, 2);
	MenuItem m[] = {
		{ labels[i], i ? spawn : action, cmds[i] },
		{ NULL, NULL, {0} },
		{ _("取消"), NULL, {0} },
	};
	Rect P = mons[bmon];
	popup(m, LEN(m), P.x + P.w / 2 - 90, P.y + P.h / 3);
}

static void about(const Arg *a)
{
	(void)a;
	/* 像 macOS「關於這台 Mac」：螢幕正中間的小視窗，列出這台電腦的資訊 */
	if (pm_have("pomelo-system")) pm_spawn("pomelo-system --about");
	else if (fork() == 0) {
		if (dpy) close(ConnectionNumber(dpy));
		setsid();
		const char *title = "Pomelo " POMELO_VERSION "（" POMELO_DATE "）", *body = _("輕量、省資源的桌面");
		execlp("notify-send", "notify-send", "-i", "pomelo-system", title, body, (char *)NULL);
		_exit(127);
	}
}

/* ------------------------------------------------------------------ */
/* 狀態列：網路、音量、電池                                            */
/* ------------------------------------------------------------------ */

/* 直接讀 /sys 與 /proc，不用每次執行 nmcli */
static void read_network(void)
{
	net_kind = 0;
	net_signal = 0;
	DIR *d = opendir("/sys/class/net");
	struct dirent *e;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.' || !strcmp(e->d_name, "lo")) continue;
		char p[512], st[32] = "";
		snprintf(p, sizeof p, "/sys/class/net/%s/device", e->d_name);
		if (access(p, F_OK)) continue;   /* 只看實體網卡 */
		snprintf(p, sizeof p, "/sys/class/net/%s/operstate", e->d_name);
		FILE *f = fopen(p, "r");
		if (f) { if (!fgets(st, sizeof st, f)) st[0] = 0; fclose(f); }
		if (strncmp(st, "up", 2)) continue;
		snprintf(p, sizeof p, "/sys/class/net/%s/wireless", e->d_name);
		if (access(p, F_OK)) { if (net_kind < 1) net_kind = 1; continue; }
		net_kind = 2;
		/* /proc/net/wireless：介面: 狀態 品質(0~70) */
		f = fopen("/proc/net/wireless", "r");
		char line[256];
		while (f && fgets(line, sizeof line, f)) {
			char *c = strchr(line, ':');
			if (!c) continue;
			*c = 0;
			char *name = line;
			while (*name == ' ') name++;
			if (strcmp(name, e->d_name)) continue;
			int status;
			float q;
			if (sscanf(c + 1, "%x %f", &status, &q) == 2) net_signal = CLAMP((int)(q * 100 / 70), 0, 100);
		}
		if (f) fclose(f);
	}
	if (d) closedir(d);
}

static void read_volume(void)
{
	if (!pm_have("pactl")) { vol = -1; return; }
	char *t = pm_run("pactl get-sink-volume @DEFAULT_SINK@");
	char *p = t ? strchr(t, '%') : NULL;
	if (p) {
		while (p > t && p[-1] >= '0' && p[-1] <= '9') p--;
		vol = atoi(p);
	} else {
		vol = -1;
	}
	free(t);
	t = pm_run("pactl get-sink-mute @DEFAULT_SINK@");
	vol_mute = t && strstr(t, "yes");
	free(t);
}

/* 背景執行 pactl subscribe，音量一變就收到通知 */
static void start_pactl(void)
{
	pactl_retry = 0;
	if (!pm_have("pactl")) return;
	int fds[2];
	if (pipe(fds)) return;
	pactl_pid = fork();
	if (pactl_pid == 0) {
		dup2(fds[1], 1);
		close(fds[0]);
		if (dpy) close(ConnectionNumber(dpy));
		setenv("LC_ALL", "C", 1);
		execlp("pactl", "pactl", "subscribe", (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	fcntl(fds[0], F_SETFL, O_NONBLOCK);
	pactl_sub = fdopen(fds[0], "r");
}

static void draw_wifi_raw(cairo_t *cr, double cx, double cy, int level, int on)
{
	cairo_set_line_width(cr, 1.8);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	for (int i = 1; i <= 3; i++) {
		pm_rgba(cr, T->bar_text, !on || i > level ? 0.3 : 1);
		cairo_arc(cr, cx, cy + 5, i * 3.6, -M_PI * 0.76, -M_PI * 0.24);
		cairo_stroke(cr);
	}
	pm_rgba(cr, T->bar_text, on ? 1 : 0.3);
	cairo_arc(cr, cx, cy + 5, 1.4, 0, 2 * M_PI);
	cairo_fill(cr);
}

static void draw_wired_raw(cairo_t *cr, double cx, double cy)
{
	/* 兩個方向相反的箭頭 */
	pm_rgb(cr, T->bar_text);
	cairo_set_line_width(cr, 1.5);
	cairo_move_to(cr, cx - 6, cy - 2.5); cairo_line_to(cr, cx + 5, cy - 2.5);
	cairo_move_to(cr, cx + 2, cy - 5.5); cairo_line_to(cr, cx + 5, cy - 2.5); cairo_line_to(cr, cx + 2, cy + 0.5);
	cairo_move_to(cr, cx + 6, cy + 2.5); cairo_line_to(cr, cx - 5, cy + 2.5);
	cairo_move_to(cr, cx - 2, cy - 0.5); cairo_line_to(cr, cx - 5, cy + 2.5); cairo_line_to(cr, cx - 2, cy + 5.5);
	cairo_stroke(cr);
}

static void draw_speaker_raw(cairo_t *cr, double cx, double cy, int v, int mute)
{
	pm_rgb(cr, T->bar_text);
	cairo_move_to(cr, cx - 7, cy - 2.5); cairo_line_to(cr, cx - 4, cy - 2.5); cairo_line_to(cr, cx, cy - 6);
	cairo_line_to(cr, cx, cy + 6); cairo_line_to(cr, cx - 4, cy + 2.5); cairo_line_to(cr, cx - 7, cy + 2.5);
	cairo_close_path(cr);
	cairo_fill(cr);
	cairo_set_line_width(cr, 1.5);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	if (mute || v == 0) {
		cairo_move_to(cr, cx + 3, cy - 3); cairo_line_to(cr, cx + 8, cy + 2);
		cairo_move_to(cr, cx + 8, cy - 3); cairo_line_to(cr, cx + 3, cy + 2);
		cairo_stroke(cr);
		return;
	}
	for (int i = 0; i < 3; i++) {
		pm_rgba(cr, T->bar_text, v > i * 34 ? 1 : 0.3);
		cairo_arc(cr, cx + 1, cy, 3 + i * 3, -0.9, 0.9);
		cairo_stroke(cr);
	}
}

/* 電量（%），沒有電池回傳 -1 */
static int battery_level(int *charging)
{
	DIR *d = opendir("/sys/class/power_supply");
	struct dirent *e;
	int cap = -1;
	*charging = 0;
	while (d && (e = readdir(d))) {
		char p[512], buf[32] = "";
		snprintf(p, sizeof p, "/sys/class/power_supply/%s/type", e->d_name);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		if (!fgets(buf, sizeof buf, f)) buf[0] = 0;
		fclose(f);
		if (strncmp(buf, "Battery", 7)) continue;
		snprintf(p, sizeof p, "/sys/class/power_supply/%s/capacity", e->d_name);
		if ((f = fopen(p, "r"))) { if (fscanf(f, "%d", &cap) != 1) cap = -1; fclose(f); }
		snprintf(p, sizeof p, "/sys/class/power_supply/%s/status", e->d_name);
		if ((f = fopen(p, "r"))) { if (fgets(buf, sizeof buf, f)) *charging = !strncmp(buf, "Charging", 8) || !strncmp(buf, "Full", 4); fclose(f); }
		break;
	}
	if (d) closedir(d);
	return cap;
}

/* ------------------------------------------------------------------ */
/* 系統匣（XEmbed）                                                    */
/* ------------------------------------------------------------------ */

static int tray_size(void) { return bar_h - 8; }

static void tray_init(void)
{
	char name[64];
	snprintf(name, sizeof name, "_NET_SYSTEM_TRAY_S%d", scr);
	a_tray_sel = XInternAtom(dpy, name, False);
	if (XGetSelectionOwner(dpy, a_tray_sel) != None) return;   /* 已經有其他系統匣 */
	tray_owner = XCreateSimpleWindow(dpy, pm_root, -1, -1, 1, 1, 0, 0, 0);
	long orient = 0;   /* 水平 */
	XChangeProperty(dpy, tray_owner, atom[TrayOrientation], XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&orient, 1);
	long vid = (long)XVisualIDFromVisual(DefaultVisual(dpy, scr));
	XChangeProperty(dpy, tray_owner, atom[TrayVisual], XA_VISUALID, 32, PropModeReplace, (unsigned char *)&vid, 1);
	XSetSelectionOwner(dpy, a_tray_sel, tray_owner, CurrentTime);
	if (XGetSelectionOwner(dpy, a_tray_sel) != tray_owner) { XDestroyWindow(dpy, tray_owner); tray_owner = None; return; }
	/* 告訴所有程式：系統匣準備好了 */
	XEvent ev = { .type = ClientMessage };
	ev.xclient.window = pm_root;
	ev.xclient.message_type = atom[Manager];
	ev.xclient.format = 32;
	ev.xclient.data.l[0] = CurrentTime;
	ev.xclient.data.l[1] = (long)a_tray_sel;
	ev.xclient.data.l[2] = (long)tray_owner;
	XSendEvent(dpy, pm_root, False, StructureNotifyMask, &ev);
}

static void tray_dock(Window w)
{
	for (int i = 0; i < ntray; i++) if (tray[i] == w) return;
	if (ntray >= (int)LEN(tray)) return;
	tray[ntray++] = w;
	int s = tray_size();
	XSelectInput(dpy, w, StructureNotifyMask | PropertyChangeMask);
	XAddToSaveSet(dpy, w);   /* 面板結束時圖示會回到根視窗，不會跟著消失 */
	XSetWindowBackgroundPixmap(dpy, w, ParentRelative);
	XReparentWindow(dpy, w, barwin, 0, 0);
	XResizeWindow(dpy, w, s, s);
	XEvent ev = { .type = ClientMessage };   /* XEMBED_EMBEDDED_NOTIFY */
	ev.xclient.window = w;
	ev.xclient.message_type = atom[XEmbed];
	ev.xclient.format = 32;
	ev.xclient.data.l[0] = CurrentTime;
	ev.xclient.data.l[1] = 0;
	ev.xclient.data.l[3] = (long)barwin;
	ev.xclient.data.l[4] = 0;
	XSendEvent(dpy, w, False, NoEventMask, &ev);
	XMapRaised(dpy, w);
}

static void tray_remove(Window w)
{
	for (int i = 0; i < ntray; i++)
		if (tray[i] == w) {
			memmove(&tray[i], &tray[i + 1], (ntray - i - 1) * sizeof *tray);
			ntray--;
			return;
		}
}

/* ------------------------------------------------------------------ */
/* 選單列                                                              */
/* ------------------------------------------------------------------ */

/* RTL：選單列整個鏡射，但實物象徵的圖示（喇叭、Wi-Fi 扇形、退出、網路線、電池）不鏡射：以圖示中心 cx 為軸翻回來 */
static int uf_begin(cairo_t *cr, double cx)
{
	if (!pm_ctm_mirrored(cr)) return 0;
	cairo_save(cr);
	cairo_translate(cr, 2 * cx, 0);
	cairo_scale(cr, -1, 1);
	return 1;
}
static void uf_end(cairo_t *cr, int f) { if (f) cairo_restore(cr); }
static void draw_eject(cairo_t *cr, double cx, double cy) { int f = uf_begin(cr, cx); draw_eject_raw(cr, cx, cy); uf_end(cr, f); }
static void draw_wifi(cairo_t *cr, double cx, double cy, int level, int on) { int f = uf_begin(cr, cx); draw_wifi_raw(cr, cx, cy, level, on); uf_end(cr, f); }
static void draw_wired(cairo_t *cr, double cx, double cy) { int f = uf_begin(cr, cx); draw_wired_raw(cr, cx, cy); uf_end(cr, f); }
static void draw_speaker(cairo_t *cr, double cx, double cy, int v, int mute) { int f = uf_begin(cr, cx); draw_speaker_raw(cr, cx, cy, v, mute); uf_end(cr, f); }

static void draw_logo(cairo_t *cr, double cx, double cy, unsigned int col)
{
	/* 柚子切片：外圈果皮 + 八瓣果肉 */
	pm_rgb(cr, col);
	cairo_arc(cr, cx, cy, 7.5, 0, 2 * M_PI);
	cairo_fill(cr);
	pm_rgb(cr, T->bar);
	cairo_arc(cr, cx, cy, 5.8, 0, 2 * M_PI);
	cairo_fill(cr);
	pm_rgb(cr, col);
	for (int i = 0; i < 8; i++) {
		double a0 = i * M_PI / 4 + 0.13, a1 = (i + 1) * M_PI / 4 - 0.13;
		cairo_move_to(cr, cx + cos((a0 + a1) / 2) * 1.0, cy + sin((a0 + a1) / 2) * 1.0);
		cairo_arc(cr, cx, cy, 4.9, a0, a1);
		cairo_close_path(cr);
	}
	cairo_fill(cr);
}

/* 畫一條選單列的內容（寬 W）並算出各圖示的位置；primary：主要顯示器那條（XEmbed 系統匣在這）。回傳系統匣左邊的 x */
static int bar_paint(cairo_t *cr, int mon, int W, int primary)
{
	bmon = mon;
	pm_rgb(cr, T->bar);
	cairo_paint(cr);
	pm_rgba(cr, 0x000000, pm_dark ? 0.5 : 0.12);
	cairo_rectangle(cr, 0, bar_h - 1, W, 1);
	cairo_fill(cr);
	pm_rtl_begin(cr, W);   /* RTL：選單列鏡射（Logo 與程式名稱在右、狀態列在左；字與圖片由 libpomelo 翻回來） */

	double cy = bar_h / 2.0;
	draw_logo(cr, 20, cy, T->bar_text);
	logo_x1 = 36;

	/* 目前程式的名稱 */
	char name[96] = "Pomelo";
	Win *x = active ? find_win(active) : NULL;
	if (x && !x->hidden) snprintf(name, sizeof name, "%s", win_app_name(x));
	pm_font(cr, pm_size, 1);
	pm_rgb(cr, T->bar_text);
	app_x0 = 42;
	pm_text(cr, 48, cy, name);
	app_x1 = 48 + (int)pm_textw(cr, name) + 8;

	/* 右側狀態列（由右往左）：系統選單、時鐘、控制中心、電池、音量、網路、系統匣 */
	sys_x1 = W - 6;
	sys_x0 = sys_x1 - 30;
	{
		/* 電源符號 ⏻ */
		double px = sys_x0 + 15, py = cy;
		pm_rgb(cr, T->bar_text);
		cairo_new_path(cr);
		cairo_set_line_width(cr, 1.6);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_arc(cr, px, py + 0.5, 6, -M_PI / 2 + 0.75, 3 * M_PI / 2 - 0.75);
		cairo_stroke(cr);
		cairo_move_to(cr, px, py - 7);
		cairo_line_to(cr, px, py - 1);
		cairo_stroke(cr);
	}
	char clk[96];
	time_t now = time(NULL);
	strftime(clk, sizeof clk, clock_fmt, localtime(&now));
	pm_font(cr, pm_size, 0);
	double rx = sys_x0 - 6 - pm_textw(cr, clk);
	pm_text(cr, rx, cy, clk);
	clk_x0 = (int)rx; clk_x1 = sys_x0 - 6;

	cc_x1 = (int)rx - 10;
	cc_x0 = cc_x1 - 28;
	double ix = cc_x0 + 6;
	cairo_new_path(cr);
	pm_rgb(cr, T->bar_text);
	cairo_set_line_width(cr, 1.4);
	pm_rrect(cr, ix, cy - 7, 16, 6, 3, 3);
	cairo_stroke(cr);
	pm_rrect(cr, ix, cy + 1, 16, 6, 3, 3);
	cairo_stroke(cr);
	cairo_arc(cr, ix + 13, cy - 4, 2.2, 0, 2 * M_PI);
	cairo_fill(cr);
	cairo_arc(cr, ix + 3, cy + 4, 2.2, 0, 2 * M_PI);
	cairo_fill(cr);
	rx = cc_x0;

	int charging, cap = battery_level(&charging);
	if (cap >= 0) {
		char pct[16] = "";
		if (pm_conf_int("bar.battery_percent", 1)) snprintf(pct, sizeof pct, "%d%%", cap);
		double bw = 24, bh = 11, tw = pm_textw(cr, pct);
		double bx = rx - 6 - bw, by = cy - bh / 2;
		pm_rgb(cr, T->bar_text);
		pm_text(cr, bx - 5 - tw, cy, pct);
		int bf = uf_begin(cr, bx + bw / 2);   /* 電池的突起固定在右邊 */
		cairo_set_line_width(cr, 1);
		pm_rrect(cr, bx + 0.5, by + 0.5, bw - 1, bh - 1, 3, 3);
		cairo_stroke(cr);
		cairo_rectangle(cr, bx + bw, by + 3.5, 1.5, bh - 7);
		cairo_fill(cr);
		pm_rgb(cr, cap <= 10 && !charging ? 0xff453a : charging ? 0x34c759 : T->bar_text);
		pm_rrect(cr, bx + 2, by + 2, (bw - 4) * cap / 100.0, bh - 4, 1.5, 1.5);
		cairo_fill(cr);
		uf_end(cr, bf);
		rx = bx - 5 - tw - 6;
	}
	/* 喇叭一律顯示；讀不到音量（音效服務還沒好或沒裝 pactl）時顯示灰色 */
	vol_x1 = (int)rx;
	vol_x0 = vol_x1 - 26;
	if (vol >= 0) {
		draw_speaker(cr, vol_x0 + 13, cy, vol, vol_mute);
	} else {
		cairo_push_group(cr);
		draw_speaker(cr, vol_x0 + 13, cy, 0, 1);
		cairo_pop_group_to_source(cr);
		cairo_paint_with_alpha(cr, 0.4);
	}
	rx = vol_x0;
	media_x0 = media_x1 = 0;
	if (nmedia && pm_conf_int("bar.show_media", 1)) {
		media_x1 = (int)rx;
		media_x0 = media_x1 - 26;
		pm_rgb(cr, T->bar_text);
		draw_eject(cr, media_x0 + 13, cy);
		rx = media_x0;
	}
	net_x1 = (int)rx;
	net_x0 = net_x1 - 26;
	if (net_kind == 1) draw_wired(cr, net_x0 + 13, cy);
	else draw_wifi(cr, net_x0 + 13, cy - 1, net_kind == 2 ? 1 + net_signal / 34 : 0, net_kind == 2);
	rx = net_x0 - 6;
	/* 輸入法狀態（pomelo-input 寫在 root：_POMELO_INPUT_MODE 是 zh／en，_POMELO_INPUT_LABEL 是目前輸入法的字：注、한…） */
	im_x0 = im_x1 = 0;
	{
		static Atom a_mode;
		if (dpy && !a_mode) a_mode = XInternAtom(dpy, "_POMELO_INPUT_MODE", False);
		Atom type;
		int fmt;
		unsigned long n, after;
		unsigned char *data = NULL;
		if (dpy && XGetWindowProperty(dpy, pm_root, a_mode, 0, 8, False, AnyPropertyType, &type, &fmt, &n, &after, &data) == Success && data) {
			if (n) {
				int zh = !strncmp((char *)data, "zh", 2);
				static Atom a_label;
				if (!a_label) a_label = XInternAtom(dpy, "_POMELO_INPUT_LABEL", False);
				char label[16] = "注";
				unsigned char *ld = NULL;
				if (XGetWindowProperty(dpy, pm_root, a_label, 0, 4, False, AnyPropertyType, &type, &fmt, &n, &after, &ld) == Success && ld) {
					if (n && n < sizeof label) snprintf(label, sizeof label, "%.*s", (int)n, (char *)ld);
					XFree(ld);
				}
				pm_font(cr, pm_size - 1, 1);
				const char *t = zh ? label : _("英");
				double bw = MAX(20, pm_textw(cr, t) + 8);   /* 「EN」這種兩個字母的放得下 */
				im_x1 = (int)rx;
				im_x0 = im_x1 - (int)bw - 4;
				pm_rrect(cr, im_x0 + 2, cy - 8, bw, 16, 4, 4);
				pm_rgb(cr, T->bar_text);
				cairo_set_line_width(cr, 1.2);
				cairo_stroke(cr);
				pm_text(cr, im_x0 + 2 + bw / 2 - pm_textw(cr, t) / 2, cy, t);
				rx = im_x0 - 2;
			}
			XFree(data);
		}
	}
	/* 播放音樂或影片中：音符（暫停時淡一點），點一下有控制選單 */
	play_x0 = play_x1 = 0;
	play_state = 0;
	{
		static Atom a_ps;
		if (dpy && !a_ps) a_ps = XInternAtom(dpy, "_POMELO_PLAYER_STATE", False);
		Atom type;
		int fmt;
		unsigned long n = 0, after;
		unsigned char *data = NULL;
		if (dpy && XGetWindowProperty(dpy, pm_root, a_ps, 0, 1024, False, AnyPropertyType, &type, &fmt, &n, &after, &data) == Success && data) {
			char buf[1100];
			snprintf(buf, sizeof buf, "%.*s", (int)n, (char *)data);
			XFree(data);
			char *f[4] = { buf, NULL, NULL, NULL };
			for (int i = 1; i < 4 && f[i - 1]; i++) { char *t = strchr(f[i - 1], '\t'); if (t) { *t = 0; f[i] = t + 1; } }
			long pid = atol(f[0]);
			if (pid > 0 && kill((pid_t)pid, 0) == 0 && f[1] && strcmp(f[1], "stopped")) {
				play_state = strcmp(f[1], "paused") ? 1 : 2;
				snprintf(play_title, sizeof play_title, "%s", f[2] ? f[2] : "");
				snprintf(play_artist, sizeof play_artist, "%s", f[3] ? f[3] : "");
			}
		}
		if (play_state && pm_conf_int("bar.show_player", 1)) {
			play_x1 = (int)rx;
			play_x0 = play_x1 - 26;
			double nx = play_x0 + 13, ny = cy;
			cairo_push_group(cr);
			pm_rgb(cr, T->bar_text);
			cairo_new_path(cr);
			cairo_save(cr); cairo_translate(cr, nx - 4.5, ny + 4.5); cairo_scale(cr, 1.3, 1); cairo_arc(cr, 0, 0, 2.6, 0, 2 * M_PI); cairo_restore(cr);
			cairo_fill(cr);
			cairo_save(cr); cairo_translate(cr, nx + 4.5, ny + 3); cairo_scale(cr, 1.3, 1); cairo_arc(cr, 0, 0, 2.6, 0, 2 * M_PI); cairo_restore(cr);
			cairo_fill(cr);
			cairo_set_line_width(cr, 1.4);
			cairo_move_to(cr, nx - 1.6, ny + 4.5); cairo_line_to(cr, nx - 1.6, ny - 6); cairo_line_to(cr, nx + 7.4, ny - 7.5); cairo_line_to(cr, nx + 7.4, ny + 3);
			cairo_stroke(cr);
			cairo_set_line_width(cr, 2.2);
			cairo_move_to(cr, nx - 1.6, ny - 5); cairo_line_to(cr, nx + 7.4, ny - 6.5);
			cairo_stroke(cr);
			cairo_pop_group_to_source(cr);
			cairo_paint_with_alpha(cr, play_state == 2 ? 0.45 : 1);
			rx = play_x0 - 2;
		}
	}
	/* 螢幕錄影中：紅色圓點＋經過時間，點一下停止 */
	rec_x0 = rec_x1 = 0;
	rec_since = 0;
	rec_paused = 0;
	{
		static Atom a_rec;
		if (dpy && !a_rec) a_rec = XInternAtom(dpy, "_POMELO_RECORDING", False);
		Atom type;
		int fmt;
		unsigned long n = 0, after;
		unsigned char *data = NULL;
		if (dpy && XGetWindowProperty(dpy, pm_root, a_rec, 0, 4, False, XA_CARDINAL, &type, &fmt, &n, &after, &data) == Success && data) {
			long *v = (long *)data;
			if (n >= 2 && v[1] > 0 && kill((pid_t)v[1], 0) == 0) rec_since = v[0];
			if (rec_since && n >= 4 && v[2]) { rec_paused = 1; rec_frozen = v[3]; }   /* 第三、四個值：是否暫停、暫停時已錄的秒數 */
			XFree(data);
		}
		if (rec_since) {
			long el = rec_paused ? MAX(0, rec_frozen) : MAX(0, (long)time(NULL) - rec_since);
			char t[32];
			if (el >= 3600) snprintf(t, sizeof t, "%ld:%02ld:%02ld", el / 3600, el / 60 % 60, el % 60);
			else snprintf(t, sizeof t, "%ld:%02ld", el / 60, el % 60);
			pm_font(cr, pm_size - 1, 1);
			double tw = pm_textw(cr, t), w = tw + 30;
			rec_x1 = (int)rx;
			rec_x0 = (int)(rx - w);
			pm_rrect(cr, rec_x0 + 2, cy - 9, w - 4, 18, 9, 9);
			pm_rgb(cr, rec_paused ? 0xe08a00 : 0xff3b30);
			cairo_fill(cr);
			if (rec_paused) {   /* 暫停：兩條直線 */
				pm_rgb(cr, 0xffffff);
				cairo_rectangle(cr, rec_x0 + 9, cy - 4, 2.2, 8);
				cairo_rectangle(cr, rec_x0 + 13.2, cy - 4, 2.2, 8);
			} else cairo_arc(cr, rec_x0 + 12, cy, 3.5, 0, 2 * M_PI);
			pm_rgb(cr, 0xffffff);
			cairo_fill(cr);
			pm_text(cr, rec_x0 + 20, cy, t);
			rx = rec_x0 - 4;
		}
	}
	/* 新式系統匣（StatusNotifierItem／AppIndicator）：自己畫，放在 XEmbed 的系統匣左邊 */
	{
		int ts = tray_size(), n = sni_count();
		double sx = rx - (primary ? ntray * (ts + 6) : 0);
		nsni = MIN(n, (int)LEN(sni_x0));
		for (int i = nsni - 1; i >= 0; i--) {
			sx -= ts + 6;
			cairo_surface_t *ic = sni_icon(i, ts);
			if (ic) {
				cairo_set_source_surface(cr, ic, sx, (bar_h - ts) / 2.0);
				cairo_paint(cr);
			} else {   /* 還沒有圖：淡淡的圓點 */
				pm_rgba(cr, T->bar_text, 0.35);
				cairo_arc(cr, sx + ts / 2.0, cy, ts / 4.0, 0, 2 * M_PI);
				cairo_fill(cr);
			}
			sni_x0[i] = (int)sx - 3;
			sni_x1[i] = (int)sx + ts + 3;
		}
	}
	/* 桌面指示（多桌面）：選單列中間，左邊是「桌面總覽」按鈕（四個小方塊），右邊每個桌面一個圓點，目前的是一顆長圓；
	 * 點圓點切換、點方塊開總覽、滾輪前後切換。畫不下（螢幕太窄）就不畫 */
	ws_x0 = ws_x1 = ws_ov_x0 = ws_ov_x1 = 0;
	memset(ws_dot_x, 0, sizeof ws_dot_x);
	if (ws_n >= 2) {
		int slot = 17, gw = 30 + ws_n * slot + 6;
		int gx = MAX((W - gw) / 2, app_x1 + 24);
		if (gx + gw < (int)rx - 12) {
			ws_x0 = gx; ws_x1 = gx + gw;
			ws_ov_x0 = gx; ws_ov_x1 = gx + 28;
			double bx = gx + 6, by = cy - 6;
			pm_rgba(cr, T->bar_text, 0.9);
			for (int r = 0; r < 2; r++)
				for (int c = 0; c < 2; c++) { pm_rrect(cr, bx + c * 8, by + r * 8, 5.5, 5.5, 1.4, 1.4); cairo_fill(cr); }
			for (int i = 0; i < ws_n; i++) {
				double dx = gx + 30 + i * slot;
				ws_dot_x[i] = (int)dx;
				if (i == ws_cur) {
					pm_rrect(cr, dx + 1, cy - 3.5, slot - 2, 7, 3.5, 3.5);
					pm_rgba(cr, T->bar_text, 1.0);
				} else {
					pm_rrect(cr, dx + slot / 2.0 - 3.5, cy - 3.5, 7, 7, 3.5, 3.5);
					pm_rgba(cr, T->bar_text, 0.42);
				}
				cairo_fill(cr);
			}
		}
	}
	return (int)rx;
}

/* 多桌面的操作：只有原生模式（pomelo-compositor 的 pomelo_workspace_v1）有 */
static void ws_refresh(void)
{
	int n = 0, c = 0;
	if (native && pmwl_workspace_info(&n, &c)) { ws_n = n; ws_cur = c; }
	else ws_n = 0;
}

static void ws_goto_cb(const Arg *a) { if (native) pmwl_workspace_goto(a->i); }
static void ws_add_cb(const Arg *a) { (void)a; if (native) pmwl_workspace_add(); }
static void ws_overview_cb(const Arg *a) { (void)a; if (native) pmwl_workspace_overview(); }

/* 選單列上桌面指示的右鍵選單：切換到某桌面、新增、總覽 */
static void ws_bar_menu(int mon, int x)
{
	static MenuItem m[16];
	static char lb[10][48];
	int k = 0;
	for (int i = 0; i < ws_n && i < 10; i++) {
		char t[40];
		snprintf(t, sizeof t, _("桌面 %d"), i + 1);
		snprintf(lb[i], sizeof lb[i], "%s%s", i == ws_cur ? "✓ " : "", t);
		m[k++] = (MenuItem){ lb[i], i == ws_cur ? pm_menu_off : ws_goto_cb, { .i = i } };
	}
	m[k++] = (MenuItem){ NULL, NULL, {0} };
	m[k++] = (MenuItem){ N_("新增桌面"), ws_n < 10 ? ws_add_cb : pm_menu_off, {0} };
	m[k++] = (MenuItem){ N_("桌面總覽"), ws_overview_cb, {0} };
	popup(m, k, mons[mon].x + x, mons[mon].y + bar_h);
}

static void draw_bar_on(Window bwin, int mon)
{
	Paint p;
	int W = mons[mon].w;
	cairo_t *cr = pm_paint_begin(&p, bwin, W, bar_h);
	int rx = bar_paint(cr, mon, W, bwin == barwin);
	pm_paint_end(&p, cr, 0, 0);
	/* 系統匣圖示是真正的子視窗，放在網路圖示左邊（只在主要顯示器的選單列） */
	int s = tray_size();
	for (int i = ntray - 1; bwin == barwin && i >= 0; i--) {
		rx -= s + 6;
		XMoveResizeWindow(dpy, tray[i], rx, (bar_h - s) / 2, s, s);
	}
}

/* 每個螢幕的選單列；主要的最後畫（點擊時會先重畫被點的那條，位置才對） */
static void draw_bar(void)
{
	if (native) { wl_draw_bars(); return; }
	for (int i = 0; i < nxbars; i++) draw_bar_on(xbars[i], xbar_mon[i]);
	draw_bar_on(barwin, pmon);
}

/* 這個視窗是哪個螢幕的選單列；不是選單列回傳 -1 */
static int bar_mon(Window w)
{
	if (w == barwin) return pmon;
	for (int i = 0; i < nxbars; i++) if (xbars[i] == w) return xbar_mon[i];
	return -1;
}

/* ------------------------------------------------------------------ */
/* Dock                                                                */
/* ------------------------------------------------------------------ */

typedef struct {
	int pin;              /* Dock 固定項目的索引，-1 = 只是正在執行 */
	PmApp *app;
	char key[64], name[96];
	cairo_surface_t *icon;
	int count, visible;
} DockItem;

static DockItem items[64];
static int nitems, nfixed, dock_w;
static int trash_i = -1;              /* 垃圾桶在 Dock 最右邊，前面有分隔線 */
static int trash_full;
static cairo_surface_t *trash_icons[2];
static char trash_dir[PATH_MAX], trash_info_dir[PATH_MAX];

static int read_trash(void)
{
	int old = trash_full;
	trash_full = 0;
	DIR *d = opendir(trash_dir);
	struct dirent *e;
	while (d && (e = readdir(d)))
		if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) { trash_full = 1; break; }
	if (d) closedir(d);
	return old != trash_full;
}

static cairo_surface_t *trash_icon(void)
{
	static int loaded_size;
	if (loaded_size != dock_icon) {
		for (int i = 0; i < 2; i++) if (trash_icons[i]) cairo_surface_destroy(trash_icons[i]);
		trash_icons[0] = pm_icon_load("user-trash", dock_icon * 2);
		trash_icons[1] = pm_icon_load("user-trash-full", dock_icon * 2);
		if (!trash_icons[1]) trash_icons[1] = pm_icon_load("user-trash", dock_icon * 2);
		loaded_size = dock_icon;
	}
	return trash_icons[trash_full];
}

static int item_matches(DockItem *it, Win *x)
{
	if (it->app) return x->app == it->app;
	return !x->app && !strcmp(it->key, x->cls[0] ? x->cls : x->title);
}

static int item_x(int i)
{
	int napps = trash_i >= 0 ? trash_i : nitems;
	int x = 10 + i * (dock_icon + 8);
	if (i >= nfixed && nfixed && napps > nfixed) x += 14;   /* 固定項目與執行中程式之間的分隔線 */
	if (i == trash_i) x += 14;                              /* 垃圾桶前的分隔線 */
	return x;
}

static void dock_layout(void)
{
	nitems = 0;
	for (int i = 0; i < npins; i++) {
		DockItem *it = &items[nitems++];
		memset(it, 0, sizeof *it);
		it->pin = i;
		it->app = pins[i].app;
		it->icon = pins[i].icon;
		snprintf(it->name, sizeof it->name, "%s", it->app->name);
	}
	nfixed = nitems;
	for (int k = 0; k < nwins; k++) {
		Win *x = &wins[k];
		if (x->skip || !win_shown(x)) continue;
		DockItem *it = NULL;
		for (int i = 0; i < nitems && !it; i++)
			if (item_matches(&items[i], x))
				it = &items[i];
		if (!it && nitems < (int)LEN(items)) {
			it = &items[nitems++];
			memset(it, 0, sizeof *it);
			it->pin = -1;
			it->app = x->app;
			snprintf(it->key, sizeof it->key, "%s", x->cls[0] ? x->cls : x->title);
			snprintf(it->name, sizeof it->name, "%s", win_app_name(x));
		}
		if (!it) continue;
		it->count++;
		if (!x->hidden) it->visible++;
		if (!it->icon && x->icon) it->icon = x->icon;
	}
	trash_i = -1;
	if (nitems < (int)LEN(items)) {
		DockItem *it = &items[nitems];
		memset(it, 0, sizeof *it);
		it->pin = -2;
		it->icon = trash_icon();
		snprintf(it->name, sizeof it->name, "%s", _("垃圾桶"));
		trash_i = nitems++;
	}
	dock_w = item_x(MAX(nitems - 1, 0)) + dock_icon + 10;
}

static void dock_update(void);
static void dock_paint(cairo_t *cr, int H, int argb);

static void draw_dock(void)
{
	if (!dock_show || !dock_visible)
		return;
	/* 釘選程式重新載入、程式清單重新掃描、視窗換了圖示，都會釋放舊的圖示；items[] 要每次重新對應，
	 * 不然會畫到已經釋放的圖示而當掉（0.22 以前改設定時偶爾會這樣） */
	int old_w = dock_w;
	dock_layout();
	if (dock_w != old_w) { dock_update(); return; }
	if (native) { wl_draw_dock(); return; }
	int H = dock_h();
	Paint p;
	cairo_t *cr = pm_paint_begin(&p, dockwin, dock_w, H);
	dock_paint(cr, H, 0);
	pm_paint_end(&p, cr, 0, 0);
}

/* Dock 的內容；argb：圓角外面透明（原生視窗沒有 Shape，X 版靠 pm_shape_round 裁） */
/* ---- 拖曳 Dock 上固定的程式：左右拖＝重新排列，拖出 Dock＝移除（放開時才生效） ---- */
static struct {
	int st;              /* 0 沒有、1 按住（還沒動）、2 拖曳中 */
	int item, x0, y0, x, y;
	int to, out;         /* 放開後的位置（固定項目的第幾個）；拖到 Dock 外面了 */
	int left;            /* 原生 Wayland：游標離開了 Dock 的視窗（有的 compositor 不會讓按住的游標留在原視窗裡） */
} dd;

/* 拖曳中，第 i 個項目要畫在哪（不是固定項目的照舊）；被拖的那個跟著游標 */
static int dock_draw_x(int i)
{
	if (dd.st != 2 || i >= nfixed) return item_x(i);
	if (i == dd.item) return dd.x - dock_icon / 2;
	int j = i - (i > dd.item);                  /* 拿掉被拖的那個之後的順序 */
	if (!dd.out && j >= dd.to) j++;             /* 讓出放開後的位置 */
	return item_x(0) + j * (dock_icon + 8);
}

static void dock_paint(cairo_t *cr, int H, int argb)
{
	if (argb) {
		cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
		cairo_paint(cr);
		cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
		pm_rrect(cr, 0, 0, dock_w, H, 16, 16);
		pm_rgb(cr, T->dock_line);
		cairo_fill(cr);
	} else {
		pm_rgb(cr, T->dock_line);
		cairo_paint(cr);
	}
	pm_rrect(cr, 1, 1, dock_w - 2, H - 2, 15, 15);
	pm_rgb(cr, T->dock);
	cairo_fill(cr);
	pm_rtl_begin(cr, dock_w);   /* RTL：Dock 的程式由右往左排 */
	int napps = trash_i >= 0 ? trash_i : nitems;
	pm_rgba(cr, 0x000000, pm_dark ? 0.5 : 0.18);
	if (napps > nfixed && nfixed) {
		cairo_rectangle(cr, item_x(nfixed) - 11, 10, 1, H - 20);
		cairo_fill(cr);
	}
	if (trash_i > 0) {
		cairo_rectangle(cr, item_x(trash_i) - 11, 10, 1, H - 20);
		cairo_fill(cr);
	}
	for (int i = 0; i < nitems; i++) {
		DockItem *it = &items[i];
		double x = dock_draw_x(i), y = 6, s = dock_icon;
		int lifted = dd.st == 2 && i == dd.item;
		if (it->icon) {
			cairo_save(cr);
			cairo_translate(cr, x, y);
			double k = s / cairo_image_surface_get_width(it->icon);
			cairo_scale(cr, k, k);
			cairo_set_source_surface(cr, it->icon, 0, 0);
			cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
			cairo_paint_with_alpha(cr, lifted ? (dd.out ? 0.45 : 0.85) : 1.0);
			cairo_restore(cr);
		} else {
			/* 沒有圖示時：灰色圓角方塊 + 首字 */
			cairo_pattern_t *gr = cairo_pattern_create_linear(0, y, 0, y + s);
			cairo_pattern_add_color_stop_rgb(gr, 0, 0.62, 0.62, 0.66);
			cairo_pattern_add_color_stop_rgb(gr, 1, 0.45, 0.45, 0.49);
			pm_rrect(cr, x + 2, y + 2, s - 4, s - 4, 11, 11);
			cairo_set_source(cr, gr);
			cairo_fill(cr);
			cairo_pattern_destroy(gr);
			char ch[8] = { 0 };
			const unsigned char *n = (const unsigned char *)it->name;
			int len = n[0] >= 0xf0 ? 4 : n[0] >= 0xe0 ? 3 : n[0] >= 0xc0 ? 2 : 1;
			memcpy(ch, n, MIN(len, (int)strlen(it->name)));
			if (len == 1) ch[0] = (char)toupper((unsigned char)ch[0]);
			pm_font(cr, s * 0.45, 1);
			pm_rgb(cr, 0xffffff);
			pm_text(cr, x + (s - pm_textw(cr, ch)) / 2, y + s / 2, ch);
		}
		if (it->count) {
			cairo_arc(cr, x + s / 2, H - 5, 2, 0, 2 * M_PI);
			pm_rgb(cr, T->bar_text);
			cairo_fill(cr);
		}
		if (lifted && dd.out) {   /* 拖到 Dock 外面：放開就從 Dock 移除，圖示角落打個叉 */
			cairo_arc(cr, x + s - 6, y + 8, 8, 0, 2 * M_PI);
			pm_rgb(cr, 0xff453a);
			cairo_fill(cr);
			pm_rgb(cr, 0xffffff);
			cairo_set_line_width(cr, 1.8);
			cairo_move_to(cr, x + s - 9.5, y + 4.5);
			cairo_line_to(cr, x + s - 2.5, y + 11.5);
			cairo_move_to(cr, x + s - 2.5, y + 4.5);
			cairo_line_to(cr, x + s - 9.5, y + 11.5);
			cairo_stroke(cr);
		}
	}
}

static void set_strut(Window w, int top, int bottom, int x1, int x2)
{
	long st[12] = { 0 };
	st[2] = top; st[3] = bottom;
	if (top) { st[8] = x1; st[9] = x2; }
	if (bottom) { st[10] = x1; st[11] = x2; }
	XChangeProperty(dpy, w, atom[NetWMStrutPartial], XA_CARDINAL, 32, PropModeReplace, (unsigned char *)st, 12);
	XChangeProperty(dpy, w, atom[NetWMStrut], XA_CARDINAL, 32, PropModeReplace, (unsigned char *)st, 4);
}

static void tip_hide(void)
{
	if (tip_item >= 0) { if (native) wl_tip_hide(); else XUnmapWindow(dpy, tipwin); }
	tip_item = -1;
}

static void dock_update(void)
{
	if (!dock_show)
		return;
	dock_layout();
	if (native) { wl_dock_update(); return; }
	Rect *P = &mons[dmon];
	int H = dock_h();
	XMoveResizeWindow(dpy, dockwin, P->x + (P->w - dock_w) / 2, P->y + P->h - H - dock_gap(), dock_w, H);
	pm_shape_round(dockwin, dock_w, H, 16, 16);
	draw_dock();
}

static void dock_set_visible(int v)
{
	hide_at = 0;
	if (v == dock_visible)
		return;
	if (!dock_show) v = 0;
	dock_visible = v;
	if (v) {
		if (native) wl_dock_show(); else XMapRaised(dpy, dockwin);
		draw_dock();
	} else {
		tip_hide();
		if (native) wl_dock_hide(); else XUnmapWindow(dpy, dockwin);
	}
}

/* 提示框的大小與內容（X 與原生共用；argb：圓角外透明） */
static void tip_measure(int i, int *w, int *h)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *m = cairo_create(s);
	pm_font(m, pm_size, 0);
	*w = (int)pm_textw(m, items[i].name) + 24;
	*h = 26;
	cairo_destroy(m);
	cairo_surface_destroy(s);
}
static void tip_paint(cairo_t *cr, int i, int w, int h, int argb)
{
	if (argb) {
		cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
		cairo_paint(cr);
		cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
		pm_rrect(cr, 0, 0, w, h, 7, 7);
		pm_rgb(cr, T->menu);
		cairo_fill(cr);
	} else {
		pm_rgb(cr, T->menu);
		cairo_paint(cr);
	}
	pm_font(cr, pm_size, 0);
	pm_rgb(cr, T->menu_text);
	pm_text(cr, 12, h / 2.0, items[i].name);
}

/* 提示框要對準的圖示 x（RTL 時 Dock 鏡射，畫面上的位置是反過來的） */
int tip_item_x(int i) { return pm_is_rtl() ? dock_w - item_x(i) - dock_icon : item_x(i); }

static void tip_show(int i)
{
	if (i == tip_item)
		return;
	if (i < 0) { tip_hide(); return; }
	tip_item = i;
	int w, h;
	tip_measure(i, &w, &h);
	if (native) { wl_tip_show(i, w, h); return; }
	Rect *P = &mons[dmon];
	int dx = P->x + (P->w - dock_w) / 2 + tip_item_x(i) + dock_icon / 2 - w / 2;
	int dy = P->y + P->h - dock_h() - dock_gap() - h - 8;
	dx = MAX(P->x + 4, MIN(dx, P->x + P->w - w - 4));
	XMoveResizeWindow(dpy, tipwin, dx, dy, w, h);
	pm_shape_round(tipwin, w, h, 7, 7);
	XMapRaised(dpy, tipwin);
	Paint p;
	cairo_t *cr = pm_paint_begin(&p, tipwin, w, h);
	tip_paint(cr, i, w, h, 0);
	pm_paint_end(&p, cr, 0, 0);
}

static int dock_hit(int x)
{
	for (int i = 0; i < nitems; i++)
		if (x >= item_x(i) - 4 && x < item_x(i) + dock_icon + 4)
			return i;
	return -1;
}

/* 這個 Dock 項目的視窗，依最近使用排序 */
static int item_windows(DockItem *it, Win **out, int max)
{
	int n = 0;
	for (int k = 0; k < nwins && n < max; k++)
		if (!wins[k].skip && win_shown(&wins[k]) && item_matches(it, &wins[k]))
			out[n++] = &wins[k];
	for (int i = 1; i < n; i++)
		for (int j = i; j > 0 && mru_rank(out[j]->w) < mru_rank(out[j - 1]->w); j--) {
			Win *t = out[j]; out[j] = out[j - 1]; out[j - 1] = t;
		}
	return n;
}

static void open_trash(const Arg *a)
{
	(void)a;
	if (fork() == 0) {
		if (dpy) close(ConnectionNumber(dpy));
		setsid();
		execlp("pomelo-files", "pomelo-files", trash_dir, (char *)NULL);
		_exit(127);
	}
}

static void empty_trash(const Arg *a)
{
	(void)a;
	if (fork() == 0) {
		if (dpy) close(ConnectionNumber(dpy));
		setsid();
		execlp("sh", "sh", "-c", "rm -rf -- \"$1\"/* \"$1\"/.[!.]* \"$2\"/*", "sh", trash_dir, trash_info_dir, (char *)NULL);
		_exit(127);
	}
}

static void ask_empty_trash(const Arg *a)
{
	(void)a;
	MenuItem m[] = { { _("清空垃圾桶（無法復原）"), empty_trash, {0} }, { NULL, NULL, {0} }, { _("取消"), NULL, {0} } };
	Rect *P = &mons[dmon];
	int x = P->x + (P->w - dock_w) / 2 + item_x(trash_i);
	popup(m, LEN(m), x - 60, P->y + P->h - dock_h() - dock_gap() - 80);
}

static void dock_click(int i)
{
	DockItem *it = &items[i];
	if (it->pin == -2) { open_trash(NULL); return; }
	Win *v[64];
	int n = item_windows(it, v, 64);
	if (!n) {
		if (it->app) pm_app_launch(it->app);
		return;
	}
	/* 已在用這個程式：輪到最久沒用的那個視窗；否則叫出最近用的 */
	Win *x = NULL;
	if (active && v[0]->w == active && !v[0]->hidden) {
		if (n > 1) x = v[n - 1];
	} else {
		for (int k = 0; k < n && !x; k++)
			if (!v[k]->hidden) x = v[k];
		if (!x) x = v[0];
	}
	if (x) activate(x->w);
}

/* 右鍵選單：視窗清單、開新視窗、保留在 Dock / 從 Dock 移除、結束 */
static Window menu_wins[16];
static DockItem menu_it;

static void menu_activate(const Arg *a) { activate(menu_wins[a->i]); }
static void menu_new(const Arg *a) { (void)a; if (menu_it.app) pm_app_launch(menu_it.app); }
static void menu_quit(const Arg *a)
{
	(void)a;
	Win *v[64];
	int n = item_windows(&menu_it, v, 64);
	for (int k = 0; k < n; k++) {
		if (native) pmwl_toplevel_do((unsigned)v[k]->w, PMWL_TL_CLOSE);
		else pm_send(pm_root, v[k]->w, atom[NetCloseWindow], CurrentTime, 2, 0);
	}
}
static void menu_pin(const Arg *a)
{
	(void)a;
	if (!menu_it.app || npins >= (int)LEN(pins)) return;
	snprintf(pins[npins].id, sizeof pins[0].id, "%s", menu_it.app->id);
	pins[npins].app = menu_it.app;
	pins[npins].icon = NULL;
	npins++;
	save_pins();
}
static void menu_unpin(const Arg *a)
{
	(void)a;
	int i = menu_it.pin;
	if (i < 0 || i >= npins) return;
	if (pins[i].icon) cairo_surface_destroy(pins[i].icon);
	memmove(&pins[i], &pins[i + 1], (npins - i - 1) * sizeof *pins);
	npins--;
	save_pins();
}

static Window ws_menu_win;
static void ws_dockmove_cb(const Arg *a) { if (native) pmwl_workspace_move_window((unsigned)ws_menu_win, a->i, 0); }
static void ws_docksticky_cb(const Arg *a) { (void)a; if (native) pmwl_workspace_sticky((unsigned)ws_menu_win, 2); }

static void dock_menu(int i, int rx)
{
	static char labels[16][80];
	if (items[i].pin == -2) {   /* 垃圾桶 */
		MenuItem t[3];
		int k = 0;
		t[k++] = (MenuItem){ N_("打開"), open_trash, {0} };
		if (trash_full) {
			t[k++] = (MenuItem){ NULL, NULL, {0} };
			t[k++] = (MenuItem){ N_("清空垃圾桶…"), ask_empty_trash, {0} };
		}
		int hgt = 10;
		for (int j = 0; j < k; j++) hgt += t[j].label ? 24 : 11;
		Rect *P = &mons[dmon];
		popup(t, k, rx - 40, P->y + P->h - dock_h() - dock_gap() - hgt - 6);
		return;
	}
	menu_it = items[i];
	Win *v[64];
	int n = item_windows(&menu_it, v, 64), k = 0;
	MenuItem m[40];
	for (int j = 0; j < n && j < 12; j++) {
		snprintf(labels[j], sizeof labels[j], "%s%s", v[j]->hidden ? "◦ " : "", v[j]->title[0] ? v[j]->title : menu_it.name);
		menu_wins[j] = v[j]->w;
		m[k++] = (MenuItem){ labels[j], menu_activate, { .i = j } };
	}
	if (k) m[k++] = (MenuItem){ NULL, NULL, {0} };
	if (menu_it.app) m[k++] = (MenuItem){ _("新視窗"), menu_new, {0} };
	/* 多桌面：把這個程式最近用的視窗移到某個桌面／在所有桌面顯示 */
	static char wlb[10][48];
	if (n && ws_n >= 2) {
		m[k++] = (MenuItem){ NULL, NULL, {0} };
		for (int j = 0; j < ws_n && j < 9 && k < 21; j++) {
			int here = v[0]->ws == j;
			char t[40];
			snprintf(t, sizeof t, _("移到桌面 %d"), j + 1);
			snprintf(wlb[j], sizeof wlb[j], "%s%s", here ? "✓ " : "", t);
			m[k++] = (MenuItem){ wlb[j], here ? pm_menu_off : ws_dockmove_cb, { .i = j } };
		}
		snprintf(wlb[9], sizeof wlb[9], "%s%s", v[0]->ws < 0 ? "✓ " : "", _("在所有桌面顯示"));
		m[k++] = (MenuItem){ wlb[9], ws_docksticky_cb, {0} };
		ws_menu_win = v[0]->w;
	}
	if (menu_it.pin >= 0) m[k++] = (MenuItem){ _("從 Dock 移除"), menu_unpin, {0} };
	else if (menu_it.app) m[k++] = (MenuItem){ _("保留在 Dock"), menu_pin, {0} };
	if (n) m[k++] = (MenuItem){ _("結束"), menu_quit, {0} };
	if (!k) return;
	int hgt = 10;
	for (int j = 0; j < k; j++) hgt += m[j].label ? 24 : 11;
	Rect *P = &mons[dmon];
	popup(m, k, rx - 40, P->y + P->h - dock_h() - dock_gap() - hgt - 6);
}

/* ------------------------------------------------------------------ */
/* 事件                                                                */
/* ------------------------------------------------------------------ */

static void place_bar(void);
static void draw_desktop(void);

/* 設定程式改了設定：重新套用 */
static void apply_settings(void)
{
	int old_icon = dock_icon, old_hide = dock_autohide, old_show = dock_show;
	/* 應用程式選單改過（系統設定會更新 apps.changed）：重新讀程式的名稱與圖示 */
	static char apps_stamp[32];
	const char *st = pm_conf_get("apps.changed", "");
	if (strcmp(st, apps_stamp)) { if (apps_stamp[0] || *st) rescan_apps(); snprintf(apps_stamp, sizeof apps_stamp, "%s", st); }
	load_settings();
	load_pins();
	if (dock_icon != old_icon)
		for (int i = 0; i < nwins; i++) read_icon(&wins[i]);
	if (!native) {
		XSetWindowBackground(dpy, barwin, T->bar);
		for (int i = 0; i < nxbars; i++) XSetWindowBackground(dpy, xbars[i], T->bar);
	}
	if (old_hide != dock_autohide || old_show != dock_show) {
		dock_visible = -1;   /* 強制更新（place_bar 會重新擺 hots） */
		dock_set_visible(dock_show && !dock_autohide);
	}
	place_bar();
	for (int i = 0; !native && i < ntray; i++) XClearArea(dpy, tray[i], 0, 0, 0, 0, True);   /* 系統匣換背景 */
	draw_desktop();
}

enum { WIN_PLAIN, WIN_INPUT, WIN_ROUND };   /* make_dock_window 的 kind */
static Window make_dock_window(int x, int y, int w, int h, long mask, int kind);

/* 桌布：pomelo-wm 畫在 root 的背景上，但 pomelo-compositor 內嵌的 XWayland 沒有 root 可以顯示，
 * 所以 root 上有 _POMELO_COMPOSITOR 時改由這裡建一張蓋滿 X 螢幕的 _NET_WM_WINDOW_TYPE_DESKTOP
 * 視窗來畫，compositor 會把它壓在最底層、不給焦點（見 pomelo-compositor 的 pomelo_restack）。
 * 用 override_redirect，才不會被列進 _NET_CLIENT_LIST 跑到 Dock 上。畫法跟 pomelo-wm 的
 * draw_wallpaper() 一樣，那邊改了這裡要一起改。_XROOTPMAP_ID 照樣掛在 root，搜尋/鎖定畫面
 * 要拿它來做模糊背景。 */
static Window deskwin;
static Pixmap deskpm;

static void draw_desktop(void)
{
	if (native) { wl_draw_desktop(); return; }
	static int on = -1, last_mode = -1, last_dark = -1, last_w, last_h;
	static char last_wp[PATH_MAX];
	if (on <= 0) on = pm_under_compositor();   /* 沒看到標記的話之後每次都再看一次 */
	if (!on) return;
	const char *wp = pm_conf_get("desktop.wallpaper", "gradient");
	int mode = pm_conf_int("desktop.wallpaper_mode", 0);
	if (!strcmp(wp, "none")) {
		if (deskwin) XUnmapWindow(dpy, deskwin);
		last_wp[0] = 0;
		return;
	}
	/* 設定一改就會呼叫到這裡，桌布相關的沒變就不要重新載入圖片 */
	if (deskwin && !strcmp(wp, last_wp) && mode == last_mode && pm_dark == last_dark && sw == last_w && sh == last_h)
		return;
	snprintf(last_wp, sizeof last_wp, "%s", wp);
	last_mode = mode; last_dark = pm_dark; last_w = sw; last_h = sh;

	Pixmap pm = XCreatePixmap(dpy, pm_root, sw, sh, DefaultDepth(dpy, scr));
	cairo_surface_t *s = cairo_xlib_surface_create(dpy, pm, DefaultVisual(dpy, scr), sw, sh);
	cairo_t *cr = cairo_create(s);
	pm_rgb(cr, 0x000000);
	cairo_paint(cr);
	for (int i = 0; i < nmons; i++) {
		Rect m = mons[i];
		cairo_save(cr);
		cairo_rectangle(cr, m.x, m.y, m.w, m.h);
		cairo_clip(cr);
		cairo_translate(cr, m.x, m.y);
		cairo_surface_t *img = pm_desktop_image(m.w, m.h);   /* 圖片或 Pomelo 漸層（libpomelo，啟動器也用同一個） */
		if (img) {
			cairo_set_source_surface(cr, img, 0, 0);
			cairo_paint(cr);
			cairo_surface_destroy(img);
		}
		cairo_restore(cr);
	}
	cairo_destroy(cr);
	cairo_surface_flush(s);
	cairo_surface_destroy(s);

	if (!deskwin) {
		XSetWindowAttributes wa = { .override_redirect = True, .event_mask = ButtonPressMask };   /* 右鍵選單 */
		deskwin = XCreateWindow(dpy, pm_root, 0, 0, sw, sh, 0, CopyFromParent, InputOutput, CopyFromParent,
		                        CWOverrideRedirect | CWEventMask, &wa);
		Atom t = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
		XChangeProperty(dpy, deskwin, atom[NetWMWindowType], XA_ATOM, 32, PropModeReplace, (unsigned char *)&t, 1);
		XClassHint ch = { "pomelo-desktop", "Pomelo-desktop" };
		XSetClassHint(dpy, deskwin, &ch);
		XStoreName(dpy, deskwin, "pomelo-desktop");
	}
	XMoveResizeWindow(dpy, deskwin, 0, 0, sw, sh);
	XSetWindowBackgroundPixmap(dpy, deskwin, pm);
	XClearWindow(dpy, deskwin);
	XMapWindow(dpy, deskwin);
	XSetWindowBackgroundPixmap(dpy, pm_root, pm);
	Atom rp = XInternAtom(dpy, "_XROOTPMAP_ID", False), ep = XInternAtom(dpy, "ESETROOT_PMAP_ID", False);
	XChangeProperty(dpy, pm_root, rp, XA_PIXMAP, 32, PropModeReplace, (unsigned char *)&pm, 1);
	XChangeProperty(dpy, pm_root, ep, XA_PIXMAP, 32, PropModeReplace, (unsigned char *)&pm, 1);
	if (deskpm) XFreePixmap(dpy, deskpm);
	deskpm = pm;
}

/* 每個螢幕底邊 2 點高的感應區：別的螢幕的 → 把 Dock 搬過去；Dock 所在的 → 自動隱藏時叫出 Dock */
static void place_hots(void)
{
	if (native) { wl_place_hots(); return; }
	while (nhots < nmons && nhots < (int)LEN(hots)) {
		hots[nhots] = make_dock_window(0, 0, 1, 1, EnterWindowMask, WIN_INPUT);
		nhots++;
	}
	for (int i = 0; i < nhots; i++) {
		int want = i < nmons && dock_show && (i != dmon || dock_autohide);
		if (!want) { XUnmapWindow(dpy, hots[i]); continue; }
		Rect *M = &mons[i];
		XMoveResizeWindow(dpy, hots[i], M->x, M->y + M->h - 2, M->w, 2);
		XMapRaised(dpy, hots[i]);
	}
}

static void place_dock(void)
{
	if (native) { wl_place_dock(); return; }
	Rect *P = &mons[dmon];
	if (dock_show && !dock_autohide)
		set_strut(dockwin, 0, sh - (P->y + P->h) + dock_h() + 8, P->x, P->x + P->w - 1);
	else
		set_strut(dockwin, 0, 0, 0, 0);
	place_hots();
	dock_update();
}

static void place_bar(void)
{
	/* Dock 預設在主要顯示器；換了主要顯示器、或它待的螢幕拔掉了就回主要顯示器 */
	if (dmon < 0 || dmon >= nmons || pmon != last_pmon) dmon = pmon;
	last_pmon = pmon;
	if (native) { wl_place_bar(); return; }
	Rect *P = &mons[pmon];
	XMoveResizeWindow(dpy, barwin, P->x, P->y, P->w, bar_h);
	set_strut(barwin, P->y + bar_h, 0, P->x, P->x + P->w - 1);
	/* 其他螢幕的選單列：個數跟著螢幕變 */
	int want = 0;
	for (int i = 0; i < nmons && want < (int)LEN(xbars); i++) {
		if (i == pmon) continue;
		if (want == nxbars) {
			xbars[nxbars++] = make_dock_window(mons[i].x, mons[i].y, mons[i].w, bar_h, ExposureMask | ButtonPressMask, WIN_PLAIN);
			XMapWindow(dpy, xbars[want]);
		}
		xbar_mon[want] = i;
		XMoveResizeWindow(dpy, xbars[want], mons[i].x, mons[i].y, mons[i].w, bar_h);
		set_strut(xbars[want], mons[i].y + bar_h, 0, mons[i].x, mons[i].x + mons[i].w - 1);
		want++;
	}
	while (nxbars > want) XDestroyWindow(dpy, xbars[--nxbars]);
	place_dock();
	draw_bar();
}

/* 選單列左上角的程式名稱選單：新視窗＋視窗操作 */
static PmApp *menu_app;
static void app_new_window(const Arg *a) { (void)a; if (menu_app) pm_app_launch(menu_app); }

static void app_name_menu(void)
{
	MenuItem m[LEN(app_menu) + 2];
	int k = 0;
	menu_app = NULL;
	for (int i = 0; i < nwins; i++)
		if (wins[i].w == active) menu_app = wins[i].app;
	if (menu_app) {
		m[k++] = (MenuItem){ N_("新視窗"), app_new_window, {0} };
		m[k++] = (MenuItem){ NULL, NULL, {0} };
	}
	for (unsigned i = 0; i < LEN(app_menu); i++) m[k++] = app_menu[i];
	popup(m, k, mons[bmon].x + app_x0, mons[bmon].y + bar_h);
}

/* 系統選單：使用者、電量、鎖定、睡眠、登出、重新開機、關機 */
static void system_menu(void)
{
	static char who[128], batt[96];
	struct passwd *pw = getpwuid(getuid());
	char full[96] = "";
	if (pw && pw->pw_gecos) { snprintf(full, sizeof full, "%s", pw->pw_gecos); full[strcspn(full, ",")] = 0; }
	snprintf(who, sizeof who, "%s", full[0] ? full : pw ? pw->pw_name : "");
	MenuItem m[12];
	int k = 0;
	m[k++] = (MenuItem){ who, NULL, {0} };
	int charging, cap = battery_level(&charging);
	if (cap >= 0) {
		snprintf(batt, sizeof batt, charging ? _("電量 %d%%（充電中）") : _("電量 %d%%"), cap);
		m[k++] = (MenuItem){ batt, NULL, {0} };
	}
	m[k++] = (MenuItem){ NULL, NULL, {0} };
	m[k++] = (MenuItem){ N_("鎖定螢幕"), spawn, { .s = "pomelo-lock" } };
	m[k++] = (MenuItem){ N_("睡眠"), spawn, { .s = "systemctl suspend" } };
	m[k++] = (MenuItem){ NULL, NULL, {0} };
	m[k++] = (MenuItem){ N_("登出…"), power, { .i = 0 } };
	m[k++] = (MenuItem){ N_("重新開機…"), power, { .i = 1 } };
	m[k++] = (MenuItem){ N_("關機…"), power, { .i = 2 } };
	popup(m, k, mons[bmon].x + sys_x1 - 200, mons[bmon].y + bar_h);
}

/* 輸入法選單：版本、切換中／英、設定 */
static void player_menu(void)
{
	static char label[600];
	if (play_artist[0]) snprintf(label, sizeof label, "%s — %s", play_title, play_artist);
	else snprintf(label, sizeof label, "%s", play_title[0] ? play_title : _("影音播放器"));
	/* 太長的歌名截短，選單才不會比螢幕還寬 */
	if (strlen(label) > 90) { size_t k = 87; while (k && ((unsigned char)label[k] & 0xc0) == 0x80) k--; strcpy(label + k, "…"); }
	MenuItem m[] = {
		{ label, spawn, { .s = "pomelo-player" } },
		{ NULL, NULL, {0} },
		{ play_state == 1 ? N_("暫停") : N_("播放"), spawn, { .s = "pomelo-player --toggle" } },
		{ N_("下一首"), spawn, { .s = "pomelo-player --next" } },
		{ N_("上一首"), spawn, { .s = "pomelo-player --prev" } },
		{ NULL, NULL, {0} },
		{ N_("顯示播放器"), spawn, { .s = "pomelo-player" } },
	};
	popup(m, LEN(m), mons[bmon].x + play_x0 - 40, mons[bmon].y + bar_h);
}

/* 輸入法選單：啟用的輸入法（pomelo-input 寫在 root 的 _POMELO_INPUT_ENGINES，每行「id<Tab>字<Tab>名稱<Tab>目前這個」） */
static void input_menu(void)
{
	static char ver[160], label[8][128], cmd[8][96];
	char *t = pm_run("pomelo-input --version 2>/dev/null");
	snprintf(ver, sizeof ver, "%s", t && *t ? t : "pomelo-input");
	ver[strcspn(ver, "\n")] = 0;
	free(t);
	MenuItem m[16];
	int k = 0, ne = 0;
	m[k++] = (MenuItem){ ver, NULL, {0} };
	m[k++] = (MenuItem){ NULL, NULL, {0} };
	Atom a = XInternAtom(dpy, "_POMELO_INPUT_ENGINES", False), type;
	int fmt;
	unsigned long n, after;
	unsigned char *data = NULL;
	if (XGetWindowProperty(dpy, pm_root, a, 0, 1024, False, AnyPropertyType, &type, &fmt, &n, &after, &data) == Success && data) {
		char *save = NULL;
		for (char *l = strtok_r((char *)data, "\n", &save); l && ne < 8; l = strtok_r(NULL, "\n", &save)) {
			char *f[4] = { l, NULL, NULL, NULL };
			for (int i = 1; i < 4 && f[i - 1]; i++) { f[i] = strchr(f[i - 1], '\t'); if (f[i]) *f[i]++ = 0; }
			if (!f[3]) continue;
			/* 「\001」打勾（目前這個）、「\002」沒勾 */
			snprintf(label[ne], sizeof label[0], "%s%s　%s", atoi(f[3]) ? "\001" : "\002", f[1], _(f[2]));
			snprintf(cmd[ne], sizeof cmd[0], "pomelo-input --engine %s", f[0]);
			m[k++] = (MenuItem){ label[ne], spawn, { .s = cmd[ne] } };
			ne++;
		}
		XFree(data);
	}
	if (ne) m[k++] = (MenuItem){ NULL, NULL, {0} };
	m[k++] = (MenuItem){ N_("切換輸入法／英文"), spawn, { .s = "pomelo-input --toggle" } };
	m[k++] = (MenuItem){ N_("輸入法設定…"), spawn, { .s = "pomelo-language" } };
	popup(m, k, mons[bmon].x + im_x0 - 90, mons[bmon].y + bar_h);
}

/* 外接裝置選單：開啟、退出 */
static void media_menu(void)
{
	static char open_lab[8][192], eject_lab[8][192], open_cmd[8][600], eject_cmd[8][128];
	MenuItem m[2 * LEN(media) + 4];
	int k = 0;
	for (int i = 0; i < nmedia; i++) {
		/* 路徑放進單引號；路徑本身的單引號寫成 '\'' */
		char q[560], *o = q;
		for (const char *c = media[i].dir; *c && o < q + sizeof q - 5; c++) {
			if (*c == '\'') { memcpy(o, "'\\''", 4); o += 4; } else *o++ = *c;
		}
		*o = 0;
		snprintf(open_cmd[i], sizeof open_cmd[0], "pomelo-files '%s'", q);
		snprintf(eject_cmd[i], sizeof eject_cmd[0], "pomelo-automount --eject '%s'", media[i].dev);
		snprintf(open_lab[i], sizeof open_lab[0], _("開啟「%s」"), media[i].name);
		snprintf(eject_lab[i], sizeof eject_lab[0], _("退出「%s」"), media[i].name);
		if (k) m[k++] = (MenuItem){ NULL, NULL, {0} };
		m[k++] = (MenuItem){ open_lab[i], spawn, { .s = open_cmd[i] } };
		m[k++] = (MenuItem){ eject_lab[i], spawn, { .s = eject_cmd[i] } };
	}
	m[k++] = (MenuItem){ NULL, NULL, {0} };
	m[k++] = (MenuItem){ N_("儲存空間…"), spawn, { .s = "pomelo-storage --devices" } };
	popup(m, k, mons[bmon].x + media_x0, mons[bmon].y + bar_h);
}

static void open_sound(void)
{
	char cmd[128];
	snprintf(cmd, sizeof cmd, "pomelo-control-center --sound --at %d %d", mons[bmon].x + vol_x1 + 40, mons[bmon].y + bar_h + 6);
	pm_spawn(cmd);
}

/* 點時鐘：行事曆的迷你月曆與當天行程（沒裝 pomelo-calendar 就什麼都不做） */
static void open_calendar_popover(void)
{
	if (!pm_have("pomelo-calendar")) return;
	char cmd[96];
	snprintf(cmd, sizeof cmd, "pomelo-calendar --popover %d %d", mons[bmon].x + clk_x1 + 6, mons[bmon].y + bar_h + 6);
	pm_spawn(cmd);
}

static void open_control_center(void)
{
	char cmd[96];
	snprintf(cmd, sizeof cmd, "pomelo-control-center --at %d %d", mons[bmon].x + cc_x1 + 4, mons[bmon].y + bar_h + 6);
	pm_spawn(cmd);
}

/* 選單列被點（x 是選單列上的座標；各圖示的位置要先畫過才算得出來） */
static void bar_click(int mon, int x, int button, unsigned state, int x_root, int y_root)
{
	(void)state;
	int in_vol = vol_x1 && x >= vol_x0 && x < vol_x1, si = -1;
	for (int i = 0; i < nsni; i++) if (x >= sni_x0[i] && x < sni_x1[i]) si = i;
	if (si >= 0) {   /* 新式系統匣的圖示：交給程式（選單開在圖示下面） */
		sni_click(si, button, x_root, y_root, mons[mon].x + sni_x0[si], mons[mon].y + bar_h);
	} else if (in_vol && (button == 4 || button == 5)) {   /* 滾輪調音量 */
		pm_spawn(button == 4 ? "pactl set-sink-mute @DEFAULT_SINK@ 0; pactl set-sink-volume @DEFAULT_SINK@ +5%"
		                     : "pactl set-sink-volume @DEFAULT_SINK@ -5%");
	} else if (button == 3 && x < logo_x1) {
		static const MenuItem m[] = { { N_("編輯選單…"), spawn, {.s = "pomelo-theme --page menubar"} } };
		popup(m, LEN(m), mons[mon].x + 8, mons[mon].y + bar_h);
	} else if (button == 3 && rec_x1 && x >= rec_x0 && x < rec_x1) {   /* 錄影計時的右鍵選單 */
		static MenuItem m[6];
		m[0] = (MenuItem){ N_("停止錄影"), spawn, { .s = "pomelo-screenshot --stop" } };
		m[1] = (MenuItem){ rec_paused ? N_("繼續錄影") : N_("暫停錄影"), spawn, { .s = "pomelo-screenshot --pause" } };
		m[2] = (MenuItem){ NULL, NULL, {0} };
		m[3] = (MenuItem){ N_("在「檔案」中顯示錄影的資料夾"), spawn, { .s = "pomelo-screenshot --reveal" } };
		m[4] = (MenuItem){ N_("放棄並刪除這段錄影"), spawn, { .s = "pomelo-screenshot --discard" } };
		popup(m, 5, mons[mon].x + rec_x0, mons[mon].y + bar_h);
	} else if (ws_x1 && x >= ws_x0 && x < ws_x1 && (button == 4 || button == 5)) {   /* 滾輪切換桌面 */
		pmwl_workspace_step(button == 4 ? -1 : 1);
	} else if (ws_x1 && x >= ws_x0 && x < ws_x1 && button == 3) {
		ws_bar_menu(mon, ws_x0);
	} else if (button != 1) {
		return;
	} else if (ws_x1 && x >= ws_x0 && x < ws_x1) {
		if (x < ws_ov_x1) pmwl_workspace_overview();
		else for (int i = 0; i < ws_n; i++) if (ws_dot_x[i] && x >= ws_dot_x[i] && x < ws_dot_x[i] + 17) pmwl_workspace_goto(i);
	} else if (x < logo_x1) {
		logo_menu();
	} else if (x >= app_x0 && x < app_x1 && active) {
		app_name_menu();
	} else if (x >= sys_x0 && x < sys_x1) {
		system_menu();
	} else if (in_vol) {
		open_sound();
	} else if (clk_x1 && x >= clk_x0 - 4 && x < clk_x1 + 4) {
		open_calendar_popover();
	} else if (x >= cc_x0 && x < cc_x1) {
		open_control_center();
	} else if (media_x1 && x >= media_x0 && x < media_x1) {
		media_menu();
	} else if (x >= net_x0 && x < net_x1) {
		pm_spawn("pomelo-network");
	} else if (rec_x1 && x >= rec_x0 && x < rec_x1) {
		pm_spawn("pomelo-screenshot --stop");
	} else if (play_x1 && x >= play_x0 && x < play_x1) {
		player_menu();
	} else if (im_x1 && x >= im_x0 && x < im_x1) {
		input_menu();
	}
}

/* Dock 被點（x 是 Dock 上的座標） */
static void dock_press(int x, int button, unsigned state, int x_root)
{
	dock_layout();   /* items[].app 可能在重新掃描程式清單後失效 */
	int i = dock_hit(x);
	tip_hide();
	if (i < 0) return;
	/* 一般點擊：切到已開的視窗（跟 macOS 一樣）；Ctrl／Shift＋點擊或中鍵：開新視窗 */
	if (button == 1 && (state & (ControlMask | ShiftMask)) && items[i].app) pm_app_launch(items[i].app);
	else if (button == 1) dock_click(i);
	else if (button == 2 && items[i].app) pm_app_launch(items[i].app);
	else if (button == 3) dock_menu(i, x_root);
}

/* 左鍵按下：固定的程式先記著，放開沒動才是點擊；拖動就是重新排列／拖出去移除。其他按法照舊 */
static void dock_down(int x, int y, int button, unsigned state, int x_root)
{
	dock_layout();
	int i = dock_hit(x);
	if (button == 1 && !(state & (ControlMask | ShiftMask)) && i >= 0) {
		memset(&dd, 0, sizeof dd);
		dd.st = 1; dd.item = i; dd.x0 = dd.x = x; dd.y0 = dd.y = y;
		tip_hide();
		return;
	}
	dd.st = 0;
	dock_press(x, button, state, x_root);
}

/* 拖曳中 */
static void dock_move(int x, int y)
{
	if (!dd.st) return;
	dd.x = x; dd.y = y;
	if (dd.st == 1) {
		if (abs(x - dd.x0) <= 6 && abs(y - dd.y0) <= 6) return;
		if (dd.item >= nfixed || items[dd.item].pin < 0) { dd.st = 1; return; }   /* 沒固定的程式、垃圾桶不能拖 */
		dd.st = 2;
	}
	tip_hide();
	dd.out = dd.left || y < -dock_icon / 2 || y > dock_h() + dock_icon / 2 || x < -dock_icon || x > dock_w + dock_icon;
	dd.to = CLAMP((x - item_x(0) + (dock_icon + 8) / 2) / (dock_icon + 8), 0, MAX(nfixed - 1, 0));
	draw_dock();
}

static void dock_up(int x, int y, int in_dock)
{
	if (!dd.st) return;
	if (in_dock) dock_move(x, y);
	else if (dd.st == 2) dd.out = 1;   /* 在 Dock 外面放開（原生 Wayland：事件是別的視窗送來的） */
	int st = dd.st, item = dd.item, to = dd.to, out = dd.out, x0 = dd.x0;
	dd.st = 0;
	if (st == 1) { dock_press(x0, 1, 0, x0); return; }   /* 沒拖動：就是點一下 */
	if (item < 0 || item >= npins) { draw_dock(); return; }
	if (out) {
		if (pins[item].icon) cairo_surface_destroy(pins[item].icon);
		memmove(&pins[item], &pins[item + 1], (npins - item - 1) * sizeof *pins);
		npins--;
		save_pins();
	} else if (to != item) {
		Pin t = pins[item];
		if (to > item) memmove(&pins[item], &pins[item + 1], (to - item) * sizeof *pins);
		else memmove(&pins[to + 1], &pins[to], (item - to) * sizeof *pins);
		pins[to] = t;
		save_pins();
	}
	dock_update();
}

/* 滑鼠碰到某個螢幕底邊的感應區 */
static void hot_enter(int hi)
{
	if (hi != dmon) {   /* 滑鼠到了別的螢幕的底邊：Dock 搬過去 */
		tip_hide();
		dmon = hi;
		place_dock();
		if (dock_autohide) { dock_set_visible(1); hide_at = pm_now_ms() + 1000; }
	} else if (dock_autohide) {
		dock_set_visible(1);
		hide_at = pm_now_ms() + 1000;   /* 滑鼠沒移進 Dock 就再收起來 */
	}
}

static void handle(XEvent *ev)
{
	switch (ev->type) {
	case Expose:
		if (ev->xexpose.count) break;
		if (bar_mon(ev->xexpose.window) >= 0) draw_bar_on(ev->xexpose.window, bar_mon(ev->xexpose.window));
		else if (ev->xexpose.window == dockwin) draw_dock();
		break;
	case ButtonPress: {
		XButtonEvent *e = &ev->xbutton;
		if (deskwin && e->window == deskwin) {   /* 桌面（Wayland 工作階段）：右鍵選單 */
			if (e->button == Button3) pm_desktop_menu(e->x_root, e->y_root);
			break;
		}
		if (bar_mon(e->window) >= 0) {
			draw_bar_on(e->window, bar_mon(e->window));   /* 算出這條選單列上各個圖示的位置 */
			bar_click(bar_mon(e->window), (int)pm_rtl_x(mons[bar_mon(e->window) < 0 ? 0 : bar_mon(e->window)].w, e->x), (int)e->button, e->state, e->x_root, e->y_root);
		} else if (e->window == dockwin) {
			dock_down((int)pm_rtl_x(dock_w, e->x), e->y, (int)e->button, e->state, e->x_root);
		}
		break;
	}
	case ButtonRelease:
		if (ev->xbutton.window == dockwin && ev->xbutton.button == Button1) dock_up((int)pm_rtl_x(dock_w, ev->xbutton.x), ev->xbutton.y, 1);
		break;
	case MotionNotify:
		if (ev->xmotion.window == dockwin) {
			if (dd.st) dock_move((int)pm_rtl_x(dock_w, ev->xmotion.x), ev->xmotion.y);
			else tip_show(dock_hit((int)pm_rtl_x(dock_w, ev->xmotion.x)));
		}
		break;
	case EnterNotify: {
		int hi = -1;
		for (int i = 0; i < nhots && i < nmons; i++) if (ev->xcrossing.window == hots[i]) hi = i;
		if (hi >= 0) hot_enter(hi);
		else if (dock_autohide && ev->xcrossing.window == dockwin) hide_at = 0;
		break;
	}
	case LeaveNotify:
		if (ev->xcrossing.window == dockwin) {
			tip_hide();
			if (dock_autohide && ev->xcrossing.mode == NotifyNormal)
				hide_at = pm_now_ms() + 400;
		}
		break;
	case ClientMessage:
		/* 程式要求把圖示放進系統匣 */
		if (ev->xclient.window == tray_owner && ev->xclient.message_type == atom[TrayOpcode] &&
		    ev->xclient.data.l[1] == 0) {
			tray_dock((Window)ev->xclient.data.l[2]);
			draw_bar();
		}
		break;
	case DestroyNotify:
		tray_remove(ev->xdestroywindow.window);
		draw_bar();
		break;
	case ReparentNotify:
		if (ev->xreparent.parent != barwin) { tray_remove(ev->xreparent.window); draw_bar(); }
		break;
	case SelectionClear:
		/* 其他程式搶走了系統匣 */
		if (ev->xselectionclear.selection == a_tray_sel) tray_owner = None;
		break;
	case PropertyNotify: {
		XPropertyEvent *e = &ev->xproperty;
		if (pm_conf_changed(dpy, ev)) { apply_settings(); break; }
		if (e->window == pm_root) {
			if (e->atom == atom[NetClientList] || e->atom == atom[WlClients]) { update_wins(); dock_update(); draw_bar(); }
			else if (e->atom == atom[PomeloSpawn]) { if (e->state == PropertyNewValue) run_spawns(); }
			else if (e->atom == atom[NetActiveWindow] || e->atom == atom[WlActive]) { update_active(); st_tick(); draw_bar(); }
			else {
				static Atom a_mode, a_rec, a_ps;
				if (!a_ps) a_ps = XInternAtom(dpy, "_POMELO_PLAYER_STATE", False);
				if (!a_mode) a_mode = XInternAtom(dpy, "_POMELO_INPUT_MODE", False);
				if (!a_rec) a_rec = XInternAtom(dpy, "_POMELO_RECORDING", False);
				if (e->atom == a_mode || e->atom == a_rec || e->atom == a_ps) draw_bar();
			}
			break;
		}
		Win *x = find_win(e->window);
		if (!x) break;
		if (e->atom == XA_WM_NAME || e->atom == atom[NetWMName]) {
			pm_title(x->w, x->title, sizeof x->title);
			if (x->w == active) draw_bar();
		} else if (e->atom == atom[NetWMIcon]) {
			read_icon(x);
			dock_update();
		} else if (e->atom == atom[NetWMState]) {
			read_state(x);
			dock_update();
			if (x->w == active) draw_bar();
		}
		break;
	}
	default:
		if (ev->type == rr_base + RRScreenChangeNotify) {
			XRRUpdateConfiguration(ev);
			sw = DisplayWidth(dpy, scr);
			sh = DisplayHeight(dpy, scr);
			pm_update_monitors();
			place_bar();
			draw_desktop();
		}
	}
}

/* WIN_ROUND：Dock 這種要裁圓角的，有合成器時建成 ARGB 視窗（見 pm_round_window） */
static Window make_dock_window(int x, int y, int w, int h, long mask, int kind)
{
	/* backing store：被別的視窗（例如走過去的小柚）蓋住再露出來時，X 伺服器自己補回來，不用重畫 */
	XSetWindowAttributes wa = { .background_pixel = T->bar, .event_mask = mask, .backing_store = WhenMapped };
	Window win = kind == WIN_INPUT
		? XCreateWindow(dpy, pm_root, x, y, w, h, 0, 0, InputOnly, CopyFromParent, CWEventMask, &wa)
		: kind == WIN_ROUND
		? pm_round_window(x, y, w, h, CWBackPixel | CWBackingStore | CWEventMask, &wa)
		: XCreateWindow(dpy, pm_root, x, y, w, h, 0, CopyFromParent, InputOutput, CopyFromParent,
		                CWBackPixel | CWBackingStore | CWEventMask, &wa);
	XChangeProperty(dpy, win, atom[NetWMWindowType], XA_ATOM, 32, PropModeReplace,
	                (unsigned char *)&atom[NetWMTypeDock], 1);
	XClassHint ch = { "pomelo-panel", "Pomelo-panel" };
	XSetClassHint(dpy, win, &ch);
	XStoreName(dpy, win, "pomelo-panel");
	return win;
}

#include "panel-wl.c"

int main(int argc, char *argv[])
{
	if (argc > 1 && !strcmp(argv[1], "-v")) { puts("pomelo-panel " POMELO_VERSION); return 0; }
	setlocale(LC_ALL, "");
	/* 桌布（整個螢幕的圖）畫完就釋放：glibc 預設會把門檻調高（動態 mmap 門檻），之後這種大塊就留在堆積裡不還給系統，
	 * 面板常駐，白佔 3～4 MB。固定門檻 256 KB：大塊一律 mmap、free 時還給系統 */
	mallopt(M_MMAP_THRESHOLD, 256 * 1024);
	/* Wayland 工作階段（有 layer-shell、compositor 給視窗清單）就用原生模式；POMELO_BACKEND=x11 可強制走 X */
	native = pmwl_has_layer() && pmwl_toplevels_start();
	if (native) { pmwl_workspace_start(); ws_refresh(); }
	dpy = XOpenDisplay(NULL);
	if (!dpy && !native) {
		fputs(_("pomelo-panel: 無法開啟 X display\n"), stderr);
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa = { .sa_handler = SIG_IGN, .sa_flags = SA_NOCLDWAIT };
	sigaction(SIGCHLD, &sa, NULL);
	if (dpy) XSetErrorHandler(xerror);
	pm_conf_load();
	pm_init(def_font_family, def_font_size, def_dark_mode, def_icon_theme);
	load_settings();
	if (native) return wl_main();
	pm_dispatch = handle;
	XInternAtoms(dpy, (char **)atomnames, AtomLast, False, atom);
	if (rr_base >= 0)
		XRRSelectInput(dpy, pm_root, RRScreenChangeNotifyMask);
	pm_update_monitors();
	XSelectInput(dpy, pm_root, PropertyChangeMask);
	pm_conf_watch(dpy);
	run_spawns();   /* 登入後、面板還沒開好之前按的快捷鍵 */

	Rect *P = &mons[pmon];
	barwin = make_dock_window(P->x, P->y, P->w, bar_h, ExposureMask | ButtonPressMask, WIN_PLAIN);
	dockwin = make_dock_window(P->x, P->y + P->h - dock_h(), 100, dock_h(),
	                           ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask | LeaveWindowMask | EnterWindowMask, WIN_ROUND);
	XSetWindowAttributes ta = { .override_redirect = True, .background_pixel = T->menu, .event_mask = ExposureMask };
	tipwin = pm_round_window(0, 0, 10, 10, CWOverrideRedirect | CWBackPixel | CWEventMask, &ta);

	load_pins();
	last_rescan = pm_now_ms();
	update_wins();
	update_active();
	read_network();
	read_volume();
	start_pactl();
	place_bar();
	draw_desktop();
	XMapWindow(dpy, barwin);
	dock_set_visible(dock_show && !dock_autohide);
	tray_init();
	sni_init();   /* 新式系統匣：已經有別的 watcher 就不做 */

	int fd = ConnectionNumber(dpy);
	long last_net = pm_now_ms();
	int mfd = open("/proc/self/mounts", O_RDONLY | O_CLOEXEC);
	read_media();
	/* 垃圾桶有沒有東西：監看 Trash/files */
	const char *hm = getenv("HOME") ? getenv("HOME") : "/";
	snprintf(trash_dir, sizeof trash_dir, "%s/.local/share/Trash/files", hm);
	snprintf(trash_info_dir, sizeof trash_info_dir, "%s/.local/share/Trash/info", hm);
	/* 逐層建立（新帳號可能連 ~/.local/share 都還沒有） */
	for (const char *d0 = trash_dir; d0; d0 = d0 == trash_dir ? trash_info_dir : NULL) {
		char dir[PATH_MAX];
		snprintf(dir, sizeof dir, "%s", d0);
		for (char *c = dir + 1; *c; c++) if (*c == '/') { *c = 0; mkdir(dir, 0700); *c = '/'; }
		mkdir(dir, 0700);
	}
	read_trash();
	dock_update();
	/* 螢幕使用時間：閒置計數器 */
	int sev, ser, smaj, smin, nc = 0;
	if (XSyncQueryExtension(dpy, &sev, &ser) && XSyncInitialize(dpy, &smaj, &smin)) {
		XSyncSystemCounter *cs = XSyncListSystemCounters(dpy, &nc);
		for (int i = 0; i < nc; i++) if (!strcmp(cs[i].name, "IDLETIME")) idle_counter = cs[i].counter;
		if (cs) XSyncFreeSystemCounterList(cs);
	}
	st_tick();
	long last_st = pm_now_ms();
	int tfd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (tfd >= 0) inotify_add_watch(tfd, trash_dir, IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO);
	XSync(dpy, False);   /* 讓第一批 Expose 進來，下面第一輪就會畫好 */
	int ready_sent = 0;
	for (;;) {
		while (XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			handle(&ev);
		}
		if (!ready_sent) {   /* 第一次畫好了：pomelo-session 等這個才啟動其他自動啟動的程式 */
			long me = (long)getpid();
			XChangeProperty(dpy, pm_root, XInternAtom(dpy, "_POMELO_PANEL_READY", False), XA_CARDINAL, 32,
			                PropModeReplace, (unsigned char *)&me, 1);
			XFlush(dpy);
			ready_sent = 1;
		}
		/* 睡到下一分鐘整點、Dock 該收起來、或該檢查網路時再醒來 */
		time_t now = time(NULL);
		long wait = (60 - now % 60) * 1000L;
		long tnow = pm_now_ms();
		wait = MIN(wait, MAX(0, last_net + 10000 - tnow));   /* 網路狀態每 10 秒看一次 */
		if (hide_at) wait = MAX(0, MIN(wait, hide_at - tnow));
		if (pactl_retry) wait = MAX(0, MIN(wait, pactl_retry - tnow));
		if (rec_since) wait = MIN(wait, 1000 - tnow % 1000 + 5);   /* 錄影計時每秒更新 */
		long sw = sni_wait(tnow);
		if (sw >= 0) wait = MIN(wait, sw);
		struct timeval tv = { wait / 1000, (wait % 1000) * 1000 };
		fd_set fds;
		FD_ZERO(&fds);
		FD_SET(fd, &fds);
		int pfd = pactl_sub ? fileno(pactl_sub) : -1;
		if (pfd >= 0) FD_SET(pfd, &fds);
		fd_set efds;
		FD_ZERO(&efds);
		if (mfd >= 0) FD_SET(mfd, &efds);
		if (tfd >= 0) FD_SET(tfd, &fds);
		fd_set wfds;
		FD_ZERO(&wfds);
		int maxfd = sni_fds(&fds, &wfds, MAX(MAX(MAX(fd, pfd), mfd), tfd));
		int r = select(maxfd + 1, &fds, &wfds, &efds, &tv);
		if (r < 0) { FD_ZERO(&fds); FD_ZERO(&wfds); FD_ZERO(&efds); }
		sni_handle(&fds, &wfds, pm_now_ms());
		if (r > 0 && tfd >= 0 && FD_ISSET(tfd, &fds)) {
			char tb[4096];
			while (read(tfd, tb, sizeof tb) > 0) ;
			if (read_trash()) dock_update();
		}
		int redraw = 0;
		if (r > 0 && mfd >= 0 && FD_ISSET(mfd, &efds)) {
			/* 掛載表變了（插入或退出外接裝置）：要讀過一次才會清掉通知 */
			char tmp[4096];
			lseek(mfd, 0, SEEK_SET);
			while (read(mfd, tmp, sizeof tmp) > 0) ;
			if (read_media()) redraw = 1;
		}
		if (r > 0 && pfd >= 0 && FD_ISSET(pfd, &fds)) {
			/* pactl subscribe 的輸出：Event 'change' on sink #0 */
			char line[256];
			int changed = 0, eof = 0;
			for (;;) {
				if (!fgets(line, sizeof line, pactl_sub)) { eof = feof(pactl_sub); clearerr(pactl_sub); break; }
				if (strstr(line, "sink") || strstr(line, "server")) changed = 1;
			}
			if (eof) {   /* 音效伺服器重新啟動了：10 秒後重連 */
				fclose(pactl_sub);
				pactl_sub = NULL;
				waitpid(pactl_pid, NULL, WNOHANG);
				pactl_retry = pm_now_ms() + 10000;
			}
			if (changed) { read_volume(); redraw = 1; }
		}
		tnow = pm_now_ms();
		if (pactl_retry && tnow >= pactl_retry) { start_pactl(); read_volume(); redraw = 1; }
		if (tnow - last_net >= 10000) {
			int ok = net_kind, os = net_signal;
			read_network();
			last_net = tnow;
			if (ok != net_kind || os / 34 != net_signal / 34) redraw = 1;
		}
		if (hide_at && tnow >= hide_at) dock_set_visible(0);
		if (tnow - last_st >= 60000) { st_tick(); st_save(); last_st = tnow; }
		if (r == 0 && time(NULL) / 60 != now / 60) redraw = 1;
		if (r == 0 && rec_since) redraw = 1;
		if (sni_changed()) redraw = 1;
		if (redraw) draw_bar();
	}
}
