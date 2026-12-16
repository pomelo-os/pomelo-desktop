/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-p11.c — 讀卡機上的憑證（PKCS#11）：自然人憑證、工商憑證等智慧卡
 *
 * 不連結任何 PKCS#11 函式庫：執行時用 dlopen 載入卡片的模組（自然人憑證是內政部 HiCOS 元件的
 * libHicosPKCS11.so，其他卡片多半是 OpenSC 的 opensc-pkcs11.so，也會找 p11-kit 登記的模組），
 * 只用到列出憑證、登入、簽章幾個函式。私密金鑰不會離開卡片：要簽的雜湊送進卡片，卡片回傳簽章。
 * 下面的型別照 PKCS#11 2.40／3.x 的定義（只寫用得到的部分，函式表的順序不能變）。
 */
#define _GNU_SOURCE
#include "pdf.h"
#include <dirent.h>
#include <dlfcn.h>
#include <glob.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

typedef unsigned long CK_ULONG, CK_RV, CK_SLOT_ID, CK_SESSION_HANDLE, CK_OBJECT_HANDLE, CK_FLAGS, CK_ATTRIBUTE_TYPE, CK_MECHANISM_TYPE;
typedef struct { unsigned char major, minor; } CK_VERSION;
typedef struct { CK_ATTRIBUTE_TYPE type; void *pValue; CK_ULONG ulValueLen; } CK_ATTRIBUTE;
typedef struct { CK_MECHANISM_TYPE mechanism; void *pParameter; CK_ULONG ulParameterLen; } CK_MECHANISM;
typedef struct {
	unsigned char label[32], manufacturerID[32], model[16], serialNumber[16];
	CK_FLAGS flags;
	CK_ULONG ulMaxSessionCount, ulSessionCount, ulMaxRwSessionCount, ulRwSessionCount, ulMaxPinLen, ulMinPinLen,
	         ulTotalPublicMemory, ulFreePublicMemory, ulTotalPrivateMemory, ulFreePrivateMemory;
	CK_VERSION hardwareVersion, firmwareVersion;
	unsigned char utcTime[16];
} CK_TOKEN_INFO;
typedef struct { void *CreateMutex, *DestroyMutex, *LockMutex, *UnlockMutex; CK_FLAGS flags; void *pReserved; } CK_C_INITIALIZE_ARGS;

typedef struct {
	CK_VERSION version;
	CK_RV (*C_Initialize)(void *);
	CK_RV (*C_Finalize)(void *);
	void *C_GetInfo, *C_GetFunctionList;
	CK_RV (*C_GetSlotList)(unsigned char, CK_SLOT_ID *, CK_ULONG *);
	void *C_GetSlotInfo;
	CK_RV (*C_GetTokenInfo)(CK_SLOT_ID, CK_TOKEN_INFO *);
	void *C_GetMechanismList, *C_GetMechanismInfo, *C_InitToken, *C_InitPIN, *C_SetPIN;
	CK_RV (*C_OpenSession)(CK_SLOT_ID, CK_FLAGS, void *, void *, CK_SESSION_HANDLE *);
	CK_RV (*C_CloseSession)(CK_SESSION_HANDLE);
	void *C_CloseAllSessions, *C_GetSessionInfo, *C_GetOperationState, *C_SetOperationState;
	CK_RV (*C_Login)(CK_SESSION_HANDLE, CK_ULONG, unsigned char *, CK_ULONG);
	CK_RV (*C_Logout)(CK_SESSION_HANDLE);
	void *C_CreateObject, *C_CopyObject, *C_DestroyObject, *C_GetObjectSize;
	CK_RV (*C_GetAttributeValue)(CK_SESSION_HANDLE, CK_OBJECT_HANDLE, CK_ATTRIBUTE *, CK_ULONG);
	void *C_SetAttributeValue;
	CK_RV (*C_FindObjectsInit)(CK_SESSION_HANDLE, CK_ATTRIBUTE *, CK_ULONG);
	CK_RV (*C_FindObjects)(CK_SESSION_HANDLE, CK_OBJECT_HANDLE *, CK_ULONG, CK_ULONG *);
	CK_RV (*C_FindObjectsFinal)(CK_SESSION_HANDLE);
	void *C_EncryptInit, *C_Encrypt, *C_EncryptUpdate, *C_EncryptFinal, *C_DecryptInit, *C_Decrypt, *C_DecryptUpdate,
	     *C_DecryptFinal, *C_DigestInit, *C_Digest, *C_DigestUpdate, *C_DigestKey, *C_DigestFinal;
	CK_RV (*C_SignInit)(CK_SESSION_HANDLE, CK_MECHANISM *, CK_OBJECT_HANDLE);
	CK_RV (*C_Sign)(CK_SESSION_HANDLE, unsigned char *, CK_ULONG, unsigned char *, CK_ULONG *);
	/* 後面的函式用不到 */
} CK_FUNCTION_LIST;
_Static_assert(offsetof(CK_FUNCTION_LIST, C_Sign) == sizeof(void *) + 43 * sizeof(void *), "PKCS#11 函式表的順序");

#define CKR_OK                           0x000UL
#define CKR_FUNCTION_NOT_SUPPORTED       0x054UL
#define CKR_PIN_INCORRECT                0x0A0UL
#define CKR_PIN_LEN_RANGE                0x0A2UL
#define CKR_PIN_EXPIRED                  0x0A3UL
#define CKR_PIN_LOCKED                   0x0A4UL
#define CKR_TOKEN_NOT_PRESENT            0x0E0UL
#define CKR_USER_ALREADY_LOGGED_IN       0x100UL
#define CKR_CRYPTOKI_ALREADY_INITIALIZED 0x191UL
#define CKA_CLASS                0x000UL
#define CKA_VALUE                0x011UL
#define CKA_CERTIFICATE_TYPE     0x080UL
#define CKA_KEY_TYPE             0x100UL
#define CKA_ID                   0x102UL
#define CKA_ALWAYS_AUTHENTICATE  0x202UL
#define CKO_CERTIFICATE          1UL
#define CKO_PRIVATE_KEY          3UL
#define CKC_X_509                0UL
#define CKK_RSA                  0UL
#define CKK_EC                   3UL
#define CKM_RSA_PKCS             0x0001UL
#define CKM_ECDSA                0x1041UL
#define CKU_USER                 1UL
#define CKU_CONTEXT_SPECIFIC     2UL
#define CKF_SERIAL_SESSION       0x004UL
#define CKF_OS_LOCKING_OK        0x002UL
#define CKF_LOGIN_REQUIRED       0x004UL
#define CKF_PROTECTED_AUTHENTICATION_PATH 0x100UL
#define CKF_USER_PIN_COUNT_LOW   0x10000UL
#define CKF_USER_PIN_FINAL_TRY   0x20000UL
#define CKF_USER_PIN_LOCKED      0x40000UL

/* ------------------------------------------------------------------ */
/* 模組                                                                */
/* ------------------------------------------------------------------ */

typedef struct { void *dl; CK_FUNCTION_LIST *f; int inited; } Mod;

static int mod_open(const char *path, Mod *m)
{
	memset(m, 0, sizeof *m);
	m->dl = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!m->dl) return -1;
	CK_RV (*gfl)(CK_FUNCTION_LIST **) = (CK_RV (*)(CK_FUNCTION_LIST **))dlsym(m->dl, "C_GetFunctionList");
	if (!gfl || gfl(&m->f) != CKR_OK || !m->f || m->f->version.major < 2) return -1;
	CK_C_INITIALIZE_ARGS a = { .flags = CKF_OS_LOCKING_OK };
	CK_RV r = m->f->C_Initialize(&a);
	if (r == CKR_OK) m->inited = 1;
	else if (r != CKR_CRYPTOKI_ALREADY_INITIALIZED) return -1;
	return 0;
}

/* 不 dlclose：有些廠商的模組卸載後會出問題，留在記憶體裡比較安全 */
static void mod_close(Mod *m)
{
	if (m->f && m->inited) m->f->C_Finalize(NULL);
	m->inited = 0;
}

static void add_cand(char (*v)[PATH_MAX], int *n, int max, const char *p)
{
	if (!p || !*p || *n >= max || access(p, R_OK)) return;
	char real[PATH_MAX];
	if (!realpath(p, real)) return;
	for (int i = 0; i < *n; i++) if (!strcmp(v[i], real)) return;
	snprintf(v[(*n)++], PATH_MAX, "%s", real);
}

/* p11-kit 登記的模組（/usr/share/p11-kit/modules 裡 .module 檔的「module:」）；信任清單、鑰匙圈不算 */
static void p11kit_modules(char (*v)[PATH_MAX], int *n, int max)
{
	static const char *const dirs[] = { "/etc/pkcs11/modules", "/usr/share/p11-kit/modules" };
	static const char *const libdirs[] = { "/usr/lib/x86_64-linux-gnu/pkcs11", "/usr/lib64/pkcs11", "/usr/lib/pkcs11",
	                                       "/usr/lib/aarch64-linux-gnu/pkcs11" };
	for (unsigned d = 0; d < sizeof dirs / sizeof *dirs; d++) {
		DIR *dd = opendir(dirs[d]);
		struct dirent *e;
		while (dd && (e = readdir(dd))) {
			if (!strstr(e->d_name, ".module")) continue;
			char path[PATH_MAX + 300], line[PATH_MAX];
			snprintf(path, sizeof path, "%s/%s", dirs[d], e->d_name);
			FILE *f = fopen(path, "r");
			while (f && fgets(line, sizeof line, f)) {
				char *l = line;
				while (*l == ' ' || *l == '\t') l++;
				if (strncmp(l, "module:", 7)) continue;
				l += 7;
				while (*l == ' ' || *l == '\t') l++;
				l[strcspn(l, " \t\r\n")] = 0;
				if (!*l || strstr(l, "p11-kit-trust") || strstr(l, "gnome-keyring")) continue;
				if (*l == '/') add_cand(v, n, max, l);
				else for (unsigned k = 0; k < sizeof libdirs / sizeof *libdirs; k++) {
					char full[PATH_MAX + 64];
					snprintf(full, sizeof full, "%s/%s", libdirs[k], l);
					add_cand(v, n, max, full);
				}
			}
			if (f) fclose(f);
		}
		if (dd) closedir(dd);
	}
}

/* 可能的模組：環境變數、使用者指定的、HiCOS（自然人憑證）、OpenSC、p11-kit 登記的 */
static int candidates(const char *extra, char (*v)[PATH_MAX], int max)
{
	int n = 0;
	add_cand(v, &n, max, getenv("POMELO_PKCS11_MODULE"));
	add_cand(v, &n, max, extra);
	static const char *const pats[] = {
		"/usr/local/lib/*[Hh][Ii][Cc][Oo][Ss]*[Pp][Kk][Cc][Ss]11*.so*", "/usr/lib/*[Hh][Ii][Cc][Oo][Ss]*[Pp][Kk][Cc][Ss]11*.so*",
		"/usr/lib64/*[Hh][Ii][Cc][Oo][Ss]*[Pp][Kk][Cc][Ss]11*.so*", "/usr/lib/x86_64-linux-gnu/*[Hh][Ii][Cc][Oo][Ss]*[Pp][Kk][Cc][Ss]11*.so*",
		"/opt/*/*[Hh][Ii][Cc][Oo][Ss]*[Pp][Kk][Cc][Ss]11*.so*", "/opt/*/lib*/*[Hh][Ii][Cc][Oo][Ss]*[Pp][Kk][Cc][Ss]11*.so*",
		"/usr/lib/x86_64-linux-gnu/opensc-pkcs11.so", "/usr/lib/x86_64-linux-gnu/pkcs11/opensc-pkcs11.so",
		"/usr/lib64/opensc-pkcs11.so", "/usr/lib64/pkcs11/opensc-pkcs11.so", "/usr/lib/opensc-pkcs11.so",
		"/usr/lib/aarch64-linux-gnu/opensc-pkcs11.so",
	};
	for (unsigned i = 0; i < sizeof pats / sizeof *pats; i++) {
		glob_t g;
		if (glob(pats[i], 0, NULL, &g) == 0)
			for (size_t k = 0; k < g.gl_pathc; k++) add_cand(v, &n, max, g.gl_pathv[k]);
		globfree(&g);
	}
	p11kit_modules(v, &n, max);
	return n;
}

/* ------------------------------------------------------------------ */
/* 列出卡片上的簽章憑證                                                */
/* ------------------------------------------------------------------ */

static void trim_pad(const unsigned char *s, size_t n, char *out, size_t on)
{
	while (n && (s[n - 1] == ' ' || s[n - 1] == 0)) n--;
	snprintf(out, on, "%.*s", (int)n, (const char *)s);
}

static unsigned char *attr_get(CK_FUNCTION_LIST *f, CK_SESSION_HANDLE s, CK_OBJECT_HANDLE o, CK_ATTRIBUTE_TYPE t, CK_ULONG *len)
{
	CK_ATTRIBUTE a = { t, NULL, 0 };
	if (f->C_GetAttributeValue(s, o, &a, 1) != CKR_OK || a.ulValueLen == (CK_ULONG)-1 || a.ulValueLen > (1 << 20)) return NULL;
	unsigned char *v = malloc(a.ulValueLen + 1);
	if (!v) return NULL;
	a.pValue = v;
	if (f->C_GetAttributeValue(s, o, &a, 1) != CKR_OK) { free(v); return NULL; }
	*len = a.ulValueLen;
	return v;
}

static void x509_name(X509_NAME *n, char *out, size_t on)
{
	out[0] = 0;
	int i = n ? X509_NAME_get_index_by_NID(n, NID_commonName, -1) : -1;
	if (i < 0) i = n ? X509_NAME_get_index_by_NID(n, NID_organizationName, -1) : -1;
	if (i < 0) return;
	unsigned char *u = NULL;
	int l = ASN1_STRING_to_UTF8(&u, X509_NAME_ENTRY_get_data(X509_NAME_get_entry(n, i)));
	if (l > 0) snprintf(out, on, "%.*s", l, (char *)u);
	OPENSSL_free(u);
}

/* 能用來簽文件的憑證：不是 CA，金鑰用途有數位簽章或不可否認（沒寫用途的也算） */
static int signing_cert(X509 *x)
{
	if (X509_check_ca(x)) return 0;
	uint32_t ku = X509_get_key_usage(x);
	if (ku == UINT32_MAX) return 1;
	return (ku & (KU_DIGITAL_SIGNATURE | KU_NON_REPUDIATION)) != 0;
}

int pdf_card_scan(const char *extra, int all, PdfCardCert **out, char *err, size_t en)
{
	*out = NULL;
	err[0] = 0;
	char (*cand)[PATH_MAX] = malloc(16 * PATH_MAX);
	if (!cand) return 0;
	int nc = candidates(extra, cand, 16), n = 0, cap = 0, ntok = 0, nmod = 0;
	PdfCardCert *v = NULL;
	for (int c = 0; c < nc; c++) {
		Mod m;
		if (mod_open(cand[c], &m)) { mod_close(&m); continue; }
		nmod++;
		CK_ULONG ns = 0;
		CK_SLOT_ID slots[16];
		if (m.f->C_GetSlotList(1, NULL, &ns) == CKR_OK && ns) {
			if (ns > 16) ns = 16;
			if (m.f->C_GetSlotList(1, slots, &ns) != CKR_OK) ns = 0;
		}
		for (CK_ULONG si = 0; si < ns; si++) {
			CK_TOKEN_INFO ti;
			memset(&ti, 0, sizeof ti);
			if (m.f->C_GetTokenInfo(slots[si], &ti) != CKR_OK) continue;
			ntok++;
			char tlabel[64];
			trim_pad(ti.label, sizeof ti.label, tlabel, sizeof tlabel);
			CK_SESSION_HANDLE s;
			if (m.f->C_OpenSession(slots[si], CKF_SERIAL_SESSION, NULL, NULL, &s) != CKR_OK) continue;
			CK_ULONG cls = CKO_CERTIFICATE, ctype = CKC_X_509;
			CK_ATTRIBUTE tmpl[] = { { CKA_CLASS, &cls, sizeof cls }, { CKA_CERTIFICATE_TYPE, &ctype, sizeof ctype } };
			CK_OBJECT_HANDLE objs[64];
			CK_ULONG no = 0;
			if (m.f->C_FindObjectsInit(s, tmpl, 2) == CKR_OK) {
				if (m.f->C_FindObjects(s, objs, 64, &no) != CKR_OK) no = 0;
				m.f->C_FindObjectsFinal(s);
			}
			for (CK_ULONG k = 0; k < no; k++) {
				CK_ULONG dl = 0, il = 0;
				unsigned char *der = attr_get(m.f, s, objs[k], CKA_VALUE, &dl);
				unsigned char *id = attr_get(m.f, s, objs[k], CKA_ID, &il);
				const unsigned char *q = der;
				X509 *x = der ? d2i_X509(NULL, &q, (long)dl) : NULL;
				if (x && (all || signing_cert(x)) && il <= sizeof v->id) {
					if (n == cap) { cap = cap ? cap * 2 : 8; PdfCardCert *nv = realloc(v, (size_t)cap * sizeof *v); if (!nv) { X509_free(x); free(der); free(id); break; } v = nv; }
					PdfCardCert *cc = &v[n++];
					memset(cc, 0, sizeof *cc);
					snprintf(cc->module, sizeof cc->module, "%s", cand[c]);
					cc->slot = slots[si];
					if (id) memcpy(cc->id, id, il);
					cc->idlen = (int)il;
					snprintf(cc->token, sizeof cc->token, "%s", tlabel);
					x509_name(X509_get_subject_name(x), cc->subject, sizeof cc->subject);
					x509_name(X509_get_issuer_name(x), cc->issuer, sizeof cc->issuer);
					struct tm tm;
					if (ASN1_TIME_to_tm(X509_get0_notAfter(x), &tm)) strftime(cc->valid_to, sizeof cc->valid_to, "%Y-%m-%d", &tm);
					cc->pinpad = (ti.flags & CKF_PROTECTED_AUTHENTICATION_PATH) != 0;
					cc->pin_final = (ti.flags & CKF_USER_PIN_FINAL_TRY) != 0;
					cc->pin_locked = (ti.flags & CKF_USER_PIN_LOCKED) != 0;
					cc->pin_low = (ti.flags & CKF_USER_PIN_COUNT_LOW) != 0;
					cc->min_pin = (int)ti.ulMinPinLen;
					cc->max_pin = (int)ti.ulMaxPinLen;
				}
				X509_free(x);
				free(der);
				free(id);
			}
			m.f->C_CloseSession(s);
		}
		mod_close(&m);
	}
	free(cand);
	ERR_clear_error();
	if (!n) {
		if (!nmod) snprintf(err, en, "nomodule");
		else if (!ntok) snprintf(err, en, "nocard");
		else snprintf(err, en, "nocert");
	}
	*out = v;
	return n;
}

void pdf_card_free(PdfCardCert *c) { free(c); }

/* ------------------------------------------------------------------ */
/* 登入與簽章                                                          */
/* ------------------------------------------------------------------ */

struct PdfCard {
	Mod m;
	CK_SESSION_HANDLE s;
	CK_OBJECT_HANDLE key;
	CK_ULONG ktype;
	int always_auth, logged_in;
	char pin[64];
	X509 *cert;
};

static void pin_msg(CK_RV r, const PdfCardCert *c, char *err, size_t en)
{
	if (r == CKR_PIN_INCORRECT) snprintf(err, en, c->pin_low || c->pin_final ? "pin-low" : "pin");
	else if (r == CKR_PIN_LOCKED) snprintf(err, en, "pin-locked");
	else if (r == CKR_PIN_LEN_RANGE) snprintf(err, en, "pin-len");
	else if (r == CKR_PIN_EXPIRED) snprintf(err, en, "pin-expired");
	else if (r == CKR_TOKEN_NOT_PRESENT) snprintf(err, en, "nocard");
	else snprintf(err, en, "card-error 0x%lx", r);
}

PdfCard *pdf_card_open(const PdfCardCert *c, const char *pin, X509 **cert, char *err, size_t en)
{
	err[0] = 0;
	PdfCard *k = calloc(1, sizeof *k);
	if (!k) return NULL;
	if (mod_open(c->module, &k->m)) { mod_close(&k->m); free(k); snprintf(err, en, "nomodule"); return NULL; }
	CK_FUNCTION_LIST *f = k->m.f;
	CK_RV r = f->C_OpenSession(c->slot, CKF_SERIAL_SESSION, NULL, NULL, &k->s);
	if (r != CKR_OK) { pin_msg(r, c, err, en); mod_close(&k->m); free(k); return NULL; }
	/* 憑證（再讀一次，確定是同一張卡） */
	CK_ULONG cls = CKO_CERTIFICATE;
	CK_ATTRIBUTE tc[] = { { CKA_CLASS, &cls, sizeof cls }, { CKA_ID, (void *)c->id, (CK_ULONG)c->idlen } };
	CK_OBJECT_HANDLE o;
	CK_ULONG no = 0;
	if (f->C_FindObjectsInit(k->s, tc, 2) == CKR_OK) { if (f->C_FindObjects(k->s, &o, 1, &no) != CKR_OK) no = 0; f->C_FindObjectsFinal(k->s); }
	if (no) {
		CK_ULONG dl = 0;
		unsigned char *der = attr_get(f, k->s, o, CKA_VALUE, &dl);
		const unsigned char *q = der;
		k->cert = der ? d2i_X509(NULL, &q, (long)dl) : NULL;
		free(der);
	}
	if (!k->cert) { snprintf(err, en, "nocert"); pdf_card_close(k); return NULL; }
	/* 登入：讀卡機有鍵盤的話 PIN 在讀卡機上輸入 */
	r = c->pinpad && (!pin || !*pin) ? f->C_Login(k->s, CKU_USER, NULL, 0)
	                                 : f->C_Login(k->s, CKU_USER, (unsigned char *)pin, pin ? (CK_ULONG)strlen(pin) : 0);
	if (r != CKR_OK && r != CKR_USER_ALREADY_LOGGED_IN) { pin_msg(r, c, err, en); pdf_card_close(k); return NULL; }
	k->logged_in = 1;
	if (pin) snprintf(k->pin, sizeof k->pin, "%s", pin);
	/* 對應的私密金鑰（同一個 CKA_ID） */
	cls = CKO_PRIVATE_KEY;
	CK_ATTRIBUTE tk[] = { { CKA_CLASS, &cls, sizeof cls }, { CKA_ID, (void *)c->id, (CK_ULONG)c->idlen } };
	no = 0;
	if (f->C_FindObjectsInit(k->s, tk, c->idlen ? 2 : 1) == CKR_OK) { if (f->C_FindObjects(k->s, &k->key, 1, &no) != CKR_OK) no = 0; f->C_FindObjectsFinal(k->s); }
	if (!no) { snprintf(err, en, "nokey"); pdf_card_close(k); return NULL; }
	CK_ULONG l = 0;
	unsigned char *kt = attr_get(f, k->s, k->key, CKA_KEY_TYPE, &l);
	k->ktype = kt && l == sizeof(CK_ULONG) ? *(CK_ULONG *)kt : (EVP_PKEY_get_base_id(X509_get0_pubkey(k->cert)) == EVP_PKEY_EC ? CKK_EC : CKK_RSA);
	free(kt);
	unsigned char *aa = attr_get(f, k->s, k->key, CKA_ALWAYS_AUTHENTICATE, &l);
	k->always_auth = aa && l >= 1 && aa[0];
	free(aa);
	*cert = X509_dup(k->cert);
	return k;
}

/* 在卡片上簽 SHA-256 雜湊；RSA 回傳 PKCS#1 v1.5 簽章，EC 回傳 DER 的 ECDSA-Sig-Value。呼叫者 free */
unsigned char *pdf_card_sign(PdfCard *k, const unsigned char *hash, int hlen, int *outn, char *err, size_t en)
{
	static const unsigned char sha256_info[] = { 0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20 };
	CK_FUNCTION_LIST *f = k->m.f;
	unsigned char in[sizeof sha256_info + 64];
	CK_ULONG inl;
	CK_MECHANISM mech = { k->ktype == CKK_EC ? CKM_ECDSA : CKM_RSA_PKCS, NULL, 0 };
	if (k->ktype == CKK_EC) { memcpy(in, hash, (size_t)hlen); inl = (CK_ULONG)hlen; }
	else { memcpy(in, sha256_info, sizeof sha256_info); memcpy(in + sizeof sha256_info, hash, (size_t)hlen); inl = sizeof sha256_info + (CK_ULONG)hlen; }
	CK_RV r = f->C_SignInit(k->s, &mech, k->key);
	if (r == CKR_OK && k->always_auth) r = f->C_Login(k->s, CKU_CONTEXT_SPECIFIC, (unsigned char *)k->pin, (CK_ULONG)strlen(k->pin));
	CK_ULONG sl = 0;
	if (r == CKR_OK) r = f->C_Sign(k->s, in, inl, NULL, &sl);
	unsigned char *sig = r == CKR_OK && sl > 0 && sl < 4096 ? malloc(sl) : NULL;
	if (sig) r = f->C_Sign(k->s, in, inl, sig, &sl);
	if (!sig || r != CKR_OK) { free(sig); snprintf(err, en, "card-error 0x%lx", r); return NULL; }
	if (k->ktype == CKK_EC) {
		/* r||s → DER */
		ECDSA_SIG *es = ECDSA_SIG_new();
		BIGNUM *br = BN_bin2bn(sig, (int)(sl / 2), NULL), *bs = BN_bin2bn(sig + sl / 2, (int)(sl / 2), NULL);
		free(sig);
		int owned = es && br && bs && ECDSA_SIG_set0(es, br, bs);   /* 成功的話 r、s 歸 es 管 */
		if (!owned) { BN_free(br); BN_free(bs); }
		unsigned char *der = NULL;
		int dn = owned ? i2d_ECDSA_SIG(es, &der) : -1;
		ECDSA_SIG_free(es);
		if (dn <= 0) { snprintf(err, en, "card-error ec"); return NULL; }
		unsigned char *o = malloc((size_t)dn);
		if (o) memcpy(o, der, (size_t)dn);
		OPENSSL_free(der);
		*outn = dn;
		return o;
	}
	*outn = (int)sl;
	return sig;
}

void pdf_card_close(PdfCard *k)
{
	if (!k) return;
	if (k->m.f) {
		if (k->logged_in) k->m.f->C_Logout(k->s);
		if (k->s) k->m.f->C_CloseSession(k->s);
	}
	mod_close(&k->m);
	X509_free(k->cert);
	OPENSSL_cleanse(k->pin, sizeof k->pin);
	free(k);
}
