/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-notify — Pomelo 通知服務
 *
 * 實作 freedesktop 通知規格（D-Bus：org.freedesktop.Notifications），
 * notify-send、瀏覽器、各種程式的通知都會顯示在右上角。
 * 點一下通知會觸發預設動作並關閉；勿擾模式（notify.dnd = 1）時只顯示緊急通知；
 * 螢幕鎖定中先暫存，解鎖後再顯示。
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <pomelo-wl.h>
#include <dbus/dbus.h>
#include <sys/select.h>

#define PATH  "/org/freedesktop/Notifications"
#define IFACE "org.freedesktop.Notifications"
#define W     360
#define MAXN  32

typedef struct {
	unsigned id;
	char app[64], summary[256], body[1024], icon[512];
	int urgency, has_default, shown;
	long expire;          /* 0 = 不會自動消失 */
	Window win;
	PmWl *wl;             /* 原生 Wayland：overlay 層的 layer 視窗（放不下時拿掉，有空間再建） */
	int h;
	cairo_surface_t *img;
} Note;

static Note notes[MAXN];
static int nnotes;
static unsigned next_id = 1;
static DBusConnection *bus;
static Atom a_locked;
static int native;            /* Wayland 工作階段：每則通知是 layer-shell 的 overlay 視窗 */
static int nat_out = -1;      /* 原生：放在哪個螢幕（主要顯示器） */
static Rect nat_m;            /* 那個螢幕的位置與大小 */
static const int bar_gap = 34;

static int xerror(Display *d, XErrorEvent *e) { (void)d; (void)e; return 0; }

/* ------------------------------------------------------------------ */
/* 文字處理                                                            */
/* ------------------------------------------------------------------ */

/* 去掉 <b> <i> <a> 等標記並還原 &amp; 等字元 */
static void strip_markup(const char *in, char *out, size_t n)
{
	size_t k = 0;
	for (const char *p = in; *p && k + 1 < n; p++) {
		if (*p == '<') { while (*p && *p != '>') p++; if (!*p) break; continue; }
		if (*p == '&') {
			static const struct { const char *e; char c; } ents[] = {
				{ "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' },
			};
			int done = 0;
			for (unsigned i = 0; i < LEN(ents) && !done; i++)
				if (!strncmp(p, ents[i].e, strlen(ents[i].e))) { out[k++] = ents[i].c; p += strlen(ents[i].e) - 1; done = 1; }
			if (done) continue;
		}
		out[k++] = *p;
	}
	out[k] = 0;
}

/* 自動換行：最多 max 行，回傳行數；超過時最後一行加「…」 */
static int wrap(cairo_t *cr, const char *s, double width, char lines[][256], int max)
{
	int n = 0;
	const char *p = s;
	while (*p && n < max) {
		if (*p == '\n') { p++; continue; }
		size_t best = 0, lastspace = 0, i = 0;
		char tmp[256];
		while (p[i] && p[i] != '\n' && i < sizeof tmp - 5) {
			size_t j = i + 1;
			while (p[j] && ((unsigned char)p[j] & 0xc0) == 0x80) j++;
			snprintf(tmp, sizeof tmp, "%.*s", (int)j, p);
			if (pm_textw(cr, tmp) > width) break;
			if (p[i] == ' ') lastspace = j;
			best = i = j;
		}
		if (!best) {   /* 一個字都放不下 */
			best = 1;
			while (p[best] && ((unsigned char)p[best] & 0xc0) == 0x80) best++;
		}
		if (p[best] && p[best] != '\n' && lastspace > best / 2) best = lastspace;   /* 英文盡量在空白處斷行 */
		snprintf(lines[n], 256, "%.*s", (int)best, p);
		p += best;
		while (*p == ' ') p++;
		n++;
	}
	if (*p && n == max) {   /* 還有沒放下的文字：最後一行加上「…」 */
		char t[260];
		snprintf(t, sizeof t, "%s…", lines[n - 1]);
		pm_ellipsize(cr, t, width, lines[n - 1], 256);
	}
	return n;
}

/* ------------------------------------------------------------------ */
/* 視窗                                                                */
/* ------------------------------------------------------------------ */

/* 鎖定中：根視窗的 _POMELO_LOCKED（X11 工作階段是 pomelo-lock 寫的，Wayland 工作階段是 compositor 寫的）；
 * 沒有 X 連線時當作沒鎖 */
static int locked(void)
{
	if (!dpy) return 0;
	Atom type; int fmt; unsigned long n = 0, extra;
	unsigned char *p = NULL;
	int r = XGetWindowProperty(dpy, pm_root, a_locked, 0, 1, False, XA_CARDINAL, &type, &fmt, &n, &extra, &p) == Success && n;
	if (p) XFree(p);
	return r;
}

static void measure(Note *nt)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *cr = cairo_create(s);
	char lines[4][256];
	pm_font(cr, 13, 0);
	int nl = nt->body[0] ? wrap(cr, nt->body, W - 80, lines, 4) : 0;
	nt->h = MAX(70, 44 + nl * 18 + 12);
	cairo_destroy(cr);
	cairo_surface_destroy(s);
}

/* 點在關閉鈕上嗎（座標是視窗內的實際位置；RTL 時版面鏡射，鈕在左邊） */
static int close_hit(int x, int y)
{
	int cx = pm_is_rtl() ? 20 : W - 20;
	return x >= cx - 14 && x <= cx + 14 && y >= 4 && y <= 34;
}

static void draw_note(Note *nt)
{
	unsigned bg = pm_dark ? 0x2c2c2e : 0xf6f6f8, fg = pm_dark ? 0xf2f2f2 : 0x1d1d1f, dim = pm_dark ? 0xa1a1a6 : 0x6e6e73;
	Paint p;
	cairo_t *cr;
	if (nt->wl) {   /* 原生：圓角外面透明（X 版是 Shape 裁的） */
		cr = pmwl_begin(nt->wl, NULL, NULL);
		cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
		cairo_paint(cr);
		cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
		pm_rrect(cr, 0, 0, W, nt->h, 14, 14);
		cairo_clip(cr);
	} else if (nt->win) {
		cr = pm_paint_begin(&p, nt->win, W, nt->h);
	} else {
		return;
	}
	pm_rgb(cr, pm_dark ? 0x48484a : 0xd1d1d6);
	cairo_paint(cr);
	pm_rrect(cr, 1, 1, W - 2, nt->h - 2, 13, 13);
	pm_rgb(cr, bg);
	cairo_fill(cr);
	pm_rtl_begin(cr, W);   /* RTL：版面鏡射（字與圖片由 libpomelo 翻回來） */
	double tx = 16;
	if (nt->img) {
		cairo_save(cr);
		pm_rrect(cr, 14, 14, 40, 40, 8, 8);
		cairo_clip(cr);
		cairo_set_source_surface(cr, nt->img, 14, 14);
		cairo_paint(cr);
		cairo_restore(cr);
		tx = 66;
	}
	if (nt->urgency == 2) {   /* 緊急：左邊紅條 */
		pm_rrect(cr, 4, 12, 3, nt->h - 24, 1.5, 1.5);
		pm_rgb(cr, 0xff453a);
		cairo_fill(cr);
	}
	char buf[300];
	pm_font(cr, 11.5, 0);
	pm_rgb(cr, dim);
	pm_ellipsize(cr, nt->app[0] ? nt->app : _("通知"), W - tx - 40, buf, sizeof buf);
	pm_text(cr, tx, 20, buf);
	{   /* 右上角的關閉鈕（RTL 在左上）：點它只關閉，不觸發通知的預設動作 */
		double cx = W - 20, cy = 18;
		pm_rgb(cr, dim);
		cairo_set_line_width(cr, 1.4);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_move_to(cr, cx - 4, cy - 4); cairo_line_to(cr, cx + 4, cy + 4);
		cairo_move_to(cr, cx + 4, cy - 4); cairo_line_to(cr, cx - 4, cy + 4);
		cairo_stroke(cr);
	}
	pm_font(cr, 13.5, 1);
	pm_rgb(cr, fg);
	pm_ellipsize(cr, nt->summary, W - tx - 16, buf, sizeof buf);
	pm_text(cr, tx, 40, buf);
	if (nt->body[0]) {
		char lines[4][256];
		pm_font(cr, 13, 0);
		pm_rgb(cr, fg);
		int nl = wrap(cr, nt->body, W - tx - 16, lines, 4);
		for (int i = 0; i < nl; i++) pm_text(cr, tx, 60 + i * 18, lines[i]);
	}
	if (nt->wl) pmwl_end(nt->wl, cr);
	else pm_paint_end(&p, cr, 0, 0);
}

/* 原生：從右上角往下排，用 layer 視窗的邊距；放不下的先把視窗拿掉 */
static void layout_native(void)
{
	int y = bar_gap;
	for (int i = nnotes - 1; i >= 0; i--) {   /* 新的在上面 */
		Note *nt = &notes[i];
		if (!nt->shown) continue;
		if (nat_m.h && y + nt->h > nat_m.h - 20) {
			if (nt->wl) { pmwl_destroy(nt->wl); nt->wl = NULL; }
			continue;
		}
		if (!nt->wl) {
			nt->wl = pmwl_layer("pomelo-notify", 3, nat_out, PMWL_ANCHOR_TOP | (pm_is_rtl() ? PMWL_ANCHOR_LEFT : PMWL_ANCHOR_RIGHT), W, nt->h, y, pm_is_rtl() ? 0 : 12, 0, pm_is_rtl() ? 12 : 0, -1, 0);
			draw_note(nt);
		} else {
			pmwl_layer_margin(nt->wl, y, pm_is_rtl() ? 0 : 12, 0, pm_is_rtl() ? 12 : 0);
		}
		y += nt->h + 10;
	}
}

/* 從右上角往下排 */
static void layout(void)
{
	if (native) { layout_native(); return; }
	Rect m = mons[pmon];
	int y = m.y + bar_gap;
	for (int i = nnotes - 1; i >= 0; i--) {   /* 新的在上面 */
		Note *nt = &notes[i];
		if (!nt->win) continue;
		if (y + nt->h > m.y + m.h - 20) { XUnmapWindow(dpy, nt->win); continue; }
		XMoveWindow(dpy, nt->win, pm_is_rtl() ? m.x + 12 : m.x + m.w - W - 12, y);
		XMapRaised(dpy, nt->win);
		y += nt->h + 10;
	}
}

static void show(Note *nt)
{
	measure(nt);
	if (native) {
		if (nt->wl) pmwl_layer_resize(nt->wl, W, nt->h);
		nt->shown = 1;
		if (nt->expire > 0) nt->expire = pm_now_ms() + nt->expire;
		layout();
		if (nt->wl) draw_note(nt);
		return;
	}
	if (!nt->win) {
		XSetWindowAttributes wa = { .override_redirect = True, .background_pixel = pm_dark ? 0x2c2c2e : 0xf6f6f8,
		                            .event_mask = ExposureMask | ButtonPressMask };
		nt->win = pm_round_window(0, 0, W, nt->h, CWOverrideRedirect | CWBackPixel | CWEventMask, &wa);
		XStoreName(dpy, nt->win, "pomelo-notify");
	} else {
		XResizeWindow(dpy, nt->win, W, nt->h);
	}
	pm_shape_round(nt->win, W, nt->h, 14, 14);
	nt->shown = 1;
	if (nt->expire > 0) nt->expire = pm_now_ms() + nt->expire;   /* 從真正顯示時開始計時 */
	layout();
	draw_note(nt);
}

/* ------------------------------------------------------------------ */
/* D-Bus                                                               */
/* ------------------------------------------------------------------ */

static void emit_closed(unsigned id, unsigned reason)
{
	DBusMessage *s = dbus_message_new_signal(PATH, IFACE, "NotificationClosed");
	dbus_message_append_args(s, DBUS_TYPE_UINT32, &id, DBUS_TYPE_UINT32, &reason, DBUS_TYPE_INVALID);
	dbus_connection_send(bus, s, NULL);
	dbus_message_unref(s);
}

static void emit_action(unsigned id, const char *key)
{
	DBusMessage *s = dbus_message_new_signal(PATH, IFACE, "ActionInvoked");
	dbus_message_append_args(s, DBUS_TYPE_UINT32, &id, DBUS_TYPE_STRING, &key, DBUS_TYPE_INVALID);
	dbus_connection_send(bus, s, NULL);
	dbus_message_unref(s);
}

/* reason：1 逾時、2 使用者關閉、3 程式要求關閉 */
static void close_note(int i, unsigned reason)
{
	Note *nt = &notes[i];
	unsigned id = nt->id;
	if (nt->win) pm_destroy_window(nt->win);
	if (nt->wl) pmwl_destroy(nt->wl);
	if (nt->img) cairo_surface_destroy(nt->img);
	memmove(&notes[i], &notes[i + 1], (nnotes - i - 1) * sizeof *notes);
	nnotes--;
	layout();
	emit_closed(id, reason);
}

static cairo_surface_t *load_icon(const char *icon)
{
	if (!icon[0]) return NULL;
	const char *path = !strncmp(icon, "file://", 7) ? icon + 7 : icon;
	if (path[0] == '/') return pm_image_load_fit(path, 40, 40, 0);
	return pm_icon_load(icon, 40);
}

/* 記下發過通知的程式名稱（~/.config/pomelo/notify-apps），系統設定的「通知」頁會列出來 */
static void remember_app(const char *app)
{
	if (!app || !*app || strchr(app, '\n') || strlen(app) > 80) return;
	static char seen[64][96];
	static int nseen;
	for (int i = 0; i < nseen; i++) if (!strcmp(seen[i], app)) return;
	if (nseen < (int)LEN(seen)) snprintf(seen[nseen++], sizeof seen[0], "%s", app);
	const char *c = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
	char p[PATH_MAX], line[128];
	if (c && *c) snprintf(p, sizeof p, "%s/pomelo/notify-apps", c);
	else snprintf(p, sizeof p, "%s/.config/pomelo/notify-apps", h ? h : "/tmp");
	FILE *f = fopen(p, "r");
	int found = 0;
	while (f && !found && fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = 0;
		found = !strcmp(line, app);
	}
	if (f) fclose(f);
	if (found) return;
	f = fopen(p, "a");
	if (f) { fprintf(f, "%s\n", app); fclose(f); }
}

/* notify.muted：用逗號分隔的程式名稱，這些程式的通知不顯示 */
static int app_muted(const char *app)
{
	const char *m = pm_conf_get("notify.muted", "");
	size_t n = strlen(app);
	if (!n) return 0;
	for (const char *p = m; (p = strstr(p, app)); p += n)
		if ((p == m || p[-1] == ',') && (p[n] == ',' || !p[n])) return 1;
	return 0;
}

static unsigned notify(DBusMessage *msg)
{
	DBusMessageIter it, arr;
	const char *app = "", *icon = "", *summary = "", *body = "";
	dbus_uint32_t replaces = 0;
	dbus_int32_t timeout = -1;
	int has_default = 0, urgency = 1;
	char image_path[512] = "";
	dbus_message_iter_init(msg, &it);
	if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) dbus_message_iter_get_basic(&it, &app);
	dbus_message_iter_next(&it);
	if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_UINT32) dbus_message_iter_get_basic(&it, &replaces);
	dbus_message_iter_next(&it);
	if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) dbus_message_iter_get_basic(&it, &icon);
	dbus_message_iter_next(&it);
	if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) dbus_message_iter_get_basic(&it, &summary);
	dbus_message_iter_next(&it);
	if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) dbus_message_iter_get_basic(&it, &body);
	dbus_message_iter_next(&it);
	/* actions：成對的 [key, 標籤]，我們只支援 "default"（點通知本身） */
	if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
		dbus_message_iter_recurse(&it, &arr);
		int k = 0;
		while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRING) {
			const char *s;
			dbus_message_iter_get_basic(&arr, &s);
			if (k % 2 == 0 && !strcmp(s, "default")) has_default = 1;
			k++;
			dbus_message_iter_next(&arr);
		}
	}
	dbus_message_iter_next(&it);
	/* hints：只看 urgency 和 image-path */
	if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
		dbus_message_iter_recurse(&it, &arr);
		while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
			DBusMessageIter ent, var;
			const char *key;
			dbus_message_iter_recurse(&arr, &ent);
			dbus_message_iter_get_basic(&ent, &key);
			dbus_message_iter_next(&ent);
			dbus_message_iter_recurse(&ent, &var);
			if (!strcmp(key, "urgency") && dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_BYTE) {
				unsigned char u;
				dbus_message_iter_get_basic(&var, &u);
				urgency = u;
			} else if ((!strcmp(key, "image-path") || !strcmp(key, "image_path")) &&
			           dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING) {
				const char *s;
				dbus_message_iter_get_basic(&var, &s);
				snprintf(image_path, sizeof image_path, "%s", s);
			}
			dbus_message_iter_next(&arr);
		}
	}
	dbus_message_iter_next(&it);
	if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_INT32) dbus_message_iter_get_basic(&it, &timeout);

	Note *nt = NULL;
	for (int i = 0; i < nnotes && replaces; i++) if (notes[i].id == replaces) nt = &notes[i];
	if (!nt) {
		if (nnotes == MAXN) close_note(0, 2);
		nt = &notes[nnotes++];
		memset(nt, 0, sizeof *nt);
		nt->id = next_id++;
		if (!next_id) next_id = 1;
	} else if (nt->img) {
		cairo_surface_destroy(nt->img);
		nt->img = NULL;
	}
	snprintf(nt->app, sizeof nt->app, "%s", app);
	strip_markup(summary, nt->summary, sizeof nt->summary);
	strip_markup(body, nt->body, sizeof nt->body);
	snprintf(nt->icon, sizeof nt->icon, "%s", image_path[0] ? image_path : icon);
	nt->urgency = urgency;
	nt->has_default = has_default;
	/* -1 = 使用設定的秒數（預設 6 秒）；緊急通知不自動消失 */
	nt->expire = urgency == 2 ? 0 : timeout < 0 ? 1000L * MAX(2, pm_conf_int("notify.seconds", 6)) : timeout;
	nt->img = load_icon(nt->icon);
	nt->shown = 0;
	remember_app(app);
	int dnd = pm_conf_int("notify.dnd", 0);
	if (app_muted(app) && urgency != 2) {   /* 使用者關掉了這個程式的通知 */
		unsigned id = nt->id;
		close_note((int)(nt - notes), 2);
		return id;
	}
	if (!locked() && (!dnd || urgency == 2)) show(nt);
	return nt->id;
}

static const char *introspect_xml =
	"<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "
	"\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
	"<node><interface name=\"org.freedesktop.Notifications\">"
	"<method name=\"Notify\"><arg type=\"s\" direction=\"in\"/><arg type=\"u\" direction=\"in\"/>"
	"<arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>"
	"<arg type=\"as\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/>"
	"<arg type=\"u\" direction=\"out\"/></method>"
	"<method name=\"CloseNotification\"><arg type=\"u\" direction=\"in\"/></method>"
	"<method name=\"GetCapabilities\"><arg type=\"as\" direction=\"out\"/></method>"
	"<method name=\"GetServerInformation\"><arg type=\"s\" direction=\"out\"/><arg type=\"s\" direction=\"out\"/>"
	"<arg type=\"s\" direction=\"out\"/><arg type=\"s\" direction=\"out\"/></method>"
	"<signal name=\"NotificationClosed\"><arg type=\"u\"/><arg type=\"u\"/></signal>"
	"<signal name=\"ActionInvoked\"><arg type=\"u\"/><arg type=\"s\"/></signal>"
	"</interface></node>";

static void handle_dbus(DBusMessage *msg)
{
	if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_CALL) return;
	DBusMessage *r = NULL;
	if (dbus_message_is_method_call(msg, IFACE, "Notify")) {
		dbus_uint32_t id = notify(msg);
		r = dbus_message_new_method_return(msg);
		dbus_message_append_args(r, DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID);
	} else if (dbus_message_is_method_call(msg, IFACE, "CloseNotification")) {
		dbus_uint32_t id = 0;
		dbus_message_get_args(msg, NULL, DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID);
		for (int i = 0; i < nnotes; i++) if (notes[i].id == id) { close_note(i, 3); break; }
		r = dbus_message_new_method_return(msg);
	} else if (dbus_message_is_method_call(msg, IFACE, "GetCapabilities")) {
		const char *caps[] = { "body", "actions", "icon-static" };
		const char **pc = caps;
		r = dbus_message_new_method_return(msg);
		dbus_message_append_args(r, DBUS_TYPE_ARRAY, DBUS_TYPE_STRING, &pc, (int)LEN(caps), DBUS_TYPE_INVALID);
	} else if (dbus_message_is_method_call(msg, IFACE, "GetServerInformation")) {
		const char *name = "Pomelo", *vendor = "Pomelo", *ver = POMELO_VERSION, *spec = "1.2";
		r = dbus_message_new_method_return(msg);
		dbus_message_append_args(r, DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING, &vendor,
		                         DBUS_TYPE_STRING, &ver, DBUS_TYPE_STRING, &spec, DBUS_TYPE_INVALID);
	} else if (dbus_message_is_method_call(msg, "org.freedesktop.DBus.Introspectable", "Introspect")) {
		r = dbus_message_new_method_return(msg);
		dbus_message_append_args(r, DBUS_TYPE_STRING, &introspect_xml, DBUS_TYPE_INVALID);
	} else {
		r = dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_METHOD, _("不支援的方法"));
	}
	dbus_connection_send(bus, r, NULL);
	dbus_message_unref(r);
}

int main(int argc, char *argv[])
{
	(void)argv;
	if (argc > 1) { puts(_("用法：pomelo-notify    （由 pomelo-session 啟動的通知服務）")); return 0; }
	setlocale(LC_ALL, "");
	/* Wayland 工作階段：通知直接是 layer-shell 的視窗。X 連線（有的話）只用來看鎖定狀態與主要顯示器 */
	native = pmwl_has_layer();
	if (!(dpy = XOpenDisplay(NULL)) && !native) { fputs(_("pomelo-notify: 無法開啟 X display\n"), stderr); return 2; }
	if (dpy) XSetErrorHandler(xerror);
	pm_conf_load();
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), 13, pm_conf_int("appearance.dark", 0),
	        pm_conf_get("appearance.icon_theme", "Yaru"));
	pm_set_theme(pm_dark, pm_conf_color("appearance.accent", 0));
	if (dpy) {
		pm_update_monitors();
		a_locked = XInternAtom(dpy, "_POMELO_LOCKED", False);
		if (!native) pm_conf_watch(dpy);   /* 原生時設定改了由 pmwl_next 的 PMW_CONF 通知 */
	}
	if (native) {
		Rect outs[8];
		int n = pmwl_outputs(outs, 8);
		nat_out = dpy ? pmwl_output_at(mons[pmon].x + mons[pmon].w / 2, mons[pmon].y + mons[pmon].h / 2, &nat_m) : -1;
		if (nat_out < 0 && n > 0) { nat_out = 0; nat_m = outs[0]; }
	}

	DBusError err;
	dbus_error_init(&err);
	bus = dbus_bus_get(DBUS_BUS_SESSION, &err);
	if (!bus) { fprintf(stderr, _("pomelo-notify: 連不上 D-Bus：%s\n"), err.message); return 1; }
	int r = dbus_bus_request_name(bus, "org.freedesktop.Notifications", DBUS_NAME_FLAG_DO_NOT_QUEUE, &err);
	if (r != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) {
		fputs(_("pomelo-notify: 已經有其他通知服務在執行\n"), stderr);
		return 0;
	}
	int xfd = dpy ? ConnectionNumber(dpy) : -1, dfd = -1;
	dbus_connection_get_unix_fd(bus, &dfd);
	if (native) pmwl_watch_fd(dfd);

	for (long wait = -1;;) {
		/* 原生：Wayland 的事件（重畫、點一下、設定改了）；D-Bus 有東西時回傳 PMW_FD */
		PmwEvent ev;
		for (int first = 1; native && pmwl_next(&ev, first ? wait : 0); first = 0) {   /* 先把手上的事件處理完 */
			if (ev.type == PMW_FD) break;   /* D-Bus 有東西：先去讀（不讀掉的話 fd 一直可讀，會在這裡空轉） */
			if (ev.type == PMW_CONF) {
				pm_set_theme(pm_conf_int("appearance.dark", 0), pm_conf_color("appearance.accent", 0));
				for (int i = 0; i < nnotes; i++) if (notes[i].wl) draw_note(&notes[i]);
				continue;
			}
			for (int i = 0; i < nnotes; i++) {
				if (!notes[i].wl || notes[i].wl != ev.win) continue;
				if (ev.type == PMW_EXPOSE) draw_note(&notes[i]);
				else if (ev.type == PMW_CLOSE) { pmwl_destroy(notes[i].wl); notes[i].wl = NULL; }   /* 螢幕拔掉了 */
				else if (ev.type == PMW_DOWN) {
					if (ev.button == 3 || close_hit(ev.x, ev.y)) { close_note(i, 2); break; }   /* 右鍵或 × 只關閉 */
					if (notes[i].has_default) emit_action(notes[i].id, "default");
					close_note(i, 2);
				}
				break;
			}
		}
		while (dpy && !native && XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			if (ev.type == Expose && !ev.xexpose.count) {
				for (int i = 0; i < nnotes; i++) if (notes[i].win == ev.xexpose.window) draw_note(&notes[i]);
			} else if (ev.type == ButtonPress) {
				for (int i = 0; i < nnotes; i++)
					if (notes[i].win == ev.xbutton.window) {
						if (ev.xbutton.button == 3 || close_hit(ev.xbutton.x, ev.xbutton.y)) { close_note(i, 2); break; }
						if (notes[i].has_default) emit_action(notes[i].id, "default");
						close_note(i, 2);
						break;
					}
			} else if (ev.type == PropertyNotify && pm_conf_changed(dpy, &ev)) {
				pm_set_theme(pm_conf_int("appearance.dark", 0), pm_conf_color("appearance.accent", 0));
				for (int i = 0; i < nnotes; i++) if (notes[i].win) draw_note(&notes[i]);
			}
		}
		/* 收 D-Bus 訊息 */
		dbus_connection_read_write(bus, 0);
		DBusMessage *msg;
		while ((msg = dbus_connection_pop_message(bus))) {
			handle_dbus(msg);
			dbus_message_unref(msg);
		}
		dbus_connection_flush(bus);
		if (!dbus_connection_get_is_connected(bus)) return 0;

		/* 逾時的通知、解鎖後補顯示 */
		long now = pm_now_ms();
		wait = -1;
		int lk = -1;
		for (int i = 0; i < nnotes; i++) {
			if (!notes[i].shown) {
				if (lk < 0) lk = locked();
				if (!lk && (!pm_conf_int("notify.dnd", 0) || notes[i].urgency == 2)) show(&notes[i]);
				else wait = wait < 0 ? 1000 : MIN(wait, 1000);
				continue;
			}
			if (notes[i].expire > 0 && now >= notes[i].expire) { close_note(i, 1); i--; continue; }
			if (notes[i].expire > 0) wait = wait < 0 ? notes[i].expire - now : MIN(wait, notes[i].expire - now);
		}
		if (native) continue;   /* 原生：在迴圈開頭的 pmwl_next 等（D-Bus 也一起等） */
		XFlush(dpy);
		fd_set fds;
		FD_ZERO(&fds);
		FD_SET(xfd, &fds);
		if (dfd >= 0) FD_SET(dfd, &fds);
		struct timeval tv = { wait / 1000, (wait % 1000) * 1000 };
		select(MAX(xfd, dfd) + 1, &fds, NULL, NULL, wait >= 0 ? &tv : NULL);
	}
}
