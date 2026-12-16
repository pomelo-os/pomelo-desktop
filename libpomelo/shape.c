/* SPDX-License-Identifier: GPL-3.0-or-later */
/* shape.c — 文字排版（取代舊的 textfb.c 泰文後援）
 *
 * Pomelo 的介面字型固定是「Noto Sans CJK TC」，cairo 的 toy 文字 API（cairo_show_text）一次只用一個字型、不做 OpenType
 * 排版、也不管由右到左。pomelo.h 把 cairo_show_text／cairo_text_extents 轉到這裡：
 *
 *   快速路徑：字串裡沒有需要排版的文字（拉丁、希臘、西里爾、中日韓…）就直接呼叫原本的 cairo 函式，
 *             只多掃一遍位元組（每個多位元組字元解一次碼），行為與速度跟以前一樣。
 *   完整路徑：字串含阿拉伯文、希伯來文、天城文、孟加拉文、泰文等（U+0590–U+1CFF、阿拉伯表現形式、組合附加符號、
 *             雙向控制字元）時：FriBidi 算雙向層級 → 依層級與文字（script）切段 → 每段用 HarfBuzz 排版
 *             （連寫、連字、聲調疊位）→ 再依視覺順序用 cairo_show_glyphs 畫出。
 *             中日韓／拉丁等「主字型」的段落仍用目前的 cairo 字型；主字型沒有字形的字元、以及各種文字，
 *             用 fontconfig 找字型（Noto Sans Arabic／Hebrew／Devanagari／Bengali／Thai…，找不到再用 DejaVu 等，
 *             最後用 fontconfig 依字元涵蓋率挑）。排版結果放在一個小快取裡，同一個字串重畫不必重排。
 *
 * 不用 pango：只用 harfbuzz＋fribidi＋cairo。HarfBuzz 與 cairo 各自讀同一個字型檔，字形編號一致。
 *
 * 另外提供編輯器／輸入框用的索引 API（pm_text_caret_x、pm_text_index_at、pm_text_move）與方向旗標（pm_is_rtl）。 */
#define POMELO_NO_TEXT_FALLBACK
#include "pomelo.h"
#include <cairo/cairo-ft.h>
#include <fontconfig/fontconfig.h>
#include <fribidi.h>
#include <hb.h>
#include "pomelo-settings.h"

/* ---------- 由右到左的介面旗標 ---------- */

static int rtl_state = -1;

static int rtl_lang(const char *l)
{
	static const char *const rtl[] = { "ar", "he", "iw", "fa", "ur", "ps", "sd", "yi", "dv", "ug", "ckb", "ku_IQ", NULL };
	for (int i = 0; rtl[i]; i++) {
		size_t n = strlen(rtl[i]);
		if (!strncasecmp(l, rtl[i], n) && (l[n] == 0 || l[n] == '_' || l[n] == '-' || l[n] == '.' || l[n] == '@' || l[n] == ':'))
			return 1;
	}
	return 0;
}

/* 介面是不是由右到左：POMELO_FORCE_RTL=1／0 強制；否則看 LANGUAGE、LC_ALL、LC_MESSAGES、LANG 第一個非空的語言 */
int pm_is_rtl(void)
{
	if (rtl_state >= 0) return rtl_state;
	const char *f = getenv("POMELO_FORCE_RTL");
	if (f && *f) return rtl_state = (f[0] == '1');
	rtl_state = 0;
	static const char *const env[] = { "LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG" };
	for (unsigned i = 0; i < sizeof env / sizeof *env; i++) {
		const char *v = getenv(env[i]);
		if (v && *v) { rtl_state = rtl_lang(v); break; }
	}
	return rtl_state;
}

static int base_mode;   /* 0＝跟介面方向；1＝LTR；2＝RTL；3＝第一個強方向字元（編輯器內文用） */
void pm_text_set_base(int mode) { base_mode = mode; }
static void cache_clear(void);
void pm_set_rtl(int on)
{
	on = on ? 1 : 0;
	if (rtl_state != on) { rtl_state = on; cache_clear(); }
}

/* ---------- UTF-8 ---------- */

static uint32_t dec(const unsigned char *s, size_t len, size_t *i)
{
	unsigned c = s[*i];
	int n = c < 0x80 ? 1 : c >= 0xf8 ? 1 : c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
	if (n == 1) { (*i)++; return c < 0x80 ? c : 0xFFFD; }
	uint32_t cp = n == 2 ? c & 0x1f : n == 3 ? c & 0x0f : c & 0x07;
	size_t k = 1;
	for (; k < (size_t)n && *i + k < len && (s[*i + k] & 0xc0) == 0x80; k++) cp = cp << 6 | (s[*i + k] & 0x3f);
	if (k < (size_t)n) { *i += k; return 0xFFFD; }
	*i += k;
	return cp;
}

static int enc(uint32_t c, char *o)
{
	if (c < 0x80) { o[0] = c; return 1; }
	if (c < 0x800) { o[0] = 0xc0 | c >> 6; o[1] = 0x80 | (c & 0x3f); return 2; }
	if (c < 0x10000) { o[0] = 0xe0 | c >> 12; o[1] = 0x80 | ((c >> 6) & 0x3f); o[2] = 0x80 | (c & 0x3f); return 3; }
	o[0] = 0xf0 | c >> 18; o[1] = 0x80 | ((c >> 12) & 0x3f); o[2] = 0x80 | ((c >> 6) & 0x3f); o[3] = 0x80 | (c & 0x3f);
	return 4;
}

/* 這個碼位要走完整排版嗎 */
static int cp_complex(uint32_t c)
{
	if (c >= 0x100 && c < 0x300) return 1;          /* 拉丁擴充（土耳其 ı ş ğ、波蘭 ę…）：主字型可能沒有，要走字型遞補 */
	if (c < 0x300) return 0;
	if (c <= 0x36F) return 1;                       /* 組合附加符號（分解式越南文） */
	if (c >= 0x400 && c < 0x530)                    /* 西里爾：基本字母 А–я Ё ё 走快路徑；烏克蘭 і ї є ґ 等走遞補 */
		return !((c >= 0x410 && c <= 0x44F) || c == 0x401 || c == 0x451);
	if (c < 0x590) return 0;
	if (c <= 0x1CFF) return 1;                      /* 希伯來、阿拉伯、敘利亞、天城文…泰、寮、藏、緬、高棉、蒙古 */
	if (c >= 0x200C && c <= 0x200F) return 1;      /* ZWNJ ZWJ LRM RLM */
	if (c >= 0x202A && c <= 0x202E) return 1;
	if (c >= 0x2066 && c <= 0x2069) return 1;
	if (c >= 0xFB1D && c <= 0xFDFF) return 1;      /* 希伯來與阿拉伯的表現形式 */
	if (c >= 0xFE70 && c <= 0xFEFF) return 1;
	return 0;
}

/* 阿拉伯文介面是否把顯示用的 ASCII 數字 0–9 換成東阿拉伯數字 ٠–٩：預設不換；設定檔 language.arabic_digits＝1
 * 或環境變數 POMELO_ARABIC_INDIC_DIGITS＝1／0；只在介面語言是 ar 時有效。只影響畫出來的字形，字串資料與格式化結果不變。 */
static int digits_state = -1;
int pm_arabic_digits(void)
{
	if (digits_state >= 0) return digits_state;
	digits_state = 0;
	const char *e = getenv("POMELO_ARABIC_INDIC_DIGITS");
	int want = (e && *e) ? e[0] == '1' : pm_conf_int("language.arabic_digits", 0);
	if (!want) return 0;
	static const char *const env[] = { "LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG" };
	for (unsigned i = 0; i < sizeof env / sizeof *env; i++) {
		const char *v = getenv(env[i]);
		if (v && *v) { digits_state = !strncasecmp(v, "ar", 2) && (v[2] == 0 || v[2] == '_' || v[2] == '.' || v[2] == '@' || v[2] == ':'); break; }
	}
	return digits_state;
}

int pm_text_complex(const char *s)
{
	if (!s) return 0;
	if (*s && (base_mode == 2 || (base_mode == 0 && pm_is_rtl()))) return 1;   /* RTL 介面一律走完整路徑（標點才會依 BiDi 放對位置） */
	const unsigned char *p = (const unsigned char *)s;
	for (; *p; p++) {
		unsigned b = *p;
		if (b < 0xC4) continue;                       /* U+0100 以上才可能要排版 */
		if (b >= 0xE3 && b <= 0xED) {                /* U+3000–U+DFFF：中日韓與諧音字；都不必排版，整個字元跳過 */
			for (int k = 0; k < 2 && p[1]; k++) p++;
			continue;
		}
		if (b >= 0xF0) { for (int k = 0; k < 3 && p[1]; k++) p++; continue; }
		size_t i = 0, len = strlen((const char *)p);
		uint32_t c = dec(p, len < 4 ? len : 4, &i);
		if (cp_complex(c)) return 1;
		p += i - 1;
	}
	return 0;
}

/* ---------- 字型 ---------- */

typedef struct {
	char *key;
	cairo_font_face_t *face;
	hb_font_t *hf;
	double upem;
} FEnt;

static FEnt fents[96];
static int nfents;

static FEnt *fent_from_match(FcPattern *m, const char *key)
{
	for (int i = 0; i < nfents; i++) if (!strcmp(fents[i].key, key)) return fents[i].face ? &fents[i] : NULL;
	if (nfents >= (int)(sizeof fents / sizeof *fents)) return NULL;
	FEnt *e = &fents[nfents];
	e->key = strdup(key);
	if (!e->key) return NULL;
	nfents++;
	FcChar8 *file = NULL;
	int idx = 0;
	if (FcPatternGetString(m, FC_FILE, 0, &file) != FcResultMatch) return NULL;
	FcPatternGetInteger(m, FC_INDEX, 0, &idx);
	hb_blob_t *blob = hb_blob_create_from_file((const char *)file);
	if (!blob || !hb_blob_get_length(blob)) { if (blob) hb_blob_destroy(blob); return NULL; }
	hb_face_t *hf = hb_face_create(blob, idx & 0xffff);
	hb_blob_destroy(blob);
	unsigned upem = hb_face_get_upem(hf);
	if (!upem) { hb_face_destroy(hf); return NULL; }
	e->hf = hb_font_create(hf);
	hb_face_destroy(hf);
	e->upem = upem;
	FcPattern *cp = FcPatternDuplicate(m);   /* cairo 的字型面會一直用到它，不釋放 */
	e->face = cairo_ft_font_face_create_for_pattern(cp);
	if (cairo_font_face_status(e->face) != CAIRO_STATUS_SUCCESS) { cairo_font_face_destroy(e->face); e->face = NULL; }
	return e->face ? e : NULL;
}

/* 家族名稱要真的符合才算找到（FcFontMatch 找不到會給別的字型） */
static FEnt *font_family(const char *fam, int bold)
{
	char key[200];
	snprintf(key, sizeof key, "%s|%d", fam, bold);
	for (int i = 0; i < nfents; i++) if (!strcmp(fents[i].key, key)) return fents[i].face ? &fents[i] : NULL;
	if (!FcInit()) return NULL;
	FcPattern *p = FcPatternCreate();
	FcPatternAddString(p, FC_FAMILY, (const FcChar8 *)fam);
	FcPatternAddInteger(p, FC_WEIGHT, bold ? FC_WEIGHT_BOLD : FC_WEIGHT_MEDIUM);
	FcConfigSubstitute(NULL, p, FcMatchPattern);
	FcDefaultSubstitute(p);
	FcResult r;
	FcPattern *m = FcFontMatch(NULL, p, &r);
	FcPatternDestroy(p);
	if (!m) { fent_from_match(NULL, key); return NULL; }
	int ok = 0;
	FcChar8 *name;
	for (int i = 0; FcPatternGetString(m, FC_FAMILY, i, &name) == FcResultMatch; i++)
		if (!strcasecmp((const char *)name, fam)) { ok = 1; break; }
	FEnt *e = NULL;
	if (ok) e = fent_from_match(m, key);
	else if (nfents < (int)(sizeof fents / sizeof *fents)) { fents[nfents].key = strdup(key); fents[nfents].face = NULL; nfents++; }
	FcPatternDestroy(m);
	return e;
}

/* 依字元涵蓋率挑字型：cps 全部（或最多）有字形的第一個 */
static FEnt *font_cover(const uint32_t *cps, int n, int bold)
{
	if (!FcInit()) return NULL;
	FcCharSet *cs = FcCharSetCreate();
	for (int i = 0; i < n; i++) FcCharSetAddChar(cs, cps[i]);
	FcPattern *p = FcPatternCreate();
	FcPatternAddCharSet(p, FC_CHARSET, cs);
	FcPatternAddInteger(p, FC_WEIGHT, bold ? FC_WEIGHT_BOLD : FC_WEIGHT_MEDIUM);
	FcConfigSubstitute(NULL, p, FcMatchPattern);
	FcDefaultSubstitute(p);
	FcResult r;
	FcCharSet *used = NULL;
	FcFontSet *fs = FcFontSort(NULL, p, FcTrue, &used, &r);
	FEnt *best = NULL;
	if (fs) {
		int bestn = -1;
		for (int i = 0; i < fs->nfont && i < 40; i++) {
			FcCharSet *fcs = NULL;
			if (FcPatternGetCharSet(fs->fonts[i], FC_CHARSET, 0, &fcs) != FcResultMatch) continue;
			int c = (int)FcCharSetIntersectCount(cs, fcs);
			if (c > bestn) {
				FcChar8 *file = NULL; int idx = 0; char key[300];
				FcPatternGetString(fs->fonts[i], FC_FILE, 0, &file);
				FcPatternGetInteger(fs->fonts[i], FC_INDEX, 0, &idx);
				snprintf(key, sizeof key, "%s#%d|%d", file ? (const char *)file : "?", idx, bold);
				FEnt *e = fent_from_match(fs->fonts[i], key);
				if (e) { best = e; bestn = c; if (c >= (int)FcCharSetCount(cs)) break; }
			}
		}
		FcFontSetDestroy(fs);
	}
	if (used) FcCharSetDestroy(used);
	FcPatternDestroy(p);
	FcCharSetDestroy(cs);
	return best;
}

static const struct { hb_script_t sc; const char *fam[9]; } script_fonts[] = {
	{ HB_SCRIPT_ARABIC, { "Noto Sans Arabic", "Noto Naskh Arabic", "Noto Kufi Arabic", "DejaVu Sans", "Amiri", "Scheherazade New", NULL } },
	{ HB_SCRIPT_HEBREW, { "Noto Sans Hebrew", "DejaVu Sans", "Noto Serif Hebrew", "FreeSans", NULL } },
	{ HB_SCRIPT_DEVANAGARI, { "Noto Sans Devanagari", "Lohit Devanagari", "Noto Serif Devanagari", "Mukta", "Gargi", NULL } },
	{ HB_SCRIPT_BENGALI, { "Noto Sans Bengali", "Lohit Bengali", "Noto Serif Bengali", "Siyam Rupali", NULL } },
	{ HB_SCRIPT_THAI, { "Noto Sans Thai", "Noto Sans Thai UI", "Loma", "Garuda", "Waree", "Kinnari", "Noto Looped Thai", "Sarabun", NULL } },
	{ HB_SCRIPT_TAMIL, { "Noto Sans Tamil", "Lohit Tamil", NULL } },
	{ HB_SCRIPT_KHMER, { "Noto Sans Khmer", "Khmer OS", NULL } },
	{ HB_SCRIPT_LAO, { "Noto Sans Lao", NULL } },
	{ HB_SCRIPT_SYRIAC, { "Noto Sans Syriac", NULL } },
	{ HB_SCRIPT_INVALID, { NULL } },
};
static const char *const generic_fonts[] = { "Noto Sans", "DejaVu Sans", "FreeSans", "Noto Sans Symbols", "Noto Sans Symbols 2", NULL };

/* ---------- 排版結果 ---------- */

typedef struct { cairo_font_face_t *face; cairo_glyph_t *g; int ng; } Seg;

typedef struct {
	char *key;
	Seg *seg; int nseg;
	double adv;
	cairo_text_extents_t ext;
	int n;                 /* 字元數 */
	int par_rtl;           /* 段落（整串）的基本方向是由右到左 */
	double *l, *w;         /* 每個字元（邏輯順序）在視覺上的左邊界與寬度 */
	unsigned char *rtl;    /* 該字元在由右到左的層級 */
	size_t *boff;          /* 每個字元的位元組位移（n+1 個） */
} Layout;

static void layout_free(Layout *L)
{
	if (!L) return;
	for (int i = 0; i < L->nseg; i++) { free(L->seg[i].g); if (L->seg[i].face) cairo_font_face_destroy(L->seg[i].face); }
	free(L->seg); free(L->l); free(L->w); free(L->rtl); free(L->boff); free(L->key);
	free(L);
}

#define CACHE_N 48
static Layout *cache[CACHE_N];
static int cache_next;

static void cache_clear(void)
{
	for (int i = 0; i < CACHE_N; i++) { layout_free(cache[i]); cache[i] = NULL; }
}

/* 一段（run）：邏輯順序裡連續、同層級、同文字的字元 */
typedef struct {
	int lo, len, level;
	Seg seg;
	double adv;
	double *l, *w;         /* 段內每個字元（邏輯順序）相對段起點的左邊界與寬度 */
} Run;

static void run_free(Run *r)
{
	if (r->seg.g) free(r->seg.g);
	if (r->seg.face) cairo_font_face_destroy(r->seg.face);
	free(r->l); free(r->w);
}

static int is_ignorable(uint32_t c)
{
	return (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x2064) || (c >= 0x2066 && c <= 0x206F) || c == 0xFEFF || c == 0x00AD;
}

static int is_primary_script(hb_script_t s)
{
	return s == HB_SCRIPT_LATIN || s == HB_SCRIPT_GREEK || s == HB_SCRIPT_CYRILLIC || s == HB_SCRIPT_HAN || s == HB_SCRIPT_HIRAGANA ||
	       s == HB_SCRIPT_KATAKANA || s == HB_SCRIPT_HANGUL || s == HB_SCRIPT_BOPOMOFO || s == HB_SCRIPT_COMMON || s == HB_SCRIPT_INHERITED ||
	       s == HB_SCRIPT_UNKNOWN;
}

/* 主字型有沒有這個碼位的字形 */
static int primary_has(cairo_scaled_font_t *sf, uint32_t c)
{
	if (c < 0x80 || is_ignorable(c)) return 1;
	char b[8];
	int k = enc(c, b);
	b[k] = 0;
	cairo_glyph_t *g = NULL;
	int ng = 0;
	int ok = 0;
	if (cairo_scaled_font_text_to_glyphs(sf, 0, 0, b, -1, &g, &ng, NULL, NULL, NULL) == CAIRO_STATUS_SUCCESS && ng >= 1 && g[0].index) ok = 1;
	cairo_glyph_free(g);
	return ok;
}

/* 用 HarfBuzz 排一段，結果寫進 run（seg.g、adv、l、w）；回傳沒有字形的字元（glyph 0）個數 */
static int hb_run(Run *r, FEnt *f, const uint32_t *cp, hb_script_t sc, double size, hb_buffer_t *buf)
{
	hb_buffer_clear_contents(buf);
	hb_buffer_add_utf32(buf, cp + r->lo, r->len, 0, r->len);
	hb_buffer_set_direction(buf, (r->level & 1) ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
	hb_buffer_set_script(buf, sc);
	hb_buffer_set_cluster_level(buf, HB_BUFFER_CLUSTER_LEVEL_MONOTONE_GRAPHEMES);
	hb_shape(f->hf, buf, NULL, 0);
	unsigned ng;
	hb_glyph_info_t *in = hb_buffer_get_glyph_infos(buf, &ng);
	hb_glyph_position_t *ps = hb_buffer_get_glyph_positions(buf, &ng);
	double k = size / f->upem;
	cairo_glyph_t *g = calloc(ng ? ng : 1, sizeof *g);
	double *gx0 = calloc(ng + 1, sizeof *gx0);   /* 每個字形開始前的 x */
	if (!g || !gx0) { free(g); free(gx0); return 1 << 20; }
	double x = 0;
	int bad = 0;
	for (unsigned i = 0; i < ng; i++) {
		g[i].index = in[i].codepoint;
		g[i].x = x + ps[i].x_offset * k;
		g[i].y = -ps[i].y_offset * k;
		gx0[i] = x;
		x += ps[i].x_advance * k;
		if (!in[i].codepoint) bad++;
	}
	gx0[ng] = x;
	for (int i = 0; i < r->len; i++) { r->l[i] = 0; r->w[i] = 0; }
	int rtl = r->level & 1;
	for (unsigned a = 0; a < ng;) {
		unsigned b = a + 1;
		while (b < ng && in[b].cluster == in[a].cluster) b++;
		int c0 = (int)in[a].cluster, c1;
		/* 這個字簇涵蓋的字元：從 c0 到下一個字簇的開頭（LTR 是後一組，RTL 是前一組；邊界沒有的話到段尾） */
		if (!rtl) c1 = b < ng ? (int)in[b].cluster : r->len;
		else c1 = a > 0 ? (int)in[a - 1].cluster : r->len;
		if (c1 <= c0) c1 = c0 + 1;
		if (c1 > r->len) c1 = r->len;
		int kn = c1 - c0;
		double xs = gx0[a], xe = gx0[b], cw = (xe - xs) / kn;
		for (int j = 0; j < kn; j++) {
			r->w[c0 + j] = cw;
			r->l[c0 + j] = rtl ? xe - (j + 1) * cw : xs + j * cw;
		}
		a = b;
	}
	free(gx0);
	free(r->seg.g);
	r->seg.g = g;
	r->seg.ng = (int)ng;
	r->adv = x;
	if (r->seg.face) cairo_font_face_destroy(r->seg.face);
	r->seg.face = cairo_font_face_reference(f->face);
	return bad;
}

/* 主字型（cairo 目前的字型）排一段；奇數層級的主字型段只會有中性字元，反轉並鏡射 */
static void primary_run(Run *r, cairo_t *cr, const uint32_t *cp, cairo_font_face_t *orig)
{
	cairo_scaled_font_t *sf = cairo_get_scaled_font(cr);
	char *u = malloc((size_t)r->len * 4 + 1);
	int *src = malloc((size_t)r->len * sizeof *src);   /* 視覺上第 v 個字元對應段內哪個邏輯字元 */
	int *ub = malloc(((size_t)r->len + 1) * sizeof *ub);
	if (!u || !src || !ub) { free(u); free(src); free(ub); return; }
	int nv = 0;
	size_t o = 0;
	int rtl = r->level & 1;
	for (int i = 0; i < r->len; i++) {
		int li = rtl ? r->len - 1 - i : i;
		uint32_t c = cp[r->lo + li];
		if (is_ignorable(c)) continue;
		if (rtl) { FriBidiChar m; if (fribidi_get_mirror_char(c, &m)) c = m; }
		ub[nv] = (int)o;
		src[nv++] = li;
		o += (size_t)enc(c, u + o);
	}
	ub[nv] = (int)o;
	u[o] = 0;
	for (int i = 0; i < r->len; i++) { r->l[i] = 0; r->w[i] = 0; }
	cairo_glyph_t *g = NULL;
	cairo_text_cluster_t *cl = NULL;
	int ng = 0, ncl = 0;
	cairo_text_cluster_flags_t fl;
	cairo_text_extents_t te;
	if (o && cairo_scaled_font_text_to_glyphs(sf, 0, 0, u, (int)o, &g, &ng, &cl, &ncl, &fl) == CAIRO_STATUS_SUCCESS) {
		cairo_scaled_font_text_extents(sf, u, &te);
		r->adv = te.x_advance;
		/* 每個字簇的 x 範圍 */
		int gi = 0, bi = 0, vi = 0;
		for (int c = 0; c < ncl; c++) {
			int nb = cl[c].num_bytes, ngl = cl[c].num_glyphs;
			int nch = 0;
			for (int b = bi; b < bi + nb && b < (int)o; b++) if (((unsigned char)u[b] & 0xc0) != 0x80) nch++;
			double xs = gi < ng ? g[gi].x : r->adv;
			double xe = gi + ngl < ng ? g[gi + ngl].x : r->adv;
			if (nch < 1) nch = 1;
			for (int j = 0; j < nch && vi + j < nv; j++) {
				int li = src[vi + j];
				r->l[li] = xs + (xe - xs) * j / nch;
				r->w[li] = (xe - xs) / nch;
			}
			vi += nch; gi += ngl; bi += nb;
		}
		r->seg.g = g;
		r->seg.ng = ng;
		r->seg.face = cairo_font_face_reference(orig);
	} else {
		cairo_glyph_free(g);
	}
	cairo_text_cluster_free(cl);
	free(u); free(src); free(ub);
}

/* ---------- 版面 ---------- */

typedef struct { int lo, len, level; hb_script_t sc; int group; /* 0 主字型、1 其他文字、2 主字型缺字的後備 */ } Item;

static Layout *layout_build(cairo_t *cr, const char *s, const char *key)
{
	size_t blen = strlen(s);
	uint32_t *cp = malloc((blen + 1) * sizeof *cp);
	size_t *boff = malloc((blen + 2) * sizeof *boff);
	if (!cp || !boff) { free(cp); free(boff); return NULL; }
	int n = 0;
	int ad = pm_arabic_digits();
	for (size_t i = 0; i < blen;) {
		boff[n] = i;
		cp[n] = dec((const unsigned char *)s, blen, &i);
		if (ad && cp[n] >= '0' && cp[n] <= '9') cp[n] += 0x630;   /* 顯示用：٠–٩（字串本身不變） */
		n++;
	}
	boff[n] = blen;
	Layout *L = calloc(1, sizeof *L);
	if (!L) { free(cp); free(boff); return NULL; }
	L->key = strdup(key);
	L->n = n; L->boff = boff;
	L->l = calloc(n + 1, sizeof *L->l); L->w = calloc(n + 1, sizeof *L->w); L->rtl = calloc(n + 1, 1);
	if (!L->key || !L->l || !L->w || !L->rtl) { layout_free(L); free(cp); return NULL; }

	/* 雙向 */
	FriBidiCharType *ty = malloc(n * sizeof *ty + 1);
	FriBidiBracketType *bt = malloc(n * sizeof *bt + 1);
	FriBidiLevel *lv = malloc(n * sizeof *lv + 1);
	if (!ty || !bt || !lv) { free(ty); free(bt); free(lv); layout_free(L); free(cp); return NULL; }
	fribidi_get_bidi_types(cp, n, ty);
	fribidi_get_bracket_types(cp, n, ty, bt);
	FriBidiParType par = base_mode == 1 ? FRIBIDI_PAR_LTR : base_mode == 2 ? FRIBIDI_PAR_RTL : base_mode == 3 ? FRIBIDI_PAR_ON : pm_is_rtl() ? FRIBIDI_PAR_RTL : FRIBIDI_PAR_ON;
	if (fribidi_get_par_embedding_levels_ex(ty, bt, n, &par, lv) <= 0) for (int i = 0; i < n; i++) lv[i] = pm_is_rtl() ? 1 : 0;
	free(ty); free(bt);
	L->par_rtl = FRIBIDI_IS_RTL(par) ? 1 : 0;

	/* 文字（script）：Common／Inherited 跟前面的走；開頭的跟後面的；ASCII 的 Common 在偶數層級歸主字型 */
	hb_unicode_funcs_t *uf = hb_unicode_funcs_get_default();
	hb_script_t *sc = malloc((n + 1) * sizeof *sc);
	if (!sc) { free(lv); layout_free(L); free(cp); return NULL; }
	hb_script_t prev = HB_SCRIPT_COMMON;
	for (int i = 0; i < n; i++) {
		hb_script_t t = hb_unicode_script(uf, cp[i]);
		if (t == HB_SCRIPT_COMMON || t == HB_SCRIPT_INHERITED) {
			sc[i] = prev;
			if (cp[i] < 0x80 && !(lv[i] & 1)) sc[i] = HB_SCRIPT_COMMON;
		} else sc[i] = prev = t;
	}
	hb_script_t nxt = HB_SCRIPT_COMMON;
	for (int i = n - 1; i >= 0; i--) {
		hb_script_t t = hb_unicode_script(uf, cp[i]);
		if (t != HB_SCRIPT_COMMON && t != HB_SCRIPT_INHERITED) nxt = t;
		else if (sc[i] == HB_SCRIPT_COMMON && !(cp[i] < 0x80 && !(lv[i] & 1))) sc[i] = nxt;
	}

	cairo_font_face_t *orig = cairo_font_face_reference(cairo_get_font_face(cr));
	cairo_scaled_font_t *sfont = cairo_get_scaled_font(cr);
	cairo_matrix_t fm;
	cairo_get_font_matrix(cr, &fm);
	double size = hypot(fm.xx, fm.yx);
	int bold = 0;
	if (cairo_font_face_get_type(orig) == CAIRO_FONT_TYPE_TOY) bold = cairo_toy_font_face_get_weight(orig) == CAIRO_FONT_WEIGHT_BOLD;

	/* 切段 */
	Item *it = malloc((n + 1) * sizeof *it);
	int nit = 0;
	for (int i = 0; i < n; i++) {
		int grp = is_primary_script(sc[i]) ? 0 : 1;
		if (grp == 0 && !primary_has(sfont, cp[i])) grp = 2;
		if (nit && it[nit - 1].level == lv[i] && it[nit - 1].group == grp && (grp != 1 || it[nit - 1].sc == sc[i])) { it[nit - 1].len++; continue; }
		it[nit].lo = i; it[nit].len = 1; it[nit].level = lv[i]; it[nit].sc = sc[i]; it[nit].group = grp; nit++;
	}
	Run *runs = calloc(nit ? nit : 1, sizeof *runs);
	hb_buffer_t *buf = hb_buffer_create();
	for (int k = 0; k < nit; k++) {
		Run *r = &runs[k];
		r->lo = it[k].lo; r->len = it[k].len; r->level = it[k].level;
		r->l = calloc(r->len, sizeof *r->l); r->w = calloc(r->len, sizeof *r->w);
		if (!r->l || !r->w) continue;
		if (it[k].group == 0) {
			/* 含組合附加符號（分解式越南文 a + U+0300…）的主字型段：cairo 的 toy API 不會疊位，改用 HarfBuzz 排同一個字型 */
			int comb = 0;
			for (int q = 0; q < r->len; q++) if (cp[r->lo + q] >= 0x300 && cp[r->lo + q] <= 0x36F) { comb = 1; break; }
			if (comb && cairo_font_face_get_type(orig) == CAIRO_FONT_TYPE_TOY) {
				FEnt *pf = font_family(cairo_toy_font_face_get_family(orig), bold);
				if (pf && hb_run(r, pf, cp, HB_SCRIPT_LATIN, size, buf) < r->len) continue;
			}
			primary_run(r, cr, cp, orig);
			continue;
		}
		/* 其他文字或缺字：依序試候選字型，挑第一個沒有缺字的，沒有就挑缺字最少的 */
		hb_script_t hs = it[k].sc;
		if (it[k].group == 2 || hs == HB_SCRIPT_COMMON) hs = HB_SCRIPT_LATIN;
		Run best;
		memset(&best, 0, sizeof best);
		best.lo = r->lo; best.len = r->len; best.level = r->level;
		int bestbad = 1 << 30;
		const char *const *fams = generic_fonts;
		for (int q = 0; script_fonts[q].sc != HB_SCRIPT_INVALID; q++) if (script_fonts[q].sc == it[k].sc && it[k].group == 1) { fams = script_fonts[q].fam; break; }
		int tried = 0;
		for (int pass = 0; pass < 3 && bestbad; pass++) {
			const char *const *lst = pass == 0 ? fams : pass == 1 ? generic_fonts : NULL;
			if (pass < 2) {
				for (int q = 0; lst[q] && bestbad; q++) {
					FEnt *f = font_family(lst[q], bold);
					if (!f) continue;
					tried++;
					Run t = *r;
					t.seg.g = NULL; t.seg.face = NULL;
					t.l = calloc(t.len, sizeof *t.l); t.w = calloc(t.len, sizeof *t.w);
					if (!t.l || !t.w) { free(t.l); free(t.w); continue; }
					int bad = hb_run(&t, f, cp, hs, size, buf);
					if (bad < bestbad) { run_free(&best); best = t; bestbad = bad; } else run_free(&t);
				}
			} else {
				FEnt *f = font_cover(cp + r->lo, r->len, bold);
				if (f) {
					Run t = *r;
					t.seg.g = NULL; t.seg.face = NULL;
					t.l = calloc(t.len, sizeof *t.l); t.w = calloc(t.len, sizeof *t.w);
					if (t.l && t.w) {
						int bad = hb_run(&t, f, cp, hs, size, buf);
						if (bad < bestbad) { run_free(&best); best = t; bestbad = bad; } else run_free(&t);
					} else { free(t.l); free(t.w); }
				}
			}
		}
		if (bestbad < (1 << 30)) { free(r->l); free(r->w); *r = best; }
		else run_free(&best);
	}
	hb_buffer_destroy(buf);

	/* 依視覺順序排段（UAX #9 L2：由最高層級往下，每個連續的 >= 該層級的段反轉） */
	int *ord = malloc((nit + 1) * sizeof *ord);
	int maxl = 0, minodd = 255;
	for (int k = 0; k < nit; k++) { ord[k] = k; if (runs[k].level > maxl) maxl = runs[k].level; if ((runs[k].level & 1) && runs[k].level < minodd) minodd = runs[k].level; }
	for (int l = maxl; l >= minodd && l >= 1; l--) {
		for (int k = 0; k < nit;) {
			if (runs[ord[k]].level < l) { k++; continue; }
			int e = k;
			while (e < nit && runs[ord[e]].level >= l) e++;
			for (int a = k, b = e - 1; a < b; a++, b--) { int t = ord[a]; ord[a] = ord[b]; ord[b] = t; }
			k = e;
		}
	}
	/* 組合 */
	L->seg = calloc(nit ? nit : 1, sizeof *L->seg);
	double x = 0;
	for (int v = 0; v < nit; v++) {
		Run *r = &runs[ord[v]];
		if (r->seg.g) {
			for (int i = 0; i < r->seg.ng; i++) r->seg.g[i].x += x;
			L->seg[L->nseg++] = r->seg;
			r->seg.g = NULL; r->seg.face = NULL;
		}
		for (int i = 0; i < r->len; i++) {
			L->l[r->lo + i] = x + (r->l ? r->l[i] : 0);
			L->w[r->lo + i] = r->w ? r->w[i] : 0;
			L->rtl[r->lo + i] = r->level & 1;
		}
		x += r->adv;
	}
	L->adv = x;
	for (int k = 0; k < nit; k++) run_free(&runs[k]);
	free(runs); free(ord); free(it); free(sc); free(lv); free(cp);

	/* 墨跡範圍 */
	double l = 1e30, t = 1e30, rr = -1e30, b = -1e30;
	for (int i = 0; i < L->nseg; i++) {
		cairo_text_extents_t e;
		cairo_set_font_face(cr, L->seg[i].face);
		cairo_glyph_extents(cr, L->seg[i].g, L->seg[i].ng, &e);
		if (!e.width && !e.height) continue;
		if (e.x_bearing < l) l = e.x_bearing;
		if (e.y_bearing < t) t = e.y_bearing;
		if (e.x_bearing + e.width > rr) rr = e.x_bearing + e.width;
		if (e.y_bearing + e.height > b) b = e.y_bearing + e.height;
	}
	cairo_set_font_face(cr, orig);
	cairo_font_face_destroy(orig);
	if (l > 1e29) { l = 0; t = 0; rr = 0; b = 0; }
	L->ext.x_bearing = l; L->ext.y_bearing = t; L->ext.width = rr - l; L->ext.height = b - t;
	L->ext.x_advance = L->adv; L->ext.y_advance = 0;
	return L;
}

/* 快取鍵：字型（toy 的家族、粗細、斜體；其他用指標）、字級、方向旗標、字串 */
static char *make_key(cairo_t *cr, const char *s)
{
	cairo_font_face_t *f = cairo_get_font_face(cr);
	cairo_matrix_t m;
	cairo_get_font_matrix(cr, &m);
	char head[256];
	if (cairo_font_face_get_type(f) == CAIRO_FONT_TYPE_TOY)
		snprintf(head, sizeof head, "%s|%d|%d", cairo_toy_font_face_get_family(f), cairo_toy_font_face_get_slant(f), cairo_toy_font_face_get_weight(f));
	else
		snprintf(head, sizeof head, "%p", (void *)f);
	size_t need = strlen(head) + strlen(s) + 80;
	char *k = malloc(need);
	if (!k) return NULL;
	snprintf(k, need, "%s|%.3f|%.3f|%d%d%d|%s", head, m.xx, m.yy, pm_is_rtl(), pm_arabic_digits(), base_mode, s);
	return k;
}

static Layout *layout_get(cairo_t *cr, const char *s)
{
	char *key = make_key(cr, s);
	if (!key) return NULL;
	for (int i = 0; i < CACHE_N; i++) if (cache[i] && !strcmp(cache[i]->key, key)) { free(key); return cache[i]; }
	Layout *L = layout_build(cr, s, key);
	free(key);
	if (!L) return NULL;
	layout_free(cache[cache_next]);
	cache[cache_next] = L;
	cache_next = (cache_next + 1) % CACHE_N;
	return L;
}

/* ---------- 公開函式 ---------- */

/* 座標系左右翻轉（RTL 介面把整個畫面鏡射時）？ */
int pm_ctm_mirrored(cairo_t *cr)
{
	cairo_matrix_t m;
	cairo_get_matrix(cr, &m);
	return m.xx < 0 && m.yy > 0 && fabs(m.xy) < 1e-9 && fabs(m.yx) < 1e-9;
}

/* 鏡射環境的文字：版面（位置、靠左靠右）跟著鏡射，但字不能翻轉。字的範圍在使用者座標是 [x, x+w]，
 * 鏡射後在螢幕上是 [W-x-w, W-x]：把座標系在 x+w 處再翻回來畫，字就從那裡往螢幕右邊寫。 */
static void show_mirrored(cairo_t *cr, const char *s)
{
	cairo_text_extents_t e;
	pm_text_extents(cr, s, &e);
	double x, y;
	cairo_get_current_point(cr, &x, &y);
	/* 方向性的符號跟著鏡射：› ‹、» «、→ ←（寬度一樣，量測不受影響） */
	char *sw = NULL;
	if (strstr(s, "\xe2\x80\xba") || strstr(s, "\xe2\x80\xb9") || strstr(s, "\xc2\xbb") || strstr(s, "\xc2\xab") || strstr(s, "\xe2\x86\x92") || strstr(s, "\xe2\x86\x90")) {
		sw = strdup(s);
		for (char *p = sw; sw && *p; p++) {
			unsigned char *u = (unsigned char *)p;
			if (u[0] == 0xe2 && u[1] == 0x80 && (u[2] == 0xba || u[2] == 0xb9)) { u[2] ^= 3; p += 2; }
			else if (u[0] == 0xe2 && u[1] == 0x86 && (u[2] == 0x92 || u[2] == 0x90)) { u[2] ^= 2; p += 2; }
			else if (u[0] == 0xc2 && (u[1] == 0xbb || u[1] == 0xab)) { u[1] ^= 0x10; p += 1; }
		}
	}
	cairo_save(cr);
	cairo_translate(cr, x + e.x_advance, y);
	cairo_scale(cr, -1, 1);
	cairo_move_to(cr, 0, 0);
	pm_show_text(cr, sw ? sw : s);
	free(sw);
	cairo_restore(cr);
	cairo_move_to(cr, x + e.x_advance, y);
}

/* 鏡射環境下要把一塊區域（x 起、寬 w）的圖片畫成不翻轉：回傳 1 時呼叫者要先 cairo_save、之後 cairo_restore，
 * 並把圖畫在 x＝0（座標系已搬到 x+w 並翻回來） */
int pm_unmirror_begin(cairo_t *cr, double x, double w)
{
	if (!pm_ctm_mirrored(cr)) return 0;
	cairo_translate(cr, x + w, 0);
	cairo_scale(cr, -1, 1);
	return 1;
}

/* RTL 介面裡這個圖示要不要左右翻（方向性的：返回、前進、復原、重做、縮排…；時鐘、Logo、播放符號不翻） */
int pm_icon_mirrors(const char *name)
{
	if (!name) return 0;
	static const char *const k[] = { "go-previous", "go-next", "go-first", "go-last", "pan-start", "pan-end", "-previous", "-next", "go-back", "go-forward",
	                                 "undo", "redo", "format-indent", "mail-reply", "mail-forward", "arrow-left", "arrow-right", "go-jump", NULL };
	for (int i = 0; k[i]; i++) if (strstr(name, k[i])) { if (!strncmp(name, "media-", 6)) return 0; return 1; }
	return 0;
}

void pm_show_text(cairo_t *cr, const char *s)
{
	if (s && pm_ctm_mirrored(cr)) { show_mirrored(cr, s); return; }
	if (!s || !pm_text_complex(s)) { cairo_show_text(cr, s); return; }
	Layout *L = layout_get(cr, s);
	if (!L) { cairo_show_text(cr, s); return; }
	double cx, cy;
	cairo_get_current_point(cr, &cx, &cy);
	cairo_font_face_t *orig = cairo_font_face_reference(cairo_get_font_face(cr));
	for (int i = 0; i < L->nseg; i++) {
		int ng = L->seg[i].ng;
		cairo_glyph_t sm[128];
		cairo_glyph_t *g = ng <= 128 ? sm : malloc((size_t)ng * sizeof *g);
		if (!g) continue;
		for (int j = 0; j < ng; j++) { g[j] = L->seg[i].g[j]; g[j].x += cx; g[j].y += cy; }
		cairo_set_font_face(cr, L->seg[i].face);
		cairo_show_glyphs(cr, g, ng);
		if (g != sm) free(g);
	}
	cairo_set_font_face(cr, orig);
	cairo_font_face_destroy(orig);
	cairo_move_to(cr, cx + L->adv, cy);
}

void pm_text_extents(cairo_t *cr, const char *s, cairo_text_extents_t *e)
{
	if (!s || !pm_text_complex(s)) { cairo_text_extents(cr, s, e); return; }
	Layout *L = layout_get(cr, s);
	if (!L) { cairo_text_extents(cr, s, e); return; }
	*e = L->ext;
}

static int char_of_byte(const Layout *L, size_t idx)
{
	int lo = 0, hi = L->n;
	while (lo < hi) { int m = (lo + hi) / 2; if (L->boff[m] < idx) lo = m + 1; else hi = m; }
	return lo;
}

/* 字元邊界 idx（位元組位移）的 x 座標（相對文字起點）。複雜文字用排版結果：連字裡的邊界平均分配、
 * 由右到左的字元邊界在字的右側。簡單文字用前綴的寬度。 */
double pm_text_caret_x(cairo_t *cr, const char *s, size_t idx)
{
	size_t len = strlen(s);
	if (idx > len) idx = len;
	if (!pm_text_complex(s)) {
		char *b = strndup(s, idx);
		cairo_text_extents_t e;
		if (!b) return 0;
		cairo_text_extents(cr, b, &e);
		free(b);
		return e.x_advance;
	}
	Layout *L = layout_get(cr, s);
	if (!L || !L->n) return 0;
	/* 字串開頭、結尾取「段落」的起點與終點（RTL 段落的開頭在右邊）；中間取該字元前緣 */
	int i = char_of_byte(L, idx);
	if (i == 0) return L->par_rtl ? L->adv : 0;
	if (i >= L->n) return L->par_rtl ? 0 : L->adv;
	return L->rtl[i] ? L->l[i] + L->w[i] : L->l[i];
}

/* 位置 x（相對文字起點）最接近哪個字元邊界（位元組位移）；在字的左半邊就選左邊的邊界 */
size_t pm_text_index_at(cairo_t *cr, const char *s, double x)
{
	size_t len = strlen(s);
	if (!len) return 0;
	if (!pm_text_complex(s)) {
		size_t i = 0;
		double prevw = 0;
		while (i < len) {
			size_t st = i;
			dec((const unsigned char *)s, len, &i);
			char *b = strndup(s, i);
			cairo_text_extents_t e;
			if (!b) return st;
			cairo_text_extents(cr, b, &e);
			free(b);
			if (x < (prevw + e.x_advance) / 2) return st;
			prevw = e.x_advance;
		}
		return len;
	}
	Layout *L = layout_get(cr, s);
	if (!L || !L->n) return 0;
	int best = -1;
	double bestd = 1e30;
	for (int i = 0; i < L->n; i++) {
		if (L->w[i] <= 0) continue;
		double d = x < L->l[i] ? L->l[i] - x : x > L->l[i] + L->w[i] ? x - L->l[i] - L->w[i] : 0;
		if (d < bestd) { bestd = d; best = i; }
	}
	if (best < 0) return 0;
	int left = x < L->l[best] + L->w[best] / 2;
	/* 左半邊：LTR 取字前、RTL 取字後；右半邊相反 */
	int b = (left != (int)L->rtl[best]) ? best : best + 1;
	return L->boff[b];
}

/* 游標在視覺上往左（dir<0）或往右（dir>0）移一格，回傳新的位元組位移；到頭回傳原值 */
size_t pm_text_move(cairo_t *cr, const char *s, size_t idx, int dir)
{
	size_t len = strlen(s);
	if (!pm_text_complex(s)) {
		if (dir < 0) { if (idx == 0) return 0; do idx--; while (idx > 0 && ((unsigned char)s[idx] & 0xc0) == 0x80); return idx; }
		if (idx >= len) return len;
		dec((const unsigned char *)s, len, &idx);
		return idx;
	}
	Layout *L = layout_get(cr, s);
	if (!L) return idx;
	double cur = pm_text_caret_x(cr, s, idx);
	size_t best = idx;
	double bestd = 1e30;
	for (int i = 0; i <= L->n; i++) {
		double x = pm_text_caret_x(cr, s, L->boff[i]);
		double d = dir > 0 ? x - cur : cur - x;
		if (d > 0.01 && d < bestd) { bestd = d; best = L->boff[i]; }
	}
	return best;
}

/* 這個字元（byte 位移）是不是由右到左的層級（編輯器決定游標形狀、Home／End 方向用） */
int pm_text_is_rtl_at(cairo_t *cr, const char *s, size_t idx)
{
	if (!pm_text_complex(s)) return 0;
	Layout *L = layout_get(cr, s);
	if (!L || !L->n) return 0;
	int i = char_of_byte(L, idx);
	if (i >= L->n) i = L->n - 1;
	return L->rtl[i];
}

/* 測試用：快取筆數、字型筆數 */
void pm_text_stats(int *layouts, int *fonts)
{
	int c = 0;
	for (int i = 0; i < CACHE_N; i++) if (cache[i]) c++;
	if (layouts) *layouts = c;
	if (fonts) *fonts = nfents;
}

/* 測試用：複雜文字排版後的字形編號（視覺順序），回傳筆數；簡單文字回傳 -1 */
int pm_text_glyph_ids(cairo_t *cr, const char *s, unsigned long *out, int max)
{
	if (!s || !pm_text_complex(s)) return -1;
	Layout *L = layout_get(cr, s);
	if (!L) return -1;
	int n = 0;
	for (int i = 0; i < L->nseg; i++)
		for (int j = 0; j < L->seg[i].ng; j++) { if (n < max) out[n] = L->seg[i].g[j].index; n++; }
	return n;
}

/* ---------- 自己手畫版面的程式用的鏡射輔助 ---------- */

/* RTL 介面：把目前座標系左右翻轉（寬 w 的視窗；畫面 x 與使用者座標 w - x 互換）。回傳 1＝有翻。
 * 字由 pm_show_text 翻回來、圖片由 pm_set_source_surface 翻回來；程式的滑鼠 x 要用 pm_rtl_x 換成使用者座標。 */
int pm_rtl_begin(cairo_t *cr, double w)
{
	if (!pm_is_rtl()) return 0;
	cairo_translate(cr, w, 0);
	cairo_scale(cr, -1, 1);
	return 1;
}

/* 事件的 x（視窗座標）換成鏡射後的使用者座標；非 RTL 原樣回傳 */
double pm_rtl_x(double w, double x) { return pm_is_rtl() ? w - x : x; }

/* cairo_set_source_surface 的取代：座標系被鏡射時，圖片（點陣圖）畫成不翻轉；其他情況跟原函式一樣 */
void pm_set_source_surface(cairo_t *cr, cairo_surface_t *s, double x, double y)
{
	cairo_set_source_surface(cr, s, x, y);
	if (!s || cairo_surface_get_type(s) != CAIRO_SURFACE_TYPE_IMAGE || !pm_ctm_mirrored(cr)) return;
	cairo_pattern_t *p = cairo_get_source(cr);
	cairo_matrix_t m;
	cairo_matrix_init(&m, -1, 0, 0, 1, x + cairo_image_surface_get_width(s), -y);
	cairo_pattern_set_matrix(p, &m);
}

/* ---------- 編輯器用 ---------- */

static int cp_rtl_strong(uint32_t c)
{
	return (c >= 0x590 && c <= 0x8FF) || (c >= 0xFB1D && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF) || c == 0x200F || c == 0x202B || c == 0x202E || (c >= 0x10800 && c <= 0x10FFF) || (c >= 0x1E800 && c <= 0x1EFFF);
}

/* s 的前 n 個位元組裡有沒有由右到左的強方向字元（要走雙向的路徑嗎） */
int pm_text_has_rtl(const char *s, size_t n)
{
	const unsigned char *p = (const unsigned char *)s;
	for (size_t i = 0; i < n;) {
		if (p[i] < 0xD6) { i++; continue; }
		if (cp_rtl_strong(dec(p, n, &i))) return 1;
	}
	return 0;
}

/* 段落（s 的前 n 個位元組）的基本方向：第一個強方向字元是由右到左就回傳 1 */
int pm_text_para_rtl(const char *s, size_t n)
{
	const unsigned char *p = (const unsigned char *)s;
	for (size_t i = 0; i < n;) {
		uint32_t c = dec(p, n, &i);
		FriBidiCharType ty = fribidi_get_bidi_type(c);
		if (FRIBIDI_IS_STRONG(ty)) return FRIBIDI_IS_RTL(ty) ? 1 : 0;
	}
	return 0;
}

/* 位元組位移 idx 的字元在畫面上的範圍 [*l, *r]（相對文字起點）；idx 不在字元上回傳 0 */
int pm_text_char_box(cairo_t *cr, const char *s, size_t idx, double *l, double *r)
{
	size_t len = strlen(s);
	if (idx >= len) return 0;
	if (!pm_text_complex(s)) {
		size_t nx = idx;
		dec((const unsigned char *)s, len, &nx);
		*l = pm_text_caret_x(cr, s, idx);
		*r = pm_text_caret_x(cr, s, nx);
		return 1;
	}
	Layout *L = layout_get(cr, s);
	if (!L) return 0;
	int i = char_of_byte(L, idx);
	if (i >= L->n || L->boff[i] != idx) return 0;
	*l = L->l[i];
	*r = L->l[i] + L->w[i];
	return 1;
}
