/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 滑鼠/鍵盤：
 *  - 鍵盤事件先比對 config.h 的 keys[] 表（跟 pomelo-wm 用 XGrabKey 獨佔某些組合鍵一樣，
 *    MODKEY 的組合鍵永遠被 compositor 吃掉，不會送到前景程式），其餘才照一般流程轉給 focus 的視窗。
 *  - 滑鼠按在標題列/按鈕上是視窗管理（移動、關閉/縮小/縮放），按在內容區才轉給程式；
 *    這些都要用狀態機做（cursor_mode），因為 wlroots 的事件迴圈不能像 pomelo-wm 那樣
 *    拿一個 for(;;) 擋住等 X 事件。
 *  - 總覽（overview）進行中時，點擊/按鍵先給 pomelo_overview_pick/cancel 處理。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xkbcommon/xkbcommon.h>
#include "pomelo-compositor.h"
#include "config.h"
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_pointer.h>
#include <linux/input-event-codes.h>

static void focus_surface_at(struct pomelo_server *server, double lx, double ly,
                              double *out_sx, double *out_sy, struct wlr_surface **out_surface)
{
	/* 交給 pomelo_view_at：它也認得下方圓角的細條（不是 wlroots 的 surface 節點） */
	struct pomelo_view *v;
	pomelo_view_at(server, lx, ly, &v, out_surface, out_sx, out_sy);
}

/* ---- 拖放（wl_data_device）：原生程式之間、原生與 XWayland 之間（XWayland 那一邊 wlroots 的 xwm 自己接 XDND）。
 * 程式要求開始拖放時，用指標抓取接管：之後的 enter／motion／button 都由 wlroots 的 drag 抓取轉成 data_device 的
 * enter／motion／drop；拖曳圖示（drag icon）是一張 surface，要自己放進 scene 跟著游標。
 * wlroots 在拖放中把鍵盤全部吃掉（沒有 Esc 取消），所以 Esc 在 keyboard_key 裡自己處理。 */
static struct wl_listener request_start_drag_l, start_drag_l, drag_destroy_l;
static struct wlr_scene_tree *drag_icon_tree;
static struct pomelo_server *drag_server;

int pomelo_drag_active(void) { return drag_server && drag_server->seat->drag != NULL; }

static void drag_icon_update(struct pomelo_server *server)
{
	struct wlr_drag *drag = server->seat->drag;
	if (!drag_icon_tree || !drag || !drag->icon) return;
	struct wlr_surface *sf = drag->icon->surface;
	wlr_scene_node_set_position(&drag_icon_tree->node, (int)server->cursor->x + sf->current.dx, (int)server->cursor->y + sf->current.dy);
}

static void drag_destroyed(struct wl_listener *l, void *data)
{
	(void)data;
	wl_list_remove(&drag_destroy_l.link);
	if (drag_icon_tree) wlr_scene_node_destroy(&drag_icon_tree->node);   /* 圖示 surface 自己先消失的話節點會自己跟著沒 */
	drag_icon_tree = NULL;
	if (drag_server) pomelo_cursor_refresh(drag_server);   /* 指標回到正常：對底下的視窗補送 enter */
}

static void seat_start_drag(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = drag_server;
	struct wlr_drag *drag = data;
	if (drag_icon_tree) { wlr_scene_node_destroy(&drag_icon_tree->node); drag_icon_tree = NULL; }
	if (drag->icon) {
		drag_icon_tree = wlr_scene_drag_icon_create(&server->scene->tree, drag->icon);
		if (drag_icon_tree) { wlr_scene_node_raise_to_top(&drag_icon_tree->node); drag_icon_update(server); }
	}
	drag_destroy_l.notify = drag_destroyed;
	wl_signal_add(&drag->events.destroy, &drag_destroy_l);
	wlr_cursor_set_xcursor(server->cursor, server->xcursor_mgr, "grabbing");
}

static void seat_request_start_drag(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = drag_server;
	struct wlr_seat_request_start_drag_event *event = data;
	if (!pomelo_locked() && wlr_seat_validate_pointer_grab_serial(server->seat, event->origin, event->serial))
		wlr_seat_start_pointer_drag(server->seat, event->drag, event->serial);
	else if (event->drag->source)
		wlr_data_source_destroy(event->drag->source);   /* 沒有按著滑鼠、序號不對：拒絕（來源收到 cancelled） */
}

/* Esc：取消目前的拖放。有來源就把來源銷毀（來源收到 cancelled，抓取跟著結束）；沒有來源（程式自己內部的拖曳）直接結束抓取 */
static void drag_cancel(struct pomelo_server *server)
{
	struct wlr_drag *drag = server->seat->drag;
	if (!drag) return;
	if (drag->source) wlr_data_source_destroy(drag->source);
	else wlr_seat_pointer_end_grab(server->seat);
}

#define GRIP 6   /* 視窗外圍可拖曳縮放的寬度，跟 pomelo-wm 一樣 */

/* 游標底下是哪個一般視窗的外框（標題列、邊框）或縮放把手，*edges 是縮放方向（0 = 不是縮放）。
 * 對齊 pomelo-wm：縮放把手是外框「外面」一圈 GRIP 寬的隱形區域加上 1px 邊框，靠角落 16px 內
 * 算斜向——原本寫成外框「裡面」16px，蓋到程式的內容，靠右的捲軸、靠左／下緣的按鈕都點不到。
 * 要看畫面上最上面是誰：面板、選單、小柚這類不受管理的視窗在最上面時一律交給它們（原本照焦點
 * 順序找，選單蓋在別的視窗標題列上時，點選單項目會被當成點標題列）。 */
static struct pomelo_view *frame_at(struct pomelo_server *server, double x, double y, int *edges)
{
	*edges = 0;
	struct pomelo_view *top, *v;
	struct wlr_surface *surface;
	double sx, sy;
	pomelo_view_at(server, x, y, &top, &surface, &sx, &sy);
	if (top && !top->decorated && !top->desktop) return NULL;
	/* 一般視窗的前後順序就是焦點順序（換焦點時拉到最前面），從最前面的找：比 top 高的視窗只有
	 * 把手可能蓋到這裡；找到 top 就是它；top 是桌布或空白處時，看誰的把手蓋到這裡 */
	wl_list_for_each(v, &server->views, link) {
		if (!v->decorated || !v->frame_tree || v->minimized || !pomelo_ws_visible(v)) continue;
		int lx = (int)x - v->frame_tree->node.x, ly = (int)y - v->frame_tree->node.y;
		int W = pomelo_fw(v), H = pomelo_fh(v), b = pomelo_bw(v);
		int inside = lx >= 0 && ly >= 0 && lx < W && ly < H;
		if (v != top && inside) continue;   /* 畫面上比 top 低（例如對話框底下的主視窗） */
		int g = v->fullscreen ? 0 : GRIP;
		if (lx < -g || ly < -g || lx >= W + g || ly >= H + g) continue;
		if (!v->fullscreen && (lx < b || ly < 0 || lx >= W - b || ly >= H - b)) {
			int k = 16;
			if (lx < k) *edges |= EDGE_L; else if (lx >= W - k) *edges |= EDGE_R;
			if (ly < k) *edges |= EDGE_T; else if (ly >= H - k) *edges |= EDGE_B;
		}
		return v;
	}
	return NULL;
}

static const char *edge_cursor(int edges)
{
	switch (edges) {
	case EDGE_T | EDGE_L: return "nw-resize";
	case EDGE_T | EDGE_R: return "ne-resize";
	case EDGE_B | EDGE_L: return "sw-resize";
	case EDGE_B | EDGE_R: return "se-resize";
	case EDGE_T: return "n-resize";
	case EDGE_B: return "s-resize";
	case EDGE_L: return "w-resize";
	default:     return "e-resize";
	}
}

static void process_cursor_motion(struct pomelo_server *server, uint32_t time_msec)
{
	pomelo_power_wake();
	drag_icon_update(server);   /* 閒置關掉的螢幕：動一下滑鼠就亮 */
	if (pomelo_locked()) { pomelo_lock_pointer(time_msec); return; }   /* 鎖定中：只有鎖定畫面收得到滑鼠 */
	if (pomelo_ws_pointer_motion(server->cursor->x, server->cursor->y)) return;   /* 桌面總覽、右鍵選單開著 */
	if (pomelo_xdnd_pointer(server, time_msec)) return;   /* X 程式在拖東西：指標焦點留在它身上（xdnd.c） */
	if (server->cursor_mode == POMELO_CURSOR_MOVE && server->grabbed_view) {
		struct pomelo_view *v = server->grabbed_view;
		v->x = (int)(server->cursor->x - server->grab_x);
		v->y = (int)(server->cursor->y - server->grab_y);
		pomelo_apply_geom(v);
		return;
	}
	if (server->cursor_mode == POMELO_CURSOR_RESIZE && server->grabbed_view) {
		struct pomelo_view *v = server->grabbed_view;
		int edges = server->grab_edges;
		int dx = (int)(server->cursor->x - server->grab_start_x);
		int dy = (int)(server->cursor->y - server->grab_start_y);
		int nw = server->grab_ow, nh = server->grab_oh;
		if (edges & EDGE_R) nw = server->grab_ow + dx;
		if (edges & EDGE_L) nw = server->grab_ow - dx;
		if (edges & EDGE_B) nh = server->grab_oh + dy;
		if (edges & EDGE_T) nh = server->grab_oh - dy;
		nw = nw < 120 ? 120 : nw;
		nh = nh < 40 ? 40 : nh;
		v->x = (edges & EDGE_L) ? server->grab_ox + server->grab_ow - nw : server->grab_ox;
		v->y = (edges & EDGE_T) ? server->grab_oy + server->grab_oh - nh : server->grab_oy;
		v->w = nw; v->h = nh;
		pomelo_apply_geom(v);
		return;
	}

	int edges;
	if (frame_at(server, server->cursor->x, server->cursor->y, &edges) && edges) {
		/* 在縮放把手上：換成縮放游標（佈景主題沒有這個名稱就用一般箭頭） */
		const char *name = edge_cursor(edges);
		if (!wlr_xcursor_manager_get_xcursor(server->xcursor_mgr, name, 1)) name = "default";
		wlr_seat_pointer_clear_focus(server->seat);
		wlr_cursor_set_xcursor(server->cursor, server->xcursor_mgr, name);
		return;
	}

	double sx, sy;
	struct wlr_surface *surface;
	focus_surface_at(server, server->cursor->x, server->cursor->y, &sx, &sy, &surface);
	if (surface) {
		wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
		wlr_seat_pointer_notify_motion(server->seat, time_msec, sx, sy);
	} else {
		wlr_cursor_set_xcursor(server->cursor, server->xcursor_mgr, "default");
		wlr_seat_pointer_clear_focus(server->seat);
	}
}

/* 畫面上的東西變了（layer 視窗出現／消失、視窗關掉）：滑鼠沒動也要重新看它現在在誰上面，該送 enter／leave 的補送
 * （X 伺服器會自己送 EnterNotify，Wayland 要 compositor 做；例如自動隱藏的 Dock 從滑鼠底下冒出來） */
void pomelo_cursor_refresh(struct pomelo_server *server)
{
	if (server->cursor_mode == POMELO_CURSOR_PASSTHROUGH) process_cursor_motion(server, 0);
}

static void cursor_motion(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = wl_container_of(listener, server, cursor_motion);
	struct wlr_pointer_motion_event *event = data;
	pomelo_xbridge_activity(server);
	double dx = event->delta_x, dy = event->delta_y;
	/* 相對移動給遊戲；程式把滑鼠鎖住時游標不動 */
	if (pomelo_pointer_motion(event->time_msec, &dx, &dy, event->unaccel_dx, event->unaccel_dy)) return;
	wlr_cursor_move(server->cursor, &event->pointer->base, dx, dy);
	process_cursor_motion(server, event->time_msec);
}

static void cursor_motion_absolute(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = wl_container_of(listener, server, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *event = data;
	wlr_cursor_warp_absolute(server->cursor, &event->pointer->base, event->x, event->y);
	pomelo_xbridge_activity(server);
	process_cursor_motion(server, event->time_msec);
}

static void end_grab(struct pomelo_server *server)
{
	if (server->cursor_mode != POMELO_CURSOR_PASSTHROUGH && server->grabbed_view) {
		pomelo_deco_redraw(server->grabbed_view);
		pomelo_shadow_refresh(server->grabbed_view);
	}
	server->cursor_mode = POMELO_CURSOR_PASSTHROUGH;
	server->grabbed_view = NULL;
}

static void cursor_button(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = wl_container_of(listener, server, cursor_button);
	struct wlr_pointer_button_event *event = data;
	pomelo_xbridge_activity(server);
	pomelo_power_wake();
	if (pomelo_locked()) { pomelo_lock_button(event->time_msec, event->button, event->state); return; }

	if (pomelo_ws_pointer_button(event->button, event->state == WLR_BUTTON_PRESSED, server->cursor->x, server->cursor->y))
		return;   /* 桌面總覽、右鍵選單開著：點擊由它們處理 */

	if (event->state == WLR_BUTTON_RELEASED) {
		end_grab(server);
		wlr_seat_pointer_notify_button(server->seat, event->time_msec, event->button, event->state);
		return;
	}

	/* 按下：先看是不是點在我們自己畫的裝飾（標題列/按鈕/邊框/縮放把手）上，其他都交給程式 */
	int edges;
	struct pomelo_view *v = frame_at(server, server->cursor->x, server->cursor->y, &edges);
	if (v) {
		int lx = (int)server->cursor->x - v->frame_tree->node.x;
		int ly = (int)server->cursor->y - v->frame_tree->node.y;
		/* 已經是目前的視窗、但鍵盤焦點不在它身上（被別的東西拿走過）也要重新給一次 */
		if (v != server->sel || server->seat->keyboard_state.focused_surface != pomelo_view_surface(v))
			pomelo_focus(server, v);
		if (edges) {
			server->cursor_mode = POMELO_CURSOR_RESIZE;
			server->grabbed_view = v;
			server->grab_edges = edges;
			server->grab_ox = v->x; server->grab_oy = v->y;
			server->grab_ow = v->w; server->grab_oh = v->h;
			server->grab_start_x = server->cursor->x;
			server->grab_start_y = server->cursor->y;
			v->zoomed = 0;
			return;
		}
		if (ly < pomelo_th(v) && event->button == BTN_RIGHT) {   /* 標題列右鍵：移到桌面…、在所有桌面顯示 */
			pomelo_ws_open_view_menu(v, server->cursor->x, server->cursor->y);
			return;
		}
		if (ly < pomelo_th(v)) {
			int btn = pomelo_deco_btn_at(v, lx, ly);
			if (btn == 0) { pomelo_view_close(v); return; }
			if (btn == 1) { pomelo_set_minimized(v, 1); return; }
			if (btn == 2) { pomelo_zoom(NULL); return; }
			server->cursor_mode = POMELO_CURSOR_MOVE;
			server->grabbed_view = v;
			server->grab_x = server->cursor->x - v->x;
			server->grab_y = server->cursor->y - v->y;
			return;
		}
		/* 點在內容區：交給程式自己處理，往下走一般流程 */
	}
	pomelo_layers_click(server->seat->pointer_state.focused_surface);   /* 點到原生面板（on_demand）：給它鍵盤 */

	wlr_seat_pointer_notify_button(server->seat, event->time_msec, event->button, event->state);
}

static void cursor_axis(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = wl_container_of(listener, server, cursor_axis);
	struct wlr_pointer_axis_event *event = data;
	pomelo_xbridge_activity(server);
	if (pomelo_locked()) { pomelo_lock_axis(event); return; }
	if (pomelo_ws_pointer_axis(event->delta)) return;
	wlr_seat_pointer_notify_axis(server->seat, event->time_msec, event->orientation,
		event->delta, event->delta_discrete, event->source);
}

/* 觸控板手勢：三指、四指橫滑切換桌面（workspace.c）。這個 compositor 沒有開 pointer-gestures 協定，所以程式本來就收不到 */
static struct wl_listener swipe_begin_l, swipe_update_l, swipe_end_l;
static void swipe_begin(struct wl_listener *l, void *data)
{
	(void)l;
	struct wlr_pointer_swipe_begin_event *e = data;
	pomelo_power_wake();
	pomelo_ws_swipe_begin((int)e->fingers);
}
static void swipe_update(struct wl_listener *l, void *data)
{
	(void)l;
	struct wlr_pointer_swipe_update_event *e = data;
	pomelo_ws_swipe_update(e->dx, e->dy);
}
static void swipe_end(struct wl_listener *l, void *data)
{
	(void)l;
	struct wlr_pointer_swipe_end_event *e = data;
	pomelo_ws_swipe_end(e->cancelled);
}

static void cursor_frame(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_server *server = wl_container_of(listener, server, cursor_frame);
	if (pomelo_locked()) { pomelo_lock_frame(); return; }
	wlr_seat_pointer_notify_frame(server->seat);
}

static int match_key(unsigned int want_mods, unsigned int have_mods)
{
	/* 跟 pomelo-wm 的 CLEANMASK 一樣：忽略 CapsLock/NumLock（我們沒有另外追蹤 numlock，
	 * 乾脆忽略 MOD2，大多數鍵盤佈局 NumLock 就是走這顆） */
	unsigned int clean = have_mods & ~(WLR_MODIFIER_CAPS | WLR_MODIFIER_MOD2);
	return clean == want_mods;
}

static int try_keybind(struct pomelo_server *server, struct wlr_keyboard *kb, xkb_keysym_t sym, int grabbed)
{
	(void)server;
	unsigned int mods = wlr_keyboard_get_modifiers(kb);
	for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++)
		if (sym == keys[i].sym && match_key(keys[i].mod, mods) && !(grabbed && keys[i].mod)) {
			keys[i].fn(&keys[i].arg);
			return 1;
		}
	return 0;
}

/* 換成這個鍵盤（剛插上、或虛擬鍵盤第一次按鍵）：拿著焦點的程式重新 enter 一次——它在沒有鍵盤時拿的 wl_keyboard
 * 收不到 enter（wlroots 只在 seat 已經有鍵盤時補送），沒收到 enter 的程式會把按鍵丟掉（sway 也是這樣做） */
static void use_keyboard(struct pomelo_server *server, struct wlr_keyboard *kb)
{
	if (server->seat->keyboard_state.keyboard == kb) return;
	wlr_seat_set_keyboard(server->seat, kb);
	struct wlr_surface *f = server->seat->keyboard_state.focused_surface;
	if (!f) return;
	wlr_seat_keyboard_clear_focus(server->seat);
	wlr_seat_keyboard_enter(server->seat, f, kb->keycodes, kb->num_keycodes, &kb->modifiers);
}

static void keyboard_modifiers(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_keyboard *kb = wl_container_of(listener, kb, modifiers);
	if (!kb->wlr_keyboard->keymap) return;
	if (pomelo_locked()) { pomelo_lock_modifiers(kb->wlr_keyboard); return; }
	if (pomelo_im_modifiers(kb->wlr_keyboard)) return;
	use_keyboard(kb->server, kb->wlr_keyboard);
	wlr_seat_keyboard_notify_modifiers(kb->server->seat, &kb->wlr_keyboard->modifiers);
}

static void keyboard_key(struct wl_listener *listener, void *data)
{
	struct pomelo_keyboard *kb = wl_container_of(listener, kb, key);
	struct wlr_keyboard_key_event *event = data;
	struct pomelo_server *server = kb->server;
	if (!kb->wlr_keyboard->keymap) return;   /* 還沒有配置的虛擬鍵盤（wlroots 也不收） */
	pomelo_xbridge_activity(server);   /* 焦點在原生視窗時 XWayland 收不到按鍵，閒置時間要另外歸零 */
	pomelo_power_wake();

	xkb_keysym_t sym = xkb_state_key_get_one_sym(kb->wlr_keyboard->xkb_state, event->keycode + 8);

	/* 螢幕鎖定中：快捷鍵只留不帶修飾鍵的音量鍵，其他按鍵直接給鎖定畫面（不經過輸入法、不給別的視窗） */
	if (pomelo_locked()) {
		if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED && try_keybind(server, kb->wlr_keyboard, sym, 1)) return;
		pomelo_lock_key(kb->wlr_keyboard, event);
		return;
	}

	if (server->seat->drag && !pomelo_xdnd_bridging() && event->state == WL_KEYBOARD_KEY_STATE_PRESSED && sym == XKB_KEY_Escape) { drag_cancel(server); return; }

	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED && pomelo_ws_key(sym, wlr_keyboard_get_modifiers(kb->wlr_keyboard)))
		return;   /* 桌面總覽、右鍵選單開著：方向鍵、Enter、Esc、數字鍵 */

	/* X 程式抓著鍵盤（鎖定畫面、選單、虛擬機器畫面）：只留不帶修飾鍵的音量鍵，其他快捷鍵（總覽、切換視窗…）
	 * 都交給它——鎖定時叫得出總覽，就看得到桌面上的視窗了 */
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED && try_keybind(server, kb->wlr_keyboard, sym, pomelo_kbgrab_surface() || pomelo_shortcuts_inhibited()))
		return;

	if (pomelo_im_key(kb->wlr_keyboard, event)) return;   /* 原生程式在打字、輸入法抓著鍵盤：先給輸入法 */
	use_keyboard(server, kb->wlr_keyboard);
	wlr_seat_keyboard_notify_key(server->seat, event->time_msec, event->keycode, event->state);
}

static void keyboard_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_keyboard *kb = wl_container_of(listener, kb, destroy);
	wl_list_remove(&kb->modifiers.link);
	wl_list_remove(&kb->key.link);
	wl_list_remove(&kb->destroy.link);
	wl_list_remove(&kb->link);
	free(kb);
}

/* 鍵盤配置（rules、model、layout、variant、options；空字串＝xkbcommon 的預設）。
 * 原生 Wayland 程式用的是這裡的 keymap，X 程式用 XWayland 的：開機時讀系統設定（登入畫面也對），
 * 登入後使用者的配置是 pomelo-session／pomelo-language 用 setxkbmap 設在 XWayland 上的，
 * xwayland.c 監看 _XKB_RULES_NAMES 再呼叫 pomelo_keymap_set 跟上 */
static char rmlvo[5][128];

/* KEY="value" 或 KEY=value */
static void conf_value(const char *line, const char *key, char *out, size_t n)
{
	size_t kl = strlen(key);
	while (*line == ' ' || *line == '\t') line++;
	if (strncmp(line, key, kl) || line[kl] != '=') return;
	const char *v = line + kl + 1;
	if (*v == '"' || *v == '\'') v++;
	snprintf(out, n, "%s", v);
	out[strcspn(out, "\"'\n")] = 0;
}

static void load_system_layout(void)
{
	static const char *keys[5] = { NULL, "XKBMODEL", "XKBLAYOUT", "XKBVARIANT", "XKBOPTIONS" };
	static const char *opts[5] = { NULL, "\"XkbModel\"", "\"XkbLayout\"", "\"XkbVariant\"", "\"XkbOptions\"" };
	char line[512];
	/* Debian／Ubuntu；新版 systemd 的 vconsole.conf 也用同樣的寫法 */
	static const char *shells[] = { "/etc/default/keyboard", "/etc/vconsole.conf" };
	for (unsigned f = 0; f < 2 && !rmlvo[2][0]; f++) {
		FILE *fp = fopen(shells[f], "r");
		if (!fp) continue;
		while (fgets(line, sizeof line, fp))
			for (int i = 1; i < 5; i++) conf_value(line, keys[i], rmlvo[i], sizeof rmlvo[i]);
		fclose(fp);
	}
	/* Fedora／Rocky：localectl 寫的 Option "XkbLayout" "us" */
	FILE *fp = rmlvo[2][0] ? NULL : fopen("/etc/X11/xorg.conf.d/00-keyboard.conf", "r");
	if (fp) {
		while (fgets(line, sizeof line, fp))
			for (int i = 1; i < 5; i++) {
				char *o = strstr(line, opts[i]);
				if (!o) continue;
				char *q = strchr(o + strlen(opts[i]), '"');
				if (!q) continue;
				snprintf(rmlvo[i], sizeof rmlvo[i], "%s", q + 1);
				rmlvo[i][strcspn(rmlvo[i], "\"")] = 0;
			}
		fclose(fp);
	}
}

static void set_default_keymap(struct wlr_keyboard *wlr_keyboard)
{
	struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_rule_names want = {
		rmlvo[0][0] ? rmlvo[0] : NULL, rmlvo[1][0] ? rmlvo[1] : NULL, rmlvo[2][0] ? rmlvo[2] : NULL,
		rmlvo[3][0] ? rmlvo[3] : NULL, rmlvo[4][0] ? rmlvo[4] : NULL,
	};
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, &want, XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (!keymap && rmlvo[2][0]) {   /* 設定裡的配置編不出來（打錯字、少裝 xkb-data）：用 xkbcommon 的預設 */
		fprintf(stderr, "pomelo-compositor: 鍵盤配置 %s 編不出來，改用預設\n", rmlvo[2]);
		keymap = xkb_keymap_new_from_names(context, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
	}
	if (!keymap) {
		/* 用系統預設（NULL rule_names）編不出來，通常是這台機器缺 xkb-data 或
		 * /etc/default/keyboard 壞掉；不補救的話鍵盤會悄悄變成完全沒反應、
		 * 滑鼠不受影響，很難查——退而求其次明確指定 us 佈局，至少還能用。 */
		fprintf(stderr, "pomelo-compositor: 編譯預設鍵盤 keymap 失敗，改用 us 佈局\n");
		struct xkb_rule_names names = { .layout = "us" };
		keymap = xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
	}
	if (!keymap)
		fprintf(stderr, "pomelo-compositor: us 佈局也編不出來，鍵盤會沒有 keymap 可用\n");
	wlr_keyboard_set_keymap(wlr_keyboard, keymap);
	xkb_keymap_unref(keymap);
	xkb_context_unref(context);
	wlr_keyboard_set_repeat_info(wlr_keyboard, 25, 600);
}

static void new_keyboard(struct pomelo_server *server, struct wlr_input_device *device, int is_virtual)
{
	struct wlr_keyboard *wlr_keyboard = wlr_keyboard_from_input_device(device);
	struct pomelo_keyboard *kb = calloc(1, sizeof *kb);
	kb->server = server;
	kb->wlr_keyboard = wlr_keyboard;
	kb->is_virtual = is_virtual;
	/* 虛擬鍵盤（螢幕鍵盤、遠端輸入、wtype）自己會送 keymap 過來，蓋掉的話按鍵代碼就對不上了 */
	if (!is_virtual) set_default_keymap(wlr_keyboard);

	kb->modifiers.notify = keyboard_modifiers;
	wl_signal_add(&wlr_keyboard->events.modifiers, &kb->modifiers);
	kb->key.notify = keyboard_key;
	wl_signal_add(&wlr_keyboard->events.key, &kb->key);
	kb->destroy.notify = keyboard_destroy;
	wl_signal_add(&device->events.destroy, &kb->destroy);

	/* 虛擬鍵盤剛建立時還沒有配置（程式之後才送 keymap）：這時設成 seat 的鍵盤，會把一個無效的 keymap
	 * 送給程式——XWayland 收到就斷線重啟（0.40 測輸入法時整個卡死過）。等它第一次送按鍵時再設 */
	if (!is_virtual) wlr_seat_set_keyboard(server->seat, wlr_keyboard);
	wl_list_insert(&server->keyboards, &kb->link);
}

/* 換鍵盤配置（setxkbmap 改了 XWayland 的配置時）：實體鍵盤都換掉，虛擬鍵盤的配置是程式自己給的不動 */
void pomelo_keymap_set(struct pomelo_server *server, const char *const v[5])
{
	int same = 1;
	for (int i = 0; i < 5; i++) if (strcmp(rmlvo[i], v[i] ? v[i] : "")) same = 0;
	if (same || !v[2] || !v[2][0]) return;
	for (int i = 0; i < 5; i++) snprintf(rmlvo[i], sizeof rmlvo[i], "%s", v[i] ? v[i] : "");
	fprintf(stderr, "pomelo-compositor: 鍵盤配置 %s%s%s\n", rmlvo[2], rmlvo[3][0] ? "／" : "", rmlvo[3]);
	struct pomelo_keyboard *kb;
	wl_list_for_each(kb, &server->keyboards, link)
		if (!kb->is_virtual) set_default_keymap(kb->wlr_keyboard);
}

static void handle_new_input(struct pomelo_server *server, struct wlr_input_device *device, int is_virtual)
{
	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		new_keyboard(server, device, is_virtual);
		break;
	case WLR_INPUT_DEVICE_POINTER:
		wlr_cursor_attach_input_device(server->cursor, device);
		break;
	default:
		break;
	}
	uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
	if (!wl_list_empty(&server->keyboards)) caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	wlr_seat_set_capabilities(server->seat, caps);
}

void pomelo_handle_new_input(struct pomelo_server *server, struct wlr_input_device *device)
{
	handle_new_input(server, device, 0);
}

static void new_input(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = wl_container_of(listener, server, new_input);
	pomelo_handle_new_input(server, data);
}

/* 虛擬輸入裝置（virtual-keyboard / virtual-pointer protocol）：給 wtype/wlrctl 這類工具用，
 * 也是這次驗證鍵盤/滑鼠動作用的自動化測試管道（headless backend 沒有真正的輸入裝置）。
 * 跟真實裝置走同一條路，只差虛擬鍵盤保留它自己的 keymap。 */
static void new_virtual_keyboard(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = wl_container_of(listener, server, new_virtual_keyboard);
	struct wlr_virtual_keyboard_v1 *vkbd = data;
	handle_new_input(server, &vkbd->keyboard.base, 1);
}

static void new_virtual_pointer(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = wl_container_of(listener, server, new_virtual_pointer);
	struct wlr_virtual_pointer_v1_new_pointer_event *event = data;
	pomelo_handle_new_input(server, &event->new_pointer->pointer.base);
}

static void seat_request_cursor(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = wl_container_of(listener, server, request_cursor);
	struct wlr_seat_pointer_request_set_cursor_event *event = data;
	/* 只接受指標目前所在的程式：不然背景的程式也能把游標換掉或藏起來 */
	if (server->seat->pointer_state.focused_client != event->seat_client) return;
	wlr_cursor_set_surface(server->cursor, event->surface, event->hotspot_x, event->hotspot_y);
}

static void seat_request_set_selection(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = wl_container_of(listener, server, request_set_selection);
	struct wlr_seat_request_set_selection_event *event = data;
	wlr_seat_set_selection(server->seat, event->source, event->serial);
}

void pomelo_begin_interactive(struct pomelo_view *view, enum pomelo_cursor_mode mode, int edges)
{
	struct pomelo_server *server = view->server;
	server->cursor_mode = mode;
	server->grabbed_view = view;
	server->grab_edges = edges;
	server->grab_ox = view->x; server->grab_oy = view->y;
	server->grab_ow = view->w; server->grab_oh = view->h;
	server->grab_x = server->cursor->x - view->x;
	server->grab_y = server->cursor->y - view->y;
	server->grab_start_x = server->cursor->x;
	server->grab_start_y = server->cursor->y;
}

void pomelo_seat_init(struct pomelo_server *server)
{
	load_system_layout();
	wl_list_init(&server->keyboards);

	server->cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(server->cursor, server->output_layout);
	server->xcursor_mgr = wlr_xcursor_manager_create(NULL, 24);
	wlr_xcursor_manager_load(server->xcursor_mgr, 1);

	server->cursor_motion.notify = cursor_motion;
	wl_signal_add(&server->cursor->events.motion, &server->cursor_motion);
	server->cursor_motion_absolute.notify = cursor_motion_absolute;
	wl_signal_add(&server->cursor->events.motion_absolute, &server->cursor_motion_absolute);
	server->cursor_button.notify = cursor_button;
	wl_signal_add(&server->cursor->events.button, &server->cursor_button);
	server->cursor_axis.notify = cursor_axis;
	wl_signal_add(&server->cursor->events.axis, &server->cursor_axis);
	server->cursor_frame.notify = cursor_frame;
	wl_signal_add(&server->cursor->events.frame, &server->cursor_frame);
	swipe_begin_l.notify = swipe_begin;   wl_signal_add(&server->cursor->events.swipe_begin, &swipe_begin_l);
	swipe_update_l.notify = swipe_update; wl_signal_add(&server->cursor->events.swipe_update, &swipe_update_l);
	swipe_end_l.notify = swipe_end;       wl_signal_add(&server->cursor->events.swipe_end, &swipe_end_l);

	server->new_input.notify = new_input;
	wl_signal_add(&server->backend->events.new_input, &server->new_input);

	server->seat = wlr_seat_create(server->wl_display, "seat0");
	server->request_cursor.notify = seat_request_cursor;
	wl_signal_add(&server->seat->events.request_set_cursor, &server->request_cursor);
	server->request_set_selection.notify = seat_request_set_selection;
	wl_signal_add(&server->seat->events.request_set_selection, &server->request_set_selection);
	drag_server = server;
	request_start_drag_l.notify = seat_request_start_drag;
	wl_signal_add(&server->seat->events.request_start_drag, &request_start_drag_l);
	start_drag_l.notify = seat_start_drag;
	wl_signal_add(&server->seat->events.start_drag, &start_drag_l);

	server->virtual_keyboard_mgr = wlr_virtual_keyboard_manager_v1_create(server->wl_display);
	pomelo_privileged(server->virtual_keyboard_mgr->global);
	server->new_virtual_keyboard.notify = new_virtual_keyboard;
	wl_signal_add(&server->virtual_keyboard_mgr->events.new_virtual_keyboard, &server->new_virtual_keyboard);
	server->virtual_pointer_mgr = wlr_virtual_pointer_manager_v1_create(server->wl_display);
	pomelo_privileged(server->virtual_pointer_mgr->global);
	server->new_virtual_pointer.notify = new_virtual_pointer;
	wl_signal_add(&server->virtual_pointer_mgr->events.new_virtual_pointer, &server->new_virtual_pointer);
}

void pomelo_seat_finish(struct pomelo_server *server)
{
	wl_list_remove(&server->new_virtual_keyboard.link);
	wl_list_remove(&server->new_virtual_pointer.link);
	wl_list_remove(&server->request_set_selection.link);
	wl_list_remove(&request_start_drag_l.link);
	wl_list_remove(&start_drag_l.link);
	wl_list_remove(&swipe_begin_l.link);
	wl_list_remove(&swipe_update_l.link);
	wl_list_remove(&swipe_end_l.link);
}
