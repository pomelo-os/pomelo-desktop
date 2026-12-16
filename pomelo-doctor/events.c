/* SPDX-License-Identifier: GPL-3.0-or-later */
/* events.c — 某一天前後的變更：套件（dpkg.log／dnf.rpm.log）、核心版本、服務失敗的變化（來自採樣紀錄） */
#include "doctor.h"

static time_t parse_ymd_hms(const char *s)
{
	struct tm tm = { 0 };
	int y, mo, d, h = 0, mi = 0, se = 0;
	if (sscanf(s, "%d-%d-%d%*[ T]%d:%d:%d", &y, &mo, &d, &h, &mi, &se) < 3) return 0;
	tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d; tm.tm_hour = h; tm.tm_min = mi; tm.tm_sec = se; tm.tm_isdst = -1;
	return mktime(&tm);
}

static void add(char (*out)[160], int *n, int max, time_t ts, const char *fmt, const char *a, const char *b)
{
	if (*n >= max) return;
	char d[24], m[100];
	struct tm tm;
	localtime_r(&ts, &tm);
	strftime(d, sizeof d, "%m-%d", &tm);
	snprintf(m, sizeof m, fmt, a, b);
	snprintf(out[*n], 160, "%s  %s", d, m);
	(*n)++;
}

int dr_parse_dpkg_log(const char *text, time_t from, time_t to, char (*out)[160], int max)
{
	int n = 0;
	for (const char *l = text; *l && n < max; ) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		char line[400];
		snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), l);
		l = nl ? nl + 1 : l + len;
		if (strlen(line) < 20 || line[4] != '-') continue;
		char act[16], pkg[96], v1[64], v2[64];
		if (sscanf(line + 20, "%15s %95s %63s %63s", act, pkg, v1, v2) != 4) continue;
		time_t ts = parse_ymd_hms(line);
		if (!ts || ts < from || ts >= to) continue;
		char *c = strchr(pkg, ':');
		if (c) *c = 0;
		if (!strcmp(act, "install")) add(out, &n, max, ts, _("安裝套件 %s %s"), pkg, v2);
		else if (!strcmp(act, "upgrade")) add(out, &n, max, ts, _("更新套件 %s → %s"), pkg, v2);
		else if (!strcmp(act, "remove")) add(out, &n, max, ts, _("移除套件 %s %s"), pkg, v1);
	}
	return n;
}

int dr_parse_dnf_log(const char *text, time_t from, time_t to, char (*out)[160], int max)
{
	int n = 0;
	for (const char *l = text; *l && n < max; ) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		char line[400];
		snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), l);
		l = nl ? nl + 1 : l + len;
		if (strlen(line) < 25 || line[4] != '-') continue;
		time_t ts = parse_ymd_hms(line);
		if (!ts || ts < from || ts >= to) continue;
		const char *p;
		if ((p = strstr(line, " Installed: "))) add(out, &n, max, ts, _("安裝套件 %s%s"), p + 12, "");
		else if ((p = strstr(line, " Upgrade: "))) add(out, &n, max, ts, _("更新套件 %s%s"), p + 10, "");
		else if ((p = strstr(line, " Erase: ")) || (p = strstr(line, " Removed: "))) add(out, &n, max, ts, _("移除套件 %s%s"), strchr(p + 1, ':') + 2, "");
	}
	return n;
}

int dr_events_around(const DrHist *h, time_t day, int span, char (*out)[160], int max)
{
	int n = 0;
	time_t from = day - (time_t)span * DR_DAY, to = day + (time_t)(span + 1) * DR_DAY;
	static const char *logs[] = { "/var/log/dpkg.log", "/var/log/dpkg.log.1", "/var/log/dnf.rpm.log", "/var/log/dnf.rpm.log.1" };
	for (size_t i = 0; i < LEN(logs); i++) {
		char p[300];
		dr_path(p, sizeof p, logs[i]);
		char *t = dr_slurp(p, NULL);
		if (!t) continue;
		n += strstr(logs[i], "dnf") ? dr_parse_dnf_log(t, from, to, out + n, max - n) : dr_parse_dpkg_log(t, from, to, out + n, max - n);
		free(t);
	}
	/* 採樣紀錄：核心換版、失敗服務的變化 */
	const DrSample *prev = NULL;
	for (int i = 0; i < h->ns && n < max; i++) {
		const DrSample *s = &h->s[i];
		if (prev && s->ts >= from && s->ts < to) {
			if (s->kernel[0] && prev->kernel[0] && strcmp(s->kernel, prev->kernel)) add(out, &n, max, s->ts, _("核心換版：%s → %s"), prev->kernel, s->kernel);
			if (strcmp(s->failed_names, prev->failed_names)) {
				if (s->failed_names[0]) add(out, &n, max, s->ts, _("失敗的服務變成：%s%s"), s->failed_names, "");
				else add(out, &n, max, s->ts, _("先前失敗的服務（%s）已經恢復%s"), prev->failed_names, "");
			}
		}
		prev = s;
	}
	return n;
}
