/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fake-nvml.c — 測試用的假 libnvidia-ml.so.1：只實作 pomelo-gpu 會呼叫的 NVML 函式，資料由環境變數 POMELO_FAKE 選情境。
 * 情境：one four eight hot throttle ecc mig noperm unsupported nodriver lost fanstop full
 * 數值會隨時間起伏（讓折線圖看起來像真的）。不連結任何 NVIDIA 程式碼，僅依 NVML 公開標頭的函式簽名與資料結構編寫。 */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>

typedef void *H;
typedef struct { unsigned gpu, memory; } Util;
typedef struct { unsigned long long total, free, used; } Mem;
typedef struct { char busIdLegacy[16]; unsigned domain, bus, device, pciDeviceId, pciSubSystemId; char busId[32]; } Pci;
typedef struct { unsigned pid; unsigned long long used; unsigned gi, ci; } PInfo;

typedef struct {
	const char *name; double gib; double used, util, temp; int fan, power, plimit, gclk, gmax, mclk, mmax, pstate, gen, width, wmax;
	int ecc, ecc_err, mig, nmig; unsigned long long thr; int noperm_proc, unsup_fan, unsup_ecc, lost;
} Dev;
static Dev dev[8];
static int ndev, init_err;
static double T0;
static double now(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void set(int i, const char *nm, double gib)
{
	dev[i] = (Dev){ nm, gib, 0.42, 55, 61, 45, 180, 450, 2100, 2850, 10501, 10501, 2, 4, 16, 16, -1, -1, -1, 0, 0, 0, 0, 0, 0 };
}

int nvmlInit_v2(void)
{
	const char *sc = getenv("POMELO_FAKE");
	if (!sc || !*sc) sc = "one";
	T0 = now();
	ndev = 1; memset(dev, 0, sizeof dev);
	set(0, "NVIDIA GeForce RTX 4090", 24);
	if (!strcmp(sc, "nodriver")) { init_err = 9; return 9; }
	if (!strcmp(sc, "four") || !strcmp(sc, "full")) {
		ndev = 4;
		set(0, "NVIDIA GeForce RTX 4090", 24); set(1, "NVIDIA RTX A6000", 48); set(2, "NVIDIA GeForce RTX 3060", 12); set(3, "Tesla T4", 15);
		dev[1].used = 0.91; dev[1].temp = 83; dev[2].used = 0.2; dev[2].util = 12; dev[3].used = 0.97; dev[3].temp = 72; dev[3].ecc = 1; dev[3].ecc_err = 0;
		dev[3].unsup_fan = 1; dev[3].plimit = 70; dev[3].power = 45;
	}
	if (!strcmp(sc, "eight")) {
		ndev = 8;
		for (int i = 0; i < 8; i++) { set(i, "NVIDIA H100 80GB HBM3", 80); dev[i].used = 0.2 + 0.1 * i; dev[i].util = 20 + 10 * i; dev[i].plimit = 700; dev[i].power = 300 + 40 * i; dev[i].ecc = 1; dev[i].ecc_err = 0; dev[i].gen = 5; dev[i].unsup_fan = 1; }
	}
	if (!strcmp(sc, "hot")) { dev[0].temp = 92; dev[0].used = 0.985; dev[0].util = 99; dev[0].thr = 0x40; dev[0].fan = 100; dev[0].power = 445; }
	if (!strcmp(sc, "throttle")) { dev[0].temp = 78; dev[0].thr = 0x4; dev[0].power = 450; dev[0].util = 100; dev[0].used = 0.7; }
	if (!strcmp(sc, "fanstop")) { dev[0].temp = 88; dev[0].fan = 0; }
	if (!strcmp(sc, "ecc")) { set(0, "NVIDIA A100-SXM4-40GB", 40); dev[0].ecc = 1; dev[0].ecc_err = 3; dev[0].unsup_fan = 1; dev[0].plimit = 400; dev[0].power = 250; dev[0].wmax = 16; dev[0].width = 8; }
	if (!strcmp(sc, "mig")) { set(0, "NVIDIA A100-SXM4-40GB", 40); dev[0].ecc = 1; dev[0].ecc_err = 0; dev[0].mig = 1; dev[0].nmig = 3; dev[0].unsup_fan = 1; dev[0].plimit = 400; }
	if (!strcmp(sc, "noperm")) dev[0].noperm_proc = 1;
	if (!strcmp(sc, "unsupported")) { set(0, "NVIDIA GeForce GTX 1650", 4); dev[0].unsup_ecc = 1; dev[0].unsup_fan = 1; dev[0].gen = 3; dev[0].gmax = 1950; dev[0].plimit = 75; dev[0].power = 38; }
	if (!strcmp(sc, "lost")) dev[0].lost = 1;
	return 0;
}
int nvmlInit(void) { return nvmlInit_v2(); }
int nvmlShutdown(void) { return 0; }
int nvmlSystemGetDriverVersion(char *v, unsigned n) { snprintf(v, n, "%s", getenv("POMELO_FAKE_DRV") ? getenv("POMELO_FAKE_DRV") : "550.54.15"); return 0; }
int nvmlSystemGetCudaDriverVersion_v2(int *v) { *v = 12040; return 0; }
int nvmlSystemGetProcessName(unsigned pid, char *n, unsigned len) { snprintf(n, len, "/usr/bin/proc%u", pid); return 0; }
int nvmlDeviceGetCount_v2(unsigned *n) { *n = (unsigned)ndev; return 0; }
int nvmlDeviceGetHandleByIndex_v2(unsigned i, H *h) { *h = (H)(intptr_t)(i + 1); return 0; }
#define D(h) (&dev[(intptr_t)(h) - 1])
#define IDX(h) ((int)((intptr_t)(h) - 1))
int nvmlDeviceGetName(H h, char *n, unsigned len)
{
	if ((intptr_t)h >= 100) { snprintf(n, len, "MIG %dg.%dgb", 1 + (int)((intptr_t)h - 100) * 2, 5 * (1 + (int)((intptr_t)h - 100))); return 0; }
	snprintf(n, len, "%s", D(h)->name);
	return 0;
}
int nvmlDeviceGetUUID(H h, char *n, unsigned len) { snprintf(n, len, "GPU-%08x-aaaa-bbbb-cccc-%012d", 0xabcd0000 + IDX(h), IDX(h) + 1); return 0; }
int nvmlDeviceGetPciInfo_v3(H h, Pci *p)
{
	memset(p, 0, sizeof *p);
	snprintf(p->busId, sizeof p->busId, "00000000:%02X:00.0", 1 + IDX(h) * 2);
	p->pciDeviceId = 0x10de | (0x2684u << 16);
	return 0;
}
int nvmlDeviceGetVbiosVersion(H h, char *n, unsigned len) { snprintf(n, len, "95.02.3C.00.%02d", IDX(h)); return 0; }
static double wob(int i, double period, double amp) { return sin((now() - T0) / period + i) * amp; }
int nvmlDeviceGetMemoryInfo(H h, Mem *m)
{
	if ((intptr_t)h >= 100) { m->total = 10ULL << 30; m->used = (unsigned long long)(((intptr_t)h - 99) << 30); m->free = m->total - m->used; return 0; }
	Dev *d = D(h);
	if (d->lost) return 15;
	double tot = d->gib * 1073741824.0, used = tot * (d->used + wob(IDX(h), 7, 0.01));
	if (used > tot) used = tot;
	m->total = (unsigned long long)tot; m->used = (unsigned long long)used; m->free = m->total - m->used;
	return 0;
}
int nvmlDeviceGetUtilizationRates(H h, Util *u)
{
	Dev *d = D(h);
	double v = d->util + wob(IDX(h), 3, 12) + wob(IDX(h), 1.3, 5);
	u->gpu = (unsigned)(v < 0 ? 0 : v > 100 ? 100 : v); u->memory = (unsigned)(u->gpu * 0.6);
	return 0;
}
int nvmlDeviceGetTemperature(H h, int s, unsigned *t) { (void)s; *t = (unsigned)(D(h)->temp + wob(IDX(h), 11, 2)); return 0; }
int nvmlDeviceGetFanSpeed(H h, unsigned *f) { if (D(h)->unsup_fan) return 3; *f = (unsigned)D(h)->fan; return 0; }
int nvmlDeviceGetPowerUsage(H h, unsigned *p) { *p = (unsigned)((D(h)->power + wob(IDX(h), 4, 20)) * 1000); return 0; }
int nvmlDeviceGetEnforcedPowerLimit(H h, unsigned *p) { *p = (unsigned)(D(h)->plimit * 1000); return 0; }
int nvmlDeviceGetClockInfo(H h, int type, unsigned *c) { Dev *d = D(h); *c = (unsigned)(type == 2 ? d->mclk : d->gclk - 100 + wob(IDX(h), 2, 80)); return 0; }
int nvmlDeviceGetMaxClockInfo(H h, int type, unsigned *c) { Dev *d = D(h); *c = (unsigned)(type == 2 ? d->mmax : d->gmax); return 0; }
int nvmlDeviceGetPerformanceState(H h, int *p) { *p = D(h)->pstate; return 0; }
int nvmlDeviceGetCurrPcieLinkGeneration(H h, unsigned *g) { *g = (unsigned)D(h)->gen; return 0; }
int nvmlDeviceGetCurrPcieLinkWidth(H h, unsigned *w) { *w = (unsigned)D(h)->width; return 0; }
int nvmlDeviceGetMaxPcieLinkGeneration(H h, unsigned *g) { *g = (unsigned)D(h)->gen; return 0; }
int nvmlDeviceGetMaxPcieLinkWidth(H h, unsigned *w) { *w = (unsigned)D(h)->wmax; return 0; }
int nvmlDeviceGetEncoderUtilization(H h, unsigned *u, unsigned *p) { (void)h; *u = 12; *p = 1000; return 0; }
int nvmlDeviceGetDecoderUtilization(H h, unsigned *u, unsigned *p) { (void)h; *u = 5; *p = 1000; return 0; }
int nvmlDeviceGetCudaComputeCapability(H h, int *a, int *b) { *a = 8; *b = IDX(h) == 3 ? 5 : 9; return 0; }
int nvmlDeviceGetMigMode(H h, unsigned *c, unsigned *p) { if (D(h)->mig < 0 || D(h)->unsup_ecc) { return 3; } *c = (unsigned)D(h)->mig; *p = *c; return 0; }
int nvmlDeviceGetMaxMigDeviceCount(H h, unsigned *n) { *n = 7; (void)h; return 0; }
int nvmlDeviceGetMigDeviceHandleByIndex(H h, unsigned i, H *m) { if ((int)i >= D(h)->nmig) return 6; *m = (H)(intptr_t)(100 + i); return 0; }
int nvmlDeviceGetEccMode(H h, int *c, int *p) { Dev *d = D(h); if (d->ecc < 0 || d->unsup_ecc) return 3; *c = d->ecc; *p = d->ecc; return 0; }
int nvmlDeviceGetTotalEccErrors(H h, int e, int c, unsigned long long *n) { (void)e; (void)c; *n = (unsigned long long)D(h)->ecc_err; return 0; }
int nvmlDeviceGetCurrentClocksThrottleReasons(H h, unsigned long long *r) { *r = D(h)->thr; return 0; }
int nvmlDeviceGetPcieThroughput(H h, int c, unsigned *v) { if (D(h)->unsup_ecc) return 3; *v = (unsigned)(c ? 800000 : 350000) + (unsigned)(IDX(h) * 1000); return 0; }
static int procs(H h, unsigned *n, PInfo *p, int graphics)
{
	int i = IDX(h);
	if (D(h)->noperm_proc) return 4;
	PInfo l[6];
	int k = 0;
	if (!graphics) {
		if (i == 0) { l[k++] = (PInfo){ 1201, 6ULL << 30, 0, 0 }; l[k++] = (PInfo){ 1202, 5ULL << 30, 0, 0 }; l[k++] = (PInfo){ 1203, 3ULL << 29, 0, 0 }; l[k++] = (PInfo){ 4242, 800ULL << 20, 0, 0 }; }
		else l[k++] = (PInfo){ (unsigned)(1300 + i), 2ULL << 30, 0, 0 };
	} else if (i == 0) l[k++] = (PInfo){ 1204, 300ULL << 20, 0, 0 };
	if (*n < (unsigned)k) { *n = (unsigned)k; return 7; }
	memcpy(p, l, sizeof(PInfo) * (size_t)k);
	*n = (unsigned)k;
	return 0;
}
int nvmlDeviceGetComputeRunningProcesses_v3(H h, unsigned *n, PInfo *p) { return procs(h, n, p, 0); }
int nvmlDeviceGetGraphicsRunningProcesses_v3(H h, unsigned *n, PInfo *p) { return procs(h, n, p, 1); }
