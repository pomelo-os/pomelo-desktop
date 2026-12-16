/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-polkit — Pomelo 密碼認證視窗（polkit authentication agent）
 *
 * 程式需要管理員權限時（pkexec、安裝軟體、改時區、掛載系統磁碟…），polkit 會請這個程式
 * 跳出視窗輸入密碼。由 pomelo-session 在背景啟動。
 *
 * 只用 libpolkit-agent-1（相依 glib）＋ Xlib／cairo，不需要 GTK 或 GNOME 的套件，
 * 用來取代 policykit-1-gnome。
 *
 * Wayland 工作階段（pomelo-compositor）：原生視窗（layer-shell 的 overlay 層、獨佔鍵盤——輸入密碼時別的程式收不到按鍵，
 * 也不會被別的視窗蓋住；密碼欄只畫圓點；不啟用輸入法，按鍵直接進來）。X11 工作階段或 POMELO_BACKEND=x11 照舊走 X。
 * --demo／--demo-nonadmin：測試用，不連 polkit、不取得任何權限，只顯示視窗（密碼 demo 算成功，其他算錯），結束時印結果。
 */
#define _GNU_SOURCE
#define POLKIT_AGENT_I_KNOW_API_IS_SUBJECT_TO_CHANGE
#include <pomelo.h>
#include <pomelo-wl.h>
#include <polkitagent/polkitagent.h>
#include <glib-unix.h>
#include <pwd.h>
#include <X11/Xatom.h>

#define W 440

/* ------------------------------------------------------------------ */
/* 目前這一次認證（polkit 一次只會問一個）                               */
/* ------------------------------------------------------------------ */

static struct {
	GTask *task;
	GCancellable *cancellable;
	gulong cancel_id;
	char *cookie, *message, *action;
	GList *identities;           /* PolkitIdentity */
	int nident, ident;           /* 目前用哪個身分 */
	int self_in;                 /* 登入的帳號自己在可驗證的身分裡（是管理員） */
	PolkitAgentSession *session;
	int waiting_prompt;          /* polkit 已經在等密碼了 */
	int submitted;               /* 使用者按了驗證，正在檢查 */
	char password[256];
	size_t plen;
	char error[256];
} A;

static Window win;
static PmWl *wl;               /* 原生 Wayland 的視窗（win 在 X 後端用） */
static int native, demo;
static GMainLoop *loop;
static int win_h = 250;
static Atom a_delete;
static double btn_x[2], btn_y, btn_w[2], btn_h = 30, who_y;

static void start_session(void);
static void wl_kick(void);
static void draw(void);
static void close_dialog(void);

static uid_t identity_uid(PolkitIdentity *id)
{
	return POLKIT_IS_UNIX_USER(id) ? (uid_t)polkit_unix_user_get_uid(POLKIT_UNIX_USER(id)) : (uid_t)-1;
}

static void identity_name(PolkitIdentity *id, char *out, size_t n)
{
	if (POLKIT_IS_UNIX_USER(id)) {
		struct passwd *pw = getpwuid(polkit_unix_user_get_uid(POLKIT_UNIX_USER(id)));
		if (pw) {
			char full[128] = "";
			if (pw->pw_gecos) { snprintf(full, sizeof full, "%s", pw->pw_gecos); full[strcspn(full, ",")] = 0; }
			if (full[0] && strcmp(full, pw->pw_name)) snprintf(out, n, "%s（%s）", full, pw->pw_name);
			else snprintf(out, n, "%s", pw->pw_name);
			return;
		}
	}
	char *s = polkit_identity_to_string(id);
	snprintf(out, n, "%s", s ? s : "?");
	g_free(s);
}

static void wipe_password(void)
{
	explicit_bzero(A.password, sizeof A.password);
	A.plen = 0;
}

/* 結束這次認證：ok = 1 成功、0 取消 */
static void finish(int ok)
{
	if (A.session) {
		if (!ok) polkit_agent_session_cancel(A.session);
		g_object_unref(A.session);
		A.session = NULL;
	}
	wipe_password();
	close_dialog();
	GTask *t = A.task;
	if (A.cancellable && A.cancel_id) g_cancellable_disconnect(A.cancellable, A.cancel_id);
	g_list_free_full(A.identities, g_object_unref);
	g_free(A.cookie);
	g_free(A.message);
	g_free(A.action);
	memset(&A, 0, sizeof A);
	if (demo) { printf("demo: %s\n", ok ? "authenticated" : "cancelled"); fflush(stdout); if (loop) g_main_loop_quit(loop); }
	if (t) {
		if (ok) g_task_return_boolean(t, TRUE);
		else g_task_return_new_error(t, POLKIT_ERROR, POLKIT_ERROR_CANCELLED, "%s", _("已取消"));
		g_object_unref(t);
	}
}

/* ---------------- polkit 認證流程 ---------------- */

static void on_request(PolkitAgentSession *s, const char *prompt, gboolean echo_on, gpointer data)
{
	(void)s; (void)prompt; (void)echo_on; (void)data;
	A.waiting_prompt = 1;
	if (A.submitted) {   /* 使用者已經先按了驗證 */
		polkit_agent_session_response(A.session, A.password);
		A.waiting_prompt = 0;
	}
}

static void on_show_error(PolkitAgentSession *s, const char *text, gpointer data)
{
	(void)s; (void)data;
	snprintf(A.error, sizeof A.error, "%s", text);
	draw();
}

static void on_show_info(PolkitAgentSession *s, const char *text, gpointer data)
{
	(void)s; (void)text; (void)data;
}

static void on_completed(PolkitAgentSession *s, gboolean gained, gpointer data)
{
	(void)s; (void)data;
	if (gained) { finish(1); return; }
	/* 密碼錯誤：留著視窗再試一次 */
	g_object_unref(A.session);
	A.session = NULL;
	A.submitted = 0;
	wipe_password();
	if (!A.error[0]) snprintf(A.error, sizeof A.error, "%s", _("密碼不正確，請再試一次。"));
	start_session();
	draw();
}

static void start_session(void)
{
	if (demo) { A.waiting_prompt = 1; return; }   /* 假的後端：不連 polkit */
	PolkitIdentity *id = g_list_nth_data(A.identities, A.ident);
	A.session = polkit_agent_session_new(id, A.cookie);
	g_signal_connect(A.session, "request", G_CALLBACK(on_request), NULL);
	g_signal_connect(A.session, "show-error", G_CALLBACK(on_show_error), NULL);
	g_signal_connect(A.session, "show-info", G_CALLBACK(on_show_info), NULL);
	g_signal_connect(A.session, "completed", G_CALLBACK(on_completed), NULL);
	A.waiting_prompt = 0;
	polkit_agent_session_initiate(A.session);
}

static void submit(void)
{
	if (A.submitted || (!A.session && !demo)) return;
	A.error[0] = 0;
	A.submitted = 1;
	if (demo) {   /* 密碼 demo 成功，其他都算錯（模擬 polkit 的回應） */
		if (!strcmp(A.password, "demo")) { finish(1); return; }
		A.submitted = 0;
		wipe_password();
		snprintf(A.error, sizeof A.error, "%s", _("密碼不正確，請再試一次。"));
		draw();
		return;
	}
	if (A.waiting_prompt) {
		polkit_agent_session_response(A.session, A.password);
		A.waiting_prompt = 0;
	}
	draw();
}

static void switch_identity(void)
{
	if (A.nident < 2 || A.submitted) return;
	A.ident = (A.ident + 1) % A.nident;
	if (A.session) { polkit_agent_session_cancel(A.session); g_object_unref(A.session); A.session = NULL; }
	wipe_password();
	A.error[0] = 0;
	start_session();
	draw();
}

/* ------------------------------------------------------------------ */
/* 視窗                                                                */
/* ------------------------------------------------------------------ */

static double wrap(cairo_t *cr, const char *text, double x, double y, double maxw, int draw_it)
{
	char line[512];
	const char *p = text;
	while (*p) {
		size_t l = strcspn(p, "\n"), cut = 0, k = 0;
		while (k < l) {
			size_t c = 1;
			while (k + c < l && ((unsigned char)p[k + c] & 0xc0) == 0x80) c++;
			snprintf(line, sizeof line, "%.*s", (int)(k + c), p);
			if (k && pm_textw(cr, line) > maxw) break;
			k += c;
			cut = k;
		}
		if (!cut) cut = l;
		/* 英文盡量在空白斷行 */
		if (cut < l) {
			size_t sp = cut;
			while (sp > 0 && p[sp] != ' ') sp--;
			if (sp > cut / 2) cut = sp + 1;
		}
		snprintf(line, sizeof line, "%.*s", (int)cut, p);
		if (draw_it) pm_text(cr, x, y + 9, line);
		y += 19;
		p += cut;
		if (*p == '\n') p++;
	}
	return y;
}

/* 畫整個對話框（X 與原生共用），回傳需要的高度 */
static int paint_dialog(cairo_t *cr)
{
	pm_rgb(cr, T->menu);
	cairo_paint(cr);

	/* 鎖頭圖示 */
	double ix = 24, iy = 24;
	pm_rrect(cr, ix, iy, 44, 44, 10, 10);
	pm_rgb(cr, T->sel);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_set_line_width(cr, 3);
	cairo_arc(cr, ix + 22, iy + 19, 7, M_PI, 2 * M_PI);
	cairo_line_to(cr, ix + 29, iy + 22);
	cairo_move_to(cr, ix + 15, iy + 22);
	cairo_line_to(cr, ix + 15, iy + 19);
	cairo_stroke(cr);
	pm_rrect(cr, ix + 11, iy + 21, 22, 15, 3, 3);
	cairo_fill(cr);

	double tx = 84, tw = W - tx - 24, y = 26;
	pm_font(cr, 15, 1);
	pm_rgb(cr, T->menu_text);
	pm_text(cr, tx, y + 9, _("需要驗證"));
	y += 26;
	pm_font(cr, 12.5, 0);
	pm_rgb(cr, T->dim);
	y = wrap(cr, A.message ? A.message : "", tx, y, tw, 1);
	y += 8;

	/* 以哪個使用者驗證；有好幾個可選時點一下切換 */
	char who[200], line[300];
	identity_name(g_list_nth_data(A.identities, A.ident), who, sizeof who);
	snprintf(line, sizeof line, A.self_in ? _("以 %s 的身分驗證") : _("以管理員 %s 的身分驗證"), who);
	pm_rgb(cr, T->menu_text);
	pm_text(cr, tx, y + 9, line);
	who_y = y;
	if (A.nident > 1) {
		double lw = pm_textw(cr, line);
		pm_rgb(cr, T->sel);
		pm_text(cr, tx + lw + 10, y + 9, _("切換"));
	}
	y += 28;
	if (!A.self_in) {
		/* 登入的帳號不是管理員，polkit 只肯讓管理員驗證：說清楚為什麼不是自己的帳號、要輸入誰的密碼 */
		char me[100] = "";
		struct passwd *pw = getpwuid(getuid());
		if (pw) snprintf(me, sizeof me, "%s", pw->pw_name);
		char note[400];
		snprintf(note, sizeof note, _("你目前登入的帳號（%s）沒有 sudo 管理員權限。請輸入有 sudo 權限的管理員帳號的密碼；如果有好幾個管理員，按「切換」選你要用的。"), me);
		pm_font(cr, 12, 0);
		pm_rgb(cr, T->dim);
		y = wrap(cr, note, tx, y - 4, tw, 1) + 10;
	}

	/* 密碼欄 */
	pm_rrect(cr, tx, y, tw, 32, 7, 7);
	pm_rgb(cr, pm_dark ? 0x1c1c1e : 0xffffff);
	cairo_fill_preserve(cr);
	pm_rgb(cr, T->sel);
	cairo_set_line_width(cr, 2);
	cairo_stroke(cr);
	if (!A.plen) {
		pm_font(cr, 12.5, 0);
		pm_rgb(cr, T->dim);
		pm_text(cr, tx + 12, y + 16, _("密碼"));
	}
	pm_rgb(cr, T->menu_text);
	size_t dots = MIN(A.plen, (size_t)((tw - 30) / 12));
	for (size_t i = 0; i < dots; i++) {
		cairo_arc(cr, tx + 16 + i * 12, y + 16, 3.6, 0, 2 * M_PI);
		cairo_fill(cr);
	}
	if (!A.submitted) {
		cairo_rectangle(cr, tx + (A.plen ? 12 + dots * 12 : 10), y + 8, 1.6, 16);
		pm_rgb(cr, T->sel);
		cairo_fill(cr);
	}
	y += 40;
	if (A.error[0]) {
		pm_font(cr, 12, 0);
		pm_rgb(cr, 0xff3b30);
		y = wrap(cr, A.error, tx, y, tw, 1);
	} else if (A.submitted) {
		pm_font(cr, 12, 0);
		pm_rgb(cr, T->dim);
		pm_text(cr, tx, y + 9, _("正在驗證…"));
		y += 19;
	}
	y += 10;

	/* 按鈕：取消、驗證 */
	pm_font(cr, 13, 0);
	const char *labels[2] = { _("取消"), _("驗證") };
	double bx = W - 24;
	for (int i = 1; i >= 0; i--) {
		btn_w[i] = MAX(80, pm_textw(cr, labels[i]) + 32);
		bx -= btn_w[i];
		btn_x[i] = bx;
		bx -= 10;
	}
	btn_y = y;
	for (int i = 0; i < 2; i++) {
		pm_rrect(cr, btn_x[i], btn_y, btn_w[i], btn_h, 7, 7);
		if (i == 1) pm_rgb(cr, A.submitted ? T->dim : T->sel);
		else pm_rgb(cr, pm_dark ? 0x48484a : 0xe5e5ea);
		cairo_fill(cr);
		pm_rgb(cr, i == 1 ? 0xffffff : T->menu_text);
		pm_text(cr, btn_x[i] + (btn_w[i] - pm_textw(cr, labels[i])) / 2, btn_y + btn_h / 2, labels[i]);
	}
	return (int)(btn_y + btn_h + 20);
}

static void draw(void)
{
	if (native) {
		if (!wl) return;
		cairo_t *cr = pmwl_begin(wl, NULL, NULL);
		cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
		cairo_paint(cr);
		cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
		cairo_save(cr);
		pm_rrect(cr, 0, 0, W, win_h, 12, 12);
		cairo_clip(cr);
		int need_h = paint_dialog(cr);
		cairo_restore(cr);
		pm_rrect(cr, 0.5, 0.5, W - 1, win_h - 1, 12, 12);
		pm_rgba(cr, 0x000000, 0.35);
		cairo_set_line_width(cr, 1);
		cairo_stroke(cr);
		pmwl_end(wl, cr);
		if (need_h != win_h) {   /* 訊息長度不同，視窗高度跟著調整 */
			win_h = need_h;
			pmwl_layer_resize(wl, W, win_h);
			draw();
		}
		return;
	}
	if (!win) return;
	Paint p;
	cairo_t *cr = pm_paint_begin(&p, win, W, win_h);
	int need_h = paint_dialog(cr);
	pm_paint_end(&p, cr, 0, 0);
	if (need_h != win_h) {   /* 訊息長度不同，視窗高度跟著調整 */
		win_h = need_h;
		XResizeWindow(dpy, win, W, win_h);
		draw();
	}
	XFlush(dpy);
}

static void open_dialog(void)
{
	if (native) {   /* overlay 層、獨佔鍵盤、螢幕上方置中 */
		wl = pmwl_layer("pomelo-polkit", 3, -1, PMWL_ANCHOR_TOP, W, win_h, 160, 0, 0, 0, -1, 1);
		if (!wl) { fprintf(stderr, "pomelo-polkit: %s\n", _("無法開啟 Wayland 視窗")); return; }
		wl_kick();
		draw();
		return;
	}
	pm_update_monitors();   /* 螢幕可能插拔過 */
	Rect M = mons[pm_pointer_mon()];
	XSetWindowAttributes wa = { .background_pixel = T->menu,
	                            .event_mask = ExposureMask | KeyPressMask | ButtonPressMask | StructureNotifyMask };
	win = XCreateWindow(dpy, pm_root, M.x + (M.w - W) / 2, M.y + M.h / 4, W, win_h, 0, CopyFromParent, InputOutput,
	                    CopyFromParent, CWBackPixel | CWEventMask, &wa);
	XClassHint ch = { "pomelo-polkit", "Pomelo-polkit" };
	XSizeHints *sz = XAllocSizeHints();
	sz->flags = PPosition;
	XWMHints wm = { .flags = InputHint, .input = True };
	XSetWMProperties(dpy, win, NULL, NULL, NULL, 0, sz, &wm, &ch);
	XFree(sz);
	const char *title = _("需要驗證");
	XStoreName(dpy, win, title);
	XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_NAME", False), XInternAtom(dpy, "UTF8_STRING", False), 8,
	                PropModeReplace, (const unsigned char *)title, strlen(title));
	Atom type = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DIALOG", False);
	XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False), XA_ATOM, 32, PropModeReplace,
	                (unsigned char *)&type, 1);
	Atom above = XInternAtom(dpy, "_NET_WM_STATE_ABOVE", False);
	XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_STATE", False), XA_ATOM, 32, PropModeReplace,
	                (unsigned char *)&above, 1);
	a_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
	XSetWMProtocols(dpy, win, &a_delete, 1);
	XMapRaised(dpy, win);
	XSync(dpy, False);
	/* 抓住鍵盤：輸入密碼時其他程式收不到按鍵 */
	for (int i = 0; i < 100; i++) {
		if (XGrabKeyboard(dpy, win, True, GrabModeAsync, GrabModeAsync, CurrentTime) == GrabSuccess) break;
		usleep(5000);
	}
	XSetInputFocus(dpy, win, RevertToPointerRoot, CurrentTime);
	draw();
}

static void close_dialog(void)
{
	if (native) { if (wl) { pmwl_destroy(wl); wl = NULL; } return; }
	if (!win) return;
	XUngrabKeyboard(dpy, CurrentTime);
	XDestroyWindow(dpy, win);
	win = None;
	XFlush(dpy);
}

static void key(XKeyEvent *e)
{
	char buf[32];
	KeySym ks;
	int n = XLookupString(e, buf, sizeof buf - 1, &ks, NULL);
	if (ks == XK_Escape) { finish(0); return; }
	if (A.submitted) return;
	if (ks == XK_Return || ks == XK_KP_Enter) { if (A.plen) submit(); return; }
	if (ks == XK_BackSpace) {
		if (e->state & ControlMask) wipe_password();
		else if (A.plen) A.password[--A.plen] = 0;
	} else if ((e->state & ControlMask) && ks == XK_u) {
		wipe_password();
	} else if (n > 0 && (unsigned char)buf[0] >= 32 && buf[0] != 127 && A.plen + n < sizeof A.password - 1) {
		memcpy(A.password + A.plen, buf, n);
		A.plen += n;
		A.password[A.plen] = 0;
	}
	A.error[0] = 0;
	draw();
}

/* 原生：PMW_KEY 的 key／state／text（密碼欄不經輸入法） */
static void key_wl(const PmwEvent *e)
{
	KeySym ks = e->key;
	if (ks == XK_Escape) { finish(0); return; }
	if (A.submitted) return;
	if (ks == XK_Return || ks == XK_KP_Enter) { if (A.plen) submit(); return; }
	if (ks == XK_BackSpace) {
		if (e->state & ControlMask) wipe_password();
		else while (A.plen && ((unsigned char)A.password[A.plen - 1] & 0xc0) == 0x80) A.password[--A.plen] = 0;   /* 先去掉 UTF-8 的後續位元組 */
		if (A.plen && !(e->state & ControlMask)) A.password[--A.plen] = 0;
	} else if ((e->state & ControlMask) && ks == XK_u) {
		wipe_password();
	} else if (e->textlen > 0 && !(e->state & ControlMask) && (unsigned char)e->text[0] >= 32 && e->text[0] != 127 &&
	           A.plen + (size_t)e->textlen < sizeof A.password - 1) {
		memcpy(A.password + A.plen, e->text, (size_t)e->textlen);
		A.plen += (size_t)e->textlen;
		A.password[A.plen] = 0;
	}
	A.error[0] = 0;
	draw();
}

static void click(int x, int y)
{
	for (int i = 0; i < 2; i++)
		if (x >= btn_x[i] && x < btn_x[i] + btn_w[i] && y >= btn_y && y < btn_y + btn_h) {
			if (i == 0) finish(0);
			else if (A.plen) submit();
			return;
		}
	if (A.nident > 1 && y >= who_y && y < who_y + 20) switch_identity();
}

static gboolean x_events(gint fd, GIOCondition cond, gpointer data);
static gboolean x_poll(gpointer data) { return x_events(-1, 0, data); }
static guint wl_src;

/* 原生 Wayland：沒有 fd 可以交給 glib，用計時器取事件（有對話框時 20 毫秒，平常 250 毫秒） */
static gboolean wl_poll(gpointer data)
{
	PmwEvent ev;
	while (pmwl_next(&ev, 0)) {
		if (!wl || ev.win != wl) continue;
		switch (ev.type) {
		case PMW_EXPOSE: case PMW_SIZE: draw(); break;
		case PMW_KEY: key_wl(&ev); break;
		case PMW_DOWN: if (ev.button == 1) click(ev.x, ev.y); break;
		case PMW_CLOSE: finish(0); break;
		}
		if (!wl) break;
	}
	wl_src = 0;
	wl_kick();
	return G_SOURCE_REMOVE;
}

static void wl_kick(void)
{
	if (wl_src) g_source_remove(wl_src);
	wl_src = g_timeout_add(wl ? 20 : 250, wl_poll, NULL);
}

static gboolean x_events(gint fd, GIOCondition cond, gpointer data)
{
	(void)fd; (void)cond; (void)data;
	while (XPending(dpy)) {
		XEvent ev;
		XNextEvent(dpy, &ev);
		if (!win || ev.xany.window != win) continue;
		switch (ev.type) {
		case Expose: if (!ev.xexpose.count) draw(); break;
		case MapNotify: draw(); break;
		case KeyPress: key(&ev.xkey); break;
		case ButtonPress: click(ev.xbutton.x, ev.xbutton.y); break;
		case ClientMessage:
			if ((Atom)ev.xclient.data.l[0] == a_delete) finish(0);
			break;
		}
	}
	return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/* PolkitAgentListener 子類別                                          */
/* ------------------------------------------------------------------ */

typedef struct { PolkitAgentListener parent; } PomeloListener;
typedef struct { PolkitAgentListenerClass parent_class; } PomeloListenerClass;
G_DEFINE_TYPE(PomeloListener, pomelo_listener, POLKIT_AGENT_TYPE_LISTENER)

static void cancel_later(gpointer data)
{
	(void)data;
	if (A.task) finish(0);
}

static gboolean cancel_later_src(gpointer data)
{
	cancel_later(data);
	return G_SOURCE_REMOVE;
}

static void on_cancelled(GCancellable *c, gpointer data)
{
	(void)c; (void)data;
	/* 在 cancelled 訊號裡不能 disconnect 自己，延到下一輪處理 */
	g_idle_add(cancel_later_src, NULL);   /* g_idle_add_once 要 GLib 2.74，Ubuntu 22.04、Rocky 9 沒有 */
}

static gpointer ref_identity(gconstpointer p, gpointer data) { (void)data; return g_object_ref((gpointer)p); }

static void initiate(PolkitAgentListener *l, const gchar *action_id, const gchar *message, const gchar *icon_name,
                     PolkitDetails *details, const gchar *cookie, GList *identities, GCancellable *cancellable,
                     GAsyncReadyCallback callback, gpointer user_data)
{
	(void)icon_name; (void)details;
	GTask *task = g_task_new(l, cancellable, callback, user_data);
	if (A.task) {   /* 已經有一個在問了 */
		g_task_return_new_error(task, POLKIT_ERROR, POLKIT_ERROR_FAILED, "%s", "busy");
		g_object_unref(task);
		return;
	}
	A.task = task;
	A.cookie = g_strdup(cookie);
	A.message = g_strdup(message);
	A.action = g_strdup(action_id);
	A.identities = g_list_copy_deep(identities, ref_identity, NULL);
	A.nident = g_list_length(A.identities);
	A.self_in = 0;
	for (GList *x = A.identities; x; x = x->next) if (identity_uid(x->data) == getuid()) A.self_in = 1;
	/* 優先用自己的帳號，其次是 root 以外的第一個 */
	A.ident = 0;
	int i = 0, other = -1;
	for (GList *x = A.identities; x; x = x->next, i++) {
		uid_t u = identity_uid(x->data);
		if (u == getuid()) { A.ident = i; other = -2; break; }
		if (u != 0 && other == -1) other = i;
	}
	if (other >= 0) A.ident = other;
	if (cancellable) {
		A.cancellable = cancellable;
		A.cancel_id = g_cancellable_connect(cancellable, G_CALLBACK(on_cancelled), NULL, NULL);
	}
	open_dialog();
	start_session();
}

static gboolean initiate_finish(PolkitAgentListener *l, GAsyncResult *res, GError **error)
{
	(void)l;
	return g_task_propagate_boolean(G_TASK(res), error);
}

static void pomelo_listener_init(PomeloListener *self) { (void)self; }

static void pomelo_listener_class_init(PomeloListenerClass *k)
{
	PolkitAgentListenerClass *lk = POLKIT_AGENT_LISTENER_CLASS(k);
	lk->initiate_authentication = initiate;
	lk->initiate_authentication_finish = initiate_finish;
}

int main(int argc, char *argv[])
{
	setlocale(LC_ALL, "");   /* polkit 依這個語系翻譯提示訊息 */
	int nonadmin = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--demo")) demo = 1;
		else if (!strcmp(argv[i], "--demo-nonadmin")) demo = nonadmin = 1;
		else { puts(_("用法：pomelo-polkit    （密碼認證視窗，由 pomelo-session 啟動；--demo 只顯示視窗、不連 polkit）")); return strcmp(argv[i], "--help") ? 2 : 0; }
	}
	/* Wayland 工作階段（POMELO_BACKEND=x11 可強制走 X）：原生視窗，不開 X 連線 */
	native = (pmwl_connect() && pmwl_has_layer());
	if (!native && !(dpy = XOpenDisplay(NULL))) {
		fprintf(stderr, "pomelo-polkit: %s\n", _("無法開啟 X display"));
		return 1;
	}
	pm_conf_load();
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), pm_conf_num("appearance.font_size", 13),
	        pm_conf_int("appearance.dark", 0), pm_conf_get("appearance.icon_theme", "Yaru"));

	GError *err = NULL;
	loop = g_main_loop_new(NULL, FALSE);
	if (demo) {   /* 假的後端：直接用假的身分開視窗 */
		A.task = NULL;
		A.message = g_strdup(_("測試：這是假的驗證要求，不會取得任何權限。密碼 demo 會通過。"));
		A.action = g_strdup("demo");
		if (!nonadmin) A.identities = g_list_append(A.identities, polkit_unix_user_new((gint)getuid()));
		A.identities = g_list_append(A.identities, polkit_unix_user_new(0));
		if (nonadmin) A.identities = g_list_append(A.identities, polkit_unix_user_new(65534));
		A.nident = (int)g_list_length(A.identities);
		A.self_in = !nonadmin;
		A.ident = 0;
		open_dialog();
		start_session();
		if (native) wl_kick();
		else { g_unix_fd_add(ConnectionNumber(dpy), G_IO_IN, x_events, NULL); g_timeout_add(200, x_poll, NULL); }
		g_main_loop_run(loop);
		return 0;
	}
	PolkitSubject *subject = polkit_unix_session_new_for_process_sync(getpid(), NULL, &err);
	if (!subject) {
		fprintf(stderr, "pomelo-polkit: %s\n", err ? err->message : "no session");
		return 1;
	}
	PolkitAgentListener *listener = g_object_new(pomelo_listener_get_type(), NULL);
	gpointer handle = polkit_agent_listener_register(listener, POLKIT_AGENT_REGISTER_FLAGS_NONE, subject, NULL, NULL, &err);
	if (!handle) {
		/* 通常是已經有別的認證程式在跑了 */
		fprintf(stderr, "pomelo-polkit: %s\n", err ? err->message : "register failed");
		return 0;
	}
	if (native) wl_kick();
	else {
		g_unix_fd_add(ConnectionNumber(dpy), G_IO_IN, x_events, NULL);
		/* Xlib 可能把事件先讀進自己的佇列，fd 不會再亮：定期檢查一下 */
		g_timeout_add(200, x_poll, NULL);
	}
	g_main_loop_run(loop);
	return 0;
}
