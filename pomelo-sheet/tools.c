/* SPDX-License-Identifier: GPL-3.0-or-later */
/* tools.c — 見 tools.h。 */
#define _GNU_SOURCE
#include "tools.h"
#include "formula.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>

/* ------------------------------------------------------------------ */
/* 清單：星期、月份、天干地支…                                              */
/* ------------------------------------------------------------------ */

typedef struct { const char *const *items; int n; } List;

static const char *const L_MONTH_ZH[] = { "一月", "二月", "三月", "四月", "五月", "六月", "七月", "八月", "九月", "十月", "十一月", "十二月" };
static const char *const L_WEEK_ZH[] = { "星期一", "星期二", "星期三", "星期四", "星期五", "星期六", "星期日" };
static const char *const L_WEEK_ZH2[] = { "週一", "週二", "週三", "週四", "週五", "週六", "週日" };
static const char *const L_WEEK_ZH3[] = { "周一", "周二", "周三", "周四", "周五", "周六", "周日" };
static const char *const L_WEEK_ZH4[] = { "禮拜一", "禮拜二", "禮拜三", "禮拜四", "禮拜五", "禮拜六", "禮拜日" };
static const char *const L_WEEK_ZH5[] = { "星期一", "星期二", "星期三", "星期四", "星期五", "星期六", "星期天" };
static const char *const L_STEM[] = { "甲", "乙", "丙", "丁", "戊", "己", "庚", "辛", "壬", "癸" };
static const char *const L_BRANCH[] = { "子", "丑", "寅", "卯", "辰", "巳", "午", "未", "申", "酉", "戌", "亥" };
static const char *const L_NUMZH[] = { "一", "二", "三", "四", "五", "六", "七", "八", "九", "十" };
static const char *const L_MON3[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
static const char *const L_MON[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
static const char *const L_DAY3[] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
static const char *const L_DAY[] = { "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday" };
static const char *const L_QTR[] = { "第一季", "第二季", "第三季", "第四季" };
static const char *const L_QTR2[] = { "Q1", "Q2", "Q3", "Q4" };

#define LST(a) { a, (int)(sizeof a / sizeof a[0]) }
static const List LISTS[] = {
	LST(L_MONTH_ZH), LST(L_WEEK_ZH), LST(L_WEEK_ZH2), LST(L_WEEK_ZH3), LST(L_WEEK_ZH4), LST(L_WEEK_ZH5),
	LST(L_STEM), LST(L_BRANCH), LST(L_NUMZH), LST(L_MON3), LST(L_MON), LST(L_DAY3), LST(L_DAY), LST(L_QTR), LST(L_QTR2),
};

static int list_find(const char *text, const List **out)
{
	for (size_t i = 0; i < sizeof LISTS / sizeof LISTS[0]; i++)
		for (int k = 0; k < LISTS[i].n; k++)
			if (!strcasecmp(text, LISTS[i].items[k])) { *out = &LISTS[i]; return k; }
	return -1;
}

/* ------------------------------------------------------------------ */
/* 結尾數字的文字（第1名、項目03、Item7）                                    */
/* ------------------------------------------------------------------ */

typedef struct { char *prefix, *suffix; long num; int width; } TextNum;

static void tn_free(TextNum *t) { free(t->prefix); free(t->suffix); }

/* 抓字串裡「最後一段」數字；沒有數字回傳 0 */
static int tn_parse(const char *s, TextNum *t)
{
	size_t len = strlen(s);
	long end = (long)len - 1;
	/* 後綴：從最後面往前找到第一個數字 */
	while (end >= 0 && !(s[end] >= '0' && s[end] <= '9')) end--;
	if (end < 0) return 0;
	long start = end;
	while (start > 0 && s[start - 1] >= '0' && s[start - 1] <= '9') start--;
	if (end - start + 1 > 15) return 0;
	t->prefix = strndup(s, (size_t)start);
	t->suffix = strdup(s + end + 1);
	t->num = atol(s + start);
	t->width = (s[start] == '0' && end > start) ? (int)(end - start + 1) : 0;
	return 1;
}

static char *tn_format(const TextNum *t, long v)
{
	char num[32];
	if (t->width) snprintf(num, sizeof num, "%0*ld", t->width, v < 0 ? 0 : v); else snprintf(num, sizeof num, "%ld", v);
	size_t n = strlen(t->prefix) + strlen(num) + strlen(t->suffix) + 1;
	char *o = malloc(n);
	snprintf(o, n, "%s%s%s", t->prefix, num, t->suffix);
	return o;
}

/* ------------------------------------------------------------------ */
/* 填滿                                                                  */
/* ------------------------------------------------------------------ */

static char *num_text(double v)
{
	char buf[40];
	if (fabs(v - round(v)) < 1e-9 && fabs(v) < 1e15) snprintf(buf, sizeof buf, "%.0f", round(v));
	else snprintf(buf, sizeof buf, "%.12g", v);
	return strdup(buf);
}

static int mod_pos(int a, int n) { int m = a % n; return m < 0 ? m + n : m; }

/* 一條線上的 n 個來源格；回傳第 i 格（i 可為負或 >= n）要填入的輸入字串（呼叫端 free）。
 * src_pos(k)：來源第 k 格的位置（列、欄），target 位置由呼叫端給，用來搬公式。 */
typedef struct { Cell **src; int n; int copy; int mode; /* 0 複製 1 數字趨勢 2 清單 3 結尾數字 */
	double slope, icpt; const List *list; int idx0, lstep; TextNum tn; long tn_step; } LineKind;

static void line_classify(LineKind *k)
{
	k->mode = 0;
	if (k->copy) return;
	int n = k->n, all_num = 1, any_formula = 0, all_text = 1;
	for (int i = 0; i < n; i++) {
		Cell *c = k->src[i];
		if (!c || c->type == CELL_EMPTY) { all_num = all_text = 0; continue; }
		if (c->formula) any_formula = 1;
		if (c->type != CELL_NUMBER) all_num = 0;
		if (c->type != CELL_TEXT) all_text = 0;
	}
	if (any_formula) return;
	if (all_num) {
		k->mode = 1;
		if (n == 1) { k->slope = 1; k->icpt = k->src[0]->num; return; }
		double sx = 0, sy = 0, sxy = 0, sxx = 0;
		for (int i = 0; i < n; i++) { double y = k->src[i]->num; sx += i; sy += y; sxy += i * y; sxx += (double)i * i; }
		double den = n * sxx - sx * sx;
		k->slope = den ? (n * sxy - sx * sy) / den : 0;
		k->icpt = (sy - k->slope * sx) / n;
		return;
	}
	if (!all_text) return;
	/* 清單 */
	const List *l0 = NULL;
	int i0 = list_find(k->src[0]->text, &l0);
	if (i0 >= 0) {
		int step = 1, ok = 1;
		if (n >= 2) {
			const List *l1 = NULL;
			int i1 = list_find(k->src[1]->text, &l1);
			if (l1 != l0 || i1 < 0) ok = 0;
			else step = mod_pos(i1 - i0, l0->n) ? i1 - i0 : 1;
			for (int i = 2; ok && i < n; i++) {
				const List *li = NULL;
				int ii = list_find(k->src[i]->text, &li);
				if (li != l0 || ii < 0 || mod_pos(ii - (i0 + step * i), l0->n)) ok = 0;
			}
		}
		if (ok) { k->mode = 2; k->list = l0; k->idx0 = i0; k->lstep = step; return; }
	}
	/* 結尾數字：每格前綴後綴相同 */
	TextNum t0;
	if (!tn_parse(k->src[0]->text, &t0)) return;
	long step = 1; int ok = 1;
	for (int i = 1; i < n && ok; i++) {
		TextNum ti;
		if (!tn_parse(k->src[i]->text, &ti)) { ok = 0; break; }
		if (strcmp(ti.prefix, t0.prefix) || strcmp(ti.suffix, t0.suffix)) ok = 0;
		else if (i == 1) step = ti.num - t0.num;
		else if (ti.num != t0.num + step * i) ok = 0;
		tn_free(&ti);
	}
	if (!ok) { tn_free(&t0); return; }
	k->mode = 3; k->tn = t0; k->tn_step = step;
}

static void line_free(LineKind *k) { if (k->mode == 3) tn_free(&k->tn); }

static void set_cell_text(Cell *c, const char *s) { cell_set_input(c, s); }

/* 把來源第 j 格複製到 (tr,tc)，公式搬相對參照 */
static void copy_to(Sheet *s, Cell *src, int sr, int sc, int tr, int tc)
{
	Cell *t = sheet_cell_grow(s, tr, tc);
	CellStyle st = src ? src->style : (CellStyle){ 0 };
	if (!src || src->type == CELL_EMPTY) { cell_clear(t); t->style = st; return; }
	if (src->formula) {
		char *f = formula_shift(src->formula, tr - sr, tc - sc);
		size_t n = strlen(f) + 2; char *in = malloc(n);
		snprintf(in, n, "=%s", f);
		set_cell_text(t, in); free(in); free(f);
	} else {
		free(t->formula); t->formula = NULL;
		char *text = t->text; t->text = NULL; free(text);
		t->type = src->type; t->num = src->num; t->text = src->text ? strdup(src->text) : NULL;
	}
	t->style = st;
}

void fill_extend(Sheet *s, int r0, int r1, int c0, int c1, FillDir dir, int count, int copy)
{
	if (count <= 0 || r0 < 0 || c0 < 0) return;
	int vertical = dir == FILL_DOWN || dir == FILL_UP;
	int lines = vertical ? c1 - c0 + 1 : r1 - r0 + 1;
	int n = vertical ? r1 - r0 + 1 : c1 - c0 + 1;
	for (int L = 0; L < lines; L++) {
		int fixed = (vertical ? c0 : r0) + L;
		Cell **src = calloc((size_t)n, sizeof(Cell *));
		for (int k = 0; k < n; k++) src[k] = vertical ? sheet_cell(s, r0 + k, fixed) : sheet_cell(s, fixed, c0 + k);
		LineKind k = { .src = src, .n = n, .copy = copy };
		line_classify(&k);
		for (int j = 0; j < count; j++) {
			int i = (dir == FILL_DOWN || dir == FILL_RIGHT) ? n + j : -1 - j;
			int pos = vertical ? (dir == FILL_DOWN ? r1 + 1 + j : r0 - 1 - j) : (dir == FILL_RIGHT ? c1 + 1 + j : c0 - 1 - j);
			if (pos < 0) break;
			int tr = vertical ? pos : fixed, tc = vertical ? fixed : pos;
			int m = mod_pos(i, n);
			Cell *base = src[m];
			int sr = vertical ? r0 + m : fixed, sc = vertical ? fixed : c0 + m;
			if (k.mode == 1) {
				Cell *t = sheet_cell_grow(s, tr, tc);
				char *txt = num_text(k.icpt + k.slope * i);
				cell_set_input(t, txt); free(txt);
				t->style = base->style;
			} else if (k.mode == 2) {
				Cell *t = sheet_cell_grow(s, tr, tc);
				const char *item = k.list->items[mod_pos(k.idx0 + k.lstep * i, k.list->n)];
				cell_set_input(t, item);
				t->style = base->style;
			} else if (k.mode == 3) {
				Cell *t = sheet_cell_grow(s, tr, tc);
				char *txt = tn_format(&k.tn, k.tn.num + k.tn_step * i);
				/* 結尾是數字的文字（例如「007」）要當文字存，不要被轉成數字 */
				free(t->formula); t->formula = NULL; free(t->text);
				t->type = CELL_TEXT; t->num = 0; t->text = txt;
				t->style = base->style;
			} else copy_to(s, base, sr, sc, tr, tc);
		}
		line_free(&k);
		free(src);
	}
}

void fill_series(Sheet *s, int r0, int c0, FillDir dir, double start, double step, int count)
{
	for (int j = 0; j < count; j++) {
		int tr = dir == FILL_DOWN ? r0 + j : r0, tc = dir == FILL_RIGHT ? c0 + j : c0;
		Cell *t = sheet_cell_grow(s, tr, tc);
		char *txt = num_text(start + step * j);
		cell_set_input(t, txt); free(txt);
	}
}

/* ------------------------------------------------------------------ */
/* 排序                                                                  */
/* ------------------------------------------------------------------ */

typedef struct { Sheet *s; int c0; int key1, desc1, key2, desc2; int r0; } SortCtx;
typedef struct { int row; } SortItem;

static int cell_rank(const Cell *c)
{
	if (!c || c->type == CELL_EMPTY) return 4;
	if (c->type == CELL_NUMBER) return 0;
	if (c->type == CELL_TEXT) return (c->text && !c->text[0]) ? 4 : 1;
	if (c->type == CELL_BOOL) return 2;
	return 3;
}

static int cmp_cells(const Cell *a, const Cell *b, int desc)
{
	int ra = cell_rank(a), rb = cell_rank(b);
	if (ra == 4 || rb == 4) return ra == rb ? 0 : (ra == 4 ? 1 : -1);   /* 空白永遠排最後，不受升降影響 */
	int r;
	if (ra != rb) r = ra - rb;
	else if (ra == 0 || ra == 2) r = a->num < b->num ? -1 : a->num > b->num;
	else r = strcasecmp(a->text ? a->text : "", b->text ? b->text : "");
	return desc ? -r : r;
}

static SortCtx *g_sort;
static int sort_cmp(const void *x, const void *y)
{
	const SortItem *a = x, *b = y;
	Sheet *s = g_sort->s;
	int r = cmp_cells(sheet_cell(s, a->row, g_sort->key1), sheet_cell(s, b->row, g_sort->key1), g_sort->desc1);
	if (!r && g_sort->key2 >= 0) r = cmp_cells(sheet_cell(s, a->row, g_sort->key2), sheet_cell(s, b->row, g_sort->key2), g_sort->desc2);
	return r ? r : a->row - b->row;   /* 穩定：同值維持原本順序 */
}

void sort_rows(Sheet *s, int r0, int r1, int c0, int c1, int has_header, int key1, int desc1, int key2, int desc2)
{
	int first = r0 + (has_header ? 1 : 0);
	if (first >= r1 || key1 < c0 || key1 > c1) return;
	if (key2 < c0 || key2 > c1) key2 = -1;
	sheet_ensure(s, r1, c1);
	int n = r1 - first + 1;
	SortItem *it = malloc((size_t)n * sizeof *it);
	for (int i = 0; i < n; i++) it[i].row = first + i;
	SortCtx ctx = { s, c0, key1, desc1, key2, desc2, first };
	g_sort = &ctx;
	qsort(it, (size_t)n, sizeof *it, sort_cmp);
	int w = c1 - c0 + 1;
	Cell *tmp = calloc((size_t)n * (size_t)w, sizeof(Cell));
	for (int i = 0; i < n; i++)
		for (int c = 0; c < w; c++) {
			Cell *src = sheet_cell(s, it[i].row, c0 + c);
			Cell *dst = &tmp[(size_t)i * w + c];
			cell_copy_into(dst, src);
			if (dst->formula) {   /* 列變了：相對參照跟著搬 */
				char *f = formula_shift(dst->formula, (first + i) - it[i].row, 0);
				free(dst->formula); dst->formula = f;
			}
		}
	for (int i = 0; i < n; i++)
		for (int c = 0; c < w; c++) {
			Cell *dst = sheet_cell(s, first + i, c0 + c);
			cell_clear(dst);
			*dst = tmp[(size_t)i * w + c];   /* 所有權直接移轉 */
		}
	free(tmp);
	free(it);
}

/* ------------------------------------------------------------------ */
/* 區域                                                                  */
/* ------------------------------------------------------------------ */

static int row_has_data(Sheet *s, int r, int c0, int c1)
{
	for (int c = c0; c <= c1; c++) { Cell *x = sheet_cell(s, r, c); if (x && x->type != CELL_EMPTY) return 1; }
	return 0;
}
static int col_has_data(Sheet *s, int c, int r0, int r1)
{
	for (int r = r0; r <= r1; r++) { Cell *x = sheet_cell(s, r, c); if (x && x->type != CELL_EMPTY) return 1; }
	return 0;
}

void current_region(Sheet *s, int r, int c, int *R0, int *R1, int *C0, int *C1)
{
	int r0 = r, r1 = r, c0 = c, c1 = c, changed = 1;
	while (changed) {
		changed = 0;
		if (r0 > 0 && row_has_data(s, r0 - 1, c0 > 0 ? c0 - 1 : c0, c1 + 1)) { r0--; changed = 1; }
		if (r1 + 1 < s->nrow && row_has_data(s, r1 + 1, c0 > 0 ? c0 - 1 : c0, c1 + 1)) { r1++; changed = 1; }
		if (c0 > 0 && col_has_data(s, c0 - 1, r0 > 0 ? r0 - 1 : r0, r1 + 1)) { c0--; changed = 1; }
		if (c1 + 1 < s->ncol && col_has_data(s, c1 + 1, r0 > 0 ? r0 - 1 : r0, r1 + 1)) { c1++; changed = 1; }
	}
	*R0 = r0; *R1 = r1; *C0 = c0; *C1 = c1;
}

int region_has_header(Sheet *s, int r0, int r1, int c0, int c1)
{
	if (r1 <= r0) return 0;
	int texts = 0;
	for (int c = c0; c <= c1; c++) {
		Cell *x = sheet_cell(s, r0, c);
		if (!x || x->type == CELL_EMPTY) continue;
		if (x->type != CELL_TEXT || x->formula) return 0;
		texts++;
	}
	if (!texts) return 0;
	for (int c = c0; c <= c1; c++) { Cell *x = sheet_cell(s, r0 + 1, c); if (x && x->type != CELL_TEXT && x->type != CELL_EMPTY) return 1; }
	return 0;
}
