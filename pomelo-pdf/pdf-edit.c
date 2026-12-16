/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-edit.c — 改文件：頁碼、註解（螢光筆、底線、刪除線、便利貼、文字方塊、畫筆、方框、橢圓、直線、箭頭）、
 * 簽名（手寫筆畫或圖片，做成印章註解）
 *
 * 文字用「向量字」：字形外框直接變成 PDF 路徑，不嵌入字型，什麼字都能寫（缺點是不能選取）。
 * 每個註解都附上外觀串流（/AP），所有閱讀器看起來都一樣。
 * 頁面有 /Rotate 時，文字與簽名的外觀用 /Matrix 轉回來，畫面上看起來是正的。
 */
#define _GNU_SOURCE
#include "pdf.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include <fontconfig/fontconfig.h>

/* ------------------------------------------------------------------ */
/* 向量字                                                              */
/* ------------------------------------------------------------------ */

#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))

static PObj *pdf_new_bool(PdfArena *ar, int v)
{
	PObj *o = pdf_new(ar, PO_BOOL);
	o->u.b = v;
	return o;
}

#define NFACE 4
struct PdfVFont {
	FT_Library lib;
	FT_Face face[NFACE];
	int nface;
	int embolden;                    /* 要粗體但找不到粗體的字型：把輪廓加粗 */
};

static FT_Face open_match(FT_Library lib, const char *family, const char *lang, int bold)
{
	FcPattern *pat = FcPatternCreate();
	/* family 可以是好幾個，用逗號分開（前面的優先） */
	for (const char *f = family; f && *f;) {
		const char *e = strchr(f, ',');
		size_t l = e ? (size_t)(e - f) : strlen(f);
		char one[128];
		if (l && l < sizeof one) { memcpy(one, f, l); one[l] = 0; FcPatternAddString(pat, FC_FAMILY, (const FcChar8 *)one); }
		f = e ? e + 1 : f + l;
	}
	FcPatternAddString(pat, FC_FAMILY, (const FcChar8 *)"sans-serif");
	if (lang) FcPatternAddString(pat, FC_LANG, (const FcChar8 *)lang);
	FcPatternAddInteger(pat, FC_WEIGHT, bold ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR);
	FcPatternAddBool(pat, FC_OUTLINE, FcTrue);
	FcConfigSubstitute(NULL, pat, FcMatchPattern);
	FcDefaultSubstitute(pat);
	FcResult res;
	FcPattern *m = FcFontMatch(NULL, pat, &res);
	FcPatternDestroy(pat);
	if (!m) return NULL;
	FcChar8 *file = NULL;
	int idx = 0;
	FcPatternGetString(m, FC_FILE, 0, &file);
	FcPatternGetInteger(m, FC_INDEX, 0, &idx);
	FT_Face f = NULL;
	if (!file || FT_New_Face(lib, (const char *)file, idx, &f)) f = NULL;
	FcPatternDestroy(m);
	if (f && !FT_IS_SCALABLE(f)) { FT_Done_Face(f); f = NULL; }
	return f;
}

PdfVFont *pdf_vfont_open(const char *family, int bold)
{
	PdfVFont *v = calloc(1, sizeof *v);
	if (!v || FT_Init_FreeType(&v->lib)) { free(v); return NULL; }
	const char *langs[] = { "zh-tw", "ja", "ko", "en" };
	for (int i = 0; i < 4 && v->nface < NFACE; i++) {
		FT_Face f = open_match(v->lib, i ? NULL : family, langs[i], bold);
		if (!f) continue;
		int dup = 0;
		for (int k = 0; k < v->nface; k++) if (v->face[k]->num_glyphs == f->num_glyphs && !strcmp(v->face[k]->family_name ? v->face[k]->family_name : "", f->family_name ? f->family_name : "")) dup = 1;
		if (dup) FT_Done_Face(f);
		else v->face[v->nface++] = f;
	}
	if (!v->nface) { FT_Done_FreeType(v->lib); free(v); return NULL; }
	v->embolden = bold && !(v->face[0]->style_flags & FT_STYLE_FLAG_BOLD);
	return v;
}

void pdf_vfont_close(PdfVFont *v)
{
	if (!v) return;
	for (int i = 0; i < v->nface; i++) FT_Done_Face(v->face[i]);
	FT_Done_FreeType(v->lib);
	free(v);
}

static int utf8_next(const char **s, unsigned *u)
{
	const unsigned char *b = (const unsigned char *)*s;
	if (!*b) return 0;
	if (b[0] < 0x80) { *u = b[0]; *s += 1; }
	else if ((b[0] & 0xe0) == 0xc0 && b[1]) { *u = (unsigned)(b[0] & 31) << 6 | (b[1] & 63); *s += 2; }
	else if ((b[0] & 0xf0) == 0xe0 && b[1] && b[2]) { *u = (unsigned)(b[0] & 15) << 12 | (unsigned)(b[1] & 63) << 6 | (b[2] & 63); *s += 3; }
	else if ((b[0] & 0xf8) == 0xf0 && b[1] && b[2] && b[3]) { *u = (unsigned)(b[0] & 7) << 18 | (unsigned)(b[1] & 63) << 12 | (unsigned)(b[2] & 63) << 6 | (b[3] & 63); *s += 4; }
	else { *u = 0xfffd; *s += 1; }
	return 1;
}

/* 這個字用哪個字型的哪個字形；advance（em 的比例） */
static FT_Face glyph_of(PdfVFont *v, unsigned u, FT_UInt *gid)
{
	for (int i = 0; i < v->nface; i++) {
		FT_UInt g = FT_Get_Char_Index(v->face[i], u);
		if (g) { *gid = g; return v->face[i]; }
	}
	*gid = 0;
	return v->face[0];
}

static double advance(PdfVFont *v, unsigned u)
{
	FT_UInt g;
	FT_Face f = glyph_of(v, u, &g);
	if (!g && u == ' ') return 0.3;
	if (FT_Load_Glyph(f, g, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP)) return 0.5;
	return (double)f->glyph->metrics.horiAdvance / f->units_per_EM;
}

double pdf_vfont_width(PdfVFont *v, const char *s, double size)
{
	double w = 0;
	unsigned u;
	while (utf8_next(&s, &u)) w += advance(v, u);
	return w * size;
}

typedef struct { PdfBuf *b; double x, y, k, cx, cy; } Dec;   /* 原點、比例、目前的點 */

static void pt(Dec *d, double fx, double fy) { pb_num(d->b, d->x + fx * d->k); pb_put(d->b, " ", 1); pb_num(d->b, d->y + fy * d->k); pb_put(d->b, " ", 1); }
static int mv(const FT_Vector *to, void *u) { Dec *d = u; pt(d, to->x, to->y); pb_puts(d->b, "m\n"); d->cx = to->x; d->cy = to->y; return 0; }
static int ln(const FT_Vector *to, void *u) { Dec *d = u; pt(d, to->x, to->y); pb_puts(d->b, "l\n"); d->cx = to->x; d->cy = to->y; return 0; }
static int cubic(const FT_Vector *c1, const FT_Vector *c2, const FT_Vector *to, void *u)
{
	Dec *d = u;
	pt(d, c1->x, c1->y); pt(d, c2->x, c2->y); pt(d, to->x, to->y);
	pb_puts(d->b, "c\n");
	d->cx = to->x; d->cy = to->y;
	return 0;
}
static int conic(const FT_Vector *c, const FT_Vector *to, void *u)
{
	Dec *d = u;
	double x1 = d->cx + 2.0 / 3 * (c->x - d->cx), y1 = d->cy + 2.0 / 3 * (c->y - d->cy);
	double x2 = to->x + 2.0 / 3 * (c->x - to->x), y2 = to->y + 2.0 / 3 * (c->y - to->y);
	pt(d, x1, y1); pt(d, x2, y2); pt(d, to->x, to->y);
	pb_puts(d->b, "c\n");
	d->cx = to->x; d->cy = to->y;
	return 0;
}

void pdf_vfont_path(PdfVFont *v, PdfBuf *b, const char *s, double x, double y, double size)
{
	static const FT_Outline_Funcs fn = { mv, ln, conic, cubic, 0, 0 };
	unsigned u;
	while (utf8_next(&s, &u)) {
		FT_UInt g;
		FT_Face f = glyph_of(v, u, &g);
		double k = size / f->units_per_EM;
		if (g && !FT_Load_Glyph(f, g, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP) && f->glyph->format == FT_GLYPH_FORMAT_OUTLINE) {
			Dec d = { b, x, y, k, 0, 0 };
			FT_Outline_Decompose(&f->glyph->outline, &fn, &d);
			x += f->glyph->metrics.horiAdvance * k;
		} else x += (u == ' ' ? 0.3 : 0.5) * size;
	}
}

/* ------------------------------------------------------------------ */
/* 共用                                                                */
/* ------------------------------------------------------------------ */

/* 頁面座標 ↔ 「看起來的」座標（頁面轉正之後，左下角 (0,0)、x 往右、y 往上）：
 * 使用者空間 = M × 看起來的座標；w、h = 看起來的寬高 */
void pdf_page_visual(Pdf *p, int page, double m[6], double *w, double *h)
{
	PdfPage *pg = &p->pages[page];
	double *c = pg->crop;
	double cw = c[2] - c[0], ch = c[3] - c[1];
	switch (pg->rotate) {
	case 90:  m[0] = 0; m[1] = 1; m[2] = -1; m[3] = 0; m[4] = c[2]; m[5] = c[1]; *w = ch; *h = cw; break;
	case 180: m[0] = -1; m[1] = 0; m[2] = 0; m[3] = -1; m[4] = c[2]; m[5] = c[3]; *w = cw; *h = ch; break;
	case 270: m[0] = 0; m[1] = -1; m[2] = 1; m[3] = 0; m[4] = c[0]; m[5] = c[3]; *w = ch; *h = cw; break;
	default:  m[0] = 1; m[1] = 0; m[2] = 0; m[3] = 1; m[4] = c[0]; m[5] = c[1]; *w = cw; *h = ch; break;
	}
}

static void xform(const double m[6], double x, double y, double *ox, double *oy)
{
	*ox = m[0] * x + m[2] * y + m[4];
	*oy = m[1] * x + m[3] * y + m[5];
}

static void color_op(PdfBuf *b, const double rgb[3], int stroke)
{
	pb_num(b, rgb[0]); pb_put(b, " ", 1); pb_num(b, rgb[1]); pb_put(b, " ", 1); pb_num(b, rgb[2]);
	pb_puts(b, stroke ? " RG\n" : " rg\n");
}

/* 每個頁面前面加一個共用的「q」，原本的內容畫完之後「Q」，再畫我們的 */
static int qstream(PdfEdit *e, int *cache)
{
	if (*cache) return *cache;
	PdfArena *ar = pdf_edit_arena(e);
	*cache = pdf_edit_stream(e, pdf_new(ar, PO_DICT), "q\n", 2, 0);
	return *cache;
}

static int append_content(PdfEdit *e, int page, const unsigned char *ops, size_t n, int *qcache)
{
	PdfArena *ar = pdf_edit_arena(e);
	Pdf *p = pdf_edit_doc(e);
	PObj *pd = pdf_edit_page(e, page);
	if (!pd) return -1;
	PObj *old = pdf_dict_raw(pd, "Contents");
	PObj *arr = pdf_new(ar, PO_ARRAY);
	pdf_array_push(ar, arr, pdf_ref(ar, qstream(e, qcache)));
	if (old->t == PO_REF) {
		PObj *t = pdf_resolve(p, old);
		if (t->t == PO_ARRAY) for (int i = 0; i < t->u.a.n; i++) pdf_array_push(ar, arr, t->u.a.v[i]);
		else pdf_array_push(ar, arr, old);
	} else if (old->t == PO_ARRAY) for (int i = 0; i < old->u.a.n; i++) pdf_array_push(ar, arr, old->u.a.v[i]);
	PdfBuf b = { 0 };
	pb_puts(&b, "\nQ\n");
	pb_put(&b, ops, n);
	int num = pdf_edit_stream(e, pdf_new(ar, PO_DICT), b.b, b.n, 1);
	pb_free(&b);
	pdf_array_push(ar, arr, pdf_ref(ar, num));
	pdf_dict_put(ar, pd, "Contents", arr);
	return 0;
}

/* ------------------------------------------------------------------ */
/* 頁碼                                                                */
/* ------------------------------------------------------------------ */

static void expand(const char *fmt, int n, int total, char *out, size_t on)
{
	size_t k = 0;
	for (const char *s = fmt; *s && k + 16 < on; s++) {
		if (s[0] == '{' && (s[1] == 'n' || s[1] == 'N') && s[2] == '}') { k += (size_t)snprintf(out + k, on - k, "%d", s[1] == 'n' ? n : total); s += 2; }
		else out[k++] = *s;
	}
	out[k] = 0;
}

int pdf_stamp_numbers(PdfEdit *e, const PdfNumberOpts *o, char *err, size_t en)
{
	Pdf *p = pdf_edit_doc(e);
	int from = o->from < 0 ? 0 : o->from, to = o->to < 0 || o->to >= p->npages ? p->npages - 1 : o->to;
	if (from > to) { snprintf(err, en, "頁面範圍不對"); return -1; }
	PdfVFont *v = pdf_vfont_open(o->font, 0);
	if (!v) { snprintf(err, en, "找不到可以用的字型"); return -1; }
	int total = o->start + (to - from), qc = 0;
	double size = o->size > 0 ? o->size : 10, margin = o->margin >= 0 ? o->margin : 28;
	for (int i = from; i <= to; i++) {
		char text[256];
		expand(o->fmt && *o->fmt ? o->fmt : "{n}", o->start + (i - from), total, text, sizeof text);
		double m[6], w, h;
		pdf_page_visual(p, i, m, &w, &h);
		double tw = pdf_vfont_width(v, text, size);
		int pos = o->pos;
		/* 左右對調：雙面列印時奇數頁靠右、偶數頁靠左 */
		if (o->mirror && (o->start + (i - from)) % 2 == 0) { if (pos == 1 || pos == 4) pos++; else if (pos == 2 || pos == 5) pos--; }
		double x = pos % 3 == 0 ? (w - tw) / 2 : pos % 3 == 1 ? margin : w - margin - tw;
		double y = pos < 3 ? margin : h - margin - size * 0.8;
		PdfBuf b = { 0 };
		pb_puts(&b, "/Artifact <</Type /Pagination /Subtype /Footer>> BDC\nq\n");
		for (int k = 0; k < 6; k++) { pb_num(&b, m[k]); pb_put(&b, " ", 1); }
		pb_puts(&b, "cm\n");
		color_op(&b, o->rgb, 0);
		pdf_vfont_path(v, &b, text, x, y, size);
		pb_puts(&b, "f\nQ\nEMC\n");
		int r = append_content(e, i, b.b, b.n, &qc);
		pb_free(&b);
		if (r) { pdf_vfont_close(v); snprintf(err, en, "第 %d 頁不能修改", i + 1); return -1; }
	}
	pdf_vfont_close(v);
	return 0;
}

/* ------------------------------------------------------------------ */
/* 註解                                                                */
/* ------------------------------------------------------------------ */

static void annots_push(PdfEdit *e, int page, int num)
{
	PdfArena *ar = pdf_edit_arena(e);
	PObj *pd = pdf_edit_page(e, page);
	PObj *a = pdf_dict_raw(pd, "Annots");
	if (a->t == PO_REF) {
		PObj *arr = pdf_edit_obj(e, a->u.ref.num);
		if (arr->t == PO_ARRAY) { pdf_array_push(ar, arr, pdf_ref(ar, num)); return; }
		a = &pdf_null;
	}
	if (a->t != PO_ARRAY) { a = pdf_new(ar, PO_ARRAY); pdf_dict_put(ar, pd, "Annots", a); }
	pdf_array_push(ar, a, pdf_ref(ar, num));
}

/* 外觀串流：BBox、可以加 Matrix、資源 */
static PObj *form_dict(PdfArena *ar, const double bbox[4], const double *matrix, PObj *res)
{
	PObj *d = pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, d, "Type", pdf_new_name(ar, "XObject"));
	pdf_dict_put(ar, d, "Subtype", pdf_new_name(ar, "Form"));
	pdf_dict_put(ar, d, "BBox", pdf_new_nums(ar, bbox, 4));
	if (matrix) pdf_dict_put(ar, d, "Matrix", pdf_new_nums(ar, matrix, 6));
	pdf_dict_put(ar, d, "Resources", res ? res : pdf_new(ar, PO_DICT));
	return d;
}

static PObj *ap_dict(PdfArena *ar, int formnum)
{
	PObj *ap = pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, ap, "N", pdf_ref(ar, formnum));
	return ap;
}

/* 透明度、混合模式 */
static PObj *gs_res(PdfArena *ar, double alpha, const char *bm)
{
	PObj *gs = pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, gs, "Type", pdf_new_name(ar, "ExtGState"));
	pdf_dict_put(ar, gs, "CA", pdf_new_num(ar, alpha));
	pdf_dict_put(ar, gs, "ca", pdf_new_num(ar, alpha));
	if (bm) pdf_dict_put(ar, gs, "BM", pdf_new_name(ar, bm));
	PObj *egs = pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, egs, "G0", gs);
	PObj *res = pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, res, "ExtGState", egs);
	return res;
}

static void common(PdfEdit *e, PObj *a, int page, const PdfAnnotSpec *s, const char *sub)
{
	PdfArena *ar = pdf_edit_arena(e);
	Pdf *p = pdf_edit_doc(e);
	time_t now = time(NULL);
	pdf_dict_put(ar, a, "Type", pdf_new_name(ar, "Annot"));
	pdf_dict_put(ar, a, "Subtype", pdf_new_name(ar, sub));
	pdf_dict_put(ar, a, "Rect", pdf_new_nums(ar, s->rect, 4));
	pdf_dict_put(ar, a, "F", pdf_new_num(ar, 4));
	if (p->pages[page].num > 0) pdf_dict_put(ar, a, "P", pdf_ref(ar, p->pages[page].num));
	pdf_dict_put(ar, a, "C", pdf_new_nums(ar, s->rgb, 3));
	pdf_dict_put(ar, a, "M", pdf_new_date(ar, now));
	pdf_dict_put(ar, a, "CreationDate", pdf_new_date(ar, now));
	char nm[64];
	snprintf(nm, sizeof nm, "pomelo-%lx-%x", (unsigned long)now, (unsigned)rand());
	pdf_dict_put(ar, a, "NM", pdf_new_str(ar, nm, (int)strlen(nm)));
	if (s->author && *s->author) pdf_dict_put(ar, a, "T", pdf_new_text(ar, s->author));
	if (s->text && *s->text) pdf_dict_put(ar, a, "Contents", pdf_new_text(ar, s->text));
	if (s->opacity > 0 && s->opacity < 1) pdf_dict_put(ar, a, "CA", pdf_new_num(ar, s->opacity));
}

/* 筆畫：經過各點的平滑曲線（中點之間用二次曲線，換成三次）；m：把點換到頁面座標的矩陣 */
void pdf_path_smooth(PdfBuf *b, const double *v, int n, const double *m)
{
	if (n < 1) return;
	double x, y;
	xform(m, v[0], v[1], &x, &y);
	pb_num(b, x); pb_put(b, " ", 1); pb_num(b, y); pb_puts(b, " m\n");
	if (n == 1) { pb_num(b, x + 0.01); pb_put(b, " ", 1); pb_num(b, y); pb_puts(b, " l\n"); return; }
	if (n == 2) { xform(m, v[2], v[3], &x, &y); pb_num(b, x); pb_put(b, " ", 1); pb_num(b, y); pb_puts(b, " l\n"); return; }
	double px, py;
	xform(m, v[0], v[1], &px, &py);
	for (int i = 1; i < n - 1; i++) {
		double cx, cy, nx, ny;
		xform(m, v[2 * i], v[2 * i + 1], &cx, &cy);
		xform(m, (v[2 * i] + v[2 * i + 2]) / 2, (v[2 * i + 1] + v[2 * i + 3]) / 2, &nx, &ny);
		double c1x = px + 2.0 / 3 * (cx - px), c1y = py + 2.0 / 3 * (cy - py), c2x = nx + 2.0 / 3 * (cx - nx), c2y = ny + 2.0 / 3 * (cy - ny);
		pb_num(b, c1x); pb_put(b, " ", 1); pb_num(b, c1y); pb_put(b, " ", 1);
		pb_num(b, c2x); pb_put(b, " ", 1); pb_num(b, c2y); pb_put(b, " ", 1);
		pb_num(b, nx); pb_put(b, " ", 1); pb_num(b, ny); pb_puts(b, " c\n");
		px = nx; py = ny;
	}
	xform(m, v[2 * n - 2], v[2 * n - 1], &x, &y);
	pb_num(b, x); pb_put(b, " ", 1); pb_num(b, y); pb_puts(b, " l\n");
}

static void rect_union(double r[4], double x, double y)
{
	if (x < r[0]) r[0] = x;
	if (y < r[1]) r[1] = y;
	if (x > r[2]) r[2] = x;
	if (y > r[3]) r[3] = y;
}

/* 便利貼的圖示（24 × 24） */
static void note_icon(PdfBuf *b, const double rgb[3])
{
	color_op(b, rgb, 0);
	pb_puts(b, "0.25 0.25 0.25 RG 1 w 1 j\n"
	           "2.5 6 m 2.5 21.5 l 21.5 21.5 l 21.5 6 l 11 6 l 6 1.5 l 7 6 l h B\n"
	           "0.3 0.3 0.3 RG 1.2 w 1 J\n6 17 m 18 17 l S 6 13.5 m 18 13.5 l S 6 10 m 14 10 l S\n");
}

/* cairo 的 ARGB32 圖片 → 影像 XObject（有透明就加 SMask）；回傳物件編號，失敗 -1 */
int pdf_edit_image(PdfEdit *e, cairo_surface_t *img)
{
	PdfArena *ar = pdf_edit_arena(e);
	if (!img || cairo_image_surface_get_format(img) != CAIRO_FORMAT_ARGB32) return -1;
	cairo_surface_flush(img);
	int w = cairo_image_surface_get_width(img), h = cairo_image_surface_get_height(img), st = cairo_image_surface_get_stride(img);
	unsigned char *rgb = malloc((size_t)w * h * 3 + 1), *alpha = malloc((size_t)w * h + 1);
	if (!rgb || !alpha) { free(rgb); free(alpha); return -1; }
	const unsigned char *px = cairo_image_surface_get_data(img);
	int has_alpha = 0;
	for (int yy = 0; yy < h; yy++) {
		const uint32_t *row = (const uint32_t *)(px + (size_t)yy * st);
		for (int xx = 0; xx < w; xx++) {
			uint32_t c = row[xx];
			unsigned A = c >> 24, R = c >> 16 & 255, G = c >> 8 & 255, B = c & 255;
			if (A && A < 255) { R = R * 255 / A; G = G * 255 / A; B = B * 255 / A; }   /* 去掉預乘 */
			size_t i = (size_t)yy * w + xx;
			rgb[3 * i] = (unsigned char)MIN(R, 255); rgb[3 * i + 1] = (unsigned char)MIN(G, 255); rgb[3 * i + 2] = (unsigned char)MIN(B, 255);
			alpha[i] = (unsigned char)A;
			if (A != 255) has_alpha = 1;
		}
	}
	PObj *im = pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, im, "Type", pdf_new_name(ar, "XObject"));
	pdf_dict_put(ar, im, "Subtype", pdf_new_name(ar, "Image"));
	pdf_dict_put(ar, im, "Width", pdf_new_num(ar, w));
	pdf_dict_put(ar, im, "Height", pdf_new_num(ar, h));
	pdf_dict_put(ar, im, "ColorSpace", pdf_new_name(ar, "DeviceRGB"));
	pdf_dict_put(ar, im, "BitsPerComponent", pdf_new_num(ar, 8));
	pdf_dict_put(ar, im, "Interpolate", pdf_new_bool(ar, 1));
	if (has_alpha) {
		PObj *sm = pdf_new(ar, PO_DICT);
		pdf_dict_put(ar, sm, "Type", pdf_new_name(ar, "XObject"));
		pdf_dict_put(ar, sm, "Subtype", pdf_new_name(ar, "Image"));
		pdf_dict_put(ar, sm, "Width", pdf_new_num(ar, w));
		pdf_dict_put(ar, sm, "Height", pdf_new_num(ar, h));
		pdf_dict_put(ar, sm, "ColorSpace", pdf_new_name(ar, "DeviceGray"));
		pdf_dict_put(ar, sm, "BitsPerComponent", pdf_new_num(ar, 8));
		int smn = pdf_edit_stream(e, sm, alpha, (size_t)w * h, 1);
		pdf_dict_put(ar, im, "SMask", pdf_ref(ar, smn));
	}
	int imn = pdf_edit_stream(e, im, rgb, (size_t)w * h * 3, 1);
	free(rgb);
	free(alpha);
	return imn;
}

static PObj *annots_rw(PdfEdit *e, int page);

int pdf_annot_add(PdfEdit *e, int page, const PdfAnnotSpec *s0, char *err, size_t en)
{
	Pdf *p = pdf_edit_doc(e);
	PdfArena *ar = pdf_edit_arena(e);
	if (page < 0 || page >= p->npages || !pdf_edit_page(e, page)) { snprintf(err, en, "這一頁不能加註解"); return -1; }
	PdfAnnotSpec s = *s0;
	double lw = s.width > 0 ? s.width : 1.5;
	double vm[6], vw, vh;
	pdf_page_visual(p, page, vm, &vw, &vh);
	double rotm[6] = { vm[0], vm[1], vm[2], vm[3], 0, 0 };
	int rotated = p->pages[page].rotate != 0;
	PObj *a = pdf_new(ar, PO_DICT);
	PdfBuf b = { 0 };
	double bbox[4];
	PObj *res = NULL;
	const double *matrix = NULL;
	const char *sub = NULL;
	static const double ident[6] = { 1, 0, 0, 1, 0, 0 };
	switch (s.type) {
	case PA_HIGHLIGHT: case PA_UNDERLINE: case PA_STRIKEOUT: {
		if (s.nquads < 1) { snprintf(err, en, "沒有選取文字"); return -1; }
		sub = s.type == PA_HIGHLIGHT ? "Highlight" : s.type == PA_UNDERLINE ? "Underline" : "StrikeOut";
		double r[4] = { 1e30, 1e30, -1e30, -1e30 };
		for (int i = 0; i < s.nquads * 4; i++) rect_union(r, s.quads[2 * i], s.quads[2 * i + 1]);
		if (s.type == PA_HIGHLIGHT) {
			res = gs_res(ar, s.opacity > 0 && s.opacity < 1 ? s.opacity : 1, "Multiply");
			pb_puts(&b, "/G0 gs\n");
			color_op(&b, s.rgb, 0);
			for (int q = 0; q < s.nquads; q++) {
				const double *v = s.quads + 8 * q;   /* 左上、右上、左下、右下 */
				pb_num(&b, v[4]); pb_put(&b, " ", 1); pb_num(&b, v[5]); pb_puts(&b, " m ");
				pb_num(&b, v[6]); pb_put(&b, " ", 1); pb_num(&b, v[7]); pb_puts(&b, " l ");
				pb_num(&b, v[2]); pb_put(&b, " ", 1); pb_num(&b, v[3]); pb_puts(&b, " l ");
				pb_num(&b, v[0]); pb_put(&b, " ", 1); pb_num(&b, v[1]); pb_puts(&b, " l h\n");
			}
			pb_puts(&b, "f\n");
		} else {
			color_op(&b, s.rgb, 1);
			for (int q = 0; q < s.nquads; q++) {
				const double *v = s.quads + 8 * q;
				double hgt = hypot(v[0] - v[4], v[1] - v[5]);
				double t = s.type == PA_UNDERLINE ? 0.08 : 0.45;   /* 底線在下面一點、刪除線在中間 */
				double ax = v[4] + (v[0] - v[4]) * t, ay = v[5] + (v[1] - v[5]) * t, bx = v[6] + (v[2] - v[6]) * t, by = v[7] + (v[3] - v[7]) * t;
				pb_num(&b, MAX(0.6, hgt / 14)); pb_puts(&b, " w ");
				pb_num(&b, ax); pb_put(&b, " ", 1); pb_num(&b, ay); pb_puts(&b, " m ");
				pb_num(&b, bx); pb_put(&b, " ", 1); pb_num(&b, by); pb_puts(&b, " l S\n");
			}
		}
		r[0] -= 1; r[1] -= 1; r[2] += 1; r[3] += 1;
		memcpy(s.rect, r, sizeof r);
		memcpy(bbox, r, sizeof r);
		pdf_dict_put(ar, a, "QuadPoints", pdf_new_nums(ar, s.quads, s.nquads * 8));
		break;
	}
	case PA_INK: case PA_SIGN_INK: {
		if (s.nstrokes < 1) { snprintf(err, en, "沒有筆畫"); return -1; }
		/* PA_INK：筆畫是頁面座標；PA_SIGN_INK：筆畫在 [0,1]×[0,1]（簽名板的比例），放進 rect（看起來的座標） */
		double r[4] = { 1e30, 1e30, -1e30, -1e30 };
		double m[6];
		if (s.type == PA_SIGN_INK) {
			/* 看起來的 rect → 頁面座標 */
			double sx = s.rect[2] - s.rect[0], sy = s.rect[3] - s.rect[1];
			double a1[6] = { sx, 0, 0, sy, s.rect[0], s.rect[1] };
			m[0] = vm[0] * a1[0] + vm[2] * a1[1]; m[1] = vm[1] * a1[0] + vm[3] * a1[1];
			m[2] = vm[0] * a1[2] + vm[2] * a1[3]; m[3] = vm[1] * a1[2] + vm[3] * a1[3];
			m[4] = vm[0] * a1[4] + vm[2] * a1[5] + vm[4]; m[5] = vm[1] * a1[4] + vm[3] * a1[5] + vm[5];
		} else memcpy(m, ident, sizeof m);
		color_op(&b, s.rgb, 1);
		pb_num(&b, lw); pb_puts(&b, " w 1 J 1 j\n");
		PObj *inkl = pdf_new(ar, PO_ARRAY);
		for (int k = 0; k < s.nstrokes; k++) {
			pdf_path_smooth(&b, s.ink[k], s.nink[k], m);
			pb_puts(&b, "S\n");
			PObj *one = pdf_new(ar, PO_ARRAY);
			for (int i = 0; i < s.nink[k]; i++) {
				double x, y;
				xform(m, s.ink[k][2 * i], s.ink[k][2 * i + 1], &x, &y);
				rect_union(r, x, y);
				pdf_array_push(ar, one, pdf_new_num(ar, round(x * 1000) / 1000));
				pdf_array_push(ar, one, pdf_new_num(ar, round(y * 1000) / 1000));
			}
			pdf_array_push(ar, inkl, one);
		}
		r[0] -= lw; r[1] -= lw; r[2] += lw; r[3] += lw;
		memcpy(s.rect, r, sizeof r);
		memcpy(bbox, r, sizeof r);
		if (s.type == PA_SIGN_INK) {
			sub = "Stamp";
			pdf_dict_put(ar, a, "Name", pdf_new_name(ar, "PomeloSignature"));
		} else {
			sub = "Ink";
			pdf_dict_put(ar, a, "InkList", inkl);
			PObj *bs = pdf_new(ar, PO_DICT);
			pdf_dict_put(ar, bs, "W", pdf_new_num(ar, lw));
			pdf_dict_put(ar, a, "BS", bs);
		}
		break;
	}
	case PA_SQUARE: case PA_CIRCLE: case PA_LINE: case PA_ARROW: {
		/* rect：頁面座標；直線、箭頭用 line（起點、終點） */
		color_op(&b, s.rgb, 1);
		pb_num(&b, lw); pb_puts(&b, " w 1 J 1 j\n");
		double r[4];
		if (s.type == PA_LINE || s.type == PA_ARROW) {
			double *l = s.line;
			pb_num(&b, l[0]); pb_put(&b, " ", 1); pb_num(&b, l[1]); pb_puts(&b, " m ");
			pb_num(&b, l[2]); pb_put(&b, " ", 1); pb_num(&b, l[3]); pb_puts(&b, " l S\n");
			double ext = lw * 2;
			if (s.type == PA_ARROW) {
				double ang = atan2(l[3] - l[1], l[2] - l[0]), hl = MAX(8, lw * 4);
				for (int k = -1; k <= 1; k += 2) {
					double ax = l[2] - hl * cos(ang + k * 0.45), ay = l[3] - hl * sin(ang + k * 0.45);
					pb_num(&b, l[2]); pb_put(&b, " ", 1); pb_num(&b, l[3]); pb_puts(&b, " m ");
					pb_num(&b, ax); pb_put(&b, " ", 1); pb_num(&b, ay); pb_puts(&b, " l S\n");
				}
				ext = hl + lw;
			}
			r[0] = MIN(l[0], l[2]) - ext; r[1] = MIN(l[1], l[3]) - ext; r[2] = MAX(l[0], l[2]) + ext; r[3] = MAX(l[1], l[3]) + ext;
			sub = "Line";
			pdf_dict_put(ar, a, "L", pdf_new_nums(ar, l, 4));
			if (s.type == PA_ARROW) {
				PObj *le = pdf_new(ar, PO_ARRAY);
				pdf_array_push(ar, le, pdf_new_name(ar, "None"));
				pdf_array_push(ar, le, pdf_new_name(ar, "OpenArrow"));
				pdf_dict_put(ar, a, "LE", le);
			}
		} else {
			double *q = s.rect, h = lw / 2;
			if (s.type == PA_SQUARE) {
				pb_num(&b, q[0] + h); pb_put(&b, " ", 1); pb_num(&b, q[1] + h); pb_put(&b, " ", 1);
				pb_num(&b, q[2] - q[0] - lw); pb_put(&b, " ", 1); pb_num(&b, q[3] - q[1] - lw); pb_puts(&b, " re S\n");
			} else {
				/* 橢圓：四段貝茲曲線 */
				double cx = (q[0] + q[2]) / 2, cy = (q[1] + q[3]) / 2, rx = (q[2] - q[0]) / 2 - h, ry = (q[3] - q[1]) / 2 - h, k = 0.5523;
				pb_printf(&b, "%.3f %.3f m\n", cx + rx, cy);
				pb_printf(&b, "%.3f %.3f %.3f %.3f %.3f %.3f c\n", cx + rx, cy + ry * k, cx + rx * k, cy + ry, cx, cy + ry);
				pb_printf(&b, "%.3f %.3f %.3f %.3f %.3f %.3f c\n", cx - rx * k, cy + ry, cx - rx, cy + ry * k, cx - rx, cy);
				pb_printf(&b, "%.3f %.3f %.3f %.3f %.3f %.3f c\n", cx - rx, cy - ry * k, cx - rx * k, cy - ry, cx, cy - ry);
				pb_printf(&b, "%.3f %.3f %.3f %.3f %.3f %.3f c S\n", cx + rx * k, cy - ry, cx + rx, cy - ry * k, cx + rx, cy);
			}
			memcpy(r, q, sizeof r);
			sub = s.type == PA_SQUARE ? "Square" : "Circle";
		}
		PObj *bs = pdf_new(ar, PO_DICT);
		pdf_dict_put(ar, bs, "W", pdf_new_num(ar, lw));
		pdf_dict_put(ar, a, "BS", bs);
		memcpy(s.rect, r, sizeof r);
		memcpy(bbox, r, sizeof r);
		break;
	}
	case PA_NOTE: {
		/* rect[0..1] = 圖示左上角（頁面座標）；圖示 24 × 24，跟著頁面轉正 */
		double x = s.rect[0], y = s.rect[1];
		bbox[0] = 0; bbox[1] = 0; bbox[2] = 24; bbox[3] = 24;
		double r[4] = { 1e30, 1e30, -1e30, -1e30 };
		/* 圖示在看起來的座標裡往右下長 */
		for (int k = 0; k < 4; k++) {
			double vx = (k & 1) ? 24 : 0, vy = (k & 2) ? -24 : 0, ux, uy;
			xform(rotm, vx, vy, &ux, &uy);
			rect_union(r, x + ux, y + uy);
		}
		memcpy(s.rect, r, sizeof r);
		note_icon(&b, s.rgb);
		if (rotated) matrix = rotm;
		sub = "Text";
		pdf_dict_put(ar, a, "Name", pdf_new_name(ar, "Comment"));
		pdf_dict_put(ar, a, "Open", pdf_new_bool(ar, 0));
		break;
	}
	case PA_FREETEXT: {
		/* rect[0..1] = 文字框左上角（頁面座標） */
		PdfVFont *v = pdf_vfont_open(NULL, 0);
		if (!v) { snprintf(err, en, "找不到可以用的字型"); return -1; }
		double fs = s.font_size > 0 ? s.font_size : 12, lh = fs * 1.3, pad = 2;
		const char *t = s.text ? s.text : "";
		int lines = 1;
		double maxw = 0;
		char line[2048];
		for (const char *q = t;;) {
			const char *nl = strchr(q, '\n');
			size_t l = nl ? (size_t)(nl - q) : strlen(q);
			if (l >= sizeof line) l = sizeof line - 1;
			memcpy(line, q, l);
			line[l] = 0;
			double w = pdf_vfont_width(v, line, fs);
			if (w > maxw) maxw = w;
			if (!nl) break;
			lines++;
			q = nl + 1;
		}
		double bw = maxw + 2 * pad, bh = lines * lh + 2 * pad;
		bbox[0] = 0; bbox[1] = 0; bbox[2] = bw; bbox[3] = bh;
		color_op(&b, s.rgb, 0);
		int k = 0;
		for (const char *q = t;; k++) {
			const char *nl = strchr(q, '\n');
			size_t l = nl ? (size_t)(nl - q) : strlen(q);
			if (l >= sizeof line) l = sizeof line - 1;
			memcpy(line, q, l);
			line[l] = 0;
			pdf_vfont_path(v, &b, line, pad, bh - pad - (k + 1) * lh + (lh - fs) * 0.5 + fs * 0.12, fs);
			if (!nl) break;
			q = nl + 1;
		}
		pb_puts(&b, "f\n");
		pdf_vfont_close(v);
		double x = s.rect[0], y = s.rect[1], r[4] = { 1e30, 1e30, -1e30, -1e30 };
		for (int c = 0; c < 4; c++) {
			double ux, uy;
			xform(rotm, (c & 1) ? bw : 0, (c & 2) ? -bh : 0, &ux, &uy);
			rect_union(r, x + ux, y + uy);
		}
		memcpy(s.rect, r, sizeof r);
		if (rotated) matrix = rotm;
		sub = "FreeText";
		char da[96];
		snprintf(da, sizeof da, "/Helv %.1f Tf %.3f %.3f %.3f rg", fs, s.rgb[0], s.rgb[1], s.rgb[2]);
		pdf_dict_put(ar, a, "DA", pdf_new_str(ar, da, (int)strlen(da)));
		PObj *bs = pdf_new(ar, PO_DICT);
		pdf_dict_put(ar, bs, "W", pdf_new_num(ar, 0));
		pdf_dict_put(ar, a, "BS", bs);
		break;
	}
	case PA_SIGN_IMAGE: {
		/* rect：看起來的座標（簽名放的位置），圖片是 cairo 的 ARGB32 */
		int imn = pdf_edit_image(e, s.image);
		if (imn < 0) { snprintf(err, en, "圖片格式不對"); return -1; }
		PObj *xo = pdf_new(ar, PO_DICT);
		pdf_dict_put(ar, xo, "Im0", pdf_ref(ar, imn));
		res = pdf_new(ar, PO_DICT);
		pdf_dict_put(ar, res, "XObject", xo);
		double bw = s.rect[2] - s.rect[0], bh = s.rect[3] - s.rect[1];
		bbox[0] = 0; bbox[1] = 0; bbox[2] = bw; bbox[3] = bh;
		pb_puts(&b, "q ");
		pb_num(&b, bw); pb_puts(&b, " 0 0 ");
		pb_num(&b, bh); pb_puts(&b, " 0 0 cm /Im0 Do Q\n");
		double r[4] = { 1e30, 1e30, -1e30, -1e30 };
		for (int c = 0; c < 4; c++) {
			double ux, uy;
			xform(vm, (c & 1) ? s.rect[2] : s.rect[0], (c & 2) ? s.rect[3] : s.rect[1], &ux, &uy);
			rect_union(r, ux, uy);
		}
		memcpy(s.rect, r, sizeof r);
		if (rotated) matrix = rotm;
		sub = "Stamp";
		pdf_dict_put(ar, a, "Name", pdf_new_name(ar, "PomeloSignature"));
		break;
	}
	default:
		snprintf(err, en, "不支援的註解");
		return -1;
	}
	common(e, a, page, &s, sub);
	if (s.type == PA_FREETEXT || s.type == PA_SIGN_INK || s.type == PA_SIGN_IMAGE) pdf_dict_del(a, "C");
	int fnum = pdf_edit_stream(e, form_dict(ar, bbox, matrix, res), b.b ? b.b : (unsigned char *)"", b.n, 1);
	pb_free(&b);
	pdf_dict_put(ar, a, "AP", ap_dict(ar, fnum));
	int anum = pdf_edit_add(e, a);
	PObj *arr = s.replace > 0 ? annots_rw(e, page) : NULL;
	if (arr && s.replace - 1 < arr->u.a.n) arr->u.a.v[s.replace - 1] = pdf_ref(ar, anum);
	else annots_push(e, page, anum);
	return anum;
}

/* ------------------------------------------------------------------ */
/* 列出、刪除、移動                                                    */
/* ------------------------------------------------------------------ */

static int editable(const char *sub)
{
	static const char *ok[] = { "Text", "FreeText", "Line", "Square", "Circle", "Polygon", "PolyLine", "Highlight", "Underline",
	                            "Squiggly", "StrikeOut", "Stamp", "Caret", "Ink", "FileAttachment", "Sound", NULL };
	for (int i = 0; ok[i]; i++) if (!strcmp(sub, ok[i])) return 1;
	return 0;
}

int pdf_annot_list(Pdf *p, int page, PdfAnnotInfo **out)
{
	*out = NULL;
	if (page < 0 || page >= p->npages) return 0;
	PObj *annots = pdf_get(p, p->pages[page].dict, "Annots");
	int n = 0, cap = 0;
	PdfAnnotInfo *v = NULL;
	for (int i = 0; i < pdf_len(annots); i++) {
		PObj *a = pdf_at(p, annots, i);
		const char *sub = pdf_name(pdf_get(p, a, "Subtype"));
		if (a->t != PO_DICT || !sub || !editable(sub)) continue;
		if (pdf_int(pdf_get(p, a, "F"), 0) & 2) continue;
		double r[4];
		if (!pdf_rect(p, pdf_get(p, a, "Rect"), r)) continue;
		if (n == cap) {
			cap = cap ? cap * 2 : 8;
			PdfAnnotInfo *nv = realloc(v, (size_t)cap * sizeof *nv);
			if (!nv) break;
			v = nv;
		}
		PdfAnnotInfo *x = &v[n++];
		memset(x, 0, sizeof *x);
		x->index = i;
		snprintf(x->subtype, sizeof x->subtype, "%s", sub);
		memcpy(x->rect, r, sizeof r);
		x->contents = pdf_text_utf8(pdf_get(p, a, "Contents"));
		x->author = pdf_text_utf8(pdf_get(p, a, "T"));
		x->signature = pdf_is_name(pdf_get(p, a, "Name"), "PomeloSignature");
		x->locked = (pdf_int(pdf_get(p, a, "F"), 0) & (128 | 512)) != 0;   /* Locked、LockedContents */
	}
	*out = v;
	return n;
}

void pdf_annot_list_free(PdfAnnotInfo *a, int n)
{
	for (int i = 0; i < n; i++) { free(a[i].contents); free(a[i].author); }
	free(a);
}

/* /Annots 可以改的那一份（可能是間接的陣列） */
static PObj *annots_rw(PdfEdit *e, int page)
{
	PObj *pd = pdf_edit_page(e, page);
	if (!pd) return NULL;
	PObj *a = pdf_dict_raw(pd, "Annots");
	if (a->t == PO_REF) a = pdf_edit_obj(e, a->u.ref.num);
	return a->t == PO_ARRAY ? a : NULL;
}

int pdf_annot_delete(PdfEdit *e, int page, int index)
{
	Pdf *p = pdf_edit_doc(e);
	PObj *arr = annots_rw(e, page);
	if (!arr || index < 0 || index >= arr->u.a.n) return -1;
	PObj *ref = arr->u.a.v[index];
	int num = ref->t == PO_REF ? ref->u.ref.num : 0;
	/* 連它的彈出視窗一起拿掉 */
	for (int i = arr->u.a.n - 1; i >= 0; i--) {
		PObj *x = arr->u.a.v[i];
		int kill = i == index;
		if (!kill && num) {
			PObj *par = pdf_dict_raw(pdf_resolve(p, x), "Parent");
			if (par->t == PO_REF && par->u.ref.num == num && pdf_is_name(pdf_get(p, pdf_resolve(p, x), "Subtype"), "Popup")) kill = 1;
		}
		if (kill) { memmove(arr->u.a.v + i, arr->u.a.v + i + 1, (size_t)(arr->u.a.n - i - 1) * sizeof *arr->u.a.v); arr->u.a.n--; }
	}
	return 0;
}

static void map_nums(PdfArena *ar, PObj *d, const char *key, const double m[6], int nested)
{
	PObj *a = pdf_dict_raw(d, key);
	if (a->t != PO_ARRAY) return;
	PObj *na = pdf_new(ar, PO_ARRAY);
	if (nested) {
		for (int i = 0; i < a->u.a.n; i++) {
			PObj *one = pdf_new(ar, PO_ARRAY);
			PObj *s = a->u.a.v[i];
			for (int k = 0; s->t == PO_ARRAY && k + 1 < s->u.a.n; k += 2) {
				double x = pdf_num(s->u.a.v[k], 0), y = pdf_num(s->u.a.v[k + 1], 0);
				pdf_array_push(ar, one, pdf_new_num(ar, round((m[0] * x + m[2] * y + m[4]) * 1000) / 1000));
				pdf_array_push(ar, one, pdf_new_num(ar, round((m[1] * x + m[3] * y + m[5]) * 1000) / 1000));
			}
			pdf_array_push(ar, na, one);
		}
	} else {
		for (int k = 0; k + 1 < a->u.a.n; k += 2) {
			double x = pdf_num(a->u.a.v[k], 0), y = pdf_num(a->u.a.v[k + 1], 0);
			pdf_array_push(ar, na, pdf_new_num(ar, round((m[0] * x + m[2] * y + m[4]) * 1000) / 1000));
			pdf_array_push(ar, na, pdf_new_num(ar, round((m[1] * x + m[3] * y + m[5]) * 1000) / 1000));
		}
	}
	pdf_dict_put(ar, d, key, na);
}

static int redo_shape(PdfEdit *e, int page, int index, PObj *a, const char *sub, const double nr[4], const double m[6])
{
	Pdf *p = pdf_edit_doc(e);
	PdfAnnotSpec s = { .replace = index + 1, .rgb = { 0, 0, 0 } };
	PObj *c = pdf_get(p, a, "C");
	for (int i = 0; i < 3 && pdf_len(c) >= 3; i++) s.rgb[i] = pdf_num(pdf_at(p, c, i), 0);
	s.width = pdf_num(pdf_get(p, pdf_get(p, a, "BS"), "W"), 1);
	s.opacity = pdf_num(pdf_get(p, a, "CA"), 1);
	char *who = pdf_text_utf8(pdf_get(p, a, "T")), *txt = pdf_text_utf8(pdf_get(p, a, "Contents"));
	s.author = who;
	s.text = txt;
	double **st = NULL;
	int *ns = NULL, nst = 0;
	if (!strcmp(sub, "Square") || !strcmp(sub, "Circle")) {
		s.type = sub[0] == 'S' ? PA_SQUARE : PA_CIRCLE;
		memcpy(s.rect, nr, sizeof s.rect);
	} else if (!strcmp(sub, "Line")) {
		PObj *l = pdf_get(p, a, "L");
		for (int k = 0; k < 2; k++) {
			double x = pdf_num(pdf_at(p, l, 2 * k), 0), y = pdf_num(pdf_at(p, l, 2 * k + 1), 0);
			s.line[2 * k] = m[0] * x + m[2] * y + m[4];
			s.line[2 * k + 1] = m[1] * x + m[3] * y + m[5];
		}
		s.type = pdf_is_name(pdf_at(p, pdf_get(p, a, "LE"), 1), "OpenArrow") ? PA_ARROW : PA_LINE;
	} else {
		PObj *il = pdf_get(p, a, "InkList");
		int n = pdf_len(il);
		st = calloc((size_t)n + 1, sizeof *st);
		ns = calloc((size_t)n + 1, sizeof *ns);
		for (int k = 0; st && ns && k < n; k++) {
			PObj *one = pdf_at(p, il, k);
			int np = pdf_len(one) / 2;
			st[nst] = malloc(((size_t)np + 1) * 2 * sizeof **st);
			if (!st[nst]) break;
			for (int i = 0; i < np; i++) {
				double x = pdf_num(pdf_at(p, one, 2 * i), 0), y = pdf_num(pdf_at(p, one, 2 * i + 1), 0);
				st[nst][2 * i] = m[0] * x + m[2] * y + m[4];
				st[nst][2 * i + 1] = m[1] * x + m[3] * y + m[5];
			}
			ns[nst++] = np;
		}
		s.type = PA_INK;
		s.ink = (const double *const *)st;
		s.nink = ns;
		s.nstrokes = nst;
	}
	char err[200];
	int r = pdf_annot_add(e, page, &s, err, sizeof err) >= 0 ? 0 : -1;
	for (int k = 0; k < nst; k++) free(st[k]);
	free(st);
	free(ns);
	free(who);
	free(txt);
	return r;
}

/* 把註解搬到新的外框（頁面座標）：座標陣列（QuadPoints、InkList、L、Vertices）跟著變 */
/* 第 index 個註解可以改的那一份 */
static PObj *annot_rw(PdfEdit *e, int page, int index)
{
	PObj *arr = annots_rw(e, page);
	if (!arr || index < 0 || index >= arr->u.a.n) return NULL;
	PObj *ref = arr->u.a.v[index];
	PObj *a = ref->t == PO_REF ? pdf_edit_obj(e, ref->u.ref.num) : ref;
	return a->t == PO_DICT ? a : NULL;
}

int pdf_annot_set_rect(PdfEdit *e, int page, int index, const double nr[4])
{
	Pdf *p = pdf_edit_doc(e);
	PdfArena *ar = pdf_edit_arena(e);
	PObj *a = annot_rw(e, page, index);
	if (!a) return -1;
	double r[4];
	if (!pdf_rect(p, pdf_get(p, a, "Rect"), r) || r[2] - r[0] < 1e-6 || r[3] - r[1] < 1e-6) return -1;
	double sx = (nr[2] - nr[0]) / (r[2] - r[0]), sy = (nr[3] - nr[1]) / (r[3] - r[1]);
	double m[6] = { sx, 0, 0, sy, nr[0] - r[0] * sx, nr[1] - r[1] * sy };
	/* 我們畫的方框、橢圓、直線、筆畫：重新產生外觀（不然線會跟著變粗變細） */
	const char *sub = pdf_name(pdf_get(p, a, "Subtype"));
	PObj *nm = pdf_get(p, a, "NM");
	int ours = nm->t == PO_STR && nm->u.s.n > 7 && !memcmp(nm->u.s.s, "pomelo-", 7);
	if (ours && sub && (!strcmp(sub, "Square") || !strcmp(sub, "Circle") || !strcmp(sub, "Line") || !strcmp(sub, "Ink")))
		return redo_shape(e, page, index, a, sub, nr, m);
	pdf_dict_put(ar, a, "Rect", pdf_new_nums(ar, nr, 4));
	map_nums(ar, a, "QuadPoints", m, 0);
	map_nums(ar, a, "L", m, 0);
	map_nums(ar, a, "Vertices", m, 0);
	map_nums(ar, a, "CL", m, 0);
	map_nums(ar, a, "InkList", m, 1);
	pdf_dict_put(ar, a, "M", pdf_new_date(ar, time(NULL)));
	return 0;
}

/* 改便利貼、文字以外註解的內容（/Contents） */
int pdf_annot_set_contents(PdfEdit *e, int page, int index, const char *text)
{
	PdfArena *ar = pdf_edit_arena(e);
	PObj *a = annot_rw(e, page, index);
	if (!a) return -1;
	pdf_dict_put(ar, a, "Contents", pdf_new_text(ar, text));
	pdf_dict_put(ar, a, "M", pdf_new_date(ar, time(NULL)));
	return 0;
}

/* ------------------------------------------------------------------ */
/* 加上可以選取的文字：Type3 字型                                       */
/* ------------------------------------------------------------------ */

/* 一個字的外框（千分之一 em），回傳寬度；bb 是外框範圍 */
static double vglyph(PdfVFont *v, unsigned u, PdfBuf *b, double bb[4])
{
	static const FT_Outline_Funcs fn = { mv, ln, conic, cubic, 0, 0 };
	FT_UInt g;
	FT_Face f = glyph_of(v, u, &g);
	bb[0] = bb[1] = bb[2] = bb[3] = 0;
	if (!g || FT_Load_Glyph(f, g, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP)) return u == ' ' ? 300 : 500;
	double k = 1000.0 / f->units_per_EM;
	if (f->glyph->format == FT_GLYPH_FORMAT_OUTLINE && f->glyph->outline.n_points) {
		/* 加粗：筆畫左右各加 1.5%（跟文書處理器用「填色加描邊」模擬的粗體差不多） */
		if (v->embolden) { FT_Pos st = f->units_per_EM * 3 / 100; FT_Outline_EmboldenXY(&f->glyph->outline, st, st); }
		FT_BBox cb;
		FT_Outline_Get_CBox(&f->glyph->outline, &cb);
		bb[0] = floor(cb.xMin * k); bb[1] = floor(cb.yMin * k); bb[2] = ceil(cb.xMax * k); bb[3] = ceil(cb.yMax * k);
		Dec d = { b, 0, 0, k, 0, 0 };
		FT_Outline_Decompose(&f->glyph->outline, &fn, &d);
	}
	return f->glyph->metrics.horiAdvance * k;
}

/* 用到的字做成一個 Type3 字型（最多 255 個不同的字）；codes 得到要畫的字碼（十六進位字串），*w 是總寬度（千分之一 em） */
static int t3_font(PdfEdit *e, PdfVFont *v, const char *utf8, PdfBuf *codes, double *w)
{
	PdfArena *ar = pdf_edit_arena(e);
	unsigned uni[256];
	int nu = 0;
	*w = 0;
	pb_put(codes, "<", 1);
	const char *s = utf8;
	unsigned u;
	while (utf8_next(&s, &u)) {
		if (u == '\n' || u == '\r') continue;
		int k = 0;
		while (k < nu && uni[k] != u) k++;
		if (k == nu) { if (nu == 255) return -1; uni[nu++] = u; }
		pb_printf(codes, "%02x", k + 1);
	}
	pb_put(codes, ">", 1);
	PObj *procs = pdf_new(ar, PO_DICT), *diffs = pdf_new(ar, PO_ARRAY), *widths = pdf_new(ar, PO_ARRAY);
	double fb[4] = { 0, -250, 1000, 1000 };
	double adv[256];
	pdf_array_push(ar, diffs, pdf_new_num(ar, 1));
	for (int k = 0; k < nu; k++) {
		PdfBuf path = { 0 }, cp = { 0 };
		double bb[4];
		adv[k] = vglyph(v, uni[k], &path, bb);
		pb_num(&cp, adv[k]);
		pb_puts(&cp, " 0 ");
		for (int q = 0; q < 4; q++) { pb_num(&cp, bb[q]); pb_put(&cp, " ", 1); }
		pb_puts(&cp, "d1\n");
		if (path.n) { pb_put(&cp, path.b, path.n); pb_puts(&cp, "f\n"); }
		char nm[16];
		snprintf(nm, sizeof nm, "g%d", k + 1);
		int pn = pdf_edit_stream(e, pdf_new(ar, PO_DICT), cp.b ? cp.b : (unsigned char *)"", cp.n, 1);
		pdf_dict_put(ar, procs, pa_strndup(ar, nm, strlen(nm)), pdf_ref(ar, pn));
		pdf_array_push(ar, diffs, pdf_new_name(ar, nm));
		pdf_array_push(ar, widths, pdf_new_num(ar, round(adv[k] * 100) / 100));
		fb[0] = MIN(fb[0], bb[0]); fb[1] = MIN(fb[1], bb[1]); fb[2] = MAX(fb[2], bb[2]); fb[3] = MAX(fb[3], bb[3]);
		pb_free(&path);
		pb_free(&cp);
	}
	for (const char *q = utf8; utf8_next(&q, &u);) {
		if (u == '\n' || u == '\r') continue;
		for (int k = 0; k < nu; k++) if (uni[k] == u) { *w += adv[k]; break; }
	}
	/* ToUnicode：字碼 → 原本的字（UTF-16BE） */
	PdfBuf tu = { 0 };
	pb_puts(&tu, "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
	             "/CMapName /Pomelo-T3-UCS def\n/CMapType 2 def\n1 begincodespacerange\n<01> <ff>\nendcodespacerange\n");
	pb_printf(&tu, "%d beginbfchar\n", nu);
	for (int k = 0; k < nu; k++) {
		if (uni[k] >= 0x10000) {
			unsigned c = uni[k] - 0x10000;
			pb_printf(&tu, "<%02x> <%04x%04x>\n", k + 1, 0xd800 + (c >> 10), 0xdc00 + (c & 0x3ff));
		} else pb_printf(&tu, "<%02x> <%04x>\n", k + 1, uni[k]);
	}
	pb_puts(&tu, "endbfchar\nendcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n");
	int tun = pdf_edit_stream(e, pdf_new(ar, PO_DICT), tu.b, tu.n, 1);
	pb_free(&tu);
	PObj *enc = pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, enc, "Type", pdf_new_name(ar, "Encoding"));
	pdf_dict_put(ar, enc, "Differences", diffs);
	PObj *f = pdf_new(ar, PO_DICT);
	double fm[6] = { 0.001, 0, 0, 0.001, 0, 0 };
	pdf_dict_put(ar, f, "Type", pdf_new_name(ar, "Font"));
	pdf_dict_put(ar, f, "Subtype", pdf_new_name(ar, "Type3"));
	pdf_dict_put(ar, f, "FontBBox", pdf_new_nums(ar, fb, 4));
	pdf_dict_put(ar, f, "FontMatrix", pdf_new_nums(ar, fm, 6));
	pdf_dict_put(ar, f, "CharProcs", procs);
	pdf_dict_put(ar, f, "Encoding", enc);
	pdf_dict_put(ar, f, "FirstChar", pdf_new_num(ar, 1));
	pdf_dict_put(ar, f, "LastChar", pdf_new_num(ar, nu ? nu : 1));
	pdf_dict_put(ar, f, "Widths", widths);
	pdf_dict_put(ar, f, "Resources", pdf_new(ar, PO_DICT));
	pdf_dict_put(ar, f, "ToUnicode", pdf_ref(ar, tun));
	return pdf_edit_add(e, f);
}

/* 頁面的資源字典（可以改的複本，直接放在頁面上，不動共用的那一份） */
static PObj *page_res_rw(PdfEdit *e, int page)
{
	Pdf *p = pdf_edit_doc(e);
	PdfArena *ar = pdf_edit_arena(e);
	PObj *pd = pdf_edit_page(e, page);
	if (!pd) return NULL;
	PObj *raw = pdf_dict_raw(pd, "Resources");
	if (raw->t == PO_DICT) return raw;   /* 頁面字典已經是複本 */
	PObj *src = p->pages[page].res;
	PObj *res = src && src->t == PO_DICT ? pdf_copy(ar, src) : pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, pd, "Resources", res);
	return res;
}

/* 資源裡加一項（例如字型），回傳名稱 */
static const char *res_add(PdfEdit *e, PObj *res, const char *cat, int num, const char *prefix)
{
	Pdf *p = pdf_edit_doc(e);
	PdfArena *ar = pdf_edit_arena(e);
	PObj *d = pdf_resolve(p, pdf_dict_raw(res, cat));
	PObj *nd = d->t == PO_DICT ? pdf_copy(ar, d) : pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, res, cat, nd);
	char name[32];
	for (int k = 1;; k++) {
		snprintf(name, sizeof name, "%s%d", prefix, k);
		if (pdf_dict_raw(nd, name)->t == PO_NULL) break;
	}
	char *key = pa_strndup(ar, name, strlen(name));
	pdf_dict_put(ar, nd, key, pdf_ref(ar, num));
	return key;
}

/* 一行一行寫：BT … ET（座標是頁面座標，方向 angle） */
static void text_ops(PdfBuf *b, const char *font, PdfBuf *codes_per_line, int nlines, double x, double y, double size, double angle, const double rgb[3])
{
	double c = cos(angle), s = sin(angle), lh = size * 1.3;
	pb_puts(b, "BT\n/");
	pb_puts(b, font);
	pb_put(b, " ", 1);
	pb_num(b, size);
	pb_puts(b, " Tf\n");
	color_op(b, rgb, 0);
	for (int i = 0; i < nlines; i++) {
		double lx = x + s * lh * i, ly = y - c * lh * i;
		pb_num(b, c); pb_put(b, " ", 1); pb_num(b, s); pb_put(b, " ", 1); pb_num(b, -s); pb_put(b, " ", 1); pb_num(b, c); pb_put(b, " ", 1);
		pb_num(b, lx); pb_put(b, " ", 1); pb_num(b, ly); pb_puts(b, " Tm ");
		pb_put(b, codes_per_line[i].b, codes_per_line[i].n);
		pb_puts(b, " Tj\n");
	}
	pb_puts(b, "ET\n");
}

/* 文字 → 每行的字碼（同一個 Type3 字型） */
static int lines_to_t3(PdfEdit *e, const char *family, int bold, const char *text, PdfBuf **lines, int *nl, double *width, char *err, size_t en)
{
	PdfVFont *v = pdf_vfont_open(family, bold);
	if (!v) { snprintf(err, en, "找不到可以用的字型"); return -1; }
	PdfBuf all = { 0 };
	double w;
	int fnum = t3_font(e, v, text, &all, &w);
	if (width) *width = w;
	pb_free(&all);
	if (fnum < 0) { pdf_vfont_close(v); snprintf(err, en, "不同的字太多了（最多 255 個）"); return -1; }
	/* 再分行編一次碼（字碼跟字型一致：照 t3_font 的順序） */
	unsigned uni[256];
	int nu = 0;
	for (const char *s = text;;) {
		unsigned u;
		if (!utf8_next(&s, &u)) break;
		if (u == '\n' || u == '\r') continue;
		int k = 0;
		while (k < nu && uni[k] != u) k++;
		if (k == nu && nu < 256) uni[nu++] = u;
	}
	int cnt = 1;
	for (const char *s = text; *s; s++) if (*s == '\n') cnt++;
	*lines = calloc((size_t)cnt, sizeof **lines);
	*nl = cnt;
	int li = 0;
	pb_put(&(*lines)[0], "<", 1);
	for (const char *s = text;;) {
		unsigned u;
		if (!utf8_next(&s, &u)) break;
		if (u == '\r') continue;
		if (u == '\n') { pb_put(&(*lines)[li], ">", 1); li++; pb_put(&(*lines)[li], "<", 1); continue; }
		int k = 0;
		while (k < nu && uni[k] != u) k++;
		pb_printf(&(*lines)[li], "%02x", k + 1);
	}
	pb_put(&(*lines)[li], ">", 1);
	pdf_vfont_close(v);
	return fnum;
}

/* PF_… → fontconfig 的字型（逗號分開的是備援） */
static const char *font_family(int font)
{
	switch (font) {
	case PF_SERIF: return "Noto Serif CJK TC,AR PL UMing TW,serif";
	case PF_KAI: return "AR PL UKai TW,Noto Serif CJK TC,serif";
	default: return "Noto Sans CJK TC,sans-serif";
	}
}

int pdf_text_add(PdfEdit *e, int page, double ux, double uy, double size, double angle, const double rgb[3], const char *text, int font, int bold, char *err, size_t en)
{
	Pdf *p = pdf_edit_doc(e);
	if (page < 0 || page >= p->npages || !pdf_edit_page(e, page)) { snprintf(err, en, "這一頁不能修改"); return -1; }
	if (!text || !*text) return 0;
	PdfBuf *lines;
	int nl;
	int fnum = lines_to_t3(e, font_family(font), bold > 0, text, &lines, &nl, NULL, err, en);
	if (fnum < 0) return -1;
	const char *fname = res_add(e, page_res_rw(e, page), "Font", fnum, "PomT");
	PdfBuf b = { 0 };
	pb_puts(&b, "q\n");
	text_ops(&b, fname, lines, nl, ux, uy, size, angle, rgb);
	pb_puts(&b, "Q\n");
	for (int i = 0; i < nl; i++) pb_free(&lines[i]);
	free(lines);
	int qc = 0;
	int r = append_content(e, page, b.b, b.n, &qc);
	pb_free(&b);
	if (r) { snprintf(err, en, "這一頁不能修改"); return -1; }
	return 0;
}

static int by_del(const void *a, const void *b)
{
	const PdfGlyphDel *x = a, *y = b;
	if (x->sop != y->sop) return x->sop - y->sop;
	if (x->elem != y->elem) return x->elem - y->elem;
	return x->coff - y->coff;
}

/* 原本那些字用的字型：明體、楷體還是黑體，粗不粗（找 sop 之前最後一個 Tf） */
static int match_font(Pdf *p, int page, const unsigned char *d, size_t n, int sop, char *family, size_t fl, int *bold)
{
	family[0] = 0;
	*bold = 0;
	int kind;
	PdfArena ar = { 0 };
	PdfOp *ops;
	int nops = pdf_content_ops(p, d, n, &ar, &ops);
	const char *fname = NULL;
	int tr = 0, trs[64], nq = 0;   /* 文字的描繪模式跟著 q／Q 存回 */
	for (int i = 0; i < nops && ops[i].start <= (size_t)sop; i++) {
		if (!strcmp(ops[i].op, "Tf") && ops[i].narg >= 2 && ops[i].arg[ops[i].narg - 2]->t == PO_NAME) fname = ops[i].arg[ops[i].narg - 2]->u.s.s;
		else if (!strcmp(ops[i].op, "Tr") && ops[i].narg >= 1) tr = (int)pdf_num(ops[i].arg[ops[i].narg - 1], 0);
		else if (!strcmp(ops[i].op, "q")) { if (nq < 64) trs[nq] = tr; nq++; }
		else if (!strcmp(ops[i].op, "Q") && nq > 0) { nq--; if (nq < 64) tr = trs[nq]; }
	}
	PObj *f = fname ? pdf_get(p, pdf_get(p, p->pages[page].res, "Font"), fname) : &pdf_null;
	free(ops);
	char name[256] = "";
	const char *bf = pdf_name(pdf_get(p, f, "BaseFont"));
	PObj *desc = pdf_get(p, f, "FontDescriptor");
	PObj *df = pdf_at(p, pdf_get(p, f, "DescendantFonts"), 0);
	if (df->t == PO_DICT) { if (!bf || !*bf) bf = pdf_name(pdf_get(p, df, "BaseFont")); desc = pdf_get(p, df, "FontDescriptor"); }
	if (bf) snprintf(name, sizeof name, "%s", bf);
	long flags = (long)pdf_int(pdf_get(p, desc, "Flags"), 0);
	pa_free(&ar);
	char low[256];
	size_t i = 0;
	for (; name[i] && i < sizeof low - 1; i++) low[i] = (char)((name[i] >= 'A' && name[i] <= 'Z') ? name[i] + 32 : name[i]);
	low[i] = 0;
	if (strstr(low, "kai") || strstr(name, "楷") || strstr(name, "\xbc\xd0")) { kind = PF_KAI; snprintf(family, fl, "%s", font_family(PF_KAI)); }
	else if (strstr(low, "ming") || strstr(name, "明")) { kind = PF_SERIF; snprintf(family, fl, "AR PL UMing TW,Noto Serif CJK TC,serif"); }
	else if (strstr(low, "song") || strstr(low, "sung") || strstr(low, "mincho") || strstr(low, "serif") || strstr(low, "times") ||
	         strstr(low, "batang") || strstr(low, "myeongjo") || strstr(name, "宋") || (flags & 2)) { kind = PF_SERIF; snprintf(family, fl, "%s", font_family(PF_SERIF)); }
	else { kind = PF_SANS; snprintf(family, fl, "%s", font_family(PF_SANS)); }
	/* 粗體：字型名稱、旗標，或是用「填色加描邊」（2 Tr）模擬的粗體 */
	if (strstr(low, "bold") || strstr(low, "black") || strstr(low, "heavy") || strstr(name, "粗") || (flags & (1L << 18)) || tr == 2) *bold = 1;
	return kind;
}

int pdf_text_font(Pdf *p, int page, const PdfText *t, int a, int *bold)
{
	*bold = 0;
	if (page < 0 || page >= p->npages || a < 0 || a >= t->n || t->c[a].sop < 0) return PF_SANS;
	size_t n;
	unsigned char *d = pdf_contents(p, p->pages[page].dict, &n);
	if (!d) return PF_SANS;
	char family[128];
	int k = match_font(p, page, d, n, t->c[a].sop, family, sizeof family, bold);
	free(d);
	return k;
}

/* 新字插在哪裡：原本那一行的 ET 後面；那一行在 q…Q 的裁切範圍裡（例如表格的一格）就插在跳出那一層的地方，
 * 新的字比原本的長也不會被切掉。m 得到插入那裡的 CTM（從頁面開頭算 q、Q、cm）、bt 得到 BT 那裡的 CTM；找不到 BT 回傳 -1 */
static int insert_at(const PdfOp *ops, int nops, size_t sbt, size_t *at, double m[6], double bt_m[6])
{
	enum { MAXQ = 64 };
	struct { double m[6]; int clip; } st[MAXQ];
	memset(st, 0, sizeof st[0]);
	st[0].m[0] = st[0].m[3] = 1;
	int dep = 0, bt = -1, target = -1;
	size_t et_at = 0;
	double et_m[6] = { 0 };
	for (int i = 0; i < nops; i++) {
		const PdfOp *o = &ops[i];
		int lv = dep < MAXQ ? dep : MAXQ - 1;
		if (!strcmp(o->op, "q")) {
			if (dep + 1 < MAXQ) { st[dep + 1] = st[dep]; st[dep + 1].clip = 0; }
			dep++;
		} else if (!strcmp(o->op, "Q")) {
			if (dep > 0) dep--;
			if (et_at && target >= 0 && dep == target) { *at = o->end; memcpy(m, st[dep < MAXQ ? dep : MAXQ - 1].m, sizeof st[0].m); return 0; }
		} else if (!strcmp(o->op, "cm") && o->narg >= 6) {
			double a[6], *c = st[lv].m, r[6];
			for (int k = 0; k < 6; k++) a[k] = pdf_num(o->arg[o->narg - 6 + k], 0);
			r[0] = a[0] * c[0] + a[1] * c[2]; r[1] = a[0] * c[1] + a[1] * c[3];
			r[2] = a[2] * c[0] + a[3] * c[2]; r[3] = a[2] * c[1] + a[3] * c[3];
			r[4] = a[4] * c[0] + a[5] * c[2] + c[4]; r[5] = a[4] * c[1] + a[5] * c[3] + c[5];
			memcpy(c, r, sizeof r);
		} else if (!strcmp(o->op, "W") || !strcmp(o->op, "W*")) st[lv].clip = 1;
		else if (!strcmp(o->op, "BT") && o->start == sbt && bt < 0) {
			bt = i;
			memcpy(bt_m, st[lv].m, sizeof st[0].m);
			/* 最外面一層有裁切的 q（沒有 q 包著的裁切跳不出去，就不管了） */
			for (int k = 1; k <= dep && k < MAXQ; k++) if (st[k].clip) { target = k - 1; break; }
		} else if (!strcmp(o->op, "ET") && bt >= 0 && !et_at) {
			et_at = o->end;
			memcpy(et_m, st[lv].m, sizeof et_m);
			if (target < 0) break;
		}
	}
	if (!et_at) return -1;
	*at = et_at;
	memcpy(m, et_m, sizeof et_m);
	return 0;
}

int pdf_text_replace(PdfEdit *e, int page, const PdfText *t, int a, int b, const char *text, int font, int bold_want, char *err, size_t en)
{
	Pdf *p = pdf_edit_doc(e);
	PdfArena *ar = pdf_edit_arena(e);
	if (page < 0 || page >= p->npages || a < 0 || b > t->n || a >= b) { snprintf(err, en, "沒有選到字"); return -1; }
	PObj *pd = pdf_edit_page(e, page);
	if (!pd) { snprintf(err, en, "這一頁不能修改"); return -1; }
	for (int i = a; i < b; i++) {
		if (t->c[i].vert) { snprintf(err, en, "直書的字還不能修改"); return -1; }
		if (t->c[i].sop < 0) { snprintf(err, en, "這些字在頁面的表單物件裡，還不能直接修改"); return -1; }
	}
	PdfGlyphDel *g = malloc((size_t)(b - a) * sizeof *g);
	if (!g) return -1;
	int ng = 0;
	/* 第一個字那個 BT 裡刪掉的字寬度先當 0（後面再把新字的寬度給第一個字）；別的 BT 裡的照原本的寬度留空，那些 BT 後面的字才不會跑掉 */
	for (int i = a; i < b; i++) {
		const PdfChar *c = &t->c[i];
		if (!c->clen) continue;
		g[ng++] = (PdfGlyphDel){ c->sop, c->elem, c->coff, c->clen, c->sbt == t->c[a].sbt ? 0 : c->tadv };
	}
	qsort(g, (size_t)ng, sizeof *g, by_del);
	int k = 0;
	for (int i = 0; i < ng; i++) if (!k || by_del(&g[k - 1], &g[i])) g[k++] = g[i];   /* 連字：同一個字碼只刪一次 */
	ng = k;
	size_t n, nn;
	unsigned char *d = pdf_contents(p, p->pages[page].dict, &n);
	if (!d) { free(g); snprintf(err, en, "讀不到頁面的內容"); return -1; }
	/* 一行：換行換成空白 */
	char *one = text ? strdup(text) : NULL;
	for (char *q = one; q && *q; q++) if (*q == '\n' || *q == '\r') *q = ' ';
	text = one;
	char family[128];
	int bold;
	match_font(p, page, d, n, t->c[a].sop, family, sizeof family, &bold);
	if (font != PF_AUTO) snprintf(family, sizeof family, "%s", font_family(font));
	if (bold_want >= 0) bold = bold_want;
	double neww = 0;
	/* 新的字插在原本那一行的後面（文字的順序不會亂，見 insert_at），用那裡的 CTM 的反矩陣換回頁面座標 */
	PdfBuf ins = { 0 };
	PdfInsert in = { 0 };
	int nin = 0;
	if (text && *text) {
		const PdfChar *c0 = &t->c[a];
		double rgb[3] = { (c0->rgb >> 16 & 255) / 255.0, (c0->rgb >> 8 & 255) / 255.0, (c0->rgb & 255) / 255.0 };
		PdfBuf *lines;
		int nl;
		int fnum = lines_to_t3(e, family, bold, text, &lines, &nl, &neww, err, en);
		if (fnum < 0) { free(d); free(g); free(one); return -1; }
		const char *fname = res_add(e, page_res_rw(e, page), "Font", fnum, "PomT");
		cairo_matrix_t cm;
		if (t->ctm) {
			PdfArena oar = { 0 };
			PdfOp *ops;
			int nops = pdf_content_ops(p, d, n, &oar, &ops);
			double im[6], bm[6];
			const float *cf = t->ctm + (size_t)a * 6;
			if (!insert_at(ops, nops, (size_t)c0->sbt, &in.at, im, bm)) {
				/* 自己算的 CTM 跟畫的時候記下來的不一樣（不該發生）：還是插在 ET 後面、用記下來的 */
				int same = 1;
				for (int k = 0; k < 6; k++) if (fabs(bm[k] - cf[k]) > 1e-3 * (1 + fabs(cf[k]))) same = 0;
				if (!same) {
					for (int i = 0; i < nops; i++)
						if (ops[i].start == (size_t)c0->sbt && !strcmp(ops[i].op, "BT")) { int k2 = pdf_content_match(ops, nops, i); if (k2 >= 0) in.at = ops[k2].end; break; }
					for (int k = 0; k < 6; k++) im[k] = cf[k];
				}
				cairo_matrix_init(&cm, im[0], im[1], im[2], im[3], im[4], im[5]);
				nin = cairo_matrix_invert(&cm) == CAIRO_STATUS_SUCCESS;
			}
			free(ops);
			pa_free(&oar);
		}
		pb_puts(&ins, "q\n");
		if (nin) {
			double inv[6] = { cm.xx, cm.yx, cm.xy, cm.yy, cm.x0, cm.y0 };
			for (int q = 0; q < 6; q++) { pb_num(&ins, inv[q]); pb_put(&ins, " ", 1); }
			pb_puts(&ins, "cm\n");
		}
		text_ops(&ins, fname, lines, nl, c0->ox, c0->oy, c0->size > 0 ? c0->size : 12, c0->angle, rgb);
		pb_puts(&ins, "Q");
		for (int i = 0; i < nl; i++) pb_free(&lines[i]);
		free(lines);
		in.data = ins.b;
		in.len = ins.n;
	}
	/* 同一個 BT 後面的字跟著挪：刪掉的字原本佔的寬度換成新字的寬度（像在文書處理器裡改字） */
	if (ng) g[0].tadv = (float)neww;
	unsigned char *nd = pdf_content_rewrite(p, d, n, NULL, 0, g, ng, nin ? &in : NULL, nin, &nn);
	free(d);
	free(g);
	free(one);
	if (!nd) { pb_free(&ins); snprintf(err, en, "讀不到頁面的內容"); return -1; }
	PdfBuf out = { 0 };
	if (!nin && ins.n) {
		/* 找不到原本那一行的位置：整頁包起來，畫在最後面 */
		pb_puts(&out, "q\n");
		pb_put(&out, nd, nn);
		pb_puts(&out, "\nQ\n");
		pb_put(&out, ins.b, ins.n);
		pb_puts(&out, "\n");
	} else pb_put(&out, nd, nn);
	free(nd);
	pb_free(&ins);
	int num = pdf_edit_stream(e, pdf_new(ar, PO_DICT), out.b, out.n, 1);
	pb_free(&out);
	pdf_dict_put(ar, pd, "Contents", pdf_ref(ar, num));
	return 0;
}

/* ------------------------------------------------------------------ */
/* 浮水印                                                              */
/* ------------------------------------------------------------------ */

typedef struct { int kind; unsigned long long key; char label[200]; size_t start, end; int annot, strong; } WmItem;

static unsigned long long fnv(const void *d, size_t n, unsigned long long h)
{
	const unsigned char *s = d;
	if (!h) h = 1469598103934665603ULL;
	for (size_t i = 0; i < n; i++) { h ^= s[i]; h *= 1099511628211ULL; }
	return h;
}

static int wm_name(const char *n)
{
	if (!n) return 0;
	char low[256];
	size_t i = 0;
	for (; n[i] && i < sizeof low - 1; i++) low[i] = (char)((n[i] >= 'A' && n[i] <= 'Z') ? n[i] + 32 : n[i]);
	low[i] = 0;
	return strstr(low, "watermark") || strstr(low, "wasserzeichen") || strstr(low, "filigrane") || strstr(low, "marca de agua") ||
	       strstr(n, "浮水印") || strstr(n, "水印") || strstr(n, "透かし");
}

/* OCG（圖層）是不是浮水印圖層：名稱 */
static int ocg_wm(Pdf *p, PObj *oc, char *label, size_t ln)
{
	oc = pdf_resolve(p, oc);
	if (oc->t != PO_DICT) return 0;
	PObj *ocgs = pdf_get(p, oc, "OCGs");
	if (ocgs->t == PO_DICT) oc = ocgs;
	else if (pdf_len(ocgs)) oc = pdf_at(p, ocgs, 0);
	char *n = pdf_text_utf8(pdf_get(p, oc, "Name"));
	int r = wm_name(n);
	if (r) snprintf(label, ln, "%s", n);
	free(n);
	return r;
}

static void item_add(WmItem **v, int *n, int *cap, WmItem it)
{
	if (*n == *cap) {
		*cap = *cap ? *cap * 2 : 16;
		WmItem *nv = realloc(*v, (size_t)*cap * sizeof *nv);
		if (!nv) return;
		*v = nv;
	}
	(*v)[(*n)++] = it;
}

/* 一段字轉 UTF-8（給名稱用，太長就截掉；空白收成一個） */
static void chars_utf8(const PdfChar *c, int n, char *out, size_t on)
{
	size_t k = 0;
	unsigned prev = 0;
	for (int q = 0; q < n; q++) {
		unsigned u = c[q].uni;
		if (!u) continue;
		int cjk = u >= 0x2e80 && prev >= 0x2e80;   /* 中日文字之間不用空白 */
		prev = u;
		if ((c[q].space_before || c[q].newline) && !cjk && k && out[k - 1] != ' ' && k + 1 < on) out[k++] = ' ';
		if (u <= ' ') { if (k && out[k - 1] != ' ' && k + 1 < on) out[k++] = ' '; continue; }
		if (k + 5 >= on) break;
		if (u < 0x80) out[k++] = (char)u;
		else if (u < 0x800) { out[k++] = (char)(0xc0 | u >> 6); out[k++] = (char)(0x80 | (u & 63)); }
		else if (u < 0x10000) { out[k++] = (char)(0xe0 | u >> 12); out[k++] = (char)(0x80 | (u >> 6 & 63)); out[k++] = (char)(0x80 | (u & 63)); }
		else { out[k++] = (char)(0xf0 | u >> 18); out[k++] = (char)(0x80 | (u >> 12 & 63)); out[k++] = (char)(0x80 | (u >> 6 & 63)); out[k++] = (char)(0x80 | (u & 63)); }
	}
	while (k && out[k - 1] == ' ') k--;
	out[k] = 0;
}

/* 字看起來像浮水印：斜的、半透明或很淡 */
static int wm_look(const PdfChar *c)
{
	double ang = fmod(fabs(c->angle) * 180 / M_PI, 90);
	unsigned r = c->rgb >> 16 & 255, g = c->rgb >> 8 & 255, b = c->rgb & 255;
	double lum = (0.299 * r + 0.587 * g + 0.114 * b) / 255;
	return (ang > 5 && ang < 85) || c->alpha < 240 || lum > 0.6;
}

/* 內容串流 [start, end) 這段畫出來的字（含裡面用到的表單）；回傳第一個字，沒有字 NULL */
static const PdfChar *range_label(const PdfText *t, size_t start, size_t end, char *out, size_t on)
{
	out[0] = 0;
	int a = -1, b = -1;
	for (int i = 0; i < t->n; i++) {
		if (t->c[i].top < 0 || (size_t)t->c[i].top < start || (size_t)t->c[i].top >= end) continue;
		if (a < 0) a = i;
		b = i + 1;
	}
	if (a < 0) return NULL;
	chars_utf8(t->c + a, b - a, out, on);
	return t->c + a;
}

/* 一頁上可能是浮水印的東西 */
static int page_items(Pdf *p, int page, WmItem **out)
{
	WmItem *v = NULL;
	int n = 0, cap = 0;
	PdfPage *pg = &p->pages[page];
	/* 註解 */
	PObj *annots = pdf_get(p, pg->dict, "Annots");
	for (int i = 0; i < pdf_len(annots); i++) {
		PObj *a = pdf_at(p, annots, i);
		char lab[200] = "";
		if (pdf_is_name(pdf_get(p, a, "Subtype"), "Watermark")) {
			WmItem it = { WM_ANNOT, 1, "", 0, 0, i, 1 };
			char *c = pdf_text_utf8(pdf_get(p, a, "Contents"));
			if (c) { snprintf(it.label, sizeof it.label, "%s", c); free(c); }
			item_add(&v, &n, &cap, it);
		} else if (ocg_wm(p, pdf_get(p, a, "OC"), lab, sizeof lab)) {
			WmItem it = { WM_LAYER, fnv(lab, strlen(lab), 0), "", 0, 0, i, 1 };
			snprintf(it.label, sizeof it.label, "%s", lab);
			item_add(&v, &n, &cap, it);
		}
	}
	size_t len;
	unsigned char *d = pdf_contents(p, pg->dict, &len);
	if (!d) { *out = v; return n; }
	PdfText t;
	if (pdf_page_text(p, page, &t)) memset(&t, 0, sizeof t);
	PdfArena ar = { 0 };
	PdfOp *ops;
	int nops = pdf_content_ops(p, d, len, &ar, &ops);
	PObj *props = pdf_get(p, pg->res, "Properties"), *xobjs = pdf_get(p, pg->res, "XObject");
	size_t skip_to = 0;
	for (int i = 0; i < nops; i++) {
		PdfOp *op = &ops[i];
		if (op->start < skip_to) continue;
		if (!strcmp(op->op, "BDC") && op->narg >= 2 && op->arg[0]->t == PO_NAME) {
			const char *tag = op->arg[0]->u.s.s;
			PObj *pr = op->arg[1]->t == PO_NAME ? pdf_get(p, props, op->arg[1]->u.s.s) : pdf_resolve(p, op->arg[1]);
			int e = pdf_content_match(ops, nops, i);
			if (e < 0) continue;
			WmItem it = { -1, 0, "", op->start, ops[e].end, -1, 1 };
			if (!strcmp(tag, "Artifact")) {
				const char *st = pdf_name(pdf_get(p, pr, "Subtype")), *ty = pdf_name(pdf_get(p, pr, "Type"));
				if (st && !strcmp(st, "Watermark")) { it.kind = WM_MARKED; it.key = 1; }
				else if (st && !strcmp(st, "Background")) { it.kind = WM_BACKGROUND; it.key = 2; }
				else if (ty && !strcmp(ty, "Pagination") && st && (!strcmp(st, "Header") || !strcmp(st, "Footer"))) { it.kind = WM_HEADER; it.key = 3; }
				if (it.kind >= 0) range_label(&t, it.start, it.end, it.label, sizeof it.label);
			} else if (!strcmp(tag, "OC") && ocg_wm(p, pr, it.label, sizeof it.label)) { it.kind = WM_LAYER; it.key = fnv(it.label, strlen(it.label), 0); }
			if (it.kind >= 0) { item_add(&v, &n, &cap, it); skip_to = ops[e].end; }
			continue;
		}
		if (!strcmp(op->op, "Do") && op->narg >= 1 && op->arg[op->narg - 1]->t == PO_NAME) {
			PObj *x = pdf_get(p, xobjs, op->arg[op->narg - 1]->u.s.s);
			if (x->t != PO_STREAM) continue;
			WmItem it = { -1, 0, "", op->start, op->end, -1, 0 };
			if (ocg_wm(p, pdf_get(p, x, "OC"), it.label, sizeof it.label)) { it.kind = WM_LAYER; it.key = fnv(it.label, strlen(it.label), 0); it.strong = 1; }
			else {
				/* 同一個圖片或圖案：用內容的雜湊（每頁各一個一樣的物件也算） */
				size_t rn;
				unsigned char *raw = pdf_stream_raw(p, x, &rn);
				if (!raw) continue;
				int form = pdf_is_name(pdf_get(p, x, "Subtype"), "Form");
				it.kind = form ? WM_FORM : WM_IMAGE;
				it.key = fnv(raw, rn, form ? 7 : 11);
				free(raw);
				if (form) {
					const PdfChar *fc = range_label(&t, it.start, it.end, it.label, sizeof it.label);
					it.strong = fc && wm_look(fc);
				}
				else snprintf(it.label, sizeof it.label, "%d × %d", (int)pdf_int(pdf_get(p, x, "Width"), 0), (int)pdf_int(pdf_get(p, x, "Height"), 0));
			}
			item_add(&v, &n, &cap, it);
		}
	}
	/* 文字：同一個 BT 裡的字，看起來像浮水印（斜的、半透明、很大或很淡） */
	for (int i = 0; i < t.n;) {
		int j = i;
		while (j < t.n && t.c[j].sbt == t.c[i].sbt) j++;
		PdfChar *c = &t.c[i];
		int bt = -1, e = -1;
		if (c->sbt >= 0 && (size_t)c->sbt >= skip_to)
			for (int q = 0; q < nops; q++) if (ops[q].start == (size_t)c->sbt && !strcmp(ops[q].op, "BT")) { bt = q; e = pdf_content_match(ops, nops, q); break; }
		/* 已經在別的浮水印範圍裡（標記、圖層） */
		for (int q = 0; e >= 0 && q < n; q++) if (v[q].annot < 0 && v[q].start <= ops[bt].start && ops[e].end <= v[q].end) e = -1;
		if (e >= 0) {
			int look = wm_look(c);
			if (j - i >= 2 && ((look && c->size >= 20) || c->size >= 40)) {
				WmItem it = { WM_TEXT, 0, "", ops[bt].start, ops[e].end, -1, look };
				chars_utf8(t.c + i, j - i, it.label, sizeof it.label);
				it.key = fnv(it.label, strlen(it.label), 3);
				item_add(&v, &n, &cap, it);
			}
		}
		i = j;
	}
	free(ops);
	pa_free(&ar);
	free(d);
	pdf_text_free(&t);
	*out = v;
	return n;
}

int pdf_wm_scan(Pdf *p, PdfWm **out)
{
	PdfWm *v = NULL;
	int n = 0, cap = 0;
	for (int pg = 0; pg < p->npages; pg++) {
		WmItem *it;
		int ni = page_items(p, pg, &it);
		for (int i = 0; i < ni; i++) {
			int k = 0;
			while (k < n && !(v[k].kind == it[i].kind && v[k].key == it[i].key)) k++;
			if (k == n) {
				if (n == cap) {
					cap = cap ? cap * 2 : 16;
					PdfWm *nv = realloc(v, (size_t)cap * sizeof *nv);
					if (!nv) break;
					v = nv;
				}
				memset(&v[n], 0, sizeof v[n]);
				v[n].kind = it[i].kind;
				v[n].key = it[i].key;
				v[n].first = pg;
				v[n].def = it[i].strong;
				snprintf(v[n].label, sizeof v[n].label, "%s", it[i].label);
				n++;
			}
			/* 同一頁出現好幾次只算一頁 */
			int dup = 0;
			for (int q = 0; q < i; q++) if (it[q].kind == it[i].kind && it[q].key == it[i].key) dup = 1;
			if (!dup) v[k].npages++;
		}
		free(it);
	}
	/* 圖片、圖案、文字要在很多頁重複出現才算（文字只有一頁時要很明顯：上面已經篩過） */
	int k = 0;
	for (int i = 0; i < n; i++) {
		PdfWm *w = &v[i];
		int repeated = w->npages >= 2 && w->npages * 2 >= p->npages;
		if ((w->kind == WM_IMAGE || w->kind == WM_FORM) && !repeated) continue;
		if (w->kind == WM_TEXT && !repeated && p->npages > 1) continue;
		/* 預設勾選：明白標成浮水印的；文字要斜的、半透明或很淡的（很大的黑字可能只是標題） */
		w->def = w->kind == WM_MARKED || w->kind == WM_ANNOT || w->kind == WM_LAYER || ((w->kind == WM_TEXT || w->kind == WM_FORM) && w->def);
		v[k++] = *w;
	}
	*out = v;
	return k;
}

int pdf_wm_remove(PdfEdit *e, const PdfWm *w, int n, const unsigned char *sel, unsigned char *touched, char *err, size_t en)
{
	Pdf *p = pdf_edit_doc(e);
	PdfArena *ar = pdf_edit_arena(e);
	int removed = 0;
	for (int pg = 0; pg < p->npages; pg++) {
		WmItem *it;
		int ni = page_items(p, pg, &it);
		PdfRange *rm = malloc(((size_t)ni + 1) * sizeof *rm);
		int nrm = 0, nann = 0;
		int *kill = calloc((size_t)ni + 1, sizeof *kill);
		for (int i = 0; i < ni && rm && kill; i++) {
			int want = 0;
			for (int k = 0; k < n; k++) if (sel[k] && w[k].kind == it[i].kind && w[k].key == it[i].key) want = 1;
			if (!want) continue;
			if (it[i].annot >= 0) kill[nann++] = it[i].annot;
			else rm[nrm++] = (PdfRange){ it[i].start, it[i].end };
		}
		if (nrm) {
			size_t len, nn;
			unsigned char *d = pdf_contents(p, p->pages[pg].dict, &len);
			unsigned char *nd = d ? pdf_content_rewrite(p, d, len, rm, nrm, NULL, 0, NULL, 0, &nn) : NULL;
			free(d);
			PObj *pd = pdf_edit_page(e, pg);
			if (nd && pd) {
				int num = pdf_edit_stream(e, pdf_new(ar, PO_DICT), nd, nn, 1);
				pdf_dict_put(ar, pd, "Contents", pdf_ref(ar, num));
				removed += nrm;
				if (touched) touched[pg] = 1;
			}
			free(nd);
		}
		if (nann) {
			/* 從後面刪，前面的索引才不會變 */
			for (int a = 0; a < nann; a++) for (int b = a + 1; b < nann; b++) if (kill[b] > kill[a]) { int t = kill[a]; kill[a] = kill[b]; kill[b] = t; }
			for (int a = 0; a < nann; a++) if (!pdf_annot_delete(e, pg, kill[a])) removed++;
			if (touched) touched[pg] = 1;
		}
		free(kill);
		free(rm);
		free(it);
	}
	if (!removed) snprintf(err, en, "沒有移除任何東西");
	return removed;
}
