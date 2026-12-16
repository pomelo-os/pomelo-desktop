/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cal.c — 日期與時區、行程資料、重複規則展開、提醒時間 */
#define _GNU_SOURCE
#include "cal.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>

char *cal_strdup(const char *s) { return s ? strdup(s) : NULL; }

/* ---------------------------------------------------------------- 日期 */

int cal_days_from_civil(int y, int m, int d)
{
	y -= m <= 2;
	int era = (y >= 0 ? y : y - 399) / 400;
	unsigned yoe = (unsigned)(y - era * 400);
	unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + (int)doe - 719468;
}

void cal_civil_from_days(int z, int *y, int *m, int *d)
{
	z += 719468;
	int era = (z >= 0 ? z : z - 146096) / 146097;
	unsigned doe = (unsigned)(z - era * 146097);
	unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int yy = (int)yoe + era * 400;
	unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	unsigned mp = (5 * doy + 2) / 153;
	unsigned dd = doy - (153 * mp + 2) / 5 + 1;
	unsigned mm = mp < 10 ? mp + 3 : mp - 9;
	*y = yy + (mm <= 2); *m = (int)mm; *d = (int)dd;
}

int cal_weekday(int days) { int w = (days + 4) % 7; return w < 0 ? w + 7 : w; }

int cal_days_in_month(int y, int m)
{
	static const int dm[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
	return dm[m - 1];
}

int cal_iso_week(int days, int *iso_year)
{
	int wd = (cal_weekday(days) + 6) % 7;          /* 週一 = 0 */
	int thu = days - wd + 3;                       /* 這週的週四決定年份 */
	int y, m, d;
	cal_civil_from_days(thu, &y, &m, &d);
	if (iso_year) *iso_year = y;
	return (thu - cal_days_from_civil(y, 1, 1)) / 7 + 1;
}

/* ---------------------------------------------------------------- 時區 */

static char *tz_orig;
static int tz_inited;
static struct { char id[96]; int off; } tzdefs[64];
static int ntzdefs;
static char tz_sys[96];
static int tz_sys_done;

static const struct { const char *win, *iana; } winmap[] = {
	{ "Taipei Standard Time", "Asia/Taipei" }, { "China Standard Time", "Asia/Shanghai" },
	{ "Tokyo Standard Time", "Asia/Tokyo" }, { "Korea Standard Time", "Asia/Seoul" },
	{ "Singapore Standard Time", "Asia/Singapore" }, { "India Standard Time", "Asia/Kolkata" },
	{ "Eastern Standard Time", "America/New_York" }, { "Central Standard Time", "America/Chicago" },
	{ "Mountain Standard Time", "America/Denver" }, { "Pacific Standard Time", "America/Los_Angeles" },
	{ "GMT Standard Time", "Europe/London" }, { "W. Europe Standard Time", "Europe/Berlin" },
	{ "Central Europe Standard Time", "Europe/Budapest" }, { "Romance Standard Time", "Europe/Paris" },
	{ "Russian Standard Time", "Europe/Moscow" }, { "AUS Eastern Standard Time", "Australia/Sydney" },
	{ "UTC", "UTC" }, { "Greenwich Standard Time", "Atlantic/Reykjavik" },
	{ "SE Asia Standard Time", "Asia/Bangkok" }, { "Hong Kong Standard Time", "Asia/Hong_Kong" },
	{ "China Standard Time ", "Asia/Shanghai" },
};

static void tz_init(void)
{
	if (tz_inited) return;
	tz_inited = 1;
	const char *t = getenv("TZ");
	tz_orig = t ? strdup(t) : NULL;
}

static int zone_file_exists_uncached(const char *id);
static int zone_file_exists(const char *id)
{
	/* 只快取「存在」的結果（匯入大行事曆時每個行程都會問一次，每次 stat 很浪費）；不存在的照舊每次查 */
	static char known[16][64];
	static int nknown, nextk;
	for (int i = 0; i < nknown; i++) if (!strcmp(known[i], id)) return 1;
	if (zone_file_exists_uncached(id)) {
		if (strlen(id) < sizeof known[0]) {
			snprintf(known[nextk], sizeof known[0], "%s", id);
			nextk = (nextk + 1) % 16;
			if (nknown < 16) nknown++;
		}
		return 1;
	}
	return 0;
}

static int zone_file_exists_uncached(const char *id)
{
	if (!*id || strstr(id, "..") || id[0] == '/') return 0;
	const char *dir = getenv("TZDIR");
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/%s", dir && *dir ? dir : "/usr/share/zoneinfo", id);
	struct stat st;
	return !stat(p, &st) && S_ISREG(st.st_mode);
}

/* 解出要放進 TZ 環境變數的字串；0 = 用系統時區 */
static int tz_resolve(const char *tzid, char *out, size_t n)
{
	if (!tzid || !*tzid) return 0;
	if (!strcmp(tzid, "UTC") || !strcmp(tzid, "Z") || !strcmp(tzid, "GMT")) { snprintf(out, n, "UTC0"); return 1; }
	if (zone_file_exists(tzid)) { snprintf(out, n, "%s", tzid); return 1; }
	for (unsigned i = 0; i < sizeof winmap / sizeof *winmap; i++)
		if (!strcasecmp(tzid, winmap[i].win) && (zone_file_exists(winmap[i].iana) || !strcmp(winmap[i].iana, "UTC"))) {
			snprintf(out, n, "%s", !strcmp(winmap[i].iana, "UTC") ? "UTC0" : winmap[i].iana);
			return 1;
		}
	for (int i = 0; i < ntzdefs; i++)
		if (!strcmp(tzdefs[i].id, tzid)) {
			int o = tzdefs[i].off, a = o < 0 ? -o : o;
			snprintf(out, n, "UTC%c%02d:%02d:%02d", o >= 0 ? '-' : '+', a / 3600, a / 60 % 60, a % 60);
			return 1;
		}
	return 0;
}

int cal_tz_known(const char *tzid)
{
	char b[160];
	return !tzid || !*tzid || tz_resolve(tzid, b, sizeof b);
}

void cal_tz_define(const char *tzid, int off)
{
	for (int i = 0; i < ntzdefs; i++)
		if (!strcmp(tzdefs[i].id, tzid)) { tzdefs[i].off = off; return; }
	if (ntzdefs < 64) { snprintf(tzdefs[ntzdefs].id, sizeof tzdefs[0].id, "%s", tzid); tzdefs[ntzdefs++].off = off; }
}

const char *cal_tz_system(void)
{
	if (tz_sys_done) return tz_sys;
	tz_sys_done = 1;
	tz_init();
	const char *t = tz_orig;
	if (t && *t) {
		if (*t == ':') t++;
		snprintf(tz_sys, sizeof tz_sys, "%s", t);
		if (zone_file_exists(tz_sys)) return tz_sys;
		tz_sys[0] = 0;
		return tz_sys;
	}
	char link[PATH_MAX];
	ssize_t r = readlink("/etc/localtime", link, sizeof link - 1);
	if (r > 0) {
		link[r] = 0;
		const char *z = strstr(link, "zoneinfo/");
		if (z) { snprintf(tz_sys, sizeof tz_sys, "%s", z + 9); return tz_sys; }
	}
	FILE *f = fopen("/etc/timezone", "r");
	if (f) {
		if (fgets(tz_sys, sizeof tz_sys, f)) tz_sys[strcspn(tz_sys, "\r\n")] = 0;
		fclose(f);
	}
	return tz_sys;
}

static void tz_enter(const char *posix) { tz_init(); setenv("TZ", posix, 1); tzset(); }
static void tz_leave(void)
{
	if (tz_orig) setenv("TZ", tz_orig, 1); else unsetenv("TZ");
	tzset();
}

/* 這個名稱就是系統時區（不用切換） */
static int tz_is_system(const char *tzid, const char *posix)
{
	const char *s = cal_tz_system();
	return *s && !strcmp(s, posix) && !strcmp(tzid, posix);
}

time_t cal_tz_make(const char *tzid, int y, int mo, int d, int h, int mi, int s)
{
	/* 先正規化日期（月份或日數溢出由呼叫者保證不會，這裡仍用 days 計算避免 tm 年份限制） */
	char posix[160];
	struct tm tm = { .tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d, .tm_hour = h, .tm_min = mi, .tm_sec = s, .tm_isdst = -1 };
	if (!tzid || !*tzid || !tz_resolve(tzid, posix, sizeof posix) || tz_is_system(tzid, posix)) {
		tz_init();
		return mktime(&tm);
	}
	/* UTC 不必切換 TZ：每個行程的 DTSTAMP 都是 UTC，setenv＋tzset 會每次重讀 /etc/localtime（載入 5000 筆時佔 2/3 時間） */
	if (!strcmp(posix, "UTC0")) return timegm(&tm);
	tz_enter(posix);
	time_t t = mktime(&tm);
	tz_leave();
	return t;
}

void cal_tz_break(const char *tzid, time_t t, struct tm *tm)
{
	char posix[160];
	if (!tzid || !*tzid || !tz_resolve(tzid, posix, sizeof posix) || tz_is_system(tzid, posix)) {
		tz_init();
		localtime_r(&t, tm);
		return;
	}
	tz_enter(posix);
	localtime_r(&t, tm);
	tz_leave();
}

int cal_tz_offset(const char *tzid, time_t t)
{
	struct tm tm;
	cal_tz_break(tzid, t, &tm);
	return (int)tm.tm_gmtoff;
}

time_t cal_local_midnight(int days)
{
	int y, m, d;
	cal_civil_from_days(days, &y, &m, &d);
	return cal_tz_make(NULL, y, m, d, 0, 0, 0);
}

int cal_local_day(time_t t)
{
	struct tm tm;
	localtime_r(&t, &tm);
	return cal_days_from_civil(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

/* ---------------------------------------------------------------- 行程 */

CalEvent *cal_ev_new(void) { return calloc(1, sizeof(CalEvent)); }

void cal_ev_set(char **f, const char *v)
{
	free(*f);
	*f = v && *v ? strdup(v) : NULL;
}

static void ev_clear_ovr(CalEvent *e) { free(e->ovr); e->ovr = NULL; e->novr = 0; }

void cal_ev_free(CalEvent *e)
{
	if (!e) return;
	free(e->uid); free(e->summary); free(e->location); free(e->desc); free(e->tzid); free(e->rrule); free(e->extra);
	for (int i = 0; i < e->natt; i++) free(e->att[i]);
	free(e->att); free(e->ex);
	for (int i = 0; i < e->nal; i++) free(e->al[i].desc);
	free(e->al);
	ev_clear_ovr(e);
	free(e);
}

CalEvent *cal_ev_dup(const CalEvent *s)
{
	CalEvent *e = malloc(sizeof *e);
	*e = *s;
	e->uid = cal_strdup(s->uid); e->summary = cal_strdup(s->summary); e->location = cal_strdup(s->location);
	e->desc = cal_strdup(s->desc); e->tzid = cal_strdup(s->tzid); e->rrule = cal_strdup(s->rrule); e->extra = cal_strdup(s->extra);
	e->att = s->natt ? malloc(sizeof(char *) * s->natt) : NULL;
	for (int i = 0; i < s->natt; i++) e->att[i] = strdup(s->att[i]);
	e->ex = s->nex ? malloc(sizeof(time_t) * s->nex) : NULL;
	if (s->nex) memcpy(e->ex, s->ex, sizeof(time_t) * s->nex);
	e->al = s->nal ? malloc(sizeof(CalAlarm) * s->nal) : NULL;
	for (int i = 0; i < s->nal; i++) { e->al[i] = s->al[i]; e->al[i].desc = cal_strdup(s->al[i].desc); }
	e->ovr = NULL; e->novr = 0;
	return e;
}

void cal_ev_add_alarm(CalEvent *e, int secs)
{
	e->al = realloc(e->al, sizeof(CalAlarm) * (e->nal + 1));
	e->al[e->nal] = (CalAlarm){ .secs_before = secs };
	e->nal++;
}

void cal_ev_add_att(CalEvent *e, const char *s)
{
	e->att = realloc(e->att, sizeof(char *) * (e->natt + 1));
	e->att[e->natt++] = strdup(s);
}

void cal_ev_add_ex(CalEvent *e, time_t t)
{
	for (int i = 0; i < e->nex; i++) if (e->ex[i] == t) return;
	e->ex = realloc(e->ex, sizeof(time_t) * (e->nex + 1));
	e->ex[e->nex++] = t;
}

void cal_ev_set_allday(CalEvent *e, int sday, int eday)
{
	if (eday <= sday) eday = sday + 1;
	e->allday = 1; e->floating = 1;
	e->sday = sday; e->eday = eday;
	e->start = cal_local_midnight(sday);
	e->end = cal_local_midnight(eday);
	free(e->tzid); e->tzid = NULL;
}

void cal_ev_set_times(CalEvent *e, const char *tzid, time_t s, time_t t)
{
	e->allday = 0;
	e->start = s; e->end = t < s ? s : t;
	cal_ev_set(&e->tzid, tzid && *tzid ? tzid : NULL);
	e->floating = !e->tzid;
}

void cal_ev_gen_uid(CalEvent *e)
{
	static unsigned seq;
	unsigned char r[8] = { 0 };
	FILE *f = fopen("/dev/urandom", "r");
	if (f) { if (fread(r, 1, 8, f) != 8) memset(r, 0, 8); fclose(f); }
	char h[200], host[64] = "pomelo";
	gethostname(host, sizeof host - 1);
	snprintf(h, sizeof h, "%08lx-%02x%02x-%02x%02x-%02x%02x%02x%02x-%04x@%s", (unsigned long)time(NULL), r[0], r[1], r[2], r[3],
	         r[4], r[5], r[6], r[7], seq++ & 0xffff, host);
	cal_ev_set(&e->uid, h);
}

/* ---------------------------------------------------------------- 重複規則 */

static int wd_code(const char *s)
{
	static const char *n[] = { "SU", "MO", "TU", "WE", "TH", "FR", "SA" };
	for (int i = 0; i < 7; i++) if (!strncasecmp(s, n[i], 2)) return i;
	return -1;
}

static int parse_until(const char *v, const char *tzid, time_t *x)
{
	int y, mo, d, h = 0, mi = 0, s = 0;
	char z = 0;
	int n = sscanf(v, "%4d%2d%2d", &y, &mo, &d);
	if (n != 3) return 0;
	if (v[8] == 'T' || v[8] == 't') {
		if (sscanf(v + 9, "%2d%2d%2d", &h, &mi, &s) < 2) return 0;
		z = v[strcspn(v, "Zz")];
		if (z) *x = cal_tz_make("UTC", y, mo, d, h, mi, s) + 1;
		else *x = cal_tz_make(tzid, y, mo, d, h, mi, s) + 1;
	} else {
		/* 那一天整天都算：用隔天 00:00 當排他界線 */
		int nd = cal_days_from_civil(y, mo, d) + 1, ny, nm, nd2;
		cal_civil_from_days(nd, &ny, &nm, &nd2);
		*x = cal_tz_make(tzid, ny, nm, nd2, 0, 0, 0);
	}
	return 1;
}

int cal_rule_parse(const char *s, const char *tzid, CalRule *r)
{
	memset(r, 0, sizeof *r);
	r->interval = 1;
	if (!s) return 0;
	char *buf = strdup(s), *save = NULL;
	for (char *tok = strtok_r(buf, ";", &save); tok; tok = strtok_r(NULL, ";", &save)) {
		char *eq = strchr(tok, '=');
		if (!eq) continue;
		*eq = 0;
		char *k = tok, *v = eq + 1;
		if (!strcasecmp(k, "FREQ")) {
			r->freq = !strcasecmp(v, "DAILY") ? 1 : !strcasecmp(v, "WEEKLY") ? 2 : !strcasecmp(v, "MONTHLY") ? 3 :
			          !strcasecmp(v, "YEARLY") ? 4 : -1;
			if (r->freq < 0) { r->freq = 0; r->unsupported = 1; }
		} else if (!strcasecmp(k, "INTERVAL")) { r->interval = atoi(v); if (r->interval < 1) r->interval = 1; }
		else if (!strcasecmp(k, "COUNT")) r->count = atoi(v);
		else if (!strcasecmp(k, "UNTIL")) { if (!parse_until(v, tzid, &r->until_x)) r->until_x = 0; }
		else if (!strcasecmp(k, "WKST")) { int w = wd_code(v); r->wkst = w < 0 ? 1 : w; }
		else if (!strcasecmp(k, "BYDAY")) {
			char *sv2 = NULL;
			for (char *p = strtok_r(v, ",", &sv2); p && r->nbyday < 64; p = strtok_r(NULL, ",", &sv2)) {
				int nth = 0;
				char *q = p;
				if (*q == '+' || *q == '-' || isdigit((unsigned char)*q)) { nth = (int)strtol(q, &q, 10); }
				int w = wd_code(q);
				if (w < 0) continue;
				r->byday[r->nbyday].wd = w; r->byday[r->nbyday++].nth = nth;
			}
		} else if (!strcasecmp(k, "BYMONTHDAY")) {
			char *sv2 = NULL;
			for (char *p = strtok_r(v, ",", &sv2); p && r->nbymd < 40; p = strtok_r(NULL, ",", &sv2)) {
				int d = atoi(p);
				if (d) r->bymd[r->nbymd++] = d;
			}
		} else if (!strcasecmp(k, "BYMONTH")) {
			char *sv2 = NULL;
			for (char *p = strtok_r(v, ",", &sv2); p && r->nbymon < 12; p = strtok_r(NULL, ",", &sv2)) {
				int m = atoi(p);
				if (m >= 1 && m <= 12) r->bymon[r->nbymon++] = m;
			}
		} else if (!strcasecmp(k, "BYSETPOS")) {
			char *sv2 = NULL;
			for (char *p = strtok_r(v, ",", &sv2); p && r->nbysp < 12; p = strtok_r(NULL, ",", &sv2)) {
				int d = atoi(p);
				if (d) r->bysp[r->nbysp++] = d;
			}
		} else if (!strcasecmp(k, "BYHOUR") || !strcasecmp(k, "BYMINUTE") || !strcasecmp(k, "BYSECOND") ||
		           !strcasecmp(k, "BYYEARDAY") || !strcasecmp(k, "BYWEEKNO")) r->unsupported = 1;
	}
	free(buf);
	if (!r->nbyday && !r->nbymd && !r->nbymon) { /* 沒有 BY 規則 */ }
	if (r->wkst == 0 && !strstr(s, "WKST=SU")) r->wkst = 1;   /* 預設週一 */
	return r->freq != 0;
}

char *cal_rule_make(int freq, int interval, int wds, int count, time_t until_x, int until_day, int monthly_by_weekday, int sday)
{
	static const char *f[] = { "", "DAILY", "WEEKLY", "MONTHLY", "YEARLY" };
	static const char *wn[] = { "SU", "MO", "TU", "WE", "TH", "FR", "SA" };
	char b[400];
	int n = snprintf(b, sizeof b, "FREQ=%s", f[freq]);
	if (interval > 1) n += snprintf(b + n, sizeof b - n, ";INTERVAL=%d", interval);
	if (freq == 2 && wds) {
		n += snprintf(b + n, sizeof b - n, ";BYDAY=");
		int first = 1;
		for (int i = 0; i < 7; i++) {
			int w = (i + 1) % 7;   /* 週一開始排 */
			if (wds & (1 << w)) { n += snprintf(b + n, sizeof b - n, "%s%s", first ? "" : ",", wn[w]); first = 0; }
		}
	}
	if (freq == 3 && monthly_by_weekday) {
		int y, m, d;
		cal_civil_from_days(sday, &y, &m, &d);
		int nth = (d - 1) / 7 + 1;
		if (nth == 5) nth = -1;
		n += snprintf(b + n, sizeof b - n, ";BYDAY=%d%s", nth, wn[cal_weekday(sday)]);
	}
	if (until_day) {
		int y, m, d;
		cal_civil_from_days(until_day, &y, &m, &d);
		n += snprintf(b + n, sizeof b - n, ";UNTIL=%04d%02d%02d", y, m, d);
	} else if (until_x) {   /* 有時間的行程：UNTIL 用 UTC 時刻 */
		struct tm tm;
		gmtime_r(&until_x, &tm);
		n += snprintf(b + n, sizeof b - n, ";UNTIL=%04d%02d%02dT%02d%02d%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
	} else if (count > 0) n += snprintf(b + n, sizeof b - n, ";COUNT=%d", count);
	return strdup(b);
}

/* ---- 展開 ---- */

static int in_mon(const CalRule *r, int m)
{
	if (!r->nbymon) return 1;
	for (int i = 0; i < r->nbymon; i++) if (r->bymon[i] == m) return 1;
	return 0;
}

static int byday_ok(const CalRule *r, int wd, int d, int dim, int use_nth)
{
	if (!r->nbyday) return 1;
	for (int i = 0; i < r->nbyday; i++) {
		if (r->byday[i].wd != wd) continue;
		int nth = r->byday[i].nth;
		if (!use_nth || nth == 0) return 1;
		if (nth > 0 && (d - 1) / 7 + 1 == nth) return 1;
		if (nth < 0 && (dim - d) / 7 + 1 == -nth) return 1;
	}
	return 0;
}

static int bymd_ok(const CalRule *r, int d, int dim)
{
	if (!r->nbymd) return 1;
	for (int i = 0; i < r->nbymd; i++) {
		int v = r->bymd[i];
		if (v > 0 ? v == d : dim + 1 + v == d) return 1;
	}
	return 0;
}

static int cmp_int(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

/* 某年某月的候選日（天數）。def_day：沒有 BYDAY／BYMONTHDAY 時用的日期 */
static int month_cands(const CalRule *r, int y, int m, int def_day, int *out, int max)
{
	int n = 0, dim = cal_days_in_month(y, m), first = cal_days_from_civil(y, m, 1);
	for (int d = 1; d <= dim && n < max; d++) {
		int wd = cal_weekday(first + d - 1), ok;
		if (r->nbymd) ok = bymd_ok(r, d, dim) && byday_ok(r, wd, d, dim, 0);
		else if (r->nbyday) ok = byday_ok(r, wd, d, dim, 1);
		else ok = d == def_day;
		if (ok) out[n++] = first + d - 1;
	}
	return n;
}

typedef struct { int y, m, d, sdays, hh, mi, ss; const char *tz; int dur_days; time_t dur; int allday; } Start;

/* 第 k 期的候選日；pstart 回傳這一期的起始日（判斷是否已超過範圍） */
static int period_cands(const CalRule *r, const Start *st, long k, int *out, int max, int *pstart)
{
	int n = 0;
	long iv = r->interval;
	switch (r->freq) {
	case 1: {
		int day = (int)(st->sdays + k * iv);
		*pstart = day;
		int y, m, d;
		cal_civil_from_days(day, &y, &m, &d);
		int dim = cal_days_in_month(y, m);
		if (in_mon(r, m) && bymd_ok(r, d, dim) && byday_ok(r, cal_weekday(day), d, dim, 0)) out[n++] = day;
		break;
	}
	case 2: {
		int back = (cal_weekday(st->sdays) - r->wkst + 7) % 7;
		int ws = (int)(st->sdays - back + k * iv * 7);
		*pstart = ws;
		for (int i = 0; i < 7 && n < max; i++) {
			int day = ws + i, y, m, d;
			cal_civil_from_days(day, &y, &m, &d);
			int wd = cal_weekday(day);
			int ok = r->nbyday ? byday_ok(r, wd, d, cal_days_in_month(y, m), 0) : wd == cal_weekday(st->sdays);
			if (ok && in_mon(r, m) && bymd_ok(r, d, cal_days_in_month(y, m))) out[n++] = day;
		}
		break;
	}
	case 3: {
		long mo = (long)st->y * 12 + (st->m - 1) + k * iv;
		int y = (int)(mo / 12), m = (int)(mo % 12) + 1;
		*pstart = cal_days_from_civil(y, m, 1);
		if (in_mon(r, m)) n = month_cands(r, y, m, st->d, out, max);
		break;
	}
	case 4: {
		int y = (int)(st->y + k * iv);
		*pstart = cal_days_from_civil(y, 1, 1);
		if (r->nbyday && !r->nbymon && !r->nbymd) {   /* 整年的第幾個星期幾 */
			int ylen = cal_days_from_civil(y + 1, 1, 1) - *pstart;
			for (int i = 0; i < ylen && n < max; i++) {
				int wd = cal_weekday(*pstart + i);
				for (int j = 0; j < r->nbyday; j++) {
					if (r->byday[j].wd != wd) continue;
					int nth = r->byday[j].nth;
					if (nth == 0 || (nth > 0 && i / 7 + 1 == nth) || (nth < 0 && (ylen - 1 - i) / 7 + 1 == -nth)) { out[n++] = *pstart + i; break; }
				}
			}
		} else {
			int months[12], nm = 0;
			if (r->nbymon) { for (int i = 0; i < r->nbymon; i++) months[nm++] = r->bymon[i]; }
			else months[nm++] = st->m;
			for (int i = 0; i < nm; i++) {
				int tmp[40];
				int c = month_cands(r, y, months[i], st->d, tmp, 40);
				for (int j = 0; j < c && n < max; j++) out[n++] = tmp[j];
			}
		}
		break;
	}
	}
	qsort(out, n, sizeof(int), cmp_int);
	/* 重複的日子（BYMONTH 多個）去掉 */
	int w = 0;
	for (int i = 0; i < n; i++) if (!w || out[w - 1] != out[i]) out[w++] = out[i];
	n = w;
	if (r->nbysp && n) {
		int sel[400], ns = 0;
		for (int i = 0; i < r->nbysp; i++) {
			int p = r->bysp[i], idx = p > 0 ? p - 1 : n + p;
			if (idx >= 0 && idx < n) sel[ns++] = out[idx];
		}
		qsort(sel, ns, sizeof(int), cmp_int);
		memcpy(out, sel, sizeof(int) * ns);
		n = ns;
	}
	return n;
}

void cal_list_free(CalInstList *l) { free(l->v); l->v = NULL; l->n = l->cap = 0; }

static void list_add(CalInstList *l, const CalInst *in)
{
	if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 64; l->v = realloc(l->v, sizeof(CalInst) * l->cap); }
	l->v[l->n++] = *in;
}

static int cancelled(const CalEvent *e) { return e->extra && strstr(e->extra, "STATUS:CANCELLED"); }

static int overlaps(time_t s, time_t t, time_t from, time_t to)
{
	if (s == t) return s >= from && s < to;
	return s < to && t > from;
}

static void expand_single(const CalEvent *e, time_t from, time_t to, CalInstList *out)
{
	if (!overlaps(e->start, e->end, from, to)) return;
	CalInst in = { .e = (CalEvent *)e, .s = e->start, .t = e->end, .sday = e->sday, .eday = e->eday };
	list_add(out, &in);
}

void cal_expand(const CalEvent *e, time_t from, time_t to, CalInstList *out)
{
	if (cancelled(e)) return;
	CalRule r;
	if (e->has_recurid || !e->rrule || !cal_rule_parse(e->rrule, e->tzid, &r)) { expand_single(e, from, to, out); return; }
	Start st = { .allday = e->allday, .tz = e->tzid };
	if (e->allday) {
		st.sdays = e->sday; st.dur_days = e->eday - e->sday;
		cal_civil_from_days(st.sdays, &st.y, &st.m, &st.d);
	} else {
		struct tm tm;
		cal_tz_break(e->tzid, e->start, &tm);
		st.y = tm.tm_year + 1900; st.m = tm.tm_mon + 1; st.d = tm.tm_mday;
		st.hh = tm.tm_hour; st.mi = tm.tm_min; st.ss = tm.tm_sec;
		st.sdays = cal_days_from_civil(st.y, st.m, st.d);
		st.dur = e->end - e->start;
	}
	if (to <= e->start) return;
	time_t lo = from - (e->allday ? (time_t)st.dur_days * 86400 : st.dur) - 2 * 86400;
	struct tm lt;
	cal_tz_break(e->allday ? NULL : e->tzid, lo, &lt);
	int lo_days = cal_days_from_civil(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
	long k0 = 0;
	if (r.count == 0 && lo_days > st.sdays) {
		switch (r.freq) {
		case 1: k0 = (lo_days - st.sdays) / r.interval - 1; break;
		case 2: k0 = (lo_days - st.sdays) / (7L * r.interval) - 1; break;
		case 3: k0 = (((long)(lt.tm_year + 1900) * 12 + lt.tm_mon) - ((long)st.y * 12 + st.m - 1)) / r.interval - 1; break;
		case 4: k0 = (long)((lt.tm_year + 1900) - st.y) / r.interval - 1; break;
		}
		if (k0 < 0) k0 = 0;
	}
	int to_day_guess = (int)(to / 86400) + 3;
	long produced = 0;
	if (r.count > 0) k0 = 0;
	for (long k = k0, guard = 0; guard < 300000; k++, guard++) {
		int cand[400], ps = 0;
		int nc = period_cands(&r, &st, k, cand, 400, &ps);
		if (ps > to_day_guess) break;
		for (int i = 0; i < nc; i++) {
			if (cand[i] < st.sdays) continue;
			time_t s, t;
			int y, m, d;
			cal_civil_from_days(cand[i], &y, &m, &d);
			if (e->allday) {
				s = cal_local_midnight(cand[i]);
				t = cal_local_midnight(cand[i] + st.dur_days);
			} else {
				s = cal_tz_make(e->tzid, y, m, d, st.hh, st.mi, st.ss);
				t = s + st.dur;
			}
			if (r.until_x && s >= r.until_x) return;
			if (r.count && ++produced > r.count) return;
			if (s >= to) return;
			int skip = 0;
			for (int j = 0; j < e->nex && !skip; j++) if (e->ex[j] == s) skip = 1;
			for (int j = 0; j < e->novr && !skip; j++) if (e->ovr[j]->recurid == s) skip = 1;
			if (skip || !overlaps(s, t, from, to)) continue;
			CalInst in = { .e = (CalEvent *)e, .s = s, .t = t, .recur = 1 };
			if (e->allday) { in.sday = cand[i]; in.eday = cand[i] + st.dur_days; }
			list_add(out, &in);
		}
	}
}

/* ---------------------------------------------------------------- 提醒 */

int cal_alarms_between(CalCal *const *cals, int n, time_t from, time_t to, CalDue **out)
{
	int cnt = 0, cap = 0;
	CalDue *v = NULL;
	for (int c = 0; c < n; c++)
		for (int i = 0; i < cals[c]->nev; i++) {
			CalEvent *e = cals[c]->ev[i];
			if (!e->nal) continue;
			int mn = 0, mx = 0;
			for (int a = 0; a < e->nal; a++) {
				if (e->al[a].has_abs) continue;
				mn = a ? (e->al[a].secs_before < mn ? e->al[a].secs_before : mn) : e->al[a].secs_before;
				mx = e->al[a].secs_before > mx ? e->al[a].secs_before : mx;
			}
			CalInstList l = { 0 };
			cal_expand(e, from + mn - 1, to + mx + 1, &l);
			for (int j = 0; j < l.n; j++)
				for (int a = 0; a < e->nal; a++) {
					time_t fire = e->al[a].has_abs ? e->al[a].abs : l.v[j].s - e->al[a].secs_before;
					if (fire < from || fire > to) continue;
					if (cnt == cap) { cap = cap ? cap * 2 : 16; v = realloc(v, sizeof *v * cap); }
					CalDue *d = &v[cnt++];
					d->in = l.v[j]; d->fire = fire; d->secs = e->al[a].secs_before; d->alarm = &e->al[a];
					snprintf(d->key, sizeof d->key, "%.300s|%ld|%d", e->uid ? e->uid : "", (long)l.v[j].s, e->al[a].has_abs ? -999999 : d->secs);
				}
			cal_list_free(&l);
		}
	*out = v;
	return cnt;
}

/* ---------------------------------------------------------------- 文字日期 */

void cal_fmt_hhmm(time_t t, char *out, size_t n)
{
	struct tm tm;
	localtime_r(&t, &tm);
	snprintf(out, n, "%02d:%02d", tm.tm_hour, tm.tm_min);
}

int cal_parse_datetime(const char *s, time_t *t, int *allday, time_t now)
{
	while (*s == ' ') s++;
	struct tm nt;
	localtime_r(&now, &nt);
	int y, mo, d, h = 0, mi = 0, sec = 0;
	*allday = 0;
	if (!strcmp(s, "now")) { *t = now; return 1; }
	if (!strncmp(s, "today", 5) || !strncmp(s, "tomorrow", 8)) {
		int day = cal_days_from_civil(nt.tm_year + 1900, nt.tm_mon + 1, nt.tm_mday) + (s[2] == 'm' ? 1 : 0);
		const char *p = s + (s[2] == 'm' ? 8 : 5);
		cal_civil_from_days(day, &y, &mo, &d);
		while (*p == ' ') p++;
		if (sscanf(p, "%d:%d", &h, &mi) == 2) { *t = cal_tz_make(NULL, y, mo, d, h, mi, 0); return 1; }
		*t = cal_tz_make(NULL, y, mo, d, 0, 0, 0); *allday = 1;
		return 1;
	}
	if (*s == '+') {
		char *e;
		long v = strtol(s + 1, &e, 10);
		long mult = *e == 'm' ? 60 : *e == 'h' ? 3600 : *e == 'd' ? 86400 : *e == 'w' ? 604800 : 0;
		if (!mult) return 0;
		*t = now + v * mult;
		return 1;
	}
	int n = sscanf(s, "%d-%d-%d%*[ Tt]%d:%d:%d", &y, &mo, &d, &h, &mi, &sec);
	if (n >= 3 && y > 1000) {
		if (mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
		if (n == 3) { *allday = 1; *t = cal_tz_make(NULL, y, mo, d, 0, 0, 0); return 1; }
		if (n < 5) return 0;
		*t = cal_tz_make(NULL, y, mo, d, h, mi, n == 6 ? sec : 0);
		return 1;
	}
	if (sscanf(s, "%4d%2d%2dT%2d%2d%2d", &y, &mo, &d, &h, &mi, &sec) >= 5 && strlen(s) >= 13 && s[8] == 'T') {
		*t = cal_tz_make(NULL, y, mo, d, h, mi, sec);
		return 1;
	}
	if (strlen(s) == 8 && strspn(s, "0123456789") == 8 && sscanf(s, "%4d%2d%2d", &y, &mo, &d) == 3) {
		*allday = 1; *t = cal_tz_make(NULL, y, mo, d, 0, 0, 0);
		return 1;
	}
	if (sscanf(s, "%d:%d", &h, &mi) == 2 && strchr(s, ':') && s[0] != '-') {
		*t = cal_tz_make(NULL, nt.tm_year + 1900, nt.tm_mon + 1, nt.tm_mday, h, mi, 0);
		return 1;
	}
	return 0;
}
