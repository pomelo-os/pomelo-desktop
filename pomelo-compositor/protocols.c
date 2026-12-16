/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 原生 Wayland 程式需要、但不必另外寫一個檔案的小協定（0.40）：
 *   viewporter、presentation-time、single-pixel-buffer、fractional-scale：影片、瀏覽器畫面縮放與時序，wlroots 自己處理；
 *   primary selection（選取就複製、中鍵貼上）、data-control（剪貼簿管理員）；
 *   cursor-shape：程式說要哪種游標（文字、手指…），不用自己帶游標圖；
 *   xdg-activation：程式要求到前景（點了終端機裡的連結，瀏覽器跳出來）；
 *   pointer-constraints＋relative-pointer：遊戲、3D 程式把滑鼠鎖在視窗裡、讀相對移動；
 *   keyboard-shortcuts-inhibit：虛擬機器、遠端桌面這類程式拿到焦點時，Super 這些快捷鍵交給它；
 *   security-context＋全域篩選：XWayland 專用的協定只給 XWayland 看，Flatpak 等沙箱裡的程式看不到
 *   截圖、虛擬鍵盤滑鼠、輸入法、剪貼簿監看、視窗清單、面板層這些特權協定（不然沙箱裡的程式可以偷看螢幕、假造按鍵）。 */
#include <stdlib.h>
#include "pomelo-compositor.h"
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_keyboard_shortcuts_inhibit_v1.h>
#include <wlr/types/wlr_security_context_v1.h>
#include <wlr/xwayland/shell.h>

static struct pomelo_server *S_;
static struct wlr_cursor_shape_manager_v1 *shape_mgr;
static struct wlr_relative_pointer_manager_v1 *rel_mgr;
static struct wlr_pointer_constraints_v1 *constraints;
static struct wlr_pointer_constraint_v1 *active_constraint;
static struct wlr_keyboard_shortcuts_inhibit_manager_v1 *ksi_mgr;
static struct wl_listener primary_l, shape_l, activate_l, constraint_l, ptr_focus_l, ksi_l, constraint_destroy_l;
static struct wlr_security_context_manager_v1 *sc_mgr;
static const struct wl_global *privileged[32];
static int npriv;

/* 特權協定：沙箱裡的程式（security-context 標記過的連線）看不到 */
void pomelo_privileged(const struct wl_global *g)
{
	if (g && npriv < (int)(sizeof privileged / sizeof *privileged)) privileged[npriv++] = g;
}

static bool global_filter(const struct wl_client *client, const struct wl_global *global, void *data)
{
	struct pomelo_server *s = data;
	struct wl_client *xw = s->xwayland && s->xwayland->server ? s->xwayland->server->client : NULL;
	if ((s->xwayland && s->xwayland->shell_v1 && global == s->xwayland->shell_v1->global) || global == pomelo_kbgrab_global())
		return client == xw;
	if (sc_mgr && wlr_security_context_manager_v1_lookup_client(sc_mgr, (struct wl_client *)client))
		for (int i = 0; i < npriv; i++)
			if (privileged[i] == global) return false;
	return true;
}

/* ---- 剪貼簿：選取就複製（中鍵貼上） ---- */

static void request_primary(struct wl_listener *l, void *data)
{
	(void)l;
	struct wlr_seat_request_set_primary_selection_event *e = data;
	wlr_seat_set_primary_selection(S_->seat, e->source, e->serial);
}

/* ---- 游標形狀 ---- */

static void request_shape(struct wl_listener *l, void *data)
{
	(void)l;
	struct wlr_cursor_shape_manager_v1_request_set_shape_event *e = data;
	if (S_->cursor_mode != POMELO_CURSOR_PASSTHROUGH) return;   /* 正在拖視窗：用我們的游標 */
	if (e->seat_client != S_->seat->pointer_state.focused_client) return;
	wlr_cursor_set_xcursor(S_->cursor, S_->xcursor_mgr, wlr_cursor_shape_v1_name(e->shape));
}

/* ---- 要求到前景 ---- */

static void request_activate(struct wl_listener *l, void *data)
{
	(void)l;
	struct wlr_xdg_activation_v1_request_activate_event *e = data;
	struct wlr_xdg_surface *xs = wlr_xdg_surface_try_from_wlr_surface(e->surface);
	if (!xs || xs->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL || !xs->data) return;
	struct pomelo_view *v = xs->data;
	if (!v->frame_tree) return;
	/* 有人在全螢幕看影片、玩遊戲時不要搶過去 */
	if (S_->sel && S_->sel != v && S_->sel->fullscreen) return;
	pomelo_activate_view(v);
}

/* ---- 滑鼠鎖定與相對移動 ---- */

static void constraint_set(struct wlr_pointer_constraint_v1 *c)
{
	if (active_constraint == c) return;
	if (active_constraint) {
		wlr_pointer_constraint_v1_send_deactivated(active_constraint);
		wl_list_remove(&constraint_destroy_l.link);
	}
	active_constraint = c;
	if (c) {
		wl_signal_add(&c->events.destroy, &constraint_destroy_l);
		wlr_pointer_constraint_v1_send_activated(c);
	}
}

static void constraint_destroy(struct wl_listener *l, void *data)
{
	(void)l; (void)data;
	wl_list_remove(&constraint_destroy_l.link);
	active_constraint = NULL;
}

static void constraint_for_focus(void)
{
	struct wlr_surface *s = S_->seat->pointer_state.focused_surface;
	constraint_set(s ? wlr_pointer_constraints_v1_constraint_for_surface(constraints, s, S_->seat) : NULL);
}

static void new_constraint(struct wl_listener *l, void *data)
{
	(void)l;
	struct wlr_pointer_constraint_v1 *c = data;
	if (c->surface == S_->seat->pointer_state.focused_surface) constraint_set(c);
}

static void pointer_focus(struct wl_listener *l, void *data) { (void)l; (void)data; constraint_for_focus(); }

/* seat.c 的滑鼠移動：先送相對移動，再看鎖定。回傳 1 = 游標不動（鎖住了）；限制在範圍內時改寫 dx、dy */
int pomelo_pointer_motion(uint32_t time_msec, double *dx, double *dy, double ux, double uy)
{
	wlr_relative_pointer_manager_v1_send_relative_motion(rel_mgr, S_->seat, (uint64_t)time_msec * 1000,
	                                                     *dx, *dy, ux, uy);
	struct wlr_pointer_constraint_v1 *c = active_constraint;
	if (!c || S_->cursor_mode != POMELO_CURSOR_PASSTHROUGH) return 0;
	if (c->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) return 1;
	/* 限制在 surface 裡：用 surface 的範圍（不規則的區域取外框） */
	double ox = S_->cursor->x - S_->seat->pointer_state.sx, oy = S_->cursor->y - S_->seat->pointer_state.sy;
	pixman_box32_t *b = pixman_region32_extents(&c->region);
	double x0 = ox + b->x1, y0 = oy + b->y1, x1 = ox + b->x2 - 1, y1 = oy + b->y2 - 1;
	if (b->x2 <= b->x1 || b->y2 <= b->y1) {   /* 沒指定區域＝整個 surface */
		x0 = ox; y0 = oy;
		x1 = ox + c->surface->current.width - 1;
		y1 = oy + c->surface->current.height - 1;
	}
	double nx = S_->cursor->x + *dx, ny = S_->cursor->y + *dy;
	if (nx < x0) nx = x0;
	if (nx > x1) nx = x1;
	if (ny < y0) ny = y0;
	if (ny > y1) ny = y1;
	*dx = nx - S_->cursor->x;
	*dy = ny - S_->cursor->y;
	return 0;
}

/* ---- 快捷鍵交給程式 ---- */

static void new_ksi(struct wl_listener *l, void *data)
{
	(void)l;
	wlr_keyboard_shortcuts_inhibitor_v1_activate(data);
}

/* 鍵盤焦點所在的程式要求自己處理快捷鍵（seat.c 決定要不要跑 compositor 的快捷鍵） */
int pomelo_shortcuts_inhibited(void)
{
	struct wlr_surface *s = S_->seat->keyboard_state.focused_surface;
	if (!s || !ksi_mgr) return 0;
	struct wlr_keyboard_shortcuts_inhibitor_v1 *i;
	wl_list_for_each(i, &ksi_mgr->inhibitors, link)
		if (i->surface == s && i->active) return 1;
	return 0;
}

void pomelo_protocols_init(struct pomelo_server *server)
{
	S_ = server;
	struct wl_display *d = server->wl_display;
	wlr_viewporter_create(d);
	wlr_scene_set_presentation(server->scene, wlr_presentation_create(d, server->backend));
	wlr_single_pixel_buffer_manager_v1_create(d);
	wlr_fractional_scale_manager_v1_create(d, 1);
	wlr_primary_selection_v1_device_manager_create(d);
	pomelo_privileged(wlr_data_control_manager_v1_create(d)->global);
	primary_l.notify = request_primary;
	wl_signal_add(&server->seat->events.request_set_primary_selection, &primary_l);

	shape_mgr = wlr_cursor_shape_manager_v1_create(d, 1);
	shape_l.notify = request_shape;
	wl_signal_add(&shape_mgr->events.request_set_shape, &shape_l);

	struct wlr_xdg_activation_v1 *act = wlr_xdg_activation_v1_create(d);
	activate_l.notify = request_activate;
	wl_signal_add(&act->events.request_activate, &activate_l);

	rel_mgr = wlr_relative_pointer_manager_v1_create(d);
	constraints = wlr_pointer_constraints_v1_create(d);
	constraint_l.notify = new_constraint;
	wl_signal_add(&constraints->events.new_constraint, &constraint_l);
	constraint_destroy_l.notify = constraint_destroy;
	ptr_focus_l.notify = pointer_focus;
	wl_signal_add(&server->seat->pointer_state.events.focus_change, &ptr_focus_l);

	ksi_mgr = wlr_keyboard_shortcuts_inhibit_v1_create(d);
	ksi_l.notify = new_ksi;
	wl_signal_add(&ksi_mgr->events.new_inhibitor, &ksi_l);
	pomelo_privileged(ksi_mgr->global);

	sc_mgr = wlr_security_context_manager_v1_create(d);
	pomelo_privileged(sc_mgr->global);   /* 沙箱裡不能再開沙箱 */
	wl_display_set_global_filter(d, global_filter, server);
}

void pomelo_protocols_finish(void)
{
	struct wl_listener *ls[] = { &primary_l, &shape_l, &activate_l, &constraint_l, &ptr_focus_l, &ksi_l };
	for (unsigned i = 0; i < sizeof ls / sizeof ls[0]; i++) if (ls[i]->link.next) wl_list_remove(&ls[i]->link);
}
