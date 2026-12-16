/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 內嵌 XWayland：讓 libpomelo 與全部既有 pomelo-* 程式原封不動繼續當 X11 client 執行
 * （採用的混合方案，見 /home/pake/.claude/plans/misty-riding-nautilus.md）。
 * M2：初始擺放、裝飾、面板/Dock 偵測（override_redirect + strut_partial，簡化版，
 * 正式的 layer-shell 等價物是 M4）都對齊 pomelo-wm/pomelo.c 的 manage()/dock_add()。 */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xcb/xcb_ewmh.h>
#include "pomelo-compositor.h"
#include <xcb/xcbext.h>   /* xcb_poll_for_reply：不等回覆的讀法 */

#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))

static unsigned long g_seq;

static int has_strut(struct wlr_xwayland_surface *xs)
{
	xcb_ewmh_wm_strut_partial_t *sp = xs->strut_partial;
	return sp && (sp->left || sp->right || sp->top || sp->bottom);
}

/* 跟 pomelo-wm 的 manage() 一樣：只要是 _NET_WM_WINDOW_TYPE_DOCK 就當面板處理，有沒有
 * strut 只影響工作區——小柚（桌寵）就是沒有 strut 的 DOCK 視窗，原本要求一定要有 strut，
 * 結果它被加上標題列、搬到螢幕中間。override_redirect 的面板沒有視窗類型可看，要有 strut 才算。 */
static int is_dock(struct pomelo_server *server, struct wlr_xwayland_surface *xs)
{
	if (server->net_wm_window_type_dock != XCB_ATOM_NONE)
		for (size_t i = 0; i < xs->window_type_len; i++)
			if (xs->window_type[i] == server->net_wm_window_type_dock) return 1;
	return xs->override_redirect && has_strut(xs);
}

static int is_desktop(struct pomelo_server *server, struct wlr_xwayland_surface *xs)
{
	if (server->net_wm_window_type_desktop != XCB_ATOM_NONE)
		for (size_t i = 0; i < xs->window_type_len; i++)
			if (xs->window_type[i] == server->net_wm_window_type_desktop) return 1;
	return 0;
}

static void dock_sync(struct pomelo_view *view)
{
	struct pomelo_server *server = view->server;
	struct pomelo_dock *d = NULL, *i;
	wl_list_for_each(i, &server->docks, link)
		if (i->xsurface == view->xsurface) { d = i; break; }
	if (!view->dock || !has_strut(view->xsurface)) {
		if (d) { wl_list_remove(&d->link); free(d); }
		return;
	}
	if (!d) {
		d = calloc(1, sizeof *d);
		d->xsurface = view->xsurface;
		wl_list_insert(&server->docks, &d->link);
	}
	xcb_ewmh_wm_strut_partial_t *sp = view->xsurface->strut_partial;
	d->strut[0] = sp->left; d->strut[1] = sp->right; d->strut[2] = sp->top; d->strut[3] = sp->bottom;
	d->strut[4] = sp->left_start_y; d->strut[5] = sp->left_end_y;
	d->strut[6] = sp->right_start_y; d->strut[7] = sp->right_end_y;
	d->strut[8] = sp->top_start_x; d->strut[9] = sp->top_end_x;
	d->strut[10] = sp->bottom_start_x; d->strut[11] = sp->bottom_end_x;
}

static void dock_remove(struct pomelo_server *server, struct wlr_xwayland_surface *xs)
{
	struct pomelo_dock *d, *tmp;
	wl_list_for_each_safe(d, tmp, &server->docks, link)
		if (d->xsurface == xs) { wl_list_remove(&d->link); free(d); }
}

static void view_map(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *view = wl_container_of(listener, view, map);
	struct pomelo_server *server = view->server;

	/* 面板跟桌布都不受管理：不加外框、位置照程式要求，前後順序交給 pomelo_restack */
	view->desktop = is_desktop(server, view->xsurface);
	view->dock = !view->desktop && is_dock(server, view->xsurface);
	if (view->dock || view->desktop) {
		view->decorated = 0;
		view->x = view->xsurface->x;
		view->y = view->xsurface->y;
		view->w = view->xsurface->width;
		view->h = view->xsurface->height;
		dock_sync(view);
		view->frame_tree = wlr_scene_tree_create(&server->scene->tree);
		view->frame_tree->node.data = view;   /* pomelo_view_at 才認得出游標在面板／桌布上 */
		view->content_tree = wlr_scene_subsurface_tree_create(view->frame_tree, view->xsurface->surface);
		wlr_scene_node_set_position(&view->frame_tree->node, view->xsurface->x, view->xsurface->y);
		wl_list_insert(&server->views, &view->link);
		pomelo_restack(server);
		if (view->want_focus) { view->want_focus = 0; pomelo_focus(server, view); }
		return;
	}

	view->decorated = !view->xsurface->override_redirect;
	view->w = view->xsurface->width;
	view->h = view->xsurface->height;
	view->seq = ++g_seq;
	pomelo_ws_view_map(view);   /* 落在目前的桌面（對話框跟著主視窗） */
	if (!view->xsurface->override_redirect) pomelo_place_initial(view);
	else { view->x = view->xsurface->x - pomelo_bw(view); view->y = view->xsurface->y - pomelo_th(view); }

	view->frame_tree = wlr_scene_tree_create(&server->scene->tree);
	view->frame_tree->node.data = view;
	view->content_tree = wlr_scene_subsurface_tree_create(view->frame_tree, view->xsurface->surface);
	pomelo_deco_create(view);
	wl_list_insert(&server->views, &view->link);
	pomelo_apply_geom(view);
	pomelo_ws_refresh(view);
	pomelo_shadow_refresh(view);
	pomelo_fade_in(view);
	pomelo_ftl_map(view);   /* 視窗清單協定（只列一般視窗） */

	if (view->decorated) {
		pomelo_focus(server, view);
	} else if (!server->seat->keyboard_state.focused_surface) {
		/* override_redirect 的視窗（登入畫面、選單、輸入法的提示…）：只有在還沒有任何 X 視窗拿著
		 * 鍵盤焦點時才給它（例如登入畫面，XWayland 要有 surface 拿著焦點才收得到按鍵）。原本是
		 * 一律搶過來：輸入法的「注／英」提示、Dock 的提示框一出現就把焦點拿走，關掉後焦點
		 * 跟著消失，整個鍵盤沒反應、輸入法也切不了。焦點在哪個 X 視窗上不影響按鍵送給誰
		 * （那是 X 的焦點決定的），選單、啟動器靠 XGrabKeyboard 拿鍵盤。 */
		pomelo_keyboard_fallback(server);
	}
}

/* 視窗從畫面上拿掉時的清理（共用的部分在 view.c，見那邊的說明）；X 的視窗另外要把面板的保留區拿掉 */
static void view_teardown(struct pomelo_view *view)
{
	if (!view->frame_tree) return;
	dock_remove(view->server, view->xsurface);
	pomelo_view_teardown(view);
}

static void view_unmap(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *view = wl_container_of(listener, view, unmap);
	view_teardown(view);
}

static void view_associate(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *view = wl_container_of(listener, view, associate);
	view->map.notify = view_map;
	wl_signal_add(&view->xsurface->surface->events.map, &view->map);
	view->unmap.notify = view_unmap;
	wl_signal_add(&view->xsurface->surface->events.unmap, &view->unmap);
}

static void view_dissociate(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *view = wl_container_of(listener, view, dissociate);
	view_teardown(view);
	wl_list_remove(&view->map.link);
	wl_list_remove(&view->unmap.link);
}

static void view_request_configure(struct wl_listener *listener, void *data)
{
	struct pomelo_view *view = wl_container_of(listener, view, request_configure);
	struct wlr_xwayland_surface_configure_event *event = data;
	if (!view->frame_tree || view->xsurface->override_redirect || view->dock || view->desktop) {
		/* 還沒 map、選單這類 override_redirect、或面板／Dock：照它要求的給。面板不受管理，
		 * 位置要聽程式的——原本 Dock 走下面一般視窗的路徑，pomelo-panel 要把 Dock 移到
		 * 螢幕下方的請求被忽略、位置被設回 (0,0)，Dock 就卡在左上角選單列底下。 */
		wlr_xwayland_surface_configure(view->xsurface, event->x, event->y, event->width, event->height);
		if ((view->dock || view->desktop) && view->frame_tree) {
			view->x = event->x;
			view->y = event->y;
			view->w = event->width;
			view->h = event->height;
			wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
		}
		return;
	}
	/* 已經在管理中的一般視窗：大小可以聽程式的（例如它自己要求縮小），位置由我們決定 */
	view->w = event->width;
	view->h = event->height;
	pomelo_apply_geom(view);
}

static void view_request_fullscreen(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *view = wl_container_of(listener, view, request_fullscreen);
	/* xwm 處理 _NET_WM_STATE 訊息時已經把目標狀態寫進 xsurface->fullscreen，
	 * 這裡只要照著做，不要自己猜「反過來」 */
	pomelo_set_fullscreen(view, view->xsurface->fullscreen);
}

static void view_request_minimize(struct wl_listener *listener, void *data)
{
	struct pomelo_view *view = wl_container_of(listener, view, request_minimize);
	struct wlr_xwayland_minimize_event *event = data;
	pomelo_set_minimized(view, event->minimize);
}

static void view_set_title(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *view = wl_container_of(listener, view, set_title);
	if (view->decorated) pomelo_deco_redraw(view);
	pomelo_ftl_update(view);
}

/* 不受管理的視窗（選單、提示框、面板）自己移動時，畫面上的位置要跟著 X 那邊走——
 * 例如 Dock 的提示框換到另一個圖示時只呼叫 XMoveResizeWindow、不會重新 map。 */
static void view_set_geometry(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *view = wl_container_of(listener, view, set_geometry);
	if (!view->frame_tree || !(view->dock || view->desktop || view->xsurface->override_redirect)) return;
	view->x = view->xsurface->x;
	view->y = view->xsurface->y;
	view->w = view->xsurface->width;
	view->h = view->xsurface->height;
	wlr_scene_node_set_position(&view->frame_tree->node, view->x, view->y);
}

static void view_set_strut_partial(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *view = wl_container_of(listener, view, set_strut_partial);
	if (view->frame_tree && view->dock) dock_sync(view);
}

/* X11 client 自己呼叫 XSetInputFocus 不會直接生效——Wayland 的鍵盤事件要由 compositor 決定
 * 送給誰，wlroots 的 xwm 會把這種「client 要焦點」的請求轉成這個訊號，不分 decorated 與否
 * （override_redirect 的登入畫面、小柚的對話框、選單都是靠這個拿到鍵盤，不是只有一般視窗）。 */
static void view_request_activate(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *view = wl_container_of(listener, view, request_activate);
	if (view->desktop) return;
	if (!view->frame_tree) { view->want_focus = 1; return; }   /* 例如小柚的泡泡：map 跟要焦點幾乎同時送來 */
	if (!view->xsurface->surface) return;
	/* 在 Dock 點最小化的視窗＝叫回來（跟 pomelo-wm 一樣）。pomelo_focus 不收最小化的視窗，
	 * 不先還原的話 Dock 點了沒反應，最小化的視窗就再也叫不回來 */
	if (view->minimized) pomelo_set_minimized(view, 0);
	/* 一般視窗；Dock 類型的視窗主動要焦點的（小柚的對話泡泡要打字）也正式給它，之後點別的視窗
	 * 焦點自然移過去。不受管理的視窗沒辦法拿 X 焦點（wlroots 不讓），只給 Wayland 鍵盤焦點。 */
	if (view->decorated) { pomelo_activate_view(view); return; }   /* 在別的桌面：切過去 */
	if (view->dock) { pomelo_focus(view->server, view); return; }
	if (pomelo_kbgrab_surface() || pomelo_locked()) return;   /* 別的 X 程式抓著鍵盤、螢幕鎖定中 */
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(view->server->seat);
	wlr_seat_keyboard_notify_enter(view->server->seat, view->xsurface->surface,
		kb ? kb->keycodes : NULL, kb ? kb->num_keycodes : 0, kb ? &kb->modifiers : NULL);
}

static void view_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *view = wl_container_of(listener, view, destroy);
	view_teardown(view);
	pomelo_fade_cancel(view);
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->request_configure.link);
	wl_list_remove(&view->request_fullscreen.link);
	wl_list_remove(&view->request_minimize.link);
	wl_list_remove(&view->request_activate.link);
	wl_list_remove(&view->set_title.link);
	wl_list_remove(&view->set_geometry.link);
	wl_list_remove(&view->set_strut_partial.link);
	wl_list_remove(&view->associate.link);
	wl_list_remove(&view->dissociate.link);
	free(view);
}

static void xwayland_new_surface(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = wl_container_of(listener, server, xwayland_new_surface);
	struct wlr_xwayland_surface *xsurface = data;
	if (pomelo_xbridge_is_holder(xsurface->window_id) || pomelo_xdnd_is_proxy(xsurface->window_id)) return;   /* xbridge.c 放替身的容器、xdnd.c 的拖放 proxy，不是程式視窗 */

	struct pomelo_view *view = calloc(1, sizeof *view);
	view->server = server;
	view->xsurface = xsurface;

	view->destroy.notify = view_destroy;
	wl_signal_add(&xsurface->events.destroy, &view->destroy);
	view->request_configure.notify = view_request_configure;
	wl_signal_add(&xsurface->events.request_configure, &view->request_configure);
	view->request_fullscreen.notify = view_request_fullscreen;
	wl_signal_add(&xsurface->events.request_fullscreen, &view->request_fullscreen);
	view->request_minimize.notify = view_request_minimize;
	wl_signal_add(&xsurface->events.request_minimize, &view->request_minimize);
	view->request_activate.notify = view_request_activate;
	wl_signal_add(&xsurface->events.request_activate, &view->request_activate);
	view->set_title.notify = view_set_title;
	wl_signal_add(&xsurface->events.set_title, &view->set_title);
	view->set_geometry.notify = view_set_geometry;
	wl_signal_add(&xsurface->events.set_geometry, &view->set_geometry);
	view->set_strut_partial.notify = view_set_strut_partial;
	wl_signal_add(&xsurface->events.set_strut_partial, &view->set_strut_partial);
	view->associate.notify = view_associate;
	wl_signal_add(&xsurface->events.associate, &view->associate);
	view->dissociate.notify = view_dissociate;
	wl_signal_add(&xsurface->events.dissociate, &view->dissociate);
}

static xcb_atom_t intern(xcb_connection_t *c, const char *name)
{
	xcb_intern_atom_cookie_t ck = xcb_intern_atom(c, 0, strlen(name), name);
	xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, ck, NULL);
	xcb_atom_t atom = r ? r->atom : XCB_ATOM_NONE;
	free(r);
	return atom;
}

static void x_close(struct pomelo_server *server)
{
	pomelo_xbridge_reset(server);
	pomelo_xdnd_reset();
	if (server->x_source) wl_event_source_remove(server->x_source);
	if (server->xc) xcb_disconnect(server->xc);
	server->x_source = NULL;
	server->xc = NULL;
}

/* 對齊 pomelo-wm 的 on_clientmessage()：1 搜尋、2 總覽、3 重新啟動、4 結束、5 切換視窗 */
static void pomelo_action(uint32_t a)
{
	switch (a) {
	case 1: pomelo_spawn(&(Arg){ .s = "pomelo-launcher" }); break;   /* 沒有 pomelo-wm 那個搜尋框，用啟動器（也能打字搜尋） */
	case 2: pomelo_overview(NULL); break;
	case 4: pomelo_quit(NULL); break;     /* 正常登出走 pm_logout()（請 pomelo-session 結束），這是給其他程式的退路 */
	case 5: pomelo_cycle(NULL); break;
	default: break;                       /* 3 不做：compositor 重新啟動會把 XWayland 連同所有視窗一起關掉，面板會改成重開自己 */
	}
}

/* setxkbmap 改了 XWayland 的鍵盤配置（pomelo-session 登入時、pomelo-language 換配置時）：compositor 自己的
 * keymap 跟著換，原生 Wayland 程式才會是同一個配置。屬性用非同步讀：compositor 不能卡在等 XWayland 回覆
 * （XWayland 有時也在等 compositor，兩邊互等就整個桌面凍住） */
static xcb_atom_t xkb_rules_atom;
static int xkb_pending;
static xcb_get_property_cookie_t xkb_cookie;

static void xkb_rules_reply(struct pomelo_server *server)
{
	xcb_get_property_reply_t *r = NULL;
	xcb_generic_error_t *e = NULL;
	if (!xcb_poll_for_reply(server->xc, xkb_cookie.sequence, (void **)&r, &e)) return;   /* 還沒回來 */
	xkb_pending = 0;
	free(e);
	if (!r) return;
	char buf[640];
	int n = xcb_get_property_value_length(r);
	if (n > (int)sizeof buf - 1) n = sizeof buf - 1;
	memcpy(buf, xcb_get_property_value(r), (size_t)n);
	buf[n] = 0;
	free(r);
	const char *v[5] = { "", "", "", "", "" };
	int k = 0;
	for (int i = 0; i <= n && k < 5; ) {   /* rules\0model\0layout\0variant\0options\0 */
		v[k++] = buf + i;
		i += (int)strlen(buf + i) + 1;
	}
	pomelo_keymap_set(server, v);
}

static int x_readable(int fd, uint32_t mask, void *data)
{
	(void)fd;
	struct pomelo_server *server = data;
	xcb_generic_event_t *ev;
	while (server->xc && (ev = xcb_poll_for_event(server->xc))) {
		if (pomelo_xdnd_event(server, ev)) { free(ev); continue; }   /* XdndSelection 換主人、拖放資料的 SelectionNotify */
		if ((ev->response_type & 0x7f) == XCB_CLIENT_MESSAGE) {
			xcb_client_message_event_t *cm = (xcb_client_message_event_t *)ev;
			if (pomelo_xdnd_message(server, cm)) { /* 拖放 proxy 收到的 XdndEnter／Position／Drop */ }
			else if (cm->type == server->action_atom && cm->format == 32) pomelo_action(cm->data.data32[0]);
			else if (!pomelo_ws_x_message(server, cm))   /* EWMH 的桌面訊息（wmctrl、面板） */
				pomelo_xbridge_message(server, cm);   /* 面板對原生視窗的替身下的指令 */
		} else if ((ev->response_type & 0x7f) == XCB_PROPERTY_NOTIFY) {
			xcb_property_notify_event_t *pn = (xcb_property_notify_event_t *)ev;
			if (pn->window == server->x_root && pn->atom == xkb_rules_atom && xkb_rules_atom && !xkb_pending) {
				xkb_cookie = xcb_get_property(server->xc, 0, server->x_root, xkb_rules_atom, XCB_ATOM_STRING, 0, 160);
				xkb_pending = 1;
				xcb_flush(server->xc);
			}
		}
		free(ev);
	}
	if (server->xc && xkb_pending) xkb_rules_reply(server);
	if (!server->xc || xcb_connection_has_error(server->xc) || (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
		x_close(server);
	return 0;
}

/* 在 pomelo-dm 底下 compositor 是 root，不能自己執行快捷鍵的指令（登入畫面按 Super+Enter 就會開出
 * root 的終端機）：附加在 root 視窗的 _POMELO_SPAWN（\0 分隔），由使用者工作階段裡的面板讀出、刪除，
 * 再用使用者自己的身分與環境執行。登入畫面時沒有面板，按的鍵會累積起來，所以 pomelo-dm
 * 每次切換帳號（SETUID）時都會清掉，見 ipc.c。 */
void pomelo_x_spawn(struct pomelo_server *server, const char *cmd)
{
	if (!server->xc || server->spawn_atom == XCB_ATOM_NONE) return;
	xcb_change_property(server->xc, XCB_PROP_MODE_APPEND, server->x_root, server->spawn_atom,
	                    server->utf8_string, 8, (uint32_t)strlen(cmd) + 1, cmd);
	xcb_flush(server->xc);
}

void pomelo_x_spawn_clear(struct pomelo_server *server)
{
	if (!server->xc || server->spawn_atom == XCB_ATOM_NONE) return;
	free(xcb_request_check(server->xc, xcb_delete_property_checked(server->xc, server->x_root, server->spawn_atom)));
}

/* 查好 is_dock()／is_desktop() 要用的 atom（每個 X 伺服器的 atom 編號都不同，不能寫死數字），
 * 再在 root 上掛 _POMELO_COMPOSITOR（值是自己的 PID）：pomelo-panel 看到它才自己畫桌布——
 * XWayland 沒有 root 視窗可以顯示，pomelo-wm 那種「畫在 root 背景」的做法在這裡看不到。
 * 用自己開的連線，不佔用 wlroots 內部那條；連線一直開著，收 _POMELO_ACTION、寫 _POMELO_SPAWN。 */
static void setup_x(struct pomelo_server *server, const char *display_name)
{
	x_close(server);   /* XWayland 重新啟動過的話，舊的連線已經沒用了 */
	xcb_connection_t *c = xcb_connect(display_name, NULL);
	if (!c || xcb_connection_has_error(c)) { if (c) xcb_disconnect(c); return; }
	server->net_wm_window_type_dock = intern(c, "_NET_WM_WINDOW_TYPE_DOCK");
	server->net_wm_window_type_desktop = intern(c, "_NET_WM_WINDOW_TYPE_DESKTOP");
	server->action_atom = intern(c, "_POMELO_ACTION");
	server->spawn_atom = intern(c, "_POMELO_SPAWN");
	server->utf8_string = intern(c, "UTF8_STRING");
	xkb_rules_atom = intern(c, "_XKB_RULES_NAMES");
	xkb_pending = 0;
	xcb_atom_t mark = intern(c, "_POMELO_COMPOSITOR");
	xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
	if (!scr) { xcb_disconnect(c); return; }
	uint32_t pid = (uint32_t)getpid();
	if (mark != XCB_ATOM_NONE) {
		/* 要等伺服器回覆處理完：只 flush 的話，之後連線一有狀況這個請求可能根本沒送到
		 * （ipc.c 的 grant_x11_access 也踩過同一個坑），實機上 panel 就看不到這個標記、不畫桌布 */
		xcb_void_cookie_t ck = xcb_change_property_checked(c, XCB_PROP_MODE_REPLACE, scr->root, mark,
		                                                   XCB_ATOM_CARDINAL, 32, 1, &pid);
		free(xcb_request_check(c, ck));
	}
	/* 面板等程式送 _POMELO_ACTION 到 root 時用的是 SubstructureRedirect|SubstructureNotify；
	 * SubstructureRedirect 已經被 wlroots 的 xwm 佔走（同時只能有一個人選），選 SubstructureNotify 一樣收得到 */
	uint32_t evmask = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE;   /* 屬性：_XKB_RULES_NAMES */
	free(xcb_request_check(c, xcb_change_window_attributes_checked(c, scr->root, XCB_CW_EVENT_MASK, &evmask)));
	server->xc = c;
	server->x_root = scr->root;
	server->x_source = wl_event_loop_add_fd(server->wl_event_loop, xcb_get_file_descriptor(c),
	                                        WL_EVENT_READABLE, x_readable, server);
	pomelo_xbridge_setup(server);
	pomelo_xdnd_setup(server);
	pomelo_ws_x_setup(server);
}

static void xwayland_ready(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_server *server = wl_container_of(listener, server, xwayland_ready);
	setenv("DISPLAY", server->xwayland->display_name, true);
	setup_x(server, server->xwayland->display_name);
	/* rootless 的 XWayland 根視窗預設沒有游標：沒自己設定游標的 X 程式（終端機、桌布視窗…）會送
	 * 「隱藏游標」過來，指標一移進視窗內容就不見（標題列是我們自己畫的游標，所以看得到）。
	 * 跟 sway 一樣把預設箭頭交給 XWayland 當根視窗的游標。 */
	struct wlr_xcursor *xc = wlr_xcursor_manager_get_xcursor(server->xcursor_mgr, "default", 1);
	if (!xc) xc = wlr_xcursor_manager_get_xcursor(server->xcursor_mgr, "left_ptr", 1);
	if (xc && xc->image_count > 0) {
		struct wlr_xcursor_image *im = xc->images[0];
		wlr_xwayland_set_cursor(server->xwayland, im->buffer, im->width * 4, im->width, im->height,
		                        im->hotspot_x, im->hotspot_y);
	}
	fprintf(stderr, "pomelo-compositor: XWayland 就緒，DISPLAY=%s\n", server->xwayland->display_name);
	pomelo_signal_ready(server);
}

/* 結束時要先關 XWayland 再斷其他連線（sway 也是這個順序）：反過來的話 wlroots 會以為 XWayland
 * 意外結束、又把它重新啟動，接著才被關掉——每次登出都白白多開一個 XWayland，實機上還當掉過一次 */
void pomelo_xwayland_finish(struct pomelo_server *server)
{
	x_close(server);
	if (server->xwayland) wlr_xwayland_destroy(server->xwayland);
	server->xwayland = NULL;
}

void pomelo_xwayland_init(struct pomelo_server *server)
{

	server->xwayland = wlr_xwayland_create(server->wl_display, server->compositor, false);
	if (!server->xwayland) {
		fprintf(stderr, "pomelo-compositor: 無法啟動內嵌 XWayland，既有 pomelo-* 程式將無法執行\n");
		pomelo_signal_ready(server);
		return;
	}
	wlr_xwayland_set_seat(server->xwayland, server->seat);

	server->xwayland_ready.notify = xwayland_ready;
	wl_signal_add(&server->xwayland->events.ready, &server->xwayland_ready);
	server->xwayland_new_surface.notify = xwayland_new_surface;
	wl_signal_add(&server->xwayland->events.new_surface, &server->xwayland_new_surface);
}
