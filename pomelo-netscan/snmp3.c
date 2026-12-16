/* SPDX-License-Identifier: GPL-3.0-or-later */
/* snmp3.c — SNMPv3 USM（RFC 3411–3414、3826、7860）唯讀用戶端
 *
 * 支援：noAuthNoPriv、authNoPriv、authPriv。
 *   認證：HMAC-MD5-96（相容用，標示不安全）、HMAC-SHA-1-96、SHA-224／256／384／512（RFC 7860）。
 *   加密：AES-128／192／256-CFB（RFC 3826；192／256 用 Cisco 式金鑰取法：本地化金鑰足夠長才可用）。DES 不實作。
 * 流程：引擎探索（可回報的空 GET，取 engineID／boots／time）→ 金鑰本地化 → 帶認證請求；
 *       Report 處理：notInTimeWindows 自動重新同步一次，其餘（未知使用者、摘要錯、解密錯、等級不符）回白話原因。
 * 邊界：帳密只來自呼叫者（檔案或環境變數）；不猜帳密；只送 GET／GETNEXT／GETBULK；不記錄密碼。 */
#include "ns.h"
#include <poll.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

static __thread char st[160];
const char *snmp3_status(void) { return st; }
static int fail(const char *m) { ns_cpy(st, sizeof st, m); return -2; }

static const int auth_alg[7] = { NSH_NONE, NSH_MD5, NSH_SHA1, NSH_SHA224, NSH_SHA256, NSH_SHA384, NSH_SHA512 };
static const int auth_mac[7] = { 0, 12, 12, 16, 24, 32, 48 };

typedef struct { char ip[46]; uint32_t cfg; uint8_t eid[32]; int elen; uint32_t boots, etime; long tsync_ms; uint8_t kauth[64], kpriv[64]; int used; } Ctx;
static Ctx cache[16];
static pthread_mutex_t cmu = PTHREAD_MUTEX_INITIALIZER;

static uint32_t cfg_id(const NsSnmpCfg *c)
{
	char b[400];
	uint8_t h[20];
	int n = snprintf(b, sizeof b, "%s|%d|%s|%d|%s", c->user, c->auth, c->authpass, c->priv, c->privpass);
	ns_hash(NSH_SHA1, (uint8_t *)b, (size_t)n, h);
	memset(b, 0, sizeof b);
	return (uint32_t)h[0] << 24 | (uint32_t)h[1] << 16 | (uint32_t)h[2] << 8 | h[3];
}
static int cache_load(const char *ip, uint32_t id, Ctx *out)
{
	int r = 0;
	pthread_mutex_lock(&cmu);
	for (int i = 0; i < 16; i++) if (cache[i].used && cache[i].cfg == id && !strcmp(cache[i].ip, ip)) { *out = cache[i]; r = 1; break; }
	pthread_mutex_unlock(&cmu);
	return r;
}
static void cache_store(const Ctx *x)
{
	static int rr;
	pthread_mutex_lock(&cmu);
	int slot = -1;
	for (int i = 0; i < 16; i++) if (cache[i].used && cache[i].cfg == x->cfg && !strcmp(cache[i].ip, x->ip)) slot = i;
	if (slot < 0) slot = rr++ % 16;
	cache[slot] = *x; cache[slot].used = 1;
	pthread_mutex_unlock(&cmu);
}

static int udp_open(const char *ip, int port)
{
	if (!ns_ip_allowed_str(ip)) return -1;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)(port > 0 ? port : 161)) };
	if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) return -1;
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0) return -1;
	if (connect(s, (struct sockaddr *)&a, sizeof a)) { close(s); return -1; }
	return s;
}

/* ScopedPDU 明文：SEQ { contextEngineID, contextName, PDU }。pdu: 0 GET、1 GETNEXT、5 GETBULK；nv 為 0 時是空 GET（探索） */
static void build_scoped(NsBuf *o, int pdu, long reqid, const uint32_t (*oids)[SNMP_MAXOID], const int *ns, int nv, int maxrep)
{
	NsBuf vbs, body, sc;
	nb_init(&vbs); nb_init(&body); nb_init(&sc);
	for (int i = 0; i < nv; i++) {
		NsBuf vb;
		nb_init(&vb);
		ber_oid_enc(&vb, oids[i], ns[i]);
		ber_null(&vb);
		ber_tlv(&vbs, 0x30, vb.p, vb.len);
		nb_free(&vb);
	}
	ber_int(&body, reqid); ber_int(&body, 0); ber_int(&body, pdu == 5 ? maxrep : 0);
	ber_tlv(&body, 0x30, vbs.p, vbs.len);
	ber_str(&sc, "", 0); ber_str(&sc, "", 0);
	ber_tlv(&sc, pdu == 1 ? 0xA1 : pdu == 5 ? 0xA5 : 0xA0, body.p, body.len);   /* 只有三種：絕不產生 SET */
	ber_tlv(o, 0x30, sc.p, sc.len);
	nb_free(&vbs); nb_free(&body); nb_free(&sc);
}

/* 組整則訊息。scoped：已是「SEQ」明文或已是加密後的 OCTET STRING 內容；enc 為 1 時以 OCTET STRING 包裝。回傳 auth 欄位在 out 內的位移 */
static size_t build_msg(NsBuf *out, int msgid, int flags, const uint8_t *eid, int elen, uint32_t boots, uint32_t etime, const char *user,
                        int maclen, const uint8_t *priv, int plen, const uint8_t *scoped, size_t sl, int enc)
{
	NsBuf glob, a, mac, b, sp, spo, body, msg, t;
	nb_init(&glob); nb_init(&a); nb_init(&mac); nb_init(&b); nb_init(&sp); nb_init(&spo); nb_init(&body); nb_init(&msg); nb_init(&t);
	uint8_t fl = (uint8_t)flags, zero[64] = { 0 };
	ber_int(&glob, msgid); ber_int(&glob, 65507); ber_str(&glob, (const char *)&fl, 1); ber_int(&glob, 3);
	ber_str(&a, (const char *)eid, (size_t)elen); ber_int(&a, boots); ber_int(&a, etime); ber_str(&a, user, strlen(user));
	ber_str(&mac, (const char *)zero, (size_t)maclen);
	ber_str(&b, (const char *)priv, (size_t)plen);
	nb_put(&sp, a.p, a.len); nb_put(&sp, mac.p, mac.len); nb_put(&sp, b.p, b.len);
	ber_tlv(&t, 0x30, sp.p, sp.len);                              /* SEQ 外殼 */
	size_t seqhdr = t.len - sp.len;
	ber_tlv(&spo, 4, t.p, t.len);                                 /* 包成 OCTET STRING */
	size_t spohdr = spo.len - t.len;
	ber_int(&body, 3);
	ber_tlv(&body, 0x30, glob.p, glob.len);
	size_t pre = body.len;
	nb_put(&body, spo.p, spo.len);
	if (enc) ber_tlv(&body, 4, scoped, sl); else nb_put(&body, scoped, sl);
	ber_tlv(&msg, 0x30, body.p, body.len);
	size_t mhdr = msg.len - body.len;
	size_t off = mhdr + pre + spohdr + seqhdr + a.len + (mac.len - (size_t)maclen);
	nb_put(out, msg.p, msg.len);
	nb_free(&glob); nb_free(&a); nb_free(&mac); nb_free(&b); nb_free(&sp); nb_free(&spo); nb_free(&body); nb_free(&msg); nb_free(&t);
	return off;
}

typedef struct {
	int msgid, flags;
	uint8_t eid[32]; int elen; uint32_t boots, etime;
	size_t auth_off; int alen; uint8_t priv[16]; int plen;
	const uint8_t *scoped; size_t sl; int enc;
} Parsed;

static int parse_msg(const uint8_t *buf, size_t len, Parsed *P)
{
	int tag;
	const uint8_t *v;
	size_t vl;
	memset(P, 0, sizeof *P);
	int n = ber_next(buf, len, &tag, &v, &vl);
	if (n < 0 || tag != 0x30) return -1;
	const uint8_t *p = v; size_t l = vl;
	n = ber_next(p, l, &tag, &v, &vl);                           /* version */
	if (n < 0 || tag != 2 || ber_int_dec(v, vl) != 3) return -1;
	p += n; l -= (size_t)n;
	n = ber_next(p, l, &tag, &v, &vl);                           /* msgGlobalData */
	if (n < 0 || tag != 0x30) return -1;
	{
		const uint8_t *q = v; size_t ql = vl; const uint8_t *w; size_t wl;
		int m = ber_next(q, ql, &tag, &w, &wl); if (m < 0 || tag != 2) return -1; P->msgid = (int)ber_int_dec(w, wl); q += m; ql -= (size_t)m;
		m = ber_next(q, ql, &tag, &w, &wl); if (m < 0 || tag != 2) return -1; q += m; ql -= (size_t)m;
		m = ber_next(q, ql, &tag, &w, &wl); if (m < 0 || tag != 4 || wl != 1) return -1; P->flags = w[0]; q += m; ql -= (size_t)m;
		m = ber_next(q, ql, &tag, &w, &wl); if (m < 0 || tag != 2 || ber_int_dec(w, wl) != 3) return -1;
	}
	p += n; l -= (size_t)n;
	n = ber_next(p, l, &tag, &v, &vl);                           /* msgSecurityParameters（OCTET STRING 內含 SEQ） */
	if (n < 0 || tag != 4) return -1;
	{
		int m = ber_next(v, vl, &tag, &v, &vl);
		if (m < 0 || tag != 0x30) return -1;
		const uint8_t *q = v; size_t ql = vl; const uint8_t *w; size_t wl;
		m = ber_next(q, ql, &tag, &w, &wl); if (m < 0 || tag != 4 || wl > sizeof P->eid) return -1; memcpy(P->eid, w, wl); P->elen = (int)wl; q += m; ql -= (size_t)m;
		m = ber_next(q, ql, &tag, &w, &wl); if (m < 0 || tag != 2) return -1; P->boots = (uint32_t)ber_int_dec(w, wl); q += m; ql -= (size_t)m;
		m = ber_next(q, ql, &tag, &w, &wl); if (m < 0 || tag != 2) return -1; P->etime = (uint32_t)ber_int_dec(w, wl); q += m; ql -= (size_t)m;
		m = ber_next(q, ql, &tag, &w, &wl); if (m < 0 || tag != 4) return -1; q += m; ql -= (size_t)m;
		m = ber_next(q, ql, &tag, &w, &wl); if (m < 0 || tag != 4) return -1; P->auth_off = (size_t)(w - buf); P->alen = (int)wl; q += m; ql -= (size_t)m;
		m = ber_next(q, ql, &tag, &w, &wl); if (m < 0 || tag != 4 || wl > sizeof P->priv) return -1; memcpy(P->priv, w, wl); P->plen = (int)wl;
	}
	p += n; l -= (size_t)n;
	n = ber_next(p, l, &tag, &v, &vl);
	if (n < 0) return -1;
	if (tag == 4) { P->enc = 1; P->scoped = v; P->sl = vl; }
	else if (tag == 0x30) { P->scoped = p; P->sl = (size_t)n; }
	else return -1;
	return 0;
}

/* scoped 明文（SEQ）→ PDU */
static int decode_scoped(const uint8_t *p, size_t len, NsSnmpMsg *m)
{
	int tag;
	const uint8_t *v;
	size_t vl;
	int n = ber_next(p, len, &tag, &v, &vl);
	if (n < 0 || tag != 0x30) return -1;
	p = v; len = vl;
	for (int i = 0; i < 2; i++) { n = ber_next(p, len, &tag, &v, &vl); if (n < 0 || tag != 4) return -1; p += n; len -= (size_t)n; }
	n = ber_next(p, len, &tag, &v, &vl);
	if (n < 0 || (tag & 0xe0) != 0xa0) return -1;
	memset(m, 0, sizeof *m);
	m->ver = 3;
	return snmp_pdu_body(v, vl, tag, m);
}

static uint32_t salt_ctr;
static void make_iv(uint8_t *iv, uint32_t boots, uint32_t etime, const uint8_t *salt)
{
	iv[0] = (uint8_t)(boots >> 24); iv[1] = (uint8_t)(boots >> 16); iv[2] = (uint8_t)(boots >> 8); iv[3] = (uint8_t)boots;
	iv[4] = (uint8_t)(etime >> 24); iv[5] = (uint8_t)(etime >> 16); iv[6] = (uint8_t)(etime >> 8); iv[7] = (uint8_t)etime;
	memcpy(iv + 8, salt, 8);
}

static const char *usm_report_text(const NsSnmpMsg *m)
{
	if (m->nvb < 1 || m->vb[0].n < 10) return "agent 回了無法辨識的報告";
	switch (m->vb[0].oid[9]) {
	case 1: return _("agent 不支援這個安全等級（請檢查驗證與加密設定）");
	case 2: return "notInTimeWindows";
	case 3: return _("agent 不認得這個使用者名稱");
	case 4: return _("agent 的引擎編號不符");
	case 5: return _("驗證失敗：密碼或驗證演算法不符");
	case 6: return _("解密失敗：加密密碼或演算法不符");
	default: return _("agent 回了未知的報告");
	}
}

static int do_exchange(int s, const NsSnmpCfg *c, int tries, const uint8_t *req, size_t rl, int msgid, Parsed *P, uint8_t *buf, size_t cap, size_t *got)
{
	(void)msgid;
	for (int t = 0; t < tries; t++) {
		if (send(s, req, rl, 0) != (ssize_t)rl) return -1;
		long end = ns_ms() + (c->timeout_ms > 0 ? c->timeout_ms : 1500);
		for (;;) {
			long left = end - ns_ms();
			if (left <= 0) break;
			struct pollfd pf = { s, POLLIN, 0 };
			if (poll(&pf, 1, (int)left) <= 0) break;
			ssize_t r = recv(s, buf, cap, 0);
			if (r <= 0) break;
			if (parse_msg(buf, (size_t)r, P) == 0 && P->msgid == msgid) { *got = (size_t)r; return 0; }
		}
	}
	return -1;
}

int snmp3_request(const char *ip, const NsSnmpCfg *c, int pdu, const uint32_t (*oids)[SNMP_MAXOID], const int *ns, int nv, int maxrep, NsSnmpMsg *resp)
{
	st[0] = 0;
	if (!c->user[0]) return fail(_("SNMPv3 需要使用者名稱"));
	if (c->auth < 0 || c->auth > 6 || c->priv < 0 || c->priv > 3) return fail(_("SNMPv3 設定值不合法"));
	if (c->priv && !c->auth) return fail(_("SNMPv3 不允許只加密不驗證"));
	if (c->auth && !c->authpass[0]) return fail(_("SNMPv3 缺少驗證密碼"));
	if (c->priv && !c->privpass[0]) return fail(_("SNMPv3 缺少加密密碼"));
	if ((c->auth && strlen(c->authpass) < 8) || (c->priv && strlen(c->privpass) < 8)) return fail(_("SNMPv3 密碼至少 8 個字元（RFC 3414）"));
	int alg = auth_alg[c->auth], maclen = auth_mac[c->auth];
	int keybits = c->priv == 1 ? 128 : c->priv == 2 ? 192 : 256;
	if (c->priv && ns_hash_len(alg) < keybits / 8) return fail(_("這個驗證演算法產生的金鑰不夠長，無法搭配此 AES 長度（請改用 SHA 系列或 AES-128）"));
	int s = udp_open(ip, c->port);
	if (s < 0) return -1;
	uint32_t id = cfg_id(c);
	Ctx x;
	int rc = -1, resynced = 0, tries = 1 + (c->retries > 0 ? c->retries : 0);
	uint8_t buf[2048];
	Parsed P;
	size_t got;
	long reqid = (long)(ns_ms() & 0x3fffffff) + 1000;
	int msgid = (int)((ns_ms() * 7) & 0x3fffffff) + 1;
	if (!cache_load(ip, id, &x)) {
		/* 引擎探索 */
		NsBuf sc, m;
		nb_init(&sc); nb_init(&m);
		build_scoped(&sc, 0, reqid, NULL, NULL, 0, 0);
		build_msg(&m, msgid, 0x04, (const uint8_t *)"", 0, 0, 0, "", 0, (const uint8_t *)"", 0, sc.p, sc.len, 0);
		int r = do_exchange(s, c, tries, m.p, m.len, msgid, &P, buf, sizeof buf, &got);
		nb_free(&sc); nb_free(&m);
		if (r) { close(s); return -1; }
		if (P.elen == 0) { close(s); return fail(_("agent 沒有回報引擎編號")); }
		memset(&x, 0, sizeof x);
		ns_cpy(x.ip, sizeof x.ip, ip);
		x.cfg = id; x.used = 1;
		memcpy(x.eid, P.eid, (size_t)P.elen); x.elen = P.elen;
		x.boots = P.boots; x.etime = P.etime; x.tsync_ms = ns_ms();
		if (alg) {
			uint8_t ku[64];
			usm_passkey(alg, c->authpass, ku);
			usm_localize(alg, ku, x.eid, (size_t)x.elen, x.kauth);
			if (c->priv) {
				usm_passkey(alg, c->privpass, ku);
				usm_localize(alg, ku, x.eid, (size_t)x.elen, x.kpriv);
			}
			memset(ku, 0, sizeof ku);
		}
	}
	for (int attempt = 0; attempt < 3; attempt++) {
		msgid++; reqid++;
		uint32_t et = x.etime + (uint32_t)((ns_ms() - x.tsync_ms) / 1000);
		NsBuf sc, enc, m;
		nb_init(&sc); nb_init(&enc); nb_init(&m);
		build_scoped(&sc, pdu, reqid, oids, ns, nv, maxrep);
		uint8_t salt[8], iv[16];
		const uint8_t *body = sc.p; size_t bl = sc.len;
		int flags = 0x04 | (alg ? 1 : 0) | (c->priv ? 2 : 0);
		if (c->priv) {
			uint32_t sv = __atomic_add_fetch(&salt_ctr, 1, __ATOMIC_RELAXED) ^ (uint32_t)ns_ms();
			memset(salt, 0, 4);
			salt[4] = (uint8_t)(sv >> 24); salt[5] = (uint8_t)(sv >> 16); salt[6] = (uint8_t)(sv >> 8); salt[7] = (uint8_t)sv;
			make_iv(iv, x.boots, et, salt);
			enc.p = malloc(sc.len + 1); enc.len = sc.len; enc.cap = sc.len + 1;
			ns_aes_cfb(x.kpriv, keybits, iv, sc.p, enc.p, sc.len, 0);
			body = enc.p; bl = enc.len;
		}
		size_t off = build_msg(&m, msgid, flags, x.eid, x.elen, x.boots, et, c->user, maclen, c->priv ? salt : (const uint8_t *)"", c->priv ? 8 : 0, body, bl, c->priv);
		if (alg) {
			uint8_t mac[64];
			ns_hmac(alg, x.kauth, (size_t)ns_hash_len(alg), m.p, m.len, mac);
			memcpy(m.p + off, mac, (size_t)maclen);
		}
		int r = do_exchange(s, c, tries, m.p, m.len, msgid, &P, buf, sizeof buf, &got);
		nb_free(&sc); nb_free(&m);
		free(enc.p);
		if (r) { rc = -1; break; }
		NsSnmpMsg rm;
		if (P.flags & 1) {                                        /* 回應帶認證：驗證 */
			if (!alg || P.alen != maclen) { rc = fail(_("回應的驗證欄位不符")); break; }
			uint8_t tmp[2048], mac[64];
			memcpy(tmp, buf, got);
			memset(tmp + P.auth_off, 0, (size_t)maclen);
			ns_hmac(alg, x.kauth, (size_t)ns_hash_len(alg), tmp, got, mac);
			if (memcmp(mac, buf + P.auth_off, (size_t)maclen)) { rc = fail(_("回應的驗證碼不符（可能被竄改或密碼錯誤）")); break; }
		}
		uint8_t plain[2048];
		const uint8_t *sp = P.scoped; size_t spl = P.sl;
		if (P.enc) {
			if (!(P.flags & 2) || !c->priv || P.plen != 8 || spl > sizeof plain) { rc = fail(_("回應的加密欄位不符")); break; }
			make_iv(iv, P.boots, P.etime, P.priv);
			ns_aes_cfb(x.kpriv, keybits, iv, sp, plain, spl, 1);
			sp = plain;
		}
		if (decode_scoped(sp, spl, &rm)) { rc = fail(P.enc ? _("解密後內容無法解析：加密密碼或演算法不符") : _("回應格式錯誤")); break; }
		if (rm.pdu == 8) {                                       /* Report */
			const char *why = usm_report_text(&rm);
			if (rm.nvb > 0 && rm.vb[0].n >= 10 && rm.vb[0].oid[9] == 2 && !resynced) {
				resynced = 1;                                    /* notInTimeWindows：用 agent 給的 boots／time 重新同步再試一次 */
				x.boots = P.boots; x.etime = P.etime; x.tsync_ms = ns_ms();
				continue;
			}
			if (rm.nvb > 0 && rm.vb[0].n >= 10 && rm.vb[0].oid[9] == 4) {
				pthread_mutex_lock(&cmu);                        /* 引擎編號變了：忘掉快取，下次重新探索 */
				for (int i = 0; i < 16; i++) if (cache[i].used && cache[i].cfg == id && !strcmp(cache[i].ip, ip)) cache[i].used = 0;
				pthread_mutex_unlock(&cmu);
			}
			rc = fail(why);
			break;
		}
		if (rm.pdu != 2 || rm.reqid != reqid) { rc = fail(_("回應與請求不符")); break; }
		*resp = rm;
		rc = rm.err_status ? -2 : 0;
		x.boots = P.boots ? P.boots : x.boots;
		if (P.flags & 1) { x.etime = P.etime; x.tsync_ms = ns_ms(); }
		break;
	}
	if (rc == 0 || rc == -2) cache_store(&x);
	close(s);
	memset(&x, 0, sizeof x);
	return rc;
}

/* ---- 設定檔與名稱 ---- */
int snmp3_auth_parse(const char *s)
{
	static const char *n[] = { "none", "md5", "sha", "sha224", "sha256", "sha384", "sha512" };
	if (!s || !*s) return 0;
	for (int i = 0; i < 7; i++) if (!strcasecmp(s, n[i])) return i;
	if (!strcasecmp(s, "sha1")) return 2;
	return -1;
}
int snmp3_priv_parse(const char *s)
{
	if (!s || !*s || !strcasecmp(s, "none")) return 0;
	if (!strcasecmp(s, "aes") || !strcasecmp(s, "aes128")) return 1;
	if (!strcasecmp(s, "aes192")) return 2;
	if (!strcasecmp(s, "aes256")) return 3;
	return -1;                                                   /* DES 刻意不支援 */
}
int snmp3_insecure(const NsSnmpCfg *c) { return c->ver == 3 && c->auth == 1; }

/* 讀 key=value 檔：user、auth、authpass、priv、privpass。回傳 0 成功，-1 讀不到，-2 值不合法 */
int snmp3_load_file(const char *path, NsSnmpCfg *c)
{
	char *t = ns_read_file(path, NULL);
	if (!t) return -1;
	int rc = 0;
	for (char *ln = strtok(t, "\n"); ln; ln = strtok(NULL, "\n")) {
		ns_trim(ln);
		if (!*ln || *ln == '#') continue;
		char *eq = strchr(ln, '=');
		if (!eq) continue;
		*eq = 0;
		char *k = ln, *v = eq + 1;
		ns_trim(k); ns_trim(v);
		if (!strcmp(k, "user")) ns_cpy(c->user, sizeof c->user, v);
		else if (!strcmp(k, "authpass")) ns_cpy(c->authpass, sizeof c->authpass, v);
		else if (!strcmp(k, "privpass")) ns_cpy(c->privpass, sizeof c->privpass, v);
		else if (!strcmp(k, "auth")) { int a = snmp3_auth_parse(v); if (a < 0) rc = -2; else c->auth = a; }
		else if (!strcmp(k, "priv")) { int p = snmp3_priv_parse(v); if (p < 0) rc = -2; else c->priv = p; }
	}
	memset(t, 0, strlen(t));
	free(t);
	c->ver = 3;
	return rc;
}
