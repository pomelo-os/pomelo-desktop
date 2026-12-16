/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ods.c — 見 ods.h */
#define _GNU_SOURCE
#include "ods.h"
#include "zip.h"
#include "xml.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static unsigned parse_hex_color(const char *s, unsigned def)
{
	if (!s || s[0] != '#') return def;
	unsigned v = 0;
	if (sscanf(s + 1, "%6x", &v) != 1) return def;
	return v;
}

/* ------------------------------------------------------------------ */
/* 公式表示法轉換：Excel 的 A1／Sheet2!A1  <->  ODF 的 [.A1]／[.Sheet2.A1]       */
/* ------------------------------------------------------------------ */

static void appendn(char **out, size_t *len, size_t *cap, const char *s, size_t n)
{
	if (*len + n + 1 > *cap) { *cap = (*len + n + 1) * 2; *out = realloc(*out, *cap); }
	memcpy(*out + *len, s, n);
	*len += n;
	(*out)[*len] = 0;
}
static void appends(char **out, size_t *len, size_t *cap, const char *s) { appendn(out, len, cap, s, strlen(s)); }

static int cellref_len(const char *s)
{
	int i = 0;
	while (isupper((unsigned char)s[i])) i++;
	if (!i) return 0;
	int j = i;
	while (isdigit((unsigned char)s[j])) j++;
	if (j == i) return 0;
	if (isalnum((unsigned char)s[j]) || s[j] == '_') return 0;   /* 後面還接著字母數字，表示這是別的識別字的一部分 */
	return j;
}

/* Excel -> ODF：掃過字串，把看起來像儲存格參照／範圍的地方包成 [.A1] 這種格式。 */
static char *excel_formula_to_odf(const char *excel)
{
	size_t cap = strlen(excel) * 3 + 32, len = 0;
	char *out = malloc(cap);
	out[0] = 0;
	const char *s = excel;
	while (*s) {
		if (*s == '"') {
			const char *start = s++;
			while (*s && *s != '"') s++;
			if (*s == '"') s++;
			appendn(&out, &len, &cap, start, (size_t)(s - start));
			continue;
		}
		const char *p = s;
		char sheet[128] = "";
		if (isalpha((unsigned char)*p) || (unsigned char)*p >= 0x80) {
			const char *idstart = p;
			while (isalnum((unsigned char)*p) || *p == '_' || (unsigned char)*p >= 0x80) p++;
			if (*p == '!') { snprintf(sheet, sizeof sheet, "%.*s", (int)(p - idstart), idstart); p++; }
			else p = idstart;
		}
		int rl = cellref_len(p);
		if (rl) {
			char buf[256];
			if (sheet[0]) snprintf(buf, sizeof buf, "[.%s.%.*s]", sheet, rl, p);
			else snprintf(buf, sizeof buf, "[.%.*s]", rl, p);
			const char *rest = p + rl;
			if (*rest == ':') {
				int rl2 = cellref_len(rest + 1);
				if (rl2) {
					size_t bl = strlen(buf);
					buf[bl - 1] = 0;   /* 去掉結尾的 ']' 接著補範圍結尾 */
					char tail[64];
					snprintf(tail, sizeof tail, ":.%.*s]", rl2, rest + 1);
					strncat(buf, tail, sizeof buf - strlen(buf) - 1);
					rest = rest + 1 + rl2;
				}
			}
			appends(&out, &len, &cap, buf);
			s = rest;
			continue;
		}
		if (p > s) { appendn(&out, &len, &cap, s, (size_t)(p - s)); s = p; continue; }
		appendn(&out, &len, &cap, s, 1);
		s++;
	}
	return out;
}

/* ODF -> Excel：把 [.A1]、[.A1:.B10]、[.Sheet2.A1] 這種參照換回 A1／Sheet2!A1。 */
static char *odf_formula_to_excel(const char *odf)
{
	if (!strncmp(odf, "of:=", 4)) odf += 4;
	else if (*odf == '=') odf++;
	size_t cap = strlen(odf) + 32, len = 0;
	char *out = malloc(cap);
	out[0] = 0;
	const char *s = odf;
	while (*s) {
		if (*s != '[') { appendn(&out, &len, &cap, s, 1); s++; continue; }
		s++;
		if (*s == '.') s++;
		char sheet[128] = "";
		if (*s == '\'') {
			s++;
			const char *q = s;
			while (*s && *s != '\'') s++;
			snprintf(sheet, sizeof sheet, "%.*s", (int)(s - q), q);
			if (*s == '\'') s++;
			if (*s == '.') s++;
		} else {
			const char *q = s;
			while (*s && *s != '.' && *s != ']' && *s != ':') s++;
			if (*s == '.') { snprintf(sheet, sizeof sheet, "%.*s", (int)(s - q), q); s++; }
			else s = q;
		}
		const char *c1 = s;
		while (*s && *s != ':' && *s != ']') s++;
		if (sheet[0]) { appends(&out, &len, &cap, sheet); appendn(&out, &len, &cap, "!", 1); }
		appendn(&out, &len, &cap, c1, (size_t)(s - c1));
		if (*s == ':') {
			s++;
			if (*s == '.') s++;
			if (*s == '\'') { s++; while (*s && *s != '\'') s++; if (*s == '\'') s++; if (*s == '.') s++; }
			else { const char *q = s; while (*s && *s != '.' && *s != ']') s++; if (*s == '.') s++; else s = q; }
			const char *c2 = s;
			while (*s && *s != ']') s++;
			appendn(&out, &len, &cap, ":", 1);
			appendn(&out, &len, &cap, c2, (size_t)(s - c2));
		}
		if (*s == ']') s++;
	}
	return out;
}

/* ------------------------------------------------------------------ */
/* 樣式表                                                               */
/* ------------------------------------------------------------------ */

typedef struct {
	char name[80];
	int has_bold, bold, has_italic, italic, has_underline, underline;
	int has_color; unsigned color;
	int has_bg; unsigned bg;
	int has_size; double size;
	int has_align; HAlign align;
	char font[64];
} StyleInfo;
typedef struct { StyleInfo *s; int n; } StyleTable;

static void collect_styles(const XmlNode *n, StyleTable *t)
{
	for (; n; n = n->next) {
		if (n->tag && !strcmp(n->tag, "style:style")) {
			const char *name = xml_attr(n, "style:name");
			const char *fam = xml_attr(n, "style:family");
			if (name && fam && !strcmp(fam, "table-cell")) {
				t->s = realloc(t->s, (size_t)(t->n + 1) * sizeof(StyleInfo));
				StyleInfo *si = &t->s[t->n++];
				memset(si, 0, sizeof *si);
				snprintf(si->name, sizeof si->name, "%s", name);
				XmlNode *tp = xml_child(n, "style:text-properties");
				if (tp) {
					const char *w = xml_attr(tp, "fo:font-weight"); if (w) { si->has_bold = 1; si->bold = strcmp(w, "normal") != 0; }
					const char *fs = xml_attr(tp, "fo:font-style"); if (fs) { si->has_italic = 1; si->italic = strcmp(fs, "normal") != 0; }
					const char *ul = xml_attr(tp, "style:text-underline-style"); if (ul) { si->has_underline = 1; si->underline = strcmp(ul, "none") != 0; }
					const char *col = xml_attr(tp, "fo:color"); if (col) { si->has_color = 1; si->color = parse_hex_color(col, SCOLOR_AUTO); }
					const char *sz = xml_attr(tp, "fo:font-size"); if (sz) { si->has_size = 1; si->size = atof(sz); }
					const char *fn = xml_attr(tp, "style:font-name"); if (!fn) fn = xml_attr(tp, "fo:font-family");
					if (fn) snprintf(si->font, sizeof si->font, "%s", fn);
				}
				XmlNode *cp = xml_child(n, "style:table-cell-properties");
				if (cp) { const char *bg = xml_attr(cp, "fo:background-color"); if (bg && strcmp(bg, "transparent")) { si->has_bg = 1; si->bg = parse_hex_color(bg, SCOLOR_NONE); } }
				XmlNode *pp = xml_child(n, "style:paragraph-properties");
				if (pp) { const char *al = xml_attr(pp, "fo:text-align"); if (al) { si->has_align = 1; si->align = !strcmp(al, "center") ? HALIGN_CENTER : !strcmp(al, "end") ? HALIGN_RIGHT : HALIGN_LEFT; } }
			}
		}
		collect_styles(n->children, t);
	}
}

static const StyleInfo *style_find(const StyleTable *t, const char *name)
{
	if (!name) return NULL;
	for (int i = 0; i < t->n; i++) if (!strcmp(t->s[i].name, name)) return &t->s[i];
	return NULL;
}

static void apply_style(CellStyle *cs, const StyleInfo *si)
{
	if (!si) return;
	if (si->has_bold) cs->bold = si->bold;
	if (si->has_italic) cs->italic = si->italic;
	if (si->has_underline) cs->underline = si->underline;
	if (si->has_color) cs->color = si->color;
	if (si->has_bg) cs->bg = si->bg;
	if (si->has_size) cs->size = si->size;
	if (si->has_align) cs->align = si->align;
	if (si->font[0]) snprintf(cs->font, sizeof cs->font, "%s", si->font);
}

/* ------------------------------------------------------------------ */
/* 讀取                                                                 */
/* ------------------------------------------------------------------ */

static void parse_table(Sheet *sheet, const XmlNode *table, const StyleTable *st)
{
	int row = 0;
	for (const XmlNode *tr = xml_child(table, "table:table-row"); tr; tr = xml_next(tr, "table:table-row")) {
		const char *rrep = xml_attr(tr, "table:number-rows-repeated");
		int rrepeat = rrep ? atoi(rrep) : 1;
		if (rrepeat > 1000) rrepeat = 1000;   /* 空白的大量重複列沒必要真的展開 */
		int col = 0;
		for (const XmlNode *tc = xml_child(tr, "table:table-cell"); tc; tc = xml_next(tc, "table:table-cell")) {
			const char *crep = xml_attr(tc, "table:number-columns-repeated");
			int crepeat = crep ? atoi(crep) : 1;
			const char *vtype = xml_attr(tc, "office:value-type");
			const char *formula = xml_attr(tc, "table:formula");
			const char *stylename = xml_attr(tc, "table:style-name");
			const StyleInfo *si = style_find(st, stylename);
			int has_content = vtype || formula;
			if (crepeat > 1000) crepeat = 1000;
			if (has_content) {
				for (int k = 0; k < crepeat; k++) {
					Cell *cell = sheet_cell_grow(sheet, row, col + k);
					apply_style(&cell->style, si);
					if (formula) cell->formula = odf_formula_to_excel(formula);
					if (vtype && !strcmp(vtype, "float")) { cell->type = CELL_NUMBER; const char *v = xml_attr(tc, "office:value"); cell->num = v ? atof(v) : 0; }
					else if (vtype && !strcmp(vtype, "percentage")) { cell->type = CELL_NUMBER; cell->style.numfmt = NUMFMT_PERCENT; const char *v = xml_attr(tc, "office:value"); cell->num = v ? atof(v) : 0; }
					else if (vtype && !strcmp(vtype, "boolean")) { cell->type = CELL_BOOL; const char *v = xml_attr(tc, "office:boolean-value"); cell->num = v && !strcmp(v, "true") ? 1 : 0; }
					else if (vtype && !strcmp(vtype, "string")) { cell->type = CELL_TEXT; char *t = xml_text(tc); cell->text = t; }
					else if (formula) { cell->type = CELL_TEXT; cell->text = strdup(""); }
				}
			}
			col += crepeat;
		}
		for (int k = 0; k < rrepeat; k++) sheet_ensure(sheet, row + k, col > 0 ? col - 1 : 0);
		row += rrepeat;
	}
	if (sheet->nrow < 1) sheet_ensure(sheet, 0, 0);
}

Workbook *ods_read(const char *path)
{
	Zip *z = zip_open(path);
	if (!z) return NULL;
	size_t clen;
	unsigned char *content = zip_read(z, "content.xml", &clen);
	if (!content) { zip_close(z); return NULL; }
	size_t slen;
	unsigned char *styles_xml = zip_read(z, "styles.xml", &slen);

	XmlNode *croot = xml_parse((const char *)content, clen);
	free(content);
	if (!croot) { free(styles_xml); zip_close(z); return NULL; }
	XmlNode *sroot = styles_xml ? xml_parse((const char *)styles_xml, slen) : NULL;
	free(styles_xml);

	StyleTable st = { 0 };
	collect_styles(croot, &st);
	if (sroot) collect_styles(sroot, &st);

	Workbook *wb = calloc(1, sizeof *wb);
	snprintf(wb->default_font, sizeof wb->default_font, "Noto Sans CJK TC");
	wb->default_size = 11;

	XmlNode *body = xml_child(croot, "office:body");
	XmlNode *ss = body ? xml_child(body, "office:spreadsheet") : NULL;
	if (ss) {
		for (XmlNode *table = xml_child(ss, "table:table"); table; table = xml_next(table, "table:table")) {
			const char *name = xml_attr(table, "table:name");
			if (wb->nsheet >= wb->sheetcap) { wb->sheetcap = wb->sheetcap ? wb->sheetcap * 2 : 4; wb->sheet = realloc(wb->sheet, (size_t)wb->sheetcap * sizeof(Sheet)); }
			sheet_init(&wb->sheet[wb->nsheet], name ? name : "Sheet", 1, 1);
			parse_table(&wb->sheet[wb->nsheet], table, &st);
			wb->nsheet++;
		}
	}

	free(st.s);
	xml_free(croot);
	if (sroot) xml_free(sroot);
	zip_close(z);
	if (wb->nsheet == 0) { workbook_free(wb); return workbook_new(); }
	return wb;
}

/* ------------------------------------------------------------------ */
/* 寫入                                                                 */
/* ------------------------------------------------------------------ */

static int style_seq;

/* 寫出這一格用的 table-cell 自動樣式（跟預設完全一樣就不用寫），回傳樣式名稱（可能是空字串） */
static void write_cell_style(XmlWriter *aw, const CellStyle *cs, char *out_name, size_t n)
{
	CellStyle def; memset(&def, 0, sizeof def); def.color = SCOLOR_AUTO; def.bg = SCOLOR_NONE;
	if (cs->bold == def.bold && cs->italic == def.italic && cs->underline == def.underline && cs->color == def.color &&
	    cs->bg == def.bg && cs->size == def.size && cs->align == def.align && cs->numfmt == def.numfmt && !cs->font[0]) {
		out_name[0] = 0;
		return;
	}
	snprintf(out_name, n, "ce%d", ++style_seq);
	xml_open(aw, "style:style");
	xml_attr_set(aw, "style:name", out_name);
	xml_attr_set(aw, "style:family", "table-cell");
	xml_open(aw, "style:text-properties");
	if (cs->bold) { xml_attr_set(aw, "fo:font-weight", "bold"); xml_attr_set(aw, "style:font-weight-asian", "bold"); }
	if (cs->italic) { xml_attr_set(aw, "fo:font-style", "italic"); xml_attr_set(aw, "style:font-style-asian", "italic"); }
	if (cs->underline) { xml_attr_set(aw, "style:text-underline-style", "solid"); xml_attr_set(aw, "style:text-underline-width", "auto"); xml_attr_set(aw, "style:text-underline-color", "font-color"); }
	if (cs->color != SCOLOR_AUTO) { char hc[8]; snprintf(hc, sizeof hc, "#%06X", cs->color & 0xffffff); xml_attr_set(aw, "fo:color", hc); }
	if (cs->size > 0) { char sz[16]; snprintf(sz, sizeof sz, "%.1fpt", cs->size); xml_attr_set(aw, "fo:font-size", sz); xml_attr_set(aw, "style:font-size-asian", sz); }
	if (cs->font[0]) { xml_attr_set(aw, "style:font-name", cs->font); xml_attr_set(aw, "style:font-name-asian", cs->font); }
	xml_close(aw);   /* text-properties */
	if (cs->bg != SCOLOR_NONE) {
		xml_open(aw, "style:table-cell-properties");
		char hc[8]; snprintf(hc, sizeof hc, "#%06X", cs->bg & 0xffffff); xml_attr_set(aw, "fo:background-color", hc);
		xml_close(aw);
	}
	if (cs->align != HALIGN_DEFAULT) {
		xml_open(aw, "style:paragraph-properties");
		xml_attr_set(aw, "fo:text-align", cs->align == HALIGN_CENTER ? "center" : cs->align == HALIGN_RIGHT ? "end" : "start");
		xml_close(aw);
	}
	xml_close(aw);   /* style:style */
}

int ods_write(const Workbook *wb, const char *path)
{
	style_seq = 0;
	XmlWriter *aw = xml_writer_new();
	XmlWriter *bw = xml_writer_new();

	for (int si = 0; si < wb->nsheet; si++) {
		const Sheet *s = &wb->sheet[si];
		xml_open(bw, "table:table");
		xml_attr_set(bw, "table:name", s->name);
		for (int c = 0; c < s->ncol; c++) { xml_open(bw, "table:table-column"); xml_close(bw); }
		for (int r = 0; r < s->nrow; r++) {
			int last_used = -1;
			for (int c = 0; c < s->ncol; c++) { const Cell *cell = sheet_cell((Sheet *)s, r, c); if (cell->type != CELL_EMPTY || cell->formula) last_used = c; }
			xml_open(bw, "table:table-row");
			for (int c = 0; c <= last_used; c++) {
				const Cell *cell = sheet_cell((Sheet *)s, r, c);
				xml_open(bw, "table:table-cell");
				char sname[32];
				write_cell_style(aw, &cell->style, sname, sizeof sname);
				if (sname[0]) xml_attr_set(bw, "table:style-name", sname);
				if (cell->formula) {
					char *odf = excel_formula_to_odf(cell->formula);
					char fbuf[1024];
					snprintf(fbuf, sizeof fbuf, "of:=%s", odf);
					free(odf);
					xml_attr_set(bw, "table:formula", fbuf);
				}
				char *disp = cell_display_text(cell);
				if (cell->type == CELL_NUMBER) {
					xml_attr_set(bw, "office:value-type", cell->style.numfmt == NUMFMT_PERCENT ? "percentage" : "float");
					char buf[64]; snprintf(buf, sizeof buf, "%.15g", cell->num); xml_attr_set(bw, "office:value", buf);
					xml_open(bw, "text:p"); xml_text_out(bw, disp); xml_close(bw);
				} else if (cell->type == CELL_BOOL) {
					xml_attr_set(bw, "office:value-type", "boolean");
					xml_attr_set(bw, "office:boolean-value", cell->num ? "true" : "false");
					xml_open(bw, "text:p"); xml_text_out(bw, disp); xml_close(bw);
				} else if (cell->type == CELL_TEXT || cell->type == CELL_ERROR) {
					xml_attr_set(bw, "office:value-type", "string");
					xml_open(bw, "text:p"); xml_text_out(bw, cell->text ? cell->text : ""); xml_close(bw);
				}
				free(disp);
				xml_close(bw);   /* table-cell */
			}
			xml_close(bw);   /* table-row */
		}
		xml_close(bw);   /* table */
	}

	size_t alen, blen;
	char *astr = xml_writer_finish(aw, &alen);
	char *bstr = xml_writer_finish(bw, &blen);
	xml_writer_free(aw);
	xml_writer_free(bw);
	const char *abody = strchr(astr, '>') ? strchr(astr, '>') + 1 : astr;
	const char *bbody = strchr(bstr, '>') ? strchr(bstr, '>') + 1 : bstr;

	size_t ccap = alen + blen + 2048;
	char *content = malloc(ccap);
	int n = snprintf(content, ccap,
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	    "<office:document-content xmlns:office=\"urn:oasis:names:tc:opendocument:xmlns:office:1.0\""
	    " xmlns:table=\"urn:oasis:names:tc:opendocument:xmlns:table:1.0\""
	    " xmlns:text=\"urn:oasis:names:tc:opendocument:xmlns:text:1.0\""
	    " xmlns:style=\"urn:oasis:names:tc:opendocument:xmlns:style:1.0\""
	    " xmlns:fo=\"urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0\""
	    " xmlns:of=\"urn:oasis:names:tc:opendocument:xmlns:of:1.2\""
	    " office:version=\"1.2\">"
	    "<office:automatic-styles>%s</office:automatic-styles>"
	    "<office:body><office:spreadsheet>%s</office:spreadsheet></office:body>"
	    "</office:document-content>", abody, bbody);
	free(astr);
	free(bstr);

	const char *stylesbuf =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	    "<office:document-styles xmlns:office=\"urn:oasis:names:tc:opendocument:xmlns:office:1.0\""
	    " xmlns:style=\"urn:oasis:names:tc:opendocument:xmlns:style:1.0\">"
	    "<office:styles/></office:document-styles>";

	const char *manifest =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	    "<manifest:manifest xmlns:manifest=\"urn:oasis:names:tc:opendocument:xmlns:manifest:1.0\" manifest:version=\"1.2\">"
	    "<manifest:file-entry manifest:full-path=\"/\" manifest:version=\"1.2\" manifest:media-type=\"application/vnd.oasis.opendocument.spreadsheet\"/>"
	    "<manifest:file-entry manifest:full-path=\"content.xml\" manifest:media-type=\"text/xml\"/>"
	    "<manifest:file-entry manifest:full-path=\"styles.xml\" manifest:media-type=\"text/xml\"/>"
	    "<manifest:file-entry manifest:full-path=\"meta.xml\" manifest:media-type=\"text/xml\"/>"
	    "</manifest:manifest>";
	const char *meta =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	    "<office:document-meta xmlns:office=\"urn:oasis:names:tc:opendocument:xmlns:office:1.0\">"
	    "<office:meta><meta:generator xmlns:meta=\"urn:oasis:names:tc:opendocument:xmlns:meta:1.0\">Pomelo Sheet</meta:generator></office:meta>"
	    "</office:document-meta>";

	ZipWriter *zw = zip_writer_new();
	const char *mime = "application/vnd.oasis.opendocument.spreadsheet";
	zip_writer_add(zw, "mimetype", (const unsigned char *)mime, strlen(mime), 1);
	zip_writer_add(zw, "META-INF/manifest.xml", (const unsigned char *)manifest, strlen(manifest), 0);
	zip_writer_add(zw, "meta.xml", (const unsigned char *)meta, strlen(meta), 0);
	zip_writer_add(zw, "content.xml", (unsigned char *)content, (size_t)n, 0);
	zip_writer_add(zw, "styles.xml", (const unsigned char *)stylesbuf, strlen(stylesbuf), 0);
	free(content);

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
