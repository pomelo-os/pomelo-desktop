/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-cmap.c — CMap：字碼 → CID（Type0 字型的 /Encoding）、字碼 → Unicode（/ToUnicode）
 *
 * 預先定義的 CMap（UniCNS-UCS2-H、ETen-B5-H…）讀 poppler-data 的檔案（/usr/share/poppler/cMap）；
 * 沒裝的話：Identity 自己處理，Uni…-UCS2／UTF16 的字碼本身就是 Unicode，Big5／GBK／Shift-JIS／UHC 用 iconv 轉成 Unicode
 * （這種情況只有沒內嵌的字型能畫，因為不知道 CID）。
 */
#define _GNU_SOURCE
#include "pdf.h"
#include <iconv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

typedef struct { unsigned char lo[4], hi[4]; int n; } CSpace;
typedef struct { unsigned lo, hi; int cid; unsigned char n; } CRange;          /* 字碼範圍 → CID 起點 */
typedef struct { unsigned lo, hi; unsigned short n, ndst; unsigned dst[4]; } URange;   /* 字碼範圍 → Unicode（範圍時遞增最後一個字） */

struct PdfCMap {
	char name[80];
	int wmode, identity;
	CSpace cs[40];
	int ncs;
	CRange *r;
	int nr, rcap, rsorted;
	URange *u;
	int nu, ucap, usorted;
	PdfCMap *use;                    /* usecmap */
	const char *charset;             /* 沒有 CMap 檔時：iconv 的編碼名稱（字碼 → Unicode） */
	int ucs2;                        /* 字碼就是 UTF-16BE */
	int refs;                        /* 預先定義的會快取，共用 */
};

/* ---- 建立 ------------------------------------------------------------ */

static void add_space(PdfCMap *cm, const unsigned char *lo, const unsigned char *hi, int n)
{
	if (cm->ncs >= (int)(sizeof cm->cs / sizeof cm->cs[0]) || n < 1 || n > 4) return;
	CSpace *s = &cm->cs[cm->ncs++];
	memcpy(s->lo, lo, (size_t)n);
	memcpy(s->hi, hi, (size_t)n);
	s->n = n;
}

static void add_cid(PdfCMap *cm, unsigned lo, unsigned hi, int cid, int n)
{
	if (hi < lo || hi - lo > 0x1000000) return;
	if (cm->nr == cm->rcap) {
		int cap = cm->rcap ? cm->rcap * 2 : 64;
		CRange *nr = realloc(cm->r, (size_t)cap * sizeof *nr);
		if (!nr) return;
		cm->r = nr;
		cm->rcap = cap;
	}
	cm->r[cm->nr++] = (CRange){ lo, hi, cid, (unsigned char)n };
	cm->rsorted = 0;
}

static void add_uni(PdfCMap *cm, unsigned lo, unsigned hi, int n, const unsigned *dst, int ndst)
{
	if (hi < lo || hi - lo > 0x100000 || ndst < 1) return;
	if (cm->nu == cm->ucap) {
		int cap = cm->ucap ? cm->ucap * 2 : 64;
		URange *nu = realloc(cm->u, (size_t)cap * sizeof *nu);
		if (!nu) return;
		cm->u = nu;
		cm->ucap = cap;
	}
	URange *u = &cm->u[cm->nu++];
	u->lo = lo;
	u->hi = hi;
	u->n = (unsigned short)n;
	u->ndst = (unsigned short)(ndst > 4 ? 4 : ndst);
	memcpy(u->dst, dst, (size_t)u->ndst * sizeof *dst);
	cm->usorted = 0;
}

static unsigned code_of(PObj *s, int *n)
{
	unsigned v = 0;
	int l = s->u.s.n > 4 ? 4 : s->u.s.n;
	for (int i = 0; i < l; i++) v = v << 8 | (unsigned char)s->u.s.s[i];
	*n = l;
	return v;
}

/* UTF-16BE 字串 → Unicode 碼點 */
static int utf16(PObj *s, unsigned *out, int max)
{
	int k = 0;
	const unsigned char *b = (const unsigned char *)s->u.s.s;
	int n = s->u.s.n;
	if (n == 1) { out[0] = b[0]; return 1; }
	for (int i = 0; i + 1 < n && k < max; i += 2) {
		unsigned u = (unsigned)(b[i] << 8 | b[i + 1]);
		if (u >= 0xd800 && u < 0xdc00 && i + 3 < n) {
			unsigned lo = (unsigned)(b[i + 2] << 8 | b[i + 3]);
			if (lo >= 0xdc00 && lo < 0xe000) { u = 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00); i += 2; }
		}
		out[k++] = u;
	}
	return k;
}

static PdfCMap *cmap_new(const char *name)
{
	PdfCMap *cm = calloc(1, sizeof *cm);
	if (cm) snprintf(cm->name, sizeof cm->name, "%s", name ? name : "");
	return cm;
}

static PdfCMap *named(const char *name, int depth);
static void sort_cm(PdfCMap *cm);

/* 解析 CMap 程式（PostScript 語法的一小部分） */
static void parse_cmap(PdfCMap *cm, const unsigned char *data, size_t len, int depth)
{
	PdfArena ar = { 0 };
	PdfLex lx = { data, data + len, data, NULL, &ar, 0, 0 };
	PObj *st[8];
	int sp = 0;
	enum { NONE, CSR, CIDR, CIDC, BFR, BFC, NDR } mode = NONE;
	for (int guard = 0; guard < 10000000; guard++) {
		PObj *o = pdf_parse_obj(&lx, 1);
		if (o->t == PO_EOF || o->t == PO_ERR) break;
		if (o->t != PO_OP) {
			if (sp == 8) { memmove(st, st + 1, 7 * sizeof *st); sp = 7; }
			st[sp++] = o;
			if (mode == NONE) continue;
			/* 區段裡：湊滿一組就處理 */
			if (mode == CSR && sp == 2 && st[0]->t == PO_STR && st[1]->t == PO_STR) {
				int n0 = st[0]->u.s.n, n1 = st[1]->u.s.n;
				if (n0 == n1) add_space(cm, (unsigned char *)st[0]->u.s.s, (unsigned char *)st[1]->u.s.s, n0);
				sp = 0;
			} else if (mode == CIDR && sp == 3) {
				int n;
				if (st[0]->t == PO_STR && st[1]->t == PO_STR && st[2]->t == PO_INT) {
					unsigned lo = code_of(st[0], &n), hi = code_of(st[1], &n);
					add_cid(cm, lo, hi, (int)st[2]->u.i, n);
				}
				sp = 0;
			} else if ((mode == CIDC || mode == NDR) && sp == (mode == NDR ? 3 : 2)) {
				int n;
				if (mode == CIDC && st[0]->t == PO_STR && st[1]->t == PO_INT) { unsigned c = code_of(st[0], &n); add_cid(cm, c, c, (int)st[1]->u.i, n); }
				sp = 0;   /* notdef 範圍不用（找不到就是 0） */
			} else if (mode == BFC && sp == 2) {
				int n;
				if (st[0]->t == PO_STR) {
					unsigned c = code_of(st[0], &n), d[4];
					int nd = 0;
					if (st[1]->t == PO_STR) nd = utf16(st[1], d, 4);
					else if (st[1]->t == PO_NAME) { d[0] = pdf_glyph_unicode(st[1]->u.s.s); nd = d[0] ? 1 : 0; }
					if (nd) add_uni(cm, c, c, n, d, nd);
				}
				sp = 0;
			} else if (mode == BFR && sp == 3) {
				int n;
				if (st[0]->t == PO_STR && st[1]->t == PO_STR) {
					unsigned lo = code_of(st[0], &n), hi = code_of(st[1], &n), d[4];
					if (st[2]->t == PO_STR) { int nd = utf16(st[2], d, 4); if (nd) add_uni(cm, lo, hi, n, d, nd); }
					else if (st[2]->t == PO_ARRAY) {   /* 每個字碼各自一個字串 */
						for (unsigned c = lo; c <= hi && (int)(c - lo) < st[2]->u.a.n; c++) {
							PObj *e = st[2]->u.a.v[c - lo];
							if (e->t != PO_STR) continue;
							int nd = utf16(e, d, 4);
							if (nd) add_uni(cm, c, c, n, d, nd);
						}
					}
				}
				sp = 0;
			}
			continue;
		}
		const char *op = o->u.s.s;
		if (!strcmp(op, "begincodespacerange")) { mode = CSR; sp = 0; }
		else if (!strcmp(op, "begincidrange")) { mode = CIDR; sp = 0; }
		else if (!strcmp(op, "begincidchar")) { mode = CIDC; sp = 0; }
		else if (!strcmp(op, "beginbfrange")) { mode = BFR; sp = 0; }
		else if (!strcmp(op, "beginbfchar")) { mode = BFC; sp = 0; }
		else if (!strcmp(op, "beginnotdefrange") || !strcmp(op, "beginnotdefchar")) { mode = NDR; sp = 0; }
		else if (!strncmp(op, "end", 3) && mode != NONE) { mode = NONE; sp = 0; }
		else if (!strcmp(op, "usecmap")) {
			if (sp && st[sp - 1]->t == PO_NAME && !cm->use && depth < 8) cm->use = named(st[sp - 1]->u.s.s, depth + 1);
			sp = 0;
		} else if (!strcmp(op, "def")) {
			if (sp >= 2 && st[sp - 2]->t == PO_NAME) {
				if (!strcmp(st[sp - 2]->u.s.s, "WMode")) cm->wmode = (int)pdf_int(st[sp - 1], 0);
				else if (!strcmp(st[sp - 2]->u.s.s, "CMapName") && st[sp - 1]->t == PO_NAME && !cm->name[0])
					snprintf(cm->name, sizeof cm->name, "%s", st[sp - 1]->u.s.s);
			}
			sp = 0;
		} else sp = 0;
	}
	pa_free(&ar);
}

/* ---- 預先定義的 CMap -------------------------------------------------- */

static const char *const cmap_dirs[] = { "/usr/share/poppler/cMap", "/usr/local/share/poppler/cMap", NULL };
static const char *const collections[] = { "Adobe-CNS1", "Adobe-GB1", "Adobe-Japan1", "Adobe-Korea1", "Adobe-KR", NULL };

static unsigned char *read_file(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	rewind(f);
	if (n < 0 || n > 64 << 20) { fclose(f); return NULL; }
	unsigned char *d = malloc((size_t)n + 1);
	if (d && fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); d = NULL; }
	fclose(f);
	if (d) *len = (size_t)n;
	return d;
}

static unsigned char *find_cmap_file(const char *name, size_t *len)
{
	char path[512];
	const char *env = getenv("POMELO_CMAP_DIR");
	for (int k = -1; k < 2; k++) {
		const char *dir = k < 0 ? env : cmap_dirs[k];
		if (!dir) continue;
		for (int i = 0; collections[i]; i++) {
			snprintf(path, sizeof path, "%s/%s/%s", dir, collections[i], name);
			unsigned char *d = read_file(path, len);
			if (d) return d;
		}
	}
	return NULL;
}

/* 沒有 CMap 檔時的退路：依名稱判斷是哪一種多位元組編碼 */
static int fallback(PdfCMap *cm, const char *name)
{
	static const struct { const char *pre, *cs; } enc[] = {
		{ "ETen-B5", "CP950" }, { "ETenms-B5", "CP950" }, { "B5pc", "CP950" }, { "B5-", "CP950" }, { "HKscs-B5", "BIG5-HKSCS" },
		{ "GBK-EUC", "GBK" }, { "GBKp-EUC", "GBK" }, { "GBK2K", "GB18030" }, { "GB-EUC", "GB2312" }, { "GBpc-EUC", "GB2312" },
		{ "90ms-RKSJ", "CP932" }, { "90msp-RKSJ", "CP932" }, { "83pv-RKSJ", "CP932" }, { "90pv-RKSJ", "CP932" }, { "EUC-", "EUC-JP" },
		{ "KSCms-UHC", "CP949" }, { "KSCpc-EUC", "CP949" }, { "KSC-EUC", "EUC-KR" },
	};
	size_t l = strlen(name);
	cm->wmode = l > 2 && !strcmp(name + l - 2, "-V");
	if (strstr(name, "UCS2") || strstr(name, "UTF16")) {
		static const unsigned char lo[2] = { 0, 0 }, hi[2] = { 0xff, 0xff };
		add_space(cm, lo, hi, 2);
		cm->ucs2 = 1;
		return 1;
	}
	for (unsigned i = 0; i < sizeof enc / sizeof enc[0]; i++) {
		if (strncmp(name, enc[i].pre, strlen(enc[i].pre))) continue;
		cm->charset = enc[i].cs;
		/* 一般的 DBCS：0x00～0x80 一個位元組，0x81～0xFE 開頭兩個位元組 */
		static const unsigned char a[1] = { 0 }, b[1] = { 0x80 }, c[2] = { 0x81, 0x40 }, d[2] = { 0xfe, 0xfe };
		add_space(cm, a, b, 1);
		add_space(cm, c, d, 2);
		return 1;
	}
	return 0;
}

static pthread_mutex_t named_mu = PTHREAD_MUTEX_INITIALIZER;
static PdfCMap *named_cache[64];
static int nnamed;

static PdfCMap *named(const char *name, int depth)
{
	if (!name) return NULL;
	if (!strcmp(name, "Identity-H") || !strcmp(name, "Identity-V")) {
		PdfCMap *cm = cmap_new(name);
		if (!cm) return NULL;
		cm->identity = 1;
		cm->wmode = name[9] == 'V';
		static const unsigned char lo[2] = { 0, 0 }, hi[2] = { 0xff, 0xff };
		add_space(cm, lo, hi, 2);
		cm->refs = -1;
		return cm;
	}
	pthread_mutex_lock(&named_mu);
	for (int i = 0; i < nnamed; i++)
		if (!strcmp(named_cache[i]->name, name)) { PdfCMap *cm = named_cache[i]; pthread_mutex_unlock(&named_mu); return cm; }
	pthread_mutex_unlock(&named_mu);
	PdfCMap *cm = cmap_new(name);
	if (!cm) return NULL;
	size_t len;
	unsigned char *d = find_cmap_file(name, &len);
	if (d) { parse_cmap(cm, d, len, depth); free(d); snprintf(cm->name, sizeof cm->name, "%s", name); sort_cm(cm); }
	else if (!fallback(cm, name)) { free(cm); return NULL; }
	cm->refs = -1;   /* 快取起來，不釋放 */
	pthread_mutex_lock(&named_mu);
	if (nnamed < (int)(sizeof named_cache / sizeof named_cache[0])) named_cache[nnamed++] = cm;
	pthread_mutex_unlock(&named_mu);
	return cm;
}

PdfCMap *pdf_cmap_named(const char *name) { return named(name, 0); }

PdfCMap *pdf_cmap_load(Pdf *p, PObj *o)
{
	o = pdf_resolve(p, o);
	if (o->t == PO_NAME) return named(o->u.s.s, 0);
	if (o->t != PO_STREAM) return NULL;
	size_t len;
	unsigned char *d = pdf_stream(p, o, &len);
	if (!d) return NULL;
	PdfCMap *cm = cmap_new(NULL);
	if (cm) {
		cm->refs = 1;
		parse_cmap(cm, d, len, 0);
		PObj *u = pdf_get(p, o, "UseCMap");
		if (!cm->use && u->t != PO_NULL) cm->use = pdf_cmap_load(p, u);
		PObj *wm = pdf_get(p, o, "WMode");
		if (wm->t == PO_INT) cm->wmode = (int)wm->u.i;
		sort_cm(cm);
	}
	free(d);
	return cm;
}

void pdf_cmap_free(PdfCMap *cm)
{
	if (!cm || cm->refs < 0) { if (cm && cm->identity) free(cm); return; }
	if (--cm->refs > 0) return;
	if (cm->use) pdf_cmap_free(cm->use);
	free(cm->r);
	free(cm->u);
	free(cm);
}

int pdf_cmap_wmode(const PdfCMap *cm) { return cm ? cm->wmode : 0; }

/* Uni…-UCS2-H、Uni…-UTF16-H：字碼本身就是 Unicode（UTF-16BE） */
int pdf_cmap_is_unicode(const PdfCMap *cm)
{
	return cm && (cm->ucs2 || (!strncmp(cm->name, "Uni", 3) && (strstr(cm->name, "UCS2") || strstr(cm->name, "UTF16"))));
}

/* ---- 查詢 ------------------------------------------------------------ */

static int cmp_crange(const void *a, const void *b)
{
	const CRange *x = a, *y = b;
	if (x->n != y->n) return x->n - y->n;
	return x->lo < y->lo ? -1 : x->lo > y->lo;
}
static int cmp_urange(const void *a, const void *b)
{
	const URange *x = a, *y = b;
	return x->lo < y->lo ? -1 : x->lo > y->lo;
}

/* 讀完就排好（預先定義的 CMap 會被兩個執行緒共用，查的時候不能再改） */
static void sort_cm(PdfCMap *cm)
{
	if (!cm->rsorted && cm->nr) qsort(cm->r, (size_t)cm->nr, sizeof *cm->r, cmp_crange);
	if (!cm->usorted && cm->nu) qsort(cm->u, (size_t)cm->nu, sizeof *cm->u, cmp_urange);
	cm->rsorted = cm->usorted = 1;
}

static int find_cid(PdfCMap *cm, unsigned code, int n)
{
	for (int depth = 0; cm && depth < 8; cm = cm->use, depth++) {
		if (cm->identity) return (int)code;
		if (!cm->nr) continue;
		/* 二分搜尋：最後一個 lo <= code 的範圍，往前檢查重疊的 */
		int lo = 0, hi = cm->nr - 1, best = -1;
		while (lo <= hi) {
			int mid = (lo + hi) / 2;
			const CRange *r = &cm->r[mid];
			if (r->n < n || (r->n == n && r->lo <= code)) { best = mid; lo = mid + 1; }
			else hi = mid - 1;
		}
		for (int i = best, k = 0; i >= 0 && k < 64; i--, k++) {
			const CRange *r = &cm->r[i];
			if (r->n != n) break;
			if (code >= r->lo && code <= r->hi) return r->cid + (int)(code - r->lo);
		}
	}
	return -1;
}

static int in_space(const CSpace *s, const unsigned char *b)
{
	for (int i = 0; i < s->n; i++) if (b[i] < s->lo[i] || b[i] > s->hi[i]) return 0;
	return 1;
}

int pdf_cmap_next(const PdfCMap *ccm, const unsigned char *s, int n, unsigned *code, int *cid)
{
	PdfCMap *cm = (PdfCMap *)ccm;
	if (n <= 0) return 0;
	int len = 0;
	/* 字碼長度：照 codespace（自己的、沒有就看 usecmap 的） */
	const PdfCMap *sp = cm;
	for (int d = 0; sp && !sp->ncs && d < 8; d++) sp = sp->use;
	if (sp && sp->ncs) {
		for (int l = 1; l <= 4 && l <= n && !len; l++)
			for (int i = 0; i < sp->ncs; i++)
				if (sp->cs[i].n == l && in_space(&sp->cs[i], s)) { len = l; break; }
		if (!len) {   /* 不在任何範圍裡：吃掉最短的那種長度 */
			int minl = 4;
			for (int i = 0; i < sp->ncs; i++) if (sp->cs[i].n < minl) minl = sp->cs[i].n;
			len = minl;
		}
	} else len = cm->nr && cm->r[0].n ? cm->r[0].n : 2;
	if (len > n) len = n;
	unsigned c = 0;
	for (int i = 0; i < len; i++) c = c << 8 | s[i];
	*code = c;
	*cid = find_cid(cm, c, len);
	if (*cid < 0 && cm->ucs2) *cid = -1;
	return len;
}

static __thread iconv_t tl_cd = (iconv_t)-1;
static __thread const char *tl_cs;

int pdf_cmap_unicode(const PdfCMap *ccm, unsigned code, int n, unsigned *out, int max)
{
	PdfCMap *cm = (PdfCMap *)ccm;
	for (int depth = 0; cm && depth < 8; cm = cm->use, depth++) {
		if (cm->ucs2) {
			if (code >= 0xd800 && code < 0xe000) return 0;
			out[0] = code;
			return 1;
		}
		if (cm->charset) {   /* Big5／GBK…：用 iconv */
			char in[4], o[16];
			int l = code > 0xff ? 2 : 1;
			if (l == 2) { in[0] = (char)(code >> 8); in[1] = (char)code; } else in[0] = (char)code;
			if (tl_cs != cm->charset) {
				if (tl_cd != (iconv_t)-1) iconv_close(tl_cd);
				tl_cd = iconv_open("UTF-32BE", cm->charset);
				tl_cs = cm->charset;
			}
			if (tl_cd == (iconv_t)-1) return 0;
			iconv(tl_cd, NULL, NULL, NULL, NULL);
			char *ip = in, *op = o;
			size_t il = (size_t)l, ol = sizeof o;
			size_t r = iconv(tl_cd, &ip, &il, &op, &ol);
			if (r == (size_t)-1 || op - o < 4) return 0;
			out[0] = (unsigned)((unsigned char)o[0] << 24 | (unsigned char)o[1] << 16 | (unsigned char)o[2] << 8 | (unsigned char)o[3]);
			return 1;
		}
		if (!cm->nu) continue;
		int lo = 0, hi = cm->nu - 1, best = -1;
		while (lo <= hi) {
			int mid = (lo + hi) / 2;
			if (cm->u[mid].lo <= code) { best = mid; lo = mid + 1; }
			else hi = mid - 1;
		}
		const URange *hit = NULL;
		for (int i = best, k = 0; i >= 0 && k < 64; i--, k++) {
			const URange *u = &cm->u[i];
			if (code < u->lo || code > u->hi) continue;
			if (!n || u->n == n) { hit = u; break; }   /* 長度一樣的優先 */
			if (!hit) hit = u;
		}
		if (hit) {
			int m = hit->ndst < max ? hit->ndst : max;
			for (int j = 0; j < m; j++) out[j] = hit->dst[j];
			out[m - 1] += code - hit->lo;
			return m;
		}
	}
	return 0;
}
