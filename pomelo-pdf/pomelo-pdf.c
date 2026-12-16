/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-pdf — Pomelo PDF 閱讀器（PDF 核心是自己寫的，見 pdf.h 與 docs/PDF.md）
 *
 * 介面：上面是選單列與工具列（側邊欄、上下頁、頁碼、縮放、旋轉、搜尋），左邊是縮圖／書籤，
 * 中間是連續捲動的頁面；可以開好幾個分頁。從檔案管理員再打開別的 PDF，會變成這個視窗的新分頁。
 * 工具列的「註解」「填寫與簽名」「整理頁面」「編輯內容」會在下面多一排工具；每次修改產生一個新版本（整份檔案在記憶體），
 * 復原就是換回上一版，存檔時把目前的版本寫出去。
 * 數位簽章（pdf-sign.c）：打開或改過文件就重新驗證，有簽章欄位時上方有狀態列、側邊欄有「簽章」分頁；
 * 「用憑證簽署…」用 ~/.local/share/pomelo/digital-ids 裡的 .p12，或讀卡機上的憑證（自然人憑證等，見 pdf-p11.c）；
 * 信任清單在 ~/.local/share/pomelo/trusted-certs。可以加上時間戳記（pdf.timestamp、pdf.tsa_url）。
 *
 * 用法：pomelo-pdf [--new-window] [檔案…]
 *       pomelo-pdf --render 檔案 頁 dpi 輸出.png｜--text 檔案 [頁]｜--info 檔案（命令列，測試用；寫檔的測試見 pdf-cli.c）
 * 快捷鍵：Ctrl+O 開啟、Ctrl+S 儲存、Ctrl+Shift+S 另存新檔、Ctrl+Z 復原、Ctrl+Shift+Z／Ctrl+Y 重做、Delete 刪除註解或頁面、
 *   Ctrl+W 關閉分頁、Ctrl+P 列印、Ctrl+D 文件內容、Ctrl+F 尋找（Enter／F3 下一個）、
 *   Ctrl+C 拷貝、Ctrl+A 全選這一頁、Ctrl+加號／減號 縮放、Ctrl+0 符合頁面、Ctrl+1 實際大小、Ctrl+2 符合寬度、
 *   Ctrl+Shift+加號／減號 旋轉、PageUp／PageDown、Home／End、Ctrl+Shift+N 跳到第幾頁、F4 側邊欄、F11／Ctrl+L 全螢幕、
 *   H 手形工具、V 選取工具；Ctrl+滾輪縮放、中鍵拖曳移動
 *
 * 畫頁面與抽文字都在背景執行緒（各自開一個 Pdf，共用同一份檔案內容），主執行緒只管畫面，不會卡住。
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <pomelo-wl.h>
#include <pomelo-dnd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include "pdf.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <pthread.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <wctype.h>

int pdf_cli(int argc, char **argv);

#define MENU_H 30
#define TB_H 44
#define TAB_H 32
#define GAP 14
#define MARGIN 18
#define THUMB_W 118
#define MAX_DOCS 32
#define TILE 1024
#define BIG_PAGE (6 * 1024 * 1024)   /* 一頁超過這麼多像素就分成好幾格畫 */
#define CACHE_MAX ((size_t)256 << 20)
#define BASE ((double)96 / 72)        /* 100% = 每英吋 96 像素 */

/* ------------------------------------------------------------------ */
/* 文件                                                                */
/* ------------------------------------------------------------------ */

typedef struct { int depth, has_kids; PdfOutline *o; } OItem;
typedef struct { int page, i, n; } Hit;
typedef struct { int from; unsigned char tiles, text; } PMap;   /* 新版本的這一頁來自上一版的哪一頁；畫好的圖、文字還能不能用 */
typedef struct { PdfData *data; PMap *map; int n; } Ver;        /* map：這一版從上一版來的對照（n = 這一版的頁數） */

typedef struct Doc {
	char path[PATH_MAX], title[256];
	PdfData *data;
	Pdf *pm, *pr, *pt;               /* 主執行緒、繪圖執行緒、文字執行緒各一個 */
	char pw[256];
	int npages;
	double *w, *h;                   /* 每頁大小（點；含頁面的 /Rotate，不含使用者旋轉） */
	double zoom;
	int fit;                         /* 0 自訂、1 符合寬度、2 符合頁面 */
	int rot;                         /* 使用者旋轉 0～3（×90°） */
	double sx, sy;
	double *py, total_h, max_w;      /* 版面：每頁頂端的 y（像素） */
	PdfOutline *outline;
	OItem *items;
	int nitems;
	unsigned char *open_nodes;       /* 大綱展開狀態（依 items 順序記；重建時沿用） */
	PdfText *text;
	unsigned char *tstate;           /* 0 還沒、1 排隊中、2 好了 */
	PdfLink **links;
	int *nlinks;
	int sel;                         /* 有選取 */
	int sa_p, sa_c, sb_p, sb_c;      /* 選取的起點與終點（頁、字） */
	Hit *hits;
	int nhits, cur_hit, hits_cap;
	char hit_query[256];
	int jobs, closed;                /* 背景執行緒還拿著的工作數、已經放掉 Pdf 的執行緒數 */
	int dead;
	double side_sy, outline_sy;
	int perms;
	int last_cp;                     /* 上次畫的時候是第幾頁（縮圖面板跟著捲） */
	/* 修改：每改一次產生一個新版本（整個檔案在記憶體裡），復原就是回到上一版 */
	Ver *hist;
	int nhist, hpos, saved;          /* saved：存檔時是第幾版（-1 = 目前的檔案跟任何一版都不一樣） */
	int ver;                         /* 版本號碼，背景執行緒看它決定要不要重開 */
	int pr_ver, pt_ver;
	int is_new;                      /* 合併、擷取出來的新文件，還沒存過 */
	char opw[256];                   /* 擁有者密碼（解除修改限制） */
	pthread_mutex_t mu;              /* 保護 data、ver（背景執行緒開檔用） */
	PdfAnnotInfo **ann;              /* 每頁可以編輯的註解（需要時才讀） */
	int *nann;
	unsigned char *ann_ok;
	PdfFormField **form;             /* 每頁可以填的表單欄位（需要時才讀） */
	int *nform;
	unsigned char *form_ok;
	int asel_p, asel_i;              /* 選取的註解（ann 裡的第幾個；-1 = 沒有） */
	unsigned char *osel;             /* 整理頁面：選取的頁 */
	int ofocus;
	double org_sy;
	PdfSigInfo *dsig;                /* 數位簽章（簽章欄位）與驗證結果 */
	int ndsig;
	double sig_sy;
} Doc;

static Doc *docs[MAX_DOCS];
static int ndocs, cur = -1;
#define D (cur >= 0 ? docs[cur] : NULL)

/* ------------------------------------------------------------------ */
/* 背景工作與快取                                                       */
/* ------------------------------------------------------------------ */

enum { J_RENDER, J_THUMB, J_TEXT, J_CLOSE };
typedef struct Job { int kind; Doc *d; int page, rot, x, y, w, h, prio; double scale; struct Job *next; } Job;
typedef struct Res {
	int kind; Doc *d; int page, rot, x, y, w, h, ver; double scale;
	cairo_surface_t *s;
	PdfText text;
	PdfLink *links;
	int nlinks;
	struct Res *next;
} Res;
typedef struct { pthread_mutex_t mu; pthread_cond_t cv; Job *q, *cur; volatile int cancel; int text; } Worker;
static Worker wr = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, NULL, 0, 0 };
static Worker wt = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, NULL, 0, 1 };
static pthread_mutex_t done_mu = PTHREAD_MUTEX_INITIALIZER;
static Res *done;
static int wake_fd[2];

static void *worker_main(void *arg)
{
	Worker *w = arg;
	for (;;) {
		pthread_mutex_lock(&w->mu);
		while (!w->q) pthread_cond_wait(&w->cv, &w->mu);
		Job **best = &w->q;
		for (Job **j = &w->q; *j; j = &(*j)->next) if ((*j)->prio < (*best)->prio) best = j;
		Job *job = *best;
		*best = job->next;
		w->cur = job;
		w->cancel = 0;
		pthread_mutex_unlock(&w->mu);
		Doc *d = job->d;
		Pdf **pp = w->text ? &d->pt : &d->pr;
		int *pv = w->text ? &d->pt_ver : &d->pr_ver;
		Res *r = calloc(1, sizeof *r);
		if (!r) abort();
		r->kind = job->kind; r->d = d; r->page = job->page; r->rot = job->rot; r->scale = job->scale;
		r->x = job->x; r->y = job->y; r->w = job->w; r->h = job->h;
		if (job->kind == J_CLOSE) {
			if (*pp) pdf_close(*pp);
			*pp = NULL;
		} else {
			pthread_mutex_lock(&d->mu);
			if (*pp && *pv != d->ver) { pdf_close(*pp); *pp = NULL; }   /* 文件改過了：開新的版本 */
			if (!*pp && !d->dead) {
				char err[256];
				*pp = pdf_open(d->data, err, sizeof err);
				if (*pp && (*pp)->need_password && !pdf_unlock(*pp, d->pw)) { pdf_close(*pp); *pp = NULL; }
				*pv = d->ver;
			}
			r->ver = d->ver;
			pthread_mutex_unlock(&d->mu);
			if (*pp && !d->dead) {
				if (job->kind == J_TEXT) {
					pdf_page_text(*pp, job->page, &r->text);
					r->nlinks = pdf_links(*pp, job->page, &r->links);
				} else {
					PdfRenderOpts o = { .scale = job->scale, .ox = job->x, .oy = job->y, .w = job->w, .h = job->h, .rotate = job->rot * 90,
					                    .annots = 1, .cancel = &w->cancel };
					r->s = pdf_render(*pp, job->page, &o);
					if (w->cancel && r->s) { cairo_surface_destroy(r->s); r->s = NULL; }
				}
			}
		}
		pthread_mutex_lock(&done_mu);
		r->next = done;
		done = r;
		pthread_mutex_unlock(&done_mu);
		if (write(wake_fd[1], "x", 1) < 0) { /* 管線滿了也沒關係 */ }
		pthread_mutex_lock(&w->mu);
		w->cur = NULL;
		pthread_mutex_unlock(&w->mu);
		free(job);
	}
	return NULL;
}

static void enqueue(Worker *w, int kind, Doc *d, int page, double scale, int rot, int x, int y, int wd, int ht, int prio)
{
	Job *j = calloc(1, sizeof *j);
	if (!j) return;
	*j = (Job){ kind, d, page, rot, x, y, wd, ht, prio, scale, NULL };
	d->jobs++;
	pthread_mutex_lock(&w->mu);
	j->next = w->q;
	w->q = j;
	pthread_cond_signal(&w->cv);
	pthread_mutex_unlock(&w->mu);
}

/* 拿掉排隊中、不需要的工作（keep 回傳 1 的留著） */
static void prune(Worker *w, int (*keep)(Job *))
{
	pthread_mutex_lock(&w->mu);
	for (Job **j = &w->q; *j;) {
		if ((*j)->kind == J_CLOSE || keep(*j)) { j = &(*j)->next; continue; }
		Job *x = *j;
		*j = x->next;
		x->d->jobs--;
		free(x);
	}
	pthread_mutex_unlock(&w->mu);
}

static int queued(Worker *w, int kind, Doc *d, int page, double scale, int rot, int x, int y)
{
	int r = 0;
	pthread_mutex_lock(&w->mu);
	for (Job *j = w->cur; j && !r; j = NULL)
		if (j->kind == kind && j->d == d && j->page == page && j->scale == scale && j->rot == rot && j->x == x && j->y == y) r = 1;
	for (Job *j = w->q; j && !r; j = j->next)
		if (j->kind == kind && j->d == d && j->page == page && j->scale == scale && j->rot == rot && j->x == x && j->y == y) r = 1;
	pthread_mutex_unlock(&w->mu);
	return r;
}

typedef struct { Doc *d; int page, rot, x, y, w, h, thumb, ver; double scale; cairo_surface_t *s; long used; } Tile;
static Tile *tiles;
static int ntiles, tcap;
static size_t cache_bytes;
static long tick;

static Tile *tile_find(Doc *d, int page, double scale, int rot, int x, int y, int thumb)
{
	for (int i = 0; i < ntiles; i++) {
		Tile *t = &tiles[i];
		if (t->d == d && t->page == page && t->scale == scale && t->rot == rot && t->x == x && t->y == y && t->thumb == thumb && t->ver == d->ver) { t->used = ++tick; return t; }
	}
	return NULL;
}

/* 目前版本的；沒有就拿上一版的頂著（只改了註解的頁，內容差不多） */
static Tile *tile_find_any(Doc *d, int page, double scale, int rot, int x, int y, int thumb)
{
	Tile *t = tile_find(d, page, scale, rot, x, y, thumb);
	if (t) return t;
	for (int i = 0; i < ntiles; i++) {
		t = &tiles[i];
		if (t->d == d && t->page == page && t->scale == scale && t->rot == rot && t->x == x && t->y == y && t->thumb == thumb) return t;
	}
	return NULL;
}

static void tile_drop(int i)
{
	cache_bytes -= (size_t)tiles[i].w * (size_t)tiles[i].h * 4;
	cairo_surface_destroy(tiles[i].s);
	tiles[i] = tiles[--ntiles];
}

static void tile_add(Res *r, int thumb)
{
	if (!r->s) return;
	if (ntiles == tcap) {
		int nc = tcap ? tcap * 2 : 128;
		Tile *nt = realloc(tiles, (size_t)nc * sizeof *nt);
		if (!nt) { cairo_surface_destroy(r->s); return; }
		tiles = nt;
		tcap = nc;
	}
	int w = cairo_image_surface_get_width(r->s), h = cairo_image_surface_get_height(r->s);
	/* 同一格舊版本的不要了 */
	for (int i = 0; i < ntiles;) {
		Tile *t = &tiles[i];
		if (t->d == r->d && t->page == r->page && t->scale == r->scale && t->rot == r->rot && t->x == r->x && t->y == r->y && t->thumb == thumb) tile_drop(i);
		else i++;
	}
	tiles[ntiles++] = (Tile){ r->d, r->page, r->rot, r->x, r->y, w, h, thumb, r->ver, r->scale, r->s, ++tick };
	cache_bytes += (size_t)w * (size_t)h * 4;
	/* 超過上限：丟掉最久沒用的（縮圖很小，留著） */
	while (cache_bytes > CACHE_MAX && ntiles > 1) {
		int old = -1;
		for (int i = 0; i < ntiles; i++) if (!tiles[i].thumb && (old < 0 || tiles[i].used < tiles[old].used)) old = i;
		if (old < 0 || tiles[old].used >= tick - 2) break;
		tile_drop(old);
	}
}

static void tiles_forget(Doc *d)
{
	for (int i = 0; i < ntiles;) if (tiles[i].d == d) tile_drop(i); else i++;
}

/* ------------------------------------------------------------------ */
/* 畫面狀態                                                            */
/* ------------------------------------------------------------------ */

static Window win;
static PmWl *wl;   /* 原生 Wayland 的視窗（NULL＝X11） */
static int W = 1100, H = 800;
static Atom a_delete, a_utf8, a_netname, a_state, a_fs, a_clipboard, a_targets, a_owner, a_open, a_active;
static XIM xim;
static XIC xic;
static Cursor cur_arrow, cur_text, cur_hand, cur_move, cur_resize, cur_cross, cur_corner;
static Cursor cur_now;
/* 原生 Wayland：游標變數存 PMWL_CURSOR_* + 1，set_cursor 換成 cursor-shape；X 照舊用字型游標 */
static void set_cursor(Cursor c)
{
	if (wl) pmwl_cursor(wl, (int)c - 1); else XDefineCursor(dpy, win, c);
}
static int dirty;
static unsigned col_bg, col_bar, col_text, col_dim, col_line, col_side, col_view;
static int show_side = 1, side_tab;    /* side_tab：0 縮圖、1 書籤 */
static int side_w = 220;
static int fullscreen, hand_tool;
static char toast[400];
static long toast_until;
static char *clipbuf;
static int new_window;

/* 輸入框（搜尋、頁碼、開啟、密碼、列印範圍、便利貼與文字、擁有者密碼） */
enum { F_NONE, F_FIND, F_PAGE, F_OPEN, F_PASS, F_RANGE, F_NOTE, F_OWNER, F_SIGPW, F_IDNAME, F_IDMAIL, F_IDORG, F_IDPW, F_IDPW2, F_REASON, F_LOCATION, F_TSA, F_FORM };
static int field;                        /* 目前在打字的框 */
static char find_s[256], page_s[16], open_s[PATH_MAX], pass_s[256], range_s[64], note_s[4096], owner_s[256];
static char sigpw_s[256], idname_s[128], idmail_s[128], idorg_s[128], idpw_s[256], idpw2_s[256], reason_s[256], location_s[128], tsa_s[256];
static char form_s[4096];               /* 正在填的表單文字欄位 */
static int form_p = -1, form_i = -1;    /* 它在哪一頁、第幾個 */
static int find_status;                  /* 1 搜尋中 */
static int show_open, show_props, show_print, show_link;
/* 路徑列的用途 */
enum { BAR_OPEN, BAR_SAVEAS, BAR_INSERT, BAR_MERGE, BAR_SIGIMG, BAR_P12, BAR_P11 };
static int bar_mode, saveas_close, saveas_quit;
static char saveas_confirm[PATH_MAX];
/* 工具面板：註解、填寫與簽名、整理頁面、編輯內容 */
enum { P_NONE, P_COMMENT, P_SIGN, P_ORGANIZE, P_EDIT };
static int panel;
enum { T_SELECT, T_HIGHLIGHT, T_UNDERLINE, T_STRIKE, T_NOTE, T_TEXT, T_PEN, T_RECT, T_ELLIPSE, T_LINE, T_ARROW, T_SIGN, T_CERT, T_EDITTEXT, T_ADDTEXT, NTOOL };
static int tool;
static const unsigned palette[6] = { 0xffd60a, 0xff3b30, 0x0a84ff, 0x34c759, 0x1d1d1f, 0xaf52de };
static int tool_col[NTOOL] = { 2, 0, 1, 1, 0, 1, 2, 1, 2, 1, 1, 4, 4, 4, 4 };
static const double widths[3] = { 1, 2, 4 };
static int width_i = 1, text_size_i = 1;
static const double text_sizes[3] = { 10, 14, 20 };
/* 對話卡片 */
static int show_note, show_ask = -1, show_merge, show_number, show_sigpad, show_owner, show_wm;
static int show_sigprop = -1, show_idcard, show_newid, show_signopts;   /* 數位簽章：簽章內容、選數位識別碼、建立識別碼、簽署選項 */
#define BANNER_H 34
#define TB2_H 40
static char link_uri[2048];
static int print_copies = 1, print_mode, nprinters, printer_sel;   /* print_mode：0 全部、1 目前這頁、2 自訂 */
static char printers[16][128];

static void say(const char *m) { snprintf(toast, sizeof toast, "%s", m); toast_until = pm_now_ms() + 3000; dirty = 1; }

static void colors(void)
{
	col_bg = pm_dark ? 0x1e1e20 : 0xffffff;
	col_bar = pm_dark ? 0x2c2c2e : 0xf2f2f7;
	col_text = pm_dark ? 0xf2f2f2 : 0x1d1d1f;
	col_dim = pm_dark ? 0x98989d : 0x8e8e93;
	col_line = pm_dark ? 0x3a3a3c : 0xd8d8dd;
	col_side = pm_dark ? 0x252527 : 0xf7f7f9;
	col_view = pm_dark ? 0x3a3a3d : 0xe3e3e8;
}

static int tabs_h(void) { return ndocs > 1 && !fullscreen ? TAB_H : 0; }
static int bar2_h(void) { return panel && D && D->npages && !fullscreen ? TB2_H : 0; }
static int bar2_y(void) { return MENU_H + tabs_h() + TB_H; }
static int banner_h(void);
static int banner_y(void) { return MENU_H + tabs_h() + TB_H + bar2_h(); }
static int top_h(void) { return fullscreen ? 0 : MENU_H + TB_H + tabs_h() + bar2_h() + banner_h() + (show_open ? 40 : 0); }
static int side_now(void) { return show_side && D && D->npages && !fullscreen && panel != P_ORGANIZE ? side_w : 0; }
static int view_x(void) { return side_now(); }
static int view_w(void) { return W - side_now(); }
static int view_h(void) { return H - top_h(); }
static double scale_of(Doc *d) { return d->zoom * BASE; }

static const char *base_of(const char *p) { const char *b = strrchr(p, '/'); return b ? b + 1 : p; }

/* ------------------------------------------------------------------ */
/* 版面                                                                */
/* ------------------------------------------------------------------ */

static void page_px(Doc *d, int i, double *pw, double *ph)
{
	double s = scale_of(d), w = d->w[i] * s, h = d->h[i] * s;
	if (d->rot & 1) { *pw = h; *ph = w; }
	else { *pw = w; *ph = h; }
}

static void layout(Doc *d)
{
	double y = MARGIN;
	d->max_w = 0;
	for (int i = 0; i < d->npages; i++) {
		double pw, ph;
		page_px(d, i, &pw, &ph);
		d->py[i] = y;
		y += ph + GAP;
		if (pw > d->max_w) d->max_w = pw;
	}
	d->total_h = y - GAP + MARGIN;
}

static void clamp_scroll(Doc *d)
{
	double maxy = d->total_h - view_h(), maxx = d->max_w + 2 * MARGIN - view_w();
	if (d->sy > maxy) d->sy = maxy;
	if (d->sy < 0) d->sy = 0;
	if (d->sx > maxx) d->sx = maxx;
	if (d->sx < 0) d->sx = 0;
}

/* 頁面在畫面上的位置 */
static void page_rect(Doc *d, int i, double *x, double *y, double *pw, double *ph)
{
	page_px(d, i, pw, ph);
	double vw = view_w();
	if (d->max_w + 2 * MARGIN <= vw) *x = view_x() + (vw - *pw) / 2;
	else *x = view_x() + MARGIN + (d->max_w - *pw) / 2 - d->sx;
	*y = top_h() + d->py[i] - d->sy;
	*x = floor(*x);   /* 對齊像素，不然整頁都會糊 */
	*y = floor(*y);
}

/* 目前是第幾頁：畫面上方三分之一的地方 */
static int current_page(Doc *d)
{
	double y = d->sy + view_h() / 3.0;
	int lo = 0, hi = d->npages - 1;
	while (lo < hi) {
		int mid = (lo + hi + 1) / 2;
		if (d->py[mid] <= y) lo = mid; else hi = mid - 1;
	}
	return lo;
}

static double fit_zoom(Doc *d, int mode)
{
	double mw = 1, mh = 1;
	for (int i = 0; i < d->npages; i++) {
		double w = d->rot & 1 ? d->h[i] : d->w[i], h = d->rot & 1 ? d->w[i] : d->h[i];
		if (w > mw) mw = w;
		if (h > mh) mh = h;
	}
	double zw = (view_w() - 2 * MARGIN - 12) / (mw * BASE), zh = (view_h() - 2 * MARGIN) / (mh * BASE);
	double z = mode == 2 ? MIN(zw, zh) : zw;
	return CLAMP(z, 0.08, 64);
}

/* 改縮放：(ax, ay) 這一點（畫面座標）的內容留在原地 */
static void set_zoom(Doc *d, double z, double ax, double ay)
{
	z = CLAMP(z, 0.08, 64);
	int pg = current_page(d);
	double px, py, pw, ph;
	page_rect(d, pg, &px, &py, &pw, &ph);
	double fx = pw > 0 ? (ax - px) / pw : 0, fy = ph > 0 ? (ay - py) / ph : 0;
	/* 找滑鼠底下的那一頁 */
	for (int i = 0; i < d->npages; i++) {
		double x, y, w, h;
		page_rect(d, i, &x, &y, &w, &h);
		if (ay >= y && ay < y + h + GAP) { pg = i; fx = w > 0 ? (ax - x) / w : 0; fy = h > 0 ? (ay - y) / h : 0; break; }
	}
	d->zoom = z;
	layout(d);
	double x, y, w, h;
	page_rect(d, pg, &x, &y, &w, &h);
	d->sy += (y + fy * h) - ay;
	if (d->max_w + 2 * MARGIN > view_w()) d->sx += (x + fx * w) - ax;
	clamp_scroll(d);
	dirty = 1;
}

static void refit(Doc *d)
{
	if (!d || !d->fit) return;
	double z = fit_zoom(d, d->fit);
	if (fabs(z - d->zoom) > 1e-6) set_zoom(d, z, view_x() + view_w() / 2.0, top_h());
}

static void go_page(Doc *d, int i, double user_y)
{
	if (!d || d->npages <= 0) return;
	i = CLAMP(i, 0, d->npages - 1);
	double y = d->py[i] - MARGIN / 2.0;
	if (user_y >= 0 && i < d->npages) {
		/* 目的地的 y（PDF 座標，往上）→ 頁內像素 */
		cairo_matrix_t m;
		pdf_page_ctm(d->pm, i, scale_of(d), d->rot * 90, &m);
		double ux = 0, uy = user_y;
		cairo_matrix_transform_point(&m, &ux, &uy);
		y = d->py[i] + uy - 20;
	}
	d->sy = y;
	clamp_scroll(d);
	dirty = 1;
}

/* ------------------------------------------------------------------ */
/* 記住看到哪裡（最近開過的檔案）                                         */
/* ------------------------------------------------------------------ */

typedef struct { char path[PATH_MAX]; int page, fit, rot; double zoom; long when; } Recent;
static Recent recent[200];
static int nrecent;

static void recent_file(char *out, size_t n)
{
	const char *c = getenv("XDG_CACHE_HOME"), *h = getenv("HOME");
	if (c && *c) snprintf(out, n, "%s/pomelo/pdf-recent", c);
	else snprintf(out, n, "%s/.cache/pomelo/pdf-recent", h ? h : "/tmp");
}

static void recent_load(void)
{
	char p[PATH_MAX], line[PATH_MAX + 128];
	recent_file(p, sizeof p);
	FILE *f = fopen(p, "r");
	nrecent = 0;
	while (f && fgets(line, sizeof line, f) && nrecent < (int)LEN(recent)) {
		Recent *r = &recent[nrecent];
		char *t = strchr(line, '\t');
		if (!t) continue;
		*t = 0;
		snprintf(r->path, sizeof r->path, "%s", line);
		if (sscanf(t + 1, "%d %lf %d %d %ld", &r->page, &r->zoom, &r->fit, &r->rot, &r->when) >= 4) nrecent++;
	}
	if (f) fclose(f);
}

static void recent_save(void)
{
	char p[PATH_MAX], tmp[PATH_MAX + 8];
	recent_file(p, sizeof p);
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", p);
	char *sl = strrchr(dir, '/');
	if (sl) { *sl = 0; mkdir(dir, 0755); }
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	for (int i = 0; i < nrecent; i++) fprintf(f, "%s\t%d %.4f %d %d %ld\n", recent[i].path, recent[i].page, recent[i].zoom, recent[i].fit, recent[i].rot, recent[i].when);
	fclose(f);
	rename(tmp, p);
}

static Recent *recent_get(const char *path)
{
	for (int i = 0; i < nrecent; i++) if (!strcmp(recent[i].path, path)) return &recent[i];
	return NULL;
}

/* 最新的放最前面 */
static void recent_put(Doc *d)
{
	if (!d || !d->npages || d->is_new) return;
	Recent r;
	snprintf(r.path, sizeof r.path, "%s", d->path);
	r.page = current_page(d);
	r.zoom = d->zoom;
	r.fit = d->fit;
	r.rot = d->rot;
	r.when = (long)time(NULL);
	for (int i = 0; i < nrecent; i++)
		if (!strcmp(recent[i].path, d->path)) { memmove(recent + i, recent + i + 1, (size_t)(nrecent - i - 1) * sizeof *recent); nrecent--; break; }
	if (nrecent == (int)LEN(recent)) nrecent--;
	memmove(recent + 1, recent, (size_t)nrecent * sizeof *recent);
	recent[0] = r;
	nrecent++;
}

/* ------------------------------------------------------------------ */
/* 開檔、關檔                                                          */
/* ------------------------------------------------------------------ */

static void set_title(void);
static void schedule(void);

/* 大綱 → 一列一列（展開的節點才列出子項目） */
static void flatten_add(Doc *d, PdfOutline *o, int depth, int *cap)
{
	for (; o; o = o->next) {
		if (d->nitems == *cap) {
			*cap = *cap ? *cap * 2 : 64;
			OItem *ni = realloc(d->items, (size_t)*cap * sizeof *ni);
			if (!ni) return;
			d->items = ni;
		}
		d->items[d->nitems++] = (OItem){ depth, o->kids != NULL, o };
		if (o->kids && o->open && depth < 30) flatten_add(d, o->kids, depth + 1, cap);
	}
}

static void flatten(Doc *d)
{
	free(d->items);
	d->items = NULL;
	d->nitems = 0;
	int cap = 0;
	flatten_add(d, d->outline, 0, &cap);
}

/* ~/.local/share/pomelo/<sub> */
static void data_dir(const char *sub, char *out, size_t n)
{
	const char *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
	if (x && *x) snprintf(out, n, "%s/pomelo/%s", x, sub);
	else snprintf(out, n, "%s/.local/share/pomelo/%s", h ? h : "/tmp", sub);
}

static void mkdirs(const char *dir)
{
	char t[PATH_MAX];
	snprintf(t, sizeof t, "%s", dir);
	for (char *q = t + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(t, 0700); *q = '/'; }
	mkdir(t, 0700);
}

/* 驗證文件裡的數位簽章（每次換版本都重新驗證） */
static void doc_sigs(Doc *d)
{
	pdf_sig_list_free(d->dsig, d->ndsig);
	d->dsig = NULL;
	d->ndsig = 0;
	if (!d->pm || d->pm->need_password) return;
	char trust[PATH_MAX];
	data_dir("trusted-certs", trust, sizeof trust);
	d->ndsig = pdf_sig_list(d->pm, d->pw, trust, &d->dsig);
}

static void doc_ready(Doc *d)
{
	Pdf *p = d->pm;
	d->npages = p->npages;
	d->w = calloc((size_t)d->npages, sizeof *d->w);
	d->h = calloc((size_t)d->npages, sizeof *d->h);
	d->py = calloc((size_t)d->npages + 1, sizeof *d->py);
	d->text = calloc((size_t)d->npages, sizeof *d->text);
	d->tstate = calloc((size_t)d->npages, 1);
	d->links = calloc((size_t)d->npages, sizeof *d->links);
	d->nlinks = calloc((size_t)d->npages, sizeof *d->nlinks);
	for (int i = 0; i < d->npages; i++) pdf_page_size(p, i, 1, 0, &d->w[i], &d->h[i]);
	d->outline = pdf_outline(p);
	flatten(d);
	d->perms = p->perms;
	if (d->hpos == 0) d->hist[0].n = d->npages;
	char *t = pdf_text_utf8(pdf_get(p, p->info, "Title"));
	snprintf(d->title, sizeof d->title, "%s", t);
	free(t);
	Recent *r = recent_get(d->path);
	d->fit = 1;
	d->zoom = 1;
	if (r) { d->fit = r->fit; d->zoom = r->zoom > 0 ? r->zoom : 1; d->rot = r->rot & 3; }
	if (d->fit) d->zoom = fit_zoom(d, d->fit);
	if (d->fit == 1 && d->zoom > 1.6) d->zoom = 1.6;   /* 很寬的視窗：不要放到太大 */
	layout(d);
	if (r && r->page > 0 && r->page < d->npages) go_page(d, r->page, -1);
	doc_sigs(d);
	if (pdf_form_count(p) > 0) say(_("這份文件有可以填寫的欄位（淡藍色的框），點一下就能填"));
	/* 大綱很多層：預設展開第一層 */
	if (!d->outline && !r) side_tab = 0;
}

static Doc *doc_new(const char *path, PdfData *data, Pdf *pm)
{
	Doc *d = calloc(1, sizeof *d);
	if (!d) abort();
	snprintf(d->path, sizeof d->path, "%s", path);
	d->data = data;
	d->pm = pm;
	d->hist = calloc(1, sizeof *d->hist);
	if (!d->hist) abort();
	d->hist[0] = (Ver){ data, NULL, 0 };
	d->nhist = 1;
	d->asel_p = d->asel_i = -1;
	pthread_mutex_init(&d->mu, NULL);
	return d;
}

static int doc_open(const char *in, int focus)
{
	char path[PATH_MAX];
	if (!realpath(in, path)) snprintf(path, sizeof path, "%s", in);
	for (int i = 0; i < ndocs; i++)
		if (!strcmp(docs[i]->path, path)) { if (focus) { cur = i; set_title(); schedule(); } return i; }
	if (ndocs >= MAX_DOCS) { say(_("分頁太多了，先關掉一些吧")); return -1; }
	char err[300] = "";
	PdfData *data = pdf_data_load(path, err, sizeof err);
	Pdf *pm = data ? pdf_open(data, err, sizeof err) : NULL;
	if (!pm) {
		char m[PATH_MAX + 400];
		snprintf(m, sizeof m, _("無法打開「%s」：%s"), base_of(path), err);
		say(m);
		if (data) pdf_data_unref(data);
		return -1;
	}
	Doc *d = doc_new(path, data, pm);
	docs[ndocs] = d;
	int prev = cur;
	cur = ndocs;   /* 先當成目前的分頁，算「符合寬度」時才會扣掉側邊欄 */
	ndocs++;
	if (!pm->need_password) doc_ready(d);
	if (!focus && prev >= 0) cur = prev;
	if (pm->need_password && cur == ndocs - 1) { field = F_PASS; pass_s[0] = 0; }
	set_title();
	schedule();
	dirty = 1;
	return ndocs - 1;
}

static Doc *zombies[64];
static int nzombies;

static void ann_forget(Doc *d)
{
	for (int i = 0; d->ann && i < d->npages; i++) pdf_annot_list_free(d->ann[i], d->nann[i]);
	free(d->ann); free(d->nann); free(d->ann_ok);
	d->ann = NULL; d->nann = NULL; d->ann_ok = NULL;
	for (int i = 0; d->form && i < d->npages; i++) pdf_form_free(d->form[i], d->nform[i]);
	free(d->form); free(d->nform); free(d->form_ok);
	d->form = NULL; d->nform = NULL; d->form_ok = NULL;
	d->asel_p = d->asel_i = -1;
}

static void doc_free(Doc *d)
{
	pdf_close(d->pm);
	for (int i = 0; i < d->nhist; i++) { pdf_data_unref(d->hist[i].data); free(d->hist[i].map); }
	free(d->hist);
	ann_forget(d);
	free(d->osel);
	pdf_sig_list_free(d->dsig, d->ndsig);
	pthread_mutex_destroy(&d->mu);
	for (int i = 0; i < d->npages; i++) { pdf_text_free(&d->text[i]); pdf_links_free(d->links[i], d->nlinks[i]); }
	free(d->text); free(d->tstate); free(d->links); free(d->nlinks);
	free(d->w); free(d->h); free(d->py);
	pdf_outline_free(d->outline);
	free(d->items);
	free(d->hits);
	free(d);
}

static int keep_not_dead(Job *j) { return !j->d->dead; }

static void doc_close(int i)
{
	if (i < 0 || i >= ndocs) return;
	Doc *d = docs[i];
	recent_put(d);
	recent_save();
	d->dead = 1;
	prune(&wr, keep_not_dead);
	prune(&wt, keep_not_dead);
	tiles_forget(d);
	enqueue(&wr, J_CLOSE, d, 0, 0, 0, 0, 0, 0, 0, -1000000);
	enqueue(&wt, J_CLOSE, d, 0, 0, 0, 0, 0, 0, 0, -1000000);
	if (nzombies < (int)LEN(zombies)) zombies[nzombies++] = d;
	memmove(docs + i, docs + i + 1, (size_t)(ndocs - i - 1) * sizeof *docs);
	ndocs--;
	if (cur >= ndocs) cur = ndocs - 1;
	else if (cur > i) cur--;
	if (field == F_PASS) field = F_NONE;
	if (D && D->pm->need_password) field = F_PASS;
	set_title();
	schedule();
	dirty = 1;
}

static void try_password(void)
{
	Doc *d = D;
	if (!d || !d->pm->need_password) return;
	if (pdf_unlock(d->pm, pass_s)) {
		snprintf(d->pw, sizeof d->pw, "%s", pass_s);
		memset(pass_s, 0, sizeof pass_s);
		field = F_NONE;
		doc_ready(d);
		set_title();
		schedule();
	} else {
		say(_("密碼不對，請再試一次"));
		pass_s[0] = 0;
	}
	dirty = 1;
}

/* ------------------------------------------------------------------ */
/* 版本：修改、復原、存檔                                               */
/* ------------------------------------------------------------------ */

#define HIST_BYTES ((size_t)512 << 20)   /* 復原紀錄最多佔這麼多記憶體 */

static Doc *prune_doc;
static int keep_not_doc(Job *j) { return j->d != prune_doc; }

/* 換成另一個版本：map[i] = 新的第 i 頁來自目前的哪一頁（n = 新的頁數） */
static int doc_switch(Doc *d, PdfData *nd, const PMap *map, int n)
{
	char err[300] = "";
	Pdf *np = pdf_open(nd, err, sizeof err);
	if (np && np->need_password && !pdf_unlock(np, d->pw)) { pdf_close(np); np = NULL; snprintf(err, sizeof err, "%s", _("密碼不對")); }
	if (!np) { char m[400]; snprintf(m, sizeof m, _("改過的文件打不開：%s"), err); say(m); return -1; }
	if (d->opw[0]) pdf_password(np, d->opw);
	int oldn = d->npages, oldver = d->ver;
	pthread_mutex_lock(&d->mu);
	d->data = nd;
	d->ver++;
	pthread_mutex_unlock(&d->mu);
	prune_doc = d;
	prune(&wr, keep_not_doc);
	prune(&wt, keep_not_doc);
	/* 舊的頁 → 新的頁 */
	int *inv = malloc(((size_t)oldn + 1) * sizeof *inv);
	for (int i = 0; i < oldn; i++) inv[i] = -1;
	for (int i = 0; i < n; i++) if (map[i].from >= 0 && map[i].from < oldn && inv[map[i].from] < 0) inv[map[i].from] = i;
	double *nw = calloc((size_t)n + 1, sizeof *nw), *nh = calloc((size_t)n + 1, sizeof *nh);
	for (int i = 0; i < n; i++) pdf_page_size(np, i, 1, 0, &nw[i], &nh[i]);
	/* 畫好的圖：沒改的頁直接算新版本的；改過的留著當替身，等新的畫好 */
	for (int i = 0; i < ntiles;) {
		Tile *t = &tiles[i];
		if (t->d != d) { i++; continue; }
		int to = t->ver == oldver && t->page < oldn ? inv[t->page] : -1;
		if (to < 0 || fabs(nw[to] - d->w[t->page]) > 0.01 || fabs(nh[to] - d->h[t->page]) > 0.01) { tile_drop(i); continue; }
		t->page = to;
		if (map[to].tiles) t->ver = d->ver;
		i++;
	}
	/* 文字、連結 */
	PdfText *text = calloc((size_t)n + 1, sizeof *text);
	unsigned char *ts = calloc((size_t)n + 1, 1);
	PdfLink **links = calloc((size_t)n + 1, sizeof *links);
	int *nl = calloc((size_t)n + 1, sizeof *nl);
	for (int i = 0; i < n; i++) {
		int j = map[i].from;
		if (j < 0 || j >= oldn || !map[i].text || inv[j] != i || d->tstate[j] != 2) continue;
		text[i] = d->text[j];
		memset(&d->text[j], 0, sizeof d->text[j]);
		links[i] = d->links[j];
		nl[i] = d->nlinks[j];
		d->links[j] = NULL;
		d->nlinks[j] = 0;
		ts[i] = 2;
	}
	for (int i = 0; i < oldn; i++) { pdf_text_free(&d->text[i]); pdf_links_free(d->links[i], d->nlinks[i]); }
	free(d->text); free(d->tstate); free(d->links); free(d->nlinks);
	d->text = text; d->tstate = ts; d->links = links; d->nlinks = nl;
	ann_forget(d);
	unsigned char *os = calloc((size_t)n + 1, 1);
	for (int i = 0; i < n && d->osel; i++) if (map[i].from >= 0 && map[i].from < oldn) os[i] = d->osel[map[i].from];
	free(d->osel);
	d->osel = os;
	free(d->w); free(d->h); free(d->py);
	d->w = nw;
	d->h = nh;
	d->py = calloc((size_t)n + 1, sizeof *d->py);
	int same = n == oldn;
	for (int i = 0; i < n && same; i++) if (map[i].from != i) same = 0;
	pdf_close(d->pm);
	d->pm = np;
	d->npages = n;
	d->perms = np->perms;
	doc_sigs(d);
	if (!same) {
		pdf_outline_free(d->outline);
		d->outline = pdf_outline(np);
		flatten(d);
		d->outline_sy = 0;
	}
	free(inv);
	d->sel = 0;
	d->hit_query[0] = 0;
	d->nhits = 0;
	d->cur_hit = -1;
	if (d->ofocus >= n) d->ofocus = n - 1;
	layout(d);
	clamp_scroll(d);
	set_title();
	schedule();
	dirty = 1;
	return 0;
}

static size_t hist_bytes(Doc *d)
{
	size_t t = 0;
	for (int i = 0; i < d->nhist; i++) t += d->hist[i].data->len;
	return t;
}

/* 新的版本（buf 是整個新檔案，malloc 來的；map 交給 Doc 管） */
static int doc_commit(Doc *d, unsigned char *buf, size_t len, PMap *map, int n)
{
	PdfData *nd = pdf_data_mem(buf, len);
	if (!nd) { free(map); say(_("記憶體不足")); return -1; }
	/* 先確定開得起來 */
	char err[300] = "";
	Pdf *t = pdf_open(nd, err, sizeof err);
	if (!t || (t->need_password && !pdf_unlock(t, d->pw)) || t->npages != n) {
		if (t) pdf_close(t);
		pdf_data_unref(nd);
		free(map);
		say(_("修改失敗：產生的檔案不正確"));
		return -1;
	}
	pdf_close(t);
	for (int i = d->hpos + 1; i < d->nhist; i++) { pdf_data_unref(d->hist[i].data); free(d->hist[i].map); }
	d->nhist = d->hpos + 1;
	if (d->saved > d->hpos) d->saved = -1;
	Ver *nv = realloc(d->hist, (size_t)(d->nhist + 1) * sizeof *nv);
	if (!nv) { pdf_data_unref(nd); free(map); return -1; }
	d->hist = nv;
	d->hist[d->nhist++] = (Ver){ nd, map, n };
	d->hpos = d->nhist - 1;
	if (doc_switch(d, nd, map, n)) {
		d->nhist--;
		d->hpos--;
		pdf_data_unref(nd);
		free(map);
		return -1;
	}
	/* 太多了：丟掉最舊的（至少留目前這版與上一版） */
	while (d->nhist > 2 && hist_bytes(d) > HIST_BYTES) {
		pdf_data_unref(d->hist[0].data);
		free(d->hist[0].map);
		memmove(d->hist, d->hist + 1, (size_t)(d->nhist - 1) * sizeof *d->hist);
		d->nhist--;
		d->hpos--;
		d->saved = d->saved > 0 ? d->saved - 1 : -1;
		free(d->hist[0].map);
		d->hist[0].map = NULL;
	}
	return 0;
}

static int doc_modified(Doc *d) { return d && (d->is_new || d->hpos != d->saved); }

/* 復原：用這一版的對照反過來 */
static void doc_undo(Doc *d)
{
	if (!d || d->hpos <= 0) return;
	Ver *v = &d->hist[d->hpos], *pv = &d->hist[d->hpos - 1];
	PMap *inv = calloc((size_t)pv->n + 1, sizeof *inv);
	if (!inv) return;
	int pn = pv->map || d->hpos - 1 > 0 ? pv->n : 0;
	if (!pn) {   /* 最早那一版沒有記頁數 */
		char err[64];
		Pdf *t = pdf_open(pv->data, err, sizeof err);
		pn = t ? t->npages : 0;
		if (t) pdf_close(t);
		pv->n = pn;
		free(inv);
		inv = calloc((size_t)pn + 1, sizeof *inv);
		if (!inv) return;
	}
	for (int i = 0; i < pn; i++) inv[i] = (PMap){ -1, 0, 0 };
	for (int i = 0; i < v->n && v->map; i++)
		if (v->map[i].from >= 0 && v->map[i].from < pn && inv[v->map[i].from].from < 0) inv[v->map[i].from] = (PMap){ i, v->map[i].tiles, v->map[i].text };
	d->hpos--;
	if (doc_switch(d, pv->data, inv, pn)) d->hpos++;
	free(inv);
}

static void doc_redo(Doc *d)
{
	if (!d || d->hpos + 1 >= d->nhist) return;
	Ver *v = &d->hist[d->hpos + 1];
	d->hpos++;
	if (doc_switch(d, v->data, v->map, v->n)) d->hpos--;
}

/* 寫檔：先寫暫存檔再換名字，寫到一半出事也不會弄壞原檔 */
static int write_atomic(const char *path, const unsigned char *b, size_t n, char *err, size_t en)
{
	char tmp[PATH_MAX + 64];
	snprintf(tmp, sizeof tmp, "%s.pomelo-%d.tmp", path, (int)getpid());
	struct stat st;
	int have = !stat(path, &st);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, have ? (st.st_mode & 07777) : 0644);
	if (fd < 0) { snprintf(err, en, "%s", strerror(errno)); return -1; }
	size_t k = 0;
	while (k < n) {
		ssize_t w = write(fd, b + k, n - k);
		if (w < 0) {
			if (errno == EINTR) continue;
			snprintf(err, en, "%s", strerror(errno));
			close(fd);
			unlink(tmp);
			return -1;
		}
		k += (size_t)w;
	}
	if (fsync(fd)) { snprintf(err, en, "%s", strerror(errno)); close(fd); unlink(tmp); return -1; }
	if (close(fd)) { snprintf(err, en, "%s", strerror(errno)); unlink(tmp); return -1; }
	if (rename(tmp, path)) { snprintf(err, en, "%s", strerror(errno)); unlink(tmp); return -1; }
	return 0;
}

static int doc_save(Doc *d, const char *path_in)
{
	char err[300] = "", path[PATH_MAX];
	snprintf(path, sizeof path, "%s", path_in);   /* path_in 可能就是 d->path */
	PdfData *v = d->hist[d->hpos].data;
	if (write_atomic(path, v->data, v->len, err, sizeof err)) {
		char m[PATH_MAX + 400];
		snprintf(m, sizeof m, _("無法儲存「%s」：%s"), base_of(path), err);
		say(m);
		return -1;
	}
	snprintf(d->path, sizeof d->path, "%s", path);
	d->saved = d->hpos;
	d->is_new = 0;
	recent_put(d);
	recent_save();
	set_title();
	say(_("已儲存"));
	return 0;
}

/* 新文件（合併、擷取）：在記憶體裡，還沒有存檔 */
static int doc_open_mem(unsigned char *buf, size_t len, const char *path, const char *pw)
{
	if (ndocs >= MAX_DOCS) { free(buf); say(_("分頁太多了，先關掉一些吧")); return -1; }
	PdfData *data = pdf_data_mem(buf, len);
	char err[300] = "";
	Pdf *pm = data ? pdf_open(data, err, sizeof err) : NULL;
	if (pm && pm->need_password && !pdf_unlock(pm, pw ? pw : "")) { pdf_close(pm); pm = NULL; }
	if (!pm) {
		say(_("產生的文件打不開"));
		if (data) pdf_data_unref(data);
		return -1;
	}
	Doc *d = doc_new(path, data, pm);
	if (pw) snprintf(d->pw, sizeof d->pw, "%s", pw);
	d->is_new = 1;
	d->saved = -1;
	docs[ndocs] = d;
	cur = ndocs++;
	doc_ready(d);
	set_title();
	schedule();
	dirty = 1;
	return cur;
}

/* 還沒用過的檔名：「名稱.pdf」、「名稱 (2).pdf」… */
static void unique_path(const char *dir, const char *name, char *out, size_t n)
{
	for (int k = 1; k < 1000; k++) {
		if (k == 1) snprintf(out, n, "%s/%s.pdf", dir, name);
		else snprintf(out, n, "%s/%s (%d).pdf", dir, name, k);
		int used = !access(out, F_OK);
		for (int i = 0; i < ndocs && !used; i++) if (!strcmp(docs[i]->path, out)) used = 1;
		if (!used) return;
	}
}

static void dir_of(const char *path, char *out, size_t n)
{
	snprintf(out, n, "%s", path);
	char *s = strrchr(out, '/');
	if (s && s != out) *s = 0;
	else if (s) s[1] = 0;
	else snprintf(out, n, "%s", getenv("HOME") ? getenv("HOME") : ".");
}

/* ------------------------------------------------------------------ */
/* 背景結果、排程                                                       */
/* ------------------------------------------------------------------ */

static void search_page(Doc *d, int pg);
static int search_pending(Doc *d);

static void take_results(void)
{
	pthread_mutex_lock(&done_mu);
	Res *list = done;
	done = NULL;
	pthread_mutex_unlock(&done_mu);
	while (list) {
		Res *r = list;
		list = r->next;
		Doc *d = r->d;
		d->jobs--;
		if (r->kind == J_CLOSE) d->closed++;
		else if (d->dead || r->ver != d->ver) {
			if (r->s) cairo_surface_destroy(r->s);
			pdf_text_free(&r->text);
			pdf_links_free(r->links, r->nlinks);
		} else if (r->kind == J_RENDER || r->kind == J_THUMB) {
			tile_add(r, r->kind == J_THUMB);
			dirty = 1;
		} else if (r->kind == J_TEXT && r->page >= 0 && r->page < d->npages) {
			pdf_text_free(&d->text[r->page]);
			d->text[r->page] = r->text;
			pdf_links_free(d->links[r->page], d->nlinks[r->page]);
			d->links[r->page] = r->links;
			d->nlinks[r->page] = r->nlinks;
			d->tstate[r->page] = 2;
			if (find_s[0] && !strcmp(d->hit_query, find_s)) search_page(d, r->page);
			if (find_status && !search_pending(d)) find_status = 0;
			dirty = 1;
		} else {
			pdf_text_free(&r->text);
			pdf_links_free(r->links, r->nlinks);
		}
		free(r);
	}
	for (int i = 0; i < nzombies;) {
		Doc *z = zombies[i];
		if (z->closed >= 2 && z->jobs <= 0) { doc_free(z); zombies[i] = zombies[--nzombies]; }
		else i++;
	}
	schedule();
}

static Doc *want_doc;
static double want_scale;
static int want_rot, want_lo, want_hi, want_tlo, want_thi;

static int keep_render(Job *j)
{
	if (j->d != want_doc) return 0;
	if (j->kind == J_THUMB) return j->page >= want_tlo && j->page <= want_thi;
	return j->scale == want_scale && j->rot == want_rot && j->page >= want_lo && j->page <= want_hi;
}

static double thumb_scale(Doc *d, int i)
{
	double w = d->rot & 1 ? d->h[i] : d->w[i], h = d->rot & 1 ? d->w[i] : d->h[i];
	return THUMB_W / MAX(w, h * 0.8);
}

/* 縮圖面板：每一格的高度 */
static double thumb_cell(Doc *d, int i)
{
	double s = thumb_scale(d, i), h = (d->rot & 1 ? d->w[i] : d->h[i]) * s;
	return h + 34;
}

static double org_scale(Doc *d, int i);
static void org_cell(Doc *d, int i, double *x, double *y);
#define OCH 228

/* 整理頁面：看得到的格子的縮圖 */
static void schedule_organize(Doc *d)
{
	int lo = -1, hi = -2;
	for (int i = 0; i < d->npages; i++) {
		double x, y;
		org_cell(d, i, &x, &y);
		if (y > H + 300) break;
		if (y + OCH < top_h() - 300) continue;
		if (lo < 0) lo = i;
		hi = i;
	}
	want_scale = -1;
	want_lo = want_hi = -1;
	want_tlo = lo;
	want_thi = hi;
	prune(&wr, keep_render);
	for (int i = lo; i >= 0 && i <= hi; i++) {
		double ts = org_scale(d, i);
		if (!tile_find(d, i, ts, d->rot, 0, 0, 1) && !queued(&wr, J_THUMB, d, i, ts, d->rot, 0, 0))
			enqueue(&wr, J_THUMB, d, i, ts, d->rot, 0, 0, 0, 0, 200000 + i - lo);
	}
}

static void schedule(void)
{
	Doc *d = D;
	want_doc = d;
	if (!d || d->pm->need_password || !d->npages) {
		want_lo = want_hi = want_tlo = want_thi = -1;
		prune(&wr, keep_render);
		return;
	}
	if (panel == P_ORGANIZE) { schedule_organize(d); return; }
	double s = scale_of(d);
	int rot = d->rot;
	double vh = view_h(), top = d->sy - vh * 0.5, bot = d->sy + vh * 1.5;
	int lo = d->npages, hi = -1;
	for (int i = 0; i < d->npages; i++) {
		double pw, ph;
		page_px(d, i, &pw, &ph);
		if (d->py[i] + ph >= top && d->py[i] <= bot) { if (i < lo) lo = i; hi = i; }
	}
	/* 縮圖面板看得到的範圍 */
	int tlo = -1, thi = -2;
	if (show_side && side_tab == 0 && !fullscreen) {
		double y = 8;
		for (int i = 0; i < d->npages; i++) {
			double ch = thumb_cell(d, i);
			if (y + ch >= d->side_sy - 200 && y <= d->side_sy + view_h() + 200) { if (tlo < 0) tlo = i; thi = i; }
			y += ch;
		}
	}
	want_scale = s;
	want_rot = rot;
	want_lo = lo;
	want_hi = hi;
	want_tlo = tlo;
	want_thi = thi;
	prune(&wr, keep_render);
	double mid = d->sy + vh / 2;
	for (int i = lo; i <= hi; i++) {
		double pw, ph;
		page_px(d, i, &pw, &ph);
		int dist = (int)fabs(d->py[i] + ph / 2 - mid);
		int visible = d->py[i] + ph >= d->sy && d->py[i] <= d->sy + vh;
		if (pw * ph <= BIG_PAGE) {
			if (!tile_find(d, i, s, rot, 0, 0, 0) && !queued(&wr, J_RENDER, d, i, s, rot, 0, 0))
				enqueue(&wr, J_RENDER, d, i, s, rot, 0, 0, 0, 0, (visible ? 0 : 100000) + dist);
		} else {
			/* 很大：只畫看得到的格子 */
			double px0, py0, pww, phh;
			page_rect(d, i, &px0, &py0, &pww, &phh);
			for (int ty = 0; ty < (int)ceil(ph); ty += TILE)
				for (int tx = 0; tx < (int)ceil(pw); tx += TILE) {
					double sx0 = px0 + tx, sy0 = py0 + ty;
					if (sx0 + TILE < view_x() || sx0 > W || sy0 + TILE < top_h() - vh * 0.25 || sy0 > H + vh * 0.25) continue;
					int tw = MIN(TILE, (int)ceil(pw) - tx), th = MIN(TILE, (int)ceil(ph) - ty);
					if (!tile_find(d, i, s, rot, tx, ty, 0) && !queued(&wr, J_RENDER, d, i, s, rot, tx, ty))
						enqueue(&wr, J_RENDER, d, i, s, rot, tx, ty, tw, th, (visible ? 0 : 100000) + dist + (int)fabs(sy0 - mid + d->sy));
				}
		}
		/* 文字（選取、連結、搜尋用） */
		if (!d->tstate[i]) { d->tstate[i] = 1; enqueue(&wt, J_TEXT, d, i, 0, 0, 0, 0, 0, 0, dist); }
	}
	for (int i = tlo; i >= 0 && i <= thi; i++) {
		double ts = thumb_scale(d, i);
		if (!tile_find(d, i, ts, rot, 0, 0, 1) && !queued(&wr, J_THUMB, d, i, ts, rot, 0, 0))
			enqueue(&wr, J_THUMB, d, i, ts, rot, 0, 0, 0, 0, 200000 + abs(i - current_page(d)));
	}
}

/* ------------------------------------------------------------------ */
/* 座標轉換、選取                                                       */
/* ------------------------------------------------------------------ */

/* 畫面上的點 → 第幾頁與 PDF 座標；不在任何一頁上回傳 -1 */
static int page_at(Doc *d, double x, double y, double *ux, double *uy, int nearest)
{
	int best = -1;
	double bd = 1e30;
	for (int i = 0; i < d->npages; i++) {
		double px, py, pw, ph;
		page_rect(d, i, &px, &py, &pw, &ph);
		if (py > H || py + ph < top_h()) { if (py > H) break; continue; }
		double dx = x < px ? px - x : x > px + pw ? x - px - pw : 0, dy = y < py ? py - y : y > py + ph ? y - py - ph : 0;
		double dd = dx + dy;
		if (dd == 0 || (nearest && dd < bd)) { bd = dd; best = i; if (dd == 0) break; }
	}
	if (best < 0) return -1;
	double px, py, pw, ph;
	page_rect(d, best, &px, &py, &pw, &ph);
	cairo_matrix_t m;
	pdf_page_ctm(d->pm, best, scale_of(d), d->rot * 90, &m);
	if (cairo_matrix_invert(&m) != CAIRO_STATUS_SUCCESS) return -1;
	*ux = x - px;
	*uy = y - py;
	cairo_matrix_transform_point(&m, ux, uy);
	return best;
}

/* 頁內最接近的字：先找滑鼠所在的那一行（直的範圍包含 uy），再找左右最近的；
 * 都不在任何一行上就找上下最近的那一行。在字的右半邊算到下一個字前面 */
static int char_at(PdfText *t, double ux, double uy)
{
	int best = -1;
	double bd = 1e30;
	for (int i = 0; i < t->n; i++) {
		PdfChar *c = &t->c[i];
		if (uy < c->y0 || uy > c->y1) continue;
		double dx = ux < c->x0 ? c->x0 - ux : ux > c->x1 ? ux - c->x1 : 0;
		if (dx < bd) { bd = dx; best = i; }
	}
	if (best < 0) {
		/* 最近的一行（用字的中線比） */
		double bdy = 1e30;
		for (int i = 0; i < t->n; i++) {
			double dy = fabs(uy - (t->c[i].y0 + t->c[i].y1) / 2);
			if (dy < bdy) bdy = dy;
		}
		for (int i = 0; i < t->n; i++) {
			PdfChar *c = &t->c[i];
			if (fabs(uy - (c->y0 + c->y1) / 2) > bdy + (c->y1 - c->y0) * 0.3) continue;
			double dx = ux < c->x0 ? c->x0 - ux : ux > c->x1 ? ux - c->x1 : 0;
			if (dx < bd) { bd = dx; best = i; }
		}
	}
	if (best >= 0 && !t->c[best].vert && ux > (t->c[best].x0 + t->c[best].x1) / 2) return best + 1;
	return best;
}

/* 選取範圍正規化：(p0,c0) 在前，終點不含 */
static void sel_range(Doc *d, int *p0, int *c0, int *p1, int *c1)
{
	if (d->sa_p < d->sb_p || (d->sa_p == d->sb_p && d->sa_c <= d->sb_c)) { *p0 = d->sa_p; *c0 = d->sa_c; *p1 = d->sb_p; *c1 = d->sb_c; }
	else { *p0 = d->sb_p; *c0 = d->sb_c; *p1 = d->sa_p; *c1 = d->sa_c; }
}

static void put_u8(char **b, size_t *n, size_t *cap, unsigned u)
{
	if (*n + 8 >= *cap) { *cap = *cap ? *cap * 2 : 1024; char *nb = realloc(*b, *cap); if (!nb) return; *b = nb; }
	char *o = *b + *n;
	if (u < 0x80) { o[0] = (char)u; *n += 1; }
	else if (u < 0x800) { o[0] = (char)(0xc0 | u >> 6); o[1] = (char)(0x80 | (u & 63)); *n += 2; }
	else if (u < 0x10000) { o[0] = (char)(0xe0 | u >> 12); o[1] = (char)(0x80 | (u >> 6 & 63)); o[2] = (char)(0x80 | (u & 63)); *n += 3; }
	else { o[0] = (char)(0xf0 | u >> 18); o[1] = (char)(0x80 | (u >> 12 & 63)); o[2] = (char)(0x80 | (u >> 6 & 63)); o[3] = (char)(0x80 | (u & 63)); *n += 4; }
	(*b)[*n] = 0;
}

static char *sel_text(Doc *d)
{
	if (!d || !d->sel) return NULL;
	int p0, c0, p1, c1;
	sel_range(d, &p0, &c0, &p1, &c1);
	char *b = NULL;
	size_t n = 0, cap = 0;
	for (int p = p0; p <= p1 && p < d->npages; p++) {
		PdfText *t = &d->text[p];
		int a = p == p0 ? c0 : 0, e = p == p1 ? c1 : t->n;
		for (int i = a; i < e && i < t->n; i++) {
			if (i > a && t->c[i].newline) put_u8(&b, &n, &cap, '\n');
			else if (i > a && t->c[i].space_before) put_u8(&b, &n, &cap, ' ');
			put_u8(&b, &n, &cap, t->c[i].uni);
		}
		if (p < p1) put_u8(&b, &n, &cap, '\n');
	}
	return b;
}

static void copy_selection(void)
{
	Doc *d = D;
	if (!d || !d->sel) return;
	if (d->pm->crypt && !(d->perms & 16)) { say(_("這份文件的作者不允許拷貝文字")); return; }
	char *t = sel_text(d);
	if (!t) return;
	free(clipbuf);
	clipbuf = t;
	if (wl) pmwl_clip_set(clipbuf); else XSetSelectionOwner(dpy, a_clipboard, win, CurrentTime);
	say(_("已拷貝"));
}

static void on_selrequest(XSelectionRequestEvent *e)
{
	XSelectionEvent r = { .type = SelectionNotify, .display = e->display, .requestor = e->requestor,
	                      .selection = e->selection, .target = e->target, .property = None, .time = e->time };
	const char *data = clipbuf ? clipbuf : "";
	Atom prop = e->property ? e->property : e->target;
	if (e->target == a_targets) {
		Atom ts[] = { a_targets, a_utf8, XA_STRING };
		XChangeProperty(dpy, e->requestor, prop, XA_ATOM, 32, PropModeReplace, (unsigned char *)ts, 3);
		r.property = prop;
	} else if (e->target == a_utf8 || e->target == XA_STRING) {
		XChangeProperty(dpy, e->requestor, prop, e->target, 8, PropModeReplace, (const unsigned char *)data, (int)strlen(data));
		r.property = prop;
	}
	XSendEvent(dpy, e->requestor, False, 0, (XEvent *)&r);
}

/* ------------------------------------------------------------------ */
/* 搜尋                                                                */
/* ------------------------------------------------------------------ */

static int utf8_dec(const char *s, unsigned *u)
{
	const unsigned char *b = (const unsigned char *)s;
	if (b[0] < 0x80) { *u = b[0]; return 1; }
	if ((b[0] & 0xe0) == 0xc0 && b[1]) { *u = (unsigned)(b[0] & 31) << 6 | (b[1] & 63); return 2; }
	if ((b[0] & 0xf0) == 0xe0 && b[1] && b[2]) { *u = (unsigned)(b[0] & 15) << 12 | (unsigned)(b[1] & 63) << 6 | (b[2] & 63); return 3; }
	if (b[1] && b[2] && b[3]) { *u = (unsigned)(b[0] & 7) << 18 | (unsigned)(b[1] & 63) << 12 | (unsigned)(b[2] & 63) << 6 | (b[3] & 63); return 4; }
	*u = '?';
	return 1;
}

static unsigned fold(unsigned u)
{
	if (u >= 0xff01 && u <= 0xff5e) u -= 0xfee0;   /* 全形英數 → 半形 */
	if (u == 0x3000) u = ' ';
	return (unsigned)towlower((wint_t)u);
}

static int search_pending(Doc *d)
{
	for (int i = 0; i < d->npages; i++) if (d->tstate[i] != 2) return 1;
	return 0;
}

static void add_hit(Doc *d, int page, int i, int n)
{
	if (d->nhits == d->hits_cap) {
		int cap = d->hits_cap ? d->hits_cap * 2 : 64;
		Hit *nh = realloc(d->hits, (size_t)cap * sizeof *nh);
		if (!nh) return;
		d->hits = nh;
		d->hits_cap = cap;
	}
	/* 照頁碼排好 */
	int k = d->nhits;
	while (k > 0 && (d->hits[k - 1].page > page || (d->hits[k - 1].page == page && d->hits[k - 1].i > i))) k--;
	memmove(d->hits + k + 1, d->hits + k, (size_t)(d->nhits - k) * sizeof *d->hits);
	d->hits[k] = (Hit){ page, i, n };
	d->nhits++;
	if (d->cur_hit >= k && d->cur_hit >= 0) d->cur_hit++;
}

static void search_page(Doc *d, int pg)
{
	unsigned q[256];
	int nq = 0;
	for (const char *s = d->hit_query; *s && nq < 256;) {
		unsigned u;
		s += utf8_dec(s, &u);
		u = fold(u);
		if (u == ' ' && (nq == 0 || q[nq - 1] == ' ')) continue;
		q[nq++] = u;
	}
	while (nq && q[nq - 1] == ' ') nq--;
	if (!nq) return;
	PdfText *t = &d->text[pg];
	/* 頁面文字（空白壓成一個），記住每個位置對到哪個字 */
	unsigned *u = malloc(((size_t)t->n * 2 + 1) * sizeof *u);
	int *map = malloc(((size_t)t->n * 2 + 1) * sizeof *map);
	if (!u || !map) { free(u); free(map); return; }
	int n = 0;
	for (int i = 0; i < t->n; i++) {
		if ((t->c[i].space_before || t->c[i].newline) && n && u[n - 1] != ' ') { u[n] = ' '; map[n++] = i; }
		unsigned c = fold(t->c[i].uni);
		if (c == ' ' && n && u[n - 1] == ' ') continue;
		u[n] = c;
		map[n++] = i;
	}
	for (int i = 0; i + nq <= n; i++) {
		int k = 0;
		while (k < nq && u[i + k] == q[k]) k++;
		if (k == nq) {
			int a = map[i], b = map[i + nq - 1] + 1;
			if (u[i] == ' ') a++;
			add_hit(d, pg, a, b - a);
			i += nq - 1;
		}
	}
	free(u);
	free(map);
}

static void show_hit(Doc *d)
{
	if (d->cur_hit < 0 || d->cur_hit >= d->nhits) return;
	Hit *h = &d->hits[d->cur_hit];
	d->sel = 0;
	/* 捲到看得到的地方 */
	PdfText *t = &d->text[h->page];
	if (h->i < t->n) {
		cairo_matrix_t m;
		pdf_page_ctm(d->pm, h->page, scale_of(d), d->rot * 90, &m);
		double x = t->c[h->i].x0, y = t->c[h->i].y1;
		cairo_matrix_transform_point(&m, &x, &y);
		double top = d->py[h->page] + y;
		if (top < d->sy + 40 || top > d->sy + view_h() - 60) d->sy = top - view_h() / 3;
		double px, py, pw, ph;
		page_rect(d, h->page, &px, &py, &pw, &ph);
		if (px + x < view_x() + 20 || px + x > W - 40) d->sx += px + x - (view_x() + view_w() / 2);
		clamp_scroll(d);
	}
	dirty = 1;
}

static void find_next(int dir)
{
	Doc *d = D;
	if (!d || !find_s[0]) return;
	if (strcmp(d->hit_query, find_s)) {
		/* 新的搜尋：已經有文字的頁先找，其他的排隊抽文字 */
		snprintf(d->hit_query, sizeof d->hit_query, "%s", find_s);
		d->nhits = 0;
		d->cur_hit = -1;
		int cp = current_page(d);
		for (int i = 0; i < d->npages; i++) {
			if (d->tstate[i] == 2) search_page(d, i);
			else if (!d->tstate[i]) { d->tstate[i] = 1; enqueue(&wt, J_TEXT, d, i, 0, 0, 0, 0, 0, 0, 1000 + abs(i - cp)); }
		}
		find_status = search_pending(d);
	}
	if (!d->nhits) { dirty = 1; return; }
	int cp = current_page(d);
	if (d->cur_hit < 0) {
		/* 從目前這一頁開始 */
		d->cur_hit = 0;
		for (int i = 0; i < d->nhits; i++) if (d->hits[i].page >= cp) { d->cur_hit = i; break; }
		if (dir < 0) d->cur_hit = (d->cur_hit - 1 + d->nhits) % d->nhits;
	} else d->cur_hit = (d->cur_hit + dir + d->nhits) % d->nhits;
	show_hit(d);
}

/* ------------------------------------------------------------------ */
/* 編輯：權限、座標、註解、頁面                                         */
/* ------------------------------------------------------------------ */

enum { NEED_ANNOT, NEED_MODIFY, NEED_ASSEMBLE, NEED_SIGN };

/* 作者限制了修改：問擁有者密碼 */
static int may(Doc *d, int need)
{
	Pdf *p = d->pm;
	int ok = need == NEED_ANNOT ? pdf_allowed(p, 32) : need == NEED_MODIFY ? pdf_allowed(p, 8) : need == NEED_SIGN ? pdf_allowed(p, 256) || pdf_allowed(p, 32) :
	         pdf_allowed(p, 1024) || pdf_allowed(p, 8);
	if (ok) return 1;
	show_owner = 1;
	field = F_OWNER;
	owner_s[0] = 0;
	dirty = 1;
	return 0;
}

static void try_owner(void)
{
	Doc *d = D;
	if (!d) return;
	if (pdf_password(d->pm, owner_s) && d->pm->owner) {
		snprintf(d->opw, sizeof d->opw, "%s", owner_s);
		show_owner = 0;
		field = F_NONE;
		say(_("已解除修改限制"));
	} else {
		pdf_password(d->pm, d->pw);   /* 換回原本的金鑰 */
		say(_("擁有者密碼不對"));
	}
	memset(owner_s, 0, sizeof owner_s);
	dirty = 1;
}

static PMap *map_identity(int n, const unsigned char *touched)
{
	PMap *m = calloc((size_t)n + 1, sizeof *m);
	if (!m) return NULL;
	for (int i = 0; i < n; i++) m[i] = (PMap){ i, !(touched && touched[i]), 1 };
	return m;
}

static int doc_signed(Doc *d);

/* 重新組合；原本有數位簽章（會被拿掉）時提醒，回傳 1 */
static int compose_commit(Doc *d, const PdfPick *pk, int n, PMap *map)
{
	char err[300] = "";
	size_t len;
	int had = doc_signed(d);
	PdfComposeOpts o = { .base = d->pm };
	unsigned char *b = pdf_compose(pk, n, &o, &len, err, sizeof err);
	if (!b) { say(err); free(map); return -1; }
	if (doc_commit(d, b, len, map, n)) return -1;
	if (had) { say(_("原本的數位簽章已經拿掉了（整理頁面會讓簽章失效；還沒存檔，按 Ctrl+Z 可以復原）")); return 1; }
	return 0;
}

/* 修改之前：檢查權限；結構壞掉的檔案先整個重寫一次（附加更新需要完整的交叉參照表）。0 = 可以 */
static int prepare_doc(Doc *d, int need)
{
	if (!d || !d->npages || d->pm->need_password || !may(d, need)) return -1;
	if (d->pm->repaired || d->pm->startxref <= 0) {
		PdfPick *pk = calloc((size_t)d->npages + 1, sizeof *pk);
		if (!pk) return -1;
		for (int i = 0; i < d->npages; i++) pk[i] = (PdfPick){ d->pm, i, 0, 0, 0 };
		int r = compose_commit(d, pk, d->npages, map_identity(d->npages, NULL));
		free(pk);
		if (r < 0) return -1;
		say(_("檔案的結構有損壞，已經重新整理過"));
	}
	return 0;
}

/* 開始修改（附加更新） */
static PdfEdit *edit_begin(Doc *d, int need)
{
	return prepare_doc(d, need) ? NULL : pdf_edit_new(d->pm);
}

/* touched[i]：第 i 頁看起來變了（要重畫） */
static int edit_commit(Doc *d, PdfEdit *e, const unsigned char *touched)
{
	char err[300] = "";
	size_t len;
	unsigned char *b = pdf_edit_save(e, &len, err, sizeof err);
	pdf_edit_free(e);
	if (!b) { say(err); return -1; }
	return doc_commit(d, b, len, map_identity(d->npages, touched), d->npages);
}

/* 改了頁面內容（不只是註解）：這幾頁的文字也要重新抽 */
static int edit_commit_content(Doc *d, PdfEdit *e, const unsigned char *touched)
{
	char err[300] = "";
	size_t len;
	unsigned char *b = pdf_edit_save(e, &len, err, sizeof err);
	pdf_edit_free(e);
	if (!b) { say(err); return -1; }
	PMap *m = map_identity(d->npages, touched);
	if (!m) { free(b); return -1; }
	for (int i = 0; i < d->npages; i++) if (touched && touched[i]) m[i].text = 0;
	return doc_commit(d, b, len, m, d->npages);
}

static int edit_commit_page(Doc *d, PdfEdit *e, int page)
{
	unsigned char *t = calloc((size_t)d->npages + 1, 1);
	if (t && page >= 0 && page < d->npages) t[page] = 1;
	int r = edit_commit(d, e, t);
	free(t);
	return r;
}

/* 畫面座標 ↔ 某一頁的 PDF 座標 */
static void user_of(Doc *d, int pg, double x, double y, double *ux, double *uy)
{
	double px, py, pw, ph;
	page_rect(d, pg, &px, &py, &pw, &ph);
	cairo_matrix_t m;
	pdf_page_ctm(d->pm, pg, scale_of(d), d->rot * 90, &m);
	cairo_matrix_invert(&m);
	*ux = x - px;
	*uy = y - py;
	cairo_matrix_transform_point(&m, ux, uy);
}

static void dev_of(Doc *d, int pg, double ux, double uy, double *x, double *y)
{
	double px, py, pw, ph;
	page_rect(d, pg, &px, &py, &pw, &ph);
	cairo_matrix_t m;
	pdf_page_ctm(d->pm, pg, scale_of(d), d->rot * 90, &m);
	cairo_matrix_transform_point(&m, &ux, &uy);
	*x = ux + px;
	*y = uy + py;
}

/* PDF 座標的方框 → 畫面上的方框 */
static void dev_rect(Doc *d, int pg, const double r[4], double out[4])
{
	out[0] = out[1] = 1e30;
	out[2] = out[3] = -1e30;
	for (int k = 0; k < 4; k++) {
		double x, y;
		dev_of(d, pg, (k & 1) ? r[2] : r[0], (k & 2) ? r[3] : r[1], &x, &y);
		if (x < out[0]) out[0] = x;
		if (y < out[1]) out[1] = y;
		if (x > out[2]) out[2] = x;
		if (y > out[3]) out[3] = y;
	}
}

/* PDF 座標 ↔ 「看起來的」座標（頁面轉正） */
static void vis_of(Doc *d, int pg, double ux, double uy, double *vx, double *vy)
{
	double m[6], w, h;
	pdf_page_visual(d->pm, pg, m, &w, &h);
	cairo_matrix_t cm = { m[0], m[1], m[2], m[3], m[4], m[5] };
	cairo_matrix_invert(&cm);
	cairo_matrix_transform_point(&cm, &ux, &uy);
	*vx = ux;
	*vy = uy;
}

static PdfAnnotInfo *ann_get(Doc *d, int pg, int *n)
{
	*n = 0;
	if (pg < 0 || pg >= d->npages) return NULL;
	if (!d->ann) {
		d->ann = calloc((size_t)d->npages + 1, sizeof *d->ann);
		d->nann = calloc((size_t)d->npages + 1, sizeof *d->nann);
		d->ann_ok = calloc((size_t)d->npages + 1, 1);
		if (!d->ann || !d->nann || !d->ann_ok) { ann_forget(d); return NULL; }
	}
	if (!d->ann_ok[pg]) { d->nann[pg] = pdf_annot_list(d->pm, pg, &d->ann[pg]); d->ann_ok[pg] = 1; }
	*n = d->nann[pg];
	return d->ann[pg];
}

/* 點到哪個註解（上面的優先）；-1 = 沒有 */
static int annot_at(Doc *d, int pg, double ux, double uy)
{
	int n;
	PdfAnnotInfo *a = ann_get(d, pg, &n);
	double tol = 3 / scale_of(d);
	for (int i = n - 1; i >= 0; i--)
		if (ux >= a[i].rect[0] - tol && ux <= a[i].rect[2] + tol && uy >= a[i].rect[1] - tol && uy <= a[i].rect[3] + tol) return i;
	return -1;
}

/* 表單欄位 */
static PdfFormField *form_get(Doc *d, int pg, int *n)
{
	*n = 0;
	if (pg < 0 || pg >= d->npages || d->pm->need_password) return NULL;
	if (!d->form) {
		d->form = calloc((size_t)d->npages + 1, sizeof *d->form);
		d->nform = calloc((size_t)d->npages + 1, sizeof *d->nform);
		d->form_ok = calloc((size_t)d->npages + 1, 1);
		if (!d->form || !d->nform || !d->form_ok) { ann_forget(d); return NULL; }
	}
	if (!d->form_ok[pg]) { d->nform[pg] = pdf_form_list(d->pm, pg, &d->form[pg]); d->form_ok[pg] = 1; }
	*n = d->nform[pg];
	return d->form[pg];
}

static int form_at(Doc *d, int pg, double ux, double uy)
{
	int n;
	PdfFormField *f = form_get(d, pg, &n);
	for (int i = n - 1; i >= 0; i--)
		if (ux >= f[i].rect[0] && ux <= f[i].rect[2] && uy >= f[i].rect[1] && uy <= f[i].rect[3]) return i;
	return -1;
}

static PdfFormField *form_cur(Doc *d)
{
	int n;
	PdfFormField *f = d ? form_get(d, form_p, &n) : NULL;
	return f && form_i >= 0 && form_i < n ? &f[form_i] : NULL;
}

static PdfAnnotInfo *asel(Doc *d)
{
	int n;
	if (!d || d->asel_p < 0) return NULL;
	PdfAnnotInfo *a = ann_get(d, d->asel_p, &n);
	return d->asel_i >= 0 && d->asel_i < n ? &a[d->asel_i] : NULL;
}

static int markup_type(const char *sub)
{
	return !strcmp(sub, "Highlight") || !strcmp(sub, "Underline") || !strcmp(sub, "StrikeOut") || !strcmp(sub, "Squiggly");
}
static int can_resize(PdfAnnotInfo *a) { return !markup_type(a->subtype) && strcmp(a->subtype, "Text") && !a->locked; }
static int can_move(PdfAnnotInfo *a) { return !markup_type(a->subtype) && !a->locked; }

static void author_name(char *out, size_t n)
{
	struct passwd *pw = getpwuid(getuid());
	out[0] = 0;
	if (pw && pw->pw_gecos && *pw->pw_gecos) {
		snprintf(out, n, "%s", pw->pw_gecos);
		char *c = strchr(out, ',');
		if (c) *c = 0;
	}
	if (!out[0] && pw) snprintf(out, n, "%s", pw->pw_name);
}

static void rgb_of(unsigned c, double rgb[3])
{
	rgb[0] = (c >> 16 & 255) / 255.0;
	rgb[1] = (c >> 8 & 255) / 255.0;
	rgb[2] = (c & 255) / 255.0;
}

/* 加一個註解（一個版本） */
static int add_annot(Doc *d, int pg, PdfAnnotSpec *s)
{
	PdfEdit *e = edit_begin(d, NEED_ANNOT);
	if (!e) return -1;
	char who[128], err[300] = "";
	author_name(who, sizeof who);
	if (!s->author) s->author = who;
	if (pdf_annot_add(e, pg, s, err, sizeof err) < 0) { pdf_edit_free(e); say(err); return -1; }
	if (edit_commit_page(d, e, pg)) return -1;
	/* 選取剛加的（清單的最後一個） */
	int n;
	ann_get(d, pg, &n);
	d->asel_p = n ? pg : -1;
	d->asel_i = n - 1;
	return 0;
}

/* ---- 填表單 ---- */

/* 填一個欄位（一個版本，可以復原）；check：勾選框／圓形按鈕 */
static int form_set(Doc *d, PdfFormField *f, const char *text, int check, int on)
{
	PdfEdit *e = edit_begin(d, NEED_SIGN);   /* 「填寫表單」或「註解」任一個權限就可以 */
	if (!e) return -1;
	char err[300] = "";
	int pg = f->page;
	int r = check ? pdf_form_set_check(e, f, on, err, sizeof err) : pdf_form_set_text(e, f, text, err, sizeof err);
	if (r) { pdf_edit_free(e); say(_("這個欄位不能修改")); return -1; }
	return edit_commit_page(d, e, pg);   /* 之後 f 已經釋放了 */
}

static void form_open(Doc *d, int pg, int i)
{
	int n;
	PdfFormField *f = form_get(d, pg, &n);
	if (!f || i < 0 || i >= n) return;
	form_p = pg;
	form_i = i;
	snprintf(form_s, sizeof form_s, "%s", f[i].value);
	field = F_FORM;
	d->sel = 0;
	d->asel_p = d->asel_i = -1;
	/* 不在畫面上：捲過去 */
	double r[4];
	dev_rect(d, pg, f[i].rect, r);
	if (r[1] < top_h() || r[3] > H) go_page(d, pg, f[i].rect[3] + 40);
	dirty = 1;
}

/* 結束編輯文字欄位；commit：有改就寫進去 */
static void form_close(int commit)
{
	Doc *d = D;
	PdfFormField *f = form_cur(d);
	if (field == F_FORM) field = F_NONE;
	form_p = form_i = -1;
	dirty = 1;
	if (commit && f && strcmp(f->value, form_s)) form_set(d, f, form_s, 0, 0);
}

/* Tab：下一個（或上一個）文字欄位，照頁、由上而下、由左而右 */
static int form_before(const PdfFormField *a, const PdfFormField *b)
{
	if (a->page != b->page) return a->page < b->page;
	if (fabs(a->rect[3] - b->rect[3]) > 4) return a->rect[3] > b->rect[3];
	return a->rect[0] < b->rect[0];
}

static void form_next(int dir)
{
	Doc *d = D;
	PdfFormField *cur_f = form_cur(d);
	if (!d || !cur_f) { form_close(1); return; }
	PdfFormField me = *cur_f;
	form_close(1);
	int best_p = -1, best_i = -1, wrap_p = -1, wrap_i = -1;
	PdfFormField best = { 0 }, wrapf = { 0 };
	for (int pg = 0; pg < d->npages; pg++) {
		int n;
		PdfFormField *f = form_get(d, pg, &n);
		for (int i = 0; i < n; i++) {
			if (f[i].type != PFF_TEXT || f[i].readonly) continue;
			int after = dir > 0 ? form_before(&me, &f[i]) : form_before(&f[i], &me);
			if (after && (best_p < 0 || (dir > 0 ? form_before(&f[i], &best) : form_before(&best, &f[i])))) { best = f[i]; best_p = pg; best_i = i; }
			if (wrap_p < 0 || (dir > 0 ? form_before(&f[i], &wrapf) : form_before(&wrapf, &f[i]))) { wrapf = f[i]; wrap_p = pg; wrap_i = i; }
		}
	}
	if (best_p >= 0) form_open(d, best_p, best_i);
	else if (wrap_p >= 0) form_open(d, wrap_p, wrap_i);   /* 到底了：從頭 */
}

static int form_pick_i;
static void form_pick(const Arg *a) { form_pick_i = a->i; }

/* 點了表單欄位 */
static void form_click(Doc *d, int pg, int i, int xr, int yr)
{
	int n;
	PdfFormField *f = form_get(d, pg, &n);
	if (!f || i < 0 || i >= n) return;
	PdfFormField *x = &f[i];
	if (x->readonly) { say(_("這個欄位不能修改")); return; }
	if (x->type == PFF_TEXT) { form_open(d, pg, i); return; }
	if (x->type == PFF_CHECK) { form_set(d, x, NULL, 1, !x->checked); return; }
	if (x->type == PFF_RADIO) {
		if (!x->checked) form_set(d, x, NULL, 1, 1);
		else if (!x->notoggleoff) form_set(d, x, NULL, 1, 0);
		return;
	}
	/* 下拉選單、清單：列出選項 */
	static MenuItem m[66];
	static char labels[64][220];
	int k = 0;
	for (int o = 0; o < x->nopts && k < 64; o++, k++) {
		snprintf(labels[k], sizeof labels[k], "%s%s", !strcmp(x->exports[o], x->value) ? "\1" : "\2", x->opts[o]);
		for (char *c = labels[k]; *c; c++) if (*c == '\t') *c = ' ';
		m[k] = (MenuItem){ labels[k], form_pick, { .i = o } };
	}
	if (x->editable || !k) {
		if (k) m[k++] = (MenuItem){ NULL, NULL, { 0 } };
		m[k++] = (MenuItem){ N_("自己輸入…"), form_pick, { .i = -2 } };
	}
	form_pick_i = -1;
	PMWL_POPUP(wl, m, k, xr, yr);
	if (form_pick_i == -2) form_open(d, pg, i);
	else if (form_pick_i >= 0 && form_pick_i < x->nopts && strcmp(x->exports[form_pick_i], x->value)) {
		char v[1024];
		snprintf(v, sizeof v, "%s", x->exports[form_pick_i]);
		form_set(d, x, v, 0, 0);
	}
}

static void delete_annot(Doc *d)
{
	PdfAnnotInfo *a = asel(d);
	if (!a) return;
	int pg = d->asel_p, idx = a->index;
	PdfEdit *e = edit_begin(d, NEED_ANNOT);
	if (!e) return;
	if (pdf_annot_delete(e, pg, idx)) { pdf_edit_free(e); return; }
	edit_commit_page(d, e, pg);
}

static void move_annot(Doc *d, int pg, int i, const double r[4])
{
	int n;
	PdfAnnotInfo *a = ann_get(d, pg, &n);
	if (i < 0 || i >= n) return;
	int idx = a[i].index;
	PdfEdit *e = edit_begin(d, NEED_ANNOT);
	if (!e) return;
	if (pdf_annot_set_rect(e, pg, idx, r)) { pdf_edit_free(e); return; }
	if (!edit_commit_page(d, e, pg)) { d->asel_p = pg; d->asel_i = i; }
}

/* 選取的文字 → 螢光筆、底線、刪除線（每頁一個註解，每一行一塊） */
static void markup_selection(Doc *d, int type)
{
	if (!d || !d->sel) return;
	int p0, c0, p1, c1;
	sel_range(d, &p0, &c0, &p1, &c1);
	PdfEdit *e = edit_begin(d, NEED_ANNOT);
	if (!e) return;
	unsigned char *touched = calloc((size_t)d->npages + 1, 1);
	char who[128], err[300] = "";
	author_name(who, sizeof who);
	int added = 0, t = type == PA_HIGHLIGHT ? T_HIGHLIGHT : type == PA_UNDERLINE ? T_UNDERLINE : T_STRIKE;
	for (int p = p0; p <= p1 && p < d->npages; p++) {
		if (d->tstate[p] != 2) continue;
		PdfText *tx = &d->text[p];
		int a = p == p0 ? c0 : 0, b = p == p1 ? c1 : tx->n;
		if (b > tx->n) b = tx->n;
		double *q = malloc(((size_t)(b - a) + 1) * 8 * sizeof *q);
		if (!q) continue;
		int nq = 0;
		double run[4] = { 0 };
		int have = 0;
		for (int i = a; i <= b; i++) {
			PdfChar *c = i < b ? &tx->c[i] : NULL;
			if (c && (c->uni == ' ' || c->x1 - c->x0 <= 0)) continue;
			if (c && have && !c->newline) {
				double h = MIN(c->y1 - c->y0, run[3] - run[1]);
				double ov = MIN(c->y1, run[3]) - MAX(c->y0, run[1]);
				double gap = c->x0 - run[2];
				if (ov > h * 0.5 && gap < h * 1.5 && gap > -h * 0.5) {
					run[0] = MIN(run[0], c->x0); run[1] = MIN(run[1], c->y0); run[2] = MAX(run[2], c->x1); run[3] = MAX(run[3], c->y1);
					continue;
				}
			}
			if (have) {
				double *v = q + 8 * nq++;
				v[0] = run[0]; v[1] = run[3]; v[2] = run[2]; v[3] = run[3]; v[4] = run[0]; v[5] = run[1]; v[6] = run[2]; v[7] = run[1];
			}
			if (c) { run[0] = c->x0; run[1] = c->y0; run[2] = c->x1; run[3] = c->y1; have = 1; }
		}
		if (nq) {
			PdfAnnotSpec s = { .type = type, .quads = q, .nquads = nq, .author = who };
			rgb_of(palette[tool_col[t]], s.rgb);
			if (pdf_annot_add(e, p, &s, err, sizeof err) >= 0) { touched[p] = 1; added++; }
		}
		free(q);
	}
	if (added) edit_commit(d, e, touched);
	else { pdf_edit_free(e); if (err[0]) say(err); }
	free(touched);
	d->sel = 0;
}

/* ---- 整理頁面 ---- */

static int org_list(Doc *d, int *out)
{
	int n = 0;
	for (int i = 0; i < d->npages && d->osel; i++) if (d->osel[i]) out[n++] = i;
	if (!n && d->ofocus >= 0 && d->ofocus < d->npages) out[n++] = d->ofocus;
	return n;
}

static void org_rotate(Doc *d, int deg)
{
	int *sel = malloc(((size_t)d->npages + 1) * sizeof *sel);
	int n = sel ? org_list(d, sel) : 0;
	if (!n) { free(sel); return; }
	PdfEdit *e = edit_begin(d, NEED_ASSEMBLE);
	if (!e) { free(sel); return; }
	unsigned char *touched = calloc((size_t)d->npages + 1, 1);
	for (int k = 0; k < n; k++) {
		PObj *pd = pdf_edit_page(e, sel[k]);
		if (!pd) continue;
		int r = ((d->pm->pages[sel[k]].rotate + deg) % 360 + 360) % 360;
		pdf_dict_put(pdf_edit_arena(e), pd, "Rotate", pdf_new_num(pdf_edit_arena(e), r));
		touched[sel[k]] = 1;
	}
	edit_commit(d, e, touched);
	free(touched);
	free(sel);
}

/* 依照 order（舊的頁碼）重新組合 */
static int org_apply(Doc *d, const int *order, int n)
{
	if (!may(d, NEED_ASSEMBLE)) return -1;
	PdfPick *pk = calloc((size_t)n + 1, sizeof *pk);
	PMap *map = calloc((size_t)n + 1, sizeof *map);
	if (!pk || !map) { free(pk); free(map); return -1; }
	for (int i = 0; i < n; i++) {
		pk[i] = (PdfPick){ d->pm, order[i], 0, 0, 0 };
		map[i] = (PMap){ order[i], 1, 0 };
	}
	int r = compose_commit(d, pk, n, map);
	free(pk);
	return r;
}

static void org_delete(Doc *d)
{
	int *sel = malloc(((size_t)d->npages + 1) * sizeof *sel), *order = malloc(((size_t)d->npages + 1) * sizeof *order);
	int n = sel && order ? org_list(d, sel) : 0, k = 0;
	if (n && n >= d->npages) say(_("不能刪除全部的頁面"));
	else if (n) {
		for (int i = 0, j = 0; i < d->npages; i++) { if (j < n && sel[j] == i) { j++; continue; } order[k++] = i; }
		int r = org_apply(d, order, k);
		if (r >= 0) {
			char m[96];
			snprintf(m, sizeof m, _("已刪除 %d 頁"), n);
			if (!r) say(m);
			memset(d->osel, 0, (size_t)d->npages);
		}
	}
	free(sel);
	free(order);
}

/* 選取的頁搬到 to（舊頁碼的位置之前） */
static void org_move(Doc *d, int to)
{
	int *sel = malloc(((size_t)d->npages + 1) * sizeof *sel), *order = malloc(((size_t)d->npages + 1) * sizeof *order);
	int n = sel && order ? org_list(d, sel) : 0, k = 0;
	if (n) {
		for (int i = 0; i <= d->npages; i++) {
			if (i == to) for (int j = 0; j < n; j++) order[k++] = sel[j];
			if (i == d->npages) break;
			int picked = 0;
			for (int j = 0; j < n; j++) if (sel[j] == i) picked = 1;
			if (!picked) order[k++] = i;
		}
		int same = 1;
		for (int i = 0; i < k; i++) if (order[i] != i) same = 0;
		if (!same && org_apply(d, order, k) >= 0) {
			memset(d->osel, 0, (size_t)d->npages);
			for (int i = 0; i < k; i++) for (int j = 0; j < n; j++) if (order[i] == sel[j]) { d->osel[i] = 1; if (!j) d->ofocus = i; }
		}
	}
	free(sel);
	free(order);
}

static void org_extract(Doc *d)
{
	if (!may(d, NEED_ASSEMBLE)) return;
	int *sel = malloc(((size_t)d->npages + 1) * sizeof *sel);
	int n = sel ? org_list(d, sel) : 0;
	if (!n) { free(sel); return; }
	PdfPick *pk = calloc((size_t)n + 1, sizeof *pk);
	for (int i = 0; pk && i < n; i++) pk[i] = (PdfPick){ d->pm, sel[i], 0, 0, 0 };
	char err[300] = "", dir[PATH_MAX], name[300], path[PATH_MAX];
	size_t len;
	PdfComposeOpts o = { .base = d->pm };
	unsigned char *b = pk ? pdf_compose(pk, n, &o, &len, err, sizeof err) : NULL;
	if (!b) say(err);
	else {
		dir_of(d->path, dir, sizeof dir);
		char stem[256];
		snprintf(stem, sizeof stem, "%s", base_of(d->path));
		char *dot = strrchr(stem, '.');
		if (dot) *dot = 0;
		if (n == 1) snprintf(name, sizeof name, _("%s 第 %d 頁"), stem, sel[0] + 1);
		else snprintf(name, sizeof name, _("%s 第 %d-%d 頁"), stem, sel[0] + 1, sel[n - 1] + 1);
		unique_path(dir, name, path, sizeof path);
		Doc *src = d;
		if (doc_open_mem(b, len, path, src->pw[0] ? src->pw : NULL) >= 0) say(_("已擷取到新的分頁，記得存檔"));
	}
	free(pk);
	free(sel);
}

/* 在 at（舊頁碼）之前插入：空白頁（src = NULL）或另一份文件的全部頁面 */
static void org_insert(Doc *d, int at, Pdf *src)
{
	if (!may(d, NEED_ASSEMBLE)) return;
	int add = src ? src->npages : 1, n = d->npages + add;
	PdfPick *pk = calloc((size_t)n + 1, sizeof *pk);
	PMap *map = calloc((size_t)n + 1, sizeof *map);
	if (!pk || !map) { free(pk); free(map); return; }
	int ref = at > 0 ? at - 1 : 0, k = 0;
	for (int i = 0; i <= d->npages; i++) {
		if (i == at) {
			for (int j = 0; j < add; j++) {
				if (src) pk[k] = (PdfPick){ src, j, 0, 0, 0 };
				else {
					PdfPage *pg = &d->pm->pages[ref];
					int rot = pg->rotate % 180 != 0;
					pk[k] = (PdfPick){ NULL, 0, 0, rot ? pg->crop[3] - pg->crop[1] : pg->crop[2] - pg->crop[0], rot ? pg->crop[2] - pg->crop[0] : pg->crop[3] - pg->crop[1] };
				}
				map[k++] = (PMap){ -1, 0, 0 };
			}
		}
		if (i == d->npages) break;
		pk[k] = (PdfPick){ d->pm, i, 0, 0, 0 };
		map[k++] = (PMap){ i, 1, 0 };
	}
	int r = compose_commit(d, pk, n, map);
	if (r >= 0) {
		memset(d->osel, 0, (size_t)d->npages);
		for (int j = 0; j < add && d->osel; j++) d->osel[at + j] = 1;
		char m[96];
		snprintf(m, sizeof m, _("已插入 %d 頁"), add);
		if (!r) say(m);
	}
	free(pk);
}

static int org_insert_at(Doc *d)
{
	int *sel = malloc(((size_t)d->npages + 1) * sizeof *sel);
	int n = sel ? org_list(d, sel) : 0, at = n ? sel[n - 1] + 1 : panel == P_ORGANIZE ? d->npages : current_page(d) + 1;
	free(sel);
	return at;
}

/* 打開另一個檔案（已經開在分頁的直接用那個，含還沒存的修改） */
static Pdf *open_other(const char *path, PdfData **hold, int *borrowed)
{
	char rp[PATH_MAX];
	if (!realpath(path, rp)) snprintf(rp, sizeof rp, "%s", path);
	*hold = NULL;
	*borrowed = 0;
	for (int i = 0; i < ndocs; i++)
		if (!strcmp(docs[i]->path, rp) && docs[i]->npages) { *borrowed = 1; return docs[i]->pm; }
	char err[300] = "";
	PdfData *data = pdf_data_load(rp, err, sizeof err);
	Pdf *p = data ? pdf_open(data, err, sizeof err) : NULL;
	if (data) pdf_data_unref(data);
	char m[PATH_MAX + 400];
	if (!p) { snprintf(m, sizeof m, _("無法打開「%s」：%s"), base_of(rp), err); say(m); return NULL; }
	if (p->need_password && !pdf_unlock(p, "")) {
		snprintf(m, sizeof m, _("「%s」有密碼，請先在分頁裡開啟它"), base_of(rp));
		say(m);
		pdf_close(p);
		return NULL;
	}
	if (!p->npages) { snprintf(m, sizeof m, _("「%s」沒有頁面"), base_of(rp)); say(m); pdf_close(p); return NULL; }
	return p;
}

static void org_insert_file(Doc *d, const char *path)
{
	PdfData *hold;
	int borrowed;
	Pdf *p = open_other(path, &hold, &borrowed);
	if (!p) return;
	if (p->crypt && !pdf_allowed(p, 1024) && !pdf_allowed(p, 8)) say(_("那份文件的作者不允許組合頁面"));
	else org_insert(d, org_insert_at(d), p);
	if (!borrowed) pdf_close(p);
}

/* ---- 合併檔案 ---- */

static char merge_files[16][PATH_MAX];
static int nmerge;

static void merge_run(void)
{
	if (!nmerge) return;
	Pdf *ps[16] = { 0 };
	int borrowed[16] = { 0 }, ok = 1, total = 0;
	char titles_b[16][PATH_MAX];
	const char *titles[16];
	for (int i = 0; i < nmerge && ok; i++) {
		PdfData *hold;
		ps[i] = open_other(merge_files[i], &hold, &borrowed[i]);
		if (!ps[i]) { ok = 0; break; }
		if (ps[i]->crypt && !pdf_allowed(ps[i], 1024) && !pdf_allowed(ps[i], 8)) {
			char m[PATH_MAX + 100];
			snprintf(m, sizeof m, _("「%s」的作者不允許組合頁面"), base_of(merge_files[i]));
			say(m);
			ok = 0;
			break;
		}
		total += ps[i]->npages;
		snprintf(titles_b[i], sizeof titles_b[i], "%s", base_of(merge_files[i]));
		char *dot = strrchr(titles_b[i], '.');
		if (dot && !strcasecmp(dot, ".pdf")) *dot = 0;
		titles[i] = titles_b[i];
	}
	if (ok) {
		PdfPick *pk = calloc((size_t)total + 1, sizeof *pk);
		int n = 0;
		for (int i = 0; pk && i < nmerge; i++) for (int k = 0; k < ps[i]->npages; k++) pk[n++] = (PdfPick){ ps[i], k, 0, 0, 0 };
		PdfComposeOpts o = { .srcs = ps, .titles = titles, .nsrcs = nmerge };
		char err[300] = "", dir[PATH_MAX], path[PATH_MAX];
		size_t len;
		unsigned char *b = pk ? pdf_compose(pk, n, &o, &len, err, sizeof err) : NULL;
		free(pk);
		if (!b) say(err);
		else {
			dir_of(merge_files[0], dir, sizeof dir);
			unique_path(dir, _("合併的文件"), path, sizeof path);
			if (doc_open_mem(b, len, path, NULL) >= 0) {
				char m[200];
				snprintf(m, sizeof m, _("已合併 %d 個檔案，共 %d 頁，記得存檔"), nmerge, total);
				say(m);
				show_merge = 0;
			}
		}
	}
	for (int i = 0; i < nmerge; i++) if (ps[i] && !borrowed[i]) pdf_close(ps[i]);
}

/* ---- 頁碼 ---- */

static const char *const num_fmts[] = { "{n}", N_("第 {n} 頁"), "{n} / {N}", N_("第 {n} 頁，共 {N} 頁"), "- {n} -", "Page {n} of {N}" };
static int num_fmt = 1, num_pos, num_size = 10, num_start = 1, num_from = 1;

/* 只有中文的那兩個要翻譯（其他的開頭是 {，交給 _() 會被當成「{情境}」去掉） */
static const char *num_fmt_str(int i) { return i == 1 || i == 3 ? _(num_fmts[i]) : num_fmts[i]; }

/* 下一個格式：翻譯之後一樣的跳過（例如英文的「第 {n} 頁，共 {N} 頁」就是 Page {n} of {N}） */
static int num_fmt_next(int i)
{
	for (int k = 1; k < (int)LEN(num_fmts); k++) {
		int c = (i + k) % (int)LEN(num_fmts), dup = 0;
		for (int j = 0; j < c; j++) if (!strcmp(num_fmt_str(j), num_fmt_str(c))) dup = 1;
		if (!dup) return c;
	}
	return i;
}

static void number_run(void)
{
	Doc *d = D;
	PdfEdit *e = edit_begin(d, NEED_MODIFY);
	if (!e) return;
	PdfNumberOpts o = { .fmt = num_fmt_str(num_fmt), .pos = num_pos, .size = num_size, .margin = 28, .from = num_from - 1, .to = -1, .start = num_start };
	char err[300] = "";
	if (pdf_stamp_numbers(e, &o, err, sizeof err)) { pdf_edit_free(e); say(err); return; }
	unsigned char *t = calloc((size_t)d->npages + 1, 1);
	for (int i = num_from - 1; t && i < d->npages; i++) if (i >= 0) t[i] = 1;
	if (!edit_commit(d, e, t)) { show_number = 0; say(_("已加上頁碼")); }
	free(t);
}

/* ---- 簽名（存在 ~/.local/share/pomelo/signatures） ---- */

typedef struct {
	char path[PATH_MAX];
	int image;
	double aspect;                   /* 寬 / 高 */
	double **st;                     /* 筆畫：0～1 的比例，y 往上 */
	int *ns, nst;
	cairo_surface_t *img;
} Sig;
static Sig sigs[8];
static int nsigs, sig_sel = -1;

static void sig_dir(char *out, size_t n)
{
	const char *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
	if (x && *x) snprintf(out, n, "%s/pomelo/signatures", x);
	else snprintf(out, n, "%s/.local/share/pomelo/signatures", h ? h : "/tmp");
}

static void sig_free(Sig *s)
{
	for (int i = 0; i < s->nst; i++) free(s->st[i]);
	free(s->st);
	free(s->ns);
	if (s->img) cairo_surface_destroy(s->img);
	memset(s, 0, sizeof *s);
}

static int sig_load(Sig *s, const char *path)
{
	memset(s, 0, sizeof *s);
	snprintf(s->path, sizeof s->path, "%s", path);
	size_t l = strlen(path);
	if (l > 4 && !strcmp(path + l - 4, ".png")) {
		s->image = 1;
		s->img = cairo_image_surface_create_from_png(path);
		if (cairo_surface_status(s->img)) { cairo_surface_destroy(s->img); s->img = NULL; return -1; }
		s->aspect = (double)cairo_image_surface_get_width(s->img) / MAX(1, cairo_image_surface_get_height(s->img));
		return 0;
	}
	FILE *f = fopen(path, "r");
	if (!f) return -1;
	char *line = NULL;
	size_t cap = 0;
	int ok = 0;
	while (getline(&line, &cap, f) > 0) {
		if (!strncmp(line, "pomelo-signature", 16)) ok = 1;
		else if (!strncmp(line, "aspect ", 7)) s->aspect = atof(line + 7);
		else if (line[0] == 's' && line[1] == ' ' && s->nst < 400) {
			double *v = NULL;
			int n = 0, vc = 0;
			char *p = line + 2, *e;
			for (;;) {
				double a = strtod(p, &e);
				if (e == p) break;
				p = e;
				double b = strtod(p, &e);
				if (e == p) break;
				p = e;
				if (n == vc) { vc = vc ? vc * 2 : 64; double *nv = realloc(v, (size_t)vc * 2 * sizeof *nv); if (!nv) break; v = nv; }
				v[2 * n] = a;
				v[2 * n + 1] = b;
				n++;
			}
			if (!n) { free(v); continue; }
			double **nst = realloc(s->st, (size_t)(s->nst + 1) * sizeof *nst);
			int *nns = realloc(s->ns, (size_t)(s->nst + 1) * sizeof *nns);
			if (nst) s->st = nst;
			if (nns) s->ns = nns;
			if (!nst || !nns) { free(v); break; }
			s->st[s->nst] = v;
			s->ns[s->nst++] = n;
		}
	}
	free(line);
	fclose(f);
	if (!ok || !s->nst || s->aspect <= 0) { sig_free(s); return -1; }
	return 0;
}

static void sigs_load(void)
{
	for (int i = 0; i < nsigs; i++) sig_free(&sigs[i]);
	nsigs = 0;
	char dir[PATH_MAX];
	sig_dir(dir, sizeof dir);
	DIR *dd = opendir(dir);
	if (!dd) return;
	struct { char p[PATH_MAX]; time_t t; } list[32];
	int n = 0;
	struct dirent *e;
	while ((e = readdir(dd)) && n < 32) {
		size_t l = strlen(e->d_name);
		if (l < 5 || (strcmp(e->d_name + l - 4, ".sig") && strcmp(e->d_name + l - 4, ".png"))) continue;
		snprintf(list[n].p, sizeof list[n].p, "%s/%s", dir, e->d_name);
		struct stat st;
		list[n].t = stat(list[n].p, &st) ? 0 : st.st_mtime;
		n++;
	}
	closedir(dd);
	/* 新的在前面 */
	for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++) if (list[j].t > list[i].t) { char t[PATH_MAX]; time_t tt = list[i].t; memcpy(t, list[i].p, sizeof t); memcpy(list[i].p, list[j].p, sizeof t); list[i].t = list[j].t; memcpy(list[j].p, t, sizeof t); list[j].t = tt; }
	for (int i = 0; i < n && nsigs < (int)LEN(sigs); i++) if (!sig_load(&sigs[nsigs], list[i].p)) nsigs++;
	if (sig_sel >= nsigs) sig_sel = -1;
}

static void sig_mkdir(char *dir, size_t n)
{
	sig_dir(dir, n);
	char t[PATH_MAX];
	snprintf(t, sizeof t, "%s", dir);
	for (char *p = t + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(t, 0700); *p = '/'; }
	mkdir(t, 0700);
}

/* 簽名板的筆畫（畫面座標）→ 存成 0～1 的比例 */
static double *pad_st[200];
static int pad_n[200], pad_cap[200], npad;

static int sig_save_pad(void)
{
	double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
	int pts = 0;
	for (int k = 0; k < npad; k++) for (int i = 0; i < pad_n[k]; i++) {
		double x = pad_st[k][2 * i], y = pad_st[k][2 * i + 1];
		x0 = MIN(x0, x); y0 = MIN(y0, y); x1 = MAX(x1, x); y1 = MAX(y1, y);
		pts++;
	}
	if (pts < 2 || x1 - x0 < 4) { say(_("請先在框裡寫下簽名")); return -1; }
	double pad = 3, w = x1 - x0 + 2 * pad, h = MAX(y1 - y0, 8) + 2 * pad;
	char dir[PATH_MAX], path[PATH_MAX + 64];
	sig_mkdir(dir, sizeof dir);
	snprintf(path, sizeof path, "%s/sig-%ld.sig", dir, (long)time(NULL));
	FILE *f = fopen(path, "w");
	if (!f) { say(_("無法儲存簽名")); return -1; }
	fprintf(f, "pomelo-signature 1\naspect %.4f\n", w / h);
	for (int k = 0; k < npad; k++) {
		if (!pad_n[k]) continue;
		fputs("s", f);
		for (int i = 0; i < pad_n[k]; i++)
			fprintf(f, " %.4f %.4f", (pad_st[k][2 * i] - x0 + pad) / w, 1 - (pad_st[k][2 * i + 1] - y0 + pad) / h);
		fputs("\n", f);
	}
	fclose(f);
	sigs_load();
	sig_sel = 0;
	return 0;
}

/* 簽名圖片：白色背景變透明、裁掉空白、最寬 1000 像素 */
static int sig_save_image(const char *path)
{
	cairo_surface_t *src = pm_image_load(path);
	if (!src) { say(_("讀不到這張圖片（支援 PNG、JPEG）")); return -1; }
	int w = cairo_image_surface_get_width(src), h = cairo_image_surface_get_height(src);
	double k = MIN(1.0, 1000.0 / MAX(w, h));
	int nw = MAX(1, (int)(w * k)), nh = MAX(1, (int)(h * k));
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, nw, nh);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, k, k);
	cairo_set_source_surface(cr, src, 0, 0);
	cairo_paint(cr);
	cairo_destroy(cr);
	cairo_surface_destroy(src);
	cairo_surface_flush(s);
	unsigned char *px = cairo_image_surface_get_data(s);
	int st = cairo_image_surface_get_stride(s);
	int bx0 = nw, by0 = nh, bx1 = -1, by1 = -1, opaque = 1;
	for (int y = 0; y < nh && opaque; y++) for (int x = 0; x < nw; x++) if ((((uint32_t *)(px + (size_t)y * st))[x] >> 24) != 255) { opaque = 0; break; }
	for (int y = 0; y < nh; y++) {
		uint32_t *row = (uint32_t *)(px + (size_t)y * st);
		for (int x = 0; x < nw; x++) {
			uint32_t c = row[x];
			unsigned a = c >> 24, r = c >> 16 & 255, g = c >> 8 & 255, b = c & 255;
			if (opaque) {
				/* 越接近白色越透明（拍照的簽名） */
				double lum = 0.299 * r + 0.587 * g + 0.114 * b;
				double al = CLAMP((225 - lum) / 110, 0, 1);
				a = (unsigned)(al * 255);
				double dr = r * 0.75, dg = g * 0.75, db = b * 0.75;   /* 墨水深一點 */
				row[x] = a << 24 | (unsigned)(dr * al) << 16 | (unsigned)(dg * al) << 8 | (unsigned)(db * al);
			}
			if (a > 24) { bx0 = MIN(bx0, x); by0 = MIN(by0, y); bx1 = MAX(bx1, x); by1 = MAX(by1, y); }
		}
	}
	cairo_surface_mark_dirty(s);
	if (bx1 < 0) { cairo_surface_destroy(s); say(_("圖片裡找不到簽名")); return -1; }
	int pad = 4;
	bx0 = MAX(0, bx0 - pad); by0 = MAX(0, by0 - pad); bx1 = MIN(nw - 1, bx1 + pad); by1 = MIN(nh - 1, by1 + pad);
	cairo_surface_t *c = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, bx1 - bx0 + 1, by1 - by0 + 1);
	cr = cairo_create(c);
	cairo_set_source_surface(cr, s, -bx0, -by0);
	cairo_paint(cr);
	cairo_destroy(cr);
	cairo_surface_destroy(s);
	char dir[PATH_MAX], out[PATH_MAX + 64];
	sig_mkdir(dir, sizeof dir);
	snprintf(out, sizeof out, "%s/sig-%ld.png", dir, (long)time(NULL));
	int r = cairo_surface_write_to_png(c, out) == CAIRO_STATUS_SUCCESS ? 0 : -1;
	cairo_surface_destroy(c);
	if (r) { say(_("無法儲存簽名")); return -1; }
	chmod(out, 0600);
	sigs_load();
	sig_sel = 0;
	return 0;
}

static void sig_delete(int k)
{
	if (k < 0 || k >= nsigs) return;
	unlink(sigs[k].path);
	sigs_load();
	sig_sel = -1;
	if (tool == T_SIGN) tool = T_SELECT;
}

/* 預設大小：寬 150 點、高最多 60 點（看起來的座標） */
static void sig_size(Sig *s, double *w, double *h)
{
	*w = 150;
	*h = *w / s->aspect;
	if (*h > 60) { *h = 60; *w = *h * s->aspect; }
}

static void place_sig(Doc *d, int pg, double ux, double uy)
{
	if (sig_sel < 0 || sig_sel >= nsigs) return;
	Sig *s = &sigs[sig_sel];
	double vx, vy, w, h;
	vis_of(d, pg, ux, uy, &vx, &vy);
	sig_size(s, &w, &h);
	PdfAnnotSpec sp = { .rect = { vx - w / 2, vy - h / 2, vx + w / 2, vy + h / 2 } };
	if (s->image) { sp.type = PA_SIGN_IMAGE; sp.image = s->img; }
	else {
		sp.type = PA_SIGN_INK;
		sp.ink = (const double *const *)s->st;
		sp.nink = s->ns;
		sp.nstrokes = s->nst;
		sp.width = 1.6;
		rgb_of(palette[tool_col[T_SIGN]], sp.rgb);
	}
	if (!add_annot(d, pg, &sp)) tool = T_SELECT;
}

/* ---- 便利貼、文字方塊 ---- */

enum { NOTE_NEW, TEXT_NEW, NOTE_EDIT, TEXT_EDIT, LINE_EDIT, PLAIN_NEW };   /* 後兩個是編輯內容：改一行字、加入文字 */
static int note_mode, note_page, note_idx;
static double note_ux, note_uy;
static int line_a, line_b;               /* 改的那一行（第幾個字到第幾個字） */
static char line_orig[4096];
static int line_font, line_bold;         /* 改一行字：選的字型（PF_…）、粗體 */
static int line_auto, line_auto_bold;    /* 「自動」會用的字型、粗體（原本的字） */
static int add_font = PF_SANS, add_bold; /* 加入文字：記住上次選的 */

/* 核心（pdf-edit.c）會回的訊息，列在這裡給翻譯檔 */
static const char *const core_msgs[] __attribute__((unused)) = {
	N_("這一頁不能修改"), N_("找不到可以用的字型"), N_("不同的字太多了（最多 255 個）"), N_("沒有選到字"), N_("直書的字還不能修改"),
	N_("這些字在頁面的表單物件裡，還不能直接修改"), N_("讀不到頁面的內容"), N_("沒有移除任何東西"),
};

static void note_open(int mode, int pg, double ux, double uy, int idx, const char *text)
{
	note_mode = mode;
	note_page = pg;
	note_ux = ux;
	note_uy = uy;
	note_idx = idx;
	snprintf(note_s, sizeof note_s, "%s", text ? text : "");
	show_note = 1;
	field = F_NOTE;
	dirty = 1;
}

static int doc_signed(Doc *d);

/* 編輯內容：改一行字（用改的時候重新抽的文字，含每個字的 CTM） */
static void line_done(Doc *d)
{
	if (!strcmp(note_s, line_orig) && line_font == PF_AUTO && line_bold == line_auto_bold) return;
	int pg = note_page;
	if (pg < 0 || pg >= d->npages || d->tstate[pg] != 2) return;
	PdfText t;
	if (pdf_page_text_ctm(d->pm, pg, &t)) return;
	int ok = t.n == d->text[pg].n && line_b <= t.n;
	for (int i = line_a; ok && i < line_b; i++) if (t.c[i].uni != d->text[pg].c[i].uni) ok = 0;
	if (!ok) { pdf_text_free(&t); say(_("頁面的內容變了，請再點一次")); return; }
	PdfEdit *e = edit_begin(d, NEED_MODIFY);
	if (!e) { pdf_text_free(&t); return; }
	char err[300] = "";
	int had = doc_signed(d);
	int r = pdf_text_replace(e, pg, &t, line_a, line_b, note_s, line_font, line_bold, err, sizeof err);
	pdf_text_free(&t);
	if (r) { pdf_edit_free(e); say(_(err)); return; }
	unsigned char *touched = calloc((size_t)d->npages + 1, 1);
	if (touched) touched[pg] = 1;
	if (!edit_commit_content(d, e, touched) && had) say(_("已修改內容：數位簽章會顯示簽署後有修改"));
	free(touched);
}

/* 編輯內容：加入文字（點的位置是第一行字的左上角；方向跟著頁面轉正） */
static void plain_done(Doc *d)
{
	if (!note_s[0]) return;
	int pg = note_page;
	double size = text_sizes[text_size_i], m[6], w, h, vx, vy, rgb[3];
	pdf_page_visual(d->pm, pg, m, &w, &h);
	vis_of(d, pg, note_ux, note_uy, &vx, &vy);
	vy -= size * 0.88;
	double ux = m[0] * vx + m[2] * vy + m[4], uy = m[1] * vx + m[3] * vy + m[5];
	rgb_of(palette[tool_col[T_ADDTEXT]], rgb);
	PdfEdit *e = edit_begin(d, NEED_MODIFY);
	if (!e) return;
	char err[300] = "";
	int had = doc_signed(d);
	if (pdf_text_add(e, pg, ux, uy, size, atan2(m[1], m[0]), rgb, note_s, add_font, add_bold, err, sizeof err)) { pdf_edit_free(e); say(_(err)); return; }
	unsigned char *touched = calloc((size_t)d->npages + 1, 1);
	if (touched) touched[pg] = 1;
	if (!edit_commit_content(d, e, touched) && had) say(_("已修改內容：數位簽章會顯示簽署後有修改"));
	free(touched);
	tool = T_EDITTEXT;   /* 打錯了可以直接點那一行改 */
}

static void note_done(void)
{
	Doc *d = D;
	show_note = 0;
	field = F_NONE;
	if (!d) return;
	while (*note_s && note_s[strlen(note_s) - 1] == '\n') note_s[strlen(note_s) - 1] = 0;
	if (note_mode == LINE_EDIT) { line_done(d); return; }
	if (note_mode == PLAIN_NEW) { plain_done(d); return; }
	if (note_mode == NOTE_NEW || note_mode == TEXT_NEW) {
		if (note_mode == TEXT_NEW && !note_s[0]) return;
		PdfAnnotSpec s = { .type = note_mode == NOTE_NEW ? PA_NOTE : PA_FREETEXT, .rect = { note_ux, note_uy }, .text = note_s,
		                   .font_size = text_sizes[text_size_i] };
		rgb_of(palette[tool_col[note_mode == NOTE_NEW ? T_NOTE : T_TEXT]], s.rgb);
		add_annot(d, note_page, &s);
		tool = T_SELECT;
		return;
	}
	int n;
	PdfAnnotInfo *a = ann_get(d, note_page, &n);
	if (note_idx < 0 || note_idx >= n) return;
	PdfEdit *e = edit_begin(d, NEED_ANNOT);
	if (!e) return;
	char err[300] = "";
	if (note_mode == NOTE_EDIT) {
		if (pdf_annot_set_contents(e, note_page, a[note_idx].index, note_s)) { pdf_edit_free(e); return; }
		edit_commit_page(d, e, note_page);
		return;
	}
	/* 改文字方塊：刪掉重新做一個（左上角不動） */
	double vx0 = 1e30, vy1 = -1e30, ux, uy;
	for (int k = 0; k < 4; k++) {
		double vx, vy;
		vis_of(d, note_page, (k & 1) ? a[note_idx].rect[2] : a[note_idx].rect[0], (k & 2) ? a[note_idx].rect[3] : a[note_idx].rect[1], &vx, &vy);
		vx0 = MIN(vx0, vx);
		vy1 = MAX(vy1, vy);
	}
	double m[6], w, h;
	pdf_page_visual(d->pm, note_page, m, &w, &h);
	ux = m[0] * vx0 + m[2] * vy1 + m[4];
	uy = m[1] * vx0 + m[3] * vy1 + m[5];
	pdf_annot_delete(e, note_page, a[note_idx].index);
	if (note_s[0]) {
		char who[128];
		author_name(who, sizeof who);
		PdfAnnotSpec s = { .type = PA_FREETEXT, .rect = { ux, uy }, .text = note_s, .font_size = text_sizes[text_size_i], .author = who };
		rgb_of(palette[tool_col[T_TEXT]], s.rgb);
		if (pdf_annot_add(e, note_page, &s, err, sizeof err) < 0) { pdf_edit_free(e); say(err); return; }
	}
	edit_commit_page(d, e, note_page);
}

/* ------------------------------------------------------------------ */
/* 畫：圖示                                                            */
/* ------------------------------------------------------------------ */

enum { B_SIDE, B_PREV, B_NEXT, B_PAGE, B_ZOOMOUT, B_ZOOM, B_ZOOMIN, B_ROTATE, B_HAND, B_COMMENT, B_SIGN, B_ORGANIZE, B_EDIT, B_FIND, B_FPREV, B_FNEXT, B_MENU, NBTN };
#define NMENU 4
static Rect btn[NBTN], menu_r[NMENU], tab_r[MAX_DOCS], tabx_r[MAX_DOCS], sidetab_r[3];
static int hover_btn = -1, hover_menu = -1, hover_tab = -1, hover_tabx = -1, hover_side = -1;

static int in_rect(Rect r, int x, int y) { return r.w > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }

static void icon(cairo_t *cr, int b, double cx, double cy)
{
	cairo_save(cr);
	cairo_set_line_width(cr, 1.6);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	switch (b) {
	case B_SIDE:
		pm_rrect(cr, cx - 9, cy - 7, 18, 14, 2.5, 2.5);
		cairo_stroke(cr);
		cairo_rectangle(cr, cx - 9, cy - 7, 6, 14);
		cairo_fill(cr);
		break;
	case B_PREV: case B_FPREV:
		cairo_move_to(cr, cx - 6, cy + 3); cairo_line_to(cr, cx, cy - 3); cairo_line_to(cr, cx + 6, cy + 3); cairo_stroke(cr);
		break;
	case B_NEXT: case B_FNEXT:
		cairo_move_to(cr, cx - 6, cy - 3); cairo_line_to(cr, cx, cy + 3); cairo_line_to(cr, cx + 6, cy - 3); cairo_stroke(cr);
		break;
	case B_ZOOMOUT: cairo_move_to(cr, cx - 6, cy); cairo_line_to(cr, cx + 6, cy); cairo_stroke(cr); break;
	case B_ZOOMIN: cairo_move_to(cr, cx - 6, cy); cairo_line_to(cr, cx + 6, cy); cairo_move_to(cr, cx, cy - 6); cairo_line_to(cr, cx, cy + 6); cairo_stroke(cr); break;
	case B_ROTATE:
		cairo_arc(cr, cx, cy + 1, 6.5, -M_PI * 0.9, M_PI * 0.6);
		cairo_stroke(cr);
		cairo_move_to(cr, cx - 9.5, cy - 4); cairo_line_to(cr, cx - 6, cy - 1); cairo_line_to(cr, cx - 3, cy - 5); cairo_stroke(cr);
		break;
	case B_HAND:
		/* 手：四根指頭 + 手掌 */
		for (int i = 0; i < 4; i++) { cairo_move_to(cr, cx - 5 + i * 3.4, cy + 1); cairo_line_to(cr, cx - 5 + i * 3.4, cy - 6 + (i == 0 || i == 3 ? 2 : 0)); }
		cairo_stroke(cr);
		pm_rrect(cr, cx - 6.5, cy - 1, 13, 9, 3, 4);
		cairo_stroke(cr);
		break;
	case B_MENU:
		for (int i = -1; i <= 1; i++) { cairo_arc(cr, cx + i * 6, cy, 1.6, 0, 2 * M_PI); cairo_fill(cr); }
		break;
	case B_FIND:
		cairo_arc(cr, cx - 1.5, cy - 1.5, 5, 0, 2 * M_PI);
		cairo_move_to(cr, cx + 2, cy + 2); cairo_line_to(cr, cx + 6, cy + 6);
		cairo_stroke(cr);
		break;
	case B_COMMENT:
		/* 對話框 */
		pm_rrect(cr, cx - 8, cy - 7, 16, 11, 3, 3);
		cairo_stroke(cr);
		cairo_move_to(cr, cx - 4, cy + 4); cairo_line_to(cr, cx - 5, cy + 8); cairo_line_to(cr, cx, cy + 4);
		cairo_stroke(cr);
		break;
	case B_SIGN:
		/* 筆與簽名線 */
		cairo_move_to(cr, cx - 9, cy + 3);
		cairo_curve_to(cr, cx - 6, cy - 4, cx - 3, cy + 6, cx, cy + 1);
		cairo_curve_to(cr, cx + 2, cy - 2, cx + 3, cy + 4, cx + 5, cy + 2);
		cairo_stroke(cr);
		cairo_move_to(cr, cx - 9, cy + 7.5); cairo_line_to(cr, cx + 9, cy + 7.5);
		cairo_stroke(cr);
		cairo_move_to(cr, cx + 3, cy - 3); cairo_line_to(cr, cx + 8, cy - 8);
		cairo_stroke(cr);
		break;
	case B_ORGANIZE:
		for (int i = 0; i < 4; i++) { pm_rrect(cr, cx - 8 + (i & 1) * 9, cy - 8 + (i >> 1) * 9, 7, 7, 1.5, 1.5); cairo_stroke(cr); }
		break;
	case B_EDIT:
		/* 一個 T 加一枝筆 */
		cairo_move_to(cr, cx - 9, cy - 7); cairo_line_to(cr, cx - 1, cy - 7);
		cairo_move_to(cr, cx - 5, cy - 7); cairo_line_to(cr, cx - 5, cy + 6);
		cairo_stroke(cr);
		cairo_move_to(cr, cx + 1, cy + 8); cairo_line_to(cr, cx + 2, cy + 4); cairo_line_to(cr, cx + 8, cy - 2);
		cairo_line_to(cr, cx + 10, cy); cairo_line_to(cr, cx + 4, cy + 6); cairo_close_path(cr);
		cairo_stroke(cr);
		break;
	}
	cairo_restore(cr);
}

static void draw_field(cairo_t *cr, Rect r, const char *text, const char *hint, int focus, int masked)
{
	pm_rrect(cr, r.x, r.y, r.w, r.h, 7, 7);
	pm_rgb(cr, pm_dark ? 0x1c1c1e : 0xffffff);
	cairo_fill_preserve(cr);
	pm_rgb(cr, focus ? T->sel : col_line);
	cairo_set_line_width(cr, focus ? 2 : 1);
	cairo_stroke(cr);
	pm_font(cr, 13, 0);
	char shown[600];
	if (masked) {
		size_t n = 0;
		for (const char *c = text; *c && n + 4 < sizeof shown; c++) if (((unsigned char)*c & 0xc0) != 0x80) { memcpy(shown + n, "●", 3); n += 3; }
		shown[n] = 0;
	} else snprintf(shown, sizeof shown, "%s", text);
	double x = r.x + 10, maxw = r.w - 20;
	char e[600];
	if (!shown[0] && hint) { pm_rgb(cr, col_dim); pm_ellipsize(cr, hint, maxw, e, sizeof e); pm_text(cr, x, r.y + r.h / 2.0, e); }
	else {
		/* 太長：顯示後面那一段 */
		const char *t = shown;
		while (pm_textw(cr, t) > maxw && *t) { t++; while (((unsigned char)*t & 0xc0) == 0x80) t++; }
		pm_rgb(cr, col_text);
		pm_text(cr, x, r.y + r.h / 2.0, t);
		if (focus) {
			double cxp = x + pm_textw(cr, t) + 1;
			pm_rgb(cr, T->sel);
			cairo_rectangle(cr, cxp, r.y + 7, 1.5, r.h - 14);
			cairo_fill(cr);
		}
	}
}

/* ------------------------------------------------------------------ */
/* 畫：選單列、分頁、工具列                                               */
/* ------------------------------------------------------------------ */

static void draw_menubar(cairo_t *cr)
{
	pm_rgb(cr, col_bar);
	cairo_rectangle(cr, 0, 0, W, MENU_H);
	cairo_fill(cr);
	const char *names[NMENU] = { _("{選單}檔案"), _("編輯"), _("檢視"), _("{選單}工具") };
	pm_font(cr, 13, 0);
	double x = 8;
	for (int i = 0; i < NMENU; i++) {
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

static void draw_tabs(cairo_t *cr)
{
	double y = MENU_H;
	pm_rgb(cr, col_bar);
	cairo_rectangle(cr, 0, y, W, TAB_H);
	cairo_fill(cr);
	double x = 8, tw = MIN(220, (W - 16.0) / MAX(1, ndocs));
	pm_font(cr, 12.5, 0);
	for (int i = 0; i < ndocs; i++) {
		tab_r[i] = (Rect){ (int)x, (int)y + 4, (int)tw - 4, TAB_H - 4 };
		if (i == cur || i == hover_tab) {
			pm_rrect(cr, x, y + 4, tw - 4, TAB_H - 4, 7, 0);
			pm_rgb(cr, i == cur ? col_bg : col_line);
			cairo_fill(cr);
		}
		char e[300], lab[PATH_MAX + 8];
		snprintf(lab, sizeof lab, "%s%s", doc_modified(docs[i]) ? "• " : "", base_of(docs[i]->path));
		pm_ellipsize(cr, lab, tw - 40, e, sizeof e);
		pm_rgb(cr, i == cur ? col_text : col_dim);
		pm_text(cr, x + 12, y + 4 + (TAB_H - 4) / 2.0, e);
		tabx_r[i] = (Rect){ (int)(x + tw - 28), (int)y + 9, 18, 18 };
		if (i == hover_tabx) { cairo_new_path(cr); cairo_arc(cr, x + tw - 19, y + 18, 9, 0, 2 * M_PI); pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.1); cairo_fill(cr); }
		if (i == cur || i == hover_tab) {
			pm_rgb(cr, col_dim);
			cairo_set_line_width(cr, 1.3);
			cairo_move_to(cr, x + tw - 23, y + 14); cairo_line_to(cr, x + tw - 15, y + 22);
			cairo_move_to(cr, x + tw - 15, y + 14); cairo_line_to(cr, x + tw - 23, y + 22);
			cairo_stroke(cr);
		}
		x += tw;
	}
}

static const char *zoom_label(Doc *d, char *b, size_t n)
{
	if (!d || !d->npages) snprintf(b, n, "—");
	else snprintf(b, n, "%d%%", (int)lround(d->zoom * 100));
	return b;
}

static void draw_toolbar(cairo_t *cr)
{
	double y0 = MENU_H + tabs_h();
	pm_rgb(cr, col_bg);
	cairo_rectangle(cr, 0, y0, W, TB_H);
	cairo_fill(cr);
	pm_rgb(cr, col_line);
	cairo_rectangle(cr, 0, y0 + TB_H - 1, W, 1);
	cairo_fill(cr);
	Doc *d = D;
	int ok = d && d->npages;
	double bh = 30, by = y0 + (TB_H - bh) / 2, x = 8;
	for (int i = 0; i < NBTN; i++) btn[i] = (Rect){ 0, 0, 0, 0 };
	btn[B_SIDE] = (Rect){ (int)x, (int)by, 34, (int)bh }; x += 34 + 10;
	btn[B_PREV] = (Rect){ (int)x, (int)by, 30, (int)bh }; x += 32;
	btn[B_NEXT] = (Rect){ (int)x, (int)by, 30, (int)bh }; x += 34;
	pm_font(cr, 12.5, 0);
	char tot[32];
	snprintf(tot, sizeof tot, "/ %d", ok ? d->npages : 0);
	btn[B_PAGE] = (Rect){ (int)x, (int)by + 2, 54, (int)bh - 4 };
	x += 54 + 6;
	double totx = x;
	x += pm_textw(cr, tot) + 18;
	btn[B_ZOOMOUT] = (Rect){ (int)x, (int)by, 30, (int)bh }; x += 32;
	btn[B_ZOOM] = (Rect){ (int)x, (int)by, 62, (int)bh }; x += 64;
	btn[B_ZOOMIN] = (Rect){ (int)x, (int)by, 30, (int)bh }; x += 40;
	btn[B_ROTATE] = (Rect){ (int)x, (int)by, 30, (int)bh }; x += 34;
	btn[B_HAND] = (Rect){ (int)x, (int)by, 30, (int)bh }; x += 44;
	btn[B_COMMENT] = (Rect){ (int)x, (int)by, 30, (int)bh }; x += 32;
	btn[B_SIGN] = (Rect){ (int)x, (int)by, 30, (int)bh }; x += 32;
	btn[B_ORGANIZE] = (Rect){ (int)x, (int)by, 30, (int)bh }; x += 32;
	btn[B_EDIT] = (Rect){ (int)x, (int)by, 30, (int)bh }; x += 34;
	/* 右邊：搜尋框、上一個、下一個、選單 */
	double rx = W - 8 - 34;
	btn[B_MENU] = (Rect){ (int)rx, (int)by, 34, (int)bh };
	rx -= 8;
	double fw = MIN(240, MAX(120, rx - x - 70));
	if (find_s[0] || field == F_FIND) {
		rx -= 30; btn[B_FNEXT] = (Rect){ (int)rx, (int)by, 30, (int)bh };
		rx -= 30; btn[B_FPREV] = (Rect){ (int)rx, (int)by, 30, (int)bh };
		rx -= 4;
	}
	btn[B_FIND] = (Rect){ (int)(rx - fw), (int)by + 2, (int)fw, (int)bh - 4 };
	for (int b = 0; b < NBTN; b++) {
		Rect r = btn[b];
		if (!r.w || b == B_PAGE || b == B_FIND) continue;
		int disabled = !ok && b != B_SIDE && b != B_MENU;
		if (b == B_PREV) disabled |= ok && current_page(d) <= 0;
		if (b == B_NEXT) disabled |= ok && current_page(d) >= d->npages - 1;
		if ((b == B_FPREV || b == B_FNEXT) && (!d || !d->nhits)) disabled = 1;
		int on = (b == B_SIDE && show_side && ok) || (b == B_HAND && hand_tool) || (b == B_COMMENT && panel == P_COMMENT && ok) ||
		         (b == B_SIGN && panel == P_SIGN && ok) || (b == B_ORGANIZE && panel == P_ORGANIZE && ok) || (b == B_EDIT && panel == P_EDIT && ok);
		if ((b == hover_btn && !disabled) || on) {
			pm_rrect(cr, r.x, r.y, r.w, r.h, 7, 7);
			pm_rgba(cr, on ? T->sel : pm_dark ? 0xffffff : 0x000000, on ? 0.18 : 0.07);
			cairo_fill(cr);
		}
		pm_rgba(cr, col_text, disabled ? 0.3 : 0.85);
		if (b == B_ZOOM) {
			char z[16];
			zoom_label(d, z, sizeof z);
			pm_font(cr, 12.5, 0);
			pm_text(cr, r.x + 8, r.y + r.h / 2.0, z);
			/* 小三角形：點了有選單 */
			double tx = r.x + r.w - 12, ty = r.y + r.h / 2.0;
			cairo_move_to(cr, tx - 3.5, ty - 1.5); cairo_line_to(cr, tx, ty + 2); cairo_line_to(cr, tx + 3.5, ty - 1.5);
			cairo_set_line_width(cr, 1.3);
			cairo_stroke(cr);
		} else icon(cr, b, r.x + r.w / 2.0, r.y + r.h / 2.0);
	}
	/* 頁碼框 */
	char pg[16];
	snprintf(pg, sizeof pg, "%d", ok ? current_page(d) + 1 : 0);
	draw_field(cr, btn[B_PAGE], field == F_PAGE ? page_s : pg, NULL, field == F_PAGE, 0);
	pm_font(cr, 12.5, 0);
	pm_rgba(cr, col_text, ok ? 0.7 : 0.3);
	pm_text(cr, totx, by + bh / 2, tot);
	/* 搜尋框與結果數 */
	char hint[64];
	snprintf(hint, sizeof hint, "%s", _("尋找文字"));
	draw_field(cr, btn[B_FIND], find_s, hint, field == F_FIND, 0);
	if (d && find_s[0] && !strcmp(d->hit_query, find_s)) {
		char cnt[64];
		if (d->nhits) snprintf(cnt, sizeof cnt, "%d／%d%s", d->cur_hit + 1, d->nhits, find_status ? "…" : "");
		else snprintf(cnt, sizeof cnt, "%s", find_status ? _("搜尋中…") : _("找不到"));
		pm_font(cr, 11.5, 0);
		double cw = pm_textw(cr, cnt);
		Rect f = btn[B_FIND];
		if (field != F_FIND || pm_textw(cr, find_s) + cw + 40 < f.w) {
			pm_rgb(cr, col_dim);
			pm_text(cr, f.x + f.w - cw - 10, f.y + f.h / 2.0, cnt);
		}
	}
}

/* ------------------------------------------------------------------ */
/* 數位簽章：狀態                                                       */
/* ------------------------------------------------------------------ */

enum { SG_GOOD, SG_WARN, SG_BAD, SG_EMPTY };

static int sig_level(PdfSigInfo *s)
{
	if (s->status == PS_EMPTY) return SG_EMPTY;
	if (s->status != PS_OK || (s->docmdp == 1 && s->later)) return SG_BAD;
	if (s->later == 2 || !s->trusted) return SG_WARN;
	return SG_GOOD;
}

static unsigned sig_color(int lv) { return lv == SG_GOOD ? 0x34c759 : lv == SG_WARN ? 0xff9f0a : lv == SG_BAD ? 0xff3b30 : 0x8e8e93; }

/* 狀態小圖示：打勾、驚嘆號、叉叉、空心圈 */
static void sig_icon(cairo_t *cr, double cx, double cy, double r, int lv)
{
	cairo_save(cr);
	cairo_new_path(cr);
	cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
	if (lv == SG_EMPTY) { pm_rgb(cr, sig_color(lv)); cairo_set_line_width(cr, 1.5); cairo_stroke(cr); cairo_restore(cr); return; }
	pm_rgb(cr, sig_color(lv));
	cairo_fill(cr);
	pm_rgb(cr, 0xffffff);
	cairo_set_line_width(cr, MAX(1.5, r / 4));
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_new_path(cr);
	double k = r * 0.45;
	if (lv == SG_GOOD) { cairo_move_to(cr, cx - k, cy); cairo_line_to(cr, cx - k * 0.2, cy + k * 0.8); cairo_line_to(cr, cx + k, cy - k * 0.7); cairo_stroke(cr); }
	else if (lv == SG_BAD) { cairo_move_to(cr, cx - k, cy - k); cairo_line_to(cr, cx + k, cy + k); cairo_move_to(cr, cx + k, cy - k); cairo_line_to(cr, cx - k, cy + k); cairo_stroke(cr); }
	else { cairo_move_to(cr, cx, cy - k); cairo_line_to(cr, cx, cy + k * 0.25); cairo_stroke(cr); cairo_arc(cr, cx, cy + k * 0.8, MAX(1, r / 7), 0, 2 * M_PI); cairo_fill(cr); }
	cairo_restore(cr);
}

static const char *sig_integrity(PdfSigInfo *s, char *b, size_t n)
{
	switch (s->status) {
	case PS_EMPTY: return _("這個簽章欄位還沒有人簽署");
	case PS_BAD: return _("簽署之後文件被竄改了，這個簽章無效");
	case PS_BADRANGE: return _("簽章涵蓋的範圍不正常，可能被動過手腳，這個簽章無效");
	case PS_UNSUPPORTED: snprintf(b, n, _("不支援這種簽章格式（%s），無法驗證"), s->subfilter); return b;
	}
	if (s->docmdp == 1 && s->later) return _("這是不允許任何修改的認證簽章，但簽署之後文件被修改過");
	if (s->covers_all) return _("簽署之後文件沒有被修改");
	if (s->later == 1) return _("簽署之後只加了註解、表單或其他簽章，簽署的內容沒有變");
	return _("簽署之後頁面的內容被修改過，可以檢視簽署時的版本");
}

static const char *sig_identity(PdfSigInfo *s, char *b, size_t n)
{
	if (s->status == PS_EMPTY) return "";
	if (s->trusted) return _("簽署人的身分已確認");
	switch (s->trust_code) {
	case 18: return _("簽署人用的是自己簽發的憑證，無法確認是不是本人");
	case 2: case 19: case 20: return _("發證機構不在信任清單裡，無法確認簽署人的身分");
	case 10: return _("簽署時憑證已經過期");
	case 9: return _("簽署時憑證還沒生效");
	case -1: return _("簽章裡沒有簽署人的憑證");
	}
	snprintf(b, n, _("無法確認簽署人的身分：%s"), s->trust_msg);
	return b;
}

static void sig_time(PdfSigInfo *s, char *b, size_t n)
{
	b[0] = 0;
	if (!s->sign_time) return;
	struct tm tm;
	localtime_r(&s->sign_time, &tm);
	strftime(b, n, "%Y-%m-%d %H:%M:%S", &tm);
}

static int doc_signed(Doc *d)
{
	for (int i = 0; d && i < d->ndsig; i++) if (d->dsig[i].status != PS_EMPTY) return 1;
	return 0;
}

/* 文件上方的簽章狀態列 */
static int banner_h(void)
{
	Doc *d = D;
	return d && d->npages && d->ndsig && !fullscreen && panel != P_ORGANIZE ? BANNER_H : 0;
}

static Rect banner_btn;
static int hover_banner;

static void draw_banner(cairo_t *cr)
{
	Doc *d = D;
	banner_btn = (Rect){ 0, 0, 0, 0 };
	if (!banner_h()) return;
	int worst = SG_EMPTY, modified = 0;
	for (int i = 0; i < d->ndsig; i++) {
		int lv = sig_level(&d->dsig[i]);
		if (lv == SG_EMPTY) continue;
		if (worst == SG_EMPTY || lv > worst) worst = lv;
		if (d->dsig[i].status == PS_OK && d->dsig[i].later == 2) modified = 1;
	}
	const char *msg = worst == SG_BAD ? _("至少有一個簽章無效。") : worst == SG_WARN && modified ? _("已簽署，但簽署之後內容被修改過。") :
	                  worst == SG_WARN ? _("已簽署，簽章有效，但有簽署人的身分無法確認。") : worst == SG_GOOD ? _("已簽署，所有簽章都有效。") :
	                  _("這份文件有簽章欄位，還沒有人簽署。");
	double y = banner_y();
	unsigned bg = worst == SG_BAD ? 0xffe5e3 : worst == SG_WARN ? 0xfff4dc : worst == SG_GOOD ? 0xe3f7e8 : 0xeef1f6;
	if (pm_dark) bg = worst == SG_BAD ? 0x4a2523 : worst == SG_WARN ? 0x4a3b1c : worst == SG_GOOD ? 0x1f3d27 : 0x2c3038;
	pm_rgb(cr, bg);
	cairo_rectangle(cr, 0, y, W, BANNER_H);
	cairo_fill(cr);
	pm_rgb(cr, col_line);
	cairo_rectangle(cr, 0, y + BANNER_H - 1, W, 1);
	cairo_fill(cr);
	sig_icon(cr, 22, y + BANNER_H / 2.0, 8, worst);
	pm_font(cr, 13, 0);
	pm_rgb(cr, col_text);
	pm_text(cr, 40, y + BANNER_H / 2.0, msg);
	const char *bl = _("簽章面板");
	double bw = pm_textw(cr, bl) + 24;
	banner_btn = (Rect){ (int)(W - 12 - bw), (int)y + 4, (int)bw, BANNER_H - 8 };
	pm_rrect(cr, banner_btn.x, banner_btn.y, banner_btn.w, banner_btn.h, 6, 6);
	pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, hover_banner ? 0.14 : 0.07);
	cairo_fill(cr);
	pm_rgb(cr, col_text);
	pm_text(cr, banner_btn.x + 12, y + BANNER_H / 2.0, bl);
}

/* 側邊欄的簽章清單 */
#define SIGROW 70
static void draw_sig_list(cairo_t *cr, Doc *d, double top, int sw)
{
	double y = top + 8 - d->sig_sy;
	for (int i = 0; i < d->ndsig; i++, y += SIGROW) {
		if (y + SIGROW < top) continue;
		if (y > H) break;
		PdfSigInfo *s = &d->dsig[i];
		int lv = sig_level(s);
		if (show_sigprop == i) { pm_rrect(cr, 4, y, sw - 9, SIGROW - 4, 6, 6); pm_rgba(cr, T->sel, 0.16); cairo_fill(cr); }
		sig_icon(cr, 20, y + 16, 8, lv);
		char a[600], e[600], t[64], b2[300];
		if (s->status == PS_EMPTY) snprintf(a, sizeof a, "%s", _("空白簽章欄位"));
		else snprintf(a, sizeof a, "%s", s->signer);
		pm_font(cr, 12.5, 1);
		pm_rgb(cr, col_text);
		pm_ellipsize(cr, a, sw - 46, e, sizeof e);
		pm_text(cr, 36, y + 16, e);
		pm_font(cr, 11.5, 0);
		pm_rgb(cr, col_dim);
		sig_time(s, t, sizeof t);
		snprintf(a, sizeof a, "%s", s->status == PS_EMPTY ? s->field : t);
		pm_ellipsize(cr, a, sw - 46, e, sizeof e);
		pm_text(cr, 36, y + 34, e);
		const char *line = s->status == PS_OK && s->trusted ? sig_integrity(s, b2, sizeof b2) : s->status == PS_OK ? sig_identity(s, b2, sizeof b2) : sig_integrity(s, b2, sizeof b2);
		if (s->status == PS_OK && s->later == 2) line = sig_integrity(s, b2, sizeof b2);
		pm_ellipsize(cr, line, sw - 46, e, sizeof e);
		pm_rgb(cr, lv == SG_EMPTY ? col_dim : sig_color(lv));
		pm_text(cr, 36, y + 52, e);
	}
}

/* ------------------------------------------------------------------ */
/* 畫：側邊欄                                                          */
/* ------------------------------------------------------------------ */

static double side_content_h(Doc *d)
{
	if (side_tab == 2) return 8 + d->ndsig * (double)SIGROW + 8;
	if (side_tab == 0) {
		double y = 8;
		for (int i = 0; i < d->npages; i++) y += thumb_cell(d, i);
		return y + 8;
	}
	return 8 + d->nitems * 28.0 + 8;
}

static void draw_side(cairo_t *cr)
{
	Doc *d = D;
	int sw = side_now();
	if (!sw || !d) return;
	double y0 = top_h();
	pm_rgb(cr, col_side);
	cairo_rectangle(cr, 0, y0, sw, H - y0);
	cairo_fill(cr);
	pm_rgb(cr, col_line);
	cairo_rectangle(cr, sw - 1, y0, 1, H - y0);
	cairo_fill(cr);
	/* 上面的分頁：縮圖、書籤（有簽章的文件多一個「簽章」） */
	const char *names[3] = { _("頁面縮圖"), _("書籤"), _("簽章") };
	int ntab = d->ndsig ? 3 : 2;
	if (side_tab >= ntab) side_tab = 0;
	pm_font(cr, 12.5, 0);
	double hw = (sw - 16) / (double)ntab;
	sidetab_r[2] = (Rect){ 0, 0, 0, 0 };
	for (int i = 0; i < ntab; i++) {
		sidetab_r[i] = (Rect){ (int)(8 + i * hw), (int)y0 + 6, (int)hw, 26 };
		pm_rrect(cr, 8 + i * hw, y0 + 6, hw, 26, 6, 6);
		pm_rgba(cr, i == side_tab ? T->sel : col_text, i == side_tab ? 0.16 : hover_side == i ? 0.06 : 0);
		cairo_fill(cr);
		pm_rgb(cr, i == side_tab ? T->sel : col_text);
		pm_text(cr, 8 + i * hw + (hw - pm_textw(cr, names[i])) / 2, y0 + 19, names[i]);
	}
	double top = y0 + 38;
	cairo_save(cr);
	cairo_rectangle(cr, 0, top, sw - 1, H - top);
	cairo_clip(cr);
	if (side_tab == 0) {
		int cp = current_page(d);
		if (cp != d->last_cp) {
			/* 換頁了：目前這頁的縮圖不在面板裡就捲過去 */
			double yy = 8;
			for (int i = 0; i < cp; i++) yy += thumb_cell(d, i);
			double ch = thumb_cell(d, cp), avail = H - top;
			if (yy < d->side_sy || yy + ch > d->side_sy + avail) d->side_sy = MAX(0, yy - avail / 3);
			d->last_cp = cp;
			schedule();
		}
		double y = top + 8 - d->side_sy;
		for (int i = 0; i < d->npages; i++) {
			double ch = thumb_cell(d, i);
			if (y > H) break;
			if (y + ch >= top) {
				double ts = thumb_scale(d, i), tw = (d->rot & 1 ? d->h[i] : d->w[i]) * ts, th = (d->rot & 1 ? d->w[i] : d->h[i]) * ts;
				double tx = floor((sw - tw) / 2), ty = floor(y + 4);
				if (i == cp) {
					pm_rrect(cr, tx - 6, ty - 5, tw + 12, th + 10, 6, 6);
					pm_rgba(cr, T->sel, 0.25);
					cairo_fill(cr);
				}
				pm_rgb(cr, 0xffffff);
				cairo_rectangle(cr, tx, ty, tw, th);
				cairo_fill(cr);
				Tile *t = tile_find_any(d, i, ts, d->rot, 0, 0, 1);
				if (t) {
					cairo_save(cr);
					cairo_rectangle(cr, tx, ty, tw, th);
					cairo_clip(cr);
					cairo_translate(cr, tx, ty);
					cairo_scale(cr, tw / t->w, th / t->h);
					cairo_set_source_surface(cr, t->s, 0, 0);
					cairo_paint(cr);
					cairo_restore(cr);
				}
				pm_rgba(cr, 0x000000, 0.18);
				cairo_set_line_width(cr, 1);
				cairo_rectangle(cr, tx - 0.5, ty - 0.5, tw + 1, th + 1);
				cairo_stroke(cr);
				char n[16];
				snprintf(n, sizeof n, "%d", i + 1);
				pm_font(cr, 11.5, i == cp);
				pm_rgb(cr, i == cp ? T->sel : col_dim);
				pm_text(cr, (sw - pm_textw(cr, n)) / 2, ty + th + 14, n);
			}
			y += ch;
		}
	} else if (side_tab == 2) draw_sig_list(cr, d, top, sw);
	else {
		double y = top + 8 - d->outline_sy;
		if (!d->nitems) {
			pm_font(cr, 12.5, 0);
			pm_rgb(cr, col_dim);
			const char *m = _("這份文件沒有書籤");
			pm_text(cr, (sw - pm_textw(cr, m)) / 2, top + 40, m);
		}
		int cp = current_page(d), hl = -1;
		for (int i = 0; i < d->nitems; i++) if (d->items[i].o->page >= 0 && d->items[i].o->page <= cp) hl = i;
		for (int i = 0; i < d->nitems; i++, y += 28) {
			if (y + 28 < top) continue;
			if (y > H) break;
			OItem *it = &d->items[i];
			double x = 10 + it->depth * 14;
			if (i == hl) { pm_rrect(cr, 4, y, sw - 9, 26, 5, 5); pm_rgba(cr, T->sel, 0.16); cairo_fill(cr); }
			if (it->has_kids) {
				pm_rgb(cr, col_dim);
				cairo_set_line_width(cr, 1.4);
				if (it->o->open) { cairo_move_to(cr, x, y + 11); cairo_line_to(cr, x + 4, y + 15.5); cairo_line_to(cr, x + 8, y + 11); }
				else { cairo_move_to(cr, x + 2, y + 9); cairo_line_to(cr, x + 6.5, y + 13); cairo_line_to(cr, x + 2, y + 17); }
				cairo_stroke(cr);
			}
			pm_font(cr, 12.5, it->depth == 0 && it->has_kids);
			char e[600];
			pm_ellipsize(cr, it->o->title, sw - x - 24, e, sizeof e);
			pm_rgb(cr, col_text);
			pm_text(cr, x + 14, y + 13, e);
		}
	}
	cairo_restore(cr);
}

/* ------------------------------------------------------------------ */
/* 畫：頁面                                                            */
/* ------------------------------------------------------------------ */

static void char_rect(cairo_matrix_t *m, double px, double py, PdfChar *c, double r[4])
{
	double xs[4] = { c->x0, c->x1, c->x0, c->x1 }, ys[4] = { c->y0, c->y0, c->y1, c->y1 };
	r[0] = r[1] = 1e30;
	r[2] = r[3] = -1e30;
	for (int k = 0; k < 4; k++) {
		double x = xs[k], y = ys[k];
		cairo_matrix_transform_point(m, &x, &y);
		x += px; y += py;
		if (x < r[0]) r[0] = x;
		if (y < r[1]) r[1] = y;
		if (x > r[2]) r[2] = x;
		if (y > r[3]) r[3] = y;
	}
}

/* ---- 編輯內容：一行字 ---- */

/* 改字時當成同一行：沒換行、方向一樣、大小差不多、中間沒有大空隙（表格的欄） */
static int line_join(const PdfChar *a, const PdfChar *b)
{
	if (b->newline || a->vert || b->vert || (a->sop < 0) != (b->sop < 0)) return 0;
	if (fabsf(a->angle - b->angle) > 0.01f) return 0;
	float sz = MAX(a->size, b->size);
	if (sz <= 0 || fabsf(a->size - b->size) > sz * 0.2f) return 0;
	if (fabsf(a->angle) < 0.01f) return b->x0 - a->x1 < sz * 1.5f;
	return hypotf(b->ox - a->ox, b->oy - a->oy) < sz * 3;
}

static void line_range(const PdfText *t, int c, int *a, int *b)
{
	int i = c, j = c + 1;
	while (i > 0 && line_join(&t->c[i - 1], &t->c[i])) i--;
	while (j < t->n && line_join(&t->c[j - 1], &t->c[j])) j++;
	*a = i;
	*b = j;
}

/* 滑鼠下面的字（-1 = 沒有） */
static int char_under(const PdfText *t, double ux, double uy)
{
	for (int i = 0; i < t->n; i++) {
		const PdfChar *c = &t->c[i];
		if (ux >= c->x0 - 1 && ux <= c->x1 + 1 && uy >= c->y0 - 1 && uy <= c->y1 + 1) return i;
	}
	return -1;
}

static void line_text(const PdfText *t, int a, int b, char *out, size_t on)
{
	size_t k = 0;
	for (int i = a; i < b; i++) {
		unsigned u = t->c[i].uni;
		if (!u) continue;
		char tmp[8];
		int l = 0;
		if (t->c[i].space_before && i > a) tmp[l++] = ' ';
		if (u < 0x80) tmp[l++] = (char)u;
		else if (u < 0x800) { tmp[l++] = (char)(0xc0 | u >> 6); tmp[l++] = (char)(0x80 | (u & 63)); }
		else if (u < 0x10000) { tmp[l++] = (char)(0xe0 | u >> 12); tmp[l++] = (char)(0x80 | (u >> 6 & 63)); tmp[l++] = (char)(0x80 | (u & 63)); }
		else { tmp[l++] = (char)(0xf0 | u >> 18); tmp[l++] = (char)(0x80 | (u >> 12 & 63)); tmp[l++] = (char)(0x80 | (u >> 6 & 63)); tmp[l++] = (char)(0x80 | (u & 63)); }
		if (k + (size_t)l + 1 >= on) break;
		memcpy(out + k, tmp, (size_t)l);
		k += (size_t)l;
	}
	out[k] = 0;
}

static int line_editable(const PdfChar *c) { return !c->vert && c->sop >= 0; }

/* 把一段字標起來（同一行連在一起的字合併成一個方塊） */
static void mark_chars(cairo_t *cr, Doc *d, int pg, int a, int b, double px, double py, unsigned color, double alpha)
{
	PdfText *t = &d->text[pg];
	if (a < 0) a = 0;
	if (b > t->n) b = t->n;
	if (a >= b) return;
	cairo_matrix_t m;
	pdf_page_ctm(d->pm, pg, scale_of(d), d->rot * 90, &m);
	double run[4] = { 0 };
	int have = 0;
	for (int i = a; i < b; i++) {
		double r[4];
		char_rect(&m, px, py, &t->c[i], r);
		if (have && !t->c[i].newline && r[1] < run[3] && r[3] > run[1] && r[0] <= run[2] + (run[3] - run[1])) {
			if (r[0] < run[0]) run[0] = r[0];
			if (r[1] < run[1]) run[1] = r[1];
			if (r[2] > run[2]) run[2] = r[2];
			if (r[3] > run[3]) run[3] = r[3];
			continue;
		}
		if (have) cairo_rectangle(cr, run[0], run[1], run[2] - run[0], run[3] - run[1]);
		memcpy(run, r, sizeof run);
		have = 1;
	}
	if (have) cairo_rectangle(cr, run[0], run[1], run[2] - run[0], run[3] - run[1]);
	pm_rgba(cr, color, alpha);
	cairo_fill(cr);
}

static void draw_page(cairo_t *cr, Doc *d, int i)
{
	double px, py, pw, ph;
	page_rect(d, i, &px, &py, &pw, &ph);
	if (py > H || py + ph < top_h() || px > W || px + pw < view_x()) return;
	/* 陰影與紙 */
	for (int k = 1; k <= 4; k++) {
		pm_rgba(cr, 0x000000, 0.035);
		cairo_rectangle(cr, px - k + 1, py - k + 2, pw + 2 * k - 2, ph + 2 * k - 1);
		cairo_fill(cr);
	}
	pm_rgb(cr, 0xffffff);
	cairo_rectangle(cr, px, py, pw, ph);
	cairo_fill(cr);
	double s = scale_of(d);
	cairo_save(cr);
	cairo_rectangle(cr, px, py, pw, ph);
	cairo_clip(cr);
	Tile *whole = tile_find_any(d, i, s, d->rot, 0, 0, 0);
	if (whole) {
		cairo_set_source_surface(cr, whole->s, px, py);
		cairo_paint(cr);
	} else {
		/* 還沒畫好：先拿別的大小或縮圖放大頂著 */
		Tile *best = NULL;
		for (int k = 0; k < ntiles; k++) {
			Tile *t = &tiles[k];
			if (t->d != d || t->page != i || t->rot != d->rot || t->x || t->y || (t->w && t->x)) continue;
			if (!best || t->w > best->w) best = t;
		}
		if (best) {
			cairo_save(cr);
			cairo_translate(cr, px, py);
			cairo_scale(cr, pw / best->w, ph / best->h);
			cairo_set_source_surface(cr, best->s, 0, 0);
			cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
			cairo_paint(cr);
			cairo_restore(cr);
		}
		/* 分格畫的：畫已經好的格子 */
		for (int k = 0; k < ntiles; k++) {
			Tile *t = &tiles[k];
			if (t->d != d || t->page != i || t->scale != s || t->rot != d->rot || t->thumb) continue;
			if (!t->x && !t->y && t->w >= (int)pw - 1) continue;
			cairo_set_source_surface(cr, t->s, px + t->x, py + t->y);
			cairo_paint(cr);
			t->used = ++tick;
		}
	}
	/* 搜尋結果、選取 */
	if (d->tstate[i] == 2) {
		for (int k = 0; k < d->nhits; k++)
			if (d->hits[k].page == i) mark_chars(cr, d, i, d->hits[k].i, d->hits[k].i + d->hits[k].n, px, py, k == d->cur_hit ? 0xff9500 : 0xffd60a, 0.45);
		if (d->sel) {
			int p0, c0, p1, c1;
			sel_range(d, &p0, &c0, &p1, &c1);
			if (i >= p0 && i <= p1) mark_chars(cr, d, i, i == p0 ? c0 : 0, i == p1 ? c1 : d->text[i].n, px, py, T->sel, 0.3);
		}
	}
	/* 可以填的表單欄位：淡藍色（正在填的那個另外畫） */
	int nf;
	PdfFormField *ff = form_get(d, i, &nf);
	for (int k = 0; k < nf; k++) {
		if (ff[k].readonly || (field == F_FORM && i == form_p && k == form_i)) continue;
		double r[4];
		dev_rect(d, i, ff[k].rect, r);
		cairo_rectangle(cr, r[0] + 0.5, r[1] + 0.5, r[2] - r[0] - 1, r[3] - r[1] - 1);
		pm_rgba(cr, 0x2f6fdf, 0.09);
		cairo_fill_preserve(cr);
		pm_rgba(cr, 0x2f6fdf, 0.45);
		cairo_set_line_width(cr, 1);
		cairo_stroke(cr);
	}
	cairo_restore(cr);
}

/* 正在填的文字欄位：蓋在欄位上的輸入框（字的大小跟著縮放） */
static void draw_form_editor(cairo_t *cr, Doc *d)
{
	PdfFormField *f = field == F_FORM ? form_cur(d) : NULL;
	if (!f) return;
	double r[4];
	dev_rect(d, form_p, f->rect, r);
	double w = MAX(r[2] - r[0], 80), h = MAX(r[3] - r[1], 22);
	double s = scale_of(d), fs = f->font_size > 0 ? f->font_size * s : f->multiline ? 12 * s : (r[3] - r[1]) * 0.6;
	fs = CLAMP(fs, 11, 28);
	pm_rrect(cr, r[0] - 2, r[1] - 2, w + 4, h + 4, 3, 3);
	pm_rgb(cr, 0xffffff);
	cairo_fill_preserve(cr);
	pm_rgb(cr, T->sel);
	cairo_set_line_width(cr, 2);
	cairo_stroke(cr);
	cairo_save(cr);
	cairo_rectangle(cr, r[0], r[1], w, h);
	cairo_clip(cr);
	pm_font(cr, fs, 0);
	pm_rgb(cr, 0x1c1c1e);
	char shown[4096];
	if (f->password) {
		size_t k = 0;
		for (const char *c = form_s; *c && k + 4 < sizeof shown; c++) if (((unsigned char)*c & 0xc0) != 0x80) { memcpy(shown + k, "●", 3); k += 3; }
		shown[k] = 0;
	} else snprintf(shown, sizeof shown, "%s", form_s);
	double cx = r[0] + 4, cy = r[1] + h / 2.0;
	if (!f->multiline) {
		const char *t = shown;   /* 太長：顯示後面那一段 */
		while (pm_textw(cr, t) > w - 10 && *t) { t++; while (((unsigned char)*t & 0xc0) == 0x80) t++; }
		pm_text(cr, r[0] + 4, cy, t);
		cx = r[0] + 4 + pm_textw(cr, t);
	} else {
		/* 多行：照寬度換行 */
		double y = r[1] + fs * 0.75 + 2, lh = fs * 1.25;
		const char *p = shown;
		char line[1024];
		size_t ln = 0;
		line[0] = 0;
		for (;;) {
			int end = !*p || *p == '\n';
			char tmp[1100];
			int l = *p && *p != '\n' ? (((unsigned char)*p) < 0x80 ? 1 : ((unsigned char)*p) < 0xe0 ? 2 : ((unsigned char)*p) < 0xf0 ? 3 : 4) : 0;
			if (!end) {
				snprintf(tmp, sizeof tmp, "%s%.*s", line, l, p);
				if (ln && pm_textw(cr, tmp) > w - 10) end = 2;
			}
			if (end) {
				pm_text(cr, r[0] + 4, y, line);
				cx = r[0] + 4 + pm_textw(cr, line);
				cy = y;
				if (end == 1 && !*p) break;
				if (end == 1) p++;
				y += lh;
				ln = 0;
				line[0] = 0;
				continue;
			}
			if (ln + (size_t)l < sizeof line - 1) { memcpy(line + ln, p, (size_t)l); ln += (size_t)l; line[ln] = 0; }
			p += l;
		}
	}
	pm_rgb(cr, T->sel);
	cairo_rectangle(cr, cx + 1, cy - fs * 0.6, 1.5, fs * 1.2);
	cairo_fill(cr);
	cairo_restore(cr);
}

static void draw_scrollbar(cairo_t *cr, Doc *d)
{
	double vh = view_h(), th = d->total_h;
	if (th <= vh) return;
	double h = MAX(30, vh * vh / th), y = top_h() + (vh - h) * d->sy / (th - vh);
	pm_rrect(cr, W - 9, y + 2, 6, h - 4, 3, 3);
	pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.28);
	cairo_fill(cr);
}

static void center_text(cairo_t *cr, double y, const char *s, double size, int bold, unsigned col)
{
	pm_font(cr, size, bold);
	char e[600];
	pm_ellipsize(cr, s, view_w() - 60, e, sizeof e);
	pm_rgb(cr, col);
	pm_text(cr, view_x() + (view_w() - pm_textw(cr, e)) / 2, y, e);
}

static Rect welcome_open, recent_r[10], card_btn[4], card_r;
static int nrecent_r, hover_recent = -1, hover_card = -1;

static void button(cairo_t *cr, Rect r, const char *label, int primary, int hover)
{
	pm_rrect(cr, r.x, r.y, r.w, r.h, 8, 8);
	if (primary) pm_rgb(cr, T->sel);
	else pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, hover ? 0.12 : 0.07);
	cairo_fill(cr);
	pm_font(cr, 13, 0);
	pm_rgb(cr, primary ? 0xffffff : col_text);
	pm_text(cr, r.x + (r.w - pm_textw(cr, label)) / 2, r.y + r.h / 2.0, label);
}

static void draw_welcome(cairo_t *cr)
{
	double mid = top_h() + view_h() * 0.32;
	center_text(cr, mid, _("PDF 閱讀器"), 22, 1, col_text);
	center_text(cr, mid + 30, _("在檔案管理員裡按兩下 PDF，或按 Ctrl+O 開啟"), 13, 0, col_dim);
	pm_font(cr, 13, 0);
	const char *l = _("開啟檔案…");
	double bw = pm_textw(cr, l) + 44;
	welcome_open = (Rect){ (int)(view_x() + (view_w() - bw) / 2), (int)mid + 52, (int)bw, 34 };
	button(cr, welcome_open, l, 1, 0);
	nrecent_r = 0;
	double y = mid + 120;
	int shown = 0;
	for (int i = 0; i < nrecent && shown < 8; i++) {
		if (access(recent[i].path, R_OK)) continue;
		if (!shown) center_text(cr, y, _("最近開過的檔案"), 12, 1, col_dim), y += 22;
		Rect r = { (int)(view_x() + view_w() / 2 - 220), (int)y, 440, 28 };
		recent_r[nrecent_r++] = r;
		if (hover_recent == nrecent_r - 1) { pm_rrect(cr, r.x, r.y, r.w, r.h, 6, 6); pm_rgba(cr, T->sel, 0.12); cairo_fill(cr); }
		char e[600];
		pm_font(cr, 13, 0);
		pm_ellipsize(cr, base_of(recent[i].path), 260, e, sizeof e);
		pm_rgb(cr, col_text);
		pm_text(cr, r.x + 12, r.y + 14, e);
		char dir[PATH_MAX];
		snprintf(dir, sizeof dir, "%s", recent[i].path);
		char *sl = strrchr(dir, '/');
		if (sl) *sl = 0;
		const char *home = getenv("HOME");
		char shown_dir[PATH_MAX];
		if (home && !strncmp(dir, home, strlen(home))) snprintf(shown_dir, sizeof shown_dir, "~%s", dir + strlen(home));
		else snprintf(shown_dir, sizeof shown_dir, "%s", dir);
		pm_font(cr, 11.5, 0);
		pm_ellipsize(cr, shown_dir, 150, e, sizeof e);
		pm_rgb(cr, col_dim);
		pm_text(cr, r.x + r.w - 12 - pm_textw(cr, e), r.y + 14, e);
		y += 30;
		shown++;
	}
}

/* 置中的卡片（密碼、文件內容、列印、開網址） */
static void card(cairo_t *cr, double w, double h)
{
	double x = view_x() + (view_w() - w) / 2, y = top_h() + MAX(30, (view_h() - h) / 3);
	card_r = (Rect){ (int)x, (int)y, (int)w, (int)h };
	for (int k = 0; k < 4; k++) card_btn[k] = (Rect){ 0, 0, 0, 0 };
	pm_rgba(cr, 0x000000, 0.25);
	cairo_rectangle(cr, view_x(), top_h(), view_w(), view_h());
	cairo_fill(cr);
	pm_rrect(cr, x, y, w, h, 12, 12);
	pm_rgb(cr, col_bg);
	cairo_fill_preserve(cr);
	pm_rgb(cr, col_line);
	cairo_set_line_width(cr, 1);
	cairo_stroke(cr);
}

static void draw_password(cairo_t *cr, Doc *d)
{
	card(cr, 420, 190);
	Rect c = card_r;
	pm_font(cr, 15, 1);
	pm_rgb(cr, col_text);
	pm_text(cr, c.x + 24, c.y + 32, _("這份文件有密碼保護"));
	char m[PATH_MAX + 64];
	pm_font(cr, 12.5, 0);
	pm_ellipsize(cr, base_of(d->path), c.w - 48, m, sizeof m);
	pm_rgb(cr, col_dim);
	pm_text(cr, c.x + 24, c.y + 58, m);
	draw_field(cr, (Rect){ c.x + 24, c.y + 78, c.w - 48, 34 }, pass_s, _("密碼"), field == F_PASS, 1);
	card_btn[0] = (Rect){ c.x + c.w - 24 - 90, c.y + c.h - 50, 90, 32 };
	card_btn[1] = (Rect){ c.x + c.w - 24 - 190, c.y + c.h - 50, 90, 32 };
	button(cr, card_btn[0], _("開啟"), 1, hover_card == 0);
	button(cr, card_btn[1], _("取消"), 0, hover_card == 1);
}

typedef struct { const char *k; char v[PATH_MAX]; } Prop;

static void pdf_date(const char *in, char *out, size_t n)
{
	/* D:20240115093000+08'00' → 2024-01-15 09:30 */
	const char *s = in;
	if (!strncmp(s, "D:", 2)) s += 2;
	int Y = 0, M = 0, Dd = 0, h = 0, mi = 0;
	if (sscanf(s, "%4d%2d%2d%2d%2d", &Y, &M, &Dd, &h, &mi) >= 3 && Y > 1900) snprintf(out, n, "%04d-%02d-%02d %02d:%02d", Y, M ? M : 1, Dd ? Dd : 1, h, mi);
	else snprintf(out, n, "%s", in);
}

static void prop_add(Prop *pr, int *n, const char *label, const char *val)
{
	if (!val || !*val || *n >= 24) return;
	pr[*n].k = label;
	snprintf(pr[*n].v, sizeof pr[*n].v, "%s", val);
	(*n)++;
}

static int props_collect(Doc *d, Prop *pr)
{
	Pdf *p = d->pm;
	int n = 0;
#define ADD(label, val) prop_add(pr, &n, (label), (val))
	const char *home = getenv("HOME");
	char shown[PATH_MAX];
	if (home && !strncmp(d->path, home, strlen(home)) && d->path[strlen(home)] == '/') snprintf(shown, sizeof shown, "~%s", d->path + strlen(home));
	else snprintf(shown, sizeof shown, "%s", d->path);
	ADD(_("{文件}檔案"), shown);
	const char *keys[] = { "Title", "Author", "Subject", "Keywords", "Creator", "Producer" };
	const char *labels[] = { N_("標題"), N_("作者"), N_("主旨"), N_("關鍵字"), N_("建立程式"), N_("PDF 產生程式") };
	for (int i = 0; i < 6; i++) { char *v = pdf_text_utf8(pdf_get(p, p->info, keys[i])); ADD(_(labels[i]), v); free(v); }
	char b[256];
	char *cd = pdf_text_utf8(pdf_get(p, p->info, "CreationDate")), *md = pdf_text_utf8(pdf_get(p, p->info, "ModDate"));
	if (*cd) { pdf_date(cd, b, sizeof b); ADD(_("建立時間"), b); }
	if (*md) { pdf_date(md, b, sizeof b); ADD(_("修改時間"), b); }
	free(cd);
	free(md);
	const unsigned char *hd = memmem(p->data, p->len < 1024 ? p->len : 1024, "%PDF-", 5);
	if (hd) { snprintf(b, sizeof b, "%.3s", hd + 5); ADD(_("PDF 版本"), b); }
	snprintf(b, sizeof b, "%d", d->npages);
	ADD(_("頁數"), b);
	int pg = current_page(d);
	snprintf(b, sizeof b, "%.0f × %.0f pt（%.1f × %.1f %s）", d->w[pg], d->h[pg], d->w[pg] / 72 * 2.54, d->h[pg] / 72 * 2.54, _("公分"));
	ADD(_("頁面大小"), b);
	pm_human_size(b, sizeof b, (double)p->len);
	ADD(_("檔案大小"), b);
	if (p->crypt) {
		snprintf(b, sizeof b, "%s%s%s", _("{文件}已加密"), !(d->perms & 4) ? _("，不允許列印") : "", !(d->perms & 16) ? _("，不允許拷貝") : "");
		ADD(_("安全性"), b);
	}
	if (p->repaired) ADD(_("注意"), _("檔案的結構有損壞，已自動修復顯示"));
#undef ADD
	return n;
}

static void draw_props(cairo_t *cr, Doc *d)
{
	static Prop pr[24];
	int n = props_collect(d, pr);
	card(cr, 540, 66 + n * 24 + 70);
	Rect c = card_r;
	pm_font(cr, 15, 1);
	pm_rgb(cr, col_text);
	pm_text(cr, c.x + 24, c.y + 32, _("文件內容"));
	double y = c.y + 66, lw = 0;
	pm_font(cr, 12.5, 0);
	for (int i = 0; i < n; i++) lw = MAX(lw, pm_textw(cr, pr[i].k));
	lw = MIN(lw + 20, c.w / 2.0);
	for (int i = 0; i < n; i++, y += 24) {
		pm_font(cr, 12.5, 0);
		pm_rgb(cr, col_dim);
		pm_text(cr, c.x + 24, y, pr[i].k);
		char e[1024];
		pm_ellipsize(cr, pr[i].v, c.w - 48 - lw, e, sizeof e);
		pm_rgb(cr, col_text);
		pm_text(cr, c.x + 24 + lw, y, e);
	}
	card_btn[0] = (Rect){ c.x + c.w - 24 - 90, c.y + c.h - 50, 90, 32 };
	button(cr, card_btn[0], _("{按鈕}關閉"), 1, hover_card == 0);
}

static void draw_print(cairo_t *cr, Doc *d)
{
	card(cr, 460, 290);
	Rect c = card_r;
	pm_font(cr, 15, 1);
	pm_rgb(cr, col_text);
	pm_text(cr, c.x + 24, c.y + 32, _("列印"));
	pm_font(cr, 13, 0);
	double y = c.y + 70;
	pm_rgb(cr, col_dim);
	pm_text(cr, c.x + 24, y, _("{列印}印表機"));
	card_btn[2] = (Rect){ c.x + 120, (int)y - 15, c.w - 144, 30 };
	pm_rrect(cr, card_btn[2].x, card_btn[2].y, card_btn[2].w, card_btn[2].h, 7, 7);
	pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, hover_card == 2 ? 0.12 : 0.06);
	cairo_fill(cr);
	pm_rgb(cr, col_text);
	pm_text(cr, card_btn[2].x + 10, y, nprinters ? printers[printer_sel] : _("（沒有印表機）"));
	y += 44;
	pm_rgb(cr, col_dim);
	pm_text(cr, c.x + 24, y, _("份數"));
	card_btn[3] = (Rect){ c.x + 120, (int)y - 15, 110, 30 };
	pm_rrect(cr, card_btn[3].x, card_btn[3].y, card_btn[3].w, card_btn[3].h, 7, 7);
	pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.06);
	cairo_fill(cr);
	char n[16];
	snprintf(n, sizeof n, "%d", print_copies);
	pm_rgb(cr, col_text);
	pm_text(cr, card_btn[3].x + 10, y, "−");
	pm_text(cr, card_btn[3].x + (card_btn[3].w - pm_textw(cr, n)) / 2, y, n);
	pm_text(cr, card_btn[3].x + card_btn[3].w - 20, y, "+");
	y += 44;
	pm_rgb(cr, col_dim);
	pm_text(cr, c.x + 24, y, _("範圍"));
	const char *modes[3] = { _("全部"), _("目前這頁"), _("自訂") };
	double x = c.x + 120;
	for (int i = 0; i < 3; i++) {
		cairo_new_path(cr);
		cairo_arc(cr, x + 7, y, 7, 0, 2 * M_PI);
		pm_rgb(cr, print_mode == i ? T->sel : col_line);
		cairo_set_line_width(cr, print_mode == i ? 5 : 1.5);
		cairo_stroke(cr);
		pm_rgb(cr, col_text);
		pm_text(cr, x + 20, y, modes[i]);
		x += 20 + pm_textw(cr, modes[i]) + 20;
	}
	if (print_mode == 2) draw_field(cr, (Rect){ c.x + 120, (int)y + 16, c.w - 144, 30 }, range_s, _("例如 1-3,5,8"), field == F_RANGE, 0);
	card_btn[0] = (Rect){ c.x + c.w - 24 - 90, c.y + c.h - 50, 90, 32 };
	card_btn[1] = (Rect){ c.x + c.w - 24 - 190, c.y + c.h - 50, 90, 32 };
	button(cr, card_btn[0], _("列印"), 1, hover_card == 0);
	button(cr, card_btn[1], _("取消"), 0, hover_card == 1);
	(void)d;
}

static void draw_link(cairo_t *cr)
{
	card(cr, 480, 170);
	Rect c = card_r;
	pm_font(cr, 15, 1);
	pm_rgb(cr, col_text);
	pm_text(cr, c.x + 24, c.y + 32, _("要在瀏覽器開啟這個網址嗎？"));
	pm_font(cr, 12.5, 0);
	char e[2100];
	pm_ellipsize(cr, link_uri, c.w - 48, e, sizeof e);
	pm_rgb(cr, T->sel);
	pm_text(cr, c.x + 24, c.y + 66, e);
	card_btn[0] = (Rect){ c.x + c.w - 24 - 90, c.y + c.h - 50, 90, 32 };
	card_btn[1] = (Rect){ c.x + c.w - 24 - 190, c.y + c.h - 50, 90, 32 };
	button(cr, card_btn[0], _("開啟"), 1, hover_card == 0);
	button(cr, card_btn[1], _("取消"), 0, hover_card == 1);
}

enum {
	A_OPEN, A_PRINT, A_PROPS, A_SHOWFILES, A_CLOSE, A_QUIT, A_COPY, A_SELALL, A_FIND, A_FINDNEXT, A_FINDPREV,
	A_SIDE, A_THUMBS, A_OUTLINE, A_ZOOMIN, A_ZOOMOUT, A_ACTUAL, A_FITW, A_FITP, A_ROTR, A_ROTL, A_FIRST, A_PREV, A_NEXT,
	A_LAST, A_GOTO, A_HAND, A_FULL,
	A_SAVE, A_SAVEAS, A_UNDO, A_REDO, A_DELANNOT, A_EDITANNOT, A_P_COMMENT, A_P_SIGN, A_P_ORGANIZE, A_PANELCLOSE,
	A_MERGE, A_NUMBER, A_INSERTFILE, A_INSERTBLANK, A_EXTRACT, A_ROTPL, A_ROTPR, A_DELPAGES, A_NEWSIG, A_HL_SEL, A_UL_SEL,
	A_ST_SEL, A_ORG_ALL, A_REALQUIT, A_CERTSIGN, A_SIGPANEL, A_P_EDIT, A_WM,
	A_RECENT0,
	A_Z50 = 100, A_Z75, A_Z100, A_Z125, A_Z150, A_Z200, A_Z300, A_Z400,
};

/* ------------------------------------------------------------------ */
/* 畫：工具面板、整理頁面、編輯中的東西                                  */
/* ------------------------------------------------------------------ */

typedef struct { Rect r; int act; } TB2;
static TB2 tb2[64];
static int ntb2, hover_tb2 = -1;
enum { X_TOOL = 1000, X_COLOR = 2000, X_WIDTH = 3000, X_SIG = 4000, X_SIZE = 6000 };

static void tb2_add(cairo_t *cr, double *x, double y, const char *label, int act, int on, int enabled)
{
	pm_font(cr, 12.5, 0);
	double w = pm_textw(cr, label) + 18, h = TB2_H - 10;
	if (act != A_PANELCLOSE && *x + w > W - 80) { *x = W; return; }
	Rect r = { (int)*x, (int)y, (int)w, (int)h };
	int k = ntb2;
	if (ntb2 < (int)LEN(tb2)) tb2[ntb2++] = (TB2){ r, enabled ? act : -1 };
	if (on || (k == hover_tb2 && enabled)) {
		pm_rrect(cr, r.x, r.y, r.w, r.h, 6, 6);
		pm_rgba(cr, on ? T->sel : pm_dark ? 0xffffff : 0x000000, on ? 0.18 : 0.07);
		cairo_fill(cr);
	}
	pm_rgba(cr, on ? T->sel : col_text, enabled ? 0.9 : 0.35);
	pm_text(cr, r.x + 9, r.y + h / 2.0, label);
	*x += w + 2;
}

static void tb2_sep(cairo_t *cr, double *x, double y)
{
	if (*x >= W - 80) return;
	pm_rgb(cr, col_line);
	cairo_rectangle(cr, *x + 4, y + 6, 1, TB2_H - 22);
	cairo_fill(cr);
	*x += 10;
}

static void tb2_swatches(cairo_t *cr, double *x, double y, int t)
{
	for (int i = 0; i < (int)LEN(palette); i++) {
		if (*x + 24 > W - 80) return;
		Rect r = { (int)*x, (int)y + 2, 22, TB2_H - 14 };
		int k = ntb2;
		if (ntb2 < (int)LEN(tb2)) tb2[ntb2++] = (TB2){ r, X_COLOR + i };
		double cx = r.x + 11, cy = r.y + r.h / 2.0;
		if (tool_col[t] == i || k == hover_tb2) {
			cairo_arc(cr, cx, cy, 10, 0, 2 * M_PI);
			pm_rgba(cr, tool_col[t] == i ? T->sel : col_text, tool_col[t] == i ? 0.9 : 0.25);
			cairo_set_line_width(cr, 2);
			cairo_stroke(cr);
		}
		cairo_arc(cr, cx, cy, 7, 0, 2 * M_PI);
		pm_rgb(cr, palette[i]);
		cairo_fill(cr);
		*x += 24;
	}
}

static void sig_preview(cairo_t *cr, Sig *s, double x, double y, double w, double h, double alpha)
{
	/* 等比例放進 w × h */
	double bw = w, bh = w / s->aspect;
	if (bh > h) { bh = h; bw = h * s->aspect; }
	x += (w - bw) / 2;
	y += (h - bh) / 2;
	cairo_save(cr);
	if (s->image && s->img) {
		cairo_translate(cr, x, y);
		cairo_scale(cr, bw / cairo_image_surface_get_width(s->img), bh / cairo_image_surface_get_height(s->img));
		cairo_set_source_surface(cr, s->img, 0, 0);
		cairo_paint_with_alpha(cr, alpha);
	} else {
		pm_rgba(cr, palette[tool_col[T_SIGN]], alpha);
		cairo_set_line_width(cr, MAX(1, bh / 40));
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
		for (int k = 0; k < s->nst; k++) {
			for (int i = 0; i < s->ns[k]; i++) {
				double px = x + s->st[k][2 * i] * bw, py = y + (1 - s->st[k][2 * i + 1]) * bh;
				if (!i) cairo_move_to(cr, px, py);
				else cairo_line_to(cr, px, py);
			}
			if (s->ns[k] == 1) cairo_rel_line_to(cr, 0.5, 0);
			cairo_stroke(cr);
		}
	}
	cairo_restore(cr);
}

static int org_selected_count(Doc *d)
{
	int n = 0;
	for (int i = 0; i < d->npages && d->osel; i++) n += d->osel[i];
	return n;
}

static void draw_bar2(cairo_t *cr)
{
	Doc *d = D;
	ntb2 = 0;
	if (!bar2_h() || !d) return;
	double y0 = bar2_y();
	pm_rgb(cr, col_bar);
	cairo_rectangle(cr, 0, y0, W, TB2_H);
	cairo_fill(cr);
	pm_rgb(cr, col_line);
	cairo_rectangle(cr, 0, y0 + TB2_H - 1, W, 1);
	cairo_fill(cr);
	double x = 10, y = y0 + 5;
	if (panel == P_COMMENT) {
		static const char *names[] = { N_("選取"), N_("螢光筆"), N_("底線"), N_("刪除線"), N_("便利貼"), N_("文字"), N_("畫筆"), N_("方框"), N_("橢圓"), N_("直線"), N_("箭頭") };
		for (int t = T_SELECT; t <= T_ARROW; t++) {
			if (t == T_HIGHLIGHT || t == T_NOTE || t == T_PEN) tb2_sep(cr, &x, y);
			tb2_add(cr, &x, y, _(names[t]), X_TOOL + t, tool == t, 1);
		}
		if (tool != T_SELECT && tool != T_SIGN) {
			tb2_sep(cr, &x, y);
			tb2_swatches(cr, &x, y, tool);
			if (tool >= T_PEN && tool <= T_ARROW) {
				tb2_sep(cr, &x, y);
				static const char *wn[] = { N_("細"), N_("中"), N_("粗") };
				for (int i = 0; i < 3; i++) tb2_add(cr, &x, y, _(wn[i]), X_WIDTH + i, width_i == i, 1);
			}
			if (tool == T_TEXT) {
				tb2_sep(cr, &x, y);
				static const char *sn[] = { N_("{字}小"), N_("{字}中"), N_("{字}大") };
				for (int i = 0; i < 3; i++) tb2_add(cr, &x, y, _(sn[i]), X_SIZE + i, text_size_i == i, 1);
			}
		}
	} else if (panel == P_SIGN) {
		tb2_add(cr, &x, y, _("新增簽名…"), A_NEWSIG, 0, 1);
		tb2_add(cr, &x, y, _("用憑證簽署…"), A_CERTSIGN, tool == T_CERT, 1);
		tb2_sep(cr, &x, y);
		for (int i = 0; i < nsigs; i++) {
			if (x + 96 > W - 80) break;
			Rect r = { (int)x, (int)y, 92, TB2_H - 10 };
			int k = ntb2;
			if (ntb2 < (int)LEN(tb2)) tb2[ntb2++] = (TB2){ r, X_SIG + i };
			pm_rrect(cr, r.x, r.y, r.w, r.h, 6, 6);
			pm_rgb(cr, 0xffffff);
			cairo_fill(cr);
			if (sig_sel == i && tool == T_SIGN) { pm_rrect(cr, r.x, r.y, r.w, r.h, 6, 6); pm_rgb(cr, T->sel); cairo_set_line_width(cr, 2); cairo_stroke(cr); }
			else if (k == hover_tb2) { pm_rrect(cr, r.x, r.y, r.w, r.h, 6, 6); pm_rgba(cr, 0x000000, 0.3); cairo_set_line_width(cr, 1); cairo_stroke(cr); }
			sig_preview(cr, &sigs[i], r.x + 6, r.y + 3, r.w - 12, r.h - 6, 1);
			x += 96;
		}
		if (!nsigs) {
			pm_font(cr, 12.5, 0);
			pm_rgb(cr, col_dim);
			pm_text(cr, x + 4, y + (TB2_H - 10) / 2.0, _("還沒有簽名：先按「新增簽名…」"));
			x += pm_textw(cr, _("還沒有簽名：先按「新增簽名…」")) + 14;
		}
		tb2_sep(cr, &x, y);
		tb2_add(cr, &x, y, _("文字"), X_TOOL + T_TEXT, tool == T_TEXT, 1);
		tb2_add(cr, &x, y, _("選取"), X_TOOL + T_SELECT, tool == T_SELECT, 1);
		if (tool == T_SIGN || tool == T_TEXT) { tb2_sep(cr, &x, y); tb2_swatches(cr, &x, y, tool); }
	} else if (panel == P_ORGANIZE) {
		int ns = org_selected_count(d);
		tb2_add(cr, &x, y, _("向左旋轉"), A_ROTPL, 0, 1);
		tb2_add(cr, &x, y, _("向右旋轉"), A_ROTPR, 0, 1);
		tb2_add(cr, &x, y, _("刪除"), A_DELPAGES, 0, ns > 0 && ns < d->npages);
		tb2_sep(cr, &x, y);
		tb2_add(cr, &x, y, _("擷取…"), A_EXTRACT, 0, 1);
		tb2_add(cr, &x, y, _("插入檔案…"), A_INSERTFILE, 0, 1);
		tb2_add(cr, &x, y, _("插入空白頁"), A_INSERTBLANK, 0, 1);
		if (x < W - 200) {
			char m[96];
			if (ns) snprintf(m, sizeof m, _("已選取 %d 頁"), ns);
			else snprintf(m, sizeof m, "%s", _("點選頁面，拖曳可以調整順序"));
			pm_font(cr, 12, 0);
			pm_rgb(cr, col_dim);
			pm_text(cr, x + 10, y + (TB2_H - 10) / 2.0, m);
		}
	} else if (panel == P_EDIT) {
		tb2_add(cr, &x, y, _("編輯文字"), X_TOOL + T_EDITTEXT, tool == T_EDITTEXT, 1);
		tb2_add(cr, &x, y, _("加入文字"), X_TOOL + T_ADDTEXT, tool == T_ADDTEXT, 1);
		tb2_sep(cr, &x, y);
		tb2_add(cr, &x, y, _("移除浮水印…"), A_WM, 0, 1);
		if (tool == T_ADDTEXT) {
			tb2_sep(cr, &x, y);
			tb2_swatches(cr, &x, y, tool);
			tb2_sep(cr, &x, y);
			static const char *sn[] = { N_("{字}小"), N_("{字}中"), N_("{字}大") };
			for (int i = 0; i < 3; i++) tb2_add(cr, &x, y, _(sn[i]), X_SIZE + i, text_size_i == i, 1);
		}
		const char *m = tool == T_EDITTEXT ? _("點一行字就能修改") : tool == T_ADDTEXT ? _("點頁面上要加字的地方") : NULL;
		pm_font(cr, 12, 0);
		if (m && x + pm_textw(cr, m) + 20 < W - 100) {
			pm_rgb(cr, col_dim);
			pm_text(cr, x + 10, y + (TB2_H - 10) / 2.0, m);
		}
	}
	/* 右邊：關閉 */
	pm_font(cr, 12.5, 0);
	double cw = pm_textw(cr, _("{按鈕}關閉")) + 18;
	double cx = W - 10 - cw;
	tb2_add(cr, &cx, y, _("{按鈕}關閉"), A_PANELCLOSE, 0, 1);
}

/* ---- 整理頁面的格子 ---- */

#define OCW 172
#define OBW 148
#define OBH 184
static int org_drag_to = -1;

static int org_cols(void) { return MAX(1, (view_w() - 32) / OCW); }

static double org_scale(Doc *d, int i)
{
	double w = d->rot & 1 ? d->h[i] : d->w[i], h = d->rot & 1 ? d->w[i] : d->h[i];
	return MIN(OBW / MAX(w, 1), OBH / MAX(h, 1));
}

static void org_cell(Doc *d, int i, double *x, double *y)
{
	int c = org_cols();
	double x0 = view_x() + floor((view_w() - c * OCW) / 2.0);
	*x = x0 + (i % c) * OCW;
	*y = top_h() + 14 + (i / c) * OCH - d->org_sy;
}

static double org_content_h(Doc *d)
{
	int c = org_cols();
	return 14 + (double)((d->npages + c - 1) / c) * OCH + 14;
}

static void org_clamp(Doc *d)
{
	double m = org_content_h(d) - view_h();
	if (d->org_sy > m) d->org_sy = m;
	if (d->org_sy < 0) d->org_sy = 0;
}

/* 點到第幾頁（-1 = 沒有）；insert = 1：拖曳時的插入位置（0～npages） */
static int org_at(Doc *d, int x, int y, int insert)
{
	int c = org_cols();
	double x0, y0;
	org_cell(d, 0, &x0, &y0);
	int col = (int)floor((x - x0) / OCW), row = (int)floor((y - y0) / OCH);
	if (insert) {
		col = (int)floor((x - x0 + OCW / 2.0) / OCW);
		col = CLAMP(col, 0, c);
		if (row < 0) return 0;
		int i = row * c + col;
		return CLAMP(i, 0, d->npages);
	}
	if (col < 0 || col >= c || row < 0) return -1;
	int i = row * c + col;
	return i < d->npages ? i : -1;
}

static void draw_organize(cairo_t *cr, Doc *d)
{
	pm_rgb(cr, col_view);
	cairo_rectangle(cr, view_x(), top_h(), view_w(), view_h());
	cairo_fill(cr);
	cairo_save(cr);
	cairo_rectangle(cr, view_x(), top_h(), view_w(), view_h());
	cairo_clip(cr);
	for (int i = 0; i < d->npages; i++) {
		double x, y;
		org_cell(d, i, &x, &y);
		if (y > H) break;
		if (y + OCH < top_h()) continue;
		double s = org_scale(d, i), tw = (d->rot & 1 ? d->h[i] : d->w[i]) * s, th = (d->rot & 1 ? d->w[i] : d->h[i]) * s;
		double tx = floor(x + (OCW - tw) / 2), ty = floor(y + 8 + (OBH - th));
		if (d->osel && d->osel[i]) {
			pm_rrect(cr, x + 4, y, OCW - 8, OCH - 6, 10, 10);
			pm_rgba(cr, T->sel, 0.22);
			cairo_fill(cr);
		} else if (i == d->ofocus) {
			pm_rrect(cr, x + 4, y, OCW - 8, OCH - 6, 10, 10);
			pm_rgba(cr, T->sel, 0.5);
			cairo_set_line_width(cr, 1);
			cairo_stroke(cr);
		}
		for (int k = 1; k <= 3; k++) { pm_rgba(cr, 0x000000, 0.04); cairo_rectangle(cr, tx - k + 1, ty - k + 2, tw + 2 * k - 2, th + 2 * k - 1); cairo_fill(cr); }
		pm_rgb(cr, 0xffffff);
		cairo_rectangle(cr, tx, ty, tw, th);
		cairo_fill(cr);
		Tile *t = tile_find_any(d, i, s, d->rot, 0, 0, 1);
		if (t) {
			cairo_save(cr);
			cairo_rectangle(cr, tx, ty, tw, th);
			cairo_clip(cr);
			cairo_translate(cr, tx, ty);
			cairo_scale(cr, tw / t->w, th / t->h);
			cairo_set_source_surface(cr, t->s, 0, 0);
			cairo_paint(cr);
			cairo_restore(cr);
		}
		char n[16];
		snprintf(n, sizeof n, "%d", i + 1);
		pm_font(cr, 12, d->osel && d->osel[i]);
		pm_rgb(cr, d->osel && d->osel[i] ? T->sel : col_text);
		pm_text(cr, x + (OCW - pm_textw(cr, n)) / 2, y + 8 + OBH + 18, n);
	}
	/* 拖曳中：插入的位置 */
	if (org_drag_to >= 0) {
		double x, y;
		int c = org_cols(), i = org_drag_to;
		org_cell(d, i, &x, &y);
		if (i % c == 0 && i > 0 && i == d->npages) { org_cell(d, i - 1, &x, &y); x += OCW; }
		pm_rgb(cr, T->sel);
		cairo_rectangle(cr, x - 2, y + 4, 4, OBH + 8);
		cairo_fill(cr);
	}
	/* 捲軸 */
	double vh = view_h(), th = org_content_h(d);
	if (th > vh) {
		double h = MAX(30, vh * vh / th), y = top_h() + (vh - h) * d->org_sy / (th - vh);
		pm_rrect(cr, W - 9, y + 2, 6, h - 4, 3, 3);
		pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.28);
		cairo_fill(cr);
	}
	cairo_restore(cr);
}

/* ---- 頁面上：選取的註解、正在畫的東西、簽名預覽 ---- */

enum { DRAG_NONE, DRAG_SEL, DRAG_PAN, DRAG_SIDE, DRAG_SCROLL, DRAG_CREATE, DRAG_AMOVE, DRAG_ARESIZE, DRAG_ORG, DRAG_PAD };
static int drag, drag_moved, drag_x, drag_y;
static double drag_sx, drag_sy;
static int mouse_x = -1, mouse_y = -1;
static int cpage;                        /* 正在畫的那一頁 */
static double cu0, cv0, cu1, cv1;        /* 起點、目前（PDF 座標） */
static double *stroke;
static int nstroke, stroke_cap;
static double amove_r[4];                /* 拖曳中的註解外框（PDF 座標） */
static int hl_pg = -1, hl_a, hl_b;       /* 編輯文字：滑鼠下面的那一行 */

static void stroke_add(double x, double y)
{
	if (nstroke == stroke_cap) {
		int c = stroke_cap ? stroke_cap * 2 : 256;
		double *n = realloc(stroke, (size_t)c * 2 * sizeof *n);
		if (!n) return;
		stroke = n;
		stroke_cap = c;
	}
	stroke[2 * nstroke] = x;
	stroke[2 * nstroke + 1] = y;
	nstroke++;
}

static int new_card(void);

/* 斜的一行字：沿著文字方向的框（四個角，畫面座標）。從基線往上 0.9、往下 0.25 個字高 */
static void line_quad(Doc *d, int pg, int a, int b, double q[8])
{
	PdfChar *c = d->text[pg].c;
	double ux = cos(c[a].angle), uy = sin(c[a].angle), lo = 1e30, hi = -1e30, h = 0;
	for (int k = a; k < b; k++) {
		double p = (c[k].ox - c[a].ox) * ux + (c[k].oy - c[a].oy) * uy;
		lo = MIN(lo, p);
		hi = MAX(hi, p + c[k].tadv * c[k].size / 1000);
		h = MAX(h, c[k].size);
	}
	double vx = -uy, vy = ux, t[4] = { lo, hi, hi, lo }, n[4] = { -0.25 * h, -0.25 * h, 0.9 * h, 0.9 * h };
	for (int k = 0; k < 4; k++) dev_of(d, pg, c[a].ox + ux * t[k] + vx * n[k], c[a].oy + uy * t[k] + vy * n[k], &q[2 * k], &q[2 * k + 1]);
}

/* 一行字的外框（畫面座標） */
static void line_box(Doc *d, int pg, int a, int b, double r[4])
{
	double px, py, pw, ph;
	page_rect(d, pg, &px, &py, &pw, &ph);
	cairo_matrix_t m;
	pdf_page_ctm(d->pm, pg, scale_of(d), d->rot * 90, &m);
	r[0] = r[1] = 1e30;
	r[2] = r[3] = -1e30;
	for (int k = a; k < b; k++) {
		double q[4];
		char_rect(&m, px, py, &d->text[pg].c[k], q);
		r[0] = MIN(r[0], q[0]); r[1] = MIN(r[1], q[1]); r[2] = MAX(r[2], q[2]); r[3] = MAX(r[3], q[3]);
	}
}

static void draw_edit_overlay(cairo_t *cr, Doc *d, int i)
{
	double s = scale_of(d);
	/* 編輯文字：每一行可以改的字畫淡淡的框，滑鼠下面那一行畫明顯一點 */
	if (panel == P_EDIT && tool == T_EDITTEXT && d->tstate[i] == 2 && !new_card()) {
		PdfText *t = &d->text[i];
		cairo_save(cr);
		cairo_set_line_width(cr, 1);
		for (int a = 0, b; a < t->n; a = b) {
			b = a + 1;
			while (b < t->n && line_join(&t->c[b - 1], &t->c[b])) b++;
			if (!line_editable(&t->c[a])) continue;
			int on = hl_pg == i && hl_a == a;
			if (fabsf(t->c[a].angle) > 0.01f) {
				double q[8];
				line_quad(d, i, a, b, q);
				cairo_move_to(cr, q[0], q[1]);
				for (int k = 1; k < 4; k++) cairo_line_to(cr, q[2 * k], q[2 * k + 1]);
				cairo_close_path(cr);
			} else {
				double r[4];
				line_box(d, i, a, b, r);
				cairo_rectangle(cr, floor(r[0]) - 2.5, floor(r[1]) - 1.5, ceil(r[2] - r[0]) + 5, ceil(r[3] - r[1]) + 3);
			}
			if (on) { pm_rgba(cr, T->sel, 0.1); cairo_fill_preserve(cr); }
			pm_rgba(cr, T->sel, on ? 0.9 : 0.25);
			cairo_stroke(cr);
		}
		cairo_restore(cr);
	}
	/* 空白的簽章欄位：虛線框，提示可以按這裡簽署 */
	for (int k = 0; k < d->ndsig; k++) {
		PdfSigInfo *si = &d->dsig[k];
		if (si->status != PS_EMPTY || si->page != i || si->rect[2] - si->rect[0] < 1) continue;
		double r[4];
		dev_rect(d, i, si->rect, r);
		cairo_save(cr);
		cairo_rectangle(cr, r[0], r[1], r[2] - r[0], r[3] - r[1]);
		pm_rgba(cr, T->sel, 0.08);
		cairo_fill_preserve(cr);
		double dash[2] = { 4, 3 };
		cairo_set_dash(cr, dash, 2, 0);
		cairo_set_line_width(cr, 1.2);
		pm_rgba(cr, T->sel, 0.8);
		cairo_stroke(cr);
		cairo_restore(cr);
		pm_font(cr, MIN(12, MAX(8, (r[3] - r[1]) / 3)), 0);
		const char *m = _("按這裡簽署");
		if (pm_textw(cr, m) < r[2] - r[0] - 8) {
			pm_rgb(cr, T->sel);
			pm_text(cr, r[0] + (r[2] - r[0] - pm_textw(cr, m)) / 2, (r[1] + r[3]) / 2, m);
		}
	}
	/* 選取的註解 */
	PdfAnnotInfo *a = asel(d);
	if (a && d->asel_p == i) {
		double r[4];
		dev_rect(d, i, (drag == DRAG_AMOVE || drag == DRAG_ARESIZE) && drag_moved ? amove_r : a->rect, r);
		cairo_save(cr);
		double dash[2] = { 4, 3 };
		cairo_set_dash(cr, dash, 2, 0);
		cairo_set_line_width(cr, 1.5);
		pm_rgb(cr, T->sel);
		cairo_rectangle(cr, floor(r[0]) - 1.5, floor(r[1]) - 1.5, ceil(r[2] - r[0]) + 3, ceil(r[3] - r[1]) + 3);
		cairo_stroke(cr);
		cairo_restore(cr);
		if (can_resize(a)) {
			cairo_rectangle(cr, r[2] - 3, r[3] - 3, 8, 8);
			pm_rgb(cr, 0xffffff);
			cairo_fill_preserve(cr);
			pm_rgb(cr, T->sel);
			cairo_set_line_width(cr, 1.5);
			cairo_stroke(cr);
		}
	}
	/* 正在畫 */
	if (drag == DRAG_CREATE && cpage == i) {
		unsigned col = palette[tool_col[tool]];
		cairo_save(cr);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
		cairo_set_line_width(cr, MAX(1, widths[width_i] * s));
		pm_rgb(cr, col);
		double x0, y0, x1, y1;
		if (tool == T_PEN) {
			for (int k = 0; k < nstroke; k++) {
				dev_of(d, i, stroke[2 * k], stroke[2 * k + 1], &x0, &y0);
				if (!k) cairo_move_to(cr, x0, y0);
				else cairo_line_to(cr, x0, y0);
			}
			cairo_stroke(cr);
		} else {
			dev_of(d, i, cu0, cv0, &x0, &y0);
			dev_of(d, i, cu1, cv1, &x1, &y1);
			if (tool == T_RECT) cairo_rectangle(cr, MIN(x0, x1), MIN(y0, y1), fabs(x1 - x0), fabs(y1 - y0));
			else if (tool == T_CERT) {
				double dash[2] = { 5, 3 };
				cairo_set_dash(cr, dash, 2, 0);
				cairo_set_line_width(cr, 1.5);
				pm_rgb(cr, T->sel);
				cairo_rectangle(cr, MIN(x0, x1) + 0.5, MIN(y0, y1) + 0.5, fabs(x1 - x0), fabs(y1 - y0));
			}
			else if (tool == T_ELLIPSE && fabs(x1 - x0) > 1 && fabs(y1 - y0) > 1) {
				cairo_save(cr);
				cairo_translate(cr, (x0 + x1) / 2, (y0 + y1) / 2);
				cairo_scale(cr, fabs(x1 - x0) / 2, fabs(y1 - y0) / 2);
				cairo_arc(cr, 0, 0, 1, 0, 2 * M_PI);
				cairo_restore(cr);
			} else if (tool == T_LINE || tool == T_ARROW) {
				cairo_move_to(cr, x0, y0);
				cairo_line_to(cr, x1, y1);
				if (tool == T_ARROW) {
					double ang = atan2(y1 - y0, x1 - x0), hl = MAX(8, widths[width_i] * 4) * s;
					for (int k = -1; k <= 1; k += 2) { cairo_move_to(cr, x1, y1); cairo_line_to(cr, x1 - hl * cos(ang + k * 0.45), y1 - hl * sin(ang + k * 0.45)); }
				}
			}
			cairo_stroke(cr);
		}
		cairo_restore(cr);
	}
	/* 簽名：跟著滑鼠的預覽 */
	if (tool == T_SIGN && sig_sel >= 0 && sig_sel < nsigs && mouse_x >= view_x() && drag == DRAG_NONE) {
		double px, py, pw, ph;
		page_rect(d, i, &px, &py, &pw, &ph);
		if (mouse_x >= px && mouse_x < px + pw && mouse_y >= py && mouse_y < py + ph) {
			double w, h;
			sig_size(&sigs[sig_sel], &w, &h);
			w *= s;
			h *= s;
			sig_preview(cr, &sigs[sig_sel], mouse_x - w / 2, mouse_y - h / 2, w, h, 0.6);
			cairo_save(cr);
			double dash[2] = { 3, 3 };
			cairo_set_dash(cr, dash, 2, 0);
			pm_rgba(cr, T->sel, 0.8);
			cairo_set_line_width(cr, 1);
			cairo_rectangle(cr, mouse_x - w / 2 + 0.5, mouse_y - h / 2 + 0.5, w, h);
			cairo_stroke(cr);
			cairo_restore(cr);
		}
	}
}

/* 便利貼：選取時在旁邊顯示內容 */
static void draw_note_bubble(cairo_t *cr, Doc *d)
{
	PdfAnnotInfo *a = asel(d);
	if (!a || drag != DRAG_NONE || (!a->contents[0] && strcmp(a->subtype, "Text"))) return;
	if (!strcmp(a->subtype, "FreeText") || !strcmp(a->subtype, "Stamp")) return;
	double r[4];
	dev_rect(d, d->asel_p, a->rect, r);
	const char *txt = a->contents[0] ? a->contents : _("（沒有內容，按兩下編輯）");
	pm_font(cr, 12.5, 0);
	/* 依換行切開，每行最寬 280 */
	char lines[12][300];
	int nl = 0;
	double maxw = 0;
	for (const char *p = txt; *p && nl < 12;) {
		const char *e = strchr(p, '\n');
		size_t l = e ? (size_t)(e - p) : strlen(p);
		if (l > 299) l = 299;
		memcpy(lines[nl], p, l);
		lines[nl][l] = 0;
		char el[600];
		pm_ellipsize(cr, lines[nl], 280, el, sizeof el);
		snprintf(lines[nl], sizeof lines[nl], "%s", el);
		maxw = MAX(maxw, pm_textw(cr, lines[nl]));
		nl++;
		p = e ? e + 1 : p + l;
	}
	char who[300] = "";
	if (a->author[0]) snprintf(who, sizeof who, "%s", a->author);
	pm_font(cr, 11.5, 1);
	if (who[0]) maxw = MAX(maxw, pm_textw(cr, who));
	double bw = maxw + 24, bh = nl * 18 + 16 + (who[0] ? 18 : 0);
	double bx = r[2] + 10, by = r[1];
	if (bx + bw > W - 8) bx = r[0] - 10 - bw;
	if (by + bh > H - 8) by = H - 8 - bh;
	pm_rrect(cr, bx, by, bw, bh, 8, 8);
	pm_rgb(cr, pm_dark ? 0x3a3a3c : 0xfffbe6);
	cairo_fill_preserve(cr);
	pm_rgba(cr, 0x000000, 0.2);
	cairo_set_line_width(cr, 1);
	cairo_stroke(cr);
	double y = by + 17;
	if (who[0]) { pm_font(cr, 11.5, 1); pm_rgb(cr, col_dim); pm_text(cr, bx + 12, y, who); y += 18; }
	pm_font(cr, 12.5, 0);
	pm_rgb(cr, col_text);
	for (int k = 0; k < nl; k++, y += 18) pm_text(cr, bx + 12, y, lines[k]);
}

/* ---- 對話卡片 ---- */

typedef struct { Rect r; int id; } CB;
static CB cb[40];
static int ncb, hover_cb = -1;

static void cb_add(Rect r, int id) { if (ncb < (int)LEN(cb)) cb[ncb++] = (CB){ r, id }; }
static int cb_at(int x, int y)
{
	for (int i = ncb - 1; i >= 0; i--) if (in_rect(cb[i].r, x, y)) return cb[i].id;
	return -1;
}
static int cb_hover(int id)
{
	for (int i = 0; i < ncb; i++) if (cb[i].id == id) return i == hover_cb;
	return 0;
}

/* 多行輸入框 */
static void draw_mfield(cairo_t *cr, Rect r, const char *text, const char *hint, int focus)
{
	pm_rrect(cr, r.x, r.y, r.w, r.h, 7, 7);
	pm_rgb(cr, pm_dark ? 0x1c1c1e : 0xffffff);
	cairo_fill_preserve(cr);
	pm_rgb(cr, focus ? T->sel : col_line);
	cairo_set_line_width(cr, focus ? 2 : 1);
	cairo_stroke(cr);
	pm_font(cr, 13, 0);
	double lh = 19, maxw = r.w - 20;
	if (!text[0]) { pm_rgb(cr, col_dim); pm_text(cr, r.x + 10, r.y + 16, hint); }
	/* 自動換行：先切成一行一行（最多 200 行），只顯示最後放得下的 */
	static char rows[200][512];
	int nr = 0;
	const char *p = text;
	while (nr < 200) {
		size_t l = 0, last_fit = 0;
		char tmp[512];
		while (p[l] && p[l] != '\n' && l < 500) {
			size_t cl = 1;
			while (((unsigned char)p[l + cl] & 0xc0) == 0x80) cl++;
			memcpy(tmp, p, l + cl);
			tmp[l + cl] = 0;
			if (pm_textw(cr, tmp) > maxw && last_fit) break;
			l += cl;
			last_fit = l;
		}
		memcpy(rows[nr], p, l);
		rows[nr][l] = 0;
		nr++;
		p += l;
		if (*p == '\n') p++;
		else if (!*p) break;
	}
	int fit = (int)((r.h - 12) / lh), first = nr > fit ? nr - fit : 0;
	pm_rgb(cr, col_text);
	double y = r.y + 16;
	for (int i = first; i < nr && text[0]; i++, y += lh) pm_text(cr, r.x + 10, y, rows[i]);
	if (focus) {
		double cx = r.x + 10 + (text[0] ? pm_textw(cr, rows[nr - 1]) : 0) + 1, cy = r.y + 16 + (nr - 1 - first) * lh;
		if (!text[0]) cy = r.y + 16;
		pm_rgb(cr, T->sel);
		cairo_rectangle(cr, cx, cy - 8, 1.5, 16);
		cairo_fill(cr);
	}
}

static void card_title(cairo_t *cr, const char *t, const char *sub)
{
	Rect c = card_r;
	pm_font(cr, 15, 1);
	pm_rgb(cr, col_text);
	pm_text(cr, c.x + 24, c.y + 32, t);
	if (sub) {
		char e[1000];
		pm_font(cr, 12.5, 0);
		pm_ellipsize(cr, sub, c.w - 48, e, sizeof e);
		pm_rgb(cr, col_dim);
		pm_text(cr, c.x + 24, c.y + 56, e);
	}
}

/* 卡片右下角的按鈕（由右往左排） */
static void card_buttons(cairo_t *cr, const char *const *labels, const int *ids, int n)
{
	Rect c = card_r;
	double x = c.x + c.w - 24;
	pm_font(cr, 13, 0);
	for (int i = 0; i < n; i++) {
		double w = MAX(84, pm_textw(cr, labels[i]) + 30);
		x -= w;
		Rect r = { (int)x, c.y + c.h - 50, (int)w, 32 };
		cb_add(r, ids[i]);
		button(cr, r, labels[i], i == 0, cb_hover(ids[i]));
		x -= 10;
	}
}

enum { C_OK = 1, C_CANCEL, C_NO, C_SMALL, C_MID, C_BIG, C_FIELD, C_PAD, C_CLEAR, C_IMAGE, C_ADD, C_FMT, C_POS0 = 20, C_SIZE_M = 30, C_SIZE_P, C_START_M, C_START_P, C_FROM_M, C_FROM_P,
       C_UP = 100, C_DOWN = 200, C_DEL = 300 };

/* 卡片裡的一個選項按鈕（選到的是強調色）；id < 0 只量寬度 */
static double chip(cairo_t *cr, double x, double y, const char *label, int on, int id)
{
	pm_font(cr, 12.5, 0);
	double w = MAX(48, pm_textw(cr, label) + 24);
	if (id < 0) return x + w + 6;
	Rect r = { (int)x, (int)y, (int)w, 28 };
	cb_add(r, id);
	pm_rrect(cr, r.x, r.y, r.w, r.h, 6, 6);
	pm_rgba(cr, on ? T->sel : col_text, on ? 0.2 : cb_hover(id) ? 0.12 : 0.06);
	cairo_fill(cr);
	pm_rgb(cr, on ? T->sel : col_text);
	pm_text(cr, r.x + (r.w - pm_textw(cr, label)) / 2, r.y + 14, label);
	return x + w + 6;
}

enum { C_FONT0 = 720, C_BOLD = 730 };

/* 編輯內容的字型：自動（只有改字時有）、黑體、明體、楷體，再加粗體。measure：只量寬度（從卡片左邊算） */
static double font_row(cairo_t *cr, double y, int line, int measure)
{
	static const char *fn[] = { NULL, N_("黑體"), N_("明體"), N_("楷體") };
	double x = measure ? 0 : card_r.x;
	x += 24;
	pm_font(cr, 12.5, 0);
	pm_rgb(cr, col_dim);
	pm_text(cr, x, y + 14, _("字型"));
	x += pm_textw(cr, _("字型")) + 12;
	int sel = line ? line_font : add_font;
	for (int i = line ? PF_AUTO : PF_SANS; i <= PF_KAI; i++) {
		char lab[128];
		if (i == PF_AUTO) snprintf(lab, sizeof lab, _("自動（%s）"), _(fn[line_auto >= PF_SANS && line_auto <= PF_KAI ? line_auto : PF_SANS]));
		else snprintf(lab, sizeof lab, "%s", _(fn[i]));
		x = chip(cr, x, y, lab, sel == i, measure ? -1 : C_FONT0 + i);
	}
	x += 8;
	return chip(cr, x, y, _("粗體"), line ? line_bold : add_bold, measure ? -1 : C_BOLD) + 18;
}

static void draw_note_card(cairo_t *cr)
{
	int text = note_mode == TEXT_NEW || note_mode == TEXT_EDIT || note_mode == PLAIN_NEW, line = note_mode == LINE_EDIT;
	double cw = line || note_mode == PLAIN_NEW ? MAX(500, MIN(W - 40, font_row(cr, 0, line, 1))) : 500;
	card(cr, cw, line ? 260 : note_mode == PLAIN_NEW ? 340 : text ? 300 : 270);
	ncb = 0;
	card_title(cr, line ? _("編輯文字") : note_mode == PLAIN_NEW ? _("加入文字") : text ? _("文字") : _("便利貼"),
	           line ? _("改好按 Enter（字型選「自動」會用最接近原本的）") : _("Enter 換行，Ctrl+Enter 完成"));
	Rect f = { card_r.x + 24, card_r.y + 72, card_r.w - 48, line ? 80 : 120 };
	cb_add(f, C_FIELD);
	draw_mfield(cr, f, note_s, line ? _("這一行的字（清空就是刪掉）") : text ? _("要寫在頁面上的字") : _("備註的內容"), field == F_NOTE);
	if (text) {
		double x = card_r.x + 24, y = card_r.y + 204;
		pm_font(cr, 12.5, 0);
		pm_rgb(cr, col_dim);
		pm_text(cr, x, y + 14, _("大小"));
		x += pm_textw(cr, _("大小")) + 12;
		static const char *sn[] = { N_("{字}小"), N_("{字}中"), N_("{字}大") };
		for (int i = 0; i < 3; i++) {
			Rect r = { (int)x, (int)y, 48, 28 };
			cb_add(r, C_SMALL + i);
			pm_rrect(cr, r.x, r.y, r.w, r.h, 6, 6);
			pm_rgba(cr, text_size_i == i ? T->sel : col_text, text_size_i == i ? 0.2 : 0.06);
			cairo_fill(cr);
			pm_rgb(cr, text_size_i == i ? T->sel : col_text);
			pm_text(cr, r.x + (r.w - pm_textw(cr, _(sn[i]))) / 2, r.y + 14, _(sn[i]));
			x += 54;
		}
	}
	if (line) font_row(cr, card_r.y + 164, 1, 0);
	else if (note_mode == PLAIN_NEW) font_row(cr, card_r.y + 244, 0, 0);
	const char *l[] = { _("完成"), _("取消") };
	int ids[] = { C_OK, C_CANCEL };
	card_buttons(cr, l, ids, 2);
}

static void draw_ask_card(cairo_t *cr)
{
	if (show_ask < 0 || show_ask >= ndocs) { show_ask = -1; return; }
	card(cr, 470, 170);
	ncb = 0;
	char t[PATH_MAX + 100];
	snprintf(t, sizeof t, _("要儲存對「%s」的修改嗎？"), base_of(docs[show_ask]->path));
	char e[PATH_MAX + 100];
	pm_font(cr, 15, 1);
	pm_ellipsize(cr, t, card_r.w - 48, e, sizeof e);
	card_title(cr, e, _("不儲存的話，這次的修改會不見"));
	const char *l[] = { _("儲存"), _("不要儲存"), _("取消") };
	int ids[] = { C_OK, C_NO, C_CANCEL };
	card_buttons(cr, l, ids, 3);
}

static void draw_owner_card(cairo_t *cr)
{
	card(cr, 460, 200);
	ncb = 0;
	card_title(cr, _("這份文件有修改限制"), _("作者設定了權限，輸入擁有者密碼才能修改"));
	Rect f = { card_r.x + 24, card_r.y + 80, card_r.w - 48, 34 };
	cb_add(f, C_FIELD);
	draw_field(cr, f, owner_s, _("擁有者密碼"), field == F_OWNER, 1);
	const char *l[] = { _("解除"), _("取消") };
	int ids[] = { C_OK, C_CANCEL };
	card_buttons(cr, l, ids, 2);
}

static void draw_merge_card(cairo_t *cr)
{
	int rows = MAX(1, nmerge);
	card(cr, 560, 130 + rows * 34 + 60);
	ncb = 0;
	card_title(cr, _("合併檔案"), _("照順序合併成一份新的 PDF（原本的檔案不會改）"));
	double y = card_r.y + 76;
	pm_font(cr, 13, 0);
	if (!nmerge) { pm_rgb(cr, col_dim); pm_text(cr, card_r.x + 24, y + 14, _("按「加入檔案…」選擇要合併的 PDF")); }
	for (int i = 0; i < nmerge; i++, y += 34) {
		char e[PATH_MAX];
		char lab[PATH_MAX + 16];
		snprintf(lab, sizeof lab, "%d. %s", i + 1, base_of(merge_files[i]));
		pm_font(cr, 13, 0);
		pm_ellipsize(cr, lab, card_r.w - 48 - 110, e, sizeof e);
		pm_rgb(cr, col_text);
		pm_text(cr, card_r.x + 24, y + 14, e);
		const char *sym[3] = { "↑", "↓", "×" };
		int ids[3] = { C_UP + i, C_DOWN + i, C_DEL + i };
		for (int k = 0; k < 3; k++) {
			Rect r = { card_r.x + card_r.w - 24 - (3 - k) * 34, (int)y, 30, 28 };
			cb_add(r, ids[k]);
			int off = (k == 0 && i == 0) || (k == 1 && i == nmerge - 1);
			if (cb_hover(ids[k]) && !off) { pm_rrect(cr, r.x, r.y, r.w, r.h, 6, 6); pm_rgba(cr, col_text, 0.08); cairo_fill(cr); }
			pm_rgba(cr, col_text, off ? 0.25 : 0.8);
			pm_text(cr, r.x + (r.w - pm_textw(cr, sym[k])) / 2, r.y + 14, sym[k]);
		}
	}
	Rect add = { card_r.x + 24, card_r.y + card_r.h - 50, 120, 32 };
	cb_add(add, C_ADD);
	button(cr, add, _("加入檔案…"), 0, cb_hover(C_ADD));
	const char *l[] = { _("合併"), _("取消") };
	int ids[] = { C_OK, C_CANCEL };
	card_buttons(cr, l, ids, 2);
}

static void stepper(cairo_t *cr, double x, double y, int value, int idm, int idp)
{
	Rect r = { (int)x, (int)y, 120, 30 };
	pm_rrect(cr, r.x, r.y, r.w, r.h, 7, 7);
	pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.06);
	cairo_fill(cr);
	cb_add((Rect){ r.x, r.y, 36, r.h }, idm);
	cb_add((Rect){ r.x + r.w - 36, r.y, 36, r.h }, idp);
	char n[16];
	snprintf(n, sizeof n, "%d", value);
	pm_font(cr, 13, 0);
	pm_rgb(cr, col_text);
	pm_text(cr, r.x + 12, r.y + 15, "−");
	pm_text(cr, r.x + (r.w - pm_textw(cr, n)) / 2, r.y + 15, n);
	pm_text(cr, r.x + r.w - 22, r.y + 15, "+");
}

static void draw_number_card(cairo_t *cr)
{
	Doc *d = D;
	card(cr, 500, 446);
	ncb = 0;
	card_title(cr, _("加上頁碼"), NULL);
	double x = card_r.x + 24, lx = x + 130, y = card_r.y + 66;
	pm_font(cr, 13, 0);
	/* 格式 */
	pm_rgb(cr, col_dim);
	pm_text(cr, x, y + 15, _("格式"));
	char ex[128];
	snprintf(ex, sizeof ex, "%s", num_fmt_str(num_fmt));
	char shown[160] = "";
	{
		size_t k = 0;
		for (const char *s = ex; *s && k + 8 < sizeof shown; s++) {
			if (s[0] == '{' && (s[1] == 'n' || s[1] == 'N') && s[2] == '}') { k += (size_t)snprintf(shown + k, sizeof shown - k, "%d", s[1] == 'n' ? num_start : num_start + (d ? d->npages - num_from : 0)); s += 2; }
			else shown[k++] = *s;
		}
		shown[k] = 0;
	}
	Rect fr = { (int)lx, (int)y, 260, 30 };
	cb_add(fr, C_FMT);
	pm_rrect(cr, fr.x, fr.y, fr.w, fr.h, 7, 7);
	pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, cb_hover(C_FMT) ? 0.12 : 0.06);
	cairo_fill(cr);
	pm_rgb(cr, col_text);
	pm_text(cr, fr.x + 12, fr.y + 15, shown);
	pm_rgb(cr, col_dim);
	pm_text(cr, fr.x + fr.w - 22, fr.y + 15, "›");
	y += 48;
	/* 位置：一張小紙，六個點 */
	pm_rgb(cr, col_dim);
	pm_text(cr, x, y + 15, _("{頁碼}位置"));
	Rect pg = { (int)lx, (int)y, 96, 124 };
	pm_rgb(cr, 0xffffff);
	cairo_rectangle(cr, pg.x, pg.y, pg.w, pg.h);
	cairo_fill(cr);
	pm_rgba(cr, 0x000000, 0.25);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, pg.x + 0.5, pg.y + 0.5, pg.w - 1, pg.h - 1);
	cairo_stroke(cr);
	for (int p = 0; p < 6; p++) {
		double px = pg.x + (p % 3 == 0 ? pg.w / 2.0 : p % 3 == 1 ? 16 : pg.w - 16), py = p < 3 ? pg.y + pg.h - 14 : pg.y + 14;
		Rect r = { (int)px - 12, (int)py - 10, 24, 20 };
		cb_add(r, C_POS0 + p);
		pm_rrect(cr, r.x, r.y, r.w, r.h, 4, 4);
		pm_rgba(cr, num_pos == p ? T->sel : col_text, num_pos == p ? 1 : cb_hover(C_POS0 + p) ? 0.25 : 0.1);
		cairo_fill(cr);
	}
	y += 140;
	const char *labs[3] = { _("字的大小"), _("第一個號碼"), _("從第幾頁開始") };
	int vals[3] = { num_size, num_start, num_from };
	for (int k = 0; k < 3; k++, y += 40) {
		pm_font(cr, 13, 0);
		pm_rgb(cr, col_dim);
		pm_text(cr, x, y + 15, labs[k]);
		stepper(cr, lx, y, vals[k], C_SIZE_M + 2 * k, C_SIZE_P + 2 * k);
	}
	const char *l[] = { _("加上頁碼"), _("取消") };
	int ids[] = { C_OK, C_CANCEL };
	card_buttons(cr, l, ids, 2);
}

static Rect pad_r;

static void draw_sigpad_card(cairo_t *cr)
{
	card(cr, 560, 330);
	ncb = 0;
	card_title(cr, _("新增簽名"), _("用滑鼠或觸控筆在框裡簽名，也可以用簽名的照片"));
	pad_r = (Rect){ card_r.x + 24, card_r.y + 72, card_r.w - 48, 180 };
	cb_add(pad_r, C_PAD);
	pm_rrect(cr, pad_r.x, pad_r.y, pad_r.w, pad_r.h, 8, 8);
	pm_rgb(cr, 0xffffff);
	cairo_fill_preserve(cr);
	pm_rgb(cr, col_line);
	cairo_set_line_width(cr, 1);
	cairo_stroke(cr);
	pm_rgba(cr, 0x000000, 0.25);
	cairo_rectangle(cr, pad_r.x + 30, pad_r.y + pad_r.h - 40, pad_r.w - 60, 1);
	cairo_fill(cr);
	if (!npad) {
		pm_font(cr, 12.5, 0);
		pm_rgb(cr, 0xb0b0b5);
		pm_text(cr, pad_r.x + 34, pad_r.y + pad_r.h - 54, _("在這裡簽名"));
	}
	cairo_save(cr);
	cairo_rectangle(cr, pad_r.x, pad_r.y, pad_r.w, pad_r.h);
	cairo_clip(cr);
	pm_rgb(cr, palette[tool_col[T_SIGN]]);
	cairo_set_line_width(cr, 2.4);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	for (int k = 0; k < npad; k++) {
		for (int i = 0; i < pad_n[k]; i++) {
			if (!i) cairo_move_to(cr, pad_st[k][0], pad_st[k][1]);
			else cairo_line_to(cr, pad_st[k][2 * i], pad_st[k][2 * i + 1]);
		}
		if (pad_n[k] == 1) cairo_rel_line_to(cr, 0.5, 0);
		cairo_stroke(cr);
	}
	cairo_restore(cr);
	Rect clr = { card_r.x + 24, card_r.y + card_r.h - 50, 84, 32 }, img = { card_r.x + 116, card_r.y + card_r.h - 50, 110, 32 };
	cb_add(clr, C_CLEAR);
	cb_add(img, C_IMAGE);
	button(cr, clr, _("清除"), 0, cb_hover(C_CLEAR));
	button(cr, img, _("從圖片…"), 0, cb_hover(C_IMAGE));
	const char *l[] = { _("儲存"), _("取消") };
	int ids[] = { C_OK, C_CANCEL };
	card_buttons(cr, l, ids, 2);
}

static void pad_clear(void)
{
	for (int k = 0; k < npad; k++) free(pad_st[k]);
	memset(pad_st, 0, sizeof pad_st);
	memset(pad_n, 0, sizeof pad_n);
	memset(pad_cap, 0, sizeof pad_cap);
	npad = 0;
}

static void pad_add(double x, double y)
{
	if (!npad) return;
	int k = npad - 1;
	if (pad_n[k] == pad_cap[k]) {
		int c = pad_cap[k] ? pad_cap[k] * 2 : 128;
		double *n = realloc(pad_st[k], (size_t)c * 2 * sizeof *n);
		if (!n) return;
		pad_st[k] = n;
		pad_cap[k] = c;
	}
	pad_st[k][2 * pad_n[k]] = x;
	pad_st[k][2 * pad_n[k] + 1] = y;
	pad_n[k]++;
}

/* ------------------------------------------------------------------ */
/* 數位簽章：數位識別碼、簽署、簽章內容                                   */
/* ------------------------------------------------------------------ */

static void set_panel(int p);
static void start_saveas(Doc *d, int close, int quit);

static char id_files[16][PATH_MAX];
static int nids, id_sel;
static PdfSigner *cert_signer;           /* 簽署中的數位識別碼（簽完或取消就釋放） */
static char cert_field[256];             /* 要簽的空白簽章欄位（空字串 = 新增） */
static int cert_page, cert_hand = 1, idcard_return;
static double cert_rect[4];              /* 簽章外觀的位置（看起來的座標） */
static PdfCardCert *cards;               /* 讀卡機上的憑證（按「讀取讀卡機」才讀）；在清單裡排在 .p12 後面 */
static int ncards, cards_scanned, cert_ts;   /* cert_ts：加上時間戳記 */
static char cards_err[32];

static int by_path(const void *a, const void *b) { return strcmp(a, b); }

static void ids_load(void)
{
	char dir[PATH_MAX];
	data_dir("digital-ids", dir, sizeof dir);
	nids = 0;
	DIR *dd = opendir(dir);
	struct dirent *e;
	while (dd && (e = readdir(dd)) && nids < (int)LEN(id_files)) {
		size_t l = strlen(e->d_name);
		if (l < 5 || (strcasecmp(e->d_name + l - 4, ".p12") && strcasecmp(e->d_name + l - 4, ".pfx"))) continue;
		snprintf(id_files[nids++], PATH_MAX, "%s/%s", dir, e->d_name);
	}
	if (dd) closedir(dd);
	qsort(id_files, (size_t)nids, PATH_MAX, by_path);
	if (id_sel >= nids) id_sel = 0;
}

static void id_label(const char *path, char *out, size_t n)
{
	snprintf(out, n, "%s", base_of(path));
	char *dot = strrchr(out, '.');
	if (dot) *dot = 0;
}

static void cert_cancel(void)
{
	pdf_signer_free(cert_signer);
	cert_signer = NULL;
	if (tool == T_CERT) tool = T_SELECT;
}

/* 憑證加進使用者的信任清單（~/.local/share/pomelo/trusted-certs），再重新驗證所有分頁 */
static void trust_pem(const char *pem, int announce)
{
	char dir[PATH_MAX], path[PATH_MAX + 32];
	data_dir("trusted-certs", dir, sizeof dir);
	mkdirs(dir);
	unsigned long long h = 1469598103934665603ULL;
	for (const char *c = pem; *c; c++) { h ^= (unsigned char)*c; h *= 1099511628211ULL; }
	snprintf(path, sizeof path, "%s/%016llx.pem", dir, h);
	if (access(path, F_OK)) {
		int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (fd >= 0) {
			size_t n = strlen(pem);
			if (write(fd, pem, n) != (ssize_t)n) { close(fd); unlink(path); say(_("無法寫入信任清單")); return; }
			close(fd);
		}
	}
	for (int i = 0; i < ndocs; i++) doc_sigs(docs[i]);
	if (announce) say(_("已加入信任清單"));
	dirty = 1;
}

static void cert_start(const char *fieldname)
{
	Doc *d = D;
	if (!d || !d->npages || d->pm->need_password || !may(d, NEED_SIGN)) return;
	cert_cancel();
	snprintf(cert_field, sizeof cert_field, "%s", fieldname ? fieldname : "");
	ids_load();
	cert_ts = pm_conf_int("pdf.timestamp", 0);
	snprintf(tsa_s, sizeof tsa_s, "%s", pm_conf_get("pdf.tsa_url", "http://timestamp.digicert.com"));
	memset(sigpw_s, 0, sizeof sigpw_s);
	show_idcard = 1;
	field = F_SIGPW;
	dirty = 1;
}

static void signopts_open(void)
{
	sigs_load();
	if (sig_sel < 0 && nsigs) sig_sel = 0;
	show_signopts = 1;
	field = F_REASON;
	dirty = 1;
}

static void draw(void);

/* 讀卡機：找出所有卡片上的簽章憑證（讀卡機慢，先把「正在讀取」畫出來） */
static void cards_scan(void)
{
	say(_("正在讀取讀卡機…"));
	draw();
	pdf_card_free(cards);
	cards = NULL;
	ncards = pdf_card_scan(pm_conf_get("pdf.pkcs11_module", NULL), 0, &cards, cards_err, sizeof cards_err);
	cards_scanned = 1;
	if (ncards) { id_sel = nids; toast_until = 0; }
	field = F_SIGPW;
	dirty = 1;
}

static const char *card_errmsg(const char *e)
{
	if (!strcmp(e, "pin")) return _("PIN 碼不對");
	if (!strcmp(e, "pin-low")) return _("PIN 碼不對，再錯一次卡片就會鎖住");
	if (!strcmp(e, "pin-locked")) return _("PIN 碼已經鎖住了，請向發卡單位解鎖");
	if (!strcmp(e, "pin-len")) return _("PIN 碼的長度不對");
	if (!strcmp(e, "pin-expired")) return _("PIN 碼過期了，要先更改");
	if (!strcmp(e, "nocard")) return _("沒有偵測到卡片：請確認讀卡機已接上、卡片已插入");
	if (!strcmp(e, "nomodule")) return _("找不到讀卡機的程式。自然人憑證要先安裝內政部憑證管理中心的 HiCOS 元件，其他卡片安裝 opensc");
	if (!strcmp(e, "nocert")) return _("卡片上沒有可以簽署的憑證");
	if (!strncmp(e, "tsa:", 4)) {
		if (!strcmp(e, "tsa:https")) return _("時間戳記伺服器的網址要用 http://");
		if (!strcmp(e, "tsa:url")) return _("時間戳記伺服器的網址不對");
		if (!strcmp(e, "tsa:refused")) return _("時間戳記伺服器拒絕了這個請求");
		if (!strcmp(e, "tsa:bad")) return _("時間戳記伺服器的回覆不正確");
		return _("連不上時間戳記伺服器（可以取消「加上時間戳記」再簽一次）");
	}
	if (!strncmp(e, "card-error", 10)) return _("卡片簽署失敗");
	return NULL;
}

static void idcard_ok(void)
{
	if (!nids && !ncards) { say(_("先建立或匯入一個數位識別碼")); return; }
	char err[300];
	PdfSigner *sg;
	if (id_sel >= nids && id_sel < nids + ncards) {
		PdfCardCert *c = &cards[id_sel - nids];
		say(_("正在讀取卡片…"));
		draw();
		sg = pdf_signer_card(c, sigpw_s, err, sizeof err);
		memset(sigpw_s, 0, sizeof sigpw_s);
		if (!sg) {
			const char *m = card_errmsg(err);
			say(m ? m : _("讀不到卡片上的憑證"));
			field = F_SIGPW;
			return;
		}
		toast_until = 0;
	} else {
		if (!pdf_is_p12(id_files[id_sel])) { say(_("不是數位識別碼（.p12／.pfx）檔案")); return; }
		sg = pdf_signer_load(id_files[id_sel], sigpw_s, err, sizeof err);
		memset(sigpw_s, 0, sizeof sigpw_s);
		if (!sg) { say(strstr(err, "密碼") ? _("密碼不對") : _("讀不到這個數位識別碼")); field = F_SIGPW; return; }
		/* 自己的數位識別碼：憑證加進信任清單，自己簽的就看得到「身分已確認」 */
		char *pem = pdf_signer_cert_pem(sg);
		if (pem) { trust_pem(pem, 0); free(pem); }
	}
	cert_signer = sg;
	show_idcard = 0;
	field = F_NONE;
	Doc *d = D;
	if (cert_field[0] && d) {
		for (int i = 0; i < d->ndsig; i++) if (!strcmp(d->dsig[i].field, cert_field)) cert_page = d->dsig[i].page;
		signopts_open();
	} else {
		tool = T_CERT;
		hand_tool = 0;
		if (panel != P_SIGN) set_panel(P_SIGN), tool = T_CERT;
		say(_("在頁面上拖曳出簽名的位置，或點一下空白的簽章欄位"));
	}
}

static int prepare_doc(Doc *d, int need);

static void cert_sign_now(void)
{
	Doc *d = D;
	show_signopts = 0;
	field = F_NONE;
	if (!d || !cert_signer) { cert_cancel(); return; }
	if (prepare_doc(d, NEED_SIGN)) { cert_cancel(); return; }
	PdfSignOpts o = { .page = cert_page, .field = cert_field[0] ? cert_field : NULL, .reason = reason_s, .location = location_s,
	                  .lbl_signer = _("數位簽署者："), .lbl_date = _("日期："), .lbl_reason = _("原因："), .lbl_location = _("地點：") };
	memcpy(o.rect, cert_rect, sizeof o.rect);
	if (cert_hand && sig_sel >= 0 && sig_sel < nsigs) {
		Sig *s = &sigs[sig_sel];
		o.aspect = s->aspect;
		if (s->image) o.image = s->img;
		else {
			o.ink = (const double *const *)s->st;
			o.nink = s->ns;
			o.nstrokes = s->nst;
			rgb_of(palette[tool_col[T_SIGN]], o.ink_rgb);
		}
	}
	if (cert_ts && tsa_s[0]) {
		o.tsa_url = tsa_s;
		say(_("正在取得時間戳記…"));
		draw();
	}
	pm_conf_set_int("pdf.timestamp", cert_ts);
	if (tsa_s[0] && strcmp(tsa_s, pm_conf_get("pdf.tsa_url", "http://timestamp.digicert.com"))) pm_conf_set("pdf.tsa_url", tsa_s);
	char err[300] = "";
	size_t len;
	unsigned char *b = pdf_sign(d->pm, cert_signer, &o, &len, err, sizeof err);
	cert_cancel();
	if (!b) { const char *m = card_errmsg(err); say(m ? m : err); return; }
	unsigned char *t = calloc((size_t)d->npages + 1, 1);
	if (t && cert_page >= 0 && cert_page < d->npages) t[cert_page] = 1;
	int r = doc_commit(d, b, len, map_identity(d->npages, t), d->npages);
	free(t);
	if (r) return;
	/* 簽好就存檔：簽章只對存下來的這個檔案有意義 */
	if (d->is_new || access(d->path, W_OK)) { start_saveas(d, 0, 0); say(_("簽好了，請選擇存檔的位置")); }
	else if (!doc_save(d, d->path)) say(_("已簽署並儲存"));
	if (!show_side || side_tab != 2) { show_side = 1; side_tab = 2; refit(d); }
}

static void newid_ok(void)
{
	char *nm = idname_s;
	while (*nm == ' ') nm++;
	if (!*nm) { say(_("請輸入名稱")); field = F_IDNAME; return; }
	if (strlen(idpw_s) < 6) { say(_("密碼至少要 6 個字元")); field = F_IDPW; return; }
	if (strcmp(idpw_s, idpw2_s)) { say(_("兩次輸入的密碼不一樣")); idpw2_s[0] = 0; field = F_IDPW2; return; }
	char dir[PATH_MAX], path[PATH_MAX + 300], safe[128];
	data_dir("digital-ids", dir, sizeof dir);
	mkdirs(dir);
	snprintf(safe, sizeof safe, "%s", nm);
	for (char *c = safe; *c; c++) if (*c == '/' || *c == '\\') *c = '_';
	for (int k = 1; k < 100; k++) {
		if (k == 1) snprintf(path, sizeof path, "%s/%s.p12", dir, safe);
		else snprintf(path, sizeof path, "%s/%s (%d).p12", dir, safe, k);
		if (access(path, F_OK)) break;
	}
	char err[300] = "";
	if (pdf_digital_id_create(path, nm, idmail_s, idorg_s, idpw_s, err, sizeof err)) { say(err); return; }
	ids_load();
	for (int i = 0; i < nids; i++) if (!strcmp(id_files[i], path)) id_sel = i;
	snprintf(sigpw_s, sizeof sigpw_s, "%s", idpw_s);
	memset(idpw_s, 0, sizeof idpw_s);
	memset(idpw2_s, 0, sizeof idpw2_s);
	show_newid = 0;
	show_idcard = 1;
	field = F_SIGPW;
	say(_("已建立數位識別碼"));
}

/* 匯入 .p12：複製到自己的資料夾（權限 0600） */
static void import_id(const char *src)
{
	if (!pdf_is_p12(src)) { say(_("不是數位識別碼（.p12／.pfx）檔案")); return; }
	FILE *f = fopen(src, "rb");
	if (!f) { say(strerror(errno)); return; }
	unsigned char *buf = NULL;
	size_t n = 0, cap = 0;
	for (;;) {
		if (n == cap) { cap = cap ? cap * 2 : 65536; unsigned char *nb = realloc(buf, cap); if (!nb) break; buf = nb; }
		size_t r = fread(buf + n, 1, cap - n, f);
		if (!r) break;
		n += r;
	}
	fclose(f);
	char dir[PATH_MAX], path[PATH_MAX + 300], stem[256];
	data_dir("digital-ids", dir, sizeof dir);
	mkdirs(dir);
	id_label(src, stem, sizeof stem);
	const char *ext = strrchr(src, '.');
	for (int k = 1; k < 100; k++) {
		if (k == 1) snprintf(path, sizeof path, "%s/%s%s", dir, stem, ext ? ext : ".p12");
		else snprintf(path, sizeof path, "%s/%s (%d)%s", dir, stem, k, ext ? ext : ".p12");
		if (access(path, F_OK)) break;
	}
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	int ok = fd >= 0 && buf && write(fd, buf, n) == (ssize_t)n;
	if (fd >= 0) close(fd);
	free(buf);
	if (!ok) { unlink(path); say(_("無法匯入數位識別碼")); return; }
	ids_load();
	for (int i = 0; i < nids; i++) if (!strcmp(id_files[i], path)) id_sel = i;
	say(_("已匯入，請輸入它的密碼"));
}

/* 檢視簽署時的版本：檔案的前 rev_len 個位元組，開成新的分頁 */
static void view_revision(Doc *d, PdfSigInfo *s)
{
	if (s->rev_len <= 0 || (size_t)s->rev_len > d->pm->len) return;
	unsigned char *b = malloc((size_t)s->rev_len);
	if (!b) return;
	memcpy(b, d->pm->data, (size_t)s->rev_len);
	char dir[PATH_MAX], stem[256], name[400], path[PATH_MAX];
	dir_of(d->path, dir, sizeof dir);
	id_label(d->path, stem, sizeof stem);
	snprintf(name, sizeof name, _("%s（簽署時的版本）"), stem);
	unique_path(dir, name, path, sizeof path);
	int i = doc_open_mem(b, (size_t)s->rev_len, path, d->pw[0] ? d->pw : NULL);
	if (i >= 0) { docs[i]->is_new = 0; docs[i]->saved = 0; set_title(); }
}

/* ---- 卡片 ---- */

enum { C_NEWID = 40, C_IMPORT, C_HAND, C_HANDNEXT, C_VIEWREV, C_TRUST, C_SIGNFIELD, C_CARDS, C_P11MOD, C_TS, C_ID0 = 400, C_F0 = 500 };

static void radio(cairo_t *cr, double x, double y, int on)
{
	cairo_new_path(cr);
	cairo_arc(cr, x + 7, y, 7, 0, 2 * M_PI);
	pm_rgb(cr, on ? T->sel : col_line);
	cairo_set_line_width(cr, on ? 5 : 1.5);
	cairo_stroke(cr);
}

static void draw_idcard(cairo_t *cr)
{
	int rows = MAX(1, nids + ncards) + (cards_scanned && !ncards ? 1 : 0);
	PdfCardCert *sc = id_sel >= nids && id_sel < nids + ncards ? &cards[id_sel - nids] : NULL;
	int warn = sc && (sc->pin_final || sc->pin_locked);
	card(cr, 560, 196 + rows * 32 + 60 + (warn ? 26 : 0));
	ncb = 0;
	card_title(cr, _("用數位識別碼簽署"), _("選一個數位識別碼（或讀卡機上的憑證），輸入它的密碼"));
	double x = card_r.x + 24, y = card_r.y + 80;
	pm_font(cr, 13, 0);
	if (!nids && !ncards) { pm_rgb(cr, col_dim); pm_text(cr, x, y + 14, _("還沒有數位識別碼：可以建立一個，或匯入 .p12／.pfx 檔")); y += 32; }
	for (int i = nids; i < nids + ncards; i++) {
		/* 讀卡機上的憑證：名稱、卡片、到期日 */
		PdfCardCert *c = &cards[i - nids];
		double yy = y + (i - nids + nids) * 32;
		Rect r = { (int)x - 6, (int)yy, card_r.w - 36, 28 };
		cb_add(r, C_ID0 + i);
		if (cb_hover(C_ID0 + i)) { pm_rrect(cr, r.x, r.y, r.w, r.h, 6, 6); pm_rgba(cr, col_text, 0.06); cairo_fill(cr); }
		radio(cr, x, yy + 14, i == id_sel);
		char lab[400], e[600];
		snprintf(lab, sizeof lab, "%s", c->subject[0] ? c->subject : c->token);
		pm_font(cr, 13, 0);
		pm_ellipsize(cr, lab, card_r.w * 0.45, e, sizeof e);
		pm_rgb(cr, col_text);
		pm_text(cr, x + 24, yy + 14, e);
		double tw = pm_textw(cr, e);
		snprintf(lab, sizeof lab, _("讀卡機・%s・到期 %s"), c->issuer[0] ? c->issuer : c->token, c->valid_to);
		pm_font(cr, 11.5, 0);
		pm_rgb(cr, col_dim);
		pm_ellipsize(cr, lab, card_r.w - 100 - tw, e, sizeof e);
		pm_text(cr, x + 24 + tw + 12, yy + 14, e);
	}
	if (cards_scanned && !ncards) {
		const char *m = card_errmsg(cards_err);
		char e[600];
		pm_font(cr, 11.5, 0);
		pm_rgb(cr, col_dim);
		pm_ellipsize(cr, m ? m : _("卡片上沒有可以簽署的憑證"), card_r.w - 48, e, sizeof e);
		pm_text(cr, x, y + nids * 32 + 14, e);
	}
	for (int i = 0; i < nids; i++, y += 32) {
		Rect r = { (int)x - 6, (int)y, card_r.w - 36, 28 };
		cb_add(r, C_ID0 + i);
		if (cb_hover(C_ID0 + i)) { pm_rrect(cr, r.x, r.y, r.w, r.h, 6, 6); pm_rgba(cr, col_text, 0.06); cairo_fill(cr); }
		radio(cr, x, y + 14, i == id_sel);
		char lab[300], e[600];
		id_label(id_files[i], lab, sizeof lab);
		pm_font(cr, 13, 0);
		pm_ellipsize(cr, lab, card_r.w - 90, e, sizeof e);
		pm_rgb(cr, col_text);
		pm_text(cr, x + 24, y + 14, e);
	}
	y += ncards * 32 + (cards_scanned && !ncards ? 32 : 0);
	y += 6;
	pm_font(cr, 13, 0);
	const char *lc = _("讀取讀卡機"), *lm = _("指定模組…");
	Rect a = { (int)x, (int)y, 120, 30 }, b = { (int)x + 128, (int)y, 100, 30 }, c = { (int)x + 236, (int)y, (int)pm_textw(cr, lc) + 28, 30 };
	Rect m = { c.x + c.w + 8, (int)y, (int)pm_textw(cr, lm) + 28, 30 };
	cb_add(a, C_NEWID);
	cb_add(b, C_IMPORT);
	cb_add(c, C_CARDS);
	button(cr, a, _("建立新的…"), 0, cb_hover(C_NEWID));
	button(cr, b, _("匯入…"), 0, cb_hover(C_IMPORT));
	button(cr, c, lc, 0, cb_hover(C_CARDS));
	if (cards_scanned && !strcmp(cards_err, "nomodule") && m.x + m.w < card_r.x + card_r.w - 16) { cb_add(m, C_P11MOD); button(cr, m, lm, 0, cb_hover(C_P11MOD)); }
	y += 46;
	pm_font(cr, 13, 0);
	pm_rgb(cr, col_dim);
	const char *pl = sc ? _("PIN 碼") : _("密碼");
	pm_text(cr, x, y + 15, pl);
	int lw = (int)MAX(56, pm_textw(cr, pl) + 14);
	Rect f = { (int)x + lw, (int)y, card_r.w - 48 - lw, 32 };
	cb_add(f, C_FIELD);
	draw_field(cr, f, sigpw_s, sc ? (sc->pinpad ? _("請在讀卡機上輸入 PIN 碼") : _("卡片的 PIN 碼")) : _("數位識別碼的密碼"), field == F_SIGPW, 1);
	if (warn) {
		pm_font(cr, 11.5, 0);
		pm_rgb(cr, 0xd70015);
		pm_text(cr, x + lw, y + 46, sc->pin_locked ? _("PIN 碼已經鎖住了，請向發卡單位解鎖") : _("再輸錯一次 PIN 碼，卡片就會鎖住"));
	}
	const char *l[] = { _("下一步"), _("取消") };
	int ids[] = { C_OK, C_CANCEL };
	card_buttons(cr, l, ids, 2);
}

static void draw_newid(cairo_t *cr)
{
	card(cr, 520, 400);
	ncb = 0;
	card_title(cr, _("建立數位識別碼"), _("自己建立的識別碼可以證明文件簽署後沒被改過，但別人無法確認是不是本人"));
	const char *labs[5] = { _("名稱"), _("電子郵件"), _("組織（可以不填）"), _("密碼"), _("確認密碼") };
	char *bufs[5] = { idname_s, idmail_s, idorg_s, idpw_s, idpw2_s };
	int fs[5] = { F_IDNAME, F_IDMAIL, F_IDORG, F_IDPW, F_IDPW2 };
	double x = card_r.x + 24, y = card_r.y + 76;
	pm_font(cr, 13, 0);
	double lw = 0;
	for (int i = 0; i < 5; i++) lw = MAX(lw, pm_textw(cr, labs[i]));
	for (int i = 0; i < 5; i++, y += 44) {
		pm_font(cr, 13, 0);
		pm_rgb(cr, col_dim);
		pm_text(cr, x, y + 16, labs[i]);
		Rect f = { (int)(x + lw + 14), (int)y, (int)(card_r.w - 48 - lw - 14), 32 };
		cb_add(f, C_F0 + fs[i]);
		draw_field(cr, f, bufs[i], NULL, field == fs[i], i >= 3);
	}
	const char *l[] = { _("建立"), _("取消") };
	int ids[] = { C_OK, C_CANCEL };
	card_buttons(cr, l, ids, 2);
}

static void draw_signopts(cairo_t *cr)
{
	card(cr, 520, 330 + 34 + (cert_ts ? 60 : 0));
	ncb = 0;
	char sub[400];
	snprintf(sub, sizeof sub, _("簽署人：%s"), pdf_signer_name(cert_signer));
	card_title(cr, _("簽署"), sub);
	const char *labs[2] = { _("原因"), _("地點") };
	char *bufs[2] = { reason_s, location_s };
	int fs[2] = { F_REASON, F_LOCATION };
	const char *hints[2] = { _("例如：同意合約內容（可以不填）"), _("例如：臺北（可以不填）") };
	double x = card_r.x + 24, y = card_r.y + 76;
	pm_font(cr, 13, 0);
	double lw = MAX(pm_textw(cr, labs[0]), pm_textw(cr, labs[1]));
	for (int i = 0; i < 2; i++, y += 44) {
		pm_font(cr, 13, 0);
		pm_rgb(cr, col_dim);
		pm_text(cr, x, y + 16, labs[i]);
		Rect f = { (int)(x + lw + 14), (int)y, (int)(card_r.w - 48 - lw - 14), 32 };
		cb_add(f, C_F0 + fs[i]);
		draw_field(cr, f, bufs[i], hints[i], field == fs[i], 0);
	}
	/* 外觀加上手寫簽名 */
	if (nsigs > 0) {
		Rect r = { (int)x, (int)y + 2, 260, 28 };
		cb_add(r, C_HAND);
		pm_rrect(cr, x, y + 9, 14, 14, 3, 3);
		if (cert_hand) { pm_rgb(cr, T->sel); cairo_fill(cr); pm_rgb(cr, 0xffffff); cairo_set_line_width(cr, 2); cairo_move_to(cr, x + 3, y + 16); cairo_line_to(cr, x + 6, y + 19); cairo_line_to(cr, x + 11, y + 12); cairo_stroke(cr); }
		else { pm_rgb(cr, col_line); cairo_set_line_width(cr, 1.5); cairo_stroke(cr); }
		pm_font(cr, 13, 0);
		pm_rgb(cr, col_text);
		pm_text(cr, x + 22, y + 16, _("外觀加上手寫簽名"));
		if (cert_hand && sig_sel >= 0 && sig_sel < nsigs) {
			Rect pv = { (int)(card_r.x + card_r.w - 24 - 120), (int)y, 120, 34 };
			cb_add(pv, C_HANDNEXT);
			pm_rrect(cr, pv.x, pv.y, pv.w, pv.h, 6, 6);
			pm_rgb(cr, 0xffffff);
			cairo_fill_preserve(cr);
			pm_rgba(cr, 0x000000, cb_hover(C_HANDNEXT) ? 0.4 : 0.15);
			cairo_set_line_width(cr, 1);
			cairo_stroke(cr);
			sig_preview(cr, &sigs[sig_sel], pv.x + 6, pv.y + 3, pv.w - 12, pv.h - 6, 1);
		}
		y += 40;
	}
	/* 時間戳記：向時間戳記伺服器證明簽署的時間 */
	{
		Rect r = { (int)x, (int)y + 2, 300, 28 };
		cb_add(r, C_TS);
		pm_rrect(cr, x, y + 9, 14, 14, 3, 3);
		if (cert_ts) { pm_rgb(cr, T->sel); cairo_fill(cr); pm_rgb(cr, 0xffffff); cairo_set_line_width(cr, 2); cairo_move_to(cr, x + 3, y + 16); cairo_line_to(cr, x + 6, y + 19); cairo_line_to(cr, x + 11, y + 12); cairo_stroke(cr); }
		else { pm_rgb(cr, col_line); cairo_set_line_width(cr, 1.5); cairo_stroke(cr); }
		pm_font(cr, 13, 0);
		pm_rgb(cr, col_text);
		pm_text(cr, x + 22, y + 16, _("加上時間戳記"));
		y += 34;
		if (cert_ts) {
			Rect f = { (int)(x + 22), (int)y, (int)(card_r.w - 48 - 22), 32 };
			cb_add(f, C_F0 + F_TSA);
			draw_field(cr, f, tsa_s, _("時間戳記伺服器的網址（http://…）"), field == F_TSA, 0);
			y += 38;
			pm_font(cr, 11.5, 0);
			pm_rgb(cr, col_dim);
			pm_text(cr, x + 22, y + 6, _("只會送出簽章的雜湊值，不會送出文件內容；需要網路。"));
			y += 22;
		}
	}
	pm_font(cr, 11.5, 0);
	pm_rgb(cr, col_dim);
	pm_text(cr, x, y + 14, _("簽好會馬上存檔。之後再加註解，簽章仍然有效。"));
	const char *l[] = { _("簽署並儲存"), _("取消") };
	int ids[] = { C_OK, C_CANCEL };
	card_buttons(cr, l, ids, 2);
}

static void draw_sigprop(cairo_t *cr, Doc *d)
{
	if (show_sigprop < 0 || show_sigprop >= d->ndsig) { show_sigprop = -1; return; }
	PdfSigInfo *s = &d->dsig[show_sigprop];
	int lv = sig_level(s);
	char b1[400], b2[400], t[64], line[1200];
	struct { const char *k; char v[900]; } rows[14];
	int n = 0;
#define ROW(label, ...) do { rows[n].k = (label); snprintf(rows[n].v, sizeof rows[n].v, __VA_ARGS__); if (rows[n].v[0] && n < 13) n++; } while (0)
	ROW(_("{簽章}欄位"), "%s", s->field);
	if (s->status != PS_EMPTY) {
		ROW(_("完整性"), "%s", sig_integrity(s, b1, sizeof b1));
		ROW(_("身分"), "%s", sig_identity(s, b2, sizeof b2));
		sig_time(s, t, sizeof t);
		ROW(_("簽署時間"), "%s%s", t, s->timestamp && s->ts_ok ? _("（有時間戳記）") : "");
		if (s->timestamp) {
			if (s->ts_ok) {
				char tt[64];
				struct tm tm;
				localtime_r(&s->ts_time, &tm);
				strftime(tt, sizeof tt, "%Y-%m-%d %H:%M:%S", &tm);
				ROW(_("時間戳記"), s->ts_trusted ? _("%s，由 %s 證明") : _("%s，由 %s 證明（不在信任清單裡）"), tt, s->tsa[0] ? s->tsa : "?");
			} else ROW(_("時間戳記"), "%s", _("不正確（可能被改過，或不是蓋在這個簽章上）"));
		}
		ROW(_("原因"), "%s", s->reason);
		ROW(_("地點"), "%s", s->location);
		ROW(_("聯絡方式"), "%s", s->contact);
		if (s->org[0]) ROW(_("憑證"), _("發給 %s（%s），由 %s 發出"), s->signer, s->org, s->issuer);
		else ROW(_("憑證"), _("發給 %s，由 %s 發出"), s->signer, s->issuer);
		ROW(_("有效期間"), "%s ～ %s", s->valid_from, s->valid_to);
		if (s->docmdp) ROW(_("類型"), "%s", _("認證簽章（作者限制了之後可以做的修改）"));
		ROW(_("格式"), "%s", s->subfilter);
	} else ROW(_("完整性"), "%s", sig_integrity(s, b1, sizeof b1));
#undef ROW
	card(cr, 600, 70 + n * 26 + 76);
	ncb = 0;
	snprintf(line, sizeof line, "%s", s->status == PS_EMPTY ? _("空白簽章欄位") : s->signer);
	card_title(cr, line, NULL);
	sig_icon(cr, card_r.x + card_r.w - 36, card_r.y + 30, 10, lv);
	double y = card_r.y + 70, lw = 0;
	pm_font(cr, 12.5, 0);
	for (int i = 0; i < n; i++) lw = MAX(lw, pm_textw(cr, rows[i].k));
	lw = MIN(lw + 18, 150);
	for (int i = 0; i < n; i++, y += 26) {
		pm_font(cr, 12.5, 0);
		pm_rgb(cr, col_dim);
		pm_text(cr, card_r.x + 24, y, rows[i].k);
		char e[1200];
		pm_ellipsize(cr, rows[i].v, card_r.w - 48 - lw, e, sizeof e);
		pm_rgb(cr, (i == 1 || i == 2) && lv != SG_EMPTY ? (i == 1 ? (s->status == PS_OK && s->later < 2 ? col_text : sig_color(lv)) : (s->trusted ? col_text : sig_color(SG_WARN))) : col_text);
		pm_text(cr, card_r.x + 24 + lw, y, e);
	}
	const char *l[4];
	int ids[4], k = 0;
	l[k] = _("{按鈕}關閉"); ids[k++] = C_OK;
	if (s->status == PS_EMPTY) { l[k] = _("簽署這個欄位"); ids[k++] = C_SIGNFIELD; }
	if (s->status == PS_OK && !s->covers_all && s->rev_len > 0) { l[k] = _("檢視簽署時的版本"); ids[k++] = C_VIEWREV; }
	if (s->status == PS_OK && !s->trusted && s->cert_pem && s->trust_code != 10 && s->trust_code != 9) { l[k] = _("信任這個憑證"); ids[k++] = C_TRUST; }
	card_buttons(cr, l, ids, k);
}

/* ---- 移除浮水印 ---- */

#define WM_ROWS 12
enum { C_WM0 = 600 };
static void draw(void);
static PdfWm *wms;
static int nwm;
static unsigned char wm_sel[WM_ROWS];

static void wm_open(Doc *d)
{
	free(wms);
	wms = NULL;
	nwm = 0;
	if (d->npages > 200) { say(_("正在找浮水印…")); draw(); }
	int n = pdf_wm_scan(d->pm, &wms);
	if (n <= 0) { free(wms); wms = NULL; say(_("沒有找到浮水印")); return; }
	/* 預設勾選的排前面（其他照原本的順序） */
	for (int i = 1; i < n; i++)
		for (int k = i; k > 0 && wms[k].def && !wms[k - 1].def; k--) { PdfWm t = wms[k]; wms[k] = wms[k - 1]; wms[k - 1] = t; }
	nwm = MIN(n, WM_ROWS);
	for (int i = 0; i < nwm; i++) wm_sel[i] = (unsigned char)wms[i].def;
	show_wm = 1;
	field = F_NONE;
}

static void wm_run(void)
{
	Doc *d = D;
	int any = 0;
	for (int i = 0; i < nwm; i++) any |= wm_sel[i];
	if (!any) { say(_("沒有勾選任何項目")); return; }
	show_wm = 0;
	if (!d) return;
	PdfEdit *e = edit_begin(d, NEED_MODIFY);
	if (!e) return;
	unsigned char *touched = calloc((size_t)d->npages + 1, 1);
	char err[300] = "";
	int had = doc_signed(d);
	int n = touched ? pdf_wm_remove(e, wms, nwm, wm_sel, touched, err, sizeof err) : 0;
	if (n <= 0) { pdf_edit_free(e); free(touched); say(_(err)); return; }
	if (!edit_commit_content(d, e, touched)) {
		char m[200];
		snprintf(m, sizeof m, _("已移除 %d 處"), n);
		say(had ? _("已修改內容：數位簽章會顯示簽署後有修改") : m);
	}
	free(touched);
	free(wms);
	wms = NULL;
	nwm = 0;
}

static void checkbox(cairo_t *cr, double x, double y, int on)
{
	cairo_new_path(cr);
	pm_rrect(cr, x, y - 7, 14, 14, 3, 3);
	if (on) {
		pm_rgb(cr, T->sel);
		cairo_fill(cr);
		pm_rgb(cr, 0xffffff);
		cairo_set_line_width(cr, 2);
		cairo_move_to(cr, x + 3, y); cairo_line_to(cr, x + 6, y + 3); cairo_line_to(cr, x + 11, y - 4);
		cairo_stroke(cr);
	} else {
		pm_rgb(cr, col_line);
		cairo_set_line_width(cr, 1.5);
		cairo_stroke(cr);
	}
}

static void draw_wm_card(cairo_t *cr)
{
	card(cr, 560, 150 + nwm * 36);
	ncb = 0;
	card_title(cr, _("移除浮水印"), _("勾選要移除的東西（預設勾選的是看起來確定是浮水印的）"));
	static const char *kinds[] = { N_("浮水印"), N_("背景"), N_("頁首頁尾"), N_("浮水印註解"), N_("浮水印圖層"), N_("文字"), N_("圖片"), N_("圖案") };
	double y = card_r.y + 74;
	for (int i = 0; i < nwm; i++, y += 36) {
		Rect r = { card_r.x + 14, (int)y, card_r.w - 28, 32 };
		cb_add(r, C_WM0 + i);
		if (cb_hover(C_WM0 + i)) { pm_rrect(cr, r.x, r.y, r.w, r.h, 6, 6); pm_rgba(cr, col_text, 0.06); cairo_fill(cr); }
		checkbox(cr, r.x + 10, r.y + 16, wm_sel[i]);
		char pages[64];
		if (wms[i].npages == 1) snprintf(pages, sizeof pages, _("第 %d 頁"), wms[i].first + 1);
		else snprintf(pages, sizeof pages, _("%d 頁"), wms[i].npages);
		pm_font(cr, 12, 0);
		double pw = pm_textw(cr, pages);
		pm_rgb(cr, col_dim);
		pm_text(cr, r.x + r.w - 10 - pw, r.y + 16, pages);
		const char *k = wms[i].kind >= 0 && wms[i].kind < (int)LEN(kinds) ? _(kinds[wms[i].kind]) : "";
		pm_font(cr, 13, 0);
		double kx = r.x + 34;
		pm_rgb(cr, col_text);
		pm_text(cr, kx, r.y + 16, k);
		if (wms[i].label[0]) {
			kx += pm_textw(cr, k) + 12;
			char e[800];
			pm_ellipsize(cr, wms[i].label, r.x + r.w - 24 - pw - kx, e, sizeof e);
			pm_rgb(cr, col_dim);
			pm_text(cr, kx, r.y + 16, e);
		}
	}
	const char *l[] = { _("移除"), _("取消") };
	int ids[] = { C_OK, C_CANCEL };
	card_buttons(cr, l, ids, 2);
}

static void draw(void)
{
	Paint pnt;
	cairo_t *cr = wl ? pmwl_begin(wl, &W, &H) : pm_paint_begin(&pnt, win, W, H);
	Doc *d = D;
	pm_rgb(cr, d && d->npages ? col_view : col_bg);
	cairo_paint(cr);
	ncb = 0;
	if (d && d->npages && panel == P_ORGANIZE) draw_organize(cr, d);
	else if (d && d->npages) {
		cairo_save(cr);
		cairo_rectangle(cr, view_x(), top_h(), view_w(), view_h());
		cairo_clip(cr);
		int lo = 0, hi = d->npages - 1;
		/* 只畫看得到的頁（二分找第一頁） */
		while (lo < hi) { int mid = (lo + hi) / 2; double pw, ph; page_px(d, mid, &pw, &ph); if (d->py[mid] + ph < d->sy) lo = mid + 1; else hi = mid; }
		for (int i = lo; i < d->npages; i++) {
			if (d->py[i] > d->sy + view_h()) break;
			draw_page(cr, d, i);
			draw_edit_overlay(cr, d, i);
		}
		draw_scrollbar(cr, d);
		draw_note_bubble(cr, d);
		draw_form_editor(cr, d);
		cairo_restore(cr);
		draw_side(cr);
	} else if (!d) draw_welcome(cr);
	if (!fullscreen) {
		draw_menubar(cr);
		if (ndocs > 1) draw_tabs(cr);
		draw_toolbar(cr);
		draw_bar2(cr);
		draw_banner(cr);
		if (show_open) {
			double y = bar2_y() + bar2_h() + banner_h();
			pm_rgb(cr, col_bar);
			cairo_rectangle(cr, 0, y, W, 40);
			cairo_fill(cr);
			pm_font(cr, 13, 0);
			pm_rgb(cr, col_text);
			const char *lab = bar_mode == BAR_SAVEAS ? _("另存新檔：") : bar_mode == BAR_INSERT ? _("插入檔案：") : bar_mode == BAR_MERGE ? _("加入檔案：") :
			                  bar_mode == BAR_SIGIMG ? _("簽名圖片：") : bar_mode == BAR_P12 ? _("數位識別碼：") : bar_mode == BAR_P11 ? _("卡片模組：") : _("開啟：");
			pm_text(cr, 14, y + 20, lab);
			int fx = (int)(14 + pm_textw(cr, lab) + 8);
			draw_field(cr, (Rect){ fx, (int)y + 5, W - fx - 14, 30 }, open_s,
			           bar_mode == BAR_SIGIMG ? _("PNG 或 JPEG 圖片的路徑，按 Tab 補完") : bar_mode == BAR_P12 ? _(".p12 或 .pfx 檔的路徑，按 Tab 補完") :
			           bar_mode == BAR_P11 ? _("讀卡機的 PKCS#11 模組（.so）路徑，按 Tab 補完") :
			           _("輸入檔案路徑，按 Tab 補完"), field == F_OPEN, 0);
		}
	}
	if (d && d->pm->need_password) draw_password(cr, d);
	else if (show_ask >= 0) draw_ask_card(cr);
	else if (show_newid) draw_newid(cr);
	else if (show_idcard) draw_idcard(cr);
	else if (d && show_signopts && cert_signer) draw_signopts(cr);
	else if (d && show_sigprop >= 0) draw_sigprop(cr, d);
	else if (d && show_owner) draw_owner_card(cr);
	else if (d && show_note) draw_note_card(cr);
	else if (d && show_wm) draw_wm_card(cr);
	else if (show_sigpad) draw_sigpad_card(cr);
	else if (d && show_number) draw_number_card(cr);
	else if (show_merge) draw_merge_card(cr);
	else if (d && show_props) draw_props(cr, d);
	else if (d && show_print) draw_print(cr, d);
	else if (show_link) draw_link(cr);
	if (toast_until > pm_now_ms()) {
		pm_font(cr, 13, 0);
		char b[500];
		pm_ellipsize(cr, toast, W - 80, b, sizeof b);
		double tw = pm_textw(cr, b);
		pm_rrect(cr, (W - tw) / 2 - 16, H - 60, tw + 32, 34, 17, 17);
		pm_rgba(cr, 0x000000, 0.75);
		cairo_fill(cr);
		pm_rgb(cr, 0xffffff);
		pm_text(cr, (W - tw) / 2, H - 43, b);
	}
	if (wl) {
		pmwl_end(wl, cr);
		pmwl_ime(wl, 1, show_side ? side_w + 40 : 40, 0, top_h());   /* 輸入法的選字列：頁碼、尋找這類輸入框在上面那一列 */
		return;
	}
	pm_paint_end(&pnt, cr, 0, 0);
	XFlush(dpy);
}

/* ------------------------------------------------------------------ */
/* 動作                                                                */
/* ------------------------------------------------------------------ */


static void set_title(void)
{
	char t[PATH_MAX + 64];
	Doc *d = D;
	if (d) snprintf(t, sizeof t, "%s%s — %s", doc_modified(d) ? "• " : "", base_of(d->path), _("PDF 閱讀器"));
	else snprintf(t, sizeof t, "%s", _("PDF 閱讀器"));
	if (!win) return;
	if (wl) { pmwl_set_title(wl, t); return; }
	XStoreName(dpy, win, t);
	XChangeProperty(dpy, win, a_netname, a_utf8, 8, PropModeReplace, (const unsigned char *)t, (int)strlen(t));
}

static void spawn(char *const argv[])
{
	pid_t pid = fork();
	if (pid == 0) {
		if (fork() == 0) {
			setsid();
			int nul = open("/dev/null", O_RDWR);
			if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
			execvp(argv[0], argv);
			_exit(127);
		}
		_exit(0);
	}
	if (pid > 0) waitpid(pid, NULL, 0);
}

static int run_out(char *const argv[], char *out, size_t n)
{
	int fds[2];
	if (pipe(fds)) return -1;
	pid_t pid = fork();
	if (pid == 0) {
		dup2(fds[1], 1);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
		close(fds[0]);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(fds[1]);
	size_t k = 0;
	ssize_t r;
	while (out && k + 1 < n && (r = read(fds[0], out + k, n - 1 - k)) > 0) k += (size_t)r;
	if (out) out[k] = 0;
	close(fds[0]);
	int st = 0;
	if (pid > 0) waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void open_print(void)
{
	Doc *d = D;
	if (!d || !d->npages) return;
	if (d->pm->crypt && !(d->perms & 4)) { say(_("這份文件的作者不允許列印")); return; }
	if (!pm_have("lp")) { say(_("沒有安裝列印系統（CUPS），無法列印")); return; }
	char out[4096] = "", def[256] = "";
	char *a1[] = { "lpstat", "-e", NULL }, *a2[] = { "lpstat", "-d", NULL };
	run_out(a1, out, sizeof out);
	run_out(a2, def, sizeof def);
	nprinters = 0;
	printer_sel = 0;
	for (char *l = strtok(out, "\n"); l && nprinters < 16; l = strtok(NULL, "\n")) {
		snprintf(printers[nprinters], sizeof printers[0], "%s", l);
		if (strstr(def, l)) printer_sel = nprinters;
		nprinters++;
	}
	print_copies = 1;
	print_mode = 0;
	range_s[0] = 0;
	show_print = 1;
	dirty = 1;
}

static void do_print(void)
{
	Doc *d = D;
	if (!d || !nprinters) { say(_("找不到印表機（請到系統設定加入印表機）")); return; }
	char copies[16], range[80];
	snprintf(copies, sizeof copies, "%d", print_copies);
	/* 改過還沒存：印記憶體裡的版本 */
	char tmp[PATH_MAX] = "";
	const char *file = d->path;
	if (doc_modified(d)) {
		const char *rt = getenv("XDG_RUNTIME_DIR");
		snprintf(tmp, sizeof tmp, "%s/pomelo-print-%d.pdf", rt && *rt ? rt : "/tmp", (int)getpid());
		char err[300];
		PdfData *v = d->hist[d->hpos].data;
		if (write_atomic(tmp, v->data, v->len, err, sizeof err)) { say(err); return; }
		chmod(tmp, 0600);
		file = tmp;
	}
	char *argv[12];
	int k = 0;
	argv[k++] = "lp";
	argv[k++] = "-d";
	argv[k++] = printers[printer_sel];
	argv[k++] = "-n";
	argv[k++] = copies;
	if (print_mode == 1) { snprintf(range, sizeof range, "%d", current_page(d) + 1); argv[k++] = "-P"; argv[k++] = range; }
	else if (print_mode == 2 && range_s[0]) {
		for (char *c = range_s; *c; c++) if (!strchr("0123456789,- ", *c)) { say(_("頁碼範圍只能有數字、逗號和減號")); if (tmp[0]) unlink(tmp); return; }
		snprintf(range, sizeof range, "%s", range_s);
		argv[k++] = "-P";
		argv[k++] = range;
	}
	argv[k++] = (char *)file;
	argv[k] = NULL;
	char out[512] = "";
	if (run_out(argv, out, sizeof out)) say(_("列印失敗（印表機沒有回應？）"));
	else say(_("已送到印表機"));
	if (tmp[0]) unlink(tmp);
	show_print = 0;
	field = F_NONE;
}

static void rotate_view(Doc *d, int dir)
{
	if (!d || !d->npages) return;
	int pg = current_page(d);
	d->rot = (d->rot + dir + 4) % 4;
	if (d->fit) d->zoom = fit_zoom(d, d->fit);
	layout(d);
	go_page(d, pg, -1);
	schedule();
}

static void zoom_by(Doc *d, double f)
{
	if (!d || !d->npages) return;
	static const double steps[] = { 0.1, 0.25, 0.33, 0.5, 0.66, 0.75, 1, 1.25, 1.5, 2, 3, 4, 6, 8, 12, 16, 24, 32, 64 };
	double z = d->zoom, nz = z;
	if (f > 1) { for (unsigned i = 0; i < LEN(steps); i++) if (steps[i] > z * 1.01) { nz = steps[i]; break; } }
	else for (int i = (int)LEN(steps) - 1; i >= 0; i--) if (steps[i] < z * 0.99) { nz = steps[i]; break; }
	d->fit = 0;
	set_zoom(d, nz, view_x() + view_w() / 2.0, top_h() + view_h() / 2.0);
	schedule();
}

/* ---- 面板、存檔、關閉前詢問 ---- */

static int merge_return, sigpad_return, ask_quit;

static void set_panel(int p)
{
	Doc *d = D;
	int was = panel;
	if (panel == p) p = P_NONE;
	panel = p;
	tool = p == P_EDIT ? T_EDITTEXT : T_SELECT;
	hl_pg = -1;
	if (p == P_SIGN) sigs_load();
	if (d && d->npages) {
		if (p == P_ORGANIZE) {
			if (!d->osel) d->osel = calloc((size_t)d->npages + 1, 1);
			d->ofocus = current_page(d);
			double x, y;
			d->org_sy = 0;
			org_cell(d, d->ofocus, &x, &y);
			if (y + OCH > H) d->org_sy = y - top_h() - view_h() / 3;
			org_clamp(d);
		} else if (was == P_ORGANIZE && d->ofocus >= 0 && d->ofocus < d->npages) go_page(d, d->ofocus, -1);
		if (d->fit) refit(d);
		clamp_scroll(d);
	}
	schedule();
	dirty = 1;
}

static cairo_surface_t *app_icon(int size);
static void bar_enter(void);

static void open_bar_mode(int mode)
{
	Doc *d = D;
	if (mode == BAR_OPEN || mode == BAR_SAVEAS) {
		/* 開啟、另存新檔：用常見的檔案對話窗（原本是在上面打路徑，很多人以為按了沒反應），
		 * 選好之後照原本路徑列按 Enter 的流程處理 */
		static const PmFileType types[] = { { "PDF (.pdf)", "pdf" } };
		char dir[PATH_MAX], name[256] = "", path[PATH_MAX];
		if (d) dir_of(d->path, dir, sizeof dir);
		else snprintf(dir, sizeof dir, "%s", getenv("HOME") ? getenv("HOME") : "/");
		if (mode == BAR_SAVEAS && d) snprintf(name, sizeof name, "%s", base_of(d->path));
		if (!pm_file_dialog(mode == BAR_OPEN ? _("開啟") : _("另存新檔"), "pomelo-pdf", app_icon, mode == BAR_SAVEAS,
		                    dir, name, types, LEN(types), NULL, path, sizeof path)) {
			saveas_close = saveas_quit = 0;
			dirty = 1;
			return;
		}
		bar_mode = mode;
		snprintf(open_s, sizeof open_s, "%s", path);
		snprintf(saveas_confirm, sizeof saveas_confirm, "%s", path);   /* 要不要取代，對話窗已經問過了 */
		bar_enter();
		dirty = 1;
		return;
	}
	bar_mode = mode;
	show_open = 1;
	field = F_OPEN;
	saveas_confirm[0] = 0;
	char dir[PATH_MAX];
	if (mode == BAR_SAVEAS && d) snprintf(open_s, sizeof open_s, "%s", d->path);
	else if (d) { dir_of(d->path, dir, sizeof dir); snprintf(open_s, sizeof open_s, "%s/", dir); }
	else if (mode != BAR_OPEN || !open_s[0]) snprintf(open_s, sizeof open_s, "%s/", getenv("HOME") ? getenv("HOME") : "");
	dirty = 1;
}

static void start_saveas(Doc *d, int close, int quit)
{
	if (!d) return;
	saveas_close = close;
	saveas_quit = quit;
	open_bar_mode(BAR_SAVEAS);
}

static void bar_close(void)
{
	show_open = 0;
	if (field == F_OPEN) field = F_NONE;
	if (merge_return) { show_merge = 1; merge_return = 0; }
	if (sigpad_return) { show_sigpad = 1; sigpad_return = 0; }
	if (idcard_return) { show_idcard = 1; idcard_return = 0; field = F_SIGPW; }
	saveas_close = saveas_quit = 0;
	dirty = 1;
}

static void quit_or_ask(void);

static void close_or_ask(int i)
{
	if (i < 0 || i >= ndocs) return;
	if (doc_modified(docs[i])) {
		cur = i;
		show_ask = i;
		ask_quit = 0;
		set_title();
		schedule();
		dirty = 1;
		return;
	}
	doc_close(i);
}

static void quit_or_ask(void)
{
	for (int i = 0; i < ndocs; i++)
		if (doc_modified(docs[i])) {
			cur = i;
			show_ask = i;
			ask_quit = 1;
			set_title();
			schedule();
			dirty = 1;
			return;
		}
	for (int i = 0; i < ndocs; i++) recent_put(docs[i]);
	recent_save();
	exit(0);
}

static void ask_answer(int a)
{
	int i = show_ask, q = ask_quit;
	show_ask = -1;
	if (a == C_CANCEL || i < 0 || i >= ndocs) return;
	Doc *d = docs[i];
	if (a == C_OK) {
		if (d->is_new || access(d->path, W_OK)) { start_saveas(d, 1, q); return; }
		if (doc_save(d, d->path)) { start_saveas(d, 1, q); return; }
	}
	/* 不要儲存：直接關（新文件的路徑不存在，doc_close 不會記到最近開過的檔案） */
	doc_close(i);
	if (q) quit_or_ask();
}

/* 改註解的內容（便利貼、文字方塊） */
static void edit_selected_annot(Doc *d)
{
	PdfAnnotInfo *a = asel(d);
	if (!a) return;
	if (!strcmp(a->subtype, "FreeText")) note_open(TEXT_EDIT, d->asel_p, 0, 0, d->asel_i, a->contents);
	else note_open(NOTE_EDIT, d->asel_p, 0, 0, d->asel_i, a->contents);
}

static void act(int a)
{
	Doc *d = D;
	int ok = d && d->npages && !d->pm->need_password;
	switch (a) {
	case A_OPEN: open_bar_mode(BAR_OPEN); break;
	case A_PRINT: open_print(); break;
	case A_PROPS: if (ok) show_props = 1; break;
	case A_SHOWFILES:
		if (d) { char dir[PATH_MAX]; dir_of(d->path, dir, sizeof dir);
			char *argv[] = { pm_have("pomelo-files") ? "pomelo-files" : "pomelo-open", dir, NULL }; spawn(argv); }
		break;
	case A_CLOSE: close_or_ask(cur); break;
	case A_QUIT: quit_or_ask(); break;
	case A_REALQUIT:
		for (int i = 0; i < ndocs; i++) recent_put(docs[i]);
		recent_save();
		exit(0);
	case A_SAVE:
		if (!ok) break;
		if (field == F_FORM) { form_close(1); d = D; }
		if (d->is_new || access(d->path, W_OK)) start_saveas(d, 0, 0);
		else doc_save(d, d->path);
		break;
	case A_SAVEAS: if (ok) start_saveas(d, 0, 0); break;
	case A_UNDO: if (ok && drag == DRAG_NONE) doc_undo(d); break;
	case A_REDO: if (ok && drag == DRAG_NONE) doc_redo(d); break;
	case A_DELANNOT: if (ok) delete_annot(d); break;
	case A_EDITANNOT: if (ok) edit_selected_annot(d); break;
	case A_P_COMMENT: if (ok) set_panel(P_COMMENT); break;
	case A_P_SIGN: if (ok) set_panel(P_SIGN); break;
	case A_P_ORGANIZE: if (ok) set_panel(P_ORGANIZE); break;
	case A_P_EDIT: if (ok) set_panel(P_EDIT); break;
	case A_WM: if (ok) wm_open(d); break;
	case A_PANELCLOSE: set_panel(P_NONE); break;
	case A_MERGE:
		nmerge = 0;
		if (d && d->npages) snprintf(merge_files[nmerge++], PATH_MAX, "%s", d->path);
		show_merge = 1;
		break;
	case A_NUMBER: if (ok) { show_number = 1; if (num_from > d->npages) num_from = 1; } break;
	case A_INSERTFILE: if (ok) open_bar_mode(BAR_INSERT); break;
	case A_INSERTBLANK: if (ok) { if (panel != P_ORGANIZE) d->ofocus = current_page(d); org_insert(d, org_insert_at(d), NULL); } break;
	case A_EXTRACT: if (ok) { if (panel != P_ORGANIZE) { free(d->osel); d->osel = NULL; d->ofocus = current_page(d); } org_extract(d); } break;
	case A_ROTPL: case A_ROTPR:
		if (!ok) break;
		if (panel != P_ORGANIZE) { free(d->osel); d->osel = NULL; d->ofocus = current_page(d); }
		org_rotate(d, a == A_ROTPL ? -90 : 90);
		break;
	case A_DELPAGES:
		if (!ok) break;
		if (panel != P_ORGANIZE) { free(d->osel); d->osel = NULL; d->ofocus = current_page(d); }
		org_delete(d);
		break;
	case A_ORG_ALL: if (ok && d->osel) memset(d->osel, 1, (size_t)d->npages); break;
	case A_NEWSIG: pad_clear(); show_sigpad = 1; break;
	case A_CERTSIGN: if (ok) cert_start(NULL); break;
	case A_SIGPANEL: if (ok && d->ndsig) { show_side = 1; side_tab = 2; refit(d); } break;
	case A_HL_SEL: if (ok) markup_selection(d, PA_HIGHLIGHT); break;
	case A_UL_SEL: if (ok) markup_selection(d, PA_UNDERLINE); break;
	case A_ST_SEL: if (ok) markup_selection(d, PA_STRIKEOUT); break;
	case A_COPY: copy_selection(); break;
	case A_SELALL:
		if (ok && panel == P_ORGANIZE) { act(A_ORG_ALL); break; }
		if (ok) {
			int pg = current_page(d);
			d->sel = 1;
			d->sa_p = d->sb_p = pg;
			d->sa_c = 0;
			d->sb_c = d->tstate[pg] == 2 ? d->text[pg].n : 0;
		}
		break;
	case A_FIND: if (panel == P_ORGANIZE) set_panel(P_NONE); field = F_FIND; break;
	case A_FINDNEXT: find_next(1); break;
	case A_FINDPREV: find_next(-1); break;
	case A_SIDE: show_side = !show_side; pm_conf_set_int("pdf.sidebar", show_side); refit(d); break;
	case A_THUMBS: show_side = 1; side_tab = 0; break;
	case A_OUTLINE: show_side = 1; side_tab = 1; break;
	case A_ZOOMIN: zoom_by(d, 1.25); break;
	case A_ZOOMOUT: zoom_by(d, 0.8); break;
	case A_ACTUAL: if (ok) { d->fit = 0; set_zoom(d, 1, view_x() + view_w() / 2.0, top_h()); } break;
	case A_FITW: if (ok) { d->fit = 1; set_zoom(d, fit_zoom(d, 1), view_x() + view_w() / 2.0, top_h()); } break;
	case A_FITP: if (ok) { int pg = current_page(d); d->fit = 2; d->zoom = fit_zoom(d, 2); layout(d); go_page(d, pg, -1); } break;
	case A_ROTR: rotate_view(d, 1); break;
	case A_ROTL: rotate_view(d, -1); break;
	case A_FIRST: if (d) go_page(d, 0, -1); break;
	case A_PREV: if (d) go_page(d, current_page(d) - 1, -1); break;
	case A_NEXT: if (d) go_page(d, current_page(d) + 1, -1); break;
	case A_LAST: if (d) go_page(d, d->npages - 1, -1); break;
	case A_GOTO: if (ok) { field = F_PAGE; page_s[0] = 0; } break;
	case A_HAND: hand_tool = !hand_tool; if (hand_tool) tool = T_SELECT; break;
	case A_FULL:
		fullscreen = !fullscreen;
		if (wl) pmwl_fullscreen(wl, fullscreen, -1);
		else {
			XEvent ev = { .xclient = { .type = ClientMessage, .window = win, .message_type = a_state, .format = 32 } };
			ev.xclient.data.l[0] = fullscreen ? 1 : 0;
			ev.xclient.data.l[1] = (long)a_fs;
			XSendEvent(dpy, pm_root, False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
		}
		break;
	default:
		if (a >= A_RECENT0 && a < A_RECENT0 + 8) {
			int k = a - A_RECENT0, n = 0;
			for (int i = 0; i < nrecent; i++) {
				if (access(recent[i].path, R_OK)) continue;
				if (n++ == k) { doc_open(recent[i].path, 1); break; }
			}
		} else if (a >= A_Z50 && a <= A_Z400 && ok) {
			static const double z[] = { 0.5, 0.75, 1, 1.25, 1.5, 2, 3, 4 };
			d->fit = 0;
			set_zoom(d, z[a - A_Z50], view_x() + view_w() / 2.0, top_h() + view_h() / 2.0);
		}
		break;
	}
	schedule();
	dirty = 1;
}

static void m_act(const Arg *a) { act(a->i); }

static const char *L(const char *name, const char *key, int check)
{
	static char pool[64][300];
	static int k;
	char *b = pool[k++ % 64];
	snprintf(b, sizeof pool[0], "%s%s%s%s", check == 1 ? "\001" : check == 2 ? "\002" : "", name, key ? "\t" : "", key ? key : "");
	return b;
}

static int menu_build(int which, MenuItem *m)
{
	int k = 0;
	Doc *d = D;
	int ok = d && d->npages && !d->pm->need_password;
#define ITEM(name, key, a, on) (m[k++] = (MenuItem){ L(name, key, 0), (on) ? m_act : pm_menu_off, { .i = (a) } })
#define CHECK(name, key, a, v) (m[k++] = (MenuItem){ L(name, key, (v) ? 1 : 2), m_act, { .i = (a) } })
#define SEP() (m[k++] = (MenuItem){ NULL, NULL, { 0 } })
	if (which == 0) {
		ITEM(N_("開啟…"), "Ctrl+O", A_OPEN, 1);
		int n = 0;
		for (int i = 0; i < nrecent && n < 5; i++) {
			if (access(recent[i].path, R_OK)) continue;
			if (!n) SEP();
			static char lab[5][PATH_MAX];
			snprintf(lab[n], sizeof lab[0], "%s", base_of(recent[i].path));
			m[k++] = (MenuItem){ lab[n], m_act, { .i = A_RECENT0 + n } };
			n++;
		}
		SEP();
		ITEM(N_("儲存"), "Ctrl+S", A_SAVE, ok && doc_modified(d));
		ITEM(N_("另存新檔…"), "Ctrl+Shift+S", A_SAVEAS, ok);
		SEP();
		ITEM(N_("列印…"), "Ctrl+P", A_PRINT, ok);
		ITEM(N_("文件內容…"), "Ctrl+D", A_PROPS, ok);
		ITEM(N_("在檔案管理員中顯示"), NULL, A_SHOWFILES, d != NULL);
		SEP();
		ITEM(N_("關閉分頁"), "Ctrl+W", A_CLOSE, d != NULL);
		ITEM(N_("結束"), "Ctrl+Q", A_QUIT, 1);
	} else if (which == 1) {
		ITEM(N_("復原"), "Ctrl+Z", A_UNDO, ok && d->hpos > 0);
		ITEM(N_("重做"), "Ctrl+Shift+Z", A_REDO, ok && d->hpos + 1 < d->nhist);
		SEP();
		ITEM(N_("拷貝"), "Ctrl+C", A_COPY, ok && d->sel);
		ITEM(N_("全選這一頁"), "Ctrl+A", A_SELALL, ok);
		ITEM(N_("刪除註解"), "Delete", A_DELANNOT, ok && asel(d));
		SEP();
		ITEM(N_("尋找…"), "Ctrl+F", A_FIND, ok);
		ITEM(N_("找下一個"), "F3", A_FINDNEXT, ok && find_s[0]);
		ITEM(N_("找上一個"), "Shift+F3", A_FINDPREV, ok && find_s[0]);
	} else if (which == 2) {
		CHECK(N_("側邊欄"), "F4", A_SIDE, show_side);
		CHECK(N_("頁面縮圖"), NULL, A_THUMBS, show_side && side_tab == 0);
		CHECK(N_("書籤"), NULL, A_OUTLINE, show_side && side_tab == 1);
		SEP();
		ITEM(N_("放大"), "Ctrl++", A_ZOOMIN, ok);
		ITEM(N_("縮小"), "Ctrl+-", A_ZOOMOUT, ok);
		CHECK(N_("實際大小"), "Ctrl+1", A_ACTUAL, ok && !d->fit && fabs(d->zoom - 1) < 1e-6);
		CHECK(N_("符合寬度"), "Ctrl+2", A_FITW, ok && d->fit == 1);
		CHECK(N_("符合頁面"), "Ctrl+0", A_FITP, ok && d->fit == 2);
		SEP();
		ITEM(N_("順時針旋轉"), "Ctrl+Shift++", A_ROTR, ok);
		ITEM(N_("逆時針旋轉"), "Ctrl+Shift+-", A_ROTL, ok);
		SEP();
		ITEM(N_("第一頁"), "Home", A_FIRST, ok);
		ITEM(N_("上一頁"), "PageUp", A_PREV, ok);
		ITEM(N_("下一頁"), "PageDown", A_NEXT, ok);
		ITEM(N_("最後一頁"), "End", A_LAST, ok);
		ITEM(N_("跳到第幾頁…"), "Ctrl+Shift+N", A_GOTO, ok);
		SEP();
		CHECK(N_("手形工具"), "H", A_HAND, hand_tool);
		CHECK(N_("全螢幕"), "F11", A_FULL, fullscreen);
	} else {
		CHECK(N_("註解"), NULL, A_P_COMMENT, panel == P_COMMENT);
		CHECK(N_("填寫與簽名"), NULL, A_P_SIGN, panel == P_SIGN);
		CHECK(N_("整理頁面"), NULL, A_P_ORGANIZE, panel == P_ORGANIZE);
		CHECK(N_("編輯內容"), NULL, A_P_EDIT, panel == P_EDIT);
		SEP();
		ITEM(N_("合併檔案…"), NULL, A_MERGE, 1);
		ITEM(N_("加上頁碼…"), NULL, A_NUMBER, ok);
		ITEM(N_("移除浮水印…"), NULL, A_WM, ok);
		ITEM(N_("插入檔案…"), NULL, A_INSERTFILE, ok);
		ITEM(N_("插入空白頁"), NULL, A_INSERTBLANK, ok);
		ITEM(panel == P_ORGANIZE ? N_("擷取選取的頁面") : N_("擷取這一頁"), NULL, A_EXTRACT, ok);
		SEP();
		ITEM(N_("用憑證簽署…"), NULL, A_CERTSIGN, ok);
		CHECK(N_("簽章面板"), NULL, A_SIGPANEL, ok && d->ndsig && show_side && side_tab == 2);
		SEP();
		ITEM(N_("螢光筆標示選取的文字"), NULL, A_HL_SEL, ok && d->sel);
		ITEM(N_("選取的文字加底線"), NULL, A_UL_SEL, ok && d->sel);
		ITEM(N_("選取的文字加刪除線"), NULL, A_ST_SEL, ok && d->sel);
	}
#undef ITEM
#undef CHECK
#undef SEP
	return k;
}

static void open_bar(int which)
{
	for (int guard = 0; guard < 20; guard++) {
		MenuItem m[40];
		int n = menu_build(which, m);
		int rx, ry;
		Window ch;
		PMWL_XLATE(wl, dpy, win, pm_root, menu_r[which].x, MENU_H, &rx, &ry, &ch);
		hover_menu = which;
		pm_popup_dir = 0;
		PMWL_POPUP(wl, m, n, rx, ry);
		hover_menu = -1;
		if (!pm_popup_dir) break;
		which = (which + pm_popup_dir + NMENU) % NMENU;
		draw();
	}
}

static void zoom_menu(int x, int y)
{
	Doc *d = D;
	if (!d || !d->npages) return;
	MenuItem m[16];
	int k = 0;
	static const char *labels[] = { "50%", "75%", "100%", "125%", "150%", "200%", "300%", "400%" };
	for (int i = 0; i < 8; i++) m[k++] = (MenuItem){ labels[i], m_act, { .i = A_Z50 + i } };
	m[k++] = (MenuItem){ NULL, NULL, { 0 } };
	m[k++] = (MenuItem){ L(N_("符合寬度"), "Ctrl+2", d->fit == 1 ? 1 : 2), m_act, { .i = A_FITW } };
	m[k++] = (MenuItem){ L(N_("符合頁面"), "Ctrl+0", d->fit == 2 ? 1 : 2), m_act, { .i = A_FITP } };
	m[k++] = (MenuItem){ L(N_("實際大小"), "Ctrl+1", 0), m_act, { .i = A_ACTUAL } };
	int rx, ry;
	Window ch;
	PMWL_XLATE(wl, dpy, win, pm_root, x, y, &rx, &ry, &ch);
	PMWL_POPUP(wl, m, k, rx, ry);
}

static void page_menu(int rx, int ry)
{
	Doc *d = D;
	MenuItem m[24];
	int k = 0;
	int ok = d && d->npages;
#define ITEM(name, key, a, on) (m[k++] = (MenuItem){ L(name, key, 0), (on) ? m_act : pm_menu_off, { .i = (a) } })
#define SEP() (m[k++] = (MenuItem){ NULL, NULL, { 0 } })
	if (ok && panel == P_ORGANIZE) {
		ITEM(N_("向左旋轉"), NULL, A_ROTPL, 1);
		ITEM(N_("向右旋轉"), NULL, A_ROTPR, 1);
		ITEM(N_("刪除"), "Delete", A_DELPAGES, org_selected_count(d) < d->npages);
		SEP();
		ITEM(N_("擷取…"), NULL, A_EXTRACT, 1);
		ITEM(N_("插入檔案…"), NULL, A_INSERTFILE, 1);
		ITEM(N_("插入空白頁"), NULL, A_INSERTBLANK, 1);
		SEP();
		ITEM(N_("全選"), "Ctrl+A", A_ORG_ALL, 1);
		PMWL_POPUP(wl, m, k, rx, ry);
		return;
	}
	PdfAnnotInfo *a = ok ? asel(d) : NULL;
	if (a) {
		if (!strcmp(a->subtype, "Text") || !strcmp(a->subtype, "FreeText")) ITEM(N_("編輯文字…"), NULL, A_EDITANNOT, 1);
		ITEM(N_("刪除註解"), "Delete", A_DELANNOT, 1);
		SEP();
	}
	if (ok && d->sel) {
		ITEM(N_("螢光筆標示"), NULL, A_HL_SEL, 1);
		ITEM(N_("加底線"), NULL, A_UL_SEL, 1);
		ITEM(N_("加刪除線"), NULL, A_ST_SEL, 1);
		SEP();
	}
	ITEM(N_("拷貝"), "Ctrl+C", A_COPY, ok && d->sel);
	ITEM(N_("全選這一頁"), "Ctrl+A", A_SELALL, ok);
	SEP();
	ITEM(N_("上一頁"), "PageUp", A_PREV, ok);
	ITEM(N_("下一頁"), "PageDown", A_NEXT, ok);
	ITEM(N_("順時針旋轉"), "Ctrl+Shift++", A_ROTR, ok);
	SEP();
	ITEM(N_("列印…"), "Ctrl+P", A_PRINT, ok);
	ITEM(N_("文件內容…"), "Ctrl+D", A_PROPS, ok);
#undef ITEM
#undef SEP
	PMWL_POPUP(wl, m, k, rx, ry);
}

/* ------------------------------------------------------------------ */
/* 路徑補完                                                            */
/* ------------------------------------------------------------------ */

static int wanted_file(const char *name)
{
	size_t l = strlen(name);
	if (bar_mode == BAR_SIGIMG)
		return (l > 4 && (!strcasecmp(name + l - 4, ".png") || !strcasecmp(name + l - 4, ".jpg"))) || (l > 5 && !strcasecmp(name + l - 5, ".jpeg"));
	if (bar_mode == BAR_P12) return l > 4 && (!strcasecmp(name + l - 4, ".p12") || !strcasecmp(name + l - 4, ".pfx"));
	if (bar_mode == BAR_P11) return strstr(name, ".so") != NULL;
	return l >= 4 && !strcasecmp(name + l - 4, ".pdf");
}

static void complete_path(void)
{
	char dir[PATH_MAX], pre[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", open_s);
	if (dir[0] == '~') { char t[PATH_MAX]; snprintf(t, sizeof t, "%s%s", getenv("HOME") ? getenv("HOME") : "", dir + 1); snprintf(dir, sizeof dir, "%s", t); }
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
		if (!d && !wanted_file(e->d_name)) continue;
		if (!n) { snprintf(common, sizeof common, "%s", e->d_name); isdir = d; }
		else { size_t k = 0; while (common[k] && common[k] == e->d_name[k]) k++; common[k] = 0; }
		n++;
	}
	closedir(dd);
	if (!n) return;
	snprintf(open_s, sizeof open_s, "%s%s%s", dir, common, n == 1 && isdir ? "/" : "");
	if (n > 1) { char m[64]; snprintf(m, sizeof m, _("有 %d 個符合"), n); say(m); }
}

/* ------------------------------------------------------------------ */
/* 鍵盤                                                                */
/* ------------------------------------------------------------------ */

static char *field_buf(int f, size_t *cap)
{
	switch (f) {
	case F_FIND: *cap = sizeof find_s; return find_s;
	case F_PAGE: *cap = sizeof page_s; return page_s;
	case F_OPEN: *cap = sizeof open_s; return open_s;
	case F_PASS: *cap = sizeof pass_s; return pass_s;
	case F_RANGE: *cap = sizeof range_s; return range_s;
	case F_NOTE: *cap = sizeof note_s; return note_s;
	case F_OWNER: *cap = sizeof owner_s; return owner_s;
	case F_SIGPW: *cap = sizeof sigpw_s; return sigpw_s;
	case F_IDNAME: *cap = sizeof idname_s; return idname_s;
	case F_IDMAIL: *cap = sizeof idmail_s; return idmail_s;
	case F_IDORG: *cap = sizeof idorg_s; return idorg_s;
	case F_IDPW: *cap = sizeof idpw_s; return idpw_s;
	case F_IDPW2: *cap = sizeof idpw2_s; return idpw2_s;
	case F_REASON: *cap = sizeof reason_s; return reason_s;
	case F_LOCATION: *cap = sizeof location_s; return location_s;
	case F_TSA: *cap = sizeof tsa_s; return tsa_s;
	case F_FORM: *cap = sizeof form_s; return form_s;
	}
	*cap = 0;
	return NULL;
}

static void bar_enter(void)
{
	Doc *d = D;
	char p[PATH_MAX];
	if (open_s[0] == '~') snprintf(p, sizeof p, "%s%s", getenv("HOME") ? getenv("HOME") : "", open_s + 1);
	else snprintf(p, sizeof p, "%s", open_s);
	struct stat st;
	if (!stat(p, &st) && S_ISDIR(st.st_mode)) { complete_path(); return; }
	switch (bar_mode) {
	case BAR_OPEN:
		if (doc_open(p, 1) >= 0) { show_open = 0; field = F_NONE; open_s[0] = 0; }
		break;
	case BAR_SAVEAS: {
		if (!d) { bar_close(); break; }
		size_t l = strlen(p);
		if (l < 4 || strcasecmp(p + l - 4, ".pdf")) { if (l + 5 < sizeof p) strcat(p, ".pdf"); }
		char dir[PATH_MAX];
		dir_of(p, dir, sizeof dir);
		if (access(dir, W_OK)) { say(_("不能寫入這個資料夾")); break; }
		if (!access(p, F_OK) && strcmp(p, d->path) && strcmp(saveas_confirm, p)) {
			snprintf(saveas_confirm, sizeof saveas_confirm, "%s", p);
			say(_("已經有這個檔案了，再按一次 Enter 取代它"));
			break;
		}
		int close = saveas_close, quit = saveas_quit;
		if (doc_save(d, p)) break;
		show_open = 0;
		field = F_NONE;
		saveas_close = saveas_quit = 0;
		if (close) {
			for (int i = 0; i < ndocs; i++) if (docs[i] == d) { doc_close(i); break; }
			if (quit) quit_or_ask();
		}
		break;
	}
	case BAR_INSERT:
		show_open = 0;
		field = F_NONE;
		if (d) org_insert_file(d, p);
		break;
	case BAR_MERGE:
		if (access(p, R_OK)) { say(_("找不到這個檔案")); break; }
		if (nmerge < (int)LEN(merge_files)) {
			if (!realpath(p, merge_files[nmerge])) snprintf(merge_files[nmerge], PATH_MAX, "%s", p);
			nmerge++;
		}
		bar_close();
		break;
	case BAR_P12:
		if (access(p, R_OK)) { say(_("找不到這個檔案")); break; }
		import_id(p);
		bar_close();
		break;
	case BAR_P11:
		if (access(p, R_OK)) { say(_("找不到這個檔案")); break; }
		pm_conf_set("pdf.pkcs11_module", p);
		bar_close();
		cards_scan();
		break;
	case BAR_SIGIMG:
		if (!sig_save_image(p)) {
			sigpad_return = 0;
			bar_close();
			show_sigpad = 0;
			if (panel != P_SIGN) set_panel(P_SIGN);
			tool = T_SIGN;
			say(_("已加入簽名，點頁面就能放上去"));
		}
		break;
	}
	dirty = 1;
}

static void card_action(int id);
static int card_field(int f);

static void field_enter(void)
{
	Doc *d = D;
	switch (field) {
	case F_FIND: find_next(1); break;
	case F_PAGE: if (d && page_s[0]) go_page(d, atoi(page_s) - 1, -1); field = F_NONE; break;
	case F_OPEN: bar_enter(); break;
	case F_PASS: try_password(); break;
	case F_RANGE: do_print(); break;
	case F_NOTE: note_done(); break;
	case F_OWNER: try_owner(); break;
	case F_FORM: form_close(1); break;
	default: if (card_field(field)) card_action(C_OK); break;
	}
}

/* 卡片的按鈕（滑鼠或 Enter／Esc） */
static void card_action(int id)
{
	if (show_ask >= 0) { ask_answer(id == C_OK ? C_OK : id == C_NO ? C_NO : C_CANCEL); return; }
	if (show_newid) {
		if (id == C_OK) newid_ok();
		else if (id == C_CANCEL) { show_newid = 0; memset(idpw_s, 0, sizeof idpw_s); memset(idpw2_s, 0, sizeof idpw2_s); show_idcard = 1; field = F_SIGPW; }
		else if (id >= C_F0 + F_IDNAME && id <= C_F0 + F_IDPW2) field = id - C_F0;
		return;
	}
	if (show_idcard) {
		if (id == C_OK) idcard_ok();
		else if (id == C_CANCEL) { show_idcard = 0; field = F_NONE; memset(sigpw_s, 0, sizeof sigpw_s); cert_cancel(); }
		else if (id >= C_ID0 && id < C_ID0 + nids + ncards) { id_sel = id - C_ID0; field = F_SIGPW; }
		else if (id == C_CARDS) cards_scan();
		else if (id == C_P11MOD) { show_idcard = 0; idcard_return = 1; open_bar_mode(BAR_P11); }
		else if (id == C_NEWID) { show_idcard = 0; show_newid = 1; idname_s[0] = idmail_s[0] = idorg_s[0] = 0; author_name(idname_s, sizeof idname_s); field = F_IDNAME; }
		else if (id == C_IMPORT) { show_idcard = 0; idcard_return = 1; open_bar_mode(BAR_P12); }
		else if (id == C_FIELD) field = F_SIGPW;
		return;
	}
	if (show_signopts && cert_signer) {
		if (id == C_OK) cert_sign_now();
		else if (id == C_CANCEL) { show_signopts = 0; field = F_NONE; cert_cancel(); }
		else if (id == C_HAND) cert_hand = !cert_hand;
		else if (id == C_HANDNEXT && nsigs) sig_sel = (sig_sel + 1) % nsigs;
		else if (id >= C_F0 + F_REASON && id <= C_F0 + F_TSA) field = id - C_F0;
		else if (id == C_TS) { cert_ts = !cert_ts; if (field == F_TSA && !cert_ts) field = F_REASON; }
		return;
	}
	if (show_sigprop >= 0) {
		Doc *d = D;
		int i = show_sigprop;
		if (!d || i >= d->ndsig) { show_sigprop = -1; return; }
		if (id == C_OK || id == C_CANCEL) show_sigprop = -1;
		else if (id == C_VIEWREV) { show_sigprop = -1; view_revision(d, &d->dsig[i]); }
		else if (id == C_TRUST && d->dsig[i].cert_pem) { char *pem = strdup(d->dsig[i].cert_pem); if (pem) { trust_pem(pem, 1); free(pem); } }
		else if (id == C_SIGNFIELD) { char f[256]; snprintf(f, sizeof f, "%s", d->dsig[i].field); show_sigprop = -1; cert_start(f); }
		return;
	}
	if (show_owner) {
		if (id == C_OK) try_owner();
		else if (id == C_CANCEL) { show_owner = 0; field = F_NONE; memset(owner_s, 0, sizeof owner_s); }
		else if (id == C_FIELD) field = F_OWNER;
		return;
	}
	if (show_wm) {
		if (id == C_OK) wm_run();
		else if (id == C_CANCEL) show_wm = 0;
		else if (id >= C_WM0 && id < C_WM0 + nwm) wm_sel[id - C_WM0] ^= 1;
		return;
	}
	if (show_note) {
		if (id == C_OK) note_done();
		else if (id == C_CANCEL) { show_note = 0; field = F_NONE; }
		else if (id >= C_SMALL && id <= C_BIG) text_size_i = id - C_SMALL;
		else if (id == C_FIELD) field = F_NOTE;
		else if (id >= C_FONT0 + PF_AUTO && id <= C_FONT0 + PF_KAI) {
			if (note_mode == LINE_EDIT) { line_font = id - C_FONT0; if (line_font == PF_AUTO) line_bold = line_auto_bold; }
			else add_font = id - C_FONT0;
		} else if (id == C_BOLD) { if (note_mode == LINE_EDIT) line_bold = !line_bold; else add_bold = !add_bold; }
		return;
	}
	if (show_sigpad) {
		if (id == C_OK) { if (!sig_save_pad()) { show_sigpad = 0; pad_clear(); if (panel != P_SIGN) set_panel(P_SIGN); tool = T_SIGN; say(_("已加入簽名，點頁面就能放上去")); } }
		else if (id == C_CANCEL) { show_sigpad = 0; pad_clear(); }
		else if (id == C_CLEAR) pad_clear();
		else if (id == C_IMAGE) { show_sigpad = 0; sigpad_return = 1; open_bar_mode(BAR_SIGIMG); }
		return;
	}
	if (show_number) {
		Doc *d = D;
		if (id == C_OK) number_run();
		else if (id == C_CANCEL) show_number = 0;
		else if (id == C_FMT) num_fmt = num_fmt_next(num_fmt);
		else if (id >= C_POS0 && id < C_POS0 + 6) num_pos = id - C_POS0;
		else if (id == C_SIZE_M) num_size = MAX(6, num_size - 1);
		else if (id == C_SIZE_P) num_size = MIN(48, num_size + 1);
		else if (id == C_START_M) num_start = MAX(0, num_start - 1);
		else if (id == C_START_P) num_start = MIN(99999, num_start + 1);
		else if (id == C_FROM_M) num_from = MAX(1, num_from - 1);
		else if (id == C_FROM_P) num_from = MIN(d ? d->npages : 1, num_from + 1);
		return;
	}
	if (show_merge) {
		if (id == C_OK) merge_run();
		else if (id == C_CANCEL) show_merge = 0;
		else if (id == C_ADD) {
			if (nmerge >= (int)LEN(merge_files)) { say(_("最多 16 個檔案")); return; }
			show_merge = 0;
			merge_return = 1;
			open_bar_mode(BAR_MERGE);
		} else if (id >= C_UP && id < C_UP + 16 && id - C_UP > 0) {
			int i = id - C_UP;
			char t[PATH_MAX];
			memcpy(t, merge_files[i], PATH_MAX); memcpy(merge_files[i], merge_files[i - 1], PATH_MAX); memcpy(merge_files[i - 1], t, PATH_MAX);
		} else if (id >= C_DOWN && id < C_DOWN + 16 && id - C_DOWN < nmerge - 1) {
			int i = id - C_DOWN;
			char t[PATH_MAX];
			memcpy(t, merge_files[i], PATH_MAX); memcpy(merge_files[i], merge_files[i + 1], PATH_MAX); memcpy(merge_files[i + 1], t, PATH_MAX);
		} else if (id >= C_DEL && id < C_DEL + 16 && id - C_DEL < nmerge) {
			int i = id - C_DEL;
			memmove(merge_files[i], merge_files[i + 1], (size_t)(nmerge - i - 1) * PATH_MAX);
			nmerge--;
		}
		return;
	}
}

static int new_card(void)
{
	return show_ask >= 0 || show_owner || show_note || show_wm || show_sigpad || show_number || show_merge || show_idcard || show_newid || (show_signopts && cert_signer) || show_sigprop >= 0;
}

/* 卡片裡的輸入框（Tab 換到下一個） */
static int card_field(int f) { return f == F_NOTE || f == F_OWNER || (f >= F_SIGPW && f <= F_TSA); }

static void keypress(XKeyEvent *e)
{
	char buf[64];
	KeySym ks;
	Status st;
	int len = pmwl_xkey(e, buf, sizeof buf - 1, &ks, NULL);   /* 原生 Wayland 轉出來的事件 */
	if (len < 0) len = xic ? Xutf8LookupString(xic, e, buf, sizeof buf - 1, &ks, &st) : XLookupString(e, buf, sizeof buf - 1, &ks, NULL);
	if (len < 0) len = 0;
	buf[len] = 0;
	int ctrl = e->state & ControlMask, shift = e->state & ShiftMask;
	Doc *d = D;
	/* 卡片 */
	if (show_props || show_link) {
		if (ks == XK_Escape || ks == XK_Return || ks == XK_KP_Enter) {
			if (show_link && (ks == XK_Return || ks == XK_KP_Enter)) { char *argv[] = { "pomelo-open", link_uri, NULL }; spawn(argv); }
			show_props = show_link = 0;
		}
		return;
	}
	if (show_print && field != F_RANGE) {
		if (ks == XK_Escape) show_print = 0;
		else if (ks == XK_Return || ks == XK_KP_Enter) do_print();
		return;
	}
	if (new_card() && !card_field(field)) {
		if (ks == XK_Escape) card_action(C_CANCEL);
		else if (ks == XK_Return || ks == XK_KP_Enter) card_action(C_OK);
		return;
	}
	if (field != F_NONE) {
		size_t cap;
		char *b = field_buf(field, &cap);
		if (ks == XK_Escape) {
			if (field == F_FORM) { form_close(0); return; }
			if (field == F_PASS) { doc_close(cur); return; }
			if (card_field(field)) { card_action(C_CANCEL); return; }
			if (field == F_OPEN) { bar_close(); return; }
			if (field == F_RANGE) { show_print = 0; }
			field = F_NONE;
			return;
		}
		if (ks == XK_Return || ks == XK_KP_Enter) {
			if (field == F_FIND && shift) find_next(-1);
			else if (field == F_NOTE && !ctrl && note_mode != LINE_EDIT) { size_t n = strlen(b); if (n + 2 < cap) { b[n] = '\n'; b[n + 1] = 0; } }
			else if (field == F_FORM && !ctrl && form_cur(D) && form_cur(D)->multiline) { size_t n = strlen(b); if (n + 2 < cap) { b[n] = '\n'; b[n + 1] = 0; } }
			else field_enter();
			return;
		}
		if (ks == XK_Tab && field == F_OPEN) { complete_path(); return; }
		if ((ks == XK_Tab || ks == XK_ISO_Left_Tab) && field == F_FORM) { form_next(shift || ks == XK_ISO_Left_Tab ? -1 : 1); return; }
		if ((ks == XK_Tab || ks == XK_ISO_Left_Tab) && card_field(field)) {
			/* 卡片裡換到下一個輸入框 */
			if (show_newid) field = field >= F_IDPW2 || field < F_IDNAME ? F_IDNAME : field + 1;
			else if (show_signopts) field = field == F_REASON ? F_LOCATION : field == F_LOCATION && cert_ts ? F_TSA : F_REASON;
			return;
		}
		if (ks == XK_BackSpace) {
			size_t n = strlen(b);
			if (ctrl) { b[0] = 0; return; }
			while (n > 0) { n--; if (((unsigned char)b[n] & 0xc0) != 0x80) break; }
			b[n] = 0;
			if (field == F_FIND && D) D->hit_query[0] = 0, D->nhits = 0, D->cur_hit = -1;
			return;
		}
		if (ctrl && ks == XK_v) return;
		if (ctrl && (ks == XK_f || ks == XK_F) && field == F_FIND) return;
		if (len > 0 && (unsigned char)buf[0] >= 32 && !ctrl) {
			if (field == F_PAGE && !(buf[0] >= '0' && buf[0] <= '9')) return;
			if (field == F_FORM && form_cur(D) && form_cur(D)->maxlen > 0) {   /* 欄位限制了字數 */
				int chars = 0;
				for (const char *c = b; *c; c++) chars += ((unsigned char)*c & 0xc0) != 0x80;
				if (chars >= form_cur(D)->maxlen) return;
			}
			size_t n = strlen(b);
			if (n + (size_t)len + 1 < cap) { memcpy(b + n, buf, (size_t)len + 1); }
			if (field == F_FIND && D) { D->hit_query[0] = 0; D->nhits = 0; D->cur_hit = -1; }
			return;
		}
		if (ks == XK_F3) { find_next(shift ? -1 : 1); return; }
		if (card_field(field) || field == F_OPEN) return;
		/* 其他（例如 Ctrl+鍵）照一般快捷鍵處理 */
		if (!ctrl && ks != XK_F3 && ks != XK_Page_Up && ks != XK_Page_Down) return;
	}
	if (ctrl) {
		switch (ks) {
		case XK_o: case XK_O: act(A_OPEN); return;
		case XK_s: case XK_S: act(shift ? A_SAVEAS : A_SAVE); return;
		case XK_z: case XK_Z: act(shift ? A_REDO : A_UNDO); return;
		case XK_y: case XK_Y: act(A_REDO); return;
		case XK_w: case XK_W: act(A_CLOSE); return;
		case XK_q: case XK_Q: act(A_QUIT); return;
		case XK_p: case XK_P: act(A_PRINT); return;
		case XK_d: case XK_D: act(A_PROPS); return;
		case XK_f: case XK_F: act(A_FIND); return;
		case XK_c: case XK_C: act(A_COPY); return;
		case XK_a: case XK_A: act(A_SELALL); return;
		case XK_l: case XK_L: act(A_FULL); return;
		case XK_n: case XK_N: if (shift) act(A_GOTO); return;
		case XK_g: case XK_G: act(A_GOTO); return;
		case XK_0: case XK_KP_0: act(A_FITP); return;
		case XK_1: case XK_KP_1: act(A_ACTUAL); return;
		case XK_2: case XK_KP_2: act(A_FITW); return;
		case XK_plus: case XK_equal: case XK_KP_Add: act(shift ? A_ROTR : A_ZOOMIN); return;
		case XK_minus: case XK_underscore: case XK_KP_Subtract: act(shift ? A_ROTL : A_ZOOMOUT); return;
		case XK_Tab: case XK_ISO_Left_Tab: if (ndocs > 1) { cur = (cur + (shift ? -1 : 1) + ndocs) % ndocs; set_title(); schedule(); } return;
		case XK_Page_Up: if (ndocs > 1) { cur = (cur - 1 + ndocs) % ndocs; set_title(); schedule(); } return;
		case XK_Page_Down: if (ndocs > 1) { cur = (cur + 1) % ndocs; set_title(); schedule(); } return;
		case XK_Home: act(A_FIRST); return;
		case XK_End: act(A_LAST); return;
		}
		return;
	}
	switch (ks) {
	case XK_F3: find_next(shift ? -1 : 1); return;
	case XK_F4: act(A_SIDE); return;
	case XK_F11: act(A_FULL); return;
	case XK_Escape:
		if (fullscreen) act(A_FULL);
		else if (tool == T_CERT) { cert_cancel(); say(_("已取消簽署")); }
		else if (tool != T_SELECT) tool = T_SELECT;
		else if (d && d->asel_p >= 0) d->asel_p = d->asel_i = -1;
		else if (d && d->sel) d->sel = 0;
		else if (panel) set_panel(P_NONE);
		return;
	case XK_Delete: case XK_KP_Delete: case XK_BackSpace:
		if (d && panel == P_ORGANIZE) act(A_DELPAGES);
		else if (d && asel(d)) act(A_DELANNOT);
		return;
	case XK_h: case XK_H: hand_tool = 1; tool = T_SELECT; return;
	case XK_v: case XK_V: hand_tool = 0; return;
	case XK_slash: act(A_FIND); return;
	}
	if (!d || !d->npages) return;
	if (panel == P_ORGANIZE) {
		int c = org_cols(), f = d->ofocus;
		switch (ks) {
		case XK_Left: f--; break;
		case XK_Right: f++; break;
		case XK_Up: f -= c; break;
		case XK_Down: f += c; break;
		case XK_Home: f = 0; break;
		case XK_End: f = d->npages - 1; break;
		case XK_Return: case XK_KP_Enter: set_panel(P_NONE); return;
		default: return;
		}
		f = CLAMP(f, 0, d->npages - 1);
		d->ofocus = f;
		if (!shift && d->osel) memset(d->osel, 0, (size_t)d->npages);
		if (d->osel) d->osel[f] = 1;
		double x, y;
		org_cell(d, f, &x, &y);
		if (y < top_h()) d->org_sy -= top_h() - y + 10;
		if (y + OCH > H) d->org_sy += y + OCH - H + 10;
		org_clamp(d);
		schedule();
		return;
	}
	double vh = view_h();
	switch (ks) {
	case XK_Down: case XK_KP_Down: d->sy += 50; break;
	case XK_Up: case XK_KP_Up: d->sy -= 50; break;
	case XK_Right: case XK_KP_Right: if (d->max_w + 2 * MARGIN > view_w()) d->sx += 50; else act(A_NEXT); break;
	case XK_Left: case XK_KP_Left: if (d->max_w + 2 * MARGIN > view_w()) d->sx -= 50; else act(A_PREV); break;
	case XK_Page_Down: case XK_KP_Page_Down: if (d->fit == 2 || fullscreen) act(A_NEXT); else d->sy += vh - 40; break;
	case XK_Page_Up: case XK_KP_Page_Up: if (d->fit == 2 || fullscreen) act(A_PREV); else d->sy -= vh - 40; break;
	case XK_space: if (fullscreen) act(shift ? A_PREV : A_NEXT); else d->sy += shift ? -(vh - 40) : vh - 40; break;
	case XK_Home: act(A_FIRST); break;
	case XK_End: act(A_LAST); break;
	default: return;
	}
	clamp_scroll(d);
	schedule();
}

/* ------------------------------------------------------------------ */
/* 滑鼠                                                                */
/* ------------------------------------------------------------------ */

static Time last_click;
static int clicks, last_cx, last_cy;
static PdfLink *press_link;
static int org_press = -1, org_press_sel;

static PdfLink *link_at(Doc *d, int x, int y)
{
	double ux, uy;
	int pg = page_at(d, x, y, &ux, &uy, 0);
	if (pg < 0 || d->tstate[pg] != 2) return NULL;
	for (int i = 0; i < d->nlinks[pg]; i++) {
		PdfLink *l = &d->links[pg][i];
		if (ux >= l->r[0] && ux <= l->r[2] && uy >= l->r[1] && uy <= l->r[3]) return l;
	}
	return NULL;
}

static void follow(Doc *d, PdfLink *l)
{
	if (l->page >= 0) go_page(d, l->page, l->y);
	else if (l->uri) {
		if (strncasecmp(l->uri, "http://", 7) && strncasecmp(l->uri, "https://", 8) && strncasecmp(l->uri, "mailto:", 7)) { say(_("基於安全，只開 http、https 和 mailto 連結")); return; }
		snprintf(link_uri, sizeof link_uri, "%s", l->uri);
		show_link = 1;
	}
	schedule();
}

static void select_word(Doc *d, int pg, int c, int line)
{
	PdfText *t = &d->text[pg];
	if (c < 0 || c >= t->n) return;
	int a = c, b = c + 1;
	if (line) {
		while (a > 0 && !t->c[a].newline) a--;
		while (b < t->n && !t->c[b].newline) b++;
	} else {
		unsigned u = t->c[c].uni;
		int cjk = u >= 0x2e80;
		while (a > 0 && !t->c[a].newline && !t->c[a].space_before && t->c[a - 1].uni != ' ' && (t->c[a - 1].uni >= 0x2e80) == cjk && iswalnum((wint_t)t->c[a - 1].uni) && !cjk) a--;
		while (b < t->n && !t->c[b].newline && !t->c[b].space_before && t->c[b].uni != ' ' && iswalnum((wint_t)t->c[b].uni) && !cjk) b++;
	}
	d->sel = 1;
	d->sa_p = d->sb_p = pg;
	d->sa_c = a;
	d->sb_c = b;
}

static void sig_del_cb(const Arg *a) { sig_delete(a->i); say(_("已刪除簽名")); dirty = 1; }

static int creating_tool(int t) { return t == T_NOTE || t == T_TEXT || t == T_PEN || t == T_RECT || t == T_ELLIPSE || t == T_LINE || t == T_ARROW || t == T_SIGN || t == T_CERT || t == T_ADDTEXT; }

/* 編輯文字：點到的那一行 */
static void edit_line_at(Doc *d, int pg, double ux, double uy)
{
	if (d->tstate[pg] != 2) return;
	PdfText *t = &d->text[pg];
	int c = char_under(t, ux, uy);
	if (c < 0) { say(_("點一行字就能修改；要加新的字請用「加入文字」")); return; }
	if (t->c[c].vert) { say(_("直書的字還不能修改")); return; }
	if (t->c[c].sop < 0) { say(_("這些字在頁面的表單物件裡，還不能直接修改")); return; }
	if (!may(d, NEED_MODIFY)) return;
	line_range(t, c, &line_a, &line_b);
	line_auto = pdf_text_font(d->pm, pg, t, line_a, &line_auto_bold);
	line_font = PF_AUTO;
	line_bold = line_auto_bold;
	char s[4096];
	line_text(t, line_a, line_b, s, sizeof s);
	snprintf(line_orig, sizeof line_orig, "%s", s);
	note_open(LINE_EDIT, pg, ux, uy, -1, s);
	hl_pg = -1;
}

/* 點到哪個簽章欄位的外觀（-1 = 沒有） */
static int sigfield_at(Doc *d, int pg, double ux, double uy)
{
	for (int i = 0; i < d->ndsig; i++) {
		PdfSigInfo *s = &d->dsig[i];
		if (s->page == pg && s->rect[2] - s->rect[0] > 1 && ux >= s->rect[0] && ux <= s->rect[2] && uy >= s->rect[1] && uy <= s->rect[3]) return i;
	}
	return -1;
}
static int markup_tool(int t) { return t == T_HIGHLIGHT || t == T_UNDERLINE || t == T_STRIKE; }

/* 選取的註解的改大小把手（畫面座標）*/
static int on_handle(Doc *d, int x, int y)
{
	PdfAnnotInfo *a = asel(d);
	if (!a || !can_resize(a)) return 0;
	double r[4];
	dev_rect(d, d->asel_p, a->rect, r);
	return x >= r[2] - 6 && x <= r[2] + 9 && y >= r[3] - 6 && y <= r[3] + 9;
}

static void org_bpress(Doc *d, XButtonEvent *e)
{
	int x = e->x, y = e->y;
	if (e->button == Button4 || e->button == Button5) {
		d->org_sy += e->button == Button4 ? -80 : 80;
		org_clamp(d);
		schedule();
		return;
	}
	int i = org_at(d, x, y, 0);
	if (e->button == Button3) {
		if (i >= 0 && d->osel && !d->osel[i]) { memset(d->osel, 0, (size_t)d->npages); d->osel[i] = 1; d->ofocus = i; }
		page_menu(e->x_root, e->y_root);
		return;
	}
	if (e->button != Button1) return;
	if (e->time - last_click < 400 && abs(x - last_cx) < 4 && abs(y - last_cy) < 4) clicks++;
	else clicks = 1;
	last_click = e->time;
	last_cx = x;
	last_cy = y;
	if (i < 0) { if (d->osel) memset(d->osel, 0, (size_t)d->npages); return; }
	if (clicks >= 2) { d->ofocus = i; set_panel(P_NONE); return; }
	if (!d->osel) d->osel = calloc((size_t)d->npages + 1, 1);
	if (!d->osel) return;
	if (e->state & ShiftMask) {
		int a = MIN(d->ofocus, i), b = MAX(d->ofocus, i);
		if (!(e->state & ControlMask)) memset(d->osel, 0, (size_t)d->npages);
		for (int k = a; k <= b; k++) d->osel[k] = 1;
	} else if (e->state & ControlMask) d->osel[i] = !d->osel[i];
	else if (!d->osel[i]) { memset(d->osel, 0, (size_t)d->npages); d->osel[i] = 1; }
	org_press = i;
	org_press_sel = !(e->state & (ShiftMask | ControlMask));
	d->ofocus = i;
	drag = DRAG_ORG;
	drag_moved = 0;
	drag_x = x;
	drag_y = y;
	org_drag_to = -1;
}

static void bpress(XButtonEvent *e)
{
	int x = e->x, y = e->y;
	Doc *d = D;
	/* 新的卡片 */
	if (new_card() && !(d && d->pm->need_password)) {
		if (e->button != Button1) return;
		int id = cb_at(x, y);
		if (show_sigpad && id == C_PAD) {
			if (npad < (int)LEN(pad_st)) { npad++; pad_add(x, y); }
			drag = DRAG_PAD;
			return;
		}
		if (id >= 0) card_action(id);
		else if (!in_rect(card_r, x, y) && !show_note && !show_sigpad && !show_newid && !show_idcard && !show_signopts && show_ask < 0) card_action(C_CANCEL);
		return;
	}
	/* 卡片 */
	if ((d && d->pm->need_password) || show_props || show_print || show_link) {
		if (e->button != Button1) return;
		if (d && d->pm->need_password) {
			if (in_rect(card_btn[0], x, y)) try_password();
			else if (in_rect(card_btn[1], x, y)) doc_close(cur);
			else field = F_PASS;
		} else if (show_props) {
			if (in_rect(card_btn[0], x, y) || !in_rect(card_r, x, y)) show_props = 0;
		} else if (show_link) {
			if (in_rect(card_btn[0], x, y)) { char *argv[] = { "pomelo-open", link_uri, NULL }; spawn(argv); show_link = 0; }
			else if (in_rect(card_btn[1], x, y) || !in_rect(card_r, x, y)) show_link = 0;
		} else if (show_print) {
			if (in_rect(card_btn[0], x, y)) do_print();
			else if (in_rect(card_btn[1], x, y) || !in_rect(card_r, x, y)) { show_print = 0; field = F_NONE; }
			else if (in_rect(card_btn[2], x, y) && nprinters > 1) printer_sel = (printer_sel + 1) % nprinters;
			else if (in_rect(card_btn[3], x, y)) {
				if (x < card_btn[3].x + 30) print_copies = MAX(1, print_copies - 1);
				else if (x > card_btn[3].x + card_btn[3].w - 30) print_copies = MIN(999, print_copies + 1);
			} else if (y > card_r.y + 140 && y < card_r.y + 175) {
				/* 範圍的三個選項 */
				int rx = x - (card_r.x + 120);
				print_mode = rx < 70 ? 0 : rx < 170 ? 1 : 2;
				if (print_mode == 2) field = F_RANGE;
			} else if (print_mode == 2 && y > card_r.y + 175 && y < card_r.y + 210) field = F_RANGE;
		}
		return;
	}
	if (!fullscreen) {
		if (y < MENU_H) { for (int i = 0; i < NMENU; i++) if (in_rect(menu_r[i], x, y)) { open_bar(i); return; } return; }
		if (tabs_h() && y < MENU_H + TAB_H) {
			for (int i = 0; i < ndocs; i++) {
				if (in_rect(tabx_r[i], x, y) || (in_rect(tab_r[i], x, y) && e->button == Button2)) { close_or_ask(i); return; }
				if (in_rect(tab_r[i], x, y)) { cur = i; set_title(); schedule(); return; }
			}
			return;
		}
		if (y < MENU_H + tabs_h() + TB_H) {
			int b = -1;
			for (int i = 0; i < NBTN; i++) if (in_rect(btn[i], x, y)) b = i;
			if (b != B_FIND && b != B_PAGE && field != F_PASS && field != F_RANGE) { if (field == F_OPEN) bar_close(); field = F_NONE; }
			switch (b) {
			case B_SIDE: act(A_SIDE); break;
			case B_PREV: act(A_PREV); break;
			case B_NEXT: act(A_NEXT); break;
			case B_PAGE: if (d && d->npages) { field = F_PAGE; page_s[0] = 0; } break;
			case B_ZOOMOUT: act(A_ZOOMOUT); break;
			case B_ZOOM: zoom_menu(btn[B_ZOOM].x, btn[B_ZOOM].y + btn[B_ZOOM].h + 2); break;
			case B_ZOOMIN: act(A_ZOOMIN); break;
			case B_ROTATE: act(A_ROTR); break;
			case B_HAND: act(A_HAND); break;
			case B_COMMENT: act(A_P_COMMENT); break;
			case B_SIGN: act(A_P_SIGN); break;
			case B_ORGANIZE: act(A_P_ORGANIZE); break;
			case B_EDIT: act(A_P_EDIT); break;
			case B_FIND: if (d && d->npages) { if (panel == P_ORGANIZE) set_panel(P_NONE); field = F_FIND; } break;
			case B_FPREV: find_next(-1); break;
			case B_FNEXT: find_next(1); break;
			case B_MENU: { MenuItem m[40]; int n = menu_build(0, m); int rx, ry; Window ch;
				PMWL_XLATE(wl, dpy, win, pm_root, btn[B_MENU].x + btn[B_MENU].w, btn[B_MENU].y + btn[B_MENU].h + 2, &rx, &ry, &ch);
				PMWL_POPUP(wl, m, n, rx - 220, ry); } break;
			}
			return;
		}
		if (bar2_h() && y < bar2_y() + bar2_h()) {
			int a = -1;
			for (int i = 0; i < ntb2; i++) if (in_rect(tb2[i].r, x, y)) a = tb2[i].act;
			if (a < 0) return;
			if (a >= X_SIG && a < X_SIG + 100) {
				int k = a - X_SIG;
				if (e->button == Button3) {
					MenuItem m[1] = { { L(N_("刪除這個簽名"), NULL, 0), sig_del_cb, { .i = k } } };
					PMWL_POPUP(wl, m, 1, e->x_root, e->y_root);
					return;
				}
				sig_sel = k;
				tool = T_SIGN;
				hand_tool = 0;
			} else if (a >= X_TOOL && a < X_TOOL + NTOOL) { tool = a - X_TOOL; hand_tool = 0; if (D) D->asel_p = D->asel_i = -1; }
			else if (a >= X_COLOR && a < X_COLOR + (int)LEN(palette)) tool_col[tool] = a - X_COLOR;
			else if (a >= X_WIDTH && a < X_WIDTH + 3) width_i = a - X_WIDTH;
			else if (a >= X_SIZE && a < X_SIZE + 3) text_size_i = a - X_SIZE;
			else act(a);
			return;
		}
		if (banner_h() && y >= banner_y() && y < banner_y() + BANNER_H) { if (in_rect(banner_btn, x, y)) act(A_SIGPANEL); return; }
		if (show_open && y < top_h()) { field = F_OPEN; return; }
	}
	if (field == F_PAGE || field == F_FIND || field == F_OPEN) { if (field == F_OPEN) bar_close(); field = F_NONE; }
	if (!d) {
		if (in_rect(welcome_open, x, y)) act(A_OPEN);
		for (int i = 0; i < nrecent_r; i++) if (in_rect(recent_r[i], x, y)) act(A_RECENT0 + i);
		return;
	}
	if (!d->npages) return;
	if (panel == P_ORGANIZE) { if (x >= view_x() && y >= top_h()) org_bpress(d, e); return; }
	/* 側邊欄 */
	int sw = side_now();
	if (sw && x >= sw - 4 && x <= sw + 3 && e->button == Button1) { drag = DRAG_SIDE; drag_x = x; return; }
	if (sw && x < sw) {
		if (e->button == Button4 || e->button == Button5) {
			double *sy = side_tab == 2 ? &d->sig_sy : side_tab ? &d->outline_sy : &d->side_sy;
			*sy += e->button == Button4 ? -80 : 80;
			double maxs = side_content_h(d) - (H - top_h() - 38);
			if (*sy > maxs) *sy = maxs;
			if (*sy < 0) *sy = 0;
			schedule();
			return;
		}
		if (e->button != Button1) return;
		for (int i = 0; i < 3; i++) if (in_rect(sidetab_r[i], x, y)) { side_tab = i; schedule(); return; }
		double top = top_h() + 38;
		if (y < top) return;
		if (side_tab == 2) {
			int i = (int)floor((y - top - 8 + d->sig_sy) / SIGROW);
			if (i < 0 || i >= d->ndsig) return;
			PdfSigInfo *si = &d->dsig[i];
			if (si->page >= 0) go_page(d, si->page, si->rect[3] > si->rect[1] ? si->rect[3] + 40 : -1);
			show_sigprop = i;
			schedule();
			return;
		}
		if (side_tab == 0) {
			double yy = top + 8 - d->side_sy;
			for (int i = 0; i < d->npages; i++) {
				double ch = thumb_cell(d, i);
				if (y >= yy && y < yy + ch) { go_page(d, i, -1); schedule(); return; }
				yy += ch;
			}
		} else {
			int i = (int)floor((y - top - 8 + d->outline_sy) / 28);
			if (i < 0 || i >= d->nitems) return;
			OItem *it = &d->items[i];
			double tx = 10 + it->depth * 14;
			if (it->has_kids && x < tx + 14) { it->o->open = !it->o->open; flatten(d); return; }
			if (it->o->page >= 0) go_page(d, it->o->page, it->o->y);
			else if (it->o->uri) { snprintf(link_uri, sizeof link_uri, "%s", it->o->uri); show_link = 1; }
			schedule();
		}
		return;
	}
	/* 頁面區 */
	if (e->button == Button4 || e->button == Button5 || e->button == 6 || e->button == 7) {
		int up = e->button == Button4, horiz = e->button >= 6 || (e->state & ShiftMask);
		if (e->state & ControlMask) {
			d->fit = 0;
			set_zoom(d, d->zoom * (up ? 1.1 : 1 / 1.1), x, y);
		} else if (horiz) d->sx += (up || e->button == 6) ? -60 : 60;
		else d->sy += up ? -70 : 70;
		clamp_scroll(d);
		schedule();
		return;
	}
	double ux, uy;
	int pg = page_at(d, x, y, &ux, &uy, 0);
	if (e->button == Button3) {
		if (pg >= 0 && tool == T_SELECT) {
			int k = annot_at(d, pg, ux, uy);
			if (k >= 0) { d->asel_p = pg; d->asel_i = k; draw(); }
		}
		page_menu(e->x_root, e->y_root);
		return;
	}
	if (x >= W - 12 && d->total_h > view_h() && e->button == Button1) { drag = DRAG_SCROLL; drag_y = y; drag_sy = d->sy; return; }
	if (e->button == Button2 || (e->button == Button1 && hand_tool)) {
		drag = DRAG_PAN; drag_x = x; drag_y = y; drag_sx = d->sx; drag_sy = d->sy; drag_moved = 0;
		set_cursor(cur_move);
		return;
	}
	if (e->button != Button1) return;
	if (field == F_FORM) {   /* 正在填文字欄位：點在別的地方就寫進去 */
		PdfFormField *cf = form_cur(d);
		if (cf && pg == form_p && ux >= cf->rect[0] && ux <= cf->rect[2] && uy >= cf->rect[1] && uy <= cf->rect[3]) return;
		form_close(1);
		pg = page_at(d, x, y, &ux, &uy, 0);
	}
	if (e->time - last_click < 400 && abs(x - last_cx) < 4 && abs(y - last_cy) < 4) clicks++;
	else clicks = 1;
	last_click = e->time;
	last_cx = x;
	last_cy = y;
	if (tool == T_EDITTEXT && pg >= 0) { edit_line_at(d, pg, ux, uy); return; }
	/* 建立註解的工具 */
	if (creating_tool(tool) && pg >= 0) {
		d->asel_p = d->asel_i = -1;
		if (tool == T_ADDTEXT) { if (may(d, NEED_MODIFY)) note_open(PLAIN_NEW, pg, ux, uy, -1, ""); return; }
		if (tool == T_NOTE) { if (may(d, NEED_ANNOT)) note_open(NOTE_NEW, pg, ux, uy, -1, ""); return; }
		if (tool == T_TEXT) { if (may(d, NEED_ANNOT)) note_open(TEXT_NEW, pg, ux, uy, -1, ""); return; }
		if (tool == T_SIGN) { place_sig(d, pg, ux, uy); return; }
		if (tool == T_CERT) {
			int k = sigfield_at(d, pg, ux, uy);
			if (k >= 0 && d->dsig[k].status == PS_EMPTY) {
				snprintf(cert_field, sizeof cert_field, "%s", d->dsig[k].field);
				cert_page = pg;
				signopts_open();
				return;
			}
		}
		drag = DRAG_CREATE;
		drag_moved = 0;
		cpage = pg;
		cu0 = cu1 = ux;
		cv0 = cv1 = uy;
		nstroke = 0;
		stroke_add(ux, uy);
		return;
	}
	/* 註解：選取、拖曳、改大小 */
	if (tool == T_SELECT && d->asel_p >= 0 && on_handle(d, x, y)) {
		PdfAnnotInfo *a = asel(d);
		memcpy(amove_r, a->rect, sizeof amove_r);
		drag = DRAG_ARESIZE;
		drag_moved = 0;
		drag_x = x;
		drag_y = y;
		return;
	}
	if (tool == T_SELECT && pg >= 0) {
		int k = annot_at(d, pg, ux, uy);
		if (k >= 0) {
			d->asel_p = pg;
			d->asel_i = k;
			d->sel = 0;
			PdfAnnotInfo *a = asel(d);
			if (clicks >= 2 && (!strcmp(a->subtype, "Text") || !strcmp(a->subtype, "FreeText"))) { edit_selected_annot(d); return; }
			memcpy(amove_r, a->rect, sizeof amove_r);
			drag = can_move(a) ? DRAG_AMOVE : DRAG_NONE;
			drag_moved = 0;
			drag_x = x;
			drag_y = y;
			cpage = pg;
			cu0 = ux;
			cv0 = uy;
			return;
		}
		d->asel_p = d->asel_i = -1;
		/* 表單欄位：文字欄位開始輸入，勾選框、圓形按鈕切換，選單列出選項 */
		int fi = form_at(d, pg, ux, uy);
		if (fi >= 0 && !hand_tool) { form_click(d, pg, fi, e->x_root, e->y_root); return; }
		/* 簽章欄位：空白的就開始簽署，簽過的顯示簽章內容 */
		int sf = sigfield_at(d, pg, ux, uy);
		if (sf >= 0 && !hand_tool) {
			if (d->dsig[sf].status == PS_EMPTY) cert_start(d->dsig[sf].field);
			else show_sigprop = sf;
			return;
		}
	}
	/* 連結：放開時才跟過去（拖曳就是選字） */
	press_link = markup_tool(tool) ? NULL : link_at(d, x, y);
	pg = page_at(d, x, y, &ux, &uy, 1);
	drag = DRAG_SEL;
	drag_moved = 0;
	drag_x = x;
	drag_y = y;
	if (pg < 0 || d->tstate[pg] != 2) { d->sel = 0; return; }
	int c = char_at(&d->text[pg], ux, uy);
	if (clicks >= 2 && c >= 0) {
		select_word(d, pg, c > 0 && c >= d->text[pg].n ? c - 1 : c, clicks >= 3);
		drag = DRAG_NONE;
		if (markup_tool(tool)) markup_selection(d, tool == T_HIGHLIGHT ? PA_HIGHLIGHT : tool == T_UNDERLINE ? PA_UNDERLINE : PA_STRIKEOUT);
		return;
	}
	d->sel = 0;
	d->sa_p = d->sb_p = pg;
	d->sa_c = d->sb_c = c < 0 ? 0 : c;
}

/* 拖曳中的註解外框（改大小時保持比例：印章、簽名） */
static void amove_update(Doc *d, int x, int y)
{
	PdfAnnotInfo *a = asel(d);
	if (!a) return;
	if (drag == DRAG_AMOVE) {
		double ux, uy;
		user_of(d, cpage, x, y, &ux, &uy);
		double dx = ux - cu0, dy = uy - cv0;
		amove_r[0] = a->rect[0] + dx; amove_r[1] = a->rect[1] + dy; amove_r[2] = a->rect[2] + dx; amove_r[3] = a->rect[3] + dy;
		return;
	}
	double r[4];
	dev_rect(d, d->asel_p, a->rect, r);
	double ow = MAX(1, r[2] - r[0]), oh = MAX(1, r[3] - r[1]);
	double w = MAX(8, x - r[0]), h = MAX(8, y - r[1]);
	if (!strcmp(a->subtype, "Stamp")) { double k = MAX(w / ow, h / oh); w = ow * k; h = oh * k; }
	double u0, v0, u1, v1;
	user_of(d, d->asel_p, r[0], r[1], &u0, &v0);
	user_of(d, d->asel_p, r[0] + w, r[1] + h, &u1, &v1);
	amove_r[0] = MIN(u0, u1); amove_r[1] = MIN(v0, v1); amove_r[2] = MAX(u0, u1); amove_r[3] = MAX(v0, v1);
}

static void create_done(Doc *d)
{
	if (tool == T_CERT) {
		/* 簽章的位置（看起來的座標）；只點一下就用預設大小 */
		double ax, ay, bx, by;
		vis_of(d, cpage, cu0, cv0, &ax, &ay);
		vis_of(d, cpage, cu1, cv1, &bx, &by);
		if (fabs(bx - ax) * scale_of(d) < 20 || fabs(by - ay) * scale_of(d) < 10) { bx = ax + 90; by = ay - 27; ax -= 90; ay += 27; }
		cert_rect[0] = MIN(ax, bx); cert_rect[1] = MIN(ay, by); cert_rect[2] = MAX(ax, bx); cert_rect[3] = MAX(ay, by);
		cert_page = cpage;
		cert_field[0] = 0;
		signopts_open();
		return;
	}
	double lw = widths[width_i];
	PdfAnnotSpec s = { .width = lw };
	rgb_of(palette[tool_col[tool]], s.rgb);
	if (tool == T_PEN) {
		if (nstroke < 2) return;
		const double *st[1] = { stroke };
		int ns[1] = { nstroke };
		s.type = PA_INK;
		s.ink = st;
		s.nink = ns;
		s.nstrokes = 1;
		add_annot(d, cpage, &s);
		d->asel_p = d->asel_i = -1;   /* 繼續畫，不選取 */
		return;
	}
	double w = fabs(cu1 - cu0) * scale_of(d), h = fabs(cv1 - cv0) * scale_of(d);
	if (w < 4 && h < 4) return;
	if (tool == T_RECT || tool == T_ELLIPSE) {
		s.type = tool == T_RECT ? PA_SQUARE : PA_CIRCLE;
		s.rect[0] = MIN(cu0, cu1); s.rect[1] = MIN(cv0, cv1); s.rect[2] = MAX(cu0, cu1); s.rect[3] = MAX(cv0, cv1);
		if (s.rect[2] - s.rect[0] < lw * 2 || s.rect[3] - s.rect[1] < lw * 2) return;
	} else {
		s.type = tool == T_LINE ? PA_LINE : PA_ARROW;
		s.line[0] = cu0; s.line[1] = cv0; s.line[2] = cu1; s.line[3] = cv1;
	}
	add_annot(d, cpage, &s);
}

static void brelease(XButtonEvent *e)
{
	Doc *d = D;
	int was = drag;
	drag = DRAG_NONE;
	if (was == DRAG_SIDE) pm_conf_set_int("pdf.sidebar_width", side_w);
	if (was == DRAG_PAN) set_cursor(cur_now);
	if (was == DRAG_SEL && !drag_moved && d && press_link && e->button == Button1) follow(d, press_link);
	if (was == DRAG_SEL && d && d->sel && markup_tool(tool) && e->button == Button1)
		markup_selection(d, tool == T_HIGHLIGHT ? PA_HIGHLIGHT : tool == T_UNDERLINE ? PA_UNDERLINE : PA_STRIKEOUT);
	if (was == DRAG_CREATE && d) create_done(d);
	if ((was == DRAG_AMOVE || was == DRAG_ARESIZE) && d && drag_moved && d->asel_p >= 0) move_annot(d, d->asel_p, d->asel_i, amove_r);
	if (was == DRAG_ORG && d) {
		int to = org_drag_to;
		org_drag_to = -1;
		if (drag_moved && to >= 0) org_move(d, to);
		else if (!drag_moved && org_press >= 0 && org_press_sel && d->osel) { memset(d->osel, 0, (size_t)d->npages); d->osel[org_press] = 1; }
		org_press = -1;
	}
	press_link = NULL;
	dirty = 1;
}

static void motion(int x, int y)
{
	Doc *d = D;
	mouse_x = x;
	mouse_y = y;
	if (tool == T_SIGN) dirty = 1;
	if (drag == DRAG_PAD) {
		pad_add(CLAMP(x, pad_r.x, pad_r.x + pad_r.w), CLAMP(y, pad_r.y, pad_r.y + pad_r.h));
		dirty = 1;
		return;
	}
	if (drag == DRAG_SIDE) {
		side_w = CLAMP(x, 150, W / 2);
		refit(d);
		schedule();
		dirty = 1;
		return;
	}
	if (drag == DRAG_SCROLL && d) {
		double vh = view_h(), th = d->total_h, h = MAX(30, vh * vh / th);
		d->sy = drag_sy + (y - drag_y) * (th - vh) / MAX(1, vh - h);
		clamp_scroll(d);
		schedule();
		dirty = 1;
		return;
	}
	if (drag == DRAG_PAN && d) {
		d->sx = drag_sx - (x - drag_x);
		d->sy = drag_sy - (y - drag_y);
		drag_moved = 1;
		clamp_scroll(d);
		schedule();
		dirty = 1;
		return;
	}
	if (drag == DRAG_CREATE && d) {
		double ux, uy;
		user_of(d, cpage, x, y, &ux, &uy);
		cu1 = ux;
		cv1 = uy;
		if (tool == T_PEN) {
			double lx = stroke[2 * nstroke - 2], ly = stroke[2 * nstroke - 1];
			if (hypot(ux - lx, uy - ly) * scale_of(d) >= 1.5) stroke_add(ux, uy);
		}
		drag_moved = 1;
		dirty = 1;
		return;
	}
	if ((drag == DRAG_AMOVE || drag == DRAG_ARESIZE) && d) {
		if (abs(x - drag_x) + abs(y - drag_y) > 2) drag_moved = 1;
		if (drag_moved) amove_update(d, x, y);
		dirty = 1;
		return;
	}
	if (drag == DRAG_ORG && d) {
		if (abs(x - drag_x) + abs(y - drag_y) > 6) drag_moved = 1;
		if (drag_moved) {
			org_drag_to = org_at(d, x, y, 1);
			if (y > H - 30) { d->org_sy += 20; org_clamp(d); schedule(); }
			if (y < top_h() + 30) { d->org_sy -= 20; org_clamp(d); schedule(); }
		}
		dirty = 1;
		return;
	}
	if (drag == DRAG_SEL && d) {
		if (abs(x - drag_x) + abs(y - drag_y) > 3) drag_moved = 1;
		if (!drag_moved) return;
		double ux, uy;
		int pg = page_at(d, x, y, &ux, &uy, 1);
		if (pg >= 0 && d->tstate[pg] == 2) {
			int c = char_at(&d->text[pg], ux, uy);
			if (c >= 0) { d->sb_p = pg; d->sb_c = c; d->sel = d->sa_p != d->sb_p || d->sa_c != d->sb_c; }
		}
		/* 拖到邊邊：自動捲動 */
		if (y > H - 20) d->sy += 20;
		if (y < top_h() + 20) d->sy -= 20;
		clamp_scroll(d);
		dirty = 1;
		return;
	}
	/* 滑過：按鈕、選單、分頁、側邊欄、卡片 */
	int ob = hover_btn, om = hover_menu, ot = hover_tab, ox = hover_tabx, os = hover_side, orc = hover_recent, oc = hover_card, o2 = hover_tb2, ocb = hover_cb;
	hover_btn = hover_menu = hover_tab = hover_tabx = hover_side = hover_recent = hover_card = hover_tb2 = hover_cb = -1;
	for (int i = 0; i < NBTN; i++) if (in_rect(btn[i], x, y)) hover_btn = i;
	for (int i = 0; i < NMENU; i++) if (in_rect(menu_r[i], x, y)) hover_menu = i;
	for (int i = 0; i < ndocs && tabs_h(); i++) { if (in_rect(tab_r[i], x, y)) hover_tab = i; if (in_rect(tabx_r[i], x, y)) hover_tabx = i; }
	for (int i = 0; i < 3; i++) if (in_rect(sidetab_r[i], x, y)) hover_side = i;
	int ohb = hover_banner;
	hover_banner = in_rect(banner_btn, x, y);
	if (ohb != hover_banner) dirty = 1;
	for (int i = 0; i < nrecent_r && !d; i++) if (in_rect(recent_r[i], x, y)) hover_recent = i;
	for (int i = 0; i < 4; i++) if (in_rect(card_btn[i], x, y)) hover_card = i;
	for (int i = 0; i < ntb2; i++) if (in_rect(tb2[i].r, x, y) && tb2[i].act >= 0) hover_tb2 = i;
	for (int i = 0; i < ncb; i++) if (in_rect(cb[i].r, x, y)) hover_cb = i;
	if (ob != hover_btn || om != hover_menu || ot != hover_tab || ox != hover_tabx || os != hover_side || orc != hover_recent || oc != hover_card ||
	    o2 != hover_tb2 || ocb != hover_cb) dirty = 1;
	/* 編輯文字：滑鼠下面的那一行 */
	int ohp = hl_pg, oha = hl_a;
	hl_pg = -1;
	if (d && d->npages && panel == P_EDIT && tool == T_EDITTEXT && !new_card() && x > side_now() && y > top_h()) {
		double ux, uy;
		int pg = page_at(d, x, y, &ux, &uy, 0);
		int c = pg >= 0 && d->tstate[pg] == 2 ? char_under(&d->text[pg], ux, uy) : -1;
		if (c >= 0 && line_editable(&d->text[pg].c[c])) { hl_pg = pg; line_range(&d->text[pg], c, &hl_a, &hl_b); }
	}
	if (ohp != hl_pg || oha != hl_a) dirty = 1;
	/* 游標形狀 */
	Cursor want = cur_arrow;
	int sw = side_now();
	if (d && d->npages && !show_props && !show_print && !show_link && !d->pm->need_password && !new_card() && panel != P_ORGANIZE) {
		if (sw && x >= sw - 4 && x <= sw + 3 && y > top_h()) want = cur_resize;
		else if (x > sw && y > top_h()) {
			double ux, uy;
			int pg = page_at(d, x, y, &ux, &uy, 0);
			if (creating_tool(tool) && pg >= 0) want = tool == T_SIGN ? cur_arrow : cur_cross;
			else if (tool == T_EDITTEXT) want = hl_pg >= 0 ? cur_text : cur_arrow;
			else if (tool == T_SELECT && !hand_tool && on_handle(d, x, y)) want = cur_corner;
			else if (tool == T_SELECT && !hand_tool && pg >= 0 && annot_at(d, pg, ux, uy) >= 0) want = cur_move;
			else if (tool == T_SELECT && !hand_tool && pg >= 0 && form_at(d, pg, ux, uy) >= 0) {
				int nf, fi = form_at(d, pg, ux, uy);
				PdfFormField *ff = form_get(d, pg, &nf);
				want = ff[fi].readonly ? cur_arrow : ff[fi].type == PFF_TEXT ? cur_text : cur_hand;
			}
			else if (link_at(d, x, y) && !markup_tool(tool)) want = cur_hand;
			else if (hand_tool) want = cur_move;
			else if (pg >= 0 && d->tstate[pg] == 2)
				for (int i = 0; i < d->text[pg].n; i++) {
					PdfChar *c = &d->text[pg].c[i];
					if (ux >= c->x0 && ux <= c->x1 && uy >= c->y0 && uy <= c->y1) { want = cur_text; break; }
				}
		}
	} else if (!d) for (int i = 0; i < nrecent_r; i++) if (in_rect(recent_r[i], x, y)) want = cur_hand;
	if (want != cur_now) { cur_now = want; set_cursor(want); }
}

/* ------------------------------------------------------------------ */
/* 同時只開一個視窗                                                    */
/* ------------------------------------------------------------------ */

static Window find_owner(void)
{
	Atom type; int fmt; unsigned long n = 0, after; unsigned char *p = NULL;
	Window w = None;
	if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), a_owner, 0, 1, False, XA_WINDOW, &type, &fmt, &n, &after, &p) == Success && p) {
		if (n) w = *(Window *)p;
		XFree(p);
	}
	if (!w) return None;
	XClassHint ch = { 0 };
	int ok = XGetClassHint(dpy, w, &ch) && ch.res_name && !strcmp(ch.res_name, "pomelo-pdf");
	if (ch.res_name) XFree(ch.res_name);
	if (ch.res_class) XFree(ch.res_class);
	return ok ? w : None;
}

/* 原生 Wayland 的「同時只開一個視窗」：抽象 Unix socket（見 pomelo-edit），第二個行程把路徑（\0 分隔）寫給第一個 */
static int srv_fd = -1;
static socklen_t sock_addr(struct sockaddr_un *a)
{
	const char *rt = getenv("XDG_RUNTIME_DIR");
	unsigned h = 5381;
	for (const char *c = rt ? rt : ""; *c; c++) h = h * 33 + (unsigned char)*c;
	memset(a, 0, sizeof *a);
	a->sun_family = AF_UNIX;
	int n = snprintf(a->sun_path + 1, sizeof a->sun_path - 1, "pomelo-pdf-%u-%08x", (unsigned)getuid(), h);
	return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)n);
}
static int wl_send_owner(char **paths, int n)
{
	struct sockaddr_un a;
	socklen_t al = sock_addr(&a);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return 0;
	if (connect(fd, (struct sockaddr *)&a, al) < 0) { close(fd); return 0; }
	for (int i = 0; i < n; i++) { size_t l = strlen(paths[i]) + 1; if (write(fd, paths[i], l) != (ssize_t)l) break; }
	close(fd);
	return 1;
}
static void wl_listen(void)
{
	struct sockaddr_un a;
	socklen_t al = sock_addr(&a);
	if (new_window) return;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) return;
	if (bind(fd, (struct sockaddr *)&a, al) < 0 || listen(fd, 4) < 0) { close(fd); return; }
	srv_fd = fd;
	pmwl_watch_fd(fd);
}
static void wl_accept(void)
{
	int fd = accept4(srv_fd, NULL, NULL, SOCK_CLOEXEC);
	if (fd < 0) return;
	struct ucred cr;
	socklen_t cl = sizeof cr;
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &cl) < 0 || cr.uid != getuid()) { close(fd); return; }
	char buf[65536];
	size_t n = 0;
	struct pollfd pf = { fd, POLLIN, 0 };
	while (n < sizeof buf - 1 && poll(&pf, 1, 200) > 0) {
		ssize_t k = read(fd, buf + n, sizeof buf - 1 - n);
		if (k <= 0) break;
		n += (size_t)k;
	}
	close(fd);
	buf[n] = 0;
	for (size_t i = 0; i < n; ) {
		size_t l = strnlen(buf + i, n - i);
		if (l) doc_open(buf + i, 1);
		i += l + 1;
	}
	PmwToplevel t[64];
	int nt = pmwl_toplevels(t, 64);
	for (int i = 0; i < nt; i++) if (!strcmp(t[i].app_id, "pomelo-pdf")) { pmwl_toplevel_do(t[i].id, PMWL_TL_ACTIVATE); break; }
}

static int xerr_quiet(Display *dd, XErrorEvent *ev) { (void)dd; (void)ev; return 0; }

static void handle_open(void)
{
	Atom type; int fmt; unsigned long n = 0, after; unsigned char *p = NULL;
	if (XGetWindowProperty(dpy, win, a_open, 0, 1 << 20, True, AnyPropertyType, &type, &fmt, &n, &after, &p) != Success || !p) return;
	for (unsigned long i = 0; i < n;) {
		const char *s = (const char *)p + i;
		size_t l = strnlen(s, n - i);
		if (l) doc_open(s, 1);
		i += l + 1;
	}
	XFree(p);
	XMapRaised(dpy, win);
	XEvent ev = { .type = ClientMessage };
	ev.xclient.window = win;
	ev.xclient.message_type = a_active;
	ev.xclient.format = 32;
	ev.xclient.data.l[0] = 2;
	XSendEvent(dpy, pm_root, False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
}

static void cleanup(void)
{
	if (!dpy || !win || new_window) return;
	if (find_owner() == win) XDeleteProperty(dpy, pm_root, a_owner);
	XFlush(dpy);
}

/* ------------------------------------------------------------------ */

static cairo_surface_t *app_icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	/* 一張紙，右上角摺起來，下面一條紅色的「PDF」 */
	cairo_move_to(cr, 26, 10); cairo_line_to(cr, 84, 10); cairo_line_to(cr, 106, 32); cairo_line_to(cr, 106, 118); cairo_line_to(cr, 26, 118); cairo_close_path(cr);
	cairo_set_source_rgb(cr, 0.98, 0.98, 0.99);
	cairo_fill_preserve(cr);
	cairo_set_source_rgb(cr, 0.78, 0.78, 0.82);
	cairo_set_line_width(cr, 2);
	cairo_stroke(cr);
	cairo_move_to(cr, 84, 10); cairo_line_to(cr, 84, 32); cairo_line_to(cr, 106, 32);
	cairo_set_source_rgb(cr, 0.85, 0.85, 0.88);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 0.62, 0.63, 0.67);
	for (int i = 0; i < 4; i++) { cairo_rectangle(cr, 38, 30 + i * 11, i == 3 ? 30 : 50, 4); cairo_fill(cr); }
	pm_rrect(cr, 14, 76, 100, 34, 6, 6);
	cairo_set_source_rgb(cr, 0.86, 0.15, 0.15);
	cairo_fill(cr);
	cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, 26);
	cairo_text_extents_t te;
	cairo_text_extents(cr, "PDF", &te);
	cairo_move_to(cr, 64 - te.width / 2 - te.x_bearing, 93 - te.height / 2 - te.y_bearing);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_show_text(cr, "PDF");
	cairo_destroy(cr);
	return s;
}

static void dispatch(XEvent *ev)
{
	char **dropped;
	int nd = wl ? -1 : pm_dnd_event(dpy, ev, &dropped);
	if (nd >= 0) {   /* 拖進來的 PDF：每個開一個分頁 */
		for (int i = 0; i < nd; i++) doc_open(dropped[i], i == nd - 1);
		if (nd > 0) { pm_dnd_free(dropped, nd); set_title(); dirty = 1; }
		return;
	}
	switch (ev->type) {
	case Expose: if (!ev->xexpose.count) dirty = 1; break;
	case ConfigureNotify:
		if (ev->xconfigure.window == win && (ev->xconfigure.width != W || ev->xconfigure.height != H)) {
			W = ev->xconfigure.width;
			H = ev->xconfigure.height;
			for (int i = 0; i < ndocs; i++) if (docs[i]->npages) { refit(docs[i]); clamp_scroll(docs[i]); }
			schedule();
			dirty = 1;
		}
		break;
	case KeyPress: keypress(&ev->xkey); dirty = 1; break;
	case ButtonPress: bpress(&ev->xbutton); dirty = 1; break;
	case ButtonRelease: brelease(&ev->xbutton); dirty = 1; break;
	case MotionNotify: {
		/* 只處理最新的一個移動事件 */
		XEvent nx;
		while (!wl && XCheckTypedWindowEvent(dpy, win, MotionNotify, &nx)) *ev = nx;
		motion(ev->xmotion.x, ev->xmotion.y);
		break;
	}
	case LeaveNotify: if (!drag) { hover_btn = hover_menu = hover_tab = hover_tabx = hover_side = hover_recent = hover_card = -1; dirty = 1; } break;
	case FocusIn: if (xic && !wl) XSetICFocus(xic); break;
	case FocusOut: if (xic && !wl) XUnsetICFocus(xic); break;
	case SelectionRequest: on_selrequest(&ev->xselectionrequest); break;
	case ClientMessage: if ((Atom)ev->xclient.data.l[0] == a_delete) quit_or_ask(); break;
	case MappingNotify: XRefreshKeyboardMapping(&ev->xmapping); break;
	case PropertyNotify:
		if (ev->xproperty.window == win && ev->xproperty.atom == a_open && ev->xproperty.state == PropertyNewValue) { handle_open(); dirty = 1; break; }
		if (pm_conf_changed(dpy, ev)) {
			unsigned accent = (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16);
			pm_set_theme(pm_conf_int("appearance.dark", 0), accent);
			colors();
			XSetWindowBackground(dpy, win, col_bg);
			dirty = 1;
		}
		break;
	}
}

int main(int argc, char *argv[])
{
	int cli = pdf_cli(argc, argv);
	if (cli >= 0) return cli;
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(app_icon, argv[2]);
	if (argc > 1 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
		printf("%s: pomelo-pdf [--new-window] [%s…]\n", _("用法"), _("檔案"));
		return 0;
	}
	setlocale(LC_ALL, "");
	signal(SIGPIPE, SIG_IGN);
	char **paths = malloc((size_t)argc * sizeof *paths);
	int npaths = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--new-window")) { new_window = 1; continue; }
		if (!argv[i][0]) continue;
		char p[PATH_MAX];
		if (!realpath(argv[i], p)) snprintf(p, sizeof p, "%s", argv[i]);
		if (!strncmp(argv[i], "file://", 7)) snprintf(p, sizeof p, "%s", argv[i] + 7);
		paths[npaths++] = strdup(p);
	}
	/* Wayland 工作階段（POMELO_BACKEND=x11 可強制走 X）：原生視窗，不開 X 連線 */
	int native = pmwl_connect();
	if (native) {
		pm_ui_native = 1;
		a_delete = PMWL_XCLOSE;
		if (!new_window && npaths && wl_send_owner(paths, npaths)) return 0;   /* 已經有 PDF 閱讀器開著：把檔案交給它 */
	} else {
	if (!(dpy = XOpenDisplay(NULL))) { fprintf(stderr, "pomelo-pdf: %s\n", _("無法開啟 X display")); return 1; }
	XSetErrorHandler(xerr_quiet);
	a_owner = XInternAtom(dpy, "_POMELO_PDF", False);
	a_open = XInternAtom(dpy, "_POMELO_PDF_OPEN", False);
	a_active = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
	}
	if (!native && !new_window && npaths) {
		Window other = find_owner();
		if (other) {
			size_t len = 0;
			for (int i = 0; i < npaths; i++) len += strlen(paths[i]) + 1;
			char *msg = malloc(len + 1), *q = msg;
			for (int i = 0; i < npaths; i++) { size_t l = strlen(paths[i]); memcpy(q, paths[i], l + 1); q += l + 1; }
			XChangeProperty(dpy, other, a_open, XInternAtom(dpy, "UTF8_STRING", False), 8, PropModeAppend, (unsigned char *)msg, (int)len);
			XSync(dpy, False);
			return 0;
		}
	}
	pm_conf_load();
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), pm_conf_num("appearance.font_size", 13),
	        pm_conf_int("appearance.dark", 0), pm_conf_get("appearance.icon_theme", "Yaru"));
	unsigned accent = (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16);
	pm_set_theme(pm_conf_int("appearance.dark", 0), accent);
	colors();
	if (!native) pm_dispatch = dispatch;
	show_side = pm_conf_int("pdf.sidebar", 1);
	side_w = CLAMP(pm_conf_int("pdf.sidebar_width", 220), 150, 500);
	recent_load();
	if (pipe(wake_fd) == 0) {
		fcntl(wake_fd[0], F_SETFL, O_NONBLOCK);
		fcntl(wake_fd[1], F_SETFL, O_NONBLOCK);
	}
	pthread_t th;
	pthread_create(&th, NULL, worker_main, &wr);
	pthread_create(&th, NULL, worker_main, &wt);

	Rect m = { 0, 0, 1280, 720 };
	if (native) { Rect o[8]; if (pmwl_outputs(o, 8) > 0) m = o[0]; }
	else { pm_update_monitors(); m = mons[pm_pointer_mon()]; }
	W = MIN(1180, (int)(m.w * 0.85));
	H = MIN(900, (int)(m.h * 0.9));
	if (native) {
		wl = pmwl_window(_("PDF 閱讀器"), "pomelo-pdf", W, H, 520, 360, NULL);
		if (!wl) { fprintf(stderr, "pomelo-pdf: %s\n", _("無法開啟 Wayland 視窗")); return 1; }
		win = PMWL_XID(wl);
		pmwl_want(wl, PMWL_IN_SCROLL_FINE);   /* 觸控板、精細滾輪：順順地捲 */
		static const char *const uri[] = { "text/uri-list" };
		pmwl_dnd_target(wl, uri, 1, PMWL_DND_COPY);   /* 收拖進來的檔案 */
		/* 游標：存 PMWL_CURSOR_* + 1（set_cursor 轉成 cursor-shape） */
		cur_arrow = PMWL_CURSOR_DEFAULT + 1; cur_text = PMWL_CURSOR_TEXT + 1; cur_hand = PMWL_CURSOR_POINTER + 1;
		cur_move = PMWL_CURSOR_MOVE + 1; cur_resize = PMWL_CURSOR_RESIZE_EW + 1; cur_cross = PMWL_CURSOR_CROSSHAIR + 1;
		cur_corner = PMWL_CURSOR_RESIZE_NWSE + 1;
		cur_now = cur_arrow;
		wl_listen();
		pmwl_toplevels_start();
		pmwl_watch_fd(wake_fd[0]);
		for (int i = 0; i < npaths; i++) doc_open(paths[i], i == 0);
		set_title();
		goto loop;
	}
	a_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
	a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
	a_netname = XInternAtom(dpy, "_NET_WM_NAME", False);
	a_state = XInternAtom(dpy, "_NET_WM_STATE", False);
	a_fs = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
	a_clipboard = XInternAtom(dpy, "CLIPBOARD", False);
	a_targets = XInternAtom(dpy, "TARGETS", False);
	/* backing store：被別的視窗（例如走過去的小柚）蓋住再露出來時，X 伺服器自己補回來，不用重畫 */
	XSetWindowAttributes wa = { .background_pixel = col_bg, .bit_gravity = NorthWestGravity, .backing_store = WhenMapped,
	                            .event_mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
	                                          LeaveWindowMask | StructureNotifyMask | FocusChangeMask | PropertyChangeMask };
	win = XCreateWindow(dpy, pm_root, m.x + (m.w - W) / 2, m.y + (m.h - H) / 2, W, H, 0, CopyFromParent, InputOutput, CopyFromParent,
	                    CWBackPixel | CWBitGravity | CWBackingStore | CWEventMask, &wa);
	XClassHint ch = { "pomelo-pdf", "Pomelo-pdf" };
	XSizeHints *sz = XAllocSizeHints();
	sz->flags = PMinSize;
	sz->min_width = 520; sz->min_height = 360;
	XWMHints wm = { .flags = InputHint, .input = True };
	XSetWMProperties(dpy, win, NULL, NULL, NULL, 0, sz, &wm, &ch);
	XFree(sz);
	XSetWMProtocols(dpy, win, &a_delete, 1);
	pm_dnd_accept(dpy, win);   /* 收拖進來的檔案 */
	long pid = getpid();
	XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_PID", False), XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&pid, 1);
	cairo_surface_t *is = app_icon(64);
	unsigned long *dd = malloc((2 + 64 * 64) * sizeof(unsigned long));
	dd[0] = 64; dd[1] = 64;
	unsigned *px = (unsigned *)cairo_image_surface_get_data(is);
	for (int i = 0; i < 64 * 64; i++) dd[2 + i] = px[i];
	XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_ICON", False), XA_CARDINAL, 32, PropModeReplace, (unsigned char *)dd, 2 + 64 * 64);
	free(dd);
	cairo_surface_destroy(is);
	cur_arrow = XCreateFontCursor(dpy, XC_left_ptr);
	cur_text = XCreateFontCursor(dpy, XC_xterm);
	cur_hand = XCreateFontCursor(dpy, XC_hand2);
	cur_move = XCreateFontCursor(dpy, XC_fleur);
	cur_resize = XCreateFontCursor(dpy, XC_sb_h_double_arrow);
	cur_cross = XCreateFontCursor(dpy, XC_crosshair);
	cur_corner = XCreateFontCursor(dpy, XC_bottom_right_corner);
	cur_now = cur_arrow;
	if (!new_window && !find_owner()) XChangeProperty(dpy, pm_root, a_owner, XA_WINDOW, 32, PropModeReplace, (unsigned char *)&win, 1);
	atexit(cleanup);
	pm_xim_attach(dpy, &xim, &xic, win);
	for (int i = 0; i < npaths; i++) doc_open(paths[i], i == 0);
	set_title();
	pm_conf_watch(dpy);
	XMapWindow(dpy, win);

loop:;
	int xfd = dpy ? ConnectionNumber(dpy) : -1;
	for (;;) {
		if (wl) {
			/* 原生：事件處理跟 X 版共用（轉成 XEvent）；背景執行緒的 wake_fd、單一視窗的 socket 也在 pmwl_next 裡等 */
			long now = pm_now_ms();
			long wait = toast_until > now ? toast_until - now + 5 : -1;
			PmwEvent pe;
			int got = pmwl_next(&pe, wait);
			while (got) {
				XEvent ev;
				switch (pe.type) {
				case PMW_FD:
					if (pe.x == srv_fd) { wl_accept(); set_title(); dirty = 1; }
					else { char b[256]; while (read(wake_fd[0], b, sizeof b) > 0) {} take_results(); }
					break;
				case PMW_CONF: {
					unsigned accent = (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16);
					pm_set_theme(pm_conf_int("appearance.dark", 0), accent);
					colors();
					dirty = 1;
					break;
				}
				case PMW_DND_DROP: {   /* 拖進來的 PDF：每個開一個分頁 */
					char **dropped;
					int nd = pmwl_dnd_files(&dropped);
					for (int i = 0; i < nd; i++) doc_open(dropped[i], i == nd - 1);
					if (nd > 0) { pm_dnd_free(dropped, nd); set_title(); dirty = 1; }
					break;
				}
				case PMW_SCROLL_FINE: {
					Doc *d = D;
					double dy = pe.h / 256.0, dx = pe.w / 256.0;   /* 像素；滾輪一格 15 */
					int sw = side_now();
					if (d && d->npages && !show_props && !show_print && !show_link && !d->pm->need_password && !new_card() && panel != P_ORGANIZE &&
					    pe.x > sw && pe.y > top_h()) {
						if (pe.state & ControlMask) { d->fit = 0; set_zoom(d, d->zoom * pow(1.1, -dy / 15.0), pe.x, pe.y); }
						else { d->sy += dy * 70.0 / 15.0; d->sx += dx * 60.0 / 15.0; }
						clamp_scroll(d);
						schedule();
						dirty = 1;
					} else {   /* 其他區域（側欄、整理頁面…）：累積到一格再當一般滾輪處理 */
						static double acc;
						acc += dy;
						while (fabs(acc) >= 15) {
							PmwEvent sp = pe;
							sp.type = PMW_SCROLL; sp.button = acc < 0 ? 4 : 5;
							acc += acc < 0 ? 15 : -15;
							if (pmwl_to_xevent(&sp, &ev)) dispatch(&ev);
						}
					}
					break;
				}
				default:
					if (pmwl_to_xevent(&pe, &ev)) dispatch(&ev);
				}
				got = pmwl_next(&pe, 0);
			}
			if (dirty) { draw(); dirty = 0; }
			if (toast_until && pm_now_ms() >= toast_until) { toast_until = 0; dirty = 1; }
			continue;
		}
		while (XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			if (XFilterEvent(&ev, None)) continue;
			dispatch(&ev);
		}
		if (dirty) { draw(); dirty = 0; }
		fd_set fds;
		FD_ZERO(&fds);
		FD_SET(xfd, &fds);
		FD_SET(wake_fd[0], &fds);
		long now = pm_now_ms(), wait = -1;
		if (toast_until > now) wait = toast_until - now + 5;
		struct timeval tv = { wait / 1000, (wait % 1000) * 1000 };
		int r = select(MAX(xfd, wake_fd[0]) + 1, &fds, NULL, NULL, wait >= 0 ? &tv : NULL);
		if (r > 0 && FD_ISSET(wake_fd[0], &fds)) {
			char b[256];
			while (read(wake_fd[0], b, sizeof b) > 0) {}
			take_results();
		}
		if (toast_until && pm_now_ms() >= toast_until) { toast_until = 0; dirty = 1; }
	}
}
