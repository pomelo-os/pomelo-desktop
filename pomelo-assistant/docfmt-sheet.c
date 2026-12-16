/* SPDX-License-Identifier: GPL-3.0-or-later */
/* docfmt-sheet.c — 試算表（.xlsx、.ods）：直接用 pomelo-sheet 的 xlsx.c、ods.c、sheet.c、formula.c 讀寫與計算（見 docfmt.h） */
#define _GNU_SOURCE
#include "docfmt.h"
#include "docfmt-util.h"
#include "../pomelo-sheet/sheet.h"
#include "../pomelo-sheet/xlsx.h"
#include "../pomelo-sheet/ods.h"
#include "../pomelo-sheet/formula.h"
#include <ctype.h>
#include <math.h>

#define MAX_ROWS 5000
#define MAX_COLS 100

static int is_xlsx(const char *p) { return !strcasecmp(df_ext(p), "xlsx"); }

static Workbook *s_load(const char *path, char *err)
{
	Workbook *wb = is_xlsx(path) ? xlsx_read(path) : ods_read(path);
	if (!wb) { df_seterr(err, "打不開這個試算表（檔案可能損毀，或根本不是試算表檔）"); return NULL; }
	workbook_recalc(wb);
	return wb;
}

static int s_store(const Workbook *wb, const char *path) { return is_xlsx(path) ? xlsx_write(wb, path) : ods_write(wb, path); }

static int cell_used(const Cell *c) { return c->type != CELL_EMPTY || c->formula; }

static void used_range(const Sheet *s, int *maxr, int *maxc)
{
	*maxr = *maxc = -1;
	for (int r = 0; r < s->nrow; r++)
		for (int c = 0; c < s->ncol; c++)
			if (cell_used(&s->cell[r * s->ncol + c])) { if (r > *maxr) *maxr = r; if (c > *maxc) *maxc = c; }
}

static int pick_sheet(Workbook *wb, const char *name, char *err)
{
	if (!name || !*name) return 0;
	for (int i = 0; i < wb->nsheet; i++) if (!strcasecmp(wb->sheet[i].name, name)) return i;
	DfB b = { 0 };
	for (int i = 0; i < wb->nsheet; i++) dfb_fmt(&b, "%s「%s」", i ? "、" : "", wb->sheet[i].name);
	df_seterr(err, "沒有叫「%.40s」的工作表（有：%.200s）", name, b.s ? b.s : "");
	free(b.s);
	return -1;
}

/* A1 → row、col（0 起算）；endp 指到後面 */
static int parse_cell(const char *s, int *row, int *col, const char **endp)
{
	char up[24];
	size_t n = 0;
	while (*s == '$') s++;
	while (isalpha((unsigned char)*s) && n < 5) up[n++] = (char)toupper((unsigned char)*s++);
	if (!n) return 0;
	up[n] = 0;
	int used = 0, c = letters_to_col(up, &used);
	if (c < 0 || (size_t)used != n || c >= MAX_COLS) return 0;
	while (*s == '$') s++;
	if (!isdigit((unsigned char)*s)) return 0;
	long r = 0;
	while (isdigit((unsigned char)*s)) { r = r * 10 + (*s - '0'); if (r > MAX_ROWS) return 0; s++; }
	if (r < 1) return 0;
	*row = (int)r - 1; *col = c; *endp = s;
	return 1;
}

/* B1 或 B1:D3；回傳 1 成功 */
static int parse_range(const char *s, int *r0, int *c0, int *r1, int *c1)
{
	const char *e;
	while (*s == ' ') s++;
	if (!parse_cell(s, r0, c0, &e)) return 0;
	if (*e == ':') { if (!parse_cell(e + 1, r1, c1, &e)) return 0; }
	else { *r1 = *r0; *c1 = *c0; }
	while (*e == ' ') e++;
	if (*e) return 0;
	if (*r1 < *r0) { int t = *r0; *r0 = *r1; *r1 = t; }
	if (*c1 < *c0) { int t = *c0; *c0 = *c1; *c1 = t; }
	return 1;
}

static void cell_text(const Cell *c, char *out, size_t n)
{
	char *d = cell_display_text(c);
	char tmp[200];
	df_snip(tmp, sizeof tmp, d, 60);
	free(d);
	if (c->formula) {
		char ftmp[160];
		df_snip(ftmp, sizeof ftmp, c->formula, 70);
		snprintf(out, n, "%s（公式 =%s）", tmp, ftmp);
	} else snprintf(out, n, "%s", tmp);
}

char *ds_read(const char *path, const char *sheet, const char *range, int max_chars, char *err)
{
	Workbook *wb = s_load(path, err);
	if (!wb) return NULL;
	int si = pick_sheet(wb, sheet, err);
	if (si < 0) { workbook_free(wb); return NULL; }
	Sheet *s = &wb->sheet[si];
	int mr, mc, r0 = 0, c0 = 0, r1, c1;
	used_range(s, &mr, &mc);
	DfB b = { 0 };
	dfb_str(&b, wb->nsheet > 1 ? "試算表有 " : "試算表有 ");
	dfb_fmt(&b, "%d 張工作表（", wb->nsheet);
	for (int i = 0; i < wb->nsheet && i < 12; i++) dfb_fmt(&b, "%s「%s」", i ? "、" : "", wb->sheet[i].name);
	dfb_str(&b, "）。\n");
	char ra[24] = "";
	if (mr >= 0) { char l[16]; col_to_letters(mc, l, sizeof l); snprintf(ra, sizeof ra, "A1:%s%d", l, mr + 1); }
	dfb_fmt(&b, "工作表「%s」的使用範圍：%s\n", s->name, mr >= 0 ? ra : "（空的）");
	if (mr < 0) { workbook_free(wb); return dfb_take(&b); }
	int limited_rows = 0, limited_cols = 0;
	if (range && *range) {
		if (!parse_range(range, &r0, &c0, &r1, &c1)) { df_seterr(err, "範圍的寫法不對（要像 A1:D10）"); free(b.s); workbook_free(wb); return NULL; }
	} else { r1 = mr; c1 = mc; }
	if (r1 - r0 >= 80) { r1 = r0 + 79; limited_rows = 1; }
	if (c1 - c0 >= 26) { c1 = c0 + 25; limited_cols = 1; }
	for (int r = r0; r <= r1; r++) {
		if ((int)b.n > max_chars) { dfb_str(&b, "…（內容太長，後面沒有列出）\n"); break; }
		int any = 0;
		DfB line = { 0 };
		for (int c = c0; c <= c1; c++) {
			const Cell *cell = sheet_cell(s, r, c);
			if (!cell || !cell_used(cell)) continue;
			char ref[24], txt[420];
			cell_ref_text(r, c, ref, sizeof ref);
			cell_text(cell, txt, sizeof txt);
			dfb_fmt(&line, "%s%s=%s", any ? "｜" : "", ref, txt);
			any = 1;
		}
		if (any) dfb_fmt(&b, "第 %d 列：%s\n", r + 1, line.s);
		free(line.s);
	}
	if (limited_rows || limited_cols) dfb_fmt(&b, "（只列出一部分%s，要看別的範圍請指定，例如 A1:D10）\n", limited_rows && limited_cols ? "列與欄" : limited_rows ? "列" : "欄");
	workbook_free(wb);
	return dfb_take(&b);
}

/* ---- 編輯 ---- */

static int looks_number(const char *s)
{
	/* 嚴格的數字：strtod 太寬鬆（inf、nan、0x10 會被當成數字） */
	const char *p = s;
	if (*p == '+' || *p == '-') p++;
	int digits = 0, dots = 0;
	for (; *p; p++) {
		if (isdigit((unsigned char)*p)) digits++;
		else if (*p == '.' && !dots) dots++;
		else break;
	}
	if (!digits) return 0;
	if (*p == 'e' || *p == 'E') {
		p++;
		if (*p == '+' || *p == '-') p++;
		if (!isdigit((unsigned char)*p)) return 0;
		while (isdigit((unsigned char)*p)) p++;
	}
	if (*p == '%') p++;
	return !*p;
}

/* 1,234 或 1,234.5 */
static int comma_number(const char *s, char *out, size_t n)
{
	const char *p = s;
	size_t o = 0;
	if (*p == '+' || *p == '-') out[o++] = *p++;
	int grp = 0;
	while (isdigit((unsigned char)*p) && grp < 3) { out[o++] = *p++; grp++; }
	if (!grp || *p != ',') return 0;
	while (*p == ',') {
		p++;
		for (int i = 0; i < 3; i++) { if (!isdigit((unsigned char)*p)) return 0; if (o + 2 < n) out[o++] = *p; p++; }
	}
	if (*p == '.') { if (o + 2 < n) out[o++] = *p++; while (isdigit((unsigned char)*p)) { if (o + 2 < n) out[o++] = *p; p++; } }
	if (*p) return 0;
	out[o] = 0;
	return 1;
}

/* 公式只允許看得懂的字元（擋掉 | [ ] @ \ { } ; 之類試算表軟體拿來做怪事的符號）；函式名稱對不對由計算引擎判斷（#NAME? 就拒絕） */
static int formula_chars_ok(const char *f)
{
	for (const unsigned char *p = (const unsigned char *)f; *p; p++) {
		if (*p >= 0x80 || isalnum(*p)) continue;
		if (strchr(" .,:()+-*/^&<>=%$'!\"_", *p)) continue;
		return 0;
	}
	return strlen(f) <= 500;
}

static int set_value(Cell *c, const char *in, char *err)
{
	while (*in == ' ') in++;
	if (*in == '=') {
		if (!in[1]) { cell_clear(c); return 0; }
		if (!formula_chars_ok(in + 1)) { df_seterr(err, "公式「%.60s」含有不能用的符號", in); return -1; }
		cell_set_input(c, in);
		return 0;
	}
	if (!df_text_ok(in, 2000)) { df_seterr(err, "儲存格內容有不能用的字元或太長"); return -1; }
	char nb[96];
	if (looks_number(in) || !strcasecmp(in, "TRUE") || !strcasecmp(in, "FALSE")) { cell_set_input(c, in); return 0; }
	if (strlen(in) < 60 && comma_number(in, nb, sizeof nb)) { cell_set_input(c, nb); return 0; }
	cell_clear(c);
	if (*in) { c->type = CELL_TEXT; c->text = strdup(in); }
	return 0;
}

/* 整本的內容摘要（寫檔後重新讀入比對用） */
static char *s_fulltext(Workbook *wb)
{
	DfB b = { 0 };
	for (int i = 0; i < wb->nsheet; i++) {
		Sheet *s = &wb->sheet[i];
		dfb_fmt(&b, "[%s]\n", s->name);
		for (int r = 0; r < s->nrow; r++)
			for (int c = 0; c < s->ncol; c++) {
				Cell *cell = &s->cell[r * s->ncol + c];
				if (!cell_used(cell)) continue;
				char *d = cell_display_text(cell);
				dfb_fmt(&b, "%d,%d=%s|%s\n", r, c, d, cell->formula ? cell->formula : "");
				free(d);
			}
	}
	return dfb_take(&b);
}

typedef struct { int r, c; char *old; char oldf[200]; } Touch;

static void touch_old(Touch *t, const Cell *cell)
{
	char *d = cell ? cell_display_text(cell) : strdup("");
	t->old = d;
	t->oldf[0] = 0;
	if (cell && cell->formula) snprintf(t->oldf, sizeof t->oldf, "=%.190s", cell->formula);
}

static int parse_at(const char *s, int *n)
{
	/* 第幾列（數字）或第幾欄（字母或數字）；回傳 0 起算的值 */
	if (!s || !*s) return 0;
	if (isdigit((unsigned char)*s)) { char *e; long v = strtol(s, &e, 10); if (*e || v < 1 || v > MAX_ROWS) return 0; *n = (int)v - 1; return 1; }
	char up[8];
	size_t k = 0;
	for (; s[k] && k < 4; k++) { if (!isalpha((unsigned char)s[k])) return 0; up[k] = (char)toupper((unsigned char)s[k]); }
	if (s[k] || !k) return 0;
	up[k] = 0;
	int used;
	int c = letters_to_col(up, &used);
	if (c < 0 || c >= MAX_COLS) return 0;
	*n = c;
	return 1;
}

static int has_formula(const Workbook *wb)
{
	for (int i = 0; i < wb->nsheet; i++) {
		const Sheet *s = &wb->sheet[i];
		for (int j = 0; j < s->nrow * s->ncol; j++) if (s->cell[j].formula) return 1;
	}
	return 0;
}

int ds_edit(const char *src, const char *dst, const char *op, const char *sheet, const char *at, const char *const *refs, const char *const *vals, int n,
            int dry, char **desc, char *err)
{
	Workbook *wb = s_load(src, err);
	if (!wb) return -1;
	int si = pick_sheet(wb, sheet, err);
	if (si < 0) { workbook_free(wb); return -1; }
	Sheet *s = &wb->sheet[si];
	Touch *tv = calloc(DF_MAX_ITEMS + 1, sizeof *tv);
	int nt = 0, rc = -1;
	DfB out = { 0 };
	int mr, mc;
	used_range(s, &mr, &mc);
	char *what = NULL;

#define TOUCH(R, C) do { \
		if (nt >= DF_MAX_ITEMS) { df_seterr(err, "一次最多改 %d 格", DF_MAX_ITEMS); goto done; } \
		tv[nt].r = (R); tv[nt].c = (C); touch_old(&tv[nt], sheet_cell(s, (R), (C))); nt++; } while (0)

	if (!strcmp(op, "set")) {
		if (n < 1) { df_seterr(err, "沒有要填的儲存格"); goto done; }
		for (int i = 0; i < n; i++) {
			int r0, c0, r1, c1;
			if (!refs[i] || !parse_range(refs[i], &r0, &c0, &r1, &c1)) { df_seterr(err, "儲存格位置「%.30s」的寫法不對（要像 B1 或 B1:B10）", refs[i] ? refs[i] : ""); goto done; }
			const char *v = vals[i] ? vals[i] : "";
			char *f0 = NULL;
			for (int r = r0; r <= r1; r++)
				for (int c = c0; c <= c1; c++) {
					TOUCH(r, c);
					Cell *cell = sheet_cell_grow(s, r, c);
					const char *use = v;
					char *shifted = NULL;
					if (*v == '=' && (r != r0 || c != c0)) {   /* 範圍填公式：相對參照跟著移動，跟拖曳填滿一樣 */
						char *sh = formula_shift(v + 1, r - r0, c - c0);
						shifted = malloc(strlen(sh) + 2);
						sprintf(shifted, "=%s", sh);
						free(sh);
						use = shifted;
					}
					int e = set_value(cell, use, err);
					free(shifted);
					if (e) { free(f0); goto done; }
				}
			free(f0);
		}
		what = "set";
	} else if (!strcmp(op, "append_row") || !strcmp(op, "insert_row")) {
		int app = !strcmp(op, "append_row"), row;
		if (app) row = mr + 1;
		else {
			if (!parse_at(at, &row)) { df_seterr(err, "沒有說要插在第幾列"); goto done; }
			if (row <= mr && has_formula(wb)) {
				df_seterr(err, "這份試算表有公式，插在中間會讓公式的參照位置跑掉，我不敢動；可以改成加在最後面（第 %d 列）", mr + 2);
				goto done;
			}
			if (row > mr + 1) row = mr + 1;
			if (row + 1 >= MAX_ROWS) { df_seterr(err, "列數太多了"); goto done; }
			sheet_insert_row(s, row);
		}
		if (row + 1 >= MAX_ROWS) { df_seterr(err, "列數太多了"); goto done; }
		if (app && n < 1) { df_seterr(err, "沒有要加的內容"); goto done; }
		for (int i = 0; i < n && i < MAX_COLS; i++) {
			TOUCH(row, i);
			if (set_value(sheet_cell_grow(s, row, i), vals[i] ? vals[i] : "", err)) goto done;
		}
		char rr[24];
		snprintf(rr, sizeof rr, "%d", row + 1);
		dfb_fmt(&out, "%s第 %s 列", app ? "在最後面新增" : "插入新的", rr);
		what = app ? "append" : "insert";
	} else if (!strcmp(op, "insert_col")) {
		int col;
		if (!parse_at(at, &col)) { df_seterr(err, "沒有說要插在第幾欄（可以說 C 或 3）"); goto done; }
		if (col <= mc && has_formula(wb)) {
			char l[16];
			col_to_letters(mc + 1, l, sizeof l);
			df_seterr(err, "這份試算表有公式，插在中間會讓公式的參照位置跑掉，我不敢動；可以改成加在最後面（%s 欄）", l);
			goto done;
		}
		if (col > mc + 1) col = mc + 1;
		if (mc + 2 >= MAX_COLS) { df_seterr(err, "欄數太多了"); goto done; }
		sheet_insert_col(s, col);
		for (int i = 0; i < n && i < MAX_ROWS; i++) {
			TOUCH(i, col);
			if (set_value(sheet_cell_grow(s, i, col), vals[i] ? vals[i] : "", err)) goto done;
		}
		char l[16];
		col_to_letters(col, l, sizeof l);
		dfb_fmt(&out, "插入新的 %s 欄", l);
		what = "insert";
	} else { df_seterr(err, "不認得的試算表編輯動作"); goto done; }

	workbook_recalc(wb);

	/* 描述：每一格改成什麼、公式算出多少；公式有問題就拒絕 */
	int shown = 0, errs = 0;
	if (!strcmp(what, "set")) dfb_fmt(&out, "工作表「%s」：\n", s->name);
	else dfb_str(&out, "（");
	int base = out.n;
	(void)base;
	for (int i = 0; i < nt; i++) {
		Cell *cell = sheet_cell(s, tv[i].r, tv[i].c);
		char ref[24], now[300], tmp[200];
		cell_ref_text(tv[i].r, tv[i].c, ref, sizeof ref);
		if (cell && cell->formula && cell->type == CELL_ERROR && cell->text && (!strcmp(cell->text, "#NAME?") || !strcmp(cell->text, "#ERROR!"))) {
			df_seterr(err, "%s 的公式「=%.80s」寫得不對（有不認得的函式或名稱，或語法有誤）", ref, cell->formula);
			goto done;
		}
		if (cell && cell->type == CELL_ERROR) errs++;
		if (cell) { cell_text(cell, now, sizeof now); } else snprintf(now, sizeof now, "（空）");
		if (shown < 12) {
			df_snip(tmp, sizeof tmp, tv[i].old, 30);
			if (!strcmp(what, "set")) dfb_fmt(&out, "  %s：%s → %s\n", ref, tmp[0] ? (tv[i].oldf[0] ? tv[i].oldf : tmp) : "（空）", now);
			else dfb_fmt(&out, "%s%s=%s", shown ? "，" : "", ref, now);
			shown++;
		}
	}
	if (!strcmp(what, "set")) { if (nt > shown) dfb_fmt(&out, "  …共 %d 格\n", nt); }
	else { dfb_str(&out, "）"); if (nt > shown) dfb_fmt(&out, "…共 %d 格", nt); }
	if (errs) dfb_fmt(&out, "\n注意：有 %d 格算出來是錯誤（例如除以零或參照到文字），請看一下結果。", errs);
	if (out.n && out.s[out.n - 1] == '\n') out.s[--out.n] = 0;

	if (!dry) {
		char *before = s_fulltext(wb);
		if (!s_store(wb, dst)) { free(before); df_seterr(err, "寫不出檔案（磁碟滿了或沒有權限）"); goto done; }
		Workbook *chk = is_xlsx(src) ? xlsx_read(dst) : ods_read(dst);
		char *after = NULL;
		if (chk) { workbook_recalc(chk); after = s_fulltext(chk); }
		int same = after && !strcmp(before, after);
		free(before); free(after);
		if (chk) workbook_free(chk);
		if (!same) { df_seterr(err, "改完重新讀入檢查時發現內容對不上，為了安全沒有儲存"); goto done; }
	}
	*desc = dfb_take(&out);
	out.s = NULL;
	rc = 0;
done:
	for (int i = 0; i < nt; i++) free(tv[i].old);
	free(tv);
	free(out.s);
	workbook_free(wb);
	return rc;
#undef TOUCH
}

/* ---- 建立 ---- */

static int cell_width_units(const char *s)
{
	int w = 0;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if ((*p & 0xc0) == 0x80) continue;
		w += *p >= 0x80 ? 2 : 1;
	}
	return w;
}

int ds_create(const char *dst, const char *sheet_name, int nrow, int ncol, const char *const *cells, int header, char **desc, char *err)
{
	if (nrow < 1 || ncol < 1 || nrow > MAX_ROWS || ncol > MAX_COLS || (long)nrow * ncol > 20000) { df_seterr(err, "表格大小不合理"); return -1; }
	Workbook *wb = workbook_new();
	Sheet *s = &wb->sheet[0];
	if (sheet_name && *sheet_name) {
		char nm[64];
		size_t o = df_u8len(sheet_name, 20);   /* 最多 20 個字（不切在中文字中間） */
		if (o > 60) o = 60;
		memcpy(nm, sheet_name, o);
		nm[o] = 0;
		for (char *p = nm; *p; p++) if (strchr("[]:*?/\\", *p) || (unsigned char)*p < 0x20) *p = ' ';
		if (o) snprintf(s->name, sizeof s->name, "%s", nm);
	}
	sheet_ensure(s, nrow - 1, ncol - 1);
	int *wd = calloc((size_t)ncol, sizeof(int));
	for (int r = 0; r < nrow; r++)
		for (int c = 0; c < ncol; c++) {
			const char *v = cells[r * ncol + c];
			if (!v) v = "";
			Cell *cell = sheet_cell_grow(s, r, c);
			if (set_value(cell, v, err)) { free(wd); workbook_free(wb); return -1; }
			int w = *v == '=' ? 10 : cell_width_units(v);
			if (w > wd[c]) wd[c] = w;
			if (header && r == 0) { cell->style.bold = 1; cell->style.bg = 0xdbeafe; cell->style.color = SCOLOR_AUTO; }
		}
	for (int c = 0; c < ncol; c++) {
		double w = wd[c] * 7.0 + 22;
		s->colw[c] = w < 64 ? 64 : w > 320 ? 320 : w;
	}
	free(wd);
	workbook_recalc(wb);
	int errs = 0;
	for (int i = 0; i < s->nrow * s->ncol; i++) {
		const Cell *c = &s->cell[i];
		if (c->formula && c->type == CELL_ERROR && c->text && (!strcmp(c->text, "#NAME?") || !strcmp(c->text, "#ERROR!"))) {
			int r = i / s->ncol, cc = i % s->ncol;
			char ref[24];
			cell_ref_text(r, cc, ref, sizeof ref);
			df_seterr(err, "%s 的公式「=%.80s」寫得不對（有不認得的函式或名稱，或語法有誤）", ref, c->formula);
			workbook_free(wb);
			return -1;
		}
		if (c->type == CELL_ERROR) errs++;
	}
	int rc = -1;
	char *before = s_fulltext(wb);
	if (!s_store(wb, dst)) df_seterr(err, "寫不出檔案（磁碟滿了或沒有權限）");
	else {
		Workbook *chk = is_xlsx(dst) ? xlsx_read(dst) : ods_read(dst);
		char *after = NULL;
		if (chk) { workbook_recalc(chk); after = s_fulltext(chk); }
		if (after && !strcmp(before, after)) {
			rc = 0;
			if (desc) { DfB o = { 0 }; dfb_fmt(&o, "工作表「%s」，%d 列 × %d 欄%s", s->name, nrow, ncol, errs ? "（有儲存格的公式算出錯誤）" : ""); *desc = dfb_take(&o); }
		} else df_seterr(err, "寫完重新讀入檢查時發現內容對不上，沒有儲存");
		free(after);
		if (chk) workbook_free(chk);
	}
	free(before);
	workbook_free(wb);
	return rc;
}
