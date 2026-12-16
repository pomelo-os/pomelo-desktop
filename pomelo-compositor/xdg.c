/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 原生 Wayland 程式的視窗（xdg-shell）：GTK、Qt、Firefox、Chromium、Electron…
 * 0.40 以前只有 XWayland，原生程式一律被逼成 X11 模式；現在一般視窗跟 X 的視窗一樣進 server->views，
 * 一樣的焦點、堆疊、最小化、總覽、Dock 叫回。
 *
 * 外框：程式說要伺服器端外框（xdg-decoration 的 server-side，Qt、Firefox 等；GTK3 用 KDE 的舊協定）
 * 就畫 Pomelo 的標題列與圓角；GTK4 這類一定自己畫標題列（CSD）的，就不加外框、也不畫陰影（它自己有）。
 * 彈出選單（xdg_popup）掛在主視窗的畫面底下，跟著主視窗移動，超出螢幕時請程式自己挪進來。 */
#include <stdlib.h>
#include <string.h>
#include "pomelo-compositor.h"

static unsigned long g_seq;

/* CSD 程式的「視窗」比它的 surface 小：外面一圈是它自己畫的陰影與縮放把手，
 * geometry 是去掉那一圈之後真正的視窗範圍 */
static void geometry(struct pomelo_view *v, struct wlr_box *box)
{
	wlr_xdg_surface_get_geometry(v->xdg->base, box);
	if (box->width < 1 || box->height < 1) {
		box->x = box->y = 0;
		box->width = v->xdg->base->surface->current.width;
		box->height = v->xdg->base->surface->current.height;
	}
}

/* 程式畫面在外框裡的位置：外框的左邊框、標題列，再扣掉 CSD 的陰影那一圈 */
static void place_content(struct pomelo_view *v)
{
	int gx, gy;
	pomelo_view_geo_offset(v, &gx, &gy);
	wlr_scene_node_set_position(&v->content_tree->node, pomelo_bw(v) - gx, pomelo_th(v) - gy);
	if (v->popup_tree) wlr_scene_node_set_position(&v->popup_tree->node, pomelo_bw(v) - gx, pomelo_th(v) - gy);
}

static void set_csd(struct pomelo_view *v, int csd)
{
	if (v->csd == csd) return;
	v->csd = csd;
	if (!v->frame_tree) return;   /* 還沒 map：map 時照新的設定建外框 */
	if (csd) pomelo_deco_remove(v);
	else pomelo_deco_create(v);
	pomelo_apply_geom(v);
	pomelo_shadow_refresh(v);
}

static struct wlr_server_decoration_manager *kde_mgr;

/* KDE 外框協定：GTK4 會在 surface 還沒變成 xdg toplevel 前就建好外框物件（那時 kde_apply 找不到視窗），
 * 所以 map 時再找一次這個 surface 談好的模式 */
static void kde_sync(struct pomelo_view *v)
{
	if (!kde_mgr || v->xdg_deco) return;
	struct wlr_server_decoration *d;
	wl_list_for_each(d, &kde_mgr->decorations, link)
		if (d->surface == v->xdg->base->surface) { v->csd = d->mode != WLR_SERVER_DECORATION_MANAGER_MODE_SERVER; return; }
}

static void xdg_map(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(listener, v, map);
	struct pomelo_server *server = v->server;
	struct wlr_box g;
	geometry(v, &g);
	v->decorated = 1;
	kde_sync(v);   /* 先決定有沒有外框，擺放位置才算得對 */
	v->w = g.width;
	v->h = g.height;
	v->seq = ++g_seq;
	pomelo_ws_view_map(v);
	pomelo_place_initial(v);
	/* 對話框：擺在主視窗正中間（GTK、Qt 的對話框都有 parent） */
	if (v->xdg->parent && v->xdg->parent->base->data) {
		struct pomelo_view *p = v->xdg->parent->base->data;
		if (p->frame_tree) {
			v->x = p->x + (pomelo_fw(p) - pomelo_fw(v)) / 2;
			v->y = p->y + (pomelo_fh(p) - pomelo_fh(v)) / 3;
		}
	}
	v->frame_tree = wlr_scene_tree_create(&server->scene->tree);
	v->frame_tree->node.data = v;
	v->content_tree = wlr_scene_subsurface_tree_create(v->frame_tree, v->xdg->base->surface);
	pomelo_deco_create(v);   /* CSD 的程式不會建 */
	v->popup_tree = wlr_scene_tree_create(v->frame_tree);
	wl_list_insert(&server->views, &v->link);
	pomelo_apply_geom(v);
	pomelo_ws_refresh(v);
	place_content(v);
	pomelo_shadow_refresh(v);
	pomelo_fade_in(v);
	pomelo_xbridge_map(v);   /* 在 X 那邊放替身，Dock 才看得到 */
	pomelo_ftl_map(v);
	pomelo_focus(server, v);
	if (v->xdg->requested.fullscreen) pomelo_set_fullscreen(v, 1);
	else if (v->xdg->requested.maximized) pomelo_set_zoom(v, 1);
}

static void xdg_unmap(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(listener, v, unmap);
	pomelo_xbridge_unmap(v);
	pomelo_view_teardown(v);
}

/* 程式送新畫面：大小可能變了（回應我們的縮放、或自己改大小），外框跟著調。
 * 從左邊、上邊拉大小時，程式不一定照我們要的大小（有最小尺寸、字元格大小），右下角要固定住 */
static void xdg_commit(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(listener, v, xdg_commit);
	struct wlr_xdg_surface *xs = v->xdg->base;
	if (xs->initial_commit) {
		/* 第一次 commit：告訴程式我們支援哪些視窗動作（CSD 程式照這個決定標題列要有哪些按鈕），
		 * 外框要伺服器端的話現在才能回覆（surface 還沒初始化前不能送 configure） */
		wlr_xdg_toplevel_set_wm_capabilities(v->xdg, WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE |
		                                     WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN |
		                                     WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE);
		if (v->xdg_deco)
			wlr_xdg_toplevel_decoration_v1_set_mode(v->xdg_deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
		return;
	}
	if (!v->frame_tree || v->server->overview_active) return;
	struct wlr_box g;
	geometry(v, &g);
	if (g.width == v->w && g.height == v->h) { place_content(v); pomelo_xbridge_moved(v); return; }
	struct pomelo_server *s = v->server;
	if (s->grabbed_view == v && s->cursor_mode == POMELO_CURSOR_RESIZE) {
		if (s->grab_edges & EDGE_L) v->x = s->grab_ox + s->grab_ow - g.width;
		if (s->grab_edges & EDGE_T) v->y = s->grab_oy + s->grab_oh - g.height;
	}
	v->w = g.width;
	v->h = g.height;
	/* 程式自己改了大小（不是在回應我們）：wlroots 記著的「要求大小」也要跟上，不然之後任何 configure
	 * （例如點一下換成作用中）都會把舊大小再送一次，把視窗縮回去 */
	if (wl_list_empty(&xs->configure_list) && !xs->configure_idle &&
	    v->xdg->scheduled.width > 0 && v->xdg->scheduled.height > 0 &&
	    (v->xdg->scheduled.width != g.width || v->xdg->scheduled.height != g.height))
		wlr_xdg_toplevel_set_size(v->xdg, g.width, g.height);
	wlr_scene_node_set_position(&v->frame_tree->node, v->x, v->y);
	place_content(v);
	pomelo_deco_redraw(v);
	pomelo_shadow_refresh(v);
	pomelo_xbridge_moved(v);
}

static void xdg_request_move(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(listener, v, request_move);
	if (v->frame_tree && !v->fullscreen) pomelo_begin_interactive(v, POMELO_CURSOR_MOVE, 0);
}

static void xdg_request_resize(struct wl_listener *listener, void *data)
{
	struct pomelo_view *v = wl_container_of(listener, v, request_resize);
	struct wlr_xdg_toplevel_resize_event *ev = data;
	if (!v->frame_tree || v->fullscreen) return;
	int e = 0;
	if (ev->edges & WLR_EDGE_LEFT) e |= EDGE_L;
	if (ev->edges & WLR_EDGE_RIGHT) e |= EDGE_R;
	if (ev->edges & WLR_EDGE_TOP) e |= EDGE_T;
	if (ev->edges & WLR_EDGE_BOTTOM) e |= EDGE_B;
	pomelo_begin_interactive(v, POMELO_CURSOR_RESIZE, e);
}

/* 規定：程式要求最大化、全螢幕，不管答不答應都要回一個 configure */
static void xdg_request_maximize(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(listener, v, request_maximize);
	if (v->frame_tree) pomelo_set_zoom(v, v->xdg->requested.maximized);
	if (v->xdg->base->initialized) wlr_xdg_surface_schedule_configure(v->xdg->base);
}

static void xdg_request_fullscreen(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(listener, v, request_fullscreen);
	if (v->frame_tree) pomelo_set_fullscreen(v, v->xdg->requested.fullscreen);
	if (v->xdg->base->initialized) wlr_xdg_surface_schedule_configure(v->xdg->base);
}

static void xdg_request_minimize(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(listener, v, request_minimize);
	if (v->frame_tree) pomelo_set_minimized(v, 1);
}

static void xdg_set_title(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(listener, v, set_title);
	pomelo_deco_redraw(v);
	pomelo_xbridge_update(v);
	pomelo_ftl_update(v);
}

/* app_id 決定 Dock 認得是哪個程式（圖示、名稱） */
static void xdg_set_app_id(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(listener, v, set_app_id);
	pomelo_xbridge_update(v);
	pomelo_ftl_update(v);
}

static void xdg_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(listener, v, destroy);
	pomelo_view_teardown(v);
	pomelo_fade_cancel(v);
	if (v->xdg_deco) {
		wl_list_remove(&v->deco_request_mode.link);
		wl_list_remove(&v->deco_destroy.link);
	}
	wl_list_remove(&v->map.link);
	wl_list_remove(&v->unmap.link);
	wl_list_remove(&v->xdg_commit.link);
	wl_list_remove(&v->destroy.link);
	wl_list_remove(&v->request_move.link);
	wl_list_remove(&v->request_resize.link);
	wl_list_remove(&v->request_maximize.link);
	wl_list_remove(&v->request_fullscreen.link);
	wl_list_remove(&v->request_minimize.link);
	wl_list_remove(&v->set_title.link);
	wl_list_remove(&v->set_app_id.link);
	v->xdg->base->data = NULL;
	free(v);
}

/* 彈出選單超出螢幕：請程式自己挪進來（往上開、往左開…），範圍是游標所在的螢幕，換算成主視窗畫面的座標 */
static void unconstrain_popup(struct wlr_xdg_popup *popup, struct pomelo_view *top)
{
	if (!top || !top->content_tree) return;
	int lx, ly;
	wlr_scene_node_coords(&top->content_tree->node, &lx, &ly);
	struct pomelo_server *s = top->server;
	Rect m = s->mons[pomelo_mon_at(s, top->x + pomelo_fw(top) / 2, top->y + pomelo_fh(top) / 2)];
	struct wlr_box box = { m.x - lx, m.y - ly, m.w, m.h };
	wlr_xdg_popup_unconstrain_from_box(popup, &box);
}

/* 有 grab 的彈出選單（xdg_popup.grab）：出現時鍵盤焦點要給它（Esc、上下鍵才收得到；wlroots 只接管 grab，不會自己換焦點），
 * 收掉後把焦點還給原本的視窗（或拿著鍵盤的 layer 視窗） */
struct popup_kb { struct wlr_xdg_popup *popup; struct wl_listener map, unmap, destroy; };
static struct pomelo_server *S_;

static void popup_kb_map(struct wl_listener *li, void *data)
{
	(void)data;
	struct popup_kb *pk = wl_container_of(li, pk, map);
	if (!pk->popup->seat || pomelo_locked()) return;   /* 沒有 grab 的 popup（提示框之類）不碰鍵盤 */
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(S_->seat);
	/* 直接 enter，不走 notify：grab 開著時 notify_enter 會被 xdg popup 的鍵盤 grab 吃掉（它的 enter 什麼都不做） */
	wlr_seat_keyboard_enter(S_->seat, pk->popup->base->surface,
		kb ? kb->keycodes : NULL, kb ? kb->num_keycodes : 0, kb ? &kb->modifiers : NULL);
}
/* popup 收掉時 xdg 的鍵盤 grab 還沒結束，notify_enter 會被它吃掉（程式的選單用 Esc 關掉之後，鍵盤焦點沒回到視窗，
 * 要再點一下才能打字）：等 grab 結束（回到事件迴圈）再還焦點 */
static void popup_kb_idle(void *data)
{
	(void)data;
	if (!S_->seat->keyboard_state.focused_surface || S_->seat->keyboard_state.focused_surface->mapped == false)
		pomelo_keyboard_fallback(S_);
}
static void popup_kb_unmap(struct wl_listener *li, void *data)
{
	(void)data;
	struct popup_kb *pk = wl_container_of(li, pk, unmap);
	if (S_->seat->keyboard_state.focused_surface == pk->popup->base->surface) {
		pomelo_keyboard_fallback(S_);
		wl_event_loop_add_idle(wl_display_get_event_loop(S_->wl_display), popup_kb_idle, NULL);
	}
}
static void popup_kb_destroy(struct wl_listener *li, void *data)
{
	(void)data;
	struct popup_kb *pk = wl_container_of(li, pk, destroy);
	wl_list_remove(&pk->map.link);
	wl_list_remove(&pk->unmap.link);
	wl_list_remove(&pk->destroy.link);
	free(pk);
}
void pomelo_popup_track(struct wlr_xdg_popup *popup)
{
	struct popup_kb *pk = calloc(1, sizeof *pk);
	if (!pk) return;
	pk->popup = popup;
	pk->map.notify = popup_kb_map;         wl_signal_add(&popup->base->surface->events.map, &pk->map);
	pk->unmap.notify = popup_kb_unmap;     wl_signal_add(&popup->base->surface->events.unmap, &pk->unmap);
	pk->destroy.notify = popup_kb_destroy; wl_signal_add(&popup->base->events.destroy, &pk->destroy);
}

static void new_popup(struct wlr_xdg_surface *xs)
{
	struct wlr_xdg_popup *popup = xs->popup;
	struct wlr_xdg_surface *parent = popup->parent ? wlr_xdg_surface_try_from_wlr_surface(popup->parent) : NULL;
	if (!parent || !parent->data) return;   /* 掛在 layer-shell 的面板上的選單：之後處理 */
	struct wlr_scene_tree *parent_tree;
	struct pomelo_view *top;
	if (parent->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL) {
		top = parent->data;
		parent_tree = top->popup_tree ? top->popup_tree : top->content_tree;
		if (top->popup_tree) wlr_scene_node_raise_to_top(&top->popup_tree->node);   /* 外框之後改過也一樣在最上面 */
	} else {
		parent_tree = parent->data;
		/* 子選單：往上找到主視窗 */
		struct wlr_xdg_surface *p = parent;
		while (p && p->role == WLR_XDG_SURFACE_ROLE_POPUP)
			p = p->popup->parent ? wlr_xdg_surface_try_from_wlr_surface(p->popup->parent) : NULL;
		top = p && p->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL ? p->data : NULL;
	}
	if (!parent_tree) return;
	xs->data = wlr_scene_xdg_surface_create(parent_tree, xs);
	unconstrain_popup(popup, top);
	pomelo_popup_track(popup);
}

static void new_xdg_surface(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = wl_container_of(listener, server, new_xdg_surface);
	struct wlr_xdg_surface *xs = data;
	if (xs->role == WLR_XDG_SURFACE_ROLE_POPUP) { new_popup(xs); return; }
	if (xs->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL) return;

	struct pomelo_view *v = calloc(1, sizeof *v);
	v->server = server;
	v->xdg = xs->toplevel;
	v->csd = 1;   /* 沒有談外框的程式（GTK4…）一律自己畫 */
	v->opacity = 1;
	xs->data = v;

	v->map.notify = xdg_map;
	wl_signal_add(&xs->surface->events.map, &v->map);
	v->unmap.notify = xdg_unmap;
	wl_signal_add(&xs->surface->events.unmap, &v->unmap);
	v->xdg_commit.notify = xdg_commit;
	wl_signal_add(&xs->surface->events.commit, &v->xdg_commit);
	v->destroy.notify = xdg_destroy;
	wl_signal_add(&xs->events.destroy, &v->destroy);
	v->request_move.notify = xdg_request_move;
	wl_signal_add(&xs->toplevel->events.request_move, &v->request_move);
	v->request_resize.notify = xdg_request_resize;
	wl_signal_add(&xs->toplevel->events.request_resize, &v->request_resize);
	v->request_maximize.notify = xdg_request_maximize;
	wl_signal_add(&xs->toplevel->events.request_maximize, &v->request_maximize);
	v->request_fullscreen.notify = xdg_request_fullscreen;
	wl_signal_add(&xs->toplevel->events.request_fullscreen, &v->request_fullscreen);
	v->request_minimize.notify = xdg_request_minimize;
	wl_signal_add(&xs->toplevel->events.request_minimize, &v->request_minimize);
	v->set_title.notify = xdg_set_title;
	wl_signal_add(&xs->toplevel->events.set_title, &v->set_title);
	v->set_app_id.notify = xdg_set_app_id;
	wl_signal_add(&xs->toplevel->events.set_app_id, &v->set_app_id);
}

/* ------------------------------------------------------------------ */
/* 外框協商                                                             */
/* ------------------------------------------------------------------ */

/* xdg-decoration：程式問「外框誰畫」，一律回答我們畫（Pomelo 的標題列、圓角、陰影，跟 X 程式一致）。
 * 程式堅持自己畫的（例如它的設定裡打開了自己的標題列），照樣回答伺服器端：規定由 compositor 決定。 */
static void deco_request_mode(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(listener, v, deco_request_mode);
	if (v->xdg->base->initialized)
		wlr_xdg_toplevel_decoration_v1_set_mode(v->xdg_deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static void deco_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(listener, v, deco_destroy);
	wl_list_remove(&v->deco_request_mode.link);
	wl_list_remove(&v->deco_destroy.link);
	v->xdg_deco = NULL;
	set_csd(v, 1);
}

static void new_xdg_deco(struct wl_listener *listener, void *data)
{
	(void)listener;
	struct wlr_xdg_toplevel_decoration_v1 *deco = data;
	struct pomelo_view *v = deco->toplevel->base->data;
	if (!v) return;
	v->xdg_deco = deco;
	v->deco_request_mode.notify = deco_request_mode;
	wl_signal_add(&deco->events.request_mode, &v->deco_request_mode);
	v->deco_destroy.notify = deco_destroy;
	wl_signal_add(&deco->events.destroy, &v->deco_destroy);
	set_csd(v, 0);
	if (deco->toplevel->base->initialized)
		wlr_xdg_toplevel_decoration_v1_set_mode(deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

/* KDE 的舊外框協定（GTK3 用）：每個視窗一個物件，mode 是「誰畫外框」，程式可以中途改 */
struct kde_deco {
	struct wlr_server_decoration *d;
	struct wl_listener mode, destroy;
};

static void kde_apply(struct kde_deco *k)
{
	struct wlr_xdg_surface *xs = wlr_xdg_surface_try_from_wlr_surface(k->d->surface);
	if (!xs || xs->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL || !xs->data) return;
	struct pomelo_view *v = xs->data;
	if (v->xdg_deco) return;   /* 也談了 xdg-decoration 的以那個為準 */
	set_csd(v, k->d->mode != WLR_SERVER_DECORATION_MANAGER_MODE_SERVER);
}

static void kde_mode(struct wl_listener *listener, void *data)
{
	(void)data;
	struct kde_deco *k = wl_container_of(listener, k, mode);
	kde_apply(k);
}

static void kde_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct kde_deco *k = wl_container_of(listener, k, destroy);
	wl_list_remove(&k->mode.link);
	wl_list_remove(&k->destroy.link);
	free(k);
}

static void new_kde_deco(struct wl_listener *listener, void *data)
{
	(void)listener;
	struct kde_deco *k = calloc(1, sizeof *k);
	k->d = data;
	k->mode.notify = kde_mode;
	wl_signal_add(&k->d->events.mode, &k->mode);
	k->destroy.notify = kde_destroy;
	wl_signal_add(&k->d->events.destroy, &k->destroy);
	kde_apply(k);
}

static struct wl_listener kde_new_listener;

void pomelo_xdg_init(struct pomelo_server *server)
{
	S_ = server;
	server->xdg_shell = wlr_xdg_shell_create(server->wl_display, 5);
	server->new_xdg_surface.notify = new_xdg_surface;
	wl_signal_add(&server->xdg_shell->events.new_surface, &server->new_xdg_surface);
	server->xdg_deco_mgr = wlr_xdg_decoration_manager_v1_create(server->wl_display);
	server->new_xdg_deco.notify = new_xdg_deco;
	wl_signal_add(&server->xdg_deco_mgr->events.new_toplevel_decoration, &server->new_xdg_deco);
	/* GTK3 不認得 xdg-decoration，只認得 KDE 的舊協定：預設伺服器端，一般 GTK3 程式就不自己畫標題列
	 * （用 GtkHeaderBar 的程式照樣自己畫，那是它們的設計） */
	kde_mgr = wlr_server_decoration_manager_create(server->wl_display);
	wlr_server_decoration_manager_set_default_mode(kde_mgr, WLR_SERVER_DECORATION_MANAGER_MODE_SERVER);
	kde_new_listener.notify = new_kde_deco;
	wl_signal_add(&kde_mgr->events.new_decoration, &kde_new_listener);
}

void pomelo_xdg_finish(struct pomelo_server *server)
{
	wl_list_remove(&server->new_xdg_surface.link);
	wl_list_remove(&server->new_xdg_deco.link);
	wl_list_remove(&kde_new_listener.link);
}
