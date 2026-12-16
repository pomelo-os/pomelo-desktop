/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-storage — Pomelo 儲存空間
 *
 * 總覽：各磁碟用量、硬碟健康狀態（SMART：是否故障、溫度、通電時數）
 * 外接裝置：掛載、開啟、退出、格式化（exFAT／FAT32／NTFS／ext4）
 * 清理：垃圾桶、縮圖快取、套件快取、不再需要的套件、系統日誌、Snap 舊版本
 * 分析：找出哪些資料夾佔空間，可以一層層點進去
 *
 * 磁碟資訊與掛載、格式化都透過 udisks2（見 libpomelo/disks.c）。
 * 需要管理員權限的清理項目用 pkexec（polkit 會跳出密碼視窗）。
 *
 * 用法：pomelo-storage [--devices | --cleanup | --analyze [資料夾]]
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <dirent.h>
#include <ftw.h>
#include <pthread.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <ctype.h>
#include <errno.h>
#include <sys/socket.h>
#include <linux/netlink.h>

static int tab;
static const char *tabs[] = { N_("總覽"), N_("外接裝置"), N_("清理"), N_("分析") };
static char status[512];

static void human(char *out, size_t n, double b) { pm_human_size(out, n, b); }

/* ------------------------------------------------------------------ */
/* 背景工作：外部指令（pkexec 等）與執行緒                              */
/* ------------------------------------------------------------------ */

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

/* 以管理員身分執行（argv 不經過 shell）；完成後呼叫 done */
static void run_admin(char *const argv[], const char *title, void (*done)(int ok))
{
	if (job > 0) return;
	snprintf(job_title, sizeof job_title, "%s", title);
	status[0] = 0;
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
		snprintf(status, sizeof status, "%s", _("已在終端機中執行，請在那裡輸入密碼。"));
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

static void poll_job(void)
{
	if (job <= 0) return;
	int st;
	if (waitpid(job, &st, WNOHANG) != job) return;
	job = 0;
	int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
	/* pkexec：126 = 使用者取消、127 = 認證失敗 */
	if (!ok && WIFEXITED(st) && (WEXITSTATUS(st) == 126 || WEXITSTATUS(st) == 127))
		snprintf(status, sizeof status, "%s", _("已取消（沒有取得管理員權限）"));
	else if (!ok)
		snprintf(status, sizeof status, _("「%s」沒有成功完成"), job_title);
	else
		snprintf(status, sizeof status, _("「%s」已完成"), job_title);
	if (job_done) job_done(ok);
}

/* 執行緒裡跑的工作（掃描、格式化）；busy 時畫面顯示進度 */
static pthread_t worker;
static volatile int worker_busy, worker_abort;
static int worker_started;            /* 主執行緒記錄：有工作還沒收尾 */
static volatile int formatting;       /* 格式化中：背景執行緒會重讀磁碟清單，也不能被中斷 */
static void (*worker_finish)(void);   /* 主執行緒在工作結束後呼叫 */

static void *format_thread(void *arg);

static void start_worker(void *(*fn)(void *), void (*finish)(void))
{
	if (formatting && fn != format_thread) return;   /* 格式化不能中途停下來，其他工作等它做完 */
	if (worker_started) {
		worker_abort = 1;
		pthread_join(worker, NULL);
		worker_started = 0;
	}
	worker_abort = 0;
	worker_busy = 1;
	worker_finish = finish;
	worker_started = 1;
	pthread_create(&worker, NULL, fn, NULL);
}

/* 工作再快結束也一定會收尾（之前用「上次檢查時還在跑」判斷，太快失敗的工作會被漏掉） */
static void poll_worker(void)
{
	if (!worker_started || worker_busy) return;
	pthread_join(worker, NULL);
	worker_started = 0;
	if (worker_finish) worker_finish();
}

/* ------------------------------------------------------------------ */
/* 總覽                                                                */
/* ------------------------------------------------------------------ */

static struct { char dir[256], dev[64]; unsigned long long size, used, avail; } fs[24];
static int nfs;
static long last_scan;

static void read_fs(void)
{
	nfs = 0;
	FILE *f = fopen("/proc/mounts", "r");
	if (!f) return;
	char dev[256], dir[256], type[64];
	while (nfs < (int)LEN(fs) && fscanf(f, "%255s %255s %63s %*s %*d %*d\n", dev, dir, type) == 3) {
		if (strncmp(dev, "/dev/", 5) || !strncmp(dev, "/dev/loop", 9)) continue;
		if (!strcmp(type, "squashfs") || !strcmp(dir, "/boot/efi")) continue;
		int dup = 0;
		for (int i = 0; i < nfs; i++) if (!strcmp(fs[i].dev, dev)) dup = 1;
		if (dup) continue;
		/* /proc/mounts 的空白寫成 \040 */
		char dec[256], *o = dec;
		for (char *s = dir; *s && o < dec + sizeof dec - 1; s++) {
			if (s[0] == '\\' && isdigit((unsigned char)s[1]) && isdigit((unsigned char)s[2]) && isdigit((unsigned char)s[3])) {
				*o++ = (char)((s[1] - '0') * 64 + (s[2] - '0') * 8 + (s[3] - '0'));
				s += 3;
			} else *o++ = *s;
		}
		*o = 0;
		struct statvfs st;
		if (statvfs(dec, &st) || !st.f_blocks) continue;
		snprintf(fs[nfs].dir, sizeof fs[0].dir, "%s", dec);
		snprintf(fs[nfs].dev, sizeof fs[0].dev, "%s", dev);
		fs[nfs].size = (unsigned long long)st.f_blocks * st.f_frsize;
		fs[nfs].used = (unsigned long long)(st.f_blocks - st.f_bfree) * st.f_frsize;
		/* 跟 df 一樣：可用空間不含保留給 root 的部分，總量 = 已用 + 可用 */
		fs[nfs].avail = (unsigned long long)st.f_bavail * st.f_frsize;
		fs[nfs].size = fs[nfs].used + fs[nfs].avail;
		nfs++;
	}
	fclose(f);
}

static int have_udisks = 1;

static long last_dscan;               /* 上一次完整掃描（udisksctl dump）的時間 */
static void rescan(void)
{
	have_udisks = !pm_disks_scan();
	read_fs();
	last_scan = last_dscan = pm_now_ms();
}

/* 區塊裝置的 uevent（核心的 netlink 群組 1，不用 root）：插入、拔除、分割區變動時才需要重跑 udisksctl dump。
 * 原本每 2 秒同步跑一次（fork＋約 30 ms，視窗每 2 秒卡一下）；現在事件來了才掃、其餘每 30 秒掃一次，
 * 每 2 秒只讀 /proc/mounts 與 statvfs（用量變化、掛載變化）。開不了 netlink 就退回每 2 秒掃。 */
static int uev_fd = -2;
static int uev_poll(void)
{
	if (uev_fd == -2) {
		uev_fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
		struct sockaddr_nl sa = { .nl_family = AF_NETLINK, .nl_groups = 1 };
		if (uev_fd >= 0 && bind(uev_fd, (struct sockaddr *)&sa, sizeof sa) < 0) { close(uev_fd); uev_fd = -1; }
	}
	if (uev_fd < 0) return -1;
	char buf[8192];
	ssize_t k;
	int ev = 0;
	while ((k = recv(uev_fd, buf, sizeof buf - 1, 0)) > 0) {
		buf[k] = 0;
		for (char *p = buf; p < buf + k; p += strlen(p) + 1)
			if (!strcmp(p, "SUBSYSTEM=block")) { ev = 1; break; }
	}
	return ev;
}

/* 每個 tick 呼叫：回傳 1＝畫面要更新 */
static int scan_tick(void)
{
	static unsigned long long fs_sum;
	static long ev_until;
	static int prev_tab = -1;
	long now = pm_now_ms();
	if (prev_tab != tab) { prev_tab = tab; rescan(); return 1; }   /* 切到總覽／外接裝置：資料可能是舊的，馬上掃一次 */
	int ev = uev_poll();
	if (ev > 0) ev_until = now + 4000;   /* udisksd 比核心晚一步處理，事件後 4 秒內每秒掃一次 */
	int due;
	if (ev < 0) due = now - last_scan > 2000;                    /* 沒有 uevent：照舊每 2 秒 */
	else due = (ev_until && now - last_scan >= 1000 && now < ev_until + 1000) || now - last_dscan > 30000;
	if (ev_until && now >= ev_until + 1000) ev_until = 0;
	if (due) { rescan(); return 1; }
	if (now - last_scan <= 2000) return 0;
	/* 平常每 2 秒：只看掛載與用量有沒有變；掛載變了馬上完整掃描 */
	int old_n = nfs;
	read_fs();
	last_scan = now;
	unsigned long long sum = (unsigned long long)nfs;
	for (int i = 0; i < nfs; i++) sum = sum * 1000003ULL + fs[i].used + fs[i].avail * 31 + (unsigned char)fs[i].dir[1];
	int changed = sum != fs_sum;
	fs_sum = sum;
	if (old_n != nfs) { rescan(); return 1; }
	return changed;
}

static void drive_kind(const PmDrive *d, char *out, size_t n)
{
	if (d->nvme) snprintf(out, n, "NVMe SSD");
	else if (d->external && !strcmp(d->bus, "usb")) snprintf(out, n, "%s", _("USB"));
	else if (d->external) snprintf(out, n, "%s", _("可移除"));
	else if (d->rotation == 0) snprintf(out, n, "SSD");
	else if (d->rotation > 0) snprintf(out, n, _("傳統硬碟 %d rpm"), d->rotation);
	else snprintf(out, n, "%s", _("硬碟"));
}

static void build_overview(PmUI *u)
{
	char a[64], b[64], c[160];
	if (nfs) {
		pm_ui_group(u, _("磁碟用量"));
		for (int i = 0; i < nfs; i++) {
			human(a, sizeof a, fs[i].used);
			human(b, sizeof b, fs[i].size);
			double fr = (double)fs[i].used / fs[i].size;
			char fr_s[32];
			human(fr_s, sizeof fr_s, fs[i].avail);
			snprintf(c, sizeof c, _("已用 %s，剩 %s"), a, fr_s);
			pm_ui_meter(u, fs[i].dir, c, fr, fr > 0.9 ? 0xff453a : fr > 0.75 ? 0xff9f0a : 0x0a84ff);
		}
		pm_ui_end(u);
	}
	if (!have_udisks) {
		char *h = pm_pkg_hint("udisks2"), note[400];
		snprintf(note, sizeof note, _("需要 udisks2 才能顯示硬碟資訊、掛載與退出外接裝置（%s）。"), h ? h : "udisks2");
		free(h);
		pm_ui_note(u, note);
		return;
	}
	if (formatting) return;
	int nd;
	PmDrive *d = pm_drives(&nd);
	pm_ui_group(u, _("硬碟健康狀態"));
	int any = 0;
	for (int i = 0; i < nd; i++) {
		if (!d[i].size) continue;   /* 空的讀卡機 */
		any = 1;
		char kind[64], sub[256], right[64], t[64];
		drive_kind(&d[i], kind, sizeof kind);
		human(a, sizeof a, d[i].size);
		snprintf(sub, sizeof sub, "%s · %s · %s", a, kind, d[i].dev);
		if (d[i].power_on_hours >= 0) {
			snprintf(t, sizeof t, _(" · 通電 %ld 小時"), d[i].power_on_hours);
			strncat(sub, t, sizeof sub - strlen(sub) - 1);
		}
		if (d[i].temp_c > -100) {
			snprintf(t, sizeof t, " · %.0f°C", d[i].temp_c);
			strncat(sub, t, sizeof sub - strlen(sub) - 1);
		}
		if (!d[i].smart) snprintf(right, sizeof right, "%s", _("無法檢查"));
		else if (d[i].failing) snprintf(right, sizeof right, "⚠ %s", _("可能故障，請備份"));
		else if (d[i].bad_sectors > 0 || d[i].attrs_failing > 0) snprintf(right, sizeof right, "⚠ %s", _("有警告"));
		else snprintf(right, sizeof right, "%s", _("良好"));
		const char *name = d[i].model[0] ? d[i].model : d[i].dev;
		pm_ui_item(u, d[i].external ? "drive-removable-media" : "drive-harddisk", name, sub, right, 0);
	}
	if (!any) pm_ui_info(u, _("找不到硬碟資訊"), NULL);
	pm_ui_end(u);
	for (int i = 0; i < nd; i++)
		if (d[i].failing) {
			pm_ui_note(u, _("有硬碟回報可能故障，請盡快備份重要資料並更換硬碟。"));
			break;
		}
}

/* ------------------------------------------------------------------ */
/* 外接裝置                                                            */
/* ------------------------------------------------------------------ */

static char sel_drive[192];
static int fmt_open, fmt_confirm, fmt_type;
static char fmt_label[64] = "USB";
static const char *fmt_names[4], *fmt_ids[4];
static int nfmt;
static char fmt_err[512];
static volatile int fmt_ok;
static char fmt_drive_copy[192], fmt_type_copy[16], fmt_label_copy[64];



static void *format_thread(void *arg)
{
	(void)arg;
	fmt_ok = !pm_drive_format(fmt_drive_copy, fmt_type_copy, fmt_label_copy, fmt_err, sizeof fmt_err);
	formatting = 0;
	worker_busy = 0;
	return NULL;
}

static void format_finished(void)
{
	if (fmt_ok) snprintf(status, sizeof status, "%s", _("格式化完成"));
	else snprintf(status, sizeof status, _("格式化失敗：%s"), fmt_err);
	fmt_open = fmt_confirm = 0;
	rescan();
	/* 格式化完自動掛載，方便直接使用 */
	if (fmt_ok) {
		int nv;
		PmVolume *v = pm_volumes(&nv);
		for (int i = 0; i < nv; i++)
			if (!strcmp(v[i].drive, sel_drive) && v[i].is_fs && !v[i].mount[0])
				pm_volume_mount(v[i].dev, NULL, 0, NULL, 0);
		rescan();
	}
}

static void init_formats(void)
{
	nfmt = 0;
	/* exFAT：Windows、macOS、Linux 都能讀寫，也沒有 4GB 單檔限制 */
	if (pm_have("mkfs.exfat")) { fmt_names[nfmt] = N_("exFAT（建議）"); fmt_ids[nfmt++] = "exfat"; }
	if (pm_have("mkfs.vfat") || pm_have("mkfs.fat")) { fmt_names[nfmt] = N_("FAT32（舊裝置）"); fmt_ids[nfmt++] = "vfat"; }
	if (pm_have("mkfs.ntfs")) { fmt_names[nfmt] = "NTFS"; fmt_ids[nfmt++] = "ntfs"; }
	if (pm_have("mkfs.ext4")) { fmt_names[nfmt] = N_("ext4（只給 Linux）"); fmt_ids[nfmt++] = "ext4"; }
}

static void spawn_automount(const char *opt, const char *dev)
{
	if (fork() == 0) {
		if (dpy) close(ConnectionNumber(dpy));   /* 原生 Wayland（pm_ui_native）時沒有 X 連線 */
		setsid();
		execlp("pomelo-automount", "pomelo-automount", opt, dev, (char *)NULL);
		_exit(127);
	}
}

static void build_devices(PmUI *u)
{
	char a[64], name[160], sub[512];
	if (!have_udisks) {
		char *h = pm_pkg_hint("udisks2"), note[400];
		snprintf(note, sizeof note, _("需要 udisks2 才能管理外接裝置（%s）。"), h ? h : "udisks2");
		free(h);
		pm_ui_note(u, note);
		return;
	}
	/* 格式化時背景執行緒會重讀磁碟清單，這時不要碰它 */
	if (formatting) {
		pm_ui_group(u, NULL);
		pm_ui_info(u, _("正在格式化，請不要拔除裝置…"), NULL);
		pm_ui_end(u);
		return;
	}
	int nd, nv;
	PmDrive *d = pm_drives(&nd);
	PmVolume *v = pm_volumes(&nv);
	int any = 0, sel_found = 0;
	for (int j = 0; j < nd; j++) {
		if (!d[j].external) continue;
		any = 1;
		human(a, sizeof a, d[j].size);
		char cap[256];
		snprintf(cap, sizeof cap, "%s · %s", d[j].model[0] ? d[j].model : d[j].dev, a);
		pm_ui_group(u, cap);
		int parts = 0;
		for (int i = 0; i < nv; i++) {
			if (v[i].d != &d[j] || (!v[i].is_fs && !v[i].crypto) || v[i].ignore) continue;
			parts++;
			pm_volume_name(&v[i], name, sizeof name);
			human(a, sizeof a, v[i].size);
			snprintf(sub, sizeof sub, "%s · %s · %s%s%s", v[i].dev, v[i].fstype[0] ? v[i].fstype : "?", a,
			         v[i].mount[0] ? " · " : "", v[i].mount);
			int on = !strcmp(sel_drive, d[j].obj);
			if (pm_ui_item(u, "drive-removable-media", name, sub,
			               v[i].crypto ? _("已加密") : v[i].mount[0] ? _("已掛載") : _("未掛載"), on && parts == 1)) {
				snprintf(sel_drive, sizeof sel_drive, "%s", d[j].obj);
				fmt_open = fmt_confirm = 0;
				status[0] = 0;
				u->again = 1;
			}
		}
		if (!parts && d[j].size) {
			if (pm_ui_item(u, "drive-removable-media", _("沒有可用的分割區"), _("可以格式化後使用"), NULL,
			               !strcmp(sel_drive, d[j].obj))) {
				snprintf(sel_drive, sizeof sel_drive, "%s", d[j].obj);
				u->again = 1;
			}
		} else if (!d[j].size) {
			pm_ui_info(u, _("沒有放入媒體"), NULL);
		}
		pm_ui_end(u);

		if (strcmp(sel_drive, d[j].obj)) continue;
		sel_found = 1;
		/* 動作 */
		pm_ui_group(u, NULL);
		for (int i = 0; i < nv; i++) {
			if (v[i].d != &d[j] || !v[i].is_fs || v[i].ignore) continue;
			pm_volume_name(&v[i], name, sizeof name);
			char lab[256];
			if (v[i].mount[0]) {
				snprintf(lab, sizeof lab, _("在檔案管理員中開啟「%s」"), name);
				if (pm_ui_button(u, lab, _("開啟"))) spawn_automount("--mount", v[i].dev);
			} else {
				snprintf(lab, sizeof lab, _("掛載「%s」"), name);
				if (pm_ui_button(u, lab, _("掛載"))) {
					char err[512] = "";
					if (pm_volume_mount(v[i].dev, NULL, 0, err, sizeof err))
						snprintf(status, sizeof status, _("無法掛載：%s"), err);
					rescan();
					u->again = 1;
					return;
				}
			}
		}
		if (pm_ui_button(u, _("退出裝置，之後可以安全拔除"), _("退出"))) {
			char err[512] = "";
			if (pm_drive_eject(d[j].obj, err, sizeof err))
				snprintf(status, sizeof status, strstr(err, "busy") ? _("還有程式正在使用上面的檔案，請先關閉後再試一次。")
				         : _("無法退出：%s"), err);
			else
				snprintf(status, sizeof status, "%s", _("可以安全拔除了"));
			sel_drive[0] = 0;
			rescan();
			u->again = 1;
			return;
		}
		if (!d[j].in_use_by_system && nfmt && pm_ui_button(u, _("清除裝置上所有資料並重新格式化"), _("格式化…"))) {
			fmt_open = !fmt_open;
			fmt_confirm = 0;
			u->again = 1;
		}
		pm_ui_end(u);

		if (fmt_open && !worker_busy) {
			pm_ui_group(u, _("格式化"));
			pm_ui_segment(u, _("格式"), fmt_names, nfmt, &fmt_type);
			pm_ui_entry(u, _("名稱"), fmt_label, sizeof fmt_label, 0);
			if (!fmt_confirm) {
				if (pm_ui_button(u, NULL, _("清除並格式化"))) { fmt_confirm = 1; u->again = 1; }
			} else {
				char warn[256];
				snprintf(warn, sizeof warn, _("確定要清除「%s」上的所有資料嗎？"), d[j].model[0] ? d[j].model : d[j].dev);
				pm_ui_info(u, warn, NULL);
				if (pm_ui_button(u, _("資料會全部刪除，無法復原"), _("確定清除"))) {
					snprintf(fmt_drive_copy, sizeof fmt_drive_copy, "%s", d[j].obj);
					snprintf(fmt_type_copy, sizeof fmt_type_copy, "%s", fmt_ids[fmt_type]);
					snprintf(fmt_label_copy, sizeof fmt_label_copy, "%s", fmt_label);
					status[0] = 0;
					formatting = 1;
					start_worker(format_thread, format_finished);
					u->again = 1;
					return;
				}
				if (pm_ui_button(u, NULL, _("取消"))) { fmt_confirm = 0; fmt_open = 0; u->again = 1; }
			}
			pm_ui_end(u);
			if (fmt_ids[fmt_type] && !strcmp(fmt_ids[fmt_type], "vfat"))
				pm_ui_note(u, _("FAT32 單一檔案不能超過 4 GB，名稱最多 11 個英文字母或數字。"));
		}
	}
	if (!sel_found) sel_drive[0] = 0;
	if (!any) {
		pm_ui_group(u, NULL);
		pm_ui_info(u, _("沒有外接裝置"), NULL);
		pm_ui_end(u);
		pm_ui_note(u, _("插入隨身碟、行動硬碟或記憶卡後會自動掛載，並顯示在這裡。"));
	}
	pm_ui_group(u, NULL);
	int am = pm_conf_int("storage.automount", 1), op = pm_conf_int("storage.open_on_mount", 0);
	if (pm_ui_switch(u, _("插入時自動掛載"), &am)) pm_conf_set_int("storage.automount", am);
	if (pm_ui_switch(u, _("掛載後開啟檔案管理員"), &op)) pm_conf_set_int("storage.open_on_mount", op);
	pm_ui_end(u);
}

/* ------------------------------------------------------------------ */
/* 清理                                                                */
/* ------------------------------------------------------------------ */

enum { C_TRASH, C_THUMBS, C_APT, C_AUTOREMOVE, C_JOURNAL, C_SNAP, C_N };
static struct {
	const char *title, *desc, *icon;
	int admin;
	double size;      /* 可以釋放的位元組，-1 = 不知道 */
	int count;        /* 套件或版本數 */
	int ready;
} items[C_N] = {
	[C_TRASH]      = { N_("垃圾桶"), N_("永久刪除垃圾桶裡的檔案"), "user-trash", 0, 0, 0, 0 },
	[C_THUMBS]     = { N_("縮圖快取"), N_("檔案管理員的預覽圖，需要時會重新產生"), "image-x-generic", 0, 0, 0, 0 },
	[C_APT]        = { N_("套件下載快取"), N_("安裝或更新後留下的 .deb 檔"), "package-x-generic", 1, 0, 0, 0 },
	[C_AUTOREMOVE] = { N_("不再需要的套件"), N_("舊核心、已經沒有程式使用的函式庫"), "system-software-install", 1, -1, 0, 0 },
	[C_JOURNAL]    = { N_("系統日誌"), N_("保留最近 200 MB，其餘刪除"), "text-x-generic", 1, 0, 0, 0 },
	[C_SNAP]       = { N_("Snap 舊版本"), N_("Snap 更新後保留的舊版本"), "package-x-generic", 1, 0, 0, 0 },
};
static int sel_clean = -1;
static char snap_old[1024];   /* "名稱 版本\n…" */
static char home[PATH_MAX];

static double du_total;
static int du_cb(const char *p, const struct stat *st, int flag, struct FTW *f)
{
	(void)p; (void)flag; (void)f;
	du_total += (double)st->st_blocks * 512;
	return worker_abort;
}

static double du(const char *path)
{
	du_total = 0;
	nftw(path, du_cb, 32, FTW_PHYS | FTW_MOUNT);
	return du_total;
}

static void *cleanup_scan(void *arg)
{
	(void)arg;
	char p[PATH_MAX + 64];
	for (int i = 0; i < C_N; i++) items[i].ready = 0;
	snprintf(p, sizeof p, "%s/.local/share/Trash", home);
	items[C_TRASH].size = du(p);
	items[C_TRASH].ready = 1;
	const char *cache = getenv("XDG_CACHE_HOME");
	if (cache && *cache) snprintf(p, sizeof p, "%s/thumbnails", cache);
	else snprintf(p, sizeof p, "%s/.cache/thumbnails", home);
	items[C_THUMBS].size = du(p);
	items[C_THUMBS].ready = 1;
	if (pm_pkg_kind() == PM_PKG_DNF) {   /* dnf 4 放在 /var/cache/dnf，dnf 5 放在 /var/cache/libdnf5 */
		items[C_APT].desc = N_("安裝或更新後留下的 .rpm 檔");
		items[C_APT].size = du("/var/cache/dnf") + du("/var/cache/libdnf5");
	} else items[C_APT].size = du("/var/cache/apt/archives");
	if (items[C_APT].size < 64 * 1024) items[C_APT].size = 0;   /* 只剩空資料夾 */
	items[C_APT].ready = 1;
	items[C_JOURNAL].size = du("/var/log/journal");
	items[C_JOURNAL].size = items[C_JOURNAL].size > 200e6 ? items[C_JOURNAL].size - 200e6 : 0;
	items[C_JOURNAL].ready = 1;
	if (worker_abort) { worker_busy = 0; return NULL; }
	/* apt-get -s：模擬；dnf repoquery --unneeded 只看本機的套件資料庫。兩個都不需要權限 */
	int dnf = pm_pkg_kind() == PM_PKG_DNF;
	char *t = dnf ? pm_run("dnf -q repoquery --unneeded --disablerepo='*' --qf '%{name}\\n'")
	              : pm_have("apt-get") ? pm_run("apt-get -s autoremove") : NULL;
	items[C_AUTOREMOVE].count = 0;
	for (char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
		if (dnf ? (*l && *l != '\n') : !strncmp(l, "Remv ", 5)) items[C_AUTOREMOVE].count++;
	free(t);
	items[C_AUTOREMOVE].ready = 1;
	/* Snap：停用（disabled）的舊版本 */
	snap_old[0] = 0;
	items[C_SNAP].size = 0;
	items[C_SNAP].count = 0;
	t = pm_have("snap") ? pm_run("snap list --all") : NULL;
	char *save = NULL;
	for (char *l = t ? strtok_r(t, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
		if (!strstr(l, "disabled")) continue;
		char name[128], ver[64], rev[32];
		if (sscanf(l, "%127s %63s %31s", name, ver, rev) != 3) continue;
		int ok = 1;
		for (char *c = name; *c; c++) if (!isalnum((unsigned char)*c) && *c != '-' && *c != '_') ok = 0;
		for (char *c = rev; *c; c++) if (!isdigit((unsigned char)*c)) ok = 0;
		if (!ok) continue;
		char f[PATH_MAX];
		snprintf(f, sizeof f, "/var/lib/snapd/snaps/%s_%s.snap", name, rev);
		struct stat st;
		if (!stat(f, &st)) items[C_SNAP].size += st.st_size;
		items[C_SNAP].count++;
		size_t n = strlen(snap_old);
		snprintf(snap_old + n, sizeof snap_old - n, "%s %s\n", name, rev);
	}
	free(t);
	items[C_SNAP].ready = 1;
	worker_busy = 0;
	return NULL;
}

static void start_cleanup_scan(void) { start_worker(cleanup_scan, NULL); }
static void after_admin(int ok) { (void)ok; start_cleanup_scan(); }

/* 刪除資料夾裡的所有東西（不刪資料夾本身） */
static int rm_cb(const char *p, const struct stat *st, int flag, struct FTW *f)
{
	(void)st;
	if (f->level == 0) return 0;
	if (flag == FTW_DP) rmdir(p); else unlink(p);
	return 0;
}

static void empty_dir(const char *path)
{
	nftw(path, rm_cb, 32, FTW_PHYS | FTW_DEPTH | FTW_MOUNT);
}

static void clean(int which)
{
	char p[PATH_MAX + 64];
	switch (which) {
	case C_TRASH:
		snprintf(p, sizeof p, "%s/.local/share/Trash/files", home); empty_dir(p);
		snprintf(p, sizeof p, "%s/.local/share/Trash/info", home); empty_dir(p);
		snprintf(p, sizeof p, "%s/.local/share/Trash/expunged", home); empty_dir(p);
		snprintf(status, sizeof status, "%s", _("已清空垃圾桶"));
		start_cleanup_scan();
		break;
	case C_THUMBS: {
		const char *cache = getenv("XDG_CACHE_HOME");
		if (cache && *cache) snprintf(p, sizeof p, "%s/thumbnails", cache);
		else snprintf(p, sizeof p, "%s/.cache/thumbnails", home);
		empty_dir(p);
		snprintf(status, sizeof status, "%s", _("已清除縮圖快取"));
		start_cleanup_scan();
		break;
	}
	case C_APT: {
		static char *argv[8];
		if (pm_pkg_argv("clean", NULL, 0, argv, 8)) run_admin(argv, _("清除套件下載快取"), after_admin);
		break;
	}
	case C_AUTOREMOVE: {
		static char *argv[8];
		if (pm_pkg_argv("autoremove", NULL, 0, argv, 8)) run_admin(argv, _("移除不再需要的套件"), after_admin);
		break;
	}
	case C_JOURNAL: {
		char *argv[] = { "journalctl", "--vacuum-size=200M", NULL };
		run_admin(argv, _("清理系統日誌"), after_admin);
		break;
	}
	case C_SNAP: {
		/* snap remove 一次一個版本；名稱與版本在掃描時已檢查過只有安全字元 */
		char script[2048] = "";
		char *save = NULL, copy[1024];
		snprintf(copy, sizeof copy, "%s", snap_old);
		for (char *l = strtok_r(copy, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
			char name[128], rev[32];
			if (sscanf(l, "%127s %31s", name, rev) != 2) continue;
			size_t n = strlen(script);
			snprintf(script + n, sizeof script - n, "snap remove %s --revision=%s; ", name, rev);
		}
		if (!script[0]) break;
		char *argv[] = { "sh", "-c", script, NULL };
		run_admin(argv, _("移除 Snap 舊版本"), after_admin);
		break;
	}
	}
}

static void build_cleanup(PmUI *u)
{
	char a[64], b[96], right[96];
	double total = 0;
	int all_ready = 1;
	for (int i = 0; i < C_N; i++) {
		if (items[i].ready && items[i].size > 0) total += items[i].size;
		if (!items[i].ready) all_ready = 0;
	}
	pm_ui_group(u, NULL);
	human(a, sizeof a, total);
	snprintf(b, sizeof b, all_ready ? "%s" : _("%s（計算中…）"), a);
	pm_ui_info(u, _("可以釋放的空間"), b);
	pm_ui_end(u);

	pm_ui_group(u, NULL);
	for (int i = 0; i < C_N; i++) {
		if (i == C_SNAP && !pm_have("snap")) continue;
		if (!items[i].ready) snprintf(right, sizeof right, "%s", _("計算中…"));
		else if (i == C_AUTOREMOVE) snprintf(right, sizeof right, items[i].count ? _("%d 個套件") : _("沒有"), items[i].count);
		else if (i == C_SNAP && items[i].count) {
			human(a, sizeof a, items[i].size);
			snprintf(right, sizeof right, _("%s · %d 個"), a, items[i].count);
		} else if (items[i].size > 0) human(right, sizeof right, items[i].size);
		else snprintf(right, sizeof right, "%s", _("沒有"));
		int has = items[i].ready && (i == C_AUTOREMOVE || i == C_SNAP ? items[i].count > 0 : items[i].size > 0);
		if (pm_ui_item(u, items[i].icon, _(items[i].title), _(items[i].desc), right, has && sel_clean == i)) {
			sel_clean = has && sel_clean != i ? i : -1;
			u->again = 1;
		}
	}
	pm_ui_end(u);
	/* 先選項目，再按清理：避免一按就刪 */
	if (sel_clean >= 0 && !job) {
		int i = sel_clean;
		char lab[200];
		snprintf(lab, sizeof lab, _("清理「%s」"), _(items[i].title));
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, lab, _("清理"))) { clean(i); sel_clean = -1; u->again = 1; }
		pm_ui_end(u);
		if (items[i].admin) pm_ui_note(u, _("需要管理員密碼。"));
		else if (i == C_TRASH) pm_ui_note(u, _("垃圾桶裡的檔案會永久刪除，無法復原。"));
	}
	if (job) {
		char t[300];
		snprintf(t, sizeof t, _("正在%s…"), job_title);
		pm_ui_note(u, t);
	}
	pm_ui_note(u, _("瀏覽器等程式的快取由各程式自己管理，請在它們的設定中清除。"));
}

/* ------------------------------------------------------------------ */
/* 分析：哪些資料夾佔空間                                               */
/* ------------------------------------------------------------------ */

typedef struct { char name[256]; double size; int dir; } Entry;
static Entry entries[4096];
static int nentries;
static char an_path[PATH_MAX];
static volatile long an_files;
static double an_total;
static int an_done;

/* 掃過的資料夾結果快取，返回上一層時不用重算 */
static struct { char path[PATH_MAX]; Entry *e; int n; double total; } cache[16];
static int ncache, cache_next;

static int cmp_entry(const void *a, const void *b)
{
	double x = ((const Entry *)a)->size, y = ((const Entry *)b)->size;
	return x < y ? 1 : x > y ? -1 : 0;
}

static int an_cb(const char *p, const struct stat *st, int flag, struct FTW *f)
{
	(void)p; (void)flag; (void)f;
	du_total += (double)st->st_blocks * 512;
	an_files++;
	return worker_abort;
}

static void *analyze_thread(void *arg)
{
	(void)arg;
	static Entry tmp[4096];
	int n = 0;
	double total = 0;
	an_files = 0;
	DIR *d = opendir(an_path);
	struct dirent *e;
	while (d && (e = readdir(d)) && !worker_abort) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
		if (n >= (int)LEN(tmp)) break;
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%s", strcmp(an_path, "/") ? an_path : "", e->d_name);
		struct stat st;
		if (lstat(p, &st)) continue;
		/* 不跨到其他磁碟（/proc、/sys 也在這裡被跳過） */
		struct stat pst;
		if (!stat(an_path, &pst) && st.st_dev != pst.st_dev) continue;
		snprintf(tmp[n].name, sizeof tmp[0].name, "%s", e->d_name);
		tmp[n].dir = S_ISDIR(st.st_mode);
		if (tmp[n].dir) {
			du_total = 0;
			nftw(p, an_cb, 32, FTW_PHYS | FTW_MOUNT);
			tmp[n].size = du_total;
		} else {
			tmp[n].size = (double)st.st_blocks * 512;
			an_files++;
		}
		total += tmp[n].size;
		n++;
	}
	if (d) closedir(d);
	if (!worker_abort) {
		qsort(tmp, n, sizeof *tmp, cmp_entry);
		memcpy(entries, tmp, n * sizeof *tmp);
		nentries = n;
		an_total = total;
		an_done = 1;
		/* 存進快取 */
		int k = -1;
		for (int i = 0; i < ncache; i++) if (!strcmp(cache[i].path, an_path)) k = i;
		if (k < 0) {
			k = ncache < (int)LEN(cache) ? ncache++ : cache_next;
			cache_next = (k + 1) % (int)LEN(cache);
		}
		free(cache[k].e);
		cache[k].e = malloc(n * sizeof *tmp + 1);
		if (cache[k].e) memcpy(cache[k].e, tmp, n * sizeof *tmp);
		cache[k].n = n;
		cache[k].total = total;
		snprintf(cache[k].path, sizeof cache[k].path, "%s", an_path);
	}
	worker_busy = 0;
	return NULL;
}

static void analyze(const char *path, int force)
{
	if (formatting) return;
	if (worker_started) { worker_abort = 1; pthread_join(worker, NULL); worker_started = 0; worker_busy = 0; }
	snprintf(an_path, sizeof an_path, "%s", path);
	an_done = 0;
	nentries = 0;
	if (!force)
		for (int i = 0; i < ncache; i++)
			if (!strcmp(cache[i].path, path) && cache[i].e) {
				memcpy(entries, cache[i].e, cache[i].n * sizeof *entries);
				nentries = cache[i].n;
				an_total = cache[i].total;
				an_done = 1;
				return;
			}
	start_worker(analyze_thread, NULL);
}

static int an_root;   /* 0 家目錄、1 整個系統、2… 外接裝置 */
static char an_roots[8][256];
static const char *an_root_names[8];
static char an_root_labels[8][160];
static int nan_roots;

static void init_roots(void)
{
	nan_roots = 0;
	snprintf(an_roots[nan_roots], sizeof an_roots[0], "%s", home);
	an_root_names[nan_roots++] = _("家目錄");
	snprintf(an_roots[nan_roots], sizeof an_roots[0], "/");
	an_root_names[nan_roots++] = _("整個系統");
	int nv;
	PmVolume *v = pm_volumes(&nv);
	for (int i = 0; i < nv && nan_roots < (int)LEN(an_roots); i++) {
		if (!v[i].external || !v[i].mount[0]) continue;
		snprintf(an_roots[nan_roots], sizeof an_roots[0], "%s", v[i].mount);
		pm_volume_name(&v[i], an_root_labels[nan_roots], sizeof an_root_labels[0]);
		an_root_names[nan_roots] = an_root_labels[nan_roots];
		nan_roots++;
	}
}

static void build_analyze(PmUI *u)
{
	char a[64], b[96];
	pm_ui_group(u, NULL);
	int old = an_root;
	if (pm_ui_choice(u, _("位置"), an_root_names, nan_roots, &an_root) && old != an_root) {
		analyze(an_roots[an_root], 0);
		u->again = 1;
	}
	pm_ui_info(u, _("資料夾"), an_path);
	if (strcmp(an_path, an_roots[an_root]) && pm_ui_button(u, NULL, _("上一層"))) {
		char *s = strrchr(an_path, '/');
		char up[PATH_MAX];
		snprintf(up, sizeof up, "%.*s", s && s != an_path ? (int)(s - an_path) : 1, an_path);
		analyze(up, 0);
		u->again = 1;
	}
	if (pm_ui_button(u, _("在檔案管理員中開啟這個資料夾"), _("開啟"))) {
		if (fork() == 0) {
			if (dpy) close(ConnectionNumber(dpy));   /* 原生 Wayland（pm_ui_native）時沒有 X 連線 */
			setsid();
			execlp("pomelo-files", "pomelo-files", an_path, (char *)NULL);
			_exit(127);
		}
	}
	if (an_done && pm_ui_button(u, _("重新計算"), _("重新整理"))) { analyze(an_path, 1); u->again = 1; }
	pm_ui_end(u);

	if (!an_done) {
		snprintf(b, sizeof b, _("正在計算…已掃描 %ld 個檔案"), an_files);
		pm_ui_note(u, b);
		return;
	}
	human(a, sizeof a, an_total);
	snprintf(b, sizeof b, _("共 %s · %d 個項目"), a, nentries);
	pm_ui_group(u, b);
	int shown = 0;
	for (int i = 0; i < nentries && shown < 60; i++, shown++) {
		Entry *e = &entries[i];
		char right[96], pct[16];
		human(a, sizeof a, e->size);
		snprintf(pct, sizeof pct, "%.0f%%", an_total > 0 ? 100 * e->size / an_total : 0);
		snprintf(right, sizeof right, "%s · %s", a, pct);
		if (pm_ui_item(u, e->dir ? "folder" : "text-x-generic", e->name, NULL, right, 0) && e->dir) {
			char p[PATH_MAX];
			snprintf(p, sizeof p, "%s/%s", strcmp(an_path, "/") ? an_path : "", e->name);
			analyze(p, 0);
			u->again = 1;
			break;
		}
	}
	if (!nentries) pm_ui_info(u, _("這個資料夾是空的"), NULL);
	pm_ui_end(u);
	if (!strcmp(an_roots[an_root], "/"))
		pm_ui_note(u, _("沒有權限讀取的系統資料夾不會計入，數字可能比實際少。"));
}

/* ------------------------------------------------------------------ */

static void build(PmUI *u)
{
	pm_ui_title(u, _("儲存空間"), NULL);
	pm_ui_group(u, NULL);
	int old = tab;
	if (pm_ui_segment(u, NULL, tabs, LEN(tabs), &tab) && old != tab) {
		status[0] = 0;
		if (tab == 2) start_cleanup_scan();
		if (tab == 3) { init_roots(); if (!an_path[0]) analyze(an_roots[an_root], 0); }
		u->again = 1;
	}
	pm_ui_end(u);
	if (status[0]) pm_ui_note(u, status);
	switch (tab) {
	case 0: build_overview(u); break;
	case 1: build_devices(u); break;
	case 2: build_cleanup(u); break;
	case 3: build_analyze(u); break;
	}
}

static void tick(PmUI *u)
{
	/* 沒有工作在跑、也沒有資料變動就不重畫（原本每 0.5 秒無條件重畫一次） */
	int redraw = job > 0 || worker_started || worker_busy;
	poll_job();
	poll_worker();
	/* 總覽與外接裝置：插入、拔除裝置時馬上反映（uevent），用量每 2 秒更新 */
	if ((tab == 0 || tab == 1) && !worker_busy && scan_tick()) redraw = 1;
	if (redraw || job > 0 || worker_started) pm_ui_redraw(u);
}

static cairo_surface_t *icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	/* 一顆銀色硬碟，上面一條彩色的用量條 */
	pm_rrect(cr, 14, 30, 100, 68, 14, 14);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 30, 0, 98);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.93, 0.93, 0.95);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.70, 0.71, 0.75);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	pm_rrect(cr, 26, 48, 76, 14, 7, 7);
	cairo_set_source_rgb(cr, 0.55, 0.56, 0.60);
	cairo_fill(cr);
	pm_rrect(cr, 26, 48, 30, 14, 7, 7);
	cairo_set_source_rgb(cr, 0.04, 0.52, 1.0);
	cairo_fill(cr);
	cairo_rectangle(cr, 50, 48, 18, 14);
	cairo_set_source_rgb(cr, 1.0, 0.62, 0.04);
	cairo_fill(cr);
	cairo_rectangle(cr, 68, 48, 10, 14);
	cairo_set_source_rgb(cr, 0.19, 0.82, 0.35);
	cairo_fill(cr);
	cairo_arc(cr, 92, 80, 4, 0, 2 * M_PI);
	cairo_set_source_rgb(cr, 0.19, 0.82, 0.35);
	cairo_fill(cr);
	cairo_destroy(cr);
	return s;
}

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	const char *h = getenv("HOME");
	snprintf(home, sizeof home, "%s", h && *h ? h : "/");
	pm_conf_load();
	init_formats();
	rescan();
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--devices")) tab = 1;
		else if (!strcmp(argv[i], "--cleanup")) { tab = 2; start_cleanup_scan(); }
		else if (!strcmp(argv[i], "--analyze")) {
			tab = 3;
			init_roots();
			if (i + 1 < argc && argv[i + 1][0] == '/') {
				analyze(argv[++i], 0);
				for (int k = 0; k < nan_roots; k++)
					if (!strncmp(an_path, an_roots[k], strlen(an_roots[k])) && strlen(an_roots[k]) > 1) an_root = k;
			} else analyze(an_roots[0], 0);
		}
	}
	pm_ui_native = 1;   /* build() 裡沒有直接呼叫 X：Wayland 工作階段直接當原生程式 */
	return pm_ui_run(_("儲存空間"), "pomelo-storage", 680, 720, build, tick, 500, icon);
}
