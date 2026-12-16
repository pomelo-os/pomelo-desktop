/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-ts.h — Tailscale：登入精靈（登入 → 選項 → 完成）與管理頁（裝置、診斷、網路檢查、日誌、選項）。
 * 只用本機的 tailscale 命令列；不使用 Tailscale 的雲端 API，不存任何 API 金鑰。auth key 只經標準輸入傳給 tailscale（--auth-key=file:/dev/stdin）。 */
enum { TS_SUB_DEV, TS_SUB_DIAG, TS_SUB_NET, TS_SUB_LOG, TS_SUB_OPT, TS_SUB_N };
static const char *const ts_sub_names[TS_SUB_N] = { N_("裝置"), N_("診斷"), N_("網路檢查"), N_("日誌"), N_("選項") };
static int ts_sub, ts_step = -1;       /* ts_step：-1 沒在精靈、0 登入、1 選項、2 完成 */
static char ts_authkey[220], ts_login[260], ts_host[70], ts_exit[70], ts_note[300];
static int ts_adv, ts_use_key, ts_o_routes, ts_o_dns = 1, ts_o_ssh, ts_o_exit, ts_o_adv, ts_o_boot = 1;
static int ts_lansel[4]; static char ts_lan[4][24]; static int ts_nlan, ts_lan_init;
static char ts_url[300]; static time_t ts_wait_since;
static char *ts_logbuf; static int ts_log_loaded;
static char ts_netcheck[2000]; static VpnNetcheck ts_nc; static int ts_nc_done;
static int ts_cur_peer = -1, ts_auto_done;

static void ts_lan_detect(void)
{
	if (ts_lan_init) return;
	ts_lan_init = 1;
	wiz_detect_net();
	ts_nlan = W.nlan;
	for (int i = 0; i < ts_nlan; i++) { snprintf(ts_lan[i], sizeof ts_lan[0], "%s", W.lannet[i]); ts_lansel[i] = 0; }
}
static const char *find_url(const char *buf)
{
	static char u[300];
	const char *p = buf ? strstr(buf, "https://") : NULL;
	if (!p) return NULL;
	size_t l = strcspn(p, " \t\r\n");
	if (l >= sizeof u) return NULL;
	memcpy(u, p, l); u[l] = 0;
	return vp_valid_https_url(u) ? u : NULL;
}
static void ts_login_done(int rc, const char *out)
{
	ts_url[0] = 0; ts_wait_since = 0;
	reload_start();
	if (rc == 0) { ts_step = 1; ts_note[0] = 0; toast("%s", _("登入完成")); return; }
	if (out && (strstr(out, "ccess denied") || strstr(out, "requires root") || strstr(out, "not permitted") || strstr(out, "profiles access denied")))
		snprintf(ts_note, sizeof ts_note, "%s", _("需要管理員權限。按「允許我操作 Tailscale（只需要一次）」後再試一次。"));
	else if (out && (strstr(out, "failed to connect") || strstr(out, "is tailscaled running") || strstr(out, "connect: no such file")))
		snprintf(ts_note, sizeof ts_note, "%s", _("連不到 tailscaled 服務。按「啟動 Tailscale 服務」。"));
	else snprintf(ts_note, sizeof ts_note, "%s%.200s", _("登入沒有完成："), out ? tail_text(out, 200) : "");
}
static void ts_do_login(void)
{
	VpnTsOpt o; memset(&o, 0, sizeof o);
	o.reset = 1; o.accept_dns = 1;
	if (ts_adv && ts_login[0]) snprintf(o.login_server, sizeof o.login_server, "%s", ts_login);
	static char store[24][300]; char *av[24];
	if (vp_ts_up_argv(&o, ts_use_key, av, 24, store, 24) < 0) { snprintf(ts_note, sizeof ts_note, "%s", _("設定不合法")); return; }
	ts_note[0] = 0; ts_url[0] = 0; ts_wait_since = time(NULL);
	char key[240]; snprintf(key, sizeof key, "%s\n", ts_authkey);
	job_start(_("等待登入完成…"), av, ts_use_key ? key : NULL, ts_login_done);
	memset(key, 0, sizeof key);
	if (ts_use_key) memset(ts_authkey, 0, sizeof ts_authkey);
}
static void ts_opt_done(int rc, const char *out)
{
	reload_start();
	if (rc == 0) { ts_step = 2; ts_note[0] = 0; return; }
	snprintf(ts_note, sizeof ts_note, "%s%.220s", _("套用失敗："), out ? tail_text(out, 220) : "");
}
static void ts_apply_run(void)
{
	VpnTsOpt o; memset(&o, 0, sizeof o);
	o.reset = 1; o.accept_routes = ts_o_routes; o.accept_dns = ts_o_dns; o.ssh = ts_o_ssh; o.exit_node = ts_o_exit;
	if (ts_host[0]) snprintf(o.hostname, sizeof o.hostname, "%s", ts_host);
	if (ts_login[0] && ts_adv) snprintf(o.login_server, sizeof o.login_server, "%s", ts_login);
	for (int i = 0; i < ts_nlan; i++) if (ts_lansel[i] && o.nroutes < 4) snprintf(o.routes[o.nroutes++], sizeof o.routes[0], "%s", ts_lan[i]);
	static char store[24][300]; char *av[24];
	if (vp_ts_up_argv(&o, 0, av, 24, store, 24) < 0) { snprintf(ts_note, sizeof ts_note, "%s", _("設定不合法（主機名稱只能用小寫字母、數字與 -）")); return; }
	job_start(_("正在套用 Tailscale 設定…"), av, NULL, ts_opt_done);
}
static void ts_sysctl_done(int rc, const char *out) { reload_start(); if (rc == 0) ts_apply_run(); else result_from_job("", _("開啟 IP 轉送沒有成功"), rc, out); }
static int ts_adv_any(void) { for (int i = 0; i < ts_nlan; i++) if (ts_lansel[i]) return 1; return 0; }
static void ts_apply(void)
{
	if ((ts_o_exit || ts_adv_any()) && !S.ip_forward) { admin_job(_("正在開啟 IP 轉送…"), "ts-sysctl", "on", NULL, NULL, NULL, ts_sysctl_done); return; }
	ts_apply_run();
}
#include "gui-ts2.h"
