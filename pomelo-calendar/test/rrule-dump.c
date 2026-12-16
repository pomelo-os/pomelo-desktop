/* 從標準輸入讀「時區|全天|開始|結束|RRULE|例外|範圍起|範圍迄」，印出展開的每一次（該時區的牆上時間）。給 rrule-diff.py 比對 python-dateutil 用 */
#include "../cal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static time_t iso(const char *tz, const char *s)
{
	int y, m, d, h = 0, mi = 0;
	sscanf(s, "%d-%d-%dT%d:%d", &y, &m, &d, &h, &mi);
	return cal_tz_make(tz, y, m, d, h, mi, 0);
}
int main(void)
{
	char line[2000];
	while (fgets(line, sizeof line, stdin)) {
		char *f[8], *p = line;
		line[strcspn(line, "\n")] = 0;
		int n = 0;
		for (; n < 8; n++) { f[n] = p; char *q = strchr(p, '|'); if (!q) { n++; break; } *q = 0; p = q + 1; }
		if (n < 8) { puts("ERR"); continue; }
		CalEvent *e = cal_ev_new();
		int allday = atoi(f[1]);
		if (allday) {
			int y, m, d, y2, m2, d2;
			sscanf(f[2], "%d-%d-%d", &y, &m, &d); sscanf(f[3], "%d-%d-%d", &y2, &m2, &d2);
			cal_ev_set_allday(e, cal_days_from_civil(y, m, d), cal_days_from_civil(y2, m2, d2));
		} else cal_ev_set_times(e, f[0], iso(f[0], f[2]), iso(f[0], f[3]));
		cal_ev_set(&e->rrule, f[4]);
		for (char *t = strtok(f[5], ","); t; t = strtok(NULL, ",")) cal_ev_add_ex(e, allday ? cal_local_midnight(cal_days_from_civil(atoi(t), atoi(t + 5), atoi(t + 8))) : iso(f[0], t));
		CalInstList l = { 0 };
		cal_expand(e, iso(allday ? NULL : f[0], f[6]), iso(allday ? NULL : f[0], f[7]), &l);
		for (int i = 0; i < l.n; i++) {
			struct tm tm;
			cal_tz_break(allday ? NULL : f[0], l.v[i].s, &tm);
			printf("%04d-%02d-%02dT%02d:%02d%s", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, i + 1 < l.n ? "," : "");
		}
		putchar('\n');
		cal_list_free(&l);
		cal_ev_free(e);
	}
	return 0;
}
