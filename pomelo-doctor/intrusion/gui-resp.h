/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-resp.h — 「處置」分頁：被攻擊時的處置步驟（引導，不自動做任何破壞性動作）
 *
 * 預設只提供唯讀與保存證據的功能；會改動系統的動作（暫時斷網、恢復網路）一律先問「要…嗎？」，確認才做。 */

typedef struct { int on; int kind; char label[64], msg[600]; } RsAsk;
static RsAsk rs_ask;
static IRespond rs_probe;
static int rs_probed, rs_scroll, rs_content_h;
static char rs_dir[400], rs_pass[100];
static int rs_encrypt, rs_net_off;
static char rs_result[600], rs_sha[80], rs_path[600];
static int rs_building;
static struct { pthread_t th; volatile int running, done; IEvid ev; IResult r; Timeline tl; int rc; } rsj;

static void rs_open_dir(void)
{
	if (!rs_dir[0]) {
		const char *h = getenv("HOME");
		snprintf(rs_dir, sizeof rs_dir, "%s", h && *h ? h : "/tmp");
	}
}

static void *rs_main(void *a)
{
	(void)a;
	rsj.rc = intr_evidence_build(&rsj.ev);
	__atomic_store_n(&rsj.done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void rs_start_build(void)
{
	if (rsj.running) return;
	ix_tl_load();
	memset(&rsj, 0, sizeof rsj);
	rsj.r = ixr;                       /* 淺拷貝：建立期間 ixr 不會被釋放（結果被取代時才釋放，這裡避免競爭：複製一份） */
	memset(&rsj.r, 0, sizeof rsj.r);
	IResult cp;
	memset(&cp, 0, sizeof cp);
	if (ix_have) {
		cp = ixr;
		cp.f.v = malloc((size_t)(ixr.f.n ? ixr.f.n : 1) * sizeof *cp.f.v);
		memcpy(cp.f.v, ixr.f.v, (size_t)ixr.f.n * sizeof *cp.f.v);
		cp.f.cap = ixr.f.n;
	}
	rsj.r = cp;
	rsj.tl = ix_tl;
	rsj.tl.v = malloc((size_t)(ix_tl.n ? ix_tl.n : 1) * sizeof *ix_tl.v);
	memcpy(rsj.tl.v, ix_tl.v, (size_t)ix_tl.n * sizeof *ix_tl.v);
	rsj.tl.cap = ix_tl.n;
	rsj.ev.outdir = rs_dir;
	rsj.ev.passphrase = rs_encrypt && rs_pass[0] ? rs_pass : NULL;
	rsj.ev.res = ix_have ? &rsj.r : NULL;
	rsj.ev.tl = &rsj.tl;
	rsj.ev.view = lg_v;
	static IFilter ff;
	lg_make_filter(&ff);
	rsj.ev.filter = &ff;
	rsj.running = 1;
	rs_building = 1;
	if (pthread_create(&rsj.th, NULL, rs_main, NULL)) { rsj.running = 0; rs_building = 0; toast("%s", _("無法開始建立證據包")); }
}

static int rs_busy(void) { return rsj.running; }
static int rs_tick(void)
{
	if (rsj.running && __atomic_load_n(&rsj.done, __ATOMIC_ACQUIRE)) {
		pthread_join(rsj.th, NULL);
		rsj.running = 0;
		rs_building = 0;
		snprintf(rs_result, sizeof rs_result, "%s", rsj.ev.msg);
		snprintf(rs_sha, sizeof rs_sha, "%s", rsj.ev.sha256);
		snprintf(rs_path, sizeof rs_path, "%s", rsj.ev.out_path);
		if (rsj.rc == 0) toast("%s", _("證據包建立好了。請搬到外部媒體，不要只留在這台機器上"));
		intr_result_free(&rsj.r);
		tl_free(&rsj.tl);
		return 1;
	}
	return rsj.running;
}

/* 會改動系統的動作：先問，確定才做 */
static void rs_do_ask(int kind)
{
	memset(&rs_ask, 0, sizeof rs_ask);
	rs_ask.on = 1; rs_ask.kind = kind;
	if (kind == 1) {
		snprintf(rs_ask.label, sizeof rs_ask.label, "%s", _("暫時斷網"));
		snprintf(rs_ask.msg, sizeof rs_ask.msg, "%s", _("會關閉這台電腦的網路連線（用 nmcli 或 rfkill），遠端的人（包括可能的攻擊者）就不能再操作；你也暫時不能上網。\n不會關機、不會刪任何東西。要恢復時按「恢復網路」。\n如果你是透過 SSH 遠端操作這台電腦，斷網後你也會斷線。"));
	} else {
		snprintf(rs_ask.label, sizeof rs_ask.label, "%s", _("恢復網路"));
		snprintf(rs_ask.msg, sizeof rs_ask.msg, "%s", _("會重新開啟網路連線。確定已經處理好、或需要上網查資料再做。"));
	}
}

static void rs_modal(cairo_t *cr)
{
	if (!rs_ask.on) return;
	dr_fillc(cr, 0x000000, P.dark ? 0.55 : 0.32);
	cairo_rectangle(cr, 0, 0, W_, H_);
	cairo_fill(cr);
	double w = 520, pad = 24;
	char q[200];
	snprintf(q, sizeof q, _("要%s嗎？"), rs_ask.label);
	double mh = ix_para(cr, 0, 0, w - pad * 2, 13, 0, P.dim, 20, rs_ask.msg, 0);
	double h = pad + 28 + 12 + mh + 20 + 40 + pad;
	double x = (W_ - w) / 2, y = (H_ - h) / 2;
	card(cr, x, y, w, h);
	txt(cr, x + pad, y + pad + 12, 17, 1, P.text, q);
	ix_para(cr, x + pad, y + pad + 40, w - pad * 2, 13, 0, P.dim, 20, rs_ask.msg, 1);
	double by = y + h - pad - 36, bw = 96;
	const char *ok = rs_ask.label;
	double okw = btn_w(cr, ok) < 110 ? 110 : btn_w(cr, ok);
	int old = modal_open;
	modal_open = 0;
	if (button(cr, x + w - pad - okw, by, okw, 36, ok, rs_ask.kind == 1 ? B_DANGER : B_PRIMARY) || (U->key == XK_Return && !U->keylen)) {
		char m[300];
		int rc = rs_ask.kind == 1 ? intr_net_down(m, sizeof m) : intr_net_up(m, sizeof m);
		if (rc == 0) rs_net_off = rs_ask.kind == 1;
		toast("%s", m);
		rs_ask.on = 0;
		pm_ui_redraw(U);
	} else if (button(cr, x + w - pad - okw - 12 - bw, by, bw, 36, _("取消"), B_NORMAL) || U->key == XK_Escape) { rs_ask.on = 0; pm_ui_redraw(U); }
	modal_open = old;
	if (U->clicked) U->claimed = 1;
}

static void rs_pick_dir(void)
{
	char out[600];
	static const PmFileType ty[] = { { N_("證據包"), "tar.gz" } };
	int t = 0;
	char name[120];
	struct tm tm;
	time_t nw = time(NULL);
	localtime_r(&nw, &tm);
	strftime(name, sizeof name, "選這個資料夾-%Y%m%d", &tm);
	rs_open_dir();
	if (pm_file_dialog(_("選擇存放證據包的資料夾（請選外部媒體）"), "pomelo-doctor", dr_app_icon, 1, rs_dir, name, ty, 1, &t, out, sizeof out)) {
		char *sl = strrchr(out, '/');
		if (sl && sl != out) *sl = 0;
		snprintf(rs_dir, sizeof rs_dir, "%s", out);
	}
}

static const char *const rs_note = N_("這一頁只是引導：不會自動做任何破壞性的事。按鈕只有「保存證據」與「暫時斷網／恢復網路」，後者會先問你。");

static void page_resp(cairo_t *cr, double cx, double cw)
{
	rs_open_dir();
	if (!rs_probed) { rs_probed = 1; intr_respond_probe(&rs_probe); }
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 26, top = y;
	txt(cr, x, y + 14, 24, 1, P.text, _("處置"));
	y += 52;
	double yy = y - rs_scroll;
	cairo_save(cr);
	cairo_rectangle(cr, cx, y - 6, cw, H_ - y + 6);
	cairo_clip(cr);
	clip_top_ = y - 6;
	/* 條件式的紅色橫幅 */
	ix_load_last();
	int strong = ix_have && ixr.verdict == IV_STRONG, suspect = ix_have && (ixr.n_crit + ixr.n_high) > 0;
	{
		double bh = 82;
		unsigned bc = strong ? P.bad : suspect ? P.warn : P.accent;
		box(cr, x, yy, w, bh, 12, bc, strong ? 1 : 0.16);
		unsigned tc = strong ? 0xffffff : P.text, sc = strong ? 0xfff0ee : P.dim;
		const char *h1 = strong ? _("發現強烈的入侵跡象：請照下面的步驟處理") : suspect ? _("發現高度可疑的跡象：先確認，必要時照下面的步驟處理") : _("目前沒有發現高度可疑的跡象；這一頁是萬一被攻擊時的操作指南");
		txt(cr, x + 22, yy + 28, 16, 1, tc, h1);
		ix_para(cr, x + 22, yy + 40, w - 44, 12.5, 0, sc, 19, strong || suspect ? _("先別關機、也別刪檔。下面的步驟只有「保存證據」與「暫時斷網」會做事，而且都會先問你；其他是提醒。") : _(rs_note), 1);
		yy += bh + 14;
	}
	/* 六個步驟 */
	for (int i = 0; i < 6; i++) {
		const char *title = intr_steps_text(i), *body = intr_step_body(i);
		double bodyh = ix_para(cr, 0, 0, w - 100, 13, 0, P.dim, 21, body, 0);
		double extra = 0;
		if (i == 1) extra = 56;
		if (i == 2) extra = 188 + (rs_result[0] ? 70 : 0);
		double h = 30 + 30 + bodyh + extra + 12;
		card(cr, x, yy, w, h);
		/* 號碼圈 */
		dot(cr, x + 34, yy + 34, 15, i < 3 ? P.accent : P.dim);
		char nb[8];
		snprintf(nb, sizeof nb, "%d", i + 1);
		txtc(cr, x + 34, yy + 34, 15, 1, 0xffffff, nb);
		txt(cr, x + 64, yy + 34, 16, 1, P.text, title);
		ix_para(cr, x + 64, yy + 52, w - 100, 13, 0, P.dim, 21, body, 1);
		double ey = yy + 56 + bodyh;
		if (i == 1) {
			const char *b1 = _("暫時斷網"), *b2 = _("恢復網路");
			double w1 = btn_w(cr, b1) + 10, w2 = btn_w(cr, b2) + 10;
			int can = rs_probe.nmcli || rs_probe.rfkill;
			if (button(cr, x + 64, ey, w1, 36, b1, can ? B_DANGER : B_NORMAL)) { if (can) rs_do_ask(1); else toast("%s", _("沒有 nmcli 也沒有 rfkill：請直接拔掉網路線、關閉 Wi-Fi")); pm_ui_redraw(U); }
			if (button(cr, x + 64 + w1 + 10, ey, w2, 36, b2, B_NORMAL)) { rs_do_ask(2); pm_ui_redraw(U); }
			char b[260];
			snprintf(b, sizeof b, "%s%s%s", rs_net_off ? _("目前：已暫時斷網　") : "", rs_probe.nmcli ? _("可用 nmcli　") : "", rs_probe.pfw ? _("已安裝 pomelo-firewall：也可以用它的「封鎖所有出入站（保留本機管理連線）」") : "");
			txte(cr, x + 64 + w1 + w2 + 24, ey + 18, w - 64 - w1 - w2 - 60, 12, 0, rs_net_off ? P.warn : P.dim, b);
		}
		if (i == 2) {
			txt(cr, x + 64, ey + 14, 12, 0, P.dim, _("存放的資料夾（請選外部媒體，例如隨身碟）"));
			int ch = 0;
			ix_tfield(cr, x + 64, ey + 26, w - 64 - 36 - 160, 34, rs_dir, sizeof rs_dir, _("資料夾路徑"), 31, &ch, 0);
			const char *pb = _("選擇…");
			double pw = btn_w(cr, pb);
			if (button(cr, x + w - 36 - 150, ey + 26, pw, 34, pb, B_NORMAL)) { rs_pick_dir(); pm_ui_redraw(U); }
			int en = rs_encrypt;
			txt(cr, x + 64, ey + 82, 13, 0, P.text, _("用密碼加密（需要 gpg）"));
			pm_font(cr, 13, 0);
			double tw = pm_textw(cr, _("用密碼加密（需要 gpg）"));
			if (toggle(cr, x + 64 + tw + 12, ey + 70, &en)) { if (!rs_probe.gpg && en) toast("%s", _("沒有安裝 gpg（gnupg）；請先安裝，或不加密建立後自行加密")); else rs_encrypt = en; pm_ui_redraw(U); }
			if (rs_encrypt) ix_tfield(cr, x + 64 + tw + 70, ey + 66, 260, 32, rs_pass, sizeof rs_pass, _("加密密碼（要記住；忘了就打不開）"), 32, NULL, 1);
			const char *bb = rs_building ? _("建立中…") : _("建立證據包");
			double bw = btn_w(cr, bb) + 16;
			if (button(cr, x + 64, ey + 116, bw, 38, bb, B_PRIMARY) && !rs_building) {
				if (rs_encrypt && !rs_pass[0]) toast("%s", _("要加密的話請輸入密碼"));
				else rs_start_build();
				pm_ui_redraw(U);
			}
			txte(cr, x + 64 + bw + 16, ey + 135, w - 64 - bw - 60, 12, 0, P.dim, _("裡面不含密碼雜湊與私鑰；內容包括檢查結果、你標記的日誌、時間線、行程與連線快照、核心模組、排程與服務清單、檔案雜湊"));
			if (rs_result[0]) {
				box(cr, x + 64, ey + 166, w - 100, 58, 10, P.dark ? 0x2a2a2d : 0xf2f2f6, 1);
				txte(cr, x + 78, ey + 184, w - 130, 12.5, 1, rsj.rc == 0 ? P.good : P.bad, rs_result);
				if (rs_sha[0]) {
					char b[200];
					snprintf(b, sizeof b, "SHA-256：%s", rs_sha);
					txte(cr, x + 78, ey + 206, w - 130 - 100, 11.5, 0, P.dim, b);
					const char *cp = _("複製雜湊");
					double cw2 = btn_w(cr, cp) - 8;
					if (button(cr, x + w - 36 - cw2, ey + 192, cw2, 28, cp, B_GHOST)) ix_copy(rs_sha);
				}
			}
		}
		yy += h + 12;
	}
	/* 結尾提醒 */
	{
		const char *msg = _("主機醫生在本機上做檢查，無法排除高明的入侵；不要把證據包放在受感染的機器上。通報時不要附上密碼與私鑰。");
		double mh = ix_para(cr, 0, 0, w - 40, 12.5, 0, P.dim, 19, msg, 0);
		ix_para(cr, x + 20, yy, w - 40, 12.5, 0, P.dim, 19, msg, 1);
		yy += mh + 20;
	}
	cairo_restore(cr);
	clip_top_ = 0;
	rs_content_h = (int)(yy + rs_scroll - y) + 10;
	scroll_apply(&rs_scroll, rs_content_h, H_ - (int)(y - top) - 8, cx + cw, y);
}
