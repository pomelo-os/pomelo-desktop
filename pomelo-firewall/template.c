/* SPDX-License-Identifier: GPL-3.0-or-later */
/* template.c — 基本規則範本（開箱即用）：展開成 INPUT 鏈該有的規則，已經存在的不重複 */
#include "fw.h"

static const FwTemplateInfo infos[] = {
	{ "basic", N_("基本（建議）"), N_("允許本機內部、已建立的連線、ping（限速）、DHCP 與 SSH；丟棄無效封包；入站預設拒絕。") },
	{ "desktop", N_("桌面電腦"), N_("同「基本」，但不開放 SSH：只有你連出去的連線與回應能進來。") },
	{ "web", N_("網站伺服器"), N_("同「基本」，另外開放 HTTP（80）與 HTTPS（443）。") },
	{ "strict", N_("嚴格"), N_("只允許本機內部與已建立的連線，其餘一律拒絕（連 SSH 與 ping 都不開；會自動保留你目前連線的來源）。") },
};
int fw_templates(const FwTemplateInfo **t) { *t = infos; return (int)LEN_(infos); }
void fw_lines_free(char **l, int n) { for (int i = 0; i < n; i++) free(l[i]); free(l); }

static void push(char ***l, int *n, int *cap, const char *line)
{
	if (*n >= *cap) { *cap = *cap ? *cap * 2 : 16; *l = realloc(*l, (size_t)*cap * sizeof **l); }
	(*l)[(*n)++] = strdup(line);
}
static int exists(const FwSnap *s, int v6, const char *line)
{
	FwChain *c = fw_snap_chain((FwSnap *)s, v6, "filter", "INPUT");
	if (!c) return 0;
	FwRule want;
	if (fw_parse_rule(line, &want)) return 0;
	for (int i = 0; i < c->nrules; i++) {
		const FwRule *r = fw_chain_rule(s, c, i);
		if (!r) continue;
		if (!strcmp(r->line, line)) { fw_rule_free(&want); return 1; }
		/* 備註不同但內容相同也算已存在 */
		if (r->structured && want.structured) {
			FwR a = r->r, b = want.r; a.comment[0] = b.comment[0] = 0;
			char x[600], y[600];
			if (!fw_rule_spec(&a, x, sizeof x, NULL, 0) && !fw_rule_spec(&b, y, sizeof y, NULL, 0) && !strcmp(x, y)) { fw_rule_free(&want); return 1; }
		}
	}
	fw_rule_free(&want);
	return 0;
}
int fw_template_lines(const char *id, const FwSnap *s, int v6, char ***lines, int *n, const char *my_ip)
{
	int cap = 0;
	*lines = NULL; *n = 0;
	int ssh = !strcmp(id, "basic") || !strcmp(id, "web");
	int web = !strcmp(id, "web");
	int ping = strcmp(id, "strict");
	if (strcmp(id, "basic") && strcmp(id, "desktop") && strcmp(id, "web") && strcmp(id, "strict")) return -1;
	char *want[24]; int nw = 0;
#define W(x) want[nw++] = (x)
	W("-A INPUT -i lo -j ACCEPT");
	if (my_ip && my_ip[0] && !fw_parse_ip(my_ip, NULL, NULL) && (strchr(my_ip, ':') != NULL) == v6) {
		static char mine[160];
		snprintf(mine, sizeof mine, "-A INPUT -s %s%s -m comment --comment \"my address (always allowed)\" -j ACCEPT", my_ip, v6 ? "/128" : "/32");
		W(mine);
	}
	W("-A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT");
	W("-A INPUT -m conntrack --ctstate INVALID -j DROP");
	if (!v6) { W("-A INPUT -p udp -m udp --sport 67 --dport 68 -j ACCEPT"); if (ping) W("-A INPUT -p icmp -m icmp --icmp-type echo-request -m limit --limit 5/sec --limit-burst 10 -j ACCEPT"); }
	else { W("-A INPUT -p ipv6-icmp -j ACCEPT"); W("-A INPUT -s fe80::/10 -p udp -m udp --sport 547 --dport 546 -j ACCEPT"); }
	if (ssh) W("-A INPUT -p tcp -m tcp --dport 22 -m comment --comment SSH -j ACCEPT");
	if (web) W("-A INPUT -p tcp -m multiport --dports 80,443 -m comment --comment HTTP/HTTPS -j ACCEPT");
	for (int i = 0; i < nw; i++) {
		char norm[700];
		/* 先用解析再產生，確保格式和 iptables-save 一樣（比對才準） */
		FwRule p;
		if (fw_parse_rule(want[i], &p) || !p.structured) { fw_rule_free(&p); continue; }
		char sp[600];
		if (fw_rule_spec(&p.r, sp, sizeof sp, NULL, 0)) { fw_rule_free(&p); continue; }
		snprintf(norm, sizeof norm, "-A INPUT %s", sp);
		fw_rule_free(&p);
		if (!exists(s, v6, norm)) push(lines, n, &cap, norm);
	}
	return 0;
#undef W
}
