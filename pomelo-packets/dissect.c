/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dissect.c — 協定解析（自己實作）。同一份程式碼同時產生「平面欄位 PkDis」（給列表與顯示過濾）與
 * 「逐層欄位樹 PkTree」（給詳情窗格；t 為 NULL 時不建樹，速度快）。
 * 原則：每個欄位先檢查剩餘長度；無法解析就停在該層並標示「資料」，絕不越界讀取。 */
#include "pk.h"
#include <ctype.h>

#define R16(p) ((uint16_t)((p)[0] << 8 | (p)[1]))
#define R32(p) ((uint32_t)(p)[0] << 24 | (p)[1] << 16 | (p)[2] << 8 | (p)[3])
typedef struct { PkDis *d; PkTree *t; const uint8_t *base; size_t flen; const PkReg *reg; int depth_guard; } Dc;

void pk_tree_free(PkTree *t) { free(t->f); t->f = NULL; t->n = t->cap = 0; }
static void F(Dc *c, int depth, const uint8_t *p, int len, const char *key, const char *fv, const char *fmt, ...) __attribute__((format(printf, 7, 8)));
static void F(Dc *c, int depth, const uint8_t *p, int len, const char *key, const char *fv, const char *fmt, ...)
{
	PkTree *t = c->t;
	if (!t) return;
	if (t->n == t->cap) { t->cap = t->cap ? t->cap * 2 : 64; t->f = realloc(t->f, (size_t)t->cap * sizeof *t->f); }
	PkField *f = &t->f[t->n++];
	f->depth = depth; f->off = p ? (int)(p - c->base) : -1; f->len = len;
	snprintf(f->key, sizeof f->key, "%s", key ? key : "");
	snprintf(f->fv, sizeof f->fv, "%s", fv ? fv : "");
	va_list ap; va_start(ap, fmt); vsnprintf(f->text, sizeof f->text, fmt, ap); va_end(ap);
}
static void cat(char *dst, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void cat(char *dst, size_t n, const char *fmt, ...)
{
	size_t l = strlen(dst);
	if (l >= n - 1) return;
	va_list ap; va_start(ap, fmt); vsnprintf(dst + l, n - l, fmt, ap); va_end(ap);
}

const char *pk_proto_name(int p)
{
	static const char *nm[PKP_N] = { "Frame", "Ethernet", "ARP", "IPv4", "IPv6", "ICMP", "ICMPv6", "TCP", "UDP", "DNS", "HTTP", "TLS", "SIP", "SDP", "RTP", "RTCP",
		"DHCP", "NTP", "SNMP", "mDNS", "SSDP", "NBNS", "LLDP", "CDP", "STP", "QUIC", "WireGuard", "MQTT", "Syslog", "ESP", "AH", "GRE", "VXLAN", "DHCPv6", "LLMNR", "資料", "SRTP", "802.11", "其他" };
	return p >= 0 && p < PKP_N ? (p == PKP_DATA ? _("資料") : nm[p]) : "?";
}
const char *pk_ip_str(int af, const uint8_t *ip, char *out, size_t n)
{
	if (af == 4) snprintf(out, n, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
	else if (af == 6) {
		uint16_t w[8]; for (int i = 0; i < 8; i++) w[i] = R16(ip + 2 * i);
		int bs = -1, bl = 0;
		for (int i = 0; i < 8;) { if (w[i]) { i++; continue; } int j = i; while (j < 8 && !w[j]) j++; if (j - i > bl && j - i >= 2) { bs = i; bl = j - i; } i = j; }
		char *o = out; size_t left = n; out[0] = 0;
		for (int i = 0; i < 8; i++) {
			if (i == bs) { int k = snprintf(o, left, "::"); o += k; left -= (size_t)k; i += bl - 1; continue; }
			int k = snprintf(o, left, "%s%x", (o != out && o[-1] != ':') ? ":" : "", w[i]);
			o += k; left -= (size_t)k;
		}
	} else snprintf(out, n, "-");
	return out;
}
const char *pk_mac_str(const uint8_t *m, char *out, size_t n) { snprintf(out, n, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]); return out; }
const char *pk_ts_str(uint64_t ns, char *out, size_t n)
{
	time_t t = (time_t)(ns / 1000000000ull); struct tm tm; localtime_r(&t, &tm);
	size_t k = strftime(out, n, "%Y-%m-%d %H:%M:%S", &tm);
	snprintf(out + k, n - k, ".%06u", (unsigned)(ns % 1000000000ull / 1000));
	return out;
}
void pk_hexdump(const uint8_t *p, size_t n, char *out, size_t outn)
{
	size_t o = 0;
	for (size_t i = 0; i < n && o + 80 < outn; i += 16) {
		o += (size_t)snprintf(out + o, outn - o, "%04zx  ", i);
		for (size_t j = 0; j < 16; j++) o += (size_t)(i + j < n ? snprintf(out + o, outn - o, "%02x ", p[i + j]) : snprintf(out + o, outn - o, "   "));
		o += (size_t)snprintf(out + o, outn - o, " ");
		for (size_t j = 0; j < 16 && i + j < n; j++) out[o++] = isprint(p[i + j]) ? (char)p[i + j] : '.';
		out[o++] = '\n';
	}
	out[o < outn ? o : outn - 1] = 0;
}
const char *pk_pt_name(int pt, uint32_t *rate)
{
	static const struct { int pt; const char *n; uint32_t r; } T[] = { { 0, "PCMU", 8000 }, { 3, "GSM", 8000 }, { 4, "G723", 8000 }, { 5, "DVI4", 8000 }, { 6, "DVI4", 16000 }, { 7, "LPC", 8000 }, { 8, "PCMA", 8000 },
		{ 9, "G722", 8000 }, { 10, "L16", 44100 }, { 11, "L16", 44100 }, { 12, "QCELP", 8000 }, { 13, "CN", 8000 }, { 14, "MPA", 90000 }, { 15, "G728", 8000 }, { 16, "DVI4", 11025 }, { 17, "DVI4", 22050 },
		{ 18, "G729", 8000 }, { 25, "CelB", 90000 }, { 26, "JPEG", 90000 }, { 28, "nv", 90000 }, { 31, "H261", 90000 }, { 32, "MPV", 90000 }, { 33, "MP2T", 90000 }, { 34, "H263", 90000 } };
	for (size_t i = 0; i < PK_LEN(T); i++) if (T[i].pt == pt) { if (rate) *rate = T[i].r; return T[i].n; }
	if (rate) *rate = 0;
	return NULL;
}

/* ---------------------------------------------------------------- 登記表（RTP 端點與「解碼為…」） */
static uint32_t eph(int af, const uint8_t *ip, uint16_t port) { uint32_t h = port * 2654435761u; for (int i = 0; i < (af == 4 ? 4 : 16); i++) h = h * 31 + ip[i]; return h ^ (uint32_t)af; }
void pk_reg_free(PkReg *r) { free(r->e); free(r->hash); memset(r, 0, sizeof *r); }
PkEp *pk_reg_find(const PkReg *r, int af, const uint8_t *ip, uint16_t port)
{
	if (!r->hcap) return NULL;
	for (uint32_t h = eph(af, ip, port) & (uint32_t)(r->hcap - 1);; h = (h + 1) & (uint32_t)(r->hcap - 1)) {
		int i = r->hash[h];
		if (!i) return NULL;
		PkEp *e = &r->e[i - 1];
		if (e->af == af && e->port == port && !memcmp(e->ip, ip, af == 4 ? 4 : 16)) return e;
	}
}
PkEp *pk_reg_add(PkReg *r, int af, const uint8_t *ip, uint16_t port, int kind)
{
	PkEp *e = pk_reg_find(r, af, ip, port);
	if (e) { if (e->kind != kind) e->kind |= kind; return e; }
	if (r->n * 2 >= r->hcap) {
		int nc = r->hcap ? r->hcap * 2 : 256;
		free(r->hash); r->hash = calloc((size_t)nc, sizeof(int)); r->hcap = nc;
		for (int i = 0; i < r->n; i++) { uint32_t h = eph(r->e[i].af, r->e[i].ip, r->e[i].port) & (uint32_t)(nc - 1); while (r->hash[h]) h = (h + 1) & (uint32_t)(nc - 1); r->hash[h] = i + 1; }
	}
	if (r->n == r->cap) { r->cap = r->cap ? r->cap * 2 : 64; r->e = realloc(r->e, (size_t)r->cap * sizeof *r->e); }
	e = &r->e[r->n]; memset(e, 0, sizeof *e);
	e->af = af; memcpy(e->ip, ip, af == 4 ? 4 : 16); e->port = port; e->kind = (uint8_t)kind;
	uint32_t h = eph(af, ip, port) & (uint32_t)(r->hcap - 1);
	while (r->hash[h]) h = (h + 1) & (uint32_t)(r->hcap - 1);
	r->hash[h] = ++r->n;
	return e;
}

/* ---------------------------------------------------------------- 應用層 */
static void app_data(Dc *c, int depth, const uint8_t *p, size_t n)
{
	if (!c->d->proto || c->d->proto == PKP_UDP || c->d->proto == PKP_TCP) { if (n) c->d->proto = PKP_DATA; }
	c->d->layers2 |= PL2_DATA;
	if (n) { if (!c->d->info[0] || 1) { char t[40]; snprintf(t, sizeof t, "Data (%zu bytes)", n); if (!c->d->info[0] || !strncmp(c->d->info, "Data", 4)) snprintf(c->d->info, sizeof c->d->info, "%s", c->d->sport ? "" : ""), cat(c->d->info, sizeof c->d->info, "%u → %u Len=%zu", c->d->sport, c->d->dport, n); }
		F(c, depth, p, (int)n, "data", "", _("資料（%zu 位元組）"), n); }
}

static const char *dns_types(int t)
{
	switch (t) { case 1: return "A"; case 2: return "NS"; case 5: return "CNAME"; case 6: return "SOA"; case 12: return "PTR"; case 15: return "MX"; case 16: return "TXT"; case 28: return "AAAA"; case 33: return "SRV"; case 41: return "OPT"; case 43: return "DS"; case 46: return "RRSIG"; case 48: return "DNSKEY"; case 65: return "HTTPS"; case 255: return "ANY"; case 252: return "AXFR"; }
	return "?";
}
/* 解 DNS 名稱（含壓縮指標；限制跳躍次數防迴圈）。回傳名稱後的位置，失敗 -1 */
static int dns_name(const uint8_t *m, size_t n, size_t pos, char *out, size_t on)
{
	size_t o = 0; int jumps = 0, ret = -1;
	for (;;) {
		if (pos >= n) return -1;
		uint8_t l = m[pos];
		if (l == 0) { if (ret < 0) ret = (int)pos + 1; break; }
		if ((l & 0xc0) == 0xc0) {
			if (pos + 1 >= n) return -1;
			if (ret < 0) ret = (int)pos + 2;
			pos = (size_t)((l & 0x3f) << 8 | m[pos + 1]);
			if (++jumps > 20) return -1;
			continue;
		}
		if (l & 0xc0 || pos + 1 + l > n) return -1;
		if (o + l + 2 < on) { if (o) out[o++] = '.'; for (int i = 0; i < l; i++) { uint8_t ch = m[pos + 1 + i]; out[o++] = isprint(ch) ? (char)ch : '?'; } }
		pos += 1 + l;
	}
	out[o] = 0;
	if (!o && on > 1) { out[0] = '.'; out[1] = 0; }
	return ret;
}
static void do_dns(Dc *c, int depth, const uint8_t *p, size_t n, int kind)
{
	PkDis *d = c->d;
	if (n < 12) { app_data(c, depth, p, n); return; }
	uint16_t id = R16(p), fl = R16(p + 2), qd = R16(p + 4), an = R16(p + 6), ns = R16(p + 8), ar = R16(p + 10);
	d->layers |= kind == 1 ? PL_MDNS : PL_DNS; if (kind == 2) d->layers2 |= PL2_LLMNR;
	d->proto = kind == 1 ? PKP_MDNS : kind == 2 ? PKP_LLMNR : PKP_DNS;
	d->dns_id = id; d->dns_resp = (fl >> 15) & 1; d->dns_rcode = fl & 15; d->dns_an = an;
	static const char *op[] = { "Standard query", "Inverse query", "Server status" };
	static const char *rc[] = { "No error", "Format error", "Server failure", "No such name", "Not implemented", "Refused" };
	F(c, depth, p, 12, "dns", "", _("%s（Domain Name System）"), kind == 1 ? "mDNS" : kind == 2 ? "LLMNR" : "DNS");
	F(c, depth + 1, p, 2, "dns.id", "", "Transaction ID: 0x%04x", id);
	F(c, depth + 1, p + 2, 2, "dns.flags", "", "Flags: 0x%04x（%s%s，%s）", fl, op[((fl >> 11) & 15) < 3 ? (fl >> 11) & 15 : 0], d->dns_resp ? " response" : "", d->dns_rcode < 6 ? rc[d->dns_rcode] : "rcode");
	F(c, depth + 1, p + 4, 2, "dns.count.queries", "", "Questions: %u", qd);
	F(c, depth + 1, p + 6, 2, "dns.count.answers", "", "Answer RRs: %u", an);
	F(c, depth + 1, p + 8, 2, "", "", "Authority RRs: %u", ns);
	F(c, depth + 1, p + 10, 2, "", "", "Additional RRs: %u", ar);
	size_t pos = 12;
	char qn[128] = "";
	for (int i = 0; i < qd && i < 8; i++) {
		char nm[128]; int e = dns_name(p, n, pos, nm, sizeof nm);
		if (e < 0 || (size_t)e + 4 > n) break;
		uint16_t qt = R16(p + e), qc = R16(p + e + 2);
		if (!i) { snprintf(d->dns_qname, sizeof d->dns_qname, "%s", nm); d->dns_qtype = qt; snprintf(qn, sizeof qn, "%s", nm); }
		char fv[140]; snprintf(fv, sizeof fv, "\"%s\"", nm);
		F(c, depth + 1, p + pos, e + 4 - (int)pos, "dns.qry.name", fv, "Query: %s, type %s, class %s", nm, dns_types(qt), (qc & 0x7fff) == 1 ? "IN" : "?");
		pos = (size_t)e + 4;
	}
	char ans[100] = "";
	for (int i = 0; i < an + ns + ar && i < 24; i++) {
		char nm[128]; int e = dns_name(p, n, pos, nm, sizeof nm);
		if (e < 0 || (size_t)e + 10 > n) break;
		uint16_t t = R16(p + e), rl = R16(p + e + 8); uint32_t ttl = R32(p + e + 4);
		if ((size_t)e + 10 + rl > n) break;
		const uint8_t *rd = p + e + 10; char v[160] = "";
		if (t == 1 && rl == 4) snprintf(v, sizeof v, "%u.%u.%u.%u", rd[0], rd[1], rd[2], rd[3]);
		else if (t == 28 && rl == 16) pk_ip_str(6, rd, v, sizeof v);
		else if (t == 5 || t == 2 || t == 12) { if (dns_name(p, n, (size_t)(rd - p), v, sizeof v) < 0) v[0] = 0; }
		else if (t == 15 && rl > 2) { char m[120]; if (dns_name(p, n, (size_t)(rd - p) + 2, m, sizeof m) >= 0) snprintf(v, sizeof v, "%u %s", R16(rd), m); }
		else if (t == 16 && rl > 1) snprintf(v, sizeof v, "\"%.*s\"", rd[0] < rl ? rd[0] : rl - 1, rd + 1);
		else if (t == 33 && rl > 6) { char m[120]; if (dns_name(p, n, (size_t)(rd - p) + 6, m, sizeof m) >= 0) snprintf(v, sizeof v, "%u %u %u %s", R16(rd), R16(rd + 2), R16(rd + 4), m); }
		if (i < an && strlen(ans) < 70) cat(ans, sizeof ans, " %s %s", dns_types(t), v);
		F(c, depth + 1, p + pos, e + 10 + rl - (int)pos, i < an ? "dns.resp.name" : "", "", "%s: %s, type %s, ttl %u, %s", i < an ? "Answer" : i < an + ns ? "Authority" : "Additional", nm, dns_types(t), ttl, v);
		pos = (size_t)e + 10 + rl;
	}
	snprintf(d->info, sizeof d->info, "%s%s 0x%04x %s %s%s%s", op[((fl >> 11) & 15) < 3 ? (fl >> 11) & 15 : 0], d->dns_resp ? " response" : "", id, dns_types(d->dns_qtype), qn,
	         d->dns_resp ? (d->dns_rcode ? "  " : "") : "", d->dns_resp ? (d->dns_rcode < 6 && d->dns_rcode ? rc[d->dns_rcode] : ans) : "");
}

static void do_dhcp(Dc *c, int depth, const uint8_t *p, size_t n)
{
	PkDis *d = c->d;
	if (n < 240 || R32(p + 236) != 0x63825363) { app_data(c, depth, p, n); return; }
	d->layers |= PL_DHCP; d->proto = PKP_DHCP; d->dhcp_xid = R32(p + 4); memcpy(d->dhcp_mac, p + 28, 6); memcpy(d->dhcp_yi, p + 16, 4);
	static const char *mt[] = { "?", "Discover", "Offer", "Request", "Decline", "ACK", "NAK", "Release", "Inform" };
	char host[64] = "";
	for (size_t i = 240; i + 1 < n;) {
		if (p[i] == 255) break;
		if (p[i] == 0) { i++; continue; }
		size_t l = p[i + 1]; if (i + 2 + l > n) break;
		if (p[i] == 53 && l >= 1) d->dhcp_type = p[i + 2];
		else if (p[i] == 54 && l >= 4) memcpy(d->dhcp_sid, p + i + 2, 4);
		else if (p[i] == 12) snprintf(host, sizeof host, "%.*s", (int)(l < 60 ? l : 60), p + i + 2);
		i += 2 + l;
	}
	char ms[18]; pk_mac_str(d->dhcp_mac, ms, sizeof ms);
	snprintf(d->info, sizeof d->info, "DHCP %s - Transaction ID 0x%08x", d->dhcp_type < 9 ? mt[d->dhcp_type] : "?", d->dhcp_xid);
	F(c, depth, p, (int)n, "dhcp", "", "Dynamic Host Configuration Protocol (%s)", d->dhcp_type < 9 ? mt[d->dhcp_type] : "?");
	F(c, depth + 1, p, 1, "dhcp.type", "", "Message type: %s (%u)", p[0] == 1 ? "Boot Request" : "Boot Reply", p[0]);
	F(c, depth + 1, p + 4, 4, "dhcp.id", "", "Transaction ID: 0x%08x", d->dhcp_xid);
	F(c, depth + 1, p + 12, 4, "dhcp.ip.client", "", "Client IP: %u.%u.%u.%u", p[12], p[13], p[14], p[15]);
	F(c, depth + 1, p + 16, 4, "dhcp.ip.your", "", "Your (client) IP: %u.%u.%u.%u", p[16], p[17], p[18], p[19]);
	F(c, depth + 1, p + 28, 6, "dhcp.hw.mac_addr", "", "Client MAC: %s", ms);
	if (host[0]) F(c, depth + 1, NULL, 0, "", "", "Host Name: %s", host);
}

static void do_http(Dc *c, int depth, const uint8_t *p, size_t n)
{
	PkDis *d = c->d;
	static const char *M[] = { "GET ", "POST ", "HEAD ", "PUT ", "DELETE ", "OPTIONS ", "PATCH ", "CONNECT ", "TRACE " };
	int req = 0;
	for (size_t i = 0; i < PK_LEN(M); i++) if (n > strlen(M[i]) && !memcmp(p, M[i], strlen(M[i]))) req = 1;
	int resp = n > 9 && !memcmp(p, "HTTP/1.", 7);
	if (!req && !resp) { app_data(c, depth, p, n); return; }
	d->layers |= PL_HTTP; d->proto = PKP_HTTP;
	size_t ll = 0; while (ll < n && p[ll] != '\r' && p[ll] != '\n') ll++;
	snprintf(d->info, sizeof d->info, "%.*s", (int)(ll < 150 ? ll : 150), p);
	if (req) {
		sscanf((const char *)p, "%15s %159s", d->http_method, d->http_uri);
	} else d->http_status = atoi((const char *)p + 9);
	F(c, depth, p, (int)n, "http", "", "Hypertext Transfer Protocol");
	F(c, depth + 1, p, (int)ll, "", "", "%.*s", (int)(ll < 150 ? ll : 150), p);
	for (size_t i = ll; i < n;) {
		while (i < n && (p[i] == '\r' || p[i] == '\n')) i++;
		size_t s = i; while (i < n && p[i] != '\r' && p[i] != '\n') i++;
		if (i == s) break;
		char h[200]; snprintf(h, sizeof h, "%.*s", (int)(i - s < 190 ? i - s : 190), p + s);
		if (!strncasecmp(h, "host:", 5)) snprintf(d->http_host, sizeof d->http_host, "%s", h + 5 + strspn(h + 5, " "));
		else if (!strncasecmp(h, "content-type:", 13)) snprintf(d->http_ctype, sizeof d->http_ctype, "%s", h + 13 + strspn(h + 13, " "));
		F(c, depth + 1, p + s, (int)(i - s), "", "", "%s", h);
	}
}

static const char *tls_ver(int v) { switch (v) { case 0x0300: return "SSL 3.0"; case 0x0301: return "TLS 1.0"; case 0x0302: return "TLS 1.1"; case 0x0303: return "TLS 1.2"; case 0x0304: return "TLS 1.3"; } return "?"; }
static const char *tls_cs(int c)
{
	switch (c) { case 0x1301: return "TLS_AES_128_GCM_SHA256"; case 0x1302: return "TLS_AES_256_GCM_SHA384"; case 0x1303: return "TLS_CHACHA20_POLY1305_SHA256";
	case 0xc02b: return "ECDHE_ECDSA_AES128_GCM_SHA256"; case 0xc02f: return "ECDHE_RSA_AES128_GCM_SHA256"; case 0xc02c: return "ECDHE_ECDSA_AES256_GCM_SHA384"; case 0xc030: return "ECDHE_RSA_AES256_GCM_SHA384";
	case 0xcca8: return "ECDHE_RSA_CHACHA20_POLY1305"; case 0xcca9: return "ECDHE_ECDSA_CHACHA20_POLY1305"; case 0x009c: return "RSA_AES128_GCM_SHA256"; case 0x002f: return "RSA_AES128_CBC_SHA"; case 0x0035: return "RSA_AES256_CBC_SHA"; }
	return "";
}
static int do_tls(Dc *c, int depth, const uint8_t *p, size_t n)
{
	PkDis *d = c->d;
	if (n < 5 || p[0] < 0x14 || p[0] > 0x18 || p[1] != 3 || p[2] > 4) return 0;
	size_t rl = R16(p + 3);
	d->layers |= PL_TLS; d->proto = PKP_TLS; d->tls_type = p[0]; d->tls_ver = R16(p + 1);
	static const char *ty[] = { "Change Cipher Spec", "Alert", "Handshake", "Application Data", "Heartbeat" };
	F(c, depth, p, (int)n, "tls", "", "Transport Layer Security");
	F(c, depth + 1, p, 5, "tls.record.content_type", "", "%s（%u）, %s, length %zu", ty[p[0] - 0x14], p[0], tls_ver(R16(p + 1)), rl);
	snprintf(d->info, sizeof d->info, "%s", ty[p[0] - 0x14]);
	if (p[0] == 0x15 && n >= 7) { d->tls_hs = 0; snprintf(d->info, sizeof d->info, "Alert (Level: %s, Description: %u)", p[5] == 2 ? "Fatal" : "Warning", p[6]); }
	if (p[0] == 0x16 && n >= 9) {
		const uint8_t *h = p + 5; size_t hl = (size_t)(R32(h) & 0xffffff);
		size_t avail = n - 5; d->tls_hs = h[0];
		static const char *hn[] = { [1] = "Client Hello", [2] = "Server Hello", [4] = "New Session Ticket", [11] = "Certificate", [12] = "Server Key Exchange", [13] = "Certificate Request", [14] = "Server Hello Done", [15] = "Certificate Verify", [16] = "Client Key Exchange", [20] = "Finished" };
		snprintf(d->info, sizeof d->info, "%s", h[0] < PK_LEN(hn) && hn[h[0]] ? hn[h[0]] : "Handshake");
		F(c, depth + 2, h, 4, "tls.handshake.type", "", "Handshake Type: %s (%u), length %zu", d->info, h[0], hl);
		if (h[0] == 1 && avail >= 4 + 38) {                          /* ClientHello */
			size_t o = 4 + 2 + 32; if (o >= avail) return 1;
			size_t sl = h[o]; o += 1 + sl; if (o + 2 > avail) return 1;
			size_t cl = R16(h + o); F(c, depth + 2, h + o, 2, "", "", "Cipher Suites (%zu suites)", cl / 2);
			for (size_t i = 0; i + 1 < cl && i < 12 && o + 2 + i + 2 <= avail; i += 2) { uint16_t cs = R16(h + o + 2 + i); F(c, depth + 3, h + o + 2 + i, 2, "tls.handshake.ciphersuite", "", "0x%04x %s", cs, tls_cs(cs)); }
			o += 2 + cl; if (o >= avail) return 1;
			o += 1 + h[o]; if (o + 2 > avail) return 1;
			size_t el = R16(h + o); o += 2;
			size_t end = o + el < avail ? o + el : avail;
			while (o + 4 <= end) {
				uint16_t et = R16(h + o), elen = R16(h + o + 2);
				if (o + 4 + elen > end) break;
				if (et == 0 && elen >= 5) { size_t nl = R16(h + o + 7); if (nl + 9 <= elen + 4u && o + 9 + nl <= end) { snprintf(d->tls_sni, sizeof d->tls_sni, "%.*s", (int)(nl < 99 ? nl : 99), h + o + 9); char fv[110]; snprintf(fv, sizeof fv, "\"%s\"", d->tls_sni); F(c, depth + 3, h + o + 9, (int)nl, "tls.handshake.extensions_server_name", fv, "Server Name: %s", d->tls_sni); } }
				if (et == 43 && elen >= 3) { for (size_t i = 1; i + 1 < elen; i += 2) if (R16(h + o + 4 + i) == 0x0304) d->tls_ver = 0x0304; }
				o += 4 + elen;
			}
			if (d->tls_sni[0]) cat(d->info, sizeof d->info, " (SNI=%s)", d->tls_sni);
		} else if (h[0] == 2 && avail >= 4 + 40) {
			size_t o = 4 + 2 + 32; size_t sl = h[o]; o += 1 + sl;
			if (o + 2 <= avail) { d->tls_cipher = R16(h + o); F(c, depth + 3, h + o, 2, "tls.handshake.ciphersuite", "", "Cipher Suite: 0x%04x %s", d->tls_cipher, tls_cs(d->tls_cipher)); }
		} else if (h[0] == 11 && avail > 12) {
			/* 憑證主體摘要：找 CN（OID 2.5.4.3）。第一張憑證裡先出現的是發行者，後面是主體 */
			const uint8_t *q = h + 4; size_t lim = avail - 4, cnt = 0; char cn[2][80] = { "", "" };
			for (size_t i = 0; i + 8 < lim && cnt < 2; i++)
				if (q[i] == 0x55 && q[i + 1] == 4 && q[i + 2] == 3 && i + 5 < lim && (q[i + 3] == 0x0c || q[i + 3] == 0x13)) { size_t l = q[i + 4]; if (i + 5 + l <= lim && l < 79) { memcpy(cn[cnt], q + i + 5, l); cn[cnt][l] = 0; cnt++; } }
			if (cnt) { F(c, depth + 3, NULL, 0, "", "", "Certificate subject: CN=%s", cn[cnt > 1 ? 1 : 0]); if (cnt > 1) F(c, depth + 3, NULL, 0, "", "", "Certificate issuer: CN=%s", cn[0]); cat(d->info, sizeof d->info, " (CN=%s)", cn[cnt > 1 ? 1 : 0]); }
		}
	}
	return 1;
}

/* SIP */
static const char *sip_hdr(const char *l, const char *name, const char *shortn)
{
	size_t nl = strlen(name);
	if (!strncasecmp(l, name, nl) && l[nl] == ':') return l + nl + 1 + strspn(l + nl + 1, " \t");
	if (shortn && l[0] && !strncasecmp(l, shortn, 1) && l[1] == ':') return l + 2 + strspn(l + 2, " \t");
	return NULL;
}
int pk_sip_parse(const uint8_t *p, uint32_t n, PkDis *d)
{
	if (n < 12) return -1;
	int resp = !memcmp(p, "SIP/2.0 ", 8);
	static const char *M[] = { "INVITE ", "ACK ", "BYE ", "CANCEL ", "OPTIONS ", "REGISTER ", "INFO ", "MESSAGE ", "SUBSCRIBE ", "NOTIFY ", "REFER ", "UPDATE ", "PRACK ", "PUBLISH " };
	int req = 0;
	for (size_t i = 0; i < PK_LEN(M); i++) if (n > strlen(M[i]) + 8 && !memcmp(p, M[i], strlen(M[i]))) req = 1;
	if (!resp && !req) return -1;
	size_t i = 0, hend = n; int body = -1;
	d->layers |= PL_SIP; d->proto = PKP_SIP;
	char line[300]; int first = 1;
	while (i < n) {
		size_t s = i; while (i < n && p[i] != '\n') i++;
		size_t e = i; if (e > s && p[e - 1] == '\r') e--;
		if (i < n) i++;
		size_t l = e - s < sizeof line - 1 ? e - s : sizeof line - 1;
		memcpy(line, p + s, l); line[l] = 0;
		if (!l) { hend = s; body = (int)i; break; }
		if (first) {
			first = 0;
			if (resp) { d->sip_status = atoi(line + 8); snprintf(d->info, sizeof d->info, "Status: %s", line + 8); }
			else { sscanf(line, "%19s", d->sip_method); snprintf(d->info, sizeof d->info, "Request: %s", line); char *v = strstr(d->info, " SIP/2.0"); if (v) *v = 0; }
			continue;
		}
		const char *v;
		if ((v = sip_hdr(line, "Call-ID", "i"))) snprintf(d->sip_callid, sizeof d->sip_callid, "%s", v);
		else if ((v = sip_hdr(line, "From", "f"))) snprintf(d->sip_from, sizeof d->sip_from, "%s", v);
		else if ((v = sip_hdr(line, "To", "t"))) snprintf(d->sip_to, sizeof d->sip_to, "%s", v);
		else if ((v = sip_hdr(line, "CSeq", NULL))) snprintf(d->sip_cseq, sizeof d->sip_cseq, "%s", v);
		else if ((v = sip_hdr(line, "Content-Type", "c"))) snprintf(d->sip_ctype, sizeof d->sip_ctype, "%s", v);
	}
	(void)hend;
	if (body >= 0 && (uint32_t)body < n) { d->sip_body = p + body; d->sip_bodylen = n - (uint32_t)body; if (!strncasecmp(d->sip_ctype, "application/sdp", 15)) d->layers |= PL_SDP; }
	if (d->sip_cseq[0] && resp) { char *m = strchr(d->sip_cseq, ' '); if (m) cat(d->info, sizeof d->info, " | CSeq: %s", d->sip_cseq); }
	if (d->layers & PL_SDP) cat(d->info, sizeof d->info, " (SDP)");
	return 0;
}
static void do_sip(Dc *c, int depth, const uint8_t *p, size_t n)
{
	PkDis *d = c->d;
	if (pk_sip_parse(p, (uint32_t)n, d)) { app_data(c, depth, p, n); return; }
	F(c, depth, p, (int)n, "sip", "", "Session Initiation Protocol (%s)", d->info);
	if (d->sip_status) { char fv[8]; snprintf(fv, sizeof fv, "%d", d->sip_status); F(c, depth + 1, p, 0, "sip.Status-Code", fv, "Status-Code: %d %s", d->sip_status, pk_sip_reason(d->sip_status)); }
	if (d->sip_method[0]) { char fv[24]; snprintf(fv, sizeof fv, "\"%s\"", d->sip_method); F(c, depth + 1, p, 0, "sip.Method", fv, "Method: %s", d->sip_method); }
	if (d->sip_callid[0]) { char fv[110]; snprintf(fv, sizeof fv, "\"%s\"", d->sip_callid); F(c, depth + 1, NULL, 0, "sip.Call-ID", fv, "Call-ID: %s", d->sip_callid); }
	if (d->sip_from[0]) F(c, depth + 1, NULL, 0, "sip.From", "", "From: %s", d->sip_from);
	if (d->sip_to[0]) F(c, depth + 1, NULL, 0, "sip.To", "", "To: %s", d->sip_to);
	if (d->sip_cseq[0]) F(c, depth + 1, NULL, 0, "sip.CSeq", "", "CSeq: %s", d->sip_cseq);
	if (d->sip_body && (d->layers & PL_SDP)) {
		F(c, depth, d->sip_body, (int)d->sip_bodylen, "sdp", "", "Session Description Protocol");
		const uint8_t *b = d->sip_body; size_t bn = d->sip_bodylen;
		for (size_t i = 0; i < bn;) { size_t s = i; while (i < bn && b[i] != '\n') i++; size_t e = i; if (e > s && b[e - 1] == '\r') e--; i++; if (e > s) F(c, depth + 1, b + s, (int)(e - s), "", "", "%.*s", (int)(e - s < 150 ? e - s : 150), b + s); }
	}
}
const char *pk_sip_reason(int code)
{
	switch (code) { case 100: return "Trying"; case 180: return "Ringing"; case 181: return "Call Is Being Forwarded"; case 183: return "Session Progress"; case 200: return "OK"; case 202: return "Accepted";
	case 301: return "Moved Permanently"; case 302: return "Moved Temporarily"; case 400: return "Bad Request"; case 401: return "Unauthorized"; case 403: return "Forbidden"; case 404: return "Not Found";
	case 405: return "Method Not Allowed"; case 407: return "Proxy Authentication Required"; case 408: return "Request Timeout"; case 480: return "Temporarily Unavailable"; case 481: return "Call/Transaction Does Not Exist";
	case 482: return "Loop Detected"; case 484: return "Address Incomplete"; case 486: return "Busy Here"; case 487: return "Request Terminated"; case 488: return "Not Acceptable Here"; case 491: return "Request Pending";
	case 500: return "Server Internal Error"; case 501: return "Not Implemented"; case 502: return "Bad Gateway"; case 503: return "Service Unavailable"; case 504: return "Server Time-out"; case 600: return "Busy Everywhere";
	case 603: return "Decline"; case 604: return "Does Not Exist Anywhere"; case 606: return "Not Acceptable"; }
	return "";
}

/* RTP／RTCP */
int pk_rtp_plausible(const uint8_t *p, uint32_t n, int *srtp)
{
	if (n < 12 || (p[0] >> 6) != 2) return 0;
	int pt = p[1] & 0x7f, cc = p[0] & 15;
	if (pt >= 72 && pt <= 76) return 0;               /* RTCP 的範圍（與 marker 合併後 192～208） */
	size_t hl = 12 + 4u * cc;
	if (p[0] & 0x10) { if (n < hl + 4) return 0; hl += 4 + 4u * R16(p + hl + 2); }
	if (hl > n) return 0;
	if (srtp) *srtp = 0;
	return 1;
}
static int is_rtcp(const uint8_t *p, uint32_t n) { return n >= 8 && (p[0] >> 6) == 2 && p[1] >= 192 && p[1] <= 223; }
static void do_rtp(Dc *c, int depth, const uint8_t *p, size_t n, int heur, int srtp)
{
	PkDis *d = c->d;
	int cc = p[0] & 15, pt = p[1] & 0x7f;
	size_t hl = 12 + 4u * (size_t)cc;
	if (p[0] & 0x10) hl += 4 + 4u * R16(p + hl + 2);
	d->layers |= PL_RTP; d->proto = srtp ? PKP_SRTP : PKP_RTP; if (srtp) d->layers2 |= PL2_SRTP;
	d->rtp_ver = 2; d->rtp_pt = (uint8_t)pt; d->rtp_marker = p[1] >> 7; d->rtp_cc = (uint8_t)cc; d->rtp_seq = R16(p + 2); d->rtp_ts = R32(p + 4); d->rtp_ssrc = R32(p + 8); d->rtp_heur = heur; d->rtp_srtp = srtp;
	size_t pl = n - hl; if (p[0] & 0x20 && pl && p[n - 1] <= pl && !srtp) pl -= p[n - 1];
	d->rtp_pay = p + hl; d->rtp_paylen = (uint32_t)pl;
	const char *nm = pk_pt_name(pt, NULL);
	PkEp *e = pk_reg_find(c->reg, d->af, d->dip, d->dport);
	if (!e) e = pk_reg_find(c->reg, d->af, d->sip, d->sport);
	if (e) for (int i = 0; i < e->npt; i++) if (e->map[i].pt == pt) nm = e->map[i].name;
	char pn[32]; if (!nm) { snprintf(pn, sizeof pn, "PT=%d", pt); nm = pn; }
	snprintf(d->info, sizeof d->info, "%s PT=%s, SSRC=0x%08X, Seq=%u, Time=%u%s%s", srtp ? "SRTP" : "RTP", nm, d->rtp_ssrc, d->rtp_seq, d->rtp_ts, d->rtp_marker ? ", Mark" : "", heur ? " (啟發式)" : "");
	if (heur) { char t[40]; (void)t; }
	F(c, depth, p, (int)n, "rtp", "", "Real-Time Transport Protocol%s", heur ? _("（啟發式辨識）") : "");
	F(c, depth + 1, p, 1, "rtp.version", "", "Version: 2, Padding: %u, Extension: %u, CSRC count: %u", (p[0] >> 5) & 1, (p[0] >> 4) & 1, cc);
	F(c, depth + 1, p + 1, 1, "rtp.marker", "", "Marker: %u", d->rtp_marker);
	char fv[8]; snprintf(fv, sizeof fv, "%d", pt);
	F(c, depth + 1, p + 1, 1, "rtp.p_type", fv, "Payload type: %s (%d)", nm, pt);
	snprintf(fv, sizeof fv, "%u", d->rtp_seq);
	F(c, depth + 1, p + 2, 2, "rtp.seq", fv, "Sequence number: %u", d->rtp_seq);
	F(c, depth + 1, p + 4, 4, "rtp.timestamp", "", "Timestamp: %u", d->rtp_ts);
	char sv[16]; snprintf(sv, sizeof sv, "0x%08x", d->rtp_ssrc);
	F(c, depth + 1, p + 8, 4, "rtp.ssrc", sv, "Synchronization Source identifier: 0x%08x", d->rtp_ssrc);
	if (pl) F(c, depth + 1, p + hl, (int)pl, "rtp.payload", "", _("酬載（%zu 位元組）%s"), pl, srtp ? _("（SRTP：已加密，只統計）") : "");
}
static void do_rtcp(Dc *c, int depth, const uint8_t *p, size_t n)
{
	PkDis *d = c->d;
	d->layers |= PL_RTCP; d->proto = PKP_RTCP; d->rtcp_pt = p[1]; d->rtcp_ssrc = R32(p + 4);
	F(c, depth, p, (int)n, "rtcp", "", "Real-time Transport Control Protocol");
	char info[160] = "";
	size_t o = 0; int k = 0;
	while (o + 8 <= n && k++ < 8) {
		size_t l = ((size_t)R16(p + o + 2) + 1) * 4;
		if (o + l > n) l = n - o;
		static const char *nm[] = { [200] = "Sender Report", [201] = "Receiver Report", [202] = "Source Description", [203] = "Goodbye", [204] = "Application" };
		int pt = p[o + 1]; const char *tn = pt >= 200 && pt <= 204 ? nm[pt] : "RTCP";
		cat(info, sizeof info, "%s%s", k > 1 ? ", " : "", pt == 200 ? "SR" : pt == 201 ? "RR" : pt == 202 ? "SDES" : pt == 203 ? "BYE" : "RTCP");
		F(c, depth + 1, p + o, (int)l, "rtcp.pt", "", "%s (%d), SSRC 0x%08x", tn, pt, R32(p + o + 4));
		if ((pt == 200 || pt == 201) && l >= 8) {
			size_t rb = pt == 200 ? o + 28 : o + 8, rc = p[o] & 31;
			if (pt == 200 && l >= 28) F(c, depth + 2, p + o + 8, 20, "", "", "Sender: NTP %08x.%08x, RTP ts %u, packets %u, octets %u", R32(p + o + 8), R32(p + o + 12), R32(p + o + 16), R32(p + o + 20), R32(p + o + 24));
			for (size_t i = 0; i < rc && rb + 24 <= o + l; i++, rb += 24)
				F(c, depth + 2, p + rb, 24, "", "", "Report block: SSRC 0x%08x, fraction lost %u/256, cumulative lost %d, jitter %u", R32(p + rb), p[rb + 4], (int)((R32(p + rb + 4) & 0x00ffffff) << 8) >> 8, R32(p + rb + 12));
		}
		o += l;
	}
	snprintf(d->info, sizeof d->info, "%s", info);
}

static void do_snmp(Dc *c, int depth, const uint8_t *p, size_t n)
{
	PkDis *d = c->d;
	if (n < 10 || p[0] != 0x30) { app_data(c, depth, p, n); return; }
	size_t o = 1; size_t l = p[o++]; if (l & 0x80) o += l & 0x7f;
	if (o + 3 > n || p[o] != 2) { app_data(c, depth, p, n); return; }
	int ver = p[o + 2]; o += 2 + p[o + 1];
	if (o + 2 > n || p[o] != 4) { app_data(c, depth, p, n); return; }
	size_t cl = p[o + 1]; char com[40]; snprintf(com, sizeof com, "%.*s", (int)(cl < 39 ? cl : 39), p + o + 2); o += 2 + cl;
	static const char *pdu[] = { "get-request", "get-next-request", "get-response", "set-request", "trap-v1", "get-bulk-request", "inform-request", "snmpV2-trap", "report" };
	int pt = o < n ? p[o] - 0xa0 : -1;
	d->layers |= PL_SNMP; d->proto = PKP_SNMP;
	snprintf(d->info, sizeof d->info, "%s %s", pt >= 0 && pt < 9 ? pdu[pt] : "?", ver == 0 ? "v1" : ver == 1 ? "v2c" : "v3");
	F(c, depth, p, (int)n, "snmp", "", "Simple Network Management Protocol (version %s, community %s)", ver == 0 ? "v1" : ver == 1 ? "v2c" : "v3", com);
	if (pt >= 0 && pt < 9) F(c, depth + 1, p + o, 1, "snmp.pdu", "", "PDU: %s", pdu[pt]);
}

static void do_l2proto(Dc *c, int depth, const uint8_t *p, size_t n, uint16_t et);
static void do_ip(Dc *c, int depth, const uint8_t *p, size_t n);

static void do_udp_app(Dc *c, int depth, const uint8_t *p, size_t n)
{
	PkDis *d = c->d; uint16_t sp = d->sport, dp = d->dport;
	for (int i = 0; i < c->reg->ndec; i++) if (c->reg->decode_as[i][0] == sp || c->reg->decode_as[i][0] == dp) {
		int pr = c->reg->decode_as[i][1];
		if (pr == PKP_RTP && n >= 12) { do_rtp(c, depth, p, n, 0, 0); return; }
		if (pr == PKP_SIP) { do_sip(c, depth, p, n); return; }
		if (pr == PKP_DNS) { do_dns(c, depth, p, n, 0); return; }
		if (pr == PKP_RTCP && is_rtcp(p, (uint32_t)n)) { do_rtcp(c, depth, p, n); return; }
	}
	if (dp == 53 || sp == 53) { do_dns(c, depth, p, n, 0); return; }
	if (dp == 5353 || sp == 5353) { do_dns(c, depth, p, n, 1); return; }
	if (dp == 5355 || sp == 5355) { do_dns(c, depth, p, n, 2); return; }
	if ((dp == 67 || dp == 68) && (sp == 67 || sp == 68)) { do_dhcp(c, depth, p, n); return; }
	if (dp == 547 || dp == 546) { c->d->layers2 |= PL2_DHCP6; d->proto = PKP_DHCP6; snprintf(d->info, sizeof d->info, "DHCPv6 message type %u", n ? p[0] : 0); F(c, depth, p, (int)n, "dhcpv6", "", "DHCPv6 (message type %u)", n ? p[0] : 0); return; }
	if ((dp == 123 || sp == 123) && n >= 48) {
		d->layers |= PL_NTP; d->proto = PKP_NTP; int mode = p[0] & 7;
		static const char *mn[] = { "reserved", "symmetric active", "symmetric passive", "client", "server", "broadcast", "control", "private" };
		snprintf(d->info, sizeof d->info, "NTP Version %u, %s", (p[0] >> 3) & 7, mn[mode]);
		F(c, depth, p, (int)n, "ntp", "", "Network Time Protocol (%s, version %u, stratum %u)", mn[mode], (p[0] >> 3) & 7, p[1]);
		return;
	}
	if (dp == 161 || dp == 162 || sp == 161) { do_snmp(c, depth, p, n); return; }
	if ((dp == 1900 || sp == 1900) && n > 8) {
		d->layers |= PL_SSDP; d->proto = PKP_SSDP;
		size_t l = 0; while (l < n && p[l] != '\r' && p[l] != '\n') l++;
		snprintf(d->info, sizeof d->info, "%.*s", (int)(l < 150 ? l : 150), p);
		F(c, depth, p, (int)n, "ssdp", "", "Simple Service Discovery Protocol: %s", d->info);
		return;
	}
	if (dp == 137 || sp == 137 || dp == 138) { d->layers |= PL_NBNS; d->proto = PKP_NBNS; snprintf(d->info, sizeof d->info, "NetBIOS %s", dp == 138 ? "Datagram" : "Name Service"); F(c, depth, p, (int)n, "nbns", "", "NetBIOS (%u → %u)", sp, dp); return; }
	if ((dp == 514 || sp == 514) && n > 3 && p[0] == '<') {
		d->layers |= PL_SYSLOG; d->proto = PKP_SYSLOG; int pri = atoi((const char *)p + 1);
		snprintf(d->info, sizeof d->info, "LOCAL%d.%d: %.*s", (pri >> 3) & 7, pri & 7, (int)(n < 150 ? n : 150), p);
		F(c, depth, p, (int)n, "syslog", "", "Syslog message: priority %d", pri);
		return;
	}
	if (dp == 5060 || sp == 5060 || dp == 5061) { do_sip(c, depth, p, n); if (d->layers & PL_SIP) return; }
	if (dp == 4789 && n >= 8 && (p[0] & 8)) {
		d->layers2 |= PL2_VXLAN; d->proto = PKP_VXLAN; snprintf(d->info, sizeof d->info, "VXLAN VNI=%u", (R32(p + 4) >> 8));
		F(c, depth, p, 8, "vxlan", "", "Virtual eXtensible Local Area Network, VNI %u", (R32(p + 4) >> 8));
		if (c->depth_guard < 3 && n > 14) { c->depth_guard++; do_l2proto(c, depth + 1, p + 8, n - 8, 0); c->depth_guard--; }
		return;
	}
	if (n >= 5 && (p[0] & 0x80) && (dp == 443 || sp == 443) && R32(p + 1) != 0 && n >= 1200) {
		uint32_t v = R32(p + 1); d->layers |= PL_QUIC; d->proto = PKP_QUIC;
		const char *t = ((p[0] >> 4) & 3) == 0 ? "Initial" : ((p[0] >> 4) & 3) == 1 ? "0-RTT" : ((p[0] >> 4) & 3) == 2 ? "Handshake" : "Retry";
		snprintf(d->info, sizeof d->info, "QUIC %s, version 0x%08x", t, v);
		F(c, depth, p, (int)n, "quic", "", "QUIC IETF: %s packet, version 0x%08x（只辨識類型與版本）", t, v);
		return;
	}
	if (n >= 32 && p[0] >= 1 && p[0] <= 4 && !p[1] && !p[2] && !p[3] && ((p[0] == 1 && n == 148) || (p[0] == 2 && n == 92) || (p[0] == 3 && n == 64) || (p[0] == 4 && n >= 32 && (dp == 51820 || sp == 51820)))) {
		d->layers |= PL_WG; d->proto = PKP_WG; static const char *w[] = { "", "Handshake Initiation", "Handshake Response", "Cookie Reply", "Transport Data" };
		snprintf(d->info, sizeof d->info, "WireGuard %s", w[p[0]]); F(c, depth, p, (int)n, "wg", "", "WireGuard: %s（只辨識）", w[p[0]]); return;
	}
	if (n > 20 && (!memcmp(p, "SIP/2.0 ", 8) || !memcmp(p, "INVITE sip", 10) || !memcmp(p, "REGISTER sip", 12) || !memcmp(p, "OPTIONS sip", 11) || !memcmp(p, "BYE sip", 7) || !memcmp(p, "ACK sip", 7) || !memcmp(p, "CANCEL sip", 10))) { do_sip(c, depth, p, n); if (d->layers & PL_SIP) return; }
	/* RTP／RTCP：已登記的端點（SDP 或啟發式）才解 */
	PkEp *e = pk_reg_find(c->reg, d->af, d->dip, dp); if (!e) e = pk_reg_find(c->reg, d->af, d->sip, sp);
	if (e) {
		int srtp = e->from_sdp & 2;
		if (is_rtcp(p, (uint32_t)n) && ((e->kind & 2) || (e->kind & 1))) { do_rtcp(c, depth, p, n); return; }
		if ((e->kind & 1) && pk_rtp_plausible(p, (uint32_t)n, NULL)) { do_rtp(c, depth, p, n, e->heur, srtp); return; }
	}
	if (n >= 5 && (c->d->layers2 & PL2_TUNNEL) == 0 && ((dp == 500 || dp == 4500) && n > 8)) { snprintf(d->info, sizeof d->info, "ISAKMP/IKE"); d->proto = PKP_OTHER; return; }
	app_data(c, depth, p, n);
}

static void do_tcp_app(Dc *c, int depth, const uint8_t *p, size_t n)
{
	PkDis *d = c->d; uint16_t sp = d->sport, dp = d->dport;
	if (!n) return;
	if (dp == 53 || sp == 53) { if (n > 2) do_dns(c, depth, p + 2, n - 2, 0); return; }
	if (do_tls(c, depth, p, n)) return;
	if (dp == 5060 || sp == 5060) { do_sip(c, depth, p, n); if (d->layers & PL_SIP) return; }
	if (dp == 1883 && n >= 2) { d->layers |= PL_MQTT; d->proto = PKP_MQTT; static const char *m[] = { "", "CONNECT", "CONNACK", "PUBLISH", "PUBACK", "", "", "", "SUBSCRIBE", "SUBACK", "UNSUBSCRIBE", "", "PINGREQ", "PINGRESP", "DISCONNECT" }; int t = p[0] >> 4; snprintf(d->info, sizeof d->info, "MQTT %s", t < 15 ? m[t] : "?"); F(c, depth, p, (int)n, "mqtt", "", "MQ Telemetry Transport: %s", t < 15 ? m[t] : "?"); return; }
	if ((dp == 514 || sp == 514) && p[0] == '<') { d->layers |= PL_SYSLOG; d->proto = PKP_SYSLOG; snprintf(d->info, sizeof d->info, "Syslog: %.*s", (int)(n < 150 ? n : 150), p); return; }
	if (n > 4 && (!memcmp(p, "GET ", 4) || !memcmp(p, "POST", 4) || !memcmp(p, "HTTP", 4) || !memcmp(p, "HEAD", 4) || !memcmp(p, "PUT ", 4) || !memcmp(p, "DELET", 5) || !memcmp(p, "OPTIO", 5) || !memcmp(p, "PATCH", 5) || !memcmp(p, "CONNE", 5))) { do_http(c, depth, p, n); if (d->layers & PL_HTTP) return; }
	app_data(c, depth, p, n);
}

/* ---------------------------------------------------------------- 傳輸層 */
static void do_tcp(Dc *c, int depth, const uint8_t *p, size_t n)
{
	PkDis *d = c->d;
	if (n < 20) { snprintf(d->info, sizeof d->info, "TCP (truncated)"); d->proto = PKP_TCP; d->layers |= PL_TCP; return; }
	int hl = (p[12] >> 4) * 4; if (hl < 20 || (size_t)hl > n) hl = n < 20 ? (int)n : 20;
	d->layers |= PL_TCP; d->proto = PKP_TCP;
	d->sport = R16(p); d->dport = R16(p + 2); d->seq = R32(p + 4); d->ack = R32(p + 8); d->tflags = (uint16_t)(((p[12] & 1) << 8) | p[13]); d->win = R16(p + 14); d->tcphl = (uint8_t)hl; d->wscale = -1;
	d->tcplen = (uint32_t)(n - (size_t)hl);
	char fs[48] = ""; static const char *fn[] = { "FIN", "SYN", "RST", "PSH", "ACK", "URG", "ECE", "CWR", "NS" };
	for (int i = 0; i < 9; i++) if (d->tflags & (1 << i)) cat(fs, sizeof fs, "%s%s", fs[0] ? ", " : "", fn[i]);
	/* 選項 */
	char opts[120] = "";
	for (int i = 20; i < hl;) {
		int k = p[i];
		if (k == 0) break;
		if (k == 1) { i++; continue; }
		if (i + 1 >= hl || p[i + 1] < 2 || i + p[i + 1] > hl) break;
		int l = p[i + 1];
		if (k == 2 && l == 4) cat(opts, sizeof opts, " MSS=%u", R16(p + i + 2));
		else if (k == 3 && l == 3) { d->wscale = p[i + 2]; cat(opts, sizeof opts, " WS=%u", 1u << (p[i + 2] > 14 ? 14 : p[i + 2])); }
		else if (k == 4) cat(opts, sizeof opts, " SACK_PERM");
		else if (k == 5) cat(opts, sizeof opts, " SACK");
		else if (k == 8 && l == 10) { d->has_ts = 1; d->tsval = R32(p + i + 2); d->tsecr = R32(p + i + 6); cat(opts, sizeof opts, " TSval=%u", d->tsval); }
		i += l;
	}
	d->l4 = p + hl; d->l4len = d->tcplen;
	snprintf(d->info, sizeof d->info, "%u → %u [%s] Seq=%u%s Win=%u Len=%u%s", d->sport, d->dport, fs, d->seq, (d->tflags & 16) ? "" : "", d->win, d->tcplen, opts);
	if (d->tflags & 16) { char a[40]; snprintf(a, sizeof a, " Ack=%u", d->ack); char *w = strstr(d->info, " Win="); if (w) { char t[220]; snprintf(t, sizeof t, "%s", w); *w = 0; cat(d->info, sizeof d->info, "%s%s", a, t); } }
	F(c, depth, p, hl, "tcp", "", "Transmission Control Protocol, Src Port: %u, Dst Port: %u, Seq: %u, Len: %u", d->sport, d->dport, d->seq, d->tcplen);
	char fv[16];
	snprintf(fv, sizeof fv, "%u", d->sport); F(c, depth + 1, p, 2, "tcp.srcport", fv, "Source Port: %u", d->sport);
	snprintf(fv, sizeof fv, "%u", d->dport); F(c, depth + 1, p + 2, 2, "tcp.dstport", fv, "Destination Port: %u", d->dport);
	snprintf(fv, sizeof fv, "%u", d->seq); F(c, depth + 1, p + 4, 4, "tcp.seq", fv, "Sequence Number: %u", d->seq);
	snprintf(fv, sizeof fv, "%u", d->ack); F(c, depth + 1, p + 8, 4, "tcp.ack", fv, "Acknowledgment Number: %u", d->ack);
	F(c, depth + 1, p + 12, 1, "tcp.hdr_len", "", "Header Length: %d bytes", hl);
	F(c, depth + 1, p + 12, 2, "tcp.flags", "", "Flags: 0x%03x (%s)", d->tflags, fs);
	for (int i = 0; i < 9; i++) if (d->tflags & (1 << i)) { char k[24]; snprintf(k, sizeof k, "tcp.flags.%s", i == 1 ? "syn" : i == 4 ? "ack" : i == 0 ? "fin" : i == 2 ? "reset" : i == 3 ? "push" : i == 5 ? "urg" : "other"); F(c, depth + 2, p + 13, 1, k, "1", "%s", fn[i]); }
	snprintf(fv, sizeof fv, "%u", d->win); F(c, depth + 1, p + 14, 2, "tcp.window_size_value", fv, "Window: %u", d->win);
	F(c, depth + 1, p + 16, 2, "tcp.checksum", "", "Checksum: 0x%04x", R16(p + 16));
	if (hl > 20) F(c, depth + 1, p + 20, hl - 20, "tcp.options", "", "Options:%s", opts);
	if (d->tcplen) F(c, depth + 1, p + hl, (int)d->tcplen, "tcp.payload", "", "TCP payload (%u bytes)", d->tcplen);
	do_tcp_app(c, depth, p + hl, n - (size_t)hl);
}
static void do_udp(Dc *c, int depth, const uint8_t *p, size_t n)
{
	PkDis *d = c->d;
	if (n < 8) { d->layers |= PL_UDP; d->proto = PKP_UDP; snprintf(d->info, sizeof d->info, "UDP (truncated)"); return; }
	d->layers |= PL_UDP; d->proto = PKP_UDP;
	d->sport = R16(p); d->dport = R16(p + 2); d->udplen = R16(p + 4);
	size_t pl = n - 8; if (d->udplen >= 8 && d->udplen - 8u < pl) pl = d->udplen - 8u;
	d->l4 = p + 8; d->l4len = (uint32_t)pl;
	snprintf(d->info, sizeof d->info, "%u → %u Len=%zu", d->sport, d->dport, pl);
	F(c, depth, p, 8, "udp", "", "User Datagram Protocol, Src Port: %u, Dst Port: %u", d->sport, d->dport);
	char fv[16];
	snprintf(fv, sizeof fv, "%u", d->sport); F(c, depth + 1, p, 2, "udp.srcport", fv, "Source Port: %u", d->sport);
	snprintf(fv, sizeof fv, "%u", d->dport); F(c, depth + 1, p + 2, 2, "udp.dstport", fv, "Destination Port: %u", d->dport);
	snprintf(fv, sizeof fv, "%u", d->udplen); F(c, depth + 1, p + 4, 2, "udp.length", fv, "Length: %u", d->udplen);
	F(c, depth + 1, p + 6, 2, "udp.checksum", "", "Checksum: 0x%04x", R16(p + 6));
	if (pl) do_udp_app(c, depth, p + 8, pl);
}
static const char *icmp_name(int t, int code)
{
	switch (t) { case 0: return "Echo (ping) reply"; case 3: return code == 3 ? "Destination unreachable (Port unreachable)" : code == 1 ? "Destination unreachable (Host unreachable)" : "Destination unreachable"; case 4: return "Source quench"; case 5: return "Redirect"; case 8: return "Echo (ping) request"; case 11: return "Time-to-live exceeded"; case 12: return "Parameter problem"; case 13: return "Timestamp request"; case 14: return "Timestamp reply"; }
	return "ICMP";
}
static const char *icmp6_name(int t)
{
	switch (t) { case 1: return "Destination Unreachable"; case 2: return "Packet Too Big"; case 3: return "Time Exceeded"; case 128: return "Echo (ping) request"; case 129: return "Echo (ping) reply"; case 130: return "Multicast Listener Query"; case 131: case 143: return "Multicast Listener Report"; case 133: return "Router Solicitation"; case 134: return "Router Advertisement"; case 135: return "Neighbor Solicitation"; case 136: return "Neighbor Advertisement"; case 137: return "Redirect"; }
	return "ICMPv6";
}

static void do_proto(Dc *c, int depth, int proto, const uint8_t *p, size_t n)
{
	PkDis *d = c->d;
	d->ipproto = (uint8_t)proto;
	switch (proto) {
	case 6: do_tcp(c, depth, p, n); break;
	case 17: do_udp(c, depth, p, n); break;
	case 1: case 58:
		if (n < 4) break;
		d->icmp_type = p[0]; d->icmp_code = p[1];
		if (proto == 1) { d->layers |= PL_ICMP; d->proto = PKP_ICMP; snprintf(d->info, sizeof d->info, "%s", icmp_name(p[0], p[1])); }
		else { d->layers |= PL_ICMP6; d->proto = PKP_ICMP6; snprintf(d->info, sizeof d->info, "%s", icmp6_name(p[0])); }
		if (d->proto == PKP_ICMP6 && p[0] == 135 && n >= 24) { char a[48]; pk_ip_str(6, p + 8, a, sizeof a); cat(d->info, sizeof d->info, " for %s", a); }
		if (d->proto == PKP_ICMP6 && p[0] == 136 && n >= 24) { char a[48]; pk_ip_str(6, p + 8, a, sizeof a); cat(d->info, sizeof d->info, " %s", a); }
		if ((p[0] == 0 || p[0] == 8) && proto == 1 && n >= 8) cat(d->info, sizeof d->info, " id=0x%04x, seq=%u", R16(p + 4), R16(p + 6));
		if ((p[0] == 128 || p[0] == 129) && proto == 58 && n >= 8) cat(d->info, sizeof d->info, " id=0x%04x, seq=%u", R16(p + 4), R16(p + 6));
		F(c, depth, p, (int)n, proto == 1 ? "icmp" : "icmpv6", "", "Internet Control Message Protocol%s: %s", proto == 58 ? "v6" : "", d->info);
		{ char fv[8]; snprintf(fv, sizeof fv, "%u", p[0]); F(c, depth + 1, p, 1, proto == 1 ? "icmp.type" : "icmpv6.type", fv, "Type: %u", p[0]); snprintf(fv, sizeof fv, "%u", p[1]); F(c, depth + 1, p + 1, 1, proto == 1 ? "icmp.code" : "icmpv6.code", fv, "Code: %u", p[1]); }
		break;
	case 47:                                               /* GRE */
		if (n >= 4) {
			d->layers |= PL_GRE; d->proto = PKP_GRE; uint16_t fl = R16(p), pr = R16(p + 2); size_t o = 4;
			if (fl & 0x8000) o += 4;
			if (fl & 0x2000) o += 4;
			if (fl & 0x1000) o += 4;
			snprintf(d->info, sizeof d->info, "GRE protocol 0x%04x", pr);
			F(c, depth, p, (int)(o < n ? o : n), "gre", "", "Generic Routing Encapsulation, protocol 0x%04x", pr);
			if (o < n && c->depth_guard < 3) { c->depth_guard++; d->layers2 |= PL2_TUNNEL; const PkDis keep = *d; (void)keep; do_l2proto(c, depth + 1, p + o, n - o, pr); c->depth_guard--; }
		}
		break;
	case 50: if (n >= 8) { d->layers |= PL_ESP; d->proto = PKP_ESP; snprintf(d->info, sizeof d->info, "ESP (SPI=0x%08x, Seq=%u)", R32(p), R32(p + 4)); F(c, depth, p, 8, "esp", "", "Encapsulating Security Payload: SPI 0x%08x, Seq %u（內容已加密，只標頭）", R32(p), R32(p + 4)); } break;
	case 51: if (n >= 12) { d->layers |= PL_AH; d->proto = PKP_AH; snprintf(d->info, sizeof d->info, "AH (SPI=0x%08x, Seq=%u)", R32(p + 4), R32(p + 8)); F(c, depth, p, 12, "ah", "", "Authentication Header: SPI 0x%08x, Seq %u", R32(p + 4), R32(p + 8)); } break;
	case 4: case 41: if (c->depth_guard < 3) { c->depth_guard++; d->layers2 |= PL2_TUNNEL; do_l2proto(c, depth, p, n, proto == 4 ? 0x0800 : 0x86dd); c->depth_guard--; } break;
	default: { const char *nm = proto == 2 ? "IGMP" : proto == 89 ? "OSPF" : proto == 112 ? "VRRP" : proto == 132 ? "SCTP" : "IP"; d->proto = PKP_OTHER; snprintf(d->info, sizeof d->info, "%s (protocol %d)", nm, proto); F(c, depth, p, (int)n, "", "", "%s（protocol %d）", nm, proto); }
	}
}

static void do_ip(Dc *c, int depth, const uint8_t *p, size_t n)
{
	PkDis *d = c->d;
	int ver = n ? p[0] >> 4 : 0;
	char a[48], b[48];
	if (ver == 4 && n >= 20) {
		int hl = (p[0] & 15) * 4; if (hl < 20 || (size_t)hl > n) { d->proto = PKP_IP; d->layers |= PL_IP; snprintf(d->info, sizeof d->info, "IPv4 (bad header length)"); return; }
		size_t tl = R16(p + 2); if (tl < (size_t)hl || tl > n) tl = n;
		int fl = R16(p + 6), off = (fl & 0x1fff) * 8;
		d->layers |= PL_IP; d->proto = PKP_IP; d->af = 4; memcpy(d->sip, p + 12, 4); memcpy(d->dip, p + 16, 4); d->ttl = p[8]; d->tos = p[1]; d->ipid = R16(p + 4); d->iplen = (uint16_t)tl; d->ipproto = p[9];
		d->frag = (fl & 0x2000 || off) ? 1 : 0;
		pk_ip_str(4, d->sip, a, sizeof a); pk_ip_str(4, d->dip, b, sizeof b);
		snprintf(d->info, sizeof d->info, "IPv4 protocol %d", p[9]);
		F(c, depth, p, hl, "ip", "", "Internet Protocol Version 4, Src: %s, Dst: %s", a, b);
		char fv[24];
		F(c, depth + 1, p, 1, "ip.version", "4", "Version: 4, Header Length: %d bytes", hl);
		snprintf(fv, sizeof fv, "%zu", tl); F(c, depth + 1, p + 2, 2, "ip.len", fv, "Total Length: %zu", tl);
		snprintf(fv, sizeof fv, "%u", d->ipid); F(c, depth + 1, p + 4, 2, "ip.id", fv, "Identification: 0x%04x (%u)", d->ipid, d->ipid);
		F(c, depth + 1, p + 6, 2, "ip.flags", "", "Flags: %s%s, Fragment Offset: %d", fl & 0x4000 ? "Don't fragment " : "", fl & 0x2000 ? "More fragments" : "", off);
		snprintf(fv, sizeof fv, "%u", d->ttl); F(c, depth + 1, p + 8, 1, "ip.ttl", fv, "Time to Live: %u", d->ttl);
		snprintf(fv, sizeof fv, "%u", p[9]); F(c, depth + 1, p + 9, 1, "ip.proto", fv, "Protocol: %u", p[9]);
		F(c, depth + 1, p + 12, 4, "ip.src", a, "Source Address: %s", a);
		F(c, depth + 1, p + 16, 4, "ip.dst", b, "Destination Address: %s", b);
		if (off) { snprintf(d->info, sizeof d->info, "Fragmented IP protocol (proto=%d, off=%d, ID=%04x)", p[9], off, d->ipid); return; }
		do_proto(c, depth, p[9], p + hl, tl - (size_t)hl);
	} else if (ver == 6 && n >= 40) {
		d->layers |= PL_IPV6; d->proto = PKP_IPV6; d->af = 6; memcpy(d->sip, p + 8, 16); memcpy(d->dip, p + 24, 16); d->ttl = p[7];
		pk_ip_str(6, d->sip, a, sizeof a); pk_ip_str(6, d->dip, b, sizeof b);
		size_t pl = R16(p + 4); if (pl + 40 > n) pl = n - 40;
		F(c, depth, p, 40, "ipv6", "", "Internet Protocol Version 6, Src: %s, Dst: %s", a, b);
		F(c, depth + 1, p + 8, 16, "ipv6.src", a, "Source Address: %s", a);
		F(c, depth + 1, p + 24, 16, "ipv6.dst", b, "Destination Address: %s", b);
		char fv[8]; snprintf(fv, sizeof fv, "%u", p[7]); F(c, depth + 1, p + 7, 1, "ipv6.hlim", fv, "Hop Limit: %u", p[7]);
		int nh = p[6]; size_t o = 40; d->iplen = (uint16_t)pl;
		for (int k = 0; k < 8 && (nh == 0 || nh == 43 || nh == 44 || nh == 60 || nh == 135); k++) {          /* 擴充標頭 */
			if (o + 8 > n) { snprintf(d->info, sizeof d->info, "IPv6 (truncated)"); return; }
			size_t el = nh == 44 ? 8 : ((size_t)p[o + 1] + 1) * 8;
			F(c, depth + 1, p + o, (int)el, "", "", "Extension header %d (%zu bytes)", nh, el);
			if (nh == 44) { d->frag = (R16(p + o + 2) & 0xfff9) ? 1 : 0; if (R16(p + o + 2) >> 3) { snprintf(d->info, sizeof d->info, "Fragmented IPv6 protocol"); d->ipproto = p[o]; return; } }
			nh = p[o]; o += el;
		}
		if (o > n) return;
		do_proto(c, depth, nh, p + o, n - o);
		if (!d->info[0]) snprintf(d->info, sizeof d->info, "IPv6 next header %d", nh);
	} else { d->proto = PKP_OTHER; snprintf(d->info, sizeof d->info, "Unknown IP version"); app_data(c, depth, p, n); }
}

static void do_arp(Dc *c, int depth, const uint8_t *p, size_t n)
{
	PkDis *d = c->d;
	if (n < 28) { d->proto = PKP_ARP; d->layers |= PL_ARP; snprintf(d->info, sizeof d->info, "ARP (truncated)"); return; }
	d->layers |= PL_ARP; d->proto = PKP_ARP; d->arp_op = R16(p + 6);
	memcpy(d->arp_sha, p + 8, 6); memcpy(d->arp_spa, p + 14, 4); memcpy(d->arp_tha, p + 18, 6); memcpy(d->arp_tpa, p + 24, 4);
	char ms[18]; pk_mac_str(d->arp_sha, ms, sizeof ms);
	if (d->arp_op == 1) {
		if (!memcmp(d->arp_spa, d->arp_tpa, 4)) snprintf(d->info, sizeof d->info, "Gratuitous ARP for %u.%u.%u.%u (Request)", p[24], p[25], p[26], p[27]);
		else snprintf(d->info, sizeof d->info, "Who has %u.%u.%u.%u? Tell %u.%u.%u.%u", p[24], p[25], p[26], p[27], p[14], p[15], p[16], p[17]);
	} else if (d->arp_op == 2) snprintf(d->info, sizeof d->info, "%u.%u.%u.%u is at %s", p[14], p[15], p[16], p[17], ms);
	else snprintf(d->info, sizeof d->info, "ARP opcode %u", d->arp_op);
	d->af = 4; memcpy(d->sip, d->arp_spa, 4); memcpy(d->dip, d->arp_tpa, 4);
	F(c, depth, p, 28, "arp", "", "Address Resolution Protocol (%s)", d->arp_op == 1 ? "request" : d->arp_op == 2 ? "reply" : "other");
	char fv[8]; snprintf(fv, sizeof fv, "%u", d->arp_op); F(c, depth + 1, p + 6, 2, "arp.opcode", fv, "Opcode: %u", d->arp_op);
	F(c, depth + 1, p + 8, 6, "arp.src.hw_mac", ms, "Sender MAC address: %s", ms);
	{ char a[20]; snprintf(a, sizeof a, "%u.%u.%u.%u", p[14], p[15], p[16], p[17]); F(c, depth + 1, p + 14, 4, "arp.src.proto_ipv4", a, "Sender IP address: %s", a); }
	pk_mac_str(d->arp_tha, ms, sizeof ms); F(c, depth + 1, p + 18, 6, "arp.dst.hw_mac", ms, "Target MAC address: %s", ms);
	{ char a[20]; snprintf(a, sizeof a, "%u.%u.%u.%u", p[24], p[25], p[26], p[27]); F(c, depth + 1, p + 24, 4, "arp.dst.proto_ipv4", a, "Target IP address: %s", a); }
}

static void do_lldp(Dc *c, int depth, const uint8_t *p, size_t n, int cdp)
{
	PkDis *d = c->d;
	d->layers |= cdp ? PL_CDP : PL_LLDP; d->proto = cdp ? PKP_CDP : PKP_LLDP;
	F(c, depth, p, (int)n, cdp ? "cdp" : "lldp", "", cdp ? "Cisco Discovery Protocol" : "Link Layer Discovery Protocol");
	size_t o = cdp ? 4 : 0;
	while (o + 2 <= n) {
		int t, l;
		if (cdp) { t = R16(p + o); l = R16(p + o + 2); if (l < 4 || o + (size_t)l > n) break; if (t == 1 || t == 3) { char s[64]; snprintf(s, sizeof s, "%.*s", l - 4 < 60 ? l - 4 : 60, p + o + 4); if (t == 1) snprintf(d->name, sizeof d->name, "%s", s); F(c, depth + 1, p + o, l, "", "", "%s: %s", t == 1 ? "Device ID" : "Port ID", s); } o += (size_t)l; }
		else {
			t = p[o] >> 1; l = (p[o] & 1) << 8 | p[o + 1]; if (o + 2 + (size_t)l > n) break;
			if (t == 0) break;
			if (t == 5 || t == 4 || t == 1 || t == 2) { char s[64]; int sk = t == 1 || t == 2 ? 1 : 0; snprintf(s, sizeof s, "%.*s", l - sk < 60 ? l - sk : 60, p + o + 2 + sk); if (t == 5) snprintf(d->name, sizeof d->name, "%s", s); F(c, depth + 1, p + o, l + 2, "", "", "%s: %s", t == 5 ? "System Name" : t == 4 ? "Port Description" : t == 1 ? "Chassis ID" : "Port ID", t >= 4 ? s : "…"); }
			o += 2 + (size_t)l;
		}
	}
	snprintf(d->info, sizeof d->info, "%s%s%s", cdp ? "CDP" : "LLDP", d->name[0] ? " " : "", d->name);
}

static void do_l2proto(Dc *c, int depth, const uint8_t *p, size_t n, uint16_t et)
{
	PkDis *d = c->d;
	if (et == 0 && n >= 14) {                                    /* 內層乙太網路（VXLAN、GRE bridging） */
		uint16_t t2 = R16(p + 12); F(c, depth, p, 14, "eth", "", "Ethernet II (inner)"); do_l2proto(c, depth + 1, p + 14, n - 14, t2); return;
	}
	if (et == 0x0800 || et == 0x86dd) {
		if (d->af) { PkDis save = *d; (void)save; /* 隧道內層：解到內層，列表仍顯示內層位址 */ }
		do_ip(c, depth, p, n);
	} else if (et == 0x0806) do_arp(c, depth, p, n);
	else if (et == 0x8100 || et == 0x88a8 || et == 0x9100) {
		if (n < 4) return;
		d->layers |= PL_VLAN; if (d->nvlan < 2) d->vlan[d->nvlan] = R16(p) & 0xfff; d->nvlan++;
		char fv[8]; snprintf(fv, sizeof fv, "%u", R16(p) & 0xfff);
		F(c, depth, p, 4, "vlan", "", "802.1Q Virtual LAN, PRI: %u, ID: %u", R16(p) >> 13, R16(p) & 0xfff);
		F(c, depth + 1, p, 2, "vlan.id", fv, "VLAN ID: %u", R16(p) & 0xfff);
		do_l2proto(c, depth, p + 4, n - 4, R16(p + 2));
	} else if (et == 0x88cc) do_lldp(c, depth, p, n, 0);
	else if (et == 0x8847 || et == 0x8848) { d->proto = PKP_OTHER; snprintf(d->info, sizeof d->info, "MPLS label %u", n >= 4 ? R32(p) >> 12 : 0); F(c, depth, p, n >= 4 ? 4 : (int)n, "", "", "MPLS"); if (n > 4) do_ip(c, depth, p + 4, n - 4); }
	else if (et == 0x8863 || et == 0x8864) { d->proto = PKP_OTHER; snprintf(d->info, sizeof d->info, "PPPoE %s", et == 0x8863 ? "Discovery" : "Session"); }
	else if (et <= 1500 && n >= 3) {                              /* 802.3 + LLC */
		if (p[0] == 0x42 && p[1] == 0x42 && n >= 7) {
			d->layers |= PL_STP; d->proto = PKP_STP; snprintf(d->info, sizeof d->info, "%s", n > 3 && p[6] == 0x80 ? "Topology Change Notification BPDU" : "Spanning Tree BPDU");
			F(c, depth, p, (int)n, "stp", "", "Spanning Tree Protocol");
		} else if (p[0] == 0xaa && p[1] == 0xaa && n >= 8 && !p[3] && !p[4] && p[5] == 0x0c && R16(p + 6) == 0x2000) do_lldp(c, depth, p + 8, n - 8, 1);
		else if (p[0] == 0xaa && p[1] == 0xaa && n > 8) do_l2proto(c, depth, p + 8, n - 8, R16(p + 6));
		else { d->proto = PKP_OTHER; snprintf(d->info, sizeof d->info, "IEEE 802.3 LLC (DSAP 0x%02x)", p[0]); }
	} else if (n) { d->proto = PKP_OTHER; snprintf(d->info, sizeof d->info, "EtherType 0x%04x", et); F(c, depth, p, (int)n, "", "", "EtherType 0x%04x", et); }
}

static void do_eth(Dc *c, const uint8_t *p, size_t n)
{
	PkDis *d = c->d;
	if (n < 14) { d->proto = PKP_ETH; snprintf(d->info, sizeof d->info, "Ethernet (truncated)"); return; }
	d->layers |= PL_ETH; d->proto = PKP_ETH; memcpy(d->dmac, p, 6); memcpy(d->smac, p + 6, 6); d->ethtype = R16(p + 12);
	char a[18], b[18]; pk_mac_str(d->smac, a, sizeof a); pk_mac_str(d->dmac, b, sizeof b);
	F(c, 0, p, 14, "eth", "", "Ethernet II, Src: %s, Dst: %s", a, b);
	F(c, 1, p, 6, "eth.dst", b, "Destination: %s%s", b, (p[0] & 1) ? (!memcmp(p, "\xff\xff\xff\xff\xff\xff", 6) ? " (Broadcast)" : " (Multicast)") : "");
	F(c, 1, p + 6, 6, "eth.src", a, "Source: %s", a);
	char fv[10]; snprintf(fv, sizeof fv, "0x%04x", d->ethtype);
	F(c, 1, p + 12, 2, "eth.type", fv, "Type: 0x%04x", d->ethtype);
	do_l2proto(c, 0, p + 14, n - 14, d->ethtype);
}

int pk_dissect(const PkReg *reg, const PkRec *r, const uint8_t *data, PkDis *d, PkTree *t)
{
	static const PkReg empty;
	memset(d, 0, sizeof *d);
	Dc c = { d, t, data, r->cap, reg ? reg : &empty, 0 };
	d->len = r->len; d->caplen = r->cap; d->ts = r->ts;
	if (t) {
		char ts[40]; pk_ts_str(r->ts, ts, sizeof ts);
		F(&c, 0, data, (int)r->cap, "frame", "", _("Frame：%u 位元組（%u 位元），擷取 %u 位元組，時間 %s"), r->len, r->len * 8, r->cap, ts);
		char fv[12]; snprintf(fv, sizeof fv, "%u", r->len); F(&c, 1, NULL, 0, "frame.len", fv, "Frame Length: %u bytes", r->len);
	}
	size_t n = r->cap;
	switch (r->link) {
	case PK_LT_ETH: do_eth(&c, data, n); break;
	case PK_LT_SLL: if (n >= 16) { F(&c, 0, data, 16, "sll", "", "Linux cooked capture v1"); do_l2proto(&c, 0, data + 16, n - 16, R16(data + 14)); } break;
	case PK_LT_SLL2: if (n >= 20) { F(&c, 0, data, 20, "sll", "", "Linux cooked capture v2"); do_l2proto(&c, 0, data + 20, n - 20, R16(data)); } break;
	case PK_LT_RAW: case PK_LT_IP: case PK_LT_RAW12: case PK_LT_IP6: do_ip(&c, 0, data, n); break;
	case PK_LT_LOOP: if (n > 4) do_ip(&c, 0, data + 4, n - 4); break;
	case 0: if (n > 4) do_ip(&c, 0, data + 4, n - 4); break;
	case PK_LT_RADIOTAP:
		if (n >= 8) {
			size_t rl = data[2] | data[3] << 8; if (rl > n) rl = n;
			d->layers2 |= PL2_80211; d->proto = PKP_80211;
			F(&c, 0, data, (int)rl, "radiotap", "", "Radiotap Header (%zu bytes)", rl);
			if (n >= rl + 24) {
				const uint8_t *w = data + rl; int type = (w[0] >> 2) & 3, st = w[0] >> 4;
				static const char *tn[] = { "Management", "Control", "Data", "Extension" };
				snprintf(d->info, sizeof d->info, "802.11 %s frame (subtype %d)", tn[type], st);
				memcpy(d->dmac, w + 4, 6); memcpy(d->smac, w + 10, 6);
				F(&c, 0, w, 24, "wlan", "", "IEEE 802.11 %s, subtype %d", tn[type], st);
				if (type == 2 && !(w[1] & 0x40)) {                  /* 未加密資料框：LLC/SNAP → 上層 */
					size_t hl = 24 + ((st & 8) ? 2 : 0) + (((w[1] & 3) == 3) ? 6 : 0);
					if (n >= rl + hl + 8 && w[hl] == 0xaa) do_l2proto(&c, 0, w + hl + 8, n - rl - hl - 8, R16(w + hl + 6));
				}
			}
		}
		break;
	default: d->proto = PKP_OTHER; snprintf(d->info, sizeof d->info, "Link type %d（不支援）", r->link);
	}
	if (!d->info[0]) snprintf(d->info, sizeof d->info, "%s", pk_proto_name(d->proto));
	return 0;
}
