/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 視窗清單協定（wlr-foreign-toplevel-management，0.40）：原生 Wayland 的工作列、Dock（例如 waybar、
 * 之後階段 3 改成原生的 pomelo-panel）靠它知道有哪些視窗、標題、程式、狀態，並且叫回、最小化、
 * 最大化、全螢幕、關閉。X 的視窗與原生視窗一起列出（一般視窗才列，面板、選單、提示框不列）。
 * 這是特權協定：沙箱裡的程式看不到（見 protocols.c）。 */
#include <stdlib.h>
#include "pomelo-compositor.h"

static struct pomelo_server *S_;
static struct wlr_foreign_toplevel_manager_v1 *mgr;

static void req_activate(struct wl_listener *l, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(l, v, ftl_activate);
	pomelo_activate_view(v);
}

static void req_minimize(struct wl_listener *l, void *data)
{
	struct pomelo_view *v = wl_container_of(l, v, ftl_minimize);
	struct wlr_foreign_toplevel_handle_v1_minimized_event *e = data;
	if (e->minimized) pomelo_set_minimized(v, 1);
	else pomelo_activate_view(v);
}

static void req_maximize(struct wl_listener *l, void *data)
{
	struct pomelo_view *v = wl_container_of(l, v, ftl_maximize);
	struct wlr_foreign_toplevel_handle_v1_maximized_event *e = data;
	pomelo_set_zoom(v, e->maximized);
}

static void req_fullscreen(struct wl_listener *l, void *data)
{
	struct pomelo_view *v = wl_container_of(l, v, ftl_fullscreen);
	struct wlr_foreign_toplevel_handle_v1_fullscreen_event *e = data;
	pomelo_set_fullscreen(v, e->fullscreen);
}

static void req_close(struct wl_listener *l, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(l, v, ftl_close);
	pomelo_view_close(v);
}

/* 視窗在哪個螢幕（中心點所在的） */
static void update_output(struct pomelo_view *v)
{
	struct wlr_output *o = wlr_output_layout_output_at(S_->output_layout, v->x + pomelo_fw(v) / 2.0, v->y + pomelo_fh(v) / 2.0);
	if (o == v->ftl_output) return;
	if (v->ftl_output) wlr_foreign_toplevel_handle_v1_output_leave(v->ftl, v->ftl_output);
	if (o) wlr_foreign_toplevel_handle_v1_output_enter(v->ftl, o);
	v->ftl_output = o;
}

void pomelo_ftl_update(struct pomelo_view *v)
{
	if (!v->ftl) return;
	const char *t = pomelo_view_title(v);
	wlr_foreign_toplevel_handle_v1_set_title(v->ftl, t ? t : "");
	wlr_foreign_toplevel_handle_v1_set_app_id(v->ftl, pomelo_view_class(v));
	wlr_foreign_toplevel_handle_v1_set_minimized(v->ftl, v->minimized);
	wlr_foreign_toplevel_handle_v1_set_maximized(v->ftl, v->zoomed);
	wlr_foreign_toplevel_handle_v1_set_fullscreen(v->ftl, v->fullscreen);
	update_output(v);
}

void pomelo_ftl_map(struct pomelo_view *v)
{
	if (!mgr || v->ftl || !v->decorated || v->dock || v->desktop) return;
	v->ftl = wlr_foreign_toplevel_handle_v1_create(mgr);
	if (!v->ftl) return;
	v->ftl_output = NULL;
	v->ftl_activate.notify = req_activate;     wl_signal_add(&v->ftl->events.request_activate, &v->ftl_activate);
	v->ftl_minimize.notify = req_minimize;     wl_signal_add(&v->ftl->events.request_minimize, &v->ftl_minimize);
	v->ftl_maximize.notify = req_maximize;     wl_signal_add(&v->ftl->events.request_maximize, &v->ftl_maximize);
	v->ftl_fullscreen.notify = req_fullscreen; wl_signal_add(&v->ftl->events.request_fullscreen, &v->ftl_fullscreen);
	v->ftl_close.notify = req_close;           wl_signal_add(&v->ftl->events.request_close, &v->ftl_close);
	pomelo_ftl_update(v);
	/* 對話框：標出主視窗（工作列通常不另外列出對話框） */
	struct pomelo_view *p;
	wl_list_for_each(p, &S_->views, link)
		if (p != v && p->ftl && pomelo_view_is_child_of(v, p)) { wlr_foreign_toplevel_handle_v1_set_parent(v->ftl, p->ftl); break; }
	pomelo_ws_notify_window(v);   /* 自訂協定的客戶端（面板）要知道它在哪個桌面 */
}

void pomelo_ftl_unmap(struct pomelo_view *v)
{
	if (!v->ftl) return;
	wl_list_remove(&v->ftl_activate.link);
	wl_list_remove(&v->ftl_minimize.link);
	wl_list_remove(&v->ftl_maximize.link);
	wl_list_remove(&v->ftl_fullscreen.link);
	wl_list_remove(&v->ftl_close.link);
	wlr_foreign_toplevel_handle_v1_destroy(v->ftl);
	v->ftl = NULL;
	v->ftl_output = NULL;
}

/* 換焦點：只有目前的視窗是「作用中」 */
void pomelo_ftl_focus(struct pomelo_server *s)
{
	struct pomelo_view *v;
	wl_list_for_each(v, &s->views, link)
		if (v->ftl) wlr_foreign_toplevel_handle_v1_set_activated(v->ftl, v == s->sel && !v->minimized);
}

/* 視窗移動了：可能換了螢幕 */
void pomelo_ftl_moved(struct pomelo_view *v) { if (v->ftl) update_output(v); }

/* 螢幕拔掉：wlroots 會自己把它從每個視窗的螢幕清單拿掉，我們記著的指標也要清掉 */
void pomelo_ftl_output_gone(struct wlr_output *o)
{
	struct pomelo_view *v;
	wl_list_for_each(v, &S_->views, link)
		if (v->ftl_output == o) v->ftl_output = NULL;
}

void pomelo_ftl_init(struct pomelo_server *server)
{
	S_ = server;
	mgr = wlr_foreign_toplevel_manager_v1_create(server->wl_display);
	if (mgr) pomelo_privileged(mgr->global);
}
