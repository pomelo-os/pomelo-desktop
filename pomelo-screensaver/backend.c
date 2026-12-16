/* SPDX-License-Identifier: GPL-3.0-or-later */
/* backend.c — 視窗後端（見 backend.h） */
#define _GNU_SOURCE
#include "backend.h"
#include <pomelo.h>
#include <pomelo-wl.h>
#include <cairo-xlib.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <unistd.h>

void pmwl_hide_cursor(int hide) __attribute__((weak));

#define MAXO 8
static int is_native, nout, sfd = -1;
static sigset_t sigs;

/* ---- 原生 Wayland ---- */
static PmWl *wl[MAXO];

static int wl_make(void)
{
	Rect r[MAXO];
	int n = pmwl_outputs(r, MAXO);
	if (n <= 0) n = 1;
	if (pmwl_hide_cursor) pmwl_hide_cursor(1);
	int k = 0;
	for (int i = 0; i < n && i < MAXO; i++) {
		PmWl *w = pmwl_layer("pomelo-screensaver", 3, i,
		                     PMWL_ANCHOR_TOP | PMWL_ANCHOR_BOTTOM | PMWL_ANCHOR_LEFT | PMWL_ANCHOR_RIGHT,
		                     0, 0, 0, 0, 0, 0, -1, 1);
		if (w) wl[k++] = w;
	}
	return k;
}

static void wl_free(void) { for (int i = 0; i < nout; i++) if (wl[i]) { pmwl_destroy(wl[i]); wl[i] = NULL; } nout = 0; }

/* ---- X11 ---- */
static Window xw[MAXO];
static cairo_surface_t *xs[MAXO], *xbuf[MAXO];
static int xwid[MAXO], xhei[MAXO], xox[MAXO], xoy[MAXO];
static Cursor blank;
static int xfd;

static int x_make(void)
{
	pm_update_monitors();
	int n = nmons > MAXO ? MAXO : nmons;
	if (n < 1) n = 1;
	int scr = DefaultScreen(dpy);
	Pixmap pm = XCreatePixmap(dpy, pm_root, 1, 1, 1);
	XColor black = { 0 };
	blank = XCreatePixmapCursor(dpy, pm, pm, &black, &black, 0, 0);
	XFreePixmap(dpy, pm);
	for (int i = 0; i < n; i++) {
		Rect r = nmons ? mons[i] : (Rect){ 0, 0, DisplayWidth(dpy, scr), DisplayHeight(dpy, scr) };
		XSetWindowAttributes wa = {
			.override_redirect = True, .background_pixel = BlackPixel(dpy, scr), .cursor = blank,
			.event_mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask | EnterWindowMask | VisibilityChangeMask,
		};
		xw[i] = XCreateWindow(dpy, pm_root, r.x, r.y, (unsigned)r.w, (unsigned)r.h, 0, CopyFromParent, InputOutput, CopyFromParent,
		                      CWOverrideRedirect | CWBackPixel | CWCursor | CWEventMask, &wa);
		XStoreName(dpy, xw[i], "pomelo-screensaver");
		XClassHint ch = { (char *)"pomelo-screensaver", (char *)"pomelo-screensaver" };
		XSetClassHint(dpy, xw[i], &ch);
		xwid[i] = r.w; xhei[i] = r.h; xox[i] = r.x; xoy[i] = r.y;
		xs[i] = cairo_xlib_surface_create(dpy, xw[i], DefaultVisual(dpy, scr), r.w, r.h);
		xbuf[i] = cairo_image_surface_create(CAIRO_FORMAT_RGB24, r.w, r.h);
		XMapRaised(dpy, xw[i]);
	}
	XSync(dpy, False);
	/* 抓住鍵盤與滑鼠（任何輸入都由我們收；抓不到也繼續，視窗本身仍收得到事件） */
	for (int t = 0; t < 10; t++) {
		if (XGrabKeyboard(dpy, xw[0], True, GrabModeAsync, GrabModeAsync, CurrentTime) == GrabSuccess) break;
		usleep(50000);
	}
	XGrabPointer(dpy, xw[0], True, PointerMotionMask | ButtonPressMask | ButtonReleaseMask, GrabModeAsync, GrabModeAsync, None, blank, CurrentTime);
	XSetInputFocus(dpy, xw[0], RevertToPointerRoot, CurrentTime);
	xfd = ConnectionNumber(dpy);
	return n;
}

static void x_free(void)
{
	if (!dpy) return;
	XUngrabKeyboard(dpy, CurrentTime);
	XUngrabPointer(dpy, CurrentTime);
	for (int i = 0; i < nout; i++) {
		if (xs[i]) cairo_surface_destroy(xs[i]);
		if (xbuf[i]) cairo_surface_destroy(xbuf[i]);
		if (xw[i]) XDestroyWindow(dpy, xw[i]);
		xs[i] = xbuf[i] = NULL; xw[i] = 0;
	}
	if (blank) XFreeCursor(dpy, blank);
	XSync(dpy, False);
	nout = 0;
}

/* ---- 共用 ---- */
void be_block_signals(void)
{
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGTERM); sigaddset(&sigs, SIGINT); sigaddset(&sigs, SIGHUP); sigaddset(&sigs, SIGUSR1);
	sigprocmask(SIG_BLOCK, &sigs, NULL);
	sfd = signalfd(-1, &sigs, SFD_CLOEXEC | SFD_NONBLOCK);
}

/* 決定用原生 Wayland 還是 X11；X11 時順便連上 X（pm_init 要先有 dpy） */
int be_choose(void)
{
	const char *b = getenv("POMELO_BACKEND");
	int native = getenv("WAYLAND_DISPLAY") && !(b && !strcmp(b, "x11")) && pmwl_connect() && pmwl_has_layer();
	if (!native && !dpy) dpy = XOpenDisplay(NULL);
	is_native = native;
	return native;
}

int be_open(int native)
{
	if (native < 0) native = be_choose();
	is_native = native;
	if (native) nout = wl_make();
	else {
		if (!dpy && !(dpy = XOpenDisplay(NULL))) return 0;
		nout = x_make();
	}
	return nout;
}
int be_native(void) { return is_native; }
int be_count(void) { return nout; }

void be_size(int i, int *w, int *h)
{
	if (is_native) pmwl_size(wl[i], w, h);
	else { *w = xwid[i]; *h = xhei[i]; }
}

cairo_t *be_begin(int i, int *w, int *h)
{
	if (is_native) return pmwl_begin(wl[i], w, h);
	if (w) *w = xwid[i];
	if (h) *h = xhei[i];
	return cairo_create(xbuf[i]);
}

void be_end(int i, cairo_t *cr)
{
	if (is_native) { pmwl_end(wl[i], cr); return; }
	cairo_destroy(cr);
	cairo_surface_flush(xbuf[i]);
	cairo_t *c = cairo_create(xs[i]);
	cairo_set_operator(c, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_surface(c, xbuf[i], 0, 0);
	cairo_paint(c);
	cairo_destroy(c);
	cairo_surface_flush(xs[i]);
	XFlush(dpy);
}

static int sig_event(BeEvent *ev)
{
	struct signalfd_siginfo si;
	if (sfd >= 0 && read(sfd, &si, sizeof si) == (ssize_t)sizeof si) { ev->type = BE_SIGNAL; ev->sig = (int)si.ssi_signo; return 1; }
	return 0;
}

static int win_index(PmWl *w) { for (int i = 0; i < nout; i++) if (wl[i] == w) return i; return 0; }

int be_wait(BeEvent *ev, int timeout_ms)
{
	memset(ev, 0, sizeof *ev);
	ev->type = BE_TIMEOUT;
	if (is_native) {
		struct pollfd pf = { .fd = sfd, .events = POLLIN };
		for (;;) {
			PmwEvent e;
			int r = pmwl_next_fds(&e, timeout_ms, &pf, sfd >= 0 ? 1 : 0);
			if (!r) {
				if (sfd >= 0 && (pf.revents & POLLIN) && sig_event(ev)) return 1;
				return 0;
			}
			ev->out = win_index(e.win);
			ev->x = e.x; ev->y = e.y;
			switch (e.type) {
			case PMW_MOTION: ev->type = BE_MOTION; return 1;
			case PMW_ENTER: ev->type = BE_MOTION; ev->sig = 1; return 1;   /* sig = 1：只是基準點 */
			case PMW_DOWN: case PMW_UP: case PMW_SCROLL: case PMW_KEY: ev->type = BE_ACTIVITY; return 1;
			case PMW_EXPOSE: case PMW_SIZE: ev->type = BE_EXPOSE; return 1;
			case PMW_OUTPUTS: ev->type = BE_OUTPUTS; return 1;
			default: continue;   /* 焦點、離開…不算事件 */
			}
		}
	}
	for (;;) {
		while (XPending(dpy)) {
			XEvent e;
			XNextEvent(dpy, &e);
			int idx = 0;
			for (int i = 0; i < nout; i++) if (xw[i] == e.xany.window) idx = i;
			ev->out = idx;
			switch (e.type) {
			case KeyPress: case ButtonPress: case ButtonRelease: ev->type = BE_ACTIVITY; return 1;
			case MotionNotify: ev->type = BE_MOTION; ev->x = e.xmotion.x_root; ev->y = e.xmotion.y_root; return 1;
			case EnterNotify: ev->type = BE_MOTION; ev->sig = 1; ev->x = e.xcrossing.x_root; ev->y = e.xcrossing.y_root; return 1;
			case Expose: if (!e.xexpose.count) { ev->type = BE_EXPOSE; return 1; } break;
			case VisibilityNotify: if (e.xvisibility.state != VisibilityUnobscured) XRaiseWindow(dpy, e.xany.window); break;
			}
		}
		fd_set fds;
		FD_ZERO(&fds);
		FD_SET(xfd, &fds);
		if (sfd >= 0) FD_SET(sfd, &fds);
		struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
		int r = select((xfd > sfd ? xfd : sfd) + 1, &fds, NULL, NULL, timeout_ms < 0 ? NULL : &tv);
		if (r == 0) return 0;
		if (r > 0 && sfd >= 0 && FD_ISSET(sfd, &fds) && sig_event(ev)) return 1;
	}
}

void be_close(void)
{
	if (is_native) { wl_free(); if (pmwl_hide_cursor) pmwl_hide_cursor(0); }
	else x_free();
}

void be_release_grabs(void)
{
	if (!is_native && dpy) { XUngrabKeyboard(dpy, CurrentTime); XUngrabPointer(dpy, CurrentTime); XSync(dpy, False); }
}
