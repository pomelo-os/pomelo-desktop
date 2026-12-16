/* SPDX-License-Identifier: GPL-3.0-or-later */
/* snmp.c — SNMPv1／v2c 唯讀用戶端（GET、GETNEXT、GETBULK），自己實作
 *
 * 邊界：只在使用者自己輸入團體字串時才會被呼叫；絕不嘗試 public／private 等預設字串；絕不送 SET。
 * SNMPv3 見 snmp3.c（c->ver == 3 時由 snmp_req 轉過去）。
 */
#include "ns.h"
#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

int snmp_encode(const NsSnmpMsg *m, const uint32_t (*oids)[SNMP_MAXOID], const int *ns, int nv, int maxrep, uint8_t *out, size_t cap)
{
	NsBuf vbs, pdu, msg, all;
	nb_init(&vbs); nb_init(&pdu); nb_init(&msg); nb_init(&all);
	for (int i = 0; i < nv; i++) {
		NsBuf vb;
		nb_init(&vb);
		ber_oid_enc(&vb, oids[i], ns[i]);
		ber_null(&vb);
		ber_tlv(&vbs, 0x30, vb.p, vb.len);
		nb_free(&vb);
	}
	ber_int(&pdu, m->reqid);
	ber_int(&pdu, m->pdu == 5 ? 0 : 0);                      /* error-status／non-repeaters */
	ber_int(&pdu, m->pdu == 5 ? maxrep : 0);                 /* error-index／max-repetitions */
	ber_tlv(&pdu, 0x30, vbs.p, vbs.len);
	ber_int(&msg, m->ver);
	ber_str(&msg, m->community, strlen(m->community));
	/* 只允許 GET(0)、GETNEXT(1)、GETBULK(5)：絕不產生 SET */
	int pt = m->pdu == 1 ? 0xA1 : m->pdu == 5 ? 0xA5 : 0xA0;
	ber_tlv(&msg, pt, pdu.p, pdu.len);
	ber_tlv(&all, 0x30, msg.p, msg.len);
	int r = -1;
	if (!all.err && all.len <= cap) { memcpy(out, all.p, all.len); r = (int)all.len; }
	nb_free(&vbs); nb_free(&pdu); nb_free(&msg); nb_free(&all);
	return r;
}

int snmp_decode(const uint8_t *p, size_t len, NsSnmpMsg *m)
{
	int tag;
	const uint8_t *v;
	size_t vl;
	memset(m, 0, sizeof *m);
	int n = ber_next(p, len, &tag, &v, &vl);
	if (n < 0 || tag != 0x30) return -1;
	p = v; len = vl;
	n = ber_next(p, len, &tag, &v, &vl);
	if (n < 0 || tag != 2) return -1;
	m->ver = (int)ber_int_dec(v, vl);
	p += n; len -= (size_t)n;
	n = ber_next(p, len, &tag, &v, &vl);
	if (n < 0 || tag != 4) return -1;
	snprintf(m->community, sizeof m->community, "%.*s", (int)(vl < sizeof m->community - 1 ? vl : sizeof m->community - 1), (const char *)v);
	p += n; len -= (size_t)n;
	n = ber_next(p, len, &tag, &v, &vl);
	if (n < 0 || (tag & 0xe0) != 0xa0) return -1;
	return snmp_pdu_body(v, vl, tag, m);
}

/* PDU 的內容（v1／v2c 與 v3 共用）：request-id、error-status、error-index 與 varbind 清單 */
int snmp_pdu_body(const uint8_t *p, size_t len, int tag, NsSnmpMsg *m)
{
	const uint8_t *v;
	size_t vl;
	int n;
	m->pdu = tag - 0xA0;
	int f[3];
	for (int i = 0; i < 3; i++) {
		n = ber_next(p, len, &tag, &v, &vl);
		if (n < 0 || tag != 2) return -1;
		f[i] = (int)ber_int_dec(v, vl);
		p += n; len -= (size_t)n;
	}
	m->reqid = f[0]; m->err_status = f[1]; m->err_idx = f[2];
	n = ber_next(p, len, &tag, &v, &vl);
	if (n < 0 || tag != 0x30) return -1;
	p = v; len = vl;
	while (len > 0 && m->nvb < 24) {
		const uint8_t *e;
		size_t el;
		n = ber_next(p, len, &tag, &e, &el);
		if (n < 0 || tag != 0x30) return -1;
		p += n; len -= (size_t)n;
		NsVarbind *vb = &m->vb[m->nvb];
		memset(vb, 0, sizeof *vb);
		int n2 = ber_next(e, el, &tag, &v, &vl);
		if (n2 < 0 || tag != 6) return -1;
		vb->n = ber_oid_dec(v, vl, vb->oid, SNMP_MAXOID);
		if (vb->n < 0) return -1;
		e += n2; el -= (size_t)n2;
		n2 = ber_next(e, el, &tag, &v, &vl);
		if (n2 < 0) return -1;
		vb->tag = tag;
		if (tag == 2 || tag == 0x41 || tag == 0x42 || tag == 0x43 || tag == 0x46) {
			if (tag == 2) vb->ival = ber_int_dec(v, vl);
			else { unsigned long long u = 0; for (size_t i = 0; i < vl && i < 8; i++) u = (u << 8) | v[i]; vb->ival = (long long)u; }
		} else if (tag == 6) {
			uint32_t o[SNMP_MAXOID];
			int k = ber_oid_dec(v, vl, o, SNMP_MAXOID);
			if (k > 0) { vb->slen = k * 4 > (int)sizeof vb->sv ? 0 : k * 4; memcpy(vb->sv, o, (size_t)vb->slen); }
		} else {
			vb->slen = (int)(vl < sizeof vb->sv ? vl : sizeof vb->sv);
			memcpy(vb->sv, v, (size_t)vb->slen);
		}
		m->nvb++;
	}
	return 0;
}

const char *snmp_vb_text(const NsVarbind *v, char *out, size_t n)
{
	out[0] = 0;
	switch (v->tag) {
	case 2: case 0x41: case 0x42: case 0x46: snprintf(out, n, "%lld", v->ival); break;
	case 0x43: snprintf(out, n, "%lldd %lldh", v->ival / 8640000, (v->ival / 360000) % 24); break;
	case 0x40: if (v->slen == 4) snprintf(out, n, "%u.%u.%u.%u", v->sv[0], v->sv[1], v->sv[2], v->sv[3]); break;
	case 6: oid_str((const uint32_t *)v->sv, v->slen / 4, out, n); break;
	case 4: case 0x44: {
		int pr = 1;
		for (int i = 0; i < v->slen; i++) if (!(isprint(v->sv[i]) || v->sv[i] >= 0x80 || v->sv[i] == '\n' || v->sv[i] == '\r' || v->sv[i] == '\t')) pr = 0;
		if (pr) { snprintf(out, n, "%.*s", v->slen < (int)n - 1 ? v->slen : (int)n - 1, (const char *)v->sv); ns_clean(out); }
		else { size_t k = 0; for (int i = 0; i < v->slen && k + 3 < n; i++) k += (size_t)snprintf(out + k, n - k, "%s%02x", i ? ":" : "", v->sv[i]); }
		break; }
	default: break;
	}
	return out;
}

static int udp_sock(const char *ip, int port)
{
	if (!ns_ip_allowed_str(ip)) return -1;           /* 安全邊界：只對私有位址 */
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)(port > 0 ? port : 161)) };
	if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) return -1;
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0) return -1;
	if (connect(s, (struct sockaddr *)&a, sizeof a)) { close(s); return -1; }
	return s;
}

/* 一次請求：回傳 0 成功（m 為回應）、-1 沒回應、-2 community 錯或 agent 回錯 */
static long reqid_ctr = 0x2a31;
static int snmp_req(const char *ip, const NsSnmpCfg *c, int pdu, const uint32_t (*oids)[SNMP_MAXOID], const int *ns, int nv, int maxrep, NsSnmpMsg *resp)
{
	if (c->ver == 3) return snmp3_request(ip, c, pdu, oids, ns, nv, maxrep, resp);
	int s = udp_sock(ip, c->port);
	if (s < 0) return -1;
	NsSnmpMsg q = { .ver = c->ver == 0 ? 0 : 1, .pdu = pdu };
	ns_cpy(q.community, sizeof q.community, c->community);
	if (q.ver == 0 && pdu == 5) q.pdu = 1;
	uint8_t buf[1500];
	int rc = -1;
	int tries = 1 + (c->retries > 0 ? c->retries : 0);
	for (int t = 0; t < tries && rc == -1; t++) {
		q.reqid = __atomic_add_fetch(&reqid_ctr, 7, __ATOMIC_RELAXED) & 0x7fffffff;
		int n = snmp_encode(&q, oids, ns, nv, maxrep, buf, sizeof buf);
		if (n < 0 || send(s, buf, (size_t)n, 0) != n) break;
		long end = ns_ms() + (c->timeout_ms > 0 ? c->timeout_ms : 1500);
		for (;;) {
			long left = end - ns_ms();
			if (left <= 0) break;
			struct pollfd pf = { s, POLLIN, 0 };
			if (poll(&pf, 1, (int)left) <= 0) break;
			ssize_t r = recv(s, buf, sizeof buf, 0);
			if (r <= 0) break;
			NsSnmpMsg m;
			if (snmp_decode(buf, (size_t)r, &m) || m.pdu != 2 || m.reqid != q.reqid) continue;
			*resp = m;
			rc = m.err_status ? -2 : 0;
			break;
		}
	}
	close(s);
	return rc;
}

int snmp_get(const char *ip, const NsSnmpCfg *c, const uint32_t *oid, int n, NsVarbind *out)
{
	uint32_t o[1][SNMP_MAXOID];
	memcpy(o[0], oid, (size_t)n * 4);
	NsSnmpMsg r;
	int rc = snmp_req(ip, c, 0, (const uint32_t (*)[SNMP_MAXOID])o, &n, 1, 0, &r);
	if (rc == 0 && r.nvb > 0) { *out = r.vb[0]; if (out->tag >= 0x80) rc = -2; }
	return rc;
}
int snmp_next(const char *ip, const NsSnmpCfg *c, const uint32_t *oid, int n, NsVarbind *out)
{
	uint32_t o[1][SNMP_MAXOID];
	memcpy(o[0], oid, (size_t)n * 4);
	NsSnmpMsg r;
	int rc = snmp_req(ip, c, 1, (const uint32_t (*)[SNMP_MAXOID])o, &n, 1, 0, &r);
	if (rc == 0 && r.nvb > 0) { *out = r.vb[0]; if (out->tag == 0x82) rc = -2; }
	return rc;
}

int snmp_walk(const char *ip, const NsSnmpCfg *c, const char *root, int maxrows, SnmpWalkCb cb, void *user)
{
	uint32_t ro[SNMP_MAXOID], cur[SNMP_MAXOID];
	int rn = oid_parse(root, ro, SNMP_MAXOID), cn = rn, rows = 0;
	if (rn < 2) return -1;
	memcpy(cur, ro, (size_t)rn * 4);
	while (rows < maxrows) {
		uint32_t o[1][SNMP_MAXOID];
		memcpy(o[0], cur, (size_t)cn * 4);
		NsSnmpMsg r;
		int rc = snmp_req(ip, c, c->ver ? 5 : 1, (const uint32_t (*)[SNMP_MAXOID])o, &cn, 1, 10, &r);
		if (rc != 0) return rows ? rows : rc;
		int progressed = 0;
		for (int i = 0; i < r.nvb && rows < maxrows; i++) {
			const NsVarbind *vb = &r.vb[i];
			if (vb->tag == 0x82 || vb->tag == 0x80 || vb->tag == 0x81) return rows;
			if (vb->n < rn || memcmp(vb->oid, ro, (size_t)rn * 4)) return rows;      /* 離開子樹 */
			/* 必須往前（防止 agent 回圈） */
			if (vb->n == cn && !memcmp(vb->oid, cur, (size_t)cn * 4)) return rows;
			if (cb(vb, user)) return rows + 1;
			rows++; progressed = 1;
			memcpy(cur, vb->oid, (size_t)vb->n * 4); cn = vb->n;
		}
		if (!progressed) break;
		usleep(4000);
	}
	return rows;
}

/* ---------------------------------------------------------------- 收集 */
static struct { uint32_t ent; const char *name; } ents[] = {
	{ 9, "Cisco" }, { 11, "HP" }, { 2636, "Juniper" }, { 14988, "MikroTik" }, { 41112, "Ubiquiti" }, { 4526, "Netgear" }, { 171, "D-Link" },
	{ 11863, "TP-Link" }, { 890, "ZyXEL" }, { 2011, "Huawei" }, { 25506, "H3C" }, { 6486, "Alcatel-Lucent" }, { 12356, "Fortinet" }, { 674, "Dell" },
	{ 311, "Microsoft" }, { 6574, "Synology" }, { 24681, "QNAP" }, { 1602, "Canon" }, { 1347, "Kyocera" }, { 2435, "Brother" }, { 367, "Ricoh" },
	{ 253, "Xerox" }, { 1248, "Epson" }, { 641, "Lexmark" }, { 3955, "Linksys" }, { 14823, "Aruba" }, { 25053, "Ruckus" }, { 1916, "Extreme" },
	{ 2620, "Check Point" }, { 10002, "Frogfoot" }, { 8072, "net-snmp 代理程式" }, { 2021, "UCD／net-snmp 代理程式" }, { 3076, "Allied Telesis?" }, { 207, "Allied Telesis" },
	{ 4413, "Broadcom" }, { 1991, "Foundry／Brocade" }, { 1588, "Brocade" }, { 6527, "Nokia" }, { 119, "NEC" }, { 8744, "Planet?" }, { 10418, "Planet" },
	{ 21013, "Arista?" }, { 30065, "Arista" }, { 3181, "Draytek?" }, { 7367, "Moxa?" }, { 8691, "Moxa" }, { 42, "Sun" }, { 8, "Xerox" }, { 18, "Wellfleet" },
};

static int strv(const NsVarbind *v, char *o, size_t n) { snmp_vb_text(v, o, n); return o[0] != 0; }
typedef struct { NsDev *d; const char *key; int cnt, max; char first[120]; } Wctx;
static int w_first(const NsVarbind *v, void *u)
{
	Wctx *w = u;
	char t[200];
	snmp_vb_text(v, t, sizeof t);
	if (t[0] && !w->first[0]) { ns_cpy(w->first, sizeof w->first, t); return 1; }
	return 0;
}
static int w_ev(const NsVarbind *v, void *u)
{
	Wctx *w = u;
	char t[200];
	snmp_vb_text(v, t, sizeof t);
	if (t[0] && w->cnt < w->max) { nd_ev(w->d, "SNMP", w->key, "%s", t); w->cnt++; }
	return w->cnt >= w->max;
}
typedef struct { int n; } Cnt;
static int w_count_eth(const NsVarbind *v, void *u) { Cnt *c = u; if (v->ival == 6 || v->ival == 117) c->n++; return 0; }

static char *oidtail(const NsVarbind *v, int skip, char *o, size_t n)
{
	o[0] = 0;
	size_t k = 0;
	for (int i = skip; i < v->n && k + 12 < n; i++) k += (size_t)snprintf(o + k, n - k, "%s%u", k ? "." : "", v->oid[i]);
	return o;
}
/* LLDP-MIB lldpRemTable：欄 index = timeMark.localPort.remIndex，所以本地埠是尾端算起第 2 個 */
static int w_lldp(const NsVarbind *v, void *u)
{
	Wctx *w = u;
	char t[160];
	snmp_vb_text(v, t, sizeof t);
	if (!t[0] || w->cnt >= w->max) return w->cnt >= w->max;
	int lp = v->n >= 2 ? (int)v->oid[v->n - 2] : 0;
	nd_ev(w->d, "SNMP", w->key, "本機埠 %d：%s", lp, t);
	w->cnt++;
	return 0;
}
/* CDP-MIB cdpCacheTable：index = ifIndex.deviceIndex */
static int w_cdp(const NsVarbind *v, void *u)
{
	Wctx *w = u;
	char t[160];
	snmp_vb_text(v, t, sizeof t);
	if (!t[0] || w->cnt >= w->max) return w->cnt >= w->max;
	int ifx = v->n >= 2 ? (int)v->oid[v->n - 2] : 0;
	nd_ev(w->d, "SNMP", w->key, "ifIndex %d：%s", ifx, t);
	w->cnt++;
	return 0;
}

int snmp_collect(NsDev *d, const NsSnmpCfg *c)
{
	static const char *const so[6] = { "1.3.6.1.2.1.1.1.0", "1.3.6.1.2.1.1.2.0", "1.3.6.1.2.1.1.3.0", "1.3.6.1.2.1.1.4.0", "1.3.6.1.2.1.1.5.0", "1.3.6.1.2.1.1.6.0" };
	static const char *const sk[6] = { "sysDescr", "sysObjectID", "sysUpTime", "sysContact", "sysName", "sysLocation" };
	uint32_t oids[6][SNMP_MAXOID];
	int ns[6];
	for (int i = 0; i < 6; i++) ns[i] = oid_parse(so[i], oids[i], SNMP_MAXOID);
	NsSnmpMsg r;
	int rc = snmp_req(d->ip, c, 0, (const uint32_t (*)[SNMP_MAXOID])oids, ns, 6, 0, &r);
	if (rc != 0) {
		/* v2c 失敗時不自動降級到 v1：由使用者選版本 */
		return rc;
	}
	char t[400];
	for (int i = 0; i < r.nvb && i < 6; i++) {
		if (r.vb[i].tag >= 0x80) continue;
		if (!strv(&r.vb[i], t, sizeof t)) continue;
		if (i == 3) { nd_ev(d, "SNMP", sk[i], "%s", t); continue; }
		nd_ev(d, "SNMP", sk[i], "%s", t);
		if (i == 5) ns_cpy(d->loc_self, sizeof d->loc_self, t);
		if (i == 4 && !d->name[0]) ns_cpy(d->name, sizeof d->name, t);
		if (i == 1) {
			uint32_t ent = 0;
			if (sscanf(t, "1.3.6.1.4.1.%u", &ent) == 1)
				for (size_t k = 0; k < LEN_(ents); k++) if (ents[k].ent == ent) { nd_ev(d, "SNMP", "enterprise", "%s（%u）", ents[k].name, ent); break; }
		}
	}
	d->via |= NS_VIA_SNMP;
	NsVarbind v;
	uint32_t o[SNMP_MAXOID];
	int n = oid_parse("1.3.6.1.2.1.2.1.0", o, SNMP_MAXOID);
	if (snmp_get(d->ip, c, o, n, &v) == 0 && v.tag == 2) nd_ev(d, "SNMP", "ifNumber", "%lld", v.ival);
	Cnt cn = { 0 };
	if (snmp_walk(d->ip, c, "1.3.6.1.2.1.2.2.1.3", 512, w_count_eth, &cn) > 0 && cn.n) nd_ev(d, "SNMP", "ethernetPorts", "%d", cn.n);
	/* entPhysical：型號、廠商、韌體、序號（序號只留後四碼） */
	static const struct { const char *oid, *key; } ent[] = { { "1.3.6.1.2.1.47.1.1.1.1.13", "entModel" }, { "1.3.6.1.2.1.47.1.1.1.1.12", "entMfg" },
		{ "1.3.6.1.2.1.47.1.1.1.1.10", "entSoftwareRev" }, { "1.3.6.1.2.1.47.1.1.1.1.11", "entSerial" }, { "1.3.6.1.2.1.47.1.1.1.1.2", "entDescr" } };
	for (size_t i = 0; i < LEN_(ent); i++) {
		Wctx w = { .d = d, .key = ent[i].key };
		snmp_walk(d->ip, c, ent[i].oid, 40, w_first, &w);
		if (w.first[0]) {
			if (i == 3 && strlen(w.first) > 4) { char m[40]; snprintf(m, sizeof m, "****%s", w.first + strlen(w.first) - 4); nd_ev(d, "SNMP", ent[i].key, "%s", m); }
			else nd_ev(d, "SNMP", ent[i].key, "%s", w.first);
		}
	}
	Wctx wh = { .d = d, .key = "hrDeviceDescr", .max = 6 };
	snmp_walk(d->ip, c, "1.3.6.1.2.1.25.3.2.1.3", 24, w_ev, &wh);
	Wctx wp = { .d = d, .key = "prtMarker", .max = 3 };
	snmp_walk(d->ip, c, "1.3.6.1.2.1.43.5.1.1.16", 4, w_ev, &wp);     /* prtGeneralPrinterName */
	/* LLDP／CDP 鄰居 */
	Wctx wl = { .d = d, .key = "lldpRemSysName", .max = 24 };
	snmp_walk(d->ip, c, "1.0.8802.1.1.2.1.4.1.1.9", 48, w_lldp, &wl);
	Wctx wl2 = { .d = d, .key = "lldpRemPortId", .max = 24 };
	snmp_walk(d->ip, c, "1.0.8802.1.1.2.1.4.1.1.7", 48, w_lldp, &wl2);
	Wctx wc = { .d = d, .key = "cdpCacheDeviceId", .max = 24 };
	snmp_walk(d->ip, c, "1.3.6.1.4.1.9.9.23.1.2.1.1.6", 48, w_cdp, &wc);
	Wctx wc2 = { .d = d, .key = "cdpCachePlatform", .max = 24 };
	snmp_walk(d->ip, c, "1.3.6.1.4.1.9.9.23.1.2.1.1.8", 48, w_cdp, &wc2);
	(void)oidtail;
	return 0;
}

/* ---------------------------------------------------------------- 交換器 MAC 位址表（dot1dTpFdb／Q-BRIDGE） */
typedef struct { NsFdb *f; int cap; int q; } FdbCtx;
static int w_fdb(const NsVarbind *v, void *u)
{
	FdbCtx *c = u;
	if (v->n < 6 || v->tag != 2) return 0;
	if (c->f->nfdb >= c->cap) return 1;
	const uint32_t *t = v->oid + v->n - 6;
	uint8_t mac[6];
	for (int i = 0; i < 6; i++) { if (t[i] > 255) return 0; mac[i] = (uint8_t)t[i]; }
	memcpy(c->f->fdb[c->f->nfdb].mac, mac, 6);
	c->f->fdb[c->f->nfdb].port = (int)v->ival;
	c->f->fdb[c->f->nfdb].vlan = c->q && v->n >= 7 ? (int)v->oid[v->n - 7] : 0;
	c->f->nfdb++;
	return 0;
}
typedef struct { int idx[256]; int ifx[256]; int n; } PortMap;
static int w_bport(const NsVarbind *v, void *u) { PortMap *m = u; if (m->n < 256 && v->n >= 1) { m->idx[m->n] = (int)v->oid[v->n - 1]; m->ifx[m->n] = (int)v->ival; m->n++; } return 0; }
typedef struct { int ifx[256]; char name[256][40]; int n; } IfNames;
static int w_ifname(const NsVarbind *v, void *u) { IfNames *m = u; if (m->n < 256 && v->n >= 1) { m->ifx[m->n] = (int)v->oid[v->n - 1]; snmp_vb_text(v, m->name[m->n], 40); m->n++; } return 0; }

int snmp_fdb(NsDev *sw, const NsSnmpCfg *c, NsFdb *out)
{
	memset(out, 0, sizeof *out);
	ns_cpy(out->sw_ip, sizeof out->sw_ip, sw->ip);
	ns_cpy(out->sw_name, sizeof out->sw_name, sw->name[0] ? sw->name : sw->ip);
	int cap = 4096;
	out->fdb = calloc((size_t)cap, sizeof *out->fdb);
	if (!out->fdb) return -1;
	FdbCtx fc = { out, cap, 1 };
	snmp_walk(sw->ip, c, "1.3.6.1.2.1.17.7.1.2.2.1.2", cap, w_fdb, &fc);
	if (out->nfdb == 0) { fc.q = 0; snmp_walk(sw->ip, c, "1.3.6.1.2.1.17.4.3.1.2", cap, w_fdb, &fc); }
	if (out->nfdb == 0) { snmp_fdb_free(out); return -1; }
	PortMap pm = { .n = 0 };
	IfNames in = { .n = 0 };
	snmp_walk(sw->ip, c, "1.3.6.1.2.1.17.1.4.1.2", 256, w_bport, &pm);
	if (snmp_walk(sw->ip, c, "1.3.6.1.2.1.31.1.1.1.1", 256, w_ifname, &in) <= 0) snmp_walk(sw->ip, c, "1.3.6.1.2.1.2.2.1.2", 256, w_ifname, &in);
	int maxp = 0;
	for (int i = 0; i < out->nfdb; i++) if (out->fdb[i].port > maxp) maxp = out->fdb[i].port;
	out->nport = maxp + 1 > 1024 ? 1024 : maxp + 1;
	out->portname = calloc((size_t)out->nport, 40);
	for (int p = 0; p < out->nport && out->portname; p++) {
		snprintf(out->portname[p], 40, "%d", p);
		for (int i = 0; i < pm.n; i++) if (pm.idx[i] == p) for (int k = 0; k < in.n; k++) if (in.ifx[k] == pm.ifx[i]) ns_cpy(out->portname[p], 40, in.name[k]);
	}
	return 0;
}
void snmp_fdb_free(NsFdb *f) { free(f->fdb); free(f->portname); memset(f, 0, sizeof *f); }

/* ---------------------------------------------------------------- AP 無線用戶端清單
 * 只支援「OID 有把握」的廠商：
 *   MikroTik RouterOS：MIKROTIK-MIB 的 mtxrWlRtabTable（1.3.6.1.4.1.14988.1.1.1.2.1；欄 1 位址、2 介面、3 訊號強度）。
 *   其他廠商（UniFi、Cisco WLC、Aruba、Ruckus、TP-Link Omada、Huawei…）：沒有可確認的標準 OID，不支援，不猜。
 *   通用輔助：橋接 MAC 位址表（snmp_fdb）裡出現在「像無線的埠」的 MAC，由 topo_infer 當作該 AP 的用戶端。 */
int ns_is_wifi_port(const char *n)
{
	static const char *const pre[] = { "wlan", "wl", "ath", "rai", "ra", "apcli", "wifi", "wds", "dot11radio", "dot11", "radio", "phy", NULL };
	if (!n) return 0;
	for (int i = 0; pre[i]; i++) {
		size_t l = strlen(pre[i]);
		if (strncasecmp(n, pre[i], l)) continue;
		char c = n[l];
		if (!c || isdigit((unsigned char)c) || c == '-' || c == '.' || c == '_') return 1;
	}
	return 0;
}
int ns_snmp_ap_vendor_supported(const NsDev *d, char *vendor, size_t n)
{
	const char *oid = nd_ev_get(d, "SNMP", "sysObjectID");
	if (oid && !strncmp(oid, "1.3.6.1.4.1.14988", 17) && (oid[17] == 0 || oid[17] == '.')) { ns_cpy(vendor, n, "MikroTik"); return 1; }
	return 0;
}
typedef struct { uint8_t mac[256][6]; uint32_t tail[256][7]; int ifx[256], sig[256]; int n, nm, ni, ns; } RtabCtx;
static int w_rt_addr(const NsVarbind *v, void *u)
{
	RtabCtx *c = u;
	if (c->nm >= 256 || v->tag != 4 || v->slen != 6 || v->n < 7) return 0;
	memcpy(c->mac[c->nm], v->sv, 6);
	memcpy(c->tail[c->nm], v->oid + v->n - 7, sizeof c->tail[0]);
	c->nm++;
	return 0;
}
static int rt_find(const RtabCtx *c, const NsVarbind *v)
{
	if (v->n < 7) return -1;
	for (int i = 0; i < c->nm; i++) if (!memcmp(c->tail[i], v->oid + v->n - 7, sizeof c->tail[0])) return i;
	return -1;
}
static int w_rt_if(const NsVarbind *v, void *u) { RtabCtx *c = u; int i = rt_find(c, v); if (i >= 0 && v->tag == 2) c->ifx[i] = (int)v->ival; return 0; }
static int w_rt_sig(const NsVarbind *v, void *u) { RtabCtx *c = u; int i = rt_find(c, v); if (i >= 0 && v->tag == 2) c->sig[i] = (int)v->ival; return 0; }

int snmp_ap_clients(NsDev *ap, const NsSnmpCfg *c, NsApc *out)
{
	memset(out, 0, sizeof *out);
	char vendor[24];
	if (!ns_snmp_ap_vendor_supported(ap, vendor, sizeof vendor)) return -1;
	RtabCtx *rc = calloc(1, sizeof *rc);
	if (!rc) return -1;
	snmp_walk(ap->ip, c, "1.3.6.1.4.1.14988.1.1.1.2.1.1", 256, w_rt_addr, rc);
	if (rc->nm == 0) { free(rc); return -1; }
	snmp_walk(ap->ip, c, "1.3.6.1.4.1.14988.1.1.1.2.1.2", 256, w_rt_if, rc);
	snmp_walk(ap->ip, c, "1.3.6.1.4.1.14988.1.1.1.2.1.3", 256, w_rt_sig, rc);
	IfNames *in = calloc(1, sizeof *in);
	if (in && snmp_walk(ap->ip, c, "1.3.6.1.2.1.31.1.1.1.1", 256, w_ifname, in) <= 0) snmp_walk(ap->ip, c, "1.3.6.1.2.1.2.2.1.2", 256, w_ifname, in);
	ns_cpy(out->ap_ip, sizeof out->ap_ip, ap->ip);
	ns_cpy(out->ap_name, sizeof out->ap_name, ap->name[0] ? ap->name : ap->ip);
	ns_cpy(out->vendor, sizeof out->vendor, vendor);
	out->cl = calloc((size_t)rc->nm, sizeof *out->cl);
	if (!out->cl) { free(rc); free(in); return -1; }
	for (int i = 0; i < rc->nm; i++) {
		memcpy(out->cl[i].mac, rc->mac[i], 6);
		out->cl[i].signal = rc->sig[i];
		snprintf(out->cl[i].iface, sizeof out->cl[i].iface, "wlan%d", rc->ifx[i]);
		if (in) for (int k = 0; k < in->n; k++) if (in->ifx[k] == rc->ifx[i] && in->name[k][0]) ns_cpy(out->cl[i].iface, sizeof out->cl[i].iface, in->name[k]);
	}
	out->n = rc->nm;
	free(rc); free(in);
	return 0;
}
