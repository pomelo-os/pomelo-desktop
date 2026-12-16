/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-harden.h — 「安全強化」頁：列出每一項（檔案、為什麼、可能的副作用、目前狀態），勾選後「套用」→ 確認視窗 → 同意一次 → 管理員密碼（pkexec）。
 * 備份與一鍵還原、歷史紀錄；第三層（需要自己決定的）只說明、沒有按鈕。
 *
 * 規則：
 *  - 「套用」按鈕只在「這台電腦真的能處理」而且有勾選項目時才出現（偵測：HD_OFF／HD_WARN 且 can_apply）；不能處理的（不適用、同名檔案不是我們的）不畫勾選框，寫原因與建議。
 *  - 有警告的項目（例如有人正在用 SSH 連進來時的防火牆）預設不勾選，要自己勾；勾了之後確認視窗會多一行紅色警告，管理員那一份才會收到 --confirm-risk。
 *  - 所有寫入都經過確認視窗；程式與小柚不能代按。按「同意處理」之後，系統再問一次管理員密碼（polkit 動作 tw.fedora.pomelo.doctor-harden，每次都問）。
 *  - 套用／還原在背景執行緒跑（等密碼的時候畫面不會卡住）。 */

typedef struct {
	pthread_t th;
	volatile int running, done;
	char op[12], ids[420];
	int risk, rc;
	char *out;
} HdJob;
static HdJob hj;
static DrHard hd[DR_HARD_MAX];
static int hd_n, hd_loaded, hd_want, hd_sel[DR_HARD_MAX], hd_level = 1, hd_scroll, hd_content_h;
static char *hd_last_out;      /* 上一次套用／還原的結果（ITEM 行） */
static char hd_last_op[12];
static int hd_last_rc = -1;

typedef struct { int on; char op[12], ids[420]; int risk, n; char title[DR_HARD_MAX][256], what[DR_HARD_MAX][800]; } HdAsk;
static HdAsk hd_ask;

static int hd_modal_open(void) { return hd_ask.on; }
static int hd_busy(void) { return hj.running; }

static void hd_preselect(void)
{
	for (int i = 0; i < hd_n; i++) hd_sel[i] = hd[i].can_apply && hd[i].status == HD_OFF && hd[i].level <= hd_level + 1;
}

static void hd_refresh(void)
{
	int keep[DR_HARD_MAX];
	char ids[DR_HARD_MAX][24];
	int old = hd_n;
	for (int i = 0; i < old; i++) { keep[i] = hd_sel[i]; snprintf(ids[i], 24, "%s", hd[i].id); }
	hd_n = dr_hard_detect(hd, DR_HARD_MAX);
	hd_preselect();
	if (old)   /* 重新偵測：保留使用者的勾選（還能處理的才算） */
		for (int i = 0; i < hd_n; i++)
			for (int k = 0; k < old; k++) if (!strcmp(hd[i].id, ids[k])) hd_sel[i] = keep[k] && hd[i].can_apply && (hd[i].status == HD_OFF || hd[i].status == HD_WARN);
	hd_loaded = 1;
}

static int hd_nsel(void) { int n = 0; for (int i = 0; i < hd_n; i++) if (hd_sel[i] && hd[i].can_apply) n++; return n; }
static int hd_nrestorable(void) { int n = 0; for (int i = 0; i < hd_n; i++) if (hd[i].restorable) n++; return n; }

static void *hd_main(void *a)
{
	(void)a;
	hj.rc = dr_hard_run_admin(hj.op, hj.ids, hj.risk, &hj.out);
	if (hj.rc != 126 && hj.rc != 127 && hj.out) dr_hard_record_output(hj.out, hj.op, "gui");
	__atomic_store_n(&hj.done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void hd_start(const char *op, const char *ids, int risk)
{
	if (hj.running) return;
	memset(&hj, 0, sizeof hj);
	snprintf(hj.op, sizeof hj.op, "%s", !strcmp(op, "restore") ? "restore" : "apply");
	snprintf(hj.ids, sizeof hj.ids, "%s", ids);
	hj.risk = risk;
	hj.running = 1;
	if (pthread_create(&hj.th, NULL, hd_main, NULL)) { hj.running = 0; toast("%s", _("無法開始")); }
}

static int hd_tick(void)
{
	if (hj.running && __atomic_load_n(&hj.done, __ATOMIC_ACQUIRE)) {
		pthread_join(hj.th, NULL);
		hj.running = 0;
		free(hd_last_out);
		hd_last_out = hj.out;
		hj.out = NULL;
		snprintf(hd_last_op, sizeof hd_last_op, "%s", hj.op);
		hd_last_rc = hj.rc;
		if (hj.rc == 126 || hj.rc == 127) toast("%s", _("已取消（沒有取得管理員權限），沒有做任何事"));
		else if (hd_last_out && strstr(hd_last_out, "\tfail\t")) toast("%s", _("有項目沒有成功，詳細請看下面的結果"));
		else toast("%s", !strcmp(hj.op, "restore") ? _("已還原") : _("已套用"));
		const char *d = dr_dir();
		dr_hist_free(&H);
		if (d) dr_store_load(d, &H, 0);
		hd_refresh();
		return 1;
	}
	return hj.running;
}

/* ---------------------------------------------------------------- 確認視窗 */

static void hd_ask_open(const char *op, int only_idx)
{
	if (hj.running) { toast("%s", _("還有一個動作正在進行")); return; }
	memset(&hd_ask, 0, sizeof hd_ask);
	int restore = !strcmp(op, "restore");
	for (int i = 0; i < hd_n; i++) {
		int pick = restore ? (hd[i].restorable && (only_idx < 0 || only_idx == i)) : (hd_sel[i] && hd[i].can_apply);
		if (!pick) continue;
		size_t l = strlen(hd_ask.ids);
		snprintf(hd_ask.ids + l, sizeof hd_ask.ids - l, "%s%s", l ? "," : "", hd[i].id);
		snprintf(hd_ask.title[hd_ask.n], sizeof hd_ask.title[0], "%s", hd[i].title);
		snprintf(hd_ask.what[hd_ask.n], sizeof hd_ask.what[0], "%s", hd[i].what);
		if (!restore && hd[i].status == HD_WARN) hd_ask.risk = 1;
		hd_ask.n++;
	}
	if (!hd_ask.n) return;
	snprintf(hd_ask.op, sizeof hd_ask.op, "%s", restore ? "restore" : "apply");
	hd_ask.on = 1;
	if (restore && only_idx < 0) hd_ask.ids[0] = 0;   /* 全部還原：不指定項目 */
}

static void hd_draw_modal(cairo_t *cr)
{
	if (!hd_ask.on) return;
	int restore = !strcmp(hd_ask.op, "restore");
	dr_fillc(cr, 0x000000, P.dark ? 0.55 : 0.32);
	cairo_rectangle(cr, 0, 0, W_, H_);
	cairo_fill(cr);
	double w = 600, pad = 24;
	char q[200];
	if (restore) snprintf(q, sizeof q, hd_ask.ids[0] ? _("要還原這 %d 項嗎？") : _("要還原全部 %d 項嗎？"), hd_ask.n);
	else snprintf(q, sizeof q, _("要套用這 %d 項安全設定嗎？"), hd_ask.n);
	const char *tail = restore ? _("會照備份把檔案、權限與服務改回套用之前的樣子；你在套用之後自己改過的檔案不會被蓋掉。")
	                           : _("套用前會自動備份被動到的檔案（放在 /var/lib/pomelo-doctor/hardening/），可以在這一頁按「還原」改回來。每一項的原因與可能的副作用都寫在上一頁的各項說明裡。");
	double lh = 20, bh = 0;
	for (int i = 0; i < hd_ask.n; i++) bh += 22 + para(cr, 0, 0, w - pad * 2 - 18, 12, P.dim, 17, hd_ask.what[i], 0) + 8;
	double th = para(cr, 0, 0, w - pad * 2, 13, P.dim, lh, tail, 0);
	double warn_h = hd_ask.risk ? para(cr, 0, 0, w - pad * 2, 13, P.bad, lh, _("警告：你勾選了有警告的項目（例如現在有人用 SSH 連進來，或有 Docker／虛擬機的網路）。套用後可能讓某些連線進不來，請確定你知道在做什麼。"), 0) + 10 : 0;
	double h = pad + 28 + 12 + bh + 8 + th + warn_h + (restore ? 0 : 30) + 20 + 40 + pad;
	if (h > H_ - 40) h = H_ - 40;
	double x = (W_ - w) / 2, y = (H_ - h) / 2;
	card(cr, x, y, w, h);
	txt(cr, x + pad, y + pad + 12, 17, 1, P.text, q);
	double yy = y + pad + 44;
	for (int i = 0; i < hd_ask.n; i++) {
		dot(cr, x + pad + 5, yy + 9, 3.5, P.accent);
		txte(cr, x + pad + 18, yy + 9, w - pad * 2 - 18, 13.5, 1, P.text, hd_ask.title[i]);
		yy += 22;
		yy += para(cr, x + pad + 18, yy, w - pad * 2 - 18, 12, P.dim, 17, hd_ask.what[i], 1) + 8;
	}
	yy += 8;
	yy += para(cr, x + pad, yy, w - pad * 2, 13, P.dim, lh, tail, 1);
	if (hd_ask.risk) { yy += 10; yy += para(cr, x + pad, yy, w - pad * 2, 13, P.bad, lh, _("警告：你勾選了有警告的項目（例如現在有人用 SSH 連進來，或有 Docker／虛擬機的網路）。套用後可能讓某些連線進不來，請確定你知道在做什麼。"), 1); }
	if (!restore) txt(cr, x + pad, yy + 16, 12.5, 0, P.warn, _("按「同意處理」之後，系統會再問一次管理員密碼。"));
	else txt(cr, x + pad, yy + 16, 12.5, 0, P.warn, _("需要輸入管理員密碼。"));
	double by = y + h - pad - 36, bw = 96;
	const char *ok = FIX_OK_LABEL;
	double okw = btn_w(cr, ok) < 110 ? 110 : btn_w(cr, ok);
	int old = modal_open;
	modal_open = 0;
	if (button(cr, x + w - pad - okw, by, okw, 36, ok, B_PRIMARY) || (U->key == XK_Return && !U->keylen)) {
		hd_ask.on = 0;
		hd_start(hd_ask.op, hd_ask.ids, hd_ask.risk);
		pm_ui_redraw(U);
	} else if (button(cr, x + w - pad - okw - 12 - bw, by, bw, 36, _("取消"), B_NORMAL) || U->key == XK_Escape) { hd_ask.on = 0; pm_ui_redraw(U); }
	modal_open = old;
	if (U->clicked) U->claimed = 1;
}

/* ---------------------------------------------------------------- 頁面 */

/* 標籤加內容；標籤以半形冒號結尾的語言（英文等）補一個空白 */
static void hd_label(char *b, size_t n, const char *lab, const char *txt)
{
	size_t l = strlen(lab);
	snprintf(b, n, "%s%s%s", lab, l && lab[l - 1] == ':' ? " " : "", txt);
}

static unsigned hd_status_col(int st) { return st == HD_ON ? P.good : st == HD_OFF ? P.accent : st == HD_WARN ? P.bad : st == HD_KEEP ? P.warn : P.dim; }

static double hd_chip(cairo_t *cr, double xr, double yc, const char *s, unsigned col, int draw)
{
	pm_font(cr, 11.5, 1);
	double w = pm_textw(cr, s) + 16;
	if (draw) {
		box(cr, xr - w, yc - 10, w, 20, 10, col, P.dark ? 0.28 : 0.15);
		txt(cr, xr - w + 8, yc, 11.5, 1, col, s);
	}
	return w;
}

static void hd_check(cairo_t *cr, double x, double y, int on)
{
	if (on) {
		box(cr, x, y, 22, 22, 6, P.accent, 1);
		cairo_set_line_width(cr, 2.4);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
		dr_fillc(cr, 0xffffff, 1);
		cairo_move_to(cr, x + 5.5, y + 11.5); cairo_line_to(cr, x + 9.5, y + 15.5); cairo_line_to(cr, x + 16.5, y + 6.5);
		cairo_stroke(cr);
	} else {
		box(cr, x - 0.5, y - 0.5, 23, 23, 6.5, P.line, 1);
		box(cr, x, y, 22, 22, 6, P.card, 1);
	}
}

/* 一項的卡片：draw＝0 只量高度 */
static double hd_item_card(cairo_t *cr, double x, double y, double w, int i, int draw)
{
	DrHard *d = &hd[i];
	double pad = 18, tx = x + 54, tw = w - 54 - pad, h = pad;
	const char *lvl = d->level == 1 ? _("基本") : _("建議");
	const char *st = d->preset && d->status == HD_ON ? _("已套用（預設）") : dr_hard_status_name(d->status);
	double cw1 = hd_chip(cr, 0, 0, st, 0, 0), cw2 = hd_chip(cr, 0, 0, lvl, 0, 0);
	unsigned sc = hd_status_col(d->status);
	if (draw) {
		/* 左側：可以處理的畫勾選框；其他畫狀態圓點 */
		if (d->can_apply && (d->status == HD_OFF || d->status == HD_WARN)) {
			hd_check(cr, x + pad, y + pad - 1, hd_sel[i]);
			if (clk(x + pad - 6, y + pad - 7, 34, 34)) { hd_sel[i] = !hd_sel[i]; pm_ui_redraw(U); }
		} else dot(cr, x + pad + 11, y + pad + 10, 6, sc);
		txte(cr, tx, y + pad + 9, tw - cw1 - cw2 - 14, 15, 1, P.text, d->title);
		hd_chip(cr, x + w - pad, y + pad + 9, st, sc, 1);
		hd_chip(cr, x + w - pad - cw1 - 6, y + pad + 9, lvl, P.dim, 1);
	}
	h += 28;
	char b[2400];
	double lh = 19;
	int detail = d->status == HD_OFF || d->status == HD_WARN || d->status == HD_KEEP;
	hd_label(b, sizeof b, _("檔案／設定："), d->what);
	h += para(cr, tx, y + h, tw, 12.5, P.dim, lh, b, draw) + 4;
	if (d->note[0]) {
		hd_label(b, sizeof b, _("目前："), d->note);
		h += para(cr, tx, y + h, tw, 12.5, d->status == HD_WARN ? P.bad : d->status == HD_KEEP ? P.warn : P.text, lh, b, draw) + 4;
	}
	if (detail) {
		hd_label(b, sizeof b, _("為什麼："), d->why);
		h += para(cr, tx, y + h, tw, 12.5, P.dim, lh, b, draw) + 4;
		hd_label(b, sizeof b, _("可能的副作用："), d->side);
		h += para(cr, tx, y + h, tw, 12.5, P.dim, lh, b, draw) + 4;
	}
	if (d->status == HD_KEEP) h += para(cr, tx, y + h, tw, 12.5, P.warn, lh, _("需要你自己處理：主機醫生不會覆蓋不是它放的檔案。把那個檔案改名或確認內容之後，按「重新偵測」。"), draw) + 4;
	if (d->restorable) {
		const char *l = _("還原這一項");
		double bw = btn_w(cr, l);
		if (draw && button(cr, x + w - pad - bw, y + h, bw, 30, l, B_NORMAL)) hd_ask_open("restore", i);
		h += 36;
	}
	return h + pad - 4;
}

static void hd_text_block(cairo_t *cr, double x, double *yy, double w, const char *head, const char *body)
{
	txt(cr, x, *yy + 9, 13.5, 1, P.text, head);
	*yy += 22;
	*yy += para(cr, x, *yy, w, 12.5, P.dim, 19, body, 1) + 10;
}

static void page_hard(cairo_t *cr, double cx, double cw)
{
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 26, top = y;
	if (!hd_loaded) {
		if (!hd_want) {   /* 先畫一幀「正在偵測…」，下一幀才真的偵測（偵測要執行幾個指令，會停一下） */
			txt(cr, x, y + 14, 24, 1, P.text, _("安全強化"));
			txt(cr, x, y + 60, 14, 0, P.dim, _("正在偵測…"));
			hd_want = 1;
			pm_ui_redraw(U);
			return;
		}
		hd_refresh();
	}
	txt(cr, x, y + 14, 24, 1, P.text, _("安全強化"));
	/* 右上的按鈕：只在真的能做的時候才有 */
	{
		int nsel = hd_nsel(), nres = hd_nrestorable();
		double bx = x + w;
		char lab[100];
		if (hj.running) {
			const char *l = !strcmp(hj.op, "restore") ? _("正在還原…") : _("正在套用…");
			double bw = btn_w(cr, l) + 12;
			button(cr, bx - bw, y, bw, 34, l, B_NORMAL);
			bx -= bw + 10;
		} else {
			if (nsel > 0) {
				snprintf(lab, sizeof lab, _("套用選取的 %d 項…"), nsel);
				double bw = btn_w(cr, lab) + 12;
				if (button(cr, bx - bw, y, bw, 34, lab, B_PRIMARY)) hd_ask_open("apply", -1);
				bx -= bw + 10;
			}
			if (nres > 0) {
				const char *l = _("還原全部…");
				double bw = btn_w(cr, l) + 12;
				if (button(cr, bx - bw, y, bw, 34, l, B_NORMAL)) hd_ask_open("restore", -1);
				bx -= bw + 10;
			}
			const char *l = _("重新偵測");
			double bw = btn_w(cr, l) + 12;
			if (button(cr, bx - bw, y, bw, 34, l, B_NORMAL)) { hd_refresh(); toast("%s", _("已重新偵測")); pm_ui_redraw(U); }
		}
	}
	y += 46;
	y += para(cr, x, y, w, 13, P.dim, 21, _("把系統的安全設定調到比較安全的狀態。每一項都先告訴你要改什麼檔、為什麼、可能的副作用；你同意一次才會動手，系統再問一次管理員密碼。改之前自動備份，隨時可以一鍵還原。"), 1) + 8;
	{
		const char *sl[2] = { _("基本"), _("建議（含基本）") };
		if (segment(cr, x, y, 34, sl, 2, &hd_level, 0)) { hd_preselect(); pm_ui_redraw(U); }
		txtr(cr, x + w, y + 17, 12.5, 0, P.dim, _("「嚴格」等級：之後的版本提供。"));
	}
	y += 50;
	double yy = y - hd_scroll;
	cairo_save(cr);
	cairo_rectangle(cr, cx, y - 6, cw, H_ - y + 6);
	cairo_clip(cr);
	clip_top_ = y - 6;

	/* 預設已經做好的（第一層） */
	{
		int lock = pm_conf_int("power.lock_after", 10);
		char l1[900], l2[600];
		int pre = 0;
		for (int i = 0; i < hd_n; i++) if (!strcmp(hd[i].id, "net-sysctl")) pre = hd[i].status == HD_ON;
		hd_label(l1, sizeof l1, pre ? _("已啟用：") : _("還沒啟用（下面可以套用）："), _("核心網路與檔案保護——安裝主機醫生時預設就放好，不會鎖住你、也不會弄壞 Docker、虛擬機或 VPN；不想要就刪掉 /etc/sysctl.d/90-pomelo-hardening.conf。"));
		if (lock > 0) snprintf(l2, sizeof l2, _("已啟用：螢幕閒置 %d 分鐘自動鎖定（系統設定 → 電源可以改時間或關掉）。"), lock);
		else snprintf(l2, sizeof l2, "%s", _("螢幕閒置自動鎖定目前是關閉的（系統設定 → 電源可以打開）。"));
		double h1 = para(cr, 0, 0, w - 68, 12.5, P.dim, 19, l1, 0), h2 = para(cr, 0, 0, w - 68, 12.5, P.dim, 19, l2, 0);
		double ch = 22 + 20 + h1 + 6 + h2 + 18;
		card(cr, x, yy, w, ch);
		txt(cr, x + 24, yy + 26, 14, 1, P.text, _("預設已經幫你做好的"));
		double ty = yy + 44;
		dot(cr, x + 31, ty + 9, 4, pre ? P.good : P.warn);
		ty += para(cr, x + 44, ty, w - 68, 12.5, P.dim, 19, l1, 1) + 6;
		dot(cr, x + 31, ty + 9, 4, lock > 0 ? P.good : P.warn);
		para(cr, x + 44, ty, w - 68, 12.5, P.dim, 19, l2, 1);
		yy += ch + 18;
	}
	/* 各項 */
	{
		int on = 0, can = 0;
		for (int i = 0; i < hd_n; i++) { if (hd[i].status == HD_ON) on++; if (hd[i].can_apply) can++; }
		char hb[200];
		snprintf(hb, sizeof hb, _("安全設定（%d 項已套用、%d 項可以處理，共 %d 項）"), on, can, hd_n);
		txt(cr, x, yy + 10, 16, 1, P.text, hb);
		yy += 30;
		for (int i = 0; i < hd_n; i++) {
			double hh = hd_item_card(cr, x, yy, w, i, 0);
			if (yy + hh > top - 20 && yy < H_) {
				card(cr, x, yy, w, hh);
				hd_item_card(cr, x, yy, w, i, 1);
			}
			yy += hh + 12;
		}
	}
	/* 上一次的結果 */
	if (hd_last_out && hd_last_out[0]) {
		char head[120];
		snprintf(head, sizeof head, "%s%s", !strcmp(hd_last_op, "restore") ? _("上一次還原的結果") : _("上一次套用的結果"), "");
		double hh = 52;
		int nl = 0;
		for (const char *l = hd_last_out; *l; ) { const char *nl2 = strchr(l, '\n'); if (!strncmp(l, "ITEM\t", 5)) nl++; l = nl2 ? nl2 + 1 : l + strlen(l); }
		hh += nl * 24 + 12;
		card(cr, x, yy, w, hh);
		txt(cr, x + 24, yy + 26, 14, 1, P.text, head);
		double ry = yy + 48;
		for (const char *l = hd_last_out; *l; ) {
			const char *nl2 = strchr(l, '\n');
			size_t ll = nl2 ? (size_t)(nl2 - l) : strlen(l);
			char line[900], id[40], s2[12], msg[700];
			snprintf(line, sizeof line, "%.*s", (int)(ll < sizeof line - 1 ? ll : sizeof line - 1), l);
			msg[0] = 0;
			if (sscanf(line, "ITEM\t%39[^\t]\t%11[^\t]\t%699[^\n]", id, s2, msg) >= 2) {
				const char *title = id;
				for (int i = 0; i < hd_n; i++) if (!strcmp(hd[i].id, id)) title = hd[i].title;
				unsigned col = !strcmp(s2, "ok") ? P.good : !strcmp(s2, "skip") ? P.dim : P.bad;
				dot(cr, x + 31, ry + 9, 4, col);
				char b[900];
				snprintf(b, sizeof b, "%s：%s　%s", title, !strcmp(s2, "ok") ? _("成功") : !strcmp(s2, "skip") ? _("略過") : _("失敗"), msg);
				txte(cr, x + 44, ry + 9, w - 68, 12.5, 0, col == P.dim ? P.dim : P.text, b);
				ry += 24;
			}
			l = nl2 ? nl2 + 1 : l + ll;
		}
		yy += hh + 14;
	}
	/* 第三層：需要你自己決定（只說明，沒有按鈕） */
	{
		static const char *heads[3], *bodies[3];
		heads[0] = _("關閉 SSH 密碼登入（只用金鑰）");
		bodies[0] = _("擋住密碼被猜中的風險，但如果你還沒有設好金鑰、或金鑰搞丟了，會把自己鎖在外面，所以主機醫生不代你決定。要做的話：先確認用金鑰登入成功，再在 sshd 設定加上 PasswordAuthentication no。");
		heads[1] = _("磁碟加密");
		bodies[1] = _("電腦被偷或硬碟被拿走時，資料不會被讀走。但加密只能在安裝系統時選（事後補要重新分割、很容易丟資料），而且忘記密碼就救不回來。下次重新安裝時再考慮。");
		heads[2] = _("嚴格防火牆（連出去的連線也限制）");
		bodies[2] = _("連出去的連線也只放行你列的名單，能擋住中了木馬後偷偷連回去的程式；但設定很容易誤擋正常程式（更新、網頁、同步）。需要的話用「Pomelo 防火牆」自己一條一條設定。");
		double hh = 22;
		for (int i = 0; i < 3; i++) hh += 22 + para(cr, 0, 0, w - 48, 12.5, P.dim, 19, bodies[i], 0) + 10;
		hh += 28;
		card(cr, x, yy, w, hh);
		txt(cr, x + 24, yy + 26, 15, 1, P.text, _("需要你自己決定（這裡不提供按鈕）"));
		double ty = yy + 50;
		for (int i = 0; i < 3; i++) hd_text_block(cr, x + 24, &ty, w - 48, heads[i], bodies[i]);
		yy += hh + 14;
	}
	/* 歷史 */
	if (H.ne) {
		double hh = 52 + (H.ne > 6 ? 6 : H.ne) * 24 + 8;
		card(cr, x, yy, w, hh);
		txt(cr, x + 24, yy + 26, 14, 1, P.text, _("最近的紀錄"));
		double ry = yy + 48;
		for (int i = H.ne - 1, k = 0; i >= 0 && k < 6; i--, k++) {
			char when[64], b[500];
			fmt_when(H.e[i].ts, when, sizeof when);
			snprintf(b, sizeof b, _("%s　%s　%s（成功 %d、略過 %d、失敗 %d）"), when, !strcmp(H.e[i].act, "restore") ? _("還原") : _("套用"), H.e[i].items[0] && strcmp(H.e[i].items, "-") ? H.e[i].items : "-", H.e[i].ok, H.e[i].skip, H.e[i].fail);
			txte(cr, x + 24, ry + 9, w - 48, 12.5, 0, P.dim, b);
			ry += 24;
		}
		yy += hh + 14;
	}
	cairo_restore(cr);
	clip_top_ = 0;
	hd_content_h = (int)(yy + hd_scroll - y) + 24;
	scroll_apply(&hd_scroll, hd_content_h, H_ - (int)(y - top) - 8, cx + cw, y);
}
