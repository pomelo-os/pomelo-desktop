/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sec.c — 安全總覽：網路連線、登入紀錄、防火牆、權限與設定風險、風險分數
 *
 * 全部在本機運算，不連網。看不到的東西（別的使用者的行程名稱、sudoers、shadow、防火牆規則）要管理員權限：
 * 一般掃描只讀得到的部分，管理員那一份由 pkexec 執行 /usr/libexec/pomelo/pomelo-doctor-admin（只讀）取得。 */
#include "doctor.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <glob.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>

const char *dr_sev_name(int sev)
{
	switch (sev) {
	case DR_SEV_CRIT: return _("嚴重");
	case DR_SEV_HIGH: return _("高");
	case DR_SEV_MED: return _("中");
	case DR_SEV_LOW: return _("低");
	}
	return _("資訊");
}

void dr_findings_free(DrFindings *r) { free(r->f); memset(r, 0, sizeof *r); }

static DrFinding *fnew(DrFindings *r, const char *id, int sev, int conf)
{
	if (r->n == r->cap) { r->cap = r->cap ? r->cap * 2 : 16; r->f = realloc(r->f, r->cap * sizeof *r->f); }
	DrFinding *f = &r->f[r->n++];
	memset(f, 0, sizeof *f);
	snprintf(f->id, sizeof f->id, "%s", id);
	f->sev = sev;
	f->conf = conf;
	return f;
}

void dr_sec_free(DrSecResult *r)
{
	dr_findings_free(&r->f);
	dr_socks_free(&r->socks);
	dr_logins_free(&r->logins);
	memset(r, 0, sizeof *r);
}

/* ---------------------------------------------------------------- 網路 */

void dr_socks_free(DrSocks *s) { free(s->v); memset(s, 0, sizeof *s); }


int dr_addr_scope(const char *addr)
{
	unsigned a, b, c, d;
	if (!strcmp(addr, "::1")) return 0;
	if (!strncmp(addr, "::ffff:", 7)) addr += 7;
	if (sscanf(addr, "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
		if (a == 127) return 0;
		if (a == 0) return 2;
		if (a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) || (a == 169 && b == 254) || (a == 100 && b >= 64 && b <= 127)) return 1;
		return 2;
	}
	if (!strcmp(addr, "::")) return 2;
	if (!strncasecmp(addr, "fe80:", 5) || !strncasecmp(addr, "fc", 2) || !strncasecmp(addr, "fd", 2)) return 1;
	return 2;
}

static void hex_addr(const char *h, int v6, char *out, size_t n)
{
	if (!v6) {
		unsigned a = (unsigned)strtoul(h, NULL, 16);
		struct in_addr ia = { .s_addr = a };
		inet_ntop(AF_INET, &ia, out, n);
	} else {
		struct in6_addr a6;
		for (int i = 0; i < 4; i++) {
			char w[9];
			memcpy(w, h + i * 8, 8);
			w[8] = 0;
			unsigned v = (unsigned)strtoul(w, NULL, 16);
			memcpy(&a6.s6_addr[i * 4], &v, 4);
		}
		inet_ntop(AF_INET6, &a6, out, n);
	}
}

static const char *tcp_state(int st)
{
	switch (st) {
	case 1: return "ESTABLISHED"; case 2: return "SYN_SENT"; case 3: return "SYN_RECV"; case 4: return "FIN_WAIT1"; case 5: return "FIN_WAIT2";
	case 6: return "TIME_WAIT"; case 7: return "CLOSE"; case 8: return "CLOSE_WAIT"; case 9: return "LAST_ACK"; case 10: return "LISTEN"; case 11: return "CLOSING";
	}
	return "?";
}

int dr_net_parse(const char *text, const char *proto, int v6, DrSocks *out)
{
	int before = out->n;
	int udp = !strncmp(proto, "udp", 3);
	for (const char *l = text; *l; ) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		char line[512];
		snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), l);
		l = nl ? nl + 1 : l + len;
		char la[64], ra[64], lp[8], rp[8];
		int sl, st, uid;
		unsigned long inode;
		char lh[40], rh[40];
		unsigned lport, rport;
		/* sl: local:port rem:port st tx:rx tr:tm retr uid timeout inode */
		if (sscanf(line, " %d: %39[0-9A-Fa-f]:%x %39[0-9A-Fa-f]:%x %x %*s %*s %*s %d %*s %lu", &sl, lh, &lport, rh, &rport, &st, &uid, &inode) != 8) continue;
		(void)lp; (void)rp;
		hex_addr(lh, v6, la, sizeof la);
		hex_addr(rh, v6, ra, sizeof ra);
		if (out->n == out->cap) { out->cap = out->cap ? out->cap * 2 : 64; out->v = realloc(out->v, out->cap * sizeof *out->v); }
		DrSock *s = &out->v[out->n++];
		memset(s, 0, sizeof *s);
		snprintf(s->proto, sizeof s->proto, "%s", proto);
		snprintf(s->laddr, sizeof s->laddr, "%s", la);
		snprintf(s->raddr, sizeof s->raddr, "%s", ra);
		s->lport = (int)lport; s->rport = (int)rport; s->uid = uid; s->inode = inode; s->pid = -1;
		if (udp) { s->listen = (st == 7 && rport == 0); snprintf(s->state, sizeof s->state, "%s", s->listen ? "LISTEN" : "ESTABLISHED"); }
		else { snprintf(s->state, sizeof s->state, "%s", tcp_state(st)); s->listen = st == 10; }
		if (s->listen) s->scope = dr_addr_scope(la);
		else s->scope = dr_addr_scope(ra) == 2 ? 3 : dr_addr_scope(ra);
		if (!s->listen && !udp && st != 1 && st != 2 && st != 8) { out->n--; continue; }   /* TIME_WAIT 之類的不列 */
		if (udp && !s->listen && rport == 0) { out->n--; continue; }
	}
	return out->n - before;
}

/* inode → 行程（只讀得到自己的；root 才看得到全部） */
typedef struct { unsigned long inode; int pid; char comm[24]; } InodeMap;

static int build_inode_map(InodeMap **out)
{
	InodeMap *v = NULL;
	int n = 0, cap = 0;
	char p[300];
	DIR *d = opendir(dr_path(p, sizeof p, "/proc"));
	if (!d) { *out = NULL; return 0; }
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
		char fdp[400];
		snprintf(fdp, sizeof fdp, "%s/proc/%s/fd", dr_root(), e->d_name);
		DIR *fd = opendir(fdp);
		if (!fd) continue;
		char comm[24] = "";
		int got_comm = 0;
		struct dirent *f;
		while ((f = readdir(fd))) {
			if (f->d_name[0] == '.') continue;
			char lp[500], tgt[100];
			snprintf(lp, sizeof lp, "%s/%s", fdp, f->d_name);
			ssize_t k = readlink(lp, tgt, sizeof tgt - 1);
			if (k < 9) continue;
			tgt[k] = 0;
			if (strncmp(tgt, "socket:[", 8)) continue;
			if (!got_comm) {
				char cp[400];
				snprintf(cp, sizeof cp, "%s/proc/%s/comm", dr_root(), e->d_name);
				char *c = dr_slurp(cp, NULL);
				if (c) { snprintf(comm, sizeof comm, "%.*s", (int)strcspn(c, "\n"), c); free(c); }
				got_comm = 1;
			}
			if (n == cap) { cap = cap ? cap * 2 : 128; v = realloc(v, cap * sizeof *v); }
			v[n].inode = strtoul(tgt + 8, NULL, 10);
			v[n].pid = atoi(e->d_name);
			snprintf(v[n].comm, sizeof v[n].comm, "%s", comm);
			n++;
		}
		closedir(fd);
	}
	closedir(d);
	*out = v;
	return n;
}

int dr_net_collect(DrSocks *out, int *unresolved, int light)
{
	static const struct { const char *f, *proto; int v6; } src[] = {
		{ "/proc/net/tcp", "tcp", 0 }, { "/proc/net/tcp6", "tcp6", 1 }, { "/proc/net/udp", "udp", 0 }, { "/proc/net/udp6", "udp6", 1 },
	};
	for (size_t i = 0; i < LEN(src); i++) {
		char p[300];
		char *t = dr_slurp(dr_path(p, sizeof p, src[i].f), NULL);
		if (!t) continue;
		dr_net_parse(t, src[i].proto, src[i].v6, out);
		free(t);
	}
	int unres = 0;
	if (!light) {
		InodeMap *m;
		int nm = build_inode_map(&m);
		for (int i = 0; i < out->n; i++) {
			DrSock *s = &out->v[i];
			for (int k = 0; k < nm; k++) if (m[k].inode == s->inode && s->inode) { s->pid = m[k].pid; snprintf(s->proc, sizeof s->proc, "%s", m[k].comm); break; }
			if (s->pid < 0) unres++;
		}
		free(m);
	} else unres = out->n;
	if (unresolved) *unresolved = unres;
	return out->n;
}

static const char *port_name(int port)
{
	switch (port) {
	case 22: return "ssh"; case 25: return "smtp"; case 53: return "dns"; case 80: return "http"; case 111: return "rpcbind"; case 123: return "ntp";
	case 139: case 445: return "smb"; case 443: return "https"; case 631: return "cups"; case 3306: return "mysql"; case 5432: return "postgres";
	case 5353: return "mdns"; case 6379: return "redis"; case 8080: return "http-alt"; case 27017: return "mongodb"; case 3389: return "rdp"; case 5900: return "vnc";
	case 9200: return "elasticsearch"; case 2375: return "docker"; case 11211: return "memcached";
	}
	return NULL;
}

/* ---------------------------------------------------------------- 防火牆 */

static void add_sum(DrFirewall *fw, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void add_sum(DrFirewall *fw, const char *fmt, ...)
{
	size_t l = strlen(fw->summary);
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(fw->summary + l, sizeof fw->summary - l, fmt, ap);
	va_end(ap);
}

int dr_parse_ufw(const char *st, DrFirewall *fw)
{
	snprintf(fw->kind, sizeof fw->kind, "ufw");
	const char *s = strstr(st, "Status:");
	if (!s) return -1;
	fw->active = !strncmp(s + 8, "active", 6);
	fw->enabled = fw->active;
	fw->summary[0] = 0;
	if (!fw->active) { add_sum(fw, "%s", _("ufw 已安裝但是沒有啟用。")); return 0; }
	const char *d = strstr(st, "Default:");
	if (d) {
		char line[200];
		snprintf(line, sizeof line, "%.*s", (int)strcspn(d, "\n"), d);
		int deny_in = strstr(line, "deny (incoming)") || strstr(line, "reject (incoming)");
		add_sum(fw, "%s", deny_in ? _("預設擋掉所有進來的連線、允許出去的連線。") : _("預設允許進來的連線（只擋有設定的）。"));
	}
	int nr = 0;
	char ports[300] = "";
	for (const char *l = strstr(st, "--"); l && *l; ) {
		const char *nl = strchr(l, '\n');
		if (!nl) break;
		l = nl + 1;
		char to[80], act[40], from[80];
		char line[300];
		snprintf(line, sizeof line, "%.*s", (int)strcspn(l, "\n"), l);
		if (!line[0]) continue;
		if (sscanf(line, "%79s %39s", to, act) != 2) continue;
		if (!strcmp(act, "ALLOW")) {
			const char *fr = strstr(line, "ALLOW");
			fr += 5;
			if (!strncmp(fr, " IN", 3)) fr += 3;
			while (*fr == ' ') fr++;
			snprintf(from, sizeof from, "%s", fr);
			if (!strncmp(to, "Anywhere", 8)) continue;
			size_t pl = strlen(ports);
			if (!strncmp(from, "Anywhere", 8)) snprintf(ports + pl, sizeof ports - pl, "%s%s", pl ? "、" : "", to);
			else snprintf(ports + pl, sizeof ports - pl, "%s%s（%s）", pl ? "、" : "", to, from);
			nr++;
		}
	}
	fw->ports_open = nr;
	if (nr) add_sum(fw, _("開放：%s。"), ports); else add_sum(fw, "%s", _("沒有開放任何埠。"));
	return 0;
}

int dr_parse_firewalld(const char *t, DrFirewall *fw)
{
	snprintf(fw->kind, sizeof fw->kind, "firewalld");
	fw->summary[0] = 0;
	const char *z = strstr(t, "(active)");
	if (!z) return -1;
	fw->active = fw->enabled = 1;
	char zone[48];
	const char *ls = t;
	while (*ls == '\n' || *ls == ' ') ls++;
	snprintf(zone, sizeof zone, "%.*s", (int)strcspn(ls, " \n"), ls);
	const char *sv = strstr(t, "services:"), *pt = strstr(t, "\n  ports:");
	char services[200] = "", ports[200] = "";
	if (sv) snprintf(services, sizeof services, "%.*s", (int)strcspn(sv + 9, "\n"), sv + 9);
	if (pt) snprintf(ports, sizeof ports, "%.*s", (int)strcspn(pt + 9, "\n"), pt + 9);
	char *a = services; while (*a == ' ') a++;
	char *b = ports; while (*b == ' ') b++;
	add_sum(fw, _("區域「%s」。"), zone);
	if (*a) add_sum(fw, _("開放服務：%s。"), a);
	if (*b) add_sum(fw, _("開放埠：%s。"), b);
	if (!*a && !*b) add_sum(fw, "%s", _("沒有開放任何服務。"));
	int n = 0;
	for (char *q = a; *q; q++) if (*q == ' ') n++;
	fw->ports_open = (*a ? 1 + n : 0) + (*b ? 1 : 0);
	return 0;
}

int dr_parse_nft(const char *t, DrFirewall *fw)
{
	snprintf(fw->kind, sizeof fw->kind, "nftables");
	fw->summary[0] = 0;
	if (!strstr(t, "table")) { fw->active = 0; add_sum(fw, "%s", _("nftables 沒有任何規則。")); return 0; }
	int rules = 0, drop_in = 0;
	for (const char *l = t; *l; ) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		char line[300];
		snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), l);
		l = nl ? nl + 1 : l + len;
		if (strstr(line, "hook input") && (strstr(line, "policy drop") || strstr(line, "policy reject"))) drop_in = 1;
		if ((strstr(line, " accept") || strstr(line, " drop") || strstr(line, " reject")) && !strstr(line, "policy") && !strstr(line, "hook")) rules++;
	}
	fw->active = rules > 0 || drop_in;
	fw->enabled = fw->active;
	add_sum(fw, _("%d 條規則；進來的連線預設：%s。"), rules, drop_in ? _("擋掉") : _("放行（只擋有設定的）"));
	return 0;
}

int dr_parse_iptables(const char *t, DrFirewall *fw)
{
	snprintf(fw->kind, sizeof fw->kind, "iptables");
	fw->summary[0] = 0;
	int rules = 0, drop_in = 0;
	char acc[200] = "";
	for (const char *l = t; *l; ) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		char line[300];
		snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), l);
		l = nl ? nl + 1 : l + len;
		if (!strncmp(line, ":INPUT DROP", 11) || !strncmp(line, ":INPUT REJECT", 13)) drop_in = 1;
		if (!strncmp(line, "-A INPUT", 8)) {
			rules++;
			const char *dp = strstr(line, "--dport ");
			if (dp && strstr(line, "ACCEPT") && strlen(acc) < 150) {
				char port[16];
				sscanf(dp + 8, "%15s", port);
				size_t al = strlen(acc);
				snprintf(acc + al, sizeof acc - al, "%s%s", al ? "、" : "", port);
			}
		}
	}
	fw->active = drop_in || rules > 0;
	fw->enabled = fw->active;
	add_sum(fw, _("INPUT 預設：%s；%d 條規則。"), drop_in ? _("擋掉") : _("放行"), rules);
	if (acc[0]) add_sum(fw, _("放行的埠：%s。"), acc);
	return 0;
}

static int sysd_active(const char *unit)
{
	if (!dr_have("systemctl")) return 0;
	const char *av[] = { "systemctl", "is-active", unit, NULL };
	char *o = dr_cmd(av, 1500);
	int a = o && !strncmp(o, "active", 6);
	free(o);
	return a;
}

int dr_firewall_detect(DrFirewall *fw, int allow_cmd)
{
	memset(fw, 0, sizeof *fw);
	char p[300];
	/* ufw：設定檔可以直接讀；規則要管理員 */
	char *t = dr_slurp(dr_path(p, sizeof p, "/etc/ufw/ufw.conf"), NULL);
	if (t) {
		int en = 0;
		for (char *l = t; *l; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			if (!strncmp(l, "ENABLED=", 8) && !strncasecmp(l + 8, "yes", 3)) en = 1;
			if (!nl) break;
			l = nl + 1;
		}
		free(t);
		snprintf(fw->kind, sizeof fw->kind, "ufw");
		fw->enabled = en; fw->active = en;
		snprintf(fw->summary, sizeof fw->summary, "%s", en ? _("ufw 已啟用（規則內容要管理員權限才看得到）。") : _("ufw 已安裝但是沒有啟用。"));
		if (en) return 1;
	}
	/* firewalld */
	int fwd = access(dr_path(p, sizeof p, "/run/firewalld.pid"), F_OK) == 0;
	if (allow_cmd && !fwd) fwd = sysd_active("firewalld");
	if (fwd) {
		snprintf(fw->kind, sizeof fw->kind, "firewalld");
		fw->active = fw->enabled = 1;
		snprintf(fw->summary, sizeof fw->summary, "%s", _("firewalld 執行中。"));
		if (allow_cmd && dr_have("firewall-cmd")) {
			const char *av[] = { "firewall-cmd", "--list-all", NULL };
			char *o = dr_cmd(av, 3000);
			if (o) { DrFirewall tmp; memset(&tmp, 0, sizeof tmp); if (dr_parse_firewalld(o, &tmp) == 0) { snprintf(fw->summary, sizeof fw->summary, "%s", tmp.summary); fw->ports_open = tmp.ports_open; } free(o); }
		}
		return 1;
	}
	/* nftables／iptables：沒有 root 看不到規則，只能知道有沒有載入 */
	if (allow_cmd && sysd_active("nftables")) {
		snprintf(fw->kind, sizeof fw->kind, "nftables");
		fw->active = fw->enabled = 1;
		snprintf(fw->summary, sizeof fw->summary, "%s", _("nftables 服務執行中（規則內容要管理員權限才看得到）。"));
		return 1;
	}
	t = dr_slurp(dr_path(p, sizeof p, "/proc/net/ip_tables_names"), NULL);
	if (t && t[0]) {
		snprintf(fw->kind, sizeof fw->kind, "iptables");
		fw->enabled = 1;
		fw->active = strstr(t, "filter") != NULL;
		snprintf(fw->summary, sizeof fw->summary, "%s", _("核心載入了 iptables（規則內容要管理員權限才看得到）。"));
		free(t);
		/* 載入了但看不到規則：不能斷定有擋東西，保守算「不確定」＝active 0 */
		fw->active = 0;
		return 0;
	}
	free(t);
	if (!fw->kind[0]) snprintf(fw->kind, sizeof fw->kind, "none");
	if (strcmp(fw->kind, "ufw")) snprintf(fw->summary, sizeof fw->summary, "%s", _("沒有偵測到任何防火牆。"));
	return 0;
}

/* ---------------------------------------------------------------- 設定檔解析 */

static int yesno(const char *v)
{
	if (!strncasecmp(v, "yes", 3)) return 1;
	if (!strncasecmp(v, "no", 2)) return 0;
	if (!strncasecmp(v, "prohibit-password", 17) || !strncasecmp(v, "without-password", 16)) return 2;
	if (!strncasecmp(v, "forced-commands-only", 20)) return 3;
	return -1;
}

/* 第一個出現的值勝出（sshd 的規則）；Match 區塊之後的略過 */
int dr_parse_sshd(const char *text, int *root_login, int *password_auth, int *empty_pw)
{
	*root_login = *password_auth = *empty_pw = -1;
	int inmatch = 0;
	for (const char *l = text; *l; ) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		char line[400];
		snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), l);
		l = nl ? nl + 1 : l + len;
		char *p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (*p == '#' || !*p) continue;
		char key[64], val[64];
		if (sscanf(p, "%63s %63s", key, val) != 2) continue;
		if (!strcasecmp(key, "Match")) { inmatch = 1; continue; }
		if (inmatch) continue;
		if (!strcasecmp(key, "PermitRootLogin") && *root_login < 0) *root_login = yesno(val);
		else if (!strcasecmp(key, "PasswordAuthentication") && *password_auth < 0) *password_auth = yesno(val);
		else if (!strcasecmp(key, "PermitEmptyPasswords") && *empty_pw < 0) *empty_pw = yesno(val);
	}
	return 0;
}

int dr_parse_sudoers_nopasswd(const char *text, char (*out)[160], int max)
{
	int n = 0;
	for (const char *l = text; *l && n < max; ) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		char line[400];
		snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), l);
		l = nl ? nl + 1 : l + len;
		char *p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (*p == '#' || !*p) continue;
		if (!strstr(p, "NOPASSWD")) continue;
		if (!strncmp(p, "Defaults", 8)) continue;
		char who[100];
		sscanf(p, "%99s", who);
		snprintf(out[n++], 160, "%s", who);
	}
	return n;
}

int dr_parse_shadow_empty(const char *text, char (*out)[48], int max)
{
	int n = 0;
	for (const char *l = text; *l && n < max; ) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		const char *c1 = memchr(l, ':', len);
		if (c1) {
			const char *c2 = memchr(c1 + 1, ':', len - (c1 + 1 - l));
			if (c2 && c2 == c1 + 1) snprintf(out[n++], 48, "%.*s", (int)(c1 - l < 47 ? c1 - l : 47), l);   /* 密碼欄是空的 */
		}
		l = nl ? nl + 1 : l + len;
	}
	return n;
}

int dr_parse_shadow_expired(const char *text, long today, char (*out)[48], int max)
{
	int n = 0;
	for (const char *l = text; *l && n < max; ) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		char line[300];
		snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), l);
		l = nl ? nl + 1 : l + len;
		char *f[9] = { 0 };
		int k = 0;
		char *q = line;
		while (k < 9) { f[k++] = q; char *c = strchr(q, ':'); if (!c) break; *c = 0; q = c + 1; }
		if (k < 8 || !f[7] || !f[7][0]) continue;
		long exp = atol(f[7]);
		if (exp > 0 && exp < today && f[1] && f[1][0] != '!' && f[1][0] != '*') snprintf(out[n++], 48, "%s", f[0]);
	}
	return n;
}

/* ---------------------------------------------------------------- setuid 基準 */

static int su_n, su_max, su_depth;
static char (*su_out)[200];
static struct timespec su_t0;
static int su_cb(const char *path, const struct stat *sb, int flag, struct FTW *f)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	if (t.tv_sec - su_t0.tv_sec >= 3) return FTW_STOP;   /* 最多找 3 秒 */
	if (flag == FTW_D || flag == FTW_DNR) return f->level >= su_depth ? FTW_SKIP_SUBTREE : FTW_CONTINUE;
	if (flag == FTW_F && (sb->st_mode & S_ISUID) && su_n < su_max) snprintf(su_out[su_n++], 200, "%s", path);
	return FTW_CONTINUE;
}

int dr_setuid_scan(char (*out)[200], int max)
{
	su_n = 0; su_max = max; su_out = out;
	clock_gettime(CLOCK_MONOTONIC, &su_t0);
	/* 系統目錄走到底；使用者可寫的地方（家目錄、暫存）只看前幾層，免得掃整個家目錄 */
	static const struct { const char *d; int depth; } dirs[] = {
		{ "/usr/bin", 2 }, { "/usr/sbin", 2 }, { "/bin", 2 }, { "/sbin", 2 }, { "/usr/lib", 6 }, { "/usr/libexec", 4 }, { "/usr/local", 6 }, { "/opt", 5 },
		{ "/snap/bin", 2 }, { "/tmp", 3 }, { "/var/tmp", 3 }, { "/home", 3 },
	};
	for (size_t i = 0; i < LEN(dirs); i++) {
		char p[300];
		dr_path(p, sizeof p, dirs[i].d);
		struct stat st;
		su_depth = dirs[i].depth;
		if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode)) nftw(p, su_cb, 16, FTW_PHYS | FTW_MOUNT | FTW_ACTIONRETVAL);
	}
	return su_n;
}

int dr_setuid_known(const char *path) { (void)path; return 0; }

/* 第一次執行時建立基準（信任當下的狀態）；之後回傳新增的檔案。create＝0 時只比對不建立 */
int dr_setuid_compare(const char *dir, char (*added)[200], int max, int create)
{
	static char cur[400][200];
	int n = dr_setuid_scan(cur, 400);
	char p[600];
	snprintf(p, sizeof p, "%s/setuid.base", dir);
	char *base = dr_slurp(p, NULL);
	if (!base) {
		if (create) {
			FILE *f = fopen(p, "w");
			if (f) { for (int i = 0; i < n; i++) fprintf(f, "%s\n", cur[i]); fclose(f); }
		}
		return -1;   /* 剛建立基準 */
	}
	int na = 0;
	for (int i = 0; i < n && na < max; i++) {
		char needle[210];
		snprintf(needle, sizeof needle, "\n%s\n", cur[i]);
		char *hay = malloc(strlen(base) + 3);
		sprintf(hay, "\n%s", base);
		if (!strstr(hay, needle)) snprintf(added[na++], 200, "%s", cur[i]);
		free(hay);
	}
	free(base);
	return na;
}

/* ---------------------------------------------------------------- 讀日誌 */

static char *read_tail(const char *path, long maxb)
{
	FILE *f = fopen(path, "r");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	long start = sz > maxb ? sz - maxb : 0;
	fseek(f, start, SEEK_SET);
	char *b = malloc(maxb + 2);
	size_t n = fread(b, 1, maxb, f);
	b[n] = 0;
	fclose(f);
	if (start) { char *nl = strchr(b, '\n'); if (nl) memmove(b, nl + 1, strlen(nl)); }
	return b;
}

static int load_logins(DrSecResult *r, int light)
{
	char p[300];
	static const struct { const char *f; int src; } logs[] = { { "/var/log/auth.log", 1 }, { "/var/log/secure", 2 } };
	for (size_t i = 0; i < LEN(logs); i++) {
		char *t = read_tail(dr_path(p, sizeof p, logs[i].f), 3 << 20);
		if (t) {
			struct tm tm; time_t now = time(NULL); localtime_r(&now, &tm);
			dr_parse_authlog(t, 0, &r->logins);
			free(t);
			r->log_source = logs[i].src;
			return 1;
		}
	}
	/* 沒有檔案（Debian 13、Fedora 沒裝 rsyslog）：問 journald */
	if (dr_have("journalctl") && !getenv("POMELO_DOCTOR_NOSYSTEMD")) {
		const char *av[] = { "journalctl", "-q", "--no-pager", "-o", "short-iso", "--since", "-7d", "-t", "sshd", "-t", "sshd-session", "-t", "sudo", "-t", "login", NULL };
		char *o = dr_cmd(av, light ? 1500 : 6000);
		if (o) { dr_parse_authlog(o, 0, &r->logins); free(o); r->log_source = 3; return 1; }
	}
	return 0;
}

/* ---------------------------------------------------------------- 管理員那一份 */

/* 以 root 執行（--admin-scan）：輸出 tag<Tab>內容；pomelo-doctor-admin 會 exec 它 */
int dr_admin_scan(FILE *f)
{
	char p[300];
	char *t = dr_slurp(dr_path(p, sizeof p, "/etc/shadow"), NULL);
	if (t) {
		char out[32][48];
		int n = dr_parse_shadow_empty(t, out, 32);
		for (int i = 0; i < n; i++) fprintf(f, "empty_pw\t%s\n", out[i]);
		n = dr_parse_shadow_expired(t, (long)(time(NULL) / DR_DAY), out, 32);
		for (int i = 0; i < n; i++) fprintf(f, "expired\t%s\n", out[i]);
		free(t);
	}
	glob_t g;
	char pat[300];
	const char *pats[] = { "/etc/sudoers", "/etc/sudoers.d/*" };
	for (int k = 0; k < 2; k++) {
		dr_path(pat, sizeof pat, pats[k]);
		if (glob(pat, 0, NULL, &g) == 0) {
			for (size_t i = 0; i < g.gl_pathc; i++) {
				char *s = dr_slurp(g.gl_pathv[i], NULL);
				if (!s) continue;
				char out[16][160];
				int n = dr_parse_sudoers_nopasswd(s, out, 16);
				for (int j = 0; j < n; j++) fprintf(f, "nopasswd\t%s\n", out[j]);
				free(s);
			}
			globfree(&g);
		}
	}
	/* 防火牆規則 */
	if (!*dr_root()) {
		const char *ufw[] = { "ufw", "status", "verbose", NULL };
		const char *nft[] = { "nft", "list", "ruleset", NULL };
		const char *ipt[] = { "iptables-save", NULL };
		const char *const *cmds[] = { ufw, nft, ipt };
		const char *names[] = { "ufw", "nft", "iptables" };
		for (int i = 0; i < 3; i++) {
			if (!dr_have(cmds[i][0])) continue;
			char *o = dr_cmd(cmds[i], 4000);
			if (!o) continue;
			fprintf(f, "fw_begin\t%s\n", names[i]);
			fputs(o, f);
			fprintf(f, "\nfw_end\t%s\n", names[i]);
			free(o);
		}
	}
	/* 完整的連線對應（root 看得到全部行程） */
	DrSocks s = { 0 };
	int un;
	dr_net_collect(&s, &un, 0);
	for (int i = 0; i < s.n; i++) {
		const DrSock *k = &s.v[i];
		fprintf(f, "sock\t%s\t%s\t%d\t%s\t%d\t%s\t%d\t%d\t%s\t%d\n", k->proto, k->laddr, k->lport, k->raddr, k->rport, k->state, k->uid, k->pid, k->proc[0] ? k->proc : "-", k->listen);
	}
	dr_socks_free(&s);
	/* 登入日誌（一般使用者讀不到的話） */
	const char *logs[] = { "/var/log/auth.log", "/var/log/secure" };
	int got = 0;
	for (int i = 0; i < 2 && !got; i++) {
		char *tl = read_tail(dr_path(p, sizeof p, logs[i]), 3 << 20);
		if (tl) { fprintf(f, "authlog_begin\n%s\nauthlog_end\n", tl); free(tl); got = 1; }
	}
	if (!got && !*dr_root() && dr_have("journalctl")) {
		const char *av[] = { "journalctl", "-q", "--no-pager", "-o", "short-iso", "--since", "-7d", "-t", "sshd", "-t", "sshd-session", "-t", "sudo", "-t", "login", NULL };
		char *o = dr_cmd(av, 8000);
		if (o) { fprintf(f, "authlog_begin\n%s\nauthlog_end\n", o); free(o); }
	}
	fprintf(f, "done\t1\n");
	return 0;
}

typedef struct {
	char nopasswd[16][160]; int nnp;
	char empty[16][48]; int nempty;
	char expired[16][48]; int nexp;
	char fw_text[3][4096]; int have_fw[3];
	DrSocks socks; int have_socks;
	char *authlog;
	int ok;
} AdminData;

static void admin_free(AdminData *a) { dr_socks_free(&a->socks); free(a->authlog); memset(a, 0, sizeof *a); }

static void admin_parse(const char *text, AdminData *a)
{
	int infw = -1, inlog = 0;
	size_t logl = 0, logcap = 0;
	for (const char *l = text; *l; ) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		char line[1024];
		snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), l);
		l = nl ? nl + 1 : l + len;
		if (inlog) {
			if (!strcmp(line, "authlog_end")) { inlog = 0; continue; }
			size_t ll = strlen(line);
			if (logl + ll + 2 > logcap) { logcap = (logl + ll + 2) * 2; a->authlog = realloc(a->authlog, logcap); }
			memcpy(a->authlog + logl, line, ll); a->authlog[logl + ll] = '\n'; logl += ll + 1; a->authlog[logl] = 0;
			continue;
		}
		if (!strcmp(line, "authlog_begin")) { inlog = 1; continue; }
		if (infw >= 0) {
			if (!strncmp(line, "fw_end\t", 7)) { infw = -1; continue; }
			size_t ll = strlen(a->fw_text[infw]);
			if (ll + strlen(line) + 2 < sizeof a->fw_text[0]) snprintf(a->fw_text[infw] + ll, sizeof a->fw_text[0] - ll, "%s\n", line);
			continue;
		}
		char *tab = strchr(line, '\t');
		if (!tab) continue;
		*tab = 0;
		const char *v = tab + 1;
		if (!strcmp(line, "empty_pw") && a->nempty < 16) snprintf(a->empty[a->nempty++], 48, "%s", v);
		else if (!strcmp(line, "expired") && a->nexp < 16) snprintf(a->expired[a->nexp++], 48, "%s", v);
		else if (!strcmp(line, "nopasswd") && a->nnp < 16) snprintf(a->nopasswd[a->nnp++], 160, "%s", v);
		else if (!strcmp(line, "fw_begin")) infw = !strcmp(v, "ufw") ? 0 : !strcmp(v, "nft") ? 1 : 2, a->have_fw[infw] = 1;
		else if (!strcmp(line, "sock")) {
			DrSock s;
			memset(&s, 0, sizeof s);
			char proto[8], la[64], ra[64], st[16], pr[32];
			int lp, rp, uid, pid, ls;
			if (sscanf(v, "%7s %63s %d %63s %d %15s %d %d %31s %d", proto, la, &lp, ra, &rp, st, &uid, &pid, pr, &ls) == 10) {
				snprintf(s.proto, sizeof s.proto, "%s", proto); snprintf(s.laddr, sizeof s.laddr, "%s", la); snprintf(s.raddr, sizeof s.raddr, "%s", ra);
				snprintf(s.state, sizeof s.state, "%s", st); snprintf(s.proc, sizeof s.proc, "%s", strcmp(pr, "-") ? pr : "");
				s.lport = lp; s.rport = rp; s.uid = uid; s.pid = pid; s.listen = ls;
				s.scope = ls ? dr_addr_scope(la) : (dr_addr_scope(ra) == 2 ? 3 : dr_addr_scope(ra));
				if (a->socks.n == a->socks.cap) { a->socks.cap = a->socks.cap ? a->socks.cap * 2 : 64; a->socks.v = realloc(a->socks.v, a->socks.cap * sizeof *a->socks.v); }
				a->socks.v[a->socks.n++] = s;
				a->have_socks = 1;
			}
		} else if (!strcmp(line, "done")) a->ok = 1;
	}
}

static int run_admin(AdminData *a)
{
	memset(a, 0, sizeof *a);
	const char *override = getenv("POMELO_DOCTOR_ADMIN");   /* 測試用：整條指令（用 sh -c 執行），例如「env POMELO_DOCTOR_ROOT=… pomelo-doctor --admin-scan」 */
	char *out;
	if (override && *override) { const char *av[] = { "sh", "-c", override, NULL }; out = dr_cmd(av, 60000); }
	else {
		const char *av[] = { "pkexec", "/usr/libexec/pomelo/pomelo-doctor-admin", NULL };
		out = dr_cmd(av, 120000);
	}
	if (!out) return -1;
	admin_parse(out, a);
	free(out);
	return a->ok ? 0 : -1;
}

/* ---------------------------------------------------------------- 掃描與風險分數 */

int dr_risk_score(const DrFindings *f)
{
	int sum = 0;
	for (int i = 0; i < f->n; i++) {
		switch (f->f[i].sev) {
		case DR_SEV_CRIT: sum += 40; break;
		case DR_SEV_HIGH: sum += 20; break;
		case DR_SEV_MED: sum += 8; break;
		case DR_SEV_LOW: sum += 2; break;
		}
	}
	return sum > 100 ? 100 : sum;
}

const char *dr_risk_name(int risk)
{
	return risk >= 75 ? _("嚴重") : risk >= 50 ? _("高") : risk >= 25 ? _("中") : _("低");
}

static void join_ports(const DrSocks *s, int scope, char *out, size_t n, int *count)
{
	out[0] = 0;
	int c = 0;
	int seen[64], ns = 0;
	for (int i = 0; i < s->n; i++) {
		const DrSock *k = &s->v[i];
		if (!k->listen || k->scope != scope) continue;
		int dup = 0;
		for (int j = 0; j < ns; j++) if (seen[j] == k->lport) dup = 1;
		if (dup || ns >= 64) continue;
		seen[ns++] = k->lport;
		c++;
		size_t l = strlen(out);
		if (l + 60 < n) {
			const char *pn = k->proc[0] ? k->proc : port_name(k->lport);
			if (pn) snprintf(out + l, n - l, "%s%s（%d）", l ? "、" : "", pn, k->lport);
			else snprintf(out + l, n - l, "%s%d", l ? "、" : "", k->lport);
		}
	}
	*count = c;
}

static int stat_mode(const char *path, mode_t *m)
{
	char p[400];
	struct stat st;
	if (stat(dr_path(p, sizeof p, path), &st)) return -1;
	*m = st.st_mode;
	return 0;
}

static void read_sshd(int *rl, int *pa, int *ep, int *exists)
{
	char p[300];
	char all[16384] = "";
	size_t len = 0;
	glob_t g;
	*exists = access(dr_path(p, sizeof p, "/etc/ssh/sshd_config"), F_OK) == 0;
	if (glob(dr_path(p, sizeof p, "/etc/ssh/sshd_config.d/*.conf"), 0, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc; i++) { char *t = dr_slurp(g.gl_pathv[i], NULL); if (t) { len += snprintf(all + len, sizeof all - len, "%s\n", t); free(t); } }
		globfree(&g);
	}
	char *t = dr_slurp(dr_path(p, sizeof p, "/etc/ssh/sshd_config"), NULL);
	if (t) { snprintf(all + len, sizeof all - len, "%s\n", t); free(t); }
	dr_parse_sshd(all, rl, pa, ep);
}

static int sshd_public(const DrSocks *s)
{
	for (int i = 0; i < s->n; i++) if (s->v[i].listen && s->v[i].lport == 22 && s->v[i].scope == 2 && !strncmp(s->v[i].proto, "tcp", 3)) return 1;
	return 0;
}

static int sshd_running(const DrSocks *s)
{
	for (int i = 0; i < s->n; i++) if (s->v[i].listen && s->v[i].lport == 22 && !strncmp(s->v[i].proto, "tcp", 3)) return 1;
	return 0;
}

static void authkeys_check(const char *dir, DrSecResult *r, DrLoginStat *ls)
{
	const char *home = getenv("HOME");
	if (!home || !dir) return;
	char p[600];
	snprintf(p, sizeof p, "%s/.ssh/authorized_keys", home);
	char *cur = dr_slurp(p, NULL);
	char bp[600];
	snprintf(bp, sizeof bp, "%s/authkeys.base", dir);
	char *base = dr_slurp(bp, NULL);
	if (!cur) { free(base); return; }
	if (!base) { FILE *f = fopen(bp, "w"); if (f) { fputs(cur, f); fclose(f); } free(cur); return; }
	int nn = 0;
	char first[100] = "";
	for (char *l = cur; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		if (*l && *l != '#') {
			char needle[1200];
			snprintf(needle, sizeof needle, "%s", l);
			if (!strstr(base, needle)) {
				nn++;
				if (!first[0]) {
					/* 只顯示金鑰類型與註解（最後一欄），不顯示金鑰本體 */
					char type[40] = "", key[8] = "", com[80] = "";
					sscanf(l, "%39s %7s %79s", type, key, com);
					snprintf(first, sizeof first, "%s %s", type, com);
				}
			}
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(cur); free(base);
	ls->newkeys = nn;
	if (nn) {
		DrFinding *f = fnew(&r->f, "sec.keys.new", DR_SEC_LIGHT ? DR_SEV_MED : DR_SEV_MED, 80);
		snprintf(f->title, sizeof f->title, _("有 %d 把新的 SSH 金鑰（authorized_keys）"), nn);
		snprintf(f->evidence, sizeof f->evidence, _("新增：%s%s"), first, nn > 1 ? _(" 等") : "");
		snprintf(f->why, sizeof f->why, "%s", _("有了金鑰，持有的人不用密碼就能登入你的帳號。不是你加的就要警覺。"));
		snprintf(f->advice, sizeof f->advice, "%s", _("確認是自己加的；不是的話刪掉 ~/.ssh/authorized_keys 裡那一行，並檢查有沒有被入侵。"));
	}
}

/* 入侵檢查的高嚴重度項目併進待辦清單（intrusion/intrusion.c；沒有連結入侵檢查的建置，例如單元測試，這個符號是空的） */
extern int intr_merge_last(DrFindings *sec) __attribute__((weak));

void dr_security_scan(DrSecResult *r, int flags)
{
	memset(&r->f, 0, sizeof r->f);
	int light = flags & DR_SEC_LIGHT;
	const char *dir = dr_dir();
	AdminData ad;
	int have_admin = 0;
	if (flags & DR_SEC_ADMIN) have_admin = run_admin(&ad) == 0;
	else memset(&ad, 0, sizeof ad);

	/* 網路 */
	if (have_admin && ad.have_socks) { r->socks = ad.socks; memset(&ad.socks, 0, sizeof ad.socks); r->unresolved = 0; }
	else dr_net_collect(&r->socks, &r->unresolved, light);
	dr_firewall_detect(&r->fw, !light);
	if (have_admin) {
		DrFirewall tmp;
		if (ad.have_fw[0]) { memset(&tmp, 0, sizeof tmp); if (dr_parse_ufw(ad.fw_text[0], &tmp) == 0) r->fw = tmp; }
		else if (ad.have_fw[1] && !r->fw.active) { memset(&tmp, 0, sizeof tmp); if (dr_parse_nft(ad.fw_text[1], &tmp) == 0 && tmp.active) r->fw = tmp; }
		else if (ad.have_fw[2] && !r->fw.active) { memset(&tmp, 0, sizeof tmp); if (dr_parse_iptables(ad.fw_text[2], &tmp) == 0 && tmp.active) r->fw = tmp; }
	}
	char pub[400], lan[300];
	int npub = 0, nlan = 0;
	join_ports(&r->socks, 2, pub, sizeof pub, &npub);
	join_ports(&r->socks, 1, lan, sizeof lan, &nlan);
	if (npub) {
		DrFinding *f = fnew(&r->f, "sec.net.public", r->fw.active ? DR_SEV_LOW : DR_SEV_MED, 85);
		snprintf(f->title, sizeof f->title, _("%d 個服務對所有網路開放"), npub);
		snprintf(f->evidence, sizeof f->evidence, _("監聽中：%s"), pub);
		snprintf(f->why, sizeof f->why, "%s", _("對所有網路開放的服務，同一個網路（甚至整個網際網路）上的人都有機會連進來；每多一個就多一個被攻擊的入口。"));
		snprintf(f->advice, sizeof f->advice, "%s", r->fw.active ? _("防火牆有開，只要確認真的需要這些服務；不需要的就停掉。") : _("不需要的服務就停掉；需要的就開防火牆，只放行必要的埠。"));
	}
	if (!r->fw.active && strcmp(r->fw.kind, "iptables")) {
		int sev = npub ? DR_SEV_HIGH : DR_SEV_LOW;
		DrFinding *f = fnew(&r->f, "sec.fw.none", sev, 90);
		snprintf(f->title, sizeof f->title, "%s", !strcmp(r->fw.kind, "ufw") ? _("防火牆（ufw）沒有啟用") : _("沒有偵測到防火牆"));
		snprintf(f->evidence, sizeof f->evidence, "%s%s", r->fw.summary, npub ? _("　而且有服務對所有網路開放。") : "");
		snprintf(f->why, sizeof f->why, "%s", _("防火牆是最後一道門：就算某個程式不小心聽了埠，沒有放行的連線也進不來。"));
		if (dr_fw_write()) {
			if (!strcmp(r->fw.kind, "ufw")) { snprintf(f->advice, sizeof f->advice, "%s", _("啟用 ufw（預設擋掉進來的連線）。啟用前請先確認 SSH 的 22 埠有放行，否則遠端連線會斷。")); snprintf(f->fix, sizeof f->fix, "ufw-enable"); snprintf(f->fix_label, sizeof f->fix_label, "%s", _("啟用防火牆")); }
			else { snprintf(f->advice, sizeof f->advice, "%s", _("安裝並啟用 ufw（Ubuntu、Debian）或 firewalld（Fedora、Rocky）；只放行需要的服務。")); snprintf(f->fix, sizeof f->fix, "fw-install"); snprintf(f->fix_label, sizeof f->fix_label, "%s", _("安裝防火牆")); }
		} else {
			/* 這個程式只顯示防火牆狀態，不改它：請使用者自己改 */
			snprintf(f->advice, sizeof f->advice, "%s", _("按「開啟 Pomelo 防火牆」：用白話介面管理 iptables（就地寫回現有規則，不取代 ufw／firewalld），套用前會預檢、顯示差異，並有 30 秒自動還原。這個程式本身不改防火牆。"));
			snprintf(f->fix, sizeof f->fix, "open"); snprintf(f->fix_arg, sizeof f->fix_arg, "pomelo-firewall"); snprintf(f->fix_label, sizeof f->fix_label, "%s", _("開啟 Pomelo 防火牆"));
		}
	}
	/* 登入 */
	int have_log = 0;
	if (have_admin && ad.authlog) { dr_parse_authlog(ad.authlog, 0, &r->logins); r->log_source = 1; have_log = 1; }
	else have_log = load_logins(r, light);
	time_t now = time(NULL);
	dr_login_stats(&r->logins, now, &r->ls);
	if (!have_log) r->skipped_admin++;
	if (r->ls.brute) {
		DrFinding *f = fnew(&r->f, "sec.login.brute", DR_SEV_HIGH, 92);
		snprintf(f->title, sizeof f->title, "%s", _("有人在猜你的密碼（暴力破解）"));
		snprintf(f->evidence, sizeof f->evidence, _("%s 在 24 小時內失敗 %d 次（全部來源共 %d 次）"), r->ls.top_ip, r->ls.top_fails, r->ls.fails_24h);
		snprintf(f->why, sizeof f->why, "%s", _("機器人會到處試常見的帳號與密碼；密碼不夠強、又允許密碼登入的話，遲早會被猜中。"));
		snprintf(f->advice, sizeof f->advice, "%s", _("SSH 改成只用金鑰登入、不要對網際網路開放 22 埠，或用防火牆限制來源；可以考慮安裝 fail2ban 自動封鎖。"));
	} else if (r->ls.fails_24h >= 20) {
		DrFinding *f = fnew(&r->f, "sec.login.fails", DR_SEV_MED, 70);
		snprintf(f->title, sizeof f->title, _("過去 24 小時有 %d 次登入失敗"), r->ls.fails_24h);
		snprintf(f->evidence, sizeof f->evidence, _("最多的來源：%s（%d 次）"), r->ls.top_ip, r->ls.top_fails);
		snprintf(f->why, sizeof f->why, "%s", _("失敗次數突然變多，通常表示有人在試密碼。"));
		snprintf(f->advice, sizeof f->advice, "%s", _("確認不是自己忘記密碼；不是的話檢查 SSH 設定與防火牆。"));
	}
	if (r->ls.night_ok > 0) {
		DrFinding *f = fnew(&r->f, "sec.login.night", DR_SEV_LOW, 50);
		snprintf(f->title, sizeof f->title, _("凌晨（0～6 點）有 %d 次成功登入"), r->ls.night_ok);
		snprintf(f->why, sizeof f->why, "%s", _("你平常不會在這個時間登入的話，可能是別人用了你的帳號。"));
		snprintf(f->advice, sizeof f->advice, "%s", _("到「登入紀錄」確認時間與來源是不是你自己。"));
	}
	/* SSH 設定 */
	int rl, pa, ep, sshd_conf;
	read_sshd(&rl, &pa, &ep, &sshd_conf);
	if (sshd_conf) {
		int running = sshd_running(&r->socks), publicssh = sshd_public(&r->socks);
		if (ep == 1) {
			DrFinding *f = fnew(&r->f, "sec.ssh.empty", DR_SEV_CRIT, 95);
			snprintf(f->title, sizeof f->title, "%s", _("SSH 允許空白密碼登入"));
			snprintf(f->why, sizeof f->why, "%s", _("沒有密碼的帳號可以直接登入，等於沒鎖門。"));
			snprintf(f->advice, sizeof f->advice, "%s", _("在 sshd_config 設 PermitEmptyPasswords no。"));
		}
		if (rl == 1) {
			DrFinding *f = fnew(&r->f, "sec.ssh.root", running ? DR_SEV_HIGH : DR_SEV_MED, 90);
			snprintf(f->title, sizeof f->title, "%s", _("SSH 允許 root 直接登入"));
			snprintf(f->evidence, sizeof f->evidence, "PermitRootLogin yes%s", publicssh ? _("；SSH 對所有網路開放") : "");
			snprintf(f->why, sizeof f->why, "%s", _("root 的帳號名稱人人都知道，攻擊者只要猜中密碼就拿到整台電腦。"));
			snprintf(f->advice, sizeof f->advice, "%s", _("設 PermitRootLogin no（或 prohibit-password），平常用一般帳號登入再用 sudo。"));
		}
		if (pa != 0) {
			DrFinding *f = fnew(&r->f, "sec.ssh.password", publicssh ? DR_SEV_MED : DR_SEV_LOW, 75);
			snprintf(f->title, sizeof f->title, "%s", _("SSH 允許用密碼登入"));
			snprintf(f->evidence, sizeof f->evidence, "PasswordAuthentication %s%s", pa < 0 ? _("（沒有設定，預設是 yes）") : "yes", publicssh ? _("；SSH 對所有網路開放") : (running ? _("；SSH 只在區網或本機") : _("；SSH 目前沒有在執行")));
			snprintf(f->why, sizeof f->why, "%s", _("密碼可以被一直猜；金鑰幾乎猜不出來。"));
			snprintf(f->advice, sizeof f->advice, "%s", _("先確認自己的金鑰可以登入，再把 PasswordAuthentication 設成 no。"));
		}
	}
	/* 權限 */
	static const char *wdirs[] = { "/etc", "/usr/bin", "/usr/sbin", "/usr/local/bin", "/bin", "/sbin", "/boot", "/etc/ssh", "/etc/cron.d", "/etc/sudoers.d", "/lib", "/usr/lib" };
	char bad[400] = "";
	int nbad = 0;
	for (size_t i = 0; i < LEN(wdirs); i++) {
		mode_t m;
		if (stat_mode(wdirs[i], &m) == 0 && (m & S_IWOTH) && !(m & S_ISVTX)) {
			size_t l = strlen(bad);
			snprintf(bad + l, sizeof bad - l, "%s%s", l ? "、" : "", wdirs[i]);
			nbad++;
		}
	}
	mode_t m;
	if (stat_mode("/etc/shadow", &m) == 0 && (m & (S_IROTH | S_IWOTH))) { size_t l = strlen(bad); snprintf(bad + l, sizeof bad - l, "%s/etc/shadow", l ? "、" : ""); nbad++; }
	if (stat_mode("/etc/passwd", &m) == 0 && (m & S_IWOTH)) { size_t l = strlen(bad); snprintf(bad + l, sizeof bad - l, "%s/etc/passwd", l ? "、" : ""); nbad++; }
	if (nbad) {
		DrFinding *f = fnew(&r->f, "sec.perm.world", DR_SEV_CRIT, 98);
		snprintf(f->title, sizeof f->title, _("%d 個重要的位置任何人都能寫入"), nbad);
		snprintf(f->evidence, sizeof f->evidence, _("位置：%s"), bad);
		snprintf(f->why, sizeof f->why, "%s", _("任何使用者都能改這些地方，就能把惡意程式或設定放進系統，變成管理員。"));
		snprintf(f->advice, sizeof f->advice, "%s", _("用 chmod o-w 拿掉「其他人」的寫入權限，並找出是誰改的。"));
	}
	{
		const char *home = getenv("HOME");
		if (home) {
			struct stat st;
			char hp[600];
			snprintf(hp, sizeof hp, "%s/.ssh", home);
			if (stat(hp, &st) == 0 && (st.st_mode & (S_IRWXG | S_IRWXO))) {
				DrFinding *f = fnew(&r->f, "sec.perm.sshdir", DR_SEV_MED, 80);
				snprintf(f->title, sizeof f->title, "%s", _("~/.ssh 資料夾別人也看得到或寫得到"));
				snprintf(f->why, sizeof f->why, "%s", _("裡面放著你的 SSH 私鑰；權限太寬，SSH 本身也會拒絕使用。"));
				snprintf(f->advice, sizeof f->advice, "%s", _("執行 chmod 700 ~/.ssh。"));
			}
		}
	}
	if (dir) authkeys_check(dir, r, &r->ls);
	/* 管理員那一份 */
	if (have_admin) {
		if (ad.nnp) {
			DrFinding *f = fnew(&r->f, "sec.sudo.nopasswd", DR_SEV_MED, 85);
			snprintf(f->title, sizeof f->title, _("%d 個帳號或群組用 sudo 不需要密碼"), ad.nnp);
			char who[300] = "";
			for (int i = 0; i < ad.nnp; i++) { size_t l = strlen(who); snprintf(who + l, sizeof who - l, "%s%s", l ? "、" : "", ad.nopasswd[i]); }
			snprintf(f->evidence, sizeof f->evidence, _("NOPASSWD：%s"), who);
			snprintf(f->why, sizeof f->why, "%s", _("這些帳號一旦被別人用了（例如瀏覽器被入侵），就能直接取得最高權限，不會被問密碼。"));
			snprintf(f->advice, sizeof f->advice, "%s", _("沒有必要的話，用 visudo 把 NOPASSWD 拿掉。"));
		}
		if (ad.nempty) {
			DrFinding *f = fnew(&r->f, "sec.acct.empty", DR_SEV_CRIT, 95);
			snprintf(f->title, sizeof f->title, _("%d 個帳號沒有密碼"), ad.nempty);
			char who[300] = "";
			for (int i = 0; i < ad.nempty; i++) { size_t l = strlen(who); snprintf(who + l, sizeof who - l, "%s%s", l ? "、" : "", ad.empty[i]); }
			snprintf(f->evidence, sizeof f->evidence, _("帳號：%s"), who);
			snprintf(f->why, sizeof f->why, "%s", _("沒有密碼的帳號，任何人都可以直接登入。"));
			snprintf(f->advice, sizeof f->advice, "%s", _("用 passwd 帳號名稱 設定密碼，或用 passwd -l 鎖住它。"));
		}
		if (ad.nexp) {
			DrFinding *f = fnew(&r->f, "sec.acct.expired", DR_SEV_LOW, 60);
			snprintf(f->title, sizeof f->title, _("%d 個帳號已經過期但還在"), ad.nexp);
			char who[300] = "";
			for (int i = 0; i < ad.nexp; i++) { size_t l = strlen(who); snprintf(who + l, sizeof who - l, "%s%s", l ? "、" : "", ad.expired[i]); }
			snprintf(f->evidence, sizeof f->evidence, _("帳號：%s"), who);
			snprintf(f->why, sizeof f->why, "%s", _("沒人在用的舊帳號沒人管，被入侵也沒人發現。"));
			snprintf(f->advice, sizeof f->advice, "%s", _("不需要就用 userdel 刪掉，或確認它們不能登入。"));
		}
	} else if (!light) r->skipped_admin += 3;
	/* setuid 與基準 */
	if (!light && dir) {
		static char added[20][200];
		int na = dr_setuid_compare(dir, added, 20, 1);
		if (na > 0) {
			DrFinding *f = fnew(&r->f, "sec.setuid.new", DR_SEV_HIGH, 88);
			snprintf(f->title, sizeof f->title, _("多了 %d 個 setuid 程式（和上次基準比）"), na);
			char l[400] = "";
			for (int i = 0; i < na && i < 4; i++) { size_t k = strlen(l); snprintf(l + k, sizeof l - k, "%s%s", k ? "、" : "", added[i]); }
			snprintf(f->evidence, sizeof f->evidence, _("新增：%s"), l);
			snprintf(f->why, sizeof f->why, "%s", _("setuid 程式執行時會有它擁有者（通常是 root）的權限，是攻擊者最愛的提權工具。"));
			snprintf(f->advice, sizeof f->advice, "%s", _("確認是你自己裝的軟體；不認得的檔案要查清楚來源，必要時用 chmod u-s 拿掉。"));
		}
	}
	/* 入侵檢查（上一次的結果）裡高嚴重度的項目併進待辦清單；跟這裡已經有的重複的（dup_of）不再加 */
	if (!light && intr_merge_last) intr_merge_last(&r->f);
	/* 跟 CVE 與病毒掃描結果合併（不連網：用本機已有的資料） */
	if (!light) {
		extern int dr_sec_cve_merge(DrFindings *f);
		dr_sec_cve_merge(&r->f);
	}
	r->risk = dr_risk_score(&r->f);
	admin_free(&ad);
}

int dr_sec_light_risk(void)
{
	DrSecResult r;
	memset(&r, 0, sizeof r);
	dr_security_scan(&r, DR_SEC_LIGHT);
	int risk = r.risk;
	dr_sec_free(&r);
	return risk;
}

/* 摘要（寫進歷史用）：依嚴重度由高到低留幾項 */
void dr_sec_summary(const DrSecResult *r, DrSec *rec)
{
	memset(rec, 0, sizeof *rec);
	rec->ts = time(NULL);
	rec->score = r->risk;
	for (int i = 0; i < r->f.n; i++) {
		int sv = r->f.f[i].sev;
		if (sv == DR_SEV_INFO) rec->n[0]++; else if (sv == DR_SEV_LOW) rec->n[1]++; else if (sv == DR_SEV_MED) rec->n[2]++; else rec->n[3]++;
	}
	for (int sv = DR_SEV_CRIT; sv >= DR_SEV_LOW && rec->nissue < DR_MAXISS; sv--)
		for (int i = 0; i < r->f.n && rec->nissue < DR_MAXISS; i++)
			if (r->f.f[i].sev == sv) {
				snprintf(rec->issue[rec->nissue].id, sizeof rec->issue[0].id, "%s", r->f.f[i].id);
				rec->issue[rec->nissue].level = sv >= DR_SEV_HIGH ? 3 : sv == DR_SEV_MED ? 2 : 1;
				snprintf(rec->issue[rec->nissue].title, sizeof rec->issue[0].title, "%s", r->f.f[i].title);
				rec->nissue++;
			}
}

void dr_sec_save(const DrSecResult *r)
{
	const char *dir = dr_dir();
	if (!dir) return;
	DrSec rec;
	dr_sec_summary(r, &rec);
	dr_store_add_sec(dir, &rec);
}
