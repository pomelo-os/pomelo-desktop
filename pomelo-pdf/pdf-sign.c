/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-sign.c — 數位簽章：用數位識別碼（.p12／.pfx）簽署、驗證文件裡的簽章
 *
 * 簽署（adbe.pkcs7.detached，SHA-256）：用附加更新加一個簽章欄位與簽章字典，/ByteRange 與 /Contents 先放佔位，
 * 整份寫好之後算 ByteRange 涵蓋的內容（除了 /Contents 那一段以外的全部），用 OpenSSL CMS 做分離式簽章，
 * 再把十六進位填回 /Contents（長度不變，交叉參照表的位置都不用動）。之後再附加的修改不會影響這個簽章。
 *
 * 驗證：
 *  - 完整性：CMS 簽章與 ByteRange 內容的雜湊（adbe.pkcs7.detached、ETSI.CAdES.detached、adbe.pkcs7.sha1、ETSI.RFC3161）。
 *    ByteRange 要剛好跳過 /Contents 那一段，不然算不正常（避免「影子攻擊」把簽章範圍外的東西換掉）。
 *  - 簽署之後有沒有修改：ByteRange 沒涵蓋到檔案結尾 → 打開簽署時的版本，比較每一頁的內容與大小；
 *    只多了註解、表單、其他簽章算「允許的修改」，頁面內容變了要提醒。
 *  - 身分：簽署人的憑證鏈，用系統的根憑證＋使用者信任的憑證（~/.local/share/pomelo/trusted-certs）驗證；
 *    時間用簽署時間（簽署當時憑證要有效）。沒有檢查撤銷（CRL、OCSP 要連網）。
 *  - 時間戳記（RFC 3161，簽章的未簽署屬性）：戳記要蓋在這個簽章值上、本身的簽章正確；正確的話用戳記上的時間
 *    當簽署時間（比電腦自己寫的時間可信）。
 *
 * 讀卡機上的憑證（自然人憑證等，見 pdf-p11.c）：OpenSSL 照常組 CMS，只是簽章值由卡片算——
 * 把簽署屬性照 DER 排好序編碼、算 SHA-256，交給卡片簽，再填回 SignerInfo。
 * 時間戳記：簽好之後拿簽章值的雜湊去問時間戳記伺服器（OpenSSL 內建的 HTTP，只支援 http://），
 * 只送出雜湊值，不會送出文件內容。
 */
#define _GNU_SOURCE
#include "pdf.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <openssl/bio.h>
#include <openssl/cms.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/pkcs12.h>
#include <openssl/provider.h>
#include <openssl/http.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ts.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))

/* ------------------------------------------------------------------ */
/* 憑證的名字                                                          */
/* ------------------------------------------------------------------ */

static void name_entry(const X509_NAME *n, int nid, char *out, size_t on)
{
	out[0] = 0;
	int i = n ? X509_NAME_get_index_by_NID(n, nid, -1) : -1;
	if (i < 0) return;
	const ASN1_STRING *d = X509_NAME_ENTRY_get_data(X509_NAME_get_entry(n, i));
	unsigned char *u = NULL;
	int l = ASN1_STRING_to_UTF8(&u, d);
	if (l > 0) snprintf(out, on, "%.*s", l, (char *)u);
	OPENSSL_free(u);
}

/* 顯示用的名字：CN，沒有就用 email、組織 */
static void cert_name(const X509_NAME *n, char *out, size_t on)
{
	name_entry(n, NID_commonName, out, on);
	if (!out[0]) name_entry(n, NID_pkcs9_emailAddress, out, on);
	if (!out[0]) name_entry(n, NID_organizationName, out, on);
	if (!out[0]) snprintf(out, on, "?");
}

static void asn1_time_str(const ASN1_TIME *t, char *out, size_t on)
{
	struct tm tm;
	out[0] = 0;
	if (t && ASN1_TIME_to_tm(t, &tm)) {
		time_t u = timegm(&tm);
		struct tm lt;
		localtime_r(&u, &lt);
		strftime(out, on, "%Y-%m-%d", &lt);
	}
}

/* ------------------------------------------------------------------ */
/* 數位識別碼                                                          */
/* ------------------------------------------------------------------ */

struct PdfSigner {
	EVP_PKEY *key;                   /* .p12 的私密金鑰；讀卡機的話是 NULL */
	PdfCard *card;                   /* 讀卡機上的憑證 */
	X509 *cert;
	STACK_OF(X509) *ca;
	char name[256];
};

static int legacy_ok;

/* 舊的 .p12（Windows 匯出的）用 RC2、3DES，OpenSSL 3 要載入 legacy 提供者才能解 */
static void load_legacy(void)
{
	if (legacy_ok) return;
	legacy_ok = 1;
	OSSL_PROVIDER_load(NULL, "legacy");
	OSSL_PROVIDER_load(NULL, "default");
	ERR_clear_error();
}

PdfSigner *pdf_signer_load(const char *path, const char *pw, char *err, size_t en)
{
	FILE *f = fopen(path, "rb");
	if (!f) { snprintf(err, en, "%s", strerror(errno)); return NULL; }
	PKCS12 *p12 = d2i_PKCS12_fp(f, NULL);
	fclose(f);
	if (!p12) { snprintf(err, en, "不是數位識別碼（.p12／.pfx）檔案"); return NULL; }
	if (!PKCS12_verify_mac(p12, pw, -1) && !(pw && !*pw && PKCS12_verify_mac(p12, NULL, 0))) {
		PKCS12_free(p12);
		snprintf(err, en, "密碼不對");
		return NULL;
	}
	EVP_PKEY *key = NULL;
	X509 *cert = NULL;
	STACK_OF(X509) *ca = NULL;
	int ok = PKCS12_parse(p12, pw, &key, &cert, &ca);
	if (!ok) {
		load_legacy();
		ok = PKCS12_parse(p12, pw, &key, &cert, &ca);
	}
	PKCS12_free(p12);
	if (!ok || !key || !cert) {
		EVP_PKEY_free(key);
		X509_free(cert);
		sk_X509_pop_free(ca, X509_free);
		snprintf(err, en, "讀不到裡面的私密金鑰或憑證");
		ERR_clear_error();
		return NULL;
	}
	if (!X509_check_private_key(cert, key)) {
		EVP_PKEY_free(key);
		X509_free(cert);
		sk_X509_pop_free(ca, X509_free);
		snprintf(err, en, "私密金鑰跟憑證對不起來");
		ERR_clear_error();
		return NULL;
	}
	PdfSigner *s = calloc(1, sizeof *s);
	if (!s) return NULL;
	s->key = key;
	s->cert = cert;
	s->ca = ca;
	cert_name(X509_get_subject_name(cert), s->name, sizeof s->name);
	return s;
}

const char *pdf_signer_name(PdfSigner *s) { return s ? s->name : ""; }

int pdf_is_p12(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) return 0;
	PKCS12 *p12 = d2i_PKCS12_fp(f, NULL);
	fclose(f);
	ERR_clear_error();
	if (!p12) return 0;
	PKCS12_free(p12);
	return 1;
}

PdfSigner *pdf_signer_card(const PdfCardCert *c, const char *pin, char *err, size_t en)
{
	X509 *cert = NULL;
	PdfCard *k = pdf_card_open(c, pin, &cert, err, en);
	if (!k) return NULL;
	PdfSigner *s = calloc(1, sizeof *s);
	if (!s) { pdf_card_close(k); X509_free(cert); snprintf(err, en, "記憶體不足"); return NULL; }
	s->card = k;
	s->cert = cert;
	cert_name(X509_get_subject_name(cert), s->name, sizeof s->name);
	return s;
}

void pdf_signer_free(PdfSigner *s)
{
	if (!s) return;
	pdf_card_close(s->card);
	EVP_PKEY_free(s->key);
	X509_free(s->cert);
	sk_X509_pop_free(s->ca, X509_free);
	free(s);
}

/* 簽署人憑證（PEM，給「信任這個憑證」用）；呼叫者 free */
char *pdf_signer_cert_pem(PdfSigner *s)
{
	BIO *b = BIO_new(BIO_s_mem());
	if (!b) return NULL;
	PEM_write_bio_X509(b, s->cert);
	char *p;
	long n = BIO_get_mem_data(b, &p);
	char *r = malloc((size_t)n + 1);
	if (r) { memcpy(r, p, (size_t)n); r[n] = 0; }
	BIO_free(b);
	return r;
}

/* 自己建立一個數位識別碼（自簽憑證，RSA 2048、SHA-256、五年） */
int pdf_digital_id_create(const char *path, const char *name, const char *email, const char *org, const char *pw, char *err, size_t en)
{
	EVP_PKEY *key = EVP_RSA_gen(2048);
	X509 *x = X509_new();
	if (!key || !x) { snprintf(err, en, "產生金鑰失敗"); EVP_PKEY_free(key); X509_free(x); return -1; }
	X509_set_version(x, 2);
	unsigned char sn[16];
	RAND_bytes(sn, sizeof sn);
	sn[0] &= 0x7f;
	BIGNUM *bn = BN_bin2bn(sn, sizeof sn, NULL);
	BN_to_ASN1_INTEGER(bn, X509_get_serialNumber(x));
	BN_free(bn);
	X509_gmtime_adj(X509_getm_notBefore(x), -60);
	X509_gmtime_adj(X509_getm_notAfter(x), 5L * 365 * 24 * 3600);
	X509_NAME *n = X509_NAME_new();
	X509_NAME_add_entry_by_txt(n, "CN", MBSTRING_UTF8, (const unsigned char *)name, -1, -1, 0);
	if (org && *org) X509_NAME_add_entry_by_txt(n, "O", MBSTRING_UTF8, (const unsigned char *)org, -1, -1, 0);
	if (email && *email) X509_NAME_add_entry_by_txt(n, "emailAddress", MBSTRING_ASC, (const unsigned char *)email, -1, -1, 0);
	X509_set_subject_name(x, n);
	X509_set_issuer_name(x, n);
	X509_NAME_free(n);
	X509_set_pubkey(x, key);
	X509V3_CTX ctx;
	X509V3_set_ctx_nodb(&ctx);
	X509V3_set_ctx(&ctx, x, x, NULL, NULL, 0);
	const char *exts[][2] = { { "basicConstraints", "critical,CA:FALSE" }, { "keyUsage", "critical,digitalSignature,nonRepudiation" },
	                          { "subjectKeyIdentifier", "hash" }, { "authorityKeyIdentifier", "keyid:always" } };
	for (int i = 0; i < 4; i++) {
		X509_EXTENSION *e = X509V3_EXT_conf(NULL, &ctx, exts[i][0], exts[i][1]);
		if (e) { X509_add_ext(x, e, -1); X509_EXTENSION_free(e); }
	}
	if (!X509_sign(x, key, EVP_sha256())) { snprintf(err, en, "簽發憑證失敗"); EVP_PKEY_free(key); X509_free(x); return -1; }
	PKCS12 *p12 = PKCS12_create(pw, name, key, x, NULL, 0, 0, 0, 0, 0);
	EVP_PKEY_free(key);
	X509_free(x);
	if (!p12) { snprintf(err, en, "建立 .p12 失敗"); ERR_clear_error(); return -1; }
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	FILE *f = fd >= 0 ? fdopen(fd, "wb") : NULL;
	int r = f && i2d_PKCS12_fp(f, p12) ? 0 : -1;
	if (r) snprintf(err, en, "%s", fd < 0 ? strerror(errno) : "寫檔失敗");
	if (f) { if (fclose(f)) r = -1; }
	else if (fd >= 0) close(fd);
	PKCS12_free(p12);
	if (r) unlink(path);
	return r;
}

/* ------------------------------------------------------------------ */
/* 簽署                                                                */
/* ------------------------------------------------------------------ */

static PObj *str_obj(PdfArena *ar, const char *utf8) { return pdf_new_text(ar, utf8); }

/* 可以改的 AcroForm（沒有就建一個）；回傳字典 */
static PObj *acroform_rw(PdfEdit *e)
{
	Pdf *p = pdf_edit_doc(e);
	PdfArena *ar = pdf_edit_arena(e);
	PObj *rootref = pdf_dict_raw(p->trailer, "Root");
	if (rootref->t != PO_REF) return NULL;
	PObj *cat = pdf_edit_obj(e, rootref->u.ref.num);
	if (cat->t != PO_DICT) return NULL;
	PObj *af = pdf_dict_raw(cat, "AcroForm");
	if (af->t == PO_REF) {
		PObj *d = pdf_edit_obj(e, af->u.ref.num);
		if (d->t == PO_DICT) return d;
	}
	if (af->t == PO_DICT) return af;   /* 目錄已經是複本，直接改 */
	PObj *d = pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, d, "Fields", pdf_new(ar, PO_ARRAY));
	int num = pdf_edit_add(e, d);
	pdf_dict_put(ar, cat, "AcroForm", pdf_ref(ar, num));
	return d;
}

static PObj *fields_rw(PdfEdit *e, PObj *af)
{
	PdfArena *ar = pdf_edit_arena(e);
	PObj *f = pdf_dict_raw(af, "Fields");
	if (f->t == PO_REF) {
		PObj *a = pdf_edit_obj(e, f->u.ref.num);
		if (a->t == PO_ARRAY) return a;
	}
	if (f->t == PO_ARRAY) return f;
	PObj *a = pdf_new(ar, PO_ARRAY);
	pdf_dict_put(ar, af, "Fields", a);
	return a;
}

static PObj *annots_rw2(PdfEdit *e, int page)
{
	PdfArena *ar = pdf_edit_arena(e);
	PObj *pd = pdf_edit_page(e, page);
	if (!pd) return NULL;
	PObj *a = pdf_dict_raw(pd, "Annots");
	if (a->t == PO_REF) {
		PObj *arr = pdf_edit_obj(e, a->u.ref.num);
		if (arr->t == PO_ARRAY) return arr;
	}
	if (a->t == PO_ARRAY) return a;
	a = pdf_new(ar, PO_ARRAY);
	pdf_dict_put(ar, pd, "Annots", a);
	return a;
}

/* 欄位的完整名稱（上層的 /T 用 . 接起來） */
static void field_name(Pdf *p, PObj *f, char *out, size_t on)
{
	char parts[8][256];
	int n = 0;
	for (int d = 0; d < 8 && f->t == PO_DICT; d++) {
		PObj *t = pdf_get(p, f, "T");
		if (t->t == PO_STR) {
			char *u = pdf_text_utf8(t);
			snprintf(parts[n++], sizeof parts[0], "%s", u);
			free(u);
		}
		f = pdf_get(p, f, "Parent");
	}
	out[0] = 0;
	size_t k = 0;
	for (int i = n - 1; i >= 0; i--) k += (size_t)snprintf(out + k, k < on ? on - k : 0, "%s%s", k ? "." : "", parts[i]);
}

static PObj *inh(Pdf *p, PObj *f, const char *key)
{
	for (int d = 0; d < 16 && f->t == PO_DICT; d++) {
		PObj *v = pdf_get(p, f, key);
		if (v->t != PO_NULL) return v;
		f = pdf_get(p, f, "Parent");
	}
	return &pdf_null;
}

/* 最下層的欄位：有 /T，而且子項目（如果有）都是沒有 /T 的 widget */
static int terminal(Pdf *p, PObj *f)
{
	PObj *k = pdf_get(p, f, "Kids");
	for (int i = 0; i < pdf_len(k); i++) if (pdf_dict_raw(pdf_at(p, k, i), "T")->t != PO_NULL) return 0;
	return 1;
}

/* 欄位樹裡找名稱 want 的簽章欄位：回傳物件編號（0 = 沒有） */
static int find_field(Pdf *p, PObj *kids, const char *want, int depth)
{
	for (int i = 0; i < pdf_len(kids) && depth < 16; i++) {
		PObj *r = kids->u.a.v[i];
		PObj *f = pdf_resolve(p, r);
		if (f->t != PO_DICT || pdf_dict_raw(f, "T")->t == PO_NULL) continue;
		if (!terminal(p, f)) {
			int n = find_field(p, pdf_get(p, f, "Kids"), want, depth + 1);
			if (n) return n;
			continue;
		}
		char nm[1024];
		field_name(p, f, nm, sizeof nm);
		if (r->t == PO_REF && !strcmp(nm, want) && pdf_is_name(inh(p, f, "FT"), "Sig")) return r->u.ref.num;
	}
	return 0;
}

/* 欄位的外觀 widget：欄位本身，或第一個子項目 */
static PObj *widget_of(Pdf *p, PObj *f, int *num)
{
	if (num) *num = 0;
	if (pdf_is_name(pdf_get(p, f, "Subtype"), "Widget")) return f;
	PObj *k = pdf_get(p, f, "Kids");
	if (!pdf_len(k)) return f;
	PObj *raw = k->u.a.v[0], *w = pdf_resolve(p, raw);
	if (w->t != PO_DICT) return f;
	if (num && raw->t == PO_REF) *num = raw->u.ref.num;
	return w;
}

static void draw_lines(PdfBuf *b, PdfVFont *v, const char *const *lines, int n, double x, double y0, double w, double h)
{
	/* 每行一樣大小：高度與寬度都放得下 */
	double fs = h / (n * 1.25);
	for (int i = 0; i < n; i++) {
		double lw = pdf_vfont_width(v, lines[i], 1);
		if (lw > 0 && w / lw < fs) fs = w / lw;
	}
	if (fs < 1) fs = 1;
	double lh = fs * 1.25, top = y0 + (h + n * lh) / 2;
	for (int i = 0; i < n; i++) pdf_vfont_path(v, b, lines[i], x, top - (i + 1) * lh + (lh - fs) / 2 + fs * 0.15, fs);
}

/* 簽章的外觀（看起來的座標 w × h） */
static int sign_appearance(PdfEdit *e, const PdfSignOpts *o, const char *signer, const char *when, double w, double h, PObj **res)
{
	PdfArena *ar = pdf_edit_arena(e);
	PdfBuf b = { 0 };
	PdfVFont *v = pdf_vfont_open(NULL, 0);
	*res = NULL;
	int hand = o->nstrokes > 0 || o->image;
	double split = hand ? 0.45 : 0.48, pad = MIN(w, h) * 0.06;
	if (hand) {
		/* 左邊：手寫簽名，等比例放進去 */
		double aw = w * split - 2 * pad, ah = h - 2 * pad, asp = o->aspect > 0 ? o->aspect : 3;
		double bw = aw, bh = aw / asp;
		if (bh > ah) { bh = ah; bw = ah * asp; }
		double x0 = pad + (aw - bw) / 2, y0 = pad + (ah - bh) / 2;
		if (o->image) {
			int im = pdf_edit_image(e, o->image);
			if (im > 0) {
				PObj *xo = pdf_new(ar, PO_DICT);
				pdf_dict_put(ar, xo, "Im0", pdf_ref(ar, im));
				*res = pdf_new(ar, PO_DICT);
				pdf_dict_put(ar, *res, "XObject", xo);
				pb_puts(&b, "q ");
				pb_num(&b, bw); pb_puts(&b, " 0 0 "); pb_num(&b, bh); pb_puts(&b, " ");
				pb_num(&b, x0); pb_puts(&b, " "); pb_num(&b, y0); pb_puts(&b, " cm /Im0 Do Q\n");
			}
		} else {
			double m[6] = { bw, 0, 0, bh, x0, y0 };
			pb_printf(&b, "q %.3f %.3f %.3f RG ", o->ink_rgb[0], o->ink_rgb[1], o->ink_rgb[2]);
			pb_num(&b, MAX(0.6, bh / 30)); pb_puts(&b, " w 1 J 1 j\n");
			for (int k = 0; k < o->nstrokes; k++) { pdf_path_smooth(&b, o->ink[k], o->nink[k], m); pb_puts(&b, "S\n"); }
			pb_puts(&b, "Q\n");
		}
	} else if (v) {
		/* 左邊：簽署人的名字（大） */
		const char *one[1] = { signer };
		pb_puts(&b, "0.1 0.1 0.1 rg\n");
		draw_lines(&b, v, one, 1, pad, pad, w * split - 2 * pad, h - 2 * pad);
		pb_puts(&b, "f\n");
	}
	if (v) {
		char l1[512], l2[256], l3[700], l4[700];
		const char *lines[4];
		int n = 0;
		snprintf(l1, sizeof l1, "%s%s", o->lbl_signer ? o->lbl_signer : "數位簽署者：", signer);
		lines[n++] = l1;
		snprintf(l2, sizeof l2, "%s%s", o->lbl_date ? o->lbl_date : "日期：", when);
		lines[n++] = l2;
		if (o->reason && *o->reason) { snprintf(l3, sizeof l3, "%s%s", o->lbl_reason ? o->lbl_reason : "原因：", o->reason); lines[n++] = l3; }
		if (o->location && *o->location) { snprintf(l4, sizeof l4, "%s%s", o->lbl_location ? o->lbl_location : "地點：", o->location); lines[n++] = l4; }
		pb_puts(&b, "0.1 0.1 0.1 rg\n");
		draw_lines(&b, v, lines, n, w * split + pad * 0.5, pad, w * (1 - split) - pad * 1.5, h - 2 * pad);
		pb_puts(&b, "f\n");
		pdf_vfont_close(v);
	}
	PObj *d = pdf_new(ar, PO_DICT);
	double bbox[4] = { 0, 0, w, h };
	pdf_dict_put(ar, d, "Type", pdf_new_name(ar, "XObject"));
	pdf_dict_put(ar, d, "Subtype", pdf_new_name(ar, "Form"));
	pdf_dict_put(ar, d, "BBox", pdf_new_nums(ar, bbox, 4));
	pdf_dict_put(ar, d, "Resources", *res ? *res : pdf_new(ar, PO_DICT));
	int num = pdf_edit_stream(e, d, b.b ? b.b : (unsigned char *)"", b.n, 1);
	pb_free(&b);
	return num;
}

#define BR_HOLDER "[0 9999999999 9999999999 9999999999]"

static unsigned char *find_mem(unsigned char *s, size_t n, const char *pat, size_t from)
{
	size_t l = strlen(pat);
	if (from >= n || n - from < l) return NULL;
	return memmem(s + from, n - from, pat, l);
}

/* ---- 時間戳記（RFC 3161） ---- */

/* 向時間戳記伺服器要一個蓋在 hash 上的戳記 → TimeStampToken（DER，malloc）。err 是代碼：tsa:url、tsa:https、tsa:connect、tsa:refused、tsa:bad */
static unsigned char *tsa_fetch(const char *url, const unsigned char *hash, int *outn, char *err, size_t en)
{
	char *host = NULL, *port = NULL, *path = NULL, *query = NULL;
	int ssl = 0;
	unsigned char *out = NULL;
	if (!OSSL_HTTP_parse_url(url, &ssl, NULL, &host, &port, NULL, &path, &query, NULL)) { snprintf(err, en, "tsa:url"); goto done0; }
	if (ssl) { snprintf(err, en, "tsa:https"); goto done0; }
	char full[2048];
	snprintf(full, sizeof full, "%s%s%s", path, query ? "?" : "", query ? query : "");
	TS_REQ *req = TS_REQ_new();
	TS_MSG_IMPRINT *mi = TS_MSG_IMPRINT_new();
	X509_ALGOR *alg = X509_ALGOR_new();
	ASN1_INTEGER *nonce = ASN1_INTEGER_new();
	unsigned char nb[8];
	RAND_bytes(nb, sizeof nb);
	nb[0] &= 0x7f;
	BIGNUM *bn = BN_bin2bn(nb, sizeof nb, NULL);
	int ok = req && mi && alg && nonce && bn && BN_to_ASN1_INTEGER(bn, nonce) &&
	         X509_ALGOR_set0(alg, OBJ_nid2obj(NID_sha256), V_ASN1_NULL, NULL) && TS_MSG_IMPRINT_set_algo(mi, alg) &&
	         TS_MSG_IMPRINT_set_msg(mi, (unsigned char *)hash, 32) && TS_REQ_set_version(req, 1) &&
	         TS_REQ_set_msg_imprint(req, mi) && TS_REQ_set_nonce(req, nonce) && TS_REQ_set_cert_req(req, 1);
	BN_free(bn);
	X509_ALGOR_free(alg);
	TS_MSG_IMPRINT_free(mi);
	ASN1_INTEGER_free(nonce);
	unsigned char *rq = NULL;
	int rl = ok ? i2d_TS_REQ(req, &rq) : -1;
	BIO *rb = rl > 0 ? BIO_new_mem_buf(rq, rl) : NULL;
	/* proxy 用 NULL：照 http_proxy／no_proxy 環境變數 */
	BIO *resp = rb ? OSSL_HTTP_transfer(NULL, host, port, full, 0, NULL, NULL, NULL, NULL, NULL, NULL, 0, NULL,
	                                    "application/timestamp-query", rb, "application/timestamp-reply", 1, 1 << 20, 20, 0) : NULL;
	BIO_free(rb);
	OPENSSL_free(rq);
	TS_RESP *r = resp ? d2i_TS_RESP_bio(resp, NULL) : NULL;
	BIO_free(resp);
	if (!r) { snprintf(err, en, "tsa:connect"); goto done; }
	long st = ASN1_INTEGER_get(TS_STATUS_INFO_get0_status(TS_RESP_get_status_info(r)));
	if (st != 0 && st != 1) { snprintf(err, en, "tsa:refused"); goto done; }
	/* 回覆要對得上這次的請求（雜湊、nonce、版本） */
	TS_VERIFY_CTX *vc = TS_REQ_to_TS_VERIFY_CTX(req, NULL);
	if (vc) TS_VERIFY_CTX_set_flags(vc, TS_VFY_VERSION | TS_VFY_IMPRINT | TS_VFY_NONCE);
	int good = vc && TS_RESP_verify_response(vc, r) == 1;
	TS_VERIFY_CTX_free(vc);
	PKCS7 *tok = TS_RESP_get_token(r);
	unsigned char *der = NULL;
	int dn = good && tok ? i2d_PKCS7(tok, &der) : -1;
	if (dn <= 0) { snprintf(err, en, "tsa:bad"); goto done; }
	out = malloc((size_t)dn);
	if (out) { memcpy(out, der, (size_t)dn); *outn = dn; }
	OPENSSL_free(der);
done:
	TS_RESP_free(r);
	TS_REQ_free(req);
done0:
	OPENSSL_free(host);
	OPENSSL_free(port);
	OPENSSL_free(path);
	OPENSSL_free(query);
	ERR_clear_error();
	return out;
}

/* 簽章值蓋上時間戳記，放進未簽署屬性 */
static int add_timestamp(CMS_SignerInfo *si, const char *url, char *err, size_t en)
{
	ASN1_OCTET_STRING *sv = CMS_SignerInfo_get0_signature(si);
	unsigned char h[32];
	SHA256(ASN1_STRING_get0_data(sv), (size_t)ASN1_STRING_length(sv), h);
	int tn = 0;
	unsigned char *tok = tsa_fetch(url, h, &tn, err, en);
	if (!tok) return -1;
	int ok = CMS_unsigned_add1_attr_by_NID(si, NID_id_smime_aa_timeStampToken, V_ASN1_SEQUENCE, tok, tn);
	free(tok);
	if (!ok) { snprintf(err, en, "tsa:bad"); return -1; }
	return 0;
}

/* ---- 讀卡機：簽章值由卡片算 ---- */

typedef struct { unsigned char *d; int l; } Der;

static int der_cmp(const void *a, const void *b)
{
	const Der *x = a, *y = b;
	int n = MIN(x->l, y->l), c = memcmp(x->d, y->d, (size_t)n);
	return c ? c : x->l - y->l;
}

/* 簽署屬性照 DER 的 SET OF 規則排序後編碼（要簽的就是這一段；OpenSSL 寫出 CMS 時也是同樣的順序） */
static unsigned char *signed_attrs_der(CMS_SignerInfo *si, int *outn)
{
	int n = CMS_signed_get_attr_count(si);
	if (n <= 0) return NULL;
	Der *v = calloc((size_t)n, sizeof *v);
	if (!v) return NULL;
	size_t total = 0;
	int ok = 1;
	for (int i = 0; i < n; i++) {
		v[i].l = i2d_X509_ATTRIBUTE(CMS_signed_get_attr(si, i), &v[i].d);
		if (v[i].l <= 0) ok = 0; else total += (size_t)v[i].l;
	}
	unsigned char *out = ok && total < 65536 ? malloc(total + 4) : NULL;
	if (out) {
		qsort(v, (size_t)n, sizeof *v, der_cmp);
		size_t k = 0;
		out[k++] = 0x31;
		if (total < 128) out[k++] = (unsigned char)total;
		else if (total < 256) { out[k++] = 0x81; out[k++] = (unsigned char)total; }
		else { out[k++] = 0x82; out[k++] = (unsigned char)(total >> 8); out[k++] = (unsigned char)total; }
		for (int i = 0; i < n; i++) { memcpy(out + k, v[i].d, (size_t)v[i].l); k += (size_t)v[i].l; }
		*outn = (int)k;
	}
	for (int i = 0; i < n; i++) OPENSSL_free(v[i].d);
	free(v);
	return out;
}

static CMS_SignerInfo *card_signer_info(CMS_ContentInfo *cms, PdfSigner *s, const unsigned char *a, size_t an, const unsigned char *c, size_t cn, char *err, size_t en)
{
	/* 公開金鑰當成「私密金鑰」交給 CMS_add1_signer：比對憑證會過，CMS_PARTIAL 不會真的拿它簽 */
	EVP_PKEY *pub = X509_get_pubkey(s->cert);
	CMS_SignerInfo *si = pub ? CMS_add1_signer(cms, s->cert, pub, EVP_sha256(), CMS_BINARY | CMS_NOSMIMECAP | CMS_PARTIAL) : NULL;
	EVP_PKEY_free(pub);
	if (!si) return NULL;
	unsigned char md[32];
	EVP_MD_CTX *mc = EVP_MD_CTX_new();
	int ok = mc && EVP_DigestInit_ex(mc, EVP_sha256(), NULL) && EVP_DigestUpdate(mc, a, an) && EVP_DigestUpdate(mc, c, cn) && EVP_DigestFinal_ex(mc, md, NULL);
	EVP_MD_CTX_free(mc);
	ASN1_TIME *now = X509_gmtime_adj(NULL, 0);
	if (ok && CMS_signed_get_attr_by_NID(si, NID_pkcs9_contentType, -1) < 0)
		ok = CMS_signed_add1_attr_by_NID(si, NID_pkcs9_contentType, V_ASN1_OBJECT, OBJ_nid2obj(NID_pkcs7_data), -1);
	if (ok && CMS_signed_get_attr_by_NID(si, NID_pkcs9_signingTime, -1) < 0)
		ok = now && CMS_signed_add1_attr_by_NID(si, NID_pkcs9_signingTime, ASN1_STRING_type(now), now, -1);   /* OpenSSL 4 起 ASN1_STRING 是不透明型別，不能再直接讀 ->type */
	if (ok) ok = CMS_signed_add1_attr_by_NID(si, NID_pkcs9_messageDigest, V_ASN1_OCTET_STRING, md, sizeof md);
	ASN1_TIME_free(now);
	int sal = 0;
	unsigned char *sa = ok ? signed_attrs_der(si, &sal) : NULL;
	if (!sa) return NULL;
	unsigned char h[32];
	SHA256(sa, (size_t)sal, h);
	free(sa);
	int sn = 0;
	unsigned char *sig = pdf_card_sign(s->card, h, sizeof h, &sn, err, en);
	if (!sig) return NULL;
	ok = ASN1_STRING_set(CMS_SignerInfo_get0_signature(si), sig, sn);
	free(sig);
	return ok ? si : NULL;
}

/* CMS 分離式簽章（SHA-256，含簽署時間與憑證鏈；要的話加時間戳記）→ DER */
static unsigned char *cms_sign(PdfSigner *s, const unsigned char *a, size_t an, const unsigned char *c, size_t cn, const char *tsa,
                               int *outn, char *err, size_t en)
{
	err[0] = 0;
	CMS_ContentInfo *cms = CMS_sign(NULL, NULL, s->ca, NULL, CMS_DETACHED | CMS_BINARY | CMS_PARTIAL | CMS_NOSMIMECAP);
	CMS_SignerInfo *si = NULL;
	int ok = 0;
	if (cms && s->card) {
		si = card_signer_info(cms, s, a, an, c, cn, err, en);
		ok = si != NULL;
	} else if (cms) {
		BIO *in = BIO_new(BIO_s_mem());
		BIO_write(in, a, (int)an);
		BIO_write(in, c, (int)cn);
		si = CMS_add1_signer(cms, s->cert, s->key, EVP_sha256(), CMS_BINARY | CMS_NOSMIMECAP);
		ok = si && CMS_final(cms, in, NULL, CMS_DETACHED | CMS_BINARY);
		BIO_free(in);
	}
	if (ok && tsa && *tsa && add_timestamp(si, tsa, err, en)) ok = 0;
	unsigned char *der = NULL;
	int n = ok ? i2d_CMS_ContentInfo(cms, &der) : -1;
	CMS_ContentInfo_free(cms);
	if (n <= 0) {
		if (!err[0]) {
			char e[256];
			ERR_error_string_n(ERR_get_error(), e, sizeof e);
			snprintf(err, en, "簽章失敗：%s", e);
		}
		ERR_clear_error();
		return NULL;
	}
	*outn = n;
	return der;
}

static void sign_time(char *disp, size_t dn, time_t now)
{
	struct tm tm;
	localtime_r(&now, &tm);
	long off = tm.tm_gmtoff / 60;
	char z[16];
	snprintf(z, sizeof z, "%c%02ld'%02ld'", off < 0 ? '-' : '+', labs(off) / 60, labs(off) % 60);
	snprintf(disp, dn, "%04d.%02d.%02d %02d:%02d:%02d %s", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, z);
}

static unsigned char *sign_once(Pdf *p, PdfSigner *s, const PdfSignOpts *o, size_t reserve, size_t *len, int *need, char *err, size_t en)
{
	PdfEdit *e = pdf_edit_new(p);
	if (!e) { snprintf(err, en, "記憶體不足"); return NULL; }
	PdfArena *ar = pdf_edit_arena(e);
	time_t now = time(NULL);
	char when[64];
	sign_time(when, sizeof when, now);
	/* 簽章字典：/Contents 放最後（找位置用） */
	PObj *sig = pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, sig, "Type", pdf_new_name(ar, "Sig"));
	pdf_dict_put(ar, sig, "Filter", pdf_new_name(ar, "Adobe.PPKLite"));
	pdf_dict_put(ar, sig, "SubFilter", pdf_new_name(ar, "adbe.pkcs7.detached"));
	PObj *br = pdf_new(ar, PO_ARRAY);
	pdf_array_push(ar, br, pdf_new_num(ar, 0));
	for (int i = 0; i < 3; i++) pdf_array_push(ar, br, pdf_new_num(ar, 9999999999.0));
	pdf_dict_put(ar, sig, "ByteRange", br);
	pdf_dict_put(ar, sig, "Name", str_obj(ar, s->name));
	pdf_dict_put(ar, sig, "M", pdf_new_date(ar, now));
	if (o->reason && *o->reason) pdf_dict_put(ar, sig, "Reason", str_obj(ar, o->reason));
	if (o->location && *o->location) pdf_dict_put(ar, sig, "Location", str_obj(ar, o->location));
	if (o->contact && *o->contact) pdf_dict_put(ar, sig, "ContactInfo", str_obj(ar, o->contact));
	PObj *build = pdf_new(ar, PO_DICT), *app = pdf_new(ar, PO_DICT);
	pdf_dict_put(ar, app, "Name", pdf_new_name(ar, "Pomelo_PDF"));
	pdf_dict_put(ar, build, "App", app);
	pdf_dict_put(ar, sig, "Prop_Build", build);
	unsigned char *zeros = calloc(1, reserve);
	if (!zeros) { pdf_edit_free(e); snprintf(err, en, "記憶體不足"); return NULL; }
	pdf_dict_put(ar, sig, "Contents", pdf_new_str(ar, zeros, (int)reserve));
	free(zeros);
	int signum = pdf_edit_add(e, sig);
	/* 欄位與外觀 */
	int page = o->page;
	if (page < 0 || page >= p->npages) page = 0;
	double vm[6], vw, vh;
	pdf_page_visual(p, page, vm, &vw, &vh);
	PObj *widget = NULL, *field = NULL;
	if (o->field && *o->field) {
		PObj *af = pdf_get(p, p->root, "AcroForm");
		int fnum = find_field(p, pdf_get(p, af, "Fields"), o->field, 0);
		if (!fnum) { pdf_edit_free(e); snprintf(err, en, "找不到簽章欄位「%s」", o->field); return NULL; }
		field = pdf_edit_obj(e, fnum);
		if (pdf_dict_raw(field, "V")->t != PO_NULL) { pdf_edit_free(e); snprintf(err, en, "這個欄位已經簽過了"); return NULL; }
		int wn = 0;
		widget_of(p, pdf_load(p, fnum), &wn);
		widget = wn ? pdf_edit_obj(e, wn) : field;
		if (widget->t != PO_DICT) widget = field;
		/* 欄位所在的頁 */
		PObj *pg = pdf_dict_raw(widget, "P");
		int pi = pdf_page_index(p, pg);
		if (pi >= 0) { page = pi; pdf_page_visual(p, page, vm, &vw, &vh); }
	}
	double r[4] = { 0, 0, 0, 0 };
	int visible = 0;
	if (widget) {
		if (pdf_rect(p, pdf_get(p, widget, "Rect"), r) && r[2] - r[0] > 1 && r[3] - r[1] > 1) visible = 1;
	} else if (o->rect[2] - o->rect[0] > 1 && o->rect[3] - o->rect[1] > 1) {
		/* 看起來的座標 → 頁面座標 */
		r[0] = r[1] = 1e30;
		r[2] = r[3] = -1e30;
		for (int c = 0; c < 4; c++) {
			double x = (c & 1) ? o->rect[2] : o->rect[0], y = (c & 2) ? o->rect[3] : o->rect[1];
			double ux = vm[0] * x + vm[2] * y + vm[4], uy = vm[1] * x + vm[3] * y + vm[5];
			r[0] = MIN(r[0], ux); r[1] = MIN(r[1], uy); r[2] = MAX(r[2], ux); r[3] = MAX(r[3], uy);
		}
		visible = 1;
	}
	if (!widget) {
		widget = pdf_new(ar, PO_DICT);
		pdf_dict_put(ar, widget, "Type", pdf_new_name(ar, "Annot"));
		pdf_dict_put(ar, widget, "Subtype", pdf_new_name(ar, "Widget"));
		pdf_dict_put(ar, widget, "FT", pdf_new_name(ar, "Sig"));
		/* 名稱不要跟已經有的重複 */
		char nm[64];
		PObj *af = pdf_get(p, p->root, "AcroForm");
		for (int k = 1; k < 1000; k++) {
			snprintf(nm, sizeof nm, "Signature%d", k);
			if (!find_field(p, pdf_get(p, af, "Fields"), nm, 0)) break;
		}
		pdf_dict_put(ar, widget, "T", pdf_new_str(ar, nm, (int)strlen(nm)));
		pdf_dict_put(ar, widget, "F", pdf_new_num(ar, 132));   /* Print＋Locked */
		if (p->pages[page].num > 0) pdf_dict_put(ar, widget, "P", pdf_ref(ar, p->pages[page].num));
		field = widget;
	}
	pdf_dict_put(ar, widget, "Rect", pdf_new_nums(ar, r, 4));
	pdf_dict_put(ar, field, "V", pdf_ref(ar, signum));
	if (visible) {
		/* 外觀：看起來的寬高；頁面轉過就用 /Matrix 轉正 */
		double rot = p->pages[page].rotate, w = r[2] - r[0], h = r[3] - r[1];
		if ((int)rot % 180) { double t = w; w = h; h = t; }
		PObj *res;
		int ap = sign_appearance(e, o, s->name, when, w, h, &res);
		PObj *apd = pdf_edit_obj(e, ap);
		if (rot) {
			double m[6] = { vm[0], vm[1], vm[2], vm[3], 0, 0 };
			pdf_dict_put(ar, apd->t == PO_STREAM ? apd->u.stm.dict : apd, "Matrix", pdf_new_nums(ar, m, 6));
		}
		PObj *apdict = pdf_new(ar, PO_DICT);
		pdf_dict_put(ar, apdict, "N", pdf_ref(ar, ap));
		pdf_dict_put(ar, widget, "AP", apdict);
	}
	PObj *af = acroform_rw(e);
	if (!af) { pdf_edit_free(e); snprintf(err, en, "這份文件的結構不能加簽章欄位"); return NULL; }
	pdf_dict_put(ar, af, "SigFlags", pdf_new_num(ar, 3));
	if (!(o->field && *o->field)) {
		int wnum = pdf_edit_add(e, widget);
		pdf_array_push(ar, fields_rw(e, af), pdf_ref(ar, wnum));
		PObj *annots = annots_rw2(e, page);
		if (annots) pdf_array_push(ar, annots, pdf_ref(ar, wnum));
	}
	/* 寫出去，找佔位 */
	size_t n;
	unsigned char *out = pdf_edit_save(e, &n, err, en);
	pdf_edit_free(e);
	if (!out) return NULL;
	unsigned char *brp = find_mem(out, n, BR_HOLDER, p->len);
	unsigned char *lt = brp ? find_mem(out, n, "/Contents <", (size_t)(brp - out)) : NULL;
	if (lt) lt += 10;
	unsigned char *gt = lt ? memchr(lt, '>', n - (size_t)(lt - out)) : NULL;
	if (!brp || !lt || !gt || (size_t)(gt - lt - 1) != reserve * 2) { free(out); snprintf(err, en, "找不到簽章的位置"); return NULL; }
	size_t a1 = (size_t)(lt - out), c0 = (size_t)(gt - out) + 1, c1 = n - c0;
	char brs[64];
	int bl = snprintf(brs, sizeof brs, "[0 %zu %zu %zu", a1, c0, c1);
	size_t hl = strlen(BR_HOLDER);
	if (bl + 1 > (int)hl) { free(out); snprintf(err, en, "檔案太大"); return NULL; }
	memset(brp, ' ', hl);
	memcpy(brp, brs, (size_t)bl);
	brp[hl - 1] = ']';
	int dn;
	unsigned char *der = cms_sign(s, out, a1, out + c0, c1, o->tsa_url, &dn, err, en);
	if (!der) { free(out); return NULL; }
	if ((size_t)dn > reserve) { *need = dn; OPENSSL_free(der); free(out); return NULL; }
	static const char hx[] = "0123456789abcdef";
	for (int i = 0; i < dn; i++) { lt[1 + 2 * i] = (unsigned char)hx[der[i] >> 4]; lt[2 + 2 * i] = (unsigned char)hx[der[i] & 15]; }
	OPENSSL_free(der);
	*len = n;
	return out;
}

unsigned char *pdf_sign(Pdf *p, PdfSigner *s, const PdfSignOpts *o, size_t *len, char *err, size_t en)
{
	if (p->repaired || p->startxref <= 0) { snprintf(err, en, "檔案的結構有損壞，要先重新整理才能簽署"); return NULL; }
	size_t reserve = o->tsa_url && *o->tsa_url ? 24576 : 8192;   /* 時間戳記裡有伺服器的憑證鏈，比較大 */
	for (int pass = 0; pass < 2; pass++) {
		int need = 0;
		unsigned char *r = sign_once(p, s, o, reserve, len, &need, err, en);
		if (r || !need) return r;
		reserve = (size_t)need + 2048;
	}
	snprintf(err, en, "簽章太大");
	return NULL;
}

/* ------------------------------------------------------------------ */
/* 驗證                                                                */
/* ------------------------------------------------------------------ */

/* 使用者直接信任的憑證：跟簽署人的憑證一模一樣就算信任（同名的自簽憑證可能有好幾張） */
static int directly_trusted(X509 *cert, const char *dir)
{
	DIR *d = dir ? opendir(dir) : NULL;
	if (!d) return 0;
	int hit = 0;
	struct dirent *e;
	while (!hit && (e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char path[4096];
		snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
		FILE *f = fopen(path, "r");
		if (!f) continue;
		X509 *x;
		while (!hit && (x = PEM_read_X509(f, NULL, NULL, NULL))) { hit = !X509_cmp(x, cert); X509_free(x); }
		fclose(f);
	}
	closedir(d);
	ERR_clear_error();
	return hit;
}

static void add_trust_dir(X509_STORE *st, const char *dir)
{
	DIR *d = dir ? opendir(dir) : NULL;
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char path[4096];
		snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
		FILE *f = fopen(path, "r");
		if (!f) continue;
		X509 *x;
		while ((x = PEM_read_X509(f, NULL, NULL, NULL))) { X509_STORE_add_cert(st, x); X509_free(x); }
		fclose(f);
		ERR_clear_error();
	}
	closedir(d);
}

/* 簽章上的時間戳記：要蓋在這個簽章值上、戳記本身的簽章正確；再看時間戳記伺服器的憑證可不可信 */
static void check_timestamp(CMS_SignerInfo *s0, X509_ATTRIBUTE *at, PdfSigInfo *si, const char *trust_dir)
{
	const ASN1_TYPE *tv = X509_ATTRIBUTE_get0_type(at, 0);
	if (!tv || ASN1_TYPE_get(tv) != V_ASN1_SEQUENCE) return;
	const ASN1_STRING *seq = X509_ATTRIBUTE_get0_data(at, 0, V_ASN1_SEQUENCE, NULL);   /* ASN1_STRING 不透明（OpenSSL 4）：用存取函式 */
	if (!seq) return;
	const unsigned char *q = ASN1_STRING_get0_data(seq);
	CMS_ContentInfo *tc = d2i_CMS_ContentInfo(NULL, &q, ASN1_STRING_length(seq));
	if (!tc) { ERR_clear_error(); return; }
	BIO *out = BIO_new(BIO_s_mem());
	int ok = out && CMS_verify(tc, NULL, NULL, NULL, out, CMS_NO_SIGNER_CERT_VERIFY | CMS_BINARY) == 1;
	char *inner = NULL;
	long in = ok ? BIO_get_mem_data(out, &inner) : 0;
	const unsigned char *ip = (const unsigned char *)inner;
	TS_TST_INFO *tst = in > 0 ? d2i_TS_TST_INFO(NULL, &ip, in) : NULL;
	if (tst) {
		/* 戳記的雜湊要等於這個簽章值的雜湊 */
		TS_MSG_IMPRINT *mi = TS_TST_INFO_get_msg_imprint(tst);
		X509_ALGOR *al = TS_MSG_IMPRINT_get_algo(mi);
		ASN1_OCTET_STRING *want = TS_MSG_IMPRINT_get_msg(mi);
		const EVP_MD *md = al ? EVP_get_digestbyobj(al->algorithm) : NULL;
		ASN1_OCTET_STRING *sv = CMS_SignerInfo_get0_signature(s0);
		unsigned char h[EVP_MAX_MD_SIZE];
		unsigned int hl = 0;
		if (md && want && sv && EVP_Digest(ASN1_STRING_get0_data(sv), (size_t)ASN1_STRING_length(sv), h, &hl, md, NULL) &&
		    (int)hl == ASN1_STRING_length(want) && !memcmp(h, ASN1_STRING_get0_data(want), hl))
			si->ts_ok = 1;
		struct tm tm;
		const ASN1_GENERALIZEDTIME *gt = TS_TST_INFO_get_time(tst);
		if (gt && ASN1_TIME_to_tm(gt, &tm)) si->ts_time = timegm(&tm);
		else si->ts_ok = 0;
	}
	/* 時間戳記伺服器 */
	STACK_OF(X509) *signers = ok ? CMS_get0_signers(tc) : NULL;
	X509 *tsa = sk_X509_num(signers) > 0 ? sk_X509_value(signers, 0) : NULL;
	if (tsa) {
		cert_name(X509_get_subject_name(tsa), si->tsa, sizeof si->tsa);
		STACK_OF(X509) *certs = CMS_get1_certs(tc);
		X509_STORE *st = X509_STORE_new();
		X509_STORE_CTX *ctx = X509_STORE_CTX_new();
		if (st && ctx) {
			X509_STORE_set_default_paths(st);
			add_trust_dir(st, trust_dir);
			if (X509_STORE_CTX_init(ctx, st, tsa, certs)) {
				X509_STORE_CTX_set_purpose(ctx, X509_PURPOSE_TIMESTAMP_SIGN);
				if (si->ts_time) X509_VERIFY_PARAM_set_time(X509_STORE_CTX_get0_param(ctx), si->ts_time);
				si->ts_trusted = X509_verify_cert(ctx) == 1 || directly_trusted(tsa, trust_dir);
			}
		}
		X509_STORE_CTX_free(ctx);
		X509_STORE_free(st);
		sk_X509_pop_free(certs, X509_free);
	}
	sk_X509_free(signers);
	TS_TST_INFO_free(tst);
	BIO_free(out);
	CMS_ContentInfo_free(tc);
	ERR_clear_error();
}

static const char *trust_reason(int code)
{
	switch (code) {
	case X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT: return "自己簽發的憑證（不是憑證機構發的），無法確認是不是本人";
	case X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN:
	case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY:
	case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT: return "發證機構的根憑證不在信任清單裡";
	case X509_V_ERR_CERT_HAS_EXPIRED: return "簽署時憑證已經過期";
	case X509_V_ERR_CERT_NOT_YET_VALID: return "簽署時憑證還沒生效";
	case X509_V_ERR_CERT_SIGNATURE_FAILURE: return "憑證本身的簽章不正確";
	case X509_V_ERR_INVALID_PURPOSE: return "這張憑證不能用來簽署";
	default: return NULL;
	}
}

/* 兩個版本的頁面一不一樣（頁數、大小、旋轉、內容） */
static int pages_same(Pdf *a, Pdf *b)
{
	if (a->npages != b->npages) return 0;
	for (int i = 0; i < a->npages; i++) {
		PdfPage *x = &a->pages[i], *y = &b->pages[i];
		if (x->rotate != y->rotate || memcmp(x->media, y->media, sizeof x->media) || memcmp(x->crop, y->crop, sizeof x->crop)) return 0;
		size_t la = 0, lb = 0;
		unsigned char *ca = pdf_contents(a, x->dict, &la), *cb = pdf_contents(b, y->dict, &lb);
		int same = la == lb && (!la || (ca && cb && !memcmp(ca, cb, la)));
		free(ca);
		free(cb);
		if (!same) return 0;
	}
	return 1;
}

static void verify_one(Pdf *p, PObj *sig, PdfSigInfo *si, const char *pw, const char *trust_dir)
{
	si->status = PS_UNSUPPORTED;
	const char *sub = pdf_name(pdf_get(p, sig, "SubFilter"));
	snprintf(si->subfilter, sizeof si->subfilter, "%s", sub ? sub : "?");
	char *t;
	t = pdf_text_utf8(pdf_get(p, sig, "Name")); snprintf(si->name, sizeof si->name, "%s", t); free(t);
	t = pdf_text_utf8(pdf_get(p, sig, "Reason")); snprintf(si->reason, sizeof si->reason, "%s", t); free(t);
	t = pdf_text_utf8(pdf_get(p, sig, "Location")); snprintf(si->location, sizeof si->location, "%s", t); free(t);
	t = pdf_text_utf8(pdf_get(p, sig, "ContactInfo")); snprintf(si->contact, sizeof si->contact, "%s", t); free(t);
	t = pdf_text_utf8(pdf_get(p, sig, "M")); snprintf(si->when, sizeof si->when, "%s", t); free(t);
	/* 認證簽章（DocMDP） */
	PObj *ref = pdf_get(p, sig, "Reference");
	for (int i = 0; i < pdf_len(ref); i++) {
		PObj *r = pdf_at(p, ref, i);
		if (pdf_is_name(pdf_get(p, r, "TransformMethod"), "DocMDP")) si->docmdp = (int)pdf_int(pdf_get(p, pdf_get(p, r, "TransformParams"), "P"), 2);
	}
	PObj *bra = pdf_get(p, sig, "ByteRange"), *cont = pdf_get(p, sig, "Contents");
	long long br[4];
	if (pdf_len(bra) != 4 || cont->t != PO_STR) { si->status = PS_BADRANGE; return; }
	for (int i = 0; i < 4; i++) br[i] = pdf_int(pdf_at(p, bra, i), -1);
	size_t L = p->len;
	if (br[0] != 0 || br[1] < 1 || br[2] <= br[1] || br[3] < 0 || (unsigned long long)br[2] + (unsigned long long)br[3] > L) { si->status = PS_BADRANGE; return; }
	si->rev_len = br[2] + br[3];
	/* 範圍外面那一段要剛好是 /Contents 的十六進位字串 */
	const unsigned char *d = p->data;
	long long gap = br[2] - br[1];
	if (d[br[1]] != '<' || d[br[2] - 1] != '>' || gap - 2 < (long long)cont->u.s.n * 2 || gap - 2 > (long long)cont->u.s.n * 2 + 1) { si->status = PS_BADRANGE; return; }
	/* 之後還有沒有東西（只有空白不算） */
	size_t k = (size_t)si->rev_len;
	while (k < L && (d[k] == ' ' || d[k] == '\r' || d[k] == '\n' || d[k] == '\t' || d[k] == 0)) k++;
	si->covers_all = k >= L;
	/* 簽章 */
	const unsigned char *der = (const unsigned char *)cont->u.s.s;
	CMS_ContentInfo *cms = d2i_CMS_ContentInfo(NULL, &der, cont->u.s.n);
	int known = sub && (!strcmp(sub, "adbe.pkcs7.detached") || !strcmp(sub, "ETSI.CAdES.detached") || !strcmp(sub, "adbe.pkcs7.sha1") || !strcmp(sub, "ETSI.RFC3161"));
	if (!cms) { ERR_clear_error(); if (known) si->status = PS_BAD; return; }
	BIO *data = BIO_new(BIO_s_mem());
	BIO_write(data, d, (int)br[1]);
	BIO_write(data, d + br[2], (int)br[3]);
	int ok = 0;
	if (sub && (!strcmp(sub, "adbe.pkcs7.detached") || !strcmp(sub, "ETSI.CAdES.detached"))) {
		ok = CMS_verify(cms, NULL, NULL, data, NULL, CMS_NO_SIGNER_CERT_VERIFY | CMS_BINARY) == 1;
		si->status = ok ? PS_OK : PS_BAD;
	} else if (sub && (!strcmp(sub, "adbe.pkcs7.sha1") || !strcmp(sub, "ETSI.RFC3161"))) {
		/* 簽章裡包著雜湊（sha1）或時間戳記（TSTInfo 的 messageImprint） */
		BIO *out = BIO_new(BIO_s_mem());
		ok = CMS_verify(cms, NULL, NULL, NULL, out, CMS_NO_SIGNER_CERT_VERIFY | CMS_BINARY) == 1;
		char *inner;
		long in = BIO_get_mem_data(out, &inner);
		unsigned char md[EVP_MAX_MD_SIZE];
		unsigned int ml = 0;
		const EVP_MD *alg = EVP_sha1();
		const unsigned char *want = (const unsigned char *)inner;
		long wl = in;
		TS_TST_INFO *tst = NULL;
		if (!strcmp(sub, "ETSI.RFC3161")) {
			const unsigned char *q = (const unsigned char *)inner;
			tst = d2i_TS_TST_INFO(NULL, &q, in);
			TS_MSG_IMPRINT *mi = tst ? TS_TST_INFO_get_msg_imprint(tst) : NULL;
			X509_ALGOR *al = mi ? TS_MSG_IMPRINT_get_algo(mi) : NULL;
			ASN1_OCTET_STRING *h = mi ? TS_MSG_IMPRINT_get_msg(mi) : NULL;
			alg = al ? EVP_get_digestbyobj(al->algorithm) : NULL;
			want = h ? ASN1_STRING_get0_data(h) : NULL;
			wl = h ? ASN1_STRING_length(h) : 0;
			si->timestamp = 1;
		} else {
			/* adbe.pkcs7.sha1 的內容是 OCTET STRING 包著的 SHA-1 */
			const unsigned char *q = (const unsigned char *)inner;
			ASN1_OCTET_STRING *os = d2i_ASN1_OCTET_STRING(NULL, &q, in);
			static unsigned char buf[64];
			if (os && ASN1_STRING_length(os) <= 64) { wl = ASN1_STRING_length(os); memcpy(buf, ASN1_STRING_get0_data(os), (size_t)wl); want = buf; }
			ASN1_OCTET_STRING_free(os);
		}
		if (ok && alg && want) {
			EVP_MD_CTX *c = EVP_MD_CTX_new();
			EVP_DigestInit_ex(c, alg, NULL);
			EVP_DigestUpdate(c, d, (size_t)br[1]);
			EVP_DigestUpdate(c, d + br[2], (size_t)br[3]);
			EVP_DigestFinal_ex(c, md, &ml);
			EVP_MD_CTX_free(c);
			ok = (long)ml == wl && !memcmp(md, want, ml);
		} else ok = 0;
		TS_TST_INFO_free(tst);
		BIO_free(out);
		si->status = ok ? PS_OK : PS_BAD;
	}
	BIO_free(data);
	ERR_clear_error();
	/* 簽署人與時間 */
	STACK_OF(CMS_SignerInfo) *sis = CMS_get0_SignerInfos(cms);
	STACK_OF(X509) *certs = CMS_get1_certs(cms);
	X509 *signer = NULL;
	if (sk_CMS_SignerInfo_num(sis) > 0) {
		CMS_SignerInfo *s0 = sk_CMS_SignerInfo_value(sis, 0);
		for (int i = 0; i < sk_X509_num(certs) && !signer; i++)
			if (!CMS_SignerInfo_cert_cmp(s0, sk_X509_value(certs, i))) signer = sk_X509_value(certs, i);
		int ti = CMS_signed_get_attr_by_NID(s0, NID_pkcs9_signingTime, -1);
		X509_ATTRIBUTE *at = ti >= 0 ? CMS_signed_get_attr(s0, ti) : NULL;
		const ASN1_TYPE *tv = at ? X509_ATTRIBUTE_get0_type(at, 0) : NULL;
		if (tv && (ASN1_TYPE_get(tv) == V_ASN1_UTCTIME || ASN1_TYPE_get(tv) == V_ASN1_GENERALIZEDTIME)) {
			struct tm tm;
			if (ASN1_TIME_to_tm((const ASN1_TIME *)tv->value.asn1_string, &tm)) si->sign_time = timegm(&tm);
		}
		int ti2 = CMS_unsigned_get_attr_by_NID(s0, NID_id_smime_aa_timeStampToken, -1);
		if (ti2 >= 0) {
			si->timestamp = 1;
			check_timestamp(s0, CMS_unsigned_get_attr(s0, ti2), si, trust_dir);
			if (si->ts_ok) si->sign_time = si->ts_time;   /* 戳記上的時間比簽署人電腦寫的可信 */
		}
	}
	if (!si->sign_time && si->when[0]) {
		/* /M：D:YYYYMMDDHHmmSS+08'00' */
		const char *m = si->when + (strncmp(si->when, "D:", 2) ? 0 : 2);
		struct tm tm = { 0 };
		if (sscanf(m, "%4d%2d%2d%2d%2d%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) >= 3) {
			tm.tm_year -= 1900;
			tm.tm_mon -= 1;
			time_t u = timegm(&tm);
			const char *z = m + 14;
			if (strlen(m) >= 14 && (*z == '+' || *z == '-')) {
				int hh = 0, mm = 0;
				sscanf(z + 1, "%2d'%2d", &hh, &mm);
				u -= (*z == '+' ? 1 : -1) * (hh * 3600 + mm * 60);
			}
			si->sign_time = u;
		}
	}
	if (signer) {
		cert_name(X509_get_subject_name(signer), si->signer, sizeof si->signer);
		cert_name(X509_get_issuer_name(signer), si->issuer, sizeof si->issuer);
		name_entry(X509_get_subject_name(signer), NID_organizationName, si->org, sizeof si->org);
		name_entry(X509_get_subject_name(signer), NID_pkcs9_emailAddress, si->email, sizeof si->email);
		asn1_time_str(X509_get0_notBefore(signer), si->valid_from, sizeof si->valid_from);
		asn1_time_str(X509_get0_notAfter(signer), si->valid_to, sizeof si->valid_to);
		BIO *pb = BIO_new(BIO_s_mem());
		PEM_write_bio_X509(pb, signer);
		char *pp;
		long pn = BIO_get_mem_data(pb, &pp);
		si->cert_pem = malloc((size_t)pn + 1);
		if (si->cert_pem) { memcpy(si->cert_pem, pp, (size_t)pn); si->cert_pem[pn] = 0; }
		BIO_free(pb);
		/* 憑證鏈 */
		X509_STORE *st = X509_STORE_new();
		X509_STORE_set_default_paths(st);
		add_trust_dir(st, trust_dir);
		X509_STORE_CTX *ctx = X509_STORE_CTX_new();
		if (st && ctx && X509_STORE_CTX_init(ctx, st, signer, certs)) {
			if (si->sign_time) {
				X509_VERIFY_PARAM *vp = X509_STORE_CTX_get0_param(ctx);
				X509_VERIFY_PARAM_set_time(vp, si->sign_time);
			}
			int v = X509_verify_cert(ctx);
			int code = X509_STORE_CTX_get_error(ctx);
			if (v != 1 && directly_trusted(signer, trust_dir)) v = 1;
			si->trusted = v == 1;
			si->trust_code = v == 1 ? 0 : code;
			if (v != 1) {
				const char *r = trust_reason(code);
				snprintf(si->trust_msg, sizeof si->trust_msg, "%s", r ? r : X509_verify_cert_error_string(code));
				si->self_signed = code == X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT;
			}
		}
		X509_STORE_CTX_free(ctx);
		X509_STORE_free(st);
	} else { snprintf(si->trust_msg, sizeof si->trust_msg, "簽章裡沒有簽署人的憑證"); si->trust_code = -1; }
	if (!si->signer[0]) snprintf(si->signer, sizeof si->signer, "%s", si->name[0] ? si->name : "?");
	sk_X509_pop_free(certs, X509_free);
	CMS_ContentInfo_free(cms);
	ERR_clear_error();
	/* 簽署之後的修改 */
	if (si->status == PS_OK && !si->covers_all) {
		si->later = 2;
		unsigned char *rev = malloc((size_t)si->rev_len + 1);
		PdfData *rd = rev ? pdf_data_mem(rev, (size_t)si->rev_len) : NULL;
		if (rev) memcpy(rev, d, (size_t)si->rev_len);
		char err[128];
		Pdf *old = rd ? pdf_open(rd, err, sizeof err) : NULL;
		if (rd) pdf_data_unref(rd);
		if (old && old->need_password) pdf_unlock(old, pw ? pw : "");
		if (old && !old->need_password && pages_same(old, p)) si->later = 1;
		if (old) pdf_close(old);
	}
}

static void walk_fields(Pdf *p, PObj *kids, PdfSigInfo **v, int *n, int *cap, const char *pw, const char *trust_dir, int depth)
{
	for (int i = 0; i < pdf_len(kids) && depth < 16; i++) {
		PObj *r = kids->u.a.v[i];
		PObj *f = pdf_resolve(p, r);
		if (f->t != PO_DICT) continue;
		if (pdf_dict_raw(f, "T")->t == PO_NULL) continue;
		if (!terminal(p, f)) { walk_fields(p, pdf_get(p, f, "Kids"), v, n, cap, pw, trust_dir, depth + 1); continue; }
		if (!pdf_is_name(inh(p, f, "FT"), "Sig")) continue;
		if (*n == *cap) {
			*cap = *cap ? *cap * 2 : 4;
			PdfSigInfo *nv = realloc(*v, (size_t)*cap * sizeof *nv);
			if (!nv) return;
			*v = nv;
		}
		PdfSigInfo *si = &(*v)[(*n)++];
		memset(si, 0, sizeof *si);
		field_name(p, f, si->field, sizeof si->field);
		PObj *w = widget_of(p, f, NULL);
		si->page = -1;
		PObj *pg = pdf_dict_raw(w, "P");
		if (pg->t != PO_NULL) si->page = pdf_page_index(p, pg);
		if (si->page < 0) {
			/* 沒有 /P：找哪一頁的 /Annots 有它 */
			for (int q = 0; q < p->npages && si->page < 0; q++) {
				PObj *an = pdf_get(p, p->pages[q].dict, "Annots");
				for (int j = 0; j < pdf_len(an); j++) if (pdf_at(p, an, j) == w) { si->page = q; break; }
			}
		}
		pdf_rect(p, pdf_get(p, w, "Rect"), si->rect);
		PObj *sig = pdf_get(p, f, "V");
		if (sig->t != PO_DICT) { si->status = PS_EMPTY; continue; }
		verify_one(p, sig, si, pw, trust_dir);
	}
}

int pdf_sig_list(Pdf *p, const char *pw, const char *trust_dir, PdfSigInfo **out)
{
	*out = NULL;
	PObj *af = pdf_get(p, p->root, "AcroForm");
	PdfSigInfo *v = NULL;
	int n = 0, cap = 0;
	walk_fields(p, pdf_get(p, af, "Fields"), &v, &n, &cap, pw, trust_dir, 0);
	*out = v;
	return n;
}

void pdf_sig_list_free(PdfSigInfo *s, int n)
{
	for (int i = 0; i < n; i++) free(s[i].cert_pem);
	free(s);
}
