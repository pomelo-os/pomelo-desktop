/* SPDX-License-Identifier: GPL-3.0-or-later */
/* virus.h — 病毒掃描（ClamAV）：從 pomelo-system.c 的「病毒掃描」頁原樣搬來（掃描範圍、進度、隔離與還原、更新病毒碼、
 * virus.last_scan／virus.last_found 的讀寫），用 libpomelo 的 pm_ui_* 元件畫；引擎只有 clamscan／freshclam 兩個外部指令。
 * 搬過來之後系統設定那邊的頁面已刪除（兩邊不各留一份）。 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <sys/wait.h>

static char jstatus[512];          /* 管理員工作的結果訊息（原本的 status） */
static pid_t job;
static char job_title[256];
static void (*job_done)(int ok);

static int has_polkit_agent(void)
{
	static const char *agents[] = { "pomelo-polkit", "polkit-gnome-au", "lxpolkit", "lxqt-policykit-", "polkit-kde-auth",
	                                "polkit-mate-aut", "gnome-shell", "xfce-polkit" };
	DIR *d = opendir("/proc");
	struct dirent *e;
	int found = 0;
	while (d && (e = readdir(d)) && !found) {
		if (!isdigit((unsigned char)e->d_name[0])) continue;
		char p[64], c[32] = "";
		snprintf(p, sizeof p, "/proc/%s/comm", e->d_name);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		if (fgets(c, sizeof c, f)) c[strcspn(c, "\n")] = 0;
		fclose(f);
		for (size_t i = 0; i < LEN(agents); i++) if (!strncmp(c, agents[i], strlen(agents[i]))) found = 1;
	}
	if (d) closedir(d);
	return found;
}

/* pkexec 執行（argv 不經過 shell）；沒有密碼視窗時改開終端機跑 sudo */
static void run_admin(char *const argv[], const char *title, void (*done)(int ok))
{
	if (job > 0) return;
	/* 介面元件預設把 SIGCHLD 設成忽略（子行程自動回收），那樣 waitpid 永遠拿不到結果、工作永遠不算完成 */
	signal(SIGCHLD, SIG_DFL);
	snprintf(job_title, sizeof job_title, "%s", title);
	jstatus[0] = 0;
	if (!has_polkit_agent()) {
		char cmd[2048] = "sudo";
		for (int i = 0; argv[i]; i++) { strcat(cmd, " '"); strcat(cmd, argv[i]); strcat(cmd, "'"); }
		strcat(cmd, "; echo; echo '");
		strcat(cmd, _("完成，按 Enter 關閉這個視窗"));
		strcat(cmd, "'; read x");
		if (fork() == 0) {
			if (dpy) close(ConnectionNumber(dpy));   /* 原生 Wayland（pm_ui_native）時沒有 X 連線 */
			setsid();
			execlp("pomelo-terminal", "pomelo-terminal", "-t", title, "-e", "sh", "-c", cmd, (char *)NULL);
			_exit(127);
		}
		snprintf(jstatus, sizeof jstatus, "%s", _("已在終端機中執行，請在那裡輸入密碼。"));
		return;
	}
	job_done = done;
	job = fork();
	if (job == 0) {
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
		if (dpy) close(ConnectionNumber(dpy));   /* 原生 Wayland（pm_ui_native）時沒有 X 連線 */
		char *full[32] = { "pkexec", "env", "DEBIAN_FRONTEND=noninteractive", "LC_ALL=C" };
		int k = 4;
		for (int i = 0; argv[i] && k < 31; i++) full[k++] = argv[i];
		full[k] = NULL;
		execvp("pkexec", full);
		_exit(127);
	}
}

/* 不需要 pkexec 的指令（timedatectl、hostnamectl 自己會透過 polkit 問密碼） */
static void run_cmd(char *const argv[], const char *title, void (*done)(int ok))
{
	if (job > 0) return;
	/* 介面元件預設把 SIGCHLD 設成忽略（子行程自動回收），那樣 waitpid 永遠拿不到結果、工作永遠不算完成 */
	signal(SIGCHLD, SIG_DFL);
	snprintf(job_title, sizeof job_title, "%s", title);
	jstatus[0] = 0;
	job_done = done;
	job = fork();
	if (job == 0) {
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
		if (dpy) close(ConnectionNumber(dpy));   /* 原生 Wayland（pm_ui_native）時沒有 X 連線 */
		execvp(argv[0], argv);
		_exit(127);
	}
}

static void poll_job(void)
{
	if (job <= 0) return;
	int st;
	if (waitpid(job, &st, WNOHANG) != job) return;
	job = 0;
	int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
	if (!ok && WIFEXITED(st) && (WEXITSTATUS(st) == 126 || WEXITSTATUS(st) == 127))
		snprintf(jstatus, sizeof jstatus, "%s", _("已取消（沒有取得管理員權限）"));
	else if (!ok)
		snprintf(jstatus, sizeof jstatus, _("「%s」沒有成功完成"), job_title);
	else
		snprintf(jstatus, sizeof jstatus, _("「%s」已完成"), job_title);
	if (job_done) job_done(ok);
}


/* ------------------------------------------------------------------ */
/* 病毒掃描（ClamAV，選用：第一次用時問要不要安裝）                                   */
/*   手動掃描「下載」、家目錄或外接裝置；不做即時監控（常駐要 1 GB 記憶體）。               */
/*   找到的檔案可以隔離（搬到 ~/.local/share/pomelo/quarantine，權限 000，可以還原）或刪除。   */
/* ------------------------------------------------------------------ */

enum { VS_IDLE, VS_SCAN, VS_DONE, VS_STOPPED };
static int vs_state, vs_scope, vs_fd = -1, vs_pending = -1;
static pid_t vs_pid;
static long vs_files, vs_total, vs_t0, vs_t1;
static volatile long vs_count;           /* 背景數檔案（算百分比用） */
static volatile int vs_counting, vs_count_stop;
static char vs_cur[1024], vs_buf[8192], vs_path[1024], vs_start_path[1024];
static int vs_buflen;
typedef struct { char path[1024], sig[160]; int state; } VsHit;   /* state：0 找到、1 已隔離、2 已刪除 */
static VsHit vs_hit[64];
static int vs_nhit;
static char vs_msg[512];

static int clam_installed(void) { return pm_have("clamscan"); }

/* 病毒碼：/var/lib/clamav 的 daily（.cvd 或 .cld）；回傳更新時間（0＝沒有） */
static time_t clam_db_time(void)
{
	const char *dir = getenv("POMELO_CLAMAV_DB");   /* 測試用 */
	if (!dir || !*dir) dir = "/var/lib/clamav";
	const char *f[] = { "daily.cld", "daily.cvd" };
	struct stat st;
	for (size_t i = 0; i < LEN(f); i++) {
		char p[600];
		snprintf(p, sizeof p, "%s/%s", dir, f[i]);
		if (!stat(p, &st) && st.st_size > 1000) return st.st_mtime;
	}
	return 0;
}

static void quarantine_dir(char *out, size_t n)
{
	const char *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
	if (x && *x) snprintf(out, n, "%s/pomelo/quarantine", x);
	else snprintf(out, n, "%s/.local/share/pomelo/quarantine", h ? h : "/tmp");
}

static int count_cb(const char *p, const struct stat *st, int type, struct FTW *f)
{
	(void)p; (void)st; (void)f;
	if (type == FTW_F) vs_count++;
	return vs_count_stop || vs_count > 3000000 ? 1 : 0;
}

static void *count_thread(void *arg)
{
	(void)arg;
	nftw(vs_path, count_cb, 32, FTW_PHYS);
	vs_counting = 0;
	return NULL;
}

static void vs_scope_path(int scope, char *out, size_t n)
{
	const char *h = getenv("HOME");
	if (scope == 3 && vs_start_path[0]) { snprintf(out, n, "%s", vs_start_path); return; }
	if (scope == 0) {
		/* 「下載」資料夾（xdg-user-dirs 的設定；沒有就用 ~/Downloads、~/下載） */
		char *o = pm_run("xdg-user-dir DOWNLOAD");
		/* 沒設定時 xdg-user-dir 會回答家目錄本身：那就自己找 */
		if (o && *o == '/') { o[strcspn(o, "\n")] = 0; if (!h || strcmp(o, h)) { snprintf(out, n, "%s", o); free(o); return; } }
		free(o);
		snprintf(out, n, "%s/下載", h);
		if (access(out, F_OK)) snprintf(out, n, "%s/Downloads", h);
		return;
	}
	if (scope == 2) {
		/* 外接裝置：/media/使用者/ 底下 */
		const char *u = getenv("USER");
		snprintf(out, n, "/media/%s", u ? u : "");
		return;
	}
	snprintf(out, n, "%s", h);
}

static void vs_start(void)
{
	vs_scope_path(vs_scope, vs_path, sizeof vs_path);
	vs_files = 0; vs_nhit = 0; vs_buflen = 0; vs_cur[0] = 0; vs_msg[0] = 0; vs_pending = -1;
	int fd[2];
	if (pipe2(fd, O_CLOEXEC)) return;
	char models[1100], qdir[1024];
	const char *h = getenv("HOME");
	snprintf(models, sizeof models, "--exclude-dir=^%s/.local/share/pomelo/assistant", h ? h : "/nonexistent");
	quarantine_dir(qdir, sizeof qdir);
	char qex[1100];
	snprintf(qex, sizeof qex, "--exclude-dir=^%s", qdir);
	vs_pid = fork();
	if (vs_pid == 0) {
		if (dpy) close(ConnectionNumber(dpy));
		dup2(fd[1], 1);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
		/* 優先權調低：掃描時不影響正在用的程式 */
		execlp("nice", "nice", "-n", "19", "ionice", "-c", "3", "clamscan", "-r", "--stdout", "--no-summary",
		       "--max-filesize=100M", "--max-scansize=300M", models, qex, vs_path, (char *)NULL);
		execlp("nice", "nice", "-n", "19", "clamscan", "-r", "--stdout", "--no-summary", "--max-filesize=100M",
		       "--max-scansize=300M", models, qex, vs_path, (char *)NULL);
		_exit(127);
	}
	close(fd[1]);
	if (vs_pid < 0) { close(fd[0]); return; }
	vs_fd = fd[0];
	fcntl(vs_fd, F_SETFL, O_NONBLOCK);
	vs_state = VS_SCAN;
	vs_t0 = pm_now_ms();
	vs_count = 0; vs_count_stop = 0; vs_counting = 1; vs_total = 0;
	pthread_t th;
	if (pthread_create(&th, NULL, count_thread, NULL) == 0) pthread_detach(th); else vs_counting = 0;
}

static void vs_finish(int stopped)
{
	if (vs_fd >= 0) { close(vs_fd); vs_fd = -1; }
	vs_count_stop = 1;
	vs_state = stopped ? VS_STOPPED : VS_DONE;
	vs_t1 = pm_now_ms();
	if (!stopped) {
		pm_conf_set_int("virus.last_scan", (int)time(NULL));
		pm_conf_set_int("virus.last_found", vs_nhit);
	}
}

/* 讀 clamscan 的輸出：每個檔案一行「路徑: OK」，找到的是「路徑: 病毒名稱 FOUND」 */
static void vs_poll(void)
{
	if (vs_fd < 0) return;
	for (;;) {
		ssize_t k = read(vs_fd, vs_buf + vs_buflen, sizeof vs_buf - 1 - vs_buflen);
		if (k == 0) { vs_finish(0); return; }
		if (k < 0) break;
		vs_buflen += (int)k;
		vs_buf[vs_buflen] = 0;
		char *l = vs_buf, *nl;
		while ((nl = strchr(l, '\n'))) {
			*nl = 0;
			char *c = strrchr(l, ':');
			if (c && c[1] == ' ') {
				vs_files++;
				*c = 0;
				snprintf(vs_cur, sizeof vs_cur, "%s", l);
				size_t vl = strlen(c + 2);
				if (vl > 6 && !strcmp(c + 2 + vl - 6, " FOUND") && vs_nhit < (int)LEN(vs_hit)) {
					VsHit *v = &vs_hit[vs_nhit++];
					snprintf(v->path, sizeof v->path, "%s", l);
					snprintf(v->sig, sizeof v->sig, "%.*s", (int)(vl - 6), c + 2);
					v->state = 0;
				}
			}
			l = nl + 1;
		}
		vs_buflen -= (int)(l - vs_buf);
		memmove(vs_buf, l, (size_t)vs_buflen);
		if (vs_buflen >= (int)sizeof vs_buf - 1) vs_buflen = 0;   /* 一行太長：丟掉 */
	}
	if (vs_counting || vs_count) vs_total = vs_count;
}

int dr_virus_quarantine(const char *path, const char *sig);   /* virus-cli.c：畫面版與命令列共用 */
static int vs_quarantine(VsHit *v) { return dr_virus_quarantine(v->path, v->sig); }

/* 隔離區裡的東西 */
typedef struct { char file[1400], path[1024], sig[160]; } VsQ;

static int vs_list_quarantine(VsQ *q, int max)
{
	char dir[1024];
	quarantine_dir(dir, sizeof dir);
	DIR *d = opendir(dir);
	struct dirent *e;
	int n = 0;
	while (d && (e = readdir(d)) && n < max) {
		char *dot = strstr(e->d_name, ".info");
		if (!dot || dot[5]) continue;
		char p[1400];
		snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		VsQ *x = &q[n];
		x->path[0] = x->sig[0] = 0;
		char line[1200];
		while (fgets(line, sizeof line, f)) {
			line[strcspn(line, "\n")] = 0;
			if (!strncmp(line, "path=", 5)) snprintf(x->path, sizeof x->path, "%s", line + 5);
			else if (!strncmp(line, "sig=", 4)) snprintf(x->sig, sizeof x->sig, "%s", line + 4);
		}
		fclose(f);
		snprintf(x->file, sizeof x->file, "%s/%.*s", dir, (int)(dot - e->d_name), e->d_name);
		n++;
	}
	if (d) closedir(d);
	return n;
}

static void vs_install_done(int ok) { (void)ok; }

/* 更新病毒碼：freshclam 的服務在跑時要先停（兩個一起跑會搶鎖），跑完再啟動；
 * freshclam 以 root 執行會自己換成 freshclam.conf 的 DatabaseOwner，檔案擁有者不會變成 root。 */
static void vs_update_db(void)
{
	if (getenv("POMELO_CLAMAV_DB")) {   /* 測試：不用 pkexec，跑 PATH 上的假 freshclam */
		char *argv[] = { "freshclam", NULL };
		run_cmd(argv, _("更新病毒碼"), vs_install_done);
		return;
	}
	char *argv[] = { "sh", "-c",
		"if systemctl is-active -q clamav-freshclam 2>/dev/null; then systemctl stop clamav-freshclam; freshclam --stdout; r=$?; systemctl start clamav-freshclam; else freshclam --stdout; r=$?; fi; exit $r",
		NULL };
	run_admin(argv, _("更新病毒碼"), vs_install_done);
}

/* 顯示用：家目錄開頭換成 ~ */
static const char *tilde(const char *p, char *out, size_t n)
{
	const char *h = getenv("HOME");
	size_t hl = h ? strlen(h) : 0;
	if (hl && !strncmp(p, h, hl) && (p[hl] == '/' || !p[hl])) snprintf(out, n, "~%s", p + hl);
	else snprintf(out, n, "%s", p);
	return out;
}

static void build_virus(PmUI *u)
{
	pm_ui_title(u, _("病毒掃描"), NULL);
	vs_poll();
	if (!clam_installed()) {
		if (pm_ui_hero(u, PM_CHK_INFO, _("還沒有安裝病毒掃描"), _("使用開源的 ClamAV：程式約 30 MB，病毒碼約 230 MB"), job > 0 ? NULL : _("安裝"))) {
			const char *debs[] = { "clamav", "clamav-freshclam" };
			char *argv[16];
			if (pm_pkg_argv("install-min", debs, 2, argv, 16)) run_admin(argv, _("安裝 ClamAV"), vs_install_done);
			else snprintf(jstatus, sizeof jstatus, "%s", _("這個系統沒辦法自動安裝 ClamAV"));
		}
		pm_ui_note(u, _("ClamAV 最擅長找 Windows 的病毒：隨身碟或下載的檔案要給 Windows 電腦用之前，先掃一下。掃描時會用掉約 1～1.5 GB 記憶體；"
		                "只在你按「開始掃描」時才會執行，不會一直在背景監控。偵測率比商業防毒軟體低，只能當作多一層保護。"));
		if (pm_pkg_kind() == PM_PKG_DNF && (pm_os_like("rhel") || pm_os_like("centos")))
			pm_ui_note(u, _("Rocky、RHEL 要先開啟 EPEL 套件庫（sudo dnf install epel-release）。"));
		return;
	}
	time_t db = clam_db_time();
	if (!db) {
		if (pm_ui_hero(u, PM_CHK_WARN, _("還沒有病毒碼"), _("裝好之後會在背景下載（約 230 MB），也可以現在更新"), job > 0 ? NULL : _("下載病毒碼"))) {
			if (!access("/usr/lib/systemd/system/clamav-freshclam.service", F_OK) || !access("/lib/systemd/system/clamav-freshclam.service", F_OK)) {
				char *argv[] = { "systemctl", "enable", "--now", "clamav-freshclam", NULL };
				run_admin(argv, _("下載病毒碼"), vs_install_done);
			} else {
				char *argv[] = { "freshclam", NULL };
				run_admin(argv, _("下載病毒碼"), vs_install_done);
			}
		}
		pm_ui_note(u, _("下載中的話請等幾分鐘，這一頁會自動更新。"));
		return;
	}
	char sub[200], t[200], dbd[32];
	struct tm tm;
	localtime_r(&db, &tm);
	strftime(dbd, sizeof dbd, "%Y-%m-%d", &tm);
	if (vs_state == VS_SCAN) {
		long el = (pm_now_ms() - vs_t0) / 1000;
		if (vs_total > 0) snprintf(sub, sizeof sub, _("已檢查 %ld／%ld 個檔案，%ld 分 %02ld 秒"), vs_files, vs_total, el / 60, el % 60);
		else snprintf(sub, sizeof sub, _("已檢查 %ld 個檔案，%ld 分 %02ld 秒"), vs_files, el / 60, el % 60);
		snprintf(t, sizeof t, "%s", vs_nhit ? _("正在掃描病毒…（已經找到可疑的檔案）") : _("正在掃描病毒…"));
		if (pm_ui_hero(u, vs_nhit ? PM_CHK_BAD : PM_CHK_SKIP, t, sub, _("停止"))) { kill(vs_pid, SIGTERM); vs_finish(1); }
		if (vs_total > 0) {
			pm_ui_group(u, NULL);
			char pct[32];
			double fr = vs_files > vs_total ? 1 : (double)vs_files / vs_total;
			snprintf(pct, sizeof pct, "%.0f%%", fr * 100);
			pm_ui_meter(u, _("進度"), pct, fr, T->sel);
			pm_ui_end(u);
		}
		char cur[200];
		pm_ellipsize(u->cr, vs_cur, u->cw - 20, cur, sizeof cur);
		if (cur[0]) pm_ui_note(u, cur);
	} else {
		int lv = PM_CHK_INFO;
		if (vs_state == VS_DONE) {
			long el = (vs_t1 - vs_t0) / 1000;
			snprintf(sub, sizeof sub, _("檢查了 %ld 個檔案，花了 %ld 分 %02ld 秒　病毒碼 %s"), vs_files, el / 60, el % 60, dbd);
			if (vs_nhit) { snprintf(t, sizeof t, _("找到 %d 個可疑的檔案"), vs_nhit); lv = PM_CHK_BAD; }
			else { snprintf(t, sizeof t, "%s", _("沒有發現病毒")); lv = PM_CHK_OK; }
		} else if (vs_state == VS_STOPPED) {
			snprintf(t, sizeof t, "%s", _("已停止掃描"));
			snprintf(sub, sizeof sub, _("停止前檢查了 %ld 個檔案"), vs_files);
			lv = vs_nhit ? PM_CHK_BAD : PM_CHK_WARN;
		} else {
			snprintf(t, sizeof t, "%s", _("選擇要掃描的地方"));
			snprintf(sub, sizeof sub, _("病毒碼更新於 %s"), dbd);
		}
		pm_ui_hero(u, lv, t, sub, NULL);
		/* 病毒碼：幾天前更新的；超過一週提醒更新，隨時可以手動更新 */
		int days = (int)((time(NULL) - db) / 86400);
		char age[200];
		if (job > 0 && !strcmp(job_title, _("更新病毒碼"))) snprintf(age, sizeof age, "%s", _("正在更新病毒碼，請稍候…"));
		else if (days >= 7) snprintf(age, sizeof age, _("病毒碼已經 %d 天沒更新了，建議現在更新"), days);
		else if (days <= 0) snprintf(age, sizeof age, "%s", _("病毒碼是今天更新的"));
		else snprintf(age, sizeof age, _("病毒碼 %d 天前更新的（%s）"), days, dbd);
		if (pm_ui_status(u, job > 0 ? PM_CHK_SKIP : days >= 7 ? PM_CHK_WARN : PM_CHK_OK, _("病毒碼"), age, NULL, job > 0 ? NULL : _("更新病毒碼")))
			vs_update_db();
		/* 掃描範圍 */
		const char *opts[4] = { _("下載"), _("家目錄"), _("外接裝置"), NULL };
		int nopt = 3;
		if (vs_start_path[0]) { opts[3] = _("指定的資料夾"); nopt = 4; }
		pm_ui_group(u, NULL);
		pm_ui_segment(u, _("掃描"), opts, nopt, &vs_scope);
		char where[1024];
		vs_scope_path(vs_scope, where, sizeof where);
		char tw[1100];
		pm_ui_info(u, _("位置"), tilde(where, tw, sizeof tw));
		char mi[4096] = "";
		FILE *f = fopen("/proc/meminfo", "r");
		if (f) { size_t k = fread(mi, 1, sizeof mi - 1, f); mi[k] = 0; fclose(f); }
		const char *av = strstr(mi, "MemAvailable:");
		long avail_mb = av ? atol(av + 13) / 1024 : 9999;
		if (pm_ui_button(u, avail_mb < 1500 ? _("記憶體只剩不到 1.5 GB，掃描時電腦會變慢") : _("掃描時優先權會調低，不影響正在用的程式"), _("開始掃描"))) {
			if (access(where, R_OK)) snprintf(vs_msg, sizeof vs_msg, "%s", _("找不到這個位置（外接裝置要先插上並打開）"));
			else vs_start();
		}
		pm_ui_end(u);
		if (vs_msg[0]) pm_ui_note(u, vs_msg);
	}
	/* 找到的檔案：隔離（可以還原）或刪除（先問） */
	if (vs_nhit) {
		pm_ui_group(u, _("找到的檔案"));
		for (int i = 0; i < vs_nhit; i++) {
			VsHit *v = &vs_hit[i];
			const char *b = strrchr(v->path, '/');
			char det[1300], tp[1100], tt[300];
			snprintf(det, sizeof det, "%s\n%s", tilde(v->path, tp, sizeof tp), v->sig);
			snprintf(tt, sizeof tt, _("%s（已隔離）"), b ? b + 1 : v->path);
			if (v->state == 1) { pm_ui_status(u, PM_CHK_OK, tt, det, NULL, NULL); continue; }
			if (v->state == 2) { pm_ui_status(u, PM_CHK_SKIP, b ? b + 1 : v->path, _("已刪除"), NULL, NULL); continue; }
			if (pm_ui_status(u, PM_CHK_BAD, b ? b + 1 : v->path, det, _("隔離起來就不會被打開；之後可以在下面的隔離區還原或刪除。"), _("隔離"))) {
				if (vs_quarantine(v)) snprintf(vs_msg, sizeof vs_msg, _("「%s」隔離失敗（可能沒有權限，例如系統的檔案）"), b ? b + 1 : v->path);
				else v->state = 1;
			}
		}
		pm_ui_end(u);
	}
	/* 隔離區 */
	static VsQ q[64];
	int nq = vs_list_quarantine(q, 64);
	if (nq) {
		pm_ui_group(u, _("隔離區"));
		for (int i = 0; i < nq; i++) {
			const char *b = strrchr(q[i].path, '/');
			char det[1300], tp[1100];
			snprintf(det, sizeof det, "%s\n%s", tilde(q[i].path, tp, sizeof tp), q[i].sig);
			if (vs_pending == i) {
				pm_ui_status(u, PM_CHK_WARN, _("永久刪除這個檔案？"), det, NULL, NULL);
				pm_ui_end(u);
				const char *btn[2] = { _("取消"), _("刪除") };
				int r = pm_ui_buttons(u, btn, 2, 1);
				if (r == 1) {
					char info[1500];
					snprintf(info, sizeof info, "%s.info", q[i].file);
					chmod(q[i].file, 0600);
					unlink(q[i].file);
					unlink(info);
					vs_pending = -1;
				} else if (r == 0) vs_pending = -1;
				pm_ui_space(u, 10);
				pm_ui_group(u, NULL);
				continue;
			}
			if (pm_ui_status(u, PM_CHK_INFO, b ? b + 1 : q[i].path, det, NULL, _("刪除"))) vs_pending = i;
			if (pm_ui_button(u, NULL, _("還原到原本的位置"))) {
				char info[1500];
				snprintf(info, sizeof info, "%s.info", q[i].file);
				if (!access(q[i].path, F_OK)) snprintf(vs_msg, sizeof vs_msg, "%s", _("原本的位置已經有同名的檔案，沒有還原"));
				else {
					chmod(q[i].file, 0600);
					if (rename(q[i].file, q[i].path)) { chmod(q[i].file, 0); snprintf(vs_msg, sizeof vs_msg, "%s", _("還原失敗")); }
					else unlink(info);
				}
			}
		}
		pm_ui_end(u);
	}
	if (jstatus[0]) pm_ui_note(u, jstatus);
	pm_ui_note(u, _("ClamAV 最擅長找 Windows 的病毒；Linux 上更常見的挖礦程式與後門，請看「安全性」檢查裡的「可疑的程式」。"));
}
