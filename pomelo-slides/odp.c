/* SPDX-License-Identifier: GPL-3.0-or-later */
/* odp.c — 見 odp.h */
#define _GNU_SOURCE
#include "odp.h"
#include "zip.h"
#include "xml.h"
#include <cairo/cairo.h>
#include <pomelo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PT_PER_CM 28.3464567
#define CM(pt) ((pt) / PT_PER_CM)

/* ------------------------------------------------------------------ */
/* 圖片尺寸（跟 pptx.c 同一招） */
/* ------------------------------------------------------------------ */

typedef struct { const unsigned char *p; size_t n, off; } MemRd;

static cairo_status_t mem_read_cb(void *cl, unsigned char *data, unsigned int len)
{
	MemRd *m = cl;
	if (m->off + len > m->n) return CAIRO_STATUS_READ_ERROR;
	memcpy(data, m->p + m->off, len);
	m->off += len;
	return CAIRO_STATUS_SUCCESS;
}

static int sniff_is_png(const unsigned char *d, size_t n) { return n >= 8 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G'; }

static int image_dims(const unsigned char *data, size_t len, int is_png, int *pw, int *ph)
{
	cairo_surface_t *s;
	if (is_png) {
		MemRd m = { data, len, 0 };
		s = cairo_image_surface_create_from_png_stream(mem_read_cb, &m);
		if (!s || cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) { if (s) cairo_surface_destroy(s); return 0; }
	} else {
		s = pm_image_jpeg_mem(data, len, 0);
		if (!s) return 0;
	}
	*pw = cairo_image_surface_get_width(s);
	*ph = cairo_image_surface_get_height(s);
	cairo_surface_destroy(s);
	return *pw > 0 && *ph > 0;
}

/* 讀 ODF 長度值（例如 "8.467cm"、"3.33in"、"120pt"），一律換算成 pt */
static double parse_odf_len(const char *s, double def)
{
	if (!s) return def;
	char *end;
	double v = strtod(s, &end);
	if (end == s) return def;
	if (!strcasecmp(end, "cm")) return v * PT_PER_CM;
	if (!strcasecmp(end, "mm")) return v * PT_PER_CM / 10.0;
	if (!strcasecmp(end, "in")) return v * 72.0;
	if (!strcasecmp(end, "pt")) return v;
	return v * PT_PER_CM;   /* ODF 沒寫單位時少見，當公分處理 */
}

static unsigned parse_hex_color(const char *s, unsigned def)
{
	if (!s || s[0] != '#') return def;
	unsigned v = 0;
	if (sscanf(s + 1, "%6x", &v) != 1) return def;
	return v;
}

/* ------------------------------------------------------------------ */
/* 寫入                                                                 */
/* ------------------------------------------------------------------ */

static int style_seq;

static void write_graphic_style(XmlWriter *aw, const Shape *sh, char *out_name, size_t n)
{
	snprintf(out_name, n, "gr%d", ++style_seq);
	xml_open(aw, "style:style");
	xml_attr_set(aw, "style:name", out_name);
	xml_attr_set(aw, "style:family", "graphic");
	xml_open(aw, "style:graphic-properties");
	if (sh->fill_color != SCOLOR_NONE) {
		xml_attr_set(aw, "draw:fill", "solid");
		char hex[8]; snprintf(hex, sizeof hex, "#%06X", sh->fill_color & 0xffffff);
		xml_attr_set(aw, "draw:fill-color", hex);
	} else {
		xml_attr_set(aw, "draw:fill", "none");
	}
	if (sh->line_color != SCOLOR_NONE) {
		xml_attr_set(aw, "draw:stroke", "solid");
		char hex[8]; snprintf(hex, sizeof hex, "#%06X", sh->line_color & 0xffffff);
		xml_attr_set(aw, "svg:stroke-color", hex);
		char w[24]; snprintf(w, sizeof w, "%.3fcm", CM(sh->line_width));
		xml_attr_set(aw, "svg:stroke-width", w);
	} else {
		xml_attr_set(aw, "draw:stroke", "none");
	}
	if (sh->kind == SHAPE_TEXT) {
		/* 文字框：文字從左上角排、沒有內距（跟 Pomelo 畫的一樣；對齊交給段落的 fo:text-align） */
		xml_attr_set(aw, "draw:textarea-horizontal-align", "justify");
		xml_attr_set(aw, "draw:textarea-vertical-align", "top");
		xml_attr_set(aw, "fo:padding-left", "0cm");
		xml_attr_set(aw, "fo:padding-right", "0cm");
		xml_attr_set(aw, "fo:padding-top", "0cm");
		xml_attr_set(aw, "fo:padding-bottom", "0cm");
	} else {
		xml_attr_set(aw, "draw:textarea-horizontal-align", "center");
		xml_attr_set(aw, "draw:textarea-vertical-align", "middle");
	}
	xml_attr_set(aw, "draw:auto-grow-width", "false");
	xml_attr_set(aw, "draw:auto-grow-height", "false");
	xml_attr_set(aw, "draw:fit-to-size", "false");
	xml_close(aw);   /* graphic-properties */
	xml_close(aw);   /* style:style */
}

static void write_para_style(XmlWriter *aw, SAlign align, char *out_name, size_t n)
{
	snprintf(out_name, n, "P%d", ++style_seq);
	xml_open(aw, "style:style");
	xml_attr_set(aw, "style:name", out_name);
	xml_attr_set(aw, "style:family", "paragraph");
	xml_open(aw, "style:paragraph-properties");
	xml_attr_set(aw, "fo:text-align", align == SALIGN_CENTER ? "center" : align == SALIGN_RIGHT ? "end" : "start");
	xml_close(aw);
	xml_close(aw);
}

static void write_text_style(XmlWriter *aw, const TextStyle *st, char *out_name, size_t n)
{
	snprintf(out_name, n, "T%d", ++style_seq);
	xml_open(aw, "style:style");
	xml_attr_set(aw, "style:name", out_name);
	xml_attr_set(aw, "style:family", "text");
	xml_open(aw, "style:text-properties");
	if (st->bold) { xml_attr_set(aw, "fo:font-weight", "bold"); xml_attr_set(aw, "style:font-weight-asian", "bold"); }
	if (st->italic) { xml_attr_set(aw, "fo:font-style", "italic"); xml_attr_set(aw, "style:font-style-asian", "italic"); }
	if (st->underline) { xml_attr_set(aw, "style:text-underline-style", "solid"); xml_attr_set(aw, "style:text-underline-width", "auto"); xml_attr_set(aw, "style:text-underline-color", "font-color"); }
	char sz[16]; snprintf(sz, sizeof sz, "%.1fpt", st->size);
	xml_attr_set(aw, "fo:font-size", sz);
	xml_attr_set(aw, "style:font-size-asian", sz);
	char hex[8]; snprintf(hex, sizeof hex, "#%06X", st->color & 0xffffff);
	xml_attr_set(aw, "fo:color", hex);
	if (st->font[0]) {
		xml_attr_set(aw, "style:font-name", st->font); xml_attr_set(aw, "style:font-name-asian", st->font);
		xml_attr_set(aw, "fo:font-family", st->font); xml_attr_set(aw, "style:font-family-asian", st->font);
	}
	xml_close(aw);
	xml_close(aw);
}

int odp_write(const Presentation *pres, const char *path)
{
	style_seq = 0;
	XmlWriter *aw = xml_writer_new();   /* automatic-styles */
	XmlWriter *bw = xml_writer_new();   /* presentation 內容 */

	int global_img = 0;
	int nslide = pres->nslide;
	int img_count_total = 0;
	for (int si = 0; si < nslide; si++) for (int j = 0; j < pres->slide[si].nshape; j++) if (pres->slide[si].shape[j].kind == SHAPE_IMAGE) img_count_total++;
	unsigned char **img_data = img_count_total ? malloc((size_t)img_count_total * sizeof(unsigned char *)) : NULL;
	size_t *img_len = img_count_total ? malloc((size_t)img_count_total * sizeof(size_t)) : NULL;
	int *img_is_png = img_count_total ? malloc((size_t)img_count_total * sizeof(int)) : NULL;

	for (int si = 0; si < nslide; si++) {
		const Slide *s = &pres->slide[si];
		char dpname[16] = "";
		if (s->bg_color != SCOLOR_NONE || s->transition != TRANS_NONE) {
			snprintf(dpname, sizeof dpname, "dp%d", ++style_seq);
			xml_open(aw, "style:style");
			xml_attr_set(aw, "style:name", dpname);
			xml_attr_set(aw, "style:family", "drawing-page");
			xml_open(aw, "style:drawing-page-properties");
			if (s->bg_color != SCOLOR_NONE) {
				xml_attr_set(aw, "draw:fill", "solid");
				char hex[8]; snprintf(hex, sizeof hex, "#%06X", s->bg_color & 0xffffff);
				xml_attr_set(aw, "draw:fill-color", hex);
			}
			if (s->transition == TRANS_FADE) { xml_attr_set(aw, "smil:type", "fade"); xml_attr_set(aw, "smil:subtype", "crossfade"); }
			else if (s->transition == TRANS_WIPE) { xml_attr_set(aw, "smil:type", "barWipe"); xml_attr_set(aw, "smil:subtype", "leftToRight"); }
			else if (s->transition == TRANS_SLIDE) { xml_attr_set(aw, "smil:type", "pushWipe"); xml_attr_set(aw, "smil:subtype", "fromLeft"); }
			xml_close(aw);
			xml_close(aw);
		}
		xml_open(bw, "draw:page");
		char pname[32]; snprintf(pname, sizeof pname, "投影片%d", si + 1);
		xml_attr_set(bw, "draw:name", pname);
		if (dpname[0]) xml_attr_set(bw, "draw:style-name", dpname);
		xml_attr_set(bw, "draw:master-page-name", "Default");

		char anim_ids[32][16]; ShapeAnim anim_types[32]; int nanim = 0;
		for (int j = 0; j < s->nshape; j++) {
			const Shape *sh = &s->shape[j];
			char idbuf[16] = "";
			if (sh->anim != ANIM_NONE && nanim < 32) {
				snprintf(idbuf, sizeof idbuf, "id%d", ++style_seq);
				snprintf(anim_ids[nanim], sizeof anim_ids[0], "%s", idbuf);
				anim_types[nanim] = sh->anim;
				nanim++;
			}
			if (sh->kind == SHAPE_TEXT) {
				char grname[16]; write_graphic_style(aw, sh, grname, sizeof grname);
				xml_open(bw, "draw:frame");
				if (idbuf[0]) { xml_attr_set(bw, "draw:id", idbuf); xml_attr_set(bw, "xml:id", idbuf); }
				/* 標題／副標題／內文的名稱，Pomelo 讀回來才知道角色（design_import） */
				const char *nm = sh->role == ROLE_TITLE ? "Title" : sh->role == ROLE_SUBTITLE ? "Subtitle" : sh->role == ROLE_BODY ? "Content" : sh->tag[0] ? sh->tag : NULL;
				if (nm) xml_attr_set(bw, "draw:name", nm);
				xml_attr_set(bw, "draw:style-name", grname);
				char xb[24], yb[24], wb_[24], hb[24];
				snprintf(xb, sizeof xb, "%.3fcm", CM(sh->x));
				snprintf(yb, sizeof yb, "%.3fcm", CM(sh->y));
				snprintf(wb_, sizeof wb_, "%.3fcm", CM(sh->w));
				snprintf(hb, sizeof hb, "%.3fcm", CM(sh->h));
				xml_attr_set(bw, "svg:x", xb);
				xml_attr_set(bw, "svg:y", yb);
				xml_attr_set(bw, "svg:width", wb_);
				xml_attr_set(bw, "svg:height", hb);
				xml_open(bw, "draw:text-box");
				char pstyle[16]; write_para_style(aw, sh->style.align, pstyle, sizeof pstyle);
				char tstyle[16]; write_text_style(aw, &sh->style, tstyle, sizeof tstyle);
				const char *text = sh->text ? sh->text : "";
				const char *line = text;
				for (;;) {
					const char *nl = strchr(line, '\n');
					size_t len = nl ? (size_t)(nl - line) : strlen(line);
					xml_open(bw, "text:p");
					xml_attr_set(bw, "text:style-name", pstyle);
					if (len) {
						char *seg = malloc(len + 1);
						memcpy(seg, line, len); seg[len] = 0;
						xml_open(bw, "text:span");
						xml_attr_set(bw, "text:style-name", tstyle);
						xml_text_out(bw, seg);
						xml_close(bw);
						free(seg);
					}
					xml_close(bw);   /* text:p */
					if (!nl) break;
					line = nl + 1;
				}
				xml_close(bw);   /* text-box */
				xml_close(bw);   /* frame */
			} else if (sh->kind == SHAPE_IMAGE) {
				/* 同一張圖（設計主題的背景、重複插入的圖片）只存一份 */
				int mi;
				for (mi = 0; mi < global_img; mi++)
					if (img_len[mi] == sh->img_len && img_is_png[mi] == sh->img_is_png && !memcmp(img_data[mi], sh->img_data, sh->img_len)) break;
				if (mi == global_img) {
					img_data[global_img] = sh->img_data;
					img_len[global_img] = sh->img_len;
					img_is_png[global_img] = sh->img_is_png;
					global_img++;
				}
				int img_no = mi + 1;
				xml_open(bw, "draw:frame");
				if (idbuf[0]) { xml_attr_set(bw, "draw:id", idbuf); xml_attr_set(bw, "xml:id", idbuf); }
				if (sh->tag[0]) xml_attr_set(bw, "draw:name", sh->tag);
				char xb[24], yb[24], wb_[24], hb[24];
				snprintf(xb, sizeof xb, "%.3fcm", CM(sh->x));
				snprintf(yb, sizeof yb, "%.3fcm", CM(sh->y));
				snprintf(wb_, sizeof wb_, "%.3fcm", CM(sh->w));
				snprintf(hb, sizeof hb, "%.3fcm", CM(sh->h));
				xml_attr_set(bw, "svg:x", xb);
				xml_attr_set(bw, "svg:y", yb);
				xml_attr_set(bw, "svg:width", wb_);
				xml_attr_set(bw, "svg:height", hb);
				xml_open(bw, "draw:image");
				char href[64]; snprintf(href, sizeof href, "Pictures/image%d.%s", img_no, sh->img_is_png ? "png" : "jpeg");
				xml_attr_set(bw, "xlink:href", href);
				xml_attr_set(bw, "xlink:type", "simple");
				xml_attr_set(bw, "xlink:show", "embed");
				xml_attr_set(bw, "xlink:actuate", "onLoad");
				xml_close(bw);   /* image */
				xml_close(bw);   /* frame */
			} else if (sh->kind == SHAPE_LINE) {
				char grname[16]; write_graphic_style(aw, sh, grname, sizeof grname);
				xml_open(bw, "draw:line");
				if (idbuf[0]) { xml_attr_set(bw, "draw:id", idbuf); xml_attr_set(bw, "xml:id", idbuf); }
				xml_attr_set(bw, "draw:style-name", grname);
				char x1[24], y1[24], x2[24], y2[24];
				snprintf(x1, sizeof x1, "%.3fcm", CM(sh->x));
				snprintf(y1, sizeof y1, "%.3fcm", CM(sh->y));
				snprintf(x2, sizeof x2, "%.3fcm", CM(sh->x + sh->w));
				snprintf(y2, sizeof y2, "%.3fcm", CM(sh->y + sh->h));
				xml_attr_set(bw, "svg:x1", x1);
				xml_attr_set(bw, "svg:y1", y1);
				xml_attr_set(bw, "svg:x2", x2);
				xml_attr_set(bw, "svg:y2", y2);
				xml_close(bw);
			} else {
				char grname[16]; write_graphic_style(aw, sh, grname, sizeof grname);
				xml_open(bw, sh->kind == SHAPE_OVAL ? "draw:ellipse" : "draw:rect");
				if (idbuf[0]) { xml_attr_set(bw, "draw:id", idbuf); xml_attr_set(bw, "xml:id", idbuf); }
				xml_attr_set(bw, "draw:style-name", grname);
				char xb[24], yb[24], wb_[24], hb[24];
				snprintf(xb, sizeof xb, "%.3fcm", CM(sh->x));
				snprintf(yb, sizeof yb, "%.3fcm", CM(sh->y));
				snprintf(wb_, sizeof wb_, "%.3fcm", CM(sh->w));
				snprintf(hb, sizeof hb, "%.3fcm", CM(sh->h));
				xml_attr_set(bw, "svg:x", xb);
				xml_attr_set(bw, "svg:y", yb);
				xml_attr_set(bw, "svg:width", wb_);
				xml_attr_set(bw, "svg:height", hb);
				xml_close(bw);
			}
		}
		if (nanim) {
			xml_open(bw, "anim:par");
			xml_attr_set(bw, "smil:dur", "indefinite");
			xml_attr_set(bw, "smil:restart", "never");
			xml_attr_set(bw, "presentation:node-type", "timing-root");
			xml_open(bw, "anim:seq");
			xml_attr_set(bw, "smil:dur", "indefinite");
			xml_attr_set(bw, "presentation:node-type", "main-sequence");
			for (int k = 0; k < nanim; k++) {
				xml_open(bw, "anim:par");
				xml_attr_set(bw, "smil:begin", "next");
				xml_attr_set(bw, "smil:fill", "hold");
				xml_open(bw, "anim:par");
				xml_attr_set(bw, "smil:begin", "0s");
				xml_attr_set(bw, "smil:fill", "hold");
				xml_attr_set(bw, "presentation:node-type", "after-previous");
				xml_attr_set(bw, "presentation:preset-class", "entrance");
				xml_open(bw, "anim:set");
				xml_attr_set(bw, "smil:begin", "0s");
				xml_attr_set(bw, "smil:dur", "0.001s");
				xml_attr_set(bw, "smil:fill", "hold");
				xml_attr_set(bw, "smil:targetElement", anim_ids[k]);
				xml_attr_set(bw, "smil:attributeName", "visibility");
				xml_attr_set(bw, "smil:to", "visible");
				xml_close(bw);   /* anim:set */
				xml_open(bw, "anim:transitionFilter");
				xml_attr_set(bw, "smil:dur", "0.5s");
				xml_attr_set(bw, "smil:targetElement", anim_ids[k]);
				if (anim_types[k] == ANIM_FADE) { xml_attr_set(bw, "smil:type", "fade"); xml_attr_set(bw, "smil:subtype", "crossfade"); }
				else { xml_attr_set(bw, "smil:type", "slideWipe"); xml_attr_set(bw, "smil:subtype", anim_types[k] == ANIM_FLY_LEFT ? "fromLeft" : "fromBottom"); }
				xml_close(bw);   /* anim:transitionFilter */
				xml_close(bw);   /* inner anim:par */
				xml_close(bw);   /* outer anim:par */
			}
			xml_close(bw);   /* anim:seq */
			xml_close(bw);   /* anim:par (root) */
		}
		if (s->notes && s->notes[0]) {
			xml_open(bw, "presentation:notes");
			xml_open(bw, "draw:frame");
			xml_attr_set(bw, "presentation:class", "notes");
			xml_attr_set(bw, "svg:width", "0cm");
			xml_attr_set(bw, "svg:height", "0cm");
			xml_attr_set(bw, "svg:x", "0cm");
			xml_attr_set(bw, "svg:y", "0cm");
			xml_open(bw, "draw:text-box");
			const char *line = s->notes;
			for (;;) {
				const char *nl = strchr(line, '\n');
				size_t len = nl ? (size_t)(nl - line) : strlen(line);
				char *seg = malloc(len + 1);
				memcpy(seg, line, len); seg[len] = 0;
				xml_open(bw, "text:p");
				xml_text_out(bw, seg);
				xml_close(bw);
				free(seg);
				if (!nl) break;
				line = nl + 1;
			}
			xml_close(bw);   /* text-box */
			xml_close(bw);   /* frame */
			xml_close(bw);   /* presentation:notes */
		}
		xml_close(bw);   /* draw:page */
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
	    " xmlns:style=\"urn:oasis:names:tc:opendocument:xmlns:style:1.0\""
	    " xmlns:text=\"urn:oasis:names:tc:opendocument:xmlns:text:1.0\""
	    " xmlns:draw=\"urn:oasis:names:tc:opendocument:xmlns:drawing:1.0\""
	    " xmlns:fo=\"urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0\""
	    " xmlns:svg=\"urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0\""
	    " xmlns:xlink=\"http://www.w3.org/1999/xlink\""
	    " xmlns:presentation=\"urn:oasis:names:tc:opendocument:xmlns:presentation:1.0\""
	    " xmlns:smil=\"urn:oasis:names:tc:opendocument:xmlns:smil-compatible:1.0\""
	    " xmlns:anim=\"urn:oasis:names:tc:opendocument:xmlns:animation:1.0\""
	    " office:version=\"1.2\">"
	    "<office:automatic-styles>%s</office:automatic-styles>"
	    "<office:body><office:presentation>%s</office:presentation></office:body>"
	    "</office:document-content>", abody, bbody);
	free(astr);
	free(bstr);

	char stylesbuf[1024];
	int sn = snprintf(stylesbuf, sizeof stylesbuf,
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	    "<office:document-styles xmlns:office=\"urn:oasis:names:tc:opendocument:xmlns:office:1.0\""
	    " xmlns:style=\"urn:oasis:names:tc:opendocument:xmlns:style:1.0\""
	    " xmlns:fo=\"urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0\""
	    " xmlns:draw=\"urn:oasis:names:tc:opendocument:xmlns:drawing:1.0\">"
	    "<office:styles/>"
	    "<office:automatic-styles>"
	    "<style:page-layout style:name=\"PM1\"><style:page-layout-properties fo:margin-top=\"0cm\" fo:margin-bottom=\"0cm\" fo:margin-left=\"0cm\" fo:margin-right=\"0cm\""
	    " fo:page-width=\"%.3fcm\" fo:page-height=\"%.3fcm\" style:print-orientation=\"landscape\"/></style:page-layout>"
	    "<style:style style:name=\"dp0\" style:family=\"drawing-page\"/>"
	    "</office:automatic-styles>"
	    "<office:master-styles>"
	    "<style:master-page style:name=\"Default\" style:page-layout-name=\"PM1\" draw:style-name=\"dp0\"/>"
	    "</office:master-styles>"
	    "</office:document-styles>", CM(pres->page_w), CM(pres->page_h));

	const char *manifest_head =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	    "<manifest:manifest xmlns:manifest=\"urn:oasis:names:tc:opendocument:xmlns:manifest:1.0\" manifest:version=\"1.2\">"
	    "<manifest:file-entry manifest:full-path=\"/\" manifest:version=\"1.2\" manifest:media-type=\"application/vnd.oasis.opendocument.presentation\"/>"
	    "<manifest:file-entry manifest:full-path=\"content.xml\" manifest:media-type=\"text/xml\"/>"
	    "<manifest:file-entry manifest:full-path=\"styles.xml\" manifest:media-type=\"text/xml\"/>"
	    "<manifest:file-entry manifest:full-path=\"meta.xml\" manifest:media-type=\"text/xml\"/>";
	size_t manicap = strlen(manifest_head) + (size_t)img_count_total * 128 + 64;
	char *manifest = malloc(manicap);
	size_t mn = (size_t)snprintf(manifest, manicap, "%s", manifest_head);
	for (int i = 0; i < global_img; i++)
		mn += (size_t)snprintf(manifest + mn, manicap - mn,
		    "<manifest:file-entry manifest:full-path=\"Pictures/image%d.%s\" manifest:media-type=\"image/%s\"/>",
		    i + 1, img_is_png[i] ? "png" : "jpeg", img_is_png[i] ? "png" : "jpeg");
	mn += (size_t)snprintf(manifest + mn, manicap - mn, "</manifest:manifest>");

	const char *meta =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	    "<office:document-meta xmlns:office=\"urn:oasis:names:tc:opendocument:xmlns:office:1.0\">"
	    "<office:meta><meta:generator xmlns:meta=\"urn:oasis:names:tc:opendocument:xmlns:meta:1.0\">Pomelo Slides</meta:generator></office:meta>"
	    "</office:document-meta>";

	ZipWriter *zw = zip_writer_new();
	const char *mime = "application/vnd.oasis.opendocument.presentation";
	zip_writer_add(zw, "mimetype", (const unsigned char *)mime, strlen(mime), 1);
	zip_writer_add(zw, "META-INF/manifest.xml", (unsigned char *)manifest, mn, 0);
	zip_writer_add(zw, "meta.xml", (const unsigned char *)meta, strlen(meta), 0);
	zip_writer_add(zw, "content.xml", (unsigned char *)content, (size_t)n, 0);
	zip_writer_add(zw, "styles.xml", (unsigned char *)stylesbuf, (size_t)sn, 0);
	for (int i = 0; i < global_img; i++) {
		char mpath[64]; snprintf(mpath, sizeof mpath, "Pictures/image%d.%s", i + 1, img_is_png[i] ? "png" : "jpeg");
		zip_writer_add(zw, mpath, img_data[i], img_len[i], 0);
	}
	free(manifest);
	free(content);
	free(img_data); free(img_len); free(img_is_png);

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

/* ------------------------------------------------------------------ */
/* 讀取                                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
	char name[80];
	int has_fill; unsigned fill;
	int has_stroke; unsigned stroke;
	double stroke_width;
	int has_align; SAlign align;
	int has_bold, bold, has_italic, italic, has_underline, underline;
	int has_size; double size;
	int has_color; unsigned color;
	char font[64];
	int has_bg; unsigned bg;
	Transition transition;
} StyleInfo;
typedef struct { StyleInfo *s; int n; } StyleTable;

static void collect_styles(const XmlNode *n, StyleTable *t)
{
	for (; n; n = n->next) {
		if (n->tag && !strcmp(n->tag, "style:style")) {
			const char *name = xml_attr(n, "style:name");
			const char *fam = xml_attr(n, "style:family");
			if (name && fam) {
				t->s = realloc(t->s, (size_t)(t->n + 1) * sizeof(StyleInfo));
				StyleInfo *si = &t->s[t->n++];
				memset(si, 0, sizeof *si);
				snprintf(si->name, sizeof si->name, "%s", name);
				XmlNode *gp = xml_child(n, "style:graphic-properties");
				if (gp) {
					const char *fill = xml_attr(gp, "draw:fill");
					if (fill) { si->has_fill = 1; si->fill = strcmp(fill, "none") ? parse_hex_color(xml_attr(gp, "draw:fill-color"), SCOLOR_NONE) : SCOLOR_NONE; }
					const char *stroke = xml_attr(gp, "draw:stroke");
					if (stroke) { si->has_stroke = 1; si->stroke = strcmp(stroke, "none") ? parse_hex_color(xml_attr(gp, "svg:stroke-color"), SCOLOR_NONE) : SCOLOR_NONE; }
					si->stroke_width = parse_odf_len(xml_attr(gp, "svg:stroke-width"), 1.5);
				}
				XmlNode *pp = xml_child(n, "style:paragraph-properties");
				if (pp) { const char *al = xml_attr(pp, "fo:text-align"); if (al) { si->has_align = 1; si->align = !strcmp(al, "center") ? SALIGN_CENTER : !strcmp(al, "end") ? SALIGN_RIGHT : SALIGN_LEFT; } }
				XmlNode *tp = xml_child(n, "style:text-properties");
				if (tp) {
					const char *w = xml_attr(tp, "fo:font-weight"); if (w) { si->has_bold = 1; si->bold = strcmp(w, "normal") != 0; }
					const char *fs = xml_attr(tp, "fo:font-style"); if (fs) { si->has_italic = 1; si->italic = strcmp(fs, "normal") != 0; }
					const char *ul = xml_attr(tp, "style:text-underline-style"); if (ul) { si->has_underline = 1; si->underline = strcmp(ul, "none") != 0; }
					const char *sz = xml_attr(tp, "fo:font-size"); if (sz) { si->has_size = 1; si->size = parse_odf_len(sz, 24); }
					const char *col = xml_attr(tp, "fo:color"); if (col) { si->has_color = 1; si->color = parse_hex_color(col, 0x000000); }
					const char *fn = xml_attr(tp, "style:font-name"); if (!fn) fn = xml_attr(tp, "fo:font-family");
					if (fn) snprintf(si->font, sizeof si->font, "%s", fn);
				}
				XmlNode *dp = xml_child(n, "style:drawing-page-properties");
				if (dp) {
					const char *fill = xml_attr(dp, "draw:fill");
					if (fill && strcmp(fill, "none")) { si->has_bg = 1; si->bg = parse_hex_color(xml_attr(dp, "draw:fill-color"), SCOLOR_NONE); }
					const char *trans = xml_attr(dp, "smil:type");
					if (trans) {
						if (!strcmp(trans, "fade")) si->transition = TRANS_FADE;
						else if (!strcmp(trans, "barWipe")) si->transition = TRANS_WIPE;
						else if (!strcmp(trans, "pushWipe") || !strcmp(trans, "slideWipe")) si->transition = TRANS_SLIDE;
					}
				}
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

static char *extract_text(const XmlNode *frame_or_box, TextStyle *st, const StyleTable *styletab, int *got_style)
{
	size_t cap = 256, len = 0;
	char *out = malloc(cap);
	out[0] = 0;
	int first_p = 1;
	for (XmlNode *p = xml_child(frame_or_box, "text:p"); p; p = xml_next(p, "text:p")) {
		if (first_p) {
			const StyleInfo *psi = style_find(styletab, xml_attr(p, "text:style-name"));
			if (psi && psi->has_align) st->align = psi->align;
			first_p = 0;
		}
		if (len) { if (len + 2 > cap) { cap *= 2; out = realloc(out, cap); } out[len++] = '\n'; out[len] = 0; }
		for (XmlNode *sp = xml_child(p, "text:span"); sp; sp = xml_next(sp, "text:span")) {
			if (!*got_style) {
				const StyleInfo *tsi = style_find(styletab, xml_attr(sp, "text:style-name"));
				if (tsi) {
					if (tsi->has_bold) st->bold = tsi->bold;
					if (tsi->has_italic) st->italic = tsi->italic;
					if (tsi->has_underline) st->underline = tsi->underline;
					if (tsi->has_size) st->size = tsi->size;
					if (tsi->has_color) st->color = tsi->color;
					if (tsi->font[0]) snprintf(st->font, sizeof st->font, "%s", tsi->font);
				}
				*got_style = 1;
			}
			char *txt = xml_text(sp);
			size_t tl = strlen(txt);
			if (len + tl + 1 > cap) { cap = (len + tl + 1) * 2; out = realloc(out, cap); }
			memcpy(out + len, txt, tl); len += tl; out[len] = 0;
			free(txt);
		}
	}
	return out;
}

static void parse_page(Slide *slide, const XmlNode *page, const StyleTable *st, Zip *z)
{
	const StyleInfo *dpsi = style_find(st, xml_attr(page, "draw:style-name"));
	slide->bg_color = (dpsi && dpsi->has_bg) ? dpsi->bg : SCOLOR_NONE;
	slide->transition = dpsi ? dpsi->transition : TRANS_NONE;

	char shape_xml_ids[256][40]; int n_shape_ids = 0;
	for (XmlNode *n = page->children; n; n = n->next) {
		if (!n->tag) continue;
		if (!strcmp(n->tag, "presentation:notes")) {
			XmlNode *frame = xml_child(n, "draw:frame");
			XmlNode *tb = frame ? xml_child(frame, "draw:text-box") : NULL;
			if (tb) {
				size_t cap = 256, len = 0;
				char *out = malloc(cap);
				out[0] = 0;
				int first = 1;
				for (XmlNode *p = xml_child(tb, "text:p"); p; p = xml_next(p, "text:p")) {
					if (!first) { if (len + 2 > cap) { cap *= 2; out = realloc(out, cap); } out[len++] = '\n'; out[len] = 0; }
					first = 0;
					char *ptext = xml_text(p);
					size_t tl = strlen(ptext);
					if (len + tl + 1 > cap) { cap = (len + tl + 1) * 2; out = realloc(out, cap); }
					memcpy(out + len, ptext, tl); len += tl; out[len] = 0;
					free(ptext);
				}
				free(slide->notes);
				slide->notes = out;
			}
			continue;
		}
		if (!strcmp(n->tag, "draw:frame")) {
			double x = parse_odf_len(xml_attr(n, "svg:x"), 40);
			double y = parse_odf_len(xml_attr(n, "svg:y"), 40);
			double w = parse_odf_len(xml_attr(n, "svg:width"), 200);
			double h = parse_odf_len(xml_attr(n, "svg:height"), 100);
			XmlNode *img = xml_child(n, "draw:image");
			XmlNode *tb = xml_child(n, "draw:text-box");
			const char *elid = xml_attr(n, "draw:id"); if (!elid) elid = xml_attr(n, "xml:id");
			int nshape_before = slide->nshape;
			if (img) {
				const char *href = xml_attr(img, "xlink:href");
				if (!href) continue;
				size_t len;
				unsigned char *data = zip_read(z, href, &len);
				if (!data) continue;
				int is_png = sniff_is_png(data, len);
				int pw, ph;
				if (!image_dims(data, len, is_png, &pw, &ph)) { free(data); continue; }
				Shape *sh = slide_add_shape(slide, SHAPE_IMAGE);
				sh->x = x; sh->y = y; sh->w = w; sh->h = h;
				sh->img_data = data; sh->img_len = len; sh->img_is_png = is_png;
				sh->img_pw = pw; sh->img_ph = ph;
			} else if (tb) {
				TextStyle txt_st = { 0 };
				txt_st.color = 0x000000; txt_st.size = 24; txt_st.align = SALIGN_LEFT;
				int got_style = 0;
				char *text = extract_text(tb, &txt_st, st, &got_style);
				Shape *sh = slide_add_shape(slide, SHAPE_TEXT);
				free(sh->text);
				sh->text = text;
				sh->style = txt_st;
				sh->x = x; sh->y = y; sh->w = w; sh->h = h;
			}
			if (slide->nshape > nshape_before) {
				/* 物件名稱；LibreOffice 的版面配置區（presentation:class）換成慣用名稱，design_import 用來認角色 */
				Shape *nsh = &slide->shape[slide->nshape - 1];
				const char *pc = xml_attr(n, "presentation:class"), *nm = xml_attr(n, "draw:name");
				if (pc && !strcmp(pc, "title")) snprintf(nsh->tag, sizeof nsh->tag, "Title");
				else if (pc && !strcmp(pc, "subtitle")) snprintf(nsh->tag, sizeof nsh->tag, "Subtitle");
				else if (pc && !strcmp(pc, "outline")) snprintf(nsh->tag, sizeof nsh->tag, "Content");
				else if (nm) snprintf(nsh->tag, sizeof nsh->tag, "%s", nm);
			}
			if (slide->nshape > nshape_before && n_shape_ids < 256)
				snprintf(shape_xml_ids[n_shape_ids++], sizeof shape_xml_ids[0], "%s", elid ? elid : "");
		} else if (!strcmp(n->tag, "draw:rect") || !strcmp(n->tag, "draw:ellipse") || !strcmp(n->tag, "draw:circle")) {
			const StyleInfo *si = style_find(st, xml_attr(n, "draw:style-name"));
			Shape *sh = slide_add_shape(slide, strcmp(n->tag, "draw:rect") ? SHAPE_OVAL : SHAPE_RECT);
			sh->x = parse_odf_len(xml_attr(n, "svg:x"), 40);
			sh->y = parse_odf_len(xml_attr(n, "svg:y"), 40);
			sh->w = parse_odf_len(xml_attr(n, "svg:width"), 200);
			sh->h = parse_odf_len(xml_attr(n, "svg:height"), 100);
			sh->fill_color = (si && si->has_fill) ? si->fill : SCOLOR_NONE;
			sh->line_color = (si && si->has_stroke) ? si->stroke : SCOLOR_NONE;
			sh->line_width = si ? si->stroke_width : 1.5;
			if (n_shape_ids < 256) {
				const char *elid = xml_attr(n, "draw:id"); if (!elid) elid = xml_attr(n, "xml:id");
				snprintf(shape_xml_ids[n_shape_ids++], sizeof shape_xml_ids[0], "%s", elid ? elid : "");
			}
		} else if (!strcmp(n->tag, "draw:custom-shape")) {
			/* LibreOffice 把 PowerPoint 來的 prstGeom 形狀（含文字方塊，因為文字方塊也是
			 * prst="rect"）都轉成 draw:custom-shape，不是單純的 draw:frame／draw:rect／
			 * draw:ellipse；要從 draw:enhanced-geometry 的 draw:type 判斷橢圓還矩形，
			 * 有沒有文字內容判斷是不是文字方塊（跟 pptx.c 的 parse_sp 用同一招）。 */
			const StyleInfo *si = style_find(st, xml_attr(n, "draw:style-name"));
			double x = parse_odf_len(xml_attr(n, "svg:x"), 40);
			double y = parse_odf_len(xml_attr(n, "svg:y"), 40);
			double w = parse_odf_len(xml_attr(n, "svg:width"), 200);
			double h = parse_odf_len(xml_attr(n, "svg:height"), 100);
			TextStyle txt_st = { 0 };
			txt_st.color = 0x000000; txt_st.size = 24; txt_st.align = SALIGN_LEFT;
			int got_style = 0;
			char *text = extract_text(n, &txt_st, st, &got_style);
			XmlNode *geom = xml_child(n, "draw:enhanced-geometry");
			const char *gtype = geom ? xml_attr(geom, "draw:type") : NULL;
			int is_ellipse = gtype && strstr(gtype, "ellipse");

			Shape *sh;
			if (text[0]) {
				sh = slide_add_shape(slide, SHAPE_TEXT);
				free(sh->text);
				sh->text = text;
				sh->style = txt_st;
			} else {
				free(text);
				sh = slide_add_shape(slide, is_ellipse ? SHAPE_OVAL : SHAPE_RECT);
				sh->fill_color = (si && si->has_fill) ? si->fill : SCOLOR_NONE;
				sh->line_color = (si && si->has_stroke) ? si->stroke : SCOLOR_NONE;
				sh->line_width = si ? si->stroke_width : 1.5;
			}
			sh->x = x; sh->y = y; sh->w = w; sh->h = h;
			if (n_shape_ids < 256) {
				const char *elid = xml_attr(n, "draw:id"); if (!elid) elid = xml_attr(n, "xml:id");
				snprintf(shape_xml_ids[n_shape_ids++], sizeof shape_xml_ids[0], "%s", elid ? elid : "");
			}
		} else if (!strcmp(n->tag, "draw:line")) {
			const StyleInfo *si = style_find(st, xml_attr(n, "draw:style-name"));
			double x1 = parse_odf_len(xml_attr(n, "svg:x1"), 40), y1 = parse_odf_len(xml_attr(n, "svg:y1"), 40);
			double x2 = parse_odf_len(xml_attr(n, "svg:x2"), 140), y2 = parse_odf_len(xml_attr(n, "svg:y2"), 140);
			Shape *sh = slide_add_shape(slide, SHAPE_LINE);
			sh->x = fmin(x1, x2); sh->y = fmin(y1, y2);
			sh->w = fabs(x2 - x1); sh->h = fabs(y2 - y1);
			sh->line_color = (si && si->has_stroke) ? si->stroke : 0x000000;
			sh->line_width = si ? si->stroke_width : 1.5;
			sh->fill_color = SCOLOR_NONE;
			if (n_shape_ids < 256) {
				const char *elid = xml_attr(n, "draw:id"); if (!elid) elid = xml_attr(n, "xml:id");
				snprintf(shape_xml_ids[n_shape_ids++], sizeof shape_xml_ids[0], "%s", elid ? elid : "");
			}
		}
	}

	for (XmlNode *n = page->children; n; n = n->next) {
		if (!n->tag || strcmp(n->tag, "anim:par")) continue;
		const XmlNode *stack[64]; int sp = 0;
		stack[sp++] = n;
		while (sp) {
			const XmlNode *cur = stack[--sp];
			for (const XmlNode *c = cur->children; c; c = c->next) {
				if (c->tag && !strcmp(c->tag, "anim:transitionFilter")) {
					const char *tgt = xml_attr(c, "smil:targetElement");
					const char *type = xml_attr(c, "smil:type");
					const char *subtype = xml_attr(c, "smil:subtype");
					if (tgt && type) {
						ShapeAnim a = !strcmp(type, "fade") ? ANIM_FADE
						    : (!strcmp(type, "slideWipe") || !strcmp(type, "barWipe") || !strcmp(type, "pushWipe"))
						        ? (subtype && strstr(subtype, "Bottom") ? ANIM_FLY_BOTTOM : ANIM_FLY_LEFT) : ANIM_NONE;
						if (a != ANIM_NONE) for (int k = 0; k < n_shape_ids; k++) if (!strcmp(shape_xml_ids[k], tgt)) { slide->shape[k].anim = a; break; }
					}
				}
				if (c->tag && sp < 64) stack[sp++] = c;
			}
		}
	}
}

Presentation *odp_read(const char *path)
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

	Presentation *pres = calloc(1, sizeof *pres);
	pres->page_w = 960; pres->page_h = 540;
	if (sroot) {
		XmlNode *ms = xml_child(sroot, "office:master-styles");
		XmlNode *mp = ms ? xml_child(ms, "style:master-page") : NULL;
		const char *lname = mp ? xml_attr(mp, "style:page-layout-name") : NULL;
		XmlNode *aut = xml_child(sroot, "office:automatic-styles");
		for (XmlNode *pl = aut ? xml_child(aut, "style:page-layout") : NULL; pl; pl = xml_next(pl, "style:page-layout")) {
			const char *nm = xml_attr(pl, "style:name");
			if (lname && nm && !strcmp(nm, lname)) {
				XmlNode *plp = xml_child(pl, "style:page-layout-properties");
				if (plp) {
					pres->page_w = parse_odf_len(xml_attr(plp, "fo:page-width"), 960);
					pres->page_h = parse_odf_len(xml_attr(plp, "fo:page-height"), 540);
				}
			}
		}
	}

	XmlNode *body = xml_child(croot, "office:body");
	XmlNode *op = body ? xml_child(body, "office:presentation") : NULL;
	int cap0 = 4;
	pres->slide = malloc((size_t)cap0 * sizeof(Slide));
	pres->slidecap = cap0;
	if (op) {
		for (XmlNode *page = xml_child(op, "draw:page"); page; page = xml_next(page, "draw:page")) {
			if (pres->nslide >= pres->slidecap) { pres->slidecap *= 2; pres->slide = realloc(pres->slide, (size_t)pres->slidecap * sizeof(Slide)); }
			Slide *slide = &pres->slide[pres->nslide++];
			slide_init(slide);
			parse_page(slide, page, &st, z);
		}
	}

	free(st.s);
	xml_free(croot);
	if (sroot) xml_free(sroot);
	zip_close(z);
	if (pres->nslide == 0) { pres_free(pres); return pres_new(); }
	return pres;
}
