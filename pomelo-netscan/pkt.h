/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pkt.h — 封包標頭解碼與異常偵測引擎（只看標頭與統計，不儲存 payload） */
#ifndef NS_PKT_H
#define NS_PKT_H
#include <stdint.h>
#include <stddef.h>
#include <time.h>

typedef struct {
	uint8_t smac[6], dmac[6];
	int vlan_tags;                 /* 0、1、2（雙重標籤＝可能的 VLAN 跳躍） */
	uint16_t ethertype;            /* 去掉 VLAN 之後 */
	int len;
	int ipver;                     /* 0、4、6 */
	uint32_t sip, dip;             /* IPv4（host order） */
	uint8_t s6[16], d6[16];
	int proto, ttl, ip_total;
	int sport, dport, tcpflags;    /* tcpflags：FIN=1 SYN=2 RST=4 PSH=8 ACK=16 URG=32 */
	int arp_op; uint32_t arp_sip, arp_tip; uint8_t arp_smac[6];
	int icmp_type, icmp6_type;
	int dhcp_type;                 /* 1 Discover … */
	uint8_t dhcp_chaddr[6];
	int bpdu;                      /* 1 = STP BPDU */
	int malformed; char mal_why[48];
	int is_bcast, is_mcast;
} NsPkt;
int pkt_decode(const uint8_t *f, size_t len, NsPkt *p);   /* 0 = 解得出基本標頭 */

typedef struct { time_t ts; char rule[24]; int sev; char src[64], dst[64]; int count; char detail[200]; } PktEvt;
/* sev：1 資訊、2 低、3 中、4 高、5 嚴重 */
typedef struct {
	double window;                 /* 統計視窗秒數（預設 10） */
	int arp_gratuitous, arp_storm, scan_hosts, scan_ports, sweep_hosts, dhcp_starve, bcast_pps, mcast_pps,
	    syn_flood, icmp_flood, udp_flood, rst_min, spike_min_bytes, upload_mb, beacon_min;
	uint32_t own_ip; uint8_t own_mac[6];
	uint32_t gw_ip;                /* 0 = 不知道 */
	int max_pps;                   /* 超過就抽樣降級（0 = 不限） */
} PktCfg;
void pkt_cfg_default(PktCfg *c);
typedef void (*PktCb)(void *user, const PktEvt *e);
typedef struct PktEng PktEng;
PktEng *pkt_eng_new(const PktCfg *c, PktCb cb, void *user);
void pkt_eng_free(PktEng *e);
void pkt_eng_feed(PktEng *e, const NsPkt *p, double now);
void pkt_eng_tick(PktEng *e, double now);                /* 到視窗結尾就評估並重置 */
void pkt_eng_known_switch(PktEng *e, const uint8_t *mac); /* 已知交換器：它的 BPDU 不報 */
void pkt_eng_known_router(PktEng *e, const uint8_t *mac); /* 已知路由器：它的 RA 不報 */
void pkt_eng_ignore(PktEng *e, uint32_t ip);              /* 已知監控系統／本工具：不算掃描來源 */
void pkt_eng_set_mult(PktEng *e, int mult);                /* 抽樣時每個封包代表幾個 */
uint64_t pkt_eng_total(const PktEng *e);
const char *pkt_rule_title(const char *rule);
const char *pkt_rule_advice(const char *rule);
#endif
