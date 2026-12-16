/* SPDX-License-Identifier: GPL-3.0-or-later */
/* xlsx.c — 見 xlsx.h */
#define _GNU_SOURCE
#include "xlsx.h"
#include "zip.h"
#include "xml.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static unsigned parse_hex_color(const char *s, unsigned def)
{
	if (!s) return def;
	if (strlen(s) == 8) s += 2;   /* ARGB：跳過前面的透明度兩碼 */
	unsigned v = 0;
	if (sscanf(s, "%6x", &v) != 1) return def;
	return v;
}

static void hex_color(char *out, size_t n, unsigned c) { snprintf(out, n, "FF%06X", c & 0xffffff); }   /* 存成 ARGB，透明度固定不透明 */

/* "A23" -> row=22,col=0 */
static int parse_a1(const char *s, int *row, int *col)
{
	int i = 0;
	while (isupper((unsigned char)s[i])) i++;
	if (!i || !isdigit((unsigned char)s[i])) return 0;
	char letters[16];
	snprintf(letters, sizeof letters, "%.*s", i, s);
	*col = letters_to_col(letters, NULL);
	*row = atoi(s + i) - 1;
	return *row >= 0 && *col >= 0;
}

/* ------------------------------------------------------------------ */
/* 共用字串表                                                            */
/* ------------------------------------------------------------------ */

typedef struct { char **s; int n; } StrTable;

static StrTable shared_strings_parse(const unsigned char *data, size_t len)
{
	StrTable t = { 0 };
	if (!data) return t;
	XmlNode *root = xml_parse((const char *)data, len);
	if (!root) return t;
	for (XmlNode *si = xml_child(root, "si"); si; si = xml_next(si, "si")) {
		char *text = xml_text(si);
		t.s = realloc(t.s, (size_t)(t.n + 1) * sizeof(char *));
		t.s[t.n++] = text;
	}
	xml_free(root);
	return t;
}

static void shared_strings_free(StrTable *t) { for (int i = 0; i < t->n; i++) free(t->s[i]); free(t->s); }

/* ------------------------------------------------------------------ */
/* 樣式表                                                               */
/* ------------------------------------------------------------------ */

typedef struct { int bold, italic, underline; double size; unsigned color; char name[64]; } XFont;
typedef struct { unsigned bg; int has_bg; } XFill;
typedef struct { int fontid, fillid; HAlign align; NumFmt numfmt; } XXf;
typedef struct { XFont *font; int nfont; XFill *fill; int nfill; XXf *xf; int nxf; } StyleTable;

static StyleTable styles_parse(const unsigned char *data, size_t len)
{
	StyleTable st = { 0 };
	if (!data) return st;
	XmlNode *root = xml_parse((const char *)data, len);
	if (!root) return st;
	XmlNode *fonts = xml_child(root, "fonts");
	if (fonts) for (XmlNode *f = xml_child(fonts, "font"); f; f = xml_next(f, "font")) {
		st.font = realloc(st.font, (size_t)(st.nfont + 1) * sizeof(XFont));
		XFont *xf = &st.font[st.nfont++];
		memset(xf, 0, sizeof *xf);
		xf->color = SCOLOR_AUTO;
		if (xml_child(f, "b")) xf->bold = 1;
		if (xml_child(f, "i")) xf->italic = 1;
		if (xml_child(f, "u")) xf->underline = 1;
		XmlNode *sz = xml_child(f, "sz");
		if (sz && xml_attr(sz, "val")) xf->size = atof(xml_attr(sz, "val"));
		XmlNode *color = xml_child(f, "color");
		if (color) { const char *rgb = xml_attr(color, "rgb"); if (rgb) xf->color = parse_hex_color(rgb, SCOLOR_AUTO); }
		XmlNode *name = xml_child(f, "name");
		if (name && xml_attr(name, "val")) snprintf(xf->name, sizeof xf->name, "%s", xml_attr(name, "val"));
	}
	XmlNode *fills = xml_child(root, "fills");
	if (fills) for (XmlNode *f = xml_child(fills, "fill"); f; f = xml_next(f, "fill")) {
		st.fill = realloc(st.fill, (size_t)(st.nfill + 1) * sizeof(XFill));
		XFill *xfill = &st.fill[st.nfill++];
		memset(xfill, 0, sizeof *xfill);
		XmlNode *pat = xml_child(f, "patternFill");
		const char *ptype = pat ? xml_attr(pat, "patternType") : NULL;
		if (pat && ptype && strcmp(ptype, "none")) {
			XmlNode *fg = xml_child(pat, "fgColor");
			const char *rgb = fg ? xml_attr(fg, "rgb") : NULL;
			if (rgb) { xfill->bg = parse_hex_color(rgb, SCOLOR_NONE); xfill->has_bg = 1; }
		}
	}
	XmlNode *xfs = xml_child(root, "cellXfs");
	if (xfs) for (XmlNode *x = xml_child(xfs, "xf"); x; x = xml_next(x, "xf")) {
		st.xf = realloc(st.xf, (size_t)(st.nxf + 1) * sizeof(XXf));
		XXf *xx = &st.xf[st.nxf++];
		xx->fontid = xml_attr(x, "fontId") ? atoi(xml_attr(x, "fontId")) : 0;
		xx->fillid = xml_attr(x, "fillId") ? atoi(xml_attr(x, "fillId")) : 0;
		xx->align = HALIGN_DEFAULT;
		xx->numfmt = NUMFMT_GENERAL;
		const char *numfmt = xml_attr(x, "numFmtId");
		if (numfmt && (!strcmp(numfmt, "9") || !strcmp(numfmt, "10"))) xx->numfmt = NUMFMT_PERCENT;
		XmlNode *align = xml_child(x, "alignment");
		if (align) {
			const char *h = xml_attr(align, "horizontal");
			if (h) { if (!strcmp(h, "left")) xx->align = HALIGN_LEFT; else if (!strcmp(h, "center")) xx->align = HALIGN_CENTER; else if (!strcmp(h, "right")) xx->align = HALIGN_RIGHT; }
		}
	}
	xml_free(root);
	return st;
}

static void styles_free(StyleTable *t) { free(t->font); free(t->fill); free(t->xf); }

static void apply_xf(CellStyle *cs, const StyleTable *st, int xfidx)
{
	if (xfidx < 0 || xfidx >= st->nxf) return;
	const XXf *xx = &st->xf[xfidx];
	cs->align = xx->align;
	cs->numfmt = xx->numfmt;
	if (xx->fontid >= 0 && xx->fontid < st->nfont) {
		const XFont *f = &st->font[xx->fontid];
		cs->bold = f->bold; cs->italic = f->italic; cs->underline = f->underline;
		cs->color = f->color;
		if (f->size > 0) cs->size = f->size;
		if (f->name[0]) snprintf(cs->font, sizeof cs->font, "%s", f->name);
	}
	if (xx->fillid >= 0 && xx->fillid < st->nfill && st->fill[xx->fillid].has_bg) cs->bg = st->fill[xx->fillid].bg;
}

/* ------------------------------------------------------------------ */
/* 讀取                                                                 */
/* ------------------------------------------------------------------ */

static void parse_sheet_xml(Sheet *sheet, const unsigned char *data, size_t len, const StrTable *sst, const StyleTable *st)
{
	XmlNode *root = xml_parse((const char *)data, len);
	if (!root) return;
	XmlNode *sheetdata = xml_child(root, "sheetData");
	if (!sheetdata) { xml_free(root); return; }
	for (XmlNode *row = xml_child(sheetdata, "row"); row; row = xml_next(row, "row")) {
		for (XmlNode *c = xml_child(row, "c"); c; c = xml_next(c, "c")) {
			const char *ref = xml_attr(c, "r");
			int r, col;
			if (!ref || !parse_a1(ref, &r, &col)) continue;
			Cell *cell = sheet_cell_grow(sheet, r, col);
			const char *xfs = xml_attr(c, "s");
			if (xfs) apply_xf(&cell->style, st, atoi(xfs));
			XmlNode *fnode = xml_child(c, "f");
			XmlNode *vnode = xml_child(c, "v");
			const char *type = xml_attr(c, "t");
			char *vtext = vnode ? xml_text(vnode) : NULL;
			if (fnode) {
				char *ftext = xml_text(fnode);
				cell->formula = ftext;   /* 擁有權轉移 */
				if (type && !strcmp(type, "str")) { cell->type = CELL_TEXT; cell->text = vtext ? vtext : strdup(""); vtext = NULL; }
				else if (type && !strcmp(type, "b")) { cell->type = CELL_BOOL; cell->num = vtext && !strcmp(vtext, "1") ? 1 : 0; }
				else if (type && !strcmp(type, "e")) { cell->type = CELL_ERROR; cell->text = vtext ? vtext : strdup("#ERROR!"); vtext = NULL; }
				else { cell->type = CELL_NUMBER; cell->num = vtext ? atof(vtext) : 0; }
			} else if (type && !strcmp(type, "s")) {
				int idx = vtext ? atoi(vtext) : -1;
				cell->type = CELL_TEXT;
				cell->text = (idx >= 0 && idx < sst->n && sst->s[idx]) ? strdup(sst->s[idx]) : strdup("");
			} else if (type && !strcmp(type, "str")) {
				cell->type = CELL_TEXT; cell->text = vtext ? vtext : strdup(""); vtext = NULL;
			} else if (type && !strcmp(type, "b")) {
				cell->type = CELL_BOOL; cell->num = vtext && !strcmp(vtext, "1") ? 1 : 0;
			} else if (type && !strcmp(type, "e")) {
				cell->type = CELL_ERROR; cell->text = vtext ? vtext : strdup("#ERROR!"); vtext = NULL;
			} else if (vtext) {
				cell->type = CELL_NUMBER; cell->num = atof(vtext);
			}
			free(vtext);
		}
	}
	xml_free(root);
}

Workbook *xlsx_read(const char *path)
{
	Zip *z = zip_open(path);
	if (!z) return NULL;
	size_t wblen;
	unsigned char *wbxml = zip_read(z, "xl/workbook.xml", &wblen);
	if (!wbxml) { zip_close(z); return NULL; }
	XmlNode *wbroot = xml_parse((const char *)wbxml, wblen);
	free(wbxml);
	if (!wbroot) { zip_close(z); return NULL; }

	size_t rellen;
	unsigned char *relxml = zip_read(z, "xl/_rels/workbook.xml.rels", &rellen);
	XmlNode *relroot = relxml ? xml_parse((const char *)relxml, rellen) : NULL;
	free(relxml);

	size_t sstlen;
	unsigned char *sstxml = zip_read(z, "xl/sharedStrings.xml", &sstlen);
	StrTable sst = shared_strings_parse(sstxml, sstlen);
	free(sstxml);

	size_t stylen;
	unsigned char *stylexml = zip_read(z, "xl/styles.xml", &stylen);
	StyleTable st = styles_parse(stylexml, stylen);
	free(stylexml);

	Workbook *wb = calloc(1, sizeof *wb);
	snprintf(wb->default_font, sizeof wb->default_font, "Noto Sans CJK TC");
	wb->default_size = 11;

	XmlNode *sheetsnode = xml_child(wbroot, "sheets");
	for (XmlNode *sh = sheetsnode ? xml_child(sheetsnode, "sheet") : NULL; sh; sh = xml_next(sh, "sheet")) {
		const char *name = xml_attr(sh, "name");
		const char *rid = xml_attr(sh, "r:id");
		char target[256] = "";
		if (relroot && rid) {
			for (XmlNode *rel = xml_child(relroot, "Relationship"); rel; rel = xml_next(rel, "Relationship")) {
				if (!strcmp(xml_attr(rel, "Id") ? xml_attr(rel, "Id") : "", rid)) { snprintf(target, sizeof target, "%s", xml_attr(rel, "Target")); break; }
			}
		}
		if (!target[0]) continue;
		char zpath[320];
		snprintf(zpath, sizeof zpath, "xl/%s", target);
		size_t slen;
		unsigned char *sxml = zip_read(z, zpath, &slen);
		if (!sxml) continue;
		int idx = wb->nsheet;
		if (wb->nsheet >= wb->sheetcap) { wb->sheetcap = wb->sheetcap ? wb->sheetcap * 2 : 4; wb->sheet = realloc(wb->sheet, (size_t)wb->sheetcap * sizeof(Sheet)); }
		sheet_init(&wb->sheet[idx], name ? name : "Sheet", 1, 1);
		parse_sheet_xml(&wb->sheet[idx], sxml, slen, &sst, &st);
		wb->nsheet++;
		free(sxml);
	}

	shared_strings_free(&sst);
	styles_free(&st);
	xml_free(wbroot);
	if (relroot) xml_free(relroot);
	zip_close(z);

	if (wb->nsheet == 0) { workbook_free(wb); return workbook_new(); }
	return wb;
}

/* ------------------------------------------------------------------ */
/* 寫入                                                                 */
/* ------------------------------------------------------------------ */

/* 收集整份活頁簿用到的字型／背景色／xf 組合，各自只存一次，儲存格用索引參照 */
typedef struct { CellStyle style; } StyleKey;

static int style_find_or_add(StyleKey **keys, int *n, int *cap, const CellStyle *cs)
{
	for (int i = 0; i < *n; i++) {
		const CellStyle *k = &(*keys)[i].style;
		if (k->bold == cs->bold && k->italic == cs->italic && k->underline == cs->underline && k->color == cs->color &&
		    k->bg == cs->bg && k->size == cs->size && k->align == cs->align && k->numfmt == cs->numfmt && !strcmp(k->font, cs->font))
			return i;
	}
	if (*n >= *cap) { *cap = *cap ? *cap * 2 : 8; *keys = realloc(*keys, (size_t)*cap * sizeof(StyleKey)); }
	(*keys)[*n].style = *cs;
	return (*n)++;
}

static void collect_shared_string(char ***strs, int *n, int *cap, const char *s, int *out_idx)
{
	for (int i = 0; i < *n; i++) if (!strcmp((*strs)[i], s)) { *out_idx = i; return; }
	if (*n >= *cap) { *cap = *cap ? *cap * 2 : 16; *strs = realloc(*strs, (size_t)*cap * sizeof(char *)); }
	(*strs)[*n] = strdup(s);
	*out_idx = (*n)++;
}

int xlsx_write(const Workbook *wb, const char *path)
{
	char **sstrs = NULL; int nsst = 0, sstcap = 0;
	StyleKey *styles = NULL; int nstyles = 0, stylecap = 0;
	CellStyle defstyle; memset(&defstyle, 0, sizeof defstyle); defstyle.color = SCOLOR_AUTO; defstyle.bg = SCOLOR_NONE;
	style_find_or_add(&styles, &nstyles, &stylecap, &defstyle);   /* 索引 0 一定是預設樣式 */

	char **sheetxml = malloc((size_t)wb->nsheet * sizeof(char *));
	size_t *sheetlen = malloc((size_t)wb->nsheet * sizeof(size_t));

	for (int si = 0; si < wb->nsheet; si++) {
		const Sheet *s = &wb->sheet[si];
		XmlWriter *w = xml_writer_new();
		xml_open(w, "worksheet");
		xml_attr_set(w, "xmlns", "http://schemas.openxmlformats.org/spreadsheetml/2006/main");
		xml_attr_set(w, "xmlns:r", "http://schemas.openxmlformats.org/officeDocument/2006/relationships");
		xml_open(w, "cols");
		for (int c = 0; c < s->ncol; c++) {
			double cw = s->colw[c] > 0 ? s->colw[c] : s->default_colw;
			xml_open(w, "col");
			char buf[16];
			snprintf(buf, sizeof buf, "%d", c + 1); xml_attr_set(w, "min", buf); xml_attr_set(w, "max", buf);
			snprintf(buf, sizeof buf, "%.2f", cw / 7.0);   /* 粗略換算成 Excel 的「字元寬度」單位 */
			xml_attr_set(w, "width", buf);
			xml_attr_set(w, "customWidth", "1");
			xml_close(w);
		}
		xml_close(w);   /* cols */
		xml_open(w, "sheetData");
		for (int r = 0; r < s->nrow; r++) {
			int last_used = -1;
			for (int c = 0; c < s->ncol; c++) { const Cell *cell = sheet_cell((Sheet *)s, r, c); if (cell->type != CELL_EMPTY || cell->formula) last_used = c; }
			if (last_used < 0) continue;
			xml_open(w, "row");
			char rbuf[16]; snprintf(rbuf, sizeof rbuf, "%d", r + 1); xml_attr_set(w, "r", rbuf);
			for (int c = 0; c <= last_used; c++) {
				const Cell *cell = sheet_cell((Sheet *)s, r, c);
				if (cell->type == CELL_EMPTY && !cell->formula) continue;
				xml_open(w, "c");
				char ref[16]; cell_ref_text(r, c, ref, sizeof ref); xml_attr_set(w, "r", ref);
				int sidx = style_find_or_add(&styles, &nstyles, &stylecap, &cell->style);
				if (sidx > 0) { char sb[16]; snprintf(sb, sizeof sb, "%d", sidx); xml_attr_set(w, "s", sb); }
				if (cell->formula) {
					if (cell->type == CELL_TEXT) xml_attr_set(w, "t", "str");
					else if (cell->type == CELL_BOOL) xml_attr_set(w, "t", "b");
					else if (cell->type == CELL_ERROR) xml_attr_set(w, "t", "e");
					xml_open(w, "f");
					xml_text_out(w, cell->formula);
					xml_close(w);
					xml_open(w, "v");
					char buf[64];
					if (cell->type == CELL_TEXT) xml_text_out(w, cell->text ? cell->text : "");
					else if (cell->type == CELL_BOOL) xml_text_out(w, cell->num ? "1" : "0");
					else if (cell->type == CELL_ERROR) xml_text_out(w, cell->text ? cell->text : "#ERROR!");
					else { snprintf(buf, sizeof buf, "%.15g", cell->num); xml_text_out(w, buf); }
					xml_close(w);
				} else if (cell->type == CELL_NUMBER) {
					xml_open(w, "v");
					char buf[64]; snprintf(buf, sizeof buf, "%.15g", cell->num);
					xml_text_out(w, buf);
					xml_close(w);
				} else if (cell->type == CELL_BOOL) {
					xml_attr_set(w, "t", "b");
					xml_open(w, "v"); xml_text_out(w, cell->num ? "1" : "0"); xml_close(w);
				} else if (cell->type == CELL_TEXT) {
					int idx; collect_shared_string(&sstrs, &nsst, &sstcap, cell->text ? cell->text : "", &idx);
					xml_attr_set(w, "t", "s");
					xml_open(w, "v");
					char buf[16]; snprintf(buf, sizeof buf, "%d", idx);
					xml_text_out(w, buf);
					xml_close(w);
				}
				xml_close(w);   /* c */
			}
			xml_close(w);   /* row */
		}
		xml_close(w);   /* sheetData */
		xml_close(w);   /* worksheet */
		sheetxml[si] = xml_writer_finish(w, &sheetlen[si]);
		xml_writer_free(w);
	}

	/* styles.xml：每個樣式各自的字型與填滿，xf 跟 styles[] 一一對應 */
	XmlWriter *sw = xml_writer_new();
	xml_open(sw, "styleSheet");
	xml_attr_set(sw, "xmlns", "http://schemas.openxmlformats.org/spreadsheetml/2006/main");
	xml_open(sw, "fonts");
	char cntbuf[16]; snprintf(cntbuf, sizeof cntbuf, "%d", nstyles); xml_attr_set(sw, "count", cntbuf);
	for (int i = 0; i < nstyles; i++) {
		const CellStyle *cs = &styles[i].style;
		xml_open(sw, "font");
		if (cs->bold) { xml_open(sw, "b"); xml_close(sw); }
		if (cs->italic) { xml_open(sw, "i"); xml_close(sw); }
		if (cs->underline) { xml_open(sw, "u"); xml_close(sw); }
		xml_open(sw, "sz"); char sz[16]; snprintf(sz, sizeof sz, "%g", cs->size > 0 ? cs->size : wb->default_size); xml_attr_set(sw, "val", sz); xml_close(sw);
		if (cs->color != SCOLOR_AUTO) { xml_open(sw, "color"); char hc[10]; hex_color(hc, sizeof hc, cs->color); xml_attr_set(sw, "rgb", hc); xml_close(sw); }
		xml_open(sw, "name"); xml_attr_set(sw, "val", cs->font[0] ? cs->font : wb->default_font); xml_close(sw);
		xml_close(sw);   /* font */
	}
	xml_close(sw);   /* fonts */
	xml_open(sw, "fills");
	xml_attr_set(sw, "count", "2");
	xml_open(sw, "fill"); xml_open(sw, "patternFill"); xml_attr_set(sw, "patternType", "none"); xml_close(sw); xml_close(sw);
	xml_open(sw, "fill"); xml_open(sw, "patternFill"); xml_attr_set(sw, "patternType", "gray125"); xml_close(sw); xml_close(sw);
	for (int i = 0; i < nstyles; i++) {
		if (styles[i].style.bg == SCOLOR_NONE) continue;
		xml_open(sw, "fill");
		xml_open(sw, "patternFill"); xml_attr_set(sw, "patternType", "solid");
		xml_open(sw, "fgColor"); char hc[10]; hex_color(hc, sizeof hc, styles[i].style.bg); xml_attr_set(sw, "rgb", hc); xml_close(sw);
		xml_close(sw);
		xml_close(sw);
	}
	xml_close(sw);   /* fills */
	xml_open(sw, "borders"); xml_attr_set(sw, "count", "1"); xml_open(sw, "border"); xml_close(sw); xml_close(sw);
	xml_open(sw, "cellStyleXfs"); xml_attr_set(sw, "count", "1"); xml_open(sw, "xf"); xml_close(sw); xml_close(sw);
	xml_open(sw, "cellXfs");
	snprintf(cntbuf, sizeof cntbuf, "%d", nstyles); xml_attr_set(sw, "count", cntbuf);
	int fillidx_base = 2;
	for (int i = 0; i < nstyles; i++) {
		const CellStyle *cs = &styles[i].style;
		xml_open(sw, "xf");
		char fb[16]; snprintf(fb, sizeof fb, "%d", i); xml_attr_set(sw, "fontId", fb);
		int fillid = 0;
		if (cs->bg != SCOLOR_NONE) { int k = 0; for (int j = 0; j < i; j++) if (styles[j].style.bg != SCOLOR_NONE) k++; fillid = fillidx_base + k; }
		char flb[16]; snprintf(flb, sizeof flb, "%d", fillid); xml_attr_set(sw, "fillId", flb);
		xml_attr_set(sw, "borderId", "0");
		xml_attr_set(sw, "numFmtId", cs->numfmt == NUMFMT_PERCENT ? "9" : "0");
		xml_attr_set(sw, "xfId", "0");
		xml_attr_set(sw, "applyFont", "1");
		if (cs->bg != SCOLOR_NONE) xml_attr_set(sw, "applyFill", "1");
		if (cs->numfmt != NUMFMT_GENERAL) xml_attr_set(sw, "applyNumberFormat", "1");
		if (cs->align != HALIGN_DEFAULT) {
			xml_attr_set(sw, "applyAlignment", "1");
			xml_open(sw, "alignment");
			xml_attr_set(sw, "horizontal", cs->align == HALIGN_LEFT ? "left" : cs->align == HALIGN_CENTER ? "center" : "right");
			xml_close(sw);
		}
		xml_close(sw);   /* xf */
	}
	xml_close(sw);   /* cellXfs */
	xml_close(sw);   /* styleSheet */
	size_t stylelen;
	char *stylexml2 = xml_writer_finish(sw, &stylelen);
	xml_writer_free(sw);
	free(styles);

	/* sharedStrings.xml */
	XmlWriter *ssw = xml_writer_new();
	xml_open(ssw, "sst");
	xml_attr_set(ssw, "xmlns", "http://schemas.openxmlformats.org/spreadsheetml/2006/main");
	char nb[16]; snprintf(nb, sizeof nb, "%d", nsst);
	xml_attr_set(ssw, "count", nb); xml_attr_set(ssw, "uniqueCount", nb);
	for (int i = 0; i < nsst; i++) { xml_open(ssw, "si"); xml_open(ssw, "t"); xml_attr_set(ssw, "xml:space", "preserve"); xml_text_out(ssw, sstrs[i]); xml_close(ssw); xml_close(ssw); }
	xml_close(ssw);
	size_t ssllen;
	char *sstxml2 = xml_writer_finish(ssw, &ssllen);
	xml_writer_free(ssw);
	for (int i = 0; i < nsst; i++) free(sstrs[i]);
	free(sstrs);

	/* workbook.xml */
	XmlWriter *ww = xml_writer_new();
	xml_open(ww, "workbook");
	xml_attr_set(ww, "xmlns", "http://schemas.openxmlformats.org/spreadsheetml/2006/main");
	xml_attr_set(ww, "xmlns:r", "http://schemas.openxmlformats.org/officeDocument/2006/relationships");
	xml_open(ww, "sheets");
	for (int i = 0; i < wb->nsheet; i++) {
		xml_open(ww, "sheet");
		xml_attr_set(ww, "name", wb->sheet[i].name);
		char idb[16]; snprintf(idb, sizeof idb, "%d", i + 1); xml_attr_set(ww, "sheetId", idb);
		char ridb[16]; snprintf(ridb, sizeof ridb, "rId%d", i + 1); xml_attr_set(ww, "r:id", ridb);
		xml_close(ww);
	}
	xml_close(ww);   /* sheets */
	xml_close(ww);   /* workbook */
	size_t wblen2;
	char *wbxml2 = xml_writer_finish(ww, &wblen2);
	xml_writer_free(ww);

	/* 封裝 */
	ZipWriter *zw = zip_writer_new();

	size_t ctcap = 2048 + (size_t)wb->nsheet * 160;
	char *ct = malloc(ctcap);
	size_t ctn = (size_t)snprintf(ct, ctcap,
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	    "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
	    "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
	    "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
	    "<Override PartName=\"/xl/workbook.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/>"
	    "<Override PartName=\"/xl/styles.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml\"/>"
	    "<Override PartName=\"/xl/sharedStrings.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sharedStrings+xml\"/>");
	for (int i = 0; i < wb->nsheet; i++)
		ctn += (size_t)snprintf(ct + ctn, ctcap - ctn, "<Override PartName=\"/xl/worksheets/sheet%d.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml\"/>", i + 1);
	ctn += (size_t)snprintf(ct + ctn, ctcap - ctn, "</Types>");
	zip_writer_add(zw, "[Content_Types].xml", (unsigned char *)ct, ctn, 0);
	free(ct);

	const char *rels =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	    "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
	    "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"xl/workbook.xml\"/>"
	    "</Relationships>";
	zip_writer_add(zw, "_rels/.rels", (const unsigned char *)rels, strlen(rels), 0);

	size_t wrelcap = 512 + (size_t)wb->nsheet * 160;
	char *wrel = malloc(wrelcap);
	size_t wreln = (size_t)snprintf(wrel, wrelcap,
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	    "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
	    "<Relationship Id=\"rIdStyles\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles\" Target=\"styles.xml\"/>"
	    "<Relationship Id=\"rIdSst\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/sharedStrings\" Target=\"sharedStrings.xml\"/>");
	for (int i = 0; i < wb->nsheet; i++)
		wreln += (size_t)snprintf(wrel + wreln, wrelcap - wreln, "<Relationship Id=\"rId%d\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" Target=\"worksheets/sheet%d.xml\"/>", i + 1, i + 1);
	wreln += (size_t)snprintf(wrel + wreln, wrelcap - wreln, "</Relationships>");
	zip_writer_add(zw, "xl/_rels/workbook.xml.rels", (unsigned char *)wrel, wreln, 0);
	free(wrel);

	zip_writer_add(zw, "xl/workbook.xml", (unsigned char *)wbxml2, wblen2, 0);
	free(wbxml2);
	zip_writer_add(zw, "xl/styles.xml", (unsigned char *)stylexml2, stylelen, 0);
	free(stylexml2);
	zip_writer_add(zw, "xl/sharedStrings.xml", (unsigned char *)sstxml2, ssllen, 0);
	free(sstxml2);
	for (int i = 0; i < wb->nsheet; i++) {
		char name[64]; snprintf(name, sizeof name, "xl/worksheets/sheet%d.xml", i + 1);
		zip_writer_add(zw, name, (unsigned char *)sheetxml[i], sheetlen[i], 0);
		free(sheetxml[i]);
	}
	free(sheetxml);
	free(sheetlen);

	size_t outlen;
	unsigned char *out = zip_writer_finish(zw, &outlen);
	zip_writer_free(zw);

	FILE *f = fopen(path, "wb");
	if (!f) { free(out); return 0; }
	size_t written = fwrite(out, 1, outlen, f);
	fclose(f);
	free(out);
	return written == outlen;
}
