/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disco.c — 探索：ARP 表、mDNS／DNS-SD、SSDP／UPnP、DHCP 租約檔、Wi-Fi 附近基地台
 * 全部唯讀。mDNS 與 SSDP 是標準的探索協定（問「誰在這裡」，設備自己回答）。 */
#include "ns.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <net/if.h>

static int in_range(const NsCidr *r, uint32_t ip)
{
	uint32_t m = r->prefix == 0 ? 0 : ~(0xffffffffu >> r->prefix);
	if (r->prefix >= 32) m = 0xffffffffu;
	return (ip & m) == r->base;
}
static int ip_ok(const NsCidr *r, const char *s)
{
	uint32_t a;
	if (ns_ip_parse(s, &a)) return ns_ip_allowed_str(s) && strchr(s, ':');       /* IPv6：私有（fe80／fc00）就收 */
	return ns_ip_private(a) && (!r || in_range(r, a));
}

/* ---------------------------------------------------------------- ARP 表與鄰居表 */
int disco_neigh(NsDevs *s, const NsCidr *r)
{
	int n = 0;
	char *t = ns_read_file("/proc/net/arp", NULL);
	if (t) {
		for (char *l = strchr(t, '\n'); l && *l; ) {
			l++;
			char ip[64], hw[64], dev[32], mask[32];
			int type, flags;
			if (sscanf(l, "%63s 0x%x 0x%x %63s %31s %31s", ip, &type, &flags, hw, mask, dev) == 6 && (flags & 2) && ip_ok(r, ip)) {
				char m[18];
				ns_mac_norm(hw, m);
				if (m[0] && strcmp(m, "00:00:00:00:00:00")) {
					pthread_mutex_lock(&s->mu);
					NsDev *d = nd_get(s, ip, m, 1);
					if (d) { d->via |= NS_VIA_NEIGH; nd_ev(d, "ARP", "mac", "%s（/proc/net/arp，%s）", m, dev); n++; }
					pthread_mutex_unlock(&s->mu);
				}
			}
			l = strchr(l, '\n');
		}
		free(t);
	}
	char *o = pm_run_ns("ip -6 neigh show 2>/dev/null");
	if (o) {
		for (char *l = strtok(o, "\n"); l; l = strtok(NULL, "\n")) {
			char ip[64], dev[32], lladdr[8], mac[32], st[24];
			if (sscanf(l, "%63s dev %31s %7s %31s %23s", ip, dev, lladdr, mac, st) >= 4 && !strcmp(lladdr, "lladdr") && strcmp(st, "FAILED") && ip_ok(NULL, ip)) {
				char m[18];
				ns_mac_norm(mac, m);
				if (!m[0]) continue;
				pthread_mutex_lock(&s->mu);
				NsDev *d = nd_find_mac(s, m);
				if (d && !d->ip[0]) { ns_cpy(d->ip, sizeof d->ip, ip); }
				if (d) nd_ev(d, "NDP", "ipv6", "%s", ip);
				pthread_mutex_unlock(&s->mu);
			}
		}
		free(o);
	}
	return n;
}

/* ---------------------------------------------------------------- DNS 訊息解析（mDNS 用） */
static int dns_name(const uint8_t *m, size_t len, size_t *off, char *out, size_t n)
{
	size_t o = *off, k = 0;
	int jumped = 0, hops = 0;
	size_t after = 0;
	for (;;) {
		if (o >= len || hops++ > 40) return -1;
		int l = m[o];
		if (l == 0) { o++; break; }
		if ((l & 0xc0) == 0xc0) {
			if (o + 1 >= len) return -1;
			if (!jumped) after = o + 2;
			jumped = 1;
			o = (size_t)((l & 0x3f) << 8 | m[o + 1]);
			continue;
		}
		o++;
		if (o + (size_t)l > len) return -1;
		if (k && k + 1 < n) out[k++] = '.';
		for (int i = 0; i < l && k + 1 < n; i++) out[k++] = (char)m[o + (size_t)i];
		o += (size_t)l;
	}
	out[k] = 0;
	*off = jumped ? after : o;
	return 0;
}
static int dns_query(const char *name, int type, uint8_t *out, size_t cap)
{
	size_t k = 12;
	memset(out, 0, 12);
	out[5] = 1;
	for (const char *p = name; *p;) {
		const char *e = strchr(p, '.');
		size_t l = e ? (size_t)(e - p) : strlen(p);
		if (k + l + 6 > cap) return -1;
		out[k++] = (uint8_t)l; memcpy(out + k, p, l); k += l;
		p += l + (e ? 1 : 0);
	}
	out[k++] = 0; out[k++] = (uint8_t)(type >> 8); out[k++] = (uint8_t)type; out[k++] = 0x00; out[k++] = 0x01;
	return (int)k;
}

typedef struct { NsDevs *s; NsDev *d; } MdnsCtx;
static void mdns_txt(NsDev *d, const uint8_t *p, size_t n)
{
	static const char *const keys[] = { "ty", "model", "usb_MDL", "usb_MFG", "md", "am", "product", "note", "fn", "deviceid", "mfg", "mdl", "rp", "pdl", "adminurl", "osxvers", "rpMd", "rpVr", "ci", "cn", "id" };
	for (size_t o = 0; o < n;) {
		size_t l = p[o++];
		if (o + l > n) break;
		char kv[200];
		snprintf(kv, sizeof kv, "%.*s", (int)(l < sizeof kv - 1 ? l : sizeof kv - 1), (const char *)p + o);
		o += l;
		char *eq = strchr(kv, '=');
		if (!eq) continue;
		*eq = 0;
		for (size_t k = 0; k < LEN_(keys); k++)
			if (!strcasecmp(kv, keys[k])) {
				char key[24];
				snprintf(key, sizeof key, "txt:%s", keys[k]);
				if (!strcmp(keys[k], "id") || !strcmp(keys[k], "deviceid")) { nd_ev(d, "mDNS", key, "%s", eq + 1); }
				else nd_ev(d, "mDNS", key, "%s", eq + 1);
				if (!strcmp(keys[k], "note") && !d->loc_self[0]) ns_cpy(d->loc_self, sizeof d->loc_self, eq + 1);
			}
	}
}
static void mdns_handle(NsDevs *s, const NsCidr *r, const char *src, const uint8_t *m, size_t len)
{
	if (len < 12 || !(m[2] & 0x80)) return;                    /* 只處理回應 */
	if (!ip_ok(r, src)) return;
	int qd = m[4] << 8 | m[5], an = m[6] << 8 | m[7], ns_ = m[8] << 8 | m[9], ar = m[10] << 8 | m[11];
	size_t o = 12;
	char name[256];
	for (int i = 0; i < qd; i++) { if (dns_name(m, len, &o, name, sizeof name)) return; o += 4; }
	pthread_mutex_lock(&s->mu);
	NsDev *d = nd_get(s, src, NULL, 1);
	if (!d) { pthread_mutex_unlock(&s->mu); return; }
	d->via |= NS_VIA_MDNS;
	for (int i = 0; i < an + ns_ + ar; i++) {
		if (dns_name(m, len, &o, name, sizeof name) || o + 10 > len) break;
		int type = m[o] << 8 | m[o + 1], rl = m[o + 8] << 8 | m[o + 9];
		o += 10;
		if (o + (size_t)rl > len) break;
		size_t ro = o;
		if (type == 12) {            /* PTR */
			char tgt[256];
			size_t t2 = ro;
			if (!dns_name(m, len, &t2, tgt, sizeof tgt)) {
				if (!strcmp(name, "_services._dns-sd._udp.local")) { char *e = strstr(tgt, ".local"); if (e) *e = 0; nd_ev(d, "mDNS", "service", "%s", tgt); }
				else if (strstr(name, "._tcp.local") || strstr(name, "._udp.local")) {
					char st[80];
					ns_cpy(st, sizeof st, name);
					char *e = strstr(st, ".local");
					if (e) *e = 0;
					nd_ev(d, "mDNS", "service", "%s", st);
					char *inst = strstr(tgt, "._");
					if (inst) { *inst = 0; nd_ev(d, "mDNS", "instance", "%s", tgt); }
				}
			}
		} else if (type == 16) mdns_txt(d, m + ro, (size_t)rl);
		else if (type == 1 || type == 28) {                          /* A／AAAA：主機名稱 */
			char *e = strstr(name, ".local");
			if (e && type == 1 && rl == 4) {
				char a[16];
				snprintf(a, sizeof a, "%u.%u.%u.%u", m[ro], m[ro + 1], m[ro + 2], m[ro + 3]);
				if (!strcmp(a, src)) { *e = 0; nd_ev(d, "mDNS", "hostname", "%s", name); if (!d->name[0] || strchr(d->name, '.')) ns_cpy(d->name, sizeof d->name, name); }
			}
		} else if (type == 33 && rl > 6) {                            /* SRV：埠 */
			int port = m[ro + 4] << 8 | m[ro + 5];
			if (port > 0) { char st[80]; ns_cpy(st, sizeof st, name); char *e = strstr(st, "._"); if (e) { char *e2 = strstr(e + 1, ".local"); if (e2) *e2 = 0; nd_ev(d, "mDNS", "srv-port", "%s:%d", e + 1, port); } }
		}
		o = ro + (size_t)rl;
	}
	pthread_mutex_unlock(&s->mu);
}

int disco_mdns(NsDevs *s, const NsCidr *r, int secs, const char *iface_ip, volatile int *stop, int unicast_hosts)
{
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;
	struct sockaddr_in me = { .sin_family = AF_INET };
	if (iface_ip && iface_ip[0]) inet_pton(AF_INET, iface_ip, &me.sin_addr);
	if (bind(fd, (struct sockaddr *)&me, sizeof me)) { close(fd); return -1; }
	if (iface_ip && iface_ip[0]) { struct in_addr ia; inet_pton(AF_INET, iface_ip, &ia); setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ia, sizeof ia); }
	int ttl = 255;
	setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
	uint8_t q[300];
	int ql = dns_query("_services._dns-sd._udp.local", 12, q, sizeof q);
	struct sockaddr_in mc = { .sin_family = AF_INET, .sin_port = htons(5353) };
	inet_pton(AF_INET, "224.0.0.251", &mc.sin_addr);
	sendto(fd, q, (size_t)ql, 0, (struct sockaddr *)&mc, sizeof mc);
	/* 單播問每台活著的主機（RFC 6762 §5.5 允許直接問）：多播在某些網路被擋 */
	if (unicast_hosts) {
		for (int i = 0; i < s->n && !(stop && *stop); i++) {
			if (strchr(s->d[i]->ip, ':') || !s->d[i]->ip[0] || !ip_ok(r, s->d[i]->ip)) continue;
			struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(5353) };
			inet_pton(AF_INET, s->d[i]->ip, &a.sin_addr);
			sendto(fd, q, (size_t)ql, 0, (struct sockaddr *)&a, sizeof a);
			usleep(4000);
		}
	}
	long end = ns_ms() + secs * 1000L, round2 = ns_ms() + secs * 600L;
	int did2 = 0;
	uint8_t buf[9000];
	while (ns_ms() < end && !(stop && *stop)) {
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, 150) > 0) {
			struct sockaddr_in from;
			socklen_t fl = sizeof from;
			ssize_t n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
			if (n > 0) { char src[20]; inet_ntop(AF_INET, &from.sin_addr, src, sizeof src); mdns_handle(s, r, src, buf, (size_t)n); }
		}
		if (!did2 && ns_ms() > round2) {
			did2 = 1;
			/* 第二輪：對每台已知有哪些服務類型的設備，單播問該類型（取得 TXT、SRV、A） */
			for (int i = 0; i < s->n; i++) {
				NsDev *d = s->d[i];
				if (strchr(d->ip, ':') || !d->ip[0]) continue;
				int sent = 0;
				for (int k = 0; k < d->nev && sent < 8; k++) {
					if (strcmp(d->ev[k].src, "mDNS") || strcmp(d->ev[k].key, "service") || d->ev[k].val[0] != '_') continue;
					if (!strstr(d->ev[k].val, "._tcp") && !strstr(d->ev[k].val, "._udp")) continue;
					char nm[100];
					snprintf(nm, sizeof nm, "%s.local", d->ev[k].val);
					ql = dns_query(nm, 12, q, sizeof q);
					struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(5353) };
					inet_pton(AF_INET, d->ip, &a.sin_addr);
					if (ql > 0) sendto(fd, q, (size_t)ql, 0, (struct sockaddr *)&a, sizeof a);
					sent++;
					usleep(3000);
				}
			}
		}
	}
	close(fd);
	return 0;
}

/* ---------------------------------------------------------------- SSDP／UPnP */
static const char *xml_tag(const char *x, const char *tag, char *out, size_t n)
{
	char op[40];
	snprintf(op, sizeof op, "<%s>", tag);
	const char *a = strcasestr(x, op);
	if (!a) return NULL;
	a += strlen(op);
	char cl[40];
	snprintf(cl, sizeof cl, "</%s>", tag);
	const char *b = strcasestr(a, cl);
	if (!b) return NULL;
	size_t l = (size_t)(b - a);
	if (l >= n) l = n - 1;
	memcpy(out, a, l); out[l] = 0;
	ns_clean(out);
	return out;
}
static void upnp_fetch(NsDev *d, const char *loc)
{
	/* LOCATION 一定要是這台設備自己的私有位址（不跟著指到別的主機，避免被引導去連公網） */
	char host[64], path[200];
	int port = 80;
	if (strncmp(loc, "http://", 7)) return;
	const char *h = loc + 7;
	const char *sl = strchr(h, '/');
	size_t hl = sl ? (size_t)(sl - h) : strlen(h);
	char hp[80];
	snprintf(hp, sizeof hp, "%.*s", (int)(hl < sizeof hp - 1 ? hl : sizeof hp - 1), h);
	char *c = strchr(hp, ':');
	if (c) { *c = 0; port = atoi(c + 1); }
	ns_cpy(host, sizeof host, hp);
	ns_cpy(path, sizeof path, sl ? sl : "/");
	if (strcmp(host, d->ip) || port < 1 || port > 65535) return;
	char *buf = malloc(24000);
	if (!buf) return;
	int st = 0;
	int n = http_get(host, port, 0, path, buf, 24000, &st, 1800);
	if (n > 0 && st == 200) {
		const char *x = strstr(buf, "\r\n\r\n");
		x = x ? x + 4 : buf;
		static const char *const keys[] = { "friendlyName", "manufacturer", "modelName", "modelNumber", "modelDescription", "deviceType", "presentationURL", "modelURL", "serialNumber" };
		for (size_t i = 0; i < LEN_(keys); i++) {
			char v[160];
			if (!xml_tag(x, keys[i], v, sizeof v) || !v[0]) continue;
			if (!strcmp(keys[i], "serialNumber")) { if (strlen(v) > 4) { char m[40]; snprintf(m, sizeof m, "****%s", v + strlen(v) - 4); ns_cpy(v, sizeof v, m); } }
			if (!strcmp(keys[i], "deviceType")) { char *u = strstr(v, "device:"); if (u) { char t[80]; ns_cpy(t, sizeof t, u + 7); char *e = strchr(t, ':'); if (e) *e = 0; ns_cpy(v, sizeof v, t); } }
			nd_ev(d, "UPnP", keys[i], "%s", v);
			if (!strcmp(keys[i], "friendlyName") && !d->name[0]) ns_cpy(d->name, sizeof d->name, v);
		}
	}
	free(buf);
}
static void ssdp_handle(NsDevs *s, const NsCidr *r, const char *src, char *msg, char (*seen)[20], int *nseen)
{
	if (strncmp(msg, "HTTP/1.1 200", 12) && strncmp(msg, "NOTIFY", 6)) return;
	if (!ip_ok(r, src)) return;
	char loc[200] = "", srv[160] = "", st[120] = "";
	for (char *l = strtok(msg, "\r\n"); l; l = strtok(NULL, "\r\n")) {
		if (!strncasecmp(l, "LOCATION:", 9)) { ns_cpy(loc, sizeof loc, l + 9); ns_trim(loc); }
		else if (!strncasecmp(l, "SERVER:", 7)) { ns_cpy(srv, sizeof srv, l + 7); ns_trim(srv); }
		else if (!strncasecmp(l, "ST:", 3) || !strncasecmp(l, "NT:", 3)) { ns_cpy(st, sizeof st, l + 3); ns_trim(st); }
	}
	pthread_mutex_lock(&s->mu);
	NsDev *d = nd_get(s, src, NULL, 1);
	if (d) {
		d->via |= NS_VIA_SSDP;
		if (srv[0]) nd_ev(d, "UPnP", "server", "%s", srv);
		if (st[0]) nd_ev(d, "UPnP", "st", "%s", st);
		int done = 0;
		for (int i = 0; i < *nseen; i++) if (!strcmp(seen[i], src)) done = 1;
		if (!done && loc[0] && *nseen < 1024) { ns_cpy(seen[(*nseen)++], 20, src); pthread_mutex_unlock(&s->mu); upnp_fetch(d, loc); return; }
	}
	pthread_mutex_unlock(&s->mu);
}
int disco_ssdp(NsDevs *s, const NsCidr *r, int secs, const char *iface_ip, volatile int *stop)
{
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;
	struct sockaddr_in me = { .sin_family = AF_INET };
	if (iface_ip && iface_ip[0]) inet_pton(AF_INET, iface_ip, &me.sin_addr);
	if (bind(fd, (struct sockaddr *)&me, sizeof me)) { close(fd); return -1; }
	if (iface_ip && iface_ip[0]) { struct in_addr ia; inet_pton(AF_INET, iface_ip, &ia); setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ia, sizeof ia); }
	int ttl = 2;
	setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
	const char *ms = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\nST: ssdp:all\r\nUSER-AGENT: " NS_UA "\r\n\r\n";
	struct sockaddr_in mc = { .sin_family = AF_INET, .sin_port = htons(1900) };
	inet_pton(AF_INET, "239.255.255.250", &mc.sin_addr);
	sendto(fd, ms, strlen(ms), 0, (struct sockaddr *)&mc, sizeof mc);
	for (int i = 0; i < s->n && !(stop && *stop); i++) {
		NsDev *d = s->d[i];
		if (strchr(d->ip, ':') || !d->ip[0] || !ip_ok(r, d->ip)) continue;
		struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(1900) };
		inet_pton(AF_INET, d->ip, &a.sin_addr);
		sendto(fd, ms, strlen(ms), 0, (struct sockaddr *)&a, sizeof a);
		usleep(4000);
	}
	char (*seen)[20] = calloc(1024, 20);
	int nseen = 0;
	long end = ns_ms() + secs * 1000L;
	char buf[4096];
	while (ns_ms() < end && !(stop && *stop)) {
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, 150) <= 0) continue;
		struct sockaddr_in from;
		socklen_t fl = sizeof from;
		ssize_t n = recvfrom(fd, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &fl);
		if (n <= 0) continue;
		buf[n] = 0;
		char src[20];
		inet_ntop(AF_INET, &from.sin_addr, src, sizeof src);
		ssdp_handle(s, r, src, buf, seen, &nseen);
	}
	free(seen);
	close(fd);
	return 0;
}

/* ---------------------------------------------------------------- DHCP 租約檔（可讀才讀） */
int disco_dhcp_leases(NsDevs *s, const NsCidr *r)
{
	int n = 0;
	char *t = ns_read_file("/var/lib/misc/dnsmasq.leases", NULL);
	if (t) {       /* 到期 MAC IP 主機名稱 clientid */
		for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) {
			long exp; char mac[32], ip[40], host[96];
			if (sscanf(l, "%ld %31s %39s %95s", &exp, mac, ip, host) == 4 && ip_ok(r, ip)) {
				char m[18];
				ns_mac_norm(mac, m);
				pthread_mutex_lock(&s->mu);
				NsDev *d = nd_get(s, ip, m, 1);
				if (d) { d->via |= NS_VIA_DHCP; if (strcmp(host, "*")) { nd_ev(d, "DHCP", "hostname", "%s", host); if (!d->name[0]) ns_cpy(d->name, sizeof d->name, host); } n++; }
				pthread_mutex_unlock(&s->mu);
			}
		}
		free(t);
	}
	return n;
}

/* ---------------------------------------------------------------- Wi-Fi（本機無線網卡，被動讀 nmcli 的掃描快取） */
char *pm_run_ns(const char *cmd)
{
	FILE *f = popen(cmd, "r");
	if (!f) return NULL;
	size_t cap = 4096, n = 0;
	char *b = malloc(cap);
	while (b) {
		size_t r = fread(b + n, 1, cap - n - 1, f);
		n += r;
		if (r == 0) break;
		if (n + 1 >= cap) { if (cap > (1u << 20)) break; cap *= 2; char *nb = realloc(b, cap); if (!nb) break; b = nb; }
	}
	pclose(f);
	if (b) b[n] = 0;
	return b;
}
/* 解析 nmcli -t 的輸出（text 會被修改）。每行：ACTIVE:BSSID(冒號被反斜線跳脫):SSID(可含冒號):SIGNAL:FREQ:SECURITY */
int wifi_parse(char *o, NsWifiAp *out, int max)
{
	int n = 0;
	if (!o) return 0;
	for (char *l = strtok(o, "\n"); l && n < max; l = strtok(NULL, "\n")) {
		/* yes:AA\:BB\:CC\:DD\:EE\:FF:SSID:75:2412 MHz */
		char act[8] = "", bssid[24] = "", rest[200];
		char *p = l;
		char *c = strchr(p, ':');
		if (!c) continue;
		*c = 0; ns_cpy(act, sizeof act, p); p = c + 1;
		size_t k = 0;
		while (*p && k < 17) { if (*p == '\\') { p++; continue; } if (*p == ':' && k == 17) break; bssid[k++] = *p++; }
		bssid[k] = 0;
		if (*p == ':') p++;
		ns_cpy(rest, sizeof rest, p);
		/* SSID 可能含冒號：從尾端取 SIGNAL 與 FREQ */
		char *l2 = strrchr(rest, ':');
		if (!l2) continue;
		char sec[28];
		ns_cpy(sec, sizeof sec, l2 + 1);
		*l2 = 0;
		l2 = strrchr(rest, ':');
		if (!l2) continue;
		int freq = atoi(l2 + 1);
		*l2 = 0;
		l2 = strrchr(rest, ':');
		if (!l2) continue;
		int sig = atoi(l2 + 1);
		*l2 = 0;
		NsWifiAp *a = &out[n++];
		memset(a, 0, sizeof *a);
		ns_mac_norm(bssid, a->bssid);
		{ char *w = rest; for (char *r = rest; *r; r++) { if (*r == '\\' && (r[1] == ':' || r[1] == '\\')) r++; *w++ = *r; } *w = 0; }   /* nmcli -t 把 : 和 \ 用反斜線跳脫 */
		ns_cpy(a->ssid, sizeof a->ssid, rest);
		a->signal = sig; a->freq = freq; a->active = !strcmp(act, "yes"); ns_cpy(a->sec, sizeof a->sec, sec);
	}
	return n;
}
int wifi_list(NsWifiAp *out, int max)
{
	char *o = pm_run_ns("LC_ALL=C nmcli -t -f ACTIVE,BSSID,SSID,SIGNAL,FREQ,SECURITY dev wifi list --rescan no 2>/dev/null");
	int n = wifi_parse(o, out, max);
	free(o);
	return n;
}
double wifi_est_distance(int signal_pct, int freq_mhz)
{
	if (signal_pct <= 0 || freq_mhz <= 0) return -1;
	double dbm = signal_pct / 2.0 - 100.0;               /* NetworkManager 的百分比 → dBm 的常見換算 */
	double pl = 20.0 - dbm;                              /* 假設基地台發射 20 dBm */
	double n = 3.0;                                      /* 室內路徑損耗指數 */
	double d = pow(10.0, (pl - 20.0 * log10((double)freq_mhz) + 27.55) / (10.0 * n) );
	return d < 1 ? 1 : d;
}
int disco_wifi_scan(char *out, size_t n)
{
	NsWifiAp ap[64];
	int k = wifi_list(ap, 64);
	size_t o = 0;
	out[0] = 0;
	for (int i = 0; i < k && o + 80 < n; i++) o += (size_t)snprintf(out + o, n - o, "%s %s %d%%\n", ap[i].bssid, ap[i].ssid, ap[i].signal);
	return k;
}
