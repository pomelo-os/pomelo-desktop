/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-monitor — Pomelo 活動監視器
 *
 * 每秒讀一次 /proc，顯示 CPU、記憶體、磁碟 I/O、網路的即時圖表與使用率，
 * 以及最耗資源的程序；選取程序後可以結束它。
 * 只讀 /proc 與 statvfs，不需要額外的工具或權限。
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <dirent.h>
#include <errno.h>
#include <pwd.h>
#include <signal.h>
#include <sys/statvfs.h>

#define HIST 60          /* 圖表保留的秒數 */
#define MAXCPU 256
#define MAXPROC 4096
#define SHOW 40          /* 列出的程序數 */

static int tab;          /* 0 CPU、1 記憶體、2 磁碟、3 網路 */
static const char *tabs[] = { N_("CPU"), N_("記憶體"), N_("磁碟"), N_("網路"), N_("顯卡") };   /* 「顯卡」只在有 pomelo-gpu 時顯示 */
static long hz;
static int ncpu;

/* 歷史資料（環狀改成每次左移，HIST 很小，簡單就好） */
static double h_user[HIST], h_sys[HIST], h_mem[HIST], h_swap[HIST];
static double h_rd[HIST], h_wr[HIST], h_rx[HIST], h_tx[HIST];

static void push(double *h, double v)
{
	memmove(h, h + 1, (HIST - 1) * sizeof *h);
	h[HIST - 1] = v;
}

/* ---------------- CPU ---------------- */
static unsigned long long cpu_prev[MAXCPU + 1][2];   /* [忙碌, 總計] */
static double core_use[MAXCPU];
static double cpu_user, cpu_sys, cpu_total_prev_ticks, cpu_dt_ticks;
static unsigned long long prev_user, prev_sys, prev_total;
static double load1, load5, load15;
static double uptime_s;
static int nprocs, nthreads;

static void read_cpu(void)
{
	FILE *f = fopen("/proc/stat", "r");
	if (!f) return;
	char line[512];
	int n = 0;
	while (fgets(line, sizeof line, f)) {
		if (strncmp(line, "cpu", 3)) break;
		unsigned long long v[10] = { 0 };
		char name[16];
		sscanf(line, "%15s %llu %llu %llu %llu %llu %llu %llu %llu", name,
		       &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
		/* user nice system idle iowait irq softirq steal */
		unsigned long long idle = v[3] + v[4], total = 0;
		for (int i = 0; i < 8; i++) total += v[i];
		unsigned long long busy = total - idle;
		if (!strcmp(name, "cpu")) {
			unsigned long long user = v[0] + v[1], sys = v[2] + v[5] + v[6];
			if (prev_total && total > prev_total) {
				double dt = total - prev_total;
				cpu_user = 100.0 * (user - prev_user) / dt;
				cpu_sys = 100.0 * (sys - prev_sys) / dt;
				cpu_dt_ticks = dt;
			}
			prev_user = user; prev_sys = sys; prev_total = total;
		} else if (n < MAXCPU) {
			if (cpu_prev[n][1] && total > cpu_prev[n][1])
				core_use[n] = (double)(busy - cpu_prev[n][0]) / (total - cpu_prev[n][1]);
			cpu_prev[n][0] = busy;
			cpu_prev[n][1] = total;
			n++;
		}
	}
	fclose(f);
	ncpu = n ? n : 1;
	(void)cpu_total_prev_ticks;

	f = fopen("/proc/loadavg", "r");
	if (f) {
		if (fscanf(f, "%lf %lf %lf %*d/%d", &load1, &load5, &load15, &nthreads) != 4) nthreads = 0;
		fclose(f);
	}
	f = fopen("/proc/uptime", "r");
	if (f) {
		if (fscanf(f, "%lf", &uptime_s) != 1) uptime_s = 0;
		fclose(f);
	}
}

/* ---------------- 記憶體 ---------------- */
static unsigned long long m_total, m_avail, m_free, m_cached, m_buffers, m_shmem, s_total, s_free;

static void read_mem(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	if (!f) return;
	char key[64];
	unsigned long long v;
	while (fscanf(f, "%63s %llu kB\n", key, &v) == 2) {
		v *= 1024;
		if (!strcmp(key, "MemTotal:")) m_total = v;
		else if (!strcmp(key, "MemAvailable:")) m_avail = v;
		else if (!strcmp(key, "MemFree:")) m_free = v;
		else if (!strcmp(key, "Cached:")) m_cached = v;
		else if (!strcmp(key, "Buffers:")) m_buffers = v;
		else if (!strcmp(key, "Shmem:")) m_shmem = v;
		else if (!strcmp(key, "SwapTotal:")) s_total = v;
		else if (!strcmp(key, "SwapFree:")) s_free = v;
	}
	fclose(f);
}

/* ---------------- 磁碟 ---------------- */
static unsigned long long d_rd_prev, d_wr_prev;
static double d_rd, d_wr;               /* 每秒位元組 */
static unsigned long long d_rd_total, d_wr_total;

/* 只算實體磁碟（/sys/block 裡有 device 的），不重複算分割區、loop、ram */
static int is_disk(const char *name)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "/sys/block/%s/device", name);
	return !access(p, F_OK);
}

static void read_disk(double dt)
{
	FILE *f = fopen("/proc/diskstats", "r");
	if (!f) return;
	char line[512], name[64];
	unsigned long long rd = 0, wr = 0;
	while (fgets(line, sizeof line, f)) {
		unsigned long long r, w;
		if (sscanf(line, "%*u %*u %63s %*u %*u %llu %*u %*u %*u %llu", name, &r, &w) != 3) continue;
		if (!is_disk(name)) continue;
		rd += r * 512;
		wr += w * 512;
	}
	fclose(f);
	if (d_rd_prev && dt > 0) {
		d_rd = (rd - d_rd_prev) / dt;
		d_wr = (wr - d_wr_prev) / dt;
	}
	d_rd_prev = rd; d_wr_prev = wr;
	d_rd_total = rd; d_wr_total = wr;
}

/* 掛載的實體檔案系統用量 */
static struct { char dir[128], dev[64]; unsigned long long size, used, avail; } fs[16];
static int nfs;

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
		for (int i = 0; i < nfs; i++) if (!strcmp(fs[i].dev, dev + 5)) dup = 1;
		if (dup) continue;
		struct statvfs st;
		if (statvfs(dir, &st) || !st.f_blocks) continue;
		snprintf(fs[nfs].dir, sizeof fs[0].dir, "%s", dir);
		snprintf(fs[nfs].dev, sizeof fs[0].dev, "%s", dev + 5);
		fs[nfs].size = (unsigned long long)st.f_blocks * st.f_frsize;
		fs[nfs].used = (unsigned long long)(st.f_blocks - st.f_bfree) * st.f_frsize;
		/* 跟 df 一樣：可用空間不含保留給 root 的部分，總量 = 已用 + 可用 */
		fs[nfs].avail = (unsigned long long)st.f_bavail * st.f_frsize;
		fs[nfs].size = fs[nfs].used + fs[nfs].avail;
		nfs++;
	}
	fclose(f);
}

/* ---------------- 網路 ---------------- */
static struct { char name[32]; unsigned long long rx, tx, rx_prev, tx_prev; double rxs, txs; int seen, phys; } ifs[64];
static int nifs;
static double n_rx, n_tx;

static void read_net(double dt)
{
	FILE *f = fopen("/proc/net/dev", "r");
	if (!f) return;
	char line[512];
	for (int i = 0; i < nifs; i++) ifs[i].seen = 0;
	double rx = 0, tx = 0;
	while (fgets(line, sizeof line, f)) {
		char *c = strchr(line, ':');
		if (!c) continue;
		*c = 0;
		char *name = line;
		while (*name == ' ') name++;
		if (!strcmp(name, "lo")) continue;
		unsigned long long r, t;
		if (sscanf(c + 1, "%llu %*u %*u %*u %*u %*u %*u %*u %llu", &r, &t) != 2) continue;
		int k;
		for (k = 0; k < nifs && strcmp(ifs[k].name, name); k++) ;
		if (k == nifs) {
			if (nifs == (int)LEN(ifs)) continue;
			memset(&ifs[k], 0, sizeof ifs[k]);
			snprintf(ifs[k].name, sizeof ifs[k].name, "%s", name);
			ifs[k].rx_prev = r; ifs[k].tx_prev = t;
			nifs++;
		}
		ifs[k].seen = 1;
		ifs[k].rx = r; ifs[k].tx = t;
		if (dt > 0 && r >= ifs[k].rx_prev && t >= ifs[k].tx_prev) {
			ifs[k].rxs = (r - ifs[k].rx_prev) / dt;
			ifs[k].txs = (t - ifs[k].tx_prev) / dt;
		}
		ifs[k].rx_prev = r; ifs[k].tx_prev = t;
		/* 虛擬介面（docker、橋接）的流量會和實體網卡重複，只算實體的 */
		char p[PATH_MAX];
		snprintf(p, sizeof p, "/sys/class/net/%s/device", name);
		ifs[k].phys = !access(p, F_OK);
		if (ifs[k].phys) { rx += ifs[k].rxs; tx += ifs[k].txs; }
	}
	fclose(f);
	n_rx = rx; n_tx = tx;
}

/* ---------------- 程序 ---------------- */
typedef struct {
	int pid;
	uid_t uid;
	char name[64];
	unsigned long long ticks, io;     /* 累計 CPU 時間、讀寫位元組 */
	double cpu, iorate;               /* 這一秒的 CPU %（單核 100%）、I/O 每秒 */
	unsigned long long rss;
	int threads;
} Proc;

static Proc procs[MAXPROC], prev[MAXPROC];
static int nproc, nprev;
static Proc *order[MAXPROC];
static int sel_pid;
static char status_msg[160];

static Proc *find_prev(int pid)
{
	/* prev 依 pid 排序（readdir 順序通常就是遞增），二分搜尋 */
	int lo = 0, hi = nprev - 1;
	while (lo <= hi) {
		int m = (lo + hi) / 2;
		if (prev[m].pid == pid) return &prev[m];
		if (prev[m].pid < pid) lo = m + 1; else hi = m - 1;
	}
	return NULL;
}

static int by_pid(const void *a, const void *b) { return ((const Proc *)a)->pid - ((const Proc *)b)->pid; }

static void read_procs(double dt)
{
	memcpy(prev, procs, nproc * sizeof *procs);
	nprev = nproc;
	nproc = 0;
	DIR *d = opendir("/proc");
	struct dirent *e;
	long page = sysconf(_SC_PAGESIZE);
	while (d && (e = readdir(d)) && nproc < MAXPROC) {
		if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
		int pid = atoi(e->d_name);
		char p[64], buf[1024];
		snprintf(p, sizeof p, "/proc/%d/stat", pid);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		size_t n = fread(buf, 1, sizeof buf - 1, f);
		fclose(f);
		buf[n] = 0;
		/* 名稱在括號裡，可能含空白或括號，所以找最後一個 ')' */
		char *l = strchr(buf, '('), *r = strrchr(buf, ')');
		if (!l || !r) continue;
		Proc *pr = &procs[nproc];
		memset(pr, 0, sizeof *pr);
		pr->pid = pid;
		snprintf(pr->name, sizeof pr->name, "%.*s", (int)(r - l - 1), l + 1);
		unsigned long long ut = 0, st = 0;
		long rss = 0, thr = 0;
		/* r+2 起是第 3 欄 state；utime=14、stime=15、num_threads=20、rss=24 */
		sscanf(r + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu %*d %*d %*d %*d %ld %*d %*u %*u %ld",
		       &ut, &st, &thr, &rss);
		pr->ticks = ut + st;
		pr->threads = thr;
		pr->rss = (unsigned long long)rss * page;
		snprintf(p, sizeof p, "/proc/%d", pid);
		struct stat sb;
		pr->uid = stat(p, &sb) ? 0 : sb.st_uid;
		/* 讀寫量：只有自己的程序讀得到 */
		snprintf(p, sizeof p, "/proc/%d/io", pid);
		f = fopen(p, "r");
		if (f) {
			char k[32];
			unsigned long long v;
			while (fscanf(f, "%31s %llu\n", k, &v) == 2)
				if (!strcmp(k, "read_bytes:") || !strcmp(k, "write_bytes:")) pr->io += v;
			fclose(f);
		}
		Proc *o = find_prev(pid);
		if (o && dt > 0) {
			pr->cpu = pr->ticks >= o->ticks ? 100.0 * (pr->ticks - o->ticks) / hz / dt : 0;
			pr->iorate = pr->io >= o->io ? (pr->io - o->io) / dt : 0;
		}
		nproc++;
	}
	if (d) closedir(d);
	qsort(procs, nproc, sizeof *procs, by_pid);
	nprocs = nproc;
}

static int cmp_proc(const void *a, const void *b)
{
	const Proc *x = *(Proc *const *)a, *y = *(Proc *const *)b;
	double vx, vy;
	switch (tab) {
	case 1: vx = x->rss; vy = y->rss; break;
	case 2: vx = x->iorate; vy = y->iorate; if (vx == vy) { vx = x->io; vy = y->io; } break;
	default: vx = x->cpu; vy = y->cpu; if (vx == vy) { vx = x->ticks; vy = y->ticks; } break;
	}
	return vx < vy ? 1 : vx > vy ? -1 : x->pid - y->pid;
}

/* ---------------- 取樣 ---------------- */
static long last_ms;

static void sample(void)
{
	long now = pm_now_ms();
	double dt = last_ms ? (now - last_ms) / 1000.0 : 0;
	last_ms = now;
	read_cpu();
	read_mem();
	read_disk(dt);
	read_net(dt);
	read_procs(dt);
	read_fs();
	push(h_user, cpu_user + cpu_sys);
	push(h_sys, cpu_sys);
	push(h_mem, m_total ? 100.0 * (m_total - m_avail) / m_total : 0);
	push(h_swap, s_total ? 100.0 * (s_total - s_free) / s_total : 0);
	push(h_rd, d_rd);
	push(h_wr, d_wr);
	push(h_rx, n_rx);
	push(h_tx, n_tx);
}

/* ---------------- 顯示 ---------------- */
static void human(char *out, size_t n, double b)
{
	const char *u[] = { "B", "KB", "MB", "GB", "TB" };
	int i = 0;
	while (b >= 1024 && i < 4) { b /= 1024; i++; }
	snprintf(out, n, i == 0 ? "%.0f %s" : b < 10 ? "%.1f %s" : "%.0f %s", b, u[i]);
}

static void rate(char *out, size_t n, double b)
{
	char t[32];
	human(t, sizeof t, b);
	snprintf(out, n, "%s/s", t);
}

static void kill_sel(int sig)
{
	if (!sel_pid) return;
	if (kill(sel_pid, sig)) {
		snprintf(status_msg, sizeof status_msg, errno == EPERM ? _("沒有權限結束程序 %d（屬於其他使用者）")
		         : _("無法結束程序 %d"), sel_pid);
	} else {
		snprintf(status_msg, sizeof status_msg, _("已送出結束訊號給程序 %d"), sel_pid);
		sel_pid = 0;
	}
}

static const char *user_name(uid_t uid)
{
	static struct { uid_t uid; char name[32]; } cache[64];
	static int n;
	for (int i = 0; i < n; i++) if (cache[i].uid == uid) return cache[i].name;
	struct passwd *pw = getpwuid(uid);
	int k = n < (int)LEN(cache) ? n++ : 0;
	cache[k].uid = uid;
	if (pw) snprintf(cache[k].name, sizeof cache[k].name, "%s", pw->pw_name);
	else snprintf(cache[k].name, sizeof cache[k].name, "%u", (unsigned)uid);
	return cache[k].name;
}

static void build_procs(PmUI *u)
{
	for (int i = 0; i < nproc; i++) order[i] = &procs[i];
	qsort(order, nproc, sizeof *order, cmp_proc);
	if (sel_pid) {
		Proc *p = NULL;
		for (int i = 0; i < nproc; i++) if (procs[i].pid == sel_pid) p = &procs[i];
		if (!p) { sel_pid = 0; snprintf(status_msg, sizeof status_msg, "%s", _("程序已結束")); }
		else {
			char t[160];
			snprintf(t, sizeof t, "%s（PID %d）", p->name, p->pid);
			pm_ui_group(u, _("選取的程序"));
			pm_ui_info(u, t, NULL);
			if (pm_ui_button(u, _("要求程序結束"), _("結束"))) kill_sel(SIGTERM);
			if (pm_ui_button(u, _("程序沒有回應時使用"), _("強制結束"))) kill_sel(SIGKILL);
			pm_ui_end(u);
		}
	}
	if (status_msg[0]) pm_ui_note(u, status_msg);
	char cap[96];
	snprintf(cap, sizeof cap, _("程序（共 %d 個）"), nproc);
	pm_ui_group(u, cap);
	for (int i = 0; i < nproc && i < SHOW; i++) {
		Proc *p = order[i];
		char sub[128], right[64], a[32];
		snprintf(sub, sizeof sub, "PID %d · %s · %s %d", p->pid, user_name(p->uid), _("執行緒"), p->threads);
		if (tab == 1) human(right, sizeof right, p->rss);
		else if (tab == 2) { rate(a, sizeof a, p->iorate); snprintf(right, sizeof right, "%s", a); }
		else snprintf(right, sizeof right, "%.1f %%", p->cpu);
		int on = p->pid == sel_pid;
		if (pm_ui_item(u, NULL, p->name, sub, right, on)) {
			sel_pid = on ? 0 : p->pid;
			status_msg[0] = 0;
			u->again = 1;
		}
	}
	pm_ui_end(u);
}

static void build(PmUI *u)
{
	char a[64], b[64], c[64], v[160];
	pm_ui_title(u, _("活動監視器"), NULL);
	/* 健康檢查的「電腦變慢」：幫忙找出是 CPU、記憶體、硬碟還是過熱 */
	pm_ui_group(u, NULL);
	if (pm_ui_button(u, _("電腦變慢了？"), _("找出原因"))) pm_spawn(pm_have("pomelo-doctor") ? "pomelo-doctor --page diagnose" : "pomelo-system --page health --category performance");   /* 健康檢查已併入主機醫生：它的「診斷」頁會找出是哪個程式、哪個原因 */
	pm_ui_end(u);
	pm_ui_group(u, NULL);
	int old = tab;
	static int ntabs;
	if (!ntabs) ntabs = pm_have("pomelo-gpu") ? (int)LEN(tabs) : (int)LEN(tabs) - 1;
	if (pm_ui_segment(u, NULL, tabs, ntabs, &tab) && old != tab) u->again = 1;
	pm_ui_end(u);

	if (tab == 0) {
		const double *data[] = { h_user, h_sys };
		const unsigned col[] = { 0x0a84ff, 0xff453a };
		snprintf(a, sizeof a, _("全部 %.0f%%"), cpu_user + cpu_sys);
		snprintf(b, sizeof b, _("系統 %.0f%%"), cpu_sys);
		const char *leg[] = { a, b };
		pm_ui_group(u, NULL);
		pm_ui_graph(u, _("CPU 使用率"), leg, data, col, 2, HIST, 100);
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		snprintf(v, sizeof v, _("各核心（%d 個）"), ncpu);
		pm_ui_bars(u, v, core_use, NULL, MIN(ncpu, MAXCPU), 0x0a84ff, 0xff453a);
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		snprintf(v, sizeof v, "%.2f  %.2f  %.2f", load1, load5, load15);
		pm_ui_info(u, _("平均負載（1、5、15 分鐘）"), v);
		long up = uptime_s;
		if (up >= 86400) snprintf(v, sizeof v, _("%ld 天 %ld 小時 %ld 分"), up / 86400, up % 86400 / 3600, up % 3600 / 60);
		else snprintf(v, sizeof v, _("%ld 小時 %ld 分"), up / 3600, up % 3600 / 60);
		pm_ui_info(u, _("開機時間"), v);
		snprintf(v, sizeof v, "%d / %d", nprocs, nthreads);
		pm_ui_info(u, _("程序／執行緒"), v);
		pm_ui_end(u);
	} else if (tab == 1) {
		const double *data[] = { h_mem, h_swap };
		const unsigned col[] = { 0x30d158, 0xff9f0a };
		unsigned long long used = m_total - m_avail;
		human(a, sizeof a, used);
		human(b, sizeof b, m_total);
		snprintf(v, sizeof v, _("記憶體 %.0f%%"), h_mem[HIST - 1]);
		snprintf(c, sizeof c, _("置換空間 %.0f%%"), h_swap[HIST - 1]);
		const char *leg[] = { v, c };
		pm_ui_group(u, NULL);
		pm_ui_graph(u, _("記憶體使用量"), leg, data, col, s_total ? 2 : 1, HIST, 100);
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		snprintf(c, sizeof c, "%s / %s", a, b);
		pm_ui_meter(u, _("已使用"), c, m_total ? (double)used / m_total : 0, 0x30d158);
		human(a, sizeof a, m_cached + m_buffers);
		pm_ui_meter(u, _("快取"), a, m_total ? (double)(m_cached + m_buffers) / m_total : 0, 0x64d2ff);
		human(a, sizeof a, m_shmem);
		pm_ui_meter(u, _("共用"), a, m_total ? (double)m_shmem / m_total : 0, 0xbf5af2);
		human(a, sizeof a, m_avail);
		pm_ui_info(u, _("可用"), a);
		if (s_total) {
			human(a, sizeof a, s_total - s_free);
			human(b, sizeof b, s_total);
			snprintf(c, sizeof c, "%s / %s", a, b);
			pm_ui_meter(u, _("置換空間"), c, (double)(s_total - s_free) / s_total, 0xff9f0a);
		} else {
			pm_ui_info(u, _("置換空間"), _("未啟用"));
		}
		pm_ui_end(u);
	} else if (tab == 2) {
		const double *data[] = { h_rd, h_wr };
		const unsigned col[] = { 0x30d158, 0xbf5af2 };
		rate(a, sizeof a, d_rd);
		rate(b, sizeof b, d_wr);
		snprintf(v, sizeof v, _("讀取 %s"), a);
		snprintf(c, sizeof c, _("寫入 %s"), b);
		const char *leg[] = { v, c };
		pm_ui_group(u, NULL);
		pm_ui_graph(u, _("磁碟 I/O"), leg, data, col, 2, HIST, 0);
		pm_ui_end(u);
		pm_ui_group(u, NULL);
		human(a, sizeof a, d_rd_total);
		pm_ui_info(u, _("開機後讀取"), a);
		human(a, sizeof a, d_wr_total);
		pm_ui_info(u, _("開機後寫入"), a);
		pm_ui_end(u);
		if (nfs) {
			pm_ui_group(u, _("儲存空間"));
			for (int i = 0; i < nfs; i++) {
				human(a, sizeof a, fs[i].used);
				human(b, sizeof b, fs[i].size);
				snprintf(c, sizeof c, "%s / %s", a, b);
				double fr = (double)fs[i].used / fs[i].size;
				pm_ui_meter(u, fs[i].dir, c, fr, fr > 0.9 ? 0xff453a : 0x0a84ff);
			}
			pm_ui_end(u);
		}
	} else if (tab == 4) {
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, _("顯卡使用率、顯示記憶體、溫度與 AI 模型"), _("開啟顯卡監視"))) pm_spawn("pomelo-gpu");
		pm_ui_end(u);
		return;   /* 顯卡的資料由顯卡監視自己負責，這裡不列程序 */
	} else {
		const double *data[] = { h_rx, h_tx };
		const unsigned col[] = { 0x0a84ff, 0xff9f0a };
		rate(a, sizeof a, n_rx);
		rate(b, sizeof b, n_tx);
		snprintf(v, sizeof v, _("下載 %s"), a);
		snprintf(c, sizeof c, _("上傳 %s"), b);
		const char *leg[] = { v, c };
		pm_ui_group(u, NULL);
		pm_ui_graph(u, _("網路流量"), leg, data, col, 2, HIST, 0);
		pm_ui_end(u);
		pm_ui_group(u, _("網路介面"));
		int nvirt = 0;
		double vrx = 0, vtx = 0;
		for (int i = 0; i < nifs; i++) {
			if (!ifs[i].seen) continue;
			if (!ifs[i].phys) { nvirt++; vrx += ifs[i].rxs; vtx += ifs[i].txs; continue; }
			char sub[160], tr[32], tt[32];
			human(tr, sizeof tr, ifs[i].rx);
			human(tt, sizeof tt, ifs[i].tx);
			snprintf(sub, sizeof sub, _("累計 下載 %s · 上傳 %s"), tr, tt);
			rate(a, sizeof a, ifs[i].rxs);
			rate(b, sizeof b, ifs[i].txs);
			snprintf(c, sizeof c, "↓ %s  ↑ %s", a, b);
			pm_ui_item(u, NULL, ifs[i].name, sub, c, 0);
		}
		if (nvirt) {
			/* docker、橋接、VPN 等虛擬介面的流量多半和實體網卡重複，合併成一行 */
			char t[96];
			snprintf(t, sizeof t, _("虛擬介面（%d 個）"), nvirt);
			rate(a, sizeof a, vrx);
			rate(b, sizeof b, vtx);
			snprintf(c, sizeof c, "↓ %s  ↑ %s", a, b);
			pm_ui_item(u, NULL, t, _("容器、橋接、VPN 等，不計入上方總流量"), c, 0);
		}
		pm_ui_end(u);
		return;   /* 網路流量無法對應到程序，不列程序 */
	}
	build_procs(u);
}

static void tick(PmUI *u)
{
	sample();
	pm_ui_redraw(u);
}

static cairo_surface_t *icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	pm_rrect(cr, 10, 10, 108, 108, 26, 26);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 10, 0, 118);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.20, 0.21, 0.24);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.08, 0.08, 0.10);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	/* 格線 */
	cairo_set_source_rgba(cr, 1, 1, 1, 0.12);
	cairo_set_line_width(cr, 2);
	for (int i = 1; i < 4; i++) {
		cairo_move_to(cr, 22, 22 + i * 21);
		cairo_line_to(cr, 106, 22 + i * 21);
	}
	cairo_stroke(cr);
	/* 心電圖般的折線 */
	static const double pts[][2] = { {22,78}, {40,78}, {48,60}, {58,92}, {68,40}, {78,84}, {86,70}, {106,70} };
	cairo_move_to(cr, pts[0][0], pts[0][1]);
	for (size_t i = 1; i < LEN(pts); i++) cairo_line_to(cr, pts[i][0], pts[i][1]);
	cairo_set_source_rgb(cr, 0.19, 0.82, 0.35);
	cairo_set_line_width(cr, 7);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_stroke(cr);
	cairo_destroy(cr);
	return s;
}

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	hz = sysconf(_SC_CLK_TCK);
	if (hz <= 0) hz = 100;
	pm_conf_load();
	sample();
	pm_ui_native = 1;   /* build() 裡沒有直接呼叫 X：Wayland 工作階段直接當原生程式 */
	return pm_ui_run(_("活動監視器"), "pomelo-monitor", 680, 720, build, tick, 1000, icon);
}
