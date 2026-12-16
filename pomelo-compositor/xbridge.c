/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 原生 Wayland 視窗跟 X11 桌面程式之間的橋（0.40）。
 *
 * 面板與 Dock、系統監控、小柚還是 X 程式，只看得到 XWayland 根視窗上的 _NET_CLIENT_LIST；原生視窗不是
 * X 視窗，不搭橋的話 Dock 上看不到、最小化了就叫不回來。做法：每個原生視窗在 X 這邊放一個看不見的
 * 「替身」（WM_CLASS＝app_id、_NET_WM_NAME＝標題、_NET_WM_STATE、對話框有 WM_TRANSIENT_FOR），
 * 清單依開啟順序放在根視窗的 _POMELO_WL_CLIENTS，焦點在哪個原生視窗放在 _POMELO_WL_ACTIVE
 * （_NET_ACTIVE_WINDOW 是 wlroots 的 xwm 在寫，焦點換到原生視窗時它會寫 None）。
 * 面板對替身送的 _NET_ACTIVE_WINDOW、WM_CHANGE_STATE、_NET_CLOSE_WINDOW、_NET_WM_STATE
 * 在這裡轉成對原生視窗的動作。替身都放在一個不顯示的容器視窗底下：xwm 只監看根視窗的子視窗，
 * 才不會把它們當成 X 程式來管。
 *
 * 閒置時間：pomelo-power 與面板的螢幕使用時間都看 XWayland 的 IDLETIME，焦點在原生視窗時 XWayland
 * 收不到任何輸入，使用者打字打到一半照樣變暗、鎖定。有輸入時（最多每秒一次）送 ForceScreenSaver(Reset)
 * 把它歸零；程式要求不要閒置（idle-inhibit，例如看影片）時也定期歸零。原生的 ext-idle-notify 也一起通知，
 * 之後桌面程式改成原生時直接用。 */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "pomelo-compositor.h"
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>

enum { A_CLIENTS, A_ACTIVE, A_NET_WM_NAME, A_NET_WM_STATE, A_HIDDEN, A_MAX_V, A_MAX_H, A_FULLSCREEN,
       A_NET_ACTIVE_WINDOW, A_WM_CHANGE_STATE, A_NET_CLOSE_WINDOW, A_NET_WM_PID, A_ORIGIN, A_LOCKED, A_STACK, A_LAST };
static const char *atom_names[A_LAST] = {
	"_POMELO_WL_CLIENTS", "_POMELO_WL_ACTIVE", "_NET_WM_NAME", "_NET_WM_STATE", "_NET_WM_STATE_HIDDEN",
	"_NET_WM_STATE_MAXIMIZED_VERT", "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_FULLSCREEN",
	"_NET_ACTIVE_WINDOW", "WM_CHANGE_STATE", "_NET_CLOSE_WINDOW", "_NET_WM_PID", "_POMELO_WL_ORIGIN",
	"_POMELO_LOCKED", "_POMELO_WL_STACK",
};
static xcb_atom_t atoms[A_LAST];
static xcb_window_t holder;             /* 替身的容器（InputOnly、不 map） */
static xcb_window_t last_active = 1;    /* 上次寫進 _POMELO_WL_ACTIVE 的值（1 = 還沒寫過） */
static pid_t lock_pid;                  /* 螢幕鎖定中：鎖定程式的 PID（XWayland 重開後要再寫一次） */
static struct wl_event_source *stack_timer;
static uint32_t stack_last[4 * 64];     /* 上次寫進 _POMELO_WL_STACK 的內容（一樣就不寫） */
static int stack_last_n = -1;

static struct wlr_idle_notifier_v1 *idle_notifier;
static struct wl_list inhibitors;       /* struct inhibitor.link */
static struct wl_event_source *inhibit_timer;
static long long last_reset;

struct inhibitor {
	struct wl_list link;
	struct wlr_idle_inhibitor_v1 *wlr;
	struct wl_listener destroy;
};

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int is_bridged(struct pomelo_view *v) { return v->xdg && v->frame_tree; }

static void put_string(struct pomelo_server *s, xcb_window_t w, xcb_atom_t prop, xcb_atom_t type, const char *str)
{
	xcb_change_property(s->xc, XCB_PROP_MODE_REPLACE, w, prop, type, 8, (uint32_t)strlen(str), str);
}

/* 根視窗上的清單：依開啟順序（Dock 上的圖示才不會因為換焦點而跳來跳去） */
static void publish_list(struct pomelo_server *s)
{
	xcb_window_t list[256];
	unsigned long seqs[256];
	int n = 0;
	struct pomelo_view *v;
	wl_list_for_each(v, &s->views, link) {
		if (!is_bridged(v) || !v->xproxy || n == (int)(sizeof list / sizeof *list)) continue;
		int i = n++;
		while (i > 0 && seqs[i - 1] > v->seq) { list[i] = list[i - 1]; seqs[i] = seqs[i - 1]; i--; }
		list[i] = v->xproxy;
		seqs[i] = v->seq;
	}
	xcb_change_property(s->xc, XCB_PROP_MODE_REPLACE, s->x_root, atoms[A_CLIENTS], XCB_ATOM_WINDOW, 32, n, list);
}

/* 原生視窗的畫面（surface 左上角）在螢幕上的位置：原生 Wayland 的 Qt 程式用 IBus 協定接 Pomelo 輸入法時，
 * 給的游標座標是相對視窗的（它不知道視窗在哪），pomelo-input 要加上這個才擺得對選字列 */
void pomelo_xbridge_moved(struct pomelo_view *v)
{
	struct pomelo_server *s = v->server;
	if (!s->xc || !v->xproxy || !v->content_tree) return;
	int x, y;
	wlr_scene_node_coords(&v->content_tree->node, &x, &y);
	if (v->xorigin_set && v->xorigin[0] == x && v->xorigin[1] == y) return;
	v->xorigin[0] = x; v->xorigin[1] = y; v->xorigin_set = 1;
	uint32_t xy[2] = { (uint32_t)x, (uint32_t)y };
	xcb_change_property(s->xc, XCB_PROP_MODE_REPLACE, v->xproxy, atoms[A_ORIGIN], XCB_ATOM_CARDINAL, 32, 2, xy);
	xcb_flush(s->xc);
}

void pomelo_xbridge_update(struct pomelo_view *v)
{
	struct pomelo_server *s = v->server;
	if (!s->xc || !v->xproxy) return;
	const char *title = pomelo_view_title(v), *cls = pomelo_view_class(v);
	if (!title) title = "";
	put_string(s, v->xproxy, atoms[A_NET_WM_NAME], s->utf8_string, title);
	put_string(s, v->xproxy, XCB_ATOM_WM_NAME, s->utf8_string, title);
	char wmclass[512];
	int l = snprintf(wmclass, sizeof wmclass, "%s", cls);
	if (l >= (int)sizeof wmclass / 2) l = sizeof wmclass / 2 - 1;
	wmclass[l] = 0;
	memcpy(wmclass + l + 1, wmclass, l + 1);   /* instance＼0class＼0，兩個都用 app_id */
	xcb_change_property(s->xc, XCB_PROP_MODE_REPLACE, v->xproxy, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
	                    2 * (l + 1), wmclass);
	xcb_atom_t st[4];
	int n = 0;
	if (v->minimized) st[n++] = atoms[A_HIDDEN];
	if (v->zoomed) { st[n++] = atoms[A_MAX_V]; st[n++] = atoms[A_MAX_H]; }
	if (v->fullscreen) st[n++] = atoms[A_FULLSCREEN];
	xcb_change_property(s->xc, XCB_PROP_MODE_REPLACE, v->xproxy, atoms[A_NET_WM_STATE], XCB_ATOM_ATOM, 32, n, st);
	/* 對話框：面板看到 WM_TRANSIENT_FOR 就不放上 Dock */
	struct pomelo_view *p = v->xdg->parent && v->xdg->parent->base ? v->xdg->parent->base->data : NULL;
	if (p && p->xproxy)
		xcb_change_property(s->xc, XCB_PROP_MODE_REPLACE, v->xproxy, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW,
		                    32, 1, &p->xproxy);
	pomelo_xbridge_moved(v);
}

void pomelo_xbridge_map(struct pomelo_view *v)
{
	struct pomelo_server *s = v->server;
	if (!s->xc || !holder || v->xproxy || !is_bridged(v)) return;
	v->xproxy = xcb_generate_id(s->xc);
	v->xorigin_set = 0;
	xcb_create_window(s->xc, 0, v->xproxy, holder, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY,
	                  XCB_COPY_FROM_PARENT, 0, NULL);
	pid_t pid = 0;
	wl_client_get_credentials(wl_resource_get_client(v->xdg->resource), &pid, NULL, NULL);
	if (pid > 0) {
		uint32_t p32 = (uint32_t)pid;
		xcb_change_property(s->xc, XCB_PROP_MODE_REPLACE, v->xproxy, atoms[A_NET_WM_PID], XCB_ATOM_CARDINAL, 32, 1, &p32);
	}
	pomelo_xbridge_update(v);
	pomelo_ws_x_view(v);
	publish_list(s);
	xcb_flush(s->xc);
}

void pomelo_xbridge_unmap(struct pomelo_view *v)
{
	struct pomelo_server *s = v->server;
	if (!v->xproxy) return;
	xcb_window_t w = v->xproxy;
	v->xproxy = 0;
	if (!s->xc) return;
	xcb_destroy_window(s->xc, w);
	publish_list(s);
	if (last_active == w) pomelo_xbridge_focus(s);
	xcb_flush(s->xc);
}

void pomelo_xbridge_focus(struct pomelo_server *s)
{
	if (!s->xc) return;
	xcb_window_t w = s->sel && s->sel->xproxy && !s->sel->minimized ? s->sel->xproxy : XCB_WINDOW_NONE;
	if (w == last_active) return;
	last_active = w;
	xcb_change_property(s->xc, XCB_PROP_MODE_REPLACE, s->x_root, atoms[A_ACTIVE], XCB_ATOM_WINDOW, 32, 1, &w);
	xcb_flush(s->xc);
}

/* XWayland 就緒（或重新啟動）時：查 atom、建容器，已經開著的原生視窗補上替身 */
void pomelo_xbridge_setup(struct pomelo_server *s)
{
	xcb_intern_atom_cookie_t ck[A_LAST];
	for (int i = 0; i < A_LAST; i++) ck[i] = xcb_intern_atom(s->xc, 0, strlen(atom_names[i]), atom_names[i]);
	for (int i = 0; i < A_LAST; i++) {
		xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(s->xc, ck[i], NULL);
		atoms[i] = r ? r->atom : XCB_ATOM_NONE;
		free(r);
	}
	holder = xcb_generate_id(s->xc);
	uint32_t or = 1;
	xcb_create_window(s->xc, 0, holder, s->x_root, -10, -10, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY,
	                  XCB_COPY_FROM_PARENT, XCB_CW_OVERRIDE_REDIRECT, &or);
	last_active = 1;
	struct pomelo_view *v;
	wl_list_for_each(v, &s->views, link) {
		v->xproxy = 0;
		pomelo_xbridge_map(v);
	}
	publish_list(s);
	pomelo_xbridge_focus(s);
	if (lock_pid) pomelo_xbridge_locked(s, lock_pid);
	stack_last_n = -1;
	pomelo_xbridge_stack(s);
	xcb_flush(s->xc);
}

/* 一般視窗（X 的與原生的）由上往下的順序與範圍，每個 4 個數：x y 寬 高（含 compositor 畫的標題列與邊框）。
 * 截圖工具點選視窗用：X 的視窗與原生視窗混在一起時，只有 compositor 知道誰在上面。
 * 換焦點、移動、改大小後 0.15 秒寫一次（拖曳視窗時不要一直叫醒看根視窗屬性的 X 程式） */
static int stack_write(void *data)
{
	struct pomelo_server *s = data;
	if (!s->xc || !atoms[A_STACK]) return 0;
	uint32_t list[4 * 64];
	int n = 0;
	struct pomelo_view *v;
	wl_list_for_each(v, &s->views, link) {   /* 換焦點時會拉到清單最前面、畫面最上面：清單順序就是上下順序 */
		if (!v->decorated || v->minimized || !v->frame_tree || !pomelo_ws_visible(v) || n >= (int)(sizeof list / sizeof list[0])) continue;
		list[n++] = (uint32_t)v->frame_tree->node.x;
		list[n++] = (uint32_t)v->frame_tree->node.y;
		list[n++] = (uint32_t)pomelo_fw(v);
		list[n++] = (uint32_t)pomelo_fh(v);
	}
	if (n == stack_last_n && !memcmp(list, stack_last, (size_t)n * sizeof list[0])) return 0;
	memcpy(stack_last, list, (size_t)n * sizeof list[0]);
	stack_last_n = n;
	xcb_change_property(s->xc, XCB_PROP_MODE_REPLACE, s->x_root, atoms[A_STACK], XCB_ATOM_CARDINAL, 32, (uint32_t)n, list);
	xcb_flush(s->xc);
	return 0;
}

void pomelo_xbridge_stack(struct pomelo_server *s)
{
	if (!stack_timer) stack_timer = wl_event_loop_add_timer(s->wl_event_loop, stack_write, s);
	if (stack_timer) wl_event_source_timer_update(stack_timer, 150);
}

/* 螢幕鎖定（lock.c）：跟 X 版的 pomelo-lock 一樣在根視窗寫 _POMELO_LOCKED＝鎖定程式的 PID，
 * 還是 X 程式的通知、電源、小柚看這個暫停 */
void pomelo_xbridge_locked(struct pomelo_server *s, pid_t pid)
{
	lock_pid = pid;
	if (!s->xc || !atoms[A_LOCKED]) return;
	if (pid) {
		uint32_t v = (uint32_t)pid;
		xcb_change_property(s->xc, XCB_PROP_MODE_REPLACE, s->x_root, atoms[A_LOCKED], XCB_ATOM_CARDINAL, 32, 1, &v);
	} else {
		xcb_delete_property(s->xc, s->x_root, atoms[A_LOCKED]);
	}
	xcb_flush(s->xc);
}

/* X 連線斷了（XWayland 結束）：替身都跟著不見了 */
void pomelo_xbridge_reset(struct pomelo_server *s)
{
	struct pomelo_view *v;
	wl_list_for_each(v, &s->views, link) v->xproxy = 0;
	holder = 0;
}

int pomelo_xbridge_is_holder(xcb_window_t w) { return holder && w == holder; }

static void set_state(struct pomelo_view *v, long action, xcb_atom_t a)
{
	if (a == atoms[A_MAX_V] || a == atoms[A_MAX_H]) {
		int on = action == 2 ? !v->zoomed : action == 1;
		if (on != v->zoomed) pomelo_set_zoom(v, on);
	} else if (a == atoms[A_FULLSCREEN]) {
		int on = action == 2 ? !v->fullscreen : action == 1;
		if (on != v->fullscreen) pomelo_set_fullscreen(v, on);
	}
}

/* 面板送給替身的控制訊息；不是給替身的回傳 0 */
int pomelo_xbridge_message(struct pomelo_server *s, xcb_client_message_event_t *cm)
{
	if (!cm->window || cm->format != 32) return 0;
	struct pomelo_view *v, *found = NULL;
	wl_list_for_each(v, &s->views, link)
		if (v->xproxy == cm->window) { found = v; break; }
	if (!found) return 0;
	v = found;
	const uint32_t *d = cm->data.data32;
	if (cm->type == atoms[A_NET_ACTIVE_WINDOW]) {
		pomelo_activate_view(v);
	} else if (cm->type == atoms[A_WM_CHANGE_STATE]) {
		if (d[0] == 3) pomelo_set_minimized(v, 1);   /* IconicState */
	} else if (cm->type == atoms[A_NET_CLOSE_WINDOW]) {
		pomelo_view_close(v);
	} else if (cm->type == atoms[A_NET_WM_STATE]) {
		int maxed = 0;
		for (int i = 1; i <= 2; i++) {
			xcb_atom_t a = d[i];
			if (a == atoms[A_MAX_V] || a == atoms[A_MAX_H]) { if (maxed++) continue; }
			if (a) set_state(v, (long)d[0], a);
		}
	}
	return 1;
}

static void reset_idle(struct pomelo_server *s)
{
	if (!s->xc) return;
	xcb_force_screen_saver(s->xc, XCB_SCREEN_SAVER_RESET);
	xcb_flush(s->xc);
}

/* 每個輸入事件都會呼叫（seat.c） */
void pomelo_xbridge_activity(struct pomelo_server *s)
{
	if (idle_notifier) wlr_idle_notifier_v1_notify_activity(idle_notifier, s->seat);
	long long t = now_ms();
	if (t - last_reset < 1000) return;
	last_reset = t;
	reset_idle(s);
}

/* 有程式要求不要閒置、而且它的畫面還在（最小化、關掉的不算）：每 20 秒把閒置時間歸零 */
static int any_inhibitor(void)
{
	struct inhibitor *in;
	wl_list_for_each(in, &inhibitors, link)
		if (in->wlr->surface && in->wlr->surface->mapped) return 1;
	return 0;
}

static int inhibit_tick(void *data)
{
	struct pomelo_server *s = data;
	int on = any_inhibitor();
	if (idle_notifier) wlr_idle_notifier_v1_set_inhibited(idle_notifier, on);
	if (on) reset_idle(s);
	if (!wl_list_empty(&inhibitors)) wl_event_source_timer_update(inhibit_timer, 20000);
	return 0;
}

static void inhibitor_destroy(struct wl_listener *l, void *data)
{
	(void)data;
	struct inhibitor *in = wl_container_of(l, in, destroy);
	wl_list_remove(&in->link);
	wl_list_remove(&in->destroy.link);
	free(in);
	if (idle_notifier) wlr_idle_notifier_v1_set_inhibited(idle_notifier, any_inhibitor());
}

static struct wl_listener new_inhibitor_l;
static void new_inhibitor(struct wl_listener *l, void *data)
{
	(void)l;
	struct wlr_idle_inhibitor_v1 *w = data;
	struct inhibitor *in = calloc(1, sizeof *in);
	if (!in) return;
	in->wlr = w;
	in->destroy.notify = inhibitor_destroy;
	wl_signal_add(&w->events.destroy, &in->destroy);
	wl_list_insert(&inhibitors, &in->link);
	wl_event_source_timer_update(inhibit_timer, 1000);   /* surface 可能下一個 commit 才 map */
}

void pomelo_xbridge_init(struct pomelo_server *s)
{
	wl_list_init(&inhibitors);
	idle_notifier = wlr_idle_notifier_v1_create(s->wl_display);
	struct wlr_idle_inhibit_manager_v1 *mgr = wlr_idle_inhibit_v1_create(s->wl_display);
	inhibit_timer = wl_event_loop_add_timer(s->wl_event_loop, inhibit_tick, s);
	if (mgr) {
		new_inhibitor_l.notify = new_inhibitor;
		wl_signal_add(&mgr->events.new_inhibitor, &new_inhibitor_l);
	}
}

void pomelo_xbridge_finish(void) { if (new_inhibitor_l.link.next) wl_list_remove(&new_inhibitor_l.link); }
