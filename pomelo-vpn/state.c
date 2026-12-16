/* SPDX-License-Identifier: GPL-3.0-or-later */
/* state.c — 讀取目前狀態（非特權、唯讀）、橫幅結論、診斷清單、憑證健檢。
 * 祕密（CA 私鑰、客戶端私鑰）在 root 擁有的目錄裡，這裡讀不到也不需要：
 * 輔助程式每次改動後會把「沒有祕密的」摘要寫到 /var/lib/pomelo-vpn（info.conf、clients.tsv、certs.txt、fw.txt）。 */
#include "vpn.h"
#include <ctype.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <unistd.h>

long vp_warn_days(void)
{
	const char *e = getenv("POMELO_VPN_WARN_DAYS");
	long d = e ? atol(e) : 30;
	return d > 0 && d < 3650 ? d : 30;
}

/* ---- 系統資訊 */
static char os_id[40], os_ver[24], os_code[40];
static void os_load(void)
{
	static int done;
	if (done) return;
	done = 1;
	char p[300]; vp_path(p, sizeof p, "/etc/os-release");
	char *t = vp_read_file(p, 8192, NULL);
	if (!t) return;
	for (char *save = NULL, *l = strtok_r(t, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		char *eq = strchr(l, '=');
		if (!eq) continue;
		*eq++ = 0;
		if (*eq == '"') { eq++; char *q = strchr(eq, '"'); if (q) *q = 0; }
		if (!strcmp(l, "ID")) vp_cpy(os_id, sizeof os_id, eq);
		else if (!strcmp(l, "VERSION_ID")) vp_cpy(os_ver, sizeof os_ver, eq);
		else if (!strcmp(l, "VERSION_CODENAME")) vp_cpy(os_code, sizeof os_code, eq);
	}
	free(t);
}
const char *vp_os_id(void) { os_load(); return os_id; }
const char *vp_os_version(void) { os_load(); return os_ver; }
const char *vp_os_codename(void) { os_load(); return os_code; }
int vp_is_dnf(void) { os_load(); return !strcmp(os_id, "fedora") || !strcmp(os_id, "rocky") || !strcmp(os_id, "rhel") || !strcmp(os_id, "almalinux") || !strcmp(os_id, "centos"); }
int vp_is_el(void) { os_load(); return !strcmp(os_id, "rocky") || !strcmp(os_id, "rhel") || !strcmp(os_id, "almalinux") || !strcmp(os_id, "centos"); }

const VpnSoft vp_soft[] = {
	{ "openvpn", N_("OpenVPN 伺服器與客戶端程式（建立 VPN 伺服器必要）"), "GPL-2.0 + OpenSSL 例外", "約 1 MB", 0 },
	{ "easy-rsa", N_("憑證工具：建立 CA、伺服器與客戶端憑證（必要）"), "GPL-2.0", "約 0.1 MB", 0 },
	{ "qrencode", N_("產生手機掃描用的 QR 碼（選用）"), "LGPL-2.1", "約 0.1 MB", 1 },
	{ "tailscale", N_("Tailscale 用戶端（tailscale 與 tailscaled）"), "BSD-3-Clause", "約 30 MB", 1 },
};
const int vp_nsoft = (int)LEN_(vp_soft);

static char *run1(const char *a0, const char *a1, const char *a2, const char *a3, size_t max, int to, int *rc)
{
	char *argv[] = { (char *)a0, (char *)a1, (char *)a2, (char *)a3, NULL };
	char *o = NULL;
	int r = vp_run(argv, NULL, NULL, &o, max, to);
	if (rc) *rc = r;
	return o;
}
static void trim(char *s) { size_t l = strlen(s); while (l && isspace((unsigned char)s[l - 1])) s[--l] = 0; }

/* ---- 網路 */
int vp_list_ifs(VpnIf *out, int max)
{
	struct ifaddrs *ifa, *p;
	int k = 0;
	const char *fake = getenv("POMELO_VPN_FAKE_IFS");   /* 測試用：「名稱:位址/長度」以逗號分隔 */
	if (fake) {
		char t[400]; vp_cpy(t, sizeof t, fake);
		for (char *sv = NULL, *e = strtok_r(t, ",", &sv); e && k < max; e = strtok_r(NULL, ",", &sv)) {
			char *c = strchr(e, ':'), *sl = c ? strchr(c, '/') : NULL; uint32_t ip;
			if (!c || !sl) continue;
			*c++ = 0; *sl++ = 0;
			if (!vp_valid_ipv4(c, &ip)) continue;
			vp_cpy(out[k].ifname, sizeof out[k].ifname, e); out[k].ip = ip; out[k].prefix = atoi(sl); k++;
		}
		return k;
	}
	if (getifaddrs(&ifa)) return 0;
	for (p = ifa; p && k < max; p = p->ifa_next) {
		if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET || !p->ifa_netmask) continue;
		uint32_t ip = ntohl(((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr), m = ntohl(((struct sockaddr_in *)p->ifa_netmask)->sin_addr.s_addr);
		int pf = 0; while (pf < 32 && (m & (0x80000000u >> pf))) pf++;
		vp_cpy(out[k].ifname, sizeof out[k].ifname, p->ifa_name);
		out[k].ip = ip; out[k].prefix = pf; k++;
	}
	freeifaddrs(ifa);
	return k;
}
int vp_default_route(char *ifname, size_t n, uint32_t *gw)
{
	char p[300]; vp_path(p, sizeof p, "/proc/net/route");
	char *t = vp_read_file(p, 65536, NULL);
	if (!t) return -1;
	int r = -1;
	for (char *save = NULL, *l = strtok_r(t, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		char ifn[40]; unsigned dst, g, fl;
		if (sscanf(l, "%39s %x %x %x", ifn, &dst, &g, &fl) == 4 && dst == 0 && (fl & 2)) {
			vp_cpy(ifname, n, ifn);
			if (gw) { *gw = ntohl(g); }
			r = 0; break;
		}
	}
	free(t);
	return r;
}
static int route_nets(uint32_t *nets, int *pfs, int max)
{
	char p[300]; vp_path(p, sizeof p, "/proc/net/route");
	char *t = vp_read_file(p, 65536, NULL);
	int k = 0;
	if (!t) return 0;
	for (char *save = NULL, *l = strtok_r(t, "\n", &save); l && k < max; l = strtok_r(NULL, "\n", &save)) {
		char ifn[40]; unsigned dst, g, fl, a, b, c, mask;
		if (sscanf(l, "%39s %x %x %x %x %x %x %x", ifn, &dst, &g, &fl, &a, &b, &c, &mask) == 8 && dst != 0) {
			uint32_t m = ntohl(mask); int pf = 0; while (pf < 32 && (m & (0x80000000u >> pf))) pf++;
			nets[k] = ntohl(dst); pfs[k] = pf; k++;
		}
	}
	free(t);
	return k;
}
int vp_suggest_subnet(const VpnIf *ifs, int n, char *out, size_t on)
{
	static const char *const cand[] = { "10.8.0.0/24", "10.9.0.0/24", "10.99.0.0/24", "172.31.77.0/24", "10.200.0.0/24", "192.168.222.0/24" };
	uint32_t rn[64]; int rp[64];
	int nr = route_nets(rn, rp, 64);
	for (size_t i = 0; i < LEN_(cand); i++) {
		uint32_t net; int pf; int bad = 0;
		vp_parse_cidr(cand[i], &net, &pf);
		for (int j = 0; j < n; j++) { uint32_t m = ifs[j].prefix ? 0xFFFFFFFFu << (32 - ifs[j].prefix) : 0; if (vp_cidr_overlap(net, pf, ifs[j].ip & m, ifs[j].prefix)) bad = 1; }
		for (int j = 0; j < nr; j++) if (vp_cidr_overlap(net, pf, rn[j], rp[j])) bad = 1;
		if (!bad) { vp_cpy(out, on, cand[i]); return 0; }
	}
	return -1;
}
/* 是否有程式在監聽（ss）。port_in_use：任何程式占用；回傳 1/0，ss 不存在回傳 0 */
static int ss_listen(int port, int tcp, int *any)
{
	char *o = run1("ss", "-H", tcp ? "-ltn" : "-lun", NULL, 1 << 20, 5, NULL);
	int r = 0;
	if (!o) return 0;
	for (char *save = NULL, *l = strtok_r(o, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		/* 欄位：Netid State Recv-Q Send-Q Local Peer（有沒有 Netid 視參數而定）：找含 :port 的 token */
		char *tok, *s2 = NULL, *cp = strdup(l);
		int col = 0;
		for (tok = strtok_r(cp, " \t", &s2); tok; tok = strtok_r(NULL, " \t", &s2), col++) {
			char *c = strrchr(tok, ':');
			if (c && col >= 3 && atoi(c + 1) == port) { r = 1; break; }
			if (col >= 5) break;
		}
		free(cp);
	}
	free(o);
	if (any) *any = r;
	return r;
}
int vp_port_in_use(int port, int tcp) { return ss_listen(port, tcp, NULL); }

/* ---- 載入 */
static void load_certs(VpnState *s)
{
	char p[300]; vp_path(p, sizeof p, VP_PUB_DIR "/certs.txt");
	char *t = vp_read_file(p, 4096, NULL);
	if (t) {
		for (char *save = NULL, *l = strtok_r(t, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
			if (!strncmp(l, "ca_end=", 7)) s->ca_end = (time_t)atoll(l + 7);
			else if (!strncmp(l, "srv_end=", 8)) s->srv_end = (time_t)atoll(l + 8);
			else if (!strncmp(l, "crl_end=", 8)) s->crl_end = (time_t)atoll(l + 8);
			else if (!strncmp(l, "pki_mode=", 9)) { unsigned m = 0; int u = 0; if (sscanf(l + 9, "%o:%d", &m, &u) == 2 && (m != 0700 || u != 0)) s->perms_bad = 1; }
			else if (!strncmp(l, "cakey_mode=", 11)) { unsigned m = 0; int u = 0; if (sscanf(l + 11, "%o:%d", &m, &u) == 2 && ((m & 077) != 0 || u != 0)) s->perms_bad = 1; }
		}
		free(t);
	}
	vp_path(p, sizeof p, VP_PUB_DIR "/clients.tsv");
	t = vp_read_file(p, 1 << 20, NULL);
	if (!t) return;
	for (char *save = NULL, *l = strtok_r(t, "\n", &save); l && s->ncl < 256; l = strtok_r(NULL, "\n", &save)) {
		char *f[5] = { 0 }; int nf = 0; char *q = l;
		f[nf++] = q;
		for (; *q && nf < 5; q++) if (*q == '\t') { *q = 0; f[nf++] = q + 1; }
		if (nf < 4 || !vp_valid_name(f[0])) continue;
		VpnClient *c = &s->cl[s->ncl++];
		memset(c, 0, sizeof *c);
		vp_cpy(c->name, sizeof c->name, f[0]);
		c->st = f[1][0] ? f[1][0] : 'V';
		c->notafter = (time_t)atoll(f[2]); c->revoked = (time_t)atoll(f[3]);
		if (nf > 4) vp_cpy(c->serial, sizeof c->serial, f[4]);
		if (c->st == 'R') s->nrevoked++;
		else if (!s->min_client_end || (c->notafter && c->notafter < s->min_client_end)) s->min_client_end = c->notafter;
	}
	free(t);
}

void vp_state_load(VpnState *s, int want_ts)
{
	memset(s, 0, sizeof *s);
	const char *fnow = getenv("POMELO_VPN_NOW");
	s->now = fnow && atoll(fnow) > 0 ? (time_t)atoll(fnow) : time(NULL);
	char b[400], *o;
	vp_path(b, sizeof b, "/usr/sbin/openvpn");
	s->installed = vp_have("openvpn") || !access(b, X_OK);
	static const char *const ez[] = { "/usr/share/easy-rsa/easyrsa", "/usr/share/easy-rsa/3/easyrsa", "/usr/bin/easyrsa", "/usr/local/bin/easyrsa" };
	for (size_t i = 0; i < LEN_(ez); i++) { vp_path(b, sizeof b, ez[i]); if (!access(b, X_OK)) { vp_cpy(s->easyrsa_path, sizeof s->easyrsa_path, ez[i]); s->easyrsa = 1; break; } }
	s->qrencode = vp_have("qrencode");
	if (s->installed) {
		o = run1("openvpn", "--version", NULL, NULL, 4096, 5, NULL);
		if (o) { char v[40] = ""; sscanf(o, "OpenVPN %39s", v); vp_cpy(s->ver, sizeof s->ver, v); free(o); }
		if (!s->ver[0] && !access(b, X_OK)) { o = run1(b, "--version", NULL, NULL, 4096, 5, NULL); if (o) { char v[40] = ""; sscanf(o, "OpenVPN %39s", v); vp_cpy(s->ver, sizeof s->ver, v); free(o); } }
	}
	/* 設定 */
	vp_path(b, sizeof b, VP_PUB_DIR "/info.conf");
	char *info = vp_read_file(b, 4096, NULL);
	if (info) { s->configured = vp_info_parse(info, &s->cfg) == 0; s->capass = strstr(info, "capass=1") != NULL; free(info); }
	if (s->configured) {
		load_certs(s);
		int rc;
		o = run1("systemctl", "is-active", "openvpn-server@" VP_NAME ".service", NULL, 256, 5, &rc);
		if (o) { trim(o); s->active = !strcmp(o, "active"); s->failed = !strcmp(o, "failed"); free(o); }
		o = run1("systemctl", "is-enabled", "openvpn-server@" VP_NAME ".service", NULL, 256, 5, &rc);
		if (o) { trim(o); s->enabled = !strcmp(o, "enabled"); free(o); }
		vp_path(b, sizeof b, VP_STATUS_FILE);
		char *st = vp_read_file(b, 1 << 20, NULL);
		if (!st && !getenv("POMELO_VPN_ROOT")) {
			/* 狀態檔只有 root 讀得到：用唯讀的小程式（polkit 對本機登入的使用者免密碼，只能印出這個檔案） */
			const char *sh = getenv("POMELO_VPN_STATUS_HELPER");
			char hp[300]; snprintf(hp, sizeof hp, "%s", sh && *sh == '/' ? sh : LIBEXEC_DEFAULT "/pomelo-vpn-status");
			if (!access(hp, X_OK)) { char *av[] = { geteuid() ? "pkexec" : hp, hp, NULL }; if (!geteuid()) av[1] = NULL; char *ov = NULL; if (vp_run(av, NULL, NULL, &ov, 1 << 20, 10) == 0 && ov && strstr(ov, "TITLE")) st = ov; else free(ov); }
		}
		if (st) { s->status_readable = 1; s->nconn = vp_parse_status_v3(st, s->conn, 64); free(st); }
		s->listening = s->active ? ss_listen(s->cfg.port, s->cfg.tcp, NULL) : 0;
		vp_path(b, sizeof b, "/sys/class/net/tun0");
		s->tun_up = !access(b, F_OK);
		if (!s->tun_up) { o = run1("ip", "-o", "link", "show", 1 << 16, 5, NULL); if (o) { s->tun_up = strstr(o, " tun0") != NULL || strstr(o, ": tun") != NULL; free(o); } }
	}
	vp_path(b, sizeof b, "/proc/sys/net/ipv4/ip_forward");
	char *f = vp_read_file(b, 16, NULL);
	if (f) { s->ip_forward = atoi(f) == 1; free(f); }
	/* 這台電腦在路由器後面？預設路由的介面位址是私有位址，而且對外位址不是這台電腦自己的位址 */
	{
		char ifn[40] = ""; uint32_t gw;
		VpnIf ifs[32]; int n = vp_list_ifs(ifs, 32);
		if (vp_default_route(ifn, sizeof ifn, &gw) == 0) {
			vp_cpy(s->lan_if, sizeof s->lan_if, ifn);
			for (int i = 0; i < n; i++) if (!strcmp(ifs[i].ifname, ifn)) { vp_ip_fmt(ifs[i].ip, s->lan_ip, sizeof s->lan_ip); if (vp_is_private_ipv4(ifs[i].ip)) s->behind_nat = 1; }
		}
		{ const char *fl = getenv("POMELO_VPN_FAKE_LANIP"); if (fl && vp_valid_ipv4(fl, NULL)) { vp_cpy(s->lan_ip, sizeof s->lan_ip, fl); vp_cpy(s->lan_if, sizeof s->lan_if, "eth0"); s->behind_nat = 1; } }
		if (s->configured) { uint32_t hip; if (vp_valid_ipv4(s->cfg.host, &hip)) for (int i = 0; i < n; i++) if (ifs[i].ip == hip) s->behind_nat = 0; }
	}
	/* 防火牆 */
	vp_cpy(s->fwtype, sizeof s->fwtype, "none");
	int rc;
	o = run1("systemctl", "is-active", "firewalld.service", NULL, 128, 5, &rc);
	if (o && !strncmp(o, "active", 6)) vp_cpy(s->fwtype, sizeof s->fwtype, "firewalld");
	free(o);
	if (!strcmp(s->fwtype, "none")) {
		vp_path(b, sizeof b, "/etc/ufw/ufw.conf");
		char *u = vp_read_file(b, 4096, NULL);
		if (u) { if (strstr(u, "ENABLED=yes")) vp_cpy(s->fwtype, sizeof s->fwtype, "ufw"); free(u); }
	}
	if (!strcmp(s->fwtype, "none")) { vp_path(b, sizeof b, VP_PUB_DIR "/fw.txt"); char *u = vp_read_file(b, 512, NULL); if (u) { if (strstr(u, "mode=iptables")) vp_cpy(s->fwtype, sizeof s->fwtype, "iptables"); free(u); } }
	if (s->configured) {
		vp_path(b, sizeof b, VP_PUB_DIR "/fw.txt");
		char *u = vp_read_file(b, 512, NULL);
		int applied = u && strstr(u, "applied=1");
		free(u);
		s->fw_state = (!strcmp(s->fwtype, "none") || applied) ? 1 : 2;
	}
	/* 系統時間 */
	s->clock_ok = 1;
	o = run1("timedatectl", "show", "-p", "NTPSynchronized", 512, 5, &rc);
	if (o && rc == 0 && strstr(o, "=no")) s->clock_ok = 0;
	free(o);
	/* Tailscale */
	s->ts_installed = vp_have("tailscale");
	if (s->ts_installed) {
		o = run1("tailscale", "version", NULL, NULL, 1024, 5, NULL);
		if (o) { sscanf(o, "%39s", s->ts_ver); free(o); }
		o = run1("systemctl", "is-active", "tailscaled.service", NULL, 128, 5, NULL);
		if (o) { s->ts_daemon = !strncmp(o, "active", 6); free(o); }
		if (want_ts) {
			size_t len = 0;
			char *argv[] = { "tailscale", "status", "--json", NULL };
			char *js = NULL;
			int r = vp_run(argv, NULL, NULL, &js, 2u << 20, 8);
			if (js) { len = strlen(js); if (r == 0 || (len > 2 && js[0] == '{')) vp_ts_parse_status(js, len, &s->ts); free(js); }
		}
	}
	vp_state_judge(s);
}

/* ---- 結論 */
static void add(VpnState *s, int lv, const char *t, const char *w, const char *a)
{
	if (s->nitems >= 24) return;
	VpnItem *i = &s->items[s->nitems++];
	i->level = lv;
	vp_cpy(i->title, sizeof i->title, t); vp_cpy(i->why, sizeof i->why, w); vp_cpy(i->advice, sizeof i->advice, a);
}
static long days_left(const VpnState *s, time_t end) { return end ? (long)((end - s->now) / 86400) - (end < s->now ? 1 : 0) : 99999; }

void vp_state_judge(VpnState *s)
{
	s->nitems = 0;
	long wd = vp_warn_days();
	int lv = VP_OFF;
	char tmp[300], tmp2[300];
	if (s->configured) {
		if (s->failed) {
			lv = VP_BAD;
			snprintf(s->head, sizeof s->head, "%s", _("OpenVPN 服務啟動失敗"));
			snprintf(s->sub, sizeof s->sub, "%s", _("伺服器沒有跑起來，客戶端現在連不上。看一下日誌找原因。"));
			add(s, VP_BAD, _("服務啟動失敗"), _("openvpn 沒有成功啟動，常見原因是連接埠被占用、設定語法錯誤或 tun 裝置不可用。"), _("到「OpenVPN」頁看日誌；或按「診斷」。"));
		} else if (!s->active) {
			lv = VP_WARN;
			snprintf(s->head, sizeof s->head, "%s", _("OpenVPN 伺服器已停止"));
			snprintf(s->sub, sizeof s->sub, "%s", _("伺服器已經設定好，但目前沒有在跑，客戶端連不上。"));
			add(s, VP_WARN, _("服務已停止"), _("伺服器沒有在運作，所以沒有人能連進來。"), _("按「啟動」讓它運作。"));
		} else {
			lv = VP_OK;
			snprintf(s->head, sizeof s->head, _("OpenVPN 伺服器運作中，%d 台已連線"), s->nconn);
			snprintf(s->sub, sizeof s->sub, "%s", _("一切正常，客戶端可以連進來。"));
		}
		long ca = days_left(s, s->ca_end), sv = days_left(s, s->srv_end), cr = days_left(s, s->crl_end);
		if (s->ca_end && ca < 0) { add(s, VP_BAD, _("CA 憑證已過期"), _("CA 過期後所有客戶端都連不上。"), _("需要重建 CA 並重新發給所有客戶端。")); }
		else if (s->ca_end && ca <= wd) { snprintf(tmp, sizeof tmp, _("CA 憑證將在 %ld 天內到期"), ca); add(s, VP_WARN, tmp, _("CA 過期後所有客戶端都連不上。"), _("到期前重建 CA 並重新發給所有客戶端。")); }
		if (s->srv_end && sv < 0) { add(s, VP_BAD, _("伺服器憑證已過期"), _("客戶端會因為伺服器憑證過期而拒絕連線。"), _("到「OpenVPN」頁的憑證健檢，續期伺服器憑證。")); }
		else if (s->srv_end && sv <= wd) { snprintf(tmp, sizeof tmp, _("伺服器憑證將在 %ld 天內到期"), sv); add(s, VP_WARN, tmp, _("憑證過期後客戶端會拒絕連線。"), _("到期前到憑證健檢續期伺服器憑證。")); }
		if (s->crl_end && cr < 0) add(s, VP_BAD, _("撤銷清單（CRL）已過期"), _("撤銷清單過期後，伺服器會拒絕所有客戶端。"), _("到憑證健檢更新撤銷清單。"));
		else if (s->crl_end && cr <= wd) { snprintf(tmp, sizeof tmp, _("撤銷清單將在 %ld 天內到期"), cr); add(s, VP_WARN, tmp, _("撤銷清單過期後，伺服器會拒絕所有客戶端。"), _("到憑證健檢更新撤銷清單。")); }
		if (s->min_client_end && days_left(s, s->min_client_end) <= wd) { snprintf(tmp, sizeof tmp, _("有客戶端憑證將在 %ld 天內到期"), days_left(s, s->min_client_end)); add(s, VP_WARN, tmp, _("憑證過期的客戶端會連不上。"), _("到客戶端清單，替它續期並重新匯出設定檔。")); }
		if (s->active && s->fw_state == 2) {
			snprintf(tmp, sizeof tmp, _("防火牆沒有開放 %d/%s"), s->cfg.port, s->cfg.tcp ? "TCP" : "UDP");
			add(s, VP_WARN, tmp, _("這台電腦的防火牆還沒放行 VPN 連接埠，外面的客戶端連不進來。"), _("到精靈的「防火牆與轉送」一頁，一鍵放行。"));
		}
		if (s->active && s->behind_nat) {
			snprintf(tmp, sizeof tmp, "%s", _("這台電腦在路由器後面，需要在路由器設定連接埠轉發"));
			snprintf(tmp2, sizeof tmp2, _("在路由器把 %s %d 轉發到這台電腦（%s）。"), s->cfg.tcp ? "TCP" : "UDP", s->cfg.port, s->lan_ip);
			add(s, VP_WARN, tmp, _("這台電腦用的是私有位址，網際網路上的客戶端要靠路由器轉發才找得到它。"), tmp2);
		}
		if (s->cfg.access != VP_ACC_HOST && !s->ip_forward) add(s, VP_WARN, _("IP 轉送沒有開啟"), _("客戶端要存取區網或走 VPN 上網，這台電腦必須開啟 IP 轉送。"), _("到精靈的「防火牆與轉送」一頁，一鍵開啟。"));
		if (!s->clock_ok) add(s, VP_WARN, _("系統時間沒有校準"), _("憑證驗證依賴時間，時間不對會讓客戶端連不上。"), _("開啟網路校時（timedatectl set-ntp true）。"));
		if (s->perms_bad) add(s, VP_BAD, _("CA 私鑰或 PKI 目錄的權限不安全"), _("CA 私鑰外洩等於整個 VPN 失守；它必須是 root 擁有、權限 0600，PKI 目錄 0700。"), _("在終端機執行：sudo chmod 700 /etc/openvpn/pomelo-pki && sudo chmod 600 /etc/openvpn/pomelo-pki/pki/private/*.key"));
		if (s->cfg.level == VP_LV_COMPAT) add(s, VP_WARN, _("使用「相容舊客戶端」安全等級"), _("允許 AES-256-CBC 這類較舊的加密，安全性較低。"), _("所有客戶端都更新後，改回「現代」。"));
		for (int i = 0; i < s->nitems; i++) {
			if (s->items[i].level == VP_BAD && lv != VP_BAD) { lv = VP_BAD; snprintf(s->head, sizeof s->head, "%s", s->items[i].title); snprintf(s->sub, sizeof s->sub, "%s", s->items[i].why); }
			else if (s->items[i].level == VP_WARN && lv == VP_OK) { lv = VP_WARN; snprintf(s->head, sizeof s->head, _("有注意事項：%s"), s->items[i].title); snprintf(s->sub, sizeof s->sub, _("伺服器運作中，%d 台已連線；但下面的事項建議處理，否則客戶端可能連不上。"), s->nconn); }
		}
	} else if (s->ts.valid && !strcmp(s->ts.backend, "Running")) {
		lv = VP_OK;
		snprintf(s->head, sizeof s->head, "%s", _("Tailscale 運作中"));
		snprintf(s->sub, sizeof s->sub, _("這台電腦已加入你的 Tailscale 網路，有 %d 台對等裝置。"), s->ts.npeers);
	} else {
		lv = VP_OFF;
		snprintf(s->head, sizeof s->head, "%s", _("尚未設定 VPN"));
		snprintf(s->sub, sizeof s->sub, "%s", _("想讓外面的人連回你的網路，或讓自己的裝置互連？從下面開始設定。"));
	}
	if (s->ts_installed && s->ts.valid && s->configured) {
		if (!strcmp(s->ts.backend, "NeedsLogin")) add(s, VP_WARN, _("Tailscale 需要登入"), _("Tailscale 已安裝但還沒登入，不會連線。"), _("到「Tailscale」頁登入。"));
		else if (!strcmp(s->ts.backend, "NeedsMachineAuth")) add(s, VP_WARN, _("Tailscale 裝置等待核准"), _("管理員還沒在 Tailscale 後台核准這台裝置。"), _("到 Tailscale 管理後台核准。"));
	}
	s->level = lv;
}

/* ---- 診斷 */
int vp_diagnose(const VpnState *s, VpnItem *out, int max)
{
	int k = 0;
	char t[200], w[300];
#define I(lv, ti, wh, adv) do { if (k < max) { out[k].level = (lv); vp_cpy(out[k].title, sizeof out[k].title, ti); vp_cpy(out[k].why, sizeof out[k].why, wh); vp_cpy(out[k].advice, sizeof out[k].advice, adv); k++; } } while (0)
	if (!s->configured) { I(VP_OFF, _("還沒有設定 OpenVPN 伺服器"), _("沒有可以診斷的伺服器。"), _("用精靈建立一個。")); return k; }
	if (s->active) I(VP_OK, _("服務正在運作"), _("openvpn 伺服器的 systemd 單元是 active。"), "");
	else if (s->failed) I(VP_BAD, _("服務啟動失敗"), _("systemd 回報這個服務失敗。"), _("看日誌找原因：埠被占用、設定錯誤或 tun 不可用。"));
	else I(VP_BAD, _("服務沒有運作"), _("伺服器沒有在跑，沒有人連得進來。"), _("按「啟動」。"));
	snprintf(t, sizeof t, _("連接埠 %d/%s 正在監聽"), s->cfg.port, s->cfg.tcp ? "TCP" : "UDP");
	if (s->listening) I(VP_OK, t, _("有程式在這個埠等客戶端。"), "");
	else { snprintf(t, sizeof t, _("沒有程式在監聽 %d/%s"), s->cfg.port, s->cfg.tcp ? "TCP" : "UDP"); I(s->active ? VP_BAD : VP_WARN, t, _("伺服器沒有開啟這個埠。"), _("先啟動服務；若已啟動仍沒有，看日誌（可能被別的程式占用）。")); }
	if (s->fw_state == 1) I(VP_OK, _("防火牆已放行 VPN 連接埠"), _("沒有防火牆擋住，或已由 Pomelo 放行。"), "");
	else { snprintf(t, sizeof t, _("防火牆沒有放行 %d/%s"), s->cfg.port, s->cfg.tcp ? "TCP" : "UDP"); I(VP_WARN, t, _("偵測到的防火牆尚未放行 VPN 連接埠。"), _("到精靈的「防火牆與轉送」一頁一鍵放行。")); }
	if (s->behind_nat) { snprintf(w, sizeof w, _("在路由器把 %s %d 轉發到 %s。"), s->cfg.tcp ? "TCP" : "UDP", s->cfg.port, s->lan_ip); I(VP_WARN, _("這台電腦在路由器後面（NAT）"), _("外面的客戶端要經過路由器的連接埠轉發才找得到這台電腦。"), w); }
	else I(VP_OK, _("這台電腦有直接的對外位址（或已確認不在 NAT 後面）"), _("不需要路由器的連接埠轉發。"), "");
	if (s->cfg.access == VP_ACC_HOST) I(VP_OK, _("不需要 IP 轉送"), _("客戶端只存取這台電腦。"), "");
	else if (s->ip_forward) I(VP_OK, _("IP 轉送已開啟"), _("封包可以在 VPN 與區網之間轉送。"), "");
	else I(VP_BAD, _("IP 轉送沒有開啟"), _("客戶端能連上但上不了網或到不了區網。"), _("到精靈的「防火牆與轉送」一頁一鍵開啟。"));
	if (s->cfg.access != VP_ACC_HOST) { if (s->fw_state == 1) I(VP_OK, _("NAT 與轉送規則已設定"), _("來自 VPN 子網路的封包會偽裝成這台電腦的位址送出。"), ""); else I(VP_WARN, _("NAT 規則沒有確認"), _("沒有看到由 Pomelo 設定的 NAT 規則。"), _("到精靈的「防火牆與轉送」一頁設定。")); }
	long wd = vp_warn_days();
	if (s->ca_end && s->srv_end) {
		int worst = (days_left(s, s->ca_end) < 0 || days_left(s, s->srv_end) < 0) ? VP_BAD : (days_left(s, s->ca_end) <= wd || days_left(s, s->srv_end) <= wd) ? VP_WARN : VP_OK;
		I(worst, worst == VP_OK ? _("憑證都在有效期內") : worst == VP_WARN ? _("有憑證快到期") : _("有憑證已過期"), _("憑證過期後客戶端會連不上。"), worst == VP_OK ? "" : _("到憑證健檢處理。"));
	}
	I(s->clock_ok ? VP_OK : VP_WARN, s->clock_ok ? _("系統時間正確") : _("系統時間沒有校準"), _("憑證驗證依賴時間，時間差太多會連不上。"), s->clock_ok ? "" : _("開啟網路校時。"));
	if (s->tun_up) I(VP_OK, _("tun 虛擬網卡存在"), _("伺服器已建立 VPN 網卡。"), ""); else I(s->active ? VP_BAD : VP_WARN, _("找不到 tun 虛擬網卡"), _("服務沒有建立 VPN 網卡（可能沒跑起來，或這個環境沒有 /dev/net/tun）。"), _("看日誌；在虛擬機或容器內要允許 tun 裝置。"));
	return k;
}

int vp_cert_health(const VpnState *s, VpnItem *out, int max)
{
	int k = 0;
	long wd = vp_warn_days();
	struct { const char *name; time_t end; const char *adv; } c[] = {
		{ N_("CA 憑證"), s->ca_end, N_("重建 CA，並重新發給所有客戶端。") },
		{ N_("伺服器憑證"), s->srv_end, N_("續期伺服器憑證（客戶端不用更新）。") },
		{ N_("撤銷清單（CRL）"), s->crl_end, N_("更新撤銷清單。") },
	};
	for (int i = 0; i < 3 && k < max; i++) {
		if (!c[i].end) continue;
		long d = days_left(s, c[i].end);
		char date[32]; struct tm tm; time_t e = c[i].end; gmtime_r(&e, &tm); strftime(date, sizeof date, "%Y-%m-%d", &tm);
		VpnItem *it = &out[k++];
		it->level = d < 0 ? VP_BAD : d <= wd ? VP_WARN : VP_OK;
		vp_cpy(it->title, sizeof it->title, _(c[i].name));
		if (d < 0) snprintf(it->why, sizeof it->why, _("已在 %s 過期"), date);
		else snprintf(it->why, sizeof it->why, _("%s 到期（還有 %ld 天）"), date, d);
		vp_cpy(it->advice, sizeof it->advice, it->level == VP_OK ? "" : _(c[i].adv));
	}
	return k;
}

int vp_ts_diagnose(const VpnState *s, VpnItem *out, int max)
{
	int k = 0;
	if (!s->ts_installed) { I(VP_OFF, _("還沒有安裝 Tailscale"), _("沒有可以診斷的對象。"), _("到「下載與安裝」安裝。")); return k; }
	I(s->ts_daemon ? VP_OK : VP_BAD, s->ts_daemon ? _("tailscaled 正在運作") : _("tailscaled 沒有運作"), _("tailscaled 是 Tailscale 的背景服務。"), s->ts_daemon ? "" : _("啟動 tailscaled 服務（systemctl enable --now tailscaled）。"));
	const char *b = s->ts.backend;
	if (!s->ts.valid) I(VP_WARN, _("讀不到 Tailscale 狀態"), _("tailscale status 沒有回應。"), _("確認 tailscaled 有在跑。"));
	else if (!strcmp(b, "Running")) I(VP_OK, _("已登入並連線"), _("這台電腦在你的 Tailscale 網路裡。"), "");
	else if (!strcmp(b, "NeedsLogin")) I(VP_WARN, _("需要登入"), _("還沒登入 Tailscale 帳號（或登入用的 Headscale 登入伺服器）。"), _("按「登入」。"));
	else if (!strcmp(b, "NeedsMachineAuth")) I(VP_WARN, _("等待管理員核准這台裝置"), _("網路設定了裝置核准，管理員還沒核准。"), _("到 Tailscale 管理後台核准。"));
	else if (!strcmp(b, "Stopped")) I(VP_WARN, _("Tailscale 已斷線"), _("你按過斷線，或登出了。"), _("按「連線」。"));
	else I(VP_WARN, _("Tailscale 正在啟動"), _("狀態是 Starting 或未知。"), _("稍等幾秒。"));
	for (int i = 0; i < s->ts.nhealth; i++) I(VP_WARN, _("Tailscale 回報警告"), s->ts.health[i], _("依警告內容處理；多數是網路或 DNS 問題。"));
	int relay = 0, direct = 0;
	for (int i = 0; i < s->ts.npeers; i++) if (s->ts.peers[i].online) { if (s->ts.peers[i].direct) direct++; else relay++; }
	if (relay && !direct) I(VP_WARN, _("對等裝置都靠中繼（relay）連線"), _("沒有直連時速度較慢；常見原因是防火牆擋住 UDP 41641 或雙方都在嚴格的 NAT 後面。"), _("在防火牆放行 UDP 41641，並執行網路檢查。"));
	else if (direct) I(VP_OK, _("有對等裝置直連"), _("UDP 打洞成功，速度最好。"), "");
	if (s->ts.nroutes && !s->ip_forward) I(VP_WARN, _("通告了子網路由但 IP 轉送沒有開啟"), _("其他裝置經由這台電腦存取區網時封包不會被轉送。"), _("到選項頁一鍵開啟 IP 轉送。"));
	return k;
}
#undef I
