/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-pages.h — 總覽、OpenVPN 管理（客戶端、憑證健檢、診斷、日誌、伺服器）、設定 */
static int ovpn_sub;
enum { SUB_CLIENTS, SUB_CERTS, SUB_DIAG, SUB_LOG, SUB_SERVER, SUB_N };
static const char *const sub_names[SUB_N] = { N_("客戶端"), N_("憑證健檢"), N_("診斷"), N_("日誌"), N_("伺服器") };
static void state_loaded(void) {}

static unsigned lv_col(int lv) { return lv == VP_OK ? P.good : lv == VP_WARN ? P.warn : lv == VP_BAD ? P.bad : P.gray; }
static int lv_badge(int lv) { return lv == VP_OK ? S_OK : lv == VP_WARN ? S_WARN : lv == VP_BAD ? S_BAD : S_OFF; }

/* 橫幅：先給結論 */
static double banner(cairo_t *cr, double x, double y, double w, int lv, const char *head, const char *sub)
{
	unsigned c = lv_col(lv);
	double h = 92;
	box(cr, x - 0.5, y - 0.5, w + 1, h + 1, 14.5, c, 0.5);
	box(cr, x, y, w, h, 14, mix(P.card, c, P.dark ? 0.22 : 0.12), 1);
	box(cr, x, y + 14, 5, h - 28, 2.5, c, 1);
	badge(cr, lv_badge(lv), x + 44, y + h / 2, 17);
	txte(cr, x + 80, y + 34, w - 100, 20, 1, P.text, head);
	para(cr, x + 80, y + 48, w - 100, 13, P.dim, 19, sub, 1);
	return h;
}
static void kstat(cairo_t *cr, double x, double y, double w, const char *big, const char *lab, unsigned col)
{
	txt(cr, x, y + 14, 22, 1, col, big);
	txte(cr, x, y + 38, w, 11.5, 0, P.dim, lab);
}
static double days_to(time_t end) { return end ? (double)(end - now_) / 86400.0 : 99999; }

static void act_wizard(const Arg *a) { (void)a; wiz_open_new(0); scroll_[9] = 0; }
static void svc_done(int rc, const char *out) { result_from_job(_("完成"), _("操作沒有成功"), rc, out); }
static void svc(const char *what) { if (!J.running) admin_job(_("正在執行…"), "service", what, NULL, NULL, NULL, svc_done); }

static double card_ovpn(cairo_t *cr, double x, double y, double w, double h)
{
	card(cr, x, y, w, h);
	txt(cr, x + 22, y + 28, 16, 1, P.text, _("OpenVPN 伺服器"));
	int st = !S.configured ? VP_OFF : S.failed ? VP_BAD : S.active ? VP_OK : VP_WARN;
	const char *stt = !S.installed ? _("尚未安裝") : !S.configured ? _("尚未設定") : S.failed ? _("啟動失敗") : S.active ? _("運作中") : _("已停止");
	pill(cr, x + w - 22 - pill_w(cr, stt), y + 28, stt, lv_col(st), NULL);
	if (!S.configured) {
		para(cr, x + 22, y + 52, w - 44, 13, P.dim, 19, S.installed ? _("還沒有建立伺服器。用精靈幾個步驟就能設好：憑證、設定檔、防火牆、第一個客戶端。") : _("需要先安裝 OpenVPN 與 easy-rsa，精靈的第一步會幫你下載。"), 1);
		if (button(cr, x + 22, y + h - 58, fmax(200, btn_w(cr, _("設定 OpenVPN 伺服器"))), 38, _("設定 OpenVPN 伺服器"), B_PRIMARY)) act_wizard(NULL);
		return h;
	}
	char b[200];
	snprintf(b, sizeof b, "%s:%d  %s", S.cfg.host, S.cfg.port, S.cfg.tcp ? "TCP" : "UDP");
	txte(cr, x + 22, y + 52, w - 44, 12.5, 0, P.dim, b);
	double cw3 = (w - 44) / 3;
	snprintf(b, sizeof b, "%d", S.nconn); kstat(cr, x + 22, y + 70, cw3, b, _("已連線"), S.nconn ? P.good : P.text);
	snprintf(b, sizeof b, "%d", S.ncl - S.nrevoked); kstat(cr, x + 22 + cw3, y + 70, cw3, b, _("客戶端憑證"), P.text);
	time_t e = S.srv_end && S.ca_end && S.srv_end < S.ca_end ? S.srv_end : S.ca_end ? S.ca_end : S.srv_end;
	double d = days_to(e);
	snprintf(b, sizeof b, d > 3650 ? "—" : d < 0 ? _("已過期") : _("%.0f 天"), d);
	kstat(cr, x + 22 + 2 * cw3, y + 70, cw3, b, _("憑證剩餘"), d < 0 ? P.bad : d <= vp_warn_days() ? P.warn : P.text);
	snprintf(b, sizeof b, _("子網路 %s　防火牆：%s"), S.cfg.subnet, S.fw_state == 1 ? _("已放行") : _("尚未確認"));
	txte(cr, x + 22, y + 130, w - 44, 12, 0, P.dim, b);
	double bx = x + 22, by = y + h - 56;
	if (button(cr, bx, by, 110, 36, _("管理"), B_PRIMARY)) { page = PG_OVPN; ovpn_sub = SUB_CLIENTS; }
	bx += 122;
	if (button(cr, bx, by, 130, 36, _("新增客戶端"), B_NORMAL)) { page = PG_OVPN; ovpn_sub = SUB_CLIENTS; modal_input(_("新增客戶端"), _("名稱只能用字母、數字與 - _ .（例如 my-phone）。"), _("客戶端名稱"), S.capass ? _("CA 密碼") : NULL, 0, _("簽發"), NULL); M.ok = NULL; }
	return h;
}
static double card_ts(cairo_t *cr, double x, double y, double w, double h)
{
	card(cr, x, y, w, h);
	txt(cr, x + 22, y + 28, 16, 1, P.text, "Tailscale");
	const char *b = S.ts.backend;
	int st = !S.ts_installed ? VP_OFF : !S.ts.valid ? VP_WARN : !strcmp(b, "Running") ? VP_OK : VP_WARN;
	const char *stt = !S.ts_installed ? _("尚未安裝") : !S.ts_daemon ? _("服務未啟動") : !S.ts.valid ? _("狀態不明") : !strcmp(b, "Running") ? _("已連線") : !strcmp(b, "NeedsLogin") ? _("需要登入") : !strcmp(b, "NeedsMachineAuth") ? _("等待核准") : !strcmp(b, "Stopped") ? _("已斷線") : b;
	pill(cr, x + w - 22 - pill_w(cr, stt), y + 28, stt, lv_col(st), NULL);
	if (!S.ts_installed) {
		para(cr, x + 22, y + 52, w - 44, 13, P.dim, 19, _("不用開連接埠、不用公網 IP，適合自己的裝置互連。需要登入 Tailscale 帳號（第三方雲端服務，有免費方案）。"), 1);
		if (button(cr, x + 22, y + h - 58, fmax(200, btn_w(cr, _("下載並安裝 Tailscale"))), 38, _("下載並安裝 Tailscale"), B_PRIMARY)) page = PG_INSTALL;
		return h;
	}
	if (!S.ts.valid || strcmp(b, "Running")) {
		para(cr, x + 22, y + 52, w - 44, 13, P.dim, 19, !strcmp(b, "NeedsLogin") || !S.ts.valid ? _("還沒登入。按下面的按鈕用精靈登入，並選擇要不要通告子網路由或當出口節點。") : _("Tailscale 目前沒有連線。"), 1);
		if (button(cr, x + 22, y + h - 58, 160, 38, !strcmp(b, "NeedsLogin") || !S.ts.valid ? _("登入與設定") : _("管理"), B_PRIMARY)) page = PG_TS;
		return h;
	}
	char t[200];
	txte(cr, x + 22, y + 52, w - 44, 12.5, 0, P.dim, S.ts.self_dns[0] ? S.ts.self_dns : S.ts.self_name);
	double cw3 = (w - 44) / 3;
	kstat(cr, x + 22, y + 70, cw3 * 1.4, S.ts.ip4[0] ? S.ts.ip4 : "—", _("這台的 Tailscale IP"), P.text);
	snprintf(t, sizeof t, "%d", S.ts.npeers); kstat(cr, x + 22 + cw3 * 1.4, y + 70, cw3 * 0.8, t, _("對等裝置"), P.text);
	kstat(cr, x + 22 + cw3 * 2.2, y + 70, cw3 * 0.8, S.ts.nroutes ? _("通告中") : S.ts.self_exit_offer ? _("出口節點") : _("無"), _("子網路由／出口"), P.text);
	snprintf(t, sizeof t, "%s%s", S.ts.exit_name[0] ? _("正在使用出口節點：") : _("版本："), S.ts.exit_name[0] ? S.ts.exit_name : S.ts.version);
	txte(cr, x + 22, y + 130, w - 44, 12, 0, P.dim, t);
	if (button(cr, x + 22, y + h - 56, 110, 36, _("管理"), B_PRIMARY)) page = PG_TS;
	return h;
}

static double page_overview(cairo_t *cr, double cx, double cw)
{
	double x = cx + 32, w = cw - 64, y = 28;
	txt(cr, x, y + 14, 22, 1, P.text, _("VPN 總覽"));
	y += 44;
	if (!have_data) { txt(cr, x, y + 20, 13, 0, P.dim, _("正在讀取狀態…")); return y + 60; }
	y += banner(cr, x, y, w, S.level, S.head, S.sub) + 18;
	double cwc = (w - 18) / 2, ch = 218;
	card_ovpn(cr, x, y, cwc, ch);
	card_ts(cr, x + cwc + 18, y, cwc, ch);
	y += ch + 20;
	if (!S.configured && !(S.ts.valid && !strcmp(S.ts.backend, "Running"))) {
		card(cr, x, y, w, 128);
		txt(cr, x + 22, y + 28, 15, 1, P.text, _("該選哪一種？"));
		double hw = (w - 44 - 20) / 2;
		para(cr, x + 22, y + 48, hw, 13, P.text, 20, _("OpenVPN 伺服器：你自己架、自己管理憑證，適合讓外面的人連回你的網路；需要有固定網址與連接埠轉發。"), 1);
		para(cr, x + 22 + hw + 20, y + 48, hw, 13, P.text, 20, _("Tailscale：不用開連接埠、不用公網 IP，適合自己的裝置互連；但依賴 Tailscale 的服務（需登入帳號）。"), 1);
		y += 128 + 18;
	}
	/* 注意事項放下方：標題、為什麼重要、建議做法 */
	if (S.nitems) {
		txt(cr, x, y + 8, 15, 1, P.text, _("注意事項")); y += 30;
		for (int i = 0; i < S.nitems; i++) {
			const VpnItem *it = &S.items[i];
			double hh = para(cr, 0, 0, w - 90, 12.5, P.dim, 18, it->why, 0) + para(cr, 0, 0, w - 90, 12.5, P.text, 18, it->advice, 0) + 56;
			card(cr, x, y, w, hh);
			badge(cr, lv_badge(it->level), x + 28, y + 28, 8);
			txt(cr, x + 54, y + 26, 14, 1, P.text, it->title);
			double yy = y + 40;
			yy += para(cr, x + 54, yy, w - 90, 12.5, P.dim, 18, it->why, 1);
			if (it->advice[0]) { char a[400]; snprintf(a, sizeof a, "%s%s", _("建議："), it->advice); para(cr, x + 54, yy + 2, w - 90, 12.5, P.text, 18, a, 1); }
			y += hh + 10;
		}
	}
	return y + 24;
}

/* ---------------------------------------------------------------- OpenVPN 管理 */
static int cur_cl = -1;
static char pend_name[48];
static int pend_act;     /* 0 撤銷、1 刪除、2 續期、3 匯出存檔、4 匯出 QR */
static char *logbuf; static int log_loaded;
static void fetch_ovpn_log(void);
static void admin_done_reload(int rc, const char *out) { result_from_job(_("完成"), _("操作沒有成功"), rc, out); }
static void client_act_run(const char *pw)
{
	const char *sub = pend_act == 0 ? "client-revoke" : pend_act == 1 ? "client-delete" : "client-renew";
	char *a[6]; int k = 0;
	a[k++] = (char *)sub; a[k++] = pend_name;
	if (S.capass) a[k++] = "--ca-pass";
	a[k] = NULL;
	char *av[16]; vp_admin_argv(av, 16, a);
	char p[200]; snprintf(p, sizeof p, "%s\n", pw ? pw : "");
	if (pend_act == 2) { snprintf(W.made, sizeof W.made, "%s", pend_name); job_start(_("正在續期…"), av, S.capass ? p : NULL, client_done); client_then_save = 1; }
	else job_start(pend_act == 0 ? _("正在撤銷並更新撤銷清單…") : _("正在刪除…"), av, S.capass ? p : NULL, admin_done_reload);
	memset(p, 0, sizeof p);
}
static void client_act_pw(void) { char pw[128]; snprintf(pw, sizeof pw, "%s", M.inbuf[0]); client_act_run(pw); memset(pw, 0, sizeof pw); }
static void client_act_confirmed(void) { if (S.capass) { char t[100]; snprintf(t, sizeof t, "%s", M.title); modal_input(_("輸入 CA 密碼"), _("這個 CA 有密碼；簽發、撤銷都需要它。密碼不會存放。"), _("CA 密碼"), NULL, 1, _("確定"), client_act_pw); } else client_act_run(NULL); }
static void ask_client_act(int act, const char *name)
{
	snprintf(pend_name, sizeof pend_name, "%s", name); pend_act = act;
	char t[500];
	if (act == 0) { snprintf(t, sizeof t, _("要撤銷「%s」嗎？\n撤銷後這個客戶端永遠不能再連線（憑證進入撤銷清單），目前的連線會立刻中斷。想再用要重新建立新的客戶端。"), name); modal_confirm(_("撤銷客戶端"), t, NULL, NULL, _("撤銷"), 1, client_act_confirmed); }
	else if (act == 1) { snprintf(t, sizeof t, _("要刪除「%s」嗎？\n等於撤銷，並刪除伺服器上保存的私鑰（之後無法重新匯出它的設定檔）。"), name); modal_confirm(_("刪除客戶端"), t, NULL, NULL, _("刪除"), 1, client_act_confirmed); }
	else { snprintf(t, sizeof t, _("要為「%s」續期嗎？\n會簽發新憑證並撤銷舊的；新的設定檔需要重新發給使用者。"), name); modal_confirm(_("續期"), t, NULL, NULL, _("續期"), 0, client_act_confirmed); }
}
static void export_done(int rc, const char *out)
{
	char *ov = out ? vp_admin_ovpn(out) : NULL;
	if (rc == 0 && ov) { if (W.ovpn) { memset(W.ovpn, 0, strlen(W.ovpn)); free(W.ovpn); } W.ovpn = ov; snprintf(W.made, sizeof W.made, "%s", pend_name); if (pend_act == 4) { if (W.ovpn) qr_show(W.ovpn); } else save_ovpn(); }
	else { free(ov); result_from_job("", _("匯出沒有成功"), 1, out); }
}
static void do_export(int mode, const char *name)
{
	if (name != pend_name) snprintf(pend_name, sizeof pend_name, "%s", name);
	pend_act = mode;
	admin_job(_("正在匯出…"), "client-export", name, NULL, NULL, NULL, export_done);
}
static void m_export(const Arg *a) { (void)a; if (cur_cl >= 0) do_export(3, S.cl[cur_cl].name); }
static void qr_go(void) { do_export(4, pend_name); }
static void m_qr(const Arg *a)
{
	(void)a;
	if (cur_cl < 0) return;
	snprintf(pend_name, sizeof pend_name, "%s", S.cl[cur_cl].name);
	modal_confirm(_("顯示 QR 碼"), _("警告：這個 QR 碼包含你的私鑰，任何人掃到就等於拿到你的 VPN 帳號。\n只在沒有別人看得到螢幕的地方顯示；60 秒後自動隱藏。"), NULL, _("我了解，四周沒有別人"), _("顯示"), 0, qr_go);
}
static void m_copyip(const Arg *a) { (void)a; if (cur_cl < 0) return; for (int j = 0; j < S.nconn; j++) if (!strcmp(S.conn[j].name, S.cl[cur_cl].name)) { copy_text(S.conn[j].virt); return; } toast("%s", _("這個客戶端目前沒有連線")); }
static void m_revoke(const Arg *a) { (void)a; if (cur_cl >= 0) ask_client_act(0, S.cl[cur_cl].name); }
static void m_delete(const Arg *a) { (void)a; if (cur_cl >= 0) ask_client_act(1, S.cl[cur_cl].name); }
static void m_renew(const Arg *a) { (void)a; if (cur_cl >= 0) ask_client_act(2, S.cl[cur_cl].name); }
static const VpnConn *conn_of(const char *name) { for (int j = 0; j < S.nconn; j++) if (!strcmp(S.conn[j].name, name)) return &S.conn[j]; return NULL; }

static double sub_clients(cairo_t *cr, double x, double w, double y)
{
	if (button(cr, x, y, 150, 36, _("新增客戶端"), B_PRIMARY) && !J.running) { modal_input(_("新增客戶端"), _("名稱只能用字母、數字與 - _ .（例如 my-phone）。每個人、每台裝置各用一個，遺失時才能只撤銷它。"), _("客戶端名稱"), S.capass ? _("CA 密碼") : NULL, 0, _("簽發"), make_client_from_modal); M.insecret = 0; client_then_save = 1; }
	if (!S.status_readable && S.active) txtr(cr, x + w, y + 18, 12, 0, P.dim, _("連線狀態檔讀不到：只顯示憑證資料"));
	y += 52;
	if (!S.ncl) { card(cr, x, y, w, 80); txt(cr, x + 24, y + 40, 14, 0, P.dim, _("還沒有客戶端。按「新增客戶端」建立第一個。")); return y + 100; }
	for (int i = 0; i < S.ncl; i++) {
		const VpnClient *c = &S.cl[i];
		const VpnConn *cn = c->st == 'V' ? conn_of(c->name) : NULL;
		double h = 72;
		int hv = hov(x, y, w, h);
		card(cr, x, y, w, h);
		if (hv) box(cr, x, y, w, h, 11.5, P.hover, 0.5);
		int st = c->st == 'R' ? S_OFF : cn ? S_OK : S_NEW;
		badge(cr, c->st == 'R' ? S_BAD : cn ? S_OK : S_OFF, x + 28, y + 36, 8);
		txt(cr, x + 54, y + 26, 14.5, 1, c->st == 'R' ? P.dim : P.text, c->name);
		double pw; pill(cr, x + 54 + 8 + (pm_font(cr, 14.5, 1), pm_textw(cr, c->name)), y + 26, c->st == 'R' ? _("已撤銷") : cn ? _("已連線") : _("離線"), c->st == 'R' ? P.bad : cn ? P.good : P.gray, &pw);
		(void)st;
		char m[300];
		double dl = days_to(c->notafter);
		if (c->st == 'R') snprintf(m, sizeof m, _("撤銷於 %s"), fmt_date(c->revoked));
		else if (cn) snprintf(m, sizeof m, _("虛擬 IP %s　來源 %s　連線 %s　↓%s ↑%s"), cn->virt, cn->real, fmt_ago(cn->since), fmt_bytes(cn->rx), fmt_bytes(cn->tx));
		else snprintf(m, sizeof m, _("憑證到期 %s"), fmt_date(c->notafter));
		txte(cr, x + 54, y + 50, w - 330, 12, 0, P.dim, m);
		if (c->st == 'V') {
			snprintf(m, sizeof m, dl < 0 ? _("憑證已過期") : _("憑證到期 %s"), fmt_date(c->notafter));
			txtr(cr, x + w - 150, y + 26, 12, 0, dl < 0 ? P.bad : dl <= vp_warn_days() ? P.warn : P.dim, m);
			if (button(cr, x + w - 138, y + 18, 120, 34, _("匯出設定檔"), B_NORMAL) && !J.running) do_export(3, c->name);
		}
		if (rc_in(x, y, w, h) && !modal_open) {
			cur_cl = i;
			MenuItem mi[8]; int n = 0;
			if (c->st == 'V') {
				mi[n++] = (MenuItem){ _("重新匯出設定檔"), m_export, { 0 } };
				mi[n++] = (MenuItem){ _("顯示 QR 碼…"), m_qr, { 0 } };
				mi[n++] = (MenuItem){ _("複製虛擬 IP"), cn ? m_copyip : pm_menu_off, { 0 } };
				mi[n++] = (MenuItem){ _("續期…"), m_renew, { 0 } };
				mi[n++] = (MenuItem){ _("撤銷…"), m_revoke, { 0 } };
			}
			mi[n++] = (MenuItem){ _("刪除…"), m_delete, { 0 } };
			pm_ui_menu(U, mi, n);
		}
		y += h + 10;
	}
	para(cr, x, y + 4, w, 11.5, P.dim, 17, _("提示：在客戶端上按右鍵可以重新匯出、顯示 QR、複製虛擬 IP、續期、撤銷或刪除。"), 1);
	return y + 40;
}
static void cert_renew_done(int rc, const char *out) { result_from_job(_("完成"), _("續期沒有成功"), rc, out); }
static void renew_srv_pw(void) { char p[200]; snprintf(p, sizeof p, "%s\n", M.inbuf[0]); char *a[] = { "server-renew", "--ca-pass", NULL }; char *av[12]; vp_admin_argv(av, 12, a); job_start(_("正在續期伺服器憑證…"), av, p, cert_renew_done); memset(p, 0, sizeof p); }
static void renew_crl_pw(void) { char p[200]; snprintf(p, sizeof p, "%s\n", M.inbuf[0]); char *a[] = { "crl-renew", "--ca-pass", NULL }; char *av[12]; vp_admin_argv(av, 12, a); job_start(_("正在更新撤銷清單…"), av, p, cert_renew_done); memset(p, 0, sizeof p); }
static void renew_srv(void) { if (S.capass) modal_input(_("輸入 CA 密碼"), _("續期需要用 CA 簽發。"), _("CA 密碼"), NULL, 1, _("確定"), renew_srv_pw); else admin_job(_("正在續期伺服器憑證…"), "server-renew", NULL, NULL, NULL, NULL, cert_renew_done); }
static void renew_crl(void) { if (S.capass) modal_input(_("輸入 CA 密碼"), _("更新撤銷清單需要用 CA 簽發。"), _("CA 密碼"), NULL, 1, _("確定"), renew_crl_pw); else admin_job(_("正在更新撤銷清單…"), "crl-renew", NULL, NULL, NULL, NULL, cert_renew_done); }
static void restart_after(void) {}

static double sub_certs(cairo_t *cr, double x, double w, double y)
{
	VpnItem it[8]; int n = vp_cert_health(&S, it, 8);
	double dmin = 1e9;
	for (int i = 0; i < n; i++) { card(cr, x, y, w, 78); badge(cr, lv_badge(it[i].level), x + 28, y + 39, 9); txt(cr, x + 56, y + 30, 15, 1, P.text, it[i].title); txt(cr, x + 56, y + 52, 13, 0, lv_col(it[i].level) == P.good ? P.dim : lv_col(it[i].level), it[i].why); if (it[i].level != VP_OK) { (void)dmin; } y += 90; }
	if (S.min_client_end) { char b[200]; double d = days_to(S.min_client_end); snprintf(b, sizeof b, _("最早到期的客戶端憑證：%s（%s）"), fmt_date(S.min_client_end), d < 0 ? _("已過期") : _("還有幾天")); (void)b; }
	if (!n) { card(cr, x, y, w, 70); txt(cr, x + 24, y + 35, 14, 0, P.dim, _("讀不到憑證資訊（需要管理員建立過伺服器）。")); y += 84; }
	/* 建議放下方 */
	int worst = VP_OK; for (int i = 0; i < n; i++) if (it[i].level > worst) worst = it[i].level;
	txt(cr, x, y + 10, 15, 1, P.text, _("建議做法")); y += 32;
	note_box(cr, x, &y, w, worst == VP_OK ? P.good : lv_col(worst), worst == VP_OK ? _("憑證都在有效期內") : _("有憑證需要處理"), worst == VP_OK ? _("到期前 30 天會在總覽以橘色提醒。CA 憑證預設 10 年、伺服器與客戶端憑證預設 3 年。") : _("憑證過期後，客戶端會連不上。伺服器憑證與撤銷清單可以直接續期（客戶端不用更新）；CA 過期必須重建並重新發給所有客戶端。"));
	double bx = x;
	if (button(cr, bx, y, 190, 38, _("續期伺服器憑證"), worst == VP_OK ? B_NORMAL : B_PRIMARY) && !J.running) renew_srv(); bx += 202;
	if (button(cr, bx, y, 190, 38, _("更新撤銷清單"), B_NORMAL) && !J.running) renew_crl();
	return y + 70;
}
static double sub_diag(cairo_t *cr, double x, double w, double y)
{
	VpnItem it[24]; int n = vp_diagnose(&S, it, 24);
	int worst = VP_OK; for (int i = 0; i < n; i++) if (it[i].level > worst && it[i].level != VP_OFF) worst = it[i].level;
	txt(cr, x, y + 10, 15, 1, P.text, worst == VP_OK ? _("看起來都正常") : worst == VP_WARN ? _("有幾項需要注意") : _("有問題需要處理")); y += 34;
	for (int i = 0; i < n; i++) {
		double hh = it[i].advice[0] ? 76 : 56;
		card(cr, x, y, w, hh);
		badge(cr, lv_badge(it[i].level), x + 28, y + 28, 8);
		txt(cr, x + 54, y + 24, 13.5, 1, P.text, it[i].title);
		txte(cr, x + 54, y + 44, w - 80, 12, 0, P.dim, it[i].why);
		if (it[i].advice[0]) { char a[400]; snprintf(a, sizeof a, "%s%s", _("建議："), it[i].advice); txte(cr, x + 54, y + 62, w - 80, 12, 0, P.text, a); }
		y += hh + 8;
	}
	if (button(cr, x, y + 6, 150, 34, _("重新檢查"), B_NORMAL)) reload_start();
	return y + 60;
}
static void log_done2(int rc, const char *out)
{
	free(logbuf); logbuf = strdup(out ? out : ""); log_loaded = 1;
	if (rc != 0 && out && (strstr(out, "No journal files") || strstr(out, "insufficient permissions") || strstr(out, "not seeing messages"))) { free(logbuf); logbuf = strdup(_("你的帳號沒有權限讀取系統日誌。請把你加入 systemd-journal 群組，或在終端機執行：\nsudo journalctl -r -n 500 -u openvpn-server@pomelo")); }
}
static void fetch_ovpn_log(void) { char *av[] = { "journalctl", "-r", "-n", "500", "--no-pager", "-u", "openvpn-server@" VP_NAME, NULL }; job_start(_("正在讀取日誌…"), av, NULL, log_done2); }
static double sub_log(cairo_t *cr, double x, double w, double y)
{
	if (!log_loaded && !J.running) fetch_ovpn_log();
	if (button(cr, x, y, 110, 34, _("重新整理"), B_NORMAL) && !J.running) fetch_ovpn_log();
	if (button(cr, x + 122, y, 110, 34, _("複製"), B_NORMAL) && logbuf) copy_text(logbuf);
	txt(cr, x + 250, y + 17, 12, 0, P.dim, _("最近 500 行（新的在上面），錯誤以紅色標示"));
	y += 48;
	if (!logbuf) return y + 40;
	box(cr, x, y, w, 20, 0, P.bg, 0);
	int shown = 0; double yy = y + 12;
	char *c = strdup(logbuf), *save = NULL;
	for (char *l = strtok_r(c, "\n", &save); l && shown < 500; l = strtok_r(NULL, "\n", &save), shown++) {
		int err = strcasestr(l, "error") || strcasestr(l, "fail") || strcasestr(l, "AUTH_FAILED") || strcasestr(l, "denied") || strcasestr(l, "cannot");
		if (yy + 10 > clip_top_ - 40 && yy < clip_bot_ + 2000) {}
		txte(cr, x + 8, yy, w - 16, 11.5, 0, err ? P.bad : P.text, l);
		yy += 17;
	}
	free(c);
	return yy + 20;
}
static char bk_path[600];
static void backup_done(int rc, const char *out) { result_from_job(_("已匯出加密封存"), _("匯出沒有成功"), rc, out); }
static void backup_go(void)
{
	if (strcmp(M.inbuf[0], M.inbuf[1]) || strlen(M.inbuf[0]) < 8) { toast("%s", _("兩次密碼不一致，或少於 8 個字元")); modal = M_NONE; return; }
	char p[200]; snprintf(p, sizeof p, "%s\n", M.inbuf[0]);
	char *a[] = { "backup-export", "--out", bk_path, NULL }; char *av[12]; vp_admin_argv(av, 12, a);
	job_start(_("正在加密並匯出…"), av, p, backup_done); memset(p, 0, sizeof p);
}
static void ask_backup(void)
{
	PmFileType t[1] = { { "GPG", "gpg" } }; int ty = 0;
	if (!pm_file_dialog(_("儲存加密備份"), "pomelo-vpn", vp_app_icon, 1, getenv("HOME"), "pomelo-vpn-backup.tar.gpg", t, 1, &ty, bk_path, sizeof bk_path)) return;
	modal_input(_("設定封存密碼"), _("備份包含 CA 私鑰與所有客戶端私鑰，會用 gpg（AES-256）加密。密碼不會存放在任何地方，忘記就無法還原。"), _("密碼（至少 8 個字元）"), _("再輸入一次"), 1, _("加密並匯出"), backup_go);
	M.insecret = 1;
}
static void unin_done(int rc, const char *out) { result_from_job(_("已解除安裝伺服器"), _("解除安裝沒有成功"), rc, out); }
static void unin_keep(void) { admin_job(_("正在解除安裝…"), "uninstall", "--keep-pki", "--confirm", "pomelo", NULL, unin_done); }
static void unin_all_go(void) { if (!strcmp(M.inbuf[0], "pomelo")) admin_job(_("正在刪除全部…"), "uninstall", "--all", "--confirm", "pomelo", NULL, unin_done); else toast("%s", _("名稱不符，沒有刪除")); }
static void unin_all(void) { modal_input(_("刪除全部資料"), _("這會刪除 CA 與所有客戶端憑證、私鑰與伺服器設定，無法復原；所有客戶端都會失效。請輸入伺服器名稱「pomelo」確認。"), _("伺服器名稱"), NULL, 0, _("全部刪除"), unin_all_go); M.danger = 1; }
static void autostart_toggle(int on) { admin_job(on ? _("設定開機自動啟動…") : _("取消開機自動啟動…"), "service", on ? "enable" : "disable", NULL, NULL, NULL, admin_done_reload); }
static double sub_server(cairo_t *cr, double x, double w, double y)
{
	card(cr, x, y, w, 150);
	txt(cr, x + 22, y + 28, 14.5, 1, P.text, _("服務"));
	char b[200]; snprintf(b, sizeof b, _("狀態：%s　%s:%d／%s　子網路 %s"), S.active ? _("運作中") : S.failed ? _("啟動失敗") : _("已停止"), S.cfg.host, S.cfg.port, S.cfg.tcp ? "TCP" : "UDP", S.cfg.subnet);
	txte(cr, x + 22, y + 52, w - 44, 12.5, 0, P.dim, b);
	double bx = x + 22, by = y + 70;
	const char *lb[] = { N_("啟動"), N_("停止"), N_("重新啟動"), N_("重新載入") }; const char *cmd[] = { "start", "stop", "restart", "reload" };
	for (int i = 0; i < 4; i++) { if (button(cr, bx, by, 110, 36, _(lb[i]), i == 0 && !S.active ? B_PRIMARY : B_NORMAL) && !J.running) svc(cmd[i]); bx += 122; }
	txt(cr, x + 22, y + 130, 13, 0, P.text, _("開機自動啟動"));
	int en = S.enabled; if (toggle(cr, x + 150, y + 118, &en) && !J.running) autostart_toggle(en);
	y += 168;
	card(cr, x, y, w, 188);
	txt(cr, x + 22, y + 28, 14.5, 1, P.text, _("設定與備份"));
	double bx2 = x + 22;
	if (button(cr, bx2, y + 46, 200, 36, _("編輯網路設定…"), B_NORMAL)) { wiz_open_edit(); scroll_[9] = 0; } bx2 += 212;
	if (button(cr, bx2, y + 46, 200, 36, _("備份 PKI 與設定…"), B_NORMAL) && !J.running) ask_backup();
	para(cr, x + 22, y + 92, w - 44, 12, P.dim, 17, _("編輯網路設定會重新產生設定檔並重新啟動服務；如果對外位址、連接埠或通訊協定改了，要重新匯出客戶端的設定檔。備份是用 gpg 密碼加密的單一檔案；也可以改用「備份」程式把 /etc/openvpn/pomelo-pki 與 /var/lib/pomelo-vpn 納入備份（需要管理員）。"), 1);
	y += 204;
	card(cr, x, y, w, 128);
	txt(cr, x + 22, y + 28, 14.5, 1, P.bad, _("解除安裝"));
	para(cr, x + 22, y + 40, w - 44, 12, P.dim, 17, _("會停止服務，並還原由 pomelo-vpn 做的防火牆、NAT 與轉送設定。"), 1);
	if (button(cr, x + 22, y + 74, 280, 36, _("解除安裝（保留憑證與客戶端紀錄）"), B_NORMAL) && !J.running) modal_confirm(_("解除安裝伺服器"), _("會停止並關閉服務、還原防火牆與 NAT 設定、刪除伺服器設定檔。CA 與客戶端憑證會保留，之後重新設定就能繼續用。"), NULL, NULL, _("解除安裝"), 1, unin_keep);
	if (button(cr, x + 314, y + 74, 250, 36, _("解除安裝並刪除全部…"), B_DANGER) && !J.running) unin_all();
	return y + 150;
}
static double page_ovpn(cairo_t *cr, double cx, double cw)
{
	double x = cx + 32, w = cw - 64, y = 28;
	txt(cr, x, y + 14, 22, 1, P.text, "OpenVPN");
	y += 44;
	if (!have_data) { txt(cr, x, y + 20, 13, 0, P.dim, _("正在讀取狀態…")); return y + 60; }
	if (!S.configured) {
		y += banner(cr, x, y, w, VP_OFF, _("尚未設定 OpenVPN 伺服器"), S.installed ? _("用精靈幾個步驟建立憑證、設定檔、防火牆與第一個客戶端。") : _("先安裝 OpenVPN 與 easy-rsa；精靈的第一步會幫你下載。")) + 20;
		if (button(cr, x, y, 220, 42, _("開始設定"), B_PRIMARY)) act_wizard(NULL);
		return y + 80;
	}
	y += banner(cr, x, y, w, S.level, S.head, S.sub) + 16;
	double sx = x;
	for (int i = 0; i < SUB_N; i++) { pm_font(cr, 13, 0); double bw = pm_textw(cr, _(sub_names[i])) + 28; int sel = ovpn_sub == i; if (sel) box(cr, sx, y, bw, 34, 17, P.accent, 1); else if (hov(sx, y, bw, 34)) box(cr, sx, y, bw, 34, 17, P.hover, 1); txtc(cr, sx + bw / 2, y + 17, 13, sel, sel ? 0xffffff : P.text, _(sub_names[i])); if (clk(sx, y, bw, 34)) { ovpn_sub = i; if (i == SUB_LOG) log_loaded = 0; } sx += bw + 6; }
	y += 50;
	switch (ovpn_sub) {
	case SUB_CLIENTS: return sub_clients(cr, x, w, y);
	case SUB_CERTS: return sub_certs(cr, x, w, y);
	case SUB_DIAG: return sub_diag(cr, x, w, y);
	case SUB_LOG: return sub_log(cr, x, w, y);
	default: return sub_server(cr, x, w, y);
	}
}

/* ---------------------------------------------------------------- 設定 */
static char ipsvc[220]; static int set_init;
static double page_set(cairo_t *cr, double cx, double cw)
{
	double x = cx + 32, w = cw - 64, y = 28;
	if (!set_init) { snprintf(ipsvc, sizeof ipsvc, "%s", ip_service()); set_init = 1; }
	txt(cr, x, y + 14, 22, 1, P.text, _("設定"));
	y += 48;
	card(cr, x, y, w, 150);
	txt(cr, x + 22, y + 28, 14.5, 1, P.text, _("偵測公網 IP 用的服務"));
	para(cr, x + 22, y + 40, w - 44, 12, P.dim, 17, _("只有在精靈裡按「偵測公網 IP」並確認後才會連線，只用 HTTPS，對方只看得到連線來源位址。要改用自己信任的服務可以在這裡修改（必須是 https:// 開頭）。"), 1);
	int bad = !vp_valid_https_url(ipsvc);
	input(cr, x + 22, y + 90, w - 44 - 110, 34, ipsvc, sizeof ipsvc, 8101, "https://api.ipify.org", bad);
	if (button(cr, x + w - 22 - 100, y + 90, 100, 34, _("儲存"), B_PRIMARY) && !bad) { pm_conf_set("vpn.ipservice", ipsvc); toast("%s", _("已儲存")); }
	y += 168;
	card(cr, x, y, w, 150);
	txt(cr, x + 22, y + 28, 14.5, 1, P.text, _("關於安全與隱私"));
	para(cr, x + 22, y + 40, w - 44, 12.5, P.dim, 18, _("這個程式不常駐、不自己連到外部網站（除非你按了偵測或下載）。所有會改變系統的動作都經由管理員驗證（polkit）的輔助程式 pomelo-vpn-admin，它只接受固定的子命令與驗證過的參數。CA 密碼、auth key 只經管道傳遞，不上命令列、不寫檔、不進日誌。"), 1);
	y += 168;
	card(cr, x, y, w, 96);
	txt(cr, x + 22, y + 28, 14.5, 1, P.text, _("版本與授權"));
	char b[300]; snprintf(b, sizeof b, _("Pomelo VPN %s　GPL-3.0-or-later　OpenVPN（GPL-2.0 加 OpenSSL 例外）、easy-rsa（GPL-2.0）、Tailscale 用戶端（BSD-3-Clause）"), VP_VERSION);
	para(cr, x + 22, y + 40, w - 44, 12.5, P.dim, 18, b, 1);
	return y + 130;
}
