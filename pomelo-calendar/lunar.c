/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lunar.c — 農曆與二十四節氣：用天文演算法（Meeus《Astronomical Algorithms》第 25、49 章）算朔與太陽黃經，
 * 依傳統規則（以東八區的日期為準；冬至所在的月是十一月；兩個冬至之間有十三個月時，
 * 第一個沒有中氣的月是閏月）排出農曆。不用查表，所以沒有「表到哪一年」的限制，
 * 支援 1901～2100 年（超出回傳 0）。 */
#include "cal.h"
#include <math.h>
#include <string.h>

#define D2R (M_PI / 180.0)

static double norm360(double x) { x = fmod(x, 360.0); return x < 0 ? x + 360 : x; }

/* ΔT（TT 與 UT 的差，秒）：Espenak 的多項式，1900～2150 年 */
static double delta_t(double y)
{
	double t;
	if (y < 1920) { t = y - 1900; return -2.79 + 1.494119 * t - 0.0598939 * t * t + 0.0061966 * t * t * t - 0.000197 * t * t * t * t; }
	if (y < 1941) { t = y - 1920; return 21.20 + 0.84493 * t - 0.076100 * t * t + 0.0020936 * t * t * t; }
	if (y < 1961) { t = y - 1950; return 29.07 + 0.407 * t - t * t / 233 + t * t * t / 2547; }
	if (y < 1986) { t = y - 1975; return 45.45 + 1.067 * t - t * t / 260 - t * t * t / 718; }
	if (y < 2005) { t = y - 2000; return 63.86 + 0.3345 * t - 0.060374 * t * t + 0.0017275 * t * t * t + 0.000651814 * t * t * t * t + 0.00002373599 * pow(t, 5); }
	if (y < 2050) { t = y - 2000; return 62.92 + 0.32217 * t + 0.005589 * t * t; }
	if (y < 2150) return -20 + 32 * pow((y - 1820) / 100.0, 2) - 0.5628 * (2150 - y);
	t = (y - 1820) / 100.0;
	return -20 + 32 * t * t;
}

static double jd_year(double jd) { return 2000.0 + (jd - 2451545.0) / 365.25; }

/* k 個朔望月之後的朔（TT 的儒略日）；k = 0 是 2000-01-06 的朔 */
static double new_moon_jde(int k)
{
	double T = k / 1236.85, T2 = T * T, T3 = T2 * T, T4 = T3 * T;
	double jde = 2451550.09766 + 29.530588861 * k + 0.00015437 * T2 - 0.000000150 * T3 + 0.00000000073 * T4;
	double E = 1 - 0.002516 * T - 0.0000074 * T2;
	double M = norm360(2.5534 + 29.10535670 * k - 0.0000014 * T2 - 0.00000011 * T3) * D2R;
	double Mp = norm360(201.5643 + 385.81693528 * k + 0.0107582 * T2 + 0.00001238 * T3 - 0.000000058 * T4) * D2R;
	double F = norm360(160.7108 + 390.67050284 * k - 0.0016118 * T2 - 0.00000227 * T3 + 0.000000011 * T4) * D2R;
	double Om = norm360(124.7746 - 1.56375588 * k + 0.0020672 * T2 + 0.00000215 * T3) * D2R;
	double c = -0.40720 * sin(Mp) + 0.17241 * E * sin(M) + 0.01608 * sin(2 * Mp) + 0.01039 * sin(2 * F)
	         + 0.00739 * E * sin(Mp - M) - 0.00514 * E * sin(Mp + M) + 0.00208 * E * E * sin(2 * M)
	         - 0.00111 * sin(Mp - 2 * F) - 0.00057 * sin(Mp + 2 * F) + 0.00056 * E * sin(2 * Mp + M)
	         - 0.00042 * sin(3 * Mp) + 0.00042 * E * sin(M + 2 * F) + 0.00038 * E * sin(M - 2 * F)
	         - 0.00024 * E * sin(2 * Mp - M) - 0.00017 * sin(Om) - 0.00007 * sin(Mp + 2 * M)
	         + 0.00004 * sin(2 * Mp - 2 * F) + 0.00004 * sin(3 * M) + 0.00003 * sin(Mp + M - 2 * F)
	         + 0.00003 * sin(2 * Mp + 2 * F) - 0.00003 * sin(Mp + M + 2 * F) + 0.00003 * sin(Mp - M + 2 * F)
	         - 0.00002 * sin(Mp - M - 2 * F) - 0.00002 * sin(3 * Mp + M) + 0.00002 * sin(4 * Mp);
	static const double A0[14] = { 299.77, 251.88, 251.83, 349.42, 84.66, 141.74, 207.14, 154.84, 34.52, 207.19, 291.34, 161.72, 239.56, 331.55 };
	static const double A1[14] = { 0.107408, 0.016321, 26.651886, 36.412478, 18.206239, 53.303771, 2.453732, 7.306860, 27.261239, 0.121824, 1.844379, 24.198154, 25.513099, 3.592518 };
	static const double AC[14] = { 0.000325, 0.000165, 0.000164, 0.000126, 0.00011, 0.000062, 0.00006, 0.000056, 0.000047, 0.000042, 0.00004, 0.000037, 0.000035, 0.000023 };
	double a = 0;
	for (int i = 0; i < 14; i++) {
		double arg = A0[i] + A1[i] * k;
		if (i == 0) arg -= 0.009173 * T2;
		a += AC[i] * sin(norm360(arg) * D2R);
	}
	return jde + c + a;
}

double cal_new_moon_jd(int k) { double j = new_moon_jde(k); return j - delta_t(jd_year(j)) / 86400.0; }

/* 太陽視黃經（度），jde 是 TT 的儒略日 */
static double sun_lon(double jde)
{
	double T = (jde - 2451545.0) / 36525.0, T2 = T * T;
	double L0 = 280.46646 + 36000.76983 * T + 0.0003032 * T2;
	double M = (357.52911 + 35999.05029 * T - 0.0001537 * T2) * D2R;
	double C = (1.914602 - 0.004817 * T - 0.000014 * T2) * sin(M) + (0.019993 - 0.000101 * T) * sin(2 * M) + 0.000289 * sin(3 * M);
	double lon = L0 + C;
	double Om = (125.04 - 1934.136 * T) * D2R;
	lon = lon - 0.00569 - 0.00478 * sin(Om);
	/* 行星與月球的攝動（Meeus 第 25 章的修正項） */
	lon += 0.00134 * cos((153.23 + 22518.7541 * T) * D2R) + 0.00154 * cos((216.57 + 45037.5082 * T) * D2R)
	     + 0.00200 * cos((312.69 + 32964.3577 * T) * D2R) + 0.00179 * sin((350.74 + 445267.1142 * T - 0.00144 * T2) * D2R)
	     + 0.00178 * sin((231.19 + 20.20 * T) * D2R);
	return norm360(lon);
}

/* term：0 = 小寒（285°）… 23 = 冬至（270°）；回傳 UT 的儒略日 */
double cal_solar_term_jd(int year, int term)
{
	double target = norm360(285.0 + 15.0 * term);
	double jd = 2451545.0 + (cal_days_from_civil(year, 1, 5) - 10957) + 0.5 + term * 15.2184;
	for (int i = 0; i < 8; i++) {
		double jde = jd + delta_t(jd_year(jd)) / 86400.0;
		double diff = target - sun_lon(jde);
		while (diff > 180) diff -= 360;
		while (diff < -180) diff += 360;
		jd += diff / 0.9856474;
		if (fabs(diff) < 1e-7) break;
	}
	return jd;
}

static int jd_to_day8(double jd_ut)   /* 東八區的日期（天數） */
{
	return (int)floor(jd_ut + 8.0 / 24 - 2440587.5);
}

/* ---------------------------------------------------------------- 一個農曆年的結構 */

typedef struct {
	int year;                    /* 這一段的結尾冬至所在的西曆年 yy */
	int nm[15];                  /* 朔日（天數）：nm[0] 是前一個十一月的朔日 */
	int nmonths;                 /* 12 或 13 */
	int leap;                    /* 閏月是第幾個（nm 的索引），-1 = 沒有 */
	int terms[24];               /* 該西曆年的 24 節氣日期 */
} Seg;

static Seg segs[8];
static int seg_year[8], seg_n;

static int zhongqi_in(int yy, int lo, int hi)
{
	/* [lo, hi) 內有沒有中氣（大寒 = 1、雨水 = 3 … 冬至 = 23，奇數索引）：檢查 yy-1、yy、yy+1 三年 */
	for (int y = yy - 1; y <= yy + 1; y++)
		for (int t = 1; t < 24; t += 2) {
			int d = jd_to_day8(cal_solar_term_jd(y, t));
			if (d >= lo && d < hi) return 1;
		}
	return 0;
}

static int month11_index(int yy, int *wsday, int *kk)
{
	int ws = jd_to_day8(cal_solar_term_jd(yy, 23));
	*wsday = ws;
	double jd = 2440587.5 + ws;
	int k = (int)floor((jd - 2451550.09766) / 29.530588861) - 1;
	for (int i = 0; i < 4; i++) {
		int d0 = jd_to_day8(cal_new_moon_jd(k + i)), d1 = jd_to_day8(cal_new_moon_jd(k + i + 1));
		if (d0 <= ws && ws < d1) { *kk = k + i; return d0; }
	}
	*kk = k; return ws;
}

static Seg *get_seg(int yy)
{
	for (int i = 0; i < seg_n; i++) if (seg_year[i] == yy) return &segs[i];
	Seg s;
	memset(&s, 0, sizeof s);
	int ws0, ws1, ka, kb;
	int a = month11_index(yy - 1, &ws0, &ka), b = month11_index(yy, &ws1, &kb);
	(void)a; (void)b;
	s.year = yy;
	s.nmonths = kb - ka;
	for (int i = 0; i <= s.nmonths && i < 15; i++) s.nm[i] = jd_to_day8(cal_new_moon_jd(ka + i));
	s.leap = -1;
	if (s.nmonths == 13)
		for (int i = 1; i < 13; i++)
			if (!zhongqi_in(yy, s.nm[i], s.nm[i + 1])) { s.leap = i; break; }
	for (int t = 0; t < 24; t++) s.terms[t] = jd_to_day8(cal_solar_term_jd(yy, t));
	int slot = seg_n < 8 ? seg_n++ : (int)(yy & 7);
	segs[slot] = s;
	seg_year[slot] = yy;
	return &segs[slot];
}

int cal_lunar_from_days(int days, CalLunar *out)
{
	int y, m, d;
	cal_civil_from_days(days, &y, &m, &d);
	if (y < 1901 || y > 2100) return 0;
	int ws, k;
	month11_index(y, &ws, &k);
	/* 今年冬至所在月的朔日；今天在它之後就屬於下一段 */
	int start11 = jd_to_day8(cal_new_moon_jd(k));
	int yy = days >= start11 ? y + 1 : y;
	if (yy > 2101) return 0;
	Seg *s = get_seg(yy);
	int j = -1;
	for (int i = 0; i < s->nmonths; i++) if (s->nm[i] <= days && days < s->nm[i + 1]) { j = i; break; }
	if (j < 0) return 0;
	int num = 11, leap = 0;
	for (int i = 1; i <= j; i++) {
		if (i == s->leap) { leap = 1; continue; }
		leap = 0;
		num = num % 12 + 1;
	}
	if (j == 0) leap = 0;
	out->m = num;
	out->leap = leap && j == s->leap;
	out->d = days - s->nm[j] + 1;
	out->y = num >= 11 ? yy - 1 : yy;
	return 1;
}

const char *cal_lunar_day_name(int d)
{
	static const char *n[] = { "", "初一", "初二", "初三", "初四", "初五", "初六", "初七", "初八", "初九", "初十", "十一", "十二", "十三", "十四",
	                           "十五", "十六", "十七", "十八", "十九", "二十", "廿一", "廿二", "廿三", "廿四", "廿五", "廿六", "廿七", "廿八", "廿九", "三十" };
	return d >= 1 && d <= 30 ? n[d] : "";
}

const char *cal_lunar_month_name(int m, int leap)
{
	static const char *n[] = { "", "正月", "二月", "三月", "四月", "五月", "六月", "七月", "八月", "九月", "十月", "冬月", "臘月" };
	static const char *l[] = { "", "閏正月", "閏二月", "閏三月", "閏四月", "閏五月", "閏六月", "閏七月", "閏八月", "閏九月", "閏十月", "閏冬月", "閏臘月" };
	if (m < 1 || m > 12) return "";
	return leap ? l[m] : n[m];
}

static const char *term_names[24] = { "小寒", "大寒", "立春", "雨水", "驚蟄", "春分", "清明", "穀雨", "立夏", "小滿", "芒種", "夏至",
                                      "小暑", "大暑", "立秋", "處暑", "白露", "秋分", "寒露", "霜降", "立冬", "小雪", "大雪", "冬至" };
const char *cal_solar_term_name(int t) { return t >= 0 && t < 24 ? term_names[t] : ""; }

int cal_solar_term(int days)
{
	int y, m, d;
	cal_civil_from_days(days, &y, &m, &d);
	if (y < 1901 || y > 2100) return -1;
	static int cache_year, cache[24];
	if (cache_year != y) {
		for (int t = 0; t < 24; t++) cache[t] = jd_to_day8(cal_solar_term_jd(y, t));
		cache_year = y;
	}
	for (int t = 0; t < 24; t++) if (cache[t] == days) return t;
	return -1;
}
