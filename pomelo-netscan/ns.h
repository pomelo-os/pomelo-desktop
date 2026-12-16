/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ns.h — pomelo-netscan（網路探索）共用的型別與函式宣告
 *
 * 定位：給網路管理者在「自己有權管理的網路」上做資產盤點與診斷。只做唯讀探索：
 * 探測是否存活、列出開放埠、讀取服務自己公開的資訊、被動聆聽、由 MAC 與 TTL 推斷廠商與作業系統。
 * 不做：猜密碼、漏洞利用、拒絕服務、ARP 欺騙、封包注入、規避防火牆、掃描公網位址。
 */
#ifndef NS_H
#define NS_H
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdarg.h>
#include <pthread.h>
#include <netinet/in.h>

#ifndef NS_CORE_TEST
#include <pomelo.h>
#else
#define _(s) (s)
#endif
#ifndef N_
#define N_(s) (s)
#endif

#define NS_VERSION "1.0"
#define LEN_(a) (sizeof(a) / sizeof((a)[0]))
#define CLAMP_(v, a, b) ((v) < (a) ? (a) : (v) > (b) ? (b) : (v))
#define NS_UA "pomelo-netscan/" NS_VERSION " (inventory)"

/* ------------------------------------------------------------------ 資料模型 */
#define NS_MAXEV   64
#define NS_MAXPORT 64

typedef struct { char src[12], key[24], val[168]; } NsEv;      /* 一條證據：來源／欄位／原始內容 */
typedef struct { uint16_t port; uint8_t udp; char svc[20]; char info[108]; } NsPort;

enum { NS_CAT_UNKNOWN, NS_CAT_ROUTER, NS_CAT_SWITCH, NS_CAT_AP, NS_CAT_PRINTER, NS_CAT_CAMERA, NS_CAT_NAS,
       NS_CAT_PC_WIN, NS_CAT_PC_LINUX, NS_CAT_PC_MAC, NS_CAT_PHONE, NS_CAT_TV, NS_CAT_IOT, NS_CAT_SERVER, NS_CAT_VM, NS_CAT_N };

/* 發現方式（位元） */
enum { NS_VIA_ARP = 1, NS_VIA_ICMP = 2, NS_VIA_TCP = 4, NS_VIA_MDNS = 8, NS_VIA_SSDP = 16, NS_VIA_NBNS = 32,
       NS_VIA_NEIGH = 64, NS_VIA_LLDP = 128, NS_VIA_DHCP = 256, NS_VIA_SNMP = 512, NS_VIA_SELF = 1024, NS_VIA_ARPRAW = 2048 };
/* 與歷史比對的旗標 */
enum { NS_F_NEW = 1, NS_F_GONE = 2, NS_F_IPCHG = 4, NS_F_CONFLICT = 8, NS_F_SPOOF = 16, NS_F_KNOWN = 32, NS_F_HIDDEN = 64,
       NS_F_SELF = 128, NS_F_GW = 256, NS_F_FRAGILE = 512, NS_F_SWITCHMGMT = 1024, NS_F_LINKCHG = 2048 };

typedef struct NsDev {
	char mac[18], ip[46], ip_prev[46], name[96], vendor[64];
	char model[128]; char model_src[12]; int model_conf;
	char make[64];
	int cat, cat_conf; char cat_why[96];
	char os[96]; int os_conf; char os_alt[96]; int os_alt_conf;
	char loc_self[128];           /* 設備自述位置（IPP printer-location、SNMP sysLocation…） */
	char loc_guess[200]; int loc_conf; char loc_why[200];
	char uplink[96];              /* 上游交換器與埠，例如「SW1 / Gi1/0/3」 */
	char uplink_prev[96];         /* 上一次掃描的上游（連線有變時才有；比較模式用） */
	char group[80];               /* 群組鍵：同一個交換器埠、同一個 AP… */
	int ttl, hops, via, flags;
	int mac_rand;                 /* 隨機（本地管理）MAC：手機常見 */
	int nev, nport;
	NsEv ev[NS_MAXEV];
	NsPort ports[NS_MAXPORT];
	time_t first_seen, last_seen;
	char l_loc[96], l_name[64], l_owner[64], l_note[128];   /* 使用者標註 */
	char spoof_why[120];
	int dirty;
	int anom_score; char anom_why[3][112];                  /* 異常分數與主要原因（前三項） */
	int pol_bad, pol_new, pol_unspec;                       /* 埠政策：不允許的開放埠數、其中新開的、未規範的 */
} NsDev;

typedef struct { char ap_ip[46], ap_name[64], vendor[24]; int n; struct { uint8_t mac[6]; char iface[24]; int signal; } *cl; } NsApc;   /* AP 的無線用戶端清單（SNMP） */
typedef struct { char sw_ip[46], sw_name[64]; int nfdb; struct { uint8_t mac[6]; int port; int vlan; } *fdb; char (*portname)[40]; int nport; } NsFdb;
typedef struct { char server[16], mac[18], offered[16], mask[16], router[16], dns[16]; unsigned lease; } NsOffer;
typedef struct { char bssid[18], ssid[48]; int signal, freq, active; char sec[28]; } NsWifiApX;
typedef struct { time_t ts; char rule[24]; int sev; char src[64], dst[64]; int count; char detail[200]; } NsPktEvt;
typedef struct {
	char range[64], iface[24], self_ip[16], self_mac[18], gw_ip[16], gw_mac[18];
	NsOffer offers[8]; int noffer, dhcp_probed;
	NsWifiApX wifi[48]; int nwifi, wifi_checked;
	int raw_ok, scan_complete; time_t scan_time;
	char dns[3][46]; int ndns;
	NsPktEvt pev[96]; int npev; int pkt_watched; double pkt_pps_peak; unsigned long long pkt_total; int pkt_sampled;
	int lldp_seen, tls_deep, snmp_used;
	char gw_mac_prev[18];
	NsFdb fdb[6]; int nfdb;                                 /* 交換器 MAC 位址表（SNMP） */
	NsApc apc[8]; int napc;                                 /* AP 無線用戶端清單（SNMP；目前只支援 MikroTik 的註冊表） */
} NsEnv;
typedef struct { NsDev **d; int n, cap; pthread_mutex_t mu; NsEnv env; } NsDevs;
void nd_init(NsDevs *s);
void nd_free(NsDevs *s);
NsDev *nd_find_ip(NsDevs *s, const char *ip);
NsDev *nd_find_mac(NsDevs *s, const char *mac);
NsDev *nd_get(NsDevs *s, const char *ip, const char *mac, int create);   /* 沒有就建立（ip 或 mac 至少一個） */
int nd_ev(NsDev *d, const char *src, const char *key, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
const char *nd_ev_get(const NsDev *d, const char *src, const char *key);   /* 第一筆；沒有回傳 NULL */
void nd_port(NsDev *d, int port, int udp, const char *svc, const char *info);
NsPort *nd_find_port(NsDev *d, int port, int udp);
const char *ns_cat_name(int cat);       /* 已翻譯 */
const char *ns_cat_key(int cat);        /* json／csv 用的英文鍵 */
int ns_cat_from_key(const char *k);

/* ------------------------------------------------------------------ util.c */
void ns_mac_norm(const char *in, char *out);               /* 轉成小寫 aa:bb:cc:dd:ee:ff；失敗 out[0]=0 */
int ns_mac_parse(const char *s, uint8_t *b);
void ns_mac_str(const uint8_t *b, char *out);
int ns_mac_is_random(const char *mac);                     /* 本地管理位元 */
void ns_trim(char *s);
void ns_utf8_fix(char *s);
void ns_cpy(char *dst, size_t n, const char *src);
void ns_clean(char *s);                                    /* 控制字元換成空白、壓縮空白 */
int ns_strcasestr_has(const char *h, const char *needle);
int ns_mkdir_p(const char *path);
int ns_atomic_write(const char *path, const char *data, size_t len);
char *ns_read_file(const char *path, size_t *len);         /* 呼叫者 free；最多 16 MB */
const char *ns_data_dir(void);                             /* ~/.local/share/pomelo/netscan（已建立） */
const char *ns_conf_get(const char *key, const char *def); /* ~/.config/pomelo/netscan.conf 的簡單 key=value */
int ns_conf_int(const char *key, int def);
void ns_conf_set(const char *key, const char *val);
void ns_mask_mac(const char *mac, char *out);              /* aa:bb:cc:xx:xx:xx */
char *ns_json_esc(const char *s, char *out, size_t n);
void ns_mask_text(const char *s, char *out, size_t n);     /* 去識別化：主機名稱 */
long ns_ms(void);

/* 範圍與安全 */
typedef struct { uint32_t base; int prefix; } NsCidr;      /* IPv4，host byte order */
enum { NS_R_OK = 0, NS_R_BAD, NS_R_PUBLIC, NS_R_TOOBIG, NS_R_CONFIRM };
int ns_ip_parse(const char *s, uint32_t *ip);
void ns_ip_str(uint32_t ip, char *out);
int ns_ip_private(uint32_t ip);                            /* RFC1918、CGNAT、link-local、127/8 */
int ns_firewalld_active(void);                             /* 唯讀偵測：本機 firewalld 是否啟用（只用來在說明裡提醒） */
int ns_ip_allowed_str(const char *ip);                     /* 字串形式：私有 IPv4 才回 1（含 IPv6 ULA／link-local 判斷） */
int ns_range_parse(const char *s, NsCidr *c);              /* "10.0.0.0/24"、"10.0.0.5"、"10.0.0.1-10.0.0.40" 轉成涵蓋它的最小 CIDR；0 = 成功 */
int ns_range_check(const NsCidr *c);                       /* NS_R_OK／PUBLIC／TOOBIG（小於 /22）／CONFIRM（/22 到 /23） */
int ns_range_count(const NsCidr *c);
typedef struct { char name[24], ip[20]; char mac[18]; int prefix, wifi, up; uint32_t addr, net; } NsIface;
int ns_ifaces(NsIface *out, int max);                      /* 本機介面（只列有私有 IPv4 的） */

typedef struct { double rate; double tokens; long last; pthread_mutex_t mu; } NsLimiter;
void nl_init(NsLimiter *l, double per_sec);
void nl_take(NsLimiter *l, int stop_flag_unused);          /* 取一個令牌，必要時睡眠 */
int nl_try(NsLimiter *l);                                  /* 取不到回傳 0（單元測試用） */

/* ------------------------------------------------------------------ oui.c */
const char *ns_oui_lookup(const char *mac, char *out, size_t n);   /* 回傳廠商或 NULL；先查系統 ieee-data，再查內建表 */
int ns_oui_source(char *out, size_t n);                    /* 說明目前用的資料來源 */
int ns_oui_builtin_count(void);
void ns_oui_release(void);                                 /* 掃描結束後釋放載入的系統表 */
void ns_oui_set_path(const char *p);                       /* 測試用 */

/* ------------------------------------------------------------------ link.c：與封包分析器（pomelo-packets）互相關聯 */
int ns_valid_ip(const char *s);
int ns_valid_mac(const char *s);
int ns_valid_iface(const char *s);
void ns_clean_note(const char *in, char *out, size_t n);
int ns_packets_available(void);                                    /* PATH 有 pomelo-packets 才回 1 */
int ns_packets_prepare(const char *iface, const char *capture, const char *display, time_t since, time_t until, const char *note);   /* 0＝已啟動；絕不自動擷取 */
int ns_iface_for_ip(const NsDevs *s, const char *ip, char *iface, size_t n);
int ns_bpf_for_rule(const char *rule, const char *src, const char *dst, char *cap, size_t cn, char *disp, size_t dn);
int ns_bpf_for_ip_conflict(const char *ip, char *cap, size_t cn, char *disp, size_t dn);
extern char ns_show_device[64], ns_show_findings[16];            /* --show-device／--show-findings（已驗證） */

/* ------------------------------------------------------------------ ber.c／snmp.c */
typedef struct { uint8_t *p; size_t len, cap; int err; } NsBuf;
void nb_init(NsBuf *b);
void nb_free(NsBuf *b);
void nb_put(NsBuf *b, const void *d, size_t n);
void nb_byte(NsBuf *b, int v);
size_t ber_len_enc(uint8_t *out, size_t len);
void ber_tlv(NsBuf *b, int tag, const void *d, size_t n);          /* 寫 tag-length-value */
void ber_int(NsBuf *b, long long v);
void ber_str(NsBuf *b, const char *s, size_t n);
void ber_null(NsBuf *b);
int ber_oid_enc(NsBuf *b, const uint32_t *oid, int n);
/* 解碼：從 p[0..len) 讀一個 TLV；回傳整個 TLV 用掉的位元組數，失敗 -1 */
int ber_next(const uint8_t *p, size_t len, int *tag, const uint8_t **val, size_t *vlen);
int ber_oid_dec(const uint8_t *v, size_t n, uint32_t *oid, int max);
long long ber_int_dec(const uint8_t *v, size_t n);
int oid_str(const uint32_t *oid, int n, char *out, size_t sz);
int oid_parse(const char *s, uint32_t *oid, int max);

#define SNMP_MAXOID 40
typedef struct { uint32_t oid[SNMP_MAXOID]; int n; int tag; long long ival; uint8_t sv[320]; int slen; } NsVarbind;
typedef struct NsSnmpMsg { int ver; char community[96]; int pdu; long reqid; int err_status, err_idx; NsVarbind vb[24]; int nvb; } NsSnmpMsg;
/* pdu：0 GET、1 GETNEXT、5 GETBULK（ver 1＝v2c 才有） */
int snmp_encode(const NsSnmpMsg *m, const uint32_t (*oids)[SNMP_MAXOID], const int *ns, int nv, int maxrep, uint8_t *out, size_t cap);
int snmp_decode(const uint8_t *p, size_t len, NsSnmpMsg *m);
/* ver：0＝v1、1＝v2c、3＝v3（USM）。v3：auth 0 無、1 MD5（不安全，只為相容）、2 SHA-1、3 SHA-224、4 SHA-256、5 SHA-384、6 SHA-512；priv 0 無、1 AES-128、2 AES-192、3 AES-256（DES 不支援）。
 * 帳號與密碼只由使用者提供（檔案或環境變數），不上命令列、不寫日誌、不猜帳密。port 0＝161（測試時可改）。 */
typedef struct { int ver, timeout_ms, retries; char community[96]; char user[64], authpass[96], privpass[96]; int auth, priv, port; } NsSnmpCfg;
int snmp3_auth_parse(const char *s);
int snmp3_priv_parse(const char *s);
int snmp3_insecure(const NsSnmpCfg *c);
int snmp3_load_file(const char *path, NsSnmpCfg *c);
const char *snmp3_status(void);                    /* 最近一次 v3 失敗的白話原因（執行緒區域） */
int snmp3_request(const char *ip, const NsSnmpCfg *c, int pdu, const uint32_t (*oids)[SNMP_MAXOID], const int *ns, int nv, int maxrep, struct NsSnmpMsg *resp);
int snmp_pdu_body(const uint8_t *p, size_t len, int tag, struct NsSnmpMsg *m);
/* 對 ip 送 GET／GETNEXT（一次一個 OID）。成功回傳 0 並填 vb；沒回應回傳 -1，agent 回錯誤 -2 */
int snmp_get(const char *ip, const NsSnmpCfg *c, const uint32_t *oid, int n, NsVarbind *out);
int snmp_next(const char *ip, const NsSnmpCfg *c, const uint32_t *oid, int n, NsVarbind *out);
typedef int (*SnmpWalkCb)(const NsVarbind *vb, void *user);
int snmp_walk(const char *ip, const NsSnmpCfg *c, const char *root, int maxrows, SnmpWalkCb cb, void *user);
const char *snmp_vb_text(const NsVarbind *v, char *out, size_t n);    /* 字串或數字的文字形式 */
int snmp_collect(NsDev *d, const NsSnmpCfg *c);       /* 讀 sysDescr 等並寫成證據；回傳 0 成功 */
int snmp_fdb(NsDev *sw, const NsSnmpCfg *c, NsFdb *out);
void snmp_fdb_free(NsFdb *f);
int snmp_ap_clients(NsDev *ap, const NsSnmpCfg *c, NsApc *out);   /* 0＝取得；-1＝不支援這個廠商或沒有資料 */
int ns_is_wifi_port(const char *name);                           /* 埠／介面名稱像無線（wlan0、ath1、ra0…） */
int ns_snmp_ap_vendor_supported(const NsDev *d, char *vendor, size_t n);

/* ------------------------------------------------------------------ crypto.c（SNMPv3 用；自己實作，逐一用 RFC／FIPS／NIST 測試向量驗證） */
enum { NSH_NONE, NSH_MD5, NSH_SHA1, NSH_SHA224, NSH_SHA256, NSH_SHA384, NSH_SHA512 };
int ns_hash_len(int alg);
int ns_hash(int alg, const uint8_t *d, size_t n, uint8_t *out);
void ns_hmac(int alg, const uint8_t *key, size_t kl, const uint8_t *d, size_t n, uint8_t *out);
void ns_aes_encrypt_block(const uint8_t *key, int bits, const uint8_t *in, uint8_t *out);
void ns_aes_cfb(const uint8_t *key, int bits, const uint8_t *iv, const uint8_t *in, uint8_t *out, size_t n, int decrypt);
void usm_passkey(int alg, const char *pass, uint8_t *key);
void usm_localize(int alg, const uint8_t *ku, const uint8_t *eid, size_t el, uint8_t *kul);

/* ------------------------------------------------------------------ lldp.c */
typedef struct {
	int kind;                       /* 1 LLDP、2 CDP */
	char chassis[64], portid[64], portdesc[96], sysname[96], sysdesc[240], mgmt[46], model[96], platform[96];
	int vlan, ttl, caps;
	uint8_t src[6];
} NsLldp;
int lldp_decode(const uint8_t *frame, size_t len, NsLldp *out);   /* 整個乙太網路框（含 14 位元組標頭）；回傳 0 成功 */
int cdp_decode(const uint8_t *frame, size_t len, NsLldp *out);
const char *lldp_caps_str(int caps, char *out, size_t n);

/* ------------------------------------------------------------------ rules.c：作業系統與分類 */
void ns_infer_os(NsDev *d);
void ns_infer_cat(NsDev *d);
void ns_infer_model(NsDev *d);
void ns_infer_all(NsDev *d);
int ns_os_rule_count(void);
int ns_ttl_initial(int ttl);          /* 觀察到的 TTL → 推測的初始 TTL（64／128／255） */
const char *ns_port_name(int port, int udp);
const char *ns_port_purpose(int port);
int ns_port_list(const char *spec, uint16_t *out, int max);   /* common、top1000、1-1024,8080 */
int ns_port_common(uint16_t *out, int max);

/* ------------------------------------------------------------------ probe.c／disco.c：探測 */
typedef struct {
	int rate;              /* 每秒探測數上限 */
	int host_conc;         /* 同時掃描的主機數 */
	int port_conc;         /* 同一主機並行連線上限 */
	int connect_ms;        /* 單次連線逾時 */
	int retries;
	int udp_ok;
} NsSpeed;
extern const NsSpeed ns_speeds[3];    /* 0 溫和、1 標準、2 快速 */

int probe_tcp_ports(NsDev *d, const uint16_t *ports, int np, const NsSpeed *sp, NsLimiter *lim, volatile int *stop);
void probe_services(NsDev *d, const NsSpeed *sp, NsLimiter *lim, volatile int *stop);
int probe_ping(const char *ip, int timeout_ms, int *ttl);          /* ICMP echo（ping 子行程或 ICMP 資料報 socket）；1 = 有回應 */
void probe_tcp_fingerprint(NsDev *d, int port);                    /* 連線後讀 TCP_INFO：MSS、視窗縮放、選項 */
int http_get(const char *ip, int port, int tls, const char *path, char *out, size_t cap, int *status, int maxms);
int tls_peek_cert(const char *ip, int port, char *subj, size_t sn, char *issuer, size_t in, char *notafter, size_t nn, char *extra, size_t xn, int maxms);
int tls_try_version(const char *ip, int port, int ver);     /* 1 = 伺服器接受這個舊版本（0x0301 TLS1.0、0x0302 TLS1.1）；進階探測 */
int ns_cond_match(const NsDev *d, const char *cond);
int ipp_query(NsDev *d, int port, int tls);
int smb_probe(NsDev *d);
void nbns_probe_one(NsDev *d);

typedef struct NsDiscoverCfg {
	NsCidr range; int speed; int passive_secs; volatile int *stop;
	char iface[24];
} NsDiscoverCfg;
char *pm_run_ns(const char *cmd);
int disco_neigh(NsDevs *s, const NsCidr *r);                       /* /proc/net/arp 與 ip neigh（唯讀） */
int disco_mdns(NsDevs *s, const NsCidr *r, int secs, const char *iface_ip, volatile int *stop, int unicast_hosts);
int disco_ssdp(NsDevs *s, const NsCidr *r, int secs, const char *iface_ip, volatile int *stop);
int disco_dhcp_leases(NsDevs *s, const NsCidr *r);
int disco_wifi_scan(char *out, size_t n);                          /* 本機無線網卡看到的附近 AP（nmcli 快取，不觸發掃描） */
double wifi_est_distance(int signal_pct, int freq_mhz);             /* 粗估距離（公尺）；只用於本機到 AP */
typedef struct { char bssid[18], ssid[48]; int signal, freq, active; char sec[28]; } NsWifiAp;
int wifi_list(NsWifiAp *out, int max);
int wifi_parse(char *text, NsWifiAp *out, int max);                  /* nmcli -t 輸出的解析（可單元測試） */

/* 特權輔助程式（pomelo-netscan-helper） */
typedef struct { char path[256]; int ok; int via_pkexec; char why[160]; } NsHelperInfo;
int helper_available(NsHelperInfo *hi);                            /* 找得到而且有 CAP_NET_RAW 才算 */
int helper_arp(NsDevs *s, const NsCidr *r, const char *iface, int rate, volatile int *stop, int use_pkexec);
int helper_listen(NsDevs *s, const char *iface, int secs, volatile int *stop, int use_pkexec);
int helper_dhcp(NsDevs *s, const char *iface, int secs, volatile int *stop, int use_pkexec);
typedef void (*NsWatchCb)(void *user, const char *kind, char **f, int nf);   /* STAT／EVT／START／END 行 */
int helper_watch(const char *iface, int secs, int promisc, const char *own_ip, volatile int *stop, int use_pkexec, NsWatchCb cb, void *user);
int ns_default_gw(char *ip, size_t n);
int ns_read_dns(NsEnv *e);


/* ------------------------------------------------------------------ policy.c：埠政策 */
enum { PS_ALL, PS_CIDR, PS_CAT, PS_MAC, PS_LABEL };
enum { PV_UNSPEC, PV_ALLOW, PV_DENY };
typedef struct {
	int scope_kind; char scope_arg[96];
	int allow_only;               /* 1：只允許 ports 列的（其他都不允許）；0：禁止 ports 列的 */
	char ports[160];              /* 單一埠、區間、tcp:／udp: 前綴、服務名稱，逗號分隔 */
	int sev;                      /* 1 低 2 中 3 高 */
	char note[128];
	char ex_mac[18], ex_why[96]; time_t ex_until;   /* 例外：這台設備除外，寫理由，到期日（0 = 不到期） */
} PolRule;
typedef struct { char name[48]; int ver; int n; PolRule r[128]; } Policy;
typedef struct { int verdict; int rule; int sev; char why[240]; char how[200]; } PolVerdict;
int policy_parse(const char *text, Policy *p, char *err, size_t en);     /* 0 成功；拒絕過大或格式不對的輸入 */
int policy_format(const Policy *p, char *out, size_t n);
int policy_template(const char *name, Policy *p);                        /* office printer camera strict loose；0 成功 */
const char *policy_template_name(int i, const char **title);
int policy_load(Policy *p);                                              /* 沒有政策檔回傳 -1（p 清空） */
int policy_save(const Policy *p, const char *why);                       /* 原子寫入並記錄修改紀錄 */
PolVerdict policy_eval(const Policy *p, const NsDev *d, int port, int udp, time_t now);
int policy_ports(const Policy *p, uint16_t *out, int max);               /* 政策提到的 TCP 埠（掃描時一併探測） */
int ns_port_risk(int port, int udp, char *why, size_t n);                /* 0 低、1 中、2 高 */
int policy_port_match(const char *spec, int port, int udp);

/* ------------------------------------------------------------------ scan.c：整合 */
typedef struct {
	char range[64]; int speed; char ports[256]; int do_snmp; NsSnmpCfg snmp; int passive; int use_helper; int use_pkexec;
	int udp; int hops; int only_ip_set; char only_ip[46];
	char exclude[160];             /* 逗號分隔的 IP：完全不探測（例如脆弱設備、自己的監控主機） */
} NsScanOpt;
typedef struct {
	volatile int stop, done, phase, total, finished;
	char phase_name[64]; char msg[160];
	int found, ports_open;
	int helper_state;          /* 0 沒用、1 raw 輔助程式已用、2 降級 */
	char degrade[900];         /* 降級說明 */
	long t_start, t_end;
} NsProgress;
int ns_scan(NsDevs *s, const NsScanOpt *o, NsProgress *pg);
void ns_scan_opt_default(NsScanOpt *o);
void ns_post_process(NsDevs *s, NsProgress *pg);                   /* 交叉推論拓樸、位置 */


/* ------------------------------------------------------------------ find.c：發現項目（衝突、異常、政策、封包、安全評估） */
enum { FK_CONFLICT, FK_ANOMALY, FK_POLICY, FK_PACKET, FK_SECURITY, FK_HINT };
enum { AC_SERVICES, AC_CRYPTO, AC_WIRELESS, AC_DESIGN, AC_MGMT, AC_CONFLICT, AC_PACKET, AC_N };
typedef struct {
	char id[56], dup[72];
	int kind, cat, sev, conf;      /* sev：1 資訊 2 注意 3 警告（橘） 4 問題（紅） 5 嚴重 */
	int adv;                       /* 1 = 進階探測（需確認）才得到的結果 */
	char title[160], why[800], how[420], evidence[900], where[200], ctype[24];
	char macs[6][18], ips[6][46]; int ndev;
	int ignored; char ign_why[100];
	time_t first_seen;
} NsFinding;
typedef struct { NsFinding *f; int n, cap; } NsFindings;
typedef struct {
	int overall; char grade; int cat[AC_N], has[AC_N]; char top[AC_N][200]; int ncrit, nhigh, nmed, nlow;
	char headline[300];
} NsScore;
void fnd_free(NsFindings *F);
NsFinding *fnd_add(NsFindings *F, const char *id, const char *dup, int kind, int cat, int sev, int conf, const char *title);
void fnd_dev(NsFinding *f, const NsDev *d);
void find_where_of(NsFinding *f, NsDevs *s);
int fnd_pending_count(const NsFindings *F);
const char *ns_dev_title(const NsDev *d, char *out, size_t n);
const char *ns_dev_where(const NsDev *d, char *out, size_t n);
void find_conflicts(NsDevs *s, NsFindings *F);
void find_anomalies(NsDevs *s, NsDevs *prev, NsFindings *F);
void find_policy(NsDevs *s, const Policy *pol, NsDevs *prev, NsFindings *F);
void find_packets(NsDevs *s, NsFindings *F);
void find_assess(NsDevs *s, NsFindings *F);
void find_all(NsDevs *s, NsDevs *prev, const Policy *pol, NsFindings *F);   /* 全部跑、去重、套用忽略、排序 */
void assess_score(const NsFindings *F, const NsEnv *env, NsScore *out);
const char *assess_formula_text(void);
const char *ns_cat_assess_name(int ac);
int anom_rule_count(void);
void anom_baseline_hint(char *out, size_t n);
/* 輔助：找空 IP、IP 規劃、為何連不上 */
typedef struct { char ip[16]; int how; } NsFreeIp;                    /* how：0 未確認、1 ARP／探測確認沒人 */
int free_ip_find(NsDevs *s, const NsCidr *r, int count, NsFreeIp *out, int use_helper, const char *iface);
int ip_plan_text(NsDevs *s, char *out, size_t n, int csv);
typedef struct { int ok; char step[120], detail[240]; } NsWhyStep;
int why_unreachable(const char *ip, NsDevs *s, NsWhyStep *out, int max);
int local_fix_plan(const char *kind, char *out, size_t n);           /* kind：renew、static:<ip>；回傳說明文字（不執行） */
int local_fix_apply(const char *kind, char *out, size_t n);          /* 需要 POMELO_NETSCAN_FIX_WRITE=1；POMELO_NETSCAN_DRYRUN=1 只印指令 */
int conflict_hist_update(const NsFindings *F, int *nopen);
int conflict_hist_list(char *out, size_t n);

/* ------------------------------------------------------------------ topo.c */
typedef struct { char name[80]; char kind[12]; int ndev; int first; } NsGroup;
void topo_infer(NsDevs *s);
int topo_fdb_ingest(NsDevs *s, NsDev *sw, const NsFdb *f);
void topo_labels_infer(NsDevs *s);

/* ------------------------------------------------------------------ store.c */
typedef struct { char mac[18], loc[96], name[64], owner[64], note[128]; } NsLabel;
int store_label_set(const char *mac, const char *loc, const char *name, const char *owner, const char *note);   /* 0 成功 */
int store_label_get(const char *mac, NsLabel *out);
int store_labels_apply(NsDevs *s);
int store_known_set(const char *mac, int known);
int store_known_has(const char *mac);
int store_hidden_set(const char *mac, int hidden);
int store_hidden_has(const char *mac);
int store_load_last(NsDevs *s);                                    /* 載入上次掃描的設備快照（沿用 flags 無） */
int store_save_last(NsDevs *s);
typedef struct { int nnew, ngone, nipchg, nconf, nspoof; } NsDiff;
int store_diff(NsDevs *cur, NsDevs *prev, NsDiff *out, int scan_complete);
int store_history_append(const NsDevs *s, const char *range, const NsDiff *df);
int store_history_prune(int keep_days);
int store_forget(const char *mac);
int store_ignore_set(const char *key, time_t until, const char *why);        /* until = -1 取消忽略；0 = 永久 */
int store_ignore_has(const char *key, time_t now, char *why, size_t wn);
int store_baseline_save(NsDevs *s);
int store_baseline_load(NsDevs *s);
int store_env_save(const NsDevs *s);
int store_env_load(NsDevs *s);
int store_snap_list(time_t *out, int max);                       /* 歷史快照時間（新到舊） */
int store_snap_load(NsDevs *s, time_t ts);
void store_set_dir(const char *dir);

/* ------------------------------------------------------------------ export.c */
int export_csv(const NsDevs *s, FILE *f, int anon);
int export_json(const NsDevs *s, FILE *f, int anon, int full);
int export_html(const NsDevs *s, FILE *f, int anon, const char *title);
int export_dev_json(const NsDev *d, FILE *f, int anon);
void json_str(FILE *f, const char *s);
/* 報告：一頁式網路狀態摘要與安全評估 */
typedef struct { int total, online, nnew, ngone, nconf, nunknown, ndanger, ndhcp, npol, nano, npkt, nipchg; } NsCounts;
void ns_counts(const NsDevs *s, const NsFindings *F, NsCounts *c);
int report_text(const NsDevs *s, const NsFindings *F, const NsScore *sc, FILE *f, int color, int full);       /* 終端機一屏可讀 */
int report_json(const NsDevs *s, const NsFindings *F, const NsScore *sc, FILE *f, int anon);
int report_html(const NsDevs *s, const NsFindings *F, const NsScore *sc, FILE *f, int anon, int full);
int report_pdf(NsDevs *s, const NsFindings *F, const NsScore *sc, const char *path, int anon);                 /* A4 單頁 */
int summary_write_file(const NsScore *sc, const NsCounts *c);                                                  /* ~/.local/share/pomelo/netscan/summary.json */
int assess_exit_code(const NsScore *sc);

/* 整合流程：掃描 → 與歷史比對 → 發現項目 → 評分 → 存檔（CLI 與 GUI 共用） */
int ns_run_full(NsDevs *cur, NsDevs *prev, NsDevs *base, const NsScanOpt *o, NsProgress *pg, NsFindings *F, NsScore *sc, NsDiff *df);
int load_pkt_events(NsDevs *d);                                                           /* 讀 packet-events.tsv 進 env.pev（命令列與視窗共用） */
int ns_load_cached(NsDevs *cur, NsDevs *prev);
int ns_load_at(NsDevs *cur, NsDevs *prev, int idx);                                       /* 歷史快照 idx（0＝最近一次）與前一份比較；沒有回傳 -1 */                                       /* 載入最近一次掃描（含證據）；沒有回傳 -1 */
void ns_analyze(NsDevs *cur, NsDevs *prev, NsDevs *base, NsFindings *F, NsScore *sc, int persist);
void ns_notify(const char *title, const char *body);
int ns_notify_throttled(const char *key, int secs, const char *title, const char *body);
const char *ns_notice_text(void);
/* cli.c */
int ns_cli_main(int argc, char **argv);
#endif
