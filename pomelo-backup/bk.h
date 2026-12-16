/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bk.h — Pomelo 備份（pomelo-backup）的核心：計畫設定、驗證、保留策略、備份引擎、還原、驗證、偵測既有備份、排程
 *
 * 最重要的原則：備份工具絕不能讓使用者的資料變得更危險。
 *   - 不刪來源；還原不未經確認覆蓋（預設不覆蓋，覆蓋前先把現有檔案移到「還原前備份」）
 *   - 保留策略只刪「本工具建立、帶標記檔」的快照，且刪除前驗證路徑；刪除不跟隨符號連結
 *   - 目的地不得在來源之內；空間不足先停止；寫入失敗不動上一份完好備份（先寫 .partial，成功後原子改名）
 *
 * 核心不需要 libpomelo 與顯示器：命令列、systemd 服務、單元測試、圖形介面共用。 */
#ifndef BK_H
#define BK_H
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <stddef.h>
#include <stdarg.h>
#include <sys/types.h>

#ifdef BK_USE_PM_TR
const char *pm_tr(const char *s);
#define _(s) pm_tr(s)
#endif
#ifndef _
#define _(s) (s)
#endif
#ifndef N_
#define N_(s) (s)
#endif
#define BK_VERSION "0.42"
#define LEN_(a) (sizeof(a) / sizeof((a)[0]))

#define BK_PATH 1024
#define BK_MAXSRC 16
#define BK_MAXEXC 48
#define BK_EXCLEN 200

/* 結束碼 */
enum { BK_EXIT_OK = 0, BK_EXIT_WARN = 1, BK_EXIT_FAIL = 2, BK_EXIT_UNAVAIL = 3, BK_EXIT_BUSY = 4 };
enum { BK_KIND_LOCAL, BK_KIND_USB, BK_KIND_NET, BK_KIND_SSH };           /* 目的地種類 */
enum { BK_MODE_SNAP, BK_MODE_ARCHIVE };                                    /* 硬連結快照／封存 */
enum { BK_FREQ_MANUAL, BK_FREQ_HOURLY, BK_FREQ_DAILY, BK_FREQ_WEEKLY, BK_FREQ_MONTHLY, BK_FREQ_MOUNT, BK_FREQ_N };
enum { BK_NOTE_FAIL, BK_NOTE_ALWAYS, BK_NOTE_NEVER };

typedef struct {
	int version;
	char id[40];                      /* 計畫代號：[a-z0-9][a-z0-9-]{0,31}（單元名稱用） */
	char name[96];
	int paused;
	char src[BK_MAXSRC][BK_PATH]; int nsrc;
	char excl[BK_MAXEXC][BK_EXCLEN]; int nexcl;
	long maxsize_mb;                  /* 0＝不限；超過的檔案略過 */
	char tpl[160];                    /* 精靈選的範本代號（給編輯時還原勾選），逗號分隔 */
	int kind;
	char dest[BK_PATH];               /* 目的地資料夾（本機路徑、已掛載的網路路徑；SSH 時是 user@host:path） */
	char dest_mount[BK_PATH];         /* 外接碟／網路位置的掛載點（必須目前真的掛著才備份） */
	char dest_uuid[64];
	char dest_label[96];
	int mode, compress, encrypt;      /* compress：0 zstd、1 gzip */
	int freq, hour, minute, weekday, monthday;   /* weekday 1＝週一…7＝週日 */
	int keep_h, keep_d, keep_w, keep_m;
	int autoprune;                    /* 空間不足時自動刪最舊的 */
	int onlyac, lowprio, bwlimit_kb, verify, notify;
	long created;
} BkPlan;

/* ---- util.c ---- */
typedef struct { char *p; size_t n, cap; } Sb;
void sb_init(Sb *s);
void sb_free(Sb *s);
void sb_add(Sb *s, const char *t);
void sb_addn(Sb *s, const char *t, size_t n);
void sb_printf(Sb *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_json_str(Sb *s, const char *t);
void bk_cpy(char *dst, size_t n, const char *src);
time_t bk_now(void);                                  /* 測試可用 POMELO_BACKUP_NOW 覆寫 */
const char *bk_home(void);
const char *bk_root(void);                            /* 測試用假根目錄（POMELO_BACKUP_ROOT）；沒設就是 "" */
char *bk_path(char *out, size_t n, const char *abs);  /* 加上假根目錄前綴 */
char *bk_cfgdir(char *out, size_t n);                 /* ~/.config/pomelo/backup */
char *bk_statedir(char *out, size_t n);               /* ~/.local/state/pomelo/backup（紀錄） */
char *bk_cachedir(char *out, size_t n);               /* ~/.cache/pomelo/backup（進度、鎖、通知節流） */
int bk_mkdir_p(const char *path, int mode);
int bk_write_atomic(const char *path, const void *data, size_t n, int mode);
char *bk_read_file(const char *path, size_t max, size_t *len);   /* free()；失敗 NULL */
int bk_is_dir(const char *p);
void bk_fmt_bytes(unsigned long long v, char *out, size_t n);
void bk_fmt_ago(time_t t, time_t now, char *out, size_t n);
void bk_fmt_date(time_t t, char *out, size_t n);          /* 2026-11-18 02:00 */
int bk_valid_id(const char *s);
int bk_valid_path(const char *s, char *err, size_t en);   /* 絕對路徑、無 NUL／換行／.. 元件 */
int bk_valid_exclude(const char *s);
int bk_valid_ssh_dest(const char *s);                     /* user@host:/path，主機不得以 - 開頭 */
int bk_valid_name(const char *s);
char *bk_realpath_loose(const char *p, char *out, size_t n);   /* 路徑不存在時，用存在的最長前綴的 realpath 接上剩餘 */
int bk_path_within(const char *child, const char *parent);     /* child 是否在 parent 之內（含相等；都先 realpath_loose） */
void bk_sha256_file(const char *path, char out[65]);           /* 失敗時 out[0]=0 */
int bk_sha256_bytes(const void *d, size_t n, char out[65]);
int bk_match_glob(const char *pat, const char *path);          /* 排除模式比對（見 exclude.c） */
int bk_excluded(const BkPlan *p, const char *relpath, int isdir);
void bk_default_excludes(char out[][BK_EXCLEN], int max, int *n);
char *bk_esc_arg(const char *s);                               /* 單引號跳脫（只用在顯示的指令字串，不用在執行） */

char *bk_capture(const char *const *argv, int timeout_s, int *rc);   /* 執行並取回 stdout（argv 陣列，不經 shell；LC_ALL=C；逾時就砍）；free() */
int bk_run_quiet(const char *const *argv);                          /* 執行、丟掉輸出，回傳結束碼 */

/* ---- plan.c ---- */
void bk_plan_defaults(BkPlan *p);
int bk_plan_validate(const BkPlan *p, char *err, size_t en);   /* 0＝可用 */
int bk_plan_load(const char *id, BkPlan *p, char *err, size_t en);
int bk_plan_save(const BkPlan *p, char *err, size_t en);
int bk_plan_delete_config(const char *id);                      /* 只刪設定，不碰備份資料 */
int bk_plan_list(char ids[][40], int max);                      /* 回傳個數（依代號排序） */
void bk_plan_next_id(const char *name, char *id, size_t n);     /* 由名稱產生不重複的代號 */
const char *bk_freq_name(int f);
const char *bk_freq_id(int f);
const char *bk_dest_kind_id(int k);

/* ---- sched.c ---- */
time_t bk_next_run(const BkPlan *p, time_t now);                 /* 下一次排程時間；手動／外接碟插上＝0 */
time_t bk_prev_slot(const BkPlan *p, time_t now);                /* 最近一個「應該已經跑過」的排程時間 */
int bk_is_due(const BkPlan *p, time_t last_success, time_t now); /* 補跑用：上次成功早於最近一個排程時間 */
char *bk_oncalendar(const BkPlan *p, char *out, size_t n);       /* systemd OnCalendar 運算式；手動＝空字串 */
char *bk_unit_service(char *out, size_t n, const char *bindir);  /* pomelo-backup@.service 的內容 */
char *bk_unit_timer(char *out, size_t n);                        /* pomelo-backup@.timer 的內容 */
char *bk_unit_dropin(const BkPlan *p, char *out, size_t n);      /* pomelo-backup@<id>.timer.d/10-schedule.conf */
char *bk_cron_line(const BkPlan *p, const char *bindir, char *out, size_t n);
int bk_sched_install(const BkPlan *p, const char *unitdir, const char *bindir, int use_systemctl, char *err, size_t en);
int bk_sched_remove(const char *id, const char *unitdir, int use_systemctl);
int bk_sched_state(const char *id, char *state, size_t n, time_t *last_trigger, time_t *next);   /* systemctl --user show；沒有 systemd 回傳 -1 */
int bk_have_systemd_user(void);

/* ---- retain.c ---- */
typedef struct { int keep_h, keep_d, keep_w, keep_m; } BkKeep;
/* ts[0..n)：快照時間（本地時間的秒數）；keep[i]＝1 保留。最新一份永遠保留。純函式，測試用 */
void bk_retain(const time_t *ts, int n, time_t now, const BkKeep *k, int *keep);
long bk_civil_day(time_t t);                                     /* 本地曆日編號（與時區／夏令時間無關的整數） */
int bk_snap_name_parse(const char *name, time_t *t);             /* YYYY-MM-DD_HHMMSS[.partial]；0＝符合 */
void bk_snap_name(time_t t, char *out, size_t n);
/* 安全刪除：根目錄必須有 .pomelo-plan、名稱符合日期格式、（完成的）有 .pomelo-backup；不跟隨符號連結 */
int bk_rmtree_safe(const char *planroot, const char *name, char *err, size_t en);
int bk_rmtree_nofollow(const char *path, int depth);

/* ---- engine.c ---- */
typedef struct {
	char name[40];                    /* 2026-11-18_020000 */
	time_t t;
	int ok;                           /* 有 .pomelo-backup */
	int status;                       /* 0 ok、1 warn */
	long files; unsigned long long bytes, xfer;
	int skipped;
	time_t start, end;
	int archive;                      /* 1＝封存檔 */
	char file[80];                    /* 封存檔檔名 */
	int nsrc; char label[BK_MAXSRC][64]; char orig[BK_MAXSRC][BK_PATH];
} BkSnap;
typedef struct {
	int status;                       /* 退出碼意義：BK_EXIT_* */
	char msg[512];
	long files; unsigned long long bytes, xfer;
	int skipped, rsync_rc;
	time_t start, end;
	char snap[48];
	char warn[8][320]; int nwarn;
} BkResult;
extern const char *bk_passphrase;                 /* 封存加密的密碼（還原、驗證用）；只存在記憶體，不寫入任何檔案 */
typedef struct {
	int dry;                          /* 只預估與檢查 */
	int force_unavailable_ok;
	int quiet;
	const char *passphrase;           /* 封存加密用；不寫入任何檔案 */
	volatile int *cancel;
} BkRunOpt;
int bk_plan_root(const BkPlan *p, char *out, size_t n);          /* <dest>/pomelo-backup/<id> */
int bk_snap_list(const BkPlan *p, BkSnap **out);                 /* 依時間由新到舊；完成的才有 ok；free(*out) */
int bk_snap_read_marker(const char *snapdir, BkSnap *s);
int bk_run(const BkPlan *p, const BkRunOpt *o, BkResult *r);     /* 完整的一次備份 */
int bk_prune(const BkPlan *p, int dry, char *report, size_t rn); /* 依保留策略；回傳刪除（或將刪除）個數 */
int bk_delete_snapshot(const BkPlan *p, const char *name, char *err, size_t en);
int bk_lock(const char *id);                                     /* flock；回傳 fd 或 -1（被占用） */
void bk_unlock(int fd);
int bk_progress_read(const char *id, char *state, size_t sn, long *files, long *total, unsigned long long *bytes, double *speed, long *eta, char *cur, size_t cn, long *pid);
int bk_rsync_exit_map(int rc, int nperm, int nother);            /* rsync 退出碼 → BK_EXIT_* */
void bk_log_append(const char *id, const BkResult *r, const char *kind);
int bk_log_read(const char *id, BkResult *out, char kinds[][12], time_t *ts, int max);   /* 由新到舊 */
int bk_dest_available(const BkPlan *p, char *why, size_t wn);    /* 外接碟／網路掛載點目前有沒有掛上 */
typedef struct {
	int writable, hardlink, perms;
	char fstype[32], dev[64], mnt[BK_PATH], label[96], uuid[64];
	int removable, same_dev_as_src;
	unsigned long long avail, total;
	char note[200];
} BkDest;
int bk_dest_probe(const char *path, const BkPlan *p, BkDest *d);  /* path 可以尚未存在（用上層） */
int bk_check_overlap(const BkPlan *p, char *err, size_t en);     /* 來源與目的地互相包含 → -1 */
unsigned long long bk_dir_estimate(const char *path, const BkPlan *p, volatile int *cancel, long limit_ms, int *complete);   /* 節制的大小估計 */
int bk_on_ac(void);                                              /* 1＝插電或無電池 */

/* ---- verify / restore（restore.c） ---- */
typedef struct { int checked, mismatch, missing, skipped; char first[8][BK_PATH]; int nfirst; char msg[256]; } BkVerify;
int bk_verify(const BkPlan *p, const char *snap, int full, BkVerify *v);
enum { BK_CF_SKIP, BK_CF_OVERWRITE, BK_CF_BOTH };                 /* 衝突：保留現有（預設）／備份覆蓋（現有先移走）／兩者都留 */
typedef struct {
	int policy;
	int dry;
	volatile int *cancel;
	char prebackup[BK_PATH];          /* 「還原前備份」資料夾（空＝~/還原前備份/<時間>） */
	/* 結果 */
	long files, dirs, conflicts, copied, skipped, failed;
	unsigned long long bytes;
	char first_err[256];
} BkRestore;
/* items：快照內的相對路徑（"標籤/子路徑"），to：目的資料夾；NULL＝還原到原位置 */
int bk_restore(const BkPlan *p, const char *snap, const char *const *items, int nitems, const char *to, BkRestore *r);
typedef struct { char name[256]; int isdir, islink; unsigned long long size; time_t mtime; } BkEntry;
int bk_snap_readdir(const BkPlan *p, const char *snap, const char *rel, BkEntry **out, int *n);   /* 一層；依名稱排序 */
int bk_snap_find(const BkPlan *p, const char *abs_path, char vers[][48], BkEntry *ents, int max); /* 檔案各版本（誤刪救援） */
int bk_snap_abs_to_rel(const BkSnap *s, const char *abs, char *rel, size_t n);

/* ---- detect.c ---- */
enum { BK_DET_TOOL, BK_DET_SNAP, BK_DET_SYNC, BK_DET_TIMER, BK_DET_CRON, BK_DET_EXTDRIVE, BK_DET_POMELO };
typedef struct {
	char id[24], name[64], where[BK_PATH];
	int kind;
	time_t last;                     /* 0＝未知 */
	int ok;                          /* 1 成功、0 失敗、-1 未知 */
	unsigned long long bytes;        /* 0＝未知 */
	int same_disk;                   /* 1＝與系統同一顆硬碟（-1 未知） */
	int counts;                      /* 1＝算備份（同步資料夾不算） */
	char note[160];
} BkDet;
int bk_detect(BkDet *out, int max);
int bk_detect_with_plans(BkDet *out, int max);                    /* 加上本工具的計畫 */
int bk_setting_get(const char *key, int def);                      /* ~/.config/pomelo/backup/settings.conf */
int bk_setting_set(const char *key, int v);
typedef struct { int level; char title[200], detail[900], advice[600]; time_t last; int days; char where[BK_PATH]; int ok; } BkJudge;
enum { BK_LV_OK, BK_LV_WARN, BK_LV_BAD, BK_LV_UNKNOWN };
void bk_judge(const BkDet *d, int nd, time_t now, int warn_days, time_t ack_until, BkJudge *j);
int bk_ack_read(time_t *until);
int bk_ack_set(int days);

/* ---- notify.c ---- */
int bk_notify(const char *key, const char *title, const char *body, const char *page);   /* 24 小時節流；回傳 1＝已送出 */
int bk_notify_throttle(const char *key, time_t now, int hours);

/* ---- status.c ---- */
typedef struct {
	BkPlan plan;
	int loaded;
	time_t last_ok, last_try, next;
	int last_status; char last_msg[200];
	int nsnap; unsigned long long bytes;
	int avail_known; unsigned long long avail;
	int running, dest_ok;
	int ok30, fail30;
	char sched[48];
} BkPlanStatus;
int bk_status_all(BkPlanStatus *out, int max, int light);
int bk_notify_check(void);                                          /* 太久沒備份／目的地太久沒接上：通知（24 小時節流） */
void bk_engine_signal(int sig);
void bk_status_json(Sb *s, const BkPlanStatus *ps, int n, const BkDet *det, int nd, const BkJudge *j);
#endif
