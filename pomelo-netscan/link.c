/* SPDX-License-Identifier: GPL-3.0-or-later */
/* link.c — 與「封包分析器」（pomelo-packets）的互相關聯（網路探索這一側）
 *
 * 契約：
 *  - 網路探索提供 `--show-device <IP|MAC>`、`--show-findings <conflicts|anomalies|packets|policy|assess>`（參數嚴格驗證，無效拒絕）。
 *  - 網路探索呼叫 `pomelo-packets --prepare --iface … [--capture-filter …] [--display-filter …] [--since …] [--until …] --note …`。
 *    只有 PATH 找得到 pomelo-packets 才顯示入口；呼叫一律用 argv 陣列（posix_spawnp），不經 shell；所有值先驗證格式；
 *    名稱類欄位清除控制字元與換行並限制長度。--prepare 絕不自動開始擷取：使用者要在封包分析器視窗內自己同意使用須知後才開始。 */
#include "ns.h"
#include <ctype.h>
#include <spawn.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>

extern char **environ;

int ns_valid_ip(const char *s)
{
	if (!s || !*s || strlen(s) > 45) return 0;
	struct in_addr a4; struct in6_addr a6;
	for (const char *p = s; *p; p++) if (!(isxdigit((unsigned char)*p) || *p == '.' || *p == ':')) return 0;
	return inet_pton(AF_INET, s, &a4) == 1 || inet_pton(AF_INET6, s, &a6) == 1;
}
int ns_valid_mac(const char *s)
{
	if (!s || strlen(s) != 17) return 0;
	for (int i = 0; i < 17; i++) { if (i % 3 == 2) { if (s[i] != ':') return 0; } else if (!isxdigit((unsigned char)s[i])) return 0; }
	return 1;
}
int ns_valid_iface(const char *s)
{
	if (!s || !*s || strlen(s) > 15) return 0;
	for (const char *p = s; *p; p++) if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '.' || *p == '-' || *p == ':')) return 0;
	return 1;
}
/* 過濾器只允許我們自己模板會產生的字元（沒有引號、分號、反引號、$、換行） */
static int valid_filter(const char *s)
{
	if (!s) return 1;
	if (strlen(s) > 200) return 0;
	for (const char *p = s; *p; p++) if (!(isalnum((unsigned char)*p) || *p == ' ' || *p == '.' || *p == ':' || *p == '_' || *p == '=' || *p == '-' || *p == '/')) return 0;
	return 1;
}
void ns_clean_note(const char *in, char *out, size_t n)
{
	size_t o = 0;
	for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p && o + 5 < n && o < 120; p++) {
		if (*p < 0x20 || *p == 0x7f) { if (o && out[o - 1] != ' ') out[o++] = ' '; continue; }
		out[o++] = (char)*p;
	}
	out[o] = 0;
	ns_utf8_fix(out);
	ns_trim(out);
}
int ns_packets_available(void)
{
	const char *path = getenv("PATH");
	if (!path) return 0;
	char *c = strdup(path), *save = NULL;
	int found = 0;
	for (char *d = strtok_r(c, ":", &save); d && !found; d = strtok_r(NULL, ":", &save)) {
		char p[1100];
		snprintf(p, sizeof p, "%s/pomelo-packets", *d ? d : ".");
		if (*d && access(p, X_OK) == 0) { struct stat st; if (!stat(p, &st) && S_ISREG(st.st_mode)) found = 1; }
	}
	free(c);
	return found;
}
static void iso(time_t t, char *o, size_t n) { struct tm tm; gmtime_r(&t, &tm); strftime(o, n, "%Y-%m-%dT%H:%M:%SZ", &tm); }
int ns_packets_prepare(const char *iface, const char *capture, const char *display, time_t since, time_t until, const char *note)
{
	if (!ns_valid_iface(iface) || !valid_filter(capture) || !valid_filter(display)) return -1;
	char clean[160], s1[40], u1[40];
	ns_clean_note(note, clean, sizeof clean);
	char *av[20];
	int k = 0;
	av[k++] = "pomelo-packets"; av[k++] = "--prepare";
	av[k++] = "--iface"; av[k++] = (char *)iface;
	if (capture && *capture) { av[k++] = "--capture-filter"; av[k++] = (char *)capture; }
	if (display && *display) { av[k++] = "--display-filter"; av[k++] = (char *)display; }
	if (since > 0 && until >= since) { iso(since, s1, sizeof s1); iso(until, u1, sizeof u1); av[k++] = "--since"; av[k++] = s1; av[k++] = "--until"; av[k++] = u1; }
	if (clean[0]) { av[k++] = "--note"; av[k++] = clean; }
	av[k] = NULL;
	pid_t pid;
	int r = posix_spawnp(&pid, "pomelo-packets", NULL, NULL, av, environ);   /* 不經 shell；不等它結束（它自己開視窗） */
	return r == 0 ? 0 : -1;
}
int ns_iface_for_ip(const NsDevs *s, const char *ip, char *iface, size_t n)
{
	iface[0] = 0;
	uint32_t t;
	if (ns_ip_parse(ip, &t) == 0) {
		struct ifaddrs *ifa, *p;
		if (getifaddrs(&ifa) == 0) {
			for (p = ifa; p; p = p->ifa_next) {
				if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET || !p->ifa_netmask || (p->ifa_flags & IFF_LOOPBACK)) continue;
				uint32_t a = ntohl(((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr), m = ntohl(((struct sockaddr_in *)p->ifa_netmask)->sin_addr.s_addr);
				if ((a & m) == (t & m) && ns_valid_iface(p->ifa_name)) { ns_cpy(iface, n, p->ifa_name); break; }
			}
			freeifaddrs(ifa);
		}
	}
	if (!iface[0] && s && s->env.iface[0] && ns_valid_iface(s->env.iface)) ns_cpy(iface, n, s->env.iface);
	return iface[0] ? 0 : -1;
}
/* 依異常類型產生 BPF（擷取）與顯示過濾；只用已驗證的 IP。回傳 1＝有產生 */
int ns_bpf_for_rule(const char *rule, const char *src, const char *dst, char *cap, size_t cn, char *disp, size_t dn)
{
	cap[0] = disp[0] = 0;
	int sip = ns_valid_ip(src), dip = ns_valid_ip(dst);
	if (!rule) return 0;
	if (!strncmp(rule, "arp-", 4)) { ns_cpy(cap, cn, "arp"); ns_cpy(disp, dn, "arp"); }
	else if (!strcmp(rule, "dhcp-starve") || !strcmp(rule, "rogue-dhcp")) { ns_cpy(cap, cn, "udp port 67 or udp port 68"); ns_cpy(disp, dn, "dhcp"); }
	else if (!strcmp(rule, "rogue-ra")) { ns_cpy(cap, cn, "icmp6"); ns_cpy(disp, dn, "icmpv6.type == 134"); }
	else if (!strcmp(rule, "stp-bpdu")) { ns_cpy(cap, cn, "stp"); ns_cpy(disp, dn, "stp"); }
	else if (!strcmp(rule, "vlan-hop")) { ns_cpy(cap, cn, "vlan"); ns_cpy(disp, dn, "vlan"); }
	else if (!strcmp(rule, "src-spoof")) { if (sip) { snprintf(cap, cn, "arp or host %s", src); snprintf(disp, dn, "arp || ip.addr == %s", src); } }
	else if (!strcmp(rule, "scan-hosts") || !strcmp(rule, "scan-ports") || !strcmp(rule, "icmp-sweep") || !strcmp(rule, "rst-ratio") || !strcmp(rule, "beacon") || !strcmp(rule, "upload-volume") || !strcmp(rule, "traffic-spike") || !strcmp(rule, "plaintext") || !strcmp(rule, "malformed")) {
		if (sip) { snprintf(cap, cn, "host %s", src); snprintf(disp, dn, "ip.addr == %s", src); }
	} else if (!strcmp(rule, "syn-flood") || !strcmp(rule, "icmp-flood") || !strcmp(rule, "udp-flood")) {
		if (dip) { snprintf(cap, cn, "host %s", dst); snprintf(disp, dn, "ip.addr == %s", dst); }
		else if (sip) { snprintf(cap, cn, "host %s", src); snprintf(disp, dn, "ip.addr == %s", src); }
	} else if (!strcmp(rule, "bcast-storm") || !strcmp(rule, "mcast-storm")) { ns_cpy(cap, cn, "broadcast or multicast"); ns_cpy(disp, dn, "eth.dst[0] & 1"); }
	return cap[0] != 0;
}
/* IP 衝突項目：過濾 arp 與該 IP */
int ns_bpf_for_ip_conflict(const char *ip, char *cap, size_t cn, char *disp, size_t dn)
{
	cap[0] = disp[0] = 0;
	if (!ns_valid_ip(ip)) return 0;
	snprintf(cap, cn, "arp or host %s", ip);
	snprintf(disp, dn, "arp || ip.addr == %s", ip);
	return 1;
}
