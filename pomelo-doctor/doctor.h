/* SPDX-License-Identifier: GPL-3.0-or-later */
/* doctor.h — 主機醫生（pomelo-doctor）的共用型別與介面
 *
 * 分層：
 *   核心（不需要顯示器；單元測試直接編）：store.c 歷史儲存、trend.c 趨勢與預測、events.c 套件變更、snap.c 目前狀態、
 *     rules.c 診斷規則表、logparse.c 登入日誌解析、sec.c 安全總覽、risk 分數、sample.c 採樣、report.c 報告
 *   外殼：conf.c（設定）、cli.c（命令列）、gui.c（視窗）、notify.c（通知）、main.c
 *
 * 測試：POMELO_DOCTOR_DIR 指到歷史資料夾、POMELO_DOCTOR_ROOT 是假的根目錄（讀 /proc、/sys、/etc、/var 都從這裡讀）。 */
#ifndef DOCTOR_H
#define DOCTOR_H
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <unistd.h>

#ifdef DR_CORE_TEST
#define _(s) (s)
#define N_(s) (s)
#else
#include <pomelo-settings.h>
#endif

#define LEN(a) (sizeof(a) / sizeof((a)[0]))
#define DR_DAY 86400

/* ---------------------------------------------------------------- 設定 */
typedef struct {
	int interval;        /* 採樣：0 關閉、1 每天一次、2 只在登入時 */
	int keep_days;       /* 歷史保留天數（預設 180） */
	int max_kb;          /* 歷史檔大小上限（KB，預設 8192） */
	int notify;          /* 嚴重問題通知（預設開） */
	int names;           /* 記錄吃資源的行程名稱（預設關：只記錄摘要） */
	int check_days;      /* 幾天沒有完整體檢就在採樣時提醒（0＝不提醒；預設 7） */
} DrConf;
void dr_conf_default(DrConf *c);
void dr_conf_load(DrConf *c);                 /* 從 pm_conf（doctor.*） */
void dr_conf_save(const DrConf *c);

/* ---------------------------------------------------------------- 路徑與假根目錄 */
const char *dr_dir(void);                     /* 歷史資料夾（建立好；失敗回傳 NULL） */
const char *dr_root(void);                    /* 「」或測試用的假根目錄 */
char *dr_path(char *buf, size_t n, const char *p);   /* dr_root() + p */
char *dr_slurp(const char *path, size_t *len); /* 讀整個檔（最多 8 MB）；呼叫者 free */

/* ---------------------------------------------------------------- 歷史記錄 */
#define DR_MAXMNT 8
#define DR_MAXISS 12
typedef struct {
	time_t ts;
	int nmnt;
	struct { char path[48]; double total, avail; } mnt[DR_MAXMNT];   /* 位元組 */
	double mem_total, mem_avail, swap_total, swap_used;            /* MB */
	double load1; int ncpu;
	double boot_s;       /* 開機耗時（秒，<0＝不知道） */
	double bat_health;   /* 電池健康度 %（<0＝沒有電池） */
	double temp;         /* 最高溫度 °C（<0＝不知道） */
	int upd, failed, pkgs;   /* 待更新數、失敗服務數、已安裝套件數（-1＝不知道） */
	int risk;            /* 風險分數（-1＝沒算） */
	char kernel[48];
	char failed_names[96];   /* 逗號分隔 */
	double uptime_s;
	char top[96];            /* 吃記憶體最多的行程名稱（只有設定「記錄行程名稱」才有；只有名稱，沒有命令列與路徑） */
} DrSample;

typedef struct { char id[32]; int level; char title[112]; } DrIssue;   /* level：0 正常 1 提醒 2 注意 3 問題（跟 PM_CHK_* 一樣的順序，不含 SKIP） */
typedef struct {
	time_t ts;
	int score;           /* 0～100 */
	int n[5];            /* 各燈號數量 */
	int source;          /* 0 手動、1 排程 */
	int nissue;
	DrIssue issue[DR_MAXISS];
} DrCheck;
typedef DrCheck DrSec;   /* 安全總覽：score＝風險分數（越高越危險），issue.level＝嚴重度 */

typedef struct { time_t ts; char act[12], by[8], items[160]; int ok, skip, fail; } DrHardEv;   /* 安全強化事件：act＝apply／restore，by＝gui／cli */
typedef struct {
	DrSample *s; int ns, cs;
	DrCheck *c; int nc, cc;
	DrSec *r; int nr, cr;
	DrHardEv *e; int ne, ce;   /* 安全強化事件 */
	int bad_lines;       /* 讀到壞掉的行數（校驗碼不符或格式錯誤） */
	long bytes;
} DrHist;

int dr_store_add_sample(const char *dir, const DrSample *s);
int dr_store_add_check(const char *dir, const DrCheck *c);
int dr_store_add_sec(const char *dir, const DrSec *r);
/* 讀歷史（since＝只要這個時間之後的，0＝全部）；損壞的行跳過並計數；整個檔都壞掉時改名成 .bad 重新開始 */
int dr_store_load(const char *dir, DrHist *h, time_t since);
void dr_hist_free(DrHist *h);
/* 修剪：丟掉超過保留天數的、校驗碼不符的行；超過大小上限就從最舊的丟。原子改寫（tmp＋rename）。回傳丟掉的行數，-1＝失敗 */
int dr_store_prune(const char *dir, int keep_days, long max_bytes, time_t now);
int dr_hist_oldest(const char *dir, time_t *ts);
/* 序列化（測試用） */
void dr_sample_line(const DrSample *s, char *out, size_t n);
int dr_sample_parse(const char *body, DrSample *s);
/* 最近一次完整體檢的詳細項目（含修正動作）存成 last-check.tsv，讓總覽重新開啟時還看得到 */
typedef struct { char id[32]; int level; char title[160], detail[1024], advice[512], fix[32], fix_arg[256], fix_label[64]; } DrItem;
int dr_store_save_items(const char *dir, const DrItem *it, int n, time_t ts);
int dr_store_load_items(const char *dir, DrItem **out, time_t *ts);   /* 回傳個數；呼叫者 free(*out) */

/* ---------------------------------------------------------------- 趨勢與預測 */
enum { DR_M_DISK, DR_M_MEM, DR_M_SWAP, DR_M_BOOT, DR_M_LOAD, DR_M_TEMP, DR_M_BAT, DR_M_UPD, DR_M_FAILED, DR_M_N };
/* 取一條時間序列（t＝秒、y＝數值）；mnt 只有 DR_M_DISK 用（NULL＝使用率最高的那個掛載點）。回傳點數 */
int dr_series(const DrHist *h, int metric, const char *mnt, time_t from, time_t to, time_t *t, double *y, int max);
const char *dr_metric_name(int m);     /* 「磁碟使用率」…（已翻譯） */
const char *dr_metric_unit(int m);

typedef struct { int ok; double slope, se, intercept, r2, resid_sd, span_days; int n; } DrFit;   /* x 的單位：天；slope＝每天變化 */
int dr_fit(const time_t *t, const double *y, int n, DrFit *f);

enum { DR_FC_NODATA, DR_FC_NOISY, DR_FC_FLAT, DR_FC_FALLING, DR_FC_OK, DR_FC_FULL };
typedef struct {
	int status;
	double days, days_lo, days_hi;   /* 預計幾天後滿（OK 時；lo＝最樂觀、hi＝最悲觀…見 trend.c），95% 信賴範圍 */
	double rate;                     /* 每天增加的位元組 */
	double r2; int n; double span_days;
	char mnt[48];
	double used_pct, avail, total, room;   /* room＝到「滿」還剩的位元組（用到 99.5%） */
} DrForecast;
/* 磁碟：依最近 window 天的成長速度預測幾天後滿。資料少於 7 天或少於 5 筆→NODATA；波動太大（R²<0.25 且殘差大）→NOISY */
void dr_forecast_disk(const DrHist *h, const char *mnt, time_t now, int window, DrForecast *fc);
/* 通用預測：y 是連續數值，回傳到達 limit 要幾天（同上狀態） */
void dr_forecast_series(const time_t *t, const double *y, int n, double limit, DrForecast *fc);
/* 異常點：以中位數與 MAD 找出明顯偏高（dir>0）或偏低（dir<0）的點，至少 10 個點才判斷；回傳個數 */
int dr_anomalies(const double *y, int n, int dir, double min_ratio, int *idx, int max);
double dr_median(const double *y, int n);
double dr_forecast_text(const DrForecast *fc, char *out, size_t n);   /* 白話一句；回傳 days 或 -1 */

/* ---------------------------------------------------------------- 異常點前後的變更 */
/* 日期 day（當天 00:00）前後各 span 天內：新增／更新／移除的套件、核心變更、服務失敗的變化；每行一件事，回傳行數 */
int dr_events_around(const DrHist *h, time_t day, int span, char (*out)[160], int max);
int dr_parse_dpkg_log(const char *text, time_t from, time_t to, char (*out)[160], int max);
int dr_parse_dnf_log(const char *text, time_t from, time_t to, char (*out)[160], int max);

/* ---------------------------------------------------------------- 目前狀態與診斷 */
typedef struct { int pid, uid; char comm[24]; double cpu, rss_mb, io_mb; } DrProc;
typedef struct { char unit[64]; int restarting; } DrSvc;
typedef struct { char name[64]; double secs; } DrBlame;
typedef struct {
	time_t ts;
	int ncpu;
	double cpu_busy, iowait;                 /* % */
	double load1, load5, load15;
	double psi_cpu, psi_io, psi_mem;         /* avg10，-1＝核心沒有 PSI */
	double mem_total, mem_avail, swap_total, swap_used;   /* MB */
	double swap_io;                          /* 每秒換進換出的頁數 */
	DrProc top_cpu[5], top_mem[5], top_io[5]; int ncpu_p, nmem_p, nio_p;
	int nmnt;
	struct { char path[48]; double total, avail; double inode_pct; } mnt[DR_MAXMNT];
	double temp, freq_ratio;                 /* °C；目前頻率／最高頻率（<0＝不知道） */
	long throttle;                           /* 核心記錄的降頻次數（累計） */
	char bg[8][32]; int nbg;                 /* 背景工作：clamscan、apt、updatedb… 的名稱 */
	char bgkind[8];                          /* 每個背景工作的類型：s 掃描、u 更新、i 索引 */
	DrSvc svc[8]; int nsvc;                  /* 失敗或一直重啟的服務 */
	int syn_sent, close_wait;                /* 網路卡住的跡象 */
	double uptime_s;
	double journal_mb;
	int reboot_required;
	double boot_s; DrBlame blame[8]; int nblame; double boot_kernel_s, boot_user_s;  /* 開機分析（沒有 systemd 時 boot_s<0） */
	/* 歷史基準（沒有歷史的欄位是 -1） */
	double base_boot, base_mem_avail, base_load, base_swap; int base_days, base_n;
	int names_ok;                            /* 可以顯示行程名稱（使用者沒有關掉） */
	/* 顯卡（pomelo-gpu --brief；沒有 NVIDIA 顯示卡或沒有 pomelo-gpu 時是 -1）：最高的顯示記憶體使用率、GPU 使用率、溫度；降速 1 過熱 2 功耗上限 3 兩者 */
	double gpu_vram, gpu_util, gpu_temp; int gpu_thr; char gpu_name[64];
} DrSnap;
/* 收集目前狀態（約 0.6 秒：CPU 與 I/O 要量兩次）。h 可以是 NULL（沒有歷史就沒有基準） */
void dr_snap_collect(DrSnap *s, const DrHist *h, int with_boot);
void dr_snap_baseline(DrSnap *s, const DrHist *h);   /* 填入歷史基準（可以晚一點在主執行緒做，量測的執行緒不必碰歷史） */
void dr_top_mem_names(char *out, size_t n);   /* 吃記憶體最多的三個行程名稱（逗號分隔） */
int dr_parse_blame(const char *text, DrBlame *b, int max);                 /* systemd-analyze blame 輸出 */
int dr_parse_analyze_time(const char *text, double *kernel, double *user, double *total);   /* systemd-analyze time 輸出 */
double dr_parse_secs(const char *s);                                      /* 「1min 3.2s」「850ms」→ 秒 */

enum { DR_SEV_INFO, DR_SEV_LOW, DR_SEV_MED, DR_SEV_HIGH, DR_SEV_CRIT };   /* 嚴重度（也用在安全總覽） */
typedef struct {
	char id[32];
	int sev;                 /* DR_SEV_* */
	int conf;                /* 可信度 0～100 */
	char title[160];         /* 一句結論 */
	char evidence[480];      /* 證據：數字、行程名（可多行） */
	char baseline[160];      /* 跟平常比（空＝沒有歷史） */
	char advice[320];
	char why[240];           /* 為什麼重要（安全總覽用） */
	char fix[32];            /* 修正動作代號，空＝沒有 */
	char fix_arg[256];
	char fix_label[64];
} DrFinding;
typedef struct { DrFinding *f; int n, cap; } DrFindings;
void dr_findings_free(DrFindings *r);
/* 規則表：一條規則一列（rules.c）；cond 回傳 >0 表示成立（值給證據用） */
int dr_rules_count(void);
const char *dr_rule_id(int i);
void dr_diagnose(const DrSnap *s, DrFindings *out);   /* 依「可信度×嚴重度」由高到低排序 */
void dr_diagnose_text(const DrFindings *r, const DrSnap *s, FILE *f);
void dr_diagnose_json(const DrFindings *r, const DrSnap *s, FILE *f);
void dr_boot_diagnose(const DrSnap *s, DrFindings *out);   /* 開機變慢：拖慢最多的服務與跟平常比 */
int dr_fix_argv(const char *fix, const char *arg, char **argv, int max, int *admin, char *msg, size_t n);   /* 修正動作要執行的指令；0＝不能 */
const char *dr_sev_name(int sev);
int dr_fw_write(void);              /* 1＝允許改防火牆（POMELO_DOCTOR_FW_WRITE=1；預設 0，只顯示不改） */
int dr_valid_unit(const char *u);   /* 服務名稱（只允許字母數字與 @._:-） */
int dr_valid_port(const char *p);   /* 22、8080/tcp、53/udp */
int dr_admin_scan(FILE *f);        /* 以 root 執行：輸出管理員才看得到的掃描結果（pomelo-doctor --admin-scan） */
const char *dr_diag_tpl(const char *id);

/* ---------------------------------------------------------------- 登入日誌 */
typedef struct {
	time_t ts;
	char user[48], from[64], method[16];     /* from＝來源 IP 或 tty */
	int ok;                                   /* 1 成功、0 失敗 */
	int kind;                                 /* 0 ssh、1 console／其他、2 sudo */
	char detail[96];                          /* sudo：指令 */
} DrLogin;
typedef struct { DrLogin *v; int n, cap; } DrLogins;
/* 解析各種格式：Debian／Ubuntu auth.log（傳統 syslog 時間或 ISO 時間）、Fedora／Rocky 的 /var/log/secure、journalctl -o short-iso 輸出。
 * year＝傳統格式（沒有年份）用的年份，0＝今年；回傳新增筆數 */
int dr_parse_authlog(const char *text, int year, DrLogins *out);
void dr_logins_free(DrLogins *l);
typedef struct { int brute; char top_ip[64]; int top_fails; int night_ok; int fails_24h; int ok_24h; int sudo_24h; int newkeys; } DrLoginStat;
void dr_login_stats(const DrLogins *l, time_t now, DrLoginStat *st);   /* 暴力破解：同一個來源 10 分鐘內失敗 >= 10 次，或 24 小時內 >= 30 次 */

/* ---------------------------------------------------------------- 安全總覽 */
typedef struct { char proto[8]; char laddr[64]; int lport; char raddr[64]; int rport; char state[16]; int uid; int pid; char proc[32]; int scope; /* 0 只聽本機 1 區網 2 對所有網路開放 3 對外連線 */ int listen; unsigned long inode; } DrSock;
typedef struct { DrSock *v; int n, cap; } DrSocks;
int dr_net_parse(const char *tcp, const char *proto, int v6, DrSocks *out);      /* /proc/net/tcp 內容 */
int dr_net_collect(DrSocks *out, int *unresolved, int light);                                 /* 全部讀完並對應到行程（不需要 root 的範圍） */
void dr_socks_free(DrSocks *s);
int dr_addr_scope(const char *addr);                    /* 0 本機 1 私有 2 公開／萬用 */
typedef struct { char kind[16]; int active; int enabled; char summary[480]; int ports_open; } DrFirewall;
int dr_firewall_detect(DrFirewall *fw, int allow_cmd);   /* ufw／firewalld／nftables／iptables；allow_cmd＝0 時不執行指令，只看檔案（採樣用） */
#define DR_SEC_LIGHT 1       /* 採樣用：不走訪每個行程的 fd、不找 setuid、不執行外部指令（約 10 毫秒） */
#define DR_SEC_ADMIN 2       /* 也跑需要管理員權限的檢查（呼叫者要自己用 pkexec 執行 --security-admin 取得輸出；見 dr_sec_admin_*） */
typedef struct {
	DrFindings f;
	DrSocks socks;
	DrLogins logins;
	DrLoginStat ls;
	DrFirewall fw;
	int risk;
	int unresolved;          /* 看不到行程名稱的連線數（屬於別的使用者，要管理員權限） */
	int skipped_admin;       /* 因為沒有管理員權限而略過的檢查數 */
	int log_source;          /* 登入日誌來源：0 沒有、1 auth.log、2 secure、3 journalctl */
} DrSecResult;
void dr_security_scan(DrSecResult *r, int flags);
void dr_sec_free(DrSecResult *r);
int dr_risk_score(const DrFindings *f);                 /* 0～100，越高越危險：嚴重 40、高 20、中 8、低 2，加總（上限 100） */
const char *dr_risk_name(int risk);                     /* 低（<25）／中／高／嚴重（>=75）（已翻譯） */
void dr_sec_summary(const DrSecResult *r, DrSec *rec);   /* 摘要（寫進歷史用） */
void dr_sec_save(const DrSecResult *r);                  /* 把這次掃描的摘要記進歷史 */
int dr_sec_light_risk(void);     /* 採樣用：只算風險分數，-1＝算不出來 */
int dr_parse_sshd(const char *text, int *root_login, int *password_auth, int *empty_pw);   /* 1＝是、0＝否、-1＝沒寫（預設） */
int dr_parse_sudoers_nopasswd(const char *text, char (*out)[160], int max);
int dr_parse_shadow_empty(const char *text, char (*out)[48], int max);
int dr_parse_shadow_expired(const char *text, long today_days, char (*out)[48], int max);
int dr_parse_ufw(const char *status, DrFirewall *fw);
int dr_parse_firewalld(const char *list_all, DrFirewall *fw);
int dr_parse_nft(const char *ruleset, DrFirewall *fw);
int dr_parse_iptables(const char *save, DrFirewall *fw);
/* setuid 基準：第一次建立基準，之後比對新增的 */
int dr_setuid_scan(char (*out)[200], int max);
int dr_setuid_compare(const char *dir, char (*added)[200], int max, int create);
int dr_setuid_known(const char *path);
int dr_fw_argv(const char *op, const char *arg, char **argv, int max, int *admin, char *msg, size_t n);   /* 防火牆操作（需 pkexec）：ufw-enable／ufw-disable／ufw-allow／ufw-deny／fwd-… */

/* 完整體檢（八類，跑 libpomelo 的檢查；很慢，幾秒到兩分鐘）；progress 會寫入目前在第幾類；結果存進歷史。source：0 手動、1 排程 */
/* 已經跑好的報告（pm_check_run 的結果，各類 have[cat]＝1）整理成摘要與項目；save＝1 才記進歷史與 last-check.tsv。（PmReport 在 pomelo-check.h） */
int dr_check_finish(const void *reps, const int *have, int source, DrCheck *out, DrItem **items, int *nitems, int save);
int dr_check_all(int source, int flags, volatile int *progress, DrCheck *out, DrItem **items, int *nitems);


/* ---------------------------------------------------------------- 安全強化（hardening/harden.c） */
enum { HD_ON, HD_OFF, HD_NA, HD_WARN, HD_KEEP };   /* 已套用、未套用、不適用、未套用但有警告（要明確再確認）、同名檔案不是我們的（不覆蓋） */
typedef struct {
	char id[24];
	int level;               /* 1 基本、2 建議 */
	int status;              /* HD_* */
	int can_apply;           /* 1＝這台電腦真的能處理（HD_OFF／HD_WARN 才可能是 1） */
	int restorable;          /* 1＝有備份可以還原 */
	int preset;              /* 1＝套件預設就放好的（第一層） */
	char title[200], what[800], why[800], side[1000], note[1200];
} DrHard;
#define DR_HARD_MAX 16
int dr_hard_detect(DrHard *out, int max);        /* 唯讀，一般使用者就能跑；回傳項目數 */
const char *dr_hard_status_name(int status);
int dr_hard_valid_id(const char *id);
int dr_hard_ssh_sessions(char *srcs, size_t n);  /* 現在有幾條 SSH 連線連進來；srcs＝來源位址（逗號分隔） */
/* 套用／還原：要 root（或測試旗標）。輸出機器可讀的行：ITEM\t項目\tok|skip|fail\t說明、最後 DONE\t… 。ids＝NULL 依 level（1 基本、2 建議）選 */
int dr_hard_apply(int level, const char *const *ids, int nids, int confirm_risk, int uid, FILE *out);
int dr_hard_restore(const char *id, FILE *out);
int dr_hard_admin_main(int argc, char **argv, FILE *out);   /* pomelo-doctor --harden-admin（由 pomelo-doctor-harden-admin 經 pkexec 執行） */
int dr_hard_cli(int argc, char **argv);                      /* --hardening／--harden／--unharden；回傳 -1＝不是這些選項 */
/* 歷史紀錄裡的「安全強化」事件（history.log 的 H 行）：act＝apply／restore */
int dr_store_add_hard(const char *dir, const DrHardEv *e);
int dr_hard_run_admin(const char *op, const char *arg, int confirm_risk, char **out);   /* 同步執行管理員那一份（pkexec）；126／127＝沒取得權限 */
int dr_hard_record_output(const char *text, const char *act, const char *by);   /* 解析管理員那一份的輸出，記進使用者的歷史；回傳成功項數 */

/* ---------------------------------------------------------------- 採樣與通知 */
void dr_sample_collect(DrSample *s, const DrConf *c);
int dr_sample_run(const DrConf *c, int force, int login);   /* 採樣＋寫入＋修剪＋通知；回傳 0 成功 */
typedef struct { char key[48]; char title[160]; char body[320]; char page[16]; } DrAlert;
int dr_alerts_from_sample(const DrSample *s, const DrFindings *sec, const DrLoginStat *ls, DrAlert *out, int max);
int dr_alert_check(const char *dir, const char *key, time_t now, int hours);   /* 1＝24 小時內沒通知過，可以發 */
void dr_alert_mark(const char *dir, const char *key, time_t now);
int dr_alert_throttle(const char *dir, const char *key, time_t now, int hours);   /* 1＝可以發；同時記下時間 */
int dr_notify_send(const DrAlert *a);                       /* 透過 pomelo-notify 發通知；點通知會開啟 pomelo-doctor --page */

/* ---------------------------------------------------------------- 報告 */
int dr_report_write(const char *path, const DrHist *h, const DrSecResult *sr, const DrSnap *snap, int days, int anon);   /* 檔名結尾 .pdf 輸出 PDF，其他輸出 HTML（單檔、含趨勢圖） */
void dr_anonymize(const char *in, char *out, size_t n);   /* 去識別化：遮蔽主機名稱、使用者名稱、IP 末段 */
int dr_png_chart(const char *path, const DrHist *h, int metric, const char *mnt, int days);   /* 畫成 PNG（gui.c 的圖表函式） */

/* ---------------------------------------------------------------- 工具 */
void dr_pct_enc(const char *s, char *out, size_t n);
void dr_pct_dec(const char *s, char *out, size_t n);
unsigned dr_crc32(const char *s, size_t n);
time_t dr_day_start(time_t t);
int dr_score_from(const int n[5]);
void dr_hostname(char *out, size_t n);
/* 執行外部指令（不經 shell），最多等 timeout_ms 毫秒，回傳標準輸出（呼叫者 free）；失敗回傳 NULL。LC_ALL=C.UTF-8 */
char *dr_cmd(const char *const *argv, int timeout_ms);
int dr_disk_stat(const char *mp, double *total, double *avail, double *inode_pct);   /* statvfs（測試可用 POMELO_DOCTOR_FAKE_DISK 假裝快滿） */
int dr_have(const char *cmd);
void dr_state_get(const char *dir, const char *key, char *out, size_t n);
void dr_state_set(const char *dir, const char *key, const char *val);
const char *dr_level_name(int level);   /* 正常、提醒、注意、問題 */
#endif
