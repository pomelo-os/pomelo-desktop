/* SPDX-License-Identifier: GPL-3.0-or-later */
/* probe.c — 埠掃描（TCP connect）與服務辨識
 *
 * 全部是唯讀：只做 TCP 連線、讀 banner、送合法的協定握手（HTTP GET、IPP Get-Printer-Attributes、RTSP OPTIONS、
 * TLS ClientHello、SMB2 協商）。不登入、不猜密碼、不送列印資料（9100 只判斷連得上就立刻關閉）。
 * 每個進入點都先檢查目標是私有位址。
 */
#include "ns.h"
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>

const NsSpeed ns_speeds[3] = {
	/* rate host_conc port_conc connect_ms retries udp */
	{ 40, 4, 2, 1500, 1, 1 },      /* 溫和 */
	{ 150, 12, 4, 1000, 1, 1 },    /* 標準 */
	{ 400, 24, 8, 700, 0, 1 },     /* 快速（仍有每秒上限，不是洪水） */
};

static int set_nb(int fd) { int f = fcntl(fd, F_GETFL); return fcntl(fd, F_SETFL, f | O_NONBLOCK); }
static int sa_of(const char *ip, int port, struct sockaddr_storage *ss, socklen_t *sl)
{
	memset(ss, 0, sizeof *ss);
	if (!ns_ip_allowed_str(ip)) return -1;               /* 安全邊界 */
	struct sockaddr_in *a = (struct sockaddr_in *)ss;
	if (inet_pton(AF_INET, ip, &a->sin_addr) == 1) { a->sin_family = AF_INET; a->sin_port = htons((uint16_t)port); *sl = sizeof *a; return 0; }
	struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)ss;
	char t[64];
	ns_cpy(t, sizeof t, ip);
	char *pc = strchr(t, '%');
	if (pc) { *pc = 0; a6->sin6_scope_id = (uint32_t)atoi(pc + 1); }
	if (inet_pton(AF_INET6, t, &a6->sin6_addr) == 1) { a6->sin6_family = AF_INET6; a6->sin6_port = htons((uint16_t)port); *sl = sizeof *a6; return 0; }
	return -1;
}

/* 阻塞式（有逾時）連線 */
static int tcp_open(const char *ip, int port, int ms)
{
	struct sockaddr_storage ss;
	socklen_t sl;
	if (sa_of(ip, port, &ss, &sl)) return -1;
	int fd = socket(ss.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;
	set_nb(fd);
	if (connect(fd, (struct sockaddr *)&ss, sl) && errno != EINPROGRESS) { close(fd); return -1; }
	struct pollfd pf = { fd, POLLOUT, 0 };
	if (poll(&pf, 1, ms) <= 0) { close(fd); return -1; }
	int e = 0; socklen_t el = sizeof e;
	getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el);
	if (e) { close(fd); return -1; }
	return fd;
}

/* ---------------------------------------------------------------- TLS（選用：執行時才載入 libssl；沒有就只做憑證主體） */
typedef struct {
	void *h;
	void *(*method)(void); void *(*ctx_new)(void *); void (*ctx_free)(void *); long (*ctx_ctrl)(void *, int, long, void *);
	int (*set_ciphers)(void *, const char *); void *(*ssl_new)(void *); int (*set_fd)(void *, int); int (*connect)(void *);
	int (*read)(void *, void *, int); int (*write)(void *, const void *, int); void (*ssl_free)(void *); long (*ssl_ctrl)(void *, int, long, void *);
	int ok;
} Ssl;
static Ssl SS;
static pthread_once_t ssl_once = PTHREAD_ONCE_INIT;
static void ssl_load(void)
{
	static const char *const names[] = { "libssl.so.3", "libssl.so.1.1", "libssl.so", NULL };
	for (int i = 0; names[i] && !SS.h; i++) SS.h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
	if (!SS.h) return;
#define L(f, n) *(void **)&SS.f = dlsym(SS.h, n)
	L(method, "TLS_client_method"); L(ctx_new, "SSL_CTX_new"); L(ctx_free, "SSL_CTX_free"); L(ctx_ctrl, "SSL_CTX_ctrl");
	L(set_ciphers, "SSL_CTX_set_cipher_list"); L(ssl_new, "SSL_new"); L(set_fd, "SSL_set_fd"); L(connect, "SSL_connect");
	L(read, "SSL_read"); L(write, "SSL_write"); L(ssl_free, "SSL_free"); L(ssl_ctrl, "SSL_ctrl");
#undef L
	SS.ok = SS.method && SS.ctx_new && SS.ssl_new && SS.set_fd && SS.connect && SS.read && SS.write && SS.ssl_free && SS.ctx_free;
}
typedef struct { int fd; void *ssl, *ctx; } Conn;
static int conn_open(Conn *c, const char *ip, int port, int tls, int ms)
{
	memset(c, 0, sizeof *c);
	c->fd = tcp_open(ip, port, ms);
	if (c->fd < 0) return -1;
	if (tls) {
		pthread_once(&ssl_once, ssl_load);
		if (!SS.ok) { close(c->fd); return -1; }
		c->ctx = SS.ctx_new(SS.method());
		if (!c->ctx) { close(c->fd); return -1; }
		if (SS.set_ciphers) SS.set_ciphers(c->ctx, "DEFAULT:@SECLEVEL=0");
		if (SS.ctx_ctrl) SS.ctx_ctrl(c->ctx, 123, 0x0301, NULL);          /* 最低 TLS 1.0：老設備 */
		c->ssl = SS.ssl_new(c->ctx);
		int fl = fcntl(c->fd, F_GETFL);
		fcntl(c->fd, F_SETFL, fl & ~O_NONBLOCK);
		struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
		setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
		setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
		SS.set_fd(c->ssl, c->fd);
		if (SS.connect(c->ssl) != 1) { SS.ssl_free(c->ssl); SS.ctx_free(c->ctx); close(c->fd); return -1; }
	}
	return 0;
}
static int conn_wait(Conn *c, int ms)
{
	if (c->ssl) return 1;   /* SSL 已設 SO_RCVTIMEO */
	struct pollfd pf = { c->fd, POLLIN, 0 };
	return poll(&pf, 1, ms) > 0;
}
static int conn_read(Conn *c, void *b, int n, int ms)
{
	if (c->ssl) return SS.read(c->ssl, b, n);
	if (!conn_wait(c, ms)) return 0;
	return (int)recv(c->fd, b, (size_t)n, 0);
}
static int conn_write(Conn *c, const void *b, int n)
{
	if (c->ssl) return SS.write(c->ssl, b, n);
	return (int)send(c->fd, b, (size_t)n, MSG_NOSIGNAL);
}
static void conn_close(Conn *c)
{
	if (c->ssl) { SS.ssl_free(c->ssl); SS.ctx_free(c->ctx); }
	if (c->fd >= 0) close(c->fd);
	c->fd = -1;
}

/* ---------------------------------------------------------------- TCP 連線埠掃描 */
void probe_tcp_fingerprint(NsDev *d, int fd_unused)
{
	(void)d; (void)fd_unused;
}
static void fp_from_fd(NsDev *d, int fd)
{
	struct tcp_info ti;
	socklen_t l = sizeof ti;
	memset(&ti, 0, sizeof ti);
	if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &ti, &l)) return;
	char o[100];
	snprintf(o, sizeof o, "mss=%u wscale=%u%s%s%s", ti.tcpi_snd_mss + 0u, (ti.tcpi_options & 4) ? ti.tcpi_snd_wscale : 0u,
	         (ti.tcpi_options & 1) ? " ts" : "", (ti.tcpi_options & 2) ? " sack" : "", (ti.tcpi_options & 8) ? " ecn" : "");
	nd_ev(d, "TCP", "fp", "%s", o);
}

int probe_tcp_ports(NsDev *d, const uint16_t *ports, int np, const NsSpeed *sp, NsLimiter *lim, volatile int *stop)
{
	struct sockaddr_storage ss;
	socklen_t sl;
	if (sa_of(d->ip, 1, &ss, &sl)) return -1;
	int conc = sp->port_conc;
	if (d->flags & NS_F_FRAGILE) conc = 1;               /* 脆弱設備：一次一個 */
	if (conc > 16) conc = 16;
	struct { int fd; int port; long t0; int tries; } cur[16];
	int ncur = 0, next = 0, open_n = 0, fp_done = 0, refused = 0;
	int retry_q[256], nretry = 0;
	(void)retry_q; (void)nretry;
	while ((next < np || ncur) && !(stop && *stop)) {
		while (ncur < conc && next < np) {
			nl_take(lim, 0);
			if (d->flags & NS_F_FRAGILE) usleep(40000);
			int port = ports[next++];
			sa_of(d->ip, port, &ss, &sl);
			int fd = socket(ss.ss_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
			if (fd < 0) continue;
			int r = connect(fd, (struct sockaddr *)&ss, sl);
			if (r == 0 || errno == EINPROGRESS) { cur[ncur].fd = fd; cur[ncur].port = port; cur[ncur].t0 = ns_ms(); cur[ncur].tries = 0; ncur++; }
			else { if (errno == ECONNREFUSED) refused = 1; close(fd); }
		}
		if (!ncur) break;
		struct pollfd pf[16];
		for (int i = 0; i < ncur; i++) { pf[i].fd = cur[i].fd; pf[i].events = POLLOUT; pf[i].revents = 0; }
		poll(pf, (nfds_t)ncur, 60);
		long now = ns_ms();
		for (int i = 0; i < ncur;) {
			int done = 0;
			if (pf[i].revents) {
				int e = 0; socklen_t el = sizeof e;
				getsockopt(cur[i].fd, SOL_SOCKET, SO_ERROR, &e, &el);
				if (!e) {
					open_n++;
					nd_port(d, cur[i].port, 0, ns_port_name(cur[i].port, 0), NULL);
					if (!fp_done) { fp_from_fd(d, cur[i].fd); fp_done = 1; }
				} else if (e == ECONNREFUSED) refused = 1;
				done = 1;
			} else if (now - cur[i].t0 > sp->connect_ms) done = 1;
			if (done) {
				close(cur[i].fd);
				cur[i] = cur[ncur - 1]; pf[i] = pf[ncur - 1]; ncur--;
			} else i++;
		}
	}
	for (int i = 0; i < ncur; i++) close(cur[i].fd);
	if (open_n || refused) d->via |= NS_VIA_TCP;
	return open_n;
}

/* ---------------------------------------------------------------- ICMP（ping 子行程） */
/* 無特權的 ICMP 資料報 socket（核心的 ping_group_range 允許時）：不需要 setuid 的 ping，也能讀到回應的 TTL */
static int ping_dgram(const char *ip, int timeout_ms, int *ttl)
{
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_ICMP);
	if (fd < 0) return -1;
	int one = 1;
	setsockopt(fd, IPPROTO_IP, IP_RECVTTL, &one, sizeof one);
	struct sockaddr_in a = { .sin_family = AF_INET };
	inet_pton(AF_INET, ip, &a.sin_addr);
	uint8_t pkt[16] = { 8, 0, 0, 0, 0x50, 0x4e, 0, 1, 'n', 's', 'c', 'a', 'n', 0, 0, 0 };
	uint16_t sum = 0;
	uint32_t acc = 0;
	for (int i = 0; i < 16; i += 2) acc += (uint32_t)(pkt[i] << 8 | pkt[i + 1]);
	while (acc >> 16) acc = (acc & 0xffff) + (acc >> 16);
	sum = (uint16_t)~acc;
	pkt[2] = (uint8_t)(sum >> 8); pkt[3] = (uint8_t)sum;
	if (sendto(fd, pkt, sizeof pkt, 0, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return -1; }
	long end = ns_ms() + timeout_ms;
	int ok = 0;
	while (!ok) {
		long left = end - ns_ms();
		if (left <= 0) break;
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, (int)left) <= 0) break;
		uint8_t buf[256], cb[128];
		struct iovec iov = { buf, sizeof buf };
		struct sockaddr_in from;
		struct msghdr mh = { .msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb };
		ssize_t n = recvmsg(fd, &mh, 0);
		if (n < 8 || buf[0] != 0 || from.sin_addr.s_addr != a.sin_addr.s_addr) continue;
		ok = 1;
		for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c))
			if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TTL && ttl) *ttl = *(int *)CMSG_DATA(c);
	}
	close(fd);
	return ok;
}
int probe_ping(const char *ip, int timeout_ms, int *ttl)
{
	uint32_t a;
	if (ns_ip_parse(ip, &a) || !ns_ip_private(a)) return 0;      /* 只做 IPv4 私有位址 */
	int dg = ping_dgram(ip, timeout_ms, ttl);
	if (dg >= 0) return dg;                                      /* -1 才是「這個系統不能用 ICMP 資料報」，改用 ping 子行程 */
	int pfd[2];
	if (pipe2(pfd, O_CLOEXEC)) return 0;
	pid_t pid = fork();
	if (pid < 0) { close(pfd[0]); close(pfd[1]); return 0; }
	if (pid == 0) {
		dup2(pfd[1], 1);
		int nul = open("/dev/null", O_WRONLY);
		dup2(nul, 2);
		char w[16];
		snprintf(w, sizeof w, "%d", timeout_ms / 1000 > 0 ? timeout_ms / 1000 : 1);
		setenv("LC_ALL", "C", 1);
		execlp("ping", "ping", "-c", "1", "-n", "-W", w, ip, (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	char buf[1024];
	size_t n = 0;
	ssize_t r;
	long end = ns_ms() + timeout_ms + 1500;
	while (n < sizeof buf - 1 && ns_ms() < end) {
		struct pollfd pf = { pfd[0], POLLIN, 0 };
		if (poll(&pf, 1, 200) <= 0) { if (waitpid(pid, NULL, WNOHANG) == pid) { pid = 0; break; } continue; }
		r = read(pfd[0], buf + n, sizeof buf - 1 - n);
		if (r <= 0) break;
		n += (size_t)r;
	}
	buf[n] = 0;
	close(pfd[0]);
	if (pid) { kill(pid, SIGKILL); waitpid(pid, NULL, 0); }
	char *t = strstr(buf, "ttl=");
	if (!t) t = strstr(buf, "TTL=");
	if (t) { if (ttl) *ttl = atoi(t + 4); return 1; }
	return strstr(buf, "bytes from") != NULL;
}

/* ---------------------------------------------------------------- 文字小工具 */
static void rd_banner(const char *ip, int port, int ms, char *out, size_t n, const char *send_first, int telnet)
{
	out[0] = 0;
	int fd = tcp_open(ip, port, ms);
	if (fd < 0) return;
	Conn c = { fd, NULL, NULL };
	if (send_first) conn_write(&c, send_first, (int)strlen(send_first));
	char b[512];
	int len = conn_read(&c, b, sizeof b - 1, ms);
	conn_close(&c);
	if (len <= 0) return;
	size_t k = 0;
	for (int i = 0; i < len && k + 1 < n; i++) {
		unsigned char ch = (unsigned char)b[i];
		if (telnet && ch == 0xff) { i += 2; continue; }     /* 忽略 Telnet 選項協商（不回應） */
		out[k++] = (ch >= 32 && ch < 127) || ch >= 0x80 ? (char)ch : (ch == '\n' || ch == '\r' ? ' ' : ' ');
	}
	out[k] = 0;
	ns_clean(out);
}
static const char *hdr(const char *h, const char *name, char *out, size_t n)
{
	size_t nl = strlen(name);
	for (const char *p = h; p && *p; p = strstr(p, "\n")) {
		if (*p == '\n') p++;
		if (!*p) break;
		if (!strncasecmp(p, name, nl) && p[nl] == ':') {
			p += nl + 1;
			while (*p == ' ' || *p == '\t') p++;
			size_t l = strcspn(p, "\r\n");
			if (l >= n) l = n - 1;
			memcpy(out, p, l); out[l] = 0;
			return out;
		}
	}
	return NULL;
}
static void html_title(const char *body, char *out, size_t n)
{
	out[0] = 0;
	const char *t = strcasestr(body, "<title");
	if (!t) return;
	t = strchr(t, '>');
	if (!t) return;
	t++;
	const char *e = strcasestr(t, "</title");
	size_t l = e ? (size_t)(e - t) : strlen(t);
	if (l >= n) l = n - 1;
	memcpy(out, t, l); out[l] = 0;
	ns_clean(out);
}

int http_get(const char *ip, int port, int tls, const char *path, char *out, size_t cap, int *status, int maxms)
{
	Conn c;
	if (conn_open(&c, ip, port, tls, maxms)) return -1;
	char req[300];
	snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: " NS_UA "\r\nAccept: */*\r\nConnection: close\r\n\r\n", path, ip);
	conn_write(&c, req, (int)strlen(req));
	size_t n = 0;
	long end = ns_ms() + maxms + 1500;
	while (n < cap - 1 && ns_ms() < end) {
		int r = conn_read(&c, out + n, (int)(cap - 1 - n), maxms);
		if (r <= 0) break;
		n += (size_t)r;
	}
	conn_close(&c);
	out[n] = 0;
	if (status) *status = (n > 12 && !strncmp(out, "HTTP/", 5)) ? atoi(out + 9) : 0;
	return (int)n;
}

static uint32_t crc32_buf(const uint8_t *p, size_t n)
{
	uint32_t c = 0xffffffffu;
	for (size_t i = 0; i < n; i++) { c ^= p[i]; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & -(c & 1)); }
	return ~c;
}

static void probe_http(NsDev *d, int port, int tls, int ms, int favicon)
{
	char *buf = malloc(14000);
	if (!buf) return;
	int st = 0;
	int n = http_get(d->ip, port, tls, "/", buf, 14000, &st, ms);
	if (n <= 0) { free(buf); return; }
	char *body = strstr(buf, "\r\n\r\n");
	if (body) { *body = 0; body += 4; } else body = buf + n;
	char v[200], t[160];
	const char *svc = tls ? "https" : "http";
	if (hdr(buf, "Server", v, sizeof v)) { nd_ev(d, "HTTP", "server", "%s", v); }
	char info[110] = "";
	if (hdr(buf, "Server", v, sizeof v)) ns_cpy(info, sizeof info, v);
	if (hdr(buf, "WWW-Authenticate", v, sizeof v)) {
		char *r = strcasestr(v, "realm=");
		if (r) { r += 6; if (*r == '"') r++; char *q = strchr(r, '"'); if (q) *q = 0; nd_ev(d, "HTTP", "realm", "%s", r); }
	}
	if (hdr(buf, "X-Powered-By", v, sizeof v)) nd_ev(d, "HTTP", "x-powered-by", "%s", v);
	if (hdr(buf, "Location", v, sizeof v)) nd_ev(d, "HTTP", "location", "%s", v);
	html_title(body, t, sizeof t);
	if (t[0]) { nd_ev(d, "HTTP", "title", "%s", t); if (!info[0]) ns_cpy(info, sizeof info, t); }
	if (st) { char x[16]; snprintf(x, sizeof x, "HTTP %d", st); if (!info[0]) ns_cpy(info, sizeof info, x); }
	nd_port(d, port, 0, svc, info);
	if (favicon) {
		char *fb = malloc(16000);
		if (fb) {
			int s2 = 0;
			int fn = http_get(d->ip, port, tls, "/favicon.ico", fb, 16000, &s2, ms);
			char *fbody = fn > 0 ? strstr(fb, "\r\n\r\n") : NULL;
			if (fbody && s2 == 200 && fn - (fbody + 4 - fb) > 16) nd_ev(d, "HTTP", "favicon-crc32", "%08x", crc32_buf((uint8_t *)fbody + 4, (size_t)(fn - (fbody + 4 - fb))));
			free(fb);
		}
	}
	free(buf);
}

/* ---------------------------------------------------------------- TLS 憑證（自己解析 ServerHello 的 Certificate；只提供 TLS1.2，所以憑證是明文） */
static void dn_str(const uint8_t *p, size_t len, char *out, size_t n)
{
	/* Name ::= SEQ OF SET OF SEQ { OID, value } */
	out[0] = 0;
	size_t k = 0;
	int tag;
	const uint8_t *v;
	size_t vl;
	while (len > 0) {
		int r = ber_next(p, len, &tag, &v, &vl);
		if (r < 0 || tag != 0x31) break;
		p += r; len -= (size_t)r;
		int r2 = ber_next(v, vl, &tag, &v, &vl);
		if (r2 < 0 || tag != 0x30) continue;
		const uint8_t *ov; size_t ol; const uint8_t *vv; size_t vvl; int t2, t3;
		int a = ber_next(v, vl, &t2, &ov, &ol);
		if (a < 0 || t2 != 6) continue;
		if (ber_next(v + a, vl - (size_t)a, &t3, &vv, &vvl) < 0) continue;
		const char *key = NULL;
		if (ol == 3 && ov[0] == 0x55 && ov[1] == 4) key = ov[2] == 3 ? "CN" : ov[2] == 10 ? "O" : ov[2] == 11 ? "OU" : ov[2] == 6 ? "C" : ov[2] == 7 ? "L" : NULL;
		if (!key) continue;
		char val[120];
		snprintf(val, sizeof val, "%.*s", (int)(vvl < sizeof val - 1 ? vvl : sizeof val - 1), (const char *)vv);
		k += (size_t)snprintf(out + k, n - k, "%s%s=%s", k ? ", " : "", key, val);
		if (k + 2 >= n) break;
	}
	ns_clean(out);
}
static void time_str(const uint8_t *v, size_t vl, int gen, char *out, size_t n)
{
	/* UTCTime YYMMDDHHMMSSZ／GeneralizedTime YYYYMMDD… */
	char t[20] = "";
	if (!gen && vl >= 6) snprintf(t, sizeof t, "%s%.2s-%.2s-%.2s", v[0] < '5' ? "20" : "19", (const char *)v, (const char *)v + 2, (const char *)v + 4);
	else if (gen && vl >= 8) snprintf(t, sizeof t, "%.4s-%.2s-%.2s", (const char *)v, (const char *)v + 4, (const char *)v + 6);
	ns_cpy(out, n, t);
}
int tls_parse_cert(const uint8_t *der, size_t len, char *subj, size_t sn, char *issuer, size_t in, char *notafter, size_t nn, char *extra, size_t xn)
{
	if (extra && xn) extra[0] = 0;
	int tag;
	const uint8_t *v;
	size_t vl;
	if (ber_next(der, len, &tag, &v, &vl) < 0 || tag != 0x30) return -1;
	const uint8_t *tbs; size_t tl;
	if (ber_next(v, vl, &tag, &tbs, &tl) < 0 || tag != 0x30) return -1;
	const uint8_t *p = tbs; size_t l = tl;
	int idx = 0;
	if (l > 0 && p[0] == 0xa0) { int r = ber_next(p, l, &tag, &v, &vl); if (r < 0) return -1; p += r; l -= (size_t)r; }
	while (l > 0 && idx < 6) {
		const uint8_t *e; size_t el;
		int r = ber_next(p, l, &tag, &e, &el);
		if (r < 0) return -1;
		/* 0 serial、1 sigalg、2 issuer、3 validity、4 subject */
		if (idx == 2 && issuer) dn_str(e, el, issuer, in);
		if (idx == 3 && notafter) {
			int t1; const uint8_t *a; size_t al;
			int r1 = ber_next(e, el, &t1, &a, &al);
			if (r1 > 0 && ber_next(e + r1, el - (size_t)r1, &t1, &a, &al) > 0) time_str(a, al, t1 == 0x18, notafter, nn);
		}
		if (idx == 4 && subj) dn_str(e, el, subj, sn);
		if (idx == 1 && extra && xn) {   /* 簽章演算法：sha1WithRSA = 1.2.840.113549.1.1.5 */
			int t1; const uint8_t *a; size_t al;
			if (ber_next(e, el, &t1, &a, &al) > 0 && t1 == 6) {
				static const uint8_t sha1[] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x05 }, md5[] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x04 };
				if (al == sizeof sha1 && !memcmp(a, sha1, al)) snprintf(extra + strlen(extra), xn - strlen(extra), "sig=sha1 ");
				else if (al == sizeof md5 && !memcmp(a, md5, al)) snprintf(extra + strlen(extra), xn - strlen(extra), "sig=md5 ");
			}
		}
		if (idx == 5 && extra && xn) {   /* SubjectPublicKeyInfo：RSA 金鑰長度 */
			int t1; const uint8_t *a; size_t al;
			int r1 = ber_next(e, el, &t1, &a, &al);
			const uint8_t *bs; size_t bl;
			if (r1 > 0 && ber_next(e + r1, el - (size_t)r1, &t1, &bs, &bl) > 0 && t1 == 3 && bl > 8) {
				const uint8_t *sq; size_t sl;
				if (ber_next(bs + 1, bl - 1, &t1, &sq, &sl) > 0 && t1 == 0x30) {
					const uint8_t *nn; size_t nl;
					if (ber_next(sq, sl, &t1, &nn, &nl) > 0 && t1 == 2) { while (nl > 1 && nn[0] == 0) { nn++; nl--; } snprintf(extra + strlen(extra), xn - strlen(extra), "rsa=%zu", nl * 8); }
				}
			}
		}
		p += r; l -= (size_t)r; idx++;
	}
	return 0;
}

int tls_peek_cert(const char *ip, int port, char *subj, size_t sn, char *issuer, size_t in, char *notafter, size_t nn, char *extra, size_t xn, int maxms)
{
	if (extra && xn) extra[0] = 0;
	subj[0] = 0; issuer[0] = 0; notafter[0] = 0;
	int fd = tcp_open(ip, port, maxms);
	if (fd < 0) return -1;
	/* ClientHello：TLS 1.2 為上限（不放 supported_versions），憑證就會是明文 */
	static const uint8_t suites[] = { 0xc0, 0x2f, 0xc0, 0x30, 0xc0, 0x2b, 0xc0, 0x2c, 0xcc, 0xa8, 0xcc, 0xa9, 0xc0, 0x13, 0xc0, 0x14, 0x00, 0x9c, 0x00, 0x9d, 0x00, 0x2f, 0x00, 0x35, 0x00, 0x0a };
	static const uint8_t ext[] = {
		0x00, 0x0a, 0x00, 0x08, 0x00, 0x06, 0x00, 0x17, 0x00, 0x18, 0x00, 0x1d,          /* supported_groups */
		0x00, 0x0b, 0x00, 0x02, 0x01, 0x00,                                              /* ec_point_formats */
		0x00, 0x0d, 0x00, 0x0e, 0x00, 0x0c, 0x04, 0x01, 0x05, 0x01, 0x06, 0x01, 0x04, 0x03, 0x05, 0x03, 0x08, 0x04,   /* signature_algorithms */
	};
	uint8_t hello[256];
	size_t k = 0;
	hello[k++] = 0x01;                  /* ClientHello */
	size_t lenpos = k; k += 3;
	hello[k++] = 3; hello[k++] = 3;     /* TLS 1.2 */
	for (int i = 0; i < 32; i++) hello[k++] = (uint8_t)(0x30 + i * 7);   /* 固定的「隨機數」：只是探測，不需要密碼學隨機 */
	hello[k++] = 0;                     /* session id */
	hello[k++] = 0; hello[k++] = sizeof suites;
	memcpy(hello + k, suites, sizeof suites); k += sizeof suites;
	hello[k++] = 1; hello[k++] = 0;     /* 壓縮 */
	hello[k++] = 0; hello[k++] = sizeof ext;
	memcpy(hello + k, ext, sizeof ext); k += sizeof ext;
	size_t hl = k - 4;
	hello[lenpos] = 0; hello[lenpos + 1] = (uint8_t)(hl >> 8); hello[lenpos + 2] = (uint8_t)hl;
	uint8_t rec[300];
	rec[0] = 0x16; rec[1] = 3; rec[2] = 1; rec[3] = (uint8_t)(k >> 8); rec[4] = (uint8_t)k;
	memcpy(rec + 5, hello, k);
	Conn c = { fd, NULL, NULL };
	if (conn_write(&c, rec, (int)(k + 5)) <= 0) { conn_close(&c); return -1; }
	uint8_t *buf = malloc(16384);
	size_t n = 0;
	int rc = -1;
	long end = ns_ms() + maxms + 1000;
	while (buf && n < 16000 && ns_ms() < end) {
		int r = conn_read(&c, buf + n, (int)(16384 - n), maxms);
		if (r <= 0) break;
		n += (size_t)r;
		/* 掃 records／handshake messages 找 Certificate(11) */
		size_t off = 0;
		while (off + 5 <= n) {
			int rt = buf[off];
			size_t rl = (size_t)(buf[off + 3] << 8 | buf[off + 4]);
			if (rt == 0x15) { goto done; }                 /* alert：對方不接受 TLS1.2 */
			if (off + 5 + rl > n) break;
			if (rt == 0x16) {
				size_t h = off + 5, he = off + 5 + rl;
				while (h + 4 <= he) {
					int ht = buf[h];
					size_t hlen = (size_t)(buf[h + 1] << 16 | buf[h + 2] << 8 | buf[h + 3]);
					if (ht == 11 && h + 4 + hlen <= he && hlen > 6) {
						size_t cl = (size_t)(buf[h + 4] << 16 | buf[h + 5] << 8 | buf[h + 6]);
						size_t c1 = (size_t)(buf[h + 7] << 16 | buf[h + 8] << 8 | buf[h + 9]);
						if (cl > 0 && c1 > 0 && h + 10 + c1 <= he) { rc = tls_parse_cert(buf + h + 10, c1, subj, sn, issuer, in, notafter, nn, extra, xn); goto done; }
					}
					if (h + 4 + hlen > he) break;
					h += 4 + hlen;
				}
			}
			off += 5 + rl;
		}
	}
done:
	free(buf);
	conn_close(&c);
	return rc;
}

/* ---------------------------------------------------------------- IPP */
static void ipp_attr(NsBuf *b, int tag, const char *name, const char *val)
{
	nb_byte(b, tag);
	size_t nl = strlen(name), vl = strlen(val);
	nb_byte(b, (int)(nl >> 8)); nb_byte(b, (int)(nl & 255)); nb_put(b, name, nl);
	nb_byte(b, (int)(vl >> 8)); nb_byte(b, (int)(vl & 255)); nb_put(b, val, vl);
}
int ipp_parse(const uint8_t *p, size_t n, NsDev *d)
{
	if (n < 8 || (p[0] != 2 && p[0] != 1)) return -1;
	int status = p[2] << 8 | p[3];
	size_t o = 8;
	char name[64] = "";
	int got = 0;
	while (o < n) {
		int tag = p[o++];
		if (tag == 3) break;
		if (tag <= 5) continue;                      /* 群組分隔 */
		if (o + 2 > n) break;
		size_t nl = (size_t)(p[o] << 8 | p[o + 1]); o += 2;
		if (o + nl + 2 > n) break;
		if (nl) { snprintf(name, sizeof name, "%.*s", (int)(nl < sizeof name - 1 ? nl : sizeof name - 1), (const char *)p + o); }
		o += nl;
		size_t vl = (size_t)(p[o] << 8 | p[o + 1]); o += 2;
		if (o + vl > n) break;
		char val[160];
		if (tag == 0x44 || tag == 0x45 || tag == 0x41 || tag == 0x42 || tag == 0x47 || tag == 0x35 || tag == 0x36 || tag == 0x49)
			snprintf(val, sizeof val, "%.*s", (int)(vl < sizeof val - 1 ? vl : sizeof val - 1), (const char *)p + o);
		else if (tag == 0x21 || tag == 0x23) snprintf(val, sizeof val, "%d", vl == 4 ? (p[o] << 24 | p[o + 1] << 16 | p[o + 2] << 8 | p[o + 3]) : 0);
		else val[0] = 0;
		if (val[0] && (tag == 0x41 || tag == 0x42 || tag == 0x44 || tag == 0x45 || tag == 0x47 || tag == 0x35 || tag == 0x36 || tag == 0x21 || tag == 0x23)) {
			static const char *const keep[] = { "printer-make-and-model", "printer-info", "printer-location", "printer-name", "printer-device-id",
				"printer-dns-sd-name", "printer-more-info", "printer-state", "printer-firmware-string-version", "printer-uri-supported" };
			for (size_t k = 0; k < LEN_(keep); k++)
				if (!strcmp(name, keep[k])) {
					const char *key = !strcmp(name, "printer-state") ? "state" : !strcmp(name, "printer-uri-supported") ? "uri" : !strcmp(name, "printer-make-and-model") ? "make-and-model" : name;
					if (strcmp(name, "printer-state")) nd_ev(d, "IPP", key, "%s", val);
					got++;
				}
		}
		o += vl;
	}
	if (status >= 0x0400 && !got) return -1;
	return got ? 0 : -1;
}
int ipp_query(NsDev *d, int port, int tls)
{
	static const char *const paths[] = { "/ipp/print", "/ipp", "/" };
	for (size_t pi = 0; pi < LEN_(paths); pi++) {
		NsBuf b;
		nb_init(&b);
		uint8_t hd[8] = { 2, 0, 0, 0x0b, 0, 0, 0, 1 };
		nb_put(&b, hd, 8);
		nb_byte(&b, 1);
		ipp_attr(&b, 0x47, "attributes-charset", "utf-8");
		ipp_attr(&b, 0x48, "attributes-natural-language", "en");
		char uri[120];
		snprintf(uri, sizeof uri, "ipp://%s:%d%s", d->ip, port, paths[pi]);
		ipp_attr(&b, 0x45, "printer-uri", uri);
		static const char *const want[] = { "printer-make-and-model", "printer-info", "printer-location", "printer-name", "printer-device-id", "printer-dns-sd-name", "printer-more-info", "printer-firmware-string-version" };
		for (size_t i = 0; i < LEN_(want); i++) ipp_attr(&b, 0x44, i ? "" : "requested-attributes", want[i]);
		nb_byte(&b, 3);
		Conn c;
		if (conn_open(&c, d->ip, port, tls, 1500)) { nb_free(&b); return -1; }
		char req[400];
		int hl = snprintf(req, sizeof req, "POST %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: application/ipp\r\nContent-Length: %zu\r\nUser-Agent: " NS_UA "\r\nConnection: close\r\n\r\n", paths[pi], d->ip, port, b.len);
		conn_write(&c, req, hl);
		conn_write(&c, b.p, (int)b.len);
		nb_free(&b);
		uint8_t *resp = malloc(16384);
		size_t n = 0;
		long end = ns_ms() + 3500;
		while (resp && n < 16000 && ns_ms() < end) { int r = conn_read(&c, resp + n, (int)(16384 - n), 1500); if (r <= 0) break; n += (size_t)r; }
		conn_close(&c);
		int rc = -1;
		if (resp && n > 12) {
			uint8_t *body = memmem(resp, n, "\r\n\r\n", 4);
			if (body && !strncmp((char *)resp, "HTTP/1.", 7) && atoi((char *)resp + 9) == 200) {
				body += 4;
				rc = ipp_parse(body, n - (size_t)(body - resp), d);
			}
		}
		free(resp);
		if (rc == 0) { nd_port(d, port, 0, "ipp", nd_ev_get(d, "IPP", "make-and-model")); return 0; }
	}
	return -1;
}

/* ---------------------------------------------------------------- RTSP、banner 類 */
static void probe_rtsp(NsDev *d, int port, int ms)
{
	char req[200], b[600];
	snprintf(req, sizeof req, "OPTIONS rtsp://%s:%d/ RTSP/1.0\r\nCSeq: 1\r\nUser-Agent: " NS_UA "\r\n\r\n", d->ip, port);
	rd_banner(d->ip, port, ms, b, sizeof b, req, 0);
	if (!strncmp(b, "RTSP/", 5)) {
		/* rd_banner 已經把換行壓成空白 */
		char *s = strcasestr(b, "Server:");
		if (s) { s += 7; while (*s == ' ') s++; char t[100]; ns_cpy(t, sizeof t, s); char *e = strcasestr(t, " Public:"); if (!e) e = strcasestr(t, " CSeq"); if (!e) e = strcasestr(t, " Date"); if (e) *e = 0; ns_trim(t); nd_ev(d, "RTSP", "server", "%s", t); }
		nd_ev(d, "RTSP", "status", "%.40s", b);
		nd_port(d, port, 0, "rtsp", s ? "RTSP" : "RTSP");
	}
}

void nbns_probe_one(NsDev *d)
{
	if (!ns_ip_allowed_str(d->ip) || strchr(d->ip, ':')) return;
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0) return;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(137) };
	inet_pton(AF_INET, d->ip, &a.sin_addr);
	uint8_t q[50] = { 0x42, 0x42, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0x20 };
	q[13] = 'C'; q[14] = 'K';
	for (int i = 0; i < 30; i++) q[15 + i] = 'A';
	q[45] = 0; q[46] = 0; q[47] = 0x21; q[48] = 0; q[49] = 1;
	sendto(s, q, sizeof q, 0, (struct sockaddr *)&a, sizeof a);
	struct pollfd pf = { s, POLLIN, 0 };
	uint8_t r[1024];
	if (poll(&pf, 1, 700) > 0) {
		ssize_t n = recv(s, r, sizeof r, 0);
		if (n > 57 + 18) {
			/* 12 標頭 + 34 名稱 + 10 type/class/ttl/rdlen → 57（含 num_names） */
			int nn = r[56];
			size_t o = 57;
			char wk[20] = "", grp[20] = "", srv[20] = "";
			for (int i = 0; i < nn && o + 18 <= (size_t)n; i++, o += 18) {
				char nm[16];
				memcpy(nm, r + o, 15); nm[15] = 0;
				for (int k = 14; k >= 0 && (nm[k] == ' ' || nm[k] == 0); k--) nm[k] = 0;
				int suf = r[o + 15], fl = r[o + 16] << 8 | r[o + 17], group = fl & 0x8000;
				if (suf == 0 && !group && !wk[0]) ns_cpy(wk, sizeof wk, nm);
				if (suf == 0 && group && !grp[0]) ns_cpy(grp, sizeof grp, nm);
				if (suf == 0x20 && !group && !srv[0]) ns_cpy(srv, sizeof srv, nm);
				if (suf == 0x1b) nd_ev(d, "NetBIOS", "role", "%s", _("網域主瀏覽器"));
				if (suf == 0x1c) nd_ev(d, "NetBIOS", "role", "%s", _("網域控制站"));
			}
			if (wk[0]) { nd_ev(d, "NetBIOS", "name", "%s", wk); if (!d->name[0]) ns_cpy(d->name, sizeof d->name, wk); }
			if (grp[0]) nd_ev(d, "NetBIOS", "workgroup", "%s", grp);
			if (srv[0]) nd_ev(d, "NetBIOS", "role", "%s", _("檔案伺服器"));
			if (o + 6 <= (size_t)n && (r[o] | r[o + 1] | r[o + 2] | r[o + 3] | r[o + 4] | r[o + 5])) {
				char m[18]; ns_mac_str(r + o, m);
				if (!d->mac[0]) ns_cpy(d->mac, sizeof d->mac, m);
				nd_ev(d, "NetBIOS", "mac", "%s", m);
			}
			if (wk[0] || grp[0]) { d->via |= NS_VIA_NBNS; nd_port(d, 137, 1, "netbios-ns", wk); }
		}
	}
	close(s);
}

/* ---------------------------------------------------------------- SMB2 協商＋ NTLMSSP 挑戰（匿名；只讀伺服器回報的版本與名稱） */
static int smb_xfer(int fd, const uint8_t *req, size_t rl, uint8_t *resp, size_t cap, int ms)
{
	uint8_t out[400];
	if (rl + 4 > sizeof out) return -1;
	out[0] = 0; out[1] = (uint8_t)(rl >> 16); out[2] = (uint8_t)(rl >> 8); out[3] = (uint8_t)rl;
	memcpy(out + 4, req, rl);
	if (send(fd, out, rl + 4, MSG_NOSIGNAL) != (ssize_t)(rl + 4)) return -1;       /* 一次送出，避免分兩個封包 */
	size_t n = 0, want = 4;
	long end = ns_ms() + ms;
	while (n < want && ns_ms() < end) {
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, 300) <= 0) continue;
		ssize_t r = recv(fd, resp + n, (want > cap ? cap : want) - n, 0);
		if (r <= 0) break;
		n += (size_t)r;
		if (n >= 4 && want == 4) want = 4 + (size_t)(resp[1] << 16 | resp[2] << 8 | resp[3]);
		if (want > cap) want = cap;
	}
	return n >= 4 + 64 ? (int)n : -1;
}
static void smb_hdr(uint8_t *h, int cmd, uint64_t mid, uint64_t sess)
{
	memset(h, 0, 64);
	h[0] = 0xfe; h[1] = 'S'; h[2] = 'M'; h[3] = 'B'; h[4] = 64; h[12] = (uint8_t)cmd; h[14] = 31;
	for (int i = 0; i < 8; i++) { h[24 + i] = (uint8_t)(mid >> (8 * i)); h[40 + i] = (uint8_t)(sess >> (8 * i)); }
}
static const char *win_name(int maj, int min, int build, char *o, size_t n)
{
	if (maj == 10 && min == 0) {
		if (build >= 26100) snprintf(o, n, "Windows 11 24H2／Server 2025（build %d）", build);
		else if (build >= 22000) snprintf(o, n, "Windows 11／Server 2022（build %d）", build);
		else if (build == 20348) snprintf(o, n, "Windows Server 2022（build %d）", build);
		else if (build == 17763) snprintf(o, n, "Windows 10 1809／Server 2019（build %d）", build);
		else if (build == 14393) snprintf(o, n, "Windows 10 1607／Server 2016（build %d）", build);
		else snprintf(o, n, "Windows 10（build %d）", build);
	} else if (maj == 6 && min == 3) snprintf(o, n, "Windows 8.1／Server 2012 R2（build %d）", build);
	else if (maj == 6 && min == 2) snprintf(o, n, "Windows 8／Server 2012（build %d）", build);
	else if (maj == 6 && min == 1) snprintf(o, n, "Windows 7／Server 2008 R2（build %d）", build);
	else snprintf(o, n, "Windows %d.%d（build %d）", maj, min, build);
	return o;
}
static void ntlm_parse(NsDev *d, const uint8_t *m, size_t n)
{
	if (n < 48 || memcmp(m, "NTLMSSP\0\2\0\0\0", 12)) return;
	uint32_t flags = (uint32_t)(m[20] | m[21] << 8 | m[22] << 16 | (uint32_t)m[23] << 24);
	size_t tl = (size_t)(m[40] | m[41] << 8), to = (size_t)(m[44] | m[45] << 8 | m[46] << 16);
	if ((flags & 0x02000000) && n >= 56) {
		char w[100];
		int build = m[50] | m[51] << 8;
		nd_ev(d, "SMB", "os", "%s", win_name(m[48], m[49], build, w, sizeof w));
	}
	if (to + tl <= n) {
		for (size_t o = to; o + 4 <= to + tl;) {
			int type = m[o] | m[o + 1] << 8, l = m[o + 2] | m[o + 3] << 8;
			if (type == 0 || o + 4 + (size_t)l > n) break;
			char u[100];
			size_t k = 0;
			for (int i = 0; i + 1 < l && k + 1 < sizeof u; i += 2) u[k++] = m[o + 4 + i + 1] ? '?' : (char)m[o + 4 + i];
			u[k] = 0;
			if (type == 1) { nd_ev(d, "SMB", "name", "%s", u); if (!d->name[0]) ns_cpy(d->name, sizeof d->name, u); }
			else if (type == 2) nd_ev(d, "SMB", "domain", "%s", u);
			else if (type == 3) nd_ev(d, "SMB", "dns-name", "%s", u);
			o += 4 + (size_t)l;
		}
	}
}
int smb_probe(NsDev *d)
{
	int fd = tcp_open(d->ip, 445, 1500);
	if (fd < 0) return -1;
	uint8_t req[300], resp[2048];
	smb_hdr(req, 0, 0, 0);
	uint8_t *b = req + 64;
	memset(b, 0, 36 + 8);
	b[0] = 36; b[2] = 4; b[4] = 1;
	for (int i = 0; i < 16; i++) b[12 + i] = (uint8_t)(i * 17 + 3);
	static const uint8_t dia[8] = { 0x02, 0x02, 0x10, 0x02, 0x00, 0x03, 0x02, 0x03 };
	memcpy(b + 36, dia, 8);
	int n = smb_xfer(fd, req, 64 + 36 + 8, resp, sizeof resp, 2000);
	if (n < 4 + 64 + 64 || memcmp(resp + 4, "\xfeSMB", 4)) { close(fd); return -1; }
	int dialect = resp[4 + 64 + 4] | resp[4 + 64 + 5] << 8;
	nd_ev(d, "SMB", "dialect", "%d.%d.%d", dialect >> 8, (dialect >> 4) & 15, dialect & 15);
	nd_port(d, 445, 0, "smb", NULL);
	/* 開機時間（ServerStartTime；0 代表不提供） */
	/* 匿名 NTLMSSP NEGOTIATE：只為了讀伺服器挑戰訊息裡的版本與名稱，不帶任何帳密 */
	smb_hdr(req, 1, 1, 0);
	b = req + 64;
	uint8_t ntlm[40] = { 'N', 'T', 'L', 'M', 'S', 'S', 'P', 0, 1, 0, 0, 0, 0x07, 0x82, 0x08, 0xe2 };   /* flags 含 NEGOTIATE_VERSION、TARGET_INFO */
	memset(b, 0, 24);
	b[0] = 25; b[3] = 1; b[12] = 88; b[14] = sizeof ntlm;
	memcpy(b + 24, ntlm, sizeof ntlm);
	n = smb_xfer(fd, req, 64 + 24 + sizeof ntlm, resp, sizeof resp, 2000);
	if (getenv("NS_DEBUG")) fprintf(stderr, "smb session-setup reply n=%d\n", n);
	close(fd);
	if (n > 4 + 64 + 8) {
		if (getenv("NS_DEBUG")) fprintf(stderr, "hdr status %02x%02x%02x%02x\n", resp[4 + 11], resp[4 + 10], resp[4 + 9], resp[4 + 8]);
		uint8_t *m = memmem(resp + 4 + 64, (size_t)n - 4 - 64, "NTLMSSP\0\2\0\0\0", 12);
		if (m) ntlm_parse(d, m, (size_t)(resp + n - m));
	}
	return 0;
}

/* ---------------------------------------------------------------- 服務辨識總流程 */
static int is_httpish(int p)
{
	static const int hp[] = { 80, 81, 8000, 8008, 8080, 8081, 8083, 8088, 8090, 8888, 9000, 9090, 5000, 3000, 8010, 8123, 5601, 8006, 10000, 32400, 49152, 8200, 631, 7547, 8086, 9200, 8291 };
	for (size_t i = 0; i < LEN_(hp); i++) if (hp[i] == p) return 1;
	return 0;
}
static int is_httpsish(int p)
{
	static const int hp[] = { 443, 8443, 4443, 9443, 5001, 8006, 6443, 8883 };
	for (size_t i = 0; i < LEN_(hp); i++) if (hp[i] == p && p != 8883) return 1;
	return 0;
}
void probe_services(NsDev *d, const NsSpeed *sp, NsLimiter *lim, volatile int *stop)
{
	if (!ns_ip_allowed_str(d->ip)) return;
	int ms = sp->connect_ms + 1000;
	int nhttp = 0;
	char b[200];
	int n0 = d->nport;
	for (int i = 0; i < n0 && !(stop && *stop); i++) {
		NsPort *p = &d->ports[i];
		if (p->udp) continue;
		int port = p->port;
		if (port == 9100 || port == 515) { ns_cpy(p->svc, sizeof p->svc, port == 9100 ? "jetdirect" : "lpd"); continue; }   /* 只判斷開放：不連、不送 */
		if (d->flags & NS_F_FRAGILE) usleep(80000);
		nl_take(lim, 0);
		switch (port) {
		case 22: rd_banner(d->ip, 22, ms, b, sizeof b, NULL, 0); if (!strncmp(b, "SSH-", 4)) { nd_ev(d, "SSH", "banner", "%s", b); nd_port(d, 22, 0, "ssh", b); } break;
		case 21: rd_banner(d->ip, 21, ms, b, sizeof b, NULL, 0); if (b[0]) { nd_ev(d, "FTP", "banner", "%s", b); nd_port(d, 21, 0, "ftp", b); } break;
		case 25: case 587: rd_banner(d->ip, port, ms, b, sizeof b, NULL, 0); if (b[0]) { nd_ev(d, "SMTP", "banner", "%s", b); nd_port(d, port, 0, "smtp", b); } break;
		case 23: rd_banner(d->ip, 23, ms, b, sizeof b, NULL, 1); nd_ev(d, "Telnet", "banner", "%s", b[0] ? b : "(open)"); nd_port(d, 23, 0, "telnet", b); break;
		case 554: case 8554: probe_rtsp(d, port, ms); break;
		case 445: smb_probe(d); break;
		case 1883: nd_port(d, 1883, 0, "mqtt", "MQTT"); break;
		case 3389: nd_port(d, 3389, 0, "rdp", "RDP"); break;
		default: break;
		}
		if (is_httpsish(port)) {
			if (nhttp < 4) { nhttp++; char s[160], is[160], na[24], ex[60]; if (tls_peek_cert(d->ip, port, s, sizeof s, is, sizeof is, na, sizeof na, ex, sizeof ex, ms) == 0) { nd_ev(d, "TLS", "subject", "%s", s); nd_ev(d, "TLS", "issuer", "%s", is); nd_ev(d, "TLS", "notAfter", "%s", na); if (ex[0]) nd_ev(d, "TLS", "key", "%s", ex); } probe_http(d, port, 1, ms, nhttp == 1); }
		} else if (is_httpish(port) && port != 631) {
			if (nhttp < 4) { nhttp++; probe_http(d, port, 0, ms, nhttp == 1); }
		}
		if (port == 631 && !(stop && *stop)) { ipp_query(d, 631, 0); if (nhttp < 4) { nhttp++; probe_http(d, 631, 0, ms, 0); } }
	}
	/* 443 沒掃到但 80 有：不再補探 */
	if (!(stop && *stop) && (nd_find_port(d, 445, 0) || nd_find_port(d, 139, 0))) {}
	/* 非 TCP：NetBIOS（UDP 137，一個封包） */
	if (sp->udp_ok && !(stop && *stop) && !strchr(d->ip, ':')) { nl_take(lim, 0); nbns_probe_one(d); }
}

/* 進階探測（需使用者確認）：只送一個 ClientHello 看伺服器是否接受 TLS 1.0／1.1；不完成握手 */
int tls_try_version(const char *ip, int port, int ver)
{
	int fd = tcp_open(ip, port, 1500);
	if (fd < 0) return 0;
	static const uint8_t suites[] = { 0xc0, 0x13, 0xc0, 0x14, 0x00, 0x2f, 0x00, 0x35, 0x00, 0x0a };
	uint8_t h[128];
	size_t k = 0;
	h[k++] = 1; size_t lp = k; k += 3;
	h[k++] = (uint8_t)(ver >> 8); h[k++] = (uint8_t)ver;
	for (int i = 0; i < 32; i++) h[k++] = (uint8_t)(0x41 + i * 5);
	h[k++] = 0; h[k++] = 0; h[k++] = sizeof suites; memcpy(h + k, suites, sizeof suites); k += sizeof suites;
	h[k++] = 1; h[k++] = 0;
	size_t hl = k - 4;
	h[lp] = 0; h[lp + 1] = (uint8_t)(hl >> 8); h[lp + 2] = (uint8_t)hl;
	uint8_t rec[160];
	rec[0] = 0x16; rec[1] = 3; rec[2] = 1; rec[3] = (uint8_t)(k >> 8); rec[4] = (uint8_t)k;
	memcpy(rec + 5, h, k);
	Conn c = { fd, NULL, NULL };
	conn_write(&c, rec, (int)(k + 5));
	uint8_t r[64];
	int n = conn_read(&c, r, sizeof r, 2000), ok = 0;
	if (n >= 11 && r[0] == 0x16 && r[5] == 2 && ((r[9] << 8) | r[10]) == ver) ok = 1;
	conn_close(&c);
	return ok;
}
