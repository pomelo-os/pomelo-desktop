/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pkt.c — 封包標頭解碼與異常偵測規則（純被動；只看標頭與統計，不碰 payload 內容）
 *
 * 引擎用固定大小的雜湊表（記憶體上限約 4 MB），每個統計視窗（預設 10 秒）結尾評估一次門檻，然後重置。
 * 每條規則的門檻在 PktCfg；同一規則同一來源 60 秒內只報一次。
 */
#include "pkt.h"
#ifndef N_
#define N_(s) (s)           /* 只做標記讓 i18n 抽取；實際翻譯在呼叫端（conflict.c／cli.c／export.c）以 _() 進行，特權輔助程式不需要翻譯 */
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t mac64(const uint8_t *m) { uint64_t v = 0; for (int i = 0; i < 6; i++) v = v << 8 | m[i]; return v; }
static void mac_s(const uint8_t *m, char *o) { snprintf(o, 18, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]); }
static void ip_s(uint32_t ip, char *o) { snprintf(o, 16, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255); }
static int is_priv(uint32_t ip)
{
	return (ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8 || (ip >> 22) == 0x191 || (ip >> 16) == 0xa9fe || (ip >> 24) == 127;
}

int pkt_decode(const uint8_t *f, size_t len, NsPkt *p)
{
	memset(p, 0, sizeof *p);
	if (len < 14) return -1;
	p->len = (int)len;
	memcpy(p->dmac, f, 6); memcpy(p->smac, f + 6, 6);
	p->is_bcast = !memcmp(f, "\xff\xff\xff\xff\xff\xff", 6);
	p->is_mcast = (f[0] & 1) && !p->is_bcast;
	size_t o = 12;
	uint16_t et = (uint16_t)(f[o] << 8 | f[o + 1]);
	while ((et == 0x8100 || et == 0x88a8 || et == 0x9100) && o + 6 <= len) { p->vlan_tags++; o += 4; et = (uint16_t)(f[o] << 8 | f[o + 1]); }
	o += 2;
	p->ethertype = et;
	if (et <= 1500) {              /* 802.3 + LLC：STP BPDU */
		if (!memcmp(p->dmac, "\x01\x80\xc2\x00\x00\x00", 6) && o + 3 <= len && f[o] == 0x42 && f[o + 1] == 0x42) p->bpdu = 1;
		return 0;
	}
	const uint8_t *b = f + o;
	size_t bl = len - o;
	if (et == 0x0806) {
		if (bl < 28) { p->malformed = 1; snprintf(p->mal_why, sizeof p->mal_why, "ARP 封包太短"); return 0; }
		p->arp_op = b[6] << 8 | b[7];
		memcpy(p->arp_smac, b + 8, 6);
		p->arp_sip = (uint32_t)b[14] << 24 | b[15] << 16 | b[16] << 8 | b[17];
		p->arp_tip = (uint32_t)b[24] << 24 | b[25] << 16 | b[26] << 8 | b[27];
		return 0;
	}
	if (et == 0x0800) {
		if (bl < 20) { p->malformed = 1; snprintf(p->mal_why, sizeof p->mal_why, "IPv4 標頭太短"); return 0; }
		int ihl = (b[0] & 15) * 4;
		p->ipver = 4;
		p->ip_total = b[2] << 8 | b[3];
		p->ttl = b[8]; p->proto = b[9];
		p->sip = (uint32_t)b[12] << 24 | b[13] << 16 | b[14] << 8 | b[15];
		p->dip = (uint32_t)b[16] << 24 | b[17] << 16 | b[18] << 8 | b[19];
		if ((b[0] >> 4) != 4 || ihl < 20 || (size_t)ihl > bl) { p->malformed = 1; snprintf(p->mal_why, sizeof p->mal_why, "IPv4 標頭長度不合法"); return 0; }
		if (p->ip_total > (int)bl || p->ip_total < ihl) { p->malformed = 1; snprintf(p->mal_why, sizeof p->mal_why, "IP 總長度欄位與實際不符"); return 0; }
		if (p->ttl == 0) { p->malformed = 1; snprintf(p->mal_why, sizeof p->mal_why, "TTL 為 0"); }
		if (ihl > 20 && b[20] == 0x83) { p->malformed = 1; snprintf(p->mal_why, sizeof p->mal_why, "IP 來源路由選項"); }
		if ((p->dip >> 28) == 14) p->is_mcast = 1;
		if (p->dip == 0xffffffffu) p->is_bcast = 1;
		if ((b[6] & 0x1f) || b[7]) return 0;                   /* 分段：不往下解 */
		const uint8_t *t = b + ihl;
		size_t tl = (size_t)p->ip_total - (size_t)ihl;
		if (p->proto == 6 && tl >= 20) {
			p->sport = t[0] << 8 | t[1]; p->dport = t[2] << 8 | t[3]; p->tcpflags = t[13] & 0x3f;
			int fl = p->tcpflags;
			if (fl == 0) { p->malformed = 1; snprintf(p->mal_why, sizeof p->mal_why, "TCP 旗標全空（NULL 掃描特徵）"); }
			else if ((fl & 3) == 3) { p->malformed = 1; snprintf(p->mal_why, sizeof p->mal_why, "TCP SYN＋FIN 同時設定"); }
			else if ((fl & 6) == 6) { p->malformed = 1; snprintf(p->mal_why, sizeof p->mal_why, "TCP SYN＋RST 同時設定"); }
			else if ((fl & 0x29) == 0x29) { p->malformed = 1; snprintf(p->mal_why, sizeof p->mal_why, "TCP FIN＋PSH＋URG（XMAS 掃描特徵）"); }
		} else if (p->proto == 17 && tl >= 8) {
			p->sport = t[0] << 8 | t[1]; p->dport = t[2] << 8 | t[3];
			int ul = t[4] << 8 | t[5];
			if (ul < 8 || (size_t)ul > tl) { p->malformed = 1; snprintf(p->mal_why, sizeof p->mal_why, "UDP 長度欄位不合法"); }
			if ((p->dport == 67 || p->dport == 68) && tl >= 8 + 240 && t[8] == 1) {
				const uint8_t *d = t + 8;
				if (d[236] == 99 && d[237] == 130 && d[238] == 83 && d[239] == 99) {
					memcpy(p->dhcp_chaddr, d + 28, 6);
					for (size_t i = 240; i + 2 < tl - 8;) {
						if (d[i] == 255) break;
						if (d[i] == 0) { i++; continue; }
						if (d[i] == 53) { p->dhcp_type = d[i + 2]; break; }
						i += 2 + d[i + 1];
					}
				}
			}
		} else if (p->proto == 1 && tl >= 4) p->icmp_type = t[0] + 1000;     /* +1000：區分「沒有」與「0」 */
		return 0;
	}
	if (et == 0x86dd && bl >= 40) {
		p->ipver = 6;
		p->proto = b[6]; p->ttl = b[7];
		memcpy(p->s6, b + 8, 16); memcpy(p->d6, b + 24, 16);
		p->ip_total = 40 + (b[4] << 8 | b[5]);
		if (p->d6[0] == 0xff) p->is_mcast = 1;
		if (p->proto == 58 && bl >= 41) p->icmp6_type = b[40] + 1000;
		else if (p->proto == 6 && bl >= 60) { p->sport = b[40] << 8 | b[41]; p->dport = b[42] << 8 | b[43]; p->tcpflags = b[53] & 0x3f; }
		else if (p->proto == 17 && bl >= 48) { p->sport = b[40] << 8 | b[41]; p->dport = b[42] << 8 | b[43]; }
	}
	return 0;
}

/* ---------------------------------------------------------------- 規則文字 */
static const struct { const char *rule, *title, *advice; } rules[] = {
	{ "arp-spoof", N_("ARP 欺騙／中毒跡象"), N_("同一個 IP 出現了不同的 MAC。先確認是不是設備換網卡或換了網路孔；不是的話，找出新 MAC 在交換器的哪個埠，隔離該設備，並在交換器開啟動態 ARP 檢測（DAI）與 DHCP snooping。") },
	{ "arp-gratuitous", N_("免費 ARP 洪水"), N_("有設備不停宣告自己的位址。檢查是否有設備軟體異常、雙網卡綁定錯誤，或有人在干擾 ARP 表；必要時在交換器啟用埠安全。") },
	{ "arp-storm", N_("ARP 請求風暴"), N_("有設備短時間送出大量 ARP 請求，可能在掃描網段、網路迴圈或軟體異常。找出該 MAC 所在的埠。") },
	{ "scan-hosts", N_("網段掃描行為（水平掃描）"), N_("有設備在短時間內對大量不同主機送連線請求。若不是你的資產管理或監控系統，請找出這台設備並檢查是否中毒。可把已知的掃描器加入忽略清單。") },
	{ "scan-ports", N_("埠掃描行為（垂直掃描）"), N_("有設備在短時間內對同一台主機嘗試大量不同埠。請找出來源設備；若是自己的弱點掃描器，加入忽略清單。") },
	{ "icmp-sweep", N_("ICMP 掃頻"), N_("有設備對大量位址送 ping。可能是掃描器或監控系統輪詢。") },
	{ "bcast-storm", N_("廣播風暴"), N_("廣播封包量異常高，通常是網路迴圈（兩個交換器接成圈）或故障網卡。檢查交換器是否啟用 STP，並找出流量最大的埠。") },
	{ "mcast-storm", N_("多播風暴"), N_("多播封包量異常高。檢查 IPTV、串流設備或迴圈；交換器可啟用 IGMP snooping。") },
	{ "syn-flood", N_("SYN 洪水跡象"), N_("單一目標收到大量連線請求。確認目標是否在被攻擊或有設備重試失控；必要時在防火牆限制單一來源的連線速率。") },
	{ "icmp-flood", N_("ICMP 洪水跡象"), N_("單一目標收到大量 ping。找出來源並檢查。") },
	{ "udp-flood", N_("UDP 洪水跡象"), N_("單一目標收到大量 UDP 封包。確認是否是串流、備份或攻擊；找出來源。") },
	{ "dhcp-starve", N_("DHCP 耗盡跡象"), N_("短時間出現許多不同 MAC 的 DHCP 請求，可能想把位址池用光。在交換器啟用埠安全（限制每埠 MAC 數）與 DHCP snooping。") },
	{ "malformed", N_("畸形封包"), N_("封包標頭不合規範（常見於掃描工具、故障網卡或惡意流量）。找出來源設備並檢查。") },
	{ "rogue-ra", N_("非預期的 IPv6 路由器公告"), N_("出現第二個發送路由器公告（RA）的設備，可能是誤設定的電腦分享網路，或有人想攔截 IPv6 流量。在交換器啟用 RA Guard。") },
	{ "stp-bpdu", N_("非預期的 STP BPDU"), N_("一般電腦不該送 STP。可能是接了未管理的交換器造成迴圈，或有人想當根橋。啟用 BPDU Guard。") },
	{ "vlan-hop", N_("雙重 VLAN 標籤（VLAN 跳躍特徵）"), N_("封包帶兩層 VLAN 標籤。檢查接入埠是否設成 trunk、原生 VLAN 是否被使用。") },
	{ "plaintext", N_("有人在用明文協定"), N_("此設備使用不加密的協定（Telnet、FTP、POP3、IMAP、SNMP v1/v2c）。盡量改用加密版本。本工具只看埠號，不讀內容。") },
	{ "rst-ratio", N_("大量失敗連線"), N_("某設備大量連線被拒絕，常見於掃描、設定錯誤或蠕蟲。") },
	{ "beacon", N_("週期性信標（可疑）"), N_("設備以非常固定的間隔連到同一個外部位址，可能是正常的心跳（IoT、更新檢查），也可能是被控制的跡象。確認這台設備該不該連那個位址。") },
	{ "traffic-spike", N_("流量突然暴增"), N_("該設備流量遠高於它自己的平常水準。確認是否在備份、更新或異常上傳。") },
	{ "upload-volume", N_("大量對外上傳"), N_("該設備往私有網段外送出大量資料（只統計量，不看內容）。確認是否為備份或雲端同步。") },
	{ "src-spoof", N_("來源位址偽造或 IP 衝突"), N_("有封包使用本機的 IP 位址，但來源 MAC 不是本機。可能是 IP 衝突或偽造。") },
};
const char *pkt_rule_title(const char *r) { for (size_t i = 0; i < sizeof rules / sizeof *rules; i++) if (!strcmp(rules[i].rule, r)) return rules[i].title; return r; }
const char *pkt_rule_advice(const char *r) { for (size_t i = 0; i < sizeof rules / sizeof *rules; i++) if (!strcmp(rules[i].rule, r)) return rules[i].advice; return ""; }

/* ---------------------------------------------------------------- 引擎 */
#define NSLOT 1024
typedef struct { uint64_t key; uint32_t n; uint16_t nv; uint8_t used; uint64_t v[48]; } Slot;
typedef struct { Slot s[NSLOT]; int overflow; } Tab;
typedef struct { uint32_t ip; double mean, var; int n; } Base;
typedef struct { uint8_t used; uint32_t src, dst; uint16_t dport; int n; double t[10]; } Flow;
typedef struct { uint32_t ip; uint8_t mac[6]; double t; } ArpEnt;
typedef struct { uint64_t h; double t; } Cool;

typedef struct { Tab hosts, ports, sweep, dhcp, arpg, arps, syn, icmp, udp, rst_syn, rst_rcv, bytes, up; uint64_t bcast, mcast; } TabSet;
struct PktEng {
	PktCfg c; PktCb cb; void *user;
	double win_start; uint64_t total; int mult;
	TabSet ts[2];                  /* 兩組錯開半個視窗重置：一個行為剛好跨在視窗邊界時，另一組還抓得到完整的量 */
	double win_start2;
	Base base[512];
	Flow flow[256];
	ArpEnt arp[1024];
	Cool cool[512];
	uint8_t sw[16][6]; int nsw; uint8_t rt[16][6]; int nrt; uint32_t ign[32]; int nign;
	uint8_t ra_first[6]; int ra_have;
	double bpdu_learn_end;          /* 開始後第一個視窗內看到的 BPDU 來源視為正常的交換器（學習），之後才出現的新來源才報 */
};
void pkt_cfg_default(PktCfg *c)
{
	memset(c, 0, sizeof *c);
	c->window = 10; c->arp_gratuitous = 30; c->arp_storm = 200; c->scan_hosts = 40; c->scan_ports = 60; c->sweep_hosts = 40; c->dhcp_starve = 20;
	c->bcast_pps = 1000; c->mcast_pps = 2000; c->syn_flood = 1500; c->icmp_flood = 1500; c->udp_flood = 15000; c->rst_min = 50;
	c->spike_min_bytes = 2 << 20; c->upload_mb = 100; c->beacon_min = 8; c->max_pps = 20000;
}
PktEng *pkt_eng_new(const PktCfg *c, PktCb cb, void *user)
{
	PktEng *e = calloc(1, sizeof *e);
	if (!e) return NULL;
	e->c = *c; e->cb = cb; e->user = user; e->mult = 1;
	return e;
}
void pkt_eng_free(PktEng *e) { free(e); }
void pkt_eng_known_switch(PktEng *e, const uint8_t *m) { if (e->nsw < 16) memcpy(e->sw[e->nsw++], m, 6); }
void pkt_eng_known_router(PktEng *e, const uint8_t *m) { if (e->nrt < 16) memcpy(e->rt[e->nrt++], m, 6); }
void pkt_eng_ignore(PktEng *e, uint32_t ip) { if (e->nign < 32) e->ign[e->nign++] = ip; }
void pkt_eng_set_mult(PktEng *e, int m) { e->mult = m < 1 ? 1 : m; }
uint64_t pkt_eng_total(const PktEng *e) { return e->total; }

#define EACH for (int _k = 0; _k < 2; _k++)
#define T(x) (e->ts[_k].x)
static Slot *slot(Tab *t, uint64_t key)
{
	uint32_t h = (uint32_t)((key * 0x9e3779b97f4a7c15ull) >> 40) % NSLOT;
	for (int i = 0; i < 16; i++) {
		Slot *s = &t->s[(h + (uint32_t)i) % NSLOT];
		if (!s->used) { s->used = 1; s->key = key; return s; }
		if (s->key == key) return s;
	}
	t->overflow++;
	return NULL;
}
static void set_add(Slot *s, uint64_t v)
{
	if (!s) return;
	for (int i = 0; i < s->nv; i++) if (s->v[i] == v) return;
	if (s->nv < 48) { s->v[s->nv++] = v; s->n = s->nv; } else s->n++;     /* 超過容量仍累計（估計值，只用來確保門檻可達） */
}
static void cnt_add(Slot *s, uint32_t k) { if (s) s->n += k; }
static void emit(PktEng *e, double now, const char *rule, int sev, const char *src, const char *dst, int count, const char *fmt, ...)
{
	uint64_t h = 1469598103934665603ull;
	for (const char *p = rule; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ull;
	for (const char *p = src; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ull;
	for (const char *p = dst; *p && !strcmp(rule, "syn-flood"); p++) h = (h ^ (uint8_t)*p) * 1099511628211ull;
	int oldest = 0;
	for (int i = 0; i < 512; i++) {
		if (e->cool[i].h == h && now - e->cool[i].t < 60) return;       /* 60 秒內不重報 */
		if (e->cool[i].t < e->cool[oldest].t) oldest = i;
	}
	for (int i = 0; i < 512; i++) if (e->cool[i].h == h) { oldest = i; break; }
	e->cool[oldest].h = h; e->cool[oldest].t = now;
	PktEvt ev;
	memset(&ev, 0, sizeof ev);
	ev.ts = (time_t)now; ev.sev = sev; ev.count = count;
	snprintf(ev.rule, sizeof ev.rule, "%s", rule);
	snprintf(ev.src, sizeof ev.src, "%s", src);
	snprintf(ev.dst, sizeof ev.dst, "%s", dst);
	{
		__builtin_va_list ap;
		__builtin_va_start(ap, fmt);
		vsnprintf(ev.detail, sizeof ev.detail, fmt, ap);
		__builtin_va_end(ap);
	}
	if (e->cb) e->cb(e->user, &ev);
}
static int ignored(PktEng *e, uint32_t ip) { for (int i = 0; i < e->nign; i++) if (e->ign[i] == ip) return 1; return 0; }
static int mac_in(uint8_t (*l)[6], int n, const uint8_t *m) { for (int i = 0; i < n; i++) if (!memcmp(l[i], m, 6)) return 1; return 0; }

void pkt_eng_feed(PktEng *e, const NsPkt *p, double now)
{
	if (!e->win_start) e->win_start = now;
	e->total++;
	char a[64], b[64];
	uint32_t m = (uint32_t)e->mult;
	EACH { if (p->is_bcast) T(bcast) += m; else if (p->is_mcast) T(mcast) += m; }
	if (p->vlan_tags >= 2) { mac_s(p->smac, a); emit(e, now, "vlan-hop", 4, a, "", 1, "封包帶 %d 層 VLAN 標籤", p->vlan_tags); }
	if (p->bpdu && !mac_in(e->sw, e->nsw, p->smac)) {
		if (!e->bpdu_learn_end) e->bpdu_learn_end = now + e->c.window;
		if (now <= e->bpdu_learn_end) pkt_eng_known_switch(e, p->smac);
		else { mac_s(p->smac, a); emit(e, now, "stp-bpdu", 3, a, "", 1, "學習期（開始監聽後第一個視窗）之後才出現的新 BPDU 來源，不在已知交換器清單"); }
	}
	if (p->malformed) {
		if (p->ipver == 4) ip_s(p->sip, a); else mac_s(p->smac, a);
		if (!(p->ipver == 4 && ignored(e, p->sip))) emit(e, now, "malformed", 3, a, "", 1, "%s", p->mal_why);
	}
	if (p->arp_op) {
		uint64_t mk = mac64(p->arp_smac);
		int grat = p->arp_sip && p->arp_sip == p->arp_tip;
		if (p->arp_op == 1 && !grat) EACH cnt_add(slot(&T(arps), mk), m);
		if (grat) EACH cnt_add(slot(&T(arpg), mk), m);
		if (p->arp_sip && !(p->arp_sip == 0)) {
			/* 學習 IP→MAC，換了 MAC 就是中毒跡象 */
			ArpEnt *f = NULL, *old = &e->arp[0];
			for (int i = 0; i < 1024; i++) { if (e->arp[i].ip == p->arp_sip) { f = &e->arp[i]; break; } if (e->arp[i].t < old->t) old = &e->arp[i]; }
			if (!f) { old->ip = p->arp_sip; memcpy(old->mac, p->arp_smac, 6); old->t = now; }
			else if (memcmp(f->mac, p->arp_smac, 6) && (p->arp_op == 2 || grat || p->arp_op == 1)) {
				char m1[18], m2[18];
				mac_s(f->mac, m1); mac_s(p->arp_smac, m2); ip_s(p->arp_sip, a);
				int gw = e->c.gw_ip && e->c.gw_ip == p->arp_sip;
				emit(e, now, "arp-spoof", gw ? 5 : 4, a, m2, 1, "%s 的 MAC 由 %s 變成 %s%s", a, m1, m2, gw ? "（這是預設閘道！）" : "");
				memcpy(f->mac, p->arp_smac, 6); f->t = now;
			} else f->t = now;
		}
	}
	if (p->ipver == 4) {
		uint64_t bytes = (uint64_t)p->len * m;
		EACH cnt_add(slot(&T(bytes), p->sip), (uint32_t)(bytes > 0xffffffffu ? 0xffffffffu : bytes));
		if (!is_priv(p->dip) && !(p->dip >> 28 == 14) && p->dip != 0xffffffffu && is_priv(p->sip)) EACH cnt_add(slot(&T(up), p->sip), (uint32_t)bytes);
		if (e->c.own_ip && p->sip == e->c.own_ip && memcmp(p->smac, e->c.own_mac, 6)) { mac_s(p->smac, b); ip_s(p->sip, a); emit(e, now, "src-spoof", 4, a, b, 1, "來源是本機 IP，但 MAC 是 %s", b); }
		if (p->proto == 6) {
			int syn = (p->tcpflags & 18) == 2;
			if (syn && !ignored(e, p->sip)) {
				EACH set_add(slot(&T(hosts), p->sip), p->dip);
				EACH set_add(slot(&T(ports), (uint64_t)p->sip << 32 | p->dip), p->dport);
				EACH cnt_add(slot(&T(syn), p->dip), m);
				EACH cnt_add(slot(&T(rst_syn), p->sip), m);
				if (!is_priv(p->dip)) {   /* 信標追蹤 */
					Flow *f = NULL, *fr = &e->flow[0];
					for (int i = 0; i < 256; i++) { Flow *x = &e->flow[i]; if (x->used && x->src == p->sip && x->dst == p->dip && x->dport == p->dport) { f = x; break; } if (!x->used) fr = x; }
					if (!f) { f = fr; memset(f, 0, sizeof *f); f->used = 1; f->src = p->sip; f->dst = p->dip; f->dport = (uint16_t)p->dport; }
					if (f->n < 10) f->t[f->n++] = now; else { memmove(f->t, f->t + 1, 9 * sizeof f->t[0]); f->t[9] = now; }
				}
			}
			if (p->tcpflags & 4) EACH cnt_add(slot(&T(rst_rcv), p->dip), m);
			if (syn && (p->dport == 23 || p->dport == 21 || p->dport == 110 || p->dport == 143)) {
				ip_s(p->sip, a); ip_s(p->dip, b);
				emit(e, now, "plaintext", 2, a, b, 1, "TCP %d（%s）", p->dport, p->dport == 23 ? "Telnet" : p->dport == 21 ? "FTP" : p->dport == 110 ? "POP3" : "IMAP");
			}
		} else if (p->proto == 1 && p->icmp_type == 1008) {
			EACH set_add(slot(&T(sweep), p->sip), p->dip);
			EACH cnt_add(slot(&T(icmp), p->dip), m);
		} else if (p->proto == 17) {
			EACH cnt_add(slot(&T(udp), p->dip), m);
			if (p->dhcp_type == 1) { uint64_t c = mac64(p->dhcp_chaddr); EACH set_add(slot(&T(dhcp), 0), c); }
			if (p->dport == 161) { ip_s(p->sip, a); ip_s(p->dip, b); emit(e, now, "plaintext", 2, a, b, 1, "UDP 161（SNMP，v1/v2c 為明文）"); }
		}
	}
	if (p->ipver == 6 && p->icmp6_type == 1134) {
		if (!e->ra_have && !e->nrt) { memcpy(e->ra_first, p->smac, 6); e->ra_have = 1; }
		else if (!mac_in(e->rt, e->nrt, p->smac) && !(e->ra_have && !memcmp(e->ra_first, p->smac, 6))) { mac_s(p->smac, a); emit(e, now, "rogue-ra", 4, a, "", 1, "第二個發送 IPv6 路由器公告的設備"); }
	}
}

#define NVS(s) ((int)((s)->nv >= 48 ? (s)->n : (s)->nv))
static void eval(PktEng *e, double now, double win, int k)
{
	TabSet *t = &e->ts[k];
	char a[64], b[64];
	const PktCfg *c = &e->c;
	for (int i = 0; i < NSLOT; i++) {
		Slot *s = &t->hosts.s[i];
		if (s->used && NVS(s) >= c->scan_hosts) { ip_s((uint32_t)s->key, a); emit(e, now, "scan-hosts", 4, a, "", s->nv, "%.0f 秒內對 %d 台不同主機送出連線請求", win, s->nv); }
		s = &t->ports.s[i];
		if (s->used && NVS(s) >= c->scan_ports) { ip_s((uint32_t)(s->key >> 32), a); ip_s((uint32_t)s->key, b); emit(e, now, "scan-ports", 4, a, b, s->nv, "%.0f 秒內對 %s 嘗試 %d 個以上不同埠", win, b, s->nv); }
		else if (s->used && s->nv >= 12 && s->nv < (uint16_t)c->scan_ports && 0) {}
		s = &t->sweep.s[i];
		if (s->used && NVS(s) >= c->sweep_hosts) { ip_s((uint32_t)s->key, a); emit(e, now, "icmp-sweep", 3, a, "", s->nv, "%.0f 秒內 ping 了 %d 台不同主機", win, s->nv); }
		s = &t->dhcp.s[i];
		if (s->used && NVS(s) >= c->dhcp_starve) emit(e, now, "dhcp-starve", 4, "多個 MAC", "", s->nv, "%.0f 秒內有 %d 個不同 MAC 發 DHCP Discover", win, s->nv);
		s = &t->arpg.s[i];
		if (s->used && (int)s->n >= c->arp_gratuitous) { uint8_t m[6]; for (int k = 0; k < 6; k++) m[k] = (uint8_t)(s->key >> (8 * (5 - k))); mac_s(m, a); emit(e, now, "arp-gratuitous", 3, a, "", s->n, "%.0f 秒內 %u 個免費 ARP", win, s->n); }
		s = &t->arps.s[i];
		if (s->used && (int)s->n >= c->arp_storm) { uint8_t m[6]; for (int k = 0; k < 6; k++) m[k] = (uint8_t)(s->key >> (8 * (5 - k))); mac_s(m, a); emit(e, now, "arp-storm", 3, a, "", s->n, "%.0f 秒內 %u 個 ARP 請求", win, s->n); }
		s = &t->syn.s[i];
		if (s->used && (int)s->n >= c->syn_flood) { ip_s((uint32_t)s->key, b); emit(e, now, "syn-flood", 4, "多個來源", b, s->n, "%s 在 %.0f 秒內收到 %u 個連線請求", b, win, s->n); }
		s = &t->icmp.s[i];
		if (s->used && (int)s->n >= c->icmp_flood) { ip_s((uint32_t)s->key, b); emit(e, now, "icmp-flood", 3, "多個來源", b, s->n, "%s 在 %.0f 秒內收到 %u 個 ping", b, win, s->n); }
		s = &t->udp.s[i];
		if (s->used && (int)s->n >= c->udp_flood) { ip_s((uint32_t)s->key, b); emit(e, now, "udp-flood", 3, "多個來源", b, s->n, "%s 在 %.0f 秒內收到 %u 個 UDP 封包", b, win, s->n); }
		s = &t->rst_syn.s[i];
		if (s->used && (int)s->n >= c->rst_min) {
			Slot *r = slot(&t->rst_rcv, s->key);
			if (r && r->n * 10 >= s->n * 8) { ip_s((uint32_t)s->key, a); emit(e, now, "rst-ratio", 3, a, "", s->n, "%.0f 秒內 %u 次連線中有 %u 次被拒絕", win, s->n, r->n); }
		}
		s = &t->up.s[i];
		if (s->used && (double)s->n / 1048576.0 >= c->upload_mb) { ip_s((uint32_t)s->key, a); emit(e, now, "upload-volume", 3, a, "外部", 0, "%.0f 秒內往私有網段外送出約 %.0f MB", win, (double)s->n / 1048576.0); }
		s = &t->bytes.s[i];
		if (k == 0 && s->used) {
			uint32_t ip = (uint32_t)s->key;
			Base *bs = &e->base[ip % 512], *w = NULL;
			for (int k = 0; k < 512; k++) { Base *x = &e->base[(ip + (uint32_t)k) % 512]; if (x->ip == ip || x->ip == 0) { w = x; break; } }
			if (!w) w = bs;
			if (w->ip != ip) { memset(w, 0, sizeof *w); w->ip = ip; }
			double v = (double)s->n;
			if (w->n >= 6 && v >= c->spike_min_bytes) {
				double sd = sqrt(w->var + (0.1 * w->mean) * (0.1 * w->mean) + 1.0);
				if ((v - w->mean) / sd > 6.0) { ip_s(ip, a); emit(e, now, "traffic-spike", 3, a, "", 0, "%.0f 秒內 %.1f MB，平常約 %.1f MB", win, v / 1048576.0, w->mean / 1048576.0); }
			}
			double d = v - w->mean;
			w->n++;
			double al = w->n < 6 ? 1.0 / w->n : 0.2;
			w->mean += al * d;
			w->var = (1 - al) * (w->var + al * d * d);
		}
	}
	double pps_b = (double)t->bcast / win, pps_m = (double)t->mcast / win;
	if (pps_b >= c->bcast_pps) emit(e, now, "bcast-storm", 4, "網段", "", (int)pps_b, "廣播平均每秒 %.0f 個封包", pps_b);
	if (pps_m >= c->mcast_pps) emit(e, now, "mcast-storm", 3, "網段", "", (int)pps_m, "多播平均每秒 %.0f 個封包", pps_m);
	/* 週期性信標（只在主組評估） */
	for (int i = 0; k == 0 && i < 256; i++) {
		Flow *f = &e->flow[i];
		if (!f->used || f->n < c->beacon_min) continue;
		double sum = 0, sq = 0;
		int k = f->n - 1;
		for (int j = 1; j < f->n; j++) { double d = f->t[j] - f->t[j - 1]; sum += d; sq += d * d; }
		double mean = sum / k, var = sq / k - mean * mean;
		if (mean >= 3.0 && var >= 0 && sqrt(var) / mean < 0.1) {
			ip_s(f->src, a); ip_s(f->dst, b);
			emit(e, now, "beacon", 2, a, b, f->n, "每約 %.1f 秒連到 %s:%u（間隔變異 %.0f%%）", mean, b, f->dport, sqrt(var) / mean * 100);
		}
	}
	for (int i = 0; k == 0 && i < 256; i++) if (e->flow[i].used && now - e->flow[i].t[e->flow[i].n ? e->flow[i].n - 1 : 0] > 600) e->flow[i].used = 0;
	memset(t, 0, sizeof *t);
}
void pkt_eng_tick(PktEng *e, double now)
{
	if (!e->win_start) { e->win_start = now; return; }
	if (!e->win_start2) e->win_start2 = e->win_start - e->c.window / 2;       /* 第二組錯開半個視窗 */
	if (now - e->win_start >= e->c.window) { eval(e, now, now - e->win_start, 0); e->win_start = now; }
	if (now - e->win_start2 >= e->c.window) { eval(e, now, now - e->win_start2, 1); e->win_start2 = now; }
}
