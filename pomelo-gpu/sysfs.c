/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sysfs.c — 列舉所有顯示卡（PCI 類別 0x03xx），AMD／Intel／虛擬顯示卡從 sysfs 讀資料。
 * 根目錄可用環境變數 POMELO_GPU_SYSFS 換掉（測試用的假 sysfs 樹）。全部唯讀。 */
#include "gpu.h"
#include <dirent.h>
#include <ctype.h>
#include <sys/stat.h>

const char *gp_vendor_name(int v) { static const char *n[] = { "NVIDIA", "AMD", "Intel", "VM", "Other" }; return v >= 0 && v < 5 ? n[v] : ""; }

/* 降頻原因（NVML clocksThrottleReasons 位元遮罩） */
int gp_throttle_is(unsigned long long m, int kind)
{
	if (m == ~0ULL) return 0;
	return kind == 0 ? (m & (0x20 | 0x40)) != 0 : (m & (0x4 | 0x80)) != 0;
}
void gp_throttle_text(unsigned long long m, char *out, size_t n)
{
	out[0] = 0;
	if (m == ~0ULL) return;
	static const struct { unsigned long long bit; const char *t; } b[] = {
		{ 0x40, N_("硬體過熱降速") }, { 0x20, N_("軟體過熱降速") }, { 0x80, N_("電源煞車降速") }, { 0x4, N_("功耗上限") },
		{ 0x8, N_("硬體降速") }, { 0x2, N_("應用程式指定時脈") }, { 0x10, N_("同步升頻") }, { 0x100, N_("顯示時脈設定") },
	};
	size_t o = 0;
	for (size_t i = 0; i < LEN_(b); i++) if (m & b[i].bit) o += (size_t)snprintf(out + o, n - o, "%s%s", o ? "、" : "", gp_tr(b[i].t));
}

static int gen_of(const char *s)
{
	double d = atof(s);
	return d >= 60 ? 6 : d >= 30 ? 5 : d >= 15 ? 4 : d >= 7.5 ? 3 : d >= 4.5 ? 2 : d > 2 ? 1 : -1;
}

static void init_gpu(Gpu *g)
{
	memset(g, 0, sizeof *g);
	g->util = g->mutil = g->temp = g->fan = g->fan_rpm = g->power = g->plimit = g->gclk = g->mclk = g->gclk_max = g->mclk_max = g->smclk = g->tx = g->rx = -1;
	g->vused = g->vtotal = g->vfree = g->gtt_used = g->gtt_total = -1;
	g->pstate = g->gen = g->width = g->gen_max = g->width_max = g->enc = g->dec = g->ecc = g->ecc_err = g->mig = g->nmig = -1;
	g->throttle = ~0ULL; g->nvml_idx = -1;
}

static void pci_link(Gpu *g, const char *dev)
{
	char p[PATH_MAX], b[64];
	snprintf(p, sizeof p, "%s/current_link_speed", dev); if (gp_readstr(p, b, sizeof b)) g->gen = gen_of(b);
	snprintf(p, sizeof p, "%s/max_link_speed", dev); if (gp_readstr(p, b, sizeof b)) g->gen_max = gen_of(b);
	snprintf(p, sizeof p, "%s/current_link_width", dev); g->width = (int)gp_readll(p, -1);
	snprintf(p, sizeof p, "%s/max_link_width", dev); g->width_max = (int)gp_readll(p, -1);
}

/* hwmon：第一個有東西的 hwmon 目錄 */
static void hwmon(Gpu *g, const char *dev)
{
	char d[PATH_MAX], p[PATH_MAX];
	snprintf(d, sizeof d, "%s/hwmon", dev);
	DIR *D = opendir(d);
	if (!D) return;
	struct dirent *e;
	while ((e = readdir(D))) {
		if (strncmp(e->d_name, "hwmon", 5)) continue;
		snprintf(p, sizeof p, "%s/%s/temp1_input", d, e->d_name); long long v = gp_readll(p, -1); if (v >= 0 && g->temp < 0) g->temp = v / 1000.0;
		snprintf(p, sizeof p, "%s/%s/fan1_input", d, e->d_name); v = gp_readll(p, -1); if (v >= 0) g->fan_rpm = (double)v;
		snprintf(p, sizeof p, "%s/%s/pwm1", d, e->d_name); v = gp_readll(p, -1);
		if (v >= 0) { snprintf(p, sizeof p, "%s/%s/pwm1_max", d, e->d_name); long long mx = gp_readll(p, 255); g->fan = 100.0 * (double)v / (double)(mx > 0 ? mx : 255); }
		snprintf(p, sizeof p, "%s/%s/power1_average", d, e->d_name); v = gp_readll(p, -1);
		if (v < 0) { snprintf(p, sizeof p, "%s/%s/power1_input", d, e->d_name); v = gp_readll(p, -1); }
		if (v >= 0) g->power = v / 1e6;
		snprintf(p, sizeof p, "%s/%s/power1_cap", d, e->d_name); v = gp_readll(p, -1); if (v > 0) g->plimit = v / 1e6;
		snprintf(p, sizeof p, "%s/%s/freq1_input", d, e->d_name); v = gp_readll(p, -1); if (v > 0 && g->gclk < 0) g->gclk = v / 1e6;
		snprintf(p, sizeof p, "%s/%s/freq2_input", d, e->d_name); v = gp_readll(p, -1); if (v > 0 && g->mclk < 0) g->mclk = v / 1e6;
	}
	closedir(D);
}

/* pp_dpm_sclk：「1: 1500Mhz *」→ 目前值，最後一列 = 最大值 */
static void dpm(const char *path, double *cur, double *mx)
{
	char *t = gp_slurp(path, 4096, NULL);
	if (!t) return;
	for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) {
		char *c = strchr(l, ':');
		if (!c) continue;
		double v = atof(c + 1);
		if (v > 0) *mx = v;
		if (strchr(l, '*') && v > 0) *cur = v;
	}
	free(t);
}

int gp_sysfs_amd(Gpu *g, const char *dev)
{
	char p[PATH_MAX], b[160];
	snprintf(p, sizeof p, "%s/gpu_busy_percent", dev); g->util = (double)gp_readll(p, -1);
	snprintf(p, sizeof p, "%s/mem_busy_percent", dev); g->mutil = (double)gp_readll(p, -1);
	snprintf(p, sizeof p, "%s/mem_info_vram_total", dev); g->vtotal = gp_readll(p, -1);
	snprintf(p, sizeof p, "%s/mem_info_vram_used", dev); g->vused = gp_readll(p, -1);
	if (g->vtotal >= 0 && g->vused >= 0) g->vfree = g->vtotal - g->vused;
	snprintf(p, sizeof p, "%s/mem_info_gtt_total", dev); g->gtt_total = gp_readll(p, -1);
	snprintf(p, sizeof p, "%s/mem_info_gtt_used", dev); g->gtt_used = gp_readll(p, -1);
	snprintf(p, sizeof p, "%s/product_name", dev); if (gp_readstr(p, b, sizeof b) && b[0]) snprintf(g->name, sizeof g->name, "%s", b[0] == 'A' ? b : b);
	snprintf(p, sizeof p, "%s/vbios_version", dev); gp_readstr(p, g->vbios, sizeof g->vbios);
	hwmon(g, dev);
	snprintf(p, sizeof p, "%s/pp_dpm_sclk", dev); dpm(p, &g->gclk, &g->gclk_max);
	snprintf(p, sizeof p, "%s/pp_dpm_mclk", dev); dpm(p, &g->mclk, &g->mclk_max);
	pci_link(g, dev);
	return 1;
}

static double rc6_prev_ms[GP_MAXGPU], rc6_prev_t[GP_MAXGPU];
int gp_sysfs_intel(Gpu *g, const char *dev)
{
	char p[PATH_MAX], card[PATH_MAX];
	snprintf(card, sizeof card, "%s", dev);
	/* dev = …/cardN/device（card 目錄在上一層）；xe 的頻率在 device/tile0/gt0/freq0 */
	char *sl = strrchr(card, '/');
	if (sl) *sl = 0;
	long long v;
	snprintf(p, sizeof p, "%s/gt_cur_freq_mhz", card); v = gp_readll(p, -1); if (v >= 0) g->gclk = (double)v;
	snprintf(p, sizeof p, "%s/gt_max_freq_mhz", card); v = gp_readll(p, -1); if (v > 0) g->gclk_max = (double)v;
	if (g->gclk < 0) {
		snprintf(p, sizeof p, "%s/tile0/gt0/freq0/cur_freq", dev); v = gp_readll(p, -1); if (v >= 0) g->gclk = (double)v;
		snprintf(p, sizeof p, "%s/tile0/gt0/freq0/max_freq", dev); v = gp_readll(p, -1); if (v > 0) g->gclk_max = (double)v;
	}
	/* 活動度：1 − RC6（省電狀態）的時間比例。這不是引擎使用率，只是「有沒有在做事」的粗估 */
	snprintf(p, sizeof p, "%s/power/rc6_residency_ms", card); v = gp_readll(p, -1);
	if (v < 0) { snprintf(p, sizeof p, "%s/gt/gt0/rc6_residency_ms", card); v = gp_readll(p, -1); }
	if (v >= 0 && g->idx >= 0 && g->idx < GP_MAXGPU) {
		struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
		double now = ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
		if (rc6_prev_t[g->idx] > 0 && now - rc6_prev_t[g->idx] > 200) {
			double u = 100.0 * (1.0 - ((double)v - rc6_prev_ms[g->idx]) / (now - rc6_prev_t[g->idx]));
			g->util = u < 0 ? 0 : u > 100 ? 100 : u;
		}
		rc6_prev_ms[g->idx] = (double)v; rc6_prev_t[g->idx] = now;
	}
	hwmon(g, dev);
	pci_link(g, dev);
	snprintf(p, sizeof p, "%s/lmem_total_bytes", dev); v = gp_readll(p, -1); if (v > 0) g->vtotal = v;
	return 1;
}

/* EDID 的螢幕名稱（描述區塊 0xFC） */
static void edid_name(const char *path, char *out, size_t n)
{
	out[0] = 0;
	size_t l = 0;
	unsigned char *e = (unsigned char *)gp_slurp(path, 512, &l);
	if (!e) return;
	if (l >= 128) for (int i = 54; i <= 108; i += 18) if (e[i] == 0 && e[i + 1] == 0 && e[i + 2] == 0 && e[i + 3] == 0xFC) {
		char b[14] = { 0 };
		memcpy(b, e + i + 5, 13);
		b[strcspn(b, "\n")] = 0;
		gp_cpy(out, n, b);
		break;
	}
	free(e);
}

static void outputs(Gpu *g, const char *sys, const char *card)
{
	char d[PATH_MAX];
	snprintf(d, sizeof d, "%s/class/drm", sys);
	DIR *D = opendir(d);
	if (!D) return;
	struct dirent *e;
	size_t cl = strlen(card), o = 0;
	char names[16][96];
	int nn = 0;
	while ((e = readdir(D)) && nn < 16) {
		if (strncmp(e->d_name, card, cl) || e->d_name[cl] != '-') continue;
		char p[PATH_MAX], st[32];
		snprintf(p, sizeof p, "%s/%s/status", d, e->d_name);
		if (!gp_readstr(p, st, sizeof st) || strcmp(st, "connected")) continue;
		char mon[64];
		snprintf(p, sizeof p, "%s/%s/edid", d, e->d_name);
		edid_name(p, mon, sizeof mon);
		snprintf(names[nn++], sizeof names[0], "%s%s%s", e->d_name + cl + 1, mon[0] ? ": " : "", mon);
	}
	closedir(D);
	for (int i = 0; i < nn; i++) {
		for (int j = i + 1; j < nn; j++) if (strcmp(names[i], names[j]) > 0) { char t[96]; memcpy(t, names[i], 96); memcpy(names[i], names[j], 96); memcpy(names[j], t, 96); }
	}
	for (int i = 0; i < nn && o + 100 < sizeof g->outputs; i++) o += (size_t)snprintf(g->outputs + o, sizeof g->outputs - o, "%s%s", o ? "，" : "", names[i]);
}

static const struct { unsigned vid; const char *name; } vmv[] = {
	{ 0x1af4, "virtio" }, { 0x1b36, "QXL" }, { 0x15ad, "VMware" }, { 0x1414, "Hyper-V" }, { 0x1234, "Bochs" }, { 0x1ab8, "Parallels" }, { 0x80ee, "VirtualBox" }, { 0x1013, "Cirrus" },
};

/* 同一組 (vid,did) 只查一次 pci.ids */
static struct { unsigned v, d; char n[112]; } pn_cache[32];
static int pn_n;
static const char *pci_name_cached(unsigned v, unsigned d)
{
	for (int i = 0; i < pn_n; i++) if (pn_cache[i].v == v && pn_cache[i].d == d) return pn_cache[i].n;
	if (pn_n >= 32) pn_n = 0;
	pn_cache[pn_n].v = v; pn_cache[pn_n].d = d;
	gp_pci_name(v, d, pn_cache[pn_n].n, sizeof pn_cache[0].n);
	return pn_cache[pn_n++].n;
}

int gp_sysfs_scan(Snap *s, int unused)
{
	(void)unused;
	const char *sys = gp_root("sys");
	char d[PATH_MAX];
	snprintf(d, sizeof d, "%s/bus/pci/devices", sys);
	DIR *D = opendir(d);
	int added = 0;
	char *names[64];
	int nd = 0;
	if (D) {
		struct dirent *e;
		while ((e = readdir(D)) && nd < 64) if (e->d_name[0] != '.') names[nd++] = strdup(e->d_name);
		closedir(D);
	}
	/* 排序（位址小的先）：結果穩定 */
	for (int i = 0; i < nd; i++) for (int j = i + 1; j < nd; j++) if (strcmp(names[i], names[j]) > 0) { char *t = names[i]; names[i] = names[j]; names[j] = t; }
	for (int i = 0; i < nd; i++) {
		char dev[PATH_MAX], p[PATH_MAX], b[96];
		snprintf(dev, sizeof dev, "%s/%s", d, names[i]);
		snprintf(p, sizeof p, "%s/class", dev);
		if (!gp_readstr(p, b, sizeof b) || strncmp(b, "0x03", 4)) { free(names[i]); continue; }
		unsigned vid = (unsigned)gp_readll((snprintf(p, sizeof p, "%s/vendor", dev), p), 0), did = (unsigned)gp_readll((snprintf(p, sizeof p, "%s/device", dev), p), 0);
		char drv[32] = "";
		snprintf(p, sizeof p, "%s/driver", dev);
		char lk[PATH_MAX];
		ssize_t k = readlink(p, lk, sizeof lk - 1);
		if (k > 0) { lk[k] = 0; const char *bn = strrchr(lk, '/'); gp_cpy(drv, sizeof drv, bn ? bn + 1 : lk); }
		Gpu *g = NULL;
		for (int j = 0; j < s->n; j++) if (!strcmp(s->g[j].pci, names[i])) g = &s->g[j];
		int vendor = vid == 0x10de ? GV_NVIDIA : vid == 0x1002 ? GV_AMD : vid == 0x8086 ? GV_INTEL : GV_OTHER;
		const char *vmn = NULL;
		for (size_t j = 0; j < LEN_(vmv); j++) if (vmv[j].vid == vid) { vendor = GV_VM; vmn = vmv[j].name; }
		if (vendor == GV_OTHER && !strcmp(drv, "vboxvideo")) vendor = GV_VM;
		if (vid == 0x10de) s->have_nvidia_card = 1;
		if (!strcmp(drv, "nouveau")) s->nouveau = 1;
		if (g) {                                      /* NVML／nvidia-smi 已經有這張卡：補 sysfs 才有的資料 */
			if (!g->driver[0]) gp_cpy(g->driver, sizeof g->driver, drv);
			snprintf(p, sizeof p, "%s/class/drm", sys);
			goto card_info;
		}
		if (s->n >= GP_MAXGPU) { free(names[i]); continue; }
		g = &s->g[s->n];
		init_gpu(g);
		g->idx = s->n;
		s->n++; added++;
		g->vendor = vendor; g->vid = vid; g->did = did;
		gp_cpy(g->pci, sizeof g->pci, names[i]);
		gp_cpy(g->driver, sizeof g->driver, drv[0] ? drv : "—");
		gp_cpy(g->name, sizeof g->name, pci_name_cached(vid, did));
		if (!g->name[0]) snprintf(g->name, sizeof g->name, "%s %s [%04x:%04x]", vmn ? vmn : gp_vendor_name(vendor), "GPU", vid, did);
		if (vendor == GV_NVIDIA) { g->status = !strcmp(drv, "nvidia") ? GS_COMM : GS_NODRV; g->kind = GK_DISCRETE; if (g->status == GS_NODRV) gp_cpy(g->note, sizeof g->note, !strcmp(drv, "nouveau") ? "nouveau" : "nodrv"); }
		else if (!drv[0]) { g->status = GS_NODRV; gp_cpy(g->note, sizeof g->note, "nodrv"); }
	card_info:;
		/* 對應的 DRM 卡（/sys/class/drm/cardN/device → 這個 PCI 裝置） */
		char cd[PATH_MAX];
		snprintf(cd, sizeof cd, "%s/class/drm", sys);
		DIR *CD = opendir(cd);
		char card[16] = "";
		if (CD) {
			struct dirent *e2;
			while ((e2 = readdir(CD))) {
				if (strncmp(e2->d_name, "card", 4) || strchr(e2->d_name, '-')) continue;
				char l2[PATH_MAX], rp[PATH_MAX];
				snprintf(l2, sizeof l2, "%s/%s/device", cd, e2->d_name);
				if (!realpath(l2, rp)) continue;
				const char *bn = strrchr(rp, '/');
				if (bn && !strcmp(bn + 1, names[i])) { gp_cpy(card, sizeof card, e2->d_name); break; }
			}
			closedir(CD);
		}
		gp_cpy(g->card, sizeof g->card, card);
		if (card[0]) {
			char cdev[PATH_MAX];
			snprintf(cdev, sizeof cdev, "%s/class/drm/%s/device", sys, card);
			outputs(g, sys, card);
			if (g->status == GS_OK && g->vendor == GV_AMD) {
				gp_sysfs_amd(g, cdev);
				if (!g->name[0]) gp_cpy(g->name, sizeof g->name, pci_name_cached(vid, did));
				g->kind = (g->vtotal > 0 && g->vtotal <= 4LL << 30 && g->fan < 0 && g->fan_rpm < 0 && g->plimit < 0) ? GK_INTEGRATED : GK_DISCRETE;
			} else if (g->status == GS_OK && g->vendor == GV_INTEL) {
				gp_sysfs_intel(g, cdev);
				g->kind = !strncmp(names[i], "0000:00:", 8) ? GK_INTEGRATED : GK_DISCRETE;
				gp_cpy(g->note, sizeof g->note, "intel-basic");
			} else if (g->vendor == GV_VM) { g->kind = GK_VIRTUAL; gp_cpy(g->note, sizeof g->note, "vm-basic"); }
			else if (g->vendor == GV_OTHER && g->status == GS_OK) gp_cpy(g->note, sizeof g->note, "other-basic");
		} else if (g->vendor == GV_VM) g->kind = GK_VIRTUAL;
		free(names[i]);
	}
	return added;
}
