/* SPDX-License-Identifier: GPL-3.0-or-later */
/* precheck.c — 預檢：偵測目前的遠端連線（SSH、遠端桌面、VNC…），評估修改後是否會被擋或無法重新連線 */
#include "fw.h"
#include <arpa/inet.h>
#include <ctype.h>

static const struct { int port; const char *what; } remote[] = { { 22, "SSH" }, { 3389, "RDP" }, { 5900, "VNC" }, { 5901, "VNC" }, { 5902, "VNC" }, { 2222, "SSH" }, { 4000, "NX" }, { 8006, "Proxmox" }, { 9090, "Cockpit" } };
static int listening_sshd_ports(int *ports, int max)
{
	/* 除了常見埠，也包含 sshd 實際監聽的埠：讀 /proc/net/tcp 的 LISTEN 無法得知行程，所以只用固定清單＋環境變數 SSH_CONNECTION */
	(void)ports; (void)max;
	return 0;
}
int fw_sessions(FwSession *out, int max)
{
	int n = 0;
	(void)listening_sshd_ports;
	const char *files[2] = { "/proc/net/tcp", "/proc/net/tcp6" };
	for (int f = 0; f < 2; f++) {
		FILE *fp = fopen(files[f], "r");
		if (!fp) continue;
		char line[512];
		if (!fgets(line, sizeof line, fp)) { fclose(fp); continue; }
		while (fgets(line, sizeof line, fp) && n < max) {
			char la[64], ra[64]; unsigned st, lp, rp;
			if (sscanf(line, "%*d: %63[0-9A-Fa-f]:%x %63[0-9A-Fa-f]:%x %x", la, &lp, ra, &rp, &st) != 5 || st != 1) continue;
			int what = -1;
			for (size_t i = 0; i < LEN_(remote); i++) if ((int)lp == remote[i].port) what = (int)i;
			if (what < 0) continue;
			char ip[48] = "";
			if (strlen(ra) == 8) { struct in_addr a; sscanf(ra, "%x", &a.s_addr); inet_ntop(AF_INET, &a, ip, sizeof ip); }
			else if (strlen(ra) == 32) {
				struct in6_addr a;
				for (int i = 0; i < 4; i++) { unsigned w; char h[9]; memcpy(h, ra + i * 8, 8); h[8] = 0; sscanf(h, "%x", &w); memcpy(a.s6_addr + i * 4, &w, 4); }
				static const uint8_t m4[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
				if (!memcmp(a.s6_addr, m4, 12)) inet_ntop(AF_INET, a.s6_addr + 12, ip, sizeof ip); else inet_ntop(AF_INET6, &a, ip, sizeof ip);
			}
			if (!ip[0] || fw_ip_exempt(ip, 0)) continue;       /* loopback 不算遠端 */
			int dup = 0;
			for (int i = 0; i < n; i++) if (!strcmp(out[i].ip, ip) && out[i].lport == (int)lp) dup = 1;
			if (dup) continue;
			fw_cpy(out[n].ip, sizeof out[n].ip, ip); out[n].lport = (int)lp; fw_cpy(out[n].what, sizeof out[n].what, remote[what].what); n++;
		}
		fclose(fp);
	}
	const char *sc = getenv("SSH_CONNECTION");     /* 「來源IP 來源埠 本機IP 本機埠」 */
	if (sc && n < max) {
		char a[48]; int sp, lp; char b[48];
		if (sscanf(sc, "%47s %d %47s %d", a, &sp, b, &lp) == 4 && !fw_parse_ip(a, NULL, NULL) && !fw_ip_exempt(a, 0)) {
			int dup = 0;
			for (int i = 0; i < n; i++) if (!strcmp(out[i].ip, a)) dup = 1;
			if (!dup) { fw_cpy(out[n].ip, sizeof out[n].ip, a); out[n].lport = lp; fw_cpy(out[n].what, sizeof out[n].what, "SSH"); n++; }
		}
	}
	return n;
}

/* ---- 簡化的入站評估：filter/INPUT 依序比對（只看結構化規則；遇到不認得的規則回傳 -1） */
static int port_in(const char *spec, int port)
{
	char t[80]; fw_cpy(t, sizeof t, spec);
	for (char *sp, *k = strtok_r(t, ",", &sp); k; k = strtok_r(NULL, ",", &sp)) { int a = atoi(k), b = a; char *c = strchr(k, ':'); if (c) b = atoi(c + 1); if (port >= a && port <= b) return 1; }
	return 0;
}
static int rule_matches(const FwR *r, const char *src, const char *proto, int dport)
{
	if (r->proto[0] && strcmp(r->proto, "all") && strcmp(r->proto, proto)) return 0;
	if (r->src[0]) { int in = fw_cidr_contains(r->src, src); if (in == r->nsrc) return 0; }
	if (r->dports[0] && !port_in(r->dports, dport)) return 0;
	if (r->sports[0]) return 0;           /* 不知道來源埠：當作不符（保守地往「擋下」估計不準，所以回傳不符並由呼叫者視為不確定） */
	if (r->state[0] && !strstr(r->state, "NEW")) return 0;          /* 評估的是「新連線」：只有包含 NEW 的狀態規則才可能命中 */
	if (r->iif[0] && !r->niif && !strcmp(r->iif, "lo")) return 0;          /* 遠端連線不會從 lo 進來 */
	if (r->setname[0] || r->tcpflags[0]) return -1;
	if (r->icmptype[0]) return 0;
	return 1;
}
static int eval_lines(const FwSnap *s, const FwChain *c, char **lines, int n, int v6, const char *src, const char *proto, int dport, int depth)
{
	(void)v6;
	for (int i = 0; i < n; i++) {
		FwRule r;
		const char *line = lines ? lines[i] : (fw_chain_rule(s, c, i) ? fw_chain_rule(s, c, i)->line : NULL);
		if (!line) continue;
		if (fw_parse_rule(line, &r)) return -1;
		if (!r.structured) {
			/* 不認得的規則：只有 -j ACCEPT/DROP/REJECT 且沒辦法判斷時才會影響結果 */
			int res = (!strcmp(r.r.target, "ACCEPT") || !strcmp(r.r.target, "DROP") || !strcmp(r.r.target, "REJECT")) ? -1 : 2;
			fw_rule_free(&r);
			if (res == -1) return -1;
			continue;
		}
		int m = rule_matches(&r.r, src, proto, dport);
		if (m == 0) { fw_rule_free(&r); continue; }
		if (m < 0) { fw_rule_free(&r); return -1; }
		int res = 2;
		if (!strcmp(r.r.target, "ACCEPT")) res = 1;
		else if (!strcmp(r.r.target, "DROP") || !strcmp(r.r.target, "REJECT")) res = 0;
		else if (!strcmp(r.r.target, "RETURN")) { fw_rule_free(&r); return 3; }
		else if (!strncmp(r.r.target, "POMELO_", 7)) res = 2;          /* Pomelo 自己的防護鏈：只會丟棄異常來源，不會放行，評估時略過 */
		else if (r.r.target[0] && depth < 6 && s) {
			FwChain *tc = fw_snap_chain((FwSnap *)s, c->v6, "filter", r.r.target);
			if (!tc) res = -1;
			else if (fw_chain_owner(r.r.target)) res = -1;
			else { int sub = eval_lines(s, tc, NULL, tc->nrules, c->v6, src, proto, dport, depth + 1); res = sub == 3 ? 2 : sub; }
		}
		fw_rule_free(&r);
		if (res != 2) return res;
	}
	return 2;
}
int fw_eval_input(const FwSnap *s, const FwEditSet *es, int v6, const char *src, const char *proto, int dport)
{
	FwChain *c = fw_snap_chain((FwSnap *)s, v6, "filter", "INPUT");
	if (!c) return 1;
	const FwChainEdit *e = NULL;
	if (es) for (int i = 0; i < es->n; i++) if (es->e[i].v6 == v6 && !strcmp(es->e[i].table, "filter") && !strcmp(es->e[i].chain, "INPUT")) e = &es->e[i];
	int r;
	if (e) r = eval_lines(s, c, e->lines, e->n, v6, src, proto, dport, 0);
	else r = eval_lines(s, c, NULL, c->nrules, v6, src, proto, dport, 0);
	if (r == 2 || r == 3) return !strcmp(c->policy, "ACCEPT") ? 1 : 0;
	return r;
}
int fw_precheck(const FwEditSet *es, const FwSnap *cur, const FwSession *ses, int ns, Sb *warn)
{
	int w = 0;
	for (int i = 0; i < ns; i++) {
		int v6 = strchr(ses[i].ip, ':') != NULL;
		int before = fw_eval_input(cur, NULL, v6, ses[i].ip, "tcp", ses[i].lport);
		int after = fw_eval_input(cur, es, v6, ses[i].ip, "tcp", ses[i].lport);
		if (after == 0 && before != 0) { sb_printf(warn, "%s %s（%s，%s %d）：%s\n", _("你目前的連線來源"), ses[i].ip, ses[i].what, _("埠"), ses[i].lport, _("套用後這個來源連入會被擋下；現有連線通常不會立刻斷，但斷線後就連不回來。")); w++; }
		else if (after < 0 && before >= 0) { sb_printf(warn, "%s %s（%s）：%s\n", _("你目前的連線來源"), ses[i].ip, ses[i].what, _("無法確定套用後是否還能連入（規則含有無法判斷的條件）。")); w++; }
	}
	return w;
}
