/* SPDX-License-Identifier: GPL-3.0-or-later */
/* filter.c — 顯示過濾：Wireshark 風格語法的實用子集
 *
 * 欄位比較（== != > < >= <=、contains、matches）、and or not && || !、括號、in {…}、協定存在。
 * matches 只做萬用字元（* 與 ?，不分大小寫，線性時間），沒有正規表示式，所以不會有 ReDoS。
 * 限制：運算式長度 ≤ 1000、節點 ≤ 200、巢狀 ≤ 30 層、字串常值 ≤ 200 位元組。 */
#include "pk.h"
#include <ctype.h>

enum { T_INT, T_IP, T_STR, T_MAC, T_BOOL };
enum { O_EQ, O_NE, O_GT, O_LT, O_GE, O_LE, O_CONTAINS, O_MATCHES, O_IN, O_EXISTS };
#define LAY(n, bit) { n, T_BOOL, 0, bit, 0 }
#define LAY2(n, bit) { n, T_BOOL, 0, 0, bit }
typedef struct { const char *name; int type; int id; uint64_t l1, l2; } Fld;
enum { F_NONE, F_LEN, F_ETHADDR, F_ETHSRC, F_ETHDST, F_ETHTYPE, F_VLAN, F_ARPOP, F_IPADDR, F_IPSRC, F_IPDST, F_TTL, F_IPPROTO, F_IPLEN, F_IPID, F_V6ADDR, F_V6SRC, F_V6DST,
       F_TPORT, F_TSRC, F_TDST, F_TFLAGS, F_SYN, F_ACK, F_FIN, F_RST, F_PSH, F_TSEQ, F_TACK, F_TLEN, F_TWIN, F_UPORT, F_USRC, F_UDST, F_ULEN, F_ICT, F_ICC,
       F_DQN, F_DQT, F_DRESP, F_DRC, F_DID, F_HM, F_HU, F_HH, F_HS, F_HCT, F_TLHS, F_TLSNI, F_TLCT, F_TLVER, F_SM, F_SS, F_SCID, F_SFROM, F_STO, F_SCSEQ,
       F_RSSRC, F_RPT, F_RSEQ, F_RTS, F_RMK, F_RCP, F_ANYADDR, F_ANYPORT, F_DHCPT, F_TIME };
static const Fld FL[] = {
	{ "frame.len", T_INT, F_LEN }, { "frame.time_epoch", T_INT, F_TIME }, { "eth.addr", T_MAC, F_ETHADDR }, { "eth.src", T_MAC, F_ETHSRC }, { "eth.dst", T_MAC, F_ETHDST }, { "eth.type", T_INT, F_ETHTYPE }, { "vlan.id", T_INT, F_VLAN },
	{ "arp.opcode", T_INT, F_ARPOP }, { "ip.addr", T_IP, F_IPADDR }, { "ip.src", T_IP, F_IPSRC }, { "ip.dst", T_IP, F_IPDST }, { "ip.ttl", T_INT, F_TTL }, { "ip.proto", T_INT, F_IPPROTO }, { "ip.len", T_INT, F_IPLEN }, { "ip.id", T_INT, F_IPID },
	{ "ipv6.addr", T_IP, F_V6ADDR }, { "ipv6.src", T_IP, F_V6SRC }, { "ipv6.dst", T_IP, F_V6DST },
	{ "tcp.port", T_INT, F_TPORT }, { "tcp.srcport", T_INT, F_TSRC }, { "tcp.dstport", T_INT, F_TDST }, { "tcp.flags", T_INT, F_TFLAGS }, { "tcp.flags.syn", T_INT, F_SYN }, { "tcp.flags.ack", T_INT, F_ACK }, { "tcp.flags.fin", T_INT, F_FIN },
	{ "tcp.flags.reset", T_INT, F_RST }, { "tcp.flags.push", T_INT, F_PSH }, { "tcp.seq", T_INT, F_TSEQ }, { "tcp.ack", T_INT, F_TACK }, { "tcp.len", T_INT, F_TLEN }, { "tcp.window_size_value", T_INT, F_TWIN },
	{ "udp.port", T_INT, F_UPORT }, { "udp.srcport", T_INT, F_USRC }, { "udp.dstport", T_INT, F_UDST }, { "udp.length", T_INT, F_ULEN }, { "icmp.type", T_INT, F_ICT }, { "icmp.code", T_INT, F_ICC },
	{ "dns.qry.name", T_STR, F_DQN }, { "dns.qry.type", T_INT, F_DQT }, { "dns.flags.response", T_INT, F_DRESP }, { "dns.flags.rcode", T_INT, F_DRC }, { "dns.id", T_INT, F_DID },
	{ "http.request.method", T_STR, F_HM }, { "http.request.uri", T_STR, F_HU }, { "http.host", T_STR, F_HH }, { "http.response.code", T_INT, F_HS }, { "http.content_type", T_STR, F_HCT },
	{ "tls.handshake.type", T_INT, F_TLHS }, { "tls.handshake.extensions_server_name", T_STR, F_TLSNI }, { "tls.record.content_type", T_INT, F_TLCT }, { "tls.record.version", T_INT, F_TLVER },
	{ "sip.Method", T_STR, F_SM }, { "sip.Status-Code", T_INT, F_SS }, { "sip.Call-ID", T_STR, F_SCID }, { "sip.From", T_STR, F_SFROM }, { "sip.To", T_STR, F_STO }, { "sip.CSeq", T_STR, F_SCSEQ },
	{ "rtp.ssrc", T_INT, F_RSSRC }, { "rtp.p_type", T_INT, F_RPT }, { "rtp.seq", T_INT, F_RSEQ }, { "rtp.timestamp", T_INT, F_RTS }, { "rtp.marker", T_INT, F_RMK }, { "rtcp.pt", T_INT, F_RCP }, { "dhcp.type", T_INT, F_DHCPT },
	{ "ip.host", T_IP, F_ANYADDR }, { "port", T_INT, F_ANYPORT },
	LAY("eth", PL_ETH), LAY("vlan", PL_VLAN), LAY("arp", PL_ARP), LAY("ip", PL_IP), LAY("ipv6", PL_IPV6), LAY("icmp", PL_ICMP), LAY("icmpv6", PL_ICMP6), LAY("tcp", PL_TCP), LAY("udp", PL_UDP), LAY("dns", PL_DNS),
	LAY("http", PL_HTTP), LAY("tls", PL_TLS), LAY("ssl", PL_TLS), LAY("sip", PL_SIP), LAY("sdp", PL_SDP), LAY("rtp", PL_RTP), LAY("rtcp", PL_RTCP), LAY("dhcp", PL_DHCP), LAY("ntp", PL_NTP), LAY("snmp", PL_SNMP),
	LAY("mdns", PL_MDNS), LAY("ssdp", PL_SSDP), LAY("nbns", PL_NBNS), LAY("lldp", PL_LLDP), LAY("cdp", PL_CDP), LAY("stp", PL_STP), LAY("quic", PL_QUIC), LAY("wg", PL_WG), LAY("mqtt", PL_MQTT),
	LAY("syslog", PL_SYSLOG), LAY("esp", PL_ESP), LAY("ah", PL_AH), LAY("gre", PL_GRE), LAY2("vxlan", PL2_VXLAN), LAY2("dhcpv6", PL2_DHCP6), LAY2("llmnr", PL2_LLMNR), LAY2("srtp", PL2_SRTP), LAY2("data", PL2_DATA),
};
int pk_filter_nfields(void) { return (int)PK_LEN(FL); }
const char *pk_filter_field_name(int i, const char **kind) { if (kind) *kind = FL[i].type == T_BOOL ? "proto" : FL[i].type == T_STR ? "str" : FL[i].type == T_IP ? "ip" : FL[i].type == T_MAC ? "mac" : "int"; return FL[i].name; }

typedef struct { int kind; int op; const Fld *f; int64_t iv[16]; int niv; uint8_t ip[16][17]; int nip; int plen[16]; char sv[8][200]; int nsv; uint8_t mac[6]; int a, b; } Node;   /* kind: 0 比較 1 and 2 or 3 not */
struct PkFilter { Node n[200]; int nn, root; };

typedef struct { const char *s; int pos; PkFilter *f; char *err; size_t en; int errpos; int depth; } Ps;
static int fail(Ps *p, int pos, const char *fmt, ...)
{
	va_list ap; va_start(ap, fmt); vsnprintf(p->err, p->en, fmt, ap); va_end(ap);
	p->errpos = pos; return -1;
}
static void ws(Ps *p) { while (p->s[p->pos] == ' ' || p->s[p->pos] == '\t') p->pos++; }
static int word_ch(int c) { return isalnum(c) || c == '.' || c == '_' || c == '-' || c == ':' || c == '/'; }
static int newnode(Ps *p) { if (p->f->nn >= 200) { fail(p, p->pos, _("運算式太複雜（節點超過 200）")); return -1; } memset(&p->f->n[p->f->nn], 0, sizeof(Node)); return p->f->nn++; }

static int parse_or(Ps *p);
static int parse_value(Ps *p, Node *n)
{
	ws(p);
	int st = p->pos;
	if (p->s[p->pos] == '"') {
		p->pos++; char *o = n->sv[n->nsv]; int k = 0;
		while (p->s[p->pos] && p->s[p->pos] != '"') { if (k >= 199) return fail(p, st, _("字串常值太長（上限 200）")); if (p->s[p->pos] == '\\' && p->s[p->pos + 1]) p->pos++; o[k++] = p->s[p->pos++]; }
		if (p->s[p->pos] != '"') return fail(p, st, _("字串少了結尾的雙引號"));
		p->pos++; o[k] = 0; n->nsv++;
		if (n->f->type != T_STR) return fail(p, st, _("欄位 %s 不是文字，不能和字串比較"), n->f->name);
		return 0;
	}
	char w[80]; int k = 0;
	while (word_ch((unsigned char)p->s[p->pos]) && k < 78) w[k++] = p->s[p->pos++];
	w[k] = 0;
	if (!k) return fail(p, st, _("這裡需要一個值"));
	if (n->f->type == T_INT || n->f->type == T_BOOL) {
		char *e; long long v = strtoll(w, &e, 0);
		if (*e) { if (!strcmp(w, "true")) v = 1; else if (!strcmp(w, "false")) v = 0; else return fail(p, st, _("「%s」不是數字"), w); }
		n->iv[n->niv++] = v;
	} else if (n->f->type == T_IP) {
		int af = 4, plen = -1; char *sl = strchr(w, '/'); if (sl) { *sl = 0; plen = atoi(sl + 1); }
		uint8_t ip[16] = { 0 };
		unsigned a, b, c, d; char tail;
		if (sscanf(w, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) == 4 && a < 256 && b < 256 && c < 256 && d < 256) { ip[0] = (uint8_t)a; ip[1] = (uint8_t)b; ip[2] = (uint8_t)c; ip[3] = (uint8_t)d; if (plen < 0) plen = 32; if (plen > 32) return fail(p, st, _("遮罩長度不合法")); }
		else if (strchr(w, ':')) {
			af = 6; uint16_t g[8] = { 0 }; int ng = 0, dbl = -1; const char *q = w;
			while (*q && ng < 9) { if (q[0] == ':' && q[1] == ':') { dbl = ng; q += 2; if (!*q) break; continue; } if (*q == ':') q++; char *e; unsigned long v = strtoul(q, &e, 16); if (e == q || v > 0xffff) return fail(p, st, _("IPv6 位址格式錯誤")); if (ng < 8) g[ng] = (uint16_t)v; ng++; q = e; if (*q && *q != ':') return fail(p, st, _("IPv6 位址格式錯誤")); }
			if (ng > 8 || (dbl < 0 && ng != 8)) return fail(p, st, _("IPv6 位址格式錯誤"));
			uint16_t o[8] = { 0 }; int fill = 8 - ng;
			for (int i = 0, j = 0; i < ng; i++) { if (dbl >= 0 && i == dbl) j += fill; o[j++] = g[i]; }
			for (int i = 0; i < 8; i++) { ip[2 * i] = (uint8_t)(o[i] >> 8); ip[2 * i + 1] = (uint8_t)o[i]; }
			if (plen < 0) plen = 128; if (plen > 128) return fail(p, st, _("遮罩長度不合法"));
		} else return fail(p, st, _("「%s」不是 IP 位址"), w);
		if (n->nip >= 16) return fail(p, st, _("集合太大"));
		memcpy(n->ip[n->nip], ip, 16); n->ip[n->nip][16] = (uint8_t)af; n->plen[n->nip] = plen; n->nip++;
	} else if (n->f->type == T_MAC) {
		unsigned m[6]; char t;
		if (sscanf(w, "%x:%x:%x:%x:%x:%x%c", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5], &t) != 6) return fail(p, st, _("「%s」不是 MAC 位址"), w);
		for (int i = 0; i < 6; i++) n->mac[i] = (uint8_t)m[i];
	} else return fail(p, st, _("欄位 %s 是文字，要用雙引號"), n->f->name);
	return 0;
}
static int parse_primary(Ps *p)
{
	ws(p);
	if (p->depth > 30) return fail(p, p->pos, _("括號巢狀太深"));
	int st = p->pos;
	if (p->s[p->pos] == '(') {
		p->pos++; p->depth++;
		int r = parse_or(p); if (r < 0) return -1;
		ws(p); if (p->s[p->pos] != ')') return fail(p, p->pos, _("少了右括號 )"));
		p->pos++; p->depth--; return r;
	}
	if (p->s[p->pos] == '!' && p->s[p->pos + 1] != '=') {
		p->pos++; int in = newnode(p); if (in < 0) return -1; p->depth++;
		int a = parse_primary(p); if (a < 0) return -1; p->depth--;
		p->f->n[in].kind = 3; p->f->n[in].a = a; return in;
	}
	if (!strncasecmp(p->s + p->pos, "not", 3) && !word_ch((unsigned char)p->s[p->pos + 3])) {
		p->pos += 3; int in = newnode(p); if (in < 0) return -1; p->depth++;
		int a = parse_primary(p); if (a < 0) return -1; p->depth--;
		p->f->n[in].kind = 3; p->f->n[in].a = a; return in;
	}
	char w[80]; int k = 0;
	while (word_ch((unsigned char)p->s[p->pos]) && k < 78) w[k++] = p->s[p->pos++];
	w[k] = 0;
	if (!k) return fail(p, st, p->s[p->pos] ? _("這裡不能出現「%c」") : _("運算式不完整"), p->s[p->pos]);
	const Fld *f = NULL;
	for (size_t i = 0; i < PK_LEN(FL); i++) if (!strcmp(FL[i].name, w)) { f = &FL[i]; break; }
	if (!f) for (size_t i = 0; i < PK_LEN(FL); i++) if (!strcasecmp(FL[i].name, w)) { f = &FL[i]; break; }
	if (!f) return fail(p, st, _("不認得的欄位或協定「%s」"), w);
	int ni = newnode(p); if (ni < 0) return -1;
	Node *n = &p->f->n[ni]; n->f = f;
	ws(p);
	int os = p->pos;
	const char *s = p->s + p->pos; int op = -1;
	if (s[0] == '=' && s[1] == '=') { op = O_EQ; p->pos += 2; } else if (s[0] == '!' && s[1] == '=') { op = O_NE; p->pos += 2; }
	else if (s[0] == '>' && s[1] == '=') { op = O_GE; p->pos += 2; } else if (s[0] == '<' && s[1] == '=') { op = O_LE; p->pos += 2; }
	else if (s[0] == '>') { op = O_GT; p->pos++; } else if (s[0] == '<') { op = O_LT; p->pos++; }
	else if (!strncasecmp(s, "contains", 8) && !word_ch((unsigned char)s[8])) { op = O_CONTAINS; p->pos += 8; }
	else if (!strncasecmp(s, "matches", 7) && !word_ch((unsigned char)s[7])) { op = O_MATCHES; p->pos += 7; }
	else if (!strncasecmp(s, "in", 2) && !word_ch((unsigned char)s[2])) { op = O_IN; p->pos += 2; }
	else if (s[0] == '=' ) return fail(p, os, _("相等要用 ==（兩個等號）"));
	if (op < 0) {
		if (f->type != T_BOOL && 0) return -1;
		n->op = O_EXISTS; return ni;               /* 只寫欄位名稱：存在（協定）或有值 */
	}
	if (f->type == T_BOOL) return fail(p, st, _("協定 %s 不能做比較，只能單獨寫來表示「有這個協定」"), w);
	if ((op == O_CONTAINS || op == O_MATCHES) && f->type != T_STR) return fail(p, st, _("contains 與 matches 只能用在文字欄位"));
	if ((op == O_GT || op == O_LT || op == O_GE || op == O_LE) && f->type != T_INT) return fail(p, st, _("大於、小於只能用在數字欄位"));
	n->op = op;
	if (op == O_IN) {
		ws(p); if (p->s[p->pos] != '{') return fail(p, p->pos, _("in 後面要接 { 值 值 … }"));
		p->pos++;
		for (;;) {
			ws(p);
			if (p->s[p->pos] == '}') { p->pos++; break; }
			if (!p->s[p->pos]) return fail(p, p->pos, _("少了右大括號 }"));
			if (n->niv + n->nip + n->nsv >= 15) return fail(p, p->pos, _("集合太大（最多 15 個值）"));
			if (parse_value(p, n) < 0) return -1;
		}
		if (n->niv + n->nip + n->nsv == 0) return fail(p, p->pos, _("集合是空的"));
		return ni;
	}
	if (parse_value(p, n) < 0) return -1;
	return ni;
}
static int parse_and(Ps *p)
{
	int a = parse_primary(p); if (a < 0) return -1;
	for (;;) {
		ws(p);
		const char *s = p->s + p->pos;
		if ((s[0] == '&' && s[1] == '&') || (!strncasecmp(s, "and", 3) && !word_ch((unsigned char)s[3]))) {
			p->pos += s[0] == '&' ? 2 : 3;
			int b = parse_primary(p); if (b < 0) return -1;
			int in = newnode(p); if (in < 0) return -1;
			p->f->n[in].kind = 1; p->f->n[in].a = a; p->f->n[in].b = b; a = in;
		} else return a;
	}
}
static int parse_or(Ps *p)
{
	int a = parse_and(p); if (a < 0) return -1;
	for (;;) {
		ws(p);
		const char *s = p->s + p->pos;
		if ((s[0] == '|' && s[1] == '|') || (!strncasecmp(s, "or", 2) && !word_ch((unsigned char)s[2]))) {
			p->pos += s[0] == '|' ? 2 : 2;
			int b = parse_and(p); if (b < 0) return -1;
			int in = newnode(p); if (in < 0) return -1;
			p->f->n[in].kind = 2; p->f->n[in].a = a; p->f->n[in].b = b; a = in;
		} else return a;
	}
}
PkFilter *pk_filter_compile(const char *expr, char *err, size_t en, int *errpos)
{
	if (err) err[0] = 0;
	if (errpos) *errpos = 0;
	if (!expr) expr = "";
	while (*expr == ' ') expr++;
	if (!*expr) return NULL;
	char dummy[200]; if (!err) { err = dummy; en = sizeof dummy; }
	if (strlen(expr) > 1000) { snprintf(err, en, _("運算式太長（上限 1000 個字元）")); return NULL; }
	for (const char *q = expr; *q; q++) if ((unsigned char)*q < 32 && *q != '\t') { snprintf(err, en, _("含有不合法的控制字元")); return NULL; }
	PkFilter *f = calloc(1, sizeof *f);
	Ps p = { expr, 0, f, err, en, 0, 0 };
	int r = parse_or(&p);
	if (r >= 0) { ws(&p); if (p.s[p.pos]) { r = -1; fail(&p, p.pos, _("這裡多出了「%s」（缺少 and／or？）"), p.s + p.pos < expr + 20 + p.pos ? p.s + p.pos : ""); } }
	if (r < 0) { if (errpos) *errpos = p.errpos; free(f); return NULL; }
	f->root = r;
	return f;
}
void pk_filter_free(PkFilter *f) { free(f); }

static int glob(const char *p, const char *s)       /* 萬用字元，不分大小寫，迭代式（線性回溯上限固定） */
{
	const char *star = NULL, *ss = s;
	while (*s) {
		if (*p == '*') { star = p++; ss = s; }
		else if (*p == '?' || tolower((unsigned char)*p) == tolower((unsigned char)*s)) { p++; s++; }
		else if (star) { p = star + 1; s = ++ss; }
		else return 0;
	}
	while (*p == '*') p++;
	return !*p;
}
static int ipmatch(const Node *n, int af, const uint8_t *ip)
{
	for (int i = 0; i < n->nip; i++) {
		if (n->ip[i][16] != af) continue;
		int bits = n->plen[i], full = bits / 8, rem = bits % 8;
		if (memcmp(ip, n->ip[i], (size_t)full)) continue;
		if (rem && ((ip[full] ^ n->ip[i][full]) & (0xff << (8 - rem)))) continue;
		return 1;
	}
	return 0;
}
static int cmpi(int op, int64_t a, int64_t b) { switch (op) { case O_EQ: return a == b; case O_NE: return a != b; case O_GT: return a > b; case O_LT: return a < b; case O_GE: return a >= b; case O_LE: return a <= b; } return 0; }
static int cmps(int op, const char *a, const Node *n)
{
	for (int i = 0; i < n->nsv; i++) {
		int m = op == O_CONTAINS ? strstr(a, n->sv[i]) != NULL : op == O_MATCHES ? glob(n->sv[i], a) : !strcmp(a, n->sv[i]);
		if (m) return op != O_NE;
	}
	return op == O_NE;
}
static int eval_cmp(const Node *n, const PkDis *d)
{
	const Fld *f = n->f;
	if (f->type == T_BOOL) return ((d->layers & f->l1) || (d->layers2 & f->l2)) != 0;
	int op = n->op, id = f->id;
	if (f->type == T_INT) {
		int64_t v[2]; int nv = 1;
		switch (id) {
		case F_LEN: v[0] = d->len; break; case F_TIME: v[0] = (int64_t)(d->ts / 1000000000ull); break; case F_ETHTYPE: if (!(d->layers & PL_ETH)) return 0; v[0] = d->ethtype; break;
		case F_VLAN: if (!d->nvlan) return 0; v[0] = d->vlan[0]; if (d->nvlan > 1) { v[1] = d->vlan[1]; nv = 2; } break;
		case F_ARPOP: if (!(d->layers & PL_ARP)) return 0; v[0] = d->arp_op; break;
		case F_TTL: if (!(d->layers & (PL_IP | PL_IPV6))) return 0; v[0] = d->ttl; break; case F_IPPROTO: if (!(d->layers & PL_IP)) return 0; v[0] = d->ipproto; break;
		case F_IPLEN: if (!(d->layers & PL_IP)) return 0; v[0] = d->iplen; break; case F_IPID: if (!(d->layers & PL_IP)) return 0; v[0] = d->ipid; break;
		case F_TPORT: if (!(d->layers & PL_TCP)) return 0; v[0] = d->sport; v[1] = d->dport; nv = 2; break;
		case F_TSRC: if (!(d->layers & PL_TCP)) return 0; v[0] = d->sport; break; case F_TDST: if (!(d->layers & PL_TCP)) return 0; v[0] = d->dport; break;
		case F_UPORT: if (!(d->layers & PL_UDP)) return 0; v[0] = d->sport; v[1] = d->dport; nv = 2; break;
		case F_USRC: if (!(d->layers & PL_UDP)) return 0; v[0] = d->sport; break; case F_UDST: if (!(d->layers & PL_UDP)) return 0; v[0] = d->dport; break;
		case F_ANYPORT: if (!(d->layers & (PL_TCP | PL_UDP))) return 0; v[0] = d->sport; v[1] = d->dport; nv = 2; break;
		case F_TFLAGS: if (!(d->layers & PL_TCP)) return 0; v[0] = d->tflags; break;
		case F_SYN: if (!(d->layers & PL_TCP)) return 0; v[0] = !!(d->tflags & 2); break; case F_ACK: if (!(d->layers & PL_TCP)) return 0; v[0] = !!(d->tflags & 16); break;
		case F_FIN: if (!(d->layers & PL_TCP)) return 0; v[0] = d->tflags & 1; break; case F_RST: if (!(d->layers & PL_TCP)) return 0; v[0] = !!(d->tflags & 4); break; case F_PSH: if (!(d->layers & PL_TCP)) return 0; v[0] = !!(d->tflags & 8); break;
		case F_TSEQ: if (!(d->layers & PL_TCP)) return 0; v[0] = d->seq; break; case F_TACK: if (!(d->layers & PL_TCP)) return 0; v[0] = d->ack; break;
		case F_TLEN: if (!(d->layers & PL_TCP)) return 0; v[0] = d->tcplen; break; case F_TWIN: if (!(d->layers & PL_TCP)) return 0; v[0] = d->win; break;
		case F_ULEN: if (!(d->layers & PL_UDP)) return 0; v[0] = d->udplen; break;
		case F_ICT: if (!(d->layers & (PL_ICMP | PL_ICMP6))) return 0; v[0] = d->icmp_type; break; case F_ICC: if (!(d->layers & (PL_ICMP | PL_ICMP6))) return 0; v[0] = d->icmp_code; break;
		case F_DQT: if (!(d->layers & PL_DNS)) return 0; v[0] = d->dns_qtype; break; case F_DRESP: if (!(d->layers & PL_DNS)) return 0; v[0] = d->dns_resp; break;
		case F_DRC: if (!(d->layers & PL_DNS)) return 0; v[0] = d->dns_rcode; break; case F_DID: if (!(d->layers & PL_DNS)) return 0; v[0] = d->dns_id; break;
		case F_HS: if (!d->http_status) return 0; v[0] = d->http_status; break;
		case F_TLHS: if (!(d->layers & PL_TLS) || d->tls_type != 0x16) return 0; v[0] = d->tls_hs; break;
		case F_TLCT: if (!(d->layers & PL_TLS)) return 0; v[0] = d->tls_type; break; case F_TLVER: if (!(d->layers & PL_TLS)) return 0; v[0] = d->tls_ver; break;
		case F_SS: if (!d->sip_status) return 0; v[0] = d->sip_status; break;
		case F_RSSRC: if (!(d->layers & PL_RTP)) return 0; v[0] = d->rtp_ssrc; break; case F_RPT: if (!(d->layers & PL_RTP)) return 0; v[0] = d->rtp_pt; break;
		case F_RSEQ: if (!(d->layers & PL_RTP)) return 0; v[0] = d->rtp_seq; break; case F_RTS: if (!(d->layers & PL_RTP)) return 0; v[0] = d->rtp_ts; break; case F_RMK: if (!(d->layers & PL_RTP)) return 0; v[0] = d->rtp_marker; break;
		case F_RCP: if (!(d->layers & PL_RTCP)) return 0; v[0] = d->rtcp_pt; break; case F_DHCPT: if (!(d->layers & PL_DHCP)) return 0; v[0] = d->dhcp_type; break;
		default: return 0;
		}
		if (op == O_EXISTS) return 1;
		int any = 0;
		for (int i = 0; i < nv; i++) for (int j = 0; j < n->niv; j++) {
			int o = op == O_IN ? O_EQ : op == O_NE && nv == 2 ? O_EQ : op;
			if (cmpi(o, v[i], n->iv[j])) any = 1;
		}
		return op == O_NE && nv == 2 ? !any : any;
	}
	if (f->type == T_STR) {
		const char *s;
		switch (id) {
		case F_DQN: s = d->dns_qname; break; case F_HM: s = d->http_method; break; case F_HU: s = d->http_uri; break; case F_HH: s = d->http_host; break; case F_HCT: s = d->http_ctype; break;
		case F_TLSNI: s = d->tls_sni; break; case F_SM: s = d->sip_method; break; case F_SCID: s = d->sip_callid; break; case F_SFROM: s = d->sip_from; break; case F_STO: s = d->sip_to; break; case F_SCSEQ: s = d->sip_cseq; break;
		default: return 0;
		}
		if (!*s) return 0;
		if (op == O_EXISTS) return 1;
		return cmps(op == O_IN ? O_EQ : op, s, n);
	}
	if (f->type == T_MAC) {
		if (!(d->layers & PL_ETH)) return 0;
		if (op == O_EXISTS) return 1;
		int m = (id != F_ETHDST && !memcmp(d->smac, n->mac, 6)) || (id != F_ETHSRC && !memcmp(d->dmac, n->mac, 6));
		return op == O_NE ? !m : m;
	}
	if (f->type == T_IP) {
		if (!d->af) return 0;
		int af = d->af;
		if ((id == F_V6ADDR || id == F_V6SRC || id == F_V6DST) && !(d->layers & PL_IPV6)) return 0;
		if ((id == F_IPADDR || id == F_IPSRC || id == F_IPDST) && !(d->layers & PL_IP)) return 0;
		if (op == O_EXISTS) return 1;
		int m = 0;
		if (id == F_IPSRC || id == F_V6SRC) m = ipmatch(n, af, d->sip);
		else if (id == F_IPDST || id == F_V6DST) m = ipmatch(n, af, d->dip);
		else m = ipmatch(n, af, d->sip) || ipmatch(n, af, d->dip);
		return op == O_NE ? !m : m;
	}
	return 0;
}
static int ev(const PkFilter *f, int i, const PkDis *d)
{
	const Node *n = &f->n[i];
	switch (n->kind) {
	case 0: return eval_cmp(n, d);
	case 1: return ev(f, n->a, d) && ev(f, n->b, d);
	case 2: return ev(f, n->a, d) || ev(f, n->b, d);
	default: return !ev(f, n->a, d);
	}
}
int pk_filter_eval(const PkFilter *f, const PkDis *d) { return f ? ev(f, f->root, d) : 1; }
