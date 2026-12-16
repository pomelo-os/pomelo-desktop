/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-write.c — 寫 PDF
 *
 * 兩種寫法：
 *  - 附加更新（PdfEdit）：只把改過、新增的物件接在原檔後面，再加一段交叉參照表（/Prev 指回原本的）。
 *    原本的位元組一個都不動，之前的數位簽章仍然有效。註解、頁碼、旋轉頁面用這個。
 *  - 重新組合（pdf_compose）：從一份或好幾份文件挑頁面，重新編號、只寫用得到的物件。
 *    整理頁面（刪除、重排）、擷取、插入、合併用這個。非串流的物件放進物件串流壓縮，交叉參照表用 xref stream。
 * 加密的文件：沿用原本的 /Encrypt 與 /ID（金鑰不變），新寫的字串與串流用同一把金鑰加密。
 */
#define _GNU_SOURCE
#include "pdf.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>
#include <openssl/rand.h>

#define MAXDEPTH 100

/* ------------------------------------------------------------------ */
/* 緩衝區                                                              */
/* ------------------------------------------------------------------ */

void pb_put(PdfBuf *b, const void *s, size_t n)
{
	if (b->err || !n) return;
	if (b->n + n + 1 > b->cap) {
		size_t cap = b->cap ? b->cap : 4096;
		while (cap < b->n + n + 1) cap *= 2;
		unsigned char *nb = realloc(b->b, cap);
		if (!nb) { b->err = 1; return; }
		b->b = nb;
		b->cap = cap;
	}
	memcpy(b->b + b->n, s, n);
	b->n += n;
	b->b[b->n] = 0;
}

void pb_puts(PdfBuf *b, const char *s) { pb_put(b, s, strlen(s)); }

void pb_printf(PdfBuf *b, const char *fmt, ...)
{
	char tmp[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	if (n < 0) return;
	if ((size_t)n < sizeof tmp) { pb_put(b, tmp, (size_t)n); return; }
	char *big = malloc((size_t)n + 1);
	if (!big) { b->err = 1; return; }
	va_start(ap, fmt);
	vsnprintf(big, (size_t)n + 1, fmt, ap);
	va_end(ap);
	pb_put(b, big, (size_t)n);
	free(big);
}

/* 數字：不用科學記號，小數最多 6 位、去掉後面的 0 */
void pb_num(PdfBuf *b, double v)
{
	if (v != v || v > 1e12 || v < -1e12) v = 0;
	if (v == (long long)v) { pb_printf(b, "%lld", (long long)v); return; }
	char t[64];
	snprintf(t, sizeof t, "%.6f", v);
	char *e = t + strlen(t) - 1;
	while (e > t && *e == '0') *e-- = 0;
	if (*e == '.') *e = 0;
	if (!strcmp(t, "-0")) strcpy(t, "0");
	pb_puts(b, t);
}

void pb_free(PdfBuf *b) { free(b->b); memset(b, 0, sizeof *b); }

unsigned char *pdf_deflate(const unsigned char *in, size_t n, size_t *outn)
{
	uLongf cap = compressBound((uLong)n);
	unsigned char *out = malloc(cap ? cap : 1);
	if (!out) return NULL;
	if (compress2(out, &cap, in, (uLong)n, 6) != Z_OK) { free(out); return NULL; }
	*outn = cap;
	return out;
}

/* ------------------------------------------------------------------ */
/* 產生物件                                                            */
/* ------------------------------------------------------------------ */

PObj *pdf_ref(PdfArena *ar, int num)
{
	PObj *o = pdf_new(ar, PO_REF);
	o->u.ref.num = num;
	return o;
}

PObj *pdf_new_str(PdfArena *ar, const void *s, int n)
{
	PObj *o = pdf_new(ar, PO_STR);
	o->u.s.s = pa_strndup(ar, s, (size_t)n);
	o->u.s.n = n;
	return o;
}

PObj *pdf_new_text(PdfArena *ar, const char *utf8)
{
	const unsigned char *s = (const unsigned char *)utf8;
	int ascii = 1;
	for (const unsigned char *c = s; *c; c++) if (*c >= 0x80) ascii = 0;
	if (ascii) return pdf_new_str(ar, utf8, (int)strlen(utf8));
	/* UTF-16BE，前面加 BOM */
	size_t n = strlen(utf8);
	unsigned char *u = malloc(n * 4 + 2);
	if (!u) return pdf_new_str(ar, "", 0);
	int k = 0;
	u[k++] = 0xfe; u[k++] = 0xff;
	while (*s) {
		unsigned c;
		if (*s < 0x80) c = *s++;
		else if ((*s & 0xe0) == 0xc0 && s[1]) { c = (unsigned)(*s & 31) << 6 | (s[1] & 63); s += 2; }
		else if ((*s & 0xf0) == 0xe0 && s[1] && s[2]) { c = (unsigned)(*s & 15) << 12 | (unsigned)(s[1] & 63) << 6 | (s[2] & 63); s += 3; }
		else if ((*s & 0xf8) == 0xf0 && s[1] && s[2] && s[3]) { c = (unsigned)(*s & 7) << 18 | (unsigned)(s[1] & 63) << 12 | (unsigned)(s[2] & 63) << 6 | (s[3] & 63); s += 4; }
		else { c = 0xfffd; s++; }
		if (c >= 0x10000) {
			c -= 0x10000;
			unsigned hi = 0xd800 + (c >> 10), lo = 0xdc00 + (c & 0x3ff);
			u[k++] = (unsigned char)(hi >> 8); u[k++] = (unsigned char)hi;
			u[k++] = (unsigned char)(lo >> 8); u[k++] = (unsigned char)lo;
		} else { u[k++] = (unsigned char)(c >> 8); u[k++] = (unsigned char)c; }
	}
	PObj *o = pdf_new_str(ar, u, k);
	free(u);
	return o;
}

PObj *pdf_new_date(PdfArena *ar, time_t t)
{
	struct tm tm;
	localtime_r(&t, &tm);
	long off = tm.tm_gmtoff / 60;
	char b[64];
	if (off == 0) snprintf(b, sizeof b, "D:%04d%02d%02d%02d%02d%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
	else snprintf(b, sizeof b, "D:%04d%02d%02d%02d%02d%02d%c%02ld'%02ld'", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
	              off < 0 ? '-' : '+', labs(off) / 60, labs(off) % 60);
	return pdf_new_str(ar, b, (int)strlen(b));
}

PObj *pdf_new_nums(PdfArena *ar, const double *v, int n)
{
	PObj *a = pdf_new(ar, PO_ARRAY);
	for (int i = 0; i < n; i++) pdf_array_push(ar, a, pdf_new_num(ar, v[i]));
	return a;
}

static PObj *copy_rec(PdfArena *ar, PObj *o, int depth)
{
	if (!o || depth > MAXDEPTH) return &pdf_null;
	PObj *r = o;
	if (o->t == PO_ARRAY) {
		r = pdf_new(ar, PO_ARRAY);
		for (int i = 0; i < o->u.a.n; i++) pdf_array_push(ar, r, copy_rec(ar, o->u.a.v[i], depth + 1));
	} else if (o->t == PO_DICT) {
		r = pdf_new(ar, PO_DICT);
		for (int i = 0; i < o->u.d.n; i++) pdf_dict_put(ar, r, pa_strndup(ar, o->u.d.kv[i].k, strlen(o->u.d.kv[i].k)), copy_rec(ar, o->u.d.kv[i].v, depth + 1));
	} else if (o->t == PO_STREAM) {
		r = pdf_new(ar, PO_STREAM);
		r->u.stm = o->u.stm;
		r->u.stm.dict = copy_rec(ar, o->u.stm.dict, depth + 1);
	}
	return r;
}

/* 容器（字典、陣列、串流的字典）整個複製一份，葉子（字串、名稱、數字）共用 */
PObj *pdf_copy(PdfArena *ar, PObj *o) { return copy_rec(ar, o, 0); }

void pdf_dict_del(PObj *d, const char *k)
{
	d = pdf_dict_of(d);
	if (!d) return;
	for (int i = 0; i < d->u.d.n; i++)
		if (!strcmp(d->u.d.kv[i].k, k)) { memmove(d->u.d.kv + i, d->u.d.kv + i + 1, (size_t)(d->u.d.n - i - 1) * sizeof *d->u.d.kv); d->u.d.n--; return; }
}

/* ------------------------------------------------------------------ */
/* 序列化                                                              */
/* ------------------------------------------------------------------ */

typedef struct { Pdf *crypt; int num, gen; } WOpt;   /* crypt：用這份文件的金鑰加密字串（NULL 不加密） */

static int regular(unsigned char c) { return c > 32 && c < 127 && !strchr("()<>[]{}/%#", c); }

static void put_name(PdfBuf *b, const char *n)
{
	pb_put(b, "/", 1);
	for (const unsigned char *s = (const unsigned char *)n; *s; s++) {
		if (regular(*s)) pb_put(b, s, 1);
		else pb_printf(b, "#%02X", *s);
	}
}

static void put_hex(PdfBuf *b, const unsigned char *s, size_t n)
{
	static const char hx[] = "0123456789ABCDEF";
	pb_put(b, "<", 1);
	char t[128];
	size_t k = 0;
	for (size_t i = 0; i < n; i++) {
		t[k++] = hx[s[i] >> 4];
		t[k++] = hx[s[i] & 15];
		if (k == sizeof t) { pb_put(b, t, k); k = 0; }
	}
	pb_put(b, t, k);
	pb_put(b, ">", 1);
}

static void put_str(PdfBuf *b, const unsigned char *s, size_t n)
{
	size_t bin = 0;
	for (size_t i = 0; i < n; i++) if (s[i] < 32 || s[i] > 126) bin++;
	if (bin * 4 > n) { put_hex(b, s, n); return; }
	pb_put(b, "(", 1);
	for (size_t i = 0; i < n; i++) {
		unsigned char c = s[i];
		if (c == '(' || c == ')' || c == '\\') { char e[2] = { '\\', (char)c }; pb_put(b, e, 2); }
		else if (c == '\n') pb_puts(b, "\\n");
		else if (c == '\r') pb_puts(b, "\\r");
		else if (c < 32 || c > 126) pb_printf(b, "\\%03o", c);
		else pb_put(b, &c, 1);
	}
	pb_put(b, ")", 1);
}

static void put_obj(PdfBuf *b, PObj *o, const WOpt *w, int depth)
{
	if (!o || depth > MAXDEPTH) { pb_puts(b, "null"); return; }
	switch (o->t) {
	case PO_BOOL: pb_puts(b, o->u.b ? "true" : "false"); break;
	case PO_INT: pb_printf(b, "%lld", o->u.i); break;
	case PO_REAL: pb_num(b, o->u.r); break;
	case PO_NAME: put_name(b, o->u.s.s); break;
	case PO_STR: {
		size_t en;
		unsigned char *e = w && w->crypt ? pdf_encrypt_bytes(w->crypt, 0, w->num, w->gen, (const unsigned char *)o->u.s.s, (size_t)o->u.s.n, &en) : NULL;
		if (e) { put_hex(b, e, en); free(e); }
		else put_str(b, (const unsigned char *)o->u.s.s, (size_t)o->u.s.n);
		break;
	}
	case PO_ARRAY:
		pb_put(b, "[", 1);
		for (int i = 0; i < o->u.a.n; i++) {
			if (i) pb_put(b, " ", 1);
			put_obj(b, o->u.a.v[i], w, depth + 1);
		}
		pb_put(b, "]", 1);
		break;
	case PO_DICT: case PO_STREAM: {
		PObj *d = pdf_dict_of(o);
		int sig = pdf_dict_raw(d, "ByteRange")->t == PO_ARRAY;   /* 簽章的 /Contents 不加密 */
		WOpt plain = { NULL, 0, 0 };
		pb_put(b, "<<", 2);
		for (int i = 0; i < d->u.d.n; i++) {
			PObj *v = d->u.d.kv[i].v;
			if (!v || v->t == PO_NULL) continue;
			put_name(b, d->u.d.kv[i].k);
			pb_put(b, " ", 1);
			put_obj(b, v, sig && !strcmp(d->u.d.kv[i].k, "Contents") ? &plain : w, depth + 1);
			if (i + 1 < d->u.d.n) pb_put(b, " ", 1);
		}
		pb_put(b, ">>", 2);
		break;
	}
	case PO_REF: pb_printf(b, "%d %d R", o->u.ref.num, o->u.ref.gen); break;
	default: pb_puts(b, "null"); break;
	}
}

void pdf_write_obj(PdfBuf *b, PObj *o) { put_obj(b, o, NULL, 0); }

/* 串流：dict（/Length 改成實際長度）＋ data（已經編碼、還沒加密）；skip_crypt = 這個串流不加密 */
static void put_stream(PdfBuf *b, PObj *dict, const unsigned char *data, size_t n, const WOpt *w, int skip_crypt)
{
	size_t en = n;
	unsigned char *enc = w && w->crypt && !skip_crypt ? pdf_encrypt_bytes(w->crypt, 1, w->num, w->gen, data, n, &en) : NULL;
	if (!enc) en = n;
	PdfArena ar = { 0 };
	PObj *d = pdf_new(&ar, PO_DICT);
	for (int i = 0; i < dict->u.d.n; i++)
		if (strcmp(dict->u.d.kv[i].k, "Length")) pdf_dict_put(&ar, d, dict->u.d.kv[i].k, dict->u.d.kv[i].v);
	PObj len = { .t = PO_INT, .u.i = (long long)en };
	pdf_dict_put(&ar, d, "Length", &len);
	put_obj(b, d, w, 0);
	pa_free(&ar);
	pb_puts(b, "\nstream\n");
	pb_put(b, enc ? enc : data, en);
	pb_puts(b, "\nendstream");
	free(enc);
}

/* ------------------------------------------------------------------ */
/* 附加更新                                                            */
/* ------------------------------------------------------------------ */

typedef struct { int num, gen; PObj *o; } EObj;
struct PdfEdit {
	Pdf *p;
	PdfArena ar;
	EObj *v;
	int n, cap, next;
};

PdfEdit *pdf_edit_new(Pdf *p)
{
	PdfEdit *e = calloc(1, sizeof *e);
	if (!e) return NULL;
	e->p = p;
	long long size = pdf_int(pdf_dict_raw(p->trailer, "Size"), 0);
	e->next = p->nxref > 1 ? p->nxref : 1;
	if (size > e->next && size < 10000000) e->next = (int)size;
	return e;
}

PdfArena *pdf_edit_arena(PdfEdit *e) { return &e->ar; }
Pdf *pdf_edit_doc(PdfEdit *e) { return e->p; }
int pdf_edit_count(PdfEdit *e) { return e->n; }

static EObj *edit_find(PdfEdit *e, int num)
{
	for (int i = e->n - 1; i >= 0; i--) if (e->v[i].num == num) return &e->v[i];
	return NULL;
}

static EObj *edit_put(PdfEdit *e, int num, int gen, PObj *o)
{
	EObj *x = edit_find(e, num);
	if (x) { x->o = o; return x; }
	if (e->n == e->cap) {
		int cap = e->cap ? e->cap * 2 : 64;
		EObj *nv = realloc(e->v, (size_t)cap * sizeof *nv);
		if (!nv) return NULL;
		e->v = nv;
		e->cap = cap;
	}
	e->v[e->n] = (EObj){ num, gen, o };
	return &e->v[e->n++];
}

PObj *pdf_edit_obj(PdfEdit *e, int num)
{
	EObj *x = edit_find(e, num);
	if (x) return x->o;
	if (num <= 0 || num >= e->p->nxref) return &pdf_null;
	PObj *o = pdf_load(e->p, num);
	if (o->t == PO_NULL) return &pdf_null;
	PObj *c = pdf_copy(&e->ar, o);
	int gen = e->p->xref[num].type == 1 ? e->p->xref[num].gen : 0;
	edit_put(e, num, gen, c);
	return c;
}

PObj *pdf_edit_page(PdfEdit *e, int page)
{
	if (page < 0 || page >= e->p->npages || e->p->pages[page].num <= 0) return NULL;
	PObj *d = pdf_edit_obj(e, e->p->pages[page].num);
	return d->t == PO_DICT ? d : NULL;
}

int pdf_edit_add(PdfEdit *e, PObj *o)
{
	int num = e->next++;
	edit_put(e, num, 0, o);
	return num;
}

int pdf_edit_stream(PdfEdit *e, PObj *dict, const void *data, size_t n, int compress)
{
	PObj *s = pdf_new(&e->ar, PO_STREAM);
	unsigned char *z = NULL;
	size_t zn = n;
	if (compress && n > 32 && (z = pdf_deflate(data, n, &zn))) pdf_dict_put(&e->ar, dict, "Filter", pdf_new_name(&e->ar, "FlateDecode"));
	unsigned char *mem = pa_alloc(&e->ar, zn + 1);
	if (mem && zn) memcpy(mem, z ? z : data, zn);
	free(z);
	s->u.stm.dict = dict;
	s->u.stm.mem = mem;
	s->u.stm.len = mem ? zn : 0;
	int num = pdf_edit_add(e, s);
	s->u.stm.num = num;
	return num;
}

/* 改掉已經有的串流的內容 */
void pdf_edit_set_stream(PdfEdit *e, int num, PObj *dict, const void *data, size_t n, int compress)
{
	PObj *s = pdf_new(&e->ar, PO_STREAM);
	unsigned char *z = NULL;
	size_t zn = n;
	pdf_dict_del(dict, "Filter");
	pdf_dict_del(dict, "DecodeParms");
	if (compress && n > 32 && (z = pdf_deflate(data, n, &zn))) pdf_dict_put(&e->ar, dict, "Filter", pdf_new_name(&e->ar, "FlateDecode"));
	unsigned char *mem = pa_alloc(&e->ar, zn + 1);
	if (mem && zn) memcpy(mem, z ? z : data, zn);
	free(z);
	s->u.stm.dict = dict;
	s->u.stm.mem = mem;
	s->u.stm.len = mem ? zn : 0;
	s->u.stm.num = num;
	int gen = num < e->p->nxref && e->p->xref[num].type == 1 ? e->p->xref[num].gen : 0;
	edit_put(e, num, gen, s);
}

static int by_num(const void *a, const void *b) { return ((const EObj *)a)->num - ((const EObj *)b)->num; }

/* 寫一個間接物件（串流的資料從 src 拿，只解密不解壓縮） */
static void put_indirect(PdfBuf *b, Pdf *src, int num, int gen, PObj *o, Pdf *crypt)
{
	WOpt w = { crypt, num, gen };
	if (crypt && num == pdf_crypt_enc_num(crypt)) w.crypt = NULL;
	pb_printf(b, "%d %d obj\n", num, gen);
	if (o->t == PO_STREAM) {
		size_t n = 0;
		unsigned char *data = NULL;
		if (o->u.stm.mem) n = o->u.stm.len;
		else data = pdf_stream_raw(src, o, &n);
		int skip = w.crypt && pdf_crypt_skip_stream(w.crypt, o->u.stm.dict);
		put_stream(b, o->u.stm.dict, o->u.stm.mem ? o->u.stm.mem : data ? data : (const unsigned char *)"", data || o->u.stm.mem ? n : 0, &w, skip);
		free(data);
	} else put_obj(b, o, &w, 0);
	pb_puts(b, "\nendobj\n");
}

static int byte_width(long long v)
{
	int w = 1;
	while (w < 8 && v >> (8 * w)) w++;
	return w;
}

unsigned char *pdf_edit_save(PdfEdit *e, size_t *len, char *err, size_t en)
{
	Pdf *p = e->p;
	if (p->repaired || p->startxref <= 0 || (size_t)p->startxref >= p->len) {
		snprintf(err, en, "檔案的結構有損壞，不能用附加的方式存檔");
		return NULL;
	}
	PObj *ir = pdf_dict_raw(p->trailer, "Info");
	if (ir->t == PO_REF && e->n) {
		PObj *info = pdf_edit_obj(e, ir->u.ref.num);
		if (info->t == PO_DICT) pdf_dict_put(&e->ar, info, "ModDate", pdf_new_date(&e->ar, time(NULL)));
	}
	PdfBuf b = { 0 };
	pb_put(&b, p->data, p->len);
	if (p->len && p->data[p->len - 1] != '\n' && p->data[p->len - 1] != '\r') pb_puts(&b, "\n");
	int use_stream = p->xref_stream;
	int xnum = use_stream ? e->next++ : 0;
	qsort(e->v, (size_t)e->n, sizeof *e->v, by_num);
	long long *offs = calloc((size_t)e->n + 1, sizeof *offs);
	if (!offs) { pb_free(&b); snprintf(err, en, "記憶體不足"); return NULL; }
	for (int i = 0; i < e->n; i++) {
		offs[i] = (long long)b.n;
		put_indirect(&b, p, e->v[i].num, e->v[i].gen, e->v[i].o, p->crypt ? p : NULL);
	}
	int size = e->next;
	if (p->nxref > size) size = p->nxref;
	long long tsize = pdf_int(pdf_dict_raw(p->trailer, "Size"), 0);
	if (tsize > size && tsize < 10000000) size = (int)tsize;
	PdfArena ar = { 0 };
	PObj *tr = pdf_new(&ar, PO_DICT);
	const char *keep[] = { "Root", "Info", "ID", "Encrypt" };
	for (int i = 0; i < 4; i++) {
		PObj *v = pdf_dict_raw(p->trailer, keep[i]);
		if (v->t != PO_NULL) pdf_dict_put(&ar, tr, keep[i], v);
	}
	pdf_dict_put(&ar, tr, "Prev", pdf_new_num(&ar, (double)p->startxref));
	long long xoff = (long long)b.n;
	if (!use_stream) {
		pb_puts(&b, "xref\n");
		for (int i = 0; i < e->n;) {
			int j = i;
			while (j + 1 < e->n && e->v[j + 1].num == e->v[j].num + 1) j++;
			pb_printf(&b, "%d %d\n", e->v[i].num, j - i + 1);
			for (int k = i; k <= j; k++) pb_printf(&b, "%010lld %05d n \n", offs[k], e->v[k].gen);
			i = j + 1;
		}
		pdf_dict_put(&ar, tr, "Size", pdf_new_num(&ar, size));
		pb_puts(&b, "trailer\n");
		put_obj(&b, tr, NULL, 0);
		pb_puts(&b, "\n");
	} else {
		/* xref stream：自己也列進去 */
		if (xnum + 1 > size) size = xnum + 1;
		int wo = byte_width(xoff > 0xffffffffLL ? xoff : 0xffffffffLL), wg = 2;
		PdfBuf x = { 0 };
		PObj *idx = pdf_new(&ar, PO_ARRAY);
		for (int i = 0; i <= e->n;) {
			int j = i;
			int ni = i < e->n ? e->v[i].num : xnum;
			while (j + 1 <= e->n && (j + 1 < e->n ? e->v[j + 1].num : xnum) == (j < e->n ? e->v[j].num : xnum) + 1) j++;
			pdf_array_push(&ar, idx, pdf_new_num(&ar, ni));
			pdf_array_push(&ar, idx, pdf_new_num(&ar, j - i + 1));
			for (int k = i; k <= j; k++) {
				long long off = k < e->n ? offs[k] : xoff;
				int gen = k < e->n ? e->v[k].gen : 0;
				unsigned char row[16];
				row[0] = 1;
				for (int q = 0; q < wo; q++) row[1 + q] = (unsigned char)(off >> (8 * (wo - 1 - q)));
				row[1 + wo] = (unsigned char)(gen >> 8);
				row[2 + wo] = (unsigned char)gen;
				pb_put(&x, row, (size_t)(1 + wo + wg));
			}
			i = j + 1;
		}
		pdf_dict_put(&ar, tr, "Type", pdf_new_name(&ar, "XRef"));
		pdf_dict_put(&ar, tr, "Size", pdf_new_num(&ar, size));
		pdf_dict_put(&ar, tr, "Index", idx);
		double wv[3] = { 1, wo, wg };
		pdf_dict_put(&ar, tr, "W", pdf_new_nums(&ar, wv, 3));
		size_t zn;
		unsigned char *z = pdf_deflate(x.b ? x.b : (unsigned char *)"", x.n, &zn);
		if (z) pdf_dict_put(&ar, tr, "Filter", pdf_new_name(&ar, "FlateDecode"));
		pb_printf(&b, "%d 0 obj\n", xnum);
		put_stream(&b, tr, z ? z : x.b, z ? zn : x.n, NULL, 1);
		pb_puts(&b, "\nendobj\n");
		free(z);
		pb_free(&x);
	}
	pb_printf(&b, "startxref\n%lld\n%%%%EOF\n", xoff);
	pa_free(&ar);
	free(offs);
	if (b.err) { pb_free(&b); snprintf(err, en, "記憶體不足"); return NULL; }
	*len = b.n;
	return b.b;
}

void pdf_edit_free(PdfEdit *e)
{
	if (!e) return;
	pa_free(&e->ar);
	free(e->v);
	free(e);
}

/* ------------------------------------------------------------------ */
/* 重新組合                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
	Pdf *p;
	int *map;                        /* 舊編號 → 新編號（0 還沒有、-1 不要） */
	int *pagenew;                    /* 第幾頁 → 新的頁面物件（0 = 沒挑到） */
	int *pageidx;                    /* 舊編號 → 第幾頁 + 1（不是頁面 0） */
} Src;

typedef struct { int s, old, num; } QItem;

typedef struct {
	PdfBuf out;
	PdfArena ar;
	Src *src;
	int nsrc;
	Pdf *crypt;                      /* 輸出用的加密（沿用 base 的） */
	int enc_new;
	int next;
	long long *off;
	int *stm, *idx;
	unsigned char *type;
	int cap;
	QItem *q;
	int qn, qcap, qh;
	PdfBuf osh, osb;                 /* 目前的物件串流：表頭（編號 位置）、內容 */
	int os_nums[100], os_count;
	char *err;
	size_t en;
} Comp;

static int comp_grow(Comp *c, int num)
{
	if (num < c->cap) return 0;
	int cap = c->cap ? c->cap : 256;
	while (cap <= num) cap *= 2;
	long long *no = realloc(c->off, (size_t)cap * sizeof *no);
	if (no) c->off = no;
	int *ns = realloc(c->stm, (size_t)cap * sizeof *ns);
	if (ns) c->stm = ns;
	int *ni = realloc(c->idx, (size_t)cap * sizeof *ni);
	if (ni) c->idx = ni;
	unsigned char *nt = realloc(c->type, (size_t)cap);
	if (nt) c->type = nt;
	if (!no || !ns || !ni || !nt) return -1;
	memset(c->type + c->cap, 0, (size_t)(cap - c->cap));
	c->cap = cap;
	return 0;
}

static int comp_new(Comp *c)
{
	int n = c->next++;
	comp_grow(c, n);
	return n;
}

static int src_of(Comp *c, Pdf *p)
{
	for (int i = 0; i < c->nsrc; i++) if (c->src[i].p == p) return i;
	Src *ns = realloc(c->src, (size_t)(c->nsrc + 1) * sizeof *ns);
	if (!ns) return -1;
	c->src = ns;
	Src *s = &c->src[c->nsrc];
	memset(s, 0, sizeof *s);
	s->p = p;
	s->map = calloc((size_t)p->nxref + 1, sizeof *s->map);
	s->pagenew = calloc((size_t)p->npages + 1, sizeof *s->pagenew);
	s->pageidx = calloc((size_t)p->nxref + 1, sizeof *s->pageidx);
	if (!s->map || !s->pagenew || !s->pageidx) { free(s->map); free(s->pagenew); free(s->pageidx); return -1; }
	for (int i = 0; i < p->npages; i++) if (p->pages[i].num > 0 && p->pages[i].num < p->nxref && !s->pageidx[p->pages[i].num]) s->pageidx[p->pages[i].num] = i + 1;
	if (p->crypt) {
		int en = pdf_crypt_enc_num(p);
		if (en > 0 && en < p->nxref) s->map[en] = -1;   /* 來源的加密字典不複製（輸出另外處理） */
	}
	return c->nsrc++;
}

static PObj *xf(Comp *c, int s, PObj *o, int depth);

/* 這個欄位（或它的 widget）是不是已經簽過的簽章欄位 */
static int signed_sig(Pdf *p, PObj *f)
{
	for (int d = 0; d < 16 && f->t == PO_DICT; d++) {
		PObj *ft = pdf_get(p, f, "FT");
		if (ft->t != PO_NULL) return pdf_is_name(ft, "Sig") && pdf_get(p, f, "V")->t == PO_DICT;
		f = pdf_get(p, f, "Parent");
	}
	return 0;
}

static PObj *xf_ref(Comp *c, int s, int num)
{
	Src *S = &c->src[s];
	if (num <= 0 || num >= S->p->nxref) return &pdf_null;
	if (S->pageidx[num]) {
		int n = S->pagenew[S->pageidx[num] - 1];
		return n ? pdf_ref(&c->ar, n) : &pdf_null;
	}
	if (!S->map[num]) {
		PObj *t = pdf_load(S->p, num);
		if (t->t == PO_NULL || (t->t == PO_DICT && pdf_is_name(pdf_dict_raw(t, "Type"), "Pages"))) S->map[num] = -1;
		else {
			S->map[num] = comp_new(c);
			if (c->qn == c->qcap) {
				int cap = c->qcap ? c->qcap * 2 : 256;
				QItem *nq = realloc(c->q, (size_t)cap * sizeof *nq);
				if (!nq) { S->map[num] = -1; return &pdf_null; }
				c->q = nq;
				c->qcap = cap;
			}
			c->q[c->qn++] = (QItem){ s, num, S->map[num] };
		}
	}
	return S->map[num] < 0 ? &pdf_null : pdf_ref(&c->ar, S->map[num]);
}

static PObj *xf(Comp *c, int s, PObj *o, int depth)
{
	if (!o || depth > MAXDEPTH) return &pdf_null;
	switch (o->t) {
	case PO_REF: return xf_ref(c, s, o->u.ref.num);
	case PO_ARRAY: {
		PObj *a = pdf_new(&c->ar, PO_ARRAY);
		for (int i = 0; i < o->u.a.n; i++) pdf_array_push(&c->ar, a, xf(c, s, o->u.a.v[i], depth + 1));
		return a;
	}
	case PO_DICT: {
		PObj *d = pdf_new(&c->ar, PO_DICT);
		int signed_field = signed_sig(c->src[s].p, o);
		for (int i = 0; i < o->u.d.n; i++) {
			/* 已經簽好的簽章欄位：重新組合之後簽章不可能再有效，拿掉簽章與外觀，變回空白欄位 */
			if (signed_field && (!strcmp(o->u.d.kv[i].k, "V") || !strcmp(o->u.d.kv[i].k, "AP"))) continue;
			PObj *v = xf(c, s, o->u.d.kv[i].v, depth + 1);
			if (v->t != PO_NULL) pdf_dict_put(&c->ar, d, o->u.d.kv[i].k, v);
		}
		return d;
	}
	default: return o;
	}
}

static void flush_objstm(Comp *c)
{
	if (!c->os_count) return;
	int sn = comp_new(c);
	PdfBuf all = { 0 };
	pb_put(&all, c->osh.b, c->osh.n);
	pb_put(&all, c->osb.b, c->osb.n);
	PdfArena ar = { 0 };
	PObj *d = pdf_new(&ar, PO_DICT);
	pdf_dict_put(&ar, d, "Type", pdf_new_name(&ar, "ObjStm"));
	pdf_dict_put(&ar, d, "N", pdf_new_num(&ar, c->os_count));
	pdf_dict_put(&ar, d, "First", pdf_new_num(&ar, (double)c->osh.n));
	size_t zn;
	unsigned char *z = pdf_deflate(all.b, all.n, &zn);
	if (z) pdf_dict_put(&ar, d, "Filter", pdf_new_name(&ar, "FlateDecode"));
	comp_grow(c, sn);
	c->off[sn] = (long long)c->out.n;
	c->type[sn] = 1;
	pb_printf(&c->out, "%d 0 obj\n", sn);
	WOpt w = { c->crypt, sn, 0 };
	put_stream(&c->out, d, z ? z : all.b, z ? zn : all.n, &w, 0);
	pb_puts(&c->out, "\nendobj\n");
	free(z);
	pa_free(&ar);
	pb_free(&all);
	for (int i = 0; i < c->os_count; i++) {
		int n = c->os_nums[i];
		comp_grow(c, n);
		c->type[n] = 2;
		c->stm[n] = sn;
		c->idx[n] = i;
	}
	c->os_count = 0;
	c->osh.n = c->osb.n = 0;
}

/* 一般物件放進物件串流（裡面的字串不用個別加密，整個串流會加密） */
static void emit(Comp *c, int num, PObj *o)
{
	if (c->os_count == (int)(sizeof c->os_nums / sizeof c->os_nums[0])) flush_objstm(c);
	pb_printf(&c->osh, "%d %zu ", num, c->osb.n);
	put_obj(&c->osb, o, NULL, 0);
	pb_put(&c->osb, "\n", 1);
	c->os_nums[c->os_count++] = num;
}

/* 直接寫在檔案裡的物件（串流、加密字典） */
static void emit_direct(Comp *c, int num, PObj *o, const unsigned char *data, size_t n, int plain, int skip_crypt)
{
	comp_grow(c, num);
	c->off[num] = (long long)c->out.n;
	c->type[num] = 1;
	pb_printf(&c->out, "%d 0 obj\n", num);
	WOpt w = { plain ? NULL : c->crypt, num, 0 };
	if (data) put_stream(&c->out, o, data, n, &w, skip_crypt);
	else put_obj(&c->out, o, &w, 0);
	pb_puts(&c->out, "\nendobj\n");
}

/* 串流的字典：/Type、/Filter、/DecodeParms 換成直接物件（之後判斷要不要加密時不用解參照） */
static PObj *xf_stream_dict(Comp *c, int s, PObj *dict)
{
	Pdf *p = c->src[s].p;
	PObj *d = xf(c, s, dict, 0);
	const char *keys[] = { "Type", "Filter", "DecodeParms" };
	for (int i = 0; i < 3; i++) {
		PObj *raw = pdf_dict_raw(dict, keys[i]);
		if (raw->t == PO_REF) pdf_dict_put(&c->ar, d, keys[i], pdf_copy(&c->ar, pdf_resolve(p, raw)));
	}
	return d;
}

static void drain(Comp *c)
{
	while (c->qh < c->qn) {
		QItem it = c->q[c->qh++];
		Pdf *p = c->src[it.s].p;
		PObj *o = pdf_load(p, it.old);
		if (o->t == PO_STREAM) {
			PObj *d = xf_stream_dict(c, it.s, o->u.stm.dict);
			size_t n = 0;
			unsigned char *data = pdf_stream_raw(p, o, &n);
			int skip = c->crypt && pdf_crypt_skip_stream(c->crypt, d);
			emit_direct(c, it.num, d, data ? data : (unsigned char *)"", data ? n : 0, 0, skip);
			free(data);
		} else emit(c, it.num, xf(c, it.s, o, 0));
	}
}

/* 頁面從上層繼承的欄位（原始值，可能是參照） */
static PObj *inherited(Pdf *p, PObj *page, const char *key)
{
	PObj *n = page;
	for (int i = 0; i < 64 && n->t == PO_DICT; i++) {
		PObj *v = pdf_dict_raw(n, key);
		if (v->t != PO_NULL) return v;
		n = pdf_get(p, n, "Parent");
	}
	return &pdf_null;
}

/* 書籤（合併時重新產生）：PdfOutline → 物件 */
static int outline_items(Comp *c, int s, PdfOutline *o, int parent, int *first, int *last, int depth)
{
	int count = 0, prev = 0;
	*first = *last = 0;
	PObj *prevd = NULL;
	for (; o && depth < 30; o = o->next) {
		int pn = s >= 0 && o->page >= 0 && o->page < c->src[s].p->npages ? c->src[s].pagenew[o->page] : 0;
		int kf = 0, kl = 0;
		int num = comp_new(c);
		int kids = outline_items(c, s, o->kids, num, &kf, &kl, depth + 1);
		if (!pn && !o->uri && !kids) { continue; }   /* 頁面被刪掉了：書籤也不要（號碼空著不寫） */
		PObj *d = pdf_new(&c->ar, PO_DICT);
		pdf_dict_put(&c->ar, d, "Title", pdf_new_text(&c->ar, o->title ? o->title : ""));
		pdf_dict_put(&c->ar, d, "Parent", pdf_ref(&c->ar, parent));
		if (pn) {
			PObj *dest = pdf_new(&c->ar, PO_ARRAY);
			pdf_array_push(&c->ar, dest, pdf_ref(&c->ar, pn));
			pdf_array_push(&c->ar, dest, pdf_new_name(&c->ar, "XYZ"));
			pdf_array_push(&c->ar, dest, &pdf_null);
			pdf_array_push(&c->ar, dest, o->y >= 0 ? pdf_new_num(&c->ar, o->y) : &pdf_null);
			pdf_array_push(&c->ar, dest, &pdf_null);
			pdf_dict_put(&c->ar, d, "Dest", dest);
		} else if (o->uri) {
			PObj *a = pdf_new(&c->ar, PO_DICT);
			pdf_dict_put(&c->ar, a, "S", pdf_new_name(&c->ar, "URI"));
			pdf_dict_put(&c->ar, a, "URI", pdf_new_str(&c->ar, o->uri, (int)strlen(o->uri)));
			pdf_dict_put(&c->ar, d, "A", a);
		}
		if (kids) {
			pdf_dict_put(&c->ar, d, "First", pdf_ref(&c->ar, kf));
			pdf_dict_put(&c->ar, d, "Last", pdf_ref(&c->ar, kl));
			pdf_dict_put(&c->ar, d, "Count", pdf_new_num(&c->ar, o->open ? kids : -kids));
		}
		if (prev) {
			pdf_dict_put(&c->ar, d, "Prev", pdf_ref(&c->ar, prev));
			pdf_dict_put(&c->ar, prevd, "Next", pdf_ref(&c->ar, num));
			emit(c, prev, prevd);
		}
		if (!*first) *first = num;
		*last = num;
		prev = num;
		prevd = d;
		count++;
		if (o->open) count += kids;
	}
	if (prevd) emit(c, prev, prevd);
	return count;
}

static void random_id(unsigned char id[16])
{
	if (RAND_bytes(id, 16) != 1) for (int i = 0; i < 16; i++) id[i] = (unsigned char)rand();
}

unsigned char *pdf_compose(const PdfPick *pk, int n, const PdfComposeOpts *o, size_t *len, char *err, size_t en)
{
	Comp c = { 0 };
	c.err = err;
	c.en = en;
	c.next = 1;
	Pdf *base = o ? o->base : NULL;
	if (base && base->crypt) c.crypt = base;
	comp_grow(&c, 64);
	pb_puts(&c.out, "%PDF-1.7\n%\xe2\xe3\xcf\xd3\n");
	int cat = comp_new(&c), pages = comp_new(&c);
	int bs = base ? src_of(&c, base) : -1;
	int *pnum = calloc((size_t)n + 1, sizeof *pnum);
	int *ps = calloc((size_t)n + 1, sizeof *ps);
	if (!pnum || !ps) { snprintf(err, en, "記憶體不足"); free(pnum); free(ps); pb_free(&c.out); return NULL; }
	for (int i = 0; i < n; i++) {
		pnum[i] = comp_new(&c);
		ps[i] = pk[i].src ? src_of(&c, pk[i].src) : -1;
		if (ps[i] >= 0 && pk[i].page >= 0 && pk[i].page < pk[i].src->npages) {
			Src *S = &c.src[ps[i]];
			if (!S->pagenew[pk[i].page]) S->pagenew[pk[i].page] = pnum[i];
		}
	}
	/* 加密字典：照抄（裡面的字串本來就不加密） */
	if (c.crypt) {
		c.enc_new = comp_new(&c);
		PObj *encd = pdf_get(base, base->trailer, "Encrypt");
		emit_direct(&c, c.enc_new, pdf_copy(&c.ar, encd), NULL, 0, 1, 1);
	}
	/* 頁面 */
	PObj *kids = pdf_new(&c.ar, PO_ARRAY);
	for (int i = 0; i < n; i++) {
		PObj *d = pdf_new(&c.ar, PO_DICT);
		int rot = pk[i].rotate;
		if (ps[i] < 0 || pk[i].page < 0 || pk[i].page >= pk[i].src->npages) {
			/* 空白頁 */
			double box[4] = { 0, 0, pk[i].w > 0 ? pk[i].w : 595.276, pk[i].h > 0 ? pk[i].h : 841.89 };
			pdf_dict_put(&c.ar, d, "Type", pdf_new_name(&c.ar, "Page"));
			pdf_dict_put(&c.ar, d, "MediaBox", pdf_new_nums(&c.ar, box, 4));
			pdf_dict_put(&c.ar, d, "Resources", pdf_new(&c.ar, PO_DICT));
		} else {
			Pdf *p = pk[i].src;
			PdfPage *pg = &p->pages[pk[i].page];
			PObj *pd = pg->dict;
			for (int k = 0; k < pd->u.d.n; k++) {
				const char *key = pd->u.d.kv[k].k;
				if (!strcmp(key, "Parent") || !strcmp(key, "StructParents") || !strcmp(key, "B") || !strcmp(key, "Rotate")) continue;
				PObj *v = xf(&c, ps[i], pd->u.d.kv[k].v, 0);
				if (v->t != PO_NULL) pdf_dict_put(&c.ar, d, key, v);
			}
			if (pdf_dict_raw(d, "Resources")->t == PO_NULL) {
				PObj *r = xf(&c, ps[i], inherited(p, pd, "Resources"), 0);
				pdf_dict_put(&c.ar, d, "Resources", r->t != PO_NULL ? r : pdf_new(&c.ar, PO_DICT));
			}
			if (pdf_dict_raw(d, "MediaBox")->t == PO_NULL) pdf_dict_put(&c.ar, d, "MediaBox", pdf_new_nums(&c.ar, pg->media, 4));
			if (pdf_dict_raw(d, "CropBox")->t == PO_NULL && inherited(p, pd, "CropBox")->t != PO_NULL) pdf_dict_put(&c.ar, d, "CropBox", pdf_new_nums(&c.ar, pg->crop, 4));
			rot += pg->rotate;
		}
		rot = ((rot % 360) + 360) % 360 / 90 * 90;
		if (rot) pdf_dict_put(&c.ar, d, "Rotate", pdf_new_num(&c.ar, rot));
		pdf_dict_put(&c.ar, d, "Parent", pdf_ref(&c.ar, pages));
		emit(&c, pnum[i], d);
		pdf_array_push(&c.ar, kids, pdf_ref(&c.ar, pnum[i]));
	}
	PObj *pt = pdf_new(&c.ar, PO_DICT);
	pdf_dict_put(&c.ar, pt, "Type", pdf_new_name(&c.ar, "Pages"));
	pdf_dict_put(&c.ar, pt, "Kids", kids);
	pdf_dict_put(&c.ar, pt, "Count", pdf_new_num(&c.ar, n));
	emit(&c, pages, pt);
	/* 目錄 */
	PObj *cd = pdf_new(&c.ar, PO_DICT);
	pdf_dict_put(&c.ar, cd, "Type", pdf_new_name(&c.ar, "Catalog"));
	pdf_dict_put(&c.ar, cd, "Pages", pdf_ref(&c.ar, pages));
	if (base) {
		const char *keep[] = { "Outlines", "Names", "Dests", "PageMode", "PageLayout", "ViewerPreferences", "Lang", "AcroForm",
		                       "OCProperties", "Metadata", "Extensions", "Collection", "OpenAction", "URI" };
		for (unsigned k = 0; k < sizeof keep / sizeof *keep; k++) {
			PObj *raw = pdf_dict_raw(base->root, keep[k]);
			if (raw->t == PO_NULL) continue;
			PObj *v = xf(&c, bs, raw, 0);
			if (!strcmp(keep[k], "OpenAction") && v->t == PO_ARRAY && (!v->u.a.n || v->u.a.v[0]->t == PO_NULL)) continue;
			if (v->t != PO_NULL) pdf_dict_put(&c.ar, cd, keep[k], v);
		}
	} else if (o && o->nsrcs > 0) {
		/* 合併：每個來源一個書籤，原本的書籤放在底下 */
		int root = comp_new(&c), first = 0, last = 0, prev = 0, count = 0;
		PObj *prevd = NULL;
		for (int k = 0; k < o->nsrcs; k++) {
			int s = src_of(&c, o->srcs[k]);
			if (s < 0) continue;
			int pn = 0;
			for (int i = 0; i < n && !pn; i++) if (pk[i].src == o->srcs[k]) pn = pnum[i];
			if (!pn) continue;
			int num = comp_new(&c), kf = 0, kl = 0;
			PdfOutline *ol = pdf_outline(o->srcs[k]);
			int kc = outline_items(&c, s, ol, num, &kf, &kl, 1);
			pdf_outline_free(ol);
			PObj *d = pdf_new(&c.ar, PO_DICT);
			pdf_dict_put(&c.ar, d, "Title", pdf_new_text(&c.ar, o->titles && o->titles[k] ? o->titles[k] : ""));
			pdf_dict_put(&c.ar, d, "Parent", pdf_ref(&c.ar, root));
			PObj *dest = pdf_new(&c.ar, PO_ARRAY);
			pdf_array_push(&c.ar, dest, pdf_ref(&c.ar, pn));
			pdf_array_push(&c.ar, dest, pdf_new_name(&c.ar, "Fit"));
			pdf_dict_put(&c.ar, d, "Dest", dest);
			if (kc) {
				pdf_dict_put(&c.ar, d, "First", pdf_ref(&c.ar, kf));
				pdf_dict_put(&c.ar, d, "Last", pdf_ref(&c.ar, kl));
				pdf_dict_put(&c.ar, d, "Count", pdf_new_num(&c.ar, -kc));
			}
			if (prev) {
				pdf_dict_put(&c.ar, d, "Prev", pdf_ref(&c.ar, prev));
				pdf_dict_put(&c.ar, prevd, "Next", pdf_ref(&c.ar, num));
				emit(&c, prev, prevd);
			}
			if (!first) first = num;
			last = num;
			prev = num;
			prevd = d;
			count++;
		}
		if (prevd) emit(&c, prev, prevd);
		if (first) {
			PObj *od = pdf_new(&c.ar, PO_DICT);
			pdf_dict_put(&c.ar, od, "Type", pdf_new_name(&c.ar, "Outlines"));
			pdf_dict_put(&c.ar, od, "First", pdf_ref(&c.ar, first));
			pdf_dict_put(&c.ar, od, "Last", pdf_ref(&c.ar, last));
			pdf_dict_put(&c.ar, od, "Count", pdf_new_num(&c.ar, count));
			emit(&c, root, od);
			pdf_dict_put(&c.ar, cd, "Outlines", pdf_ref(&c.ar, root));
			pdf_dict_put(&c.ar, cd, "PageMode", pdf_new_name(&c.ar, "UseOutlines"));
		}
	}
	emit(&c, cat, cd);
	/* 文件資訊 */
	int info = comp_new(&c);
	PObj *id = base ? pdf_get(base, base->trailer, "Info") : &pdf_null;
	PObj *idd = id->t == PO_DICT ? xf(&c, bs, id, 0) : pdf_new(&c.ar, PO_DICT);
	if (!base) {
		pdf_dict_put(&c.ar, idd, "Producer", pdf_new_str(&c.ar, "Pomelo PDF", 10));
		pdf_dict_put(&c.ar, idd, "CreationDate", pdf_new_date(&c.ar, time(NULL)));
	}
	pdf_dict_put(&c.ar, idd, "ModDate", pdf_new_date(&c.ar, time(NULL)));
	drain(&c);
	/* 文件資訊直接寫（字串要用物件自己的編號加密，不放進物件串流也可以） */
	emit(&c, info, idd);
	drain(&c);
	flush_objstm(&c);
	/* ID：加密的文件一定要用原本的（金鑰跟它有關） */
	PObj *ida = pdf_new(&c.ar, PO_ARRAY);
	PObj *oid = base ? pdf_get(base, base->trailer, "ID") : &pdf_null;
	unsigned char r1[16], r2[16];
	random_id(r1);
	random_id(r2);
	PObj *id0 = pdf_at(base, oid, 0);
	if (base && id0->t == PO_STR) pdf_array_push(&c.ar, ida, id0);
	else pdf_array_push(&c.ar, ida, pdf_new_str(&c.ar, r1, 16));
	if (c.crypt && pdf_at(base, oid, 1)->t == PO_STR) pdf_array_push(&c.ar, ida, pdf_at(base, oid, 1));
	else pdf_array_push(&c.ar, ida, pdf_new_str(&c.ar, r2, 16));
	/* xref stream */
	int xnum = comp_new(&c);
	long long xoff = (long long)c.out.n;
	c.off[xnum] = xoff;
	c.type[xnum] = 1;
	int maxv = 0;
	for (int i = 1; i < c.next; i++) if (c.type[i] == 2 && c.stm[i] > maxv) maxv = c.stm[i];
	int wo = byte_width(xoff > maxv ? xoff : maxv), wi = 2;
	PdfBuf x = { 0 };
	for (int i = 0; i < c.next; i++) {
		unsigned char row[16] = { 0 };
		long long v = 0;
		int t = i < c.cap ? c.type[i] : 0, gi = 0;
		if (t == 1) v = c.off[i];
		else if (t == 2) { v = c.stm[i]; gi = c.idx[i]; }
		else gi = i == 0 ? 65535 : 0;
		row[0] = (unsigned char)t;
		for (int q = 0; q < wo; q++) row[1 + q] = (unsigned char)(v >> (8 * (wo - 1 - q)));
		row[1 + wo] = (unsigned char)(gi >> 8);
		row[2 + wo] = (unsigned char)gi;
		pb_put(&x, row, (size_t)(1 + wo + wi));
	}
	PObj *tr = pdf_new(&c.ar, PO_DICT);
	pdf_dict_put(&c.ar, tr, "Type", pdf_new_name(&c.ar, "XRef"));
	pdf_dict_put(&c.ar, tr, "Size", pdf_new_num(&c.ar, c.next));
	double wv[3] = { 1, wo, wi };
	pdf_dict_put(&c.ar, tr, "W", pdf_new_nums(&c.ar, wv, 3));
	pdf_dict_put(&c.ar, tr, "Root", pdf_ref(&c.ar, cat));
	pdf_dict_put(&c.ar, tr, "Info", pdf_ref(&c.ar, info));
	pdf_dict_put(&c.ar, tr, "ID", ida);
	if (c.crypt) pdf_dict_put(&c.ar, tr, "Encrypt", pdf_ref(&c.ar, c.enc_new));
	size_t zn;
	unsigned char *z = pdf_deflate(x.b, x.n, &zn);
	if (z) pdf_dict_put(&c.ar, tr, "Filter", pdf_new_name(&c.ar, "FlateDecode"));
	pb_printf(&c.out, "%d 0 obj\n", xnum);
	put_stream(&c.out, tr, z ? z : x.b, z ? zn : x.n, NULL, 1);
	pb_puts(&c.out, "\nendobj\n");
	pb_printf(&c.out, "startxref\n%lld\n%%%%EOF\n", xoff);
	free(z);
	pb_free(&x);
	/* 收拾 */
	for (int i = 0; i < c.nsrc; i++) { free(c.src[i].map); free(c.src[i].pagenew); free(c.src[i].pageidx); }
	free(c.src);
	free(c.q);
	free(c.off); free(c.stm); free(c.idx); free(c.type);
	pb_free(&c.osh);
	pb_free(&c.osb);
	pa_free(&c.ar);
	free(pnum);
	free(ps);
	if (c.out.err) { pb_free(&c.out); snprintf(err, en, "記憶體不足"); return NULL; }
	*len = c.out.n;
	return c.out.b;
}
