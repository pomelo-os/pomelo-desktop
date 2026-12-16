/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-content.c — 改頁面的內容串流：列出運算子（含位置）、刪掉某幾段、從 show-text 運算子刪掉某幾個字
 *
 * 改的時候沒動到的部分原樣複製（數字的寫法、行內影像都不會變）。
 * 刪字：Tj／TJ／'／" 改寫成 TJ，刪掉的字換成一樣寬的數字，後面的字留在原位，
 * 整個運算子的字都刪了也照樣留著（文字矩陣要照樣往前走，同一個 BT 後面的字才不會跑掉）。
 */
#define _GNU_SOURCE
#include "pdf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXARG 16

int pdf_content_ops(Pdf *p, const unsigned char *d, size_t n, PdfArena *ar, PdfOp **out)
{
	*out = NULL;
	PdfLex lx = { d, d + n, d, p, ar, -1, 0 };
	PObj *args[MAXARG];
	int na = 0, cnt = 0, cap = 0;
	size_t start = 0;
	PdfOp *v = NULL;
	for (;;) {
		if (!na) { pdf_skip_ws(&lx); start = (size_t)(lx.p - lx.start); }
		PObj *o = pdf_parse_obj(&lx, 1);
		if (o->t == PO_EOF) break;
		if (o->t == PO_ERR) { na = 0; continue; }
		if (o->t != PO_OP) {
			if (na == MAXARG) { memmove(args, args + 1, (MAXARG - 1) * sizeof *args); na--; }
			args[na++] = o;
			continue;
		}
		if (!strcmp(o->u.s.s, "BI")) {
			PObj *dict;
			const unsigned char *data;
			size_t len;
			pdf_inline_image(p, &lx, &dict, &data, &len);
		}
		if (cnt == cap) {
			cap = cap ? cap * 2 : 256;
			PdfOp *nv = realloc(v, (size_t)cap * sizeof *nv);
			if (!nv) break;
			v = nv;
		}
		PdfOp *op = &v[cnt++];
		memset(op, 0, sizeof *op);
		op->start = start;
		op->end = (size_t)(lx.p - lx.start);
		snprintf(op->op, sizeof op->op, "%s", o->u.s.s);
		op->narg = na;
		op->arg = pa_alloc(ar, (size_t)(na + 1) * sizeof *op->arg);
		if (op->arg) memcpy(op->arg, args, (size_t)na * sizeof *args);
		else op->narg = 0;
		na = 0;
	}
	*out = v;
	return cnt;
}

/* BDC／BMC 配對的 EMC；BT 配對的 ET。回傳索引，找不到 -1 */
int pdf_content_match(const PdfOp *ops, int n, int i)
{
	if (i < 0 || i >= n) return -1;
	if (!strcmp(ops[i].op, "BT")) {
		for (int k = i + 1; k < n; k++) if (!strcmp(ops[k].op, "ET")) return k;
		return -1;
	}
	int depth = 0;
	for (int k = i; k < n; k++) {
		if (!strcmp(ops[k].op, "BDC") || !strcmp(ops[k].op, "BMC")) depth++;
		else if (!strcmp(ops[k].op, "EMC") && --depth == 0) return k;
	}
	return -1;
}

static int by_start(const void *a, const void *b)
{
	const PdfRange *x = a, *y = b;
	return x->start < y->start ? -1 : x->start > y->start;
}

static int by_glyph(const void *a, const void *b)
{
	const PdfGlyphDel *x = a, *y = b;
	if (x->sop != y->sop) return x->sop - y->sop;
	if (x->elem != y->elem) return x->elem - y->elem;
	return x->coff - y->coff;
}

static void put_hexstr(PdfBuf *b, const unsigned char *s, int n)
{
	static const char hx[] = "0123456789abcdef";
	pb_put(b, "<", 1);
	for (int i = 0; i < n; i++) { char t[2] = { hx[s[i] >> 4], hx[s[i] & 15] }; pb_put(b, t, 2); }
	pb_put(b, ">", 1);
}

/* 一個字串元素：刪掉 [from, to) 之間 elem 的字，換成數字 */
static void rewrite_string(PdfBuf *b, PObj *str, int elem, const PdfGlyphDel *g, int ng)
{
	const unsigned char *s = (const unsigned char *)str->u.s.s;
	int n = str->u.s.n, pos = 0;
	for (int k = 0; k < ng; k++) {
		if (g[k].elem != elem || g[k].coff < pos || g[k].coff + g[k].clen > n) continue;
		if (g[k].coff > pos) { put_hexstr(b, s + pos, g[k].coff - pos); pb_put(b, " ", 1); }
		pb_num(b, -g[k].tadv);
		pb_put(b, " ", 1);
		pos = g[k].coff + g[k].clen;
	}
	if (pos < n) { put_hexstr(b, s + pos, n - pos); pb_put(b, " ", 1); }
}

/* show-text 運算子改寫成 TJ（刪掉 g 裡的字） */
static void rewrite_show(PdfBuf *b, const PdfOp *op, const PdfGlyphDel *g, int ng)
{
	PObj *last = op->narg ? op->arg[op->narg - 1] : &pdf_null;
	if (!strcmp(op->op, "\"") && op->narg >= 3) {
		pdf_write_obj(b, op->arg[op->narg - 3]);
		pb_puts(b, " Tw ");
		pdf_write_obj(b, op->arg[op->narg - 2]);
		pb_puts(b, " Tc ");
	}
	if (!strcmp(op->op, "'") || !strcmp(op->op, "\"")) pb_puts(b, "T* ");
	pb_put(b, "[", 1);
	if (last->t == PO_STR) rewrite_string(b, last, 0, g, ng);
	else if (last->t == PO_ARRAY) {
		for (int i = 0; i < last->u.a.n; i++) {
			PObj *e = last->u.a.v[i];
			if (e->t == PO_STR) rewrite_string(b, e, i, g, ng);
			else if (e->t == PO_INT || e->t == PO_REAL) { pdf_write_obj(b, e); pb_put(b, " ", 1); }
		}
	}
	pb_puts(b, "] TJ");
}

unsigned char *pdf_content_rewrite(Pdf *p, const unsigned char *d, size_t n, const PdfRange *rm0, int nrm, const PdfGlyphDel *gd0, int ngd,
                                   const PdfInsert *ins, int nins, size_t *outn)
{
	PdfArena ar = { 0 };
	PdfOp *ops;
	int nops = pdf_content_ops(p, d, n, &ar, &ops);
	PdfRange *rm = malloc(((size_t)nrm + 1) * sizeof *rm);
	PdfGlyphDel *gd = malloc(((size_t)ngd + 1) * sizeof *gd);
	if (!rm || !gd) { free(rm); free(gd); free(ops); pa_free(&ar); return NULL; }
	if (nrm) memcpy(rm, rm0, (size_t)nrm * sizeof *rm);
	if (ngd) memcpy(gd, gd0, (size_t)ngd * sizeof *gd);
	qsort(rm, (size_t)nrm, sizeof *rm, by_start);
	qsort(gd, (size_t)ngd, sizeof *gd, by_glyph);
	PdfBuf b = { 0 };
	size_t pos = 0;
	int ri = 0, gi = 0;
	for (int i = 0; i < nops; i++) {
		PdfOp *op = &ops[i];
		if (op->start < pos) continue;   /* 在刪掉的範圍裡 */
		/* 刪掉的範圍從這裡開始 */
		while (ri < nrm && rm[ri].end <= op->start) ri++;
		if (ri < nrm && rm[ri].start <= op->start) {
			pb_put(&b, d + pos, op->start - pos);
			pos = rm[ri].end;
			pb_put(&b, "\n", 1);
			continue;
		}
		while (gi < ngd && gd[gi].sop < (int)op->start) gi++;
		if (gi < ngd && gd[gi].sop == (int)op->start) {
			int gj = gi;
			while (gj < ngd && gd[gj].sop == (int)op->start) gj++;
			pb_put(&b, d + pos, op->start - pos);
			rewrite_show(&b, op, gd + gi, gj - gi);
			pos = op->end;
			gi = gj;
		}
		/* 這個運算子後面要插入的東西 */
		for (int k = 0; k < nins; k++) {
			if (ins[k].at != op->end) continue;
			if (pos < op->end) { pb_put(&b, d + pos, op->end - pos); pos = op->end; }
			pb_put(&b, "\n", 1);
			pb_put(&b, ins[k].data, ins[k].len);
			pb_put(&b, "\n", 1);
		}
	}
	if (pos < n) pb_put(&b, d + pos, n - pos);
	free(ops);
	free(rm);
	free(gd);
	pa_free(&ar);
	if (b.err) { pb_free(&b); return NULL; }
	*outn = b.n;
	if (!b.b) { b.b = malloc(1); if (b.b) b.b[0] = 0; }
	return b.b;
}
