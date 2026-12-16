/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-diag.h — 診斷頁：為什麼變慢？（背景執行緒量測 → 規則表 → 依可信度排序的原因與建議） */

typedef struct {
	pthread_t th;
	volatile int running, done;
	DrSnap snap;
	DrFindings f;
	int with_boot;
	int have;                 /* 有結果了 */
	time_t when;
} DiagJob;
static DiagJob dj;
static int diag_boot_opt;
static int diag_scroll, diag_content_h;

static void *diag_main(void *a)
{
	(void)a;
	dr_snap_collect(&dj.snap, NULL, dj.with_boot);   /* 量測的執行緒不碰歷史；基準與規則在主執行緒套用 */
	__atomic_store_n(&dj.done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void diag_start(void)
{
	if (dj.running) return;
	if (dj.have) dr_findings_free(&dj.f);
	memset(&dj, 0, sizeof dj);
	dj.running = 1;
	dj.with_boot = diag_boot_opt;
	if (pthread_create(&dj.th, NULL, diag_main, NULL)) dj.running = 0;
}

static int dj_busy(void) { return dj.running; }
static int dj_tick(void)
{
	if (dj.running && __atomic_load_n(&dj.done, __ATOMIC_ACQUIRE)) {
		pthread_join(dj.th, NULL);
		dj.running = 0; dj.have = 1; dj.when = time(NULL);
		dr_snap_baseline(&dj.snap, &H);
		dr_diagnose(&dj.snap, &dj.f);
		if (dj.with_boot) dr_boot_diagnose(&dj.snap, &dj.f);
		diag_scroll = 0;
		return 1;
	}
	return dj.running;
}

/* 捲動：滾輪（wheel_）改 *scroll，限制在內容高度內；畫右邊的捲軸 */
static int wheel_;
static void scroll_apply(int *scroll, int content_h, int view_h, double x_right, double top)
{
	int maxs = content_h - view_h;
	if (maxs < 0) maxs = 0;
	*scroll += wheel_ * 48;
	if (*scroll > maxs) *scroll = maxs;
	if (*scroll < 0) *scroll = 0;
	if (maxs > 0 && U && U->cr) {
		double th = (double)view_h * view_h / content_h;
		if (th < 36) th = 36;
		double ty = top + (double)*scroll / maxs * (view_h - th);
		box(U->cr, x_right - 8, ty, 5, th, 2.5, P.dim, 0.45);
	}
}

static void meter_box(cairo_t *cr, double x, double y, double w, const char *label, const char *val, double frac, unsigned col)
{
	txt(cr, x, y + 8, 12, 0, P.dim, label);
	txtr(cr, x + w, y + 8, 13, 1, P.text, val);
	box(cr, x, y + 22, w, 7, 3.5, P.dark ? 0x3a3a3d : 0xe8e8ec, 1);
	box(cr, x, y + 22, w * (frac < 0.02 && frac > 0 ? 0.02 : frac > 1 ? 1 : frac), 7, 3.5, col, 1);
}

/* 一則發現（診斷與安全總覽共用）：左邊色條、標題、嚴重度與可信度、證據、跟平常比、為什麼重要、怎麼處理、修正按鈕。draw＝0 只量高度 */
static void ix_hint_miner(void);   /* intrusion/gui-intr.h：切到入侵檢查頁並做一次輕量檢查 */
static double finding_card(cairo_t *cr, double x, double y, double w, const DrFinding *f, int draw, int show_conf)
{
	double pad = 20, tw = w - pad * 2 - 6, h = pad;
	double lh = 20;
	double eh = f->evidence[0] ? para(cr, 0, 0, tw, 12.5, P.dim, 19, f->evidence, 0) : 0;
	double bh = f->baseline[0] ? para(cr, 0, 0, tw, 12.5, P.accent, 19, f->baseline, 0) : 0;
	double wh = f->why[0] ? para(cr, 0, 0, tw, 12.5, P.dim, 19, f->why, 0) : 0;
	double ah = f->advice[0] ? para(cr, 0, 0, tw - 4, 13, P.text, lh, f->advice, 0) : 0;
	int fadm = 0, fcan = fix_can_dr(f->fix, f->fix_arg, &fadm);
	int showfix = fcan != 0, manual = !fcan;
	double th = 26;
	int showintr = !strcmp(f->id, "cpu.hog");   /* 診斷頁的「處理器吃重」跟入侵檢查的挖礦偵測互相指引 */
	h += (showintr ? 44 : 0) + th + (eh ? eh + 6 : 0) + (bh ? bh + 4 : 0) + (wh ? wh + 8 : 0) + (ah ? ah + 8 : 0) + (showfix ? 46 : manual ? fix_note_h() : 0) + pad - 6;
	if (!draw) return h;
	card(cr, x, y, w, h);
	unsigned col = sev_col(f->sev);
	box(cr, x, y + 12, 4, h - 24, 2, col, 1);
	double yy = y + pad;
	/* 嚴重度標籤 */
	char sv[40];
	snprintf(sv, sizeof sv, "%s", dr_sev_name(f->sev));
	pm_font(cr, 11.5, 1);
	double sw_ = pm_textw(cr, sv) + 16;
	box(cr, x + pad + 6, yy, sw_, 22, 11, col, 0.16);
	txtc(cr, x + pad + 6 + sw_ / 2, yy + 11, 11.5, 1, col, sv);
	double tx = x + pad + 6 + sw_ + 12;
	txte(cr, tx, yy + 11, w - (tx - x) - pad - (show_conf ? 150 : 0), 15, 1, P.text, f->title);
	if (show_conf) {
		char cb[40];
		snprintf(cb, sizeof cb, _("可信度 %d%%"), f->conf);
		pm_font(cr, 12, 0);
		double cw = pm_textw(cr, cb);
		txtr(cr, x + w - pad, yy + 11, 12, 0, P.dim, cb);
		box(cr, x + w - pad - cw - 70, yy + 8, 56, 6, 3, P.dark ? 0x3a3a3d : 0xe8e8ec, 1);
		box(cr, x + w - pad - cw - 70, yy + 8, 56 * f->conf / 100.0, 6, 3, col, 1);
	}
	yy += th;
	if (eh) { para(cr, x + pad + 6, yy, tw, 12.5, P.dim, 19, f->evidence, 1); yy += eh + 6; }
	if (bh) { para(cr, x + pad + 6, yy, tw, 12.5, P.accent, 19, f->baseline, 1); yy += bh + 4; }
	if (wh) { yy += 4; para(cr, x + pad + 6, yy, tw, 12.5, P.dim, 19, f->why, 1); yy += wh + 4; }
	if (ah) { para(cr, x + pad + 6, yy, tw - 4, 13, P.text, lh, f->advice, 1); yy += ah + 8; }
	if (showfix) {
		const char *fl = fcan == 1 ? FIX_OK_LABEL : f->fix_label;
		double bw = btn_w(cr, fl) + 6;
		if (button(cr, x + pad + 6, yy, bw, 34, fl, fcan == 1 ? B_PRIMARY : B_GHOST)) { fix_ask_dr(f->fix_label, f->fix, f->fix_arg); pm_ui_redraw(U); }
		if (fcan == 1 && fadm) fix_draw_admin_tag(cr, x + pad + 6 + bw + 14, yy, 34);
		yy += 46;
	} else if (manual) { fix_draw_manual(cr, x + pad + 6, yy); yy += fix_note_h(); }
	if (showintr) {
		const char *hl = _("這是不是挖礦程式？到「入侵檢查」看看");
		double hw = btn_w(cr, hl) + 6;
		if (button(cr, x + pad + 6, yy, hw, 34, hl, B_GHOST)) ix_hint_miner();
	}
	return h;
}

static void page_diag(cairo_t *cr, double cx, double cw)
{
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 26;
	double top = y;
	txt(cr, x, y + 14, 24, 1, P.text, _("診斷"));
	const char *lbl = dj.running ? _("正在診斷…") : (dj.have ? _("重新診斷") : _("開始診斷"));
	double bw = btn_w(cr, lbl) + 12;
	if (button(cr, x + w - bw, y, bw, 34, lbl, dj.running ? B_NORMAL : B_PRIMARY) && !dj.running) { diag_start(); pm_ui_redraw(U); }
	{
		const char *ol = _("一併分析開機");
		pm_font(cr, 13, 0);
		double ow = pm_textw(cr, ol);
		double tx = x + w - bw - 18 - ow;
		txt(cr, tx, y + 17, 13, 0, P.text, ol);
		toggle(cr, tx - 52, y + 5, &diag_boot_opt);
	}
	y += 52;
	int view_h = H_ - 24;
	double yy = y - diag_scroll;
	cairo_save(cr);
	cairo_rectangle(cr, cx, y - 6, cw, H_ - y + 6);
	cairo_clip(cr);
	clip_top_ = y - 6;
	if (!dj.have && !dj.running) {
		card(cr, x, yy, w, 150);
		txt(cr, x + 24, yy + 36, 17, 1, P.text, _("電腦怎麼突然變慢了？"));
		para(cr, x + 24, yy + 54, w - 48, 13, P.dim, 21, _("按「開始診斷」：會花約 1 秒量一次處理器、記憶體、硬碟讀寫、溫度、背景工作與服務，\n再跟這台電腦自己的歷史比較，列出最可能的原因（依可信度排序）和建議。\n診斷只讀系統資訊，不會改任何設定；要修正的地方都會先問你。"), 1);
		diag_content_h = 200;
	} else if (dj.running) {
		card(cr, x, yy, w, 100);
		txt(cr, x + 24, yy + 36, 16, 1, P.text, _("正在量測…"));
		txt(cr, x + 24, yy + 64, 13, 0, P.dim, _("處理器與硬碟讀寫要量一小段時間，請稍等一下。"));
		diag_content_h = 140;
	} else {
		const DrSnap *s = &dj.snap;
		/* 目前狀況 */
		double mh = 118;
		card(cr, x, yy, w, mh);
		txt(cr, x + 20, yy + 24, 14, 1, P.text, _("現在的狀況"));
		char when[64];
		fmt_when(dj.when, when, sizeof when);
		txtr(cr, x + w - 20, yy + 24, 12, 0, P.dim, when);
		double mw = (w - 40 - 3 * 28) / 4.0, my = yy + 44;
		char v[48];
		snprintf(v, sizeof v, "%.0f%%", s->cpu_busy);
		meter_box(cr, x + 20, my, mw, _("處理器"), v, s->cpu_busy / 100, s->cpu_busy > 85 ? P.bad : s->cpu_busy > 60 ? P.warn : P.good);
		snprintf(v, sizeof v, "%.0f%%", s->iowait);
		meter_box(cr, x + 20 + (mw + 28), my, mw, _("硬碟等待"), v, s->iowait / 50, s->iowait > 30 ? P.bad : s->iowait > 15 ? P.warn : P.good);
		double mp = s->mem_total > 0 ? 100.0 * (s->mem_total - s->mem_avail) / s->mem_total : 0;
		snprintf(v, sizeof v, "%.0f%%", mp);
		meter_box(cr, x + 20 + (mw + 28) * 2, my, mw, _("記憶體使用"), v, mp / 100, mp > 90 ? P.bad : mp > 75 ? P.warn : P.good);
		snprintf(v, sizeof v, "%.1f", s->load1);
		meter_box(cr, x + 20 + (mw + 28) * 3, my, mw, _("負載（核心數 ×1 是滿載）"), v, s->load1 / (s->ncpu * 2.0), s->load1 > s->ncpu * 1.5 ? P.bad : s->load1 > s->ncpu ? P.warn : P.good);
		char note[200];
		if (s->base_n) snprintf(note, sizeof note, _("已跟這台電腦的歷史比較（%d 筆採樣、%d 天）"), s->base_n, s->base_days);
		else snprintf(note, sizeof note, "%s", _("還沒有歷史資料，沒有跟平常比較；每天自動採樣，過幾天就會有"));
		txt(cr, x + 20, yy + mh - 16, 12, 0, P.dim, note);
		yy += mh + 14;
		if (!dj.f.n) {
			card(cr, x, yy, w, 92);
			dot(cr, x + 34, yy + 46, 9, P.good);
			txt(cr, x + 58, yy + 38, 16, 1, P.text, _("目前看不出明顯的原因"));
			txt(cr, x + 58, yy + 62, 13, 0, P.dim, _("處理器、記憶體、硬碟、溫度、背景工作與服務都在正常範圍。如果還是覺得慢，請在慢的時候再診斷一次。"));
			yy += 106;
		}
		for (int i = 0; i < dj.f.n; i++) {
			double hh = finding_card(cr, x, yy, w, &dj.f.f[i], 0, 1);
			if (yy + hh > 0 && yy < H_) finding_card(cr, x, yy, w, &dj.f.f[i], 1, 1);
			yy += hh + 12;
		}
		if (dj.f.n) {
			char b[200];
			snprintf(b, sizeof b, "%s", _("排序依「可信度 × 嚴重度」；證據只含數字與行程名稱，沒有命令列與路徑。"));
			txt(cr, x, yy + 10, 12, 0, P.dim, b);
			yy += 30;
		}
		diag_content_h = (int)(yy + diag_scroll - y) + 40;
	}
	cairo_restore(cr);
	clip_top_ = 0;
	scroll_apply(&diag_scroll, diag_content_h, view_h - (int)(y - top), cx + cw, y);
}
