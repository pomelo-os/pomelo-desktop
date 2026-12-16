/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-render.c — 內容串流直譯器：畫到 cairo，或只收集文字位置
 *
 * 座標：gs.ctm 是「使用者空間 → 裝置像素」（cairo 的矩陣格式；PDF 的 [a b c d e f] = cairo 的 xx yx xy yy x0 y0）。
 * 路徑一邊讀一邊交給 cairo（cairo 存的是裝置座標），所以畫之前不用再轉。
 * 收集文字時（nodraw）不畫任何東西，基底矩陣是單位矩陣，記下來的位置就是 PDF 的使用者空間。
 */
#define _GNU_SOURCE
#include "pdf.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXGS 256
#define MAXOPS 64
#define MAXFORM 24
#define MAXTOTALOPS 40000000   /* 一頁最多執行這麼多個運算子 */
#define CLAMPF(v) ((v) < 0 ? 0 : (v) > 1 ? 1 : (v))

typedef struct {
	cairo_matrix_t ctm;
	PdfCS *fcs, *scs;                /* 不擁有（放在 R 的色彩空間清單） */
	float fc[32], sc[32];
	PObj *fpat, *spat;               /* Pattern 色彩空間時的圖樣 */
	double fa, sa;
	cairo_operator_t op;
	cairo_surface_t *smask;          /* 軟遮罩（裝置座標的 A8；有參考計數） */
	double lw, miter;
	int cap, join, ndash;
	double dash[16], dashoff;
	PdfFont *font;
	double fs, tc, tw, th, tl, trise;
	int tmode;
} GState;

typedef struct R R;
struct R {
	Pdf *p;
	cairo_t *cr;
	int w, h;                        /* 輸出大小（像素） */
	GState gs[MAXGS];
	int gsp;
	cairo_matrix_t base;             /* 這一層內容串流的初始 CTM（圖樣用） */
	cairo_matrix_t tm, tlm;
	int in_text;
	cairo_path_t *textclip[64];
	int ntextclip, textclip_any;
	int clip_pending, clip_rule;     /* W／W*：下一個畫圖運算子之後套用 */
	PdfCS *css[128];                 /* 這一頁載入的色彩空間（最後一起釋放） */
	int ncss;
	int nodraw;                      /* 只收集文字 */
	PdfText *text;
	volatile int *cancel;
	int depth;                       /* 表單 XObject 的層數 */
	PObj *forms[MAXFORM];
	int hidden;                      /* 被關掉的圖層裡（BDC /OC …） */
	int mc_depth, mc_hidden_at[64], nmc;
	int type3_d1, ignore_color;      /* Type3 用 d1 宣告：字形程序裡的顏色不算 */
	int pending_space;               /* 收集文字：TJ 裡明顯的間隔，下一個字前面算有空白 */
	long cur_op, cur_bt;             /* 收集文字：最上層目前的運算子、BT 在內容串流的位置 */
	int want_ctm;                    /* 收集文字：每個字另外記 CTM */
	int cur_elem;                    /* 目前在畫 TJ 陣列的第幾個元素 */
	int ops;
	PdfArena tmp;                    /* 運算元（每段清一次） */
};

static void run(R *r, const unsigned char *data, size_t len, PObj *res);

/* 字不要 hinting（字寬照 PDF 的），灰階反鋸齒 */
static void setup_cr(cairo_t *cr)
{
	cairo_font_options_t *fo = cairo_font_options_create();
	cairo_font_options_set_hint_style(fo, CAIRO_HINT_STYLE_NONE);
	cairo_font_options_set_hint_metrics(fo, CAIRO_HINT_METRICS_OFF);
	cairo_font_options_set_antialias(fo, CAIRO_ANTIALIAS_GRAY);
	cairo_set_font_options(cr, fo);
	cairo_font_options_destroy(fo);
}

/* ------------------------------------------------------------------ */
/* 頁面尺寸與矩陣                                                       */
/* ------------------------------------------------------------------ */

static void page_box(Pdf *p, int page, double b[4], int *rot)
{
	if (page < 0 || page >= p->npages) { b[0] = b[1] = 0; b[2] = 612; b[3] = 792; *rot = 0; return; }
	memcpy(b, p->pages[page].crop, 4 * sizeof *b);
	*rot = p->pages[page].rotate;
}

void pdf_page_size(Pdf *p, int page, double scale, int rotate, double *w, double *h)
{
	double b[4];
	int rot;
	page_box(p, page, b, &rot);
	rot = ((rot + rotate) % 360 + 360) % 360;
	double pw = (b[2] - b[0]) * scale, ph = (b[3] - b[1]) * scale;
	if (rot == 90 || rot == 270) { *w = ph; *h = pw; }
	else { *w = pw; *h = ph; }
}

void pdf_page_ctm(Pdf *p, int page, double s, int rotate, cairo_matrix_t *m)
{
	double b[4];
	int rot;
	page_box(p, page, b, &rot);
	rot = ((rot + rotate) % 360 + 360) % 360;
	switch (rot) {
	case 90: cairo_matrix_init(m, 0, s, s, 0, -b[1] * s, -b[0] * s); break;
	case 180: cairo_matrix_init(m, -s, 0, 0, s, b[2] * s, -b[1] * s); break;
	case 270: cairo_matrix_init(m, 0, -s, -s, 0, b[3] * s, b[2] * s); break;
	default: cairo_matrix_init(m, s, 0, 0, -s, -b[0] * s, b[3] * s); break;
	}
}

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

#define GS (&r->gs[r->gsp])

static PdfCS *keep_cs(R *r, PdfCS *cs)
{
	if (!cs) return NULL;
	if (r->ncss == (int)(sizeof r->css / sizeof r->css[0])) {
		/* 太多：最舊的一半如果沒有人在用就丟掉 */
		pdf_cs_free(cs);
		return NULL;
	}
	r->css[r->ncss++] = cs;
	return cs;
}

static PObj *res_get(R *r, PObj *res, const char *cat, const char *name)
{
	return pdf_get(r->p, pdf_get(r->p, res, cat), name);
}

static double mat_scale(const cairo_matrix_t *m) { return sqrt(fabs(m->xx * m->yy - m->xy * m->yx)); }

static void gs_init(GState *g, const cairo_matrix_t *ctm)
{
	memset(g, 0, sizeof *g);
	g->ctm = *ctm;
	g->fcs = g->scs = (PdfCS *)pdf_cs_device(CS_GRAY);
	g->fa = g->sa = 1;
	g->op = CAIRO_OPERATOR_OVER;
	g->lw = 1;
	g->miter = 10;
	g->th = 1;
}

static void push(R *r)
{
	if (r->gsp + 1 >= MAXGS) { r->gsp++; return; }   /* 太深：只記數，不存 */
	r->gs[r->gsp + 1] = r->gs[r->gsp];
	if (GS->smask) cairo_surface_reference(GS->smask);
	r->gsp++;
	cairo_save(r->cr);
}

static void pop(R *r)
{
	if (r->gsp <= 0) return;
	if (r->gsp >= MAXGS) { r->gsp--; return; }
	if (GS->smask) cairo_surface_destroy(GS->smask);
	r->gsp--;
	cairo_restore(r->cr);
}

/* 顏色 → RGB */
static void color_rgb(const PdfCS *cs, const float *c, double rgb[3])
{
	float f[3];
	pdf_cs_rgb(cs, c, f);
	rgb[0] = f[0]; rgb[1] = f[1]; rgb[2] = f[2];
}

/* ------------------------------------------------------------------ */
/* 漸層（shading）                                                      */
/* ------------------------------------------------------------------ */

static void add_stops(R *r, cairo_pattern_t *pat, PdfFunc *fn, PdfCS *cs, double t0, double t1, PObj *sh)
{
	(void)sh;
	int n = 64;
	for (int i = 0; i <= n; i++) {
		float t = (float)(t0 + (t1 - t0) * i / n), c[32] = { 0 }, rgb[3];
		if (fn) pdf_func_eval(fn, &t, 1, c, cs->n);
		pdf_cs_rgb(cs, c, rgb);
		cairo_pattern_add_color_stop_rgb(pat, (double)i / n, rgb[0], rgb[1], rgb[2]);
	}
	(void)r;
}

/* 網格漸層：讀位元 */
typedef struct { const unsigned char *d; size_t n, bit; } BR;
static unsigned long br_get(BR *b, int k)
{
	unsigned long v = 0;
	for (int i = 0; i < k; i++) {
		size_t byte = b->bit / 8;
		int x = byte < b->n ? (b->d[byte] >> (7 - b->bit % 8)) & 1 : 0;
		v = v << 1 | (unsigned long)x;
		b->bit++;
	}
	return v;
}
static double br_val(BR *b, int bits, double lo, double hi)
{
	if (bits <= 0) return lo;
	double maxv = bits >= 32 ? 4294967295.0 : (double)((1UL << bits) - 1);
	return lo + br_get(b, bits) * (hi - lo) / maxv;
}
static void br_align(BR *b) { if (b->bit % 8) b->bit += 8 - b->bit % 8; }

typedef struct { double x, y; float c[32]; } MVert;

static void mesh_color(PdfCS *cs, PdfFunc *fn, const float *c, int nc, double rgb[3])
{
	float in[32], out[32] = { 0 }, f[3];
	memcpy(in, c, (size_t)nc * sizeof *c);
	if (fn) { pdf_func_eval(fn, in, 1, out, cs->n); pdf_cs_rgb(cs, out, f); }
	else pdf_cs_rgb(cs, in, f);
	rgb[0] = f[0]; rgb[1] = f[1]; rgb[2] = f[2];
}

static void mesh_tri(cairo_pattern_t *pat, PdfCS *cs, PdfFunc *fn, int nc, const MVert *a, const MVert *b, const MVert *c)
{
	double ca[3], cb[3], cc[3];
	mesh_color(cs, fn, a->c, nc, ca);
	mesh_color(cs, fn, b->c, nc, cb);
	mesh_color(cs, fn, c->c, nc, cc);
	cairo_mesh_pattern_begin_patch(pat);
	cairo_mesh_pattern_move_to(pat, a->x, a->y);
	cairo_mesh_pattern_line_to(pat, b->x, b->y);
	cairo_mesh_pattern_line_to(pat, c->x, c->y);
	cairo_mesh_pattern_set_corner_color_rgb(pat, 0, ca[0], ca[1], ca[2]);
	cairo_mesh_pattern_set_corner_color_rgb(pat, 1, cb[0], cb[1], cb[2]);
	cairo_mesh_pattern_set_corner_color_rgb(pat, 2, cc[0], cc[1], cc[2]);
	cairo_mesh_pattern_end_patch(pat);
}

static cairo_pattern_t *mesh_pattern(R *r, PObj *sh, int type, PdfCS *cs, PdfFunc *fn)
{
	Pdf *p = r->p;
	size_t len;
	unsigned char *data = pdf_stream(p, sh, &len);
	if (!data) return NULL;
	int bpc = (int)pdf_int(pdf_get(p, sh, "BitsPerCoordinate"), 16), bcomp = (int)pdf_int(pdf_get(p, sh, "BitsPerComponent"), 8);
	int bflag = (int)pdf_int(pdf_get(p, sh, "BitsPerFlag"), 8), vpr = (int)pdf_int(pdf_get(p, sh, "VerticesPerRow"), 2);
	bpc = bpc < 1 ? 1 : bpc > 32 ? 32 : bpc;
	bcomp = bcomp < 1 ? 1 : bcomp > 16 ? 16 : bcomp;
	bflag = bflag < 0 ? 0 : bflag > 8 ? 8 : bflag;
	if (vpr > 100000) vpr = 100000;
	PObj *dec = pdf_get(p, sh, "Decode");
	int nc = fn ? 1 : cs->n;
	if (nc > 32) nc = 32;
	double d[4 + 64];
	for (int i = 0; i < 4 + 2 * nc && i < 68; i++) d[i] = pdf_num(pdf_at(p, dec, i), i % 2);
	BR b = { data, len, 0 };
	cairo_pattern_t *pat = cairo_pattern_create_mesh();
	MVert v[4];
	int count = 0;
	if (type == 4) {
		MVert prev[2];
		int have = 0;
		while (b.bit / 8 < len && count < 200000) {
			int flag = (int)br_get(&b, bflag);
			if (flag > 2) break;
			MVert x;
			x.x = br_val(&b, bpc, d[0], d[1]);
			x.y = br_val(&b, bpc, d[2], d[3]);
			for (int k = 0; k < nc; k++) x.c[k] = (float)br_val(&b, bcomp, d[4 + 2 * k], d[5 + 2 * k]);
			br_align(&b);
			if (flag == 0) {
				/* 新的三角形：要再讀兩個點 */
				MVert y2[2];
				for (int j = 0; j < 2; j++) {
					br_get(&b, bflag);
					y2[j].x = br_val(&b, bpc, d[0], d[1]);
					y2[j].y = br_val(&b, bpc, d[2], d[3]);
					for (int k = 0; k < nc; k++) y2[j].c[k] = (float)br_val(&b, bcomp, d[4 + 2 * k], d[5 + 2 * k]);
					br_align(&b);
				}
				mesh_tri(pat, cs, fn, nc, &x, &y2[0], &y2[1]);
				prev[0] = y2[0];
				prev[1] = y2[1];
				v[0] = x;
				have = 1;
			} else if (have) {
				if (flag == 1) { mesh_tri(pat, cs, fn, nc, &prev[0], &prev[1], &x); prev[0] = prev[1]; prev[1] = x; }
				else { mesh_tri(pat, cs, fn, nc, &v[0], &prev[1], &x); prev[0] = prev[1]; prev[1] = x; }
			}
			count++;
		}
	} else if (type == 5) {
		if (vpr < 2) vpr = 2;
		MVert *row = malloc((size_t)vpr * sizeof *row), *nrow = malloc((size_t)vpr * sizeof *nrow);
		int first = 1;
		while (row && nrow && b.bit / 8 < len && count < 100000) {
			for (int i = 0; i < vpr; i++) {
				nrow[i].x = br_val(&b, bpc, d[0], d[1]);
				nrow[i].y = br_val(&b, bpc, d[2], d[3]);
				for (int k = 0; k < nc; k++) nrow[i].c[k] = (float)br_val(&b, bcomp, d[4 + 2 * k], d[5 + 2 * k]);
				br_align(&b);
			}
			if (!first)
				for (int i = 0; i + 1 < vpr; i++) {
					mesh_tri(pat, cs, fn, nc, &row[i], &row[i + 1], &nrow[i]);
					mesh_tri(pat, cs, fn, nc, &row[i + 1], &nrow[i + 1], &nrow[i]);
				}
			MVert *t = row; row = nrow; nrow = t;
			first = 0;
			count++;
		}
		free(row);
		free(nrow);
	} else {   /* 6 Coons、7 張量：每片 12 或 16 個控制點 */
		int npts = type == 6 ? 12 : 16;
		double px[16][2], prevp[16][2];
		float pc[4][32], prevc[4][32];
		int have = 0;
		while (b.bit / 8 < len && count < 100000) {
			int flag = (int)br_get(&b, bflag);
			if (flag > 3) break;   /* 壞掉的資料 */
			int newp = flag == 0 ? npts : npts - 4, newc = flag == 0 ? 4 : 2;
			if (flag && !have) break;
			double q[16][2];
			for (int i = 0; i < newp; i++) { q[i][0] = br_val(&b, bpc, d[0], d[1]); q[i][1] = br_val(&b, bpc, d[2], d[3]); }
			float qc[4][32];
			for (int i = 0; i < newc; i++) for (int k = 0; k < nc; k++) qc[i][k] = (float)br_val(&b, bcomp, d[4 + 2 * k], d[5 + 2 * k]);
			br_align(&b);
			/* 邊界上的點：依旗標從上一片拿（照 Coons 片的邊 D1..D4 順序：點 0～11 繞一圈） */
			int ofs = 0;
			if (flag) {
				static const int edge[4][4] = { { 0, 0, 0, 0 }, { 3, 4, 5, 6 }, { 6, 7, 8, 9 }, { 9, 10, 11, 0 } };
				static const int cedge[4][2] = { { 0, 0 }, { 1, 2 }, { 2, 3 }, { 3, 0 } };
				for (int i = 0; i < 4; i++) { px[i][0] = prevp[edge[flag][i]][0]; px[i][1] = prevp[edge[flag][i]][1]; }
				memcpy(pc[0], prevc[cedge[flag][0]], sizeof pc[0]);
				memcpy(pc[1], prevc[cedge[flag][1]], sizeof pc[1]);
				ofs = 4;
				for (int i = 0; i < newp; i++) { px[ofs + i][0] = q[i][0]; px[ofs + i][1] = q[i][1]; }
				memcpy(pc[2], qc[0], sizeof pc[2]);
				memcpy(pc[3], qc[1], sizeof pc[3]);
			} else {
				memcpy(px, q, sizeof q);
				memcpy(pc, qc, sizeof qc);
			}
			/* 點 0..11（Coons）：0 左下、1 2 往上、3 左上、4 5 往右、6 右上、7 8 往下、9 右下、10 11 往左 */
			double cc[4][3];
			for (int i = 0; i < 4; i++) mesh_color(cs, fn, pc[i], nc, cc[i]);
			cairo_mesh_pattern_begin_patch(pat);
			cairo_mesh_pattern_move_to(pat, px[0][0], px[0][1]);
			cairo_mesh_pattern_curve_to(pat, px[1][0], px[1][1], px[2][0], px[2][1], px[3][0], px[3][1]);
			cairo_mesh_pattern_curve_to(pat, px[4][0], px[4][1], px[5][0], px[5][1], px[6][0], px[6][1]);
			cairo_mesh_pattern_curve_to(pat, px[7][0], px[7][1], px[8][0], px[8][1], px[9][0], px[9][1]);
			cairo_mesh_pattern_curve_to(pat, px[10][0], px[10][1], px[11][0], px[11][1], px[0][0], px[0][1]);
			if (type == 7) for (int i = 0; i < 4; i++) cairo_mesh_pattern_set_control_point(pat, (unsigned)i, px[12 + i][0], px[12 + i][1]);
			for (int i = 0; i < 4; i++) cairo_mesh_pattern_set_corner_color_rgb(pat, (unsigned)i, cc[i][0], cc[i][1], cc[i][2]);
			cairo_mesh_pattern_end_patch(pat);
			memcpy(prevp, px, sizeof px);
			memcpy(prevc, pc, sizeof pc);
			have = 1;
			count++;
		}
	}
	free(data);
	unsigned np;
	if (cairo_mesh_pattern_get_patch_count(pat, &np) || !np) { cairo_pattern_destroy(pat); return NULL; }
	return pat;
}

/* shading 字典 → cairo 圖樣（在 shading 自己的座標空間） */
static cairo_pattern_t *shading_pattern(R *r, PObj *sh, PObj *res)
{
	Pdf *p = r->p;
	sh = pdf_resolve(p, sh);
	int type = (int)pdf_int(pdf_get(p, sh, "ShadingType"), 0);
	PdfCS *cs = keep_cs(r, pdf_cs_load(p, pdf_get(p, sh, "ColorSpace"), res));
	if (!cs) return NULL;
	PdfFunc *fn = pdf_func_load(p, pdf_get(p, sh, "Function"));
	cairo_pattern_t *pat = NULL;
	PObj *ext = pdf_get(p, sh, "Extend");
	int e0 = pdf_bool(pdf_at(p, ext, 0), 0), e1 = pdf_bool(pdf_at(p, ext, 1), 0);
	if (type == 2 || type == 3) {
		PObj *c = pdf_get(p, sh, "Coords");
		PObj *dm = pdf_get(p, sh, "Domain");
		double t0 = pdf_num(pdf_at(p, dm, 0), 0), t1 = pdf_num(pdf_at(p, dm, 1), 1);
		double v[6];
		for (int i = 0; i < 6; i++) v[i] = pdf_num(pdf_at(p, c, i), 0);
		if (type == 2) pat = cairo_pattern_create_linear(v[0], v[1], v[2], v[3]);
		else pat = cairo_pattern_create_radial(v[0], v[1], v[2], v[3], v[4], v[5]);
		add_stops(r, pat, fn, cs, t0, t1, sh);
		cairo_pattern_set_extend(pat, e0 || e1 ? CAIRO_EXTEND_PAD : CAIRO_EXTEND_NONE);
	} else if (type == 1) {
		PObj *dm = pdf_get(p, sh, "Domain");
		double x0 = pdf_num(pdf_at(p, dm, 0), 0), x1 = pdf_num(pdf_at(p, dm, 1), 1), y0 = pdf_num(pdf_at(p, dm, 2), 0), y1 = pdf_num(pdf_at(p, dm, 3), 1);
		double m[6] = { 1, 0, 0, 1, 0, 0 };
		pdf_matrix(p, pdf_get(p, sh, "Matrix"), m);
		int N = 128;
		cairo_surface_t *img = cairo_image_surface_create(CAIRO_FORMAT_RGB24, N, N);
		unsigned char *px = cairo_image_surface_get_data(img);
		int st = cairo_image_surface_get_stride(img);
		for (int j = 0; j < N; j++)
			for (int i = 0; i < N; i++) {
				float in[2] = { (float)(x0 + (i + 0.5) * (x1 - x0) / N), (float)(y0 + (j + 0.5) * (y1 - y0) / N) }, out[32] = { 0 }, rgb[3];
				if (fn) pdf_func_eval(fn, in, 2, out, cs->n);
				pdf_cs_rgb(cs, out, rgb);
				((uint32_t *)(px + j * st))[i] = (uint32_t)(rgb[0] * 255) << 16 | (uint32_t)(rgb[1] * 255) << 8 | (uint32_t)(rgb[2] * 255);
			}
		cairo_surface_mark_dirty(img);
		pat = cairo_pattern_create_for_surface(img);
		cairo_surface_destroy(img);
		/* 圖樣空間（shading 空間）→ 圖片像素：先反轉 Matrix，再把定義域對到 0..N */
		cairo_matrix_t mm, dom;
		cairo_matrix_init(&mm, m[0], m[1], m[2], m[3], m[4], m[5]);
		if (cairo_matrix_invert(&mm) == CAIRO_STATUS_SUCCESS) {
			cairo_matrix_init(&dom, N / (x1 - x0 ? x1 - x0 : 1), 0, 0, N / (y1 - y0 ? y1 - y0 : 1), -x0 * N / (x1 - x0 ? x1 - x0 : 1), -y0 * N / (y1 - y0 ? y1 - y0 : 1));
			cairo_matrix_multiply(&mm, &mm, &dom);
			cairo_pattern_set_matrix(pat, &mm);
		}
		cairo_pattern_set_filter(pat, CAIRO_FILTER_BILINEAR);
	} else if (type >= 4 && type <= 7 && sh->t == PO_STREAM) {
		pat = mesh_pattern(r, sh, type, cs, fn);
	}
	pdf_func_free(fn);
	return pat;
}

/* ------------------------------------------------------------------ */
/* 設定畫筆：顏色、圖樣                                                  */
/* ------------------------------------------------------------------ */

static void draw_form(R *r, PObj *form, PObj *parent_res, int is_pattern, const cairo_matrix_t *ctm_override);

/* 拼貼圖樣：畫一格，變成可重複的 cairo 圖樣（矩陣：圖樣空間 → 格子像素） */
static cairo_pattern_t *tiling_pattern(R *r, PObj *pat, const float *color, PdfCS *under, const cairo_matrix_t *pat_to_dev, cairo_matrix_t *pat_to_tile)
{
	Pdf *p = r->p;
	double bb[4];
	if (!pdf_rect(p, pdf_get(p, pat, "BBox"), bb)) return NULL;
	double xs = fabs(pdf_num(pdf_get(p, pat, "XStep"), bb[2] - bb[0])), ys = fabs(pdf_num(pdf_get(p, pat, "YStep"), bb[3] - bb[1]));
	if (xs < 1e-6 || ys < 1e-6) return NULL;
	double sx = sqrt(pat_to_dev->xx * pat_to_dev->xx + pat_to_dev->yx * pat_to_dev->yx), sy = sqrt(pat_to_dev->xy * pat_to_dev->xy + pat_to_dev->yy * pat_to_dev->yy);
	int tw = (int)ceil(xs * sx), th = (int)ceil(ys * sy);
	if (tw < 1) tw = 1;
	if (th < 1) th = 1;
	if (tw > 2048) tw = 2048;
	if (th > 2048) th = 2048;
	cairo_surface_t *tile = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tw, th);
	cairo_matrix_init(pat_to_tile, tw / xs, 0, 0, -th / ys, -bb[0] * tw / xs, (bb[1] + ys) * th / ys);
	/* 在格子上畫圖樣的內容（另開一個直譯器狀態，共用文件） */
	R *sub = calloc(1, sizeof *sub);
	if (!sub) { cairo_surface_destroy(tile); return NULL; }
	sub->p = p;
	sub->cr = cairo_create(tile);
	sub->w = tw;
	sub->h = th;
	sub->base = *pat_to_tile;
	gs_init(&sub->gs[0], pat_to_tile);
	sub->depth = r->depth + 1;
	sub->cancel = r->cancel;
	memcpy(sub->forms, r->forms, sizeof r->forms);
	setup_cr(sub->cr);
	int paint_type = (int)pdf_int(pdf_get(p, pat, "PaintType"), 1);
	if (paint_type == 2 && under && color) {   /* 沒有顏色的圖樣：用目前的顏色 */
		sub->gs[0].fcs = sub->gs[0].scs = under;
		memcpy(sub->gs[0].fc, color, sizeof sub->gs[0].fc);
		memcpy(sub->gs[0].sc, color, sizeof sub->gs[0].sc);
		sub->ignore_color = 1;
	}
	cairo_matrix_t id;
	cairo_matrix_init_identity(&id);
	cairo_set_matrix(sub->cr, pat_to_tile);
	cairo_rectangle(sub->cr, bb[0], bb[1], bb[2] - bb[0], bb[3] - bb[1]);
	cairo_clip(sub->cr);
	if (r->depth < MAXFORM - 2) draw_form(sub, pat, NULL, 1, pat_to_tile);
	for (int i = 0; i < sub->ncss; i++) pdf_cs_free(sub->css[i]);
	while (sub->gsp > 0) pop(sub);
	if (sub->gs[0].smask) cairo_surface_destroy(sub->gs[0].smask);
	cairo_destroy(sub->cr);
	pa_free(&sub->tmp);
	free(sub);
	cairo_pattern_t *cp = cairo_pattern_create_for_surface(tile);
	cairo_surface_destroy(tile);
	cairo_pattern_set_extend(cp, CAIRO_EXTEND_REPEAT);
	cairo_pattern_set_filter(cp, CAIRO_FILTER_GOOD);
	return cp;
}

/* 把填色或線色設成 cairo 的來源（cur = 目前 cairo 的「使用者 → 裝置」矩陣） */
static void set_source(R *r, int stroke, const cairo_matrix_t *cur)
{
	GState *g = GS;
	PdfCS *cs = stroke ? g->scs : g->fcs;
	const float *c = stroke ? g->sc : g->fc;
	double a = stroke ? g->sa : g->fa;
	PObj *pat = stroke ? g->spat : g->fpat;
	if (cs && cs->kind == CS_PATTERN && pat) {
		Pdf *p = r->p;
		pat = pdf_resolve(p, pat);
		int ptype = (int)pdf_int(pdf_get(p, pat, "PatternType"), 0);
		double m[6] = { 1, 0, 0, 1, 0, 0 };
		pdf_matrix(p, pdf_get(p, pat, "Matrix"), m);
		cairo_matrix_t pm, mp, inv;
		cairo_matrix_init(&pm, m[0], m[1], m[2], m[3], m[4], m[5]);
		cairo_matrix_multiply(&mp, &pm, &r->base);   /* 圖樣空間 → 裝置 */
		inv = mp;
		cairo_pattern_t *cp = NULL;
		cairo_matrix_t extra;
		cairo_matrix_init_identity(&extra);
		if (ptype == 2) cp = shading_pattern(r, pdf_get(p, pat, "Shading"), NULL);
		else if (ptype == 1) cp = tiling_pattern(r, pat, c, cs->base, &mp, &extra);
		if (cp && cairo_matrix_invert(&inv) == CAIRO_STATUS_SUCCESS) {
			/* 使用者 → 圖樣空間 = cur ×（圖樣 → 裝置）⁻¹，再接圖樣自己的（拼貼格子） */
			cairo_matrix_t um;
			cairo_matrix_multiply(&um, cur, &inv);
			cairo_matrix_multiply(&um, &um, &extra);
			cairo_pattern_set_matrix(cp, &um);
			if (a < 1) {
				cairo_push_group(r->cr);
				cairo_set_source(r->cr, cp);
				cairo_paint(r->cr);
				cairo_pattern_destroy(cp);
				cp = cairo_pop_group(r->cr);
			}
			cairo_set_source(r->cr, cp);
			cairo_pattern_destroy(cp);
			return;
		}
		if (cp) cairo_pattern_destroy(cp);
		cairo_set_source_rgba(r->cr, 0.5, 0.5, 0.5, a);
		return;
	}
	double rgb[3];
	color_rgb(cs, c, rgb);
	cairo_set_source_rgba(r->cr, rgb[0], rgb[1], rgb[2], a);
}

/* ------------------------------------------------------------------ */
/* 軟遮罩與畫圖的包裝                                                    */
/* ------------------------------------------------------------------ */

/* 畫之前：有軟遮罩就先畫到群組裡 */
static int paint_begin(R *r)
{
	if (r->nodraw || r->hidden) return 0;
	cairo_set_operator(r->cr, GS->op);
	if (GS->smask) cairo_push_group(r->cr);
	return 1;
}

static void paint_end(R *r)
{
	if (GS->smask) {
		/* 群組的圖樣對應的是現在的座標系：先設成來源（鎖住），再換成裝置座標貼遮罩 */
		cairo_pattern_t *grp = cairo_pop_group(r->cr);
		cairo_save(r->cr);
		cairo_set_source(r->cr, grp);
		cairo_identity_matrix(r->cr);
		cairo_mask_surface(r->cr, GS->smask, 0, 0);
		cairo_restore(r->cr);
		cairo_pattern_destroy(grp);
	}
	cairo_set_operator(r->cr, CAIRO_OPERATOR_OVER);
}

static void make_smask(R *r, PObj *sm, PObj *res)
{
	Pdf *p = r->p;
	if (GS->smask) { cairo_surface_destroy(GS->smask); GS->smask = NULL; }
	if (r->nodraw || sm->t != PO_DICT) return;
	PObj *g = pdf_get(p, sm, "G");
	if (g->t != PO_STREAM) return;
	int lum = pdf_is_name(pdf_get(p, sm, "S"), "Luminosity");
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, r->w, r->h);
	cairo_t *cr = cairo_create(s);
	if (lum) {
		/* 背景色（BC，群組色彩空間；預設黑） */
		PObj *bc = pdf_get(p, sm, "BC");
		PdfCS *gcs = pdf_cs_load(p, pdf_get(p, pdf_get(p, g, "Group"), "CS"), res);
		float c[32] = { 0 }, rgb[3] = { 0, 0, 0 };
		for (int i = 0; i < pdf_len(bc) && i < 32; i++) c[i] = (float)pdf_num(pdf_at(p, bc, i), 0);
		if (gcs && pdf_len(bc)) pdf_cs_rgb(gcs, c, rgb);
		pdf_cs_free(gcs);
		cairo_set_source_rgb(cr, rgb[0], rgb[1], rgb[2]);
		cairo_paint(cr);
	}
	R *sub = calloc(1, sizeof *sub);
	if (sub) {
		sub->p = p;
		sub->cr = cr;
		sub->w = r->w;
		sub->h = r->h;
		sub->base = r->base;
		gs_init(&sub->gs[0], &GS->ctm);
		sub->depth = r->depth + 1;
		sub->cancel = r->cancel;
		memcpy(sub->forms, r->forms, sizeof r->forms);
		setup_cr(sub->cr);
		if (r->depth < MAXFORM - 2) draw_form(sub, g, res, 0, NULL);
		for (int i = 0; i < sub->ncss; i++) pdf_cs_free(sub->css[i]);
		while (sub->gsp > 0) pop(sub);
		if (sub->gs[0].smask) cairo_surface_destroy(sub->gs[0].smask);
		pa_free(&sub->tmp);
		free(sub);
	}
	cairo_destroy(cr);
	cairo_surface_flush(s);
	/* 轉成 A8：亮度或 alpha */
	cairo_surface_t *m = cairo_image_surface_create(CAIRO_FORMAT_A8, r->w, r->h);
	unsigned char *src = cairo_image_surface_get_data(s), *dst = cairo_image_surface_get_data(m);
	int ss = cairo_image_surface_get_stride(s), ds = cairo_image_surface_get_stride(m);
	for (int y = 0; y < r->h; y++)
		for (int x = 0; x < r->w; x++) {
			uint32_t v = ((uint32_t *)(src + y * ss))[x];
			unsigned a = v >> 24;
			unsigned out;
			if (lum) {
				unsigned R8 = v >> 16 & 255, G8 = v >> 8 & 255, B8 = v & 255;   /* 已經跟不透明的背景合成過了 */
				out = (R8 * 77 + G8 * 151 + B8 * 28) >> 8;
			} else out = a;
			dst[y * ds + x] = (unsigned char)out;
		}
	cairo_surface_mark_dirty(m);
	cairo_surface_destroy(s);
	GS->smask = m;
}

/* ------------------------------------------------------------------ */
/* 路徑畫法                                                            */
/* ------------------------------------------------------------------ */

static void apply_stroke_style(R *r)
{
	GState *g = GS;
	double lw = g->lw, sc = mat_scale(&g->ctm);
	if (sc > 0 && lw * sc < 1) lw = 1 / sc;   /* 細線至少一個像素 */
	cairo_set_line_width(r->cr, lw);
	cairo_set_line_cap(r->cr, g->cap == 1 ? CAIRO_LINE_CAP_ROUND : g->cap == 2 ? CAIRO_LINE_CAP_SQUARE : CAIRO_LINE_CAP_BUTT);
	cairo_set_line_join(r->cr, g->join == 1 ? CAIRO_LINE_JOIN_ROUND : g->join == 2 ? CAIRO_LINE_JOIN_BEVEL : CAIRO_LINE_JOIN_MITER);
	cairo_set_miter_limit(r->cr, g->miter < 1 ? 1 : g->miter);
	int zero = 1;
	for (int i = 0; i < g->ndash; i++) if (g->dash[i] > 0) zero = 0;
	cairo_set_dash(r->cr, g->ndash && !zero ? g->dash : NULL, g->ndash && !zero ? g->ndash : 0, g->dashoff);
}

/* fill：0 不填、1 非零、2 奇偶；stroke：是否描邊 */
static void paint_path(R *r, int fill, int stroke)
{
	cairo_t *cr = r->cr;
	cairo_set_matrix(cr, &GS->ctm);
	if (paint_begin(r)) {
		if (fill) {
			cairo_set_fill_rule(cr, fill == 2 ? CAIRO_FILL_RULE_EVEN_ODD : CAIRO_FILL_RULE_WINDING);
			set_source(r, 0, &GS->ctm);
			if (stroke) cairo_fill_preserve(cr);
			else cairo_fill_preserve(cr);
		}
		if (stroke) {
			apply_stroke_style(r);
			set_source(r, 1, &GS->ctm);
			cairo_stroke_preserve(cr);
		}
		paint_end(r);
	}
	if (r->clip_pending) {
		cairo_set_fill_rule(cr, r->clip_rule == 2 ? CAIRO_FILL_RULE_EVEN_ODD : CAIRO_FILL_RULE_WINDING);
		cairo_clip(cr);
		r->clip_pending = 0;
	}
	cairo_new_path(cr);
}

/* ------------------------------------------------------------------ */
/* 文字                                                                */
/* ------------------------------------------------------------------ */

static void add_char(R *r, const cairo_matrix_t *trm_text, double x, double w, double asc, double desc, double size, const PdfGlyph *g, int vert,
                     int coff, int clen, double tadv, double rise)
{
	if (!r->text || !g->nuni) return;
	double ox = x, oy = rise;
	cairo_matrix_transform_point(trm_text, &ox, &oy);
	GState *gs = GS;
	float rgb[3] = { 0, 0, 0 };
	if (gs->fcs && gs->fcs->kind != CS_PATTERN) pdf_cs_rgb(gs->fcs, gs->fc, rgb);
	unsigned packed = (unsigned)(CLAMPF(rgb[0]) * 255 + 0.5) << 16 | (unsigned)(CLAMPF(rgb[1]) * 255 + 0.5) << 8 | (unsigned)(CLAMPF(rgb[2]) * 255 + 0.5);
	PdfText *t = r->text;
	/* 字的四個角（文字空間）→ 使用者空間 */
	double xs[4] = { x, x + w, x, x + w }, ys[4] = { desc, desc, asc, asc };
	double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
	for (int i = 0; i < 4; i++) {
		double px = xs[i], py = ys[i];
		if (vert) { px = xs[i] - w / 2; py = ys[i]; }
		cairo_matrix_transform_point(trm_text, &px, &py);
		if (px < x0) x0 = px;
		if (px > x1) x1 = px;
		if (py < y0) y0 = py;
		if (py > y1) y1 = py;
	}
	int n = g->nuni;
	for (int k = 0; k < n; k++) {
		if (t->n == t->cap) {
			int cap = t->cap ? t->cap * 2 : 1024;
			PdfChar *nc = realloc(t->c, (size_t)cap * sizeof *nc);
			if (!nc) return;
			t->c = nc;
			if (r->want_ctm) {
				float *nm = realloc(t->ctm, (size_t)cap * 6 * sizeof *nm);
				if (!nm) return;
				t->ctm = nm;
			}
			t->cap = cap;
		}
		if (r->want_ctm && t->ctm) {
			float *m = t->ctm + (size_t)t->n * 6;
			cairo_matrix_t *cm = &gs->ctm;
			m[0] = (float)cm->xx; m[1] = (float)cm->yx; m[2] = (float)cm->xy; m[3] = (float)cm->yy; m[4] = (float)cm->x0; m[5] = (float)cm->y0;
		}
		PdfChar *c = &t->c[t->n++];
		memset(c, 0, sizeof *c);
		double fx0 = x0 + (x1 - x0) * k / n, fx1 = x0 + (x1 - x0) * (k + 1) / n;
		c->x0 = (float)fx0; c->x1 = (float)fx1; c->y0 = (float)y0; c->y1 = (float)y1;
		c->size = (float)size;
		c->uni = g->uni[k];
		c->vert = (unsigned char)vert;
		c->sop = r->depth == 0 ? (int)r->cur_op : -1;
		c->sbt = r->depth == 0 ? (int)r->cur_bt : -1;
		c->top = (int)r->cur_op;
		c->elem = (unsigned short)r->cur_elem;
		c->coff = coff;
		c->clen = (unsigned char)clen;
		c->tadv = (float)tadv;
		c->ox = (float)ox;
		c->oy = (float)oy;
		c->angle = (float)atan2(trm_text->yx, trm_text->xx);
		c->rgb = packed;
		c->alpha = (unsigned char)(CLAMPF(gs->fa) * 255 + 0.5);
		if (k == 0 && r->pending_space) { c->space_before = 2; r->pending_space = 0; }
	}
}

static void flush_glyphs(R *r, cairo_glyph_t *gl, int n, PdfFont *font, const cairo_matrix_t *tmat, double fs, double th)
{
	if (!n || r->nodraw || r->hidden) return;
	cairo_font_face_t *ff = pdf_font_face(font);
	if (!ff) return;
	GState *g = GS;
	int mode = g->tmode;
	if (mode == 3 || mode == 7) {
		if (mode == 7) goto clip_only;
		return;
	}
	cairo_t *cr = r->cr;
	cairo_set_matrix(cr, tmat);
	cairo_set_font_face(cr, ff);
	cairo_matrix_t fm;
	cairo_matrix_init(&fm, fs * th, 0, 0, -fs, 0, 0);
	if (fabs(fs * th) < 1e-9 || fabs(fs) < 1e-9) return;
	cairo_set_font_matrix(cr, &fm);
	if (paint_begin(r)) {
		if (mode == 0 || mode == 2 || mode == 4 || mode == 6) {
			set_source(r, 0, tmat);
			cairo_show_glyphs(cr, gl, n);
		}
		if (mode == 1 || mode == 2 || mode == 5 || mode == 6) {
			cairo_new_path(cr);
			cairo_glyph_path(cr, gl, n);
			cairo_set_matrix(cr, &g->ctm);
			apply_stroke_style(r);
			set_source(r, 1, &g->ctm);
			cairo_stroke(cr);
			cairo_set_matrix(cr, tmat);
		}
		paint_end(r);
	}
	if (mode < 4) return;
clip_only:
	/* 4～7：字的外形加進剪裁範圍（ET 時套用） */
	if (r->ntextclip < (int)(sizeof r->textclip / sizeof r->textclip[0])) {
		cairo_set_matrix(r->cr, tmat);
		cairo_set_font_face(r->cr, ff);
		cairo_matrix_init(&fm, fs * th, 0, 0, -fs, 0, 0);
		cairo_set_font_matrix(r->cr, &fm);
		cairo_new_path(r->cr);
		cairo_glyph_path(r->cr, gl, n);
		cairo_identity_matrix(r->cr);
		r->textclip[r->ntextclip++] = cairo_copy_path(r->cr);
		cairo_new_path(r->cr);
	}
	r->textclip_any = 1;
}

static void type3_glyph(R *r, PdfFont *font, const PdfGlyph *gl, const cairo_matrix_t *tmat, double x, double y, double fs, double th)
{
	PObj *procs, *res;
	double fm[6];
	if (!pdf_font_type3(font, &procs, fm, &res) || r->depth >= MAXFORM - 1 || r->hidden) return;
	PObj *proc = pdf_resolve(r->p, pdf_font_charproc(font, gl->code));
	if (proc->t != PO_STREAM) return;
	if (r->nodraw) return;
	for (int i = 0; i < r->depth; i++) if (r->forms[i] == proc) return;   /* 字形程序裡又用到自己 */
	/* 字形空間 → 文字空間（FontMatrix × 字的大小 × 位置） → 裝置 */
	cairo_matrix_t m, f, s;
	cairo_matrix_init(&f, fm[0], fm[1], fm[2], fm[3], fm[4], fm[5]);
	cairo_matrix_init(&s, fs * th, 0, 0, fs, x, y);
	cairo_matrix_multiply(&m, &f, &s);
	cairo_matrix_multiply(&m, &m, tmat);
	size_t len;
	unsigned char *data = pdf_stream(r->p, proc, &len);
	if (!data) return;
	push(r);
	GS->ctm = m;
	int save_d1 = r->type3_d1, save_in = r->in_text;
	cairo_matrix_t save_tm = r->tm, save_tlm = r->tlm;
	r->in_text = 0;
	r->forms[r->depth++] = proc;
	run(r, data, len, res && res->t == PO_DICT ? res : NULL);
	r->depth--;
	r->in_text = save_in;
	r->tm = save_tm;
	r->tlm = save_tlm;
	r->type3_d1 = save_d1;
	pop(r);
	free(data);
}

static void show_text(R *r, const unsigned char *s, int n)
{
	GState *g = GS;
	PdfFont *font = g->font;
	if (!font) return;
	double fs = g->fs, th = g->th, tc = g->tc, tw = g->tw, rise = g->trise;
	int vert = pdf_font_wmode(font);
	cairo_matrix_t tmat;   /* 文字空間 → 裝置 */
	cairo_matrix_multiply(&tmat, &r->tm, &g->ctm);
	/* 收集文字用：文字空間 → 使用者（頁面）空間 */
	cairo_matrix_t tuser = tmat;
	cairo_glyph_t gl[256];
	int ng = 0;
	double x = 0, y = 0;
	PObj *procs, *t3res;
	double t3fm[6];
	int t3 = pdf_font_type3(font, &procs, t3fm, &t3res);
	double asc = 0.85, desc = -0.2;
	for (int i = 0; i < n;) {
		PdfGlyph G;
		int used = pdf_font_glyph(font, s + i, n - i, &G);
		if (used <= 0) break;
		int coff = i;
		i += used;
		double sp = G.space ? tw : 0;
		double tadv = fs ? G.w + (tc + sp) * 1000.0 / fs : G.w;
		if (!vert) {
			double adv = (G.w / 1000.0 * fs + tc + sp) * th;
			if (r->text) add_char(r, &tuser, x, G.w / 1000.0 * fs * th, asc * fs + rise, desc * fs + rise, fs * mat_scale(&tuser), &G, 0,
			                      coff, used, tadv, rise);
			if (t3) {
				if (ng) { flush_glyphs(r, gl, ng, font, &tmat, fs, th); ng = 0; }
				type3_glyph(r, font, &G, &tmat, x, rise, fs, th);
			} else if (G.gid > 0) {
				if (ng == 256) { flush_glyphs(r, gl, ng, font, &tmat, fs, th); ng = 0; }
				gl[ng].index = (unsigned long)G.gid;
				gl[ng].x = x;
				gl[ng].y = rise;
				ng++;
			}
			x += adv;
		} else {
			double ox = -G.ox / 1000.0 * fs, oy = -G.oy / 1000.0 * fs;
			if (r->text) add_char(r, &tuser, x + ox, G.w / 1000.0 * fs, y + oy + fs * 0.88, y + oy - fs * 0.12, fs * mat_scale(&tuser), &G, 1, coff, used, tadv, y);
			if (G.gid > 0) {
				if (ng == 256) { flush_glyphs(r, gl, ng, font, &tmat, fs, th); ng = 0; }
				gl[ng].index = (unsigned long)G.gid;
				gl[ng].x = x + ox;
				gl[ng].y = y + oy;
				ng++;
			}
			y += G.wy / 1000.0 * fs + tc + sp;
		}
	}
	flush_glyphs(r, gl, ng, font, &tmat, fs, th);
	/* 移動文字矩陣 */
	cairo_matrix_t tr;
	cairo_matrix_init_translate(&tr, x, y);
	cairo_matrix_multiply(&r->tm, &tr, &r->tm);
}

static void show_array(R *r, PObj *a)
{
	GState *g = GS;
	int vert = g->font ? pdf_font_wmode(g->font) : 0;
	for (int i = 0; i < pdf_len(a); i++) {
		PObj *e = a->u.a.v[i];
		r->cur_elem = i;
		if (e->t == PO_STR) show_text(r, (unsigned char *)e->u.s.s, e->u.s.n);
		else if (e->t == PO_INT || e->t == PO_REAL) {
			double v = pdf_num(e, 0) / 1000.0 * g->fs;
			cairo_matrix_t tr;
			if (vert) cairo_matrix_init_translate(&tr, 0, -v);
			else cairo_matrix_init_translate(&tr, -v * g->th, 0);
			cairo_matrix_multiply(&r->tm, &tr, &r->tm);
			/* 收集文字：明顯的間隔當成空白（不少 PDF 用 TJ 的數字代替空白字） */
			if (r->text && -pdf_num(e, 0) > 200) r->pending_space = 1;
		}
	}
}

static void end_text(R *r)
{
	r->in_text = 0;
	if (!r->textclip_any) return;
	cairo_t *cr = r->cr;
	if (!r->nodraw) {
		cairo_save(cr);
		cairo_identity_matrix(cr);
		cairo_new_path(cr);
		for (int i = 0; i < r->ntextclip; i++) cairo_append_path(cr, r->textclip[i]);
		cairo_restore(cr);
		/* 路徑已經是裝置座標，剪裁跟著 q／Q 走 */
		cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
		cairo_clip(cr);
	}
	for (int i = 0; i < r->ntextclip; i++) cairo_path_destroy(r->textclip[i]);
	r->ntextclip = 0;
	r->textclip_any = 0;
}

/* ------------------------------------------------------------------ */
/* 圖片、XObject                                                        */
/* ------------------------------------------------------------------ */

static void draw_image(R *r, PObj *obj, PObj *res, const unsigned char *raw, size_t rawn)
{
	if (r->nodraw || r->hidden) return;
	GState *g = GS;
	/* 圖在裝置上大約多大：決定要不要先縮小 */
	cairo_matrix_t *m = &g->ctm;
	double dw = sqrt(m->xx * m->xx + m->yx * m->yx), dh = sqrt(m->xy * m->xy + m->yy * m->yy);
	int maxw = (int)ceil(dw) + 1, maxh = (int)ceil(dh) + 1;
	PdfImg img;
	if (pdf_image_load(r->p, obj, res, raw, rawn, maxw, maxh, &img)) {
		/* 解不出來（例如沒有 JBIG2 函式庫）：畫淡灰框，讓人知道這裡有東西 */
		cairo_set_matrix(r->cr, m);
		cairo_rectangle(r->cr, 0, 0, 1, 1);
		cairo_set_source_rgba(r->cr, 0.85, 0.85, 0.85, 0.6);
		cairo_fill(r->cr);
		return;
	}
	int iw = cairo_image_surface_get_width(img.s), ih = cairo_image_surface_get_height(img.s);
	cairo_t *cr = r->cr;
	cairo_matrix_t im = *m;
	cairo_matrix_translate(&im, 0, 1);
	cairo_matrix_scale(&im, 1.0 / iw, -1.0 / ih);
	cairo_pattern_t *pat = cairo_pattern_create_for_surface(img.s);
	cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD);
	/* 放大很多倍的小圖（例如 1 位元的掃描、圖示）要保持銳利；縮小用 GOOD（會做區塊平均） */
	double sx = dw / iw, sy = dh / ih;
	cairo_pattern_set_filter(pat, (sx > 3 && sy > 3 && !img.interpolate && (iw < 64 || ih < 64)) ? CAIRO_FILTER_FAST : CAIRO_FILTER_GOOD);
	if (paint_begin(r)) {
		cairo_set_matrix(cr, &im);
		cairo_rectangle(cr, 0, 0, iw, ih);
		if (img.stencil) {
			cairo_save(cr);
			cairo_clip(cr);
			set_source(r, 0, &im);
			cairo_mask(cr, pat);
			cairo_restore(cr);
		} else {
			cairo_save(cr);
			cairo_clip(cr);
			cairo_set_source(cr, pat);
			cairo_paint_with_alpha(cr, g->fa);
			cairo_restore(cr);
		}
		cairo_new_path(cr);
		paint_end(r);
	}
	cairo_pattern_destroy(pat);
	cairo_surface_destroy(img.s);
}

/* 圖層（Optional Content）：這個 OCG／OCMD 現在是不是關著 */
typedef struct { PObj **off; int noff; int base_off; PObj **on; int non; } OcgState;

static void ocg_init(Pdf *p)
{
	if (p->ocg) return;
	OcgState *s = pa_alloc(&p->ar, sizeof *s);
	if (!s) return;
	PObj *d = pdf_get(p, pdf_get(p, p->root, "OCProperties"), "D");
	s->base_off = pdf_is_name(pdf_get(p, d, "BaseState"), "OFF");
	PObj *off = pdf_get(p, d, "OFF"), *on = pdf_get(p, d, "ON");
	s->noff = pdf_len(off);
	s->off = pa_alloc(&p->ar, (size_t)(s->noff + 1) * sizeof *s->off);
	for (int i = 0; s->off && i < s->noff; i++) s->off[i] = pdf_at(p, off, i);
	s->non = pdf_len(on);
	s->on = pa_alloc(&p->ar, (size_t)(s->non + 1) * sizeof *s->on);
	for (int i = 0; s->on && i < s->non; i++) s->on[i] = pdf_at(p, on, i);
	p->ocg = s;
}

static int ocg_hidden(R *r, PObj *oc, int depth)
{
	Pdf *p = r->p;
	oc = pdf_resolve(p, oc);
	if (oc->t != PO_DICT || depth > 8) return 0;
	ocg_init(p);
	OcgState *s = p->ocg;
	if (!s) return 0;
	if (pdf_is_name(pdf_get(p, oc, "Type"), "OCMD")) {
		PObj *ocgs = pdf_get(p, oc, "OCGs");
		const char *pol = pdf_name(pdf_get(p, oc, "P"));
		int n = ocgs->t == PO_ARRAY ? ocgs->u.a.n : 1, on = 0, off = 0;
		for (int i = 0; i < n; i++) {
			PObj *g = ocgs->t == PO_ARRAY ? pdf_at(p, ocgs, i) : ocgs;
			if (g->t != PO_DICT) continue;
			if (ocg_hidden(r, g, depth + 1)) off++; else on++;
		}
		if (!pol || !strcmp(pol, "AnyOn")) return on == 0 && off > 0;
		if (!strcmp(pol, "AllOn")) return off > 0;
		if (!strcmp(pol, "AnyOff")) return off == 0;
		if (!strcmp(pol, "AllOff")) return on > 0;
		return 0;
	}
	for (int i = 0; i < s->noff; i++) if (s->off[i] == oc) return 1;
	if (s->base_off) { for (int i = 0; i < s->non; i++) if (s->on[i] == oc) return 0; return 1; }
	return 0;
}

static void draw_form(R *r, PObj *form, PObj *parent_res, int is_pattern, const cairo_matrix_t *ctm_override)
{
	Pdf *p = r->p;
	form = pdf_resolve(p, form);
	if (form->t != PO_STREAM || r->depth >= MAXFORM - 1) return;
	for (int i = 0; i < r->depth; i++) if (r->forms[i] == form) return;   /* 自己畫自己 */
	if (!is_pattern && ocg_hidden(r, pdf_get(p, form, "OC"), 0)) return;
	size_t len;
	unsigned char *data = pdf_stream(p, form, &len);
	if (!data) return;
	PObj *res = pdf_get(p, form, "Resources");
	if (res->t != PO_DICT) res = parent_res;
	push(r);
	if (ctm_override) GS->ctm = *ctm_override;
	double m[6];
	if (!is_pattern && pdf_matrix(p, pdf_get(p, form, "Matrix"), m)) {
		cairo_matrix_t fm;
		cairo_matrix_init(&fm, m[0], m[1], m[2], m[3], m[4], m[5]);
		cairo_matrix_multiply(&GS->ctm, &fm, &GS->ctm);
	}
	double bb[4];
	if (!is_pattern && !r->nodraw && pdf_rect(p, pdf_get(p, form, "BBox"), bb)) {
		cairo_set_matrix(r->cr, &GS->ctm);
		cairo_new_path(r->cr);
		cairo_rectangle(r->cr, bb[0], bb[1], bb[2] - bb[0], bb[3] - bb[1]);
		cairo_clip(r->cr);
	}
	/* 透明群組：整組一起套用透明度、混合模式、軟遮罩 */
	PObj *grp = pdf_get(p, form, "Group");
	int group = !is_pattern && !r->nodraw && pdf_is_name(pdf_get(p, grp, "S"), "Transparency") &&
	            (GS->fa < 1 || GS->op != CAIRO_OPERATOR_OVER || GS->smask);
	double ga = GS->fa;
	cairo_operator_t gop = GS->op;
	cairo_surface_t *gmask = GS->smask;
	if (group) {
		cairo_push_group(r->cr);
		GS->fa = GS->sa = 1;
		GS->op = CAIRO_OPERATOR_OVER;
		GS->smask = NULL;
	}
	cairo_matrix_t save_base = r->base;
	r->base = GS->ctm;
	r->forms[r->depth++] = form;
	int save_text = r->in_text;
	cairo_matrix_t save_tm = r->tm, save_tlm = r->tlm;
	r->in_text = 0;
	run(r, data, len, res);
	r->in_text = save_text;
	r->tm = save_tm;
	r->tlm = save_tlm;
	r->depth--;
	r->base = save_base;
	if (group) {
		/* 群組的圖樣對應的是現在的座標系：先設成來源（鎖住），要用裝置座標的遮罩時才換矩陣 */
		cairo_pattern_t *pat = cairo_pop_group(r->cr);
		GS->smask = gmask;
		cairo_save(r->cr);
		cairo_set_operator(r->cr, gop);
		if (gmask) {
			cairo_push_group(r->cr);
			cairo_set_source(r->cr, pat);
			cairo_paint_with_alpha(r->cr, ga);
			cairo_pattern_t *p2 = cairo_pop_group(r->cr);
			cairo_set_source(r->cr, p2);
			cairo_identity_matrix(r->cr);
			cairo_mask_surface(r->cr, gmask, 0, 0);
			cairo_pattern_destroy(p2);
		} else {
			cairo_set_source(r->cr, pat);
			cairo_paint_with_alpha(r->cr, ga);
		}
		cairo_restore(r->cr);
		cairo_pattern_destroy(pat);
	}
	pop(r);
	free(data);
}

static void do_xobject(R *r, const char *name, PObj *res)
{
	Pdf *p = r->p;
	PObj *raw = pdf_dict_raw(pdf_get(p, res, "XObject"), name);
	PObj *x = pdf_resolve(p, raw);
	if (x->t != PO_STREAM) return;
	const char *sub = pdf_name(pdf_get(p, x, "Subtype"));
	if (!sub) return;
	if (!strcmp(sub, "Image")) {
		if (ocg_hidden(r, pdf_get(p, x, "OC"), 0)) return;
		draw_image(r, x, res, NULL, 0);
	} else if (!strcmp(sub, "Form")) draw_form(r, x, res, 0, NULL);
}

/* 行內影像：BI … ID 資料 EI */
/* 行內影像：BI 之後讀字典到 ID，找到資料的範圍，lx 停在 EI 後面；失敗 -1 */
int pdf_inline_image(Pdf *p, PdfLex *lx, PObj **dict, const unsigned char **data, size_t *len)
{
	PObj *d = pdf_new(lx->ar, PO_DICT);
	*dict = d;
	for (;;) {
		PObj *k = pdf_parse_obj(lx, 1);
		if (k->t == PO_EOF || k->t == PO_ERR) return -1;
		if (k->t == PO_OP && !strcmp(k->u.s.s, "ID")) break;
		if (k->t != PO_NAME) continue;
		PObj *v = pdf_parse_obj(lx, 1);
		if (v->t == PO_EOF) return -1;
		/* 縮寫的色彩空間名稱照樣可以用；I 是 Interpolate 也可能是 Indexed，看鍵 */
		pdf_dict_put(lx->ar, d, k->u.s.s, v);
	}
	if (lx->p < lx->end && (*lx->p == ' ' || *lx->p == '\n' || *lx->p == '\r' || *lx->p == '\t')) {
		if (*lx->p == '\r' && lx->p + 1 < lx->end && lx->p[1] == '\n') lx->p++;
		lx->p++;
	}
	const unsigned char *start = lx->p, *end = NULL;
	long long L = pdf_int(pdf_get2(p, d, "Length", "L"), -1);
	if (L >= 0 && start + L <= lx->end) end = start + L;
	if (!end) {
		/* 找「空白 EI 空白」：後面接的要像運算子才算 */
		for (const unsigned char *s = start; s + 2 <= lx->end; s++) {
			if (s[0] != 'E' || s[1] != 'I') continue;
			if (s > start && !(s[-1] == ' ' || s[-1] == '\n' || s[-1] == '\r' || s[-1] == '\t')) continue;
			if (s + 2 < lx->end && !(s[2] == ' ' || s[2] == '\n' || s[2] == '\r' || s[2] == '\t')) continue;
			/* 接下來 80 個位元組內不能有二進位垃圾 */
			int bin = 0;
			for (const unsigned char *t = s + 2; t < lx->end && t < s + 80; t++) if (*t < 9 || (*t > 13 && *t < 32) || *t > 126) bin = 1;
			if (bin) continue;
			end = s > start ? s - 1 : s;
			break;
		}
		if (!end) end = lx->end;
	}
	*data = start;
	*len = (size_t)(end - start);
	/* 跳過 EI */
	lx->p = end;
	while (lx->p + 1 < lx->end && !(lx->p[0] == 'E' && lx->p[1] == 'I')) lx->p++;
	lx->p = lx->p + 2 <= lx->end ? lx->p + 2 : lx->end;
	return 0;
}

static void inline_image(R *r, PdfLex *lx, PObj *res)
{
	PObj *d;
	const unsigned char *data;
	size_t len;
	if (pdf_inline_image(r->p, lx, &d, &data, &len)) return;
	if (!r->hidden && !r->nodraw) draw_image(r, d, res, data, len);
}

/* ------------------------------------------------------------------ */
/* ExtGState                                                            */
/* ------------------------------------------------------------------ */

static cairo_operator_t blend_op(const char *n)
{
	static const struct { const char *n; cairo_operator_t op; } m[] = {
		{ "Multiply", CAIRO_OPERATOR_MULTIPLY }, { "Screen", CAIRO_OPERATOR_SCREEN }, { "Overlay", CAIRO_OPERATOR_OVERLAY },
		{ "Darken", CAIRO_OPERATOR_DARKEN }, { "Lighten", CAIRO_OPERATOR_LIGHTEN }, { "ColorDodge", CAIRO_OPERATOR_COLOR_DODGE },
		{ "ColorBurn", CAIRO_OPERATOR_COLOR_BURN }, { "HardLight", CAIRO_OPERATOR_HARD_LIGHT }, { "SoftLight", CAIRO_OPERATOR_SOFT_LIGHT },
		{ "Difference", CAIRO_OPERATOR_DIFFERENCE }, { "Exclusion", CAIRO_OPERATOR_EXCLUSION }, { "Hue", CAIRO_OPERATOR_HSL_HUE },
		{ "Saturation", CAIRO_OPERATOR_HSL_SATURATION }, { "Color", CAIRO_OPERATOR_HSL_COLOR }, { "Luminosity", CAIRO_OPERATOR_HSL_LUMINOSITY },
	};
	for (unsigned i = 0; n && i < sizeof m / sizeof m[0]; i++) if (!strcmp(n, m[i].n)) return m[i].op;
	return CAIRO_OPERATOR_OVER;
}

static void ext_gstate(R *r, PObj *e, PObj *res)
{
	Pdf *p = r->p;
	e = pdf_resolve(p, e);
	if (e->t != PO_DICT) return;
	GState *g = GS;
	PObj *v;
	if ((v = pdf_get(p, e, "LW"))->t != PO_NULL) g->lw = pdf_num(v, g->lw);
	if ((v = pdf_get(p, e, "LC"))->t != PO_NULL) g->cap = (int)pdf_int(v, 0);
	if ((v = pdf_get(p, e, "LJ"))->t != PO_NULL) g->join = (int)pdf_int(v, 0);
	if ((v = pdf_get(p, e, "ML"))->t != PO_NULL) g->miter = pdf_num(v, 10);
	if ((v = pdf_get(p, e, "D"))->t == PO_ARRAY) {
		PObj *arr = pdf_at(p, v, 0);
		g->ndash = 0;
		for (int i = 0; i < pdf_len(arr) && i < 16; i++) g->dash[g->ndash++] = pdf_num(pdf_at(p, arr, i), 0);
		g->dashoff = pdf_num(pdf_at(p, v, 1), 0);
	}
	if ((v = pdf_get(p, e, "CA"))->t != PO_NULL) g->sa = pdf_num(v, 1);
	if ((v = pdf_get(p, e, "ca"))->t != PO_NULL) g->fa = pdf_num(v, 1);
	if ((v = pdf_get(p, e, "BM"))->t != PO_NULL) g->op = blend_op(pdf_name(v->t == PO_ARRAY ? pdf_at(p, v, 0) : v));
	if ((v = pdf_get(p, e, "Font"))->t == PO_ARRAY) {
		PdfFont *f = pdf_font_load(p, pdf_at(p, v, 0));
		if (f) { g->font = f; g->fs = pdf_num(pdf_at(p, v, 1), g->fs); }
	}
	v = pdf_get(p, e, "SMask");
	if (v->t == PO_DICT) make_smask(r, v, res);
	else if (pdf_is_name(v, "None") && g->smask) { cairo_surface_destroy(g->smask); g->smask = NULL; }
	if (g->sa < 0) g->sa = 0;
	if (g->sa > 1) g->sa = 1;
	if (g->fa < 0) g->fa = 0;
	if (g->fa > 1) g->fa = 1;
}

/* ------------------------------------------------------------------ */
/* 顏色運算子                                                          */
/* ------------------------------------------------------------------ */

static void set_cs(R *r, int stroke, PObj *name, PObj *res)
{
	if (r->ignore_color || r->type3_d1) return;
	PdfCS *cs = keep_cs(r, pdf_cs_load(r->p, name, res));
	if (!cs) return;
	GState *g = GS;
	if (stroke) { g->scs = cs; pdf_cs_default(cs, g->sc); g->spat = NULL; }
	else { g->fcs = cs; pdf_cs_default(cs, g->fc); g->fpat = NULL; }
}

static void set_color(R *r, int stroke, PObj **st, int n, PObj *res)
{
	if (r->ignore_color || r->type3_d1) return;
	GState *g = GS;
	float *c = stroke ? g->sc : g->fc;
	int k = 0;
	for (int i = 0; i < n && k < 32; i++) if (st[i]->t == PO_INT || st[i]->t == PO_REAL) c[k++] = (float)pdf_num(st[i], 0);
	if (n && st[n - 1]->t == PO_NAME) {
		PObj *pat = res_get(r, res, "Pattern", st[n - 1]->u.s.s);
		if (stroke) g->spat = pat->t != PO_NULL ? pat : NULL;
		else g->fpat = pat->t != PO_NULL ? pat : NULL;
	}
}

static void set_device(R *r, int stroke, int kind, PObj **st, int n)
{
	if (r->ignore_color || r->type3_d1) return;
	GState *g = GS;
	const PdfCS *cs = pdf_cs_device(kind);
	float *c = stroke ? g->sc : g->fc;
	for (int i = 0; i < cs->n && i < n; i++) c[i] = (float)pdf_num(st[i], 0);
	if (stroke) { g->scs = (PdfCS *)cs; g->spat = NULL; }
	else { g->fcs = (PdfCS *)cs; g->fpat = NULL; }
}

/* ------------------------------------------------------------------ */
/* 直譯                                                                */
/* ------------------------------------------------------------------ */

static double num(PObj **st, int n, int i) { return i < n ? pdf_num(st[i], 0) : 0; }

static void do_sh(R *r, PObj *name, PObj *res)
{
	if (r->nodraw || r->hidden || name->t != PO_NAME) return;
	PObj *sh = res_get(r, res, "Shading", name->u.s.s);
	if (sh->t != PO_DICT && sh->t != PO_STREAM) return;
	cairo_pattern_t *pat = shading_pattern(r, sh, res);
	if (!pat) return;
	cairo_t *cr = r->cr;
	cairo_save(cr);
	cairo_set_matrix(cr, &GS->ctm);
	double bb[4];
	if (pdf_rect(r->p, pdf_get(r->p, sh, "BBox"), bb)) { cairo_rectangle(cr, bb[0], bb[1], bb[2] - bb[0], bb[3] - bb[1]); cairo_clip(cr); }
	if (paint_begin(r)) {
		cairo_set_source(cr, pat);
		cairo_paint_with_alpha(cr, GS->fa);
		paint_end(r);
	}
	cairo_restore(cr);
	cairo_pattern_destroy(pat);
}

static void run(R *r, const unsigned char *data, size_t len, PObj *res)
{
	PdfArena ar = { 0 };   /* 這一層的運算元（裡面的層可能還拿著外層的陣列，例如 TJ 遇到 Type3，所以每層各一個） */
	PdfLex lx = { data, data + len, data, r->p, &ar, -1, 0 };
	PObj *st[MAXOPS];
	int n = 0, base = r->gsp, in_path = 0;
	cairo_t *cr = r->cr;
	size_t ostart = 0;
	for (;;) {
		if (r->cancel && *r->cancel) break;
		if (r->ops > MAXTOTALOPS) break;   /* 表單或 Type3 一層套一層、每層畫很多次：不要畫到天荒地老 */
		if (!n && r->text && r->depth == 0) { pdf_skip_ws(&lx); ostart = (size_t)(lx.p - lx.start); }
		PObj *o = pdf_parse_obj(&lx, 1);
		if (o->t == PO_EOF) break;
		if (o->t == PO_ERR) { n = 0; continue; }
		if (o->t != PO_OP) {
			if (n == MAXOPS) { memmove(st, st + 1, (MAXOPS - 1) * sizeof *st); n--; }
			st[n++] = o;
			continue;
		}
		const char *op = o->u.s.s;
		GState *g = GS;
		r->ops++;
		if (r->text && r->depth == 0) {
			r->cur_op = (long)ostart;
			if (op[0] == 'B' && op[1] == 'T' && !op[2]) r->cur_bt = (long)ostart;
		}
		switch (op[0]) {
		case 'q': if (!op[1]) push(r); break;
		case 'Q': if (!op[1] && r->gsp > base) pop(r); break;
		case 'c':
			if (!strcmp(op, "cm") && n >= 6) {
				cairo_matrix_t m;
				cairo_matrix_init(&m, num(st, n, n - 6), num(st, n, n - 5), num(st, n, n - 4), num(st, n, n - 3), num(st, n, n - 2), num(st, n, n - 1));
				cairo_matrix_multiply(&g->ctm, &m, &g->ctm);
			} else if (!op[1] && n >= 6 && !r->nodraw) {
				if (!in_path) { cairo_set_matrix(cr, &g->ctm); in_path = 1; }
				cairo_curve_to(cr, num(st, n, n - 6), num(st, n, n - 5), num(st, n, n - 4), num(st, n, n - 3), num(st, n, n - 2), num(st, n, n - 1));
			} else if (!strcmp(op, "cs") && n >= 1) set_cs(r, 0, st[n - 1], res);
			break;
		case 'm':
			if (!op[1] && n >= 2 && !r->nodraw) {
				if (!in_path) { cairo_set_matrix(cr, &g->ctm); in_path = 1; }
				cairo_move_to(cr, num(st, n, n - 2), num(st, n, n - 1));
			}
			break;
		case 'l':
			if (!op[1] && n >= 2 && !r->nodraw) {
				if (!in_path) { cairo_set_matrix(cr, &g->ctm); in_path = 1; }
				if (!cairo_has_current_point(cr)) cairo_move_to(cr, num(st, n, n - 2), num(st, n, n - 1));
				else cairo_line_to(cr, num(st, n, n - 2), num(st, n, n - 1));
			}
			break;
		case 'v': case 'y':
			if (!op[1] && n >= 4 && !r->nodraw) {
				if (!in_path) { cairo_set_matrix(cr, &g->ctm); in_path = 1; }
				double cx = 0, cy = 0;
				if (cairo_has_current_point(cr)) cairo_get_current_point(cr, &cx, &cy);
				if (op[0] == 'v') cairo_curve_to(cr, cx, cy, num(st, n, n - 4), num(st, n, n - 3), num(st, n, n - 2), num(st, n, n - 1));
				else cairo_curve_to(cr, num(st, n, n - 4), num(st, n, n - 3), num(st, n, n - 2), num(st, n, n - 1), num(st, n, n - 2), num(st, n, n - 1));
			}
			break;
		case 'h': if (!op[1] && !r->nodraw && cairo_has_current_point(cr)) cairo_close_path(cr); break;
		case 'r':
			if (!strcmp(op, "re") && n >= 4 && !r->nodraw) {
				if (!in_path) { cairo_set_matrix(cr, &g->ctm); in_path = 1; }
				cairo_rectangle(cr, num(st, n, n - 4), num(st, n, n - 3), num(st, n, n - 2), num(st, n, n - 1));
			} else if (!strcmp(op, "rg") && n >= 3) set_device(r, 0, CS_RGB, st + n - 3, 3);
			break;
		case 'S':
			if (!op[1]) { if (!r->nodraw) paint_path(r, 0, 1); in_path = 0; }
			else if (!strcmp(op, "SC") || !strcmp(op, "SCN")) set_color(r, 1, st, n, res);
			break;
		case 's':
			if (!op[1]) { if (!r->nodraw) { if (cairo_has_current_point(cr)) cairo_close_path(cr); paint_path(r, 0, 1); } in_path = 0; }
			else if (!strcmp(op, "sc") || !strcmp(op, "scn")) set_color(r, 0, st, n, res);
			else if (!strcmp(op, "sh") && n >= 1) do_sh(r, st[n - 1], res);
			break;
		case 'f': case 'F':
			if (!r->nodraw) paint_path(r, op[1] == '*' ? 2 : 1, 0);
			in_path = 0;
			break;
		case 'B':
			if (!op[1] || !strcmp(op, "B*")) { if (!r->nodraw) paint_path(r, op[1] == '*' ? 2 : 1, 1); in_path = 0; }
			else if (!strcmp(op, "BT")) { r->in_text = 1; cairo_matrix_init_identity(&r->tm); r->tlm = r->tm; }
			else if (!strcmp(op, "BI")) inline_image(r, &lx, res);
			else if (!strcmp(op, "BDC") || !strcmp(op, "BMC")) {
				int hide = 0;
				if (op[1] == 'D' && n >= 2 && pdf_is_name(st[n - 2], "OC")) {
					PObj *prop = st[n - 1];
					if (prop->t == PO_NAME) prop = res_get(r, res, "Properties", prop->u.s.s);
					hide = ocg_hidden(r, prop, 0);
				}
				if (r->nmc < 64) r->mc_hidden_at[r->nmc] = hide;
				r->nmc++;
				if (hide) r->hidden++;
			} else if (!strcmp(op, "BX")) {}
			break;
		case 'b':
			if (!r->nodraw) { if (cairo_has_current_point(cr)) cairo_close_path(cr); paint_path(r, op[1] == '*' ? 2 : 1, 1); }
			in_path = 0;
			break;
		case 'n':
			if (!op[1]) {
				if (!r->nodraw) {
					if (r->clip_pending) {
						cairo_set_fill_rule(cr, r->clip_rule == 2 ? CAIRO_FILL_RULE_EVEN_ODD : CAIRO_FILL_RULE_WINDING);
						cairo_clip(cr);
						r->clip_pending = 0;
					}
					cairo_new_path(cr);
				}
				in_path = 0;
			}
			break;
		case 'W': if (!op[1] || !strcmp(op, "W*")) { r->clip_pending = 1; r->clip_rule = op[1] == '*' ? 2 : 1; } break;
		case 'w': if (!op[1] && n >= 1) g->lw = num(st, n, n - 1); break;
		case 'J': if (!op[1] && n >= 1) g->cap = (int)num(st, n, n - 1); break;
		case 'j': if (!op[1] && n >= 1) g->join = (int)num(st, n, n - 1); break;
		case 'M': if (!op[1] && n >= 1) g->miter = num(st, n, n - 1); break;
		case 'd':
			if (!op[1] && n >= 2 && st[n - 2]->t == PO_ARRAY) {
				g->ndash = 0;
				for (int i = 0; i < st[n - 2]->u.a.n && i < 16; i++) g->dash[g->ndash++] = pdf_num(st[n - 2]->u.a.v[i], 0);
				g->dashoff = num(st, n, n - 1);
			} else if (!strcmp(op, "d1")) r->type3_d1 = 1;
			break;
		case 'g':
			if (!op[1] && n >= 1) set_device(r, 0, CS_GRAY, st + n - 1, 1);
			else if (!strcmp(op, "gs") && n >= 1 && st[n - 1]->t == PO_NAME) ext_gstate(r, res_get(r, res, "ExtGState", st[n - 1]->u.s.s), res);
			break;
		case 'G': if (!op[1] && n >= 1) set_device(r, 1, CS_GRAY, st + n - 1, 1); break;
		case 'R': if (!strcmp(op, "RG") && n >= 3) set_device(r, 1, CS_RGB, st + n - 3, 3); break;
		case 'k': if (!op[1] && n >= 4) set_device(r, 0, CS_CMYK, st + n - 4, 4); break;
		case 'K': if (!op[1] && n >= 4) set_device(r, 1, CS_CMYK, st + n - 4, 4); break;
		case 'C': if (!strcmp(op, "CS") && n >= 1) set_cs(r, 1, st[n - 1], res); break;
		case 'D': if (!strcmp(op, "Do") && n >= 1 && st[n - 1]->t == PO_NAME) do_xobject(r, st[n - 1]->u.s.s, res); break;
		case 'E':
			if (!strcmp(op, "ET")) end_text(r);
			else if (!strcmp(op, "EMC")) {
				if (r->nmc > 0) { r->nmc--; if (r->nmc < 64 && r->mc_hidden_at[r->nmc]) r->hidden--; }
			}
			break;
		case 'T':
			switch (op[1]) {
			case 'c': if (n >= 1) g->tc = num(st, n, n - 1); break;
			case 'w': if (n >= 1) g->tw = num(st, n, n - 1); break;
			case 'z': if (n >= 1) g->th = num(st, n, n - 1) / 100; break;
			case 'L': if (n >= 1) g->tl = num(st, n, n - 1); break;
			case 'r': if (n >= 1) g->tmode = (int)num(st, n, n - 1); break;
			case 's': if (n >= 1) g->trise = num(st, n, n - 1); break;
			case 'f':
				if (n >= 2 && st[n - 2]->t == PO_NAME) {
					PdfFont *f = pdf_font_load(r->p, res_get(r, res, "Font", st[n - 2]->u.s.s));
					if (f) g->font = f;
					g->fs = num(st, n, n - 1);
				}
				break;
			case 'd': case 'D':
				if (n >= 2) {
					double tx = num(st, n, n - 2), ty = num(st, n, n - 1);
					if (op[1] == 'D') g->tl = -ty;
					cairo_matrix_t t;
					cairo_matrix_init_translate(&t, tx, ty);
					cairo_matrix_multiply(&r->tlm, &t, &r->tlm);
					r->tm = r->tlm;
				}
				break;
			case 'm':
				if (n >= 6) {
					cairo_matrix_init(&r->tlm, num(st, n, n - 6), num(st, n, n - 5), num(st, n, n - 4), num(st, n, n - 3), num(st, n, n - 2), num(st, n, n - 1));
					r->tm = r->tlm;
				}
				break;
			case '*': {
				cairo_matrix_t t;
				cairo_matrix_init_translate(&t, 0, -g->tl);
				cairo_matrix_multiply(&r->tlm, &t, &r->tlm);
				r->tm = r->tlm;
			} break;
			case 'j': if (n >= 1 && st[n - 1]->t == PO_STR) { r->cur_elem = 0; show_text(r, (unsigned char *)st[n - 1]->u.s.s, st[n - 1]->u.s.n); } break;
			case 'J': if (n >= 1 && st[n - 1]->t == PO_ARRAY) show_array(r, st[n - 1]); break;
			}
			break;
		case '\'': case '"':
			if (op[0] == '"' && n >= 3) { g->tw = num(st, n, n - 3); g->tc = num(st, n, n - 2); }
			{
				cairo_matrix_t t;
				cairo_matrix_init_translate(&t, 0, -g->tl);
				cairo_matrix_multiply(&r->tlm, &t, &r->tlm);
				r->tm = r->tlm;
			}
			if (n >= 1 && st[n - 1]->t == PO_STR) { r->cur_elem = 0; show_text(r, (unsigned char *)st[n - 1]->u.s.s, st[n - 1]->u.s.n); }
			break;
		default: break;
		}
		n = 0;
		/* 運算元用完就丟 */
		if (ar.used > (4u << 20)) pa_free(&ar);
	}
	pa_free(&ar);
	if (r->in_text && r->depth == 0) end_text(r);
	while (r->gsp > base) pop(r);
	if (!r->nodraw) cairo_new_path(cr);
}

/* ------------------------------------------------------------------ */
/* 註解的外觀                                                          */
/* ------------------------------------------------------------------ */

static void draw_annots(R *r, int page, int print)
{
	Pdf *p = r->p;
	PObj *annots = pdf_get(p, p->pages[page].dict, "Annots");
	for (int i = 0; i < pdf_len(annots); i++) {
		if (r->cancel && *r->cancel) return;
		PObj *a = pdf_at(p, annots, i);
		if (a->t != PO_DICT) continue;
		const char *sub = pdf_name(pdf_get(p, a, "Subtype"));
		if (!sub || !strcmp(sub, "Popup")) continue;
		long long fl = pdf_int(pdf_get(p, a, "F"), 0);
		if (fl & 2) continue;                       /* Hidden */
		if (!print && (fl & 32)) continue;          /* NoView */
		if (print && !(fl & 4)) continue;           /* 沒有 Print */
		if (ocg_hidden(r, pdf_get(p, a, "OC"), 0)) continue;
		PObj *ap = pdf_get(p, pdf_get(p, a, "AP"), "N");
		if (ap->t == PO_DICT) {   /* 好幾種狀態（勾選框）：看 /AS */
			const char *as = pdf_name(pdf_get(p, a, "AS"));
			ap = as ? pdf_get(p, ap, as) : &pdf_null;
		}
		if (ap->t != PO_STREAM) continue;
		double rect[4], bb[4], m[6] = { 1, 0, 0, 1, 0, 0 };
		if (!pdf_rect(p, pdf_get(p, a, "Rect"), rect) || !pdf_rect(p, pdf_get(p, ap, "BBox"), bb)) continue;
		pdf_matrix(p, pdf_get(p, ap, "Matrix"), m);
		/* 外觀的 BBox 經過 Matrix 之後的外框，對到 Rect */
		double xs[4] = { bb[0], bb[2], bb[0], bb[2] }, ys[4] = { bb[1], bb[1], bb[3], bb[3] };
		double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
		for (int k = 0; k < 4; k++) {
			double x = m[0] * xs[k] + m[2] * ys[k] + m[4], y = m[1] * xs[k] + m[3] * ys[k] + m[5];
			if (x < x0) x0 = x;
			if (x > x1) x1 = x;
			if (y < y0) y0 = y;
			if (y > y1) y1 = y;
		}
		if (x1 - x0 < 1e-6 || y1 - y0 < 1e-6) continue;
		cairo_matrix_t A, ctm;
		cairo_matrix_init(&A, (rect[2] - rect[0]) / (x1 - x0), 0, 0, (rect[3] - rect[1]) / (y1 - y0),
		                  rect[0] - x0 * (rect[2] - rect[0]) / (x1 - x0), rect[1] - y0 * (rect[3] - rect[1]) / (y1 - y0));
		cairo_matrix_multiply(&ctm, &A, &r->base);
		draw_form(r, ap, p->pages[page].res, 0, &ctm);
	}
}

/* ------------------------------------------------------------------ */
/* 對外                                                                */
/* ------------------------------------------------------------------ */

static void r_free(R *r)
{
	if (r->in_text) end_text(r);
	while (r->gsp > 0) pop(r);
	if (r->gs[0].smask) cairo_surface_destroy(r->gs[0].smask);
	for (int i = 0; i < r->ntextclip; i++) cairo_path_destroy(r->textclip[i]);
	for (int i = 0; i < r->ncss; i++) pdf_cs_free(r->css[i]);
	pa_free(&r->tmp);
	free(r);
}

cairo_surface_t *pdf_render(Pdf *p, int page, const PdfRenderOpts *o)
{
	if (page < 0 || page >= p->npages || o->scale <= 0) return NULL;
	double fw, fh;
	pdf_page_size(p, page, o->scale, o->rotate, &fw, &fh);
	int W = o->w > 0 ? o->w : (int)ceil(fw - 0.01), H = o->h > 0 ? o->h : (int)ceil(fh - 0.01);
	if (W < 1) W = 1;
	if (H < 1) H = 1;
	if (W > 32000 || H > 32000) return NULL;
	cairo_matrix_t m;
	pdf_page_ctm(p, page, o->scale, o->rotate, &m);
	m.x0 -= o->ox;
	m.y0 -= o->oy;
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, W, H);
	if (cairo_surface_status(s)) { cairo_surface_destroy(s); return NULL; }
	cairo_t *cr = cairo_create(s);
	setup_cr(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_paint(cr);
	R *r = calloc(1, sizeof *r);
	if (!r) { cairo_destroy(cr); return s; }
	r->p = p;
	r->cr = cr;
	r->w = W;
	r->h = H;
	r->base = m;
	r->cancel = o->cancel;
	gs_init(&r->gs[0], &m);
	size_t len;
	unsigned char *data = pdf_contents(p, p->pages[page].dict, &len);
	if (data) { run(r, data, len, p->pages[page].res); free(data); }
	if (o->annots && !(o->cancel && *o->cancel)) {
		/* 註解從頁面原本的座標與狀態開始畫：內容串流留下來的東西都不算
		 * （例如瀏覽器存的 PDF 最外層直接 cm 沒包 q…Q，沒還原就會畫錯位置、大小） */
		if (r->in_text) end_text(r);
		while (r->gsp > 0) pop(r);
		if (r->gs[0].smask) cairo_surface_destroy(r->gs[0].smask);
		gs_init(&r->gs[0], &r->base);
		cairo_identity_matrix(cr);
		cairo_reset_clip(cr);
		draw_annots(r, page, o->print);
	}
	r_free(r);
	cairo_destroy(cr);
	cairo_surface_flush(s);
	return s;
}

/* 文字：照內容串流的順序，標出換行與字和字之間的空白 */
static void text_flags(PdfText *t)
{
	for (int i = 1; i < t->n; i++) {
		PdfChar *a = &t->c[i - 1], *b = &t->c[i];
		float size = a->size < b->size ? a->size : b->size;
		if (size <= 0) size = 1;
		if (!b->vert) {
			float ay = (a->y0 + a->y1) / 2, by = (b->y0 + b->y1) / 2, h = a->y1 - a->y0 < b->y1 - b->y0 ? a->y1 - a->y0 : b->y1 - b->y0;
			if (h <= 0) h = size;
			if (fabsf(ay - by) > h * 0.5f || b->x0 < a->x0 - size * 0.5f) b->newline = 1;
			else if (b->x0 - a->x1 > size * 0.2f && a->uni != ' ' && b->uni != ' ') b->space_before = 1;
		} else {
			float ax = (a->x0 + a->x1) / 2, bx = (b->x0 + b->x1) / 2;
			if (fabsf(ax - bx) > size * 0.5f) b->newline = 1;
		}
		if (b->space_before & 2) b->space_before = a->uni != ' ' && b->uni != ' ';
	}
}

static int page_text(Pdf *p, int page, PdfText *out, int want_ctm);
int pdf_page_text(Pdf *p, int page, PdfText *out) { return page_text(p, page, out, 0); }
int pdf_page_text_ctm(Pdf *p, int page, PdfText *out) { return page_text(p, page, out, 1); }

static int page_text(Pdf *p, int page, PdfText *out, int want_ctm)
{
	memset(out, 0, sizeof *out);
	if (page < 0 || page >= p->npages) return -1;
	R *r = calloc(1, sizeof *r);
	if (!r) return -1;
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_A8, 1, 1);
	r->p = p;
	r->cr = cairo_create(s);
	r->w = r->h = 1;
	r->nodraw = 1;
	r->text = out;
	r->want_ctm = want_ctm;
	cairo_matrix_t id;
	cairo_matrix_init_identity(&id);
	r->base = id;
	gs_init(&r->gs[0], &id);
	size_t len;
	unsigned char *data = pdf_contents(p, p->pages[page].dict, &len);
	if (data) { run(r, data, len, p->pages[page].res); free(data); }
	cairo_t *cr = r->cr;
	r_free(r);
	cairo_destroy(cr);
	cairo_surface_destroy(s);
	text_flags(out);
	return 0;
}

void pdf_text_free(PdfText *t) { free(t->c); free(t->ctm); t->c = NULL; t->ctm = NULL; t->n = t->cap = 0; }
