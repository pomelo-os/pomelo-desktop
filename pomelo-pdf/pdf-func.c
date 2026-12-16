/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-func.c — 函數（取樣、指數、拼接、PostScript 計算機）與色彩空間 */
#define _GNU_SOURCE
#include "pdf.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MAXM 8
#define MAXN 32

/* PostScript 計算機的指令 */
enum { PS_NUM, PS_OP, PS_IF, PS_IFELSE, PS_JMP };
enum {
	OP_ABS, OP_ADD, OP_ATAN, OP_CEIL, OP_COS, OP_CVI, OP_CVR, OP_DIV, OP_EXP, OP_FLOOR, OP_IDIV, OP_LN, OP_LOG, OP_MOD, OP_MUL,
	OP_NEG, OP_ROUND, OP_SIN, OP_SQRT, OP_SUB, OP_TRUNC, OP_AND, OP_OR, OP_NOT, OP_XOR, OP_BITSHIFT, OP_EQ, OP_NE, OP_GT, OP_GE,
	OP_LT, OP_LE, OP_TRUE, OP_FALSE, OP_COPY, OP_DUP, OP_EXCH, OP_INDEX, OP_POP, OP_ROLL,
};
static const char *const ps_names[] = {
	"abs", "add", "atan", "ceiling", "cos", "cvi", "cvr", "div", "exp", "floor", "idiv", "ln", "log", "mod", "mul",
	"neg", "round", "sin", "sqrt", "sub", "truncate", "and", "or", "not", "xor", "bitshift", "eq", "ne", "gt", "ge",
	"lt", "le", "true", "false", "copy", "dup", "exch", "index", "pop", "roll",
};
typedef struct { int kind, op, jump; double v; } PsOp;   /* IF／IFELSE：jump = else 區塊的位置；JMP：跳到 jump */

struct PdfFunc {
	int type, m, n;
	float domain[2 * MAXM], range[2 * MAXN];
	int has_range;
	/* 0 */
	int size[MAXM];
	float encode[2 * MAXM], decode[2 * MAXN];
	float *samples;
	/* 2 */
	float c0[MAXN], c1[MAXN], N;
	/* 3 */
	PdfFunc **funcs;
	int k;
	float bounds[64], enc3[128];
	/* 4 */
	PsOp *code;
	int ncode;
	/* 陣列：每個函數一個輸出 */
	PdfFunc **arr;
	int narr;
};

static void read_floats(Pdf *p, PObj *a, float *out, int max, int *n)
{
	int k = pdf_len(a) < max ? pdf_len(a) : max;
	for (int i = 0; i < k; i++) out[i] = (float)pdf_num(pdf_at(p, a, i), 0);
	if (n) *n = k;
}

/* ---- PostScript 計算機 ---------------------------------------------- */

typedef struct { const unsigned char *p, *end; } PsLex;

static int ps_compile(PsLex *lx, PsOp **code, int *n, int *cap, int depth)
{
	if (depth > 32) return -1;
	while (lx->p < lx->end) {
		unsigned c = *lx->p;
		if (c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == '\f') { lx->p++; continue; }
		if (c == '}') { lx->p++; return 0; }
		if (*n + 2 >= *cap) {
			*cap = *cap ? *cap * 2 : 64;
			PsOp *nc = realloc(*code, (size_t)*cap * sizeof *nc);
			if (!nc) return -1;
			*code = nc;
		}
		if (c == '{') {
			/* { … } if    或    { … } { … } ifelse */
			lx->p++;
			int at = (*n)++;
			(*code)[at].kind = PS_IF;
			if (ps_compile(lx, code, n, cap, depth + 1)) return -1;
			while (lx->p < lx->end && (*lx->p == ' ' || *lx->p == '\n' || *lx->p == '\r' || *lx->p == '\t')) lx->p++;
			if (lx->p < lx->end && *lx->p == '{') {
				lx->p++;
				if (*n + 2 >= *cap) { *cap *= 2; PsOp *nc = realloc(*code, (size_t)*cap * sizeof *nc); if (!nc) return -1; *code = nc; }
				int jmp = (*n)++;
				(*code)[jmp].kind = PS_JMP;
				(*code)[at].kind = PS_IFELSE;
				(*code)[at].jump = *n;
				if (ps_compile(lx, code, n, cap, depth + 1)) return -1;
				(*code)[jmp].jump = *n;
				while (lx->p < lx->end && *lx->p != 'i') lx->p++;
				if (lx->end - lx->p >= 6 && !memcmp(lx->p, "ifelse", 6)) lx->p += 6;
			} else {
				(*code)[at].jump = *n;
				if (lx->end - lx->p >= 2 && !memcmp(lx->p, "if", 2)) lx->p += 2;
			}
			continue;
		}
		if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.') {
			char *e;
			double v = strtod((const char *)lx->p, &e);
			if ((const unsigned char *)e == lx->p) { lx->p++; continue; }
			lx->p = (const unsigned char *)e;
			(*code)[*n].kind = PS_NUM;
			(*code)[(*n)++].v = v;
			continue;
		}
		const unsigned char *s = lx->p;
		while (lx->p < lx->end && ((*lx->p >= 'a' && *lx->p <= 'z') || (*lx->p >= 'A' && *lx->p <= 'Z'))) lx->p++;
		size_t l = (size_t)(lx->p - s);
		if (!l) { lx->p++; continue; }
		for (unsigned i = 0; i < sizeof ps_names / sizeof ps_names[0]; i++)
			if (strlen(ps_names[i]) == l && !memcmp(ps_names[i], s, l)) { (*code)[*n].kind = PS_OP; (*code)[(*n)++].op = (int)i; break; }
	}
	return 0;
}

static int ps_run(const PsOp *code, int n, double *st, int sp, int max)
{
	for (int pc = 0, steps = 0; pc < n && steps < 100000; pc++, steps++) {
		const PsOp *o = &code[pc];
		if (o->kind == PS_NUM) { if (sp < max) st[sp++] = o->v; continue; }
		if (o->kind == PS_JMP) { pc = o->jump - 1; continue; }
		if (o->kind == PS_IF || o->kind == PS_IFELSE) {
			if (sp < 1) return sp;
			double c = st[--sp];
			if (!c) pc = o->jump - 1;   /* 假：跳過 if 區塊（ifelse 跳到 else） */
			continue;
		}
		double a = sp > 0 ? st[sp - 1] : 0, b = sp > 1 ? st[sp - 2] : 0;
#define NEED(k) if (sp < (k)) return sp
		switch (o->op) {
		case OP_ABS: NEED(1); st[sp - 1] = fabs(a); break;
		case OP_ADD: NEED(2); st[sp - 2] = b + a; sp--; break;
		case OP_SUB: NEED(2); st[sp - 2] = b - a; sp--; break;
		case OP_MUL: NEED(2); st[sp - 2] = b * a; sp--; break;
		case OP_DIV: NEED(2); st[sp - 2] = a ? b / a : 0; sp--; break;
		case OP_IDIV: NEED(2); st[sp - 2] = (long)a ? (double)((long)b / (long)a) : 0; sp--; break;
		case OP_MOD: NEED(2); st[sp - 2] = (long)a ? (double)((long)b % (long)a) : 0; sp--; break;
		case OP_ATAN: NEED(2); { double r = atan2(b, a) * 180 / M_PI; if (r < 0) r += 360; st[sp - 2] = r; sp--; } break;
		case OP_EXP: NEED(2); st[sp - 2] = pow(b, a); sp--; break;
		case OP_CEIL: NEED(1); st[sp - 1] = ceil(a); break;
		case OP_FLOOR: NEED(1); st[sp - 1] = floor(a); break;
		case OP_ROUND: NEED(1); st[sp - 1] = floor(a + 0.5); break;
		case OP_TRUNC: case OP_CVI: NEED(1); st[sp - 1] = trunc(a); break;
		case OP_CVR: break;
		case OP_COS: NEED(1); st[sp - 1] = cos(a * M_PI / 180); break;
		case OP_SIN: NEED(1); st[sp - 1] = sin(a * M_PI / 180); break;
		case OP_SQRT: NEED(1); st[sp - 1] = a > 0 ? sqrt(a) : 0; break;
		case OP_LN: NEED(1); st[sp - 1] = a > 0 ? log(a) : -1e30; break;
		case OP_LOG: NEED(1); st[sp - 1] = a > 0 ? log10(a) : -1e30; break;
		case OP_NEG: NEED(1); st[sp - 1] = -a; break;
		case OP_AND: NEED(2); st[sp - 2] = (double)((long)b & (long)a); sp--; break;
		case OP_OR: NEED(2); st[sp - 2] = (double)((long)b | (long)a); sp--; break;
		case OP_XOR: NEED(2); st[sp - 2] = (double)((long)b ^ (long)a); sp--; break;
		case OP_NOT: NEED(1); st[sp - 1] = (a == 0 || a == 1) ? !a : (double)~(long)a; break;
		case OP_BITSHIFT: NEED(2); st[sp - 2] = a >= 0 ? (double)((long)b << (long)a) : (double)((long)b >> (long)-a); sp--; break;
		case OP_EQ: NEED(2); st[sp - 2] = b == a; sp--; break;
		case OP_NE: NEED(2); st[sp - 2] = b != a; sp--; break;
		case OP_GT: NEED(2); st[sp - 2] = b > a; sp--; break;
		case OP_GE: NEED(2); st[sp - 2] = b >= a; sp--; break;
		case OP_LT: NEED(2); st[sp - 2] = b < a; sp--; break;
		case OP_LE: NEED(2); st[sp - 2] = b <= a; sp--; break;
		case OP_TRUE: if (sp < max) st[sp++] = 1; break;
		case OP_FALSE: if (sp < max) st[sp++] = 0; break;
		case OP_DUP: NEED(1); if (sp < max) { st[sp] = st[sp - 1]; sp++; } break;
		case OP_POP: NEED(1); sp--; break;
		case OP_EXCH: NEED(2); st[sp - 1] = b; st[sp - 2] = a; break;
		case OP_COPY: { NEED(1); int k = (int)a; sp--; if (k < 0 || k > sp || sp + k > max) return sp; for (int i = 0; i < k; i++) st[sp + i] = st[sp - k + i]; sp += k; } break;
		case OP_INDEX: { NEED(1); int k = (int)a; if (k < 0 || k >= sp - 1) return sp; st[sp - 1] = st[sp - 2 - k]; } break;
		case OP_ROLL: {
			NEED(2);
			int j = (int)a, k = (int)b;
			sp -= 2;
			if (k <= 0 || k > sp) break;
			j = ((j % k) + k) % k;
			double tmp[100];
			if (k > 100) break;
			for (int i = 0; i < k; i++) tmp[(i + j) % k] = st[sp - k + i];
			memcpy(st + sp - k, tmp, (size_t)k * sizeof *tmp);
		} break;
		}
#undef NEED
	}
	return sp;
}

/* ---- 載入、計算 ------------------------------------------------------- */

static PdfFunc *load_one(Pdf *p, PObj *o, int depth)
{
	o = pdf_resolve(p, o);
	PObj *d = pdf_dict_of(o);
	if (!d || depth > 8) return NULL;
	PdfFunc *f = calloc(1, sizeof *f);
	if (!f) return NULL;
	f->type = (int)pdf_int(pdf_get(p, d, "FunctionType"), -1);
	int nd = 0, nr = 0;
	read_floats(p, pdf_get(p, d, "Domain"), f->domain, 2 * MAXM, &nd);
	read_floats(p, pdf_get(p, d, "Range"), f->range, 2 * MAXN, &nr);
	f->m = nd / 2 ? nd / 2 : 1;
	if (!nd) { f->domain[0] = 0; f->domain[1] = 1; }
	f->n = nr / 2;
	f->has_range = nr > 0;
	if (f->type == 0) {
		int ns = 0;
		float sz[MAXM];
		read_floats(p, pdf_get(p, d, "Size"), sz, MAXM, &ns);
		int bps = (int)pdf_int(pdf_get(p, d, "BitsPerSample"), 8);
		if (ns < f->m || !f->n || bps < 1 || bps > 32) goto fail;
		long long total = f->n;
		for (int i = 0; i < f->m; i++) { f->size[i] = (int)sz[i]; if (f->size[i] < 1 || f->size[i] > 65536) goto fail; total *= f->size[i]; }
		if (total > 50000000) goto fail;
		int ne = 0, ndc = 0;
		read_floats(p, pdf_get(p, d, "Encode"), f->encode, 2 * MAXM, &ne);
		if (ne < 2 * f->m) for (int i = 0; i < f->m; i++) { f->encode[2 * i] = 0; f->encode[2 * i + 1] = (float)(f->size[i] - 1); }
		read_floats(p, pdf_get(p, d, "Decode"), f->decode, 2 * MAXN, &ndc);
		if (ndc < 2 * f->n) memcpy(f->decode, f->range, sizeof f->decode);
		size_t len;
		unsigned char *data = pdf_stream(p, o, &len);
		if (!data) goto fail;
		f->samples = malloc((size_t)total * sizeof *f->samples);
		if (!f->samples) { free(data); goto fail; }
		double maxv = bps >= 32 ? 4294967295.0 : (double)((1ULL << bps) - 1);
		size_t bit = 0;
		for (long long i = 0; i < total; i++) {
			unsigned long long v = 0;
			for (int b = 0; b < bps; b++, bit++) {
				size_t byte = bit / 8;
				int bv = byte < len ? (data[byte] >> (7 - bit % 8)) & 1 : 0;
				v = v << 1 | (unsigned)bv;
			}
			int k = (int)(i % f->n);
			f->samples[i] = (float)(f->decode[2 * k] + v / maxv * (f->decode[2 * k + 1] - f->decode[2 * k]));
		}
		free(data);
	} else if (f->type == 2) {
		int n0 = 0, n1 = 0;
		read_floats(p, pdf_get(p, d, "C0"), f->c0, MAXN, &n0);
		read_floats(p, pdf_get(p, d, "C1"), f->c1, MAXN, &n1);
		if (!n0) { f->c0[0] = 0; n0 = 1; }
		if (!n1) { f->c1[0] = 1; n1 = 1; }
		f->n = n0 < n1 ? n0 : n1;
		f->N = (float)pdf_num(pdf_get(p, d, "N"), 1);
		f->m = 1;
	} else if (f->type == 3) {
		PObj *fs = pdf_get(p, d, "Functions");
		f->k = pdf_len(fs);
		if (f->k < 1 || f->k > 64) goto fail;
		f->funcs = calloc((size_t)f->k, sizeof *f->funcs);
		if (!f->funcs) goto fail;
		for (int i = 0; i < f->k; i++) f->funcs[i] = load_one(p, pdf_at(p, fs, i), depth + 1);
		read_floats(p, pdf_get(p, d, "Bounds"), f->bounds, 64, NULL);
		read_floats(p, pdf_get(p, d, "Encode"), f->enc3, 128, NULL);
		if (!f->n) for (int i = 0; i < f->k; i++) if (f->funcs[i] && f->funcs[i]->n > f->n) f->n = f->funcs[i]->n;
		f->m = 1;
	} else if (f->type == 4) {
		size_t len;
		unsigned char *data = pdf_stream(p, o, &len);
		if (!data) goto fail;
		PsLex lx = { data, data + len };
		while (lx.p < lx.end && *lx.p != '{') lx.p++;
		if (lx.p < lx.end) lx.p++;
		int cap = 0;
		ps_compile(&lx, &f->code, &f->ncode, &cap, 0);
		free(data);
		if (!f->n) f->n = 1;
	} else goto fail;
	if (f->n > MAXN) f->n = MAXN;
	return f;
fail:
	pdf_func_free(f);
	return NULL;
}

PdfFunc *pdf_func_load(Pdf *p, PObj *o)
{
	o = pdf_resolve(p, o);
	if (o->t == PO_ARRAY) {
		PdfFunc *f = calloc(1, sizeof *f);
		if (!f) return NULL;
		f->narr = o->u.a.n < MAXN ? o->u.a.n : MAXN;
		f->arr = calloc((size_t)f->narr, sizeof *f->arr);
		if (!f->arr) { free(f); return NULL; }
		for (int i = 0; i < f->narr; i++) f->arr[i] = load_one(p, pdf_at(p, o, i), 0);
		f->n = f->narr;
		f->m = f->arr[0] ? f->arr[0]->m : 1;
		return f;
	}
	return load_one(p, o, 0);
}

void pdf_func_free(PdfFunc *f)
{
	if (!f) return;
	free(f->samples);
	for (int i = 0; i < f->k; i++) pdf_func_free(f->funcs[i]);
	free(f->funcs);
	free(f->code);
	for (int i = 0; i < f->narr; i++) pdf_func_free(f->arr[i]);
	free(f->arr);
	free(f);
}

static float clampf(float v, float a, float b) { return v < a ? a : v > b ? b : v; }

/* 取樣函數：多維線性內插 */
static void eval_sampled(const PdfFunc *f, const float *x, float *out)
{
	float e[MAXM];
	int i0[MAXM];
	float t[MAXM];
	for (int i = 0; i < f->m; i++) {
		float d0 = f->domain[2 * i], d1 = f->domain[2 * i + 1];
		float v = d1 != d0 ? (x[i] - d0) / (d1 - d0) : 0;
		e[i] = f->encode[2 * i] + v * (f->encode[2 * i + 1] - f->encode[2 * i]);
		e[i] = clampf(e[i], 0, (float)(f->size[i] - 1));
		i0[i] = (int)e[i];
		if (i0[i] >= f->size[i] - 1) i0[i] = f->size[i] > 1 ? f->size[i] - 2 : 0;
		t[i] = f->size[i] > 1 ? e[i] - (float)i0[i] : 0;
	}
	for (int k = 0; k < f->n; k++) out[k] = 0;
	int corners = 1 << f->m;
	for (int c = 0; c < corners; c++) {
		float w = 1;
		long idx = 0, stride = 1;
		for (int i = 0; i < f->m; i++) {
			int hi = (c >> i) & 1;
			if (hi && f->size[i] < 2) { w = 0; break; }
			w *= hi ? t[i] : 1 - t[i];
			idx += (long)(i0[i] + hi) * stride;
			stride *= f->size[i];
		}
		if (w == 0) continue;
		for (int k = 0; k < f->n; k++) out[k] += w * f->samples[idx * f->n + k];
	}
}

static int eval(const PdfFunc *f, const float *in, int nin, float *out, int depth)
{
	if (!f || depth > 8) return 0;
	if (f->narr) {
		for (int i = 0; i < f->narr; i++) { float o[MAXN]; out[i] = eval(f->arr[i], in, nin, o, depth + 1) ? o[0] : 0; }
		return f->narr;
	}
	float x[MAXM];
	int m = f->m < MAXM ? f->m : MAXM;
	for (int i = 0; i < m; i++) x[i] = clampf(i < nin ? in[i] : 0, f->domain[2 * i], f->domain[2 * i + 1]);
	int n = f->n;
	switch (f->type) {
	case 0: eval_sampled(f, x, out); break;
	case 2: {
		float xn = f->N == 1 ? x[0] : (x[0] < 0 && f->N != (int)f->N) ? 0 : powf(x[0], f->N);
		for (int k = 0; k < n; k++) out[k] = f->c0[k] + xn * (f->c1[k] - f->c0[k]);
	} break;
	case 3: {
		int i = 0;
		while (i < f->k - 1 && x[0] >= f->bounds[i]) i++;
		float lo = i == 0 ? f->domain[0] : f->bounds[i - 1], hi = i == f->k - 1 ? f->domain[1] : f->bounds[i];
		float e0 = f->enc3[2 * i], e1 = f->enc3[2 * i + 1];
		float v = hi != lo ? e0 + (x[0] - lo) / (hi - lo) * (e1 - e0) : e0;
		n = eval(f->funcs[i], &v, 1, out, depth + 1);
		if (!n) n = f->n;
	} break;
	case 4: {
		double st[100];
		for (int i = 0; i < m; i++) st[i] = x[i];
		int sp = ps_run(f->code, f->ncode, st, m, 100);
		for (int k = 0; k < n; k++) { int idx = sp - n + k; out[k] = idx >= 0 ? (float)st[idx] : 0; }
	} break;
	default: return 0;
	}
	if (f->has_range) for (int k = 0; k < n && k < MAXN; k++) out[k] = clampf(out[k], f->range[2 * k], f->range[2 * k + 1]);
	return n;
}

int pdf_func_eval(PdfFunc *f, const float *in, int nin, float *out, int nout)
{
	float o[MAXN] = { 0 };
	int n = eval(f, in, nin, o, 0);
	for (int i = 0; i < nout; i++) out[i] = i < n ? o[i] : 0;
	return n;
}

/* ------------------------------------------------------------------ */
/* 色彩空間                                                            */
/* ------------------------------------------------------------------ */

static const PdfCS cs_gray = { .kind = CS_GRAY, .n = 1 }, cs_rgb = { .kind = CS_RGB, .n = 3 }, cs_cmyk = { .kind = CS_CMYK, .n = 4 };
const PdfCS *pdf_cs_device(int kind) { return kind == CS_RGB ? &cs_rgb : kind == CS_CMYK ? &cs_cmyk : &cs_gray; }

/* CMYK → RGB：CMYK 四維立方體 16 個角在螢幕上的顏色（一般印刷油墨的近似值，跟 poppler、主流閱讀器的顯示接近），
 * 中間用多線性內插。比單純的 (1-c)(1-k) 準多了：純青不會變成亮藍綠色、純黑是帶一點暖的深灰。 */
static const float cmyk_corner[16][3] = {
	/* C M Y K：0000 0001 0010 0011 0100 0101 0110 0111 1000 1001 1010 1011 1100 1101 1110 1111 */
	{ 1, 1, 1 }, { 0.1373f, 0.1216f, 0.1255f }, { 1, 0.9490f, 0 }, { 0.1098f, 0.1020f, 0 },
	{ 0.9255f, 0, 0.5490f }, { 0.1412f, 0, 0 }, { 0.9294f, 0.1098f, 0.1412f }, { 0.1333f, 0, 0 },
	{ 0, 0.6784f, 0.9373f }, { 0, 0.0588f, 0.1412f }, { 0, 0.6510f, 0.3137f }, { 0, 0.0745f, 0 },
	{ 0.1804f, 0.1922f, 0.5725f }, { 0, 0, 0.0078f }, { 0.2118f, 0.2119f, 0.2235f }, { 0, 0, 0 },
};

void pdf_cmyk_rgb(float c, float m, float y, float k, float rgb[3])
{
	float v[4] = { c, m, y, k };
	rgb[0] = rgb[1] = rgb[2] = 0;
	for (int i = 0; i < 16; i++) {
		float w = 1;
		for (int b = 0; b < 4; b++) w *= (i >> (3 - b)) & 1 ? v[b] : 1 - v[b];
		if (w == 0) continue;
		rgb[0] += w * cmyk_corner[i][0];
		rgb[1] += w * cmyk_corner[i][1];
		rgb[2] += w * cmyk_corner[i][2];
	}
}

static PdfCS *cs_new(int kind, int n)
{
	PdfCS *cs = calloc(1, sizeof *cs);
	if (cs) { cs->kind = kind; cs->n = n; }
	return cs;
}

static PdfCS *load_cs(Pdf *p, PObj *o, PObj *res, int depth)
{
	o = pdf_resolve(p, o);
	if (depth > 8) return NULL;
	const char *nm = pdf_name(o);
	if (nm) {
		if (!strcmp(nm, "DeviceGray") || !strcmp(nm, "G") || !strcmp(nm, "CalGray")) return cs_new(CS_GRAY, 1);
		if (!strcmp(nm, "DeviceRGB") || !strcmp(nm, "RGB") || !strcmp(nm, "CalRGB")) return cs_new(CS_RGB, 3);
		if (!strcmp(nm, "DeviceCMYK") || !strcmp(nm, "CMYK") || !strcmp(nm, "CalCMYK")) return cs_new(CS_CMYK, 4);
		if (!strcmp(nm, "Pattern")) return cs_new(CS_PATTERN, 1);
		/* 資源裡的具名色彩空間 */
		PObj *r = pdf_get(p, pdf_get(p, res, "ColorSpace"), nm);
		if (r->t != PO_NULL) return load_cs(p, r, res, depth + 1);
		return NULL;
	}
	if (o->t != PO_ARRAY || !o->u.a.n) return NULL;
	const char *fam = pdf_name(pdf_at(p, o, 0));
	if (!fam) return NULL;
	if (o->u.a.n == 1) return load_cs(p, pdf_at(p, o, 0), res, depth + 1);
	if (!strcmp(fam, "CalGray")) return cs_new(CS_GRAY, 1);
	if (!strcmp(fam, "CalRGB")) return cs_new(CS_RGB, 3);
	if (!strcmp(fam, "CalCMYK")) return cs_new(CS_CMYK, 4);
	if (!strcmp(fam, "Lab")) {
		PdfCS *cs = cs_new(CS_LAB, 3);
		if (!cs) return NULL;
		PObj *d = pdf_at(p, o, 1);
		float wp[3] = { 0.9505f, 1, 1.089f }, rg[4] = { -100, 100, -100, 100 };
		read_floats(p, pdf_get(p, d, "WhitePoint"), wp, 3, NULL);
		read_floats(p, pdf_get(p, d, "Range"), rg, 4, NULL);
		memcpy(cs->wp, wp, sizeof wp);
		memcpy(cs->range, rg, sizeof rg);
		return cs;
	}
	if (!strcmp(fam, "ICCBased")) {
		PObj *s = pdf_at(p, o, 1);
		int n = (int)pdf_int(pdf_get(p, s, "N"), 0);
		PObj *alt = pdf_get(p, s, "Alternate");
		if (alt->t != PO_NULL) { PdfCS *a = load_cs(p, alt, res, depth + 1); if (a && (!n || a->n == n)) return a; pdf_cs_free(a); }
		return cs_new(n == 1 ? CS_GRAY : n == 4 ? CS_CMYK : CS_RGB, n == 1 ? 1 : n == 4 ? 4 : 3);
	}
	if (!strcmp(fam, "Indexed") || !strcmp(fam, "I")) {
		PdfCS *base = load_cs(p, pdf_at(p, o, 1), res, depth + 1);
		if (!base) return NULL;
		PdfCS *cs = cs_new(CS_INDEXED, 1);
		if (!cs) { pdf_cs_free(base); return NULL; }
		cs->base = base;
		cs->hival = (int)pdf_int(pdf_at(p, o, 2), 0);
		if (cs->hival < 0) cs->hival = 0;
		if (cs->hival > 255) cs->hival = 255;
		size_t need = (size_t)(cs->hival + 1) * (size_t)base->n;
		cs->lookup = calloc(need ? need : 1, 1);
		PObj *lk = pdf_at(p, o, 3);
		if (cs->lookup && lk->t == PO_STR) memcpy(cs->lookup, lk->u.s.s, (size_t)lk->u.s.n < need ? (size_t)lk->u.s.n : need);
		else if (cs->lookup && lk->t == PO_STREAM) {
			size_t len;
			unsigned char *d = pdf_stream(p, lk, &len);
			if (d) { memcpy(cs->lookup, d, len < need ? len : need); free(d); }
		}
		return cs;
	}
	if (!strcmp(fam, "Separation") || !strcmp(fam, "DeviceN")) {
		int sep = !strcmp(fam, "Separation");
		PObj *names = pdf_at(p, o, 1);
		PdfCS *cs = cs_new(CS_SEP, sep ? 1 : pdf_len(names));
		if (!cs) return NULL;
		if (cs->n < 1) cs->n = 1;
		if (cs->n > 32) cs->n = 32;
		if (sep && pdf_is_name(names, "None")) cs->none = 1;
		if (sep && pdf_is_name(names, "All")) cs->all = 1;
		if (!sep) {
			int allnone = pdf_len(names) > 0;
			for (int i = 0; i < pdf_len(names); i++) if (!pdf_is_name(pdf_at(p, names, i), "None")) allnone = 0;
			cs->none = allnone;
		}
		cs->base = load_cs(p, pdf_at(p, o, 2), res, depth + 1);
		cs->tint = pdf_func_load(p, pdf_at(p, o, 3));
		if (!cs->base) cs->base = cs_new(CS_GRAY, 1);
		return cs;
	}
	if (!strcmp(fam, "Pattern")) {
		PdfCS *cs = cs_new(CS_PATTERN, 1);
		if (cs) { cs->base = load_cs(p, pdf_at(p, o, 1), res, depth + 1); if (cs->base) cs->n = cs->base->n; }
		return cs;
	}
	return load_cs(p, pdf_at(p, o, 0), res, depth + 1);
}

PdfCS *pdf_cs_load(Pdf *p, PObj *o, PObj *res) { return load_cs(p, o, res, 0); }

void pdf_cs_free(PdfCS *cs)
{
	if (!cs || cs == &cs_gray || cs == &cs_rgb || cs == &cs_cmyk) return;
	pdf_cs_free(cs->base);
	free(cs->lookup);
	pdf_func_free(cs->tint);
	free(cs);
}

static float lab_f(float t) { return t > 6.0f / 29 ? t * t * t : 3 * (6.0f / 29) * (6.0f / 29) * (t - 4.0f / 29); }
static float srgb_gamma(float v) { v = clampf(v, 0, 1); return v <= 0.0031308f ? 12.92f * v : 1.055f * powf(v, 1 / 2.4f) - 0.055f; }

void pdf_cs_rgb(const PdfCS *cs, const float *in, float rgb[3])
{
	switch (cs ? cs->kind : CS_GRAY) {
	case CS_GRAY: rgb[0] = rgb[1] = rgb[2] = clampf(in[0], 0, 1); return;
	case CS_RGB: for (int i = 0; i < 3; i++) rgb[i] = clampf(in[i], 0, 1); return;
	case CS_CMYK: pdf_cmyk_rgb(clampf(in[0], 0, 1), clampf(in[1], 0, 1), clampf(in[2], 0, 1), clampf(in[3], 0, 1), rgb); return;
	case CS_LAB: {
		float L = in[0], a = clampf(in[1], cs->range[0], cs->range[1]), b = clampf(in[2], cs->range[2], cs->range[3]);
		float M = (L + 16) / 116, X = cs->wp[0] * lab_f(M + a / 500), Y = cs->wp[1] * lab_f(M), Z = cs->wp[2] * lab_f(M - b / 200);
		/* D65 → sRGB（白點不是 D65 時偏差一點，可以接受） */
		float r = 3.2406f * X - 1.5372f * Y - 0.4986f * Z, g = -0.9689f * X + 1.8758f * Y + 0.0415f * Z, bb = 0.0557f * X - 0.2040f * Y + 1.0570f * Z;
		rgb[0] = srgb_gamma(r); rgb[1] = srgb_gamma(g); rgb[2] = srgb_gamma(bb);
		return;
	}
	case CS_INDEXED: {
		int i = (int)(in[0] + 0.5f);
		if (i < 0) i = 0;
		if (i > cs->hival) i = cs->hival;
		float c[32];
		for (int k = 0; k < cs->base->n && k < 32; k++) c[k] = cs->lookup ? cs->lookup[i * cs->base->n + k] / 255.0f : 0;
		if (cs->base->kind == CS_LAB) { c[0] = c[0] * 100; c[1] = cs->base->range[0] + c[1] * (cs->base->range[1] - cs->base->range[0]); c[2] = cs->base->range[2] + c[2] * (cs->base->range[3] - cs->base->range[2]); }
		pdf_cs_rgb(cs->base, c, rgb);
		return;
	}
	case CS_SEP: {
		if (cs->none) { rgb[0] = rgb[1] = rgb[2] = 1; return; }
		float out[32] = { 0 };
		if (cs->tint) pdf_func_eval(cs->tint, in, cs->n, out, cs->base ? cs->base->n : 1);
		else if (cs->all) { rgb[0] = rgb[1] = rgb[2] = 1 - clampf(in[0], 0, 1); return; }
		else out[0] = 1 - in[0];
		pdf_cs_rgb(cs->base, out, rgb);
		return;
	}
	case CS_PATTERN:
		if (cs->base) pdf_cs_rgb(cs->base, in, rgb);
		else rgb[0] = rgb[1] = rgb[2] = 0;
		return;
	}
	rgb[0] = rgb[1] = rgb[2] = 0;
}

void pdf_cs_default(const PdfCS *cs, float *out)
{
	int n = cs ? cs->n : 1;
	for (int i = 0; i < n && i < 32; i++) out[i] = 0;
	if (!cs) return;
	if (cs->kind == CS_CMYK) out[3] = 1;
	else if (cs->kind == CS_SEP) for (int i = 0; i < n && i < 32; i++) out[i] = 1;
	else if (cs->kind == CS_LAB) out[0] = 0;
}
