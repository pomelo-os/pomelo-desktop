/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test-fw.c — 核心單元測試：解析器往返、驗證與注入、差異、建議（含不誤報）、防護產生、日誌解析、預檢 */
#include "../fw.h"
#include <assert.h>
#include <dirent.h>
#include <unistd.h>

static int fails, total;
#define CHECK(c) do { total++; if (!(c)) { fails++; printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define SECTION(n) printf("== %s\n", n)

static FwRule P(const char *line) { FwRule r; int rc = fw_parse_rule(line, &r); (void)rc; return r; }
/* 往返：解析 → 產生 → 再解析，結構欄位要完全相同 */
static int roundtrip(const char *line)
{
	FwRule a = P(line);
	if (!a.structured) { fw_rule_free(&a); return -1; }
	char sp[700], l2[800], err[100];
	if (fw_rule_spec(&a.r, sp, sizeof sp, err, sizeof err)) { fw_rule_free(&a); return 0; }
	snprintf(l2, sizeof l2, "-A %s %s", a.chain, sp);
	FwRule b = P(l2);
	int ok = b.structured && !memcmp(&a.r, &b.r, sizeof a.r) && !strcmp(a.chain, b.chain);
	fw_rule_free(&a); fw_rule_free(&b);
	return ok;
}
static char *slurp(const char *p) { return fw_slurp(p, 8 << 20, NULL); }

static void t_parse(void)
{
	SECTION("解析與往返");
	static const char *const good[] = {
		"-A INPUT -i lo -j ACCEPT",
		"-A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT",
		"-A INPUT -p tcp -m tcp --dport 22 -j ACCEPT",
		"-A INPUT -s 192.168.1.0/24 -p tcp -m tcp --dport 22 -m comment --comment \"ssh from lan\" -j ACCEPT",
		"-A INPUT -p tcp -m multiport --dports 80,443 -j ACCEPT",
		"-A INPUT -p icmp -m icmp --icmp-type 8 -m limit --limit 5/sec --limit-burst 10 -j ACCEPT",
		"-A INPUT ! -s 10.0.0.0/8 -p udp -m udp --dport 53 -j DROP",
		"-A INPUT -p tcp -m tcp --tcp-flags FIN,SYN,RST,PSH,ACK,URG NONE -j DROP",
		"-A INPUT -p tcp -m tcp --syn -j REJECT --reject-with tcp-reset",
		"-A INPUT -m state --state NEW -j LOG --log-prefix \"NEW \" --log-level 4",
		"-A INPUT -m set --match-set pomelo_ban4 src -j DROP",
		"-A FORWARD -i br0 -o eth0 -j ACCEPT",
		"-A INPUT -s 2001:db8::/32 -p ipv6-icmp -j ACCEPT",
		"-A OUTPUT -d 1.1.1.1/32 -p tcp -m tcp --dport 443 -j ACCEPT",
		"-A INPUT -j DOCKER-USER",
	};
	for (size_t i = 0; i < LEN_(good); i++) { int r = roundtrip(good[i]); CHECK(r == 1); if (r != 1) printf("    %s -> %d\n", good[i], r); }
	static const char *const raw[] = {
		"-A INPUT -p tcp -m string --string \"abc\" --algo bm -j DROP",
		"-A POSTROUTING -s 172.17.0.0/16 ! -o docker0 -j MASQUERADE",
		"-A PREROUTING -p tcp -m tcp --dport 80 -j DNAT --to-destination 10.0.0.5:8080",
		"-A INPUT -m mac --mac-source 00:11:22:33:44:55 -j ACCEPT",
		"-A INPUT -f -j DROP",
		"-A INPUT -p tcp -m tcp --dport 22 -m recent --update --seconds 60 -j DROP",
		"-A INPUT -p tcp -m tcp --dport 22 -m tcp --dport 23 -j ACCEPT",
		"-A INPUT -s example.com -j DROP",
		"-A INPUT -s 10.0.0.1 -s 10.0.0.2 -j DROP",
		"-A INPUT -p 47 -j ACCEPT",
		"-A INPUT -m comment --comment \"a\\\"b\" -j ACCEPT",
		"-A INPUT -g FOO",
		"-A INPUT -p tcp --dport",
		"-A INPUT -m hashlimit --hashlimit-above 5/sec -j DROP",
	};
	for (size_t i = 0; i < LEN_(raw); i++) { FwRule r = P(raw[i]); CHECK(r.structured == 0); if (r.structured) printf("    誤判為結構化：%s\n", raw[i]); CHECK(r.line && !strcmp(r.line, raw[i])); fw_rule_free(&r); }
	/* 往返：欄位值 */
	FwRule r = P("-A INPUT -s 192.168.1.0/24 -p tcp -m tcp --dport 22 -m comment --comment \"ssh from lan\" -j ACCEPT");
	CHECK(!strcmp(r.r.src, "192.168.1.0/24") && !strcmp(r.r.proto, "tcp") && !strcmp(r.r.dports, "22") && !strcmp(r.r.comment, "ssh from lan") && !strcmp(r.r.target, "ACCEPT"));
	char ex[300]; fw_rule_explain(&r, ex, sizeof ex); printf("    說明：%s\n", ex);
	CHECK(strstr(ex, "允許") && strstr(ex, "192.168.1.0/24") && strstr(ex, "22") && strstr(ex, "SSH"));
	fw_rule_free(&r);
}
static void t_snap(void)
{
	SECTION("快照解析（真實輸出樣本）");
	DIR *d = opendir("test/fixtures");
	if (!d) d = opendir("fixtures");
	const char *dir = opendir("test/fixtures") ? "test/fixtures" : "fixtures";
	struct dirent *de;
	int nfix = 0;
	while (d && (de = readdir(d))) {
		size_t l = strlen(de->d_name);
		if (l < 6 || strcmp(de->d_name + l - 5, ".save")) continue;
		char p[300]; snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
		char *t = slurp(p);
		if (!t) continue;
		FwSnap s; memset(&s, 0, sizeof s);
		int v6 = strstr(de->d_name, "v6") != NULL;
		fw_snap_parse(&s, t, v6);
		int st = 0, un = 0, rt_bad = 0;
		for (int i = 0; i < s.nr; i++) {
			if (s.r[i].structured) { st++; int r = roundtrip(s.r[i].line); if (r != 1) { rt_bad++; printf("    往返失敗：%s\n", s.r[i].line); } } else un++;
		}
		printf("  %-28s 鏈 %3d 規則 %3d（結構化 %d、唯讀 %d、略過行 %d）\n", de->d_name, s.nc, s.nr, st, un, s.nlines_bad);
		CHECK(s.nr > 0 && rt_bad == 0 && s.nlines_bad == 0);
		/* 未改動的快照：用原文寫回的文字，逐條與原規則相同 */
		FwEditSet es; memset(&es, 0, sizeof es);
		for (int i = 0; i < s.nc; i++) if (s.c[i].nrules) fw_edit_chain(&es, &s, &s.c[i]);
		Sb df; sb_init(&df);
		CHECK(fw_edit_diff(&es, &s, &df) == 0);
		sb_free(&df); fw_edit_free(&es);
		fw_snap_free(&s); free(t); nfix++;
	}
	if (d) closedir(d);
	CHECK(nfix >= 3);
}
static void t_validate(void)
{
	SECTION("輸入驗證與注入防護");
	char o[200];
	CHECK(fw_valid_port_spec("22", o, sizeof o, 1, NULL) == 0 && !strcmp(o, "22"));
	CHECK(fw_valid_port_spec("ssh,http,8000-8100", o, sizeof o, 1, NULL) == 0 && !strcmp(o, "22,80,8000:8100"));
	CHECK(fw_valid_port_spec("0", o, sizeof o, 1, NULL) < 0);
	CHECK(fw_valid_port_spec("65536", o, sizeof o, 1, NULL) < 0);
	CHECK(fw_valid_port_spec("80;reboot", o, sizeof o, 1, NULL) < 0);
	CHECK(fw_valid_port_spec("80\n-j ACCEPT", o, sizeof o, 1, NULL) < 0);
	CHECK(fw_valid_port_spec("100-50", o, sizeof o, 1, NULL) < 0);
	CHECK(fw_valid_port_spec("ssh", o, sizeof o, 0, NULL) < 0);
	CHECK(fw_valid_addr_list("10.0.0.1, 192.168.0.0/16", 0, o, sizeof o) == 0 && !strcmp(o, "10.0.0.1,192.168.0.0/16"));
	CHECK(fw_valid_addr_list("010.0.0.1", 0, o, sizeof o) < 0);
	CHECK(fw_valid_addr_list("1.2.3.4/33", 0, o, sizeof o) < 0);
	CHECK(fw_valid_addr_list("1.2.3.4; rm -rf /", 0, o, sizeof o) < 0);
	CHECK(fw_valid_addr_list("evil.example.com", 0, o, sizeof o) < 0);
	CHECK(fw_valid_addr_list("2001:db8::1/64", 1, o, sizeof o) == 0);
	CHECK(fw_valid_addr_list("2001:db8::1", 0, o, sizeof o) < 0);
	CHECK(fw_valid_addr_list("::ffff:1.2.3.4", 1, o, sizeof o) == 0);
	CHECK(fw_valid_iface("eth0") && fw_valid_iface("br-1a2b") && fw_valid_iface("veth+") && !fw_valid_iface("eth0;x") && !fw_valid_iface("a b") && !fw_valid_iface("verylonginterfacename0"));
	CHECK(fw_valid_comment("allow ssh") && fw_valid_comment("允許 SSH") && !fw_valid_comment("a\"b") && !fw_valid_comment("a\nb") && !fw_valid_comment("a\\b") && !fw_valid_comment("a;b") && !fw_valid_comment("$(id)") && !fw_valid_comment("`id`"));
	char lg[300]; memset(lg, 'a', 299); lg[299] = 0; CHECK(!fw_valid_comment(lg));
	CHECK(fw_valid_chain_name("INPUT") && fw_valid_chain_name("DOCKER-USER") && !fw_valid_chain_name("IN PUT") && !fw_valid_chain_name("") && !fw_valid_chain_name("A;B"));
	/* 規則欄位注入 */
	FwR r; memset(&r, 0, sizeof r);
	fw_cpy(r.target, sizeof r.target, "ACCEPT"); fw_cpy(r.proto, sizeof r.proto, "tcp"); fw_cpy(r.dports, sizeof r.dports, "22");
	char sp[600], err[100];
	CHECK(fw_rule_spec(&r, sp, sizeof sp, err, sizeof err) == 0);
	const char *evil[] = { "22 -j ACCEPT", "22\n-A INPUT -j ACCEPT", "22,80;", "$(id)", "22`id`", "-1", "22 23" };
	for (size_t i = 0; i < LEN_(evil); i++) { FwR e = r; fw_cpy(e.dports, sizeof e.dports, evil[i]); CHECK(fw_rule_spec(&e, sp, sizeof sp, err, sizeof err) != 0); }
	{ FwR e = r; fw_cpy(e.comment, sizeof e.comment, "x\" -j ACCEPT -m comment --comment \"y"); CHECK(fw_rule_spec(&e, sp, sizeof sp, err, sizeof err) != 0); }
	{ FwR e = r; fw_cpy(e.src, sizeof e.src, "1.2.3.4 -j ACCEPT"); CHECK(fw_rule_spec(&e, sp, sizeof sp, err, sizeof err) != 0); }
	{ FwR e = r; fw_cpy(e.iif, sizeof e.iif, "lo -j ACCEPT"); CHECK(fw_rule_spec(&e, sp, sizeof sp, err, sizeof err) != 0); }
	{ FwR e = r; fw_cpy(e.target, sizeof e.target, "ACCEPT; reboot"); CHECK(fw_rule_spec(&e, sp, sizeof sp, err, sizeof err) != 0); }
	{ FwR e = r; fw_cpy(e.target, sizeof e.target, "MASQUERADE"); CHECK(fw_rule_spec(&e, sp, sizeof sp, err, sizeof err) != 0); }
	{ FwR e = r; fw_cpy(e.proto, sizeof e.proto, "icmp"); CHECK(fw_rule_spec(&e, sp, sizeof sp, err, sizeof err) != 0); }   /* 指定埠但協定不是 tcp/udp */
	{ FwR e = r; fw_cpy(e.limit, sizeof e.limit, "5/sec;x"); CHECK(fw_rule_spec(&e, sp, sizeof sp, err, sizeof err) != 0); }
	{ FwR e = r; fw_cpy(e.setname, sizeof e.setname, "a b"); CHECK(fw_rule_spec(&e, sp, sizeof sp, err, sizeof err) != 0); }
	{ FwR e = r; fw_cpy(e.comment, sizeof e.comment, "UTF8 備註 OK"); CHECK(fw_rule_spec(&e, sp, sizeof sp, err, sizeof err) == 0); CHECK(strstr(sp, "--comment \"UTF8 備註 OK\"") != NULL); }
	/* 模糊測試：隨機組合不能崩潰；只要被判定為結構化，就必須能往返 */
	srand(12345);
	const char *pieces[] = { "-A", "INPUT", "-p", "tcp", "udp", "icmp", "-s", "-d", "1.2.3.4", "10.0.0.0/8", "::1", "!", "-m", "multiport", "conntrack", "--dport", "--dports", "22", "80,443", "--ctstate", "NEW", "-j", "ACCEPT", "DROP", "REJECT", "--comment", "\"x y\"", "--tcp-flags", "SYN", "ALL", "-i", "lo", "--limit", "5/sec", "\"", "\\", "-f", "--syn", "--match-set", "a", "src", "-m", "set", "comment", "limit", "tcp", "state", "--state", "ESTABLISHED" };
	int bad = 0, structured = 0;
	for (int it = 0; it < 60000; it++) {
		char line[400] = "-A INPUT";
		int n = rand() % 12;
		for (int k = 0; k < n; k++) { strcat(line, " "); strcat(line, pieces[rand() % LEN_(pieces)]); }
		FwRule a = P(line);
		if (a.structured) { structured++; int rt = roundtrip(line); if (rt != 1) { bad++; if (bad < 5) printf("    模糊測試往返失敗：%s\n", line); } }
		fw_rule_free(&a);
	}
	printf("  模糊測試 60000 行：結構化 %d，往返失敗 %d\n", structured, bad);
	CHECK(bad == 0);
	/* 隨機位元組 */
	for (int it = 0; it < 20000; it++) {
		char line[200]; int n = rand() % 150;
		for (int k = 0; k < n; k++) line[k] = (char)(1 + rand() % 254);
		line[n] = 0;
		FwRule a = P(line); fw_rule_free(&a);
		char o2[200]; fw_valid_addr_list(line, 0, o2, sizeof o2); fw_valid_port_spec(line, o2, sizeof o2, 1, NULL);
	}
	CHECK(1);
}
static void t_edit(void)
{
	SECTION("編輯、差異、寫回文字");
	const char *save = "*filter\n:INPUT ACCEPT [10:900]\n:FORWARD ACCEPT [0:0]\n:OUTPUT ACCEPT [0:0]\n:DOCKER-USER - [0:0]\n"
		"[5:300] -A INPUT -i lo -j ACCEPT\n[4:200] -A INPUT -p tcp -m tcp --dport 22 -j ACCEPT\n[1:60] -A INPUT -p tcp -m string --string x --algo bm -j DROP\n[0:0] -A DOCKER-USER -j RETURN\nCOMMIT\n";
	FwSnap s; memset(&s, 0, sizeof s);
	fw_snap_parse(&s, save, 0);
	FwChain *c = fw_snap_chain(&s, 0, "filter", "INPUT");
	CHECK(c && c->nrules == 3 && c->pkts == 10 && !c->builtin == 0);
	FwEditSet es; memset(&es, 0, sizeof es);
	FwChainEdit *e = fw_edit_chain(&es, &s, c);
	CHECK(fw_edit_insert(e, 1, "-A INPUT -p tcp -m tcp --dport 80 -j ACCEPT") == 0);
	CHECK(fw_edit_insert(e, 1, "-A FORWARD -j ACCEPT") != 0);          /* 別的鏈的規則進不來 */
	CHECK(fw_edit_insert(e, 1, "-A INPUT -j ACCEPT\n-A INPUT -j DROP") != 0);
	CHECK(fw_edit_move(e, 3, 0) == 0 && strstr(e->lines[0], "string"));
	CHECK(fw_edit_delete(e, 3) == 0 && e->n == 3);
	Sb d; sb_init(&d);
	int n = fw_edit_diff(&es, &s, &d);
	printf("%s", d.p);
	CHECK(n >= 2 && strstr(d.p, "+ -A INPUT -p tcp -m tcp --dport 80") && strstr(d.p, "- -A INPUT -p tcp -m tcp --dport 22"));
	Sb t; sb_init(&t);
	CHECK(fw_edit_restore_text(&es, 0, &t) == 1);
	CHECK(strstr(t.p, "*filter\n-F INPUT\n") && strstr(t.p, "COMMIT") && !strstr(t.p, "DOCKER-USER") && !strstr(t.p, "FORWARD"));
	CHECK(strstr(t.p, "[5:300] -A INPUT -i lo -j ACCEPT"));            /* 計數保留 */
	CHECK(!strstr(t.p, ":INPUT"));                                       /* 政策沒改就不動 */
	strcpy(e->policy, "DROP");
	sb_free(&t); sb_init(&t); fw_edit_restore_text(&es, 0, &t);
	CHECK(strstr(t.p, ":INPUT DROP [0:0]\n-F INPUT"));
	sb_free(&t); sb_free(&d); fw_edit_free(&es);
	/* 雜湊：規則改變就不同 */
	FwSnap s2; memset(&s2, 0, sizeof s2);
	char save2[1000]; snprintf(save2, sizeof save2, "%s", save);
	char *p22 = strstr(save2, "--dport 22"); p22[10] = '3'; p22[9] = '2';
	fw_snap_parse(&s2, save2, 0);
	CHECK(fw_snap_chain(&s2, 0, "filter", "INPUT")->hash == fw_snap_chain(&s2, 0, "filter", "INPUT")->hash);
	CHECK(fw_snap_chain(&s2, 0, "filter", "INPUT")->hash != c->hash);
	fw_snap_free(&s); fw_snap_free(&s2);
}
static void t_advise(void)
{
	SECTION("風險建議（含不誤報）");
	FwCtx ctx = { "192.168.1.50", "192.168.1.0/24", "192.168.1.1", "192.168.1.1", 1790000000L, 0 };
	FwAdvice a[8];
	struct { const char *line; const char *id; } risky[] = {
		{ "-A INPUT -p tcp -m tcp --dport 23 -j ACCEPT", "risky-port" }, { "-A INPUT -p tcp -m tcp --dport 3389 -j ACCEPT", "risky-port" },
		{ "-A INPUT -p tcp -m multiport --dports 80,445 -j ACCEPT", "risky-port" }, { "-A INPUT -p udp -m udp --dport 69 -j ACCEPT", "risky-port" },
		{ "-A INPUT -p tcp -m tcp --dport 6379 -j ACCEPT", "risky-port" }, { "-A INPUT -p tcp -m tcp --dport 22 -j ACCEPT", "ssh-open" }, { "-A INPUT -p tcp -m tcp --dport 22 -m comment --comment ssh -j ACCEPT", "ssh-open" },
		{ "-A INPUT -s 10.0.0.0/8 -j ACCEPT", "wide-src" }, { "-A INPUT -j ACCEPT", "allow-all" }, { "-A INPUT -p icmp -j ACCEPT", "icmp-all" },
		{ "-A INPUT -p tcp -m tcp --dport 22 -m comment --comment \"temp exp=2026-01-01\" -j ACCEPT", "expired" },
		{ "-A INPUT -p tcp -m tcp --dport 3389 -m comment --comment \"allow ssh\" -j ACCEPT", "comment-mismatch" },
		{ "-A INPUT -s 192.168.1.0/24 -j DROP", "block-self" }, { "-A INPUT -s 192.168.1.1/32 -j DROP", "block-self" },
	};
	for (size_t i = 0; i < LEN_(risky); i++) {
		FwRule r = P(risky[i].line);
		int n = fw_advise_rule(&r.r, "INPUT", &ctx, a, 8), found = 0;
		for (int k = 0; k < n; k++) if (!strcmp(a[k].id, risky[i].id)) found = 1;
		CHECK(found);
		if (!found) printf("    沒有偵測到 %s：%s\n", risky[i].id, risky[i].line);
		fw_rule_free(&r);
	}
	/* 不誤報：正常、安全的設定 */
	const char *ok[] = {
		"-A INPUT -i lo -j ACCEPT", "-A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT", "-A INPUT -p tcp -m tcp --dport 443 -j ACCEPT",
		"-A INPUT -p tcp -m multiport --dports 80,443 -j ACCEPT", "-A INPUT -s 192.168.1.0/24 -p tcp -m tcp --dport 3389 -j ACCEPT", "-A INPUT -s 203.0.113.7/32 -p tcp -m tcp --dport 22 -j ACCEPT",
		"-A INPUT -p icmp -m icmp --icmp-type 8 -m limit --limit 5/sec -j ACCEPT", "-A INPUT -p udp -m udp --sport 67 --dport 68 -j ACCEPT", "-A INPUT -p tcp -m tcp --dport 3306 -j DROP",
		"-A INPUT -s 203.0.113.0/24 -j DROP", "-A INPUT -p tcp -m tcp --dport 8080 -m comment --comment \"web app\" -j ACCEPT",
		"-A INPUT -p ipv6-icmp -m icmp6 --icmpv6-type 135 -j ACCEPT", "-A INPUT -p tcp -m tcp --dport 53 -j ACCEPT", "-A INPUT -s 10.1.2.0/24 -p tcp -m tcp --dport 445 -j ACCEPT",
		"-A INPUT -p tcp -m tcp --dport 2222 -m comment --comment \"SSH alt port\" -j ACCEPT",
	};
	for (size_t i = 0; i < LEN_(ok); i++) {
		FwRule r = P(ok[i]);
		int n = fw_advise_rule(&r.r, "INPUT", &ctx, a, 8);
		CHECK(n == 0);
		if (n) printf("    誤報 %s：%s\n", a[0].id, ok[i]);
		fw_rule_free(&r);
	}
	/* 整份快照 */
	const char *s1 = "*filter\n:INPUT ACCEPT [0:0]\n:FORWARD ACCEPT [0:0]\n:OUTPUT ACCEPT [0:0]\n-A INPUT -p tcp -m tcp --dport 80 -j ACCEPT\n-A INPUT -p tcp -m tcp --dport 80 -j DROP\n-A INPUT -p tcp -m tcp --dport 8080 -j ACCEPT\n-A INPUT -s 10.1.1.1/32 -p tcp -m tcp --dport 8080 -j ACCEPT\nCOMMIT\n";
	FwSnap s; memset(&s, 0, sizeof s); fw_snap_parse(&s, s1, 0);
	FwAdvice b[16]; int n = fw_advise_snap(&s, &ctx, b, 16);
	int pol = 0, contra = 0, shadow = 0;
	for (int i = 0; i < n; i++) { if (!strcmp(b[i].id, "policy-accept")) pol = 1; if (!strcmp(b[i].id, "contradiction")) contra = 1; if (!strcmp(b[i].id, "shadowed")) shadow = 1; printf("    %s：%s\n", b[i].id, b[i].title); }
	CHECK(pol && contra && shadow);
	fw_snap_free(&s);
	/* 正常的 ufw 風格／基本規則：不誤報 */
	const char *s2 = "*filter\n:INPUT DROP [0:0]\n:FORWARD DROP [0:0]\n:OUTPUT ACCEPT [0:0]\n-A INPUT -i lo -j ACCEPT\n-A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT\n-A INPUT -m conntrack --ctstate INVALID -j DROP\n-A INPUT -p tcp -m tcp --dport 22 -s 192.168.1.0/24 -j ACCEPT\n-A INPUT -p tcp -m multiport --dports 80,443 -j ACCEPT\nCOMMIT\n";
	memset(&s, 0, sizeof s); fw_snap_parse(&s, s2, 0);
	n = fw_advise_snap(&s, &ctx, b, 16);
	CHECK(n == 0 || (n == 1 && !strcmp(b[0].id, "out-open")));
	for (int i = 0; i < n; i++) printf("    （正常設定的提示）%s\n", b[i].id);
	fw_snap_free(&s);
	/* 跳到 ufw 鏈的 INPUT 不提示「預設允許」 */
	const char *s3 = "*filter\n:INPUT ACCEPT [0:0]\n:ufw-before-input - [0:0]\n-A INPUT -j ufw-before-input\nCOMMIT\n";
	memset(&s, 0, sizeof s); fw_snap_parse(&s, s3, 0);
	n = fw_advise_snap(&s, &ctx, b, 16);
	int has_pol = 0; for (int i = 0; i < n; i++) if (!strcmp(b[i].id, "policy-accept")) has_pol = 1;
	CHECK(!has_pol);
	fw_snap_free(&s);
	CHECK(fw_ignore_has("risky-port|abc\nssh-open|def\n", "ssh-open", "def") && !fw_ignore_has("risky-port|abc\n", "ssh-open", "abc"));
	CHECK(fw_cidr_contains("10.0.0.0/8", "10.1.2.3") && !fw_cidr_contains("10.0.0.0/8", "11.0.0.1") && fw_cidr_contains("2001:db8::/32", "2001:db8:1::5") && !fw_cidr_contains("10.0.0.0/24", "10.0.0.0/8"));
}
static void t_protect(void)
{
	SECTION("防護規則產生");
	FwProtect p; fw_protect_defaults(&p, 1);
	char err[100];
	CHECK(fw_protect_validate(&p, err, sizeof err) == 0);
	Sb o; sb_init(&o);
	fw_protect_restore_text(&p, 0, 1, NULL, 0, &o);
	CHECK(strstr(o.p, "--hashlimit-name pomelo_syn4") && strstr(o.p, "--connlimit-above 100") && strstr(o.p, "-j POMELO_BAN1") && strstr(o.p, "--add-set pomelo_ban4 src --exist --timeout 3600"));
	CHECK(strstr(o.p, "pomelo_strike1_4") && strstr(o.p, "--timeout 21600") && strstr(o.p, "--timeout 86400"));        /* ×6、×24 */
	CHECK(strstr(o.p, "-s 192.168.0.0/16 -j RETURN"));                                                                  /* 私有網段豁免 */
	CHECK(strstr(o.p, "--dports 22"));
	/* 每一行都必須能被我們自己的解析器接受或是已知的指令行 */
	int lines = 0, nonA = 0;
	for (const char *q = o.p; *q; ) { const char *e = strchr(q, '\n'); size_t l = (size_t)(e - q); char ln[600]; memcpy(ln, q, l); ln[l] = 0; q = e + 1; lines++; if (ln[0] != '-' && ln[0] != ':' && ln[0] != '*' && strcmp(ln, "COMMIT")) nonA++; }
	CHECK(nonA == 0 && lines > 20);
	sb_free(&o);
	sb_init(&o); fw_protect_restore_text(&p, 1, 0, NULL, 0, &o);
	CHECK(!strstr(o.p, "--match-set") && !strstr(o.p, "SET --add-set") && strstr(o.p, "icmp6"));      /* 沒有 ipset：不產生需要它的規則 */
	sb_free(&o);
	FwProtect q = p; q.syn_rate = 0; CHECK(fw_protect_validate(&q, err, sizeof err) != 0);
	q = p; fw_cpy(q.ab_ports, sizeof q.ab_ports, "22;x"); CHECK(fw_protect_validate(&q, err, sizeof err) != 0);
	q = p; q.ab_count = 1; CHECK(fw_protect_validate(&q, err, sizeof err) != 0);
	Sb kv; sb_init(&kv); fw_protect_format_kv(&p, &kv);
	FwProtect r; CHECK(fw_protect_parse_kv(&r, kv.p, err, sizeof err) == 0 && !memcmp(&r, &p, sizeof p));
	CHECK(fw_protect_parse_kv(&r, "syn_rate=abc\n", err, sizeof err) != 0 && fw_protect_parse_kv(&r, "evil=1\n", err, sizeof err) != 0 && fw_protect_parse_kv(&r, "ab_ports=22\nsyn_rate=5;rm\n", err, sizeof err) != 0);
	sb_free(&kv);
	long s;
	CHECK(fw_parse_duration("10m", &s) == 0 && s == 600 && fw_parse_duration("1h", &s) == 0 && s == 3600 && fw_parse_duration("2d", &s) == 0 && s == 172800 && fw_parse_duration("perm", &s) == 0 && s == 0 && fw_parse_duration("-5", &s) < 0 && fw_parse_duration("5x", &s) < 0 && fw_parse_duration("99999999999d", &s) < 0);
}
static void t_watch(void)
{
	SECTION("日誌解析與滑動視窗");
	char ip[64];
	struct { const char *line; const char *want; } ok[] = {
		{ "Nov 14 10:00:01 host sshd[1234]: Failed password for root from 203.0.113.9 port 40022 ssh2", "203.0.113.9" },
		{ "Nov 14 10:00:01 host sshd[1234]: Failed password for invalid user admin from 203.0.113.10 port 40022 ssh2", "203.0.113.10" },
		{ "Nov 14 10:00:01 host sshd[1234]: Invalid user test from 2001:db8::5 port 51000", "2001:db8::5" },
		{ "2026-11-14T10:00:01.123456+08:00 host sshd-session[4321]: Failed password for root from 198.51.100.7 port 22 ssh2", "198.51.100.7" },
		{ "Nov 14 10:00:01 host sshd-session[4321]: Connection closed by authenticating user root 198.51.100.8 port 5555 [preauth]", "198.51.100.8" },
		{ "Nov 14 10:00:01 host sshd[99]: Disconnected from invalid user bob 198.51.100.9 port 5555 [preauth]", "198.51.100.9" },
		{ "Nov 14 10:00:01 host sshd[99]: error: maximum authentication attempts exceeded for root from 198.51.100.11 port 3333 ssh2 [preauth]", "198.51.100.11" },
		{ "Nov 14 10:00:01 host sshd[99]: Did not receive identification string from 198.51.100.12 port 1234", "198.51.100.12" },
		/* 日誌注入：使用者名稱裡偽造 from 與 port，真正的位址在最後 */
		{ "Nov 14 10:00:01 host sshd[1]: Failed password for invalid user x from 1.1.1.1 port 1 from 8.8.8.8 port 2 ssh2 from 203.0.113.50 port 7777 ssh2", "203.0.113.50" },
	};
	for (size_t i = 0; i < LEN_(ok); i++) { int r = fw_log_parse_ssh(ok[i].line, ip, sizeof ip); CHECK(r == 1 && !strcmp(ip, ok[i].want)); if (!(r == 1 && !strcmp(ip, ok[i].want))) printf("    %s -> %d %s\n", ok[i].line, r, r ? ip : ""); }
	const char *no[] = {
		"Nov 14 10:00:01 host sshd[1234]: Accepted password for root from 203.0.113.9 port 40022 ssh2",
		"Nov 14 10:00:01 host sudo[1]: Failed password for root from 203.0.113.9 port 40022 ssh2",
		"Nov 14 10:00:01 host sshd[1234]: Failed password for root from evil.example.com port 40022 ssh2",
		"Nov 14 10:00:01 host kernel: sshd mention Failed password for root from 203.0.113.9 port 1",
		"garbage", "",
		"Nov 14 10:00:01 host sshd[1]: Failed password for root from 999.1.1.1 port 40022 ssh2",
	};
	for (size_t i = 0; i < LEN_(no); i++) { CHECK(fw_log_parse_ssh(no[i], ip, sizeof ip) == 0); }
	{ char big[5000]; memset(big, 'a', 4999); big[4999] = 0; CHECK(fw_log_parse_ssh(big, ip, sizeof ip) == 0); }
	char src[48], dst[48], pr[12], pf[64]; int dp;
	CHECK(fw_log_parse_fw("Nov 14 10:00:01 host kernel: [12345.678] POMELO-DROP IN=eth0 OUT= MAC=aa SRC=203.0.113.4 DST=192.0.2.1 LEN=60 TOS=0x00 PROTO=TCP SPT=4444 DPT=22 WINDOW=1", src, dst, pr, &dp, pf, sizeof pf) == 1 && !strcmp(src, "203.0.113.4") && !strcmp(pr, "TCP") && dp == 22 && !strcmp(pf, "POMELO-DROP"));
	CHECK(fw_log_parse_fw("kernel: x IN=eth0 SRC=bad DST=1.1.1.1 PROTO=TCP", src, dst, pr, &dp, pf, sizeof pf) == 0);
	/* 滑動視窗：5 次／60 秒 */
	FwTracker t; fw_tracker_init(&t, 5, 60, 100);
	time_t now = 1000000;
	int trig = 0;
	for (int i = 0; i < 4; i++) trig += fw_tracker_hit(&t, "1.2.3.4", now + i);
	CHECK(trig == 0);
	CHECK(fw_tracker_hit(&t, "1.2.3.4", now + 5) == 1);
	for (int i = 0; i < 4; i++) CHECK(fw_tracker_hit(&t, "5.6.7.8", now + i * 20) == 0);      /* 4 次分散在 60 秒外：不觸發 */
	CHECK(fw_tracker_hit(&t, "5.6.7.8", now + 200) == 0);
	for (int i = 0; i < 4; i++) fw_tracker_hit(&t, "9.9.9.9", now + 300);
	CHECK(fw_tracker_hit(&t, "9.9.9.9", now + 301) == 1);
	/* 不會被灌爆：1 萬個不同來源，表不超過上限 */
	fw_tracker_free(&t); fw_tracker_init(&t, 5, 60, 100);
	for (int i = 0; i < 10000; i++) { char b[32]; snprintf(b, sizeof b, "10.%d.%d.%d", (i >> 16) & 255, (i >> 8) & 255, i & 255); fw_tracker_hit(&t, b, now + i / 100); }
	CHECK(t.n <= 100 && t.dropped > 0);
	printf("  表上限 100，灌入 10000 個來源後 n=%d，淘汰 %ld\n", t.n, t.dropped);
	fw_tracker_gc(&t, now + 100000); CHECK(t.n == 0);
	fw_tracker_free(&t);
	CHECK(fw_ip_exempt("192.168.1.5", 1) && fw_ip_exempt("10.1.1.1", 1) && fw_ip_exempt("127.0.0.1", 0) && !fw_ip_exempt("192.168.1.5", 0) && !fw_ip_exempt("203.0.113.9", 1) && fw_ip_exempt("fe80::1", 1) && fw_ip_exempt("fd00::1", 1) && !fw_ip_exempt("2001:db8::1", 1) && fw_ip_exempt("junk", 0));
}
static void t_precheck(void)
{
	SECTION("預檢與入站評估");
	const char *save = "*filter\n:INPUT DROP [0:0]\n:FORWARD DROP [0:0]\n:OUTPUT ACCEPT [0:0]\n-A INPUT -i lo -j ACCEPT\n-A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT\n-A INPUT -s 192.168.1.0/24 -p tcp -m tcp --dport 22 -j ACCEPT\n-A INPUT -p tcp -m tcp --dport 80 -j ACCEPT\nCOMMIT\n";
	FwSnap s; memset(&s, 0, sizeof s); fw_snap_parse(&s, save, 0);
	CHECK(fw_eval_input(&s, NULL, 0, "192.168.1.50", "tcp", 22) == 0 + 1);
	CHECK(fw_eval_input(&s, NULL, 0, "203.0.113.5", "tcp", 22) == 0);
	CHECK(fw_eval_input(&s, NULL, 0, "203.0.113.5", "tcp", 80) == 1);
	FwEditSet es; memset(&es, 0, sizeof es);
	FwChainEdit *e = fw_edit_chain(&es, &s, fw_snap_chain(&s, 0, "filter", "INPUT"));
	fw_edit_delete(e, 2);        /* 刪掉區網的 SSH 規則 */
	FwSession ses[1] = { { "192.168.1.50", 22, "SSH" } };
	Sb w; sb_init(&w);
	CHECK(fw_precheck(&es, &s, ses, 1, &w) == 1);
	printf("    警告：%s", w.p);
	sb_free(&w); sb_init(&w);
	FwEditSet es2; memset(&es2, 0, sizeof es2);
	FwChainEdit *e2 = fw_edit_chain(&es2, &s, fw_snap_chain(&s, 0, "filter", "INPUT"));
	fw_edit_insert(e2, 4, "-A INPUT -p tcp -m tcp --dport 8080 -j ACCEPT");
	CHECK(fw_precheck(&es2, &s, ses, 1, &w) == 0);               /* 不影響目前連線：不警告（不誤報） */
	sb_free(&w);
	/* 在最前面加封鎖自己的規則 */
	FwEditSet es3; memset(&es3, 0, sizeof es3);
	FwChainEdit *e3 = fw_edit_chain(&es3, &s, fw_snap_chain(&s, 0, "filter", "INPUT"));
	fw_edit_insert(e3, 0, "-A INPUT -s 192.168.1.0/24 -j DROP");
	sb_init(&w); CHECK(fw_precheck(&es3, &s, ses, 1, &w) == 1); sb_free(&w);
	/* 不認得的規則：不確定 → 警告 */
	FwEditSet es4; memset(&es4, 0, sizeof es4);
	FwChainEdit *e4 = fw_edit_chain(&es4, &s, fw_snap_chain(&s, 0, "filter", "INPUT"));
	fw_edit_insert(e4, 0, "-A INPUT -p tcp -m string --string x --algo bm -j DROP");
	sb_init(&w); CHECK(fw_precheck(&es4, &s, ses, 1, &w) == 1); sb_free(&w);
	fw_edit_free(&es); fw_edit_free(&es2); fw_edit_free(&es3); fw_edit_free(&es4);
	/* 範本 */
	char **ls; int n;
	CHECK(fw_template_lines("basic", &s, 0, &ls, &n, "203.0.113.77") == 0 && n >= 4);
	int has_my = 0, has_ssh = 0; for (int i = 0; i < n; i++) { if (strstr(ls[i], "203.0.113.77")) has_my = 1; if (strstr(ls[i], "--dport 22")) has_ssh = 1; printf("    + %s\n", ls[i]); }
	CHECK(has_my && has_ssh);                                              /* 我的位址一律允許；SSH 已存在於 22 的規則（來源受限）所以仍會加一條全域 SSH */
	fw_lines_free(ls, n);
	CHECK(fw_template_lines("nope", &s, 0, &ls, &n, NULL) < 0);
	fw_snap_free(&s);
}
int main(int argc, char **argv)
{
	(void)argc; (void)argv;
	t_parse(); t_snap(); t_validate(); t_edit(); t_advise(); t_protect(); t_watch(); t_precheck();
	printf("\n%d 項檢查，失敗 %d\n", total, fails);
	return fails ? 1 : 0;
}
