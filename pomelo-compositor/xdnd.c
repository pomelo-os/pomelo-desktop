/* SPDX-License-Identifier: GPL-3.0-or-later */
/* XWayland 程式 → 原生 Wayland 程式的拖放橋（0.42，Wayland 轉移階段 4）。
 *
 * wlroots 0.17 的 xwm 只做「Wayland 來源 → X 目標」（xwayland/selection/dnd.c）；X 程式（Firefox、LibreOffice…）
 * 開始拖東西時，Wayland 這邊的視窗什麼都收不到。這裡補另一個方向，做法跟 mutter／KWin 一樣：
 *   1. X 程式開始拖放 ＝ 它成為 XdndSelection 的擁有者（XFixes 通知），而且滑鼠鍵按著、指標焦點在 X 視窗上。
 *      這時 compositor 要讓 XWayland 一直拿得到滑鼠（X 的抓取）：游標移到原生視窗上也不換掉焦點，
 *      只用「相對那個 X 視窗」的座標送 motion（等於 Wayland 的 implicit grab），X 來源才收得到完整的移動與放開。
 *   2. X 來源只會把 XdndEnter／Position／Drop 送給它在 X 視窗樹裡看得到的 XdndAware 視窗。所以游標底下最上面是
 *      原生視窗時，把一個蓋滿所有螢幕、XdndAware 的看不見 X 視窗（proxy）拉到最上面；游標在 X 視窗上時取消映射，
 *      X 對 X 照常走 XDND。
 *   3. proxy 收到 XdndEnter ＝ 建一個 wlr_data_source（格式是 X 來源的 XdndTypeList），建一個沒有指標抓取的 wlr_drag
 *      （不呼叫 wlr_seat_start_drag：它會讓 wlroots 的 xwm 去搶 XdndSelection）。XdndPosition 換成對底下原生視窗的
 *      drag enter／motion；XdndStatus 回「接受、動作」；XdndDrop 換成 drop；目標要資料時對 X 來源
 *      XConvertSelection(XdndSelection) 讀出來寫進管線；目標 finish ＝ XdndFinished。
 * 限制：INCR（超大資料）不支援，來源在 XdndDrop 之後要資料的 3 秒內沒回就放棄。 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#include "pomelo-compositor.h"

static struct pomelo_server *S;
enum { A_SEL, A_AWARE, A_ENTER, A_POSITION, A_LEAVE, A_DROP, A_STATUS, A_FINISHED, A_TYPELIST, A_ACTIONLIST,
       A_COPY, A_MOVE, A_ASK, A_PRIVATE, A_INCR, A_UTF8, A_TEXT, A_N };
static const char *const names[A_N] = {
	"XdndSelection", "XdndAware", "XdndEnter", "XdndPosition", "XdndLeave", "XdndDrop", "XdndStatus", "XdndFinished",
	"XdndTypeList", "XdndActionList", "XdndActionCopy", "XdndActionMove", "XdndActionAsk", "XdndActionPrivate", "INCR",
	"UTF8_STRING", "TEXT",
};
static xcb_atom_t at[A_N];
static xcb_window_t proxy;          /* 蓋滿螢幕的 XdndAware 視窗（InputOnly、override-redirect、平常不映射） */
static int proxy_mapped;
static uint8_t xfixes_event;        /* XFixes 的第一個事件編號（SelectionNotify = +0） */

struct xfer {
	struct xfer *next;
	xcb_atom_t prop;
	int fd;
	long deadline;
	char *buf;                      /* 讀到的資料，正在寫進 fd */
	size_t len, off;
	struct wl_event_source *src;
};

struct xsrc {
	struct wlr_data_source base;
	xcb_window_t win;               /* X 來源視窗 */
	int version;
	int dropped;
	uint32_t drop_time;
	struct wlr_drag *drag;
	struct wl_listener drag_destroy, src_destroy;
	int dying, done;                /* dying：來源正在銷毀；done：已經回過 XdndFinished */
	xcb_atom_t *atoms;              /* 跟 base.mime_types 同序 */
	struct wl_event_source *life;   /* 放下之後等目標 finish 的逾時 */
};

static struct {
	int armed;                      /* X 程式正在拖 */
	xcb_window_t owner;
	double ox, oy;                  /* 被按住的 X 視窗左上角（全域座標） */
	struct xsrc *src;               /* 目前交給 Wayland 的來源（XdndEnter 之後） */
	long arm_time;
} xd;

static struct xfer *xfers;
static unsigned next_prop;
static struct wl_event_source *xfer_timer;

static long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int pomelo_xdnd_armed(void) { return xd.armed; }
int pomelo_xdnd_bridging(void) { return xd.src != NULL; }
int pomelo_xdnd_is_proxy(xcb_window_t w) { return proxy && w == proxy; }

static xcb_atom_t intern(const char *name)
{
	xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(S->xc, xcb_intern_atom(S->xc, 0, (uint16_t)strlen(name), name), NULL);
	xcb_atom_t a = r ? r->atom : XCB_ATOM_NONE;
	free(r);
	return a;
}

static char *atom_name(xcb_atom_t a)
{
	xcb_get_atom_name_reply_t *r = xcb_get_atom_name_reply(S->xc, xcb_get_atom_name(S->xc, a), NULL);
	if (!r) return NULL;
	char *s = strndup(xcb_get_atom_name_name(r), (size_t)xcb_get_atom_name_name_length(r));
	free(r);
	return s;
}

/* X 的格式名稱 ↔ Wayland 的 MIME（跟 wlroots xwm 的對應一樣：UTF8_STRING = text/plain;charset=utf-8、TEXT = text/plain） */
static char *mime_of_atom(xcb_atom_t a)
{
	if (a == at[A_UTF8]) return strdup("text/plain;charset=utf-8");
	if (a == at[A_TEXT]) return strdup("text/plain");
	return atom_name(a);
}
static xcb_atom_t atom_of_mime(const struct xsrc *s, const char *mime)
{
	int i = 0;
	char **p;
	wl_array_for_each(p, &s->base.mime_types) { if (!strcmp(*p, mime)) return s->atoms[i]; i++; }
	return XCB_ATOM_NONE;
}

static void send_client_message(xcb_window_t to, xcb_atom_t type, uint32_t d1, uint32_t d2, uint32_t d3, uint32_t d4)
{
	xcb_client_message_event_t ev = { .response_type = XCB_CLIENT_MESSAGE, .format = 32, .window = to, .type = type };
	ev.data.data32[0] = proxy;
	ev.data.data32[1] = d1; ev.data.data32[2] = d2; ev.data.data32[3] = d3; ev.data.data32[4] = d4;
	xcb_send_event(S->xc, 0, to, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
	xcb_flush(S->xc);
}

/* ---- 資料傳輸：X 來源的 XdndSelection → 目標給的管線 ---- */

static void xfer_free(struct xfer *x)
{
	for (struct xfer **p = &xfers; *p; p = &(*p)->next) if (*p == x) { *p = x->next; break; }
	if (x->src) wl_event_source_remove(x->src);
	if (x->fd >= 0) close(x->fd);
	free(x->buf);
	free(x);
}

static int xfer_writable(int fd, uint32_t mask, void *data)
{
	struct xfer *x = data;
	while (x->off < x->len) {
		ssize_t k = write(fd, x->buf + x->off, x->len - x->off);
		if (k < 0) {
			if (errno == EAGAIN) {   /* 管線滿了：等目標讀走一些 */
				if (!x->src) x->src = wl_event_loop_add_fd(S->wl_event_loop, fd, WL_EVENT_WRITABLE, xfer_writable, x);
				return 0;
			}
			break;
		}
		x->off += (size_t)k;
	}
	xfer_free(x);
	return 0;
}

static int xfer_tick(void *data)
{
	long now = now_ms();
	for (struct xfer *x = xfers, *n; x; x = n) {
		n = x->next;
		if (!x->buf && now > x->deadline) xfer_free(x);   /* 來源沒回 SelectionNotify */
	}
	if (xfers) wl_event_source_timer_update(xfer_timer, 500);
	return 0;
}

static void xsrc_send(struct wlr_data_source *base, const char *mime, int32_t fd)
{
	struct xsrc *s = wl_container_of(base, s, base);
	xcb_atom_t target = atom_of_mime(s, mime);
	if (!target || !proxy) { close(fd); return; }
	struct xfer *x = calloc(1, sizeof *x);
	if (!x) { close(fd); return; }
	char pn[40];
	snprintf(pn, sizeof pn, "POMELO_XDND_%u", next_prop++);
	x->prop = intern(pn);
	x->fd = fd;
	x->deadline = now_ms() + 3000;
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	x->next = xfers; xfers = x;
	if (!xfer_timer) xfer_timer = wl_event_loop_add_timer(S->wl_event_loop, xfer_tick, NULL);
	wl_event_source_timer_update(xfer_timer, 500);
	xcb_convert_selection(S->xc, proxy, at[A_SEL], target, x->prop, s->dropped ? s->drop_time : XCB_CURRENT_TIME);
	xcb_flush(S->xc);
}

/* SelectionNotify：來源回了資料（放在 proxy 的屬性上） */
static void selection_notify(xcb_selection_notify_event_t *e)
{
	struct xfer *x = NULL;
	if (e->property != XCB_ATOM_NONE) { for (struct xfer *i = xfers; i; i = i->next) if (i->prop == e->property) { x = i; break; } }
	else { for (struct xfer *i = xfers; i; i = i->next) if (!i->buf) { x = i; break; } }   /* 來源拒絕（property = None）：分不出是哪一個，放棄最早等的 */
	if (!x) return;
	if (e->property == XCB_ATOM_NONE) { xfer_free(x); return; }
	xcb_get_property_reply_t *r = xcb_get_property_reply(S->xc,
		xcb_get_property(S->xc, 1, proxy, x->prop, XCB_GET_PROPERTY_TYPE_ANY, 0, 1 << 22), NULL);
	if (!r || r->type == at[A_INCR] || r->format != 8) { free(r); xfer_free(x); return; }   /* INCR 不支援 */
	x->len = (size_t)xcb_get_property_value_length(r);
	x->buf = malloc(x->len ? x->len : 1);
	if (x->buf) memcpy(x->buf, xcb_get_property_value(r), x->len);
	free(r);
	if (!x->buf) { xfer_free(x); return; }
	xfer_writable(x->fd, 0, x);   /* 先寫寫看；寫不完才等管線可寫（xfer_writable 寫不完時不釋放，這裡補掛事件來源） */
}

/* ---- 來源物件 ---- */

static void xsrc_free(struct xsrc *s)
{
	if (xd.src == s) xd.src = NULL;
	if (s->life) wl_event_source_remove(s->life);
	free(s->atoms);
	free(s);
}

static void xsrc_destroy(struct wlr_data_source *base)
{
	struct xsrc *s = wl_container_of(base, s, base);
	/* 來源已經送出 Drop、我們還沒回 XdndFinished（目標不收、或逾時）：回「沒放成」。沒放下就是取消，不用回什麼 */
	if (s->dropped && !s->done) send_client_message(s->win, at[A_FINISHED], 0, XCB_ATOM_NONE, 0, 0);
	if (s->drag) wl_list_remove(&s->drag_destroy.link);
	xsrc_free(s);
}

static xcb_atom_t action_atom(uint32_t a)
{
	return a == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY ? at[A_COPY] : a == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE ? at[A_MOVE] :
	       a == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK ? at[A_ASK] : XCB_ATOM_NONE;
}

static void xsrc_finish(struct wlr_data_source *base)   /* 目標收好了 */
{
	struct xsrc *s = wl_container_of(base, s, base);
	send_client_message(s->win, at[A_FINISHED], 1, action_atom(base->current_dnd_action), 0, 0);
	s->done = 1;   /* 回過了，之後 destroy 時不要再回（wlroots 在 finish 之後自己會銷毀來源，不能在這裡銷毀：offer 還在用） */
}

/* 目標接受／動作協商好的當下就回 XdndStatus（不用等來源下一次 XdndPosition：游標一進去就放開的話，來源才不會以為沒人接受） */
static void send_status(struct xsrc *s)
{
	if (!s->drag || s->dropped) return;
	int ok = s->base.accepted && s->base.current_dnd_action;
	send_client_message(s->win, at[A_STATUS], ok ? 1 : 0, 0, 0, ok ? action_atom(s->base.current_dnd_action) : XCB_ATOM_NONE);
}
static void xsrc_action(struct wlr_data_source *base, enum wl_data_device_manager_dnd_action a)
{
	(void)a;
	struct xsrc *s = wl_container_of(base, s, base);
	send_status(s);
}
static void xsrc_accept(struct wlr_data_source *base, uint32_t serial, const char *mime)
{
	(void)serial; (void)mime;
	struct xsrc *s = wl_container_of(base, s, base);
	send_status(s);
}

static const struct wlr_data_source_impl xsrc_impl = {
	.send = xsrc_send, .accept = xsrc_accept, .destroy = xsrc_destroy, .dnd_finish = xsrc_finish, .dnd_action = xsrc_action,
};

static int xsrc_expire(void *data)   /* 放下之後 15 秒目標都沒 finish：放棄 */
{
	struct xsrc *s = data;
	s->life = NULL;
	wlr_data_source_destroy(&s->base);   /* 沒回過 Finished 的話 destroy 會回「沒放成」 */
	return 0;
}

static void src_destroying(struct wl_listener *l, void *data)   /* 來源的 destroy 信號：要比 wlroots 的 drag 先聽到 */
{
	(void)data;
	struct xsrc *s = wl_container_of(l, s, src_destroy);
	s->dying = 1;
}

static void drag_destroyed(struct wl_listener *l, void *data)
{
	(void)data;
	struct xsrc *s = wl_container_of(l, s, drag_destroy);
	wl_list_remove(&s->drag_destroy.link);
	s->drag = NULL;
	if (s->dropped) {   /* 放下了：來源留著給目標拿資料，等 finish 或逾時 */
		if (!s->life) s->life = wl_event_loop_add_timer(S->wl_event_loop, xsrc_expire, s);
		if (s->life) wl_event_source_timer_update(s->life, 15000);
	} else if (!s->dying) wlr_data_source_destroy(&s->base);   /* 沒放下就結束（取消） */
}

/* ---- proxy 視窗 ---- */

static void proxy_show(int on)
{
	if (!proxy || on == proxy_mapped) return;
	proxy_mapped = on;
	if (on) {
		struct wlr_box b;
		wlr_output_layout_get_box(S->output_layout, NULL, &b);
		uint32_t v[5] = { (uint32_t)b.x, (uint32_t)b.y, (uint32_t)b.width, (uint32_t)b.height, XCB_STACK_MODE_ABOVE };
		xcb_configure_window(S->xc, proxy, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH |
		                     XCB_CONFIG_WINDOW_HEIGHT | XCB_CONFIG_WINDOW_STACK_MODE, v);
		xcb_map_window(S->xc, proxy);
	} else xcb_unmap_window(S->xc, proxy);
	xcb_flush(S->xc);
}

static void disarm(void)
{
	xd.armed = 0;
	xd.owner = 0;
	proxy_show(0);
}

/* ---- XdndEnter／Position／Leave／Drop（來源送給 proxy） ---- */

static int is_x_surface(struct wlr_surface *s) { return s && wlr_xwayland_surface_try_from_wlr_surface(s) != NULL; }

static void enter(xcb_client_message_event_t *cm)
{
	const uint32_t *d = cm->data.data32;
	if (xd.src) wlr_data_source_destroy(&xd.src->base);
	xcb_window_t win = d[0];
	int ver = (int)(d[1] >> 24);
	xcb_atom_t types[64];
	int nt = 0;
	if (d[1] & 1) {
		xcb_get_property_reply_t *r = xcb_get_property_reply(S->xc,
			xcb_get_property(S->xc, 0, win, at[A_TYPELIST], XCB_ATOM_ATOM, 0, 64), NULL);
		if (r && r->format == 32) {
			const xcb_atom_t *p = xcb_get_property_value(r);
			for (int i = 0; i < xcb_get_property_value_length(r) / 4 && nt < 64; i++) types[nt++] = p[i];
		}
		free(r);
	} else for (int i = 2; i < 5; i++) if (d[i]) types[nt++] = d[i];
	if (nt == 0 || ver < 3) { return; }
	struct xsrc *s = calloc(1, sizeof *s);
	if (!s) return;
	wlr_data_source_init(&s->base, &xsrc_impl);
	s->src_destroy.notify = src_destroying;
	wl_signal_add(&s->base.events.destroy, &s->src_destroy);
	s->win = win; s->version = ver;
	s->atoms = calloc((size_t)nt, sizeof *s->atoms);
	for (int i = 0; s->atoms && i < nt; i++) {
		char *m = mime_of_atom(types[i]);
		if (!m) continue;
		char **slot = wl_array_add(&s->base.mime_types, sizeof *slot);
		if (!slot) { free(m); continue; }
		*slot = m;
		s->atoms[s->base.mime_types.size / sizeof(char *) - 1] = types[i];
	}
	/* 來源允許的動作：XdndActionList（v2 起），沒有就是複製 */
	uint32_t acts = 0;
	xcb_get_property_reply_t *r = xcb_get_property_reply(S->xc,
		xcb_get_property(S->xc, 0, win, at[A_ACTIONLIST], XCB_ATOM_ATOM, 0, 16), NULL);
	if (r && r->format == 32) {
		const xcb_atom_t *p = xcb_get_property_value(r);
		for (int i = 0; i < xcb_get_property_value_length(r) / 4; i++)
			acts |= p[i] == at[A_COPY] ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY : p[i] == at[A_MOVE] ? WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE :
			        p[i] == at[A_ASK] ? WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK : 0;
	}
	free(r);
	s->base.actions = acts ? (int32_t)acts : WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
	if (!s->base.mime_types.size) { wlr_data_source_destroy(&s->base); return; }

	struct wl_client *xc = S->xwayland && S->xwayland->server ? S->xwayland->server->client : NULL;
	struct wlr_seat_client *sc = xc ? wlr_seat_client_for_wl_client(S->seat, xc) : NULL;
	struct wlr_drag *drag = sc && !S->seat->drag ? wlr_drag_create(sc, &s->base, NULL) : NULL;
	if (!drag) { wlr_data_source_destroy(&s->base); return; }
	/* wlr_seat_start_drag 會發 start_drag，wlroots 的 xwm 聽到就去搶 XdndSelection；所以手動做它做的事（沒有鍵盤抓取：
	 * X 來源自己在處理 Esc）。指標那一邊由我們直接呼叫 drag 的抓取介面（enter／motion／button），不真的啟動抓取 */
	drag->started = true;
	drag->pointer_grab.seat = S->seat;
	S->seat->drag = drag;
	s->drag = drag;
	s->drag_destroy.notify = drag_destroyed;
	wl_signal_add(&drag->events.destroy, &s->drag_destroy);
	xd.src = s;
}

static void position(xcb_client_message_event_t *cm)
{
	struct xsrc *s = xd.src;
	const uint32_t *d = cm->data.data32;
	if (!s || !s->drag || d[0] != s->win) return;
	int x = (int16_t)(d[2] >> 16), y = (int16_t)(d[2] & 0xffff);
	struct pomelo_view *v;
	struct wlr_surface *surf = NULL;
	double sx = 0, sy = 0;
	pomelo_view_at(S, x, y, &v, &surf, &sx, &sy);
	if (is_x_surface(surf)) surf = NULL;
	struct wlr_seat_pointer_grab *g = &s->drag->pointer_grab;
	if (surf != s->drag->focus) g->interface->enter(g, surf, sx, sy);
	if (surf) g->interface->motion(g, d[3], sx, sy);
	send_status(s);
}

static void drop(xcb_client_message_event_t *cm)
{
	struct xsrc *s = xd.src;
	const uint32_t *d = cm->data.data32;
	if (!s || !s->drag || d[0] != s->win) return;
	s->dropped = 1;
	s->drop_time = d[2];
	struct wlr_drag *drag = s->drag;
	/* 沒有人接受：wlroots 的 button 處理會把來源銷毀（destroy 時回 XdndFinished(0)）；
	 * 有人接受：送 drop，接著 drag 銷毀、來源留著等目標拿資料與 finish */
	drag->pointer_grab.interface->button(&drag->pointer_grab, d[2], S->seat->pointer_state.grab_button, (uint32_t)WL_POINTER_BUTTON_STATE_RELEASED);
	xd.src = NULL;   /* 這次拖放交給 wlroots 的 drag/offer 了 */
}

/* proxy 收到的 ClientMessage；不是給 proxy 的回傳 0 */
int pomelo_xdnd_message(struct pomelo_server *s, xcb_client_message_event_t *cm)
{
	if (!proxy || cm->window != proxy || cm->format != 32) return 0;
	if (cm->type == at[A_ENTER]) enter(cm);
	else if (cm->type == at[A_POSITION]) position(cm);
	else if (cm->type == at[A_LEAVE]) { if (xd.src && xd.src->win == cm->data.data32[0]) wlr_data_source_destroy(&xd.src->base); }
	else if (cm->type == at[A_DROP]) drop(cm);
	return 1;
}

/* XFixes（XdndSelection 換主人）與 SelectionNotify；處理了回傳 1 */
int pomelo_xdnd_event(struct pomelo_server *s, xcb_generic_event_t *ev)
{
	if (!proxy) return 0;
	uint8_t t = ev->response_type & 0x7f;
	if (t == XCB_SELECTION_NOTIFY && ((xcb_selection_notify_event_t *)ev)->requestor == proxy) {
		selection_notify((xcb_selection_notify_event_t *)ev);
		return 1;
	}
	if (t != xfixes_event + XCB_XFIXES_SELECTION_NOTIFY) return 0;
	xcb_xfixes_selection_notify_event_t *e = (xcb_xfixes_selection_notify_event_t *)ev;
	if (e->selection != at[A_SEL]) return 1;
	if (e->owner == XCB_WINDOW_NONE) {   /* 拖放結束（或取消）：來源放掉了 XdndSelection */
		if (xd.src && !xd.src->dropped) wlr_data_source_destroy(&xd.src->base);
		disarm();
		return 1;
	}
	if (e->owner == proxy) return 1;
	/* 有 X 視窗成為 XdndSelection 的擁有者：滑鼠鍵按著、指標在 X 視窗上、不是 Wayland 的拖放（wlroots 的 xwm 也會成為擁有者）才算 */
	struct wlr_seat *seat = S->seat;
	if (!seat->drag && seat->pointer_state.button_count > 0 && is_x_surface(seat->pointer_state.focused_surface)) {
		xd.armed = 1;
		xd.owner = e->owner;
		xd.ox = S->cursor->x - seat->pointer_state.sx;
		xd.oy = S->cursor->y - seat->pointer_state.sy;
		xd.arm_time = now_ms();
	}
	return 1;
}

/* seat.c 的 process_cursor_motion：X 程式在拖的時候，指標焦點留在它的 X 視窗（相對座標照樣送，X 來源才收得到），
 * 游標底下是原生視窗就把 proxy 拉到最上面。處理了回傳 1 */
int pomelo_xdnd_pointer(struct pomelo_server *s, uint32_t time_msec)
{
	if (!xd.armed) return 0;
	if (s->seat->pointer_state.button_count == 0 || !is_x_surface(s->seat->pointer_state.focused_surface)) {
		if (!xd.src && now_ms() - xd.arm_time > 30000) disarm();   /* 放開很久了、還沒結束：不要永遠卡著 */
		return 0;
	}
	wlr_seat_pointer_notify_motion(s->seat, time_msec, s->cursor->x - xd.ox, s->cursor->y - xd.oy);
	struct pomelo_view *v;
	struct wlr_surface *surf = NULL;
	double sx, sy;
	pomelo_view_at(s, s->cursor->x, s->cursor->y, &v, &surf, &sx, &sy);
	proxy_show(surf && !is_x_surface(surf));
	return 1;
}

/* 滑鼠放開：焦點回到游標底下的視窗。proxy 留著，X 來源這時才會送 XdndDrop */
void pomelo_xdnd_released(struct pomelo_server *s)
{
	if (xd.armed) pomelo_cursor_refresh(s);
}

void pomelo_xdnd_reset(void)   /* X 連線斷了（XWayland 結束） */
{
	proxy = 0; proxy_mapped = 0;
	memset(&xd, 0, sizeof xd);
	while (xfers) xfer_free(xfers);
}

void pomelo_xdnd_setup(struct pomelo_server *s)
{
	S = s;
	pomelo_xdnd_reset();
	for (int i = 0; i < A_N; i++) at[i] = intern(names[i]);
	const xcb_query_extension_reply_t *ext = xcb_get_extension_data(s->xc, &xcb_xfixes_id);
	if (!ext || !ext->present) return;
	xfixes_event = ext->first_event;
	free(xcb_xfixes_query_version_reply(s->xc, xcb_xfixes_query_version(s->xc, 5, 0), NULL));
	uint32_t or = 1;
	proxy = xcb_generate_id(s->xc);
	xcb_create_window(s->xc, 0, proxy, s->x_root, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
	                  XCB_CW_OVERRIDE_REDIRECT, &or);
	uint32_t v = 5;
	xcb_change_property(s->xc, XCB_PROP_MODE_REPLACE, proxy, at[A_AWARE], XCB_ATOM_ATOM, 32, 1, &v);
	xcb_xfixes_select_selection_input(s->xc, s->x_root, at[A_SEL], XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER |
	                                  XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY | XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE);
	xcb_flush(s->xc);
}
