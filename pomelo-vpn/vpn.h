/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vpn.h — Pomelo VPN 伺服器精靈（pomelo-vpn）的核心
 *
 * 最重要的原則：VPN 伺服器是對外開放的服務，設定錯誤會讓整個內網暴露，CA 私鑰外洩等於全盤失守。
 *   - 所有值先驗證（vp_valid_*）才會進設定檔；特權輔助程式只接受結構化參數並自行產生設定檔，不接受任意設定文字
 *   - 預設值一律是安全的（現代加密、tls-crypt、EC 憑證、降權、撤銷清單）
 *   - 不執行 shell：所有外部指令用 argv 陣列
 *   - 密碼、auth key 只經標準輸入或環境變數傳給子行程，不上命令列、不寫檔、不進日誌
 * 核心不需要 libpomelo 與顯示器：命令列、特權輔助程式、單元測試、圖形介面共用。 */
#ifndef VPN_H
#define VPN_H
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <time.h>
#include <sys/types.h>

#ifdef VP_USE_PM_TR
const char *pm_tr(const char *s);
#define _(s) pm_tr(s)
#endif
#ifndef _
#define _(s) (s)
#endif
#ifndef N_
#define N_(s) (s)
#endif
#define VP_VERSION "0.43"
#define LEN_(a) (sizeof(a) / sizeof((a)[0]))

/* ---- 固定位置（輔助程式與讀取端共用；測試用 POMELO_VPN_ROOT 只在非特權的讀取端有效） */
#define VP_NAME        "pomelo"                          /* 伺服器名稱：單元 openvpn-server@pomelo */
#define VP_CONF_DIR    "/etc/openvpn/server"
#define VP_CONF_FILE   "/etc/openvpn/server/pomelo.conf"
#define VP_PKI_DIR     "/etc/openvpn/pomelo-pki"
#define VP_PUB_DIR     "/var/lib/pomelo-vpn"             /* 公開資訊（不含任何祕密）：info.conf、clients.tsv、certs.txt、crl.pem */
#define VP_RUN_DIR     "/run/openvpn-server"
#define VP_RUN_PRIV    "/run/pomelo-vpn"                 /* 降權後的 openvpn 可以寫入的資料夾（狀態檔）；開機時由 tmpfiles.d 建立 */
#define VP_STATUS_FILE "/run/pomelo-vpn/status.log"
#define VP_MGMT_SOCK   "/run/openvpn-server/pomelo.sock"
#define VP_SYSCTL_VPN  "/etc/sysctl.d/99-pomelo-vpn.conf"
#define VP_SYSCTL_TS   "/etc/sysctl.d/99-pomelo-tailscale.conf"
#define VP_TMPFILES    "/etc/tmpfiles.d/pomelo-vpn.conf"
#define VP_NAT_UNIT    "/etc/systemd/system/pomelo-vpn-nat.service"

enum { VP_ACC_HOST, VP_ACC_LAN, VP_ACC_ALL };            /* 客戶端可以存取：這台電腦／區網／所有流量 */
enum { VP_LV_MODERN, VP_LV_COMPAT };                     /* 安全等級 */
enum { VP_CURVE_P384, VP_CURVE_P256 };

typedef struct {
	char host[256];            /* 對外的網域名稱或 IP */
	int port, tcp;
	char subnet[24];           /* 例如 10.8.0.0/24（已正規化） */
	int access;
	char lan[4][24]; int nlan; /* 推送的區網網段 */
	char dns[2][20]; int ndns; /* 推送的 DNS */
	int c2c;                   /* 客戶端互相通訊 */
	int level, curve;
	char user[32], group[32];  /* 降權的帳號（輔助程式依系統決定） */
} VpnCfg;

typedef struct { char line[300]; const char *why; } VpnLine;   /* 設定檔的一行與白話說明（why 已是 _() 的原文） */

/* ---- 驗證（util.c）：回傳 1 = 合法 */
int vp_valid_name(const char *s);                  /* 客戶端名稱：字母數字與 - _ .，1～32 字元，不以 . 或 - 開頭 */
int vp_valid_host(const char *s);                  /* 網域名稱或 IPv4／IPv6 位址 */
int vp_valid_ipv4(const char *s, uint32_t *out);
int vp_valid_port(int p);
int vp_parse_cidr(const char *s, uint32_t *net, int *prefix);   /* a.b.c.d/n，回傳 1；net 已套用遮罩 */
int vp_valid_vpn_subnet(const char *s, char *norm, size_t n);    /* 私有位址、/16～/29，正規化 */
int vp_valid_lan(const char *s, char *norm, size_t n);           /* 私有位址、/8～/30 */
int vp_valid_authkey(const char *s);                             /* tskey-… */
int vp_valid_https_url(const char *s);
int vp_valid_tsname(const char *s);                              /* 主機名稱（小寫字母數字與 -） */
int vp_valid_safe_text(const char *s, size_t max);               /* 沒有控制字元、引號、反斜線、分號、$ 反引號 */
int vp_is_private_ipv4(uint32_t ip);
int vp_cidr_overlap(uint32_t n1, int p1, uint32_t n2, int p2);
void vp_cidr_fmt(uint32_t net, int prefix, char *out, size_t n);
void vp_ip_fmt(uint32_t ip, char *out, size_t n);
void vp_cpy(char *dst, size_t n, const char *src);
int vp_cfg_validate(VpnCfg *c, char *err, size_t en);            /* 驗證並正規化整份設定 */
void vp_cfg_defaults(VpnCfg *c);

/* ---- 檔案與行程（util.c） */
char *vp_read_file(const char *path, size_t max, size_t *len);
int vp_write_atomic(const char *path, const char *data, size_t len, unsigned mode);   /* 寫暫存檔、fsync、改名；不跟隨符號連結 */
int vp_file_mode(const char *path, unsigned *mode, int *uid);
/* 執行 argv（不經 shell）。in 是標準輸入的內容（可為 NULL）；envadd 是額外的環境變數（"K=V"，NULL 結尾，可為 NULL）；
 * 輸出（標準輸出與標準錯誤合併）放在 *out（呼叫者 free，上限 maxout）；回傳結束碼，-1 = 無法執行，-2 = 逾時 */
int vp_run(char *const *argv, const char *in, const char *const *envadd, char **out, size_t maxout, int timeout_s);
int vp_have(const char *cmd);
char *vp_which(const char *cmd, char *buf, size_t n);
const char *vp_root(void);                                       /* 非特權讀取端的測試前綴（POMELO_VPN_ROOT），平常是空字串 */
void vp_path(char *out, size_t n, const char *abs);              /* root + abs */

/* ---- 產生器（gen.c；純函式，不碰檔案系統） */
int vp_server_lines(const VpnCfg *c, VpnLine *out, int max);
int vp_server_conf(const VpnCfg *c, char *out, size_t n);        /* 0 = 成功 */
int vp_pem_extract(const char *in, const char *kind, char *out, size_t n);   /* 只取出 -----BEGIN kind----- 區塊，嚴格驗證內容 */
int vp_client_ovpn(const VpnCfg *c, const char *ca, const char *cert, const char *key, const char *tc, char *out, size_t n);
int vp_info_conf(const VpnCfg *c, char *out, size_t n);          /* 公開資訊檔 */
int vp_info_parse(const char *text, VpnCfg *c);
int vp_sysctl_conf(int ipv6, char *out, size_t n, int ts);
int vp_nat_unit(char *out, size_t n, const char *helper);
/* 防火牆：回傳要執行的 argv 清單（每行一個指令，欄位以 \x1f 分隔，給輔助程式逐行 fork／exec；測試比對用） */
int vp_fw_ipt_cmds(const VpnCfg *c, int add, char *out, size_t n);
int vp_ufw_block(const VpnCfg *c, char *out, size_t n);
/* Tailscale */
typedef struct { const char *id, *name; int apt; const char *key_url, *list_url_or_repo, *fpr, *dist; } VpnTsRepo;
typedef struct {
	char authkey_unused[1];
	int accept_routes, accept_dns, ssh, exit_node, shields_up;
	char hostname[64], login_server[256], exit_use[64];
	char routes[4][24]; int nroutes;
	int reset;
} VpnTsOpt;
int vp_ts_up_argv(const VpnTsOpt *o, int with_authkey, char **argv, int max, char store[][300], int nstore);
const VpnTsRepo *vp_ts_repo_by_id(const char *id);
const VpnTsRepo *vp_ts_repo(const char *os_id, const char *version_id, const char *codename);
int vp_ts_repo_files(const VpnTsRepo *r, char *keypath, size_t kn, char *listpath, size_t ln, char *listbody, size_t bn);
int vp_fpr_norm(const char *in, char *out, size_t n);            /* 轉大寫去空白，必須是 40 個十六進位字元 */
int vp_fpr_from_colons(const char *gpg_colons, char fprs[][48], int max);   /* gpg --with-colons 輸出的 fpr 欄位（只取主金鑰） */

/* ---- 解析（parse.c） */
typedef struct { char name[40], real[64], virt[48]; long long rx, tx; time_t since; } VpnConn;
int vp_parse_status_v3(const char *text, VpnConn *out, int max);
typedef struct { char name[40]; char st; time_t notafter, revoked; char serial[48]; } VpnClient;
int vp_parse_index(const char *text, VpnClient *out, int max);
time_t vp_parse_asn1_time(const char *s);                       /* YYMMDDHHMMSSZ 或 YYYYMMDDHHMMSSZ */
time_t vp_parse_openssl_date(const char *s);                    /* notAfter=Jan  1 00:00:00 2030 GMT */

typedef struct JNode JNode;
JNode *vp_json_parse(const char *s, size_t len);                /* 失敗回傳 NULL；有大小與深度上限 */
void vp_json_free(JNode *n);
JNode *vp_json_get(const JNode *o, const char *key);
const char *vp_json_str(const JNode *n);                        /* 不是字串回傳 NULL */
double vp_json_num(const JNode *n, double dflt);
int vp_json_bool(const JNode *n, int dflt);
int vp_json_len(const JNode *n);                                /* 陣列個數／物件成員數 */
JNode *vp_json_at(const JNode *n, int i, const char **key);     /* 陣列或物件的第 i 個 */

typedef struct {
	char name[96], dns[160], os[24], ip4[20], ip6[48], lastseen[40], relay[24], curaddr[64];
	int online, exit_option, exit_active, direct, is_self;
	char tags[96];
} VpnPeer;
typedef struct {
	int valid;                          /* 有成功解析 */
	char backend[24];                   /* NeedsLogin、Running、Stopped、NeedsMachineAuth、Starting… */
	char version[40], authurl[300], tailnet[96], suffix[96];
	char self_name[96], self_dns[160], ip4[20], ip6[48];
	int self_online, self_exit_offer, self_exit_active;
	char health[4][200]; int nhealth;
	char routes[8][40]; int nroutes;    /* 通告且（或）已核准的子網路由 */
	char exit_name[96];                 /* 目前使用的出口節點 */
	VpnPeer peers[64]; int npeers;
} VpnTsState;
int vp_ts_parse_status(const char *json, size_t len, VpnTsState *st);
typedef struct { int udp, ipv4, ipv6, mapping_varies, hair; char nearest[48]; int nearest_ms; char report[1600]; } VpnNetcheck;
int vp_ts_parse_netcheck(const char *text, VpnNetcheck *nc);
int vp_ver_cmp(const char *a, const char *b);                   /* 數字版本比較（1.78.1 vs 1.80.0） */

/* ---- 狀態（state.c；非特權，唯讀；會執行 systemctl、ss、ip 等唯讀指令） */
enum { VP_OK, VP_WARN, VP_BAD, VP_OFF };
typedef struct { int level; char title[120], why[300], advice[300]; } VpnItem;
typedef struct {
	int installed, easyrsa, qrencode;       /* 套件有沒有裝 */
	char ver[40], easyrsa_path[200];
	int configured, active, failed, enabled;
	VpnCfg cfg;
	VpnConn conn[64]; int nconn;
	VpnClient cl[256]; int ncl; int nrevoked;
	time_t ca_end, srv_end, crl_end, min_client_end;
	int listening, tun_up, ip_forward, behind_nat, fw_state;   /* fw_state: 0 不明 1 已放行 2 沒放行 */
	int clock_ok;
	char lan_if[32], lan_ip[20];
	char fwtype[16];                        /* firewalld、ufw、iptables、none */
	int status_readable, capass, perms_bad;
	int ts_installed, ts_daemon;            /* Tailscale 有沒有裝、tailscaled 是否運作 */
	char ts_ver[40];
	VpnTsState ts;
	int level; char head[200], sub[300];    /* 橫幅 */
	VpnItem items[24]; int nitems;          /* 注意事項（橫幅下方） */
	time_t now;
} VpnState;
void vp_state_load(VpnState *s, int want_ts);
void vp_state_judge(VpnState *s);
int vp_diagnose(const VpnState *s, VpnItem *out, int max);
int vp_cert_health(const VpnState *s, VpnItem *out, int max);
int vp_ts_diagnose(const VpnState *s, VpnItem *out, int max);
long vp_warn_days(void);
/* 網路偵測 */
typedef struct { char ifname[32]; uint32_t ip; int prefix; } VpnIf;
int vp_list_ifs(VpnIf *out, int max);
int vp_port_in_use(int port, int tcp);
int vp_default_route(char *ifname, size_t n, uint32_t *gw);
int vp_suggest_subnet(const VpnIf *ifs, int n, char *out, size_t on);

/* ---- 套件、軟體 */
typedef struct { const char *deb; const char *what; const char *lic; const char *size; int optional; } VpnSoft;
extern const VpnSoft vp_soft[];
extern const int vp_nsoft;
int vp_pkg_installed_ver(const char *pkg, char *ver, size_t n);   /* 用 dpkg-query／rpm -q */
const char *vp_os_id(void);
const char *vp_os_version(void);
const char *vp_os_codename(void);
int vp_is_el(void);
int vp_is_dnf(void);
char *vp_pkg_names(char *buf, size_t n, const char *deb);   /* 這個系統的套件名稱 */

#ifndef LIBEXEC_DEFAULT
#define LIBEXEC_DEFAULT "/usr/libexec/pomelo"
#endif
const char *vp_admin_path(void);
int vp_admin_argv(char **out, int max, char *const *args);
int vp_admin_run(char *const *args, const char *in, char **out);
const char *vp_admin_err(const char *out);
char *vp_admin_ovpn(const char *out);
int vp_save_private(const char *path, const char *data, int overwrite);
/* ---- 輔助程式（admin.c） */
int vp_admin_main(int argc, char **argv);
int vp_cli_main(int argc, char **argv);   /* -1 = 不是命令列模式（開視窗） */
#endif
