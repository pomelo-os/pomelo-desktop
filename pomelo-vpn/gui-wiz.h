/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-wiz.h — OpenVPN 伺服器精靈（八步，一頁一件事）：
 *   確認軟體 → 網路設定 → 安全等級 → 建立憑證與設定 → 防火牆與轉送 → 啟動服務 → 建立第一個客戶端 → 完成 */
static int wiz_open, wiz_step, wiz_edit, client_then_save, wiz_show_err;
static void save_ovpn(void);
static char wiz_err[300];
enum { WS_SOFT, WS_NET, WS_SEC, WS_PKI, WS_FW, WS_START, WS_CLIENT, WS_DONE, WS_N };
static const char *const wiz_titles[WS_N] = { N_("確認軟體"), N_("網路設定"), N_("安全等級"), N_("建立憑證與設定"), N_("防火牆與轉送"), N_("啟動服務"), N_("建立客戶端"), N_("完成") };

static struct {
	char host[256], port[8], subnet[24], dns[20], cname[40], pass1[128], pass2[128];
	int proto, access, dnsmode, c2c, level, curve, capass;
	char lannet[4][24]; int lansel[4]; int nlan;
	int pki_state, fw_state, start_state;      /* 0 未做、1 進行中、2 成功、3 失敗 */
	char *ovpn;                                 /* 內嵌式 .ovpn（含私鑰，只放在記憶體） */
	char made[40];
	char build_log[1200];
	char ip_note[200];
	int started_ok;
} W;
static VpnIf wifs[32]; static int nwifs;
static VpnCfg wcfg;

static int skip_if(const char *n) { return !strcmp(n, "lo") || !strncmp(n, "docker", 6) || !strncmp(n, "veth", 4) || !strncmp(n, "br-", 3) || !strncmp(n, "virbr", 5) || !strncmp(n, "tun", 3) || !strncmp(n, "tailscale", 9) || !strncmp(n, "wg", 2) || !strncmp(n, "cni", 3) || !strncmp(n, "flannel", 7); }
static void wiz_detect_net(void)
{
	nwifs = vp_list_ifs(wifs, 32);
	W.nlan = 0;
	for (int i = 0; i < nwifs && W.nlan < 4; i++) {
		if (skip_if(wifs[i].ifname) || !vp_is_private_ipv4(wifs[i].ip) || wifs[i].prefix < 8 || wifs[i].prefix > 30) continue;
		uint32_t m = 0xFFFFFFFFu << (32 - wifs[i].prefix);
		char n[24]; vp_cidr_fmt(wifs[i].ip & m, wifs[i].prefix, n, sizeof n);
		int dup = 0; for (int j = 0; j < W.nlan; j++) if (!strcmp(W.lannet[j], n)) dup = 1;
		if (!dup) { snprintf(W.lannet[W.nlan], sizeof W.lannet[0], "%s", n); W.lansel[W.nlan] = W.nlan == 0; W.nlan++; }
	}
}
static void wiz_defaults(void)
{
	memset(&W, 0, sizeof W);
	snprintf(W.port, sizeof W.port, "1194");
	snprintf(W.subnet, sizeof W.subnet, "10.8.0.0/24");
	wiz_detect_net();
	char sug[24];
	if (!vp_suggest_subnet(wifs, nwifs, sug, sizeof sug)) snprintf(W.subnet, sizeof W.subnet, "%s", sug);
	W.level = VP_LV_MODERN; W.curve = VP_CURVE_P384; W.access = VP_ACC_HOST;
	wiz_err[0] = 0;
}
static void wiz_open_new(int keep_step)
{
	wiz_defaults();
	wiz_open = 1; if (!keep_step) wiz_step = 0;
	wiz_edit = 0;
	if (getenv("POMELO_VPN_DEMO_HOST")) snprintf(W.host, sizeof W.host, "%s", getenv("POMELO_VPN_DEMO_HOST"));
	if (getenv("POMELO_VPN_DEMO_STATE")) { int v = atoi(getenv("POMELO_VPN_DEMO_STATE")); W.pki_state = W.fw_state = W.start_state = v; }
}
static void wiz_open_edit(void)
{
	wiz_defaults();
	wiz_open = 1; wiz_edit = 1; wiz_step = WS_NET;
	snprintf(W.host, sizeof W.host, "%s", S.cfg.host);
	snprintf(W.port, sizeof W.port, "%d", S.cfg.port);
	snprintf(W.subnet, sizeof W.subnet, "%s", S.cfg.subnet);
	W.proto = S.cfg.tcp; W.access = S.cfg.access; W.c2c = S.cfg.c2c; W.level = S.cfg.level; W.curve = S.cfg.curve;
	for (int i = 0; i < W.nlan; i++) W.lansel[i] = 0;
	for (int j = 0; j < S.cfg.nlan; j++) { int f = 0; for (int i = 0; i < W.nlan; i++) if (!strcmp(W.lannet[i], S.cfg.lan[j])) { W.lansel[i] = 1; f = 1; } if (!f && W.nlan < 4) { snprintf(W.lannet[W.nlan], sizeof W.lannet[0], "%s", S.cfg.lan[j]); W.lansel[W.nlan++] = 1; } }
	if (S.cfg.ndns) { W.dnsmode = 1; snprintf(W.dns, sizeof W.dns, "%s", S.cfg.dns[0]); } else W.dnsmode = 2;
	W.pki_state = 0;
}
static void wiz_close(void) { wiz_open = 0; if (W.ovpn) { memset(W.ovpn, 0, strlen(W.ovpn)); free(W.ovpn); W.ovpn = NULL; } memset(W.pass1, 0, sizeof W.pass1); memset(W.pass2, 0, sizeof W.pass2); reload_start(); }

/* 目前畫面上的設定 → VpnCfg（驗證；失敗回傳 0 並把原因放在 wiz_err） */
static int wiz_cfg(VpnCfg *c)
{
	vp_cfg_defaults(c);
	snprintf(c->host, sizeof c->host, "%s", W.host);
	c->port = atoi(W.port); c->tcp = W.proto;
	snprintf(c->subnet, sizeof c->subnet, "%s", W.subnet);
	c->access = W.access; c->c2c = W.c2c; c->level = W.level; c->curve = W.curve;
	c->nlan = 0;
	if (W.access == VP_ACC_LAN) for (int i = 0; i < W.nlan; i++) if (W.lansel[i] && c->nlan < 4) snprintf(c->lan[c->nlan++], sizeof c->lan[0], "%s", W.lannet[i]);
	c->ndns = 0;
	if (W.dnsmode == 1) { snprintf(c->dns[0], sizeof c->dns[0], "%s", W.dns); c->ndns = 1; }
	else if (W.dnsmode == 0) {
		uint32_t gw; char ifn[40];
		if (vp_default_route(ifn, sizeof ifn, &gw) == 0 && vp_is_private_ipv4(gw)) { vp_ip_fmt(gw, c->dns[0], sizeof c->dns[0]); c->ndns = 1; }
	}
	snprintf(c->group, sizeof c->group, "%s", "nogroup");
	return vp_cfg_validate(c, wiz_err, sizeof wiz_err);
}

/* ---- 頁首與導覽 */
static double wiz_head(cairo_t *cr, double x, double w, int step, const char *sub)
{
	double y = 26;
	for (int i = 0; i < WS_N; i++) {
		double dx = x + i * 30;
		box(cr, dx, y, 24, 24, 12, i < step ? P.good : i == step ? P.accent : P.line, 1);
		char n[4]; snprintf(n, sizeof n, "%d", i + 1);
		txtc(cr, dx + 12, y + 12, 12, 1, i <= step ? 0xffffff : P.dim, n);
	}
	y += 52;
	txt(cr, x, y, 22, 1, P.text, _(wiz_titles[step]));
	y += 18;
	y += para(cr, x, y, w, 13, P.dim, 19, sub, 1) + 12;
	return y;
}
/* 回傳 -1 上一步、1 下一步、0 沒按 */
static int wiz_nav(cairo_t *cr, double x, double y, double w, int can_next, const char *next_label, int can_back)
{
	int r = 0;
	if (can_back && button(cr, x, y, 100, 36, _("上一步"), B_NORMAL)) r = -1;
	double nw = fmax(120, btn_w(cr, next_label));
	if (can_next) { if (button(cr, x + w - nw, y, nw, 36, next_label, B_PRIMARY)) r = 1; }
	else { box(cr, x + w - nw, y, nw, 36, 8, P.line, 1); txtc(cr, x + w - nw / 2, y + 18, 13, 1, P.dim, next_label); }
	if (button(cr, x + w - nw - 12 - 90, y, 90, 36, _("離開精靈"), B_GHOST)) { wiz_close(); r = 0; }
	return r;
}
static void sect(cairo_t *cr, double x, double *y, const char *t) { txt(cr, x, *y + 8, 14, 1, P.text, t); *y += 28; }
static void note_box(cairo_t *cr, double x, double *y, double w, unsigned col, const char *head, const char *body)
{
	double h = para(cr, 0, 0, w - 36, 12.5, P.text, 18, body, 0) + (head ? 34 : 18);
	box(cr, x, *y, w, h, 10, col, P.dark ? 0.2 : 0.12);
	box(cr, x, *y, 4, h, 2, col, 1);
	double yy = *y + 10;
	if (head) { txt(cr, x + 18, yy + 8, 13.5, 1, P.text, head); yy += 22; }
	para(cr, x + 18, yy, w - 36, 12.5, P.text, 18, body, 1);
	*y += h + 10;
}

/* ---- 偵測公網 IP（點了才做；先說明） */
static void on_ip_done(int rc, const char *out)
{
	char b[64] = ""; if (out) { snprintf(b, sizeof b, "%s", out); b[strcspn(b, "\r\n ")] = 0; }
	if (rc == 0 && vp_valid_ipv4(b, NULL)) { snprintf(W.host, sizeof W.host, "%s", b); snprintf(W.ip_note, sizeof W.ip_note, _("偵測到公網位址 %s（若它每隔一陣子會變，建議改用固定網域名稱或 DDNS）"), b); }
	else snprintf(W.ip_note, sizeof W.ip_note, "%s", _("偵測失敗：連不到偵測服務。你可以自己輸入位址，或到瀏覽器搜尋「我的 IP」。"));
}
static const char *ip_service(void) { const char *u = pm_conf_get("vpn.ipservice", "https://api.ipify.org"); return vp_valid_https_url(u) ? u : "https://api.ipify.org"; }
static void do_detect_ip(void)
{
	char *av[] = { "curl", "--proto", "=https", "--tlsv1.2", "-fsS", "-m", "10", (char *)ip_service(), NULL };
	job_start(_("正在偵測公網位址…"), av, NULL, on_ip_done);
}
static void ask_detect_ip(void)
{
	char b[500];
	snprintf(b, sizeof b, _("會用 HTTPS 連到這個公開服務查詢你的公網位址：\n%s\n\n對方只會看到你的連線來源位址（本來就會被看到的那個位址），不會傳出任何個人資料或這台電腦的資訊。服務網址可以在「設定」頁修改。"), ip_service());
	modal_confirm(_("偵測公網 IP"), b, NULL, NULL, _("連線並偵測"), 0, do_detect_ip);
}

/* ---- 步驟 1：網路 */
static int route_conflict(const char *subnet, char *what, size_t n)
{
	uint32_t net; int pf;
	if (!vp_parse_cidr(subnet, &net, &pf)) return 0;
	for (int i = 0; i < nwifs; i++) {
		uint32_t m = wifs[i].prefix ? 0xFFFFFFFFu << (32 - wifs[i].prefix) : 0;
		if (!strcmp(wifs[i].ifname, "lo")) continue;
		if (vp_cidr_overlap(net, pf, wifs[i].ip & m, wifs[i].prefix)) { char c[24]; vp_cidr_fmt(wifs[i].ip & m, wifs[i].prefix, c, sizeof c); snprintf(what, n, "%s（%s）", c, wifs[i].ifname); return 1; }
	}
	return 0;
}
static double wiz_page_net(cairo_t *cr, double x, double w)
{
	double y = wiz_head(cr, x, w, WS_NET, _("決定客戶端要連到哪裡、用什麼方式連，以及連進來後能存取什麼。預設值都是安全的，通常只要填對外位址。"));
	sect(cr, x, &y, _("對外位址"));
	input(cr, x, y, w - 240, 34, W.host, sizeof W.host, 8001, _("例如 vpn.example.com 或 203.0.113.5"), W.host[0] && !vp_valid_host(W.host));
	if (button(cr, x + w - 228, y, 228, 34, _("偵測公網 IP…"), B_NORMAL) && !J.running) ask_detect_ip();
	y += 44;
	para(cr, x, y, w, 12, P.dim, 17, _("客戶端會連到這個位址。建議用固定的網域名稱（DDNS 也可以）。我們不會自動連到外部網站查詢你的位址。"), 1); y += 40;
	if (W.ip_note[0]) { note_box(cr, x, &y, w, P.info, NULL, W.ip_note); }
	/* 本機位址與 NAT */
	char ifl[600] = ""; int shown = 0;
	for (int i = 0; i < nwifs; i++) { if (skip_if(wifs[i].ifname)) continue; char ip[20]; vp_ip_fmt(wifs[i].ip, ip, sizeof ip); size_t l = strlen(ifl); snprintf(ifl + l, sizeof ifl - l, "%s%s：%s/%d", shown ? "　" : "", wifs[i].ifname, ip, wifs[i].prefix); shown++; }
	txt(cr, x, y + 8, 12.5, 1, P.dim, _("這台電腦的位址")); y += 22;
	y += para(cr, x, y, w, 12.5, P.text, 18, ifl[0] ? ifl : _("找不到網路介面"), 1) + 8;
	if (S.behind_nat) {
		char b[500]; snprintf(b, sizeof b, _("這台電腦用的是私有位址（%s），應該是在路由器後面。外面的客戶端要連進來，必須在路由器設定「連接埠轉發」：把 %s %s 轉發到 %s。設定好後，可以請朋友或用手機行動網路（不要用家裡 Wi-Fi）測試連線。"), S.lan_ip, W.proto ? "TCP" : "UDP", W.port, S.lan_ip);
		note_box(cr, x, &y, w, P.warn, _("在路由器後面（NAT）"), b);
	}
	y += 6;
	sect(cr, x, &y, _("通訊協定與連接埠"));
	const char *pl[] = { N_("UDP（建議）"), N_("TCP 443（穿越嚴格網路）") };
	int old = W.proto;
	if (segment(cr, x, y, 34, pl, 2, &W.proto) && W.proto != old) snprintf(W.port, sizeof W.port, W.proto ? "443" : "1194");
	double sgw = segment_w(cr, pl, 2);
	txt(cr, x + sgw + 24, y + 17, 13, 0, P.dim, _("連接埠"));
	pm_font(cr, 13, 0);
	int pbad = !vp_valid_port(atoi(W.port));
	input(cr, x + sgw + 40 + pm_textw(cr, _("連接埠")), y, 100, 34, W.port, sizeof W.port, 8002, "1194", pbad);
	y += 46;
	if (W.proto) note_box(cr, x, &y, w, P.warn, NULL, _("TCP 比 UDP 慢、延遲較高（TCP 包 TCP 會互相干擾重送），只在 UDP 被擋時才建議使用。"));
	int pn = atoi(W.port);
	if (vp_valid_port(pn) && vp_port_in_use(pn, W.proto) && !(S.configured && S.active && S.cfg.port == pn)) note_box(cr, x, &y, w, P.bad, _("這個連接埠已經被占用"), _("本機有別的程式正在使用這個連接埠，OpenVPN 會啟動失敗。換一個連接埠，或先停掉那個程式。"));
	y += 4;
	sect(cr, x, &y, _("VPN 子網路"));
	input(cr, x, y, 220, 34, W.subnet, sizeof W.subnet, 8003, "10.8.0.0/24", !vp_valid_vpn_subnet(W.subnet, NULL, 0));
	txt(cr, x + 236, y + 17, 12.5, 0, P.dim, _("VPN 客戶端會從這個網段拿到位址（私有網段，/16 到 /29）"));
	y += 44;
	char what[100];
	if (route_conflict(W.subnet, what, sizeof what)) {
		char b[400], sug[24] = ""; vp_suggest_subnet(wifs, nwifs, sug, sizeof sug);
		snprintf(b, sizeof b, _("這個網段與本機的 %s 重疊，客戶端會分不清封包該往哪走。建議改用 %s。"), what, sug[0] ? sug : "10.99.0.0/24");
		note_box(cr, x, &y, w, P.bad, _("VPN 子網路衝突"), b);
		if (sug[0] && button(cr, x, y, 200, 30, _("改用建議的網段"), B_PRIMARY)) snprintf(W.subnet, sizeof W.subnet, "%s", sug);
		if (sug[0]) y += 40;
	}
	sect(cr, x, &y, _("客戶端連進來後可以存取"));
	const char *al[] = { N_("只有這台電腦"), N_("整個區網"), N_("所有流量走 VPN") };
	segment(cr, x, y, 34, al, 3, &W.access); y += 44;
	if (W.access == VP_ACC_HOST) para(cr, x, y, w, 12, P.dim, 17, _("最安全：客戶端只能存取這台電腦上的服務，到不了你的區網。"), 1), y += 24;
	else if (W.access == VP_ACC_LAN) {
		y += para(cr, x, y, w, 12, P.dim, 17, _("客戶端可以存取你選的區網網段（需要 IP 轉送與 NAT，下一步幫你設定）。"), 1) + 4;
		for (int i = 0; i < W.nlan; i++) { char l[100]; snprintf(l, sizeof l, "%s", W.lannet[i]); checkbox(cr, x, y + 12, l, &W.lansel[i], w); y += 28; }
		if (!W.nlan) { txt(cr, x, y + 10, 12.5, 0, P.warn, _("找不到私有區網網段；請改選其他模式")); y += 26; }
	} else {
		note_box(cr, x, &y, w, P.warn, _("所有流量走 VPN"), _("客戶端的所有網路流量（包含上網）都會經過這台電腦。需要 IP 轉送與 NAT，也建議設定 DNS，並確認這台電腦的頻寬夠用。"));
	}
	y += 6;
	sect(cr, x, &y, _("DNS"));
	const char *dl[] = { N_("本機路由器"), N_("自己輸入"), N_("不推送") };
	segment(cr, x, y, 34, dl, 3, &W.dnsmode);
	if (W.dnsmode == 1) input(cr, x + 340, y, 200, 34, W.dns, sizeof W.dns, 8004, "1.1.1.1", W.dns[0] && !vp_valid_ipv4(W.dns, NULL));
	y += 46;
	if (W.access == VP_ACC_ALL && W.dnsmode == 2) note_box(cr, x, &y, w, P.warn, NULL, _("所有流量走 VPN 卻不推送 DNS，客戶端的網域查詢可能還是走原本的網路，有洩漏的風險。建議推送 DNS。"));
	txt(cr, x, y + 12, 13, 0, P.text, _("允許客戶端互相通訊")); toggle(cr, x + w - 50, y, &W.c2c); y += 36;
	if (W.c2c) note_box(cr, x, &y, w, P.warn, NULL, _("開啟後，任何一個客戶端都能存取其他客戶端。預設關閉比較安全。"));
	VpnCfg c; int ok = wiz_cfg(&c);
	if (wiz_err[0] && wiz_show_err) note_box(cr, x, &y, w, P.bad, _("需要修正"), _(wiz_err));
	y += 6;
	int r = wiz_nav(cr, x, y, w, ok || 1, _("下一步"), 1);
	if (r == -1) wiz_step = wiz_edit ? WS_NET : WS_SOFT;
	if (r == 1) { if (!ok) wiz_show_err = 1; else { wiz_err[0] = 0; wiz_show_err = 0; wiz_step = WS_SEC; scroll_[9] = 0; } }
	return y + 70;
}

/* ---- 步驟 0：軟體 */
static double wiz_page_soft(cairo_t *cr, double x, double w)
{
	double y = wiz_head(cr, x, w, WS_SOFT, _("建立 VPN 伺服器需要 OpenVPN 與 easy-rsa（憑證工具）。缺少的話，在這裡按一下就會下載並安裝。"));
	if (vp_is_el()) {
		note_box(cr, x, &y, w, P.warn, _("Rocky Linux：先啟用 EPEL 與 CRB"), _("openvpn、easy-rsa、qrencode 在 EPEL 軟體庫裡。"));
		if (button(cr, x, y, 180, 32, _("啟用 EPEL 與 CRB"), B_PRIMARY) && !J.running) ask_epel();
		y += 46;
	}
	static const int idx[3] = { 0, 1, 2 };
	for (int k = 0; k < 3; k++) {
		int i = idx[k];
		const VpnSoft *sf = &vp_soft[i];
		int inst = soft_installed(i);
		card(cr, x, y, w, 70);
		badge(cr, inst ? S_OK : sf->optional ? S_OFF : S_BAD, x + 26, y + 35, 8);
		txt(cr, x + 50, y + 26, 14.5, 1, P.text, i == 1 ? "easy-rsa" : sf->deb);
		if (sf->optional) { double pw; pill(cr, x + 150, y + 26, _("選用"), P.info, &pw); }
		if (inst && soft_ver(i)[0]) txt(cr, x + 50, y + 48, 12, 0, P.dim, soft_ver(i));
		else txte(cr, x + 50, y + 48, w - 260, 12, 0, P.dim, _(sf->what));
		if (!inst) { if (button(cr, x + w - 170, y + 17, 150, 36, _("下載並安裝"), B_PRIMARY) && !J.running) ask_install(i == 1 ? "easy-rsa" : sf->deb, sf->deb, soft_src(i), sf->lic); }
		else txtr(cr, x + w - 24, y + 35, 13, 1, P.good, _("已安裝"));
		y += 82;
	}
	if (!S.installed || !S.easyrsa) note_box(cr, x, &y, w, P.info, NULL, _("沒有網路也可以先把套件檔放在資料夾裡自己安裝（見「下載與安裝」頁最下方的說明）。"));
	y += 8;
	int ok = S.installed && S.easyrsa;
	int r = wiz_nav(cr, x, y, w, ok, _("下一步"), 0);
	if (r == 1) { wiz_step = WS_NET; scroll_[9] = 0; }
	return y + 70;
}

/* ---- 步驟 2：安全等級與預覽 */
static double wiz_page_sec(cairo_t *cr, double x, double w)
{
	double y = wiz_head(cr, x, w, WS_SEC, _("預設的「現代」等級已經是目前建議的做法，大多數人不用改。下面可以看到將產生的設定檔，每一行都有白話說明。"));
	const char *ll[] = { N_("現代（建議）"), N_("相容舊客戶端") };
	segment(cr, x, y, 34, ll, 2, &W.level); y += 46;
	if (W.level == VP_LV_MODERN) para(cr, x, y, w, 12.5, P.dim, 18, _("TLS 1.2 以上（支援 1.3）、tls-crypt 控制通道加密、AES-256-GCM 與 ChaCha20-Poly1305、橢圓曲線憑證、客戶端憑證必備、撤銷清單、降權執行。"), 1), y += 44;
	else note_box(cr, x, &y, w, P.warn, _("不安全：相容舊客戶端"), _("額外允許 AES-256-CBC（舊版 OpenVPN 或某些路由器的用戶端才需要）。CBC 沒有內建驗證，安全性比 GCM 低。只有在確定有舊客戶端連不上時才選，並計畫之後升級。"));
	txt(cr, x, y + 8, 13, 1, P.text, _("憑證曲線")); y += 24;
	const char *cl[] = { N_("secp384r1（建議）"), N_("prime256v1（較快）") };
	segment(cr, x, y, 34, cl, 2, &W.curve); y += 50;
	checkbox(cr, x, y + 12, _("替 CA 私鑰加上密碼（進階）"), &W.capass, w); y += 30;
	if (W.capass) {
		para(cr, x, y, w, 12, P.dim, 17, _("好處：就算有人拿到伺服器上的檔案，也不能擅自簽發憑證。代價：之後每次新增或撤銷客戶端都要輸入這個密碼。密碼不會存放在任何地方，忘記就無法再簽發。最安全的做法是把 CA 私鑰離線保存。"), 1); y += 54;
		input_secret = 1;
		input(cr, x, y, 280, 34, W.pass1, sizeof W.pass1, 8010, _("CA 密碼（至少 8 個字元）"), 0);
		input(cr, x + 296, y, 280, 34, W.pass2, sizeof W.pass2, 8011, _("再輸入一次"), W.pass2[0] && strcmp(W.pass1, W.pass2));
		input_secret = 0;
		y += 46;
	} else para(cr, x, y, w, 12, P.dim, 17, _("預設不加密 CA 私鑰，方便之後新增客戶端。私鑰只有 root 讀得到（權限 0600，目錄 0700）。"), 1), y += 30;
	y += 8;
	txt(cr, x, y + 8, 14, 1, P.text, _("將產生的設定檔（/etc/openvpn/server/pomelo.conf）")); y += 28;
	VpnCfg c; VpnLine L[64]; int n = 0;
	char hsave[256]; snprintf(hsave, sizeof hsave, "%s", W.host);
	if (!W.host[0]) snprintf(W.host, sizeof W.host, "vpn.example.com");
	int okc = wiz_cfg(&c);
	snprintf(W.host, sizeof W.host, "%s", hsave);
	if (okc) n = vp_server_lines(&c, L, 64);
	double ph = n * 26 + 16;
	if (n > 0) {
		box(cr, x, y, w, ph, 10, P.dark ? 0x14161a : 0xf0f2f6, 1);
		for (int i = 0; i < n; i++) {
			txte(cr, x + 14, y + 20 + i * 26, w * 0.5 - 24, 12, 0, P.text, L[i].line);
			txte(cr, x + w * 0.52, y + 20 + i * 26, w * 0.48 - 14, 11.5, 0, P.dim, _(L[i].why));
		}
		y += ph + 10;
	} else { note_box(cr, x, &y, w, P.bad, _("需要修正"), wiz_err[0] ? _(wiz_err) : _("請先回上一步完成網路設定")); }
	int ok = okc && (!W.capass || (strlen(W.pass1) >= 8 && !strcmp(W.pass1, W.pass2)));
	int r = wiz_nav(cr, x, y, w, ok, _("下一步"), 1);
	if (r == -1) wiz_step = WS_NET;
	if (r == 1) { wiz_step = WS_PKI; scroll_[9] = 0; }
	return y + 70;
}

/* ---- 步驟 3：建立 PKI 與設定 */
static char conf_argstore[32][64];
static int conf_args(const VpnCfg *c, char **av, int max)
{
	int k = 0, s = 0;
#define P(x) do { if (k < max - 1) av[k++] = (x); } while (0)
#define PS(...) do { if (s < 32 && k < max - 1) { snprintf(conf_argstore[s], 64, __VA_ARGS__); av[k++] = conf_argstore[s++]; } } while (0)
	P("server-conf");
	P("--host"); PS("%s", c->host);
	P("--port"); PS("%d", c->port);
	P("--proto"); P(c->tcp ? "tcp" : "udp");
	P("--subnet"); PS("%s", c->subnet);
	P("--access"); P(c->access == VP_ACC_HOST ? "host" : c->access == VP_ACC_LAN ? "lan" : "all");
	for (int i = 0; i < c->nlan; i++) { P("--lan"); PS("%s", c->lan[i]); }
	for (int i = 0; i < c->ndns; i++) { P("--dns"); PS("%s", c->dns[i]); }
	if (c->c2c) P("--c2c");
	P("--level"); P(c->level == VP_LV_COMPAT ? "compat" : "modern");
	P("--curve"); P(c->curve == VP_CURVE_P256 ? "p256" : "p384");
	av[k] = NULL;
#undef P
#undef PS
	return k;
}
static void conf_done(int rc, const char *out)
{
	if (admin_ok(rc, out)) { W.pki_state = 2; snprintf(W.build_log, sizeof W.build_log, "%s", _("憑證與設定檔都建立好了。")); reload_start(); if (!wiz_edit) { wiz_step = WS_PKI; } }
	else { W.pki_state = 3; const char *e = vp_admin_err(out ? out : ""); snprintf(W.build_log, sizeof W.build_log, "%s", e ? _(e) : tail_text(out ? out : "", 600)); }
}
static void run_conf(void)
{
	VpnCfg c;
	if (!wiz_cfg(&c)) { W.pki_state = 3; snprintf(W.build_log, sizeof W.build_log, "%s", _(wiz_err)); return; }
	char *a[40], *av[48];
	conf_args(&c, a, 40);
	vp_admin_argv(av, 48, a);
	job_start(_("正在寫入伺服器設定…"), av, NULL, conf_done);
}
static void pki_done(int rc, const char *out)
{
	memset(W.pass1, 0, sizeof W.pass1); memset(W.pass2, 0, sizeof W.pass2);
	if (!admin_ok(rc, out)) { W.pki_state = 3; const char *e = vp_admin_err(out ? out : ""); snprintf(W.build_log, sizeof W.build_log, "%s", e ? _(e) : tail_text(out ? out : "", 600)); return; }
	run_conf();
}
static void run_pki(void)
{
	W.pki_state = 1; W.build_log[0] = 0;
	if (S.configured && wiz_edit) { run_conf(); return; }
	char *a[8]; int k = 0;
	a[k++] = "pki-init"; a[k++] = "--curve"; a[k++] = W.curve == VP_CURVE_P256 ? "p256" : "p384";
	if (W.capass) a[k++] = "--ca-pass";
	a[k] = NULL;
	char *av[16]; vp_admin_argv(av, 16, a);
	char pw[200]; snprintf(pw, sizeof pw, "%s\n", W.pass1);
	job_start(_("正在建立 CA 與憑證（需要幾秒鐘）…"), av, W.capass ? pw : NULL, pki_done);
	memset(pw, 0, sizeof pw);
}
static double wiz_page_pki(cairo_t *cr, double x, double w)
{
	double y = wiz_head(cr, x, w, WS_PKI, wiz_edit ? _("會用新的設定重新產生伺服器設定檔。已經發出去的客戶端憑證不受影響；如果對外位址、連接埠或通訊協定改了，客戶端的 .ovpn 需要重新匯出。") : _("接下來會在受保護的資料夾（/etc/openvpn/pomelo-pki，只有管理員讀得到）建立你自己的 CA、伺服器憑證、tls-crypt 金鑰與撤銷清單，再寫出伺服器設定檔。"));
	VpnCfg c; wiz_cfg(&c);
	char b[900];
	snprintf(b, sizeof b, _("對外位址：%s\n連接埠：%d／%s　子網路：%s\n客戶端可存取：%s\n安全等級：%s　曲線：%s　CA 密碼：%s"), c.host, c.port, c.tcp ? "TCP" : "UDP", c.subnet,
	         c.access == VP_ACC_HOST ? _("只有這台電腦") : c.access == VP_ACC_LAN ? _("整個區網") : _("所有流量走 VPN"), c.level == VP_LV_MODERN ? _("現代") : _("相容舊客戶端"), c.curve == VP_CURVE_P256 ? "prime256v1" : "secp384r1", W.capass ? _("有") : _("沒有"));
	card(cr, x, y, w, 120);
	para(cr, x + 20, y + 14, w - 40, 13.5, P.text, 22, b, 1);
	y += 134;
	note_box(cr, x, &y, w, P.info, _("建議"), _("CA 私鑰等於整個 VPN 的鑰匙，外洩就全盤失守。建立完成後，請用「備份 PKI」做一份加密備份，放在這台電腦以外的地方；更安全的做法是把 CA 私鑰離線保存。"));
	if (W.pki_state == 0) { if (button(cr, x, y, 220, 40, wiz_edit ? _("套用並重新產生設定檔") : _("建立憑證與設定檔"), B_PRIMARY) && !J.running) run_pki(); y += 54; }
	else if (W.pki_state == 1) { txt(cr, x, y + 14, 13.5, 0, P.dim, _("建立中…")); y += 40; }
	else if (W.pki_state == 2) { note_box(cr, x, &y, w, P.good, _("完成"), W.build_log); }
	else { note_box(cr, x, &y, w, P.bad, _("沒有成功"), W.build_log); if (button(cr, x, y, 120, 34, _("重試"), B_NORMAL) && !J.running) { W.pki_state = 0; } y += 46; }
	int r = wiz_nav(cr, x, y, w, W.pki_state == 2, wiz_edit ? _("完成") : _("下一步"), W.pki_state != 1);
	if (r == -1) wiz_step = WS_SEC;
	if (r == 1) { if (wiz_edit) { admin_job(_("正在重新啟動服務…"), "service", "restart", NULL, NULL, NULL, NULL); wiz_close(); toast("%s", _("設定已更新；若位址或連接埠改了，請重新匯出客戶端設定檔")); } else { wiz_step = WS_FW; scroll_[9] = 0; } }
	return y + 70;
}

/* ---- 步驟 4：防火牆與轉送 */
static void fw_done(int rc, const char *out)
{
	if (admin_ok(rc, out)) { W.fw_state = 2; snprintf(W.build_log, sizeof W.build_log, "%s", _("防火牆與轉送已設定好（改動前已自動備份）。")); reload_start(); }
	else { W.fw_state = 3; const char *e = vp_admin_err(out ? out : ""); snprintf(W.build_log, sizeof W.build_log, "%s", e ? _(e) : tail_text(out ? out : "", 600)); }
}
static void run_fw(void) { W.fw_state = 1; W.build_log[0] = 0; admin_job(_("正在設定防火牆與轉送…"), "fw-apply", "--mode", "auto", NULL, NULL, fw_done); }
static void copy_mono(void) { copy_text(M.mono); }
static void show_fw_cmds(void)
{
	VpnCfg c; if (!S.configured) { wiz_cfg(&c); } else c = S.cfg;
	char t[1800] = "";
	const char *pr = c.tcp ? "tcp" : "udp";
	if (!strcmp(S.fwtype, "firewalld")) snprintf(t, sizeof t, "sudo firewall-cmd --permanent --add-port=%d/%s\nsudo firewall-cmd --permanent --zone=trusted --add-source=%s\n%ssudo firewall-cmd --reload", c.port, pr, c.subnet, c.access != VP_ACC_HOST ? "sudo firewall-cmd --permanent --new-policy pomelo-vpn\nsudo firewall-cmd --permanent --policy pomelo-vpn --add-ingress-zone trusted\nsudo firewall-cmd --permanent --policy pomelo-vpn --add-egress-zone ANY\nsudo firewall-cmd --permanent --policy pomelo-vpn --set-target ACCEPT\nsudo firewall-cmd --permanent --policy pomelo-vpn --add-masquerade\n" : "");
	else if (!strcmp(S.fwtype, "ufw")) snprintf(t, sizeof t, "sudo ufw allow %d/%s\nsudo ufw allow in on tun0 from %s\n%s", c.port, pr, c.subnet, c.access != VP_ACC_HOST ? "sudo ufw route allow from SUBNET\n（再在 /etc/ufw/before.rules 的 *filter 之前加入 *nat 區塊：\n-A POSTROUTING -s SUBNET ! -o tun+ -j MASQUERADE，然後 sudo ufw reload）" : "");
	else snprintf(t, sizeof t, "sudo iptables -A INPUT -p %s --dport %d -j ACCEPT\n%s", pr, c.port, c.access != VP_ACC_HOST ? "echo 1 | sudo tee /proc/sys/net/ipv4/ip_forward\nsudo iptables -t nat -A POSTROUTING -s SUBNET ! -o tun+ -j MASQUERADE\nsudo iptables -A FORWARD -s SUBNET -j ACCEPT\nsudo iptables -A FORWARD -d SUBNET -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT" : "");
	char *p;
	while ((p = strstr(t, "SUBNET"))) { char tmp[1900]; snprintf(tmp, sizeof tmp, "%.*s%s%s", (int)(p - t), t, c.subnet, p + 6); snprintf(t, sizeof t, "%s", tmp); }
	modal_confirm(_("建議指令"), _("如果你想自己設定，可以照下面的指令做（不會自動執行）。按「複製」放到剪貼簿。"), t, NULL, _("複製"), 0, NULL);
	M.ok = copy_mono;
}
static double wiz_page_fw(cairo_t *cr, double x, double w)
{
	double y = wiz_head(cr, x, w, WS_FW, _("要讓外面的人連進來，防火牆要放行 VPN 連接埠；要讓客戶端存取區網或走 VPN 上網，還需要開啟 IP 轉送與 NAT。這一步可以一鍵設定。"));
	VpnCfg c; if (S.configured) c = S.cfg; else wiz_cfg(&c);
	const char *fwn = !strcmp(S.fwtype, "firewalld") ? "firewalld" : !strcmp(S.fwtype, "ufw") ? "ufw" : !strcmp(S.fwtype, "iptables") ? "iptables" : _("沒有偵測到啟用中的防火牆管理員（將使用 iptables 自己的規則）");
	card(cr, x, y, w, 70 + (c.access != VP_ACC_HOST ? 52 : 0));
	char l1[300]; snprintf(l1, sizeof l1, _("偵測到的防火牆：%s"), fwn);
	txt(cr, x + 20, y + 24, 13.5, 1, P.text, l1);
	char l2[300]; snprintf(l2, sizeof l2, _("① 開放 %d/%s（讓客戶端連進來）"), c.port, c.tcp ? "TCP" : "UDP");
	txt(cr, x + 20, y + 48, 13, 0, P.text, l2);
	if (c.access != VP_ACC_HOST) {
		txt(cr, x + 20, y + 72, 13, 0, P.text, _("② 開啟 IP 轉送（寫入 /etc/sysctl.d/99-pomelo-vpn.conf）"));
		txt(cr, x + 20, y + 96, 13, 0, P.text, _("③ NAT 與轉送規則：只加在自己的鏈（POMELO_VPN_*）或標記區塊，可隨時還原"));
	}
	y += 84 + (c.access != VP_ACC_HOST ? 52 : 0);
	note_box(cr, x, &y, w, P.info, _("安全與並存"), _("改動前會自動備份（iptables-save、ufw 與 firewalld 設定）。規則由 pomelo-vpn 管理，會在防火牆管理員（pomelo-firewall）的 NAT 表顯示為「由 pomelo-vpn 管理（唯讀）」，不會和它衝突。不確定時可以改成只顯示指令自己做。"));
	if (vp_is_dnf() && c.port != 1194) note_box(cr, x, &y, w, P.warn, NULL, _("你用的是非標準連接埠；在 Fedora／Rocky 的 SELinux 下，下一步啟動前會先替它加上 openvpn_port_t 標籤。"));
	if (W.fw_state == 0) {
		if (button(cr, x, y, 200, 40, _("一鍵設定"), B_PRIMARY) && !J.running) run_fw();
		if (button(cr, x + 212, y, 190, 40, _("顯示建議指令"), B_NORMAL)) show_fw_cmds();
		y += 54;
	} else if (W.fw_state == 1) { txt(cr, x, y + 14, 13.5, 0, P.dim, _("設定中…")); y += 40; }
	else if (W.fw_state == 2) note_box(cr, x, &y, w, P.good, _("完成"), W.build_log);
	else { note_box(cr, x, &y, w, P.bad, _("沒有成功"), W.build_log); if (button(cr, x, y, 120, 34, _("重試"), B_NORMAL) && !J.running) W.fw_state = 0; y += 46; }
	int r = wiz_nav(cr, x, y, w, W.fw_state != 1, W.fw_state == 2 ? _("下一步") : _("略過，下一步"), 0);
	if (r == 1) { wiz_step = WS_START; scroll_[9] = 0; }
	return y + 70;
}

/* ---- 步驟 5：啟動 */
static char start_log[1800];
static void log_done(int rc, const char *out) { snprintf(start_log, sizeof start_log, "%s", tail_text(out ? out : "", 1500)); }
static void start_done(int rc, const char *out)
{
	reload_start();
	if (admin_ok(rc, out)) { W.start_state = 2; W.started_ok = 1; return; }
	W.start_state = 3;
	const char *e = vp_admin_err(out ? out : "");
	snprintf(W.build_log, sizeof W.build_log, "%s", e ? _(e) : _("服務沒有啟動。"));
	char *av[] = { "journalctl", "-r", "-n", "40", "--no-pager", "-u", "openvpn-server@" VP_NAME, NULL };
	(void)av;
}
static void enable_done(int rc, const char *out)
{
	if (!admin_ok(rc, out)) { W.start_state = 3; snprintf(W.build_log, sizeof W.build_log, "%s", _("無法設定開機自動啟動。")); return; }
	admin_job(_("正在啟動 OpenVPN 伺服器…"), "service", "start", NULL, NULL, NULL, start_done);
}
static void selinux_done(int rc, const char *out)
{
	if (rc != 0 && out && strstr(out, "ERR:")) { W.start_state = 3; const char *e = vp_admin_err(out); snprintf(W.build_log, sizeof W.build_log, "%s", e ? _(e) : ""); return; }
	admin_job(_("正在設定開機自動啟動…"), "service", "enable", NULL, NULL, NULL, enable_done);
}
static void run_start(void) { W.start_state = 1; W.build_log[0] = 0; start_log[0] = 0; admin_job(_("正在檢查 SELinux 標籤…"), "selinux-port", NULL, NULL, NULL, NULL, selinux_done); }
static void fetch_log(void) { char *av[] = { "journalctl", "-r", "-n", "60", "--no-pager", "-u", "openvpn-server@" VP_NAME, NULL }; job_start(_("正在讀取日誌…"), av, NULL, log_done); }
static double wiz_page_start(cairo_t *cr, double x, double w)
{
	double y = wiz_head(cr, x, w, WS_START, _("啟動 OpenVPN 伺服器，並設成開機自動啟動。啟動後會自動檢查：服務、連接埠、虛擬網卡。"));
	if (W.start_state == 0) { if (button(cr, x, y, 220, 40, _("啟動伺服器"), B_PRIMARY) && !J.running) run_start(); y += 54; }
	else if (W.start_state == 1) { txt(cr, x, y + 14, 13.5, 0, P.dim, _("啟動中…")); y += 40; }
	if (W.start_state >= 2 || (W.start_state == 0 && S.active)) {
		struct { int ok; const char *t; } ck[3] = { { S.active, _("服務正在運作") }, { S.listening, _("連接埠正在監聽") }, { S.tun_up, _("虛擬網卡 tun 已建立") } };
		card(cr, x, y, w, 128);
		for (int i = 0; i < 3; i++) { badge(cr, ck[i].ok ? S_OK : S_BAD, x + 30, y + 30 + i * 34, 8); txt(cr, x + 54, y + 30 + i * 34, 14, 0, P.text, ck[i].t); }
		y += 142;
	}
	if (W.start_state == 3 || (W.start_state == 2 && !S.active && have_data)) {
		note_box(cr, x, &y, w, P.bad, _("服務沒有成功啟動"), W.build_log[0] ? W.build_log : _("看一下下面的日誌。常見原因：連接埠被占用、設定語法錯誤、tun 裝置不可用、SELinux 擋住。"));
		if (!start_log[0] && !J.running) fetch_log();
		if (start_log[0]) { box(cr, x, y, w, 190, 8, P.dark ? 0x14161a : 0xf0f2f6, 1); cairo_save(cr); cairo_rectangle(cr, x, y, w, 190); cairo_clip(cr); para(cr, x + 10, y + 8, w - 20, 11, P.text, 15, start_log, 1); cairo_restore(cr); y += 202; }
		if (button(cr, x, y, 120, 34, _("重試"), B_NORMAL) && !J.running) W.start_state = 0;
		y += 46;
	}
	int r = wiz_nav(cr, x, y, w, W.start_state == 2 || S.active, _("下一步"), 0);
	if (r == 1) { wiz_step = WS_CLIENT; scroll_[9] = 0; }
	return y + 70;
}

/* ---- 步驟 6：客戶端 */
static int qr_url_mode;
static void qr_show(const char *data)
{
	char *av[] = { "qrencode", "-t", "ASCII", "-m", "0", "-o", "-", NULL };
	char *o = NULL;
	if (!vp_have("qrencode")) { modal_result(_("需要 qrencode"), _("產生 QR 碼需要先安裝 qrencode（到「下載與安裝」頁）。"), NULL); return; }
	int rc = vp_run(av, data, NULL, &o, 1 << 20, 10);
	if (rc != 0 || !o || !*o) { modal_result(_("設定檔太大，無法用 QR 碼"), _("這份設定檔含有憑證與金鑰，超過 QR 碼能容納的大小。請改用「存成檔案」再傳到手機（用 USB、AirDrop 類的近距離傳輸或加密的通訊軟體）。"), NULL); free(o); return; }
	int n = 0; char *lines[200]; int nl = 0;
	for (char *save = NULL, *l = strtok_r(o, "\n", &save); l && nl < 200; l = strtok_r(NULL, "\n", &save)) { lines[nl++] = l; }
	n = nl;
	if (n < 8) { free(o); return; }
	memset(&M, 0, sizeof M);
	M.qr = calloc((size_t)n * n, 1); M.qr_n = n;
	for (int r = 0; r < n; r++) for (int c = 0; c < n && c * 2 < (int)strlen(lines[r]); c++) M.qr[r * n + c] = lines[r][c * 2] == '#';
	M.kind = M_QR; modal = M_QR; snprintf(M.title, sizeof M.title, "%s", _("用手機掃描"));
	M.qr_until = time(NULL) + 60; M.qr_url = qr_url_mode; qr_url_mode = 0;
	free(o);
}
static void client_done(int rc, const char *out)
{
	memset(W.pass1, 0, sizeof W.pass1);
	char *ov = out ? vp_admin_ovpn(out) : NULL;
	if (rc == 0 && ov) { if (W.ovpn) { memset(W.ovpn, 0, strlen(W.ovpn)); free(W.ovpn); } W.ovpn = ov; if (W.cname[0]) snprintf(W.made, sizeof W.made, "%s", W.cname); W.build_log[0] = 0; reload_start(); if (client_then_save) { client_then_save = 0; if (!wiz_open) { save_ovpn(); } } }
	else { free(ov); const char *e = vp_admin_err(out ? out : ""); snprintf(W.build_log, sizeof W.build_log, "%s", e ? _(e) : _("建立客戶端失敗")); }
}
static void do_make_client(const char *name, const char *pass)
{
	char *a[6]; int k = 0;
	a[k++] = "client-add"; a[k++] = (char *)name;
	if (S.capass) a[k++] = "--ca-pass";
	a[k] = NULL;
	char *av[16]; vp_admin_argv(av, 16, a);
	char pw[200]; snprintf(pw, sizeof pw, "%s\n", pass ? pass : "");
	job_start(_("正在簽發客戶端憑證…"), av, S.capass ? pw : NULL, client_done);
	memset(pw, 0, sizeof pw);
}
static void save_ovpn(void)
{
	if (!W.ovpn) return;
	PmFileType t[1] = { { "OpenVPN", "ovpn" } }; int ty = 0; char path[600], nm[80];
	snprintf(nm, sizeof nm, "%s.ovpn", W.made);
	const char *home = getenv("HOME");
	if (pm_file_dialog(_("儲存客戶端設定檔"), "pomelo-vpn", vp_app_icon, 1, home, nm, t, 1, &ty, path, sizeof path)) {
		int r = vp_save_private(path, W.ovpn, 0);
		if (r == -2) { const char *b[] = { _("取消"), _("覆蓋") }; if (pm_ask(_("檔案已經存在"), "pomelo-vpn", vp_app_icon, _("這個檔案已經存在，要覆蓋嗎？"), b, 2, 0, 0) == 1) r = vp_save_private(path, W.ovpn, 1); else return; }
		if (r == 0) toast(_("已存到 %s（權限 0600）"), path); else toast("%s", _("無法存檔（路徑不可寫入或是特殊檔案）"));
	}
}
static char import_tmp[300];
static void import_done(int rc, const char *out) { if (import_tmp[0]) unlink(import_tmp); import_tmp[0] = 0; result_from_job(_("已匯入到這台電腦的 VPN 客戶端（網路設定的 VPN 區）"), _("匯入沒有成功"), rc, out); }
static void import_local(void)
{
	if (!W.ovpn) return;
	const char *rd = getenv("XDG_RUNTIME_DIR"); if (!rd || !*rd) rd = "/tmp";
	snprintf(import_tmp, sizeof import_tmp, "%s/pomelo-vpn-%d.ovpn", rd, (int)getpid());
	unlink(import_tmp);
	if (vp_save_private(import_tmp, W.ovpn, 0)) { toast("%s", _("無法建立暫存檔")); import_tmp[0] = 0; return; }
	char *av[] = { "nmcli", "connection", "import", "type", "openvpn", "file", import_tmp, NULL };
	if (job_start(_("正在匯入…"), av, NULL, import_done)) { unlink(import_tmp); import_tmp[0] = 0; }
}
static void make_client_from_modal(void) { if (vp_valid_name(M.inbuf[0])) { snprintf(W.cname, sizeof W.cname, "%s", M.inbuf[0]); do_make_client(W.cname, M.inbuf[1]); } }
static void qr_confirmed(void) { if (W.ovpn) qr_show(W.ovpn); }
static void ask_qr(void)
{
	modal_confirm(_("顯示 QR 碼"), _("警告：這個 QR 碼包含你的私鑰，任何人掃到就等於拿到你的 VPN 帳號。\n只在沒有別人看得到螢幕、也沒有攝影機拍到的地方顯示；60 秒後會自動隱藏。"), NULL, _("我了解，四周沒有別人"), _("顯示"), 0, qr_confirmed);
}
static double wiz_page_client(cairo_t *cr, double x, double w)
{
	double y = wiz_head(cr, x, w, WS_CLIENT, _("每個人、每台裝置各用一個客戶端，這樣某一台遺失時可以只撤銷它。名稱只能用字母、數字與 - _ .。"));
	if (!W.ovpn) {
		txt(cr, x, y + 8, 13, 1, P.text, _("客戶端名稱")); y += 22;
		int bad = W.cname[0] && !vp_valid_name(W.cname);
		input(cr, x, y, 300, 34, W.cname, sizeof W.cname, 8020, _("例如 my-phone"), bad);
		if (bad) txt(cr, x + 316, y + 17, 12.5, 0, P.bad, _("名稱不合法"));
		y += 46;
		if (S.capass) { txt(cr, x, y + 8, 13, 1, P.text, _("CA 密碼")); y += 22; input_secret = 1; input(cr, x, y, 300, 34, W.pass1, sizeof W.pass1, 8021, _("簽發憑證需要 CA 密碼"), 0); input_secret = 0; y += 46; }
		int can = vp_valid_name(W.cname) && (!S.capass || W.pass1[0]);
		if (can) { if (button(cr, x, y, 220, 40, _("簽發憑證並產生設定檔"), B_PRIMARY) && !J.running) do_make_client(W.cname, W.pass1); }
		else { box(cr, x, y, 220, 40, 8, P.line, 1); txtc(cr, x + 110, y + 20, 13, 1, P.dim, _("簽發憑證並產生設定檔")); }
		y += 54;
		if (W.build_log[0]) note_box(cr, x, &y, w, P.bad, _("沒有成功"), W.build_log);
	} else {
		char t[200]; snprintf(t, sizeof t, _("客戶端「%s」已建立"), W.made);
		note_box(cr, x, &y, w, P.good, t, _("下面的設定檔是單一檔案，內含 CA、憑證、私鑰與 tls-crypt 金鑰。它等於這個客戶端的 VPN 帳號：請妥善保管，不要貼在聊天室或寄給不信任的人。"));
		double bx = x;
		if (button(cr, bx, y, 150, 38, _("存成檔案…"), B_PRIMARY)) save_ovpn(); bx += 162;
		if (button(cr, bx, y, 150, 38, _("顯示 QR 碼…"), B_NORMAL)) ask_qr();
		bx += 162;
		if (button(cr, bx, y, 250, 38, _("匯入到這台電腦的 VPN 客戶端"), B_NORMAL) && !J.running) import_local();
		y += 54;
		para(cr, x, y, w, 12.5, P.dim, 18, _("手機：安裝 OpenVPN Connect（iOS／Android）或 OpenVPN for Android，匯入這個 .ovpn。電腦：安裝 OpenVPN 客戶端（Linux 用 NetworkManager 的 VPN 匯入；Windows 與 macOS 用 OpenVPN Connect）。"), 1);
		y += 52;
	}
	int r = wiz_nav(cr, x, y, w, 1, W.ovpn ? _("完成") : _("略過，稍後再建立"), 0);
	if (r == 1) { wiz_step = WS_DONE; scroll_[9] = 0; if (W.ovpn) { memset(W.ovpn, 0, strlen(W.ovpn)); free(W.ovpn); W.ovpn = NULL; } }
	return y + 70;
}

/* ---- 步驟 7：完成 */
static double wiz_page_done(cairo_t *cr, double x, double w)
{
	double y = wiz_head(cr, x, w, WS_DONE, _("OpenVPN 伺服器設定好了。下面是摘要與建議的下一步。"));
	VpnCfg c = S.configured ? S.cfg : wcfg;
	card(cr, x, y, w, 128);
	char b[800];
	snprintf(b, sizeof b, _("對外位址：%s　連接埠：%d／%s\n子網路：%s　安全等級：%s\n客戶端：%d 個"), c.host, c.port, c.tcp ? "TCP" : "UDP", c.subnet, c.level == VP_LV_MODERN ? _("現代") : _("相容舊客戶端"), S.ncl - S.nrevoked);
	badge(cr, S.active ? S_OK : S_WARN, x + 30, y + 30, 9);
	txt(cr, x + 54, y + 30, 15, 1, P.text, S.active ? _("OpenVPN 伺服器運作中") : _("伺服器尚未運作"));
	para(cr, x + 54, y + 48, w - 80, 13.5, P.text, 22, b, 1);
	y += 142;
	txt(cr, x, y + 8, 14, 1, P.text, _("建議的下一步")); y += 28;
	char n1[400]; snprintf(n1, sizeof n1, "%s", _("備份 CA 與伺服器設定（OpenVPN 頁 → 伺服器 → 備份 PKI）。CA 私鑰只存在這台電腦上，壞了就得重發所有客戶端。"));
	note_box(cr, x, &y, w, P.info, _("1　備份 CA"), n1);
	if (S.behind_nat) { snprintf(n1, sizeof n1, _("在路由器把 %s %d 轉發到 %s，然後用手機行動網路測試連線。"), c.tcp ? "TCP" : "UDP", c.port, S.lan_ip); note_box(cr, x, &y, w, P.warn, _("2　在路由器設定連接埠轉發"), n1); }
	note_box(cr, x, &y, w, P.info, S.behind_nat ? _("3　定期撤銷不用的客戶端") : _("2　定期撤銷不用的客戶端"), _("人離開或裝置遺失時，到「OpenVPN → 客戶端」撤銷對應的客戶端，連線中的也會立刻中斷。"));
	y += 6;
	if (button(cr, x, y, 220, 40, _("前往 OpenVPN 管理頁"), B_PRIMARY)) { wiz_close(); page = PG_OVPN; }
	return y + 70;
}

static double page_wizard(cairo_t *cr, double cx, double cw)
{
	double x = cx + 32, w = cw - 64;
	switch (wiz_step) {
	case WS_SOFT: return wiz_page_soft(cr, x, w);
	case WS_NET: return wiz_page_net(cr, x, w);
	case WS_SEC: return wiz_page_sec(cr, x, w);
	case WS_PKI: return wiz_page_pki(cr, x, w);
	case WS_FW: return wiz_page_fw(cr, x, w);
	case WS_START: return wiz_page_start(cr, x, w);
	case WS_CLIENT: return wiz_page_client(cr, x, w);
	default: return wiz_page_done(cr, x, w);
	}
}
