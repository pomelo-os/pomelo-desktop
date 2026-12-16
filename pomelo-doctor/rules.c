/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rules.c — 「為什麼變慢」的診斷規則表
 *
 * 一條規則一列：id、基本與加重的嚴重度、基本可信度、判斷函式、中文標題與建議（printf 位置參數：%1$s 名稱、%2$.0f 與 %3$.0f 兩個數字）、修正動作。
 * 判斷函式只看 DrSnap（不碰系統），回傳 0＝不成立、1＝成立、2＝嚴重（用加重的嚴重度），並填證據；所以可以用合成的快照單元測試。
 * 要新增規則：寫一個 eval 函式，在 RULES 加一列。修正動作一律要使用者確認，絕不自動執行。 */
#include "doctor.h"
#include <ctype.h>

typedef struct {
	const char *s;           /* %1$s */
	double n1, n2;           /* %2$ %3$ */
	char evidence[480];
	char fix_arg[256];
	char baseline[160];
	int conf_adj;
} Ev;

typedef struct {
	const char *id;
	int sev, sev_hi;
	int conf;
	int (*eval)(const DrSnap *s, Ev *ev);
	const char *title, *advice;
	const char *fix, *fix_label;
} Rule;

static void evf(Ev *e, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void evf(Ev *e, const char *fmt, ...)
{
	size_t l = strlen(e->evidence);
	if (l && l + 2 < sizeof e->evidence) e->evidence[l++] = '\n';
	e->evidence[l] = 0;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(e->evidence + l, sizeof e->evidence - l, fmt, ap);
	va_end(ap);
}

static void list_procs(Ev *e, const DrProc *p, int n, int kind)
{
	for (int i = 0; i < n && i < 3; i++) {
		if (kind == 0) evf(e, _("%s：處理器 %.0f%%（編號 %d）"), p[i].comm, p[i].cpu, p[i].pid);
		else if (kind == 1) evf(e, _("%s：記憶體 %.0f MB（編號 %d）"), p[i].comm, p[i].rss_mb, p[i].pid);
		else evf(e, _("%s：磁碟讀寫 %.1f MB/秒（編號 %d）"), p[i].comm, p[i].io_mb, p[i].pid);
	}
}

/* ---- 判斷函式 ---- */

static int r_cpu_hog(const DrSnap *s, Ev *e)
{
	if (!s->ncpu_p) return 0;
	const DrProc *t = &s->top_cpu[0];
	if (t->cpu < 80) return 0;
	e->s = t->comm; e->n1 = t->cpu; e->n2 = s->cpu_busy;
	evf(e, _("整台電腦的處理器使用率 %.0f%%（%d 核心），負載 %.1f"), s->cpu_busy, s->ncpu, s->load1);
	list_procs(e, s->top_cpu, s->ncpu_p, 0);
	snprintf(e->fix_arg, sizeof e->fix_arg, "%d:%s", t->pid, t->comm);
	if (s->psi_cpu >= 0) evf(e, _("處理器壓力（PSI）：%.1f%%"), s->psi_cpu);
	return t->cpu >= 150 || s->cpu_busy >= 85 ? 2 : 1;
}

static int r_load_high(const DrSnap *s, Ev *e)
{
	double per = s->load1 / s->ncpu;
	if (per < 1.5) return 0;
	if (s->ncpu_p && s->top_cpu[0].cpu >= 80) return 0;   /* 已經有單一行程的解釋 */
	e->n1 = s->load1; e->n2 = s->ncpu;
	evf(e, _("負載 %.1f／%.1f／%.1f（1／5／15 分鐘），%d 個核心"), s->load1, s->load5, s->load15, s->ncpu);
	evf(e, _("處理器使用率 %.0f%%，I/O 等待 %.0f%%"), s->cpu_busy, s->iowait);
	if (s->base_load > 0) snprintf(e->baseline, sizeof e->baseline, _("平常每核心負載約 %.2f，現在是 %.2f"), s->base_load, per);
	return per >= 3 ? 2 : 1;
}

static int r_mem_low(const DrSnap *s, Ev *e)
{
	if (s->mem_total <= 0) return 0;
	double pct = 100.0 * s->mem_avail / s->mem_total;
	if (pct >= 10) return 0;
	e->n1 = pct; e->n2 = s->mem_avail;
	evf(e, _("可用 %.0f MB／共 %.0f MB（%.0f%%）"), s->mem_avail, s->mem_total, pct);
	list_procs(e, s->top_mem, s->nmem_p, 1);
	if (s->psi_mem >= 0) evf(e, _("記憶體壓力（PSI）：%.1f%%"), s->psi_mem);
	if (s->base_mem_avail > 0) snprintf(e->baseline, sizeof e->baseline, _("平常可用約 %.0f%%，現在只有 %.0f%%"), s->base_mem_avail, pct);
	if (s->nmem_p) snprintf(e->fix_arg, sizeof e->fix_arg, "%d:%s", s->top_mem[0].pid, s->top_mem[0].comm);
	e->s = s->nmem_p ? s->top_mem[0].comm : "";
	return pct < 5 ? 2 : 1;
}

static int r_mem_hog(const DrSnap *s, Ev *e)
{
	if (!s->nmem_p || s->mem_total <= 0) return 0;
	const DrProc *t = &s->top_mem[0];
	double share = 100.0 * t->rss_mb / s->mem_total;
	if (share < 35) return 0;
	if (100.0 * s->mem_avail / s->mem_total >= 10 && share < 55) return 0;   /* 記憶體還夠，只是它大 */
	e->s = t->comm; e->n1 = t->rss_mb; e->n2 = share;
	list_procs(e, s->top_mem, s->nmem_p, 1);
	snprintf(e->fix_arg, sizeof e->fix_arg, "%d:%s", t->pid, t->comm);
	return share >= 60 ? 2 : 1;
}

static int r_swap_heavy(const DrSnap *s, Ev *e)
{
	if (s->swap_total <= 0) return 0;
	double pct = 100.0 * s->swap_used / s->swap_total;
	if (pct < 30 || s->swap_io < 50) return 0;
	e->n1 = pct; e->n2 = s->swap_io;
	evf(e, _("交換空間用了 %.0f MB／%.0f MB（%.0f%%）"), s->swap_used, s->swap_total, pct);
	evf(e, _("每秒換進換出 %.0f 頁"), s->swap_io);
	if (s->base_swap >= 0) snprintf(e->baseline, sizeof e->baseline, _("平常交換空間約用 %.0f%%"), s->base_swap);
	return s->swap_io >= 200 ? 2 : 1;
}

static int r_swap_used(const DrSnap *s, Ev *e)
{
	if (s->swap_total <= 0) return 0;
	double pct = 100.0 * s->swap_used / s->swap_total;
	if (pct < 60 || s->swap_io >= 50) return 0;
	e->n1 = pct;
	evf(e, _("交換空間用了 %.0f MB／%.0f MB（%.0f%%）"), s->swap_used, s->swap_total, pct);
	evf(e, "%s", _("目前沒有在大量換進換出"));
	if (s->base_swap >= 0) snprintf(e->baseline, sizeof e->baseline, _("平常交換空間約用 %.0f%%"), s->base_swap);
	return 1;
}

static int r_io_wait(const DrSnap *s, Ev *e)
{
	if (s->iowait < 20 && !(s->psi_io >= 25)) return 0;
	e->n1 = s->iowait; e->n2 = s->psi_io;
	evf(e, _("I/O 等待 %.0f%%（處理器閒著等硬碟的時間）"), s->iowait);
	if (s->psi_io >= 0) evf(e, _("磁碟壓力（PSI）：%.1f%%"), s->psi_io);
	list_procs(e, s->top_io, s->nio_p, 2);
	if (!s->nio_p) evf(e, "%s", _("（看不到別的使用者的行程讀寫量；需要管理員權限才看得到）"));
	if (s->nio_p) { e->s = s->top_io[0].comm; snprintf(e->fix_arg, sizeof e->fix_arg, "%d:%s", s->top_io[0].pid, s->top_io[0].comm); }
	return s->iowait >= 40 ? 2 : 1;
}

static int r_disk_full(const DrSnap *s, Ev *e)
{
	int worst = -1;
	double wp = 101;
	for (int i = 0; i < s->nmnt; i++) {
		if (s->mnt[i].total <= 0) continue;
		double pct = 100.0 * s->mnt[i].avail / s->mnt[i].total;
		if (pct < 10) evf(e, _("%s：只剩 %.0f%%（%.1f GB）"), s->mnt[i].path, pct, s->mnt[i].avail / 1073741824.0);
		if (pct < wp) { wp = pct; worst = i; }
	}
	if (worst < 0 || wp >= 10) return 0;
	e->s = s->mnt[worst].path; e->n1 = wp; e->n2 = s->mnt[worst].avail / 1073741824.0;
	return wp < 5 ? 2 : 1;
}

static int r_inode_full(const DrSnap *s, Ev *e)
{
	int hit = 0;
	for (int i = 0; i < s->nmnt; i++) if (s->mnt[i].inode_pct >= 90) { evf(e, _("%s：檔案數量用了 %.0f%%"), s->mnt[i].path, s->mnt[i].inode_pct); e->s = s->mnt[i].path; e->n1 = s->mnt[i].inode_pct; hit = 1; }
	return hit ? 2 : 0;
}

static int r_thermal(const DrSnap *s, Ev *e)
{
	if (s->temp < 0) return 0;
	/* 降速＝電腦在忙（處理器 40% 以上），最快的核心卻跑不到最高速度的 65%；閒置時頻率低是正常的 */
	int slow = s->freq_ratio >= 0 && s->freq_ratio < 0.65 && s->cpu_busy >= 40;
	if (s->temp < 88 && !(s->temp >= 80 && slow)) return 0;
	e->n1 = s->temp; e->n2 = s->freq_ratio >= 0 ? s->freq_ratio * 100 : 0;
	evf(e, _("最高溫度 %.0f °C"), s->temp);
	if (s->freq_ratio >= 0) evf(e, _("處理器現在的速度只有最高速度的 %.0f%%"), s->freq_ratio * 100);
	if (s->throttle > 0 && s->temp >= 80) evf(e, _("核心記錄過 %ld 次因為過熱而降速（開機以來累計）"), s->throttle);
	return s->temp >= 95 || slow ? 2 : 1;
}

/* 顯卡（資料來自 pomelo-gpu --brief；沒有顯卡資料時 gpu_* 都是 -1，這三條都不成立） */
static int r_gpu_mem(const DrSnap *s, Ev *e)
{
	if (s->gpu_vram < 90) return 0;
	e->s = s->gpu_name; e->n1 = s->gpu_vram; e->n2 = s->gpu_util;
	evf(e, _("%s：顯示記憶體已用 %.0f%%"), s->gpu_name, s->gpu_vram);
	return s->gpu_vram >= 97 ? 2 : 1;
}

static int r_gpu_busy(const DrSnap *s, Ev *e)
{
	if (s->gpu_util < 98) return 0;
	e->s = s->gpu_name; e->n1 = s->gpu_util; e->n2 = s->gpu_temp;
	evf(e, _("%s：GPU 使用率 %.0f%%"), s->gpu_name, s->gpu_util);
	if (s->gpu_temp >= 0) evf(e, _("顯卡溫度 %.0f °C"), s->gpu_temp);
	return s->gpu_vram >= 90 ? 2 : 1;
}

static int r_gpu_throttle(const DrSnap *s, Ev *e)
{
	if (s->gpu_thr <= 0) return 0;
	e->s = s->gpu_name; e->n1 = s->gpu_temp; e->n2 = s->gpu_util;
	evf(e, _("%s：驅動回報因為%s而降速"), s->gpu_name, s->gpu_thr & 1 ? _("過熱") : _("功耗上限"));
	if (s->gpu_temp >= 0) evf(e, _("顯卡溫度 %.0f °C"), s->gpu_temp);
	return s->gpu_thr & 1 ? 2 : 1;
}

static int r_bg_scan(const DrSnap *s, Ev *e)
{
	int hit = 0;
	for (int i = 0; i < s->nbg; i++) if (s->bgkind[i] == 's') { if (!hit) e->s = s->bg[i]; evf(e, _("%s 正在執行"), s->bg[i]); hit = 1; }
	if (!hit) return 0;
	for (int i = 0; i < s->ncpu_p; i++) if (!strncmp(s->top_cpu[i].comm, "clam", 4)) { e->n1 = s->top_cpu[i].cpu; evf(e, _("它用了 %.0f%% 的處理器"), s->top_cpu[i].cpu); snprintf(e->fix_arg, sizeof e->fix_arg, "%d:%s", s->top_cpu[i].pid, s->top_cpu[i].comm); }
	return 1;
}

static int r_bg_update(const DrSnap *s, Ev *e)
{
	int hit = 0;
	for (int i = 0; i < s->nbg; i++) if (s->bgkind[i] == 'u') { if (!hit) e->s = s->bg[i]; evf(e, _("%s 正在執行"), s->bg[i]); hit = 1; }
	return hit;
}

static int r_bg_index(const DrSnap *s, Ev *e)
{
	int hit = 0;
	for (int i = 0; i < s->nbg; i++) if (s->bgkind[i] == 'i') { if (!hit) e->s = s->bg[i]; evf(e, _("%s 正在執行"), s->bg[i]); hit = 1; }
	return hit;
}

static int r_svc_restart(const DrSnap *s, Ev *e)
{
	int hit = 0;
	for (int i = 0; i < s->nsvc; i++) if (s->svc[i].restarting) { if (!hit) { e->s = s->svc[i].unit; snprintf(e->fix_arg, sizeof e->fix_arg, "%s", s->svc[i].unit); } evf(e, _("%s 一直在重新啟動"), s->svc[i].unit); hit = 1; }
	return hit ? 2 : 0;
}

static int r_svc_failed(const DrSnap *s, Ev *e)
{
	int hit = 0;
	for (int i = 0; i < s->nsvc; i++) if (!s->svc[i].restarting) { if (!hit) { e->s = s->svc[i].unit; snprintf(e->fix_arg, sizeof e->fix_arg, "%s", s->svc[i].unit); } evf(e, _("%s 已經失敗"), s->svc[i].unit); hit++; }
	e->n1 = hit;
	return hit;
}

static int r_net_stuck(const DrSnap *s, Ev *e)
{
	if (s->syn_sent < 8 && s->close_wait < 50) return 0;
	e->n1 = s->syn_sent; e->n2 = s->close_wait;
	if (s->syn_sent >= 8) evf(e, _("%d 條連線卡在「正在連線」"), s->syn_sent);
	if (s->close_wait >= 50) evf(e, _("%d 條連線對方已經關閉、本機的程式卻沒有收尾（CLOSE_WAIT）"), s->close_wait);
	return s->syn_sent >= 30 || s->close_wait >= 200 ? 2 : 1;
}

static int r_journal(const DrSnap *s, Ev *e)
{
	if (s->journal_mb < 2048) return 0;
	e->n1 = s->journal_mb / 1024;
	evf(e, _("日誌佔用 %.1f GB"), s->journal_mb / 1024);
	return s->journal_mb >= 4096 ? 2 : 1;
}

static int r_reboot(const DrSnap *s, Ev *e)
{
	if (!s->reboot_required) return 0;
	evf(e, "%s", _("系統更新之後還沒有重新開機"));
	evf(e, _("已經連續開機 %.0f 天"), s->uptime_s / 86400.0);
	e->n1 = s->uptime_s / 86400.0;
	return 1;
}

static int r_uptime(const DrSnap *s, Ev *e)
{
	if (s->uptime_s < 30 * 86400.0 || s->mem_total <= 0 || 100.0 * s->mem_avail / s->mem_total >= 25) return 0;
	e->n1 = s->uptime_s / 86400.0;
	evf(e, _("已經連續開機 %.0f 天，可用記憶體 %.0f%%"), s->uptime_s / 86400.0, 100.0 * s->mem_avail / s->mem_total);
	return 1;
}

/* 標題範本的位置參數：%1$s、%2$.0f／%2$.1f、%3$.0f／%3$.1f、%%（FORTIFY 不允許略過某個位置，所以自己展開） */
static void fmt_tpl(char *out, size_t n, const char *t, const char *s, double n1, double n2)
{
	size_t o = 0;
	for (; *t && o + 2 < n; t++) {
		if (*t != '%') { out[o++] = *t; continue; }
		if (t[1] == '%') { out[o++] = '%'; t++; continue; }
		int pos = t[1] - '0';
		if (pos < 1 || pos > 3 || t[2] != '$') { out[o++] = *t; continue; }
		const char *q = t + 3;
		if (*q == 's') { o += snprintf(out + o, n - o, "%s", s); t = q; }
		else if (*q == '.' && isdigit((unsigned char)q[1]) && q[2] == 'f') { o += snprintf(out + o, n - o, "%.*f", q[1] - '0', pos == 2 ? n1 : n2); t = q + 2; }
		else out[o++] = *t;
	}
	out[o] = 0;
}

static const Rule RULES[] = {
	{ "cpu.hog", DR_SEV_MED, DR_SEV_HIGH, 90, r_cpu_hog, N_("「%1$s」佔用了大量處理器（%2$.0f%%）"),
	  N_("它正在拖慢整台電腦。如果不是你想讓它跑的工作，可以結束它；要等它做完的話就先放著。"), "kill", N_("結束「%1$s」") },
	{ "cpu.load", DR_SEV_LOW, DR_SEV_MED, 60, r_load_high, N_("系統負載偏高（%2$.1f，只有 %3$.0f 個核心）"),
	  N_("同時在等處理器的工作太多，沒有單一行程特別突出。看看活動監視器裡是哪些程式在忙。"), "open", N_("打開活動監視器") },
	{ "mem.low", DR_SEV_MED, DR_SEV_HIGH, 88, r_mem_low, N_("記憶體快用完了（可用只剩 %2$.0f%%）"),
	  N_("記憶體不夠時系統會把資料搬到硬碟（交換），所有東西都會變慢。關掉不用的程式，或找出吃記憶體的程式。"), "open", N_("打開活動監視器") },
	{ "mem.hog", DR_SEV_LOW, DR_SEV_MED, 75, r_mem_hog, N_("「%1$s」佔了 %2$.0f MB 記憶體（約 %3$.0f%%）"),
	  N_("單一程式吃掉大部分記憶體，可能是記憶體洩漏或開了太多分頁。重新啟動這個程式通常會改善。"), "kill", N_("結束「%1$s」") },
	{ "swap.heavy", DR_SEV_MED, DR_SEV_HIGH, 88, r_swap_heavy, N_("正在大量換進換出交換空間（已用 %2$.0f%%）"),
	  N_("實體記憶體不夠，系統一直在記憶體與硬碟之間搬資料，這是最常見的「突然很卡」原因之一。"), "open", N_("打開活動監視器") },
	{ "swap.used", DR_SEV_LOW, DR_SEV_LOW, 40, r_swap_used, N_("交換空間用掉 %2$.0f%%（目前沒有在大量搬動）"),
	  N_("以前記憶體吃緊時留下的資料還在交換空間裡，現在不一定會拖慢。要清掉可以重新開機，或之後記憶體又吃緊時再注意。"), "", "" },
	{ "io.wait", DR_SEV_MED, DR_SEV_HIGH, 85, r_io_wait, N_("硬碟忙不過來（I/O 等待 %2$.0f%%）"),
	  N_("處理器有很多時間在等硬碟，所有要讀寫檔案的動作都會變慢。看看是不是在複製大量檔案、掃描、備份或更新。"), "open", N_("打開活動監視器") },
	{ "disk.full", DR_SEV_MED, DR_SEV_HIGH, 80, r_disk_full, N_("磁碟快滿了：%1$s 只剩 %2$.0f%%"),
	  N_("磁碟太滿時系統寫不進暫存檔，程式會變慢甚至當掉。清理不用的檔案、舊的日誌與套件快取。"), "open", N_("清理磁碟空間") },
	{ "disk.inode", DR_SEV_HIGH, DR_SEV_HIGH, 85, r_inode_full, N_("%1$s 的檔案數量快用完了（%2$.0f%%）"),
	  N_("即使還有空間，檔案數量到上限就不能再建新檔案。找出放了大量小檔案的資料夾（暫存、快取、郵件）清掉。"), "open", N_("清理磁碟空間") },
	{ "thermal", DR_SEV_LOW, DR_SEV_HIGH, 82, r_thermal, N_("溫度太高（%2$.0f °C），處理器可能降速了"),
	  N_("過熱時處理器會自動降速保護自己，電腦就變慢。清理散熱孔灰塵、放在通風的地方、不要蓋住筆電底部。"), "", "" },
	{ "bg.scan", DR_SEV_LOW, DR_SEV_LOW, 80, r_bg_scan, N_("病毒掃描正在進行（%1$s）"),
	  N_("掃描會讀整顆硬碟，做的時候電腦會比較慢，做完就恢復。不急的話讓它跑完。"), "kill", N_("停止「%1$s」") },
	{ "bg.update", DR_SEV_LOW, DR_SEV_MED, 78, r_bg_update, N_("系統正在安裝或檢查更新（%1$s）"),
	  N_("更新進行中會佔用處理器與硬碟，而且這時候套件管理員被鎖住；等它做完再重新開機最好。"), "", "" },
	{ "bg.index", DR_SEV_LOW, DR_SEV_LOW, 65, r_bg_index, N_("背景正在建立索引或整理硬碟（%1$s）"),
	  N_("這類工作通常幾分鐘到幾十分鐘，做完就恢復；剛裝完系統或新增大量檔案後最常見。"), "", "" },
	{ "svc.restart", DR_SEV_MED, DR_SEV_HIGH, 85, r_svc_restart, N_("服務一直在重新啟動：%1$s"),
	  N_("服務啟動失敗、又被系統自動拉起來，這樣反覆會一直消耗處理器與日誌。看看它的日誌找出原因。"), "svc-restart", N_("重新啟動 %1$s") },
	{ "svc.failed", DR_SEV_LOW, DR_SEV_MED, 60, r_svc_failed, N_("%2$.0f 個服務已經失敗（%1$s 等）"),
	  N_("失敗的服務不一定會讓電腦變慢，但表示有東西沒有正常運作。"), "svc-restart", N_("重新啟動 %1$s") },
	{ "net.stuck", DR_SEV_LOW, DR_SEV_MED, 55, r_net_stuck, N_("有很多連線卡住了"),
	  N_("大量連線卡在「正在連線」通常是網路不通、DNS 有問題或被防火牆擋住；CLOSE_WAIT 太多表示有程式沒有關閉連線。"), "", "" },
	{ "journal.big", DR_SEV_LOW, DR_SEV_MED, 45, r_journal, N_("系統日誌太大（%2$.1f GB）"),
	  N_("日誌太大會讓查看日誌、開機分析變慢，也佔空間。保留近期的就夠了。"), "journal-vacuum", N_("把日誌縮到 500 MB") },
	{ "reboot", DR_SEV_INFO, DR_SEV_LOW, 40, r_reboot, N_("有更新要重新開機才會生效"),
	  N_("更新過的核心與函式庫要重新開機才會生效；很多小問題重新開機就好了。"), "", "" },
	{ "uptime.long", DR_SEV_INFO, DR_SEV_INFO, 35, r_uptime, N_("電腦已經開機 %2$.0f 天沒有重新開機，記憶體也不寬裕"),
	  N_("長時間開機後記憶體容易被快取與洩漏佔掉；重新開機一次通常最快。"), "", "" },
	{ "gpu.mem", DR_SEV_MED, DR_SEV_HIGH, 85, r_gpu_mem, N_("顯卡的顯示記憶體快滿了（已用 %2$.0f%%）"),
	  N_("顯示記憶體不夠時，使用顯卡的程式（畫面、遊戲、AI 模型）會變慢甚至當掉。到顯卡監視看是哪些程式或 AI 模型佔用，關掉不需要的。"), "open", N_("打開顯卡監視") },
	{ "gpu.busy", DR_SEV_LOW, DR_SEV_MED, 70, r_gpu_busy, N_("顯卡正在滿載（使用率 %2$.0f%%）"),
	  N_("有程式把顯卡用滿了，畫面和其他使用顯卡的程式可能變慢。到顯卡監視看是哪個程式在用。"), "open", N_("打開顯卡監視") },
	{ "gpu.throttle", DR_SEV_MED, DR_SEV_HIGH, 80, r_gpu_throttle, N_("顯卡因為過熱或功耗上限而降速"),
	  N_("顯卡降低時脈來降溫或限制功耗，運算與畫面效能會明顯下降。檢查散熱（清灰、風扇、通風）；功耗上限是驅動或設定的限制。"), "open", N_("打開顯卡監視") },
};

int dr_rules_count(void) { return (int)LEN(RULES); }
const char *dr_rule_id(int i) { return i >= 0 && i < (int)LEN(RULES) ? RULES[i].id : NULL; }

static int cmp_f(const void *a, const void *b)
{
	const DrFinding *x = a, *y = b;
	int kx = x->conf * (x->sev + 1), ky = y->conf * (y->sev + 1);
	return ky - kx;
}

void dr_diagnose(const DrSnap *s, DrFindings *out)
{
	memset(out, 0, sizeof *out);
	for (size_t i = 0; i < LEN(RULES); i++) {
		const Rule *r = &RULES[i];
		Ev e;
		memset(&e, 0, sizeof e);
		e.s = "";
		int v = r->eval(s, &e);
		if (v <= 0 || !r->conf) continue;
		if (out->n == out->cap) { out->cap = out->cap ? out->cap * 2 : 8; out->f = realloc(out->f, out->cap * sizeof *out->f); }
		DrFinding *f = &out->f[out->n++];
		memset(f, 0, sizeof *f);
		snprintf(f->id, sizeof f->id, "%s", r->id);
		f->sev = v >= 2 ? r->sev_hi : r->sev;
		f->conf = r->conf + e.conf_adj;
		if (f->conf > 99) f->conf = 99;
		fmt_tpl(f->title, sizeof f->title, _(r->title), e.s, e.n1, e.n2);
		snprintf(f->evidence, sizeof f->evidence, "%s", e.evidence);
		snprintf(f->baseline, sizeof f->baseline, "%s", e.baseline);
		snprintf(f->advice, sizeof f->advice, "%s", _(r->advice));
		if (r->fix[0]) {
			snprintf(f->fix, sizeof f->fix, "%s", r->fix);
			fmt_tpl(f->fix_label, sizeof f->fix_label, _(r->fix_label), e.s, e.n1, e.n2);
			if (!strcmp(r->fix, "open")) snprintf(f->fix_arg, sizeof f->fix_arg, "%s", !strcmp(r->id, "disk.full") || !strcmp(r->id, "disk.inode") ? "pomelo-storage --cleanup" : !strncmp(r->id, "gpu.", 4) ? "pomelo-gpu" : "pomelo-monitor");
			else snprintf(f->fix_arg, sizeof f->fix_arg, "%s", e.fix_arg);
			/* 沒有可修的對象（例如看不到行程）就不給按鈕 */
			if ((!strcmp(r->fix, "kill") || !strcmp(r->fix, "svc-restart") || !strcmp(r->fix, "svc-disable")) && !f->fix_arg[0]) f->fix[0] = f->fix_label[0] = 0;
		}
	}
	qsort(out->f, out->n, sizeof *out->f, cmp_f);
}

const char *dr_diag_tpl(const char *id)
{
	for (size_t i = 0; i < LEN(RULES); i++) if (!strcmp(RULES[i].id, id)) return RULES[i].title;
	return NULL;
}

void dr_boot_diagnose(const DrSnap *s, DrFindings *out)
{
	if (s->boot_s < 0) return;
	static const struct { const char *unit; const char *note; int disable; } known[] = {
		{ "NetworkManager-wait-online.service", N_("它在等網路連上才讓開機繼續；桌面電腦與筆電通常不需要等，可以停用"), 1 },
		{ "systemd-networkd-wait-online.service", N_("它在等網路連上才讓開機繼續，通常可以停用"), 1 },
		{ "plymouth-quit-wait.service", N_("等開機動畫結束，不是真正的瓶頸"), 0 },
		{ "systemd-udev-settle.service", N_("等所有裝置就緒，現代系統通常不需要"), 0 },
		{ "cloud-init.service", N_("雲端主機的初始化，個人電腦通常用不到"), 0 },
		{ "snapd.service", N_("snap 套件管理程式啟動，裝了很多 snap 時會變慢"), 0 },
		{ "docker.service", N_("Docker 啟動；不是每次開機都要用的話可以改成需要時才啟動"), 0 },
		{ "apt-daily.service", N_("開機後檢查更新"), 0 },
		{ "dev-sda2.device", N_("等待磁碟出現"), 0 },
	};
	double total = s->boot_s;
	DrFinding f0;
	memset(&f0, 0, sizeof f0);
	snprintf(f0.id, sizeof f0.id, "boot.slow");
	char bl[160] = "";
	int slow = 0;
	if (s->base_boot > 0) {
		double diff = total - s->base_boot;
		if (total > s->base_boot * 1.3 && diff > 5) { slow = 1; snprintf(bl, sizeof bl, _("比平常（約 %.0f 秒）慢了 %.0f 秒"), s->base_boot, diff); }
		else snprintf(bl, sizeof bl, _("跟平常（約 %.0f 秒）差不多"), s->base_boot);
	} else if (total > 60) slow = 1;
	f0.sev = slow ? (total > 90 ? DR_SEV_HIGH : DR_SEV_MED) : DR_SEV_INFO;
	f0.conf = slow ? 90 : 50;
	snprintf(f0.title, sizeof f0.title, slow ? _("這次開機花了 %.0f 秒，比較慢") : _("這次開機花了 %.0f 秒"), total);
	snprintf(f0.baseline, sizeof f0.baseline, "%s", bl);
	char ev[480] = "";
	size_t l = 0;
	if (s->boot_kernel_s >= 0 && s->boot_user_s >= 0) l += snprintf(ev + l, sizeof ev - l, _("核心 %.1f 秒＋使用者空間 %.1f 秒"), s->boot_kernel_s, s->boot_user_s);
	for (int i = 0; i < s->nblame && i < 5; i++) l += snprintf(ev + l, sizeof ev - l, "%s%s：%.1f 秒", l ? "\n" : "", s->blame[i].name, s->blame[i].secs);
	snprintf(f0.evidence, sizeof f0.evidence, "%s", ev);
	snprintf(f0.advice, sizeof f0.advice, "%s", slow ? _("看下面拖慢最多的服務；沒有必要的可以停用，有的是在等網路或裝置。") : _("開機時間在正常範圍。"));
	if (out->n == out->cap) { out->cap = out->cap ? out->cap * 2 : 8; out->f = realloc(out->f, out->cap * sizeof *out->f); }
	out->f[out->n++] = f0;
	for (int i = 0; i < s->nblame && i < 3; i++) {
		if (s->blame[i].secs < 5) break;
		const char *note = NULL;
		int dis = 0;
		for (size_t k = 0; k < LEN(known); k++) if (!strcmp(known[k].unit, s->blame[i].name)) { note = _(known[k].note); dis = known[k].disable; }
		if (out->n == out->cap) { out->cap *= 2; out->f = realloc(out->f, out->cap * sizeof *out->f); }
		DrFinding *f = &out->f[out->n++];
		memset(f, 0, sizeof *f);
		snprintf(f->id, sizeof f->id, "boot.unit");
		f->sev = s->blame[i].secs >= 15 ? DR_SEV_MED : DR_SEV_LOW;
		f->conf = 70 - i * 8;
		snprintf(f->title, sizeof f->title, _("開機時「%s」花了 %.0f 秒"), s->blame[i].name, s->blame[i].secs);
		snprintf(f->evidence, sizeof f->evidence, "%s", note ? note : _("拖慢開機最多的服務之一"));
		snprintf(f->advice, sizeof f->advice, "%s", dis ? _("用不到的話可以停用，下次開機就不用等。") : _("先弄清楚它在做什麼，再決定要不要延後或停用。"));
		if (dis) { snprintf(f->fix, sizeof f->fix, "svc-disable"); snprintf(f->fix_arg, sizeof f->fix_arg, "%s", s->blame[i].name); snprintf(f->fix_label, sizeof f->fix_label, "%s", _("停用這個服務")); }
	}
}

void dr_diagnose_text(const DrFindings *r, const DrSnap *s, FILE *f)
{
	fprintf(f, _("== 為什麼變慢（%d 核心；處理器 %.0f%%、I/O 等待 %.0f%%、可用記憶體 %.0f%%）\n"), s->ncpu, s->cpu_busy, s->iowait, s->mem_total > 0 ? 100.0 * s->mem_avail / s->mem_total : 0.0);
	if (!r->n) { fprintf(f, "%s\n", _("目前看不出明顯的原因：處理器、記憶體、硬碟、溫度、背景工作與服務都在正常範圍。")); return; }
	for (int i = 0; i < r->n; i++) {
		const DrFinding *x = &r->f[i];
		fprintf(f, "\n%d. [%s｜可信度 %d%%] %s\n", i + 1, dr_sev_name(x->sev), x->conf, x->title);
		for (const char *p = x->evidence; *p; ) { size_t l = strcspn(p, "\n"); fprintf(f, "     %.*s\n", (int)l, p); p += l; if (*p) p++; }
		if (x->baseline[0]) fprintf(f, "     %s\n", x->baseline);
		if (x->advice[0]) fprintf(f, "   → %s\n", x->advice);
		if (x->fix[0]) fprintf(f, "   ［%s］\n", x->fix_label);
	}
}

static void jstr(FILE *f, const char *s)
{
	fputc('"', f);
	for (; *s; s++) {
		if (*s == '"' || *s == '\\') { fputc('\\', f); fputc(*s, f); }
		else if (*s == '\n') fputs("\\n", f);
		else if ((unsigned char)*s < 0x20) fprintf(f, "\\u%04x", *s);
		else fputc(*s, f);
	}
	fputc('"', f);
}

void dr_diagnose_json(const DrFindings *r, const DrSnap *s, FILE *f)
{
	fprintf(f, "{\"ncpu\":%d,\"cpu_busy\":%.1f,\"iowait\":%.1f,\"load1\":%.2f,\"mem_avail_pct\":%.1f,\"swap_used_mb\":%.0f,\"findings\":[", s->ncpu, s->cpu_busy, s->iowait, s->load1, s->mem_total > 0 ? 100.0 * s->mem_avail / s->mem_total : 0.0, s->swap_used);
	for (int i = 0; i < r->n; i++) {
		const DrFinding *x = &r->f[i];
		fprintf(f, "%s{\"id\":\"%s\",\"severity\":\"%s\",\"confidence\":%d,\"title\":", i ? "," : "", x->id, x->sev >= DR_SEV_HIGH ? "high" : x->sev == DR_SEV_MED ? "medium" : x->sev == DR_SEV_LOW ? "low" : "info", x->conf);
		jstr(f, x->title);
		fputs(",\"evidence\":", f); jstr(f, x->evidence);
		fputs(",\"baseline\":", f); jstr(f, x->baseline);
		fputs(",\"advice\":", f); jstr(f, x->advice);
		if (x->fix[0]) { fputs(",\"fix\":", f); jstr(f, x->fix_label); }
		fputc('}', f);
	}
	fputs("]}\n", f);
}
