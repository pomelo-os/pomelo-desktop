/* SPDX-License-Identifier: GPL-3.0-or-later */
/* intr.h — 主機醫生「入侵檢查／日誌／時間線／處置」的共用型別與介面
 *
 * 這一組檔案放在 pomelo-doctor/intrusion/，核心不需要顯示器與 libpomelo（單元測試與容器測試直接編）。
 * 誠實原則：只能說「發現跡象」或「沒有發現已知跡象」，不能說「確定沒有被入侵」——在本機上做的檢查，
 * 被攻陷的核心（rootkit）可以欺騙它；所以每次結果都附上 INTR_CAVEAT。
 *
 * 所有檢查都是唯讀的：不寫系統檔案，只寫主機醫生自己的資料夾（基準、「標為正常」、完整性快取、歷史）。
 * 假根目錄：POMELO_DOCTOR_ROOT 指到測試資料夾時，/proc、/sys、/etc、/var、/usr、/home 都從那裡讀（沿用 dr_root()）。 */
#ifndef INTR_H
#define INTR_H
#include "../doctor.h"
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>

/* ---------------------------------------------------------------- 共用工具（intr-util.c） */
#define INTR_PATH 512
/* 假根目錄路徑：R(buf, "/etc/passwd") */
char *intr_R(char *buf, size_t n, const char *p);
/* 逐行走訪一個文字檔（最多 maxb 位元組；不存在回傳 0）。cb 回傳非 0 就中止 */
typedef int (*intr_line_cb)(const char *line, void *ud);
int intr_each_line(const char *path, size_t maxb, intr_line_cb cb, void *ud);
char *intr_slurp_max(const char *path, size_t maxb, size_t *len);   /* 讀檔，最多 maxb；呼叫者 free */
void intr_trim(char *s);
int intr_starts(const char *s, const char *pre);
int intr_ends(const char *s, const char *suf);
const char *intr_base(const char *path);
/* 小型雜湊：MD5（對照 dpkg 的 md5sums）與 SHA-256（證據包、「標為正常」、基準） */
typedef struct { uint32_t s[4]; uint64_t n; unsigned char b[64]; } IMd5;
void intr_md5_init(IMd5 *c); void intr_md5_add(IMd5 *c, const void *d, size_t n); void intr_md5_end(IMd5 *c, unsigned char out[16]);
typedef struct { uint32_t s[8]; uint64_t n; unsigned char b[64]; } ISha;
void intr_sha_init(ISha *c); void intr_sha_add(ISha *c, const void *d, size_t n); void intr_sha_end(ISha *c, unsigned char out[32]);
void intr_hex(const unsigned char *in, size_t n, char *out);
/* 檔案雜湊；cancel 非 NULL 且變成 1 就中止（回傳 -2）。成功 0，開不起來 -1 */
int intr_file_md5(const char *path, char *hex33, volatile int *cancel, long long *bytes);
int intr_file_sha256(const char *path, char *hex65, volatile int *cancel);
void intr_str_sha256(const char *s, char *hex65);
int intr_b64_decode(const char *in, size_t n, unsigned char *out, size_t max);
/* 執行外部指令（不經 shell）：降低優先權（nice 19、ionice idle）、可取消、有逾時；回傳標準輸出（呼叫者 free），失敗 NULL */
char *intr_run(const char *const *argv, int timeout_ms, volatile int *cancel, int lowprio);
void intr_lowprio_self(void);            /* 把目前行程的 CPU 與 I/O 優先權降到最低（背景檢查用） */
int intr_ioprio_class(void);             /* 目前行程的 ionice class（測試用）：0 無、1 即時、2 一般、3 idle */
void intr_utf8_fix(char *s);             /* 把不合法的 UTF-8 修成合法（snprintf 截斷、日誌的垃圾位元組） */
/* 輸入驗證 */
int intr_valid_user(const char *u);
int intr_valid_ip(const char *s);        /* IPv4／IPv6 文字（只允許 0-9a-fA-F.:） */
int intr_valid_srcname(const char *s);   /* 日誌來源代號白名單 */
/* 套件對應：哪些路徑屬於某個套件（dpkg 讀 .list；rpm 批次 rpm -qf） */
typedef struct IPkg IPkg;
IPkg *intr_pkg_open(volatile int *cancel);
int intr_pkg_kind(const IPkg *p);        /* 0 都不是、1 dpkg、2 rpm */
int intr_pkg_owned(IPkg *p, const char *path);    /* 1＝屬於套件、0＝不屬於、-1＝不知道（沒有套件管理員） */
void intr_pkg_prefetch(IPkg *p, const char *const *paths, int n);   /* rpm：先批次查好，之後 owned 才快 */
void intr_pkg_close(IPkg *p);
int intr_is_tmpdir(const char *p);       /* /tmp、/var/tmp、/dev/shm（含底下） */
int intr_is_sysdir(const char *p);       /* 系統執行檔位置：/usr/bin、/usr/sbin、/bin、/sbin、/usr/lib*、/usr/libexec、/lib* 、/opt、/snap */
time_t intr_mtime(const char *path);     /* lstat 的 mtime；沒有 -1 */

/* ---------------------------------------------------------------- 發現項目 */
enum { IC_INTEG, IC_PERSIST, IC_PROC, IC_NET, IC_KERNEL, IC_FS, IC_N };
typedef struct {
	char id[40];             /* intr.xxx；跟既有檢查重複的另外記在 dup_of */
	char dup_of[32];         /* 對應的既有項目（sec.process／sec.tmpexec／sec.autostart／sec.suid／sec.secureboot），空＝沒有 */
	int cat;                 /* IC_* */
	int sev;                 /* DR_SEV_* */
	int conf;                /* 可信度 0～100 */
	char title[160];         /* 一句結論 */
	char why[240];           /* 為什麼重要（白話） */
	char evidence[640];      /* 證據（可多行） */
	char advice[320];        /* 建議做法 */
	char fp[240];            /* 誤報說明：什麼情況下這是正常的 */
	char subject[256];       /* 對象（路徑或名稱；「標為正常」用） */
	char key[96];            /* 標為正常的鍵：id｜對象｜內容雜湊（前 16 碼） */
	time_t when;             /* 相關時間（檔案修改時間等；時間線用，0＝沒有） */
	int acked;               /* 使用者標為正常 */
	int pid;                 /* 相關行程（0＝沒有） */
	char user[48];           /* 相關使用者 */
	char ip[64];             /* 相關位址 */
} IFind;
typedef struct { IFind *v; int n, cap; } IFinds;
void intr_finds_free(IFinds *f);
IFind *intr_add(IFinds *f, const char *id, int cat, int sev, int conf);
/* 一個共用的格式化：title 與 evidence 用 printf 風格填 */
void intr_set_title(IFind *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void intr_add_evidence(IFind *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void intr_set_subject(IFind *f, const char *subject, int hash_file);   /* 設對象並算 key（hash_file＝1 時用檔案內容雜湊） */
const char *intr_cat_name(int cat);

/* ---------------------------------------------------------------- 掃描選項與結果 */
typedef struct {
	int deep;                /* 完整：全掃重點目錄的完整性、記憶體映射、網頁木馬 */
	int light;               /* 輕量（每週排程）：不需要管理員、低 I/O，略過完整性與 setuid 全掃 */
	int admin;               /* 以管理員權限執行（經 pkexec 的那一份）：也讀 /root、sudoers、他人行程 */
	int web;                 /* 掃網頁目錄的木馬特徵 */
	int days;                /* 「近期」的天數（預設 7） */
	int no_cache;            /* 完整性不用快取 */
	int no_baseline_write;   /* 不寫基準與「新增」比對的記錄（測試與唯讀驗證用；預設會寫主機醫生自己的資料夾） */
	volatile int *cancel;    /* 變 1＝取消 */
	volatile int *progress;  /* 0～100 */
	volatile int *stage;     /* 目前第幾類（IC_*），-1＝完成 */
	time_t now;              /* 0＝現在 */
} IOpts;

#define INTR_CAVEAT_ZH "這是在本機上做的檢查，無法排除高明的入侵（例如核心層的 rootkit 可以欺騙本機的檢查）。若你懷疑已被入侵，請參考「被攻擊時的處置」，並用外部乾淨的環境（開機光碟）檢查。"
const char *intr_caveat(void);
enum { IV_NONE, IV_SUSPECT, IV_STRONG };   /* 沒有發現已知跡象／發現可疑跡象／發現強烈跡象 */
typedef struct {
	IFinds f;
	int n_crit, n_high, n_med, n_low, n_info;   /* 沒被標為正常的各嚴重度數量 */
	int n_acked;
	int verdict;             /* IV_* */
	char headline[240];
	int skipped[IC_N];       /* 該類有幾項因為沒有權限／沒有工具而略過 */
	char skipped_why[IC_N][160];
	int ran[IC_N];
	double secs, cpu_secs;
	time_t ts;
	int deep, light, admin_part;
	int bytes_hashed_mb;     /* 完整性檢查讀了多少 MB */
	int nproc;               /* 看過幾個行程 */
	int nfiles;              /* 看過幾個檔案（概略） */
	/* 入口與暴露（來自安全總覽，不重複判斷） */
	int entry_brute, entry_newkeys, entry_public_ports, entry_valid;
	char pkgtool[16];        /* dpkg／rpm／無 */
} IResult;
void intr_result_free(IResult *r);
/* 執行全部檢查（可在背景執行緒）。回傳 0；各類結果合併、依嚴重度×可信度排序、套用「標為正常」 */
int intr_scan(IResult *r, const IOpts *o);
void intr_opts_default(IOpts *o);
/* 各類檢查（intr-*.c）；都只讀。ctx 內有 pkg 查詢與目前選項 */
typedef struct { const IOpts *o; IPkg *pkg; IFinds *out; time_t now; int nproc, nfiles, skipped, mbhashed; char skip_why[160]; const char *dir; int prog_lo, prog_hi; } ICtx;
void intr_prog(const ICtx *c, double frac);   /* 這一類內部進度 0～1 → 整體 0～100 */
void intr_procs_cleanup(void);
void intr_check_persist(ICtx *c);
void intr_check_procs(ICtx *c);
void intr_check_net(ICtx *c);
void intr_check_kernel(ICtx *c);
void intr_check_fs(ICtx *c);
void intr_check_integrity(ICtx *c);
/* 標為正常（「標為正常並記住」：存在 dr_dir()/intr-ack.tsv，鍵＝id｜對象｜雜湊） */
int intr_ack_add(const char *key, const char *note);
int intr_ack_remove(const char *key);
int intr_ack_has(const char *key);
int intr_ack_list(char (*keys)[96], int max);
/* 基準（「新增的」比對）：name 是 persist.keys／accounts／sudo／units／setuid／groups；items 每項一行字串 */
int intr_base_has(const char *name);                     /* 有沒有建立過基準 */
int intr_base_contains(const char *name, const char *item);
void intr_base_save(const char *name, const char *const *items, int n);
/* 輸出 */
void intr_print_text(const IResult *r, FILE *f, int brief, int anon);
void intr_print_json(const IResult *r, FILE *f, int anon);
int intr_exit_code(const IResult *r);        /* 無跡象 0、中低度 1、高度（含嚴重）2 */
void intr_summarize(IResult *r);             /* 算數量、結論與等級 */
/* 歷史（入侵跡象數量；趨勢圖用）：dr_dir()/intr-hist.tsv，每行：ts high med low verdict deep */
int intr_hist_add(const IResult *r, int source);
typedef struct { time_t ts; int crit, high, med, low, verdict, deep, source; } IHist;
int intr_hist_load(IHist **out, time_t since);
int intr_hist_last(IHist *h);
/* 整合：把高嚴重度（HIGH 以上、未標為正常）的項目併進安全總覽的待辦；跟既有項目 id 重複的（dup_of）不再加。回傳加了幾項 */
int intr_merge_into_sec(DrFindings *sec, const IResult *r);
/* 通知：高嚴重度時產生要發的通知（24 小時節流由 dr_alert_throttle 做）；回傳個數 */
int intr_alerts(const IResult *r, DrAlert *out, int max);
/* 把結果存起來給 GUI 與採樣程式用（上一次的結果，序列化成 dr_dir()/intr-last.tsv） */
int intr_save_last(const IResult *r);
int intr_load_last(IResult *r);
/* 診斷頁互相指引：CPU 吃重的行程名稱是不是已知挖礦／可疑名稱 */
int intr_name_is_miner(const char *name);
/* 管理員那一份：以 root 執行 pomelo-doctor --intr-admin <操作>；白名單：scan、log <來源> [秒數]。args 驗證不過回傳 -1 */
int intr_admin_main(int argc, char **argv, FILE *out);
int intr_admin_run_scan(IResult *r, const IOpts *o);   /* 透過 pkexec 取得管理員那份的發現（併進 r） */
int intr_result_parse(IResult *r, const char *text);   /* 解析 intr_print_serial 的輸出 */
void intr_print_serial(const IResult *r, FILE *f);

/* ---------------------------------------------------------------- 資料表（intr-data.c） */
typedef struct { const char *name; const char *kind; } IMinerName;
extern const IMinerName intr_miners[]; extern const int intr_nminers;
typedef struct { const char *id; int sev; int conf; const char *why; const char *pat[4]; const char *fp; } ISuspRule;
extern const ISuspRule intr_susp_rules[]; extern const int intr_nsusp;
/* 一行指令／設定是否有可疑特徵：回傳規則（NULL＝沒有）。pat 全部都要出現（不分大小寫；不用正規表示式） */
const ISuspRule *intr_susp_line(const char *line);
int intr_port_is_miner(int port);
int intr_port_is_tor(int port);
const char *intr_taint_text(int bit, const char **common);   /* 核心 tainted 位元的白話 */
extern const int intr_ntaint;
int intr_benign_tmp_exe(const char *exe);       /* 合理的 /tmp 執行檔（AppImage、go build…） */
int intr_benign_home_hidden(const char *exe);   /* 合理的家目錄隱藏資料夾執行檔 */
int intr_benign_preload(const char *lib);       /* 合理的 LD_PRELOAD 函式庫 */
int intr_system_comm(const char *comm);         /* 常被偽裝的系統程式名稱 */
int intr_known_vendor_module(const char *mod);  /* NVIDIA、VirtualBox… 的外部模組 */
int intr_allowed_hidden(const char *dir, const char *name);   /* 這個資料夾裡合理的隱藏檔名 */

/* ---------------------------------------------------------------- 日誌（logsrc.c／logview.c／utmp.c） */
enum { LS_JOURNAL, LS_AUTH, LS_SECURE, LS_SYSLOG, LS_MESSAGES, LS_KERN, LS_DPKG, LS_DNF, LS_UFW, LS_CRON, LS_DMESG, LS_WTMP, LS_BTMP, LS_AUDIT, LS_N };
/* 安全事件類別（可切換顯示） */
enum { EV_FAIL_LOGIN, EV_OK_LOGIN, EV_SUDO, EV_ACCOUNT, EV_PASSWD, EV_SSHKEY, EV_SERVICE, EV_KERNEL, EV_MODULE, EV_FIREWALL, EV_PKG, EV_CRON, EV_SSHD_ODD, EV_SEGFAULT, EV_N };
#define EV_BIT(e) (1u << (e))
#define EV_ALL ((1u << EV_N) - 1)
const char *intr_ev_name(int ev);
const char *intr_ev_glyph(int ev);        /* 單一字元圖示（! + $ …） */
int intr_ev_sev(int ev, int root_login);  /* 這類事件的預設嚴重度：DR_SEV_* */
typedef struct {
	int ev;                  /* EV_*，-1＝不是安全事件 */
	int level;               /* 0 錯誤、1 警告、2 資訊（syslog prio 對應） */
	char user[48], ip[64], unit[48], method[16], target[64];
	int pid;
	int root;                /* 與 root 有關 */
} IEvent;
/* 分類一行已經去掉時間的訊息（ident 是程式名稱）；回傳 EV_* 位元遮罩（可能多個）；fill 可為 NULL */
unsigned intr_classify(const char *ident, const char *msg, IEvent *fill);
int intr_level_from_text(const char *msg);   /* 沒有 syslog 等級時由關鍵字猜 */
/* utmp／wtmp／btmp 二進位解析（x86_64 與 aarch64 的 struct utmp 都是 384 位元組；32 位元 time_t 版本的 timeval 是 8 位元組，
 * 位元組序以參數指定；剩下的相容性由 ut_type／ut_line 的合理性檢查處理） */
typedef struct { int type; int pid; char line[33], id[5], user[33], host[257]; time_t ts; char addr[48]; } IUtmp;
typedef int (*intr_utmp_cb)(const IUtmp *u, void *ud);
/* 解析一段記憶體；回傳成功解析的筆數。layout：0 自動、1 glibc 64 位元（384 B）、2 32 位元 time_t（384 B，tv 各 4 位元組）、3 大端 */
int intr_utmp_parse(const unsigned char *buf, size_t len, int layout, intr_utmp_cb cb, void *ud);
int intr_utmp_detect(const unsigned char *buf, size_t len);   /* 回傳 layout（1～3）或 0 */
/* 日誌來源與索引 */
typedef struct { int id; char name[24]; char path[INTR_PATH]; int avail; int need_admin; int lines; char label[48]; } ISource;
int intr_sources(ISource *out, int max);   /* 偵測哪些來源存在（只 stat，不讀內容；不執行外部指令） */
const char *intr_source_name(int id);
typedef struct IView IView;
typedef struct {
	time_t from, until;      /* 0＝不限 */
	int level_max;           /* 0 錯誤、1 警告、2 資訊（含更嚴重）；預設 2 */
	unsigned ev_mask;        /* 只顯示這些事件類別（EV_ALL＝不篩）；security 為 1 時只顯示安全事件 */
	int security;            /* 1＝只顯示安全事件 */
	unsigned src_mask;       /* 來源（1<<LS_*），0＝全部 */
	char unit[48];           /* 服務／程式名稱（空＝不篩） */
	char text[200];          /* 全文：多個關鍵字（空白分隔，AND）、-字 排除、"片語" */
	int max_lines;           /* 索引上限（預設 4,000,000） */
	int journal_lines;       /* journalctl 最多讀幾行（由新到舊；預設 100,000；避免掃描整個 journal） */
	int time_limit;          /* 讀 journald 的總時間上限（秒，0＝不限）；到了就用已讀到的並標示「只看了最近的 N 行」 */
} IFilter;
void intr_filter_default(IFilter *f);
IView *intr_view_new(void);
void intr_view_free(IView *v);
/* 建索引：串流讀取各來源（不載入記憶體），可取消，progress 0～100。admin_dir：管理員那一份存放的暫存資料夾（NULL＝沒有） */
int intr_view_load(IView *v, const IFilter *f, const char *admin_dir, volatile int *cancel, volatile int *progress);
int intr_view_filter(IView *v, const IFilter *f, volatile int *cancel);   /* 套用篩選，回傳符合的行數 */
int intr_view_partial(const IView *v, long *jlines);   /* journald 只讀了最近的一部分（行數或時間上限）：1，並回傳讀到幾行 */
long intr_view_total(const IView *v);          /* 索引了幾行（未篩選） */
long intr_view_count(const IView *v);          /* 目前篩選後幾行 */
int intr_view_truncated(const IView *v);       /* 超過索引上限 */
typedef struct { time_t ts; int src, level, ev; unsigned evmask; char unit[48]; char text[1024]; long idx; int pid; char file[INTR_PATH]; long off; } ILine;
int intr_view_line(IView *v, long row, ILine *out);       /* 篩選後的第 row 行（0 起算） */
int intr_view_raw(IView *v, long idx, ILine *out);        /* 未篩選的第 idx 行 */
long intr_view_row_of(IView *v, long idx);               /* 未篩選的 idx 在篩選後的位置，-1＝不在 */
long intr_view_find_time(IView *v, time_t t);            /* 篩選後第一個 ts >= t 的列 */
void intr_view_stats(const IView *v, int *per_ev, int ev_n, long *per_level3);
size_t intr_view_mem(const IView *v);          /* 索引使用的記憶體（位元組） */
int intr_view_sources_used(const IView *v, char (*names)[24], int max);
/* 匯出：text／json；anon＝去識別化 */
int intr_view_export(IView *v, const char *path, int json, int anon, const IFilter *f, long max_rows);
int intr_logs_summary(FILE *out, time_t from, time_t until);   /* 安全事件的白話摘要（給小幫手與報告） */
int intr_logs_fetch_admin(const char *dir, int secs, volatile int *cancel);   /* 需要管理員的來源：經 pkexec 取日誌行存進 dir（呼叫者用完要刪） */
long intr_view_raw_find(IView *v, time_t t);            /* 未篩選的索引裡第一個 ts >= t 的位置 */
/* 即時追蹤（使用者開啟且頁面可見時才呼叫；用 inotify 與 journalctl -f，沒有輪詢）：回傳要 poll 的 fd 數；fd 可讀時呼叫 pump，回傳新增行數 */
int intr_view_follow_start(IView *v, int *fds, int max);
int intr_view_follow_pump(IView *v);
void intr_view_follow_stop(IView *v);
int intr_parse_when(const char *s, time_t now, time_t *out);   /* 1h 24h 7d today yesterday 2026-11-14 12:00 @epoch */
void intr_events_text(const IEvent *e, char *out, size_t n);   /* 解析欄位的白話 */

/* ---------------------------------------------------------------- 帶去別的工具看（crosstool.c）
 * 「在封包分析器中查看」：pomelo-packets --prepare …（絕不自動開始擷取，使用者要在那個視窗同意須知並自己確認）；
 * 「在網路探索中查看這台設備」：pomelo-netscan --show-device IP。PATH 找不到那個程式就不提供。所有值先驗證，不經 shell。 */
int intr_valid_ipaddr(const char *s);
int intr_valid_iso8601(const char *s);
void intr_iso8601(time_t t, char *out, size_t n);
void intr_clean_note(const char *in, char *out, size_t n);
int intr_packets_argv(const char *ip, time_t when, const char *note, char (*a)[200], int max);
int intr_netscan_argv(const char *ip, char (*a)[200], int max);
int intr_have_packets(void);
int intr_have_netscan(void);
int intr_packets_open(const char *ip, time_t when, const char *note);   /* 0＝已開啟、-1＝輸入不合法、-2＝沒有安裝 */
int intr_netscan_open(const char *ip);

/* ---------------------------------------------------------------- 時間線（timeline.c） */
typedef struct {
	time_t ts; int sev; int ev; int src;
	char text[320]; char user[48], ip[64], unit[48]; int pid;
	int evidence;            /* 標記為證據 */
	int from_finding;        /* 1＝來自入侵檢查的發現 */
	char note[160];
} TEvent;
typedef struct { TEvent *v; int n, cap; } Timeline;
void tl_free(Timeline *t);
int tl_add(Timeline *t, const TEvent *e);       /* 依時間排序插入；相同時間與文字不重複。回傳索引 */
void tl_remove(Timeline *t, int i);
int tl_save(const Timeline *t);                 /* dr_dir()/intr-timeline.tsv */
int tl_load(Timeline *t);
void tl_from_line(const ILine *l, TEvent *e);
void tl_from_finding(const IFind *f, TEvent *e);
/* 自動建議：以 anchor 為中心 ±window 秒（預設 600）內，同一使用者／來源 IP／行程／服務的安全事件，與一般鄰近的安全事件。回傳個數 */
int tl_suggest(IView *v, const TEvent *anchor, int window_s, TEvent *out, int max, int *score_out);
/* 重建「何時開始、做了什麼」：依時間排序後，從第一個可疑事件說起的一段白話敘述 */
void tl_narrative(const Timeline *t, char *out, size_t n);

/* ---------------------------------------------------------------- 證據包與處置（evidence.c／respond.c） */
typedef struct {
	const char *outdir;      /* 存放資料夾 */
	const char *passphrase;  /* 非 NULL＝用 gpg 對稱加密（沒有 gpg 回傳錯誤） */
	const IResult *res;
	const Timeline *tl;
	IView *view; const IFilter *filter;   /* 被標記的日誌行與目前篩選結果的摘要 */
	char out_path[INTR_PATH];             /* 回傳：最後的檔案 */
	char sha256[65];
	char msg[200];
	int nfiles;
} IEvid;
int intr_evidence_build(IEvid *e);
void intr_rmtree(const char *path);              /* 遞迴刪除（只用在自己建立的暫存資料夾） */
void intr_rmtree(const char *path);              /* 遞迴刪除（只用在自己建立的暫存資料夾） */
int intr_evidence_verify(const char *path, const char *sha_file, char *msg, size_t n);   /* 0＝符合 */
void intr_redact(char *s);                      /* 遮蔽密碼雜湊、私鑰、password= token= 之類（就地） */
int intr_has_secret(const char *s);             /* 還有沒有密碼雜湊或私鑰特徵（驗證用） */
typedef struct { int nmcli, rfkill, pfw, gpg; int net_off; } IRespond;
void intr_respond_probe(IRespond *r);
int intr_net_down(char *msg, size_t n);         /* nmcli networking off（或 rfkill block all）。呼叫者要先確認 */
int intr_net_up(char *msg, size_t n);
const char *intr_steps_text(int i);             /* 步驟的標題（i：0～5） */
const char *intr_step_body(int i);              /* 步驟說明 */
#endif
