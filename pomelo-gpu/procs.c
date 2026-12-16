/* SPDX-License-Identifier: GPL-3.0-or-later */
/* procs.c — 使用顯卡的處理程序：名稱、使用者、指令行（敏感參數遮蔽）、所屬容器與 systemd 服務；
 * AMD／Intel 由 /proc/<pid>/fdinfo 的 drm-* 欄位彙總。/proc 根目錄可用 POMELO_GPU_PROC 換掉（測試用）。 */
#include "gpu.h"
#include <dirent.h>
#include <pwd.h>
#include <signal.h>
#include <errno.h>
#include <sys/stat.h>

static pthread_mutex_t cn_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { char id[16], name[64]; } cn[128];
static int ncn;

void gp_container_names(void)
{
	static const char *const tools[] = { "docker", "podman" };
	struct { char id[16], name[64]; } tmp[128];
	int n = 0;
	for (size_t t = 0; t < 2 && n < 128; t++) {
		if (!gp_have(tools[t])) continue;
		const char *av[] = { tools[t], "ps", "--no-trunc", "--format", "{{.ID}} {{.Names}}", NULL };
		int st;
		char *o = gp_run(av, 2500, &st);
		if (!o || st != 0) { free(o); continue; }      /* 沒有權限（不在 docker 群組）時就沒有名稱，顯示 ID */
		for (char *l = strtok(o, "\n"); l && n < 128; l = strtok(NULL, "\n")) {
			char *sp = strchr(l, ' ');
			if (!sp) continue;
			*sp = 0;
			snprintf(tmp[n].id, sizeof tmp[n].id, "%.12s", l);
			gp_cpy(tmp[n].name, sizeof tmp[n].name, sp + 1);
			n++;
		}
		free(o);
	}
	pthread_mutex_lock(&cn_mu);
	memcpy(cn, tmp, sizeof tmp[0] * (size_t)n);
	ncn = n;
	pthread_mutex_unlock(&cn_mu);
}

const char *gp_container_name(const char *id)
{
	static __thread char r[64];
	r[0] = 0;
	pthread_mutex_lock(&cn_mu);
	for (int i = 0; i < ncn; i++) if (!strncmp(cn[i].id, id, 12)) { gp_cpy(r, sizeof r, cn[i].name); break; }
	pthread_mutex_unlock(&cn_mu);
	return r[0] ? r : NULL;
}

void gp_proc_enrich(GProc *p)
{
	char path[PATH_MAX], rel[64];
	snprintf(rel, sizeof rel, "%d/comm", p->pid);
	gp_path(path, sizeof path, "proc", rel);
	char b[256];
	int have = gp_readstr(path, b, sizeof b);
	if (have && b[0]) gp_cpy(p->name, sizeof p->name, b);
	else if (!p->name[0]) gp_cpy(p->name, sizeof p->name, "?");
	snprintf(rel, sizeof rel, "%d/cmdline", p->pid);
	gp_path(path, sizeof path, "proc", rel);
	size_t len = 0;
	char *cl = gp_slurp(path, 16384, &len);
	if (cl && len) {
		const char *av[64];
		int n = 0;
		for (size_t i = 0; i < len && n < 64;) { av[n++] = cl + i; i += strlen(cl + i) + 1; }
		gp_mask_cmd(av, n, p->cmd, sizeof p->cmd);
		if (!have && n) { const char *bn = strrchr(av[0], '/'); gp_cpy(p->name, sizeof p->name, bn ? bn + 1 : av[0]); }
	}
	free(cl);
	snprintf(rel, sizeof rel, "%d/status", p->pid);
	gp_path(path, sizeof path, "proc", rel);
	char *st = gp_slurp(path, 8192, NULL);
	p->mine = 0;
	gp_cpy(p->user, sizeof p->user, "?");
	if (st) {
		char *u = strstr(st, "\nUid:");
		if (u) {
			unsigned uid = (unsigned)strtoul(u + 5, NULL, 10);
			p->mine = uid == (unsigned)getuid();
			struct passwd *pw = getpwuid(uid);
			if (pw) gp_cpy(p->user, sizeof p->user, pw->pw_name); else snprintf(p->user, sizeof p->user, "%u", uid);
		}
		free(st);
	}
	snprintf(rel, sizeof rel, "%d/cgroup", p->pid);
	gp_path(path, sizeof path, "proc", rel);
	char *cg = gp_slurp(path, 8192, NULL);
	p->container[0] = p->ckind[0] = p->cid[0] = p->service[0] = 0;
	if (cg) {
		if (gp_container_parse(cg, p->ckind, sizeof p->ckind, p->cid, sizeof p->cid, p->service, sizeof p->service)) {
			const char *nm = gp_container_name(p->cid);
			snprintf(p->container, sizeof p->container, "%s", nm ? nm : p->cid);
			p->service[0] = 0;      /* 容器內的程序，服務欄沒有意義 */
		}
		free(cg);
	}
}

int gp_kill(int pid, int sig, char *err, size_t en)
{
	if (pid <= 1) { snprintf(err, en, "%s", _("不能結束這個處理程序")); return -1; }
	if (kill(pid, sig) == 0) return 0;
	snprintf(err, en, "%s", errno == EPERM ? _("沒有權限（別人的處理程序需要管理員權限）") : errno == ESRCH ? _("處理程序已經不在了") : strerror(errno));
	return -1;
}

/* ---------------------------------------------------------------- fdinfo（AMD／Intel） */
typedef struct { int pid; char pdev[24]; unsigned long long client, ns; } Prev;
static Prev prev[512];
static int nprev;

static long long kib(const char *v)
{
	char *e;
	double d = strtod(v, &e);
	while (*e == ' ') e++;
	return (long long)(d * (!strncmp(e, "KiB", 3) ? 1024.0 : !strncmp(e, "MiB", 3) ? 1048576.0 : !strncmp(e, "GiB", 3) ? 1073741824.0 : 1.0));
}

int gp_procs_fdinfo(Snap *s, int dt_ms)
{
	int want = 0;
	for (int i = 0; i < s->n; i++) if ((s->g[i].vendor == GV_AMD || s->g[i].vendor == GV_INTEL) && s->g[i].status == GS_OK) want = 1;
	if (!want) return 0;
	char proc[PATH_MAX];
	gp_path(proc, sizeof proc, "proc", "");
	DIR *D = opendir(proc);
	if (!D) return 0;
	Prev np[512];
	int nn = 0, added = 0;
	double sum_pct[GP_MAXGPU] = { 0 };
	int any[GP_MAXGPU] = { 0 };
	struct dirent *e;
	while ((e = readdir(D))) {
		int pid = atoi(e->d_name);
		if (pid <= 0) continue;
		char fdd[PATH_MAX];
		snprintf(fdd, sizeof fdd, "%s/%d/fd", proc, pid);
		DIR *F = opendir(fdd);
		if (!F) continue;
		struct dirent *fe;
		unsigned long long seen[8];
		int nseen = 0;
		while ((fe = readdir(F))) {
			if (fe->d_name[0] == '.') continue;
			char lp[PATH_MAX], tg[PATH_MAX];
			snprintf(lp, sizeof lp, "%s/%s", fdd, fe->d_name);
			ssize_t k = readlink(lp, tg, sizeof tg - 1);
			if (k <= 0) continue;
			tg[k] = 0;
			if (!strstr(tg, "/dev/dri/")) continue;
			char ip[PATH_MAX];
			snprintf(ip, sizeof ip, "%s/%d/fdinfo/%s", proc, pid, fe->d_name);
			char *t = gp_slurp(ip, 8192, NULL);
			if (!t) continue;
			char pdev[24] = "";
			unsigned long long client = 0, ns = 0;
			long long vram = -1;
			int has_drv = 0;
			for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) {
				char *c = strchr(l, ':');
				if (!c) continue;
				*c = 0;
				char *v = c + 1;
				while (*v == ' ' || *v == '\t') v++;
				if (!strcmp(l, "drm-driver")) has_drv = 1;
				else if (!strcmp(l, "drm-pdev")) gp_cpy(pdev, sizeof pdev, v);
				else if (!strcmp(l, "drm-client-id")) client = strtoull(v, NULL, 10);
				else if (!strncmp(l, "drm-engine-", 11) && strncmp(l, "drm-engine-capacity", 19)) ns += strtoull(v, NULL, 10);
				else if (!strcmp(l, "drm-memory-vram") || !strcmp(l, "drm-total-local0") || !strcmp(l, "drm-total-memory") || !strcmp(l, "drm-total-system0")) { long long m = kib(v); if (m > 0) vram = (vram < 0 ? 0 : vram) + (!strcmp(l, "drm-total-system0") ? 0 : m); }
			}
			free(t);
			if (!has_drv) continue;
			int dup = 0;
			for (int j = 0; j < nseen; j++) if (seen[j] == client) dup = 1;      /* 同一個 client 開了好幾個 fd */
			if (dup) continue;
			if (nseen < 8) seen[nseen++] = client;
			int gi = -1;
			for (int j = 0; j < s->n; j++) if (pdev[0] ? !strcmp(s->g[j].pci, pdev) : (s->g[j].vendor == GV_AMD || s->g[j].vendor == GV_INTEL)) { gi = j; break; }
			if (gi < 0 || s->np >= GP_MAXPROC) continue;
			GProc *p = NULL;
			for (int j = 0; j < s->np; j++) if (s->p[j].pid == pid && s->p[j].gpu == s->g[gi].idx) p = &s->p[j];
			if (!p) { p = &s->p[s->np++]; memset(p, 0, sizeof *p); p->gpu = s->g[gi].idx; p->pid = pid; p->type = 2; p->vram = -1; p->engine_pct = -1; added++; }
			if (vram >= 0) p->vram = (p->vram < 0 ? 0 : p->vram) + vram;
			if (nn < 512) { np[nn] = (Prev){ pid, "", client, ns }; gp_cpy(np[nn].pdev, sizeof np[nn].pdev, s->g[gi].pci); nn++; }
			for (int j = 0; j < nprev; j++) if (prev[j].pid == pid && prev[j].client == client && ns >= prev[j].ns && dt_ms > 0) {
				double pct = 100.0 * (double)(ns - prev[j].ns) / ((double)dt_ms * 1e6);
				if (pct > 100) pct = 100;
				p->engine_pct = (int)((p->engine_pct < 0 ? 0 : p->engine_pct) + pct + 0.5);
				sum_pct[gi] += pct; any[gi] = 1;
			}
			any[gi] |= 0;
		}
		closedir(F);
	}
	closedir(D);
	memcpy(prev, np, sizeof np[0] * (size_t)nn);
	nprev = nn;
	for (int i = 0; i < s->n; i++) if (any[i] && s->g[i].vendor == GV_INTEL) s->g[i].util = sum_pct[i] > 100 ? 100 : sum_pct[i];
	return added;
}
