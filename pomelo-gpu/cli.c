/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cli.c — 命令列：--summary（一屏文字）、--json、--list、--processes、--models、--watch、--csv。
 * 結束碼：0 正常、1 有警示、2 有問題、3 沒有顯卡。 */
#include "gpu.h"
#include <locale.h>
#include <signal.h>

char gp_opt_page[16];
int gp_opt_gpu = -1;
static volatile sig_atomic_t stop_flag;
static void on_sig(int s) { (void)s; stop_flag = 1; }

int gp_exit_code(const Snap *s, const AlertSet *a)
{
	if (s->n == 0) return 3;
	return a->sev == SEV_BAD ? 2 : a->sev == SEV_WARN ? 1 : 0;
}

static const char *kind_name(int k) { return k == GK_INTEGRATED ? _("內建顯示卡") : k == GK_VIRTUAL ? _("虛擬顯示卡") : _("獨立顯示卡"); }
static const char *conf_name(int c) { return c == 0 ? _("服務回報") : c == 1 ? _("指令行判斷") : _("推斷"); }
static const char *fit_name(int f) { return f == 0 ? _("可能放得下") : f == 1 ? _("單卡放不下，可能分到多卡") : f == 2 ? _("可能放不下（需 CPU 卸載）") : _("不知道"); }
const char *gp_note_text(const char *code)
{
	if (!strcmp(code, "nouveau")) return _("目前使用開源 nouveau 驅動，無法顯示完整的用量資訊，且效能較低");
	if (!strcmp(code, "nodrv")) return _("沒有載入驅動，只能顯示型號");
	if (!strcmp(code, "intel-basic")) return _("只有名稱與時脈，使用率由 RC6／fdinfo 推估；顯示記憶體與系統共用");
	if (!strcmp(code, "vm-basic")) return _("虛擬機器的顯示卡，沒有用量資料");
	if (!strcmp(code, "other-basic")) return _("只有名稱與驅動，沒有用量資料");
	return "";
}

static void pr_val(FILE *f, double v, const char *fmt, const char *unit)
{
	if (v < 0) { fputs("—", f); return; }
	fprintf(f, fmt, v);
	if (unit) fputs(unit, f);
}

static void vram_str(const Gpu *g, char *o, size_t n)
{
	char a[24], b[24];
	if (g->vtotal <= 0) { gp_cpy(o, n, g->kind == GK_INTEGRATED || g->kind == GK_VIRTUAL ? _("與系統共用") : "—"); return; }
	gp_human(a, sizeof a, (double)g->vused);
	gp_human(b, sizeof b, (double)g->vtotal);
	snprintf(o, n, "%s / %s（%.0f%%）", a, b, 100.0 * (double)g->vused / (double)g->vtotal);
}

void gp_summary(FILE *f, const Snap *s, const AlertSet *al, const ModelSet *m)
{
	char hl[300];
	gp_headline(s, al, hl, sizeof hl);
	fprintf(f, "%s\n%s: %s\n", hl, _("資料來源"), s->source[0] ? s->source : "sysfs");
	if (s->drvver[0]) fprintf(f, "%s: %s%s%s\n", _("NVIDIA 驅動"), s->drvver, s->cudaver[0] ? "  CUDA " : "", s->cudaver);
	long long ut = 0, tt = 0;
	double pw = 0;
	for (int i = 0; i < s->n; i++) { if (s->g[i].vtotal > 0 && s->g[i].kind != GK_VIRTUAL) { ut += s->g[i].vused > 0 ? s->g[i].vused : 0; tt += s->g[i].vtotal; } if (s->g[i].power > 0) pw += s->g[i].power; }
	if (s->n > 1 || tt) {
		char a[24], b[24];
		gp_human(a, sizeof a, (double)ut); gp_human(b, sizeof b, (double)tt);
		fprintf(f, _("共 %d 張顯卡，顯示記憶體 %s / %s，總功耗 %.0f W"), s->n, a, b, pw);
		fputc('\n', f);
	}
	fputc('\n', f);
	for (int i = 0; i < s->n; i++) {
		const Gpu *g = &s->g[i];
		if (gp_opt_gpu >= 0 && gp_opt_gpu != i) continue;
		char vr[80], th[160];
		fprintf(f, "[%d] %s（%s，%s）  PCI %s\n", i, g->name, kind_name(g->kind), g->driver[0] ? g->driver : "—", g->pci[0] ? g->pci : "—");
		if (g->status != GS_OK) {
			fprintf(f, "    %s\n", g->status == GS_NODRV ? gp_note_text(g->note) : g->status == GS_LOST ? _("顯卡失去連線") : _("無法與驅動通訊"));
			continue;
		}
		vram_str(g, vr, sizeof vr);
		fprintf(f, "    %s: ", _("使用率"));
		pr_val(f, g->util, "%.0f", "%");
		fprintf(f, "   %s: %s", _("顯示記憶體"), vr);
		fprintf(f, "   %s: ", _("溫度"));
		pr_val(f, g->temp, "%.0f", "°C");
		fprintf(f, "\n    %s: ", _("風扇"));
		if (g->fan >= 0) pr_val(f, g->fan, "%.0f", "%"); else if (g->fan_rpm >= 0) pr_val(f, g->fan_rpm, "%.0f", " RPM"); else fputs("—", f);
		fprintf(f, "   %s: ", _("功耗"));
		pr_val(f, g->power, "%.0f", NULL);
		if (g->plimit > 0) fprintf(f, " / %.0f", g->plimit);
		fputs(" W", f);
		fprintf(f, "   %s: ", _("時脈"));
		pr_val(f, g->gclk, "%.0f", NULL);
		if (g->gclk_max > 0) fprintf(f, " / %.0f", g->gclk_max);
		fputs(" MHz", f);
		if (g->mclk >= 0) fprintf(f, "（%s %.0f MHz）", _("記憶體"), g->mclk);
		if (g->gen > 0) fprintf(f, "\n    PCIe: Gen%d x%d%s", g->gen, g->width, g->gen_max > 0 ? "" : "");
		if (g->gen > 0 && g->gen_max > 0) fprintf(f, " / Gen%d x%d", g->gen_max, g->width_max);
		if (g->pstate >= 0) fprintf(f, "   %s: %s", _("效能狀態"), gp_pstate_name(g->pstate));
		gp_throttle_text(g->throttle, th, sizeof th);
		if (th[0]) fprintf(f, "\n    %s: %s", _("降頻原因"), th);
		if (g->note[0] && gp_note_text(g->note)[0]) fprintf(f, "\n    %s", gp_note_text(g->note));
		if (g->outputs[0]) fprintf(f, "\n    %s: %s", _("連接的螢幕"), g->outputs);
		fputc('\n', f);
	}
	if (al->n) {
		fprintf(f, "\n%s\n", _("警示："));
		for (int i = 0; i < al->n; i++) fprintf(f, "  %s %s  %s\n", al->a[i].sev == SEV_BAD ? "[!!]" : "[! ]", al->a[i].title, al->a[i].detail);
	}
	if (m) {
		fputc('\n', f);
		long long tv = 0;
		for (int i = 0; i < m->nl; i++) if (m->l[i].vram > 0) tv += m->l[i].vram;
		char a[24];
		gp_human(a, sizeof a, (double)tv);
		fprintf(f, _("目前載入：%d 個模型，共佔 %s 顯示記憶體"), m->nl, a);
		fputc('\n', f);
		for (int i = 0; i < m->nl; i++) {
			const GLoaded *l = &m->l[i];
			char v[24];
			gp_human(v, sizeof v, (double)l->vram);
			fprintf(f, "  - %s  [%s｜%s]  %s: %s  GPU: ", l->name, l->source, conf_name(l->conf), _("顯示記憶體"), l->vram >= 0 ? v : "—");
			if (l->gpu >= 0) fprintf(f, "%d\n", l->gpu); else fputs(_("未知"), f), fputc('\n', f);
		}
	}
	if (s->procs_limited) fprintf(f, "\n%s\n", _("需要管理員權限才能看到全部處理程序"));
}

/* ---------------------------------------------------------------- JSON */
static void jnum_(FILE *f, double v) { if (v < 0) fputs("null", f); else if (v == (long long)v) fprintf(f, "%lld", (long long)v); else fprintf(f, "%.2f", v); }
static void jl(FILE *f, long long v) { if (v < 0) fputs("null", f); else fprintf(f, "%lld", v); }
static void jsn(FILE *f, const char *s) { gp_jesc(f, s ? s : ""); }

void gp_json_out(FILE *f, const Snap *s, const AlertSet *al, const ModelSet *m)
{
	char hl[300];
	gp_headline(s, al, hl, sizeof hl);
	fprintf(f, "{\"version\":1,\"source\":");
	jsn(f, s->source);
	fprintf(f, ",\"backend\":");
	jsn(f, s->backend);
	fprintf(f, ",\"status\":\"%s\",\"exit_code\":%d,\"headline\":", s->n == 0 ? "none" : al->sev == SEV_BAD ? "bad" : al->sev == SEV_WARN ? "warn" : "ok", gp_exit_code(s, al));
	jsn(f, hl);
	fprintf(f, ",\"nvidia_driver\":");
	jsn(f, s->drvver);
	fprintf(f, ",\"cuda\":");
	jsn(f, s->cudaver);
	fprintf(f, ",\"nvidia_smi\":");
	jsn(f, s->smi_path);
	fprintf(f, ",\"error\":");
	jsn(f, s->err);
	fprintf(f, ",\"gpus\":[");
	for (int i = 0; i < s->n; i++) {
		const Gpu *g = &s->g[i];
		char th[160];
		gp_throttle_text(g->throttle, th, sizeof th);
		fprintf(f, "%s{\"index\":%d,\"name\":", i ? "," : "", i);
		jsn(f, g->name);
		fprintf(f, ",\"vendor\":\"%s\",\"kind\":\"%s\",\"status\":\"%s\",\"driver\":", gp_vendor_name(g->vendor), g->kind == GK_INTEGRATED ? "integrated" : g->kind == GK_VIRTUAL ? "virtual" : "discrete", g->status == GS_OK ? "ok" : g->status == GS_NODRV ? "no_driver" : g->status == GS_LOST ? "lost" : "no_comm");
		jsn(f, g->driver);
		fprintf(f, ",\"driver_version\":");
		jsn(f, g->drvver);
		fprintf(f, ",\"pci\":");
		jsn(f, g->pci);
		fprintf(f, ",\"uuid\":");
		jsn(f, g->uuid);
		fprintf(f, ",\"vbios\":");
		jsn(f, g->vbios);
		fprintf(f, ",\"compute_capability\":");
		jsn(f, g->ccap);
		fprintf(f, ",\"memory\":{\"used\":");
		jl(f, g->vused); fprintf(f, ",\"total\":"); jl(f, g->vtotal); fprintf(f, ",\"free\":"); jl(f, g->vfree);
		fprintf(f, "},\"utilization\":{\"gpu\":"); jnum_(f, g->util); fprintf(f, ",\"memory\":"); jnum_(f, g->mutil);
		fprintf(f, ",\"encoder\":"); jnum_(f, g->enc); fprintf(f, ",\"decoder\":"); jnum_(f, g->dec);
		fprintf(f, "},\"temperature_c\":"); jnum_(f, g->temp);
		fprintf(f, ",\"fan_percent\":"); jnum_(f, g->fan); fprintf(f, ",\"fan_rpm\":"); jnum_(f, g->fan_rpm);
		fprintf(f, ",\"power_w\":"); jnum_(f, g->power); fprintf(f, ",\"power_limit_w\":"); jnum_(f, g->plimit);
		fprintf(f, ",\"clocks_mhz\":{\"graphics\":"); jnum_(f, g->gclk); fprintf(f, ",\"memory\":"); jnum_(f, g->mclk);
		fprintf(f, ",\"graphics_max\":"); jnum_(f, g->gclk_max); fprintf(f, ",\"memory_max\":"); jnum_(f, g->mclk_max);
		fprintf(f, "},\"pstate\":"); jnum_(f, g->pstate);
		fprintf(f, ",\"pcie\":{\"gen\":"); jnum_(f, g->gen); fprintf(f, ",\"width\":"); jnum_(f, g->width);
		fprintf(f, ",\"gen_max\":"); jnum_(f, g->gen_max); fprintf(f, ",\"width_max\":"); jnum_(f, g->width_max);
		fprintf(f, "},\"ecc\":"); jnum_(f, g->ecc); fprintf(f, ",\"ecc_errors\":"); jnum_(f, g->ecc_err);
		fprintf(f, ",\"mig_mode\":"); jnum_(f, g->mig);
		fprintf(f, ",\"throttle_mask\":"); if (g->throttle == ~0ULL) fputs("null", f); else fprintf(f, "%llu", g->throttle);
		fprintf(f, ",\"throttle\":"); jsn(f, th);
		fprintf(f, ",\"outputs\":"); jsn(f, g->outputs);
		fprintf(f, ",\"note\":"); jsn(f, g->note);
		fputs("}", f);
	}
	fprintf(f, "],\"processes\":[");
	for (int i = 0; i < s->np; i++) {
		const GProc *p = &s->p[i];
		fprintf(f, "%s{\"gpu\":%d,\"pid\":%d,\"name\":", i ? "," : "", p->gpu, p->pid);
		jsn(f, p->name);
		fprintf(f, ",\"user\":"); jsn(f, p->user);
		fprintf(f, ",\"type\":\"%s\",\"vram\":", p->type == 3 ? "compute+graphics" : p->type == 2 ? "graphics" : "compute");
		jl(f, p->vram);
		fprintf(f, ",\"container\":"); jsn(f, p->container);
		fprintf(f, ",\"container_kind\":"); jsn(f, p->ckind);
		fprintf(f, ",\"service\":"); jsn(f, p->service);
		fprintf(f, ",\"cmdline\":"); jsn(f, p->cmd);
		fputs("}", f);
	}
	fprintf(f, "],\"alerts\":[");
	for (int i = 0; i < al->n; i++) {
		fprintf(f, "%s{\"id\":\"%s\",\"severity\":\"%s\",\"gpu\":%d,\"title\":", i ? "," : "", al->a[i].id, al->a[i].sev == SEV_BAD ? "bad" : "warn", al->a[i].gpu);
		jsn(f, al->a[i].title);
		fprintf(f, ",\"detail\":"); jsn(f, al->a[i].detail);
		fputs("}", f);
	}
	fputs("]", f);
	if (m) {
		fprintf(f, ",\"models\":{\"loaded\":[");
		for (int i = 0; i < m->nl; i++) {
			const GLoaded *l = &m->l[i];
			fprintf(f, "%s{\"name\":", i ? "," : "");
			jsn(f, l->name);
			fprintf(f, ",\"source\":"); jsn(f, l->source);
			fprintf(f, ",\"confidence\":\"%s\",\"vram\":", l->conf == 0 ? "reported" : l->conf == 1 ? "cmdline" : "inferred");
			jl(f, l->vram);
			fprintf(f, ",\"size\":"); jl(f, l->size);
			fprintf(f, ",\"gpu\":"); if (l->gpu < 0) fputs("null", f); else fprintf(f, "%d", l->gpu);
			fprintf(f, ",\"context\":%d,\"pid\":%d,\"path\":", l->ctx, l->pid);
			jsn(f, l->path);
			fputs("}", f);
		}
		fprintf(f, "],\"installed\":[");
		for (int i = 0; i < m->ni; i++) {
			const GInst *n = &m->i[i];
			fprintf(f, "%s{\"name\":", i ? "," : "");
			jsn(f, n->name);
			fprintf(f, ",\"source\":"); jsn(f, n->source);
			fprintf(f, ",\"format\":"); jsn(f, n->format);
			fprintf(f, ",\"quant\":"); jsn(f, n->quant);
			fprintf(f, ",\"params\":"); jsn(f, n->params);
			fprintf(f, ",\"size\":"); jl(f, n->size);
			fprintf(f, ",\"fit\":\"%s\",\"loaded\":%s,\"path\":", n->fit == 0 ? "likely" : n->fit == 1 ? "multi_gpu" : n->fit == 2 ? "unlikely" : "unknown", n->loaded ? "true" : "false");
			jsn(f, n->path);
			fputs("}", f);
		}
		fputs("]}", f);
	}
	fputs("}\n", f);
}

/* ---------------------------------------------------------------- 其他輸出 */
static void print_procs(FILE *f, const Snap *s)
{
	fprintf(f, "%-4s %-8s %-16s %-10s %-10s %-14s %s\n", "GPU", "PID", _("名稱"), _("{欄位}使用者"), _("類型"), _("顯示記憶體"), _("容器／服務"));
	for (int i = 0; i < s->np; i++) {
		const GProc *p = &s->p[i];
		char v[24];
		gp_human(v, sizeof v, (double)p->vram);
		fprintf(f, "%-4d %-8d %-16.16s %-10.10s %-10s %-14s %s\n", p->gpu, p->pid, p->name, p->user, p->type == 3 ? _("運算＋圖形") : p->type == 2 ? _("圖形") : _("運算"), p->vram >= 0 ? v : "—", p->container[0] ? p->container : p->service);
	}
	if (!s->np) fprintf(f, "%s\n", _("沒有處理程序在使用顯卡"));
	if (s->procs_limited) fprintf(f, "%s\n", _("需要管理員權限才能看到全部處理程序"));
}

static void print_models(FILE *f, const ModelSet *m)
{
	fprintf(f, "%s\n", _("載入中："));
	for (int i = 0; i < m->nl; i++) {
		char v[24];
		gp_human(v, sizeof v, (double)m->l[i].vram);
		fprintf(f, "  %-36.36s %-18s %-12s %s\n", m->l[i].name, m->l[i].source, m->l[i].vram >= 0 ? v : "—", conf_name(m->l[i].conf));
	}
	if (!m->nl) fprintf(f, "  %s\n", _("沒有偵測到載入中的模型"));
	fprintf(f, "%s\n", _("已安裝："));
	for (int i = 0; i < m->ni; i++) {
		char v[24];
		gp_human(v, sizeof v, (double)m->i[i].size);
		fprintf(f, "  %-36.36s %-16s %-6.6s %-8s %-10s %s\n", m->i[i].name, m->i[i].source, m->i[i].quant, m->i[i].format, v, fit_name(m->i[i].fit));
	}
	if (!m->ni) fprintf(f, "  %s\n", _("沒有找到已安裝的模型"));
}

static void usage(void)
{
	printf("%s\n\n", _("pomelo-gpu — 顯卡監視（唯讀）"));
	puts("  pomelo-gpu                      GUI");
	puts("  pomelo-gpu --summary            summary");
	puts("  pomelo-gpu --json               JSON");
	puts("  pomelo-gpu --list               list GPUs");
	puts("  pomelo-gpu --gpu N              only GPU N (with --summary/--json)");
	puts("  pomelo-gpu --processes          processes using the GPUs");
	puts("  pomelo-gpu --models             loaded and installed AI models");
	puts("  pomelo-gpu --watch [sec]        refresh every N seconds");
	puts("  pomelo-gpu --brief              one line for Pomelo Doctor");
	puts("  pomelo-gpu --notify-check       check once and send desktop notifications (for the timer)");
	puts("  pomelo-gpu --csv FILE --duration SEC");
	puts("  pomelo-gpu --page overview|detail|processes|models|guide|settings");
	printf("\n%s\n", _("結束碼：0 正常、1 有警示、2 有問題、3 沒有顯卡"));
}

/* 定時檢查（systemd 使用者定時器，預設關閉）：有警示就送桌面通知；同一個警示 30 分鐘內一次（紀錄在 ~/.local/state/pomelo/gpu-notify.tsv） */
static int notify_run(Collector *c, const GpCfg *cfg)
{
	static Snap s;
	static AlertSet al;
	gp_collect_once(c, &s);
	gp_alerts(&s, cfg, &al);
	char path[PATH_MAX], dir[PATH_MAX];
	const char *st = getenv("XDG_STATE_HOME"), *h = getenv("HOME");
	if (st && *st) snprintf(path, sizeof path, "%s/pomelo/gpu-notify.tsv", st); else snprintf(path, sizeof path, "%s/.local/state/pomelo/gpu-notify.tsv", h ? h : "/tmp");
	snprintf(dir, sizeof dir, "%s", path);
	*strrchr(dir, '/') = 0;
	{ const char *av[] = { "mkdir", "-p", dir, NULL }; int stt; free(gp_run(av, 2000, &stt)); }
	char *old = gp_slurp(path, 65536, NULL);
	time_t now = time(NULL);
	FILE *f = fopen(path, "w");
	for (int i = 0; i < al.n; i++) {
		char key[48];
		snprintf(key, sizeof key, "%s/%d", al.a[i].id, al.a[i].gpu);
		long last = 0;
		if (old) { char *p = strstr(old, key); if (p && (p == old || p[-1] == '\n') && p[strlen(key)] == '\t') last = atol(p + strlen(key) + 1); }
		if (now - last >= 1800) {
			last = now;
			const char *av[] = { "notify-send", "-a", "pomelo-gpu", "-u", al.a[i].sev == SEV_BAD ? "critical" : "normal", al.a[i].title, al.a[i].detail, NULL };
			int stt;
			free(gp_run(av, 3000, &stt));
		}
		if (f) fprintf(f, "%s\t%ld\n", key, last);
	}
	if (f) fclose(f);
	free(old);
	return gp_exit_code(&s, &al);
}

int gp_cli(int argc, char **argv)
{
	setlocale(LC_CTYPE, "");
	int brief = 0, notify_check = 0, summary = 0, json = 0, list = 0, procs = 0, models = 0, watch = 0, duration = 0;
	double wsec = 1;
	const char *csv = NULL;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--summary")) summary = 1;
		else if (!strcmp(a, "--json")) json = 1;
		else if (!strcmp(a, "--brief")) brief = 1;
		else if (!strcmp(a, "--notify-check")) notify_check = 1;
		else if (!strcmp(a, "--list")) list = 1;
		else if (!strcmp(a, "--processes")) procs = 1;
		else if (!strcmp(a, "--models")) models = 1;
		else if (!strcmp(a, "--gpu") && i + 1 < argc) gp_opt_gpu = atoi(argv[++i]);
		else if (!strcmp(a, "--watch")) { watch = 1; if (i + 1 < argc && argv[i + 1][0] != '-') wsec = atof(argv[++i]); if (wsec < 0.5) wsec = 0.5; if (wsec > 60) wsec = 60; }
		else if (!strcmp(a, "--csv") && i + 1 < argc) csv = argv[++i];
		else if (!strcmp(a, "--duration") && i + 1 < argc) duration = atoi(argv[++i]);
		else if (!strcmp(a, "--page") && i + 1 < argc) gp_cpy(gp_opt_page, sizeof gp_opt_page, argv[++i]);
		else if (!strcmp(a, "--help") || !strcmp(a, "-h")) { usage(); return 0; }
		else if (!strcmp(a, "--version")) { puts("pomelo-gpu 0.42"); return 0; }
		else { fprintf(stderr, "pomelo-gpu: %s: %s\n", _("不認得的選項"), a); usage(); return 64; }
	}
	if (!(brief || notify_check || summary || json || list || procs || models || watch || csv)) return -1;
	GpCfg cfg;
	gp_cfg_load(&cfg);
	Collector *c = gp_collector_new();
	static Snap s;
	static ModelSet ms;
	static AlertSet al;
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	if (brief) {                      /* 給主機醫生用的一行：n=顯卡數 vram=最高的顯示記憶體使用率 util=最高的 GPU 使用率 temp=最高溫度 thr=1 過熱 2 功耗 3 兩者 name=最忙那張（空白換成底線） */
		gp_collect_fast(c, 1);
		gp_collect_once(c, &s);
		double vm = -1, ut = -1, tp = -1;
		int thr = 0, worst = -1;
		for (int i = 0; i < s.n; i++) {
			const Gpu *g = &s.g[i];
			if (g->status != GS_OK) continue;
			double v = g->vtotal > 0 && g->vused >= 0 ? 100.0 * (double)g->vused / (double)g->vtotal : -1;
			if (v > vm) { vm = v; worst = i; }
			if (g->util > ut) ut = g->util;
			if (g->temp > tp) tp = g->temp;
			if (gp_throttle_is(g->throttle, 0)) thr |= 1;
			if (gp_throttle_is(g->throttle, 1)) thr |= 2;
		}
		char nm[80] = "";
		if (worst >= 0) { snprintf(nm, sizeof nm, "%s", s.g[worst].name); for (char *p = nm; *p; p++) if (*p == ' ') *p = '_'; }
		printf("n=%d vram=%.1f util=%.0f temp=%.0f thr=%d name=%s\n", s.n, vm, ut, tp, thr, nm);
		gp_collector_free(c);
		return 0;
	}
	if (notify_check) return notify_run(c, &cfg);
	if (csv) {
		FILE *f = strcmp(csv, "-") ? fopen(csv, "w") : stdout;
		if (!f) { perror(csv); return 1; }
		fprintf(f, "time,gpu,name,util_percent,mem_util_percent,vram_used_bytes,vram_total_bytes,temp_c,power_w,gfx_clock_mhz,mem_clock_mhz,fan_percent\n");
		for (int t = 0; t < (duration > 0 ? duration : 10) && !stop_flag; t++) {
			gp_collect_once(c, &s);
			for (int i = 0; i < s.n; i++) {
				const Gpu *g = &s.g[i];
				fprintf(f, "%ld,%d,", (long)time(NULL), i);
				gp_jesc(f, g->name);
				fprintf(f, ",%.0f,%.0f,%lld,%lld,%.0f,%.1f,%.0f,%.0f,%.0f\n", g->util, g->mutil, g->vused, g->vtotal, g->temp, g->power, g->gclk, g->mclk, g->fan);
			}
			if (t + 1 < duration) sleep(1);
		}
		if (f != stdout) fclose(f);
		gp_collector_free(c);
		return 0;
	}
	int rc = 0;
	do {
		gp_collect_once(c, &s);
		gp_alerts(&s, &cfg, &al);
		rc = gp_exit_code(&s, &al);
		if (procs || json || summary || models || watch) gp_container_names();
		if (models || json || summary || watch) { gp_models_detect(&s, &cfg, &ms); gp_models_installed(&s, &cfg, &ms); }
		if (watch && isatty(1)) fputs("\033[2J\033[H", stdout);
		if (json) gp_json_out(stdout, &s, &al, &ms);
		else if (list) for (int i = 0; i < s.n; i++) printf("%d\t%s\t%s\t%s\t%s\n", i, s.g[i].name, gp_vendor_name(s.g[i].vendor), s.g[i].driver, s.g[i].pci);
		else if (procs) print_procs(stdout, &s);
		else if (models && !summary) print_models(stdout, &ms);
		else gp_summary(stdout, &s, &al, &ms);
		if (models && summary) print_models(stdout, &ms);
		fflush(stdout);
		if (watch && !stop_flag) { struct timespec ts = { (time_t)wsec, (long)((wsec - (int)wsec) * 1e9) }; nanosleep(&ts, NULL); }
	} while (watch && !stop_flag);
	gp_collector_free(c);
	return rc;
}
