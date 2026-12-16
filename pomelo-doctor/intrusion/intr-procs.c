/* SPDX-License-Identifier: GPL-3.0-or-later */
/* intr-procs.c — 行程異常與網路連線異常
 *
 * 行程：已刪除卻還在跑的執行檔、從暫存資料夾執行、LD_PRELOAD、名稱與執行檔不符、反向 shell、挖礦／殭屍網路名稱、隱藏行程、
 *       CPU 長期吃滿。網路：對外連線摘要、挖礦池埠、Tor 埠、不尋常的監聽。全部讀 /proc（唯讀）。
 *
 * 誠實說明：隱藏行程的偵測是比對「/proc 列舉」「直接 stat /proc/<pid>」「cgroup 清單」三個來源的差異；
 * 被攻陷的核心可以讓三個來源一致地說謊，所以「沒發現」不代表沒有。 */
#include "intr.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>

typedef struct {
	int pid, ppid, uid;
	char comm[24];
	char exe[INTR_PATH];
	int deleted, memfd, has_exe, kthread, in_ct, unreadable;
	char cmd[300];
	unsigned long stdio_ino[3];     /* fd 0～2 若是 socket 的 inode（沒有＝0）：之後對照 /proc/net 看是不是網際網路連線 */
	unsigned long socks[24]; int nsock;
	char ldpre[260];
	double cpu_avg; double age_s;
	int maps_tmp;                   /* 暫存資料夾的函式庫映射數 */
	char maps_first[200];
} IProc;

static IProc *PT;
static int nPT;
static int pt_ready;

static void pt_free(void) { free(PT); PT = NULL; nPT = 0; pt_ready = 0; }

static int read_small(const char *path, char *out, size_t n)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) return -1;
	ssize_t r = read(fd, out, n - 1);
	close(fd);
	if (r < 0) return -1;
	out[r] = 0;
	return (int)r;
}

static int numeric(const char *s) { if (!*s) return 0; for (; *s; s++) if (!isdigit((unsigned char)*s)) return 0; return 1; }

static void scan_one(const ICtx *c, const char *pidstr, IProc *p, const char *initns, int do_maps)
{
	char path[INTR_PATH], buf[4096];
	const char *R = dr_root();
	memset(p, 0, sizeof *p);
	p->pid = atoi(pidstr);
	snprintf(path, sizeof path, "%s/proc/%s/stat", R, pidstr);
	int n = read_small(path, buf, sizeof buf);
	if (n <= 0) { p->pid = -1; return; }
	char *rp = strrchr(buf, ')');
	if (rp) {
		unsigned long long ut = 0, st = 0, start = 0;
		int ppid = 0;
		sscanf(rp + 2, "%*c %d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu %*d %*d %*d %*d %*d %*d %llu", &ppid, &ut, &st, &start);
		p->ppid = ppid;
		long hz = sysconf(_SC_CLK_TCK);
		if (hz <= 0) hz = 100;
		char ub[128];
		snprintf(path, sizeof path, "%s/proc/uptime", R);
		double up = 0;
		if (read_small(path, ub, sizeof ub) > 0) up = atof(ub);
		p->age_s = up - (double)start / hz;
		if (p->age_s > 0) p->cpu_avg = ((double)(ut + st) / hz) / p->age_s;
	}
	snprintf(path, sizeof path, "%s/proc/%s/comm", R, pidstr);
	if (read_small(path, p->comm, sizeof p->comm) > 0) p->comm[strcspn(p->comm, "\n")] = 0;
	snprintf(path, sizeof path, "%s/proc/%s/status", R, pidstr);
	if (read_small(path, buf, sizeof buf) > 0) { char *u = strstr(buf, "\nUid:"); if (u) p->uid = atoi(u + 5); }
	snprintf(path, sizeof path, "%s/proc/%s/exe", R, pidstr);
	char exe[INTR_PATH];
	ssize_t l = readlink(path, exe, sizeof exe - 1);
	if (l > 0) {
		exe[l] = 0;
		p->has_exe = 1;
		if (l > 10 && !strcmp(exe + l - 10, " (deleted)")) { p->deleted = 1; exe[l - 10] = 0; }
		if (!strncmp(exe, "/memfd:", 7)) p->memfd = 1;
		snprintf(p->exe, sizeof p->exe, "%s", exe);
	} else if (errno == EACCES) p->unreadable = 1;
	else p->kthread = 1;
	snprintf(path, sizeof path, "%s/proc/%s/cmdline", R, pidstr);
	int cn = read_small(path, p->cmd, sizeof p->cmd);
	if (cn > 0) { for (int i = 0; i < cn - 1; i++) if (!p->cmd[i]) p->cmd[i] = ' '; }
	else p->cmd[0] = 0;
	/* 容器：mnt 命名空間與 init 不同，或 cgroup 路徑含容器關鍵字 */
	snprintf(path, sizeof path, "%s/proc/%s/ns/mnt", R, pidstr);
	char ns[64];
	l = readlink(path, ns, sizeof ns - 1);
	if (l > 0) { ns[l] = 0; if (initns[0] && strcmp(ns, initns)) p->in_ct = 1; }
	snprintf(path, sizeof path, "%s/proc/%s/cgroup", R, pidstr);
	if (read_small(path, buf, sizeof buf) > 0 && (strstr(buf, "/docker/") || strstr(buf, "docker-") || strstr(buf, "kubepods") || strstr(buf, "/lxc") || strstr(buf, "libpod") || strstr(buf, "containerd"))) p->in_ct = 1;
	/* fd：socket 與標準輸入輸出 */
	snprintf(path, sizeof path, "%s/proc/%s/fd", R, pidstr);
	DIR *d = opendir(path);
	if (d) {
		struct dirent *e;
		while ((e = readdir(d))) {
			if (!isdigit((unsigned char)e->d_name[0])) continue;
			char fp[INTR_PATH + 24], tgt[64];
			snprintf(fp, sizeof fp, "%s/%s", path, e->d_name);
			ssize_t k = readlink(fp, tgt, sizeof tgt - 1);
			if (k <= 0) continue;
			tgt[k] = 0;
			if (strncmp(tgt, "socket:[", 8)) continue;
			int fdn = atoi(e->d_name);
			unsigned long ino = strtoul(tgt + 8, NULL, 10);
			if (fdn >= 0 && fdn <= 2) p->stdio_ino[fdn] = ino;
			if (p->nsock < 24) p->socks[p->nsock++] = ino;
		}
		closedir(d);
	}
	/* 環境變數（自己的或 root 才讀得到） */
	snprintf(path, sizeof path, "%s/proc/%s/environ", R, pidstr);
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd >= 0) {
		static char env[65536];
		ssize_t r = read(fd, env, sizeof env - 1);
		close(fd);
		for (ssize_t i = 0; i < r; ) {
			size_t el = strnlen(env + i, (size_t)(r - i));
			if (!strncmp(env + i, "LD_PRELOAD=", 11) && el > 11) { snprintf(p->ldpre, sizeof p->ldpre, "%.250s", env + i + 11); break; }
			i += (ssize_t)el + 1;
		}
	}
	/* 記憶體映射：暫存資料夾裡的函式庫（只在完整模式，容器內的略過） */
	if (do_maps && !p->in_ct && !p->kthread) {
		snprintf(path, sizeof path, "%s/proc/%s/maps", R, pidstr);
		FILE *f = fopen(path, "r");
		if (f) {
			char line[1024];
			int nl = 0;
			while (fgets(line, sizeof line, f) && nl++ < 20000) {
				char *m = strchr(line, '/');
				if (!m) continue;
				if (!(intr_is_tmpdir(m) || strstr(m, "/memfd:"))) continue;
				if (!strstr(m, ".so")) continue;
				if (intr_benign_tmp_exe(m)) continue;
				p->maps_tmp++;
				if (!p->maps_first[0]) { m[strcspn(m, "\n")] = 0; snprintf(p->maps_first, sizeof p->maps_first, "%.190s", m); }
			}
			fclose(f);
		}
	}
	(void)c;
}

static int cmp_pid(const void *a, const void *b) { return ((const IProc *)a)->pid - ((const IProc *)b)->pid; }

static void pt_build(ICtx *c)
{
	if (pt_ready) return;
	pt_ready = 1;
	char path[INTR_PATH], initns[64] = "";
	snprintf(path, sizeof path, "%s/proc/1/ns/mnt", dr_root());
	ssize_t l = readlink(path, initns, sizeof initns - 1);
	if (l > 0) initns[l] = 0; else initns[0] = 0;
	snprintf(path, sizeof path, "%s/proc", dr_root());
	DIR *d = opendir(path);
	if (!d) return;
	int cap = 0;
	struct dirent *e;
	int unread = 0;
	while ((e = readdir(d))) {
		if (!numeric(e->d_name)) continue;
		if (c->o->cancel && *c->o->cancel) break;
		if (nPT == cap) { cap = cap ? cap * 2 : 256; PT = realloc(PT, (size_t)cap * sizeof *PT); }
		scan_one(c, e->d_name, &PT[nPT], initns, !c->o->light);
		if (PT[nPT].pid < 0) continue;
		if (PT[nPT].unreadable) unread++;
		nPT++;
	}
	closedir(d);
	qsort(PT, (size_t)nPT, sizeof *PT, cmp_pid);
	c->nproc = nPT;   /* const 的指標內容可改 */
	if (unread) { c->skipped++; snprintf(c->skip_why, sizeof c->skip_why, _("有 %d 個其他使用者的行程需要管理員權限才看得到細節"), unread); }
}

static const char *const shells[] = { "bash", "sh", "dash", "zsh", "ksh", "fish", "ash", "csh", "tcsh", "busybox" };
static int is_shell(const char *comm) { for (size_t i = 0; i < LEN(shells); i++) if (!strcmp(comm, shells[i])) return 1; return 0; }
static int is_interp(const char *comm) { return !strncmp(comm, "python", 6) || !strncmp(comm, "perl", 4) || !strncmp(comm, "ruby", 4) || !strncmp(comm, "php", 3) || !strcmp(comm, "nc") || !strcmp(comm, "ncat") || !strcmp(comm, "socat") || !strcmp(comm, "netcat"); }

static const char *lowname(const char *s, char *out, size_t n) { size_t i = 0; for (; s[i] && i < n - 1; i++) out[i] = (char)tolower((unsigned char)s[i]); out[i] = 0; return out; }

/* 取得某個 socket inode 的連線資訊（來自 /proc/net 底下的檔案） */
static DrSocks SK;
static int sk_ready;
static void sk_build(void)
{
	if (sk_ready) return;
	sk_ready = 1;
	static const struct { const char *f, *proto; int v6; } src[] = { { "/proc/net/tcp", "tcp", 0 }, { "/proc/net/tcp6", "tcp6", 1 }, { "/proc/net/udp", "udp", 0 }, { "/proc/net/udp6", "udp6", 1 } };
	for (size_t i = 0; i < LEN(src); i++) {
		char p[INTR_PATH];
		char *t = intr_slurp_max(intr_R(p, sizeof p, src[i].f), 16u << 20, NULL);
		if (!t) continue;
		dr_net_parse(t, src[i].proto, src[i].v6, &SK);
		free(t);
	}
}
static const DrSock *sock_of(unsigned long inode)
{
	for (int i = 0; i < SK.n; i++) if (SK.v[i].inode == inode && inode) return &SK.v[i];
	return NULL;
}
static int proc_has_external(const IProc *p, const DrSock **which)
{
	for (int i = 0; i < p->nsock; i++) {
		const DrSock *s = sock_of(p->socks[i]);
		if (s && !s->listen && s->scope == 3 && strcmp(s->raddr, "0.0.0.0") && strcmp(s->raddr, "::")) { if (which) *which = s; return 1; }
	}
	return 0;
}

static void set_proc(IFind *f, const IProc *p)
{
	f->pid = p->pid;
	struct passwd *pw = NULL;
	(void)pw;
	snprintf(f->user, sizeof f->user, "uid%d", p->uid);
}

static const char *kindname(const char *k)
{
	if (!strcmp(k, "miner")) return _("挖礦程式");
	if (!strcmp(k, "botnet")) return _("殭屍網路／挖礦木馬");
	if (!strcmp(k, "scanner")) return _("網路掃描工具");
	if (!strcmp(k, "rootkit")) return _("rootkit");
	return _("後門");
}

/* ---------------------------------------------------------------- 隱藏行程 */

static int in_pt(int pid) { IProc key = { .pid = pid }; return nPT && bsearch(&key, PT, (size_t)nPT, sizeof *PT, cmp_pid) != NULL; }

static void hidden_check(ICtx *c)
{
	char path[INTR_PATH], buf[64];
	long maxpid = 32768, last = 0;
	if (read_small(intr_R(path, sizeof path, "/proc/sys/kernel/pid_max"), buf, sizeof buf) > 0) maxpid = atol(buf);
	if (read_small(intr_R(path, sizeof path, "/proc/sys/kernel/ns_last_pid"), buf, sizeof buf) > 0) last = atol(buf);
	long top = 0;
	for (int i = 0; i < nPT; i++) if (PT[i].pid > top) top = PT[i].pid;
	long lim = (top > last ? top : last) + 4096;
	if (c->o->deep || lim > maxpid) lim = maxpid;
	if (lim < 4096) lim = 4096;
	if (lim > 4194304) lim = 4194304;
	char list[400] = "";
	int nh = 0;
	int cand[16];
	/* 輕量模式只掃兩段：1～65535（舊的與系統行程）以及「最近分配的 PID」前後（新的行程都從那裡接著配）；
	 * 完整模式（--deep）掃到 pid_max。PID 會繞一圈，所以 top（最大的行程 PID）不能拿來當範圍。 */
	long seg2_lo = last > 131072 ? last - 131072 : 1, seg2_hi = last + 4096 < maxpid ? last + 4096 : maxpid;
	if (!c->o->deep) { if (seg2_lo <= 65536) { seg2_lo = 65537; } lim = seg2_hi > 65535 ? seg2_hi : 65535; }
	for (long pid = 1; pid <= lim; pid++) {
		if (!c->o->deep && pid == 65536 && seg2_lo > 65536) pid = seg2_lo;
		if ((pid & 0xffff) == 0 && c->o->cancel && *c->o->cancel) return;
		if (in_pt((int)pid)) continue;
		struct stat st;
		snprintf(path, sizeof path, "%s/proc/%ld", dr_root(), pid);
		if (stat(path, &st) || !S_ISDIR(st.st_mode)) continue;
		/* 執行緒不在 /proc 列舉裡，但直接 stat 得到：看 Tgid */
		char sp[INTR_PATH + 16], sb[1024];
		snprintf(sp, sizeof sp, "%s/status", path);
		if (read_small(sp, sb, sizeof sb) <= 0) continue;
		char *tg = strstr(sb, "\nTgid:");
		if (tg && atol(tg + 6) != pid) continue;
		if (nh < 16) cand[nh] = (int)pid;
		nh++;
	}
	/* 重新列舉一次：剛好在掃描中誕生的行程不算 */
	if (nh) {
		pt_free();
		pt_build(c);
		int real = 0;
		for (int i = 0; i < nh && i < 16; i++) {
			if (in_pt(cand[i])) continue;
			/* 還在嗎？一閃而過的短命行程（掃描期間才產生又結束的）不算 */
			char chk[INTR_PATH + 24], sb2[512];
			struct stat st2;
			snprintf(chk, sizeof chk, "%s/proc/%d", dr_root(), cand[i]);
			if (stat(chk, &st2)) continue;
			snprintf(chk, sizeof chk, "%s/proc/%d/status", dr_root(), cand[i]);
			if (read_small(chk, sb2, sizeof sb2) <= 0) continue;
			real++;
			char nm[40] = "?", sp[INTR_PATH];
			snprintf(sp, sizeof sp, "%s/proc/%d/comm", dr_root(), cand[i]);
			if (read_small(sp, nm, sizeof nm) > 0) nm[strcspn(nm, "\n")] = 0;
			if (strlen(list) < sizeof list - 60) snprintf(list + strlen(list), sizeof list - strlen(list), "%sPID %d（%s）", list[0] ? "、" : "", cand[i], nm);
		}
		if (real) {
			IFind *f = intr_add(c->out, "intr.proc.hidden", IC_PROC, DR_SEV_CRIT, 75);
			intr_set_title(f, _("發現 %d 個「藏起來」的行程：/proc 的列舉看不到，但直接查得到"), real);
			snprintf(f->why, sizeof f->why, "%s", _("正常的行程都會出現在行程清單（ps、top）裡。有行程不在清單、卻查得到，是 rootkit 隱藏自己的典型跡象。"));
			intr_add_evidence(f, "%s", list);
			snprintf(f->advice, sizeof f->advice, "%s", _("先保存證據（建立證據包）並斷開網路，再用外部乾淨的環境（開機光碟）檢查；不要在這台機器上殺掉或刪除。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("有一些特殊情況：某些資安軟體或容器執行環境會讓 /proc 的列舉與實際不一致。如果你的電腦有裝這類軟體，請向管理員確認。"));
			intr_set_subject(f, list, 0);
		}
	}
}

/* cgroup 裡有、/proc 列舉沒有的 PID：走一遍 cgroup 階層，收集不在 /proc 列舉裡的 PID（不要求 stat 得到：有些 rootkit 連直接查也擋） */
static int cg_depth_files;
static int cgc[2][128], ncgc[2];
static char cgname[128][48];
static void cg_walk(const char *dir, int depth, int pass)
{
	if (depth > 8 || cg_depth_files > 6000) return;
	char p[INTR_PATH + 300];
	snprintf(p, sizeof p, "%s/cgroup.procs", dir);
	char *t = intr_slurp_max(p, 1 << 20, NULL);
	cg_depth_files++;
	if (t) {
		for (char *l = t; *l; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			int pid = atoi(l);
			if (pid > 0 && !in_pt(pid) && ncgc[pass] < 128) {
				cgc[pass][ncgc[pass]] = pid;
				if (pass == 0) snprintf(cgname[ncgc[pass]], sizeof cgname[0], "%s", strrchr(dir, '/') ? strrchr(dir, '/') + 1 : dir);
				ncgc[pass]++;
			}
			if (!nl) break;
			l = nl + 1;
		}
		free(t);
	}
	DIR *d = opendir(dir);
	struct dirent *e;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char sub[INTR_PATH + 300];
		snprintf(sub, sizeof sub, "%s/%s", dir, e->d_name);
		struct stat st;
		if (lstat(sub, &st) || !S_ISDIR(st.st_mode)) continue;
		cg_walk(sub, depth + 1, pass);
	}
	if (d) closedir(d);
}

static void cgroup_check(ICtx *c)
{
	char root[INTR_PATH];
	intr_R(root, sizeof root, "/sys/fs/cgroup");
	struct stat st;
	if (stat(root, &st)) return;
	cg_depth_files = 0; ncgc[0] = ncgc[1] = 0;
	cg_walk(root, 0, 0);
	if (!ncgc[0]) return;
	/* 重新列舉 /proc 再走一次 cgroup：兩次都在 cgroup 裡、/proc 卻始終沒有的才算（掃描期間產生或結束的行程會被濾掉） */
	pt_free(); pt_build(c);
	cg_depth_files = 0;
	cg_walk(root, 0, 1);
	char list[400] = "";
	int hid = 0;
	for (int i = 0; i < ncgc[0]; i++) {
		int again = 0;
		for (int j = 0; j < ncgc[1]; j++) if (cgc[1][j] == cgc[0][i]) again = 1;
		if (!again || in_pt(cgc[0][i])) continue;
		hid++;
		if (strlen(list) < sizeof list - 60) snprintf(list + strlen(list), sizeof list - strlen(list), "%sPID %d（%s）", list[0] ? "、" : "", cgc[0][i], cgname[i]);
	}
	if (hid) {
		IFind *f = intr_add(c->out, "intr.proc.hidden.cgroup", IC_PROC, DR_SEV_CRIT, 70);
		intr_set_title(f, _("cgroup 裡有 %d 個行程，/proc 的行程清單卻看不到"), hid);
		snprintf(f->why, sizeof f->why, "%s", _("cgroup 是核心自己記的帳，rootkit 通常只改 /proc 的顯示、很少改 cgroup；兩邊對不起來，是行程被隱藏的跡象。"));
		intr_add_evidence(f, "%s", list);
		snprintf(f->advice, sizeof f->advice, "%s", _("先保存證據（建立證據包）並斷開網路，再用外部乾淨的環境檢查。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("在容器或其他 PID 命名空間裡看到的 cgroup 可能包含看不見的行程；如果你是在容器裡執行這項檢查，這一項不準。"));
		intr_set_subject(f, list, 0);
	}
}

/* ---------------------------------------------------------------- 行程檢查 */

static const char *const cpu_benign[] = { "cc1", "cc1plus", "gcc", "g++", "make", "ninja", "rustc", "cargo", "ffmpeg", "x264", "x265", "handbrake", "clamscan", "clamd", "tracker-miner", "baloo_file", "apt", "dpkg", "dnf", "rpm", "packagekitd",
	"gnome-software", "chrome", "firefox", "java", "node", "python3", "code", "blender", "steam", "pomelo-compositor", "Xorg", "kswapd", "kworker", "rsync", "tar", "gzip", "xz", "zstd", "7z", "bzip2", "qemu-system", "qemu-kvm", "VBoxHeadless", "dockerd", "containerd", "k3s", "kube-apiserver", "etcd", "elasticsearch", "mysqld", "postgres", "cc", "ld", "clang", "pomelo-doctor", "perf", "stress", "stress-ng" };
static int cpu_ok(const char *comm) { for (size_t i = 0; i < LEN(cpu_benign); i++) if (!strncmp(comm, cpu_benign[i], strlen(cpu_benign[i]))) return 1; return 0; }

void intr_check_procs(ICtx *c)
{
	pt_build(c);
	sk_build();
	/* rpm：先批次問哪些路徑屬於套件 */
	char restart[600] = "";
	int nrestart = 0;
	int minerhits = 0;
	for (int i = 0; i < nPT; i++) {
		IProc *p = &PT[i];
		if (c->o->cancel && *c->o->cancel) return;
		if (p->kthread || p->pid == (int)getpid()) continue;
		char lc[80], lb[80];
		lowname(p->comm, lc, sizeof lc);
		lowname(intr_base(p->exe), lb, sizeof lb);
		/* 已知挖礦／殭屍網路名稱 */
		const IMinerName *mn = NULL;
		for (int k = 0; k < intr_nminers; k++) if (!strcmp(lc, intr_miners[k].name) || (p->has_exe && !strcmp(lb, intr_miners[k].name))) { mn = &intr_miners[k]; break; }
		const ISuspRule *sr = p->cmd[0] ? intr_susp_line(p->cmd) : NULL;
		if (sr && strncmp(sr->id, "miner.", 6) && strncmp(sr->id, "revshell.", 9)) sr = NULL;
		if (mn || (sr && !strncmp(sr->id, "miner.", 6))) {
			int scanner = mn && !strcmp(mn->kind, "scanner");
			IFind *f = intr_add(c->out, "intr.proc.miner", IC_PROC, scanner ? DR_SEV_MED : DR_SEV_HIGH, mn ? (scanner ? 40 : 70) : 75);
			if (mn) intr_set_title(f, _("行程「%s」的名稱符合已知的%s"), p->comm, kindname(mn->kind));
			else intr_set_title(f, _("行程「%s」的參數像是挖礦程式"), p->comm);
			snprintf(f->why, sizeof f->why, "%s", _("挖礦木馬會偷用你的處理器替別人賺錢，電腦變慢、風扇狂轉；它也代表有人已經能在你的電腦上執行程式。"));
			intr_add_evidence(f, "PID %d %s%s%s", p->pid, p->exe[0] ? p->exe : p->comm, p->in_ct ? _("（容器內）") : "", p->deleted ? _("（檔案已刪除）") : "");
			if (p->cmd[0]) intr_add_evidence(f, "%.200s", p->cmd);
			snprintf(f->advice, sizeof f->advice, "%s", _("先別刪除檔案；保存證據（建立證據包）後再結束行程。查看「網路連線」是否連到礦池，並檢查它是怎麼進來的（日誌檢視器看最近的登入與 sudo）。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("如果你自己在研究挖礦或做安全測試，這是正常的；名稱比對也可能誤判剛好同名的無害程式。"));
			snprintf(f->dup_of, sizeof f->dup_of, "%s", "sec.process");
			set_proc(f, p);
			char subj[200];
			snprintf(subj, sizeof subj, "%s", p->exe[0] ? p->exe : p->comm);
			intr_set_subject(f, subj, 0);
			minerhits++;
		}
		/* 執行檔已刪除 */
		if (p->deleted && !p->in_ct) {
			int memfd_ok = p->memfd && (strstr(p->exe, "runc") || strstr(p->exe, "crun"));
			if (memfd_ok) goto after_deleted;
			int risky = intr_is_tmpdir(p->exe) || p->memfd || (strstr(p->exe, "/.") && !intr_benign_home_hidden(p->exe)) || intr_starts(p->exe, "/home/") || intr_starts(p->exe, "/root/") || !strncmp(p->exe, "/var/lib/", 9) || !strncmp(p->exe, "/run/", 5);
			if (risky && !intr_benign_tmp_exe(p->exe)) {
				IFind *f = intr_add(c->out, "intr.proc.deleted", IC_PROC, p->memfd ? DR_SEV_HIGH : DR_SEV_HIGH, p->memfd ? 65 : 70);
				intr_set_title(f, p->memfd ? _("行程「%s」直接在記憶體裡執行（沒有檔案）") : _("行程「%s」的程式檔已被刪除，但還在執行"), p->comm);
				snprintf(f->why, sizeof f->why, "%s", _("惡意程式啟動後常把自己的檔案刪掉，只留在記憶體裡，讓你在磁碟上找不到它。"));
				intr_add_evidence(f, "PID %d %s（已刪除）", p->pid, p->exe);
				snprintf(f->advice, sizeof f->advice, "%s", _("先別重開機：記憶體裡的行程是重要證據。保存證據包；需要時可以從 /proc/PID/exe 把檔案救出來交給資安人員。"));
				snprintf(f->fp, sizeof f->fp, "%s", _("有些軟體（AppImage、安裝程式、編譯過程）會在執行後刪除自己的暫存檔；你剛安裝或更新了東西的話可能是這個原因。"));
				set_proc(f, p);
				snprintf(f->dup_of, sizeof f->dup_of, "%s", "sec.process");
				intr_set_subject(f, p->exe, 0);
			} else {
				/* 系統目錄的程式被更新：需要重新啟動，不是入侵 */
				char real[INTR_PATH], full[INTR_PATH];
				struct stat st;
				intr_R(full, sizeof full, p->exe);
				snprintf(real, sizeof real, "%s", full);
				if (!stat(real, &st)) {
					nrestart++;
					if (strlen(restart) < sizeof restart - 60) snprintf(restart + strlen(restart), sizeof restart - strlen(restart), "%s%s（%s）", restart[0] ? "、" : "", p->comm, intr_base(p->exe));
				} else if (intr_is_sysdir(p->exe)) {
					IFind *f = intr_add(c->out, "intr.proc.deleted.sys", IC_PROC, DR_SEV_MED, 45);
					intr_set_title(f, _("行程「%s」的程式檔不見了，而且沒有新版取代它"), p->comm);
					snprintf(f->why, sizeof f->why, "%s", _("套件更新會用新檔取代舊檔；但這個行程的檔案被刪掉後路徑上沒有檔案，可能是被移除的套件，也可能是被人刪掉。"));
					intr_add_evidence(f, "PID %d %s（已刪除）", p->pid, p->exe);
					snprintf(f->advice, sizeof f->advice, "%s", _("如果你最近移除了這個軟體，重新啟動就好；否則請保存證據。"));
					snprintf(f->fp, sizeof f->fp, "%s", _("移除套件但沒有重新啟動服務時會這樣。"));
					set_proc(f, p);
					intr_set_subject(f, p->exe, 0);
				}
			}
		}
after_deleted:
		/* 從暫存資料夾執行 */
		if (p->has_exe && !p->deleted && !p->in_ct && intr_is_tmpdir(p->exe) && !intr_benign_tmp_exe(p->exe)) {
			IFind *f = intr_add(c->out, "intr.proc.tmpexec", IC_PROC, DR_SEV_HIGH, intr_starts(p->exe, "/dev/shm/") ? 80 : 70);
			intr_set_title(f, _("行程「%s」是從暫存資料夾執行的"), p->comm);
			snprintf(f->why, sizeof f->why, "%s", _("暫存資料夾（/tmp、/dev/shm）不是正常軟體安裝的地方，但任何人都能寫入；惡意程式幾乎都先放在這裡再執行。"));
			intr_add_evidence(f, "PID %d %s", p->pid, p->exe);
			if (p->cmd[0]) intr_add_evidence(f, "%.200s", p->cmd);
			snprintf(f->advice, sizeof f->advice, "%s", _("確認這是你剛啟動的程式；不認得就先保存證據，再看它連到哪裡（網路連線）。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("編譯、測試、免安裝程式（AppImage）與開發工具常從暫存資料夾執行；是你自己啟動的就標為正常。"));
			snprintf(f->dup_of, sizeof f->dup_of, "%s", "sec.process");
			set_proc(f, p);
			intr_set_subject(f, p->exe, 1);
		} else if (p->has_exe && !p->deleted && !p->in_ct && (intr_starts(p->exe, "/home/") || intr_starts(p->exe, "/root/")) && strstr(p->exe, "/.") && !intr_benign_home_hidden(p->exe)) {
			IFind *f = intr_add(c->out, "intr.proc.hiddenhome", IC_PROC, DR_SEV_LOW, 35);
			intr_set_title(f, _("行程「%s」是從家目錄的隱藏資料夾執行的"), p->comm);
			snprintf(f->why, sizeof f->why, "%s", _("隱藏資料夾（名稱以點開頭）不容易被看見，惡意程式有時藏在這裡；但很多合法的軟體也會把程式放在隱藏資料夾。"));
			intr_add_evidence(f, "PID %d %s", p->pid, p->exe);
			snprintf(f->advice, sizeof f->advice, "%s", _("確認是你安裝的軟體；不認得就看看那個資料夾裡有什麼。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("很多工具（編輯器、遊戲平台、語言環境）會這樣；確認是你的就標為正常。"));
			set_proc(f, p);
			intr_set_subject(f, p->exe, 1);
		}
		/* 環境變數 LD_PRELOAD */
		if (p->ldpre[0]) {
			char lib[260];
			snprintf(lib, sizeof lib, "%s", p->ldpre);
			char *sp = NULL, *w = strtok_r(lib, " :", &sp);
			if (w && !intr_benign_preload(w) && strncmp(w, "/snap/", 6) && !strstr(w, "/snap/") && strncmp(w, "/nix/store/", 11)) {
				int tmp = intr_is_tmpdir(w) || strstr(w, "/.") || !strncmp(w, "/memfd:", 7);
				int owned = c->pkg ? intr_pkg_owned(c->pkg, w) : -1;
				if (tmp || owned == 0) {
					IFind *f = intr_add(c->out, "intr.proc.ldpreload", IC_PROC, tmp ? DR_SEV_CRIT : DR_SEV_HIGH, tmp ? 80 : 55);
					intr_set_title(f, _("行程「%s」被強制載入了函式庫：%s"), p->comm, w);
					snprintf(f->why, sizeof f->why, "%s", _("LD_PRELOAD 會讓行程先載入指定的函式庫，可以攔截登入、隱藏檔案；rootkit 與偷密碼的後門常用。"));
					intr_add_evidence(f, "PID %d %s LD_PRELOAD=%s", p->pid, p->comm, p->ldpre);
					snprintf(f->advice, sizeof f->advice, "%s", _("先保存證據；確認這個函式庫是你裝的。"));
					snprintf(f->fp, sizeof f->fp, "%s", _("除錯與效能工具（libfaketime、記憶體分析）會設；遊戲平台的覆蓋層也會。"));
					set_proc(f, p);
					intr_set_subject(f, w, 1);
				}
			}
		}
		/* 載入了暫存資料夾裡的函式庫 */
		if (p->maps_tmp) {
			IFind *f = intr_add(c->out, "intr.proc.maps", IC_PROC, DR_SEV_HIGH, 60);
			intr_set_title(f, _("行程「%s」載入了暫存資料夾裡的函式庫"), p->comm);
			snprintf(f->why, sizeof f->why, "%s", _("正常的軟體不會從暫存資料夾載入函式庫；這是把程式碼注入別的行程的常見跡象。"));
			intr_add_evidence(f, "PID %d %s", p->pid, p->comm);
			intr_add_evidence(f, "%s", p->maps_first);
			snprintf(f->advice, sizeof f->advice, "%s", _("確認是你剛安裝或在編譯的東西；不認得請保存證據。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("開發中的程式、Java／Electron 解開的原生函式庫，會從暫存資料夾載入。"));
			set_proc(f, p);
			intr_set_subject(f, p->maps_first, 0);
		}
		/* 名稱偽裝 */
		if (p->has_exe && !p->in_ct && !p->deleted) {
			char cmd0[260];
			snprintf(cmd0, sizeof cmd0, "%s", p->cmd);
			char *sp = strchr(cmd0, ' ');
			if (sp) *sp = 0;
			const char *argv0 = intr_base(cmd0);
			if ((intr_system_comm(p->comm) || (argv0[0] && intr_system_comm(argv0))) && !intr_is_sysdir(p->exe) && !intr_starts(p->exe, "/nix/") && !intr_starts(p->exe, "/run/current-system")) {
				IFind *f = intr_add(c->out, "intr.proc.masq", IC_PROC, DR_SEV_HIGH, 75);
				intr_set_title(f, _("行程「%s」假裝成系統程式，實際檔案在別的地方"), p->comm);
				snprintf(f->why, sizeof f->why, "%s", _("惡意程式會把自己改名成 sshd、systemd、bash 這類系統程式的名字，讓你在行程清單裡看見也不起疑。"));
				intr_add_evidence(f, "PID %d 名稱「%s」→ 實際檔案 %s", p->pid, p->comm, p->exe);
				snprintf(f->advice, sizeof f->advice, "%s", _("保存證據並看它的網路連線；不要直接刪除。"));
				snprintf(f->fp, sizeof f->fp, "%s", _("自己編譯的 sshd、nginx 或放在 /home 的程式可能同名；確認是你的就標為正常。"));
				snprintf(f->dup_of, sizeof f->dup_of, "%s", "sec.process");
				set_proc(f, p);
				intr_set_subject(f, p->exe, 1);
			} else if (p->cmd[0] == '[' && strchr(p->cmd, ']') && !intr_is_sysdir(p->exe)) {
				IFind *f = intr_add(c->out, "intr.proc.masq", IC_PROC, DR_SEV_HIGH, 75);
				intr_set_title(f, _("行程「%s」名稱偽裝成系統核心的執行緒"), p->comm);
				snprintf(f->why, sizeof f->why, "%s", _("真正的核心執行緒（名稱像 [kworker/0:1]）沒有程式檔；有程式檔卻取這種名字，是用來躲過檢查的偽裝。"));
				intr_add_evidence(f, "PID %d %s → %s", p->pid, p->cmd, p->exe);
				snprintf(f->advice, sizeof f->advice, "%s", _("保存證據並檢查它的網路連線。"));
				snprintf(f->dup_of, sizeof f->dup_of, "%s", "sec.process");
				set_proc(f, p);
				intr_set_subject(f, p->exe, 1);
			}
		}
		/* 反向 shell 與孤兒 shell */
		int shell = is_shell(p->comm), interp = is_interp(p->comm);
		/* 標準輸入輸出接的是「網際網路」socket（/proc/net/tcp 找得到）；unix socket 不算（systemd 服務的輸出都是接到 journald 的 unix socket） */
		int in_inet = p->stdio_ino[0] && sock_of(p->stdio_ino[0]) != NULL, out_inet = p->stdio_ino[1] && sock_of(p->stdio_ino[1]) != NULL, err_inet = p->stdio_ino[2] && sock_of(p->stdio_ino[2]) != NULL;
		int stdio2 = in_inet && (out_inet || err_inet);
		if ((shell || interp) && !p->in_ct) {
			const DrSock *ext = NULL;
			int has_ext = proc_has_external(p, &ext);
			int pat = p->cmd[0] && intr_susp_line(p->cmd) && !strncmp(intr_susp_line(p->cmd)->id, "revshell.", 9);
			if ((shell && stdio2) || (interp && in_inet && out_inet && err_inet) || pat) {
				IFind *f = intr_add(c->out, "intr.proc.revshell", IC_PROC, has_ext || pat ? DR_SEV_CRIT : DR_SEV_HIGH, pat ? 85 : 80);
				intr_set_title(f, _("行程「%s」的輸入輸出接在網路連線上（反向 shell 的特徵）"), p->comm);
				snprintf(f->why, sizeof f->why, "%s", _("正常的 shell 接的是終端機。接在網路連線上，代表某個遠端的人正在用這個 shell 操作你的電腦（反向 shell 或綁定 shell）。"));
				intr_add_evidence(f, "PID %d %s%s", p->pid, p->comm, in_inet ? _("（標準輸入是網路連線）") : "");
				if (ext) intr_add_evidence(f, "%s %s:%d → %s:%d", ext->proto, ext->laddr, ext->lport, ext->raddr, ext->rport);
				if (p->cmd[0]) intr_add_evidence(f, "%.200s", p->cmd);
				snprintf(f->advice, sizeof f->advice, "%s", _("立刻做：保存證據、斷開網路（「被攻擊時的處置」頁有按鈕）。先別結束行程，讓資安人員看它連到哪裡。"));
				snprintf(f->fp, sizeof f->fp, "%s", _("極少數情況：inetd／socat 刻意把 shell 接到埠（遠端維護），這種你自己會知道。"));
				snprintf(f->dup_of, sizeof f->dup_of, "%s", "sec.process");
				set_proc(f, p);
				snprintf(f->ip, sizeof f->ip, "%s", ext ? ext->raddr : "");
				intr_set_subject(f, f->evidence, 0);
			} else if (shell && p->ppid == 1 && has_ext) {
				IFind *f = intr_add(c->out, "intr.proc.orphanshell", IC_PROC, DR_SEV_HIGH, 70);
				intr_set_title(f, _("一個沒有父行程的 shell 正連到外部位址（%s）"), ext->raddr);
				snprintf(f->why, sizeof f->why, "%s", _("shell 通常是你開的終端機或 SSH 啟動的。父行程是 init（1 號）的 shell 又連著外部網路，像是留在背景的後門。"));
				intr_add_evidence(f, "PID %d %s → %s:%d", p->pid, p->comm, ext->raddr, ext->rport);
				snprintf(f->advice, sizeof f->advice, "%s", _("保存證據並檢查這個行程是誰啟動的。"));
				snprintf(f->fp, sizeof f->fp, "%s", _("用 nohup 或 screen 留在背景的 SSH 工作階段有時會這樣。"));
				set_proc(f, p);
				snprintf(f->ip, sizeof f->ip, "%s", ext->raddr);
				intr_set_subject(f, f->evidence, 0);
			}
		}
		/* CPU 長期吃滿 */
		if (!p->in_ct && p->age_s > 7200 && p->cpu_avg >= 0.85 && !cpu_ok(p->comm) && !mn) {
			IFind *f = intr_add(c->out, "intr.proc.cpu", IC_PROC, DR_SEV_LOW, 30);
			intr_set_title(f, _("行程「%s」長時間佔用大量處理器（平均 %.0f%%，已執行 %.0f 小時）"), p->comm, p->cpu_avg * 100, p->age_s / 3600);
			snprintf(f->why, sizeof f->why, "%s", _("挖礦木馬的特徵之一是一直吃滿處理器；不在已知名單裡的行程長時間滿載，值得看一眼。"));
			intr_add_evidence(f, "PID %d %s %s", p->pid, p->comm, p->exe);
			snprintf(f->advice, sizeof f->advice, "%s", _("也可以到「診斷」頁看它造成什麼影響。是你自己在跑的運算就標為正常。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("科學運算、模擬、影片轉檔、編譯都會讓處理器長時間滿載。"));
			set_proc(f, p);
			intr_set_subject(f, p->exe[0] ? p->exe : p->comm, 0);
		}
	}
	if (nrestart) {
		IFind *f = intr_add(c->out, "intr.proc.restart", IC_PROC, DR_SEV_INFO, 90);
		intr_set_title(f, _("%d 個行程需要重新啟動才會用到更新後的程式"), nrestart);
		snprintf(f->why, sizeof f->why, "%s", _("套件更新替換了程式檔，但舊的行程還在用舊版（檔案顯示為已刪除）。這是正常的更新現象，不是入侵。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", restart);
		snprintf(f->advice, sizeof f->advice, "%s", _("重新啟動這些服務（或直接重開機）就會用新版；也能補上這些更新裡的安全修補。"));
		intr_set_subject(f, "restart-needed", 0);
	}
	if (!c->o->light) { hidden_check(c); cgroup_check(c); }
	else { hidden_check(c); cgroup_check(c); }
	(void)minerhits;
}

/* ---------------------------------------------------------------- 網路連線 */

void intr_check_net(ICtx *c)
{
	pt_build(c);
	sk_build();
	/* 每個行程的外連摘要 */
	char sumlist[640] = "";
	int nsum = 0;
	for (int i = 0; i < nPT; i++) {
		IProc *p = &PT[i];
		if (c->o->cancel && *c->o->cancel) return;
		for (int k = 0; k < p->nsock; k++) {
			const DrSock *s = sock_of(p->socks[k]);
			if (!s) continue;
			char lc[80];
			lowname(p->comm, lc, sizeof lc);
			int minerproc = 0;
			for (int m = 0; m < intr_nminers; m++) if (!strcmp(lc, intr_miners[m].name)) minerproc = 1;
			int tmp = p->has_exe && !p->in_ct && ((intr_is_tmpdir(p->exe) && !intr_benign_tmp_exe(p->exe)) || p->deleted || p->memfd);
			int hidden_home = p->has_exe && !p->in_ct && (intr_starts(p->exe, "/home/") || intr_starts(p->exe, "/root/")) && strstr(p->exe, "/.") && !intr_benign_home_hidden(p->exe);
			if (!s->listen) {
				if (s->scope != 3 || !strcmp(s->raddr, "0.0.0.0") || !strcmp(s->raddr, "::")) continue;
				if (nsum < 40 && strlen(sumlist) < sizeof sumlist - 90) { snprintf(sumlist + strlen(sumlist), sizeof sumlist - strlen(sumlist), "%s%s → %s:%d", sumlist[0] ? "\n" : "", p->comm, s->raddr, s->rport); nsum++; }
				if (tmp || hidden_home) {
					IFind *f = intr_add(c->out, "intr.net.tmpconn", IC_NET, tmp ? DR_SEV_HIGH : DR_SEV_MED, tmp ? 75 : 45);
					intr_set_title(f, _("從暫存資料夾或隱藏路徑執行的行程「%s」正連到外部位址 %s:%d"), p->comm, s->raddr, s->rport);
					snprintf(f->why, sizeof f->why, "%s", _("不是正常軟體放程式的地方，卻在對外連線；惡意程式回報主人（C2）或下載後續程式時就是這樣。"));
					intr_add_evidence(f, "PID %d %s", p->pid, p->exe);
					intr_add_evidence(f, "%s %s:%d → %s:%d（%s）", s->proto, s->laddr, s->lport, s->raddr, s->rport, s->state);
					snprintf(f->advice, sizeof f->advice, "%s", _("保存證據；不要馬上結束行程，先記下對方位址（可以給資安人員或查詢 IP）。必要時用「暫時斷網」。"));
					snprintf(f->fp, sizeof f->fp, "%s", _("免安裝的應用程式、剛下載執行的更新程式，會從暫存資料夾連網。"));
					snprintf(f->dup_of, sizeof f->dup_of, "%s", "sec.process");
					set_proc(f, p);
					snprintf(f->ip, sizeof f->ip, "%s", s->raddr);
					intr_set_subject(f, f->evidence, 0);
				}
				if (intr_port_is_miner(s->rport)) {
					int strong = minerproc || tmp;
					IFind *f = intr_add(c->out, "intr.net.minerport", IC_NET, strong ? DR_SEV_CRIT : DR_SEV_MED, strong ? 80 : 35);
					intr_set_title(f, _("行程「%s」連到常見的挖礦礦池埠（%d）：%s"), p->comm, s->rport, s->raddr);
					snprintf(f->why, sizeof f->why, "%s", _("挖礦程式連礦池常用 3333、4444、5555、7777、14444 等埠。這是啟發式的判斷：這些埠也有別的用途。"));
					intr_add_evidence(f, "PID %d %s → %s:%d", p->pid, p->comm, s->raddr, s->rport);
					snprintf(f->advice, sizeof f->advice, "%s", _("看這個行程是不是你認得的程式；不是的話請保存證據。"));
					snprintf(f->fp, sizeof f->fp, "%s", _("5555 是 Android 偵錯橋（adb）常用埠，4444 與 7777 常被遊戲伺服器或除錯工具使用；單看埠號很容易誤判。"));
					set_proc(f, p);
					snprintf(f->ip, sizeof f->ip, "%s", s->raddr);
					intr_set_subject(f, f->evidence, 0);
				}
				if (intr_port_is_tor(s->rport) && strcmp(p->comm, "tor")) {
					IFind *f = intr_add(c->out, "intr.net.tor", IC_NET, DR_SEV_MED, 45);
					intr_set_title(f, _("行程「%s」連到常見的 Tor 埠（%d）"), p->comm, s->rport);
					snprintf(f->why, sizeof f->why, "%s", _("Tor 能隱藏連線的目的地；惡意程式有時用它躲避追蹤。但 Tor 瀏覽器等正常程式也用。"));
					intr_add_evidence(f, "PID %d %s → %s:%d", p->pid, p->comm, s->raddr, s->rport);
					snprintf(f->advice, sizeof f->advice, "%s", _("如果你沒有在用 Tor，請確認這個行程是什麼。"));
					snprintf(f->fp, sizeof f->fp, "%s", _("9001 也是 Hadoop 與一些服務的埠。"));
					set_proc(f, p);
					snprintf(f->ip, sizeof f->ip, "%s", s->raddr);
					intr_set_subject(f, f->evidence, 0);
				}
			} else if (s->scope >= 1 && s->lport > 1024 && p->has_exe && !p->in_ct && (strcmp(s->laddr, "127.0.0.1") && strcmp(s->laddr, "::1"))) {
				/* 不尋常的高埠監聽，行程又不是套件裝的 */
				int owned = intr_is_sysdir(p->exe) ? (c->pkg ? intr_pkg_owned(c->pkg, p->exe) : -1) : (intr_is_tmpdir(p->exe) || strstr(p->exe, "/.") ? 0 : 1);
				if (owned == 0 && !intr_benign_tmp_exe(p->exe) && !intr_benign_home_hidden(p->exe) && !(intr_is_sysdir(p->exe) && !intr_is_tmpdir(p->exe) && intr_starts(p->exe, "/usr/local/"))) {
					IFind *f = intr_add(c->out, "intr.net.listen", IC_NET, tmp || hidden_home ? DR_SEV_MED : DR_SEV_LOW, tmp ? 55 : 35);
					intr_set_title(f, _("不屬於套件的行程「%s」在高埠 %d 上等待連線"), p->comm, s->lport);
					snprintf(f->why, sizeof f->why, "%s", _("後門通常會開一個很高的埠等攻擊者回來連線；正常的服務大多是套件裝的，埠號也比較熟悉。"));
					intr_add_evidence(f, "PID %d %s %s %s:%d（%s）", p->pid, p->comm, s->proto, s->laddr, s->lport, s->scope == 2 ? _("對所有網路開放") : _("區網"));
					snprintf(f->advice, sizeof f->advice, "%s", _("確認這個服務是你啟動的；不是的話請保存證據。也可以用防火牆擋住不需要的埠。"));
					snprintf(f->fp, sizeof f->fp, "%s", _("自己開發的伺服器、遊戲伺服器、檔案分享軟體會這樣。"));
					set_proc(f, p);
					intr_set_subject(f, f->evidence, 0);
				}
			}
		}
	}
	if (nsum) {
		IFind *f = intr_add(c->out, "intr.net.summary", IC_NET, DR_SEV_INFO, 100);
		intr_set_title(f, _("目前有 %d 條對外連線（行程 → 目的位址）"), nsum);
		snprintf(f->why, sizeof f->why, "%s", _("這只是清單，給你看有哪些程式正在對外連線；看到不認得的程式與位址，可以回頭查。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", sumlist);
		snprintf(f->advice, sizeof f->advice, "%s", _("不認得的行程名稱，可以到日誌檢視器或「診斷」頁進一步查。"));
		intr_set_subject(f, "net-summary", 0);
	}
}

void intr_procs_cleanup(void) { pt_free(); free(SK.v); memset(&SK, 0, sizeof SK); sk_ready = 0; }
