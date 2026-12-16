/* SPDX-License-Identifier: GPL-3.0-or-later */
/* util.c — 驗證、檔案與行程的小工具。驗證一律採「白名單」：只收明確允許的字元。 */
#include "vpn.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <arpa/inet.h>

void vp_cpy(char *dst, size_t n, const char *src)
{
	if (!n) return;
	if (!src) { dst[0] = 0; return; }
	size_t l = strlen(src);
	if (l >= n) { l = n - 1; while (l > 0 && ((unsigned char)src[l] & 0xC0) == 0x80) l--; }
	memmove(dst, src, l);
	dst[l] = 0;
}

int vp_valid_name(const char *s)
{
	if (!s || !*s) return 0;
	size_t l = strlen(s);
	if (l > 32) return 0;
	if (s[0] == '.' || s[0] == '-') return 0;
	for (const char *p = s; *p; p++)
		if (!(isalnum((unsigned char)*p) && (unsigned char)*p < 128) && *p != '-' && *p != '_' && *p != '.') return 0;
	if (strstr(s, "..")) return 0;
	/* 保留名稱：伺服器與 CA 自己用 */
	static const char *const res[] = { "server", "ca", "pomelo", "crl", "tc", "ta", "dh" };
	for (size_t i = 0; i < LEN_(res); i++) if (!strcasecmp(s, res[i])) return 0;
	return 1;
}

int vp_valid_ipv4(const char *s, uint32_t *out)
{
	if (!s || !*s || strlen(s) > 15) return 0;
	unsigned a[4]; int n = 0; const char *p = s;
	for (int i = 0; i < 4; i++) {
		if (!isdigit((unsigned char)*p)) return 0;
		unsigned v = 0; int d = 0;
		while (isdigit((unsigned char)*p)) { v = v * 10 + (unsigned)(*p - '0'); p++; d++; if (d > 3 || v > 255) return 0; }
		if (d > 1 && s[0] == '0' && 0) return 0;
		a[i] = v; n++;
		if (i < 3) { if (*p != '.') return 0; p++; }
	}
	if (*p || n != 4) return 0;
	if (out) *out = a[0] << 24 | a[1] << 16 | a[2] << 8 | a[3];
	return 1;
}
void vp_ip_fmt(uint32_t ip, char *out, size_t n) { snprintf(out, n, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255); }
void vp_cidr_fmt(uint32_t net, int prefix, char *out, size_t n) { char b[20]; vp_ip_fmt(net, b, sizeof b); snprintf(out, n, "%s/%d", b, prefix); }

static int valid_ipv6(const char *s)
{
	if (!s || strlen(s) > 45 || !strchr(s, ':')) return 0;
	for (const char *p = s; *p; p++) if (!isxdigit((unsigned char)*p) && *p != ':') return 0;
	struct in6_addr a;
	return inet_pton(AF_INET6, s, &a) == 1;
}
int vp_valid_host(const char *s)
{
	if (!s || !*s || strlen(s) > 253) return 0;
	if (valid_ipv6(s)) return 1;
	/* 全是數字與點：必須是合法 IPv4 */
	int digits = 1;
	for (const char *p = s; *p; p++) if (!isdigit((unsigned char)*p) && *p != '.') digits = 0;
	if (digits) return vp_valid_ipv4(s, NULL);
	size_t lab = 0;
	if (s[0] == '.' || s[0] == '-') return 0;
	for (const char *p = s; *p; p++) {
		unsigned char c = (unsigned char)*p;
		if (c == '.') { if (!lab || p[1] == 0 || p[1] == '.' || p[1] == '-') return 0; if (p[-1] == '-') return 0; lab = 0; continue; }
		if (!((c < 128 && isalnum(c)) || c == '-')) return 0;
		if (c == '-' && (p[1] == '.' || p[1] == 0)) return 0;
		if (++lab > 63) return 0;
	}
	return 1;
}
int vp_valid_port(int p) { return p >= 1 && p <= 65535; }

int vp_parse_cidr(const char *s, uint32_t *net, int *prefix)
{
	if (!s || strlen(s) > 18) return 0;
	char b[24]; vp_cpy(b, sizeof b, s);
	char *sl = strchr(b, '/');
	if (!sl) return 0;
	*sl++ = 0;
	if (!*sl || strlen(sl) > 2) return 0;
	for (char *p = sl; *p; p++) if (!isdigit((unsigned char)*p)) return 0;
	int pf = atoi(sl);
	if (pf < 0 || pf > 32) return 0;
	uint32_t ip;
	if (!vp_valid_ipv4(b, &ip)) return 0;
	uint32_t mask = pf ? 0xFFFFFFFFu << (32 - pf) : 0;
	*net = ip & mask; *prefix = pf;
	return 1;
}
int vp_is_private_ipv4(uint32_t ip)
{
	return (ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8;
}
int vp_cidr_overlap(uint32_t n1, int p1, uint32_t n2, int p2)
{
	int p = p1 < p2 ? p1 : p2;
	uint32_t m = p ? 0xFFFFFFFFu << (32 - p) : 0;
	return (n1 & m) == (n2 & m);
}
static int priv_cidr(const char *s, int pmin, int pmax, char *norm, size_t n)
{
	uint32_t net; int pf;
	if (!vp_parse_cidr(s, &net, &pf) || pf < pmin || pf > pmax) return 0;
	if (!vp_is_private_ipv4(net)) return 0;
	/* 整段必須都在同一個私有範圍裡（例如 10.0.0.0/7 不行） */
	uint32_t last = net | (pf ? ~(0xFFFFFFFFu << (32 - pf)) : 0xFFFFFFFFu);
	if (!vp_is_private_ipv4(last)) return 0;
	if (norm) vp_cidr_fmt(net, pf, norm, n);
	return 1;
}
int vp_valid_vpn_subnet(const char *s, char *norm, size_t n) { return priv_cidr(s, 16, 29, norm, n); }
int vp_valid_lan(const char *s, char *norm, size_t n) { return priv_cidr(s, 8, 30, norm, n); }

int vp_valid_authkey(const char *s)
{
	if (!s || strncmp(s, "tskey-", 6)) return 0;
	size_t l = strlen(s);
	if (l < 16 || l > 200) return 0;
	for (const char *p = s + 6; *p; p++) if (!(isalnum((unsigned char)*p) && (unsigned char)*p < 128) && *p != '-' && *p != '_') return 0;
	return 1;
}
int vp_valid_https_url(const char *s)
{
	if (!s || strncmp(s, "https://", 8)) return 0;
	size_t l = strlen(s);
	if (l < 12 || l > 200) return 0;
	for (const char *p = s + 8; *p; p++) {
		unsigned char c = (unsigned char)*p;
		if (c >= 128 || !(isalnum(c) || strchr("-._~:/?#[]@!&=+%", c))) return 0;
	}
	/* 主機名稱部分 */
	char h[256]; vp_cpy(h, sizeof h, s + 8);
	h[strcspn(h, "/?#")] = 0;
	char *at = strchr(h, '@'); if (at) return 0;
	char *col = strrchr(h, ':');
	if (col && !strchr(col, ']')) { *col = 0; for (char *p = col + 1; *p; p++) if (!isdigit((unsigned char)*p)) return 0; }
	return vp_valid_host(h) && !valid_ipv6(h);
}
int vp_valid_tsname(const char *s)
{
	if (!s || !*s || strlen(s) > 63) return 0;
	if (s[0] == '-' || s[strlen(s) - 1] == '-') return 0;
	for (const char *p = s; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-')) return 0;
	return 1;
}
int vp_valid_safe_text(const char *s, size_t max)
{
	if (!s || strlen(s) > max) return 0;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++)
		if (*p < 32 || *p == 127 || strchr("\"'\\;$`|&<>", *p)) return 0;
	return 1;
}

void vp_cfg_defaults(VpnCfg *c)
{
	memset(c, 0, sizeof *c);
	c->port = 1194; c->tcp = 0;
	vp_cpy(c->subnet, sizeof c->subnet, "10.8.0.0/24");
	c->access = VP_ACC_HOST; c->level = VP_LV_MODERN; c->curve = VP_CURVE_P384;
	vp_cpy(c->user, sizeof c->user, "nobody"); vp_cpy(c->group, sizeof c->group, "nogroup");
}
int vp_cfg_validate(VpnCfg *c, char *err, size_t en)
{
#define FAIL(m) do { if (err) snprintf(err, en, "%s", m); return 0; } while (0)
	if (!vp_valid_host(c->host)) FAIL(_("對外位址不是合法的網域名稱或 IP"));
	if (!vp_valid_port(c->port)) FAIL(_("連接埠必須在 1 到 65535 之間"));
	if (c->tcp != 0 && c->tcp != 1) FAIL("tcp");
	char nb[24];
	if (!vp_valid_vpn_subnet(c->subnet, nb, sizeof nb)) FAIL(_("VPN 子網路必須是私有網段（10／172.16／192.168），大小在 /16 到 /29 之間"));
	vp_cpy(c->subnet, sizeof c->subnet, nb);
	if (c->access < 0 || c->access > 2) FAIL("access");
	if (c->nlan < 0 || c->nlan > 4) FAIL("lan");
	for (int i = 0; i < c->nlan; i++) {
		if (!vp_valid_lan(c->lan[i], nb, sizeof nb)) FAIL(_("區網網段必須是私有網段"));
		vp_cpy(c->lan[i], sizeof c->lan[i], nb);
	}
	if (c->access == VP_ACC_LAN && c->nlan < 1) FAIL(_("要讓客戶端存取區網，請至少選一個區網網段"));
	if (c->ndns < 0 || c->ndns > 2) FAIL("dns");
	for (int i = 0; i < c->ndns; i++) if (!vp_valid_ipv4(c->dns[i], NULL)) FAIL(_("DNS 必須是 IPv4 位址"));
	if (c->c2c != 0 && c->c2c != 1) FAIL("c2c");
	if (c->level < 0 || c->level > 1) FAIL("level");
	if (c->curve < 0 || c->curve > 1) FAIL("curve");
	/* 子網路不得與推送的區網網段重疊 */
	uint32_t vn, ln; int vpf, lpf;
	vp_parse_cidr(c->subnet, &vn, &vpf);
	for (int i = 0; i < c->nlan; i++) { vp_parse_cidr(c->lan[i], &ln, &lpf); if (vp_cidr_overlap(vn, vpf, ln, lpf)) FAIL(_("VPN 子網路與區網網段重疊")); }
	/* 降權帳號：只收系統常見的名稱 */
	if (!c->user[0]) vp_cpy(c->user, sizeof c->user, "nobody");
	if (!c->group[0]) vp_cpy(c->group, sizeof c->group, "nogroup");
	for (const char *p = c->user; *p; p++) if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-') FAIL("user");
	for (const char *p = c->group; *p; p++) if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-') FAIL("group");
	return 1;
#undef FAIL
}

/* ---- 檔案 */
char *vp_read_file(const char *path, size_t max, size_t *len)
{
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) return NULL;
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return NULL; }
	size_t cap = (size_t)st.st_size < max ? (size_t)st.st_size : max;
	char *b = malloc(cap + 1);
	if (!b) { close(fd); return NULL; }
	size_t got = 0;
	while (got < cap) { ssize_t r = read(fd, b + got, cap - got); if (r <= 0) break; got += (size_t)r; }
	close(fd);
	b[got] = 0;
	if (len) *len = got;
	return b;
}
int vp_write_atomic(const char *path, const char *data, size_t len, unsigned mode)
{
	char tmp[1100];
	if (snprintf(tmp, sizeof tmp, "%s.tmp.%d", path, (int)getpid()) >= (int)sizeof tmp) return -1;
	unlink(tmp);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
	if (fd < 0) return -1;
	(void)fchmod(fd, mode);
	size_t o = 0;
	while (o < len) { ssize_t w = write(fd, data + o, len - o); if (w <= 0) { close(fd); unlink(tmp); return -1; } o += (size_t)w; }
	if (fsync(fd)) { close(fd); unlink(tmp); return -1; }
	close(fd);
	if (rename(tmp, path)) { unlink(tmp); return -1; }
	return 0;
}
int vp_file_mode(const char *path, unsigned *mode, int *uid)
{
	struct stat st;
	if (lstat(path, &st)) return -1;
	if (mode) *mode = st.st_mode & 07777;
	if (uid) *uid = (int)st.st_uid;
	return 0;
}
const char *vp_root(void)
{
	static const char *r;
	if (!r) { const char *e = getenv("POMELO_VPN_ROOT"); r = e && *e == '/' ? e : ""; }
	return r;
}
void vp_path(char *out, size_t n, const char *abs) { snprintf(out, n, "%s%s", vp_root(), abs); }

/* ---- 行程 */
char *vp_which(const char *cmd, char *buf, size_t n)
{
	if (strchr(cmd, '/')) { if (!access(cmd, X_OK)) { vp_cpy(buf, n, cmd); return buf; } return NULL; }
	const char *path = getenv("PATH");
	if (!path || !*path) path = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";
	char p2[2048]; vp_cpy(p2, sizeof p2, path);
	for (char *save = NULL, *d = strtok_r(p2, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
		snprintf(buf, n, "%s/%s", d, cmd);
		if (!access(buf, X_OK)) return buf;
	}
	return NULL;
}
int vp_have(const char *cmd) { char b[400]; return vp_which(cmd, b, sizeof b) != NULL; }

int vp_run(char *const *argv, const char *in, const char *const *envadd, char **out, size_t maxout, int timeout_s)
{
	int po[2], pi[2] = { -1, -1 };
	if (out) *out = NULL;
	if (pipe2(po, O_CLOEXEC)) return -1;
	if (in && pipe2(pi, O_CLOEXEC)) { close(po[0]); close(po[1]); return -1; }
	pid_t pid = fork();
	if (pid < 0) { close(po[0]); close(po[1]); if (in) { close(pi[0]); close(pi[1]); } return -1; }
	if (!pid) {
		if (in) dup2(pi[0], 0); else { int dn = open("/dev/null", O_RDONLY); if (dn >= 0) dup2(dn, 0); }
		dup2(po[1], 1); dup2(po[1], 2);
		setenv("LC_ALL", "C", 1);
		for (const char *const *e = envadd; e && *e; e++) {
			char *eq = strchr((char *)*e, (int)0x3d);
			if (!eq) continue;
			char k[64]; size_t kl = (size_t)(eq - *e);
			if (kl >= sizeof k) continue;
			memcpy(k, *e, kl); k[kl] = 0;
			setenv(k, eq + 1, 1);
		}
		execvp(argv[0], argv);
		_exit(127);
	}
	close(po[1]);
	if (in) close(pi[0]);
	signal(SIGPIPE, SIG_IGN);
	size_t cap = 4096, len = 0, inoff = 0, inlen = in ? strlen(in) : 0;
	char *buf = malloc(cap);
	time_t t0 = time(NULL);
	int timed_out = 0;
	if (in && inlen == 0) { close(pi[1]); pi[1] = -1; }
	for (;;) {
		struct pollfd f[2] = { { po[0], POLLIN, 0 }, { in && pi[1] >= 0 ? pi[1] : -1, POLLOUT, 0 } };
		int to = timeout_s > 0 ? (int)((t0 + timeout_s - time(NULL)) * 1000) : -1;
		if (timeout_s > 0 && to <= 0) { timed_out = 1; kill(pid, SIGKILL); break; }
		int r = poll(f, 2, to > 1000 || to < 0 ? 1000 : to);
		if (r < 0 && errno != EINTR) break;
		if (r > 0 && (f[1].revents & (POLLOUT | POLLERR | POLLHUP)) && pi[1] >= 0) {
			ssize_t w = write(pi[1], in + inoff, inlen - inoff);
			if (w > 0) inoff += (size_t)w;
			if (w <= 0 || inoff >= inlen) { close(pi[1]); pi[1] = -1; }
		}
		if (r > 0 && (f[0].revents & (POLLIN | POLLHUP))) {
			if (len + 4096 > cap && cap < maxout + 8192) { cap *= 2; buf = realloc(buf, cap); }
			size_t room = cap - len - 1;
			ssize_t rd = read(po[0], buf + len, room);
			if (rd <= 0) break;
			if (len + (size_t)rd <= maxout) len += (size_t)rd;
			else { len = maxout; /* 超出上限的部分丟掉但繼續讀完 */ }
		}
		if (timeout_s > 0 && time(NULL) - t0 >= timeout_s) { timed_out = 1; kill(pid, SIGKILL); break; }
	}
	if (pi[1] >= 0) close(pi[1]);
	close(po[0]);
	int st = 0;
	waitpid(pid, &st, 0);
	buf[len] = 0;
	if (out) *out = buf; else free(buf);
	if (timed_out) return -2;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
