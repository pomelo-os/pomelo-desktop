/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cli.c — 命令列：--add、--list、--today、--import、--export、--delete，以及背景提醒 --daemon */
#define _GNU_SOURCE
#include <pomelo.h>
#include "app.h"
#include <dbus/dbus.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/timerfd.h>
#include <sys/wait.h>

static void usage(void)
{
	printf("%s\n\n", _("pomelo-calendar — Pomelo 行事曆"));
	printf("%s\n", _("用法："));
	puts("  pomelo-calendar                         開啟行事曆");
	puts("  pomelo-calendar 檔案.ics                匯入 .ics（開啟匯入對話窗）");
	puts("  pomelo-calendar --import 檔案.ics [--calendar 名稱]");
	puts("  pomelo-calendar --export 檔案.ics [--calendar 名稱]");
	puts("  pomelo-calendar --add \"標題\" --start 時間 [--end 時間 | --duration 分鐘] [--allday]");
	puts("                  [--location 地點] [--notes 備註] [--remind N[m|h|d]]... [--calendar 名稱]");
	puts("                  [--repeat daily|weekly|monthly|yearly] [--every N] [--count N] [--until 日期]");
	puts("  pomelo-calendar --list [--from 時間] [--to 時間] [--calendar 名稱] [--json]");
	puts("  pomelo-calendar --today [--json]        今天的行程");
	puts("  pomelo-calendar --delete UID            刪除整個行程");
	puts("  pomelo-calendar --show UID[@開始時刻]    開啟行事曆並選到那個行程");
	puts("  pomelo-calendar --sync                  與 CalDAV 伺服器同步（有設定帳號時）");
	puts("  pomelo-calendar --caldav-add 名稱 網址 帳號 [--subscribe]   新增 CalDAV 帳號（密碼從標準輸入讀一行，不放在命令列）；");
	puts("                  --subscribe：把帳號底下找到的行事曆全部訂閱並同步");
	puts("  pomelo-calendar --daemon                背景提醒（由 pomelo-session 啟動）");
	puts("  pomelo-calendar --help");
	puts("");
	puts("時間格式：2026-11-14 15:00、2026-11-14T15:00、2026-11-14（全天）、15:00（今天）、today、tomorrow 09:30、+2h、+30m、+3d");
	puts("--list 預設列出今天起七天；--json 輸出 JSON 陣列。--remind 可重複，例如 --remind 10m --remind 1d（預設無提醒）。");
}

/* ---------------------------------------------------------------- JSON */

static void jstr(const char *s)
{
	putchar('"');
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
		if (*p == '"' || *p == '\\') { putchar('\\'); putchar(*p); }
		else if (*p == '\n') fputs("\\n", stdout);
		else if (*p == '\r') fputs("\\r", stdout);
		else if (*p == '\t') fputs("\\t", stdout);
		else if (*p < 0x20) printf("\\u%04x", *p);
		else putchar(*p);
	}
	putchar('"');
}

static int cmp_inst(const void *a, const void *b)
{
	const CalInst *x = a, *y = b;
	if (x->s != y->s) return x->s < y->s ? -1 : 1;
	return strcmp(x->e->summary ? x->e->summary : "", y->e->summary ? y->e->summary : "");
}

/* 收集範圍內所有（可見）行事曆的行程 */
static void collect(time_t from, time_t to, int only_cal, CalInstList *l)
{
	for (int c = 0; c < g_ncal; c++) {
		if (only_cal >= 0 && c != only_cal) continue;
		for (int i = 0; i < g_cals[c].nev; i++) cal_expand(g_cals[c].ev[i], from, to, l);
	}
	if (l->n) qsort(l->v, l->n, sizeof(CalInst), cmp_inst);
}

static int do_list(time_t from, time_t to, int only_cal, int json)
{
	CalInstList l = { 0 };
	collect(from, to, only_cal, &l);
	if (json) {
		puts("[");
		for (int i = 0; i < l.n; i++) {
			const CalInst *in = &l.v[i];
			char a[40], b[40];
			app_iso(in->s, a, sizeof a);
			app_iso(in->t, b, sizeof b);
			fputs("  {\"uid\": ", stdout); jstr(in->e->uid);
			fputs(", \"title\": ", stdout); jstr(in->e->summary);
			if (in->e->allday) {
				int y, m, d, y2, m2, d2;
				cal_civil_from_days(in->sday, &y, &m, &d);
				cal_civil_from_days(in->eday, &y2, &m2, &d2);
				printf(", \"allday\": true, \"start\": \"%04d-%02d-%02d\", \"end\": \"%04d-%02d-%02d\"", y, m, d, y2, m2, d2);
			} else printf(", \"allday\": false, \"start\": \"%s\", \"end\": \"%s\"", a, b);
			printf(", \"start_epoch\": %ld, \"end_epoch\": %ld", (long)in->s, (long)in->t);
			fputs(", \"location\": ", stdout); jstr(in->e->location);
			fputs(", \"notes\": ", stdout); jstr(in->e->desc);
			fputs(", \"calendar\": ", stdout); jstr(g_cals[in->e->cal].name);
			printf(", \"recurring\": %s, \"reminders\": [", in->e->rrule ? "true" : "false");
			for (int k = 0; k < in->e->nal; k++) printf("%s%d", k ? ", " : "", in->e->al[k].secs_before / 60);
			printf("]}%s\n", i + 1 < l.n ? "," : "");
		}
		puts("]");
	} else if (!l.n) puts(_("沒有行程"));
	else {
		static const char *wd[] = { "日", "一", "二", "三", "四", "五", "六" };
		int lastday = -1;
		for (int i = 0; i < l.n; i++) {
			const CalInst *in = &l.v[i];
			int day = in->e->allday ? in->sday : cal_local_day(in->s);
			if (day != lastday) {
				int y, m, d;
				cal_civil_from_days(day, &y, &m, &d);
				printf("%04d-%02d-%02d（%s）\n", y, m, d, wd[cal_weekday(day)]);
				lastday = day;
			}
			char r[40];
			app_fmt_range(in, r, sizeof r);
			printf("  %-11s %s", r, in->e->summary);
			if (in->e->location) printf("　@%s", in->e->location);
			printf("　[%s]\n", g_cals[in->e->cal].name);
		}
	}
	cal_list_free(&l);
	return 0;
}

/* 5、10m、2h、1d → 秒 */
static int parse_remind(const char *s)
{
	char *e;
	long v = strtol(s, &e, 10);
	if (e == s || v < 0) return -1;
	long mult = *e == 'h' ? 3600 : *e == 'd' ? 86400 : *e == 'w' ? 604800 : 60;
	if (*e && !strchr("mhdw", *e)) return -1;
	return (int)(v * mult);
}

int cli_main(int argc, char **argv)
{
	if (argc < 2) return -1;
	const char *a1 = argv[1];
	if (!strcmp(a1, "--help") || !strcmp(a1, "-h")) { usage(); return 0; }
	if (!strcmp(a1, "--daemon")) return daemon_main();
	int isdash = a1[0] == '-';
	if (!isdash) return -1;   /* 檔案名稱：交給介面 */
	static const char *gui_flags[] = { "--show", "--popover", "--settings", "--icon", NULL };
	for (int i = 0; gui_flags[i]; i++) if (!strcmp(a1, gui_flags[i])) return -1;
	setlocale(LC_ALL, "");
	pm_conf_load();
	app_load();

	const char *title = NULL, *start = NULL, *end = NULL, *loc = NULL, *notes = NULL, *calname = NULL, *from = NULL, *to = NULL;
	const char *import = NULL, *exportf = NULL, *del = NULL, *repeat = NULL, *until = NULL;
	int duration = -1, allday = 0, json = 0, list = 0, today = 0, every = 1, count = 0, sync = 0, subscribe = 0;
	const char *acc_name = NULL, *acc_url = NULL, *acc_user = NULL;
	int reminds[16], nrem = 0;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		const char *v = i + 1 < argc ? argv[i + 1] : NULL;
		if (!strcmp(a, "--add") && v) { title = v; i++; }
		else if (!strcmp(a, "--start") && v) { start = v; i++; }
		else if (!strcmp(a, "--end") && v) { end = v; i++; }
		else if (!strcmp(a, "--duration") && v) { duration = atoi(v); i++; }
		else if (!strcmp(a, "--allday")) allday = 1;
		else if (!strcmp(a, "--location") && v) { loc = v; i++; }
		else if (!strcmp(a, "--notes") && v) { notes = v; i++; }
		else if (!strcmp(a, "--calendar") && v) { calname = v; i++; }
		else if (!strcmp(a, "--remind") && v) {
			int s = parse_remind(v);
			if (s < 0) { fprintf(stderr, "pomelo-calendar: --remind %s\n", _("格式不對（例：10、10m、1h、1d）")); return 2; }
			if (nrem < 16) reminds[nrem++] = s;
			i++;
		}
		else if (!strcmp(a, "--repeat") && v) { repeat = v; i++; }
		else if (!strcmp(a, "--every") && v) { every = atoi(v); i++; }
		else if (!strcmp(a, "--count") && v) { count = atoi(v); i++; }
		else if (!strcmp(a, "--until") && v) { until = v; i++; }
		else if (!strcmp(a, "--list")) list = 1;
		else if (!strcmp(a, "--today")) { list = 1; today = 1; }
		else if (!strcmp(a, "--from") && v) { from = v; i++; }
		else if (!strcmp(a, "--to") && v) { to = v; i++; }
		else if (!strcmp(a, "--json")) json = 1;
		else if (!strcmp(a, "--import") && v) { import = v; i++; }
		else if (!strcmp(a, "--export") && v) { exportf = v; i++; }
		else if (!strcmp(a, "--delete") && v) { del = v; i++; }
		else if (!strcmp(a, "--sync")) sync = 1;
		else if (!strcmp(a, "--caldav-add") && i + 3 < argc) { acc_name = argv[i + 1]; acc_url = argv[i + 2]; acc_user = argv[i + 3]; i += 3; }
		else if (!strcmp(a, "--subscribe")) subscribe = 1;
		else { fprintf(stderr, "pomelo-calendar: %s %s\n%s\n", _("不認得的選項"), a, _("用 --help 看用法")); return 2; }
	}
	time_t now = time(NULL);
	int ci = -1;
	if (calname) {
		ci = app_cal_index(calname);
		if (ci < 0) { fprintf(stderr, "pomelo-calendar: %s：%s\n", _("找不到行事曆"), calname); return 2; }
	}
	if (import) {
		int t = ci >= 0 ? ci : app_cal_index(pm_conf_get("calendar.default", ""));
		if (t < 0) t = 0;
		int n = app_import(t, import);
		if (n < 0) { fprintf(stderr, "pomelo-calendar: %s %s\n", _("匯入失敗："), import); return 1; }
		printf(_("已匯入 %d 筆行程到「%s」\n"), n, g_cals[t].name);
		return 0;
	}
	if (exportf) {
		int t = ci >= 0 ? ci : 0;
		if (cal_export_file(&g_cals[t], exportf)) { fprintf(stderr, "pomelo-calendar: %s %s\n", _("匯出失敗："), exportf); return 1; }
		printf(_("已匯出「%s」到 %s\n"), g_cals[t].name, exportf);
		return 0;
	}
	if (del) {
		int c;
		if (!app_find_event(del, 0, 0, &c)) { fprintf(stderr, "pomelo-calendar: %s %s\n", _("找不到行程"), del); return 1; }
		return app_delete_event(c, del) ? 1 : 0;
	}
	if (acc_name) {
		CalAccount accs[8], a;
		int na = caldav_accounts(accs, 8);
		memset(&a, 0, sizeof a);
		snprintf(a.name, sizeof a.name, "%s", acc_name);
		snprintf(a.url, sizeof a.url, "%s", acc_url);
		snprintf(a.user, sizeof a.user, "%s", acc_user);
		if (fgets(a.pass, sizeof a.pass, stdin)) a.pass[strcspn(a.pass, "\r\n")] = 0;   /* 密碼從標準輸入：不進命令列 */
		a.enabled = 1;
		int slot = na;
		for (int i = 0; i < na; i++) if (!strcmp(accs[i].name, a.name)) slot = i;
		if (slot >= 8) { fprintf(stderr, "pomelo-calendar: %s\n", _("帳號太多了")); return 1; }
		accs[slot] = a;
		if (slot == na) na++;
		CalRemote rm[32];
		char msg[400];
		int nr = caldav_discover(&a, rm, 32, msg, sizeof msg);
		puts(msg);
		if (nr < 0) return 1;
		if (caldav_save_accounts(accs, na)) { fprintf(stderr, "pomelo-calendar: %s\n", _("存不了帳號設定")); return 1; }
		for (int i = 0; i < nr; i++) {
			printf("  [%d] %s  %s\n", i + 1, rm[i].name, rm[i].url);
			if (!subscribe) continue;
			int ex = -1;
			for (int k = 0; k < g_ncal; k++) if (g_cals[k].remote && !strcmp(g_cals[k].remote, rm[i].url)) ex = k;
			if (ex < 0) {
				CalCal *c = cal_new(&g_cals, &g_ncal, rm[i].name, 0);
				free(c->remote); c->remote = strdup(rm[i].url);
				free(c->account); c->account = strdup(a.name);
				int fd = cal_store_lock();
				cal_store_save(c);
				cal_store_unlock(fd);
				ex = (int)(c - g_cals);
			}
			char m2[400];
			caldav_sync(ex, m2, sizeof m2);
			printf("  → %s\n", m2);
		}
		memset(&a, 0, sizeof a);
		memset(accs, 0, sizeof accs);
		return 0;
	}
	if (sync) {
		char msg[400];
		int r = caldav_push_all(msg, sizeof msg);
		puts(msg);
		return r < 0 ? 1 : 0;
	}
	if (list) {
		time_t f, t;
		int ad;
		struct tm nt;
		localtime_r(&now, &nt);
		time_t midnight = cal_tz_make(NULL, nt.tm_year + 1900, nt.tm_mon + 1, nt.tm_mday, 0, 0, 0);
		if (from) { if (!cal_parse_datetime(from, &f, &ad, now)) { fprintf(stderr, "pomelo-calendar: --from %s\n", _("時間格式不對")); return 2; } }
		else f = midnight;
		if (from && ad) { /* 日期：從那天 00:00 */ }
		if (today) t = f + 86400;
		else if (to) {
			if (!cal_parse_datetime(to, &t, &ad, now)) { fprintf(stderr, "pomelo-calendar: --to %s\n", _("時間格式不對")); return 2; }
			if (ad) t += 86400;   /* 只給日期：包含那一天 */
		} else t = f + 7 * 86400;
		if (today) {
			/* 今天：用日期算，避開夏令時間的 23／25 小時 */
			int d0 = cal_local_day(f);
			t = cal_local_midnight(d0 + 1);
		}
		return do_list(f, t, ci, json);
	}
	if (title) {
		if (!start) { fprintf(stderr, "pomelo-calendar: --add %s --start\n", _("需要")); return 2; }
		time_t s, e = 0;
		int ad;
		if (!cal_parse_datetime(start, &s, &ad, now)) { fprintf(stderr, "pomelo-calendar: --start %s\n", _("時間格式不對")); return 2; }
		CalEvent *ev = cal_ev_new();
		cal_ev_gen_uid(ev);
		cal_ev_set(&ev->summary, title);
		cal_ev_set(&ev->location, loc);
		cal_ev_set(&ev->desc, notes);
		if (ad || allday) {
			int sd = cal_local_day(s), ed = sd + 1;
			if (end) {
				int ad2;
				if (!cal_parse_datetime(end, &e, &ad2, now)) { fprintf(stderr, "pomelo-calendar: --end %s\n", _("時間格式不對")); return 2; }
				ed = cal_local_day(e) + 1;   /* 結束日包含在內 */
			}
			cal_ev_set_allday(ev, sd, ed);
		} else {
			if (end) { int ad2; if (!cal_parse_datetime(end, &e, &ad2, now)) { fprintf(stderr, "pomelo-calendar: --end %s\n", _("時間格式不對")); return 2; } }
			else e = s + 60 * (duration > 0 ? duration : pm_conf_int("calendar.duration", 60));
			if (e < s) { fprintf(stderr, "pomelo-calendar: %s\n", _("結束時間早於開始時間")); return 2; }
			cal_ev_set_times(ev, cal_tz_system()[0] ? cal_tz_system() : NULL, s, e);
		}
		for (int i = 0; i < nrem; i++) cal_ev_add_alarm(ev, reminds[i]);
		if (repeat) {
			int fq = !strcmp(repeat, "daily") ? 1 : !strcmp(repeat, "weekly") ? 2 : !strcmp(repeat, "monthly") ? 3 : !strcmp(repeat, "yearly") ? 4 : 0;
			if (!fq) { fprintf(stderr, "pomelo-calendar: --repeat daily|weekly|monthly|yearly\n"); return 2; }
			time_t ut = 0; int uday = 0;
			if (until) { int ad2; if (!cal_parse_datetime(until, &ut, &ad2, now)) { fprintf(stderr, "pomelo-calendar: --until %s\n", _("時間格式不對")); return 2; } uday = cal_local_day(ut); }
			free(ev->rrule);
			ev->rrule = cal_rule_make(fq, every < 1 ? 1 : every, fq == 2 ? 1 << cal_weekday(cal_local_day(s)) : 0, count, 0, uday, 0, 0);
		}
		int t = ci >= 0 ? ci : app_cal_index(pm_conf_get("calendar.default", ""));
		if (t < 0) t = 0;
		int r = app_put_event(t, ev);
		if (r) { fprintf(stderr, "pomelo-calendar: %s\n", _("寫入失敗")); cal_ev_free(ev); return 1; }
		char sa[40];
		app_iso(ev->start, sa, sizeof sa);
		printf(_("已新增「%s」（%s）到「%s」\n"), title, ev->allday ? _("全天") : sa, g_cals[t].name);
		printf("uid: %s\n", ev->uid);
		cal_ev_free(ev);
		return 0;
	}
	usage();
	return 2;
}

/* ---------------------------------------------------------------- 背景提醒 */

static char state_path[PATH_MAX];
#define MAX_FIRED 4096
static struct { char key[400]; time_t at; } fired[MAX_FIRED];
static int nfired;
static time_t last_check;

static void state_load(void)
{
	snprintf(state_path, sizeof state_path, "%s/calendar-alarms.state", cal_state_dir());
	FILE *f = fopen(state_path, "r");
	if (!f) return;
	char line[600];
	time_t now = time(NULL);
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = 0;
		if (!strncmp(line, "last ", 5)) last_check = atol(line + 5);
		else if (!strncmp(line, "fired ", 6) && nfired < MAX_FIRED) {
			char *sp = strchr(line + 6, ' ');
			if (!sp) continue;
			*sp = 0;
			time_t at = atol(line + 6);
			if (now - at > 10 * 86400) continue;   /* 十天前的紀錄不用留 */
			fired[nfired].at = at;
			snprintf(fired[nfired++].key, sizeof fired[0].key, "%s", sp + 1);
		}
	}
	fclose(f);
}

static void state_save(void)
{
	char tmp[PATH_MAX + 8];
	snprintf(tmp, sizeof tmp, "%s.tmp", state_path);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	fprintf(f, "last %ld\n", (long)last_check);
	for (int i = 0; i < nfired; i++) fprintf(f, "fired %ld %s\n", (long)fired[i].at, fired[i].key);
	fflush(f);
	fsync(fileno(f));
	fclose(f);
	rename(tmp, state_path);
}

static int was_fired(const char *key)
{
	for (int i = 0; i < nfired; i++) if (!strcmp(fired[i].key, key)) return 1;
	return 0;
}

static void mark_fired(const char *key, time_t now)
{
	if (nfired >= MAX_FIRED) { memmove(fired, fired + MAX_FIRED / 2, sizeof fired[0] * (MAX_FIRED / 2)); nfired = MAX_FIRED / 2; }
	snprintf(fired[nfired].key, sizeof fired[0].key, "%s", key);
	fired[nfired++].at = now;
}

static DBusConnection *bus;
static struct { unsigned id; char key[420]; } nmap[64];
static int nnmap;

int notify_send(const char *summary, const char *body, const char *icon, const char *action_label, unsigned *id_out)
{
	if (!bus) return -1;
	DBusMessage *m = dbus_message_new_method_call("org.freedesktop.Notifications", "/org/freedesktop/Notifications",
	                                              "org.freedesktop.Notifications", "Notify");
	const char *app = "pomelo-calendar";
	dbus_uint32_t rep = 0;
	dbus_int32_t timeout = 20000;
	DBusMessageIter it, arr, dict;
	dbus_message_iter_init_append(m, &it);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &app);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &rep);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &icon);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &summary);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &body);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &arr);
	if (action_label) {
		const char *k = "default";
		dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &k);
		dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &action_label);
	}
	dbus_message_iter_close_container(&it, &arr);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
	dbus_message_iter_close_container(&it, &dict);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &timeout);
	DBusError err;
	dbus_error_init(&err);
	DBusMessage *r = dbus_connection_send_with_reply_and_block(bus, m, 3000, &err);
	dbus_message_unref(m);
	if (!r) { dbus_error_free(&err); return -1; }
	dbus_uint32_t id = 0;
	dbus_message_get_args(r, NULL, DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID);
	dbus_message_unref(r);
	if (id_out) *id_out = id;
	return 0;
}

static void spawn_show(const char *key)
{
	/* key = uid|開始時刻|秒數；開啟行事曆 --show uid@開始時刻 */
	char uid[400], arg[420];
	snprintf(uid, sizeof uid, "%s", key);
	char *p = strchr(uid, '|');
	long st = 0;
	if (p) { *p = 0; st = atol(p + 1); }
	snprintf(arg, sizeof arg, "%s@%ld", uid, st);
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		execlp("pomelo-calendar", "pomelo-calendar", "--show", arg, (char *)NULL);
		_exit(127);
	}
	if (pid > 0) { int st2; waitpid(pid, &st2, WNOHANG); }
}

static void reap(int sig) { (void)sig; while (waitpid(-1, NULL, WNOHANG) > 0) {} }

static void bus_connect(void)
{
	if (bus) return;
	DBusError err;
	dbus_error_init(&err);
	bus = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
	if (!bus) { dbus_error_free(&err); return; }
	dbus_connection_set_exit_on_disconnect(bus, FALSE);
	dbus_bus_add_match(bus, "type='signal',interface='org.freedesktop.Notifications',member='ActionInvoked'", &err);
	dbus_error_free(&err);
}

static void bus_drain(void)
{
	if (!bus) return;
	DBusMessage *m;
	while ((m = dbus_connection_pop_message(bus))) {
		if (dbus_message_is_signal(m, "org.freedesktop.Notifications", "ActionInvoked")) {
			dbus_uint32_t id;
			const char *act;
			if (dbus_message_get_args(m, NULL, DBUS_TYPE_UINT32, &id, DBUS_TYPE_STRING, &act, DBUS_TYPE_INVALID))
				for (int i = 0; i < nnmap; i++) if (nmap[i].id == id) { spawn_show(nmap[i].key); break; }
		}
		dbus_message_unref(m);
	}
	if (!dbus_connection_get_is_connected(bus)) { dbus_connection_close(bus); dbus_connection_unref(bus); bus = NULL; }
}

/* 睡到「下一個提醒／同步時間」、行事曆檔案有變動、通知被點選，或時鐘被調整（休眠醒來、手動改時間）為止。
 * 不再固定每 30 秒醒一次：沒有事件時整個行程完全不動。
 * deadline 是絕對的牆上時間（CLOCK_REALTIME 的 timerfd），休眠中到期的也會在醒來時立刻觸發 */
static void wait_events(int tfd, int ifd, time_t deadline)
{
	struct itimerspec its = { .it_value = { .tv_sec = deadline > 0 ? deadline : 1 } };
	if (tfd >= 0) timerfd_settime(tfd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &its, NULL);
	bus_drain();
	struct pollfd p[3];
	int n = 0, bi = -1, bfd;
	if (tfd >= 0) p[n++] = (struct pollfd){ tfd, POLLIN, 0 };
	if (ifd >= 0) p[n++] = (struct pollfd){ ifd, POLLIN, 0 };
	if (bus && dbus_connection_get_unix_fd(bus, &bfd)) { bi = n; p[n++] = (struct pollfd){ bfd, POLLIN, 0 }; }
	/* 沒有 timerfd（很舊的核心）或沒有通知匯流排時才用逾時：匯流排之後會重連，每分鐘試一次 */
	int to = tfd < 0 ? 30000 : bus ? -1 : 60000;
	if (poll(p, n, to) <= 0) return;
	char buf[4096];
	for (int i = 0; i < n; i++) {
		if (!(p[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
		if (i == bi) { dbus_connection_read_write(bus, 0); bus_drain(); }
		else { ssize_t r = read(p[i].fd, buf, sizeof buf); (void)r; }   /* timerfd／inotify：只要清掉，醒來後整個重算 */
	}
}

static void describe(const CalDue *d, time_t now, char *out, size_t n)
{
	char rng[40], when[80] = "";
	app_fmt_range(&d->in, rng, sizeof rng);
	struct tm tm, nt;
	localtime_r(&d->in.s, &tm);
	localtime_r(&now, &nt);
	if (d->in.e->allday) {
		if (cal_local_day(d->in.s) == cal_local_day(now)) snprintf(when, sizeof when, "%s", _("今天・全天"));
		else snprintf(when, sizeof when, "%d/%d・%s", tm.tm_mon + 1, tm.tm_mday, _("全天"));
	} else if (d->in.s <= now && d->in.t > now && d->in.s != d->in.t) snprintf(when, sizeof when, "%s %s", _("進行中"), rng);
	else if (cal_local_day(d->in.s) == cal_local_day(now)) snprintf(when, sizeof when, "%s %s", _("今天"), rng);
	else snprintf(when, sizeof when, "%d/%d %s", tm.tm_mon + 1, tm.tm_mday, rng);
	if (d->in.e->location && *d->in.e->location) snprintf(out, n, "%s\n%s", when, d->in.e->location);
	else snprintf(out, n, "%s", when);
	if (now - d->fire > 120) {   /* 錯過的（例如睡眠中） */
		size_t l = strlen(out);
		snprintf(out + l, n - l, "\n%s", _("（電腦休眠或關機時錯過的提醒）"));
	}
}

int daemon_main(void)
{
	setlocale(LC_ALL, "");
	pm_conf_load();
	/* 只跑一個 */
	char lockp[PATH_MAX];
	snprintf(lockp, sizeof lockp, "%s/calendar-daemon.lock", cal_state_dir());
	int lfd = open(lockp, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lfd < 0 || flock(lfd, LOCK_EX | LOCK_NB) < 0) return 0;
	struct sigaction sa = { .sa_handler = reap, .sa_flags = SA_RESTART | SA_NOCLDSTOP };
	sigaction(SIGCHLD, &sa, NULL);
	app_load();
	state_load();
	time_t now = time(NULL);
	if (!last_check) last_check = now - 1;
	long sync_every = pm_conf_int("calendar.sync_minutes", 15) * 60L;
	time_t next_sync = now + 60;
	time_t last_save = now;
	int tfd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC);
	int ifd = inotify_init1(IN_CLOEXEC);
	if (ifd >= 0 && inotify_add_watch(ifd, cal_dir(), IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_CREATE | IN_DELETE) < 0) { close(ifd); ifd = -1; }
	for (;;) {
		now = time(NULL);
		if (!bus) bus_connect();
		if (app_refresh()) { /* 行程有變：下面直接用新的 */ }
		time_t from = last_check + 1;
		if (now - from > 7 * 86400) from = now - 7 * 86400;
		if (from > now) { from = now; }   /* 時鐘往回調：重新開始看 */
		/* 一次展開「上次檢查到 15 分鐘後」：已到時間的現在提醒，還沒到的用來決定下一次醒來的時間 */
		time_t horizon = now + 900, next_fire = horizon;
		CalDue *due = NULL;
		CalCal **ptrs = malloc(sizeof(CalCal *) * (g_ncal + 1));
		for (int i = 0; i < g_ncal; i++) ptrs[i] = &g_cals[i];
		int n = cal_alarms_between(ptrs, g_ncal, from, horizon, &due);
		int failed = 0, changed = 0;
		for (int i = 0; i < n; i++) {
			if (due[i].fire > now) { if (due[i].fire < next_fire && !was_fired(due[i].key)) next_fire = due[i].fire; continue; }
			if (was_fired(due[i].key)) continue;
			time_t endt = due[i].in.t > due[i].in.s ? due[i].in.t : due[i].in.s + 60;
			if (due[i].in.e->allday) endt = due[i].in.t;
			if (endt < now - 300 && now - due[i].fire > 300) { mark_fired(due[i].key, now); changed = 1; fprintf(stderr, "[%ld] 略過已結束的行程提醒：%s\n", (long)now, due[i].in.e->summary ? due[i].in.e->summary : ""); continue; }   /* 已經結束的事：不提醒 */
			char body[600];
			describe(&due[i], now, body, sizeof body);
			unsigned id = 0;
			if (notify_send(due[i].in.e->summary && *due[i].in.e->summary ? due[i].in.e->summary : _("（無標題）"), body, "pomelo-calendar", _("開啟行事曆"), &id) == 0) {
				if (nnmap == 64) { memmove(nmap, nmap + 32, sizeof nmap[0] * 32); nnmap = 32; }
				nmap[nnmap].id = id;
				snprintf(nmap[nnmap++].key, sizeof nmap[0].key, "%s", due[i].key);
				mark_fired(due[i].key, now);
				changed = 1;
				fprintf(stderr, "[%ld] 已提醒：%s（應在 %ld 提醒%s）\n", (long)now, due[i].in.e->summary ? due[i].in.e->summary : "", (long)due[i].fire, now - due[i].fire > 120 ? "，補提醒" : "");
			} else { failed = 1; fprintf(stderr, "[%ld] 通知服務沒有回應，稍後再試\n", (long)now); }
		}
		free(due);
		free(ptrs);
		if (!failed || now - last_check > 900) last_check = now;   /* 通知服務還沒好：最多再試 15 分鐘 */
		/* 只在有提醒送出時存檔（立刻），其餘最多每 15 分鐘存一次 last_check：以前每 30 秒就 fsync 一次 */
		if (changed || now - last_save >= 900) { state_save(); last_save = now; }
		if (sync_every > 0 && now >= next_sync) {
			char msg[300];
			caldav_push_all(msg, sizeof msg);
			next_sync = now + sync_every;
		}
		if (sync_every > 0 && next_sync > now + sync_every) next_sync = now + sync_every;   /* 時鐘往回調 */
		time_t wake = next_fire;
		if (sync_every > 0 && next_sync < wake) wake = next_sync;
		if (failed && now + 30 < wake) wake = now + 30;   /* 通知服務還沒好：30 秒後再試 */
		if (ifd < 0 && now + 30 < wake) wake = now + 30;   /* 沒有 inotify：退回每 30 秒看一次檔案 */
		if (wake <= now) wake = now + 1;
		wait_events(tfd, ifd, wake);
	}
}
