/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-check.h — 體檢頁：八類電腦健康檢查（用 libpomelo 的檢查引擎 pm_check_run，不另寫一份）、逐類逐項結果、
 * 修正按鈕（確認＋pkexec 沿用 gui-fix.h／pm_check_fix_*）、立即體檢與進度、結果匯出、病毒掃描與套件清單（SBOM／CVE）的狀態與入口。
 * 這一頁取代原本系統設定的「健康檢查」頁與網路設定的「檢查網路」頁（--page check／network）。 */

static PmReport *crep[PM_CHK_NCAT];            /* 各類最近一次的報告（主執行緒擁有；工作執行緒做好才換進來） */
static long cat_ms[PM_CHK_NCAT];
static time_t cat_at[PM_CHK_NCAT];
static int ccat = -1;                           /* 正在看哪一類（-1＝總覽） */
static int cshow_ok;                            /* 詳細頁：展開「沒有問題」的項目 */
static int cscroll, ccontent_h;

typedef struct {
	pthread_t th;
	volatile int running;
	volatile int want[PM_CHK_NCAT];             /* 要跑的類別 */
	volatile int finished[PM_CHK_NCAT];         /* 跑完了，等主執行緒收 */
	PmReport out[PM_CHK_NCAT];
	long ms[PM_CHK_NCAT];
	int flags;
	int all;                                    /* 這一輪是八類全跑（跑完要記進歷史） */
	volatile int cur;
} CheckQ;
static CheckQ cq;

static void *checkq_main(void *a)
{
	(void)a;
	for (int k = 0; k < PM_CHK_NCAT; k++) {
		if (!cq.want[k]) continue;
		cq.cur = k;
		dr_check_run(k, &cq.out[k], k == PM_CHK_SECURITY ? cq.flags : 0);
		__atomic_store_n(&cq.finished[k], 1, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&cq.running, 0, __ATOMIC_RELEASE);
	return NULL;
}

/* mask：要跑的類別（位元）；admin＝安全性類也跑需要管理員的項目 */
static void checkq_start(unsigned mask, int admin)
{
	if (cq.running) { toast("%s", _("還在檢查中，請稍等")); return; }
	if (cq.th) { pthread_join(cq.th, NULL); cq.th = 0; }
	cq.flags = admin ? PM_CHK_ADMIN : 0;
	cq.all = mask == (1u << PM_CHK_NCAT) - 1;
	for (int k = 0; k < PM_CHK_NCAT; k++) { cq.want[k] = !!(mask >> k & 1); cq.finished[k] = 0; }
	cq.running = 1;
	if (pthread_create(&cq.th, NULL, checkq_main, NULL)) { cq.running = 0; cq.th = 0; toast("%s", _("無法開始體檢")); }
}

static int checkq_busy(void) { return cq.running; }

static int checkq_tick(void)
{
	int ch = 0;
	for (int k = 0; k < PM_CHK_NCAT; k++) {
		if (!cq.want[k] || !__atomic_load_n(&cq.finished[k], __ATOMIC_ACQUIRE)) continue;
		cq.want[k] = 0;
		if (crep[k]) { pm_report_free(crep[k]); free(crep[k]); }
		crep[k] = malloc(sizeof *crep[k]);
		*crep[k] = cq.out[k];
		cat_ms[k] = crep[k]->ms;
		cat_at[k] = time(NULL);
		ch = 1;
		int left = 0;
		for (int j = 0; j < PM_CHK_NCAT; j++) left |= cq.want[j];
		if (!left && cq.all) {
			/* 八類都跑完了：整理成摘要與項目，記進歷史（跟排程的完整體檢同一份） */
			PmReport reps[PM_CHK_NCAT];
			int have[PM_CHK_NCAT];
			for (int j = 0; j < PM_CHK_NCAT; j++) { have[j] = crep[j] != NULL; if (crep[j]) reps[j] = *crep[j]; }
			DrCheck ck;
			DrItem *it = NULL;
			int n = 0;
			dr_check_finish(reps, have, 0, &ck, &it, &n, 1);
			free(items);
			items = it; nitems = n; items_ts = ck.ts;
			const char *d = dr_dir();
			dr_hist_free(&H);
			if (d) dr_store_load(d, &H, 0);
			toast(_("體檢完成：分數 %d"), ck.score);
			cq.all = 0;
		}
	}
	if (cq.th && !cq.running) { pthread_join(cq.th, NULL); cq.th = 0; }
	return ch || cq.running;
}

static void export_check_results(void)
{
	const char *home = getenv("HOME");
	char dir[500], path[700];
	snprintf(dir, sizeof dir, "%s/Downloads", home ? home : ".");
	if (access(dir, W_OK)) snprintf(dir, sizeof dir, "%s", home ? home : ".");
	struct tm tm;
	localtime_r(&now_, &tm);
	snprintf(path, sizeof path, "%s/pomelo-check-%04d%02d%02d.txt", dir, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
	FILE *f = fopen(path, "w");
	if (!f) { toast("%s", _("匯出失敗")); return; }
	int n = 0;
	for (int k = 0; k < PM_CHK_NCAT; k++) if (crep[k]) { if (n++) fputc('\n', f); pm_report_text(crep[k], f); }
	fclose(f);
	toast(n ? _("已匯出：%s") : _("還沒有結果可以匯出"), path);
}

/* ---- 畫面 ---- */

static int level_of(const PmReport *r)
{
	int w = PM_CHK_OK, allskip = 1;
	for (int i = 0; i < r->n; i++) { if (r->c[i].level != PM_CHK_SKIP) allskip = 0; if (r->c[i].level != PM_CHK_SKIP && r->c[i].level > w) w = r->c[i].level; }
	return allskip ? PM_CHK_SKIP : w;
}

static void cat_summary(const PmReport *r, char *out, size_t n)
{
	int bad = pm_report_count(r, PM_CHK_BAD), warn = pm_report_count(r, PM_CHK_WARN), info = pm_report_count(r, PM_CHK_INFO);
	if (level_of(r) == PM_CHK_SKIP) snprintf(out, n, "%s", _("這台電腦不適用"));
	else if (bad) snprintf(out, n, _("%d 個問題、%d 個注意"), bad, warn);
	else if (warn) snprintf(out, n, _("%d 個建議注意"), warn);
	else if (info) snprintf(out, n, _("沒有問題（%d 則提醒）"), info);
	else snprintf(out, n, "%s", _("沒有問題"));
}

static void tile_icon(cairo_t *cr, double x, double y, double s, int cat, unsigned col)
{
	box(cr, x, y, s, s, s * 0.24, col, 1);
	static const char *const badge[PM_CHK_NCAT] = { "網", "安", "更", "穩", "服", "慢", "硬", "電" };   /* 圖示：每類一個字（網路、安全、更新、穩定、服務、變慢、硬體、電池） */
	txtc(cr, x + s / 2, y + s / 2, s * 0.5, 1, 0xffffff, badge[cat]);
}

static unsigned chk_col(int lv) { return lv == PM_CHK_SKIP ? P.dim : level_col(lv); }

static void check_detail(cairo_t *cr, double cx, double cw)
{
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 22, top = y;
	const PmReport *r = crep[ccat];
	if (button(cr, x - 8, y, btn_w(cr, _("‹ 體檢")), 32, _("‹ 體檢"), B_GHOST)) { ccat = -1; cscroll = 0; pm_ui_redraw(U); return; }
	y += 40;
	txt(cr, x, y + 12, 24, 1, P.text, pm_check_cat_name(ccat));
	const char *rl = _("重新檢查");
	double bw = btn_w(cr, rl) + 8;
	if (button(cr, x + w - bw, y - 2, bw, 34, rl, B_NORMAL) && !cq.running) { checkq_start(1u << ccat, 0); pm_ui_redraw(U); }
	if (ccat == PM_CHK_SECURITY && r && !r->admin) {
		const char *al = _("也檢查（需要管理員密碼）");
		double aw = btn_w(cr, al) + 8;
		if (button(cr, x + w - bw - 10 - aw, y - 2, aw, 34, al, B_NORMAL) && !cq.running) { checkq_start(1u << ccat, 1); pm_ui_redraw(U); }
	}
	y += 50;
	if (!r || (cq.running && cq.want[ccat])) {
		card(cr, x, y, w, 90);
		txt(cr, x + 24, y + 36, 16, 1, P.text, cq.running ? _("正在檢查…") : _("排隊中…"));
		txt(cr, x + 24, y + 62, 13, 0, P.dim, _("只會讀取，不會修改任何設定"));
		return;
	}
	char sm[160];
	cat_summary(r, sm, sizeof sm);
	int lv = level_of(r);
	card(cr, x, y, w, 64);
	dot(cr, x + 30, y + 32, 9, chk_col(lv));
	txt(cr, x + 52, y + 24, 16, 1, chk_col(lv), sm);
	char b[120], when[40];
	fmt_when(cat_at[ccat], when, sizeof when);
	snprintf(b, sizeof b, _("檢查時間 %s　花了 %.1f 秒　只會讀取，要修改之前都會先問你"), when, r->ms / 1000.0);
	txt(cr, x + 52, y + 46, 12, 0, P.dim, b);
	y += 78;
	int view_h = H_ - 24;
	double yy = y - cscroll;
	cairo_save(cr);
	cairo_rectangle(cr, cx, y - 6, cw, H_ - y + 6);
	cairo_clip(cr);
	clip_top_ = y - 6;
	int nok = 0;
	for (int pass = 0; pass < 2; pass++)
		for (int lvl = PM_CHK_BAD; lvl >= PM_CHK_OK; lvl--) {
			for (int i = 0; i < r->n; i++) {
				const PmCheck *c = &r->c[i];
				if (c->level != lvl) continue;
				int ok = lvl == PM_CHK_OK || lvl == PM_CHK_SKIP;
				if ((pass == 0) == ok) continue;
				if (ok && !cshow_ok) { nok++; continue; }
				double tw = w - 60, ph = 0;
				int fadm = 0, fcan = ok ? 0 : fix_can_pc(c, &fadm);
				int showfix = fcan != 0, manual = !ok && !fcan;
				const char *adv = c->advice[0] ? c->advice : (manual && c->level >= PM_CHK_INFO && c->level <= PM_CHK_BAD ? pm_check_hint(c) : "");
				if (c->detail[0]) ph += para(cr, 0, 0, tw, 12.5, P.dim, 19, c->detail, 0) + 4;
				if (adv[0]) ph += para(cr, 0, 0, tw, 12.5, P.text, 19, adv, 0) + 4;
				double h = 20 + 24 + ph + (showfix ? 44 : manual ? fix_note_h() : 0) + 14;
				if (yy + h > 0 && yy < H_) {
					card(cr, x, yy, w, h);
					box(cr, x, yy + 12, 4, h - 24, 2, chk_col(lvl), 1);
					dot(cr, x + 30, yy + 32, 6, chk_col(lvl));
					txte(cr, x + 48, yy + 32, w - 70, 14, 1, P.text, c->title);
					double py = yy + 48;
					if (c->detail[0]) py += para(cr, x + 48, py, tw, 12.5, P.dim, 19, c->detail, 1) + 4;
					if (adv[0]) py += para(cr, x + 48, py, tw, 12.5, P.text, 19, adv, 1) + 4;
					if (showfix) {
						const char *fl = fcan == 1 ? FIX_OK_LABEL : c->fix_label;
						double fw_ = btn_w(cr, fl) + 6;
						if (button(cr, x + 48, py + 4, fw_, 34, fl, fcan == 1 ? B_PRIMARY : B_GHOST)) { fix_ask_pc(c); fix_origin_cat = ccat; pm_ui_redraw(U); }
						if (fcan == 1 && fadm) fix_draw_admin_tag(cr, x + 48 + fw_ + 14, py + 4, 34);
					} else if (manual) fix_draw_manual(cr, x + 48, py);
				}
				yy += h + 10;
			}
			if (pass == 1 && lvl == PM_CHK_OK) break;
		}
	if (nok || cshow_ok) {
		char t[100];
		if (!cshow_ok) snprintf(t, sizeof t, _("另外 %d 項沒有問題（點一下展開）"), nok);
		else snprintf(t, sizeof t, "%s", _("收起沒有問題的項目"));
		if (button(cr, x, yy, btn_w(cr, t) + 10, 34, t, B_GHOST)) { cshow_ok = !cshow_ok; pm_ui_redraw(U); }
		yy += 44;
	}
	cairo_restore(cr);
	clip_top_ = 0;
	ccontent_h = (int)(yy + cscroll - y) + 30;
	scroll_apply(&cscroll, ccontent_h, view_h - (int)(y - top), cx + cw, y);
}

static void page_check(cairo_t *cr, double cx, double cw)
{
	static int first = 1;
	if (first) {
		first = 0;
		if (g_check_cat && pm_check_cat_from_id(g_check_cat) >= 0) {
			ccat = pm_check_cat_from_id(g_check_cat);
			if (!crep[ccat]) checkq_start(1u << ccat, 0);
			cshow_ok = ccat == PM_CHK_NETWORK;   /* 網路檢查要看從近到遠每一段的結果，全部展開 */
		}
	}
	if (ccat >= 0) { check_detail(cr, cx, cw); return; }
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 26;
	txt(cr, x, y + 14, 24, 1, P.text, _("體檢"));
	const char *lbl = cq.running ? _("正在體檢…") : _("立即體檢");
	double bw = btn_w(cr, lbl) + 12;
	if (button(cr, x + w - bw, y, bw, 34, lbl, cq.running ? B_NORMAL : B_PRIMARY) && !cq.running) { checkq_start((1u << PM_CHK_NCAT) - 1, 0); pm_ui_redraw(U); }
	const char *el = _("匯出結果");
	double ew = btn_w(cr, el);
	if (button(cr, x + w - bw - 10 - ew, y, ew, 34, el, B_NORMAL)) { export_check_results(); pm_ui_redraw(U); }
	y += 54;
	/* 摘要（以下可以捲動：整段平移，滑鼠座標也跟著平移） */
	double ytop = y, saved_my = my_;
	cairo_save(cr);
	cairo_rectangle(cr, cx, ytop - 6, cw, H_ - ytop + 6);
	cairo_clip(cr);
	cairo_translate(cr, 0, -cscroll);
	my_ += cscroll;
	clip_top_ = ytop - 6 + cscroll;
	int done = 0, bad = 0, warn = 0, worst = PM_CHK_OK;
	for (int k = 0; k < PM_CHK_NCAT; k++) {
		if (!crep[k]) continue;
		done++;
		bad += pm_report_count(crep[k], PM_CHK_BAD);
		warn += pm_report_count(crep[k], PM_CHK_WARN);
		int l = level_of(crep[k]);
		if (l != PM_CHK_SKIP && l > worst) worst = l;
	}
	double hh = 86;
	card(cr, x, y, w, hh);
	char t[160], sub[200];
	if (cq.running) {
		snprintf(t, sizeof t, _("正在檢查：%s…"), cq.cur < PM_CHK_NCAT ? pm_check_cat_name(cq.cur) : "");
		snprintf(sub, sizeof sub, _("已經完成 %d／%d 類；做完的可以先點進去看"), done, PM_CHK_NCAT);
		box(cr, x + 24, y + hh - 18, w - 48, 6, 3, P.dark ? 0x3a3a3d : 0xe8e8ec, 1);
		box(cr, x + 24, y + hh - 18, (w - 48) * (done + 0.5) / PM_CHK_NCAT, 6, 3, P.accent, 1);
		dot(cr, x + 34, y + 30, 9, P.accent);
	} else if (!done) {
		snprintf(t, sizeof t, "%s", _("檢查這台電腦"));
		snprintf(sub, sizeof sub, "%s", _("網路、安全性、更新、系統穩定、服務、效能、硬體與電池；按「立即體檢」，大約 20 秒到兩分鐘"));
		dot(cr, x + 34, y + 30, 9, P.accent);
	} else {
		if (bad) snprintf(t, sizeof t, _("找到 %d 個需要處理的問題"), bad);
		else if (warn) snprintf(t, sizeof t, _("有 %d 個地方建議注意"), warn);
		else snprintf(t, sizeof t, "%s", _("電腦狀況良好"));
		snprintf(sub, sizeof sub, _("已檢查 %d／%d 類　只會讀取，要修改之前都會先問你"), done, PM_CHK_NCAT);
		dot(cr, x + 34, y + 30, 9, chk_col(worst));
	}
	txt(cr, x + 56, y + 30, 18, 1, P.text, t);
	txt(cr, x + 56, y + 56, 12.5, 0, P.dim, sub);
	y += hh + 14;
	/* 八類 */
	double gap = 14, tw = (w - gap) / 2, th = 70;
	for (int k = 0; k < PM_CHK_NCAT; k++) {
		double tx = x + (k % 2) * (tw + gap), ty = y + (k / 2) * (th + gap);
		int hv = hov(tx, ty, tw, th);
		card(cr, tx, ty, tw, th);
		if (hv) box(cr, tx, ty, tw, th, 11.5, P.hover, 0.5);
		int lv = crep[k] ? level_of(crep[k]) : PM_CHK_SKIP;
		tile_icon(cr, tx + 16, ty + 12, 46, k, crep[k] ? chk_col(lv) : (cq.running && cq.want[k] ? P.accent : P.dim));
		txt(cr, tx + 76, ty + 24, 15, 1, P.text, pm_check_cat_name(k));
		char s2[120];
		if (crep[k]) cat_summary(crep[k], s2, sizeof s2);
		else snprintf(s2, sizeof s2, "%s", cq.running && cq.want[k] ? (cq.cur == k ? _("檢查中…") : _("排隊中…")) : _("還沒檢查"));
		txte(cr, tx + 76, ty + 48, tw - 92, 12.5, 0, crep[k] ? chk_col(lv) : P.dim, s2);
		if (clk(tx, ty, tw, th)) {
			ccat = k; cscroll = 0; cshow_ok = k == PM_CHK_NETWORK;
			if (!crep[k] && !cq.running) checkq_start(1u << k, 0);
			pm_ui_redraw(U);
		}
	}
	y += 4 * (th + gap) + 4;
	/* 病毒掃描與套件清單：完整畫面在左邊的「病毒掃描」「套件與漏洞」分頁，這裡只放狀態與入口 */
	double ah = 96;
	card(cr, x, y, w, ah);
	txt(cr, x + 20, y + 26, 15, 1, P.text, _("病毒掃描"));
	long last = pm_conf_int("virus.last_scan", 0), found = pm_conf_int("virus.last_found", 0);
	char vs[200];
	if (!last) snprintf(vs, sizeof vs, "%s", _("還沒有掃描過（用 ClamAV，在本機掃描，可選資料夾；要幾分鐘）"));
	else { char d[40]; time_t lt = last; fmt_when(lt, d, sizeof d); snprintf(vs, sizeof vs, found ? _("上次掃描 %s：找到 %ld 個可疑的檔案") : _("上次掃描 %s：沒有發現病毒"), d, found); }
	txt(cr, x + 20, y + 48, 12.5, 0, found ? P.bad : P.dim, vs);
	const char *vb = _("開啟病毒掃描");
	if (button(cr, x + 20, y + ah - 40, btn_w(cr, vb), 30, vb, B_NORMAL)) { tab = T_VIRUS; U->scroll = 0; pm_ui_redraw(U); }
	y += ah + 14;
	double sh = 96;
	card(cr, x, y, w, sh);
	txt(cr, x + 20, y + 26, 15, 1, P.text, _("套件清單與已知漏洞"));
	char sb_t[240];
	if (sb && sb->matched) snprintf(sb_t, sizeof sb_t, _("%d 個套件；%d 個套件有已知漏洞（%d 個已有更新可裝）"), sb->n, sb->nvuln_pkgs, sb->nfix_pkgs);
	else if (sb) snprintf(sb_t, sizeof sb_t, _("%d 個套件；還沒有漏洞資料，到「套件與漏洞」按「下載漏洞資料」（之後都在本機比對）"), sb->n);
	else snprintf(sb_t, sizeof sb_t, "%s", _("套件名、版本、授權，加上跟發行版漏洞資料的比對（資料只在本機）"));
	txte(cr, x + 20, y + 48, w - 40, 12.5, 0, P.dim, sb_t);
	const char *l5 = _("開啟套件與漏洞");
	if (button(cr, x + 20, y + sh - 40, btn_w(cr, l5), 30, l5, B_NORMAL)) { tab = T_SBOM; U->scroll = 0; pm_ui_redraw(U); }
	y += sh + 24;
	cairo_restore(cr);
	my_ = saved_my;
	clip_top_ = 0;
	ccontent_h = (int)(y - ytop);
	scroll_apply(&cscroll, ccontent_h, H_ - (int)ytop - 8, cx + cw, ytop);
}
