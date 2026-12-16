/* SPDX-License-Identifier: GPL-3.0-or-later */
/* alerts.c — 警示規則表（資料驅動）：新增一種警示 = 在 RULES 加一列。
 * 每列：代碼、檢查的量、門檻（設定值）、嚴重度、標題、為什麼重要、建議做法、細節的格式。 */
#include "gpu.h"

enum { R_TEMP, R_VRAM, R_THERM, R_POWER, R_FAN0, R_ECC, R_PCIE, R_NODRV, R_NOUVEAU, R_COMM, R_LOST };
enum { K_NONE, K_TEMP_WARN, K_TEMP_CRIT, K_MEM_WARN, K_MEM_CRIT };

typedef struct {
	const char *id;
	int metric, key, sev;
	const char *title, *fmt, *why, *fix;
} Rule;

static const Rule RULES[] = {
	{ "temp_crit", R_TEMP, K_TEMP_CRIT, SEV_BAD, N_("溫度過高"), N_("目前 %.0f °C，已達 %d °C 以上"),
	  N_("顯卡太熱會自動降速，嚴重時會當機，長期高溫也會縮短壽命。"),
	  N_("先降低負載（結束不需要的運算程式）。清理機殼與風扇的灰塵、確認風扇有轉、機殼通風良好；筆電請墊高散熱。") },
	{ "temp_warn", R_TEMP, K_TEMP_WARN, SEV_WARN, N_("溫度偏高"), N_("目前 %.0f °C，超過 %d °C"),
	  N_("溫度偏高時顯卡可能開始降速，效能會變差。"),
	  N_("檢查機殼風流與風扇、清理灰塵；長時間滿載的工作可以考慮限制功耗或增加散熱。") },
	{ "vram_crit", R_VRAM, K_MEM_CRIT, SEV_BAD, N_("顯示記憶體快要用完"), N_("已使用 %.0f%%，超過 %d%%"),
	  N_("顯示記憶體用完時，程式會出現「out of memory」錯誤或被迫結束，也可能讓畫面卡住。"),
	  N_("到「處理程序」頁找出佔用最多的程式並結束它；或到「AI 模型」頁卸載不需要的模型；改用較小的模型或較低的解析度、批次大小。") },
	{ "vram_warn", R_VRAM, K_MEM_WARN, SEV_WARN, N_("顯示記憶體用量偏高"), N_("已使用 %.0f%%，超過 %d%%"),
	  N_("再多載入一個模型或開一個大型工作就可能放不下。"),
	  N_("留意是哪些程式與模型佔用（「處理程序」與「AI 模型」頁），不需要的先關閉。") },
	{ "throttle_thermal", R_THERM, K_NONE, SEV_WARN, N_("因過熱而降速"), N_("驅動回報：%s"),
	  N_("顯卡為了降溫自動降低時脈，運算與遊戲效能會明顯下降。"),
	  N_("改善散熱（清灰、風扇、通風）；如果長期如此，考慮調整風扇曲線或降低功耗上限（本工具只讀取，不會替你調整）。") },
	{ "throttle_power", R_POWER, K_NONE, SEV_WARN, N_("因功耗上限而降速"), N_("驅動回報：%s"),
	  N_("功耗達到上限，時脈被壓住；滿載運算時這是常見狀況，但若不是預期的就要留意電源與設定。"),
	  N_("確認電源供應器與電源線接好；若不是刻意限制，可用 NVIDIA 官方工具檢查功耗上限設定（本工具不會更改）。") },
	{ "fan_stop", R_FAN0, K_NONE, SEV_BAD, N_("風扇沒有轉但溫度偏高"), N_("風扇 0 RPM，溫度 %.0f °C"),
	  N_("風扇停轉又很熱，顯卡可能很快過熱。"),
	  N_("確認風扇沒有被卡住、接頭沒鬆脫；若是風扇故障請盡快停止高負載並維修或更換。") },
	{ "ecc", R_ECC, K_NONE, SEV_WARN, N_("顯示記憶體有 ECC 錯誤"), N_("累計無法修正的錯誤：%.0f 次"),
	  N_("ECC 錯誤代表顯示記憶體可能有問題，運算結果可能不可靠。"),
	  N_("重新啟動後觀察是否持續增加；持續增加請聯絡供應商做硬體檢測或更換。") },
	{ "pcie_width", R_PCIE, K_NONE, SEV_WARN, N_("PCIe 寬度降低"), N_("目前 x%.0f，最大 x%d"),
	  N_("PCIe 頻寬變小會拖慢資料搬運，常見原因是顯卡沒插緊或插槽問題。"),
	  N_("關機後重新插拔顯卡、確認插在 CPU 直連的插槽；仍然如此請查看主機板手冊。") },
	{ "nodrv", R_NODRV, K_NONE, SEV_BAD, N_("有 NVIDIA 顯卡但沒有載入驅動"), N_("%s"),
	  N_("沒有驅動就無法使用顯卡做運算與完整的 3D 加速，也看不到使用率與溫度。"),
	  N_("到「驅動說明」頁看各發行版的官方安裝方式（NVIDIA 專有驅動不是自由軟體，是否安裝由你決定）。") },
	{ "nouveau", R_NOUVEAU, K_NONE, SEV_WARN, N_("目前使用開源 nouveau 驅動"), N_("%s"),
	  N_("nouveau 無法顯示完整的用量資訊，效能也比較低，也不能跑 CUDA。"),
	  N_("需要完整功能時，到「驅動說明」頁看如何安裝 NVIDIA 官方驅動（專有軟體，自行決定）。") },
	{ "comm", R_COMM, K_NONE, SEV_BAD, N_("無法與 NVIDIA 驅動通訊"), N_("%s"),
	  N_("驅動沒有正常運作，顯卡的用量與狀態都讀不到，運算程式也跑不起來。"),
	  N_("常見原因：核心更新後驅動模組沒重建、Secure Boot 擋住未簽署的模組、驅動與函式庫版本不一致（升級後要重新開機）。到「驅動說明」頁看檢查指令。") },
	{ "lost", R_LOST, K_NONE, SEV_BAD, N_("顯卡失去連線"), N_("%s"),
	  N_("顯卡從系統掉了（GPU has fallen off the bus），通常是硬體或供電問題。"),
	  N_("重新開機；仍然發生請檢查電源線、插槽與散熱，並查看 dmesg 是否有 Xid 錯誤。") },
};

int gp_alert_rules(void) { return (int)LEN_(RULES); }
const char *gp_rule_id(int i) { return RULES[i].id; }
const char *gp_rule_name(const char *id) { for (size_t i = 0; i < LEN_(RULES); i++) if (!strcmp(RULES[i].id, id)) return gp_tr(RULES[i].title); return id; }
const char *gp_rule_why(const char *id) { for (size_t i = 0; i < LEN_(RULES); i++) if (!strcmp(RULES[i].id, id)) return gp_tr(RULES[i].why); return ""; }
const char *gp_rule_fix(const char *id) { for (size_t i = 0; i < LEN_(RULES); i++) if (!strcmp(RULES[i].id, id)) return gp_tr(RULES[i].fix); return ""; }

static int off(const GpCfg *c, const char *id)
{
	size_t l = strlen(id);
	for (const char *p = c->off; *p && (p = strstr(p, id)); p += l) if ((p == c->off || p[-1] == ',') && (p[l] == ',' || !p[l])) return 1;
	return 0;
}

static int thr(const GpCfg *c, int key)
{
	switch (key) { case K_TEMP_WARN: return c->temp_warn; case K_TEMP_CRIT: return c->temp_crit; case K_MEM_WARN: return c->mem_warn; case K_MEM_CRIT: return c->mem_crit; }
	return 0;
}

/* 回傳 1 = 條件成立；*v 是要放進細節的數值，str 是文字型細節 */
static int test(const Rule *r, const Snap *s, const Gpu *g, const GpCfg *c, double *v, char *str, size_t sn)
{
	str[0] = 0;
	*v = 0;
	switch (r->metric) {
	case R_TEMP: if (g->temp < 0) return 0; *v = g->temp; return g->temp >= thr(c, r->key);
	case R_VRAM: if (g->vtotal <= 0 || g->vused < 0) return 0; *v = 100.0 * (double)g->vused / (double)g->vtotal; return *v >= thr(c, r->key);
	case R_THERM: if (!gp_throttle_is(g->throttle, 0)) return 0; gp_throttle_text(g->throttle, str, sn); return 1;
	case R_POWER: if (!gp_throttle_is(g->throttle, 1)) return 0; gp_throttle_text(g->throttle, str, sn); return 1;
	case R_FAN0: if (g->status != GS_OK) return 0; if (!((g->fan == 0 && g->fan_rpm <= 0) || (g->fan_rpm == 0 && g->fan <= 0)) ) return 0; *v = g->temp; return g->temp >= 70;
	case R_ECC: if (g->ecc != 1 || g->ecc_err <= 0) return 0; *v = g->ecc_err; return 1;
	case R_PCIE: if (g->width <= 0 || g->width_max <= 0) return 0; *v = g->width; return g->width < g->width_max;
	case R_NODRV: if (g->status != GS_NODRV || g->vendor != GV_NVIDIA || !strcmp(g->note, "nouveau")) return 0; snprintf(str, sn, _("偵測到 %s，但沒有載入 NVIDIA 驅動"), g->name); return 1;
	case R_NOUVEAU: if (g->vendor != GV_NVIDIA || strcmp(g->note, "nouveau")) return 0; snprintf(str, sn, _("%s 使用 nouveau"), g->name); return 1;
	case R_COMM: if (g->status != GS_COMM) return 0; gp_cpy(str, sn, s->err[0] ? s->err : _("nvidia-smi 無法與驅動通訊")); return 1;
	case R_LOST: if (g->status != GS_LOST) return 0; snprintf(str, sn, "%s", g->name); return 1;
	}
	return 0;
}

void gp_alerts(const Snap *s, const GpCfg *c, AlertSet *out)
{
	memset(out, 0, sizeof *out);
	for (int gi = 0; gi < s->n; gi++) {
		const Gpu *g = &s->g[gi];
		int fired[16] = { 0 };
		for (size_t i = 0; i < LEN_(RULES); i++) {
			const Rule *r = &RULES[i];
			if (off(c, r->id) || fired[r->metric] || out->n >= 64) continue;
			double v;
			char str[200];
			if (!test(r, s, g, c, &v, str, sizeof str)) continue;
			fired[r->metric] = 1;                  /* 重的先列（表中 crit 在 warn 之前），同一個量只報一次 */
			GAlert *a = &out->a[out->n++];
			a->id = r->id; a->sev = r->sev; a->gpu = g->idx; a->why = r->why; a->fix = r->fix;
			snprintf(a->title, sizeof a->title, "%s", gp_tr(r->title));
			const char *fmt = gp_tr(r->fmt);
			a->detail[0] = 0;
			if (str[0]) snprintf(a->detail, sizeof a->detail, fmt, str);
			else if (r->metric == R_PCIE) snprintf(a->detail, sizeof a->detail, fmt, v, g->width_max);
			else snprintf(a->detail, sizeof a->detail, fmt, v, thr(c, r->key));
			if (r->sev > out->sev) out->sev = r->sev;
		}
	}
	/* 有 nvidia-smi 但無法通訊，而且根本沒有 NVIDIA 顯示卡（例如殘留的驅動套件）：只提醒，不算嚴重 */
	if (s->smi_fail && !s->have_nvidia_card && !off(c, "comm") && out->n < 64) {
		GAlert *a = &out->a[out->n++];
		a->id = "comm"; a->sev = SEV_WARN; a->gpu = -1; a->why = RULES[11].why; a->fix = RULES[11].fix;
		snprintf(a->title, sizeof a->title, "%s", _("nvidia-smi 無法與驅動通訊"));
		snprintf(a->detail, sizeof a->detail, "%s　%s", s->err, _("（沒有偵測到 NVIDIA 顯示卡，可能只是殘留的驅動套件）"));
		if (out->sev < SEV_WARN) out->sev = SEV_WARN;
	}
}

void gp_headline(const Snap *s, const AlertSet *a, char *out, size_t n)
{
	if (s->n == 0) { gp_cpy(out, n, _("沒有偵測到顯示卡")); return; }
	if (a->n == 0) { snprintf(out, n, _("%d 張顯卡運作正常"), s->n); return; }
	const GAlert *top = NULL;
	for (int i = 0; i < a->n; i++) if (!top || a->a[i].sev > top->sev) top = &a->a[i];
	char one[300];
	if (s->n > 1 && top->gpu >= 0) snprintf(one, sizeof one, _("%s（GPU %d）"), top->title, top->gpu); else gp_cpy(one, sizeof one, top->title);
	snprintf(out, n, top->sev == SEV_BAD ? _("有問題：%s") : _("有注意事項：%s"), one);
}
