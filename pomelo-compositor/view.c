/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 視窗的共用操作：XWayland 的視窗（X11 程式，包括全部 pomelo-* 程式）跟原生 Wayland 的視窗
 * （xdg-shell：GTK、Qt、Firefox、Chromium…）在 manage.c、deco.c、seat.c 裡一視同仁，
 * 兩邊不一樣的地方都包在這裡。 */
#include <stdlib.h>
#include <string.h>
#include "pomelo-compositor.h"

#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))

struct wlr_surface *pomelo_view_surface(struct pomelo_view *v)
{
	if (v->xdg) return v->xdg->base->surface;
	return v->xsurface ? v->xsurface->surface : NULL;
}

const char *pomelo_view_title(struct pomelo_view *v)
{
	if (v->xdg) return v->xdg->title;
	return v->xsurface ? v->xsurface->title : NULL;
}

/* X 的 WM_CLASS 或 Wayland 的 app_id */
const char *pomelo_view_class(struct pomelo_view *v)
{
	const char *c = v->xdg ? v->xdg->app_id : v->xsurface ? v->xsurface->class : NULL;
	return c ? c : "";
}

/* 是不是 parent 的對話框（restack 時跟著主視窗一起拉到前面） */
int pomelo_view_is_child_of(struct pomelo_view *v, struct pomelo_view *parent)
{
	if (v->xdg && parent->xdg) return v->xdg->parent == parent->xdg;
	if (v->xsurface && parent->xsurface) return v->xsurface->parent == parent->xsurface;
	return 0;
}

/* 位置、大小改了以後告訴程式。X 的視窗要知道自己在螢幕上的絕對位置（XWayland 用來判斷點擊），
 * Wayland 的視窗只要大小（位置是 compositor 的事）：大小沒變就不送，免得程式重畫 */
void pomelo_view_configure(struct pomelo_view *v)
{
	if (v->xdg) {
		if (v->xdg->scheduled.width != v->w || v->xdg->scheduled.height != v->h ||
		    v->xdg->current.width != v->w || v->xdg->current.height != v->h)
			wlr_xdg_toplevel_set_size(v->xdg, v->w, v->h);
		return;
	}
	if (v->xsurface)
		wlr_xwayland_surface_configure(v->xsurface, v->x + pomelo_bw(v), v->y + pomelo_th(v), v->w, v->h);
}

void pomelo_view_set_fullscreen(struct pomelo_view *v, int on)
{
	if (v->xdg) wlr_xdg_toplevel_set_fullscreen(v->xdg, on);
	else if (v->xsurface) wlr_xwayland_surface_set_fullscreen(v->xsurface, on);
}

void pomelo_view_set_maximized(struct pomelo_view *v, int on)
{
	if (v->xdg) wlr_xdg_toplevel_set_maximized(v->xdg, on);
	else if (v->xsurface) wlr_xwayland_surface_set_maximized(v->xsurface, on);
}

/* Wayland 沒有「最小化了」這個狀態可以告訴程式（只能程式要求），只有 X 要 */
void pomelo_view_set_minimized(struct pomelo_view *v, int on)
{
	if (v->xsurface) wlr_xwayland_surface_set_minimized(v->xsurface, on);
}

void pomelo_view_activate(struct pomelo_view *v, int on)
{
	if (v->xdg) wlr_xdg_toplevel_set_activated(v->xdg, on);
	else if (v->xsurface) wlr_xwayland_surface_activate(v->xsurface, on);
}

void pomelo_view_close(struct pomelo_view *v)
{
	if (v->xdg) wlr_xdg_toplevel_send_close(v->xdg);
	else if (v->xsurface) wlr_xwayland_surface_close(v->xsurface);
}

/* X 的堆疊順序要跟畫面一致（XWayland 用它判斷游標底下是哪個 X 視窗，見 manage.c 的 restack）；
 * Wayland 的視窗沒有這回事，畫面上的順序就是全部 */
void pomelo_view_stack(struct pomelo_view *v, int above)
{
	if (v->xsurface) wlr_xwayland_surface_restack(v->xsurface, NULL, above ? XCB_STACK_MODE_ABOVE : XCB_STACK_MODE_BELOW);
}

/* 初始擺放：置中在目前監視器上，多個視窗重疊時錯開一點，對齊 pomelo-wm 的 manage() */
void pomelo_place_initial(struct pomelo_view *v)
{
	struct pomelo_server *server = v->server;
	int mon = pomelo_pointer_mon(server);
	Rect r = pomelo_workarea(server, mon);
	v->w = MIN(v->w, r.w - 2 * pomelo_bw(v));
	v->h = MIN(v->h, r.h - pomelo_th(v) - pomelo_bw(v));
	v->x = r.x + (r.w - pomelo_fw(v)) / 2;
	v->y = r.y + (r.h - pomelo_fh(v)) / 3;
	for (int tries = 0; tries < 20; tries++) {
		int clash = 0;
		struct pomelo_view *o;
		wl_list_for_each(o, &server->views, link)
			if (o != v && !o->minimized && (o->ws == v->ws || o->sticky || v->sticky) && o->x == v->x && o->y == v->y) clash = 1;
		if (!clash) break;
		v->x += 26; v->y += 26;
	}
	v->x = MAX(r.x, MIN(v->x, r.x + r.w - pomelo_fw(v)));
	v->y = MAX(r.y, MIN(v->y, r.y + r.h - pomelo_fh(v)));
}

/* 原生 Wayland 的 CSD 程式：surface 外圍有一圈自己畫的陰影，真正的視窗從 (gx, gy) 開始 */
void pomelo_view_geo_offset(struct pomelo_view *v, int *gx, int *gy)
{
	*gx = *gy = 0;
	if (!v->xdg) return;
	struct wlr_box b;
	wlr_xdg_surface_get_geometry(v->xdg->base, &b);
	if (b.width > 0 && b.height > 0) { *gx = b.x; *gy = b.y; }
}

/* 視窗從畫面上拿掉時的清理，map 過的才需要（frame_tree 非 NULL），重複呼叫無害。
 * 正常由 unmap 觸發，但程式被直接 kill 掉時 dissociate／destroy 可能比 unmap 先到——
 * dissociate 會拆掉 unmap 的監聽，所以這兩條路徑也要呼叫，不然視窗被釋放了卻還留在
 * server->views 跟 server->sel 裡，下次換焦點就讀到已釋放的記憶體讓 compositor 當掉。
 * 順序也有講究：要先從清單移除、清掉 sel 再挑下一個焦點，不然 pomelo_focus(NULL) 會
 * 挑回清單第一個——也就是這個正要關掉的視窗本身。 */
void pomelo_view_teardown(struct pomelo_view *view)
{
	if (!view->frame_tree) return;
	struct pomelo_server *server = view->server;
	pomelo_ws_view_gone(view);
	pomelo_ftl_unmap(view);
	if (server->overview_active) pomelo_overview_cancel(server);
	if (server->grabbed_view == view) {
		server->grabbed_view = NULL;
		server->cursor_mode = POMELO_CURSOR_PASSTHROUGH;
	}
	wl_list_remove(&view->link);
	struct wlr_surface *s = pomelo_view_surface(view);
	if (server->sel == view) {
		server->sel = NULL;
		pomelo_focus(server, NULL);
	} else if (s && server->seat->keyboard_state.focused_surface == s) {
		pomelo_keyboard_fallback(server);   /* 拿著鍵盤焦點的提示框、登入畫面關掉了：交給下一個 */
	}
	pomelo_fade_cancel(view);
	pomelo_deco_destroy(view);
	wlr_scene_node_destroy(&view->frame_tree->node);
	view->frame_tree = NULL;
	view->content_tree = NULL;
	view->popup_tree = NULL;
	view->border_rect = NULL;
	view->deco_buffer = NULL;
	view->shadow_tree = NULL;
}
