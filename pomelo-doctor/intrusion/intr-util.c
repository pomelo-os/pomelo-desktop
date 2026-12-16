/* SPDX-License-Identifier: GPL-3.0-or-later */
/* intr-util.c — 雜湊（MD5／SHA-256，自己實作，不加相依）、執行外部指令（低優先權、可取消）、套件對應、
 * 「標為正常」與基準、歷史、輸入驗證 */
#include "intr.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>

char *intr_R(char *buf, size_t n, const char *p) { snprintf(buf, n, "%s%s", dr_root(), p); return buf; }

time_t intr_mtime(const char *path)
{
	struct stat st;
	if (lstat(path, &st)) return -1;
	return st.st_mtime;
}

char *intr_slurp_max(const char *path, size_t maxb, size_t *len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) return NULL;
	size_t cap = 4096, n = 0;
	char *b = malloc(cap + 1);
	for (;;) {
		if (n == cap) { if (cap >= maxb) break; cap *= 2; if (cap > maxb) cap = maxb; b = realloc(b, cap + 1); }
		ssize_t r = read(fd, b + n, cap - n);
		if (r <= 0) break;
		n += (size_t)r;
	}
	close(fd);
	b[n] = 0;
	if (len) *len = n;
	return b;
}

int intr_each_line(const char *path, size_t maxb, intr_line_cb cb, void *ud)
{
	size_t n;
	char *t = intr_slurp_max(path, maxb, &n);
	if (!t) return 0;
	int cnt = 0;
	for (char *l = t; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		size_t ll = strlen(l);
		if (ll && l[ll - 1] == '\r') l[ll - 1] = 0;
		cnt++;
		if (cb(l, ud)) break;
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
	return cnt;
}

void intr_trim(char *s)
{
	size_t l = strlen(s);
	while (l && isspace((unsigned char)s[l - 1])) s[--l] = 0;
	char *p = s;
	while (*p && isspace((unsigned char)*p)) p++;
	if (p != s) memmove(s, p, strlen(p) + 1);
}
int intr_starts(const char *s, const char *pre) { return !strncmp(s, pre, strlen(pre)); }
int intr_ends(const char *s, const char *suf) { size_t a = strlen(s), b = strlen(suf); return a >= b && !strcmp(s + a - b, suf); }
const char *intr_base(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }

/* ---------------------------------------------------------------- MD5（RFC 1321） */
#define ROL(x, c) (((x) << (c)) | ((x) >> (32 - (c))))
static const uint32_t MK[64] = {
	0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
	0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
	0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
	0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
static const int MS[64] = { 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
	4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };

static void md5_block(IMd5 *c, const unsigned char *p)
{
	uint32_t m[16], a = c->s[0], b = c->s[1], cc = c->s[2], d = c->s[3];
	for (int i = 0; i < 16; i++) m[i] = (uint32_t)p[i * 4] | (uint32_t)p[i * 4 + 1] << 8 | (uint32_t)p[i * 4 + 2] << 16 | (uint32_t)p[i * 4 + 3] << 24;
	for (int i = 0; i < 64; i++) {
		uint32_t f; int g;
		if (i < 16) { f = (b & cc) | (~b & d); g = i; }
		else if (i < 32) { f = (d & b) | (~d & cc); g = (5 * i + 1) & 15; }
		else if (i < 48) { f = b ^ cc ^ d; g = (3 * i + 5) & 15; }
		else { f = cc ^ (b | ~d); g = (7 * i) & 15; }
		uint32_t t = d; d = cc; cc = b;
		b = b + ROL(a + f + MK[i] + m[g], MS[i]);
		a = t;
	}
	c->s[0] += a; c->s[1] += b; c->s[2] += cc; c->s[3] += d;
}
void intr_md5_init(IMd5 *c) { c->s[0] = 0x67452301; c->s[1] = 0xefcdab89; c->s[2] = 0x98badcfe; c->s[3] = 0x10325476; c->n = 0; }
void intr_md5_add(IMd5 *c, const void *d, size_t n)
{
	const unsigned char *p = d;
	size_t have = c->n & 63;
	c->n += n;
	if (have) {
		size_t k = 64 - have; if (k > n) k = n;
		memcpy(c->b + have, p, k); p += k; n -= k; have += k;
		if (have < 64) return;
		md5_block(c, c->b);
	}
	while (n >= 64) { md5_block(c, p); p += 64; n -= 64; }
	memcpy(c->b, p, n);
}
void intr_md5_end(IMd5 *c, unsigned char out[16])
{
	uint64_t bits = c->n * 8;
	unsigned char pad[72] = { 0x80 };
	size_t have = c->n & 63, pl = have < 56 ? 56 - have : 120 - have;
	unsigned char len[8];
	for (int i = 0; i < 8; i++) len[i] = (unsigned char)(bits >> (8 * i));
	intr_md5_add(c, pad, pl);
	intr_md5_add(c, len, 8);
	for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) out[i * 4 + j] = (unsigned char)(c->s[i] >> (8 * j));
}

/* ---------------------------------------------------------------- SHA-256（FIPS 180-4） */
static const uint32_t SK[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
#define ROR(x, c) (((x) >> (c)) | ((x) << (32 - (c))))
static void sha_block(ISha *c, const unsigned char *p)
{
	uint32_t w[64], a, b, cc, d, e, f, g, h;
	for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = c->s[0]; b = c->s[1]; cc = c->s[2]; d = c->s[3]; e = c->s[4]; f = c->s[5]; g = c->s[6]; h = c->s[7];
	for (int i = 0; i < 64; i++) {
		uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + SK[i] + w[i];
		uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & cc) ^ (b & cc));
		h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
	}
	c->s[0] += a; c->s[1] += b; c->s[2] += cc; c->s[3] += d; c->s[4] += e; c->s[5] += f; c->s[6] += g; c->s[7] += h;
}
void intr_sha_init(ISha *c)
{
	static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
	memcpy(c->s, iv, sizeof iv); c->n = 0;
}
void intr_sha_add(ISha *c, const void *d, size_t n)
{
	const unsigned char *p = d;
	size_t have = c->n & 63;
	c->n += n;
	if (have) {
		size_t k = 64 - have; if (k > n) k = n;
		memcpy(c->b + have, p, k); p += k; n -= k; have += k;
		if (have < 64) return;
		sha_block(c, c->b);
	}
	while (n >= 64) { sha_block(c, p); p += 64; n -= 64; }
	memcpy(c->b, p, n);
}
void intr_sha_end(ISha *c, unsigned char out[32])
{
	uint64_t bits = c->n * 8;
	unsigned char pad[72] = { 0x80 };
	size_t have = c->n & 63, pl = have < 56 ? 56 - have : 120 - have;
	unsigned char len[8];
	for (int i = 0; i < 8; i++) len[i] = (unsigned char)(bits >> (56 - 8 * i));
	intr_sha_add(c, pad, pl);
	intr_sha_add(c, len, 8);
	for (int i = 0; i < 8; i++) for (int j = 0; j < 4; j++) out[i * 4 + j] = (unsigned char)(c->s[i] >> (24 - 8 * j));
}
void intr_hex(const unsigned char *in, size_t n, char *out)
{
	static const char *hx = "0123456789abcdef";
	for (size_t i = 0; i < n; i++) { out[i * 2] = hx[in[i] >> 4]; out[i * 2 + 1] = hx[in[i] & 15]; }
	out[n * 2] = 0;
}

int intr_file_md5(const char *path, char *hex, volatile int *cancel, long long *bytes)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0) return -1;
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return -1; }
	IMd5 c;
	intr_md5_init(&c);
	static __thread unsigned char buf[1 << 16];
	for (;;) {
		if (cancel && *cancel) { close(fd); return -2; }
		ssize_t r = read(fd, buf, sizeof buf);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) break;
		intr_md5_add(&c, buf, (size_t)r);
		if (bytes) *bytes += r;
	}
	close(fd);
	unsigned char o[16];
	intr_md5_end(&c, o);
	intr_hex(o, 16, hex);
	return 0;
}

int intr_file_sha256(const char *path, char *hex, volatile int *cancel)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) return -1;
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return -1; }
	ISha c;
	intr_sha_init(&c);
	static __thread unsigned char buf[1 << 16];
	for (;;) {
		if (cancel && *cancel) { close(fd); return -2; }
		ssize_t r = read(fd, buf, sizeof buf);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) break;
		intr_sha_add(&c, buf, (size_t)r);
	}
	close(fd);
	unsigned char o[32];
	intr_sha_end(&c, o);
	intr_hex(o, 32, hex);
	return 0;
}

void intr_str_sha256(const char *s, char *hex)
{
	ISha c;
	unsigned char o[32];
	intr_sha_init(&c); intr_sha_add(&c, s, strlen(s)); intr_sha_end(&c, o);
	intr_hex(o, 32, hex);
}

int intr_b64_decode(const char *in, size_t n, unsigned char *out, size_t max)
{
	size_t o = 0;
	unsigned acc = 0;
	int bits = 0;
	for (size_t i = 0; i < n; i++) {
		int c = in[i], v;
		if (c >= 'A' && c <= 'Z') v = c - 'A';
		else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
		else if (c >= '0' && c <= '9') v = c - '0' + 52;
		else if (c == '+') v = 62;
		else if (c == '/') v = 63;
		else if (c == '=') break;
		else return -1;
		acc = acc << 6 | (unsigned)v; bits += 6;
		if (bits >= 8) { bits -= 8; if (o >= max) return -1; out[o++] = (unsigned char)(acc >> bits); acc &= (1u << bits) - 1; }
	}
	return (int)o;
}

/* ---------------------------------------------------------------- 優先權與外部指令 */
void intr_lowprio_self(void)
{
	setpriority(PRIO_PROCESS, 0, 19);
	syscall(SYS_ioprio_set, 1 /* IOPRIO_WHO_PROCESS */, 0, 3 << 13 /* IDLE */);
}
int intr_ioprio_class(void)
{
	long r = syscall(SYS_ioprio_get, 1, 0);
	return r < 0 ? -1 : (int)(r >> 13);
}

char *intr_run(const char *const *argv, int timeout_ms, volatile int *cancel, int lowprio)
{
	int fd[2];
	if (pipe2(fd, O_CLOEXEC)) return NULL;
	pid_t p = fork();
	if (p < 0) { close(fd[0]); close(fd[1]); return NULL; }
	if (p == 0) {
		int nul = open("/dev/null", O_RDWR);
		dup2(fd[1], 1);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
		setenv("LC_ALL", "C.UTF-8", 1);
		setenv("SYSTEMD_COLORS", "0", 1);
		setenv("SYSTEMD_PAGER", "", 1);
		if (lowprio) intr_lowprio_self();
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(fd[1]);
	size_t cap = 65536, n = 0;
	char *b = malloc(cap + 1);
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	int bad = 0;
	for (;;) {
		struct timespec t1;
		clock_gettime(CLOCK_MONOTONIC, &t1);
		long el = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
		if (el >= timeout_ms || (cancel && *cancel)) { bad = 1; break; }
		struct pollfd pf = { .fd = fd[0], .events = POLLIN };
		int r = poll(&pf, 1, 200);
		if (r < 0 && errno == EINTR) continue;
		if (r == 0) continue;
		if (r < 0) { bad = 1; break; }
		if (n + 65536 > cap) { if (cap >= (64u << 20)) break; cap *= 2; b = realloc(b, cap + 1); }
		ssize_t k = read(fd[0], b + n, cap - n);
		if (k <= 0) break;
		n += (size_t)k;
	}
	close(fd[0]);
	if (bad) kill(p, SIGKILL);
	int st;
	waitpid(p, &st, 0);
	b[n] = 0;
	if (bad || (WIFEXITED(st) && WEXITSTATUS(st) == 127)) { free(b); return NULL; }
	return b;
}

/* 把不合法的 UTF-8（被 snprintf 在字元中間截斷、日誌裡的二進位垃圾）修成合法：壞的位元組換成「?」，結尾被截斷的半個字元丟掉 */
void intr_utf8_fix(char *s)
{
	unsigned char *p = (unsigned char *)s, *o = p;
	while (*p) {
		unsigned c = *p;
		int n = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 && c >= 0xc2 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 && c <= 0xf4 ? 4 : 0;
		int ok = n > 0;
		for (int i = 1; ok && i < n; i++) if ((p[i] & 0xc0) != 0x80) ok = 0;
		if (ok && n == 3 && c == 0xe0 && p[1] < 0xa0) ok = 0;
		if (ok && n == 3 && c == 0xed && p[1] >= 0xa0) ok = 0;
		if (ok && n == 4 && ((c == 0xf0 && p[1] < 0x90) || (c == 0xf4 && p[1] >= 0x90))) ok = 0;
		if (ok) { for (int i = 0; i < n; i++) *o++ = p[i]; p += n; }
		else {
			/* 結尾的不完整序列直接丟掉；其他地方換成 ? */
			int j = 1;
			while (n > 1 && j < n && (p[j] & 0xc0) == 0x80) j++;
			if (p[j - 1] && !p[j]) { p += j; break; }
			*o++ = '?'; p++;
		}
	}
	*o = 0;
}

/* ---------------------------------------------------------------- 驗證 */
int intr_valid_user(const char *u)
{
	if (!u || !*u || strlen(u) > 40) return 0;
	for (; *u; u++) if (!isalnum((unsigned char)*u) && !strchr("_.-@", *u)) return 0;
	return 1;
}
int intr_valid_ip(const char *s)
{
	if (!s || !*s || strlen(s) > 45) return 0;
	for (; *s; s++) if (!isxdigit((unsigned char)*s) && *s != '.' && *s != ':') return 0;
	return 1;
}
int intr_valid_srcname(const char *s)
{
	static const char *ok[] = { "journal", "auth", "secure", "syslog", "messages", "kern", "dpkg", "dnf", "ufw", "cron", "dmesg", "wtmp", "btmp", "audit" };
	for (size_t i = 0; i < LEN(ok); i++) if (s && !strcmp(s, ok[i])) return 1;
	return 0;
}

int intr_is_tmpdir(const char *p)
{
	return intr_starts(p, "/tmp/") || intr_starts(p, "/var/tmp/") || intr_starts(p, "/dev/shm/") || !strcmp(p, "/tmp") || !strcmp(p, "/dev/shm");
}
int intr_is_sysdir(const char *p)
{
	static const char *d[] = { "/usr/bin/", "/usr/sbin/", "/bin/", "/sbin/", "/usr/lib/", "/usr/lib64/", "/usr/libexec/", "/lib/", "/lib64/", "/opt/", "/snap/", "/usr/local/bin/", "/usr/local/sbin/", "/usr/local/lib/", "/usr/share/", "/usr/games/" };
	for (size_t i = 0; i < LEN(d); i++) if (intr_starts(p, d[i])) return 1;
	return 0;
}

/* ---------------------------------------------------------------- 發現項目 */
void intr_finds_free(IFinds *f) { free(f->v); memset(f, 0, sizeof *f); }
IFind *intr_add(IFinds *f, const char *id, int cat, int sev, int conf)
{
	if (f->n == f->cap) { f->cap = f->cap ? f->cap * 2 : 32; f->v = realloc(f->v, (size_t)f->cap * sizeof *f->v); }
	IFind *x = &f->v[f->n++];
	memset(x, 0, sizeof *x);
	snprintf(x->id, sizeof x->id, "%s", id);
	x->cat = cat; x->sev = sev; x->conf = conf;
	return x;
}
void intr_set_title(IFind *f, const char *fmt, ...)
{
	va_list ap; va_start(ap, fmt); vsnprintf(f->title, sizeof f->title, fmt, ap); va_end(ap);
}
void intr_add_evidence(IFind *f, const char *fmt, ...)
{
	size_t l = strlen(f->evidence);
	if (l + 4 >= sizeof f->evidence) return;
	if (l) f->evidence[l++] = '\n';
	va_list ap; va_start(ap, fmt); vsnprintf(f->evidence + l, sizeof f->evidence - l, fmt, ap); va_end(ap);
}
void intr_set_subject(IFind *f, const char *subject, int hash_file)
{
	snprintf(f->subject, sizeof f->subject, "%s", subject);
	char h[65] = "";
	if (hash_file) {
		char full[INTR_PATH + 8];
		intr_R(full, sizeof full, subject);
		if (intr_file_sha256(full, h, NULL) != 0) h[0] = 0;
	}
	if (!h[0]) intr_str_sha256(subject, h);
	snprintf(f->key, sizeof f->key, "%s|%s|%.16s", f->id, subject, h);
	for (char *p = f->key; *p; p++) if (*p == '\t' || *p == '\n') *p = ' ';
}
const char *intr_cat_name(int c)
{
	switch (c) {
	case IC_INTEG: return _("系統檔案完整性");
	case IC_PERSIST: return _("開機與登入時自動執行");
	case IC_PROC: return _("行程異常");
	case IC_NET: return _("網路連線異常");
	case IC_KERNEL: return _("核心與模組");
	case IC_FS: return _("檔案系統跡象");
	}
	return "";
}
const char *intr_caveat(void) { return _("這是在本機上做的檢查，無法排除高明的入侵（例如核心層的 rootkit 可以欺騙本機的檢查）。若你懷疑已被入侵，請參考「被攻擊時的處置」，並用外部乾淨的環境（開機光碟）檢查。"); }

/* ---------------------------------------------------------------- 套件對應 */
struct IPkg {
	int kind;
	volatile int *cancel;
	/* dpkg：路徑集合（開放定址雜湊表，存字串偏移） */
	char *pool; size_t pool_n, pool_cap;
	uint32_t *tab; size_t tab_n;
	int loaded;
	/* rpm：查詢過的結果 */
	char **rk; signed char *rv; size_t nr, rcap;
};
static uint32_t fnv(const char *s) { uint32_t h = 2166136261u; for (; *s; s++) { h ^= (unsigned char)*s; h *= 16777619u; } return h; }
static void dp_put(IPkg *p, const char *s)
{
	if (p->tab_n == 0) return;
	size_t l = strlen(s) + 1;
	if (p->pool_n + l > p->pool_cap) { p->pool_cap = (p->pool_n + l) * 2; p->pool = realloc(p->pool, p->pool_cap); }
	memcpy(p->pool + p->pool_n, s, l);
	uint32_t i = fnv(s) & (p->tab_n - 1);
	while (p->tab[i]) i = (i + 1) & (p->tab_n - 1);
	p->tab[i] = (uint32_t)p->pool_n + 1;
	p->pool_n += l;
}
static int dp_has(const IPkg *p, const char *s)
{
	uint32_t i = fnv(s) & (p->tab_n - 1);
	while (p->tab[i]) { if (!strcmp(p->pool + p->tab[i] - 1, s)) return 1; i = (i + 1) & (p->tab_n - 1); }
	return 0;
}

static void dpkg_load(IPkg *p)
{
	p->loaded = 1;
	char dir[INTR_PATH], f[INTR_PATH + 300];
	intr_R(dir, sizeof dir, "/var/lib/dpkg/info");
	DIR *d = opendir(dir);
	if (!d) return;
	/* 先估大小：所有 .list 加起來的行數；用 8 萬起跳的 2 次方 */
	p->tab_n = 1 << 19;
	p->tab = calloc(p->tab_n, sizeof *p->tab);
	struct dirent *e;
	size_t entries = 0;
	while ((e = readdir(d))) {
		if (!intr_ends(e->d_name, ".list")) continue;
		if (p->cancel && *p->cancel) break;
		snprintf(f, sizeof f, "%s/%s", dir, e->d_name);
		size_t n;
		char *t = intr_slurp_max(f, 32u << 20, &n);
		if (!t) continue;
		for (char *l = t; *l; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			if (*l == '/' && l[1] && entries < p->tab_n * 3 / 4) { dp_put(p, l); entries++; }
			if (!nl) break;
			l = nl + 1;
		}
		free(t);
	}
	closedir(d);
}

IPkg *intr_pkg_open(volatile int *cancel)
{
	IPkg *p = calloc(1, sizeof *p);
	p->cancel = cancel;
	char t[INTR_PATH];
	intr_R(t, sizeof t, "/var/lib/dpkg/info");
	struct stat st;
	if (!stat(t, &st) && S_ISDIR(st.st_mode)) p->kind = 1;
	else if (dr_have("rpm")) {
		p->kind = 2;
	}
	/* 假根目錄 + 假的 rpm（測試用 PATH）：只要有 /var/lib/rpm 或 POMELO_INTR_RPM 就算 rpm */
	if (!p->kind) {
		intr_R(t, sizeof t, "/var/lib/rpm");
		if (!stat(t, &st) && dr_have("rpm")) p->kind = 2;
	}
	return p;
}
int intr_pkg_kind(const IPkg *p) { return p ? p->kind : 0; }

static int rpm_cached(IPkg *p, const char *path)
{
	for (size_t i = 0; i < p->nr; i++) if (!strcmp(p->rk[i], path)) return p->rv[i];
	return -2;
}
static void rpm_store(IPkg *p, const char *path, int v)
{
	if (p->nr == p->rcap) { p->rcap = p->rcap ? p->rcap * 2 : 256; p->rk = realloc(p->rk, p->rcap * sizeof *p->rk); p->rv = realloc(p->rv, p->rcap); }
	p->rk[p->nr] = strdup(path); p->rv[p->nr++] = (signed char)v;
}

void intr_pkg_prefetch(IPkg *p, const char *const *paths, int n)
{
	if (!p || p->kind != 2) return;
	/* 分批：rpm -qf --qf '%{NAME}\n' 路徑…；不屬於任何套件的會印「file … is not owned by any package」。
	 * 因為輸出順序與參數順序一致（每個路徑一行），逐行對應。 */
	for (int i = 0; i < n; ) {
		int k = n - i > 150 ? 150 : n - i;
		const char *av[170];
		int ac = 0;
		av[ac++] = "rpm"; av[ac++] = "-qf"; av[ac++] = "--qf"; av[ac++] = "%{NAME}\\n";
		int idx[150], m = 0;
		for (int j = 0; j < k; j++) if (rpm_cached(p, paths[i + j]) == -2) { av[ac++] = paths[i + j]; idx[m++] = i + j; }
		av[ac] = NULL;
		if (m) {
			char *o = intr_run(av, 60000, p->cancel, 1);
			if (!o) { for (int j = 0; j < m; j++) rpm_store(p, paths[idx[j]], -1); }
			else {
				int j = 0;
				for (char *l = o, *nl; l && *l && j < m; l = nl ? nl + 1 : NULL) {
					nl = strchr(l, '\n');
					if (nl) *nl = 0;
					rpm_store(p, paths[idx[j++]], strstr(l, "is not owned by any package") || strstr(l, "not owned") ? 0 : 1);
					if (!nl) break;
				}
				for (; j < m; j++) rpm_store(p, paths[idx[j]], -1);
				free(o);
			}
		}
		i += k;
	}
}

int intr_pkg_owned(IPkg *p, const char *path)
{
	if (!p || !p->kind) return -1;
	if (p->kind == 1) {
		if (!p->loaded) dpkg_load(p);
		if (!p->tab) return -1;
		if (dp_has(p, path)) return 1;
		/* usr-merge：/bin/x 與 /usr/bin/x 是同一個檔 */
		char alt[INTR_PATH + 8];
		static const char *pre[][2] = { { "/usr/bin/", "/bin/" }, { "/usr/sbin/", "/sbin/" }, { "/usr/lib/", "/lib/" }, { "/usr/lib64/", "/lib64/" } };
		for (size_t i = 0; i < LEN(pre); i++) {
			if (intr_starts(path, pre[i][0])) { snprintf(alt, sizeof alt, "%s%s", pre[i][1], path + strlen(pre[i][0])); if (dp_has(p, alt)) return 1; }
			if (intr_starts(path, pre[i][1])) { snprintf(alt, sizeof alt, "%s%s", pre[i][0], path + strlen(pre[i][1])); if (dp_has(p, alt)) return 1; }
		}
		return 0;
	}
	int c = rpm_cached(p, path);
	if (c != -2) return c;
	const char *one[1] = { path };
	intr_pkg_prefetch(p, one, 1);
	c = rpm_cached(p, path);
	return c == -2 ? -1 : c;
}

void intr_pkg_close(IPkg *p)
{
	if (!p) return;
	free(p->pool); free(p->tab);
	for (size_t i = 0; i < p->nr; i++) free(p->rk[i]);
	free(p->rk); free(p->rv);
	free(p);
}

/* ---------------------------------------------------------------- 「標為正常」與基準（只寫主機醫生自己的資料夾） */
static int fpath(char *out, size_t n, const char *name)
{
	const char *d = dr_dir();
	if (!d) return -1;
	snprintf(out, n, "%s/%s", d, name);
	return 0;
}

int intr_ack_has(const char *key)
{
	char p[700];
	if (fpath(p, sizeof p, "intr-ack.tsv")) return 0;
	size_t n;
	char *t = intr_slurp_max(p, 1 << 20, &n);
	if (!t) return 0;
	size_t kl = strlen(key);
	int found = 0;
	for (char *l = t; *l && !found; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		if (!strncmp(l, key, kl) && (l[kl] == '\t' || l[kl] == 0)) found = 1;
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
	return found;
}
int intr_ack_add(const char *key, const char *note)
{
	char p[700];
	if (!key || !*key || fpath(p, sizeof p, "intr-ack.tsv")) return -1;
	if (intr_ack_has(key)) return 0;
	FILE *f = fopen(p, "a");
	if (!f) return -1;
	char nt[160] = "";
	if (note) { snprintf(nt, sizeof nt, "%s", note); for (char *q = nt; *q; q++) if (*q == '\t' || *q == '\n') *q = ' '; }
	fprintf(f, "%s\t%ld\t%s\n", key, (long)time(NULL), nt);
	fclose(f);
	return 0;
}
int intr_ack_remove(const char *key)
{
	char p[700], tmp[720];
	if (fpath(p, sizeof p, "intr-ack.tsv")) return -1;
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	char *t = intr_slurp_max(p, 1 << 20, NULL);
	if (!t) return 0;
	FILE *f = fopen(tmp, "w");
	if (!f) { free(t); return -1; }
	size_t kl = strlen(key);
	for (char *l = t; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		if (*l && !(!strncmp(l, key, kl) && (l[kl] == '\t' || l[kl] == 0))) fprintf(f, "%s\n", l);
		if (!nl) break;
		l = nl + 1;
	}
	fclose(f); free(t);
	return rename(tmp, p);
}
int intr_ack_list(char (*keys)[96], int max)
{
	char p[700];
	if (fpath(p, sizeof p, "intr-ack.tsv")) return 0;
	char *t = intr_slurp_max(p, 1 << 20, NULL);
	if (!t) return 0;
	int n = 0;
	for (char *l = t; *l && n < max; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		char *tab = strchr(l, '\t');
		if (tab) *tab = 0;
		if (*l) snprintf(keys[n++], 96, "%s", l);
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
	return n;
}

static void base_path(char *out, size_t n, const char *name)
{
	char f[80];
	snprintf(f, sizeof f, "intr-base-%s.txt", name);
	if (fpath(out, n, f)) out[0] = 0;
}
int intr_base_has(const char *name)
{
	char p[700];
	base_path(p, sizeof p, name);
	return p[0] && access(p, F_OK) == 0;
}
int intr_base_contains(const char *name, const char *item)
{
	char p[700];
	base_path(p, sizeof p, name);
	if (!p[0]) return 0;
	char *t = intr_slurp_max(p, 8u << 20, NULL);
	if (!t) return 0;
	size_t il = strlen(item);
	int found = 0;
	for (char *l = t; *l && !found; ) {
		char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		if (len == il && !memcmp(l, item, il)) found = 1;
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
	return found;
}
void intr_base_save(const char *name, const char *const *items, int n)
{
	char p[700], tmp[720];
	base_path(p, sizeof p, name);
	if (!p[0]) return;
	snprintf(tmp, sizeof tmp, "%s.tmp.%d", p, (int)getpid());
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	for (int i = 0; i < n; i++) fprintf(f, "%s\n", items[i]);
	fclose(f);
	if (rename(tmp, p)) unlink(tmp);
}

/* ---------------------------------------------------------------- 歷史 */
int intr_hist_add(const IResult *r, int source)
{
	char p[700];
	if (fpath(p, sizeof p, "intr-hist.tsv")) return -1;
	FILE *f = fopen(p, "a");
	if (!f) return -1;
	fprintf(f, "%ld\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n", (long)(r->ts ? r->ts : time(NULL)), r->n_crit, r->n_high, r->n_med, r->n_low, r->verdict, r->deep, source);
	fclose(f);
	return 0;
}
int intr_hist_load(IHist **out, time_t since)
{
	char p[700];
	*out = NULL;
	if (fpath(p, sizeof p, "intr-hist.tsv")) return 0;
	char *t = intr_slurp_max(p, 4u << 20, NULL);
	if (!t) return 0;
	int n = 0, cap = 0;
	for (char *l = t; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		IHist h;
		long ts;
		if (sscanf(l, "%ld %d %d %d %d %d %d %d", &ts, &h.crit, &h.high, &h.med, &h.low, &h.verdict, &h.deep, &h.source) == 8 && ts >= since) {
			h.ts = ts;
			if (n == cap) { cap = cap ? cap * 2 : 32; *out = realloc(*out, (size_t)cap * sizeof **out); }
			(*out)[n++] = h;
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
	return n;
}
int intr_hist_last(IHist *h)
{
	IHist *v;
	int n = intr_hist_load(&v, 0);
	if (n) *h = v[n - 1];
	free(v);
	return n > 0;
}
