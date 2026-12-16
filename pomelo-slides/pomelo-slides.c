/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-slides — Pomelo 簡報
 *
 * 開啟、編輯、存檔 .pptx（PowerPoint）與 .odp（OpenDocument Presentation）。簡報模型、檔案格式
 * 都是自己寫的（見 slide.h / pptx.h / odp.h），不依賴 LibreOffice 或其他外部程式。
 *
 * 用法：pomelo-slides [檔案]
 * 快捷鍵：Ctrl+N 新簡報、Ctrl+O 開啟、Ctrl+S 儲存、Ctrl+Shift+S 另存新檔、
 *   Ctrl+Z/Y 復原／重做、Ctrl+B/I/U 粗體／斜體／底線、Delete 刪除選取的物件、
 *   方向鍵移動選取的物件（Shift 加大步幅）、F5 開始播放、Esc 離開播放、
 *   播放時方向鍵／空白鍵／點一下換下一張、←／Backspace 換上一張。
 *
 * 「設計」：12 個內建設計主題（背景與裝飾圖形、標題投影片與內容投影片各自的版面、字型、配色），
 * 主題庫可以預覽，點一下套用到整份簡報、按右鍵只套用到目前這張；新增的投影片跟著目前的主題
 * （見 design.h）。新增投影片可以選版面：標題投影片、標題及內容、兩欄內容、只有標題、空白。
 * 縮圖側欄、編輯區、投影片總覽都有右鍵選單；物件可以剪下／複製／貼上／再製（Ctrl+X／C／V／D）、
 * 移到最上層／最下層；Ctrl+M 新增投影片。文字方塊太長會自動折行。「格式」選單可以設定
 * 投影片轉場（淡入淡出／橫向推入／擦除）跟物件進場動畫（淡入／由左飛入／由下飛入），
 * 播放跟預覽時都看得到；每張投影片可以打備忘稿（畫面下方那一欄，「投影片」選單可以關掉）；
 * 「投影片」選單的「投影片總覽」可以切換成縮圖總覽模式，雙擊跳回編輯；「預覽播放…」用視窗
 * 大小（不是全螢幕）先看一次效果。播放（F5）如果偵測到兩個以上螢幕，會自動開簡報者模式：
 * 觀眾螢幕全螢幕只顯示投影片，另一個螢幕顯示目前／下一張縮圖、備忘稿、張數、經過時間。
 *
 * 已知限制：沒有母片／版面配置可以自訂（存檔會寫出最小合法的母片）、沒有表格、圖表；
 * 文字方塊只有一種格式套用在整個方塊，不能同一方塊內不同文字不同格式；形狀不能旋轉、
 * 不能群組、不能用滑鼠拖曳調整順序以外的排列（上移一層／下移一層）；投影片總覽模式不能
 * 拖曳排序（排序請用左側縮圖側欄）；物件進場動畫播放時機固定是投影片出現時全部一起播放，
 * 不支援依點擊順序逐一播放；物件的剪貼簿只在這個程式裡（不能貼到別的程式）；
 * 插入圖片只認得 PNG／JPEG；簡報者模式的雙螢幕畫面配置是自動決定、不能手動指定哪個螢幕
 * 當觀眾畫面。
 */
#define _GNU_SOURCE
#include "slide.h"
#include "design.h"
#include "pptx.h"
#include "odp.h"
#include <pomelo.h>
#include <pomelo-wl.h>
#include <pomelo-dnd.h>
#include <pomelo-widgets.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include <math.h>
#include <sys/select.h>

#define MENU_H 30
#define TOOL_H 40
#define TOP_H (MENU_H + TOOL_H)
#define SIDE_W 170
#define THUMB_H 110
#define THUMB_GAP 10
#define SIDE_TOP (THUMB_GAP + 12)   /* 第一張縮圖上面留位置給編號 */
#define MAX_UNDO 60
#define UNDO_BYTES (16 * 1024 * 1024)
#define HANDLE 7

#define CURSLIDE (&pres->slide[pres->cur_slide])

/* ------------------------------------------------------------------ */
/* 全域狀態                                                              */
/* ------------------------------------------------------------------ */

static Presentation *pres;
static char cur_path[PATH_MAX];
static int cur_is_pptx;      /* 目前檔案是不是 .pptx（否則是 .odp）；新檔預設存成 .odp */
static int modified;
static Window win;
static PmWl *wl;    /* 原生 Wayland 的視窗（NULL＝X11） */
static PmWl *pwl;   /* 原生：簡報者畫面（雙螢幕播放時） */
static int ww = 980, wh = 680;
static double side_scroll;

static int sel_shape = -1;     /* 目前選取的物件索引（-1 = 沒選） */
static int editing_shape = -1;  /* 正在編輯文字的物件索引（-1 = 沒在編輯） */
static int edit_pos;

static int drag_mode;          /* 0=無 1=移動物件 2=調整大小 3=拖曳投影片排序 */
static int drag_handle;        /* drag_mode==2 時：0=左上 1=右上 2=左下 3=右下 */
static double drag_start_x, drag_start_y;
static double drag_orig_x, drag_orig_y, drag_orig_w, drag_orig_h;
static int drag_slide_from = -1, drag_slide_over = -1;
static int suppress_click;      /* 拖曳過（移動夠遠）就不要在放開時又觸發選取／進入編輯 */

static long cursor_blink_at;
static int cursor_visible = 1;

static Presentation *undo_stack[MAX_UNDO], *redo_stack[MAX_UNDO];
static int undo_slide[MAX_UNDO], undo_sel[MAX_UNDO];
static int redo_slide[MAX_UNDO], redo_sel[MAX_UNDO];
static int nundo, nredo;
static size_t undo_bytes;

#define NMENU 6
static Rect menu_r[NMENU];
static int hover_menu = -1;

static int presenting;         /* 正在全螢幕播放 */
static int view_sorter;         /* 投影片總覽模式（不是編輯中的單張畫面） */
static int view_design;         /* 設計主題庫（佔編輯區，點一下套用） */
static double design_scroll;
static int show_notes = 1;      /* 畫面下方要不要顯示備忘稿欄 */
/* 縮放：0＝符合視窗（預設），其他是比例（1＝100%）；放大到比畫面大時可以捲動（pan_x／pan_y） */
static double slide_zoom, pan_x, pan_y;
static PmZoomBar zoombar = { .lo = 0.25, .hi = 4.0 };
static int slider_drag;
static int editing_notes;        /* 正在編輯目前這張投影片的備忘稿（鍵盤輸入都進備忘稿，不是物件） */
#define NOTES_H 70
#define STATUS_H 26   /* 最下面的狀態列：第幾張、備忘稿、檢視方式、縮放 */

static cairo_surface_t *(*app_icon)(int);

static void set_title(void);
static void draw(void);
static void end_text_edit(void);

/* ------------------------------------------------------------------ */
/* 小工具                                                               */
/* ------------------------------------------------------------------ */

static long now_ms(void) { return pm_now_ms(); }

static int is_pptx_path(const char *path)
{
	const char *ext = strrchr(path, '.');
	return ext && !strcasecmp(ext, ".pptx");
}

static Shape *sel_shape_ptr(void) { return (sel_shape >= 0 && sel_shape < CURSLIDE->nshape) ? &CURSLIDE->shape[sel_shape] : NULL; }

/* 圖片物件只存原始檔案位元組（見 slide.h），畫面上每次要畫才解碼成 cairo surface；
 * 不額外快取（避免在格式無關的 slide.h 裡加 cairo 的型別），用完要 cairo_surface_destroy。 */
typedef struct { const unsigned char *p; size_t n, off; } MemRd;
static cairo_status_t mem_read_cb(void *cl, unsigned char *data, unsigned int len)
{
	MemRd *m = cl;
	if (m->off + len > m->n) return CAIRO_STATUS_READ_ERROR;
	memcpy(data, m->p + m->off, len);
	m->off += len;
	return CAIRO_STATUS_SUCCESS;
}
static cairo_surface_t *decode_shape_image(const Shape *sh)
{
	if (sh->kind != SHAPE_IMAGE || !sh->img_data) return NULL;
	if (sh->img_is_png) {
		MemRd m = { sh->img_data, sh->img_len, 0 };
		cairo_surface_t *s = cairo_image_surface_create_from_png_stream(mem_read_cb, &m);
		if (s && cairo_surface_status(s) == CAIRO_STATUS_SUCCESS) return s;
		if (s) cairo_surface_destroy(s);
		return NULL;
	}
	return pm_image_jpeg_mem(sh->img_data, sh->img_len, 0);
}

/* ------------------------------------------------------------------ */
/* 復原／重做：整份簡報快照                                                */
/* ------------------------------------------------------------------ */

static void undo_drop_oldest(Presentation **stack, int *n, size_t *bytes)
{
	if (bytes) *bytes -= pres_size_estimate(stack[0]);
	pres_free(stack[0]);
	memmove(stack, stack + 1, (size_t)(*n - 1) * sizeof(Presentation *));
	(*n)--;
}

static void clear_redo(void) { for (int i = 0; i < nredo; i++) pres_free(redo_stack[i]); nredo = 0; }

static void push_undo(void)
{
	if (nundo == MAX_UNDO) {
		undo_drop_oldest(undo_stack, &nundo, &undo_bytes);
		memmove(undo_slide, undo_slide + 1, (size_t)(MAX_UNDO - 1) * sizeof(int));
		memmove(undo_sel, undo_sel + 1, (size_t)(MAX_UNDO - 1) * sizeof(int));
	}
	undo_stack[nundo] = pres_clone(pres);
	undo_slide[nundo] = pres->cur_slide; undo_sel[nundo] = sel_shape;
	undo_bytes += pres_size_estimate(undo_stack[nundo]);
	nundo++;
	while (undo_bytes > UNDO_BYTES && nundo > 1) {
		undo_drop_oldest(undo_stack, &nundo, &undo_bytes);
		memmove(undo_slide, undo_slide + 1, (size_t)nundo * sizeof(int));
		memmove(undo_sel, undo_sel + 1, (size_t)nundo * sizeof(int));
	}
	clear_redo();
}

static void set_modified(void) { modified = 1; }

static void do_undo(void)
{
	if (!nundo) return;
	end_text_edit();
	if (nredo == MAX_UNDO) undo_drop_oldest(redo_stack, &nredo, NULL);
	redo_stack[nredo] = pres_clone(pres);
	redo_slide[nredo] = pres->cur_slide; redo_sel[nredo] = sel_shape;
	nredo++;
	pres_free(pres);
	nundo--;
	pres = undo_stack[nundo];
	pres->cur_slide = undo_slide[nundo]; sel_shape = undo_sel[nundo];
	undo_bytes -= pres_size_estimate(pres);
	set_modified();
}

static void do_redo(void)
{
	if (!nredo) return;
	end_text_edit();
	if (nundo == MAX_UNDO) undo_drop_oldest(undo_stack, &nundo, &undo_bytes);
	undo_stack[nundo] = pres_clone(pres);
	undo_slide[nundo] = pres->cur_slide; undo_sel[nundo] = sel_shape;
	undo_bytes += pres_size_estimate(undo_stack[nundo]);
	nundo++;
	pres_free(pres);
	nredo--;
	pres = redo_stack[nredo];
	pres->cur_slide = redo_slide[nredo]; sel_shape = redo_sel[nredo];
	set_modified();
}

static void reset_undo(void)
{
	for (int i = 0; i < nundo; i++) pres_free(undo_stack[i]);
	nundo = 0; undo_bytes = 0;
	clear_redo();
}

/* ------------------------------------------------------------------ */
/* 文字編輯（直接改 shape->text，不用另外的緩衝區；開始編輯時先存一次復原點）      */
/* ------------------------------------------------------------------ */

static void start_text_edit(int idx)
{
	Shape *sh = &CURSLIDE->shape[idx];
	if (sh->kind != SHAPE_TEXT) return;
	push_undo();
	sel_shape = idx;
	editing_shape = idx;
	edit_pos = (int)strlen(sh->text ? sh->text : "");
}

static void end_text_edit(void) { editing_shape = -1; }

static void edit_insert(const char *s, size_t n)
{
	Shape *sh = sel_shape_ptr();
	if (!sh || !sh->text) return;
	size_t cur = strlen(sh->text);
	sh->text = realloc(sh->text, cur + n + 1);
	memmove(sh->text + edit_pos + n, sh->text + edit_pos, cur - (size_t)edit_pos + 1);
	memcpy(sh->text + edit_pos, s, n);
	edit_pos += (int)n;
	set_modified();
}

static void edit_backspace(void)
{
	Shape *sh = sel_shape_ptr();
	if (!sh || !sh->text || edit_pos <= 0) return;
	int off = edit_pos - 1;
	while (off > 0 && ((unsigned char)sh->text[off] & 0xc0) == 0x80) off--;
	memmove(sh->text + off, sh->text + edit_pos, strlen(sh->text + edit_pos) + 1);
	edit_pos = off;
	set_modified();
}

static void edit_delete_fwd(void)
{
	Shape *sh = sel_shape_ptr();
	if (!sh || !sh->text) return;
	int len = (int)strlen(sh->text);
	if (edit_pos >= len) return;
	int off = edit_pos + 1;
	while (off < len && ((unsigned char)sh->text[off] & 0xc0) == 0x80) off++;
	memmove(sh->text + edit_pos, sh->text + off, (size_t)(len - off) + 1);
	set_modified();
}

static void edit_move(int dir)
{
	Shape *sh = sel_shape_ptr();
	if (!sh || !sh->text) return;
	int len = (int)strlen(sh->text);
	if (dir < 0) { if (edit_pos <= 0) return; edit_pos--; while (edit_pos > 0 && ((unsigned char)sh->text[edit_pos] & 0xc0) == 0x80) edit_pos--; }
	else { if (edit_pos >= len) return; edit_pos++; while (edit_pos < len && ((unsigned char)sh->text[edit_pos] & 0xc0) == 0x80) edit_pos++; }
}

/* ------------------------------------------------------------------ */
/* 備忘稿編輯（跟上面文字方塊編輯同一招，但改 Slide->notes，游標固定在文字最後面，
 * 不支援左右移動——備忘稿通常是整段整段寫，夠用，真的要改中間可以刪掉重打） */
/* ------------------------------------------------------------------ */

static int notes_edit_pos;

static void start_notes_edit(void)
{
	push_undo();
	if (!CURSLIDE->notes) CURSLIDE->notes = strdup("");
	editing_notes = 1;
	sel_shape = -1;
	notes_edit_pos = (int)strlen(CURSLIDE->notes);
}

static void end_notes_edit(void) { editing_notes = 0; }

static void notes_insert(const char *s, size_t n)
{
	Slide *sl = CURSLIDE;
	if (!sl->notes) sl->notes = strdup("");
	size_t cur = strlen(sl->notes);
	if (notes_edit_pos < 0 || (size_t)notes_edit_pos > cur) notes_edit_pos = (int)cur;   /* 換過投影片後位置可能已經過期 */
	sl->notes = realloc(sl->notes, cur + n + 1);
	memmove(sl->notes + notes_edit_pos + n, sl->notes + notes_edit_pos, cur - (size_t)notes_edit_pos + 1);
	memcpy(sl->notes + notes_edit_pos, s, n);
	notes_edit_pos += (int)n;
	set_modified();
}

static void notes_backspace(void)
{
	Slide *sl = CURSLIDE;
	if (!sl->notes) return;
	size_t cur = strlen(sl->notes);
	if (notes_edit_pos < 0 || (size_t)notes_edit_pos > cur) notes_edit_pos = (int)cur;
	if (notes_edit_pos <= 0) return;
	int off = notes_edit_pos - 1;
	while (off > 0 && ((unsigned char)sl->notes[off] & 0xc0) == 0x80) off--;
	memmove(sl->notes + off, sl->notes + notes_edit_pos, strlen(sl->notes + notes_edit_pos) + 1);
	notes_edit_pos = off;
	set_modified();
}

/* ------------------------------------------------------------------ */
/* 物件：新增、刪除、格式                                                  */
/* ------------------------------------------------------------------ */

static void add_shape(ShapeKind kind)
{
	end_text_edit();
	push_undo();
	Shape *sh = slide_add_shape(CURSLIDE, kind);
	const SlideDesign *d = design_of(CURSLIDE);
	if (kind == SHAPE_RECT || kind == SHAPE_OVAL) sh->fill_color = d->accent;
	if (kind == SHAPE_TEXT && d != &design_plain) {
		snprintf(sh->style.font, sizeof sh->style.font, "%s", d->body_font);
		sh->style.color = CURSLIDE->design_role == DESIGN_COVER ? d->cover_sub : d->body;
	}
	sel_shape = CURSLIDE->nshape - 1;
	set_modified();
	if (kind == SHAPE_TEXT) start_text_edit(sel_shape);
}

static void add_image(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) return;
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	if (len <= 0) { fclose(f); return; }
	fseek(f, 0, SEEK_SET);
	unsigned char *data = malloc((size_t)len);
	size_t rd = fread(data, 1, (size_t)len, f);
	fclose(f);
	if (rd != (size_t)len) { free(data); return; }
	int is_png = len >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G';
	int is_jpeg = len >= 3 && data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff;
	if (!is_png && !is_jpeg) { free(data); return; }
	cairo_surface_t *s = pm_image_load(path);
	if (!s) { free(data); return; }
	int pw = cairo_image_surface_get_width(s), ph = cairo_image_surface_get_height(s);
	cairo_surface_destroy(s);
	push_undo();
	Shape *sh = slide_add_shape(CURSLIDE, SHAPE_IMAGE);
	sh->img_data = data; sh->img_len = (size_t)len; sh->img_is_png = is_png;
	sh->img_pw = pw; sh->img_ph = ph;
	double maxw = pres->page_w * 0.4, maxh = pres->page_h * 0.4;
	double scale = fmin(maxw / pw, maxh / ph);
	if (scale > 1) scale = 1;
	sh->w = pw * scale; sh->h = ph * scale;
	sh->x = (pres->page_w - sh->w) / 2; sh->y = (pres->page_h - sh->h) / 2;
	sel_shape = CURSLIDE->nshape - 1;
	set_modified();
}

static void delete_selected(void)
{
	if (sel_shape < 0) return;
	end_text_edit();
	push_undo();
	slide_delete_shape(CURSLIDE, sel_shape);
	sel_shape = -1;
	set_modified();
}

/* ---- 物件的剪貼簿（只在這個程式裡）、再製、上下層 ---- */
static Shape clip_shape;
static int has_clip;

static void copy_selected(void)
{
	Shape *sh = sel_shape_ptr();
	if (!sh) return;
	if (has_clip) shape_clear(&clip_shape);
	shape_copy_into(&clip_shape, sh);
	clip_shape.role = ROLE_NONE;   /* 貼上的是一般文字方塊，換主題時不會被當成標題搬走 */
	clip_shape.tag[0] = 0;
	has_clip = 1;
}

static void paste_shape(const Shape *src, double dx)
{
	end_text_edit();
	push_undo();
	Shape *sh = slide_add_shape(CURSLIDE, src->kind);
	shape_clear(sh);
	shape_copy_into(sh, src);
	sh->x += dx; sh->y += dx;
	sel_shape = CURSLIDE->nshape - 1;
	set_modified();
}

static void paste_clip(void)
{
	if (!has_clip) return;
	/* 同一張連續貼上時一個一個錯開 */
	int same = 0;
	for (int i = 0; i < CURSLIDE->nshape; i++) {
		const Shape *o = &CURSLIDE->shape[i];
		if (o->kind == clip_shape.kind && fabs(o->x - clip_shape.x) < 0.5 && fabs(o->y - clip_shape.y) < 0.5) same = 1;
	}
	if (same) { clip_shape.x += 16; clip_shape.y += 16; }
	paste_shape(&clip_shape, 0);
}

static void dup_selected(void)
{
	Shape *sh = sel_shape_ptr();
	if (!sh) return;
	Shape tmp;
	shape_copy_into(&tmp, sh);
	tmp.role = ROLE_NONE;
	tmp.tag[0] = 0;
	paste_shape(&tmp, 16);
	shape_clear(&tmp);
}

static void restack_selected(int front)
{
	Shape *sh = sel_shape_ptr();
	if (!sh) return;
	end_text_edit();
	push_undo();
	Slide *s = CURSLIDE;
	Shape tmp = *sh;
	int i = sel_shape;
	if (front) { memmove(&s->shape[i], &s->shape[i + 1], (size_t)(s->nshape - i - 1) * sizeof(Shape)); s->shape[s->nshape - 1] = tmp; sel_shape = s->nshape - 1; }
	else { memmove(&s->shape[1], &s->shape[0], (size_t)i * sizeof(Shape)); s->shape[0] = tmp; sel_shape = 0; }
	set_modified();
}

typedef void (*StyleFn)(Shape *, void *);

static void apply_style(StyleFn fn, void *ctx)
{
	Shape *sh = sel_shape_ptr();
	if (!sh) return;
	push_undo();
	fn(sh, ctx);
	set_modified();
}

static void fn_toggle_bold(Shape *sh, void *ctx) { (void)ctx; if (sh->kind == SHAPE_TEXT) sh->style.bold = !sh->style.bold; }
static void fn_toggle_italic(Shape *sh, void *ctx) { (void)ctx; if (sh->kind == SHAPE_TEXT) sh->style.italic = !sh->style.italic; }
static void fn_toggle_underline(Shape *sh, void *ctx) { (void)ctx; if (sh->kind == SHAPE_TEXT) sh->style.underline = !sh->style.underline; }
static void fn_set_color(Shape *sh, void *ctx) { if (sh->kind == SHAPE_TEXT) sh->style.color = *(unsigned *)ctx; }
static void fn_set_fill(Shape *sh, void *ctx) { sh->fill_color = *(unsigned *)ctx; }
static void fn_set_line(Shape *sh, void *ctx) { sh->line_color = *(unsigned *)ctx; }
static void fn_set_font(Shape *sh, void *ctx) { if (sh->kind == SHAPE_TEXT) snprintf(sh->style.font, sizeof sh->style.font, "%s", (const char *)ctx); }
static void fn_set_size(Shape *sh, void *ctx) { if (sh->kind == SHAPE_TEXT) sh->style.size = *(double *)ctx; }
static void fn_set_align(Shape *sh, void *ctx) { if (sh->kind == SHAPE_TEXT) sh->style.align = *(SAlign *)ctx; }

static void set_align(SAlign a) { apply_style(fn_set_align, &a); }

/* ------------------------------------------------------------------ */
/* 投影片：新增、刪除、排序、背景                                            */
/* ------------------------------------------------------------------ */

enum { LAYOUT_TITLE, LAYOUT_TITLE_CONTENT, LAYOUT_TWO_CONTENT, LAYOUT_TITLE_ONLY, LAYOUT_BLANK, N_LAYOUTS };
static const char *LAYOUT_NAMES[N_LAYOUTS] = { N_("標題投影片"), N_("標題及內容"), N_("兩欄內容"), N_("只有標題"), N_("空白") };
static int dlg_layout;

static void add_placeholder(Slide *s, const SlideDesign *d, int cover, int role, const char *text, const DBox *box)
{
	Shape *sh = slide_add_shape(s, SHAPE_TEXT);
	free(sh->text);
	sh->text = strdup(text);
	sh->role = role;
	design_style_text(sh, d, cover, pres->page_w, pres->page_h, 1, box);
}

/* 照設計主題 d 的版面放好標題、內文 */
static void layout_slide(Slide *s, int layout, const SlideDesign *d)
{
	int cover = layout == LAYOUT_TITLE;
	snprintf(s->design, sizeof s->design, "%s", d->id);
	s->design_role = cover ? DESIGN_COVER : DESIGN_CONTENT;
	if (layout == LAYOUT_BLANK) return;
	add_placeholder(s, d, cover, ROLE_TITLE, _("在這裡輸入標題"), NULL);
	if (layout == LAYOUT_TITLE) add_placeholder(s, d, 1, ROLE_SUBTITLE, _("在這裡輸入副標題"), NULL);
	else if (layout == LAYOUT_TITLE_CONTENT) add_placeholder(s, d, 0, ROLE_BODY, _("在這裡輸入內文"), NULL);
	else if (layout == LAYOUT_TWO_CONTENT) {
		DBox b = d->body_box;
		b.w = (b.w - 0.04) / 2;
		add_placeholder(s, d, 0, ROLE_BODY, _("在這裡輸入內文"), &b);
		b.x += b.w + 0.04;
		add_placeholder(s, d, 0, ROLE_BODY, _("在這裡輸入內文"), &b);
	}
}

static void do_new_slide(int layout)
{
	end_text_edit();
	push_undo();
	const SlideDesign *d = design_of(CURSLIDE);   /* 新投影片跟著目前這張的主題 */
	int idx = pres_insert_slide(pres, pres->cur_slide + 1);
	layout_slide(&pres->slide[idx], layout, d);
	pres->cur_slide = idx;
	sel_shape = -1;
	set_modified();
}

static void do_dup_slide(void)
{
	end_text_edit();
	push_undo();
	int src = pres->cur_slide;
	int idx = pres_insert_slide(pres, src + 1);
	Slide copy;
	slide_copy_into(&copy, &pres->slide[src]);
	pres->slide[idx] = copy;
	pres->cur_slide = idx;
	sel_shape = -1;
	set_modified();
}

static void do_move_slide(int dir)
{
	int to = pres->cur_slide + dir;
	if (to < 0 || to >= pres->nslide) return;
	end_text_edit();
	push_undo();
	pres_move_slide(pres, pres->cur_slide, to);
	pres->cur_slide = to;
	set_modified();
}

static void do_delete_slide(void)
{
	end_text_edit();
	push_undo();
	pres_delete_slide(pres, pres->cur_slide);
	sel_shape = -1;
	set_modified();
}

static void switch_slide(int idx)
{
	if (idx < 0 || idx >= pres->nslide) return;
	end_text_edit();
	end_notes_edit();
	pres->cur_slide = idx;
	sel_shape = -1;
}

/* ------------------------------------------------------------------ */
/* 檔案 I/O                                                             */
/* ------------------------------------------------------------------ */

static void load_file(const char *path)
{
	Presentation *np = is_pptx_path(path) ? pptx_read(path) : odp_read(path);
	if (!np) return;
	design_import(np);
	pres_free(pres);
	pres = np;
	cur_is_pptx = is_pptx_path(path);
	snprintf(cur_path, sizeof cur_path, "%s", path);
	sel_shape = -1;
	editing_shape = -1;
	modified = 0;
	reset_undo();
	set_title();
}

static int save_file(const char *path, int as_pptx)
{
	Presentation *x = design_export(pres);   /* 設計主題的背景畫成圖放在最底層，別的程式打開也一樣 */
	int ok = as_pptx ? pptx_write(x, path) : odp_write(x, path);
	pres_free(x);
	if (ok) { snprintf(cur_path, sizeof cur_path, "%s", path); cur_is_pptx = as_pptx; modified = 0; set_title(); }
	return ok;
}

static void new_presentation(void)
{
	pres_free(pres);
	pres = pres_new();
	layout_slide(&pres->slide[0], LAYOUT_TITLE, &design_plain);
	cur_path[0] = 0;
	cur_is_pptx = 0;
	sel_shape = -1;
	editing_shape = -1;
	modified = 0;
	reset_undo();
	set_title();
}

static void set_title(void)
{
	char t[PATH_MAX + 32];
	const char *name = cur_path[0] ? strrchr(cur_path, '/') : NULL;
	name = name ? name + 1 : (cur_path[0] ? cur_path : _("未命名簡報"));
	snprintf(t, sizeof t, "%s%s — %s", modified ? "• " : "", name, _("簡報"));
	if (wl) { pmwl_set_title(wl, t); return; }
	XStoreName(dpy, win, t);
	static Atom a_netname;
	if (!a_netname) a_netname = XInternAtom(dpy, "_NET_WM_NAME", False);
	Atom a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
	XChangeProperty(dpy, win, a_netname, a_utf8, 8, PropModeReplace, (unsigned char *)t, (int)strlen(t));
}

/* ------------------------------------------------------------------ */
/* 小對話框（跟 pomelo-sheet 同一招：借用 libpomelo 的設定元件開一個小視窗）         */
/* ------------------------------------------------------------------ */

static PmUI *dlg_ui;
static int dlg_result;
static char dlg_path[PATH_MAX];
static unsigned dlg_color;
static double dlg_size;
static char dlg_message[256];
static int dlg_mode;
static int dlg_choice;
/* 3=文字顏色 4=外框顏色 5=填滿顏色 6=投影片背景色 7=字型大小 9=訊息 10=新增投影片版面 11=投影片轉場
 * 12=物件進場動畫（開啟、另存新檔、插入圖片改用 pm_file_dialog，確認關閉改用 pm_ask）*/

static void dlg_close(PmUI *u) { pm_ui_close(u); }

static void dlg_build(PmUI *u)
{
	dlg_ui = u;
	if (u->key == XK_Escape) { u->key = 0; dlg_result = 0; dlg_close(u); return; }
	if (dlg_mode >= 3 && dlg_mode <= 6) {
		static const char *titles[] = { N_("文字顏色"), N_("外框顏色"), N_("填滿顏色"), N_("投影片背景色") };
		pm_ui_title(u, _(titles[dlg_mode - 3]), NULL);
		pm_ui_group(u, NULL);
		static const unsigned swatches[] = { 0x000000, 0x5a5a5e, 0xd70015, 0xff9500, 0xffcc00, 0x34c759, 0x0a84ff, 0x5e5ce6, 0xaf52de, 0xffffff };
		int idx = 0;
		for (size_t i = 0; i < LEN(swatches); i++) if (swatches[i] == dlg_color) idx = (int)i;
		if (pm_ui_swatches(u, _("顏色"), swatches, (int)LEN(swatches), &idx)) { dlg_color = swatches[idx]; dlg_result = 1; dlg_close(u); }
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		if (dlg_mode != 3 && pm_ui_button(u, "", _("無"))) { dlg_result = 2; dlg_close(u); }
		if (pm_ui_button(u, "", _("取消"))) { dlg_result = 0; dlg_close(u); }
		pm_ui_end(u);
	} else if (dlg_mode == 7) {
		pm_ui_title(u, _("字型大小"), NULL);
		pm_ui_group(u, NULL);
		pm_ui_slider(u, _("大小（點）"), &dlg_size, 6, 150);
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, "", _("確定"))) { dlg_result = 1; dlg_close(u); }
		if (pm_ui_button(u, "", _("取消"))) { dlg_result = 0; dlg_close(u); }
		pm_ui_end(u);
	} else if (dlg_mode == 9) {
		pm_ui_title(u, _("訊息"), NULL);
		pm_ui_note(u, dlg_message);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, "", _("好"))) { dlg_result = 1; dlg_close(u); }
		pm_ui_end(u);
	} else if (dlg_mode == 10) {
		pm_ui_title(u, _("新增投影片"), NULL);
		pm_ui_group(u, NULL);
		static const char *layout_opts[N_LAYOUTS];
		for (int i = 0; i < N_LAYOUTS; i++) layout_opts[i] = _(LAYOUT_NAMES[i]);
		pm_ui_choice(u, _("版面"), layout_opts, N_LAYOUTS, &dlg_layout);
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, "", _("新增"))) { dlg_result = 1; dlg_close(u); }
		if (pm_ui_button(u, "", _("取消"))) { dlg_result = 0; dlg_close(u); }
		pm_ui_end(u);
	} else if (dlg_mode == 11 || dlg_mode == 12) {
		pm_ui_title(u, dlg_mode == 11 ? _("投影片轉場") : _("物件進場動畫"), NULL);
		pm_ui_group(u, NULL);
		static const char *trans_opts[4];
		trans_opts[0] = _("無");
		trans_opts[1] = _("淡入淡出");
		trans_opts[2] = dlg_mode == 11 ? _("橫向推入") : _("由左飛入");
		trans_opts[3] = dlg_mode == 11 ? _("擦除") : _("由下飛入");
		pm_ui_choice(u, dlg_mode == 11 ? _("轉場效果") : _("進場效果"), trans_opts, 4, &dlg_choice);
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, "", _("確定"))) { dlg_result = 1; dlg_close(u); }
		if (pm_ui_button(u, "", _("取消"))) { dlg_result = 0; dlg_close(u); }
		pm_ui_end(u);
	}
}

static int dlg_run(int mode, int h)
{
	dlg_mode = mode;
	dlg_result = 0;
	dlg_ui = NULL;
	pm_ui_run(_("簡報"), "pomelo-slides", 460, h, dlg_build, NULL, 0, app_icon);
	if (dlg_ui && dpy) { XDestroyWindow(dpy, dlg_ui->win); if (dpy) XFlush(dpy); }   /* 原生 Wayland 的視窗 pm_ui_run 自己收掉了 */
	return dlg_result;
}

static void say(const char *msg) { snprintf(dlg_message, sizeof dlg_message, "%s", msg); dlg_run(9, 200); }

/* 開啟／另存新檔對話窗一開始的資料夾：目前檔案所在的資料夾，還沒存過就是家目錄 */
static void start_dir(char *dir, size_t n)
{
	snprintf(dir, n, "%s", cur_path[0] ? cur_path : getenv("HOME") ? getenv("HOME") : "/");
	char *slash = cur_path[0] ? strrchr(dir, '/') : NULL;
	if (slash) slash == dir ? (void)(dir[1] = 0) : (void)(*slash = 0);
}

static void do_open_dialog(void)
{
	static const PmFileType types[] = {
		{ "OpenDocument / PowerPoint (.odp, .pptx)", "odp;pptx" }, { "OpenDocument (.odp)", "odp" }, { "PowerPoint (.pptx)", "pptx" },
	};
	char dir[PATH_MAX], path[PATH_MAX];
	start_dir(dir, sizeof dir);
	if (pm_file_dialog(_("開啟"), "pomelo-slides", app_icon, 0, dir, NULL, types, LEN(types), NULL, path, sizeof path))
		load_file(path);
}

static void do_saveas_dialog(void)
{
	/* 存檔格式以檔名的副檔名為準，沒打副檔名才照「類型」選的，對話窗會自動補上 */
	static const PmFileType types[] = { { "OpenDocument (.odp)", "odp" }, { "PowerPoint (.pptx)", "pptx" } };
	char dir[PATH_MAX], path[PATH_MAX], name[256];
	int type = cur_is_pptx;
	start_dir(dir, sizeof dir);
	if (cur_path[0]) snprintf(name, sizeof name, "%s", strrchr(cur_path, '/') ? strrchr(cur_path, '/') + 1 : cur_path);
	else snprintf(name, sizeof name, "%s.%s", _("未命名"), type ? "pptx" : "odp");
	if (!pm_file_dialog(_("另存新檔"), "pomelo-slides", app_icon, 1, dir, name, types, LEN(types), &type, path, sizeof path))
		return;
	if (!save_file(path, type == 1)) say(_("儲存失敗"));
}

static void do_save(void)
{
	if (!cur_path[0]) { do_saveas_dialog(); return; }
	if (!save_file(cur_path, cur_is_pptx)) say(_("儲存失敗"));
}

static void do_insert_image_dialog(void)
{
	static const PmFileType types[] = { { "PNG / JPEG (.png, .jpg)", "png;jpg;jpeg" } };
	if (pm_file_dialog(_("插入圖片"), "pomelo-slides", app_icon, 0, getenv("HOME"), NULL, types, LEN(types), NULL,
	                   dlg_path, sizeof dlg_path)) add_image(dlg_path);
}

static void do_text_color_dialog(void)
{
	Shape *sh = sel_shape_ptr();
	if (!sh || sh->kind != SHAPE_TEXT) return;
	dlg_color = sh->style.color;
	if (dlg_run(3, 300) == 1) apply_style(fn_set_color, &dlg_color);
}

static void do_line_color_dialog(void)
{
	Shape *sh = sel_shape_ptr();
	if (!sh) return;
	dlg_color = sh->line_color != SCOLOR_NONE ? sh->line_color : 0x000000;
	int r = dlg_run(4, 340);
	if (r == 1) apply_style(fn_set_line, &dlg_color);
	else if (r == 2) { unsigned none = SCOLOR_NONE; apply_style(fn_set_line, &none); }
}

static void do_fill_color_dialog(void)
{
	Shape *sh = sel_shape_ptr();
	if (!sh) return;
	dlg_color = sh->fill_color != SCOLOR_NONE ? sh->fill_color : 0x4a90d9;
	int r = dlg_run(5, 340);
	if (r == 1) apply_style(fn_set_fill, &dlg_color);
	else if (r == 2) { unsigned none = SCOLOR_NONE; apply_style(fn_set_fill, &none); }
}

static void do_bg_color_dialog(void)
{
	dlg_color = CURSLIDE->bg_color != SCOLOR_NONE ? CURSLIDE->bg_color : 0xffffff;
	int r = dlg_run(6, 340);
	if (r == 1) { push_undo(); CURSLIDE->bg_color = dlg_color; set_modified(); }
	else if (r == 2) { push_undo(); CURSLIDE->bg_color = SCOLOR_NONE; set_modified(); }
}

static void do_size_dialog(void)
{
	Shape *sh = sel_shape_ptr();
	if (!sh || sh->kind != SHAPE_TEXT) return;
	dlg_size = sh->style.size;
	if (dlg_run(7, 220)) apply_style(fn_set_size, &dlg_size);
}

static void do_new_slide_dialog(void)
{
	dlg_layout = LAYOUT_TITLE_CONTENT;
	if (dlg_run(10, 220)) do_new_slide(dlg_layout);
}

static void do_transition_dialog(void)
{
	dlg_choice = CURSLIDE->transition;
	if (dlg_run(11, 280)) { push_undo(); CURSLIDE->transition = dlg_choice; set_modified(); }
}

static void do_shape_anim_dialog(void)
{
	Shape *sh = sel_shape_ptr();
	if (!sh) return;
	dlg_choice = sh->anim;
	if (dlg_run(12, 280)) { push_undo(); sh->anim = dlg_choice; set_modified(); }
}

/* idx＝slide_designs 的第幾個（-1＝拿掉主題）；slide＝-1 全部投影片 */
static void do_apply_design(int idx, int slide)
{
	if (idx >= N_SLIDE_DESIGNS) return;
	end_text_edit();
	push_undo();
	design_apply(pres, slide, idx < 0 ? NULL : &slide_designs[idx]);
	sel_shape = -1;
	set_modified();
}

static void confirm_close(void)
{
	if (!modified) exit(0);
	/* 常見的詢問對話窗：按鈕橫排靠右，「儲存」是預設（Enter），Esc 或關掉＝取消 */
	const char *name = cur_path[0] ? strrchr(cur_path, '/') : NULL;
	name = name ? name + 1 : (cur_path[0] ? cur_path : _("未命名簡報"));
	char msg[PATH_MAX + 100];
	snprintf(msg, sizeof msg, _("「%s」還沒儲存，要先儲存嗎？"), name);
	const char *btn[3] = { "不要儲存", "取消", "儲存" };
	int r = pm_ask(_("簡報"), "pomelo-slides", app_icon, msg, btn, 3, 2, 1);
	if (r == 2) { do_save(); if (!modified) exit(0); return; }   /* 另存新檔取消了就不結束 */
	if (r == 0) exit(0);
}

/* ------------------------------------------------------------------ */
/* 字型清單                                                              */
/* ------------------------------------------------------------------ */

static const char *FONT_CHOICES[] = {
	N_("（預設）"), "Noto Sans CJK TC", "Noto Serif CJK TC", "DejaVu Sans", "DejaVu Serif", "Liberation Sans", "Liberation Serif", "monospace",
};

static void pick_font(const Arg *a) { const char *f = (const char *)a->s; apply_style(fn_set_font, (void *)(f[0] ? f : "")); }

/* ------------------------------------------------------------------ */
/* 畫面：版面座標                                                          */
/* ------------------------------------------------------------------ */

static double notes_y(void) { return wh - STATUS_H - NOTES_H; }   /* 備忘稿欄的上緣（在狀態列上面） */

static void canvas_rect(double *cx, double *cy, double *cw, double *ch)
{
	double avail_w = ww - SIDE_W, avail_h = wh - TOP_H - STATUS_H - (show_notes && !view_sorter ? NOTES_H : 0);
	double margin = 20;
	avail_w -= margin * 2; avail_h -= margin * 2;
	double scale = fmin(avail_w / pres->page_w, avail_h / pres->page_h);
	if (scale <= 0) scale = 1;
	if (slide_zoom > 0) scale = slide_zoom;
	*cw = pres->page_w * scale;
	*ch = pres->page_h * scale;
	/* 比畫面小就置中，比畫面大就照捲動位置 */
	pan_x = CLAMP(pan_x, 0, MAX(0, *cw - avail_w));
	pan_y = CLAMP(pan_y, 0, MAX(0, *ch - avail_h));
	*cx = SIDE_W + margin + (*cw <= avail_w ? (avail_w - *cw) / 2 : -pan_x);
	*cy = TOP_H + margin + (*ch <= avail_h ? (avail_h - *ch) / 2 : -pan_y);
}

static double cur_zoom(void) { double cx, cy, cw, ch; canvas_rect(&cx, &cy, &cw, &ch); return cw / pres->page_w; }

static void notes_rect(double *nx, double *ny, double *nw, double *nh)
{
	*nx = SIDE_W + 10; *ny = notes_y() + 6; *nw = ww - SIDE_W - 20; *nh = NOTES_H - 12;
}

static void screen_to_slide(double sx, double sy, double *ox, double *oy)
{
	double cx, cy, cw, ch;
	canvas_rect(&cx, &cy, &cw, &ch);
	double scale = cw / pres->page_w;
	*ox = (sx - cx) / scale;
	*oy = (sy - cy) / scale;
}

static int hit_shape(double slide_x, double slide_y)
{
	for (int i = CURSLIDE->nshape - 1; i >= 0; i--) {
		Shape *sh = &CURSLIDE->shape[i];
		if (slide_x >= sh->x && slide_x <= sh->x + sh->w && slide_y >= sh->y && slide_y <= sh->y + sh->h) return i;
	}
	return -1;
}

/* ------------------------------------------------------------------ */
/* 畫面：繪圖                                                             */
/* ------------------------------------------------------------------ */

/* ---- 文字排版：\n 一定換行，太長的自動折行（英文在空白處斷、中日韓每個字都能斷，句讀不放行首）。
 * 寬度用投影片的 pt 量，所以編輯畫面、縮圖、播放的折行位置都一樣。 ---- */

typedef struct { int off, len; } TLine;
#define MAX_TLINES 512

static unsigned utf8_at(const char *s, int *len)
{
	const unsigned char *u = (const unsigned char *)s;
	if (u[0] < 0x80) { *len = 1; return u[0]; }
	if ((u[0] & 0xe0) == 0xc0 && u[1]) { *len = 2; return (u[0] & 0x1fu) << 6 | (u[1] & 0x3fu); }
	if ((u[0] & 0xf0) == 0xe0 && u[1] && u[2]) { *len = 3; return (u[0] & 0x0fu) << 12 | (u[1] & 0x3fu) << 6 | (u[2] & 0x3fu); }
	if ((u[0] & 0xf8) == 0xf0 && u[1] && u[2] && u[3]) { *len = 4; return (u[0] & 0x07u) << 18 | (u[1] & 0x3fu) << 12 | (u[2] & 0x3fu) << 6 | (u[3] & 0x3fu); }
	*len = 1;
	return u[0];
}

static int is_cjk(unsigned c)
{
	return (c >= 0x2e80 && c <= 0x9fff) || (c >= 0xac00 && c <= 0xd7af) || (c >= 0xf900 && c <= 0xfaff) ||
	       (c >= 0xff00 && c <= 0xffef) || (c >= 0x20000 && c <= 0x2fa1f);
}

static int no_line_start(unsigned c)
{
	static const unsigned p[] = { 0xff0c, 0x3002, 0x3001, 0xff1b, 0xff1a, 0xff1f, 0xff01, 0xff09, 0x300d, 0x300f, 0x3011, 0x300b,
	                              0x3009, 0x2026, ',', '.', ';', ':', '!', '?', ')', ']', '}', '%' };
	for (size_t i = 0; i < LEN(p); i++) if (p[i] == c) return 1;
	return 0;
}

/* cr 的字型要先設好；回傳行數（至少一行） */
static int wrap_text(cairo_t *cr, const char *t, double maxw, TLine *out, int max)
{
	int n = 0, i = 0, len = (int)strlen(t);
	while (n < max) {
		int start = i, brk = -1, brk_next = -1;
		double x = 0;
		while (i < len && t[i] != '\n') {
			int cl;
			unsigned c = utf8_at(t + i, &cl);
			char ch[8];
			memcpy(ch, t + i, cl); ch[cl] = 0;
			cairo_text_extents_t e;
			cairo_text_extents(cr, ch, &e);
			if (x + e.x_advance > maxw && i > start && !no_line_start(c)) {
				if (c == ' ') { brk = i; brk_next = i + 1; }
				else if (is_cjk(c)) { brk = i; brk_next = i; }
				break;
			}
			x += e.x_advance;
			if (c == ' ') { brk = i; brk_next = i + 1; }
			else if (is_cjk(c)) { brk = i + cl; brk_next = i + cl; }
			i += cl;
		}
		if (i >= len || t[i] == '\n') {
			out[n++] = (TLine){ start, i - start };
			if (i >= len) break;
			i++;
			continue;
		}
		if (brk > start) { out[n++] = (TLine){ start, brk - start }; i = brk_next; }
		else out[n++] = (TLine){ start, i - start };
	}
	if (!n) out[n++] = (TLine){ 0, 0 };
	return n;
}

static void text_font(cairo_t *cr, const Shape *sh)
{
	cairo_select_font_face(cr, sh->style.font[0] ? sh->style.font : pm_family,
	                       sh->style.italic ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
	                       sh->style.bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, sh->style.size > 1 ? sh->style.size : 1);
	/* 字寬不要對齊像素：不然縮圖、放大縮小時折行的位置會不一樣 */
	static cairo_font_options_t *fo;
	if (!fo) { fo = cairo_font_options_create(); cairo_font_options_set_hint_metrics(fo, CAIRO_HINT_METRICS_OFF); }
	cairo_set_font_options(cr, fo);
}

/* 游標在第幾行：剛好在折行處時算下一行的開頭 */
static int cursor_line(const TLine *l, int n, int pos)
{
	for (int k = 0; k < n; k++) {
		if (pos < l[k].off || pos > l[k].off + l[k].len) continue;
		if (pos == l[k].off + l[k].len && k + 1 < n && l[k + 1].off == pos) continue;
		return k;
	}
	return n - 1;
}

/* 文字方塊：投影片座標乘上 scale 再加 (ox, oy) 就是畫面位置；cursor≥0 時畫出文字游標 */
static void draw_text_shape(cairo_t *cr, const Shape *sh, double ox, double oy, double scale, int cursor)
{
	static TLine lines[MAX_TLINES];
	cairo_save(cr);
	cairo_translate(cr, ox, oy);
	cairo_scale(cr, scale, scale);
	text_font(cr, sh);
	const char *text = sh->text ? sh->text : "";
	int n = wrap_text(cr, text, sh->w, lines, MAX_TLINES);
	cairo_font_extents_t fe;
	cairo_font_extents(cr, &fe);
	double size = sh->style.size, lh = size * 1.3;
	int cl = cursor >= 0 ? cursor_line(lines, n, cursor) : -1;
	pm_rgb(cr, sh->style.color);
	for (int k = 0; k < n; k++) {
		char buf[2048];
		int bl = lines[k].len < (int)sizeof buf - 1 ? lines[k].len : (int)sizeof buf - 1;
		memcpy(buf, text + lines[k].off, bl); buf[bl] = 0;
		cairo_text_extents_t e;
		cairo_text_extents(cr, buf, &e);
		double tw = e.x_advance;
		double tx = sh->style.align == SALIGN_CENTER ? sh->x + (sh->w - tw) / 2.0 : sh->style.align == SALIGN_RIGHT ? sh->x + sh->w - tw : sh->x;
		double by = sh->y + k * lh + lh * 0.75 + (fe.ascent - fe.descent) / 2;
		cairo_move_to(cr, tx, by);
		cairo_show_text(cr, buf);
		if (sh->style.underline) { cairo_rectangle(cr, tx, by + size * 0.12, tw, fmax(size * 0.05, 0.6)); cairo_fill(cr); }
		if (k == cl) {
			int pl = cursor - lines[k].off;
			if (pl > bl) pl = bl;
			char pre[2048];
			memcpy(pre, buf, pl); pre[pl] = 0;
			cairo_text_extents(cr, pre, &e);
			cairo_rectangle(cr, tx + e.x_advance, by - fe.ascent * 0.85, 1.5 / scale, (fe.ascent * 0.85 + fe.descent * 0.6));
			cairo_fill(cr);
		}
	}
	cairo_restore(cr);
}

/* 把一個物件畫出來：投影片座標乘上 scale 再加 (ox, oy)（編輯畫面、縮圖、播放共用） */
static void draw_shape(cairo_t *cr, const Shape *sh, double ox, double oy, double scale, int is_editing)
{
	(void)is_editing;
	double x = ox + sh->x * scale, y = oy + sh->y * scale, w = sh->w * scale, h = sh->h * scale;
	if (sh->kind == SHAPE_RECT) {
		if (sh->fill_color != SCOLOR_NONE) { pm_rgb(cr, sh->fill_color); cairo_rectangle(cr, x, y, w, h); cairo_fill(cr); }
		if (sh->line_color != SCOLOR_NONE) {
			pm_rgb(cr, sh->line_color);
			cairo_set_line_width(cr, fmax(sh->line_width * scale, 0.75));
			cairo_rectangle(cr, x, y, w, h);
			cairo_stroke(cr);
		}
	} else if (sh->kind == SHAPE_OVAL) {
		cairo_save(cr);
		cairo_translate(cr, x + w / 2, y + h / 2);
		cairo_scale(cr, w / 2 > 0 ? w / 2 : 1, h / 2 > 0 ? h / 2 : 1);
		cairo_new_path(cr);
		cairo_arc(cr, 0, 0, 1, 0, 2 * M_PI);
		cairo_restore(cr);
		if (sh->fill_color != SCOLOR_NONE) { pm_rgb(cr, sh->fill_color); cairo_fill_preserve(cr); }
		if (sh->line_color != SCOLOR_NONE) { pm_rgb(cr, sh->line_color); cairo_set_line_width(cr, fmax(sh->line_width * scale, 0.75)); cairo_stroke(cr); }
		else cairo_new_path(cr);
	} else if (sh->kind == SHAPE_LINE) {
		if (sh->line_color != SCOLOR_NONE) {
			pm_rgb(cr, sh->line_color);
			cairo_set_line_width(cr, fmax(sh->line_width * scale, 0.75));
			cairo_move_to(cr, x, y);
			cairo_line_to(cr, x + w, y + h);
			cairo_stroke(cr);
		}
	} else if (sh->kind == SHAPE_IMAGE) {
		cairo_surface_t *img = decode_shape_image(sh);
		if (img) {
			cairo_save(cr);
			cairo_translate(cr, x, y);
			cairo_scale(cr, w / sh->img_pw, h / sh->img_ph);
			cairo_set_source_surface(cr, img, 0, 0);
			cairo_paint(cr);
			cairo_restore(cr);
			cairo_surface_destroy(img);
		} else {
			pm_rgba(cr, 0x888888, 0.3);
			cairo_rectangle(cr, x, y, w, h);
			cairo_fill(cr);
		}
	} else if (sh->kind == SHAPE_TEXT) {
		draw_text_shape(cr, sh, ox, oy, scale, -1);
	}
}

static Rect handle_rects[4];

static void draw_canvas(cairo_t *cr)
{
	double cx, cy, cw, ch;
	canvas_rect(&cx, &cy, &cw, &ch);
	double scale = cw / pres->page_w;

	pm_rgb(cr, T->dim);
	cairo_rectangle(cr, SIDE_W, TOP_H, ww - SIDE_W, wh - TOP_H);
	cairo_fill(cr);

	design_draw_bg(cr, CURSLIDE, pres->page_w, pres->page_h, cx, cy, cw, ch);
	pm_rgba(cr, 0x000000, 0.25);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, cx + 0.5, cy + 0.5, cw - 1, ch - 1);
	cairo_stroke(cr);

	cairo_save(cr);
	cairo_rectangle(cr, cx, cy, cw, ch);
	cairo_clip(cr);
	for (int i = 0; i < CURSLIDE->nshape; i++) {
		Shape *sh = &CURSLIDE->shape[i];
		double x = cx + sh->x * scale, y = cy + sh->y * scale, w = sh->w * scale, h = sh->h * scale;
		if (i == editing_shape) draw_text_shape(cr, sh, cx, cy, scale, cursor_visible ? edit_pos : -1);
		else draw_shape(cr, sh, cx, cy, scale, 0);
		if (i == sel_shape) {
			pm_rgb(cr, 0x0a84ff);
			cairo_set_line_width(cr, 1.5);
			cairo_rectangle(cr, x, y, w, h);
			cairo_stroke(cr);
			double hs = HANDLE;
			double hx[4] = { x, x + w, x, x + w }, hy[4] = { y, y, y + h, y + h };
			for (int k = 0; k < 4; k++) {
				handle_rects[k] = (Rect){ (int)(hx[k] - hs / 2), (int)(hy[k] - hs / 2), (int)hs, (int)hs };
				pm_rgb(cr, 0x0a84ff);
				cairo_rectangle(cr, hx[k] - hs / 2, hy[k] - hs / 2, hs, hs);
				cairo_fill(cr);
			}
		}
	}

	cairo_restore(cr);

	if (show_notes) {
		double nx, ny, nw, nh;
		notes_rect(&nx, &ny, &nw, &nh);
		pm_rgb(cr, T->dock);
		cairo_rectangle(cr, SIDE_W, notes_y(), ww - SIDE_W, NOTES_H);
		cairo_fill(cr);
		pm_rgb(cr, T->sep);
		cairo_rectangle(cr, SIDE_W, notes_y(), ww - SIDE_W, 1);
		cairo_fill(cr);
		pm_font(cr, 11, 0);
		pm_rgb(cr, T->dim);
		pm_text(cr, nx, ny + 10, _("備忘稿"));
		pm_font(cr, 13, 0);
		pm_rgb(cr, T->text);
		const char *notes = CURSLIDE->notes ? CURSLIDE->notes : "";
		cairo_save(cr);
		cairo_rectangle(cr, nx, ny + 16, nw, nh - 16);
		cairo_clip(cr);
		double ty = ny + 16 + 16;
		const char *line = notes;
		int consumed = 0;
		for (;;) {
			const char *nl = strchr(line, '\n');
			size_t n = nl ? (size_t)(nl - line) : strlen(line);
			char buf[1024]; size_t bl = n < sizeof buf - 1 ? n : sizeof buf - 1;
			memcpy(buf, line, bl); buf[bl] = 0;
			pm_text(cr, nx, ty, buf);
			if (editing_notes && cursor_visible && notes_edit_pos >= consumed && notes_edit_pos <= consumed + (int)n) {
				char pre[1024]; size_t pl = (size_t)(notes_edit_pos - consumed); if (pl > bl) pl = bl;
				memcpy(pre, buf, pl); pre[pl] = 0;
				double px = pm_textw(cr, pre);
				cairo_set_line_width(cr, 1);
				cairo_move_to(cr, nx + px, ty - 12);
				cairo_line_to(cr, nx + px, ty + 4);
				cairo_stroke(cr);
			}
			consumed += (int)n + 1;
			ty += 18;
			if (!nl) break;
			line = nl + 1;
		}
		cairo_restore(cr);
		if (editing_notes) { pm_rgb(cr, 0x0a84ff); cairo_set_line_width(cr, 1.5); cairo_rectangle(cr, nx - 4, ny - 2, nw + 8, nh + 4); cairo_stroke(cr); }
	}
}

static Rect thumb_rect[256];
static int nthumb;

static void draw_thumb_slide(cairo_t *cr, const Slide *s, double x, double y, double w, double h)
{
	design_draw_bg(cr, s, pres->page_w, pres->page_h, x, y, w, h);
	double scale = w / pres->page_w;
	cairo_save(cr);
	cairo_rectangle(cr, x, y, w, h);
	cairo_clip(cr);
	for (int i = 0; i < s->nshape; i++) draw_shape(cr, &s->shape[i], x, y, scale, 0);
	cairo_restore(cr);
}

static void draw_sidebar(cairo_t *cr)
{
	pm_rgb(cr, T->bar);
	cairo_rectangle(cr, 0, TOP_H, SIDE_W, wh - TOP_H);
	cairo_fill(cr);
	pm_rgb(cr, T->sep);
	cairo_rectangle(cr, SIDE_W - 1, TOP_H, 1, wh - TOP_H);
	cairo_fill(cr);

	cairo_save(cr);
	cairo_rectangle(cr, 0, TOP_H, SIDE_W, wh - TOP_H);
	cairo_clip(cr);
	double thumb_w = SIDE_W - THUMB_GAP * 2;
	double thumb_h = thumb_w * pres->page_h / pres->page_w;
	double row = thumb_h + THUMB_GAP + 12, view = wh - TOP_H - STATUS_H;
	static int last_cur = -1;
	if (pres->cur_slide != last_cur) {   /* 換了投影片（鍵盤、新增、總覽）：捲到看得到的地方 */
		double top = SIDE_TOP + pres->cur_slide * row;
		if (top - 14 < side_scroll) side_scroll = top - 14;
		else if (top + thumb_h > side_scroll + view - THUMB_GAP) side_scroll = top + thumb_h - view + THUMB_GAP * 2;
		last_cur = pres->cur_slide;
	}
	side_scroll = CLAMP(side_scroll, 0, MAX(0, SIDE_TOP + pres->nslide * row - view));
	nthumb = 0;
	double y = TOP_H + SIDE_TOP - side_scroll;
	for (int i = 0; i < pres->nslide; i++) {
		if (drag_mode == 3 && drag_slide_over == i && drag_slide_from != i) {
			pm_rgba(cr, 0x0a84ff, 0.6);
			cairo_rectangle(cr, THUMB_GAP, y - 3, thumb_w, 3);
			cairo_fill(cr);
		}
		Rect r = { THUMB_GAP, (int)y, (int)thumb_w, (int)thumb_h };
		thumb_rect[nthumb++] = r;
		if (i == pres->cur_slide) { pm_rgba(cr, T->sel, 0.3); cairo_rectangle(cr, r.x - 4, r.y - 4, r.w + 8, r.h + 8); cairo_fill(cr); }
		draw_thumb_slide(cr, &pres->slide[i], r.x, r.y, r.w, r.h);
		pm_rgba(cr, 0x000000, 0.25);
		cairo_set_line_width(cr, 1);
		cairo_rectangle(cr, r.x + 0.5, r.y + 0.5, r.w - 1, r.h - 1);
		cairo_stroke(cr);
		char num[8]; snprintf(num, sizeof num, "%d", i + 1);
		pm_font(cr, 10, 0);
		pm_rgba(cr, T->bar_text, 0.8);
		pm_text(cr, r.x, r.y - 8, num);
		y += thumb_h + THUMB_GAP + 12;
	}
	if (drag_mode == 3 && drag_slide_over == pres->nslide) {
		pm_rgba(cr, 0x0a84ff, 0.6);
		cairo_rectangle(cr, THUMB_GAP, y - 3, thumb_w, 3);
		cairo_fill(cr);
	}
	cairo_restore(cr);
}

static Rect tool_btn[16];
static int ntool_btn;

static Rect tb_slot(cairo_t *cr, double x, double y, double w, double h, int active)
{
	(void)cr;
	Rect r = { (int)x, (int)y, (int)w, (int)h };
	tool_btn[ntool_btn++] = r;
	if (active) { pm_rgba(cr, T->sel, 0.18); pm_rrect(cr, r.x, r.y, r.w, r.h, 5, 5); cairo_fill(cr); }
	return r;
}

static void draw_toolbar(cairo_t *cr)
{
	pm_rgb(cr, T->bar);
	cairo_rectangle(cr, 0, MENU_H, ww, TOOL_H);
	cairo_fill(cr);
	pm_rgb(cr, T->sep);
	cairo_rectangle(cr, 0, MENU_H + TOOL_H - 1, ww, 1);
	cairo_fill(cr);

	ntool_btn = 0;
	double x = 10, y = MENU_H + 5, bh = TOOL_H - 10;
	Shape *sh = sel_shape_ptr();
	int is_text = sh && sh->kind == SHAPE_TEXT;
	TextStyle st = is_text ? sh->style : (TextStyle){ 0 };

#define SLOT(active_, w_) tb_slot(cr, x, y, w_, bh, active_)
#define ADVANCE(w_) (x += (w_) + 4)
#define LABEL(r, s) do { pm_rgb(cr, T->bar_text); double tw = pm_textw(cr, s); pm_text(cr, (r).x + ((r).w - tw) / 2.0, (r).y + (r).h / 2.0, s); } while (0)

	Rect r;
	r = SLOT(st.bold, 28); cairo_select_font_face(cr, pm_family, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD); pm_font(cr, 13, 0); LABEL(r, "B"); ADVANCE(28);
	r = SLOT(st.italic, 28); cairo_select_font_face(cr, pm_family, CAIRO_FONT_SLANT_ITALIC, CAIRO_FONT_WEIGHT_NORMAL); pm_font(cr, 13, 0); LABEL(r, "I"); ADVANCE(28);
	r = SLOT(st.underline, 28); pm_font(cr, 13, 0); LABEL(r, "U"); ADVANCE(28);
	r = SLOT(0, 56); pm_font(cr, 13, 0); LABEL(r, _("文字顏色")); ADVANCE(56);
	x += 8;
	for (int a = 0; a < 3; a++) {
		SAlign want = a == 0 ? SALIGN_LEFT : a == 1 ? SALIGN_CENTER : SALIGN_RIGHT;
		r = SLOT(st.align == want, 28);
		pm_rgb(cr, T->bar_text);
		cairo_set_line_width(cr, 1.6);
		double lx0 = r.x + 6, lx1 = r.x + r.w - 6, cy0 = r.y + r.h / 2.0 - 5;
		for (int li = 0; li < 3; li++) {
			double ly = cy0 + li * 5, l0 = lx0, l1 = lx1;
			if (li == 2) {
				double shortlen = (lx1 - lx0) * 0.55;
				if (a == 0) l1 = lx0 + shortlen; else if (a == 2) l0 = lx1 - shortlen;
				else { l0 = (lx0 + lx1) / 2 - shortlen / 2; l1 = (lx0 + lx1) / 2 + shortlen / 2; }
			}
			cairo_move_to(cr, l0, ly); cairo_line_to(cr, l1, ly); cairo_stroke(cr);
		}
		ADVANCE(28);
	}
	x += 8;
	r = SLOT(0, 56); pm_font(cr, 13, 0); LABEL(r, _("字型")); ADVANCE(56);
	r = SLOT(0, 48); pm_font(cr, 13, 0); LABEL(r, _("大小")); ADVANCE(48);
	x += 8;
	r = SLOT(0, 56); pm_font(cr, 13, 0); LABEL(r, _("框線")); ADVANCE(56);
	r = SLOT(0, 56); pm_font(cr, 13, 0); LABEL(r, _("填滿")); ADVANCE(56);
	x += 8;
	pm_font(cr, 13, 0);
	double nw = pm_textw(cr, _("＋ 新增投影片")) + 20;
	r = SLOT(0, nw); LABEL(r, _("＋ 新增投影片")); ADVANCE(nw);
	double dw = pm_textw(cr, _("設計")) + 24;
	r = SLOT(view_design, dw); LABEL(r, _("設計")); ADVANCE(dw);
#undef SLOT
#undef ADVANCE
#undef LABEL
}

static Rect sorter_rect[256];
static int n_sorter;
#define SORTER_GAP 24
#define SORTER_COLS_MIN_W 220

static void draw_sorter(cairo_t *cr)
{
	pm_rgb(cr, T->dim);
	cairo_rectangle(cr, SIDE_W, TOP_H, ww - SIDE_W, wh - TOP_H);
	cairo_fill(cr);

	double avail_w = ww - SIDE_W - SORTER_GAP * 2;
	int cols = (int)(avail_w / (SORTER_COLS_MIN_W + SORTER_GAP));
	if (cols < 1) cols = 1;
	double cell_w = (avail_w - (cols - 1) * SORTER_GAP) / cols;
	double cell_h = cell_w * pres->page_h / pres->page_w;

	n_sorter = 0;
	for (int i = 0; i < pres->nslide; i++) {
		int col = i % cols, row = i / cols;
		double x = SIDE_W + SORTER_GAP + col * (cell_w + SORTER_GAP);
		double y = TOP_H + SORTER_GAP + row * (cell_h + SORTER_GAP + 24);
		draw_thumb_slide(cr, &pres->slide[i], x, y, cell_w, cell_h);
		if (i == pres->cur_slide) {
			pm_rgb(cr, 0x0a84ff);
			cairo_set_line_width(cr, 2.5);
			cairo_rectangle(cr, x - 2, y - 2, cell_w + 4, cell_h + 4);
			cairo_stroke(cr);
		}
		pm_font(cr, 12, 0);
		pm_rgb(cr, T->text);
		char numbuf[16]; snprintf(numbuf, sizeof numbuf, "%d", i + 1);
		pm_text(cr, x, y + cell_h + 16, numbuf);
		if (n_sorter < 256) sorter_rect[n_sorter++] = (Rect){ (int)x, (int)y, (int)cell_w, (int)cell_h };
	}
}

/* ------------------------------------------------------------------ */
/* 設計主題庫：每個主題一張標題投影片的預覽（右下角疊一張內容投影片），點一下套用到整份簡報，
 * 右鍵可以只套用到目前這張。design_rect[0]＝沒有主題，[i+1]＝slide_designs[i]。            */
/* ------------------------------------------------------------------ */

static int in_rect(Rect r, int x, int y);
static Rect design_rect[N_SLIDE_DESIGNS + 1];
static Rect design_done;
#define DESIGN_HEAD 64

static void draw_design_preview(cairo_t *cr, const SlideDesign *d, int role, double x, double y, double w, double h)
{
	design_paint(cr, d, role, pres->page_w, pres->page_h, x, y, w, h);
	Shape t = { 0 }, b = { 0 };
	t.kind = b.kind = SHAPE_TEXT;
	t.role = ROLE_TITLE;
	b.role = role == DESIGN_COVER ? ROLE_SUBTITLE : ROLE_BODY;
	design_style_text(&t, d, role == DESIGN_COVER, pres->page_w, pres->page_h, 1, NULL);
	design_style_text(&b, d, role == DESIGN_COVER, pres->page_w, pres->page_h, 1, NULL);
	t.text = (char *)(role == DESIGN_COVER ? _("簡報標題") : _("投影片標題"));
	b.text = (char *)(role == DESIGN_COVER ? _("副標題") : _("內文第一行\n內文第二行"));
	double sc = w / pres->page_w;
	cairo_save(cr);
	cairo_rectangle(cr, x, y, w, h);
	cairo_clip(cr);
	draw_text_shape(cr, &t, x, y, sc, -1);
	draw_text_shape(cr, &b, x, y, sc, -1);
	cairo_restore(cr);
}

static void draw_designs(cairo_t *cr)
{
	pm_rgb(cr, T->dim);
	cairo_rectangle(cr, SIDE_W, TOP_H, ww - SIDE_W, wh - TOP_H - STATUS_H);
	cairo_fill(cr);

	double avail_w = ww - SIDE_W - SORTER_GAP * 2;
	int cols = (int)((avail_w + SORTER_GAP) / (200 + SORTER_GAP));
	if (cols < 1) cols = 1;
	if (cols > 4) cols = 4;
	double cell_w = (avail_w - (cols - 1) * SORTER_GAP) / cols;
	double cell_h = cell_w * pres->page_h / pres->page_w;
	double row_h = cell_h + 34;
	int n = N_SLIDE_DESIGNS + 1, rows = (n + cols - 1) / cols;
	double content_h = rows * row_h + SORTER_GAP, view_h = wh - TOP_H - STATUS_H - DESIGN_HEAD;
	design_scroll = CLAMP(design_scroll, 0, MAX(0, content_h - view_h));
	int cur = design_index(CURSLIDE->design) + 1;

	cairo_save(cr);
	cairo_rectangle(cr, SIDE_W, TOP_H + DESIGN_HEAD, ww - SIDE_W, view_h);
	cairo_clip(cr);
	for (int i = 0; i < n; i++) {
		const SlideDesign *d = i ? &slide_designs[i - 1] : &design_plain;
		double x = SIDE_W + SORTER_GAP + (i % cols) * (cell_w + SORTER_GAP);
		double y = TOP_H + DESIGN_HEAD + (i / cols) * row_h - design_scroll;
		design_rect[i] = (Rect){ (int)x, (int)y, (int)cell_w, (int)cell_h };
		pm_rgba(cr, 0x000000, 0.18);
		cairo_rectangle(cr, x + 1, y + 2, cell_w, cell_h);
		cairo_fill(cr);
		draw_design_preview(cr, d, DESIGN_COVER, x, y, cell_w, cell_h);
		/* 右下角疊一張內容投影片 */
		double iw = cell_w * 0.40, ih = cell_h * 0.40, ix = x + cell_w - iw - 6, iy = y + cell_h - ih - 6;
		pm_rgba(cr, 0x000000, 0.25);
		cairo_rectangle(cr, ix - 1, iy - 1, iw + 3, ih + 3);
		cairo_fill(cr);
		pm_rgb(cr, 0xffffff);
		cairo_rectangle(cr, ix - 1.5, iy - 1.5, iw + 3, ih + 3);
		cairo_fill(cr);
		draw_design_preview(cr, d, DESIGN_CONTENT, ix, iy, iw, ih);
		if (i == cur) {
			pm_rgb(cr, 0x0a84ff);
			cairo_set_line_width(cr, 3);
			cairo_rectangle(cr, x - 2.5, y - 2.5, cell_w + 5, cell_h + 5);
			cairo_stroke(cr);
		}
		pm_font(cr, 13, i == cur);
		pm_rgb(cr, T->text);
		pm_text(cr, x, y + cell_h + 17, i ? _(d->name) : _("無（白色）"));
	}
	cairo_restore(cr);

	/* 標題列 */
	pm_rgb(cr, T->dim);
	cairo_rectangle(cr, SIDE_W, TOP_H, ww - SIDE_W, DESIGN_HEAD);
	cairo_fill(cr);
	pm_font(cr, 16, 1);
	pm_rgb(cr, T->text);
	pm_text(cr, SIDE_W + SORTER_GAP, TOP_H + 22, _("設計主題"));
	pm_font(cr, 12, 0);
	pm_rgba(cr, T->text, 0.7);
	pm_text(cr, SIDE_W + SORTER_GAP, TOP_H + 45, _("點一下套用到所有投影片；按右鍵可以只套用到目前這張"));
	pm_font(cr, 13, 0);
	double bw = pm_textw(cr, _("完成")) + 28, bx = ww - SORTER_GAP - bw, by = TOP_H + 16;
	design_done = (Rect){ (int)bx, (int)by, (int)bw, 30 };
	pm_rgb(cr, 0x0a84ff);
	pm_rrect(cr, bx, by, bw, 30, 6, 6);
	cairo_fill(cr);
	pm_rgb(cr, 0xffffff);
	pm_text(cr, bx + 14, by + 15, _("完成"));
}

static int design_pick_idx;
static void pick_design_scope(const Arg *a) { do_apply_design(design_pick_idx - 1, a->i ? pres->cur_slide : -1); }

static void design_click(XButtonEvent *e)
{
	if (e->button == Button4 || e->button == Button5) { design_scroll += e->button == Button4 ? -60 : 60; return; }
	if (in_rect(design_done, e->x, e->y)) { view_design = 0; return; }
	if (e->y < TOP_H + DESIGN_HEAD) return;
	for (int i = 0; i <= N_SLIDE_DESIGNS; i++) {
		if (!in_rect(design_rect[i], e->x, e->y)) continue;
		design_pick_idx = i;
		if (e->button == Button1) { do_apply_design(i - 1, -1); return; }
		if (e->button == Button3) {
			MenuItem m[2] = { { _("套用到所有投影片"), pick_design_scope, { .i = 0 } },
			                  { _("只套用到目前的投影片"), pick_design_scope, { .i = 1 } } };
			int rx, ry; Window ch;
			PMWL_XLATE(wl, dpy, win, pm_root, e->x, e->y, &rx, &ry, &ch);
			PMWL_POPUP(wl, m, 2, rx, ry);
		}
		return;
	}
}

/* ------------------------------------------------------------------ */
/* 狀態列：左邊第幾張；右邊備忘稿、標準／投影片總覽／開始播放、縮放、符合視窗          */
/* ------------------------------------------------------------------ */

static void enter_present(void);
static int in_rect(Rect r, int x, int y);

enum { SB_NOTES, SB_NORMAL, SB_SORTER, SB_PRESENT, SB_FIT, SB_N };
static Rect st_btn[SB_N];

static double status_button(cairo_t *cr, double x, double y, const char *label, int on, Rect *r)
{
	double w = pm_textw(cr, label) + 16;
	if (on) { pm_rgba(cr, T->sel, 0.18); pm_rrect(cr, x, y + 4, w, STATUS_H - 8, 4, 4); cairo_fill(cr); }
	pm_rgb(cr, on ? T->sel : T->bar_text);
	pm_text(cr, x + 8, y + STATUS_H / 2.0, label);
	*r = (Rect){ (int)x, (int)y, (int)w, STATUS_H };
	return x + w;
}

static void status_sep(cairo_t *cr, double x, double y)
{
	pm_rgb(cr, T->sep);
	cairo_rectangle(cr, x, y + 7, 1, STATUS_H - 14);
	cairo_fill(cr);
}

static void draw_status(cairo_t *cr)
{
	double y = wh - STATUS_H;
	pm_rgb(cr, T->bar);
	cairo_rectangle(cr, 0, y, ww, STATUS_H);
	cairo_fill(cr);
	pm_rgb(cr, T->sep);
	cairo_rectangle(cr, 0, y, ww, 1);
	cairo_fill(cr);
	char buf[96];
	pm_font(cr, 12, 0);
	pm_rgb(cr, T->bar_text);
	snprintf(buf, sizeof buf, _("投影片 %d / %d"), pres->cur_slide + 1, pres->nslide);
	pm_text(cr, 12, y + STATUS_H / 2.0, buf);
	double left_end = 12 + pm_textw(cr, buf) + 12;

	const char *l[SB_N] = { _("備忘稿"), _("標準"), _("投影片總覽"), _("開始播放"), _("符合視窗") };
	double w = 0;
	for (int i = 0; i < SB_N; i++) w += pm_textw(cr, l[i]) + 16 + 2;
	double x = MAX(left_end, ww - 10 - w - pm_zoom_width(cr) - 3 * 14);
	x = status_button(cr, x, y, l[SB_NOTES], show_notes && !view_sorter, &st_btn[SB_NOTES]) + 7;
	status_sep(cr, x, y);
	x += 7;
	x = status_button(cr, x, y, l[SB_NORMAL], !view_sorter, &st_btn[SB_NORMAL]) + 2;
	x = status_button(cr, x, y, l[SB_SORTER], view_sorter, &st_btn[SB_SORTER]) + 2;
	x = status_button(cr, x, y, l[SB_PRESENT], 0, &st_btn[SB_PRESENT]) + 7;
	status_sep(cr, x, y);
	x += 7;
	pm_zoom_draw(cr, &zoombar, x, y, STATUS_H, cur_zoom());
	x += pm_zoom_width(cr) + 7;
	status_sep(cr, x, y);
	pm_font(cr, 12, 0);
	status_button(cr, x + 7, y, l[SB_FIT], slide_zoom <= 0, &st_btn[SB_FIT]);
}

static void set_zoom(double z) { slide_zoom = CLAMP(z, zoombar.lo, zoombar.hi); }

static void pick_zoom(const Arg *a) { if (a->i <= 0) slide_zoom = 0; else set_zoom(a->i / 100.0); }

static void status_click(XButtonEvent *e)
{
	if (e->button != Button1) return;
	if (in_rect(st_btn[SB_NOTES], e->x, e->y)) { show_notes = !show_notes; return; }
	if (in_rect(st_btn[SB_NORMAL], e->x, e->y)) { view_sorter = 0; return; }
	if (in_rect(st_btn[SB_SORTER], e->x, e->y)) { view_sorter = 1; return; }
	if (in_rect(st_btn[SB_PRESENT], e->x, e->y)) { enter_present(); return; }
	if (in_rect(st_btn[SB_FIT], e->x, e->y)) { slide_zoom = 0; return; }
	double z;
	switch (pm_zoom_click(&zoombar, e->x, e->y, cur_zoom(), &z)) {
	case PM_ZOOM_DRAG: slider_drag = 1; /* fall through */
	case PM_ZOOM_SET: set_zoom(z); break;
	case PM_ZOOM_MENU: {
		static const int zp[] = { 50, 75, 100, 125, 150, 200 };
		char buf[LEN(zp)][8];
		MenuItem m[LEN(zp) + 1];
		int cur = (int)(cur_zoom() * 100.0 + 0.5);
		size_t j = 0;
		for (; j < LEN(zp); j++) {
			snprintf(buf[j], sizeof buf[j], "%c%d%%", slide_zoom > 0 && zp[j] == cur ? '\1' : '\2', zp[j]);
			m[j] = (MenuItem){ buf[j], pick_zoom, { .i = zp[j] } };
		}
		m[j] = (MenuItem){ slide_zoom > 0 ? _("符合視窗") : "\1符合視窗", pick_zoom, { .i = 0 } };
		int rx, ry; Window ch;
		PMWL_XLATE(wl, dpy, win, pm_root, zoombar.pct.x + zoombar.pct.w - 180, wh - STATUS_H - (10 + (int)(j + 1) * 24), &rx, &ry, &ch);
		PMWL_POPUP(wl, m, j + 1, rx, ry);
		break;
	}
	}
}

static void draw(void)
{
	Paint p;
	cairo_t *cr = wl ? pmwl_begin(wl, &ww, &wh) : pm_paint_begin(&p, win, ww, wh);

	if (view_design) draw_designs(cr);
	else if (view_sorter) draw_sorter(cr);
	else draw_canvas(cr);
	draw_sidebar(cr);
	draw_status(cr);
	draw_toolbar(cr);

	pm_rgb(cr, T->bar);
	cairo_rectangle(cr, 0, 0, ww, MENU_H);
	cairo_fill(cr);
	pm_rgb(cr, T->sep);
	cairo_rectangle(cr, 0, MENU_H - 1, ww, 1);
	cairo_fill(cr);
	static const char *labels[NMENU] = { N_("檔案"), N_("編輯"), N_("插入"), N_("格式"), N_("設計"), N_("投影片") };
	double mx = 10;
	pm_font(cr, 13, 0);
	for (int i = 0; i < NMENU; i++) {
		double tw = pm_textw(cr, _(labels[i]));
		menu_r[i] = (Rect){ (int)mx, 0, (int)tw + 20, MENU_H };
		if (hover_menu == i) { pm_rgba(cr, T->sel, 0.18); cairo_rectangle(cr, menu_r[i].x, 0, menu_r[i].w, MENU_H); cairo_fill(cr); }
		pm_rgb(cr, T->bar_text);
		pm_text(cr, mx + 10, MENU_H / 2.0, _(labels[i]));
		mx += tw + 20;
	}

	if (wl) {
		pmwl_end(wl, cr);
		/* 輸入法的選字列：正在編輯的文字物件左上角 */
		double cx, cy, cw, ch;
		canvas_rect(&cx, &cy, &cw, &ch);
		double scale = cw / pres->page_w;
		if (editing_shape >= 0 && editing_shape < CURSLIDE->nshape) {
			Shape *sh = &CURSLIDE->shape[editing_shape];
			pmwl_ime(wl, 1, (int)(cx + sh->x * scale) + 8, (int)(cy + sh->y * scale) + 8, 24);
		} else pmwl_ime(wl, 1, (int)cx + 8, (int)cy + 8, 24);
		return;
	}
	pm_paint_end(&p, cr, 0, 0);
}

/* ------------------------------------------------------------------ */
/* 選單列                                                               */
/* ------------------------------------------------------------------ */

enum {
	A_NEW, A_OPEN, A_SAVE, A_SAVEAS, A_QUIT,
	A_UNDO, A_REDO, A_DELETE,
	A_INS_TEXT, A_INS_RECT, A_INS_OVAL, A_INS_LINE, A_INS_IMAGE,
	A_BOLD, A_ITALIC, A_UNDERLINE, A_TEXTCOLOR, A_LINECOLOR, A_FILLCOLOR, A_ALIGN_L, A_ALIGN_C, A_ALIGN_R,
	A_TRANSITION, A_SHAPE_ANIM,
	A_THEME_BASE,   /* A_THEME_BASE .. A_THEME_BASE+N_SLIDE_DESIGNS-1：套用第幾個設計主題 */
	A_THEME_NONE = A_THEME_BASE + N_SLIDE_DESIGNS, A_DESIGN_GALLERY,
	A_SLIDE_NEW, A_SLIDE_NEW_QUICK, A_LAYOUT_MENU, A_SLIDE_DUP, A_SLIDE_UP, A_SLIDE_DOWN,
	A_SLIDE_DEL, A_SLIDE_BG, A_SLIDE_NOTES,
	A_VIEW_SORTER, A_PRESENT, A_PREVIEW,
	A_CUT, A_COPY, A_PASTE, A_DUP_SHAPE, A_TO_FRONT, A_TO_BACK, A_EDIT_TEXT,
};

static void act(int a);
static void m_act(const Arg *arg) { act(arg->i); }
static int menu_rx, menu_ry;   /* 最近一次右鍵選單的位置（「選擇版面」接著在同一個地方開） */
static void layout_menu(int rx, int ry);
static void enter_present(void);
static void enter_preview(void);

static const char *L(const char *name, const char *key, int check)
{
	static char pool[32][160];
	static int k;
	char *b = pool[k++ % 32];
	snprintf(b, sizeof pool[0], "%s%s%s%s", check == 1 ? "\001" : check == 2 ? "\002" : "", name, key ? "\t" : "", key ? key : "");
	return b;
}

static int menu_build(int which, MenuItem *m)
{
	int k = 0;
	Shape *sh = sel_shape_ptr();
	int is_text = sh && sh->kind == SHAPE_TEXT;
	TextStyle st = is_text ? sh->style : (TextStyle){ 0 };
#define ITEM(name, key, a, on) (m[k++] = (MenuItem){ L(name, key, 0), (on) ? m_act : pm_menu_off, { .i = (a) } })
#define CHECK(name, key, a, v) (m[k++] = (MenuItem){ L(name, key, (v) ? 1 : 2), m_act, { .i = (a) } })
#define SEP() (m[k++] = (MenuItem){ NULL, NULL, { 0 } })
	if (which == 0) {
		ITEM(N_("新簡報"), "Ctrl+N", A_NEW, 1);
		ITEM(N_("開啟…"), "Ctrl+O", A_OPEN, 1);
		SEP();
		ITEM(N_("儲存"), "Ctrl+S", A_SAVE, 1);
		ITEM(N_("另存新檔…"), "Ctrl+Shift+S", A_SAVEAS, 1);
		SEP();
		ITEM(N_("結束"), "Ctrl+Q", A_QUIT, 1);
	} else if (which == 1) {
		ITEM(N_("復原"), "Ctrl+Z", A_UNDO, nundo > 0);
		ITEM(N_("重做"), "Ctrl+Shift+Z", A_REDO, nredo > 0);
		SEP();
		ITEM(N_("剪下"), "Ctrl+X", A_CUT, sh != NULL);
		ITEM(N_("複製"), "Ctrl+C", A_COPY, sh != NULL);
		ITEM(N_("貼上"), "Ctrl+V", A_PASTE, has_clip);
		ITEM(N_("再製"), "Ctrl+D", A_DUP_SHAPE, sh != NULL);
		ITEM(N_("刪除物件"), "Delete", A_DELETE, sel_shape >= 0);
		SEP();
		ITEM(N_("移到最上層"), NULL, A_TO_FRONT, sh != NULL);
		ITEM(N_("移到最下層"), NULL, A_TO_BACK, sh != NULL);
	} else if (which == 2) {
		ITEM(N_("文字方塊"), NULL, A_INS_TEXT, 1);
		ITEM(N_("矩形"), NULL, A_INS_RECT, 1);
		ITEM(N_("橢圓"), NULL, A_INS_OVAL, 1);
		ITEM(N_("線條"), NULL, A_INS_LINE, 1);
		ITEM(N_("圖片…"), NULL, A_INS_IMAGE, 1);
	} else if (which == 3) {
		CHECK(N_("粗體"), "Ctrl+B", A_BOLD, st.bold);
		CHECK(N_("斜體"), "Ctrl+I", A_ITALIC, st.italic);
		CHECK(N_("底線"), "Ctrl+U", A_UNDERLINE, st.underline);
		SEP();
		ITEM(N_("文字顏色…"), NULL, A_TEXTCOLOR, is_text);
		ITEM(N_("框線顏色…"), NULL, A_LINECOLOR, sh != NULL);
		ITEM(N_("填滿顏色…"), NULL, A_FILLCOLOR, sh != NULL);
		SEP();
		CHECK(N_("靠左對齊"), NULL, A_ALIGN_L, st.align == SALIGN_LEFT);
		CHECK(N_("置中"), NULL, A_ALIGN_C, st.align == SALIGN_CENTER);
		CHECK(N_("靠右對齊"), NULL, A_ALIGN_R, st.align == SALIGN_RIGHT);
		SEP();
		ITEM(N_("投影片背景色…"), NULL, A_SLIDE_BG, 1);
		ITEM(N_("投影片轉場…"), NULL, A_TRANSITION, 1);
		ITEM(N_("物件進場動畫…"), NULL, A_SHAPE_ANIM, sh != NULL);
	} else if (which == 4) {
		int cur = design_index(CURSLIDE->design);
		ITEM(N_("設計主題庫…"), NULL, A_DESIGN_GALLERY, 1);
		SEP();
		CHECK(N_("無"), NULL, A_THEME_NONE, cur < 0);
		for (int i = 0; i < N_SLIDE_DESIGNS; i++) CHECK(_(slide_designs[i].name), NULL, A_THEME_BASE + i, cur == i);
	} else {
		ITEM(N_("新增投影片"), "Ctrl+M", A_SLIDE_NEW_QUICK, 1);
		ITEM(N_("新增投影片（選擇版面）…"), NULL, A_SLIDE_NEW, 1);
		ITEM(N_("再製投影片"), NULL, A_SLIDE_DUP, 1);
		ITEM(N_("刪除投影片"), NULL, A_SLIDE_DEL, pres->nslide > 1);
		SEP();
		CHECK(N_("顯示備忘稿欄"), NULL, A_SLIDE_NOTES, show_notes);
		CHECK(N_("投影片總覽"), NULL, A_VIEW_SORTER, view_sorter);
		SEP();
		ITEM(N_("開始播放"), "F5", A_PRESENT, 1);
		ITEM(N_("預覽播放…"), NULL, A_PREVIEW, 1);
	}
#undef ITEM
#undef CHECK
#undef SEP
	return k;
}

static void open_bar(int which)
{
	for (int guard = 0; guard < 20; guard++) {
		MenuItem m[20];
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

static void act(int a)
{
	switch (a) {
	case A_NEW: new_presentation(); break;
	case A_OPEN: do_open_dialog(); break;
	case A_SAVE: do_save(); break;
	case A_SAVEAS: do_saveas_dialog(); break;
	case A_QUIT: confirm_close(); break;
	case A_UNDO: do_undo(); break;
	case A_REDO: do_redo(); break;
	case A_DELETE: delete_selected(); break;
	case A_INS_TEXT: add_shape(SHAPE_TEXT); break;
	case A_INS_RECT: add_shape(SHAPE_RECT); break;
	case A_INS_OVAL: add_shape(SHAPE_OVAL); break;
	case A_INS_LINE: add_shape(SHAPE_LINE); break;
	case A_INS_IMAGE: do_insert_image_dialog(); break;
	case A_BOLD: apply_style(fn_toggle_bold, NULL); break;
	case A_ITALIC: apply_style(fn_toggle_italic, NULL); break;
	case A_UNDERLINE: apply_style(fn_toggle_underline, NULL); break;
	case A_TEXTCOLOR: do_text_color_dialog(); break;
	case A_LINECOLOR: do_line_color_dialog(); break;
	case A_FILLCOLOR: do_fill_color_dialog(); break;
	case A_ALIGN_L: set_align(SALIGN_LEFT); break;
	case A_ALIGN_C: set_align(SALIGN_CENTER); break;
	case A_ALIGN_R: set_align(SALIGN_RIGHT); break;
	case A_TRANSITION: do_transition_dialog(); break;
	case A_SHAPE_ANIM: do_shape_anim_dialog(); break;
	case A_SLIDE_NEW: do_new_slide_dialog(); break;
	case A_SLIDE_NEW_QUICK: do_new_slide(LAYOUT_TITLE_CONTENT); break;
	case A_LAYOUT_MENU: layout_menu(menu_rx, menu_ry); break;
	case A_SLIDE_DUP: do_dup_slide(); break;
	case A_SLIDE_UP: do_move_slide(-1); break;
	case A_SLIDE_DOWN: do_move_slide(1); break;
	case A_DESIGN_GALLERY: end_text_edit(); view_design = 1; view_sorter = 0; break;
	case A_THEME_NONE: do_apply_design(-1, -1); break;
	case A_CUT: copy_selected(); delete_selected(); break;
	case A_COPY: copy_selected(); break;
	case A_PASTE: paste_clip(); break;
	case A_DUP_SHAPE: dup_selected(); break;
	case A_TO_FRONT: restack_selected(1); break;
	case A_TO_BACK: restack_selected(0); break;
	case A_EDIT_TEXT: if (sel_shape >= 0) start_text_edit(sel_shape); break;
	case A_SLIDE_DEL: do_delete_slide(); break;
	case A_SLIDE_BG: do_bg_color_dialog(); break;
	case A_SLIDE_NOTES: show_notes = !show_notes; break;
	case A_VIEW_SORTER: view_sorter = !view_sorter; break;
	case A_PRESENT: enter_present(); break;
	case A_PREVIEW: enter_preview(); break;
	default:
		if (a >= A_THEME_BASE && a < A_THEME_BASE + N_SLIDE_DESIGNS) do_apply_design(a - A_THEME_BASE, -1);
		break;
	}
}

/* ------------------------------------------------------------------ */
/* 右鍵選單：投影片（縮圖側欄、投影片總覽）與編輯區（物件或空白處）                          */
/* ------------------------------------------------------------------ */

static void pick_layout(const Arg *a) { do_new_slide(a->i); }

static void layout_menu(int rx, int ry)
{
	MenuItem m[N_LAYOUTS];
	for (int i = 0; i < N_LAYOUTS; i++) m[i] = (MenuItem){ _(LAYOUT_NAMES[i]), pick_layout, { .i = i } };
	PMWL_POPUP(wl, m, N_LAYOUTS, rx, ry);
}

static void popup_at(XButtonEvent *e, MenuItem *m, int n)
{
	Window ch;
	PMWL_XLATE(wl, dpy, win, pm_root, e->x, e->y, &menu_rx, &menu_ry, &ch);
	PMWL_POPUP(wl, m, n, menu_rx, menu_ry);
}

static void slide_menu(XButtonEvent *e)
{
	MenuItem m[20];
	int k = 0;
#define ITEM(name, key, a, on) (m[k++] = (MenuItem){ L(_(name), key, 0), (on) ? m_act : pm_menu_off, { .i = (a) } })
#define SEP() (m[k++] = (MenuItem){ NULL, NULL, { 0 } })
	ITEM(N_("新增投影片"), "Ctrl+M", A_SLIDE_NEW_QUICK, 1);
	ITEM(N_("新增投影片（選擇版面）…"), NULL, A_LAYOUT_MENU, 1);
	ITEM(N_("再製投影片"), NULL, A_SLIDE_DUP, 1);
	ITEM(N_("刪除投影片"), NULL, A_SLIDE_DEL, pres->nslide > 1);
	SEP();
	ITEM(N_("往上移"), NULL, A_SLIDE_UP, pres->cur_slide > 0);
	ITEM(N_("往下移"), NULL, A_SLIDE_DOWN, pres->cur_slide < pres->nslide - 1);
	SEP();
	ITEM(N_("設計主題…"), NULL, A_DESIGN_GALLERY, 1);
	ITEM(N_("投影片背景色…"), NULL, A_SLIDE_BG, 1);
	ITEM(N_("投影片轉場…"), NULL, A_TRANSITION, 1);
	popup_at(e, m, k);
}

static void canvas_menu(XButtonEvent *e)
{
	double sx, sy;
	screen_to_slide(e->x, e->y, &sx, &sy);
	int hit = hit_shape(sx, sy);
	if (editing_shape >= 0 && editing_shape != hit) end_text_edit();
	if (editing_notes) end_notes_edit();
	MenuItem m[20];
	int k = 0;
	if (hit >= 0) {
		sel_shape = hit;
		draw();
		Shape *sh = &CURSLIDE->shape[hit];
		int text = sh->kind == SHAPE_TEXT;
		if (text) { ITEM(N_("編輯文字"), NULL, A_EDIT_TEXT, 1); SEP(); }
		ITEM(N_("剪下"), "Ctrl+X", A_CUT, 1);
		ITEM(N_("複製"), "Ctrl+C", A_COPY, 1);
		ITEM(N_("貼上"), "Ctrl+V", A_PASTE, has_clip);
		ITEM(N_("再製"), "Ctrl+D", A_DUP_SHAPE, 1);
		ITEM(N_("刪除"), "Delete", A_DELETE, 1);
		SEP();
		ITEM(N_("移到最上層"), NULL, A_TO_FRONT, hit < CURSLIDE->nshape - 1);
		ITEM(N_("移到最下層"), NULL, A_TO_BACK, hit > 0);
		SEP();
		if (text) ITEM(N_("文字顏色…"), NULL, A_TEXTCOLOR, 1);
		if (sh->kind == SHAPE_RECT || sh->kind == SHAPE_OVAL) ITEM(N_("填滿顏色…"), NULL, A_FILLCOLOR, 1);
		if (sh->kind != SHAPE_IMAGE) ITEM(N_("框線顏色…"), NULL, A_LINECOLOR, 1);
		ITEM(N_("物件進場動畫…"), NULL, A_SHAPE_ANIM, 1);
	} else {
		sel_shape = -1;
		draw();
		ITEM(N_("貼上"), "Ctrl+V", A_PASTE, has_clip);
		SEP();
		ITEM(N_("新增投影片"), "Ctrl+M", A_SLIDE_NEW_QUICK, 1);
		ITEM(N_("新增投影片（選擇版面）…"), NULL, A_LAYOUT_MENU, 1);
		SEP();
		ITEM(N_("插入文字方塊"), NULL, A_INS_TEXT, 1);
		ITEM(N_("插入圖片…"), NULL, A_INS_IMAGE, 1);
		SEP();
		ITEM(N_("設計主題…"), NULL, A_DESIGN_GALLERY, 1);
		ITEM(N_("投影片背景色…"), NULL, A_SLIDE_BG, 1);
		ITEM(N_("投影片轉場…"), NULL, A_TRANSITION, 1);
	}
#undef ITEM
#undef SEP
	popup_at(e, m, k);
}

/* ------------------------------------------------------------------ */
/* 滑鼠                                                                 */
/* ------------------------------------------------------------------ */

static int in_rect(Rect r, int x, int y) { return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }

static void on_button(XButtonEvent *e)
{
	if (e->y < MENU_H) {
		for (int i = 0; i < NMENU; i++) if (in_rect(menu_r[i], e->x, e->y)) open_bar(i);
		return;
	}
	if (e->y < MENU_H + TOOL_H) {
		for (int i = 0; i < ntool_btn; i++) {
			if (!in_rect(tool_btn[i], e->x, e->y)) continue;
			enum { TB_ALIGN_L = -1, TB_ALIGN_C = -2, TB_ALIGN_R = -3, TB_LINECOLOR = -4, TB_FILLCOLOR = -5, TB_FONT = -6, TB_SIZE = -7, TB_NEWSLIDE = -8, TB_DESIGN = -9 };
			static const int acts[] = { A_BOLD, A_ITALIC, A_UNDERLINE, A_TEXTCOLOR, TB_ALIGN_L, TB_ALIGN_C, TB_ALIGN_R, TB_FONT, TB_SIZE, TB_LINECOLOR, TB_FILLCOLOR, TB_NEWSLIDE, TB_DESIGN };
			if (i < (int)LEN(acts)) {
				if (acts[i] == TB_NEWSLIDE) {
					Window ch;
					PMWL_XLATE(wl, dpy, win, pm_root, tool_btn[i].x, MENU_H + TOOL_H, &menu_rx, &menu_ry, &ch);
					layout_menu(menu_rx, menu_ry);
					draw();
					return;
				}
				if (acts[i] == TB_DESIGN) { if (view_design) view_design = 0; else act(A_DESIGN_GALLERY); draw(); return; }
				if (acts[i] == TB_ALIGN_L) { act(A_ALIGN_L); }
				else if (acts[i] == TB_ALIGN_C) { act(A_ALIGN_C); }
				else if (acts[i] == TB_ALIGN_R) { act(A_ALIGN_R); }
				else if (acts[i] == TB_LINECOLOR) { do_line_color_dialog(); }
				else if (acts[i] == TB_FILLCOLOR) { do_fill_color_dialog(); }
				else if (acts[i] == TB_FONT) {
					MenuItem m[LEN(FONT_CHOICES)];
					for (size_t j = 0; j < LEN(FONT_CHOICES); j++) m[j] = (MenuItem){ _(FONT_CHOICES[j]), pick_font, { .s = j == 0 ? "" : FONT_CHOICES[j] } };
					int rx, ry; Window ch;
					PMWL_XLATE(wl, dpy, win, pm_root, tool_btn[i].x, MENU_H + TOOL_H, &rx, &ry, &ch);
					PMWL_POPUP(wl, m, LEN(FONT_CHOICES), rx, ry);
				}
				else if (acts[i] == TB_SIZE) { do_size_dialog(); }
				else act(acts[i]);
			}
			draw();
			return;
		}
		return;
	}
	if (e->y >= wh - STATUS_H) { status_click(e); return; }
	if (view_design && e->x >= SIDE_W) { design_click(e); return; }
	if ((e->button == Button4 || e->button == Button5) && e->x < SIDE_W) { side_scroll += e->button == Button4 ? -60 : 60; return; }
	if ((e->button == Button4 || e->button == Button5) && e->x >= SIDE_W && !view_sorter) {
		int up = e->button == Button4;
		if (e->state & ControlMask) { set_zoom(cur_zoom() * (up ? 1.1 : 1 / 1.1)); return; }   /* Ctrl+滾輪：縮放 */
		double cx, cy, cw, ch;
		canvas_rect(&cx, &cy, &cw, &ch);
		double avail_h = wh - TOP_H - STATUS_H - (show_notes ? NOTES_H : 0) - 40;
		if (e->state & ShiftMask) pan_x += up ? -60 : 60;
		else if (ch > avail_h) pan_y += up ? -60 : 60;   /* 放大了：捲動 */
		else if (up && pres->cur_slide > 0) switch_slide(pres->cur_slide - 1);   /* 沒放大：上一張／下一張 */
		else if (!up && pres->cur_slide < pres->nslide - 1) switch_slide(pres->cur_slide + 1);
		return;
	}
	if (view_sorter && e->x >= SIDE_W) {
		long t = now_ms();
		static long last_click_ms;
		static int last_click_idx = -2;
		if (e->button == Button3) {
			for (int i = 0; i < n_sorter; i++) if (in_rect(sorter_rect[i], e->x, e->y)) switch_slide(i);
			draw();
			slide_menu(e);
			return;
		}
		if (e->button != Button1) return;
		for (int i = 0; i < n_sorter; i++) {
			if (!in_rect(sorter_rect[i], e->x, e->y)) continue;
			int dbl = t - last_click_ms < 400 && last_click_idx == i;
			last_click_ms = t; last_click_idx = i;
			switch_slide(i);
			if (dbl) view_sorter = 0;
			return;
		}
		return;
	}
	if (show_notes && !view_sorter && e->y >= notes_y()) {
		if (editing_shape >= 0) end_text_edit();
		start_notes_edit();
		return;
	}
	if (editing_notes) end_notes_edit();
	if (e->x < SIDE_W) {
		if (e->button == Button3) {
			for (int i = 0; i < nthumb; i++)
				if (in_rect((Rect){ thumb_rect[i].x - 4, thumb_rect[i].y - 4, thumb_rect[i].w + 8, thumb_rect[i].h + 8 }, e->x, e->y)) switch_slide(i);
			draw();
			slide_menu(e);
			return;
		}
		if (e->button != Button1) return;
		for (int i = 0; i < nthumb; i++) {
			if (in_rect((Rect){ thumb_rect[i].x - 4, thumb_rect[i].y - 4, thumb_rect[i].w + 8, thumb_rect[i].h + 8 }, e->x, e->y)) {
				switch_slide(i);
				drag_mode = 3;
				drag_slide_from = i;
				drag_slide_over = i;
				drag_start_y = e->y;
				return;
			}
		}
		return;
	}
	if (e->button == Button3) { canvas_menu(e); return; }
	if (e->button == Button1) {
		double sx, sy;
		screen_to_slide(e->x, e->y, &sx, &sy);
		if (sel_shape >= 0 && sel_shape < CURSLIDE->nshape) {
			for (int k = 0; k < 4; k++) {
				if (in_rect(handle_rects[k], e->x, e->y)) {
					if (editing_shape >= 0) end_text_edit();
					push_undo();
					drag_mode = 2; drag_handle = k;
					Shape *sh = &CURSLIDE->shape[sel_shape];
					drag_orig_x = sh->x; drag_orig_y = sh->y; drag_orig_w = sh->w; drag_orig_h = sh->h;
					drag_start_x = sx; drag_start_y = sy;
					suppress_click = 0;
					return;
				}
			}
		}
		int hit = hit_shape(sx, sy);
		long t = now_ms();
		static long last_click_ms;
		static int last_click_idx = -2;
		int dbl = t - last_click_ms < 400 && last_click_idx == hit && hit >= 0;
		last_click_ms = t;
		last_click_idx = hit;
		if (editing_shape >= 0 && editing_shape != hit) end_text_edit();
		if (dbl && hit >= 0 && CURSLIDE->shape[hit].kind == SHAPE_TEXT) { start_text_edit(hit); draw(); return; }
		if (hit >= 0) {
			sel_shape = hit;
			push_undo();
			Shape *sh = &CURSLIDE->shape[hit];
			drag_mode = 1;
			drag_orig_x = sh->x; drag_orig_y = sh->y;
			drag_start_x = sx; drag_start_y = sy;
			suppress_click = 0;
		} else {
			sel_shape = -1;
		}
	}
}

static void on_motion(XMotionEvent *e)
{
	if (slider_drag) { set_zoom(pm_zoom_slider_at(&zoombar, e->x)); return; }
	if (drag_mode == 3) {
		double rel = e->y - drag_start_y;
		if (fabs(rel) > 3) suppress_click = 1;
		double thumb_w = SIDE_W - THUMB_GAP * 2;
		double thumb_h = thumb_w * pres->page_h / pres->page_w;
		double y0 = TOP_H + SIDE_TOP - side_scroll;
		int over = (int)((e->y - y0 + (thumb_h + THUMB_GAP + 12) / 2.0) / (thumb_h + THUMB_GAP + 12));
		if (over < 0) over = 0;
		if (over > pres->nslide) over = pres->nslide;
		drag_slide_over = over;
		return;
	}
	if (drag_mode == 0 || e->x < SIDE_W || e->y < TOP_H) return;
	double sx, sy;
	screen_to_slide(e->x, e->y, &sx, &sy);
	if (fabs(sx - drag_start_x) > 1 || fabs(sy - drag_start_y) > 1) suppress_click = 1;
	Shape *sh = sel_shape_ptr();
	if (!sh) return;
	if (drag_mode == 1) {
		sh->x = drag_orig_x + (sx - drag_start_x);
		sh->y = drag_orig_y + (sy - drag_start_y);
		set_modified();
	} else if (drag_mode == 2) {
		double dx = sx - drag_start_x, dy = sy - drag_start_y;
		double x0 = drag_orig_x, y0 = drag_orig_y, x1 = drag_orig_x + drag_orig_w, y1 = drag_orig_y + drag_orig_h;
		if (drag_handle == 0) { x0 += dx; y0 += dy; }
		else if (drag_handle == 1) { x1 += dx; y0 += dy; }
		else if (drag_handle == 2) { x0 += dx; y1 += dy; }
		else { x1 += dx; y1 += dy; }
		if (x1 - x0 < 10) { if (drag_handle == 0 || drag_handle == 2) x0 = x1 - 10; else x1 = x0 + 10; }
		if (y1 - y0 < 10) { if (drag_handle == 0 || drag_handle == 1) y0 = y1 - 10; else y1 = y0 + 10; }
		sh->x = x0; sh->y = y0; sh->w = x1 - x0; sh->h = y1 - y0;
		set_modified();
	}
}

static void on_release(void)
{
	if (drag_mode == 3) {
		if (drag_slide_over >= 0 && drag_slide_from >= 0 && drag_slide_over != drag_slide_from && drag_slide_over != drag_slide_from + 1) {
			push_undo();
			int to = drag_slide_over > drag_slide_from ? drag_slide_over - 1 : drag_slide_over;
			pres_move_slide(pres, drag_slide_from, to);
			pres->cur_slide = to;
			set_modified();
		}
	}
	drag_mode = 0;
	drag_slide_from = drag_slide_over = -1;
}

/* ------------------------------------------------------------------ */
/* 鍵盤                                                                 */
/* ------------------------------------------------------------------ */

static XIC xic;

static void handle_key(XKeyEvent *ev)
{
	char keybuf[64];
	KeySym ks;
	Status status = 0;
	int keylen = pmwl_xkey(ev, keybuf, sizeof keybuf - 1, &ks, NULL);   /* 原生 Wayland 轉出來的事件 */
	if (keylen < 0) keylen = xic ? Xutf8LookupString(xic, ev, keybuf, sizeof keybuf - 1, &ks, &status) : XLookupString(ev, keybuf, sizeof keybuf - 1, &ks, NULL);
	if (keylen < 0 || status == XBufferOverflow) keylen = 0;
	keybuf[keylen] = 0;
	int ctrl = (ev->state & ControlMask) != 0, shift = (ev->state & ShiftMask) != 0;

	if (ks == XK_F5) { enter_present(); return; }
	if (view_design && ks == XK_Escape) { view_design = 0; return; }

	if (ctrl && editing_shape < 0 && !editing_notes) {
		switch (ks) {
		case XK_n: case XK_N: act(A_NEW); draw(); return;
		case XK_o: case XK_O: act(A_OPEN); draw(); return;
		case XK_s: case XK_S: act(shift ? A_SAVEAS : A_SAVE); draw(); return;
		case XK_z: case XK_Z: if (shift) do_redo(); else do_undo(); draw(); return;
		case XK_y: case XK_Y: do_redo(); draw(); return;
		case XK_b: case XK_B: act(A_BOLD); draw(); return;
		case XK_i: case XK_I: act(A_ITALIC); draw(); return;
		case XK_u: case XK_U: act(A_UNDERLINE); draw(); return;
		case XK_q: case XK_Q: confirm_close(); return;
		case XK_c: case XK_C: act(A_COPY); draw(); return;
		case XK_x: case XK_X: act(A_CUT); draw(); return;
		case XK_v: case XK_V: act(A_PASTE); draw(); return;
		case XK_d: case XK_D: act(A_DUP_SHAPE); draw(); return;
		case XK_m: case XK_M: act(A_SLIDE_NEW_QUICK); draw(); return;
		default: return;
		}
	}

	if (editing_shape >= 0) {
		switch (ks) {
		case XK_Escape: end_text_edit(); draw(); return;
		case XK_Return: case XK_KP_Enter: edit_insert("\n", 1); draw(); return;
		case XK_Left: edit_move(-1); draw(); return;
		case XK_Right: edit_move(1); draw(); return;
		case XK_BackSpace: edit_backspace(); draw(); return;
		case XK_Delete: edit_delete_fwd(); draw(); return;
		}
		if (keylen > 0 && (unsigned char)keybuf[0] >= 0x20) { edit_insert(keybuf, (size_t)keylen); draw(); }
		return;
	}

	if (editing_notes) {
		switch (ks) {
		case XK_Escape: end_notes_edit(); draw(); return;
		case XK_Return: case XK_KP_Enter: notes_insert("\n", 1); draw(); return;
		case XK_BackSpace: notes_backspace(); draw(); return;
		}
		if (keylen > 0 && (unsigned char)keybuf[0] >= 0x20) { notes_insert(keybuf, (size_t)keylen); draw(); }
		return;
	}

	Shape *sh = sel_shape_ptr();
	if (sh) {
		double step = shift ? 10 : 1;
		switch (ks) {
		case XK_Left: push_undo(); sh->x -= step; set_modified(); draw(); return;
		case XK_Right: push_undo(); sh->x += step; set_modified(); draw(); return;
		case XK_Up: push_undo(); sh->y -= step; set_modified(); draw(); return;
		case XK_Down: push_undo(); sh->y += step; set_modified(); draw(); return;
		case XK_BackSpace: case XK_Delete: delete_selected(); draw(); return;
		case XK_Escape: sel_shape = -1; draw(); return;
		}
	}
	switch (ks) {
	case XK_Prior: switch_slide(pres->cur_slide - 1); draw(); return;
	case XK_Next: switch_slide(pres->cur_slide + 1); draw(); return;
	}
}

/* ------------------------------------------------------------------ */
/* 全螢幕播放                                                             */
/* ------------------------------------------------------------------ */

static void wm_fullscreen(int on)
{
	if (wl) { pmwl_fullscreen(wl, on, -1); pmwl_idle_inhibit(wl, on); return; }
	Atom state = XInternAtom(dpy, "_NET_WM_STATE", False);
	Atom fs = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
	XEvent e = { 0 };
	e.xclient.type = ClientMessage;
	e.xclient.window = win;
	e.xclient.message_type = state;
	e.xclient.format = 32;
	e.xclient.data.l[0] = on ? 1 : 0;   /* _NET_WM_STATE_ADD / _REMOVE */
	e.xclient.data.l[1] = (long)fs;
	e.xclient.data.l[2] = 0;
	e.xclient.data.l[3] = 1;
	XSendEvent(dpy, pm_root, False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
}

/* 播放用的畫法：主視窗（原生時是 wl）與 X 視窗共用 */
static cairo_t *pbegin(Paint *p, Window id, int w, int h)
{
	if (wl && id == win) { int a, b; return pmwl_begin(wl, &a, &b); }
	return pm_paint_begin(p, id, w, h);
}
static void pend(Paint *p, cairo_t *cr)
{
	if (wl) { pmwl_end(wl, cr); return; }
	pm_paint_end(p, cr, 0, 0);
}

#define TRANS_MS 350.0
#define ENTRANCE_MS 450.0

static void render_slide_shapes(cairo_t *cr, Slide *s, double ox, double oy, double scale, double entrance_t)
{
	for (int i = 0; i < s->nshape; i++) {
		Shape *sh = &s->shape[i];
		if (sh->anim == ANIM_NONE || entrance_t >= 1.0) { draw_shape(cr, sh, ox, oy, scale, 0); continue; }
		if (entrance_t <= 0.0) continue;
		double dx = sh->anim == ANIM_FLY_LEFT ? -(1 - entrance_t) * 60 : 0;
		double dy = sh->anim == ANIM_FLY_BOTTOM ? (1 - entrance_t) * 60 : 0;
		cairo_push_group(cr);
		cairo_save(cr);
		cairo_translate(cr, dx, dy);
		draw_shape(cr, sh, ox, oy, scale, 0);
		cairo_restore(cr);
		cairo_pop_group_to_source(cr);
		cairo_paint_with_alpha(cr, entrance_t);
	}
}

/* 畫某張投影片鋪滿整個 cr 的畫布（cw×ch）；entrance_t<1 時，有進場動畫的物件套用淡入／滑入效果。 */
static void render_slide_full(cairo_t *cr, int idx, double cw, double ch, double entrance_t)
{
	Slide *s = &pres->slide[idx];
	pm_rgb(cr, 0x000000);
	cairo_rectangle(cr, 0, 0, cw, ch);
	cairo_fill(cr);
	double scale = fmin(cw / pres->page_w, ch / pres->page_h);
	double ox = (cw - pres->page_w * scale) / 2, oy = (ch - pres->page_h * scale) / 2;
	design_draw_bg(cr, s, pres->page_w, pres->page_h, ox, oy, pres->page_w * scale, pres->page_h * scale);
	render_slide_shapes(cr, s, ox, oy, scale, entrance_t);
}

/* 播放時的單一畫面：trans_t<1 時正在從 prev_idx 轉場到 idx；之後才進入 idx 自己的進場動畫（entrance_t）。 */
static void present_frame(cairo_t *cr, double cw, double ch, int idx, int prev_idx, Transition trans, double trans_t, double entrance_t)
{
	if (prev_idx < 0 || trans == TRANS_NONE || trans_t >= 1.0) { render_slide_full(cr, idx, cw, ch, entrance_t); return; }
	if (trans == TRANS_FADE) {
		render_slide_full(cr, prev_idx, cw, ch, 1.0);
		cairo_push_group(cr);
		render_slide_full(cr, idx, cw, ch, 0.0);
		cairo_pop_group_to_source(cr);
		cairo_paint_with_alpha(cr, trans_t);
	} else if (trans == TRANS_SLIDE) {
		cairo_save(cr); cairo_translate(cr, -trans_t * cw, 0); render_slide_full(cr, prev_idx, cw, ch, 1.0); cairo_restore(cr);
		cairo_save(cr); cairo_translate(cr, (1 - trans_t) * cw, 0); render_slide_full(cr, idx, cw, ch, 0.0); cairo_restore(cr);
	} else {   /* TRANS_WIPE */
		render_slide_full(cr, prev_idx, cw, ch, 1.0);
		cairo_save(cr);
		cairo_rectangle(cr, 0, 0, cw * trans_t, ch);
		cairo_clip(cr);
		render_slide_full(cr, idx, cw, ch, 0.0);
		cairo_restore(cr);
	}
}

/* 等下一個畫面時間到了，還是有事件先進來；有事件回傳 1（呼叫者該去處理，通常代表使用者等不及，直接跳過動畫）。 */
static PmwEvent pend_ev;   /* 原生：等動畫時收到的按鍵／點擊，留給播放迴圈處理 */
static int has_pend_ev;
static int wait_frame_or_event(int ms)
{
	if (wl) {
		long end = now_ms() + ms;
		for (;;) {
			long left = end - now_ms();
			PmwEvent pe;
			if (!pmwl_next(&pe, left > 0 ? left : 0)) return 0;
			if (pe.type == PMW_KEY || pe.type == PMW_DOWN) { pend_ev = pe; has_pend_ev = 1; return 1; }
			/* 放開按鍵、滑鼠移動、重畫這些先丟掉（理由同 X 版） */
		}
	}
	for (;;) {
		if (!XPending(dpy)) {
			int fd = ConnectionNumber(dpy);
			fd_set fds; FD_ZERO(&fds); FD_SET(fd, &fds);
			struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
			select(fd + 1, &fds, NULL, NULL, &tv);
			if (!XPending(dpy)) return 0;
		}
		XEvent ev;
		XPeekEvent(dpy, &ev);
		/* 只有使用者真的按鍵／點滑鼠才算「等不及了」要跳過動畫；放開按鍵、滑鼠移動、
		 * Expose 這些順便冒出來的事件先吃掉丟棄，不要因為這些就打斷動畫（實際使用時
		 * 滑鼠稍微動一下就會冒出 MotionNotify，不然動畫幾乎每次都會被截斷）。 */
		if (ev.type == KeyPress || ev.type == ButtonPress) return 1;
		XNextEvent(dpy, &ev);
	}
}

/* 轉場／進場動畫播放迴圈：render 用 cw/ch 畫出 trans_t／entrance_t 當下那張畫面；使用者按鍵或點滑鼠就直接跳過，不等動畫播完。 */
static void play_phase(void (*render)(double t), double duration_ms)
{
	long t0 = now_ms();
	for (;;) {
		double t = duration_ms > 0 ? fmin(1.0, (double)(now_ms() - t0) / duration_ms) : 1.0;
		render(t);
		if (t >= 1.0) return;
		if (wait_frame_or_event(16)) return;
	}
}

static int present_idx, present_prev;
static double present_cw, present_ch;
static Window present_win;

static void present_render_cb(double t)
{
	Paint p; cairo_t *cr = pbegin(&p, present_win, (int)present_cw, (int)present_ch);
	present_frame(cr, present_cw, present_ch, present_idx, present_prev, pres->slide[present_idx].transition, t, 0.0);
	pend(&p, cr);
}

static void entrance_render_cb(double t)
{
	Paint p; cairo_t *cr = pbegin(&p, present_win, (int)present_cw, (int)present_ch);
	render_slide_full(cr, present_idx, present_cw, present_ch, t);
	pend(&p, cr);
}

static int slide_has_anim(int idx)
{
	Slide *s = &pres->slide[idx];
	for (int i = 0; i < s->nshape; i++) if (s->shape[i].anim != ANIM_NONE) return 1;
	return 0;
}

static void present_goto(int new_idx, int from_nav)
{
	int prev = present_idx;
	present_idx = new_idx;
	if (from_nav && prev != new_idx && pres->slide[new_idx].transition != TRANS_NONE) {
		present_prev = prev;
		play_phase(present_render_cb, TRANS_MS);
	}
	present_prev = -1;
	if (from_nav && slide_has_anim(new_idx)) play_phase(entrance_render_cb, ENTRANCE_MS);
	else { Paint p; cairo_t *cr = pbegin(&p, present_win, (int)present_cw, (int)present_ch); render_slide_full(cr, present_idx, present_cw, present_ch, 1.0); pend(&p, cr); }
}

/* 簡報者畫面：目前投影片縮圖、下一張縮圖、備忘稿、張數、經過時間——只有偵測到至少兩個螢幕才會開 */
static Window presenter_win;
static long present_start_ms;

static void draw_presenter_view(void)
{
	int pw, ph;
	Window root; int x, y; unsigned bw, depth;
	if (pwl) pmwl_size(pwl, &pw, &ph);
	else XGetGeometry(dpy, presenter_win, &root, &x, &y, (unsigned *)&pw, (unsigned *)&ph, &bw, &depth);
	Paint p; cairo_t *cr = (pwl ? pmwl_begin(pwl, &pw, &ph) : pm_paint_begin(&p, presenter_win, pw, ph));
	pm_rgb(cr, 0x1e1e1e);
	cairo_rectangle(cr, 0, 0, pw, ph);
	cairo_fill(cr);

	double cur_w = pw - 40, cur_h = cur_w * pres->page_h / pres->page_w;
	if (cur_h > ph * 0.5) { cur_h = ph * 0.5; cur_w = cur_h * pres->page_w / pres->page_h; }
	cairo_save(cr);
	cairo_translate(cr, 20, 20);
	render_slide_full(cr, present_idx, cur_w, cur_h, 1.0);
	cairo_restore(cr);

	pm_font(cr, 13, 0);
	pm_rgb(cr, 0xaaaaaa);
	char numbuf[32]; snprintf(numbuf, sizeof numbuf, "%d / %d", present_idx + 1, pres->nslide);
	pm_text(cr, 20, 20 + cur_h + 20, numbuf);
	long el = (now_ms() - present_start_ms) / 1000;
	char timebuf[32]; snprintf(timebuf, sizeof timebuf, "%02ld:%02ld", el / 60, el % 60);
	pm_text(cr, pw - 60, 20 + cur_h + 20, timebuf);

	if (present_idx + 1 < pres->nslide) {
		double nx = 20, ny = 20 + cur_h + 44, nw = cur_w * 0.55, nh = nw * pres->page_h / pres->page_w;
		pm_rgb(cr, 0x888888);
		pm_text(cr, nx, ny - 6, _("下一張"));
		cairo_save(cr);
		cairo_translate(cr, nx, ny);
		cairo_rectangle(cr, 0, 0, nw, nh);
		cairo_clip(cr);
		double s2 = fmin(nw / cur_w, nh / cur_h);
		cairo_scale(cr, s2, s2);
		render_slide_full(cr, present_idx + 1, cur_w, cur_h, 1.0);
		cairo_restore(cr);
	}

	double notes_y = 20 + cur_h + 44 + cur_h * 0.55 + 20;
	pm_rgb(cr, 0x888888);
	pm_text(cr, 20, notes_y, _("備忘稿"));
	pm_rgb(cr, 0xe8e8e8);
	const char *notes = pres->slide[present_idx].notes;
	if (notes && notes[0]) {
		double ty = notes_y + 22;
		const char *line = notes;
		for (;;) {
			const char *nl = strchr(line, '\n');
			size_t n = nl ? (size_t)(nl - line) : strlen(line);
			char buf[512]; size_t bl = n < sizeof buf - 1 ? n : sizeof buf - 1;
			memcpy(buf, line, bl); buf[bl] = 0;
			if (ty < ph - 10) pm_text(cr, 20, ty, buf);
			ty += 20;
			if (!nl) break;
			line = nl + 1;
		}
	}
	if (pwl) pmwl_end(pwl, cr); else pm_paint_end(&p, cr, 0, 0);
}

static void enter_present_ex(int fullscreen)
{
	end_text_edit();
	presenting = 1;
	present_start_ms = now_ms();
	present_idx = pres->cur_slide;
	present_prev = -1;
	present_win = win;
	present_cw = ww; present_ch = wh;
	presenter_win = None;

	int dual = 0;
	if (fullscreen) {
		if (wl) { Rect outs[8]; if (pmwl_outputs(outs, 8) >= 2) dual = 1; }
		else { pm_update_monitors(); if (nmons >= 2) dual = 1; }
	}

	if (dual && wl) {
		/* 原生：投影在目前的螢幕（全螢幕），簡報者畫面是另一個螢幕上的全螢幕視窗 */
		Rect outs[8];
		int no = pmwl_outputs(outs, 8);
		int audience = MAX(0, pmwl_window_output(wl));
		int presenter = (audience + 1) % no;
		wm_fullscreen(1);
		pwl = pmwl_window(_("簡報者畫面"), "pomelo-slides", 640, 400, 0, 0, NULL);
		if (pwl) { pmwl_fullscreen(pwl, 1, presenter); presenter_win = PMWL_XID(pwl); }
	} else if (dual) {
		int audience_mon = pm_pointer_mon();
		int presenter_mon = (audience_mon + 1) % nmons;
		XMoveWindow(dpy, win, mons[audience_mon].x, mons[audience_mon].y);
	if (dpy) XFlush(dpy);
		wm_fullscreen(1);
		XSetWindowAttributes pwa = { .background_pixel = 0x1e1e1e, .override_redirect = True,
		                             .event_mask = ExposureMask | KeyPressMask | ButtonPressMask | StructureNotifyMask };
		presenter_win = XCreateWindow(dpy, pm_root, mons[presenter_mon].x, mons[presenter_mon].y,
		                              (unsigned)mons[presenter_mon].w, (unsigned)mons[presenter_mon].h, 0,
		                              CopyFromParent, InputOutput, CopyFromParent, CWBackPixel | CWOverrideRedirect | CWEventMask, &pwa);
		XMapRaised(dpy, presenter_win);
	if (dpy) XFlush(dpy);
	} else if (fullscreen) {
		wm_fullscreen(1);
	if (dpy) XFlush(dpy);
	}

	present_goto(present_idx, 0);
	if (presenter_win != None) draw_presenter_view();

	for (;;) {
		XEvent ev;
		if (wl) {
			PmwEvent pe;
			if (has_pend_ev) { pe = pend_ev; has_pend_ev = 0; }
			else if (!pmwl_next(&pe, -1)) continue;
			if (pe.type == PMW_CONF) continue;
			if (!pmwl_to_xevent(&pe, &ev)) continue;
		} else {
		XNextEvent(dpy, &ev);
		if (XFilterEvent(&ev, None)) continue;
		}
		int advance = 0, retreat = 0, quit = 0;
		if (ev.type == KeyPress) {
			KeySym ks;
			if (pmwl_xkey(&ev.xkey, NULL, 0, NULL, &ks) < 0) ks = XLookupKeysym(&ev.xkey, 0);
			if (ks == XK_Escape || ks == XK_q || ks == XK_Q) quit = 1;
			else if (ks == XK_Right || ks == XK_Down || ks == XK_space || ks == XK_Page_Down) advance = 1;
			else if (ks == XK_Left || ks == XK_Up || ks == XK_BackSpace || ks == XK_Page_Up) retreat = 1;
		} else if (ev.type == ButtonPress) {
			if (ev.xbutton.button == Button1) advance = 1;
			else if (ev.xbutton.button == Button3) retreat = 1;
		} else if (ev.type == ConfigureNotify && ev.xconfigure.window == present_win) {
			present_cw = ev.xconfigure.width; present_ch = ev.xconfigure.height;
			if (!fullscreen) { ww = ev.xconfigure.width; wh = ev.xconfigure.height; }
			Paint p; cairo_t *cr = pbegin(&p, present_win, (int)present_cw, (int)present_ch);
			render_slide_full(cr, present_idx, present_cw, present_ch, 1.0);
			pend(&p, cr);
		} else if (ev.type == Expose && ev.xexpose.window == present_win) {
			Paint p; cairo_t *cr = pbegin(&p, present_win, (int)present_cw, (int)present_ch);
			render_slide_full(cr, present_idx, present_cw, present_ch, 1.0);
			pend(&p, cr);
		} else if (ev.type == Expose && ev.xexpose.window == presenter_win) {
			draw_presenter_view();
		} else if (ev.type == ClientMessage && wl) quit = 1;
		if (quit) break;
		if (advance && present_idx < pres->nslide - 1) { present_goto(present_idx + 1, 1); if (presenter_win != None) draw_presenter_view(); }
		else if (retreat && present_idx > 0) { present_goto(present_idx - 1, 1); if (presenter_win != None) draw_presenter_view(); }
	}

	pres->cur_slide = present_idx;
	if (pwl) { pmwl_destroy(pwl); pwl = NULL; presenter_win = None; }
	else if (presenter_win != None) { XDestroyWindow(dpy, presenter_win); presenter_win = None; }
	if (fullscreen) wm_fullscreen(0);
	presenting = 0;
	if (dpy) XFlush(dpy);
}

static void enter_present(void) { enter_present_ex(1); }
static void enter_preview(void) { enter_present_ex(0); }

static void on_configure(int w, int h) { ww = w; wh = h; }

static cairo_surface_t *icon(int size);

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	if (argc > 1 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
		printf("%s: pomelo-slides [%s]\n", _("用法"), _("檔案"));
		return 0;
	}
	setlocale(LC_ALL, "");
	app_icon = icon;
	/* Wayland 工作階段（POMELO_BACKEND=x11 可強制走 X）：原生視窗，不開 X 連線 */
	int native = pmwl_connect();
	if (native) pm_ui_native = 1;
	else if (!(dpy = XOpenDisplay(NULL))) { fprintf(stderr, "pomelo-slides: %s\n", _("無法開啟 X display")); return 1; }
	struct sigaction sa = { .sa_handler = SIG_IGN, .sa_flags = SA_NOCLDWAIT };
	sigaction(SIGCHLD, &sa, NULL);
	pm_conf_load();
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), pm_conf_num("appearance.font_size", 13),
	        pm_conf_int("appearance.dark", 0), pm_conf_get("appearance.icon_theme", "Yaru"));
	pm_set_theme(pm_conf_int("appearance.dark", 0), (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16));

	pres = pres_new();
	layout_slide(&pres->slide[0], LAYOUT_TITLE, &design_plain);
	cur_is_pptx = 0;

	if (native) {
		wl = pmwl_window(_("簡報"), "pomelo-slides", ww, wh, 520, 400, NULL);
		if (!wl) { fprintf(stderr, "pomelo-slides: %s\n", _("無法開啟 Wayland 視窗")); return 1; }
		win = PMWL_XID(wl);
		static const char *const uri[] = { "text/uri-list" };
		pmwl_dnd_target(wl, uri, 1, PMWL_DND_COPY);   /* 拖檔案進來開啟 */
		set_title();
		if (argc > 1 && argv[1][0] != '-') load_file(argv[1]);
		goto loop;
	}
	XSetWindowAttributes wa = { .background_pixel = 0xffffff, .bit_gravity = NorthWestGravity, .backing_store = WhenMapped,
	                            .event_mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask |
	                                          PointerMotionMask | LeaveWindowMask | StructureNotifyMask | FocusChangeMask };
	win = XCreateWindow(dpy, pm_root, 0, 0, ww, wh, 0, CopyFromParent, InputOutput, CopyFromParent,
	                    CWBackPixel | CWBitGravity | CWBackingStore | CWEventMask, &wa);
	XClassHint ch = { "pomelo-slides", "Pomelo-slides" };
	XSizeHints *sz = XAllocSizeHints();
	sz->flags = PMinSize;
	sz->min_width = 520; sz->min_height = 400;
	XWMHints wm = { .flags = InputHint, .input = True };
	XSetWMProperties(dpy, win, NULL, NULL, NULL, 0, sz, &wm, &ch);
	XFree(sz);
	Atom a_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
	XSetWMProtocols(dpy, win, &a_delete, 1);
	long pid = getpid();
	XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_PID", False), XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&pid, 1);
	cairo_surface_t *is = icon(64);
	unsigned long *id = malloc((2 + 64 * 64) * sizeof(unsigned long));
	id[0] = 64; id[1] = 64;
	unsigned *px = (unsigned *)cairo_image_surface_get_data(is);
	for (int i = 0; i < 64 * 64; i++) id[2 + i] = px[i];
	XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_ICON", False), XA_CARDINAL, 32, PropModeReplace, (unsigned char *)id, 2 + 64 * 64);
	free(id);
	cairo_surface_destroy(is);
	set_title();
	static XIM xim;
	pm_xim_attach(dpy, &xim, &xic, win);
	pm_conf_watch(dpy);
	XMapWindow(dpy, win);
	if (argc > 1 && argv[1][0] != '-') load_file(argv[1]);

loop:;
	int xfd = dpy ? ConnectionNumber(dpy) : -1;
	for (;;) {
		int dirty = 0;
		if (wl) {
			/* 原生：事件處理跟 X 版共用（轉成 XEvent）；游標閃爍每 200 ms 醒來一次 */
			PmwEvent pe;
			int got = pmwl_next(&pe, 200);
			while (got) {
				XEvent ev;
				switch (pe.type) {
				case PMW_CONF:
					pm_set_theme(pm_conf_int("appearance.dark", 0), (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16));
					dirty = 1;
					break;
				case PMW_DND_DROP: {   /* 拖進來的檔案：開第一個 */
					char **dropped;
					int nd = pmwl_dnd_files(&dropped);
					if (nd > 0) { load_file(dropped[0]); set_title(); pm_dnd_free(dropped, nd); dirty = 1; }
					break;
				}
				default:
					if (!pmwl_to_xevent(&pe, &ev)) break;
					switch (ev.type) {
					case Expose: dirty = 1; break;
					case ConfigureNotify: on_configure(ev.xconfigure.width, ev.xconfigure.height); dirty = 1; break;
					case KeyPress: handle_key(&ev.xkey); dirty = 1; break;
					case ButtonPress: on_button(&ev.xbutton); dirty = 1; break;
					case ButtonRelease: if (ev.xbutton.button == Button1) { slider_drag = 0; on_release(); dirty = 1; } break;
					case MotionNotify: on_motion(&ev.xmotion); if (drag_mode || slider_drag) dirty = 1; break;
					case ClientMessage: if (ev.xclient.data.l[0] == PMWL_XCLOSE) confirm_close(); break;
					}
				}
				got = pmwl_next(&pe, 0);
			}
			long now = now_ms();
			if (now >= cursor_blink_at) { cursor_visible = !cursor_visible; cursor_blink_at = now + 500; dirty = 1; }
			if (dirty) { set_title(); draw(); }
			continue;
		}
		while (XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			if (XFilterEvent(&ev, None)) continue;
			switch (ev.type) {
			case Expose: if (!ev.xexpose.count) dirty = 1; break;
			case ConfigureNotify: on_configure(ev.xconfigure.width, ev.xconfigure.height); dirty = 1; break;
			case KeyPress: handle_key(&ev.xkey); dirty = 1; break;
			case ButtonPress: on_button(&ev.xbutton); dirty = 1; break;
			case ButtonRelease: if (ev.xbutton.button == Button1) { slider_drag = 0; on_release(); dirty = 1; } break;
			case MotionNotify: on_motion(&ev.xmotion); if (drag_mode || slider_drag) dirty = 1; break;
			case FocusIn: if (xic) XSetICFocus(xic); break;
			case FocusOut: if (xic) XUnsetICFocus(xic); break;
			case ClientMessage: if ((Atom)ev.xclient.data.l[0] == a_delete) confirm_close(); break;
			case MappingNotify: XRefreshKeyboardMapping(&ev.xmapping); break;
			case PropertyNotify:
				if (pm_conf_changed(dpy, &ev)) {
					pm_set_theme(pm_conf_int("appearance.dark", 0), (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16));
					dirty = 1;
				}
				break;
			}
		}
		long now = now_ms();
		if (now >= cursor_blink_at) { cursor_visible = !cursor_visible; cursor_blink_at = now + 500; dirty = 1; }
		if (dirty) { set_title(); draw(); }
		struct timeval tv = { 0, 200000 };
		fd_set fds;
		FD_ZERO(&fds);
		FD_SET(xfd, &fds);
	if (dpy) XFlush(dpy);
		if (!XPending(dpy)) select(xfd + 1, &fds, NULL, NULL, &tv);
	}
}

/* ------------------------------------------------------------------ */
/* 圖示                                                                 */
/* ------------------------------------------------------------------ */

static cairo_surface_t *icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 8, 0, 120);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.95, 0.55, 0.20);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.80, 0.35, 0.08);
	pm_rrect(cr, 10, 24, 108, 80, 10, 10);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	cairo_set_source_rgb(cr, 1, 1, 1);
	pm_rrect(cr, 22, 34, 84, 60, 4, 4);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 0.90, 0.45, 0.15);
	cairo_move_to(cr, 40, 80);
	cairo_line_to(cr, 60, 50);
	cairo_line_to(cr, 76, 68);
	cairo_line_to(cr, 92, 44);
	cairo_line_to(cr, 92, 80);
	cairo_close_path(cr);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 0.20, 0.70, 0.45);
	cairo_arc(cr, 44, 48, 8, 0, 2 * M_PI);
	cairo_fill(cr);
	cairo_destroy(cr);
	return s;
}
