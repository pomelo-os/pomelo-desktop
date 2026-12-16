/* SPDX-License-Identifier: GPL-3.0-or-later */
/* analyze.c — 兩段式分析：第一段登記 SIP／SDP 與 RTP 候選串流，第二段統計（對話、端點、協定階層、
 * TCP 專家資訊、RTP 串流品質、SIP 呼叫）。可增量執行（擷取中只處理新封包）。 */
#include "pk.h"
#include <math.h>
#include <ctype.h>

typedef struct { uint32_t next, hi, last_seq_seen, gap_lo, gap_hi; int have, dupcnt, win, wscale, hasgap; uint32_t dup_ack, last_ack; int ack_seen; uint64_t last_t; uint8_t synack_seen; } TDir;
typedef struct { TDir d[2]; uint32_t syn_pkt; int has_syn, reply, marked; uint64_t syn_t; } TSt;
typedef struct { uint8_t af; uint8_t ip[2][16]; uint16_t port[2]; uint32_t ssrc; uint16_t last_seq; int n, good, confirmed; } Cand;
typedef struct { Cand *c; int n, cap; int *h; int hcap; } CandTab;

void pk_an_init(PkAn *a) { memset(a, 0, sizeof *a); a->mos_warn = 4.0; a->mos_bad = 3.6; }
void pk_an_free(PkAn *a)
{
	free(a->meta); pk_reg_free(&a->reg); free(a->conv); free(a->chash); free(a->end); free(a->ehash); free(a->ex);
	for (int i = 0; i < a->nrtp; i++) { PkRtp *r = a->rtp[i]; free(r->pkts); free(r->ts_jit); free(r->ts_delta); free(r->ts_loss); free(r); }
	free(a->rtp);
	for (int i = 0; i < a->ncall; i++) free(a->call[i].msg);
	free(a->call);
	free(a->tcp); free(a->arp);
	if (a->cand) { CandTab *t = a->cand; free(t->c); free(t->h); free(t); }
	memset(a, 0, sizeof *a);
}
const char *pk_expert_name(int bit)
{
	switch (bit) { case EX_RETRANS: return _("TCP 重傳"); case EX_FAST: return _("TCP 快速重傳"); case EX_DUPACK: return _("TCP 重複 ACK"); case EX_ZEROWIN: return _("TCP 零視窗");
	case EX_WINFULL: return _("TCP 視窗已滿"); case EX_OOO: return _("TCP 亂序"); case EX_RST: return _("TCP 重設（RST）"); case EX_SYNFAIL: return _("TCP 連線建立失敗（SYN 無回應）"); case EX_KEEPALIVE: return _("TCP Keep-Alive");
	case EX_DNSERR: return _("DNS 錯誤回應"); case EX_HTTPERR: return _("HTTP 錯誤回應"); case EX_ICMPERR: return _("ICMP 錯誤"); case EX_RTPLOSS: return _("RTP 封包遺失"); case EX_SIPERR: return _("SIP 錯誤回應");
	case EX_ARPDUP: return _("ARP 位址可能重複"); case EX_TLSALERT: return _("TLS 警告"); }
	return "?";
}
static void add_expert(PkAn *a, uint32_t pkt, int bit, const char *extra)
{
	if (a->nex >= 200000) return;
	if (a->nex == a->capex) { a->capex = a->capex ? a->capex * 2 : 256; a->ex = realloc(a->ex, (size_t)a->capex * sizeof *a->ex); }
	PkExpert *e = &a->ex[a->nex++]; e->pkt = pkt; e->ex = (uint16_t)bit;
	snprintf(e->text, sizeof e->text, "%s%s%s", pk_expert_name(bit), extra && *extra ? "：" : "", extra ? extra : "");
	for (int i = 0; i < 16; i++) if (bit == (1 << i)) a->ex_counts[i]++;
}

static uint32_t hkey(const uint8_t *ip, int af) { uint32_t h = 2166136261u; for (int i = 0; i < (af == 4 ? 4 : 16); i++) h = (h ^ ip[i]) * 16777619u; return h; }
static int is_priv4(const uint8_t *ip) { return ip[0] == 10 || (ip[0] == 172 && ip[1] >= 16 && ip[1] < 32) || (ip[0] == 192 && ip[1] == 168) || (ip[0] == 169 && ip[1] == 254) || ip[0] == 127; }

/* ---------------------------------------------------------------- 對話與端點 */
static uint32_t chash_of(const PkDis *d)
{
	uint32_t x = hkey(d->sip, d->af), y = hkey(d->dip, d->af);
	return (x ^ y) * 2654435761u ^ ((uint32_t)(d->sport ^ d->dport) << 8) ^ d->ipproto;
}
static int conv_get(PkAn *a, const PkDis *d, int *dir)
{
	int al = d->af == 4 ? 4 : 16;
	uint32_t h = chash_of(d);
	if (a->nconv * 2 >= a->chcap) {
		int nc = a->chcap ? a->chcap * 2 : 1024; free(a->chash); a->chash = calloc((size_t)nc, sizeof(int)); a->chcap = nc;
		for (int i = 0; i < a->nconv; i++) { PkConv *c = &a->conv[i]; PkDis t; memset(&t, 0, sizeof t); memcpy(t.sip, c->a, 16); memcpy(t.dip, c->b, 16); t.af = c->af; t.sport = c->pa; t.dport = c->pb; t.ipproto = (uint8_t)c->proto;
			uint32_t hh = chash_of(&t) & (uint32_t)(nc - 1); while (a->chash[hh]) hh = (hh + 1) & (uint32_t)(nc - 1); a->chash[hh] = i + 1; }
	}
	for (uint32_t k = h & (uint32_t)(a->chcap - 1);; k = (k + 1) & (uint32_t)(a->chcap - 1)) {
		int i = a->chash[k];
		if (!i) break;
		PkConv *c = &a->conv[i - 1];
		if (c->af != d->af || c->proto != d->ipproto) continue;
		if (!memcmp(c->a, d->sip, (size_t)al) && !memcmp(c->b, d->dip, (size_t)al) && c->pa == d->sport && c->pb == d->dport) { *dir = 0; return i - 1; }
		if (!memcmp(c->a, d->dip, (size_t)al) && !memcmp(c->b, d->sip, (size_t)al) && c->pa == d->dport && c->pb == d->sport) { *dir = 1; return i - 1; }
	}
	if (a->nconv >= 4000000) return -1;
	if (a->nconv == a->capconv) {
		a->capconv = a->capconv ? a->capconv * 2 : 1024;
		a->conv = realloc(a->conv, (size_t)a->capconv * sizeof *a->conv); a->tcp = realloc(a->tcp, (size_t)a->capconv * sizeof(TSt));
	}
	PkConv *c = &a->conv[a->nconv]; memset(c, 0, sizeof *c); memset((TSt *)a->tcp + a->nconv, 0, sizeof(TSt));
	c->af = (uint8_t)d->af; memcpy(c->a, d->sip, 16); memcpy(c->b, d->dip, 16); c->pa = d->sport; c->pb = d->dport; c->proto = d->ipproto; c->id = (uint32_t)a->nconv; c->t0 = d->ts; c->rtt = -1;
	uint32_t k = h & (uint32_t)(a->chcap - 1);
	while (a->chash[k]) k = (k + 1) & (uint32_t)(a->chcap - 1);
	a->chash[k] = ++a->nconv;
	*dir = 0; return a->nconv - 1;
}
static void end_add(PkAn *a, int af, const uint8_t *ip, int tx, uint32_t len)
{
	int al = af == 4 ? 4 : 16;
	uint32_t h = hkey(ip, af);
	if (a->nend * 2 >= a->ehcap) {
		int nc = a->ehcap ? a->ehcap * 2 : 1024; free(a->ehash); a->ehash = calloc((size_t)nc, sizeof(int)); a->ehcap = nc;
		for (int i = 0; i < a->nend; i++) { uint32_t hh = hkey(a->end[i].a, a->end[i].af) & (uint32_t)(nc - 1); while (a->ehash[hh]) hh = (hh + 1) & (uint32_t)(nc - 1); a->ehash[hh] = i + 1; }
	}
	for (uint32_t k = h & (uint32_t)(a->ehcap - 1);; k = (k + 1) & (uint32_t)(a->ehcap - 1)) {
		int i = a->ehash[k];
		if (!i) {
			if (a->nend >= 2000000) return;
			if (a->nend == a->capend) { a->capend = a->capend ? a->capend * 2 : 512; a->end = realloc(a->end, (size_t)a->capend * sizeof *a->end); }
			PkEnd *e = &a->end[a->nend]; memset(e, 0, sizeof *e); e->af = (uint8_t)af; memcpy(e->a, ip, (size_t)al);
			a->ehash[k] = ++a->nend; i = a->nend;
		}
		PkEnd *e = &a->end[i - 1];
		if (e->af == af && !memcmp(e->a, ip, (size_t)al)) { if (tx) { e->txp++; e->txb += len; } else { e->rxp++; e->rxb += len; } return; }
	}
}

/* ---------------------------------------------------------------- RTP 候選（啟發式） */
static void cand_see(PkAn *a, const PkDis *d)
{
	if (!a->cand) a->cand = calloc(1, sizeof(CandTab));
	CandTab *t = a->cand;
	const uint8_t *p = d->l4; uint32_t n = d->l4len;
	if (!pk_rtp_plausible(p, n, NULL)) return;
	uint32_t ssrc = (uint32_t)p[8] << 24 | p[9] << 16 | p[10] << 8 | p[11]; uint16_t seq = (uint16_t)(p[2] << 8 | p[3]);
	uint32_t h = (chash_of(d) ^ ssrc) * 2654435761u;
	if (t->n * 2 >= t->hcap) {
		int nc = t->hcap ? t->hcap * 2 : 256; free(t->h); t->h = calloc((size_t)nc, sizeof(int)); t->hcap = nc;
		for (int i = 0; i < t->n; i++) { PkDis x; memset(&x, 0, sizeof x); x.af = t->c[i].af; memcpy(x.sip, t->c[i].ip[0], 16); memcpy(x.dip, t->c[i].ip[1], 16); x.sport = t->c[i].port[0]; x.dport = t->c[i].port[1]; x.ipproto = 17;
			uint32_t hh = ((chash_of(&x) ^ t->c[i].ssrc) * 2654435761u) & (uint32_t)(nc - 1); while (t->h[hh]) hh = (hh + 1) & (uint32_t)(nc - 1); t->h[hh] = i + 1; }
	}
	int al = d->af == 4 ? 4 : 16;
	for (uint32_t k = h & (uint32_t)(t->hcap - 1);; k = (k + 1) & (uint32_t)(t->hcap - 1)) {
		int i = t->h[k];
		if (!i) {
			if (t->n >= 200000) return;
			if (t->n == t->cap) { t->cap = t->cap ? t->cap * 2 : 256; t->c = realloc(t->c, (size_t)t->cap * sizeof(Cand)); }
			Cand *c = &t->c[t->n]; memset(c, 0, sizeof *c); c->af = (uint8_t)d->af; memcpy(c->ip[0], d->sip, 16); memcpy(c->ip[1], d->dip, 16); c->port[0] = d->sport; c->port[1] = d->dport; c->ssrc = ssrc; c->last_seq = seq; c->n = 1;
			t->h[k] = ++t->n; return;
		}
		Cand *c = &t->c[i - 1];
		if (c->ssrc == ssrc && c->af == d->af && c->port[0] == d->sport && c->port[1] == d->dport && !memcmp(c->ip[0], d->sip, (size_t)al) && !memcmp(c->ip[1], d->dip, (size_t)al)) {
			uint16_t dl = (uint16_t)(seq - c->last_seq);
			c->n++; if (dl >= 1 && dl <= 3) c->good++;
			c->last_seq = seq;
			if (!c->confirmed && c->n >= 5 && c->good * 10 >= (c->n - 1) * 7) {
				c->confirmed = 1;
				PkEp *e = pk_reg_add(&a->reg, d->af, d->sip, d->sport, 1); e->heur = 1;
				e = pk_reg_add(&a->reg, d->af, d->sip, (uint16_t)(d->sport + 1), 2); e->heur = 1;
				e = pk_reg_add(&a->reg, d->af, d->dip, d->dport, 1); if (!e->from_sdp) e->heur = 1;
				e = pk_reg_add(&a->reg, d->af, d->dip, (uint16_t)(d->dport + 1), 2); if (!e->from_sdp) e->heur = 1;
			}
			return;
		}
	}
}

/* ---------------------------------------------------------------- SDP 與 SIP 呼叫 */
static int parse_ip_text(const char *s, int *af, uint8_t *ip)
{
	unsigned x[4]; char t;
	memset(ip, 0, 16);
	if (sscanf(s, "%u.%u.%u.%u%c", &x[0], &x[1], &x[2], &x[3], &t) >= 4 && x[0] < 256 && x[1] < 256 && x[2] < 256 && x[3] < 256) { *af = 4; for (int i = 0; i < 4; i++) ip[i] = (uint8_t)x[i]; return 0; }
	return -1;
}
int pk_sdp_parse(const char *body, size_t n, PkCall *c, int who)
{
	int af = 0; uint8_t cip[16] = { 0 }; int have_c = 0;
	char line[200]; int cur = -1;
	for (size_t i = 0; i < n;) {
		size_t s = i; while (i < n && body[i] != '\n') i++;
		size_t l = i - s; if (l && body[s + l - 1] == '\r') l--;
		i++;
		if (l < 3 || l >= sizeof line) continue;
		memcpy(line, body + s, l); line[l] = 0;
		if (!strncmp(line, "c=IN IP4 ", 9) || !strncmp(line, "c=IN IP6 ", 9)) {
			char *sl = strchr(line + 9, '/'); if (sl) *sl = 0;
			if (!parse_ip_text(line + 9, &af, cip)) { have_c = 1; if (cur >= 0 && c->sdp[cur].who == who) { c->sdp[cur].af = af; memcpy(c->sdp[cur].ip, cip, 16); } }
		} else if (!strncmp(line, "m=", 2)) {
			char media[16], proto[24]; unsigned port; int off = 0;
			if (sscanf(line + 2, "%15s %u %23s %n", media, &port, proto, &off) >= 3 && c->sdp_n < 4 && (!strcmp(media, "audio") || !strcmp(media, "video"))) {
				cur = c->sdp_n++;
				memset(&c->sdp[cur], 0, sizeof c->sdp[cur]);
				snprintf(c->sdp[cur].media, sizeof c->sdp[cur].media, "%s", media);
				c->sdp[cur].who = who; c->sdp[cur].port = (uint16_t)port; c->sdp[cur].af = af; memcpy(c->sdp[cur].ip, cip, 16);
				if (!have_c) c->sdp[cur].af = 0;
				snprintf(c->sdp[cur].pts, sizeof c->sdp[cur].pts, "%s", line + 2 + off);
				if (strstr(proto, "SAVP")) c->has_secure = 1;
				c->sdp[cur].sendrecv = 3;
				if (strstr(proto, "SAVP")) c->sdp[cur].ptime = -1;      /* 暫借：-1 表示加密 */
			} else cur = -1;
		} else if (cur >= 0 && !strncmp(line, "a=ptime:", 8)) { if (c->sdp[cur].ptime >= 0) c->sdp[cur].ptime = atoi(line + 8); }
		else if (cur >= 0 && !strcmp(line, "a=sendonly")) c->sdp[cur].sendrecv = 1;
		else if (cur >= 0 && !strcmp(line, "a=recvonly")) c->sdp[cur].sendrecv = 2;
		else if (cur >= 0 && !strcmp(line, "a=inactive")) c->sdp[cur].sendrecv = 0;
	}
	/* c= 在 m= 之前（會話層）時，上面的 m= 已帶入 cip；若 c= 出現在 m= 之後，也已回填 */
	for (int k = 0; k < c->sdp_n; k++) if (!c->sdp[k].af && have_c && c->sdp[k].who == who) { c->sdp[k].af = af; memcpy(c->sdp[k].ip, cip, 16); }
	return 0;
}
static void sdp_register(PkAn *a, const char *body, size_t n, const PkCall *c, int first_new)
{
	for (int k = first_new; k < c->sdp_n; k++) {
		if (!c->sdp[k].af || !c->sdp[k].port) continue;
		int secure = c->has_secure || c->sdp[k].ptime < 0;
		PkEp *e = pk_reg_add(&a->reg, c->sdp[k].af, c->sdp[k].ip, c->sdp[k].port, 1);
		e->from_sdp |= 1 | (secure ? 2 : 0); e->heur = 0;
		PkEp *r = pk_reg_add(&a->reg, c->sdp[k].af, c->sdp[k].ip, (uint16_t)(c->sdp[k].port + 1), 2); r->from_sdp |= 1;
		/* rtpmap */
		for (size_t i = 0; i < n;) {
			size_t s = i; while (i < n && body[i] != '\n') i++;
			size_t l = i - s; i++;
			if (l > 14 && !strncmp(body + s, "a=rtpmap:", 9)) {
				char ln[120]; snprintf(ln, sizeof ln, "%.*s", (int)(l < 119 ? l : 119), body + s);
				int pt; char nm[24]; unsigned rate = 8000;
				if (sscanf(ln + 9, "%d %23[^/]/%u", &pt, nm, &rate) >= 2 && e->npt < 10 && pt >= 0 && pt < 128) {
					int dup = 0; for (int q = 0; q < e->npt; q++) if (e->map[q].pt == pt) dup = 1;
					if (!dup) { e->map[e->npt].pt = (uint8_t)pt; snprintf(e->map[e->npt].name, sizeof e->map[e->npt].name, "%s", nm); e->map[e->npt].rate = rate; e->npt++; }
				}
			}
		}
	}
}
uint64_t pk_call_end(const PkAn *a, const PkCall *c)
{
	if (c->t1) return c->t1;
	uint64_t e = c->t0;
	for (int i = 0; i < c->nmsg; i++) if (c->msg[i].t > e) e = c->msg[i].t;
	for (int i = 0; i < c->nrtp; i++) if (a->rtp[c->rtp[i]]->t1 > e) e = a->rtp[c->rtp[i]]->t1;
	return e;
}
const char *pk_call_state_name(int s)
{
	switch (s) { case 1: return _("成功"); case 2: return _("忙線"); case 3: return _("拒絕"); case 4: return _("取消"); case 5: return _("無應答"); case 6: return _("進行中"); case 7: return _("失敗"); }
	return _("進行中");
}
static PkCall *call_get(PkAn *a, const char *id, int create)
{
	for (int i = 0; i < a->ncall; i++) if (!strcmp(a->call[i].callid, id)) return &a->call[i];
	if (!create || a->ncall >= 100000) return NULL;
	if (a->ncall == a->capcall) { a->capcall = a->capcall ? a->capcall * 2 : 32; a->call = realloc(a->call, (size_t)a->capcall * sizeof *a->call); }
	PkCall *c = &a->call[a->ncall]; memset(c, 0, sizeof *c); c->id = a->ncall++;
	snprintf(c->callid, sizeof c->callid, "%s", id);
	return c;
}
static void call_msg(PkCall *c, const PkDis *d, uint32_t pkt, int is_req)
{
	if (c->nmsg >= 400) return;
	if (c->nmsg == c->capmsg) { c->capmsg = c->capmsg ? c->capmsg * 2 : 16; c->msg = realloc(c->msg, (size_t)c->capmsg * sizeof *c->msg); }
	PkSipMsg *m = &c->msg[c->nmsg++]; memset(m, 0, sizeof *m);
	m->t = d->ts; m->pkt = pkt; m->kind = is_req;
	if (is_req) snprintf(m->text, sizeof m->text, "%s", d->sip_method); else snprintf(m->text, sizeof m->text, "%d %s", d->sip_status, pk_sip_reason(d->sip_status));
	char ip[48]; pk_ip_str(d->af, d->sip, ip, sizeof ip); snprintf(m->from, sizeof m->from, "%s:%u", ip, d->sport);
	pk_ip_str(d->af, d->dip, ip, sizeof ip); snprintf(m->to, sizeof m->to, "%s:%u", ip, d->dport);
	m->dir = c->af && !memcmp(c->caller, d->sip, d->af == 4 ? 4 : 16) ? 0 : 1;
}
static void sip_see(PkAn *a, const PkDis *d, uint32_t pkt)
{
	if (!d->sip_callid[0]) return;
	int is_req = d->sip_method[0] != 0;
	PkCall *c = call_get(a, d->sip_callid, is_req && !strcmp(d->sip_method, "INVITE"));
	if (!c) return;
	if (!c->t0) {
		c->t0 = d->ts; c->af = d->af; memcpy(c->caller, d->sip, 16); memcpy(c->callee, d->dip, 16); c->sipport = d->dport;
		snprintf(c->from, sizeof c->from, "%s", d->sip_from); snprintf(c->to, sizeof c->to, "%s", d->sip_to);
	}
	call_msg(c, d, pkt, is_req);
	int inv_resp = strstr(d->sip_cseq, "INVITE") != NULL;
	if (is_req) {
		if (!strcmp(d->sip_method, "BYE") && c->t_ans) { c->t1 = d->ts; c->state = 1; }
		else if (!strcmp(d->sip_method, "CANCEL")) { c->state = 4; c->t1 = d->ts; }
	} else if (inv_resp) {
		int code = d->sip_status;
		if (code >= 200 && code < 300) { if (!c->t_ans) c->t_ans = d->ts; if (c->state != 1) c->state = 6; }
		else if (code >= 300 && !c->t_ans) {
			c->final_code = code; c->t1 = d->ts;
			if (c->state != 4) c->state = code == 486 || code == 600 ? 2 : code == 487 ? 4 : (code == 401 || code == 407) ? 3 : code >= 400 ? 3 : 7;
		}
	}
	if (d->sip_body && (d->layers & PL_SDP)) {
		int who = !memcmp(c->caller, d->sip, d->af == 4 ? 4 : 16) ? 0 : 1;
		int before = c->sdp_n;
		char *b = malloc(d->sip_bodylen + 1); memcpy(b, d->sip_body, d->sip_bodylen); b[d->sip_bodylen] = 0;
		pk_sdp_parse(b, d->sip_bodylen, c, who);
		sdp_register(a, b, d->sip_bodylen, c, before);
		free(b);
	}
}

/* ---------------------------------------------------------------- RTP 串流統計 */
static const struct { const char *n; double ie, bpl; } CODECS[] = { { "PCMU", 0, 25.1 }, { "PCMA", 0, 25.1 }, { "G722", 13, 25.1 }, { "G729", 11, 19 }, { "GSM", 20, 10 }, { "G723", 15, 16.1 }, { "OPUS", 10, 20 }, { "AMR", 5, 12 }, { "ILBC", 11, 32 }, { "L16", 0, 25.1 } };
double pk_mos(double loss_pct, double jitter_ms, const char *codec, double *rf)
{
	double ie = 5, bpl = 10;
	for (size_t i = 0; i < PK_LEN(CODECS); i++) if (codec && !strcasecmp(codec, CODECS[i].n)) { ie = CODECS[i].ie; bpl = CODECS[i].bpl; }
	double ta = 40 + 2 * jitter_ms;                          /* 假設單向延遲：編碼與網路 40 ms ＋ 兩倍抖動（抖動緩衝） */
	double id = 0.024 * ta + (ta > 177.3 ? 0.11 * (ta - 177.3) : 0);
	double ieff = ie + (95 - ie) * loss_pct / (loss_pct + bpl);
	double r = 93.2 - id - ieff;
	if (r < 0) r = 0;
	if (r > 100) r = 100;
	if (rf) *rf = r;
	double mos = r <= 0 ? 1 : 1 + 0.035 * r + r * (r - 60) * (100 - r) * 7e-6;
	return mos < 1 ? 1 : mos > 4.5 ? 4.5 : mos;
}
PkRtp *pk_rtp_by_id(PkAn *a, int id) { return id >= 0 && id < a->nrtp ? a->rtp[id] : NULL; }
typedef struct { uint8_t seen[8192]; uint32_t cycles_base; } RtpX;
static void rtp_bin(PkRtp *s, uint64_t t)
{
	int b = (int)((t - s->t0) / 100000000ull); if (b > 36000) b = 36000;
	if (b >= s->nbin) {
		int nb = b + 64; s->ts_jit = realloc(s->ts_jit, (size_t)nb * sizeof(float)); s->ts_delta = realloc(s->ts_delta, (size_t)nb * sizeof(float)); s->ts_loss = realloc(s->ts_loss, (size_t)nb * sizeof(uint16_t));
		memset(s->ts_jit + s->nbin, 0, (size_t)(nb - s->nbin) * sizeof(float)); memset(s->ts_delta + s->nbin, 0, (size_t)(nb - s->nbin) * sizeof(float)); memset(s->ts_loss + s->nbin, 0, (size_t)(nb - s->nbin) * sizeof(uint16_t));
		s->nbin = nb;
	}
}
static PkRtp *rtp_stream(PkAn *a, const PkDis *d, RtpX ***xs)
{
	int al = d->af == 4 ? 4 : 16;
	for (int i = 0; i < a->nrtp; i++) {
		PkRtp *s = a->rtp[i];
		if (s->ssrc == d->rtp_ssrc && s->af == d->af && s->sport == d->sport && s->dport == d->dport && !memcmp(s->sip, d->sip, (size_t)al) && !memcmp(s->dip, d->dip, (size_t)al)) return s;
	}
	if (a->nrtp >= 4096) return NULL;
	if (a->nrtp == a->caprtp) { a->caprtp = a->caprtp ? a->caprtp * 2 : 16; a->rtp = realloc(a->rtp, (size_t)a->caprtp * sizeof *a->rtp); }
	PkRtp *s = calloc(1, sizeof *s); s->id = a->nrtp; a->rtp[a->nrtp++] = s;
	s->af = d->af; memcpy(s->sip, d->sip, 16); memcpy(s->dip, d->dip, 16); s->sport = d->sport; s->dport = d->dport; s->ssrc = d->rtp_ssrc; s->t0 = d->ts; s->call = -1;
	PkEp *e = pk_reg_find(&a->reg, d->af, d->dip, d->dport); if (!e) e = pk_reg_find(&a->reg, d->af, d->sip, d->sport);
	s->heur = e ? e->heur : 1; s->from_sdp = e ? (e->from_sdp & 1) : 0; s->srtp = d->rtp_srtp;
	(void)xs;
	return s;
}
static void rtp_pkt(PkAn *a, const PkDis *d, uint32_t pkt, RtpX **xtab)
{
	PkRtp *s = rtp_stream(a, d, NULL);
	if (!s) return;
	RtpX *x = xtab[s->id];
	if (!x) { x = xtab[s->id] = calloc(1, sizeof *x); }
	PkEp *e = pk_reg_find(&a->reg, d->af, d->dip, d->dport); if (!e) e = pk_reg_find(&a->reg, d->af, d->sip, d->sport);
	uint32_t rate = 8000; const char *nm = pk_pt_name(d->rtp_pt, &rate);
	if (e) for (int i = 0; i < e->npt; i++) if (e->map[i].pt == d->rtp_pt) { nm = e->map[i].name; rate = e->map[i].rate ? e->map[i].rate : 8000; }
	int is_event = nm && !strncasecmp(nm, "telephone-event", 15), is_cn = nm && (!strcmp(nm, "CN") || !strncasecmp(nm, "CN", 2) || !strcasecmp(nm, "cn"));
	if (!rate) rate = 8000;
	if (s->pk == 0) { s->base_seq = d->rtp_seq; s->max_seq = d->rtp_seq; s->last_seq = d->rtp_seq; }
	if (!is_event && !is_cn && (s->pt == 0 || s->pk == 0 || s->pt == d->rtp_pt || !s->codec[0])) { s->pt = d->rtp_pt; snprintf(s->codec, sizeof s->codec, "%s", nm ? nm : "?"); s->rate = rate; if (!nm) snprintf(s->codec, sizeof s->codec, "PT %d", d->rtp_pt); }
	if (is_event) s->dtmf = 1;
	int first = s->pk == 0;
	s->pk++; s->bytes += d->rtp_paylen + 12; s->t1 = d->ts;
	if (s->npk == s->cappk) { s->cappk = s->cappk ? s->cappk * 2 : 256; s->pkts = realloc(s->pkts, s->cappk * sizeof(uint32_t)); }
	s->pkts[s->npk++] = pkt;
	uint16_t seq = d->rtp_seq;
	int bit = x->seen[seq >> 3] & (1 << (seq & 7));
	rtp_bin(s, d->ts);
	int bi = (int)((d->ts - s->t0) / 100000000ull); if (bi > 36000) bi = 36000;
	if (!first) {
		uint16_t udelta = (uint16_t)(seq - (uint16_t)s->max_seq);
		if (udelta == 0) { s->dup++; return; }
		if (udelta < 3000) {
			if (seq < (uint16_t)s->max_seq) s->cycles += 65536;
			for (uint32_t k = 1; k <= udelta; k++) { uint16_t q = (uint16_t)(s->max_seq + k); x->seen[q >> 3] &= (uint8_t)~(1 << (q & 7)); }
			if (udelta > 1) { s->lost += udelta - 1; if (bi < s->nbin) s->ts_loss[bi] = (uint16_t)(s->ts_loss[bi] + (udelta - 1 > 60000 ? 60000 : udelta - 1)); }
			s->max_seq = seq;
		} else if (udelta <= 65536 - 512) { s->seqjump++; s->base_seq = seq; s->max_seq = seq; s->cycles = 0; memset(x->seen, 0, sizeof x->seen); s->lost = 0; }
		else {                                              /* 遲到的舊封包（亂序） */
			if (bit) { s->dup++; return; }
			s->ooo++; s->lost--;                            /* 之前算成遺失，現在補回 */
		}
	}
	x->seen[seq >> 3] |= (uint8_t)(1 << (seq & 7));
	/* 抖動（RFC 3550）：只算「同一個 payload type 流」的封包（排除 DTMF 事件與舒適雜訊） */
	if (!is_event && !is_cn) {
		double arr = (double)(d->ts - s->t0) * rate / 1e9;
		if (s->have_last) {
			double D = (arr - s->last_arr_d) - (double)(int32_t)(d->rtp_ts - s->last_ts);
			if (D < 0) D = -D;
			s->jitter += (D - s->jitter) / 16.0;
			double jm = s->jitter / rate * 1000.0;
			if (jm > s->jitter_max) s->jitter_max = jm;
			s->jitter_sum += jm; s->jit_n++;
			if (bi < s->nbin && (float)jm > s->ts_jit[bi]) s->ts_jit[bi] = (float)jm;
			double dl = (double)(d->ts - s->last_arr) / 1e6;
			if (dl > s->delta_max) s->delta_max = dl;
			s->delta_sum += dl; s->delta_n++;
			if (bi < s->nbin && (float)dl > s->ts_delta[bi]) s->ts_delta[bi] = (float)dl;
		}
		s->last_arr = d->ts; s->last_arr_d = arr; s->last_ts = d->rtp_ts; s->have_last = 1;
	}
}

/* ---------------------------------------------------------------- RTCP */
static void rtcp_see(PkAn *a, const PkDis *d)
{
	const uint8_t *p = d->l4; uint32_t n = d->l4len; uint32_t o = 0;
	while (o + 8 <= n) {
		uint32_t l = (((uint32_t)p[o + 2] << 8 | p[o + 3]) + 1) * 4; if (o + l > n) l = n - o;
		int pt = p[o + 1], rc = p[o] & 31;
		if ((pt == 200 || pt == 201) && l >= 8) {
			uint32_t rb = pt == 200 ? o + 28 : o + 8;
			for (int i = 0; i < rc && rb + 24 <= o + l; i++, rb += 24) {
				uint32_t ssrc = (uint32_t)p[rb] << 24 | p[rb + 1] << 16 | p[rb + 2] << 8 | p[rb + 3];
				double frac = p[rb + 4] / 256.0 * 100, jit = (double)((uint32_t)p[rb + 12] << 24 | p[rb + 13] << 16 | p[rb + 14] << 8 | p[rb + 15]);
				for (int k = 0; k < a->nrtp; k++) if (a->rtp[k]->ssrc == ssrc) { PkRtp *s = a->rtp[k]; s->rtcp_rr++; s->rtcp_loss_pct = frac; s->rtcp_jitter_ms = jit / (s->rate ? s->rate : 8000) * 1000.0; }
			}
			if (pt == 200) for (int k = 0; k < a->nrtp; k++) if (a->rtp[k]->ssrc == (uint32_t)(p[o + 4] << 24 | p[o + 5] << 16 | p[o + 6] << 8 | p[o + 7])) a->rtp[k]->sr_seen++;
		}
		o += l;
	}
}

/* ---------------------------------------------------------------- TCP 專家資訊 */
static void tcp_see(PkAn *a, const PkDis *d, int ci, int dir, uint32_t pkt, uint16_t *ex)
{
	TSt *st = (TSt *)a->tcp + ci; TDir *me = &st->d[dir], *ot = &st->d[!dir];
	PkConv *cv = &a->conv[ci];
	uint16_t fl = d->tflags;
	int syn = fl & 2, fin = fl & 1, rst = fl & 4, ack = fl & 16;
	uint32_t len = d->tcplen, seq = d->seq, send = seq + len + (syn ? 1 : 0) + (fin ? 1 : 0);
	if (syn && !ack) { if (!st->has_syn) { st->has_syn = 1; st->syn_pkt = pkt + 1; st->syn_t = d->ts; } cv->syn++; }
	if (dir == 1 || !syn) st->reply = st->reply || (dir == 1 && (fl & 22) != 0) || (dir == 1);
	if (syn && ack) { cv->synack++; if (st->has_syn && cv->rtt < 0) cv->rtt = (double)(d->ts - st->syn_t) / 1e6; }
	if (rst) { *ex |= EX_RST; cv->rst++; }
	if (fin) cv->fin++;
	if (d->wscale >= 0 && syn) me->wscale = d->wscale;
	/* 零視窗、視窗已滿 */
	if (d->win == 0 && !rst && !syn) *ex |= EX_ZEROWIN;
	if (len > 0 && ot->ack_seen) {
		uint32_t wnd = (uint32_t)(ot->win) << (ot->wscale > 0 ? (ot->wscale > 14 ? 14 : ot->wscale) : 0);
		if (wnd > 0 && (uint32_t)(send - ot->last_ack) >= wnd && (int32_t)(send - ot->last_ack) > 0) *ex |= EX_WINFULL;
	}
	/* 重複 ACK：純 ACK，ack 值與視窗沒變，而且對方有未確認的資料 */
	if (len == 0 && ack && !syn && !fin && !rst) {
		if (me->ack_seen && d->ack == me->last_ack && (uint32_t)d->win == (uint32_t)me->win && ot->have && (int32_t)(ot->hi - d->ack) > 0) {
			me->dupcnt++; me->dup_ack = d->ack; *ex |= EX_DUPACK;
		} else me->dupcnt = 0;
	}
	if (ack) { me->last_ack = d->ack; me->ack_seen = 1; }
	me->win = d->win;
	/* 資料方向：重傳、亂序、keep-alive */
	if (len > 0 || syn || fin) {
		if (!me->have) { me->have = 1; me->next = send; me->hi = send; me->last_seq_seen = seq; me->last_t = d->ts; }
		else {
			int32_t rel_end = (int32_t)(send - me->hi);
			if (rel_end > 0) {                                           /* 有新資料 */
				if ((int32_t)(seq - me->hi) > 0) { me->hasgap = 1; me->gap_lo = me->hi; me->gap_hi = seq; }
				me->hi = send;
			} else {                                                     /* 資料已經看過：重傳或亂序 */
				int in_gap = me->hasgap && (int32_t)(seq - me->gap_lo) >= 0 && (int32_t)(send - me->gap_hi) <= 0;
				if (ot->dupcnt >= 3 && seq == ot->dup_ack && !(len <= 1 && seq == me->hi - 1)) { *ex |= EX_FAST | EX_RETRANS; cv->bytes_dup += len; ot->dupcnt = 0; if (in_gap) me->hasgap = 0; }
				else if (in_gap) { *ex |= EX_OOO; if (seq == me->gap_lo) me->gap_lo = send; if (me->gap_lo == me->gap_hi) me->hasgap = 0; }
				else if (len <= 1 && seq == me->hi - 1 && !syn && !fin) *ex |= EX_KEEPALIVE;
				else { *ex |= EX_RETRANS; cv->bytes_dup += len; }
			}
			me->last_seq_seen = seq; me->last_t = d->ts;
		}
	} else if (len == 0 && ack && !syn && !fin && me->have && seq == me->hi - 1) *ex |= EX_KEEPALIVE;
	(void)pkt;
}

/* ARP：同一個 IP 被兩個不同 MAC 宣稱（可能是 IP 衝突或 ARP 欺騙） */
typedef struct { uint32_t ip; uint8_t mac[6]; } ArpE;
static int arp_see(PkAn *a, const PkDis *d)
{
	if (!a->arp) a->arp = calloc(8192, sizeof(ArpE));
	ArpE *t = a->arp; uint32_t ip = (uint32_t)d->arp_spa[0] << 24 | d->arp_spa[1] << 16 | d->arp_spa[2] << 8 | d->arp_spa[3];
	if (!ip) return 0;
	uint32_t h = (ip * 2654435761u) >> 19;
	for (int k = 0; k < 8192; k++, h = (h + 1) & 8191) {
		if (!t[h].ip) { t[h].ip = ip; memcpy(t[h].mac, d->arp_sha, 6); return 0; }
		if (t[h].ip == ip) return memcmp(t[h].mac, d->arp_sha, 6) != 0;
	}
	return 0;
}
/* ---------------------------------------------------------------- 主流程 */
static uint32_t ipkey(const PkDis *d, int dst) { const uint8_t *ip = dst ? d->dip : d->sip; if (d->af == 4) return (uint32_t)ip[0] << 24 | ip[1] << 16 | ip[2] << 8 | ip[3]; if (d->af == 6) return hkey(ip, 6); return 0; }

void pk_an_run(PkAn *a, const PkCap *c, size_t from, size_t to, void (*prog)(void *, double), void *ud)
{
	if (to > c->n) to = c->n;
	if (to <= from) return;
	if (to > a->cap_meta) { size_t nc = a->cap_meta ? a->cap_meta * 2 : 4096; while (nc < to) nc *= 2; a->meta = realloc(a->meta, nc * sizeof *a->meta); a->cap_meta = nc; }
	PkDis *d = malloc(sizeof *d);
	/* 第一段：SIP／SDP 與 RTP 候選 */
	for (size_t i = from; i < to; i++) {
		pk_dissect(&a->reg, &c->rec[i], pk_data(c, i), d, NULL);
		if (d->layers & PL_SIP) sip_see(a, d, (uint32_t)i);
		else if ((d->layers & PL_UDP) && !(d->layers & (PL_RTP | PL_RTCP | PL_DNS | PL_MDNS | PL_DHCP | PL_NTP | PL_SNMP | PL_SSDP | PL_NBNS | PL_SYSLOG | PL_QUIC | PL_WG)) && d->l4len >= 12) cand_see(a, d);
		if (prog && (i & 0xffff) == 0) prog(ud, 0.5 * (double)(i - from) / (double)(to - from));
	}
	RtpX **xtab = calloc(4100, sizeof *xtab);          /* 每條串流的序號位元圖（增量執行時重建：只對新封包的串流有效） */
	/* 第二段 */
	for (size_t i = from; i < to; i++) {
		const PkRec *r = &c->rec[i];
		pk_dissect(&a->reg, r, pk_data(c, i), d, NULL);
		PkMeta *m = &a->meta[i]; memset(m, 0, sizeof *m);
		m->proto = (uint8_t)d->proto;
		if (!a->t0 || r->ts < a->t0) a->t0 = r->ts;
		if (r->ts > a->t1) a->t1 = r->ts;
		a->tot_bytes += r->len;
		{ int b = 0; uint32_t l = r->len; if (l >= 64) { b = 1; if (l >= 128) b = 2; if (l >= 256) b = 3; if (l >= 512) b = 4; if (l >= 1024) b = 5; if (l >= 1280) b = 6; if (l >= 1519) b = 7; } a->len_hist[b]++; }
		for (int k = 0; k < 32; k++) if (d->layers & (1u << k)) {
			static const int map[32] = { PKP_ETH, PKP_ETH, PKP_ARP, PKP_IP, PKP_IPV6, PKP_ICMP, PKP_ICMP6, PKP_TCP, PKP_UDP, PKP_DNS, PKP_HTTP, PKP_TLS, PKP_SIP, PKP_SDP, PKP_RTP, PKP_RTCP, PKP_DHCP, PKP_NTP, PKP_SNMP, PKP_MDNS, PKP_SSDP, PKP_NBNS, PKP_LLDP, PKP_CDP, PKP_STP, PKP_QUIC, PKP_WG, PKP_MQTT, PKP_SYSLOG, PKP_ESP, PKP_AH, PKP_GRE };
			if (k == 1) continue;
			a->hier[map[k]].pk++; a->hier[map[k]].by += r->len;
		}
		if (d->layers2 & PL2_DATA) { a->hier[PKP_DATA].pk++; a->hier[PKP_DATA].by += r->len; }
		if (d->layers2 & PL2_VXLAN) { a->hier[PKP_VXLAN].pk++; a->hier[PKP_VXLAN].by += r->len; }
		a->hier[PKP_FRAME].pk++; a->hier[PKP_FRAME].by += r->len;
		uint16_t ex = 0;
		if (d->af) {
			m->sk = ipkey(d, 0); m->dk = ipkey(d, 1);
			end_add(a, d->af, d->sip, 1, r->len); end_add(a, d->af, d->dip, 0, r->len);
			int dir;
			if (d->layers & (PL_TCP | PL_UDP | PL_ICMP | PL_ICMP6) || d->ipproto) {
				int ci = conv_get(a, d, &dir);
				if (ci >= 0) {
					PkConv *cv = &a->conv[ci]; m->stream = (uint32_t)ci;
					cv->pk[dir]++; cv->by[dir] += r->len; cv->t1 = r->ts;
					if (d->layers & PL_TCP) tcp_see(a, d, ci, dir, (uint32_t)i, &ex);
				}
			}
		} else if (d->layers & PL_ETH) { m->sk = (uint32_t)d->smac[2] << 24 | d->smac[3] << 16 | d->smac[4] << 8 | d->smac[5]; m->dk = (uint32_t)d->dmac[2] << 24 | d->dmac[3] << 16 | d->dmac[4] << 8 | d->dmac[5]; }
		if (d->layers & PL_RTP) { rtp_pkt(a, d, (uint32_t)i, xtab); }
		if (d->layers & PL_RTCP) rtcp_see(a, d);
		if ((d->layers & PL_DNS) && d->dns_resp && d->dns_rcode) ex |= EX_DNSERR;
		if (d->http_status >= 400) ex |= EX_HTTPERR;
		if (d->sip_status >= 400) ex |= EX_SIPERR;
		if ((d->layers & PL_ICMP) && (d->icmp_type == 3 || d->icmp_type == 11 || d->icmp_type == 5)) ex |= EX_ICMPERR;
		if ((d->layers & PL_TLS) && d->tls_type == 0x15) ex |= EX_TLSALERT;
		if ((d->layers & PL_ARP) && arp_see(a, d)) ex |= EX_ARPDUP;
		m->ex = ex;
		for (int k = 0; k < 16; k++) if (ex & (1 << k)) {
			if (!(k == 0 && (ex & EX_FAST)) && a->nex < 200000) add_expert(a, (uint32_t)i, 1 << k, NULL);
		}
		if (prog && (i & 0xffff) == 0) prog(ud, 0.5 + 0.5 * (double)(i - from) / (double)(to - from));
	}
	for (int i = 0; i < 4100; i++) free(xtab[i]);
	free(xtab); free(d);
	a->done = to;
	/* 收尾（每次增量都重算；成本很小） */
	for (int i = 0; i < a->nconv; i++) {
		TSt *st = (TSt *)a->tcp + i;
		if (st->has_syn && !st->reply && !st->marked) {
			st->marked = 1; uint32_t p = st->syn_pkt - 1;
			if (p < a->nmeta + (to - from) + from) { a->meta[p].ex |= EX_SYNFAIL; add_expert(a, p, EX_SYNFAIL, NULL); }
		}
	}
	a->nmeta = to;
	for (int i = 0; i < a->nrtp; i++) {
		PkRtp *s = a->rtp[i];
		s->expected = (int64_t)(s->max_seq + s->cycles) - s->base_seq + 1;
		if (s->lost < 0) s->lost = 0;
		double lp = s->expected > 0 ? 100.0 * (double)s->lost / (double)s->expected : 0;
		double jm = s->jit_n ? s->jitter_sum / (double)s->jit_n : 0;
		s->mos = pk_mos(lp, jm, s->codec, &s->rfactor);
		s->lamp = s->mos >= a->mos_warn ? 0 : s->mos >= a->mos_bad ? 1 : 2;
		if (s->srtp) snprintf(s->note, sizeof s->note, "%s", _("SRTP：加密，只做統計"));
		s->call = -1;
	}
	for (int i = 0; i < a->ncall; i++) {
		PkCall *cl = &a->call[i]; cl->nrtp = 0; cl->codec[0] = 0;
		if (!cl->t_ans && cl->state == 0) cl->state = cl->nmsg <= 1 || cl->final_code == 0 ? 5 : 5;
		if (cl->t_ans && cl->state != 1) cl->state = 6;
		if (cl->state == 5 && cl->t_ans) cl->state = 6;
		for (int k = 0; k < a->nrtp; k++) {
			PkRtp *s = a->rtp[k]; int hit = 0;
			for (int q = 0; q < cl->sdp_n; q++)
				if (cl->sdp[q].port && cl->sdp[q].af == s->af && ((cl->sdp[q].port == s->dport && !memcmp(cl->sdp[q].ip, s->dip, s->af == 4 ? 4 : 16)) || (cl->sdp[q].port == s->sport && !memcmp(cl->sdp[q].ip, s->sip, s->af == 4 ? 4 : 16)))) hit = 1;
			if (hit && cl->nrtp < 8 && (s->t0 + 2000000000ull >= cl->t0)) { cl->rtp[cl->nrtp++] = s->id; s->call = cl->id; if (!cl->codec[0] && s->codec[0]) snprintf(cl->codec, sizeof cl->codec, "%s", s->codec); }
		}
		pk_call_hints(a, cl);
	}
}

void pk_call_hints(PkAn *a, PkCall *c)
{
	char *h = c->hint; size_t n = sizeof c->hint; h[0] = 0;
#define HINT(t, w, r) do { if (strlen(h) + 500 < n) snprintf(h + strlen(h), n - strlen(h), "%s\t%s\t%s\n", t, w, r); } while (0)
	int code = c->final_code;
	if (code >= 400 && code != 487) {
		const char *t, *w, *r;
		switch (code) {
		case 401: case 407: t = _("需要驗證（401／407）"); w = _("伺服器要求帳號密碼，若重送後仍失敗，通話會被拒絕。"); r = _("檢查電話或 PBX 上設定的帳號、密碼與驗證領域（realm）是否正確。"); break;
		case 403: t = _("被禁止（403）"); w = _("伺服器認得你，但不允許這次呼叫（權限、來源 IP 限制或撥號規則）。"); r = _("檢查 PBX 的撥號權限與來源 IP 白名單。"); break;
		case 404: t = _("找不到對方（404）"); w = _("撥的號碼或帳號在伺服器上不存在。"); r = _("確認撥號規則與分機號碼，注意前置碼與國碼。"); break;
		case 408: t = _("請求逾時（408）"); w = _("對方或中間設備沒有回應，通常是網路不通或被防火牆擋住。"); r = _("檢查 SIP 的埠（5060／5061）是否被防火牆阻擋，以及路由是否正確。"); break;
		case 480: t = _("暫時無法接通（480）"); w = _("對方電話沒有註冊或不在線上。"); r = _("確認對方分機已註冊，網路與電源正常。"); break;
		case 486: case 600: t = _("對方忙線（486／600）"); w = _("對方正在通話或設定了勿擾。"); r = _("這通常不是網路問題；確認是否需要啟用多線或語音信箱。"); break;
		case 488: case 606: t = _("編碼不相容（488／606）"); w = _("兩端沒有共同支援的編碼，通話無法建立。"); r = _("在兩端電話或中繼設定共同的編碼（例如 G.711 PCMU／PCMA）。"); break;
		case 503: t = _("服務暫時不可用（503）"); w = _("伺服器過載或維護中，或中繼線路故障。"); r = _("查看 PBX 與電信業者中繼的狀態，稍後再試。"); break;
		default: t = code >= 500 ? _("伺服器錯誤（5xx）") : code >= 600 ? _("全域失敗（6xx）") : _("呼叫被拒絕（4xx）"); w = _("伺服器回應了錯誤碼，呼叫沒有建立。"); r = _("查看伺服器日誌，並對照回應碼的意義處理。");
		}
		HINT(t, w, r);
	}
	if (c->t_ans) {
		int dir_seen[2] = { 0, 0 }, have_nat = 0;
		for (int i = 0; i < c->nrtp; i++) { PkRtp *s = a->rtp[i < 0 ? 0 : c->rtp[i]]; int toward_caller = s->af == c->af && !memcmp(s->dip, c->caller, s->af == 4 ? 4 : 16); dir_seen[toward_caller ? 0 : 1]++; }
		if (c->nrtp == 0) {
			HINT(_("沒有看到 RTP 語音封包"), _("通話已接通但擷取不到語音：可能媒體走了別的路徑、被防火牆擋住，或擷取點看不到媒體流量。"), _("確認擷取點在語音經過的位置（鏡像埠），並檢查防火牆與 NAT 是否允許 RTP 的 UDP 埠範圍。"));
		} else if (!(dir_seen[0] && dir_seen[1])) {
			HINT(_("單向語音（只有一個方向有 RTP）"), _("通話雙方有一方聽不到聲音，常見原因是 NAT 或防火牆只放行了一個方向。"), _("檢查 NAT 的 SIP ALG 與 RTP 埠轉送，或在電話上啟用 NAT 穿透（STUN／rport）；也確認擷取點能看到兩個方向。"));
		}
		for (int q = 0; q < c->sdp_n; q++) {
			if (c->sdp[q].af == 4 && is_priv4(c->sdp[q].ip)) {
				for (int k = 0; k < a->nrtp; k++) { PkRtp *s = a->rtp[k]; if (s->af == 4 && (s->dport == c->sdp[q].port || s->sport == c->sdp[q].port) && memcmp(s->dip, c->sdp[q].ip, 4) && memcmp(s->sip, c->sdp[q].ip, 4)) have_nat = 1; }
				if (have_nat) break;
			}
		}
		if (have_nat) HINT(_("可能的 NAT 問題"), _("SDP 裡宣告的是私有位址，但實際的 RTP 來自另一個位址，對方可能把語音送到了錯的地方。"), _("在邊界設備啟用 SIP／RTP 的 NAT 轉換（如 SBC），或讓電話使用 STUN 取得對外位址。"));
		for (int i = 0; i < c->nrtp; i++) {
			PkRtp *s = a->rtp[c->rtp[i]];
			if (s->srtp) continue;
			int ok = 0, sdp_has = 0;
			for (int q = 0; q < c->sdp_n; q++) { if (strcmp(c->sdp[q].media, "audio")) continue; sdp_has = 1; for (char *t = c->sdp[q].pts; *t;) { if (atoi(t) == s->pt) ok = 1; while (*t && *t != ' ') t++; while (*t == ' ') t++; } }
			if (sdp_has && !ok && s->pt != 0 && s->pt < 96) { HINT(_("編碼不匹配"), _("RTP 使用的負載類型不在 SDP 協商的清單內，對方可能無法正確解碼。"), _("檢查兩端的編碼清單與優先順序，讓雙方協商出相同編碼。")); break; }
		}
		for (int i = 0; i < c->nrtp; i++) {
			PkRtp *s = a->rtp[c->rtp[i]];
			double lp = s->expected > 0 ? 100.0 * (double)s->lost / (double)s->expected : 0;
			if (lp > 3) { HINT(_("封包遺失偏高"), _("遺失超過 3% 會明顯聽到斷續或雜音。"), _("檢查路徑上的壅塞、Wi-Fi 訊號與介面錯誤；語音流量建議設定 QoS（DSCP EF）。")); break; }
			if (s->jitter_max > 30) { HINT(_("抖動偏高"), _("抖動超過 30 ms 會讓抖動緩衝撐大，增加延遲或造成斷音。"), _("檢查是否有大量下載擠占頻寬，並為語音啟用 QoS。")); break; }
		}
	}
	if (c->has_secure) HINT(_("使用 SRTP 加密"), _("語音已加密，本工具只統計品質，不嘗試解密。"), _("如需分析內容請在端點上診斷，或暫時使用測試用的未加密設定。"));
}

/* ---------------------------------------------------------------- 追蹤串流 */
uint32_t pk_stream_of(const PkAn *a, size_t pkt) { return pkt < a->nmeta ? a->meta[pkt].stream : 0; }
void pk_follow_free(PkFollow *f) { free(f->s); memset(f, 0, sizeof *f); }
typedef struct { uint32_t pkt; uint32_t seq; uint32_t len; uint64_t t; const uint8_t *p; int dir; } Sg;
static int cmp_sg(const void *x, const void *y) { const Sg *a = x, *b = y; if (a->dir != b->dir) return a->dir - b->dir; int32_t d = (int32_t)(a->seq - b->seq); return d < 0 ? -1 : d > 0 ? 1 : (a->pkt > b->pkt) - (a->pkt < b->pkt); }
typedef struct { uint64_t t; int dir; uint32_t len; int gap; const uint8_t *p; uint32_t pkt; } Ch;
static int cmp_ch(const void *x, const void *y) { const Ch *a = x, *b = y; if (a->t != b->t) return a->t < b->t ? -1 : 1; if (a->dir != b->dir) return a->dir - b->dir; return (a->pkt > b->pkt) - (a->pkt < b->pkt); }
int pk_follow_tcp(const PkAn *a, const PkCap *c, uint32_t stream, PkFollow *f)
{
	memset(f, 0, sizeof *f);
	if (stream >= (uint32_t)a->nconv) return -1;
	const PkConv *cv = &a->conv[stream];
	Sg *sg = NULL; size_t ns = 0, cs = 0;
	PkDis *d = malloc(sizeof *d);
	uint32_t isn[2] = { 0, 0 }; int have_isn[2] = { 0, 0 };
	for (size_t i = 0; i < a->nmeta && i < c->n; i++) {
		if (a->meta[i].stream != stream) continue;
		pk_dissect(&a->reg, &c->rec[i], pk_data(c, i), d, NULL);
		if (!(d->layers & PL_TCP) || d->ipproto != 6) continue;
		int dir = (d->sport == cv->pa && !memcmp(d->sip, cv->a, d->af == 4 ? 4 : 16)) ? 0 : 1;
		if (d->tflags & 2) { isn[dir] = d->seq + 1; have_isn[dir] = 1; }
		if (!d->tcplen) continue;
		if (ns == cs) { cs = cs ? cs * 2 : 256; sg = realloc(sg, cs * sizeof *sg); }
		sg[ns++] = (Sg){ (uint32_t)i, d->seq, d->tcplen, c->rec[i].ts, d->l4, dir };
	}
	free(d);
	qsort(sg, ns, sizeof *sg, cmp_sg);
	Ch *ch = malloc((ns + 1) * 2 * sizeof *ch); size_t nc = 0;
	uint32_t next[2] = { 0, 0 }; int have[2] = { 0, 0 };
	for (size_t i = 0; i < ns; i++) {
		int dir = sg[i].dir;
		if (!have[dir]) { next[dir] = have_isn[dir] ? isn[dir] : sg[i].seq; have[dir] = 1; }
		uint32_t seq = sg[i].seq, len = sg[i].len, skip = 0;
		int32_t rel = (int32_t)(seq - next[dir]);
		if (rel > 0) { if (rel > 100000000) continue; ch[nc++] = (Ch){ sg[i].t, dir, (uint32_t)rel, (int)rel, NULL, sg[i].pkt }; f->gaps++; next[dir] = seq; }
		else if (rel < 0) { skip = (uint32_t)-rel; if (skip >= len) continue; }                     /* 重傳或重疊：保留先到的 */
		ch[nc++] = (Ch){ sg[i].t, dir, len - skip, 0, sg[i].p + skip, sg[i].pkt };
		next[dir] = seq + len; f->bytes[dir] += len - skip;
	}
	free(sg);
	/* 每個方向內時間不得倒退，再依時間交錯 */
	for (int dir = 0; dir < 2; dir++) { uint64_t m = ~0ull; for (size_t i = nc; i-- > 0;) if (ch[i].dir == dir) { if (ch[i].t > m) ch[i].t = m; m = ch[i].t; } }
	/* ch 目前依 (dir, seq) 排序；以穩定方式依時間合併：用 qsort 會破壞方向內順序，所以給序號打破平手 */
	for (size_t i = 0; i < nc; i++) ch[i].pkt = (uint32_t)i;
	qsort(ch, nc, sizeof *ch, cmp_ch);
	f->s = malloc((nc + 1) * sizeof *f->s);
	for (size_t i = 0; i < nc; i++) f->s[f->n++] = (PkSeg){ ch[i].dir, 0, ch[i].len, ch[i].gap, ch[i].p, 0 };
	free(ch);
	char a1[48], b1[48]; pk_ip_str(cv->af, cv->a, a1, sizeof a1); pk_ip_str(cv->af, cv->b, b1, sizeof b1);
	snprintf(f->ends[0], sizeof f->ends[0], "%s:%u", a1, cv->pa); snprintf(f->ends[1], sizeof f->ends[1], "%s:%u", b1, cv->pb);
	return 0;
}
int pk_follow_udp(const PkAn *a, const PkCap *c, uint32_t stream, PkFollow *f)
{
	memset(f, 0, sizeof *f);
	if (stream >= (uint32_t)a->nconv) return -1;
	const PkConv *cv = &a->conv[stream];
	PkDis *d = malloc(sizeof *d); size_t cap = 256;
	f->s = malloc(cap * sizeof *f->s);
	for (size_t i = 0; i < a->nmeta && i < c->n; i++) {
		if (a->meta[i].stream != stream) continue;
		pk_dissect(&a->reg, &c->rec[i], pk_data(c, i), d, NULL);
		if (!(d->layers & PL_UDP) || !d->l4len) continue;
		int dir = (d->sport == cv->pa && !memcmp(d->sip, cv->a, d->af == 4 ? 4 : 16)) ? 0 : 1;
		if ((size_t)f->n == cap) { cap *= 2; f->s = realloc(f->s, cap * sizeof *f->s); }
		f->s[f->n++] = (PkSeg){ dir, 0, d->l4len, 0, d->l4, (uint32_t)i }; f->bytes[dir] += d->l4len;
	}
	free(d);
	char a1[48], b1[48]; pk_ip_str(cv->af, cv->a, a1, sizeof a1); pk_ip_str(cv->af, cv->b, b1, sizeof b1);
	snprintf(f->ends[0], sizeof f->ends[0], "%s:%u", a1, cv->pa); snprintf(f->ends[1], sizeof f->ends[1], "%s:%u", b1, cv->pb);
	return 0;
}
