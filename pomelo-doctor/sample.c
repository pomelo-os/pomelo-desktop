/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sample.c — 採樣：讀幾個數字就結束（不常駐）。由 systemd 使用者定時器、登入、或開啟程式時補採樣呼叫。
 *
 * 全部是讀 /proc、/sys 與幾個小檔，只有「失敗服務數」與「開機耗時」會執行外部指令（systemctl --failed；
 * systemd-analyze time，每次開機只跑一次）。預算：< 300 ms、PSS < 5 MB。 */
#include "doctor.h"
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <glob.h>
#include <dbus/dbus.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/wait.h>

static double readnum(const char *p)
{
	char *t = dr_slurp(p, NULL);
	if (!t) return -1;
	double v = atof(t);
	free(t);
	return v;
}

static void collect_disks(DrSample *s)
{
	char p[300];
	char *t = dr_slurp(dr_path(p, sizeof p, "/proc/mounts"), NULL);
	if (!t) return;
	char seen[16][64];
	int ns = 0;
	for (char *l = t; *l && s->nmnt < DR_MAXMNT; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		char dev[200], mp[200], fs[40];
		if (sscanf(l, "%199s %199s %39s", dev, mp, fs) == 3) {
			/* 只算真的磁碟：來源是 /dev 底下、不是 loop（snap）、檔案系統是常見的 */
			int real = !strncmp(dev, "/dev/", 5) && strncmp(dev, "/dev/loop", 9) && strncmp(dev, "/dev/ram", 8) && strncmp(dev, "/dev/zram", 9);
			static const char *fss[] = { "ext4", "ext3", "ext2", "xfs", "btrfs", "f2fs", "vfat", "exfat", "ntfs", "ntfs3", "zfs", "jfs", "reiserfs" };
			int okfs = 0;
			for (size_t i = 0; i < LEN(fss); i++) if (!strcmp(fs, fss[i])) okfs = 1;
			if (!strcmp(fs, "zfs")) real = 1;
			if (real && okfs && strncmp(mp, "/snap", 5) && strncmp(mp, "/var/lib/docker", 15) && strncmp(mp, "/run", 4) && strncmp(mp, "/var/snap", 9)) {
				int dup = 0;
				for (int i = 0; i < ns; i++) if (!strcmp(seen[i], dev)) dup = 1;   /* btrfs 子磁區：同一個來源只算一次 */
				if (!dup && ns < 16) {
					snprintf(seen[ns++], 64, "%s", dev);
					/* \040 之類的跳脫（掛載點有空白）；這裡簡單處理 */
					for (char *q = mp; *q; q++) if (*q == '\\' && !strncmp(q, "\\040", 4)) { *q = ' '; memmove(q + 1, q + 4, strlen(q + 4) + 1); }
					double tot, av;
					if (dr_disk_stat(mp, &tot, &av, NULL) == 0) {
						int i = s->nmnt++;
						snprintf(s->mnt[i].path, sizeof s->mnt[i].path, "%s", mp);
						s->mnt[i].total = tot;
						s->mnt[i].avail = av;
					}
				}
			}
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
}

static double max_temp(void)
{
	double best = -1;
	char pat[300];
	glob_t g;
	const char *pats[] = { "/sys/class/thermal/thermal_zone*/temp", "/sys/class/hwmon/hwmon*/temp*_input" };
	for (int k = 0; k < 2; k++) {
		dr_path(pat, sizeof pat, pats[k]);
		if (glob(pat, 0, NULL, &g) == 0) {
			for (size_t i = 0; i < g.gl_pathc; i++) {
				double v = readnum(g.gl_pathv[i]) / 1000.0;
				if (v > 1 && v < 125 && v > best) best = v;
			}
			globfree(&g);
		}
	}
	return best;
}

static double battery_health(void)
{
	char pat[300];
	glob_t g;
	double best = -1;
	dr_path(pat, sizeof pat, "/sys/class/power_supply/BAT*");
	if (glob(pat, 0, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc; i++) {
			char a[400], b[400];
			snprintf(a, sizeof a, "%s/energy_full", g.gl_pathv[i]);
			snprintf(b, sizeof b, "%s/energy_full_design", g.gl_pathv[i]);
			double f = readnum(a), d = readnum(b);
			if (f <= 0 || d <= 0) {
				snprintf(a, sizeof a, "%s/charge_full", g.gl_pathv[i]);
				snprintf(b, sizeof b, "%s/charge_full_design", g.gl_pathv[i]);
				f = readnum(a); d = readnum(b);
			}
			if (f > 0 && d > 0) { double h = 100.0 * f / d; if (h > 100) h = 100; if (h > best) best = h; }
		}
		globfree(&g);
	}
	return best;
}

static int count_installed_deb(void)
{
	char p[300];
	char *t = dr_slurp(dr_path(p, sizeof p, "/var/lib/dpkg/status"), NULL);
	if (!t) return -1;
	int n = 0;
	for (const char *q = t; (q = strstr(q, "Status: install ok installed")); q += 20) n++;
	free(t);
	return n;
}

static int pending_updates(void)
{
	char p[300];
	char *t = dr_slurp(dr_path(p, sizeof p, "/var/lib/update-notifier/updates-available"), NULL);
	if (!t) return -1;
	int n = -1;
	for (char *l = t; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		int v;
		if (sscanf(l, "%d update", &v) == 1) { n = v; break; }
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
	return n;
}

double dr_parse_secs(const char *s)
{
	double tot = 0;
	const char *p = s;
	while (*p) {
		while (*p == ' ') p++;
		if (!*p) break;
		char *e;
		double v = strtod(p, &e);
		if (e == p) { p++; continue; }
		if (!strncmp(e, "min", 3)) { tot += v * 60; p = e + 3; }
		else if (!strncmp(e, "ms", 2)) { tot += v / 1000; p = e + 2; }
		else if (!strncmp(e, "us", 2)) { tot += v / 1e6; p = e + 2; }
		else if (*e == 's') { tot += v; p = e + 1; }
		else if (*e == 'h') { tot += v * 3600; p = e + 1; }
		else p = e;
	}
	return tot;
}

int dr_parse_analyze_time(const char *text, double *kernel, double *user, double *total)
{
	*kernel = *user = *total = -1;
	const char *l = strstr(text, "Startup finished in");
	if (!l) return -1;
	char line[400];
	snprintf(line, sizeof line, "%.*s", (int)strcspn(l + 20, "\n"), l + 20);
	char *eq = strstr(line, " = ");
	if (eq) { *total = dr_parse_secs(eq + 3); *eq = 0; }
	/* 「5.3s (firmware) + 4.1s (loader) + 2.4s (kernel) + 1min 14.2s (userspace)」：用 + 切開，每段是「時間 (名稱)」 */
	char *sp = NULL;
	for (char *piece = strtok_r(line, "+", &sp); piece; piece = strtok_r(NULL, "+", &sp)) {
		char *lp = strchr(piece, '(');
		if (!lp) continue;
		char val[100];
		snprintf(val, sizeof val, "%.*s", (int)(lp - piece < 99 ? lp - piece : 99), piece);
		if (!strncmp(lp, "(kernel)", 8)) *kernel = dr_parse_secs(val);
		else if (!strncmp(lp, "(userspace)", 11)) *user = dr_parse_secs(val);
	}
	return (*kernel >= 0 || *user >= 0 || *total >= 0) ? 0 : -1;
}

static double boot_time_once(const char *dir)
{
	char id[80] = "", cur[80] = "", p[300];
	char *t = dr_slurp(dr_path(p, sizeof p, "/proc/sys/kernel/random/boot_id"), NULL);
	if (t) { snprintf(cur, sizeof cur, "%.*s", (int)strcspn(t, "\n"), t); free(t); }
	if (!cur[0]) return -1;
	dr_state_get(dir, "boot_id", id, sizeof id);
	if (!strcmp(id, cur)) return -1;
	if (!dr_have("systemd-analyze")) return -1;
	const char *av[] = { "systemd-analyze", "time", NULL };
	char *out = dr_cmd(av, 4000);
	if (!out) return -1;
	double k, u, tot;
	double v = -1;
	if (dr_parse_analyze_time(out, &k, &u, &tot) == 0) {
		if (k >= 0 && u >= 0) v = k + u; else if (tot >= 0) v = tot;
	}
	free(out);
	if (v >= 0) dr_state_set(dir, "boot_id", cur);
	return v;
}

void dr_sample_collect(DrSample *s, const DrConf *c)
{
	memset(s, 0, sizeof *s);
	s->boot_s = s->bat_health = s->temp = -1;
	s->upd = s->pkgs = s->risk = -1;
	s->ts = time(NULL);
	collect_disks(s);
	char p[300];
	char *t = dr_slurp(dr_path(p, sizeof p, "/proc/meminfo"), NULL);
	if (t) {
		double mt = 0, ma = 0, st = 0, sf = 0;
		for (char *l = t; *l; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			if (!strncmp(l, "MemTotal:", 9)) mt = atof(l + 9);
			else if (!strncmp(l, "MemAvailable:", 13)) ma = atof(l + 13);
			else if (!strncmp(l, "SwapTotal:", 10)) st = atof(l + 10);
			else if (!strncmp(l, "SwapFree:", 9)) sf = atof(l + 9);
			if (!nl) break;
			l = nl + 1;
		}
		free(t);
		s->mem_total = mt / 1024; s->mem_avail = ma / 1024; s->swap_total = st / 1024; s->swap_used = (st - sf) / 1024;
	}
	t = dr_slurp(dr_path(p, sizeof p, "/proc/loadavg"), NULL);
	if (t) { s->load1 = atof(t); free(t); }
	s->ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
	if (s->ncpu < 1) s->ncpu = 1;
	t = dr_slurp(dr_path(p, sizeof p, "/proc/uptime"), NULL);
	if (t) { s->uptime_s = atof(t); free(t); }
	s->temp = max_temp();
	s->bat_health = battery_health();
	s->upd = pending_updates();
	s->pkgs = count_installed_deb();
	struct utsname un;
	if (uname(&un) == 0) snprintf(s->kernel, sizeof s->kernel, "%s", un.release);
	/* 失敗的服務 */
	if (dr_have("systemctl") && !getenv("POMELO_DOCTOR_NOSYSTEMD")) {
		const char *av[] = { "systemctl", "--failed", "--no-legend", "--plain", "--no-pager", "--quiet", NULL };
		char *out = dr_cmd(av, 2500);
		if (out) {
			int n = 0;
			size_t fl = 0;
			for (char *l = out; *l; ) {
				char *nl = strchr(l, '\n');
				if (nl) *nl = 0;
				char u[80];
				if (sscanf(l, "%79s", u) == 1 && strlen(u) > 2) {
					n++;
					char *dot = strrchr(u, '.');
					if (dot && !strcmp(dot, ".service")) *dot = 0;
					if (fl + strlen(u) + 2 < sizeof s->failed_names) fl += snprintf(s->failed_names + fl, sizeof s->failed_names - fl, "%s%s", fl ? "," : "", u);
				}
				if (!nl) break;
				l = nl + 1;
			}
			free(out);
			s->failed = n;
		}
	}
	const char *dir = dr_dir();
	if (dir && c) s->boot_s = boot_time_once(dir);
	if (c && c->names) dr_top_mem_names(s->top, sizeof s->top);
}

/* ---------------------------------------------------------------- 通知 */

/* 這個問題最近 hours 小時內通知過嗎？沒有回傳 1（可以發） */
int dr_alert_check(const char *dir, const char *key, time_t now, int hours)
{
	char p[600], k[100];
	dr_pct_enc(key, k, sizeof k);
	snprintf(p, sizeof p, "state-alert-%s", k);
	char last[40];
	dr_state_get(dir, p, last, sizeof last);
	return !(last[0] && now - atol(last) < (time_t)hours * 3600);
}

void dr_alert_mark(const char *dir, const char *key, time_t now)
{
	char p[600], k[100], v[40];
	dr_pct_enc(key, k, sizeof k);
	snprintf(p, sizeof p, "state-alert-%s", k);
	snprintf(v, sizeof v, "%ld", (long)now);
	dr_state_set(dir, p, v);
}

int dr_alert_throttle(const char *dir, const char *key, time_t now, int hours)
{
	if (!dr_alert_check(dir, key, now, hours)) return 0;
	dr_alert_mark(dir, key, now);
	return 1;
}

static const char *const important_svc[] = { "ssh", "sshd", "docker", "nginx", "apache2", "httpd", "postgresql", "mysql", "mariadb", "mysqld", "cron", "crond",
                                             "NetworkManager", "ufw", "firewalld", "fail2ban", "cups", "libvirtd" };

int dr_alerts_from_sample(const DrSample *s, const DrFindings *sec, const DrLoginStat *ls, DrAlert *out, int max)
{
	int n = 0;
	(void)sec;
	for (int i = 0; i < s->nmnt && n < max; i++) {
		if (s->mnt[i].total <= 0) continue;
		double pct = 100.0 * s->mnt[i].avail / s->mnt[i].total;
		if (pct < 5.0) {
			DrAlert *a = &out[n++];
			snprintf(a->key, sizeof a->key, "disk:%s", s->mnt[i].path);
			snprintf(a->title, sizeof a->title, _("磁碟快滿了：%s 只剩 %.0f%%"), s->mnt[i].path, pct);
			snprintf(a->body, sizeof a->body, _("只剩 %.1f GB 可用。按這裡看看磁碟用量與預測。"), s->mnt[i].avail / 1073741824.0);
			snprintf(a->page, sizeof a->page, "trend");
		}
	}
	if (ls && ls->brute && n < max) {
		DrAlert *a = &out[n++];
		snprintf(a->key, sizeof a->key, "ssh-brute");
		snprintf(a->title, sizeof a->title, "%s", _("有人在猜你的 SSH 密碼"));
		snprintf(a->body, sizeof a->body, _("%s 嘗試登入失敗 %d 次。按這裡看安全總覽。"), ls->top_ip[0] ? ls->top_ip : _("某個來源"), ls->top_fails);
		snprintf(a->page, sizeof a->page, "security");
	}
	if (ls && !ls->brute && ls->fails_24h >= 50 && n < max) {
		DrAlert *a = &out[n++];
		snprintf(a->key, sizeof a->key, "fail-surge");
		snprintf(a->title, sizeof a->title, "%s", _("登入失敗的次數暴增"));
		snprintf(a->body, sizeof a->body, _("過去 24 小時有 %d 次登入失敗。按這裡看安全總覽。"), ls->fails_24h);
		snprintf(a->page, sizeof a->page, "security");
	}
	if (s->failed_names[0]) {
		char tmp[sizeof s->failed_names];
		snprintf(tmp, sizeof tmp, "%s", s->failed_names);
		char *sp = NULL;
		for (char *u = strtok_r(tmp, ",", &sp); u && n < max; u = strtok_r(NULL, ",", &sp)) {
			int imp = 0;
			for (size_t i = 0; i < LEN(important_svc); i++) if (!strcmp(u, important_svc[i])) imp = 1;
			if (!imp) continue;
			DrAlert *a = &out[n++];
			snprintf(a->key, sizeof a->key, "svc:%s", u);
			snprintf(a->title, sizeof a->title, _("重要服務失敗了：%s"), u);
			snprintf(a->body, sizeof a->body, "%s", _("按這裡看診斷建議。"));
			snprintf(a->page, sizeof a->page, "diagnose");
		}
	}
	return n;
}

/* 發通知；點通知就開啟 pomelo-doctor。傳送完之後留一個子行程等最多 40 秒的點擊（程式本身已經結束，不常駐） */
int dr_notify_send(const DrAlert *a)
{
	DBusError err;
	dbus_error_init(&err);
	DBusConnection *bus = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
	if (!bus) { dbus_error_free(&err); return -1; }
	dbus_connection_set_exit_on_disconnect(bus, FALSE);
	DBusMessage *m = dbus_message_new_method_call("org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "Notify");
	const char *app = "pomelo-doctor", *icon = "pomelo-doctor", *title = a->title, *body = a->body;
	dbus_uint32_t rep = 0;
	dbus_int32_t timeout = 30000;
	DBusMessageIter it, arr, dict;
	dbus_message_iter_init_append(m, &it);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &app);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &rep);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &icon);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &title);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &body);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &arr);
	const char *k = "default", *lbl = "open";
	dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &k);
	dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &lbl);
	dbus_message_iter_close_container(&it, &arr);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
	dbus_message_iter_close_container(&it, &dict);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &timeout);
	DBusMessage *r = dbus_connection_send_with_reply_and_block(bus, m, 3000, &err);
	dbus_message_unref(m);
	if (!r) { dbus_error_free(&err); dbus_connection_close(bus); dbus_connection_unref(bus); return -1; }
	dbus_uint32_t id = 0;
	dbus_message_get_args(r, NULL, DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID);
	dbus_message_unref(r);
	if (fflush(NULL)) {}
	pid_t p = fork();
	if (p == 0) {
		setsid();
		dbus_bus_add_match(bus, "type='signal',interface='org.freedesktop.Notifications'", NULL);
		dbus_connection_flush(bus);
		time_t end = time(NULL) + 40;
		int clicked = 0;
		while (time(NULL) < end && !clicked) {
			dbus_connection_read_write(bus, 1000);
			DBusMessage *msg;
			while ((msg = dbus_connection_pop_message(bus))) {
				if (dbus_message_is_signal(msg, "org.freedesktop.Notifications", "ActionInvoked")) {
					dbus_uint32_t nid = 0;
					const char *key = NULL;
					dbus_message_get_args(msg, NULL, DBUS_TYPE_UINT32, &nid, DBUS_TYPE_STRING, &key, DBUS_TYPE_INVALID);
					if (nid == id) clicked = 1;
				} else if (dbus_message_is_signal(msg, "org.freedesktop.Notifications", "NotificationClosed")) {
					dbus_uint32_t nid = 0;
					dbus_message_get_args(msg, NULL, DBUS_TYPE_UINT32, &nid, DBUS_TYPE_INVALID);
					if (nid == id) end = 0;
				}
				dbus_message_unref(msg);
			}
		}
		if (clicked) {
			char self[400] = "pomelo-doctor";
			ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
			if (n > 0) self[n] = 0;
			execl(self, self, "--page", a->page, (char *)NULL);
		}
		_exit(0);
	}
	dbus_connection_close(bus);
	dbus_connection_unref(bus);
	return 0;
}

/* ---------------------------------------------------------------- 執行 */

/* 每天一次的採樣順便叫 pomelo-backup --notify-check（沒裝就略過；它自己看設定與節流，不新增常駐行程） */
static void dr_backup_notify_check(void)
{
	if (access("/usr/bin/pomelo-backup", X_OK) && access("/usr/local/bin/pomelo-backup", X_OK)) return;
	pid_t p = fork();
	if (p == 0) {
		int dn = open("/dev/null", O_RDWR);
		if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); }
		execlp("pomelo-backup", "pomelo-backup", "--notify-check", (char *)NULL);
		_exit(127);
	}
	if (p > 0) { int st; waitpid(p, &st, 0); }
}

int dr_sample_run(const DrConf *c, int force, int login)
{
	const char *dir = dr_dir();
	if (!dir) return -1;
	time_t now = time(NULL);
	if (!force) {
		if (c->interval == 0) return 0;
		if (c->interval == 2 && !login) return 0;
		char last[40];
		dr_state_get(dir, "last_sample", last, sizeof last);
		if (last[0] && now - atol(last) < (login ? 6 * 3600 : 20 * 3600)) return 0;
	}
	DrSample s;
	dr_sample_collect(&s, c);
	DrSecResult sr;
	memset(&sr, 0, sizeof sr);
	dr_security_scan(&sr, DR_SEC_LIGHT);
	s.risk = sr.risk;
	if (dr_store_add_sample(dir, &s) != 0) { dr_sec_free(&sr); return -1; }
	char v[40];
	snprintf(v, sizeof v, "%ld", (long)s.ts);
	dr_state_set(dir, "last_sample", v);
	/* 修剪：每天一次（歷史只有幾百行，讀進來很快） */
	char lp[40];
	dr_state_get(dir, "last_prune", lp, sizeof lp);
	if (!lp[0] || now - atol(lp) > DR_DAY) {
		dr_store_prune(dir, c->keep_days, (long)c->max_kb * 1024, now);
		snprintf(v, sizeof v, "%ld", (long)now);
		dr_state_set(dir, "last_prune", v);
	}
	/* 通知 */
	if (c->notify) {
		DrAlert al[12];
		int n = dr_alerts_from_sample(&s, &sr.f, &sr.ls, al, 12);
		for (int i = 0; i < n; i++)
			if (dr_alert_check(dir, al[i].key, now, 24) && dr_notify_send(&al[i]) == 0) dr_alert_mark(dir, al[i].key, now);
		dr_backup_notify_check();   /* 太久沒備份／備份用的硬碟太久沒接上：由 pomelo-backup 自己通知（24 小時節流），這裡只是叫它看一次 */
	}
	dr_sec_free(&sr);
	return 0;
}
