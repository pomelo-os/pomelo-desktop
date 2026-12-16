/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-install.h — 下載與安裝：每個必要軟體一列（用途、是否已安裝、來源、授權、大小、按鈕）。
 * 安裝一律走 libpomelo 的套件機制（pm_pkg_argv，install-min 不裝建議套件）加 pkexec；先顯示將執行的指令與來源，使用者確認才執行。
 * Tailscale 不在多數發行版的預設庫：另有「新增官方軟體庫」流程（第三方軟體庫，先說明、顯示指紋與檔案內容、勾選同意）。 */
static const char *install_debs[8];
static int install_n;
static char install_label[160];
static void state_loaded(void);

static const char *explain_fail(const char *out)
{
	if (!out) return _("沒有收到任何輸出。");
	if (strstr(out, "Could not resolve") || strstr(out, "Temporary failure") || strstr(out, "Failed to download") || strstr(out, "Cannot download") || strstr(out, "Could not connect") || strstr(out, "Curl error") || strstr(out, "下載簽章金鑰失敗"))
		return _("無法連到網路或軟體庫。請確認網路連線（可以先打開瀏覽器試試），再按一次「下載並安裝」重試。");
	if (strstr(out, "Unable to locate package") || strstr(out, "No match for argument") || strstr(out, "Unable to find a match"))
		return vp_is_el() ? _("找不到這個套件。Rocky Linux／RHEL 的 openvpn、easy-rsa、qrencode 在 EPEL 軟體庫裡，請先按「啟用 EPEL 與 CRB」。")
		                  : _("找不到這個套件。請先更新套件清單（apt update／dnf makecache），或確認軟體庫設定沒有被停用。");
	if (strstr(out, "Could not get lock") || strstr(out, "dpkg frontend lock") || strstr(out, "Waiting for process"))
		return _("另一個安裝程式正在使用套件系統（例如系統更新）。等它結束後再試一次。");
	if (strstr(out, "dismissed") || strstr(out, "Not authorized") || strstr(out, "Error executing command as another user"))
		return _("沒有取得管理員授權（密碼視窗被取消）。");
	return _("安裝沒有成功。下面是輸出的最後幾行，可以複製給懂的人看。");
}
static void result_from_job(const char *title_ok, const char *title_fail, int rc, const char *out)
{
	int ok = rc == 0 && !(out && strstr(out, "ERR: "));
	if (ok) { toast("%s", title_ok); reload_start(); return; }
	const char *e = out ? vp_admin_err(out) : NULL;
	char body[900];
	snprintf(body, sizeof body, "%s", e ? _(e) : explain_fail(out));
	char *nl = strchr(body, '\n'); if (nl) *nl = 0;
	modal_result(title_fail, e && strstr(e, "金鑰指紋") ? _("為了安全，已經中止，沒有新增這個軟體庫。可能是網路被竄改或軟體庫換了金鑰；請不要手動繼續。") : body, tail_text(out ? out : "", 1800));
	reload_start();
}
static void on_pkg_done(int rc, const char *out)
{
	char ok[200]; snprintf(ok, sizeof ok, _("%s 完成"), install_label);
	result_from_job(ok, _("安裝沒有成功"), rc, out);
}
static void do_install_confirmed(void)
{
	if (pkg_job(install_label, install_debs, install_n, "install-min", on_pkg_done) != 0) toast("%s", _("目前有其他工作在進行，或這個系統無法安裝這個套件"));
}
static void ask_install(const char *label, const char *deb, const char *src, const char *lic)
{
	install_debs[0] = deb; install_n = 1;
	snprintf(install_label, sizeof install_label, "%s", label);
	char *hint = pm_pkg_hint(deb);
	char body[900];
	snprintf(body, sizeof body, _("要下載並安裝「%s」。\n來源：%s\n授權：%s\n只會安裝這個套件與它必要的相依套件，不裝建議套件。需要管理員密碼。\n\n將執行的指令（等同）："), label, src, lic);
	modal_confirm(_("下載並安裝"), body, hint ? hint : _("這個系統的套件管理員無法安裝這個套件"), NULL, _("下載並安裝"), 0, do_install_confirmed);
	free(hint);
}
static void do_remove_confirmed(void)
{
	if (pkg_job(install_label, install_debs, install_n, "remove", on_pkg_done) != 0) toast("%s", _("目前有其他工作在進行"));
}
static void ask_remove(const char *label, const char *deb)
{
	install_debs[0] = deb; install_n = 1;
	snprintf(install_label, sizeof install_label, "%s", label);
	modal_confirm(_("解除安裝"), _("要解除安裝這個軟體嗎？已經設定好的伺服器與憑證不會被刪除（它們在 /etc 與 /var/lib，要刪除請用「OpenVPN」頁的解除安裝）。"), NULL, NULL, _("解除安裝"), 1, do_remove_confirmed);
}

/* ---- EPEL 與 CRB（Rocky／RHEL） */
static void epel_step2(int rc, const char *out);
static void epel_step1(void)
{
	const char *debs[1] = { NULL };
	char *args[] = { "dnf", "install", "-y", "epel-release", NULL };
	char *av[10]; int k = 0;
	(void)debs;
	if (!getenv("POMELO_VPN_NOPKEXEC") && geteuid() != 0) av[k++] = "pkexec";
	for (char **a = args; *a; a++) av[k++] = *a;
	av[k] = NULL;
	job_start(_("正在啟用 EPEL…"), av, NULL, epel_step2);
}
static void epel_step3(int rc, const char *out) { result_from_job(_("EPEL 與 CRB 已啟用"), _("啟用沒有成功"), rc, out); }
static void epel_step2(int rc, const char *out)
{
	if (rc != 0) { result_from_job("", _("啟用 EPEL 沒有成功"), rc, out); return; }
	char *av[6]; int k = 0;
	if (!getenv("POMELO_VPN_NOPKEXEC") && geteuid() != 0) av[k++] = "pkexec";
	av[k++] = "/usr/bin/crb"; av[k++] = "enable"; av[k] = NULL;
	job_start(_("正在啟用 CRB…"), av, NULL, epel_step3);
}
static void ask_epel(void)
{
	modal_confirm(_("啟用 EPEL 與 CRB"), _("Rocky Linux 9 的預設軟體庫沒有 openvpn、easy-rsa、qrencode，它們在 EPEL（Fedora 社群維護的額外套件庫，免費開源）。\n要先安裝 epel-release，再啟用 CRB（開發工具庫，EPEL 的相依需要）。需要管理員密碼。\n\n將執行的指令（等同）："),
	              "sudo dnf install epel-release\nsudo crb enable", NULL, _("啟用"), 0, epel_step1);
}

/* ---- Tailscale 軟體庫 */
static const VpnTsRepo *ts_repo_cur(void) { return vp_ts_repo(vp_os_id(), vp_os_version(), vp_os_codename()); }
static void ts_after_repo(int rc, const char *out);
static void ts_do_repo(void)
{
	const VpnTsRepo *r = ts_repo_cur();
	if (!r) return;
	admin_job(_("正在新增 Tailscale 官方軟體庫…"), "ts-repo-add", "--id", r->id, NULL, NULL, ts_after_repo);
}
static void ts_after_repo(int rc, const char *out)
{
	if (rc != 0 || !out || !strstr(out, "\nOK\n")) { result_from_job("", _("新增軟體庫沒有成功"), rc, out); return; }
	install_debs[0] = "tailscale"; install_n = 1;
	snprintf(install_label, sizeof install_label, "Tailscale");
	pkg_job(_("正在安裝 Tailscale…"), install_debs, 1, "install-min", on_pkg_done);
}
static void ask_ts_repo(void)
{
	const VpnTsRepo *r = ts_repo_cur();
	if (!r) {
		modal_result(_("這個系統沒有官方軟體庫資料"), _("Tailscale 官方沒有提供這個發行版版本的軟體庫，或我們還沒收錄。請到 tailscale.com/download 依照官方說明安裝；裝好後回到這裡就能設定。"), NULL);
		return;
	}
	char key[200], lst[200], body[1024];
	vp_ts_repo_files(r, key, sizeof key, lst, sizeof lst, body, sizeof body);
	char fpr[48]; vp_fpr_norm(r->fpr, fpr, sizeof fpr);
	char fp[80]; snprintf(fp, sizeof fp, "%.4s %.4s %.4s %.4s %.4s  %.4s %.4s %.4s %.4s %.4s", fpr, fpr + 4, fpr + 8, fpr + 12, fpr + 16, fpr + 20, fpr + 24, fpr + 28, fpr + 32, fpr + 36);
	char t[2600];
	snprintf(t, sizeof t, _("這是第三方軟體庫（%s）：由 Tailscale 公司維護，不是你的發行版官方庫。\n下載簽章金鑰時一律使用 HTTPS，並核對指紋必須是：\n%s\n不符就中止，什麼都不會新增。（指紋核對日期 2026-11-18，來源 pkgs.tailscale.com）\n\n將新增的檔案："), "pkgs.tailscale.com", fp);
	char mono[1400];
	snprintf(mono, sizeof mono, "%s\n%s\n\n%s\n%s\n\n%s", key, r->key_url, lst, body, r->apt ? "apt-get update && apt-get install tailscale" : "dnf makecache && dnf install tailscale");
	modal_confirm(_("新增 Tailscale 官方軟體庫並安裝"), t, mono, _("我了解這是第三方軟體庫"), _("新增並安裝"), 0, ts_do_repo);
}
static void ts_remove_repo_done(int rc, const char *out) { result_from_job(_("已移除 Tailscale 軟體庫"), _("移除沒有成功"), rc, out); }
static void ts_remove_repo(void) { admin_job(_("正在移除軟體庫…"), "ts-repo-remove", NULL, NULL, NULL, NULL, ts_remove_repo_done); }
static void ask_ts_remove_repo(void)
{
	modal_confirm(_("移除 Tailscale 軟體庫"), _("會刪除 Tailscale 的軟體庫設定與簽章金鑰；已安裝的 Tailscale 不受影響，但之後不會再從這個軟體庫收到更新。"), NULL, NULL, _("移除軟體庫"), 1, ts_remove_repo);
}

static int soft_installed(int i)
{
	switch (i) { case 0: return S.installed; case 1: return S.easyrsa; case 2: return S.qrencode; default: return S.ts_installed; }
}
static const char *soft_ver(int i) { return i == 0 ? S.ver : i == 3 ? S.ts_ver : ""; }
static const char *soft_src(int i)
{
	if (i == 3) return !strcmp(vp_os_id(), "fedora") ? _("Fedora 軟體庫（版本可能比官方舊）") : _("Tailscale 官方軟體庫（pkgs.tailscale.com，第三方）");
	return vp_is_el() ? _("EPEL 軟體庫（需先啟用）") : vp_is_dnf() ? _("Fedora 軟體庫") : _("發行版官方軟體庫");
}
static double page_install(cairo_t *cr, double cx, double cw)
{
	double x = cx + 32, w = cw - 64, y = 28;
	txt(cr, x, y + 14, 22, 1, P.text, _("下載與安裝"));
	y += 38;
	y += para(cr, x, y, w, 13, P.dim, 19, _("OpenVPN 伺服器需要的軟體都在這裡：按「下載並安裝」就會從你的發行版軟體庫取回，需要管理員密碼。每一項都會先顯示來源與將執行的指令，由你確認。"), 1) + 14;
	if (vp_is_el()) {
		card(cr, x, y, w, 76);
		badge(cr, S_WARN, x + 26, y + 38, 8);
		txt(cr, x + 50, y + 24, 14, 1, P.text, _("Rocky Linux：先啟用 EPEL 與 CRB"));
		para(cr, x + 50, y + 36, w - 230, 12, P.dim, 17, _("openvpn、easy-rsa、qrencode 在 EPEL 軟體庫裡；沒有啟用的話安裝會找不到套件。"), 1);
		if (button(cr, x + w - 170, y + 21, 150, 34, _("啟用 EPEL 與 CRB"), B_PRIMARY) && !J.running) ask_epel();
		y += 90;
	}
	if (!have_data) { txt(cr, x, y + 20, 13, 0, P.dim, _("正在檢查已安裝的軟體…")); return y + 60; }
	for (int i = 0; i < vp_nsoft; i++) {
		const VpnSoft *sf = &vp_soft[i];
		card(cr, x, y, w, 96);
		int inst = soft_installed(i);
		badge(cr, inst ? S_OK : sf->optional ? S_OFF : S_WARN, x + 26, y + 30, 8);
		txt(cr, x + 50, y + 26, 15, 1, P.text, i == 1 ? "easy-rsa" : sf->deb);
		double nw = 0; pill(cr, x + 50 + 112, y + 26, inst ? _("已安裝") : _("未安裝"), inst ? P.good : P.gray, &nw);
		if (inst && soft_ver(i)[0]) txt(cr, x + 50 + 112 + nw + 8, y + 26, 12, 0, P.dim, soft_ver(i));
		if (sf->optional) { double nw2; pill(cr, x + 50 + 112 + nw + (inst && soft_ver(i)[0] ? 80 : 8), y + 26, _("選用"), P.info, &nw2); }
		para(cr, x + 50, y + 40, w - 240, 12.5, P.text, 18, _(sf->what), 1);
		char meta[400]; snprintf(meta, sizeof meta, _("來源：%s　授權：%s　大小：%s"), soft_src(i), sf->lic, sf->size);
		txte(cr, x + 50, y + 80, w - 240, 11.5, 0, P.dim, meta);
		double bx = x + w - 170;
		if (!inst) {
			if (i == 3 && strcmp(vp_os_id(), "fedora")) { if (button(cr, bx, y + 30, 150, 36, _("下載並安裝"), B_PRIMARY) && !J.running) ask_ts_repo(); }
			else if (button(cr, bx, y + 30, 150, 36, _("下載並安裝"), B_PRIMARY) && !J.running) ask_install(i == 1 ? "easy-rsa" : sf->deb, sf->deb, soft_src(i), sf->lic);
		} else if (button(cr, bx, y + 30, 150, 36, _("解除安裝"), B_NORMAL) && !J.running) ask_remove(sf->deb, sf->deb);
		y += 108;
	}
	if (strcmp(vp_os_id(), "fedora") && S.ts_installed == 0) {}
	/* Tailscale 軟體庫與如實說明 */
	const char *tsnote = _("Tailscale 的用戶端（tailscale、tailscaled）是開源軟體（BSD-3-Clause），但它要靠 Tailscale 公司的協調伺服器才能運作：需要登入帳號（有免費方案），這是第三方雲端服務。不想用雲端的話，可以在 Tailscale 設定裡改用自架的開源登入伺服器 Headscale（這裡只提供輸入欄位，不會幫你安裝 Headscale）。");
	double tnh = para(cr, 0, 0, w - 70, 12.5, P.dim, 18, tsnote, 0);
	card(cr, x, y, w, tnh + 90);
	badge(cr, S_NEW, x + 26, y + 30, 8);
	txt(cr, x + 50, y + 26, 14, 1, P.text, _("關於 Tailscale 與它的服務"));
	para(cr, x + 50, y + 40, w - 70, 12.5, P.dim, 18, tsnote, 1);
	double bx = x + 50, by = y + 48 + tnh;
	if (button(cr, bx, by, btn_w(cr, _("開啟 Tailscale 官網")), 28, _("開啟 Tailscale 官網"), B_NORMAL)) open_url("https://tailscale.com/");
	if (S.ts_installed && strcmp(vp_os_id(), "fedora")) { bx += btn_w(cr, _("開啟 Tailscale 官網")) + 10; if (button(cr, bx, by, btn_w(cr, _("移除 Tailscale 軟體庫")), 28, _("移除 Tailscale 軟體庫"), B_NORMAL) && !J.running) ask_ts_remove_repo(); }
	y += tnh + 104;
	const char *offn = _("目前還沒有圖形化的離線包匯入。可以先在有網路的電腦下載套件檔，放到資料夾後在終端機用 sudo apt install ./*.deb 或 sudo dnf install ./*.rpm 安裝；裝好後回到這裡就會顯示「已安裝」。");
	double ofh = para(cr, 0, 0, w - 70, 12.5, P.dim, 18, offn, 0);
	card(cr, x, y, w, ofh + 56);
	badge(cr, S_OFF, x + 26, y + 30, 8);
	txt(cr, x + 50, y + 26, 14, 1, P.text, _("沒有網路時（離線安裝）"));
	para(cr, x + 50, y + 40, w - 70, 12.5, P.dim, 18, offn, 1);
	y += ofh + 68;
	return y + 24;
}
