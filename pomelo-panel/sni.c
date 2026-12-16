/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sni.c — 選單列的新式系統匣（StatusNotifierItem／AppIndicator）
 *
 * 很多程式（Electron 做的 Slack、Discord，Telegram、Nextcloud、各種 Ayatana AppIndicator…）不用 XEmbed，
 * 而是在 D-Bus 上註冊 StatusNotifierItem。這裡：
 *  - 在 session bus 上當 org.kde.StatusNotifierWatcher（已經有別人當的話就不做，免得同一個圖示出現兩次）；
 *  - 自己也是 host：拿每個項目的屬性（圖示名稱或像素、狀態、選單…），項目送 NewIcon 等訊號就重拿；
 *    程式結束（名稱沒有主人）就拿掉；
 *  - 點圖示：左鍵 Activate（ItemIsMenu、或程式沒有 Activate 時開選單）、右鍵開 com.canonical.dbusmenu 的選單
 *    （沒有選單就 ContextMenu）、中鍵 SecondaryActivate、滾輪 Scroll。
 * 屬性都用非同步呼叫，程式卡住不會拖累選單列；只有打開選單時等它回覆（最多 1.5 秒）。
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <dbus/dbus.h>
#include <glob.h>
#include <stdarg.h>
#include "sni.h"

#define W_NAME   "org.kde.StatusNotifierWatcher"
#define W_PATH   "/StatusNotifierWatcher"
#define I_IFACE  "org.kde.StatusNotifierItem"
#define M_IFACE  "com.canonical.dbusmenu"
#define PROPS    "org.freedesktop.DBus.Properties"
#define MAXITEMS 48

typedef struct { unsigned char *d; int w, h; } Pix;

typedef struct {
	char service[256], path[256], owner[128];   /* owner：註冊它的唯一名稱，程式離開時用來拿掉 */
	char id[128], title[256], status[32], icon[256], aicon[256], theme[512], menu[256];
	int is_menu, got;
	Pix pix, apix;                               /* IconPixmap／AttentionIconPixmap 裡挑一張（ARGB，網路位元組順序） */
	cairo_surface_t *cache;
	int cache_size;
} Item;

static DBusConnection *bus;
static Item items[MAXITEMS];
static int nitems, changed;

/* ------------------------------------------------------------------ */
/* libdbus 的事件：跟選單列的 select 一起等                            */
/* ------------------------------------------------------------------ */

static DBusWatch *watches[32];
static int nwatches;
typedef struct { DBusTimeout *t; long due; } TO;
static TO tos[32];
static int ntos;

static dbus_bool_t add_watch(DBusWatch *w, void *d) { (void)d; if (nwatches >= 32) return FALSE; watches[nwatches++] = w; return TRUE; }
static void remove_watch(DBusWatch *w, void *d)
{
	(void)d;
	for (int i = 0; i < nwatches; i++) if (watches[i] == w) { watches[i] = watches[--nwatches]; break; }
}
static void toggle_watch(DBusWatch *w, void *d) { (void)w; (void)d; }
static void to_arm(TO *t) { t->due = dbus_timeout_get_enabled(t->t) ? pm_now_ms() + dbus_timeout_get_interval(t->t) : 0; }
static dbus_bool_t add_timeout(DBusTimeout *t, void *d) { (void)d; if (ntos >= 32) return FALSE; tos[ntos].t = t; to_arm(&tos[ntos++]); return TRUE; }
static void remove_timeout(DBusTimeout *t, void *d)
{
	(void)d;
	for (int i = 0; i < ntos; i++) if (tos[i].t == t) { tos[i] = tos[--ntos]; break; }
}
static void toggle_timeout(DBusTimeout *t, void *d) { (void)d; for (int i = 0; i < ntos; i++) if (tos[i].t == t) to_arm(&tos[i]); }

int sni_fds(fd_set *r, fd_set *w, int maxfd)
{
	for (int i = 0; bus && i < nwatches; i++) {
		if (!dbus_watch_get_enabled(watches[i])) continue;
		int fd = dbus_watch_get_unix_fd(watches[i]);
		unsigned f = dbus_watch_get_flags(watches[i]);
		if (fd < 0) continue;
		if (f & DBUS_WATCH_READABLE) FD_SET(fd, r);
		if (f & DBUS_WATCH_WRITABLE) FD_SET(fd, w);
		if (fd > maxfd) maxfd = fd;
	}
	return maxfd;
}

long sni_wait(long now)
{
	long m = -1;
	for (int i = 0; bus && i < ntos; i++)
		if (tos[i].due) { long d = MAX(0, tos[i].due - now); m = m < 0 ? d : MIN(m, d); }
	if (bus && dbus_connection_get_dispatch_status(bus) == DBUS_DISPATCH_DATA_REMAINS) m = 0;
	return m;
}

void sni_handle(fd_set *r, fd_set *w, long now)
{
	if (!bus) return;
	DBusWatch *ws[32];
	int n = nwatches;
	memcpy(ws, watches, sizeof(DBusWatch *) * (size_t)n);
	for (int i = 0; i < n; i++) {
		int still = 0;
		for (int k = 0; k < nwatches; k++) still |= watches[k] == ws[i];
		if (!still || !dbus_watch_get_enabled(ws[i])) continue;
		int fd = dbus_watch_get_unix_fd(ws[i]);
		unsigned f = 0;
		if (fd >= 0 && FD_ISSET(fd, r)) f |= DBUS_WATCH_READABLE;
		if (fd >= 0 && FD_ISSET(fd, w)) f |= DBUS_WATCH_WRITABLE;
		if (f) dbus_watch_handle(ws[i], f);
	}
	/* 到時間的逾時（處理時清單可能變動：先抄一份） */
	DBusTimeout *due[32];
	int nd = 0;
	for (int i = 0; i < ntos; i++) if (tos[i].due && now >= tos[i].due) due[nd++] = tos[i].t;
	for (int i = 0; i < nd; i++) {
		for (int k = 0; k < ntos; k++) if (tos[k].t == due[i]) { dbus_timeout_handle(due[i]); break; }
		for (int k = 0; k < ntos; k++) if (tos[k].t == due[i]) to_arm(&tos[k]);
	}
	dbus_connection_ref(bus);
	while (dbus_connection_dispatch(bus) == DBUS_DISPATCH_DATA_REMAINS) ;
	dbus_connection_unref(bus);
}

int sni_changed(void) { int c = changed; changed = 0; return c; }

/* ------------------------------------------------------------------ */
/* 項目                                                                */
/* ------------------------------------------------------------------ */

static void item_clear(Item *it)
{
	free(it->pix.d);
	free(it->apix.d);
	if (it->cache) cairo_surface_destroy(it->cache);
}

static Item *find(const char *service, const char *path)
{
	for (int i = 0; i < nitems; i++)
		if (!strcmp(items[i].service, service) && !strcmp(items[i].path, path)) return &items[i];
	return NULL;
}

static void item_remove(int i)
{
	item_clear(&items[i]);
	memmove(&items[i], &items[i + 1], (size_t)(nitems - i - 1) * sizeof *items);
	nitems--;
	changed = 1;
}

/* IconPixmap a(iiay)：挑寬度至少 32 裡最小的一張，都沒有就挑最大的 */
static void parse_pix(DBusMessageIter *arr, Pix *out)
{
	free(out->d);
	memset(out, 0, sizeof *out);
	if (dbus_message_iter_get_arg_type(arr) != DBUS_TYPE_ARRAY) return;
	DBusMessageIter e;
	dbus_message_iter_recurse(arr, &e);
	const unsigned char *best = NULL;
	int bw = 0, bh = 0;
	while (dbus_message_iter_get_arg_type(&e) == DBUS_TYPE_STRUCT) {
		DBusMessageIter s, a;
		dbus_message_iter_recurse(&e, &s);
		int w = 0, h = 0, n = 0;
		const unsigned char *d = NULL;
		if (dbus_message_iter_get_arg_type(&s) == DBUS_TYPE_INT32) { dbus_message_iter_get_basic(&s, &w); dbus_message_iter_next(&s); }
		if (dbus_message_iter_get_arg_type(&s) == DBUS_TYPE_INT32) { dbus_message_iter_get_basic(&s, &h); dbus_message_iter_next(&s); }
		if (dbus_message_iter_get_arg_type(&s) == DBUS_TYPE_ARRAY && dbus_message_iter_get_element_type(&s) == DBUS_TYPE_BYTE) {
			dbus_message_iter_recurse(&s, &a);
			dbus_message_iter_get_fixed_array(&a, &d, &n);
		}
		if (d && w > 0 && h > 0 && w <= 1024 && h <= 1024 && n == w * h * 4) {
			int better = !best || (bw < 32 ? w > bw : (w >= 32 && w < bw));
			if (better) { best = d; bw = w; bh = h; }
		}
		dbus_message_iter_next(&e);
	}
	if (!best) return;
	out->d = malloc((size_t)bw * bh * 4);
	if (!out->d) return;
	memcpy(out->d, best, (size_t)bw * bh * 4);
	out->w = bw;
	out->h = bh;
}

static void put_str(char *dst, size_t n, DBusMessageIter *v)
{
	int t = dbus_message_iter_get_arg_type(v);
	if (t != DBUS_TYPE_STRING && t != DBUS_TYPE_OBJECT_PATH) return;
	const char *s;
	dbus_message_iter_get_basic(v, &s);
	snprintf(dst, n, "%s", s);
}

static void parse_props(Item *it, DBusMessageIter *arr)
{
	DBusMessageIter e;
	dbus_message_iter_recurse(arr, &e);
	while (dbus_message_iter_get_arg_type(&e) == DBUS_TYPE_DICT_ENTRY) {
		DBusMessageIter kv, v;
		const char *k;
		dbus_message_iter_recurse(&e, &kv);
		dbus_message_iter_get_basic(&kv, &k);
		dbus_message_iter_next(&kv);
		dbus_message_iter_recurse(&kv, &v);
		if (!strcmp(k, "Id")) put_str(it->id, sizeof it->id, &v);
		else if (!strcmp(k, "Title")) put_str(it->title, sizeof it->title, &v);
		else if (!strcmp(k, "Status")) put_str(it->status, sizeof it->status, &v);
		else if (!strcmp(k, "IconName")) put_str(it->icon, sizeof it->icon, &v);
		else if (!strcmp(k, "AttentionIconName")) put_str(it->aicon, sizeof it->aicon, &v);
		else if (!strcmp(k, "IconThemePath")) put_str(it->theme, sizeof it->theme, &v);
		else if (!strcmp(k, "Menu")) put_str(it->menu, sizeof it->menu, &v);
		else if (!strcmp(k, "ItemIsMenu") && dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_BOOLEAN) {
			dbus_bool_t b;
			dbus_message_iter_get_basic(&v, &b);
			it->is_menu = b;
		} else if (!strcmp(k, "IconPixmap")) parse_pix(&v, &it->pix);
		else if (!strcmp(k, "AttentionIconPixmap")) parse_pix(&v, &it->apix);
		dbus_message_iter_next(&e);
	}
	/* 選單路徑「/」或「/NO_DBUSMENU」= 沒有選單 */
	if (!strcmp(it->menu, "/") || !strcmp(it->menu, "/NO_DBUSMENU")) it->menu[0] = 0;
}

static char *item_key(const Item *it)
{
	char *k = malloc(strlen(it->service) + strlen(it->path) + 2);
	if (k) sprintf(k, "%s\n%s", it->service, it->path);
	return k;
}

static Item *by_key(const char *key)
{
	const char *nl = strchr(key, '\n');
	if (!nl) return NULL;
	char svc[256];
	snprintf(svc, sizeof svc, "%.*s", (int)(nl - key), key);
	return find(svc, nl + 1);
}

static void got_props(DBusPendingCall *pc, void *data)
{
	DBusMessage *r = dbus_pending_call_steal_reply(pc);
	Item *it = by_key(data);
	if (r && it && dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_METHOD_RETURN) {
		DBusMessageIter a;
		if (dbus_message_iter_init(r, &a) && dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_ARRAY) {
			parse_props(it, &a);
			it->got = 1;
			if (it->cache) { cairo_surface_destroy(it->cache); it->cache = NULL; }
			changed = 1;
		}
	}
	if (r) dbus_message_unref(r);
}

static void refetch(Item *it)
{
	DBusMessage *m = dbus_message_new_method_call(it->service, it->path, PROPS, "GetAll");
	if (!m) return;
	const char *iface = I_IFACE;
	dbus_message_append_args(m, DBUS_TYPE_STRING, &iface, DBUS_TYPE_INVALID);
	DBusPendingCall *pc = NULL;
	if (dbus_connection_send_with_reply(bus, m, &pc, 5000) && pc) {
		dbus_pending_call_set_notify(pc, got_props, item_key(it), free);
		dbus_pending_call_unref(pc);
	}
	dbus_message_unref(m);
	dbus_connection_flush(bus);
}

/* ------------------------------------------------------------------ */
/* StatusNotifierWatcher                                               */
/* ------------------------------------------------------------------ */

static void item_name(const Item *it, char *out, size_t n)
{
	if (!strcmp(it->path, "/StatusNotifierItem")) snprintf(out, n, "%s", it->service);
	else snprintf(out, n, "%s%s", it->service, it->path);
}

static void emit(const char *member, const char *arg)
{
	DBusMessage *s = dbus_message_new_signal(W_PATH, W_NAME, member);
	if (!s) return;
	if (arg) dbus_message_append_args(s, DBUS_TYPE_STRING, &arg, DBUS_TYPE_INVALID);
	dbus_connection_send(bus, s, NULL);
	dbus_message_unref(s);
}

static void register_item(const char *arg, const char *sender)
{
	char service[256], path[256];
	/* 可以給名稱（路徑是 /StatusNotifierItem），或給物件路徑（Ayatana 的寫法，名稱就是註冊的人） */
	if (arg[0] == '/') { snprintf(service, sizeof service, "%s", sender); snprintf(path, sizeof path, "%s", arg); }
	else { snprintf(service, sizeof service, "%s", arg); snprintf(path, sizeof path, "/StatusNotifierItem"); }
	Item *it = find(service, path);
	if (!it) {
		if (nitems >= MAXITEMS) return;
		it = &items[nitems++];
		memset(it, 0, sizeof *it);
		snprintf(it->service, sizeof it->service, "%s", service);
		snprintf(it->path, sizeof it->path, "%s", path);
		snprintf(it->owner, sizeof it->owner, "%s", sender);
		snprintf(it->status, sizeof it->status, "Active");
		char nm[600];
		item_name(it, nm, sizeof nm);
		emit("StatusNotifierItemRegistered", nm);
	}
	refetch(it);
}

static void append_variant_items(DBusMessageIter *it)
{
	DBusMessageIter v, a;
	dbus_message_iter_open_container(it, DBUS_TYPE_VARIANT, "as", &v);
	dbus_message_iter_open_container(&v, DBUS_TYPE_ARRAY, "s", &a);
	for (int i = 0; i < nitems; i++) {
		char nm[600];
		const char *p = nm;
		item_name(&items[i], nm, sizeof nm);
		dbus_message_iter_append_basic(&a, DBUS_TYPE_STRING, &p);
	}
	dbus_message_iter_close_container(&v, &a);
	dbus_message_iter_close_container(it, &v);
}

static void append_prop(DBusMessageIter *it, const char *name)
{
	if (!strcmp(name, "RegisteredStatusNotifierItems")) append_variant_items(it);
	else {
		DBusMessageIter v;
		int is_b = !strcmp(name, "IsStatusNotifierHostRegistered");
		dbus_message_iter_open_container(it, DBUS_TYPE_VARIANT, is_b ? "b" : "i", &v);
		if (is_b) { dbus_bool_t t = TRUE; dbus_message_iter_append_basic(&v, DBUS_TYPE_BOOLEAN, &t); }
		else { dbus_int32_t z = 0; dbus_message_iter_append_basic(&v, DBUS_TYPE_INT32, &z); }
		dbus_message_iter_close_container(it, &v);
	}
}

static const char *const wprops[] = { "RegisteredStatusNotifierItems", "IsStatusNotifierHostRegistered", "ProtocolVersion" };

static DBusHandlerResult watcher_msg(DBusConnection *c, DBusMessage *m, void *data)
{
	(void)data;
	const char *iface = dbus_message_get_interface(m), *mem = dbus_message_get_member(m), *sender = dbus_message_get_sender(m);
	if (dbus_message_get_type(m) != DBUS_MESSAGE_TYPE_METHOD_CALL || !mem) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	DBusMessage *r = NULL;
	if (!strcmp(mem, "RegisterStatusNotifierItem") && (!iface || !strcmp(iface, W_NAME))) {
		const char *arg = NULL;
		if (dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &arg, DBUS_TYPE_INVALID) && arg && sender) {
			register_item(arg, sender);
			r = dbus_message_new_method_return(m);
		} else r = dbus_message_new_error(m, DBUS_ERROR_INVALID_ARGS, "need a service name or object path");
	} else if (!strcmp(mem, "RegisterStatusNotifierHost") && (!iface || !strcmp(iface, W_NAME))) {
		r = dbus_message_new_method_return(m);
	} else if (iface && !strcmp(iface, PROPS) && !strcmp(mem, "Get")) {
		const char *pi = NULL, *pn = NULL;
		if (dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &pi, DBUS_TYPE_STRING, &pn, DBUS_TYPE_INVALID) && pn &&
		    (!strcmp(pn, wprops[0]) || !strcmp(pn, wprops[1]) || !strcmp(pn, wprops[2]))) {
			r = dbus_message_new_method_return(m);
			DBusMessageIter it;
			dbus_message_iter_init_append(r, &it);
			append_prop(&it, pn);
		} else r = dbus_message_new_error(m, DBUS_ERROR_UNKNOWN_PROPERTY, "no such property");
	} else if (iface && !strcmp(iface, PROPS) && !strcmp(mem, "GetAll")) {
		r = dbus_message_new_method_return(m);
		DBusMessageIter it, a, e;
		dbus_message_iter_init_append(r, &it);
		dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &a);
		for (unsigned i = 0; i < LEN(wprops); i++) {
			dbus_message_iter_open_container(&a, DBUS_TYPE_DICT_ENTRY, NULL, &e);
			dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &wprops[i]);
			append_prop(&e, wprops[i]);
			dbus_message_iter_close_container(&a, &e);
		}
		dbus_message_iter_close_container(&it, &a);
	} else if (iface && !strcmp(iface, "org.freedesktop.DBus.Introspectable") && !strcmp(mem, "Introspect")) {
		static const char *xml =
			"<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "
			"\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
			"<node><interface name=\"" W_NAME "\">"
			"<method name=\"RegisterStatusNotifierItem\"><arg name=\"service\" type=\"s\" direction=\"in\"/></method>"
			"<method name=\"RegisterStatusNotifierHost\"><arg name=\"service\" type=\"s\" direction=\"in\"/></method>"
			"<property name=\"RegisteredStatusNotifierItems\" type=\"as\" access=\"read\"/>"
			"<property name=\"IsStatusNotifierHostRegistered\" type=\"b\" access=\"read\"/>"
			"<property name=\"ProtocolVersion\" type=\"i\" access=\"read\"/>"
			"<signal name=\"StatusNotifierItemRegistered\"><arg type=\"s\"/></signal>"
			"<signal name=\"StatusNotifierItemUnregistered\"><arg type=\"s\"/></signal>"
			"<signal name=\"StatusNotifierHostRegistered\"/>"
			"</interface></node>\n";
		r = dbus_message_new_method_return(m);
		dbus_message_append_args(r, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID);
	} else {
		r = dbus_message_new_error(m, DBUS_ERROR_UNKNOWN_METHOD, "unknown method");
	}
	if (r) { dbus_connection_send(c, r, NULL); dbus_message_unref(r); }
	return DBUS_HANDLER_RESULT_HANDLED;
}

/* 訊號：程式離開、項目的圖示或狀態變了 */
static DBusHandlerResult filter(DBusConnection *c, DBusMessage *m, void *data)
{
	(void)c; (void)data;
	if (dbus_message_get_type(m) != DBUS_MESSAGE_TYPE_SIGNAL) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	const char *iface = dbus_message_get_interface(m), *mem = dbus_message_get_member(m), *sender = dbus_message_get_sender(m);
	if (!iface || !mem) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	if (!strcmp(iface, "org.freedesktop.DBus") && !strcmp(mem, "NameOwnerChanged")) {
		const char *name, *old, *nw;
		if (dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING, &old, DBUS_TYPE_STRING, &nw, DBUS_TYPE_INVALID) && !*nw) {
			for (int i = nitems - 1; i >= 0; i--)
				if (!strcmp(items[i].owner, name) || !strcmp(items[i].service, name)) {
					char nm[600];
					item_name(&items[i], nm, sizeof nm);
					emit("StatusNotifierItemUnregistered", nm);
					item_remove(i);
				}
		}
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}
	if (!strcmp(iface, I_IFACE) && sender) {
		const char *path = dbus_message_get_path(m);
		for (int i = 0; i < nitems; i++) {
			Item *it = &items[i];
			if (strcmp(it->owner, sender) && strcmp(it->service, sender)) continue;
			if (path && strcmp(it->path, path)) continue;
			if (!strcmp(mem, "NewStatus")) {
				const char *st;
				if (dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &st, DBUS_TYPE_INVALID)) {
					snprintf(it->status, sizeof it->status, "%s", st);
					if (it->cache) { cairo_surface_destroy(it->cache); it->cache = NULL; }
					changed = 1;
				}
			} else refetch(it);
		}
	}
	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

int sni_init(void)
{
	/* 沒有 session bus 位址就不做（不要讓 libdbus 自己去啟動一個） */
	if (!getenv("DBUS_SESSION_BUS_ADDRESS")) {
		const char *rt = getenv("XDG_RUNTIME_DIR");
		char p[PATH_MAX], addr[PATH_MAX + 16];
		if (!rt) return -1;
		snprintf(p, sizeof p, "%s/bus", rt);
		if (access(p, F_OK)) return -1;
		snprintf(addr, sizeof addr, "unix:path=%s", p);
		setenv("DBUS_SESSION_BUS_ADDRESS", addr, 1);
	}
	DBusError err;
	dbus_error_init(&err);
	bus = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
	if (!bus) { dbus_error_free(&err); return -1; }
	dbus_connection_set_exit_on_disconnect(bus, FALSE);
	int r = dbus_bus_request_name(bus, W_NAME, DBUS_NAME_FLAG_DO_NOT_QUEUE, &err);
	if (r != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) {
		/* 已經有別的 watcher（例如 snixembed、別的面板）：讓它處理，免得圖示出現兩次 */
		dbus_error_free(&err);
		dbus_connection_close(bus);
		dbus_connection_unref(bus);
		bus = NULL;
		return -1;
	}
	char host[64];
	snprintf(host, sizeof host, "org.kde.StatusNotifierHost-%d", (int)getpid());
	dbus_bus_request_name(bus, host, DBUS_NAME_FLAG_DO_NOT_QUEUE, NULL);
	static const DBusObjectPathVTable vt = { .message_function = watcher_msg };
	dbus_connection_register_object_path(bus, W_PATH, &vt, NULL);
	dbus_connection_add_filter(bus, filter, NULL, NULL);
	dbus_bus_add_match(bus, "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged'", NULL);
	dbus_bus_add_match(bus, "type='signal',interface='" I_IFACE "'", NULL);
	dbus_connection_set_watch_functions(bus, add_watch, remove_watch, toggle_watch, NULL, NULL);
	dbus_connection_set_timeout_functions(bus, add_timeout, remove_timeout, toggle_timeout, NULL, NULL);
	/* 選單列重新啟動時，用名稱註冊的項目（Electron 等）不會再註冊一次：自己把 bus 上的找回來 */
	DBusMessage *q = dbus_message_new_method_call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "ListNames");
	DBusMessage *names = q ? dbus_connection_send_with_reply_and_block(bus, q, 1000, NULL) : NULL;
	if (q) dbus_message_unref(q);
	char **v = NULL;
	int nv = 0;
	if (names && dbus_message_get_args(names, NULL, DBUS_TYPE_ARRAY, DBUS_TYPE_STRING, &v, &nv, DBUS_TYPE_INVALID)) {
		for (int i = 0; i < nv; i++) {
			if (strncmp(v[i], "org.kde.StatusNotifierItem-", 27)) continue;
			const char *nm = v[i], *owner = NULL;
			DBusMessage *g = dbus_message_new_method_call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner");
			if (!g) continue;
			dbus_message_append_args(g, DBUS_TYPE_STRING, &nm, DBUS_TYPE_INVALID);
			DBusMessage *o = dbus_connection_send_with_reply_and_block(bus, g, 1000, NULL);
			dbus_message_unref(g);
			if (o && dbus_message_get_args(o, NULL, DBUS_TYPE_STRING, &owner, DBUS_TYPE_INVALID) && owner) register_item(nm, owner);
			if (o) dbus_message_unref(o);
		}
		dbus_free_string_array(v);
	}
	if (names) dbus_message_unref(names);
	/* 之前已經在等 host 的程式（例如先用 XEmbed 的）收到這個會改用 StatusNotifierItem */
	emit("StatusNotifierHostRegistered", NULL);
	dbus_connection_flush(bus);
	return 0;
}

/* ------------------------------------------------------------------ */
/* 圖示                                                                */
/* ------------------------------------------------------------------ */

static Item *visible(int i)
{
	for (int k = 0; k < nitems; k++) {
		if (!items[k].got || !strcmp(items[k].status, "Passive")) continue;
		if (i-- == 0) return &items[k];
	}
	return NULL;
}

int sni_count(void)
{
	int n = 0;
	for (int k = 0; k < nitems; k++) n += items[k].got && strcmp(items[k].status, "Passive");
	return n;
}

const char *sni_title(int i)
{
	Item *it = visible(i);
	return it ? (it->title[0] ? it->title : it->id) : "";
}

/* IconThemePath 底下找：直接放的、或照圖示主題的資料夾結構放的（挑尺寸最接近的） */
static cairo_surface_t *theme_icon(const char *dir, const char *name, int size)
{
	char p[PATH_MAX];
	static const char *const ext[] = { "png", "svg" };
	for (int e = 0; e < 2; e++) {
		snprintf(p, sizeof p, "%s/%s.%s", dir, name, ext[e]);
		if (!access(p, R_OK)) return pm_icon_file(p, size);
	}
	char best[PATH_MAX] = "";
	int bd = 1 << 30;
	static const char *const pats[] = { "%s/*/*/*/%s.png", "%s/*/*/%s.png", "%s/*/%s.png", "%s/*/*/*/%s.svg", "%s/*/*/%s.svg" };
	for (unsigned k = 0; k < LEN(pats) && !best[0]; k++) {
		char pat[PATH_MAX + 300];
		snprintf(pat, sizeof pat, pats[k], dir, name);
		glob_t g;
		if (glob(pat, 0, NULL, &g) == 0)
			for (size_t i = 0; i < g.gl_pathc; i++) {
				int s = 0;   /* 路徑裡的尺寸，例如 …/22x22/apps/… */
				for (const char *c = g.gl_pathv[i] + 1; *c; c++) if (*c >= '0' && *c <= '9' && c[-1] == '/') { s = atoi(c); break; }
				int d = s ? abs(s - size * 2) : 500;
				if (d < bd) { bd = d; snprintf(best, sizeof best, "%s", g.gl_pathv[i]); }
			}
		globfree(&g);
	}
	return best[0] ? pm_icon_file(best, size) : NULL;
}

static cairo_surface_t *pix_icon(const Pix *p, int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, p->w, p->h);
	if (cairo_surface_status(s)) { cairo_surface_destroy(s); return NULL; }
	unsigned char *dst = cairo_image_surface_get_data(s);
	int stride = cairo_image_surface_get_stride(s);
	for (int y = 0; y < p->h; y++)
		for (int x = 0; x < p->w; x++) {
			const unsigned char *q = p->d + ((size_t)y * p->w + x) * 4;   /* A R G B */
			unsigned a = q[0], r = q[1] * a / 255, g = q[2] * a / 255, b = q[3] * a / 255;
			((uint32_t *)(dst + y * stride))[x] = (a << 24) | (r << 16) | (g << 8) | b;
		}
	cairo_surface_mark_dirty(s);
	cairo_surface_t *r = pm_icon_scale(s, p->w, p->h, size);
	cairo_surface_destroy(s);
	return r;
}

cairo_surface_t *sni_icon(int i, int size)
{
	Item *it = visible(i);
	if (!it) return NULL;
	if (it->cache && it->cache_size == size) return it->cache;
	if (it->cache) cairo_surface_destroy(it->cache);
	int att = !strcmp(it->status, "NeedsAttention");
	const char *name = att && it->aicon[0] ? it->aicon : it->icon;
	const Pix *px = att && it->apix.d ? &it->apix : &it->pix;
	cairo_surface_t *s = NULL;
	if (name[0] && it->theme[0]) s = theme_icon(it->theme, name, size);
	if (!s && name[0]) s = pm_icon_load(name, size);
	if (!s && px->d) s = pix_icon(px, size);
	if (!s && att && it->pix.d) s = pix_icon(&it->pix, size);
	it->cache = s;
	it->cache_size = size;
	return s;
}

/* ------------------------------------------------------------------ */
/* 點擊與選單（com.canonical.dbusmenu）                                 */
/* ------------------------------------------------------------------ */

typedef struct { int id, parent, enabled, sep, toggle, state, submenu; char label[200]; } MNode;
static MNode mn[400];
static int nmn, chosen;

static void parse_layout(DBusMessageIter *st, int parent, int depth)
{
	if (dbus_message_iter_get_arg_type(st) != DBUS_TYPE_STRUCT || nmn >= (int)LEN(mn) || depth > 8) return;
	DBusMessageIter f, a;
	dbus_message_iter_recurse(st, &f);
	int id = 0;
	if (dbus_message_iter_get_arg_type(&f) != DBUS_TYPE_INT32) return;
	dbus_message_iter_get_basic(&f, &id);
	dbus_message_iter_next(&f);
	MNode n = { .id = id, .parent = parent, .enabled = 1 };
	int vis = 1;
	if (dbus_message_iter_get_arg_type(&f) == DBUS_TYPE_ARRAY) {
		dbus_message_iter_recurse(&f, &a);
		while (dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_DICT_ENTRY) {
			DBusMessageIter kv, v;
			const char *k;
			dbus_message_iter_recurse(&a, &kv);
			dbus_message_iter_get_basic(&kv, &k);
			dbus_message_iter_next(&kv);
			dbus_message_iter_recurse(&kv, &v);
			int t = dbus_message_iter_get_arg_type(&v);
			if (t == DBUS_TYPE_STRING) {
				const char *s;
				dbus_message_iter_get_basic(&v, &s);
				if (!strcmp(k, "label")) {
					/* 去掉快速鍵的底線（「__」是真的底線），Tab 換成空白 */
					size_t o = 0;
					for (const char *c = s; *c && o < sizeof n.label - 1; c++) {
						if (*c == '_') { if (c[1] == '_') { n.label[o++] = '_'; c++; } continue; }
						n.label[o++] = *c == '\t' ? ' ' : *c;
					}
					n.label[o] = 0;
				} else if (!strcmp(k, "type")) n.sep = !strcmp(s, "separator");
				else if (!strcmp(k, "toggle-type")) n.toggle = !strcmp(s, "checkmark") ? 1 : !strcmp(s, "radio") ? 2 : 0;
				else if (!strcmp(k, "children-display")) n.submenu = !strcmp(s, "submenu");
			} else if (t == DBUS_TYPE_BOOLEAN) {
				dbus_bool_t b;
				dbus_message_iter_get_basic(&v, &b);
				if (!strcmp(k, "enabled")) n.enabled = b;
				else if (!strcmp(k, "visible")) vis = b;
			} else if (t == DBUS_TYPE_INT32 && !strcmp(k, "toggle-state")) {
				dbus_int32_t x;
				dbus_message_iter_get_basic(&v, &x);
				n.state = x == 1;
			}
			dbus_message_iter_next(&a);
		}
		dbus_message_iter_next(&f);
	}
	if (!vis) return;
	int me = nmn;
	mn[nmn++] = n;
	if (dbus_message_iter_get_arg_type(&f) == DBUS_TYPE_ARRAY) {
		dbus_message_iter_recurse(&f, &a);
		int kids = 0;
		while (dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_VARIANT) {
			DBusMessageIter v;
			dbus_message_iter_recurse(&a, &v);
			parse_layout(&v, me, depth + 1);
			kids++;
			dbus_message_iter_next(&a);
		}
		if (kids && me > 0) mn[me].submenu = 1;
	}
}

static DBusMessage *call_block(Item *it, const char *path, const char *iface, const char *member, int timeout, int first, ...)
{
	DBusMessage *m = dbus_message_new_method_call(it->service, path, iface, member);
	if (!m) return NULL;
	va_list ap;
	va_start(ap, first);
	if (first != DBUS_TYPE_INVALID) dbus_message_append_args_valist(m, first, ap);
	va_end(ap);
	DBusMessage *r = dbus_connection_send_with_reply_and_block(bus, m, timeout, NULL);
	dbus_message_unref(m);
	return r;
}

/* 拿 parent 底下的選單（AboutToShow 讓程式先準備好內容） */
static int fetch_menu(Item *it, int parent)
{
	nmn = 0;
	DBusMessage *r = call_block(it, it->menu, M_IFACE, "AboutToShow", 500, DBUS_TYPE_INT32, &parent, DBUS_TYPE_INVALID);
	if (r) dbus_message_unref(r);
	DBusMessage *m = dbus_message_new_method_call(it->service, it->menu, M_IFACE, "GetLayout");
	if (!m) return -1;
	dbus_int32_t depth = -1;
	DBusMessageIter i, a;
	dbus_message_iter_init_append(m, &i);
	dbus_message_iter_append_basic(&i, DBUS_TYPE_INT32, &parent);
	dbus_message_iter_append_basic(&i, DBUS_TYPE_INT32, &depth);
	dbus_message_iter_open_container(&i, DBUS_TYPE_ARRAY, "s", &a);
	dbus_message_iter_close_container(&i, &a);
	r = dbus_connection_send_with_reply_and_block(bus, m, 1500, NULL);
	dbus_message_unref(m);
	if (!r) return -1;
	DBusMessageIter ri;
	if (dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_METHOD_RETURN && dbus_message_iter_init(r, &ri)) {
		dbus_message_iter_next(&ri);   /* revision */
		parse_layout(&ri, -1, 0);
	}
	dbus_message_unref(r);
	return nmn ? 0 : -1;
}

static void pick(const Arg *a) { chosen = a->i; }

static void menu_event(Item *it, int id, const char *ev)
{
	DBusMessage *m = dbus_message_new_method_call(it->service, it->menu, M_IFACE, "Event");
	if (!m) return;
	DBusMessageIter i, v;
	dbus_uint32_t ts = (dbus_uint32_t)time(NULL);
	dbus_int32_t zero = 0;
	dbus_message_iter_init_append(m, &i);
	dbus_message_iter_append_basic(&i, DBUS_TYPE_INT32, &id);
	dbus_message_iter_append_basic(&i, DBUS_TYPE_STRING, &ev);
	dbus_message_iter_open_container(&i, DBUS_TYPE_VARIANT, "i", &v);
	dbus_message_iter_append_basic(&v, DBUS_TYPE_INT32, &zero);
	dbus_message_iter_close_container(&i, &v);
	dbus_message_iter_append_basic(&i, DBUS_TYPE_UINT32, &ts);
	dbus_message_set_no_reply(m, TRUE);
	dbus_connection_send(bus, m, NULL);
	dbus_message_unref(m);
	dbus_connection_flush(bus);
}

void (*sni_popup)(const MenuItem *m, int n, int x, int y) = pm_popup;

static void show_menu(Item *it, int x, int y)
{
	char key[600];
	snprintf(key, sizeof key, "%s\n%s", it->service, it->path);
	int parent = 0;
	for (int round = 0; round < 8; round++) {
		Item *cur = by_key(key);   /* 程式可能在選單開著時離開了 */
		if (!cur || !cur->menu[0] || fetch_menu(cur, parent)) return;
		static MenuItem m[200];
		static char labels[200][210];
		int n = 0;
		for (int k = 1; k < nmn && n < (int)LEN(m); k++) {
			if (mn[k].parent != 0) continue;
			if (mn[k].sep) { if (n && m[n - 1].label) { m[n].label = NULL; m[n].fn = NULL; n++; } continue; }
			snprintf(labels[n], sizeof labels[n], "%s%s%s", mn[k].toggle ? (mn[k].state ? "\1" : "\2") : "", mn[k].label, mn[k].submenu ? " ›" : "");
			m[n].label = labels[n];
			m[n].fn = mn[k].enabled ? pick : pm_menu_off;
			m[n].arg.i = k;
			n++;
		}
		while (n && !m[n - 1].label) n--;
		if (!n) return;
		chosen = -1;
		menu_event(cur, parent, "opened");
		sni_popup(m, n, x, y);
		cur = by_key(key);
		if (!cur) return;
		menu_event(cur, parent, "closed");
		if (chosen <= 0) return;
		if (mn[chosen].submenu) { parent = mn[chosen].id; continue; }   /* 子選單：在同一個位置再開一層 */
		menu_event(cur, mn[chosen].id, "clicked");
		return;
	}
}

typedef struct { char key[600]; int mx, my; } Fallback;

/* Activate 失敗（程式沒有實作）就改開選單 */
static void activate_done(DBusPendingCall *pc, void *data)
{
	Fallback *fb = data;
	DBusMessage *r = dbus_pending_call_steal_reply(pc);
	if (r && dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_ERROR) {
		Item *it = by_key(fb->key);
		if (it && it->menu[0]) show_menu(it, fb->mx, fb->my);
	}
	if (r) dbus_message_unref(r);
}

static void call_xy(Item *it, const char *member, int x, int y, int mx, int my, int fallback)
{
	DBusMessage *m = dbus_message_new_method_call(it->service, it->path, I_IFACE, member);
	if (!m) return;
	dbus_int32_t ix = x, iy = y;
	dbus_message_append_args(m, DBUS_TYPE_INT32, &ix, DBUS_TYPE_INT32, &iy, DBUS_TYPE_INVALID);
	DBusPendingCall *pc = NULL;
	if (fallback && dbus_connection_send_with_reply(bus, m, &pc, 3000) && pc) {
		Fallback *fb = calloc(1, sizeof *fb);
		if (fb) {
			snprintf(fb->key, sizeof fb->key, "%s\n%s", it->service, it->path);
			fb->mx = mx;
			fb->my = my;
			dbus_pending_call_set_notify(pc, activate_done, fb, free);
		}
		dbus_pending_call_unref(pc);
	} else {
		dbus_message_set_no_reply(m, TRUE);
		dbus_connection_send(bus, m, NULL);
	}
	dbus_message_unref(m);
	dbus_connection_flush(bus);
}

void sni_click(int i, int button, int x_root, int y_root, int menu_x, int menu_y)
{
	Item *it = visible(i);
	if (!it || !bus) return;
	if (button == Button1) {
		if (it->is_menu && it->menu[0]) show_menu(it, menu_x, menu_y);
		else call_xy(it, "Activate", x_root, y_root, menu_x, menu_y, it->menu[0] != 0);
	} else if (button == Button3) {
		if (it->menu[0]) show_menu(it, menu_x, menu_y);
		else call_xy(it, "ContextMenu", x_root, y_root, menu_x, menu_y, 0);
	} else if (button == Button2) {
		call_xy(it, "SecondaryActivate", x_root, y_root, menu_x, menu_y, 0);
	} else if (button == Button4 || button == Button5) {
		DBusMessage *m = dbus_message_new_method_call(it->service, it->path, I_IFACE, "Scroll");
		if (!m) return;
		dbus_int32_t d = button == Button4 ? -1 : 1;
		const char *o = "vertical";
		dbus_message_append_args(m, DBUS_TYPE_INT32, &d, DBUS_TYPE_STRING, &o, DBUS_TYPE_INVALID);
		dbus_message_set_no_reply(m, TRUE);
		dbus_connection_send(bus, m, NULL);
		dbus_message_unref(m);
		dbus_connection_flush(bus);
	}
}
