/* SPDX-License-Identifier: GPL-3.0-or-later */
/* util.c — 字串緩衝、原子寫檔、最小 JSON、執行外部指令（不經過 shell） */
#include "fw.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <ctype.h>
#include <math.h>

void sb_init(Sb *s) { s->p = NULL; s->n = s->cap = 0; }
void sb_free(Sb *s) { free(s->p); sb_init(s); }
static void sb_grow(Sb *s, size_t need)
{
	if (s->n + need + 1 <= s->cap) return;
	size_t c = s->cap ? s->cap : 256;
	while (c < s->n + need + 1) c *= 2;
	s->p = realloc(s->p, c);
	if (!s->p) abort();
	s->cap = c;
}
void sb_addn(Sb *s, const char *t, size_t n) { sb_grow(s, n); memcpy(s->p + s->n, t, n); s->n += n; s->p[s->n] = 0; }
void sb_add(Sb *s, const char *t) { sb_addn(s, t, strlen(t)); }
void sb_printf(Sb *s, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	char tmp[1024];
	int k = vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	if (k < 0) return;
	if ((size_t)k < sizeof tmp) { sb_addn(s, tmp, (size_t)k); return; }
	char *big = malloc((size_t)k + 1);
	va_start(ap, fmt);
	vsnprintf(big, (size_t)k + 1, fmt, ap);
	va_end(ap);
	sb_addn(s, big, (size_t)k);
	free(big);
}
void sb_json_str(Sb *s, const char *t)
{
	sb_add(s, "\"");
	for (const unsigned char *c = (const unsigned char *)t; *c; c++) {
		if (*c == '"' || *c == '\\') { char b[3] = { '\\', (char)*c, 0 }; sb_add(s, b); }
		else if (*c == '\n') sb_add(s, "\\n");
		else if (*c == '\t') sb_add(s, "\\t");
		else if (*c < 0x20) sb_printf(s, "\\u%04x", *c);
		else sb_addn(s, (const char *)c, 1);
	}
	sb_add(s, "\"");
}
void fw_cpy(char *dst, size_t n, const char *src)
{
	if (!n) return;
	size_t l = strlen(src);
	if (l >= n) l = n - 1;
	memcpy(dst, src, l);
	dst[l] = 0;
}
uint64_t fw_hash64(const char *s, size_t n, uint64_t h)
{
	if (!h) h = 1469598103934665603ULL;
	for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 1099511628211ULL; }
	return h;
}
int fw_mkdir_p(const char *path, int mode)
{
	char t[512];
	fw_cpy(t, sizeof t, path);
	for (char *p = t + 1; *p; p++)
		if (*p == '/') { *p = 0; if (mkdir(t, (mode_t)mode) && errno != EEXIST) return -1; *p = '/'; }
	if (mkdir(t, (mode_t)mode) && errno != EEXIST) return -1;
	return 0;
}
int fw_atomic_write(const char *path, const char *data, size_t len, int mode)
{
	char tmp[600];
	snprintf(tmp, sizeof tmp, "%s.tmp%d", path, (int)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, (mode_t)mode);
	if (fd < 0) return -1;
	size_t off = 0;
	while (off < len) { ssize_t w = write(fd, data + off, len - off); if (w < 0) { if (errno == EINTR) continue; close(fd); unlink(tmp); return -1; } off += (size_t)w; }
	fchmod(fd, (mode_t)mode);
	fsync(fd);
	close(fd);
	if (rename(tmp, path)) { unlink(tmp); return -1; }
	return 0;
}
char *fw_slurp(const char *path, size_t max, size_t *len)
{
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	size_t cap = 4096, n = 0;
	char *b = malloc(cap);
	for (;;) {
		if (n + 1 >= cap) { cap *= 2; b = realloc(b, cap); }
		size_t r = fread(b + n, 1, cap - n - 1, f);
		if (r == 0) break;
		n += r;
		if (n > max) { free(b); fclose(f); return NULL; }
	}
	fclose(f);
	b[n] = 0;
	if (len) *len = n;
	return b;
}
int fw_utf8_ok(const char *s)
{
	const unsigned char *p = (const unsigned char *)s;
	while (*p) {
		if (*p < 0x20 || *p == 0x7f) return 0;
		if (*p < 0x80) { p++; continue; }
		int k = (*p & 0xE0) == 0xC0 ? 1 : (*p & 0xF0) == 0xE0 ? 2 : (*p & 0xF8) == 0xF0 ? 3 : -1;
		if (k < 0) return 0;
		if (*p == 0xC0 || *p == 0xC1) return 0;
		for (int i = 1; i <= k; i++) if ((p[i] & 0xC0) != 0x80) return 0;
		p += k + 1;
	}
	return 1;
}

/* ------------------------------------------------------------ JSON */
typedef struct { const char *s, *e; int depth; char *err; size_t errn; int nodes; } JP;
static void jfail(JP *p, const char *m) { if (p->err && !p->err[0]) snprintf(p->err, p->errn, "%s", m); }
static void jws(JP *p) { while (p->s < p->e && (*p->s == ' ' || *p->s == '\n' || *p->s == '\t' || *p->s == '\r')) p->s++; }
static Jv *jnew(int t) { Jv *v = calloc(1, sizeof *v); v->t = t; return v; }
void jv_free(Jv *v)
{
	if (!v) return;
	free(v->s);
	for (int i = 0; i < v->cnt; i++) { jv_free(v->a[i]); if (v->k) free(v->k[i]); }
	free(v->a); free(v->k); free(v);
}
static char *jstr(JP *p)
{
	if (p->s >= p->e || *p->s != '"') { jfail(p, "預期字串"); return NULL; }
	p->s++;
	Sb b; sb_init(&b);
	while (p->s < p->e && *p->s != '"') {
		unsigned char c = (unsigned char)*p->s++;
		if (c < 0x20) { jfail(p, "字串含控制字元"); sb_free(&b); return NULL; }
		if (c == '\\') {
			if (p->s >= p->e) { jfail(p, "跳脫不完整"); sb_free(&b); return NULL; }
			char e = *p->s++;
			switch (e) {
			case 'n': sb_add(&b, "\n"); break; case 't': sb_add(&b, "\t"); break; case 'r': sb_add(&b, "\r"); break;
			case 'b': sb_add(&b, "\b"); break; case 'f': sb_add(&b, "\f"); break;
			case '"': case '\\': case '/': sb_addn(&b, &e, 1); break;
			case 'u': {
				if (p->e - p->s < 4) { jfail(p, "\\u 不完整"); sb_free(&b); return NULL; }
				unsigned cp = 0;
				for (int i = 0; i < 4; i++) { char h = p->s[i]; if (!isxdigit((unsigned char)h)) { jfail(p, "\\u 不是十六進位"); sb_free(&b); return NULL; } cp = cp * 16 + (unsigned)(isdigit((unsigned char)h) ? h - '0' : (tolower(h) - 'a' + 10)); }
				p->s += 4;
				char u[4]; int k = 0;
				if (cp < 0x80) u[k++] = (char)cp; else if (cp < 0x800) { u[k++] = (char)(0xC0 | cp >> 6); u[k++] = (char)(0x80 | (cp & 63)); }
				else { u[k++] = (char)(0xE0 | cp >> 12); u[k++] = (char)(0x80 | ((cp >> 6) & 63)); u[k++] = (char)(0x80 | (cp & 63)); }
				sb_addn(&b, u, (size_t)k);
				break; }
			default: jfail(p, "未知的跳脫"); sb_free(&b); return NULL;
			}
		} else sb_addn(&b, (const char *)&c, 1);
		if (b.n > 1 << 20) { jfail(p, "字串太長"); sb_free(&b); return NULL; }
	}
	if (p->s >= p->e) { jfail(p, "字串沒有結尾"); sb_free(&b); return NULL; }
	p->s++;
	if (!b.p) { b.p = strdup(""); }
	return b.p;
}
static Jv *jval(JP *p)
{
	jws(p);
	if (p->s >= p->e) { jfail(p, "資料提早結束"); return NULL; }
	if (++p->nodes > 2000000) { jfail(p, "節點太多"); return NULL; }
	char c = *p->s;
	if (c == '"') { char *s = jstr(p); if (!s) return NULL; Jv *v = jnew(J_STR); v->s = s; return v; }
	if (c == '{' || c == '[') {
		if (++p->depth > 16) { jfail(p, "巢狀太深"); return NULL; }
		int obj = c == '{';
		p->s++;
		Jv *v = jnew(obj ? J_OBJ : J_ARR);
		int cap = 0;
		jws(p);
		if (p->s < p->e && *p->s == (obj ? '}' : ']')) { p->s++; p->depth--; return v; }
		for (;;) {
			jws(p);
			char *k = NULL;
			if (obj) { k = jstr(p); if (!k) { jv_free(v); return NULL; } jws(p); if (p->s >= p->e || *p->s != ':') { jfail(p, "預期 :"); free(k); jv_free(v); return NULL; } p->s++; }
			Jv *e = jval(p);
			if (!e) { free(k); jv_free(v); return NULL; }
			if (v->cnt >= cap) { cap = cap ? cap * 2 : 8; v->a = realloc(v->a, (size_t)cap * sizeof *v->a); if (obj) v->k = realloc(v->k, (size_t)cap * sizeof *v->k); }
			v->a[v->cnt] = e;
			if (obj) v->k[v->cnt] = k;
			v->cnt++;
			jws(p);
			if (p->s < p->e && *p->s == ',') { p->s++; continue; }
			if (p->s < p->e && *p->s == (obj ? '}' : ']')) { p->s++; break; }
			jfail(p, "預期 , 或結尾"); jv_free(v); return NULL;
		}
		p->depth--;
		return v;
	}
	if (!strncmp(p->s, "true", 4) && p->e - p->s >= 4) { p->s += 4; Jv *v = jnew(J_BOOL); v->n = 1; return v; }
	if (!strncmp(p->s, "false", 5) && p->e - p->s >= 5) { p->s += 5; Jv *v = jnew(J_BOOL); return v; }
	if (!strncmp(p->s, "null", 4) && p->e - p->s >= 4) { p->s += 4; return jnew(J_NULL); }
	if (c == '-' || isdigit((unsigned char)c)) {
		char b[40]; int k = 0;
		while (p->s < p->e && k < 39 && (isdigit((unsigned char)*p->s) || strchr("+-.eE", *p->s))) b[k++] = *p->s++;
		b[k] = 0;
		char *end; double d = strtod(b, &end);
		if (*end || !isfinite(d)) { jfail(p, "數字格式不對"); return NULL; }
		Jv *v = jnew(J_NUM); v->n = d; return v;
	}
	jfail(p, "不認得的 JSON");
	return NULL;
}
Jv *jv_parse(const char *text, size_t len, char *err, size_t errn)
{
	JP p = { text, text + len, 0, err, errn, 0 };
	if (err && errn) err[0] = 0;
	Jv *v = jval(&p);
	if (!v) { if (err && errn && !err[0]) snprintf(err, errn, "JSON 錯誤"); return NULL; }
	jws(&p);
	if (p.s != p.e) { jv_free(v); if (err && errn) snprintf(err, errn, "JSON 後面還有多餘的資料"); return NULL; }
	return v;
}
const Jv *jv_get(const Jv *o, const char *key)
{
	if (!o || o->t != J_OBJ) return NULL;
	for (int i = 0; i < o->cnt; i++) if (!strcmp(o->k[i], key)) return o->a[i];
	return NULL;
}
const char *jv_str(const Jv *o, const char *key, const char *def) { const Jv *v = jv_get(o, key); return v && v->t == J_STR ? v->s : def; }
double jv_num(const Jv *o, const char *key, double def) { const Jv *v = jv_get(o, key); return v && (v->t == J_NUM || v->t == J_BOOL) ? v->n : def; }

/* ------------------------------------------------------------ 執行外部指令 */
int fw_run(char *const argv[], const char *input, char **out, size_t max, int timeout_s)
{
	int in[2] = { -1, -1 }, ou[2];
	if (out) *out = NULL;
	if (input && pipe2(in, O_CLOEXEC)) return -1;
	if (pipe2(ou, O_CLOEXEC)) return -1;
	pid_t pid = fork();
	if (pid < 0) return -1;
	if (pid == 0) {
		if (input) dup2(in[0], 0); else { int n = open("/dev/null", O_RDONLY); dup2(n, 0); }
		dup2(ou[1], 1); dup2(ou[1], 2);
		setenv("LC_ALL", "C", 1);
		setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(ou[1]);
	if (input) close(in[0]);
	Sb o; sb_init(&o);
	size_t ioff = 0, ilen = input ? strlen(input) : 0;
	if (input && ilen == 0) { close(in[1]); in[1] = -1; }
	time_t t0 = time(NULL);
	int rfd = ou[0];
	signal(SIGPIPE, SIG_IGN);
	while (rfd >= 0 || in[1] >= 0) {
		struct pollfd pf[2]; int np = 0, ri = -1, wi = -1;
		if (rfd >= 0) { ri = np; pf[np++] = (struct pollfd){ rfd, POLLIN, 0 }; }
		if (in[1] >= 0) { wi = np; pf[np++] = (struct pollfd){ in[1], POLLOUT, 0 }; }
		int pr = poll(pf, (nfds_t)np, 1000);
		if (pr < 0 && errno != EINTR) break;
		if (timeout_s > 0 && time(NULL) - t0 > timeout_s) { kill(pid, SIGKILL); break; }
		if (pr <= 0) continue;
		if (wi >= 0 && (pf[wi].revents & (POLLOUT | POLLERR | POLLHUP))) {
			ssize_t w = write(in[1], input + ioff, ilen - ioff);
			if (w > 0) ioff += (size_t)w;
			if (w < 0 || ioff >= ilen) { close(in[1]); in[1] = -1; }
		}
		if (ri >= 0 && (pf[ri].revents & (POLLIN | POLLHUP | POLLERR))) {
			char buf[8192];
			ssize_t r = read(rfd, buf, sizeof buf);
			if (r <= 0) { close(rfd); rfd = -1; }
			else if (o.n < max) sb_addn(&o, buf, (size_t)r);
		}
	}
	if (in[1] >= 0) close(in[1]);
	if (rfd >= 0) close(rfd);
	int st = 0;
	waitpid(pid, &st, 0);
	if (out) *out = o.p ? o.p : strdup(""); else sb_free(&o);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
