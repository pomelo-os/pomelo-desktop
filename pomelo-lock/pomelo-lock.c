/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-lock — Pomelo 螢幕鎖定
 *
 * 蓋住整個畫面並抓住鍵盤與滑鼠，輸入登入密碼（PAM）才能解鎖。
 * 背景是模糊、變暗的桌布，中間顯示時鐘、使用者名稱與密碼框。
 *
 * 安全原則：
 *  - 先確認 PAM 可以用、抓得到鍵盤滑鼠，才真的鎖上；做不到就不鎖（不會把人鎖在外面）
 *  - 密碼輸入不經過輸入法（避免外洩），用完立刻清除
 *  - 鎖定期間在根視窗設定 _POMELO_LOCKED，通知等其他視窗會暫停顯示
 *
 * Wayland 工作階段用 ext-session-lock：由 compositor 保證鎖住（每個螢幕一個鎖定畫面，鍵盤滑鼠只給鎖定畫面；
 * 這個程式萬一當掉，畫面還是鎖著，compositor 會重開它）。_POMELO_LOCKED 改由 compositor 寫。
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <pwd.h>
#include <sys/select.h>
#include <security/pam_appl.h>
#include <pomelo-wl.h>

static Window win;
static Atom a_locked;
static char pw[256];
static int pwlen, failed, checking, capslock;
static long fail_at;
static const char *pam_service = "pomelo-lock";
static char user[64], fullname[128];
static cairo_surface_t *bg;
static int native;                               /* Wayland 工作階段：ext-session-lock */
#define MAXLS 8
static PmWl *ls[MAXLS];                          /* 原生：每個螢幕的鎖定畫面 */
static cairo_surface_t *ls_bg[MAXLS];            /* 各自的背景（模糊的桌布） */
static int nls;

/* ------------------------------------------------------------------ */
/* PAM                                                                 */
/* ------------------------------------------------------------------ */

static int conv(int n, const struct pam_message **msg, struct pam_response **resp, void *data)
{
	(void)data;
	*resp = calloc(n, sizeof **resp);
	if (!*resp) return PAM_BUF_ERR;
	for (int i = 0; i < n; i++)
		if (msg[i]->msg_style == PAM_PROMPT_ECHO_OFF || msg[i]->msg_style == PAM_PROMPT_ECHO_ON)
			(*resp)[i].resp = strdup(pw);
	return PAM_SUCCESS;
}

static int authenticate(void)
{
	pam_handle_t *ph = NULL;
	struct pam_conv c = { conv, NULL };
	if (pam_start(pam_service, user, &c, &ph) != PAM_SUCCESS)
		return 0;
	int r = pam_authenticate(ph, 0);
	if (r == PAM_SUCCESS)
		pam_setcred(ph, PAM_REFRESH_CRED);
	pam_end(ph, r);
	return r == PAM_SUCCESS;
}

/* 選擇 PAM 服務：有 /etc/pam.d/pomelo-lock 就用它，否則借用系統的登入設定 */
static int pick_pam_service(void)
{
	static const char *cands[] = { "pomelo-lock", "login", "common-auth", "system-auth" };
	for (unsigned i = 0; i < LEN(cands); i++) {
		char p[64];
		snprintf(p, sizeof p, "/etc/pam.d/%s", cands[i]);
		if (access(p, R_OK) == 0) { pam_service = cands[i]; return 1; }
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* 繪製                                                                */
/* ------------------------------------------------------------------ */

/* 目前的桌布縮小再放大，得到便宜的模糊效果，再壓暗 */
/* 模糊、壓暗：縮小再放大＝便宜的模糊。src 是 NULL 時只有底色 */
static cairo_surface_t *blurred(cairo_surface_t *src, int w, int h)
{
	cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
	cairo_t *cr = cairo_create(out);
	cairo_set_source_rgb(cr, 0.10, 0.10, 0.13);
	cairo_paint(cr);
	if (src) {
		int k = 24, sw2 = MAX(w / k, 1), sh2 = MAX(h / k, 1);
		cairo_surface_t *small = cairo_image_surface_create(CAIRO_FORMAT_RGB24, sw2, sh2);
		cairo_t *c2 = cairo_create(small);
		cairo_scale(c2, (double)sw2 / w, (double)sh2 / h);
		cairo_set_source_surface(c2, src, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(c2), CAIRO_FILTER_GOOD);
		cairo_paint(c2);
		cairo_destroy(c2);
		cairo_scale(cr, (double)w / sw2, (double)h / sh2);
		cairo_set_source_surface(cr, small, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
		cairo_paint(cr);
		cairo_identity_matrix(cr);
		cairo_surface_destroy(small);
	}
	cairo_set_source_rgba(cr, 0, 0, 0, 0.35);
	cairo_paint(cr);
	cairo_destroy(cr);
	return out;
}

static void make_background(void)
{
	bg = cairo_image_surface_create(CAIRO_FORMAT_RGB24, sw, sh);
	cairo_t *cr = cairo_create(bg);
	cairo_set_source_rgb(cr, 0.10, 0.10, 0.13);
	cairo_paint(cr);
	Atom type; int fmt; unsigned long n = 0, extra;
	unsigned char *p = NULL;
	Pixmap pm = None;
	if (XGetWindowProperty(dpy, pm_root, XInternAtom(dpy, "_XROOTPMAP_ID", False), 0, 1, False, XA_PIXMAP,
	                       &type, &fmt, &n, &extra, &p) == Success && p) {
		if (n) pm = *(Pixmap *)p;
		XFree(p);
	}
	if (pm) {
		int k = 24, w = MAX(sw / k, 1), h = MAX(sh / k, 1);
		cairo_surface_t *src = cairo_xlib_surface_create(dpy, pm, DefaultVisual(dpy, scr), sw, sh);
		cairo_surface_t *small = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
		cairo_t *c2 = cairo_create(small);
		cairo_scale(c2, (double)w / sw, (double)h / sh);
		cairo_set_source_surface(c2, src, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(c2), CAIRO_FILTER_GOOD);
		cairo_paint(c2);
		cairo_destroy(c2);
		cairo_scale(cr, (double)sw / w, (double)sh / h);
		cairo_set_source_surface(cr, small, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
		cairo_paint(cr);
		cairo_identity_matrix(cr);
		cairo_surface_destroy(small);
		cairo_surface_destroy(src);
	}
	cairo_set_source_rgba(cr, 0, 0, 0, 0.35);
	cairo_paint(cr);
	cairo_destroy(cr);
}

/* 時鐘、使用者、密碼框，畫在 m 這塊（X：主要螢幕；原生：每個螢幕的鎖定畫面各畫一份） */
static void paint_ui(cairo_t *cr, Rect m)
{
	double cx = m.x + m.w / 2.0, y = m.y + m.h * 0.22;

	/* 時鐘與日期 */
	char buf[128];
	time_t now = time(NULL);
	struct tm *tm = localtime(&now);
	strftime(buf, sizeof buf, "%H:%M", tm);
	pm_font(cr, 84, 1);
	pm_rgba(cr, 0xffffff, 0.95);
	pm_text(cr, cx - pm_textw(cr, buf) / 2, y, buf);
	strftime(buf, sizeof buf, _("%-m月%-d日 %A"), tm);
	pm_font(cr, 20, 0);
	pm_rgba(cr, 0xffffff, 0.85);
	pm_text(cr, cx - pm_textw(cr, buf) / 2, y + 66, buf);

	/* 使用者頭像（名字第一個字）與名稱 */
	double ay = m.y + m.h * 0.62;
	cairo_arc(cr, cx, ay - 70, 38, 0, 2 * M_PI);
	pm_rgba(cr, 0xffffff, 0.25);
	cairo_fill(cr);
	const char *nm = fullname[0] ? fullname : user;
	const unsigned char *u8 = (const unsigned char *)nm;
	int l = u8[0] >= 0xf0 ? 4 : u8[0] >= 0xe0 ? 3 : u8[0] >= 0xc0 ? 2 : 1;
	snprintf(buf, sizeof buf, "%.*s", l, nm);
	if (l == 1) buf[0] = (char)toupper((unsigned char)buf[0]);
	pm_font(cr, 34, 1);
	pm_rgb(cr, 0xffffff);
	pm_text(cr, cx - pm_textw(cr, buf) / 2, ay - 70, buf);
	pm_font(cr, 17, 1);
	pm_text(cr, cx - pm_textw(cr, nm) / 2, ay - 12, nm);

	/* 密碼框 */
	double bw = 260, bh = 36, bx = cx - bw / 2, by = ay + 14;
	pm_rrect(cr, bx, by, bw, bh, bh / 2, bh / 2);
	pm_rgba(cr, 0xffffff, failed ? 0.18 : 0.22);
	cairo_fill_preserve(cr);
	pm_rgba(cr, failed ? 0xff6159 : 0xffffff, failed ? 0.9 : 0.35);
	cairo_set_line_width(cr, 1.2);
	cairo_stroke(cr);
	if (pwlen) {
		int n = 0;
		for (int i = 0; i < pwlen; i++) if (((unsigned char)pw[i] & 0xc0) != 0x80) n++;
		n = MIN(n, 24);
		double dx = 14, start = cx - (n - 1) * dx / 2;
		pm_rgb(cr, 0xffffff);
		for (int i = 0; i < n; i++) {
			cairo_arc(cr, start + i * dx, by + bh / 2, 4.5, 0, 2 * M_PI);
			cairo_fill(cr);
		}
	} else {
		pm_font(cr, 14, 0);
		pm_rgba(cr, 0xffffff, 0.6);
		const char *ph = _("輸入密碼");
		pm_text(cr, cx - pm_textw(cr, ph) / 2, by + bh / 2, ph);
	}

	/* 提示 */
	const char *hint = checking ? _("驗證中…") : failed ? _("密碼錯誤，請再試一次") : capslock ? _("大寫鎖定已開啟") : NULL;
	if (hint) {
		pm_font(cr, 14, 0);
		pm_rgba(cr, failed && !checking ? 0xff8f87 : 0xffffff, 0.9);
		pm_text(cr, cx - pm_textw(cr, hint) / 2, by + bh + 26, hint);
	}
}

static void draw(void)
{
	if (native) {
		for (int i = 0; i < nls; i++) {
			int w, h;
			pmwl_size(ls[i], &w, &h);
			if (!ls_bg[i] || cairo_image_surface_get_width(ls_bg[i]) != w || cairo_image_surface_get_height(ls_bg[i]) != h) {
				if (ls_bg[i]) cairo_surface_destroy(ls_bg[i]);
				cairo_surface_t *desk = pm_desktop_image(w, h);   /* 桌布（跟桌面一樣），模糊後當背景 */
				ls_bg[i] = blurred(desk, w, h);
				if (desk) cairo_surface_destroy(desk);
			}
			cairo_t *cr = pmwl_begin(ls[i], NULL, NULL);
			cairo_set_source_surface(cr, ls_bg[i], 0, 0);
			cairo_paint(cr);
			paint_ui(cr, (Rect){ 0, 0, w, h });
			pmwl_end(ls[i], cr);
		}
		return;
	}
	Paint p;
	cairo_t *cr = pm_paint_begin(&p, win, sw, sh);
	cairo_set_source_surface(cr, bg, 0, 0);
	cairo_paint(cr);
	paint_ui(cr, mons[pmon]);
	pm_paint_end(&p, cr, 0, 0);
}

/* ------------------------------------------------------------------ */
/* 鎖定                                                                */
/* ------------------------------------------------------------------ */

static int grab_all(void)
{
	/* 有些程式（例如選單）可能正抓著鍵盤，多試幾次 */
	int kb = 0, ptr = 0;
	for (int i = 0; i < 100 && !(kb && ptr); i++) {
		if (!ptr) ptr = XGrabPointer(dpy, win, False, ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
		                             GrabModeAsync, GrabModeAsync, win, pm_cursor, CurrentTime) == GrabSuccess;
		if (!kb) kb = XGrabKeyboard(dpy, win, True, GrabModeAsync, GrabModeAsync, CurrentTime) == GrabSuccess;
		if (!(kb && ptr)) usleep(10000);
	}
	return kb && ptr;
}

static void unlock_and_exit(int code)
{
	explicit_bzero(pw, sizeof pw);
	if (native) { pmwl_unlock(); exit(code); }   /* _POMELO_LOCKED 由 compositor 拿掉 */
	XDeleteProperty(dpy, pm_root, a_locked);
	XUngrabKeyboard(dpy, CurrentTime);
	XUngrabPointer(dpy, CurrentTime);
	XDestroyWindow(dpy, win);
	XSync(dpy, False);
	exit(code);
}

/* ks：keysym；buf：這個鍵打出的字；state：X 的修飾鍵位元（兩種後端一樣） */
static void key(KeySym ks, const char *buf, int len, unsigned state)
{
	capslock = (state & LockMask) != 0;
	if (checking) return;
	if (fail_at && pm_now_ms() - fail_at < 400) return;   /* 剛失敗時稍等一下 */
	switch (ks) {
	case XK_Return: case XK_KP_Enter:
		if (!pwlen) return;
		checking = 1;
		draw();
		if (!native) XSync(dpy, False);
		pw[pwlen] = 0;
		if (authenticate()) unlock_and_exit(0);
		checking = 0;
		failed = 1;
		fail_at = pm_now_ms();
		explicit_bzero(pw, sizeof pw);
		pwlen = 0;
		break;
	case XK_Escape:
		explicit_bzero(pw, sizeof pw);
		pwlen = 0;
		break;
	case XK_BackSpace:
		while (pwlen && ((unsigned char)pw[pwlen - 1] & 0xc0) == 0x80) pwlen--;
		if (pwlen) pwlen--;
		pw[pwlen] = 0;
		break;
	default:
		if ((state & ControlMask) && (ks == XK_u || ks == XK_U)) { explicit_bzero(pw, sizeof pw); pwlen = 0; break; }
		if (len > 0 && (unsigned char)buf[0] >= 32 && buf[0] != 127 && pwlen + len < (int)sizeof pw - 1) {
			memcpy(pw + pwlen, buf, len);
			pwlen += len;
			failed = 0;
		}
	}
	draw();
}

static void keypress(XKeyEvent *e)
{
	char buf[32];
	KeySym ks;
	int len = XLookupString(e, buf, sizeof buf - 1, &ks, NULL);
	key(ks, buf, len, e->state);
	explicit_bzero(buf, sizeof buf);
}

/* 原生：每個螢幕都要有鎖定畫面（插上的螢幕補開、拔掉的收掉） */
static void sync_surfaces(void)
{
	Rect r[MAXLS];
	int n = pmwl_outputs(r, MAXLS);
	for (int i = 0; i < nls; i++)
		if (pmwl_window_output(ls[i]) < 0) {
			pmwl_destroy(ls[i]);
			if (ls_bg[i]) cairo_surface_destroy(ls_bg[i]);
			ls[i] = ls[nls - 1]; ls_bg[i] = ls_bg[nls - 1];
			nls--; i--;
		}
	for (int o = 0; o < n && nls < MAXLS; o++) {
		int have = 0;
		for (int i = 0; i < nls; i++) if (pmwl_window_output(ls[i]) == o) have = 1;
		if (have) continue;
		PmWl *w = pmwl_lock_surface(o);
		if (w) { ls[nls] = w; ls_bg[nls] = NULL; nls++; }
	}
}

static int run_native(void)
{
	pm_conf_load();
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), 13, 1, "Yaru");
	if (!pmwl_lock()) {   /* 已經有鎖定程式（同時只能一個），或 compositor 不答應 */
		fputs(_("pomelo-lock: 已經在鎖定中\n"), stderr);
		return 0;
	}
	/* 被其他訊號結束也沒關係（compositor 會維持鎖住並重開），不過還是別讓 Ctrl+C 之類的打斷 */
	signal(SIGTERM, SIG_IGN);
	signal(SIGINT, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	sync_surfaces();
	draw();
	long drawn_min = (long)(time(NULL) / 60);
	for (;;) {
		PmwEvent ev;
		if (!pmwl_next(&ev, 2000)) {   /* 失敗提示自動消失；時鐘只顯示到分，分鐘變了才重畫 */
			int redraw = 0;
			if (failed && pm_now_ms() - fail_at > 4000) { failed = 0; redraw = 1; }
			long min = (long)(time(NULL) / 60);
			if (min != drawn_min) { drawn_min = min; redraw = 1; }
			if (redraw) draw();
			continue;
		}
		switch (ev.type) {
		case PMW_KEY:
			key(ev.key, ev.text, ev.textlen, ev.state);
			explicit_bzero(ev.text, sizeof ev.text);
			break;
		case PMW_EXPOSE: case PMW_SIZE: draw(); break;
		case PMW_OUTPUTS: sync_surfaces(); draw(); break;
		case PMW_CLOSE: if (!ev.win) { explicit_bzero(pw, sizeof pw); return 0; } break;   /* compositor 自己解開了 */
		}
	}
}

static int xerror(Display *d, XErrorEvent *e) { (void)d; (void)e; return 0; }

int main(int argc, char *argv[])
{
	if (argc > 1 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
		puts(_("用法：pomelo-lock    鎖定螢幕，輸入登入密碼解鎖"));
		return 0;
	}
	setlocale(LC_ALL, "");
	struct passwd *pwent = getpwuid(getuid());
	if (!pwent) { fputs(_("pomelo-lock: 找不到目前的使用者\n"), stderr); return 1; }
	snprintf(user, sizeof user, "%s", pwent->pw_name);
	snprintf(fullname, sizeof fullname, "%s", pwent->pw_gecos ? pwent->pw_gecos : "");
	fullname[strcspn(fullname, ",")] = 0;
	if (!pick_pam_service()) {
		fputs(_("pomelo-lock: 找不到 PAM 設定（/etc/pam.d/pomelo-lock），為了安全不鎖定\n"), stderr);
		return 1;
	}
	native = pmwl_has_lock();
	if (native) return run_native();
	if (!(dpy = XOpenDisplay(NULL))) { fputs(_("pomelo-lock: 無法開啟 X display\n"), stderr); return 1; }
	XSetErrorHandler(xerror);
	pm_conf_load();
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), 13, 1, "Yaru");
	pm_update_monitors();
	a_locked = XInternAtom(dpy, "_POMELO_LOCKED", False);

	/* 已經鎖定中就不要再開一個 */
	Atom type; int fmt; unsigned long n = 0, extra;
	unsigned char *prop = NULL;
	if (XGetWindowProperty(dpy, pm_root, a_locked, 0, 1, False, XA_CARDINAL, &type, &fmt, &n, &extra, &prop) == Success && prop) {
		long pid = n ? *(long *)prop : 0;
		XFree(prop);
		if (pid > 0 && kill((pid_t)pid, 0) == 0) return 0;
	}

	make_background();
	XSetWindowAttributes wa = {
		.override_redirect = True, .background_pixel = BlackPixel(dpy, scr),
		.event_mask = ExposureMask | KeyPressMask | ButtonPressMask | VisibilityChangeMask,
	};
	win = XCreateWindow(dpy, pm_root, 0, 0, sw, sh, 0, CopyFromParent, InputOutput, CopyFromParent,
	                    CWOverrideRedirect | CWBackPixel | CWEventMask, &wa);
	XStoreName(dpy, win, "pomelo-lock");
	XMapRaised(dpy, win);
	XSync(dpy, False);
	if (!grab_all()) {
		fputs(_("pomelo-lock: 無法抓住鍵盤或滑鼠，為了安全不鎖定\n"), stderr);
		XDestroyWindow(dpy, win);
		XSync(dpy, False);
		return 1;
	}
	long pid = getpid();
	XChangeProperty(dpy, pm_root, a_locked, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&pid, 1);
	/* 被其他訊號結束時也要清掉鎖定標記 */
	signal(SIGTERM, SIG_IGN);
	signal(SIGINT, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	XSetInputFocus(dpy, win, RevertToPointerRoot, CurrentTime);
	draw();

	int fd = ConnectionNumber(dpy);
	for (;;) {
		while (XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			if (ev.type == KeyPress) keypress(&ev.xkey);
			else if (ev.type == Expose && !ev.xexpose.count) draw();
			else if (ev.type == VisibilityNotify && ev.xvisibility.state != VisibilityUnobscured) XRaiseWindow(dpy, win);
		}
		/* 每 2 秒：保持在最上層、失敗提示自動消失；時鐘只顯示到分，分鐘變了才重畫
		 * （整個螢幕重畫一次不便宜，鎖著過夜時每 2 秒畫一次很浪費） */
		struct timeval tv = { 2, 0 };
		fd_set fds;
		FD_ZERO(&fds);
		FD_SET(fd, &fds);
		if (select(fd + 1, &fds, NULL, NULL, &tv) == 0) {
			static long drawn_min = -1;
			XRaiseWindow(dpy, win);
			grab_all();
			int redraw = 0;
			if (failed && pm_now_ms() - fail_at > 4000) { failed = 0; redraw = 1; }
			long min = (long)(time(NULL) / 60);
			if (min != drawn_min) { drawn_min = min; redraw = 1; }
			if (redraw) draw();
		}
	}
}
