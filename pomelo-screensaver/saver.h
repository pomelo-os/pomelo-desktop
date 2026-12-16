/* SPDX-License-Identifier: GPL-3.0-or-later */
/* saver.h — pomelo-screensaver 的共用宣告 */
#ifndef SAVER_H
#define SAVER_H
#include <stddef.h>
#include <time.h>
#include <cairo.h>
#include "saver-idle.h"
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#include <pomelo-settings.h>   /* _() ＝ pm_tr()、N_()：要在這裡引入，否則 saver.h 先把 _ 定義成原樣，整個程式的字串都不會翻譯 */

/* ---------------- 設定 ---------------- */
enum { SV_PW_NO, SV_PW_YES, SV_PW_FOLLOW };       /* 喚醒時要求密碼 */
enum { SV_BAT_NORMAL, SV_BAT_SKIP, SV_BAT_BLACK }; /* 電池供電時 */
typedef struct {
	int enable, after;
	char kind[24];                 /* clock／photos／pet／flow／stars／bubbles／text／black／random */
	char random_set[160];          /* 參與隨機的種類，逗號分隔 */
	int require_pw, battery, skip_playing, jitter, fps_save;
	int clock_24h, clock_seconds, clock_color, clock_lunar;
	char photos_dirs[1024];        /* 冒號分隔；空 = 「圖片」資料夾 */
	int photos_interval, photos_random, photos_names;
	char text[200];
	int text_float;
	int lock_after, off_after, susp_ac, susp_bat;   /* 電源頁的設定（顯示提示與計算用） */
	int still;                     /* 縮圖用：不漂移，置中（不是設定值） */
} SvConf;
typedef const char *(*SvGet)(const char *key, const char *def);
void sv_conf_load(SvConf *c, SvGet get);
int sv_conf_valid(const SvConf *c);       /* 全部欄位都在合法範圍 */
void sv_conf_idle(const SvConf *c, int on_battery, SvIdle *t);

/* ---------------- 種類 ---------------- */
typedef struct SvKind {
	const char *id, *name, *desc;
	int fps;                                       /* 預設影格率；省電模式降到 10 */
	void *(*create)(const SvConf *c, int w, int h, unsigned seed);
	/* 畫一整張。回傳：下一次想重畫的毫秒數；0 = 照 fps；-1 = 畫面不會再變（不必重畫） */
	int (*draw)(void *st, cairo_t *cr, int w, int h, double t);
	void (*destroy)(void *st);
} SvKind;
extern const SvKind *const sv_kinds[];   /* 以 NULL 結尾，不含「隨機」 */
const SvKind *sv_kind_find(const char *id);
int sv_kind_index(const char *id);       /* 不存在 -1 */
/* 從 set（逗號分隔；空或沒有合法項目＝全部）挑一種，rnd 是 0..999999 的亂數；不會挑 black（隨機的目的是有畫面） */
const char *sv_pick_random(const char *set, unsigned rnd);

/* ---------------- 共用小工具 ---------------- */
typedef struct { unsigned s; } SvRng;
static inline unsigned sv_rand(SvRng *r) { unsigned x = r->s ? r->s : 2463534242u; x ^= x << 13; x ^= x >> 17; x ^= x << 5; return r->s = x; }
static inline double sv_randf(SvRng *r) { return (sv_rand(r) & 0xffffff) / 16777216.0; }
/* 防燒屏：方塊 (bw×bh) 在 w×h 的螢幕裡慢慢漂移（兩個軸各一個質數週期的三角波），回傳左上角 */
void sv_drift(double t, int w, int h, int bw, int bh, unsigned seed, double *x, double *y);
/* 幻燈片排程：每張 interval 秒，前 fade 秒與上一張交叉淡入。t = 開始後的秒數；
 * slot = 第幾張（0 起），alpha = 這張的不透明度 0..1（alpha<1 時上一張 slot-1 還在底下），prog = 這張自己的進度 0..1 */
void sv_slide_phase(double t, double interval, double fade, int *slot, double *alpha, double *prog);
/* 第 slot 張要顯示 order 裡的哪一張：隨機時每輪洗牌，輪與輪之間不會連續兩張一樣 */
void sv_slide_order(int n, int slot, int random, unsigned seed, int *index);
/* 顏色：#rrggbb 編號的調色盤 */
unsigned sv_clock_rgb(int idx);
int sv_clock_ncolors(void);

/* ---------------- 照片載入 ---------------- */
typedef struct { char **path; int n; } SvPhotoList;
void sv_photos_scan(SvPhotoList *l, const char *dirs, int *fallback);   /* 掃資料夾；沒有任何圖時 *fallback = 1 並改列 /usr/share/backgrounds */
void sv_photos_free(SvPhotoList *l);
/* 載入並縮成「蓋滿 w×h」的大小；壞檔回傳 NULL。*iw、*ih = 原圖尺寸 */
cairo_surface_t *sv_image_load(const char *path, int w, int h);

/* ---------------- 繪圖輔助（要 libpomelo） ---------------- */
unsigned sv_hash(const char *s);
void sv_text_center(cairo_t *cr, const char *s, double cx, double cy, double size, int bold);

/* ---------------- 工作階段資訊 ---------------- */
int sv_on_battery(void);           /* 1 = 用電池放電中；環境變數 SV_POWER_SUPPLY_DIR 可指到假的 sysfs 做測試 */
int sv_media_playing(void);        /* MPRIS 或 pulse 有東西正在播 */
#endif
