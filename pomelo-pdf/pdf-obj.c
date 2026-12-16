/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-obj.c — PDF 物件層：記憶體池、詞法／語法分析、交叉參照表（含壞檔修復）、物件串流、
 * 解壓縮（Flate、LZW、ASCIIHex、ASCII85、RunLength、predictor）、加密（R2～R6）、頁面樹、文字字串 */
#define _GNU_SOURCE
#include "pdf.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#define MAXDEPTH 64
#define MAXDECODE ((size_t)1 << 30)   /* 解壓縮最多 1 GB（擋住壓縮炸彈） */

PObj pdf_null = { .t = PO_NULL };

/* ------------------------------------------------------------------ */
/* 記憶體池                                                            */
/* ------------------------------------------------------------------ */

struct PdfBlock { PdfBlock *next; size_t cap, used, pad; unsigned char data[]; };

void *pa_alloc(PdfArena *a, size_t n)
{
	n = (n + 15) & ~(size_t)15;
	PdfBlock *b = a->head;
	if (!b || b->used + n > b->cap) {
		size_t cap = n > 32768 ? n : 65536 - sizeof *b;
		PdfBlock *nb = malloc(sizeof *nb + cap);
		if (!nb) return NULL;
		nb->cap = cap;
		nb->used = 0;
		if (b && n > 32768) { nb->next = b->next; b->next = nb; }   /* 大塊另外掛著，目前這塊繼續用 */
		else { nb->next = b; a->head = nb; }
		b = nb;
	}
	void *r = b->data + b->used;
	b->used += n;
	a->used += n;
	memset(r, 0, n);
	return r;
}

char *pa_strndup(PdfArena *a, const char *s, size_t n)
{
	char *r = pa_alloc(a, n + 1);
	if (r) { memcpy(r, s, n); r[n] = 0; }
	return r;
}

void pa_free(PdfArena *a)
{
	for (PdfBlock *b = a->head, *nx; b; b = nx) { nx = b->next; free(b); }
	a->head = NULL;
	a->used = 0;
}

/* ------------------------------------------------------------------ */
/* 物件                                                                */
/* ------------------------------------------------------------------ */

PObj *pdf_new(PdfArena *ar, int type)
{
	PObj *o = pa_alloc(ar, sizeof *o);
	if (!o) return &pdf_null;
	o->t = (unsigned char)type;
	return o;
}

PObj *pdf_new_num(PdfArena *ar, double v)
{
	PObj *o;
	if (v == (long long)v && v > -1e15 && v < 1e15) { o = pdf_new(ar, PO_INT); o->u.i = (long long)v; }
	else { o = pdf_new(ar, PO_REAL); o->u.r = v; }
	return o;
}

PObj *pdf_new_name(PdfArena *ar, const char *n)
{
	PObj *o = pdf_new(ar, PO_NAME);
	o->u.s.n = (int)strlen(n);
	o->u.s.s = pa_strndup(ar, n, (size_t)o->u.s.n);
	return o;
}

void pdf_array_push(PdfArena *ar, PObj *a, PObj *v)
{
	if (a->t != PO_ARRAY) return;
	if (a->u.a.n == a->u.a.cap) {
		int cap = a->u.a.cap ? a->u.a.cap * 2 : 8;
		PObj **nv = pa_alloc(ar, (size_t)cap * sizeof *nv);
		if (!nv) return;
		if (a->u.a.n) memcpy(nv, a->u.a.v, (size_t)a->u.a.n * sizeof *nv);
		a->u.a.v = nv;
		a->u.a.cap = cap;
	}
	a->u.a.v[a->u.a.n++] = v;
}

void pdf_dict_put(PdfArena *ar, PObj *d, const char *k, PObj *v)
{
	if (d->t != PO_DICT) return;
	for (int i = 0; i < d->u.d.n; i++)
		if (!strcmp(d->u.d.kv[i].k, k)) { d->u.d.kv[i].v = v; return; }
	if (d->u.d.n == d->u.d.cap) {
		int cap = d->u.d.cap ? d->u.d.cap * 2 : 8;
		PKV *nk = pa_alloc(ar, (size_t)cap * sizeof *nk);
		if (!nk) return;
		if (d->u.d.n) memcpy(nk, d->u.d.kv, (size_t)d->u.d.n * sizeof *nk);
		d->u.d.kv = nk;
		d->u.d.cap = cap;
	}
	d->u.d.kv[d->u.d.n].k = k;
	d->u.d.kv[d->u.d.n++].v = v;
}

PObj *pdf_dict_of(PObj *o)
{
	if (!o) return NULL;
	if (o->t == PO_DICT) return o;
	if (o->t == PO_STREAM) return o->u.stm.dict;
	return NULL;
}

PObj *pdf_dict_raw(PObj *d, const char *key)
{
	d = pdf_dict_of(d);
	if (!d) return &pdf_null;
	for (int i = 0; i < d->u.d.n; i++)
		if (!strcmp(d->u.d.kv[i].k, key)) return d->u.d.kv[i].v;
	return &pdf_null;
}

PObj *pdf_get(Pdf *p, PObj *d, const char *key) { return pdf_resolve(p, pdf_dict_raw(d, key)); }

PObj *pdf_get2(Pdf *p, PObj *d, const char *key, const char *alt)
{
	PObj *o = pdf_get(p, d, key);
	return o->t == PO_NULL && alt ? pdf_get(p, d, alt) : o;
}

int pdf_len(PObj *a) { return a && a->t == PO_ARRAY ? a->u.a.n : 0; }

PObj *pdf_at(Pdf *p, PObj *a, int i)
{
	if (!a || a->t != PO_ARRAY || i < 0 || i >= a->u.a.n) return &pdf_null;
	return pdf_resolve(p, a->u.a.v[i]);
}

double pdf_num(PObj *o, double def)
{
	if (!o) return def;
	if (o->t == PO_INT) return (double)o->u.i;
	if (o->t == PO_REAL) return o->u.r;
	return def;
}

long long pdf_int(PObj *o, long long def)
{
	if (!o) return def;
	if (o->t == PO_INT) return o->u.i;
	if (o->t == PO_REAL) return (long long)o->u.r;
	return def;
}

const char *pdf_name(PObj *o) { return o && o->t == PO_NAME ? o->u.s.s : NULL; }
int pdf_is_name(PObj *o, const char *n) { return o && o->t == PO_NAME && !strcmp(o->u.s.s, n); }
int pdf_bool(PObj *o, int def) { return o && o->t == PO_BOOL ? o->u.b : def; }

int pdf_rect(Pdf *p, PObj *o, double r[4])
{
	o = pdf_resolve(p, o);
	if (pdf_len(o) < 4) return 0;
	double v[4];
	for (int i = 0; i < 4; i++) {
		PObj *e = pdf_at(p, o, i);
		if (e->t != PO_INT && e->t != PO_REAL) return 0;
		v[i] = pdf_num(e, 0);
	}
	r[0] = v[0] < v[2] ? v[0] : v[2];
	r[2] = v[0] < v[2] ? v[2] : v[0];
	r[1] = v[1] < v[3] ? v[1] : v[3];
	r[3] = v[1] < v[3] ? v[3] : v[1];
	return 1;
}

int pdf_matrix(Pdf *p, PObj *o, double m[6])
{
	o = pdf_resolve(p, o);
	if (pdf_len(o) < 6) return 0;
	for (int i = 0; i < 6; i++) m[i] = pdf_num(pdf_at(p, o, i), i == 0 || i == 3 ? 1 : 0);
	return 1;
}

/* ------------------------------------------------------------------ */
/* 詞法與語法分析                                                       */
/* ------------------------------------------------------------------ */

static int is_ws(int c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == '\f' || c == 0; }
static int is_delim(int c) { return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{' || c == '}' || c == '/' || c == '%'; }
static int is_reg(int c) { return !is_ws(c) && !is_delim(c); }
static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

void pdf_skip_ws(PdfLex *lx)
{
	while (lx->p < lx->end) {
		if (is_ws(*lx->p)) lx->p++;
		else if (*lx->p == '%') { while (lx->p < lx->end && *lx->p != '\n' && *lx->p != '\r') lx->p++; }
		else break;
	}
}

static PObj *parse_number(PdfLex *lx)
{
	const unsigned char *s = lx->p;
	int neg = 0, real = 0, digits = 0;
	while (s < lx->end && (*s == '+' || *s == '-')) { if (*s == '-') neg = !neg; s++; }
	double v = 0, frac = 0.1;
	long long iv = 0;
	int big = 0;
	while (s < lx->end && (isdigit(*s) || *s == '.')) {
		if (*s == '.') { if (real) break; real = 1; s++; continue; }
		int d = *s - '0';
		if (real) { v += d * frac; frac /= 10; }
		else {
			v = v * 10 + d;
			if (iv > 100000000000000LL) big = 1; else iv = iv * 10 + d;
		}
		digits++;
		s++;
	}
	/* 1.5e3 這種寫法不是 PDF 的，但有些產生器會寫：照讀 */
	while (s < lx->end && is_reg(*s) && *s != '-' && *s != '+') s++;
	lx->p = s;
	PObj *o;
	if (real || big) { o = pdf_new(lx->ar, PO_REAL); o->u.r = neg ? -v : v; }
	else { o = pdf_new(lx->ar, PO_INT); o->u.i = neg ? -iv : iv; }
	(void)digits;
	return o;
}

static PObj *parse_name(PdfLex *lx)
{
	lx->p++;   /* / */
	const unsigned char *s = lx->p;
	char buf[256];
	int n = 0;
	while (s < lx->end && is_reg(*s)) {
		int c = *s++;
		if (c == '#' && s + 1 < lx->end && hexv(s[0]) >= 0 && hexv(s[1]) >= 0) { c = hexv(s[0]) * 16 + hexv(s[1]); s += 2; }
		if (n < (int)sizeof buf - 1) buf[n++] = (char)c;
	}
	lx->p = s;
	PObj *o = pdf_new(lx->ar, PO_NAME);
	o->u.s.s = pa_strndup(lx->ar, buf, (size_t)n);
	o->u.s.n = n;
	return o;
}

/* 字串：先用暫存區長大，最後複製到記憶體池 */
typedef struct { unsigned char *s; size_t n, cap; } SBuf;
static void sb_put(SBuf *b, int c)
{
	if (b->n == b->cap) {
		size_t cap = b->cap ? b->cap * 2 : 64;
		unsigned char *ns = realloc(b->s, cap);
		if (!ns) return;
		b->s = ns;
		b->cap = cap;
	}
	b->s[b->n++] = (unsigned char)c;
}

static PObj *make_str(PdfLex *lx, SBuf *b)
{
	PObj *o = pdf_new(lx->ar, PO_STR);
	o->u.s.s = pa_strndup(lx->ar, b->s ? (char *)b->s : "", b->n);
	o->u.s.n = (int)b->n;
	free(b->s);
	return o;
}

static PObj *parse_string(PdfLex *lx)
{
	SBuf b = { 0 };
	int depth = 1;
	lx->p++;
	while (lx->p < lx->end) {
		int c = *lx->p++;
		if (c == '(') depth++;
		else if (c == ')') { if (--depth == 0) break; }
		else if (c == '\r') { if (lx->p < lx->end && *lx->p == '\n') lx->p++; c = '\n'; }
		else if (c == '\\') {
			if (lx->p >= lx->end) break;
			c = *lx->p++;
			switch (c) {
			case 'n': c = '\n'; break;
			case 'r': c = '\r'; break;
			case 't': c = '\t'; break;
			case 'b': c = '\b'; break;
			case 'f': c = '\f'; break;
			case '\r': if (lx->p < lx->end && *lx->p == '\n') lx->p++; continue;   /* 接到下一行 */
			case '\n': continue;
			default:
				if (c >= '0' && c <= '7') {
					int v = c - '0';
					for (int k = 0; k < 2 && lx->p < lx->end && *lx->p >= '0' && *lx->p <= '7'; k++) v = v * 8 + (*lx->p++ - '0');
					c = v & 255;
				}
				break;
			}
		}
		sb_put(&b, c);
	}
	return make_str(lx, &b);
}

static PObj *parse_hex(PdfLex *lx)
{
	SBuf b = { 0 };
	int hi = -1;
	lx->p++;
	while (lx->p < lx->end) {
		int c = *lx->p++;
		if (c == '>') break;
		int v = hexv(c);
		if (v < 0) continue;
		if (hi < 0) hi = v;
		else { sb_put(&b, hi * 16 + v); hi = -1; }
	}
	if (hi >= 0) sb_put(&b, hi * 16);
	return make_str(lx, &b);
}

/* 看下一個是不是「整數 整數 R」：是的話變成參照 */
static int try_ref(PdfLex *lx, long long num, PObj **out)
{
	const unsigned char *save = lx->p;
	pdf_skip_ws(lx);
	const unsigned char *s = lx->p;
	if (s >= lx->end || !isdigit(*s)) { lx->p = save; return 0; }
	long long gen = 0;
	while (s < lx->end && isdigit(*s)) { gen = gen * 10 + (*s - '0'); if (gen > 65535) break; s++; }
	if (s >= lx->end || !is_ws(*s)) { lx->p = save; return 0; }
	lx->p = s;
	pdf_skip_ws(lx);
	if (lx->p < lx->end && *lx->p == 'R' && (lx->p + 1 >= lx->end || !is_reg(lx->p[1]))) {
		lx->p++;
		PObj *o = pdf_new(lx->ar, PO_REF);
		o->u.ref.num = (int)num;
		o->u.ref.gen = (int)gen;
		*out = o;
		return 1;
	}
	lx->p = save;
	return 0;
}

PObj *pdf_parse_obj(PdfLex *lx, int depth)
{
	pdf_skip_ws(lx);
	if (lx->p >= lx->end) { PObj *o = pdf_new(lx->ar, PO_EOF); return o; }
	if (depth > MAXDEPTH) { lx->p = lx->end; return pdf_new(lx->ar, PO_ERR); }
	int c = *lx->p;
	if (c == '/') return parse_name(lx);
	if (c == '(') return parse_string(lx);
	if (c == '<') {
		if (lx->p + 1 < lx->end && lx->p[1] == '<') {
			lx->p += 2;
			PObj *d = pdf_new(lx->ar, PO_DICT);
			for (;;) {
				pdf_skip_ws(lx);
				if (lx->p >= lx->end) break;
				if (*lx->p == '>') { lx->p++; if (lx->p < lx->end && *lx->p == '>') lx->p++; break; }
				PObj *k = pdf_parse_obj(lx, depth + 1);
				if (k->t == PO_EOF || k->t == PO_ERR) break;
				if (k->t != PO_NAME) {
					/* 壞掉的字典：遇到 endobj／stream 這類關鍵字就停 */
					if (k->t == PO_OP && (!strcmp(k->u.s.s, "endobj") || !strcmp(k->u.s.s, "stream") || !strcmp(k->u.s.s, "obj"))) {
						lx->p -= k->u.s.n;
						break;
					}
					continue;
				}
				PObj *v = pdf_parse_obj(lx, depth + 1);
				if (v->t == PO_EOF || v->t == PO_ERR) break;
				if (v->t == PO_OP) {   /* 值不見了（<< /A /B >> 這種）：當成 null，關鍵字往回放 */
					if (!strcmp(v->u.s.s, "endobj") || !strcmp(v->u.s.s, "stream")) { lx->p -= v->u.s.n; break; }
					continue;
				}
				pdf_dict_put(lx->ar, d, k->u.s.s, v);
			}
			return d;
		}
		return parse_hex(lx);
	}
	if (c == '[') {
		lx->p++;
		PObj *a = pdf_new(lx->ar, PO_ARRAY);
		for (;;) {
			pdf_skip_ws(lx);
			if (lx->p >= lx->end) break;
			if (*lx->p == ']') { lx->p++; break; }
			PObj *v = pdf_parse_obj(lx, depth + 1);
			if (v->t == PO_EOF || v->t == PO_ERR) break;
			if (v->t == PO_OP && (!strcmp(v->u.s.s, "endobj") || !strcmp(v->u.s.s, "obj"))) { lx->p -= v->u.s.n; break; }
			pdf_array_push(lx->ar, a, v);
		}
		return a;
	}
	if (c == ']' || c == '>' || c == ')' || c == '}' || c == '{') {
		lx->p++;
		PObj *o = pdf_new(lx->ar, PO_OP);
		char t[2] = { (char)c, 0 };
		o->u.s.s = pa_strndup(lx->ar, t, 1);
		o->u.s.n = 1;
		return o;
	}
	if (isdigit(c) || c == '+' || c == '-' || c == '.') {
		PObj *n = parse_number(lx);
		PObj *r;
		if (n->t == PO_INT && n->u.i >= 0 && n->u.i < 100000000 && depth > 0 && lx->num >= 0 && try_ref(lx, n->u.i, &r)) return r;
		return n;
	}
	/* 關鍵字／運算子 */
	const unsigned char *s = lx->p;
	while (lx->p < lx->end && is_reg(*lx->p)) lx->p++;
	int n = (int)(lx->p - s);
	if (n == 0) { lx->p++; return pdf_new(lx->ar, PO_ERR); }
	if (n == 4 && !memcmp(s, "true", 4)) { PObj *o = pdf_new(lx->ar, PO_BOOL); o->u.b = 1; return o; }
	if (n == 5 && !memcmp(s, "false", 5)) return pdf_new(lx->ar, PO_BOOL);
	if (n == 4 && !memcmp(s, "null", 4)) return pdf_new(lx->ar, PO_NULL);
	PObj *o = pdf_new(lx->ar, PO_OP);
	o->u.s.s = pa_strndup(lx->ar, (const char *)s, (size_t)n);
	o->u.s.n = n;
	return o;
}

/* 頂層：數字參照只有在陣列、字典裡才會出現，頂層要另外判斷「n g R」 */
static PObj *parse_top(PdfLex *lx)
{
	PObj *o = pdf_parse_obj(lx, 0);
	PObj *r;
	if (o->t == PO_INT && o->u.i >= 0 && try_ref(lx, o->u.i, &r)) return r;
	return o;
}

/* ------------------------------------------------------------------ */
/* 間接物件                                                            */
/* ------------------------------------------------------------------ */

static int repair(Pdf *p);

static int grow_xref(Pdf *p, int n)
{
	if (n <= p->nxref) return 0;
	if (n > 10000000) return -1;
	PdfXref *nx = realloc(p->xref, (size_t)n * sizeof *nx);
	PObj **nc = realloc(p->cache, (size_t)n * sizeof *nc);
	unsigned char *nb = realloc(p->busy, (size_t)n);
	if (nx) p->xref = nx;
	if (nc) p->cache = nc;
	if (nb) p->busy = nb;
	if (!nx || !nc || !nb) return -1;
	memset(p->xref + p->nxref, 0, (size_t)(n - p->nxref) * sizeof *nx);
	memset(p->cache + p->nxref, 0, (size_t)(n - p->nxref) * sizeof *nc);
	memset(p->busy + p->nxref, 0, (size_t)(n - p->nxref));
	p->nxref = n;
	return 0;
}

static const unsigned char *find_mem(const unsigned char *s, const unsigned char *end, const char *pat)
{
	size_t l = strlen(pat);
	if (end - s < (long)l) return NULL;
	return memmem(s, (size_t)(end - s), pat, l);
}

/* stream 關鍵字之後：決定資料範圍（/Length 錯了就找 endstream） */
static void stream_extent(Pdf *p, PdfLex *lx, PObj *dict, PObj *o)
{
	const unsigned char *s = lx->p;
	if (s < lx->end && *s == '\r') s++;
	if (s < lx->end && *s == '\n') s++;
	size_t start = (size_t)(s - lx->start);
	long long len = pdf_int(pdf_get(p, dict, "Length"), -1);
	int ok = 0;
	if (len >= 0 && start + (size_t)len <= (size_t)(lx->end - lx->start)) {
		const unsigned char *e = lx->start + start + len;
		while (e < lx->end && is_ws(*e)) e++;
		if (lx->end - e >= 9 && (!memcmp(e, "endstream", 9) || !memcmp(e, "endobj", 6))) ok = 1;
	}
	if (!ok) {
		const unsigned char *e = find_mem(lx->start + start, lx->end, "endstream");
		const unsigned char *eo = find_mem(lx->start + start, lx->end, "endobj");
		if (!e || (eo && eo < e)) e = eo;
		if (!e) e = lx->end;
		if (e > lx->start + start && e[-1] == '\n') e--;
		if (e > lx->start + start && e[-1] == '\r') e--;
		len = e - (lx->start + start);
		if (len < 0) len = 0;
	}
	o->u.stm.off = start;
	o->u.stm.len = (size_t)len;
}

/* 在 off 讀「num gen obj ... endobj」；want_num < 0 不檢查編號 */
static PObj *parse_indirect(Pdf *p, size_t off, int want_num, int *got_num, int *got_gen)
{
	if (off >= p->len) return NULL;
	PdfLex lx = { p->data + off, p->data + p->len, p->data, p, &p->ar, 0, 0 };
	pdf_skip_ws(&lx);
	PObj *a = pdf_parse_obj(&lx, 0), *b = pdf_parse_obj(&lx, 0), *k = pdf_parse_obj(&lx, 0);
	if (a->t != PO_INT || b->t != PO_INT || k->t != PO_OP || strcmp(k->u.s.s, "obj")) return NULL;
	if (want_num >= 0 && a->u.i != want_num) return NULL;
	if (got_num) *got_num = (int)a->u.i;
	if (got_gen) *got_gen = (int)b->u.i;
	lx.num = (int)a->u.i;
	lx.gen = (int)b->u.i;
	PObj *o = parse_top(&lx);
	if (o->t == PO_EOF || o->t == PO_ERR) return &pdf_null;
	if (o->t == PO_OP) return !strcmp(o->u.s.s, "endobj") ? &pdf_null : &pdf_null;
	if (o->t == PO_DICT) {
		pdf_skip_ws(&lx);
		if (lx.end - lx.p >= 6 && !memcmp(lx.p, "stream", 6)) {
			lx.p += 6;
			PObj *s = pdf_new(&p->ar, PO_STREAM);
			s->u.stm.dict = o;
			s->u.stm.num = (int)a->u.i;
			s->u.stm.gen = (int)b->u.i;
			stream_extent(p, &lx, o, s);
			return s;
		}
	}
	return o;
}

/* 物件串流：解開後的內容與「物件編號、位置」表（放在文件的記憶體池，串在 p->objstm） */
typedef struct ObjStm { int num, n; size_t first; int *nums; size_t *offs; unsigned char *data; size_t len; struct ObjStm *next; } ObjStm;

static ObjStm *load_objstm(Pdf *p, int num)
{
	for (ObjStm *s = p->objstm; s; s = s->next) if (s->num == num) return s;
	PObj *stm = pdf_load(p, num);
	if (stm->t != PO_STREAM) return NULL;
	size_t len;
	unsigned char *d = pdf_stream(p, stm, &len);
	if (!d) return NULL;
	ObjStm *s = pa_alloc(&p->ar, sizeof *s);
	if (!s) { free(d); return NULL; }
	s->num = num;
	long long n = pdf_int(pdf_get(p, stm, "N"), 0), first = pdf_int(pdf_get(p, stm, "First"), 0);
	s->n = n < 0 || n > 1000000 ? 0 : (int)n;
	s->first = first < 0 ? 0 : (size_t)first;
	s->data = pa_alloc(&p->ar, len + 1);
	if (s->data) memcpy(s->data, d, len);
	s->len = s->data ? len : 0;
	free(d);
	s->nums = pa_alloc(&p->ar, (size_t)(s->n + 1) * sizeof *s->nums);
	s->offs = pa_alloc(&p->ar, (size_t)(s->n + 1) * sizeof *s->offs);
	if (!s->nums || !s->offs) s->n = 0;
	PdfLex lx = { s->data, s->data + s->len, s->data, p, &p->ar, 0, 0 };
	for (int i = 0; i < s->n; i++) {
		PObj *a = pdf_parse_obj(&lx, 0), *b = pdf_parse_obj(&lx, 0);
		if (a->t != PO_INT || b->t != PO_INT || b->u.i < 0) { s->n = i; break; }
		s->nums[i] = (int)a->u.i;
		s->offs[i] = (size_t)b->u.i;
	}
	s->next = p->objstm;
	p->objstm = s;
	return s;
}

static PObj *load_from_objstm(Pdf *p, int num, int stmnum, int idx)
{
	if (stmnum == num || stmnum <= 0 || stmnum >= p->nxref || p->busy[stmnum]) return NULL;
	ObjStm *s = load_objstm(p, stmnum);
	if (!s) return NULL;
	int k = idx >= 0 && idx < s->n && s->nums[idx] == num ? idx : -1;
	for (int i = 0; k < 0 && i < s->n; i++) if (s->nums[i] == num) k = i;
	if (k < 0 || s->first + s->offs[k] >= s->len) return NULL;
	PdfLex lx = { s->data + s->first + s->offs[k], s->data + s->len, s->data, p, &p->ar, num, 0 };
	PObj *o = parse_top(&lx);
	return o->t == PO_EOF || o->t == PO_ERR || o->t == PO_OP ? &pdf_null : o;
}

PObj *pdf_load(Pdf *p, int num)
{
	if (num <= 0 || num >= p->nxref) return &pdf_null;
	if (p->cache[num]) return p->cache[num];
	if (p->busy[num]) return &pdf_null;   /* 循環參照 */
	PdfXref *x = &p->xref[num];
	PObj *o = NULL;
	p->busy[num] = 1;
	if (x->type == 1) {
		int gen = 0;
		o = parse_indirect(p, (size_t)x->off, num, NULL, &gen);
		if (!o && !p->repaired) {   /* 位置不對：整個檔案重新掃描一次 */
			p->busy[num] = 0;
			if (!repair(p)) return pdf_load(p, num);
			return &pdf_null;
		}
		if (o && p->crypt) pdf_decrypt_obj(p, o, num, gen);
	} else if (x->type == 2) {
		o = load_from_objstm(p, num, x->stm, x->idx);
		if (!o && !p->repaired) {
			p->busy[num] = 0;
			if (!repair(p)) return pdf_load(p, num);
			return &pdf_null;
		}
	}
	p->busy[num] = 0;
	if (!o) o = &pdf_null;
	p->cache[num] = o;
	return o;
}

PObj *pdf_resolve(Pdf *p, PObj *o)
{
	for (int i = 0; o && o->t == PO_REF && i < 16; i++) o = pdf_load(p, o->u.ref.num);
	if (!o || o->t == PO_REF) return &pdf_null;
	return o;
}

/* ------------------------------------------------------------------ */
/* 交叉參照表                                                          */
/* ------------------------------------------------------------------ */

static void set_entry(Pdf *p, unsigned char *seen, int nseen, int num, int type, long long off, int gen, int stm, int idx)
{
	if (num < 0 || num >= p->nxref || num >= nseen || seen[num]) return;   /* 比較新的那一段已經設過了 */
	seen[num] = 1;
	p->xref[num].type = (char)type;
	p->xref[num].off = off;
	p->xref[num].gen = gen;
	p->xref[num].stm = stm;
	p->xref[num].idx = idx;
}

static unsigned char *grow_seen(Pdf *p, unsigned char *seen, int *nseen)
{
	if (*nseen >= p->nxref) return seen;
	unsigned char *ns = realloc(seen, (size_t)p->nxref);
	if (!ns) return seen;
	memset(ns + *nseen, 0, (size_t)(p->nxref - *nseen));
	*nseen = p->nxref;
	return ns;
}

static void take_trailer(Pdf *p, PObj *d)
{
	if (!d || d->t != PO_DICT) return;
	if (!p->trailer) { p->trailer = d; return; }
	/* 最新的 trailer 為主，缺的欄位用舊的補 */
	const char *keys[] = { "Root", "Info", "Encrypt", "ID" };
	for (int i = 0; i < 4; i++)
		if (pdf_dict_raw(p->trailer, keys[i])->t == PO_NULL && pdf_dict_raw(d, keys[i])->t != PO_NULL)
			pdf_dict_put(&p->ar, p->trailer, keys[i], pdf_dict_raw(d, keys[i]));
}

static long long read_uint(const unsigned char *s, int w)
{
	long long v = 0;
	for (int i = 0; i < w; i++) v = v << 8 | s[i];
	return v;
}

/* xref stream：回傳字典（失敗 NULL） */
static PObj *read_xref_stream(Pdf *p, size_t off, unsigned char **seen, int *nseen)
{
	PObj *s = parse_indirect(p, off, -1, NULL, NULL);
	if (!s || s->t != PO_STREAM) return NULL;
	PObj *d = s->u.stm.dict;
	long long size = pdf_int(pdf_dict_raw(d, "Size"), 0);
	if (size > 0 && size < 10000000) grow_xref(p, (int)size);
	*seen = grow_seen(p, *seen, nseen);
	PObj *w = pdf_dict_raw(d, "W");
	if (pdf_len(w) < 3) return d;
	int ws[3], rec = 0;
	for (int i = 0; i < 3; i++) { ws[i] = (int)pdf_int(w->u.a.v[i], 0); if (ws[i] < 0 || ws[i] > 8) return d; rec += ws[i]; }
	if (!rec) return d;
	size_t len;
	unsigned char *data = pdf_stream(p, s, &len);
	if (!data) return d;
	PObj *idx = pdf_dict_raw(d, "Index");
	int nidx = pdf_len(idx) / 2;
	size_t pos = 0;
	for (int k = 0; k < (nidx ? nidx : 1); k++) {
		long long start = nidx ? pdf_int(idx->u.a.v[2 * k], 0) : 0, count = nidx ? pdf_int(idx->u.a.v[2 * k + 1], 0) : size;
		if (start < 0 || count < 0 || start + count > 10000000) break;
		if (start + count > p->nxref) { grow_xref(p, (int)(start + count)); *seen = grow_seen(p, *seen, nseen); }
		for (long long i = 0; i < count && pos + (size_t)rec <= len; i++, pos += (size_t)rec) {
			const unsigned char *e = data + pos;
			int type = ws[0] ? (int)read_uint(e, ws[0]) : 1;
			long long f2 = read_uint(e + ws[0], ws[1]), f3 = read_uint(e + ws[0] + ws[1], ws[2]);
			int num = (int)(start + i);
			if (num >= p->nxref) break;
			if (type == 0) set_entry(p, *seen, *nseen, num, 0, 0, 0, 0, 0);
			else if (type == 1) set_entry(p, *seen, *nseen, num, 1, f2, (int)f3, 0, 0);
			else if (type == 2) set_entry(p, *seen, *nseen, num, 2, 0, 0, (int)f2, (int)f3);
		}
	}
	free(data);
	return d;
}

/* 傳統的 xref 表：回傳 trailer 字典 */
static PObj *read_xref_table(Pdf *p, PdfLex *lx, unsigned char **seen, int *nseen)
{
	*seen = grow_seen(p, *seen, nseen);
	for (;;) {
		pdf_skip_ws(lx);
		if (lx->p >= lx->end) return NULL;
		if (lx->end - lx->p >= 7 && !memcmp(lx->p, "trailer", 7)) { lx->p += 7; break; }
		PObj *a = pdf_parse_obj(lx, 0), *b = pdf_parse_obj(lx, 0);
		if (a->t != PO_INT || b->t != PO_INT || a->u.i < 0 || b->u.i < 0 || a->u.i + b->u.i > 10000000) return NULL;
		long long start = a->u.i, count = b->u.i;
		if (start + count > p->nxref) { grow_xref(p, (int)(start + count)); *seen = grow_seen(p, *seen, nseen); }
		for (long long i = 0; i < count; i++) {
			/* 「0000000123 00000 n」：自己讀，快很多 */
			pdf_skip_ws(lx);
			const unsigned char *s = lx->p;
			long long off = 0, gen = 0;
			int nd = 0;
			while (s < lx->end && isdigit(*s)) { off = off * 10 + (*s++ - '0'); nd++; }
			while (s < lx->end && (*s == ' ' || *s == '\t')) s++;
			while (s < lx->end && isdigit(*s)) gen = gen * 10 + (*s++ - '0');
			while (s < lx->end && (*s == ' ' || *s == '\t')) s++;
			if (!nd || s >= lx->end || (*s != 'n' && *s != 'f')) return NULL;
			int used = *s == 'n';
			lx->p = s + 1;
			/* 常見的錯：第一段寫「1 n」但第一筆其實是 0 號的 free 項目 */
			if (i == 0 && start == 1 && !used && gen == 65535 && off == 0) { start = 0; }
			int num = (int)(start + i);
			if (num >= p->nxref) continue;
			if (used && off > 0) set_entry(p, *seen, *nseen, num, 1, off, (int)gen, 0, 0);
			else set_entry(p, *seen, *nseen, num, 0, 0, 0, 0, 0);
		}
	}
	PObj *t = pdf_parse_obj(lx, 0);
	return t->t == PO_DICT ? t : NULL;
}

static int read_xref(Pdf *p)
{
	/* startxref 在檔案最後 */
	size_t tail = p->len > 2048 ? p->len - 2048 : 0;
	const unsigned char *sx = NULL;
	for (const unsigned char *h = p->data + tail; (h = find_mem(h, p->data + p->len, "startxref")); h++) sx = h;
	if (!sx) return -1;
	PdfLex lx = { sx + 9, p->data + p->len, p->data, p, &p->ar, 0, 0 };
	PObj *o = pdf_parse_obj(&lx, 0);
	if (o->t != PO_INT || o->u.i <= 0 || (size_t)o->u.i >= p->len) return -1;
	long long off = o->u.i;
	p->startxref = off;
	{
		PdfLex x = { p->data + off, p->data + p->len, p->data, p, &p->ar, 0, 0 };
		pdf_skip_ws(&x);
		p->xref_stream = !(x.end - x.p >= 4 && !memcmp(x.p, "xref", 4));
	}
	unsigned char *seen = NULL;
	int nseen = 0;
	long long visited[64];
	int nvisited = 0, ok = 0;
	while (off > 0 && (size_t)off < p->len && nvisited < 64) {
		for (int i = 0; i < nvisited; i++) if (visited[i] == off) off = -1;
		if (off < 0) break;
		visited[nvisited++] = off;
		PdfLex x = { p->data + off, p->data + p->len, p->data, p, &p->ar, 0, 0 };
		pdf_skip_ws(&x);
		PObj *trailer;
		if (x.end - x.p >= 4 && !memcmp(x.p, "xref", 4)) {
			x.p += 4;
			trailer = read_xref_table(p, &x, &seen, &nseen);
			if (!trailer) break;
			long long stm = pdf_int(pdf_dict_raw(trailer, "XRefStm"), 0);   /* 混合式 */
			if (stm > 0 && (size_t)stm < p->len) read_xref_stream(p, (size_t)stm, &seen, &nseen);
		} else {
			trailer = read_xref_stream(p, (size_t)off, &seen, &nseen);
			if (!trailer) break;
		}
		take_trailer(p, trailer);
		long long size = pdf_int(pdf_dict_raw(trailer, "Size"), 0);
		if (size > p->nxref && size < 10000000) grow_xref(p, (int)size);
		ok = 1;
		off = pdf_int(pdf_dict_raw(trailer, "Prev"), 0);
	}
	free(seen);
	return ok && p->trailer ? 0 : -1;
}

/* 壞檔修復：掃描整個檔案找「num gen obj」與 trailer */
static int peek_has(Pdf *p, size_t off, const char *what)
{
	size_t end = off + 400 < p->len ? off + 400 : p->len;
	const unsigned char *s = find_mem(p->data + off, p->data + end, "stream");
	const unsigned char *e = s ? s : p->data + end;
	return find_mem(p->data + off, e, what) != NULL;
}

static int repair(Pdf *p)
{
	p->repaired = 1;
	for (int i = 0; i < p->nxref; i++) { p->xref[i].type = 0; p->cache[i] = NULL; p->busy[i] = 0; }
	p->objstm = NULL;
	PObj *old_trailer = p->trailer;
	p->trailer = NULL;
	const unsigned char *d = p->data, *end = p->data + p->len;
	for (const unsigned char *h = d; (h = find_mem(h, end, "obj")); h += 3) {
		if (h + 3 < end && is_reg(h[3])) continue;     /* endobj、objXXX */
		const unsigned char *s = h;
		if (s == d || !is_ws(s[-1])) continue;
		while (s > d && is_ws(s[-1])) s--;
		const unsigned char *g = s;
		while (g > d && isdigit(g[-1])) g--;
		if (g == s) continue;
		const unsigned char *t = g;
		if (t == d || !is_ws(t[-1])) continue;
		while (t > d && is_ws(t[-1])) t--;
		const unsigned char *n = t;
		while (n > d && isdigit(n[-1]) && t - n < 10) n--;
		if (n == t || (n > d && is_reg(n[-1]) && n[-1] != '>' )) continue;
		long long num = 0, gen = 0;
		for (const unsigned char *c = n; c < t; c++) num = num * 10 + (*c - '0');
		for (const unsigned char *c = g; c < s; c++) gen = gen * 10 + (*c - '0');
		if (num <= 0 || num >= 10000000 || gen > 65535) continue;
		if (num >= p->nxref && grow_xref(p, (int)num + 1)) continue;
		p->xref[num].type = 1;   /* 後面出現的比較新 */
		p->xref[num].off = n - d;
		p->xref[num].gen = (int)gen;
	}
	/* trailer（傳統格式） */
	for (const unsigned char *h = d; (h = find_mem(h, end, "trailer")); h += 7) {
		PdfLex lx = { h + 7, end, d, p, &p->ar, 0, 0 };
		PObj *t = pdf_parse_obj(&lx, 0);
		if (t->t != PO_DICT) continue;
		if (pdf_dict_raw(t, "Root")->t == PO_REF || !p->trailer) {
			PObj *prev = p->trailer;
			p->trailer = t;
			if (prev) take_trailer(p, prev);
		}
	}
	/* 物件串流裡的物件、xref stream 的 trailer 資訊 */
	int n0 = p->nxref;
	for (int i = 1; i < n0; i++) {
		if (p->xref[i].type != 1) continue;
		size_t off = (size_t)p->xref[i].off;
		if (peek_has(p, off, "/XRef")) {
			PObj *s = parse_indirect(p, off, i, NULL, NULL);
			if (s && s->t == PO_STREAM && pdf_is_name(pdf_dict_raw(s, "Type"), "XRef")) {
				PObj *sd = s->u.stm.dict;
				if (!p->trailer) p->trailer = sd;
				else take_trailer(p, sd);
			}
		}
		if (peek_has(p, off, "/ObjStm")) {
			PObj *s = pdf_load(p, i);
			if (s->t != PO_STREAM || !pdf_is_name(pdf_get(p, s, "Type"), "ObjStm")) continue;
			ObjStm *os = load_objstm(p, i);
			for (int k = 0; os && k < os->n; k++) {
				int num = os->nums[k];
				if (num <= 0 || num >= 10000000) continue;
				if (num >= p->nxref && grow_xref(p, num + 1)) continue;
				if (p->xref[num].type == 0) { p->xref[num].type = 2; p->xref[num].stm = i; p->xref[num].idx = k; }
			}
		}
	}
	/* 還是沒有 Root：找 /Type /Catalog */
	PObj *root = p->trailer ? pdf_dict_raw(p->trailer, "Root") : NULL;
	if (!root || root->t != PO_REF || pdf_load(p, root->u.ref.num)->t != PO_DICT) {
		if (!p->trailer) p->trailer = old_trailer && old_trailer->t == PO_DICT ? old_trailer : pdf_new(&p->ar, PO_DICT);
		for (int i = 1; i < p->nxref; i++) {
			if (!p->xref[i].type) continue;
			PObj *o = pdf_load(p, i);
			if (o->t == PO_DICT && pdf_is_name(pdf_get(p, o, "Type"), "Catalog") && pdf_get(p, o, "Pages")->t == PO_DICT) {
				PObj *r = pdf_new(&p->ar, PO_REF);
				r->u.ref.num = i;
				pdf_dict_put(&p->ar, p->trailer, "Root", r);
				break;
			}
		}
	}
	return p->trailer ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* 解壓縮                                                              */
/* ------------------------------------------------------------------ */

typedef struct { unsigned char *s; size_t n, cap; int fail; } OBuf;
static void ob_need(OBuf *b, size_t more)
{
	if (b->fail) return;
	if (b->n + more <= b->cap) return;
	size_t cap = b->cap ? b->cap : 4096;
	while (cap < b->n + more) cap *= 2;
	if (cap > MAXDECODE) { b->fail = 1; return; }
	unsigned char *ns = realloc(b->s, cap);
	if (!ns) { b->fail = 1; return; }
	b->s = ns;
	b->cap = cap;
}
static void ob_put(OBuf *b, int c) { ob_need(b, 1); if (!b->fail) b->s[b->n++] = (unsigned char)c; }
static unsigned char *ob_done(OBuf *b, size_t *outn)
{
	if (b->fail && !b->n) { free(b->s); return NULL; }
	*outn = b->n;
	if (!b->s) b->s = malloc(1);
	return b->s;
}

static unsigned char *do_inflate(const unsigned char *in, size_t n, size_t *outn)
{
	OBuf b = { 0 };
	for (int raw = 0; raw < 2; raw++) {
		z_stream z = { 0 };
		if (inflateInit2(&z, raw ? -15 : 15 + 32) != Z_OK) break;
		z.next_in = (unsigned char *)in;
		z.avail_in = (uInt)(n > 0x7fffffff ? 0x7fffffff : n);
		b.n = 0;
		int r = Z_OK;
		while (!b.fail) {
			ob_need(&b, 65536);
			if (b.fail) break;
			z.next_out = b.s + b.n;
			z.avail_out = (uInt)(b.cap - b.n);
			r = inflate(&z, Z_SYNC_FLUSH);
			b.n = (size_t)(z.next_out - b.s);
			if (r == Z_STREAM_END || r != Z_OK) break;
			if (z.avail_in == 0 && z.avail_out != 0) break;
		}
		inflateEnd(&z);
		if (r == Z_DATA_ERROR && b.n == 0 && !raw) continue;   /* 可能是沒有標頭的 deflate */
		break;
	}
	return ob_done(&b, outn);
}

static unsigned char *do_lzw(const unsigned char *in, size_t n, int early, size_t *outn)
{
	OBuf b = { 0 };
	static __thread struct { int prefix; unsigned char c; int len; } tab[4096];
	int bits = 9, next = 258, prev = -1;
	unsigned long acc = 0;
	int nacc = 0;
	size_t i = 0;
	for (;;) {
		while (nacc < bits && i < n) { acc = acc << 8 | in[i++]; nacc += 8; }
		if (nacc < bits) break;
		int code = (int)(acc >> (nacc - bits)) & ((1 << bits) - 1);
		nacc -= bits;
		if (code == 256) { bits = 9; next = 258; prev = -1; continue; }
		if (code == 257) break;
		unsigned char stack[4096];
		int sl = 0, first;
		if (code < 256) { stack[sl++] = (unsigned char)code; first = code; }
		else if (code < next) {
			int c = code;
			while (c >= 258 && sl < 4095) { stack[sl++] = tab[c].c; c = tab[c].prefix; }
			stack[sl++] = (unsigned char)c;
			first = c;
		} else if (code == next && prev >= 0) {
			int c = prev;
			unsigned char tmp[4096];
			int tl = 0;
			while (c >= 258 && tl < 4095) { tmp[tl++] = tab[c].c; c = tab[c].prefix; }
			tmp[tl++] = (unsigned char)c;
			first = c;
			stack[sl++] = (unsigned char)first;   /* 最後一個字 = 前一串的第一個字 */
			for (int k = 0; k < tl && sl < 4096; k++) stack[sl++] = tmp[k];
		} else break;
		for (int k = sl - 1; k >= 0; k--) ob_put(&b, stack[k]);
		if (prev >= 0 && next < 4096) { tab[next].prefix = prev; tab[next].c = (unsigned char)first; next++; }
		prev = code;
		if (next + early >= (1 << bits) && bits < 12) bits++;
		if (b.fail) break;
	}
	return ob_done(&b, outn);
}

static unsigned char *do_ahx(const unsigned char *in, size_t n, size_t *outn)
{
	OBuf b = { 0 };
	int hi = -1;
	for (size_t i = 0; i < n; i++) {
		if (in[i] == '>') break;
		int v = hexv(in[i]);
		if (v < 0) continue;
		if (hi < 0) hi = v; else { ob_put(&b, hi * 16 + v); hi = -1; }
	}
	if (hi >= 0) ob_put(&b, hi * 16);
	return ob_done(&b, outn);
}

static unsigned char *do_a85(const unsigned char *in, size_t n, size_t *outn)
{
	OBuf b = { 0 };
	unsigned long v = 0;
	int k = 0;
	size_t i = 0;
	if (n >= 2 && in[0] == '<' && in[1] == '~') i = 2;
	for (; i < n; i++) {
		int c = in[i];
		if (c == '~') break;
		if (is_ws(c)) continue;
		if (c == 'z' && k == 0) { for (int j = 0; j < 4; j++) ob_put(&b, 0); continue; }
		if (c < '!' || c > 'u') continue;
		v = v * 85 + (unsigned long)(c - '!');
		if (++k == 5) {
			for (int j = 3; j >= 0; j--) ob_put(&b, (int)(v >> (8 * j)) & 255);
			v = 0;
			k = 0;
		}
	}
	if (k > 1) {
		for (int j = k; j < 5; j++) v = v * 85 + 84;
		for (int j = 0; j < k - 1; j++) ob_put(&b, (int)(v >> (8 * (3 - j))) & 255);
	}
	return ob_done(&b, outn);
}

static unsigned char *do_rl(const unsigned char *in, size_t n, size_t *outn)
{
	OBuf b = { 0 };
	for (size_t i = 0; i < n;) {
		int l = in[i++];
		if (l == 128) break;
		if (l < 128) { for (int k = 0; k <= l && i < n; k++) ob_put(&b, in[i++]); }
		else if (i < n) { int c = in[i++]; for (int k = 0; k < 257 - l; k++) ob_put(&b, c); }
	}
	return ob_done(&b, outn);
}

/* PNG／TIFF predictor（Flate、LZW 的 DecodeParms） */
static unsigned char *predict(Pdf *p, PObj *parms, unsigned char *in, size_t n, size_t *outn)
{
	int pred = (int)pdf_int(pdf_get(p, parms, "Predictor"), 1);
	if (pred <= 1) { *outn = n; return in; }
	int colors = (int)pdf_int(pdf_get(p, parms, "Colors"), 1), bpc = (int)pdf_int(pdf_get(p, parms, "BitsPerComponent"), 8);
	long long cols = pdf_int(pdf_get(p, parms, "Columns"), 1);
	if (colors < 1 || colors > 32 || (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16) || cols < 1 || cols > 1000000) { *outn = n; return in; }
	size_t rowlen = (size_t)((colors * bpc * cols + 7) / 8), bpp = (size_t)((colors * bpc + 7) / 8);
	OBuf b = { 0 };
	if (pred == 2) {   /* TIFF：每一點加上左邊同色的值 */
		for (size_t r = 0; r * rowlen < n; r++) {
			size_t len = n - r * rowlen < rowlen ? n - r * rowlen : rowlen;
			unsigned char *row = in + r * rowlen;
			if (bpc == 8) for (size_t i = (size_t)colors; i < len; i++) row[i] = (unsigned char)(row[i] + row[i - (size_t)colors]);
			else if (bpc == 16) for (size_t i = (size_t)colors * 2; i + 1 < len; i += 2) {
				unsigned v = (unsigned)(row[i] << 8 | row[i + 1]) + (unsigned)(row[i - (size_t)colors * 2] << 8 | row[i - (size_t)colors * 2 + 1]);
				row[i] = (unsigned char)(v >> 8); row[i + 1] = (unsigned char)v;
			} else {   /* 1、2、4 位元 */
				int mask = (1 << bpc) - 1;
				int prev[32] = { 0 };
				for (long long x = 0; x < cols; x++)
					for (int c = 0; c < colors; c++) {
						size_t bit = (size_t)((x * colors + c) * bpc);
						if (bit / 8 >= len) break;
						int sh = 8 - bpc - (int)(bit % 8);
						int v = ((row[bit / 8] >> sh) & mask);
						v = (v + prev[c]) & mask;
						prev[c] = v;
						row[bit / 8] = (unsigned char)((row[bit / 8] & ~(mask << sh)) | (v << sh));
					}
			}
		}
		*outn = n;
		return in;
	}
	/* PNG：每一列前面有一個 filter 位元組 */
	unsigned char *prev = calloc(rowlen, 1), *cur = malloc(rowlen);
	if (!prev || !cur) { free(prev); free(cur); *outn = n; return in; }
	for (size_t pos = 0; pos < n;) {
		int ft = in[pos++];
		size_t len = n - pos < rowlen ? n - pos : rowlen;
		memset(cur, 0, rowlen);
		memcpy(cur, in + pos, len);
		pos += len;
		for (size_t i = 0; i < rowlen; i++) {
			int a = i >= bpp ? cur[i - bpp] : 0, up = prev[i], c = i >= bpp ? prev[i - bpp] : 0, x = cur[i];
			switch (ft) {
			case 1: x += a; break;
			case 2: x += up; break;
			case 3: x += (a + up) / 2; break;
			case 4: { int pp = a + up - c, pa = abs(pp - a), pb = abs(pp - up), pc = abs(pp - c); x += pa <= pb && pa <= pc ? a : pb <= pc ? up : c; break; }
			default: break;
			}
			cur[i] = (unsigned char)x;
		}
		ob_need(&b, rowlen);
		if (b.fail) break;
		memcpy(b.s + b.n, cur, len < rowlen && pos >= n ? len : rowlen);
		b.n += len < rowlen && pos >= n ? len : rowlen;
		unsigned char *t = prev; prev = cur; cur = t;
	}
	free(prev);
	free(cur);
	free(in);
	return ob_done(&b, outn);
}

static const char *canon_filter(const char *n)
{
	static const struct { const char *a, *b; } al[] = {
		{ "AHx", "ASCIIHexDecode" }, { "A85", "ASCII85Decode" }, { "LZW", "LZWDecode" }, { "Fl", "FlateDecode" },
		{ "RL", "RunLengthDecode" }, { "CCF", "CCITTFaxDecode" }, { "DCT", "DCTDecode" },
	};
	for (unsigned i = 0; i < sizeof al / sizeof al[0]; i++) if (!strcmp(n, al[i].a)) return al[i].b;
	return n;
}

static int image_filter(const char *n)
{
	return !strcmp(n, "DCTDecode") || !strcmp(n, "JPXDecode") || !strcmp(n, "JBIG2Decode") || !strcmp(n, "CCITTFaxDecode");
}

unsigned char *pdf_decode_filter(Pdf *p, const char *name, PObj *parms, const unsigned char *in, size_t n, size_t *outn)
{
	name = canon_filter(name);
	unsigned char *out = NULL;
	if (!strcmp(name, "FlateDecode")) out = do_inflate(in, n, outn);
	else if (!strcmp(name, "LZWDecode")) out = do_lzw(in, n, (int)pdf_int(pdf_get(p, parms, "EarlyChange"), 1) ? 1 : 0, outn);
	else if (!strcmp(name, "ASCIIHexDecode")) return do_ahx(in, n, outn);
	else if (!strcmp(name, "ASCII85Decode")) return do_a85(in, n, outn);
	else if (!strcmp(name, "RunLengthDecode")) return do_rl(in, n, outn);
	else if (!strcmp(name, "Crypt")) { out = malloc(n ? n : 1); if (out) { memcpy(out, in, n); *outn = n; } return out; }
	else return NULL;
	if (out && parms && parms->t == PO_DICT) out = predict(p, parms, out, *outn, outn);
	return out;
}

static unsigned char *stream_decode(Pdf *p, PObj *stm, size_t *len, int stop, const char **filter, PObj **parms)
{
	if (filter) *filter = NULL;
	if (parms) *parms = NULL;
	stm = pdf_resolve(p, stm);
	if (stm->t != PO_STREAM) return NULL;
	const unsigned char *raw = stm->u.stm.mem ? stm->u.stm.mem : p->data + stm->u.stm.off;
	size_t n = stm->u.stm.len;
	if (!stm->u.stm.mem && (stm->u.stm.off > p->len || n > p->len - stm->u.stm.off)) return NULL;
	unsigned char *cur = NULL;
	size_t curn = n;
	PObj *fl = pdf_get2(p, stm, "Filter", "F"), *dp = pdf_get2(p, stm, "DecodeParms", "DP");
	if (p->crypt && !stm->u.stm.mem) {
		cur = pdf_decrypt_stream(p, stm, raw, n, &curn);
		if (cur) raw = cur;
	}
	int nf = fl->t == PO_ARRAY ? fl->u.a.n : fl->t == PO_NAME ? 1 : 0;
	for (int i = 0; i < nf; i++) {
		PObj *f = fl->t == PO_ARRAY ? pdf_at(p, fl, i) : fl;
		PObj *pa = dp->t == PO_ARRAY ? pdf_at(p, dp, i) : dp;
		const char *fn = pdf_name(f);
		if (!fn) continue;
		fn = canon_filter(fn);
		if (image_filter(fn)) {
			if (stop) {
				if (filter) *filter = fn;
				if (parms) *parms = pa;
				break;
			}
			free(cur);
			return NULL;
		}
		size_t on = 0;
		unsigned char *out = pdf_decode_filter(p, fn, pa, raw, curn, &on);
		free(cur);
		if (!out) return NULL;
		cur = out;
		raw = cur;
		curn = on;
	}
	if (!cur) {
		cur = malloc(curn ? curn : 1);
		if (!cur) return NULL;
		memcpy(cur, raw, curn);
	}
	*len = curn;
	return cur;
}

unsigned char *pdf_stream(Pdf *p, PObj *stm, size_t *len) { return stream_decode(p, stm, len, 0, NULL, NULL); }
unsigned char *pdf_stream_img(Pdf *p, PObj *stm, size_t *len, const char **filter, PObj **parms) { return stream_decode(p, stm, len, 1, filter, parms); }

unsigned char *pdf_stream_raw(Pdf *p, PObj *stm, size_t *len)
{
	stm = pdf_resolve(p, stm);
	if (stm->t != PO_STREAM) return NULL;
	const unsigned char *raw = stm->u.stm.mem ? stm->u.stm.mem : p->data + stm->u.stm.off;
	size_t n = stm->u.stm.len;
	if (!stm->u.stm.mem && (stm->u.stm.off > p->len || n > p->len - stm->u.stm.off)) return NULL;
	if (p->crypt && !stm->u.stm.mem) {
		size_t on;
		unsigned char *d = pdf_decrypt_stream(p, stm, raw, n, &on);
		if (d) { *len = on; return d; }
	}
	unsigned char *d = malloc(n ? n : 1);
	if (d) { memcpy(d, raw, n); *len = n; }
	return d;
}

unsigned char *pdf_contents(Pdf *p, PObj *page, size_t *len)
{
	PObj *c = pdf_get(p, page, "Contents");
	if (c->t == PO_STREAM) return pdf_stream(p, c, len);
	OBuf b = { 0 };
	for (int i = 0; i < pdf_len(c); i++) {
		size_t n;
		unsigned char *d = pdf_stream(p, pdf_at(p, c, i), &n);
		if (!d) continue;
		ob_need(&b, n + 1);
		if (!b.fail) { memcpy(b.s + b.n, d, n); b.n += n; b.s[b.n++] = '\n'; }
		free(d);
	}
	return ob_done(&b, len);
}

/* ------------------------------------------------------------------ */
/* 加密（標準安全處理常式）                                              */
/* ------------------------------------------------------------------ */

enum { CM_NONE, CM_RC4, CM_AES, CM_AES256 };
struct PdfCrypt {
	int v, r, n;                     /* n：金鑰長度（位元組） */
	int stm, str;                    /* 串流、字串的加密方式 */
	int encmeta, enc_num;
	unsigned char o[48], u[48], oe[32], ue[32];
	int olen, ulen;
	int32_t pval;
	unsigned char id[64];
	int idlen;
	unsigned char key[32];
	int ok;
};

static const unsigned char pad32[32] = {
	0x28, 0xBF, 0x4E, 0x5E, 0x4E, 0x75, 0x8A, 0x41, 0x64, 0x00, 0x4E, 0x56, 0xFF, 0xFA, 0x01, 0x08,
	0x2E, 0x2E, 0x00, 0xB6, 0xD0, 0x68, 0x3E, 0x80, 0x2F, 0x0C, 0xA9, 0xFE, 0x64, 0x53, 0x69, 0x7A,
};

static void rc4(const unsigned char *key, int klen, const unsigned char *in, unsigned char *out, size_t n)
{
	unsigned char s[256];
	for (int i = 0; i < 256; i++) s[i] = (unsigned char)i;
	for (int i = 0, j = 0; i < 256; i++) {
		j = (j + s[i] + key[i % klen]) & 255;
		unsigned char t = s[i]; s[i] = s[j]; s[j] = t;
	}
	int i = 0, j = 0;
	for (size_t k = 0; k < n; k++) {
		i = (i + 1) & 255;
		j = (j + s[i]) & 255;
		unsigned char t = s[i]; s[i] = s[j]; s[j] = t;
		out[k] = in[k] ^ s[(s[i] + s[j]) & 255];
	}
}

static void digest(const EVP_MD *md, const void *a, size_t an, const void *b, size_t bn, const void *c, size_t cn, unsigned char *out)
{
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	EVP_DigestInit_ex(ctx, md, NULL);
	if (an) EVP_DigestUpdate(ctx, a, an);
	if (bn) EVP_DigestUpdate(ctx, b, bn);
	if (cn) EVP_DigestUpdate(ctx, c, cn);
	EVP_DigestFinal_ex(ctx, out, NULL);
	EVP_MD_CTX_free(ctx);
}

/* AES-CBC；iv = NULL 時用全 0；pad = 0 不處理補齊 */
static int aes_cbc(const unsigned char *key, int klen, const unsigned char *iv, const unsigned char *in, size_t n, unsigned char *out, int pad, int enc)
{
	static const unsigned char zero[16];
	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
	int l1 = 0, l2 = 0;
	EVP_CipherInit_ex(ctx, klen == 32 ? EVP_aes_256_cbc() : EVP_aes_128_cbc(), NULL, key, iv ? iv : zero, enc);
	EVP_CIPHER_CTX_set_padding(ctx, pad);
	if (!EVP_CipherUpdate(ctx, out, &l1, in, (int)n)) { EVP_CIPHER_CTX_free(ctx); return -1; }
	if (!EVP_CipherFinal_ex(ctx, out + l1, &l2)) l2 = 0;   /* 補齊壞了：照樣用已解出來的部分 */
	EVP_CIPHER_CTX_free(ctx);
	return l1 + l2;
}

static int method_of(Pdf *p, PObj *enc, const char *which)
{
	const char *nm = pdf_name(pdf_get(p, enc, which));
	if (!nm) return CM_RC4;
	if (!strcmp(nm, "Identity")) return CM_NONE;
	PObj *cf = pdf_get(p, pdf_get(p, enc, "CF"), nm);
	const char *cfm = pdf_name(pdf_get(p, cf, "CFM"));
	if (!cfm || !strcmp(cfm, "None")) return CM_NONE;
	if (!strcmp(cfm, "AESV2")) return CM_AES;
	if (!strcmp(cfm, "AESV3")) return CM_AES256;
	return CM_RC4;
}

static void key_r4(PdfCrypt *c, const unsigned char *pw32)
{
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	unsigned char h[16], pv[4] = { (unsigned char)c->pval, (unsigned char)(c->pval >> 8), (unsigned char)(c->pval >> 16), (unsigned char)(c->pval >> 24) };
	EVP_DigestInit_ex(ctx, EVP_md5(), NULL);
	EVP_DigestUpdate(ctx, pw32, 32);
	EVP_DigestUpdate(ctx, c->o, 32);
	EVP_DigestUpdate(ctx, pv, 4);
	EVP_DigestUpdate(ctx, c->id, (size_t)c->idlen);
	if (c->r >= 4 && !c->encmeta) EVP_DigestUpdate(ctx, "\xff\xff\xff\xff", 4);
	EVP_DigestFinal_ex(ctx, h, NULL);
	EVP_MD_CTX_free(ctx);
	if (c->r >= 3) for (int i = 0; i < 50; i++) digest(EVP_md5(), h, (size_t)c->n, NULL, 0, NULL, 0, h);
	memcpy(c->key, h, (size_t)c->n);
}

static void pad_pw(const char *pw, unsigned char out[32])
{
	size_t l = strlen(pw);
	if (l > 32) l = 32;
	memcpy(out, pw, l);
	memcpy(out + l, pad32, 32 - l);
}

static int auth_user_r4(PdfCrypt *c, const unsigned char *pw32)
{
	key_r4(c, pw32);
	unsigned char u[32];
	if (c->r == 2) {
		rc4(c->key, c->n, pad32, u, 32);
		return !memcmp(u, c->u, 32);
	}
	unsigned char h[16], k2[16];
	digest(EVP_md5(), pad32, 32, c->id, (size_t)c->idlen, NULL, 0, h);
	rc4(c->key, c->n, h, u, 16);
	for (int i = 1; i <= 19; i++) {
		for (int j = 0; j < c->n; j++) k2[j] = c->key[j] ^ (unsigned char)i;
		rc4(k2, c->n, u, u, 16);
	}
	return !memcmp(u, c->u, 16);
}

static int auth_owner_r4(PdfCrypt *c, const char *pw)
{
	unsigned char p32[32], h[16], up[32], k2[16];
	pad_pw(pw, p32);
	digest(EVP_md5(), p32, 32, NULL, 0, NULL, 0, h);
	if (c->r >= 3) for (int i = 0; i < 50; i++) digest(EVP_md5(), h, (size_t)c->n, NULL, 0, NULL, 0, h);
	if (c->r == 2) rc4(h, c->n, c->o, up, 32);
	else {
		memcpy(up, c->o, 32);
		for (int i = 19; i >= 0; i--) {
			for (int j = 0; j < c->n; j++) k2[j] = h[j] ^ (unsigned char)i;
			rc4(k2, c->n, up, up, 32);
		}
	}
	return auth_user_r4(c, up);
}

/* R6 的雜湊（ISO 32000-2 演算法 2.B）；R5 只用 SHA-256 */
static void hash_r6(PdfCrypt *c, const char *pw, size_t pl, const unsigned char *salt, const unsigned char *udata, unsigned char out[32])
{
	unsigned char k[64];
	digest(EVP_sha256(), pw, pl, salt, 8, udata, udata ? 48 : 0, k);
	if (c->r == 5) { memcpy(out, k, 32); return; }
	size_t klen = 32;
	unsigned char *k1 = malloc(64 * (127 + 64 + 48)), *e = malloc(64 * (127 + 64 + 48));
	if (!k1 || !e) { free(k1); free(e); memcpy(out, k, 32); return; }
	for (int round = 0;; round++) {
		size_t one = pl + klen + (udata ? 48 : 0), n = 0;
		for (int i = 0; i < 64; i++) {
			memcpy(k1 + n, pw, pl); n += pl;
			memcpy(k1 + n, k, klen); n += klen;
			if (udata) { memcpy(k1 + n, udata, 48); n += 48; }
		}
		(void)one;
		aes_cbc(k, 16, k + 16, k1, n, e, 0, 1);
		int sum = 0;
		for (int i = 0; i < 16; i++) sum += e[i];
		const EVP_MD *md = sum % 3 == 0 ? EVP_sha256() : sum % 3 == 1 ? EVP_sha384() : EVP_sha512();
		klen = sum % 3 == 0 ? 32 : sum % 3 == 1 ? 48 : 64;
		digest(md, e, n, NULL, 0, NULL, 0, k);
		if (round >= 63 && e[n - 1] <= (unsigned)(round - 31)) break;
		if (round > 1000) break;
	}
	free(k1);
	free(e);
	memcpy(out, k, 32);
}

static int auth_r6(PdfCrypt *c, const char *pw, int *owner)
{
	size_t pl = strlen(pw);
	if (pl > 127) pl = 127;
	unsigned char h[32], iv[16] = { 0 };
	/* 擁有者 */
	hash_r6(c, pw, pl, c->o + 32, c->u, h);
	if (!memcmp(h, c->o, 32)) {
		hash_r6(c, pw, pl, c->o + 40, c->u, h);
		aes_cbc(h, 32, iv, c->oe, 32, c->key, 0, 0);
		*owner = 1;
		return 1;
	}
	hash_r6(c, pw, pl, c->u + 32, NULL, h);
	if (!memcmp(h, c->u, 32)) {
		hash_r6(c, pw, pl, c->u + 40, NULL, h);
		aes_cbc(h, 32, iv, c->ue, 32, c->key, 0, 0);
		return 1;
	}
	return 0;
}

static void copy_str(PObj *o, unsigned char *dst, int max, int *len)
{
	int n = o && o->t == PO_STR ? o->u.s.n : 0;
	if (n > max) n = max;
	if (n) memcpy(dst, o->u.s.s, (size_t)n);
	if (len) *len = n;
}

int pdf_crypt_init(Pdf *p, PObj *encref)
{
	PObj *enc = pdf_resolve(p, encref);
	if (enc->t != PO_DICT) return -1;
	if (!pdf_is_name(pdf_get(p, enc, "Filter"), "Standard")) { snprintf(p->err, sizeof p->err, "不支援的加密方式（%s）", pdf_name(pdf_get(p, enc, "Filter")) ? pdf_name(pdf_get(p, enc, "Filter")) : "?"); return -1; }
	PdfCrypt *c = pa_alloc(&p->ar, sizeof *c);
	if (!c) return -1;
	c->v = (int)pdf_int(pdf_get(p, enc, "V"), 0);
	c->r = (int)pdf_int(pdf_get(p, enc, "R"), 2);
	c->n = c->r == 2 ? 5 : (int)pdf_int(pdf_get(p, enc, "Length"), 40) / 8;
	if (c->n < 5 || c->n > 16) c->n = c->r == 2 ? 5 : 16;
	c->encmeta = pdf_bool(pdf_get(p, enc, "EncryptMetadata"), 1);
	c->enc_num = encref->t == PO_REF ? encref->u.ref.num : -1;
	c->pval = (int32_t)pdf_int(pdf_get(p, enc, "P"), -1);
	copy_str(pdf_get(p, enc, "O"), c->o, 48, &c->olen);
	copy_str(pdf_get(p, enc, "U"), c->u, 48, &c->ulen);
	copy_str(pdf_get(p, enc, "OE"), c->oe, 32, NULL);
	copy_str(pdf_get(p, enc, "UE"), c->ue, 32, NULL);
	copy_str(pdf_at(p, pdf_get(p, p->trailer, "ID"), 0), c->id, 64, &c->idlen);
	if (c->v >= 4) { c->stm = method_of(p, enc, "StmF"); c->str = method_of(p, enc, "StrF"); }
	else c->stm = c->str = CM_RC4;
	if (c->r >= 5) { c->n = 32; if (c->stm != CM_NONE) c->stm = CM_AES256; if (c->str != CM_NONE) c->str = CM_AES256; }
	p->crypt = c;
	p->perms = c->pval;
	return pdf_password(p, "") ? 0 : 1;
}

int pdf_allowed(Pdf *p, int bit)
{
	if (!p->crypt || p->owner) return 1;
	PdfCrypt *c = p->crypt;
	if (c->r < 3 && (bit == 1024 || bit == 256)) bit = 8;   /* R2 沒有細分 */
	return (c->pval & bit) != 0;
}

int pdf_password(Pdf *p, const char *pw)
{
	PdfCrypt *c = p->crypt;
	if (!c) return 1;
	int ok;
	int owner = 0;
	if (c->r >= 5) ok = auth_r6(c, pw, &owner);
	else {
		unsigned char p32[32];
		pad_pw(pw, p32);
		ok = auth_user_r4(c, p32);
		if (!ok) ok = owner = auth_owner_r4(c, pw);
		else if (auth_owner_r4(c, pw)) owner = 1;
		if (ok && !owner) auth_user_r4(c, p32);   /* 金鑰用使用者密碼算的那一份 */
	}
	p->owner = owner;
	c->ok = ok;
	p->need_password = !ok;
	return ok;
}

/* 每個物件自己的金鑰（演算法 1） */
static int obj_key(PdfCrypt *c, int method, int num, int gen, unsigned char k[32])
{
	if (method == CM_AES256) { memcpy(k, c->key, 32); return 32; }
	unsigned char buf[16 + 9], h[16];
	int n = c->n > 16 ? 16 : c->n;   /* 壞掉的 R5／R6 檔案可能寫成 RC4，金鑰卻是 32 位元組 */
	memcpy(buf, c->key, (size_t)n);
	buf[n] = (unsigned char)num; buf[n + 1] = (unsigned char)(num >> 8); buf[n + 2] = (unsigned char)(num >> 16);
	buf[n + 3] = (unsigned char)gen; buf[n + 4] = (unsigned char)(gen >> 8);
	size_t bl = (size_t)n + 5;
	if (method == CM_AES) { memcpy(buf + bl, "sAlT", 4); bl += 4; }
	digest(EVP_md5(), buf, bl, NULL, 0, NULL, 0, h);
	int kl = n + 5 > 16 ? 16 : n + 5;
	memcpy(k, h, (size_t)kl);
	return kl;
}

static unsigned char *crypt_bytes(PdfCrypt *c, int method, int num, int gen, const unsigned char *in, size_t n, size_t *outn)
{
	if (method == CM_NONE || !c->ok) return NULL;
	unsigned char k[32];
	int kl = obj_key(c, method, num, gen, k);
	unsigned char *out = malloc(n + 32);
	if (!out) return NULL;
	if (method == CM_RC4) { rc4(k, kl, in, out, n); *outn = n; return out; }
	if (n < 16) { *outn = 0; return out; }   /* 只有 IV：空的 */
	int l = aes_cbc(k, kl, in, in + 16, n - 16 - (n - 16) % 16, out, 1, 0);
	*outn = l < 0 ? 0 : (size_t)l;
	return out;
}

static void decrypt_tree(Pdf *p, PObj *o, int num, int gen, int depth)
{
	if (!o || depth > MAXDEPTH) return;
	if (o->t == PO_STR) {
		size_t n;
		unsigned char *d = crypt_bytes(p->crypt, p->crypt->str, num, gen, (unsigned char *)o->u.s.s, (size_t)o->u.s.n, &n);
		if (d) {
			o->u.s.s = pa_strndup(&p->ar, (char *)d, n);
			o->u.s.n = (int)n;
			free(d);
		}
	} else if (o->t == PO_ARRAY) {
		for (int i = 0; i < o->u.a.n; i++) decrypt_tree(p, o->u.a.v[i], num, gen, depth + 1);
	} else if (o->t == PO_DICT || o->t == PO_STREAM) {
		PObj *d = pdf_dict_of(o);
		int sig = pdf_dict_raw(d, "ByteRange")->t == PO_ARRAY;   /* 簽章的 /Contents 沒有加密 */
		for (int i = 0; i < d->u.d.n; i++) {
			if (sig && !strcmp(d->u.d.kv[i].k, "Contents")) continue;
			decrypt_tree(p, d->u.d.kv[i].v, num, gen, depth + 1);
		}
	}
}

void pdf_decrypt_obj(Pdf *p, PObj *o, int num, int gen)
{
	if (!p->crypt || !p->crypt->ok || num == p->crypt->enc_num) return;
	if (o->t == PO_STREAM && pdf_is_name(pdf_dict_raw(o, "Type"), "XRef")) return;
	decrypt_tree(p, o, num, gen, 0);
}

int pdf_crypt_skip_stream(Pdf *p, PObj *d)
{
	if (pdf_is_name(pdf_dict_raw(d, "Type"), "XRef")) return 1;
	if (!p->crypt->encmeta && pdf_is_name(pdf_get(p, d, "Type"), "Metadata")) return 1;
	PObj *fl = pdf_get(p, d, "Filter");
	if (pdf_is_name(fl, "Crypt") || pdf_is_name(pdf_at(p, fl, 0), "Crypt")) {   /* 串流自己指定的加密篩選器 */
		PObj *dp = pdf_get(p, d, "DecodeParms");
		if (dp->t == PO_ARRAY) dp = pdf_at(p, dp, 0);
		const char *nm = pdf_name(pdf_get(p, dp, "Name"));
		if (!nm || !strcmp(nm, "Identity")) return 1;
	}
	return 0;
}

unsigned char *pdf_decrypt_stream(Pdf *p, PObj *stm, const unsigned char *in, size_t n, size_t *outn)
{
	PdfCrypt *c = p->crypt;
	if (!c || !c->ok) return NULL;
	if (pdf_crypt_skip_stream(p, stm->u.stm.dict)) return NULL;
	return crypt_bytes(c, c->stm, stm->u.stm.num, stm->u.stm.gen, in, n, outn);
}

unsigned char *pdf_encrypt_bytes(Pdf *p, int stream, int num, int gen, const unsigned char *in, size_t n, size_t *outn)
{
	PdfCrypt *c = p->crypt;
	if (!c || !c->ok) return NULL;
	int method = stream ? c->stm : c->str;
	if (method == CM_NONE) return NULL;
	unsigned char k[32];
	int kl = obj_key(c, method, num, gen, k);
	unsigned char *out = malloc(n + 48);
	if (!out) return NULL;
	if (method == CM_RC4) { rc4(k, kl, in, out, n); *outn = n; return out; }
	if (RAND_bytes(out, 16) != 1) { free(out); return NULL; }
	int l = aes_cbc(k, kl, out, in, n, out + 16, 1, 1);
	if (l < 0) { free(out); return NULL; }
	*outn = (size_t)l + 16;
	return out;
}

int pdf_crypt_enc_num(Pdf *p) { return p->crypt ? p->crypt->enc_num : -1; }

/* ------------------------------------------------------------------ */
/* 頁面樹                                                              */
/* ------------------------------------------------------------------ */

typedef struct { PObj *res; double media[4], crop[4]; int has_crop, rotate; } Inherit;

static void add_page(Pdf *p, PObj *d, int num, const Inherit *in, int *cap)
{
	if (p->npages == *cap) {
		int nc = *cap ? *cap * 2 : 16;
		PdfPage *np = realloc(p->pages, (size_t)nc * sizeof *np);
		if (!np) return;
		p->pages = np;
		*cap = nc;
	}
	PdfPage *pg = &p->pages[p->npages++];
	memset(pg, 0, sizeof *pg);
	pg->dict = d;
	pg->num = num;
	pg->res = in->res;
	memcpy(pg->media, in->media, sizeof pg->media);
	if (in->has_crop) {
		/* CropBox 跟 MediaBox 取交集 */
		pg->crop[0] = in->crop[0] > in->media[0] ? in->crop[0] : in->media[0];
		pg->crop[1] = in->crop[1] > in->media[1] ? in->crop[1] : in->media[1];
		pg->crop[2] = in->crop[2] < in->media[2] ? in->crop[2] : in->media[2];
		pg->crop[3] = in->crop[3] < in->media[3] ? in->crop[3] : in->media[3];
		if (pg->crop[2] - pg->crop[0] < 1 || pg->crop[3] - pg->crop[1] < 1) memcpy(pg->crop, in->media, sizeof pg->crop);
	} else memcpy(pg->crop, in->media, sizeof pg->crop);
	pg->rotate = ((in->rotate % 360) + 360) % 360 / 90 * 90;
}

static void walk_pages(Pdf *p, PObj *node, int num, Inherit in, int depth, unsigned char *seen, int *cap)
{
	if (depth > 64 || node->t != PO_DICT) return;
	PObj *r = pdf_get(p, node, "Resources");
	if (r->t == PO_DICT) in.res = r;
	double box[4];
	if (pdf_rect(p, pdf_dict_raw(node, "MediaBox"), box) && box[2] - box[0] >= 1 && box[3] - box[1] >= 1) memcpy(in.media, box, sizeof box);
	if (pdf_rect(p, pdf_dict_raw(node, "CropBox"), box)) { memcpy(in.crop, box, sizeof box); in.has_crop = 1; }
	PObj *rot = pdf_get(p, node, "Rotate");
	if (rot->t == PO_INT || rot->t == PO_REAL) in.rotate = (int)pdf_int(rot, 0);
	PObj *kids = pdf_get(p, node, "Kids");
	if (kids->t != PO_ARRAY || pdf_is_name(pdf_get(p, node, "Type"), "Page")) { add_page(p, node, num, &in, cap); return; }
	for (int i = 0; i < kids->u.a.n; i++) {
		PObj *k = kids->u.a.v[i];
		if (k->t == PO_REF) {
			if (k->u.ref.num <= 0 || k->u.ref.num >= p->nxref || seen[k->u.ref.num]) continue;
			seen[k->u.ref.num] = 1;
		}
		walk_pages(p, pdf_resolve(p, k), k->t == PO_REF ? k->u.ref.num : 0, in, depth + 1, seen, cap);
	}
}

static void load_pages(Pdf *p)
{
	free(p->pages);
	p->pages = NULL;
	p->npages = 0;
	int cap = 0;
	Inherit in = { .media = { 0, 0, 612, 792 }, .rotate = 0 };
	unsigned char *seen = calloc((size_t)p->nxref + 1, 1);
	if (!seen) return;
	PObj *pr = pdf_dict_raw(p->root, "Pages");
	walk_pages(p, pdf_resolve(p, pr), pr->t == PO_REF ? pr->u.ref.num : 0, in, 0, seen, &cap);
	if (!p->npages) {   /* 頁面樹壞了：照物件編號找 /Type /Page */
		for (int i = 1; i < p->nxref; i++) {
			if (!p->xref[i].type) continue;
			PObj *o = pdf_load(p, i);
			if (o->t == PO_DICT && pdf_is_name(pdf_get(p, o, "Type"), "Page")) {
				Inherit pi = in;
				PObj *par = pdf_get(p, o, "Parent");
				PObj *r = pdf_get(p, par, "Resources");
				if (r->t == PO_DICT) pi.res = r;
				double box[4];
				if (pdf_rect(p, pdf_dict_raw(par, "MediaBox"), box)) memcpy(pi.media, box, sizeof box);
				walk_pages(p, o, i, pi, 0, seen, &cap);
			}
		}
	}
	free(seen);
}

int pdf_page_index(Pdf *p, PObj *ref)
{
	PObj *d = pdf_resolve(p, ref);
	for (int i = 0; i < p->npages; i++) if (p->pages[i].dict == d) return i;
	if (ref && ref->t == PO_INT && ref->u.i >= 0 && ref->u.i < p->npages) return (int)ref->u.i;   /* 有些檔案直接寫頁碼 */
	return -1;
}

/* ------------------------------------------------------------------ */
/* 文字字串                                                            */
/* ------------------------------------------------------------------ */

static void put_utf8(OBuf *b, unsigned u)
{
	if (u < 0x80) ob_put(b, (int)u);
	else if (u < 0x800) { ob_put(b, 0xc0 | (int)(u >> 6)); ob_put(b, 0x80 | (int)(u & 63)); }
	else if (u < 0x10000) { ob_put(b, 0xe0 | (int)(u >> 12)); ob_put(b, 0x80 | (int)(u >> 6 & 63)); ob_put(b, 0x80 | (int)(u & 63)); }
	else { ob_put(b, 0xf0 | (int)(u >> 18)); ob_put(b, 0x80 | (int)(u >> 12 & 63)); ob_put(b, 0x80 | (int)(u >> 6 & 63)); ob_put(b, 0x80 | (int)(u & 63)); }
}

char *pdf_text_utf8(PObj *o)
{
	OBuf b = { 0 };
	if (o && (o->t == PO_STR || o->t == PO_NAME)) {
		const unsigned char *s = (unsigned char *)o->u.s.s;
		int n = o->u.s.n;
		if (n >= 2 && ((s[0] == 0xfe && s[1] == 0xff) || (s[0] == 0xff && s[1] == 0xfe))) {
			int le = s[0] == 0xff;
			for (int i = 2; i + 1 < n; i += 2) {
				unsigned u = le ? (unsigned)(s[i + 1] << 8 | s[i]) : (unsigned)(s[i] << 8 | s[i + 1]);
				if (u >= 0xd800 && u < 0xdc00 && i + 3 < n) {
					unsigned lo = le ? (unsigned)(s[i + 3] << 8 | s[i + 2]) : (unsigned)(s[i + 2] << 8 | s[i + 3]);
					if (lo >= 0xdc00 && lo < 0xe000) { u = 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00); i += 2; }
				}
				if (u == 0x1b) {   /* 語言標記：ESC 語言碼 ESC */
					int j = i + 2;
					while (j + 1 < n && !((le ? s[j + 1] : s[j]) == 0 && (le ? s[j] : s[j + 1]) == 0x1b)) j += 2;
					i = j;
					continue;
				}
				if (u) put_utf8(&b, u);
			}
		} else if (n >= 3 && s[0] == 0xef && s[1] == 0xbb && s[2] == 0xbf) {
			for (int i = 3; i < n; i++) ob_put(&b, s[i]);
		} else if (o->t == PO_NAME) {
			for (int i = 0; i < n; i++) ob_put(&b, s[i]);
		} else {
			for (int i = 0; i < n; i++) { unsigned u = pdf_pdfdoc_uni[s[i]]; if (u) put_utf8(&b, u); }
		}
	}
	ob_put(&b, 0);
	size_t n;
	char *r = (char *)ob_done(&b, &n);
	return r ? r : strdup("");
}

/* ------------------------------------------------------------------ */
/* 開檔、關檔                                                          */
/* ------------------------------------------------------------------ */

PdfData *pdf_data_load(const char *path, char *err, size_t en)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) { snprintf(err, en, "%s", strerror(errno)); return NULL; }
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); snprintf(err, en, "不是一般檔案"); return NULL; }
	if (st.st_size > (off_t)4 << 30) { close(fd); snprintf(err, en, "檔案太大"); return NULL; }
	PdfData *d = calloc(1, sizeof *d);
	d->data = malloc((size_t)st.st_size + 1);
	if (!d->data) { close(fd); free(d); snprintf(err, en, "記憶體不夠"); return NULL; }
	size_t got = 0;
	while (got < (size_t)st.st_size) {
		ssize_t r = read(fd, d->data + got, (size_t)st.st_size - got);
		if (r <= 0) break;
		got += (size_t)r;
	}
	close(fd);
	d->len = got;
	d->data[got] = 0;
	d->refs = 1;
	return d;
}

PdfData *pdf_data_mem(unsigned char *buf, size_t len)
{
	PdfData *d = calloc(1, sizeof *d);
	if (!d) { free(buf); return NULL; }
	d->data = buf;
	d->len = len;
	d->refs = 1;
	return d;
}

void pdf_data_unref(PdfData *d)
{
	if (d && __atomic_sub_fetch(&d->refs, 1, __ATOMIC_ACQ_REL) == 0) { free(d->data); free(d); }
}

/* 加密檔：密碼對了之後把已經讀進來（還沒解密）的物件丟掉，重新讀 */
static void finish_open(Pdf *p)
{
	for (int i = 0; i < p->nxref; i++) p->cache[i] = NULL;
	p->objstm = NULL;
	p->root = pdf_get(p, p->trailer, "Root");
	p->info = pdf_get(p, p->trailer, "Info");
	if (p->root->t != PO_DICT && !p->repaired) {
		repair(p);
		p->root = pdf_get(p, p->trailer, "Root");
		p->info = pdf_get(p, p->trailer, "Info");
	}
	load_pages(p);
	if (!p->npages && !p->repaired) {
		repair(p);
		p->root = pdf_get(p, p->trailer, "Root");
		p->info = pdf_get(p, p->trailer, "Info");
		load_pages(p);
	}
}

Pdf *pdf_open(PdfData *d, char *err, size_t en)
{
	/* 開頭要有 %PDF-（前面允許有一些垃圾） */
	const unsigned char *hdr = find_mem(d->data, d->data + (d->len < 1024 ? d->len : 1024), "%PDF-");
	if (!hdr) { snprintf(err, en, "這不是 PDF 檔案"); return NULL; }
	Pdf *p = calloc(1, sizeof *p);
	if (!p) return NULL;
	__atomic_add_fetch(&d->refs, 1, __ATOMIC_ACQ_REL);
	p->file = d;
	p->data = d->data;
	p->len = d->len;
	p->perms = -1;
	if (read_xref(p) || pdf_get(p, p->trailer, "Root")->t != PO_DICT) {
		for (int i = 0; i < p->nxref; i++) p->cache[i] = NULL;
		if (repair(p)) { snprintf(err, en, "檔案壞了，讀不出來"); pdf_close(p); return NULL; }
	}
	PObj *enc = pdf_dict_raw(p->trailer, "Encrypt");
	if (enc->t != PO_NULL) {
		int r = pdf_crypt_init(p, enc);
		if (r < 0) { snprintf(err, en, "%s", p->err[0] ? p->err : "不支援的加密方式"); pdf_close(p); return NULL; }
		if (r > 0) { p->need_password = 1; return p; }
	}
	finish_open(p);
	if (!p->npages) { snprintf(err, en, "找不到任何頁面"); pdf_close(p); return NULL; }
	return p;
}

int pdf_unlock(Pdf *p, const char *pw)
{
	if (!pdf_password(p, pw)) return 0;
	finish_open(p);
	return p->npages > 0;
}

void pdf_close(Pdf *p)
{
	if (!p) return;
	pdf_fonts_free(p);
	free(p->pages);
	free(p->xref);
	free(p->cache);
	free(p->busy);
	pa_free(&p->ar);
	pdf_data_unref(p->file);
	free(p);
}
