/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pk.h — pomelo-packets（封包分析器）共用型別與函式宣告
 *
 * 定位：給網管在「自己有權管理或已取得授權的網路」上做封包擷取與分析（含 RTP／VoIP 品質）。
 * 全部自己實作（pcap／pcapng、協定解析、顯示過濾、BPF 編譯、RTP 統計），不使用 libpcap／Wireshark 程式碼。
 * 預設只做統計；把 RTP 還原成可聽音訊或影像前，必須取得授權確認並寫入稽核紀錄（見 priv.c、media.c）。
 */
#ifndef PK_H
#define PK_H
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdarg.h>
#include <pthread.h>

#ifndef PK_NOGUI
#include <pomelo.h>
#else
#define _(s) (s)
#endif
#ifndef N_
#define N_(s) (s)
#endif

#define PK_VERSION "0.41"
#define PK_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define PK_MAXREC (40u * 1000u * 1000u)         /* 最多索引的封包數（記憶體上限：約 1.3 GB 索引） */
#define PK_MAXPKT (16u << 20)                    /* 單一封包最大擷取長度 */

/* ------------------------------------------------------------------ 檔案與擷取緩衝（pcapio.c） */
enum { PK_LT_ETH = 1, PK_LT_RAW = 101, PK_LT_RADIOTAP = 127, PK_LT_SLL = 113, PK_LT_SLL2 = 276, PK_LT_IP = 228, PK_LT_IP6 = 229, PK_LT_LOOP = 108, PK_LT_RAW12 = 12 };
enum { PKF_BOOK = 1, PKF_MARK = 2, PKF_REF = 4 };
typedef struct { uint64_t off; uint64_t ts; uint32_t cap, len; uint16_t link, flags; } PkRec;   /* 32 位元組索引項（ts 為奈秒） */
typedef struct { uint32_t idx; char *text; } PkComment;
typedef struct PkCap {
	uint8_t *buf; size_t buflen, bufcap; int mapped; size_t maplen;     /* 資料區：mmap（唯讀檔）或 malloc（擷取中／解壓） */
	PkRec *rec; size_t n, cap, base;                                     /* base：環形緩衝丟掉的封包數（編號從 base+1 起） */
	PkComment *com; int ncom;
	uint64_t dropped;                                                    /* 核心回報的丟包數 */
	int linktype;                                                        /* 檔案第一個介面的 linktype */
	int truncated;                                                       /* 1＝檔案有損毀或超過上限，只載入一部分 */
	char path[512];
	pthread_mutex_t mu;
} PkCap;
void pk_cap_init(PkCap *c);
void pk_cap_free(PkCap *c);
void pk_cap_clear(PkCap *c);
int pk_open(PkCap *c, const char *path, char *err, size_t en);          /* pcap、pcapng、.gz；0＝成功 */
int pk_cap_add(PkCap *c, uint64_t ts_ns, const uint8_t *data, uint32_t cap, uint32_t len, int link);
void pk_cap_ring_trim(PkCap *c, size_t max_bytes);                       /* 環形緩衝：只留最後 max_bytes */
const uint8_t *pk_data(const PkCap *c, size_t i);
const char *pk_comment_get(const PkCap *c, uint32_t idx);
void pk_comment_set(PkCap *c, uint32_t idx, const char *text);
enum { PK_FMT_PCAP, PK_FMT_PCAPNG, PK_FMT_PCAPNS };
int pk_write(const PkCap *c, const char *path, const uint32_t *idx, size_t n, int fmt, int encrypt_pass_fd, char *err, size_t en);
int pk_encrypt_file(const char *path, const char *pass, char *err, size_t en);   /* gpg 對稱加密（需要 gpg） */
int pk_pcap_header(uint8_t *out24, int link, int snaplen);               /* 奈秒 pcap 檔頭 */
size_t pk_pcap_rec(uint8_t *out16, uint64_t ts_ns, uint32_t cap, uint32_t len);

/* ------------------------------------------------------------------ 解析（dissect.c） */
enum { PL_ETH = 1, PL_VLAN = 2, PL_ARP = 4, PL_IP = 8, PL_IPV6 = 16, PL_ICMP = 32, PL_ICMP6 = 64, PL_TCP = 128, PL_UDP = 256, PL_DNS = 512,
       PL_HTTP = 1 << 10, PL_TLS = 1 << 11, PL_SIP = 1 << 12, PL_SDP = 1 << 13, PL_RTP = 1 << 14, PL_RTCP = 1 << 15, PL_DHCP = 1 << 16, PL_NTP = 1 << 17,
       PL_SNMP = 1 << 18, PL_MDNS = 1 << 19, PL_SSDP = 1 << 20, PL_NBNS = 1 << 21, PL_LLDP = 1 << 22, PL_CDP = 1 << 23, PL_STP = 1 << 24, PL_QUIC = 1 << 25,
       PL_WG = 1 << 26, PL_MQTT = 1 << 27, PL_SYSLOG = 1 << 28, PL_ESP = 1 << 29, PL_AH = 1 << 30, PL_GRE = 1u << 31 };
#define PL2_VXLAN 1ull   /* 第二組位元（layers2） */
#define PL2_DHCP6 2ull
#define PL2_LLMNR 4ull
#define PL2_SRTP  8ull
#define PL2_DATA  16ull
#define PL2_TUNNEL 32ull
#define PL2_80211 64ull
enum { PKP_FRAME, PKP_ETH, PKP_ARP, PKP_IP, PKP_IPV6, PKP_ICMP, PKP_ICMP6, PKP_TCP, PKP_UDP, PKP_DNS, PKP_HTTP, PKP_TLS, PKP_SIP, PKP_SDP, PKP_RTP, PKP_RTCP,
       PKP_DHCP, PKP_NTP, PKP_SNMP, PKP_MDNS, PKP_SSDP, PKP_NBNS, PKP_LLDP, PKP_CDP, PKP_STP, PKP_QUIC, PKP_WG, PKP_MQTT, PKP_SYSLOG, PKP_ESP, PKP_AH, PKP_GRE,
       PKP_VXLAN, PKP_DHCP6, PKP_LLMNR, PKP_DATA, PKP_SRTP, PKP_80211, PKP_OTHER, PKP_N };
typedef struct {
	uint64_t layers, layers2;
	int proto;                       /* 欄位「協定」顯示的最上層 */
	uint32_t len, caplen; uint64_t ts;
	uint8_t smac[6], dmac[6]; uint16_t ethtype; int nvlan; uint16_t vlan[2];
	int af;                          /* 0 無、4、6 */
	uint8_t sip[16], dip[16];
	uint8_t ipproto, ttl, tos; uint16_t ipid, iplen; uint8_t frag;
	uint16_t sport, dport;
	uint32_t seq, ack; uint16_t tflags, win; uint32_t tcplen; uint8_t tcphl; int has_ts; uint32_t tsval, tsecr; int wscale;
	uint16_t udplen;
	const uint8_t *l4; uint32_t l4len;       /* 傳輸層酬載 */
	uint16_t arp_op; uint8_t arp_sha[6], arp_tha[6], arp_spa[4], arp_tpa[4];
	uint8_t icmp_type, icmp_code;
	uint16_t dns_id; uint8_t dns_resp, dns_rcode; char dns_qname[128]; uint16_t dns_qtype; uint16_t dns_an;
	char http_method[16], http_uri[160], http_host[80], http_ctype[56]; int http_status;
	uint8_t tls_type, tls_hs; uint16_t tls_ver; char tls_sni[100]; uint16_t tls_cipher;
	char sip_method[20]; int sip_status; char sip_callid[100], sip_from[100], sip_to[100], sip_cseq[40], sip_ctype[40];
	const uint8_t *sip_body; uint32_t sip_bodylen;
	uint8_t rtp_ver, rtp_pt, rtp_marker, rtp_cc; uint16_t rtp_seq; uint32_t rtp_ts, rtp_ssrc; const uint8_t *rtp_pay; uint32_t rtp_paylen; int rtp_heur; int rtp_srtp;
	uint8_t rtcp_pt; uint32_t rtcp_ssrc;
	uint8_t dhcp_type; uint32_t dhcp_xid; uint8_t dhcp_mac[6]; uint8_t dhcp_yi[4], dhcp_sid[4];
	char name[64];                    /* LLDP／CDP／NBNS 等的名稱摘要 */
	char info[220];
} PkDis;

typedef struct { int depth, off, len; char key[40]; char fv[100]; char text[220]; } PkField;
typedef struct { PkField *f; int n, cap; } PkTree;
void pk_tree_free(PkTree *t);

/* 已知的 RTP／RTCP 端點與「解碼為…」覆寫 */
typedef struct { int af; uint8_t ip[16]; uint16_t port; uint8_t kind; uint8_t npt; struct { uint8_t pt; char name[20]; uint32_t rate; } map[10]; int heur; int from_sdp; } PkEp;
typedef struct { PkEp *e; int n, cap; int *hash; int hcap; uint16_t decode_as[16][2]; int ndec; } PkReg;    /* decode_as：{UDP 埠, PKP_*} */
void pk_reg_free(PkReg *r);
PkEp *pk_reg_find(const PkReg *r, int af, const uint8_t *ip, uint16_t port);
PkEp *pk_reg_add(PkReg *r, int af, const uint8_t *ip, uint16_t port, int kind);

int pk_dissect(const PkReg *reg, const PkRec *r, const uint8_t *data, PkDis *d, PkTree *t);
const char *pk_proto_name(int p);
const char *pk_ip_str(int af, const uint8_t *ip, char *out, size_t n);
const char *pk_mac_str(const uint8_t *m, char *out, size_t n);
const char *pk_ts_str(uint64_t ns, char *out, size_t n);                 /* 本地時間 YYYY-MM-DD HH:MM:SS.mmm */
const char *pk_pt_name(int pt, uint32_t *rate);                           /* 靜態負載類型名稱 */
int pk_rtp_plausible(const uint8_t *p, uint32_t n, int *srtp_hint);
int pk_sip_parse(const uint8_t *p, uint32_t n, PkDis *d);                 /* 解 SIP 起始行與標頭；非 SIP 回 -1 */
void pk_hexdump(const uint8_t *p, size_t n, char *out, size_t outn);

/* ------------------------------------------------------------------ 顯示過濾（filter.c） */
typedef struct PkFilter PkFilter;
PkFilter *pk_filter_compile(const char *expr, char *err, size_t en, int *errpos);
int pk_filter_eval(const PkFilter *f, const PkDis *d);
void pk_filter_free(PkFilter *f);
const char *pk_filter_field_name(int i, const char **kind);               /* 自動完成用 */
int pk_filter_nfields(void);

/* ------------------------------------------------------------------ BPF 編譯（bpf.c） */
typedef struct { uint16_t code; uint8_t jt, jf; uint32_t k; } PkBpfInsn;
int pk_bpf_compile(const char *expr, PkBpfInsn *prog, int maxn, char *err, size_t en);   /* 回傳指令數，<0 失敗 */
int pk_bpf_run(const PkBpfInsn *prog, int n, const uint8_t *pkt, uint32_t len);        /* 使用者空間直譯（測試用） */
int pk_name_ok(const char *s);                                            /* 網卡名稱白名單字元 */

/* ------------------------------------------------------------------ 分析（analyze.c） */
enum { EX_RETRANS = 1, EX_FAST = 2, EX_DUPACK = 4, EX_ZEROWIN = 8, EX_WINFULL = 16, EX_OOO = 32, EX_RST = 64, EX_SYNFAIL = 128, EX_KEEPALIVE = 256,
       EX_DNSERR = 512, EX_HTTPERR = 1024, EX_ICMPERR = 2048, EX_RTPLOSS = 4096, EX_SIPERR = 8192, EX_ARPDUP = 16384, EX_TLSALERT = 32768 };
typedef struct { uint8_t proto; uint8_t pad; uint16_t ex; uint32_t stream; uint32_t sk, dk; } PkMeta;     /* 每個封包 16 位元組 */
typedef struct { uint8_t af; uint8_t a[16], b[16]; uint16_t pa, pb; int proto; uint64_t pk[2], by[2]; uint64_t t0, t1; uint32_t id; int syn, synack, rst, fin; double rtt; uint32_t bytes_dup; } PkConv;
typedef struct { uint8_t af; uint8_t a[16]; uint64_t txp, rxp, txb, rxb; } PkEnd;
typedef struct { int proto; uint64_t pk, by; } PkHier;
typedef struct { uint32_t pkt; uint16_t ex; char text[120]; } PkExpert;

typedef struct {                           /* 一條 RTP 串流 */
	int id; int af; uint8_t sip[16], dip[16]; uint16_t sport, dport; uint32_t ssrc; int pt; char codec[24]; uint32_t rate;
	int heur, srtp, from_sdp;
	uint64_t pk, bytes; uint32_t base_seq, max_seq; uint32_t cycles; int64_t expected; int64_t lost; uint32_t dup, ooo, seqjump;
	double jitter, jitter_max, jitter_sum; uint64_t jit_n;
	double delta_max, delta_sum; uint64_t delta_n;
	uint64_t t0, t1, last_arr; double last_arr_d; uint32_t last_ts; int have_last; uint32_t last_seq;
	double mos, rfactor; int lamp;      /* 0 綠 1 橘 2 紅 */
	uint32_t *pkts; size_t npk, cappk;   /* 封包編號（0 起算） */
	/* 時間序列：每 100 ms 一格（遺失、最大抖動） */
	float *ts_jit, *ts_delta; uint16_t *ts_loss; int nbin;
	int call; int dtmf; int sr_seen; double rtcp_loss_pct; double rtcp_jitter_ms; int rtcp_rr;
	char note[100];
} PkRtp;
typedef struct { uint64_t t; int dir; int kind; char text[200]; uint32_t pkt; char from[48], to[48]; } PkSipMsg;
typedef struct {
	int id; char callid[100], from[100], to[100]; uint64_t t0, t_ans, t1; int state;   /* 0 進行中 1 成功 2 忙線 3 拒絕 4 取消 5 無應答 6 進行中（已接通未結束）7 失敗 */
	int final_code;
	int af; uint8_t caller[16], callee[16]; uint16_t sipport;
	PkSipMsg *msg; int nmsg, capmsg;
	char codec[40]; int sdp_n; struct { int af; uint8_t ip[16]; uint16_t port; int who; char pts[80]; int ptime; int sendrecv; char media[8]; } sdp[4];
	int rtp[8], nrtp; char hint[600]; int has_secure;
} PkCall;

typedef struct PkAn {
	PkMeta *meta; size_t nmeta, cap_meta;
	PkReg reg;
	PkConv *conv; int nconv, capconv; int *chash; int chcap;
	PkEnd *end; int nend, capend; int *ehash; int ehcap;
	PkHier hier[PKP_N];
	PkExpert *ex; int nex, capex; int ex_counts[16];
	PkRtp **rtp; int nrtp, caprtp;
	PkCall *call; int ncall, capcall;
	uint64_t t0, t1; uint64_t tot_bytes; size_t done;
	uint32_t len_hist[12];
	void *tcp;                     /* 內部：TCP 狀態 */
	void *cand;                    /* 內部：RTP 候選 */
	void *arp;
	int phase1_done;
	double mos_warn, mos_bad;
} PkAn;
void pk_an_init(PkAn *a);
void pk_an_free(PkAn *a);
void pk_an_run(PkAn *a, const PkCap *c, size_t from, size_t to, void (*prog)(void *, double), void *ud);   /* 兩段式：先登記訊令與 RTP，再統計 */
const char *pk_expert_name(int bit);
double pk_mos(double loss_pct, double jitter_ms, const char *codec, double *rfactor);
const char *pk_call_state_name(int s);
uint64_t pk_call_end(const PkAn *a, const PkCall *c);
void pk_call_hints(PkAn *a, PkCall *c);
PkRtp *pk_rtp_by_id(PkAn *a, int id);
int pk_sdp_parse(const char *body, size_t n, PkCall *c, int who);
const char *pk_sip_reason(int code);
/* 追蹤串流 */
typedef struct { int dir; uint32_t rel; uint32_t len; int gap; const uint8_t *p; uint32_t pkt; } PkSeg;
typedef struct { PkSeg *s; int n; uint64_t bytes[2]; int gaps; char ends[2][80]; } PkFollow;
int pk_follow_tcp(const PkAn *a, const PkCap *c, uint32_t stream, PkFollow *f);
int pk_follow_udp(const PkAn *a, const PkCap *c, uint32_t flow, PkFollow *f);
void pk_follow_free(PkFollow *f);
uint32_t pk_stream_of(const PkAn *a, size_t pkt);

/* ------------------------------------------------------------------ 授權、稽核、去識別化（priv.c）與媒體還原（media.c） */
typedef struct { int granted; char who[64]; } PkAuth;      /* 每個工作階段（每次開啟的擷取）各自一份，預設未授權 */
void pk_audit(const char *action, const char *target, const char *detail);        /* 只記時間、動作、串流，不含內容 */
char *pk_audit_read(void);                                                          /* 整份稽核紀錄文字（呼叫者 free） */
int pk_audit_clear(void);
const char *pk_audit_path(void);
void pk_anon_text(char *s, size_t n);                                              /* 遮蔽 IP 末段、MAC 後半、SIP 帳號與號碼中間數字、主機名稱 */
const char *pk_conf_get(const char *key, const char *def);
void pk_conf_set(const char *key, const char *val);
int pk_conf_int(const char *key, int def);
int pk_notice_accepted(void);
void pk_notice_accept(void);
typedef struct { int16_t *pcm; size_t n; int rate; size_t lost_fill, late, dtmf_n; char dtmf[64]; uint64_t dtmf_t[64]; int unsupported; char why[120]; } PkAudio;
enum { PK_MIX_A, PK_MIX_B, PK_MIX_BOTH, PK_MIX_STEREO };
/* 所有還原都要 auth->granted，否則回 -13（EACCES）並寫入稽核紀錄「拒絕」 */
int pk_media_audio(const PkAn *a, const PkCap *c, PkRtp *s, const PkAuth *auth, int jb_ms, PkAudio *out);
int pk_media_wav(const PkAudio *a0, const PkAudio *a1, int mode, const char *path, const char *meta, const PkAuth *auth, char *err, size_t en);
int pk_media_video(const PkAn *a, const PkCap *c, PkRtp *s, const PkAuth *auth, const char *path, char *err, size_t en);
int pk_media_payload(const PkAn *a, const PkCap *c, PkRtp *s, const PkAuth *auth, const char *path, char *err, size_t en);
void pk_audio_free(PkAudio *a);
int pk_audio_play(const PkAudio *a, int *pid);     /* 呼叫 paplay／pw-play／aplay，不經 shell */

#endif
