/* SPDX-License-Identifier: GPL-3.0-or-later */
/* logparse.c — 登入日誌解析：各發行版格式不同
 *
 *   Ubuntu 22.04／24.04  /var/log/auth.log（rsyslog；22.04 用傳統時間「Nov 14 09:12:01」、24.04 用 ISO「2026-11-14T09:12:01.123456+08:00」）
 *   Debian 13            預設只有 journald（沒有 rsyslog）：journalctl -o short-iso 的輸出「2026-11-14T09:12:01+0800」
 *   Fedora／Rocky        /var/log/secure（傳統時間）；Fedora 沒有 rsyslog 時一樣用 journalctl
 *   OpenSSH 9.8 起 sshd 的行程名稱是 sshd-session，所以不看行程名稱，只看訊息本身。
 *
 * 只算「Failed …」一種失敗訊息：「Invalid user」「authentication failure」「Connection closed」都會跟著同一次失敗出現，全算會重複。 */
#include "doctor.h"
#include <ctype.h>

void dr_logins_free(DrLogins *l) { free(l->v); memset(l, 0, sizeof *l); }

static DrLogin *add(DrLogins *l)
{
	if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 128; l->v = realloc(l->v, l->cap * sizeof *l->v); }
	DrLogin *e = &l->v[l->n++];
	memset(e, 0, sizeof *e);
	return e;
}

/* 解析行首的時間；回傳訊息開頭（時間與主機名稱之後），失敗回傳 NULL */
static const char *parse_time(const char *line, int year, time_t *out)
{
	struct tm tm = { 0 };
	if (line[4] == '-' && line[7] == '-' && (line[10] == 'T' || line[10] == ' ')) {
		int y, mo, d, h, mi, se;
		if (sscanf(line, "%d-%d-%d%*c%d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) return NULL;
		tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d; tm.tm_hour = h; tm.tm_min = mi; tm.tm_sec = se; tm.tm_isdst = -1;
		const char *p = line + 19;
		if (*p == '.') { p++; while (*p >= '0' && *p <= '9') p++; }
		long off = 0;
		int hasz = 0;
		if (*p == 'Z') { hasz = 1; p++; }
		else if ((*p == '+' || *p == '-') && isdigit((unsigned char)p[1])) {
			int sign = *p == '-' ? -1 : 1, oh = 0, om = 0;
			if (isdigit((unsigned char)p[3]) && p[3] != ':') { oh = (p[1] - '0') * 10 + (p[2] - '0'); om = (p[3] - '0') * 10 + (p[4] - '0'); p += 5; }
			else { oh = (p[1] - '0') * 10 + (p[2] - '0'); om = (p[4] - '0') * 10 + (p[5] - '0'); p += 6; }
			off = sign * (oh * 3600 + om * 60);
			hasz = 1;
		}
		if (hasz) { *out = timegm(&tm) - off; }
		else *out = mktime(&tm);
		while (*p == ' ') p++;
		/* 跳過主機名稱 */
		while (*p && *p != ' ') p++;
		while (*p == ' ') p++;
		return p;
	}
	static const char *mon[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
	int mo = -1;
	for (int i = 0; i < 12; i++) if (!strncmp(line, mon[i], 3) && line[3] == ' ') mo = i;
	if (mo < 0) return NULL;
	int d, h, mi, se, adv = 0;
	if (sscanf(line + 4, "%d %d:%d:%d%n", &d, &h, &mi, &se, &adv) != 4) return NULL;
	time_t now = time(NULL);
	int y = year;
	if (!y) { struct tm nt; localtime_r(&now, &nt); y = nt.tm_year + 1900; }
	tm.tm_year = y - 1900; tm.tm_mon = mo; tm.tm_mday = d; tm.tm_hour = h; tm.tm_min = mi; tm.tm_sec = se; tm.tm_isdst = -1;
	time_t t = mktime(&tm);
	if (!year && t > now + DR_DAY) { tm.tm_year--; tm.tm_isdst = -1; t = mktime(&tm); }
	*out = t;
	const char *p = line + 4 + adv;
	while (*p == ' ') p++;
	while (*p && *p != ' ') p++;
	while (*p == ' ') p++;
	return p;
}

static void word(const char *p, char *out, size_t n)
{
	size_t k = 0;
	while (*p && *p != ' ' && *p != '\n' && k + 1 < n) out[k++] = *p++;
	out[k] = 0;
}

static void parse_msg(const char *m, time_t ts, DrLogins *out)
{
	const char *p;
	if ((p = strstr(m, "Accepted ")) && p[9]) {
		char method[16], user[48], from[64];
		const char *q = p + 9;
		word(q, method, sizeof method);
		const char *f = strstr(q, " for ");
		const char *fr = f ? strstr(f, " from ") : NULL;
		if (!f || !fr) return;
		char tmp[48];
		snprintf(tmp, sizeof tmp, "%.*s", (int)(fr - (f + 5) < 47 ? fr - (f + 5) : 47), f + 5);
		snprintf(user, sizeof user, "%s", tmp);
		word(fr + 6, from, sizeof from);
		DrLogin *e = add(out);
		e->ts = ts; e->ok = 1; e->kind = 0;
		snprintf(e->user, sizeof e->user, "%s", user);
		snprintf(e->from, sizeof e->from, "%s", from);
		snprintf(e->method, sizeof e->method, "%s", method);
		return;
	}
	if ((p = strstr(m, "Failed ")) && strstr(p, " for ") && strstr(p, " from ")) {
		char method[16], user[48], from[64];
		word(p + 7, method, sizeof method);
		const char *f = strstr(p, " for ");
		const char *fr = strstr(f, " from ");
		const char *u = f + 5;
		if (!strncmp(u, "invalid user ", 13)) u += 13;
		snprintf(user, sizeof user, "%.*s", (int)(fr - u < 47 ? fr - u : 47), u);
		word(fr + 6, from, sizeof from);
		DrLogin *e = add(out);
		e->ts = ts; e->ok = 0; e->kind = 0;
		snprintf(e->user, sizeof e->user, "%s", user);
		snprintf(e->from, sizeof e->from, "%s", from);
		snprintf(e->method, sizeof e->method, "%s", method);
		return;
	}
	if (strstr(m, "sudo") && (strstr(m, "incorrect password attempt") || (strstr(m, "pam_unix(sudo:auth): authentication failure")))) {
		const char *u = strstr(m, " user=");
		DrLogin *e = add(out);
		e->ts = ts; e->ok = 0; e->kind = 2;
		if (u) word(u + 6, e->user, sizeof e->user);
		else {
			const char *sd = strstr(m, "sudo");
			const char *colon = strstr(sd, ": ");
			if (colon) { colon += 2; while (*colon == ' ') colon++; word(colon, e->user, sizeof e->user); }
		}
		return;
	}
	if ((p = strstr(m, "COMMAND=")) && strstr(m, "sudo")) {
		/* sudo:    pake : TTY=pts/0 ; PWD=/home/pake ; USER=root ; COMMAND=/usr/bin/apt update */
		const char *sd = strstr(m, "sudo");
		const char *colon = strstr(sd, ": ");
		if (!colon) return;
		colon += 2;
		while (*colon == ' ') colon++;
		char user[48];
		word(colon, user, sizeof user);
		DrLogin *e = add(out);
		e->ts = ts; e->ok = 1; e->kind = 2;
		snprintf(e->user, sizeof e->user, "%s", user);
		snprintf(e->detail, sizeof e->detail, "%.*s", (int)strcspn(p + 8, "\n"), p + 8);
		return;
	}
	if (strstr(m, "FAILED LOGIN")) {
		DrLogin *e = add(out);
		e->ts = ts; e->ok = 0; e->kind = 1;
		const char *f = strstr(m, " FOR ");
		if (f) word(f + 5, e->user, sizeof e->user);
		const char *fr = strstr(m, " FROM ");
		if (fr) word(fr + 6, e->from, sizeof e->from);
		return;
	}
	if ((p = strstr(m, "session opened for user ")) && (strstr(m, "(login:session)") || strstr(m, "gdm-password") || strstr(m, "lightdm") || strstr(m, "pomelo-dm") || strstr(m, "(su:session)") || strstr(m, "(su-l:session)"))) {
		DrLogin *e = add(out);
		e->ts = ts; e->ok = 1; e->kind = 1;
		word(p + 24, e->user, sizeof e->user);
		char *c = strchr(e->user, '(');
		if (c) *c = 0;
		snprintf(e->method, sizeof e->method, "console");
		return;
	}
}

int dr_parse_authlog(const char *text, int year, DrLogins *out)
{
	int before = out->n;
	for (const char *l = text; *l; ) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		if (len > 20 && len < 2000) {
			char line[2048];
			memcpy(line, l, len);
			line[len] = 0;
			time_t ts;
			const char *m = parse_time(line, year, &ts);
			if (m) parse_msg(m, ts, out);
		}
		if (!nl) break;
		l = nl + 1;
	}
	return out->n - before;
}

void dr_login_stats(const DrLogins *l, time_t now, DrLoginStat *st)
{
	memset(st, 0, sizeof *st);
	/* 每個來源的失敗時間（只看 ssh／console 的失敗） */
	struct { char ip[64]; int n24; int max10; time_t win[64]; int nw; } src[64];
	int ns = 0;
	for (int i = 0; i < l->n; i++) {
		const DrLogin *e = &l->v[i];
		if (e->ts < now - DR_DAY || e->ts > now + 3600) {
			if (e->ok && e->kind != 2 && e->ts >= now - 7 * DR_DAY) {   /* 異常時間登入看 7 天 */
				struct tm tm; localtime_r(&e->ts, &tm);
				if (tm.tm_hour < 6) st->night_ok++;
			}
			continue;
		}
		if (e->ok) {
			if (e->kind == 2) st->sudo_24h++; else { st->ok_24h++; struct tm tm; localtime_r(&e->ts, &tm); if (tm.tm_hour < 6) st->night_ok++; }
			continue;
		}
		if (e->kind == 2) continue;
		st->fails_24h++;
		int k = -1;
		for (int j = 0; j < ns; j++) if (!strcmp(src[j].ip, e->from)) k = j;
		if (k < 0 && ns < 64) { k = ns++; memset(&src[k], 0, sizeof src[k]); snprintf(src[k].ip, sizeof src[k].ip, "%s", e->from); }
		if (k < 0) continue;
		src[k].n24++;
		/* 10 分鐘視窗（日誌是由舊到新；保守起見自己維持一個環） */
		if (src[k].nw < 64) src[k].win[src[k].nw++] = e->ts;
		else { memmove(src[k].win, src[k].win + 1, 63 * sizeof(time_t)); src[k].win[63] = e->ts; }
		int c = 0;
		for (int w = 0; w < src[k].nw; w++) if (e->ts - src[k].win[w] <= 600 && e->ts >= src[k].win[w]) c++;
		if (c > src[k].max10) src[k].max10 = c;
	}
	for (int j = 0; j < ns; j++) {
		if (src[j].n24 > st->top_fails) { st->top_fails = src[j].n24; snprintf(st->top_ip, sizeof st->top_ip, "%s", src[j].ip); }
		if (src[j].max10 >= 10 || src[j].n24 >= 30) st->brute = 1;
	}
}
