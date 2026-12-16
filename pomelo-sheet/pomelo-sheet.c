/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-sheet — Pomelo 試算表
 *
 * 開啟、編輯、存檔 .xlsx（Excel）與 .ods（OpenDocument Spreadsheet）。試算表模型、公式引擎、
 * 檔案格式都是自己寫的（見 sheet.h / formula.h / xlsx.h / ods.h），不依賴 LibreOffice 或其他外部程式。
 *
 * 用法：pomelo-sheet [檔案]
 * 快捷鍵：Ctrl+N 新檔、Ctrl+O 開啟、Ctrl+S 儲存、Ctrl+Shift+S 另存新檔、Ctrl+F 尋找、
 *   Ctrl+Z/Y 復原／重做、Ctrl+X/C/V 剪下／拷貝／貼上、Ctrl+B/I/U 粗體／斜體／底線、
 *   方向鍵移動、Shift+方向鍵擴大選取範圍、F2 編輯目前的儲存格、Tab／Enter 確認編輯並移動、
 *   Delete／Backspace 清空選取範圍的內容。
 *
 * 已知限制：欄寬／列高只能用預設值，不能拖曳調整；儲存格編輯是單行輸入，不支援跨行；
 * 剪貼簿只能貼純文字（跨應用程式貼上不會保留格式，公式會因為文字本身就是 "=..." 而保留；
 * 在編輯格裡點滑鼠只會把游標移到最後面，不是點到哪裡游標就到哪裡）；尋找只在目前工作表內找；
 * 插入或刪除列／欄時，其他儲存格裡公式參照的位址不會跟著調整（例如 C1 有公式 "=A1"，在上面
 * 插入一列之後 A1 的內容搬到 A2，但 C1（現在變成 C2）的公式還是寫 "=A1"，不會自動改成 "=A2"）；
 * 不支援凍結窗格、儲存格合併、樞紐分析表、圖表、條件式格式、列印。
 */
#define _GNU_SOURCE
#include "sheet.h"
#include "formula.h"
#include "xlsx.h"
#include "ods.h"
#include "tools.h"
#include <pomelo.h>
#include <pomelo-wl.h>
#include <pomelo-dnd.h>
#include <pomelo-widgets.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include <math.h>

#define MENU_H 30
#define TOOL_H 40
#define FBAR_H 28
#define TOP_H (MENU_H + TOOL_H + FBAR_H)
#define TAB_H 28
#define STATUS_H 26   /* 最下面的狀態列：選取範圍的平均值／項目個數／加總、縮放 */
#define HDR_W 48
#define HDR_H 22
#define MAX_UNDO 60
#define UNDO_BYTES (16 * 1024 * 1024)

#define CURSHEET (&wb->sheet[wb->cur_sheet])

/* ------------------------------------------------------------------ */
/* 全域狀態                                                              */
/* ------------------------------------------------------------------ */

static Workbook *wb;
static char cur_path[PATH_MAX];
static int cur_is_xlsx;        /* 目前檔案是不是 .xlsx（否則是 .ods）；新檔預設存成 .ods */
static int modified;
static Window win;
static PmWl *wl;   /* 原生 Wayland 的視窗（NULL＝X11） */
static int ww = 900, wh = 650;
static double scroll_x, scroll_y;

static int cur_r, cur_c;         /* 作用中的儲存格（公式列顯示、打字輸入的地方） */
static int anchor_r, anchor_c;    /* 選取範圍的另一角（跟 cur_r/c 相同就是只選一格） */
static int drag_sel;
static long last_click_ms;
static int last_click_r = -1, last_click_c = -1;

static int editing;
static char edit_buf[8192];
static int edit_pos;

static long cursor_blink_at;
static int cursor_visible = 1;

static Workbook *undo_stack[MAX_UNDO], *redo_stack[MAX_UNDO];
static int undo_sheet[MAX_UNDO], undo_r[MAX_UNDO], undo_c[MAX_UNDO];
static int redo_sheet[MAX_UNDO], redo_r[MAX_UNDO], redo_c[MAX_UNDO];
static int nundo, nredo;
static size_t undo_bytes;

static char *clipbuf;
static Atom a_delete, a_utf8, a_targets, a_clipboard, a_paste, a_netname;
static Rect menu_r[5];
static int hover_menu = -1;

static cairo_surface_t *(*app_icon)(int);

static void set_title(void);
static void scroll_to_cell(void);
static void draw(void);
static void do_find_next(void);
static double grid_y0(void);
static void cell_rect(int row, int col, double *x, double *y, double *w, double *h);

/* ------------------------------------------------------------------ */
/* 小工具                                                               */
/* ------------------------------------------------------------------ */

static long now_ms(void) { return pm_now_ms(); }

static int is_xlsx_path(const char *path)
{
	const char *ext = strrchr(path, '.');
	return ext && !strcasecmp(ext, ".xlsx");
}

/* 縮放（狀態列右邊、Ctrl+滾輪）：欄寬列高、儲存格的字都跟著放大縮小；欄寬列高本身（存檔用的）不變 */
static double zoom = 1.0;
static PmZoomBar zoombar = { .lo = 0.25, .hi = 4.0 };
static int slider_drag;

static double colw_of(const Sheet *s, int c) { return (s->colw[c] > 0 ? s->colw[c] : s->default_colw) * zoom; }
static double rowh_of(const Sheet *s, int r) { return (s->rowh[r] > 0 ? s->rowh[r] : s->default_rowh) * zoom; }

static void sel_rect(int *r0, int *r1, int *c0, int *c1)
{
	*r0 = MIN(cur_r, anchor_r); *r1 = MAX(cur_r, anchor_r);
	*c0 = MIN(cur_c, anchor_c); *c1 = MAX(cur_c, anchor_c);
}

/* ------------------------------------------------------------------ */
/* undo／redo：整份活頁簿快照                                             */
/* ------------------------------------------------------------------ */

static void undo_drop_oldest(Workbook **stack, int *n, size_t *bytes)
{
	if (bytes) *bytes -= workbook_size_estimate(stack[0]);
	workbook_free(stack[0]);
	memmove(stack, stack + 1, (size_t)(*n - 1) * sizeof(Workbook *));
	(*n)--;
}

static void clear_redo(void)
{
	for (int i = 0; i < nredo; i++) workbook_free(redo_stack[i]);
	nredo = 0;
}

static void push_undo(void)
{
	if (nundo == MAX_UNDO) {
		undo_drop_oldest(undo_stack, &nundo, &undo_bytes);
		memmove(undo_sheet, undo_sheet + 1, (size_t)(MAX_UNDO - 1) * sizeof(int));
		memmove(undo_r, undo_r + 1, (size_t)(MAX_UNDO - 1) * sizeof(int));
		memmove(undo_c, undo_c + 1, (size_t)(MAX_UNDO - 1) * sizeof(int));
	}
	undo_stack[nundo] = workbook_clone(wb);
	undo_sheet[nundo] = wb->cur_sheet; undo_r[nundo] = cur_r; undo_c[nundo] = cur_c;
	undo_bytes += workbook_size_estimate(undo_stack[nundo]);
	nundo++;
	while (undo_bytes > UNDO_BYTES && nundo > 1) {
		undo_drop_oldest(undo_stack, &nundo, &undo_bytes);
		memmove(undo_sheet, undo_sheet + 1, (size_t)nundo * sizeof(int));
		memmove(undo_r, undo_r + 1, (size_t)nundo * sizeof(int));
		memmove(undo_c, undo_c + 1, (size_t)nundo * sizeof(int));
	}
	clear_redo();
}

static void set_modified(void) { modified = 1; }

static void do_undo(void)
{
	if (!nundo) return;
	if (nredo == MAX_UNDO) undo_drop_oldest(redo_stack, &nredo, NULL);
	redo_stack[nredo] = workbook_clone(wb);
	redo_sheet[nredo] = wb->cur_sheet; redo_r[nredo] = cur_r; redo_c[nredo] = cur_c;
	nredo++;
	workbook_free(wb);
	nundo--;
	wb = undo_stack[nundo];
	wb->cur_sheet = undo_sheet[nundo]; cur_r = undo_r[nundo]; cur_c = undo_c[nundo];
	anchor_r = cur_r; anchor_c = cur_c;
	undo_bytes -= workbook_size_estimate(wb);
	editing = 0;
	set_modified();
}

static void do_redo(void)
{
	if (!nredo) return;
	if (nundo == MAX_UNDO) undo_drop_oldest(undo_stack, &nundo, &undo_bytes);
	undo_stack[nundo] = workbook_clone(wb);
	undo_sheet[nundo] = wb->cur_sheet; undo_r[nundo] = cur_r; undo_c[nundo] = cur_c;
	undo_bytes += workbook_size_estimate(undo_stack[nundo]);
	nundo++;
	workbook_free(wb);
	nredo--;
	wb = redo_stack[nredo];
	wb->cur_sheet = redo_sheet[nredo]; cur_r = redo_r[nredo]; cur_c = redo_c[nredo];
	anchor_r = cur_r; anchor_c = cur_c;
	editing = 0;
	set_modified();
}

static void reset_undo(void)
{
	for (int i = 0; i < nundo; i++) workbook_free(undo_stack[i]);
	nundo = 0; undo_bytes = 0;
	clear_redo();
}

/* ------------------------------------------------------------------ */
/* 編輯動作                                                              */
/* ------------------------------------------------------------------ */

static void switch_sheet(int idx)
{
	if (idx < 0 || idx >= wb->nsheet) return;
	wb->cur_sheet = idx;
	Sheet *s = CURSHEET;
	if (cur_r >= s->nrow) cur_r = s->nrow - 1;
	if (cur_c >= s->ncol) cur_c = s->ncol - 1;
	anchor_r = cur_r; anchor_c = cur_c;
	scroll_x = scroll_y = 0;
	editing = 0;
}

static void start_edit(const char *preset)
{
	if (preset) {
		snprintf(edit_buf, sizeof edit_buf, "%s", preset);
	} else {
		Cell *c = sheet_cell(CURSHEET, cur_r, cur_c);
		char *t = c ? cell_input_text(c) : strdup("");
		snprintf(edit_buf, sizeof edit_buf, "%s", t);
		free(t);
	}
	edit_pos = (int)strlen(edit_buf);
	editing = 1;
}

static void edit_insert(const char *s, size_t n)
{
	size_t cur = strlen(edit_buf);
	if (cur + n + 1 > sizeof edit_buf) n = sizeof edit_buf - 1 - cur;
	memmove(edit_buf + edit_pos + n, edit_buf + edit_pos, cur - (size_t)edit_pos + 1);
	memcpy(edit_buf + edit_pos, s, n);
	edit_pos += (int)n;
}

static void start_edit_typed(const char *s, size_t n)
{
	edit_buf[0] = 0;
	edit_pos = 0;
	editing = 1;
	edit_insert(s, n);
}

static void edit_backspace(void)
{
	if (edit_pos <= 0) return;
	int off = edit_pos - 1;
	while (off > 0 && ((unsigned char)edit_buf[off] & 0xc0) == 0x80) off--;
	memmove(edit_buf + off, edit_buf + edit_pos, strlen(edit_buf + edit_pos) + 1);
	edit_pos = off;
}

static void edit_delete_fwd(void)
{
	int len = (int)strlen(edit_buf);
	if (edit_pos >= len) return;
	int off = edit_pos + 1;
	while (off < len && ((unsigned char)edit_buf[off] & 0xc0) == 0x80) off++;
	memmove(edit_buf + edit_pos, edit_buf + off, (size_t)(len - off) + 1);
}

static void edit_move(int dir)
{
	int len = (int)strlen(edit_buf);
	if (dir < 0) {
		if (edit_pos <= 0) return;
		edit_pos--;
		while (edit_pos > 0 && ((unsigned char)edit_buf[edit_pos] & 0xc0) == 0x80) edit_pos--;
	} else {
		if (edit_pos >= len) return;
		edit_pos++;
		while (edit_pos < len && ((unsigned char)edit_buf[edit_pos] & 0xc0) == 0x80) edit_pos++;
	}
}

static void grow_to(int r, int c) { sheet_ensure(CURSHEET, r, c); }

static void commit_edit(int dr, int dc)
{
	push_undo();
	Cell *c = sheet_cell_grow(CURSHEET, cur_r, cur_c);
	cell_set_input(c, edit_buf);
	workbook_recalc(wb);
	editing = 0;
	set_modified();
	cur_r = MAX(0, cur_r + dr);
	cur_c = MAX(0, cur_c + dc);
	grow_to(cur_r, cur_c);
	anchor_r = cur_r; anchor_c = cur_c;
	scroll_to_cell();
}

static void cancel_edit(void) { editing = 0; }

static void delete_selection(void)
{
	push_undo();
	int r0, r1, c0, c1;
	sel_rect(&r0, &r1, &c0, &c1);
	Sheet *s = CURSHEET;
	for (int r = r0; r <= r1; r++)
		for (int c = c0; c <= c1; c++) { Cell *cell = sheet_cell(s, r, c); if (cell) cell_clear(cell); }
	workbook_recalc(wb);
	set_modified();
}

typedef void (*StyleFn)(CellStyle *, void *);

static void apply_style(StyleFn fn, void *ctx)
{
	push_undo();
	int r0, r1, c0, c1;
	sel_rect(&r0, &r1, &c0, &c1);
	Sheet *s = CURSHEET;
	for (int r = r0; r <= r1; r++)
		for (int c = c0; c <= c1; c++) { Cell *cell = sheet_cell_grow(s, r, c); fn(&cell->style, ctx); }
	set_modified();
}

static void fn_toggle_bold(CellStyle *st, void *ctx) { (void)ctx; st->bold = !st->bold; }
static void fn_toggle_italic(CellStyle *st, void *ctx) { (void)ctx; st->italic = !st->italic; }
static void fn_toggle_underline(CellStyle *st, void *ctx) { (void)ctx; st->underline = !st->underline; }
static void fn_set_color(CellStyle *st, void *ctx) { st->color = *(unsigned *)ctx; }
static void fn_set_bg(CellStyle *st, void *ctx) { st->bg = *(unsigned *)ctx; }
static void fn_set_font(CellStyle *st, void *ctx) { snprintf(st->font, sizeof st->font, "%s", (const char *)ctx); }
static void fn_set_size(CellStyle *st, void *ctx) { st->size = *(double *)ctx; }
static void fn_set_align(CellStyle *st, void *ctx) { st->align = *(HAlign *)ctx; }

static void set_align(HAlign a) { apply_style(fn_set_align, &a); }

/* ------------------------------------------------------------------ */
/* 工作表：插入／刪除列欄、新增／刪除／重新命名工作表                               */
/* ------------------------------------------------------------------ */

static void do_insert_rows(int below)
{
	int r0, r1, c0, c1;
	sel_rect(&r0, &r1, &c0, &c1);
	int n = r1 - r0 + 1, at = below ? r1 + 1 : r0;
	push_undo();
	for (int i = 0; i < n; i++) sheet_insert_row(CURSHEET, at);
	if (below) { anchor_r = r1 + 1; cur_r = r1 + n; } else { anchor_r = r0; cur_r = r1; }
	workbook_recalc(wb); set_modified();
}
static void do_insert_row_above(void) { do_insert_rows(0); }
static void do_insert_row_below(void) { do_insert_rows(1); }
static void do_delete_row(void)
{
	int r0, r1, c0, c1;
	sel_rect(&r0, &r1, &c0, &c1);
	push_undo();
	for (int i = r0; i <= r1; i++) sheet_delete_row(CURSHEET, r0);
	if (r0 >= CURSHEET->nrow) r0 = CURSHEET->nrow - 1;
	cur_r = anchor_r = MAX(0, r0);
	workbook_recalc(wb);
	set_modified();
}
static void do_insert_cols(int right)
{
	int r0, r1, c0, c1;
	sel_rect(&r0, &r1, &c0, &c1);
	int n = c1 - c0 + 1, at = right ? c1 + 1 : c0;
	push_undo();
	for (int i = 0; i < n; i++) sheet_insert_col(CURSHEET, at);
	if (right) { anchor_c = c1 + 1; cur_c = c1 + n; } else { anchor_c = c0; cur_c = c1; }
	workbook_recalc(wb); set_modified();
}
static void do_insert_col_left(void) { do_insert_cols(0); }
static void do_insert_col_right(void) { do_insert_cols(1); }
static void do_delete_col(void)
{
	int r0, r1, c0, c1;
	sel_rect(&r0, &r1, &c0, &c1);
	push_undo();
	for (int i = c0; i <= c1; i++) sheet_delete_col(CURSHEET, c0);
	if (c0 >= CURSHEET->ncol) c0 = CURSHEET->ncol - 1;
	cur_c = anchor_c = MAX(0, c0);
	workbook_recalc(wb);
	set_modified();
}

/* ------------------------------------------------------------------ */
/* 剪貼簿（純文字，公式用 "=..." 文字本身就會被辨識出來，格式不會保留）              */
/* ------------------------------------------------------------------ */

static char *selection_tsv(void)
{
	Sheet *s = CURSHEET;
	int r0, r1, c0, c1;
	sel_rect(&r0, &r1, &c0, &c1);
	size_t cap = 256, len = 0;
	char *out = malloc(cap);
	out[0] = 0;
	for (int r = r0; r <= r1; r++) {
		for (int c = c0; c <= c1; c++) {
			Cell *cell = sheet_cell(s, r, c);
			char *t = cell ? cell_input_text(cell) : strdup("");
			size_t tl = strlen(t);
			if (len + tl + 2 > cap) { cap = (len + tl + 2) * 2; out = realloc(out, cap); }
			memcpy(out + len, t, tl); len += tl;
			free(t);
			out[len++] = c < c1 ? '\t' : '\n';
			out[len] = 0;
		}
	}
	return out;
}

static void copy_sel(int cut)
{
	char *t = selection_tsv();
	free(clipbuf);
	clipbuf = t;
	if (wl) pmwl_clip_set(clipbuf); else XSetSelectionOwner(dpy, a_clipboard, win, CurrentTime);
	if (cut) delete_selection();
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

static void insert_pasted(const char *data, size_t n);
static void paste(void)
{
	if (wl) { char *t = pmwl_clip_get(); if (t) { insert_pasted(t, strlen(t)); free(t); } return; }
	XConvertSelection(dpy, a_clipboard, a_utf8, a_paste, win, CurrentTime);
}

static void insert_pasted(const char *data, size_t n)
{
	if (!n) return;
	push_undo();
	Sheet *s = CURSHEET;
	int r = cur_r;
	int last_r = cur_r, last_c = cur_c;
	size_t i = 0;
	while (i < n) {
		size_t j = i;
		while (j < n && data[j] != '\n') j++;
		size_t linelen = j - i;
		if (linelen && data[i + linelen - 1] == '\r') linelen--;
		int c = cur_c;
		size_t k = 0;
		for (;;) {
			size_t f = k;
			while (f < linelen && data[i + f] != '\t') f++;
			char field[1024];
			size_t fl = f - k;
			if (fl >= sizeof field) fl = sizeof field - 1;
			memcpy(field, data + i + k, fl);
			field[fl] = 0;
			Cell *cell = sheet_cell_grow(s, r, c);
			cell_set_input(cell, field);
			if (r > last_r) last_r = r;
			if (c > last_c) last_c = c;
			c++;
			if (f >= linelen) break;
			k = f + 1;
		}
		r++;
		if (j >= n) break;
		i = j + 1;
	}
	workbook_recalc(wb);
	set_modified();
	anchor_r = cur_r; anchor_c = cur_c; cur_r = last_r; cur_c = last_c;
	scroll_to_cell();
}

static void on_selnotify(XSelectionEvent *e)
{
	if (e->property == None) return;
	Atom type;
	int fmt;
	unsigned long n, extra;
	unsigned char *d = NULL;
	if (XGetWindowProperty(dpy, win, a_paste, 0, 1 << 22, True, AnyPropertyType, &type, &fmt, &n, &extra, &d) == Success && d) {
		if (n) insert_pasted((char *)d, n);
		XFree(d);
	}
}

/* ------------------------------------------------------------------ */
/* 檔案 I/O                                                             */
/* ------------------------------------------------------------------ */

static void load_file(const char *path)
{
	Workbook *nwb = is_xlsx_path(path) ? xlsx_read(path) : ods_read(path);
	if (!nwb) return;
	/* 檔案裡通常只會存有資料的範圍（省空間），但畫面上要看起來像一般空白的試算表，
	 * 不能讓格線在資料邊界就突然斷掉變成一片空白背景，所以載入後把每張工作表墊到
	 * 一個舒服的最小範圍。 */
	for (int i = 0; i < nwb->nsheet; i++) sheet_ensure(&nwb->sheet[i], MAX(nwb->sheet[i].nrow - 1, 49), MAX(nwb->sheet[i].ncol - 1, 19));
	workbook_recalc(nwb);
	workbook_free(wb);
	wb = nwb;
	cur_is_xlsx = is_xlsx_path(path);
	snprintf(cur_path, sizeof cur_path, "%s", path);
	cur_r = cur_c = anchor_r = anchor_c = 0;
	modified = 0;
	scroll_x = scroll_y = 0;
	editing = 0;
	reset_undo();
	set_title();
}

static int save_file(const char *path, int as_xlsx)
{
	int ok = as_xlsx ? xlsx_write(wb, path) : ods_write(wb, path);
	if (ok) { snprintf(cur_path, sizeof cur_path, "%s", path); cur_is_xlsx = as_xlsx; modified = 0; set_title(); }
	return ok;
}

static void new_workbook(void)
{
	workbook_free(wb);
	wb = workbook_new();
	cur_path[0] = 0;
	cur_is_xlsx = 0;
	cur_r = cur_c = anchor_r = anchor_c = 0;
	modified = 0;
	scroll_x = scroll_y = 0;
	editing = 0;
	reset_undo();
	set_title();
}

static void set_title(void)
{
	char t[PATH_MAX + 32];
	const char *name = cur_path[0] ? strrchr(cur_path, '/') : NULL;
	name = name ? name + 1 : (cur_path[0] ? cur_path : _("未命名試算表"));
	snprintf(t, sizeof t, "%s%s — %s", modified ? "• " : "", name, _("試算表"));
	if (wl) { pmwl_set_title(wl, t); return; }
	XStoreName(dpy, win, t);
	XChangeProperty(dpy, win, a_netname, a_utf8, 8, PropModeReplace, (unsigned char *)t, (int)strlen(t));
}

/* ------------------------------------------------------------------ */
/* 小對話框（跟 pomelo-writer 同一招：借用 libpomelo 的設定元件開一個小視窗）         */
/* ------------------------------------------------------------------ */

static PmUI *dlg_ui;
static int dlg_result;
static char dlg_sheetname[64];
static const char *dlg_sheetname_title;
static unsigned dlg_color;
static double dlg_size;
static char dlg_message[256];
static char dlg_find[256] = "";
static char dlg_find_status[128];
static char dlg_s_start[32], dlg_s_step[32] = "1", dlg_s_stop[32];
static int dlg_s_dir;     /* 0 往下、1 往右 */
static char dlg_k1[8], dlg_k2[8];
static int dlg_hdr, dlg_desc1, dlg_desc2;
static int dlg_mode;   /* 2=工作表名稱 3=文字顏色 4=背景顏色 5=字型大小 7=訊息 8=尋找（開啟、另存新檔改用 pm_file_dialog，確認關閉改用 pm_ask）*/

static void dlg_close(PmUI *u) { pm_ui_close(u); }

static void dlg_build(PmUI *u)
{
	dlg_ui = u;
	if (u->key == XK_Escape) { u->key = 0; dlg_result = 0; dlg_close(u); return; }
	if (dlg_mode == 2) {
		pm_ui_title(u, dlg_sheetname_title, NULL);
		pm_ui_group(u, NULL);
		if (pm_ui_entry(u, _("名稱"), dlg_sheetname, sizeof dlg_sheetname, 0)) { dlg_result = 1; dlg_close(u); }
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, "", _("確定"))) { dlg_result = 1; dlg_close(u); }
		if (pm_ui_button(u, "", _("取消"))) { dlg_result = 0; dlg_close(u); }
		pm_ui_end(u);
	} else if (dlg_mode == 3 || dlg_mode == 4) {
		pm_ui_title(u, dlg_mode == 3 ? _("文字顏色") : _("背景顏色"), NULL);
		pm_ui_group(u, NULL);
		static const unsigned swatches[] = { 0x000000, 0x5a5a5e, 0xd70015, 0xff9500, 0xffcc00, 0x34c759, 0x0a84ff, 0x5e5ce6, 0xaf52de, 0xffffff };
		int idx = 0;
		for (size_t i = 0; i < LEN(swatches); i++) if (swatches[i] == dlg_color) idx = (int)i;
		if (pm_ui_swatches(u, _("顏色"), swatches, (int)LEN(swatches), &idx)) { dlg_color = swatches[idx]; dlg_result = 1; dlg_close(u); }
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		if (dlg_mode == 4 && pm_ui_button(u, "", _("無填滿"))) { dlg_result = 2; dlg_close(u); }
		if (pm_ui_button(u, "", _("取消"))) { dlg_result = 0; dlg_close(u); }
		pm_ui_end(u);
	} else if (dlg_mode == 5) {
		pm_ui_title(u, _("字型大小"), NULL);
		pm_ui_group(u, NULL);
		pm_ui_slider(u, _("大小（點）"), &dlg_size, 6, 96);
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, "", _("確定"))) { dlg_result = 1; dlg_close(u); }
		if (pm_ui_button(u, "", _("取消"))) { dlg_result = 0; dlg_close(u); }
		pm_ui_end(u);
	} else if (dlg_mode == 9) {
		pm_ui_title(u, _("序列填滿"), NULL);
		pm_ui_group(u, NULL);
		pm_ui_entry(u, _("起始值"), dlg_s_start, sizeof dlg_s_start, 0);
		pm_ui_entry(u, _("間隔（每格加多少）"), dlg_s_step, sizeof dlg_s_step, 0);
		pm_ui_entry(u, _("終止值（選了範圍可留空）"), dlg_s_stop, sizeof dlg_s_stop, 0);
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, "", _("往下填"))) { dlg_s_dir = 0; dlg_result = 1; dlg_close(u); }
		if (pm_ui_button(u, "", _("往右填"))) { dlg_s_dir = 1; dlg_result = 1; dlg_close(u); }
		if (pm_ui_button(u, "", _("取消"))) { dlg_result = 0; dlg_close(u); }
		pm_ui_end(u);
	} else if (dlg_mode == 10) {
		pm_ui_title(u, _("排序"), NULL);
		pm_ui_group(u, NULL);
		pm_ui_switch(u, _("第一列是標題（不參與排序）"), &dlg_hdr);
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		pm_ui_entry(u, _("依照哪一欄（例如 B）"), dlg_k1, sizeof dlg_k1, 0);
		pm_ui_switch(u, _("由大到小"), &dlg_desc1);
		pm_ui_entry(u, _("再依照（可留空）"), dlg_k2, sizeof dlg_k2, 0);
		pm_ui_switch(u, _("再依照的欄由大到小"), &dlg_desc2);
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, "", _("排序"))) { dlg_result = 1; dlg_close(u); }
		if (pm_ui_button(u, "", _("取消"))) { dlg_result = 0; dlg_close(u); }
		pm_ui_end(u);
	} else if (dlg_mode == 7) {
		pm_ui_title(u, _("訊息"), NULL);
		pm_ui_note(u, dlg_message);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, "", _("好"))) { dlg_result = 1; dlg_close(u); }
		pm_ui_end(u);
	} else {
		pm_ui_title(u, _("尋找"), NULL);
		pm_ui_group(u, NULL);
		if (pm_ui_entry(u, _("尋找"), dlg_find, sizeof dlg_find, 0)) do_find_next();
		pm_ui_end(u);
		if (dlg_find_status[0]) pm_ui_note(u, dlg_find_status);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, "", _("找下一個"))) do_find_next();
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, "", _("關閉"))) { dlg_result = 0; dlg_close(u); }
		pm_ui_end(u);
	}
}

static int dlg_run(int mode, int h)
{
	dlg_mode = mode;
	dlg_result = 0;
	dlg_ui = NULL;
	pm_ui_run(_("試算表"), "pomelo-sheet", 460, h, dlg_build, NULL, 0, app_icon);
	if (dlg_ui && dpy) { XDestroyWindow(dpy, dlg_ui->win); XFlush(dpy); }   /* 原生 Wayland 的視窗 pm_ui_run 自己收掉了 */
	return dlg_result;
}

static void say(const char *msg)
{
	snprintf(dlg_message, sizeof dlg_message, "%s", msg);
	dlg_run(7, 200);
}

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
		{ "OpenDocument / Excel (.ods, .xlsx)", "ods;xlsx" }, { "OpenDocument (.ods)", "ods" }, { "Excel (.xlsx)", "xlsx" },
	};
	char dir[PATH_MAX], path[PATH_MAX];
	start_dir(dir, sizeof dir);
	if (pm_file_dialog(_("開啟"), "pomelo-sheet", app_icon, 0, dir, NULL, types, LEN(types), NULL, path, sizeof path))
		load_file(path);
}

static void do_saveas_dialog(void)
{
	/* 存檔格式以檔名的副檔名為準，沒打副檔名才照「類型」選的，對話窗會自動補上 */
	static const PmFileType types[] = { { "OpenDocument (.ods)", "ods" }, { "Excel (.xlsx)", "xlsx" } };
	char dir[PATH_MAX], path[PATH_MAX], name[256];
	int type = cur_is_xlsx;
	start_dir(dir, sizeof dir);
	if (cur_path[0]) snprintf(name, sizeof name, "%s", strrchr(cur_path, '/') ? strrchr(cur_path, '/') + 1 : cur_path);
	else snprintf(name, sizeof name, "%s.%s", _("未命名"), type ? "xlsx" : "ods");
	if (!pm_file_dialog(_("另存新檔"), "pomelo-sheet", app_icon, 1, dir, name, types, LEN(types), &type, path, sizeof path))
		return;
	if (!save_file(path, type == 1)) say(_("儲存失敗"));
}

static void do_save(void)
{
	if (!cur_path[0]) { do_saveas_dialog(); return; }
	if (!save_file(cur_path, cur_is_xlsx)) say(_("儲存失敗"));
}

static void do_new_sheet(void)
{
	dlg_sheetname_title = _("新工作表");
	snprintf(dlg_sheetname, sizeof dlg_sheetname, "%s %d", _("工作表"), wb->nsheet + 1);
	if (!dlg_run(2, 200) || !dlg_sheetname[0]) return;
	push_undo();
	wb->cur_sheet = workbook_add_sheet(wb, dlg_sheetname);
	cur_r = cur_c = anchor_r = anchor_c = 0;
	set_modified();
}

static void do_rename_sheet(void)
{
	dlg_sheetname_title = _("重新命名工作表");
	snprintf(dlg_sheetname, sizeof dlg_sheetname, "%s", CURSHEET->name);
	if (!dlg_run(2, 200) || !dlg_sheetname[0]) return;
	push_undo();
	snprintf(CURSHEET->name, sizeof CURSHEET->name, "%s", dlg_sheetname);
	set_modified();
}

static void do_delete_sheet(void)
{
	if (wb->nsheet <= 1) { say(_("至少要留一張工作表")); return; }
	push_undo();
	workbook_delete_sheet(wb, wb->cur_sheet);
	cur_r = cur_c = anchor_r = anchor_c = 0;
	set_modified();
}

static void do_color_dialog(void)
{
	Cell *c = sheet_cell(CURSHEET, cur_r, cur_c);
	dlg_color = (c && c->style.color != SCOLOR_AUTO) ? c->style.color : 0x000000;
	int r = dlg_run(3, 300);
	if (r == 1) apply_style(fn_set_color, &dlg_color);
}

static void do_bgcolor_dialog(void)
{
	Cell *c = sheet_cell(CURSHEET, cur_r, cur_c);
	dlg_color = (c && c->style.bg != SCOLOR_NONE) ? c->style.bg : 0xffcc00;
	int r = dlg_run(4, 340);
	if (r == 1) apply_style(fn_set_bg, &dlg_color);
	else if (r == 2) { unsigned none = SCOLOR_NONE; apply_style(fn_set_bg, &none); }
}

static void do_size_dialog(void)
{
	Cell *c = sheet_cell(CURSHEET, cur_r, cur_c);
	dlg_size = (c && c->style.size > 0) ? c->style.size : wb->default_size;
	if (dlg_run(5, 220)) apply_style(fn_set_size, &dlg_size);
}

/* ------------------------------------------------------------------ */
/* 填滿與排序                                                             */
/* ------------------------------------------------------------------ */

static int fill_drag;                       /* 正在拖填滿控點 */
static int fill_r0, fill_r1, fill_c0, fill_c1;   /* 拖曳開始時的來源範圍 */
static int fill_tr, fill_tc;                 /* 目前拖到哪一格 */
static long fill_click_ms;

/* 選取範圍右下角的小方塊（螢幕座標）；不在畫面內回傳 0 */
static int fill_handle_pos(double *hx, double *hy)
{
	int a, b, c, d;
	sel_rect(&a, &b, &c, &d);
	double x, y, w, h;
	cell_rect(b, d, &x, &y, &w, &h);
	*hx = x + w; *hy = y + h;
	return *hx > HDR_W && *hx < ww && *hy > grid_y0() && *hy < wh - TAB_H - STATUS_H + 4;
}

/* 目前拖到哪個方向、幾格；沒有要填回傳 0 */
static int fill_plan(FillDir *dir, int *count)
{
	int dv = fill_tr > fill_r1 ? fill_tr - fill_r1 : fill_tr < fill_r0 ? fill_tr - fill_r0 : 0;
	int dh = fill_tc > fill_c1 ? fill_tc - fill_c1 : fill_tc < fill_c0 ? fill_tc - fill_c0 : 0;
	if (!dv && !dh) return 0;
	if (abs(dv) >= abs(dh)) { *dir = dv > 0 ? FILL_DOWN : FILL_UP; *count = abs(dv); }
	else { *dir = dh > 0 ? FILL_RIGHT : FILL_LEFT; *count = abs(dh); }
	return 1;
}

static void fill_apply(FillDir dir, int count, int copy)
{
	push_undo();
	fill_extend(CURSHEET, fill_r0, fill_r1, fill_c0, fill_c1, dir, count, copy);
	workbook_recalc(wb);
	set_modified();
	/* 選取範圍擴大到包含新填的部分 */
	int r0 = fill_r0, r1 = fill_r1, c0 = fill_c0, c1 = fill_c1;
	if (dir == FILL_DOWN) r1 += count; else if (dir == FILL_UP) r0 = MAX(0, r0 - count);
	else if (dir == FILL_RIGHT) c1 += count; else c0 = MAX(0, c0 - count);
	anchor_r = r0; anchor_c = c0; cur_r = r1; cur_c = c1;
	grow_to(r1, c1);
}

static void fill_finish(unsigned state)
{
	if (!fill_drag) return;
	fill_drag = 0;
	FillDir dir; int count;
	if (fill_plan(&dir, &count)) fill_apply(dir, count, (state & ControlMask) != 0);
}

/* 雙擊控點：往下填到旁邊那一欄（左邊優先，沒有就右邊）資料結束的地方 */
static void fill_auto_down(void)
{
	sel_rect(&fill_r0, &fill_r1, &fill_c0, &fill_c1);
	Sheet *s = CURSHEET;
	for (int side = 0; side < 2; side++) {
		int nc = side == 0 ? fill_c0 - 1 : fill_c1 + 1;
		if (nc < 0) continue;
		int r = fill_r1;
		while (r + 1 < s->nrow) { Cell *x = sheet_cell(s, r + 1, nc); if (!x || x->type == CELL_EMPTY) break; r++; }
		if (r > fill_r1) { fill_apply(FILL_DOWN, r - fill_r1, 0); return; }
	}
}

/* Ctrl+D／Ctrl+R：用選取範圍的第一列（欄）填滿其餘的 */
static void do_fill_edge(FillDir dir)
{
	int r0, r1, c0, c1;
	sel_rect(&r0, &r1, &c0, &c1);
	if (dir == FILL_DOWN) {
		if (r1 == r0) { if (r0 == 0) return; r0--; r1 = r0; c1 = c1; fill_r0 = r0; fill_r1 = r0; fill_c0 = c0; fill_c1 = c1; fill_apply(FILL_DOWN, 1, 1); anchor_r = cur_r = r0 + 1; return; }
		fill_r0 = r0; fill_r1 = r0; fill_c0 = c0; fill_c1 = c1;
		fill_apply(FILL_DOWN, r1 - r0, 1);
	} else {
		if (c1 == c0) { if (c0 == 0) return; c0--; fill_r0 = r0; fill_r1 = r1; fill_c0 = c0; fill_c1 = c0; fill_apply(FILL_RIGHT, 1, 1); anchor_c = cur_c = c0 + 1; return; }
		fill_r0 = r0; fill_r1 = r1; fill_c0 = c0; fill_c1 = c0;
		fill_apply(FILL_RIGHT, c1 - c0, 1);
	}
}

static void do_series_dialog(void)
{
	int r0, r1, c0, c1;
	sel_rect(&r0, &r1, &c0, &c1);
	Cell *c = sheet_cell(CURSHEET, r0, c0);
	char *t = c && c->type == CELL_NUMBER ? cell_display_text(c) : strdup("1");
	snprintf(dlg_s_start, sizeof dlg_s_start, "%s", t); free(t);
	snprintf(dlg_s_step, sizeof dlg_s_step, "1");
	dlg_s_stop[0] = 0;
	dlg_s_dir = 0;
	if (!dlg_run(9, 360)) return;
	char *e1, *e2;
	double start = strtod(dlg_s_start, &e1), step = strtod(dlg_s_step, &e2);
	if (!dlg_s_start[0] || *e1 || !dlg_s_step[0] || *e2 || step == 0) { say(_("起始值和間隔要是數字，間隔不能是 0。")); return; }
	int right = dlg_s_dir == 1, count;
	if (dlg_s_stop[0]) {
		char *e3; double stop = strtod(dlg_s_stop, &e3);
		if (*e3) { say(_("終止值要是數字。")); return; }
		double nk = (stop - start) / step;
		if (nk < 0) { say(_("間隔的正負號跟終止值對不上，永遠到不了。")); return; }
		count = (int)floor(nk + 1e-9) + 1;
	} else {
		count = right ? c1 - c0 + 1 : r1 - r0 + 1;
		if (count < 2) { say(_("請先選好要填的範圍，或是填上終止值。")); return; }
	}
	if (count > 100000) { say(_("一次最多填 100000 格。")); return; }
	push_undo();
	fill_series(CURSHEET, r0, c0, right ? FILL_RIGHT : FILL_DOWN, start, step, count);
	workbook_recalc(wb);
	set_modified();
	anchor_r = r0; anchor_c = c0;
	cur_r = right ? r0 : r0 + count - 1; cur_c = right ? c0 + count - 1 : c0;
	grow_to(cur_r, cur_c);
}

/* 排序的範圍：選了多格就用選取的；只選一格就用它所在的連續資料區 */
static void sort_region(int *r0, int *r1, int *c0, int *c1)
{
	sel_rect(r0, r1, c0, c1);
	if (*r0 == *r1 && *c0 == *c1) current_region(CURSHEET, cur_r, cur_c, r0, r1, c0, c1);
}

static void do_sort_quick(int desc)
{
	int r0, r1, c0, c1;
	sort_region(&r0, &r1, &c0, &c1);
	if (r1 <= r0) { say(_("要有兩列以上的資料才能排序。")); return; }
	int key = (cur_c >= c0 && cur_c <= c1) ? cur_c : c0;
	push_undo();
	sort_rows(CURSHEET, r0, r1, c0, c1, region_has_header(CURSHEET, r0, r1, c0, c1), key, desc, -1, 0);
	workbook_recalc(wb);
	set_modified();
}

static int parse_col(const char *t)
{
	char u[8]; size_t n = 0;
	for (; t[n] && n < sizeof u - 1; n++) u[n] = (char)toupper((unsigned char)t[n]);
	u[n] = 0;
	if (!n) return -1;
	int used = 0, c = letters_to_col(u, &used);
	return used == (int)n ? c : -1;
}

static void do_sort_dialog(void)
{
	int r0, r1, c0, c1;
	sort_region(&r0, &r1, &c0, &c1);
	if (r1 <= r0) { say(_("要有兩列以上的資料才能排序。")); return; }
	col_to_letters((cur_c >= c0 && cur_c <= c1) ? cur_c : c0, dlg_k1, sizeof dlg_k1);
	dlg_k2[0] = 0;
	dlg_hdr = region_has_header(CURSHEET, r0, r1, c0, c1);
	dlg_desc1 = dlg_desc2 = 0;
	if (!dlg_run(10, 440)) return;
	int k1 = parse_col(dlg_k1), k2 = dlg_k2[0] ? parse_col(dlg_k2) : -1;
	if (k1 < c0 || k1 > c1 || (dlg_k2[0] && (k2 < c0 || k2 > c1))) { say(_("排序的欄要在範圍之內。")); return; }
	push_undo();
	sort_rows(CURSHEET, r0, r1, c0, c1, dlg_hdr, k1, dlg_desc1, k2, dlg_desc2);
	workbook_recalc(wb);
	set_modified();
}

/* ------------------------------------------------------------------ */
/* 尋找（只在目前工作表內，從下一格開始找，繞一圈）                                */
/* ------------------------------------------------------------------ */

static int sheet_search(int from_r, int from_c, int *out_r, int *out_c)
{
	if (!dlg_find[0]) return 0;
	Sheet *s = CURSHEET;
	int total = s->nrow * s->ncol;
	int start = from_r * s->ncol + from_c;
	for (int step = 1; step <= total; step++) {
		int idx = (start + step) % total;
		int r = idx / s->ncol, c = idx % s->ncol;
		Cell *cell = sheet_cell(s, r, c);
		if (!cell) continue;
		char *t = cell_display_text(cell);
		int found = t[0] && strcasestr(t, dlg_find) != NULL;
		free(t);
		if (found) { *out_r = r; *out_c = c; return 1; }
	}
	return 0;
}

static void do_find_next(void)
{
	int r, c;
	if (sheet_search(cur_r, cur_c, &r, &c)) {
		cur_r = anchor_r = r; cur_c = anchor_c = c;
		scroll_to_cell();
		dlg_find_status[0] = 0;
	} else {
		snprintf(dlg_find_status, sizeof dlg_find_status, "%s", _("找不到"));
	}
}

static void do_find_dialog(void)
{
	dlg_find_status[0] = 0;
	dlg_run(8, 240);
}

static void confirm_close(void)
{
	if (!modified) exit(0);
	/* 常見的詢問對話窗：按鈕橫排靠右，「儲存」是預設（Enter），Esc 或關掉＝取消 */
	const char *name = cur_path[0] ? strrchr(cur_path, '/') : NULL;
	name = name ? name + 1 : (cur_path[0] ? cur_path : _("未命名試算表"));
	char msg[PATH_MAX + 100];
	snprintf(msg, sizeof msg, _("「%s」還沒儲存，要先儲存嗎？"), name);
	const char *btn[3] = { "不要儲存", "取消", "儲存" };
	int r = pm_ask(_("試算表"), "pomelo-sheet", app_icon, msg, btn, 3, 2, 1);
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

static double grid_y0(void) { return TOP_H + HDR_H; }
static double grid_h(void) { return wh - grid_y0() - TAB_H - STATUS_H; }
static double grid_w(void) { return ww - HDR_W; }

static int first_visible_col(const Sheet *s, double *x0)
{
	double x = 0; int c = 0;
	while (c < s->ncol - 1 && x + colw_of(s, c) <= scroll_x) { x += colw_of(s, c); c++; }
	*x0 = x - scroll_x;
	return c;
}

static int first_visible_row(const Sheet *s, double *y0)
{
	double y = 0; int r = 0;
	while (r < s->nrow - 1 && y + rowh_of(s, r) <= scroll_y) { y += rowh_of(s, r); r++; }
	*y0 = y - scroll_y;
	return r;
}

/* 螢幕座標 -> (row, col)；超出目前範圍會夾到最接近的格 */
static void screen_to_cell(double sx, double sy, int *out_r, int *out_c)
{
	Sheet *s = CURSHEET;
	double x0; int c = first_visible_col(s, &x0);
	double x = HDR_W + x0;
	while (c < s->ncol - 1 && sx >= x + colw_of(s, c)) { x += colw_of(s, c); c++; }
	double y0; int r = first_visible_row(s, &y0);
	double y = grid_y0() + y0;
	while (r < s->nrow - 1 && sy >= y + rowh_of(s, r)) { y += rowh_of(s, r); r++; }
	*out_r = MAX(0, r); *out_c = MAX(0, c);
}

static void cell_rect(int row, int col, double *x, double *y, double *w, double *h)
{
	Sheet *s = CURSHEET;
	double cx = 0;
	for (int c = 0; c < col; c++) cx += colw_of(s, c);
	double cy = 0;
	for (int r = 0; r < row; r++) cy += rowh_of(s, r);
	*x = HDR_W + cx - scroll_x;
	*y = grid_y0() + cy - scroll_y;
	*w = colw_of(s, col);
	*h = rowh_of(s, row);
}

static void scroll_to_cell(void)
{
	double x, y, w, h;
	cell_rect(cur_r, cur_c, &x, &y, &w, &h);
	if (x < HDR_W) scroll_x += x - HDR_W;
	else if (x + w > ww) scroll_x += x + w - ww;
	if (y < grid_y0()) scroll_y += y - grid_y0();
	else if (y + h > grid_y0() + grid_h()) scroll_y += y + h - (grid_y0() + grid_h());
	if (scroll_x < 0) scroll_x = 0;
	if (scroll_y < 0) scroll_y = 0;
}

/* ------------------------------------------------------------------ */
/* 畫面：繪圖                                                             */
/* ------------------------------------------------------------------ */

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
	Cell *c = sheet_cell(CURSHEET, cur_r, cur_c);
	CellStyle st = c ? c->style : (CellStyle){ 0 };

#define SLOT(active_, w_) tb_slot(cr, x, y, w_, bh, active_)
#define ADVANCE(w_) (x += (w_) + 4)
#define LABEL(r, s) do { pm_rgb(cr, T->bar_text); double tw = pm_textw(cr, s); pm_text(cr, (r).x + ((r).w - tw) / 2.0, (r).y + (r).h / 2.0, s); } while (0)

	Rect r;
	r = SLOT(st.bold, 28); cairo_select_font_face(cr, pm_family, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD); pm_font(cr, 13, 0); LABEL(r, "B"); ADVANCE(28);
	r = SLOT(st.italic, 28); cairo_select_font_face(cr, pm_family, CAIRO_FONT_SLANT_ITALIC, CAIRO_FONT_WEIGHT_NORMAL); pm_font(cr, 13, 0); LABEL(r, "I"); ADVANCE(28);
	r = SLOT(st.underline, 28);
	pm_font(cr, 13, 0);
	LABEL(r, "U");
	if (st.underline) {
		pm_rgb(cr, T->bar_text);
		cairo_set_line_width(cr, 1.3);
		double uw = pm_textw(cr, "U");
		cairo_move_to(cr, r.x + (r.w - uw) / 2.0, r.y + r.h / 2.0 + 7);
		cairo_line_to(cr, r.x + (r.w + uw) / 2.0, r.y + r.h / 2.0 + 7);
		cairo_stroke(cr);
	}
	ADVANCE(28);
	r = SLOT(0, 56); pm_font(cr, 13, 0); LABEL(r, _("文字顏色")); ADVANCE(56);
	r = SLOT(0, 56); pm_font(cr, 13, 0); LABEL(r, _("背景顏色")); ADVANCE(56);
	x += 8;
	for (int a = 0; a < 3; a++) {
		HAlign want = a == 0 ? HALIGN_LEFT : a == 1 ? HALIGN_CENTER : HALIGN_RIGHT;
		r = SLOT(st.align == want, 28);
		pm_rgb(cr, T->bar_text);
		cairo_set_line_width(cr, 1.6);
		double lx0 = r.x + 6, lx1 = r.x + r.w - 6, cy0 = r.y + r.h / 2.0 - 5;
		for (int li = 0; li < 3; li++) {
			double ly = cy0 + li * 5;
			double l0 = lx0, l1 = lx1;
			if (li == 2) {
				double shortlen = (lx1 - lx0) * 0.55;
				if (a == 0) l1 = lx0 + shortlen;
				else if (a == 2) l0 = lx1 - shortlen;
				else { l0 = (lx0 + lx1) / 2 - shortlen / 2; l1 = (lx0 + lx1) / 2 + shortlen / 2; }
			}
			cairo_move_to(cr, l0, ly);
			cairo_line_to(cr, l1, ly);
			cairo_stroke(cr);
		}
		ADVANCE(28);
	}
	x += 8;
	r = SLOT(0, 56); pm_font(cr, 13, 0); LABEL(r, _("字型")); ADVANCE(56);
	r = SLOT(0, 48); pm_font(cr, 13, 0); LABEL(r, _("大小")); ADVANCE(48);
#undef SLOT
#undef ADVANCE
#undef LABEL
}

static void draw_formula_bar(cairo_t *cr)
{
	double y = MENU_H + TOOL_H;
	pm_rgb(cr, T->bar);
	cairo_rectangle(cr, 0, y, ww, FBAR_H);
	cairo_fill(cr);
	pm_rgb(cr, T->sep);
	cairo_rectangle(cr, 0, y + FBAR_H - 1, ww, 1);
	cairo_fill(cr);

	char ref[32];
	cell_ref_text(cur_r, cur_c, ref, sizeof ref);
	pm_font(cr, 13, 0);
	pm_rgb(cr, T->bar_text);
	pm_text(cr, 10, y + FBAR_H / 2.0, ref);
	cairo_rectangle(cr, 68, y + 4, 1, FBAR_H - 8);
	pm_rgba(cr, T->sep, 1.0);
	cairo_fill(cr);

	const char *text;
	char *tofree = NULL;
	if (editing) text = edit_buf;
	else {
		Cell *c = sheet_cell(CURSHEET, cur_r, cur_c);
		tofree = c ? cell_input_text(c) : strdup("");
		text = tofree;
	}
	pm_rgb(cr, T->bar_text);
	pm_text(cr, 80, y + FBAR_H / 2.0, text);
	if (editing && cursor_visible) {
		double cw = pm_textw(cr, edit_buf) * 0 + 0;   /* 避免未使用警告（下面用 prefix 寬度） */
		(void)cw;
		char save = edit_buf[edit_pos];
		edit_buf[edit_pos] = 0;
		double px = pm_textw(cr, edit_buf);
		edit_buf[edit_pos] = save;
		pm_rgb(cr, T->bar_text);
		cairo_set_line_width(cr, 1);
		cairo_move_to(cr, 80 + px, y + 5);
		cairo_line_to(cr, 80 + px, y + FBAR_H - 5);
		cairo_stroke(cr);
	}
	free(tofree);
}

static void draw_grid(cairo_t *cr)
{
	Sheet *s = CURSHEET;
	double gy0 = grid_y0(), gh = grid_h(), gw = grid_w();

	pm_rgb(cr, T->dim);
	cairo_rectangle(cr, 0, TOP_H, ww, HDR_H + gh);
	cairo_fill(cr);

	cairo_save(cr);
	cairo_rectangle(cr, HDR_W, gy0, gw, gh);
	cairo_clip(cr);

	double x0; int c0 = first_visible_col(s, &x0);
	double y0; int r0 = first_visible_row(s, &y0);

	int r1, rr0, c1, cc0;
	sel_rect(&rr0, &r1, &cc0, &c1);

	double y = gy0 + y0;
	for (int r = r0; r < s->nrow && y < gy0 + gh; r++) {
		double rh = rowh_of(s, r);
		double x = HDR_W + x0;
		for (int c = c0; c < s->ncol && x < HDR_W + gw; c++) {
			double cw = colw_of(s, c);
			Cell *cell = sheet_cell(s, r, c);
			cairo_save(cr);
			cairo_rectangle(cr, x, y, cw, rh);
			cairo_clip(cr);
			cairo_set_source_rgb(cr, 1, 1, 1);
			cairo_rectangle(cr, x, y, cw, rh);
			cairo_fill(cr);
			if (cell && cell->style.bg != SCOLOR_NONE) { pm_rgb(cr, cell->style.bg); cairo_rectangle(cr, x, y, cw, rh); cairo_fill(cr); }
			int in_sel = r >= rr0 && r <= r1 && c >= cc0 && c <= c1;
			if (in_sel && (rr0 != r1 || cc0 != c1)) { pm_rgba(cr, 0x0a84ff, 0.12); cairo_rectangle(cr, x, y, cw, rh); cairo_fill(cr); }
			if (editing && r == cur_r && c == cur_c) {
				cairo_set_source_rgb(cr, 1, 1, 1);
				cairo_rectangle(cr, x, y, cw, rh);
				cairo_fill(cr);
				pm_font(cr, 13 * zoom, 0);
				cairo_set_source_rgb(cr, 0, 0, 0);
				pm_text(cr, x + 3, y + rh / 2.0, edit_buf);
			} else if (cell && cell->type != CELL_EMPTY) {
				char *txt = cell_display_text(cell);
				pm_font(cr, (cell->style.size > 0 ? cell->style.size : 13) * zoom, cell->style.bold);
				cairo_select_font_face(cr, cell->style.font[0] ? cell->style.font : pm_family,
				                       cell->style.italic ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
				                       cell->style.bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
				unsigned col = cell->style.color == SCOLOR_AUTO ? 0x000000 : cell->style.color;
				pm_rgb(cr, col);
				HAlign al = cell->style.align;
				if (al == HALIGN_DEFAULT) al = (cell->type == CELL_NUMBER || cell->type == CELL_BOOL) ? HALIGN_RIGHT : HALIGN_LEFT;
				double tw = pm_textw(cr, txt);
				double tx = al == HALIGN_RIGHT ? x + cw - tw - 4 : al == HALIGN_CENTER ? x + (cw - tw) / 2.0 : x + 4;
				pm_text(cr, tx, y + rh / 2.0, txt);
				if (cell->style.underline) {
					cairo_set_line_width(cr, 1);
					cairo_move_to(cr, tx, y + rh / 2.0 + 7);
					cairo_line_to(cr, tx + tw, y + rh / 2.0 + 7);
					cairo_stroke(cr);
				}
				free(txt);
			}
			pm_rgba(cr, 0x888888, 0.35);
			cairo_set_line_width(cr, 1);
			cairo_rectangle(cr, x + 0.5, y + 0.5, cw - 1, rh - 1);
			cairo_stroke(cr);
			cairo_restore(cr);
			if (r == cur_r && c == cur_c) {
				pm_rgb(cr, 0x0a84ff);
				cairo_set_line_width(cr, 2);
				cairo_rectangle(cr, x + 1, y + 1, cw - 2, rh - 2);
				cairo_stroke(cr);
			}
			x += cw;
		}
		y += rh;
	}
	/* 選取範圍外框、右下角的填滿控點、拖曳時的預覽框 */
	if (!editing && rr0 >= 0) {
		double ax, ay, aw, ah, bx, by, bw, bh;
		cell_rect(rr0, cc0, &ax, &ay, &aw, &ah);
		cell_rect(r1, c1, &bx, &by, &bw, &bh);
		if (rr0 != r1 || cc0 != c1) {
			pm_rgb(cr, 0x0a84ff);
			cairo_set_line_width(cr, 2);
			cairo_rectangle(cr, ax + 1, ay + 1, bx + bw - ax - 2, by + bh - ay - 2);
			cairo_stroke(cr);
		}
		pm_rgb(cr, 0x0a84ff);
		cairo_rectangle(cr, bx + bw - 4, by + bh - 4, 7, 7);
		cairo_fill(cr);
		pm_rgb(cr, 0xffffff);
		cairo_set_line_width(cr, 1);
		cairo_rectangle(cr, bx + bw - 3.5, by + bh - 3.5, 6, 6);
		cairo_stroke(cr);
		FillDir fd; int fc;
		if (fill_drag && fill_plan(&fd, &fc)) {
			int pr0 = fill_r0, pr1 = fill_r1, pc0 = fill_c0, pc1 = fill_c1;
			if (fd == FILL_DOWN) pr1 += fc; else if (fd == FILL_UP) pr0 -= fc; else if (fd == FILL_RIGHT) pc1 += fc; else pc0 -= fc;
			pr0 = MAX(pr0, 0); pc0 = MAX(pc0, 0);
			double px, py, pw, ph, qx, qy, qw, qh;
			cell_rect(pr0, pc0, &px, &py, &pw, &ph);
			cell_rect(pr1, pc1, &qx, &qy, &qw, &qh);
			static const double dash[] = { 5, 4 };
			cairo_set_dash(cr, dash, 2, 0);
			cairo_set_line_width(cr, 1.5);
			pm_rgb(cr, 0x000000);
			cairo_rectangle(cr, px + 0.5, py + 0.5, qx + qw - px - 1, qy + qh - py - 1);
			cairo_stroke(cr);
			cairo_set_dash(cr, NULL, 0, 0);
		}
	}
	cairo_restore(cr);

	/* 欄標頭 */
	pm_rgb(cr, T->bar);
	cairo_rectangle(cr, HDR_W, TOP_H, gw, HDR_H);
	cairo_fill(cr);
	cairo_save(cr);
	cairo_rectangle(cr, HDR_W, TOP_H, gw, HDR_H);
	cairo_clip(cr);
	double x = HDR_W + x0;
	pm_font(cr, 12, 0);
	for (int c = c0; c < s->ncol && x < HDR_W + gw; c++) {
		double cw = colw_of(s, c);
		if (c >= cc0 && c <= c1) { pm_rgba(cr, T->sel, 0.25); cairo_rectangle(cr, x, TOP_H, cw, HDR_H); cairo_fill(cr); }
		char letters[16];
		col_to_letters(c, letters, sizeof letters);
		pm_rgb(cr, T->bar_text);
		double tw = pm_textw(cr, letters);
		pm_text(cr, x + (cw - tw) / 2.0, TOP_H + HDR_H / 2.0, letters);
		pm_rgba(cr, T->sep, 1.0);
		cairo_rectangle(cr, x + cw - 1, TOP_H, 1, HDR_H);
		cairo_fill(cr);
		x += cw;
	}
	cairo_restore(cr);

	/* 列標頭 */
	pm_rgb(cr, T->bar);
	cairo_rectangle(cr, 0, gy0, HDR_W, gh);
	cairo_fill(cr);
	cairo_save(cr);
	cairo_rectangle(cr, 0, gy0, HDR_W, gh);
	cairo_clip(cr);
	y = gy0 + y0;
	for (int r = r0; r < s->nrow && y < gy0 + gh; r++) {
		double rh = rowh_of(s, r);
		if (r >= rr0 && r <= r1) { pm_rgba(cr, T->sel, 0.25); cairo_rectangle(cr, 0, y, HDR_W, rh); cairo_fill(cr); }
		char buf[16];
		snprintf(buf, sizeof buf, "%d", r + 1);
		pm_rgb(cr, T->bar_text);
		double tw = pm_textw(cr, buf);
		pm_text(cr, HDR_W - tw - 6, y + rh / 2.0, buf);
		pm_rgba(cr, T->sep, 1.0);
		cairo_rectangle(cr, 0, y + rh - 1, HDR_W, 1);
		cairo_fill(cr);
		y += rh;
	}
	cairo_restore(cr);

	pm_rgb(cr, T->bar);
	cairo_rectangle(cr, 0, TOP_H, HDR_W, HDR_H);
	cairo_fill(cr);
	pm_rgb(cr, T->sep);
	cairo_rectangle(cr, HDR_W - 1, TOP_H, 1, HDR_H);
	cairo_rectangle(cr, 0, TOP_H + HDR_H - 1, HDR_W, 1);
	cairo_fill(cr);
}

static Rect tab_rect[32];
static int ntab;
static Rect tab_add_r;

static void draw_tabs(cairo_t *cr)
{
	double y = wh - TAB_H - STATUS_H;
	pm_rgb(cr, T->bar);
	cairo_rectangle(cr, 0, y, ww, TAB_H);
	cairo_fill(cr);
	pm_rgb(cr, T->sep);
	cairo_rectangle(cr, 0, y, ww, 1);
	cairo_fill(cr);
	ntab = 0;
	double x = 6;
	pm_font(cr, 12, 0);
	for (int i = 0; i < wb->nsheet && i < 32; i++) {
		double tw = pm_textw(cr, wb->sheet[i].name);
		Rect r = { (int)x, (int)y + 2, (int)tw + 20, TAB_H - 4 };
		tab_rect[ntab++] = r;
		if (i == wb->cur_sheet) { pm_rgba(cr, T->sel, 0.22); pm_rrect(cr, r.x, r.y, r.w, r.h, 5, 5); cairo_fill(cr); }
		pm_rgb(cr, T->bar_text);
		pm_text(cr, r.x + 10, r.y + r.h / 2.0, wb->sheet[i].name);
		x += r.w + 4;
	}
	tab_add_r = (Rect){ (int)x, (int)y + 2, 28, TAB_H - 4 };
	pm_rgb(cr, T->bar_text);
	pm_text(cr, tab_add_r.x + 8, tab_add_r.y + tab_add_r.h / 2.0, "+");
}

/* 狀態列：選了兩格以上時，左邊顯示平均值、項目個數、加總（跟一般試算表一樣）；右邊是縮放 */
static void fmt_num(char *buf, size_t n, double v) { snprintf(buf, n, "%.10g", v); }

static void draw_status(cairo_t *cr)
{
	double y = wh - STATUS_H, cy = y + STATUS_H / 2.0;
	pm_rgb(cr, T->bar);
	cairo_rectangle(cr, 0, y, ww, STATUS_H);
	cairo_fill(cr);
	pm_rgb(cr, T->sep);
	cairo_rectangle(cr, 0, y, ww, 1);
	cairo_fill(cr);
	int r0, r1, c0, c1;
	sel_rect(&r0, &r1, &c0, &c1);
	if (r0 != r1 || c0 != c1) {
		int count = 0, nnum = 0;
		double sum = 0;
		for (int r = r0; r <= r1; r++)
			for (int c = c0; c <= c1; c++) {
				Cell *cell = sheet_cell(CURSHEET, r, c);
				if (!cell || cell->type == CELL_EMPTY) continue;
				count++;
				if (cell->type == CELL_NUMBER) { nnum++; sum += cell->num; }
			}
		char buf[200], a[48], b[48];
		pm_font(cr, 12, 0);
		pm_rgb(cr, T->bar_text);
		double x = 12;
		if (nnum) {
			fmt_num(a, sizeof a, sum / nnum);
			snprintf(buf, sizeof buf, _("平均值：%s"), a);
			pm_text(cr, x, cy, buf);
			x += pm_textw(cr, buf) + 18;
		}
		if (count) {
			snprintf(buf, sizeof buf, _("項目個數：%d"), count);
			pm_text(cr, x, cy, buf);
			x += pm_textw(cr, buf) + 18;
		}
		if (nnum) {
			fmt_num(b, sizeof b, sum);
			snprintf(buf, sizeof buf, _("加總：%s"), b);
			pm_text(cr, x, cy, buf);
		}
	}
	pm_zoom_draw(cr, &zoombar, ww - 10 - pm_zoom_width(cr), y, STATUS_H, zoom);
}

static void set_zoom(double z) { zoom = CLAMP(z, zoombar.lo, zoombar.hi); }

static void pick_zoom(const Arg *a) { set_zoom(a->i / 100.0); }

static void status_click(XButtonEvent *e)
{
	if (e->button != Button1) return;
	double z;
	switch (pm_zoom_click(&zoombar, e->x, e->y, zoom, &z)) {
	case PM_ZOOM_DRAG: slider_drag = 1; /* fall through */
	case PM_ZOOM_SET: set_zoom(z); break;
	case PM_ZOOM_MENU: {
		static const int zp[] = { 50, 75, 100, 125, 150, 200, 300 };
		char buf[LEN(zp)][8];
		MenuItem m[LEN(zp)];
		int cur = (int)(zoom * 100.0 + 0.5);
		for (size_t i = 0; i < LEN(zp); i++) {
			snprintf(buf[i], sizeof buf[i], "%c%d%%", zp[i] == cur ? '\1' : '\2', zp[i]);
			m[i] = (MenuItem){ buf[i], pick_zoom, { .i = zp[i] } };
		}
		int rx, ry; Window ch;
		PMWL_XLATE(wl, dpy, win, pm_root, zoombar.pct.x + zoombar.pct.w - 180, wh - STATUS_H - (10 + (int)LEN(zp) * 24), &rx, &ry, &ch);
		PMWL_POPUP(wl, m, LEN(zp), rx, ry);
		break;
	}
	}
}

static void draw(void)
{
	Paint p;
	cairo_t *cr = wl ? pmwl_begin(wl, &ww, &wh) : pm_paint_begin(&p, win, ww, wh);

	draw_grid(cr);
	draw_tabs(cr);
	draw_status(cr);
	draw_toolbar(cr);
	draw_formula_bar(cr);

	pm_rgb(cr, T->bar);
	cairo_rectangle(cr, 0, 0, ww, MENU_H);
	cairo_fill(cr);
	pm_rgb(cr, T->sep);
	cairo_rectangle(cr, 0, MENU_H - 1, ww, 1);
	cairo_fill(cr);
	static const char *labels[5] = { N_("檔案"), N_("編輯"), N_("格式"), N_("工作表"), N_("資料") };
	double mx = 10;
	pm_font(cr, 13, 0);
	for (int i = 0; i < 5; i++) {
		double tw = pm_textw(cr, _(labels[i]));
		menu_r[i] = (Rect){ (int)mx, 0, (int)tw + 20, MENU_H };
		if (hover_menu == i) { pm_rgba(cr, T->sel, 0.18); cairo_rectangle(cr, menu_r[i].x, 0, menu_r[i].w, MENU_H); cairo_fill(cr); }
		pm_rgb(cr, T->bar_text);
		pm_text(cr, mx + 10, MENU_H / 2.0, _(labels[i]));
		mx += tw + 20;
	}

	if (wl) {
		pmwl_end(wl, cr);
		/* 輸入法的選字列跟著正在編輯的儲存格 */
		double cx, cy, cw, ch2;
		cell_rect(cur_r, cur_c, &cx, &cy, &cw, &ch2);
		pmwl_ime(wl, 1, (int)cx + 4, (int)cy, (int)ch2);
		return;
	}
	pm_paint_end(&p, cr, 0, 0);
}

/* ------------------------------------------------------------------ */
/* 選單列                                                               */
/* ------------------------------------------------------------------ */

enum {
	A_NEW, A_OPEN, A_SAVE, A_SAVEAS, A_QUIT,
	A_UNDO, A_REDO, A_CUT, A_COPY, A_PASTE, A_DELETE, A_SELALL, A_FIND,
	A_BOLD, A_ITALIC, A_UNDERLINE, A_TEXTCOLOR, A_BGCOLOR, A_ALIGN_L, A_ALIGN_C, A_ALIGN_R,
	A_ROW_ABOVE, A_ROW_BELOW, A_ROW_DEL, A_COL_LEFT, A_COL_RIGHT, A_COL_DEL,
	A_SHEET_NEW, A_SHEET_RENAME, A_SHEET_DEL,
	A_FILL_DOWN, A_FILL_RIGHT, A_FILL_SERIES, A_SORT_ASC, A_SORT_DESC, A_SORT_DLG,
};

static void act(int a);
static void m_act(const Arg *arg) { act(arg->i); }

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
	Cell *cp = sheet_cell(CURSHEET, cur_r, cur_c);
	CellStyle st = cp ? cp->style : (CellStyle){ 0 };
#define ITEM(name, key, a, on) (m[k++] = (MenuItem){ L(name, key, 0), (on) ? m_act : pm_menu_off, { .i = (a) } })
#define CHECK(name, key, a, v) (m[k++] = (MenuItem){ L(name, key, (v) ? 1 : 2), m_act, { .i = (a) } })
#define SEP() (m[k++] = (MenuItem){ NULL, NULL, { 0 } })
	if (which == 0) {
		ITEM(N_("新試算表"), "Ctrl+N", A_NEW, 1);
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
		ITEM(N_("剪下"), "Ctrl+X", A_CUT, 1);
		ITEM(N_("拷貝"), "Ctrl+C", A_COPY, 1);
		ITEM(N_("貼上"), "Ctrl+V", A_PASTE, 1);
		ITEM(N_("清除內容"), "Delete", A_DELETE, 1);
		SEP();
		ITEM(N_("全選"), "Ctrl+A", A_SELALL, 1);
		SEP();
		ITEM(N_("尋找…"), "Ctrl+F", A_FIND, 1);
		SEP();
		ITEM(N_("向下填滿"), "Ctrl+D", A_FILL_DOWN, 1);
		ITEM(N_("向右填滿"), "Ctrl+R", A_FILL_RIGHT, 1);
	} else if (which == 2) {
		CHECK(N_("粗體"), "Ctrl+B", A_BOLD, st.bold);
		CHECK(N_("斜體"), "Ctrl+I", A_ITALIC, st.italic);
		CHECK(N_("底線"), "Ctrl+U", A_UNDERLINE, st.underline);
		SEP();
		ITEM(N_("文字顏色…"), NULL, A_TEXTCOLOR, 1);
		ITEM(N_("背景顏色…"), NULL, A_BGCOLOR, 1);
		SEP();
		CHECK(N_("靠左對齊"), NULL, A_ALIGN_L, st.align == HALIGN_LEFT);
		CHECK(N_("置中"), NULL, A_ALIGN_C, st.align == HALIGN_CENTER);
		CHECK(N_("靠右對齊"), NULL, A_ALIGN_R, st.align == HALIGN_RIGHT);
	} else if (which == 4) {
		ITEM(N_("由小到大排序"), NULL, A_SORT_ASC, 1);
		ITEM(N_("由大到小排序"), NULL, A_SORT_DESC, 1);
		ITEM(N_("排序…"), NULL, A_SORT_DLG, 1);
		SEP();
		ITEM(N_("序列填滿…"), NULL, A_FILL_SERIES, 1);
	} else {
		ITEM(N_("在上面插入一列"), NULL, A_ROW_ABOVE, 1);
		ITEM(N_("在下面插入一列"), NULL, A_ROW_BELOW, 1);
		ITEM(N_("刪除這一列"), NULL, A_ROW_DEL, 1);
		SEP();
		ITEM(N_("在左邊插入一欄"), NULL, A_COL_LEFT, 1);
		ITEM(N_("在右邊插入一欄"), NULL, A_COL_RIGHT, 1);
		ITEM(N_("刪除這一欄"), NULL, A_COL_DEL, 1);
		SEP();
		ITEM(N_("新增工作表…"), NULL, A_SHEET_NEW, 1);
		ITEM(N_("重新命名工作表…"), NULL, A_SHEET_RENAME, 1);
		ITEM(N_("刪除工作表"), NULL, A_SHEET_DEL, wb->nsheet > 1);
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
		which = (which + pm_popup_dir + 5) % 5;
		draw();
	}
}

static void act(int a)
{
	switch (a) {
	case A_NEW: new_workbook(); break;
	case A_OPEN: do_open_dialog(); break;
	case A_SAVE: do_save(); break;
	case A_SAVEAS: do_saveas_dialog(); break;
	case A_QUIT: confirm_close(); break;
	case A_UNDO: do_undo(); break;
	case A_REDO: do_redo(); break;
	case A_CUT: copy_sel(1); break;
	case A_COPY: copy_sel(0); break;
	case A_PASTE: paste(); break;
	case A_DELETE: push_undo(); delete_selection(); break;
	case A_SELALL: anchor_r = 0; anchor_c = 0; cur_r = CURSHEET->nrow - 1; cur_c = CURSHEET->ncol - 1; break;
	case A_FIND: do_find_dialog(); break;
	case A_BOLD: apply_style(fn_toggle_bold, NULL); break;
	case A_ITALIC: apply_style(fn_toggle_italic, NULL); break;
	case A_UNDERLINE: apply_style(fn_toggle_underline, NULL); break;
	case A_TEXTCOLOR: do_color_dialog(); break;
	case A_BGCOLOR: do_bgcolor_dialog(); break;
	case A_ALIGN_L: set_align(HALIGN_LEFT); break;
	case A_ALIGN_C: set_align(HALIGN_CENTER); break;
	case A_ALIGN_R: set_align(HALIGN_RIGHT); break;
	case A_ROW_ABOVE: do_insert_row_above(); break;
	case A_ROW_BELOW: do_insert_row_below(); break;
	case A_ROW_DEL: do_delete_row(); break;
	case A_COL_LEFT: do_insert_col_left(); break;
	case A_COL_RIGHT: do_insert_col_right(); break;
	case A_COL_DEL: do_delete_col(); break;
	case A_SHEET_NEW: do_new_sheet(); break;
	case A_SHEET_RENAME: do_rename_sheet(); break;
	case A_SHEET_DEL: do_delete_sheet(); break;
	case A_FILL_DOWN: do_fill_edge(FILL_DOWN); break;
	case A_FILL_RIGHT: do_fill_edge(FILL_RIGHT); break;
	case A_FILL_SERIES: do_series_dialog(); break;
	case A_SORT_ASC: do_sort_quick(0); break;
	case A_SORT_DESC: do_sort_quick(1); break;
	case A_SORT_DLG: do_sort_dialog(); break;
	}
}

/* 注意：A_DELETE 的選單項目已經在 act() 裡呼叫 delete_selection()（它自己會 push_undo），
 * 這裡的 push_undo() 是多餘的一次快照，刻意留著不會壞事（undo 一次等於沒做事），但下面
 * 的鍵盤路徑直接呼叫 delete_selection() 不會重複。 */

/* ------------------------------------------------------------------ */
/* 滑鼠                                                                 */
/* ------------------------------------------------------------------ */

static int in_rect(Rect r, int x, int y) { return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }

/* 右鍵選單：儲存格、列標頭、欄標頭 */
static void context_menu(XButtonEvent *e)
{
	if (editing) commit_edit(0, 0);
	int r, c, r0, r1, c0, c1, kind = 0;   /* 0 儲存格 1 列標頭 2 欄標頭 */
	if (e->y < grid_y0()) { if (e->x < HDR_W) return; kind = 2; }
	else if (e->x < HDR_W) kind = 1;
	screen_to_cell(kind == 2 ? e->x : MAX(e->x, HDR_W), kind == 2 ? grid_y0() : e->y, &r, &c);
	sel_rect(&r0, &r1, &c0, &c1);
	int inside = kind == 0 ? (r >= r0 && r <= r1 && c >= c0 && c <= c1)
	           : kind == 1 ? (r >= r0 && r <= r1 && c0 == 0 && c1 == CURSHEET->ncol - 1)
	           :             (c >= c0 && c <= c1 && r0 == 0 && r1 == CURSHEET->nrow - 1);
	if (!inside) {
		if (kind == 1) { anchor_c = 0; cur_c = CURSHEET->ncol - 1; anchor_r = cur_r = r; }
		else if (kind == 2) { anchor_r = 0; cur_r = CURSHEET->nrow - 1; anchor_c = cur_c = c; }
		else { anchor_r = cur_r = r; anchor_c = cur_c = c; }
	}
	draw();
	MenuItem m[16]; int k = 0;
#define ITEM(name, key, a) (m[k++] = (MenuItem){ L(name, key, 0), m_act, { .i = (a) } })
	ITEM(N_("剪下"), "Ctrl+X", A_CUT);
	ITEM(N_("複製"), "Ctrl+C", A_COPY);
	ITEM(N_("貼上"), "Ctrl+V", A_PASTE);
	ITEM(N_("清除內容"), "Delete", A_DELETE);
	m[k++] = (MenuItem){ NULL, NULL, { 0 } };
	if (kind != 2) {
		ITEM(N_("在上面插入一列"), NULL, A_ROW_ABOVE);
		ITEM(N_("在下面插入一列"), NULL, A_ROW_BELOW);
		ITEM(N_("刪除這一列"), NULL, A_ROW_DEL);
	}
	if (kind == 0) m[k++] = (MenuItem){ NULL, NULL, { 0 } };
	if (kind != 1) {
		ITEM(N_("在左邊插入一欄"), NULL, A_COL_LEFT);
		ITEM(N_("在右邊插入一欄"), NULL, A_COL_RIGHT);
		ITEM(N_("刪除這一欄"), NULL, A_COL_DEL);
	}
#undef ITEM
	int rx, ry; Window ch;
	PMWL_XLATE(wl, dpy, win, pm_root, e->x, e->y, &rx, &ry, &ch);
	PMWL_POPUP(wl, m, k, rx, ry);
}

static void on_button(XButtonEvent *e)
{
	if (e->y < MENU_H) {
		for (int i = 0; i < 5; i++) if (in_rect(menu_r[i], e->x, e->y)) open_bar(i);
		return;
	}
	if (e->y < MENU_H + TOOL_H) {
		for (int i = 0; i < ntool_btn; i++) {
			if (!in_rect(tool_btn[i], e->x, e->y)) continue;
			static const int acts[] = { A_BOLD, A_ITALIC, A_UNDERLINE, A_TEXTCOLOR, A_BGCOLOR, A_ALIGN_L, A_ALIGN_C, A_ALIGN_R, -1, -2 };
			if (i < (int)LEN(acts)) {
				if (acts[i] == -1) {
					MenuItem m[LEN(FONT_CHOICES)];
					for (size_t j = 0; j < LEN(FONT_CHOICES); j++) m[j] = (MenuItem){ _(FONT_CHOICES[j]), pick_font, { .s = j == 0 ? "" : FONT_CHOICES[j] } };
					int rx, ry; Window ch;
					PMWL_XLATE(wl, dpy, win, pm_root, tool_btn[i].x, MENU_H + TOOL_H, &rx, &ry, &ch);
					PMWL_POPUP(wl, m, LEN(FONT_CHOICES), rx, ry);
				} else if (acts[i] == -2) do_size_dialog();
				else act(acts[i]);
			}
			draw();
			return;
		}
		return;
	}
	if (e->y < TOP_H) {
		if (e->x >= 80) { if (!editing) start_edit(NULL); }
		return;
	}
	if (e->y >= wh - STATUS_H) { status_click(e); return; }
	if (e->y >= wh - TAB_H - STATUS_H) {
		for (int i = 0; i < ntab; i++) if (in_rect(tab_rect[i], e->x, e->y)) { if (editing) commit_edit(0, 0); switch_sheet(i); return; }
		if (in_rect(tab_add_r, e->x, e->y)) { if (editing) commit_edit(0, 0); do_new_sheet(); }
		return;
	}
	if ((e->button == Button4 || e->button == Button5) && (e->state & ControlMask)) {   /* Ctrl+滾輪：縮放 */
		set_zoom(zoom * (e->button == Button4 ? 1.1 : 1 / 1.1));
		return;
	}
	if (e->button == Button4) { scroll_y = MAX(0, scroll_y - 50); return; }
	if (e->button == Button5) { scroll_y = MAX(0, scroll_y + 50); return; }
	if (e->button == Button3) { context_menu(e); return; }
	if (e->button != Button1) return;

	if (e->y < grid_y0()) {   /* 欄標頭 */
		if (e->x < HDR_W) { anchor_r = 0; anchor_c = 0; cur_r = CURSHEET->nrow - 1; cur_c = CURSHEET->ncol - 1; return; }
		int r, c;
		screen_to_cell(e->x, grid_y0(), &r, &c);
		anchor_r = 0; cur_r = CURSHEET->nrow - 1; anchor_c = cur_c = c;
		if (editing) commit_edit(0, 0);
		return;
	}
	if (e->x < HDR_W) {   /* 列標頭 */
		int r, c;
		screen_to_cell(HDR_W, e->y, &r, &c);
		anchor_c = 0; cur_c = CURSHEET->ncol - 1; anchor_r = cur_r = r;
		if (editing) commit_edit(0, 0);
		return;
	}

	if (!editing) {   /* 填滿控點：拖曳填滿，雙擊往下填到旁邊資料結束 */
		double hx, hy;
		if (fill_handle_pos(&hx, &hy) && fabs(e->x - hx) <= 6 && fabs(e->y - hy) <= 6) {
			if (e->time - fill_click_ms < 400) { fill_click_ms = 0; fill_auto_down(); return; }
			fill_click_ms = e->time;
			sel_rect(&fill_r0, &fill_r1, &fill_c0, &fill_c1);
			fill_tr = fill_r1; fill_tc = fill_c1;
			fill_drag = 1;
			return;
		}
	}
	int r, c;
	screen_to_cell(e->x, e->y, &r, &c);
	int shift = (e->state & ShiftMask) != 0;
	int dbl = e->time - last_click_ms < 400 && last_click_r == r && last_click_c == c;
	last_click_ms = e->time;
	last_click_r = r; last_click_c = c;
	if (editing && (r != cur_r || c != cur_c)) commit_edit(0, 0);
	if (dbl) { start_edit(NULL); return; }
	if (shift) { cur_r = r; cur_c = c; }
	else { anchor_r = cur_r = r; anchor_c = cur_c = c; drag_sel = 1; }
}

static void on_motion(XMotionEvent *e)
{
	if (slider_drag) { set_zoom(pm_zoom_slider_at(&zoombar, e->x)); return; }
	if (fill_drag) {
		if (e->y > wh - TAB_H - STATUS_H - 6) scroll_y += 25;
		else if (e->y < grid_y0() + 6) scroll_y = MAX(0, scroll_y - 25);
		if (e->x > ww - 12) scroll_x += 40;
		else if (e->x < HDR_W + 6) scroll_x = MAX(0, scroll_x - 40);
		screen_to_cell(CLAMP(e->x, HDR_W, ww - 1), CLAMP(e->y, grid_y0(), wh - TAB_H - STATUS_H - 1), &fill_tr, &fill_tc);
		return;
	}
	if (!drag_sel || editing) return;
	if (e->y < grid_y0() || e->x < HDR_W) return;
	int r, c;
	screen_to_cell(e->x, e->y, &r, &c);
	cur_r = r; cur_c = c;
}

/* ------------------------------------------------------------------ */
/* 鍵盤                                                                 */
/* ------------------------------------------------------------------ */

static XIC xic;

static void move_active(int dr, int dc, int shift)
{
	if (editing) return;
	int nr = CLAMP(cur_r + dr, 0, CURSHEET->nrow - 1);
	int nc = CLAMP(cur_c + dc, 0, CURSHEET->ncol - 1);
	if (dr > 0 && nr == CURSHEET->nrow - 1) grow_to(nr + 4, nc);
	if (dc > 0 && nc == CURSHEET->ncol - 1) grow_to(nr, nc + 2);
	cur_r = CLAMP(cur_r + dr, 0, CURSHEET->nrow - 1);
	cur_c = CLAMP(cur_c + dc, 0, CURSHEET->ncol - 1);
	if (!shift) { anchor_r = cur_r; anchor_c = cur_c; }
	scroll_to_cell();
}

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

	if (ctrl && !editing) {
		switch (ks) {
		case XK_n: case XK_N: act(A_NEW); draw(); return;
		case XK_o: case XK_O: act(A_OPEN); draw(); return;
		case XK_s: case XK_S: act(shift ? A_SAVEAS : A_SAVE); draw(); return;
		case XK_f: case XK_F: act(A_FIND); draw(); return;
		case XK_z: case XK_Z: if (shift) do_redo(); else do_undo(); draw(); return;
		case XK_y: case XK_Y: do_redo(); draw(); return;
		case XK_x: case XK_X: act(A_CUT); draw(); return;
		case XK_c: case XK_C: act(A_COPY); return;
		case XK_v: case XK_V: act(A_PASTE); return;
		case XK_a: case XK_A: act(A_SELALL); draw(); return;
		case XK_d: case XK_D: act(A_FILL_DOWN); draw(); return;
		case XK_r: case XK_R: act(A_FILL_RIGHT); draw(); return;
		case XK_b: case XK_B: act(A_BOLD); draw(); return;
		case XK_i: case XK_I: act(A_ITALIC); draw(); return;
		case XK_u: case XK_U: act(A_UNDERLINE); draw(); return;
		case XK_q: case XK_Q: confirm_close(); return;
		case XK_Home: cur_r = anchor_r = 0; cur_c = anchor_c = 0; scroll_to_cell(); draw(); return;
		case XK_End: cur_r = anchor_r = CURSHEET->nrow - 1; cur_c = anchor_c = CURSHEET->ncol - 1; scroll_to_cell(); draw(); return;
		default: return;
		}
	}

	if (editing) {
		switch (ks) {
		case XK_Return: case XK_KP_Enter: commit_edit(1, 0); draw(); return;
		case XK_Tab: commit_edit(0, shift ? -1 : 1); draw(); return;
		case XK_Escape: cancel_edit(); draw(); return;
		case XK_Left: edit_move(-1); draw(); return;
		case XK_Right: edit_move(1); draw(); return;
		case XK_Home: edit_pos = 0; draw(); return;
		case XK_End: edit_pos = (int)strlen(edit_buf); draw(); return;
		case XK_BackSpace: edit_backspace(); draw(); return;
		case XK_Delete: edit_delete_fwd(); draw(); return;
		}
		if (keylen > 0 && (unsigned char)keybuf[0] >= 0x20) { edit_insert(keybuf, (size_t)keylen); draw(); }
		return;
	}

	switch (ks) {
	case XK_Left: move_active(0, -1, shift); draw(); return;
	case XK_Right: move_active(0, 1, shift); draw(); return;
	case XK_Up: move_active(-1, 0, shift); draw(); return;
	case XK_Down: move_active(1, 0, shift); draw(); return;
	case XK_Home: cur_c = 0; if (!shift) anchor_c = 0; draw(); return;
	case XK_Prior: move_active(-20, 0, shift); draw(); return;
	case XK_Next: move_active(20, 0, shift); draw(); return;
	case XK_Return: case XK_KP_Enter: move_active(shift ? -1 : 1, 0, 0); draw(); return;
	case XK_Tab: move_active(0, shift ? -1 : 1, 0); draw(); return;
	case XK_F2: start_edit(NULL); draw(); return;
	case XK_BackSpace: case XK_Delete: push_undo(); delete_selection(); draw(); return;
	case XK_Escape: anchor_r = cur_r; anchor_c = cur_c; draw(); return;
	}
	if (keylen > 0 && (unsigned char)keybuf[0] >= 0x20) { start_edit_typed(keybuf, (size_t)keylen); draw(); }
}

/* ------------------------------------------------------------------ */
/* 主迴圈                                                                */
/* ------------------------------------------------------------------ */

static void on_configure(int w, int h) { ww = w; wh = h; }

static cairo_surface_t *icon(int size);

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	if (argc > 1 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
		printf("%s: pomelo-sheet [%s]\n", _("用法"), _("檔案"));
		return 0;
	}
	setlocale(LC_ALL, "");
	app_icon = icon;
	/* Wayland 工作階段（POMELO_BACKEND=x11 可強制走 X）：原生視窗，不開 X 連線 */
	int native = pmwl_connect();
	if (native) { pm_ui_native = 1; a_delete = PMWL_XCLOSE; }
	else if (!(dpy = XOpenDisplay(NULL))) { fprintf(stderr, "pomelo-sheet: %s\n", _("無法開啟 X display")); return 1; }
	struct sigaction sa = { .sa_handler = SIG_IGN, .sa_flags = SA_NOCLDWAIT };
	sigaction(SIGCHLD, &sa, NULL);
	pm_conf_load();
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), pm_conf_num("appearance.font_size", 13),
	        pm_conf_int("appearance.dark", 0), pm_conf_get("appearance.icon_theme", "Yaru"));
	pm_set_theme(pm_conf_int("appearance.dark", 0), (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16));

	wb = workbook_new();
	cur_is_xlsx = 0;

	if (native) {
		wl = pmwl_window(_("試算表"), "pomelo-sheet", ww, wh, 480, 360, NULL);
		if (!wl) { fprintf(stderr, "pomelo-sheet: %s\n", _("無法開啟 Wayland 視窗")); return 1; }
		win = PMWL_XID(wl);
		static const char *const uri[] = { "text/uri-list" };
		pmwl_dnd_target(wl, uri, 1, PMWL_DND_COPY);   /* 拖檔案進來開啟 */
		set_title();
		if (argc > 1 && argv[1][0] != '-') load_file(argv[1]);
		goto loop;
	}
	a_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
	a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
	a_targets = XInternAtom(dpy, "TARGETS", False);
	a_clipboard = XInternAtom(dpy, "CLIPBOARD", False);
	a_paste = XInternAtom(dpy, "POMELO_SHEET_PASTE", False);
	a_netname = XInternAtom(dpy, "_NET_WM_NAME", False);

	XSetWindowAttributes wa = { .background_pixel = 0xffffff, .bit_gravity = NorthWestGravity, .backing_store = WhenMapped,
	                            .event_mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask |
	                                          PointerMotionMask | LeaveWindowMask | StructureNotifyMask | FocusChangeMask };
	win = XCreateWindow(dpy, pm_root, 0, 0, ww, wh, 0, CopyFromParent, InputOutput, CopyFromParent,
	                    CWBackPixel | CWBitGravity | CWBackingStore | CWEventMask, &wa);
	XClassHint ch = { "pomelo-sheet", "Pomelo-sheet" };
	XSizeHints *sz = XAllocSizeHints();
	sz->flags = PMinSize;
	sz->min_width = 480; sz->min_height = 360;
	XWMHints wm = { .flags = InputHint, .input = True };
	XSetWMProperties(dpy, win, NULL, NULL, NULL, 0, sz, &wm, &ch);
	XFree(sz);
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
					case ButtonRelease: if (ev.xbutton.button == Button1) { drag_sel = 0; slider_drag = 0; fill_finish(ev.xbutton.state); dirty = 1; } break;
					case MotionNotify: on_motion(&ev.xmotion); if (drag_sel || slider_drag || fill_drag) dirty = 1; break;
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
			case ButtonRelease: if (ev.xbutton.button == Button1) { drag_sel = 0; slider_drag = 0; fill_finish(ev.xbutton.state); dirty = 1; } break;
			case MotionNotify: on_motion(&ev.xmotion); if (drag_sel || slider_drag || fill_drag) dirty = 1; break;
			case SelectionRequest: on_selrequest(&ev.xselectionrequest); break;
			case SelectionNotify: on_selnotify(&ev.xselection); dirty = 1; break;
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
		XFlush(dpy);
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
	cairo_pattern_add_color_stop_rgb(g, 0, 0.20, 0.70, 0.45);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.08, 0.50, 0.30);
	pm_rrect(cr, 18, 8, 92, 112, 14, 14);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	/* 一張白色表格：外框＋格線 */
	cairo_set_source_rgb(cr, 1, 1, 1);
	pm_rrect(cr, 32, 26, 64, 76, 4, 4);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 0.55, 0.70, 0.62);
	cairo_set_line_width(cr, 2.2);
	for (int i = 1; i < 4; i++) {
		double y = 26 + i * 19;
		cairo_move_to(cr, 32, y);
		cairo_line_to(cr, 96, y);
		cairo_stroke(cr);
	}
	for (int i = 1; i < 3; i++) {
		double x = 32 + i * 64 / 3.0;
		cairo_move_to(cr, x, 26);
		cairo_line_to(cr, x, 102);
		cairo_stroke(cr);
	}
	cairo_destroy(cr);
	return s;
}
