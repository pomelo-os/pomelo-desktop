/* SPDX-License-Identifier: GPL-3.0-or-later */
/* util.c — 設備表、字串、範圍與安全檢查、速率限制器、設定檔 */
#include "ns.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>

long ns_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* 把不合法或被截斷的 UTF-8 位元組換成 '?'（cairo 遇到不合法字串會讓整個繪圖環境進入錯誤狀態，之後什麼都畫不出來） */
void ns_utf8_fix(char *s)
{
	unsigned char *p = (unsigned char *)s;
	while (*p) {
		int n = *p < 0x80 ? 1 : (*p >> 5) == 6 ? 2 : (*p >> 4) == 14 ? 3 : (*p >> 3) == 30 ? 4 : 0;
		int ok = n > 0;
		for (int i = 1; ok && i < n; i++) if ((p[i] & 0xC0) != 0x80) ok = 0;
		if (ok && n == 2 && p[0] < 0xC2) ok = 0;
		if (!ok) { *p++ = '?'; continue; }
		p += n;
	}
}

void ns_cpy(char *dst, size_t n, const char *src)
{
	if (!n) return;
	size_t l = src ? strlen(src) : 0;
	if (l >= n) l = n - 1;
	/* 不要把 UTF-8 多位元組字元從中間截斷 */
	if (src && l + 1 == n && l > 0)
		while (l > 0 && ((unsigned char)src[l] & 0xC0) == 0x80) l--;
	if (src) memcpy(dst, src, l);
	dst[l] = 0;
	ns_utf8_fix(dst);
}

void ns_trim(char *s)
{
	size_t l = strlen(s), a = 0;
	while (l && isspace((unsigned char)s[l - 1])) s[--l] = 0;
	while (s[a] && isspace((unsigned char)s[a])) a++;
	if (a) memmove(s, s + a, strlen(s + a) + 1);
}

void ns_clean(char *s)
{
	char *w = s;
	int sp = 0;
	for (char *r = s; *r; r++) {
		unsigned char c = (unsigned char)*r;
		if (c < 32 || c == 127) c = ' ';
		if (c == ' ') { if (sp || w == s) continue; sp = 1; }
		else sp = 0;
		*w++ = (char)c;
	}
	while (w > s && w[-1] == ' ') w--;
	*w = 0;
	ns_utf8_fix(s);
}

int ns_strcasestr_has(const char *h, const char *needle)
{
	return h && needle && *needle && strcasestr(h, needle) != NULL;
}

/* ---------------------------------------------------------------- MAC */
int ns_mac_parse(const char *s, uint8_t *b)
{
	unsigned v[6];
	char t;
	if (!s) return -1;
	if (sscanf(s, "%x:%x:%x:%x:%x:%x%c", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &t) == 6 ||
	    sscanf(s, "%x-%x-%x-%x-%x-%x%c", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &t) == 6) goto ok;
	if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6 && strlen(s) <= 17) goto ok;
	return -1;
ok:
	for (int i = 0; i < 6; i++) { if (v[i] > 255) return -1; b[i] = (uint8_t)v[i]; }
	return 0;
}
void ns_mac_str(const uint8_t *b, char *out) { snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4], b[5]); }
void ns_mac_norm(const char *in, char *out)
{
	uint8_t b[6];
	if (ns_mac_parse(in, b) == 0) ns_mac_str(b, out); else out[0] = 0;
}
int ns_mac_is_random(const char *mac)
{
	uint8_t b[6];
	if (ns_mac_parse(mac, b)) return 0;
	return (b[0] & 2) != 0;
}
void ns_mask_mac(const char *mac, char *out)
{
	snprintf(out, 18, "%.8s:xx:xx:xx", mac && strlen(mac) >= 8 ? mac : "??:??:??");
}
void ns_mask_text(const char *s, char *out, size_t n)
{
	if (!s || !*s) { ns_cpy(out, n, ""); return; }
	size_t l = strlen(s);
	unsigned char c0 = (unsigned char)s[0];   /* s 和 out 可以是同一塊（原地去識別化）：先把要用的拿出來再寫 */
	if (c0 < 0x80) snprintf(out, n, "%c…(%zu)", c0, l);
	else snprintf(out, n, "…(%zu)", l);
}
char *ns_json_esc(const char *s, char *out, size_t n)
{
	size_t j = 0;
	for (; s && *s && j + 7 < n; s++) {
		unsigned char c = (unsigned char)*s;
		if (c == '"' || c == '\\') { out[j++] = '\\'; out[j++] = (char)c; }
		else if (c < 32) j += (size_t)snprintf(out + j, n - j, "\\u%04x", c);
		else out[j++] = (char)c;
	}
	out[j] = 0;
	return out;
}

/* ---------------------------------------------------------------- 設備表 */
void nd_init(NsDevs *s) { memset(s, 0, sizeof *s); pthread_mutex_init(&s->mu, NULL); }
void nd_free(NsDevs *s)
{
	for (int i = 0; i < s->env.nfdb; i++) { free(s->env.fdb[i].fdb); free(s->env.fdb[i].portname); }
	for (int i = 0; i < s->env.napc; i++) free(s->env.apc[i].cl);
	for (int i = 0; i < s->n; i++) free(s->d[i]);
	free(s->d);
	s->d = NULL; s->n = s->cap = 0;
}
NsDev *nd_find_ip(NsDevs *s, const char *ip)
{
	for (int i = 0; i < s->n; i++) if (ip && s->d[i]->ip[0] && !strcmp(s->d[i]->ip, ip)) return s->d[i];
	return NULL;
}
NsDev *nd_find_mac(NsDevs *s, const char *mac)
{
	for (int i = 0; i < s->n; i++) if (mac && mac[0] && !strcasecmp(s->d[i]->mac, mac)) return s->d[i];
	return NULL;
}
NsDev *nd_get(NsDevs *s, const char *ip, const char *mac, int create)
{
	char m[18] = "";
	if (mac && mac[0]) ns_mac_norm(mac, m);
	NsDev *d = NULL;
	if (ip && ip[0]) d = nd_find_ip(s, ip);
	if (!d && m[0] && !(ip && ip[0])) d = nd_find_mac(s, m);
	if (!d && m[0]) {   /* 有 IP 但是沒找到：看有沒有只知道 MAC、IP 空的 */
		NsDev *e = nd_find_mac(s, m);
		if (e && !e->ip[0]) d = e;
	}
	if (d) {
		if (m[0] && !d->mac[0]) ns_cpy(d->mac, sizeof d->mac, m);
		return d;
	}
	if (!create) return NULL;
	if (s->n == s->cap) {
		int nc = s->cap ? s->cap * 2 : 64;
		NsDev **nd = realloc(s->d, (size_t)nc * sizeof *nd);
		if (!nd) return NULL;
		s->d = nd; s->cap = nc;
	}
	d = calloc(1, sizeof *d);
	if (!d) return NULL;
	if (ip) ns_cpy(d->ip, sizeof d->ip, ip);
	if (m[0]) ns_cpy(d->mac, sizeof d->mac, m);
	d->first_seen = d->last_seen = time(NULL);
	s->d[s->n++] = d;
	return d;
}
int nd_ev(NsDev *d, const char *src, const char *key, const char *fmt, ...)
{
	char v[sizeof d->ev[0].val];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(v, sizeof v, fmt, ap);
	va_end(ap);
	ns_clean(v);
	if (!v[0]) return -1;
	for (int i = 0; i < d->nev; i++)
		if (!strcmp(d->ev[i].src, src) && !strcmp(d->ev[i].key, key) && !strcmp(d->ev[i].val, v)) return i;
	if (d->nev >= NS_MAXEV) return -1;
	NsEv *e = &d->ev[d->nev];
	ns_cpy(e->src, sizeof e->src, src);
	ns_cpy(e->key, sizeof e->key, key);
	ns_cpy(e->val, sizeof e->val, v);
	return d->nev++;
}
const char *nd_ev_get(const NsDev *d, const char *src, const char *key)
{
	for (int i = 0; i < d->nev; i++)
		if ((!src || !strcmp(d->ev[i].src, src)) && (!key || !strcmp(d->ev[i].key, key))) return d->ev[i].val;
	return NULL;
}
NsPort *nd_find_port(NsDev *d, int port, int udp)
{
	for (int i = 0; i < d->nport; i++) if (d->ports[i].port == port && d->ports[i].udp == udp) return &d->ports[i];
	return NULL;
}
void nd_port(NsDev *d, int port, int udp, const char *svc, const char *info)
{
	NsPort *p = nd_find_port(d, port, udp);
	if (!p) {
		if (d->nport >= NS_MAXPORT) return;
		p = &d->ports[d->nport++];
		memset(p, 0, sizeof *p);
		p->port = (uint16_t)port; p->udp = (uint8_t)udp;
	}
	if (svc && svc[0]) ns_cpy(p->svc, sizeof p->svc, svc);
	if (info && info[0]) { ns_cpy(p->info, sizeof p->info, info); ns_clean(p->info); }
}

static const struct { const char *key; const char *name; } cats[NS_CAT_N] = {
	{ "unknown", N_("未知") }, { "router", N_("路由器／閘道") }, { "switch", N_("交換器／集線器") }, { "ap", N_("無線基地台") },
	{ "printer", N_("印表機／複合機") }, { "camera", N_("攝影機／NVR") }, { "nas", N_("NAS") },
	{ "pc-windows", N_("電腦（Windows）") }, { "pc-linux", N_("電腦（Linux）") }, { "pc-mac", N_("電腦（Mac）") },
	{ "phone", N_("手機／平板") }, { "tv", N_("電視／串流盒") }, { "iot", N_("IoT／智慧家電") }, { "server", N_("伺服器") }, { "vm", N_("虛擬機") },
};
const char *ns_cat_name(int c) { return c >= 0 && c < NS_CAT_N ? _(cats[c].name) : _(cats[0].name); }
const char *ns_cat_key(int c) { return c >= 0 && c < NS_CAT_N ? cats[c].key : "unknown"; }
int ns_cat_from_key(const char *k)
{
	for (int i = 0; i < NS_CAT_N; i++) if (k && !strcmp(k, cats[i].key)) return i;
	return 0;
}

/* ---------------------------------------------------------------- 檔案 */
int ns_mkdir_p(const char *path)
{
	char b[512];
	ns_cpy(b, sizeof b, path);
	for (char *p = b + 1; *p; p++)
		if (*p == '/') { *p = 0; mkdir(b, 0700); *p = '/'; }
	return mkdir(b, 0700) == 0 || errno == EEXIST ? 0 : -1;
}
int ns_atomic_write(const char *path, const char *data, size_t len)
{
	char tmp[600];
	snprintf(tmp, sizeof tmp, "%s.tmp.%d.%lx", path, (int)getpid(), (unsigned long)pthread_self());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) return -1;
	size_t off = 0;
	while (off < len) {
		ssize_t w = write(fd, data + off, len - off);
		if (w < 0) { if (errno == EINTR) continue; close(fd); unlink(tmp); return -1; }
		off += (size_t)w;
	}
	fsync(fd);
	close(fd);
	if (rename(tmp, path)) { unlink(tmp); return -1; }
	return 0;
}
char *ns_read_file(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	size_t cap = 4096, n = 0;
	char *b = malloc(cap);
	while (b) {
		size_t r = fread(b + n, 1, cap - n - 1, f);
		n += r;
		if (r == 0 || n > (16u << 20)) break;
		if (n + 1 >= cap) { cap *= 2; char *nb = realloc(b, cap); if (!nb) { free(b); b = NULL; break; } b = nb; }
	}
	fclose(f);
	if (!b) return NULL;
	b[n] = 0;
	if (len) *len = n;
	return b;
}
static char data_dir[512];
void store_set_dir(const char *dir) { ns_cpy(data_dir, sizeof data_dir, dir); }
const char *ns_data_dir(void)
{
	if (!data_dir[0]) {
		const char *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
		if (x && x[0] == '/') snprintf(data_dir, sizeof data_dir, "%s/pomelo/netscan", x);
		else snprintf(data_dir, sizeof data_dir, "%s/.local/share/pomelo/netscan", h ? h : "/tmp");
	}
	ns_mkdir_p(data_dir);
	return data_dir;
}

/* 設定檔：~/.config/pomelo/netscan.conf（key=value；原子寫入） */
static char conf_buf[8192];
static int conf_loaded;
static pthread_mutex_t conf_mu = PTHREAD_MUTEX_INITIALIZER;
static void conf_path(char *out, size_t n)
{
	const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
	if (x && x[0] == '/') snprintf(out, n, "%s/pomelo", x);
	else snprintf(out, n, "%s/.config/pomelo", h ? h : "/tmp");
	ns_mkdir_p(out);
	size_t l = strlen(out);
	snprintf(out + l, n - l, "/netscan.conf");
}
static void conf_load(void)
{
	if (conf_loaded) return;
	conf_loaded = 1;
	char p[600];
	conf_path(p, sizeof p);
	size_t l;
	char *t = ns_read_file(p, &l);
	if (t) { ns_cpy(conf_buf, sizeof conf_buf, t); free(t); }
}
const char *ns_conf_get(const char *key, const char *def)
{
	static char ret[256];
	pthread_mutex_lock(&conf_mu);
	conf_load();
	size_t kl = strlen(key);
	for (char *p = conf_buf; *p;) {
		char *e = strchr(p, '\n');
		size_t ll = e ? (size_t)(e - p) : strlen(p);
		if (ll > kl && !strncmp(p, key, kl) && p[kl] == '=') {
			snprintf(ret, sizeof ret, "%.*s", (int)(ll - kl - 1 < sizeof ret - 1 ? ll - kl - 1 : sizeof ret - 1), p + kl + 1);
			pthread_mutex_unlock(&conf_mu);
			return ret;
		}
		if (!e) break;
		p = e + 1;
	}
	pthread_mutex_unlock(&conf_mu);
	return def;
}
int ns_conf_int(const char *key, int def) { const char *v = ns_conf_get(key, NULL); return v ? atoi(v) : def; }
void ns_conf_set(const char *key, const char *val)
{
	pthread_mutex_lock(&conf_mu);
	conf_load();
	char out[sizeof conf_buf];
	size_t o = 0, kl = strlen(key);
	for (char *p = conf_buf; *p;) {
		char *e = strchr(p, '\n');
		size_t ll = e ? (size_t)(e - p) : strlen(p);
		if (!(ll > kl && !strncmp(p, key, kl) && p[kl] == '=') && o + ll + 2 < sizeof out) { memcpy(out + o, p, ll); o += ll; out[o++] = '\n'; }
		if (!e) break;
		p = e + 1;
	}
	if (val && o + kl + strlen(val) + 3 < sizeof out) o += (size_t)snprintf(out + o, sizeof out - o, "%s=%s\n", key, val);
	out[o] = 0;
	memcpy(conf_buf, out, o + 1);
	char p[600];
	conf_path(p, sizeof p);
	ns_atomic_write(p, conf_buf, strlen(conf_buf));
	pthread_mutex_unlock(&conf_mu);
}

/* ---------------------------------------------------------------- IP 與範圍 */
int ns_ip_parse(const char *s, uint32_t *ip)
{
	struct in_addr a;
	if (!s || !*s) return -1;
	for (const char *p = s; *p; p++) if (!isdigit((unsigned char)*p) && *p != '.') return -1;
	if (inet_pton(AF_INET, s, &a) != 1) return -1;
	*ip = ntohl(a.s_addr);
	return 0;
}
void ns_ip_str(uint32_t ip, char *out) { snprintf(out, 16, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255); }
int ns_ip_private(uint32_t ip)
{
	if ((ip >> 24) == 10) return 1;
	if ((ip >> 20) == (172u << 4 | 1)) return 1;            /* 172.16/12 */
	if ((ip >> 16) == (192u << 8 | 168)) return 1;
	if ((ip >> 22) == ((100u << 2) | 1)) return 1;          /* 100.64/10 */
	if ((ip >> 16) == (169u << 8 | 254)) return 1;
	if ((ip >> 24) == 127) return 1;
	return 0;
}
int ns_ip_allowed_str(const char *s)
{
	uint32_t ip;
	if (!s) return 0;
	if (ns_ip_parse(s, &ip) == 0) return ns_ip_private(ip);
	struct in6_addr a6;
	char t[64];
	ns_cpy(t, sizeof t, s);
	char *pc = strchr(t, '%');
	if (pc) *pc = 0;
	if (inet_pton(AF_INET6, t, &a6) == 1) {
		if (a6.s6_addr[0] == 0xfe && (a6.s6_addr[1] & 0xc0) == 0x80) return 1;   /* fe80::/10 */
		if ((a6.s6_addr[0] & 0xfe) == 0xfc) return 1;                             /* fc00::/7 ULA */
		static const uint8_t lo[16] = { [15] = 1 };
		if (!memcmp(a6.s6_addr, lo, 16)) return 1;
	}
	return 0;
}
static uint32_t maskof(int p) { return p <= 0 ? 0 : p >= 32 ? 0xffffffffu : ~(0xffffffffu >> p); }
int ns_range_parse(const char *s, NsCidr *c)
{
	char t[96];
	ns_cpy(t, sizeof t, s ? s : "");
	ns_trim(t);
	if (!t[0]) return -1;
	char *dash = strchr(t, '-');
	if (dash) {
		*dash = 0;
		uint32_t a, b;
		char *e = dash + 1;
		char full[32];
		if (!strchr(e, '.')) {   /* 10.0.0.1-40 */
			char *ld = strrchr(t, '.');
			if (!ld) return -1;
			snprintf(full, sizeof full, "%.*s.%s", (int)(ld - t), t, e);
			e = full;
		}
		ns_trim(t);
		if (ns_ip_parse(t, &a) || ns_ip_parse(e, &b) || b < a) return -1;
		int p = 32;
		while (p > 0 && (a & maskof(p)) != (b & maskof(p))) p--;
		c->base = a & maskof(p); c->prefix = p;
		return 0;
	}
	char *sl = strchr(t, '/');
	int p = 32;
	if (sl) {
		*sl = 0;
		char *end;
		long v = strtol(sl + 1, &end, 10);
		if (*end || end == sl + 1 || v < 0 || v > 32) return -1;
		p = (int)v;
	}
	uint32_t ip;
	if (ns_ip_parse(t, &ip)) return -1;
	c->base = ip & maskof(p); c->prefix = p;
	return 0;
}
int ns_range_check(const NsCidr *c)
{
	if (!c || c->prefix < 0 || c->prefix > 32) return NS_R_BAD;
	uint32_t last = c->base | ~maskof(c->prefix);
	/* 起點與終點都要是私有位址；範圍必須整個在同一個私有區塊裡（不會跨進公網） */
	if (!ns_ip_private(c->base) || !ns_ip_private(last)) return NS_R_PUBLIC;
	static const struct { uint32_t base; int p; } blocks[] = { { 0x0a000000, 8 }, { 0xac100000, 12 }, { 0xc0a80000, 16 }, { 0x64400000, 10 }, { 0xa9fe0000, 16 }, { 0x7f000000, 8 } };
	int inside = 0;
	for (size_t i = 0; i < LEN_(blocks); i++)
		if ((c->base & maskof(blocks[i].p)) == blocks[i].base && (last & maskof(blocks[i].p)) == blocks[i].base) inside = 1;
	if (!inside) return NS_R_PUBLIC;
	if (c->prefix < 22) return NS_R_TOOBIG;
	if (c->prefix < 24) return NS_R_CONFIRM;
	return NS_R_OK;
}
int ns_range_count(const NsCidr *c) { return c->prefix >= 31 ? (1 << (32 - c->prefix)) : (int)((1u << (32 - c->prefix)) - 2); }

int ns_ifaces(NsIface *out, int max)
{
	struct ifaddrs *ifa, *p;
	int n = 0;
	if (getifaddrs(&ifa)) return 0;
	for (p = ifa; p && n < max; p = p->ifa_next) {
		if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET || !(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK)) continue;
		uint32_t ip = ntohl(((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr);
		uint32_t m = ntohl(((struct sockaddr_in *)p->ifa_netmask)->sin_addr.s_addr);
		if (!ns_ip_private(ip)) continue;
		NsIface *o = &out[n++];
		memset(o, 0, sizeof *o);
		ns_cpy(o->name, sizeof o->name, p->ifa_name);
		ns_ip_str(ip, o->ip);
		int pr = 0;
		while (pr < 32 && (m & (0x80000000u >> pr))) pr++;
		o->prefix = pr; o->addr = ip; o->net = ip & m; o->up = 1;
		char path[128];
		snprintf(path, sizeof path, "/sys/class/net/%s/wireless", p->ifa_name);
		o->wifi = access(path, F_OK) == 0;
		snprintf(path, sizeof path, "/sys/class/net/%s/address", p->ifa_name);
		size_t l;
		char *t = ns_read_file(path, &l);
		if (t) { ns_trim(t); ns_mac_norm(t, o->mac); free(t); }
	}
	freeifaddrs(ifa);
	return n;
}

/* ---------------------------------------------------------------- 速率限制（令牌桶） */
void nl_init(NsLimiter *l, double per_sec)
{
	l->rate = per_sec > 0 ? per_sec : 1;
	l->tokens = l->rate > 10 ? 10 : l->rate;   /* 突發量很小：一次最多十個 */
	l->last = ns_ms();
	pthread_mutex_init(&l->mu, NULL);
}
static void nl_refill(NsLimiter *l)
{
	long now = ns_ms();
	double cap = l->rate > 10 ? 10 : l->rate;
	l->tokens += (now - l->last) * l->rate / 1000.0;
	if (l->tokens > cap) l->tokens = cap;
	l->last = now;
}
int nl_try(NsLimiter *l)
{
	pthread_mutex_lock(&l->mu);
	nl_refill(l);
	int ok = l->tokens >= 1;
	if (ok) l->tokens -= 1;
	pthread_mutex_unlock(&l->mu);
	return ok;
}
void nl_take(NsLimiter *l, int unused)
{
	(void)unused;
	for (;;) {
		if (nl_try(l)) return;
		usleep((useconds_t)(500000 / l->rate > 2000 ? 500000 / l->rate : 2000));
	}
}

/* 本機 firewalld 是否在跑（唯讀偵測，Fedora／Rocky 預設啟用）：只看 /run 下的 pid 檔與 systemctl is-active，不呼叫 firewall-cmd、不改任何規則。
 * 用途：只是在說明裡提醒「本機防火牆可能擋掉部分探測的回應」；不影響掃描行為。 */
int ns_firewalld_active(void)
{
	if (getenv("NS_TEST_FIREWALLD")) return atoi(getenv("NS_TEST_FIREWALLD"));
	struct stat st;
	if (stat("/run/firewalld.pid", &st) == 0 || stat("/run/firewalld", &st) == 0) {
		FILE *f = fopen("/run/firewalld.pid", "r");
		if (f) { int pid = 0; if (fscanf(f, "%d", &pid) == 1 && pid > 0 && kill(pid, 0) == 0) { fclose(f); return 1; } fclose(f); return 0; }
	}
	pid_t pid = fork();
	if (pid == 0) {
		int nul = open("/dev/null", O_RDWR);
		dup2(nul, 1); dup2(nul, 2);
		execlp("systemctl", "systemctl", "is-active", "--quiet", "firewalld", (char *)NULL);
		_exit(127);
	}
	if (pid < 0) return 0;
	int stt = 0;
	waitpid(pid, &stt, 0);
	return WIFEXITED(stt) && WEXITSTATUS(stt) == 0;
}
