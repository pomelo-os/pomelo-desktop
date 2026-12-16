/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fw.h — Pomelo 防火牆管理員（iptables 的圖形管理介面）的核心：資料模型、解析器、白話說明、產生器、備份、防護
 *
 * 定位：這個工具不取代 iptables、ufw、firewalld，也不接管系統原有的防火牆；它「就地讀取、就地寫回」系統現有的
 * iptables 規則，只是把它變得好用。只有「自動封鎖／洪水防護」才使用自己的 POMELO_* 鏈（由 INPUT 最前面一條跳轉），
 * 可以一鍵移除乾淨。
 *
 * 核心不需要 libpomelo 與顯示器：helper、命令列、單元測試、圖形介面共用。 */
#ifndef FW_H
#define FW_H
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <stddef.h>
#include <stdarg.h>

#ifdef FW_USE_PM_TR
const char *pm_tr(const char *s);     /* GUI 版：核心的白話說明也走 libpomelo 的翻譯 */
#endif
#ifndef _
#define _(s) (s)
#endif
#ifndef N_
#define N_(s) (s)
#endif
#define LEN_(a) (sizeof(a) / sizeof((a)[0]))
#define FW_VERSION "1.0"

/* ------------------------------------------------------------ 工具（util.c） */
typedef struct { char *p; size_t n, cap; } Sb;
void sb_init(Sb *s);
void sb_free(Sb *s);
void sb_add(Sb *s, const char *t);
void sb_addn(Sb *s, const char *t, size_t n);
void sb_printf(Sb *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_json_str(Sb *s, const char *t);          /* 加上引號並跳脫 */
void fw_cpy(char *dst, size_t n, const char *src);
uint64_t fw_hash64(const char *s, size_t n, uint64_t h);
int fw_atomic_write(const char *path, const char *data, size_t len, int mode);
char *fw_slurp(const char *path, size_t max, size_t *len);
int fw_mkdir_p(const char *path, int mode);
int fw_utf8_ok(const char *s);                    /* 合法 UTF-8 且沒有控制字元 */

/* 最小的 JSON（匯入匯出與備份索引用；深度、大小有上限） */
typedef struct Jv Jv;
struct Jv { int t; double n; char *s; Jv **a; char **k; int cnt; };
enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
Jv *jv_parse(const char *text, size_t len, char *err, size_t errn);
void jv_free(Jv *v);
const Jv *jv_get(const Jv *o, const char *key);
const char *jv_str(const Jv *o, const char *key, const char *def);
double jv_num(const Jv *o, const char *key, double def);

/* 執行外部指令（不經過 shell；argv 陣列）。回傳結束碼，-1＝無法執行；*out 是 malloc 的輸出（stdout+stderr，上限 max） */
int fw_run(char *const argv[], const char *input, char **out, size_t max, int timeout_s);

/* ------------------------------------------------------------ 規則模型（ipt.c） */
/* 一條規則的結構化欄位。structured=0 的規則（不認得的模組或目標）只保留原文，介面上唯讀。 */
typedef struct {
	char proto[12];                 /* "" 任何、tcp、udp、icmp、icmpv6、all */
	char src[96], dst[96];          /* 位址或網段；單一逗號清單 */
	int nsrc, ndst;                 /* 反向（!） */
	char iif[24], oif[24];
	int niif, noif;
	char sports[64], dports[64];    /* "22"、"1000:2000"、"22,80,8000:8100" */
	char state[64];                 /* NEW,ESTABLISHED… */
	int state_legacy;               /* 1＝-m state --state，0＝-m conntrack --ctstate */
	char tcpflags[48];              /* "SYN,RST,ACK,FIN SYN" */
	int syn;                        /* --syn */
	char icmptype[32];
	char limit[24]; int limit_burst;        /* -m limit --limit 5/min */
	char setname[40], setdir[8]; int setneg;     /* -m set --match-set NAME src|dst */
	char comment[128];
	char target[48];                /* ACCEPT DROP REJECT RETURN LOG NFLOG 或自訂鏈名（跳轉） */
	char reject_with[32];
	char log_prefix[32]; int log_level;
	int nflog_group;
} FwR;

typedef struct {
	int v6;                         /* 0＝iptables，1＝ip6tables */
	char table[12], chain[40];
	int idx;                        /* 該鏈內第幾條（1 起算） */
	unsigned long long pkts, bytes; /* 命中（-c） */
	char *line;                     /* "-A CHAIN …" 原文（沒有計數前綴）— 唯一的真相，未改動的規則照這個寫回 */
	int structured;
	FwR r;
	char why[80];                   /* 不能結構化的原因 */
} FwRule;

typedef struct {
	int v6;
	char table[12], name[40], policy[12];
	unsigned long long pkts, bytes;
	int builtin, nrules, first;     /* first＝在 FwSnap.r 裡的起始索引 */
	uint64_t hash;                  /* 規則文字（不含計數）＋政策的雜湊：寫回前比對 */
} FwChain;

typedef struct {
	FwChain *c; int nc;
	FwRule *r; int nr;
	int have4, have6;
	int nlines_bad;                 /* 看不懂而略過的行數（原樣保留在 raw） */
	char *raw4, *raw6;              /* iptables-save -c 的原始輸出 */
} FwSnap;

int fw_tokenize(const char *line, char ***out, int *n);          /* 支援雙引號；拒絕控制字元；呼叫者 fw_tokens_free */
void fw_tokens_free(char **t, int n);
int fw_snap_parse(FwSnap *s, const char *text, int v6);          /* 可以呼叫兩次（v4、v6）累加 */
void fw_snap_free(FwSnap *s);
FwChain *fw_snap_chain(FwSnap *s, int v6, const char *table, const char *name);
const FwRule *fw_chain_rule(const FwSnap *s, const FwChain *c, int i);   /* 該鏈第 i 條（0 起算） */
int fw_parse_rule(const char *line, FwRule *out);                 /* line = "-A CHAIN …"；回傳 0＝成功（structured 可能是 0） */
void fw_rule_free(FwRule *r);
/* 由欄位產生 "-A CHAIN …" 之後的參數（argv 陣列，已驗證）；回傳 0 成功 */
int fw_rule_spec(const FwR *r, char *out, size_t n, char *err, size_t en);
int fw_rule_validate(const FwR *r, const char *chain, char *err, size_t en);
void fw_rule_explain(const FwRule *r, char *out, size_t n);       /* 白話中文 */
void fw_r_explain(const FwR *r, const char *chain, char *out, size_t n);
const char *fw_chain_owner(const char *name);                     /* 「Docker」…；NULL＝使用者／系統自己的鏈 */
int fw_chain_editable(const char *name);                          /* 0＝預設唯讀 */
const char *fw_service_name(int port, const char *proto);
/* 驗證工具 */
int fw_valid_addr_list(const char *in, int v6, char *out, size_t n);   /* 逗號清單，逐項正規化 */
int fw_valid_port_spec(const char *in, char *out, size_t n, int allow_names, const char *proto);
int fw_valid_iface(const char *s);
int fw_valid_chain_name(const char *s);
int fw_valid_comment(const char *s);
int fw_parse_ip(const char *s, int *v6, uint8_t b[16]);
/* 重新產生 iptables-save 風格的一行（供顯示「等價指令」） */
void fw_rule_cmd(const FwRule *r, char *out, size_t n);            /* iptables -t filter -A INPUT … */
void fw_r_cmd(const FwR *r, int v6, const char *table, const char *chain, int pos, char *out, size_t n);

/* ------------------------------------------------------------ 編輯、差異、備份（edit.c） */
/* 暫存的修改：只動使用者編輯過的鏈 */
typedef struct {
	int v6; char table[12], chain[40];
	char **lines; int n, cap;        /* 這條鏈修改後每條規則的 "-A …" 原文 */
	unsigned long long *pk, *by;     /* 計數（保留） */
	uint64_t base_hash;              /* 讀取時這條鏈的雜湊；寫回前必須相同 */
	char policy[12], policy0[12];    /* 修改後的政策、讀取時的政策 */
} FwChainEdit;
typedef struct { FwChainEdit *e; int n, cap; } FwEditSet;
FwChainEdit *fw_edit_chain(FwEditSet *es, const FwSnap *s, const FwChain *c);   /* 取得（沒有就複製目前內容） */
int fw_edit_insert(FwChainEdit *e, int pos, const char *line);                  /* pos 0 起算 */
int fw_edit_replace(FwChainEdit *e, int pos, const char *line);
int fw_edit_delete(FwChainEdit *e, int pos);
int fw_edit_move(FwChainEdit *e, int from, int to);
void fw_edit_free(FwEditSet *es);
int fw_edit_prune(FwEditSet *es, const FwSnap *s);             /* 丟掉沒有實際改動的鏈；回傳剩下幾個 */
/* 差異（人看的文字）；回傳行數 */
int fw_edit_diff(const FwEditSet *es, const FwSnap *s, Sb *out);
/* 產生 iptables-restore --noflush -c 的輸入（每個家族、每張表一段；-F 清掉那條鏈再加回去） */
int fw_edit_restore_text(const FwEditSet *es, int v6, Sb *out);

/* 規則範本（基本規則）；回傳 FwR 陣列長度 */
typedef struct { const char *id; const char *name; const char *desc; } FwTemplateInfo;
int fw_templates(const FwTemplateInfo **t);
/* 把範本展開成「INPUT 鏈該有的規則」（已存在的不重複）；out[i] 是一行 "-A INPUT …" */
int fw_template_lines(const char *id, const FwSnap *s, int v6, char ***lines, int *n, const char *my_ip);
int fw_snap_owners(const FwSnap *s, char *out, size_t n);          /* 「Docker、ufw」：快照裡由哪些程式管理的鏈 */
void fw_lines_free(char **l, int n);

/* ------------------------------------------------------------ 防護（protect.c）：POMELO_* 鏈與 ipset */
typedef struct {
	int on;                          /* 整體開關 */
	int level;                       /* 0 寬鬆 1 標準 2 嚴格 3 自訂 */
	int invalid, badflags;           /* 無效、畸形封包丟棄 */
	int syn_on, syn_rate, syn_burst; /* 每來源 SYN 速率（每秒） */
	int icmp_on, icmp_rate;          /* 每秒 ping 上限（0＝不限） */
	int conn_on, conn_max;           /* 每來源並行連線上限 */
	char conn_ports[64];             /* 空＝所有 TCP */
	int newrate_on, newrate;         /* 每來源每秒新連線（任何 TCP） */
	int ab_on;                       /* 自動封鎖：同一 IP 在 window 秒內對 ports 建立超過 count 次新連線 */
	char ab_ports[64]; int ab_count, ab_window;
	int ab_ban;                      /* 封鎖秒數（0＝永久） */
	int ab_escalate;                 /* 重犯加重（×6、×24） */
	int scan_on, scan_rate;          /* 掃描：每分鐘對「沒開放的埠」的新連線超過 N 次 */
	int exempt_private;              /* 私有網段不自動封鎖 */
	int spoof_on;                    /* 反欺騙：丟棄不可能的來源（loopback／保留位址從外面進來） */
	int log_on;                      /* 記錄被防護擋下的封包（限速） */
	int v6;                          /* 也套用到 IPv6 */
} FwProtect;
void fw_protect_defaults(FwProtect *p, int level);
int fw_protect_validate(const FwProtect *p, char *err, size_t en);
/* 產生 POMELO_* 鏈的 iptables-restore --noflush 輸入（不含 ipset；ipset 另外建立）。use_ipset=0 時不產生需要 ipset 的規則 */
int fw_protect_restore_text(const FwProtect *p, int v6, int use_ipset, const char *const *allow, int nallow, Sb *out);
int fw_protect_describe(const FwProtect *p, Sb *out);              /* 每一項白話說明 */
/* 封鎖時間 */
int fw_parse_duration(const char *s, long *secs);                  /* "10m"、"1h"、"2d"、"600"、"perm" → 0＝永久 */
void fw_fmt_duration(long secs, char *out, size_t n);

/* ------------------------------------------------------------ 日誌監看（watch.c） */
typedef struct { char ip[48]; long fails; time_t first, last; time_t banned_until; } FwTrack;
typedef struct {
	FwTrack *t; int n, cap, max;     /* 上限：不會被灌爆 */
	int count, window;               /* window 秒內失敗 count 次 */
	long dropped;                    /* 因表滿而丟掉的新來源 */
} FwTracker;
void fw_tracker_init(FwTracker *t, int count, int window, int max);
void fw_tracker_free(FwTracker *t);
/* 回傳 1＝該 IP 該封鎖了 */
int fw_tracker_hit(FwTracker *t, const char *ip, time_t now);
void fw_tracker_gc(FwTracker *t, time_t now);
/* 解析一行 SSH 失敗登入；成功回傳 1 並填 ip（支援 Ubuntu auth.log、journald 的 sshd／sshd-session） */
int fw_log_parse_ssh(const char *line, char *ip, size_t n);
int fw_log_parse_fw(const char *line, char *src, char *dst, char *proto, int *dport, char *prefix, size_t n);   /* 核心 LOG 行 */
int fw_ip_exempt(const char *ip, int exempt_private);              /* 私有、loopback、link-local */

/* ------------------------------------------------------------ 預檢（precheck.c） */
typedef struct { char ip[48]; int lport; char what[24]; } FwSession;
int fw_sessions(FwSession *out, int max);                          /* 目前的遠端連線（SSH／遠端桌面…，讀 /proc/net/tcp） */
/* 評估：把 edits 套用後，這些連線「重新連線」會不會被擋；回傳警告數，警告文字寫進 out */
int fw_precheck(const FwEditSet *es, const FwSnap *cur, const FwSession *ses, int ns, Sb *warn);
/* 評估入站新連線在 filter/INPUT 目前（或修改後）規則下的結果：1 允許 0 擋下 -1 不確定（有不認得的規則） */
int fw_eval_input(const FwSnap *s, const FwEditSet *es, int v6, const char *src, const char *proto, int dport);

/* ------------------------------------------------------------ 後端（backend.c；helper 與命令列） */
typedef struct {
	int have_ipt, have_ip6t;
	char ipt_path[64];
	int nft_backend;                 /* iptables -V 顯示 (nf_tables) */
	int legacy_backend;              /* (legacy) */
	char version[48];
	int have_ipset;
	int mixed;                       /* nft 與 legacy 兩邊都有規則 */
	char others[160];                /* 並存的防火牆：ufw、firewalld、Docker… */
	char persist[160];               /* 偵測到的持久化機制 */
	int persist_kind;                /* 0 無 1 netfilter-persistent 2 iptables-services */
	char persist4[96], persist6[96];
} FwEnv;
void fw_env_detect(FwEnv *e);
void fw_ensure_filter(void);                                       /* 空系統：建立 filter 表的內建鏈（不含規則） */
int fw_read_snapshot(FwSnap *s);                                   /* 呼叫 iptables-save -c／ip6tables-save -c（需要 root） */
int fw_backup_dir(char *out, size_t n);
int fw_backup_make(const char *why, char *name, size_t n);         /* 回傳 0；name 是備份名稱（時間戳） */
int fw_backup_list(char names[][48], long *when, int max);
int fw_backup_prune(int keep);
int fw_restore_backup(const char *name);                           /* iptables-restore 完整還原（含 ip6） */
int fw_apply_edits(const FwEditSet *es, char *err, size_t en);     /* 檢查雜湊後以 iptables-restore --noflush -c 寫回 */
int fw_save_persist(char *msg, size_t n);                          /* 同步存到系統既有的規則檔（先備份舊檔） */


/* ------------------------------------------------------------ 建議（advise.c）：資料驅動的風險提示 */
enum { FA_INFO, FA_WARN, FA_BAD };                 /* 藍／橘／紅 */
typedef struct {
	const char *id;                  /* 規則代號（用來「不再提示」） */
	int level;
	char title[160], why[200], how[240], fp[160];   /* 標題、為什麼、建議做法、可能的誤報 */
	const char *btn;                 /* 按鈕文字（NULL＝沒有） */
	const char *act;                 /* 按鈕動作代號：only_lan、goto_protect、apply_basic、narrow_src… */
	int rule_idx;                    /* 套用到哪一條（被遮蔽時指向被遮蔽的那條；-1＝整體） */
} FwAdvice;
typedef struct {
	char my_ip[48]; char lan[48]; char gateway[48]; char dns[48];   /* 空字串＝不知道 */
	long now;                         /* 現在時間（過期判斷） */
	int has_other_fw;                 /* 有 ufw／firewalld／Docker 在管 */
} FwCtx;
/* 檢查一條規則（表單或匯入）；回傳建議數 */
int fw_advise_rule(const FwR *r, const char *chain, const FwCtx *ctx, FwAdvice *out, int max);
/* 檢查整份快照（預設政策、被遮蔽的規則…） */
int fw_advise_snap(const FwSnap *s, const FwCtx *ctx, FwAdvice *out, int max);
/* 不再提示：id|指紋 的清單（記憶在使用者資料夾） */
int fw_ignore_has(const char *list, const char *id, const char *fp);
const char *fw_advise_fp(const FwR *r, char *buf, size_t n);
int fw_cidr_contains(const char *outer, const char *inner);   /* IPv4／IPv6：outer 包含 inner */


/* ------------------------------------------------------------ 操作（ops.c；helper 與命令列共用，需要 root） */
const char *fw_var_dir(void);
int fw_valid_target_ip(const char *in, char *norm, size_t n);       /* 單一 IP 或 CIDR（自動判斷家族） */
int fw_protect_load(FwProtect *p);                                  /* /var/lib/pomelo-firewall/protect.conf */
int fw_protect_save(const FwProtect *p);
int fw_protect_parse_kv(FwProtect *p, const char *text, char *err, size_t en);   /* key=value 逐行，嚴格驗證 */
int fw_protect_format_kv(const FwProtect *p, Sb *out);
int fw_ops_protect_apply(const FwProtect *p, char *err, size_t en);
int fw_ops_protect_remove(char *err, size_t en);
int fw_ops_protect_active(void);                                    /* INPUT 有跳到 POMELO_INPUT 嗎 */
int fw_ops_ban(const char *ip, long secs, const char *reason, char *err, size_t en);
int fw_ops_unban(const char *ip, char *err, size_t en);
int fw_ops_allow(const char *ip, int add, char *err, size_t en);
int fw_ops_bans_json(Sb *out);
/* 安全網：套用後 N 秒內沒有 confirm 就還原到備份（systemd-run 暫時單元，沒有 systemd 時用脫離的子行程） */
int fw_pending_start(const char *backup, int secs, const char *helper_path, char *err, size_t en);
int fw_pending_info(long *deadline, char *backup, size_t n);
int fw_pending_confirm(void);
int fw_pending_revert(int force);
void fw_history_add(const char *action, const char *detail);


/* ------------------------------------------------------------ 用戶端（client.c）：GUI 與命令列用，經 pkexec 呼叫 helper */
typedef struct FwClient FwClient;
FwClient *fw_client_open(void);                                    /* 還沒授權前不會彈出密碼視窗：第一次 call 才啟動 helper */
void fw_client_close(FwClient *c);
int fw_client_fake(const FwClient *c);                             /* 1＝假資料（POMELO_FW_FAKE=資料夾，測試與截圖用） */
/* 呼叫 helper 子命令；回傳 helper 結束碼（-1＝無法啟動、126／127＝沒有授權），*out 是 malloc 的輸出 */
int fw_client_call(FwClient *c, const char *verb, const char *const *args, int nargs, const char *payload, char **out);
int fw_client_snapshot(FwClient *c, FwSnap *s);
int fw_batch_build(const FwEditSet *es, int timeout, int accept_risk, const char *client_ip, int force, Sb *out);
/* 匯出匯入 */
int fw_export_iptables(const FwSnap *s, Sb *out);                  /* iptables-save 格式（IPv4；IPv6 接在 "# ip6tables" 之後） */
int fw_export_json(const FwSnap *s, Sb *out);
int fw_import_text(const char *text, size_t len, const FwSnap *cur, FwEditSet *es, Sb *report, int *nrej);   /* iptables-save 或 Pomelo JSON；有大小與格式上限 */
const char *fw_helper_path(void);

#endif
