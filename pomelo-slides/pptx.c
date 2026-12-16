/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pptx.c — 見 pptx.h */
#define _GNU_SOURCE
#include "pptx.h"
#include "zip.h"
#include "xml.h"
#include <cairo/cairo.h>
#include <pomelo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EMU(pt) ((long long)((pt) * 12700.0 + 0.5))
#define PTF(emu) ((double)(emu) / 12700.0)

/* ------------------------------------------------------------------ */
/* 圖片尺寸：只用來量出像素尺寸，只認 PNG／JPEG（跟 pomelo-writer 的 docx.c 同一招） */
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

/* ------------------------------------------------------------------ */
/* 關係檔（.rels）：rId -> Target                                          */
/* ------------------------------------------------------------------ */

typedef struct { char id[16]; char target[256]; } Rel;
typedef struct { Rel *r; int n; } Rels;

static Rels *rels_parse(const unsigned char *data, size_t len)
{
	Rels *rs = calloc(1, sizeof *rs);
	if (!data) return rs;
	XmlNode *root = xml_parse((const char *)data, len);
	if (!root) return rs;
	for (XmlNode *n = xml_child(root, "Relationship"); n; n = xml_next(n, "Relationship")) {
		const char *id = xml_attr(n, "Id"), *tgt = xml_attr(n, "Target");
		if (!id || !tgt) continue;
		rs->r = realloc(rs->r, (size_t)(rs->n + 1) * sizeof(Rel));
		snprintf(rs->r[rs->n].id, sizeof rs->r[0].id, "%s", id);
		snprintf(rs->r[rs->n].target, sizeof rs->r[0].target, "%s", tgt);
		rs->n++;
	}
	xml_free(root);
	return rs;
}
static const char *rels_target(const Rels *rs, const char *id) { for (int i = 0; i < rs->n; i++) if (!strcmp(rs->r[i].id, id)) return rs->r[i].target; return NULL; }
static void rels_free(Rels *rs) { if (rs) { free(rs->r); free(rs); } }

/* 把 Target（相對於某個資料夾）併成絕對路徑（相對於 zip 根目錄），處理 "../" */
static void resolve_path(const char *base_dir, const char *target, char *out, size_t n)
{
	if (target[0] == '/') { snprintf(out, n, "%s", target + 1); return; }
	char buf[512];
	snprintf(buf, sizeof buf, "%s/%s", base_dir, target);
	char parts[64][128];
	int np = 0;
	char *tok = strtok(buf, "/");
	while (tok) {
		if (!strcmp(tok, "..")) { if (np) np--; }
		else if (strcmp(tok, ".")) { if (np < 64) snprintf(parts[np++], sizeof parts[0], "%s", tok); }
		tok = strtok(NULL, "/");
	}
	out[0] = 0;
	size_t len = 0;
	for (int i = 0; i < np; i++) len += (size_t)snprintf(out + len, n - len, "%s%s", i ? "/" : "", parts[i]);
}

/* ------------------------------------------------------------------ */
/* 寫入                                                                 */
/* ------------------------------------------------------------------ */

static const char *THEME1_XML =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<a:theme xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\" name=\"Pomelo\">"
    "<a:themeElements>"
    "<a:clrScheme name=\"Pomelo\">"
    "<a:dk1><a:sysClr val=\"windowText\" lastClr=\"000000\"/></a:dk1>"
    "<a:lt1><a:sysClr val=\"window\" lastClr=\"FFFFFF\"/></a:lt1>"
    "<a:dk2><a:srgbClr val=\"2C3E50\"/></a:dk2>"
    "<a:lt2><a:srgbClr val=\"EEEEEE\"/></a:lt2>"
    "<a:accent1><a:srgbClr val=\"4A90D9\"/></a:accent1>"
    "<a:accent2><a:srgbClr val=\"34C759\"/></a:accent2>"
    "<a:accent3><a:srgbClr val=\"FF9500\"/></a:accent3>"
    "<a:accent4><a:srgbClr val=\"FFCC00\"/></a:accent4>"
    "<a:accent5><a:srgbClr val=\"AF52DE\"/></a:accent5>"
    "<a:accent6><a:srgbClr val=\"D70015\"/></a:accent6>"
    "<a:hlink><a:srgbClr val=\"0A84FF\"/></a:hlink>"
    "<a:folHlink><a:srgbClr val=\"5E5CE6\"/></a:folHlink>"
    "</a:clrScheme>"
    "<a:fontScheme name=\"Pomelo\">"
    "<a:majorFont><a:latin typeface=\"Noto Sans CJK TC\"/></a:majorFont>"
    "<a:minorFont><a:latin typeface=\"Noto Sans CJK TC\"/></a:minorFont>"
    "</a:fontScheme>"
    "<a:fmtScheme name=\"Pomelo\">"
    "<a:fillStyleLst><a:solidFill><a:schemeClr val=\"accent1\"/></a:solidFill><a:solidFill><a:schemeClr val=\"accent1\"/></a:solidFill><a:solidFill><a:schemeClr val=\"accent1\"/></a:solidFill></a:fillStyleLst>"
    "<a:lnStyleLst><a:ln><a:solidFill><a:schemeClr val=\"tx1\"/></a:solidFill></a:ln><a:ln><a:solidFill><a:schemeClr val=\"tx1\"/></a:solidFill></a:ln><a:ln><a:solidFill><a:schemeClr val=\"tx1\"/></a:solidFill></a:ln></a:lnStyleLst>"
    "<a:effectStyleLst><a:effectStyle><a:effectLst/></a:effectStyle><a:effectStyle><a:effectLst/></a:effectStyle><a:effectStyle><a:effectLst/></a:effectStyle></a:effectStyleLst>"
    "<a:bgFillStyleLst><a:solidFill><a:schemeClr val=\"lt1\"/></a:solidFill><a:solidFill><a:schemeClr val=\"lt1\"/></a:solidFill><a:solidFill><a:schemeClr val=\"lt1\"/></a:solidFill></a:bgFillStyleLst>"
    "</a:fmtScheme>"
    "</a:themeElements>"
    "</a:theme>";

static const char *SLIDE_MASTER_XML =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<p:sldMaster xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\""
    " xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\""
    " xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\">"
    "<p:cSld><p:bg><p:bgPr><a:solidFill><a:schemeClr val=\"lt1\"/></a:solidFill><a:effectLst/></p:bgPr></p:bg>"
    "<p:spTree><p:nvGrpSpPr><p:cNvPr id=\"1\" name=\"\"/><p:cNvGrpSpPr/><p:nvPr/></p:nvGrpSpPr><p:grpSpPr/></p:spTree></p:cSld>"
    "<p:clrMap bg1=\"lt1\" tx1=\"dk1\" bg2=\"lt2\" tx2=\"dk2\" accent1=\"accent1\" accent2=\"accent2\" accent3=\"accent3\""
    " accent4=\"accent4\" accent5=\"accent5\" accent6=\"accent6\" hlink=\"hlink\" folHlink=\"folHlink\"/>"
    "<p:sldLayoutIdLst><p:sldLayoutId id=\"2147483649\" r:id=\"rId1\"/></p:sldLayoutIdLst>"
    "</p:sldMaster>";

static const char *SLIDE_MASTER_RELS =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
    "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/slideLayout\" Target=\"../slideLayouts/slideLayout1.xml\"/>"
    "<Relationship Id=\"rId2\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/theme\" Target=\"../theme/theme1.xml\"/>"
    "</Relationships>";

static const char *SLIDE_LAYOUT_XML =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<p:sldLayout xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\""
    " xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\""
    " xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\" type=\"blank\" preserve=\"1\">"
    "<p:cSld name=\"Pomelo\">"
    "<p:spTree><p:nvGrpSpPr><p:cNvPr id=\"1\" name=\"\"/><p:cNvGrpSpPr/><p:nvPr/></p:nvGrpSpPr><p:grpSpPr/></p:spTree></p:cSld>"
    "<p:clrMapOvr><a:masterClrMapping/></p:clrMapOvr>"
    "</p:sldLayout>";

static const char *SLIDE_LAYOUT_RELS =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
    "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/slideMaster\" Target=\"../slideMasters/slideMaster1.xml\"/>"
    "</Relationships>";

/* 備忘稿母片：跟投影片母片一樣，PowerPoint 開 notesSlide 之前一定要有這個存在才合法 */
static const char *NOTES_MASTER_XML =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<p:notesMaster xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\""
    " xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\""
    " xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\">"
    "<p:cSld><p:bg><p:bgPr><a:solidFill><a:schemeClr val=\"lt1\"/></a:solidFill><a:effectLst/></p:bgPr></p:bg>"
    "<p:spTree><p:nvGrpSpPr><p:cNvPr id=\"1\" name=\"\"/><p:cNvGrpSpPr/><p:nvPr/></p:nvGrpSpPr><p:grpSpPr/></p:spTree></p:cSld>"
    "<p:clrMap bg1=\"lt1\" tx1=\"dk1\" bg2=\"lt2\" tx2=\"dk2\" accent1=\"accent1\" accent2=\"accent2\" accent3=\"accent3\""
    " accent4=\"accent4\" accent5=\"accent5\" accent6=\"accent6\" hlink=\"hlink\" folHlink=\"folHlink\"/>"
    "</p:notesMaster>";

static const char *NOTES_MASTER_RELS =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
    "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/theme\" Target=\"../theme/theme1.xml\"/>"
    "</Relationships>";

static void write_text_body(XmlWriter *w, const Shape *sh)
{
	xml_open(w, "p:txBody");
	/* 邊距 0：PowerPoint 預設左右 0.1 吋，不寫的話文字位置、折行都跟 Pomelo 畫的不一樣 */
	xml_open(w, "a:bodyPr"); xml_attr_set(w, "wrap", "square");
	xml_attr_set(w, "lIns", "0"); xml_attr_set(w, "tIns", "0"); xml_attr_set(w, "rIns", "0"); xml_attr_set(w, "bIns", "0");
	xml_close(w);
	xml_open(w, "a:lstStyle"); xml_close(w);
	const char *algn = sh->style.align == SALIGN_CENTER ? "ctr" : sh->style.align == SALIGN_RIGHT ? "r" : "l";
	const char *text = sh->text ? sh->text : "";
	const char *line = text;
	for (;;) {
		const char *nl = strchr(line, '\n');
		size_t len = nl ? (size_t)(nl - line) : strlen(line);
		xml_open(w, "a:p");
		xml_open(w, "a:pPr"); xml_attr_set(w, "algn", algn); xml_close(w);
		if (len) {
			xml_open(w, "a:r");
			xml_open(w, "a:rPr");
			char buf[32];
			snprintf(buf, sizeof buf, "%d", (int)(sh->style.size * 100 + 0.5));
			xml_attr_set(w, "lang", "zh-TW");
			xml_attr_set(w, "sz", buf);
			if (sh->style.bold) xml_attr_set(w, "b", "1");
			if (sh->style.italic) xml_attr_set(w, "i", "1");
			if (sh->style.underline) xml_attr_set(w, "u", "sng");
			xml_open(w, "a:solidFill");
			xml_open(w, "a:srgbClr");
			char hex[8]; snprintf(hex, sizeof hex, "%06X", sh->style.color & 0xffffff);
			xml_attr_set(w, "val", hex);
			xml_close(w);   /* srgbClr */
			xml_close(w);   /* solidFill */
			if (sh->style.font[0]) {
				xml_open(w, "a:latin"); xml_attr_set(w, "typeface", sh->style.font); xml_close(w);
				xml_open(w, "a:ea"); xml_attr_set(w, "typeface", sh->style.font); xml_close(w);   /* 中日韓文字用的字型 */
			}
			xml_close(w);   /* rPr */
			char *esc = malloc(len * 6 + 1);
			memcpy(esc, line, len);
			esc[len] = 0;
			xml_open(w, "a:t");
			xml_text_out(w, esc);
			xml_close(w);
			free(esc);
			xml_close(w);   /* a:r */
		}
		xml_close(w);   /* a:p */
		if (!nl) break;
		line = nl + 1;
	}
	xml_close(w);   /* txBody */
}

static void write_shape(XmlWriter *w, const Shape *sh, int id)
{
	xml_open(w, "p:sp");
	xml_open(w, "p:nvSpPr");
	xml_open(w, "p:cNvPr");
	char idbuf[16]; snprintf(idbuf, sizeof idbuf, "%d", id);
	xml_attr_set(w, "id", idbuf);
	/* 標題／副標題／內文用 PowerPoint 慣用的名稱，Pomelo 讀回來才知道角色（design_import） */
	char nm[64];
	if (sh->role == ROLE_TITLE) snprintf(nm, sizeof nm, "Title %d", id);
	else if (sh->role == ROLE_SUBTITLE) snprintf(nm, sizeof nm, "Subtitle %d", id);
	else if (sh->role == ROLE_BODY) snprintf(nm, sizeof nm, "Content %d", id);
	else if (sh->tag[0]) snprintf(nm, sizeof nm, "%s", sh->tag);
	else snprintf(nm, sizeof nm, "%s %d", sh->kind == SHAPE_TEXT ? "TextBox" : "Shape", id);
	xml_attr_set(w, "name", nm);
	xml_close(w);   /* cNvPr */
	xml_open(w, "p:cNvSpPr");
	if (sh->kind == SHAPE_TEXT) xml_attr_set(w, "txBox", "1");
	xml_close(w);
	xml_open(w, "p:nvPr"); xml_close(w);
	xml_close(w);   /* nvSpPr */

	xml_open(w, "p:spPr");
	xml_open(w, "a:xfrm");
	xml_open(w, "a:off");
	char xb[24], yb[24], cxb[24], cyb[24];
	snprintf(xb, sizeof xb, "%lld", EMU(sh->x));
	snprintf(yb, sizeof yb, "%lld", EMU(sh->y));
	xml_attr_set(w, "x", xb);
	xml_attr_set(w, "y", yb);
	xml_close(w);   /* off */
	xml_open(w, "a:ext");
	snprintf(cxb, sizeof cxb, "%lld", EMU(sh->w));
	snprintf(cyb, sizeof cyb, "%lld", EMU(sh->h));
	xml_attr_set(w, "cx", cxb);
	xml_attr_set(w, "cy", cyb);
	xml_close(w);   /* ext */
	xml_close(w);   /* xfrm */
	xml_open(w, "a:prstGeom");
	xml_attr_set(w, "prst", sh->kind == SHAPE_OVAL ? "ellipse" : sh->kind == SHAPE_LINE ? "line" : "rect");
	xml_open(w, "a:avLst"); xml_close(w);
	xml_close(w);   /* prstGeom */
	if (sh->kind != SHAPE_TEXT && sh->fill_color != SCOLOR_NONE) {
		xml_open(w, "a:solidFill");
		xml_open(w, "a:srgbClr");
		char hex[8]; snprintf(hex, sizeof hex, "%06X", sh->fill_color & 0xffffff);
		xml_attr_set(w, "val", hex);
		xml_close(w);
		xml_close(w);
	} else if (sh->kind != SHAPE_TEXT) {
		xml_open(w, "a:noFill"); xml_close(w);
	}
	if (sh->line_color != SCOLOR_NONE) {
		xml_open(w, "a:ln");
		char lw[24]; snprintf(lw, sizeof lw, "%lld", EMU(sh->line_width));
		xml_attr_set(w, "w", lw);
		xml_open(w, "a:solidFill");
		xml_open(w, "a:srgbClr");
		char hex[8]; snprintf(hex, sizeof hex, "%06X", sh->line_color & 0xffffff);
		xml_attr_set(w, "val", hex);
		xml_close(w);
		xml_close(w);
		xml_close(w);   /* ln */
	}
	xml_close(w);   /* spPr */

	if (sh->kind == SHAPE_TEXT) write_text_body(w, sh);
	xml_close(w);   /* sp */
}

static void write_pic(XmlWriter *w, const Shape *sh, int rid, int id)
{
	xml_open(w, "p:pic");
	xml_open(w, "p:nvPicPr");
	xml_open(w, "p:cNvPr");
	char idbuf[16]; snprintf(idbuf, sizeof idbuf, "%d", id);
	xml_attr_set(w, "id", idbuf);
	char nm[64];
	if (sh->tag[0]) snprintf(nm, sizeof nm, "%s", sh->tag); else snprintf(nm, sizeof nm, "Picture %d", id);
	xml_attr_set(w, "name", nm);
	xml_close(w);
	xml_open(w, "p:cNvPicPr"); xml_close(w);
	xml_open(w, "p:nvPr"); xml_close(w);
	xml_close(w);   /* nvPicPr */
	xml_open(w, "p:blipFill");
	xml_open(w, "a:blip");
	char ridbuf[16]; snprintf(ridbuf, sizeof ridbuf, "rId%d", rid);
	xml_attr_set(w, "r:embed", ridbuf);
	xml_close(w);
	xml_open(w, "a:stretch"); xml_open(w, "a:fillRect"); xml_close(w); xml_close(w);
	xml_close(w);   /* blipFill */
	xml_open(w, "p:spPr");
	xml_open(w, "a:xfrm");
	xml_open(w, "a:off");
	char xb[24], yb[24], cxb[24], cyb[24];
	snprintf(xb, sizeof xb, "%lld", EMU(sh->x));
	snprintf(yb, sizeof yb, "%lld", EMU(sh->y));
	xml_attr_set(w, "x", xb);
	xml_attr_set(w, "y", yb);
	xml_close(w);
	xml_open(w, "a:ext");
	snprintf(cxb, sizeof cxb, "%lld", EMU(sh->w));
	snprintf(cyb, sizeof cyb, "%lld", EMU(sh->h));
	xml_attr_set(w, "cx", cxb);
	xml_attr_set(w, "cy", cyb);
	xml_close(w);
	xml_close(w);   /* xfrm */
	xml_open(w, "a:prstGeom");
	xml_attr_set(w, "prst", "rect");
	xml_open(w, "a:avLst"); xml_close(w);
	xml_close(w);
	xml_close(w);   /* spPr */
	xml_close(w);   /* pic */
}

/* 物件進場動畫：PowerPoint 的 <p:timing> 巢狀結構很繁瑣，這裡用能撐起合法結構的最小版本——
 * 一個 mainSeq，底下每個要做動畫的物件各自一個 par，cond delay 都是 0（投影片出現時一起播放，
 * 不是依點擊逐一播放）。淡入用 animEffect filter="fade"；飛入用 SMIL 標準的 slide 轉場
 * filter="slide(fromLeft|fromBottom)" 代替 PowerPoint 專屬的「飛入」效果（兩者都是方向性滑入，
 * 視覺相近，但用的是 OOXML／SMIL 都認得的標準轉場，相容性比較有把握）。 */
static void write_timing(XmlWriter *w, const int *ids, const int *types, int n)
{
	static int seq;
	xml_open(w, "p:timing");
	xml_open(w, "p:tnLst");
	xml_open(w, "p:par");
	char idbuf[16];
	xml_open(w, "p:cTn"); snprintf(idbuf, sizeof idbuf, "%d", ++seq); xml_attr_set(w, "id", idbuf);
	xml_attr_set(w, "dur", "indefinite"); xml_attr_set(w, "restart", "never"); xml_attr_set(w, "nodeType", "tmRoot");
	xml_open(w, "p:childTnLst");
	xml_open(w, "p:seq"); xml_attr_set(w, "concurrent", "1"); xml_attr_set(w, "nextAc", "seek");
	xml_open(w, "p:cTn"); snprintf(idbuf, sizeof idbuf, "%d", ++seq); xml_attr_set(w, "id", idbuf);
	xml_attr_set(w, "dur", "indefinite"); xml_attr_set(w, "nodeType", "mainSeq");
	xml_open(w, "p:childTnLst");
	for (int i = 0; i < n; i++) {
		xml_open(w, "p:par");
		xml_open(w, "p:cTn"); snprintf(idbuf, sizeof idbuf, "%d", ++seq); xml_attr_set(w, "id", idbuf); xml_attr_set(w, "fill", "hold");
		xml_open(w, "p:stCondLst"); xml_open(w, "p:cond"); xml_attr_set(w, "delay", "0"); xml_close(w); xml_close(w);
		xml_open(w, "p:childTnLst");
		xml_open(w, "p:par");
		xml_open(w, "p:cTn"); snprintf(idbuf, sizeof idbuf, "%d", ++seq); xml_attr_set(w, "id", idbuf);
		xml_attr_set(w, "presetClass", "entr"); xml_attr_set(w, "fill", "hold"); xml_attr_set(w, "grpId", "0"); xml_attr_set(w, "nodeType", "afterEffect");
		xml_open(w, "p:stCondLst"); xml_open(w, "p:cond"); xml_attr_set(w, "delay", "0"); xml_close(w); xml_close(w);
		xml_open(w, "p:childTnLst");
		xml_open(w, "p:set");
		xml_open(w, "p:cBhvr");
		xml_open(w, "p:cTn"); snprintf(idbuf, sizeof idbuf, "%d", ++seq); xml_attr_set(w, "id", idbuf); xml_attr_set(w, "dur", "1"); xml_attr_set(w, "fill", "hold");
		xml_open(w, "p:stCondLst"); xml_open(w, "p:cond"); xml_attr_set(w, "delay", "0"); xml_close(w); xml_close(w);
		xml_close(w);   /* cTn */
		xml_open(w, "p:tgtEl"); xml_open(w, "p:spTgt"); char sidbuf[16]; snprintf(sidbuf, sizeof sidbuf, "%d", ids[i]); xml_attr_set(w, "spid", sidbuf); xml_close(w); xml_close(w);
		xml_open(w, "p:attrNameLst"); xml_open(w, "p:attrName"); xml_text_out(w, "style.visibility"); xml_close(w); xml_close(w);
		xml_close(w);   /* cBhvr */
		xml_open(w, "p:to"); xml_open(w, "p:strVal"); xml_attr_set(w, "val", "visible"); xml_close(w); xml_close(w);
		xml_close(w);   /* set */
		xml_open(w, "p:animEffect");
		xml_attr_set(w, "transition", "in");
		xml_attr_set(w, "filter", types[i] == ANIM_FADE ? "fade" : types[i] == ANIM_FLY_LEFT ? "slide(fromLeft)" : "slide(fromBottom)");
		xml_open(w, "p:cBhvr");
		xml_open(w, "p:cTn"); snprintf(idbuf, sizeof idbuf, "%d", ++seq); xml_attr_set(w, "id", idbuf); xml_attr_set(w, "dur", "500"); xml_close(w);
		xml_open(w, "p:tgtEl"); xml_open(w, "p:spTgt"); xml_attr_set(w, "spid", sidbuf); xml_close(w); xml_close(w);
		xml_close(w);   /* cBhvr */
		xml_close(w);   /* animEffect */
		xml_close(w);   /* childTnLst (inner) */
		xml_close(w);   /* cTn (effect) */
		xml_close(w);   /* par (effect) */
		xml_close(w);   /* childTnLst */
		xml_close(w);   /* cTn (shape par) */
		xml_close(w);   /* par (shape) */
	}
	xml_close(w);   /* childTnLst (mainSeq) */
	xml_close(w);   /* cTn (mainSeq) */
	xml_close(w);   /* seq */
	xml_close(w);   /* childTnLst (root) */
	xml_close(w);   /* cTn (root) */
	xml_close(w);   /* par (root) */
	xml_close(w);   /* tnLst */
	xml_close(w);   /* timing */
}

int pptx_write(const Presentation *pres, const char *path)
{
	ZipWriter *zw = zip_writer_new();
	int nslide = pres->nslide;

	/* ---- 每張投影片：內容、關係檔、媒體檔 ---- */
	int has_png = 0, has_jpeg = 0;
	/* 同一張圖（設計主題的背景、重複插入的圖片）只存一份 */
	const Shape **media = NULL;
	int nmedia = 0, capmedia = 0;
	int any_notes = 0;
	for (int si = 0; si < nslide; si++) {
		const Slide *s = &pres->slide[si];
		XmlWriter *sw = xml_writer_new();
		xml_open(sw, "p:sld");
		xml_attr_set(sw, "xmlns:a", "http://schemas.openxmlformats.org/drawingml/2006/main");
		xml_attr_set(sw, "xmlns:r", "http://schemas.openxmlformats.org/officeDocument/2006/relationships");
		xml_attr_set(sw, "xmlns:p", "http://schemas.openxmlformats.org/presentationml/2006/main");
		xml_open(sw, "p:cSld");
		if (s->bg_color != SCOLOR_NONE) {
			xml_open(sw, "p:bg");
			xml_open(sw, "p:bgPr");
			xml_open(sw, "a:solidFill");
			xml_open(sw, "a:srgbClr");
			char hex[8]; snprintf(hex, sizeof hex, "%06X", s->bg_color & 0xffffff);
			xml_attr_set(sw, "val", hex);
			xml_close(sw);
			xml_close(sw);
			xml_open(sw, "a:effectLst"); xml_close(sw);
			xml_close(sw);   /* bgPr */
			xml_close(sw);   /* bg */
		}
		xml_open(sw, "p:spTree");
		xml_open(sw, "p:nvGrpSpPr");
		xml_open(sw, "p:cNvPr"); xml_attr_set(sw, "id", "1"); xml_attr_set(sw, "name", ""); xml_close(sw);
		xml_open(sw, "p:cNvGrpSpPr"); xml_close(sw);
		xml_open(sw, "p:nvPr"); xml_close(sw);
		xml_close(sw);   /* nvGrpSpPr */
		xml_open(sw, "p:grpSpPr"); xml_close(sw);

		XmlWriter *relw = xml_writer_new();
		xml_open(relw, "Relationships");
		xml_attr_set(relw, "xmlns", "http://schemas.openxmlformats.org/package/2006/relationships");
		int shape_id = 2, nimg = 0;
		int anim_ids[256], anim_types[256], nanim = 0;
		for (int j = 0; j < s->nshape; j++) {
			const Shape *sh = &s->shape[j];
			int this_id = shape_id;
			if (sh->kind == SHAPE_IMAGE) {
				nimg++;
				int is_png = sh->img_is_png;
				if (is_png) has_png = 1; else has_jpeg = 1;
				int mi;
				for (mi = 0; mi < nmedia; mi++)
					if (media[mi]->img_len == sh->img_len && media[mi]->img_is_png == is_png && !memcmp(media[mi]->img_data, sh->img_data, sh->img_len)) break;
				int fresh = mi == nmedia;
				if (fresh) {
					if (nmedia == capmedia) { capmedia = capmedia ? capmedia * 2 : 16; media = realloc(media, (size_t)capmedia * sizeof *media); }
					media[nmedia++] = sh;
				}
				int img_no = mi + 1;
				write_pic(sw, sh, nimg, shape_id++);
				xml_open(relw, "Relationship");
				char ridbuf[16]; snprintf(ridbuf, sizeof ridbuf, "rId%d", nimg);
				xml_attr_set(relw, "Id", ridbuf);
				xml_attr_set(relw, "Type", "http://schemas.openxmlformats.org/officeDocument/2006/relationships/image");
				char tgt[64]; snprintf(tgt, sizeof tgt, "../media/image%d.%s", img_no, is_png ? "png" : "jpeg");
				xml_attr_set(relw, "Target", tgt);
				xml_close(relw);
				if (fresh) {
					char mediapath[64]; snprintf(mediapath, sizeof mediapath, "ppt/media/image%d.%s", img_no, is_png ? "png" : "jpeg");
					zip_writer_add(zw, mediapath, sh->img_data, sh->img_len, 0);
				}
			} else {
				write_shape(sw, sh, shape_id++);
			}
			if (sh->anim != ANIM_NONE && nanim < 256) { anim_ids[nanim] = this_id; anim_types[nanim] = sh->anim; nanim++; }
		}
		xml_close(sw);   /* spTree */
		xml_close(sw);   /* cSld */
		if (s->transition != TRANS_NONE) {
			xml_open(sw, "p:transition");
			xml_attr_set(sw, "spd", "med");
			if (s->transition == TRANS_FADE) { xml_open(sw, "p:fade"); xml_close(sw); }
			else if (s->transition == TRANS_SLIDE) { xml_open(sw, "p:push"); xml_attr_set(sw, "dir", "l"); xml_close(sw); }
			else if (s->transition == TRANS_WIPE) { xml_open(sw, "p:wipe"); xml_close(sw); }
			xml_close(sw);   /* transition */
		}
		xml_open(sw, "p:clrMapOvr");
		xml_open(sw, "a:masterClrMapping");
		xml_close(sw);
		xml_close(sw);   /* clrMapOvr */
		if (nanim) write_timing(sw, anim_ids, anim_types, nanim);
		xml_close(sw);   /* sld */

		int has_notes = s->notes && s->notes[0];
		if (has_notes) {
			xml_open(relw, "Relationship");
			xml_attr_set(relw, "Id", "rIdNotes");
			xml_attr_set(relw, "Type", "http://schemas.openxmlformats.org/officeDocument/2006/relationships/notesSlide");
			char ntgt[64]; snprintf(ntgt, sizeof ntgt, "../notesSlides/notesSlide%d.xml", si + 1);
			xml_attr_set(relw, "Target", ntgt);
			xml_close(relw);
		}
		xml_close(relw);   /* Relationships */

		size_t slen, rlen;
		char *sxml = xml_writer_finish(sw, &slen);
		char *rxml = xml_writer_finish(relw, &rlen);
		xml_writer_free(sw);
		xml_writer_free(relw);
		char slidepath[64], relpath[64];
		snprintf(slidepath, sizeof slidepath, "ppt/slides/slide%d.xml", si + 1);
		snprintf(relpath, sizeof relpath, "ppt/slides/_rels/slide%d.xml.rels", si + 1);
		zip_writer_add(zw, slidepath, (unsigned char *)sxml, slen, 0);
		zip_writer_add(zw, relpath, (unsigned char *)rxml, rlen, 0);
		free(sxml);
		free(rxml);

		if (has_notes) {
			any_notes = 1;
			XmlWriter *nw = xml_writer_new();
			xml_open(nw, "p:notes");
			xml_attr_set(nw, "xmlns:a", "http://schemas.openxmlformats.org/drawingml/2006/main");
			xml_attr_set(nw, "xmlns:r", "http://schemas.openxmlformats.org/officeDocument/2006/relationships");
			xml_attr_set(nw, "xmlns:p", "http://schemas.openxmlformats.org/presentationml/2006/main");
			xml_open(nw, "p:cSld");
			xml_open(nw, "p:spTree");
			xml_open(nw, "p:nvGrpSpPr");
			xml_open(nw, "p:cNvPr"); xml_attr_set(nw, "id", "1"); xml_attr_set(nw, "name", ""); xml_close(nw);
			xml_open(nw, "p:cNvGrpSpPr"); xml_close(nw);
			xml_open(nw, "p:nvPr"); xml_close(nw);
			xml_close(nw);   /* nvGrpSpPr */
			xml_open(nw, "p:grpSpPr"); xml_close(nw);
			xml_open(nw, "p:sp");
			xml_open(nw, "p:nvSpPr");
			xml_open(nw, "p:cNvPr"); xml_attr_set(nw, "id", "2"); xml_attr_set(nw, "name", "Notes Placeholder"); xml_close(nw);
			xml_open(nw, "p:cNvSpPr"); xml_open(nw, "a:spLocks"); xml_attr_set(nw, "noGrp", "1"); xml_close(nw); xml_close(nw);
			xml_open(nw, "p:nvPr"); xml_open(nw, "p:ph"); xml_attr_set(nw, "type", "body"); xml_attr_set(nw, "idx", "1"); xml_close(nw); xml_close(nw);
			xml_close(nw);   /* nvSpPr */
			xml_open(nw, "p:spPr"); xml_close(nw);
			xml_open(nw, "p:txBody");
			xml_open(nw, "a:bodyPr"); xml_close(nw);
			xml_open(nw, "a:lstStyle"); xml_close(nw);
			{
				const char *line = s->notes;
				for (;;) {
					const char *nl = strchr(line, '\n');
					size_t len = nl ? (size_t)(nl - line) : strlen(line);
					xml_open(nw, "a:p");
					if (len) {
						xml_open(nw, "a:r");
						xml_open(nw, "a:rPr"); xml_attr_set(nw, "lang", "zh-TW"); xml_close(nw);
						char *piece = malloc(len + 1);
						memcpy(piece, line, len); piece[len] = 0;
						xml_open(nw, "a:t"); xml_text_out(nw, piece); xml_close(nw);
						free(piece);
						xml_close(nw);   /* a:r */
					}
					xml_close(nw);   /* a:p */
					if (!nl) break;
					line = nl + 1;
				}
			}
			xml_close(nw);   /* txBody */
			xml_close(nw);   /* sp */
			xml_close(nw);   /* spTree */
			xml_close(nw);   /* cSld */
			xml_open(nw, "p:clrMapOvr"); xml_open(nw, "a:masterClrMapping"); xml_close(nw); xml_close(nw);
			xml_close(nw);   /* notes */
			size_t nlen;
			char *nxml = xml_writer_finish(nw, &nlen);
			xml_writer_free(nw);
			char notespath[64];
			snprintf(notespath, sizeof notespath, "ppt/notesSlides/notesSlide%d.xml", si + 1);
			zip_writer_add(zw, notespath, (unsigned char *)nxml, nlen, 0);
			free(nxml);

			XmlWriter *nrw = xml_writer_new();
			xml_open(nrw, "Relationships");
			xml_attr_set(nrw, "xmlns", "http://schemas.openxmlformats.org/package/2006/relationships");
			xml_open(nrw, "Relationship");
			xml_attr_set(nrw, "Id", "rId1");
			xml_attr_set(nrw, "Type", "http://schemas.openxmlformats.org/officeDocument/2006/relationships/notesMaster");
			xml_attr_set(nrw, "Target", "../notesMasters/notesMaster1.xml");
			xml_close(nrw);
			xml_open(nrw, "Relationship");
			xml_attr_set(nrw, "Id", "rId2");
			xml_attr_set(nrw, "Type", "http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide");
			char stgt[64]; snprintf(stgt, sizeof stgt, "../slides/slide%d.xml", si + 1);
			xml_attr_set(nrw, "Target", stgt);
			xml_close(nrw);
			xml_close(nrw);
			size_t nrlen;
			char *nrxml = xml_writer_finish(nrw, &nrlen);
			xml_writer_free(nrw);
			char notesrelpath[64];
			snprintf(notesrelpath, sizeof notesrelpath, "ppt/notesSlides/_rels/notesSlide%d.xml.rels", si + 1);
			zip_writer_add(zw, notesrelpath, (unsigned char *)nrxml, nrlen, 0);
			free(nrxml);
		}
	}

	/* ---- presentation.xml ---- */
	{
		XmlWriter *pw = xml_writer_new();
		xml_open(pw, "p:presentation");
		xml_attr_set(pw, "xmlns:a", "http://schemas.openxmlformats.org/drawingml/2006/main");
		xml_attr_set(pw, "xmlns:r", "http://schemas.openxmlformats.org/officeDocument/2006/relationships");
		xml_attr_set(pw, "xmlns:p", "http://schemas.openxmlformats.org/presentationml/2006/main");
		xml_open(pw, "p:sldMasterIdLst");
		xml_open(pw, "p:sldMasterId"); xml_attr_set(pw, "id", "2147483648"); xml_attr_set(pw, "r:id", "rId1"); xml_close(pw);
		xml_close(pw);
		if (any_notes) {
			xml_open(pw, "p:notesMasterIdLst");
			xml_open(pw, "p:notesMasterId"); xml_attr_set(pw, "r:id", "rIdNotesMaster"); xml_close(pw);
			xml_close(pw);
		}
		xml_open(pw, "p:sldIdLst");
		for (int si = 0; si < nslide; si++) {
			xml_open(pw, "p:sldId");
			char idbuf[16]; snprintf(idbuf, sizeof idbuf, "%d", 256 + si);
			char ridbuf[16]; snprintf(ridbuf, sizeof ridbuf, "rId%d", si + 2);
			xml_attr_set(pw, "id", idbuf);
			xml_attr_set(pw, "r:id", ridbuf);
			xml_close(pw);
		}
		xml_close(pw);   /* sldIdLst */
		xml_open(pw, "p:sldSz");
		char cxb[24], cyb[24];
		snprintf(cxb, sizeof cxb, "%lld", EMU(pres->page_w));
		snprintf(cyb, sizeof cyb, "%lld", EMU(pres->page_h));
		xml_attr_set(pw, "cx", cxb);
		xml_attr_set(pw, "cy", cyb);
		xml_close(pw);
		xml_close(pw);   /* presentation */
		size_t plen;
		char *pxml = xml_writer_finish(pw, &plen);
		xml_writer_free(pw);
		zip_writer_add(zw, "ppt/presentation.xml", (unsigned char *)pxml, plen, 0);
		free(pxml);
	}

	/* ---- ppt/_rels/presentation.xml.rels ---- */
	{
		XmlWriter *rw = xml_writer_new();
		xml_open(rw, "Relationships");
		xml_attr_set(rw, "xmlns", "http://schemas.openxmlformats.org/package/2006/relationships");
		xml_open(rw, "Relationship");
		xml_attr_set(rw, "Id", "rId1");
		xml_attr_set(rw, "Type", "http://schemas.openxmlformats.org/officeDocument/2006/relationships/slideMaster");
		xml_attr_set(rw, "Target", "slideMasters/slideMaster1.xml");
		xml_close(rw);
		if (any_notes) {
			xml_open(rw, "Relationship");
			xml_attr_set(rw, "Id", "rIdNotesMaster");
			xml_attr_set(rw, "Type", "http://schemas.openxmlformats.org/officeDocument/2006/relationships/notesMaster");
			xml_attr_set(rw, "Target", "notesMasters/notesMaster1.xml");
			xml_close(rw);
		}
		for (int si = 0; si < nslide; si++) {
			xml_open(rw, "Relationship");
			char ridbuf[16]; snprintf(ridbuf, sizeof ridbuf, "rId%d", si + 2);
			xml_attr_set(rw, "Id", ridbuf);
			xml_attr_set(rw, "Type", "http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide");
			char tgt[64]; snprintf(tgt, sizeof tgt, "slides/slide%d.xml", si + 1);
			xml_attr_set(rw, "Target", tgt);
			xml_close(rw);
		}
		xml_close(rw);
		size_t rlen;
		char *rxml = xml_writer_finish(rw, &rlen);
		xml_writer_free(rw);
		zip_writer_add(zw, "ppt/_rels/presentation.xml.rels", (unsigned char *)rxml, rlen, 0);
		free(rxml);
	}

	/* ---- 固定不變的部分：母片、版面配置、佈景主題 ---- */
	zip_writer_add(zw, "ppt/slideMasters/slideMaster1.xml", (const unsigned char *)SLIDE_MASTER_XML, strlen(SLIDE_MASTER_XML), 0);
	zip_writer_add(zw, "ppt/slideMasters/_rels/slideMaster1.xml.rels", (const unsigned char *)SLIDE_MASTER_RELS, strlen(SLIDE_MASTER_RELS), 0);
	zip_writer_add(zw, "ppt/slideLayouts/slideLayout1.xml", (const unsigned char *)SLIDE_LAYOUT_XML, strlen(SLIDE_LAYOUT_XML), 0);
	zip_writer_add(zw, "ppt/slideLayouts/_rels/slideLayout1.xml.rels", (const unsigned char *)SLIDE_LAYOUT_RELS, strlen(SLIDE_LAYOUT_RELS), 0);
	zip_writer_add(zw, "ppt/theme/theme1.xml", (const unsigned char *)THEME1_XML, strlen(THEME1_XML), 0);
	if (any_notes) {
		zip_writer_add(zw, "ppt/notesMasters/notesMaster1.xml", (const unsigned char *)NOTES_MASTER_XML, strlen(NOTES_MASTER_XML), 0);
		zip_writer_add(zw, "ppt/notesMasters/_rels/notesMaster1.xml.rels", (const unsigned char *)NOTES_MASTER_RELS, strlen(NOTES_MASTER_RELS), 0);
	}

	/* ---- [Content_Types].xml ---- */
	{
		size_t cap = 2048 + (size_t)nslide * 256;
		char *ct = malloc(cap);
		size_t n = (size_t)snprintf(ct, cap,
		    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
		    "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
		    "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
		    "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
		    "%s%s"
		    "<Override PartName=\"/ppt/presentation.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.presentationml.presentation.main+xml\"/>"
		    "<Override PartName=\"/ppt/slideMasters/slideMaster1.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.presentationml.slideMaster+xml\"/>"
		    "<Override PartName=\"/ppt/slideLayouts/slideLayout1.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.presentationml.slideLayout+xml\"/>"
		    "<Override PartName=\"/ppt/theme/theme1.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.theme+xml\"/>"
		    "%s",
		    has_png ? "<Default Extension=\"png\" ContentType=\"image/png\"/>" : "",
		    has_jpeg ? "<Default Extension=\"jpeg\" ContentType=\"image/jpeg\"/>" : "",
		    any_notes ? "<Override PartName=\"/ppt/notesMasters/notesMaster1.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.presentationml.notesMaster+xml\"/>" : "");
		for (int si = 0; si < nslide; si++) {
			n += (size_t)snprintf(ct + n, cap - n,
			    "<Override PartName=\"/ppt/slides/slide%d.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.presentationml.slide+xml\"/>", si + 1);
			if (pres->slide[si].notes && pres->slide[si].notes[0])
				n += (size_t)snprintf(ct + n, cap - n,
				    "<Override PartName=\"/ppt/notesSlides/notesSlide%d.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.presentationml.notesSlide+xml\"/>", si + 1);
		}
		n += (size_t)snprintf(ct + n, cap - n, "</Types>");
		zip_writer_add(zw, "[Content_Types].xml", (unsigned char *)ct, n, 0);
		free(ct);
	}

	/* ---- _rels/.rels ---- */
	{
		const char *rootrels =
		    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
		    "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
		    "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"ppt/presentation.xml\"/>"
		    "</Relationships>";
		zip_writer_add(zw, "_rels/.rels", (const unsigned char *)rootrels, strlen(rootrels), 0);
	}

	free(media);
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

static unsigned parse_srgb(const XmlNode *fill_parent, unsigned def)
{
	if (!fill_parent) return def;
	XmlNode *sf = xml_child(fill_parent, "a:solidFill");
	if (!sf) return def;
	XmlNode *clr = xml_child(sf, "a:srgbClr");
	if (!clr) return def;
	const char *val = xml_attr(clr, "val");
	if (!val) return def;
	unsigned v = 0;
	sscanf(val, "%6x", &v);
	return v;
}

/* 遞迴找第一個 a:blip，回傳 r:embed */
static const char *find_blip_rid(const XmlNode *n)
{
	for (; n; n = n->next) {
		if (n->tag && !strcmp(n->tag, "a:blip")) {
			const char *v = xml_attr(n, "r:embed");
			if (v) return v;
		}
		const char *found = find_blip_rid(n->children);
		if (found) return found;
	}
	return NULL;
}

/* 遞迴找第一個指定標籤的節點；LibreOffice 匯出時把 p:transition 包在
 * mc:AlternateContent/mc:Choice（相容舊版 PowerPoint 用）裡面，不是 p:sld 的直接子節點 */
static const XmlNode *find_tag(const XmlNode *n, const char *tag)
{
	for (; n; n = n->next) {
		if (n->tag && !strcmp(n->tag, tag)) return n;
		const XmlNode *found = find_tag(n->children, tag);
		if (found) return found;
	}
	return NULL;
}

static char *extract_text_and_style(const XmlNode *txBody, TextStyle *st)
{
	size_t cap = 256, len = 0;
	char *out = malloc(cap);
	out[0] = 0;
	int got_style = 0;
	int first_p = 1;
	for (XmlNode *p = xml_child(txBody, "a:p"); p; p = xml_next(p, "a:p")) {
		if (first_p) {
			XmlNode *pPr = xml_child(p, "a:pPr");
			const char *algn = pPr ? xml_attr(pPr, "algn") : NULL;
			if (algn) st->align = !strcmp(algn, "ctr") ? SALIGN_CENTER : !strcmp(algn, "r") ? SALIGN_RIGHT : SALIGN_LEFT;
			first_p = 0;
		}
		if (len) { if (len + 2 > cap) { cap *= 2; out = realloc(out, cap); } out[len++] = '\n'; out[len] = 0; }
		for (XmlNode *r = xml_child(p, "a:r"); r; r = xml_next(r, "a:r")) {
			if (!got_style) {
				XmlNode *rPr = xml_child(r, "a:rPr");
				if (rPr) {
					const char *sz = xml_attr(rPr, "sz");
					if (sz) st->size = atof(sz) / 100.0;
					const char *b = xml_attr(rPr, "b");
					if (b) st->bold = !strcmp(b, "1");
					const char *i = xml_attr(rPr, "i");
					if (i) st->italic = !strcmp(i, "1");
					const char *u = xml_attr(rPr, "u");
					if (u) st->underline = strcmp(u, "none") != 0;
					st->color = parse_srgb(rPr, st->color);
					XmlNode *latin = xml_child(rPr, "a:latin");
					if (latin) { const char *tf = xml_attr(latin, "typeface"); if (tf) snprintf(st->font, sizeof st->font, "%s", tf); }
				}
				got_style = 1;
			}
			XmlNode *t = xml_child(r, "a:t");
			if (t) {
				char *txt = xml_text(t);
				size_t tl = strlen(txt);
				if (len + tl + 1 > cap) { cap = (len + tl + 1) * 2; out = realloc(out, cap); }
				memcpy(out + len, txt, tl); len += tl; out[len] = 0;
				free(txt);
			}
		}
	}
	return out;
}

static void parse_sp(Slide *slide, const XmlNode *sp)
{
	XmlNode *spPr = xml_child(sp, "p:spPr");
	XmlNode *xfrm = spPr ? xml_child(spPr, "a:xfrm") : NULL;
	XmlNode *off = xfrm ? xml_child(xfrm, "a:off") : NULL;
	XmlNode *ext = xfrm ? xml_child(xfrm, "a:ext") : NULL;
	double x = off && xml_attr(off, "x") ? PTF(atoll(xml_attr(off, "x"))) : 40;
	double y = off && xml_attr(off, "y") ? PTF(atoll(xml_attr(off, "y"))) : 40;
	double w = ext && xml_attr(ext, "cx") ? PTF(atoll(xml_attr(ext, "cx"))) : 200;
	double h = ext && xml_attr(ext, "cy") ? PTF(atoll(xml_attr(ext, "cy"))) : 100;

	XmlNode *geom = spPr ? xml_child(spPr, "a:prstGeom") : NULL;
	const char *prst = geom ? xml_attr(geom, "prst") : NULL;
	XmlNode *txBody = xml_child(sp, "p:txBody");
	TextStyle st = { 0 };
	st.color = 0x000000; st.size = 24; st.align = SALIGN_LEFT;
	char *text = txBody ? extract_text_and_style(txBody, &st) : strdup("");

	ShapeKind kind;
	if (prst && !strcmp(prst, "ellipse")) kind = SHAPE_OVAL;
	else if (prst && !strcmp(prst, "line")) kind = SHAPE_LINE;
	else if (text[0]) kind = SHAPE_TEXT;
	else kind = SHAPE_RECT;

	Shape *sh = slide_add_shape(slide, kind);
	free(sh->text); sh->text = NULL;
	sh->x = x; sh->y = y; sh->w = w; sh->h = h;
	/* 物件名稱；PowerPoint 的版面配置區（<p:ph type=…>）換成慣用名稱，design_import 用來認角色 */
	XmlNode *nv = xml_child(sp, "p:nvSpPr");
	XmlNode *cNvPr = nv ? xml_child(nv, "p:cNvPr") : NULL;
	XmlNode *nvPr = nv ? xml_child(nv, "p:nvPr") : NULL;
	XmlNode *ph = nvPr ? xml_child(nvPr, "p:ph") : NULL;
	const char *pht = ph ? xml_attr(ph, "type") : NULL;
	if (ph && pht && (!strcmp(pht, "title") || !strcmp(pht, "ctrTitle"))) snprintf(sh->tag, sizeof sh->tag, "Title");
	else if (ph && pht && !strcmp(pht, "subTitle")) snprintf(sh->tag, sizeof sh->tag, "Subtitle");
	else if (ph && (!pht || !strcmp(pht, "body") || !strcmp(pht, "obj"))) snprintf(sh->tag, sizeof sh->tag, "Content");
	else if (cNvPr && xml_attr(cNvPr, "name")) snprintf(sh->tag, sizeof sh->tag, "%s", xml_attr(cNvPr, "name"));
	if (kind == SHAPE_TEXT) { sh->text = text; sh->style = st; }
	else free(text);
	if (kind != SHAPE_TEXT) {
		sh->fill_color = spPr && xml_child(spPr, "a:noFill") ? SCOLOR_NONE : parse_srgb(spPr, 0x4a90d9);
		XmlNode *ln = spPr ? xml_child(spPr, "a:ln") : NULL;
		sh->line_color = ln ? parse_srgb(ln, 0x2c3e50) : SCOLOR_NONE;
		sh->line_width = ln && xml_attr(ln, "w") ? PTF(atoll(xml_attr(ln, "w"))) : 1.5;
	}
}

static void parse_pic(Slide *slide, const XmlNode *pic, Zip *z, const Rels *rels, const char *slidedir)
{
	const char *rid = find_blip_rid(pic);
	if (!rid) return;
	const char *target = rels_target(rels, rid);
	if (!target) return;
	char mpath[512];
	resolve_path(slidedir, target, mpath, sizeof mpath);
	size_t len;
	unsigned char *data = zip_read(z, mpath, &len);
	if (!data) return;
	int is_png = sniff_is_png(data, len);
	int pw, ph;
	if (!image_dims(data, len, is_png, &pw, &ph)) { free(data); return; }

	XmlNode *spPr = xml_child(pic, "p:spPr");
	XmlNode *xfrm = spPr ? xml_child(spPr, "a:xfrm") : NULL;
	XmlNode *off = xfrm ? xml_child(xfrm, "a:off") : NULL;
	XmlNode *ext = xfrm ? xml_child(xfrm, "a:ext") : NULL;
	Shape *sh = slide_add_shape(slide, SHAPE_IMAGE);
	sh->x = off && xml_attr(off, "x") ? PTF(atoll(xml_attr(off, "x"))) : 40;
	sh->y = off && xml_attr(off, "y") ? PTF(atoll(xml_attr(off, "y"))) : 40;
	sh->w = ext && xml_attr(ext, "cx") ? PTF(atoll(xml_attr(ext, "cx"))) : PTF(pw * 9525);
	sh->h = ext && xml_attr(ext, "cy") ? PTF(atoll(xml_attr(ext, "cy"))) : PTF(ph * 9525);
	sh->img_data = data;
	sh->img_len = len;
	sh->img_is_png = is_png;
	sh->img_pw = pw; sh->img_ph = ph;
	XmlNode *nv = xml_child(pic, "p:nvPicPr");
	XmlNode *cNvPr = nv ? xml_child(nv, "p:cNvPr") : NULL;
	if (cNvPr && xml_attr(cNvPr, "name")) snprintf(sh->tag, sizeof sh->tag, "%s", xml_attr(cNvPr, "name"));
}

Presentation *pptx_read(const char *path)
{
	Zip *z = zip_open(path);
	if (!z) return NULL;

	size_t len;
	unsigned char *pxml = zip_read(z, "ppt/presentation.xml", &len);
	if (!pxml) { zip_close(z); return NULL; }
	XmlNode *proot = xml_parse((const char *)pxml, len);
	free(pxml);
	if (!proot) { zip_close(z); return NULL; }

	size_t rlen;
	unsigned char *prels_data = zip_read(z, "ppt/_rels/presentation.xml.rels", &rlen);
	Rels *prels = rels_parse(prels_data, rlen);
	free(prels_data);

	Presentation *pres = calloc(1, sizeof *pres);
	pres->page_w = 960; pres->page_h = 540;
	XmlNode *sldSz = xml_child(proot, "p:sldSz");
	if (sldSz) {
		const char *cx = xml_attr(sldSz, "cx"), *cy = xml_attr(sldSz, "cy");
		if (cx) pres->page_w = PTF(atoll(cx));
		if (cy) pres->page_h = PTF(atoll(cy));
	}

	XmlNode *sldIdLst = xml_child(proot, "p:sldIdLst");
	int cap0 = 4;
	pres->slide = malloc((size_t)cap0 * sizeof(Slide));
	pres->slidecap = cap0;
	for (XmlNode *sid = sldIdLst ? xml_child(sldIdLst, "p:sldId") : NULL; sid; sid = xml_next(sid, "p:sldId")) {
		const char *rid = xml_attr(sid, "r:id");
		const char *target = rid ? rels_target(prels, rid) : NULL;
		if (!target) continue;
		char slidepath[512];
		resolve_path("ppt", target, slidepath, sizeof slidepath);
		size_t slen;
		unsigned char *sxml = zip_read(z, slidepath, &slen);
		if (!sxml) continue;
		XmlNode *sroot = xml_parse((const char *)sxml, slen);
		free(sxml);
		if (!sroot) continue;

		char slidedir[512], relpath[512];
		snprintf(slidedir, sizeof slidedir, "%s", slidepath);
		char *slash = strrchr(slidedir, '/');
		if (slash) *slash = 0;
		const char *base = slash ? slash + 1 : slidepath;
		snprintf(relpath, sizeof relpath, "%s/_rels/%s.rels", slidedir, base);

		size_t srlen;
		unsigned char *srel_data = zip_read(z, relpath, &srlen);
		Rels *srels = rels_parse(srel_data, srlen);
		free(srel_data);

		if (pres->nslide >= pres->slidecap) { pres->slidecap *= 2; pres->slide = realloc(pres->slide, (size_t)pres->slidecap * sizeof(Slide)); }
		Slide *slide = &pres->slide[pres->nslide++];
		slide_init(slide);

		XmlNode *cSld = xml_child(sroot, "p:cSld");
		XmlNode *bg = cSld ? xml_child(cSld, "p:bg") : NULL;
		XmlNode *bgPr = bg ? xml_child(bg, "p:bgPr") : NULL;
		slide->bg_color = bgPr ? parse_srgb(bgPr, SCOLOR_NONE) : SCOLOR_NONE;

		const XmlNode *trans = find_tag(sroot->children, "p:transition");
		slide->transition = TRANS_NONE;
		if (trans) {
			if (xml_child(trans, "p:fade")) slide->transition = TRANS_FADE;
			else if (xml_child(trans, "p:push")) slide->transition = TRANS_SLIDE;
			else if (xml_child(trans, "p:wipe")) slide->transition = TRANS_WIPE;
		}

		XmlNode *spTree = cSld ? xml_child(cSld, "p:spTree") : NULL;
		int shape_xml_ids[256], n_shape_ids = 0;
		for (XmlNode *n = spTree ? spTree->children : NULL; n; n = n->next) {
			if (!n->tag) continue;
			int is_sp = !strcmp(n->tag, "p:sp"), is_pic = !strcmp(n->tag, "p:pic");
			if (!is_sp && !is_pic) continue;
			int before = slide->nshape;
			if (is_sp) parse_sp(slide, n);
			else parse_pic(slide, n, z, srels, slidedir);
			if (slide->nshape > before && n_shape_ids < 256) {
				XmlNode *nv = xml_child(n, is_sp ? "p:nvSpPr" : "p:nvPicPr");
				XmlNode *cNvPr = nv ? xml_child(nv, "p:cNvPr") : NULL;
				const char *idattr = cNvPr ? xml_attr(cNvPr, "id") : NULL;
				shape_xml_ids[n_shape_ids++] = idattr ? atoi(idattr) : -1;
			}
		}

		const XmlNode *timing = find_tag(sroot->children, "p:timing");
		if (timing) {
			const XmlNode *stack[64]; int sp = 0;
			stack[sp++] = timing;
			while (sp) {
				const XmlNode *cur = stack[--sp];
				for (const XmlNode *c = cur->children; c; c = c->next) {
					if (c->tag && !strcmp(c->tag, "p:animEffect")) {
						const char *filter = xml_attr(c, "filter");
						const XmlNode *spTgt = find_tag(c->children, "p:spTgt");
						const char *spid = spTgt ? xml_attr(spTgt, "spid") : NULL;
						if (filter && spid) {
							int id = atoi(spid);
							for (int k = 0; k < n_shape_ids; k++) {
								if (shape_xml_ids[k] != id) continue;
								ShapeAnim a = !strncmp(filter, "fade", 4) ? ANIM_FADE
								    : strstr(filter, "fromLeft") ? ANIM_FLY_LEFT
								    : strstr(filter, "fromBottom") ? ANIM_FLY_BOTTOM : ANIM_NONE;
								if (a != ANIM_NONE) slide->shape[k].anim = a;
								break;
							}
						}
					}
					if (c->tag && sp < 64) stack[sp++] = c;
				}
			}
		}

		for (int ri = 0; ri < srels->n; ri++) {
			if (!strstr(srels->r[ri].target, "notesSlide")) continue;
			char npath[512];
			resolve_path(slidedir, srels->r[ri].target, npath, sizeof npath);
			size_t nlen;
			unsigned char *nxml = zip_read(z, npath, &nlen);
			if (!nxml) break;
			XmlNode *nroot = xml_parse((const char *)nxml, nlen);
			free(nxml);
			if (nroot) {
				XmlNode *ncSld = xml_child(nroot, "p:cSld");
				XmlNode *nspTree = ncSld ? xml_child(ncSld, "p:spTree") : NULL;
				for (XmlNode *sp = nspTree ? xml_child(nspTree, "p:sp") : NULL; sp; sp = xml_next(sp, "p:sp")) {
					XmlNode *nvPr = xml_child(xml_child(sp, "p:nvSpPr"), "p:nvPr");
					XmlNode *ph = nvPr ? xml_child(nvPr, "p:ph") : NULL;
					const char *phtype = ph ? xml_attr(ph, "type") : NULL;
					if (phtype && strcmp(phtype, "body")) continue;
					XmlNode *txBody = xml_child(sp, "p:txBody");
					if (txBody) { TextStyle dummy = { 0 }; char *t = extract_text_and_style(txBody, &dummy); free(slide->notes); slide->notes = t; }
					break;
				}
				xml_free(nroot);
			}
			break;
		}
		rels_free(srels);
		xml_free(sroot);
	}
	rels_free(prels);
	xml_free(proot);
	zip_close(z);

	if (pres->nslide == 0) { pres_free(pres); return pres_new(); }
	return pres;
}
