/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ics.c — iCalendar（RFC 5545）剖析與產生 */
#define _GNU_SOURCE
#include "cal.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---------------------------------------------------------------- 動態字串 */

typedef struct { char *s; size_t n, cap; } Buf;

static void b_put(Buf *b, const char *s, size_t n)
{
	if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->s = realloc(b->s, b->cap); }
	memcpy(b->s + b->n, s, n);
	b->n += n;
	b->s[b->n] = 0;
}

/* 一個內容行：超過 75 位元組就折行（不拆開 UTF-8 字元），行尾 CRLF */
static void b_line(Buf *b, const char *line)
{
	size_t len = strlen(line), pos = 0;
	int first = 1;
	while (pos < len) {
		size_t room = first ? 75 : 74, take = len - pos;
		if (take > room) {
			take = room;
			while (take > 0 && ((unsigned char)line[pos + take] & 0xC0) == 0x80) take--;
		}
		if (!first) b_put(b, " ", 1);
		b_put(b, line + pos, take);
		b_put(b, "\r\n", 2);
		pos += take;
		first = 0;
	}
	if (!len) b_put(b, "\r\n", 2);
}

static void b_linef(Buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void b_linef(Buf *b, const char *fmt, ...)
{
	char *p = NULL;
	va_list ap;
	va_start(ap, fmt);
	if (vasprintf(&p, fmt, ap) < 0) p = NULL;
	va_end(ap);
	if (p) { b_line(b, p); free(p); }
}

/* TEXT 值的跳脫 */
static char *esc_text(const char *s)
{
	size_t n = strlen(s);
	char *o = malloc(n * 2 + 1), *p = o;
	for (; *s; s++) {
		if (*s == '\\' || *s == ';' || *s == ',') { *p++ = '\\'; *p++ = *s; }
		else if (*s == '\n') { *p++ = '\\'; *p++ = 'n'; }
		else if (*s == '\r') continue;
		else *p++ = *s;
	}
	*p = 0;
	return o;
}

static void unesc_text(char *s)
{
	char *w = s;
	for (char *r = s; *r; r++) {
		if (*r == '\\' && r[1]) {
			r++;
			*w++ = (*r == 'n' || *r == 'N') ? '\n' : *r;
		} else *w++ = *r;
	}
	*w = 0;
}

/* ---------------------------------------------------------------- 剖析 */

typedef struct { char *name, *params, *val; } Prop;

/* 整份文字展開折行後的行（就地改寫 buf），回傳行陣列 */
static char **split_lines(char *buf, size_t len, size_t *nl)
{
	size_t cap = 256, n = 0;
	char **L = malloc(sizeof(char *) * cap);
	char *r = buf, *end = buf + len, *w = buf;
	if (len >= 3 && !memcmp(buf, "\xEF\xBB\xBF", 3)) r += 3;
	w = r;
	char *linestart = w;
	while (r < end) {
		if (*r == '\r' || *r == '\n') {
			char *nx = r;
			if (*nx == '\r' && nx + 1 < end && nx[1] == '\n') nx++;
			nx++;
			if (nx < end && (*nx == ' ' || *nx == '\t')) { r = nx + 1; continue; }   /* 折行：接上去 */
			*w = 0;
			if (w > linestart) {
				if (n == cap) { cap *= 2; L = realloc(L, sizeof(char *) * cap); }
				L[n++] = linestart;
			}
			w++;
			linestart = w;
			r = nx;
		} else *w++ = *r++;
	}
	if (w > linestart) {
		*w = 0;
		if (n == cap) { cap++; L = realloc(L, sizeof(char *) * cap); }
		L[n++] = linestart;
	}
	*nl = n;
	return L;
}

static int prop_parse(char *line, Prop *p)
{
	char *c = line;
	int q = 0;
	for (; *c; c++) {
		if (*c == '"') q = !q;
		else if (*c == ':' && !q) break;
	}
	if (!*c) return 0;
	*c = 0;
	p->val = c + 1;
	p->name = line;
	p->params = NULL;
	char *sc = strchr(line, ';');
	if (sc) { *sc = 0; p->params = sc + 1; }
	return 1;
}

/* 取參數值（不含引號）；沒有回傳 0 */
static int param_get(const char *params, const char *key, char *out, size_t n)
{
	if (!params) return 0;
	size_t kl = strlen(key);
	const char *p = params;
	while (*p) {
		if (!strncasecmp(p, key, kl) && p[kl] == '=') {
			p += kl + 1;
			size_t i = 0;
			if (*p == '"') { p++; while (*p && *p != '"' && i + 1 < n) out[i++] = *p++; }
			else while (*p && *p != ';' && i + 1 < n) out[i++] = *p++;
			out[i] = 0;
			return 1;
		}
		int q = 0;
		while (*p && (*p != ';' || q)) { if (*p == '"') q = !q; p++; }
		if (*p == ';') p++;
	}
	return 0;
}

/* 解析 DATE 或 DATE-TIME。回傳 1 = 成功。date_only：只有日期；utc：結尾有 Z */
static int parse_dt(const char *v, int *y, int *m, int *d, int *h, int *mi, int *s, int *date_only, int *utc)
{
	*h = *mi = *s = 0; *utc = 0;
	if (strlen(v) < 8 || strspn(v, "0123456789") < 8) return 0;
	char b[5] = { 0 };
	memcpy(b, v, 4); *y = atoi(b);
	memcpy(b, v + 4, 2); b[2] = 0; *m = atoi(b);
	memcpy(b, v + 6, 2); *d = atoi(b);
	if (*m < 1 || *m > 12 || *d < 1 || *d > 31) return 0;
	*date_only = !(v[8] == 'T' || v[8] == 't');
	if (!*date_only) {
		if (strlen(v) < 13) return 0;
		memcpy(b, v + 9, 2); b[2] = 0; *h = atoi(b);
		memcpy(b, v + 11, 2); b[2] = 0; *mi = atoi(b);
		if (isdigit((unsigned char)v[13]) && isdigit((unsigned char)v[14])) { memcpy(b, v + 13, 2); b[2] = 0; *s = atoi(b); }
		*utc = strchr(v + 9, 'Z') || strchr(v + 9, 'z');
	}
	return 1;
}

static int parse_duration(const char *v, long *secs)
{
	int neg = 0;
	if (*v == '-') { neg = 1; v++; } else if (*v == '+') v++;
	if (*v != 'P' && *v != 'p') return 0;
	v++;
	long tot = 0;
	int in_t = 0;
	while (*v) {
		if (*v == 'T' || *v == 't') { in_t = 1; v++; continue; }
		char *e;
		long n = strtol(v, &e, 10);
		if (e == v) return 0;
		switch (*e) {
		case 'W': case 'w': tot += n * 604800; break;
		case 'D': case 'd': tot += n * 86400; break;
		case 'H': case 'h': tot += n * 3600; break;
		case 'M': case 'm': tot += in_t ? n * 60 : 0; break;
		case 'S': case 's': tot += n; break;
		default: return 0;
		}
		v = e + 1;
	}
	*secs = neg ? -tot : tot;
	return 1;
}

typedef struct { int y, m, d, h, mi, s, date_only, utc; char tzid[96]; time_t t; } Dt;

static int dt_make(const char *val, const char *params, Dt *o)
{
	memset(o, 0, sizeof *o);
	if (!parse_dt(val, &o->y, &o->m, &o->d, &o->h, &o->mi, &o->s, &o->date_only, &o->utc)) return 0;
	char vt[24];
	if (param_get(params, "VALUE", vt, sizeof vt) && !strcasecmp(vt, "DATE")) o->date_only = 1;
	if (!o->date_only && !o->utc) param_get(params, "TZID", o->tzid, sizeof o->tzid);
	if (o->utc) snprintf(o->tzid, sizeof o->tzid, "UTC");
	if (o->tzid[0] && !cal_tz_known(o->tzid)) o->tzid[0] = 0;   /* 不認得的時區：當成浮動時間 */
	if (o->date_only) o->t = cal_tz_make(NULL, o->y, o->m, o->d, 0, 0, 0);
	else o->t = cal_tz_make(o->tzid[0] ? o->tzid : NULL, o->y, o->m, o->d, o->h, o->mi, o->s);
	return 1;
}

static void cal_add_raw(char **dst, const char *line)
{
	size_t a = *dst ? strlen(*dst) : 0, n = strlen(line);
	*dst = realloc(*dst, a + n + 3);
	memcpy(*dst + a, line, n);
	(*dst)[a + n] = '\n';
	(*dst)[a + n + 1] = 0;
}

typedef struct { char *s; size_t n; } Raw;

/* 讀 VTIMEZONE：登記沒有 IANA 名稱的時區的固定位移 */
static void read_vtimezone(char **L, size_t *i, size_t nl)
{
	char tzid[96] = "";
	int off = 0, have = 0;
	for ((*i)++; *i < nl; (*i)++) {
		char *ln = strdup(L[*i]);
		Prop p;
		if (prop_parse(ln, &p)) {
			if (!strcasecmp(p.name, "END") && !strcasecmp(p.val, "VTIMEZONE")) { free(ln); break; }
			if (!strcasecmp(p.name, "TZID")) snprintf(tzid, sizeof tzid, "%s", p.val);
			else if (!strcasecmp(p.name, "TZOFFSETTO") && strlen(p.val) >= 5) {
				int sg = p.val[0] == '-' ? -1 : 1;
				int hh = (p.val[1] - '0') * 10 + (p.val[2] - '0'), mm = (p.val[3] - '0') * 10 + (p.val[4] - '0');
				off = sg * (hh * 3600 + mm * 60);
				have = 1;
			}
		}
		free(ln);
	}
	if (tzid[0] && have && !cal_tz_known(tzid)) cal_tz_define(tzid, off);
}

static void ev_finish(CalEvent *e, int have_end, int have_dur, long dur, const Dt *ds, const Dt *de, int *related_end)
{
	if (!ds) return;
	if (ds->date_only) {
		int sd = cal_days_from_civil(ds->y, ds->m, ds->d), ed;
		if (have_end && de && de->date_only) ed = cal_days_from_civil(de->y, de->m, de->d);
		else if (have_dur) ed = sd + (int)((dur + 86399) / 86400);
		else ed = sd + 1;
		cal_ev_set_allday(e, sd, ed);
	} else {
		e->allday = 0;
		e->start = ds->t;
		if (have_end && de) e->end = de->t;
		else if (have_dur) e->end = ds->t + dur;
		else e->end = ds->t;
		if (e->end < e->start) e->end = e->start;
		if (ds->tzid[0]) { free(e->tzid); e->tzid = strdup(ds->tzid); e->floating = 0; }
		else { free(e->tzid); e->tzid = NULL; e->floating = 1; }
	}
	for (int i = 0; i < e->nal; i++)
		if (related_end[i]) e->al[i].secs_before = e->al[i].secs_before - (int)(e->end - e->start);   /* 相對結束 → 相對開始 */
}

static const char *handled[] = { "UID", "SUMMARY", "LOCATION", "DESCRIPTION", "DTSTART", "DTEND", "DURATION", "RRULE", "EXDATE",
                                 "RECURRENCE-ID", "SEQUENCE", "DTSTAMP", "ATTENDEE", "X-POMELO-ATTENDEE", NULL };

int cal_ics_parse(CalCal *cal, const char *text, size_t len)
{
	char *buf = malloc(len + 2);
	memcpy(buf, text, len);
	buf[len] = 0;
	size_t nl;
	char **L = split_lines(buf, len, &nl);
	int added = 0;
	for (size_t i = 0; i < nl; i++) {
		char *ln = strdup(L[i]);
		Prop p;
		if (!prop_parse(ln, &p)) { free(ln); continue; }
		if (!strcasecmp(p.name, "BEGIN") && !strcasecmp(p.val, "VTIMEZONE")) { free(ln); read_vtimezone(L, &i, nl); continue; }
		if (!strcasecmp(p.name, "X-WR-CALNAME") || !strcasecmp(p.name, "NAME")) {
			if (!cal->name[0]) { snprintf(cal->name, sizeof cal->name, "%s", p.val); unesc_text(cal->name); }
		} else if (!strcasecmp(p.name, "X-POMELO-COLOR") || !strcasecmp(p.name, "X-APPLE-CALENDAR-COLOR")) {
			if (p.val[0] == '#' && strlen(p.val) >= 7 && !cal->color) cal->color = (unsigned)strtoul(p.val + 1, NULL, 16) & 0xffffff;
		} else if (!strcasecmp(p.name, "X-POMELO-CALDAV")) {
			free(cal->remote); cal->remote = strdup(p.val);
		} else if (!strcasecmp(p.name, "X-POMELO-ACCOUNT")) {
			free(cal->account); cal->account = strdup(p.val);
		} else if (!strcasecmp(p.name, "BEGIN") && !strcasecmp(p.val, "VEVENT")) {
			free(ln);
			CalEvent *e = cal_ev_new();
			Dt ds, de, rid;
			int has_s = 0, has_e = 0, has_dur = 0, has_rid = 0;
			long dur = 0;
			int related_end[64] = { 0 };
			char rrule_tz[96] = "";
			char *ex_raw[64];
			char *ex_par[64];
			int nex_raw = 0;
			size_t j;
			for (j = i + 1; j < nl; j++) {
				char *l2 = strdup(L[j]);
				Prop q;
				if (!prop_parse(l2, &q)) { free(l2); continue; }
				if (!strcasecmp(q.name, "END") && !strcasecmp(q.val, "VEVENT")) { free(l2); break; }
				if (!strcasecmp(q.name, "BEGIN") && !strcasecmp(q.val, "VALARM")) {
					free(l2);
					CalAlarm a = { .secs_before = 0 };
					int rel_end = 0;
					char *adesc = NULL;
					int have_trig = 0;
					for (j++; j < nl; j++) {
						char *l3 = strdup(L[j]);
						Prop z;
						if (!prop_parse(l3, &z)) { free(l3); continue; }
						if (!strcasecmp(z.name, "END") && !strcasecmp(z.val, "VALARM")) { free(l3); break; }
						if (!strcasecmp(z.name, "TRIGGER")) {
							char vt[24];
							if (param_get(z.params, "VALUE", vt, sizeof vt) && !strcasecmp(vt, "DATE-TIME")) {
								Dt dd;
								if (dt_make(z.val, z.params, &dd)) { a.has_abs = 1; a.abs = dd.t; have_trig = 1; }
							} else {
								long sec;
								if (parse_duration(z.val, &sec)) { a.secs_before = (int)-sec; have_trig = 1; }
								char rel[16];
								if (param_get(z.params, "RELATED", rel, sizeof rel) && !strcasecmp(rel, "END")) rel_end = 1;
							}
						} else if (!strcasecmp(z.name, "DESCRIPTION")) { free(adesc); adesc = strdup(z.val); unesc_text(adesc); }
						free(l3);
					}
					if (have_trig && e->nal < 63) {
						a.desc = adesc;
						e->al = realloc(e->al, sizeof(CalAlarm) * (e->nal + 1));
						e->al[e->nal] = a;
						related_end[e->nal] = rel_end;
						e->nal++;
					} else free(adesc);
					continue;
				}
				if (!strcasecmp(q.name, "UID")) { free(e->uid); e->uid = strdup(q.val); }
				else if (!strcasecmp(q.name, "SUMMARY")) { free(e->summary); e->summary = strdup(q.val); unesc_text(e->summary); }
				else if (!strcasecmp(q.name, "LOCATION")) { free(e->location); e->location = strdup(q.val); unesc_text(e->location); }
				else if (!strcasecmp(q.name, "DESCRIPTION")) { free(e->desc); e->desc = strdup(q.val); unesc_text(e->desc); }
				else if (!strcasecmp(q.name, "DTSTART")) { has_s = dt_make(q.val, q.params, &ds); }
				else if (!strcasecmp(q.name, "DTEND")) { has_e = dt_make(q.val, q.params, &de); }
				else if (!strcasecmp(q.name, "DURATION")) { has_dur = parse_duration(q.val, &dur); }
				else if (!strcasecmp(q.name, "RRULE")) { free(e->rrule); e->rrule = strdup(q.val); }
				else if (!strcasecmp(q.name, "SEQUENCE")) e->seq = atoi(q.val);
				else if (!strcasecmp(q.name, "RECURRENCE-ID")) { has_rid = dt_make(q.val, q.params, &rid); }
				else if (!strcasecmp(q.name, "EXDATE")) {
					if (nex_raw < 64) {
						ex_raw[nex_raw] = strdup(q.val);
						ex_par[nex_raw++] = q.params ? strdup(q.params) : NULL;
					}
				} else if (!strcasecmp(q.name, "ATTENDEE")) {
					char cn[200];
					const char *addr = !strncasecmp(q.val, "mailto:", 7) ? q.val + 7 : q.val;
					char b[400];
					if (param_get(q.params, "CN", cn, sizeof cn) && *cn) snprintf(b, sizeof b, "%s <%s>", cn, addr);
					else snprintf(b, sizeof b, "%s", addr);
					cal_ev_add_att(e, b);
				} else if (!strcasecmp(q.name, "X-POMELO-ATTENDEE")) { unesc_text(q.val); cal_ev_add_att(e, q.val); }
				else if (!strcasecmp(q.name, "DTSTAMP")) {
					Dt dd;
					if (dt_make(q.val, q.params, &dd)) e->stamp = dd.t;
				} else {
					/* 沒處理的屬性原樣留著（再用原本的樣子寫回去）。L[j] 已被 strdup 的拆開版取代，重組 */
					int k;
					for (k = 0; handled[k]; k++) if (!strcasecmp(q.name, handled[k])) break;
					if (!handled[k]) {
						char *raw = strdup(L[j]);
						cal_add_raw(&e->extra, raw);
						free(raw);
					}
				}
				free(l2);
			}
			if (has_s) {
				ev_finish(e, has_e, has_dur, dur, &ds, &de, related_end);
				for (int k = 0; k < nex_raw; k++) {
					char *tok, *sv = NULL;
					for (tok = strtok_r(ex_raw[k], ",", &sv); tok; tok = strtok_r(NULL, ",", &sv)) {
						Dt xd;
						if (!dt_make(tok, ex_par[k], &xd)) continue;
						if (e->allday || xd.date_only) {
							if (e->allday) cal_ev_add_ex(e, cal_local_midnight(cal_days_from_civil(xd.y, xd.m, xd.d)));
							else {   /* 日期例外套在有時間的行程：同一天的那一次 */
								struct tm tm;
								cal_tz_break(e->tzid, e->start, &tm);
								cal_ev_add_ex(e, cal_tz_make(e->tzid, xd.y, xd.m, xd.d, tm.tm_hour, tm.tm_min, tm.tm_sec));
							}
						} else {
							/* 沒有 TZID 的 EXDATE 沿用 DTSTART 的時區 */
							if (!xd.tzid[0] && e->tzid) xd.t = cal_tz_make(e->tzid, xd.y, xd.m, xd.d, xd.h, xd.mi, xd.s);
							cal_ev_add_ex(e, xd.t);
						}
					}
				}
				if (has_rid) {
					e->has_recurid = 1;
					if (rid.date_only) e->recurid = cal_local_midnight(cal_days_from_civil(rid.y, rid.m, rid.d));
					else if (!rid.tzid[0] && e->tzid) e->recurid = cal_tz_make(e->tzid, rid.y, rid.m, rid.d, rid.h, rid.mi, rid.s);
					else e->recurid = rid.t;
				}
				(void)rrule_tz;
				if (!e->uid) cal_ev_gen_uid(e);
				if (!e->summary) e->summary = strdup("");
				e->cal = 0;
				if (cal->nev == cal->cap) { cal->cap = cal->cap ? cal->cap * 2 : 64; cal->ev = realloc(cal->ev, sizeof(CalEvent *) * cal->cap); }
				cal->ev[cal->nev++] = e;
				added++;
			} else cal_ev_free(e);
			for (int k = 0; k < nex_raw; k++) { free(ex_raw[k]); free(ex_par[k]); }
			i = j;
			continue;
		} else if (!strcasecmp(p.name, "BEGIN") && (!strcasecmp(p.val, "VTODO") || !strcasecmp(p.val, "VJOURNAL") || !strcasecmp(p.val, "VFREEBUSY"))) {
			char endl[40];
			snprintf(endl, sizeof endl, "END:%s", p.val);
			cal_add_raw(&cal->others, L[i]);
			free(ln);
			for (i++; i < nl; i++) {
				cal_add_raw(&cal->others, L[i]);
				if (!strcasecmp(L[i], endl)) break;
			}
			continue;
		}
		free(ln);
	}
	free(L);
	free(buf);
	return added;
}

/* ---------------------------------------------------------------- 產生 */

static void wall_fmt(const char *tz, time_t t, char *out, size_t n)
{
	struct tm tm;
	cal_tz_break(tz, t, &tm);
	snprintf(out, n, "%04d%02d%02dT%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

static void utc_fmt(time_t t, char *out, size_t n)
{
	struct tm tm;
	gmtime_r(&t, &tm);
	snprintf(out, n, "%04d%02d%02dT%02d%02d%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

static void day_fmt(int days, char *out, size_t n)
{
	int y, m, d;
	cal_civil_from_days(days, &y, &m, &d);
	snprintf(out, n, "%04d%02d%02d", y, m, d);
}

/* 寫一個時間屬性：DTSTART、DTEND、RECURRENCE-ID、EXDATE 共用 */
static void put_time(Buf *b, const char *name, const CalEvent *e, time_t t, int day)
{
	char v[32];
	if (e->allday) { day_fmt(day, v, sizeof v); b_linef(b, "%s;VALUE=DATE:%s", name, v); }
	else if (e->tzid && !strcmp(e->tzid, "UTC")) { utc_fmt(t, v, sizeof v); b_linef(b, "%s:%s", name, v); }
	else if (e->tzid && cal_tz_known(e->tzid)) { wall_fmt(e->tzid, t, v, sizeof v); b_linef(b, "%s;TZID=%s:%s", name, e->tzid, v); }
	else { wall_fmt(NULL, t, v, sizeof v); b_linef(b, "%s:%s", name, v); }
}

static void put_duration(Buf *b, int secs)
{
	char o[40];
	int neg = secs > 0;   /* secs_before > 0 → 負的偏移 */
	long a = secs < 0 ? -(long)secs : secs;
	char *p = o;
	if (neg) *p++ = '-';
	*p++ = 'P';
	if (a == 0) { strcpy(p, "T0S"); }
	else if (a % 604800 == 0) sprintf(p, "%ldW", a / 604800);
	else if (a % 86400 == 0) sprintf(p, "%ldD", a / 86400);
	else {
		long d = a / 86400, r = a % 86400;
		if (d) p += sprintf(p, "%ldD", d);
		*p++ = 'T';
		if (r / 3600) p += sprintf(p, "%ldH", r / 3600);
		if (r % 3600 / 60) p += sprintf(p, "%ldM", r % 3600 / 60);
		if (r % 60) p += sprintf(p, "%ldS", r % 60);
		*p = 0;
	}
	b_linef(b, "TRIGGER:%s", o);
}

static void put_event(Buf *b, const CalEvent *e)
{
	b_line(b, "BEGIN:VEVENT");
	char *t;
	b_linef(b, "UID:%s", e->uid);
	char v[32];
	utc_fmt(e->stamp ? e->stamp : time(NULL), v, sizeof v);
	b_linef(b, "DTSTAMP:%s", v);
	if (e->seq) b_linef(b, "SEQUENCE:%d", e->seq);
	if (e->has_recurid) put_time(b, "RECURRENCE-ID", e, e->recurid, cal_local_day(e->recurid));
	put_time(b, "DTSTART", e, e->start, e->sday);
	put_time(b, "DTEND", e, e->end, e->eday);
	if (e->rrule && *e->rrule) b_linef(b, "RRULE:%s", e->rrule);
	for (int i = 0; i < e->nex; i++) put_time(b, "EXDATE", e, e->ex[i], cal_local_day(e->ex[i]));
	if (e->summary) { t = esc_text(e->summary); b_linef(b, "SUMMARY:%s", t); free(t); }
	if (e->location) { t = esc_text(e->location); b_linef(b, "LOCATION:%s", t); free(t); }
	if (e->desc) { t = esc_text(e->desc); b_linef(b, "DESCRIPTION:%s", t); free(t); }
	for (int i = 0; i < e->natt; i++) {
		const char *a = e->att[i], *lt = strchr(a, '<'), *gt = lt ? strchr(lt, '>') : NULL;
		if (lt && gt && strchr(lt, '@')) {
			char cn[200] = "", ad[200];
			snprintf(ad, sizeof ad, "%.*s", (int)(gt - lt - 1), lt + 1);
			snprintf(cn, sizeof cn, "%.*s", (int)(lt - a), a);
			size_t l = strlen(cn);
			while (l && cn[l - 1] == ' ') cn[--l] = 0;
			if (cn[0]) b_linef(b, "ATTENDEE;CN=\"%s\":mailto:%s", cn, ad);
			else b_linef(b, "ATTENDEE:mailto:%s", ad);
		} else if (strchr(a, '@') && !strchr(a, ' ')) b_linef(b, "ATTENDEE:mailto:%s", a);
		else { t = esc_text(a); b_linef(b, "X-POMELO-ATTENDEE:%s", t); free(t); }
	}
	if (e->extra) {
		const char *p = e->extra;
		while (*p) {
			const char *nl = strchr(p, '\n');
			size_t l = nl ? (size_t)(nl - p) : strlen(p);
			char *ln = strndup(p, l);
			b_line(b, ln);
			free(ln);
			p += l + (nl ? 1 : 0);
		}
	}
	for (int i = 0; i < e->nal; i++) {
		b_line(b, "BEGIN:VALARM");
		b_line(b, "ACTION:DISPLAY");
		t = esc_text(e->al[i].desc ? e->al[i].desc : (e->summary ? e->summary : ""));
		b_linef(b, "DESCRIPTION:%s", t);
		free(t);
		if (e->al[i].has_abs) { utc_fmt(e->al[i].abs, v, sizeof v); b_linef(b, "TRIGGER;VALUE=DATE-TIME:%s", v); }
		else put_duration(b, e->al[i].secs_before);
		b_line(b, "END:VALARM");
	}
	b_line(b, "END:VEVENT");
}

/* 用到的時區產生 VTIMEZONE（取樣 1970～2037 年的位移變化） */
static void put_vtimezone(Buf *b, const char *tz)
{
	if (!strcmp(tz, "UTC") || !cal_tz_known(tz)) return;
	b_line(b, "BEGIN:VTIMEZONE");
	b_linef(b, "TZID:%s", tz);
	time_t t0 = 0, t1 = (time_t)2145916800;   /* 2038-01-01 */
	int prev = cal_tz_offset(tz, t0);
	char fv[32];
	struct tm tm;
	/* 起始：1970 年的位移 */
	{
		int a = prev < 0 ? -prev : prev;
		snprintf(fv, sizeof fv, "%c%02d%02d", prev < 0 ? '-' : '+', a / 3600, a / 60 % 60);
		b_line(b, "BEGIN:STANDARD");
		b_line(b, "DTSTART:19700101T000000");
		b_linef(b, "TZOFFSETFROM:%s", fv);
		b_linef(b, "TZOFFSETTO:%s", fv);
		b_line(b, "END:STANDARD");
	}
	for (time_t t = t0; t < t1; t += 7 * 86400) {
		int o = cal_tz_offset(tz, t + 7 * 86400);
		if (o == prev) continue;
		time_t lo = t, hi = t + 7 * 86400;   /* 二分找轉換的那一秒 */
		while (hi - lo > 1) {
			time_t mid = lo + (hi - lo) / 2;
			if (cal_tz_offset(tz, mid) == prev) lo = mid; else hi = mid;
		}
		cal_tz_break(tz, hi, &tm);
		int dst = tm.tm_isdst > 0;
		char from[16], to[16], name[16];
		int a = prev < 0 ? -prev : prev, c = o < 0 ? -o : o;
		snprintf(from, sizeof from, "%c%02d%02d", prev < 0 ? '-' : '+', a / 3600, a / 60 % 60);
		snprintf(to, sizeof to, "%c%02d%02d", o < 0 ? '-' : '+', c / 3600, c / 60 % 60);
		snprintf(name, sizeof name, "%s", tm.tm_zone ? tm.tm_zone : "");
		/* DTSTART 用轉換前的牆上時間 */
		time_t wall = hi + prev;
		struct tm wt;
		gmtime_r(&wall, &wt);
		b_line(b, dst ? "BEGIN:DAYLIGHT" : "BEGIN:STANDARD");
		b_linef(b, "DTSTART:%04d%02d%02dT%02d%02d%02d", wt.tm_year + 1900, wt.tm_mon + 1, wt.tm_mday, wt.tm_hour, wt.tm_min, wt.tm_sec);
		b_linef(b, "TZOFFSETFROM:%s", from);
		b_linef(b, "TZOFFSETTO:%s", to);
		if (name[0] && !isdigit((unsigned char)name[0]) && name[0] != '+' && name[0] != '-') b_linef(b, "TZNAME:%s", name);
		b_line(b, dst ? "END:DAYLIGHT" : "END:STANDARD");
		prev = o;
	}
	b_line(b, "END:VTIMEZONE");
}

static void put_zones(Buf *b, CalEvent *const *ev, int n)
{
	char *seen[32];
	int ns = 0;
	for (int i = 0; i < n; i++) {
		const char *z = ev[i]->tzid;
		if (!z || ev[i]->allday || !strcmp(z, "UTC")) continue;
		int dup = 0;
		for (int k = 0; k < ns && !dup; k++) if (!strcmp(seen[k], z)) dup = 1;
		if (dup || ns >= 32) continue;
		seen[ns++] = (char *)z;
		put_vtimezone(b, z);
	}
}

static void put_header(Buf *b, const CalCal *c)
{
	b_line(b, "BEGIN:VCALENDAR");
	b_line(b, "VERSION:2.0");
	b_line(b, "PRODID:-//Pomelo//pomelo-calendar//ZH");
	b_line(b, "CALSCALE:GREGORIAN");
	if (c->name[0]) { char *t = esc_text(c->name); b_linef(b, "X-WR-CALNAME:%s", t); free(t); }
	if (c->color) b_linef(b, "X-POMELO-COLOR:#%06X", c->color);
	if (c->remote && *c->remote) b_linef(b, "X-POMELO-CALDAV:%s", c->remote);
	if (c->account && *c->account) b_linef(b, "X-POMELO-ACCOUNT:%s", c->account);
}

char *cal_ics_write(const CalCal *c, size_t *len)
{
	Buf b = { 0 };
	put_header(&b, c);
	put_zones(&b, c->ev, c->nev);
	for (int i = 0; i < c->nev; i++) put_event(&b, c->ev[i]);
	if (c->others) {
		const char *p = c->others;
		while (*p) {
			const char *nl = strchr(p, '\n');
			size_t l = nl ? (size_t)(nl - p) : strlen(p);
			char *ln = strndup(p, l);
			b_line(&b, ln);
			free(ln);
			p += l + (nl ? 1 : 0);
		}
	}
	b_line(&b, "END:VCALENDAR");
	if (len) *len = b.n;
	return b.s;
}

char *cal_ics_write_event(const CalCal *c, const CalEvent *e, size_t *len)
{
	Buf b = { 0 };
	put_header(&b, c);
	CalEvent *one[1] = { (CalEvent *)e };
	put_zones(&b, one, 1);
	put_event(&b, e);
	b_line(&b, "END:VCALENDAR");
	if (len) *len = b.n;
	return b.s;
}

/* 同一個 UID 的全部行程（master 與各次修改版）寫成一個 VCALENDAR：CalDAV 的一個資源 */
char *cal_ics_write_group(const CalCal *c, const char *uid, size_t *len)
{
	Buf b = { 0 };
	put_header(&b, c);
	CalEvent *grp[64];
	int n = 0;
	for (int i = 0; i < c->nev && n < 64; i++) if (c->ev[i]->uid && !strcmp(c->ev[i]->uid, uid) && !c->ev[i]->has_recurid) grp[n++] = c->ev[i];
	for (int i = 0; i < c->nev && n < 64; i++) if (c->ev[i]->uid && !strcmp(c->ev[i]->uid, uid) && c->ev[i]->has_recurid) grp[n++] = c->ev[i];
	put_zones(&b, grp, n);
	for (int i = 0; i < n; i++) put_event(&b, grp[i]);
	b_line(&b, "END:VCALENDAR");
	if (len) *len = b.n;
	return b.s;
}

/* ---------------------------------------------------------------- 對應 */

static int cmp_uid(const void *a, const void *b)
{
	const CalEvent *x = *(CalEvent *const *)a, *y = *(CalEvent *const *)b;
	return strcmp(x->uid, y->uid);
}

void cal_link(CalCal *c)
{
	for (int i = 0; i < c->nev; i++) { free(c->ev[i]->ovr); c->ev[i]->ovr = NULL; c->ev[i]->novr = 0; c->ev[i]->cal = 0; }
	int nov = 0;
	for (int i = 0; i < c->nev; i++) if (c->ev[i]->has_recurid) nov++;
	if (!nov) return;
	CalEvent **ov = malloc(sizeof(CalEvent *) * nov);
	int k = 0;
	for (int i = 0; i < c->nev; i++) if (c->ev[i]->has_recurid) ov[k++] = c->ev[i];
	qsort(ov, nov, sizeof(CalEvent *), cmp_uid);
	for (int i = 0; i < c->nev; i++) {
		CalEvent *e = c->ev[i];
		if (e->has_recurid) continue;
		/* 二分搜尋第一個同 UID */
		int lo = 0, hi = nov;
		while (lo < hi) { int mid = (lo + hi) / 2; if (strcmp(ov[mid]->uid, e->uid) < 0) lo = mid + 1; else hi = mid; }
		for (int j = lo; j < nov && !strcmp(ov[j]->uid, e->uid); j++) {
			e->ovr = realloc(e->ovr, sizeof(CalEvent *) * (e->novr + 1));
			e->ovr[e->novr++] = ov[j];
		}
	}
	free(ov);
}
