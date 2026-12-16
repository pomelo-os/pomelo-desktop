/* SPDX-License-Identifier: GPL-3.0-or-later */
/* virus-cli.c — 病毒掃描的命令列（給小柚與排程用，不開視窗；掃描本身唯讀，絕不自動刪除或隔離）
 *
 *   pomelo-doctor --scan-virus 範圍 [--machine] [--notify] [--quiet]
 *        範圍：home（家目錄）、downloads（下載資料夾）、external（外接裝置）或一個絕對路徑的資料夾
 *        引擎與畫面版相同：clamscan（nice／ionice 調低優先權），掃完寫 virus.last_scan／virus.last_found。
 *        結束碼：0 沒找到、1 找到可疑的檔案、2 掃描失敗、3 沒有安裝 ClamAV、4 找不到範圍、5 還沒有病毒碼、130 被中斷
 *        --machine：每行一筆、欄位用 Tab（S 開始、P 進度、F 找到、D 完成、E 錯誤），給小柚解析
 *   pomelo-doctor --quarantine-virus 檔案 [病毒名稱]   把檔案搬到隔離區（可還原），只允許家目錄與外接裝置底下的一般檔案
 *   pomelo-doctor --virus-schedule 範圍 daily|weekly HH:MM [星期]   建立使用者層級的 systemd 定時器（範圍：home downloads external）
 *   pomelo-doctor --virus-schedule-list [--machine] / --virus-schedule-remove 範圍
 * 測試：POMELO_CLAMAV_DB（假病毒碼資料夾）、POMELO_DOCTOR_UNIT_DIR（假的 systemd 使用者單元資料夾；設了就不呼叫 systemctl）、
 *      POMELO_DOCTOR_BIN（單元檔裡的 ExecStart 程式路徑）、POMELO_DOCTOR_NOTIFY_FILE（通知文字寫進這個檔，不連 D-Bus）。 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <pomelo-check.h>
#include "doctor.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

static const char *vq_dir(char *out, size_t n)
{
	const char *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
	if (x && *x) snprintf(out, n, "%s/pomelo/quarantine", x);
	else snprintf(out, n, "%s/.local/share/pomelo/quarantine", h ? h : "/tmp");
	return out;
}

time_t dr_virus_db_time(void)
{
	const char *dir = getenv("POMELO_CLAMAV_DB");
	if (!dir || !*dir) dir = "/var/lib/clamav";
	static const char *const f[] = { "daily.cld", "daily.cvd" };
	struct stat st;
	for (size_t i = 0; i < LEN(f); i++) {
		char p[600];
		snprintf(p, sizeof p, "%s/%s", dir, f[i]);
		if (!stat(p, &st) && st.st_size > 1000) return st.st_mtime;
	}
	return 0;
}

/* 範圍名稱 → 資料夾；0＝成功 */
int dr_virus_scope(const char *scope, char *out, size_t n)
{
	const char *h = getenv("HOME");
	if (!scope || !*scope || !h || h[0] != '/') return -1;
	if (!strcmp(scope, "home")) { snprintf(out, n, "%s", h); return 0; }
	if (!strcmp(scope, "downloads")) {
		char *o = pm_run("xdg-user-dir DOWNLOAD 2>/dev/null");
		if (o && *o == '/') { o[strcspn(o, "\n")] = 0; if (strcmp(o, h)) { snprintf(out, n, "%s", o); free(o); return 0; } }
		free(o);
		snprintf(out, n, "%s/下載", h);
		if (access(out, F_OK)) snprintf(out, n, "%s/Downloads", h);
		return 0;
	}
	if (!strcmp(scope, "external")) {
		const char *u = getenv("USER");
		const char *t = getenv("POMELO_DOCTOR_MEDIA");   /* 測試用 */
		if (t && *t) snprintf(out, n, "%s", t); else snprintf(out, n, "/media/%s", u ? u : "");
		return 0;
	}
	if (scope[0] == '/') { snprintf(out, n, "%s", scope); return 0; }
	return -1;
}

/* 隔離：搬到隔離區、拿掉所有權限、記下原本的位置（畫面版與命令列共用） */
int dr_virus_quarantine(const char *path, const char *sig)
{
	char dir[1024], dst[1400], info[1500], mk[1100];
	vq_dir(dir, sizeof dir);
	snprintf(mk, sizeof mk, "%s", dir);
	for (char *p = mk + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(mk, 0700); *p = '/'; }
	mkdir(mk, 0700);
	const char *base = strrchr(path, '/');
	snprintf(dst, sizeof dst, "%s/%ld-%s", dir, (long)time(NULL), base ? base + 1 : path);
	if (rename(path, dst)) {
		if (errno != EXDEV) return -1;
		int in = open(path, O_RDONLY), out = in >= 0 ? open(dst, O_WRONLY | O_CREAT | O_EXCL, 0600) : -1;
		char b[65536];
		ssize_t k;
		int ok = in >= 0 && out >= 0;
		while (ok && (k = read(in, b, sizeof b)) > 0) if (write(out, b, (size_t)k) != k) ok = 0;
		if (in >= 0) close(in);
		if (out >= 0) close(out);
		if (!ok || unlink(path)) { unlink(dst); return -1; }
	}
	chmod(dst, 0);
	snprintf(info, sizeof info, "%s.info", dst);
	FILE *f = fopen(info, "w");
	if (f) { fprintf(f, "path=%s\nsig=%s\ndate=%ld\n", path, sig ? sig : "", (long)time(NULL)); fclose(f); }
	return 0;
}

/* 路徑是資料：控制字元換成 ? */
static void clean(char *s) { for (; *s; s++) if ((unsigned char)*s < 0x20 || *s == 0x7f) *s = '?'; }

static volatile sig_atomic_t g_stop;
static volatile pid_t g_child;
static void on_term(int sig) { (void)sig; g_stop = 1; if (g_child > 0) { kill(-g_child, SIGTERM); kill(g_child, SIGTERM); } }   /* 掃描程式在自己的行程群組裡：整組一起停 */

static long now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec; }

static void notify_text(const char *title, const char *body)
{
	const char *nf = getenv("POMELO_DOCTOR_NOTIFY_FILE");
	if (nf && *nf) { FILE *f = fopen(nf, "a"); if (f) { fprintf(f, "%s\n%s\n", title, body); fclose(f); } return; }
	DrAlert a;
	memset(&a, 0, sizeof a);
	snprintf(a.key, sizeof a.key, "virus-scan");
	snprintf(a.title, sizeof a.title, "%s", title);
	snprintf(a.body, sizeof a.body, "%s", body);
	snprintf(a.page, sizeof a.page, "virus");
	dr_notify_send(&a);
}

static int scan_cmd(const char *scope, int machine, int quiet, int notify)
{
	char path[1024];
	int rc = 0;
	if (dr_virus_scope(scope, path, sizeof path)) {
		if (machine) printf("E\tnopath\t%s\n", scope ? scope : ""); else fprintf(stderr, "%s\n", _("不認得的掃描範圍（可以用 home、downloads、external 或一個資料夾的完整路徑）"));
		return 4;
	}
	if (!pm_have("clamscan")) {
		if (machine) printf("E\tnoclam\t\n"); else fprintf(stderr, "%s\n", _("還沒有安裝病毒掃描（ClamAV）。請到主機醫生的「病毒掃描」頁安裝。"));
		if (notify) notify_text(_("病毒掃描沒有執行"), _("還沒有安裝病毒掃描（ClamAV）。按這裡到「病毒掃描」頁安裝。"));
		return 3;
	}
	struct stat st;
	if (stat(path, &st) || !S_ISDIR(st.st_mode) || access(path, R_OK | X_OK)) {
		if (machine) printf("E\tnopath\t%s\n", path); else fprintf(stderr, "%s\n", _("找不到這個位置（外接裝置要先插上並打開）"));
		if (notify) notify_text(_("病毒掃描沒有執行"), _("找不到要掃描的位置（外接裝置要先插上並打開）。"));
		return 4;
	}
	time_t db = dr_virus_db_time();
	if (!db) {   /* 沒有病毒碼：clamscan 一定失敗，直接說明 */
		if (machine) printf("E\tnodb\t\n"); else fprintf(stderr, "%s\n", _("還沒有病毒碼，請先到「病毒掃描」頁下載病毒碼"));
		if (notify) notify_text(_("病毒掃描沒有執行"), _("還沒有病毒碼。按這裡到「病毒掃描」頁下載。"));
		return 5;
	}
	int dbdays = db ? (int)((time(NULL) - db) / 86400) : -1;
	char dbd[32] = "";
	if (db) { struct tm tm; localtime_r(&db, &tm); strftime(dbd, sizeof dbd, "%Y-%m-%d", &tm); }
	char shown[1100];
	snprintf(shown, sizeof shown, "%s", path);
	clean(shown);
	if (machine) printf("S\t%s\t%s\t%d\n", shown, dbd, dbdays);
	else if (!quiet) { printf(_("開始掃描：%s（優先權已調低，可能需要幾分鐘到更久）\n"), shown); if (db) printf(_("病毒碼更新於 %s\n"), dbd); }
	fflush(stdout);

	const char *h = getenv("HOME");
	char models[1100], qdir[1024], qex[1100];
	snprintf(models, sizeof models, "--exclude-dir=^%s/.local/share/pomelo/assistant", h ? h : "/nonexistent");
	vq_dir(qdir, sizeof qdir);
	snprintf(qex, sizeof qex, "--exclude-dir=^%s", qdir);
	int fd[2];
	if (pipe(fd)) return 2;
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_term;   /* 不加 SA_RESTART：讀輸出時收到停止要馬上醒來 */
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	pid_t pid = fork();
	if (pid == 0) {
		setpgid(0, 0);
		signal(SIGTERM, SIG_DFL); signal(SIGINT, SIG_DFL);
		dup2(fd[1], 1);
		close(fd[0]); close(fd[1]);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
		execlp("nice", "nice", "-n", "19", "ionice", "-c", "3", "clamscan", "-r", "--stdout", "--no-summary",
		       "--max-filesize=100M", "--max-scansize=300M", models, qex, path, (char *)NULL);
		execlp("nice", "nice", "-n", "19", "clamscan", "-r", "--stdout", "--no-summary", "--max-filesize=100M",
		       "--max-scansize=300M", models, qex, path, (char *)NULL);
		_exit(127);
	}
	close(fd[1]);
	if (pid < 0) { close(fd[0]); return 2; }
	setpgid(pid, pid);
	g_child = pid;
	FILE *in = fdopen(fd[0], "r");
	char *line = NULL;
	size_t cap = 0;
	long files = 0, t0 = now_s(), lastp = t0;
	int nhit = 0;
	char hits_sig[200][1];   /* 只為了限制最多列出 200 筆 */
	(void)hits_sig;
	while (in && !g_stop && getline(&line, &cap, in) > 0) {
		line[strcspn(line, "\n")] = 0;
		char *c = strrchr(line, ':');
		if (!c || c[1] != ' ') continue;
		files++;
		size_t vl = strlen(c + 2);
		if (vl > 6 && !strcmp(c + 2 + vl - 6, " FOUND")) {
			*c = 0;
			c[2 + vl - 6] = 0;
			char *fp = line, *sig = c + 2;
			clean(fp); clean(sig);
			nhit++;
			if (nhit <= 200) {
				if (machine) printf("F\t%s\t%s\n", sig, fp);
				else if (!quiet) printf(_("找到：%s　（%s）\n"), fp, sig);
				fflush(stdout);
			}
		}
		long t = now_s();
		if (machine && t != lastp) { printf("P\t%ld\t%ld\n", files, t - t0); fflush(stdout); lastp = t; }
	}
	if (g_stop) { kill(-pid, SIGKILL); kill(pid, SIGKILL); }   /* 已經請它停了：不再等它收尾 */
	if (in) fclose(in);
	free(line);
	int stt = 0;
	waitpid(pid, &stt, 0);
	g_child = 0;
	long el = now_s() - t0;
	if (g_stop) {
		if (machine) printf("E\tstopped\t%ld\n", files); else if (!quiet) printf(_("掃描已停止（停止前檢查了 %ld 個檔案）\n"), files);
		return 130;
	}
	if (WIFEXITED(stt) && WEXITSTATUS(stt) >= 2 && !files) {
		if (machine) printf("E\tfail\t\n"); else fprintf(stderr, "%s\n", _("掃描沒有成功完成（clamscan 發生錯誤）"));
		if (notify) notify_text(_("病毒掃描沒有成功"), _("掃描程式發生錯誤，沒有完成。"));
		return 2;
	}
	pm_conf_load();
	pm_conf_set_int("virus.last_scan", (int)time(NULL));
	pm_conf_set_int("virus.last_found", nhit);
	if (machine) printf("D\t%ld\t%ld\t%d\n", files, el, nhit);
	else if (!quiet) {
		printf(_("掃描完成：檢查了 %ld 個檔案，花了 %ld 分 %02ld 秒，找到 %d 個可疑的檔案。\n"), files, el / 60, el % 60, nhit);
		if (nhit > 200) printf("%s\n", _("（只列出前 200 個）"));
		printf("%s\n", _("這只能找出已知的病毒碼；沒有找到不代表絕對安全。我不會自動刪除或隔離任何檔案。"));
		if (dbdays >= 7) printf(_("病毒碼已經 %d 天沒更新了，建議到「病毒掃描」頁更新。\n"), dbdays);
	}
	if (notify) {
		char t[200], b[300];
		if (nhit) { snprintf(t, sizeof t, _("病毒掃描：找到 %d 個可疑的檔案"), nhit); snprintf(b, sizeof b, "%s", _("按這裡打開「病毒掃描」頁，在那裡可以隔離。我不會自動刪除任何檔案。")); }
		else { snprintf(t, sizeof t, "%s", _("病毒掃描完成：沒有發現病毒")); snprintf(b, sizeof b, _("檢查了 %ld 個檔案。只能找出已知的病毒碼，不代表絕對安全。"), files); }
		notify_text(t, b);
	}
	rc = nhit ? 1 : 0;
	return rc;
}

/* ---- 隔離（只允許家目錄與外接裝置底下的一般檔案）---- */

static int quarantine_cmd(const char *path, const char *sig)
{
	char rp[PATH_MAX], hr[PATH_MAX];
	struct stat st;
	const char *h = getenv("HOME");
	if (!path || path[0] != '/' || lstat(path, &st) || !S_ISREG(st.st_mode)) { fprintf(stderr, "%s\n", _("找不到這個檔案，或它不是一般檔案")); return 4; }
	if (!realpath(path, rp) || !h || !realpath(h, hr)) return 4;
	size_t hl = strlen(hr);
	const char *u = getenv("USER");
	char med[200], med2[200];
	const char *mt = getenv("POMELO_DOCTOR_MEDIA");
	snprintf(med, sizeof med, "%s", mt && *mt ? mt : "");
	snprintf(med2, sizeof med2, "/media/%s/", u ? u : "-");
	int ok = (!strncmp(rp, hr, hl) && rp[hl] == '/') || !strncmp(rp, med2, strlen(med2)) || (med[0] && !strncmp(rp, med, strlen(med)) && rp[strlen(med)] == '/');
	char qd[1024];
	vq_dir(qd, sizeof qd);
	if (!ok || !strncmp(rp, qd, strlen(qd))) { fprintf(stderr, "%s\n", _("只能隔離家目錄或外接裝置裡的檔案")); return 4; }
	char sg[160] = "";
	if (sig) { snprintf(sg, sizeof sg, "%s", sig); clean(sg); for (char *c = sg; *c; c++) if (*c == '\n') *c = ' '; }
	if (dr_virus_quarantine(rp, sg)) { fprintf(stderr, "%s\n", _("隔離失敗（可能沒有權限）")); return 2; }
	printf(_("已隔離：%s（可以在「病毒掃描」頁的隔離區還原）\n"), rp);
	return 0;
}

/* ---- 排程 ---- */

static const char *unit_dir(char *out, size_t n)
{
	const char *d = getenv("POMELO_DOCTOR_UNIT_DIR"), *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
	if (d && *d) snprintf(out, n, "%s", d);
	else if (x && *x) snprintf(out, n, "%s/systemd/user", x);
	else snprintf(out, n, "%s/.config/systemd/user", h ? h : "/tmp");
	return out;
}
static int use_systemctl(void) { const char *d = getenv("POMELO_DOCTOR_UNIT_DIR"); return !(d && *d); }
static int valid_scope(const char *s) { return s && (!strcmp(s, "home") || !strcmp(s, "downloads") || !strcmp(s, "external")); }
static void mkdir_p(const char *p)
{
	char b[1100];
	snprintf(b, sizeof b, "%s", p);
	for (char *c = b + 1; *c; c++) if (*c == '/') { *c = 0; mkdir(b, 0755); *c = '/'; }
	mkdir(b, 0755);
}
static void sysctl_user(const char *a, const char *b, const char *c)
{
	if (!use_systemctl()) return;
	pid_t p = fork();
	if (p == 0) {
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
		execlp("systemctl", "systemctl", "--user", a, b, c, (char *)NULL);
		_exit(127);
	}
	if (p > 0) { int st; waitpid(p, &st, 0); }
}
static const char *const wdays[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };

static int sched_add(const char *scope, const char *freq, const char *hhmm, const char *wd)
{
	int hh, mm, wdi = 0;
	if (!valid_scope(scope) || !freq || (strcmp(freq, "daily") && strcmp(freq, "weekly")) || !hhmm || sscanf(hhmm, "%d:%d", &hh, &mm) != 2 || hh < 0 || hh > 23 || mm < 0 || mm > 59) {
		fprintf(stderr, "%s\n", _("用法：pomelo-doctor --virus-schedule 範圍(home|downloads|external) daily|weekly HH:MM [星期0-6，0 是星期日]"));
		return 2;
	}
	if (wd) { wdi = atoi(wd); if (wdi < 0 || wdi > 6) return 2; }
	char dir[1024], f[1200], bin[1024] = "/usr/bin/pomelo-doctor";
	const char *eb = getenv("POMELO_DOCTOR_BIN");
	if (eb && *eb) snprintf(bin, sizeof bin, "%s", eb);
	else { ssize_t k = readlink("/proc/self/exe", bin, sizeof bin - 1); if (k > 0) bin[k] = 0; else snprintf(bin, sizeof bin, "/usr/bin/pomelo-doctor"); }
	unit_dir(dir, sizeof dir);
	mkdir_p(dir);
	snprintf(f, sizeof f, "%s/pomelo-doctor-virus-%s.service", dir, scope);
	FILE *o = fopen(f, "w");
	if (!o) { fprintf(stderr, "%s\n", _("無法寫入單元檔")); return 2; }
	fprintf(o, "[Unit]\nDescription=Pomelo Host Doctor: scheduled virus scan (%s)\n\n[Service]\nType=oneshot\n"
	           "ExecStart=%s --scan-virus %s --notify --quiet\nNice=19\nIOSchedulingClass=idle\nCPUSchedulingPolicy=idle\nTimeoutStartSec=6h\n", scope, bin, scope);
	fclose(o);
	snprintf(f, sizeof f, "%s/pomelo-doctor-virus-%s.timer", dir, scope);
	o = fopen(f, "w");
	if (!o) { fprintf(stderr, "%s\n", _("無法寫入單元檔")); return 2; }
	if (!strcmp(freq, "weekly"))
		fprintf(o, "[Unit]\nDescription=Pomelo Host Doctor: scheduled virus scan (%s, weekly)\n\n[Timer]\nOnCalendar=%s *-*-* %02d:%02d:00\nRandomizedDelaySec=5min\nPersistent=true\n\n[Install]\nWantedBy=timers.target\n", scope, wdays[wdi], hh, mm);
	else
		fprintf(o, "[Unit]\nDescription=Pomelo Host Doctor: scheduled virus scan (%s, daily)\n\n[Timer]\nOnCalendar=*-*-* %02d:%02d:00\nRandomizedDelaySec=5min\nPersistent=true\n\n[Install]\nWantedBy=timers.target\n", scope, hh, mm);
	fclose(o);
	char tn[160];
	snprintf(tn, sizeof tn, "pomelo-doctor-virus-%s.timer", scope);
	sysctl_user("daemon-reload", NULL, NULL);
	sysctl_user("enable", "--now", tn);
	printf(_("已建立排程：%s\n"), tn);
	return 0;
}

static int sched_remove(const char *scope)
{
	if (!valid_scope(scope)) return 2;
	char dir[1024], f[1200], tn[160];
	unit_dir(dir, sizeof dir);
	snprintf(tn, sizeof tn, "pomelo-doctor-virus-%s.timer", scope);
	sysctl_user("disable", "--now", tn);
	snprintf(f, sizeof f, "%s/%s", dir, tn);
	int had = !unlink(f);
	snprintf(f, sizeof f, "%s/pomelo-doctor-virus-%s.service", dir, scope);
	unlink(f);
	sysctl_user("daemon-reload", NULL, NULL);
	if (!had) { fprintf(stderr, "%s\n", _("沒有這個排程")); return 4; }
	printf("%s\n", _("已取消排程"));
	return 0;
}

static int sched_list(int machine)
{
	static const char *const sc[] = { "home", "downloads", "external" };
	char dir[1024], f[1200];
	int n = 0;
	unit_dir(dir, sizeof dir);
	for (int i = 0; i < 3; i++) {
		snprintf(f, sizeof f, "%s/pomelo-doctor-virus-%s.timer", dir, sc[i]);
		FILE *in = fopen(f, "r");
		if (!in) continue;
		char l[300], cal[200] = "";
		while (fgets(l, sizeof l, in)) if (!strncmp(l, "OnCalendar=", 11)) { snprintf(cal, sizeof cal, "%s", l + 11); cal[strcspn(cal, "\n")] = 0; }
		fclose(in);
		n++;
		if (machine) printf("T\t%s\t%s\n", sc[i], cal);
		else printf("%s\t%s\n", sc[i], cal);
	}
	if (!n && !machine) printf("%s\n", _("目前沒有病毒掃描排程"));
	return 0;
}

/* -1＝不是病毒掃描的命令列 */
int dr_virus_cli(int argc, char **argv)
{
	int machine = 0, quiet = 0, notify = 0;
	const char *cmd = NULL, *a1 = NULL, *a2 = NULL, *a3 = NULL, *a4 = NULL;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--machine")) machine = 1;
		else if (!strcmp(a, "--quiet") || !strcmp(a, "-q")) quiet = 1;
		else if (!strcmp(a, "--notify")) notify = 1;
		else if (!cmd && (!strcmp(a, "--scan-virus") || !strcmp(a, "--quarantine-virus") || !strcmp(a, "--virus-schedule") || !strcmp(a, "--virus-schedule-list") || !strcmp(a, "--virus-schedule-remove"))) {
			cmd = a;
			const char **v[4] = { &a1, &a2, &a3, &a4 };
			for (int k = 0; k < 4 && i + 1 < argc && strncmp(argv[i + 1], "--", 2); k++) *v[k] = argv[++i];
		}
	}
	if (!cmd) return -1;
	setlocale(LC_ALL, "");
	if (!strcmp(cmd, "--scan-virus")) return scan_cmd(a1, machine, quiet, notify);
	if (!strcmp(cmd, "--quarantine-virus")) return quarantine_cmd(a1, a2);
	if (!strcmp(cmd, "--virus-schedule")) return sched_add(a1, a2, a3, a4);
	if (!strcmp(cmd, "--virus-schedule-list")) return sched_list(machine);
	return sched_remove(a1);
}
