/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-font.c — 字型：Type1／TrueType／Type3（單位元組）與 Type0（CID，多位元組）
 *
 * 內嵌字型交給 FreeType 讀（Type1、CFF、TrueType、OpenType），沒內嵌的用 fontconfig 找替代字型，
 * 依字形名稱或 Unicode 找字。字寬一律照 PDF 寫的（/Widths、/W），字形只借用替代字型的外形。
 * FreeType 的 FT_Library 整個程式共用一個，建立／釋放字型時上鎖；字型本身只給開它的那個執行緒用。
 */
#define _GNU_SOURCE
#include "pdf.h"
#include <ft2build.h>
#include FT_FREETYPE_H
#include <cairo/cairo-ft.h>
#include <fontconfig/fontconfig.h>
#include <iconv.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

enum { FT1, FTT, FT3, FCID0, FCID2 };   /* Type1（含 CFF）、TrueType、Type3、CIDFontType0、CIDFontType2 */

typedef struct { int first, last; double w; } WRange;
typedef struct { int first, last; double w, vx, vy; } VRange;

struct PdfFont {
	PObj *dict;
	int type, embedded, symbolic, bold, italic, serif, fixed, subst, wmode;
	char name[128];
	FT_Face face;
	cairo_font_face_t *cface;
	/* 單位元組 */
	int gid[256];
	double width[256];
	unsigned char nuni[256];
	unsigned uni[256][4];
	/* Type3 */
	PObj *procs, *res;
	double fm[6];
	PObj *t3names[256];
	/* CID */
	PdfCMap *enc, *tou;
	int unienc;                      /* 編碼 CMap 是 Uni…-UCS2／UTF16 */
	double dw, dw2[2];
	WRange *w;
	int nw;
	VRange *w2;
	int nw2;
	unsigned short *cid2gid;
	int ncid2gid;
	const unsigned *cid2uni;         /* 字集的 CID → Unicode（poppler-data） */
	int ncid2uni;
	char collection[32];
	PdfFont *next;
};

struct PdfFonts {
	PdfFont *list;
	struct Sub { char key[300]; FT_Face face; cairo_font_face_t *cf; struct Sub *next; } *subs;
};

/* ------------------------------------------------------------------ */
/* FreeType                                                             */
/* ------------------------------------------------------------------ */

static FT_Library ftlib;
static pthread_mutex_t ftmu = PTHREAD_MUTEX_INITIALIZER;

static int ft_init(void)
{
	pthread_mutex_lock(&ftmu);
	if (!ftlib && FT_Init_FreeType(&ftlib)) ftlib = NULL;
	pthread_mutex_unlock(&ftmu);
	return ftlib != NULL;
}

typedef struct { FT_Face face; unsigned char *data; } Hold;
static cairo_user_data_key_t hold_key;

static void hold_free(void *v)
{
	Hold *h = v;
	pthread_mutex_lock(&ftmu);
	FT_Done_Face(h->face);
	pthread_mutex_unlock(&ftmu);
	free(h->data);
	free(h);
}

/* FT_Face → cairo 的字型；之後 FT_Face 由 cairo 的字型負責釋放 */
static cairo_font_face_t *wrap_face(FT_Face face, unsigned char *data)
{
	cairo_font_face_t *cf = cairo_ft_font_face_create_for_ft_face(face, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP);
	Hold *h = malloc(sizeof *h);
	if (!h || cairo_font_face_status(cf) || cairo_font_face_set_user_data(cf, &hold_key, h, hold_free)) {
		free(h);
		cairo_font_face_destroy(cf);
		pthread_mutex_lock(&ftmu);
		FT_Done_Face(face);
		pthread_mutex_unlock(&ftmu);
		free(data);
		return NULL;
	}
	h->face = face;
	h->data = data;
	return cf;
}

static FT_Face mem_face(unsigned char *data, size_t len)
{
	FT_Face face = NULL;
	if (!ft_init()) return NULL;
	pthread_mutex_lock(&ftmu);
	if (FT_New_Memory_Face(ftlib, data, (FT_Long)len, 0, &face)) face = NULL;
	pthread_mutex_unlock(&ftmu);
	return face;
}

/* ------------------------------------------------------------------ */
/* 替代字型                                                             */
/* ------------------------------------------------------------------ */

/* 常見的中日韓字型名稱（字型名稱常常是 Big5／GBK 編碼，先轉成 UTF-8 再比對） */
static const struct { const char *pat; const char *family; } cjk_names[] = {
	{ "MingLiU", "Noto Serif CJK TC" }, { "PMingLiU", "Noto Serif CJK TC" }, { "細明體", "Noto Serif CJK TC" }, { "新細明體", "Noto Serif CJK TC" },
	{ "DFKai", "Noto Serif CJK TC" }, { "標楷體", "Noto Serif CJK TC" }, { "BiauKai", "Noto Serif CJK TC" }, { "Kaiti", "Noto Serif CJK TC" },
	{ "JhengHei", "Noto Sans CJK TC" }, { "正黑體", "Noto Sans CJK TC" }, { "MingLiU_HKSCS", "Noto Serif CJK HK" },
	{ "SimSun", "Noto Serif CJK SC" }, { "NSimSun", "Noto Serif CJK SC" }, { "宋体", "Noto Serif CJK SC" }, { "STSong", "Noto Serif CJK SC" },
	{ "SimHei", "Noto Sans CJK SC" }, { "黑体", "Noto Sans CJK SC" }, { "YaHei", "Noto Sans CJK SC" }, { "雅黑", "Noto Sans CJK SC" },
	{ "KaiTi", "Noto Serif CJK SC" }, { "楷体", "Noto Serif CJK SC" }, { "FangSong", "Noto Serif CJK SC" }, { "仿宋", "Noto Serif CJK SC" },
	{ "Mincho", "Noto Serif CJK JP" }, { "明朝", "Noto Serif CJK JP" }, { "Gothic", "Noto Sans CJK JP" }, { "ゴシック", "Noto Sans CJK JP" },
	{ "Meiryo", "Noto Sans CJK JP" }, { "HeiseiMin", "Noto Serif CJK JP" }, { "HeiseiKakuGo", "Noto Sans CJK JP" }, { "KozMin", "Noto Serif CJK JP" },
	{ "KozGo", "Noto Sans CJK JP" }, { "Batang", "Noto Serif CJK KR" }, { "Gulim", "Noto Sans CJK KR" }, { "Dotum", "Noto Sans CJK KR" },
	{ "Malgun", "Noto Sans CJK KR" }, { "HYSMyeongJo", "Noto Serif CJK KR" }, { "HYGoThic", "Noto Sans CJK KR" },
	{ "MSung", "Noto Serif CJK TC" }, { "MHei", "Noto Sans CJK TC" }, { "STSongStd", "Noto Serif CJK SC" },
};

/* 不是 ASCII 的字型名稱：試著當 Big5、GBK 轉成 UTF-8 */
static void decode_name(const char *in, char *out, size_t n)
{
	int ascii = 1;
	for (const char *c = in; *c; c++) if ((unsigned char)*c >= 0x80) ascii = 0;
	snprintf(out, n, "%s", in);
	if (ascii) return;
	const char *cs[] = { "UTF-8", "CP950", "GBK", "CP932", "CP949" };
	for (int i = 0; i < 5; i++) {
		iconv_t cd = iconv_open("UTF-8", cs[i]);
		if (cd == (iconv_t)-1) continue;
		char *ip = (char *)in, *op = out;
		size_t il = strlen(in), ol = n - 1;
		size_t r = iconv(cd, &ip, &il, &op, &ol);
		iconv_close(cd);
		if (r != (size_t)-1 && !il) { *op = 0; return; }
	}
	snprintf(out, n, "%s", in);
}

static int has(const char *s, const char *w) { return strcasestr(s, w) != NULL; }

/* 依名稱、旗標、字集挑 fontconfig 的家族名稱與樣式 */
static void subst_family(PdfFont *f, const char *name, char *fam, size_t n)
{
	char nm[256];
	decode_name(name, nm, sizeof nm);
	for (unsigned i = 0; i < sizeof cjk_names / sizeof cjk_names[0]; i++)
		if (has(nm, cjk_names[i].pat)) { snprintf(fam, n, "%s", cjk_names[i].family); return; }
	if (f->collection[0]) {
		const char *kind = f->serif || has(nm, "Ming") || has(nm, "Song") || has(nm, "Sung") || has(nm, "Mincho") || has(nm, "明") || has(nm, "宋") ? "Serif" : "Sans";
		const char *lang = strstr(f->collection, "CNS1") ? "TC" : strstr(f->collection, "GB1") ? "SC" : strstr(f->collection, "Japan") ? "JP" : strstr(f->collection, "Korea") || strstr(f->collection, "KR") ? "KR" : "TC";
		snprintf(fam, n, "Noto %s CJK %s", kind, lang);
		return;
	}
	if (has(nm, "Symbol")) { snprintf(fam, n, "Standard Symbols PS"); return; }
	if (has(nm, "Dingbats") || has(nm, "ZapfDingbats")) { snprintf(fam, n, "D050000L"); return; }
	/* 標準字型用通用名稱，讓 fontconfig 的別名挑字寬相容的（Nimbus、Liberation…） */
	if (has(nm, "Courier") || has(nm, "Mono") || f->fixed) { snprintf(fam, n, "Courier"); return; }
	if (has(nm, "Times") || has(nm, "Roman") || has(nm, "Georgia") || has(nm, "Garamond") || has(nm, "Cambria") || has(nm, "Book") ||
	    (f->serif && !has(nm, "Arial") && !has(nm, "Helvetica") && !has(nm, "Calibri") && !has(nm, "Verdana"))) {
		snprintf(fam, n, has(nm, "Times") || has(nm, "Roman") ? "Times" : "serif");
		if (!has(nm, "Times") && !has(nm, "Roman")) { char base[128]; snprintf(base, sizeof base, "%s", nm); base[strcspn(base, ",-")] = 0; if (base[0]) snprintf(fam, n, "%s", base); }
		return;
	}
	char base[128];
	snprintf(base, sizeof base, "%s", nm);
	base[strcspn(base, ",-")] = 0;
	if (has(nm, "Helvetica") || !base[0]) snprintf(fam, n, "Helvetica");
	else snprintf(fam, n, "%s", base);
}

static void load_subst(Pdf *p, PdfFont *f)
{
	char fam[128];
	subst_family(f, f->name, fam, sizeof fam);
	char key[300];
	snprintf(key, sizeof key, "%s|%d|%d", fam, f->bold, f->italic);
	for (struct Sub *s = p->fonts->subs; s; s = s->next)
		if (!strcmp(s->key, key)) { f->face = s->face; f->cface = cairo_font_face_reference(s->cf); f->subst = 1; return; }
	FcPattern *pat = FcPatternCreate();
	FcPatternAddString(pat, FC_FAMILY, (const FcChar8 *)fam);
	/* 系統上沒有這個名稱時的退路：照旗標選通用家族 */
	if (!f->collection[0]) FcPatternAddString(pat, FC_FAMILY, (const FcChar8 *)(f->fixed ? "Courier" : f->serif ? "Times" : "Helvetica"));
	if (strstr(fam, "CJK")) {
		const char *lang = strstr(fam, " TC") ? "zh-tw" : strstr(fam, " HK") ? "zh-hk" : strstr(fam, " SC") ? "zh-cn" : strstr(fam, " JP") ? "ja" : "ko";
		FcPatternAddString(pat, FC_LANG, (const FcChar8 *)lang);
	}
	FcPatternAddInteger(pat, FC_WEIGHT, f->bold ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR);
	FcPatternAddInteger(pat, FC_SLANT, f->italic ? FC_SLANT_ITALIC : FC_SLANT_ROMAN);
	FcConfigSubstitute(NULL, pat, FcMatchPattern);
	FcDefaultSubstitute(pat);
	FcResult res;
	FcPattern *m = FcFontMatch(NULL, pat, &res);
	FcPatternDestroy(pat);
	if (!m) return;
	FcChar8 *file = NULL;
	int idx = 0, weight = 0, slant = 0;
	FcPatternGetString(m, FC_FILE, 0, &file);
	FcPatternGetInteger(m, FC_INDEX, 0, &idx);
	FcPatternGetInteger(m, FC_WEIGHT, 0, &weight);
	FcPatternGetInteger(m, FC_SLANT, 0, &slant);
	FT_Face face = NULL;
	if (file && ft_init()) {
		pthread_mutex_lock(&ftmu);
		if (FT_New_Face(ftlib, (const char *)file, idx & 0xffff, &face)) face = NULL;
		pthread_mutex_unlock(&ftmu);
	}
	FcPatternDestroy(m);
	if (!face) return;
	FT_Select_Charmap(face, FT_ENCODING_UNICODE);
	cairo_font_face_t *cf = wrap_face(face, NULL);
	if (!cf) return;
	/* 替代字型沒有粗體／斜體：用合成的 */
	unsigned syn = 0;
	if (f->bold && weight < FC_WEIGHT_DEMIBOLD) syn |= CAIRO_FT_SYNTHESIZE_BOLD;
	if (f->italic && slant == FC_SLANT_ROMAN) syn |= CAIRO_FT_SYNTHESIZE_OBLIQUE;
	if (syn) cairo_ft_font_face_set_synthesize(cf, syn);
	struct Sub *s = calloc(1, sizeof *s);
	if (s) {
		snprintf(s->key, sizeof s->key, "%s", key);
		s->face = face;
		s->cf = cf;
		s->next = p->fonts->subs;
		p->fonts->subs = s;
		f->cface = cairo_font_face_reference(cf);
	} else f->cface = cf;
	f->face = face;
	f->subst = 1;
}

/* ------------------------------------------------------------------ */
/* 字集的 CID → Unicode（poppler-data 的 cidToUnicode）                  */
/* ------------------------------------------------------------------ */

static pthread_mutex_t c2u_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { char coll[32]; unsigned *map; int n; } c2u[8];
static int nc2u;

static const unsigned *cid_unicode_table(const char *coll, int *n)
{
	*n = 0;
	if (!coll[0]) return NULL;
	pthread_mutex_lock(&c2u_mu);
	for (int i = 0; i < nc2u; i++)
		if (!strcmp(c2u[i].coll, coll)) { *n = c2u[i].n; const unsigned *m = c2u[i].map; pthread_mutex_unlock(&c2u_mu); return m; }
	char path[256];
	snprintf(path, sizeof path, "/usr/share/poppler/cidToUnicode/%s", coll);
	FILE *fp = fopen(path, "r");
	unsigned *map = NULL;
	int cnt = 0, cap = 0;
	char line[64];
	while (fp && fgets(line, sizeof line, fp)) {
		if (cnt == cap) { cap = cap ? cap * 2 : 20000; unsigned *nm = realloc(map, (size_t)cap * sizeof *nm); if (!nm) break; map = nm; }
		map[cnt++] = (unsigned)strtoul(line, NULL, 16);
	}
	if (fp) fclose(fp);
	if (nc2u < 8) { snprintf(c2u[nc2u].coll, sizeof c2u[0].coll, "%s", coll); c2u[nc2u].map = map; c2u[nc2u].n = cnt; nc2u++; }
	pthread_mutex_unlock(&c2u_mu);
	*n = cnt;
	return map;
}

/* ------------------------------------------------------------------ */
/* 載入                                                                */
/* ------------------------------------------------------------------ */

static void base_name(Pdf *p, PdfFont *f, PObj *d)
{
	const char *n = pdf_name(pdf_get(p, d, "BaseFont"));
	if (!n) n = pdf_name(pdf_get(p, pdf_get(p, d, "FontDescriptor"), "FontName"));
	if (!n) n = "";
	if (strlen(n) > 7 && n[6] == '+') n += 7;   /* ABCDEF+Arial：子集前綴 */
	snprintf(f->name, sizeof f->name, "%s", n);
}

static void read_flags(Pdf *p, PdfFont *f, PObj *desc)
{
	long long fl = pdf_int(pdf_get(p, desc, "Flags"), 0);
	f->fixed = (fl & 1) != 0;
	f->serif = (fl & 2) != 0;
	f->symbolic = (fl & 4) != 0 && !(fl & 32);
	f->italic = (fl & 64) != 0 || pdf_num(pdf_get(p, desc, "ItalicAngle"), 0) < -5;
	f->bold = (fl & (1 << 18)) != 0 || pdf_num(pdf_get(p, desc, "FontWeight"), 400) >= 600 || pdf_num(pdf_get(p, desc, "StemV"), 0) >= 140;
	const char *n = f->name;
	if (has(n, "Bold") || has(n, "Black") || has(n, "Heavy") || has(n, "Semibold") || has(n, "Demi")) f->bold = 1;
	if (has(n, "Italic") || has(n, "Oblique")) f->italic = 1;
	if (has(n, "Light")) f->bold = 0;
}

/* 內嵌的字型程式 */
static int load_embedded(Pdf *p, PdfFont *f, PObj *desc)
{
	static const char *keys[] = { "FontFile", "FontFile2", "FontFile3" };
	for (int i = 0; i < 3; i++) {
		PObj *s = pdf_get(p, desc, keys[i]);
		if (s->t != PO_STREAM) continue;
		size_t len;
		unsigned char *d = pdf_stream(p, s, &len);
		if (!d || len < 4) { free(d); continue; }
		FT_Face face = mem_face(d, len);
		if (!face) { free(d); continue; }
		f->cface = wrap_face(face, d);
		if (!f->cface) return 0;
		f->face = face;
		f->embedded = 1;
		return 1;
	}
	return 0;
}

/* FreeType 讀出來的字寬（千分之一 em） */
static double face_width(PdfFont *f, int gid)
{
	if (!f->face || gid <= 0) return 0;
	if (FT_Load_Glyph(f->face, (FT_UInt)gid, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING | FT_LOAD_IGNORE_TRANSFORM)) return 0;
	int upem = f->face->units_per_EM ? f->face->units_per_EM : 1000;
	return f->face->glyph->metrics.horiAdvance * 1000.0 / upem;   /* NO_SCALE：單位是字型單位 */
}

static FT_CharMap find_cmap(FT_Face face, int plat, int enc)
{
	for (int i = 0; i < face->num_charmaps; i++)
		if (face->charmaps[i]->platform_id == plat && face->charmaps[i]->encoding_id == enc) return face->charmaps[i];
	return NULL;
}

static int macroman_code(const char *name)
{
	for (int c = 0; c < 256; c++) if (pdf_enc_macroman[c] && !strcmp(pdf_enc_macroman[c], name)) return c;
	return -1;
}

/* TrueType：字碼 → 字形（照 PDF 規格 9.6.6.4 與實際上常見的寫法） */
static int tt_gid(PdfFont *f, int code, const char *name, int has_enc)
{
	FT_Face face = f->face;
	FT_CharMap c31 = find_cmap(face, 3, 1), c30 = find_cmap(face, 3, 0), c10 = find_cmap(face, 1, 0);
	FT_UInt g;
	if (name && (has_enc || !f->symbolic)) {
		unsigned u = pdf_glyph_unicode(name);
		if (c31 && u) { FT_Set_Charmap(face, c31); if ((g = FT_Get_Char_Index(face, u))) return (int)g; }
		if (c10) { int mc = macroman_code(name); if (mc >= 0) { FT_Set_Charmap(face, c10); if ((g = FT_Get_Char_Index(face, (FT_ULong)mc))) return (int)g; } }
		if (FT_HAS_GLYPH_NAMES(face) && (g = FT_Get_Name_Index(face, (FT_String *)name))) return (int)g;
		if (c31 && u) { FT_Set_Charmap(face, c31); if ((g = FT_Get_Char_Index(face, 0xF000 + (u & 0xff)))) return (int)g; }
	}
	if (c30) {
		FT_Set_Charmap(face, c30);
		const unsigned base[] = { 0xF000, 0xF100, 0xF200, 0 };
		for (int i = 0; i < 4; i++) if ((g = FT_Get_Char_Index(face, base[i] + (unsigned)code))) return (int)g;
	}
	if (c10) { FT_Set_Charmap(face, c10); if ((g = FT_Get_Char_Index(face, (FT_ULong)code))) return (int)g; }
	if (c31) { FT_Set_Charmap(face, c31); if ((g = FT_Get_Char_Index(face, (FT_ULong)code))) return (int)g; }
	if (!face->num_charmaps) return code;
	return 0;
}

static int t1_gid(PdfFont *f, int code, const char *name)
{
	FT_Face face = f->face;
	FT_UInt g = 0;
	if (name && FT_HAS_GLYPH_NAMES(face)) g = FT_Get_Name_Index(face, (FT_String *)name);
	if (!g && name && !strcmp(name, ".notdef")) return 0;
	if (!g) {   /* 字型自己的編碼 */
		for (int i = 0; i < face->num_charmaps && !g; i++) {
			FT_CharMap cm = face->charmaps[i];
			if (cm->encoding == FT_ENCODING_ADOBE_CUSTOM || cm->encoding == FT_ENCODING_ADOBE_STANDARD || cm->encoding == FT_ENCODING_ADOBE_EXPERT ||
			    cm->encoding == FT_ENCODING_ADOBE_LATIN_1) {
				FT_Set_Charmap(face, cm);
				g = FT_Get_Char_Index(face, (FT_ULong)code);
			}
		}
	}
	if (!g && name) {   /* 有些 CFF 包在 OpenType 裡：用 Unicode */
		unsigned u = pdf_glyph_unicode(name);
		if (u && !FT_Select_Charmap(face, FT_ENCODING_UNICODE)) g = FT_Get_Char_Index(face, u);
	}
	return (int)g;
}

static void load_simple(Pdf *p, PdfFont *f, PObj *d)
{
	const char *sub = pdf_name(pdf_get(p, d, "Subtype"));
	f->type = sub && !strcmp(sub, "TrueType") ? FTT : sub && !strcmp(sub, "Type3") ? FT3 : FT1;
	base_name(p, f, d);
	PObj *desc = pdf_get(p, d, "FontDescriptor");
	read_flags(p, f, desc);
	int std14_symbol = has(f->name, "Symbol") && !has(f->name, "Symbols"), std14_zapf = has(f->name, "ZapfDingbats") || has(f->name, "Dingbats");
	if (std14_symbol || std14_zapf) f->symbolic = 1;
	if (f->type != FT3 && !load_embedded(p, f, desc)) load_subst(p, f);
	if (f->embedded && f->type == FT1 && f->face && FT_IS_SFNT(f->face) && find_cmap(f->face, 3, 0) && !find_cmap(f->face, 3, 1)) f->type = FTT;
	if (f->embedded && f->type == FTT && f->face && !FT_IS_SFNT(f->face)) f->type = FT1;   /* 標錯的 */
	/* 編碼：基本編碼 + Differences */
	const char *names[256] = { 0 };
	PObj *enc = pdf_get(p, d, "Encoding");
	const char *encname = pdf_name(enc);
	PObj *diffs = &pdf_null;
	if (enc->t == PO_DICT) { encname = pdf_name(pdf_get(p, enc, "BaseEncoding")); diffs = pdf_get(p, enc, "Differences"); }
	int has_enc = encname != NULL || diffs->t == PO_ARRAY;
	const char *const *base = NULL;
	if (encname && !strcmp(encname, "WinAnsiEncoding")) base = pdf_enc_winansi;
	else if (encname && !strcmp(encname, "MacRomanEncoding")) base = pdf_enc_macroman;
	else if (encname && (!strcmp(encname, "StandardEncoding") || !strcmp(encname, "MacExpertEncoding"))) base = pdf_enc_standard;
	else if (std14_symbol) base = pdf_enc_symbol;
	else if (std14_zapf) base = pdf_enc_zapf;
	else if (f->type == FT1 && f->embedded) base = NULL;   /* 用字型自己的編碼 */
	else if (f->type == FTT && f->symbolic) base = NULL;
	else base = pdf_enc_standard;
	if (f->type == FTT && !base && !f->symbolic && has_enc) base = pdf_enc_standard;
	for (int c = 0; c < 256; c++) names[c] = base ? base[c] : NULL;
	/* 字型自己的編碼：拿字形名稱（之後算 Unicode、找字用） */
	if (!base && f->face && f->type == FT1 && FT_HAS_GLYPH_NAMES(f->face)) {
		for (int i = 0; i < f->face->num_charmaps; i++) {
			FT_CharMap cm = f->face->charmaps[i];
			if (cm->encoding != FT_ENCODING_ADOBE_CUSTOM && cm->encoding != FT_ENCODING_ADOBE_STANDARD) continue;
			FT_Set_Charmap(f->face, cm);
			static __thread char nb[256][64];
			for (int c = 0; c < 256; c++) {
				FT_UInt g = FT_Get_Char_Index(f->face, (FT_ULong)c);
				if (g && !FT_Get_Glyph_Name(f->face, g, nb[c], sizeof nb[c])) names[c] = nb[c];
			}
			break;
		}
	}
	int code = 0;
	for (int i = 0; i < pdf_len(diffs); i++) {
		PObj *e = pdf_at(p, diffs, i);
		if (e->t == PO_INT) code = (int)e->u.i;
		else if (e->t == PO_NAME && code >= 0 && code < 256) {
			names[code] = e->u.s.s;
			if (f->type == FT3) f->t3names[code] = e;
			code++;
		}
	}
	/* 字形 */
	for (int c = 0; c < 256; c++) {
		const char *nm = names[c];
		int g = 0;
		if (f->type == FT3) g = c;
		else if (f->subst) {
			unsigned u = std14_symbol ? pdf_symbol_uni[c] : std14_zapf ? pdf_zapf_uni[c] : nm ? pdf_glyph_unicode(nm) : 0;
			if (!u && nm && f->symbolic) u = pdf_symbol_uni[c];
			if (!u && !nm && c >= 32) u = (unsigned)c;
			if (u && f->face) g = (int)FT_Get_Char_Index(f->face, u);
		} else if (f->face) g = f->type == FTT ? tt_gid(f, c, nm, has_enc) : t1_gid(f, c, nm);
		f->gid[c] = g;
		/* Unicode（拷貝文字用；/ToUnicode 之後會蓋過） */
		unsigned u = std14_symbol ? pdf_symbol_uni[c] : std14_zapf ? pdf_zapf_uni[c] : nm ? pdf_glyph_unicode(nm) : 0;
		if (!u && !nm && !f->symbolic && c >= 32 && c != 127) u = pdf_enc_winansi[c] ? pdf_glyph_unicode(pdf_enc_winansi[c]) : 0;
		if (u) { f->uni[c][0] = u; f->nuni[c] = 1; }
	}
	/* 字寬 */
	PObj *ws = pdf_get(p, d, "Widths");
	int first = (int)pdf_int(pdf_get(p, d, "FirstChar"), 0);
	double missing = pdf_num(pdf_get(p, desc, "MissingWidth"), 0);
	for (int c = 0; c < 256; c++) {
		int k = c - first;
		if (ws->t == PO_ARRAY && k >= 0 && k < ws->u.a.n) f->width[c] = pdf_num(pdf_at(p, ws, k), missing);
		else if (ws->t == PO_ARRAY) f->width[c] = missing;
		else f->width[c] = f->type == FT3 ? 0 : face_width(f, f->gid[c]);
	}
	if (f->type == FT3) {
		if (!pdf_matrix(p, pdf_get(p, d, "FontMatrix"), f->fm)) { f->fm[0] = f->fm[3] = 0.001; }
		f->procs = pdf_get(p, d, "CharProcs");
		f->res = pdf_get(p, d, "Resources");
		for (int c = 0; c < 256; c++) f->width[c] *= f->fm[0] * 1000;
	}
	/* ToUnicode */
	PObj *tu = pdf_get(p, d, "ToUnicode");
	if (tu->t == PO_STREAM) {
		PdfCMap *cm = pdf_cmap_load(p, tu);
		if (cm) {
			for (int c = 0; c < 256; c++) {
				unsigned u[4];
				int n = pdf_cmap_unicode(cm, (unsigned)c, 1, u, 4);
				if (n > 0 && u[0]) { memcpy(f->uni[c], u, (size_t)n * sizeof *u); f->nuni[c] = (unsigned char)n; }
			}
			pdf_cmap_free(cm);
		}
	}
}

/* CID 字型的 /W：c [w1 w2 …] 或 c1 c2 w */
static int cmp_wr(const void *a, const void *b) { return ((const WRange *)a)->first - ((const WRange *)b)->first; }
static int cmp_vr(const void *a, const void *b) { return ((const VRange *)a)->first - ((const VRange *)b)->first; }

static void load_widths(Pdf *p, PdfFont *f, PObj *cf)
{
	PObj *w = pdf_get(p, cf, "W");
	int cap = 0;
	for (int i = 0; i < pdf_len(w);) {
		PObj *a = pdf_at(p, w, i), *b = pdf_at(p, w, i + 1);
		if (a->t != PO_INT) { i++; continue; }
		if (b->t == PO_ARRAY) {
			for (int k = 0; k < b->u.a.n; k++) {
				if (f->nw == cap) { cap = cap ? cap * 2 : 256; WRange *nw = realloc(f->w, (size_t)cap * sizeof *nw); if (!nw) return; f->w = nw; }
				f->w[f->nw++] = (WRange){ (int)a->u.i + k, (int)a->u.i + k, pdf_num(pdf_at(p, b, k), f->dw) };
			}
			i += 2;
		} else {
			PObj *c = pdf_at(p, w, i + 2);
			if (b->t != PO_INT || (c->t != PO_INT && c->t != PO_REAL)) { i++; continue; }
			if (f->nw == cap) { cap = cap ? cap * 2 : 256; WRange *nw = realloc(f->w, (size_t)cap * sizeof *nw); if (!nw) return; f->w = nw; }
			f->w[f->nw++] = (WRange){ (int)a->u.i, (int)b->u.i, pdf_num(c, f->dw) };
			i += 3;
		}
	}
	if (f->nw) qsort(f->w, (size_t)f->nw, sizeof *f->w, cmp_wr);
	/* 直書：/DW2、/W2 */
	PObj *dw2 = pdf_get(p, cf, "DW2");
	f->dw2[0] = pdf_num(pdf_at(p, dw2, 0), 880);
	f->dw2[1] = pdf_num(pdf_at(p, dw2, 1), -1000);
	PObj *w2 = pdf_get(p, cf, "W2");
	cap = 0;
	for (int i = 0; i < pdf_len(w2);) {
		PObj *a = pdf_at(p, w2, i), *b = pdf_at(p, w2, i + 1);
		if (a->t != PO_INT) { i++; continue; }
		if (b->t == PO_ARRAY) {
			for (int k = 0; k + 2 < b->u.a.n; k += 3) {
				if (f->nw2 == cap) { cap = cap ? cap * 2 : 64; VRange *nv = realloc(f->w2, (size_t)cap * sizeof *nv); if (!nv) return; f->w2 = nv; }
				int cid = (int)a->u.i + k / 3;
				f->w2[f->nw2++] = (VRange){ cid, cid, pdf_num(pdf_at(p, b, k), -1000), pdf_num(pdf_at(p, b, k + 1), 0), pdf_num(pdf_at(p, b, k + 2), 880) };
			}
			i += 2;
		} else {
			if (f->nw2 == cap) { cap = cap ? cap * 2 : 64; VRange *nv = realloc(f->w2, (size_t)cap * sizeof *nv); if (!nv) return; f->w2 = nv; }
			f->w2[f->nw2++] = (VRange){ (int)a->u.i, (int)pdf_int(b, 0), pdf_num(pdf_at(p, w2, i + 2), -1000), pdf_num(pdf_at(p, w2, i + 3), 0),
			                             pdf_num(pdf_at(p, w2, i + 4), 880) };
			i += 5;
		}
	}
	if (f->nw2) qsort(f->w2, (size_t)f->nw2, sizeof *f->w2, cmp_vr);
}

static void load_cid(Pdf *p, PdfFont *f, PObj *d)
{
	base_name(p, f, d);
	PObj *cf = pdf_at(p, pdf_get(p, d, "DescendantFonts"), 0);
	const char *sub = pdf_name(pdf_get(p, cf, "Subtype"));
	f->type = sub && !strcmp(sub, "CIDFontType2") ? FCID2 : FCID0;
	PObj *desc = pdf_get(p, cf, "FontDescriptor");
	read_flags(p, f, desc);
	f->symbolic = 0;
	PObj *csi = pdf_get(p, cf, "CIDSystemInfo");
	const char *reg = pdf_name(pdf_get(p, csi, "Registry")), *ord = pdf_name(pdf_get(p, csi, "Ordering"));
	char *rs = reg ? NULL : pdf_text_utf8(pdf_get(p, csi, "Registry")), *os = ord ? NULL : pdf_text_utf8(pdf_get(p, csi, "Ordering"));
	snprintf(f->collection, sizeof f->collection, "%s-%s", reg ? reg : rs, ord ? ord : os);
	free(rs);
	free(os);
	if (!strstr(f->collection, "CNS1") && !strstr(f->collection, "GB1") && !strstr(f->collection, "Japan") && !strstr(f->collection, "Korea") && !strstr(f->collection, "KR")) {
		/* Identity 字集：看 CMap 名稱或字型名稱猜 */
		const char *en = pdf_name(pdf_get(p, d, "Encoding"));
		if (en && (strstr(en, "CNS") || strstr(en, "B5") || strstr(en, "ETen") || strstr(en, "HK"))) snprintf(f->collection, sizeof f->collection, "Adobe-CNS1");
		else if (en && strstr(en, "GB")) snprintf(f->collection, sizeof f->collection, "Adobe-GB1");
		else if (en && (strstr(en, "JIS") || strstr(en, "RKSJ") || strstr(en, "90"))) snprintf(f->collection, sizeof f->collection, "Adobe-Japan1");
		else if (en && strstr(en, "KSC")) snprintf(f->collection, sizeof f->collection, "Adobe-Korea1");
		else f->collection[0] = 0;
	}
	f->enc = pdf_cmap_load(p, pdf_get(p, d, "Encoding"));
	if (!f->enc) f->enc = pdf_cmap_named("Identity-H");
	f->wmode = pdf_cmap_wmode(f->enc);
	f->unienc = pdf_cmap_is_unicode(f->enc);
	PObj *tu = pdf_get(p, d, "ToUnicode");
	if (tu->t == PO_STREAM) f->tou = pdf_cmap_load(p, tu);
	else if (tu->t == PO_NAME && strstr(tu->u.s.s, "UCS2")) f->tou = pdf_cmap_named(tu->u.s.s);
	f->dw = pdf_num(pdf_get(p, cf, "DW"), 1000);
	load_widths(p, f, cf);
	if (!load_embedded(p, f, desc)) {
		/* 沒內嵌：用替代字型，字碼 → Unicode → 字形 */
		if (!f->collection[0]) snprintf(f->collection, sizeof f->collection, "Adobe-Identity");
		load_subst(p, f);
		if (!strcmp(f->collection, "Adobe-Identity")) f->collection[0] = 0;
	}
	if (f->collection[0]) f->cid2uni = cid_unicode_table(f->collection, &f->ncid2uni);
	PObj *m = pdf_get(p, cf, "CIDToGIDMap");
	if (m->t == PO_STREAM) {
		size_t len;
		unsigned char *data = pdf_stream(p, m, &len);
		if (data) {
			f->ncid2gid = (int)(len / 2);
			f->cid2gid = malloc((size_t)(f->ncid2gid + 1) * sizeof *f->cid2gid);
			if (f->cid2gid) for (int i = 0; i < f->ncid2gid; i++) f->cid2gid[i] = (unsigned short)(data[2 * i] << 8 | data[2 * i + 1]);
			else f->ncid2gid = 0;
			free(data);
		}
	}
}

PdfFont *pdf_font_load(Pdf *p, PObj *d)
{
	d = pdf_resolve(p, d);
	if (d->t != PO_DICT) return NULL;
	if (!p->fonts) p->fonts = calloc(1, sizeof *p->fonts);
	if (!p->fonts) return NULL;
	for (PdfFont *f = p->fonts->list; f; f = f->next) if (f->dict == d) return f;
	PdfFont *f = calloc(1, sizeof *f);
	if (!f) return NULL;
	f->dict = d;
	if (pdf_is_name(pdf_get(p, d, "Subtype"), "Type0")) load_cid(p, f, d);
	else load_simple(p, f, d);
	f->next = p->fonts->list;
	p->fonts->list = f;
	return f;
}

void pdf_fonts_free(Pdf *p)
{
	if (!p->fonts) return;
	for (PdfFont *f = p->fonts->list, *nx; f; f = nx) {
		nx = f->next;
		if (f->cface) cairo_font_face_destroy(f->cface);
		pdf_cmap_free(f->enc);
		pdf_cmap_free(f->tou);
		free(f->w);
		free(f->w2);
		free(f->cid2gid);
		free(f);
	}
	for (struct Sub *s = p->fonts->subs, *nx; s; s = nx) { nx = s->next; cairo_font_face_destroy(s->cf); free(s); }
	free(p->fonts);
	p->fonts = NULL;
}

/* ------------------------------------------------------------------ */
/* 查字                                                                */
/* ------------------------------------------------------------------ */

static double cid_width(PdfFont *f, int cid)
{
	int lo = 0, hi = f->nw - 1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (f->w[mid].first > cid) hi = mid - 1;
		else if (f->w[mid].last < cid) lo = mid + 1;
		else return f->w[mid].w;
	}
	/* 範圍可能重疊：線性補找（很少） */
	for (int i = 0; i < f->nw && i < 8; i++) if (cid >= f->w[i].first && cid <= f->w[i].last) return f->w[i].w;
	return f->dw;
}

static const VRange *cid_vmetric(PdfFont *f, int cid)
{
	int lo = 0, hi = f->nw2 - 1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (f->w2[mid].first > cid) hi = mid - 1;
		else if (f->w2[mid].last < cid) lo = mid + 1;
		else return &f->w2[mid];
	}
	return NULL;
}

int pdf_font_glyph(PdfFont *f, const unsigned char *s, int n, PdfGlyph *g)
{
	memset(g, 0, sizeof *g);
	if (n <= 0) return 0;
	if (f->type != FCID0 && f->type != FCID2) {
		int c = s[0];
		g->code = (unsigned)c;
		g->cid = c;
		g->gid = f->gid[c];
		g->w = f->width[c];
		g->nuni = f->nuni[c];
		memcpy(g->uni, f->uni[c], sizeof g->uni);
		g->space = c == 32;
		return 1;
	}
	unsigned code;
	int cid, len = pdf_cmap_next(f->enc, s, n, &code, &cid);
	if (len <= 0) len = 1;
	g->code = code;
	if (cid < 0) cid = 0;
	g->cid = cid;
	g->space = len == 1 && code == 32;
	/* Unicode：ToUnicode → Unicode 的 CMap 字碼本身 → 字集表 → CMap 本身（Big5…）。
	 * 沒內嵌的字型配 Uni…-UCS2：直接用字碼（有些檔案的 CMap 跟字集寫錯，照 CID 查會變亂碼） */
	if (f->tou) g->nuni = pdf_cmap_unicode(f->tou, code, len, g->uni, 4);
	if (!g->nuni && f->unienc && len == 2 && !(code >= 0xd800 && code < 0xe000)) { g->uni[0] = code; g->nuni = 1; }
	if (!g->nuni && f->cid2uni && cid > 0 && cid < f->ncid2uni && f->cid2uni[cid]) { g->uni[0] = f->cid2uni[cid]; g->nuni = 1; }
	if (!g->nuni) g->nuni = pdf_cmap_unicode(f->enc, code, len, g->uni, 4);
	if (g->nuni == 1 && (g->uni[0] == 0 || (g->uni[0] >= 0xd800 && g->uni[0] < 0xe000))) g->nuni = 0;
	/* 字形 */
	if (f->subst) {
		unsigned u = g->nuni ? g->uni[0] : 0;
		g->gid = u && f->face ? (int)FT_Get_Char_Index(f->face, u) : 0;
	} else if (f->type == FCID2) g->gid = f->cid2gid ? (cid < f->ncid2gid ? f->cid2gid[cid] : 0) : cid;
	else g->gid = cid;
	g->w = cid_width(f, cid);
	if (f->wmode) {
		const VRange *v = cid_vmetric(f, cid);
		g->vert = 1;
		g->wy = v ? v->w : f->dw2[1];
		g->ox = v ? v->vx : g->w / 2;
		g->oy = v ? v->vy : f->dw2[0];
	}
	return len;
}

cairo_font_face_t *pdf_font_face(PdfFont *f) { return f ? f->cface : NULL; }
int pdf_font_wmode(PdfFont *f) { return f ? f->wmode : 0; }
const char *pdf_font_name(PdfFont *f) { return f ? f->name : ""; }
int pdf_font_embedded(PdfFont *f) { return f && f->embedded; }

int pdf_font_type3(PdfFont *f, PObj **procs, double fm[6], PObj **res)
{
	if (!f || f->type != FT3) return 0;
	*procs = f->procs;
	memcpy(fm, f->fm, sizeof f->fm);
	*res = f->res;
	return 1;
}

PObj *pdf_font_charproc(PdfFont *f, unsigned code)
{
	if (!f || f->type != FT3 || code > 255 || !f->t3names[code]) return NULL;
	PObj *d = pdf_dict_of(f->procs);
	if (!d) return NULL;
	return pdf_dict_raw(d, f->t3names[code]->u.s.s);
}
