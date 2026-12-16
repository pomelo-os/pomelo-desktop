/* SPDX-License-Identifier: GPL-3.0-or-later */
/* scan.c — 掃描整合：探索 → 深入探測 → 推論；以及特權輔助程式的用戶端
 *
 * 流程：
 *  1. 安全檢查（範圍必須是私有位址、不超過 /22）。
 *  2. 探索：讀 ARP／鄰居表；有輔助程式就做 ARP 探測（精確）；沒有就用 TCP 連線觸發 ARP 加 ping（降級）。
 *  3. mDNS、SSDP（協定探索，設備自己回答）。
 *  4. 每台設備：ping 取 TTL → TCP 埠掃描（低速、有並行上限）→ 服務辨識 → 反向 DNS → （使用者提供團體字串時）SNMP。
 *  5. 推論：廠商、OS、類別、型號、拓樸與位置。
 */
#include "ns.h"
#include "pkt.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/wait.h>

void ns_scan_opt_default(NsScanOpt *o)
{
	memset(o, 0, sizeof *o);
	o->speed = 0;
	snprintf(o->ports, sizeof o->ports, "common");
	o->snmp.ver = 1; o->snmp.timeout_ms = 1200; o->snmp.retries = 1;
	o->passive = 4; o->use_helper = 1; o->udp = 1;
}

/* ---------------------------------------------------------------- 輔助程式的用戶端 */
static int helper_find(char *path, size_t n)
{
	const char *c[] = { getenv("POMELO_NETSCAN_HELPER"), "/usr/libexec/pomelo/pomelo-netscan-helper", "/usr/local/libexec/pomelo/pomelo-netscan-helper", "./pomelo-netscan-helper", NULL };
	for (int i = 0; c[i]; i++) if (c[i][0] && access(c[i], X_OK) == 0) { ns_cpy(path, n, c[i]); return 0; }
	return -1;
}
int helper_available(NsHelperInfo *hi)
{
	memset(hi, 0, sizeof *hi);
	if (helper_find(hi->path, sizeof hi->path)) { snprintf(hi->why, sizeof hi->why, "%s", _("找不到輔助程式 pomelo-netscan-helper")); return 0; }
	pid_t pid = fork();
	if (pid == 0) { int nul = open("/dev/null", O_RDWR); dup2(nul, 1); dup2(nul, 2); execl(hi->path, hi->path, "check", "x", (char *)NULL); _exit(127); }
	int st = 0;
	waitpid(pid, &st, 0);
	if (WIFEXITED(st) && WEXITSTATUS(st) == 0) { hi->ok = 1; return 1; }
	snprintf(hi->why, sizeof hi->why, "%s", _("輔助程式沒有 CAP_NET_RAW 權限（可用 pkexec 取得，或由管理員 setcap cap_net_raw+ep）"));
	return 0;
}
typedef int (*LineCb)(void *u, char *line);
static int helper_run(char *const *args, int nargs, LineCb cb, void *u, volatile int *stop, int use_pkexec)
{
	char path[256];
	if (helper_find(path, sizeof path)) return -1;
	int pfd[2];
	if (pipe2(pfd, O_CLOEXEC)) return -1;
	pid_t pid = fork();
	if (pid < 0) return -1;
	if (pid == 0) {
		dup2(pfd[1], 1);
		int nul = open("/dev/null", O_WRONLY);
		dup2(nul, 2);
		char *av[16];
		int k = 0;
		if (use_pkexec) av[k++] = "pkexec";
		av[k++] = path;
		for (int i = 0; i < nargs && k < 14; i++) av[k++] = args[i];
		av[k] = NULL;
		execvp(av[0], av);
		_exit(127);
	}
	close(pfd[1]);
	char buf[8192];
	size_t n = 0;
	int rc = 0;
	for (;;) {
		if (stop && *stop) { kill(pid, SIGTERM); break; }
		struct pollfd pf = { pfd[0], POLLIN, 0 };
		int pr = poll(&pf, 1, 200);
		if (pr < 0 && errno != EINTR) break;
		if (pr > 0) {
			ssize_t r = read(pfd[0], buf + n, sizeof buf - 1 - n);
			if (r <= 0) break;
			n += (size_t)r;
			buf[n] = 0;
			char *nl;
			char *p = buf;
			while ((nl = strchr(p, '\n'))) { *nl = 0; if (cb(u, p)) rc = 1; p = nl + 1; }
			n = (size_t)(buf + n - p);
			memmove(buf, p, n);
		}
	}
	close(pfd[0]);
	int st = 0;
	waitpid(pid, &st, 0);
	if (WIFEXITED(st) && WEXITSTATUS(st)) rc = -WEXITSTATUS(st);
	return rc;
}
static int split_tab(char *line, char **f, int max)
{
	int n = 0;
	for (char *c = line; n < max; ) { f[n++] = c; char *t = strchr(c, '\t'); if (!t) break; *t = 0; c = t + 1; }
	return n;
}
typedef struct { NsDevs *s; const NsCidr *r; int n; } ArpCtx;
static int arp_line(void *u, char *line)
{
	ArpCtx *c = u;
	char *f[4];
	if (split_tab(line, f, 4) < 3 || strcmp(f[0], "ARP")) return 0;
	char m[18];
	ns_mac_norm(f[2], m);
	uint32_t ip;
	if (!m[0] || ns_ip_parse(f[1], &ip) || !ns_ip_private(ip)) return 0;
	pthread_mutex_lock(&c->s->mu);
	NsDev *d = nd_find_ip(c->s, f[1]);
	if (!d) d = nd_get(c->s, f[1], m, 1);
	else if (d->mac[0] && strcasecmp(d->mac, m)) {
		/* 同一個 IP 有第二個 MAC 回應：IP 衝突的直接證據（RFC 5227 的探測） */
		NsDev *o = nd_find_mac(c->s, m);
		if (!o) { o = nd_get(c->s, NULL, m, 1); }
		if (o) { nd_ev(o, "ARP", "claims-ip", "%s", f[1]); o->via |= NS_VIA_ARPRAW; }
		nd_ev(d, "ARP", "dup-mac", "%s", m);
	} else if (!d->mac[0]) ns_cpy(d->mac, sizeof d->mac, m);
	d->via |= NS_VIA_ARP | NS_VIA_ARPRAW;
	nd_ev(d, "ARP", "mac", "%s（ARP 探測）", m);
	c->n++;
	pthread_mutex_unlock(&c->s->mu);
	return 0;
}
int helper_arp(NsDevs *s, const NsCidr *r, const char *iface, int rate, volatile int *stop, int use_pkexec)
{
	char range[40], rt[12];
	ns_ip_str(r->base, range);
	size_t l = strlen(range);
	snprintf(range + l, sizeof range - l, "/%d", r->prefix);
	snprintf(rt, sizeof rt, "%d", rate);
	char *args[] = { "arp", (char *)iface, range, rt };
	ArpCtx c = { s, r, 0 };
	int rc = helper_run(args, 4, arp_line, &c, stop, use_pkexec);
	return rc < 0 ? rc : c.n;
}
typedef struct { NsDevs *s; int n; } LlCtx;
static int ll_line(void *u, char *line)
{
	LlCtx *c = u;
	char *f[12];
	int k = split_tab(line, f, 12);
	if (k < 10 || (strcmp(f[0], "LLDP") && strcmp(f[0], "CDP"))) return 0;
	pthread_mutex_lock(&c->s->mu);
	char m[18];
	ns_mac_norm(f[1], m);
	NsDev *d = f[5][0] ? nd_find_ip(c->s, f[5]) : NULL;
	if (!d) d = nd_find_mac(c->s, m);
	if (!d) d = nd_get(c->s, f[5][0] ? f[5] : NULL, m, 1);
	if (d) {
		const char *src = f[0];
		d->via |= NS_VIA_LLDP;
		if (!d->mac[0]) ns_cpy(d->mac, sizeof d->mac, m);
		if (f[2][0]) { nd_ev(d, src, "sysname", "%s", f[2]); if (!d->name[0]) ns_cpy(d->name, sizeof d->name, f[2]); }
		if (f[3][0]) nd_ev(d, src, "portid", "%s", f[3]);
		if (f[4][0]) nd_ev(d, src, "portdesc", "%s", f[4]);
		if (f[6][0]) nd_ev(d, src, "sysdesc", "%s", f[6]);
		if (f[5][0]) nd_ev(d, src, "mgmt", "%s", f[5]);
		if (atoi(f[7]) >= 0 && f[7][0] && atoi(f[7]) > 0) nd_ev(d, src, "vlan", "%d", atoi(f[7]));
		int caps = atoi(f[8]);
		if (caps) { char cs[100]; nd_ev(d, src, "caps", "%s", lldp_caps_str(caps, cs, sizeof cs)); }
		if (k > 9 && f[9][0]) nd_ev(d, src, "platform", "%s", f[9]);
		c->s->env.lldp_seen++;
		c->n++;
	}
	pthread_mutex_unlock(&c->s->mu);
	return 0;
}
int helper_listen(NsDevs *s, const char *iface, int secs, volatile int *stop, int use_pkexec)
{
	char sc[12];
	snprintf(sc, sizeof sc, "%d", secs);
	char *args[] = { "listen", (char *)iface, sc };
	LlCtx c = { s, 0 };
	int rc = helper_run(args, 3, ll_line, &c, stop, use_pkexec);
	return rc < 0 ? rc : c.n;
}
static int dhcp_line(void *u, char *line)
{
	NsDevs *s = u;
	char *f[8];
	if (split_tab(line, f, 8) < 7 || strcmp(f[0], "DHCPOFFER")) return 0;
	NsEnv *e = &s->env;
	if (e->noffer >= 8) return 0;
	for (int i = 0; i < e->noffer; i++) if (!strcmp(e->offers[i].server, f[1])) return 0;
	uint32_t a;
	if (ns_ip_parse(f[1], &a) || !ns_ip_private(a)) return 0;
	NsOffer *o = &e->offers[e->noffer++];
	ns_cpy(o->server, sizeof o->server, f[1]); ns_cpy(o->offered, sizeof o->offered, f[2]); ns_cpy(o->mask, sizeof o->mask, f[3]);
	ns_cpy(o->router, sizeof o->router, f[4]); ns_cpy(o->dns, sizeof o->dns, f[5]); o->lease = (unsigned)atol(f[6]);
	return 0;
}
int helper_dhcp(NsDevs *s, const char *iface, int secs, volatile int *stop, int use_pkexec)
{
	char sc[12];
	snprintf(sc, sizeof sc, "%d", secs);
	char *args[] = { "dhcp", (char *)iface, sc };
	s->env.dhcp_probed = 1;
	int rc = helper_run(args, 3, dhcp_line, s, stop, use_pkexec);
	return rc < 0 ? rc : s->env.noffer;
}
typedef struct { NsWatchCb cb; void *u; } WCtx;
static int watch_line(void *u, char *line)
{
	WCtx *w = u;
	char *f[10];
	int k = split_tab(line, f, 10);
	if (k >= 1) w->cb(w->u, f[0], f + 1, k - 1);
	return 0;
}
int helper_watch(const char *iface, int secs, int promisc, const char *own_ip, volatile int *stop, int use_pkexec, NsWatchCb cb, void *user)
{
	char sc[12];
	snprintf(sc, sizeof sc, "%d", secs);
	char *args[6] = { "watch", (char *)iface, sc, promisc ? "promisc" : "normal", (char *)(own_ip ? own_ip : ""), NULL };
	WCtx w = { cb, user };
	return helper_run(args, own_ip && own_ip[0] ? 5 : 4, watch_line, &w, stop, use_pkexec);
}

/* ---------------------------------------------------------------- 環境資訊 */
int ns_default_gw(char *ip, size_t n)
{
	char *rt = ns_read_file("/proc/net/route", NULL);
	int r = -1;
	if (!rt) return -1;
	for (char *l = strtok(rt, "\n"); l; l = strtok(NULL, "\n")) {
		char ifn[32]; unsigned dst, gw;
		if (sscanf(l, "%31s %x %x", ifn, &dst, &gw) == 3 && dst == 0 && gw) { snprintf(ip, n, "%u.%u.%u.%u", gw & 255, (gw >> 8) & 255, (gw >> 16) & 255, gw >> 24); r = 0; break; }
	}
	free(rt);
	return r;
}
int ns_read_dns(NsEnv *e)
{
	char *t = ns_read_file("/etc/resolv.conf", NULL);
	e->ndns = 0;
	if (!t) return 0;
	for (char *l = strtok(t, "\n"); l && e->ndns < 3; l = strtok(NULL, "\n"))
		if (!strncmp(l, "nameserver", 10)) { char a[46]; if (sscanf(l + 10, "%45s", a) == 1 && strncmp(a, "127.", 4)) ns_cpy(e->dns[e->ndns++], sizeof e->dns[0], a); }
	free(t);
	return e->ndns;
}

/* ---------------------------------------------------------------- 掃描 */
typedef struct {
	NsDevs *s; const NsScanOpt *o; NsProgress *pg; const NsSpeed *sp; NsLimiter *lim;
	uint16_t ports[1100]; int np;
	int next; pthread_mutex_t mu;
	volatile int *stop;
} Pool;

static int excluded(const NsScanOpt *o, const char *ip)
{
	if (!o->exclude[0]) return 0;
	char t[160];
	ns_cpy(t, sizeof t, o->exclude);
	char *sp;
	for (char *p = strtok_r(t, ", ", &sp); p; p = strtok_r(NULL, ", ", &sp)) if (!strcmp(p, ip)) return 1;
	return 0;
}
static void fragile_check(NsDev *d)
{
	static const char *const v[] = { "HP", "Canon", "Epson", "Brother", "Ricoh", "Kyocera", "Xerox", "Lexmark", "Konica", "OKI", "Sharp", "Toshiba" };
	for (size_t i = 0; i < LEN_(v); i++) if (d->vendor[0] && strcasestr(d->vendor, v[i])) d->flags |= NS_F_FRAGILE;
}
static void *worker(void *arg)
{
	Pool *p = arg;
	for (;;) {
		pthread_mutex_lock(&p->mu);
		int i = p->next++;
		pthread_mutex_unlock(&p->mu);
		if (i >= p->s->n || *p->stop) break;
		NsDev *d = p->s->d[i];
		if (!d->ip[0] || strchr(d->ip, ':') || !ns_ip_allowed_str(d->ip) || excluded(p->o, d->ip) || (p->o->only_ip_set && strcmp(d->ip, p->o->only_ip))) { __atomic_add_fetch(&p->pg->done, 1, __ATOMIC_RELAXED); continue; }
		if (d->mac[0]) { char v[64]; if (!d->mac_rand && ns_oui_lookup(d->mac, v, sizeof v)) ns_cpy(d->vendor, sizeof d->vendor, v); }
		fragile_check(d);
		int ttl = 0;
		if (!d->ttl && probe_ping(d->ip, 900, &ttl) && ttl) {
			d->ttl = ttl; d->hops = ns_ttl_initial(ttl) - ttl; d->via |= NS_VIA_ICMP;
			nd_ev(d, "ICMP", "ttl", "%d（推測初始值 %d，距離約 %d 躍點）", ttl, ns_ttl_initial(ttl), d->hops);
		}
		int open_n = probe_tcp_ports(d, p->ports, p->np, p->sp, p->lim, p->stop);
		if (open_n > 0 || nd_find_port(d, 0, 0) == NULL) { __atomic_add_fetch(&p->pg->ports_open, open_n > 0 ? open_n : 0, __ATOMIC_RELAXED); }
		if (open_n > 0) probe_services(d, p->sp, p->lim, p->stop);
		else if (p->sp->udp_ok && !*p->stop) { nl_take(p->lim, 0); nbns_probe_one(d); }
		/* 進階（需使用者確認）：TLS 1.0／1.1 是否仍開放 */
		if (p->s->env.tls_deep && !*p->stop) {
			for (int k = 0; k < d->nport; k++) {
				int pt = d->ports[k].port;
				if (pt == 443 || pt == 8443 || pt == 4443 || pt == 9443) {
					nl_take(p->lim, 0);
					int a = tls_try_version(d->ip, pt, 0x0301), b = tls_try_version(d->ip, pt, 0x0302);
					if (a || b) nd_ev(d, "TLS", "legacy", "%s%s%s（埠 %d）", a ? "TLS 1.0" : "", a && b ? "、" : "", b ? "TLS 1.1" : "", pt);
				}
			}
		}
		/* 反向 DNS（交給系統解析器；可能多問一次 DNS） */
		if (!*p->stop && !(p->o->speed == 2 && 0)) {
			struct sockaddr_in a = { .sin_family = AF_INET };
			char host[256];
			if (inet_pton(AF_INET, d->ip, &a.sin_addr) == 1 && getnameinfo((struct sockaddr *)&a, sizeof a, host, sizeof host, NULL, 0, NI_NAMEREQD) == 0) {
				nd_ev(d, "rDNS", "name", "%s", host);
				if (!d->name[0]) ns_cpy(d->name, sizeof d->name, host);
			}
		}
		if (p->o->do_snmp && (p->o->snmp.community[0] || (p->o->snmp.ver == 3 && p->o->snmp.user[0])) && !*p->stop) {
			nl_take(p->lim, 0);
			if (snmp_collect(d, &p->o->snmp) == 0) {
				p->s->env.snmp_used = 1;
				/* 有 SNMP 回應又像交換器：讀 MAC 位址表（哪個 MAC 在哪個埠） */
				if (nd_ev_get(d, "SNMP", "ethernetPorts") && atoi(nd_ev_get(d, "SNMP", "ethernetPorts")) >= 4) {
					NsFdb f;
					if (snmp_fdb(d, &p->o->snmp, &f) == 0) {
						pthread_mutex_lock(&p->s->mu);
						if (p->s->env.nfdb < 6) p->s->env.fdb[p->s->env.nfdb++] = f; else snmp_fdb_free(&f);
						d->flags |= NS_F_SWITCHMGMT;
						pthread_mutex_unlock(&p->s->mu);
					}
				}
				/* AP：讀無線用戶端清單（目前只有 MikroTik） */
				{
					NsApc ac;
					if (snmp_ap_clients(d, &p->o->snmp, &ac) == 0) {
						pthread_mutex_lock(&p->s->mu);
						if (p->s->env.napc < 8) p->s->env.apc[p->s->env.napc++] = ac; else free(ac.cl);
						d->flags |= NS_F_SWITCHMGMT;
						pthread_mutex_unlock(&p->s->mu);
					}
				}
			}
		}
		pthread_mutex_lock(&p->s->mu);
		d->last_seen = time(NULL);
		pthread_mutex_unlock(&p->s->mu);
		__atomic_add_fetch(&p->pg->done, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

static void phase(NsProgress *pg, const char *name, int total) { snprintf(pg->phase_name, sizeof pg->phase_name, "%s", name); pg->phase++; if (total >= 0) { pg->total = total; pg->done = 0; } }

typedef struct { NsDevs *s; NsCidr r; const NsSpeed *sp; NsLimiter *lim; volatile int *stop; NsProgress *pg; int lo, hi; const NsScanOpt *o; } Sweep;
static void *sweep_worker(void *a)
{
	Sweep *w = a;
	for (int i = w->lo; i < w->hi && !*w->stop; i++) {
		uint32_t ip = w->r.base + (uint32_t)i;
		char b[16];
		ns_ip_str(ip, b);
		if (excluded(w->o, b)) { __atomic_add_fetch(&w->pg->done, 1, __ATOMIC_RELAXED); continue; }
		nl_take(w->lim, 0);
		/* 降級探索：TCP 連線一次（會迫使核心做 ARP，之後讀鄰居表就看得到設備，連擋 ping 的也行） */
		struct sockaddr_in a2 = { .sin_family = AF_INET, .sin_port = htons(80) };
		inet_pton(AF_INET, b, &a2.sin_addr);
		int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		if (fd >= 0) {
			int cr = connect(fd, (struct sockaddr *)&a2, sizeof a2);
			struct pollfd pf = { fd, POLLOUT, 0 };
			int alive = cr == 0;
			if (cr && poll(&pf, 1, 250) > 0) { int e = 0; socklen_t el = sizeof e; getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el); alive = e == 0 || e == ECONNREFUSED; }
			close(fd);
			if (alive) {      /* 連線成功或被拒絕＝對方活著（就算鄰居表沒有，例如本機自己的別名位址） */
				pthread_mutex_lock(&w->s->mu);
				NsDev *dd = nd_get(w->s, b, NULL, 1);
				if (dd) dd->via |= NS_VIA_TCP;
				pthread_mutex_unlock(&w->s->mu);
			}
		}
		__atomic_add_fetch(&w->pg->done, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

typedef struct { NsDevs *s; NsCidr *r; int secs; const char *ip; volatile int *stop; } MdnsArg;
static void *mdns_thr(void *a) { MdnsArg *m = a; disco_mdns(m->s, m->r, m->secs, m->ip, m->stop, 1); return NULL; }
typedef struct { NsDevs *s; const char *ifn; int secs; volatile int *stop; int pk; } LlArg;
static void *ll_thr(void *a) { LlArg *m = a; helper_listen(m->s, m->ifn, m->secs, m->stop, m->pk); return NULL; }

int ns_scan(NsDevs *s, const NsScanOpt *o, NsProgress *pg)
{
	NsCidr r;
	NsEnv *e = &s->env;
	memset(pg, 0, sizeof *pg);
	pg->t_start = ns_ms();
	if (ns_range_parse(o->range, &r)) { snprintf(pg->msg, sizeof pg->msg, "%s", _("範圍格式不對")); pg->finished = 1; return -1; }
	int chk = ns_range_check(&r);
	if (chk == NS_R_PUBLIC) { snprintf(pg->msg, sizeof pg->msg, "%s", _("拒絕：這不是私有網段。本工具只掃描私有網段（10／172.16／192.168／100.64／169.254），公網位址完全不支援。")); pg->finished = 1; return -2; }
	if (chk == NS_R_TOOBIG || chk == NS_R_BAD) { snprintf(pg->msg, sizeof pg->msg, "%s", _("拒絕：範圍太大（最大 /22，約 1000 台）。")); pg->finished = 1; return -3; }
	const NsSpeed *sp = &ns_speeds[o->speed < 0 ? 0 : o->speed > 2 ? 2 : o->speed];
	NsLimiter lim;
	nl_init(&lim, sp->rate);
	ns_cpy(e->range, sizeof e->range, o->range);
	/* 本機介面 */
	NsIface ifs[8];
	int ni = ns_ifaces(ifs, 8), ii = -1;
	for (int i = 0; i < ni; i++) { uint32_t m = ifs[i].prefix ? ~(0xffffffffu >> ifs[i].prefix) : 0; if ((r.base & m) == ifs[i].net || (ifs[i].net & ~(0xffffffffu >> r.prefix)) == r.base) { ii = i; break; } }
	if (ii >= 0) { ns_cpy(e->iface, sizeof e->iface, ifs[ii].name); ns_cpy(e->self_ip, sizeof e->self_ip, ifs[ii].ip); ns_cpy(e->self_mac, sizeof e->self_mac, ifs[ii].mac); }
	ns_default_gw(e->gw_ip, sizeof e->gw_ip);
	ns_read_dns(e);
	e->scan_time = time(NULL);
	int total_hosts = ns_range_count(&r);
	/* 自己 */
	if (e->self_ip[0] && ns_ip_parse(e->self_ip, &(uint32_t){ 0 }) == 0) {
		pthread_mutex_lock(&s->mu);
		NsDev *me = nd_get(s, e->self_ip, e->self_mac, 1);
		if (me) { me->flags |= NS_F_SELF; me->via |= NS_VIA_SELF; if (!me->name[0]) { char h[64]; gethostname(h, sizeof h); ns_cpy(me->name, sizeof me->name, h); } me->ttl = 64; }
		pthread_mutex_unlock(&s->mu);
	}
	/* 1. 探索 */
	phase(pg, _("探索設備"), total_hosts);
	NsHelperInfo hi;
	int have_helper = o->use_helper && helper_available(&hi);
	if (!have_helper && o->use_helper && !o->use_pkexec) {
		/* 沒有權限 */
	}
	int try_pkexec = o->use_pkexec && o->use_helper && !have_helper && hi.path[0];
	int raw = (have_helper || try_pkexec) && ii >= 0;
	if (raw) {
		snprintf(pg->msg, sizeof pg->msg, "%s", _("ARP 探測…"));
		int got = helper_arp(s, &r, e->iface, sp->rate > 100 ? 100 : sp->rate, &pg->stop, try_pkexec);
		if (got >= 0) { e->raw_ok = 1; pg->helper_state = 1; }
		else raw = 0;
	}
	if (!raw) {
		pg->helper_state = 2;
		snprintf(pg->degrade, sizeof pg->degrade, "%s", _("沒有 raw socket 權限，已降級：改用 TCP 連線觸發 ARP 與 ping 探索，並讀 /proc/net/arp。精確的 ARP 探測、IP 衝突直接證據（兩個 MAC 同時回應）、LLDP／CDP 被動聆聽、DHCP 伺服器探測、封包監聽都不可用。要提升請用「取得進階權限」（pkexec）或請管理員執行 setcap cap_net_raw+ep 在輔助程式上。"));
		if (ns_firewalld_active()) { size_t dl = strlen(pg->degrade); snprintf(pg->degrade + dl, sizeof pg->degrade - dl, "%s", _("\n另外：偵測到本機啟用了 firewalld，它可能擋掉部分探測的回應（例如 ICMP 或 mDNS）；本工具只讀取、不會修改防火牆規則。")); }
		int nthr = sp->host_conc > 16 ? 16 : sp->host_conc;
		pthread_t th[16];
		Sweep sw[16];
		int per = (total_hosts + nthr - 1) / nthr, off0 = r.prefix >= 31 ? 0 : 1;
		for (int i = 0; i < nthr; i++) { sw[i] = (Sweep){ s, r, sp, &lim, &pg->stop, pg, off0 + i * per, off0 + (i + 1) * per < total_hosts + off0 ? off0 + (i + 1) * per : total_hosts + off0, o }; pthread_create(&th[i], NULL, sweep_worker, &sw[i]); }
		for (int i = 0; i < nthr; i++) pthread_join(th[i], NULL);
	}
	disco_neigh(s, &r);
	disco_dhcp_leases(s, &r);
	for (int i = s->n - 1; i >= 0; i--)        /* 排除清單：從設備表拿掉，完全不探測 */
		if (excluded(o, s->d[i]->ip) && !(s->d[i]->flags & NS_F_SELF)) { free(s->d[i]); s->d[i] = s->d[--s->n]; }
	/* 閘道 */
	if (e->gw_ip[0]) { NsDev *g = nd_find_ip(s, e->gw_ip); if (g) { g->flags |= NS_F_GW; ns_cpy(e->gw_mac, sizeof e->gw_mac, g->mac); } }
	/* 2. 被動／協定探索（與主機清單無關，同時做） */
	phase(pg, _("協定探索（mDNS／SSDP／LLDP）"), -1);
	if (o->passive > 0 && !pg->stop) {
		int secs = o->passive > 8 ? 8 : o->passive;
		pthread_t t1;
		MdnsArg ma = { s, &r, secs, e->self_ip, &pg->stop };
		pthread_create(&t1, NULL, mdns_thr, &ma);
		pthread_t t2 = 0;
		int ll = 0;
		LlArg la = { s, e->iface, secs, &pg->stop, try_pkexec };
		if (raw) { pthread_create(&t2, NULL, ll_thr, &la); ll = 1; }
		disco_ssdp(s, &r, secs, e->self_ip, &pg->stop);
		pthread_join(t1, NULL);
		if (ll) pthread_join(t2, NULL);
	}
	/* DHCP：只聽 Offer（rogue DHCP 偵測） */
	if (raw && !pg->stop) { phase(pg, _("DHCP 伺服器探測"), -1); helper_dhcp(s, e->iface, 4, &pg->stop, try_pkexec); }
	/* 3. 每台設備深入探測 */
	Pool pool;
	memset(&pool, 0, sizeof pool);
	pool.s = s; pool.o = o; pool.pg = pg; pool.sp = sp; pool.lim = &lim; pool.stop = &pg->stop;
	pthread_mutex_init(&pool.mu, NULL);
	pool.np = ns_port_list(o->ports, pool.ports, 1000);
	if (pool.np < 0) pool.np = ns_port_common(pool.ports, 1000);
	Policy pol;
	if (policy_load(&pol) == 0) {         /* 政策提到的埠一律納入探測 */
		uint16_t extra[256];
		int ne = policy_ports(&pol, extra, 256);
		for (int i = 0; i < ne && pool.np < 1090; i++) { int dup = 0; for (int k = 0; k < pool.np; k++) if (pool.ports[k] == extra[i]) dup = 1; if (!dup) pool.ports[pool.np++] = extra[i]; }
	}
	phase(pg, _("掃描埠與辨識服務"), s->n);
	pool.next = 0;
	int nthr = o->only_ip_set ? 1 : sp->host_conc;
	if (nthr > 24) nthr = 24;
	pthread_t th[24];
	for (int i = 0; i < nthr; i++) pthread_create(&th[i], NULL, worker, &pool);
	for (int i = 0; i < nthr; i++) pthread_join(th[i], NULL);
	pg->found = s->n;
	/* 4. 推論 */
	phase(pg, _("分析"), -1);
	ns_post_process(s, pg);
	ns_oui_release();
	pg->t_end = ns_ms();
	pg->finished = 1;
	e->scan_complete = !pg->stop;
	return 0;
}

void ns_post_process(NsDevs *s, NsProgress *pg)
{
	(void)pg;
	NsEnv *e = &s->env;
	/* Wi-Fi 基地台：本機無線網卡被動看到的 BSSID 與設備 MAC 比對 */
	if (!e->wifi_checked) {
		NsWifiAp ap[48];
		int n = wifi_list(ap, 48);
		e->nwifi = n;
		for (int i = 0; i < n; i++) { ns_cpy(e->wifi[i].bssid, sizeof e->wifi[i].bssid, ap[i].bssid); ns_cpy(e->wifi[i].ssid, sizeof e->wifi[i].ssid, ap[i].ssid); e->wifi[i].signal = ap[i].signal; e->wifi[i].freq = ap[i].freq; e->wifi[i].active = ap[i].active; ns_cpy(e->wifi[i].sec, sizeof e->wifi[i].sec, ap[i].sec); }
		e->wifi_checked = 1;
	}
	for (int i = 0; i < s->n; i++) {
		NsDev *d = s->d[i];
		if (d->mac[0]) for (int k = 0; k < e->nwifi; k++)
			if (!strncasecmp(d->mac, e->wifi[k].bssid, 14)) nd_ev(d, "Wi-Fi", "ssid", "%s（BSSID %s，訊號 %d%%）", e->wifi[k].ssid, e->wifi[k].bssid, e->wifi[k].signal);
		ns_infer_all(d);
		if ((d->flags & NS_F_SELF) && (d->cat == NS_CAT_UNKNOWN || d->cat == NS_CAT_PHONE)) { d->cat = NS_CAT_PC_LINUX; d->cat_conf = 70; ns_cpy(d->cat_why, sizeof d->cat_why, _("這是執行掃描的本機")); ns_cpy(d->os, sizeof d->os, "Linux"); d->os_conf = 90; }
	}
	store_labels_apply(s);
	topo_infer(s);
	char prev[18] = "";
	char gp[700];
	snprintf(gp, sizeof gp, "%s/gateway.txt", ns_data_dir());
	char *t = ns_read_file(gp, NULL);
	if (t) { char ip[40]; char m[40]; if (sscanf(t, "%39s %39s", ip, m) == 2 && !strcmp(ip, e->gw_ip)) ns_cpy(prev, sizeof prev, m); free(t); }
	ns_cpy(e->gw_mac_prev, sizeof e->gw_mac_prev, prev);
	if (e->gw_mac[0] && e->scan_complete) { char b[100]; snprintf(b, sizeof b, "%s %s\n", e->gw_ip, e->gw_mac); ns_atomic_write(gp, b, strlen(b)); }
}
