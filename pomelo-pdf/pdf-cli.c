/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-cli.c — 命令列：測試與批次用（pomelo-pdf --render／--text／--info；寫檔：--pages／--merge／--rotate／--number／--annots；
 * 表單：--form／--fill；數位簽章：--mkid／--sign／--sign-card／--cards／--verify（環境變數 PDF_TSA = 時間戳記伺服器）；編輯內容：--edit-text／--add-text／--wm） */
#define _GNU_SOURCE
#include "pdf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

/* 改字、加字用的字型：環境變數 PDF_FONT＝sans／serif／kai（沒設＝自動）、PDF_BOLD＝0／1（沒設＝自動） */
static int cli_font(void)
{
	const char *f = getenv("PDF_FONT");
	return !f ? PF_AUTO : !strcmp(f, "sans") ? PF_SANS : !strcmp(f, "serif") ? PF_SERIF : !strcmp(f, "kai") ? PF_KAI : PF_AUTO;
}
static int cli_bold(void) { const char *b = getenv("PDF_BOLD"); return b ? atoi(b) : -1; }

static Pdf *cli_open(const char *path, const char *pw)
{
	char err[256] = "";
	PdfData *d = pdf_data_load(path, err, sizeof err);
	if (!d) { fprintf(stderr, "%s: %s\n", path, err); return NULL; }
	Pdf *p = pdf_open(d, err, sizeof err);
	pdf_data_unref(d);
	if (!p) { fprintf(stderr, "%s: %s\n", path, err); return NULL; }
	if (p->need_password && !pdf_unlock(p, pw ? pw : "")) { fprintf(stderr, "%s: 需要密碼\n", path); pdf_close(p); return NULL; }
	return p;
}

static void put_utf8(FILE *f, unsigned u)
{
	if (u < 0x80) fputc((int)u, f);
	else if (u < 0x800) { fputc(0xc0 | (int)(u >> 6), f); fputc(0x80 | (int)(u & 63), f); }
	else if (u < 0x10000) { fputc(0xe0 | (int)(u >> 12), f); fputc(0x80 | (int)(u >> 6 & 63), f); fputc(0x80 | (int)(u & 63), f); }
	else { fputc(0xf0 | (int)(u >> 18), f); fputc(0x80 | (int)(u >> 12 & 63), f); fputc(0x80 | (int)(u >> 6 & 63), f); fputc(0x80 | (int)(u & 63), f); }
}

static void print_outline(PdfOutline *o, int depth)
{
	for (; o; o = o->next) {
		printf("%*s%s → %s%d%s\n", depth * 2, "", o->title, o->uri ? o->uri : "第 ", o->uri ? 0 : o->page + 1, o->uri ? "" : " 頁");
		print_outline(o->kids, depth + 1);
	}
}

static int write_file(const char *path, const unsigned char *b, size_t n)
{
	FILE *f = fopen(path, "wb");
	if (!f) { perror(path); return 1; }
	int bad = fwrite(b, 1, n, f) != n;
	if (fclose(f)) bad = 1;
	return bad;
}

/* 頁碼範圍「3,1-2,5」→ 從 0 起的頁碼；r90 這類後綴 = 旋轉 */
static int parse_pages(const char *spec, int npages, PdfPick *out, int max, Pdf *src)
{
	int n = 0;
	const char *s = spec;
	while (*s && n < max) {
		char *e;
		long a = strtol(s, &e, 10), b = a;
		if (e == s) break;
		s = e;
		if (*s == '-') { s++; b = strtol(s, &e, 10); if (e == s) b = npages; s = e; }
		int rot = 0;
		if (*s == 'r') { s++; rot = (int)strtol(s, &e, 10); s = e; }
		for (long i = a; a <= b ? i <= b : i >= b; i += a <= b ? 1 : -1)
			if (i >= 1 && i <= npages && n < max) out[n++] = (PdfPick){ src, (int)i - 1, rot, 0, 0 };
		if (*s == ',') s++;
	}
	return n;
}

/* 回傳 -1 = 不是命令列模式 */
int pdf_cli(int argc, char **argv)
{
	if (argc < 2) return -1;
	if (!strcmp(argv[1], "--pages") && argc >= 5) {
		/* --pages 輸入 輸出 頁碼範圍 [密碼]：重新組合（刪除、重排、擷取、旋轉） */
		Pdf *p = cli_open(argv[2], argc > 5 ? argv[5] : NULL);
		if (!p) return 1;
		PdfPick *pk = calloc((size_t)p->npages * 4 + 16, sizeof *pk);
		int n = parse_pages(argv[4], p->npages, pk, p->npages * 4 + 16, p);
		PdfComposeOpts o = { .base = p };
		char err[256] = "";
		size_t len;
		unsigned char *b = pdf_compose(pk, n, &o, &len, err, sizeof err);
		int r = b ? write_file(argv[3], b, len) : (fprintf(stderr, "%s\n", err), 1);
		free(b);
		free(pk);
		pdf_close(p);
		return r;
	}
	if (!strcmp(argv[1], "--merge") && argc >= 4) {
		/* --merge 輸出 輸入… */
		int nf = argc - 3, total = 0;
		Pdf **ps = calloc((size_t)nf, sizeof *ps);
		const char **titles = calloc((size_t)nf, sizeof *titles);
		for (int i = 0; i < nf; i++) {
			if (!(ps[i] = cli_open(argv[3 + i], NULL))) return 1;
			total += ps[i]->npages;
			const char *b = strrchr(argv[3 + i], '/');
			titles[i] = b ? b + 1 : argv[3 + i];
		}
		PdfPick *pk = calloc((size_t)total + 1, sizeof *pk);
		int n = 0;
		for (int i = 0; i < nf; i++) for (int k = 0; k < ps[i]->npages; k++) pk[n++] = (PdfPick){ ps[i], k, 0, 0, 0 };
		PdfComposeOpts o = { .srcs = ps, .titles = titles, .nsrcs = nf };
		char err[256] = "";
		size_t len;
		unsigned char *b = pdf_compose(pk, n, &o, &len, err, sizeof err);
		int r = b ? write_file(argv[2], b, len) : (fprintf(stderr, "%s\n", err), 1);
		free(b);
		free(pk);
		for (int i = 0; i < nf; i++) pdf_close(ps[i]);
		free(ps);
		free(titles);
		return r;
	}
	if (!strcmp(argv[1], "--number") && argc >= 6) {
		/* --number 輸入 輸出 格式 位置(0～5) [密碼]：加頁碼（附加更新） */
		Pdf *p = cli_open(argv[2], argc > 6 ? argv[6] : NULL);
		if (!p) return 1;
		PdfEdit *e = pdf_edit_new(p);
		PdfNumberOpts o = { .fmt = argv[4], .pos = atoi(argv[5]), .size = 10, .margin = 28, .from = 0, .to = -1, .start = 1 };
		char err[256] = "";
		size_t len;
		unsigned char *b = pdf_stamp_numbers(e, &o, err, sizeof err) ? NULL : pdf_edit_save(e, &len, err, sizeof err);
		int r = b ? write_file(argv[3], b, len) : (fprintf(stderr, "%s\n", err), 1);
		free(b);
		pdf_edit_free(e);
		pdf_close(p);
		return r;
	}
	if (!strcmp(argv[1], "--annots") && argc >= 4) {
		/* --annots 輸入 輸出 [密碼]：第一頁加上每一種註解（測試用） */
		Pdf *p = cli_open(argv[2], argc > 4 ? argv[4] : NULL);
		if (!p) return 1;
		PdfEdit *e = pdf_edit_new(p);
		char err[256] = "";
		double m[6], w, h;
		pdf_page_visual(p, 0, m, &w, &h);
		#define V(vx, vy, ox, oy) (*(ox) = m[0] * (vx) + m[2] * (vy) + m[4], *(oy) = m[1] * (vx) + m[3] * (vy) + m[5])
		int fails = 0;
		/* 第一行字：螢光筆；第二行：底線；第三行：刪除線 */
		PdfText t;
		pdf_page_text(p, 0, &t);
		int line = 0, start = 0;
		for (int i = 0; i <= t.n && line < 3; i++) {
			if (i < t.n && !(t.c[i].newline && i > start)) continue;
			double q[8] = { 1e9, -1e9, -1e9, -1e9, 1e9, 1e9, -1e9, 1e9 };
			double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
			for (int k = start; k < i; k++) { if (t.c[k].x0 < x0) x0 = t.c[k].x0; if (t.c[k].y0 < y0) y0 = t.c[k].y0; if (t.c[k].x1 > x1) x1 = t.c[k].x1; if (t.c[k].y1 > y1) y1 = t.c[k].y1; }
			q[0] = x0; q[1] = y1; q[2] = x1; q[3] = y1; q[4] = x0; q[5] = y0; q[6] = x1; q[7] = y0;
			PdfAnnotSpec s = { .type = line == 0 ? PA_HIGHLIGHT : line == 1 ? PA_UNDERLINE : PA_STRIKEOUT, .quads = q, .nquads = 1,
			                   .rgb = { line == 0 ? 1 : 0.9, line == 0 ? 0.85 : 0.1, line == 0 ? 0 : 0.1 }, .author = "測試" };
			if (x1 > x0 && pdf_annot_add(e, 0, &s, err, sizeof err) < 0) fails++;
			line++;
			start = i;
		}
		pdf_text_free(&t);
		double x, y;
		V(w * 0.1, h * 0.5, &x, &y);
		PdfAnnotSpec note = { .type = PA_NOTE, .rect = { x, y }, .rgb = { 1, 0.85, 0.2 }, .text = "便利貼的內容", .author = "測試" };
		if (pdf_annot_add(e, 0, &note, err, sizeof err) < 0) fails++;
		V(w * 0.2, h * 0.5, &x, &y);
		PdfAnnotSpec ft = { .type = PA_FREETEXT, .rect = { x, y }, .rgb = { 0.8, 0, 0 }, .font_size = 14, .text = "文字方塊 Free text\n第二行 123" };
		if (pdf_annot_add(e, 0, &ft, err, sizeof err) < 0) fails++;
		double sq[4], a0, b0, a1, b1;
		V(w * 0.1, h * 0.3, &a0, &b0); V(w * 0.3, h * 0.4, &a1, &b1);
		sq[0] = a0 < a1 ? a0 : a1; sq[1] = b0 < b1 ? b0 : b1; sq[2] = a0 < a1 ? a1 : a0; sq[3] = b0 < b1 ? b1 : b0;
		PdfAnnotSpec box = { .type = PA_SQUARE, .rgb = { 0, 0.4, 1 }, .width = 2 };
		memcpy(box.rect, sq, sizeof sq);
		if (pdf_annot_add(e, 0, &box, err, sizeof err) < 0) fails++;
		PdfAnnotSpec ell = box;
		ell.type = PA_CIRCLE;
		ell.rgb[0] = 0; ell.rgb[1] = 0.6; ell.rgb[2] = 0.2;
		if (pdf_annot_add(e, 0, &ell, err, sizeof err) < 0) fails++;
		PdfAnnotSpec ar = { .type = PA_ARROW, .rgb = { 0.9, 0.2, 0.6 }, .width = 2 };
		V(w * 0.4, h * 0.3, &ar.line[0], &ar.line[1]); V(w * 0.6, h * 0.4, &ar.line[2], &ar.line[3]);
		if (pdf_annot_add(e, 0, &ar, err, sizeof err) < 0) fails++;
		/* 畫筆：一條波浪線 */
		double wave[80];
		for (int i = 0; i < 40; i++) V(w * 0.1 + i * w * 0.01, h * 0.2 + sin(i * 0.5) * 12, &wave[2 * i], &wave[2 * i + 1]);
		const double *strokes[1] = { wave };
		int ns[1] = { 40 };
		PdfAnnotSpec ink = { .type = PA_INK, .ink = strokes, .nink = ns, .nstrokes = 1, .rgb = { 0.2, 0.2, 0.8 }, .width = 2 };
		if (pdf_annot_add(e, 0, &ink, err, sizeof err) < 0) fails++;
		/* 手寫簽名：0～1 的比例 */
		double sig[60];
		for (int i = 0; i < 30; i++) { sig[2 * i] = i / 29.0; sig[2 * i + 1] = 0.5 + 0.4 * sin(i * 0.7) * (1 - i / 40.0); }
		const double *ss[1] = { sig };
		int sn[1] = { 30 };
		PdfAnnotSpec sg = { .type = PA_SIGN_INK, .rect = { w * 0.6, h * 0.1, w * 0.9, h * 0.18 }, .ink = ss, .nink = sn, .nstrokes = 1, .rgb = { 0, 0, 0.5 }, .width = 1.5 };
		if (pdf_annot_add(e, 0, &sg, err, sizeof err) < 0) fails++;
		/* 簽名圖片：畫一個半透明的紅色圓 */
		cairo_surface_t *img = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 120, 60);
		cairo_t *cr = cairo_create(img);
		cairo_set_source_rgba(cr, 0.8, 0, 0, 0.8);
		cairo_arc(cr, 60, 30, 28, 0, 6.2832);
		cairo_fill(cr);
		cairo_destroy(cr);
		PdfAnnotSpec si = { .type = PA_SIGN_IMAGE, .rect = { w * 0.6, h * 0.22, w * 0.8, h * 0.22 + w * 0.1 }, .image = img };
		if (pdf_annot_add(e, 0, &si, err, sizeof err) < 0) fails++;
		cairo_surface_destroy(img);
		#undef V
		size_t len;
		unsigned char *b = fails ? NULL : pdf_edit_save(e, &len, err, sizeof err);
		int r = b ? write_file(argv[3], b, len) : (fprintf(stderr, "%s\n", err), 1);
		free(b);
		pdf_edit_free(e);
		pdf_close(p);
		return r;
	}
	if (!strcmp(argv[1], "--mkid") && argc >= 5) {
		/* --mkid 輸出.p12 名稱 密碼 [email] [組織]：建立自簽的數位識別碼 */
		char err[256] = "";
		if (pdf_digital_id_create(argv[2], argv[3], argc > 5 ? argv[5] : NULL, argc > 6 ? argv[6] : NULL, argv[4], err, sizeof err)) { fprintf(stderr, "%s\n", err); return 1; }
		return 0;
	}
	if (!strcmp(argv[1], "--sign") && argc >= 6) {
		/* --sign 輸入 輸出 識別碼.p12 密碼 [頁 x0 y0 x1 y1 [原因 [地點]]]｜--sign … 密碼 field:欄位名稱：數位簽章（附加更新） */
		Pdf *p = cli_open(argv[2], getenv("PDF_PASSWORD"));
		if (!p) return 1;
		char err[256] = "";
		PdfSigner *sg = pdf_signer_load(argv[4], argv[5], err, sizeof err);
		if (!sg) { fprintf(stderr, "%s\n", err); pdf_close(p); return 1; }
		PdfSignOpts o = { .page = 0, .ink_rgb = { 0, 0, 0.5 }, .tsa_url = getenv("PDF_TSA") };
		if (argc > 6 && !strncmp(argv[6], "field:", 6)) o.field = argv[6] + 6;
		else if (argc > 10) {
			o.page = atoi(argv[6]) - 1;
			for (int i = 0; i < 4; i++) o.rect[i] = atof(argv[7 + i]);
			if (argc > 11) o.reason = argv[11];
			if (argc > 12) o.location = argv[12];
		}
		size_t len;
		unsigned char *b = pdf_sign(p, sg, &o, &len, err, sizeof err);
		int r = b ? write_file(argv[3], b, len) : (fprintf(stderr, "%s\n", err), 1);
		free(b);
		pdf_signer_free(sg);
		pdf_close(p);
		return r;
	}
	if (!strcmp(argv[1], "--cards")) {
		/* --cards [all]：列出讀卡機上的憑證（all = 連 CA 憑證都列） */
		PdfCardCert *c;
		char err[64];
		int n = pdf_card_scan(getenv("PDF_PKCS11"), argc > 2 && !strcmp(argv[2], "all"), &c, err, sizeof err);
		for (int i = 0; i < n; i++)
			printf("%d. %s（%s 發）卡片=%s 到期=%s 模組=%s 讀卡機鍵盤=%d\n", i + 1, c[i].subject, c[i].issuer, c[i].token, c[i].valid_to, c[i].module, c[i].pinpad);
		if (!n) printf("沒有：%s\n", err);
		pdf_card_free(c);
		return n ? 0 : 1;
	}
	if (!strcmp(argv[1], "--sign-card") && argc >= 5) {
		/* --sign-card 輸入 輸出 PIN [第幾張憑證] [頁 x0 y0 x1 y1]：用讀卡機上的憑證簽 */
		Pdf *p = cli_open(argv[2], getenv("PDF_PASSWORD"));
		if (!p) return 1;
		PdfCardCert *c;
		char err[256] = "";
		int n = pdf_card_scan(getenv("PDF_PKCS11"), 0, &c, err, sizeof err), k = argc > 5 ? atoi(argv[5]) - 1 : 0;
		if (k < 0 || k >= n) { fprintf(stderr, "沒有讀卡機上的憑證：%s\n", err); pdf_card_free(c); pdf_close(p); return 1; }
		PdfSigner *sg = pdf_signer_card(&c[k], argv[4], err, sizeof err);
		pdf_card_free(c);
		if (!sg) { fprintf(stderr, "%s\n", err); pdf_close(p); return 1; }
		PdfSignOpts o = { .page = 0, .ink_rgb = { 0, 0, 0.5 }, .tsa_url = getenv("PDF_TSA") };
		if (argc > 10) { o.page = atoi(argv[6]) - 1; for (int i = 0; i < 4; i++) o.rect[i] = atof(argv[7 + i]); }
		size_t len;
		unsigned char *b = pdf_sign(p, sg, &o, &len, err, sizeof err);
		int r = b ? write_file(argv[3], b, len) : (fprintf(stderr, "%s\n", err), 1);
		free(b);
		pdf_signer_free(sg);
		pdf_close(p);
		return r;
	}
	if (!strcmp(argv[1], "--form") && argc >= 3) {
		/* --form 檔案：列出可以填的欄位與目前的值 */
		Pdf *p = cli_open(argv[2], getenv("PDF_PASSWORD"));
		if (!p) return 1;
		static const char *tn[] = { "文字", "勾選", "圓形", "下拉", "清單" };
		for (int pg = 0; pg < p->npages; pg++) {
			PdfFormField *f;
			int n = pdf_form_list(p, pg, &f);
			for (int i = 0; i < n; i++) {
				printf("%d. 第 %d 頁 %s [%s] 值=%s", i + 1, pg + 1, f[i].name, tn[f[i].type], f[i].value);
				if (f[i].on[0]) printf(" on=%s%s", f[i].on, f[i].checked ? "（勾）" : "");
				if (f[i].readonly) printf(" 唯讀");
				if (f[i].multiline) printf(" 多行");
				if (f[i].maxlen) printf(" 最多%d", f[i].maxlen);
				for (int k = 0; k < f[i].nopts; k++) printf("%s%s", k ? "、" : " 選項：", f[i].opts[k]);
				printf("\n");
			}
			pdf_form_free(f, n);
		}
		printf("可以填的欄位：%d\n", pdf_form_count(p));
		pdf_close(p);
		return 0;
	}
	if (!strcmp(argv[1], "--fill") && argc >= 5) {
		/* --fill 輸入 輸出 名稱=值 …：填表單（勾選框、圓形按鈕的值寫 on 狀態名稱、on 或 off） */
		Pdf *p = cli_open(argv[2], getenv("PDF_PASSWORD"));
		if (!p) return 1;
		PdfEdit *e = pdf_edit_new(p);
		char err[256] = "";
		int bad = 0;
		for (int a = 4; a < argc; a++) {
			char *eq = strchr(argv[a], '=');
			if (!eq) continue;
			*eq = 0;
			const char *nm = argv[a], *val = eq + 1;
			int done = 0;
			for (int pg = 0; pg < p->npages && !done; pg++) {
				PdfFormField *f;
				int n = pdf_form_list(p, pg, &f);
				for (int i = 0; i < n && !done; i++) {
					if (strcmp(f[i].name, nm)) continue;
					if (f[i].type == PFF_CHECK || f[i].type == PFF_RADIO) {
						if (!strcmp(val, "on") || !strcmp(val, "off")) { done = 1; bad |= pdf_form_set_check(e, &f[i], !strcmp(val, "on"), err, sizeof err) != 0; }
						else if (!strcmp(val, f[i].on)) { done = 1; bad |= pdf_form_set_check(e, &f[i], 1, err, sizeof err) != 0; }
					} else { done = 1; bad |= pdf_form_set_text(e, &f[i], val, err, sizeof err) != 0; }
				}
				pdf_form_free(f, n);
			}
			if (!done) { fprintf(stderr, "找不到欄位：%s=%s\n", nm, val); bad = 1; }
		}
		size_t len;
		unsigned char *b = bad ? NULL : pdf_edit_save(e, &len, err, sizeof err);
		pdf_edit_free(e);
		int r = b ? write_file(argv[3], b, len) : (fprintf(stderr, "%s\n", err), 1);
		free(b);
		pdf_close(p);
		return r;
	}
	if (!strcmp(argv[1], "--verify") && argc >= 3) {
		/* --verify 檔案 [密碼] [信任的憑證資料夾]：列出簽章與驗證結果 */
		Pdf *p = cli_open(argv[2], argc > 3 ? argv[3] : NULL);
		if (!p) return 1;
		PdfSigInfo *s;
		int n = pdf_sig_list(p, argc > 3 ? argv[3] : "", argc > 4 ? argv[4] : NULL, &s);
		static const char *st[] = { "未簽", "有效", "被竄改", "範圍不正常", "不支援" };
		int bad = 0;
		for (int i = 0; i < n; i++) {
			char t[64] = "";
			if (s[i].sign_time) { struct tm tm; localtime_r(&s[i].sign_time, &tm); strftime(t, sizeof t, "%Y-%m-%d %H:%M:%S", &tm); }
			printf("%d. %s 第 %d 頁 %s 簽署人=%s 發證=%s 時間=%s 格式=%s 涵蓋全部=%d 之後修改=%d 信任=%d%s%s%s\n", i + 1, s[i].field, s[i].page + 1,
			       st[s[i].status], s[i].signer, s[i].issuer, t, s[i].subfilter, s[i].covers_all, s[i].later, s[i].trusted,
			       s[i].trust_msg[0] ? "（" : "", s[i].trust_msg, s[i].trust_msg[0] ? "）" : "");
			if (s[i].reason[0] || s[i].location[0]) printf("   原因=%s 地點=%s\n", s[i].reason, s[i].location);
			if (s[i].timestamp) {
				char tt[64] = "";
				if (s[i].ts_time) { struct tm tm; localtime_r(&s[i].ts_time, &tm); strftime(tt, sizeof tt, "%Y-%m-%d %H:%M:%S", &tm); }
				printf("   時間戳記：%s 時間=%s 伺服器=%s 信任=%d\n", s[i].ts_ok ? "正確" : "不正確", tt, s[i].tsa, s[i].ts_trusted);
				if (!s[i].ts_ok) bad = 1;
			}
			if (s[i].status != PS_OK && s[i].status != PS_EMPTY) bad = 1;
		}
		pdf_sig_list_free(s, n);
		pdf_close(p);
		return bad ? 3 : 0;
	}
	if (!strcmp(argv[1], "--edit-text") && argc >= 7) {
		/* --edit-text 輸入 輸出 頁 原本的字 新的字：把頁面上第一個「原本的字」換掉（字型見 cli_font） */
		Pdf *p = cli_open(argv[2], getenv("PDF_PASSWORD"));
		if (!p) return 1;
		int pg = atoi(argv[4]) - 1, r = 1;
		PdfText t;
		if (pg >= 0 && pg < p->npages && !pdf_page_text_ctm(p, pg, &t)) {
			/* 頁面的字 → UTF-8，找子字串 */
			char *u = malloc((size_t)t.n * 4 + 1);
			int *at = malloc(((size_t)t.n * 4 + 1) * sizeof *at);
			size_t k = 0;
			for (int i = 0; u && at && i < t.n; i++) {
				unsigned c = t.c[i].uni;
				char tmp[4];
				int l = c < 0x80 ? (tmp[0] = (char)c, 1) : c < 0x800 ? (tmp[0] = (char)(0xc0 | c >> 6), tmp[1] = (char)(0x80 | (c & 63)), 2) :
				        (tmp[0] = (char)(0xe0 | c >> 12), tmp[1] = (char)(0x80 | (c >> 6 & 63)), tmp[2] = (char)(0x80 | (c & 63)), 3);
				for (int q = 0; q < l; q++) { at[k] = i; u[k++] = tmp[q]; }
			}
			if (u) u[k] = 0;
			char *hit = u ? strstr(u, argv[5]) : NULL;
			if (!hit) fprintf(stderr, "找不到「%s」\n", argv[5]);
			else {
				int a = at[hit - u], b = at[hit - u + strlen(argv[5]) - 1] + 1;
				PdfEdit *e = pdf_edit_new(p);
				char err[256] = "";
				size_t len;
				unsigned char *buf = pdf_text_replace(e, pg, &t, a, b, argv[6], cli_font(), cli_bold(), err, sizeof err) ? NULL : pdf_edit_save(e, &len, err, sizeof err);
				r = buf ? write_file(argv[3], buf, len) : (fprintf(stderr, "%s\n", err), 1);
				free(buf);
				pdf_edit_free(e);
			}
			free(u);
			free(at);
			pdf_text_free(&t);
		}
		pdf_close(p);
		return r;
	}
	if (!strcmp(argv[1], "--add-text") && argc >= 9) {
		/* --add-text 輸入 輸出 頁 x y 大小 文字 */
		Pdf *p = cli_open(argv[2], getenv("PDF_PASSWORD"));
		if (!p) return 1;
		PdfEdit *e = pdf_edit_new(p);
		double rgb[3] = { 0.8, 0, 0 };
		char err[256] = "";
		size_t len;
		unsigned char *buf = pdf_text_add(e, atoi(argv[4]) - 1, atof(argv[5]), atof(argv[6]), atof(argv[7]), 0, rgb, argv[8], cli_font(), cli_bold(), err, sizeof err) ? NULL : pdf_edit_save(e, &len, err, sizeof err);
		int r = buf ? write_file(argv[3], buf, len) : (fprintf(stderr, "%s\n", err), 1);
		free(buf);
		pdf_edit_free(e);
		pdf_close(p);
		return r;
	}
	if (!strcmp(argv[1], "--wm") && argc >= 3) {
		/* --wm 輸入 [輸出 [all]]：列出可能是浮水印的東西；有輸出就移除（預設勾選的，或全部） */
		Pdf *p = cli_open(argv[2], getenv("PDF_PASSWORD"));
		if (!p) return 1;
		PdfWm *w;
		int n = pdf_wm_scan(p, &w);
		static const char *kinds[] = { "標記成浮水印", "背景", "頁首頁尾", "浮水印註解", "浮水印圖層", "文字", "圖片", "圖案" };
		unsigned char *sel = calloc((size_t)n + 1, 1);
		for (int i = 0; i < n; i++) {
			printf("%d. %s「%s」%d 頁（第 %d 頁起）%s\n", i + 1, kinds[w[i].kind], w[i].label, w[i].npages, w[i].first + 1, w[i].def ? " 預設移除" : "");
			sel[i] = argc > 4 && !strcmp(argv[4], "all") ? 1 : w[i].def;
		}
		int r = 0;
		if (argc > 3) {
			PdfEdit *e = pdf_edit_new(p);
			char err[256] = "";
			size_t len;
			int k = pdf_wm_remove(e, w, n, sel, NULL, err, sizeof err);
			unsigned char *buf = k > 0 ? pdf_edit_save(e, &len, err, sizeof err) : NULL;
			r = buf ? write_file(argv[3], buf, len) : (fprintf(stderr, "%s\n", err), 1);
			if (buf) printf("移除了 %d 處\n", k);
			free(buf);
			pdf_edit_free(e);
		}
		free(sel);
		free(w);
		pdf_close(p);
		return r;
	}
	if (!strcmp(argv[1], "--rotate") && argc >= 6) {
		/* --rotate 輸入 輸出 頁 角度 [密碼]：附加更新 */
		Pdf *p = cli_open(argv[2], argc > 6 ? argv[6] : NULL);
		if (!p) return 1;
		PdfEdit *e = pdf_edit_new(p);
		int pg = atoi(argv[4]) - 1;
		PObj *d = pdf_edit_page(e, pg);
		int r = 1;
		if (d) {
			int rot = ((p->pages[pg].rotate + atoi(argv[5])) % 360 + 360) % 360;
			pdf_dict_put(pdf_edit_arena(e), d, "Rotate", pdf_new_num(pdf_edit_arena(e), rot));
			char err[256] = "";
			size_t len;
			unsigned char *b = pdf_edit_save(e, &len, err, sizeof err);
			r = b ? write_file(argv[3], b, len) : (fprintf(stderr, "%s\n", err), 1);
			free(b);
		} else fprintf(stderr, "沒有第 %d 頁\n", pg + 1);
		pdf_edit_free(e);
		pdf_close(p);
		return r;
	}
	if (!strcmp(argv[1], "--render") && argc >= 6) {
		/* --render 檔案 頁（從 1 起） dpi 輸出.png [密碼] */
		Pdf *p = cli_open(argv[2], argc > 6 ? argv[6] : NULL);
		if (!p) return 1;
		int page = atoi(argv[3]) - 1;
		PdfRenderOpts o = { .scale = atof(argv[4]) / 72.0, .annots = 1 };
		cairo_surface_t *s = pdf_render(p, page, &o);
		int r = 1;
		if (s) { r = cairo_surface_write_to_png(s, argv[5]) != CAIRO_STATUS_SUCCESS; cairo_surface_destroy(s); }
		else fprintf(stderr, "沒有第 %d 頁\n", page + 1);
		pdf_close(p);
		return r;
	}
	if (!strcmp(argv[1], "--text") && argc >= 3) {
		Pdf *p = cli_open(argv[2], argc > 4 ? argv[4] : NULL);
		if (!p) return 1;
		int from = 0, to = p->npages;
		if (argc > 3) { from = atoi(argv[3]) - 1; to = from + 1; }
		for (int i = from; i < to && i < p->npages; i++) {
			PdfText t;
			pdf_page_text(p, i, &t);
			for (int k = 0; k < t.n; k++) {
				if (t.c[k].newline) fputc('\n', stdout);
				else if (t.c[k].space_before) fputc(' ', stdout);
				put_utf8(stdout, t.c[k].uni);
			}
			fputs("\n\f", stdout);
			pdf_text_free(&t);
		}
		pdf_close(p);
		return 0;
	}
	if (!strcmp(argv[1], "--info") && argc >= 3) {
		Pdf *p = cli_open(argv[2], argc > 3 ? argv[3] : NULL);
		if (!p) return 1;
		const char *keys[] = { "Title", "Author", "Subject", "Creator", "Producer", "CreationDate" };
		for (int i = 0; i < 6; i++) {
			char *v = pdf_text_utf8(pdf_get(p, p->info, keys[i]));
			if (*v) printf("%s: %s\n", keys[i], v);
			free(v);
		}
		double w, h;
		pdf_page_size(p, 0, 1, 0, &w, &h);
		printf("頁數: %d\n第一頁: %.0f × %.0f pt\n加密: %s\n修復: %s\n", p->npages, w, h, p->crypt ? "是" : "否", p->repaired ? "是" : "否");
		PdfOutline *o = pdf_outline(p);
		if (o) { printf("書籤:\n"); print_outline(o, 1); }
		pdf_outline_free(o);
		pdf_close(p);
		return 0;
	}
	return -1;
}
