/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-ts2.h — Tailscale 頁面（gui-ts.h 的後半）：登入、選項、完成與管理頁 */
static void ts_simple_done(int rc, const char *out) { reload_start(); if (rc != 0) result_from_job("", _("操作沒有成功"), rc, out); }
static void ts_cmd(const char *label, const char *a1, const char *a2, const char *a3)
{
	char *av[8]; int k = 0;
	av[k++] = "tailscale"; av[k++] = (char *)a1; if (a2) av[k++] = (char *)a2; if (a3) av[k++] = (char *)a3; av[k] = NULL;
	job_start(label, av, NULL, ts_simple_done);
}
static void ts_op_done(int rc, const char *out) { result_from_job(_("已允許你操作 Tailscale"), _("設定沒有成功"), rc, out); ts_note[0] = 0; }
static void ts_set_operator(void) { admin_job(_("正在設定…"), "ts-operator", NULL, NULL, NULL, NULL, ts_op_done); }
static void ts_service_done(int rc, const char *out) { result_from_job(_("Tailscale 服務已啟動"), _("啟動沒有成功"), rc, out); }
static void ts_start_service(void) { admin_job(_("正在啟動 Tailscale 服務…"), "ts-service", "enable", NULL, NULL, NULL, ts_service_done); }
static void ts_logout_do(void) { ts_cmd(_("正在登出…"), "logout", NULL, NULL); }
static void ts_netcheck_done(int rc, const char *out) { ts_nc_done = 1; vp_ts_parse_netcheck(out ? out : "", &ts_nc); snprintf(ts_netcheck, sizeof ts_netcheck, "%s", out ? out : ""); }
static void ts_run_netcheck(void) { char *av[] = { "tailscale", "netcheck", NULL }; job_start(_("正在做網路檢查（約 10 秒）…"), av, NULL, ts_netcheck_done); }
static void ts_log_done(int rc, const char *out) { free(ts_logbuf); ts_logbuf = strdup(out ? out : ""); ts_log_loaded = 1; }
static void ts_fetch_log(void) { char *av[] = { "journalctl", "-r", "-n", "300", "--no-pager", "-u", "tailscaled", NULL }; job_start(_("正在讀取日誌…"), av, NULL, ts_log_done); }
static void tm_copyip(const Arg *a) { (void)a; if (ts_cur_peer >= 0) copy_text(S.ts.peers[ts_cur_peer].ip4); }
static void tm_copyname(const Arg *a) { (void)a; if (ts_cur_peer >= 0) copy_text(S.ts.peers[ts_cur_peer].dns[0] ? S.ts.peers[ts_cur_peer].dns : S.ts.peers[ts_cur_peer].name); }
static void tm_exit_on(const Arg *a) { (void)a; if (ts_cur_peer >= 0 && S.ts.peers[ts_cur_peer].ip4[0]) { static char arg[100]; snprintf(arg, sizeof arg, "--exit-node=%s", S.ts.peers[ts_cur_peer].ip4); ts_cmd(_("正在切換出口節點…"), "set", arg, NULL); } }
static void tm_exit_off(const Arg *a) { (void)a; ts_cmd(_("正在取消出口節點…"), "set", "--exit-node=", NULL); }
static void ask_logout(void) { modal_confirm(_("登出 Tailscale"), _("登出後這台電腦會離開你的 Tailscale 網路，需要重新登入才能再連線。"), NULL, NULL, _("登出"), 1, ts_logout_do); }

static double ts_banner(cairo_t *cr, double x, double y, double w)
{
	const char *b = S.ts.backend;
	int lv = !S.ts_daemon ? VP_BAD : !S.ts.valid ? VP_WARN : !strcmp(b, "Running") ? (S.ts.nhealth ? VP_WARN : VP_OK) : VP_WARN;
	char head[200], sub[300];
	if (!S.ts_daemon) { snprintf(head, sizeof head, "%s", _("Tailscale 服務沒有運作")); snprintf(sub, sizeof sub, "%s", _("tailscaled 沒有在跑，Tailscale 無法連線。")); }
	else if (!S.ts.valid) { snprintf(head, sizeof head, "%s", _("讀不到 Tailscale 狀態")); snprintf(sub, sizeof sub, "%s", _("tailscale status 沒有回應。")); }
	else if (!strcmp(b, "Running")) {
		if (S.ts.nhealth) { snprintf(head, sizeof head, _("有注意事項：%s"), S.ts.health[0]); snprintf(sub, sizeof sub, _("已連線，這台的 Tailscale IP 是 %s。"), S.ts.ip4); }
		else { snprintf(head, sizeof head, "%s", _("Tailscale 已連線")); snprintf(sub, sizeof sub, _("這台電腦在你的 Tailscale 網路裡，有 %d 台對等裝置。"), S.ts.npeers); }
	}
	else if (!strcmp(b, "NeedsLogin")) { snprintf(head, sizeof head, "%s", _("需要登入")); snprintf(sub, sizeof sub, "%s", _("還沒登入，請用下面的精靈登入。")); }
	else if (!strcmp(b, "NeedsMachineAuth")) { snprintf(head, sizeof head, "%s", _("等待管理員核准這台裝置")); snprintf(sub, sizeof sub, "%s", _("到 Tailscale 管理後台核准後就會連線。")); }
	else if (!strcmp(b, "Stopped")) { snprintf(head, sizeof head, "%s", _("Tailscale 已斷線")); snprintf(sub, sizeof sub, "%s", _("你按過斷線。按「連線」就會重新加入。")); }
	else { snprintf(head, sizeof head, "%s", _("Tailscale 正在啟動")); snprintf(sub, sizeof sub, "%s", _("稍等幾秒。")); }
	return banner(cr, x, y, w, lv, head, sub);
}

static double ts_step_login(cairo_t *cr, double x, double w, double y)
{
	txt(cr, x, y + 12, 18, 1, P.text, _("步驟 1：登入")); y += 34;
	y += para(cr, x, y, w, 13, P.dim, 19, _("按「登入」後會產生一個登入網址，用瀏覽器打開並登入 Tailscale 帳號即可。這個帳號與協調服務由 Tailscale 公司提供（有免費方案）；這台電腦會把裝置資訊註冊在它的伺服器上。"), 1) + 8;
	note_box(cr, x, &y, w, P.info, _("如實說明"), _("Tailscale 用戶端是開源的，但登入與裝置協調依賴 Tailscale 公司的雲端服務。想完全自己掌控，可以在下面的進階選項填入自架的登入伺服器（Headscale，開源）；本程式不會幫你安裝 Headscale。"));
	if (J.running && ts_wait_since) {
		const char *u = ts_url[0] ? ts_url : find_url(J.buf);
		if (u && u != ts_url) snprintf(ts_url, sizeof ts_url, "%s", u);
		card(cr, x, y, w, 150);
		txt(cr, x + 22, y + 28, 14.5, 1, P.text, ts_url[0] ? _("請在瀏覽器打開這個網址登入") : _("正在取得登入網址…"));
		if (ts_url[0]) {
			txte(cr, x + 22, y + 56, w - 44, 13, 0, P.accent, ts_url);
			double bx = x + 22;
			if (button(cr, bx, y + 76, 150, 34, _("在瀏覽器開啟"), B_PRIMARY)) open_url(ts_url);
			bx += 162;
			if (button(cr, bx, y + 76, 100, 34, _("複製"), B_NORMAL)) copy_text(ts_url);
			bx += 112;
			if (button(cr, bx, y + 76, 140, 34, _("顯示 QR 碼"), B_NORMAL)) { qr_url_mode = 1; qr_show(ts_url); }
		}
		char t[100]; long left = 300 - (long)(time(NULL) - ts_wait_since);
		snprintf(t, sizeof t, _("等待登入完成…（%ld 秒後逾時）"), left < 0 ? 0 : left);
		txt(cr, x + 22, y + 130, 12.5, 0, P.dim, t);
		if (button(cr, x + w - 122, y + 100, 100, 34, _("取消"), B_NORMAL)) { job_cancel(); ts_wait_since = 0; }
		if (left < 0) { job_cancel(); ts_wait_since = 0; snprintf(ts_note, sizeof ts_note, "%s", _("等了 5 分鐘沒有登入，已取消。可以再按一次登入。")); }
		return y + 164;
	}
	if (ts_note[0]) {
		note_box(cr, x, &y, w, P.warn, NULL, ts_note);
		double bx = x;
		if (strstr(ts_note, "管理員權限")) { if (button(cr, bx, y, 300, 34, _("允許我操作 Tailscale（只需要一次）"), B_NORMAL) && !J.running) ts_set_operator(); bx += 312; }
		if (strstr(ts_note, "tailscaled")) { if (button(cr, bx, y, 220, 34, _("啟動 Tailscale 服務"), B_NORMAL) && !J.running) ts_start_service(); }
		y += 46;
	}
	checkbox(cr, x, y + 12, _("改用 auth key 登入（進階，不用開瀏覽器）"), &ts_use_key, w); y += 32;
	if (ts_use_key) {
		input_secret = 1;
		int bad = ts_authkey[0] && !vp_valid_authkey(ts_authkey);
		input(cr, x, y, 520, 34, ts_authkey, sizeof ts_authkey, 8201, "tskey-auth-…", bad);
		input_secret = 0;
		y += 44;
		para(cr, x, y, w, 12, P.dim, 17, _("auth key 只經管道交給 tailscale，不放在命令列、不寫入檔案；用完立刻清除。注意：auth key 等於登入權限，外洩的人可以把裝置加到你的網路，請用「一次性」且有時效的 key。"), 1); y += 52;
	}
	checkbox(cr, x, y + 12, _("進階：使用自架的登入伺服器（Headscale）"), &ts_adv, w); y += 32;
	if (ts_adv) { input(cr, x, y, 520, 34, ts_login, sizeof ts_login, 8202, "https://headscale.example.com", ts_login[0] && !vp_valid_https_url(ts_login)); y += 46; }
	y += 8;
	int can = !ts_use_key || vp_valid_authkey(ts_authkey);
	if (ts_adv && ts_login[0] && !vp_valid_https_url(ts_login)) can = 0;
	if (can) { if (button(cr, x, y, 160, 40, _("登入"), B_PRIMARY) && !J.running) ts_do_login(); }
	else { box(cr, x, y, 160, 40, 8, P.line, 1); txtc(cr, x + 80, y + 20, 13, 1, P.dim, _("登入")); }
	return y + 70;
}
static double ts_step_opts(cairo_t *cr, double x, double w, double y)
{
	ts_lan_detect();
	txt(cr, x, y + 12, 18, 1, P.text, _("步驟 2：選項")); y += 34;
	y += para(cr, x, y, w, 13, P.dim, 19, _("每一項都有白話說明；不確定就維持預設。可以隨時回到這裡修改。"), 1) + 8;
	struct { const char *t, *d; int *v; } opts[] = {
		{ N_("接受其他裝置通告的子網路由"), N_("讓這台電腦能直接存取別的裝置分享出來的網段（例如家裡的區網）。風險：網路裡的其他管理員可以影響你的路由。"), &ts_o_routes },
		{ N_("使用 Tailscale 的 DNS（MagicDNS）"), N_("可以用裝置名稱連線，但會改變這台電腦的 DNS 設定。"), &ts_o_dns },
		{ N_("啟用 Tailscale SSH"), N_("讓 Tailscale 代為驗證 SSH 連線，不用管理金鑰。風險：能連到這台的人可以依 ACL 規則登入；請確認 ACL。"), &ts_o_ssh },
		{ N_("當作出口節點"), N_("讓其他裝置的所有上網流量經由這台電腦出去。需要 IP 轉送與管理後台核准；風險：別人的流量會從你家的網路出去。"), &ts_o_exit },
	};
	for (size_t i = 0; i < 4; i++) {
		double hh = para(cr, 0, 0, w - 130, 12, P.dim, 17, _(opts[i].d), 0) + 40;
		card(cr, x, y, w, hh);
		txt(cr, x + 20, y + 24, 13.5, 1, P.text, _(opts[i].t));
		para(cr, x + 20, y + 36, w - 130, 12, P.dim, 17, _(opts[i].d), 1);
		toggle(cr, x + w - 64, y + hh / 2 - 12, opts[i].v);
		y += hh + 8;
	}
	txt(cr, x, y + 10, 13.5, 1, P.text, _("通告子網路由：讓你的 Tailscale 裝置能存取這台電腦所在的區網")); y += 28;
	if (!ts_nlan) { txt(cr, x, y + 10, 12.5, 0, P.dim, _("沒有偵測到私有區網網段")); y += 26; }
	for (int i = 0; i < ts_nlan; i++) { checkbox(cr, x, y + 12, ts_lan[i], &ts_lansel[i], w); y += 28; }
	if (ts_adv_any() || ts_o_exit) note_box(cr, x, &y, w, P.warn, _("需要兩件事"), S.ip_forward ? _("通告路由與出口節點都要在 Tailscale 管理後台核准才會生效（Machines → 該裝置 → Edit route settings）。") : _("① 要開啟 IP 轉送（按「套用」時會一併幫你寫入 /etc/sysctl.d/99-pomelo-tailscale.conf）。② 路由與出口節點要在 Tailscale 管理後台核准才會生效。"));
	txt(cr, x, y + 12, 13, 1, P.text, _("本機主機名稱（可留空）")); y += 22;
	input(cr, x, y, 300, 34, ts_host, sizeof ts_host, 8203, "my-laptop", ts_host[0] && !vp_valid_tsname(ts_host)); y += 48;
	if (ts_note[0]) { note_box(cr, x, &y, w, P.bad, NULL, ts_note); }
	int can = (!ts_host[0] || vp_valid_tsname(ts_host));
	if (can) { if (button(cr, x, y, 160, 40, _("套用"), B_PRIMARY) && !J.running) ts_apply(); }
	else { box(cr, x, y, 160, 40, 8, P.line, 1); txtc(cr, x + 80, y + 20, 13, 1, P.dim, _("套用")); }
	if (button(cr, x + 172, y, 140, 40, _("略過"), B_GHOST)) ts_step = -1;
	return y + 70;
}
static double ts_step_done(cairo_t *cr, double x, double w, double y)
{
	txt(cr, x, y + 12, 18, 1, P.text, _("步驟 3：完成")); y += 34;
	card(cr, x, y, w, 150);
	badge(cr, S_OK, x + 30, y + 30, 9);
	txt(cr, x + 54, y + 30, 15, 1, P.text, _("這台電腦已加入 Tailscale 網路"));
	char t[400];
	snprintf(t, sizeof t, _("IPv4：%s\nIPv6：%s\nMagicDNS 名稱：%s\n版本：%s　狀態：%s"), S.ts.ip4[0] ? S.ts.ip4 : "—", S.ts.ip6[0] ? S.ts.ip6 : "—", S.ts.self_dns[0] ? S.ts.self_dns : "—", S.ts.version[0] ? S.ts.version : S.ts_ver, S.ts.backend);
	para(cr, x + 54, y + 48, w - 80, 13, P.text, 21, t, 1);
	y += 164;
	if (ts_adv_any() || ts_o_exit) note_box(cr, x, &y, w, P.warn, _("下一步：到管理後台核准"), _("你通告的子網路由或出口節點要到 Tailscale 管理後台（Machines 頁面）核准才會生效。也建議檢查 ACL（存取控制），決定哪些裝置可以互相連線。"));
	else note_box(cr, x, &y, w, P.info, _("提示"), _("建議到 Tailscale 管理後台檢查 ACL（存取控制），決定哪些裝置可以互相連線；也可以在後台設定金鑰到期時間。"));
	if (button(cr, x, y, 180, 40, _("前往管理頁"), B_PRIMARY)) ts_step = -1;
	return y + 70;
}

static double ts_sub_dev(cairo_t *cr, double x, double w, double y)
{
	double hh = 96;
	card(cr, x, y, w, hh);
	char t[400];
	txt(cr, x + 22, y + 28, 15, 1, P.text, S.ts.self_dns[0] ? S.ts.self_dns : S.ts.self_name);
	snprintf(t, sizeof t, _("IPv4 %s　IPv6 %s　版本 %s%s%s"), S.ts.ip4[0] ? S.ts.ip4 : "—", S.ts.ip6[0] ? S.ts.ip6 : "—", S.ts.version, S.ts.tailnet[0] ? _("　網路 ") : "", S.ts.tailnet);
	txte(cr, x + 22, y + 52, w - 44, 12.5, 0, P.dim, t);
	if (S.ts.nroutes || S.ts.self_exit_offer) { snprintf(t, sizeof t, "%s%s%s", S.ts.self_exit_offer ? _("出口節點：已通告　") : "", S.ts.nroutes ? _("已核准的子網路由：") : "", S.ts.nroutes ? S.ts.routes[0] : ""); txte(cr, x + 22, y + 74, w - 44, 12.5, 0, P.text, t); }
	double bx = x + w - 22;
	const char *b = S.ts.backend;
	if (!strcmp(b, "Running")) { double bw = btn_w(cr, _("斷線")); bx -= bw; if (button(cr, bx, y + 18, bw, 34, _("斷線"), B_NORMAL) && !J.running) ts_cmd(_("正在斷線…"), "down", NULL, NULL); }
	else { double bw = btn_w(cr, _("連線")); bx -= bw; if (button(cr, bx, y + 18, bw, 34, _("連線"), B_PRIMARY) && !J.running) ts_cmd(_("正在連線…"), "up", NULL, NULL); }
	{ double bw = btn_w(cr, _("登出")); bx -= bw + 8; if (button(cr, bx, y + 18, bw, 34, _("登出"), B_NORMAL) && !J.running) ask_logout(); }
	{ double bw = btn_w(cr, _("重新驗證")); bx -= bw + 8; if (button(cr, bx, y + 18, bw, 34, _("重新驗證"), B_NORMAL)) ts_step = 0; }
	y += hh + 14;
	txt(cr, x, y + 10, 15, 1, P.text, _("對等裝置")); y += 30;
	if (!S.ts.npeers) { card(cr, x, y, w, 60); txt(cr, x + 22, y + 30, 13.5, 0, P.dim, _("網路裡還沒有其他裝置。")); y += 74; }
	for (int i = 0; i < S.ts.npeers; i++) {
		const VpnPeer *p = &S.ts.peers[i];
		card(cr, x, y, w, 66);
		badge(cr, p->online ? S_OK : S_OFF, x + 28, y + 33, 7);
		txt(cr, x + 50, y + 24, 14, 1, P.text, p->name);
		pm_font(cr, 14, 1); double nx = x + 50 + pm_textw(cr, p->name) + 10, pw;
		if (p->online) { pill(cr, nx, y + 24, p->direct ? _("直連") : _("中繼"), p->direct ? P.good : P.warn, &pw); nx += pw + 6; }
		if (p->exit_active) { pill(cr, nx, y + 24, _("使用中的出口節點"), P.accent, &pw); nx += pw + 6; }
		else if (p->exit_option) { pill(cr, nx, y + 24, _("可當出口節點"), P.info, &pw); nx += pw + 6; }
		if (p->tags[0]) { pill(cr, nx, y + 24, p->tags, P.purple, &pw); }
		char m[300]; snprintf(m, sizeof m, "%s　%s　%s%s", p->ip4[0] ? p->ip4 : "—", p->os, p->online ? _("線上") : _("最後看到 "), p->online ? "" : p->lastseen);
		if (p->online && !p->direct && p->relay[0]) { size_t l = strlen(m); snprintf(m + l, sizeof m - l, "　relay %s", p->relay); }
		txte(cr, x + 50, y + 48, w - 260, 12, 0, P.dim, m);
		if (p->exit_option && p->online) {
			if (p->exit_active) { if (button(cr, x + w - 170, y + 16, 150, 34, _("不再使用出口"), B_NORMAL) && !J.running) tm_exit_off(NULL); }
			else if (button(cr, x + w - 170, y + 16, 150, 34, _("使用這個出口"), B_NORMAL) && !J.running) { ts_cur_peer = i; tm_exit_on(NULL); }
		}
		if (rc_in(x, y, w, 66) && !modal_open) {
			ts_cur_peer = i;
			MenuItem mi[5]; int n = 0;
			mi[n++] = (MenuItem){ _("複製 IP"), tm_copyip, { 0 } };
			mi[n++] = (MenuItem){ _("複製名稱"), tm_copyname, { 0 } };
			if (p->exit_option) mi[n++] = (MenuItem){ p->exit_active ? _("不再使用這個出口節點") : _("使用這個出口節點"), p->exit_active ? tm_exit_off : tm_exit_on, { 0 } };
			pm_ui_menu(U, mi, n);
		}
		y += 76;
	}
	return y + 20;
}
static double ts_sub_diag(cairo_t *cr, double x, double w, double y)
{
	VpnItem it[16]; int n = vp_ts_diagnose(&S, it, 16);
	for (int i = 0; i < n; i++) {
		double hh = it[i].advice[0] ? 76 : 56;
		card(cr, x, y, w, hh);
		badge(cr, lv_badge(it[i].level), x + 28, y + 28, 8);
		txt(cr, x + 54, y + 24, 13.5, 1, P.text, it[i].title);
		txte(cr, x + 54, y + 44, w - 80, 12, 0, P.dim, it[i].why);
		if (it[i].advice[0]) { char a[400]; snprintf(a, sizeof a, "%s%s", _("建議："), it[i].advice); txte(cr, x + 54, y + 62, w - 80, 12, 0, P.text, a); }
		y += hh + 8;
	}
	para(cr, x, y + 6, w, 11.5, P.dim, 17, _("MTU 提示：若網頁能開但大檔案卡住，可能是路徑 MTU 太小；Tailscale 預設 1280，一般不用調整。"), 1);
	return y + 60;
}
static double ts_sub_net(cairo_t *cr, double x, double w, double y)
{
	if (button(cr, x, y, 180, 36, _("執行網路檢查"), B_PRIMARY) && !J.running) ts_run_netcheck();
	y += 52;
	if (!ts_nc_done) { para(cr, x, y, w, 13, P.dim, 19, _("網路檢查會測試 UDP 是否通、有沒有 IPv4／IPv6、到最近中繼伺服器（DERP）的延遲。需要連到 Tailscale 的伺服器。"), 1); return y + 80; }
	card(cr, x, y, w, 110);
	struct { const char *t; int v; } c[] = { { "UDP", ts_nc.udp }, { "IPv4", ts_nc.ipv4 }, { "IPv6", ts_nc.ipv6 } };
	for (int i = 0; i < 3; i++) { badge(cr, c[i].v ? S_OK : (i == 2 ? S_OFF : S_WARN), x + 30 + i * 150, y + 32, 8); txt(cr, x + 50 + i * 150, y + 32, 14, 1, P.text, c[i].t); txt(cr, x + 50 + i * 150, y + 54, 12, 0, P.dim, c[i].v ? _("可用") : _("不可用")); }
	char t[200]; snprintf(t, sizeof t, _("最近的中繼：%s（%d ms）"), ts_nc.nearest, ts_nc.nearest_ms);
	txt(cr, x + 22, y + 90, 13, 0, P.text, t);
	y += 124;
	if (!ts_nc.udp) note_box(cr, x, &y, w, P.warn, _("UDP 不通"), _("沒有 UDP 就只能走中繼，速度會慢。請確認防火牆沒有擋 UDP（尤其 41641），或路由器沒有封鎖。"));
	box(cr, x, y, w, 220, 8, P.dark ? 0x14161a : 0xf0f2f6, 1);
	cairo_save(cr); cairo_rectangle(cr, x, y, w, 220); cairo_clip(cr); para(cr, x + 10, y + 8, w - 20, 11, P.text, 15, ts_netcheck, 1); cairo_restore(cr);
	return y + 240;
}
static double ts_sub_log(cairo_t *cr, double x, double w, double y)
{
	if (!ts_log_loaded && !J.running) ts_fetch_log();
	if (button(cr, x, y, 110, 34, _("重新整理"), B_NORMAL) && !J.running) ts_fetch_log();
	txt(cr, x + 126, y + 17, 12, 0, P.dim, _("tailscaled 最近 300 行（新的在上面）"));
	y += 48;
	if (!ts_logbuf) return y + 40;
	double yy = y + 10; int shown = 0;
	char *c = strdup(ts_logbuf), *save = NULL;
	for (char *l = strtok_r(c, "\n", &save); l && shown < 300; l = strtok_r(NULL, "\n", &save), shown++) { int err = strcasestr(l, "error") || strcasestr(l, "fail"); txte(cr, x + 8, yy, w - 16, 11.5, 0, err ? P.bad : P.text, l); yy += 17; }
	free(c);
	return yy + 20;
}

static double page_ts(cairo_t *cr, double cx, double cw)
{
	double x = cx + 32, w = cw - 64, y = 28;
	txt(cr, x, y + 14, 22, 1, P.text, "Tailscale");
	y += 44;
	if (!have_data) { txt(cr, x, y + 20, 13, 0, P.dim, _("正在讀取狀態…")); return y + 60; }
	if (!S.ts_installed) {
		y += banner(cr, x, y, w, VP_OFF, _("還沒有安裝 Tailscale"), _("按「下載並安裝」取得軟體；之後回到這裡登入與設定。")) + 18;
		note_box(cr, x, &y, w, P.info, _("先了解"), _("Tailscale 不用開連接埠、不用公網 IP，適合自己的裝置互連。但它依賴 Tailscale 公司的協調伺服器（免費方案，第三方雲端服務，需要登入帳號）；用戶端本身是開源的。也可以改用自架的 Headscale。"));
		if (button(cr, x, y, 220, 42, _("前往下載與安裝"), B_PRIMARY)) page = PG_INSTALL;
		return y + 80;
	}
	if (ts_step < 0 && S.ts_daemon && !J.running && !ts_auto_done && (!S.ts.valid || !strcmp(S.ts.backend, "NeedsLogin"))) { ts_step = 0; ts_auto_done = 1; }
	y += ts_banner(cr, x, y, w) + 18;
	if (!S.ts_daemon) {
		note_box(cr, x, &y, w, P.bad, _("Tailscale 服務沒有運作"), _("按下面的按鈕啟動 tailscaled 並設成開機自動啟動。"));
		if (button(cr, x, y, 240, 40, _("啟動 Tailscale 服務"), B_PRIMARY) && !J.running) ts_start_service();
		return y + 80;
	}
	if (ts_step >= 0) {
		if (ts_step == 0) return ts_step_login(cr, x, w, y);
		if (ts_step == 1) return ts_step_opts(cr, x, w, y);
		return ts_step_done(cr, x, w, y);
	}
	double sx = x;
	for (int i = 0; i < TS_SUB_N; i++) {
		pm_font(cr, 13, 0); double bw = pm_textw(cr, _(ts_sub_names[i])) + 28; int sel = ts_sub == i;
		if (sel) box(cr, sx, y, bw, 34, 17, P.accent, 1); else if (hov(sx, y, bw, 34)) box(cr, sx, y, bw, 34, 17, P.hover, 1);
		txtc(cr, sx + bw / 2, y + 17, 13, sel, sel ? 0xffffff : P.text, _(ts_sub_names[i]));
		if (clk(sx, y, bw, 34)) { ts_sub = i; if (i == TS_SUB_LOG) ts_log_loaded = 0; if (i == TS_SUB_OPT) ts_step = 1; }
		sx += bw + 6;
	}
	y += 50;
	switch (ts_sub) {
	case TS_SUB_DEV: return ts_sub_dev(cr, x, w, y);
	case TS_SUB_DIAG: return ts_sub_diag(cr, x, w, y);
	case TS_SUB_NET: return ts_sub_net(cr, x, w, y);
	case TS_SUB_LOG: return ts_sub_log(cr, x, w, y);
	default: ts_step = 1; return ts_step_opts(cr, x, w, y);
	}
}
