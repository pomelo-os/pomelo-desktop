/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gen.c — 設定檔與指令的產生器。全部是純函式（不碰檔案系統、不執行指令），輸入先經 vp_cfg_validate，
 * 所以單元測試可以逐行比對黃金檔，模糊測試也不會傷到系統。 */
#include "vpn.h"
#include <ctype.h>

static void mask_of(int prefix, char *out, size_t n)
{
	uint32_t m = prefix ? 0xFFFFFFFFu << (32 - prefix) : 0;
	vp_ip_fmt(m, out, n);
}
static void net_of(const char *cidr, char *ip, size_t ipn, char *mask, size_t mn)
{
	uint32_t net; int pf;
	vp_parse_cidr(cidr, &net, &pf);
	vp_ip_fmt(net, ip, ipn);
	mask_of(pf, mask, mn);
}

#define ADD(fmt, wh, ...) do { if (k >= max) return -1; snprintf(out[k].line, sizeof out[k].line, fmt, ##__VA_ARGS__); out[k].why = (wh); k++; } while (0)

int vp_server_lines(const VpnCfg *c0, VpnLine *out, int max)
{
	VpnCfg c = *c0;
	if (!vp_cfg_validate(&c, NULL, 0)) return -1;
	int k = 0;
	char ip[20], mask[20];
	const char *curve = c.curve == VP_CURVE_P256 ? "prime256v1" : "secp384r1";
	ADD("port %d", N_("監聽的連接埠"), c.port);
	ADD("proto %s", c.tcp ? N_("通訊協定：TCP（穿越嚴格網路比較容易，但速度與延遲較差）") : N_("通訊協定：UDP（預設，速度最好）"), c.tcp ? "tcp-server" : "udp");
	ADD("dev tun", N_("使用 tun（路由模式）虛擬網卡"));
	ADD("topology subnet", N_("每個客戶端各拿一個位址（現代做法）"));
	net_of(c.subnet, ip, sizeof ip, mask, sizeof mask);
	ADD("server %s %s", N_("VPN 子網路；伺服器自己是第一個位址"), ip, mask);
	ADD("ca " VP_PKI_DIR "/pki/ca.crt", N_("信任的 CA 憑證（只有這個 CA 簽的客戶端才能連）"));
	ADD("cert " VP_PKI_DIR "/pki/issued/server.crt", N_("伺服器憑證"));
	ADD("key " VP_PKI_DIR "/pki/private/server.key", N_("伺服器私鑰（權限只有 root 能讀）"));
	ADD("dh none", N_("不使用 DH 參數檔，改用橢圓曲線金鑰交換"));
	ADD("ecdh-curve %s", N_("橢圓曲線金鑰交換使用的曲線"), curve);
	ADD("tls-crypt " VP_PKI_DIR "/tc.key", N_("加密並驗證控制通道：沒有金鑰的人連握手都不行，能擋掃描與阻斷服務"));
	ADD("crl-verify " VP_PUB_DIR "/crl.pem", N_("撤銷清單：被撤銷的客戶端憑證不能再連線"));
	ADD("tls-version-min 1.2", N_("TLS 1.2 以上（支援 1.3），不接受更舊的版本"));
	ADD("remote-cert-tls client", N_("對方憑證必須是「客戶端」用途"));
	ADD("verify-client-cert require", N_("一定要出示有效的客戶端憑證"));
	if (c.level == VP_LV_MODERN) {
		ADD("tls-cipher TLS-ECDHE-ECDSA-WITH-AES-256-GCM-SHA384:TLS-ECDHE-ECDSA-WITH-CHACHA20-POLY1305-SHA256:TLS-ECDHE-ECDSA-WITH-AES-128-GCM-SHA256", N_("TLS 1.2 只允許橢圓曲線加上 AEAD 加密套件"));
		ADD("data-ciphers AES-256-GCM:CHACHA20-POLY1305", N_("資料通道只用 AES-256-GCM（沒有硬體加速的手機用 ChaCha20）"));
	} else {
		ADD("data-ciphers AES-256-GCM:CHACHA20-POLY1305:AES-128-GCM:AES-256-CBC", N_("相容模式：額外允許 AES-256-CBC（舊客戶端用；較不安全）"));
		ADD("data-ciphers-fallback AES-256-CBC", N_("相容模式：沒有協商能力的舊客戶端回退到 AES-256-CBC"));
	}
	ADD("auth SHA256", N_("封包驗證用 SHA-256"));
	ADD("reneg-sec 3600", N_("每小時更換一次資料通道金鑰"));
	ADD("keepalive 10 60", N_("每 10 秒確認一次，60 秒沒回應視為斷線"));
	if (!c.tcp) ADD("explicit-exit-notify 1", N_("客戶端離開時通知伺服器，立即釋放連線"));
	if (c.c2c) ADD("client-to-client", N_("允許客戶端之間互相通訊（你選了這個）"));
	if (c.access == VP_ACC_LAN) for (int i = 0; i < c.nlan; i++) {
		net_of(c.lan[i], ip, sizeof ip, mask, sizeof mask);
		ADD("push \"route %s %s\"", N_("讓客戶端經由 VPN 存取這個區網網段"), ip, mask);
	}
	if (c.access == VP_ACC_ALL) ADD("push \"redirect-gateway def1 bypass-dhcp\"", N_("客戶端所有網路流量都走 VPN（需要 NAT 與 DNS）"));
	if (c.access != VP_ACC_HOST || c.ndns) for (int i = 0; i < c.ndns; i++) ADD("push \"dhcp-option DNS %s\"", N_("推送 DNS 伺服器給客戶端"), c.dns[i]);
	ADD("user %s", N_("啟動後降權：不再以 root 身分執行"), c.user);
	ADD("group %s", N_("降權使用的群組"), c.group);
	ADD("persist-key", N_("降權後仍保有金鑰"));
	ADD("persist-tun", N_("重新啟動時保留虛擬網卡"));
	ADD("status " VP_STATUS_FILE " 5", N_("每 5 秒寫出連線狀態（管理畫面用這個檔案顯示誰在線上）"));
	ADD("status-version 3", N_("狀態檔格式（以 Tab 分隔，方便解析）"));
	ADD("management " VP_MGMT_SOCK " unix", N_("只在本機的 UNIX 通訊端（不開網路埠），撤銷客戶端時用來立即中斷連線"));
	ADD("management-client-user root", N_("只允許 root 連到上面的通訊端（其他本機使用者不能操作伺服器）"));
	ADD("verb 3", N_("日誌詳細程度（一般）"));
	ADD("mute 20", N_("重複的日誌訊息最多連續顯示 20 次"));
	return k;
}
#undef ADD

int vp_server_conf(const VpnCfg *c, char *out, size_t n)
{
	VpnLine L[64];
	int k = vp_server_lines(c, L, 64);
	if (k < 0) return -1;
	size_t o = 0;
	o += (size_t)snprintf(out + o, n - o, "# 由 Pomelo VPN 產生，請勿手動修改（在 pomelo-vpn 裡修改設定）\n");
	for (int i = 0; i < k; i++) {
		int w = snprintf(out + o, n > o ? n - o : 0, "%s\n", L[i].line);
		if (w < 0 || o + (size_t)w >= n) return -1;
		o += (size_t)w;
	}
	return 0;
}

/* ---- PEM：嚴格只取 BEGIN…END 之間、每行是 base64 的區塊 */
int vp_pem_extract(const char *in, const char *kind, char *out, size_t n)
{
	char b[96], e[96];
	snprintf(b, sizeof b, "-----BEGIN %s-----", kind);
	snprintf(e, sizeof e, "-----END %s-----", kind);
	const char *s = strstr(in, b);
	if (!s) return -1;
	const char *en = strstr(s, e);
	if (!en) return -1;
	size_t o = 0;
	const char *p = s;
	const char *end = en + strlen(e);
	int first = 1;
	while (p < end) {
		const char *nl = memchr(p, '\n', (size_t)(end - p));
		size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
		if (ll && p[ll - 1] == '\r') ll--;
		if (first) { if (ll != strlen(b) || memcmp(p, b, ll)) return -1; first = 0; }
		else if (p + ll >= end - 0 && ll == strlen(e) && !memcmp(p, e, ll)) { /* 結尾行 */ }
		else {
			if (ll > 100) return -1;
			for (size_t i = 0; i < ll; i++) { unsigned char ch = (unsigned char)p[i]; if (!(isalnum(ch) || ch == '+' || ch == '/' || ch == '=')) { return -1; } }
		}
		if (o + ll + 2 >= n) return -1;
		memcpy(out + o, p, ll); o += ll; out[o++] = '\n';
		if (!nl) break;
		p = nl + 1;
	}
	out[o] = 0;
	return 0;
}

int vp_client_ovpn(const VpnCfg *c0, const char *ca, const char *cert, const char *key, const char *tc, char *out, size_t n)
{
	VpnCfg c = *c0;
	if (!vp_cfg_validate(&c, NULL, 0)) return -1;
	static char pca[4096], pce[4096], pke[4096], ptc[2048];
	if (vp_pem_extract(ca, "CERTIFICATE", pca, sizeof pca) || vp_pem_extract(cert, "CERTIFICATE", pce, sizeof pce)) return -1;
	if (vp_pem_extract(key, "PRIVATE KEY", pke, sizeof pke) && vp_pem_extract(key, "EC PRIVATE KEY", pke, sizeof pke)) return -1;
	if (vp_pem_extract(tc, "OpenVPN Static key V1", ptc, sizeof ptc)) return -1;
	int w = snprintf(out, n,
		"# Pomelo VPN 客戶端設定檔：內含私鑰，等於你的 VPN 帳號，請妥善保管、不要轉寄給別人\n"
		"client\ndev tun\nproto %s\nremote %s %d\nresolv-retry infinite\nnobind\npersist-key\npersist-tun\n"
		"remote-cert-tls server\ntls-version-min 1.2\nauth SHA256\n%s%s"
		"verb 3\n"
		"<ca>\n%s</ca>\n<cert>\n%s</cert>\n<key>\n%s</key>\n<tls-crypt>\n%s</tls-crypt>\n",
		c.tcp ? "tcp-client" : "udp", c.host, c.port,
		c.level == VP_LV_MODERN ? "data-ciphers AES-256-GCM:CHACHA20-POLY1305\n" : "data-ciphers AES-256-GCM:CHACHA20-POLY1305:AES-128-GCM:AES-256-CBC\ndata-ciphers-fallback AES-256-CBC\n",
		c.tcp ? "" : "explicit-exit-notify 1\n", pca, pce, pke, ptc);
	return w > 0 && (size_t)w < n ? 0 : -1;
}

int vp_info_conf(const VpnCfg *c, char *out, size_t n)
{
	char lan[120] = "", dns[60] = "";
	for (int i = 0; i < c->nlan; i++) { size_t l = strlen(lan); snprintf(lan + l, sizeof lan - l, "%s%s", i ? "," : "", c->lan[i]); }
	for (int i = 0; i < c->ndns; i++) { size_t l = strlen(dns); snprintf(dns + l, sizeof dns - l, "%s%s", i ? "," : "", c->dns[i]); }
	int w = snprintf(out, n, "host=%s\nport=%d\nproto=%s\nsubnet=%s\naccess=%d\nlan=%s\ndns=%s\nc2c=%d\nlevel=%d\ncurve=%d\nuser=%s\ngroup=%s\n",
		c->host, c->port, c->tcp ? "tcp" : "udp", c->subnet, c->access, lan, dns, c->c2c, c->level, c->curve, c->user, c->group);
	return w > 0 && (size_t)w < n ? 0 : -1;
}
int vp_info_parse(const char *text, VpnCfg *c)
{
	vp_cfg_defaults(c);
	char *t = strdup(text), *save = NULL;
	if (!t) return -1;
	for (char *l = strtok_r(t, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		char *eq = strchr(l, '=');
		if (!eq) continue;
		*eq++ = 0;
		if (!strcmp(l, "host")) vp_cpy(c->host, sizeof c->host, eq);
		else if (!strcmp(l, "port")) c->port = atoi(eq);
		else if (!strcmp(l, "proto")) c->tcp = !strcmp(eq, "tcp");
		else if (!strcmp(l, "subnet")) vp_cpy(c->subnet, sizeof c->subnet, eq);
		else if (!strcmp(l, "access")) c->access = atoi(eq);
		else if (!strcmp(l, "lan") && *eq) { for (char *s2 = NULL, *p = strtok_r(eq, ",", &s2); p && c->nlan < 4; p = strtok_r(NULL, ",", &s2)) vp_cpy(c->lan[c->nlan++], sizeof c->lan[0], p); }
		else if (!strcmp(l, "dns") && *eq) { for (char *s2 = NULL, *p = strtok_r(eq, ",", &s2); p && c->ndns < 2; p = strtok_r(NULL, ",", &s2)) vp_cpy(c->dns[c->ndns++], sizeof c->dns[0], p); }
		else if (!strcmp(l, "c2c")) c->c2c = atoi(eq);
		else if (!strcmp(l, "level")) c->level = atoi(eq);
		else if (!strcmp(l, "curve")) c->curve = atoi(eq);
		else if (!strcmp(l, "user")) vp_cpy(c->user, sizeof c->user, eq);
		else if (!strcmp(l, "group")) vp_cpy(c->group, sizeof c->group, eq);
	}
	free(t);
	return vp_cfg_validate(c, NULL, 0) ? 0 : -1;
}

int vp_sysctl_conf(int ipv6, char *out, size_t n, int ts)
{
	int w = snprintf(out, n, "# 由 %s 產生：開啟 IP 轉送（%s）\nnet.ipv4.ip_forward = 1\n%s",
		ts ? "pomelo-vpn（Tailscale）" : "pomelo-vpn", ts ? "通告子網路由或出口節點需要" : "VPN 客戶端存取區網或走 VPN 上網需要",
		ipv6 ? "net.ipv6.conf.all.forwarding = 1\n" : "");
	return w > 0 && (size_t)w < n ? 0 : -1;
}

int vp_nat_unit(char *out, size_t n, const char *helper)
{
	for (const char *p = helper; *p; p++) if (!isalnum((unsigned char)*p) && !strchr("/_.-", *p)) return -1;
	int w = snprintf(out, n,
		"# 由 pomelo-vpn 產生。只管理自己的 POMELO_VPN_* 鏈：啟動時加入、停止時移除，不碰別人的規則。\n"
		"[Unit]\nDescription=Pomelo VPN forwarding and NAT rules\nAfter=network.target firewalld.service nftables.service ufw.service\n\n"
		"[Service]\nType=oneshot\nRemainAfterExit=yes\nExecStart=%s nat-up\nExecStop=%s nat-down\n\n"
		"[Install]\nWantedBy=multi-user.target\n", helper, helper);
	return w > 0 && (size_t)w < n ? 0 : -1;
}

/* ---- iptables：每行一個步驟，欄位用 \x1f 分隔 */
#define SEP "\x1f"
int vp_fw_ipt_cmds(const VpnCfg *c0, int add, char *out, size_t n)
{
	VpnCfg c = *c0;
	if (!vp_cfg_validate(&c, NULL, 0)) return -1;
	size_t o = 0;
#define L(...) do { int w_ = snprintf(out + o, n > o ? n - o : 0, __VA_ARGS__); if (w_ < 0 || o + (size_t)w_ >= n) return -1; o += (size_t)w_; } while (0)
	if (!add) {
		L("D" SEP "filter" SEP "INPUT" SEP "POMELO_VPN_IN\n");
		L("D" SEP "filter" SEP "FORWARD" SEP "POMELO_VPN_FWD\n");
		L("D" SEP "nat" SEP "POSTROUTING" SEP "POMELO_VPN_NAT\n");
		L("X" SEP "filter" SEP "POMELO_VPN_IN\n");
		L("X" SEP "filter" SEP "POMELO_VPN_FWD\n");
		L("X" SEP "nat" SEP "POMELO_VPN_NAT\n");
		return 0;
	}
	L("N" SEP "filter" SEP "POMELO_VPN_IN\n");
	L("A" SEP "filter" SEP "POMELO_VPN_IN" SEP "-p" SEP "%s" SEP "--dport" SEP "%d" SEP "-j" SEP "ACCEPT\n", c.tcp ? "tcp" : "udp", c.port);
	L("A" SEP "filter" SEP "POMELO_VPN_IN" SEP "-i" SEP "tun+" SEP "-s" SEP "%s" SEP "-j" SEP "ACCEPT\n", c.subnet);
	L("J" SEP "filter" SEP "INPUT" SEP "POMELO_VPN_IN\n");
	if (c.access != VP_ACC_HOST) {
		L("N" SEP "filter" SEP "POMELO_VPN_FWD\n");
		if (c.access == VP_ACC_ALL) L("A" SEP "filter" SEP "POMELO_VPN_FWD" SEP "-i" SEP "tun+" SEP "-s" SEP "%s" SEP "!" SEP "-o" SEP "tun+" SEP "-j" SEP "ACCEPT\n", c.subnet);
		else for (int i = 0; i < c.nlan; i++) L("A" SEP "filter" SEP "POMELO_VPN_FWD" SEP "-i" SEP "tun+" SEP "-s" SEP "%s" SEP "-d" SEP "%s" SEP "-j" SEP "ACCEPT\n", c.subnet, c.lan[i]);
		L("A" SEP "filter" SEP "POMELO_VPN_FWD" SEP "-o" SEP "tun+" SEP "-d" SEP "%s" SEP "-m" SEP "conntrack" SEP "--ctstate" SEP "RELATED,ESTABLISHED" SEP "-j" SEP "ACCEPT\n", c.subnet);
		L("J" SEP "filter" SEP "FORWARD" SEP "POMELO_VPN_FWD\n");
		L("N" SEP "nat" SEP "POMELO_VPN_NAT\n");
		L("A" SEP "nat" SEP "POMELO_VPN_NAT" SEP "-s" SEP "%s" SEP "!" SEP "-o" SEP "tun+" SEP "-j" SEP "MASQUERADE\n", c.subnet);
		L("J" SEP "nat" SEP "POSTROUTING" SEP "POMELO_VPN_NAT\n");
	}
	return 0;
#undef L
}

int vp_ufw_block(const VpnCfg *c0, char *out, size_t n)
{
	VpnCfg c = *c0;
	if (!vp_cfg_validate(&c, NULL, 0) || c.access == VP_ACC_HOST) return -1;
	int w = snprintf(out, n, "# BEGIN pomelo-vpn（由 Pomelo VPN 管理，請勿手動修改；在 pomelo-vpn 還原即可移除）\n*nat\n:POSTROUTING ACCEPT [0:0]\n-A POSTROUTING -s %s ! -o tun+ -j MASQUERADE\nCOMMIT\n# END pomelo-vpn\n", c.subnet);
	return w > 0 && (size_t)w < n ? 0 : -1;
}

/* ---- Tailscale */
int vp_ts_up_argv(const VpnTsOpt *o, int with_authkey, char **argv, int max, char store[][300], int nstore)
{
	int k = 0, s = 0;
#define PUSH(...) do { if (k >= max - 1 || s >= nstore) return -1; snprintf(store[s], 300, __VA_ARGS__); argv[k++] = store[s++]; } while (0)
	PUSH("tailscale");
	PUSH("up");
	if (o->reset) PUSH("--reset");
	PUSH("--accept-routes=%s", o->accept_routes ? "true" : "false");
	PUSH("--accept-dns=%s", o->accept_dns ? "true" : "false");
	PUSH("--ssh=%s", o->ssh ? "true" : "false");
	if (o->hostname[0]) { if (!vp_valid_tsname(o->hostname)) return -1; PUSH("--hostname=%s", o->hostname); }
	if (o->login_server[0]) { if (!vp_valid_https_url(o->login_server)) return -1; PUSH("--login-server=%s", o->login_server); }
	if (o->nroutes > 0) {
		if (o->nroutes > 4) return -1;
		char joined[120] = "";
		for (int i = 0; i < o->nroutes; i++) {
			char nb[24];
			if (!vp_valid_lan(o->routes[i], nb, sizeof nb)) return -1;
			size_t l = strlen(joined);
			snprintf(joined + l, sizeof joined - l, "%s%s", i ? "," : "", nb);
		}
		PUSH("--advertise-routes=%s", joined);
	}
	if (o->exit_node && o->exit_use[0]) return -1;       /* 不能同時是出口節點又使用別的出口節點 */
	if (o->exit_node) PUSH("--advertise-exit-node");
	if (o->exit_use[0]) {
		uint32_t ip;
		if (!(vp_valid_ipv4(o->exit_use, &ip) || vp_valid_tsname(o->exit_use))) return -1;
		PUSH("--exit-node=%s", o->exit_use);
	}
	if (o->shields_up) PUSH("--shields-up");
	if (with_authkey) PUSH("--auth-key=file:/dev/stdin");     /* 金鑰從標準輸入進去，不上命令列 */
	argv[k] = NULL;
	return k;
#undef PUSH
}

static const VpnTsRepo repos[] = {
	{ "ubuntu-noble", "Ubuntu 24.04", 1, "https://pkgs.tailscale.com/stable/ubuntu/noble.noarmor.gpg", "https://pkgs.tailscale.com/stable/ubuntu noble main", "2596A99EAAB33821893C0A79458CA832957F5868", "noble" },
	{ "ubuntu-resolute", "Ubuntu 26.04", 1, "https://pkgs.tailscale.com/stable/ubuntu/resolute.noarmor.gpg", "https://pkgs.tailscale.com/stable/ubuntu resolute main", "2596A99EAAB33821893C0A79458CA832957F5868", "resolute" },
	{ "debian-trixie", "Debian 13", 1, "https://pkgs.tailscale.com/stable/debian/trixie.noarmor.gpg", "https://pkgs.tailscale.com/stable/debian trixie main", "2596A99EAAB33821893C0A79458CA832957F5868", "trixie" },
	{ "fedora", "Fedora", 0, "https://pkgs.tailscale.com/stable/fedora/repo.gpg", "https://pkgs.tailscale.com/stable/fedora/$basearch", "2596A99EAAB33821893C0A79458CA832957F5868", "fedora" },
	{ "el9", "Rocky Linux 9 / RHEL 9", 0, "https://pkgs.tailscale.com/stable/centos/9/repo.gpg", "https://pkgs.tailscale.com/stable/centos/9/$basearch", "2596A99EAAB33821893C0A79458CA832957F5868", "el9" },
};
const VpnTsRepo *vp_ts_repo(const char *os_id, const char *version_id, const char *codename)
{
	if (!os_id) return NULL;
	if (!strcmp(os_id, "ubuntu") && codename) { for (size_t i = 0; i < 2; i++) if (!strcmp(codename, repos[i].dist)) return &repos[i]; }
	if (!strcmp(os_id, "debian") && codename && !strcmp(codename, "trixie")) return &repos[2];
	if (!strcmp(os_id, "fedora")) return &repos[3];
	if ((!strcmp(os_id, "rocky") || !strcmp(os_id, "almalinux") || !strcmp(os_id, "rhel") || !strcmp(os_id, "centos")) && version_id && !strncmp(version_id, "9", 1)) return &repos[4];
	return NULL;
}
int vp_ts_repo_files(const VpnTsRepo *r, char *keypath, size_t kn, char *listpath, size_t ln, char *body, size_t bn)
{
	if (!r) return -1;
	if (r->apt) {
		snprintf(keypath, kn, "/usr/share/keyrings/tailscale-archive-keyring.gpg");
		snprintf(listpath, ln, "/etc/apt/sources.list.d/tailscale.list");
		snprintf(body, bn, "# Tailscale packages for %s\ndeb [signed-by=/usr/share/keyrings/tailscale-archive-keyring.gpg] %s\n", r->dist, r->list_url_or_repo);
	} else {
		snprintf(keypath, kn, "/etc/pki/rpm-gpg/RPM-GPG-KEY-tailscale");
		snprintf(listpath, ln, "/etc/yum.repos.d/tailscale.repo");
		snprintf(body, bn, "[tailscale-stable]\nname=Tailscale stable\nbaseurl=%s\nenabled=1\ntype=rpm\nrepo_gpgcheck=1\ngpgcheck=1\ngpgkey=file://%s\n", r->list_url_or_repo, keypath);
	}
	return 0;
}
int vp_fpr_norm(const char *in, char *out, size_t n)
{
	size_t o = 0;
	for (const char *p = in; *p; p++) {
		if (*p == ' ' || *p == '\t') continue;
		if (!isxdigit((unsigned char)*p) || o + 1 >= n) return -1;
		out[o++] = (char)toupper((unsigned char)*p);
	}
	out[o] = 0;
	return o == 40 ? 0 : -1;
}
/* gpg --with-colons：pub 之後的第一個 fpr 是主金鑰；sub 之後的 fpr 是子金鑰（不算） */
int vp_fpr_from_colons(const char *t, char fprs[][48], int max)
{
	int k = 0, in_pub = 0;
	char *c = strdup(t), *save = NULL;
	if (!c) return 0;
	for (char *l = strtok_r(c, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		if (!strncmp(l, "pub:", 4)) in_pub = 1;
		else if (!strncmp(l, "sub:", 4)) in_pub = 0;
		else if (!strncmp(l, "fpr:", 4) && in_pub) {
			char *f = l; for (int i = 0; i < 9 && f; i++) { f = strchr(f, ':'); if (f) f++; }
			if (f) { char *e = strchr(f, ':'); if (e) *e = 0; if (k < max && vp_fpr_norm(f, fprs[k], 48) == 0) k++; }
			in_pub = 0;
		}
	}
	free(c);
	return k;
}
const VpnTsRepo *vp_ts_repo_by_id(const char *id)
{
	for (size_t i = 0; i < LEN_(repos); i++) if (id && !strcmp(id, repos[i].id)) return &repos[i];
	return NULL;
}
