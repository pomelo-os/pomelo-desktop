/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ext.h — 外部檢測（客戶網站／伺服器的無代理安全檢測）
 *
 * 與私有網路掃描完全分開的模式：預設行為不變（policy.c 與各探測函式仍只接受私有位址）。
 * 外部檢測只有在「授權閘門」全部通過時才送封包：
 *   1. 目標在範圍檔（scope）裡明確列出（網域精確比對或 /29 以內的 IP）；
 *   2. 使用者在這一次執行前確認（GUI 確認視窗；CLI 要有範圍檔且帶 --i-am-authorized）；
 *   3. 速率與並行有硬上限；收到停止要求後不再送任何封包。
 * 所有網路存取都經過 ext_connect()／ext_dns()，閘門在那裡再檢查一次（防禦縱深）。
 * 硬性界線（不做、不要加）：猜密碼、漏洞利用、資料取出、提權、DoS／壓力測試、規避防火牆／WAF、爬範圍外的子網域、
 * 送 SQLi／XSS 測試字串（階段 3）。 */
#ifndef NS_EXT_H
#define NS_EXT_H
#include "ns.h"

#define EXT_MAXSCOPE 64
#define EXT_MAXTGT   32
#define EXT_RATE_DEF 10        /* 每秒請求數預設 */
#define EXT_RATE_MAX 20        /* 硬上限 */
#define EXT_CONC_DEF 2         /* 每主機並行預設 */
#define EXT_CONC_MAX 4         /* 硬上限 */
#define EXT_MIN_PREFIX 29      /* 範圍檔的 IPv4 網段最大涵蓋 8 個位址 */

/* ---------------------------------------------------------------- 範圍檔 */
typedef struct { int kind; char name[256]; uint32_t base; int prefix; } ExtScopeEnt;      /* kind：0 網域、1 IPv4（含 CIDR） */
typedef struct { char host[256], user[64], key[300], known[300]; int port; } ExtSshEnt;
typedef struct {
	ExtScopeEnt e[EXT_MAXSCOPE]; int n;
	ExtSshEnt ssh[8]; int nssh;
	char customer[64], auth_by[96], auth_date[16], note[200];
	char path[512], hash[65];             /* 檔案路徑與 SHA-256 */
	char valid_until[16];                 /* 授權有效期限 YYYY-MM-DD（含當天）；過期就不能跑 */
	char token[48];                       /* 控制權驗證用的隨機 token（由工具產生，驗證檔與 DNS TXT 都放它） */
	char profile[16], modules[160];       /* 這個客戶記住的模組組合：quick／full／host／custom ＋ custom 的清單 */
} ExtScope;
int ext_auth_check(const ExtScope *s, time_t now, char *why, size_t wn);          /* 授權資料齊全且未過期；0＝通過 */
void ext_token_new(char *out, size_t n);
int ext_scope_parse(const char *text, ExtScope *s, char *err, size_t en);       /* 0 成功；格式錯、萬用大網段一律拒絕 */
int ext_scope_load(const char *path, ExtScope *s, char *err, size_t en);
int ext_scope_has(const ExtScope *s, const char *host);                          /* 網域精確比對（不分大小寫）或 IP 在 CIDR 內 */
int ext_scope_has_ip(const ExtScope *s, uint32_t ip);
int ext_scope_save(const char *path, const ExtScope *s);                          /* 原子寫入 */
/* 客戶資料夾：~/.local/share/pomelo/netscan/customers/<名稱>/ */
int ext_cust_valid(const char *name);
int ext_cust_dir(const char *name, char *out, size_t n);                          /* 0 成功（不建立） */
int ext_cust_create(const char *name, const char *by, const char *date, const char *note, char *err, size_t en);
int ext_cust_list(char names[][64], int max);
int ext_cust_scope_path(const char *name, char *out, size_t n);

/* ---------------------------------------------------------------- 目標與執行環境 */
typedef struct { char host[256]; int port; int scheme; } ExtTarget;               /* scheme：0 自動、1 http、2 https */
int ext_target_parse(const char *s, ExtTarget *t);                                /* host、host:port、http(s)://host[:port]；0 成功 */

typedef struct { int type; char data[600]; } ExtRR;                               /* type：1 A、2 NS、5 CNAME、15 MX、16 TXT、43 DS、48 DNSKEY、257 CAA */
typedef struct ExtOps {
	int (*resolve)(const char *name, char ips[][46], int max, void *u);                                              /* 回傳 IPv4 字串數 */
	int (*connect)(const char *ip, int port, int ms, void *u);                                                       /* 回傳已連線的 fd；-1 失敗 */
	int (*dns)(const char *name, int qtype, ExtRR *out, int max, int *rcode, int *ad, const char *server, void *u);  /* 回傳筆數；-1 失敗 */
	void *u;
} ExtOps;
typedef struct {
	const ExtScope *scope;
	int authorized;                  /* 只有 ext_authorize() 能設成 1 */
	char auth_how[24];               /* cli-flag、dialog */
	int rate, conc;
	NsLimiter lim;
	volatile int *stop;
	ExtOps ops;
	char dns_server[64];             /* 空＝/etc/resolv.conf 第一個 */
	pthread_mutex_t mu;
	struct { char name[256]; char ips[8][46]; int n; } res[EXT_MAXTGT]; int nres;
	char ns_ok[8][46]; int nns_ok;   /* AXFR：範圍內網域的授權名稱伺服器位址 */
	long n_conn, n_dns, n_http, n_denied;
	char deny_why[200];
	char module[16];                 /* 目前模組（只用於稽核統計） */
	long mod_conn[16]; char mod_name[16][16]; int nmod;
	int allow_axfr_ns;               /* AXFR 模組啟用才開 */
	/* 控制權驗證：通過前唯一允許送出的是驗證本身的請求（verify_budget 次） */
	char token[48], vcache[400]; long ver_ttl; int verify_budget, exempt_ok, l1_confirmed;
	struct { char host[256]; int method; time_t when; int fresh; } ver[EXT_MAXTGT]; int nver;
	time_t now_fake;                 /* 測試用：非 0 時取代現在時間 */
	long n_verify;
	char ssh_accept_fp[96];           /* 使用者已確認的 SSH 主機指紋（SHA256:…）；沒有它，第一次連線只顯示指紋、不登入 */
	char dns_extra[8][256]; int ndns_extra;   /* 範圍內網域的 CNAME／NS 目標：只允許對這些名稱做 DNS 查詢（不連線） */
} ExtCtx;
enum { EV_NONE, EV_EXEMPT, EV_FILE, EV_DNS, EV_SSH };
#define EV_TTL_DEF 86400
#define EV_TTL_MAX 86400          /* 驗證快取上限 24 小時，不能設成永久 */
time_t ext_now(const ExtCtx *c);
int ext_target_is_local(ExtCtx *c, const ExtTarget *t);                           /* 位址是 loopback／私有（IP 字面值或範圍檔已列的位址） */
int ext_verified(ExtCtx *c, const char *host, int *method);                       /* 1＝快取內有效 */
/* 控制權驗證。methods 是 (1<<EV_FILE)|(1<<EV_DNS)|(1<<EV_SSH) 的組合；只送驗證本身的一個請求／查詢。
 * 回傳通過的方法（EV_*）；0＝失敗（why 說明）。結果寫入快取（ver_ttl 秒，上限 24 小時）。 */
int ext_verify(ExtCtx *c, const ExtTarget *t, unsigned methods, const ExtSshEnt *ssh, char *why, size_t wn);
int ext_ver_forget(ExtCtx *c, const char *host);
void ext_verify_instructions(const ExtScope *s, const char *host, char *out, size_t n);
/* 檢測等級：L0 被動／低風險；L1 主動驗證（之後階段；本輪沒有出貨的 L1 模組）。
 * L0：授權資料未過期＋控制權驗證（或私有／loopback 免驗證）＋確認。
 * L1：另外需要 DNS TXT 或網站驗證檔（SSH 登入單獨不算；不接受免驗證；不吃快取）＋這一次執行的明確確認（l1_confirmed）。 */
enum { EL_L0 = 0, EL_L1 = 1 };
int ext_gate_level(ExtCtx *c, const char *host, int level, char *why, size_t wn);
void ext_ctx_init(ExtCtx *c, const ExtScope *s, int rate, int conc, volatile int *stop);   /* 速率／並行超過硬上限會被夾到上限 */
void ext_ctx_free(ExtCtx *c);
/* 授權：只有 CLI（--i-am-authorized 且範圍檔有目標）或 GUI 確認視窗會呼叫；沒有其他路徑 */
void ext_authorize(ExtCtx *c, const char *how);
int ext_gate(ExtCtx *c, const char *name, const char *ip, char *why, size_t wn);   /* 1＝允許。name 必須在範圍內；ip 必須是 name 解析結果或範圍內 IP */
int ext_target_ok(ExtCtx *c, const ExtTarget *t, char *why, size_t wn);            /* 模組進入點的檢查（不送封包） */
int ext_resolve(ExtCtx *c, const char *name, char ips[][46], int max);            /* 先檢查範圍才解析；網域解析到私有／loopback 位址且不在範圍 → 丟棄 */
int ext_permit(ExtCtx *c, const char *name, const char *ip, char *why, size_t wn);   /* 閘門＋額度＋速率＋計數；給 ssh 這類不經 ext_connect 的路徑；0＝允許 */
void ext_ctx_load_cache(ExtCtx *c);
int ext_ssh_verify(ExtCtx *c, const ExtTarget *t, const ExtSshEnt *e, char *why, size_t wn);
int ext_connect(ExtCtx *c, const char *name, const char *ip, int port, int ms);    /* 閘門＋速率＋停止檢查後才連線 */
int ext_dns(ExtCtx *c, const char *name, int qtype, ExtRR *out, int max, int *rcode, int *ad);
int ext_dns_axfr(ExtCtx *c, const char *zone, const char *ns_ip, char *out, size_t on, int *nrec);    /* 低風險讀取；只對 c->ns_ok 內的位址 */
void ext_mod_begin(ExtCtx *c, const char *mod);
long ext_stop_sleep(ExtCtx *c, int ms);                                           /* 睡眠並回傳是否被停止 */
extern const ExtOps ext_real_ops;
int ext_stopped(const ExtCtx *c);

/* ---------------------------------------------------------------- 網路小工具（全部經過 ext_connect） */
typedef struct { int ok, has_cert; char version[16], cipher[64]; int bits; char subj[300], issuer[300]; long days_left; int expired, not_yet, verify_err; char verify_msg[100]; int host_match, self_signed; char sig[40]; int keybits; } ExtTlsInfo;
int ext_tls_available(void);
int ext_tls_handshake(ExtCtx *c, const char *name, const char *ip, int port, int minv, int maxv, const char *ciphers, const char *sni, ExtTlsInfo *o);   /* 0＝握手成功；-2 沒有 libssl；-3 這個密碼組本機不支援 */
int ext_tls_raw_suites(ExtCtx *c, const char *name, const char *ip, int port, const uint16_t *suites, int ns);   /* 1＝伺服器接受清單內的套件 */
int ext_tls_raw_version(ExtCtx *c, const char *name, const char *ip, int port, int ver);                  /* 1＝伺服器接受這個版本（0x0300 SSLv3、0x0301、0x0302） */
typedef struct { int fd; void *ssl, *ctx; } ExtConn;
int ext_conn_open(ExtCtx *c, ExtConn *k, const char *name, const char *ip, int port, int tls, int ms, const char *sni);
void ext_conn_close(ExtConn *k);
int ext_conn_read(ExtConn *k, void *b, int n, int ms);
int ext_conn_write(ExtConn *k, const void *b, int n);
typedef struct { int status; char head[6144]; char body[2048]; int body_len; int ok; } ExtHttp;
/* 一個 GET：只讀極少量（標頭 6 KB、本文 2 KB），絕不存檔。extra 是額外的標頭行（如 Origin）；回傳 0＝有回應 */
int ext_http_get(ExtCtx *c, const char *name, const char *ip, int port, int tls, const char *host_hdr, const char *path, const char *extra, ExtHttp *out);
const char *ext_http_hdr(const ExtHttp *h, const char *name, char *out, size_t n);   /* 回傳 NULL＝沒有 */
int ext_http_hdrs(const ExtHttp *h, const char *name, char out[][400], int max);      /* 同名標頭（Set-Cookie 可多個） */

/* ---------------------------------------------------------------- 發現項目 */
enum { ES_INFO = 1, ES_LOW, ES_MED, ES_HIGH, ES_CRIT };
typedef struct { char id[56]; int sev; char module[12]; char endpoint[96]; char title[160], why[520], how[420], evidence[400]; } ExtFinding;
typedef struct {
	ExtFinding *f; int n, cap; int pass; int counts[6];
	char target[EXT_MAXTGT][256]; int ntarget;
	char customer[64], auth_by[96], auth_date[16], scope_hash[65], modules[160], src_addr[200];
	time_t t0, t1; int rate, conc, interrupted, denied;
	long n_conn, n_dns, n_http;
	char notes[24][200]; int nnote;      /* 沒檢查到的原因、降級說明、載入錯誤 */
	char mod_stat[16][64]; int nmstat;
	char verif[200];                     /* 控制權驗證結果：主機:方式 */
	char user[64];
} ExtResult;
int ext_result_scrub(ExtResult *r, const ExtScope *s);          /* 丟掉不屬於這個客戶範圍的發現項目（報告不夾帶其他客戶的資料）；回傳丟掉幾筆 */
void er_free(ExtResult *r);
ExtFinding *er_add(ExtResult *r, const char *id, int sev, const char *module, const char *endpoint, const char *title);
void er_why(ExtFinding *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void er_how(ExtFinding *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void er_evid(ExtFinding *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void er_note(ExtResult *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void er_pass(ExtResult *r);
void er_sort(ExtResult *r);
const char *ext_sev_name(int sev);
const char *ext_sev_key(int sev);
int ext_exit_code(const ExtResult *r);       /* 0 無中以上、1 有中、2 有高或嚴重 */

/* ---------------------------------------------------------------- 規則資料檔 */
typedef struct { char id[40], hdr[40], kind[16], cond[80]; int sev; char title[120], why[360], how[300]; } ExtHdrRule;
typedef struct { char id[40], path[96], sig[80]; int sev; char title[120], why[360], how[300]; } ExtPathRule;
typedef struct { char id[40], ciphers[120]; int sev; char title[120], why[360], how[300]; } ExtTlsRule;
typedef struct { char cve[20], pkg[48], distro[24], fixed[64]; double cvss; char summary[160]; } ExtPkgRule;
typedef struct {
	ExtHdrRule *hdr; int nhdr; ExtPathRule *path; int npath; ExtTlsRule *tls; int ntls; ExtPkgRule *pkg; int npkg;
	char err[8][200]; int nerr;           /* 載入錯誤（行號與原因）；不會讓程式當掉 */
} ExtRules;
void ext_rules_load(ExtRules *r);        /* 內建規則，再加上使用者在 ~/.config/pomelo/netscan/ext/ 放的 tsv（追加） */
void ext_rules_free(ExtRules *r);
int ext_rules_parse(ExtRules *r, const char *kind, const char *text, const char *origin);   /* 測試用；kind：web-headers、web-paths、tls-weak、pkg-cve */
const char *ext_user_rules_dir(void);

/* ---------------------------------------------------------------- 模組 */
enum { EM_PORTS, EM_TLS, EM_HTTP, EM_FILES, EM_DNS, EM_AXFR, EM_CVE, EM_SSH, EM_N };
#define EM_MAX 16
struct ExtRun_; struct ExtHost_;
extern const char *const ext_mod_key[EM_N];
const char *ext_mod_title(int m);
const char *ext_mod_desc(int m);
int ext_mod_default(int m);
int ext_mod_level(int m);                                                         /* 模組表的 level 欄位 */
int ext_mod_count(void);                                                          /* 內建＋測試註冊 */
int ext_mod_parse(const char *list, unsigned *mask, char *err, size_t en);        /* "ports,tls,http"；preset：quick、full、host、default */
unsigned ext_mod_preset(const char *name);                                        /* 0＝不認得 */
int ext_mod_register_test(const char *key, int level, int (*fn)(ExtCtx *c, const ExtTarget *t, const struct ExtRun_ *r, struct ExtHost_ *h, ExtResult *R));   /* 只給測試：註冊假模組 */
void ext_mod_unregister_test(void);
typedef struct ExtRun_ {
	unsigned mods, ver_methods; const ExtRules *rules; char ports[200];
	int enable_hsts_http; ExtSshEnt ssh; int has_ssh; char ssh_accept_fp[96]; int ssh_assume_tty;
} ExtRun;
typedef struct { uint16_t port; char banner[160]; int tls; int web; } ExtOpen;
typedef struct ExtHost_ { ExtOpen o[64]; int n; char ips[8][46]; int nips; int resolved; char banner_srv[200], xpb[200], ssh_banner[200]; } ExtHost;
int ext_mod_ports(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R);
int ext_mod_tls(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R);
int ext_mod_http(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R);
int ext_mod_files(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R);
int ext_mod_dns(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R);
int ext_mod_axfr(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R);
int ext_mod_cve(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R);
/* SSH 唯讀主機檢查 */
int ext_mod_ssh(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R);
int ext_ssh_script(char *out, size_t n);                    /* 寫死的白名單指令稿（會送到對方 sh -s 的標準輸入） */
int ext_ssh_script_lint(char *why, size_t wn);              /* 自我檢查：沒有重新導向到檔案、沒有寫入類指令；0＝通過 */
int ext_ssh_analyze(const char *output, ExtResult *R, const char *endpoint, const ExtRules *rules);   /* 解析指令輸出成發現項目（可單元測試） */
int ext_ssh_fingerprint(ExtCtx *c, const ExtTarget *t, const ExtSshEnt *e, char *fp, size_t fn, char *line, size_t ln);   /* 取得主機金鑰指紋（尚未信任） */
int ext_ssh_trust(const ExtSshEnt *e, const char *alias, const char *line);            /* 寫入 known_hosts（呼叫者已經讓使用者確認） */
const char *ext_ssh_known_path(const ExtScope *s, char *out, size_t n);
int dpkg_vercmp(const char *a, const char *b);

/* DNS 純邏輯（單元測試用）：給 TXT 記錄判斷 SPF／DMARC */
int ext_spf_check(const char (*txt)[600], int n, char *why, size_t wn);     /* 0 良好、1 沒有、2 太寬鬆（+all／?all）、3 軟失敗（~all）、4 多筆 */
int ext_dmarc_check(const char *txt, char *why, size_t wn);                 /* 0 reject／quarantine、1 沒有、2 p=none */

/* ---------------------------------------------------------------- 執行、稽核、歷史、報告 */
/* 設定（存在 ~/.config/pomelo/netscan.conf 的 ext.* 鍵；原子寫入；壞值回預設） */
typedef struct {
	char preset[12];                 /* quick full host custom */
	char modules[160];
	int rate, conc;                  /* 夾在硬上限內 */
	int ver_file, ver_dns, ver_ssh;  /* 偏好的驗證方式（至少一個） */
	int ver_ttl;                     /* 秒；1..EV_TTL_MAX */
	char fmt[8];                     /* html json text */
	int rpt_src, rpt_req;            /* 報告附掃描來源與請求摘要 */
	char lang[8];
	char ssh_key[300], ssh_known[300]; int ssh_timeout;
	int audit_keep_days;             /* >= 365；沒有「關閉」 */
} ExtSettings;
void ext_settings_default(ExtSettings *s);
void ext_settings_load(ExtSettings *s);                                          /* 壞值逐項回預設 */
int ext_settings_check(const char *key, const char *val, char *msg, size_t mn);  /* 0＝合法；1＝不合法（msg 說明） */
int ext_settings_save(const ExtSettings *s, char *msg, size_t mn);               /* 逐項檢查後寫入；有不合法回 -1 */
typedef struct { ExtScope scope; ExtRun run; ExtRules rules; ExtTarget tgt[EXT_MAXTGT]; int ntgt; int rate, conc; char auth_how[24]; char customer[64]; } ExtJob;
/* 設定檔：key=value，可載入（--profile 檔）：modules、rate、conc、ports */
int ext_profile_load(const char *path, ExtRun *r, int *rate, int *conc, char *err, size_t en);
int ext_run(ExtCtx *c, const ExtTarget *tg, int nt, const ExtRun *r, ExtResult *R, void (*progress)(void *, const char *, int, int), void *pu);
int ext_audit(const char *customer, const char *kind, const ExtScope *s, const ExtResult *R, const char *how);
int ext_audit_path(const char *customer, char *out, size_t n);
int ext_hist_save(const char *customer, const ExtResult *R, char *path, size_t pn);
int ext_hist_list(const char *customer, char names[][64], int max);     /* 新到舊 */
typedef struct { int added, fixed, same; int *kind; ExtFinding *f; int n; } ExtDiff;   /* kind：0 新增、1 已修復、2 未變 */
int ext_hist_load(const char *customer, const char *name, ExtResult *R);
int ext_diff(const ExtResult *old, const ExtResult *cur, ExtDiff *d);
void ext_diff_free(ExtDiff *d);
int ext_report_text(const ExtResult *R, FILE *f, int color);
int ext_report_json(const ExtResult *R, FILE *f);
int ext_report_html(const ExtResult *R, FILE *f, const ExtDiff *d);
int ext_report_diff_text(const ExtDiff *d, FILE *f);
void ext_src_addrs(char *out, size_t n);
int ext_web_cli(int argc, char **argv);                                 /* cli.c 呼叫；回傳 -1＝不是外部檢測的參數 */
const char *ext_exit_text(void);
#endif
