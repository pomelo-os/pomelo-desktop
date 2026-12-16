/* SPDX-License-Identifier: GPL-3.0-or-later */
/* smi.c — NVIDIA：nvidia-smi 路徑（與 NVML 並列的一等公民；使用者自己裝好驅動，nvidia-smi 隨驅動而來，我們只讀取與顯示）。
 *
 * 查詢：`nvidia-smi --query-gpu=<欄位> --format=csv,noheader,nounits -lms N` 的單一長駐子行程（視窗可見才跑，隱藏就結束它）。
 * 欄位逐一降級：先讀 `--help-query-gpu` 列出的欄位，只查這個驅動版本有的；萬一仍被回報「not a valid field」，
 * 就把那一欄拿掉重試。任何一欄缺少都只是那一欄沒資料，不會讓整個查詢失敗。
 * 值可能是 [N/A]、[Not Supported]、[Insufficient Permissions]、[Unknown Error]：一律當成「沒有」。
 * 處理程序：`nvidia-smi -q -x`（XML，含 compute 與 graphics 類型與 GPU 的 PCI 位址），失敗才退回 --query-compute-apps。 */
#include "gpu.h"
#include <ctype.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>

/* 欄位表（查詢順序）。clocks_event_reasons 是新名稱、clocks_throttle_reasons 是舊名稱，擇一 */
static const char *const ALL_FIELDS[] = {
	"index", "name", "uuid", "pci.bus_id", "driver_version", "memory.total", "memory.used", "memory.free", "utilization.gpu", "utilization.memory",
	"temperature.gpu", "fan.speed", "power.draw", "power.limit", "clocks.gr", "clocks.sm", "clocks.mem", "clocks.max.gr", "clocks.max.mem", "pstate",
	"pcie.link.gen.current", "pcie.link.width.current", "pcie.link.gen.max", "pcie.link.width.max", "compute_cap", "vbios_version", "ecc.mode.current",
	"ecc.errors.uncorrected.volatile.total", "ecc.errors.corrected.volatile.total", "clocks_event_reasons.active", "clocks_throttle_reasons.active",
	"mig.mode.current", "encoder.stats.sessionCount", NULL,
};
#define MAXF 40

struct SmiCtx {
	pid_t pid;
	int fd, interval;
	char fields[1400];                 /* 目前使用的欄位（逗號分隔） */
	char buf[8192];
	size_t bl;
	Gpu rows[GP_MAXGPU];
	int have[GP_MAXGPU], n;
	char errline[240];                 /* 第一行不是資料的輸出（nvidia-smi 的錯誤訊息） */
};

static int na(const char *v) { return !*v || v[0] == '[' || !strcasecmp(v, "N/A") || !strcasecmp(v, "Not Supported") || !strcasecmp(v, "Unknown Error") || !strcasecmp(v, "Insufficient Permissions"); }
static double num(const char *v) { if (na(v)) return -1; char *e; double d = strtod(v, &e); return e == v ? -1 : d; }

/* ---------------------------------------------------------------- 路徑 */
const char *gp_smi_find(void)
{
	static char path[PATH_MAX];
	const char *ov = getenv("POMELO_GPU_SMI");
	if (ov && *ov) return access(ov, X_OK) == 0 ? ov : NULL;
	const char *pe = getenv("PATH");
	while (pe && *pe) {
		size_t l = strcspn(pe, ":");
		snprintf(path, sizeof path, "%.*s/nvidia-smi", (int)l, l ? pe : ".");
		if (l && access(path, X_OK) == 0) return path;
		pe += l + (pe[l] ? 1 : 0);
	}
	static const char *const dirs[] = { "/usr/bin", "/usr/local/bin", "/usr/local/nvidia/bin", "/opt/nvidia/bin", "/usr/lib/wsl/lib", "/usr/sbin", "/bin" };
	for (size_t i = 0; i < LEN_(dirs); i++) {
		snprintf(path, sizeof path, "%s/nvidia-smi", dirs[i]);
		if (access(path, X_OK) == 0) return path;
	}
	return NULL;
}

/* ---------------------------------------------------------------- 解析 */
int gp_smi_parse_line(Gpu *g, const char *fields, const char *line)
{
	char tmp[1400], fl[1400], *f[MAXF], *nm[MAXF];
	int nf = 0, nn = 0;
	gp_cpy(tmp, sizeof tmp, line);
	tmp[strcspn(tmp, "\r\n")] = 0;
	gp_cpy(fl, sizeof fl, fields);
	for (char *p = fl; nn < MAXF;) { nm[nn++] = p; char *c = strchr(p, ','); if (!c) break; *c = 0; p = c + 1; }
	for (char *p = tmp; nf < MAXF;) { f[nf++] = p; char *c = strstr(p, ", "); if (!c) break; *c = 0; p = c + 2; }
	if (nf != nn || !isdigit((unsigned char)f[0][0])) return -1;       /* 欄位數不符：整行不採用，免得錯位 */
	int idx = atoi(f[0]);
	memset(g, 0, sizeof *g);
	g->vendor = GV_NVIDIA; g->kind = GK_DISCRETE; g->nvml_idx = idx; g->vid = 0x10de;
	g->util = g->mutil = g->temp = g->fan = g->fan_rpm = g->power = g->plimit = g->gclk = g->mclk = g->gclk_max = g->mclk_max = g->smclk = g->tx = g->rx = -1;
	g->vused = g->vtotal = g->vfree = g->gtt_used = g->gtt_total = -1;
	g->pstate = g->gen = g->width = g->gen_max = g->width_max = g->enc = g->dec = g->ecc = g->ecc_err = g->mig = g->nmig = -1;
	g->throttle = ~0ULL;
	gp_cpy(g->driver, sizeof g->driver, "nvidia");
	for (int i = 0; i < nf; i++) {
		const char *k = nm[i], *v = f[i];
		double d = num(v);
		if (!strcmp(k, "name")) gp_cpy(g->name, sizeof g->name, v);
		else if (!strcmp(k, "uuid")) gp_cpy(g->uuid, sizeof g->uuid, na(v) ? "" : v);
		else if (!strcmp(k, "pci.bus_id")) {
			const char *b = v;
			if (strlen(b) == 16) b += 4;
			gp_cpy(g->pci, sizeof g->pci, b);
			for (char *q = g->pci; *q; q++) if (*q >= 'A' && *q <= 'F') *q += 32;
		}
		else if (!strcmp(k, "driver_version")) gp_cpy(g->drvver, sizeof g->drvver, na(v) ? "" : v);
		else if (!strcmp(k, "memory.total")) { if (d >= 0) g->vtotal = (long long)(d * 1048576.0); }
		else if (!strcmp(k, "memory.used")) { if (d >= 0) g->vused = (long long)(d * 1048576.0); }
		else if (!strcmp(k, "memory.free")) { if (d >= 0) g->vfree = (long long)(d * 1048576.0); }
		else if (!strcmp(k, "utilization.gpu")) g->util = d;
		else if (!strcmp(k, "utilization.memory")) g->mutil = d;
		else if (!strcmp(k, "temperature.gpu")) g->temp = d;
		else if (!strcmp(k, "fan.speed")) g->fan = d;
		else if (!strcmp(k, "power.draw")) g->power = d;
		else if (!strcmp(k, "power.limit")) g->plimit = d;
		else if (!strcmp(k, "clocks.gr")) g->gclk = d;
		else if (!strcmp(k, "clocks.sm")) g->smclk = d;
		else if (!strcmp(k, "clocks.mem")) g->mclk = d;
		else if (!strcmp(k, "clocks.max.gr")) g->gclk_max = d;
		else if (!strcmp(k, "clocks.max.mem")) g->mclk_max = d;
		else if (!strcmp(k, "pstate")) { if (v[0] == 'P' && isdigit((unsigned char)v[1])) g->pstate = atoi(v + 1); }
		else if (!strcmp(k, "pcie.link.gen.current")) g->gen = (int)d;
		else if (!strcmp(k, "pcie.link.width.current")) g->width = (int)d;
		else if (!strcmp(k, "pcie.link.gen.max")) g->gen_max = (int)d;
		else if (!strcmp(k, "pcie.link.width.max")) g->width_max = (int)d;
		else if (!strcmp(k, "compute_cap")) gp_cpy(g->ccap, sizeof g->ccap, na(v) ? "" : v);
		else if (!strcmp(k, "vbios_version")) gp_cpy(g->vbios, sizeof g->vbios, na(v) ? "" : v);
		else if (!strcmp(k, "ecc.mode.current")) { if (!strcasecmp(v, "Enabled")) g->ecc = 1; else if (!strcasecmp(v, "Disabled")) g->ecc = 0; }
		else if (!strcmp(k, "ecc.errors.uncorrected.volatile.total")) { if (d >= 0) g->ecc_err = (int)d; }
		else if (!strcmp(k, "ecc.errors.corrected.volatile.total")) { /* 可修正的錯誤不列警示，只在詳情看得到時再說 */ }
		else if (!strncmp(k, "clocks_event_reasons.active", 27) || !strncmp(k, "clocks_throttle_reasons.active", 30)) { if (!na(v)) g->throttle = strtoull(v, NULL, 16); }
		else if (!strcmp(k, "mig.mode.current")) { if (!strcasecmp(v, "Enabled")) g->mig = 1; else if (!strcasecmp(v, "Disabled")) g->mig = 0; }
		else if (!strcmp(k, "encoder.stats.sessionCount")) { /* 連線數不是使用率，略過 */ }
	}
	if (g->ecc == 0) g->ecc_err = -1;
	return idx;
}

/* 輸出內容看起來是 nvidia-smi 的錯誤訊息嗎？回傳第一行文字（沒有就 NULL） */
const char *gp_smi_err_text(const char *out)
{
	static char t[200];
	if (!out) return NULL;
	if (!strstr(out, "failed") && !strstr(out, "couldn't") && !strstr(out, "Failed") && !strstr(out, "No devices") && !strstr(out, "not a valid") &&
	    !strstr(out, "Unable to") && !strstr(out, "Insufficient") && !strstr(out, "Permission") && !strstr(out, "error")) return NULL;
	gp_cpy(t, sizeof t, out);
	t[strcspn(t, "\n")] = 0;
	return t;
}

/* ---------------------------------------------------------------- 欄位協商 */
static int in_list(const char *list, const char *name)
{
	size_t l = strlen(name);
	for (const char *p = list; (p = strstr(p, name)); p += l) if ((p == list || p[-1] == ',') && (p[l] == ',' || !p[l])) return 1;
	return 0;
}
static void remove_field(char *list, const char *name)
{
	char out[1400] = "";
	size_t o = 0;
	char tmp[1400];
	gp_cpy(tmp, sizeof tmp, list);
	for (char *p = tmp; p;) {
		char *c = strchr(p, ',');
		if (c) *c = 0;
		if (strcmp(p, name)) o += (size_t)snprintf(out + o, sizeof out - o, "%s%s", o ? "," : "", p);
		p = c ? c + 1 : NULL;
	}
	gp_cpy(list, 1400, out);
}
/* 預設查全部欄位（驅動正常時一次就成功；不先呼叫 --help-query-gpu，沒有驅動時 nvidia-smi 本身就要 1 秒多）。
 * 欄位被回報「not a valid field」時才處理：第一次先讀 --help-query-gpu 一次濾掉所有不支援的，仍不行就一欄一欄拿掉。 */
static void default_fields(char *fields, size_t fn)
{
	size_t fo = 0;
	fields[0] = 0;
	for (int i = 0; ALL_FIELDS[i]; i++) {
		if (!strcmp(ALL_FIELDS[i], "clocks_event_reasons.active")) continue;       /* 新名稱：舊名稱不被接受時才換 */
		fo += (size_t)snprintf(fields + fo, fn - fo, "%s%s", fo ? "," : "", ALL_FIELDS[i]);
	}
}
static void filter_by_help(const char *smi, char *fields)
{
	const char *av[] = { smi, "--help-query-gpu", NULL };
	int st;
	char *h = gp_run(av, 4000, &st);
	char hl[4096] = "";
	size_t o = 0;
	if (h && st == 0) {
		for (char *l = strtok(h, "\n"); l; l = strtok(NULL, "\n")) {
			if (*l != '"') continue;
			for (char *q = l; (q = strchr(q, '"')); ) {          /* 一行可能有別名："a" or "b" */
				char *e = strchr(q + 1, '"');
				if (!e) break;
				*e = 0;
				if (o + strlen(q + 1) + 2 < sizeof hl) o += (size_t)snprintf(hl + o, sizeof hl - o, "%s,", q + 1);
				q = e + 1;
			}
		}
	}
	free(h);
	if (!o) return;                                              /* 讀不到說明：維持原樣，靠逐欄拿掉 */
	char out[1400] = "";
	size_t fo = 0;
	char tmp[1400];
	gp_cpy(tmp, sizeof tmp, fields);
	int have_event = strstr(hl, "clocks_event_reasons.active,") != NULL;
	for (char *sv, *f = strtok_r(tmp, ",", &sv); f; f = strtok_r(NULL, ",", &sv)) {
		char probe[80];
		snprintf(probe, sizeof probe, "%s,", f);
		if (strcmp(f, "index") && !strstr(hl, probe)) {
			if (!strcmp(f, "clocks_throttle_reasons.active") && have_event) f = (char *)"clocks_event_reasons.active";
			else continue;
		}
		fo += (size_t)snprintf(out + fo, sizeof out - fo, "%s%s", fo ? "," : "", f);
	}
	gp_cpy(fields, 1400, out);
}
/* 處理「Field "x" is not a valid field」：回傳 1 = 欄位清單改過了，值得重試 */
static int fix_bad_field(const char *smi, char *fields, const char *text, int *helped)
{
	const char *q = strstr(text, "Field \"");
	if (!q || !strstr(q, "not a valid")) return 0;
	char bad[80];
	q += 7;
	size_t l = strcspn(q, "\"");
	snprintf(bad, sizeof bad, "%.*s", (int)(l < 79 ? l : 79), q);
	if (!strcmp(bad, "index") || !in_list(fields, bad)) return 0;
	if (!*helped) { *helped = 1; filter_by_help(smi, fields); if (!in_list(fields, bad)) return 1; }
	if (!strcmp(bad, "clocks_throttle_reasons.active") && !in_list(fields, "clocks_event_reasons.active")) {
		char t[1400];
		snprintf(t, sizeof t, "%s,clocks_event_reasons.active", fields);
		gp_cpy(fields, 1400, t);
	}
	remove_field(fields, bad);
	return 1;
}

/* ---------------------------------------------------------------- 長駐子行程 */
static void spawn(SmiCtx *c, const char *smi)
{
	int fd[2];
	if (pipe2(fd, O_CLOEXEC)) return;
	char q[1500], iv[24];
	snprintf(q, sizeof q, "--query-gpu=%s", c->fields);
	snprintf(iv, sizeof iv, "%d", c->interval);
	pid_t pid = fork();
	if (pid == 0) {
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		setsid();
		int nul = open("/dev/null", O_RDONLY);
		if (nul >= 0) dup2(nul, 0);
		dup2(fd[1], 1);
		dup2(fd[1], 2);
		setenv("LC_ALL", "C", 1);
		execl(smi, "nvidia-smi", q, "--format=csv,noheader,nounits", "-lms", iv, (char *)NULL);
		_exit(127);
	}
	close(fd[1]);
	c->pid = pid > 0 ? pid : 0;
	c->fd = pid > 0 ? fd[0] : (close(fd[0]), -1);
	if (c->fd >= 0) fcntl(c->fd, F_SETFL, O_NONBLOCK);
}

static void drain(SmiCtx *c, int wait_ms)
{
	struct pollfd pf = { c->fd, POLLIN, 0 };
	if (poll(&pf, 1, wait_ms) <= 0) return;
	for (;;) {
		ssize_t k = read(c->fd, c->buf + c->bl, sizeof c->buf - 1 - c->bl);
		if (k <= 0) break;
		c->bl += (size_t)k;
		if (c->bl >= sizeof c->buf - 1) break;
	}
	c->buf[c->bl] = 0;
	char *s = c->buf, *nl;
	while ((nl = strchr(s, '\n'))) {
		*nl = 0;
		Gpu g;
		int i = gp_smi_parse_line(&g, c->fields, s);
		if (i >= 0 && i < GP_MAXGPU) { c->rows[i] = g; if (!c->have[i]) { c->have[i] = 1; if (i + 1 > c->n) c->n = i + 1; } }
		else if (!c->errline[0] && *s) gp_cpy(c->errline, sizeof c->errline, s);
		s = nl + 1;
	}
	c->bl = strlen(s);
	memmove(c->buf, s, c->bl + 1);
}

SmiCtx *gp_smi_open(int interval_ms, char *err, size_t en)
{
	const char *smi = gp_smi_find();
	if (!smi) { snprintf(err, en, "%s", _("沒有 nvidia-smi")); return NULL; }
	SmiCtx *c = calloc(1, sizeof *c);
	c->fd = -1; c->interval = interval_ms;
	default_fields(c->fields, sizeof c->fields);
	int helped = 0;
	for (int attempt = 0; attempt < 14; attempt++) {
		spawn(c, smi);
		if (c->fd < 0) break;
		long waited = 0;
		while (waited < 3000 && !c->n) {
			drain(c, 100);
			waited += 100;
			int st;
			if (!c->n && c->pid && waitpid(c->pid, &st, WNOHANG) == c->pid) { c->pid = 0; drain(c, 0); break; }
		}
		if (c->n) { drain(c, 120); return c; }
		/* 失敗：欄位不被支援就拿掉那一欄再試；其他錯誤把訊息帶回去說明 */
		const char *t = c->errline[0] ? c->errline : gp_smi_err_text(c->buf);
		if (!t && c->bl) t = c->buf;
		gp_cpy(err, en, t ? t : _("nvidia-smi 沒有回傳顯卡資料"));
		err[strcspn(err, "\n")] = 0;
		char txt[300];
		gp_cpy(txt, sizeof txt, c->errline[0] ? c->errline : c->buf);
		if (c->pid) { kill(-c->pid, SIGKILL); waitpid(c->pid, NULL, 0); c->pid = 0; }
		if (c->fd >= 0) close(c->fd);
		c->fd = -1; c->bl = 0; c->buf[0] = 0; c->errline[0] = 0;
		if (!fix_bad_field(smi, c->fields, txt, &helped)) break;
	}
	free(c);
	return NULL;
}

void gp_smi_close(SmiCtx *c)
{
	if (!c) return;
	if (c->pid) { kill(-c->pid, SIGKILL); waitpid(c->pid, NULL, 0); }
	if (c->fd >= 0) close(c->fd);
	free(c);
}
int gp_smi_fd(SmiCtx *c) { return c->fd; }

int gp_smi_sample(SmiCtx *c, Snap *s, int wait_ms)
{
	if (c->fd >= 0) drain(c, wait_ms);
	int added = 0;
	for (int i = 0; i < c->n && s->n < GP_MAXGPU; i++) {
		if (!c->have[i]) continue;
		s->g[s->n] = c->rows[i];
		if (c->rows[i].drvver[0] && !s->drvver[0]) gp_cpy(s->drvver, sizeof s->drvver, c->rows[i].drvver);
		s->n++; added++;
	}
	return added;
}

/* 一次性查詢（CLI）：同樣先協商欄位 */
int gp_smi_oneshot(Snap *s, char *err, size_t en)
{
	const char *smi = gp_smi_find();
	if (!smi) { snprintf(err, en, "%s", _("沒有 nvidia-smi")); return 0; }
	char fields[1400], q[1500], *o = NULL;
	default_fields(fields, sizeof fields);
	int added = 0, st = 0, helped = 0;
	for (int attempt = 0; attempt < 14; attempt++) {
		snprintf(q, sizeof q, "--query-gpu=%s", fields);
		const char *av[] = { smi, q, "--format=csv,noheader,nounits", NULL };
		free(o);
		o = gp_run(av, 5000, &st);
		if (!o) break;
		if (fix_bad_field(smi, fields, o, &helped)) continue;
		break;
	}
	if (o) {
		for (char *l = strtok(o, "\n"); l; l = strtok(NULL, "\n")) {
			Gpu g;
			if (gp_smi_parse_line(&g, fields, l) >= 0 && s->n < GP_MAXGPU) {
				s->g[s->n++] = g; added++;
				if (g.drvver[0] && !s->drvver[0]) gp_cpy(s->drvver, sizeof s->drvver, g.drvver);
			}
		}
	}
	if (!added) {
		const char *t = o ? gp_smi_err_text(o) : NULL;
		gp_cpy(err, en, t ? t : st == -2 ? _("nvidia-smi 逾時（沒有回應）") : st == -1 ? _("nvidia-smi 被中止") : _("nvidia-smi 沒有回傳顯卡資料"));
	}
	free(o);
	return added;
}

/* 純文字表頭：「| NVIDIA-SMI 535.54.03   Driver Version: 535.54.03   CUDA Version: 12.2 |」 */
void gp_smi_header(char *ver, size_t vn, char *cuda, size_t cn)
{
	const char *smi = gp_smi_find();
	if (ver) ver[0] = 0;
	if (cuda) cuda[0] = 0;
	if (!smi) return;
	const char *av[] = { smi, NULL };
	int st;
	char *o = gp_run(av, 4000, &st);
	if (!o) return;
	char *p = strstr(o, "Driver Version:");
	if (p && ver) { p += 15; while (*p == ' ') p++; snprintf(ver, vn, "%.*s", (int)strcspn(p, " |\n"), p); }
	p = strstr(o, "CUDA Version:");
	if (p && cuda) { p += 13; while (*p == ' ') p++; snprintf(cuda, cn, "%.*s", (int)strcspn(p, " |\n"), p); }
	free(o);
}

/* ---------------------------------------------------------------- 處理程序 */
static void xml_text(const char *blk, const char *tag, char *out, size_t n)
{
	char o[40], c[40];
	out[0] = 0;
	snprintf(o, sizeof o, "<%s>", tag);
	snprintf(c, sizeof c, "</%s>", tag);
	const char *a = strstr(blk, o);
	if (!a) return;
	a += strlen(o);
	const char *b = strstr(a, c);
	if (!b) return;
	size_t l = (size_t)(b - a);
	if (l >= n) l = n - 1;
	memcpy(out, a, l);
	out[l] = 0;
}

int gp_smi_procs_xml(Snap *s)
{
	const char *smi = gp_smi_find();
	if (!smi) return -1;
	const char *av[] = { smi, "-q", "-x", NULL };
	int st;
	char *x = gp_run(av, 8000, &st);
	if (!x || st != 0 || !strstr(x, "<nvidia_smi_log")) { free(x); return -1; }
	char v[64];
	xml_text(x, "cuda_version", v, sizeof v);
	if (v[0] && !na(v)) gp_cpy(s->cudaver, sizeof s->cudaver, v);
	int added = 0;
	char *g = x;
	while ((g = strstr(g, "<gpu id=\""))) {
		g += 9;
		char id[48];
		snprintf(id, sizeof id, "%.*s", (int)strcspn(g, "\""), g);
		const char *b = strlen(id) == 16 ? id + 4 : id;
		char pci[24];
		gp_cpy(pci, sizeof pci, b);
		for (char *q = pci; *q; q++) if (*q >= 'A' && *q <= 'F') *q += 32;
		int gi = -1;
		for (int i = 0; i < s->n; i++) if (!strcmp(s->g[i].pci, pci)) gi = s->g[i].idx;
		char *end = strstr(g, "</gpu>");
		char *pp = strstr(g, "<processes>");
		if (gi < 0 || !pp || (end && pp > end)) continue;
		char *pe = strstr(pp, "</processes>");
		char *pi = pp;
		while ((pi = strstr(pi, "<process_info>")) && (!pe || pi < pe)) {
			char *ie = strstr(pi, "</process_info>");
			if (!ie) break;
			char blk[1500];
			size_t l = (size_t)(ie - pi);
			if (l >= sizeof blk) l = sizeof blk - 1;
			memcpy(blk, pi, l);
			blk[l] = 0;
			pi = ie;
			char pid[24], ty[16], nm[256], mem[48];
			xml_text(blk, "pid", pid, sizeof pid); xml_text(blk, "type", ty, sizeof ty);
			xml_text(blk, "process_name", nm, sizeof nm); xml_text(blk, "used_memory", mem, sizeof mem);
			if (!isdigit((unsigned char)pid[0]) || s->np >= GP_MAXPROC) continue;
			GProc *p = &s->p[s->np++];
			memset(p, 0, sizeof *p);
			p->gpu = gi; p->pid = atoi(pid); p->engine_pct = -1;
			p->type = (strchr(ty, 'C') ? 1 : 0) | (strchr(ty, 'G') ? 2 : 0);
			if (!p->type) p->type = 1;
			double m = atof(mem);
			p->vram = na(mem) || !isdigit((unsigned char)mem[0]) ? -1 : (long long)(m * (strstr(mem, "GiB") ? 1073741824.0 : 1048576.0));
			const char *bn = strrchr(nm, '/');
			gp_cpy(p->name, sizeof p->name, bn ? bn + 1 : nm);
			added++;
		}
	}
	free(x);
	return added;
}

int gp_smi_procs(Snap *s)
{
	const char *smi = gp_smi_find();
	if (!smi) return 0;
	int r = gp_smi_procs_xml(s);
	if (r >= 0) return r;
	const char *av[] = { smi, "--query-compute-apps=gpu_uuid,pid,process_name,used_memory", "--format=csv,noheader,nounits", NULL };
	int st, added = 0;
	char *o = gp_run(av, 4000, &st);
	if (!o) return 0;
	for (char *l = strtok(o, "\n"); l; l = strtok(NULL, "\n")) {
		char *f[4];
		int nf = 0;
		char *p = l;
		while (nf < 4) { f[nf++] = p; char *c = strstr(p, ", "); if (!c) break; *c = 0; p = c + 2; }
		if (nf < 4) continue;
		if (strstr(f[3], "Insufficient")) { s->procs_limited = 1; continue; }
		int gi = -1;
		for (int i = 0; i < s->n; i++) if (!strcmp(s->g[i].uuid, f[0])) gi = s->g[i].idx;
		if (gi < 0 || s->np >= GP_MAXPROC || !isdigit((unsigned char)f[1][0])) continue;
		GProc *pr = &s->p[s->np++];
		memset(pr, 0, sizeof *pr);
		pr->gpu = gi; pr->pid = atoi(f[1]); pr->type = 1; pr->engine_pct = -1;
		double m = num(f[3]);
		pr->vram = m < 0 ? -1 : (long long)(m * 1048576.0);
		const char *bn = strrchr(f[2], '/');
		gp_cpy(pr->name, sizeof pr->name, bn ? bn + 1 : f[2]);
		added++;
	}
	free(o);
	return added;
}
