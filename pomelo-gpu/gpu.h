/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gpu.h — pomelo-gpu（顯卡監視）共用資料結構與介面
 *
 * 核心（不需要顯示器與 libpomelo，命令列、單元測試、輔助程式都直接編）：
 *   util.c    小工具：字串、檔案、JSON、容器 ID 解析、敏感參數遮蔽、pci.ids
 *   nvml.c    NVIDIA：執行時 dlopen libnvidia-ml.so.1（NVML）
 *   smi.c     NVIDIA：沒有 NVML 時退回 nvidia-smi（長駐子行程，CSV）
 *   sysfs.c   所有顯示卡（PCI 列舉）、AMD／Intel／虛擬顯示卡（sysfs）
 *   procs.c   使用顯卡的處理程序（NVML、fdinfo）、容器與服務對應
 *   models.c  AI 模型：載入中的（Ollama、llama-server…）與已安裝的
 *   alerts.c  警示規則表（資料驅動）
 *   guide.c   沒有驅動時的說明（各發行版官方安裝方式，只列文字）
 *   collect.c 取樣協調與歷史
 * 全部唯讀：不調整風扇、功耗上限、時脈，也不載入或刪除模型（Ollama 的「卸載」需使用者在設定開啟並確認）。 */
#ifndef POMELO_GPU_H
#define POMELO_GPU_H
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <time.h>
#include <math.h>
#include <unistd.h>
#include <limits.h>
#include <pthread.h>

#ifndef LEN_
#define LEN_(a) (sizeof(a) / sizeof((a)[0]))
#endif
#ifndef _
#define _(s) gp_tr(s)
#endif
#define N_(s) (s)
const char *gp_tr(const char *s);                  /* 命令列沒有 libpomelo 時原樣回傳；GUI 啟動時掛上 pm_tr */
extern const char *(*gp_tr_hook)(const char *);

#define GP_MAXGPU 16
#define GP_MAXPROC 256
#define GP_MAXLOAD 48
#define GP_MAXINST 256
#define GP_UNK (-1)

enum { GK_DISCRETE, GK_INTEGRATED, GK_VIRTUAL };
enum { GS_OK, GS_NODRV, GS_COMM, GS_LOST };         /* 有驅動且正常／偵測到但沒驅動／無法與驅動通訊／顯卡掉了 */
enum { GV_NVIDIA, GV_AMD, GV_INTEL, GV_VM, GV_OTHER };

typedef struct {
	int idx;                                   /* 在清單裡的順序 */
	int vendor, kind, status;
	unsigned vid, did;
	char name[112], driver[32], drvver[48], cuda[16], pci[24], uuid[80], vbios[48], ccap[8], card[16], outputs[200], bus[8];
	char note[220];                            /* 只有名稱與時脈、沒有權限…等說明（要翻譯的文字由顯示端處理，這裡放原因代碼） */
	int nvml_idx;                              /* NVML 的裝置索引，-1 = 不是 NVML 管的 */
	/* 即時數值，-1 = 沒有／不支援 */
	double util, mutil, temp, fan, fan_rpm, power, plimit, gclk, mclk, gclk_max, mclk_max, smclk, tx, rx;
	long long vused, vtotal, vfree, gtt_used, gtt_total;
	int pstate, gen, width, gen_max, width_max, enc, dec, ecc, ecc_err, mig, nmig;
	unsigned long long throttle;
	char mig_name[8][72];
	long long mig_total[8], mig_used[8];
} Gpu;

typedef struct {
	int gpu;                                   /* 在哪張卡（Gpu.idx） */
	int pid, type;                             /* type：1 運算、2 圖形、3 兩者 */
	long long vram;                            /* -1 = 不知道 */
	char name[64], user[40], cmd[300], container[96], ckind[12], cid[16], service[72];
	int mine;                                  /* 是目前使用者的處理程序 */
	int engine_pct;                            /* fdinfo 推得的引擎使用率，-1 = 沒有 */
} GProc;

typedef struct {
	Gpu g[GP_MAXGPU];
	int n;
	GProc p[GP_MAXPROC];
	int np;
	int procs_limited;                         /* 沒有權限，看不到全部處理程序 */
	char drvver[48], cudaver[16];
	char backend[16];                          /* "NVML"、"nvidia-smi"、"sysfs"、"" */
	char source[260];                          /* 資料來源說明：「NVML」或「nvidia-smi 535.xx（/usr/bin/nvidia-smi）」 */
	char smi_path[200];                        /* 找到的 nvidia-smi 完整路徑（沒有 = 空字串） */
	int smi_fail;                              /* 有 nvidia-smi 但執行失敗（err 是它的訊息） */
	int probing;                               /* 第一輪：還沒問 nvidia-smi（它可能要 1 秒多），先給 sysfs 的資料 */
	char err[200];                             /* 後端失敗原因 */
	int have_nvidia_card, nouveau;             /* 有 NVIDIA 顯示卡；nouveau 載入中 */
	time_t ts;
	unsigned seq;
} Snap;

/* ---- 設定 ---- */
typedef struct {
	int backend;                               /* 0 自動（先 NVML 再 nvidia-smi）、1 只用 NVML、2 只用 nvidia-smi */
	int interval_ms, temp_warn, temp_crit, mem_warn, mem_crit, notify, scan_ports, ollama_manage;
	char model_dirs[512], off[256];            /* off：關閉的警示代碼，逗號分隔 */
} GpCfg;
void gp_cfg_load(GpCfg *c);

/* ---- util.c ---- */
size_t gp_cpy(char *d, size_t n, const char *s);
char *gp_slurp(const char *path, size_t max, size_t *len);          /* 呼叫者 free */
int gp_readstr(const char *path, char *out, size_t n);              /* 讀一行並去掉換行；失敗回傳 0 */
long long gp_readll(const char *path, long long def);
const char *gp_root(const char *what);                              /* "sys"／"proc"：測試用環境變數可換根目錄 */
void gp_path(char *out, size_t n, const char *root, const char *rel);
void gp_human(char *out, size_t n, double bytes);                   /* 1024 進位：「3.2 GiB」 */
char *gp_run(const char *const *argv, int timeout_ms, int *status); /* 執行並收標準輸出；呼叫者 free */
int gp_have(const char *cmd);
void gp_mask_cmd(const char *const *argv, int n, char *out, size_t on);   /* 遮蔽敏感參數後串成一行 */
int gp_container_parse(const char *cgroup, char *kind, size_t kn, char *id, size_t in, char *unit, size_t un);   /* 1 = 在容器內 */
void gp_pci_name(unsigned vid, unsigned did, char *out, size_t n);
void gp_pci_vendor(unsigned vid, char *out, size_t n);
/* 迷你 JSON：解析成樹 */
enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
typedef struct JVal { int t; double num; char *s; struct JVal *kids; int n; char *key; } JVal;
JVal *gp_json(const char *text);
void gp_json_free(JVal *v);
JVal *gp_jget(const JVal *o, const char *key);
JVal *gp_jat(const JVal *a, int i);
const char *gp_jstr(const JVal *o, const char *key, const char *def);
double gp_jnum(const JVal *o, const char *key, double def);
void gp_jesc(FILE *f, const char *s);
time_t gp_parse_iso(const char *s);                                 /* 2025-01-01T12:00:00.123+08:00 */

/* ---- nvml.c／smi.c ---- */
typedef struct NvmlCtx NvmlCtx;
NvmlCtx *gp_nvml_open(char *err, size_t en);                        /* NULL = 沒有函式庫或初始化失敗（err 說明） */
void gp_nvml_close(NvmlCtx *c);
int gp_nvml_sample(NvmlCtx *c, Snap *s);                            /* 取樣（加入 s->g[]）；回傳加入的張數 */
int gp_nvml_procs(NvmlCtx *c, Snap *s);                             /* 補 s->p[] */
int gp_nvml_unavailable_code(void);
typedef struct SmiCtx SmiCtx;
SmiCtx *gp_smi_open(int interval_ms, char *err, size_t en);         /* 啟動長駐的 nvidia-smi -lms；NULL = 沒有或無法通訊 */
void gp_smi_close(SmiCtx *c);
int gp_smi_fd(SmiCtx *c);
int gp_smi_sample(SmiCtx *c, Snap *s, int wait_ms);                 /* 讀進最新一輪資料 */
int gp_smi_procs(Snap *s);                                          /* 一次性 --query-compute-apps（-q -x 失敗時的備案） */
int gp_smi_parse_line(Gpu *g, const char *fields, const char *line);   /* fields：逗號分隔的欄位名稱（查詢時用的順序）；回傳 index */
const char *gp_smi_find(void);                                      /* nvidia-smi 完整路徑（PATH 與常見位置；POMELO_GPU_SMI 可蓋過）；沒有回傳 NULL */
int gp_smi_procs_xml(Snap *s);                                      /* nvidia-smi -q -x：含圖形程序；順便取 CUDA 版本 */
void gp_smi_header(char *ver, size_t vn, char *cuda, size_t cn);     /* 純文字表頭的驅動與 CUDA 版本 */
int gp_smi_oneshot(Snap *s, char *err, size_t en);                  /* CLI 用：不長駐 */
const char *gp_smi_err_text(const char *out);

/* ---- sysfs.c ---- */
int gp_sysfs_scan(Snap *s, int ndrv_known);                         /* 列舉所有 PCI 顯示卡；NVIDIA 已由 NVML／smi 填好的以 PCI 位址配對；其餘讀 sysfs */
int gp_sysfs_amd(Gpu *g, const char *dev);
int gp_sysfs_intel(Gpu *g, const char *dev);
const char *gp_vendor_name(int v);
void gp_throttle_text(unsigned long long m, char *out, size_t n);
int gp_throttle_is(unsigned long long m, int kind);                 /* 0 過熱 1 功耗 */

/* ---- procs.c ---- */
void gp_proc_enrich(GProc *p);                                      /* 名稱、使用者、指令行（遮蔽）、容器、服務 */
int gp_procs_fdinfo(Snap *s, int dt_ms);                            /* AMD／Intel：由 /proc/<pid>/fdinfo 彙總 */
void gp_container_names(void);                                      /* 重新讀 docker／podman 的容器名稱（背景執行緒呼叫） */
const char *gp_container_name(const char *id);
int gp_kill(int pid, int sig, char *err, size_t en);

/* ---- models.c ---- */
typedef struct {
	char name[128], source[28], detail[200], path[300], expires[40], unit[48];
	int conf;                                  /* 0 服務回報、1 處理程序指令行、2 推斷 */
	int gpu;                                   /* -1 = 未知 */
	int pid, ctx, port;
	long long vram, size;                      /* -1 = 不知道 */
	time_t expires_at;                         /* 0 = 沒有；LLONG 級遠的 = 常駐 */
	int unloadable;                            /* Ollama：可以卸載 */
} GLoaded;
typedef struct {
	char name[128], source[24], format[16], quant[16], params[16], path[300], family[40];
	long long size;
	time_t mtime;
	int fit;                                   /* 0 放得下 1 可分到多卡 2 放不下 3 不知道 */
	int loaded;
} GInst;
typedef struct {
	GLoaded l[GP_MAXLOAD]; int nl;
	GInst i[GP_MAXINST]; int ni;
	char ollama_state[80];                     /* "運作中"／"未啟動"／"" */
	int ollama_up, ollama_ok_http;
	char svc[160];
	time_t ts;
	int busy;
} ModelSet;
void gp_models_detect(const Snap *s, const GpCfg *c, ModelSet *m);  /* 會連本機服務（逾時 1 秒）；請在背景執行緒呼叫 */
void gp_models_installed(const Snap *s, const GpCfg *c, ModelSet *m);
int gp_http(const char *host, int port, const char *method, const char *path, const char *body, char **out, int timeout_ms);   /* host 以 / 開頭 = UNIX socket；回傳 HTTP 狀態碼，失敗 -1 */
int gp_ollama_unload(const char *name, char *err, size_t en);
int gp_ollama_show(const char *name, char *params, size_t pn, char *quant, size_t qn, char *family, size_t fn);
void gp_parse_gguf_name(const char *file, char *quant, size_t qn, char *params, size_t pn);
int gp_fit(long long size, const Snap *s);                           /* 0 放得下 1 可分到多卡 2 放不下 3 不知道 */
int gp_cmd_model_info(const char *cmdline, char *model, size_t mn, int *port, int *ngl, int *ctx);  /* 解析 llama-server 的指令行 */
const char *gp_framework(const char *name, const char *cmd, int *conf);

/* ---- alerts.c ---- */
enum { SEV_OK, SEV_WARN, SEV_BAD };
typedef struct { const char *id; int sev; int gpu; char title[160], detail[240]; const char *why, *fix; } GAlert;
typedef struct { GAlert a[64]; int n; int sev; } AlertSet;
void gp_alerts(const Snap *s, const GpCfg *c, AlertSet *out);
int gp_alert_rules(void);
const char *gp_rule_id(int i);
const char *gp_rule_why(const char *id);
const char *gp_rule_fix(const char *id);
const char *gp_rule_name(const char *id);
void gp_headline(const Snap *s, const AlertSet *a, char *out, size_t n);

/* ---- guide.c ---- */
typedef struct { char distro[24]; int secureboot; char text[4096]; char cmds[1024]; char verify[512]; int case_; char src[160]; } Guide;
void gp_guide(const Snap *s, Guide *g);
void gp_guide_distro(const Snap *s, Guide *g, const char *force);   /* force：ubuntu／debian／fedora／rocky，NULL = 目前這台 */
int gp_secure_boot(void);

/* ---- collect.c ---- */
typedef struct Collector Collector;
enum { M_UTIL, M_MUTIL, M_VRAM, M_TEMP, M_POWER, M_CLOCK, M_FAN, M_N };
#define GP_HI 60
#define GP_LO 120                                   /* 5 秒一點 × 120 = 10 分鐘 */
typedef struct { double hi[GP_MAXGPU][M_N][GP_HI]; int nhi; double lo[GP_MAXGPU][M_N][GP_LO]; int nlo; double acc[GP_MAXGPU][M_N]; int nacc; time_t t0; } GHist;
Collector *gp_collector_new(void);
void gp_collector_free(Collector *c);
void gp_collect_once(Collector *c, Snap *out);
void gp_collect_fast(Collector *c, int fast);                       /* 1 = 沒有 NVIDIA 顯示卡就不問 nvidia-smi（主機醫生用；它沒有卡時自己就要 1 秒多） */
int gp_has_nvidia_pci(void);                      /* 同步取一次（CLI） */
void gp_collect_start(Collector *c, int interval_ms);               /* 背景執行緒 */
void gp_collect_visible(Collector *c, int vis);                     /* 不可見就停止取樣 */
void gp_collect_interval(Collector *c, int ms);
int gp_collect_get(Collector *c, Snap *s, GHist *h, unsigned *seq); /* 複製目前資料；回傳 1 = 有新資料 */
void gp_collect_pause(Collector *c, int pause);
void gp_collect_reload(Collector *c);                               /* 設定改變：重新讀設定（後端、門檻） */
void gp_collect_stop(Collector *c);
void gp_hist_push(GHist *h, const Snap *s);
double gp_metric(const Gpu *g, int m);
const char *gp_metric_name(int m);
int gp_hist_csv(const GHist *h, const Snap *s, const char *path);
const char *gp_pstate_name(int p);

/* ---- cli.c ---- */
int gp_cli(int argc, char **argv);                                  /* >= 0：已處理，回傳結束碼；-1：開視窗 */
void gp_summary(FILE *f, const Snap *s, const AlertSet *a, const ModelSet *m);
void gp_json_out(FILE *f, const Snap *s, const AlertSet *a, const ModelSet *m);
int gp_exit_code(const Snap *s, const AlertSet *a);
const char *gp_note_text(const char *code);
extern char gp_opt_page[16];
extern int gp_opt_gpu;
#endif
