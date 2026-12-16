/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-pages.h — 總覽、趨勢、設定三頁，加上載入與背景工作的收尾（診斷與安全在 gui-diag.h、gui-sec.h） */

/* ---------------------------------------------------------------- 載入 */

static int need_sample, sample_done_flag;
static pthread_t sample_th;
static volatile int sample_running;
static int sample_dirty;

static void load_history(void)
{
	const char *d = dr_dir();
	dr_hist_free(&H);
	if (d) {
		dr_store_load(d, &H, 0);
		free(items);
		items = NULL;
		nitems = dr_store_load_items(d, &items, &items_ts);
	}
	loaded = 1;
	sample_dirty = 1;
	/* 太久沒有採樣（沒有 systemd 排程、或排程被關掉）就在背景補一筆 */
	if (conf.interval && !getenv("POMELO_DOCTOR_NOSAMPLE")) {
		time_t last = H.ns ? H.s[H.ns - 1].ts : 0;
		if (!last || time(NULL) - last > 20 * 3600) need_sample = 1;
	}
}

static void *sample_main(void *a)
{
	(void)a;
	dr_sample_run(&conf, 1, 0);
	__atomic_store_n(&sample_running, 0, __ATOMIC_RELEASE);
	sample_done_flag = 1;
	return NULL;
}

static void sample_start(void)
{
	if (sample_running) return;
	sample_running = 1;
	if (pthread_create(&sample_th, NULL, sample_main, NULL)) sample_running = 0;
	else pthread_detach(sample_th);
}

static void ring(cairo_t *cr, double cx, double cy, double r, double frac, unsigned col, const char *big, const char *small);
static void spark(cairo_t *cr, double x, double y, double w, double h, const time_t *t, const double *v, int n, unsigned col, time_t from, time_t to);
#include "gui-diag.h"
#include "gui-sec.h"
#include "intrusion/gui-intr.h"
#include "backup-card.h"
#include "intrusion/gui-logs.h"
#include "intrusion/gui-resp.h"
#include "hardening/gui-harden.h"
extern const char *g_check_cat;
#include "virus.h"
#include "sbompage.h"
/* 病毒掃描與套件／漏洞兩頁用 libpomelo 的 pm_ui_* 元件畫（從系統設定搬來的原樣）：把元件的版面欄位指到內容區再呼叫 */
static void widget_page(cairo_t *cr, double cx, double cw, void (*build)(PmUI *))
{
	U->cw = (int)cw - 48 > 720 ? 720 : (int)cw - 48;
	U->x = (int)(cx + (cw - U->cw) / 2);
	cairo_save(cr);
	cairo_rectangle(cr, cx, 0, cw, H_);
	cairo_clip(cr);
	build(U);
	if (U->group_open) pm_ui_end(U);
	cairo_restore(cr);
}
static void page_virus(cairo_t *cr, double cx, double cw) { widget_page(cr, cx, cw, build_virus); }
static void page_sbom(cairo_t *cr, double cx, double cw) { widget_page(cr, cx, cw, build_sbom); }
#include "gui-check.h"

static int jobs_busy(void) { return cj.running || sample_running || fixfd >= 0 || dj_busy() || sj_busy() || checkq_busy() || vs_state == VS_SCAN || job > 0 || sb_loading || sb_updating || ix_busy() || lg_busy() || rs_busy() || hd_busy(); }

static int jobs_tick(PmUI *u)
{
	int ch = 0;
	(void)u;
	if (need_sample) { need_sample = 0; sample_start(); }
	if (sample_done_flag) { sample_done_flag = 0; load_history(); ch = 1; }
	if (cj.running && __atomic_load_n(&cj.done, __ATOMIC_ACQUIRE)) {
		pthread_join(cj.th, NULL);
		cj.running = 0;
		free(items);
		items = cj.items;
		nitems = cj.nitems;
		items_ts = cj.chk.ts;
		cj.items = NULL;
		const char *d = dr_dir();
		dr_hist_free(&H);
		if (d) dr_store_load(d, &H, 0);
		toast(_("體檢完成：分數 %d"), cj.chk.score);
		ch = 1;
	}
	if (cj.running) ch = 1;   /* 進度條 */
	if (fix_poll_done()) {
		ch = 1;
		if (fix_origin_cat >= 0 && fix_last == 0) { checkq_start(1u << fix_origin_cat, 0); }   /* 修正做完：重新檢查那一類 */
		fix_origin_cat = -1;
	}
	if (checkq_tick()) ch = 1;
	{
		int had = job > 0;
		poll_job();
		if (had && job <= 0) ch = 1;
		if (tab == T_VIRUS && (vs_state == VS_SCAN || job > 0 || (clam_installed() && !clam_db_time()))) ch = 1;
		if (vs_state == VS_SCAN && tab != T_VIRUS) vs_poll();   /* 掃描中切到別的分頁：還是要讀輸出，掃描才會跑完、結果才會記下來 */
		if (tab == T_SBOM && sb_tick()) ch = 1;
	}
	if (dj_tick()) ch = 1;
	if (sj_tick()) ch = 1;
	if (ix_tick()) ch = 1;
	if (lg_tick()) ch = 1;
	if (rs_tick()) ch = 1;
	if (hd_tick()) ch = 1;
	return ch;
}

/* ---------------------------------------------------------------- 總覽 */

static void ring(cairo_t *cr, double cx, double cy, double r, double frac, unsigned col, const char *big, const char *small)
{
	cairo_set_line_width(cr, 11);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	dr_fillc(cr, P.dark ? 0x3a3a3d : 0xe8e8ec, 1);
	cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
	cairo_stroke(cr);
	if (frac > 0.005) {
		dr_fillc(cr, col, 1);
		cairo_arc(cr, cx, cy, r, -M_PI / 2, -M_PI / 2 + 2 * M_PI * (frac > 1 ? 1 : frac));
		cairo_stroke(cr);
	}
	txtc(cr, cx, cy - 4, ring_bs, 1, P.text, big);
	if (small) txtc(cr, cx, cy + ring_so, ring_ss, 0, P.dim, small);
}

static void spark(cairo_t *cr, double x, double y, double w, double h, const time_t *t, const double *v, int n, unsigned col, time_t from, time_t to)
{
	if (n < 2) { dr_fillc(cr, P.line, 1); cairo_rectangle(cr, x, y + h / 2, w, 1); cairo_fill(cr); return; }
	double lo = 1e18, hi = -1e18;
	for (int i = 0; i < n; i++) { if (v[i] < lo) lo = v[i]; if (v[i] > hi) hi = v[i]; }
	if (hi - lo < 1e-9) { hi = lo + 1; }
	cairo_set_line_width(cr, 1.8);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	dr_fillc(cr, col, 1);
	for (int i = 0; i < n; i++) {
		double px = x + (double)(t[i] - from) / (double)(to - from > 0 ? to - from : 1) * w, py = y + h - (v[i] - lo) / (hi - lo) * h;
		if (i) cairo_line_to(cr, px, py); else cairo_move_to(cr, px, py);
	}
	cairo_stroke(cr);
}

static void tile(cairo_t *cr, double x, double y, double w, double h, const char *label, const char *value, const char *sub, unsigned subcol,
                 int metric, unsigned col)
{
	int hv = hov(x, y, w, h);
	card(cr, x, y, w, h);
	if (hv) box(cr, x, y, w, h, 11.5, P.hover, 0.5);
	txt(cr, x + 16, y + 20, 12.5, 0, P.dim, label);
	txt(cr, x + 16, y + 50, 24, 1, P.text, value);
	txte(cr, x + 16, y + h - 18, w - 32, 12, 0, subcol, sub);
	time_t t[400];
	double v[400];
	int n = dr_series(&H, metric, NULL, now_ - 30 * DR_DAY, now_, t, v, 400);
	spark(cr, x + w - 96, y + 18, 80, 30, t, v, n, col, now_ - 30 * DR_DAY, now_);
	if (clk(x, y, w, h)) { tab = T_TREND; pm_ui_redraw(U); }
}

static int cmp_item(const void *a, const void *b) { return (*(const DrItem *const *)b)->level - (*(const DrItem *const *)a)->level; }

static void page_overview(cairo_t *cr, double cx, double cw)
{
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 26;
	txt(cr, x, y + 14, 24, 1, P.text, _("總覽"));
	/* 立即體檢 */
	const char *lbl = cj.running ? _("正在體檢…") : _("立即體檢");
	double bw = btn_w(cr, lbl) + 12;
	if (button(cr, x + w - bw, y, bw, 34, lbl, cj.running ? B_NORMAL : B_PRIMARY) && !cj.running) { check_start(); pm_ui_redraw(U); }
	y += 56;
	/* 英雄區 */
	double hh = 168;
	card(cr, x, y, w, hh);
	const DrCheck *lc = H.nc ? &H.c[H.nc - 1] : NULL;
	int score = lc ? lc->score : -1;
	int nbad = 0, nwarn = 0;
	for (int i = 0; i < nitems; i++) { if (items[i].level >= 3) nbad++; else if (items[i].level == 2) nwarn++; }
	if (lc && !nitems) { nbad = lc->n[3]; nwarn = lc->n[2]; }
	char big[16], sm[64];
	if (score >= 0) snprintf(big, sizeof big, "%d", score); else snprintf(big, sizeof big, "—");
	snprintf(sm, sizeof sm, "%s", _("健康分數"));
	ring(cr, x + 98, y + hh / 2, 54, score >= 0 ? score / 100.0 : 0, score >= 0 ? score_col(score) : P.dim, big, sm);
	double tx = x + 190;
	char t1[160], t2[220], when[64];
	if (!lc) {
		snprintf(t1, sizeof t1, "%s", _("還沒有體檢紀錄"));
		snprintf(t2, sizeof t2, "%s", _("按右上角的「立即體檢」，做一次完整的檢查；之後每週會自動檢查一次。"));
	} else {
		if (nbad) snprintf(t1, sizeof t1, _("有 %d 件事需要處理"), nbad + nwarn);
		else if (nwarn) snprintf(t1, sizeof t1, _("有 %d 件事建議注意"), nwarn);
		else snprintf(t1, sizeof t1, "%s", _("電腦狀況良好"));
		dr_fmt_ago(lc->ts, now_, when, sizeof when);
		snprintf(t2, sizeof t2, _("上次體檢：%s（%s）　%d 項正常、%d 項提醒、%d 項注意、%d 項有問題"), when, lc->source ? _("排程") : _("手動"), lc->n[0], lc->n[1], lc->n[2], lc->n[3]);
	}
	txt(cr, tx, y + 44, 22, 1, lc ? score_col(score) : P.text, t1);
	para(cr, tx, y + 62, w - 190 - 300, 13, P.dim, 21, t2, 1);
	if (cj.running) {
		int pg = cj.progress;
		double bx = tx, by = y + hh - 44, bw2 = w - 190 - 40 - 280;
		box(cr, bx, by, bw2, 8, 4, P.dark ? 0x3a3a3d : 0xe8e8ec, 1);
		box(cr, bx, by, bw2 * (pg + 0.5) / PM_CHK_NCAT, 8, 4, P.accent, 1);
		char b[160];
		snprintf(b, sizeof b, _("正在檢查：%s（%d／%d）"), pg < PM_CHK_NCAT ? pm_check_cat_name(pg) : "", pg + 1 > PM_CHK_NCAT ? PM_CHK_NCAT : pg + 1, PM_CHK_NCAT);
		txt(cr, bx, by + 24, 12.5, 0, P.dim, b);
	}
	/* 右邊兩個小數字：風險、磁碟預測 */
	double rx = x + w - 270;
	dr_fillc(cr, P.line, 1);
	cairo_rectangle(cr, rx - 16, y + 24, 1, hh - 48);
	cairo_fill(cr);
	int risk = -1;
	if (H.nr) risk = H.r[H.nr - 1].score; else if (H.ns && H.s[H.ns - 1].risk >= 0) risk = H.s[H.ns - 1].risk;
	txt(cr, rx, y + 34, 12.5, 0, P.dim, _("風險分數"));
	char rb[64];
	if (risk >= 0) { snprintf(rb, sizeof rb, "%d　%s", risk, dr_risk_name(risk)); txt(cr, rx, y + 62, 22, 1, risk >= 50 ? P.bad : risk >= 25 ? P.warn : P.good, rb); }
	else txt(cr, rx, y + 62, 22, 1, P.dim, "—");
	if (hov(rx - 8, y + 20, 120, 60) && 0) {}
	if (clk(rx - 8, y + 20, 250, 60)) { tab = T_SEC; pm_ui_redraw(U); }
	DrForecast fc;
	dr_forecast_disk(&H, NULL, now_, 90, &fc);
	char fb[96], fs[100];
	txt(cr, rx, y + 98, 12.5, 0, P.dim, fc.mnt[0] ? _("磁碟預測") : _("磁碟預測"));
	unsigned fcol = P.dim;
	if (fc.status == DR_FC_OK) {
		snprintf(fb, sizeof fb, fc.days < 365 ? _("約 %.0f 天後寫滿") : _("一年以上"), fc.days);
		fcol = fc.days < 30 ? P.bad : fc.days < 90 ? P.warn : P.good;
	} else if (fc.status == DR_FC_FULL) { snprintf(fb, sizeof fb, "%s", _("已經快滿了")); fcol = P.bad; }
	else if (fc.status == DR_FC_FLAT || fc.status == DR_FC_FALLING) { snprintf(fb, sizeof fb, "%s", _("不會寫滿")); fcol = P.good; }
	else if (fc.status == DR_FC_NOISY) snprintf(fb, sizeof fb, "%s", _("波動太大"));
	else snprintf(fb, sizeof fb, "%s", _("資料還不夠"));
	txt(cr, rx, y + 126, 20, 1, fcol, fb);
	snprintf(fs, sizeof fs, fc.mnt[0] ? _("%s　用了 %.0f%%") : "", fc.mnt, fc.used_pct);
	if (fc.mnt[0]) txt(cr, rx, y + 148, 11.5, 0, P.dim, fs);
	if (clk(rx - 8, y + 90, 250, 70)) { tab = T_TREND; pm_ui_redraw(U); }
	y += hh + 16;
	/* 四個指標卡 */
	double gap = 14, tw = (w - gap * 3) / 4, th = 112;
	const DrSample *ls = H.ns ? &H.s[H.ns - 1] : NULL;
	char v[64], s[96];
	unsigned sc = P.dim;
	/* 磁碟 */
	if (ls && fc.mnt[0]) { snprintf(v, sizeof v, "%.0f%%", fc.used_pct); snprintf(s, sizeof s, _("%s　剩 %.0f GB"), fc.mnt, fc.avail / 1073741824.0); sc = fc.used_pct > 90 ? P.bad : fc.used_pct > 80 ? P.warn : P.dim; }
	else { snprintf(v, sizeof v, "—"); snprintf(s, sizeof s, "%s", _("沒有資料")); }
	tile(cr, x, y, tw, th, _("磁碟使用率"), v, s, sc, DR_M_DISK, P.accent);
	/* 記憶體 */
	{
		time_t t[400]; double yv[400];
		int n = dr_series(&H, DR_M_MEM, NULL, now_ - 90 * DR_DAY, now_, t, yv, 400);
		double med = n >= 5 ? dr_median(yv, n) : -1;
		if (ls && ls->mem_total > 0) {
			double pc = 100.0 * ls->mem_avail / ls->mem_total;
			snprintf(v, sizeof v, "%.0f%%", pc);
			if (med > 0) { snprintf(s, sizeof s, pc < med - 8 ? _("比平常（%.0f%%）少") : _("跟平常差不多（%.0f%%）"), med); sc = pc < med - 8 ? P.warn : P.dim; }
			else snprintf(s, sizeof s, _("可用 %.1f GB"), ls->mem_avail / 1024.0);
		} else { snprintf(v, sizeof v, "—"); snprintf(s, sizeof s, "%s", _("沒有資料")); sc = P.dim; }
	}
	tile(cr, x + tw + gap, y, tw, th, _("可用記憶體"), v, s, sc, DR_M_MEM, P.good);
	/* 開機 */
	{
		time_t t[400]; double yv[400];
		int n = dr_series(&H, DR_M_BOOT, NULL, now_ - 90 * DR_DAY, now_, t, yv, 400);
		if (n) {
			double lastv = yv[n - 1], med = n >= 5 ? dr_median(yv, n) : -1;
			snprintf(v, sizeof v, "%.0f %s", lastv, _("秒"));
			if (med > 0) { snprintf(s, sizeof s, lastv > med * 1.3 ? _("比平常（%.0f 秒）慢") : _("跟平常差不多（%.0f 秒）"), med); sc = lastv > med * 1.3 ? P.warn : P.dim; }
			else { snprintf(s, sizeof s, "%s", _("最近一次開機")); sc = P.dim; }
		} else { snprintf(v, sizeof v, "—"); snprintf(s, sizeof s, "%s", _("沒有資料")); sc = P.dim; }
	}
	tile(cr, x + (tw + gap) * 2, y, tw, th, _("開機耗時"), v, s, sc, DR_M_BOOT, P.warn);
	/* 更新 */
	if (ls && ls->upd >= 0) { snprintf(v, sizeof v, "%d", ls->upd); snprintf(s, sizeof s, "%s", ls->upd ? _("有更新等著安裝") : _("都是最新的")); sc = ls->upd > 20 ? P.warn : P.dim; }
	else { snprintf(v, sizeof v, "—"); snprintf(s, sizeof s, "%s", _("沒有資料")); sc = P.dim; }
	tile(cr, x + (tw + gap) * 3, y, tw, th, _("待安裝更新"), v, s, sc, DR_M_UPD, P.accent);
	y += th + 16;
	/* 最重要的三件事 */
	const DrItem *top[64];
	int nt = 0;
	for (int i = 0; i < nitems && nt < 64; i++) if (items[i].level >= 2) top[nt++] = &items[i];
	qsort(top, nt, sizeof top[0], cmp_item);
	int rows = nt > 3 ? 3 : nt;
	double cardh = 48 + (rows ? rows * 62 : 56) + 10;
	card(cr, x, y, w, cardh);
	txt(cr, x + 20, y + 24, 15, 1, P.text, _("最重要的三件事"));
	double ry = y + 48;
	if (nt == 0) {
		if (lc || nitems) { dot(cr, x + 30, ry + 22, 7, P.good); txt(cr, x + 48, ry + 22, 14, 0, P.text, _("目前沒有需要處理的事")); }
		else txt(cr, x + 20, ry + 22, 13, 0, P.dim, _("做過一次體檢之後，最需要處理的事會列在這裡，並附上一鍵修正。"));
	}
	for (int i = 0; i < rows; i++) {
		const DrItem *it = top[i];
		double rh = 62;
		if (i) { dr_fillc(cr, P.line, 1); cairo_rectangle(cr, x + 20, ry - 2, w - 40, 1); cairo_fill(cr); }
		dot(cr, x + 30, ry + 24, 7, level_col(it->level));
		int fadm = 0, fcan = fix_can_dr(it->fix, it->fix_arg, &fadm), showfix = fcan != 0;
		const char *fl = fcan == 1 ? FIX_OK_LABEL : it->fix_label;
		double bwid = showfix ? btn_w(cr, fl) + 4 : 0;
		txte(cr, x + 50, ry + 20, w - 90 - bwid, 14, 1, P.text, it->title);
		const char *sub = it->advice[0] ? it->advice : it->detail;
		char one[200];
		snprintf(one, sizeof one, "%.*s", (int)strcspn(sub, "\n"), sub);
		txte(cr, x + 50, ry + 42, w - 90 - bwid, 12.5, 0, P.dim, one);
		if (showfix && button(cr, x + w - 20 - bwid, ry + 12, bwid, 34, fl, fcan == 1 ? B_PRIMARY : B_GHOST)) { fix_ask_item(it); pm_ui_redraw(U); }
		ry += rh;
	}
	if (nt > 3) { char b[80]; snprintf(b, sizeof b, _("另有 %d 項建議注意"), nt - 3); txtr(cr, x + w - 20, y + 24, 12, 0, P.dim, b); }
	if (fixfd >= 0) {
		char b[120];
		snprintf(b, sizeof b, _("正在%s…"), fix_running);
		txtr(cr, x + w - 20 - (nt > 3 ? 110 : 0), y + 24, 12.5, 0, P.accent, b);
	}
	y += cardh + 16;
	/* 入侵檢查卡片（上次結果、發現數、一鍵檢查） */
	ix_overview_card(cr, x, &y, w);
	/* 備份卡片（有沒有備份、最近一次；建議在下方） */
	bk_overview_card(cr, x, &y, w);
	/* 三個入口 */
	{
		static const struct { int tab; const char *t, *s; } go[3] = {
			{ T_DIAG, N_("電腦變慢了？"), N_("找出最可能的原因與建議") },
			{ T_SEC, N_("安全總覽"), N_("連線、登入、防火牆與風險分數") },
			{ T_TREND, N_("歷史與趨勢"), N_("磁碟、記憶體、開機時間的走勢與預測") },
		};
		double gw = (w - 2 * 14) / 3.0, gh = 74;
		for (int i = 0; i < 3 && y + gh < H_ - 8; i++) {
			double gx = x + i * (gw + 14);
			int hv = hov(gx, y, gw, gh);
			card(cr, gx, y, gw, gh);
			if (hv) box(cr, gx, y, gw, gh, 11.5, P.hover, 0.5);
			glyph(cr, go[i].tab, gx + 34, y + gh / 2, 22, P.accent);
			txt(cr, gx + 64, y + 28, 14, 1, P.text, _(go[i].t));
			txte(cr, gx + 64, y + 50, gw - 80, 12, 0, P.dim, _(go[i].s));
			if (clk(gx, y, gw, gh)) { tab = go[i].tab; pm_ui_redraw(U); }
		}
	}
}

/* ---------------------------------------------------------------- 趨勢 */

#define MAXPT 3000
enum { M_SCORE = DR_M_N, M_RISK, M_N2 };
static int rng_i = 2;                      /* 7、30、90、180 天 */
static const int rng_days[4] = { 7, 30, 90, 180 };
static int slot_metric[4] = { DR_M_DISK, DR_M_MEM, DR_M_BOOT, M_SCORE };
static char sel_mnt[48];
static time_t sel_day;
static char ev_lines[12][160];
static int ev_n, ev_for_day;
static struct { time_t t[MAXPT]; double y[MAXPT]; int n; int anom[16], nanom; double ref; int hover; } slot[4];
static int slot_dirty = 1, slot_hover = -1;
static DrForecast g_fc;
static int ctx_slot;

static const int menu_metrics[] = { DR_M_DISK, DR_M_MEM, DR_M_SWAP, DR_M_BOOT, DR_M_LOAD, DR_M_TEMP, DR_M_BAT, DR_M_UPD, DR_M_FAILED, M_SCORE, M_RISK };
static const char *metric_label(int m)
{
	if (m == M_SCORE) return _("體檢分數");
	if (m == M_RISK) return _("風險分數");
	return dr_metric_name(m);
}

static int metric_series(int m, time_t from, time_t to, time_t *t, double *y, int max)
{
	if (m == M_SCORE || m == M_RISK) {
		int n = 0;
		const DrCheck *a = m == M_SCORE ? H.c : H.r;
		int na = m == M_SCORE ? H.nc : H.nr;
		for (int i = 0; i < na && n < max; i++) if (a[i].ts >= from && a[i].ts <= to) { t[n] = a[i].ts; y[n] = a[i].score; n++; }
		return n;
	}
	return dr_series(&H, m, sel_mnt[0] ? sel_mnt : NULL, from, to, t, y, max);
}

static int metric_fmt(int m)
{
	switch (m) {
	case DR_M_DISK: case DR_M_MEM: case DR_M_SWAP: case DR_M_BAT: return DR_FMT_PCT;
	case DR_M_BOOT: return DR_FMT_SEC;
	case DR_M_UPD: case DR_M_FAILED: case M_SCORE: case M_RISK: return DR_FMT_INT;
	}
	return DR_FMT_NUM;
}
static unsigned metric_color(int m)
{
	switch (m) {
	case DR_M_DISK: return P.accent;
	case DR_M_MEM: case DR_M_BAT: case M_SCORE: return P.good;
	case DR_M_BOOT: case DR_M_SWAP: case DR_M_UPD: return P.warn;
	case DR_M_LOAD: return 0xbf5af2;
	case DR_M_TEMP: case DR_M_FAILED: case M_RISK: return P.bad;
	}
	return P.accent;
}

static void slots_rebuild(void)
{
	int days = rng_days[rng_i];
	time_t from = now_ - (time_t)days * DR_DAY;
	for (int k = 0; k < 4; k++) {
		int m = slot_metric[k];
		slot[k].n = metric_series(m, from, now_, slot[k].t, slot[k].y, MAXPT);
		slot[k].nanom = 0;
		slot[k].ref = 0;
		int dir = 0;
		double ratio = 1.3;
		if (m == DR_M_BOOT) { dir = 1; ratio = 1.3; }
		else if (m == DR_M_LOAD) { dir = 1; ratio = 1.6; }
		else if (m == DR_M_MEM) { dir = -1; ratio = 1.25; }
		else if (m == DR_M_TEMP) { dir = 1; ratio = 1.18; }
		else if (m == M_SCORE) { dir = -1; ratio = 1.2; }
		else if (m == DR_M_SWAP) { dir = 1; ratio = 2.5; }
		if (dir) {
			slot[k].nanom = dr_anomalies(slot[k].y, slot[k].n, dir, ratio, slot[k].anom, 16);
			if (slot[k].n >= 5) slot[k].ref = dr_median(slot[k].y, slot[k].n);
		}
	}
	dr_forecast_disk(&H, sel_mnt[0] ? sel_mnt : NULL, now_, days < 30 ? 30 : days, &g_fc);
	slot_dirty = 0;
}

static void ev_load(void)
{
	ev_n = 0;
	if (sel_day) ev_n = dr_events_around(&H, sel_day, 2, ev_lines, 12);
	ev_for_day = (int)(sel_day / DR_DAY);
}

static void m_pick(const Arg *a) { slot_metric[ctx_slot] = a->i; slot_dirty = 1; }
static void m_save_png(const Arg *a)
{
	(void)a;
	const char *home = getenv("HOME");
	char p[600], dir[500];
	snprintf(dir, sizeof dir, "%s/Pictures", home ? home : ".");
	if (access(dir, W_OK)) snprintf(dir, sizeof dir, "%s", home ? home : ".");
	struct tm tm;
	localtime_r(&now_, &tm);
	int m = slot_metric[ctx_slot];
	static const char *const fn[] = { "disk", "memory", "swap", "boot", "load", "temp", "battery", "updates", "failed", "score", "risk" };
	snprintf(p, sizeof p, "%s/pomelo-doctor-%s-%04d%02d%02d.png", dir, fn[m < 11 ? m : 0], tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
	if (m < DR_M_N && dr_png_chart(p, &H, m, sel_mnt[0] ? sel_mnt : NULL, rng_days[rng_i]) == 0) toast(_("已儲存圖片：%s"), p);
	else if (m >= DR_M_N) {
		/* 分數圖：用同一個畫法 */
		time_t t[MAXPT]; double y[MAXPT];
		time_t from = now_ - (time_t)rng_days[rng_i] * DR_DAY;
		int n = metric_series(m, from, now_, t, y, MAXPT);
		DrPal pl; dr_pal_set(&pl, 0);
		DrChart c = { .title = metric_label(m), .fmt = DR_FMT_INT, .t = t, .y = y, .n = n, .from = from, .to = now_, .color = metric_color(m), .hover = -1, .big = 1 };
		cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1000, 420);
		cairo_t *cr = cairo_create(s);
		dr_fillc(cr, pl.card, 1); cairo_paint(cr);
		dr_chart_draw(cr, &pl, 0, 0, 1000, 420, &c);
		cairo_destroy(cr);
		if (cairo_surface_write_to_png(s, p) == CAIRO_STATUS_SUCCESS) toast(_("已儲存圖片：%s"), p); else toast("%s", _("儲存圖片失敗"));
		cairo_surface_destroy(s);
	} else toast("%s", _("儲存圖片失敗"));
}
static void m_export(const Arg *a);

static void chart_menu(int k, int x, int y)
{
	static MenuItem m[LEN(menu_metrics) + 4];
	int n = 0;
	ctx_slot = k;
	static char lab[LEN(menu_metrics)][100];
	for (size_t i = 0; i < LEN(menu_metrics); i++) {
		snprintf(lab[i], sizeof lab[i], "%c%s", slot_metric[k] == menu_metrics[i] ? '\1' : '\2', metric_label(menu_metrics[i]));
		m[n++] = (MenuItem){ lab[i], m_pick, { .i = menu_metrics[i] } };
	}
	m[n++] = (MenuItem){ NULL, NULL, { 0 } };
	m[n++] = (MenuItem){ N_("儲存為圖片…"), m_save_png, { 0 } };
	m[n++] = (MenuItem){ N_("匯出報告（HTML）"), m_export, { .i = 0 } };
	m[n++] = (MenuItem){ N_("匯出報告（PDF）"), m_export, { .i = 1 } };
	U->mx = x + 22; U->my = y + 12;
	pm_ui_menu(U, m, n);
}

static void page_trend(cairo_t *cr, double cx, double cw, int rc, int rx, int ry)
{
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 24;
	if (slot_dirty) slots_rebuild();
	txt(cr, x, y + 15, 24, 1, P.text, _("趨勢"));
	/* 時間範圍 */
	static const char *rl[4];
	rl[0] = _("7 天"); rl[1] = _("30 天"); rl[2] = _("90 天"); rl[3] = _("180 天");
	pm_font(cr, 13, 0);
	double segw = 0;
	for (int i = 0; i < 4; i++) segw += pm_textw(cr, rl[i]) + 26;
	if (segment(cr, x + w - segw - 4, y, 32, rl, 4, &rng_i, 0)) { slot_dirty = 1; pm_ui_redraw(U); }
	/* 掛載點 */
	if (H.ns && H.s[H.ns - 1].nmnt > 1) {
		const DrSample *ls = &H.s[H.ns - 1];
		double mxp = x + 80;
		for (int i = 0; i < ls->nmnt; i++) {
			int sel = sel_mnt[0] ? !strcmp(sel_mnt, ls->mnt[i].path) : (g_fc.mnt[0] && !strcmp(g_fc.mnt, ls->mnt[i].path));
			double cw2 = btn_w(cr, ls->mnt[i].path) - 8;
			if (button(cr, mxp, y + 2, cw2, 28, ls->mnt[i].path, sel ? B_PRIMARY : B_GHOST)) { snprintf(sel_mnt, sizeof sel_mnt, "%s", ls->mnt[i].path); slot_dirty = 1; pm_ui_redraw(U); }
			mxp += cw2 + 6;
		}
	}
	y += 50;
	/* 預測橫幅 */
	char fb[400];
	dr_forecast_text(&g_fc, fb, sizeof fb);
	unsigned bc = g_fc.status == DR_FC_OK ? (g_fc.days < 30 ? P.bad : g_fc.days < 90 ? P.warn : P.good) : g_fc.status == DR_FC_FULL ? P.bad : P.dim;
	char head[200];
	snprintf(head, sizeof head, "%s %s", g_fc.mnt[0] ? g_fc.mnt : "", _("磁碟預測"));
	double bh = 30 + para(cr, 0, 0, w - 200, 13, P.dim, 20, fb, 0) + 16;
	card(cr, x, y, w, bh);
	box(cr, x, y + 10, 4, bh - 20, 2, bc, 1);
	txt(cr, x + 20, y + 22, 14, 1, P.text, head);
	para(cr, x + 20, y + 36, w - 200, 13, P.dim, 20, fb, 1);
	const char *why = _("方法：最小平方法直線迴歸（95% 信賴範圍）");
	pm_font(cr, 11.5, 0);
	double ww = 170;
	para(cr, x + w - ww - 16, y + 12, ww, 11.5, P.dim, 17, why, 1);
	y += bh + 14;
	/* 圖表格 */
	int detail_h = sel_day ? 176 : 0;
	double gap = 14, chh = (H_ - y - (sel_day ? 18 : 34) - detail_h - (sel_day ? gap : 0) - gap) / 2, chw = (w - gap) / 2;
	if (chh < 110) chh = 110;   /* 視窗很矮時圖表縮小，不再硬撐 150 而壓到底欄 */
	slot_hover = -1;
	int hover_slot = -1;
	for (int k = 0; k < 4; k++) {
		double gx0 = x + (k % 2) * (chw + gap), gy0 = y + (k / 2) * (chh + gap);
		card(cr, gx0, gy0, chw, chh);
		int m = slot_metric[k];
		DrChart c = { .title = metric_label(m), .fmt = metric_fmt(m), .t = slot[k].t, .y = slot[k].y, .n = slot[k].n,
		              .from = now_ - (time_t)rng_days[rng_i] * DR_DAY, .to = now_, .color = metric_color(m), .anom = slot[k].anom, .nanom = slot[k].nanom,
		              .ref = slot[k].ref, .sel = sel_day, .hover = -1, .empty = _("這段時間沒有資料") };
		char sub[80] = "";
		if (slot[k].nanom) snprintf(sub, sizeof sub, _("%d 個異常點"), slot[k].nanom);
		else if (slot[k].n) { char vv[32]; dr_fmt_value(c.fmt, slot[k].y[slot[k].n - 1], vv, sizeof vv); snprintf(sub, sizeof sub, _("目前 %s"), vv); }
		c.subtitle = sub;
		if (m == DR_M_DISK) {
			c.limit = 100;
			if (g_fc.status == DR_FC_OK && g_fc.total > 0 && slot[k].n) {
				double perday = 100.0 / g_fc.total;
				double fut = rng_days[rng_i] * 0.6;
				if (fut < 14) fut = 14;
				c.fc_on = 1; c.fc_y0 = slot[k].y[slot[k].n - 1]; c.fc_slope = g_fc.rate * perday;
				double half = (g_fc.room / g_fc.days_lo) - g_fc.rate; (void)half;
				c.fc_slope_lo = g_fc.room / g_fc.days_lo * perday; c.fc_slope_hi = g_fc.room / g_fc.days_hi * perday;
				c.fc_slope_lo = c.fc_slope + (c.fc_slope_lo - c.fc_slope);
				c.fc_future = fut;
				/* 預測的起點用最後一筆資料；信賴帶的兩條邊 */
				c.fc_slope_lo = g_fc.room / g_fc.days_lo * perday;
				c.fc_slope_hi = g_fc.room / g_fc.days_hi * perday;
			}
		}
		int hi = -1;
		if (hov(gx0, gy0, chw, chh)) {
			hi = dr_chart_nearest(&c, gx0, gy0, chw, chh, mx_, my_);
			if (hi >= 0) hover_slot = k;
		}
		c.hover = hi;
		dr_chart_draw(cr, &P, gx0, gy0, chw, chh, &c);
		if (hov(gx0, gy0, chw, chh)) U->active = 77;
		if (clk(gx0, gy0, chw, chh) && hi >= 0) {
			sel_day = dr_day_start(slot[k].t[hi]);
			ev_load();
			pm_ui_redraw(U);
		}
		if (rc && rx >= gx0 && rx < gx0 + chw && ry >= gy0 && ry < gy0 + chh) chart_menu(k, rx, ry);
	}
	(void)hover_slot;
	/* 選到的一天 */
	if (sel_day) {
		double dy = y + 2 * chh + gap * 2, dh = H_ - dy - 18;
		card(cr, x, dy, w, dh);
		struct tm tm;
		localtime_r(&sel_day, &tm);
		char hd[100];
		snprintf(hd, sizeof hd, _("%d 年 %d 月 %d 日"), tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
		txt(cr, x + 20, dy + 24, 15, 1, P.text, hd);
		if (button(cr, x + w - 20 - 70, dy + 10, 70, 28, _("關閉"), B_GHOST)) { sel_day = 0; pm_ui_redraw(U); }
		const DrSample *ds = NULL;
		for (int i = 0; i < H.ns; i++) if (H.s[i].ts >= sel_day && H.s[i].ts < sel_day + DR_DAY) { ds = &H.s[i]; break; }
		const DrCheck *dc = NULL;
		for (int i = 0; i < H.nc; i++) if (H.c[i].ts >= sel_day && H.c[i].ts < sel_day + DR_DAY) { dc = &H.c[i]; break; }
		double c1 = x + 20, c2 = x + w * 0.36, c3 = x + w * 0.66, ty = dy + 54;
		if (ds) {
			char b[200];
			txt(cr, c1, ty, 12, 1, P.dim, _("當天的採樣"));
			double dd = ty + 22;
			for (int i = 0; i < ds->nmnt && i < 2; i++) { snprintf(b, sizeof b, _("磁碟 %s　%.0f%%"), ds->mnt[i].path, 100.0 * (1 - ds->mnt[i].avail / ds->mnt[i].total)); txt(cr, c1, dd, 12.5, 0, P.text, b); dd += 20; }
			snprintf(b, sizeof b, _("可用記憶體 %.0f%%　負載 %.1f"), 100.0 * ds->mem_avail / (ds->mem_total > 0 ? ds->mem_total : 1), ds->load1);
			txt(cr, c1, dd, 12.5, 0, P.text, b); dd += 20;
			if (ds->boot_s >= 0) { snprintf(b, sizeof b, _("開機 %.0f 秒　待更新 %d"), ds->boot_s, ds->upd); txt(cr, c1, dd, 12.5, 0, P.text, b); }
		} else txt(cr, c1, ty, 13, 0, P.dim, _("這一天沒有採樣紀錄"));
		txt(cr, c2, ty, 12, 1, P.dim, _("當天的體檢"));
		if (dc) {
			char b[200];
			snprintf(b, sizeof b, _("分數 %d　（%d 問題、%d 注意）"), dc->score, dc->n[3], dc->n[2]);
			txt(cr, c2, ty + 22, 12.5, 0, score_col(dc->score), b);
			for (int i = 0; i < dc->nissue && i < 4; i++) {
				dot(cr, c2 + 4, ty + 44 + i * 20, 3.5, level_col(dc->issue[i].level));
				txte(cr, c2 + 14, ty + 44 + i * 20, w * 0.28, 12, 0, P.text, dc->issue[i].title);
			}
		} else txt(cr, c2, ty + 22, 12.5, 0, P.dim, _("沒有體檢"));
		txt(cr, c3, ty, 12, 1, P.dim, _("前後兩天的變更"));
		if (ev_for_day != (int)(sel_day / DR_DAY)) ev_load();
		if (!ev_n) txt(cr, c3, ty + 22, 12.5, 0, P.dim, _("沒有找到套件或服務的變更"));
		for (int i = 0; i < ev_n && i < 5; i++) {
			if (i == 4 && ev_n > 5) { char more[60]; snprintf(more, sizeof more, _("…還有 %d 項變更"), ev_n - 4); txt(cr, c3, ty + 22 + i * 19, 12, 0, P.dim, more); }
			else txte(cr, c3, ty + 22 + i * 19, x + w - c3 - 16, 12, 0, P.text, ev_lines[i]);
		}
	} else if (H.ns && y + 2 * chh + gap <= H_ - 28) {   /* 底欄的說明：放不下（視窗很矮）就不畫，免得壓到圖表的日期 */
		txt(cr, x, H_ - 16, 12, 0, P.dim, _("點圖上的點可以看那一天的詳細內容；右鍵可以換成別的指標或存成圖片。"));
	}
	if (!H.ns) {
		txt(cr, x + 20, y + 40, 14, 0, P.dim, _("還沒有任何採樣紀錄。每天會自動採樣一次，也可以在「設定」按「立即採樣」。"));
	}
}

/* ---------------------------------------------------------------- 設定 */

static void do_sample_now(void) { if (!sample_running) { sample_start(); toast("%s", _("正在採樣…")); } }

static int confirm_clear;
static void export_report(int pdf);
static void m_export(const Arg *a) { export_report(a->i); }
static int anon_on;

static void page_settings(cairo_t *cr, double cx, double cw)
{
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 26;
	txt(cr, x, y + 14, 24, 1, P.text, _("設定"));
	y += 56;
	double rowh = 56;
	card(cr, x, y, w, rowh * 3 + 8);
	double ry = y + 4;
	DrConf old = conf;
	/* 採樣頻率 */
	txt(cr, x + 20, ry + 19, 14, 0, P.text, _("採樣頻率"));
	txt(cr, x + 20, ry + 39, 12, 0, P.dim, _("採樣只讀幾個數字，約 0.1 秒，做完就結束，不常駐"));
	const char *iv[3] = { _("每天一次"), _("只在登入時"), _("關閉") };
	int ivi = conf.interval == 1 ? 0 : conf.interval == 2 ? 1 : 2;
	pm_font(cr, 13, 0);
	double sw_ = 0; for (int i = 0; i < 3; i++) sw_ += pm_textw(cr, iv[i]) + 26;
	if (segment(cr, x + w - sw_ - 24, ry + 12, 32, iv, 3, &ivi, 0)) conf.interval = ivi == 0 ? 1 : ivi == 1 ? 2 : 0;
	ry += rowh;
	/* 保留 */
	dr_fillc(cr, P.line, 1); cairo_rectangle(cr, x + 20, ry - 1, w - 40, 1); cairo_fill(cr);
	txt(cr, x + 20, ry + 19, 14, 0, P.text, _("歷史保留時間"));
	char b[160];
	snprintf(b, sizeof b, _("超過的紀錄會自動刪掉；檔案上限 %d MB"), conf.max_kb / 1024);
	txt(cr, x + 20, ry + 39, 12, 0, P.dim, b);
	static const int kd[4] = { 30, 90, 180, 365 };
	const char *kl[4] = { _("30 天"), _("90 天"), _("180 天"), _("1 年") };
	int ki = 2;
	for (int i = 0; i < 4; i++) if (conf.keep_days == kd[i]) ki = i;
	double kw = 0; for (int i = 0; i < 4; i++) kw += pm_textw(cr, kl[i]) + 26;
	if (segment(cr, x + w - kw - 24, ry + 12, 32, kl, 4, &ki, 0)) conf.keep_days = kd[ki];
	ry += rowh;
	/* 通知 */
	dr_fillc(cr, P.line, 1); cairo_rectangle(cr, x + 20, ry - 1, w - 40, 1); cairo_fill(cr);
	txt(cr, x + 20, ry + 19, 14, 0, P.text, _("嚴重問題時通知我"));
	txt(cr, x + 20, ry + 39, 12, 0, P.dim, _("磁碟快滿、有人一直猜密碼、重要服務失敗；同一件事 24 小時內最多通知一次"));
	toggle(cr, x + w - 24 - 42, ry + 16, &conf.notify);
	y += rowh * 3 + 8 + 14;
	card(cr, x, y, w, rowh * 2 + 8);
	ry = y + 4;
	txt(cr, x + 20, ry + 19, 14, 0, P.text, _("記錄吃資源的行程名稱"));
	txt(cr, x + 20, ry + 39, 12, 0, P.dim, _("預設關閉：只記錄數字摘要，不記行程名稱，也絕不記完整命令列"));
	toggle(cr, x + w - 24 - 42, ry + 16, &conf.names);
	ry += rowh;
	dr_fillc(cr, P.line, 1); cairo_rectangle(cr, x + 20, ry - 1, w - 40, 1); cairo_fill(cr);
	txt(cr, x + 20, ry + 19, 14, 0, P.text, _("資料位置"));
	const char *dd = dr_dir();
	txte(cr, x + 20, ry + 39, w - 200, 12, 0, P.dim, dd ? dd : "—");
	snprintf(b, sizeof b, _("%d 筆採樣、%d 次體檢、%d 次安全掃描，%ld KB"), H.ns, H.nc, H.nr, (H.bytes + 1023) / 1024);
	txtr(cr, x + w - 24, ry + 29, 12.5, 0, P.dim, b);
	if (memcmp(&old, &conf, sizeof conf)) { dr_conf_save(&conf); toast("%s", _("設定已儲存")); }
	y += rowh * 2 + 8 + 20;
	/* 動作 */
	if (button(cr, x, y, btn_w(cr, _("立即採樣")), 36, _("立即採樣"), B_NORMAL)) do_sample_now();
	double bx = x + btn_w(cr, _("立即採樣")) + 10;
	if (button(cr, bx, y, btn_w(cr, _("匯出 HTML")), 36, _("匯出 HTML"), B_NORMAL)) export_report(0);
	bx += btn_w(cr, _("匯出 HTML")) + 8;
	if (button(cr, bx, y, btn_w(cr, _("匯出 PDF")), 36, _("匯出 PDF"), B_NORMAL)) export_report(1);
	bx += btn_w(cr, _("匯出 PDF")) + 14;
	{
		const char *al = _("報告去識別化（遮蔽主機名稱、使用者名稱、IP 末段）");
		toggle(cr, bx, y + 6, &anon_on);
		txt(cr, bx + 52, y + 18, 13, 0, P.text, al);
	}
	y += 56;
	/* 清除歷史 */
	if (!confirm_clear) {
		if (button(cr, x, y, btn_w(cr, _("清除全部歷史…")), 36, _("清除全部歷史…"), B_NORMAL)) { confirm_clear = 1; pm_ui_redraw(U); }
	} else {
		txt(cr, x, y + 18, 13, 0, P.bad, _("要清除全部歷史紀錄嗎？這不能復原。"));
		double b1 = x + pm_textw(cr, _("要清除全部歷史紀錄嗎？這不能復原。")) + 16;
		if (button(cr, b1, y, 80, 36, _("取消"), B_NORMAL)) confirm_clear = 0;
		if (button(cr, b1 + 90, y, 100, 36, _("清除"), B_DANGER)) {
			char p[600];
			const char *d = dr_dir();
			if (d) { snprintf(p, sizeof p, "%s/history.log", d); unlink(p); snprintf(p, sizeof p, "%s/last-check.tsv", d); unlink(p); }
			load_history(); slot_dirty = 1; confirm_clear = 0; toast("%s", _("已清除歷史紀錄"));
		}
	}
	y += 64;
	ix_settings_section(cr, x, &y, w);
	para(cr, x, y, w, 12, P.dim, 19, _("所有資料只存在這台電腦，不會上傳。排程由 systemd 的使用者定時器負責（沒有的話，登入時與開啟這個程式時會補採樣）。"), 1);
}

#include "gui-report.h"
