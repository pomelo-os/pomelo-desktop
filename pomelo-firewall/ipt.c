/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ipt.c — iptables-save 的保守解析器、欄位驗證、規則產生、白話說明
 *
 * 保守原則：只要看到不認得的選項、模組或目標（-m string、-j MASQUERADE、-f…），整條規則標成 structured=0：
 * 原文完整保留（line），介面唯讀顯示，寫回時照原文，絕不重寫成不同的意思。
 * 結構化的規則 parse → 產生 → 再 parse 必須得到同樣的欄位（往返測試）。 */
#include "fw.h"
#include <arpa/inet.h>
#include <ctype.h>

/* ------------------------------------------------------------ 分詞 */
int fw_tokenize(const char *line, char ***out, int *n)
{
	*out = NULL; *n = 0;
	int cap = 16, k = 0;
	char **t = malloc((size_t)cap * sizeof *t);
	const char *p = line;
	if (strlen(line) > 8192) { free(t); return -1; }
	while (*p) {
		while (*p == ' ' || *p == '\t') p++;
		if (!*p) break;
		Sb b; sb_init(&b);
		int quoted = 0;
		while (*p && (quoted || (*p != ' ' && *p != '\t'))) {
			unsigned char c = (unsigned char)*p;
			if (c < 0x20 && c != '\t') { sb_free(&b); goto bad; }
			if (c == '"') { quoted = !quoted; p++; continue; }
			if (c == '\\' && quoted && p[1]) { p++; sb_addn(&b, p, 1); p++; continue; }
			sb_addn(&b, p, 1); p++;
		}
		if (quoted) { sb_free(&b); goto bad; }
		if (k == cap) { cap *= 2; t = realloc(t, (size_t)cap * sizeof *t); }
		t[k++] = b.p ? b.p : strdup("");
		if (k > 200) goto bad;
	}
	*out = t; *n = k;
	return 0;
bad:
	for (int i = 0; i < k; i++) free(t[i]);
	free(t);
	return -1;
}
void fw_tokens_free(char **t, int n) { for (int i = 0; i < n; i++) free(t[i]); free(t); }

/* ------------------------------------------------------------ 驗證 */
int fw_parse_ip(const char *s, int *v6, uint8_t b[16])
{
	struct in_addr a4; struct in6_addr a6;
	if (!s || !*s || strlen(s) > 45) return -1;
	for (const char *c = s; *c; c++) if (!isxdigit((unsigned char)*c) && *c != '.' && *c != ':') return -1;
	if (strchr(s, ':')) { if (inet_pton(AF_INET6, s, &a6) != 1) return -1; if (v6) *v6 = 1; if (b) memcpy(b, &a6, 16); return 0; }
	/* IPv4：嚴格四段、不接受前導 0 */
	int parts = 0; const char *c = s;
	while (*c) {
		if (!isdigit((unsigned char)*c)) return -1;
		const char *st = c; while (isdigit((unsigned char)*c)) c++;
		if (c - st > 3 || (c - st > 1 && *st == '0') || atoi(st) > 255) return -1;
		parts++;
		if (*c == '.') c++; else if (*c) return -1;
	}
	if (parts != 4 || s[strlen(s) - 1] == '.') return -1;
	if (inet_pton(AF_INET, s, &a4) != 1) return -1;
	if (v6) *v6 = 0;
	if (b) memcpy(b, &a4, 4);
	return 0;
}
/* 單一項：ip 或 ip/前綴；正規化寫入 out */
static int addr_item(const char *in, int v6, char *out, size_t n)
{
	char t[64];
	if (strlen(in) >= sizeof t) return -1;
	strcpy(t, in);
	char *sl = strchr(t, '/');
	int pre = -1;
	if (sl) {
		*sl++ = 0;
		if (!*sl || strlen(sl) > 3) return -1;
		for (char *c = sl; *c; c++) if (!isdigit((unsigned char)*c)) return -1;
		pre = atoi(sl);
	}
	int is6; uint8_t b[16];
	if (fw_parse_ip(t, &is6, b)) return -1;
	if (is6 != v6) return -1;
	if (pre > (v6 ? 128 : 32)) return -1;
	char h[64];
	inet_ntop(v6 ? AF_INET6 : AF_INET, b, h, sizeof h);
	if (pre >= 0) snprintf(out, n, "%s/%d", h, pre); else snprintf(out, n, "%s", h);
	return 0;
}
int fw_valid_addr_list(const char *in, int v6, char *out, size_t n)
{
	if (!in || !*in || strlen(in) > 700) return -1;
	char t[720]; strcpy(t, in);
	Sb o; sb_init(&o);
	int cnt = 0;
	for (char *sp, *tok = strtok_r(t, ",", &sp); tok; tok = strtok_r(NULL, ",", &sp)) {
		while (*tok == ' ') tok++;
		size_t l = strlen(tok); while (l && tok[l - 1] == ' ') tok[--l] = 0;
		char o1[80];
		if (addr_item(tok, v6, o1, sizeof o1) || ++cnt > 16) { sb_free(&o); return -1; }
		if (o.n) sb_add(&o, ",");
		sb_add(&o, o1);
	}
	if (!cnt || o.n >= n) { sb_free(&o); return -1; }
	strcpy(out, o.p);
	sb_free(&o);
	return 0;
}
static const struct { const char *name; int port; const char *label; } svc[] = {
	{ "ssh", 22, "SSH" }, { "telnet", 23, "Telnet" }, { "ftp", 21, "FTP" }, { "smtp", 25, "SMTP" }, { "dns", 53, "DNS" }, { "domain", 53, "DNS" }, { "dhcp", 67, "DHCP" },
	{ "tftp", 69, "TFTP" }, { "http", 80, "HTTP" }, { "pop3", 110, "POP3" }, { "ntp", 123, "NTP" }, { "imap", 143, "IMAP" }, { "snmp", 161, "SNMP" },
	{ "ldap", 389, "LDAP" }, { "https", 443, "HTTPS" }, { "smb", 445, "SMB" }, { "imaps", 993, "IMAPS" }, { "pop3s", 995, "POP3S" }, { "mqtt", 1883, "MQTT" },
	{ "nfs", 2049, "NFS" }, { "mysql", 3306, "MySQL" }, { "rdp", 3389, N_("遠端桌面 RDP") }, { "postgres", 5432, "PostgreSQL" }, { "vnc", 5900, "VNC" },
	{ "redis", 6379, "Redis" }, { "ipp", 631, N_("列印 IPP") }, { "jetdirect", 9100, N_("列印 9100") }, { "mongodb", 27017, "MongoDB" }, { "mdns", 5353, "mDNS" },
};
const char *fw_service_name(int port, const char *proto)
{
	(void)proto;
	for (size_t i = 0; i < LEN_(svc); i++) if (svc[i].port == port && strcmp(svc[i].name, "domain")) return svc[i].label;
	return NULL;
}
int fw_valid_port_spec(const char *in, char *out, size_t n, int allow_names, const char *proto)
{
	(void)proto;
	if (!in || !*in || strlen(in) > 200) return -1;
	char t[220]; strcpy(t, in);
	Sb o; sb_init(&o);
	int slots = 0;
	for (char *sp, *tok = strtok_r(t, ", ", &sp); tok; tok = strtok_r(NULL, ", ", &sp)) {
		char item[24];
		if (isdigit((unsigned char)tok[0])) {
			int a = 0, b = -1, i = 0;
			while (isdigit((unsigned char)tok[i]) && i < 6) a = a * 10 + (tok[i++] - '0');
			if (tok[i] == ':' || tok[i] == '-') { i++; b = 0; int st = i; while (isdigit((unsigned char)tok[i]) && i - st < 6) b = b * 10 + (tok[i++] - '0'); if (i == st) goto bad; }
			if (tok[i]) goto bad;
			if (a < 1 || a > 65535 || (b != -1 && (b < a || b > 65535))) goto bad;
			if (b == -1) snprintf(item, sizeof item, "%d", a); else snprintf(item, sizeof item, "%d:%d", a, b);
			slots += b == -1 ? 1 : 2;
		} else {
			int ok = 0;
			if (allow_names) for (size_t i = 0; i < LEN_(svc); i++) if (!strcasecmp(tok, svc[i].name)) { snprintf(item, sizeof item, "%d", svc[i].port); ok = 1; slots++; break; }
			if (!ok) goto bad;
		}
		if (slots > 15) goto bad;
		if (o.n) sb_add(&o, ",");
		sb_add(&o, item);
	}
	if (!o.n || o.n >= n) goto bad;
	strcpy(out, o.p);
	sb_free(&o);
	return 0;
bad:
	sb_free(&o);
	return -1;
}
int fw_valid_iface(const char *s)
{
	size_t l = strlen(s);
	if (l < 1 || l > 15) return 0;
	for (size_t i = 0; i < l; i++) if (!isalnum((unsigned char)s[i]) && !strchr("_.-:", s[i]) && !(s[i] == '+' && i == l - 1)) return 0;
	return 1;
}
int fw_valid_chain_name(const char *s)
{
	size_t l = strlen(s);
	if (l < 1 || l > 28) return 0;
	for (size_t i = 0; i < l; i++) if (!isalnum((unsigned char)s[i]) && !strchr("_-", s[i])) return 0;
	return 1;
}
int fw_valid_comment(const char *s)
{
	size_t l = strlen(s);
	if (l > 120 || !fw_utf8_ok(s)) return 0;
	for (const unsigned char *c = (const unsigned char *)s; *c; c++)
		if (*c < 0x80 && !isalnum(*c) && !strchr(" ._-:,/()+@#=", *c)) return 0;
	return 1;
}
static int valid_setname(const char *s)
{
	size_t l = strlen(s);
	if (l < 1 || l > 31) return 0;
	for (size_t i = 0; i < l; i++) if (!isalnum((unsigned char)s[i]) && !strchr("_-.", s[i])) return 0;
	return 1;
}
static int valid_limit(const char *s)
{
	int i = 0;
	if (!isdigit((unsigned char)s[0])) return 0;
	while (isdigit((unsigned char)s[i])) i++;
	if (i > 6 || s[i] != '/') return 0;
	i++;
	return !strcmp(s + i, "sec") || !strcmp(s + i, "second") || !strcmp(s + i, "min") || !strcmp(s + i, "minute") || !strcmp(s + i, "hour") || !strcmp(s + i, "day");
}
static int valid_csv_upper(const char *s, size_t maxl)
{
	size_t l = strlen(s);
	if (!l || l > maxl) return 0;
	for (size_t i = 0; i < l; i++) if (!isupper((unsigned char)s[i]) && s[i] != ',' && s[i] != '_') return 0;
	return 1;
}
static int valid_ctstates(const char *s)
{
	static const char *ok[] = { "NEW", "ESTABLISHED", "RELATED", "INVALID", "UNTRACKED", "SNAT", "DNAT" };
	char t[80]; if (strlen(s) >= sizeof t || !*s) return 0;
	strcpy(t, s);
	for (char *sp, *k = strtok_r(t, ",", &sp); k; k = strtok_r(NULL, ",", &sp)) {
		int f = 0;
		for (size_t i = 0; i < LEN_(ok); i++) if (!strcmp(k, ok[i])) f = 1;
		if (!f) return 0;
	}
	return 1;
}
static int valid_target(const char *s) { return fw_valid_chain_name(s); }

/* ------------------------------------------------------------ 解析一條規則 */
static const char *const nonchain_targets[] = { "MASQUERADE", "SNAT", "DNAT", "REDIRECT", "TPROXY", "MARK", "CONNMARK", "TOS", "DSCP", "TTL", "HL", "TCPMSS", "CT", "NOTRACK", "TRACE", "SET", "CLASSIFY", "CHECKSUM", "SECMARK", "CONNSECMARK", "NETMAP", "AUDIT", "IDLETIMER", "RATEEST", "SYNPROXY", "CLUSTERIP", "ECN", "TEE", "NFQUEUE", "DNPT", "SNPT", "FLOWOFFLOAD", "QUEUE", "ULOG", "TARPIT", "DELUDE", "CHAOS" };

static int norm_proto(const char *v, char *out)
{
	if (!strcmp(v, "tcp") || !strcmp(v, "udp") || !strcmp(v, "icmp") || !strcmp(v, "all")) { strcpy(out, v); return 0; }
	if (!strcmp(v, "ipv6-icmp") || !strcmp(v, "icmpv6")) { strcpy(out, "icmpv6"); return 0; }
	return -1;
}
#define UNS(msg) do { snprintf(why, sizeof why, "%s", msg); goto unstructured; } while (0)

int fw_parse_rule(const char *line, FwRule *out)
{
	memset(out, 0, sizeof *out);
	out->line = strdup(line);
	char **t; int n;
	char why[80] = "";
	if (fw_tokenize(line, &t, &n) || n < 2 || strcmp(t[0], "-A") || !fw_valid_chain_name(t[1])) { if (n >= 0 && t) fw_tokens_free(t, n); snprintf(out->why, sizeof out->why, "%s", _("無法解析的規則")); return -1; }
	fw_cpy(out->chain, sizeof out->chain, t[1]);
	FwR *r = &out->r;
	int neg = 0, got_j = 0;
	char curmod[16] = "";
	int seen_m[16] = { 0 };    /* 避免同一模組重複 */
	for (int i = 2; i < n; i++) {
		const char *a = t[i];
		int hasval = i + 1 < n;
		if (!strcmp(a, "!")) { if (neg) UNS("連續的 !"); neg = 1; continue; }
#define NEEDV if (!hasval) UNS("選項缺少值"); const char *v = t[++i]
		if (!strcmp(a, "-p")) { NEEDV; if (neg) UNS("! -p"); if (r->proto[0]) UNS("重複的 -p"); if (norm_proto(v, r->proto)) UNS("協定"); }
		else if (!strcmp(a, "-s") || !strcmp(a, "-d")) {
			NEEDV; char *dst = a[1] == 's' ? r->src : r->dst; int *ng = a[1] == 's' ? &r->nsrc : &r->ndst;
			if (dst[0]) UNS("重複的位址");
			int v6 = out->v6;     /* 家族由呼叫者先決定 */
			(void)v6;
			if (strchr(v, ',')) UNS("位址清單");
			char tmp[80];
			if (addr_item(v, strchr(v, ':') ? 1 : 0, tmp, sizeof tmp)) UNS("位址格式（主機名稱或遮罩）");
			fw_cpy(dst, 96, v); *ng = neg;
		}
		else if (!strcmp(a, "-i") || !strcmp(a, "-o")) {
			NEEDV; char *dst = a[1] == 'i' ? r->iif : r->oif; int *ng = a[1] == 'i' ? &r->niif : &r->noif;
			if (dst[0] || !fw_valid_iface(v)) UNS("網路介面");
			fw_cpy(dst, 24, v); *ng = neg;
		}
		else if (!strcmp(a, "-m")) {
			NEEDV; if (neg) UNS("! -m");
			const char *m = v;
			if (!strcmp(m, "tcp") || !strcmp(m, "udp") || !strcmp(m, "multiport") || !strcmp(m, "conntrack") || !strcmp(m, "state") || !strcmp(m, "comment") ||
			    !strcmp(m, "limit") || !strcmp(m, "icmp") || !strcmp(m, "icmp6") || !strcmp(m, "set")) {
				int id = !strcmp(m, "tcp") ? 0 : !strcmp(m, "udp") ? 1 : !strcmp(m, "multiport") ? 2 : (!strcmp(m, "conntrack") || !strcmp(m, "state")) ? 3 : !strcmp(m, "comment") ? 4 : !strcmp(m, "limit") ? 5 : (!strcmp(m, "icmp") || !strcmp(m, "icmp6")) ? 6 : 7;
				if (seen_m[id]) UNS("重複的模組");
				seen_m[id] = 1;
				if ((id == 0 && strcmp(r->proto, "tcp")) || (id == 1 && strcmp(r->proto, "udp"))) UNS("模組與協定不符");
				if (id == 6 && strcmp(r->proto, m[4] == '6' ? "icmpv6" : "icmp")) UNS("模組與協定不符");
				if (!strcmp(m, "state")) r->state_legacy = 1;
				fw_cpy(curmod, sizeof curmod, m);
			} else { snprintf(why, sizeof why, "%s -m %.20s", _("不認得的模組"), m); goto unstructured; }
		}
		else if (!strcmp(a, "--dport") || !strcmp(a, "--sport")) {
			NEEDV; if (neg) UNS("! --dport");
			char *dst = a[2] == 'd' ? r->dports : r->sports;
			if (dst[0] || (strcmp(curmod, "tcp") && strcmp(curmod, "udp"))) UNS("埠");
			char o[64];
			if (fw_valid_port_spec(v, o, sizeof o, 0, NULL) || strchr(o, ',') || strcmp(o, v)) UNS("埠格式");
			fw_cpy(dst, 64, o);
		}
		else if (!strcmp(a, "--dports") || !strcmp(a, "--sports")) {
			NEEDV; if (neg) UNS("! --dports");
			char *dst = a[2] == 'd' ? r->dports : r->sports;
			if (dst[0] || strcmp(curmod, "multiport") || (strcmp(r->proto, "tcp") && strcmp(r->proto, "udp"))) UNS("埠清單");
			char o[64];
			if (fw_valid_port_spec(v, o, sizeof o, 0, NULL) || strcmp(o, v)) UNS("埠格式");
			fw_cpy(dst, 64, o);
		}
		else if (!strcmp(a, "--tcp-flags")) {
			if (neg || !hasval || i + 2 >= n || strcmp(curmod, "tcp")) UNS("TCP 旗標");
			if (r->tcpflags[0] || r->syn) UNS("重複的旗標");
			if (!valid_csv_upper(t[i + 1], 30) || !valid_csv_upper(t[i + 2], 30)) UNS("TCP 旗標格式");
			snprintf(r->tcpflags, sizeof r->tcpflags, "%s %s", t[i + 1], t[i + 2]);
			i += 2;
		}
		else if (!strcmp(a, "--syn")) { if (neg || strcmp(curmod, "tcp") || r->tcpflags[0] || r->syn) UNS("--syn"); r->syn = 1; }
		else if (!strcmp(a, "--ctstate") || !strcmp(a, "--state")) {
			NEEDV; if (neg || r->state[0] || (strcmp(curmod, "conntrack") && strcmp(curmod, "state")) || !valid_ctstates(v)) UNS("連線狀態");
			fw_cpy(r->state, sizeof r->state, v);
		}
		else if (!strcmp(a, "--comment")) { NEEDV; if (neg || strcmp(curmod, "comment") || r->comment[0] || !fw_valid_comment(v) || !*v) UNS("備註字元"); fw_cpy(r->comment, sizeof r->comment, v); }
		else if (!strcmp(a, "--limit")) { NEEDV; if (neg || strcmp(curmod, "limit") || r->limit[0] || !valid_limit(v)) UNS("限速"); fw_cpy(r->limit, sizeof r->limit, v); }
		else if (!strcmp(a, "--limit-burst")) { NEEDV; if (neg || strcmp(curmod, "limit") || r->limit_burst || atoi(v) < 1 || atoi(v) > 100000) UNS("限速"); r->limit_burst = atoi(v); }
		else if (!strcmp(a, "--icmp-type") || !strcmp(a, "--icmpv6-type")) {
			NEEDV; if (neg || (strcmp(curmod, "icmp") && strcmp(curmod, "icmp6")) || r->icmptype[0]) UNS("ICMP 類型");
			for (const char *c = v; *c; c++) if (!isalnum((unsigned char)*c) && !strchr("-/_", *c)) UNS("ICMP 類型");
			if (strlen(v) > 30) UNS("ICMP 類型");
			fw_cpy(r->icmptype, sizeof r->icmptype, v);
			/* iptables-save 把 echo-request 印成 8（IPv6 是 128）：統一成名稱，這樣才能和表單、範本產生的規則比對 */
			if (!strcmp(a, "--icmp-type")) { if (!strcmp(v, "8")) fw_cpy(r->icmptype, sizeof r->icmptype, "echo-request"); else if (!strcmp(v, "0")) fw_cpy(r->icmptype, sizeof r->icmptype, "echo-reply"); }
			else { if (!strcmp(v, "128")) fw_cpy(r->icmptype, sizeof r->icmptype, "echo-request"); else if (!strcmp(v, "129")) fw_cpy(r->icmptype, sizeof r->icmptype, "echo-reply"); }
		}
		else if (!strcmp(a, "--match-set")) {
			if (strcmp(curmod, "set") || !hasval || i + 2 >= n || r->setname[0]) UNS("ipset 比對");
			if (!valid_setname(t[i + 1]) || (strcmp(t[i + 2], "src") && strcmp(t[i + 2], "dst"))) UNS("ipset 比對");
			fw_cpy(r->setname, sizeof r->setname, t[i + 1]); fw_cpy(r->setdir, sizeof r->setdir, t[i + 2]); r->setneg = neg; neg = 0;
			i += 2;
		}
		else if (!strcmp(a, "-j")) {
			NEEDV; if (neg || got_j) UNS("-j");
			got_j = 1;
			int bad = 0;
			for (size_t k = 0; k < LEN_(nonchain_targets); k++) if (!strcmp(v, nonchain_targets[k])) bad = 1;
			if (bad) { snprintf(why, sizeof why, "%s -j %.24s", _("不認得的目標"), v); goto unstructured; }
			if (!valid_target(v)) UNS("目標名稱");
			fw_cpy(r->target, sizeof r->target, v);
			curmod[0] = 0;
			/* 目標選項 */
			while (i + 1 < n) {
				const char *o = t[i + 1];
				if (!strcmp(r->target, "REJECT") && !strcmp(o, "--reject-with") && i + 2 < n) {
					if (strlen(t[i + 2]) > 30 || !r->target[0]) UNS("reject-with");
					for (const char *c = t[i + 2]; *c; c++) if (!isalnum((unsigned char)*c) && *c != '-') UNS("reject-with");
					fw_cpy(r->reject_with, sizeof r->reject_with, t[i + 2]); i += 2;
				} else if (!strcmp(r->target, "LOG") && !strcmp(o, "--log-prefix") && i + 2 < n) {
					if (strlen(t[i + 2]) > 29 || !fw_valid_comment(t[i + 2])) UNS("log-prefix");
					fw_cpy(r->log_prefix, sizeof r->log_prefix, t[i + 2]); i += 2;
				} else if (!strcmp(r->target, "LOG") && !strcmp(o, "--log-level") && i + 2 < n) {
					int lv = atoi(t[i + 2]); if (lv < 0 || lv > 7 || strlen(t[i + 2]) != 1) UNS("log-level");
					r->log_level = lv + 1; i += 2;
				} else if (!strcmp(r->target, "NFLOG") && !strcmp(o, "--nflog-group") && i + 2 < n) {
					int g = atoi(t[i + 2]); if (g < 0 || g > 65535) UNS("nflog-group");
					r->nflog_group = g + 1; i += 2;
				} else UNS("目標的選項");
			}
		}
		else { snprintf(why, sizeof why, "%s %.30s", _("不認得的選項"), a); goto unstructured; }
		neg = 0;
	}
	if (neg) UNS("結尾的 !");
	if (r->state_legacy && !r->state[0]) UNS("state 沒有條件");
	if ((r->dports[0] || r->sports[0] || r->syn || r->tcpflags[0]) && strcmp(r->proto, "tcp") && strcmp(r->proto, "udp")) UNS("埠與協定不符");
	if (r->icmptype[0] && strcmp(r->proto, "icmp") && strcmp(r->proto, "icmpv6")) UNS("ICMP 與協定不符");
	if ((r->syn || r->tcpflags[0]) && strcmp(r->proto, "tcp")) UNS("TCP 旗標與協定不符");
	out->structured = 1;
	fw_tokens_free(t, n);
	return 0;
unstructured:
	fw_tokens_free(t, n);
	out->structured = 0;
	fw_cpy(out->why, sizeof out->why, why);
	/* 仍然把 target 填起來，供顯示（找最後的 -j） */
	{
		char **t2; int n2;
		if (!fw_tokenize(line, &t2, &n2)) {
			for (int i = 0; i + 1 < n2; i++) if (!strcmp(t2[i], "-j") || !strcmp(t2[i], "-g")) fw_cpy(out->r.target, sizeof out->r.target, t2[i + 1]);
			fw_tokens_free(t2, n2);
		}
	}
	return 0;
}
void fw_rule_free(FwRule *r) { free(r->line); r->line = NULL; }

/* ------------------------------------------------------------ 產生 */
int fw_rule_validate(const FwR *r, const char *chain, char *err, size_t en)
{
#define E(m) do { snprintf(err, en, "%s", m); return -1; } while (0)
	(void)chain;
	char o[256];
	if (r->target[0] && !valid_target(r->target)) E(_("目標名稱不合法"));
	for (size_t k = 0; k < LEN_(nonchain_targets); k++) if (!strcmp(r->target, nonchain_targets[k])) E(_("不支援這個目標"));
	if (r->proto[0] && strcmp(r->proto, "tcp") && strcmp(r->proto, "udp") && strcmp(r->proto, "icmp") && strcmp(r->proto, "icmpv6") && strcmp(r->proto, "all")) E(_("協定不合法"));
	int tu = !strcmp(r->proto, "tcp") || !strcmp(r->proto, "udp");
	if ((r->dports[0] || r->sports[0]) && !tu) E(_("指定埠時協定必須是 TCP 或 UDP"));
	if (r->dports[0] && (fw_valid_port_spec(r->dports, o, sizeof o, 0, NULL) || strcmp(o, r->dports))) E(_("目的埠格式不對（例如 22 或 80,443 或 8000:8100）"));
	if (r->sports[0] && (fw_valid_port_spec(r->sports, o, sizeof o, 0, NULL) || strcmp(o, r->sports))) E(_("來源埠格式不對"));
	if ((r->syn || r->tcpflags[0]) && strcmp(r->proto, "tcp")) E(_("TCP 旗標只能用在 TCP"));
	if (r->icmptype[0] && strcmp(r->proto, "icmp") && strcmp(r->proto, "icmpv6")) E(_("ICMP 類型只能用在 ICMP"));
	for (int k = 0; k < 2; k++) {
		const char *a = k ? r->dst : r->src;
		if (a[0]) { char t[96]; if (strchr(a, ',') || addr_item(a, strchr(a, ':') ? 1 : 0, t, sizeof t) || strcmp(t, a)) E(k ? _("目的位址格式不對（IP 或 網段/前綴）") : _("來源位址格式不對（IP 或 網段/前綴）")); }
	}
	if (r->src[0] && r->dst[0] && (strchr(r->src, ':') != NULL) != (strchr(r->dst, ':') != NULL)) E(_("來源與目的必須同為 IPv4 或同為 IPv6"));
	if (r->iif[0] && !fw_valid_iface(r->iif)) E(_("網路介面名稱不合法"));
	if (r->oif[0] && !fw_valid_iface(r->oif)) E(_("網路介面名稱不合法"));
	if (r->state[0] && !valid_ctstates(r->state)) E(_("連線狀態不合法"));
	if (r->limit[0] && !valid_limit(r->limit)) E(_("限速格式不對（例如 5/sec、30/min）"));
	if (r->comment[0] && !fw_valid_comment(r->comment)) E(_("備註只能用文字、數字與 . _ - : , / ( ) + @ # ="));
	if (r->setname[0] && !valid_setname(r->setname)) E(_("ipset 名稱不合法"));
	if (r->log_prefix[0] && (strlen(r->log_prefix) > 29 || !fw_valid_comment(r->log_prefix))) E(_("記錄前綴不合法"));
	if (r->reject_with[0] && !strcmp(r->target, "REJECT")) for (const char *c = r->reject_with; *c; c++) if (!isalnum((unsigned char)*c) && *c != '-') E(_("reject-with 不合法"));
	return 0;
#undef E
}
static void qadd(Sb *s, const char *v)
{
	int sp = 0;
	for (const char *c = v; *c; c++) if (*c == ' ') sp = 1;
	if (sp) { sb_add(s, "\""); sb_add(s, v); sb_add(s, "\""); } else sb_add(s, v);
}
int fw_rule_spec(const FwR *r, char *out, size_t n, char *err, size_t en)
{
	char e2[100];
	if (!err) { err = e2; en = sizeof e2; }
	if (fw_rule_validate(r, "", err, en)) return -1;
	Sb s; sb_init(&s);
	if (r->src[0]) sb_printf(&s, "%s-s %s ", r->nsrc ? "! " : "", r->src);
	if (r->dst[0]) sb_printf(&s, "%s-d %s ", r->ndst ? "! " : "", r->dst);
	if (r->iif[0]) sb_printf(&s, "%s-i %s ", r->niif ? "! " : "", r->iif);
	if (r->oif[0]) sb_printf(&s, "%s-o %s ", r->noif ? "! " : "", r->oif);
	if (r->proto[0] && strcmp(r->proto, "all")) sb_printf(&s, "-p %s ", !strcmp(r->proto, "icmpv6") ? "ipv6-icmp" : r->proto);
	int tu = !strcmp(r->proto, "tcp") || !strcmp(r->proto, "udp");
	int multi_d = strchr(r->dports, ',') != NULL, multi_s = strchr(r->sports, ',') != NULL;
	if (tu && (r->sports[0] && !multi_s ? 1 : 0 || (r->dports[0] && !multi_d) || r->tcpflags[0] || r->syn || (!r->sports[0] && !r->dports[0] && 0))) {
		sb_printf(&s, "-m %s ", r->proto);
		if (r->sports[0] && !multi_s) sb_printf(&s, "--sport %s ", r->sports);
		if (r->dports[0] && !multi_d) sb_printf(&s, "--dport %s ", r->dports);
		if (r->tcpflags[0]) sb_printf(&s, "--tcp-flags %s ", r->tcpflags);
		if (r->syn) sb_add(&s, "--syn ");
	}
	if (tu && (multi_d || multi_s)) {
		sb_add(&s, "-m multiport ");
		if (multi_s) sb_printf(&s, "--sports %s ", r->sports);
		if (multi_d) sb_printf(&s, "--dports %s ", r->dports);
	}
	if (r->icmptype[0]) sb_printf(&s, "-m %s --%s %s ", !strcmp(r->proto, "icmpv6") ? "icmp6" : "icmp", !strcmp(r->proto, "icmpv6") ? "icmpv6-type" : "icmp-type", r->icmptype);
	if (r->state[0]) sb_printf(&s, r->state_legacy ? "-m state --state %s " : "-m conntrack --ctstate %s ", r->state);
	if (r->setname[0]) sb_printf(&s, "-m set %s--match-set %s %s ", r->setneg ? "! " : "", r->setname, r->setdir);
	if (r->limit[0]) { sb_printf(&s, "-m limit --limit %s ", r->limit); if (r->limit_burst) sb_printf(&s, "--limit-burst %d ", r->limit_burst); }
	if (r->comment[0]) { sb_add(&s, "-m comment --comment "); qadd(&s, r->comment); sb_add(&s, " "); }
	if (r->target[0]) sb_printf(&s, "-j %s", r->target);
	if (!strcmp(r->target, "REJECT") && r->reject_with[0]) sb_printf(&s, " --reject-with %s", r->reject_with);
	if (!strcmp(r->target, "LOG")) { if (r->log_prefix[0]) { sb_add(&s, " --log-prefix "); qadd(&s, r->log_prefix); } if (r->log_level) sb_printf(&s, " --log-level %d", r->log_level - 1); }
	if (!strcmp(r->target, "NFLOG") && r->nflog_group) sb_printf(&s, " --nflog-group %d", r->nflog_group - 1);
	if (s.n >= n) { sb_free(&s); snprintf(err, en, "%s", _("規則太長")); return -1; }
	strcpy(out, s.p ? s.p : "");
	sb_free(&s);
	return 0;
}
void fw_rule_cmd(const FwRule *r, char *out, size_t n)
{
	snprintf(out, n, "%s -t %s %s", r->v6 ? "ip6tables" : "iptables", r->table, r->line);
}
void fw_r_cmd(const FwR *r, int v6, const char *table, const char *chain, int pos, char *out, size_t n)
{
	char sp[600], err[100];
	if (fw_rule_spec(r, sp, sizeof sp, err, sizeof err)) { snprintf(out, n, "# %s", err); return; }
	if (pos > 0) snprintf(out, n, "%s -t %s -I %s %d %s", v6 ? "ip6tables" : "iptables", table, chain, pos, sp);
	else snprintf(out, n, "%s -t %s -A %s %s", v6 ? "ip6tables" : "iptables", table, chain, sp);
}

/* ------------------------------------------------------------ 白話說明 */
static void ports_text(const char *spec, char *out, size_t n)
{
	Sb s; sb_init(&s);
	char t[80]; fw_cpy(t, sizeof t, spec);
	for (char *sp, *k = strtok_r(t, ",", &sp); k; k = strtok_r(NULL, ",", &sp)) {
		if (s.n) sb_add(&s, _("、"));
		char *c = strchr(k, ':');
		if (c) { *c = 0; sb_printf(&s, "%s-%s", k, c + 1); }
		else { const char *nm = fw_service_name(atoi(k), NULL); if (nm) sb_printf(&s, "%s%s%s%s", k, _("（"), _(nm), _("）")); else sb_add(&s, k); }
	}
	fw_cpy(out, n, s.p ? s.p : "");
	sb_free(&s);
}
static const char *state_zh(const char *st)
{
	if (!strcmp(st, "RELATED,ESTABLISHED") || !strcmp(st, "ESTABLISHED,RELATED")) return _("已建立或相關的連線（回應封包）");
	if (!strcmp(st, "ESTABLISHED")) return _("已建立的連線");
	if (!strcmp(st, "NEW")) return _("新的連線");
	if (!strcmp(st, "INVALID")) return _("無效封包");
	if (!strcmp(st, "RELATED")) return _("相關連線");
	return NULL;
}
void fw_r_explain(const FwR *r, const char *chain, char *out, size_t n)
{
	Sb s; sb_init(&s);
	const char *tg = r->target;
	const char *dir = !strcmp(chain, "INPUT") ? _("連入本機") : !strcmp(chain, "OUTPUT") ? _("從本機連出") : !strcmp(chain, "FORWARD") ? _("轉送") : "";
	if (!strcmp(tg, "ACCEPT")) sb_add(&s, _("允許"));
	else if (!strcmp(tg, "DROP")) sb_add(&s, _("丟棄（不回應）"));
	else if (!strcmp(tg, "REJECT")) sb_add(&s, _("拒絕（回覆對方）"));
	else if (!strcmp(tg, "RETURN")) sb_add(&s, _("回到上一層鏈繼續比對： "));
	else if (!strcmp(tg, "LOG")) sb_add(&s, _("記錄到系統日誌： "));
	else if (!strcmp(tg, "NFLOG")) sb_add(&s, _("記錄（nflog）： "));
	else if (tg[0]) sb_printf(&s, "%s %s： ", _("跳到鏈"), tg);
	else sb_add(&s, _("只計數（沒有動作）： "));
	if (!strcmp(tg, "ACCEPT") || !strcmp(tg, "DROP") || !strcmp(tg, "REJECT")) sb_add(&s, " ");
	int any = 0;
#define SEP do { if (any) sb_add(&s, _("，")); any = 1; } while (0)
	if (!strcmp(r->iif, "lo") && !r->niif && !r->src[0] && !r->proto[0]) { sb_add(&s, _("本機內部（loopback）通訊")); any = 1; goto tail; }
	if (r->state[0]) { const char *z = state_zh(r->state); SEP; if (z) sb_add(&s, z); else sb_printf(&s, "%s %s", _("連線狀態"), r->state); if (!r->proto[0] && !r->dports[0] && !r->src[0]) goto tail; }
	if (r->proto[0] && strcmp(r->proto, "all")) {
		SEP;
		if (!strcmp(r->proto, "icmp")) sb_add(&s, r->icmptype[0] ? ((!strcmp(r->icmptype, "echo-request") || !strcmp(r->icmptype, "8")) ? _("ping 要求") : "ICMP") : _("ICMP（ping 等）"));
		else if (!strcmp(r->proto, "icmpv6")) sb_add(&s, r->icmptype[0] ? "ICMPv6" : _("ICMPv6（鄰居探索、ping 等）"));
		else { sb_add(&s, !strcmp(r->proto, "tcp") ? "TCP" : "UDP"); }
		if (r->icmptype[0] && strcmp(r->icmptype, "echo-request") && strcmp(r->icmptype, "8")) sb_printf(&s, " %s", r->icmptype);
		if (r->syn) sb_add(&s, _(" 連線要求（SYN）"));
		if (r->tcpflags[0]) sb_printf(&s, " %s %s", _("旗標"), r->tcpflags);
	}
	if (r->src[0]) { SEP; sb_printf(&s, "%s%s", r->nsrc ? _("不是來自 ") : _("來自 "), r->src); }
	if (r->dst[0]) { SEP; sb_printf(&s, "%s%s", r->ndst ? _("目的不是 ") : _("目的是 "), r->dst); }
	if (r->iif[0]) { SEP; sb_printf(&s, "%s%s %s", r->niif ? _("不是從") : _("從"), r->iif, _("介面進入")); }
	if (r->oif[0]) { SEP; sb_printf(&s, "%s%s %s", r->noif ? _("不是由") : _("由"), r->oif, _("介面送出")); }
	if (r->dports[0]) { char p[160]; ports_text(r->dports, p, sizeof p); SEP; sb_printf(&s, "%s %s", _("目的埠"), p); }
	if (r->sports[0]) { char p[160]; ports_text(r->sports, p, sizeof p); SEP; sb_printf(&s, "%s %s", _("來源埠"), p); }
	if (r->setname[0]) { SEP; sb_printf(&s, "%s %s %s%s", r->setdir[0] == 's' ? _("來源") : _("目的"), r->setneg ? _("不在") : _("在"), _("ipset 清單 "), r->setname); }
	if (r->limit[0]) { SEP; sb_printf(&s, "%s %s", _("速率限制"), r->limit); }
	if (!any) sb_add(&s, _("所有封包"));
tail:
	if (dir[0]) sb_printf(&s, " %s", dir);
	if (!strcmp(tg, "REJECT") && r->reject_with[0]) sb_printf(&s, "（%s）", r->reject_with);
	fw_cpy(out, n, s.p);
	sb_free(&s);
#undef SEP
}
void fw_rule_explain(const FwRule *r, char *out, size_t n)
{
	if (r->structured) { fw_r_explain(&r->r, r->chain, out, n); return; }
	snprintf(out, n, "%s：%s", _("進階規則（唯讀）"), r->why[0] ? r->why : _("無法用欄位表達"));
}

/* ------------------------------------------------------------ 誰管理這條鏈 */
const char *fw_chain_owner(const char *c)
{
	static const struct { const char *pre; const char *who; } t[] = {
		{ "ufw-", "ufw" }, { "ufw6-", "ufw" }, { "DOCKER", "Docker" }, { "CNI-", "CNI／Kubernetes" }, { "KUBE-", "Kubernetes（kube-proxy／k3s）" },
		{ "cali-", "Calico" }, { "FLANNEL", "flannel" }, { "LIBVIRT_", "libvirt" }, { "f2b-", "fail2ban" }, { "fail2ban", "fail2ban" }, { "sshguard", "sshguard" },
		{ "IN_", "firewalld" }, { "OUT_", "firewalld" }, { "FWD_", "firewalld" }, { "FORWARD_IN_", "firewalld" }, { "FORWARD_OUT_", "firewalld" },
		{ "FORWARD_direct", "firewalld" }, { "INPUT_direct", "firewalld" }, { "OUTPUT_direct", "firewalld" }, { "POSTROUTING_direct", "firewalld" }, { "PREROUTING_direct", "firewalld" },
		{ "INPUT_ZONES", "firewalld" }, { "FORWARD_ZONES", "firewalld" }, { "OUTPUT_ZONES", "firewalld" }, { "crowdsec", "CrowdSec" }, { "POMELO_VPN_", "pomelo-vpn" }, { "POMELO_", "Pomelo 防護" },
		{ "lxd", "LXD" }, { "LXC", "LXC" }, { "weave", "Weave" }, { "WEAVE", "Weave" }, { "tailscale", "Tailscale" }, { "ts-", "Tailscale" },
	};
	for (size_t i = 0; i < LEN_(t); i++) if (!strncmp(c, t[i].pre, strlen(t[i].pre))) return t[i].who;
	return NULL;
}
int fw_chain_editable(const char *name)
{
	if (!strcmp(name, "DOCKER-USER")) return 1;      /* Docker 官方建議使用者放規則的地方 */
	return fw_chain_owner(name) == NULL;
}

/* ------------------------------------------------------------ 快照 */
static int is_builtin(const char *t, const char *c)
{
	static const char *const f[] = { "INPUT", "FORWARD", "OUTPUT" }, *const n[] = { "PREROUTING", "INPUT", "OUTPUT", "POSTROUTING" }, *const m[] = { "PREROUTING", "INPUT", "FORWARD", "OUTPUT", "POSTROUTING" }, *const rw[] = { "PREROUTING", "OUTPUT" }, *const sec[] = { "INPUT", "FORWARD", "OUTPUT" };
	const char *const *l; size_t k;
	if (!strcmp(t, "filter")) { l = f; k = 3; } else if (!strcmp(t, "nat")) { l = n; k = 4; } else if (!strcmp(t, "mangle")) { l = m; k = 5; }
	else if (!strcmp(t, "raw")) { l = rw; k = 2; } else if (!strcmp(t, "security")) { l = sec; k = 3; } else return 0;
	for (size_t i = 0; i < k; i++) if (!strcmp(l[i], c)) return 1;
	return 0;
}
FwChain *fw_snap_chain(FwSnap *s, int v6, const char *table, const char *name)
{
	for (int i = 0; i < s->nc; i++) if (s->c[i].v6 == v6 && !strcmp(s->c[i].table, table) && !strcmp(s->c[i].name, name)) return &s->c[i];
	return NULL;
}
void fw_snap_free(FwSnap *s)
{
	for (int i = 0; i < s->nr; i++) fw_rule_free(&s->r[i]);
	free(s->r); free(s->c); free(s->raw4); free(s->raw6);
	memset(s, 0, sizeof *s);
}
static int cmp_rule(const void *a, const void *b)
{
	const FwRule *x = a, *y = b;
	return 0 * (x->idx - y->idx);
}
int fw_snap_parse(FwSnap *s, const char *text, int v6)
{
	(void)cmp_rule;
	char table[12] = "";
	const char *p = text;
	int rcap = s->nr + 64, ccap = s->nc + 16;
	s->r = realloc(s->r, (size_t)rcap * sizeof *s->r);
	s->c = realloc(s->c, (size_t)ccap * sizeof *s->c);
	if (v6) s->have6 = 1; else s->have4 = 1;
	while (*p) {
		const char *e = strchr(p, '\n');
		size_t l = e ? (size_t)(e - p) : strlen(p);
		char line[8300];
		if (l >= sizeof line) { s->nlines_bad++; p += l + (e ? 1 : 0); continue; }
		memcpy(line, p, l); line[l] = 0;
		p += l + (e ? 1 : 0);
		if (!line[0] || line[0] == '#') continue;
		if (line[0] == '*') { if (strlen(line + 1) < sizeof table && fw_valid_chain_name(line + 1)) strcpy(table, line + 1); else table[0] = 0; continue; }
		if (!strcmp(line, "COMMIT")) { table[0] = 0; continue; }
		if (!table[0]) { s->nlines_bad++; continue; }
		if (line[0] == ':') {
			char name[48], pol[16]; unsigned long long pk = 0, by = 0;
			if (sscanf(line + 1, "%47s %15s [%llu:%llu]", name, pol, &pk, &by) < 2 || !fw_valid_chain_name(name)) { s->nlines_bad++; continue; }
			if (s->nc >= ccap) { ccap *= 2; s->c = realloc(s->c, (size_t)ccap * sizeof *s->c); }
			FwChain *c = &s->c[s->nc++];
			memset(c, 0, sizeof *c);
			c->v6 = v6; fw_cpy(c->table, sizeof c->table, table); fw_cpy(c->name, sizeof c->name, name); fw_cpy(c->policy, sizeof c->policy, pol);
			c->pkts = pk; c->bytes = by; c->builtin = is_builtin(table, name); c->first = -1;
			continue;
		}
		unsigned long long pk = 0, by = 0;
		const char *rl = line;
		if (line[0] == '[') { char *end; pk = strtoull(line + 1, &end, 10); if (*end == ':') by = strtoull(end + 1, &end, 10); if (*end != ']') { s->nlines_bad++; continue; } rl = end + 1; while (*rl == ' ') rl++; }
		if (strncmp(rl, "-A ", 3)) { s->nlines_bad++; continue; }
		if (s->nr >= 400000) { s->nlines_bad++; continue; }
		if (s->nr >= rcap) { rcap *= 2; s->r = realloc(s->r, (size_t)rcap * sizeof *s->r); }
		FwRule *r = &s->r[s->nr];
		if (fw_parse_rule(rl, r)) { s->nlines_bad++; fw_rule_free(r); continue; }
		r->v6 = v6; fw_cpy(r->table, sizeof r->table, table); r->pkts = pk; r->bytes = by;
		FwChain *c = fw_snap_chain(s, v6, table, r->chain);
		if (!c) { fw_rule_free(r); s->nlines_bad++; continue; }
		r->idx = ++c->nrules;
		if (c->first < 0) c->first = s->nr;
		/* 位址家族要一致：IPv4 規則不能有冒號，反之亦然 */
		if (r->structured) {
			const char *a[2] = { r->r.src, r->r.dst };
			for (int k = 0; k < 2; k++) if (a[k][0] && (strchr(a[k], ':') != NULL) != v6) { r->structured = 0; fw_cpy(r->why, sizeof r->why, "位址家族"); }
			if (!v6 && !strcmp(r->r.proto, "icmpv6")) { r->structured = 0; fw_cpy(r->why, sizeof r->why, "icmpv6"); }
			if (v6 && !strcmp(r->r.proto, "icmp")) { r->structured = 0; fw_cpy(r->why, sizeof r->why, "icmp"); }
		}
		s->nr++;
	}
	/* 把規則依鏈排好（iptables-save 的規則本來就依鏈順序輸出，但保險起見用雜湊更新） */
	for (int i = 0; i < s->nc; i++) {
		FwChain *c = &s->c[i];
		if (c->v6 != v6) continue;
		uint64_t h = fw_hash64(c->policy, strlen(c->policy), 0);
		for (int k = 0; k < s->nr; k++) if (s->r[k].v6 == v6 && !strcmp(s->r[k].table, c->table) && !strcmp(s->r[k].chain, c->name)) h = fw_hash64(s->r[k].line, strlen(s->r[k].line), h);
		c->hash = h;
	}
	return 0;
}
const FwRule *fw_chain_rule(const FwSnap *s, const FwChain *c, int i)
{
	int seen = 0;
	if (c->first < 0) return NULL;
	for (int k = c->first; k < s->nr; k++)
		if (s->r[k].v6 == c->v6 && !strcmp(s->r[k].table, c->table) && !strcmp(s->r[k].chain, c->name)) { if (seen == i) return &s->r[k]; seen++; }
	return NULL;
}
