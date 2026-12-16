/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-paint — Pomelo 繪圖
 *
 * 簡單的點陣繪圖：鉛筆、筆刷、噴槍、橡皮擦、油漆桶、取色、文字、直線、箭頭、矩形、圓角矩形、橢圓；
 * 矩形選取（拖曳移動、拉右下角縮放、拷貝、剪下、貼上、刪除、裁切）；旋轉、翻轉、調整大小、畫布大小、反轉色彩；
 * 復原／重做；縮放檢視。開檔：PNG、JPEG、GIF（第一格）、WebP、BMP、PNM，有裝 libheif 時還有 HEIC、AVIF
 * （解碼跟看圖共用 pomelo-viewer/formats.c）；存檔：PNG、JPEG、BMP（看副檔名）。
 *
 * 用法：pomelo-paint [圖片]
 *
 * 快捷鍵：Ctrl+N 新增、Ctrl+O 開啟、Ctrl+S 儲存、Ctrl+Shift+S 另存新檔、Ctrl+Z 復原、Ctrl+Y／Ctrl+Shift+Z 重做、
 * Ctrl+X／C／V 剪下／拷貝／貼上（剪貼簿是 PNG 圖片）、Ctrl+A 全選、Delete 刪除選取範圍、Ctrl+Shift+X 裁切、
 * Ctrl+R 調整大小、Ctrl+E 畫布大小、Ctrl+Shift+I 反轉色彩、Ctrl++／- 放大縮小、Ctrl+0 符合視窗、Ctrl+1 實際大小；
 * Ctrl+滾輪 縮放、Shift+滾輪 左右捲動、中鍵或按住空白鍵拖曳 移動畫面。
 * 工具：S 選取、P 鉛筆、B 筆刷、A 噴槍、E 橡皮擦、F 油漆桶、I 取色、T 文字、L 直線、W 箭頭、R 矩形、O 橢圓；
 * [ ] 調整粗細、X 對調前景色與背景色。按住 Shift：直線鎖 45°、矩形與橢圓變正方形與圓。右鍵用背景色畫。
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <pomelo-wl.h>
#include <pomelo-dnd.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/select.h>
#include <X11/XKBlib.h>

/* 圖片解碼跟看圖共用（Makefile 的 -I../pomelo-viewer）；裡面有些看圖才用得到的函式 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "formats.c"
#pragma GCC diagnostic pop
#include "ops.c"

#define MENU_H 30
#define TB_H 52
#define BAR_H 40
#define ST_H 28
#define MARGIN 14
#define HANDLE 8

/* ------------------------------------------------------------------ */
/* 狀態                                                                */
/* ------------------------------------------------------------------ */

enum { T_SELECT, T_PENCIL, T_BRUSH, T_SPRAY, T_ERASER, T_FILL, T_PICK, T_TEXT, T_LINE, T_ARROW, T_RECT, T_RRECT, T_ELLIPSE, NTOOLS };
static const char *tool_names[NTOOLS] = { N_("選取"), N_("鉛筆"), N_("筆刷"), N_("噴槍"), N_("橡皮擦"), N_("油漆桶"), N_("取色"),
                                           N_("文字"), N_("直線"), N_("箭頭"), N_("矩形"), N_("圓角矩形"), N_("橢圓") };
static const char tool_keys[NTOOLS] = { 's', 'p', 'b', 'a', 'e', 'f', 'i', 't', 'l', 'w', 'r', 0, 'o' };
static int is_shape(int t) { return t == T_RECT || t == T_RRECT || t == T_ELLIPSE; }

static Window win;
static PmWl *wl;   /* 原生 Wayland 的視窗（NULL＝X11） */
static int W = 1100, H = 760;
/* 視窗目前的畫面：被別的視窗（例如走過去的小柚）蓋住再露出來時直接貼回去，不用整個重畫 */
static Pixmap back;
static cairo_surface_t *back_s;
static int back_w, back_h;
static XIM xim;
static XIC xic;
static int focused, ime_on;
static Atom a_delete, a_clipboard, a_targets, a_png, a_incr, a_paste, a_netname, a_utf8;
static unsigned col_text, col_dim, col_bar, col_line, col_canvas, col_field;
static Cursor cur_cross, cur_move, cur_size, cur_text, cur_arrow, cur_hand, cur_now;
static int dirty = 1;
static char toast[300];
static long toast_until;

/* 圖 */
static cairo_surface_t *img;
static int iw, ih, alpha_img;          /* alpha_img：有透明的部分（畫棋盤格） */
static char path[PATH_MAX];
static int modified;
static long img_ver;

/* 檢視 */
static double zoom = 1, scx, scy;
static int show_grid = 1;
static cairo_surface_t *small;          /* 縮小顯示時預先縮好的圖（看 img_ver） */
static double small_zoom;
static long small_ver = -1;

/* 工具與顏色 */
static int tool = T_BRUSH, prev_tool = T_BRUSH;
static const int widths[] = { 1, 2, 3, 5, 8, 12, 20, 32 };
static int width_i = 2, fillmode;      /* fillmode：0 外框、1 填滿、2 外框＋填滿（填背景色） */
static unsigned fg = 0x000000, bg = 0xffffff;
static const int text_sizes[] = { 10, 12, 14, 18, 24, 32, 48, 64, 96, 144 };
static int text_size = 24, text_bold;
static const unsigned palette[20] = {
	0x000000, 0x7f7f7f, 0x8b1a1a, 0xe53935, 0xfb8c00, 0xfdd835, 0x43a047, 0x00acc1, 0x1e88e5, 0x8e24aa,
	0xffffff, 0xc7c7c7, 0x8d6e63, 0xf8bbd0, 0xffca28, 0xfff59d, 0xaed581, 0x80deea, 0x90caf9, 0xce93d8,
};
static unsigned custom[8];
static int ncustom;

/* 正在畫 */
static int drawing, draw_btn, panning, space_down;
static double ax, ay, lx, ly, cxp, cyp;  /* 起點、上一點、目前（圖的座標） */
static int dx0, dy0, dx1, dy1;          /* 這一筆改到的範圍 */
static double pan_x, pan_y, pan_sx, pan_sy;
static long spray_next;
static int crsz, crsz_w, crsz_h;        /* 拖曳畫布右下角改大小 */
static int sbdrag;                      /* 拖曳捲軸：1 橫、2 直 */
static double sb_off;

/* 選取 */
enum { S_NONE, S_DRAG, S_RECT, S_FLOAT };
static int sel;
static Rect sr;                         /* 選取範圍（圖的座標） */
static cairo_surface_t *fl;             /* 浮動的選取內容（原始大小） */
static Rect lift_r;                     /* 拿起來的地方（復原範圍要包含它） */
static int sel_op;                      /* 1 移動、2 縮放 */
static int fl_changed;                  /* 浮動的選取搬過、縮放過、轉過、是貼上的（復原時要記成一步，才能重做） */
static double sel_ax, sel_ay;
static Rect sel_r0;

/* 復原：只記改到的範圍（前、後各一份）；改大小的動作記整張 */
typedef struct { int full, x, y; cairo_surface_t *before, *after; size_t bytes; } Undo;
#define MAXUNDO 100
#define UNDO_BYTES (400u * 1024 * 1024)
static Undo undos[MAXUNDO], redos[MAXUNDO];
static int nundo, nredo;
static cairo_surface_t *snap;           /* 動作開始前的整張圖 */
static int op_open;

/* 文字工具 */
static int typing;
static double tx, ty;
static char tbuf[4096];

/* 開檔／另存的路徑列 */
enum { BAR_NONE, BAR_OPEN, BAR_SAVEAS };
static int bar;
static char bar_s[PATH_MAX];

/* 對話卡片 */
enum { C_NONE, C_ASK, C_RESIZE, C_CANVAS, C_COLOR };
enum { K_UNSAVED, K_OVERWRITE };
enum { P_NONE, P_NEW, P_OPEN, P_OPENPATH, P_QUIT };
static int card, ask_kind, pending;
static char pending_path[PATH_MAX], over_path[PATH_MAX];
static char cf[2][12];                  /* 寬、高 */
static int cfocus, keep_ratio = 1, card_sel;   /* card_sel：調整的是選取範圍 */
static double ratio;
static double ch_h, ch_s, ch_v;         /* 色彩卡片 */
static char hex_s[8];
static int color_which, color_drag;     /* 0 前景、1 背景；拖曳 1 色板、2 色相 */
static Rect card_btn[3], card_field[2], card_check, sv_r, hue_r, hex_r;
static int ncard_btn;

/* 版面（畫的時候記下來，點的時候用） */
static Rect menu_r[4], tool_r[NTOOLS], width_r, fill_r[3], fg_r, bg_r, swap_r, pal_r[20], cust_r[8], plus_r, bold_r;
static Rect zin_r, zout_r, zpct_r, hsb_r, vsb_r, bar_field;
static int hover_menu = -1, hover_tool = -1;
static double mouse_x, mouse_y;
static int mouse_in;

static void act(int a);
static void draw(void);

static void colors(void)
{
	col_text = pm_dark ? 0xf2f2f2 : 0x1d1d1f;
	col_dim = pm_dark ? 0x98989d : 0x8e8e93;
	col_bar = pm_dark ? 0x2c2c2e : 0xf2f2f7;
	col_line = pm_dark ? 0x3a3a3c : 0xd8d8dd;
	col_canvas = pm_dark ? 0x161618 : 0xdfe2e7;
	col_field = pm_dark ? 0x1c1c1e : 0xffffff;
}

static void say(const char *m) { snprintf(toast, sizeof toast, "%s", m); toast_until = pm_now_ms() + 3000; dirty = 1; }
static int in_rect(Rect r, double x, double y) { return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }
static const char *base_of(const char *p) { const char *b = strrchr(p, '/'); return b ? b + 1 : p; }
static int tool_width(void) { return widths[width_i]; }

/* ------------------------------------------------------------------ */
/* 座標                                                                */
/* ------------------------------------------------------------------ */

static int top_y(void) { return MENU_H + TB_H + (bar ? BAR_H : 0); }
static int view_h(void) { return MAX(H - top_y() - ST_H, 10); }
static double ox(void) { return MARGIN - scx; }
static double oy(void) { return top_y() + MARGIN - scy; }
static double to_ix(double x) { return (x - ox()) / zoom; }
static double to_iy(double y) { return (y - oy()) / zoom; }
static double content_w(void) { return iw * zoom + 2 * MARGIN + HANDLE * 2; }
static double content_h(void) { return ih * zoom + 2 * MARGIN + HANDLE * 2; }

static void clamp_scroll(void)
{
	scx = CLAMP(scx, 0, MAX(0, content_w() - W));
	scy = CLAMP(scy, 0, MAX(0, content_h() - view_h()));
}

static void set_zoom(double z, double px, double py)
{
	z = CLAMP(z, 0.05, 32);
	double ix = to_ix(px), iy = to_iy(py);
	zoom = z;
	scx = MARGIN + ix * zoom - px;
	scy = top_y() + MARGIN + iy * zoom - py;
	clamp_scroll();
	dirty = 1;
}

static const double zoom_levels[] = { 0.125, 0.25, 0.333, 0.5, 0.667, 1, 1.5, 2, 3, 4, 6, 8, 12, 16, 24, 32 };
static void zoom_step(int dir, double px, double py)
{
	double z = zoom;
	if (dir > 0) { for (unsigned i = 0; i < LEN(zoom_levels); i++) if (zoom_levels[i] > zoom * 1.001) { z = zoom_levels[i]; break; } }
	else for (int i = (int)LEN(zoom_levels) - 1; i >= 0; i--) if (zoom_levels[i] < zoom * 0.999) { z = zoom_levels[i]; break; }
	set_zoom(z, px, py);
}

static void zoom_fit(void)
{
	double z = MIN((W - 2.0 * MARGIN - 2 * HANDLE) / iw, (view_h() - 2.0 * MARGIN - 2 * HANDLE) / ih);
	zoom = CLAMP(z, 0.05, 32);
	scx = scy = 0;
	clamp_scroll();
	dirty = 1;
}

/* ------------------------------------------------------------------ */
/* 輸入法：只有打字（文字工具、路徑列）時才開，不然單鍵快捷鍵會被輸入法吃掉；卡片的欄位只收數字或色碼，也不開 */
/* ------------------------------------------------------------------ */

static int ime_sx, ime_sy, ime_sh = 20;   /* 原生：輸入法選字列要跟的位置（畫的時候更新） */
static void ime_update(void)
{
	int want = focused && !card && (typing || bar);
	if (wl) { if (want != ime_on) pmwl_ime(wl, want, ime_sx, ime_sy, ime_sh); ime_on = want; return; }
	if (!xic) { ime_on = 0; return; }
	if (want && !ime_on) XSetICFocus(xic);
	else if (!want && ime_on) {
		/* 打到一半（還有沒選完的注音）就不打了：請輸入法清掉組字區，不然下次打字時又冒出來 */
		char *left = Xutf8ResetIC(xic);
		if (left) XFree(left);
		XUnsetICFocus(xic);
	}
	ime_on = want;
}

/* ------------------------------------------------------------------ */
/* 復原                                                                */
/* ------------------------------------------------------------------ */

static void undo_free(Undo *u)
{
	if (u->before) cairo_surface_destroy(u->before);
	if (u->after) cairo_surface_destroy(u->after);
	memset(u, 0, sizeof *u);
}

static size_t list_bytes(Undo *l, int n) { size_t b = 0; for (int i = 0; i < n; i++) b += l[i].bytes; return b; }

static void push_undo(Undo u)
{
	for (int i = 0; i < nredo; i++) undo_free(&redos[i]);
	nredo = 0;
	if (nundo == MAXUNDO) { undo_free(&undos[0]); memmove(undos, undos + 1, sizeof(Undo) * (MAXUNDO - 1)); nundo--; }
	undos[nundo++] = u;
	/* 太佔記憶體：丟掉最舊的（至少留一步） */
	while (nundo > 1 && list_bytes(undos, nundo) > UNDO_BYTES) { undo_free(&undos[0]); memmove(undos, undos + 1, sizeof(Undo) * (size_t)(nundo - 1)); nundo--; }
}

static void changed(void)
{
	img_ver++;
	if (!modified) { modified = 1; extern void set_title(void); set_title(); }
	dirty = 1;
}

/* 開始一個會改圖的動作：先記下整張 */
static void begin_op(void)
{
	if (snap) cairo_surface_destroy(snap);
	snap = surf_copy(img);
	op_open = snap != NULL;
}

/* 動作結束：只留改到的範圍 */
static void end_op(int x, int y, int w, int h)
{
	if (!op_open) return;
	op_open = 0;
	int x1 = MIN(x + w, iw), y1 = MIN(y + h, ih);
	x = MAX(x, 0); y = MAX(y, 0);
	if (x1 > x && y1 > y) {
		Undo u = { 0, x, y, surf_sub(snap, x, y, x1 - x, y1 - y), surf_sub(img, x, y, x1 - x, y1 - y), (size_t)(x1 - x) * (y1 - y) * 8 };
		push_undo(u);
		changed();
	}
	cairo_surface_destroy(snap);
	snap = NULL;
}

/* 動作取消：整張還原 */
static void cancel_op(void)
{
	if (!op_open) return;
	op_open = 0;
	surf_put(img, snap, 0, 0);
	cairo_surface_destroy(snap);
	snap = NULL;
	img_ver++;
	dirty = 1;
}

/* 換掉整張圖（大小可能不同）：記整張 */
static void replace_image(cairo_surface_t *n)
{
	if (!n) { say(_("記憶體不夠")); return; }
	Undo u = { 1, 0, 0, img, surf_copy(n), (size_t)iw * ih * 4 + (size_t)surf_w(n) * surf_h(n) * 4 };
	push_undo(u);
	img = n;
	iw = surf_w(n); ih = surf_h(n);
	alpha_img = surf_has_alpha(img);
	clamp_scroll();
	changed();
}

static void apply_undo(Undo *u, int redo)
{
	if (u->full) {
		cairo_surface_t *keep = img;
		img = surf_copy(redo ? u->after : u->before);
		if (!img) { img = keep; return; }
		cairo_surface_destroy(keep);
		iw = surf_w(img); ih = surf_h(img);
		alpha_img = surf_has_alpha(img);
		clamp_scroll();
	} else surf_put(img, redo ? u->after : u->before, u->x, u->y);
	changed();
}

static void commit_text(void);
static void commit_float(void);
static void cancel_float(void);

static void undo(void)
{
	if (drawing) return;
	if (typing) { typing = 0; tbuf[0] = 0; ime_update(); dirty = 1; return; }
	/* 還沒放下的選取：動過的先放下成一步（這樣可以重做），沒動過的直接放回去 */
	if (sel == S_FLOAT) { if (fl_changed) commit_float(); else cancel_float(); }
	if (!nundo) return;
	Undo u = undos[--nundo];
	apply_undo(&u, 0);
	redos[nredo++] = u;
	if (sel == S_RECT && (sr.x >= iw || sr.y >= ih)) sel = S_NONE;
}

static void redo(void)
{
	if (drawing || typing || !nredo) return;
	if (sel == S_FLOAT) commit_float();
	Undo u = redos[--nredo];
	apply_undo(&u, 1);
	undos[nundo++] = u;
}

static void clear_history(void)
{
	for (int i = 0; i < nundo; i++) undo_free(&undos[i]);
	for (int i = 0; i < nredo; i++) undo_free(&redos[i]);
	nundo = nredo = 0;
	if (snap) { cairo_surface_destroy(snap); snap = NULL; }
	op_open = 0;
}

/* ------------------------------------------------------------------ */
/* 標題、檔案                                                          */
/* ------------------------------------------------------------------ */

void set_title(void)
{
	char t[PATH_MAX + 64];
	snprintf(t, sizeof t, "%s%s — %s", modified ? "• " : "", path[0] ? base_of(path) : _("未命名"), _("繪圖"));
	if (wl) { pmwl_set_title(wl, t); return; }
	XStoreName(dpy, win, t);
	XChangeProperty(dpy, win, a_netname, a_utf8, 8, PropModeReplace, (unsigned char *)t, (int)strlen(t));
}

/* ~/.config/user-dirs.dirs 的「圖片」資料夾（跟截圖一樣） */
static void pictures_dir(char *out, size_t n)
{
	const char *home = getenv("HOME") ? getenv("HOME") : "/tmp";
	const char *cfg = getenv("XDG_CONFIG_HOME");
	char p[PATH_MAX], line[1024];
	if (cfg && *cfg) snprintf(p, sizeof p, "%s/user-dirs.dirs", cfg);
	else snprintf(p, sizeof p, "%s/.config/user-dirs.dirs", home);
	snprintf(out, n, "%s/Pictures", home);
	FILE *f = fopen(p, "r");
	while (f && fgets(line, sizeof line, f)) {
		if (strncmp(line, "XDG_PICTURES_DIR=", 17)) continue;
		char *v = line + 17;
		if (*v == '"') v++;
		v[strcspn(v, "\"\n")] = 0;
		if (!strncmp(v, "$HOME", 5)) snprintf(out, n, "%s%s", home, v + 5);
		else if (*v == '/') snprintf(out, n, "%s", v);
	}
	if (f) fclose(f);
	struct stat st;
	if (stat(out, &st) || !S_ISDIR(st.st_mode)) snprintf(out, n, "%s", home);
}

static void new_image(int w, int h)
{
	cairo_surface_t *s = surf_new(w, h);
	if (!s) return;
	fill_rect(s, 0, 0, w, h, 0xffffff);
	if (img) cairo_surface_destroy(img);
	img = s;
	iw = w; ih = h;
	alpha_img = 0;
	path[0] = 0;
	modified = 0;
	sel = S_NONE;
	if (fl) { cairo_surface_destroy(fl); fl = NULL; }
	typing = 0;
	clear_history();
	img_ver++;
	zoom = 1;
	scx = scy = 0;
	set_title();
	dirty = 1;
}

static int open_file(const char *p)
{
	Image *im = image_load(p);
	if (!im || im->err || !im->n) {
		char m[300];
		if (im && im->err == 2 && im->need) snprintf(m, sizeof m, "%s", _("要先安裝 HEIC／AVIF 的解碼程式（在看圖程式裡點「安裝」）"));
		else if (im && im->err == 2) snprintf(m, sizeof m, _("還不支援 %s 格式"), im->fmt);
		else snprintf(m, sizeof m, _("打不開「%s」"), base_of(p));
		say(m);
		image_free(im);
		return -1;
	}
	cairo_surface_t *s = surf_copy(im->frames[0]);
	if (!s) { image_free(im); say(_("記憶體不夠")); return -1; }
	if (img) cairo_surface_destroy(img);
	img = s;
	iw = surf_w(s); ih = surf_h(s);
	alpha_img = surf_has_alpha(img);
	char real[PATH_MAX];
	if (realpath(p, real)) snprintf(path, sizeof path, "%s", real); else snprintf(path, sizeof path, "%s", p);
	modified = 0;
	sel = S_NONE;
	if (fl) { cairo_surface_destroy(fl); fl = NULL; }
	typing = 0;
	clear_history();
	img_ver++;
	if (im->n > 1) say(_("動畫只打開第一格"));
	else if (im->w < im->ow) {
		char m[200];
		snprintf(m, sizeof m, _("圖片太大，用縮小的 %d × %d 打開"), im->w, im->h);
		say(m);
	}
	/* 不支援存回去的格式：存檔時會改成 PNG */
	image_free(im);
	zoom = 1;
	scx = scy = 0;
	if (iw > W - 2 * MARGIN || ih > view_h() - 2 * MARGIN) zoom_fit();
	set_title();
	dirty = 1;
	return 0;
}

static void open_bar(int mode);

/* 寫到 p；成功回傳 1 */
static int write_to(const char *p)
{
	if (typing) commit_text();
	if (sel == S_FLOAT) commit_float();
	int rc = save_image(img, p);
	if (rc == -2) { say(_("只能存成 PNG、JPEG 或 BMP（看副檔名）")); return 0; }
	if (rc) {
		char m[300];
		snprintf(m, sizeof m, _("無法儲存：%s"), strerror(errno));
		say(m);
		return 0;
	}
	if (p != path) snprintf(path, sizeof path, "%s", p);
	modified = 0;
	set_title();
	char m[300];
	snprintf(m, sizeof m, _("已儲存「%s」"), base_of(p));
	say(m);
	return 1;
}

/* 存檔：沒有檔名、或原本的格式存不回去（GIF、WebP…）就打開另存新檔；回傳 1 = 已經存好 */
static int save_now(void)
{
	if (path[0] && format_of(path) >= 0) return write_to(path);
	open_bar(BAR_SAVEAS);
	return 0;
}

static void do_pending(void)
{
	int p = pending;
	pending = P_NONE;
	switch (p) {
	case P_NEW: new_image(1200, 800); break;
	case P_OPEN: open_bar(BAR_OPEN); break;
	case P_OPENPATH: open_file(pending_path); break;
	case P_QUIT: exit(0);
	}
}

/* 要做會丟掉目前的圖的事：有沒存的修改就先問 */
static void guard(int then)
{
	if (typing) commit_text();
	if (sel == S_FLOAT) commit_float();
	pending = then;
	if (!modified) { do_pending(); return; }
	card = C_ASK;
	ask_kind = K_UNSAVED;
	ime_update();
	dirty = 1;
}

/* ------------------------------------------------------------------ */
/* 路徑列（開啟、另存新檔）                                             */
/* ------------------------------------------------------------------ */

static void open_bar(int mode)
{
	bar = mode;
	if (mode == BAR_SAVEAS) {
		char dir[PATH_MAX], name[NAME_MAX + 1];
		if (path[0]) {
			snprintf(dir, sizeof dir, "%s", path);
			char *sl = strrchr(dir, '/');
			if (sl) *sl = 0;
			snprintf(name, sizeof name, "%s", base_of(path));
			if (format_of(name) < 0) {   /* GIF、WebP…：換成 .png */
				char *dot = strrchr(name, '.');
				if (dot) *dot = 0;
				strncat(name, ".png", sizeof name - strlen(name) - 1);
			}
		} else {
			pictures_dir(dir, sizeof dir);
			snprintf(name, sizeof name, "%s.png", _("未命名"));
			/* 已經有同名的：加上 2、3… */
			for (int i = 2; i < 1000; i++) {
				char t[PATH_MAX + NAME_MAX + 2];
				snprintf(t, sizeof t, "%s/%s", dir, name);
				if (access(t, F_OK)) break;
				snprintf(name, sizeof name, "%s %d.png", _("未命名"), i);
			}
		}
		snprintf(bar_s, sizeof bar_s, "%s/%s", dir, name);
	} else {
		char dir[PATH_MAX];
		if (path[0]) { snprintf(dir, sizeof dir, "%s", path); char *sl = strrchr(dir, '/'); if (sl) sl[1] = 0; }
		else { pictures_dir(dir, sizeof dir); strncat(dir, "/", sizeof dir - strlen(dir) - 1); }
		snprintf(bar_s, sizeof bar_s, "%s", dir);
	}
	clamp_scroll();
	ime_update();
	dirty = 1;
}

static void close_bar(void) { bar = BAR_NONE; clamp_scroll(); ime_update(); dirty = 1; }

static void expand_home(const char *in, char *out, size_t n)
{
	if (in[0] == '~') snprintf(out, n, "%s%s", getenv("HOME") ? getenv("HOME") : "", in + 1);
	else snprintf(out, n, "%s", in);
}

static void complete_path(void)
{
	char dir[PATH_MAX], pre[PATH_MAX];
	expand_home(bar_s, dir, sizeof dir);
	char *sl = strrchr(dir, '/');
	if (!sl) return;
	snprintf(pre, sizeof pre, "%s", sl + 1);
	sl[1] = 0;
	DIR *dd = opendir(dir);
	if (!dd) return;
	char common[PATH_MAX] = "";
	int n = 0, isdir = 0;
	struct dirent *e;
	size_t pl = strlen(pre);
	while ((e = readdir(dd))) {
		if (e->d_name[0] == '.' && pre[0] != '.') continue;
		if (strncmp(e->d_name, pre, pl)) continue;
		char full[PATH_MAX * 2];
		snprintf(full, sizeof full, "%s%s", dir, e->d_name);
		struct stat st;
		int d = !stat(full, &st) && S_ISDIR(st.st_mode);
		if (!d && bar == BAR_OPEN && !is_image_name(e->d_name)) continue;
		if (!n) { snprintf(common, sizeof common, "%s", e->d_name); isdir = d; }
		else { size_t k = 0; while (common[k] && common[k] == e->d_name[k]) k++; common[k] = 0; }
		n++;
	}
	closedir(dd);
	if (!n) return;
	snprintf(bar_s, sizeof bar_s, "%s%s%s", dir, common, n == 1 && isdir ? "/" : "");
	if (n > 1) { char m[64]; snprintf(m, sizeof m, _("有 %d 個符合"), n); say(m); }
	dirty = 1;
}

static void bar_enter(void)
{
	char p[PATH_MAX];
	expand_home(bar_s, p, sizeof p);
	struct stat st;
	if (!stat(p, &st) && S_ISDIR(st.st_mode)) { complete_path(); return; }
	if (bar == BAR_OPEN) {
		if (!open_file(p)) close_bar();
		return;
	}
	if (format_of(p) < 0) {
		/* 沒寫副檔名就用 PNG */
		const char *dot = strrchr(base_of(p), '.');
		if (dot) { say(_("只能存成 PNG、JPEG 或 BMP（看副檔名）")); return; }
		strncat(p, ".png", sizeof p - strlen(p) - 1);
	}
	if (!access(p, F_OK) && strcmp(p, path)) {
		snprintf(over_path, sizeof over_path, "%s", p);
		card = C_ASK;
		ask_kind = K_OVERWRITE;
		ime_update();
		dirty = 1;
		return;
	}
	if (write_to(p)) { close_bar(); if (pending) do_pending(); }
}

/* ------------------------------------------------------------------ */
/* 剪貼簿（PNG）                                                       */
/* ------------------------------------------------------------------ */

static unsigned char *clip;
static size_t clip_n, clip_cap;
typedef struct { Window w; Atom prop; size_t off; } Incr;
static Incr incr[8];
#define INCR_CHUNK (256 * 1024)
static unsigned char *pbuf;              /* 貼上：收到的資料 */
static size_t pbuf_n, pbuf_cap;
static int paste_incr;

static cairo_status_t png_append(void *c, const unsigned char *d, unsigned int n)
{
	(void)c;
	if (clip_n + n > clip_cap) {
		size_t nc = MAX(clip_cap * 2, clip_n + n + 65536);
		unsigned char *p = realloc(clip, nc);
		if (!p) return CAIRO_STATUS_NO_MEMORY;
		clip = p;
		clip_cap = nc;
	}
	memcpy(clip + clip_n, d, n);
	clip_n += n;
	return CAIRO_STATUS_SUCCESS;
}

/* 選取的內容（浮動的照目前大小；沒有選取就是整張） */
static cairo_surface_t *selection_image(void)
{
	if (sel == S_FLOAT && fl) return surf_scale(fl, sr.w, sr.h);
	if (sel == S_RECT) return surf_sub(img, sr.x, sr.y, sr.w, sr.h);
	return surf_copy(img);
}

static void copy_selection(void)
{
	cairo_surface_t *s = selection_image();
	if (!s) return;
	clip_n = 0;
	cairo_status_t st = cairo_surface_write_to_png_stream(s, png_append, NULL);
	cairo_surface_destroy(s);
	if (st != CAIRO_STATUS_SUCCESS) { say(_("無法拷貝")); return; }
	if (wl) pmwl_clip_set_type("image/png", clip, clip_n);   /* 資料函式庫自己複製，不用 INCR */
	else XSetSelectionOwner(dpy, a_clipboard, win, CurrentTime);
	say(sel == S_NONE ? _("已拷貝整張圖") : _("已拷貝"));
}

static void on_selrequest(XSelectionRequestEvent *e)
{
	XSelectionEvent r = { .type = SelectionNotify, .display = e->display, .requestor = e->requestor,
	                      .selection = e->selection, .target = e->target, .property = None, .time = e->time };
	Atom prop = e->property ? e->property : e->target;
	if (e->target == a_targets) {
		Atom ts[] = { a_targets, a_png };
		XChangeProperty(dpy, e->requestor, prop, XA_ATOM, 32, PropModeReplace, (unsigned char *)ts, 2);
		r.property = prop;
	} else if (e->target == a_png && clip_n) {
		if (clip_n <= INCR_CHUNK) {
			XChangeProperty(dpy, e->requestor, prop, a_png, 8, PropModeReplace, clip, (int)clip_n);
			r.property = prop;
		} else {
			for (unsigned i = 0; i < LEN(incr); i++)
				if (!incr[i].w) {
					incr[i] = (Incr){ e->requestor, prop, 0 };
					XSelectInput(dpy, e->requestor, PropertyChangeMask);
					long len = (long)clip_n;
					XChangeProperty(dpy, e->requestor, prop, a_incr, 32, PropModeReplace, (unsigned char *)&len, 1);
					r.property = prop;
					break;
				}
		}
	}
	XSendEvent(dpy, e->requestor, False, 0, (XEvent *)&r);
}

/* 對方讀走（刪掉）屬性之後送下一段；最後送一段空的代表結束 */
static int incr_event(XPropertyEvent *e)
{
	if (e->state != PropertyDelete) return 0;
	for (unsigned i = 0; i < LEN(incr); i++) {
		Incr *x = &incr[i];
		if (x->w != e->window || x->prop != e->atom) continue;
		size_t n = MIN((size_t)INCR_CHUNK, clip_n > x->off ? clip_n - x->off : 0);
		XChangeProperty(dpy, x->w, x->prop, a_png, 8, PropModeReplace, clip + x->off, (int)n);
		x->off += n;
		if (!n) { XSelectInput(dpy, x->w, 0); x->w = 0; }
		return 1;
	}
	return 0;
}

static void pbuf_add(const unsigned char *d, size_t n);
static void paste_done(void);
static void request_paste(void)
{
	pbuf_n = 0;
	paste_incr = 0;
	if (wl) {
		size_t n;
		char *d = pmwl_clip_get_type("image/png", &n);
		if (!d) { say(_("剪貼簿裡沒有圖片")); return; }
		pbuf_add((unsigned char *)d, n);
		free(d);
		paste_done();
		return;
	}
	XConvertSelection(dpy, a_clipboard, a_targets, a_paste, win, CurrentTime);
}

static void pbuf_add(const unsigned char *d, size_t n)
{
	if (pbuf_n + n > pbuf_cap) {
		size_t nc = MAX(pbuf_cap * 2, pbuf_n + n + 65536);
		unsigned char *p = realloc(pbuf, nc);
		if (!p) return;
		pbuf = p;
		pbuf_cap = nc;
	}
	memcpy(pbuf + pbuf_n, d, n);
	pbuf_n += n;
}

typedef struct { const unsigned char *d; size_t n, off; } PngRead;
static cairo_status_t png_read(void *c, unsigned char *d, unsigned int n)
{
	PngRead *r = c;
	if (r->off + n > r->n) return CAIRO_STATUS_READ_ERROR;
	memcpy(d, r->d + r->off, n);
	r->off += n;
	return CAIRO_STATUS_SUCCESS;
}

static void paste_surface(cairo_surface_t *s);

static void paste_done(void)
{
	PngRead r = { pbuf, pbuf_n, 0 };
	cairo_surface_t *s = pbuf_n ? cairo_image_surface_create_from_png_stream(png_read, &r) : NULL;
	if (!s || cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) { if (s) cairo_surface_destroy(s); say(_("剪貼簿裡的圖片讀不出來")); return; }
	cairo_surface_t *a = surf_copy(s);   /* 可能是 RGB24：換成 ARGB32 */
	cairo_surface_destroy(s);
	if (a) paste_surface(a);
}

/* 讀整個屬性（可能要分幾次讀） */
static void read_prop(Atom prop, Atom *type_out)
{
	long off = 0;
	for (;;) {
		Atom type;
		int fmt;
		unsigned long n, after;
		unsigned char *data = NULL;
		if (XGetWindowProperty(dpy, win, prop, off, 1 << 20, False, AnyPropertyType, &type, &fmt, &n, &after, &data) != Success) break;
		if (type_out) *type_out = type;
		if (type == a_incr) { XFree(data); break; }
		if (data) { pbuf_add(data, n * (fmt == 32 ? sizeof(long) : (size_t)fmt / 8)); XFree(data); }
		if (!after) break;
		off += (long)(n * (fmt == 32 ? sizeof(long) : (size_t)fmt / 8) / 4);
	}
}

static void on_selnotify(XSelectionEvent *e)
{
	if (e->property == None) { say(_("剪貼簿裡沒有圖片")); return; }
	if (e->target == a_targets) {
		Atom type;
		int fmt;
		unsigned long n, after;
		unsigned char *data = NULL;
		int has = 0;
		if (XGetWindowProperty(dpy, win, e->property, 0, 256, True, XA_ATOM, &type, &fmt, &n, &after, &data) == Success && data) {
			Atom *a = (Atom *)data;
			for (unsigned long i = 0; i < n; i++) if (a[i] == a_png) has = 1;
			XFree(data);
		}
		if (has) XConvertSelection(dpy, a_clipboard, a_png, a_paste, win, CurrentTime);
		else say(_("剪貼簿裡沒有圖片"));
		return;
	}
	if (e->target != a_png) return;
	Atom type = None;
	pbuf_n = 0;
	read_prop(e->property, &type);
	if (type == a_incr) {   /* 很大的圖：一段一段來 */
		paste_incr = 1;
		XDeleteProperty(dpy, win, e->property);
		return;
	}
	XDeleteProperty(dpy, win, e->property);
	paste_done();
}

static int paste_incr_event(XPropertyEvent *e)
{
	if (!paste_incr || e->window != win || e->atom != a_paste || e->state != PropertyNewValue) return 0;
	size_t before = pbuf_n;
	read_prop(a_paste, NULL);
	XDeleteProperty(dpy, win, a_paste);
	if (pbuf_n == before) { paste_incr = 0; paste_done(); }   /* 空的一段：結束 */
	return 1;
}

/* ------------------------------------------------------------------ */
/* 選取                                                                */
/* ------------------------------------------------------------------ */

static Rect rect_union(Rect a, Rect b)
{
	if (a.w <= 0 || a.h <= 0) return b;
	if (b.w <= 0 || b.h <= 0) return a;
	int x0 = MIN(a.x, b.x), y0 = MIN(a.y, b.y), x1 = MAX(a.x + a.w, b.x + b.w), y1 = MAX(a.y + a.h, b.y + b.h);
	return (Rect){ x0, y0, x1 - x0, y1 - y0 };
}

/* 選取範圍裁到圖裡面 */
static int clip_sel(void)
{
	int x0 = MAX(sr.x, 0), y0 = MAX(sr.y, 0), x1 = MIN(sr.x + sr.w, iw), y1 = MIN(sr.y + sr.h, ih);
	if (x1 <= x0 || y1 <= y0) { sel = S_NONE; return 0; }
	sr = (Rect){ x0, y0, x1 - x0, y1 - y0 };
	return 1;
}

/* 選取範圍拿起來變成浮動的（原本的地方填背景色） */
static void lift(void)
{
	if (sel != S_RECT || !clip_sel()) return;
	begin_op();
	fl = surf_sub(img, sr.x, sr.y, sr.w, sr.h);
	if (!fl) { cancel_op(); return; }
	fill_rect(img, sr.x, sr.y, sr.w, sr.h, bg);
	lift_r = sr;
	sel = S_FLOAT;
	fl_changed = 0;
	img_ver++;
	dirty = 1;
}

/* 放下浮動的選取 */
static void commit_float(void)
{
	if (sel != S_FLOAT || !fl) return;
	cairo_t *cr = cairo_create(img);
	cairo_rectangle(cr, sr.x, sr.y, sr.w, sr.h);
	cairo_clip(cr);
	cairo_translate(cr, sr.x, sr.y);
	cairo_scale(cr, (double)sr.w / surf_w(fl), (double)sr.h / surf_h(fl));
	cairo_set_source_surface(cr, fl, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(cr), sr.w == surf_w(fl) && sr.h == surf_h(fl) ? CAIRO_FILTER_NEAREST : CAIRO_FILTER_GOOD);
	cairo_paint(cr);
	cairo_destroy(cr);
	Rect u = rect_union(lift_r, sr);
	end_op(u.x, u.y, u.w, u.h);
	if (!alpha_img && surf_has_alpha(img)) alpha_img = 1;
	cairo_surface_destroy(fl);
	fl = NULL;
	sel = S_NONE;
	dirty = 1;
}

static void cancel_float(void)
{
	if (sel != S_FLOAT) return;
	cancel_op();
	if (fl) cairo_surface_destroy(fl);
	fl = NULL;
	sel = S_NONE;
	dirty = 1;
}

/* 浮動的選取丟掉（剪下、刪除：原本的地方已經填了背景色） */
static void drop_float(void)
{
	if (sel != S_FLOAT) return;
	Rect u = lift_r;
	if (u.w > 0) end_op(u.x, u.y, u.w, u.h); else { cancel_op(); }
	if (fl) cairo_surface_destroy(fl);
	fl = NULL;
	sel = S_NONE;
	dirty = 1;
}

static void delete_selection(void)
{
	if (sel == S_FLOAT) { drop_float(); return; }
	if (sel != S_RECT || !clip_sel()) return;
	begin_op();
	fill_rect(img, sr.x, sr.y, sr.w, sr.h, bg);
	end_op(sr.x, sr.y, sr.w, sr.h);
	sel = S_NONE;
}

/* 貼上：放在畫面看得到的左上角，變成浮動的選取；比圖大就把畫布放大 */
static void paste_surface(cairo_surface_t *s)
{
	if (typing) commit_text();
	if (sel == S_FLOAT) commit_float();
	int w = surf_w(s), h = surf_h(s);
	if (w > iw || h > ih) {
		cairo_surface_t *n = surf_new(MAX(w, iw), MAX(h, ih));
		if (n) {
			fill_rect(n, 0, 0, surf_w(n), surf_h(n), bg);
			surf_put(n, img, 0, 0);
			replace_image(n);
			say(_("貼上的圖比較大，畫布已經放大"));
		}
	}
	tool = T_SELECT;
	begin_op();
	fl = s;
	int x = (int)MAX(0, floor(to_ix(MARGIN))), y = (int)MAX(0, floor(to_iy(top_y() + MARGIN)));
	if (x + w > iw) x = MAX(0, iw - w);
	if (y + h > ih) y = MAX(0, ih - h);
	sr = (Rect){ x, y, w, h };
	lift_r = (Rect){ 0, 0, 0, 0 };
	sel = S_FLOAT;
	fl_changed = 1;
	if (surf_has_alpha(s)) alpha_img = 1;
	dirty = 1;
}

static void select_all(void)
{
	if (typing) commit_text();
	if (sel == S_FLOAT) commit_float();
	tool = T_SELECT;
	sel = S_RECT;
	sr = (Rect){ 0, 0, iw, ih };
	dirty = 1;
}

/* 選取範圍有的時候，影像選單的動作改在選取的內容上（先拿起來） */
static int sel_target(void)
{
	if (sel == S_RECT) lift();
	return sel == S_FLOAT && fl;
}

/* ------------------------------------------------------------------ */
/* 畫                                                                  */
/* ------------------------------------------------------------------ */

static unsigned draw_color(void)
{
	if (tool == T_ERASER) return draw_btn == 3 ? fg : bg;
	return draw_btn == 3 ? bg : fg;
}

static void dirty_add(double x0, double y0, double x1, double y1, double pad)
{
	int a = (int)floor(MIN(x0, x1) - pad - 1), b = (int)floor(MIN(y0, y1) - pad - 1);
	int c = (int)ceil(MAX(x0, x1) + pad + 1), d = (int)ceil(MAX(y0, y1) + pad + 1);
	if (dx1 <= dx0) { dx0 = a; dy0 = b; dx1 = c; dy1 = d; return; }
	dx0 = MIN(dx0, a); dy0 = MIN(dy0, b); dx1 = MAX(dx1, c); dy1 = MAX(dy1, d);
}

/* 鉛筆、筆刷、橡皮擦：一段 */
static void stroke_seg(double x0, double y0, double x1, double y1)
{
	cairo_t *cr = cairo_create(img);
	set_rgb(cr, draw_color());
	double w = tool_width();
	if (tool == T_PENCIL) {
		/* 鉛筆：不反鋸齒，對齊像素 */
		cairo_set_antialias(cr, CAIRO_ANTIALIAS_NONE);
		x0 = floor(x0); y0 = floor(y0); x1 = floor(x1); y1 = floor(y1);
		double h = w / 2.0;
		if (x0 == x1 && y0 == y1) {
			cairo_rectangle(cr, x0 - floor(h - 0.5), y0 - floor(h - 0.5), w, w);
			cairo_fill(cr);
		} else {
			double off = ((int)w % 2) ? 0.5 : 0;
			cairo_set_line_width(cr, w);
			cairo_set_line_cap(cr, w > 2 ? CAIRO_LINE_CAP_ROUND : CAIRO_LINE_CAP_SQUARE);
			cairo_move_to(cr, x0 + off, y0 + off);
			cairo_line_to(cr, x1 + off, y1 + off);
			cairo_stroke(cr);
		}
	} else if (tool == T_ERASER) {
		/* 橡皮擦：方的，沿路蓋過去 */
		cairo_set_antialias(cr, CAIRO_ANTIALIAS_NONE);
		w = w * 2 + 6;
		double len = hypot(x1 - x0, y1 - y0);
		int steps = MAX(1, (int)(len / MAX(w / 3, 1)));
		for (int i = 0; i <= steps; i++) {
			double x = x0 + (x1 - x0) * i / steps, y = y0 + (y1 - y0) * i / steps;
			cairo_rectangle(cr, floor(x - w / 2), floor(y - w / 2), w, w);
		}
		cairo_fill(cr);
	} else {
		cairo_set_line_width(cr, w);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
		cairo_move_to(cr, x0, y0);
		cairo_line_to(cr, x1, y1);
		cairo_stroke(cr);
	}
	cairo_destroy(cr);
	dirty_add(x0, y0, x1, y1, w);
	img_ver++;
	dirty = 1;
}

/* 噴槍：半徑內隨機的點 */
static void spray_at(double x, double y)
{
	double r = tool_width() * 2 + 6;
	int n = (int)(r * 0.8) + 4;
	cairo_t *cr = cairo_create(img);
	set_rgb(cr, draw_color());
	cairo_set_antialias(cr, CAIRO_ANTIALIAS_NONE);
	for (int i = 0; i < n; i++) {
		double a = drand48() * 2 * M_PI, d = sqrt(drand48()) * r;
		cairo_rectangle(cr, floor(x + cos(a) * d), floor(y + sin(a) * d), 1, 1);
	}
	cairo_fill(cr);
	cairo_destroy(cr);
	dirty_add(x, y, x, y, r);
	img_ver++;
	dirty = 1;
}

/* Shift：直線鎖 0／45／90°、矩形與橢圓變正方形與圓 */
static void constrain(double *x1, double *y1)
{
	double ddx = *x1 - ax, ddy = *y1 - ay;
	if (tool == T_LINE || tool == T_ARROW) {
		double ang = atan2(ddy, ddx), len = hypot(ddx, ddy);
		ang = round(ang / (M_PI / 4)) * (M_PI / 4);
		*x1 = ax + cos(ang) * len;
		*y1 = ay + sin(ang) * len;
	} else {
		double m = MAX(fabs(ddx), fabs(ddy));
		*x1 = ax + (ddx < 0 ? -m : m);
		*y1 = ay + (ddy < 0 ? -m : m);
	}
}

/* 形狀（畫在 cr 上，座標是圖的座標）；回傳範圍 */
static void shape_draw(cairo_t *cr, int t, double x0, double y0, double x1, double y1, unsigned c1, unsigned c2)
{
	double w = tool_width();
	if (t == T_LINE || t == T_ARROW) {
		set_rgb(cr, c1);
		cairo_set_line_width(cr, w);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		double len = hypot(x1 - x0, y1 - y0);
		if (t == T_ARROW && len > 0.5) {
			double hl = MAX(12, w * 4), hw = MAX(6, w * 2.4), ux = (x1 - x0) / len, uy = (y1 - y0) / len;
			hl = MIN(hl, len);
			double bx = x1 - ux * hl, by = y1 - uy * hl;
			cairo_move_to(cr, x0, y0);
			cairo_line_to(cr, bx + ux * 1, by + uy * 1);
			cairo_stroke(cr);
			cairo_move_to(cr, x1, y1);
			cairo_line_to(cr, bx - uy * hw, by + ux * hw);
			cairo_line_to(cr, bx + uy * hw, by - ux * hw);
			cairo_close_path(cr);
			cairo_fill(cr);
		} else {
			cairo_move_to(cr, x0, y0);
			cairo_line_to(cr, x1, y1);
			cairo_stroke(cr);
		}
		return;
	}
	/* 矩形、圓角矩形、橢圓：在拖出來的框裡面 */
	double l = floor(MIN(x0, x1)), tp = floor(MIN(y0, y1)), r = ceil(MAX(x0, x1)), b = ceil(MAX(y0, y1));
	if (r - l < 1 || b - tp < 1) return;
	int stroke = fillmode != 1;
	double in = stroke ? w / 2 : 0;
	double bx = l + in, by = tp + in, bw = MAX(r - l - 2 * in, 0.5), bh = MAX(b - tp - 2 * in, 0.5);
	cairo_new_path(cr);
	if (t == T_RECT) cairo_rectangle(cr, bx, by, bw, bh);
	else if (t == T_RRECT) {
		double rad = MIN(MIN(bw, bh) / 2, 12 + w);
		cairo_new_sub_path(cr);
		cairo_arc(cr, bx + bw - rad, by + rad, rad, -M_PI / 2, 0);
		cairo_arc(cr, bx + bw - rad, by + bh - rad, rad, 0, M_PI / 2);
		cairo_arc(cr, bx + rad, by + bh - rad, rad, M_PI / 2, M_PI);
		cairo_arc(cr, bx + rad, by + rad, rad, M_PI, 3 * M_PI / 2);
		cairo_close_path(cr);
	} else {
		cairo_save(cr);
		cairo_translate(cr, bx + bw / 2, by + bh / 2);
		cairo_scale(cr, bw / 2, bh / 2);
		cairo_arc(cr, 0, 0, 1, 0, 2 * M_PI);
		cairo_restore(cr);
	}
	if (fillmode == 1) { set_rgb(cr, c1); cairo_fill(cr); return; }
	if (fillmode == 2) { set_rgb(cr, c2); cairo_fill_preserve(cr); }
	set_rgb(cr, c1);
	cairo_set_line_width(cr, w);
	cairo_set_line_join(cr, t == T_RECT ? CAIRO_LINE_JOIN_MITER : CAIRO_LINE_JOIN_ROUND);
	cairo_stroke(cr);
}

static void shape_commit(void)
{
	double x1 = cxp, y1 = cyp;
	if (fabs(x1 - ax) < 0.5 && fabs(y1 - ay) < 0.5) return;
	begin_op();
	cairo_t *cr = cairo_create(img);
	unsigned c1 = draw_btn == 3 ? bg : fg, c2 = draw_btn == 3 ? fg : bg;
	shape_draw(cr, tool, ax, ay, x1, y1, c1, c2);
	cairo_destroy(cr);
	double pad = tool_width() * (tool == T_ARROW ? 3 : 1) + 2;
	dx0 = dx1 = 0;
	dirty_add(ax, ay, x1, y1, pad);
	end_op(dx0, dy0, dx1 - dx0, dy1 - dy0);
}

/* ---- 文字 ---- */

static void text_font(cairo_t *cr)
{
	cairo_select_font_face(cr, pm_family, CAIRO_FONT_SLANT_NORMAL, text_bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, text_size);
}

/* 畫（或只量）多行文字；回傳寬高 */
static void text_render(cairo_t *cr, double x, double y, int paint, double *bw, double *bh)
{
	text_font(cr);
	cairo_font_extents_t fe;
	cairo_font_extents(cr, &fe);
	double maxw = 0;
	int lines = 0;
	const char *s = tbuf;
	for (;;) {
		const char *nl = strchr(s, '\n');
		size_t n = nl ? (size_t)(nl - s) : strlen(s);
		char line[4096];
		snprintf(line, sizeof line, "%.*s", (int)n, s);
		cairo_text_extents_t te;
		cairo_text_extents(cr, line, &te);
		maxw = MAX(maxw, te.x_advance);
		if (paint && n) {
			cairo_move_to(cr, x, y + fe.ascent + lines * fe.height);
			cairo_show_text(cr, line);
		}
		lines++;
		if (!nl) break;
		s = nl + 1;
	}
	if (bw) *bw = maxw;
	if (bh) *bh = lines * fe.height;
}

static void commit_text(void)
{
	if (!typing) return;
	typing = 0;
	ime_update();
	if (tbuf[0]) {
		begin_op();
		cairo_t *cr = cairo_create(img);
		set_rgb(cr, fg);
		double bw, bh;
		text_render(cr, tx, ty, 1, &bw, &bh);
		cairo_destroy(cr);
		end_op((int)floor(tx) - 2, (int)floor(ty) - 2, (int)ceil(bw) + text_size + 4, (int)ceil(bh) + text_size / 2 + 4);
	}
	tbuf[0] = 0;
	dirty = 1;
}

/* ------------------------------------------------------------------ */
/* 影像選單                                                            */
/* ------------------------------------------------------------------ */

static void transform(int kind)   /* 0 右轉、1 左轉、2 180°、3 水平翻轉、4 垂直翻轉 */
{
	if (typing) commit_text();
	if (sel == S_RECT || sel == S_FLOAT) {
		if (!sel_target()) return;
		cairo_surface_t *n = kind <= 2 ? surf_rotate(fl, kind == 0 ? 1 : kind == 1 ? -1 : 2) : surf_flip(fl, kind == 3);
		if (!n) return;
		cairo_surface_destroy(fl);
		fl = n;
		if (kind <= 1) { int cx = sr.x + sr.w / 2, cy = sr.y + sr.h / 2, t = sr.w; sr.w = sr.h; sr.h = t; sr.x = cx - sr.w / 2; sr.y = cy - sr.h / 2; }
		fl_changed = 1;
		dirty = 1;
		return;
	}
	replace_image(kind <= 2 ? surf_rotate(img, kind == 0 ? 1 : kind == 1 ? -1 : 2) : surf_flip(img, kind == 3));
}

static void invert_colors(void)
{
	if (typing) commit_text();
	if (sel == S_RECT || sel == S_FLOAT) {
		if (!sel_target()) return;
		surf_invert(fl, 0, 0, surf_w(fl), surf_h(fl));
		fl_changed = 1;
		dirty = 1;
		return;
	}
	begin_op();
	surf_invert(img, 0, 0, iw, ih);
	end_op(0, 0, iw, ih);
}

static void clear_image(void)
{
	if (typing) commit_text();
	if (sel == S_FLOAT) cancel_float();
	sel = S_NONE;
	begin_op();
	fill_rect(img, 0, 0, iw, ih, bg);
	end_op(0, 0, iw, ih);
	alpha_img = 0;
}

static void crop(void)
{
	if (typing) commit_text();
	if (sel == S_FLOAT) { Rect r = sr; commit_float(); sr = r; sel = S_RECT; }
	if (sel != S_RECT || !clip_sel()) { say(_("先用「選取」框出要留下的範圍")); return; }
	replace_image(surf_sub(img, sr.x, sr.y, sr.w, sr.h));
	sel = S_NONE;
	scx = scy = 0;
}

static void resize_canvas(int w, int h)
{
	if (w == iw && h == ih) return;
	cairo_surface_t *n = surf_new(w, h);
	if (!n) { say(_("記憶體不夠")); return; }
	fill_rect(n, 0, 0, w, h, bg);
	surf_put(n, img, 0, 0);
	replace_image(n);
}

/* ------------------------------------------------------------------ */
/* 對話卡片                                                            */
/* ------------------------------------------------------------------ */

static void open_size_card(int kind)
{
	if (typing) commit_text();
	card = kind;
	card_sel = kind == C_RESIZE && (sel == S_RECT || sel == S_FLOAT);
	int w = card_sel ? sr.w : iw, h = card_sel ? sr.h : ih;
	snprintf(cf[0], sizeof cf[0], "%d", w);
	snprintf(cf[1], sizeof cf[1], "%d", h);
	ratio = (double)w / MAX(h, 1);
	cfocus = 0;
	ime_update();
	dirty = 1;
}

static void rgb_to_hsv(unsigned c, double *h, double *s, double *v)
{
	double r = (c >> 16 & 255) / 255.0, g = (c >> 8 & 255) / 255.0, b = (c & 255) / 255.0;
	double mx = MAX(r, MAX(g, b)), mn = MIN(r, MIN(g, b)), d = mx - mn;
	*v = mx;
	*s = mx > 0 ? d / mx : 0;
	if (d <= 0) { *h = 0; return; }
	if (mx == r) *h = fmod((g - b) / d, 6);
	else if (mx == g) *h = (b - r) / d + 2;
	else *h = (r - g) / d + 4;
	*h *= 60;
	if (*h < 0) *h += 360;
}

static unsigned hsv_to_rgb(double h, double s, double v)
{
	double c = v * s, x = c * (1 - fabs(fmod(h / 60, 2) - 1)), m = v - c, r = 0, g = 0, b = 0;
	int k = (int)(h / 60) % 6;
	if (k == 0) { r = c; g = x; } else if (k == 1) { r = x; g = c; } else if (k == 2) { g = c; b = x; }
	else if (k == 3) { g = x; b = c; } else if (k == 4) { r = x; b = c; } else { r = c; b = x; }
	return (unsigned)lround((r + m) * 255) << 16 | (unsigned)lround((g + m) * 255) << 8 | (unsigned)lround((b + m) * 255);
}

static void open_color_card(int which)
{
	if (typing) commit_text();
	color_which = which;
	rgb_to_hsv(which ? bg : fg, &ch_h, &ch_s, &ch_v);
	snprintf(hex_s, sizeof hex_s, "%06X", which ? bg : fg);
	card = C_COLOR;
	cfocus = 0;
	ime_update();
	dirty = 1;
}

static void save_custom(void)
{
	char b[128] = "";
	for (int i = 0; i < ncustom; i++) { size_t o = strlen(b); snprintf(b + o, sizeof b - o, "%s#%06x", i ? "," : "", custom[i]); }
	pm_conf_set("paint.custom", b);
}

static void load_custom(void)
{
	char b[160];
	snprintf(b, sizeof b, "%s", pm_conf_get("paint.custom", ""));
	ncustom = 0;
	for (char *save = NULL, *t = strtok_r(b, ",", &save); t && ncustom < 8; t = strtok_r(NULL, ",", &save))
		if (t[0] == '#' && strlen(t) == 7) custom[ncustom++] = (unsigned)strtoul(t + 1, NULL, 16);
}

static void close_card(void) { card = C_NONE; color_drag = 0; ime_update(); dirty = 1; }

static void card_ok(void)
{
	if (card == C_RESIZE || card == C_CANVAS) {
		int w = atoi(cf[0]), h = atoi(cf[1]);
		if (w < 1 || h < 1 || w > 16384 || h > 16384 || (double)w * h > 100e6) { say(_("寬、高要在 1～16384 像素之間")); return; }
		int k = card;
		close_card();
		if (k == C_CANVAS) resize_canvas(w, h);
		else if (card_sel) {
			if (!sel_target()) return;
			cairo_surface_t *n = surf_scale(fl, w, h);
			if (n) { cairo_surface_destroy(fl); fl = n; sr.w = w; sr.h = h; fl_changed = 1; }
		} else replace_image(surf_scale(img, w, h));
		dirty = 1;
		return;
	}
	if (card == C_COLOR) {
		unsigned c = hsv_to_rgb(ch_h, ch_s, ch_v);
		if (color_which) bg = c; else fg = c;
		/* 加到自訂色（最新的放前面，重複的不加） */
		int k;
		for (k = 0; k < ncustom && custom[k] != c; k++) ;
		int inpal = 0;
		for (unsigned i = 0; i < LEN(palette); i++) inpal |= palette[i] == c;
		if (!inpal) {
			if (k == ncustom) { if (ncustom < 8) ncustom++; k = ncustom - 1; }
			memmove(custom + 1, custom, sizeof(unsigned) * (size_t)k);
			custom[0] = c;
			save_custom();
		}
		close_card();
	}
}

/* 寬高欄位：保持比例時跟著改另一個 */
static void sync_ratio(int changed_field)
{
	if (!keep_ratio || card != C_RESIZE) return;
	int v = atoi(cf[changed_field]);
	if (v <= 0) return;
	if (changed_field == 0) snprintf(cf[1], sizeof cf[1], "%d", MAX(1, (int)lround(v / ratio)));
	else snprintf(cf[0], sizeof cf[0], "%d", MAX(1, (int)lround(v * ratio)));
}

static void ask_choose(int b)
{
	close_card();
	if (ask_kind == K_OVERWRITE) {
		if (b == 1 && write_to(over_path)) { close_bar(); if (pending) do_pending(); }
		return;
	}
	/* 0 不要儲存、1 取消、2 儲存 */
	if (b == 0) do_pending();
	else if (b == 1) pending = P_NONE;
	else if (save_now()) do_pending();
}

/* ------------------------------------------------------------------ */
/* 繪製                                                                */
/* ------------------------------------------------------------------ */

static void checker(cairo_t *cr, double x, double y, double w, double h)
{
	cairo_save(cr);
	cairo_rectangle(cr, x, y, w, h);
	cairo_clip(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_paint(cr);
	cairo_set_source_rgb(cr, 0.82, 0.82, 0.82);
	for (double yy = y; yy < y + h; yy += 8)
		for (double xx = x + ((int)((yy - y) / 8) % 2) * 8; xx < x + w; xx += 16) cairo_rectangle(cr, xx, yy, 8, 8);
	cairo_fill(cr);
	cairo_restore(cr);
}

static void ants(cairo_t *cr, double x, double y, double w, double h)
{
	cairo_set_line_width(cr, 1);
	double d[] = { 4, 4 };
	cairo_rectangle(cr, floor(x) + 0.5, floor(y) + 0.5, MAX(floor(w), 1), MAX(floor(h), 1));
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_set_dash(cr, NULL, 0, 0);
	cairo_stroke_preserve(cr);
	cairo_set_source_rgb(cr, 0, 0, 0);
	cairo_set_dash(cr, d, 2, 0);
	cairo_stroke(cr);
	cairo_set_dash(cr, NULL, 0, 0);
}

static void handle_box(cairo_t *cr, double x, double y)
{
	cairo_rectangle(cr, floor(x - HANDLE / 2) + 0.5, floor(y - HANDLE / 2) + 0.5, HANDLE, HANDLE);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_fill_preserve(cr);
	pm_rgb(cr, T->sel);
	cairo_set_line_width(cr, 1);
	cairo_stroke(cr);
}

/* 畫布右下角、右邊、下面的把手（拖曳改畫布大小） */
static int canvas_handle_at(double x, double y)
{
	if (sel == S_FLOAT || typing) return 0;
	double r = ox() + iw * zoom, b = oy() + ih * zoom;
	if (fabs(x - r - HANDLE / 2.0) <= HANDLE && fabs(y - b - HANDLE / 2.0) <= HANDLE) return 3;
	if (fabs(x - r - HANDLE / 2.0) <= HANDLE && fabs(y - (oy() + ih * zoom / 2)) <= HANDLE) return 1;
	if (fabs(y - b - HANDLE / 2.0) <= HANDLE && fabs(x - (ox() + iw * zoom / 2)) <= HANDLE) return 2;
	return 0;
}

/* 浮動選取右下角的把手 */
static int sel_handle_at(double x, double y)
{
	if (sel != S_FLOAT && sel != S_RECT) return 0;
	double hx = ox() + (sr.x + sr.w) * zoom, hy = oy() + (sr.y + sr.h) * zoom;
	return fabs(x - hx) <= HANDLE && fabs(y - hy) <= HANDLE;
}

static void draw_canvas(cairo_t *cr)
{
	int top = top_y(), vh = view_h();
	cairo_save(cr);
	cairo_rectangle(cr, 0, top, W, vh);
	cairo_clip(cr);
	pm_rgb(cr, col_canvas);
	cairo_paint(cr);
	double x0 = ox(), y0 = oy(), w = iw * zoom, h = ih * zoom;
	/* 陰影 */
	pm_rgba(cr, 0x000000, pm_dark ? 0.5 : 0.12);
	cairo_rectangle(cr, x0 + 2, y0 + 3, w, h);
	cairo_fill(cr);
	if (alpha_img) checker(cr, x0, y0, w, h);
	cairo_save(cr);
	cairo_rectangle(cr, x0, y0, w, h);
	cairo_clip(cr);
	if (zoom < 1 && !drawing && sel_op == 0) {
		/* 縮小顯示：預先縮好一份（品質比較好，也比較快） */
		if (!small || small_ver != img_ver || small_zoom != zoom) {
			if (small) cairo_surface_destroy(small);
			small = surf_scale(img, MAX(1, (int)lround(w)), MAX(1, (int)lround(h)));
			small_ver = img_ver;
			small_zoom = zoom;
		}
		if (small) { cairo_set_source_surface(cr, small, x0, y0); cairo_paint(cr); }
	} else {
		cairo_translate(cr, x0, y0);
		cairo_scale(cr, zoom, zoom);
		cairo_set_source_surface(cr, img, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), zoom >= 1 ? CAIRO_FILTER_NEAREST : CAIRO_FILTER_BILINEAR);
		cairo_paint(cr);
	}
	cairo_restore(cr);
	/* 放很大時畫像素格線 */
	if (show_grid && zoom >= 8) {
		cairo_save(cr);
		cairo_rectangle(cr, x0, y0, w, h);
		cairo_clip(cr);
		pm_rgba(cr, 0x808080, 0.35);
		cairo_set_line_width(cr, 1);
		int ix0 = MAX(0, (int)to_ix(0)), ix1 = MIN(iw, (int)to_ix(W) + 1), iy0 = MAX(0, (int)to_iy(top)), iy1 = MIN(ih, (int)to_iy(top + vh) + 1);
		for (int i = ix0; i <= ix1; i++) { cairo_move_to(cr, floor(x0 + i * zoom) + 0.5, y0); cairo_line_to(cr, floor(x0 + i * zoom) + 0.5, y0 + h); }
		for (int i = iy0; i <= iy1; i++) { cairo_move_to(cr, x0, floor(y0 + i * zoom) + 0.5); cairo_line_to(cr, x0 + w, floor(y0 + i * zoom) + 0.5); }
		cairo_stroke(cr);
		cairo_restore(cr);
	}
	/* 正在拖的形狀 */
	if (drawing && (tool == T_LINE || tool == T_ARROW || is_shape(tool))) {
		cairo_save(cr);
		cairo_rectangle(cr, x0, y0, w, h);
		cairo_clip(cr);
		cairo_translate(cr, x0, y0);
		cairo_scale(cr, zoom, zoom);
		shape_draw(cr, tool, ax, ay, cxp, cyp, draw_btn == 3 ? bg : fg, draw_btn == 3 ? fg : bg);
		cairo_restore(cr);
	}
	/* 浮動的選取 */
	if (sel == S_FLOAT && fl) {
		cairo_save(cr);
		cairo_translate(cr, x0 + sr.x * zoom, y0 + sr.y * zoom);
		cairo_scale(cr, sr.w * zoom / surf_w(fl), sr.h * zoom / surf_h(fl));
		cairo_set_source_surface(cr, fl, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), zoom >= 1 && sr.w == surf_w(fl) ? CAIRO_FILTER_NEAREST : CAIRO_FILTER_BILINEAR);
		cairo_paint(cr);
		cairo_restore(cr);
	}
	if (sel != S_NONE && sr.w > 0 && sr.h > 0) {
		ants(cr, x0 + sr.x * zoom, y0 + sr.y * zoom, sr.w * zoom, sr.h * zoom);
		if (sel != S_DRAG) handle_box(cr, x0 + (sr.x + sr.w) * zoom, y0 + (sr.y + sr.h) * zoom);
	}
	/* 文字框 */
	if (typing) {
		cairo_save(cr);
		cairo_translate(cr, x0, y0);
		cairo_scale(cr, zoom, zoom);
		set_rgb(cr, fg);
		double bw, bh;
		text_render(cr, tx, ty, 1, &bw, &bh);
		/* 游標：最後一行的後面 */
		const char *last = strrchr(tbuf, '\n');
		last = last ? last + 1 : tbuf;
		cairo_text_extents_t te;
		cairo_text_extents(cr, last, &te);
		cairo_font_extents_t fe;
		cairo_font_extents(cr, &fe);
		int nl = 0;
		for (const char *c = tbuf; *c; c++) nl += *c == '\n';
		double cx = tx + te.x_advance, cy = ty + nl * fe.height;
		cairo_restore(cr);
		double sx = x0 + cx * zoom, sy = y0 + cy * zoom;
		pm_rgb(cr, T->sel);
		cairo_rectangle(cr, floor(sx) + 1, sy, 1.5, fe.height * zoom);
		cairo_fill(cr);
		ants(cr, x0 + tx * zoom - 3, y0 + ty * zoom - 3, MAX(bw, text_size * 2.0) * zoom + 8, MAX(bh, fe.height) * zoom + 6);
		if (wl && ime_on) { ime_sx = (int)sx; ime_sy = (int)sy; ime_sh = (int)(fe.height * zoom); pmwl_ime(wl, 1, ime_sx, ime_sy, ime_sh); }
		if (xic && ime_on) {
			XPoint spot = { (short)sx, (short)(sy + fe.height * zoom) };
			XVaNestedList attr = XVaCreateNestedList(0, XNSpotLocation, &spot, NULL);
			XSetICValues(xic, XNPreeditAttributes, attr, NULL);
			XFree(attr);
		}
	}
	/* 畫布大小的把手；拖曳中畫新的外框 */
	if (sel != S_FLOAT && !typing) {
		handle_box(cr, x0 + w + HANDLE / 2.0, y0 + h / 2);
		handle_box(cr, x0 + w / 2, y0 + h + HANDLE / 2.0);
		handle_box(cr, x0 + w + HANDLE / 2.0, y0 + h + HANDLE / 2.0);
	}
	if (crsz) ants(cr, x0, y0, crsz_w * zoom, crsz_h * zoom);
	/* 捲軸 */
	hsb_r = vsb_r = (Rect){ 0, 0, 0, 0 };
	if (content_w() > W) {
		double tw = MAX(40, W * W / content_w()), tx2 = scx / (content_w() - W) * (W - tw);
		hsb_r = (Rect){ (int)tx2, top + vh - 9, (int)tw, 7 };
		pm_rrect(cr, hsb_r.x + 2, hsb_r.y, hsb_r.w - 4, 6, 3, 3);
		pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, sbdrag == 1 ? 0.5 : 0.3);
		cairo_fill(cr);
	}
	if (content_h() > vh) {
		double th = MAX(40, vh * vh / content_h()), ty2 = scy / (content_h() - vh) * (vh - th);
		vsb_r = (Rect){ W - 9, top + (int)ty2, 7, (int)th };
		pm_rrect(cr, vsb_r.x, vsb_r.y + 2, 6, vsb_r.h - 4, 3, 3);
		pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, sbdrag == 2 ? 0.5 : 0.3);
		cairo_fill(cr);
	}
	cairo_restore(cr);
}

static void draw_menubar(cairo_t *cr)
{
	pm_rgb(cr, col_bar);
	cairo_rectangle(cr, 0, 0, W, MENU_H);
	cairo_fill(cr);
	const char *names[4] = { _("{選單}檔案"), _("編輯"), _("影像"), _("檢視") };
	pm_font(cr, 13, 0);
	double x = 8;
	for (int i = 0; i < 4; i++) {
		double w = pm_textw(cr, names[i]) + 22;
		menu_r[i] = (Rect){ (int)x, 3, (int)w, MENU_H - 6 };
		if (hover_menu == i) {
			pm_rrect(cr, x, 3, w, MENU_H - 6, 5, 5);
			pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.08);
			cairo_fill(cr);
		}
		pm_rgb(cr, col_text);
		pm_text(cr, x + 11, MENU_H / 2.0, names[i]);
		x += w;
	}
}

/* 工具的圖示（20×20，中心 cx, cy） */
static void tool_icon(cairo_t *cr, int t, double cx, double cy)
{
	cairo_save(cr);
	cairo_translate(cr, cx - 10, cy - 10);
	cairo_set_line_width(cr, 1.6);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	double d[] = { 2.5, 2 };
	switch (t) {
	case T_SELECT:
		cairo_set_dash(cr, d, 2, 0);
		cairo_rectangle(cr, 3, 4, 14, 12);
		cairo_stroke(cr);
		cairo_set_dash(cr, NULL, 0, 0);
		break;
	case T_PENCIL:
		cairo_move_to(cr, 4, 16); cairo_line_to(cr, 5, 12); cairo_line_to(cr, 14, 3); cairo_line_to(cr, 17, 6);
		cairo_line_to(cr, 8, 15); cairo_close_path(cr); cairo_stroke(cr);
		cairo_move_to(cr, 12, 5); cairo_line_to(cr, 15, 8); cairo_stroke(cr);
		break;
	case T_BRUSH:
		cairo_move_to(cr, 17, 3); cairo_line_to(cr, 9, 11); cairo_stroke(cr);
		cairo_move_to(cr, 8, 10); cairo_curve_to(cr, 5, 10, 4, 13, 4, 15); cairo_curve_to(cr, 4, 16, 3, 17, 2, 17);
		cairo_curve_to(cr, 6, 18, 10, 16, 10, 12); cairo_close_path(cr); cairo_fill(cr);
		break;
	case T_SPRAY:
		cairo_rectangle(cr, 4, 8, 7, 10); cairo_stroke(cr);
		cairo_rectangle(cr, 5.5, 5, 4, 3); cairo_stroke(cr);
		for (int i = 0; i < 6; i++) { cairo_arc(cr, 13 + (i % 3) * 2.2, 3 + (i / 3) * 2.6 + (i % 2), 0.9, 0, 2 * M_PI); cairo_fill(cr); }
		break;
	case T_ERASER:
		cairo_move_to(cr, 3, 13); cairo_line_to(cr, 11, 5); cairo_line_to(cr, 17, 11); cairo_line_to(cr, 11, 17);
		cairo_line_to(cr, 7, 17); cairo_close_path(cr); cairo_stroke(cr);
		cairo_move_to(cr, 7, 9); cairo_line_to(cr, 13, 15); cairo_stroke(cr);
		cairo_move_to(cr, 11, 17); cairo_line_to(cr, 18, 17); cairo_stroke(cr);
		break;
	case T_FILL:
		cairo_move_to(cr, 3, 10); cairo_line_to(cr, 9, 4); cairo_line_to(cr, 15, 10); cairo_line_to(cr, 9, 16); cairo_close_path(cr); cairo_stroke(cr);
		cairo_move_to(cr, 3, 10); cairo_line_to(cr, 15, 10); cairo_stroke(cr);
		cairo_move_to(cr, 17, 11); cairo_curve_to(cr, 19, 14, 19, 16, 17, 16); cairo_curve_to(cr, 15, 16, 15, 14, 17, 11); cairo_fill(cr);
		break;
	case T_PICK:
		cairo_move_to(cr, 4, 16); cairo_line_to(cr, 12, 8); cairo_stroke(cr);
		cairo_set_line_width(cr, 3.2);
		cairo_move_to(cr, 12, 8); cairo_line_to(cr, 15, 5); cairo_stroke(cr);
		cairo_set_line_width(cr, 1.6);
		cairo_move_to(cr, 10, 6); cairo_line_to(cr, 14, 10); cairo_stroke(cr);
		break;
	case T_TEXT: {
		cairo_select_font_face(cr, "serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
		cairo_set_font_size(cr, 17);
		cairo_text_extents_t te;
		cairo_text_extents(cr, "A", &te);
		cairo_move_to(cr, 10 - te.width / 2 - te.x_bearing, 16.5);
		cairo_show_text(cr, "A");
		break;
	}
	case T_LINE: cairo_move_to(cr, 3, 17); cairo_line_to(cr, 17, 3); cairo_stroke(cr); break;
	case T_ARROW:
		cairo_move_to(cr, 3, 17); cairo_line_to(cr, 15, 5); cairo_stroke(cr);
		cairo_move_to(cr, 17, 3); cairo_line_to(cr, 10, 5.5); cairo_line_to(cr, 14.5, 10); cairo_close_path(cr); cairo_fill(cr);
		break;
	case T_RECT: cairo_rectangle(cr, 3, 5, 14, 10); cairo_stroke(cr); break;
	case T_RRECT: pm_rrect(cr, 3, 5, 14, 10, 4, 4); cairo_stroke(cr); break;
	case T_ELLIPSE:
		cairo_save(cr); cairo_translate(cr, 10, 10); cairo_scale(cr, 7.5, 5.5); cairo_arc(cr, 0, 0, 1, 0, 2 * M_PI); cairo_restore(cr);
		cairo_stroke(cr);
		break;
	}
	cairo_restore(cr);
}

static void chevron_down(cairo_t *cr, double x, double y)
{
	cairo_set_line_width(cr, 1.4);
	cairo_move_to(cr, x - 3, y - 1.5);
	cairo_line_to(cr, x, y + 1.5);
	cairo_line_to(cr, x + 3, y - 1.5);
	cairo_stroke(cr);
}

static void swatch(cairo_t *cr, Rect r, unsigned c, int sel_mark)
{
	pm_rrect(cr, r.x + 0.5, r.y + 0.5, r.w - 1, r.h - 1, 3, 3);
	pm_rgb(cr, c);
	cairo_fill_preserve(cr);
	pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, sel_mark ? 0.9 : 0.25);
	cairo_set_line_width(cr, sel_mark ? 2 : 1);
	cairo_stroke(cr);
}

static void draw_toolbar(cairo_t *cr)
{
	double y = MENU_H;
	pm_rgb(cr, col_bar);
	cairo_rectangle(cr, 0, y, W, TB_H);
	cairo_fill(cr);
	pm_rgb(cr, col_line);
	cairo_rectangle(cr, 0, y + TB_H - 1, W, 1);
	cairo_fill(cr);
	/* 視窗窄的時候：按鈕、色盤小一點，自訂色收起來（色輪按鈕一定留著） */
	int full = W >= 1080, narrow = W < 900;
	double x = 8, bs = narrow ? 26 : full ? 34 : 31, by = y + (TB_H - bs) / 2, cell = narrow ? 17 : 21, fw = narrow ? 24 : 28;
	for (int t = 0; t < NTOOLS; t++) {
		if (t == T_LINE) { pm_rgb(cr, col_line); cairo_rectangle(cr, x + 2, by + 4, 1, bs - 8); cairo_fill(cr); x += 7; }
		tool_r[t] = (Rect){ (int)x, (int)by, (int)bs, (int)bs };
		if (tool == t) { pm_rrect(cr, x, by, bs, bs, 7, 7); pm_rgb(cr, T->sel); cairo_fill(cr); pm_rgb(cr, 0xffffff); }
		else {
			if (hover_tool == t) { pm_rrect(cr, x, by, bs, bs, 7, 7); pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.08); cairo_fill(cr); }
			pm_rgb(cr, col_text);
		}
		tool_icon(cr, t, x + bs / 2, by + bs / 2);
		x += bs + 2;
	}
	x += 8;
	pm_rgb(cr, col_line);
	cairo_rectangle(cr, x, by + 4, 1, bs - 8);
	cairo_fill(cr);
	x += 9;
	/* 選項區（粗細；文字工具：字的大小與粗體；形狀：外框／填滿）：寬度固定，換工具時右邊的色盤才不會跑來跑去 */
	double opt_end = x + 72 + 3 * fw + 2;
	width_r = (Rect){ (int)x, (int)by, 66, (int)bs };
	pm_rrect(cr, x, by, 66, bs, 7, 7);
	pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.06);
	cairo_fill(cr);
	pm_rgb(cr, col_text);
	if (tool == T_TEXT) {
		char b[16];
		snprintf(b, sizeof b, "%d", text_size);
		pm_font(cr, 13, 0);
		pm_text(cr, x + 12, by + bs / 2, b);
	} else {
		double lw = MIN(tool == T_ERASER ? tool_width() * 2 + 6 : tool_width(), 14);
		cairo_set_line_width(cr, lw);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_move_to(cr, x + 10 + lw / 2, by + bs / 2);
		cairo_line_to(cr, x + 44 - lw / 2, by + bs / 2);
		cairo_stroke(cr);
	}
	chevron_down(cr, x + 55, by + bs / 2);
	x += 72;
	bold_r = (Rect){ 0, 0, 0, 0 };
	if (tool == T_TEXT) {
		bold_r = (Rect){ (int)x, (int)by, (int)bs, (int)bs };
		if (text_bold) { pm_rrect(cr, x, by, bs, bs, 7, 7); pm_rgb(cr, T->sel); cairo_fill(cr); pm_rgb(cr, 0xffffff); }
		else pm_rgb(cr, col_text);
		pm_font(cr, 15, 1);
		pm_text(cr, x + bs / 2 - pm_textw(cr, "B") / 2, by + bs / 2, "B");
		x += bs + 4;
	}
	/* 形狀：外框／填滿／外框＋填滿 */
	for (int i = 0; i < 3; i++) fill_r[i] = (Rect){ 0, 0, 0, 0 };
	if (is_shape(tool)) {
		for (int i = 0; i < 3; i++) {
			fill_r[i] = (Rect){ (int)x, (int)by + 2, (int)fw - 2, (int)bs - 4 };
			if (fillmode == i) { pm_rrect(cr, x, by + 2, fw - 2, bs - 4, 6, 6); pm_rgba(cr, T->sel, 0.25); cairo_fill(cr); }
			cairo_rectangle(cr, x + fw / 2 - 8.5, by + bs / 2 - 5.5, 15, 11);
			if (i == 0) { pm_rgb(cr, col_text); cairo_set_line_width(cr, 1.6); cairo_stroke(cr); }
			else if (i == 1) { pm_rgb(cr, col_text); cairo_fill(cr); }
			else { pm_rgb(cr, col_dim); cairo_fill_preserve(cr); pm_rgb(cr, col_text); cairo_set_line_width(cr, 1.6); cairo_stroke(cr); }
			x += fw;
		}
	}
	x = opt_end + 4;
	pm_rgb(cr, col_line);
	cairo_rectangle(cr, x, by + 4, 1, bs - 8);
	cairo_fill(cr);
	x += 10;
	/* 前景色、背景色 */
	double sy = y + TB_H / 2.0 - 17;
	bg_r = (Rect){ (int)x + 14, (int)sy + 12, 22, 22 };
	fg_r = (Rect){ (int)x, (int)sy, 22, 22 };
	swatch(cr, bg_r, bg, 0);
	swatch(cr, fg_r, fg, 0);
	swap_r = (Rect){ (int)x + 25, (int)sy - 2, 14, 13 };
	pm_rgb(cr, col_dim);
	cairo_set_line_width(cr, 1.2);
	cairo_move_to(cr, swap_r.x + 2, swap_r.y + 4); cairo_curve_to(cr, swap_r.x + 9, swap_r.y + 3, swap_r.x + 11, swap_r.y + 6, swap_r.x + 11, swap_r.y + 11);
	cairo_stroke(cr);
	x += 46;
	/* 色盤 */
	double py = y + TB_H / 2.0 - 17;
	for (int i = 0; i < 20; i++) {
		pal_r[i] = (Rect){ (int)x + (i % 10) * (int)cell, (int)py + (i / 10) * 18, (int)cell - 3, 16 };
		swatch(cr, pal_r[i], palette[i], 0);
	}
	x += 10 * cell + 8;
	for (int i = 0; i < 8; i++) {
		cust_r[i] = (Rect){ 0, 0, 0, 0 };
		if (!full) continue;
		cust_r[i] = (Rect){ (int)x + (i % 4) * 21, (int)py + (i / 4) * 18, 18, 16 };
		if (i < ncustom) swatch(cr, cust_r[i], custom[i], 0);
		else {
			pm_rrect(cr, cust_r[i].x + 0.5, cust_r[i].y + 0.5, 17, 15, 3, 3);
			pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.18);
			cairo_set_line_width(cr, 1);
			cairo_stroke(cr);
		}
	}
	if (full) x += 4 * 21 + 4;
	double pyc = y + TB_H / 2.0;
	plus_r = (Rect){ (int)x, (int)(pyc - 15), 30, 30 };
	pm_rrect(cr, x, pyc - 15, 30, 30, 7, 7);
	pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.06);
	cairo_fill(cr);
	/* 色輪的小圖示 */
	for (int i = 0; i < 12; i++) {
		unsigned c = hsv_to_rgb(i * 30, 0.75, 0.95);
		cairo_move_to(cr, x + 15, pyc);
		cairo_arc(cr, x + 15, pyc, 9, i * M_PI / 6, (i + 1) * M_PI / 6 + 0.02);
		cairo_close_path(cr);
		pm_rgb(cr, c);
		cairo_fill(cr);
	}
}

static void draw_field(cairo_t *cr, Rect r, const char *s, int focus)
{
	pm_rrect(cr, r.x + 0.5, r.y + 0.5, r.w - 1, r.h - 1, 6, 6);
	pm_rgb(cr, col_field);
	cairo_fill_preserve(cr);
	pm_rgb(cr, focus ? T->sel : col_line);
	cairo_set_line_width(cr, focus ? 2 : 1);
	cairo_stroke(cr);
	cairo_save(cr);
	cairo_rectangle(cr, r.x + 4, r.y, r.w - 8, r.h);
	cairo_clip(cr);
	pm_font(cr, 13, 0);
	double tw = pm_textw(cr, s), x = r.x + 9;
	if (tw > r.w - 22) x -= tw - (r.w - 22);   /* 太長：顯示後面（游標在最後） */
	pm_rgb(cr, col_text);
	pm_text(cr, x, r.y + r.h / 2.0, s);
	if (focus) { pm_rgb(cr, T->sel); cairo_rectangle(cr, x + tw + 1, r.y + 7, 1.5, r.h - 14); cairo_fill(cr); }
	cairo_restore(cr);
	if (wl && focus && ime_on) { ime_sx = (int)MIN(x + tw, r.x + r.w); ime_sy = (int)r.y; ime_sh = (int)r.h; pmwl_ime(wl, 1, ime_sx, ime_sy, ime_sh); }
	if (focus && xic && ime_on) {
		XPoint spot = { (short)MIN(x + tw, r.x + r.w), (short)(r.y + r.h) };
		XVaNestedList attr = XVaCreateNestedList(0, XNSpotLocation, &spot, NULL);
		XSetICValues(xic, XNPreeditAttributes, attr, NULL);
		XFree(attr);
	}
}

static void draw_bar(cairo_t *cr)
{
	if (!bar) return;
	double y = MENU_H + TB_H;
	pm_rgb(cr, col_bar);
	cairo_rectangle(cr, 0, y, W, BAR_H);
	cairo_fill(cr);
	pm_rgb(cr, col_line);
	cairo_rectangle(cr, 0, y + BAR_H - 1, W, 1);
	cairo_fill(cr);
	pm_font(cr, 13, 0);
	pm_rgb(cr, col_text);
	const char *lab = bar == BAR_SAVEAS ? _("另存新檔：") : _("開啟：");
	pm_text(cr, 14, y + BAR_H / 2.0, lab);
	int fx = (int)(14 + pm_textw(cr, lab) + 8);
	bar_field = (Rect){ fx, (int)y + 5, W - fx - 14, BAR_H - 10 };
	draw_field(cr, bar_field, bar_s, card == C_NONE);
}

static void draw_status(cairo_t *cr)
{
	double y = H - ST_H;
	pm_rgb(cr, col_bar);
	cairo_rectangle(cr, 0, y, W, ST_H);
	cairo_fill(cr);
	pm_rgb(cr, col_line);
	cairo_rectangle(cr, 0, y, W, 1);
	cairo_fill(cr);
	pm_font(cr, 12, 0);
	pm_rgb(cr, col_dim);
	char b[256];
	double x = 12;
	if (hover_tool >= 0) {
		if (tool_keys[hover_tool]) snprintf(b, sizeof b, "%s（%c）", _(tool_names[hover_tool]), toupper(tool_keys[hover_tool]));
		else snprintf(b, sizeof b, "%s", _(tool_names[hover_tool]));
		pm_text(cr, x, y + ST_H / 2.0, b);
		x += 170;
	} else if (mouse_in) {
		int ix = (int)floor(to_ix(mouse_x)), iy = (int)floor(to_iy(mouse_y));
		if (ix >= 0 && iy >= 0 && ix < iw && iy < ih) { snprintf(b, sizeof b, "%d, %d", ix, iy); pm_text(cr, x, y + ST_H / 2.0, b); }
		x += 110;
	} else x += 110;
	if (sel != S_NONE && sr.w > 0) {
		snprintf(b, sizeof b, _("選取 %d × %d"), sr.w, sr.h);
		pm_text(cr, x, y + ST_H / 2.0, b);
	} else if (crsz) {
		snprintf(b, sizeof b, _("畫布 %d × %d"), crsz_w, crsz_h);
		pm_text(cr, x, y + ST_H / 2.0, b);
	}
	/* 右邊：圖的大小、縮放 */
	double rx = W - 12;
	zin_r = (Rect){ (int)rx - 22, (int)y + 3, 22, ST_H - 6 };
	pm_rgb(cr, col_text);
	cairo_set_line_width(cr, 1.4);
	cairo_move_to(cr, zin_r.x + 6, y + ST_H / 2.0); cairo_line_to(cr, zin_r.x + 16, y + ST_H / 2.0);
	cairo_move_to(cr, zin_r.x + 11, y + ST_H / 2.0 - 5); cairo_line_to(cr, zin_r.x + 11, y + ST_H / 2.0 + 5);
	cairo_stroke(cr);
	snprintf(b, sizeof b, "%d%%", (int)lround(zoom * 100));
	double pw = pm_textw(cr, b) + 16;
	zpct_r = (Rect){ zin_r.x - (int)pw, (int)y + 3, (int)pw, ST_H - 6 };
	pm_text(cr, zpct_r.x + 8, y + ST_H / 2.0, b);
	zout_r = (Rect){ zpct_r.x - 22, (int)y + 3, 22, ST_H - 6 };
	cairo_move_to(cr, zout_r.x + 6, y + ST_H / 2.0); cairo_line_to(cr, zout_r.x + 16, y + ST_H / 2.0);
	cairo_stroke(cr);
	snprintf(b, sizeof b, "%d × %d", iw, ih);
	pm_rgb(cr, col_dim);
	pm_text(cr, zout_r.x - 16 - pm_textw(cr, b), y + ST_H / 2.0, b);
}

/* 卡片的按鈕：最右邊是主要的 */
static void card_buttons(cairo_t *cr, double cx, double y, double cw, const char *const *labels, int n, int primary)
{
	pm_font(cr, 13, 0);
	double x = cx + cw - 18;
	ncard_btn = n;
	for (int i = n - 1; i >= 0; i--) {
		double w = MAX(76, pm_textw(cr, labels[i]) + 28);
		x -= w;
		card_btn[i] = (Rect){ (int)x, (int)y, (int)w, 30 };
		pm_rrect(cr, x, y, w, 30, 7, 7);
		if (i == primary) pm_rgb(cr, T->sel); else pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.08);
		cairo_fill(cr);
		pm_rgb(cr, i == primary ? 0xffffff : col_text);
		pm_text(cr, x + w / 2 - pm_textw(cr, labels[i]) / 2, y + 15, labels[i]);
		x -= 8;
	}
}

static void card_frame(cairo_t *cr, double cw, double chh, double *cx, double *cy)
{
	pm_rgba(cr, 0x000000, 0.3);
	cairo_paint(cr);
	*cx = (W - cw) / 2;
	*cy = MAX(MENU_H + 20, (H - chh) / 2);
	pm_rrect(cr, *cx, *cy, cw, chh, 12, 12);
	pm_rgb(cr, T->menu);
	cairo_fill(cr);
}

static void draw_card(cairo_t *cr)
{
	if (!card) return;
	double cx, cy;
	if (card == C_ASK) {
		char t[PATH_MAX + 128];
		if (ask_kind == K_UNSAVED) snprintf(t, sizeof t, _("「%s」還沒儲存，要先儲存嗎？"), path[0] ? base_of(path) : _("未命名"));
		else snprintf(t, sizeof t, _("已經有「%s」了，要取代它嗎？"), base_of(over_path));
		pm_font(cr, 14, 1);
		double cw = MAX(380, MIN(W - 40, pm_textw(cr, t) + 48));
		card_frame(cr, cw, 120, &cx, &cy);
		pm_rgb(cr, col_text);
		char e[PATH_MAX + 128];
		pm_ellipsize(cr, t, cw - 40, e, sizeof e);
		pm_text(cr, cx + 20, cy + 32, e);
		if (ask_kind == K_UNSAVED) {
			const char *b[3] = { _("不要儲存"), _("取消"), _("儲存") };
			card_buttons(cr, cx, cy + 72, cw, b, 3, 2);
		} else {
			const char *b[2] = { _("取消"), _("取代") };
			card_buttons(cr, cx, cy + 72, cw, b, 2, 1);
		}
		return;
	}
	if (card == C_RESIZE || card == C_CANVAS) {
		double cw = 380, chh = card == C_RESIZE ? 230 : 210;
		card_frame(cr, cw, chh, &cx, &cy);
		pm_font(cr, 15, 1);
		pm_rgb(cr, col_text);
		pm_text(cr, cx + 20, cy + 28, card == C_CANVAS ? _("畫布大小") : card_sel ? _("調整選取範圍的大小") : _("調整大小"));
		pm_font(cr, 12, 0);
		pm_rgb(cr, col_dim);
		pm_text(cr, cx + 20, cy + 50, card == C_CANVAS ? _("原本的圖靠左上，多出來的地方填背景色") : _("圖會跟著放大縮小"));
		const char *lab[2] = { _("寬度"), _("高度") };
		for (int i = 0; i < 2; i++) {
			double y = cy + 72 + i * 42;
			pm_font(cr, 13, 0);
			pm_rgb(cr, col_text);
			pm_text(cr, cx + 20, y + 16, lab[i]);
			card_field[i] = (Rect){ (int)cx + 90, (int)y, 140, 32 };
			draw_field(cr, card_field[i], cf[i], cfocus == i);
			pm_rgb(cr, col_dim);
			pm_text(cr, cx + 240, y + 16, _("像素"));
		}
		card_check = (Rect){ 0, 0, 0, 0 };
		if (card == C_RESIZE) {
			double y = cy + 158;
			card_check = (Rect){ (int)cx + 20, (int)y, 200, 22 };
			pm_rrect(cr, cx + 20.5, y + 2.5, 17, 17, 4, 4);
			if (keep_ratio) { pm_rgb(cr, T->sel); cairo_fill(cr); pm_rgb(cr, 0xffffff); cairo_set_line_width(cr, 2);
				cairo_move_to(cr, cx + 24, y + 11); cairo_line_to(cr, cx + 28, y + 15); cairo_line_to(cr, cx + 34, y + 7); cairo_stroke(cr); }
			else { pm_rgb(cr, col_dim); cairo_set_line_width(cr, 1); cairo_stroke(cr); }
			pm_rgb(cr, col_text);
			pm_text(cr, cx + 46, y + 11, _("保持比例"));
		}
		const char *b[2] = { _("取消"), _("確定") };
		card_buttons(cr, cx, cy + chh - 46, cw, b, 2, 1);
		return;
	}
	if (card == C_COLOR) {
		double cw = 400, chh = 320;
		card_frame(cr, cw, chh, &cx, &cy);
		pm_font(cr, 15, 1);
		pm_rgb(cr, col_text);
		pm_text(cr, cx + 20, cy + 28, color_which ? _("背景色") : _("前景色"));
		/* 飽和度／亮度的方塊 */
		sv_r = (Rect){ (int)cx + 20, (int)cy + 50, 220, 190 };
		unsigned hue = hsv_to_rgb(ch_h, 1, 1);
		cairo_rectangle(cr, sv_r.x, sv_r.y, sv_r.w, sv_r.h);
		pm_rgb(cr, hue);
		cairo_fill(cr);
		cairo_pattern_t *g = cairo_pattern_create_linear(sv_r.x, 0, sv_r.x + sv_r.w, 0);
		cairo_pattern_add_color_stop_rgba(g, 0, 1, 1, 1, 1);
		cairo_pattern_add_color_stop_rgba(g, 1, 1, 1, 1, 0);
		cairo_set_source(cr, g);
		cairo_rectangle(cr, sv_r.x, sv_r.y, sv_r.w, sv_r.h);
		cairo_fill(cr);
		cairo_pattern_destroy(g);
		g = cairo_pattern_create_linear(0, sv_r.y, 0, sv_r.y + sv_r.h);
		cairo_pattern_add_color_stop_rgba(g, 0, 0, 0, 0, 0);
		cairo_pattern_add_color_stop_rgba(g, 1, 0, 0, 0, 1);
		cairo_set_source(cr, g);
		cairo_rectangle(cr, sv_r.x, sv_r.y, sv_r.w, sv_r.h);
		cairo_fill(cr);
		cairo_pattern_destroy(g);
		double mx = sv_r.x + ch_s * sv_r.w, my = sv_r.y + (1 - ch_v) * sv_r.h;
		cairo_arc(cr, mx, my, 6, 0, 2 * M_PI);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_set_line_width(cr, 2);
		cairo_stroke(cr);
		/* 色相 */
		hue_r = (Rect){ (int)cx + 252, (int)cy + 50, 20, 190 };
		g = cairo_pattern_create_linear(0, hue_r.y, 0, hue_r.y + hue_r.h);
		for (int i = 0; i <= 6; i++) {
			unsigned c = hsv_to_rgb(i * 60 % 360, 1, 1);
			cairo_pattern_add_color_stop_rgb(g, i / 6.0, (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0);
		}
		cairo_set_source(cr, g);
		cairo_rectangle(cr, hue_r.x, hue_r.y, hue_r.w, hue_r.h);
		cairo_fill(cr);
		cairo_pattern_destroy(g);
		double hy = hue_r.y + ch_h / 360 * hue_r.h;
		cairo_rectangle(cr, hue_r.x - 2.5, hy - 2.5, hue_r.w + 5, 5);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_stroke(cr);
		/* 新舊對照、色碼 */
		unsigned now = hsv_to_rgb(ch_h, ch_s, ch_v), old = color_which ? bg : fg;
		swatch(cr, (Rect){ (int)cx + 290, (int)cy + 50, 90, 40 }, now, 0);
		swatch(cr, (Rect){ (int)cx + 290, (int)cy + 92, 90, 26 }, old, 0);
		pm_font(cr, 12, 0);
		pm_rgb(cr, col_dim);
		pm_text(cr, cx + 290, cy + 134, _("色碼"));
		hex_r = (Rect){ (int)cx + 290, (int)cy + 146, 90, 32 };
		char hb[12];
		snprintf(hb, sizeof hb, "#%s", hex_s);
		draw_field(cr, hex_r, hb, 1);
		const char *b[2] = { _("取消"), _("確定") };
		card_buttons(cr, cx, cy + chh - 46, cw, b, 2, 1);
	}
}

static void draw(void)
{
	if (wl) {
		/* 原生：直接畫在 compositor 的共用緩衝上，不用後備 pixmap */
		cairo_t *cr = pmwl_begin(wl, &W, &H);
		draw_canvas(cr);
		draw_menubar(cr);
		draw_toolbar(cr);
		draw_bar(cr);
		draw_status(cr);
		draw_card(cr);
		if (toast_until > pm_now_ms()) {
			pm_font(cr, 13, 0);
			char b[400];
			pm_ellipsize(cr, toast, W - 80, b, sizeof b);
			double tw = pm_textw(cr, b);
			pm_rrect(cr, (W - tw) / 2 - 16, H - ST_H - 52, tw + 32, 34, 17, 17);
			pm_rgba(cr, 0x000000, 0.75);
			cairo_fill(cr);
			pm_rgb(cr, 0xffffff);
			pm_text(cr, (W - tw) / 2, H - ST_H - 35, b);
		}
		pmwl_end(wl, cr);
		return;
	}
	if (!back || back_w != W || back_h != H) {
		if (back_s) cairo_surface_destroy(back_s);
		if (back) XFreePixmap(dpy, back);
		back = XCreatePixmap(dpy, win, (unsigned)W, (unsigned)H, DefaultDepth(dpy, scr));
		back_s = cairo_xlib_surface_create(dpy, back, DefaultVisual(dpy, scr), W, H);
		back_w = W; back_h = H;
	}
	cairo_t *cr = cairo_create(back_s);
	draw_canvas(cr);
	draw_menubar(cr);
	draw_toolbar(cr);
	draw_bar(cr);
	draw_status(cr);
	draw_card(cr);
	if (toast_until > pm_now_ms()) {
		pm_font(cr, 13, 0);
		char b[400];
		pm_ellipsize(cr, toast, W - 80, b, sizeof b);
		double tw = pm_textw(cr, b);
		pm_rrect(cr, (W - tw) / 2 - 16, H - ST_H - 52, tw + 32, 34, 17, 17);
		pm_rgba(cr, 0x000000, 0.75);
		cairo_fill(cr);
		pm_rgb(cr, 0xffffff);
		pm_text(cr, (W - tw) / 2, H - ST_H - 35, b);
	}
	cairo_destroy(cr);
	cairo_surface_flush(back_s);
	XCopyArea(dpy, back, win, gc, 0, 0, (unsigned)W, (unsigned)H, 0, 0);
	XFlush(dpy);
}

/* ------------------------------------------------------------------ */
/* 選單                                                                */
/* ------------------------------------------------------------------ */

enum {
	A_NEW, A_OPEN, A_SAVE, A_SAVEAS, A_SHOWFILES, A_QUIT,
	A_UNDO, A_REDO, A_CUT, A_COPY, A_PASTE, A_DELETE, A_SELALL,
	A_CROP, A_RESIZE, A_CANVAS, A_ROTR, A_ROTL, A_ROT180, A_FLIPH, A_FLIPV, A_INVERT, A_CLEAR,
	A_ZOOMIN, A_ZOOMOUT, A_ZOOM100, A_FIT, A_GRID,
};

static void m_act(const Arg *a) { act(a->i); }

static const char *L(const char *name, const char *key, int check)
{
	static char pool[48][160];
	static int k;
	char *b = pool[k++ % 48];
	snprintf(b, sizeof pool[0], "%s%s%s%s", check == 1 ? "\001" : check == 2 ? "\002" : "", name, key ? "\t" : "", key ? key : "");
	return b;
}

static int menu_build(int which, MenuItem *m)
{
	int k = 0, has = sel == S_RECT || sel == S_FLOAT;
#define ITEM(name, key, a, on) (m[k++] = (MenuItem){ L(name, key, 0), (on) ? m_act : pm_menu_off, { .i = (a) } })
#define CHECK(name, key, a, v) (m[k++] = (MenuItem){ L(name, key, (v) ? 1 : 2), m_act, { .i = (a) } })
#define SEP() (m[k++] = (MenuItem){ NULL, NULL, { 0 } })
	if (which == 0) {
		ITEM(N_("新增"), "Ctrl+N", A_NEW, 1);
		ITEM(N_("開啟…"), "Ctrl+O", A_OPEN, 1);
		SEP();
		ITEM(N_("儲存"), "Ctrl+S", A_SAVE, 1);
		ITEM(N_("另存新檔…"), "Ctrl+Shift+S", A_SAVEAS, 1);
		SEP();
		ITEM(N_("在檔案管理員中顯示"), NULL, A_SHOWFILES, path[0] != 0);
		SEP();
		ITEM(N_("結束"), "Ctrl+Q", A_QUIT, 1);
	} else if (which == 1) {
		ITEM(N_("{動作}復原"), "Ctrl+Z", A_UNDO, nundo > 0 || sel == S_FLOAT || typing);
		ITEM(N_("重做"), "Ctrl+Y", A_REDO, nredo > 0);
		SEP();
		ITEM(N_("剪下"), "Ctrl+X", A_CUT, has);
		ITEM(N_("拷貝"), "Ctrl+C", A_COPY, 1);
		ITEM(N_("貼上"), "Ctrl+V", A_PASTE, 1);
		ITEM(N_("刪除"), "Delete", A_DELETE, has);
		SEP();
		ITEM(N_("全選"), "Ctrl+A", A_SELALL, 1);
	} else if (which == 2) {
		ITEM(N_("裁切成選取範圍"), "Ctrl+Shift+X", A_CROP, has);
		ITEM(N_("調整大小…"), "Ctrl+R", A_RESIZE, 1);
		ITEM(N_("畫布大小…"), "Ctrl+E", A_CANVAS, 1);
		SEP();
		ITEM(N_("向右旋轉 90°"), NULL, A_ROTR, 1);
		ITEM(N_("向左旋轉 90°"), NULL, A_ROTL, 1);
		ITEM(N_("旋轉 180°"), NULL, A_ROT180, 1);
		ITEM(N_("水平翻轉"), NULL, A_FLIPH, 1);
		ITEM(N_("垂直翻轉"), NULL, A_FLIPV, 1);
		SEP();
		ITEM(N_("反轉色彩"), "Ctrl+Shift+I", A_INVERT, 1);
		ITEM(N_("清除影像"), "Ctrl+Shift+N", A_CLEAR, 1);
	} else {
		ITEM(N_("放大"), "Ctrl++", A_ZOOMIN, 1);
		ITEM(N_("縮小"), "Ctrl+-", A_ZOOMOUT, 1);
		ITEM(N_("實際大小"), "Ctrl+1", A_ZOOM100, 1);
		ITEM(N_("符合視窗"), "Ctrl+0", A_FIT, 1);
		SEP();
		CHECK(N_("放大時顯示格線"), NULL, A_GRID, show_grid);
	}
#undef ITEM
#undef CHECK
#undef SEP
	return k;
}

static void open_menu(int which)
{
	for (int guard = 0; guard < 20; guard++) {
		MenuItem m[32];
		int n = menu_build(which, m);
		int rx, ry;
		Window ch;
		PMWL_XLATE(wl, dpy, win, pm_root, menu_r[which].x, MENU_H, &rx, &ry, &ch);
		hover_menu = which;
		draw();
		pm_popup_dir = 0;
		PMWL_POPUP(wl, m, n, rx, ry);
		hover_menu = -1;
		if (!pm_popup_dir) break;
		which = (which + pm_popup_dir + 4) % 4;   /* ←／→：換到旁邊的選單 */
	}
	dirty = 1;
}

static void m_width(const Arg *a) { if (tool == T_TEXT) text_size = a->i; else width_i = a->i; dirty = 1; }

static void width_menu(void)
{
	MenuItem m[16];
	char lab[16][32];
	int n = 0;
	if (tool == T_TEXT)
		for (unsigned i = 0; i < LEN(text_sizes); i++, n++) {
			snprintf(lab[n], sizeof lab[n], "%s%d", text_sizes[i] == text_size ? "\001" : "\002", text_sizes[i]);
			m[n] = (MenuItem){ lab[n], m_width, { .i = text_sizes[i] } };
		}
	else
		for (unsigned i = 0; i < LEN(widths); i++, n++) {
			snprintf(lab[n], sizeof lab[n], "%s%d px", (int)i == width_i ? "\001" : "\002", tool == T_ERASER ? widths[i] * 2 + 6 : widths[i]);
			m[n] = (MenuItem){ lab[n], m_width, { .i = (int)i } };
		}
	int rx, ry;
	Window ch;
	PMWL_XLATE(wl, dpy, win, pm_root, width_r.x, width_r.y + width_r.h + 2, &rx, &ry, &ch);
	PMWL_POPUP(wl, m, n, rx, ry);
	dirty = 1;
}

static void m_zoom(const Arg *a) { if (a->i < 0) zoom_fit(); else set_zoom(a->i / 1000.0, W / 2.0, top_y() + view_h() / 2.0); }

static void zoom_menu(void)
{
	static const int lv[] = { 125, 250, 500, 1000, 2000, 4000, 8000, 16000 };
	MenuItem m[10];
	char lab[10][24];
	int n = 0;
	for (unsigned i = 0; i < LEN(lv); i++, n++) {
		snprintf(lab[n], sizeof lab[n], "%g%%", lv[i] / 10.0);
		m[n] = (MenuItem){ lab[n], m_zoom, { .i = lv[i] } };
	}
	m[n++] = (MenuItem){ NULL, NULL, { 0 } };
	m[n++] = (MenuItem){ N_("符合視窗"), m_zoom, { .i = -1 } };
	int rx, ry;
	Window ch;
	PMWL_XLATE(wl, dpy, win, pm_root, zpct_r.x, zpct_r.y, &rx, &ry, &ch);
	PMWL_POPUP(wl, m, n, rx, ry - 300);
	dirty = 1;
}

static void show_in_files(void)
{
	if (!path[0]) return;
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", path);
	char *sl = strrchr(dir, '/');
	if (sl) *sl = 0;
	if (fork() == 0) {
		if (dpy) close(ConnectionNumber(dpy));
		setsid();
		execlp(pm_have("pomelo-files") ? "pomelo-files" : "pomelo-open", pm_have("pomelo-files") ? "pomelo-files" : "pomelo-open", dir, (char *)NULL);
		_exit(127);
	}
}

static void set_tool(int t)
{
	if (t == tool) return;
	if (typing) commit_text();
	if (sel == S_FLOAT) commit_float();
	if (t != T_SELECT) sel = S_NONE;
	if (t == T_PICK) prev_tool = tool;
	tool = t;
	dirty = 1;
}

static void act(int a)
{
	switch (a) {
	case A_NEW: guard(P_NEW); break;
	case A_OPEN: guard(P_OPEN); break;
	case A_SAVE: save_now(); break;
	case A_SAVEAS: if (typing) commit_text(); if (sel == S_FLOAT) commit_float(); open_bar(BAR_SAVEAS); break;
	case A_SHOWFILES: show_in_files(); break;
	case A_QUIT: guard(P_QUIT); break;
	case A_UNDO: undo(); break;
	case A_REDO: redo(); break;
	case A_CUT: if (sel == S_RECT || sel == S_FLOAT) { copy_selection(); delete_selection(); } break;
	case A_COPY: copy_selection(); break;
	case A_PASTE: request_paste(); break;
	case A_DELETE: delete_selection(); break;
	case A_SELALL: select_all(); break;
	case A_CROP: crop(); break;
	case A_RESIZE: open_size_card(C_RESIZE); break;
	case A_CANVAS: open_size_card(C_CANVAS); break;
	case A_ROTR: transform(0); break;
	case A_ROTL: transform(1); break;
	case A_ROT180: transform(2); break;
	case A_FLIPH: transform(3); break;
	case A_FLIPV: transform(4); break;
	case A_INVERT: invert_colors(); break;
	case A_CLEAR: clear_image(); break;
	case A_ZOOMIN: zoom_step(1, W / 2.0, top_y() + view_h() / 2.0); break;
	case A_ZOOMOUT: zoom_step(-1, W / 2.0, top_y() + view_h() / 2.0); break;
	case A_ZOOM100: set_zoom(1, W / 2.0, top_y() + view_h() / 2.0); break;
	case A_FIT: zoom_fit(); break;
	case A_GRID: show_grid = !show_grid; pm_conf_set_int("paint.grid", show_grid); break;
	}
	dirty = 1;
}

/* ------------------------------------------------------------------ */
/* 滑鼠                                                                */
/* ------------------------------------------------------------------ */

/* 原生 Wayland：游標變數存 PMWL_CURSOR_* + 1（cursor-shape）；X 用字型游標。這個程式沒有自訂的游標圖（筆刷也是十字），不用 wl_pointer 的自訂游標 */
static void set_cursor(Cursor c)
{
	if (c == cur_now) return;
	if (wl) pmwl_cursor(wl, (int)c - 1); else XDefineCursor(dpy, win, c);
	cur_now = c;
}

static void update_cursor(double x, double y)
{
	if (card || y < top_y() || y >= H - ST_H) { set_cursor(cur_arrow); return; }
	if (panning || space_down) { set_cursor(cur_hand); return; }
	if (canvas_handle_at(x, y) || sel_handle_at(x, y)) { set_cursor(cur_size); return; }
	if (tool == T_SELECT && (sel == S_RECT || sel == S_FLOAT) && in_rect(sr, to_ix(x), to_iy(y))) { set_cursor(cur_move); return; }
	set_cursor(tool == T_TEXT ? cur_text : cur_cross);
}

static void card_press(double x, double y, int button)
{
	for (int i = 0; i < ncard_btn; i++)
		if (in_rect(card_btn[i], x, y)) {
			if (card == C_ASK) ask_choose(i);
			else if (i == 0) close_card();
			else card_ok();
			return;
		}
	if (card == C_RESIZE || card == C_CANVAS) {
		for (int i = 0; i < 2; i++) if (in_rect(card_field[i], x, y)) { cfocus = i; dirty = 1; return; }
		if (in_rect(card_check, x, y)) { keep_ratio = !keep_ratio; if (keep_ratio) ratio = (double)atoi(cf[0]) / MAX(1, atoi(cf[1])); dirty = 1; }
		return;
	}
	if (card == C_COLOR && button == 1) {
		if (in_rect(sv_r, x, y)) color_drag = 1;
		else if (in_rect(hue_r, x, y)) color_drag = 2;
	}
}

static void color_drag_to(double x, double y)
{
	if (color_drag == 1) {
		ch_s = CLAMP((x - sv_r.x) / sv_r.w, 0, 1);
		ch_v = CLAMP(1 - (y - sv_r.y) / sv_r.h, 0, 1);
	} else if (color_drag == 2) ch_h = CLAMP((y - hue_r.y) / hue_r.h * 360, 0, 359.9);
	snprintf(hex_s, sizeof hex_s, "%06X", hsv_to_rgb(ch_h, ch_s, ch_v));
	dirty = 1;
}

static void pick_color(double fx, double fy, int button)
{
	int a;
	unsigned c = pixel_rgb(img, (int)floor(fx), (int)floor(fy), &a);
	if (button == 3) bg = c; else fg = c;
	tool = prev_tool == T_PICK ? T_BRUSH : prev_tool;
	dirty = 1;
}

static void canvas_press(XButtonEvent *e)
{
	double x = e->x, y = e->y, fx = to_ix(x), fy = to_iy(y);
	if (e->button == Button2 || (e->button == Button1 && space_down)) {
		panning = 1; pan_x = x; pan_y = y; pan_sx = scx; pan_sy = scy;
		return;
	}
	if (e->button != Button1 && e->button != Button3) return;
	if (in_rect(hsb_r, x, y)) { sbdrag = 1; sb_off = x - hsb_r.x; return; }
	if (in_rect(vsb_r, x, y)) { sbdrag = 2; sb_off = y - vsb_r.y; return; }
	if (typing) {   /* 打字中點別的地方：先放下文字 */
		commit_text();
		return;
	}
	int ch = e->button == Button1 ? canvas_handle_at(x, y) : 0;
	if (ch && !(tool == T_SELECT && sel_handle_at(x, y))) {
		if (sel == S_RECT) sel = S_NONE;
		crsz = ch; crsz_w = iw; crsz_h = ih;
		return;
	}
	draw_btn = e->button == Button3 ? 3 : 1;
	switch (tool) {
	case T_SELECT:
		if (e->button != Button1) return;
		if ((sel == S_FLOAT || sel == S_RECT) && sel_handle_at(x, y)) {
			if (sel == S_RECT) lift();
			sel_op = 2; sel_r0 = sr; sel_ax = fx; sel_ay = fy;
			return;
		}
		if ((sel == S_FLOAT || sel == S_RECT) && in_rect(sr, fx, fy)) {
			if (sel == S_RECT) lift();
			sel_op = 1; sel_r0 = sr; sel_ax = fx; sel_ay = fy;
			return;
		}
		if (sel == S_FLOAT) commit_float();
		sel = S_DRAG;
		ax = CLAMP(floor(fx), 0, iw); ay = CLAMP(floor(fy), 0, ih);
		sr = (Rect){ (int)ax, (int)ay, 0, 0 };
		break;
	case T_PENCIL: case T_BRUSH: case T_ERASER: case T_SPRAY:
		begin_op();
		drawing = 1;
		dx0 = dx1 = 0;
		ax = lx = cxp = fx; ay = ly = cyp = fy;
		if (tool == T_SPRAY) { spray_at(fx, fy); spray_next = pm_now_ms() + 30; }
		else stroke_seg(fx, fy, fx, fy);
		break;
	case T_FILL: {
		int a = 0, b = 0, c = 0, d = 0;
		begin_op();
		if (flood_fill(img, (int)floor(fx), (int)floor(fy), draw_btn == 3 ? bg : fg, 32, &a, &b, &c, &d)) end_op(a, b, c, d);
		else cancel_op();
		img_ver++;
		break;
	}
	case T_PICK: pick_color(fx, fy, e->button); break;
	case T_TEXT:
		if (fx < 0 || fy < 0 || fx >= iw || fy >= ih) return;
		typing = 1;
		tx = floor(fx); ty = floor(fy);
		tbuf[0] = 0;
		ime_update();
		break;
	default:   /* 直線、箭頭、形狀 */
		drawing = 1;
		ax = cxp = fx; ay = cyp = fy;
		break;
	}
	dirty = 1;
}

static void canvas_motion(double x, double y, unsigned state)
{
	double fx = to_ix(x), fy = to_iy(y);
	if (panning) { scx = pan_sx - (x - pan_x); scy = pan_sy - (y - pan_y); clamp_scroll(); dirty = 1; return; }
	if (sbdrag == 1) { double tw = hsb_r.w; scx = (x - sb_off) / MAX(1, W - tw) * (content_w() - W); clamp_scroll(); dirty = 1; return; }
	if (sbdrag == 2) { double th = vsb_r.h; scy = (y - sb_off - top_y()) / MAX(1, view_h() - th) * (content_h() - view_h()); clamp_scroll(); dirty = 1; return; }
	if (crsz) {
		if (crsz & 1) crsz_w = (int)CLAMP(lround(fx), 1, 16384);
		if (crsz & 2) crsz_h = (int)CLAMP(lround(fy), 1, 16384);
		dirty = 1;
		return;
	}
	if (sel_op == 1) {
		sr.x = sel_r0.x + (int)lround(fx - sel_ax);
		sr.y = sel_r0.y + (int)lround(fy - sel_ay);
		dirty = 1;
		return;
	}
	if (sel_op == 2) {
		int w = MAX(1, sel_r0.w + (int)lround(fx - sel_ax)), h = MAX(1, sel_r0.h + (int)lround(fy - sel_ay));
		if (state & ShiftMask) { double r = (double)surf_w(fl) / surf_h(fl); if (w / r > h) h = MAX(1, (int)lround(w / r)); else w = MAX(1, (int)lround(h * r)); }
		sr.w = w; sr.h = h;
		dirty = 1;
		return;
	}
	if (sel == S_DRAG) {
		double bx = CLAMP(floor(fx), 0, iw), by = CLAMP(floor(fy), 0, ih);
		if (state & ShiftMask) { double m = MAX(fabs(bx - ax), fabs(by - ay)); bx = ax + (bx < ax ? -m : m); by = ay + (by < ay ? -m : m); }
		sr = (Rect){ (int)MIN(ax, bx), (int)MIN(ay, by), (int)fabs(bx - ax), (int)fabs(by - ay) };
		dirty = 1;
		return;
	}
	if (!drawing) return;
	if (tool == T_PENCIL || tool == T_BRUSH || tool == T_ERASER) {
		stroke_seg(lx, ly, fx, fy);
		lx = fx; ly = fy;
	} else if (tool == T_SPRAY) {
		cxp = fx; cyp = fy;
	} else {
		cxp = fx; cyp = fy;
		if (state & ShiftMask) constrain(&cxp, &cyp);
		dirty = 1;
	}
}

static void canvas_release(XButtonEvent *e)
{
	if (panning && (e->button == Button2 || e->button == Button1)) { panning = 0; return; }
	if (sbdrag) { sbdrag = 0; dirty = 1; return; }
	if (crsz) { int w = crsz_w, h = crsz_h; crsz = 0; resize_canvas(w, h); dirty = 1; return; }
	if (sel_op) { if (memcmp(&sr, &sel_r0, sizeof sr)) fl_changed = 1; sel_op = 0; dirty = 1; return; }
	if (sel == S_DRAG) {
		sel = sr.w > 0 && sr.h > 0 ? S_RECT : S_NONE;
		dirty = 1;
		return;
	}
	if (!drawing) return;
	if ((e->button == Button1 && draw_btn != 1) || (e->button == Button3 && draw_btn != 3)) return;
	drawing = 0;
	if (tool == T_PENCIL || tool == T_BRUSH || tool == T_ERASER || tool == T_SPRAY) end_op(dx0, dy0, dx1 - dx0, dy1 - dy0);
	else { if (e->state & ShiftMask) constrain(&cxp, &cyp); shape_commit(); }
	dirty = 1;
}

static void toolbar_press(XButtonEvent *e)
{
	double x = e->x, y = e->y;
	for (int t = 0; t < NTOOLS; t++) if (in_rect(tool_r[t], x, y)) { set_tool(t); return; }
	if (in_rect(width_r, x, y)) { width_menu(); return; }
	if (in_rect(bold_r, x, y)) { text_bold = !text_bold; dirty = 1; return; }
	for (int i = 0; i < 3; i++) if (in_rect(fill_r[i], x, y)) { fillmode = i; dirty = 1; return; }
	if (in_rect(swap_r, x, y)) { unsigned t = fg; fg = bg; bg = t; dirty = 1; return; }
	if (in_rect(fg_r, x, y)) { open_color_card(0); return; }
	if (in_rect(bg_r, x, y)) { open_color_card(1); return; }
	for (int i = 0; i < 20; i++) if (in_rect(pal_r[i], x, y)) { if (e->button == Button3) bg = palette[i]; else fg = palette[i]; dirty = 1; return; }
	for (int i = 0; i < ncustom; i++) if (in_rect(cust_r[i], x, y)) { if (e->button == Button3) bg = custom[i]; else fg = custom[i]; dirty = 1; return; }
	for (int i = ncustom; i < 8; i++) if (in_rect(cust_r[i], x, y)) { open_color_card(0); return; }
	if (in_rect(plus_r, x, y)) open_color_card(e->button == Button3);
}

static void button_press(XButtonEvent *e)
{
	double x = e->x, y = e->y;
	if (card) { card_press(x, y, (int)e->button); dirty = 1; return; }
	if (y < MENU_H) { for (int i = 0; i < 4; i++) if (in_rect(menu_r[i], x, y)) { open_menu(i); return; } return; }
	if (y < MENU_H + TB_H) { if (e->button == Button1 || e->button == Button3) toolbar_press(e); return; }
	if (bar && y < top_y()) return;
	if (y >= H - ST_H) {
		if (e->button != Button1) return;
		if (in_rect(zin_r, x, y)) act(A_ZOOMIN);
		else if (in_rect(zout_r, x, y)) act(A_ZOOMOUT);
		else if (in_rect(zpct_r, x, y)) zoom_menu();
		return;
	}
	/* 滾輪 */
	if (e->button >= Button4 && e->button <= 7) {
		int up = e->button == Button4, left = e->button == 6;
		if (e->state & ControlMask) { if (e->button <= Button5) zoom_step(up ? 1 : -1, x, y); }
		else if ((e->state & ShiftMask) || e->button >= 6) scx += (up || left ? -60 : 60);
		else scy += up ? -60 : 60;
		clamp_scroll();
		dirty = 1;
		return;
	}
	canvas_press(e);
}

/* ------------------------------------------------------------------ */
/* 鍵盤                                                                */
/* ------------------------------------------------------------------ */

static void pop_utf8(char *s)
{
	size_t n = strlen(s);
	while (n > 0 && ((unsigned char)s[n - 1] & 0xc0) == 0x80) n--;
	if (n > 0) n--;
	s[n] = 0;
}

static void append(char *s, size_t cap, const char *t)
{
	size_t n = strlen(s), k = strlen(t);
	if (n + k < cap) memcpy(s + n, t, k + 1);
}

/* 欄位打字：digits＝只收數字、hex＝只收 0-9A-F */
static int field_key(char *s, size_t cap, KeySym ks, const char *buf, int len, int digits, int hex)
{
	if (ks == XK_BackSpace) { pop_utf8(s); return 1; }
	if (len <= 0 || (unsigned char)buf[0] < 0x20 || buf[0] == 0x7f) return 0;
	char t[64];
	snprintf(t, sizeof t, "%.*s", len, buf);
	if (digits || hex) {
		for (char *c = t; *c; c++) if (!(isdigit((unsigned char)*c) || (hex && isxdigit((unsigned char)*c)))) return 1;
		if (hex) for (char *c = t; *c; c++) *c = (char)toupper((unsigned char)*c);
	}
	append(s, cap, t);
	return 1;
}

static void card_key(KeySym ks, const char *buf, int len)
{
	if (ks == XK_Escape) { if (card == C_ASK && ask_kind == K_UNSAVED) pending = P_NONE; close_card(); return; }
	if (card == C_ASK) {
		if (ks == XK_Return || ks == XK_KP_Enter) ask_choose(ask_kind == K_UNSAVED ? 2 : 1);
		return;
	}
	if (ks == XK_Return || ks == XK_KP_Enter) { card_ok(); return; }
	if (card == C_COLOR) {
		if (field_key(hex_s, 7, ks, buf, len, 0, 1) && strlen(hex_s) == 6) rgb_to_hsv((unsigned)strtoul(hex_s, NULL, 16), &ch_h, &ch_s, &ch_v);
		dirty = 1;
		return;
	}
	if (ks == XK_Tab || ks == XK_ISO_Left_Tab) { cfocus = !cfocus; dirty = 1; return; }
	if (field_key(cf[cfocus], 6, ks, buf, len, 1, 0)) sync_ratio(cfocus);
	dirty = 1;
}

static void keypress(XKeyEvent *e)
{
	char buf[64];
	KeySym ks = 0;
	Status st;
	KeySym wk0;
	int len = pmwl_xkey(e, buf, sizeof buf - 1, &ks, &wk0);   /* 原生 Wayland 轉出來的事件 */
	if (len < 0) len = xic && ime_on ? Xutf8LookupString(xic, e, buf, sizeof buf - 1, &ks, &st) : XLookupString(e, buf, sizeof buf - 1, &ks, NULL);
	if (len < 0) len = 0;
	buf[len] = 0;
	int ctrl = !!(e->state & ControlMask), shift = !!(e->state & ShiftMask);
	if (card) { card_key(ks, buf, len); dirty = 1; return; }
	if (bar && !ctrl) {
		if (ks == XK_Escape) { close_bar(); pending = P_NONE; return; }
		if (ks == XK_Return || ks == XK_KP_Enter) { bar_enter(); return; }
		if (ks == XK_Tab) { complete_path(); return; }
		field_key(bar_s, sizeof bar_s, ks, buf, len, 0, 0);
		dirty = 1;
		return;
	}
	if (typing && !ctrl) {
		if (ks == XK_Escape) { typing = 0; tbuf[0] = 0; ime_update(); }
		else if (ks == XK_Return || ks == XK_KP_Enter) append(tbuf, sizeof tbuf, "\n");
		else if (ks == XK_BackSpace) pop_utf8(tbuf);
		else if (len > 0 && (unsigned char)buf[0] >= 0x20 && buf[0] != 0x7f) append(tbuf, sizeof tbuf, buf);
		dirty = 1;
		return;
	}
	if (ctrl) {
		KeySym k = e->display ? XLookupKeysym(e, 0) : wk0;
		switch (k) {
		case XK_n: act(shift ? A_CLEAR : A_NEW); return;
		case XK_o: act(A_OPEN); return;
		case XK_s: act(shift ? A_SAVEAS : A_SAVE); return;
		case XK_q: act(A_QUIT); return;
		case XK_z: act(shift ? A_REDO : A_UNDO); return;
		case XK_y: act(A_REDO); return;
		case XK_x: act(shift ? A_CROP : A_CUT); return;
		case XK_c: act(A_COPY); return;
		case XK_v: if (typing) commit_text(); act(A_PASTE); return;
		case XK_a: act(A_SELALL); return;
		case XK_r: act(A_RESIZE); return;
		case XK_e: act(A_CANVAS); return;
		case XK_i: if (shift) act(A_INVERT); return;
		case XK_plus: case XK_equal: case XK_KP_Add: act(A_ZOOMIN); return;
		case XK_minus: case XK_KP_Subtract: act(A_ZOOMOUT); return;
		case XK_0: case XK_KP_0: act(A_FIT); return;
		case XK_1: case XK_KP_1: act(A_ZOOM100); return;
		}
		return;
	}
	if (ks == XK_F10) { open_menu(0); return; }
	if (ks == XK_Escape) {
		if (drawing) { drawing = 0; cancel_op(); }
		else if (sel == S_FLOAT) commit_float();
		else if (sel != S_NONE) sel = S_NONE;
		crsz = 0;
		dirty = 1;
		return;
	}
	if (ks == XK_Delete || ks == XK_KP_Delete) { act(A_DELETE); return; }
	if (ks == XK_space) { space_down = 1; set_cursor(cur_hand); return; }
	/* 方向鍵：移動選取的內容 */
	if ((sel == S_RECT || sel == S_FLOAT) && (ks == XK_Left || ks == XK_Right || ks == XK_Up || ks == XK_Down)) {
		if (sel == S_RECT) lift();
		int d = shift ? 10 : 1;
		if (ks == XK_Left) sr.x -= d; else if (ks == XK_Right) sr.x += d; else if (ks == XK_Up) sr.y -= d; else sr.y += d;
		fl_changed = 1;
		dirty = 1;
		return;
	}
	if (ks == XK_bracketleft && width_i > 0) { width_i--; dirty = 1; return; }
	if (ks == XK_bracketright && width_i < (int)LEN(widths) - 1) { width_i++; dirty = 1; return; }
	if (ks == XK_x) { unsigned t = fg; fg = bg; bg = t; dirty = 1; return; }
	for (int t = 0; t < NTOOLS; t++) if (tool_keys[t] && (KeySym)tool_keys[t] == ks) { set_tool(t); return; }
}

/* ------------------------------------------------------------------ */
/* 主程式                                                              */
/* ------------------------------------------------------------------ */

static cairo_surface_t *icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	pm_rrect(cr, 10, 10, 108, 108, 26, 26);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 10, 0, 118);
	cairo_pattern_add_color_stop_rgb(g, 0, 1.0, 0.62, 0.38);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.93, 0.33, 0.45);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	/* 調色盤 */
	cairo_save(cr);
	cairo_translate(cr, 58, 66);
	cairo_scale(cr, 1.0, 0.82);
	cairo_arc(cr, 0, 0, 36, 0, 2 * M_PI);
	cairo_restore(cr);
	cairo_new_sub_path(cr);
	cairo_arc_negative(cr, 66, 82, 7, 0, 2 * M_PI);
	cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_fill(cr);
	static const unsigned dots[] = { 0xe53935, 0xfdd835, 0x43a047, 0x1e88e5 };
	static const double dp[][2] = { { 38, 60 }, { 52, 48 }, { 70, 48 }, { 82, 62 } };
	for (int i = 0; i < 4; i++) { cairo_arc(cr, dp[i][0], dp[i][1], 6.5, 0, 2 * M_PI); set_rgb(cr, dots[i]); cairo_fill(cr); }
	/* 筆刷 */
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_width(cr, 7);
	cairo_set_source_rgb(cr, 0.35, 0.22, 0.12);
	cairo_move_to(cr, 104, 26);
	cairo_line_to(cr, 78, 70);
	cairo_stroke(cr);
	cairo_move_to(cr, 79, 66);
	cairo_curve_to(cr, 70, 70, 70, 80, 64, 86);
	cairo_curve_to(cr, 76, 86, 84, 80, 84, 70);
	cairo_close_path(cr);
	cairo_set_source_rgb(cr, 0.12, 0.53, 0.9);
	cairo_fill(cr);
	cairo_destroy(cr);
	return s;
}

static void dispatch(XEvent *ev)
{
	char **dropped;
	int nd = wl ? -1 : pm_dnd_event(dpy, ev, &dropped);
	if (nd >= 0) {   /* 拖進來的圖：打開第一個（有沒存的修改會先問） */
		if (nd > 0) {
			snprintf(pending_path, sizeof pending_path, "%s", dropped[0]);
			pm_dnd_free(dropped, nd);
			guard(P_OPENPATH);
		}
		return;
	}
	switch (ev->type) {
	case Expose:   /* 露出來的地方：畫面沒變就直接從存好的畫面貼回去 */
		if (wl) dirty = 1;
		else if (back && back_w == W && back_h == H && !dirty)
			XCopyArea(dpy, back, win, gc, ev->xexpose.x, ev->xexpose.y, (unsigned)ev->xexpose.width, (unsigned)ev->xexpose.height, ev->xexpose.x, ev->xexpose.y);
		else if (!ev->xexpose.count) dirty = 1;
		break;
	case ConfigureNotify:
		if (ev->xconfigure.width != W || ev->xconfigure.height != H) { W = ev->xconfigure.width; H = ev->xconfigure.height; clamp_scroll(); dirty = 1; }
		break;
	case FocusIn: focused = 1; ime_on = 0; ime_update(); dirty = 1; break;
	case FocusOut: focused = 0; if (xic && ime_on && !wl) XUnsetICFocus(xic); if (wl && ime_on) pmwl_ime(wl, 0, 0, 0, 0); ime_on = 0; space_down = 0; break;
	case KeyPress: keypress(&ev->xkey); break;
	case KeyRelease:
		if ((ev->xkey.display ? XLookupKeysym(&ev->xkey, 0) : ({ KeySym k0 = 0; pmwl_xkey(&ev->xkey, NULL, 0, NULL, &k0); k0; })) == XK_space && space_down) { space_down = 0; update_cursor(mouse_x, mouse_y); }
		break;
	case ButtonPress: button_press(&ev->xbutton); break;
	case ButtonRelease:
		if (card) { color_drag = 0; break; }
		canvas_release(&ev->xbutton);
		break;
	case MotionNotify: {
		double x = ev->xmotion.x, y = ev->xmotion.y;
		mouse_x = x; mouse_y = y; mouse_in = 1;
		if (card) { if (color_drag) color_drag_to(x, y); update_cursor(x, y); break; }
		int ht = -1, hm = -1;
		for (int t = 0; t < NTOOLS; t++) if (in_rect(tool_r[t], x, y)) ht = t;
		if (ht != hover_tool) { hover_tool = ht; dirty = 1; }
		(void)hm;
		canvas_motion(x, y, ev->xmotion.state);
		update_cursor(x, y);
		dirty = 1;   /* 狀態列的座標 */
		break;
	}
	case LeaveNotify: mouse_in = 0; hover_tool = -1; dirty = 1; break;
	case ClientMessage:
		if ((Atom)ev->xclient.data.l[0] == a_delete) act(A_QUIT);
		break;
	case SelectionRequest: on_selrequest(&ev->xselectionrequest); break;
	case SelectionNotify: if (ev->xselection.property == a_paste || ev->xselection.property == None) on_selnotify(&ev->xselection); break;
	case PropertyNotify:
		if (incr_event(&ev->xproperty)) break;
		if (paste_incr_event(&ev->xproperty)) break;
		if (pm_conf_changed(dpy, ev)) {
			pm_set_theme(pm_conf_int("appearance.dark", 0), pm_conf_color("appearance.accent", 0));
			colors();
			dirty = 1;
		}
		break;
	}
}

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	setlocale(LC_ALL, "");
	/* Wayland 工作階段（POMELO_BACKEND=x11 可強制走 X）：原生視窗，不開 X 連線 */
	int native = pmwl_connect();
	if (native) { pm_ui_native = 1; a_delete = PMWL_XCLOSE; }
	else if (!(dpy = XOpenDisplay(NULL))) { fprintf(stderr, "pomelo-paint: %s\n", _("無法開啟 X display")); return 1; }
	signal(SIGCHLD, SIG_IGN);   /* 開檔案管理員的子行程不用等 */
	pm_conf_load();
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), pm_conf_num("appearance.font_size", 13),
	        pm_conf_int("appearance.dark", 0), pm_conf_get("appearance.icon_theme", "Yaru"));
	pm_set_theme(pm_conf_int("appearance.dark", 0), pm_conf_color("appearance.accent", 0));
	colors();
	show_grid = pm_conf_int("paint.grid", 1);
	load_custom();
	srand48(time(NULL));

	Rect m = { 0, 0, 1280, 720 };
	if (native) { Rect o[8]; if (pmwl_outputs(o, 8) > 0) m = o[0]; }
	else { pm_update_monitors(); m = mons[pm_pointer_mon()]; }
	W = MAX(640, MIN(1180, m.w - 60));
	H = MAX(400, MIN(800, m.h - 80));
	if (native) {
		wl = pmwl_window(_("繪圖"), "pomelo-paint", W, H, 640, 400, NULL);
		if (!wl) { fprintf(stderr, "pomelo-paint: %s\n", _("無法開啟 Wayland 視窗")); return 1; }
		win = PMWL_XID(wl);
		pmwl_want(wl, PMWL_IN_KEYUP | PMWL_IN_PREEDIT);   /* 按住空白鍵拖曳：放開要收到 KeyRelease */
		static const char *const uri[] = { "text/uri-list" };
		pmwl_dnd_target(wl, uri, 1, PMWL_DND_COPY);   /* 拖圖進來 */
		cur_cross = PMWL_CURSOR_CROSSHAIR + 1; cur_move = PMWL_CURSOR_MOVE + 1; cur_size = PMWL_CURSOR_RESIZE_NWSE + 1;
		cur_text = PMWL_CURSOR_TEXT + 1; cur_arrow = PMWL_CURSOR_DEFAULT + 1; cur_hand = PMWL_CURSOR_GRAB + 1;
		cur_now = cur_arrow;
		new_image(1200, 800);
		if (argc > 1) {
			struct stat st;
			if (!stat(argv[1], &st)) open_file(argv[1]);
			else { char m2[PATH_MAX + 64]; snprintf(m2, sizeof m2, _("找不到「%s」"), argv[1]); say(m2); }
		}
		set_title();
		goto loop;
	}
	a_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
	a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
	a_targets = XInternAtom(dpy, "TARGETS", False);
	a_clipboard = XInternAtom(dpy, "CLIPBOARD", False);
	a_png = XInternAtom(dpy, "image/png", False);
	a_incr = XInternAtom(dpy, "INCR", False);
	a_paste = XInternAtom(dpy, "POMELO_PAINT_PASTE", False);
	a_netname = XInternAtom(dpy, "_NET_WM_NAME", False);
	/* 不設底色：被蓋住再露出來時不會先閃一下底色。另外請 X 伺服器保留被蓋住的畫面（backing store），
	 * 小柚之類的視窗從上面走過時就不用一直重畫 */
	XSetWindowAttributes wa = { .background_pixmap = None, .bit_gravity = NorthWestGravity, .backing_store = WhenMapped,
	                            .event_mask = ExposureMask | KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask |
	                                          PointerMotionMask | LeaveWindowMask | StructureNotifyMask | FocusChangeMask | PropertyChangeMask };
	win = XCreateWindow(dpy, pm_root, m.x + (m.w - W) / 2, m.y + (m.h - H) / 2, W, H, 0, CopyFromParent, InputOutput, CopyFromParent,
	                    CWBackPixmap | CWBitGravity | CWBackingStore | CWEventMask, &wa);
	XClassHint ch = { "pomelo-paint", "Pomelo-paint" };
	XSizeHints *sz = XAllocSizeHints();
	sz->flags = PMinSize;
	sz->min_width = 640; sz->min_height = 400;
	XWMHints wm = { .flags = InputHint, .input = True };
	XSetWMProperties(dpy, win, NULL, NULL, NULL, 0, sz, &wm, &ch);
	XFree(sz);
	XSetWMProtocols(dpy, win, &a_delete, 1);
	pm_dnd_accept(dpy, win);   /* 收拖進來的檔案 */
	long pid = getpid();
	XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_PID", False), XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&pid, 1);
	cairo_surface_t *is = icon(64);
	unsigned long *dd = malloc((2 + 64 * 64) * sizeof(unsigned long));
	if (dd) {
		dd[0] = 64; dd[1] = 64;
		unsigned *px = (unsigned *)cairo_image_surface_get_data(is);
		for (int i = 0; i < 64 * 64; i++) dd[2 + i] = px[i];
		XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_ICON", False), XA_CARDINAL, 32, PropModeReplace, (unsigned char *)dd, 2 + 64 * 64);
		free(dd);
	}
	cairo_surface_destroy(is);
	cur_cross = XCreateFontCursor(dpy, XC_crosshair);
	cur_move = XCreateFontCursor(dpy, XC_fleur);
	cur_size = XCreateFontCursor(dpy, XC_bottom_right_corner);
	cur_text = XCreateFontCursor(dpy, XC_xterm);
	cur_arrow = XCreateFontCursor(dpy, XC_left_ptr);
	cur_hand = XCreateFontCursor(dpy, XC_hand2);
	XkbSetDetectableAutoRepeat(dpy, True, NULL);   /* 按住空白鍵拖曳：放開時才收到 KeyRelease */

	new_image(1200, 800);
	if (argc > 1) {
		struct stat st;
		if (!stat(argv[1], &st)) open_file(argv[1]);
		else { char m2[PATH_MAX + 64]; snprintf(m2, sizeof m2, _("找不到「%s」"), argv[1]); say(m2); }
	}
	set_title();
	pm_xim_attach(dpy, &xim, &xic, win);
	if (xic) XUnsetICFocus(xic);
	pm_conf_watch(dpy);
	XMapWindow(dpy, win);

loop:;
	int xfd = dpy ? ConnectionNumber(dpy) : -1;
	for (;;) {
		if (wl) {
			/* 原生：事件處理跟 X 版共用（轉成 XEvent）；噴槍、提示訊息要定時醒來 */
			long now = pm_now_ms();
			if (drawing && tool == T_SPRAY && now >= spray_next) { spray_at(cxp, cyp); spray_next = now + 30; }
			if (toast_until && now >= toast_until) { toast_until = 0; dirty = 1; }
			if (dirty) { draw(); dirty = 0; }
			long wait = -1;
			if (drawing && tool == T_SPRAY) wait = MAX(0, spray_next - pm_now_ms());
			else if (toast_until) wait = MAX(0, toast_until - pm_now_ms() + 5);
			PmwEvent pe;
			int got = pmwl_next(&pe, wait);
			while (got) {
				XEvent ev;
				switch (pe.type) {
				case PMW_CONF:
					pm_set_theme(pm_conf_int("appearance.dark", 0), pm_conf_color("appearance.accent", 0));
					colors();
					dirty = 1;
					break;
				case PMW_DND_DROP: {   /* 拖進來的圖：打開第一個（有沒存的修改會先問） */
					char **dropped;
					int nd = pmwl_dnd_files(&dropped);
					if (nd > 0) {
						snprintf(pending_path, sizeof pending_path, "%s", dropped[0]);
						pm_dnd_free(dropped, nd);
						guard(P_OPENPATH);
					}
					break;
				}
				default: if (pmwl_to_xevent(&pe, &ev)) dispatch(&ev);
				}
				got = pmwl_next(&pe, 0);
			}
			continue;
		}
		while (XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			if (XFilterEvent(&ev, None)) continue;
			dispatch(&ev);
		}
		long now = pm_now_ms();
		if (drawing && tool == T_SPRAY && now >= spray_next) { spray_at(cxp, cyp); spray_next = now + 30; }
		if (toast_until && now >= toast_until) { toast_until = 0; dirty = 1; }
		if (dirty) { draw(); dirty = 0; }
		long wait = -1;
		if (drawing && tool == T_SPRAY) wait = MAX(0, spray_next - pm_now_ms());
		else if (toast_until) wait = MAX(0, toast_until - pm_now_ms() + 5);
		fd_set fds;
		FD_ZERO(&fds);
		FD_SET(xfd, &fds);
		struct timeval tv = { wait / 1000, (wait % 1000) * 1000 };
		select(xfd + 1, &fds, NULL, NULL, wait >= 0 ? &tv : NULL);
	}
}
