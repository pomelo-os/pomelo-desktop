/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sched.c — 排程：下一次與到期計算、systemd 使用者定時器單元的產生與安裝（不常駐：時間到才由 systemd 叫起來，跑完就結束） */
#include "bk.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---- 執行外部指令（一律 argv 陣列，不經 shell） ---- */
char *bk_capture(const char *const *argv, int timeout_s, int *rc)
{
	int pf[2];
	if (pipe(pf)) return NULL;
	pid_t pid = fork();
	if (pid < 0) { close(pf[0]); close(pf[1]); return NULL; }
	if (pid == 0) {
		int dn = open("/dev/null", O_RDWR);
		dup2(dn, 0); dup2(pf[1], 1); dup2(dn, 2);
		close(pf[0]); close(pf[1]);
		setenv("LC_ALL", "C", 1);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(pf[1]);
	Sb b; sb_init(&b);
	time_t end = time(NULL) + (timeout_s > 0 ? timeout_s : 30);
	char buf[4096];
	for (;;) {
		long left = (long)(end - time(NULL));
		if (left <= 0) { kill(pid, SIGKILL); break; }
		struct pollfd pfd = { pf[0], POLLIN, 0 };
		int r = poll(&pfd, 1, (int)(left * 1000 > 1000 ? 1000 : left * 1000));
		if (r < 0 && errno == EINTR) continue;
		if (r > 0) {
			ssize_t n = read(pf[0], buf, sizeof buf);
			if (n <= 0) break;
			if (b.n < (4u << 20)) sb_addn(&b, buf, (size_t)n);
		}
	}
	close(pf[0]);
	int st = 0;
	waitpid(pid, &st, 0);
	if (rc) *rc = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
	if (!b.p) sb_add(&b, "");
	return b.p;
}
int bk_run_quiet(const char *const *argv)
{
	int rc = -1;
	char *o = bk_capture(argv, 60, &rc);
	free(o);
	return rc;
}

/* ---- 時間計算（本地時間；mktime 處理夏令時間） ---- */
static time_t at(struct tm base, int y, int mon, int mday, int h, int m)
{
	base.tm_year = y - 1900; base.tm_mon = mon; base.tm_mday = mday; base.tm_hour = h; base.tm_min = m; base.tm_sec = 0; base.tm_isdst = -1;
	return mktime(&base);
}
time_t bk_prev_slot(const BkPlan *p, time_t now)
{
	struct tm t; localtime_r(&now, &t);
	time_t c;
	switch (p->freq) {
	case BK_FREQ_HOURLY:
		c = at(t, t.tm_year + 1900, t.tm_mon, t.tm_mday, t.tm_hour, p->minute);
		if (c > now) c -= 3600;
		return c;
	case BK_FREQ_DAILY:
		c = at(t, t.tm_year + 1900, t.tm_mon, t.tm_mday, p->hour, p->minute);
		if (c > now) c = at(t, t.tm_year + 1900, t.tm_mon, t.tm_mday - 1, p->hour, p->minute);
		return c;
	case BK_FREQ_WEEKLY: {
		int wd = t.tm_wday == 0 ? 7 : t.tm_wday;
		int back = (wd - p->weekday + 7) % 7;
		c = at(t, t.tm_year + 1900, t.tm_mon, t.tm_mday - back, p->hour, p->minute);
		if (c > now) c = at(t, t.tm_year + 1900, t.tm_mon, t.tm_mday - back - 7, p->hour, p->minute);
		return c;
	}
	case BK_FREQ_MONTHLY:
		c = at(t, t.tm_year + 1900, t.tm_mon, p->monthday, p->hour, p->minute);
		if (c > now) c = at(t, t.tm_year + 1900, t.tm_mon - 1, p->monthday, p->hour, p->minute);
		return c;
	}
	return 0;
}
time_t bk_next_run(const BkPlan *p, time_t now)
{
	if (p->paused) return 0;
	time_t pr = bk_prev_slot(p, now);
	if (!pr) return 0;
	struct tm t; localtime_r(&pr, &t);
	switch (p->freq) {
	case BK_FREQ_HOURLY: return at(t, t.tm_year + 1900, t.tm_mon, t.tm_mday, t.tm_hour + 1, p->minute);
	case BK_FREQ_DAILY: return at(t, t.tm_year + 1900, t.tm_mon, t.tm_mday + 1, p->hour, p->minute);
	case BK_FREQ_WEEKLY: return at(t, t.tm_year + 1900, t.tm_mon, t.tm_mday + 7, p->hour, p->minute);
	case BK_FREQ_MONTHLY: return at(t, t.tm_year + 1900, t.tm_mon + 1, p->monthday, p->hour, p->minute);
	}
	return 0;
}
int bk_is_due(const BkPlan *p, time_t last_success, time_t now)
{
	if (p->paused) return 0;
	time_t slot = bk_prev_slot(p, now);
	if (!slot) return 0;
	time_t ref = last_success ? last_success : (time_t)p->created;
	return ref < slot;
}

/* ---- systemd 單元 ---- */
static const char *const wd_names[8] = { "", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
char *bk_oncalendar(const BkPlan *p, char *out, size_t n)
{
	out[0] = 0;
	switch (p->freq) {
	case BK_FREQ_HOURLY: snprintf(out, n, "*-*-* *:%02d:00", p->minute); break;
	case BK_FREQ_DAILY: snprintf(out, n, "*-*-* %02d:%02d:00", p->hour, p->minute); break;
	case BK_FREQ_WEEKLY: snprintf(out, n, "%s *-*-* %02d:%02d:00", wd_names[p->weekday >= 1 && p->weekday <= 7 ? p->weekday : 7], p->hour, p->minute); break;
	case BK_FREQ_MONTHLY: snprintf(out, n, "*-*-%02d %02d:%02d:00", p->monthday, p->hour, p->minute); break;
	case BK_FREQ_MOUNT: snprintf(out, n, "*:0/30"); break;   /* 沒有 udev 規則時的做法：每 30 分鐘看一次目的地有沒有插上；沒插上很快就結束（結束碼 3） */
	}
	return out;
}
char *bk_unit_service(char *out, size_t n, const char *bindir)
{
	snprintf(out, n,
		"[Unit]\n"
		"Description=Pomelo Backup: %%i\n"
		"Documentation=man:pomelo-backup(1)\n"
		"\n"
		"[Service]\n"
		"Type=oneshot\n"
		"ExecStart=%s/pomelo-backup --run %%i\n"
		"# 結束碼 1＝有警告、3＝目的地沒接上、4＝另一個備份正在跑：都不算失敗\n"
		"SuccessExitStatus=1 3 4\n"
		"# 備份用的是低優先權（程式本身也會設 nice 與 ionice idle）\n"
		"IOSchedulingClass=idle\n"
		"Nice=19\n", bindir);
	return out;
}
char *bk_unit_timer(char *out, size_t n)
{
	snprintf(out, n,
		"[Unit]\n"
		"Description=Pomelo Backup schedule: %%i\n"
		"\n"
		"[Timer]\n"
		"# 關機期間錯過的備份，開機後補跑；隨機延遲避免整點擠在一起。沒有常駐行程：時間到才叫起來，跑完就結束\n"
		"Persistent=true\n"
		"RandomizedDelaySec=10min\n"
		"AccuracySec=1min\n"
		"\n"
		"[Install]\n"
		"WantedBy=timers.target\n");
	return out;
}
char *bk_unit_dropin(const BkPlan *p, char *out, size_t n)
{
	char cal[64];
	bk_oncalendar(p, cal, sizeof cal);
	snprintf(out, n, "[Timer]\nOnCalendar=\nOnCalendar=%s\n", cal);
	return out;
}
char *bk_cron_line(const BkPlan *p, const char *bindir, char *out, size_t n)
{
	/* 沒有 systemd 的環境：crontab 一行；補跑則靠「登入時 pomelo-backup --run-all-due」 */
	switch (p->freq) {
	case BK_FREQ_HOURLY: snprintf(out, n, "%d * * * * %s/pomelo-backup --run %s", p->minute, bindir, p->id); break;
	case BK_FREQ_DAILY: snprintf(out, n, "%d %d * * * %s/pomelo-backup --run %s", p->minute, p->hour, bindir, p->id); break;
	case BK_FREQ_WEEKLY: snprintf(out, n, "%d %d * * %d %s/pomelo-backup --run %s", p->minute, p->hour, p->weekday % 7, bindir, p->id); break;
	case BK_FREQ_MONTHLY: snprintf(out, n, "%d %d %d * * %s/pomelo-backup --run %s", p->minute, p->hour, p->monthday, bindir, p->id); break;
	case BK_FREQ_MOUNT: snprintf(out, n, "*/30 * * * * %s/pomelo-backup --run %s", bindir, p->id); break;
	default: out[0] = 0;
	}
	return out;
}
int bk_have_systemd_user(void)
{
	const char *e = getenv("POMELO_BACKUP_NO_SYSTEMD");
	if (e && *e == '1') return 0;
	char b[128];
	snprintf(b, sizeof b, "/run/user/%d/systemd", (int)getuid());
	return access(b, F_OK) == 0;
}
static int write_unit(const char *dir, const char *name, const char *txt)
{
	char f[BK_PATH + 128];
	snprintf(f, sizeof f, "%s/%s", dir, name);
	return bk_write_atomic(f, txt, strlen(txt), 0644);
}
int bk_sched_install(const BkPlan *p, const char *unitdir, const char *bindir, int use_systemctl, char *err, size_t en)
{
	char buf[2048], d2[BK_PATH + 128];
	if (!bk_valid_id(p->id)) { if (err) snprintf(err, en, "%s", _("計畫代號不合法")); return -1; }
	if (bk_mkdir_p(unitdir, 0755)) { if (err) snprintf(err, en, "%s", _("無法建立 systemd 使用者單元資料夾")); return -1; }
	if (write_unit(unitdir, "pomelo-backup@.service", bk_unit_service(buf, sizeof buf, bindir)) ||
	    write_unit(unitdir, "pomelo-backup@.timer", bk_unit_timer(buf, sizeof buf))) { if (err) snprintf(err, en, "%s", _("無法寫入單元檔")); return -1; }
	snprintf(d2, sizeof d2, "%s/pomelo-backup@%s.timer.d", unitdir, p->id);
	char unit[96];
	snprintf(unit, sizeof unit, "pomelo-backup@%s.timer", p->id);
	if (p->freq == BK_FREQ_MANUAL || p->paused) {
		if (use_systemctl) { const char *a[] = { "systemctl", "--user", "disable", "--now", unit, NULL }; bk_run_quiet(a); }
		bk_sched_remove(p->id, unitdir, 0);
		if (use_systemctl) { const char *a[] = { "systemctl", "--user", "daemon-reload", NULL }; bk_run_quiet(a); }
		return 0;
	}
	if (bk_mkdir_p(d2, 0755) || write_unit(d2, "10-schedule.conf", bk_unit_dropin(p, buf, sizeof buf))) { if (err) snprintf(err, en, "%s", _("無法寫入排程")); return -1; }
	if (use_systemctl) {
		const char *a1[] = { "systemctl", "--user", "daemon-reload", NULL };
		const char *a2[] = { "systemctl", "--user", "enable", "--now", unit, NULL };
		bk_run_quiet(a1);
		if (bk_run_quiet(a2)) { if (err) snprintf(err, en, "%s", _("systemctl 無法啟用定時器（這個登入工作階段可能沒有 systemd 使用者服務）")); return -1; }
	}
	return 0;
}
int bk_sched_remove(const char *id, const char *unitdir, int use_systemctl)
{
	if (!bk_valid_id(id)) return -1;
	char d2[BK_PATH + 128], f[BK_PATH + 200], unit[96];
	snprintf(unit, sizeof unit, "pomelo-backup@%s.timer", id);
	if (use_systemctl) { const char *a[] = { "systemctl", "--user", "disable", "--now", unit, NULL }; bk_run_quiet(a); }
	snprintf(f, sizeof f, "%s/pomelo-backup@%s.timer.d/10-schedule.conf", unitdir, id);
	unlink(f);
	snprintf(d2, sizeof d2, "%s/pomelo-backup@%s.timer.d", unitdir, id);
	rmdir(d2);
	if (use_systemctl) { const char *a[] = { "systemctl", "--user", "daemon-reload", NULL }; bk_run_quiet(a); }
	return 0;
}
int bk_sched_state(const char *id, char *state, size_t n, time_t *last, time_t *next)
{
	if (!bk_have_systemd_user() || !bk_valid_id(id)) return -1;
	char unit[96];
	snprintf(unit, sizeof unit, "pomelo-backup@%s.timer", id);
	const char *a[] = { "systemctl", "--user", "show", "--timestamp=unix", "-p", "ActiveState", "-p", "LastTriggerUSec", "-p", "NextElapseUSecRealtime", unit, NULL };
	int rc = 0;
	char *o = bk_capture(a, 5, &rc);
	if (!o || rc) { free(o); return -1; }
	if (last) *last = 0;
	if (next) *next = 0;
	state[0] = 0;
	char *sv = NULL;
	for (char *l = strtok_r(o, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
		if (!strncmp(l, "ActiveState=", 12)) bk_cpy(state, n, l + 12);
		else if (!strncmp(l, "LastTriggerUSec=@", 17) && last) *last = (time_t)atol(l + 17);
		else if (!strncmp(l, "NextElapseUSecRealtime=@", 24) && next) *next = (time_t)atol(l + 24);
	}
	free(o);
	return 0;
}
