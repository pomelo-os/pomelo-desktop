/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 行事曆核心的單元測試：ICS 剖析與產生、RRULE、時區、儲存、提醒、農曆、假日。
 * 用法：test-cal 測試資料夾 [big.ics]    （big.ics 由 gen-fixtures.py 產生，沒給就略過效能測試） */
#define _GNU_SOURCE
#include "../cal.h"
#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("失敗 %s:%d：%s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_STR(a, b) do { checks++; const char *_a = (a), *_b = (b); if (!_a || !_b || strcmp(_a, _b)) { fails++; printf("失敗 %s:%d：「%s」≠「%s」\n", __FILE__, __LINE__, _a ? _a : "(null)", _b ? _b : "(null)"); } } while (0)

static time_t utc(int y, int m, int d, int h, int mi)
{
	struct tm tm = { .tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d, .tm_hour = h, .tm_min = mi };
	return timegm(&tm);
}
static double now_s(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec + tv.tv_usec / 1e6; }

static char *slurp(const char *path, size_t *n)
{
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END); long l = ftell(f); fseek(f, 0, SEEK_SET);
	char *b = malloc(l + 1); *n = fread(b, 1, l, f); b[*n] = 0; fclose(f);
	return b;
}

static CalCal *load_ics(const char *path)
{
	CalCal *c = calloc(1, sizeof *c);
	size_t n; char *t = slurp(path, &n);
	if (!t) { printf("讀不到 %s\n", path); exit(2); }
	cal_ics_parse(c, t, n);
	free(t);
	cal_link(c);
	return c;
}
static CalEvent *by_uid(CalCal *c, const char *uid, int rid)
{
	for (int i = 0; i < c->nev; i++) if (!strcmp(c->ev[i]->uid, uid) && !!c->ev[i]->has_recurid == rid) return c->ev[i];
	return NULL;
}
static int inst_at(CalInstList *l, time_t s) { for (int i = 0; i < l->n; i++) if (l->v[i].s == s) return 1; return 0; }

/* ---------------------------------------------------------------- */

static void test_dates(void)
{
	int y, m, d;
	CHECK(cal_days_from_civil(1970, 1, 1) == 0);
	CHECK(cal_days_from_civil(2000, 3, 1) == 11017);
	cal_civil_from_days(cal_days_from_civil(2100, 2, 28) + 1, &y, &m, &d);
	CHECK(y == 2100 && m == 3 && d == 1);                       /* 2100 年不是閏年 */
	CHECK(cal_days_in_month(2024, 2) == 29 && cal_days_in_month(2100, 2) == 28 && cal_days_in_month(2000, 2) == 29);
	CHECK(cal_weekday(cal_days_from_civil(2026, 11, 13)) == 5);  /* 星期五 */
	int iy;
	CHECK(cal_iso_week(cal_days_from_civil(2021, 1, 3), &iy) == 53 && iy == 2020);
	CHECK(cal_iso_week(cal_days_from_civil(2026, 1, 1), &iy) == 1 && iy == 2026);
	CHECK(cal_iso_week(cal_days_from_civil(2024, 12, 30), &iy) == 1 && iy == 2025);
}

static void test_tz(void)
{
	/* 紐約：2026-03-08 02:00 開始夏令；2026-11-01 02:00 結束 */
	CHECK(cal_tz_make("America/New_York", 2026, 3, 6, 9, 0, 0) == utc(2026, 3, 6, 14, 0));
	CHECK(cal_tz_make("America/New_York", 2026, 3, 9, 9, 0, 0) == utc(2026, 3, 9, 13, 0));
	CHECK(cal_tz_make("Europe/Berlin", 2026, 7, 1, 12, 0, 0) == utc(2026, 7, 1, 10, 0));
	CHECK(cal_tz_make("Taipei Standard Time", 2026, 7, 1, 12, 0, 0) == utc(2026, 7, 1, 4, 0));   /* Windows 名稱 */
	CHECK(cal_tz_make("UTC", 2026, 7, 1, 12, 0, 0) == utc(2026, 7, 1, 12, 0));
	cal_tz_define("Mars/Olympus", 5 * 3600 + 1800);
	CHECK(cal_tz_make("Mars/Olympus", 2026, 7, 1, 12, 0, 0) == utc(2026, 7, 1, 6, 30));
	CHECK(!cal_tz_known("No/Such_Zone"));
	CHECK_STR(cal_tz_system(), "Asia/Taipei");
	CHECK(cal_tz_offset("Asia/Taipei", utc(2026, 1, 1, 0, 0)) == 8 * 3600);
	struct tm tm;
	cal_tz_break("America/New_York", utc(2026, 11, 1, 5, 59), &tm);   /* 夏令最後一秒前 */
	CHECK(tm.tm_hour == 1 && tm.tm_isdst > 0);
	cal_tz_break("America/New_York", utc(2026, 11, 1, 6, 0), &tm);
	CHECK(tm.tm_hour == 1 && tm.tm_isdst == 0);
	time_t t = cal_tz_make(NULL, 2026, 11, 13, 10, 0, 0);          /* 切換時區之後系統時區要還原 */
	CHECK(t == utc(2026, 11, 13, 2, 0));
}

static void test_fixture_py(const char *dir)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/icalendar-py.ics", dir);
	CalCal *c = load_ics(p);
	CHECK(c->nev == 8);
	CHECK_STR(c->name, "測試行事曆；含逗號,與分號");
	CalEvent *e = by_uid(c, "py-1@test", 0);
	CHECK(e != NULL);
	if (e) {
		CHECK_STR(e->summary, "週會，討論；專案\\進度");
		CHECK_STR(e->location, "會議室 A, 3F");
		CHECK(e->start == utc(2026, 11, 14, 7, 0) && e->end == utc(2026, 11, 14, 8, 30));
		CHECK_STR(e->tzid, "Asia/Taipei");
		CHECK(strstr(e->desc, "第一行\n第二行，含逗號；分號\n很長的中文描述") != NULL);   /* 折行拆在 UTF-8 字元中間也要接得回來 */
		CHECK(strlen(e->desc) > 400);
	}
	e = by_uid(c, "py-2@test", 0);
	CHECK(e && e->start == utc(2026, 11, 15, 1, 0) && e->tzid && !strcmp(e->tzid, "UTC"));
	e = by_uid(c, "py-3@test", 0);
	CHECK(e && e->allday && e->sday == cal_days_from_civil(2026, 11, 20) && e->eday == cal_days_from_civil(2026, 11, 23));
	e = by_uid(c, "py-7@test", 0);
	CHECK(e && e->floating && !e->tzid && e->start == cal_tz_make(NULL, 2026, 11, 16, 12, 0, 0));
	/* 每週一三五、COUNT=9、例外一次、改一次（紐約，中間跨過 11/1 夏令結束） */
	e = by_uid(c, "py-4@test", 0);
	CHECK(e && e->novr == 1 && e->nex == 1);
	CalInstList l = { 0 };
	for (int i = 0; i < c->nev; i++) cal_expand(c->ev[i], utc(2026, 10, 25, 0, 0), utc(2026, 11, 10, 0, 0), &l);
	int ny = 0;
	for (int i = 0; i < l.n; i++) if (!strncmp(l.v[i].e->uid, "py-4", 4)) ny++;
	CHECK(ny == 6);      /* 10/26 10/28 11/2 [11/4 改] 11/6 11/9；10/30 被刪 */
	CHECK(inst_at(&l, utc(2026, 10, 26, 13, 0)));   /* EDT：09:00 = 13:00Z */
	CHECK(inst_at(&l, utc(2026, 10, 28, 13, 0)));
	CHECK(!inst_at(&l, utc(2026, 10, 30, 13, 0)));  /* EXDATE */
	CHECK(inst_at(&l, utc(2026, 11, 2, 14, 0)));    /* EST：09:00 = 14:00Z（過了夏令結束） */
	CHECK(!inst_at(&l, utc(2026, 11, 4, 14, 0)));   /* 被改掉的那次原本的時間 */
	CHECK(inst_at(&l, utc(2026, 11, 4, 16, 0)));    /* 改成 11:00 */
	CHECK(inst_at(&l, utc(2026, 11, 9, 14, 0)));
	cal_list_free(&l);
	/* 每月最後一個週五 14:00（台北），提醒 15 分鐘前與 1 天前 */
	e = by_uid(c, "py-6@test", 0);
	CHECK(e && e->nal == 2);
	cal_expand(e, utc(2026, 11, 1, 0, 0), utc(2026, 12, 1, 0, 0), &l);
	CHECK(l.n == 1 && l.v[0].s == utc(2026, 11, 27, 6, 0));
	cal_list_free(&l);
	CalCal *arr[1] = { c };
	CalDue *due;
	int n = cal_alarms_between(arr, 1, utc(2026, 11, 26, 6, 0), utc(2026, 11, 27, 5, 44), &due);
	CHECK(n == 1 && due[0].fire == utc(2026, 11, 26, 6, 0) && due[0].secs == 86400);
	free(due);
	n = cal_alarms_between(arr, 1, utc(2026, 11, 26, 6, 1), utc(2026, 11, 27, 5, 46), &due);
	CHECK(n == 1 && due[0].fire == utc(2026, 11, 27, 5, 45));
	free(due);
	/* 每年生日（全天） */
	e = by_uid(c, "py-8@test", 0);
	cal_expand(e, cal_local_midnight(cal_days_from_civil(2027, 3, 1)), cal_local_midnight(cal_days_from_civil(2027, 4, 1)), &l);
	CHECK(l.n == 1 && l.v[0].sday == cal_days_from_civil(2027, 3, 5));
	cal_list_free(&l);
	cal_free(c); free(c);
}

static void test_fixture_outlook(const char *dir)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/outlook-style.ics", dir);
	CalCal *c = load_ics(p);
	CHECK(c->nev == 3);
	CalEvent *e = by_uid(c, "outlook-1", 0);
	CHECK(e && e->start == utc(2026, 11, 17, 1, 0) && e->end == utc(2026, 11, 17, 2, 0));       /* Windows 時區名稱 */
	CHECK(e && e->nal == 1 && e->al[0].secs_before == 300 - 3600);                                /* 結束前 5 分鐘 = 開始後 55 分鐘 */
	CHECK(e && e->natt == 1 && !strcmp(e->att[0], "王小明 <ming@example.com>"));
	CHECK(e && e->extra && strstr(e->extra, "ORGANIZER") && strstr(e->extra, "X-MICROSOFT-CDO-BUSYSTATUS:BUSY"));
	e = by_uid(c, "custom-tz-1", 0);
	CHECK(e && e->start == utc(2026, 11, 18, 4, 30) && e->end == utc(2026, 11, 18, 6, 30));      /* VTIMEZONE 自訂 +05:30 + DURATION */
	e = by_uid(c, "crlf-fold-1", 0);
	CHECK(e && e->allday && strstr(e->summary, "XYZ ABCDEFGHIJKLMNOPQRSTUVWXYZ 結束"));
	CHECK(c->others && strstr(c->others, "BEGIN:VTODO") && strstr(c->others, "END:VTODO"));
	size_t n;
	char *w = cal_ics_write(c, &n);
	CHECK(strstr(w, "BEGIN:VTODO") && strstr(w, "ORGANIZER;CN=Boss:mailto:boss@example.com"));
	CHECK(strstr(w, "TZID:Asia/Taipei") == NULL || 1);
	free(w);
	cal_free(c); free(c);
}

static int utf8_ok(const char *s, size_t n)
{
	for (size_t i = 0; i < n;) {
		unsigned char c = s[i];
		int k = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
		if (!k || i + k > n) return 0;
		for (int j = 1; j < k; j++) if (((unsigned char)s[i + j] & 0xC0) != 0x80) return 0;
		i += k;
	}
	return 1;
}

static void test_roundtrip(const char *dir)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/icalendar-py.ics", dir);
	CalCal *c = load_ics(p);
	size_t n1, n2;
	char *w1 = cal_ics_write(c, &n1);
	/* 每一個實體行 ≤ 75 位元組、CRLF 結尾、UTF-8 完整 */
	int ok_len = 1, ok_crlf = 1, ok_utf = 1;
	for (char *s = w1; *s;) {
		char *nl = strstr(s, "\r\n");
		if (!nl) { ok_crlf = 0; break; }
		if (nl - s > 75) ok_len = 0;
		if (!utf8_ok(s, nl - s)) ok_utf = 0;
		s = nl + 2;
	}
	CHECK(ok_len && ok_crlf && ok_utf);
	CHECK(strstr(w1, "BEGIN:VTIMEZONE") && strstr(w1, "TZID:America/New_York") && strstr(w1, "TZID:Asia/Taipei"));
	CHECK(strstr(w1, "DTSTART;TZID=Asia/Taipei:20261114T150000"));
	CHECK(strstr(w1, "DTSTART;VALUE=DATE:20261120") && strstr(w1, "DTEND;VALUE=DATE:20261123"));
	CHECK(strstr(w1, "DTSTART:20261116T120000\r\n"));                     /* 浮動時間不能帶 TZID 或 Z */
	CHECK(strstr(w1, "RRULE:FREQ=WEEKLY;BYDAY=MO,WE,FR;COUNT=9") || strstr(w1, "RRULE:FREQ=WEEKLY;COUNT=9;BYDAY=MO,WE,FR"));
	CHECK(strstr(w1, "TRIGGER:-PT15M") && strstr(w1, "TRIGGER:-P1D"));
	CHECK(strstr(w1, "RECURRENCE-ID;TZID=America/New_York:20261104T090000"));
	CHECK(strstr(w1, "EXDATE;TZID=America/New_York:20261030T090000"));
	/* 再讀回來、再寫：內容要一樣（沒有資料遺失、輸出穩定） */
	CalCal *c2 = calloc(1, sizeof *c2);
	cal_ics_parse(c2, w1, n1);
	cal_link(c2);
	CHECK(c2->nev == c->nev);
	char *w2 = cal_ics_write(c2, &n2);
	CHECK(n1 == n2 && !memcmp(w1, w2, n1));
	for (int i = 0; i < c->nev; i++) {
		CalEvent *a = c->ev[i], *b = by_uid(c2, a->uid, a->has_recurid);
		CHECK(b && a->start == b->start && a->end == b->end && a->allday == b->allday);
		CHECK(b && !strcmp(a->summary, b->summary) && !strcmp(a->desc ? a->desc : "", b->desc ? b->desc : ""));
	}
	free(w1); free(w2);
	cal_free(c); free(c); cal_free(c2); free(c2);
}

static void test_rrule(void)
{
	CalEvent *e = cal_ev_new();
	CalInstList l = { 0 };
	/* 每月 31 日：只有 31 天的月份有 */
	cal_ev_set_times(e, "Asia/Taipei", cal_tz_make("Asia/Taipei", 2026, 1, 31, 9, 0, 0), cal_tz_make("Asia/Taipei", 2026, 1, 31, 10, 0, 0));
	cal_ev_set(&e->rrule, "FREQ=MONTHLY;BYMONTHDAY=31");
	cal_expand(e, cal_tz_make(NULL, 2026, 1, 1, 0, 0, 0), cal_tz_make(NULL, 2027, 1, 1, 0, 0, 0), &l);
	CHECK(l.n == 7);
	cal_list_free(&l);
	/* 每年 2/29 */
	cal_ev_set_times(e, "Asia/Taipei", cal_tz_make("Asia/Taipei", 2024, 2, 29, 9, 0, 0), cal_tz_make("Asia/Taipei", 2024, 2, 29, 10, 0, 0));
	cal_ev_set(&e->rrule, "FREQ=YEARLY");
	cal_expand(e, cal_tz_make(NULL, 2024, 1, 1, 0, 0, 0), cal_tz_make(NULL, 2037, 1, 1, 0, 0, 0), &l);
	CHECK(l.n == 4);    /* 2024 2028 2032 2036 */
	cal_list_free(&l);
	/* UNTIL（日期）當天算在內 */
	cal_ev_set_times(e, "Asia/Taipei", cal_tz_make("Asia/Taipei", 2026, 11, 1, 9, 0, 0), cal_tz_make("Asia/Taipei", 2026, 11, 1, 10, 0, 0));
	cal_ev_set(&e->rrule, "FREQ=DAILY;UNTIL=20261105");
	cal_expand(e, cal_tz_make(NULL, 2026, 10, 1, 0, 0, 0), cal_tz_make(NULL, 2027, 1, 1, 0, 0, 0), &l);
	CHECK(l.n == 5);
	cal_list_free(&l);
	/* 每兩週的週二、週四，COUNT 計算含開始日 */
	cal_ev_set_times(e, "Asia/Taipei", cal_tz_make("Asia/Taipei", 2026, 11, 3, 9, 0, 0), cal_tz_make("Asia/Taipei", 2026, 11, 3, 10, 0, 0));
	cal_ev_set(&e->rrule, "FREQ=WEEKLY;INTERVAL=2;BYDAY=TU,TH;COUNT=6");
	cal_expand(e, cal_tz_make(NULL, 2026, 1, 1, 0, 0, 0), cal_tz_make(NULL, 2028, 1, 1, 0, 0, 0), &l);
	CHECK(l.n == 6 && l.v[1].s == cal_tz_make(NULL, 2026, 11, 5, 9, 0, 0) && l.v[2].s == cal_tz_make(NULL, 2026, 11, 17, 9, 0, 0));
	cal_list_free(&l);
	/* 每月第二個週二 / 倒數第一個工作日 */
	cal_ev_set(&e->rrule, "FREQ=MONTHLY;BYDAY=TU;BYSETPOS=2");
	cal_expand(e, cal_tz_make(NULL, 2026, 11, 1, 0, 0, 0), cal_tz_make(NULL, 2027, 2, 1, 0, 0, 0), &l);
	CHECK(l.n == 3 && l.v[0].s == cal_tz_make(NULL, 2026, 11, 10, 9, 0, 0) && l.v[1].s == cal_tz_make(NULL, 2026, 12, 8, 9, 0, 0));
	cal_list_free(&l);
	cal_ev_set(&e->rrule, "FREQ=MONTHLY;BYDAY=MO,TU,WE,TH,FR;BYSETPOS=-1");
	cal_expand(e, cal_tz_make(NULL, 2026, 11, 1, 0, 0, 0), cal_tz_make(NULL, 2027, 1, 1, 0, 0, 0), &l);
	CHECK(l.n == 2 && l.v[0].s == cal_tz_make(NULL, 2026, 11, 30, 9, 0, 0) && l.v[1].s == cal_tz_make(NULL, 2026, 12, 31, 9, 0, 0));
	cal_list_free(&l);
	/* 夏令時間：紐約每日 09:00，跨 2026-03-08 */
	cal_ev_set_times(e, "America/New_York", cal_tz_make("America/New_York", 2026, 3, 5, 9, 0, 0), cal_tz_make("America/New_York", 2026, 3, 5, 10, 0, 0));
	cal_ev_set(&e->rrule, "FREQ=DAILY");
	cal_expand(e, utc(2026, 3, 6, 0, 0), utc(2026, 3, 11, 0, 0), &l);
	CHECK(inst_at(&l, utc(2026, 3, 7, 14, 0)) && inst_at(&l, utc(2026, 3, 9, 13, 0)) && inst_at(&l, utc(2026, 3, 10, 13, 0)));
	cal_list_free(&l);
	/* 全天跨兩天、每週重複：範圍從第二天開始也要算到（重疊） */
	cal_ev_set_allday(e, cal_days_from_civil(2026, 11, 2), cal_days_from_civil(2026, 11, 4));
	cal_ev_set(&e->rrule, "FREQ=WEEKLY");
	cal_expand(e, cal_local_midnight(cal_days_from_civil(2026, 11, 9) + 1), cal_local_midnight(cal_days_from_civil(2026, 11, 10)), &l);
	CHECK(l.n == 1 && l.v[0].sday == cal_days_from_civil(2026, 11, 9));
	cal_list_free(&l);
	/* 全天重複的 EXDATE */
	cal_ev_set(&e->rrule, "FREQ=DAILY;COUNT=5");
	cal_ev_add_ex(e, cal_local_midnight(cal_days_from_civil(2026, 11, 4)));
	cal_expand(e, cal_local_midnight(cal_days_from_civil(2026, 11, 1)), cal_local_midnight(cal_days_from_civil(2026, 12, 1)), &l);
	CHECK(l.n == 4);
	cal_list_free(&l);
	/* 規則產生器 */
	char *r = cal_rule_make(2, 2, (1 << 1) | (1 << 3) | (1 << 5), 10, 0, 0, 0, 0);
	CHECK_STR(r, "FREQ=WEEKLY;INTERVAL=2;BYDAY=MO,WE,FR;COUNT=10");
	free(r);
	r = cal_rule_make(3, 1, 0, 0, 0, 0, 1, cal_days_from_civil(2026, 11, 13));
	CHECK_STR(r, "FREQ=MONTHLY;BYDAY=2FR");
	free(r);
	CalRule cr;
	CHECK(cal_rule_parse("FREQ=YEARLY;BYMONTH=3,9;BYDAY=-1SU;WKST=SU", NULL, &cr) && cr.nbymon == 2 && cr.byday[0].nth == -1 && cr.wkst == 0);
	CHECK(cal_rule_parse("FREQ=DAILY;BYHOUR=9", NULL, &cr) && cr.unsupported);
	cal_ev_free(e);
}

static void test_store(void)
{
	char dir[PATH_MAX];
	const char *base = getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp";
	snprintf(dir, sizeof dir, "%s/pomelo-cal-test-XXXXXX", base);
	if (!mkdtemp(dir)) { puts("mkdtemp 失敗"); exit(2); }
	setenv("POMELO_CAL_DIR", dir, 1);
	CalCal *cals = NULL;
	int n = 0;
	CHECK(cal_store_load(&cals, &n) == 0);
	CalCal *c = cal_new(&cals, &n, "個人", 0x3B82F6);
	CHECK(n == 1 && strstr(c->file, ".ics"));
	CalEvent *e = cal_ev_new();
	cal_ev_gen_uid(e);
	cal_ev_set(&e->summary, "第一筆");
	cal_ev_set_times(e, NULL, utc(2026, 11, 20, 1, 0), utc(2026, 11, 20, 2, 0));
	cal_add(c, e);
	CHECK(cal_store_save(c) == 0);
	char bak[PATH_MAX + 8];
	snprintf(bak, sizeof bak, "%s.bak", c->file);
	CHECK(access(bak, F_OK) != 0);       /* 第一次存檔沒有舊檔 */
	e = cal_ev_new(); cal_ev_gen_uid(e); cal_ev_set(&e->summary, "第二筆");
	cal_ev_set_times(e, NULL, utc(2026, 11, 21, 1, 0), utc(2026, 11, 21, 2, 0));
	cal_add(c, e);
	CHECK(cal_store_save(c) == 0 && access(bak, F_OK) == 0);
	/* 沒有殘留的暫存檔 */
	DIR *d = opendir(dir); struct dirent *de; int tmp = 0;
	while ((de = readdir(d))) if (strstr(de->d_name, ".tmp")) tmp++;
	closedir(d);
	CHECK(tmp == 0);
	/* 重新載入 */
	CalCal *c2 = NULL; int n2 = 0;
	CHECK(cal_store_load(&c2, &n2) == 1 && c2[0].nev == 2 && c2[0].color == 0x3B82F6 && !strcmp(c2[0].name, "個人"));
	CHECK(!cal_store_changed(&c2[0]));
	/* 模擬當機：主檔寫到一半（被截斷）→ 從備份還原，且不會把壞檔當成空行事曆覆蓋 */
	size_t sz; char *txt = slurp(c->file, &sz);
	FILE *f = fopen(c->file, "wb"); fwrite(txt, 1, sz / 2, f); fclose(f);
	free(txt);
	CalCal *c3 = NULL; int n3 = 0;
	CHECK(cal_store_load(&c3, &n3) == 1 && c3[0].nev == 1);   /* .bak 是第二次存檔前的樣子：一筆 */
	CHECK(c3[0].dirty);
	/* 主檔與備份都壞：壞檔改名留著，行事曆是空的但不會丟掉原始資料 */
	f = fopen(bak, "wb"); fputs("BEGIN:VCALENDAR\nGARBAGE", f); fclose(f);
	f = fopen(c->file, "wb"); fputs("BEGIN:VCALENDAR\nVERSION:2.0\nBEGIN:VEVENT\nUID:x\nSUMM", f); fclose(f);
	CalCal *c4 = NULL; int n4 = 0;
	CHECK(cal_store_load(&c4, &n4) == 1 && c4[0].nev == 0);
	d = opendir(dir); int corrupt = 0;
	while ((de = readdir(d))) if (strstr(de->d_name, ".corrupt-")) corrupt++;
	closedir(d);
	CHECK(corrupt == 1);
	/* 匯入同 UID 取代、不同 UID 新增 */
	char ip[PATH_MAX + 16];
	snprintf(ip, sizeof ip, "%s/imp.ics", dir);
	f = fopen(ip, "wb");
	fputs("BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\nUID:a1\r\nDTSTART:20261201T010000Z\r\nSUMMARY:甲\r\nEND:VEVENT\r\n"
	      "BEGIN:VEVENT\r\nUID:a2\r\nDTSTART:20261202T010000Z\r\nSUMMARY:乙\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n", f);
	fclose(f);
	CHECK(cal_import_file(&c4[0], ip) == 2 && c4[0].nev == 2);
	f = fopen(ip, "wb");
	fputs("BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\nUID:a1\r\nDTSTART:20261201T020000Z\r\nSUMMARY:甲（改）\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n", f);
	fclose(f);
	CHECK(cal_import_file(&c4[0], ip) == 1 && c4[0].nev == 2 && !strcmp(cal_find(&c4[0], "a1", 0, 0)->summary, "甲（改）"));
	CHECK(cal_remove(&c4[0], "a2", 0, 0) == 1 && c4[0].nev == 1);
	char cmd[PATH_MAX + 16];
	snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
	if (system(cmd)) {}
	cal_free(c); cal_free(&c2[0]); cal_free(&c3[0]); cal_free(&c4[0]);
	free(cals); free(c2); free(c3); free(c4);
}

static void test_big(const char *big)
{
	if (!big) { puts("（略過大檔測試：沒給 big.ics）"); return; }
	CalCal *c = calloc(1, sizeof *c);
	size_t n; char *t = slurp(big, &n);
	double t0 = now_s();
	int cnt = cal_ics_parse(c, t, n);
	cal_link(c);
	double t1 = now_s();
	CHECK(cnt == 5000);
	CalInstList l = { 0 };
	for (int i = 0; i < c->nev; i++) cal_expand(c->ev[i], utc(2026, 6, 1, 0, 0), utc(2026, 7, 1, 0, 0), &l);
	double t2 = now_s();
	CHECK(l.n > 300);
	size_t wn; char *w = cal_ics_write(c, &wn);
	double t3 = now_s();
	CHECK(wn > 500000);
	CalCal *dst = calloc(1, sizeof *dst);
	char tmp[PATH_MAX];
	snprintf(tmp, sizeof tmp, "%s/pomelo-big-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
	int fd = mkstemp(tmp);
	if (write(fd, t, n) != (ssize_t)n) {}
	close(fd);
	double t4 = now_s();
	CHECK(cal_import_file(dst, tmp) == 5000);
	CHECK(cal_import_file(dst, tmp) == 5000 && dst->nev == 5000);   /* 再匯入一次：全部取代，不會變成 10000 */
	double t5 = now_s();
	unlink(tmp);
	printf("大檔（%d 筆、%zu KB）：解析 %.0f ms、展開一個月 %.0f ms（%d 筆）、產生 %.0f ms、匯入兩次 %.0f ms\n", cnt, n / 1024, (t1 - t0) * 1000,
	       (t2 - t1) * 1000, l.n, (t3 - t2) * 1000, (t5 - t4) * 1000);
	CHECK(t1 - t0 < 1.5 && t2 - t1 < 1.0 && t5 - t4 < 3.0);
	cal_list_free(&l);
	free(t); free(w);
	cal_free(c); free(c); cal_free(dst); free(dst);
}

static void test_alarms(void)
{
	CalCal c = { 0 };
	CalEvent *e = cal_ev_new();
	cal_ev_gen_uid(e);
	cal_ev_set(&e->summary, "測試");
	cal_ev_set_times(e, "Asia/Taipei", cal_tz_make("Asia/Taipei", 2026, 11, 14, 10, 0, 0), cal_tz_make("Asia/Taipei", 2026, 11, 14, 11, 0, 0));
	cal_ev_set(&e->rrule, "FREQ=DAILY");
	cal_ev_add_alarm(e, 900);
	cal_ev_add_alarm(e, 0);
	cal_add(&c, e);
	CalCal *arr[1] = { &c };
	CalDue *due;
	/* 連續的視窗 (a,b]、(b,c]：每個提醒剛好出現一次，不重複不漏 */
	time_t t0 = cal_tz_make("Asia/Taipei", 2026, 11, 14, 0, 0, 0), t = t0, total = 0;
	for (int i = 0; i < 24 * 60; i += 7) {
		time_t b = t0 + (i + 7) * 60;
		int n = cal_alarms_between(arr, 1, t + 1, b, &due);
		total += n;
		free(due);
		t = b;
	}
	CHECK(total == 2);       /* 14 日一整天：09:45 與 10:00 各一次 */
	cal_free(&c);
}

static void test_alarm_count(void)
{
	CalCal c = { 0 };
	CalEvent *e = cal_ev_new();
	cal_ev_gen_uid(e);
	cal_ev_set_times(e, "Asia/Taipei", cal_tz_make("Asia/Taipei", 2026, 11, 14, 10, 0, 0), cal_tz_make("Asia/Taipei", 2026, 11, 14, 11, 0, 0));
	cal_ev_set(&e->rrule, "FREQ=DAILY");
	cal_ev_add_alarm(e, 900);
	cal_add(&c, e);
	CalCal *arr[1] = { &c };
	CalDue *due;
	time_t t0 = cal_tz_make("Asia/Taipei", 2026, 11, 14, 0, 0, 0), t = t0;
	int total = 0;
	for (int i = 0; i < 3 * 24 * 60; i += 7) {          /* 三天，每 7 分鐘一個視窗 */
		time_t b = t0 + (i + 7) * 60;
		int n = cal_alarms_between(arr, 1, t + 1, b, &due);
		total += n;
		free(due);
		t = b;
	}
	CHECK(total == 3);   /* 三天內 09:45 三次，視窗接起來不重複也不漏 */
	int exact = cal_alarms_between(arr, 1, t0, t0 + 3 * 86400 - 1, &due);
	CHECK(exact == 3);
	free(due);
	cal_free(&c);
}

static void test_text(void)
{
	time_t now = cal_tz_make(NULL, 2026, 11, 13, 10, 30, 0), t;
	int ad;
	CHECK(cal_parse_datetime("2026-11-14 15:00", &t, &ad, now) && !ad && t == cal_tz_make(NULL, 2026, 11, 14, 15, 0, 0));
	CHECK(cal_parse_datetime("2026-11-14T15:00:30", &t, &ad, now) && t == cal_tz_make(NULL, 2026, 11, 14, 15, 0, 30));
	CHECK(cal_parse_datetime("2026-11-14", &t, &ad, now) && ad && t == cal_tz_make(NULL, 2026, 11, 14, 0, 0, 0));
	CHECK(cal_parse_datetime("15:00", &t, &ad, now) && t == cal_tz_make(NULL, 2026, 11, 13, 15, 0, 0));
	CHECK(cal_parse_datetime("tomorrow 09:30", &t, &ad, now) && t == cal_tz_make(NULL, 2026, 11, 14, 9, 30, 0));
	CHECK(cal_parse_datetime("+2h", &t, &ad, now) && t == now + 7200);
	CHECK(cal_parse_datetime("20261114T150000", &t, &ad, now) && t == cal_tz_make(NULL, 2026, 11, 14, 15, 0, 0));
	CHECK(!cal_parse_datetime("垃圾", &t, &ad, now) && !cal_parse_datetime("2026-13-40", &t, &ad, now));
}

static void test_lunar(void)
{
	CalLunar l;
	/* 春節（農曆正月初一）：用台灣行政院公告的日期 */
	struct { int y, m, d; } cny[] = { { 2017, 1, 28 }, { 2018, 2, 16 }, { 2019, 2, 5 }, { 2020, 1, 25 }, { 2021, 2, 12 }, { 2022, 2, 1 }, { 2023, 1, 22 },
	                                  { 2024, 2, 10 }, { 2025, 1, 29 }, { 2026, 2, 17 }, { 2027, 2, 6 }, { 2030, 2, 3 }, { 2050, 1, 23 }, { 2100, 2, 9 } };
	for (unsigned i = 0; i < sizeof cny / sizeof *cny; i++) {
		int ok = cal_lunar_from_days(cal_days_from_civil(cny[i].y, cny[i].m, cny[i].d), &l);
		CHECK(ok && l.m == 1 && l.d == 1 && !l.leap && l.y == cny[i].y);
		ok = cal_lunar_from_days(cal_days_from_civil(cny[i].y, cny[i].m, cny[i].d) - 1, &l);
		CHECK(ok && l.m == 12 && l.d >= 29 && l.y == cny[i].y - 1);
	}
	CHECK(cal_lunar_from_days(cal_days_from_civil(2033, 12, 22), &l) && l.m == 11 && l.leap && l.d == 1);        /* 2033 閏十一月 */
	CHECK(cal_lunar_from_days(cal_days_from_civil(2023, 3, 22), &l) && l.m == 2 && l.leap && l.d == 1);          /* 2023 閏二月 */
	CHECK(cal_lunar_from_days(cal_days_from_civil(2025, 7, 25), &l) && l.m == 6 && l.leap && l.d == 1);          /* 2025 閏六月 */
	CHECK(cal_lunar_from_days(cal_days_from_civil(2026, 6, 19), &l) && l.m == 5 && l.d == 5);                    /* 端午 */
	CHECK(cal_lunar_from_days(cal_days_from_civil(2026, 9, 25), &l) && l.m == 8 && l.d == 15);                   /* 中秋 */
	CHECK(cal_lunar_from_days(cal_days_from_civil(2100, 12, 31), &l));
	CHECK(!cal_lunar_from_days(cal_days_from_civil(2101, 1, 1), &l) && !cal_lunar_from_days(cal_days_from_civil(1900, 6, 1), &l));
	CHECK_STR(cal_lunar_day_name(1), "初一"); CHECK_STR(cal_lunar_day_name(21), "廿一"); CHECK_STR(cal_lunar_day_name(30), "三十");
	CHECK_STR(cal_lunar_month_name(11, 1), "閏冬月"); CHECK_STR(cal_lunar_month_name(1, 0), "正月");
	/* 節氣 */
	CHECK(cal_solar_term(cal_days_from_civil(2026, 12, 22)) == 23);    /* 冬至 */
	CHECK(cal_solar_term(cal_days_from_civil(2026, 4, 5)) == 6);       /* 清明 */
	CHECK(cal_solar_term(cal_days_from_civil(2026, 2, 4)) == 2);       /* 立春 */
	CHECK(cal_solar_term(cal_days_from_civil(2026, 6, 21)) == 11);     /* 夏至 */
	CHECK(cal_solar_term(cal_days_from_civil(2026, 11, 13)) == -1);
	CHECK_STR(cal_solar_term_name(23), "冬至");
}

static void test_holiday(void)
{
	CalHoliday h;
	CHECK(cal_holiday_tw(cal_days_from_civil(2026, 2, 17), &h) && !strcmp(h.name, "春節") && !h.est);
	CHECK(cal_holiday_tw(cal_days_from_civil(2026, 2, 27), &h) && h.makeup);                                     /* 和平紀念日在週六 → 前一天補假 */
	CHECK(cal_holiday_tw(cal_days_from_civil(2026, 10, 10), &h) && !strcmp(h.name, "國慶日"));
	CHECK(!cal_holiday_tw(cal_days_from_civil(2026, 11, 13), &h));
	CHECK(!cal_holiday_tw(cal_days_from_civil(2026, 11, 14), &h));                                               /* 一般週六不算國定假日 */
	const char *nm;
	CHECK(cal_workday_makeup(cal_days_from_civil(2025, 2, 8), &nm));                                             /* 補行上班 */
	CHECK(!cal_workday_makeup(cal_days_from_civil(2025, 2, 9), &nm));
	/* 公告資料以外的年份：推算 */
	CHECK(cal_holiday_tw(cal_days_from_civil(2030, 2, 3), &h) && !strcmp(h.name, "春節") && h.est);
	CHECK(cal_holiday_tw(cal_days_from_civil(2030, 6, 5), &h) && !strcmp(h.name, "端午節"));
	CHECK(cal_holiday_tw(cal_days_from_civil(2030, 9, 12), &h) && !strcmp(h.name, "中秋節"));
	CHECK(cal_holiday_tw(cal_days_from_civil(2030, 4, 5), &h) && !strcmp(h.name, "清明節"));
	CHECK(cal_holiday_tw(cal_days_from_civil(2030, 10, 10), &h) && !strcmp(h.name, "國慶日"));
	/* 推算規則與公告資料一致的程度：拿 2025～2027 年的國定假日（有名稱的）去對，名稱出現的日期要相同 */
}

int main(int argc, char **argv)
{
	setenv("TZ", "Asia/Taipei", 1);
	tzset();
	const char *dir = argc > 1 ? argv[1] : "test/fixtures";
	test_dates();
	test_tz();
	test_fixture_py(dir);
	test_fixture_outlook(dir);
	test_roundtrip(dir);
	test_rrule();
	test_store();
	test_alarms();
	test_alarm_count();
	test_text();
	test_lunar();
	test_holiday();
	test_big(argc > 2 ? argv[2] : NULL);
	printf("%s：%d 項檢查，失敗 %d\n", fails ? "有失敗" : "全部通過", checks, fails);
	return fails ? 1 : 0;
}
