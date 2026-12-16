/* SPDX-License-Identifier: GPL-3.0-or-later */
/* app.h — pomelo-calendar 的程式層：行事曆清單、寫入（鎖＋重讀＋存檔）、命令列、背景提醒、CalDAV、介面 */
#ifndef APP_H
#define APP_H

#include <cairo/cairo.h>
#include "cal.h"

extern CalCal *g_cals;
extern int g_ncal;

/* 載入全部行事曆（沒有的話建立預設的「個人」），套用「隱藏」設定 */
void app_load(void);
/* 磁碟上有行事曆被別的程式改了就重讀；回傳 1 = 有變 */
int app_refresh(void);
int app_cal_index(const char *name_or_id);           /* 用 id 或名稱找行事曆，-1 = 沒有 */
void app_set_hidden_from_conf(void);
void app_save_hidden_to_conf(void);

/* 寫入：先拿鎖、必要時重讀磁碟版本、改完存檔。回傳 0 = 成功。
 * 完成後 g_cals 內的行程指標可能失效，呼叫者要重算快取。 */
int app_put_event(int ci, const CalEvent *e);                       /* 新增或取代（UID＋RECURRENCE-ID）；e 不會被取走 */
int app_move_event(int from_ci, int to_ci, const CalEvent *e);      /* 換行事曆 */
int app_delete_event(int ci, const char *uid);                      /* 刪除整個行程（含這個行程的所有修改版） */
int app_delete_override(int ci, const char *uid, time_t recurid);   /* 刪掉某一次的修改版 */
int app_delete_occurrence(int ci, const char *uid, time_t start);   /* 重複行程只刪一次：加 EXDATE（有修改版一併拿掉） */
int app_save_cal_meta(int ci);                                      /* 改名、改顏色後存檔 */
int app_import(int ci, const char *path);                           /* 匯入 .ics；回傳筆數，-1 失敗 */

/* 找行程 */
CalEvent *app_find_event(const char *uid, int has_rid, time_t rid, int *ci);

/* 時間文字 */
void app_fmt_range(const CalInst *in, char *out, size_t n);          /* 例如「15:00–16:30」或「全天」 */
void app_iso(time_t t, char *out, size_t n);                         /* 2026-11-14T15:00:00+08:00 */

/* 命令列 */
int cli_main(int argc, char **argv);   /* -1 = 不是命令列模式（開介面） */
int daemon_main(void);
int notify_send(const char *summary, const char *body, const char *icon, const char *action_label, unsigned *id);

/* CalDAV */
typedef struct { char name[64], url[512], user[128], pass[256]; int enabled; } CalAccount;
int caldav_accounts(CalAccount *v, int max);
int caldav_save_accounts(const CalAccount *v, int n);
/* 同步一個行事曆（遠端網址已設定）。msg 回傳說明（給使用者看）。回傳 0 成功、>0 有衝突或部分失敗、<0 失敗 */
int caldav_sync(int ci, char *msg, size_t n);
/* 列出帳號底下的行事曆集合（url、顯示名稱），回傳數量 */
typedef struct { char url[512], name[128]; } CalRemote;
int caldav_discover(const CalAccount *a, CalRemote *out, int max, char *msg, size_t n);
int caldav_push_all(char *msg, size_t n);    /* 同步所有有遠端的行事曆 */
int caldav_selftest_parse(const char *xml);  /* 測試用 */

/* 介面 */
int gui_main(int argc, char **argv, const char *import_file, const char *show_uid, time_t show_time, int popover, int pop_x, int pop_y);
cairo_surface_t *app_icon(int size);

#endif
