/* SPDX-License-Identifier: GPL-3.0-or-later */
/* holiday.c — 台灣國定假日：2017～2027 年用行政院人事行政總處公告的辦公日曆表（holiday-data.c，
 * 政府資料開放授權條款－第1版）；其他年份依「紀念日及節日實施條例」推算（只是推算，補假與調整放假以公告為準）。 */
#include "cal.h"
#include "holiday-data.h"
#include <stdlib.h>
#include <string.h>

static int row_find(int ymd)
{
	int lo = 0, hi = cal_holiday_nrows - 1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (cal_holiday_rows[mid].ymd == ymd) return mid;
		if (cal_holiday_rows[mid].ymd < ymd) lo = mid + 1; else hi = mid - 1;
	}
	return -1;
}

/* 農曆月日在這一年的西曆日期（不含閏月）；找不到回傳 0 */
static int lunar_to_days(int year, int lm, int ld)
{
	int from = cal_days_from_civil(year, 1, 1), to = cal_days_from_civil(year, 12, 31);
	/* 農曆日期在西曆的大致範圍，縮小要掃的天數 */
	int lo = from + (lm - 1) * 29 - 5 + 20, hi = lo + 80;
	if (lm >= 11) { lo = from + 300; hi = to; }
	if (lo < from) lo = from;
	if (hi > to) hi = to;
	for (int d = lo; d <= hi; d++) {
		CalLunar l;
		if (cal_lunar_from_days(d, &l) && l.m == lm && l.d == ld && !l.leap) return d;
	}
	return 0;
}

typedef struct { int day; const char *name; int makeup; } Est;

/* 推算一年的假日 */
static int estimate(int y, Est *out)
{
	int n = 0;
#define ADD(dd, nm) do { int _d = (dd); if (_d) { out[n].day = _d; out[n].name = (nm); out[n].makeup = 0; n++; } } while (0)
	ADD(cal_days_from_civil(y, 1, 1), "開國紀念日");
	ADD(cal_days_from_civil(y, 2, 28), "和平紀念日");
	ADD(cal_days_from_civil(y, 4, 4), "兒童節");
	for (int d = cal_days_from_civil(y, 4, 3); d <= cal_days_from_civil(y, 4, 6); d++)
		if (cal_solar_term(d) == 6) ADD(d, "清明節");
	ADD(cal_days_from_civil(y, 5, 1), "勞動節");
	ADD(cal_days_from_civil(y, 9, 28), "孔子誕辰紀念日/教師節");
	ADD(cal_days_from_civil(y, 10, 10), "國慶日");
	if (y >= 2025) {
		ADD(cal_days_from_civil(y, 10, 25), "臺灣光復暨金門古寧頭大捷紀念日");
		ADD(cal_days_from_civil(y, 12, 25), "行憲紀念日");
	}
	int cny = lunar_to_days(y, 1, 1);
	if (cny) { ADD(cny - 1, "農曆除夕"); ADD(cny, "春節"); ADD(cny + 1, "春節"); ADD(cny + 2, "春節"); }
	ADD(lunar_to_days(y, 5, 5), "端午節");
	ADD(lunar_to_days(y, 8, 15), "中秋節");
	int base = n;
	/* 補假：星期六 → 前一天；星期日 → 後一天；已經是假日就再往旁邊找 */
	for (int i = 0; i < base; i++) {
		int wd = cal_weekday(out[i].day);
		if (wd != 6 && wd != 0) continue;
		int d = wd == 6 ? out[i].day - 1 : out[i].day + 1, step = wd == 6 ? -1 : 1;
		for (int guard = 0; guard < 10; guard++) {
			int taken = cal_weekday(d) == 0 || cal_weekday(d) == 6;
			for (int j = 0; j < n && !taken; j++) if (out[j].day == d) taken = 1;
			if (!taken) break;
			d += step;
		}
		out[n].day = d; out[n].name = "補假"; out[n].makeup = 1; n++;
	}
	return n;
}

int cal_holiday_tw(int days, CalHoliday *h)
{
	int y, m, d;
	cal_civil_from_days(days, &y, &m, &d);
	if (y >= 2017 && y <= 2027) {
		int r = row_find(y * 10000 + m * 100 + d);
		if (r < 0 || cal_holiday_rows[r].kind == 3) return 0;
		h->name = cal_holiday_rows[r].name; h->off = 1; h->makeup = cal_holiday_rows[r].kind == 2; h->est = 0;
		return 1;
	}
	static int cy; static Est cache[40]; static int cn;
	if (cy != y) { cn = estimate(y, cache); cy = y; }
	for (int i = 0; i < cn; i++)
		if (cache[i].day == days) { h->name = cache[i].name; h->off = 1; h->makeup = cache[i].makeup; h->est = 1; return 1; }
	return 0;
}

int cal_workday_makeup(int days, const char **name)
{
	int y, m, d;
	cal_civil_from_days(days, &y, &m, &d);
	int r = row_find(y * 10000 + m * 100 + d);
	if (r < 0 || cal_holiday_rows[r].kind != 3) return 0;
	if (name) *name = cal_holiday_rows[r].name;
	return 1;
}
