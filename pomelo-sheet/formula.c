/* SPDX-License-Identifier: GPL-3.0-or-later */
/* formula.c — 見 formula.h。
 *
 * 做法：不先剖析成語法樹，直接遞迴下降邊剖析邊算（formula_eval 每次重算都重新剖析一次字串）；
 * 公式通常很短、工作表重算次數也不多，直接重剖析比維護一棵樹的生命週期簡單很多。
 */
#define _GNU_SOURCE
#include "formula.h"
#include "sheet.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>

void fvalue_free(FValue *v) { free(v->str); v->str = NULL; }

static FValue fnum(double n) { FValue v = { FV_NUM, n, NULL }; return v; }
static FValue fbool(double b) { FValue v = { FV_BOOL, b ? 1 : 0, NULL }; return v; }

/* ------------------------------------------------------------------ */
/* 詞法分析                                                              */
/* ------------------------------------------------------------------ */

typedef enum { TK_NUM, TK_STR, TK_IDENT, TK_PUNCT, TK_EOF } TokKind;
typedef struct { TokKind kind; double num; char *str; char punct[3]; } Token;

static int ident_char(unsigned char c) { return isalnum(c) || c == '_' || c == '.' || c >= 0x80; }

static int tokenize(const char *s, Token **out)
{
	int cap = 32, n = 0;
	Token *t = malloc((size_t)cap * sizeof(Token));
	while (*s) {
		if (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r' || *s == '$') { s++; continue; }
		if (n >= cap) { cap *= 2; t = realloc(t, (size_t)cap * sizeof(Token)); }
		if (isdigit((unsigned char)*s) || (*s == '.' && isdigit((unsigned char)s[1]))) {
			char *end;
			double v = strtod(s, &end);
			t[n].kind = TK_NUM; t[n].num = v; t[n].str = NULL; n++;
			s = end;
			continue;
		}
		if (*s == '"') {
			s++;
			size_t cap2 = 64, len = 0;
			char *buf = malloc(cap2);
			while (*s) {
				if (*s == '"' && s[1] == '"') { buf[len++] = '"'; s += 2; }
				else if (*s == '"') { s++; break; }
				else buf[len++] = *s++;
				if (len + 1 >= cap2) { cap2 *= 2; buf = realloc(buf, cap2); }
			}
			buf[len] = 0;
			t[n].kind = TK_STR; t[n].str = buf; t[n].num = 0; n++;
			continue;
		}
		if (*s == '\'') {   /* 單引號括起來的工作表名稱 */
			s++;
			size_t cap2 = 64, len = 0;
			char *buf = malloc(cap2);
			while (*s && *s != '\'') { buf[len++] = *s++; if (len + 1 >= cap2) { cap2 *= 2; buf = realloc(buf, cap2); } }
			if (*s == '\'') s++;
			buf[len] = 0;
			t[n].kind = TK_IDENT; t[n].str = buf; t[n].num = 0; n++;
			continue;
		}
		if (ident_char((unsigned char)*s) && !isdigit((unsigned char)*s)) {
			size_t cap2 = 64, len = 0;
			char *buf = malloc(cap2);
			while (ident_char((unsigned char)*s) || (*s == '$' && len > 0 && isdigit((unsigned char)s[1]))) {
				if (*s == '$') { s++; continue; }   /* A$1：列的絕對記號，位置不影響計算，這裡直接略過 */
				buf[len++] = *s++; if (len + 1 >= cap2) { cap2 *= 2; buf = realloc(buf, cap2); }
			}
			buf[len] = 0;
			t[n].kind = TK_IDENT; t[n].str = buf; t[n].num = 0; n++;
			continue;
		}
		t[n].kind = TK_PUNCT; t[n].str = NULL; t[n].num = 0;
		if ((*s == '<' && s[1] == '>') || (*s == '<' && s[1] == '=') || (*s == '>' && s[1] == '=')) {
			t[n].punct[0] = s[0]; t[n].punct[1] = s[1]; t[n].punct[2] = 0;
			s += 2;
		} else {
			t[n].punct[0] = *s; t[n].punct[1] = 0;
			s++;
		}
		n++;
	}
	if (n >= cap) { cap++; t = realloc(t, (size_t)cap * sizeof(Token)); }
	t[n].kind = TK_EOF; t[n].str = NULL; t[n].num = 0; t[n].punct[0] = 0;
	n++;
	*out = t;
	return n;
}

static void tokens_free(Token *t, int n) { for (int i = 0; i < n; i++) free(t[i].str); free(t); }

/* ------------------------------------------------------------------ */
/* 剖析與計算：內部用的值（比 FValue 多一種「範圍」） ---------------------- */
/* ------------------------------------------------------------------ */

typedef enum { VK_NUM, VK_STR, VK_BOOL, VK_ERR, VK_RANGE } VKind;
typedef struct {
	VKind kind;
	double num;
	char *str;
	int sheet, r1, c1, r2, c2;
} EVal;

static EVal enum_(double n) { EVal v = { VK_NUM, n, NULL, 0, 0, 0, 0, 0 }; return v; }
static EVal ebool(double b) { EVal v = { VK_BOOL, b ? 1 : 0, NULL, 0, 0, 0, 0, 0 }; return v; }
static EVal estr(const char *s) { EVal v = { VK_STR, 0, strdup(s ? s : ""), 0, 0, 0, 0, 0 }; return v; }
static EVal eerr(const char *code) { EVal v = { VK_ERR, 0, strdup(code), 0, 0, 0, 0, 0 }; return v; }
static void efree(EVal *v) { if (v->kind != VK_RANGE) free(v->str); v->str = NULL; }

typedef struct {
	const Token *tok; int ntok, pos;
	Workbook *wb; int cur_sheet;
} Parser;

static const Token *cur(Parser *p) { return &p->tok[p->pos]; }
static void adv(Parser *p) { if (p->pos < p->ntok - 1) p->pos++; }
static int is_punct(Parser *p, const char *s) { return cur(p)->kind == TK_PUNCT && !strcmp(cur(p)->punct, s); }

static EVal parse_expr(Parser *p);

/* ---- 值轉換 ---- */

static int esheet_find(Workbook *wb, const char *name)
{
	for (int i = 0; i < wb->nsheet; i++) if (!strcasecmp(wb->sheet[i].name, name)) return i;
	return -1;
}

static double eval_to_num(const EVal *v, int *is_err, char **errcode)
{
	switch (v->kind) {
	case VK_NUM: return v->num;
	case VK_BOOL: return v->num;
	case VK_STR: {
		char *end;
		double d = strtod(v->str, &end);
		if (*v->str && !*end) return d;
		if (!*v->str) return 0;
		*is_err = 1; *errcode = strdup("#VALUE!");
		return 0;
	}
	case VK_RANGE:
		return 0;   /* 不會被呼叫到：呼叫端（to_num）對 RANGE 會先轉成左上角那格再進來 */
	default:
		*is_err = 1; *errcode = strdup(v->str ? v->str : "#VALUE!");
		return 0;
	}
}

/* 把範圍收斂成純量：拿左上角那一格的值 */
static EVal range_to_scalar(Workbook *wb, const EVal *rng);

static double to_num(Workbook *wb, const EVal *vin, int *is_err, char **errcode)
{
	EVal tmp;
	const EVal *v = vin;
	if (vin->kind == VK_RANGE) { tmp = range_to_scalar(wb, vin); v = &tmp; }
	double r = eval_to_num(v, is_err, errcode);
	if (v == &tmp) efree(&tmp);
	return r;
}

static char *to_str(Workbook *wb, const EVal *vin)
{
	EVal tmp; const EVal *v = vin;
	if (vin->kind == VK_RANGE) { tmp = range_to_scalar(wb, vin); v = &tmp; }
	char buf[64];
	char *out;
	switch (v->kind) {
	case VK_NUM: if (v->num == (long long)v->num && fabs(v->num) < 1e15) snprintf(buf, sizeof buf, "%lld", (long long)v->num); else snprintf(buf, sizeof buf, "%.10g", v->num); out = strdup(buf); break;
	case VK_BOOL: out = strdup(v->num ? "TRUE" : "FALSE"); break;
	case VK_STR: out = strdup(v->str ? v->str : ""); break;
	default: out = strdup(v->str ? v->str : "#ERROR!"); break;
	}
	if (v == &tmp) efree(&tmp);
	return out;
}

static Cell *resolve_cell(Workbook *wb, int sheet, int row, int col)
{
	if (sheet < 0 || sheet >= wb->nsheet) return NULL;
	return sheet_cell(&wb->sheet[sheet], row, col);
}

static EVal cell_to_eval(Workbook *wb, int sheet, int row, int col)
{
	Cell *c = resolve_cell(wb, sheet, row, col);
	if (!c) return enum_(0);
	switch (c->type) {
	case CELL_NUMBER: return enum_(c->num);
	case CELL_BOOL: return ebool(c->num);
	case CELL_TEXT: return estr(c->text ? c->text : "");
	case CELL_ERROR: return eerr(c->text ? c->text : "#ERROR!");
	default: return enum_(0);
	}
}

static EVal range_to_scalar(Workbook *wb, const EVal *rng)
{
	return cell_to_eval(wb, rng->sheet, rng->r1, rng->c1);
}

/* ---- 參照（A1、A1:B10、工作表!A1） ---- */

static int looks_like_cellref(const char *s, int *row, int *col)
{
	int i = 0;
	while (isalpha((unsigned char)s[i]) && (unsigned char)s[i] < 0x80) i++;
	if (!i || i > 3) return 0;
	int j = i;
	while (isdigit((unsigned char)s[j])) j++;
	if (j == i || s[j]) return 0;   /* 後面一定要是數字到結尾，不能混別的字 */
	char letters[16];
	snprintf(letters, sizeof letters, "%.*s", i, s);
	for (char *q = letters; *q; q++) *q = (char)toupper((unsigned char)*q);
	*col = letters_to_col(letters, NULL);
	*row = atoi(s + i) - 1;
	return *row >= 0;
}

/* ---- 函式 ---- */

typedef struct { const char *name; EVal (*fn)(Workbook *wb, EVal *args, int nargs); } FuncDef;

static void range_foreach(Workbook *wb, const EVal *rng, void (*cb)(Workbook *wb, Cell *c, void *ctx), void *ctx)
{
	if (rng->sheet < 0 || rng->sheet >= wb->nsheet) return;
	Sheet *s = &wb->sheet[rng->sheet];
	int r1 = rng->r1 < rng->r2 ? rng->r1 : rng->r2, r2 = rng->r1 < rng->r2 ? rng->r2 : rng->r1;
	int c1 = rng->c1 < rng->c2 ? rng->c1 : rng->c2, c2 = rng->c1 < rng->c2 ? rng->c2 : rng->c1;
	for (int r = r1; r <= r2 && r < s->nrow; r++)
		for (int c = c1; c <= c2 && c < s->ncol; c++)
			cb(wb, sheet_cell(s, r, c), ctx);
}

struct agg_ctx { double sum; int count, counta; double mn, mx; int has_mn, has_mx; };

static void agg_cb(Workbook *wb, Cell *c, void *ctx0)
{
	(void)wb;
	struct agg_ctx *ctx = ctx0;
	if (!c || c->type == CELL_EMPTY) return;
	ctx->counta++;
	double v = 0; int isnum = 0;
	if (c->type == CELL_NUMBER || c->type == CELL_BOOL) { v = c->num; isnum = 1; }
	if (!isnum) return;
	ctx->sum += v; ctx->count++;
	if (!ctx->has_mn || v < ctx->mn) { ctx->mn = v; ctx->has_mn = 1; }
	if (!ctx->has_mx || v > ctx->mx) { ctx->mx = v; ctx->has_mx = 1; }
}

static struct agg_ctx aggregate(Workbook *wb, EVal *args, int nargs)
{
	struct agg_ctx ctx = { 0, 0, 0, 0, 0, 0, 0 };
	for (int i = 0; i < nargs; i++) {
		if (args[i].kind == VK_RANGE) { range_foreach(wb, &args[i], agg_cb, &ctx); continue; }
		if (args[i].kind == VK_NUM || args[i].kind == VK_BOOL) { ctx.sum += args[i].num; ctx.count++; ctx.counta++; if (!ctx.has_mn || args[i].num < ctx.mn) { ctx.mn = args[i].num; ctx.has_mn = 1; } if (!ctx.has_mx || args[i].num > ctx.mx) { ctx.mx = args[i].num; ctx.has_mx = 1; } }
		else if (args[i].kind == VK_STR) ctx.counta++;
	}
	return ctx;
}

static EVal f_sum(Workbook *wb, EVal *a, int n) { struct agg_ctx c = aggregate(wb, a, n); return enum_(c.sum); }
static EVal f_average(Workbook *wb, EVal *a, int n) { struct agg_ctx c = aggregate(wb, a, n); if (!c.count) return eerr("#DIV/0!"); return enum_(c.sum / c.count); }
static EVal f_count(Workbook *wb, EVal *a, int n) { struct agg_ctx c = aggregate(wb, a, n); return enum_(c.count); }
static EVal f_counta(Workbook *wb, EVal *a, int n) { struct agg_ctx c = aggregate(wb, a, n); return enum_(c.counta); }
static EVal f_min(Workbook *wb, EVal *a, int n) { struct agg_ctx c = aggregate(wb, a, n); return enum_(c.has_mn ? c.mn : 0); }
static EVal f_max(Workbook *wb, EVal *a, int n) { struct agg_ctx c = aggregate(wb, a, n); return enum_(c.has_mx ? c.mx : 0); }

static int eval_truthy(Workbook *wb, const EVal *v)
{
	if (v->kind == VK_RANGE) { EVal s = range_to_scalar(wb, v); int t = eval_truthy(wb, &s); efree(&s); return t; }
	if (v->kind == VK_NUM || v->kind == VK_BOOL) return v->num != 0;
	if (v->kind == VK_STR) return v->str && v->str[0] && strcasecmp(v->str, "FALSE");
	return 0;
}

static EVal f_if(Workbook *wb, EVal *a, int n)
{
	if (n < 2) return eerr("#VALUE!");
	int t = eval_truthy(wb, &a[0]);
	if (t) return a[1].kind == VK_RANGE ? range_to_scalar(wb, &a[1]) : (EVal){ a[1].kind, a[1].num, a[1].str ? strdup(a[1].str) : NULL, 0, 0, 0, 0, 0 };
	if (n >= 3) return a[2].kind == VK_RANGE ? range_to_scalar(wb, &a[2]) : (EVal){ a[2].kind, a[2].num, a[2].str ? strdup(a[2].str) : NULL, 0, 0, 0, 0, 0 };
	return ebool(0);
}

static EVal f_and(Workbook *wb, EVal *a, int n) { for (int i = 0; i < n; i++) if (!eval_truthy(wb, &a[i])) return ebool(0); return ebool(1); }
static EVal f_or(Workbook *wb, EVal *a, int n) { for (int i = 0; i < n; i++) if (eval_truthy(wb, &a[i])) return ebool(1); return ebool(0); }
static EVal f_not(Workbook *wb, EVal *a, int n) { if (n < 1) return eerr("#VALUE!"); return ebool(!eval_truthy(wb, &a[0])); }

static EVal f_round(Workbook *wb, EVal *a, int n)
{
	int err = 0; char *ec = NULL;
	double v = n > 0 ? to_num(wb, &a[0], &err, &ec) : 0;
	if (err) { EVal e = eerr(ec); free(ec); return e; }
	double digits = n > 1 ? to_num(wb, &a[1], &err, &ec) : 0;
	if (err) { free(ec); digits = 0; }
	double mul = pow(10, digits);
	return enum_(round(v * mul) / mul);
}
static EVal f_abs(Workbook *wb, EVal *a, int n) { if (n < 1) return eerr("#VALUE!"); int e = 0; char *ec = NULL; double v = to_num(wb, &a[0], &e, &ec); if (e) { EVal r = eerr(ec); free(ec); return r; } return enum_(fabs(v)); }
static EVal f_sqrt(Workbook *wb, EVal *a, int n) { if (n < 1) return eerr("#VALUE!"); int e = 0; char *ec = NULL; double v = to_num(wb, &a[0], &e, &ec); if (e) { EVal r = eerr(ec); free(ec); return r; } if (v < 0) return eerr("#NUM!"); return enum_(sqrt(v)); }
static EVal f_power(Workbook *wb, EVal *a, int n) { if (n < 2) return eerr("#VALUE!"); int e = 0; char *ec = NULL; double b = to_num(wb, &a[0], &e, &ec), p = to_num(wb, &a[1], &e, &ec); if (e) { free(ec); return eerr("#VALUE!"); } return enum_(pow(b, p)); }
static EVal f_mod(Workbook *wb, EVal *a, int n) { if (n < 2) return eerr("#VALUE!"); int e = 0; char *ec = NULL; double x = to_num(wb, &a[0], &e, &ec), y = to_num(wb, &a[1], &e, &ec); if (e) { free(ec); return eerr("#VALUE!"); } if (y == 0) return eerr("#DIV/0!"); return enum_(fmod(x, y)); }
static EVal f_int(Workbook *wb, EVal *a, int n) { if (n < 1) return eerr("#VALUE!"); int e = 0; char *ec = NULL; double v = to_num(wb, &a[0], &e, &ec); if (e) { EVal r = eerr(ec); free(ec); return r; } return enum_(floor(v)); }

static EVal f_concatenate(Workbook *wb, EVal *a, int n)
{
	size_t cap = 64, len = 0;
	char *out = malloc(cap);
	out[0] = 0;
	for (int i = 0; i < n; i++) {
		char *s = to_str(wb, &a[i]);
		size_t sl = strlen(s);
		if (len + sl + 1 > cap) { cap = (len + sl + 1) * 2; out = realloc(out, cap); }
		memcpy(out + len, s, sl + 1);
		len += sl;
		free(s);
	}
	EVal v = { VK_STR, 0, out, 0, 0, 0, 0, 0 };
	return v;
}

static EVal __attribute__((unused)) f_len(Workbook *wb, EVal *a, int n) { if (n < 1) return eerr("#VALUE!"); char *s = to_str(wb, &a[0]); double l = (double)strlen(s); free(s); return enum_(l); }
static EVal f_upper(Workbook *wb, EVal *a, int n) { if (n < 1) return eerr("#VALUE!"); char *s = to_str(wb, &a[0]); for (char *p = s; *p; p++) *p = (char)toupper((unsigned char)*p); EVal v = { VK_STR, 0, s, 0, 0, 0, 0, 0 }; return v; }
static EVal f_lower(Workbook *wb, EVal *a, int n) { if (n < 1) return eerr("#VALUE!"); char *s = to_str(wb, &a[0]); for (char *p = s; *p; p++) *p = (char)tolower((unsigned char)*p); EVal v = { VK_STR, 0, s, 0, 0, 0, 0, 0 }; return v; }
static EVal f_trim(Workbook *wb, EVal *a, int n)
{
	if (n < 1) return eerr("#VALUE!");
	char *s = to_str(wb, &a[0]);
	char *start = s; while (*start == ' ') start++;
	char *end = start + strlen(start); while (end > start && end[-1] == ' ') end--;
	char *out = malloc((size_t)(end - start) + 1);
	memcpy(out, start, (size_t)(end - start));
	out[end - start] = 0;
	free(s);
	EVal v = { VK_STR, 0, out, 0, 0, 0, 0, 0 };
	return v;
}

static EVal f_today(Workbook *wb, EVal *a, int n) { (void)wb; (void)a; (void)n; return enum_((double)(time(NULL) / 86400 + 25569)); }
static EVal f_now(Workbook *wb, EVal *a, int n) { (void)wb; (void)a; (void)n; return enum_((double)time(NULL) / 86400.0 + 25569); }
static EVal f_true(Workbook *wb, EVal *a, int n) { (void)wb; (void)a; (void)n; return ebool(1); }
static EVal f_false(Workbook *wb, EVal *a, int n) { (void)wb; (void)a; (void)n; return ebool(0); }

static EVal f_iferror(Workbook *wb, EVal *a, int n)
{
	if (n < 1) return eerr("#VALUE!");
	if (a[0].kind == VK_ERR) return n >= 2 ? (a[1].kind == VK_RANGE ? range_to_scalar(wb, &a[1]) : (EVal){ a[1].kind, a[1].num, a[1].str ? strdup(a[1].str) : NULL, 0, 0, 0, 0, 0 }) : enum_(0);
	return a[0].kind == VK_RANGE ? range_to_scalar(wb, &a[0]) : (EVal){ a[0].kind, a[0].num, a[0].str ? strdup(a[0].str) : NULL, 0, 0, 0, 0, 0 };
}

static EVal f_vlookup(Workbook *wb, EVal *a, int n)
{
	if (n < 3 || a[1].kind != VK_RANGE) return eerr("#VALUE!");
	int err = 0; char *ec = NULL;
	double colnum = to_num(wb, &a[2], &err, &ec);
	if (err) { free(ec); return eerr("#VALUE!"); }
	int col_index = (int)colnum - 1;
	Sheet *s = &wb->sheet[a[1].sheet];
	int r1 = a[1].r1 < a[1].r2 ? a[1].r1 : a[1].r2, r2 = a[1].r1 < a[1].r2 ? a[1].r2 : a[1].r1;
	int c1 = a[1].c1 < a[1].c2 ? a[1].c1 : a[1].c2;
	for (int r = r1; r <= r2 && r < s->nrow; r++) {
		Cell *key = sheet_cell(s, r, c1);
		int match = 0;
		if (key) {
			if (a[0].kind == VK_STR && key->type == CELL_TEXT) match = key->text && !strcasecmp(key->text, a[0].str);
			else if ((a[0].kind == VK_NUM || a[0].kind == VK_BOOL) && (key->type == CELL_NUMBER || key->type == CELL_BOOL)) match = key->num == a[0].num;
		}
		if (match) {
			Cell *res = sheet_cell(s, r, c1 + col_index);
			return res ? cell_to_eval(wb, a[1].sheet, r, c1 + col_index) : eerr("#REF!");
		}
	}
	return eerr("#N/A");
}

struct crit_ctx { Workbook *wb; char op[3]; double num; int is_num; char *str; double sum; int count; Sheet *sum_sheet; int sum_c1, sum_r_off, sum_c_off; int has_sum_range; };

static int match_criteria(Cell *c, struct crit_ctx *ctx)
{
	if (!c) return 0;
	if (ctx->is_num) {
		double v; int isnum = 0;
		if (c->type == CELL_NUMBER || c->type == CELL_BOOL) { v = c->num; isnum = 1; }
		else return 0;
		if (!isnum) return 0;
		if (!strcmp(ctx->op, "=")) return v == ctx->num;
		if (!strcmp(ctx->op, "<>")) return v != ctx->num;
		if (!strcmp(ctx->op, "<")) return v < ctx->num;
		if (!strcmp(ctx->op, ">")) return v > ctx->num;
		if (!strcmp(ctx->op, "<=")) return v <= ctx->num;
		if (!strcmp(ctx->op, ">=")) return v >= ctx->num;
		return 0;
	}
	char *txt = cell_display_text(c);
	int eq = !strcasecmp(txt, ctx->str);
	free(txt);
	if (!strcmp(ctx->op, "<>")) return !eq;
	return eq;
}

static void parse_criteria(const char *s, struct crit_ctx *ctx)
{
	strcpy(ctx->op, "=");
	const char *p = s;
	if (!strncmp(p, "<=", 2)) { strcpy(ctx->op, "<="); p += 2; }
	else if (!strncmp(p, ">=", 2)) { strcpy(ctx->op, ">="); p += 2; }
	else if (!strncmp(p, "<>", 2)) { strcpy(ctx->op, "<>"); p += 2; }
	else if (*p == '<') { strcpy(ctx->op, "<"); p++; }
	else if (*p == '>') { strcpy(ctx->op, ">"); p++; }
	else if (*p == '=') { strcpy(ctx->op, "="); p++; }
	char *end;
	double v = strtod(p, &end);
	if (*p && !*end) { ctx->is_num = 1; ctx->num = v; ctx->str = NULL; }
	else { ctx->is_num = 0; ctx->str = strdup(p); }
}

static EVal f_sumif_countif(Workbook *wb, EVal *a, int n, int is_sum)
{
	if (n < 2 || a[0].kind != VK_RANGE) return eerr("#VALUE!");
	char *crit = to_str(wb, &a[1]);
	struct crit_ctx ctx = { wb, "=", 0, 0, NULL, 0, 0, NULL, 0, 0, 0, 0 };
	parse_criteria(crit, &ctx);
	free(crit);
	Sheet *s = &wb->sheet[a[0].sheet];
	int r1 = a[0].r1 < a[0].r2 ? a[0].r1 : a[0].r2, r2 = a[0].r1 < a[0].r2 ? a[0].r2 : a[0].r1;
	int c1 = a[0].c1 < a[0].c2 ? a[0].c1 : a[0].c2, c2 = a[0].c1 < a[0].c2 ? a[0].c2 : a[0].c1;
	double sum = 0; int count = 0;
	int sr1 = r1, sc1 = c1, ssheet = a[0].sheet;
	if (is_sum && n >= 3 && a[2].kind == VK_RANGE) { ssheet = a[2].sheet; sr1 = a[2].r1 < a[2].r2 ? a[2].r1 : a[2].r2; sc1 = a[2].c1 < a[2].c2 ? a[2].c1 : a[2].c2; }
	for (int r = r1; r <= r2 && r < s->nrow; r++) {
		for (int c = c1; c <= c2 && c < s->ncol; c++) {
			Cell *cell = sheet_cell(s, r, c);
			if (!match_criteria(cell, &ctx)) continue;
			count++;
			if (is_sum) {
				Cell *sc = resolve_cell(wb, ssheet, sr1 + (r - r1), sc1 + (c - c1));
				if (sc && (sc->type == CELL_NUMBER || sc->type == CELL_BOOL)) sum += sc->num;
			}
		}
	}
	free(ctx.str);
	return is_sum ? enum_(sum) : enum_(count);
}
static EVal f_sumif(Workbook *wb, EVal *a, int n) { return f_sumif_countif(wb, a, n, 1); }
static EVal f_countif(Workbook *wb, EVal *a, int n) { return f_sumif_countif(wb, a, n, 0); }

#include "formula_funcs.inc"

static const FuncDef FUNCS[] = {
	{ "SUM", f_sum }, { "AVERAGE", f_average }, { "COUNT", f_count }, { "COUNTA", f_counta },
	{ "MIN", f_min }, { "MAX", f_max }, { "IF", f_if }, { "AND", f_and }, { "OR", f_or }, { "NOT", f_not },
	{ "ROUND", f_round }, { "ABS", f_abs }, { "SQRT", f_sqrt }, { "POWER", f_power }, { "MOD", f_mod }, { "INT", f_int },
	{ "CONCATENATE", f_concatenate }, { "LEN", f_len2 }, { "UPPER", f_upper }, { "LOWER", f_lower }, { "TRIM", f_trim },
	{ "TODAY", f_today }, { "NOW", f_now }, { "IFERROR", f_iferror }, { "VLOOKUP", f_vlookup },
	{ "SUMIF", f_sumif }, { "COUNTIF", f_countif },
	{ "TRUE", f_true }, { "FALSE", f_false },
	{ "PRODUCT", f_product }, { "SUMSQ", f_sumsq }, { "MEDIAN", f_median }, { "MODE", f_mode }, { "MODE.SNGL", f_mode },
	{ "STDEV", f_stdev }, { "STDEV.S", f_stdev }, { "STDEVP", f_stdevp }, { "STDEV.P", f_stdevp },
	{ "VAR", f_var }, { "VAR.S", f_var }, { "VARP", f_varp }, { "VAR.P", f_varp },
	{ "LARGE", f_large }, { "SMALL", f_small }, { "PERCENTILE", f_percentile }, { "QUARTILE", f_quartile }, { "RANK", f_rank },
	{ "SUMPRODUCT", f_sumproduct }, { "SIGN", f_sign }, { "EXP", f_exp }, { "LN", f_ln }, { "LOG", f_log }, { "LOG10", f_log10 },
	{ "SIN", f_sin }, { "COS", f_cos }, { "TAN", f_tan }, { "ASIN", f_asin }, { "ACOS", f_acos }, { "ATAN", f_atan },
	{ "DEGREES", f_degrees }, { "RADIANS", f_radians }, { "PI", f_pi }, { "FACT", f_fact }, { "GCD", f_gcd }, { "LCM", f_lcm },
	{ "RAND", f_rand }, { "RANDBETWEEN", f_randbetween }, { "ROUNDUP", f_roundup }, { "ROUNDDOWN", f_rounddown }, { "TRUNC", f_rounddown },
	{ "CEILING", f_ceiling }, { "FLOOR", f_floor }, { "QUOTIENT", f_quotient }, { "EVEN", f_even }, { "ODD", f_odd },
	{ "SUMIFS", f_sumifs }, { "COUNTIFS", f_countifs }, { "AVERAGEIF", f_averageif }, { "AVERAGEIFS", f_averageifs }, { "COUNTBLANK", f_countblank },
	{ "LEFT", f_left }, { "RIGHT", f_right }, { "MID", f_mid }, { "FIND", f_find }, { "SEARCH", f_search },
	{ "SUBSTITUTE", f_substitute }, { "REPLACE", f_replace }, { "REPT", f_rept }, { "PROPER", f_proper }, { "EXACT", f_exact },
	{ "VALUE", f_value }, { "TEXTJOIN", f_textjoin }, { "CONCAT", f_concat }, { "CHAR", f_char }, { "UNICHAR", f_char }, { "CODE", f_code }, { "UNICODE", f_code }, { "TEXT", f_text },
	{ "IFS", f_ifs }, { "SWITCH", f_switch }, { "CHOOSE", f_choose }, { "XOR", f_xor }, { "IFNA", f_ifna }, { "NA", f_na },
	{ "ISNUMBER", f_isnumber }, { "ISTEXT", f_istext }, { "ISERROR", f_iserror }, { "ISERR", f_iserror }, { "ISNA", f_isna }, { "ISBLANK", f_isblank },
	{ "ISEVEN", f_iseven }, { "ISODD", f_isodd },
	{ "ROW", f_row }, { "COLUMN", f_column }, { "ROWS", f_rows }, { "COLUMNS", f_columns }, { "INDEX", f_index }, { "MATCH", f_match },
	{ "HLOOKUP", f_hlookup }, { "XLOOKUP", f_xlookup },
	{ "DATE", f_date }, { "YEAR", f_year }, { "MONTH", f_month }, { "DAY", f_day }, { "WEEKDAY", f_weekday },
	{ "HOUR", f_hour }, { "MINUTE", f_minute }, { "SECOND", f_second }, { "DAYS", f_days }, { "EDATE", f_edate }, { "EOMONTH", f_eomonth },
	{ "DATEDIF", f_datedif }, { "NETWORKDAYS", f_networkdays },
};

/* ---- 剖析 ---- */

static EVal parse_primary(Parser *p)
{
	const Token *t = cur(p);
	if (t->kind == TK_NUM) { double v = t->num; adv(p); return enum_(v); }
	if (t->kind == TK_STR) { EVal v = estr(t->str); adv(p); return v; }
	if (is_punct(p, "(")) {
		adv(p);
		EVal v = parse_expr(p);
		if (is_punct(p, ")")) adv(p);
		return v;
	}
	if (is_punct(p, "-")) { adv(p); EVal v = parse_primary(p); int e = 0; char *ec = NULL; double n = to_num(p->wb, &v, &e, &ec); efree(&v); if (e) { EVal r = eerr(ec); free(ec); return r; } return enum_(-n); }
	if (t->kind == TK_IDENT) {
		char *name = strdup(t->str);
		adv(p);
		int sheet = p->cur_sheet;
		if (is_punct(p, "!")) {
			int si = esheet_find(p->wb, name);
			free(name);
			if (si < 0) return eerr("#REF!");
			sheet = si;
			adv(p);
			if (cur(p)->kind != TK_IDENT) return eerr("#NAME?");
			name = strdup(cur(p)->str);
			adv(p);
		}
		if (is_punct(p, "(")) {
			adv(p);
			EVal args[64]; int nargs = 0;
			if (!is_punct(p, ")")) {
				for (;;) {
					if (nargs < 64) args[nargs++] = parse_expr(p);
					else parse_expr(p);
					if (is_punct(p, ",")) { adv(p); continue; }
					break;
				}
			}
			if (is_punct(p, ")")) adv(p);
			EVal result = { VK_ERR, 0, NULL, 0, 0, 0, 0, 0 };
			int found_func = 0;
			for (size_t i = 0; i < sizeof FUNCS / sizeof FUNCS[0]; i++) {
				if (!strcasecmp(FUNCS[i].name, name)) { result = FUNCS[i].fn(p->wb, args, nargs); found_func = 1; break; }
			}
			if (!found_func) result = eerr("#NAME?");
			for (int i = 0; i < nargs; i++) efree(&args[i]);
			free(name);
			return result;
		}
		if (!strcasecmp(name, "TRUE")) { free(name); return ebool(1); }
		if (!strcasecmp(name, "FALSE")) { free(name); return ebool(0); }
		int row, col;
		if (looks_like_cellref(name, &row, &col)) {
			free(name);
			if (is_punct(p, ":")) {
				adv(p);
				if (cur(p)->kind == TK_IDENT) {
					int row2, col2;
					if (looks_like_cellref(cur(p)->str, &row2, &col2)) {
						adv(p);
						EVal v = { VK_RANGE, 0, NULL, sheet, row, col, row2, col2 };
						return v;
					}
				}
			}
			return cell_to_eval(p->wb, sheet, row, col);
		}
		free(name);
		return eerr("#NAME?");
	}
	adv(p);
	return eerr("#ERROR!");
}

static EVal parse_power(Parser *p)
{
	EVal base = parse_primary(p);
	if (is_punct(p, "^")) {
		adv(p);
		EVal exp = parse_power(p);
		int e = 0; char *ec = NULL;
		double b = to_num(p->wb, &base, &e, &ec), x = e ? 0 : to_num(p->wb, &exp, &e, &ec);
		efree(&base); efree(&exp);
		if (e) { EVal r = eerr(ec ? ec : "#VALUE!"); free(ec); return r; }
		return enum_(pow(b, x));
	}
	return base;
}

static EVal parse_muldiv(Parser *p)
{
	EVal l = parse_power(p);
	for (;;) {
		int mul = is_punct(p, "*"), div_ = is_punct(p, "/");
		if (!mul && !div_) return l;
		adv(p);
		EVal r = parse_power(p);
		int e = 0; char *ec = NULL;
		double a = to_num(p->wb, &l, &e, &ec), b = e ? 0 : to_num(p->wb, &r, &e, &ec);
		efree(&l); efree(&r);
		if (e) { free(ec); l = eerr("#VALUE!"); continue; }
		if (div_ && b == 0) { l = eerr("#DIV/0!"); continue; }
		l = enum_(mul ? a * b : a / b);
	}
}

static EVal parse_addsub(Parser *p)
{
	EVal l = parse_muldiv(p);
	for (;;) {
		int add = is_punct(p, "+"), sub = is_punct(p, "-");
		if (!add && !sub) return l;
		adv(p);
		EVal r = parse_muldiv(p);
		int e = 0; char *ec = NULL;
		double a = to_num(p->wb, &l, &e, &ec), b = e ? 0 : to_num(p->wb, &r, &e, &ec);
		efree(&l); efree(&r);
		if (e) { free(ec); l = eerr("#VALUE!"); continue; }
		l = enum_(add ? a + b : a - b);
	}
}

static EVal parse_concat(Parser *p)
{
	EVal l = parse_addsub(p);
	while (is_punct(p, "&")) {
		adv(p);
		EVal r = parse_addsub(p);
		char *as = to_str(p->wb, &l), *bs = to_str(p->wb, &r);
		efree(&l); efree(&r);
		size_t n = strlen(as) + strlen(bs) + 1;
		char *out = malloc(n);
		snprintf(out, n, "%s%s", as, bs);
		free(as); free(bs);
		EVal v = { VK_STR, 0, out, 0, 0, 0, 0, 0 };
		l = v;
	}
	return l;
}

static EVal parse_compare(Parser *p)
{
	EVal l = parse_concat(p);
	for (;;) {
		const char *op = NULL;
		if (is_punct(p, "=")) op = "=";
		else if (is_punct(p, "<>")) op = "<>";
		else if (is_punct(p, "<=")) op = "<=";
		else if (is_punct(p, ">=")) op = ">=";
		else if (is_punct(p, "<")) op = "<";
		else if (is_punct(p, ">")) op = ">";
		if (!op) return l;
		adv(p);
		EVal r = parse_concat(p);
		int result;
		if ((l.kind == VK_NUM || l.kind == VK_BOOL || l.kind == VK_RANGE) && (r.kind == VK_NUM || r.kind == VK_BOOL || r.kind == VK_RANGE)) {
			int e = 0; char *ec = NULL;
			double a = to_num(p->wb, &l, &e, &ec), b = to_num(p->wb, &r, &e, &ec);
			free(ec);
			result = !strcmp(op, "=") ? a == b : !strcmp(op, "<>") ? a != b : !strcmp(op, "<") ? a < b : !strcmp(op, ">") ? a > b : !strcmp(op, "<=") ? a <= b : a >= b;
		} else {
			char *as = to_str(p->wb, &l), *bs = to_str(p->wb, &r);
			int c = strcasecmp(as, bs);
			free(as); free(bs);
			result = !strcmp(op, "=") ? c == 0 : !strcmp(op, "<>") ? c != 0 : !strcmp(op, "<") ? c < 0 : !strcmp(op, ">") ? c > 0 : !strcmp(op, "<=") ? c <= 0 : c >= 0;
		}
		efree(&l); efree(&r);
		l = ebool(result);
	}
}

static EVal parse_expr(Parser *p) { return parse_compare(p); }

FValue formula_eval(Workbook *wb, int cur_sheet, const char *formula)
{
	Token *toks; int ntok = tokenize(formula, &toks);
	Parser p = { toks, ntok, 0, wb, cur_sheet };
	EVal v = parse_expr(&p);
	if (v.kind == VK_RANGE) { EVal s = range_to_scalar(wb, &v); v = s; }
	tokens_free(toks, ntok);
	FValue out;
	switch (v.kind) {
	case VK_NUM: out = fnum(v.num); break;
	case VK_BOOL: out = fbool(v.num); break;
	case VK_STR: out.type = FV_STR; out.num = 0; out.str = v.str; v.str = NULL; break;
	default: out.type = FV_ERR; out.num = 0; out.str = v.str ? v.str : strdup("#ERROR!"); v.str = NULL; break;
	}
	efree(&v);
	return out;
}

/* ------------------------------------------------------------------ */
/* 公式裡的相對參照搬移（填滿、排序、貼上用）                                   */
/* ------------------------------------------------------------------ */

/* 把公式（不含開頭 "="）裡沒有 $ 鎖住的列、欄加上 dr、dc。字串字面值、函式名稱不動；
 * 搬到工作表外（列或欄變成負的）的參照改成 #REF!。回傳新配置的字串。 */
char *formula_shift(const char *f, int dr, int dc)
{
	size_t cap = strlen(f) * 2 + 32, o = 0;
	char *out = malloc(cap);
	for (const char *p = f; *p;) {
		if (o + 32 > cap) { cap *= 2; out = realloc(out, cap); }
		if (*p == '"') {   /* 字串字面值 */
			out[o++] = *p++;
			while (*p) { if (o + 4 > cap) { cap *= 2; out = realloc(out, cap); } out[o++] = *p; if (*p == '"' && p[1] == '"') { out[o++] = '"'; p += 2; continue; } if (*p++ == '"') break; }
			continue;
		}
		if (*p == '\'') {   /* 單引號括起來的工作表名稱 */
			out[o++] = *p++;
			while (*p) { if (o + 4 > cap) { cap *= 2; out = realloc(out, cap); } out[o] = *p; o++; if (*p++ == '\'') break; }
			continue;
		}
		int prev_ident = o > 0 && (ident_char((unsigned char)out[o - 1]) );
		if (!prev_ident && (isalpha((unsigned char)*p) || *p == '$')) {
			const char *q = p;
			int abs_c = 0, abs_r = 0;
			if (*q == '$') { abs_c = 1; q++; }
			const char *ls = q;
			while (isalpha((unsigned char)*q) && (unsigned char)*q < 0x80) q++;
			int nl = (int)(q - ls);
			if (nl >= 1 && nl <= 3) {
				const char *q2 = q;
				if (*q2 == '$') { abs_r = 1; q2++; }
				const char *ds = q2;
				while (isdigit((unsigned char)*q2)) q2++;
				if (q2 > ds && !ident_char((unsigned char)*q2) && *q2 != '(' && *q2 != '!') {
					char letters[8];
					snprintf(letters, sizeof letters, "%.*s", nl, ls);
					for (char *z = letters; *z; z++) *z = (char)toupper((unsigned char)*z);
					int col = letters_to_col(letters, NULL), row = atoi(ds) - 1;
					if (!abs_c) col += dc;
					if (!abs_r) row += dr;
					if (col < 0 || row < 0) o += (size_t)snprintf(out + o, 16, "#REF!");
					else {
						char cl[16]; col_to_letters(col, cl, sizeof cl);
						o += (size_t)snprintf(out + o, 40, "%s%s%s%d", abs_c ? "$" : "", cl, abs_r ? "$" : "", row + 1);
					}
					p = q2;
					continue;
				}
			}
		}
		out[o++] = *p++;
	}
	out[o] = 0;
	return out;
}
