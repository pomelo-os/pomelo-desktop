/* SPDX-License-Identifier: GPL-3.0-or-later */
/* snap.c — 收集「現在」的系統狀態（診斷用）：處理器、記憶體、I/O 等待與吃資源的行程、磁碟、溫度、背景工作、失敗服務、網路卡住的跡象、開機分析。
 * 全部讀 /proc 與 /sys（不需要 root）；行程只取名稱（comm）、使用者編號與數字，不讀命令列與路徑。CPU 與 I/O 要量兩次（間隔 0.4 秒）。 */
#include "doctor.h"
#include <ctype.h>
#include <dirent.h>
#include <glob.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

typedef struct { int pid, uid; char comm[24]; unsigned long long ticks; double rss_mb; unsigned long long io; int io_ok; } P1;

static int read_procs(P1 **out)
{
	char p[300];
	DIR *d = opendir(dr_path(p, sizeof p, "/proc"));
	if (!d) { *out = NULL; return 0; }
	P1 *v = NULL;
	int n = 0, cap = 0;
	long page = sysconf(_SC_PAGESIZE);
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
		char sp[400];
		snprintf(sp, sizeof sp, "%s/proc/%s/stat", dr_root(), e->d_name);
		char *t = dr_slurp(sp, NULL);
		if (!t) continue;
		char *lp = strchr(t, '('), *rp = strrchr(t, ')');
		if (!lp || !rp) { free(t); continue; }
		if (n == cap) { cap = cap ? cap * 2 : 256; v = realloc(v, cap * sizeof *v); }
		P1 *q = &v[n];
		memset(q, 0, sizeof *q);
		q->pid = atoi(e->d_name);
		size_t cl = (size_t)(rp - lp - 1);
		snprintf(q->comm, sizeof q->comm, "%.*s", (int)(cl < 23 ? cl : 23), lp + 1);
		/* 括號後：state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime … rss(第 24 欄) */
		char *f = rp + 2;
		unsigned long long ut = 0, st = 0;
		long rss = 0;
		int k = 0;
		char *tok, *sv = NULL;
		for (tok = strtok_r(f, " ", &sv); tok; tok = strtok_r(NULL, " ", &sv), k++) {
			if (k == 11) ut = strtoull(tok, NULL, 10);
			else if (k == 12) st = strtoull(tok, NULL, 10);
			else if (k == 21) { rss = atol(tok); break; }
		}
		q->ticks = ut + st;
		q->rss_mb = (double)rss * page / 1048576.0;
		free(t);
		char dp[400];
		snprintf(dp, sizeof dp, "%s/proc/%s", dr_root(), e->d_name);
		struct stat sb;
		q->uid = stat(dp, &sb) == 0 ? (int)sb.st_uid : -1;
		snprintf(sp, sizeof sp, "%s/proc/%s/io", dr_root(), e->d_name);
		char *io = dr_slurp(sp, NULL);
		if (io) {
			unsigned long long rb = 0, wb = 0;
			const char *a = strstr(io, "read_bytes:"), *b = strstr(io, "write_bytes:");
			if (a) rb = strtoull(a + 11, NULL, 10);
			if (b) wb = strtoull(b + 12, NULL, 10);
			q->io = rb + wb;
			q->io_ok = 1;
			free(io);
		}
		n++;
	}
	closedir(d);
	*out = v;
	return n;
}

static void cpu_totals(unsigned long long *busy, unsigned long long *total, unsigned long long *iowait)
{
	char p[300];
	char *t = dr_slurp(dr_path(p, sizeof p, "/proc/stat"), NULL);
	*busy = *total = *iowait = 0;
	if (!t) return;
	unsigned long long u, n, s, i, w, irq, sirq, st;
	if (sscanf(t, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &u, &n, &s, &i, &w, &irq, &sirq, &st) == 8) {
		*total = u + n + s + i + w + irq + sirq + st;
		*busy = *total - i - w;
		*iowait = w;
	}
	free(t);
}

static unsigned long long vmstat_swap(void)
{
	char p[300];
	char *t = dr_slurp(dr_path(p, sizeof p, "/proc/vmstat"), NULL);
	unsigned long long v = 0;
	if (!t) return 0;
	const char *a = strstr(t, "\npswpin "), *b = strstr(t, "\npswpout ");
	if (a) v += strtoull(a + 8, NULL, 10);
	if (b) v += strtoull(b + 9, NULL, 10);
	free(t);
	return v;
}

static double psi(const char *name)
{
	char p[300], f[100];
	snprintf(f, sizeof f, "/proc/pressure/%s", name);
	char *t = dr_slurp(dr_path(p, sizeof p, f), NULL);
	if (!t) return -1;
	double v = -1;
	const char *s = strstr(t, "some ");
	if (s) { const char *a = strstr(s, "avg10="); if (a) v = atof(a + 6); }
	free(t);
	return v;
}

static int cmp_cpu(const void *a, const void *b) { double x = ((const DrProc *)a)->cpu, y = ((const DrProc *)b)->cpu; return x < y ? 1 : x > y ? -1 : 0; }
static int cmp_mem(const void *a, const void *b) { double x = ((const DrProc *)a)->rss_mb, y = ((const DrProc *)b)->rss_mb; return x < y ? 1 : x > y ? -1 : 0; }
static int cmp_io(const void *a, const void *b) { double x = ((const DrProc *)a)->io_mb, y = ((const DrProc *)b)->io_mb; return x < y ? 1 : x > y ? -1 : 0; }

static void top_n(DrProc *all, int n, int (*cmp)(const void *, const void *), DrProc *out, int *nout, double min)
{
	qsort(all, n, sizeof *all, cmp);
	int k = 0;
	for (int i = 0; i < n && k < 5; i++) {
		double v = cmp == cmp_cpu ? all[i].cpu : cmp == cmp_mem ? all[i].rss_mb : all[i].io_mb;
		if (v < min) break;
		out[k++] = all[i];
	}
	*nout = k;
}

static const struct { const char *prefix; char kind; } bgs[] = {
	{ "clamscan", 's' }, { "freshclam", 's' }, { "clamd", 's' },
	{ "apt", 'u' }, { "apt-get", 'u' }, { "dpkg", 'u' }, { "unattended-upgr", 'u' }, { "dnf", 'u' }, { "yum", 'u' }, { "rpm", 'u' }, { "packagekitd", 'u' }, { "pomelo-software", 'u' },
	{ "tracker-miner", 'i' }, { "tracker-extract", 'i' }, { "baloo_file", 'i' }, { "updatedb", 'i' }, { "plocate-build", 'i' }, { "mlocate", 'i' }, { "fstrim", 'i' },
};

static void read_services(DrSnap *s)
{
	if (!dr_have("systemctl") || getenv("POMELO_DOCTOR_NOSYSTEMD")) return;
	const char *av[] = { "systemctl", "list-units", "--type=service", "--state=failed,activating", "--no-legend", "--plain", "--no-pager", NULL };
	char *o = dr_cmd(av, 3000);
	if (!o) return;
	for (char *l = o; *l && s->nsvc < 8; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		char unit[64], load[16], active[16], sub[24];
		if (sscanf(l, "%63s %15s %15s %23s", unit, load, active, sub) == 4) {
			if (!strcmp(active, "failed")) { snprintf(s->svc[s->nsvc].unit, 64, "%s", unit); s->svc[s->nsvc].restarting = 0; s->nsvc++; }
			else if (!strcmp(active, "activating") && !strcmp(sub, "auto-restart")) { snprintf(s->svc[s->nsvc].unit, 64, "%s", unit); s->svc[s->nsvc].restarting = 1; s->nsvc++; }
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(o);
}

int dr_parse_blame(const char *text, DrBlame *b, int max)
{
	int n = 0;
	for (const char *l = text; *l && n < max; ) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		char line[300];
		snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), l);
		l = nl ? nl + 1 : l + len;
		/* 「 1min 3.2s NetworkManager-wait-online.service」：最後一欄是名稱，前面是時間 */
		char *last = strrchr(line, ' ');
		if (!last || !last[1]) continue;
		char name[64];
		snprintf(name, sizeof name, "%s", last + 1);
		if (!strchr(name, '.')) continue;
		*last = 0;
		double sec = dr_parse_secs(line);
		if (sec <= 0) continue;
		snprintf(b[n].name, sizeof b[n].name, "%s", name);
		b[n].secs = sec;
		n++;
	}
	return n;
}

static void read_boot(DrSnap *s)
{
	s->boot_s = -1; s->boot_kernel_s = s->boot_user_s = -1;
	if (!dr_have("systemd-analyze") || getenv("POMELO_DOCTOR_NOSYSTEMD")) return;
	const char *a1[] = { "systemd-analyze", "time", NULL };
	char *o = dr_cmd(a1, 5000);
	if (o) {
		double k, u, t;
		if (dr_parse_analyze_time(o, &k, &u, &t) == 0) { s->boot_kernel_s = k; s->boot_user_s = u; s->boot_s = (k >= 0 && u >= 0) ? k + u : t; }
		free(o);
	}
	const char *a2[] = { "systemd-analyze", "blame", "--no-pager", NULL };
	o = dr_cmd(a2, 8000);
	if (o) { s->nblame = dr_parse_blame(o, s->blame, 8); free(o); }
}

/* 顯卡（pomelo-gpu --brief，一行：n= vram= util= temp= thr= name=）：只有 PATH 有 pomelo-gpu、而且沒有在測試用的假根目錄時才問；沒有 NVIDIA 顯示卡時 pomelo-gpu 幾毫秒就回來 */
static void snap_gpu(DrSnap *s)
{
	if (dr_root()[0]) return;
	FILE *f = popen("pomelo-gpu --brief 2>/dev/null", "r");
	if (!f) return;
	char line[256] = "";
	if (fgets(line, sizeof line, f)) {
		int n = 0, thr = 0;
		double v = -1, u = -1, t = -1;
		char nm[64] = "";
		if (sscanf(line, "n=%d vram=%lf util=%lf temp=%lf thr=%d name=%63s", &n, &v, &u, &t, &thr, nm) >= 5 && n > 0 && (v >= 0 || u >= 0 || t >= 0)) {
			s->gpu_vram = v; s->gpu_util = u; s->gpu_temp = t; s->gpu_thr = thr;
			for (char *p = nm; *p; p++) if (*p == '_') *p = ' ';
			snprintf(s->gpu_name, sizeof s->gpu_name, "%s", nm[0] ? nm : "GPU");
		}
	}
	pclose(f);
}

void dr_snap_collect(DrSnap *s, const DrHist *h, int with_boot)
{
	memset(s, 0, sizeof *s);
	s->ts = time(NULL);
	s->psi_cpu = s->psi_io = s->psi_mem = -1;
	s->temp = s->freq_ratio = -1;
	s->gpu_vram = s->gpu_util = s->gpu_temp = -1;
	s->boot_s = -1;
	s->base_boot = s->base_mem_avail = s->base_load = s->base_swap = -1;
	s->ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
	if (s->ncpu < 1) s->ncpu = 1;
	snap_gpu(s);          /* 在量測 CPU 與 I/O 之前做，不干擾量測 */
	/* 第一次量測 */
	P1 *p1, *p2;
	int n1 = read_procs(&p1);
	unsigned long long b1, t1, w1, b2, t2, w2;
	cpu_totals(&b1, &t1, &w1);
	unsigned long long sw1 = vmstat_swap();
	struct timespec a, b;
	clock_gettime(CLOCK_MONOTONIC, &a);
	struct timespec ts = { 0, getenv("POMELO_DOCTOR_FAST") ? 20000000L : 400000000L };
	nanosleep(&ts, NULL);
	int n2 = read_procs(&p2);
	cpu_totals(&b2, &t2, &w2);
	unsigned long long sw2 = vmstat_swap();
	clock_gettime(CLOCK_MONOTONIC, &b);
	double dt = (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9;
	if (dt <= 0) dt = 0.4;
	if (t2 > t1) { s->cpu_busy = 100.0 * (b2 - b1) / (t2 - t1); s->iowait = 100.0 * (w2 - w1) / (t2 - t1); }
	s->swap_io = (double)(sw2 - sw1) / dt;
	double hz = (double)sysconf(_SC_CLK_TCK);
	DrProc *all = calloc(n2 + 1, sizeof *all);
	int na = 0;
	for (int i = 0; i < n2; i++) {
		const P1 *q = &p2[i];
		const P1 *o = NULL;
		for (int k = 0; k < n1; k++) if (p1[k].pid == q->pid) { o = &p1[k]; break; }
		DrProc *d = &all[na++];
		d->pid = q->pid; d->uid = q->uid;
		snprintf(d->comm, sizeof d->comm, "%s", q->comm);
		d->rss_mb = q->rss_mb;
		d->cpu = o && q->ticks >= o->ticks ? 100.0 * (double)(q->ticks - o->ticks) / hz / dt : 0;
		d->io_mb = (o && o->io_ok && q->io_ok && q->io >= o->io) ? (double)(q->io - o->io) / 1048576.0 / dt : 0;
	}
	/* 背景工作 */
	for (int i = 0; i < na && s->nbg < 8; i++) {
		for (size_t k = 0; k < LEN(bgs); k++) {
			if (strncmp(all[i].comm, bgs[k].prefix, strlen(bgs[k].prefix))) continue;
			/* packagekitd 常駐但閒置，要有一點 CPU 才算「正在做」 */
			if (!strcmp(bgs[k].prefix, "packagekitd") && all[i].cpu < 2) continue;
			int dup = 0;
			for (int j = 0; j < s->nbg; j++) if (!strcmp(s->bg[j], all[i].comm)) dup = 1;
			if (!dup) { snprintf(s->bg[s->nbg], 32, "%s", all[i].comm); s->bgkind[s->nbg] = bgs[k].kind; s->nbg++; }
			break;
		}
	}
	top_n(all, na, cmp_io, s->top_io, &s->nio_p, 0.5);
	top_n(all, na, cmp_cpu, s->top_cpu, &s->ncpu_p, 3.0);
	top_n(all, na, cmp_mem, s->top_mem, &s->nmem_p, 50.0);
	free(all); free(p1); free(p2);
	/* 負載、記憶體 */
	char p[300];
	char *t = dr_slurp(dr_path(p, sizeof p, "/proc/loadavg"), NULL);
	if (t) { sscanf(t, "%lf %lf %lf", &s->load1, &s->load5, &s->load15); free(t); }
	t = dr_slurp(dr_path(p, sizeof p, "/proc/meminfo"), NULL);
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
	s->psi_cpu = psi("cpu"); s->psi_io = psi("io"); s->psi_mem = psi("memory");
	t = dr_slurp(dr_path(p, sizeof p, "/proc/uptime"), NULL);
	if (t) { s->uptime_s = atof(t); free(t); }
	/* 磁碟 */
	t = dr_slurp(dr_path(p, sizeof p, "/proc/mounts"), NULL);
	if (t) {
		char seen[16][64];
		int ns = 0;
		for (char *l = t; *l && s->nmnt < DR_MAXMNT; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			char dev[200], mp[200], fs[40];
			int sc = sscanf(l, "%199s %199s %39s", dev, mp, fs) == 3;
			/* 真的磁碟，加上 /tmp、/dev/shm、/var/tmp 這幾個暫存用的 tmpfs（塞滿了程式會寫不進東西） */
			int real = sc && !strncmp(dev, "/dev/", 5) && strncmp(dev, "/dev/loop", 9) && strncmp(mp, "/snap", 5) && strncmp(mp, "/var/lib/docker", 15) && strcmp(fs, "squashfs") && strcmp(fs, "iso9660");
			int tmpfs = sc && !strcmp(fs, "tmpfs") && (!strcmp(mp, "/tmp") || !strcmp(mp, "/dev/shm") || !strcmp(mp, "/var/tmp"));
			if (real || tmpfs) {
				int dup = 0;
				if (!tmpfs) for (int i = 0; i < ns; i++) if (!strcmp(seen[i], dev)) dup = 1;
				double tot, av, ip;
				if (!dup && ns < 16 && dr_disk_stat(mp, &tot, &av, &ip) == 0) {
					snprintf(seen[ns++], 64, "%s", dev);
					int i = s->nmnt++;
					snprintf(s->mnt[i].path, sizeof s->mnt[i].path, "%s", mp);
					s->mnt[i].total = tot;
					s->mnt[i].avail = av;
					s->mnt[i].inode_pct = ip;
				}
			}
			if (!nl) break;
			l = nl + 1;
		}
		free(t);
	}
	/* 溫度與降頻 */
	{
		glob_t g;
		char pat[300];
		double best = -1;
		const char *pats[] = { "/sys/class/thermal/thermal_zone*/temp", "/sys/class/hwmon/hwmon*/temp*_input" };
		for (int k = 0; k < 2; k++) {
			dr_path(pat, sizeof pat, pats[k]);
			if (glob(pat, 0, NULL, &g) == 0) {
				for (size_t i = 0; i < g.gl_pathc; i++) {
					char *x = dr_slurp(g.gl_pathv[i], NULL);
					if (x) { double v = atof(x) / 1000.0; free(x); if (v > 1 && v < 125 && v > best) best = v; }
				}
				globfree(&g);
			}
		}
		s->temp = best;
		dr_path(pat, sizeof pat, "/sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_cur_freq");
		double minr = -1;   /* 取最快的那顆核心：閒置的核心本來就會降到最低頻率，忙的時候最快的核心還跑不到最高速度才是降速 */
		if (glob(pat, 0, NULL, &g) == 0) {
			for (size_t i = 0; i < g.gl_pathc; i++) {
				char mx[500];
				snprintf(mx, sizeof mx, "%.*s/cpuinfo_max_freq", (int)(strrchr(g.gl_pathv[i], '/') - g.gl_pathv[i]), g.gl_pathv[i]);
				char *a1 = dr_slurp(g.gl_pathv[i], NULL), *m1 = dr_slurp(mx, NULL);
				if (a1 && m1 && atof(m1) > 0) { double r = atof(a1) / atof(m1); if (r > minr) minr = r; }
				free(a1); free(m1);
			}
			globfree(&g);
		}
		if (minr >= 0 && minr <= 1.5) s->freq_ratio = minr;
		dr_path(pat, sizeof pat, "/sys/devices/system/cpu/cpu[0-9]*/thermal_throttle/core_throttle_count");
		if (glob(pat, 0, NULL, &g) == 0) {
			for (size_t i = 0; i < g.gl_pathc; i++) { char *x = dr_slurp(g.gl_pathv[i], NULL); if (x) { s->throttle += atol(x); free(x); } }
			globfree(&g);
		}
	}
	/* 網路卡住的跡象 */
	{
		static const char *fs[] = { "/proc/net/tcp", "/proc/net/tcp6" };
		for (int i = 0; i < 2; i++) {
			t = dr_slurp(dr_path(p, sizeof p, fs[i]), NULL);
			if (!t) continue;
			DrSocks so = { 0 };
			dr_net_parse(t, "tcp", i, &so);
			for (int k = 0; k < so.n; k++) { if (!strcmp(so.v[k].state, "SYN_SENT")) s->syn_sent++; else if (!strcmp(so.v[k].state, "CLOSE_WAIT")) s->close_wait++; }
			dr_socks_free(&so);
			free(t);
		}
	}
	s->reboot_required = access(dr_path(p, sizeof p, "/var/run/reboot-required"), F_OK) == 0 || access(dr_path(p, sizeof p, "/run/reboot-required"), F_OK) == 0;
	read_services(s);
	if (dr_have("journalctl") && !getenv("POMELO_DOCTOR_NOSYSTEMD")) {
		const char *av[] = { "journalctl", "--disk-usage", NULL };
		char *o = dr_cmd(av, 3000);
		if (o) {
			const char *tk = strstr(o, "take up ");
			if (tk) { double v = atof(tk + 8); const char *u = tk + 8; while (*u && (isdigit((unsigned char)*u) || *u == '.')) u++; s->journal_mb = *u == 'G' ? v * 1024 : *u == 'M' ? v : *u == 'K' ? v / 1024 : *u == 'T' ? v * 1048576 : 0; }
			free(o);
		}
	}
	if (with_boot) read_boot(s);
	dr_snap_baseline(s, h);
}

/* 歷史基準：最近 90 天的中位數（沒有歷史的欄位是 -1） */
void dr_snap_baseline(DrSnap *s, const DrHist *h)
{
	s->base_boot = s->base_mem_avail = s->base_load = s->base_swap = -1;
	s->base_n = s->base_days = 0;
	if (h && h->ns >= 5) {
		time_t tt[3000]; double yy[3000];
		int n = dr_series(h, DR_M_BOOT, NULL, s->ts - 90 * DR_DAY, s->ts, tt, yy, 3000);
		if (n >= 3) s->base_boot = dr_median(yy, n);
		n = dr_series(h, DR_M_MEM, NULL, s->ts - 90 * DR_DAY, s->ts, tt, yy, 3000);
		if (n >= 5) s->base_mem_avail = dr_median(yy, n);
		n = dr_series(h, DR_M_LOAD, NULL, s->ts - 90 * DR_DAY, s->ts, tt, yy, 3000);
		if (n >= 5) s->base_load = dr_median(yy, n);
		n = dr_series(h, DR_M_SWAP, NULL, s->ts - 90 * DR_DAY, s->ts, tt, yy, 3000);
		if (n >= 5) s->base_swap = dr_median(yy, n);
		s->base_n = h->ns;
		s->base_days = (int)((h->s[h->ns - 1].ts - h->s[0].ts) / DR_DAY);
	}
}


/* 採樣用：吃記憶體最多的三個行程「名稱」（只有名稱；使用者在設定開啟「記錄行程名稱」才會呼叫） */
void dr_top_mem_names(char *out, size_t n)
{
	P1 *v;
	int c = read_procs(&v);
	out[0] = 0;
	/* 同名的合併（瀏覽器有很多行程） */
	typedef struct { char name[24]; double mb; } G;
	G g[64];
	int ng = 0;
	for (int i = 0; i < c; i++) {
		int k = -1;
		for (int j = 0; j < ng; j++) if (!strcmp(g[j].name, v[i].comm)) k = j;
		if (k < 0 && ng < 64) { k = ng++; snprintf(g[k].name, sizeof g[k].name, "%s", v[i].comm); g[k].mb = 0; }
		if (k >= 0) g[k].mb += v[i].rss_mb;
	}
	for (int r = 0; r < 3; r++) {
		int best = -1;
		for (int j = 0; j < ng; j++) if (g[j].mb > 100 && (best < 0 || g[j].mb > g[best].mb)) best = j;
		if (best < 0) break;
		size_t l = strlen(out);
		snprintf(out + l, n - l, "%s%s", l ? "," : "", g[best].name);
		g[best].mb = 0;
	}
	free(v);
}
