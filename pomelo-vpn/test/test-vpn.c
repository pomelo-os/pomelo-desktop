/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test-vpn.c — 核心的單元測試：驗證、產生器（黃金檔）、解析器、Tailscale、模糊測試（>= 1 萬筆）。
 * 環境變數 VPN_TEST_DIR：放黃金檔與假的 tailscale 輸出的資料夾（預設 test）。 */
#include "../vpn.h"
#include <assert.h>
#include <unistd.h>
static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
static const char *dir;
static char *readf(const char *n) { char p[400]; snprintf(p, sizeof p, "%s/%s", dir, n); return vp_read_file(p, 1 << 22, NULL); }

static void t_valid(void)
{
	CHECK(vp_valid_name("my-phone") && vp_valid_name("a.b_c-1") && vp_valid_name("A"));
	const char *bad[] = { "", ".", "..", ".hidden", "-x", "a b", "a/b", "a\nb", "a;b", "a\"b", "a'b", "../etc", "a..b", "server", "CA", "pomelo", "名字", "a$b", "a`b`", "a|b", "a\\b", "a\tb",
	                      "123456789012345678901234567890123", "a\r", "a=b", "a#b", "%s%n" };
	for (size_t i = 0; i < LEN_(bad); i++) CHECK(!vp_valid_name(bad[i]));
	CHECK(vp_valid_host("vpn.example.com") && vp_valid_host("203.0.113.5") && vp_valid_host("a-b.c.d") && vp_valid_host("2001:db8::1"));
	const char *hb[] = { "", "a b", "a;b", "a\nb", "-a.com", "a.com.", "a..com", "999.1.1.1", "1.2.3", "1.2.3.4.5", "a_b.com", "example.com/path", "a\"b", "$(id)", "`id`", "例子.com", "a.-b.com", "a-.com", "http://x.com" };
	for (size_t i = 0; i < LEN_(hb); i++) CHECK(!vp_valid_host(hb[i]));
	char longh[300]; memset(longh, 'a', 299); longh[299] = 0; CHECK(!vp_valid_host(longh));
	CHECK(vp_valid_port(1) && vp_valid_port(65535) && !vp_valid_port(0) && !vp_valid_port(65536) && !vp_valid_port(-1));
	char n[24];
	CHECK(vp_valid_vpn_subnet("10.8.0.0/24", n, sizeof n) && !strcmp(n, "10.8.0.0"  "/24"));
	CHECK(vp_valid_vpn_subnet("10.8.0.77/24", n, sizeof n) && !strcmp(n, "10.8.0.0/24"));
	CHECK(vp_valid_vpn_subnet("192.168.50.0/29", NULL, 0) && !vp_valid_vpn_subnet("192.168.50.0/30", NULL, 0));
	CHECK(!vp_valid_vpn_subnet("8.8.8.0/24", NULL, 0) && !vp_valid_vpn_subnet("10.0.0.0/8", NULL, 0) && !vp_valid_vpn_subnet("172.15.0.0/24", NULL, 0) && vp_valid_vpn_subnet("172.16.5.0/24", NULL, 0));
	CHECK(!vp_valid_vpn_subnet("10.8.0.0/24\nx", NULL, 0) && !vp_valid_vpn_subnet("10.8.0.0", NULL, 0) && !vp_valid_vpn_subnet("10.8.0.0/33", NULL, 0) && !vp_valid_vpn_subnet("10.8.0.0/-1", NULL, 0));
	CHECK(vp_valid_lan("192.168.1.0/24", NULL, 0) && !vp_valid_lan("1.2.3.0/24", NULL, 0));
	CHECK(vp_valid_authkey("tskey-auth-kAbCdEfGh123456-ABCDEF0123456789") && !vp_valid_authkey("tskey-") && !vp_valid_authkey("abc") && !vp_valid_authkey("tskey-auth-x y z 123456789012345") && !vp_valid_authkey("tskey-auth-$(id)12345678901234"));
	CHECK(vp_valid_https_url("https://headscale.example.com") && vp_valid_https_url("https://hs.example.com:8443/path") && !vp_valid_https_url("http://x.example.com") && !vp_valid_https_url("https://") && !vp_valid_https_url("https://a b.com") && !vp_valid_https_url("https://user@x.com") && !vp_valid_https_url("https://x.com/\"") && !vp_valid_https_url("file:///etc/passwd"));
	CHECK(vp_valid_tsname("my-laptop") && !vp_valid_tsname("My") && !vp_valid_tsname("-a") && !vp_valid_tsname("a b"));
	CHECK(vp_valid_ipv4("1.2.3.4", NULL) && !vp_valid_ipv4("1.2.3", NULL) && !vp_valid_ipv4("256.1.1.1", NULL) && !vp_valid_ipv4("1.2.3.4 ", NULL) && !vp_valid_ipv4("a.b.c.d", NULL));
	uint32_t a; int p;
	CHECK(vp_parse_cidr("192.168.1.77/24", &a, &p) && p == 24 && a == 0xC0A80100u);
	CHECK(vp_cidr_overlap(0x0A080000, 24, 0x0A000000, 8) && !vp_cidr_overlap(0x0A080000, 24, 0xC0A80100, 24));
	CHECK(vp_ver_cmp("1.78.1", "1.80.0") < 0 && vp_ver_cmp("1.80.0", "1.80.0") == 0 && vp_ver_cmp("2.0", "1.99.9") > 0 && vp_ver_cmp("1.78.1-t012", "1.78.1") == 0);
}

static VpnCfg base(void) { VpnCfg c; vp_cfg_defaults(&c); snprintf(c.host, sizeof c.host, "vpn.example.com"); return c; }
static int cmpgold(const char *name, const char *got)
{
	char *g = readf(name);
	if (!g) { char p[400]; snprintf(p, sizeof p, "%s/%s", dir, name); FILE *f = fopen(p, "w"); if (f) { fputs(got, f); fclose(f); } fprintf(stderr, "黃金檔 %s 不存在，已建立（請檢查內容）\n", name); return 1; }
	int ok = !strcmp(g, got);
	if (!ok) fprintf(stderr, "黃金檔不符：%s\n", name);
	free(g);
	return ok;
}
static void t_gen(void)
{
	char out[8192];
	VpnCfg c = base();
	CHECK(vp_server_conf(&c, out, sizeof out) == 0);
	CHECK(cmpgold("golden/modern-udp.conf", out));
	CHECK(strstr(out, "tls-crypt") && strstr(out, "tls-version-min 1.2") && strstr(out, "data-ciphers AES-256-GCM:CHACHA20-POLY1305\n") && strstr(out, "remote-cert-tls client") && strstr(out, "verify-client-cert require") && strstr(out, "crl-verify") && strstr(out, "user nobody") && strstr(out, "dh none") && strstr(out, "explicit-exit-notify 1"));
	CHECK(!strstr(out, "client-to-client") && !strstr(out, "redirect-gateway") && !strstr(out, "push \"route"));
	CHECK(!strstr(out, "AES-256-CBC"));
	c = base(); c.tcp = 1; c.port = 443; c.access = VP_ACC_LAN; c.nlan = 2; snprintf(c.lan[0], 24, "192.168.1.0/24"); snprintf(c.lan[1], 24, "172.16.0.0/16"); c.ndns = 1; snprintf(c.dns[0], 20, "1.1.1.1"); c.c2c = 1;
	CHECK(vp_server_conf(&c, out, sizeof out) == 0 && cmpgold("golden/tcp-lan.conf", out));
	CHECK(strstr(out, "proto tcp-server") && !strstr(out, "explicit-exit-notify") && strstr(out, "push \"route 192.168.1.0 255.255.255.0\"") && strstr(out, "push \"route 172.16.0.0 255.255.0.0\"") && strstr(out, "client-to-client") && strstr(out, "push \"dhcp-option DNS 1.1.1.1\""));
	c = base(); c.access = VP_ACC_ALL; c.level = VP_LV_COMPAT; c.curve = VP_CURVE_P256; c.ndns = 2; snprintf(c.dns[0], 20, "9.9.9.9"); snprintf(c.dns[1], 20, "1.1.1.1");
	CHECK(vp_server_conf(&c, out, sizeof out) == 0 && cmpgold("golden/compat-all.conf", out));
	CHECK(strstr(out, "redirect-gateway def1 bypass-dhcp") && strstr(out, "AES-256-CBC") && strstr(out, "prime256v1"));
	/* 注入：非法值一律拒絕 */
	c = base(); snprintf(c.host, sizeof c.host, "a.com\npush \"route 0.0.0.0 0.0.0.0\""); CHECK(vp_server_conf(&c, out, sizeof out) != 0);
	c = base(); c.port = 0; CHECK(vp_server_conf(&c, out, sizeof out) != 0);
	c = base(); snprintf(c.subnet, 24, "10.8.0.0/24\nfoo"); CHECK(vp_server_conf(&c, out, sizeof out) != 0);
	c = base(); c.ndns = 1; snprintf(c.dns[0], 20, "1.1.1.1;ls"); CHECK(vp_server_conf(&c, out, sizeof out) != 0);
	c = base(); snprintf(c.user, 32, "root\nuser x"); CHECK(vp_server_conf(&c, out, sizeof out) != 0);
	c = base(); c.access = VP_ACC_LAN; c.nlan = 1; snprintf(c.lan[0], 24, "10.8.0.0/24"); CHECK(vp_server_conf(&c, out, sizeof out) != 0);   /* 與 VPN 子網路重疊 */
	c = base(); c.access = VP_ACC_LAN; CHECK(vp_server_conf(&c, out, sizeof out) != 0);   /* 沒選區網 */
	/* 緩衝區太小 */
	c = base(); CHECK(vp_server_conf(&c, out, 50) != 0);
	/* info 往返 */
	c = base(); c.access = VP_ACC_LAN; c.nlan = 1; snprintf(c.lan[0], 24, "192.168.1.0/24"); c.ndns = 1; snprintf(c.dns[0], 20, "1.1.1.1");
	char info[2048]; VpnCfg d; CHECK(vp_info_conf(&c, info, sizeof info) == 0 && vp_info_parse(info, &d) == 0 && !strcmp(d.host, c.host) && d.nlan == 1 && d.ndns == 1 && d.port == 1194);
	CHECK(vp_info_parse("host=a b\n", &d) != 0);
	/* 客戶端 .ovpn */
	const char *ca = "text\n-----BEGIN CERTIFICATE-----\nMIIB\nabcd==\n-----END CERTIFICATE-----\n", *key = "-----BEGIN PRIVATE KEY-----\nMIGH\n-----END PRIVATE KEY-----\n", *tc = "#\n-----BEGIN OpenVPN Static key V1-----\n0123abcd\n-----END OpenVPN Static key V1-----\n";
	char ov[8192]; c = base();
	CHECK(vp_client_ovpn(&c, ca, ca, key, tc, ov, sizeof ov) == 0 && strstr(ov, "<tls-crypt>") && strstr(ov, "remote vpn.example.com 1194") && strstr(ov, "<key>\n-----BEGIN PRIVATE KEY-----") && !strstr(ov, "text\n"));
	CHECK(cmpgold("golden/client.ovpn", ov));
	const char *evil = "-----BEGIN CERTIFICATE-----\nMII\n;rm -rf /\n-----END CERTIFICATE-----\n";
	CHECK(vp_client_ovpn(&c, evil, ca, key, tc, ov, sizeof ov) != 0);
	CHECK(vp_client_ovpn(&c, ca, ca, "nothing", tc, ov, sizeof ov) != 0);
	/* sysctl、單元、iptables、ufw */
	char b[2048];
	CHECK(vp_sysctl_conf(0, b, sizeof b, 0) == 0 && strstr(b, "net.ipv4.ip_forward = 1") && !strstr(b, "ipv6"));
	CHECK(vp_sysctl_conf(1, b, sizeof b, 1) == 0 && strstr(b, "ipv6.conf.all.forwarding"));
	CHECK(vp_nat_unit(b, sizeof b, "/usr/libexec/pomelo/pomelo-vpn-admin") == 0 && strstr(b, "ExecStart=/usr/libexec/pomelo/pomelo-vpn-admin nat-up") && strstr(b, "ExecStop=/usr/libexec/pomelo/pomelo-vpn-admin nat-down"));
	CHECK(vp_nat_unit(b, sizeof b, "/x;rm") != 0);
	c = base(); c.access = VP_ACC_ALL;
	CHECK(vp_fw_ipt_cmds(&c, 1, b, sizeof b) == 0 && cmpgold("golden/ipt-add.txt", b));
	CHECK(strstr(b, "POMELO_VPN_NAT") && strstr(b, "MASQUERADE") && strstr(b, "--dport\x1f""1194"));
	char b2[2048]; CHECK(vp_fw_ipt_cmds(&c, 1, b2, sizeof b2) == 0 && !strcmp(b, b2));   /* 同樣輸入同樣輸出（冪等的基礎） */
	c = base(); CHECK(vp_fw_ipt_cmds(&c, 1, b, sizeof b) == 0 && !strstr(b, "MASQUERADE") && !strstr(b, "POMELO_VPN_FWD"));
	CHECK(vp_fw_ipt_cmds(&c, 0, b, sizeof b) == 0 && strstr(b, "X\x1f""nat\x1fPOMELO_VPN_NAT"));
	c = base(); c.access = VP_ACC_LAN; c.nlan = 1; snprintf(c.lan[0], 24, "192.168.1.0/24");
	CHECK(vp_ufw_block(&c, b, sizeof b) == 0 && strstr(b, "# BEGIN pomelo-vpn") && strstr(b, "# END pomelo-vpn") && strstr(b, "-s 10.8.0.0/24 ! -o tun+ -j MASQUERADE"));
	c = base(); CHECK(vp_ufw_block(&c, b, sizeof b) != 0);
}

static void t_parse(void)
{
	VpnConn cn[8];
	char *st = readf("fixtures/status-v3.txt");
	CHECK(st != NULL);
	int n = vp_parse_status_v3(st, cn, 8);
	CHECK(n == 2 && !strcmp(cn[0].name, "phone") && !strcmp(cn[0].virt, "10.8.0.2") && cn[0].rx == 48211377 && cn[1].tx == 9900122);
	free(st);
	CHECK(vp_parse_status_v3("", cn, 8) == 0 && vp_parse_status_v3("CLIENT_LIST\tonly\n", cn, 8) == 0 && vp_parse_status_v3("garbage\x01\x02", cn, 8) == 0 && vp_parse_status_v3(NULL, cn, 8) == 0);
	VpnClient cl[8];
	n = vp_parse_index("V\t300101000000Z\t\t01\tunknown\t/CN=server\nV\t300101000000Z\t\t02\tunknown\t/CN=phone\nR\t300101000000Z\t270101000000Z\t03\tunknown\t/CN=old\nV\t3001\t\t04\tunknown\t/CN=bad\\x\n", cl, 8);
	CHECK(n == 2 && cl[1].st == 'R' && !strcmp(cl[1].name, "old") && cl[1].revoked > 0 && cl[0].notafter == 1893456000);   /* server 不是合法客戶端名稱？它是保留名 → 略過；所以第一筆是 phone */
	CHECK(vp_parse_asn1_time("300101000000Z") == 1893456000 && vp_parse_asn1_time("20300101000000Z") == 1893456000 && vp_parse_asn1_time("nope") == 0 && vp_parse_asn1_time("301301000000Z") == 0);
	CHECK(vp_parse_openssl_date("notAfter=Jan  1 00:00:00 2030 GMT") == 1893456000 && vp_parse_openssl_date("x") == 0);
}

static void t_ts(void)
{
	static VpnTsState s;
	const char *files[] = { "fixtures/ts-running.json", "fixtures/ts-needslogin.json", "fixtures/ts-machineauth.json", "fixtures/ts-health.json" };
	for (int i = 0; i < 4; i++) {
		char *j = readf(files[i]);
		CHECK(j && vp_ts_parse_status(j, strlen(j), &s) == 0 && s.valid);
		if (i == 0) CHECK(!strcmp(s.backend, "Running") && !strcmp(s.ip4, "100.101.102.103") && s.npeers == 4 && s.peers[0].direct != s.peers[1].direct && !strcmp(s.self_dns, "pomelo-box.tail1234.ts.net") && s.nroutes == 1 && s.nhealth == 0);
		if (i == 0) { int ex = 0, off = 0; for (int k = 0; k < s.npeers; k++) { ex += s.peers[k].exit_active; off += !s.peers[k].online; } CHECK(ex == 1 && off == 1 && !strcmp(s.exit_name, "vps-tokyo")); }
		if (i == 1) CHECK(!strcmp(s.backend, "NeedsLogin") && !strncmp(s.authurl, "https://login.tailscale.com/", 28) && s.npeers == 0);
		if (i == 2) CHECK(!strcmp(s.backend, "NeedsMachineAuth"));
		if (i == 3) CHECK(s.nhealth == 2);
		free(j);
	}
	CHECK(vp_ts_parse_status("{}", 2, &s) == 0 && s.valid && s.npeers == 0 && !s.backend[0]);            /* 欄位全缺 */
	{ const char *u = "{\"BackendState\":\"Running\",\"Unknown\":{\"x\":[1,2,{\"y\":null}]}}"; CHECK(vp_ts_parse_status(u, strlen(u), &s) == 0 && !strcmp(s.backend, "Running")); }   /* 未知欄位 */
	CHECK(vp_ts_parse_status("{\"BackendState\":", 16, &s) != 0 && !s.valid);                               /* 截斷 */
	CHECK(vp_ts_parse_status("[1,2]", 5, &s) != 0 && vp_ts_parse_status("", 0, &s) != 0 && vp_ts_parse_status("nul", 3, &s) != 0);
	{ const char *u = "{\"AuthURL\":\"javascript:alert(1)\",\"BackendState\":\"NeedsLogin\"}"; CHECK(vp_ts_parse_status(u, strlen(u), &s) == 0 && !s.authurl[0]); }   /* 不是 https 的登入網址丟掉 */
	/* 深度炸彈與超大輸出 */
	size_t big = 3 * 1024 * 1024; char *deep = malloc(big);
	memset(deep, '[', 100000); memset(deep + 100000, ']', 100000); deep[200000] = 0;
	CHECK(vp_ts_parse_status(deep, 200000, &s) != 0);
	memset(deep, 'x', big - 1); deep[big - 1] = 0;
	CHECK(vp_ts_parse_status(deep, big - 1, &s) != 0);
	size_t huge = 5u * 1024 * 1024; char *h = malloc(huge); memset(h, ' ', huge); memcpy(h, "{}", 2);
	CHECK(vp_ts_parse_status(h, huge, &s) != 0);   /* 超過 4 MB 上限 */
	free(h); free(deep);
	/* 很多對等裝置：只收前 64 個 */
	char *many = malloc(400000), *p = many; p += sprintf(p, "{\"BackendState\":\"Running\",\"Peer\":{");
	for (int i = 0; i < 500; i++) p += sprintf(p, "%s\"k%d\":{\"HostName\":\"h%d\",\"Online\":true,\"TailscaleIPs\":[\"100.64.0.%d\"]}", i ? "," : "", i, i, i % 250);
	p += sprintf(p, "}}");
	CHECK(vp_ts_parse_status(many, (size_t)(p - many), &s) == 0 && s.npeers == 64);
	free(many);
	/* 字串裡的跳脫與 Unicode */
	{ const char *u = "{\"Self\":{\"HostName\":\"a\\u00e9\\n\\\"b\"},\"BackendState\":\"Running\"}"; CHECK(vp_ts_parse_status(u, strlen(u), &s) == 0 && strstr(s.self_name, "\xc3\xa9")); }
	VpnNetcheck nc; char *t = readf("fixtures/ts-netcheck.txt");
	CHECK(t && vp_ts_parse_netcheck(t, &nc) == 0 && nc.udp && nc.ipv4 && !nc.ipv6 && !strcmp(nc.nearest, "Tokyo") && nc.nearest_ms == 36);
	free(t);
	CHECK(vp_ts_parse_netcheck("nonsense", &nc) != 0 && vp_ts_parse_netcheck(NULL, &nc) != 0);
	/* 命令列：argv 陣列，不經 shell */
	VpnTsOpt o; memset(&o, 0, sizeof o);
	char *av[24]; static char store[24][300];
	o.accept_dns = 1; o.reset = 1; snprintf(o.hostname, sizeof o.hostname, "my-box"); o.nroutes = 1; snprintf(o.routes[0], 24, "192.168.1.0/24"); o.exit_node = 1;
	int n = vp_ts_up_argv(&o, 1, av, 24, store, 24);
	CHECK(n > 5 && !strcmp(av[0], "tailscale") && !strcmp(av[1], "up") && !av[n]);
	int has_key = 0, has_route = 0, has_exit = 0, has_ssh_false = 0;
	for (int i = 0; i < n; i++) { if (!strcmp(av[i], "--auth-key=file:/dev/stdin")) has_key = 1; if (!strcmp(av[i], "--advertise-routes=192.168.1.0/24")) has_route = 1; if (!strcmp(av[i], "--advertise-exit-node")) has_exit = 1; if (!strcmp(av[i], "--ssh=false")) has_ssh_false = 1; CHECK(!strstr(av[i], "tskey")); }
	CHECK(has_key && has_route && has_exit && has_ssh_false);
	o.exit_use[0] = 'a'; CHECK(vp_ts_up_argv(&o, 0, av, 24, store, 24) < 0);   /* 不能同時當出口又用出口 */
	memset(&o, 0, sizeof o); snprintf(o.hostname, sizeof o.hostname, "Bad Name"); CHECK(vp_ts_up_argv(&o, 0, av, 24, store, 24) < 0);
	memset(&o, 0, sizeof o); snprintf(o.login_server, sizeof o.login_server, "http://x.com"); CHECK(vp_ts_up_argv(&o, 0, av, 24, store, 24) < 0);
	memset(&o, 0, sizeof o); snprintf(o.login_server, sizeof o.login_server, "https://hs.example.com"); n = vp_ts_up_argv(&o, 0, av, 24, store, 24); CHECK(n > 0);
	{ int f = 0; for (int i = 0; i < n; i++) if (!strcmp(av[i], "--login-server=https://hs.example.com")) f = 1; CHECK(f); }
	memset(&o, 0, sizeof o); o.nroutes = 1; snprintf(o.routes[0], 24, "8.8.8.0/24"); CHECK(vp_ts_up_argv(&o, 0, av, 24, store, 24) < 0);   /* 公網網段不收 */
	memset(&o, 0, sizeof o); o.nroutes = 1; snprintf(o.routes[0], 24, "192.168.1.0/24;x"); CHECK(vp_ts_up_argv(&o, 0, av, 24, store, 24) < 0);
}

static void t_authkey(void)
{
	/* auth key：只經標準輸入交給（假的）tailscale；命令列、輸出檔、日誌都不能出現 */
	const char *td = getenv("VPN_TMP") ? getenv("VPN_TMP") : "/tmp";
	char out[300], script[400], cmd[800];
	snprintf(out, sizeof out, "%s/fake-out-%d", td, (int)getpid());
	snprintf(cmd, sizeof cmd, "mkdir -p %s", out);
	if (system(cmd)) {}
	snprintf(script, sizeof script, "%s/fixtures/fake-tailscale.sh", dir);
	setenv("FAKE_OUT", out, 1);
	VpnTsOpt o; memset(&o, 0, sizeof o); o.reset = 1; o.accept_dns = 1;
	char *av[24]; static char store[24][300];
	int n = vp_ts_up_argv(&o, 1, av, 24, store, 24);
	CHECK(n > 0);
	av[0] = script;   /* 用假的 tailscale 取代命令名稱 */
	const char *key = "tskey-auth-kAbCdEfGh123456-SECRETSECRETSECRET99\n";
	char *o2 = NULL;
	CHECK(vp_run(av, key, NULL, &o2, 4096, 10) == 0 && o2 && strstr(o2, "Success"));
	char p[500], *t;
	snprintf(p, sizeof p, "%s/argv", out); t = vp_read_file(p, 4096, NULL);
	CHECK(t && !strstr(t, "tskey") && !strstr(t, "SECRET") && strstr(t, "--auth-key=file:/dev/stdin")); free(t);
	snprintf(p, sizeof p, "%s/stdin", out); t = vp_read_file(p, 4096, NULL);
	CHECK(t && strstr(t, "SECRETSECRETSECRET99")); free(t);
	CHECK(!strstr(o2, "SECRET")); free(o2);
	snprintf(cmd, sizeof cmd, "grep -rq SECRETSECRET %s/argv; test $? -eq 1", out);
	CHECK(system(cmd) == 0);
	snprintf(cmd, sizeof cmd, "rm -rf %s", out);
	if (system(cmd)) {}
}
static void t_repo(void)
{
	const VpnTsRepo *r = vp_ts_repo("ubuntu", "24.04", "noble");
	CHECK(r && r->apt && !strcmp(r->key_url, "https://pkgs.tailscale.com/stable/ubuntu/noble.noarmor.gpg"));
	CHECK(vp_ts_repo("ubuntu", "26.04", "resolute") && vp_ts_repo("debian", "13", "trixie") && vp_ts_repo("fedora", "44", "") && vp_ts_repo("rocky", "9.8", "") && !vp_ts_repo("ubuntu", "22.04", "jammy") && !vp_ts_repo("arch", "", "") && !vp_ts_repo("rocky", "8.9", ""));
	char kp[200], lp[200], body[1024];
	CHECK(vp_ts_repo_files(r, kp, sizeof kp, lp, sizeof lp, body, sizeof body) == 0);
	CHECK(!strcmp(kp, "/usr/share/keyrings/tailscale-archive-keyring.gpg") && !strcmp(lp, "/etc/apt/sources.list.d/tailscale.list"));
	CHECK(!strcmp(body, "# Tailscale packages for noble\ndeb [signed-by=/usr/share/keyrings/tailscale-archive-keyring.gpg] https://pkgs.tailscale.com/stable/ubuntu noble main\n"));
	r = vp_ts_repo("rocky", "9.8", "");
	vp_ts_repo_files(r, kp, sizeof kp, lp, sizeof lp, body, sizeof body);
	CHECK(!strcmp(lp, "/etc/yum.repos.d/tailscale.repo") && strstr(body, "gpgcheck=1") && strstr(body, "repo_gpgcheck=1") && strstr(body, "baseurl=https://pkgs.tailscale.com/stable/centos/9/$basearch") && !strstr(body, "gpgcheck=0"));
	for (const char *id[] = { "ubuntu-noble", "ubuntu-resolute", "debian-trixie", "fedora", "el9" }, *const *q = id; q < id + 5; q++) { const VpnTsRepo *x = vp_ts_repo_by_id(*q); CHECK(x && !strncmp(x->key_url, "https://", 8) && !strcmp(x->fpr, "2596A99EAAB33821893C0A79458CA832957F5868")); }
	/* 指紋核對 */
	char fp[48];
	CHECK(vp_fpr_norm("2596 a99e aab3 3821 893c  0a79 458c a832 957f 5868", fp, sizeof fp) == 0 && !strcmp(fp, "2596A99EAAB33821893C0A79458CA832957F5868"));
	CHECK(vp_fpr_norm("2596A99E", fp, sizeof fp) != 0 && vp_fpr_norm("ZZ96A99EAAB33821893C0A79458CA832957F5868", fp, sizeof fp) != 0);
	char fprs[4][48];
	const char *colons = "pub:-:4096:1:458CA832957F5868:1582602680:::-:::scESC::::::23::0:\nfpr:::::::::2596A99EAAB33821893C0A79458CA832957F5868:\nuid:-::::1582602680::0683::Tailscale Inc.::::::::::0:\nsub:-:4096:1:AAAA:1:::::e::::::23:\nfpr:::::::::2F625B3A774B946822EDDBEEB1547A3DDAAF03C6:\n";
	CHECK(vp_fpr_from_colons(colons, fprs, 4) == 1 && !strcmp(fprs[0], "2596A99EAAB33821893C0A79458CA832957F5868"));
	/* 指紋不符：測試金鑰的指紋不是官方的 → 比對失敗（admin 會拒絕） */
	const char *other = "pub:-:4096:1:1:1:::-:::scESC::::::23::0:\nfpr:::::::::0000000000000000000000000000000000000000:\n";
	CHECK(vp_fpr_from_colons(other, fprs, 4) == 1 && strcmp(fprs[0], "2596A99EAAB33821893C0A79458CA832957F5868") != 0);
	CHECK(vp_fpr_from_colons("garbage", fprs, 4) == 0);
}

/* ---- 模糊測試：隨機字串丟進驗證與產生器 */
static unsigned long long rs = 88172645463325252ULL;
static unsigned rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (unsigned)(rs >> 11); }
static void rstr(char *o, size_t n)
{
	static const char *pool[] = { "\n", ";", "\"", "'", "`", "$(", ")", "../", "..", "\\", "|", "&", " ", "\t", "\r", "%s", "%n", "\xe4\xb8\xad", "\xff", "\xc0\x80", "10.8.0.0/24", "192.168.1.0/24", "1.1.1.1", "a", "B", "9", "-", "_", ".", ":", "/", "push ", "route ", "\x01", "#" };
	size_t l = 0, k = rnd() % 8;
	for (size_t i = 0; i < k; i++) { const char *p = pool[rnd() % LEN_(pool)]; size_t pl = strlen(p); if (l + pl + 1 < n) { memcpy(o + l, p, pl); l += pl; } }
	if (rnd() % 20 == 0) { size_t extra = 300 + rnd() % 300; for (size_t i = 0; i < extra && l + 2 < n; i++) o[l++] = 'a'; }
	o[l] = 0;
}
static int known_line(const char *l)
{
	static const char *const kw[] = { "#", "port ", "proto ", "dev ", "topology ", "server ", "ca ", "cert ", "key ", "dh ", "ecdh-curve ", "tls-crypt ", "crl-verify ", "tls-version-min ", "remote-cert-tls ", "verify-client-cert ", "tls-cipher ", "data-ciphers", "auth ", "reneg-sec ", "keepalive ", "explicit-exit-notify ", "client-to-client", "push \"route ", "push \"redirect-gateway", "push \"dhcp-option DNS ", "user ", "group ", "persist-key", "persist-tun", "status ", "status-version ", "management ", "management-client-user ", "verb ", "mute " };
	for (size_t i = 0; i < LEN_(kw); i++) if (!strncmp(l, kw[i], strlen(kw[i]))) return 1;
	return 0;
}
static void t_fuzz(void)
{
	int accepted = 0, rejected = 0;
	char out[8192];
	for (int it = 0; it < 12000; it++) {
		VpnCfg c; vp_cfg_defaults(&c);
		if (rnd() % 4 == 0) rstr(c.host, sizeof c.host); else snprintf(c.host, sizeof c.host, "vpn.example.com");
		c.port = rnd() % 8 == 0 ? (int)(rnd() % 70000) - 100 : 1194;
		c.tcp = rnd() % 2;
		if (rnd() % 6 == 0) rstr(c.subnet, sizeof c.subnet);
		c.access = rnd() % 8 ? (int)(rnd() % 3) : (int)(rnd() % 5) - 1;
		c.nlan = rnd() % 4 ? (int)(rnd() % 3) : (int)(rnd() % 7) - 1; for (int i = 0; i < 4; i++) { if (rnd() % 8 == 0) rstr(c.lan[i], sizeof c.lan[0]); else snprintf(c.lan[i], 24, "192.168.%u.0/24", rnd() % 4); }
		c.ndns = rnd() % 4 ? (int)(rnd() % 3) : (int)(rnd() % 5) - 1; for (int i = 0; i < 2; i++) { if (rnd() % 8 == 0) rstr(c.dns[i], sizeof c.dns[0]); else snprintf(c.dns[i], 20, "1.1.1.1"); }
		c.level = rnd() % 8 ? (int)(rnd() % 2) : (int)(rnd() % 4) - 1; c.curve = rnd() % 8 ? (int)(rnd() % 2) : (int)(rnd() % 4) - 1; c.c2c = rnd() % 8 ? (int)(rnd() % 2) : (int)(rnd() % 4) - 1;
		if (rnd() % 16 == 0) rstr(c.user, sizeof c.user);
		int r = vp_server_conf(&c, out, sizeof out);
		if (r != 0) { rejected++; continue; }
		accepted++;
		/* 產生的檔案：每一行都是已知指令；沒有多餘的換行注入；host 不含危險字元 */
		for (char *save = NULL, *cp = strdup(out), *l = strtok_r(cp, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) { if (!known_line(l)) { fails++; fprintf(stderr, "未知的行：%s\n", l); } if (strchr(l, '\r') || strchr(l, 0x3b)) { fails++; fprintf(stderr, "危險字元：%s\n", l); } }
	}
	CHECK(accepted > 100 && rejected > 1000);
	/* 其他驗證器的模糊測試：不當機、輸出一致 */
	int n_ok = 0;
	for (int it = 0; it < 12000; it++) {
		char s[700]; rstr(s, sizeof s);
		char nm[24];
		int a = vp_valid_name(s), b = vp_valid_host(s), c = vp_valid_vpn_subnet(s, nm, sizeof nm), d = vp_valid_authkey(s), e = vp_valid_https_url(s), f = vp_valid_tsname(s);
		if (a) { CHECK(!strpbrk(s, "\n/;\"'`$ \\|&")); n_ok++; }
		if (b) CHECK(!strpbrk(s, "\n;\"'`$ \\|&"));
		if (c) CHECK(!strpbrk(nm, "\n;\"'"));
		if (e) CHECK(!strpbrk(s, "\n\"' \;`$"));
		(void)d; (void)f;
		VpnConn cn[4]; VpnClient cl[4]; VpnTsState *st = calloc(1, sizeof *st);
		vp_parse_status_v3(s, cn, 4); vp_parse_index(s, cl, 4); vp_ts_parse_status(s, strlen(s), st); free(st);
	}
	fprintf(stderr, "模糊測試：設定 24000 筆（接受 %d、拒絕 %d）、驗證器 12000 筆\n", accepted, rejected);
}

static void t_util(void)
{
	char *o = NULL;
	char *a[] = { "sh", "-c", "cat; echo err >&2", NULL };
	CHECK(vp_run(a, "hello\n", NULL, &o, 1000, 5) == 0 && o && strstr(o, "hello") && strstr(o, "err")); free(o);
	char *b[] = { "sh", "-c", "echo $POMELO_X", NULL }; const char *env[] = { "POMELO_X=val", NULL };
	CHECK(vp_run(b, NULL, env, &o, 1000, 5) == 0 && !strncmp(o, "val", 3)); free(o);
	char *c[] = { "sleep", "5", NULL };
	CHECK(vp_run(c, NULL, NULL, &o, 1000, 1) == -2); free(o);
	char *d[] = { "sh", "-c", "yes | head -c 5000000", NULL };
	CHECK(vp_run(d, NULL, NULL, &o, 4096, 10) == 0 && strlen(o) <= 4096); free(o);
	char *e[] = { "/nonexistent-cmd", NULL };
	CHECK(vp_run(e, NULL, NULL, &o, 1000, 5) == 127); free(o);
	/* 原子寫入：權限與不跟隨符號連結 */
	char tmp[300], link[300]; const char *td = getenv("VPN_TMP") ? getenv("VPN_TMP") : "/tmp";
	snprintf(tmp, sizeof tmp, "%s/vp-test-%d", td, (int)getpid()); snprintf(link, sizeof link, "%s.lnk", tmp);
	CHECK(vp_write_atomic(tmp, "secret", 6, 0600) == 0);
	unsigned m; vp_file_mode(tmp, &m, NULL); CHECK(m == 0600);
	char *r = vp_read_file(tmp, 100, NULL); CHECK(r && !strcmp(r, "secret")); free(r);
	CHECK(symlink(tmp, link) == 0 && vp_read_file(link, 100, NULL) == NULL);   /* 讀取不跟隨符號連結 */
	unlink(link); unlink(tmp);
	CHECK(vp_save_private(tmp, "a", 0) == 0 && vp_save_private(tmp, "b", 0) == -2 && vp_save_private(tmp, "c", 1) == 0);
	vp_file_mode(tmp, &m, NULL); CHECK(m == 0600);
	if (symlink("/etc/hostname", link)) {}
	CHECK(vp_save_private(link, "x", 1) != 0);   /* 不跟隨符號連結 */
	unlink(link); unlink(tmp);
}
int main(void)
{
	dir = getenv("VPN_TEST_DIR") ? getenv("VPN_TEST_DIR") : "test";
	t_valid(); t_gen(); t_parse(); t_ts(); t_authkey(); t_repo(); t_util(); t_fuzz();
	printf("%d 項檢查，%d 項失敗\n", checks, fails);
	return fails ? 1 : 0;
}
