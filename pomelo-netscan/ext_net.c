/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ext_net.c — 外部檢測的網路層：真實的 resolve／connect／DNS，加上 TLS（執行時才載入 libssl／libcrypto）與極小的 HTTP 用戶端
 *
 * 每個連線都從 ext_connect() 來（閘門、速率、停止都在那裡）。這裡不做任何閘門判斷以外的「聰明事」：
 * 只送合法的 TCP 連線、TLS ClientHello、HTTP GET、DNS 查詢，讀取量有硬上限，不存內容。 */
#include "ext.h"
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/tcp.h>

/* ---------------------------------------------------------------- 真實的操作 */
static int real_resolve(const char *name, char ips[][46], int max, void *u)
{
	(void)u;
	struct addrinfo hints, *res = NULL;
	memset(&hints, 0, sizeof hints);
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(name, NULL, &hints, &res)) return 0;
	int n = 0;
	for (struct addrinfo *a = res; a && n < max; a = a->ai_next) {
		char b[46];
		if (!inet_ntop(AF_INET, &((struct sockaddr_in *)a->ai_addr)->sin_addr, b, sizeof b)) continue;
		int dup = 0;
		for (int i = 0; i < n; i++) if (!strcmp(ips[i], b)) dup = 1;
		if (!dup) ns_cpy(ips[n++], 46, b);
	}
	freeaddrinfo(res);
	return n;
}
static int real_connect(const char *ip, int port, int ms, void *u)
{
	(void)u;
	struct sockaddr_in a;
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) return -1;
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) return -1;
	if (connect(fd, (struct sockaddr *)&a, sizeof a) && errno != EINPROGRESS) { close(fd); return -1; }
	struct pollfd pf = { fd, POLLOUT, 0 };
	if (poll(&pf, 1, ms) <= 0) { close(fd); return -1; }
	int e = 0;
	socklen_t el = sizeof e;
	getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el);
	if (e) { close(fd); return -1; }
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
	struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	return fd;
}

/* ---- DNS 線路格式 */
static int dn_put(uint8_t *b, int o, const char *name)
{
	const char *p = name;
	while (*p) {
		const char *dot = strchr(p, '.');
		size_t l = dot ? (size_t)(dot - p) : strlen(p);
		if (l == 0 || l > 63) return -1;
		b[o++] = (uint8_t)l;
		memcpy(b + o, p, l); o += (int)l;
		p += l;
		if (*p == '.') p++;
	}
	b[o++] = 0;
	return o;
}
static int dn_get(const uint8_t *m, int len, int o, char *out, size_t on, int *next)
{
	size_t k = 0;
	int jumped = 0, guard = 0;
	*next = -1;
	while (o < len && guard++ < 100) {
		int l = m[o];
		if (l == 0) { if (!jumped) *next = o + 1; if (k == 0 && on > 1) out[k++] = '.'; out[k] = 0; return 0; }
		if ((l & 0xc0) == 0xc0) { if (o + 1 >= len) return -1; if (!jumped) *next = o + 2; o = ((l & 0x3f) << 8) | m[o + 1]; jumped = 1; continue; }
		if (o + 1 + l > len) return -1;
		if (k && k + 1 < on) out[k++] = '.';
		for (int i = 0; i < l && k + 1 < on; i++) out[k++] = (char)m[o + 1 + i];
		o += 1 + l;
	}
	return -1;
}
static int dns_parse(const uint8_t *m, int len, int qtype, ExtRR *out, int max, int *rcode, int *ad, int *tc)
{
	if (len < 12) return -1;
	int fl = m[2] << 8 | m[3];
	if (rcode) *rcode = fl & 15;
	if (ad) *ad = (fl >> 5) & 1;
	if (tc) *tc = (fl >> 9) & 1;
	int qd = m[4] << 8 | m[5], an = m[6] << 8 | m[7], o = 12, n = 0;
	char nm[300];
	for (int i = 0; i < qd; i++) { int nx; if (dn_get(m, len, o, nm, sizeof nm, &nx) || nx < 0) return -1; o = nx + 4; }
	for (int i = 0; i < an && o < len; i++) {
		int nx;
		if (dn_get(m, len, o, nm, sizeof nm, &nx) || nx < 0 || nx + 10 > len) return -1;
		int t = m[nx] << 8 | m[nx + 1], rl = m[nx + 8] << 8 | m[nx + 9], d = nx + 10;
		if (d + rl > len) return -1;
		if ((t == qtype || t == 5 || t == 46) && n < max) {
			ExtRR *r = &out[n];
			r->type = t; r->data[0] = 0;
			int nn;
			if (t == 1 && rl == 4) snprintf(r->data, sizeof r->data, "%d.%d.%d.%d", m[d], m[d + 1], m[d + 2], m[d + 3]);
			else if (t == 2 || t == 5) dn_get(m, len, d, r->data, sizeof r->data, &nn);
			else if (t == 15 && rl > 2) { char h[260]; dn_get(m, len, d + 2, h, sizeof h, &nn); snprintf(r->data, sizeof r->data, "%d %s", m[d] << 8 | m[d + 1], h); }
			else if (t == 16) { size_t k = 0; for (int p = d; p < d + rl;) { int l = m[p++]; for (int q = 0; q < l && p < d + rl && k + 1 < sizeof r->data; q++) r->data[k++] = (char)m[p++]; if (p > d + rl) break; } r->data[k] = 0; }
			else if (t == 257 && rl > 2) { int tl = m[d + 1]; if (2 + tl <= rl) snprintf(r->data, sizeof r->data, "%d %.*s %.*s", m[d], tl, (const char *)m + d + 2, rl - 2 - tl, (const char *)m + d + 2 + tl); }
			else if (t == 48 && rl >= 4) snprintf(r->data, sizeof r->data, "%d %d %d", m[d] << 8 | m[d + 1], m[d + 2], m[d + 3]);
			else if (t == 43 && rl >= 4) snprintf(r->data, sizeof r->data, "%d %d %d", m[d] << 8 | m[d + 1], m[d + 2], m[d + 3]);
			n++;
		}
		o = d + rl;
	}
	return n;
}
static int dns_server_addr(const char *server, struct sockaddr_in *sa)
{
	char ip[64] = "";
	int port = 53;
	if (server && *server) { ns_cpy(ip, sizeof ip, server); char *c = strchr(ip, ':'); if (c) { *c = 0; port = atoi(c + 1); } }
	else {
		char *t = ns_read_file("/etc/resolv.conf", NULL);
		if (t) {
			for (char *ln = strtok(t, "\n"); ln; ln = strtok(NULL, "\n")) if (!strncmp(ln, "nameserver", 10)) { char b[64]; if (sscanf(ln + 10, "%63s", b) == 1 && strchr(b, '.')) { ns_cpy(ip, sizeof ip, b); break; } }
			free(t);
		}
	}
	memset(sa, 0, sizeof *sa);
	sa->sin_family = AF_INET;
	sa->sin_port = htons((uint16_t)port);
	return inet_pton(AF_INET, ip, &sa->sin_addr) == 1 ? 0 : -1;
}
static int real_dns(const char *name, int qtype, ExtRR *out, int max, int *rcode, int *ad, const char *server, void *u)
{
	(void)u;
	struct sockaddr_in sa;
	if (dns_server_addr(server, &sa)) return -1;
	uint8_t q[600];
	uint16_t id = (uint16_t)(ns_ms() * 31 + qtype);
	q[0] = (uint8_t)(id >> 8); q[1] = (uint8_t)id; q[2] = 0x01; q[3] = 0x20;    /* RD、AD */
	q[4] = 0; q[5] = 1; q[6] = q[7] = q[8] = q[9] = 0; q[10] = 0; q[11] = 1;
	int o = dn_put(q, 12, name);
	if (o < 0) return -1;
	q[o++] = (uint8_t)(qtype >> 8); q[o++] = (uint8_t)qtype; q[o++] = 0; q[o++] = 1;
	q[o++] = 0; q[o++] = 0; q[o++] = 41; q[o++] = 0x10; q[o++] = 0; q[o++] = 0; q[o++] = 0; q[o++] = 0x80; q[o++] = 0; q[o++] = 0; q[o++] = 0;   /* EDNS0，DO */
	uint8_t r[4096];
	int rl = -1, tc = 0;
	for (int pass = 0; pass < 2 && rl < 0; pass++) {
		int tcp = pass == 1;
		if (pass == 1 && !tc) break;
		int fd = socket(AF_INET, (tcp ? SOCK_STREAM : SOCK_DGRAM) | SOCK_CLOEXEC, 0);
		if (fd < 0) return -1;
		struct timeval tv = { 3, 0 };
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
		if (connect(fd, (struct sockaddr *)&sa, sizeof sa)) { close(fd); return -1; }
		if (tcp) { uint8_t lp[2] = { (uint8_t)(o >> 8), (uint8_t)o }; if (send(fd, lp, 2, 0) != 2) { close(fd); return -1; } }
		if (send(fd, q, (size_t)o, 0) != o) { close(fd); return -1; }
		int got;
		if (tcp) { uint8_t lp[2]; if (recv(fd, lp, 2, MSG_WAITALL) != 2) { close(fd); return -1; } int want = lp[0] << 8 | lp[1]; if (want > (int)sizeof r) want = sizeof r; got = (int)recv(fd, r, (size_t)want, MSG_WAITALL); }
		else got = (int)recv(fd, r, sizeof r, 0);
		close(fd);
		if (got < 12 || r[0] != (id >> 8) || r[1] != (id & 255)) return -1;
		int n = dns_parse(r, got, qtype, out, max, rcode, ad, &tc);
		if (!tc || tcp) return n;
		rl = -1;
	}
	return -1;
}
const ExtOps ext_real_ops = { real_resolve, real_connect, real_dns, NULL };

/* ---- AXFR（TCP；只讀第一個回應訊息，只算筆數，不存內容） */
int ext_dns_axfr(ExtCtx *c, const char *zone, const char *ns_ip, char *out, size_t on, int *nrec)
{
	char why[200];
	if (out && on) out[0] = 0;
	if (nrec) *nrec = 0;
	if (!c->allow_axfr_ns) return -1;
	int ok = 0;
	for (int i = 0; i < c->nns_ok; i++) if (!strcmp(c->ns_ok[i], ns_ip)) ok = 1;
	if (!ok) return -1;
	/* 閘門：區域名稱必須在範圍內且已通過驗證（或本機免驗證）；名稱伺服器位址只能是這個區域自己的 NS */
	ExtTarget t;
	memset(&t, 0, sizeof t);
	ns_cpy(t.host, sizeof t.host, zone);
	if (!ext_target_ok(c, &t, why, sizeof why)) return -1;
	while (!nl_try(&c->lim)) { if (ext_stopped(c)) return -1; usleep(5000); }
	if (ext_stopped(c)) return -1;
	pthread_mutex_lock(&c->mu); c->n_conn++; pthread_mutex_unlock(&c->mu);
	int fd = c->ops.connect ? c->ops.connect(ns_ip, 53, 3000, c->ops.u) : -1;
	if (fd < 0) return -1;
	uint8_t q[300];
	q[0] = 0x50; q[1] = 0x4e; q[2] = 0; q[3] = 0; q[4] = 0; q[5] = 1; memset(q + 6, 0, 6);
	int o = dn_put(q, 12, zone);
	if (o < 0) { close(fd); return -1; }
	q[o++] = 0; q[o++] = 252; q[o++] = 0; q[o++] = 1;
	uint8_t lp[2] = { (uint8_t)(o >> 8), (uint8_t)o };
	if (send(fd, lp, 2, 0) != 2 || send(fd, q, (size_t)o, 0) != o) { close(fd); return -1; }
	uint8_t l2[2];
	int rc = -1;
	if (recv(fd, l2, 2, MSG_WAITALL) == 2) {
		int want = l2[0] << 8 | l2[1];
		static uint8_t r[16384];
		if (want > (int)sizeof r) want = sizeof r;
		int got = (int)recv(fd, r, (size_t)want, MSG_WAITALL);
		if (got >= 12) {
			int rcode = r[3] & 15, an = r[6] << 8 | r[7];
			if (rcode == 0 && an >= 2) { rc = 0; if (nrec) *nrec = an; if (out) snprintf(out, on, "AXFR rcode=0 answers=%d", an); }
			else if (out) snprintf(out, on, "rcode=%d", rcode);
		}
	}
	close(fd);
	return rc;
}

/* ---------------------------------------------------------------- TLS（執行時載入） */
typedef struct {
	void *hs, *hc; int ok;
	const void *(*method)(void); void *(*ctx_new)(const void *); void (*ctx_free)(void *); long (*ctx_ctrl)(void *, int, long, void *);
	int (*set_ciphers)(void *, const char *); void *(*ssl_new)(void *); int (*set_fd)(void *, int); int (*connect)(void *);
	int (*read)(void *, void *, int); int (*write)(void *, const void *, int); void (*ssl_free)(void *); long (*ssl_ctrl)(void *, int, long, void *);
	void *(*peer)(void *); long (*vres)(const void *); const char *(*sver)(const void *); const void *(*cur_cipher)(const void *); const char *(*cname)(const void *); int (*cbits)(const void *, int *);
	int (*defpaths)(void *); void (*setverify)(void *, int, void *);
	const void *(*notafter)(const void *); const void *(*notbefore)(const void *); int (*tdiff)(int *, int *, const void *, const void *);
	void *(*subj)(const void *); void *(*iss)(const void *); char *(*oneline)(const void *, char *, int); int (*chk_host)(void *, const char *, size_t, unsigned, char **); int (*chk_ip)(void *, const char *, unsigned);
	void (*x509_free)(void *); const char *(*verr)(long); int (*signid)(const void *); const char *(*nid_ln)(int); void *(*pubkey)(void *); int (*pkbits)(const void *); void (*pkfree)(void *); int (*namecmp)(const void *, const void *);
	int (*asn1_to_tm)(const void *);
} Tls;
static Tls XT;
static pthread_once_t tls_once = PTHREAD_ONCE_INIT;
static void tls_load(void)
{
	static const char *const sn[] = { "libssl.so.3", "libssl.so.1.1", "libssl.so", NULL };
	static const char *const cn[] = { "libcrypto.so.3", "libcrypto.so.1.1", "libcrypto.so", NULL };
	for (int i = 0; sn[i] && !XT.hs; i++) XT.hs = dlopen(sn[i], RTLD_NOW | RTLD_LOCAL);
	for (int i = 0; cn[i] && !XT.hc; i++) XT.hc = dlopen(cn[i], RTLD_NOW | RTLD_LOCAL);
	if (!XT.hs || !XT.hc) return;
#define S(f, n) *(void **)&XT.f = dlsym(XT.hs, n)
#define C(f, n) *(void **)&XT.f = dlsym(XT.hc, n)
	S(method, "TLS_client_method"); S(ctx_new, "SSL_CTX_new"); S(ctx_free, "SSL_CTX_free"); S(ctx_ctrl, "SSL_CTX_ctrl"); S(set_ciphers, "SSL_CTX_set_cipher_list");
	S(ssl_new, "SSL_new"); S(set_fd, "SSL_set_fd"); S(connect, "SSL_connect"); S(read, "SSL_read"); S(write, "SSL_write"); S(ssl_free, "SSL_free"); S(ssl_ctrl, "SSL_ctrl");
	S(peer, "SSL_get1_peer_certificate"); if (!XT.peer) S(peer, "SSL_get_peer_certificate");
	S(vres, "SSL_get_verify_result"); S(sver, "SSL_get_version"); S(cur_cipher, "SSL_get_current_cipher"); S(cname, "SSL_CIPHER_get_name"); S(cbits, "SSL_CIPHER_get_bits");
	S(defpaths, "SSL_CTX_set_default_verify_paths"); S(setverify, "SSL_CTX_set_verify");
	C(notafter, "X509_get0_notAfter"); C(notbefore, "X509_get0_notBefore"); C(tdiff, "ASN1_TIME_diff"); C(subj, "X509_get_subject_name"); C(iss, "X509_get_issuer_name");
	C(oneline, "X509_NAME_oneline"); C(chk_host, "X509_check_host"); C(chk_ip, "X509_check_ip_asc"); C(x509_free, "X509_free"); C(verr, "X509_verify_cert_error_string");
	C(signid, "X509_get_signature_nid"); C(nid_ln, "OBJ_nid2ln"); C(pubkey, "X509_get_pubkey"); C(pkbits, "EVP_PKEY_bits"); C(pkfree, "EVP_PKEY_free"); C(namecmp, "X509_NAME_cmp");
#undef S
#undef C
	XT.ok = XT.method && XT.ctx_new && XT.ctx_free && XT.ctx_ctrl && XT.ssl_new && XT.set_fd && XT.connect && XT.read && XT.write && XT.ssl_free && XT.ssl_ctrl && XT.peer && XT.vres && XT.notafter && XT.tdiff && XT.subj && XT.oneline && XT.x509_free;
}
int ext_tls_available(void) { pthread_once(&tls_once, tls_load); return XT.ok; }

int ext_conn_open(ExtCtx *c, ExtConn *k, const char *name, const char *ip, int port, int tls, int ms, const char *sni)
{
	memset(k, 0, sizeof *k);
	k->fd = ext_connect(c, name, ip, port, ms);
	if (k->fd < 0) return -1;
	if (tls) {
		if (!ext_tls_available()) { close(k->fd); k->fd = -1; return -1; }
		k->ctx = XT.ctx_new(XT.method());
		if (!k->ctx) { close(k->fd); k->fd = -1; return -1; }
		if (XT.set_ciphers) XT.set_ciphers(k->ctx, "DEFAULT:@SECLEVEL=0");
		XT.ctx_ctrl(k->ctx, 123, 0x0301, NULL);
		k->ssl = XT.ssl_new(k->ctx);
		uint32_t x;
		if (sni && *sni && ns_ip_parse(sni, &x)) XT.ssl_ctrl(k->ssl, 55, 0, (void *)sni);
		XT.set_fd(k->ssl, k->fd);
		if (XT.connect(k->ssl) != 1) { XT.ssl_free(k->ssl); XT.ctx_free(k->ctx); close(k->fd); k->fd = -1; k->ssl = k->ctx = NULL; return -1; }
	}
	return 0;
}
void ext_conn_close(ExtConn *k)
{
	if (k->ssl) { XT.ssl_free(k->ssl); k->ssl = NULL; }
	if (k->ctx) { XT.ctx_free(k->ctx); k->ctx = NULL; }
	if (k->fd >= 0) { close(k->fd); k->fd = -1; }
}
int ext_conn_read(ExtConn *k, void *b, int n, int ms)
{
	if (k->ssl) return XT.read(k->ssl, b, n);
	struct pollfd pf = { k->fd, POLLIN, 0 };
	if (poll(&pf, 1, ms) <= 0) return 0;
	return (int)recv(k->fd, b, (size_t)n, 0);
}
int ext_conn_write(ExtConn *k, const void *b, int n)
{
	if (k->ssl) return XT.write(k->ssl, b, n);
	return (int)send(k->fd, b, (size_t)n, MSG_NOSIGNAL);
}

/* ---- TLS 詳細資訊（完整握手；只讀憑證與協商結果，不送應用資料） */
int ext_tls_handshake(ExtCtx *c, const char *name, const char *ip, int port, int minv, int maxv, const char *ciphers, const char *sni, ExtTlsInfo *o)
{
	memset(o, 0, sizeof *o);
	if (!ext_tls_available()) return -2;
	int fd = ext_connect(c, name, ip, port, 4000);
	if (fd < 0) return -1;
	void *ctx = XT.ctx_new(XT.method());
	if (!ctx) { close(fd); return -1; }
	if (ciphers && *ciphers) { if (!XT.set_ciphers || !XT.set_ciphers(ctx, ciphers)) { XT.ctx_free(ctx); close(fd); return -3; } }
	else if (XT.set_ciphers) XT.set_ciphers(ctx, "DEFAULT:@SECLEVEL=0");
	XT.ctx_ctrl(ctx, 123, minv, NULL);
	XT.ctx_ctrl(ctx, 124, maxv, NULL);
	if (XT.defpaths) XT.defpaths(ctx);
	if (XT.setverify) XT.setverify(ctx, 0, NULL);
	void *ssl = XT.ssl_new(ctx);
	uint32_t x;
	if (sni && *sni && ns_ip_parse(sni, &x)) XT.ssl_ctrl(ssl, 55, 0, (void *)sni);
	XT.set_fd(ssl, fd);
	int rc = XT.connect(ssl) == 1 ? 0 : -1;
	if (rc == 0) {
		o->ok = 1;
		if (XT.sver) ns_cpy(o->version, sizeof o->version, XT.sver(ssl));
		const void *ci = XT.cur_cipher ? XT.cur_cipher(ssl) : NULL;
		if (ci) { if (XT.cname) ns_cpy(o->cipher, sizeof o->cipher, XT.cname(ci)); int ab = 0; if (XT.cbits) o->bits = XT.cbits(ci, &ab); }
		long vr = XT.vres ? XT.vres(ssl) : 0;
		o->verify_err = (int)vr;
		if (vr && XT.verr) ns_cpy(o->verify_msg, sizeof o->verify_msg, XT.verr(vr));
		void *cert = XT.peer(ssl);
		if (cert) {
			o->has_cert = 1;
			char b[300];
			if (XT.subj && XT.oneline) { XT.oneline(XT.subj(cert), b, sizeof b); ns_cpy(o->subj, sizeof o->subj, b); }
			if (XT.iss && XT.oneline) { XT.oneline(XT.iss(cert), b, sizeof b); ns_cpy(o->issuer, sizeof o->issuer, b); }
			if (XT.namecmp && XT.subj && XT.iss) o->self_signed = XT.namecmp(XT.subj(cert), XT.iss(cert)) == 0;
			int d = 0, s = 0;
			if (XT.notafter && XT.tdiff) {
				/* 與現在的差：ASN1_TIME_diff(&d,&s,NULL,t) 的 NULL 代表現在 */
				if (XT.tdiff(&d, &s, NULL, XT.notafter(cert))) { o->days_left = d; if (d < 0 || (d == 0 && s < 0)) o->days_left = d; }
				o->expired = (d < 0 || s < 0) ? 1 : 0;
			}
			if (XT.notbefore && XT.tdiff) { int d2 = 0, s2 = 0; if (XT.tdiff(&d2, &s2, NULL, XT.notbefore(cert))) o->not_yet = (d2 > 0 || s2 > 0) ? 1 : 0; }
			if (sni && *sni) {
				uint32_t xx;
				if (ns_ip_parse(sni, &xx)) o->host_match = XT.chk_host ? XT.chk_host(cert, sni, 0, 0, NULL) == 1 : -1;
				else o->host_match = XT.chk_ip ? XT.chk_ip(cert, sni, 0) == 1 : -1;
			} else o->host_match = -1;
			if (XT.signid && XT.nid_ln) ns_cpy(o->sig, sizeof o->sig, XT.nid_ln(XT.signid(cert)));
			if (XT.pubkey && XT.pkbits) { void *pk = XT.pubkey(cert); if (pk) { o->keybits = XT.pkbits(pk); if (XT.pkfree) XT.pkfree(pk); } }
			XT.x509_free(cert);
		}
	}
	XT.ssl_free(ssl);
	XT.ctx_free(ctx);
	close(fd);
	return rc;
}

/* 原始 ClientHello：伺服器是否接受 SSLv3／TLS1.0／TLS1.1（不依賴本機 OpenSSL 是否還允許這些版本；不完成握手） */
int ext_tls_raw_version(ExtCtx *c, const char *name, const char *ip, int port, int ver)
{
	ExtConn k;
	k.fd = ext_connect(c, name, ip, port, 3000);
	k.ssl = k.ctx = NULL;
	if (k.fd < 0) return -1;
	static const uint8_t suites[] = { 0xc0, 0x13, 0xc0, 0x14, 0x00, 0x2f, 0x00, 0x35, 0x00, 0x0a, 0x00, 0x05, 0x00, 0x04 };
	uint8_t h[128];
	size_t n = 0;
	h[n++] = 1; size_t lp = n; n += 3;
	h[n++] = (uint8_t)(ver >> 8); h[n++] = (uint8_t)ver;
	for (int i = 0; i < 32; i++) h[n++] = (uint8_t)(0x41 + i * 5);
	h[n++] = 0; h[n++] = 0; h[n++] = sizeof suites; memcpy(h + n, suites, sizeof suites); n += sizeof suites;
	h[n++] = 1; h[n++] = 0;
	size_t hl = n - 4;
	h[lp] = 0; h[lp + 1] = (uint8_t)(hl >> 8); h[lp + 2] = (uint8_t)hl;
	uint8_t rec[160];
	rec[0] = 0x16; rec[1] = 3; rec[2] = ver == 0x0300 ? 0 : 1; rec[3] = (uint8_t)(n >> 8); rec[4] = (uint8_t)n;
	memcpy(rec + 5, h, n);
	ext_conn_write(&k, rec, (int)(n + 5));
	uint8_t r[64];
	int got = ext_conn_read(&k, r, sizeof r, 3000), ok = 0;
	if (got >= 11 && r[0] == 0x16 && r[5] == 2 && ((r[9] << 8) | r[10]) == ver) ok = 1;
	close(k.fd);
	return ok;
}

/* 原始 ClientHello 只提供指定的套件（TLS 1.2 版本欄位、沒有擴充）：伺服器若回 ServerHello 且選的套件在清單內，就是接受。
 * 不依賴本機 OpenSSL 是否還保留這些弱套件（Ubuntu 的 OpenSSL 已移除 RC4／3DES／EXPORT，無法用它測）。不完成握手。 */
int ext_tls_raw_suites(ExtCtx *c, const char *name, const char *ip, int port, const uint16_t *suites, int ns)
{
	ExtConn k;
	k.fd = ext_connect(c, name, ip, port, 3000);
	k.ssl = k.ctx = NULL;
	if (k.fd < 0) return -1;
	uint8_t h[240];
	size_t n = 0;
	h[n++] = 1; size_t lp = n; n += 3;
	h[n++] = 3; h[n++] = 3;
	for (int i = 0; i < 32; i++) h[n++] = (uint8_t)(0x51 + i * 3);
	h[n++] = 0;
	h[n++] = (uint8_t)((ns * 2) >> 8); h[n++] = (uint8_t)(ns * 2);
	for (int i = 0; i < ns; i++) { h[n++] = (uint8_t)(suites[i] >> 8); h[n++] = (uint8_t)suites[i]; }
	h[n++] = 1; h[n++] = 0;
	/* 擴充：橢圓曲線群組、點格式、簽章演算法（ECDH 類套件沒有它們伺服器無法挑曲線） */
	static const uint8_t ext[] = { 0x00, 0x0a, 0x00, 0x08, 0x00, 0x06, 0x00, 0x1d, 0x00, 0x17, 0x00, 0x18, 0x00, 0x0b, 0x00, 0x02, 0x01, 0x00, 0x00, 0x0d, 0x00, 0x08, 0x00, 0x06, 0x04, 0x01, 0x04, 0x03, 0x08, 0x04 };
	h[n++] = 0; h[n++] = sizeof ext; memcpy(h + n, ext, sizeof ext); n += sizeof ext;
	size_t hl = n - 4;
	h[lp] = 0; h[lp + 1] = (uint8_t)(hl >> 8); h[lp + 2] = (uint8_t)hl;
	uint8_t rec[300];
	rec[0] = 0x16; rec[1] = 3; rec[2] = 1; rec[3] = (uint8_t)(n >> 8); rec[4] = (uint8_t)n;
	memcpy(rec + 5, h, n);
	ext_conn_write(&k, rec, (int)(n + 5));
	uint8_t r[128];
	int got = ext_conn_read(&k, r, sizeof r, 3000), ok = 0;
	if (got >= 5 + 4 + 2 + 32 + 1 + 2 && r[0] == 0x16 && r[5] == 2) {
		int sidl = r[5 + 4 + 2 + 32];
		int off = 5 + 4 + 2 + 32 + 1 + sidl;
		if (off + 2 <= got) { uint16_t cs = (uint16_t)(r[off] << 8 | r[off + 1]); for (int i = 0; i < ns; i++) if (suites[i] == cs) ok = 1; }
	}
	close(k.fd);
	return ok;
}

/* ---------------------------------------------------------------- HTTP */
int ext_http_get(ExtCtx *c, const char *name, const char *ip, int port, int tls, const char *host_hdr, const char *path, const char *extra, ExtHttp *out)
{
	memset(out, 0, sizeof *out);
	ExtConn k;
	if (ext_conn_open(c, &k, name, ip, port, tls, 4000, host_hdr)) return -1;
	char req[700];
	snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: pomelo-netscan/" NS_VERSION " (authorized security check)\r\nAccept: */*\r\n%s%sConnection: close\r\n\r\n",
	         path, host_hdr, extra ? extra : "", extra && *extra && extra[strlen(extra) - 1] != '\n' ? "\r\n" : "");
	pthread_mutex_lock(&c->mu); c->n_http++; pthread_mutex_unlock(&c->mu);
	ext_conn_write(&k, req, (int)strlen(req));
	char buf[9000];
	size_t n = 0;
	long end = ns_ms() + 6000;
	while (n < sizeof buf - 1 && ns_ms() < end && !ext_stopped(c)) {
		int r = ext_conn_read(&k, buf + n, (int)(sizeof buf - 1 - n), 2000);
		if (r <= 0) break;
		n += (size_t)r;
		buf[n] = 0;
		char *e = strstr(buf, "\r\n\r\n");
		if (e && (size_t)(buf + n - (e + 4)) >= sizeof out->body - 1) break;       /* 本文只讀 2 KB */
	}
	ext_conn_close(&k);
	buf[n] = 0;
	if (n < 12 || strncmp(buf, "HTTP/", 5)) return -1;
	out->ok = 1;
	out->status = atoi(buf + 9);
	char *e = strstr(buf, "\r\n\r\n");
	size_t hl = e ? (size_t)(e - buf) : n;
	if (hl >= sizeof out->head) hl = sizeof out->head - 1;
	memcpy(out->head, buf, hl);
	out->head[hl] = 0;
	if (e) {
		size_t bl = n - (size_t)(e + 4 - buf);
		if (bl >= sizeof out->body) bl = sizeof out->body - 1;
		memcpy(out->body, e + 4, bl);
		out->body[bl] = 0;
		out->body_len = (int)bl;
	}
	return 0;
}
int ext_http_hdrs(const ExtHttp *h, const char *name, char out[][400], int max)
{
	size_t nl = strlen(name);
	int n = 0;
	const char *p = strchr(h->head, '\n');
	while (p && *p && n < max) {
		p++;
		if (!strncasecmp(p, name, nl) && p[nl] == ':') {
			const char *v = p + nl + 1;
			while (*v == ' ' || *v == '\t') v++;
			size_t l = strcspn(v, "\r\n");
			if (l >= 400) l = 399;
			memcpy(out[n], v, l); out[n][l] = 0; n++;
		}
		p = strchr(p, '\n');
	}
	return n;
}
const char *ext_http_hdr(const ExtHttp *h, const char *name, char *out, size_t n)
{
	char v[1][400];
	if (!ext_http_hdrs(h, name, v, 1)) return NULL;
	ns_cpy(out, n, v[0]);
	return out;
}
