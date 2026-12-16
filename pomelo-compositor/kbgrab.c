/* SPDX-License-Identifier: GPL-3.0-or-later */
/* X 程式搶鍵盤（XGrabKeyboard）：鎖定畫面、選單、虛擬機器畫面的「抓住鍵盤」。
 *
 * XGrabKeyboard 只在 XWayland 那邊有效：Wayland 的鍵盤焦點要是在原生視窗上，按鍵根本不會送到 XWayland，
 * 鎖定畫面出現了，打的密碼卻跑進後面的原生程式（0.40 測出來的）。XWayland 為此有一個協定：
 * X 程式搶鍵盤時它送 zwp_xwayland_keyboard_grab_v1 過來，指定要拿鍵盤的 surface，放開時銷毀。
 * wlroots 0.17 沒有實作，這裡自己做：抓著的期間鍵盤焦點固定在那個 surface，點別的視窗、
 * compositor 的快捷鍵（總覽、切換視窗…）都拿不走，直到 X 程式放開。
 * 只接受 XWayland 本身的請求：其他程式能用的話，任何程式都能拿它來偷看按鍵。 */
#include <stdlib.h>
#include "pomelo-compositor.h"
#include "xwayland-keyboard-grab-unstable-v1-protocol.h"

static struct pomelo_server *S_;
static struct wl_resource *active;        /* 目前生效的抓取 */
static struct wlr_surface *grab_surface;
static struct wl_listener surface_destroy;
static struct wl_global *global;

const struct wl_global *pomelo_kbgrab_global(void) { return global; }

struct wlr_surface *pomelo_kbgrab_surface(void) { return grab_surface; }

static void end_grab(int restore)
{
	if (!active) return;
	wl_resource_set_user_data(active, NULL);
	active = NULL;
	if (grab_surface) wl_list_remove(&surface_destroy.link);
	grab_surface = NULL;
	if (restore) pomelo_keyboard_fallback(S_);   /* 鍵盤還給原本的視窗 */
}

static void handle_surface_destroy(struct wl_listener *l, void *data)
{
	(void)l; (void)data;
	end_grab(1);
}

static void grab_destroy(struct wl_client *client, struct wl_resource *res)
{
	(void)client;
	wl_resource_destroy(res);
}

static const struct zwp_xwayland_keyboard_grab_v1_interface grab_impl = { .destroy = grab_destroy };

static void grab_resource_destroy(struct wl_resource *res)
{
	if (res == active) end_grab(1);
}

static void manager_destroy(struct wl_client *client, struct wl_resource *res)
{
	(void)client;
	wl_resource_destroy(res);
}

static void manager_grab_keyboard(struct wl_client *client, struct wl_resource *res, uint32_t id,
                                  struct wl_resource *surface_res, struct wl_resource *seat_res)
{
	(void)seat_res;
	struct wl_resource *g = wl_resource_create(client, &zwp_xwayland_keyboard_grab_v1_interface,
	                                           wl_resource_get_version(res), id);
	if (!g) { wl_client_post_no_memory(client); return; }
	wl_resource_set_implementation(g, &grab_impl, NULL, grab_resource_destroy);
	struct wlr_xwayland *xw = S_->xwayland;
	if (!xw || !xw->server || client != xw->server->client) return;   /* 不是 XWayland：留著一個沒作用的物件 */
	end_grab(0);
	active = g;
	wl_resource_set_user_data(g, S_);
	grab_surface = wlr_surface_from_resource(surface_res);
	surface_destroy.notify = handle_surface_destroy;
	wl_signal_add(&grab_surface->events.destroy, &surface_destroy);
	if (S_->overview_active) pomelo_overview_cancel(S_);
	if (pomelo_locked()) return;   /* 螢幕鎖定中：X 程式抓鍵盤也拿不到（解鎖後照常） */
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(S_->seat);
	wlr_seat_keyboard_notify_enter(S_->seat, grab_surface,
		kb ? kb->keycodes : NULL, kb ? kb->num_keycodes : 0, kb ? &kb->modifiers : NULL);
}

static const struct zwp_xwayland_keyboard_grab_manager_v1_interface manager_impl = {
	.destroy = manager_destroy,
	.grab_keyboard = manager_grab_keyboard,
};

static void manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	(void)data;
	struct wl_resource *res = wl_resource_create(client, &zwp_xwayland_keyboard_grab_manager_v1_interface,
	                                             version, id);
	if (!res) { wl_client_post_no_memory(client); return; }
	wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

void pomelo_kbgrab_init(struct pomelo_server *server)
{
	S_ = server;
	global = wl_global_create(server->wl_display, &zwp_xwayland_keyboard_grab_manager_v1_interface, 1, NULL, manager_bind);
}
