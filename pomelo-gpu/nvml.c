/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvml.c — NVIDIA：執行時 dlopen libnvidia-ml.so.1（NVML）。
 * 不連結、不隨附、不下載 NVIDIA 的任何東西；沒有函式庫或初始化失敗就回傳 NULL，由呼叫端退回 nvidia-smi 或說明頁。
 * 每個函式都獨立判斷回傳碼：某張卡不支援（GeForce 沒有 ECC、舊卡沒有風扇資料…）只是那一欄顯示「沒有」。
 * 全部只讀：沒有呼叫任何 Set 類函式。 */
#include "gpu.h"
#include <dlfcn.h>

typedef void *H;
typedef int (*f_void)(void);
typedef struct { unsigned gpu, memory; } Util;
typedef struct { unsigned long long total, free, used; } Mem;
typedef struct { char busIdLegacy[16]; unsigned domain, bus, device, pciDeviceId, pciSubSystemId; char busId[32]; } Pci;
typedef struct { unsigned pid; unsigned long long used; unsigned gi, ci; } PInfo;

#define FN(ret, name, args) ret (*name) args
struct NvmlCtx {
	void *lib;
	int ndev, ready;
	H dev[GP_MAXGPU];
	/* 靜態資料（第一次取樣時填） */
	Gpu st[GP_MAXGPU];
	int st_done[GP_MAXGPU];
	FN(int, init, (void));
	FN(int, shutdown, (void));
	FN(int, drv, (char *, unsigned));
	FN(int, cuda, (int *));
	FN(int, count, (unsigned *));
	FN(int, byindex, (unsigned, H *));
	FN(int, name, (H, char *, unsigned));
	FN(int, uuid, (H, char *, unsigned));
	FN(int, pci, (H, Pci *));
	FN(int, mem, (H, Mem *));
	FN(int, util, (H, Util *));
	FN(int, temp, (H, int, unsigned *));
	FN(int, fan, (H, unsigned *));
	FN(int, power, (H, unsigned *));
	FN(int, plimit, (H, unsigned *));
	FN(int, clk, (H, int, unsigned *));
	FN(int, clkmax, (H, int, unsigned *));
	FN(int, pstate, (H, int *));
	FN(int, gen, (H, unsigned *));
	FN(int, width, (H, unsigned *));
	FN(int, genmax, (H, unsigned *));
	FN(int, widthmax, (H, unsigned *));
	FN(int, cproc, (H, unsigned *, PInfo *));
	FN(int, gproc, (H, unsigned *, PInfo *));
	FN(int, enc, (H, unsigned *, unsigned *));
	FN(int, dec, (H, unsigned *, unsigned *));
	FN(int, ccap, (H, int *, int *));
	FN(int, mig, (H, unsigned *, unsigned *));
	FN(int, migmax, (H, unsigned *));
	FN(int, migdev, (H, unsigned, H *));
	FN(int, ecc, (H, int *, int *));
	FN(int, eccerr, (H, int, int, unsigned long long *));
	FN(int, thr, (H, unsigned long long *));
	FN(int, vbios, (H, char *, unsigned));
	FN(int, pcie_tp, (H, int, unsigned *));
	FN(int, pname, (unsigned, char *, unsigned));
};

static int g_last_init_err;
int gp_nvml_unavailable_code(void) { return g_last_init_err; }

static const char *nvml_errtext(int c)
{
	switch (c) {
	case 9: return _("NVML_ERROR_DRIVER_NOT_LOADED：NVIDIA 驅動沒有載入");
	case 12: return "NVML_ERROR_LIBRARY_NOT_FOUND";
	case 15: return "NVML_ERROR_GPU_IS_LOST";
	case 18: return _("NVML_ERROR_LIB_RM_VERSION_MISMATCH：驅動與函式庫版本不一致（通常是升級後還沒重新開機）");
	case 4: return "NVML_ERROR_NO_PERMISSION";
	case 999: return "NVML_ERROR_UNKNOWN";
	default: return _("NVML 初始化失敗");
	}
}

#define SYM(field, ...) do { const char *nm[] = { __VA_ARGS__, NULL }; for (int i_ = 0; nm[i_] && !c->field; i_++) *(void **)&c->field = dlsym(c->lib, nm[i_]); } while (0)

NvmlCtx *gp_nvml_open(char *err, size_t en)
{
	const char *ov = getenv("POMELO_GPU_NVML");
	void *lib = dlopen(ov && *ov ? ov : "libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
	if (!lib) { snprintf(err, en, "%s", _("找不到 libnvidia-ml.so.1")); g_last_init_err = 12; return NULL; }
	NvmlCtx *c = calloc(1, sizeof *c);
	c->lib = lib;
	SYM(init, "nvmlInit_v2", "nvmlInit");
	SYM(shutdown, "nvmlShutdown");
	if (!c->init) { snprintf(err, en, "%s", _("函式庫缺少 nvmlInit")); dlclose(lib); free(c); return NULL; }
	int r = c->init();
	if (r) { g_last_init_err = r; snprintf(err, en, "%s", nvml_errtext(r)); dlclose(lib); free(c); return NULL; }
	SYM(drv, "nvmlSystemGetDriverVersion");
	SYM(cuda, "nvmlSystemGetCudaDriverVersion_v2", "nvmlSystemGetCudaDriverVersion");
	SYM(count, "nvmlDeviceGetCount_v2", "nvmlDeviceGetCount");
	SYM(byindex, "nvmlDeviceGetHandleByIndex_v2", "nvmlDeviceGetHandleByIndex");
	SYM(name, "nvmlDeviceGetName");
	SYM(uuid, "nvmlDeviceGetUUID");
	SYM(pci, "nvmlDeviceGetPciInfo_v3", "nvmlDeviceGetPciInfo_v2", "nvmlDeviceGetPciInfo");
	SYM(mem, "nvmlDeviceGetMemoryInfo");
	SYM(util, "nvmlDeviceGetUtilizationRates");
	SYM(temp, "nvmlDeviceGetTemperature");
	SYM(fan, "nvmlDeviceGetFanSpeed");
	SYM(power, "nvmlDeviceGetPowerUsage");
	SYM(plimit, "nvmlDeviceGetEnforcedPowerLimit");
	SYM(clk, "nvmlDeviceGetClockInfo");
	SYM(clkmax, "nvmlDeviceGetMaxClockInfo");
	SYM(pstate, "nvmlDeviceGetPerformanceState");
	SYM(gen, "nvmlDeviceGetCurrPcieLinkGeneration");
	SYM(width, "nvmlDeviceGetCurrPcieLinkWidth");
	SYM(genmax, "nvmlDeviceGetMaxPcieLinkGeneration");
	SYM(widthmax, "nvmlDeviceGetMaxPcieLinkWidth");
	SYM(cproc, "nvmlDeviceGetComputeRunningProcesses_v3", "nvmlDeviceGetComputeRunningProcesses_v2", "nvmlDeviceGetComputeRunningProcesses");
	SYM(gproc, "nvmlDeviceGetGraphicsRunningProcesses_v3", "nvmlDeviceGetGraphicsRunningProcesses_v2", "nvmlDeviceGetGraphicsRunningProcesses");
	SYM(enc, "nvmlDeviceGetEncoderUtilization");
	SYM(dec, "nvmlDeviceGetDecoderUtilization");
	SYM(ccap, "nvmlDeviceGetCudaComputeCapability");
	SYM(mig, "nvmlDeviceGetMigMode");
	SYM(migmax, "nvmlDeviceGetMaxMigDeviceCount");
	SYM(migdev, "nvmlDeviceGetMigDeviceHandleByIndex");
	SYM(ecc, "nvmlDeviceGetEccMode");
	SYM(eccerr, "nvmlDeviceGetTotalEccErrors");
	SYM(thr, "nvmlDeviceGetCurrentClocksEventReasons", "nvmlDeviceGetCurrentClocksThrottleReasons");
	SYM(vbios, "nvmlDeviceGetVbiosVersion");
	SYM(pcie_tp, "nvmlDeviceGetPcieThroughput");
	SYM(pname, "nvmlSystemGetProcessName");
	unsigned n = 0;
	r = c->count ? c->count(&n) : 999;
	if (r || n > GP_MAXGPU) { if (r) { g_last_init_err = r; snprintf(err, en, "%s", nvml_errtext(r)); } else snprintf(err, en, "%s", _("顯卡數量超過上限")); if (c->shutdown) c->shutdown(); dlclose(lib); free(c); return NULL; }
	c->ndev = (int)n;
	for (unsigned i = 0; i < n; i++) if (c->byindex(i, &c->dev[i])) c->dev[i] = NULL;
	return c;
}

void gp_nvml_close(NvmlCtx *c)
{
	if (!c) return;
	if (c->shutdown) c->shutdown();
	dlclose(c->lib);
	free(c);
}

#define OK(x) ((x) == 0)
static void static_info(NvmlCtx *c, int i, Gpu *g)
{
	H d = c->dev[i];
	Pci pci;
	if (c->name) c->name(d, g->name, sizeof g->name);
	if (c->uuid) c->uuid(d, g->uuid, sizeof g->uuid);
	if (c->pci && OK(c->pci(d, &pci))) {
		const char *b = pci.busId;
		size_t l = strlen(b);
		if (l == 16) b += 4;                  /* 00000000:01:00.0 → 0000:01:00.0 */
		snprintf(g->pci, sizeof g->pci, "%s", b);
		for (char *q = g->pci; *q; q++) if (*q >= 'A' && *q <= 'F') *q += 32;
		g->vid = pci.pciDeviceId & 0xFFFF;
		g->did = pci.pciDeviceId >> 16;
	}
	if (c->vbios) c->vbios(d, g->vbios, sizeof g->vbios);
	int ma, mi;
	if (c->ccap && OK(c->ccap(d, &ma, &mi))) snprintf(g->ccap, sizeof g->ccap, "%d.%d", ma, mi);
	unsigned v;
	g->gclk_max = g->mclk_max = -1;
	if (c->clkmax && OK(c->clkmax(d, 0, &v))) g->gclk_max = v;
	if (c->clkmax && OK(c->clkmax(d, 2, &v))) g->mclk_max = v;
	g->gen_max = g->width_max = -1;
	if (c->genmax && OK(c->genmax(d, &v))) g->gen_max = (int)v;
	if (c->widthmax && OK(c->widthmax(d, &v))) g->width_max = (int)v;
	g->mig = -1;
	unsigned cur, pend;
	if (c->mig && OK(c->mig(d, &cur, &pend))) g->mig = (int)cur;
}

int gp_nvml_sample(NvmlCtx *c, Snap *s)
{
	char b[96];
	int added = 0, cv = 0;
	if (c->drv && OK(c->drv(b, sizeof b))) gp_cpy(s->drvver, sizeof s->drvver, b);
	if (c->cuda && OK(c->cuda(&cv)) && cv > 0) snprintf(s->cudaver, sizeof s->cudaver, "%d.%d", cv / 1000, (cv % 1000) / 10);
	for (int i = 0; i < c->ndev && s->n < GP_MAXGPU; i++) {
		H d = c->dev[i];
		Gpu *g = &s->g[s->n];
		memset(g, 0, sizeof *g);
		g->vendor = GV_NVIDIA; g->kind = GK_DISCRETE; g->nvml_idx = i; g->vid = 0x10de;
		g->util = g->mutil = g->temp = g->fan = g->fan_rpm = g->power = g->plimit = g->gclk = g->mclk = g->gclk_max = g->mclk_max = g->smclk = g->tx = g->rx = -1;
		g->vused = g->vtotal = g->vfree = g->gtt_used = g->gtt_total = -1;
		g->pstate = g->gen = g->width = g->gen_max = g->width_max = g->enc = g->dec = g->ecc = g->ecc_err = g->mig = g->nmig = -1;
		g->throttle = ~0ULL;
		gp_cpy(g->driver, sizeof g->driver, "nvidia");
		gp_cpy(g->drvver, sizeof g->drvver, s->drvver);
		gp_cpy(g->cuda, sizeof g->cuda, s->cudaver);
		if (!d) { g->status = GS_LOST; gp_cpy(g->name, sizeof g->name, "NVIDIA GPU"); s->n++; added++; continue; }
		if (!c->st_done[i]) { static_info(c, i, &c->st[i]); c->st_done[i] = 1; }
		const Gpu *st = &c->st[i];
		gp_cpy(g->name, sizeof g->name, st->name); gp_cpy(g->uuid, sizeof g->uuid, st->uuid); gp_cpy(g->pci, sizeof g->pci, st->pci);
		gp_cpy(g->vbios, sizeof g->vbios, st->vbios); gp_cpy(g->ccap, sizeof g->ccap, st->ccap);
		g->did = st->did; g->gclk_max = st->gclk_max; g->mclk_max = st->mclk_max; g->gen_max = st->gen_max; g->width_max = st->width_max;
		Mem m;
		int r = c->mem ? c->mem(d, &m) : 999;
		if (r == 15) g->status = GS_LOST;
		if (OK(r)) { g->vtotal = (long long)m.total; g->vused = (long long)m.used; g->vfree = (long long)m.free; }
		Util u;
		if (c->util && OK(c->util(d, &u))) { g->util = u.gpu; g->mutil = u.memory; }
		unsigned v, v2;
		if (c->temp && OK(c->temp(d, 0, &v))) g->temp = v;
		if (c->fan && OK(c->fan(d, &v))) g->fan = v;
		if (c->power && OK(c->power(d, &v))) g->power = v / 1000.0;
		if (c->plimit && OK(c->plimit(d, &v))) g->plimit = v / 1000.0;
		if (c->clk && OK(c->clk(d, 0, &v))) g->gclk = v;
		if (c->clk && OK(c->clk(d, 1, &v))) g->smclk = v;
		if (c->clk && OK(c->clk(d, 2, &v))) g->mclk = v;
		int ps;
		if (c->pstate && OK(c->pstate(d, &ps)) && ps >= 0 && ps <= 15) g->pstate = ps;
		if (c->gen && OK(c->gen(d, &v))) g->gen = (int)v;
		if (c->width && OK(c->width(d, &v))) g->width = (int)v;
		if (c->enc && OK(c->enc(d, &v, &v2))) g->enc = (int)v;
		if (c->dec && OK(c->dec(d, &v, &v2))) g->dec = (int)v;
		int em, ep;
		if (c->ecc && OK(c->ecc(d, &em, &ep))) {
			g->ecc = em;
			if (em && c->eccerr) { unsigned long long cnt = 0; if (OK(c->eccerr(d, 1, 1, &cnt))) g->ecc_err = (int)(cnt > 2000000000ULL ? 2000000000ULL : cnt); }
		}
		unsigned long long th;
		if (c->thr && OK(c->thr(d, &th))) g->throttle = th;
		if (c->pcie_tp && OK(c->pcie_tp(d, 0, &v))) g->tx = v;       /* KB/s */
		if (c->pcie_tp && OK(c->pcie_tp(d, 1, &v))) g->rx = v;
		/* MIG */
		g->mig = st->mig;
		if (g->mig == 1 && c->migmax && c->migdev) {
			unsigned mx = 0;
			if (OK(c->migmax(d, &mx))) {
				g->nmig = 0;
				for (unsigned k = 0; k < mx && k < 64 && g->nmig < 8; k++) {
					H md;
					if (!OK(c->migdev(d, k, &md))) continue;
					char nm[72] = "MIG";
					Mem mm = { 0, 0, 0 };
					if (c->name) c->name(md, nm, sizeof nm);
					if (c->mem) c->mem(md, &mm);
					gp_cpy(g->mig_name[g->nmig], sizeof g->mig_name[0], nm);
					g->mig_total[g->nmig] = (long long)mm.total; g->mig_used[g->nmig] = (long long)mm.used;
					g->nmig++;
				}
			}
		}
		s->n++;
		added++;
	}
	return added;
}

/* 處理程序：compute 與 graphics 兩個清單合併。回傳加入的筆數 */
int gp_nvml_procs(NvmlCtx *c, Snap *s)
{
	int added = 0;
	for (int gi = 0; gi < s->n; gi++) {
		Gpu *g = &s->g[gi];
		if (g->nvml_idx < 0 || !c->dev[g->nvml_idx]) continue;
		for (int kind = 1; kind <= 2; kind++) {
			PInfo pi[128];
			unsigned n = 128;
			int r = (kind == 1 ? c->cproc : c->gproc) ? (kind == 1 ? c->cproc : c->gproc)(c->dev[g->nvml_idx], &n, pi) : 999;
			if (r == 4) { s->procs_limited = 1; continue; }
			if (r) continue;
			for (unsigned k = 0; k < n; k++) {
				GProc *p = NULL;
				for (int j = 0; j < s->np; j++) if (s->p[j].gpu == g->idx && s->p[j].pid == (int)pi[k].pid) { p = &s->p[j]; break; }
				if (!p) {
					if (s->np >= GP_MAXPROC) break;
					p = &s->p[s->np++];
					memset(p, 0, sizeof *p);
					p->gpu = g->idx; p->pid = (int)pi[k].pid; p->engine_pct = -1;
					p->vram = pi[k].used == ~0ULL ? -1 : (long long)pi[k].used;
					added++;
				}
				p->type |= kind;
				if (p->vram < 0 && pi[k].used != ~0ULL) p->vram = (long long)pi[k].used;
			}
		}
	}
	/* 名稱：/proc 讀不到（容器內的 PID 或沒有權限）時問 NVML */
	for (int j = 0; j < s->np; j++) {
		GProc *p = &s->p[j];
		if (!p->name[0] && c->pname) { char nm[256]; if (OK(c->pname((unsigned)p->pid, nm, sizeof nm))) { const char *bn = strrchr(nm, '/'); gp_cpy(p->name, sizeof p->name, bn ? bn + 1 : nm); } }
	}
	return added;
}
