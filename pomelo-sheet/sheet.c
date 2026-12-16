/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sheet.c — 見 sheet.h */
#define _GNU_SOURCE
#include "sheet.h"
#include "formula.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>

/* ------------------------------------------------------------------ */
/* 儲存格                                                                */
/* ------------------------------------------------------------------ */

void cell_clear(Cell *c)
{
	free(c->formula);
	free(c->text);
	CellStyle style = c->style;
	memset(c, 0, sizeof *c);
	c->style = style;   /* 格式（字型顏色等）清掉內容後保留，跟 Excel／Sheets 的習慣一樣 */
}

void cell_copy_into(Cell *dst, const Cell *src)
{
	*dst = *src;
	dst->formula = src->formula ? strdup(src->formula) : NULL;
	dst->text = src->text ? strdup(src->text) : NULL;
}

static int parse_number(const char *s, double *out)
{
	if (!*s) return 0;
	char *end;
	double v = strtod(s, &end);
	while (*end == ' ') end++;
	if (*end) return 0;
	*out = v;
	return 1;
}

void cell_set_input(Cell *c, const char *input)
{
	cell_clear(c);
	while (*input == ' ') input++;
	if (!*input) return;
	if (*input == '=' && input[1]) {
		c->formula = strdup(input + 1);
		c->type = CELL_TEXT;
		c->text = strdup("");   /* 還沒算過之前先當空字串，workbook_recalc() 會補上真正的值 */
		return;
	}
	double num;
	if (!strcasecmp(input, "TRUE")) { c->type = CELL_BOOL; c->num = 1; return; }
	if (!strcasecmp(input, "FALSE")) { c->type = CELL_BOOL; c->num = 0; return; }
	if (parse_number(input, &num)) { c->type = CELL_NUMBER; c->num = num; return; }
	size_t n = strlen(input);
	if (n >= 2 && input[0] == '%' ) { /* 不特別處理，當文字 */ }
	if (n > 0 && input[n - 1] == '%') {
		char buf[64];
		snprintf(buf, sizeof buf, "%.*s", (int)(n - 1), input);
		if (parse_number(buf, &num)) { c->type = CELL_NUMBER; c->num = num / 100.0; c->style.numfmt = NUMFMT_PERCENT; return; }
	}
	c->type = CELL_TEXT;
	c->text = strdup(input);
}

static void fmt_number(double v, NumFmt fmt, char *out, size_t n)
{
	if (fmt == NUMFMT_PERCENT) {
		snprintf(out, n, "%.2f%%", v * 100.0);
		return;
	}
	if (fabs(v) < 1e15 && v == (long long)v) { snprintf(out, n, "%lld", (long long)v); return; }
	snprintf(out, n, "%.10g", v);
}

char *cell_input_text(const Cell *c)
{
	if (c->formula) {
		size_t n = strlen(c->formula) + 2;
		char *out = malloc(n);
		snprintf(out, n, "=%s", c->formula);
		return out;
	}
	return cell_display_text(c);
}

char *cell_display_text(const Cell *c)
{
	char buf[64];
	switch (c->type) {
	case CELL_NUMBER: fmt_number(c->num, c->style.numfmt, buf, sizeof buf); return strdup(buf);
	case CELL_BOOL: return strdup(c->num ? "TRUE" : "FALSE");
	case CELL_TEXT: return strdup(c->text ? c->text : "");
	case CELL_ERROR: return strdup(c->text ? c->text : "#ERROR!");
	default: return strdup("");
	}
}

/* ------------------------------------------------------------------ */
/* 工作表                                                               */
/* ------------------------------------------------------------------ */

/* 新長出來的儲存格（calloc／realloc 補的那些）要把 color/bg 設成「自動／無填滿」的哨兵值，
 * 不能留著 calloc 給的 0（0 剛好是黑色，會變成黑底黑字）。 */
static void init_cell_range(Cell *cells, int n)
{
	for (int i = 0; i < n; i++) { cells[i].style.color = SCOLOR_AUTO; cells[i].style.bg = SCOLOR_NONE; }
}

Sheet *sheet_init(Sheet *s, const char *name, int nrow, int ncol)
{
	memset(s, 0, sizeof *s);
	snprintf(s->name, sizeof s->name, "%s", name);
	s->nrow = nrow; s->ncol = ncol;
	s->cell = calloc((size_t)nrow * (size_t)ncol, sizeof(Cell));
	init_cell_range(s->cell, nrow * ncol);
	s->colw = calloc((size_t)ncol, sizeof(double));
	s->rowh = calloc((size_t)nrow, sizeof(double));
	s->default_colw = 64.0;
	s->default_rowh = 18.0;
	return s;
}

void sheet_clear(Sheet *s)
{
	for (int i = 0; i < s->nrow * s->ncol; i++) cell_clear(&s->cell[i]);
	free(s->cell);
	free(s->colw);
	free(s->rowh);
	memset(s, 0, sizeof *s);
}

void sheet_ensure(Sheet *s, int row, int col)
{
	if (col >= s->ncol) {
		int oldcol = s->ncol;
		int newcol = col + 1;
		Cell *nc = calloc((size_t)s->nrow * (size_t)newcol, sizeof(Cell));
		for (int r = 0; r < s->nrow; r++) {
			memcpy(nc + (size_t)r * newcol, s->cell + (size_t)r * oldcol, (size_t)oldcol * sizeof(Cell));
			init_cell_range(nc + (size_t)r * newcol + oldcol, newcol - oldcol);
		}
		free(s->cell);
		s->cell = nc;
		double *ncw = calloc((size_t)newcol, sizeof(double));
		memcpy(ncw, s->colw, (size_t)oldcol * sizeof(double));
		free(s->colw);
		s->colw = ncw;
		s->ncol = newcol;
	}
	if (row >= s->nrow) {
		int newrow = row + 1;
		s->cell = realloc(s->cell, (size_t)newrow * (size_t)s->ncol * sizeof(Cell));
		memset(s->cell + (size_t)s->nrow * s->ncol, 0, (size_t)(newrow - s->nrow) * (size_t)s->ncol * sizeof(Cell));
		init_cell_range(s->cell + (size_t)s->nrow * s->ncol, (newrow - s->nrow) * s->ncol);
		s->rowh = realloc(s->rowh, (size_t)newrow * sizeof(double));
		memset(s->rowh + s->nrow, 0, (size_t)(newrow - s->nrow) * sizeof(double));
		s->nrow = newrow;
	}
}

Cell *sheet_cell(Sheet *s, int row, int col)
{
	if (row < 0 || col < 0 || row >= s->nrow || col >= s->ncol) return NULL;
	return &s->cell[row * s->ncol + col];
}

Cell *sheet_cell_grow(Sheet *s, int row, int col)
{
	sheet_ensure(s, row, col);
	return &s->cell[row * s->ncol + col];
}

void sheet_insert_row(Sheet *s, int at)
{
	if (at < 0) at = 0;
	if (at > s->nrow) at = s->nrow;
	sheet_ensure(s, s->nrow, s->ncol - 1);   /* 先長一列出來 */
	memmove(s->cell + (size_t)(at + 1) * s->ncol, s->cell + (size_t)at * s->ncol, (size_t)(s->nrow - at - 1) * (size_t)s->ncol * sizeof(Cell));
	memset(s->cell + (size_t)at * s->ncol, 0, (size_t)s->ncol * sizeof(Cell));
	init_cell_range(s->cell + (size_t)at * s->ncol, s->ncol);
	memmove(s->rowh + at + 1, s->rowh + at, (size_t)(s->nrow - at - 1) * sizeof(double));
	s->rowh[at] = 0;
}

void sheet_delete_row(Sheet *s, int at)
{
	if (at < 0 || at >= s->nrow || s->nrow <= 1) return;
	for (int c = 0; c < s->ncol; c++) cell_clear(&s->cell[at * s->ncol + c]);
	memmove(s->cell + (size_t)at * s->ncol, s->cell + (size_t)(at + 1) * s->ncol, (size_t)(s->nrow - at - 1) * (size_t)s->ncol * sizeof(Cell));
	memmove(s->rowh + at, s->rowh + at + 1, (size_t)(s->nrow - at - 1) * sizeof(double));
	s->nrow--;
}

void sheet_insert_col(Sheet *s, int at)
{
	int oldcol = s->ncol;
	if (at < 0) at = 0;
	if (at > oldcol) at = oldcol;
	int newcol = oldcol + 1;
	Cell *nc = calloc((size_t)s->nrow * (size_t)newcol, sizeof(Cell));
	for (int r = 0; r < s->nrow; r++) {
		memcpy(nc + (size_t)r * newcol, s->cell + (size_t)r * oldcol, (size_t)at * sizeof(Cell));
		memcpy(nc + (size_t)r * newcol + at + 1, s->cell + (size_t)r * oldcol + at, (size_t)(oldcol - at) * sizeof(Cell));
		init_cell_range(nc + (size_t)r * newcol + at, 1);
	}
	free(s->cell);
	s->cell = nc;
	double *ncw = calloc((size_t)newcol, sizeof(double));
	memcpy(ncw, s->colw, (size_t)at * sizeof(double));
	memcpy(ncw + at + 1, s->colw + at, (size_t)(oldcol - at) * sizeof(double));
	free(s->colw);
	s->colw = ncw;
	s->ncol = newcol;
}

void sheet_delete_col(Sheet *s, int at)
{
	int oldcol = s->ncol;
	if (at < 0 || at >= oldcol || oldcol <= 1) return;
	int newcol = oldcol - 1;
	Cell *nc = calloc((size_t)s->nrow * (size_t)newcol, sizeof(Cell));
	for (int r = 0; r < s->nrow; r++) {
		for (int c = 0; c < oldcol; c++) {
			if (c == at) { cell_clear(&s->cell[r * oldcol + c]); continue; }
			int dc = c < at ? c : c - 1;
			nc[r * newcol + dc] = s->cell[r * oldcol + c];
		}
	}
	free(s->cell);
	s->cell = nc;
	double *ncw = calloc((size_t)newcol, sizeof(double));
	memcpy(ncw, s->colw, (size_t)at * sizeof(double));
	memcpy(ncw + at, s->colw + at + 1, (size_t)(newcol - at) * sizeof(double));
	free(s->colw);
	s->colw = ncw;
	s->ncol = newcol;
}

/* ------------------------------------------------------------------ */
/* 活頁簿                                                                */
/* ------------------------------------------------------------------ */

Workbook *workbook_new(void)
{
	Workbook *wb = calloc(1, sizeof *wb);
	snprintf(wb->default_font, sizeof wb->default_font, "Noto Sans CJK TC");
	wb->default_size = 11;
	workbook_add_sheet(wb, "工作表1");
	return wb;
}

void workbook_free(Workbook *wb)
{
	if (!wb) return;
	for (int i = 0; i < wb->nsheet; i++) sheet_clear(&wb->sheet[i]);
	free(wb->sheet);
	free(wb);
}

int workbook_add_sheet(Workbook *wb, const char *name)
{
	if (wb->nsheet >= wb->sheetcap) { wb->sheetcap = wb->sheetcap ? wb->sheetcap * 2 : 4; wb->sheet = realloc(wb->sheet, (size_t)wb->sheetcap * sizeof(Sheet)); }
	sheet_init(&wb->sheet[wb->nsheet], name, 100, 26);
	return wb->nsheet++;
}

void workbook_delete_sheet(Workbook *wb, int idx)
{
	if (idx < 0 || idx >= wb->nsheet || wb->nsheet <= 1) return;
	sheet_clear(&wb->sheet[idx]);
	memmove(&wb->sheet[idx], &wb->sheet[idx + 1], (size_t)(wb->nsheet - idx - 1) * sizeof(Sheet));
	wb->nsheet--;
	if (wb->cur_sheet >= wb->nsheet) wb->cur_sheet = wb->nsheet - 1;
}

Workbook *workbook_clone(const Workbook *src)
{
	Workbook *wb = calloc(1, sizeof *wb);
	memcpy(wb->default_font, src->default_font, sizeof wb->default_font);
	wb->default_size = src->default_size;
	wb->cur_sheet = src->cur_sheet;
	wb->sheetcap = src->nsheet;
	wb->sheet = calloc((size_t)wb->sheetcap, sizeof(Sheet));
	for (int si = 0; si < src->nsheet; si++) {
		const Sheet *ss = &src->sheet[si];
		Sheet *ds = sheet_init(&wb->sheet[si], ss->name, ss->nrow, ss->ncol);
		ds->default_colw = ss->default_colw;
		ds->default_rowh = ss->default_rowh;
		memcpy(ds->colw, ss->colw, (size_t)ss->ncol * sizeof(double));
		memcpy(ds->rowh, ss->rowh, (size_t)ss->nrow * sizeof(double));
		for (int i = 0; i < ss->nrow * ss->ncol; i++) cell_copy_into(&ds->cell[i], &ss->cell[i]);
		wb->nsheet++;
	}
	return wb;
}

size_t workbook_size_estimate(const Workbook *wb)
{
	size_t n = sizeof(Workbook);
	for (int si = 0; si < wb->nsheet; si++) {
		const Sheet *s = &wb->sheet[si];
		n += sizeof(Sheet) + (size_t)s->ncol * sizeof(double) + (size_t)s->nrow * sizeof(double);
		for (int i = 0; i < s->nrow * s->ncol; i++) {
			const Cell *c = &s->cell[i];
			n += sizeof(Cell);
			if (c->formula) n += strlen(c->formula) + 1;
			if (c->text) n += strlen(c->text) + 1;
		}
	}
	return n;
}

/* ------------------------------------------------------------------ */
/* 重新計算                                                              */
/* ------------------------------------------------------------------ */

void workbook_recalc(Workbook *wb)
{
	int any_formula = 0;
	for (int si = 0; si < wb->nsheet; si++) {
		Sheet *s = &wb->sheet[si];
		for (int i = 0; i < s->nrow * s->ncol; i++) if (s->cell[i].formula) any_formula = 1;
	}
	if (!any_formula) return;

	int max_pass = 0;
	for (int si = 0; si < wb->nsheet; si++) {
		Sheet *s = &wb->sheet[si];
		for (int i = 0; i < s->nrow * s->ncol; i++) if (s->cell[i].formula) max_pass++;
	}
	max_pass += 2;
	if (max_pass > 400) max_pass = 400;   /* 保底上限，避免真的有很大量公式時這招太慢 */

	int changed = 1;
	int pass;
	for (pass = 0; pass < max_pass && changed; pass++) {
		changed = 0;
		for (int si = 0; si < wb->nsheet; si++) {
			Sheet *s = &wb->sheet[si];
			for (int r = 0; r < s->nrow; r++) {
				for (int c = 0; c < s->ncol; c++) {
					Cell *cell = &s->cell[r * s->ncol + c];
					if (!cell->formula) continue;
					FValue v = formula_eval(wb, si, cell->formula);
					CellType newtype; double newnum = 0; char *newtext = NULL;
					if (v.type == FV_NUM) { newtype = CELL_NUMBER; newnum = v.num; }
					else if (v.type == FV_STR) { newtype = CELL_TEXT; newtext = v.str; v.str = NULL; }
					else if (v.type == FV_BOOL) { newtype = CELL_BOOL; newnum = v.num; }
					else { newtype = CELL_ERROR; newtext = v.str; v.str = NULL; }
					fvalue_free(&v);
					int diff = newtype != cell->type || newnum != cell->num ||
					          (newtext && (!cell->text || strcmp(newtext, cell->text))) ||
					          (!newtext && cell->text && cell->text[0]);
					if (diff) {
						free(cell->text);
						cell->text = newtext;
						cell->type = newtype;
						cell->num = newnum;
						changed = 1;
					} else {
						free(newtext);
					}
				}
			}
		}
	}
	if (changed) {
		/* 超過上限還沒穩定下來：視為循環參照，把這一輪還在變動的公式格標成錯誤 */
		for (int si = 0; si < wb->nsheet; si++) {
			Sheet *s = &wb->sheet[si];
			for (int i = 0; i < s->nrow * s->ncol; i++) {
				Cell *cell = &s->cell[i];
				if (!cell->formula) continue;
				if (cell->type != CELL_ERROR) {
					free(cell->text);
					cell->type = CELL_ERROR;
					cell->text = strdup("#CIRCULAR!");
				}
			}
		}
	}
}

/* ------------------------------------------------------------------ */
/* A1 表示法                                                            */
/* ------------------------------------------------------------------ */

void col_to_letters(int col, char *out, size_t n)
{
	char buf[16];
	int i = 0;
	col++;
	while (col > 0 && i < (int)sizeof buf - 1) {
		int rem = (col - 1) % 26;
		buf[i++] = (char)('A' + rem);
		col = (col - 1) / 26;
	}
	int k = 0;
	for (int j = i - 1; j >= 0 && k + 1 < (int)n; j--) out[k++] = buf[j];
	out[k] = 0;
}

int letters_to_col(const char *s, int *consumed)
{
	int col = 0, i = 0;
	while (s[i] && isupper((unsigned char)s[i])) { col = col * 26 + (s[i] - 'A' + 1); i++; }
	if (consumed) *consumed = i;
	return col - 1;
}

void cell_ref_text(int row, int col, char *out, size_t n)
{
	char letters[16];
	col_to_letters(col, letters, sizeof letters);
	snprintf(out, n, "%s%d", letters, row + 1);
}
