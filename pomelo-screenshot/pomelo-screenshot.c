/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-screenshot — Pomelo 螢幕截圖與螢幕錄影
 *
 *   Super+Shift+3   截取整個螢幕（多個螢幕時每個一張）     Print
 *   Super+Shift+4   拖曳選取範圍；按空白鍵改成點選視窗     Shift+Print
 *                                                         Alt+Print：目前的視窗
 *   Super+Shift+5   截圖與錄影工具列（錄整個螢幕／視窗／選取範圍；「選項」視窗：儲存位置、倒數、聲音、游標、格式與品質、視訊鏡頭）
 *   加按 Ctrl        只拷貝到剪貼簿，不存檔
 *   Super+Ctrl+Esc  停止錄影（也可以點選單列上紅色的計時；計時上按右鍵：暫停／繼續、在檔案中顯示、放棄）
 *
 * 截圖存成 PNG（預設在「圖片」資料夾），右下角會出現縮圖：點一下開啟，右鍵可以拷貝、刪除。
 * Wayland 工作階段（pomelo-compositor）的畫面跟 compositor 要（wlr-screencopy），原生視窗才拍得到；
 * X 的根視窗只看得到 X 程式。點選視窗用 compositor 寫的 _POMELO_WL_STACK（X 與原生視窗由上往下的範圍）。
 * 錄影用 ffmpeg（PulseAudio／PipeWire 的聲音），存成 MP4（H.264／AAC）、WebM（VP9／Opus）或 MKV，品質小／標準／高；
 * 沒有 H.264 編碼器的 ffmpeg（Fedora、Rocky 的 ffmpeg-free）預設改存 WebM。可錄視窗、暫停（分段錄、停止時合併）、
 * 疊上視訊鏡頭小畫面。預設在「影片」資料夾。畫面：X11 工作階段用 x11grab，
 * Wayland 工作階段由這裡每 1/30 秒跟 compositor 拿一格（screencopy），從 ffmpeg 的標準輸入餵進去；
 * 沒裝 ffmpeg 時會詢問是否安裝（約 30 個套件，不需要 GNOME）。
 *
 * 用法：pomelo-screenshot [--full | --area | --window | --record | --record-area | --record-window | --pause | --discard | --stop | --options] [--clipboard] [--delay 秒]
 *       不加參數 = 工具列
 */
#define _GNU_SOURCE
#include <pomelo-wl.h>
#include <pomelo.h>
#include <pomelo-settings.h>
#include <pomelo-widgets.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <X11/cursorfont.h>
#include <X11/Xatom.h>

typedef struct { int x, y, w, h; } Box;

static cairo_surface_t *shot;          /* 凍結的整個畫面 */
static int clip_mode, delay_s = -1;
static Atom a_rec, a_clip, a_targets, a_png;
static int native;     /* 原生 Wayland（沒有 X 連線；POMELO_BACKEND=x11 或沒有 Wayland 時走 X） */
static Display *xd;    /* 原生時只為了 IPC 開的 X 連線（根視窗屬性：_POMELO_RECORDING、_POMELO_WL_STACK），開不了就算了 */
static Window xroot;

static int xerror(Display *d, XErrorEvent *e) { (void)d; (void)e; return 0; }

/* 做 IPC 用的 X 連線：X 後端就是 dpy；原生時第一次用到才開（XWayland 沒有就回傳 NULL） */
static Display *ipc(void)
{
	if (dpy) { xroot = pm_root; return dpy; }
	if (!xd && getenv("DISPLAY") && (xd = XOpenDisplay(NULL))) {
		XSetErrorHandler(xerror);
		xroot = DefaultRootWindow(xd);
		a_rec = XInternAtom(xd, "_POMELO_RECORDING", False);
	}
	return xd;
}

/* ------------------------------------------------------------------ */
/* 設定與檔名                                                          */
/* ------------------------------------------------------------------ */

/* ~/.config/user-dirs.dirs 裡的 XDG_PICTURES_DIR 等（中文系統通常是「圖片」「影片」） */
static void user_dir(const char *key, const char *fallback, char *out, size_t n)
{
	const char *home = getenv("HOME") ? getenv("HOME") : "/tmp";
	const char *cfg = getenv("XDG_CONFIG_HOME");
	char p[PATH_MAX], line[1024];
	if (cfg && *cfg) snprintf(p, sizeof p, "%s/user-dirs.dirs", cfg);
	else snprintf(p, sizeof p, "%s/.config/user-dirs.dirs", home);
	snprintf(out, n, "%s/%s", home, fallback);
	FILE *f = fopen(p, "r");
	size_t kl = strlen(key);
	while (f && fgets(line, sizeof line, f)) {
		if (strncmp(line, key, kl) || line[kl] != '=') continue;
		char *v = line + kl + 1;
		if (*v == '"') v++;
		v[strcspn(v, "\"\n")] = 0;
		if (!strncmp(v, "$HOME", 5)) snprintf(out, n, "%s%s", home, v + 5);
		else if (*v == '/') snprintf(out, n, "%s", v);
	}
	if (f) fclose(f);
}

static void mkdirs(const char *path)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s", path);
	for (char *c = p + 1; *c; c++) if (*c == '/') { *c = 0; mkdir(p, 0755); *c = '/'; }
	mkdir(p, 0755);
}

/* 儲存位置：capture.location = pictures（圖片／影片資料夾，預設）、desktop、documents */
static void save_dir(int video, char *out, size_t n)
{
	const char *loc = pm_conf_get("capture.location", "pictures");
	if (!strcmp(loc, "desktop")) user_dir("XDG_DESKTOP_DIR", "Desktop", out, n);
	else if (!strcmp(loc, "documents")) user_dir("XDG_DOCUMENTS_DIR", "Documents", out, n);
	else if (video) user_dir("XDG_VIDEOS_DIR", "Videos", out, n);
	else user_dir("XDG_PICTURES_DIR", "Pictures", out, n);
	mkdirs(out);
}

/* 「螢幕截圖 2026-10-19 13.05.12.png」；同一秒有好幾張就加 (2)、(3) */
static void new_name(int video, int index, char *out, size_t n, const char *ext)
{
	char dir[PATH_MAX - 128], when[64];
	save_dir(video, dir, sizeof dir);
	time_t t = time(NULL);
	strftime(when, sizeof when, "%Y-%m-%d %H.%M.%S", localtime(&t));
	const char *base = video ? _("螢幕錄影") : _("螢幕截圖");
	for (int i = 1; i < 100; i++) {
		if (index > 0 && i == 1) snprintf(out, n, "%s/%s %s (%d).%s", dir, base, when, index + 1, ext);
		else if (i == 1) snprintf(out, n, "%s/%s %s.%s", dir, base, when, ext);
		else snprintf(out, n, "%s/%s %s (%d).%s", dir, base, when, i + index, ext);
		if (access(out, F_OK)) return;
	}
}

static void spawn_argv(char *const argv[])
{
	pid_t p = fork();
	if (p == 0) {
		if (fork() == 0) {
			setsid();
			close(ConnectionNumber(dpy));
			int nul = open("/dev/null", O_RDWR);
			if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
			execvp(argv[0], argv);
			_exit(127);
		}
		_exit(0);
	}
	if (p > 0) waitpid(p, NULL, 0);
}

static void shutter_sound(void)
{
	const char *snd = "/usr/share/sounds/freedesktop/stereo/camera-shutter.oga";
	if (!pm_conf_int("capture.sound", 1) || access(snd, R_OK) || !pm_have("paplay")) return;
	char *a[] = { "paplay", (char *)snd, NULL };
	spawn_argv(a);
}

/* ------------------------------------------------------------------ */
/* 擷取                                                                */
/* ------------------------------------------------------------------ */

static int mask_shift(unsigned long m) { int s = 0; if (!m) return 0; while (!(m & 1)) { m >>= 1; s++; } return s; }

/* 整個畫面（所有螢幕），包含所有視窗 */
static cairo_surface_t *capture_screen(void)
{
	/* Wayland 工作階段：跟 compositor 要（原生視窗、面板、通知都拍得到） */
	if (native || (getenv("WAYLAND_DISPLAY") && pmwl_can_capture())) {
		cairo_surface_t *w = pmwl_capture(0, 0, sw, sh, 0);
		if (w || native) return w;
	}
	XImage *im = XGetImage(dpy, pm_root, 0, 0, (unsigned)sw, (unsigned)sh, AllPlanes, ZPixmap);
	if (!im) return NULL;
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, sw, sh);
	if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) { XDestroyImage(im); return NULL; }
	unsigned char *d = cairo_image_surface_get_data(s);
	int stride = cairo_image_surface_get_stride(s);
	int rs = mask_shift(im->red_mask), gs = mask_shift(im->green_mask), bs = mask_shift(im->blue_mask);
	unsigned long rm = im->red_mask >> rs, gm = im->green_mask >> gs, bm = im->blue_mask >> bs;
	int fast = im->bits_per_pixel == 32 && im->red_mask == 0xff0000 && im->green_mask == 0xff00 && im->blue_mask == 0xff &&
	           im->byte_order == LSBFirst;
	for (int y = 0; y < sh; y++) {
		uint32_t *row = (uint32_t *)(d + (size_t)y * stride);
		if (fast) { memcpy(row, im->data + (size_t)y * im->bytes_per_line, (size_t)sw * 4); continue; }
		for (int x = 0; x < sw; x++) {
			unsigned long px = XGetPixel(im, x, y);
			unsigned r = (unsigned)(((px >> rs) & rm) * 255 / (rm ? rm : 1));
			unsigned g = (unsigned)(((px >> gs) & gm) * 255 / (gm ? gm : 1));
			unsigned b = (unsigned)(((px >> bs) & bm) * 255 / (bm ? bm : 1));
			row[x] = (r << 16) | (g << 8) | b;
		}
	}
	XDestroyImage(im);
	cairo_surface_mark_dirty(s);
	return s;
}

static cairo_surface_t *crop(cairo_surface_t *src, Box b)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, b.w, b.h);
	cairo_t *cr = cairo_create(s);
	cairo_set_source_surface(cr, src, -b.x, -b.y);
	cairo_paint(cr);
	cairo_destroy(cr);
	return s;
}

static Box clip_box(Box b)
{
	if (b.x < 0) { b.w += b.x; b.x = 0; }
	if (b.y < 0) { b.h += b.y; b.y = 0; }
	if (b.x + b.w > sw) b.w = sw - b.x;
	if (b.y + b.h > sh) b.h = sh - b.y;
	return b;
}

/* 視窗的外框（視窗管理員加上的框，也就是根視窗底下那一層） */
static Window toplevel_of(Window w)
{
	for (;;) {
		Window root, parent, *kids = NULL;
		unsigned n;
		if (!XQueryTree(dpy, w, &root, &parent, &kids, &n)) return None;
		if (kids) XFree(kids);
		if (parent == root || parent == None) return w;
		w = parent;
	}
}

static int window_box(Window w, Box *b)
{
	XWindowAttributes wa;
	if (!w || !XGetWindowAttributes(dpy, w, &wa) || wa.map_state != IsViewable) return 0;
	*b = clip_box((Box){ wa.x, wa.y, wa.width + 2 * wa.border_width, wa.height + 2 * wa.border_width });
	return b->w > 0 && b->h > 0;
}

/* ------------------------------------------------------------------ */
/* 剪貼簿：自己當擁有者，有人要就給 PNG（要一直開著，直到別人拷貝了新東西）    */
/* ------------------------------------------------------------------ */

static int clip_lost;   /* 別人已經拷貝了新東西：不用再服務了 */
static unsigned char *clip_data;
static size_t clip_len, clip_cap;
static Window clip_win;

static cairo_status_t png_append(void *c, const unsigned char *d, unsigned int n)
{
	(void)c;
	if (clip_len + n > clip_cap) {
		size_t nc = MAX(clip_cap * 2, clip_len + n + 65536);
		unsigned char *p = realloc(clip_data, nc);
		if (!p) return CAIRO_STATUS_NO_MEMORY;
		clip_data = p;
		clip_cap = nc;
	}
	memcpy(clip_data + clip_len, d, n);
	clip_len += n;
	return CAIRO_STATUS_SUCCESS;
}

static int clip_own(cairo_surface_t *img)
{
	clip_len = 0;
	if (cairo_surface_write_to_png_stream(img, png_append, NULL) != CAIRO_STATUS_SUCCESS) return 0;
	if (native) {   /* wl_data_device：資料複製進函式庫，之後 clip_serve_forever 等別人接手 */
		pmwl_clip_set_type("image/png", clip_data, clip_len);
		clip_lost = 0;
		return pmwl_clip_owned();
	}
	if (!clip_win) clip_win = XCreateSimpleWindow(dpy, pm_root, -10, -10, 1, 1, 0, 0, 0);
	XSetSelectionOwner(dpy, a_clip, clip_win, CurrentTime);
	clip_lost = 0;
	return XGetSelectionOwner(dpy, a_clip) == clip_win;
}

/* 處理剪貼簿事件；回傳 1 = 別人接手了剪貼簿 */
static int clip_event(XEvent *ev)
{
	if (ev->type == SelectionClear && ev->xselectionclear.window == clip_win) { clip_lost = 1; return 1; }
	if (ev->type != SelectionRequest || ev->xselectionrequest.owner != clip_win) return 0;
	XSelectionRequestEvent *r = &ev->xselectionrequest;
	XSelectionEvent re = { .type = SelectionNotify, .requestor = r->requestor, .selection = r->selection,
	                       .target = r->target, .property = None, .time = r->time };
	Atom prop = r->property ? r->property : r->target;
	long maxreq = XExtendedMaxRequestSize(dpy) ? XExtendedMaxRequestSize(dpy) : XMaxRequestSize(dpy);
	if (r->target == a_targets) {
		Atom t[] = { a_targets, a_png };
		XChangeProperty(dpy, r->requestor, prop, XA_ATOM, 32, PropModeReplace, (unsigned char *)t, 2);
		re.property = prop;
	} else if (r->target == a_png && clip_len && (long)clip_len < maxreq * 4 - 4096) {
		XChangeProperty(dpy, r->requestor, prop, a_png, 8, PropModeReplace, clip_data, (int)clip_len);
		re.property = prop;
	}
	XSendEvent(dpy, r->requestor, False, 0, (XEvent *)&re);
	XFlush(dpy);
	return 0;
}

/* 拷貝之後一直服務到別人接手（最多 8 小時） */
static void clip_serve_forever(void)
{
	long until = pm_now_ms() + 8L * 3600 * 1000;
	if (native) {   /* 沒有視窗也要一直處理事件（有人貼上時送資料）；別人放了新東西就結束 */
		PmwEvent ev;
		while (pmwl_clip_owned() && pm_now_ms() < until) pmwl_next(&ev, 500);   /* 別人接手時沒有事件可等，所以每 0.5 秒看一次 */
		return;
	}
	int fd = ConnectionNumber(dpy);
	while (!clip_lost && pm_now_ms() < until) {
		while (XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			if (clip_event(&ev)) return;
		}
		struct pollfd p = { fd, POLLIN, 0 };
		poll(&p, 1, 60000);
	}
}

/* ------------------------------------------------------------------ */
/* 右下角的縮圖（點一下開啟，右鍵有選單，幾秒後自己收起來）                */
/* ------------------------------------------------------------------ */

static char thumb_path[PATH_MAX];
static int thumb_done, thumb_copied;
static cairo_surface_t *thumb_img;

static void t_open(const Arg *a) { (void)a; char *v[] = { "pomelo-open", thumb_path, NULL }; spawn_argv(v); thumb_done = 1; }
static void t_show(const Arg *a)
{
	(void)a;
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", thumb_path);
	char *sl = strrchr(dir, '/');
	if (sl) *sl = 0;
	char *v[] = { pm_have("pomelo-files") ? "pomelo-files" : "pomelo-open", dir, NULL };
	spawn_argv(v);
	thumb_done = 1;
}
static void t_copy(const Arg *a) { (void)a; if (thumb_img && clip_own(thumb_img)) thumb_copied = 1; thumb_done = 1; }
static void t_delete(const Arg *a) { (void)a; unlink(thumb_path); thumb_done = 1; }
static void t_edit(const Arg *a) { (void)a; char *v[] = { "pomelo-paint", thumb_path, NULL }; spawn_argv(v); thumb_done = 1; }   /* 加箭頭、文字、打馬賽克前先裁切 */

/* 縮圖的畫法（X 與原生共用）：W、H 是整個視窗，tw、th 是圖的大小 */
static void thumb_draw(cairo_t *cr, cairo_surface_t *img, int tw, int th, int W, int H, int label_h, int has_path, int video)
{
	int iw = img ? cairo_image_surface_get_width(img) : 16, ih = img ? cairo_image_surface_get_height(img) : 9;
	pm_rgb(cr, pm_dark ? 0x2b2b2e : 0xf4f4f6);
	cairo_paint(cr);
	if (img) {
		cairo_save(cr);
		pm_rrect(cr, 4, 4, tw, th, 7, 7);
		cairo_clip(cr);
		cairo_translate(cr, 4, 4);
		cairo_scale(cr, (double)tw / iw, (double)th / ih);
		cairo_set_source_surface(cr, img, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
		cairo_paint(cr);
		cairo_restore(cr);
	}
	if (video) {   /* 播放鍵 */
		double cx = 4 + tw / 2.0, cy = 4 + th / 2.0;
		cairo_arc(cr, cx, cy, 20, 0, 2 * M_PI);
		pm_rgba(cr, 0x000000, 0.55);
		cairo_fill(cr);
		cairo_move_to(cr, cx - 6, cy - 10);
		cairo_line_to(cr, cx + 11, cy);
		cairo_line_to(cr, cx - 6, cy + 10);
		cairo_close_path(cr);
		pm_rgb(cr, 0xffffff);
		cairo_fill(cr);
	}
	if (!has_path) {
		const char *msg = _("已拷貝到剪貼簿");
		pm_font(cr, 13, 0);
		pm_rgb(cr, T->menu_text);
		pm_text(cr, W / 2.0 - pm_textw(cr, msg) / 2, th + 8 + label_h / 2.0 - 2, msg);
	}
	pm_rrect(cr, 0.5, 0.5, W - 1, H - 1, 10, 10);
	pm_rgba(cr, 0x000000, 0.22);
	cairo_set_line_width(cr, 1);
	cairo_stroke(cr);
}

static void thumb_menu(int video, MenuItem *mi, int *nm)
{
	*nm = 0;
	mi[(*nm)++] = (MenuItem){ N_("開啟"), t_open, { 0 } };
	mi[(*nm)++] = (MenuItem){ N_("在「檔案」中顯示"), t_show, { 0 } };
	if (!video) mi[(*nm)++] = (MenuItem){ N_("拷貝"), t_copy, { 0 } };
	if (!video && pm_have("pomelo-paint")) mi[(*nm)++] = (MenuItem){ N_("用繪圖編輯"), t_edit, { 0 } };
	mi[(*nm)++] = (MenuItem){ NULL, NULL, { 0 } };
	mi[(*nm)++] = (MenuItem){ N_("刪除"), t_delete, { 0 } };
}

/* 原生 Wayland：overlay 層的 layer 視窗（右下角，從右邊滑進來；圓角外面透明） */
static void thumbnail_wl(cairo_surface_t *img, const char *path, int video, int tw, int th, int W, int H, int label_h)
{
	int mr0 = -W, mr1 = 22, mb = 22;
	PmWl *w = pmwl_layer("pomelo-screenshot-thumb", 3, -1, PMWL_ANCHOR_BOTTOM | PMWL_ANCHOR_RIGHT, W, H, 0, mr0, mb, 0, -1, 0);
	if (!w) return;
	long start = pm_now_ms(), last_in = start;
	int inside = 0;
	thumb_done = 0;
	for (;;) {
		long now = pm_now_ms();
		double t = MIN(1.0, (now - start) / 220.0);
		t = 1 - (1 - t) * (1 - t);
		pmwl_layer_margin_defer(w, 0, (int)(mr0 + (mr1 - mr0) * t), mb, 0);
		cairo_t *cr = pmwl_begin(w, NULL, NULL);
		cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
		cairo_paint(cr);
		cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
		cairo_save(cr);
		pm_rrect(cr, 0, 0, W, H, 10, 10);
		cairo_clip(cr);
		thumb_draw(cr, img, tw, th, W, H, label_h, path != NULL, video);
		cairo_restore(cr);
		pmwl_end(w, cr);
		if (thumb_done) break;
		if (!inside && now - last_in > (path ? 5000 : 1500)) break;
		PmwEvent ev;
		int got = pmwl_next(&ev, t < 1 ? 12 : 200);
		while (got) {
			if (ev.type == PMW_ENTER) inside = 1;
			else if (ev.type == PMW_LEAVE) { inside = 0; last_in = pm_now_ms(); }
			else if (ev.type == PMW_DOWN && ev.win == w && path) {
				if (ev.button == 1) t_open(NULL);
				else if (ev.button == 3) {
					MenuItem mi[6];
					int nm;
					thumb_menu(video, mi, &nm);
					inside = 1;
					pmwl_menu(w, mi, nm, ev.x - 120, ev.y - 140);
					last_in = pm_now_ms();
					inside = 0;
				}
			}
			got = pmwl_next(&ev, 0);
		}
	}
	pmwl_destroy(w);
}

/* img：要顯示的圖；path：檔案（NULL = 只是拷貝到剪貼簿的提示）；video：畫上播放鍵 */
static void thumbnail(cairo_surface_t *img, const char *path, int video)
{
	snprintf(thumb_path, sizeof thumb_path, "%s", path ? path : "");
	thumb_img = img;
	int iw = img ? cairo_image_surface_get_width(img) : 16, ih = img ? cairo_image_surface_get_height(img) : 9;
	int tw = 220, th = (int)((double)tw * ih / MAX(iw, 1));
	if (th > 220) { th = 220; tw = (int)((double)th * iw / MAX(ih, 1)); }
	if (th < 60) th = 60;
	if (tw < 80) tw = 80;
	int label_h = path ? 0 : 30;
	int W = tw + 8, H = th + 8 + label_h;
	if (native) { thumbnail_wl(img, path, video, tw, th, W, H, label_h); return; }
	Rect m = mons[pmon];
	int x1 = m.x + m.w - W - 22, y = m.y + m.h - H - 22;
	XSetWindowAttributes wa = { .override_redirect = True, .background_pixel = T->menu,
	                            .event_mask = ExposureMask | ButtonPressMask | EnterWindowMask | LeaveWindowMask };
	Window w = pm_round_window(m.x + m.w, y, W, H, CWOverrideRedirect | CWBackPixel | CWEventMask, &wa);
	pm_shape_round(w, W, H, 10, 10);
	XMapRaised(dpy, w);
	long start = pm_now_ms(), last_in = start;
	int inside = 0, fd = ConnectionNumber(dpy);
	thumb_done = 0;
	for (;;) {
		long now = pm_now_ms();
		double t = MIN(1.0, (now - start) / 220.0);
		t = 1 - (1 - t) * (1 - t);
		int x = (int)(m.x + m.w + (x1 - (m.x + m.w)) * t);
		XMoveWindow(dpy, w, x, y);
		Paint p;
		cairo_t *cr = pm_paint_begin(&p, w, W, H);
		thumb_draw(cr, img, tw, th, W, H, label_h, path != NULL, video);
		pm_paint_end(&p, cr, 0, 0);
		XFlush(dpy);
		if (thumb_done) break;
		if (!inside && now - last_in > (path ? 5000 : 1500)) break;
		while (XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			if (clip_event(&ev)) thumb_copied = 0;
			if (ev.type == EnterNotify) inside = 1;
			else if (ev.type == LeaveNotify) { inside = 0; last_in = pm_now_ms(); }
			else if (ev.type == ButtonPress && ev.xbutton.window == w && path) {
				if (ev.xbutton.button == Button1) t_open(NULL);
				else if (ev.xbutton.button == Button3) {
					MenuItem mi[6];
					int nm;
					thumb_menu(video, mi, &nm);
					inside = 1;
					pm_popup(mi, nm, ev.xbutton.x_root - 120, ev.xbutton.y_root - 140);
					last_in = pm_now_ms();
					inside = 0;
				}
			}
		}
		if (thumb_done) break;
		struct pollfd pf = { fd, POLLIN, 0 };
		poll(&pf, 1, t < 1 ? 12 : 200);
	}
	pm_destroy_window(w);
	XFlush(dpy);
}

/* ------------------------------------------------------------------ */
/* 倒數                                                                */
/* ------------------------------------------------------------------ */

static void countdown_draw(cairo_t *cr, int S, int i)
{
	pm_rgba(cr, 0x000000, 1);
	cairo_paint(cr);
	cairo_arc(cr, S / 2.0, S / 2.0, S / 2.0 - 1, 0, 2 * M_PI);
	pm_rgb(cr, 0x2b2b2e);
	cairo_fill(cr);
	char b[8];
	snprintf(b, sizeof b, "%d", i);
	pm_font(cr, 64, 1);
	pm_rgb(cr, 0xffffff);
	pm_text(cr, S / 2.0 - pm_textw(cr, b) / 2, S / 2.0, b);
}

static void countdown(int secs)
{
	if (secs <= 0) return;
	int S = 140;
	if (native) {   /* overlay 層、螢幕中央、不要鍵盤；圓外面透明 */
		PmWl *w = pmwl_layer("pomelo-screenshot-countdown", 3, -1, 0, S, S, 0, 0, 0, 0, -1, 0);
		if (!w) { sleep((unsigned)secs); return; }
		for (int i = secs; i > 0; i--) {
			cairo_t *cr = pmwl_begin(w, NULL, NULL);
			cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
			cairo_paint(cr);
			cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
			cairo_arc(cr, S / 2.0, S / 2.0, S / 2.0, 0, 2 * M_PI);
			cairo_clip(cr);
			countdown_draw(cr, S, i);
			pmwl_end(w, cr);
			PmwEvent ev;
			long until = pm_now_ms() + 1000;
			while (pm_now_ms() < until) pmwl_next(&ev, MAX(1, until - pm_now_ms()));
		}
		pmwl_destroy(w);
		usleep(150000);   /* 等畫面上的倒數真的消失再截 */
		return;
	}
	Rect m = mons[pmon];
	XSetWindowAttributes wa = { .override_redirect = True, .background_pixel = BlackPixel(dpy, scr), .event_mask = ExposureMask };
	Window w = pm_round_window(m.x + (m.w - S) / 2, m.y + (m.h - S) / 2, S, S, CWOverrideRedirect | CWBackPixel | CWEventMask, &wa);
	pm_shape_round(w, S, S, S / 2, S / 2);
	XMapRaised(dpy, w);
	for (int i = secs; i > 0; i--) {
		Paint p;
		cairo_t *cr = pm_paint_begin(&p, w, S, S);
		countdown_draw(cr, S, i);
		pm_paint_end(&p, cr, 0, 0);
		XFlush(dpy);
		sleep(1);
	}
	pm_destroy_window(w);
	XSync(dpy, False);
	usleep(150000);   /* 等畫面上的倒數真的消失再截 */
}

/* ------------------------------------------------------------------ */
/* 選取範圍／點選視窗                                                   */
/* ------------------------------------------------------------------ */

typedef struct { Box b; } WinBox;
static WinBox wins[256];
static int nwins;

/* compositor 寫的 _POMELO_WL_STACK：一般視窗（X 與原生）由上往下的範圍，每個 x y 寬 高。沒有的話回傳 -1 */
static int wl_stack(Box *out, int max)
{
	Display *D = ipc();
	if (!D) return -1;
	Atom type;
	int fmt;
	unsigned long n = 0, after;
	unsigned char *p = NULL;
	if (XGetWindowProperty(D, xroot, XInternAtom(D, "_POMELO_WL_STACK", False), 0, 4 * 64, False, XA_CARDINAL,
	                       &type, &fmt, &n, &after, &p) != Success || !p || type != XA_CARDINAL) { if (p) XFree(p); return -1; }
	long *v = (long *)p;
	int k = 0;
	for (unsigned long i = 0; i + 3 < n && k < max; i += 4) {
		Box b = clip_box((Box){ (int)v[i], (int)v[i + 1], (int)v[i + 2], (int)v[i + 3] });
		if (b.w > 0 && b.h > 0) out[k++] = b;
	}
	XFree(p);
	return k;
}

static void list_windows(Window self)
{
	Window root, parent, *kids = NULL;
	unsigned n = 0;
	nwins = 0;
	Box st[64];
	int ns = wl_stack(st, (int)LEN(st));
	if (ns >= 0) {   /* compositor 給的（上面的在前）；wins[] 是由下往上 */
		for (int i = ns - 1; i >= 0 && nwins < (int)LEN(wins); i--) wins[nwins++].b = st[i];
		return;
	}
	if (native) return;   /* 沒有 XWayland 可問：只能拖曳選取範圍 */
	if (!XQueryTree(dpy, pm_root, &root, &parent, &kids, &n)) return;
	for (unsigned i = 0; i < n && nwins < (int)LEN(wins); i++) {   /* 由下往上 */
		if (kids[i] == self) continue;
		XWindowAttributes wa;
		if (!XGetWindowAttributes(dpy, kids[i], &wa) || wa.map_state != IsViewable || wa.class != InputOutput) continue;
		if (wa.width < 4 || wa.height < 4) continue;
		Box b = clip_box((Box){ wa.x, wa.y, wa.width + 2 * wa.border_width, wa.height + 2 * wa.border_width });
		if (b.w > 0 && b.h > 0 && !(b.w >= sw && b.h >= sh)) wins[nwins++].b = b;
	}
	if (kids) XFree(kids);
}

static int box_at(int x, int y)
{
	for (int i = nwins - 1; i >= 0; i--) {
		Box b = wins[i].b;
		if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h) return i;
	}
	return -1;
}

static int grab_input(Window w, Cursor c)
{
	int kb = 0, ptr = 0;
	for (int i = 0; i < 100 && !(kb && ptr); i++) {   /* 按快捷鍵的那一下，視窗管理員可能還抓著鍵盤 */
		if (!ptr) ptr = XGrabPointer(dpy, w, False, ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
		                             GrabModeAsync, GrabModeAsync, None, c, CurrentTime) == GrabSuccess;
		if (!kb) kb = XGrabKeyboard(dpy, w, True, GrabModeAsync, GrabModeAsync, CurrentTime) == GrabSuccess;
		if (!(kb && ptr)) usleep(10000);
	}
	return kb && ptr;
}

/* 選取畫面的畫法（X 與原生共用；座標都是全域座標，原生的每個螢幕自己 translate）。m：提示放在哪個螢幕 */
static void sel_draw(cairo_t *cr, cairo_surface_t *bright, cairo_surface_t *dim, int win_mode, int hover, int dragging,
                     int sx, int sy, int px, int py, int for_video, Rect m)
{
	cairo_set_source_surface(cr, dim, 0, 0);
	cairo_paint(cr);
	Box sel = { 0, 0, 0, 0 };
	if (win_mode && hover >= 0) sel = wins[hover].b;
	else if (!win_mode && dragging) sel = (Box){ MIN(sx, px), MIN(sy, py), abs(px - sx), abs(py - sy) };
	if (sel.w > 0 && sel.h > 0) {
		cairo_save(cr);
		cairo_rectangle(cr, sel.x, sel.y, sel.w, sel.h);
		cairo_clip(cr);
		cairo_set_source_surface(cr, bright, 0, 0);
		cairo_paint(cr);
		if (win_mode) { pm_rgba(cr, T->sel, 0.25); cairo_paint(cr); }
		cairo_restore(cr);
		cairo_rectangle(cr, sel.x + 0.5, sel.y + 0.5, sel.w - 1, sel.h - 1);
		pm_rgba(cr, win_mode ? T->sel : 0xffffff, 0.95);
		cairo_set_line_width(cr, win_mode ? 2 : 1);
		cairo_stroke(cr);
	}
	/* 游標旁邊：尺寸或座標 */
	char lab[64];
	if (!win_mode && px >= 0) {
		if (dragging) snprintf(lab, sizeof lab, "%d × %d", sel.w, sel.h);
		else snprintf(lab, sizeof lab, "%d, %d", px, py);
		pm_font(cr, 12, 1);
		double tw = pm_textw(cr, lab) + 12, lx = MIN(px + 14, sw - tw - 4), ly = MIN(py + 14, sh - 26);
		pm_rrect(cr, lx, ly, tw, 20, 5, 5);
		pm_rgba(cr, 0x000000, 0.65);
		cairo_fill(cr);
		pm_rgb(cr, 0xffffff);
		pm_text(cr, lx + 6, ly + 10, lab);
	}
	/* 上方提示 */
	const char *hint = for_video == 2 ? _("點一下要錄影的視窗（錄下目前的位置與大小）；Esc 取消")
	                 : win_mode ? _("點一下要截取的視窗；按空白鍵改回拖曳選取；Esc 取消")
	                 : for_video ? _("拖曳選取要錄影的範圍；Esc 取消")
	                             : _("拖曳選取範圍；按空白鍵改成點選視窗；Esc 取消");
	pm_font(cr, 13, 0);
	double hw = pm_textw(cr, hint) + 28, hx = m.x + (m.w - hw) / 2, hy = m.y + 60;
	pm_rrect(cr, hx, hy, hw, 30, 15, 15);
	pm_rgba(cr, 0x000000, 0.6);
	cairo_fill(cr);
	pm_rgb(cr, 0xffffff);
	pm_text(cr, hx + 14, hy + 15, hint);
}

/* 原生 Wayland：每個螢幕一張 overlay 層的全螢幕 layer 視窗（第一張獨佔鍵盤）。畫面是事先拍好的凍結畫面，
 * 所以看到的就是存起來的；座標都是全域座標，每個螢幕的視窗自己加上螢幕的位置 */
static int select_box_wl(Box *out, int start_window, int for_video)
{
	Rect o[16];
	int no = pmwl_outputs(o, (int)LEN(o));
	if (no < 1) return -1;
	PmWl *ws[16];
	unsigned all = PMWL_ANCHOR_TOP | PMWL_ANCHOR_BOTTOM | PMWL_ANCHOR_LEFT | PMWL_ANCHOR_RIGHT;
	int n = 0;
	for (int i = 0; i < no; i++) {
		ws[i] = pmwl_layer("pomelo-screenshot-select", 3, i, all, 0, 0, 0, 0, 0, 0, -1, i == 0 ? 1 : 0);
		if (ws[i]) n++;
	}
	if (n < no) {
		for (int i = 0; i < no; i++) if (ws[i]) pmwl_destroy(ws[i]);
		return -1;
	}
	list_windows(None);
	cairo_surface_t *dim = cairo_image_surface_create(CAIRO_FORMAT_RGB24, sw, sh);
	cairo_t *c = cairo_create(dim);
	cairo_set_source_surface(c, shot, 0, 0);
	cairo_paint(c);
	cairo_set_source_rgba(c, 0, 0, 0, 0.38);
	cairo_paint(c);
	cairo_destroy(c);
	int win_mode = start_window, dragging = 0, sx = 0, sy = 0, px = -100, py = -100, done = 0, result = -1, hover = -1;
	for (int i = 0; i < no; i++) pmwl_cursor(ws[i], win_mode ? PMWL_CURSOR_POINTER : PMWL_CURSOR_CROSSHAIR);
	while (!done) {
		for (int i = 0; i < no; i++) {
			cairo_t *cr = pmwl_begin(ws[i], NULL, NULL);
			cairo_translate(cr, -o[i].x, -o[i].y);
			cairo_save(cr);
			sel_draw(cr, shot, dim, win_mode, hover, dragging, sx, sy, px, py, for_video, o[i]);
			cairo_restore(cr);
			pmwl_end(ws[i], cr);
		}
		PmwEvent ev;
		int got = pmwl_next(&ev, -1);
		while (got && !done) {   /* 排隊的事件一次處理完，只畫最後的位置 */
			int k = -1;
			for (int i = 0; i < no; i++) if (ev.win == ws[i]) k = i;
			int gx = k >= 0 ? o[k].x + ev.x : ev.x, gy = k >= 0 ? o[k].y + ev.y : ev.y;
			switch (ev.type) {
			case PMW_CLOSE: done = 1; break;
			case PMW_ENTER: case PMW_MOTION:
				if (k < 0) break;
				px = gx; py = gy;
				if (win_mode) hover = box_at(px, py);
				break;
			case PMW_DOWN:
				if (k < 0) break;
				if (ev.button == 3) { done = 1; break; }
				if (ev.button != 1) break;
				px = gx; py = gy;
				if (win_mode) {
					hover = box_at(px, py);
					if (hover >= 0) { *out = wins[hover].b; result = 0; done = 1; }
				} else { dragging = 1; sx = px; sy = py; }
				break;
			case PMW_UP:
				if (k < 0 || ev.button != 1 || !dragging) break;
				px = gx; py = gy;
				dragging = 0;
				if (abs(px - sx) >= 4 && abs(py - sy) >= 4) {
					*out = clip_box((Box){ MIN(sx, px), MIN(sy, py), abs(px - sx), abs(py - sy) });
					result = 0;
					done = 1;
				}
				break;
			case PMW_KEY:
				if (ev.key == XK_Escape) done = 1;
				else if (ev.key == XK_space && !ev.x && !for_video && !dragging) {
					win_mode = !win_mode;
					hover = box_at(px, py);
					for (int i = 0; i < no; i++) pmwl_cursor(ws[i], win_mode ? PMWL_CURSOR_POINTER : PMWL_CURSOR_CROSSHAIR);
				}
				break;
			}
			got = done ? 0 : pmwl_next(&ev, 0);
		}
	}
	for (int i = 0; i < no; i++) pmwl_destroy(ws[i]);
	cairo_surface_destroy(dim);
	usleep(100000);   /* 覆蓋層真的消失了再往下（錄影的第一格不要拍到它） */
	return result;
}

/* 回傳 0：選好了（*out）；-1：取消。start_window = 一開始就是點選視窗；for_video：0 截圖、1 錄影範圍、2 錄影視窗 */
static int select_box(Box *out, int start_window, int for_video)
{
	if (native) return select_box_wl(out, start_window, for_video);
	XSetWindowAttributes wa = { .override_redirect = True, .background_pixel = BlackPixel(dpy, scr),
	                            .event_mask = ExposureMask | KeyPressMask };
	Window w = XCreateWindow(dpy, pm_root, 0, 0, (unsigned)sw, (unsigned)sh, 0, CopyFromParent, InputOutput, CopyFromParent,
	                         CWOverrideRedirect | CWBackPixel | CWEventMask, &wa);
	list_windows(w);
	/* 凍結的畫面放到 X 伺服器上：亮的一份、暗的一份，拖曳時只是伺服器內部複製 */
	cairo_surface_t *ws = cairo_xlib_surface_create(dpy, w, DefaultVisual(dpy, scr), sw, sh);
	cairo_surface_t *bright = cairo_surface_create_similar(ws, CAIRO_CONTENT_COLOR, sw, sh);
	cairo_surface_t *dim = cairo_surface_create_similar(ws, CAIRO_CONTENT_COLOR, sw, sh);
	cairo_t *c = cairo_create(bright);
	cairo_set_source_surface(c, shot, 0, 0);
	cairo_paint(c);
	cairo_destroy(c);
	c = cairo_create(dim);
	cairo_set_source_surface(c, shot, 0, 0);
	cairo_paint(c);
	cairo_set_source_rgba(c, 0, 0, 0, 0.38);
	cairo_paint(c);
	cairo_destroy(c);
	cairo_surface_destroy(ws);
	XMapRaised(dpy, w);
	Cursor cross = XCreateFontCursor(dpy, XC_crosshair), hand = XCreateFontCursor(dpy, XC_hand2);
	int win_mode = start_window;
	if (!grab_input(w, win_mode ? hand : cross)) {
		XDestroyWindow(dpy, w);
		cairo_surface_destroy(bright);
		cairo_surface_destroy(dim);
		return -1;
	}
	int dragging = 0, sx = 0, sy = 0, px = 0, py = 0, done = 0, result = -1, hover = -1;
	Window rr, cw;
	int wx, wy;
	unsigned mask;
	XQueryPointer(dpy, pm_root, &rr, &cw, &px, &py, &wx, &wy, &mask);
	hover = box_at(px, py);
	while (!done) {
		/* 畫 */
		Paint p;
		cairo_t *cr = pm_paint_begin(&p, w, sw, sh);
		sel_draw(cr, bright, dim, win_mode, hover, dragging, sx, sy, px, py, for_video, mons[pmon]);
		pm_paint_end(&p, cr, 0, 0);
		XFlush(dpy);

		XEvent ev;
		XNextEvent(dpy, &ev);
		/* 一次把移動事件吃完，只畫最後一個位置 */
		while (ev.type == MotionNotify && XCheckTypedEvent(dpy, MotionNotify, &ev)) ;
		switch (ev.type) {
		case MotionNotify:
			px = ev.xmotion.x_root; py = ev.xmotion.y_root;
			if (win_mode) hover = box_at(px, py);
			break;
		case ButtonPress:
			if (ev.xbutton.button == Button3) { done = 1; break; }
			if (ev.xbutton.button != Button1) break;
			px = ev.xbutton.x_root; py = ev.xbutton.y_root;
			if (win_mode) {
				hover = box_at(px, py);
				if (hover >= 0) { *out = wins[hover].b; result = 0; done = 1; }
			} else { dragging = 1; sx = px; sy = py; }
			break;
		case ButtonRelease:
			if (ev.xbutton.button != Button1 || !dragging) break;
			px = ev.xbutton.x_root; py = ev.xbutton.y_root;
			dragging = 0;
			if (abs(px - sx) >= 4 && abs(py - sy) >= 4) {
				*out = clip_box((Box){ MIN(sx, px), MIN(sy, py), abs(px - sx), abs(py - sy) });
				result = 0;
				done = 1;
			}
			break;
		case KeyPress: {
			KeySym ks = XLookupKeysym(&ev.xkey, 0);
			if (ks == XK_Escape) done = 1;
			else if (ks == XK_space && !for_video && !dragging) {
				win_mode = !win_mode;
				hover = box_at(px, py);
				XChangeActivePointerGrab(dpy, ButtonPressMask | ButtonReleaseMask | PointerMotionMask, win_mode ? hand : cross, CurrentTime);
			}
			break;
		}
		}
	}
	XUngrabKeyboard(dpy, CurrentTime);
	XUngrabPointer(dpy, CurrentTime);
	XDestroyWindow(dpy, w);
	XSync(dpy, False);
	cairo_surface_destroy(bright);
	cairo_surface_destroy(dim);
	return result;
}

/* ------------------------------------------------------------------ */
/* 截圖                                                                */
/* ------------------------------------------------------------------ */

/* 存檔（或只拷貝）並顯示縮圖 */
static int finish_shot(cairo_surface_t *img, int index, int show)
{
	shutter_sound();
	if (clip_mode) {
		if (!clip_own(img)) { fprintf(stderr, "pomelo-screenshot: 無法使用剪貼簿\n"); return 1; }
		if (show) thumbnail(img, NULL, 0);
		clip_serve_forever();
		return 0;
	}
	char path[PATH_MAX];
	new_name(0, index, path, sizeof path, "png");
	if (cairo_surface_write_to_png(img, path) != CAIRO_STATUS_SUCCESS) {
		fprintf(stderr, "pomelo-screenshot: 無法存檔 %s\n", path);
		return 1;
	}
	if (show) {
		thumbnail(img, path, 0);
		if (thumb_copied) clip_serve_forever();
	}
	return 0;
}

static int do_full(void)
{
	countdown(delay_s);
	shot = capture_screen();
	if (!shot) return 1;
	if (nmons <= 1) return finish_shot(shot, 0, 1);
	/* 多個螢幕：每個螢幕一張，最後一張顯示縮圖 */
	int r = 0;
	for (int i = 0; i < nmons; i++) {
		Box b = clip_box((Box){ mons[i].x, mons[i].y, mons[i].w, mons[i].h });
		cairo_surface_t *c = crop(shot, b);
		r |= finish_shot(c, i, i == nmons - 1);
	}
	return r;
}

static int do_area(int start_window)
{
	countdown(delay_s);
	shot = capture_screen();
	if (!shot) return 1;
	Box b;
	if (select_box(&b, start_window, 0)) return 1;
	return finish_shot(crop(shot, b), 0, 1);
}

static int do_window(void)
{
	countdown(delay_s);
	Atom type;
	int fmt;
	unsigned long n = 0, after;
	unsigned char *p = NULL;
	Window active = None;
	if (!native && XGetWindowProperty(dpy, pm_root, XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False), 0, 1, False, XA_WINDOW,
	                       &type, &fmt, &n, &after, &p) == Success && p) {
		if (n) active = *(Window *)p;
		XFree(p);
	}
	Box b, st[1];
	if (wl_stack(st, 1) == 1) { b = st[0]; active = 1; }   /* compositor 的清單：最上面的就是作用中的視窗 */
	else if (native || !active || !window_box(toplevel_of(active), &b)) return do_area(1);   /* 沒有視窗：讓使用者點 */
	shot = capture_screen();
	if (!shot) return 1;
	return finish_shot(crop(shot, b), 0, 1);
}

/* ------------------------------------------------------------------ */
/* 錄影                                                                */
/* ------------------------------------------------------------------ */

/* 正在錄影的 pomelo-screenshot（根視圖屬性 _POMELO_RECORDING = 開始時間, pid） */
static pid_t recording_pid(void)
{
	Atom type;
	int fmt;
	unsigned long n = 0, after;
	unsigned char *p = NULL;
	pid_t pid = 0;
	Display *D = ipc();
	if (!D) return 0;
	if (XGetWindowProperty(D, xroot, a_rec, 0, 2, False, XA_CARDINAL, &type, &fmt, &n, &after, &p) == Success && p) {
		if (n >= 2) pid = (pid_t)((long *)p)[1];
		XFree(p);
	}
	if (pid > 0 && kill(pid, 0) != 0) {   /* 留下來的舊紀錄 */
		XDeleteProperty(D, xroot, a_rec);
		XFlush(D);
		pid = 0;
	}
	return pid;
}

/* sig：SIGTERM 停止、SIGUSR1 暫停／繼續、SIGUSR2 放棄並刪除 */
static int signal_recorder(int sig)
{
	pid_t pid = recording_pid();
	if (pid <= 0) return 1;
	kill(pid, sig);
	return 0;
}

static int stop_recording(void) { return signal_recorder(SIGTERM); }

/* 執行指令取得輸出（不經過 shell） */
static int capture_out(char *const argv[], char *out, size_t n)
{
	int p[2];
	if (pipe(p)) return -1;
	pid_t c = fork();
	if (c == 0) {
		dup2(p[1], 1);
		close(p[0]);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
		execvp(argv[0], argv);
		_exit(127);
	}
	close(p[1]);
	size_t k = 0;
	ssize_t r;
	while (out && k + 1 < n && (r = read(p[0], out + k, n - 1 - k)) > 0) k += (size_t)r;
	if (out) out[k] = 0;
	char junk[4096];
	while (read(p[0], junk, sizeof junk) > 0) ;
	close(p[0]);
	int st = 0;
	waitpid(c, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* ---- 編碼器與輸出格式 ---- */

static char enc_list[65536];
static int enc_loaded;

/* 這個 ffmpeg 有沒有這個編碼器（-encoders 的清單裡找 " 名稱 "） */
static int have_enc(const char *name)
{
	if (!enc_loaded) {
		char *e[] = { "ffmpeg", "-hide_banner", "-encoders", NULL };
		capture_out(e, enc_list, sizeof enc_list);
		enc_loaded = 1;
	}
	char pat[64];
	snprintf(pat, sizeof pat, " %s ", name);
	return strstr(enc_list, pat) != NULL;
}

typedef struct {
	Box b;                       /* 錄影的範圍 */
	int mic, sys, raw, cursor, fps, quality;
	int cam, campos, camsize;    /* 視訊鏡頭小畫面：位置 0 左上 1 右上 2 左下 3 右下；大小 0 小 1 中 2 大 */
	char camdev[160];
	char fmt[8];                 /* 實際的容器：mp4、webm、mkv */
	const char *vc, *ac;         /* 實際的影像、聲音編碼器（ac 為 NULL = 這個容器沒有可用的聲音編碼器） */
	char monitor[256];           /* 電腦聲音的來源（預設輸出裝置的 .monitor） */
} Rec;

/* 依設定與這台電腦的 ffmpeg 決定容器與編碼器；不得已改掉使用者選的格式時，原因寫進 note（沒改 = 空字串）。
 * 沒有 H.264（例如 Fedora、Rocky 的 ffmpeg-free）時，預設輸出改成 WebM（VP9／Opus，自由格式） */
static void rec_pick_codec(Rec *r, char *note, size_t nn)
{
	const char *want = pm_conf_get("record.format", "");
	int h264 = have_enc("libx264") ? 1 : have_enc("libopenh264") ? 2 : 0;
	int vp9 = have_enc("libvpx-vp9"), vp8 = have_enc("libvpx");
	int opus = have_enc("libopus"), vorbis = have_enc("libvorbis");
	note[0] = 0;
	int implicit = !*want;
	if (implicit) want = h264 ? "mp4" : "webm";
	snprintf(r->fmt, sizeof r->fmt, "%s", !strcmp(want, "webm") ? "webm" : !strcmp(want, "mkv") ? "mkv" : "mp4");
	if (!strcmp(r->fmt, "mp4") && !h264) {
		snprintf(note, nn, "%s", vp9 || vp8 ? _("這台電腦的 ffmpeg 沒有 H.264 編碼器，所以改存成 WebM（VP9／Opus）。")
		                                    : _("這台電腦的 ffmpeg 沒有 H.264 編碼器，所以改存成 MKV。"));
		snprintf(r->fmt, sizeof r->fmt, "%s", vp9 || vp8 ? "webm" : "mkv");
	}
	if (!strcmp(r->fmt, "webm") && !vp9 && !vp8) {
		snprintf(note, nn, "%s", _("這台電腦的 ffmpeg 沒有 VP9 編碼器，所以改存成 MKV。"));
		snprintf(r->fmt, sizeof r->fmt, "mkv");
	}
	if (!strcmp(r->fmt, "mp4")) {
		r->vc = h264 == 1 ? "libx264" : "libopenh264";
		r->ac = "aac";
	} else if (!strcmp(r->fmt, "webm")) {
		r->vc = vp9 ? "libvpx-vp9" : "libvpx";
		r->ac = opus ? "libopus" : vorbis ? "libvorbis" : NULL;
	} else {
		r->vc = h264 == 1 ? "libx264" : h264 == 2 ? "libopenh264" : vp9 ? "libvpx-vp9" : vp8 ? "libvpx" : "mpeg4";
		r->ac = opus ? "libopus" : "aac";
	}
	if (!r->ac && (r->mic || r->sys)) {
		snprintf(r->fmt, sizeof r->fmt, "mkv");
		r->ac = "aac";
		snprintf(note, nn, "%s", _("這台電腦的 ffmpeg 沒有 WebM 用的聲音編碼器，所以改存成 MKV。"));
	}
}

/* 解析度 × 每秒格數 × 係數 = 位元率（沒有 CRF 的編碼器用） */
static int rec_bitrate_k(const Rec *r)
{
	static const double bpp[3] = { 0.05, 0.10, 0.20 };
	return (int)MAX(300.0, (double)r->b.w * r->b.h * r->fps * bpp[r->quality] / 1000.0);
}

/* 一段錄影用的 ffmpeg。raw：Wayland 工作階段，畫面由我們從標準輸入餵（rawvideo，每格 BGRx），*in_fd 就是那條管線。
 * 輸出的 mp4 先用分段式（fragmented），這樣中途磁碟滿了或 ffmpeg 被殺掉也還能播；停止時再重新封裝成一般的 mp4 */
static pid_t start_ffmpeg(const Rec *r, const char *out, int *in_fd, const char *logpath, int append)
{
	char size[32], input[64], fr[8], gop[8], crf[8], br[24], abr[16], filt[1024], tmp[256], quality_s[8];
	snprintf(size, sizeof size, "%dx%d", r->b.w, r->b.h);
	const char *disp = getenv("DISPLAY") ? getenv("DISPLAY") : ":0";
	snprintf(input, sizeof input, "%s+%d,%d", disp, r->b.x, r->b.y);
	snprintf(fr, sizeof fr, "%d", r->fps);
	char *argv[96];
	int k = 0, n = 1, mi = -1, si = -1, ci = -1;
	#define A(s) argv[k++] = (char *)(s)
	A("ffmpeg"); A("-hide_banner"); A("-loglevel"); A(getenv("POMELO_REC_LOGLEVEL") ? getenv("POMELO_REC_LOGLEVEL") : "error"); A("-y");
	/* 每個輸入保留自己的絕對時間（不各自歸零）：畫面和聲音開始的時間差就不會被抹掉，音畫才對得上 */
	A("-copyts"); A("-start_at_zero");
	if (r->raw) {   /* 每格的時間用收到的時間（拿畫面慢一點也不會變快轉），輸出再補成固定的每秒格數 */
		A("-f"); A("rawvideo"); A("-pix_fmt"); A("bgr0"); A("-video_size"); A(size);
		A("-use_wallclock_as_timestamps"); A("1"); A("-thread_queue_size"); A("64"); A("-i"); A("pipe:0");
	} else {
		A("-f"); A("x11grab"); A("-draw_mouse"); A(r->cursor ? "1" : "0");
		A("-framerate"); A(fr); A("-video_size"); A(size); A("-thread_queue_size"); A("512"); A("-i"); A(input);
	}
	if (r->mic) { mi = n++; A("-f"); A("pulse"); A("-thread_queue_size"); A("1024"); A("-i"); A("default"); }
	if (r->sys) { si = n++; A("-f"); A("pulse"); A("-thread_queue_size"); A("1024"); A("-i"); A(r->monitor); }
	if (r->cam) {
		ci = n++;
		if (!strncmp(r->camdev, "lavfi:", 6)) {   /* 測試用：用合成的畫面代替鏡頭（例如 lavfi:testsrc2=size=640x480:rate=30） */
			A("-re"); A("-f"); A("lavfi"); A("-i"); A(r->camdev + 6);
		} else {
			A("-f"); A("v4l2"); A("-framerate"); A("30"); A("-video_size"); A("640x480"); A("-use_wallclock_as_timestamps"); A("1");
			A("-thread_queue_size"); A("64"); A("-i"); A(r->camdev);
		}
	}
	/* 影像：固定每秒格數；鏡頭小畫面疊在角落（寬度是錄影範圍的 18%／25%／33%） */
	static const double camw[3] = { 0.18, 0.25, 0.33 };
	if (ci >= 0) {
		int cw = ((int)(r->b.w * camw[r->camsize]) & ~1), m = 20;
		const char *pos[4] = { "%d:%d", "W-w-%d:%d", "%d:H-h-%d", "W-w-%d:H-h-%d" };
		char ps[64];
		snprintf(tmp, sizeof tmp, pos[r->campos & 3], m, m);
		snprintf(ps, sizeof ps, "%s", tmp);
		snprintf(filt, sizeof filt, "[0:v]fps=%s[bg];[%d:v]fps=%s,scale=%d:-2[cam];[bg][cam]overlay=%s:eof_action=pass,format=yuv420p[v]",
		         fr, ci, fr, cw, ps);
	} else snprintf(filt, sizeof filt, "[0:v]fps=%s,format=yuv420p[v]", fr);
	/* 聲音：每一路都補齊開頭（first_pts=0：比畫面晚開始的那一路前面補靜音），混音時才不會因為各路開始的時間不同而錯位 */
	{
		size_t l = strlen(filt);
		if (mi >= 0 && si >= 0)
			snprintf(filt + l, sizeof filt - l, ";[%d:a]aresample=async=1:first_pts=0[a1];[%d:a]aresample=async=1:first_pts=0[a2];[a1][a2]amix=inputs=2:duration=longest[a]", mi, si);
		else if (mi >= 0 || si >= 0)
			snprintf(filt + l, sizeof filt - l, ";[%d:a]aresample=async=1:first_pts=0[a]", mi >= 0 ? mi : si);
	}
	A("-filter_complex"); A(filt); A("-map"); A("[v]");
	if (mi >= 0 || si >= 0) { A("-map"); A("[a]"); }
	/* 影像編碼：品質 0 小檔案、1 標準、2 高畫質 */
	int q = r->quality;
	snprintf(br, sizeof br, "%dk", rec_bitrate_k(r));
	if (!strcmp(r->vc, "libx264")) {
		snprintf(crf, sizeof crf, "%d", q == 0 ? 28 : q == 1 ? 23 : 18);
		A("-c:v"); A("libx264"); A("-preset"); A("veryfast"); A("-crf"); A(crf);
	} else if (!strcmp(r->vc, "libopenh264")) {
		A("-c:v"); A("libopenh264"); A("-b:v"); A(br);
	} else if (!strcmp(r->vc, "libvpx-vp9")) {
		snprintf(crf, sizeof crf, "%d", q == 0 ? 40 : q == 1 ? 33 : 27);
		A("-c:v"); A("libvpx-vp9"); A("-b:v"); A("0"); A("-crf"); A(crf);
		A("-deadline"); A("realtime"); A("-cpu-used"); A("7"); A("-row-mt"); A("1"); A("-threads"); A("4");
	} else if (!strcmp(r->vc, "libvpx")) {
		snprintf(crf, sizeof crf, "%d", q == 0 ? 20 : q == 1 ? 12 : 6);
		A("-c:v"); A("libvpx"); A("-b:v"); A(br); A("-crf"); A(crf); A("-deadline"); A("realtime"); A("-cpu-used"); A("6");
	} else {
		snprintf(quality_s, sizeof quality_s, "%d", q == 0 ? 8 : q == 1 ? 5 : 2);
		A("-c:v"); A("mpeg4"); A("-q:v"); A(quality_s);
	}
	if (mi >= 0 || si >= 0) {
		snprintf(abr, sizeof abr, "%dk", !strcmp(r->ac, "aac") ? (q == 0 ? 96 : q == 1 ? 160 : 256) : (q == 0 ? 64 : q == 1 ? 128 : 192));
		A("-c:a"); A(r->ac); A("-b:a"); A(abr);
	}
	snprintf(gop, sizeof gop, "%d", r->fps * 2);   /* 每 2 秒一個關鍵格：分段式 mp4 最多只會少掉最後 2 秒 */
	A("-g"); A(gop);
	if (!strcmp(r->fmt, "mp4")) { A("-movflags"); A("+frag_keyframe+empty_moov+default_base_moof"); A("-flush_packets"); A("1"); }
	A(out);
	argv[k] = NULL;
	#undef A
	int p[2];
	if (pipe(p)) return -1;
	pid_t c = fork();
	if (c == 0) {
		setsid();
		dup2(p[0], 0);
		close(p[1]);
		if (dpy) close(ConnectionNumber(dpy));
		if (xd) close(ConnectionNumber(xd));
		int lf = open(logpath, O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC), 0600);
		if (lf >= 0) { dup2(lf, 1); dup2(lf, 2); }
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		execvp("ffmpeg", argv);
		_exit(127);
	}
	close(p[0]);
	*in_fd = p[1];
	return c;
}

/* 沒裝 ffmpeg：另開一個小視窗問要不要安裝（用新的行程，介面元件要自己開 X 連線） */
static void ask_install_ffmpeg(void)
{
	char self[PATH_MAX];
	ssize_t k = readlink("/proc/self/exe", self, sizeof self - 1);
	self[k > 0 ? k : 0] = 0;
	char *a[] = { k > 0 ? self : "pomelo-screenshot", "--need-ffmpeg", NULL };
	spawn_argv(a);
}

/* Rocky、RHEL、AlmaLinux：ffmpeg-free 在 EPEL（還要打開 CRB），要先加進來 */
static int rhel_like(void)
{
	char line[256];
	int r = 0;
	FILE *f = fopen("/etc/os-release", "r");
	while (f && fgets(line, sizeof line, f))
		if (!strncmp(line, "ID=", 3)) r = strstr(line, "rocky") || strstr(line, "rhel") || strstr(line, "almalinux") || strstr(line, "centos");
	if (f) fclose(f);
	return r;
}

static void build_need(PmUI *u)
{
	pm_ui_title(u, _("需要安裝 ffmpeg 才能錄影"), NULL);
	pm_ui_note(u, _("ffmpeg 是錄影用的編碼程式，約 30 個套件，不需要 GNOME；截圖不需要它。"));
	if (pm_pkg_kind() == PM_PKG_DNF)
		pm_ui_note(u, rhel_like() ? _("Rocky 上會先加入 EPEL 軟體庫，再安裝免費版的 ffmpeg-free。")
		                          : _("安裝的是免費版的 ffmpeg-free。"));
	pm_ui_group(u, NULL);
	if (pm_ui_button(u, _("安裝 ffmpeg"), _("安裝"))) {
		char full[512], *cmd = pm_pkg_cmdline("install-min", "ffmpeg");   /* apt：ffmpeg；Fedora、Rocky（EPEL）：ffmpeg-free */
		snprintf(full, sizeof full, "%s%s; echo; echo '%s'; read x",
		         rhel_like() ? "sudo dnf install -y epel-release && (sudo crb enable || true) && " : "",
		         cmd ? cmd : "false", _("完成，按 Enter 關閉這個視窗"));
		free(cmd);
		if (fork() == 0) {
			setsid();
			execlp("pomelo-terminal", "pomelo-terminal", "-t", _("安裝"), "-e", "sh", "-c", full, (char *)NULL);
			execlp("x-terminal-emulator", "x-terminal-emulator", "-e", "sh", "-c", full, (char *)NULL);
			_exit(127);
		}
		exit(0);
	}
	if (pm_ui_button(u, _("不用了"), _("取消"))) exit(0);
	pm_ui_end(u);
}

/* ---- 通知與錯誤訊息 ---- */

static void rec_notify(const char *title, const char *body)
{
	if (!pm_have("notify-send")) { fprintf(stderr, "pomelo-screenshot: %s %s\n", title, body ? body : ""); return; }
	char *n[] = { "notify-send", "-a", (char *)_("螢幕錄影"), "-i", "pomelo-screenshot", (char *)title, (char *)(body ? body : ""), NULL };
	spawn_argv(n);
}

/* 把 ffmpeg 的 log 翻成看得懂的一句話 */
static const char *explain_log(const char *logpath)
{
	char buf[16384] = "";
	FILE *f = fopen(logpath, "r");
	if (f) { size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f); }
	if (strstr(buf, "No space left") || strstr(buf, "File too large") || strstr(buf, "Disk quota")) return _("磁碟空間不足（或超過檔案大小的限制）。");
	if (strstr(buf, "Permission denied") || strstr(buf, "Read-only file system")) return _("沒有權限寫入儲存的資料夾。");
	if (strstr(buf, "Input/output error")) return _("寫入檔案時發生錯誤（磁碟或外接裝置有問題？）。");
	if (strstr(buf, "v4l2") || strstr(buf, "/dev/video")) return _("無法使用視訊鏡頭。");
	if (strstr(buf, "pulse") || strstr(buf, "Connection refused") || strstr(buf, "No such entity")) return _("聲音伺服器沒有回應，或找不到麥克風。");
	if (strstr(buf, "Cannot open display") || strstr(buf, "x11grab") || strstr(buf, "Invalid argument")) return _("無法擷取畫面。");
	if (strstr(buf, "Unknown encoder") || strstr(buf, "Unrecognized option") || strstr(buf, "Encoder")) return _("這台電腦的 ffmpeg 缺少需要的編碼器。");
	return _("ffmpeg 意外結束。");
}

/* ffmpeg 的 log 裡有沒有寫入失敗（ffmpeg 遇到寫不進去有時不會馬上結束） */
static int log_disk_error(const char *logpath)
{
	char buf[16384] = "";
	FILE *f = fopen(logpath, "r");
	if (f) { size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f); }
	return strstr(buf, "No space left") || strstr(buf, "File too large") || strstr(buf, "Disk quota");
}

/* 存好的檔案能不能播（用 ffprobe 讀得到長度）；沒有 ffprobe 就當作可以 */
static int video_ok(const char *path)
{
	if (!pm_have("ffprobe")) return 1;
	char out[64] = "";
	char *a[] = { "ffprobe", "-v", "error", "-show_entries", "format=duration", "-of", "csv=p=0", (char *)path, NULL };
	return capture_out(a, out, sizeof out) == 0 && atof(out) > 0.1;
}

static int has_source(void)   /* 有沒有真的麥克風（不是 .monitor） */
{
	char out[8192] = "";
	char *a[] = { "pactl", "list", "short", "sources", NULL };
	if (capture_out(a, out, sizeof out) != 0) return 0;
	for (char *l = strtok(out, "\n"); l; l = strtok(NULL, "\n")) if (!strstr(l, ".monitor")) return 1;
	return 0;
}

static int video_devices(char *first, size_t n)   /* /dev/video* 的數量（第一個寫到 first） */
{
	int c = 0;
	for (int i = 0; i < 16; i++) {
		char p[32];
		snprintf(p, sizeof p, "/dev/video%d", i);
		if (access(p, R_OK | W_OK)) continue;
		if (!c && first) snprintf(first, n, "%s", p);
		c++;
	}
	return c;
}

static long free_mb(const char *dir)
{
	struct statvfs sv;
	if (statvfs(dir, &sv)) return 1 << 20;
	return (long)((unsigned long long)sv.f_bavail * sv.f_frsize >> 20);
}

/* ---- 分段與收尾 ----
 * 每次「開始／繼續」是一段（.名稱.partN.副檔名，放在最後要存的資料夾，隱藏）；停止時合併成一個檔案。
 * 只有一段的 mp4 也重新封裝一次（-c copy，很快）：把分段式 mp4 變成一般的 mp4（開頭有索引，拖曳時間軸才快） */

#define MAX_SEG 200
static char *segs[MAX_SEG];
static int nseg;

static int file_size(const char *p) { struct stat st; return stat(p, &st) ? -1 : (int)MIN(st.st_size, 0x7fffffffL); }

static void seg_path(const char *final, const char *fmt, int idx, char *out, size_t n)
{
	char dir[PATH_MAX], base[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", final);
	char *sl = strrchr(dir, '/');
	snprintf(base, sizeof base, "%s", sl ? sl + 1 : dir);
	if (sl) *sl = 0; else snprintf(dir, sizeof dir, ".");
	char *dot = strrchr(base, '.');
	if (dot) *dot = 0;
	snprintf(out, n, "%s/.%s.part%d.%s", dir, base, idx, fmt);
}

static void segs_remove(void)
{
	for (int i = 0; i < nseg; i++) { if (segs[i]) { unlink(segs[i]); free(segs[i]); segs[i] = NULL; } }
	nseg = 0;
}

/* 合併成 final。回傳 0 成功；1 = 合併失敗，分段改名成 final 的 (分段 N)；-1 = 沒有可用的內容 */
static int segs_finalize(const char *final, const char *fmt, const char *cache)
{
	char *ok[MAX_SEG];
	int n = 0;
	for (int i = 0; i < nseg; i++) if (file_size(segs[i]) > 2048) ok[n++] = segs[i];
	if (!n) { segs_remove(); return -1; }
	char list[PATH_MAX];
	snprintf(list, sizeof list, "%s/screen-record-list.txt", cache);
	FILE *f = fopen(list, "w");
	if (!f) return -1;
	for (int i = 0; i < n; i++) {
		fputs("file '", f);
		for (const char *c = ok[i]; *c; c++) { if (*c == '\'') fputs("'\\''", f); else fputc(*c, f); }
		fputs("'\n", f);
	}
	fclose(f);
	int rc = 1;
	if (n == 1 && strcmp(fmt, "mp4")) {   /* webm、mkv 本來就是邊錄邊寫的完整檔案，改名就好 */
		rc = rename(ok[0], final) == 0 ? 0 : 1;
	} else {
		char tmpout[PATH_MAX];
		snprintf(tmpout, sizeof tmpout, "%s.tmp.%s", final, fmt);
		char *m[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-f", "concat", "-safe", "0", "-i", list, "-c", "copy",
		              NULL, NULL, NULL, NULL };
		int mk = 13;
		if (!strcmp(fmt, "mp4")) { m[mk++] = "-movflags"; m[mk++] = "+faststart"; }   /* 其他格式不需要 faststart */
		m[mk++] = tmpout;
		int r = capture_out(m, NULL, 0);
		if (r == 0 && file_size(tmpout) > 2048 && rename(tmpout, final) == 0) rc = 0;
		else {
			unlink(tmpout);
			if (n == 1 && rename(ok[0], final) == 0) rc = 0;   /* 磁碟滿了無法重新封裝：分段式的 mp4 也能播，直接用 */
		}
	}
	unlink(list);
	if (rc == 0) { segs_remove(); return 0; }
	/* 合併不了：把分段留給使用者（改成看得到的檔名） */
	for (int i = 0; i < n; i++) {
		char np[PATH_MAX];
		snprintf(np, sizeof np, "%.*s (%s %d).%s", (int)(strrchr(final, '.') - final), final, _("分段"), i + 1, fmt);
		rename(ok[i], np);
	}
	for (int i = 0; i < nseg; i++) { if (segs[i]) { unlink(segs[i]); free(segs[i]); segs[i] = NULL; } }
	nseg = 0;
	return 1;
}

/* 讓一段結束：ffmpeg 收到 q（或畫面管線關掉）就會把檔案寫完；等不到就硬關 */
static void seg_stop(pid_t ff, int *in_fd, int raw)
{
	if (raw) { if (*in_fd >= 0) close(*in_fd); *in_fd = -1; kill(ff, SIGINT); }
	else if (*in_fd >= 0 && write(*in_fd, "q\n", 2) < 0) kill(ff, SIGINT);
	long t0 = pm_now_ms();
	while (waitpid(ff, NULL, WNOHANG) != ff) {
		usleep(30000);
		long dt = pm_now_ms() - t0;
		if (dt > 10000) { kill(ff, SIGINT); }
		if (dt > 15000) { kill(ff, SIGKILL); waitpid(ff, NULL, 0); break; }
	}
	if (*in_fd >= 0) close(*in_fd);
	*in_fd = -1;
}

static void rec_publish(long acc_s, int paused)
{
	long info[4] = { (long)time(NULL) - acc_s, (long)getpid(), paused, acc_s };
	Display *D = ipc();
	if (!D) return;
	XChangeProperty(D, xroot, a_rec, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)info, 4);
	XFlush(D);
}

static void feed_frame(const Rec *r, int *in_fd)
{
	cairo_surface_t *f = pmwl_capture(r->b.x, r->b.y, r->b.w, r->b.h, r->cursor);
	if (!f) return;
	unsigned char *d = cairo_image_surface_get_data(f);
	int st = cairo_image_surface_get_stride(f);
	for (int y = 0; y < r->b.h && *in_fd >= 0; y++) {
		const unsigned char *row = d + (size_t)y * st;
		size_t left = (size_t)r->b.w * 4;
		while (left) {
			ssize_t w = write(*in_fd, row, left);
			if (w < 0 && errno == EINTR) continue;
			if (w <= 0) { close(*in_fd); *in_fd = -1; break; }   /* ffmpeg 不見了 */
			row += w; left -= (size_t)w;
		}
	}
	cairo_surface_destroy(f);
}

/* mode：0 整個螢幕、1 選取範圍、2 點選視窗 */
static int do_record(int mode)
{
	if (recording_pid() > 0) return stop_recording();   /* 已經在錄：這次就是停止 */
	if (!pm_have("ffmpeg")) { ask_install_ffmpeg(); return 1; }
	Rec r = { .b = { 0, 0, sw, sh } };
	if (mode) {
		shot = capture_screen();
		if (!shot || select_box(&r.b, mode == 2, mode == 2 ? 2 : 1)) return 1;
	}
	countdown(delay_s);
	r.b.w &= ~1;   /* H.264 的寬高要是偶數 */
	r.b.h &= ~1;
	if (r.b.w < 16 || r.b.h < 16) { rec_notify(_("無法開始錄影"), _("選取的範圍太小。")); return 1; }

	char path[PATH_MAX], logp[PATH_MAX], cache[PATH_MAX], notes[1024] = "", note[256];
	const char *home = getenv("HOME") ? getenv("HOME") : "/tmp";
	snprintf(cache, sizeof cache, "%s/.cache/pomelo", home);
	mkdirs(cache);
	snprintf(logp, sizeof logp, "%s/screen-record.log", cache);
	r.mic = pm_conf_int("record.mic", 0);
	r.sys = pm_conf_int("record.system_audio", 0);
	r.cursor = pm_conf_int("record.cursor", 1);
	r.fps = MAX(5, MIN(60, pm_conf_int("record.fps", 30)));
	r.quality = MAX(0, MIN(2, pm_conf_int("record.quality", 1)));
	r.raw = native || (getenv("WAYLAND_DISPLAY") && pmwl_can_capture());   /* Wayland 工作階段：畫面跟 compositor 拿（x11grab 只錄得到 X 程式） */
	r.campos = pm_conf_int("record.camera_pos", 3);
	r.camsize = MAX(0, MIN(2, pm_conf_int("record.camera_size", 1)));
	char first[160] = "";
	r.cam = pm_conf_int("record.camera", 0);
	snprintf(r.camdev, sizeof r.camdev, "%s", pm_conf_get("record.camera_device", ""));
	if (r.cam && !*r.camdev && !video_devices(first, sizeof first)) {
		r.cam = 0;
		snprintf(notes + strlen(notes), sizeof notes - strlen(notes), "%s\n", _("找不到視訊鏡頭，這次不錄鏡頭畫面。"));
	} else if (r.cam && !*r.camdev) snprintf(r.camdev, sizeof r.camdev, "%s", first);
	/* 麥克風、電腦的聲音：先確認有這個裝置，沒有就不錄那一路並在最後告知 */
	if (r.mic && !has_source()) {
		r.mic = 0;
		snprintf(notes + strlen(notes), sizeof notes - strlen(notes), "%s\n", _("找不到麥克風，這次沒有錄麥克風。"));
	}
	if (r.sys) {
		char *a[] = { "pactl", "get-default-sink", NULL };
		if (capture_out(a, r.monitor, sizeof r.monitor - 16) == 0 && r.monitor[0]) {
			r.monitor[strcspn(r.monitor, "\n")] = 0;
			strcat(r.monitor, ".monitor");
		} else {
			r.sys = 0;
			snprintf(notes + strlen(notes), sizeof notes - strlen(notes), "%s\n", _("找不到聲音輸出裝置，這次沒有錄電腦的聲音。"));
		}
	}
	rec_pick_codec(&r, note, sizeof note);
	if (*note) snprintf(notes + strlen(notes), sizeof notes - strlen(notes), "%s\n", note);

	new_name(1, 0, path, sizeof path, r.fmt);
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", path);
	*strrchr(dir, '/') = 0;
	if (access(dir, W_OK)) { rec_notify(_("無法開始錄影"), _("沒有權限寫入儲存的資料夾。")); return 1; }
	long need_mb = getenv("POMELO_REC_MIN_FREE_MB") ? atol(getenv("POMELO_REC_MIN_FREE_MB")) : 200;   /* 環境變數只給測試用 */
	if (free_mb(dir) < need_mb) { rec_notify(_("無法開始錄影"), _("磁碟空間不足（剩不到 200 MB）。")); return 1; }
	{   /* 記下這次錄影的檔案，選單列的「在檔案中顯示」要用 */
		char cur[PATH_MAX];
		snprintf(cur, sizeof cur, "%s/screen-record.cur", cache);
		FILE *cf = fopen(cur, "w");
		if (cf) { fprintf(cf, "%s\n", path); fclose(cf); }
	}

	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGTERM);
	sigaddset(&mask, SIGINT);
	sigaddset(&mask, SIGHUP);
	sigaddset(&mask, SIGCHLD);
	sigaddset(&mask, SIGUSR1);
	sigaddset(&mask, SIGUSR2);
	sigprocmask(SIG_BLOCK, &mask, NULL);
	int sfd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
	if (r.raw) signal(SIGPIPE, SIG_IGN);   /* ffmpeg 先結束時寫管線不要被訊號結束 */

	/* 狀態：running（有一段 ffmpeg 在錄）／paused。acc_ms = 前面幾段累計錄了多久 */
	int in_fd = -1, running = 0, stopping = 0, discard = 0, degraded = 0, failed = 0;
	pid_t ff = -1;
	long seg_start = 0, acc_ms = 0, last_space = pm_now_ms();
	const char *fail_msg = NULL;
	long frame_ms = 1000 / r.fps, next = pm_now_ms();

	#define START_SEG() do { \
		char sp[PATH_MAX]; \
		seg_path(path, r.fmt, nseg + 1, sp, sizeof sp); \
		unlink(sp); \
		ff = start_ffmpeg(&r, sp, &in_fd, logp, nseg > 0 || degraded); \
		if (ff > 0 && nseg < MAX_SEG) segs[nseg++] = strdup(sp); \
		running = ff > 0; seg_start = pm_now_ms(); next = seg_start; \
	} while (0)

	START_SEG();
	if (!running) { rec_notify(_("無法開始錄影"), _("無法執行 ffmpeg。")); sigprocmask(SIG_UNBLOCK, &mask, NULL); segs_remove(); return 1; }
	rec_publish(0, 0);

	int done = 0;
	while (!done) {
		long now = pm_now_ms();
		struct pollfd p = { sfd, POLLIN, 0 };
		int to = running && r.raw ? (int)MAX(0, next - now) : 500;
		poll(&p, 1, MIN(to, 500));
		struct signalfd_siginfo si;
		while (read(sfd, &si, sizeof si) == (ssize_t)sizeof si) {
			if (si.ssi_signo == SIGCHLD) continue;
			if (si.ssi_signo == SIGUSR1) {   /* 暫停／繼續 */
				if (stopping) continue;
				if (running) {
					seg_stop(ff, &in_fd, r.raw);
					running = 0;
					acc_ms += pm_now_ms() - seg_start;
					rec_publish(acc_ms / 1000, 1);
				} else if (free_mb(dir) < 100) {
					failed = 1; fail_msg = _("磁碟空間不足。"); done = 1;
				} else {
					START_SEG();
					if (!running) { failed = 1; fail_msg = _("無法執行 ffmpeg。"); done = 1; }
					else rec_publish(acc_ms / 1000, 0);
				}
			} else if (!stopping) {   /* 停止（SIGTERM 等）或放棄（SIGUSR2） */
				stopping = 1;
				discard = si.ssi_signo == SIGUSR2;
				done = 1;
			}
		}
		if (done) break;
		if (running && r.raw && pm_now_ms() >= next && in_fd >= 0) {
			next += frame_ms;
			if (next < pm_now_ms()) next = pm_now_ms() + frame_ms;   /* 拿畫面太慢：不要追，跳過 */
			feed_frame(&r, &in_fd);
		}
		if (running && waitpid(ff, NULL, WNOHANG) == ff) {   /* ffmpeg 自己結束了 */
			running = 0;
			if (pm_now_ms() - seg_start < 2500 && !degraded && (r.mic || r.sys || r.cam)) {
				/* 剛開始就結束：多半是聲音或鏡頭有問題，拿掉再試一次 */
				const char *why = explain_log(logp);
				degraded = 1;
				if (r.cam && (strstr(why, "鏡頭") || !(r.mic || r.sys))) {
					r.cam = 0;
					snprintf(notes + strlen(notes), sizeof notes - strlen(notes), "%s\n", _("無法使用視訊鏡頭，這次沒有錄鏡頭畫面。"));
				} else {
					r.mic = r.sys = 0;
					snprintf(notes + strlen(notes), sizeof notes - strlen(notes), "%s\n", _("聲音裝置無法使用，這次沒有錄聲音。"));
				}
				if (nseg > 0) { unlink(segs[nseg - 1]); free(segs[nseg - 1]); segs[--nseg] = NULL; }
				if (in_fd >= 0) { close(in_fd); in_fd = -1; }
				START_SEG();
				if (running) continue;
			}
			if (in_fd >= 0) { close(in_fd); in_fd = -1; }
			acc_ms += pm_now_ms() - seg_start;
			failed = 1;
			fail_msg = explain_log(logp);
			done = 1;
		}
		if (running && pm_now_ms() - last_space > 2000) {   /* 磁碟快滿了：先好好存檔，免得整個檔案壞掉 */
			last_space = pm_now_ms();
			if (free_mb(dir) < 64) { failed = 1; fail_msg = _("磁碟空間快滿了，已自動停止錄影。"); done = 1; }
			else if (log_disk_error(logp)) { failed = 1; fail_msg = _("磁碟空間不足，已停止錄影。"); done = 1; }   /* ffmpeg 寫不進去時不一定會自己結束 */
		}
	}
	if (running) {
		seg_stop(ff, &in_fd, r.raw);
		acc_ms += pm_now_ms() - seg_start;
		running = 0;
	}
	{ Display *D = ipc(); if (D) { XDeleteProperty(D, xroot, a_rec); XFlush(D); } }

	if (discard) {
		segs_remove();
		rec_notify(_("已放棄這段錄影"), _("錄影檔案已刪除。"));
		return 0;
	}
	int fr = segs_finalize(path, r.fmt, cache);
	struct stat st;
	int have = fr >= 0 && !stat(path, &st) && st.st_size > 2048;
	if (have && !video_ok(path)) {   /* 寫到一半就壞了（例如磁碟寫滿）：不要留下播不了的檔案 */
		unlink(path);
		have = 0;
		failed = 1;
		fail_msg = log_disk_error(logp) ? _("磁碟空間不足，錄到的檔案不完整。") : _("錄到的檔案無法播放。");
	}
	if (have && !failed && log_disk_error(logp)) { failed = 1; fail_msg = _("磁碟空間不足，錄影可能不完整。"); }
	if (!have && fr != 1) {   /* 沒有留下任何可用的檔案：不要留下 0 位元組的檔案 */
		unlink(path);
		char body[512];
		snprintf(body, sizeof body, "%s %s", fail_msg ? fail_msg : _("沒有錄到任何畫面。"), notes);
		rec_notify(_("錄影失敗"), body);
		fprintf(stderr, "pomelo-screenshot: 錄影失敗，請看 %s\n", logp);
		return 1;
	}
	shutter_sound();
	if (fr == 1) strncat(notes, _("無法合併暫停前後的片段，已分開存成多個檔案。\n"), sizeof notes - strlen(notes) - 1);
	if (failed) {
		char body[512];
		snprintf(body, sizeof body, "%s%s", fail_msg ? fail_msg : "", have ? _(" 已儲存到目前為止的內容。") : "");
		rec_notify(_("錄影中斷"), body);
	}
	if (*notes) rec_notify(_("錄影的提醒"), notes);

	/* 縮圖：抓影片的一格 */
	char frame[PATH_MAX];
	snprintf(frame, sizeof frame, "%s/screen-record-thumb.png", cache);
	unlink(frame);
	char *t[] = { "ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-ss", "0.3", "-i", path, "-frames:v", "1",
	              "-vf", "scale=440:-1", frame, NULL };
	capture_out(t, NULL, 0);
	cairo_surface_t *img = pm_image_load(frame);
	unlink(frame);
	if (!have) return 1;
	thumbnail(img, path, 1);
	return 0;
}

/* 選單列計時的右鍵選單用：在「檔案」中顯示這次（或最近一次）錄影的資料夾 */
static int reveal_recording(void)
{
	char cur[PATH_MAX], line[PATH_MAX] = "";
	const char *home = getenv("HOME") ? getenv("HOME") : "/tmp";
	snprintf(cur, sizeof cur, "%s/.cache/pomelo/screen-record.cur", home);
	FILE *f = fopen(cur, "r");
	if (f) { if (!fgets(line, sizeof line, f)) line[0] = 0; fclose(f); }
	line[strcspn(line, "\n")] = 0;
	char *sl = strrchr(line, '/');
	if (sl) *sl = 0;
	else user_dir("XDG_VIDEOS_DIR", "Videos", line, sizeof line);
	char *v[] = { pm_have("pomelo-files") ? "pomelo-files" : "pomelo-open", line, NULL };
	spawn_argv(v);
	return 0;
}

/* ------------------------------------------------------------------ */
/* 工具列（Super+Shift+5）                                              */
/* ------------------------------------------------------------------ */

enum { T_FULL, T_WINDOW, T_AREA, T_REC, T_REC_WIN, T_REC_AREA, T_OPTIONS, T_CLOSE, T_N };
static const char *tb_labels[T_N] = { N_("整個螢幕"), N_("視窗"), N_("選取範圍"), N_("錄製整個螢幕"), N_("錄製視窗"), N_("錄製選取範圍"), N_("選項"), "" };

static void draw_tool_icon(cairo_t *cr, int kind, double cx, double cy, unsigned fg)
{
	pm_rgb(cr, fg);
	cairo_set_line_width(cr, 1.6);
	double w = 26, h = 18;
	if (kind == T_FULL || kind == T_REC) {
		pm_rrect(cr, cx - w / 2, cy - h / 2, w, h, 3, 3);
		cairo_stroke(cr);
		cairo_rectangle(cr, cx - w / 2 + 3, cy - h / 2 + 3, w - 6, h - 6);
		pm_rgba(cr, fg, 0.35);
		cairo_fill(cr);
	} else if (kind == T_WINDOW || kind == T_REC_WIN) {
		pm_rrect(cr, cx - w / 2, cy - h / 2, w, h, 3, 3);
		cairo_stroke(cr);
		cairo_move_to(cr, cx - w / 2, cy - h / 2 + 5);
		cairo_line_to(cr, cx + w / 2, cy - h / 2 + 5);
		cairo_stroke(cr);
	} else if (kind == T_AREA || kind == T_REC_AREA) {
		double d[] = { 3, 2.5 };
		cairo_set_dash(cr, d, 2, 0);
		cairo_rectangle(cr, cx - w / 2, cy - h / 2, w, h);
		cairo_stroke(cr);
		cairo_set_dash(cr, NULL, 0, 0);
	}
	if (kind == T_REC || kind == T_REC_WIN || kind == T_REC_AREA) {
		cairo_arc(cr, cx + w / 2 - 1, cy + h / 2 - 1, 5, 0, 2 * M_PI);
		pm_rgb(cr, 0xff3b30);
		cairo_fill(cr);
	}
	if (kind == T_CLOSE) {
		cairo_arc(cr, cx, cy, 10, 0, 2 * M_PI);
		pm_rgba(cr, fg, 0.18);
		cairo_fill(cr);
		pm_rgb(cr, fg);
		cairo_move_to(cr, cx - 4, cy - 4); cairo_line_to(cr, cx + 4, cy + 4);
		cairo_move_to(cr, cx + 4, cy - 4); cairo_line_to(cr, cx - 4, cy + 4);
		cairo_stroke(cr);
	}
}

/* ------------------------------------------------------------------ */
/* 選項視窗（--options；工具列的「選項」會開它）                          */
/* ------------------------------------------------------------------ */

static int o_loc, o_timer, o_fps, o_fmt, o_q, o_cam, o_pos, o_size, o_mic, o_sys, o_cur, o_snd, o_init, o_ncam;

static void options_load(void)
{
	const char *loc = pm_conf_get("capture.location", "pictures");
	o_loc = !strcmp(loc, "desktop") ? 1 : !strcmp(loc, "documents") ? 2 : 0;
	int t = pm_conf_int("capture.timer", 0);
	o_timer = t >= 10 ? 2 : t >= 5 ? 1 : 0;
	int f = pm_conf_int("record.fps", 30);
	o_fps = f <= 15 ? 0 : f <= 30 ? 1 : 2;
	const char *fm = pm_conf_get("record.format", "");
	o_fmt = !*fm ? 0 : !strcmp(fm, "webm") ? 2 : !strcmp(fm, "mkv") ? 3 : 1;   /* 0 自動、1 MP4、2 WebM、3 MKV */
	o_q = MAX(0, MIN(2, pm_conf_int("record.quality", 1)));
	o_cam = pm_conf_int("record.camera", 0);
	o_pos = MAX(0, MIN(3, pm_conf_int("record.camera_pos", 3)));
	o_size = MAX(0, MIN(2, pm_conf_int("record.camera_size", 1)));
	o_mic = pm_conf_int("record.mic", 0);
	o_sys = pm_conf_int("record.system_audio", 0);
	o_cur = pm_conf_int("record.cursor", 1);
	o_snd = pm_conf_int("capture.sound", 1);
	o_ncam = video_devices(NULL, 0) + (*pm_conf_get("record.camera_device", "") ? 1 : 0);
	o_init = 1;
}

static void build_options(PmUI *u)
{
	if (!o_init) options_load();
	static const char *loc_s[] = { N_("圖片／影片"), N_("桌面"), N_("文件") };
	static const char *timer_s[] = { N_("不倒數"), N_("5 秒"), N_("10 秒") };
	static const char *fps_s[] = { "15", "30", "60" };
	static const char *fmt_s[] = { N_("自動"), "MP4", "WebM", "MKV" };
	static const char *q_s[] = { N_("小檔案"), N_("標準"), N_("高畫質") };
	static const char *pos_s[] = { N_("左上"), N_("右上"), N_("左下"), N_("右下") };
	static const char *size_s[] = { N_("小"), N_("中"), N_("大") };
	const char *loc_t[3], *timer_t[3], *fmt_t[4], *q_t[3], *pos_t[4], *size_t_[3];
	for (int i = 0; i < 3; i++) { loc_t[i] = _(loc_s[i]); timer_t[i] = _(timer_s[i]); q_t[i] = _(q_s[i]); size_t_[i] = _(size_s[i]); }
	for (int i = 0; i < 4; i++) { fmt_t[i] = _(fmt_s[i]); pos_t[i] = _(pos_s[i]); }
	pm_ui_title(u, _("截圖與錄影選項"), NULL);
	pm_ui_group(u, _("一般"));
	if (pm_ui_segment(u, _("儲存位置"), loc_t, 3, &o_loc)) pm_conf_set("capture.location", o_loc == 1 ? "desktop" : o_loc == 2 ? "documents" : "pictures");
	if (pm_ui_segment(u, _("倒數"), timer_t, 3, &o_timer)) pm_conf_set_int("capture.timer", o_timer * 5);
	if (pm_ui_switch(u, _("截圖時播放快門聲"), &o_snd)) pm_conf_set_int("capture.sound", o_snd);
	pm_ui_end(u);
	pm_ui_group(u, _("錄影的畫面與聲音"));
	if (pm_ui_switch(u, _("顯示滑鼠游標"), &o_cur)) pm_conf_set_int("record.cursor", o_cur);
	if (pm_ui_switch(u, _("錄下麥克風"), &o_mic)) pm_conf_set_int("record.mic", o_mic);
	if (pm_ui_switch(u, _("錄下電腦的聲音"), &o_sys)) pm_conf_set_int("record.system_audio", o_sys);
	if (pm_ui_segment(u, _("每秒格數"), fps_s, 3, &o_fps)) pm_conf_set_int("record.fps", o_fps == 0 ? 15 : o_fps == 1 ? 30 : 60);
	pm_ui_end(u);
	pm_ui_group(u, _("輸出"));
	if (pm_ui_segment(u, _("檔案格式"), fmt_t, 4, &o_fmt)) pm_conf_set("record.format", o_fmt == 1 ? "mp4" : o_fmt == 2 ? "webm" : o_fmt == 3 ? "mkv" : "");
	if (pm_ui_segment(u, _("品質"), q_t, 3, &o_q)) pm_conf_set_int("record.quality", o_q);
	pm_ui_end(u);
	if (pm_have("ffmpeg")) {
		Rec r = { 0 };
		char note[256];
		rec_pick_codec(&r, note, sizeof note);
		char msg[512];
		snprintf(msg, sizeof msg, _("目前會存成 %s（%s）。%s"), r.fmt, r.vc, note);
		pm_ui_note(u, msg);
	} else pm_ui_note(u, _("尚未安裝 ffmpeg；第一次錄影時會詢問是否安裝。"));
	pm_ui_space(u, 6);
	if (o_ncam) {
		pm_ui_group(u, _("視訊鏡頭小畫面"));
		if (pm_ui_switch(u, _("錄影時顯示視訊鏡頭"), &o_cam)) pm_conf_set_int("record.camera", o_cam);
		if (o_cam) {
			if (pm_ui_segment(u, _("位置"), pos_t, 4, &o_pos)) pm_conf_set_int("record.camera_pos", o_pos);
			if (pm_ui_segment(u, _("大小"), size_t_, 3, &o_size)) pm_conf_set_int("record.camera_size", o_size);
		}
		pm_ui_end(u);
	}
}

/* 工具列的畫法（X 與原生共用） */
static void toolbar_draw(cairo_t *cr, int W, int H, const int *xs, const int *ws_, int hover)
{
	pm_rgb(cr, pm_dark ? 0x2b2b2e : 0xf4f4f6);
	cairo_paint(cr);
	unsigned fg = pm_dark ? 0xffffff : 0x1d1d1f;
	for (int i = 0; i < T_N; i++) {
		double cx = xs[i] + ws_[i] / 2.0;
		if (i == hover) {
			pm_rrect(cr, xs[i], 6, ws_[i], H - 12, 9, 9);
			pm_rgba(cr, fg, 0.10);
			cairo_fill(cr);
		}
		if (i == T_OPTIONS) {
			pm_font(cr, 13, 0);
			pm_rgb(cr, fg);
			const char *o = _(tb_labels[i]);
			double tw = pm_textw(cr, o);
			pm_text(cr, cx - tw / 2 - 5, H / 2.0, o);
			cairo_set_line_width(cr, 1.4);
			cairo_move_to(cr, cx + tw / 2 + 1, H / 2.0 - 2);
			cairo_line_to(cr, cx + tw / 2 + 5, H / 2.0 + 2);
			cairo_line_to(cr, cx + tw / 2 + 9, H / 2.0 - 2);
			cairo_stroke(cr);
			continue;
		}
		draw_tool_icon(cr, i, cx, i == T_CLOSE ? H / 2.0 : 28, fg);
		if (i != T_CLOSE) {
			pm_font(cr, 11, 0);
			pm_rgba(cr, fg, 0.85);
			const char *l = _(tb_labels[i]);
			char el[64];
			pm_ellipsize(cr, l, ws_[i] - 6, el, sizeof el);
			pm_text(cr, cx - pm_textw(cr, el) / 2, 56, el);
		}
	}
	/* 分隔線 */
	pm_rgba(cr, fg, 0.15);
	cairo_rectangle(cr, xs[T_REC] - 10, 14, 1, H - 28);
	cairo_rectangle(cr, xs[T_OPTIONS] - 10, 14, 1, H - 28);
	cairo_fill(cr);
	pm_rrect(cr, 0.5, 0.5, W - 1, H - 1, 14, 14);
	pm_rgba(cr, 0x000000, 0.25);
	cairo_set_line_width(cr, 1);
	cairo_stroke(cr);
}

/* 工具列的尺寸：每個按鈕的 x 與寬，傳回整個寬度 */
static int toolbar_layout(int *xs, int *ws_)
{
	int bw = 96, gap = 6, W = 0;
	for (int i = 0; i < T_N; i++) {
		ws_[i] = i == T_CLOSE ? 44 : i == T_OPTIONS ? 70 : bw;
		W += ws_[i] + (i ? gap : 0) + ((i == T_REC || i == T_OPTIONS) ? 14 : 0);
	}
	W += 20;
	int x0 = 10;
	for (int i = 0; i < T_N; i++) {
		if (i == T_REC || i == T_OPTIONS) x0 += 14;
		xs[i] = x0;
		x0 += ws_[i] + gap;
	}
	return W;
}

/* 原生 Wayland：overlay 層、螢幕下方置中、獨佔鍵盤（Esc 關閉、Enter＝整個螢幕）；圓角外面透明 */
static int toolbar_wl(void)
{
	int xs[T_N], ws_[T_N], H = 76;
	int W = toolbar_layout(xs, ws_);
	PmWl *w = pmwl_layer("pomelo-screenshot-toolbar", 3, -1, PMWL_ANCHOR_BOTTOM, W, H, 0, 0, 130, 0, -1, 1);
	if (!w) return -1;
	int hover = -1, result = -2;
	while (result == -2) {
		cairo_t *cr = pmwl_begin(w, NULL, NULL);
		cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
		cairo_paint(cr);
		cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
		cairo_save(cr);
		pm_rrect(cr, 0, 0, W, H, 14, 14);
		cairo_clip(cr);
		toolbar_draw(cr, W, H, xs, ws_, hover);
		cairo_restore(cr);
		pmwl_end(w, cr);
		PmwEvent ev;
		if (!pmwl_next(&ev, -1)) break;
		int hit = -1;
		if (ev.type == PMW_MOTION || ev.type == PMW_DOWN)
			for (int i = 0; i < T_N; i++) if (ev.x >= xs[i] && ev.x < xs[i] + ws_[i] && ev.y >= 0 && ev.y < H) hit = i;
		if (ev.type == PMW_MOTION) { hover = hit; pmwl_cursor(w, hit >= 0 ? PMWL_CURSOR_POINTER : PMWL_CURSOR_DEFAULT); }
		else if (ev.type == PMW_LEAVE) hover = -1;
		else if (ev.type == PMW_DOWN && ev.button == 1) {
			if (hit == T_CLOSE) result = -1;
			else if (hit >= 0) result = hit;
		} else if (ev.type == PMW_KEY) {
			if (ev.key == XK_Escape) result = -1;
			else if (ev.key == XK_Return || ev.key == XK_KP_Enter) result = T_FULL;
		} else if (ev.type == PMW_CLOSE) result = -1;
	}
	pmwl_destroy(w);
	usleep(120000);   /* 工具列真的從畫面上消失了再截 */
	return result;
}

/* 回傳選到的動作，-1 = 關掉 */
static int toolbar(void)
{
	if (native) return toolbar_wl();
	Rect m = mons[pmon];
	int xs[T_N], ws_[T_N], H = 76;
	int W = toolbar_layout(xs, ws_);
	XSetWindowAttributes wa = { .override_redirect = True, .background_pixel = T->menu,
	                            .event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask | KeyPressMask | LeaveWindowMask };
	Window w = pm_round_window(m.x + (m.w - W) / 2, m.y + m.h - H - 130, W, H, CWOverrideRedirect | CWBackPixel | CWEventMask, &wa);
	pm_shape_round(w, W, H, 14, 14);
	XMapRaised(dpy, w);
	XSync(dpy, False);
	for (int i = 0; i < 50 && XGrabKeyboard(dpy, w, True, GrabModeAsync, GrabModeAsync, CurrentTime) != GrabSuccess; i++) usleep(10000);
	int hover = -1, result = -2;
	while (result == -2) {
		Paint p;
		cairo_t *cr = pm_paint_begin(&p, w, W, H);
		toolbar_draw(cr, W, H, xs, ws_, hover);
		pm_paint_end(&p, cr, 0, 0);
		XFlush(dpy);

		XEvent ev;
		XNextEvent(dpy, &ev);
		int hit = -1;
		if (ev.type == MotionNotify || ev.type == ButtonPress || ev.type == ButtonRelease) {
			int ex = ev.type == MotionNotify ? ev.xmotion.x : ev.xbutton.x, ey = ev.type == MotionNotify ? ev.xmotion.y : ev.xbutton.y;
			for (int i = 0; i < T_N; i++) if (ex >= xs[i] && ex < xs[i] + ws_[i] && ey >= 0 && ey < H) hit = i;
		}
		if (ev.type == MotionNotify) hover = hit;
		else if (ev.type == LeaveNotify) hover = -1;
		else if (ev.type == ButtonPress && ev.xbutton.button == Button1) {
			if (hit == T_CLOSE) result = -1;
			else if (hit >= 0) result = hit;
		} else if (ev.type == KeyPress) {
			KeySym ks = XLookupKeysym(&ev.xkey, 0);
			if (ks == XK_Escape) result = -1;
			else if (ks == XK_Return || ks == XK_KP_Enter) result = T_FULL;
		}
	}
	XUngrabKeyboard(dpy, CurrentTime);
	pm_destroy_window(w);
	XSync(dpy, False);
	usleep(120000);   /* 工具列真的從畫面上消失了再截 */
	return result;
}

/* ------------------------------------------------------------------ */

static cairo_surface_t *icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	/* 灰色圓角方塊上一個相機觀景窗的四個角＋紅點 */
	pm_rrect(cr, 8, 8, 112, 112, 26, 26);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 8, 0, 120);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.36, 0.38, 0.42);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.20, 0.21, 0.24);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_set_line_width(cr, 7);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	double a = 30, b = 98, l = 18;
	cairo_move_to(cr, a, a + l); cairo_line_to(cr, a, a); cairo_line_to(cr, a + l, a);
	cairo_move_to(cr, b - l, a); cairo_line_to(cr, b, a); cairo_line_to(cr, b, a + l);
	cairo_move_to(cr, b, b - l); cairo_line_to(cr, b, b); cairo_line_to(cr, b - l, b);
	cairo_move_to(cr, a + l, b); cairo_line_to(cr, a, b); cairo_line_to(cr, a, b - l);
	cairo_stroke(cr);
	cairo_arc(cr, 64, 64, 13, 0, 2 * M_PI);
	cairo_set_source_rgb(cr, 1.0, 0.23, 0.19);
	cairo_fill(cr);
	cairo_destroy(cr);
	return s;
}

static void usage(void)
{
	puts(_("用法：pomelo-screenshot [--full | --area | --window | --record | --record-area | --record-window | --pause | --discard | --stop | --options] [--clipboard] [--delay 秒]"));
	puts(_("      不加參數 = 截圖與錄影工具列"));
}

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	setlocale(LC_ALL, "");
	pm_conf_load();
	/* Wayland 工作階段（POMELO_BACKEND=x11 可強制走 X）：原生視窗，不開 X 連線（錄影狀態與視窗清單的 IPC 才臨時連 XWayland） */
	native = pmwl_connect();
	if (native) pm_ui_native = 1;
	if (argc > 1 && !strcmp(argv[1], "--need-ffmpeg"))
		return pm_ui_run(_("螢幕錄影"), "pomelo-screenshot", 460, 260, build_need, NULL, 0, icon);
	if (argc > 1 && !strcmp(argv[1], "--options"))
		return pm_ui_run(_("截圖與錄影選項"), "pomelo-screenshot", 460, 800, build_options, NULL, 0, icon);
	enum { M_TOOLBAR, M_FULL, M_AREA, M_WINDOW, M_REC, M_REC_AREA, M_REC_WIN, M_STOP, M_PAUSE, M_DISCARD, M_REVEAL } mode = M_TOOLBAR;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--full")) mode = M_FULL;
		else if (!strcmp(a, "--area")) mode = M_AREA;
		else if (!strcmp(a, "--window")) mode = M_WINDOW;
		else if (!strcmp(a, "--record")) mode = M_REC;
		else if (!strcmp(a, "--record-area")) mode = M_REC_AREA;
		else if (!strcmp(a, "--record-window")) mode = M_REC_WIN;
		else if (!strcmp(a, "--pause") || !strcmp(a, "--resume")) mode = M_PAUSE;
		else if (!strcmp(a, "--discard")) mode = M_DISCARD;
		else if (!strcmp(a, "--reveal")) mode = M_REVEAL;
		else if (!strcmp(a, "--stop")) mode = M_STOP;
		else if (!strcmp(a, "--clipboard") || !strcmp(a, "-c")) clip_mode = 1;
		else if (!strcmp(a, "--delay") && i + 1 < argc) delay_s = atoi(argv[++i]);
		else { usage(); return strcmp(a, "--help") && strcmp(a, "-h") ? 2 : 0; }
	}
	if (!native) {
		if (!(dpy = XOpenDisplay(NULL))) { fprintf(stderr, "pomelo-screenshot: %s\n", _("無法開啟 X display")); return 1; }
		XSetErrorHandler(xerror);
	}
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), 13, pm_conf_int("appearance.dark", 0),
	        pm_conf_get("appearance.icon_theme", "Yaru"));
	pm_set_theme(pm_dark, pm_conf_color("appearance.accent", 0));
	if (native) {   /* 螢幕：全部螢幕的外框（截圖的座標範圍）；游標在哪個螢幕不知道，layer 視窗交給 compositor 決定 */
		nmons = pmwl_outputs(mons, (int)LEN(mons));
		if (nmons < 1) { mons[0] = (Rect){ 0, 0, 1280, 720 }; nmons = 1; }
		sw = sh = 0;
		for (int i = 0; i < nmons; i++) { sw = MAX(sw, mons[i].x + mons[i].w); sh = MAX(sh, mons[i].y + mons[i].h); }
		pmon = 0;
	} else {
		pm_update_monitors();
		pmon = pm_pointer_mon();
		a_rec = XInternAtom(dpy, "_POMELO_RECORDING", False);
		a_clip = XInternAtom(dpy, "CLIPBOARD", False);
		a_targets = XInternAtom(dpy, "TARGETS", False);
		a_png = XInternAtom(dpy, "image/png", False);
	}
	signal(SIGPIPE, SIG_IGN);
	if (delay_s < 0) delay_s = mode == M_STOP ? 0 : pm_conf_int("capture.timer", 0);
	if (mode == M_STOP) return stop_recording();
	if (mode == M_PAUSE) return signal_recorder(SIGUSR1);
	if (mode == M_DISCARD) return signal_recorder(SIGUSR2);
	if (mode == M_REVEAL) return reveal_recording();
	if (mode == M_TOOLBAR) {
		if (recording_pid() > 0) return stop_recording();   /* 錄影中再按 Super+Shift+5：停止 */
		int t = toolbar();
		while (t == T_OPTIONS) {   /* 選項在另一個視窗；關掉之後回到工具列 */
			char self[PATH_MAX];
			ssize_t k = readlink("/proc/self/exe", self, sizeof self - 1);
			self[k > 0 ? k : 0] = 0;
			pid_t c = fork();
			if (c == 0) {
				if (dpy) close(ConnectionNumber(dpy));
				execl(k > 0 ? self : "pomelo-screenshot", "pomelo-screenshot", "--options", (char *)NULL);
				_exit(127);
			}
			if (c > 0) waitpid(c, NULL, 0);
			pm_conf_load();
			t = toolbar();
		}
		delay_s = pm_conf_int("capture.timer", 0);
		switch (t) {
		case T_FULL: mode = M_FULL; break;
		case T_WINDOW: return do_area(1);
		case T_AREA: mode = M_AREA; break;
		case T_REC: mode = M_REC; break;
		case T_REC_WIN: mode = M_REC_WIN; break;
		case T_REC_AREA: mode = M_REC_AREA; break;
		default: return 0;
		}
	}
	switch (mode) {
	case M_FULL: return do_full();
	case M_AREA: return do_area(0);
	case M_WINDOW: return do_window();
	case M_REC: return do_record(0);
	case M_REC_AREA: return do_record(1);
	case M_REC_WIN: return do_record(2);
	default: return 0;
	}
}
