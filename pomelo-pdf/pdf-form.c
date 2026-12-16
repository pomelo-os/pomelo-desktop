/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-form.c — 填表單（AcroForm）：文字欄位、勾選框、圓形按鈕、下拉選單與清單
 *
 * 列出：每頁 /Annots 裡的 widget，往上找到欄位（有 /T 的那一層）；類型、旗標、預設外觀（/FT、/Ff、/DA、/Q）
 * 可以從上層繼承，/DA、/Q 也可以來自 AcroForm。
 * 填：改欄位的 /V。勾選框、圓形按鈕改每個 widget 的 /AS（on 狀態的名字是 /AP /N 裡 Off 以外的那個），
 * 原本沒有外觀的就做一個打勾的。文字與選單自己產生外觀串流（字用向量字畫成路徑，中文也沒問題），
 * 所以不用設 NeedAppearances，每個程式看到的都是我們畫的。混合了 XFA 的表單拿掉 /XFA，
 * 不然 Adobe 的程式只看 XFA 裡的舊資料。JavaScript（格式、計算、檢查）不執行。
 */
#define _GNU_SOURCE
#include "pdf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

enum { FF_READONLY = 1 << 0, FF_MULTILINE = 1 << 12, FF_PASSWORD = 1 << 13, FF_NOTOGGLEOFF = 1 << 14, FF_RADIO = 1 << 15,
       FF_PUSH = 1 << 16, FF_COMBO = 1 << 17, FF_EDIT = 1 << 18, FF_COMB = 1 << 24 };

static PObj *inh(Pdf *p, PObj *f, const char *key)
{
	for (int d = 0; d < 16 && f->t == PO_DICT; d++) {
		PObj *v = pdf_get(p, f, key);
		if (v->t != PO_NULL) return v;
		f = pdf_get(p, f, "Parent");
	}
	return &pdf_null;
}

static void field_name(Pdf *p, PObj *f, char *out, size_t on)
{
	char parts[8][200];
	int n = 0;
	for (int d = 0; d < 8 && f->t == PO_DICT; d++) {
		PObj *t = pdf_get(p, f, "T");
		if (t->t == PO_STR && n < 8) {
			char *u = pdf_text_utf8(t);
			snprintf(parts[n++], sizeof parts[0], "%s", u);
			free(u);
		}
		f = pdf_get(p, f, "Parent");
	}
	out[0] = 0;
	size_t k = 0;
	for (int i = n - 1; i >= 0 && k < on; i--) k += (size_t)snprintf(out + k, on - k, "%s%s", k ? "." : "", parts[i]);
}

/* /AP /N 裡 Off 以外的狀態名稱 */
static void on_state(Pdf *p, PObj *w, char *out, size_t n)
{
	out[0] = 0;
	PObj *nd = pdf_get(p, pdf_get(p, w, "AP"), "N");
	if (nd->t != PO_DICT) return;
	for (int i = 0; i < nd->u.d.n; i++)
		if (strcmp(nd->u.d.kv[i].k, "Off")) { snprintf(out, n, "%s", nd->u.d.kv[i].k); return; }
}

/* /DA：字級與顏色（g、rg、k 的最後一組） */
static void parse_da(const char *da, double *size, double rgb[3])
{
	*size = 0;
	rgb[0] = rgb[1] = rgb[2] = 0;
	if (!da) return;
	double v[8];
	int nv = 0;
	const char *s = da;
	while (*s) {
		while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
		if (!*s) break;
		if (*s == '/') { while (*s && *s != ' ') s++; nv = 0; continue; }
		char *end;
		double x = strtod(s, &end);
		if (end != s) { if (nv < 8) v[nv++] = x; s = end; continue; }
		const char *op = s;
		while (*s && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n') s++;
		size_t l = (size_t)(s - op);
		if (l == 2 && !strncmp(op, "Tf", 2) && nv >= 1) *size = v[nv - 1];
		else if (l == 1 && *op == 'g' && nv >= 1) rgb[0] = rgb[1] = rgb[2] = v[nv - 1];
		else if (l == 2 && !strncmp(op, "rg", 2) && nv >= 3) { rgb[0] = v[nv - 3]; rgb[1] = v[nv - 2]; rgb[2] = v[nv - 1]; }
		else if (l == 1 && *op == 'k' && nv >= 4) {
			double kk = v[nv - 1];
			rgb[0] = (1 - v[nv - 4]) * (1 - kk); rgb[1] = (1 - v[nv - 3]) * (1 - kk); rgb[2] = (1 - v[nv - 2]) * (1 - kk);
		}
		nv = 0;
	}
}

static char *da_of(Pdf *p, PObj *field)
{
	PObj *da = inh(p, field, "DA");
	if (da->t != PO_STR) da = pdf_get(p, pdf_get(p, p->root, "AcroForm"), "DA");
	if (da->t != PO_STR) return NULL;
	char *s = malloc((size_t)da->u.s.n + 1);
	if (s) { memcpy(s, da->u.s.s, (size_t)da->u.s.n); s[da->u.s.n] = 0; }
	return s;
}

/* 欄位目前的值（UTF-8）；選單的值換成顯示的字 */
static char *value_of(Pdf *p, PObj *field)
{
	PObj *v = inh(p, field, "V");
	if (v->t == PO_ARRAY && pdf_len(v)) v = pdf_at(p, v, 0);
	if (v->t == PO_STR) return pdf_text_utf8(v);
	if (v->t == PO_NAME) return strdup(v->u.s.s);
	return strdup("");
}

static void add_opts(Pdf *p, PObj *field, PdfFormField *f)
{
	PObj *o = inh(p, field, "Opt");
	int n = pdf_len(o);
	if (n <= 0 || n > 2000) return;
	f->opts = calloc((size_t)n, sizeof *f->opts);
	f->exports = calloc((size_t)n, sizeof *f->exports);
	if (!f->opts || !f->exports) return;
	for (int i = 0; i < n; i++) {
		PObj *e = pdf_at(p, o, i);
		if (e->t == PO_ARRAY && pdf_len(e) >= 2) {
			f->exports[f->nopts] = pdf_text_utf8(pdf_at(p, e, 0));
			f->opts[f->nopts] = pdf_text_utf8(pdf_at(p, e, 1));
		} else if (e->t == PO_STR) {
			f->exports[f->nopts] = pdf_text_utf8(e);
			f->opts[f->nopts] = pdf_text_utf8(e);
		} else continue;
		f->nopts++;
	}
}

int pdf_form_list(Pdf *p, int page, PdfFormField **out)
{
	*out = NULL;
	if (page < 0 || page >= p->npages) return 0;
	PObj *annots = pdf_get(p, p->pages[page].dict, "Annots");
	int n = 0, cap = 0;
	PdfFormField *v = NULL;
	for (int i = 0; i < pdf_len(annots); i++) {
		PObj *r = annots->u.a.v[i], *w = pdf_resolve(p, r);
		if (w->t != PO_DICT || !pdf_is_name(pdf_get(p, w, "Subtype"), "Widget")) continue;
		if (pdf_int(pdf_get(p, w, "F"), 0) & 2) continue;   /* 隱藏 */
		/* 欄位：有 /T 的那一層（widget 跟欄位合在一起，或欄位是上一層） */
		PObj *field = w, *fref = r;
		if (pdf_dict_raw(w, "T")->t == PO_NULL && pdf_dict_raw(w, "Parent")->t == PO_REF) {
			fref = pdf_dict_raw(w, "Parent");
			field = pdf_resolve(p, fref);
		}
		const char *ft = pdf_name(inh(p, field, "FT"));
		if (!ft || !strcmp(ft, "Sig")) continue;
		long long ff = pdf_int(inh(p, field, "Ff"), 0);
		int type;
		if (!strcmp(ft, "Tx")) type = PFF_TEXT;
		else if (!strcmp(ft, "Btn")) { if (ff & FF_PUSH) continue; type = ff & FF_RADIO ? PFF_RADIO : PFF_CHECK; }
		else if (!strcmp(ft, "Ch")) type = ff & FF_COMBO ? PFF_COMBO : PFF_LIST;
		else continue;
		double rect[4];
		if (!pdf_rect(p, pdf_get(p, w, "Rect"), rect) || rect[2] - rect[0] < 1 || rect[3] - rect[1] < 1) continue;
		if (n == cap) {
			cap = cap ? cap * 2 : 16;
			PdfFormField *nv = realloc(v, (size_t)cap * sizeof *v);
			if (!nv) break;
			v = nv;
		}
		PdfFormField *f = &v[n++];
		memset(f, 0, sizeof *f);
		f->page = page;
		f->type = type;
		memcpy(f->rect, rect, sizeof rect);
		f->widget = r->t == PO_REF ? r->u.ref.num : 0;
		f->field = fref->t == PO_REF ? fref->u.ref.num : 0;
		f->readonly = (ff & FF_READONLY) || !f->widget || !f->field;
		f->multiline = (ff & FF_MULTILINE) != 0;
		f->password = (ff & FF_PASSWORD) != 0;
		f->comb = (ff & FF_COMB) != 0;
		f->editable = (ff & FF_EDIT) != 0;
		f->notoggleoff = (ff & FF_NOTOGGLEOFF) != 0;
		f->maxlen = (int)pdf_int(inh(p, field, "MaxLen"), 0);
		PObj *q = inh(p, field, "Q");
		if (q->t == PO_NULL) q = pdf_get(p, pdf_get(p, p->root, "AcroForm"), "Q");
		f->align = (int)pdf_int(q, 0);
		field_name(p, field, f->name, sizeof f->name);
		f->value = value_of(p, field);
		char *da = da_of(p, field);
		parse_da(da, &f->font_size, f->rgb);
		free(da);
		if (type == PFF_CHECK || type == PFF_RADIO) {
			on_state(p, w, f->on, sizeof f->on);
			const char *as = pdf_name(pdf_get(p, w, "AS"));
			f->checked = as && f->on[0] && !strcmp(as, f->on);
		}
		if (type == PFF_COMBO || type == PFF_LIST) add_opts(p, field, f);
	}
	*out = v;
	return n;
}

void pdf_form_free(PdfFormField *f, int n)
{
	for (int i = 0; i < n; i++) {
		free(f[i].value);
		for (int k = 0; k < f[i].nopts; k++) { free(f[i].opts[k]); free(f[i].exports[k]); }
		free(f[i].opts);
		free(f[i].exports);
	}
	free(f);
}

int pdf_form_count(Pdf *p)
{
	PObj *af = pdf_get(p, p->root, "AcroForm");
	if (af->t != PO_DICT || pdf_len(pdf_get(p, af, "Fields")) == 0) return 0;
	int n = 0;
	for (int i = 0; i < p->npages && i < 2000; i++) {
		PdfFormField *f;
		int k = pdf_form_list(p, i, &f);
		for (int j = 0; j < k; j++) n += !f[j].readonly;
		pdf_form_free(f, k);
	}
	return n;
}

/* ------------------------------------------------------------------ */
/* 寫                                                                  */
/* ------------------------------------------------------------------ */

/* 可以改的 AcroForm；混合 XFA 的拿掉 /XFA */
static void drop_xfa(PdfEdit *e)
{
	Pdf *p = pdf_edit_doc(e);
	PObj *rootref = pdf_dict_raw(p->trailer, "Root");
	PObj *af = pdf_dict_raw(p->root, "AcroForm");
	if (pdf_dict_raw(pdf_resolve(p, af), "XFA")->t == PO_NULL || rootref->t != PO_REF) return;
	PObj *d;
	if (af->t == PO_REF) d = pdf_edit_obj(e, af->u.ref.num);
	else d = pdf_dict_raw(pdf_edit_obj(e, rootref->u.ref.num), "AcroForm");
	if (d->t == PO_DICT) pdf_dict_del(d, "XFA");
}

/* 這個欄位的每個 widget（物件編號）：欄位本身，或沒有 /T 的子項目 */
static int widgets_of(Pdf *p, int fieldnum, int *out, int max)
{
	PObj *f = pdf_load(p, fieldnum);
	PObj *kids = pdf_get(p, f, "Kids");
	int n = 0;
	if (pdf_len(kids) == 0) { out[n++] = fieldnum; return n; }
	for (int i = 0; i < pdf_len(kids) && n < max; i++) {
		PObj *r = kids->u.a.v[i];
		if (r->t != PO_REF) continue;
		PObj *k = pdf_resolve(p, r);
		if (pdf_dict_raw(k, "T")->t == PO_NULL) out[n++] = r->u.ref.num;
	}
	return n;
}

static void pb_rgb(PdfBuf *b, const double c[3], int stroke)
{
	pb_num(b, c[0]); pb_puts(b, " "); pb_num(b, c[1]); pb_puts(b, " "); pb_num(b, c[2]);
	pb_puts(b, stroke ? " RG\n" : " rg\n");
}

static int mk_color(Pdf *p, PObj *a, double c[3])
{
	int n = pdf_len(a);
	if (n == 1) { c[0] = c[1] = c[2] = pdf_num(pdf_at(p, a, 0), 0); return 1; }
	if (n == 3) { for (int i = 0; i < 3; i++) c[i] = pdf_num(pdf_at(p, a, i), 0); return 1; }
	if (n == 4) {
		double k = pdf_num(pdf_at(p, a, 3), 0);
		for (int i = 0; i < 3; i++) c[i] = (1 - pdf_num(pdf_at(p, a, i), 0)) * (1 - k);
		return 1;
	}
	return 0;
}

/* 下一個 UTF-8 字元的長度 */
static int u8len(const char *s)
{
	unsigned char c = (unsigned char)*s;
	return c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
}

/* 換行：先照 \n 切，再照寬度切（英文盡量在空白處斷，中文哪裡都能斷） */
static int wrap(PdfVFont *v, const char *s, double size, double maxw, char lines[][512], int maxl)
{
	int n = 0;
	while (*s && n < maxl) {
		const char *nl = strchr(s, '\n');
		size_t len = nl ? (size_t)(nl - s) : strlen(s);
		char para[4096];
		snprintf(para, sizeof para, "%.*s", (int)MIN(len, sizeof para - 1), s);
		const char *q = para;
		if (!*q) lines[n++][0] = 0;
		while (*q && n < maxl) {
			size_t k = 0, last_space = 0;
			char tmp[512];
			while (q[k]) {
				int l = u8len(q + k);
				if (k + (size_t)l >= sizeof tmp) break;
				memcpy(tmp, q, k + (size_t)l);
				tmp[k + l] = 0;
				if (k && pdf_vfont_width(v, tmp, size) > maxw) break;
				if (q[k] == ' ') last_space = k;
				k += (size_t)l;
			}
			if (q[k] && last_space && (unsigned char)q[k] < 0x80 && q[k] != ' ') k = last_space + 1;
			snprintf(lines[n++], 512, "%.*s", (int)k, q);
			q += k;
		}
		s += len;
		if (*s == '\n') s++;
	}
	return n;
}

/* 文字欄位、選單的外觀：底色、框線（照 /MK、/BS），字用向量字 */
static int text_ap(PdfEdit *e, PObj *w, const PdfFormField *f, const char *text, int *rotdeg)
{
	Pdf *p = pdf_edit_doc(e);
	PdfArena *ar = pdf_edit_arena(e);
	double r[4];
	if (!pdf_rect(p, pdf_get(p, w, "Rect"), r)) return 0;
	PObj *mk = pdf_get(p, w, "MK");
	int rot = ((int)pdf_int(pdf_get(p, mk, "R"), 0) % 360 + 360) % 360;
	double W = r[2] - r[0], H = r[3] - r[1];
	if (rot == 90 || rot == 270) { double t = W; W = H; H = t; }
	*rotdeg = rot;
	PdfBuf b = { 0 };
	pb_puts(&b, "/Tx BMC\nq\n");
	double bg[3], bc[3];
	if (mk_color(p, pdf_get(p, mk, "BG"), bg)) { pb_rgb(&b, bg, 0); pb_printf(&b, "0 0 "); pb_num(&b, W); pb_puts(&b, " "); pb_num(&b, H); pb_puts(&b, " re f\n"); }
	double bw = pdf_num(pdf_get(p, pdf_get(p, w, "BS"), "W"), 1);
	if (mk_color(p, pdf_get(p, mk, "BC"), bc) && bw > 0) {
		pb_rgb(&b, bc, 1);
		pb_num(&b, bw); pb_puts(&b, " w ");
		pb_num(&b, bw / 2); pb_puts(&b, " "); pb_num(&b, bw / 2); pb_puts(&b, " ");
		pb_num(&b, W - bw); pb_puts(&b, " "); pb_num(&b, H - bw); pb_puts(&b, " re S\n");
	} else bw = 0;
	double pad = MAX(2, bw * 2);
	pb_num(&b, bw); pb_puts(&b, " "); pb_num(&b, bw); pb_puts(&b, " "); pb_num(&b, W - 2 * bw); pb_puts(&b, " "); pb_num(&b, H - 2 * bw);
	pb_puts(&b, " re W n\n");
	PdfVFont *v = pdf_vfont_open(NULL, 0);
	if (v && text && *text) {
		/* 密碼欄位：用 * 代替 */
		char shown[4096];
		if (f->password) {
			size_t k = 0;
			for (const char *c = text; *c && k < sizeof shown - 1; c += u8len(c)) shown[k++] = '*';
			shown[k] = 0;
		} else snprintf(shown, sizeof shown, "%s", text);
		pb_rgb(&b, f->rgb, 0);
		double fs = f->font_size;
		double avail_w = W - 2 * pad, avail_h = H - 2 * bw;
		if (f->type == PFF_LIST && f->nopts > 0) {
			/* 清單：每個選項一行，選到的那一行加底色 */
			if (fs <= 0) fs = 12;
			double lh = fs * 1.15, y = H - bw;
			for (int i = 0; i < f->nopts && y - lh > -lh; i++, y -= lh) {
				if (!strcmp(f->opts[i], shown)) {
					static const double sel[3] = { 0.6, 0.75, 0.95 };
					pb_rgb(&b, sel, 0);
					pb_num(&b, bw); pb_puts(&b, " "); pb_num(&b, y - lh); pb_puts(&b, " "); pb_num(&b, W - 2 * bw); pb_puts(&b, " ");
					pb_num(&b, lh); pb_puts(&b, " re f\n");
					pb_rgb(&b, f->rgb, 0);
				}
				pdf_vfont_path(v, &b, f->opts[i], pad, y - lh + (lh - fs * 0.72) / 2 + fs * 0.06, fs);
				pb_puts(&b, "f\n");
			}
		} else if (f->comb && f->maxlen > 0 && !f->multiline) {
			/* 格子：每個字放在自己的格子中間 */
			double cell = W / f->maxlen;
			if (fs <= 0) fs = MIN(avail_h * 0.7, cell * 0.9);
			int i = 0;
			for (const char *c = shown; *c && i < f->maxlen; i++) {
				char ch[8];
				int l = u8len(c);
				snprintf(ch, sizeof ch, "%.*s", l, c);
				c += l;
				double cw = pdf_vfont_width(v, ch, fs);
				pdf_vfont_path(v, &b, ch, i * cell + (cell - cw) / 2, (H - fs * 0.7) / 2, fs);
			}
		} else if (f->multiline) {
			if (fs <= 0) fs = MIN(12, MAX(4, avail_h * 0.7));
			char (*lines)[512] = malloc(64 * 512);
			int nl = 0;
			for (int tries = 0; lines && tries < 12; tries++) {
				nl = wrap(v, shown, fs, avail_w, lines, 64);
				if (f->font_size > 0 || nl * fs * 1.15 <= avail_h || fs <= 4) break;
				fs *= 0.9;   /* 自動字級：放不下就縮小 */
			}
			double y = H - bw - pad - fs * 0.8;
			for (int i = 0; lines && i < nl; i++, y -= fs * 1.15) {
				double lw = pdf_vfont_width(v, lines[i], fs);
				double x = f->align == 1 ? (W - lw) / 2 : f->align == 2 ? W - pad - lw : pad;
				pdf_vfont_path(v, &b, lines[i], x, y, fs);
			}
			free(lines);
		} else {
			for (char *c = shown; *c; c++) if (*c == '\n' || *c == '\r') *c = ' ';
			if (fs <= 0) {
				fs = MIN(12, MAX(4, avail_h * 0.7));
				double tw = pdf_vfont_width(v, shown, fs);
				if (tw > avail_w && tw > 0) fs = MAX(4, fs * avail_w / tw);
			}
			double lw = pdf_vfont_width(v, shown, fs);
			double x = f->align == 1 ? (W - lw) / 2 : f->align == 2 ? W - pad - lw : pad;
			pdf_vfont_path(v, &b, shown, x, (H - fs * 0.72) / 2 + fs * 0.06, fs);
		}
		pb_puts(&b, "f\n");
	}
	if (v) pdf_vfont_close(v);
	pb_puts(&b, "Q\nEMC\n");
	PObj *d = pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, d, "Type", pdf_new_name(ar, "XObject"));
	pdf_dict_put(ar, d, "Subtype", pdf_new_name(ar, "Form"));
	double bbox[4] = { 0, 0, W, H };
	pdf_dict_put(ar, d, "BBox", pdf_new_nums(ar, bbox, 4));
	pdf_dict_put(ar, d, "Resources", pdf_new(ar, PO_DICT));
	if (rot) {
		double m[6] = { 1, 0, 0, 1, 0, 0 };
		if (rot == 90) { m[0] = 0; m[1] = 1; m[2] = -1; m[3] = 0; }
		else if (rot == 180) { m[0] = -1; m[3] = -1; }
		else { m[0] = 0; m[1] = -1; m[2] = 1; m[3] = 0; }
		pdf_dict_put(ar, d, "Matrix", pdf_new_nums(ar, m, 6));
	}
	int num = b.err ? 0 : pdf_edit_stream(e, d, b.b, b.n, 1);
	pb_free(&b);
	return num;
}

/* 可以改的 AcroForm 字典 */
static PObj *af_rw(PdfEdit *e)
{
	Pdf *p = pdf_edit_doc(e);
	PObj *rootref = pdf_dict_raw(p->trailer, "Root"), *af = pdf_dict_raw(p->root, "AcroForm");
	if (af->t == PO_REF) { PObj *d = pdf_edit_obj(e, af->u.ref.num); return d->t == PO_DICT ? d : NULL; }
	if (af->t != PO_DICT || rootref->t != PO_REF) return NULL;
	PObj *d = pdf_dict_raw(pdf_edit_obj(e, rootref->u.ref.num), "AcroForm");
	return d->t == PO_DICT ? d : NULL;
}

static int text_ap(PdfEdit *e, PObj *w, const PdfFormField *f, const char *text, int *rotdeg);
static void check_ap(PdfEdit *e, int wnum, const char *on, const double rgb[3]);

/* NeedAppearances = true 的表單：別的程式會照它自己的字型重畫外觀（中文常常會不見），
 * 我們填的第一個欄位之前，先幫還沒有外觀的欄位都做好外觀，再把它關掉（同一次修改只做一次） */
static void settle(PdfEdit *e)
{
	Pdf *p = pdf_edit_doc(e);
	PdfArena *ar = pdf_edit_arena(e);
	PObj *af = pdf_resolve(p, pdf_dict_raw(p->root, "AcroForm"));
	if (!pdf_bool(pdf_get(p, af, "NeedAppearances"), 0)) return;
	PObj *afw = af_rw(e);
	if (!afw || !pdf_bool(pdf_dict_raw(afw, "NeedAppearances"), 0)) return;
	for (int pg = 0; pg < p->npages; pg++) {
		PdfFormField *f;
		int n = pdf_form_list(p, pg, &f);
		for (int i = 0; i < n; i++) {
			if (!f[i].widget) continue;
			PObj *w = pdf_load(p, f[i].widget), *ap = pdf_get(p, pdf_get(p, w, "AP"), "N");
			if (ap->t == PO_STREAM || ap->t == PO_DICT) continue;
			if (f[i].type == PFF_CHECK) {
				check_ap(e, f[i].widget, "Yes", f[i].rgb);
				PObj *wd = pdf_edit_obj(e, f[i].widget);
				if (wd->t == PO_DICT) pdf_dict_put(ar, wd, "AS", pdf_new_name(ar, strcmp(f[i].value, "Off") && f[i].value[0] ? "Yes" : "Off"));
			} else if (f[i].type != PFF_RADIO) {
				const char *shown = f[i].value;
				for (int k = 0; k < f[i].nopts; k++) if (!strcmp(f[i].exports[k], shown)) { shown = f[i].opts[k]; break; }
				int rot = 0, num = text_ap(e, w, &f[i], shown, &rot);
				PObj *wd = num ? pdf_edit_obj(e, f[i].widget) : &pdf_null;
				if (wd->t == PO_DICT) {
					PObj *apd = pdf_new(ar, PO_DICT);
					pdf_dict_put(ar, apd, "N", pdf_ref(ar, num));
					pdf_dict_put(ar, wd, "AP", apd);
				}
			}
		}
		pdf_form_free(f, n);
	}
	PObj *no = pdf_new(ar, PO_BOOL);
	no->u.b = 0;
	pdf_dict_put(ar, afw, "NeedAppearances", no);
}

int pdf_form_set_text(PdfEdit *e, const PdfFormField *f, const char *utf8, char *err, size_t en)
{
	Pdf *p = pdf_edit_doc(e);
	PdfArena *ar = pdf_edit_arena(e);
	if (f->readonly || !f->field) { snprintf(err, en, "readonly"); return -1; }
	settle(e);
	/* 選單：存匯出值，外觀顯示選項的字 */
	const char *shown = utf8, *val = utf8;
	if (f->type == PFF_COMBO || f->type == PFF_LIST)
		for (int i = 0; i < f->nopts; i++)
			if (!strcmp(f->exports[i], utf8) || !strcmp(f->opts[i], utf8)) { val = f->exports[i]; shown = f->opts[i]; break; }
	char cut[4096];
	if (f->maxlen > 0 && f->type == PFF_TEXT) {   /* 最多幾個字 */
		size_t k = 0;
		int c = 0;
		while (val[k] && c < f->maxlen && k < sizeof cut - 5) { k += (size_t)u8len(val + k); c++; }
		snprintf(cut, sizeof cut, "%.*s", (int)k, val);
		val = shown = cut;
	}
	PObj *fd = pdf_edit_obj(e, f->field);
	if (fd->t != PO_DICT) { snprintf(err, en, "field"); return -1; }
	pdf_dict_put(ar, fd, "V", pdf_new_text(ar, val));
	if (f->type == PFF_LIST) pdf_dict_del(fd, "I");
	int ws[64];
	int nw = widgets_of(p, f->field, ws, 64);
	for (int i = 0; i < nw; i++) {
		PObj *w = pdf_load(p, ws[i]);
		int rot = 0, ap = text_ap(e, w, f, shown, &rot);
		if (!ap) continue;
		PObj *wd = pdf_edit_obj(e, ws[i]);
		if (wd->t != PO_DICT) continue;
		PObj *apd = pdf_new(ar, PO_DICT);
		pdf_dict_put(ar, apd, "N", pdf_ref(ar, ap));
		pdf_dict_put(ar, wd, "AP", apd);
	}
	drop_xfa(e);
	return 0;
}

/* 沒有外觀的勾選框：做一組（打勾／空白） */
static void check_ap(PdfEdit *e, int wnum, const char *on, const double rgb[3])
{
	Pdf *p = pdf_edit_doc(e);
	PdfArena *ar = pdf_edit_arena(e);
	PObj *w = pdf_load(p, wnum);
	double r[4];
	if (!pdf_rect(p, pdf_get(p, w, "Rect"), r)) return;
	double W = r[2] - r[0], H = r[3] - r[1], s = MIN(W, H);
	/* 底色與框（照 /MK），打勾與空白兩張都有 */
	PdfBuf frame = { 0 };
	PObj *mk = pdf_get(p, w, "MK");
	double bg[3], bc[3];
	if (mk_color(p, pdf_get(p, mk, "BG"), bg)) { pb_rgb(&frame, bg, 0); pb_puts(&frame, "0 0 "); pb_num(&frame, W); pb_puts(&frame, " "); pb_num(&frame, H); pb_puts(&frame, " re f\n"); }
	if (mk_color(p, pdf_get(p, mk, "BC"), bc)) {
		pb_rgb(&frame, bc, 1);
		pb_puts(&frame, "1 w 0.5 0.5 "); pb_num(&frame, W - 1); pb_puts(&frame, " "); pb_num(&frame, H - 1); pb_puts(&frame, " re S\n");
	}
	PdfBuf b = { 0 };
	if (frame.n) pb_put(&b, frame.b, frame.n);
	pb_puts(&b, "q\n");
	pb_rgb(&b, rgb, 1);
	pb_num(&b, MAX(0.8, s * 0.1)); pb_puts(&b, " w 1 J 1 j\n");
	pb_num(&b, (W - s) / 2 + s * 0.2); pb_puts(&b, " "); pb_num(&b, (H - s) / 2 + s * 0.52); pb_puts(&b, " m ");
	pb_num(&b, (W - s) / 2 + s * 0.42); pb_puts(&b, " "); pb_num(&b, (H - s) / 2 + s * 0.28); pb_puts(&b, " l ");
	pb_num(&b, (W - s) / 2 + s * 0.8); pb_puts(&b, " "); pb_num(&b, (H - s) / 2 + s * 0.75); pb_puts(&b, " l S\nQ\n");
	double bbox[4] = { 0, 0, W, H };
	PObj *d1 = pdf_new(ar, PO_DICT), *d0 = pdf_new(ar, PO_DICT);
	PObj *dicts[2] = { d1, d0 };
	for (int i = 0; i < 2; i++) {
		pdf_dict_put(ar, dicts[i], "Type", pdf_new_name(ar, "XObject"));
		pdf_dict_put(ar, dicts[i], "Subtype", pdf_new_name(ar, "Form"));
		pdf_dict_put(ar, dicts[i], "BBox", pdf_new_nums(ar, bbox, 4));
		pdf_dict_put(ar, dicts[i], "Resources", pdf_new(ar, PO_DICT));
	}
	int n1 = pdf_edit_stream(e, d1, b.b, b.n, 1), n0 = pdf_edit_stream(e, d0, frame.n ? (const char *)frame.b : "", frame.n, 1);
	pb_free(&b);
	pb_free(&frame);
	PObj *wd = pdf_edit_obj(e, wnum);
	if (wd->t != PO_DICT) return;
	PObj *nd = pdf_new(ar, PO_DICT), *apd = pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, nd, pa_strndup(ar, on, strlen(on)), pdf_ref(ar, n1));   /* 字典的鍵不會複製：放進 arena */
	pdf_dict_put(ar, nd, "Off", pdf_ref(ar, n0));
	pdf_dict_put(ar, apd, "N", nd);
	pdf_dict_put(ar, wd, "AP", apd);
}

int pdf_form_set_check(PdfEdit *e, const PdfFormField *f, int on, char *err, size_t en)
{
	Pdf *p = pdf_edit_doc(e);
	PdfArena *ar = pdf_edit_arena(e);
	if (f->readonly || !f->field) { snprintf(err, en, "readonly"); return -1; }
	settle(e);
	char mine[64];
	snprintf(mine, sizeof mine, "%s", f->on[0] ? f->on : "Yes");
	if (!f->on[0] && f->widget) check_ap(e, f->widget, mine, f->rgb);
	PObj *fd = pdf_edit_obj(e, f->field);
	if (fd->t != PO_DICT) { snprintf(err, en, "field"); return -1; }
	pdf_dict_put(ar, fd, "V", pdf_new_name(ar, on ? mine : "Off"));
	/* 同一個欄位的每個 widget：on 狀態跟這個一樣的打開，其他關掉（圓形按鈕一次只會有一個） */
	int ws[64];
	int nw = widgets_of(p, f->field, ws, 64);
	for (int i = 0; i < nw; i++) {
		char st[64];
		if (ws[i] == f->widget && !f->on[0]) snprintf(st, sizeof st, "%s", mine);
		else on_state(p, pdf_load(p, ws[i]), st, sizeof st);
		PObj *wd = pdf_edit_obj(e, ws[i]);
		if (wd->t != PO_DICT) continue;
		pdf_dict_put(ar, wd, "AS", pdf_new_name(ar, on && st[0] && !strcmp(st, mine) ? mine : "Off"));
	}
	drop_xfa(e);
	return 0;
}
