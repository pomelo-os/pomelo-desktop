/* SPDX-License-Identifier: GPL-3.0-or-later */
/* collect.c — 取樣協調：NVML → nvidia-smi → sysfs，處理程序、歷史、背景執行緒。
 * 效能原則：視窗不可見（或暫停）就完全不取樣，也不留長駐的 nvidia-smi 子行程；取樣間隔 0.5～5 秒；
 * 處理程序（要掃 /proc）每 3 秒以上才更新一次，不隨每次取樣。 */
#include "gpu.h"
#include <errno.h>
#include <dirent.h>

struct Collector {
	pthread_mutex_t mu;
	pthread_cond_t cv;
	pthread_t th;
	int started, stop, visible, paused, interval;
	NvmlCtx *nvml;
	SmiCtx *smi;
	int smi_iv;
	time_t nvml_try, smi_try;
	GpCfg cfg;
	Snap cur, work;
	GHist hist;
	unsigned seq;
	long long last_procs_ms, last_fd_ms;
	time_t last_lo;
	char nvml_err[200];
	int probed, fast;
};

static long long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000; }

Collector *gp_collector_new(void)
{
	Collector *c = calloc(1, sizeof *c);
	pthread_mutex_init(&c->mu, NULL);
	pthread_cond_init(&c->cv, NULL);
	c->interval = 1000;
	gp_cfg_load(&c->cfg);
	return c;
}

void gp_collector_free(Collector *c)
{
	if (!c) return;
	gp_collect_stop(c);
	gp_nvml_close(c->nvml);
	gp_smi_close(c->smi);
	free(c);
}

static void set_source(Snap *s, const char *backend, const char *smi_ver)
{
	gp_cpy(s->backend, sizeof s->backend, backend);
	if (!strcmp(backend, "NVML")) gp_cpy(s->source, sizeof s->source, "NVML");
	else if (!strcmp(backend, "nvidia-smi")) snprintf(s->source, sizeof s->source, "nvidia-smi %s（%s）", smi_ver, s->smi_path);
	else gp_cpy(s->source, sizeof s->source, "sysfs");
}

/* 取一次完整資料。oneshot：CLI 用（不留長駐子行程）。with_procs：這一次要不要更新處理程序 */
static void do_sample(Collector *c, Snap *s, int oneshot, int with_procs)
{
	const GpCfg *cf = &c->cfg;
	Snap *old = &c->cur;
	memset(s, 0, sizeof *s);
	s->ts = time(NULL);
	const char *sp = gp_smi_find();
	int nopci = c->fast && !gp_has_nvidia_pci();
	if (nopci) sp = NULL;                                  /* 沒有 NVIDIA 顯示卡：不必花 1 秒多去問 NVML 與 nvidia-smi */
	if (sp) gp_cpy(s->smi_path, sizeof s->smi_path, sp);
	time_t now = time(NULL);
	int got = 0;
	/* 1) NVML */
	if (cf->backend != 2 && !nopci) {
		if (!c->nvml && (now - c->nvml_try >= 10 || !c->nvml_try)) { c->nvml_try = now; c->nvml = gp_nvml_open(c->nvml_err, sizeof c->nvml_err); }
		if (c->nvml) {
			got = gp_nvml_sample(c->nvml, s);
			if (got) set_source(s, "NVML", "");
		}
	}
	/* 2) nvidia-smi */
	if (!got && cf->backend != 1 && sp && !oneshot && !c->smi && !c->probed && !c->smi_try) {
		c->probed = 1;                       /* 第一輪先不問 nvidia-smi：沒有驅動時它自己就要 1 秒多，視窗不要等它 */
		s->probing = 1;
	} else if (!got && cf->backend != 1 && sp) {
		if (oneshot) {
			char err[200] = "";
			got = gp_smi_oneshot(s, err, sizeof err);
			if (!got) { s->smi_fail = 1; gp_cpy(s->err, sizeof s->err, err); }
		} else {
			if (c->smi && c->smi_iv != c->interval) { gp_smi_close(c->smi); c->smi = NULL; }
			if (!c->smi && (now - c->smi_try >= 10 || !c->smi_try)) {
				char err[200] = "";
				c->smi_try = now;
				c->smi = gp_smi_open(c->interval, err, sizeof err);
				c->smi_iv = c->interval;
				if (!c->smi) { gp_cpy(c->nvml_err, sizeof c->nvml_err, err); }
			}
			if (c->smi) got = gp_smi_sample(c->smi, s, 0);
			if (!got) { s->smi_fail = 1; gp_cpy(s->err, sizeof s->err, c->nvml_err); }
		}
		if (got) {
			char v[48] = "";
			gp_cpy(v, sizeof v, s->drvver);
			set_source(s, "nvidia-smi", v);
		}
	}
	if (!got && cf->backend == 1 && c->nvml_err[0]) { gp_cpy(s->err, sizeof s->err, c->nvml_err); }
	if (!got && !s->err[0] && c->nvml_err[0] && sp) gp_cpy(s->err, sizeof s->err, c->nvml_err);
	for (int i = 0; i < s->n; i++) s->g[i].idx = i;
	/* 3) PCI 列舉與 AMD／Intel／虛擬顯示卡 */
	gp_sysfs_scan(s, got);
	for (int i = 0; i < s->n; i++) if (s->g[i].vendor == GV_NVIDIA) s->have_nvidia_card = 1;
	/* 獨立顯卡在前、內建、虛擬在後（同類依 PCI 位址）；之後的處理程序與歷史都用排好的編號 */
	for (int i = 1; i < s->n; i++) {
		Gpu t = s->g[i];
		int j = i - 1;
		while (j >= 0 && s->g[j].kind > t.kind) { s->g[j + 1] = s->g[j]; j--; }
		s->g[j + 1] = t;
	}
	for (int i = 0; i < s->n; i++) s->g[i].idx = i;
	if (!s->backend[0]) set_source(s, "sysfs", "");
	if (s->smi_fail && s->have_nvidia_card) {
		/* 有 NVIDIA 卡、nvidia-smi 失敗：sysfs 那筆標成「無法通訊」 */
		for (int i = 0; i < s->n; i++) if (s->g[i].vendor == GV_NVIDIA && s->g[i].status == GS_NODRV && strcmp(s->g[i].note, "nouveau")) { s->g[i].status = GS_COMM; s->g[i].note[0] = 0; }
	}
	/* 4) 處理程序 */
	if (with_procs) {
		int dt = c->last_fd_ms ? (int)(now_ms() - c->last_fd_ms) : 0;
		c->last_fd_ms = now_ms();
		if (!strcmp(s->backend, "NVML") && c->nvml) gp_nvml_procs(c->nvml, s);
		else if (!strcmp(s->backend, "nvidia-smi")) gp_smi_procs(s);
		gp_procs_fdinfo(s, dt);
		for (int i = 0; i < s->np; i++) gp_proc_enrich(&s->p[i]);
		/* 依顯示記憶體由大到小 */
		for (int i = 1; i < s->np; i++) { GProc t = s->p[i]; int j = i - 1; while (j >= 0 && s->p[j].vram < t.vram) { s->p[j + 1] = s->p[j]; j--; } s->p[j + 1] = t; }
		c->last_procs_ms = now_ms();
	} else {
		memcpy(s->p, old->p, sizeof old->p[0] * (size_t)old->np);
		s->np = old->np; s->procs_limited = old->procs_limited;
	}
	if (!s->cudaver[0]) for (int i = 0; i < s->n; i++) if (s->g[i].cuda[0]) { gp_cpy(s->cudaver, sizeof s->cudaver, s->g[i].cuda); break; }
	if (!s->cudaver[0] && !strcmp(s->backend, "nvidia-smi") && with_procs == 0) gp_cpy(s->cudaver, sizeof s->cudaver, old->cudaver);
	if (!s->cudaver[0] && !strcmp(s->backend, "nvidia-smi") && oneshot) gp_smi_header(NULL, 0, s->cudaver, sizeof s->cudaver);
	for (int i = 0; i < s->n; i++) if (s->g[i].vendor == GV_NVIDIA) { gp_cpy(s->g[i].cuda, sizeof s->g[i].cuda, s->cudaver); if (!s->g[i].drvver[0]) gp_cpy(s->g[i].drvver, sizeof s->g[i].drvver, s->drvver); }
}

void gp_collect_fast(Collector *c, int fast) { c->fast = fast; }
int gp_has_nvidia_pci(void)
{
	char d[PATH_MAX];
	snprintf(d, sizeof d, "%s/bus/pci/devices", gp_root("sys"));
	DIR *D = opendir(d);
	int r = 0;
	struct dirent *e;
	while (D && (e = readdir(D))) {
		char p[PATH_MAX], b[32];
		snprintf(p, sizeof p, "%s/%s/vendor", d, e->d_name);
		if (!gp_readstr(p, b, sizeof b) || strcmp(b, "0x10de")) continue;
		snprintf(p, sizeof p, "%s/%s/class", d, e->d_name);
		if (gp_readstr(p, b, sizeof b) && !strncmp(b, "0x03", 4)) r = 1;
	}
	if (D) closedir(D);
	return r;
}

void gp_collect_once(Collector *c, Snap *out)
{
	c->cfg.interval_ms = c->cfg.interval_ms;
	do_sample(c, &c->work, 1, 1);
	c->work.seq = ++c->seq;
	*out = c->work;
	c->cur = c->work;
}

/* ---------------------------------------------------------------- 歷史 */
double gp_metric(const Gpu *g, int m)
{
	switch (m) {
	case M_UTIL: return g->util;
	case M_MUTIL: return g->mutil;
	case M_VRAM: return g->vtotal > 0 && g->vused >= 0 ? 100.0 * (double)g->vused / (double)g->vtotal : -1;
	case M_TEMP: return g->temp;
	case M_POWER: return g->power;
	case M_CLOCK: return g->gclk;
	case M_FAN: return g->fan >= 0 ? g->fan : -1;
	}
	return -1;
}
const char *gp_metric_name(int m)
{
	static const char *n[] = { N_("GPU 使用率"), N_("記憶體控制器"), N_("顯示記憶體"), N_("溫度"), N_("功耗"), N_("圖形時脈"), N_("風扇") };
	return gp_tr(n[m]);
}
const char *gp_pstate_name(int p) { static char b[8]; if (p < 0) return "—"; snprintf(b, sizeof b, "P%d", p); return b; }

void gp_hist_push(GHist *h, const Snap *s)
{
	if (!h->t0) h->t0 = time(NULL);
	for (int g = 0; g < s->n && g < GP_MAXGPU; g++) for (int m = 0; m < M_N; m++) {
		double v = gp_metric(&s->g[g], m);
		memmove(h->hi[g][m], h->hi[g][m] + 1, sizeof(double) * (GP_HI - 1));
		h->hi[g][m][GP_HI - 1] = v;
		h->acc[g][m] += v;
	}
	if (h->nhi < GP_HI) h->nhi++;
	h->nacc++;
}
/* 5 秒彙總一點（低解析度：10 分鐘） */
static void hist_lo(GHist *h, const Snap *s)
{
	if (!h->nacc) return;
	for (int g = 0; g < s->n && g < GP_MAXGPU; g++) for (int m = 0; m < M_N; m++) {
		memmove(h->lo[g][m], h->lo[g][m] + 1, sizeof(double) * (GP_LO - 1));
		h->lo[g][m][GP_LO - 1] = h->acc[g][m] / h->nacc;
		h->acc[g][m] = 0;
	}
	h->nacc = 0;
	if (h->nlo < GP_LO) h->nlo++;
}

int gp_hist_csv(const GHist *h, const Snap *s, const char *path)
{
	FILE *f = fopen(path, "w");
	if (!f) return -1;
	fprintf(f, "gpu,name,seconds_ago");
	for (int m = 0; m < M_N; m++) fprintf(f, ",%s", m == M_VRAM ? "vram_percent" : m == M_UTIL ? "gpu_util_percent" : m == M_MUTIL ? "mem_util_percent" : m == M_TEMP ? "temp_c" : m == M_POWER ? "power_w" : m == M_CLOCK ? "gfx_clock_mhz" : "fan_percent");
	fputc('\n', f);
	for (int g = 0; g < s->n; g++) for (int i = 0; i < h->nhi; i++) {
		fprintf(f, "%d,", g);
		gp_jesc(f, s->g[g].name);
		fprintf(f, ",%d", h->nhi - 1 - i);
		for (int m = 0; m < M_N; m++) { double v = h->hi[g][m][GP_HI - h->nhi + i]; if (v < 0) fprintf(f, ","); else fprintf(f, ",%.1f", v); }
		fputc('\n', f);
	}
	return fclose(f);
}

/* ---------------------------------------------------------------- 背景執行緒 */
static void *loop(void *arg)
{
	Collector *c = arg;
	pthread_mutex_lock(&c->mu);
	while (!c->stop) {
		if (!c->visible || c->paused) {
			if (c->smi) { gp_smi_close(c->smi); c->smi = NULL; }       /* 看不到就不留長駐子行程 */
			pthread_cond_wait(&c->cv, &c->mu);
			continue;
		}
		int iv = c->interval;
		pthread_mutex_unlock(&c->mu);
		long long t0 = now_ms();
		int with_procs = t0 - c->last_procs_ms >= (iv < 3000 ? 3000 : iv) || !c->cur.ts;
		do_sample(c, &c->work, 0, with_procs);
		pthread_mutex_lock(&c->mu);
		c->work.seq = ++c->seq;
		c->cur = c->work;
		gp_hist_push(&c->hist, &c->cur);
		time_t nw = time(NULL);
		if (nw - c->last_lo >= 5) { c->last_lo = nw; hist_lo(&c->hist, &c->cur); }
		/* 等到下一次取樣（被叫醒 = 設定改變、可見性改變或結束） */
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		long long ms = (long long)c->interval - (now_ms() - t0);
		if (ms < 50 || c->cur.probing) ms = 50;
		ts.tv_sec += ms / 1000; ts.tv_nsec += (ms % 1000) * 1000000L;
		if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
		if (!c->stop && c->visible && !c->paused) pthread_cond_timedwait(&c->cv, &c->mu, &ts);
	}
	pthread_mutex_unlock(&c->mu);
	return NULL;
}

void gp_collect_start(Collector *c, int interval_ms)
{
	c->interval = interval_ms < 500 ? 500 : interval_ms > 5000 ? 5000 : interval_ms;
	c->visible = 1;
	if (!c->started && pthread_create(&c->th, NULL, loop, c) == 0) c->started = 1;
}
void gp_collect_visible(Collector *c, int vis)
{
	pthread_mutex_lock(&c->mu);
	int ch = c->visible != vis;
	c->visible = vis;
	pthread_mutex_unlock(&c->mu);
	if (ch) pthread_cond_broadcast(&c->cv);
}
void gp_collect_pause(Collector *c, int p)
{
	pthread_mutex_lock(&c->mu);
	c->paused = p;
	pthread_mutex_unlock(&c->mu);
	pthread_cond_broadcast(&c->cv);
}
void gp_collect_reload(Collector *c)
{
	GpCfg n;
	gp_cfg_load(&n);
	pthread_mutex_lock(&c->mu);
	c->cfg = n;
	c->interval = n.interval_ms;
	if (c->smi) { /* 後端可能換了：下一輪重開 */ }
	pthread_mutex_unlock(&c->mu);
	pthread_cond_broadcast(&c->cv);
}
void gp_collect_interval(Collector *c, int ms)
{
	pthread_mutex_lock(&c->mu);
	c->interval = ms < 500 ? 500 : ms > 5000 ? 5000 : ms;
	pthread_mutex_unlock(&c->mu);
	pthread_cond_broadcast(&c->cv);
}
void gp_collect_stop(Collector *c)
{
	if (!c->started) return;
	pthread_mutex_lock(&c->mu);
	c->stop = 1;
	pthread_mutex_unlock(&c->mu);
	pthread_cond_broadcast(&c->cv);
	pthread_join(c->th, NULL);
	c->started = 0;
}
int gp_collect_get(Collector *c, Snap *s, GHist *h, unsigned *seq)
{
	pthread_mutex_lock(&c->mu);
	int fresh = c->seq != *seq;
	if (fresh) { *s = c->cur; if (h) *h = c->hist; *seq = c->seq; }
	pthread_mutex_unlock(&c->mu);
	return fresh;
}
