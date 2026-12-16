/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cal.h — Pomelo 行事曆核心：行程資料、iCalendar（.ics）剖析與產生、重複規則（RRULE）展開、
 * 農曆與節氣、台灣國定假日、儲存（原子寫入、備份、鎖）。核心不依賴 libpomelo，命令列、背景提醒與單元測試共用。 */
#ifndef CAL_H
#define CAL_H

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* ---------------------------------------------------------------- 日期與時區 */

/* 西曆日期 ↔ 天數（從 1970-01-01 起算，可為負） */
int cal_days_from_civil(int y, int m, int d);
void cal_civil_from_days(int days, int *y, int *m, int *d);
int cal_weekday(int days);                 /* 0 = 週日 … 6 = 週六 */
int cal_days_in_month(int y, int m);
int cal_iso_week(int days, int *iso_year); /* ISO 8601 週數 */

/* 時區：tzid 是 IANA 名稱（"Asia/Taipei"）、"UTC"，NULL 或 "" 是系統時區（浮動時間也是）。
 * 找不到的名稱（例如 Windows 的名稱）會先對照內建表，再看 .ics 裡 VTIMEZONE 給的固定位移 */
time_t cal_tz_make(const char *tzid, int y, int mo, int d, int h, int mi, int s);
void cal_tz_break(const char *tzid, time_t t, struct tm *tm);
int cal_tz_known(const char *tzid);                 /* 這個名稱解得出來嗎 */
void cal_tz_define(const char *tzid, int offset_s); /* 登記 VTIMEZONE 的固定位移 */
const char *cal_tz_system(void);                    /* 系統時區的 IANA 名稱（例如 "Asia/Taipei"），不知道就是 "" */
int cal_tz_offset(const char *tzid, time_t t);      /* 該時刻的 UTC 位移（秒） */
time_t cal_local_midnight(int days);                /* 系統時區某天的 00:00 */
int cal_local_day(time_t t);                        /* 系統時區的日期（天數） */

/* ---------------------------------------------------------------- 行程 */

typedef struct { int secs_before; time_t abs; int has_abs; char *desc; } CalAlarm;

typedef struct CalEvent {
	char *uid, *summary, *location, *desc, *tzid, *rrule, *extra;
	char **att; int natt;            /* 參與者備註 */
	int allday, floating;
	time_t start, end;               /* 實際時刻；全天行程是系統時區那天的 00:00（end 為排他） */
	int sday, eday;                  /* 全天行程的日期（天數），eday 為排他 */
	int has_recurid; time_t recurid; /* 這筆是重複行程中某一次的修改版 */
	time_t *ex; int nex;             /* 例外（刪除的單次）：該次的開始時刻 */
	CalAlarm *al; int nal;
	int seq;
	time_t stamp;
	int cal;                         /* 屬於第幾個行事曆（執行時用，不存檔） */
	struct CalEvent **ovr; int novr; /* 執行時：這個 master 的修改版（cal_link 填） */
} CalEvent;

typedef struct {
	char id[96], name[160], file[PATH_MAX];
	unsigned color;
	int visible, readonly;
	CalEvent **ev; int nev, cap;
	char *others;                    /* 沒處理的元件（VTODO…）與 VCALENDAR 屬性，原樣寫回 */
	char *remote;                    /* CalDAV 位址（空 = 只在本機） */
	char *account;                   /* CalDAV 帳號名稱 */
	time_t mtime; long msize;
	int dirty;
} CalCal;

typedef struct {
	CalEvent *e;
	time_t s, t;                     /* 這一次的開始與結束（排他） */
	int sday, eday;                  /* 全天：日期 */
	int recur;                       /* 是重複行程展開的一次 */
} CalInst;

typedef struct { CalInst *v; int n, cap; } CalInstList;

CalEvent *cal_ev_new(void);
CalEvent *cal_ev_dup(const CalEvent *e);
void cal_ev_free(CalEvent *e);
void cal_ev_set(char **f, const char *v);
void cal_ev_add_alarm(CalEvent *e, int secs_before);
void cal_ev_add_att(CalEvent *e, const char *s);
void cal_ev_add_ex(CalEvent *e, time_t t);
void cal_ev_set_allday(CalEvent *e, int sday, int eday);
void cal_ev_set_times(CalEvent *e, const char *tzid, time_t s, time_t t);
void cal_ev_gen_uid(CalEvent *e);

/* ---------------------------------------------------------------- 重複規則 */

typedef struct {
	int freq;                        /* 0 無、1 每日、2 每週、3 每月、4 每年 */
	int interval, count;
	time_t until_x;                  /* 排他的結束時刻（0 = 沒有） */
	int nbyday; struct { int wd, nth; } byday[64];
	int nbymd; int bymd[40];
	int nbymon; int bymon[12];
	int nbysp; int bysp[12];
	int wkst;
	int unsupported;                 /* 有沒處理的 BY 規則（BYHOUR、BYWEEKNO…） */
} CalRule;

int cal_rule_parse(const char *s, const char *tzid, CalRule *r);
/* 產生規則字串。until_day 是 0 的話看 count；wds 是週幾的遮罩（bit0 = 週日） */
char *cal_rule_make(int freq, int interval, int wds, int count, time_t until_x, int until_day,
                    int monthly_by_weekday, int sday);

/* 展開：把 e 在 [from, to) 內的每一次放進 out（含修改版與例外處理）。 */
void cal_expand(const CalEvent *e, time_t from, time_t to, CalInstList *out);
void cal_list_free(CalInstList *l);

/* ---------------------------------------------------------------- iCalendar */

/* 剖析：text 是整個 .ics。回傳新增的行程數；cal 的 name、color、others 也會填。unknown_tz 計數可為 NULL */
int cal_ics_parse(CalCal *cal, const char *text, size_t len);
char *cal_ics_write(const CalCal *cal, size_t *len);       /* 整個行事曆 */
char *cal_ics_write_group(const CalCal *cal, const char *uid, size_t *len);   /* 同 UID 的全部（含修改版）：CalDAV 的一個資源 */
char *cal_ics_write_event(const CalCal *cal, const CalEvent *e, size_t *len);  /* 單一行程的 VCALENDAR（CalDAV 用） */
void cal_link(CalCal *cal);                                 /* 建立 master 與修改版的對應（載入或變動後呼叫） */

/* ---------------------------------------------------------------- 儲存 */

const char *cal_dir(void);                                  /* ~/.local/share/pomelo/calendar */
const char *cal_state_dir(void);                            /* ~/.local/state/pomelo */
int cal_store_load(CalCal **cals, int *n);                  /* 載入全部；回傳行事曆數，並確保至少有一個 */
int cal_store_load_one(CalCal *c);                          /* 重新讀 c->file */
int cal_store_save(CalCal *c);                              /* 原子寫入（暫存＋fsync＋rename），先留 .bak；0 = 成功 */
int cal_store_changed(const CalCal *c);                     /* 磁碟上的檔案變了嗎 */
unsigned cal_palette(int i);                                 /* 新行事曆的預設顏色 */
int cal_store_lock(void);                                   /* 寫入前拿鎖；回傳 fd，-1 失敗 */
void cal_store_unlock(int fd);
CalCal *cal_new(CalCal **cals, int *n, const char *name, unsigned color);   /* 新增行事曆（檔名由名稱產生） */
int cal_delete_file(CalCal *c);
void cal_free(CalCal *c);
void cal_add(CalCal *c, CalEvent *e);                       /* 加入（取走 e 的所有權） */
int cal_remove(CalCal *c, const char *uid, int has_recurid, time_t recurid);
CalEvent *cal_find(CalCal *c, const char *uid, int has_recurid, time_t recurid);
/* 匯入：把 path 的行程併進 c（同 UID 取代）。回傳匯入筆數，-1 = 讀不到 */
int cal_import_file(CalCal *c, const char *path);
int cal_export_file(const CalCal *c, const char *path);

/* ---------------------------------------------------------------- 農曆與節氣 */

typedef struct { int y, m, d, leap; } CalLunar;
int cal_lunar_from_days(int days, CalLunar *out);           /* 1901 ～ 2100；0 = 超出範圍 */
const char *cal_lunar_day_name(int d);                      /* 初一 … 三十 */
const char *cal_lunar_month_name(int m, int leap);          /* 正月、閏二月 … */
int cal_solar_term(int days);                               /* 這天的節氣（0 = 小寒 … 23 = 冬至）；沒有回傳 -1 */
const char *cal_solar_term_name(int t);
double cal_solar_term_jd(int year, int term);               /* 測試用：UTC 的儒略日 */
double cal_new_moon_jd(int k);                              /* 測試用 */

/* ---------------------------------------------------------------- 假日 */

typedef struct { const char *name; int off; int makeup; int est; } CalHoliday;   /* off：放假；makeup：補假；est：推算（非公告） */
/* 台灣：2017～2027 用人事行政總處公告的辦公日曆表（內建），其餘年份依法規推算。回傳 1 = 有資料 */
int cal_holiday_tw(int days, CalHoliday *h);
int cal_workday_makeup(int days, const char **name);        /* 補行上班日 */

/* ---------------------------------------------------------------- 提醒 */

/* 在 [from, to] 之間觸發的提醒：回傳數量，鍵值 "uid|開始時刻|秒數" 用來記錄「已經提醒過」 */
typedef struct { CalInst in; time_t fire; int secs; char key[400]; const CalAlarm *alarm; } CalDue;
int cal_alarms_between(CalCal *const *cals, int n, time_t from, time_t to, CalDue **out);

/* ---------------------------------------------------------------- 文字工具 */

char *cal_strdup(const char *s);
int cal_parse_datetime(const char *s, time_t *t, int *allday, time_t now);   /* "2026-11-14 15:00"、"2026-11-14"、"15:00"、"明天"…（ISO 為主） */
void cal_fmt_hhmm(time_t t, char *out, size_t n);

#endif
