/* SPDX-License-Identifier: GPL-3.0-or-later */
/* util.c — 字串緩衝、路徑與輸入驗證、檔案讀寫、SHA-256、排除模式比對 */
#include "bk.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

void sb_init(Sb *s) { s->p = NULL; s->n = s->cap = 0; }
void sb_free(Sb *s) { free(s->p); s->p = NULL; s->n = s->cap = 0; }
static void sb_grow(Sb *s, size_t more)
{
	if (s->n + more + 1 <= s->cap) return;
	size_t c = s->cap ? s->cap : 256;
	while (c < s->n + more + 1) c *= 2;
	s->p = realloc(s->p, c);
	if (!s->p) abort();
	s->cap = c;
}
void sb_addn(Sb *s, const char *t, size_t n) { sb_grow(s, n); memcpy(s->p + s->n, t, n); s->n += n; s->p[s->n] = 0; }
void sb_add(Sb *s, const char *t) { sb_addn(s, t, strlen(t)); }
void sb_printf(Sb *s, const char *fmt, ...)
{
	va_list ap, ap2;
	va_start(ap, fmt); va_copy(ap2, ap);
	int n = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (n > 0) { sb_grow(s, (size_t)n); vsnprintf(s->p + s->n, (size_t)n + 1, fmt, ap2); s->n += (size_t)n; }
	va_end(ap2);
}
void sb_json_str(Sb *s, const char *t)
{
	sb_add(s, "\"");
	for (; *t; t++) {
		unsigned char c = (unsigned char)*t;
		if (c == '"' || c == '\\') { char b[3] = { '\\', (char)c, 0 }; sb_add(s, b); }
		else if (c == '\n') sb_add(s, "\\n");
		else if (c == '\t') sb_add(s, "\\t");
		else if (c == '\r') sb_add(s, "\\r");
		else if (c < 0x20) sb_printf(s, "\\u%04x", c);
		else sb_addn(s, (const char *)&c, 1);
	}
	sb_add(s, "\"");
}
void bk_cpy(char *dst, size_t n, const char *src)
{
	if (!n) return;
	if (!src) { dst[0] = 0; return; }
	size_t l = strlen(src);
	if (l >= n) {
		l = n - 1;
		while (l > 0 && ((unsigned char)src[l] & 0xC0) == 0x80) l--;   /* 不切斷 UTF-8 */
	}
	memmove(dst, src, l); dst[l] = 0;
}
time_t bk_now(void)
{
	const char *e = getenv("POMELO_BACKUP_NOW");
	if (e && *e) return (time_t)atol(e);
	return time(NULL);
}
const char *bk_home(void)
{
	const char *h = getenv("HOME");
	return h && *h ? h : "/";
}
const char *bk_root(void)
{
	const char *r = getenv("POMELO_BACKUP_ROOT");
	return r ? r : "";
}
char *bk_path(char *out, size_t n, const char *abs) { snprintf(out, n, "%s%s", bk_root(), abs); return out; }
static char *xdg(char *out, size_t n, const char *env, const char *fallback, const char *tail)
{
	const char *e = getenv(env);
	if (e && *e == '/') snprintf(out, n, "%s/%s", e, tail);
	else snprintf(out, n, "%s/%s/%s", bk_home(), fallback, tail);
	return out;
}
char *bk_cfgdir(char *out, size_t n) { return xdg(out, n, "XDG_CONFIG_HOME", ".config", "pomelo/backup"); }
char *bk_statedir(char *out, size_t n) { return xdg(out, n, "XDG_STATE_HOME", ".local/state", "pomelo/backup"); }
char *bk_cachedir(char *out, size_t n) { return xdg(out, n, "XDG_CACHE_HOME", ".cache", "pomelo/backup"); }
int bk_mkdir_p(const char *path, int mode)
{
	char b[BK_PATH + 8];
	bk_cpy(b, sizeof b, path);
	for (char *p = b + 1; *p; p++) {
		if (*p != '/') continue;
		*p = 0;
		if (mkdir(b, (mode_t)mode) && errno != EEXIST) return -1;
		*p = '/';
	}
	if (mkdir(b, (mode_t)mode) && errno != EEXIST) return -1;
	return 0;
}
/* 先寫同資料夾的暫存檔、fsync、再 rename：不會留下寫到一半的設定或紀錄 */
int bk_write_atomic(const char *path, const void *data, size_t n, int mode)
{
	char tmp[BK_PATH + 32];
	snprintf(tmp, sizeof tmp, "%s.tmp.%d", path, (int)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, mode);
	if (fd < 0) return -1;
	const char *p = data;
	size_t left = n;
	while (left) {
		ssize_t w = write(fd, p, left);
		if (w < 0) { if (errno == EINTR) continue; close(fd); unlink(tmp); return -1; }
		p += w; left -= (size_t)w;
	}
	if (fsync(fd)) { close(fd); unlink(tmp); return -1; }
	close(fd);
	if (rename(tmp, path)) { unlink(tmp); return -1; }
	return 0;
}
char *bk_read_file(const char *path, size_t max, size_t *len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return NULL;
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (size_t)st.st_size > max) { close(fd); return NULL; }
	char *b = malloc((size_t)st.st_size + 1);
	size_t got = 0;
	while (b && got < (size_t)st.st_size) {
		ssize_t r = read(fd, b + got, (size_t)st.st_size - got);
		if (r <= 0) break;
		got += (size_t)r;
	}
	close(fd);
	if (!b) return NULL;
	b[got] = 0;
	if (len) *len = got;
	return b;
}
int bk_is_dir(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }

void bk_fmt_bytes(unsigned long long v, char *out, size_t n)
{
	if (v >= (1ULL << 40)) snprintf(out, n, "%.1f TB", v / 1099511627776.0);
	else if (v >= (1ULL << 30)) snprintf(out, n, "%.1f GB", v / 1073741824.0);
	else if (v >= (1ULL << 20)) snprintf(out, n, "%.1f MB", v / 1048576.0);
	else if (v >= 1024) snprintf(out, n, "%.1f KB", v / 1024.0);
	else snprintf(out, n, "%llu B", v);
}
void bk_fmt_ago(time_t t, time_t now, char *out, size_t n)
{
	long d = (long)(now - t);
	if (!t) snprintf(out, n, "—");
	else if (d < 90) snprintf(out, n, "%s", _("剛剛"));
	else if (d < 5400) snprintf(out, n, _("%ld 分鐘前"), d / 60);
	else if (d < 129600) snprintf(out, n, _("%ld 小時前"), d / 3600);
	else snprintf(out, n, _("%ld 天前"), d / 86400);
}
void bk_fmt_date(time_t t, char *out, size_t n)
{
	struct tm tm;
	if (!t) { snprintf(out, n, "—"); return; }
	localtime_r(&t, &tm);
	strftime(out, n, "%Y-%m-%d %H:%M", &tm);
}

/* ------------------------------------------------------------ 輸入驗證 */
int bk_valid_id(const char *s)
{
	size_t l = strlen(s);
	if (l < 1 || l > 32) return 0;
	for (size_t i = 0; i < l; i++) {
		char c = s[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (c == '-' && i > 0))) return 0;
	}
	return 1;
}
int bk_valid_name(const char *s)
{
	size_t l = strlen(s);
	if (l < 1 || l >= 96) return 0;
	for (size_t i = 0; i < l; i++) if ((unsigned char)s[i] < 0x20 || s[i] == 0x7f) return 0;
	return 1;
}
int bk_valid_path(const char *s, char *err, size_t en)
{
	#define BAD(m) do { if (err) snprintf(err, en, "%s", m); return 0; } while (0)
	if (!s || !*s) BAD(_("路徑是空的"));
	if (s[0] != '/') BAD(_("必須是完整路徑（以 / 開頭）"));
	if (strlen(s) >= BK_PATH - 8) BAD(_("路徑太長"));
	if (!strcmp(s, "/")) BAD(_("不能使用根目錄"));
	for (const char *p = s; *p; p++) if ((unsigned char)*p < 0x20 || *p == 0x7f) BAD(_("路徑含有換行或控制字元"));
	const char *p = s;
	while (*p) {
		while (*p == '/') p++;
		const char *e = p;
		while (*e && *e != '/') e++;
		if (e - p == 2 && p[0] == '.' && p[1] == '.') BAD(_("路徑不能包含「..」"));
		p = e;
	}
	return 1;
	#undef BAD
}
int bk_valid_exclude(const char *s)
{
	size_t l = strlen(s);
	if (l < 1 || l >= BK_EXCLEN) return 0;
	if (strchr("+-!#;: ", s[0])) return 0;               /* rsync 規則前綴：不讓使用者的字串變成規則語法 */
	for (size_t i = 0; i < l; i++) if ((unsigned char)s[i] < 0x20 || s[i] == 0x7f) return 0;
	return 1;
}
int bk_valid_ssh_dest(const char *s)
{
	/* user@host:/path ；主機不得以 - 開頭（避免被當成 ssh 選項） */
	const char *at = strchr(s, '@');
	if (!at || at == s) return 0;
	for (const char *p = s; p < at; p++) if (!(isalnum((unsigned char)*p) || *p == '.' || *p == '_' || *p == '-')) return 0;
	if (s[0] == '-') return 0;
	const char *h = at + 1, *colon = strchr(h, ':');
	if (!colon || colon == h) return 0;
	if (h[0] == '-') return 0;
	for (const char *p = h; p < colon; p++) if (!(isalnum((unsigned char)*p) || *p == '.' || *p == '-')) return 0;
	return bk_valid_path(colon + 1, NULL, 0);
}
char *bk_realpath_loose(const char *p, char *out, size_t n)
{
	char tmp[PATH_MAX], rest[PATH_MAX];
	bk_cpy(rest, sizeof rest, p);
	char tail[PATH_MAX] = "";
	for (;;) {
		if (realpath(rest, tmp)) break;
		char *sl = strrchr(rest, '/');
		if (!sl) { bk_cpy(out, n, p); return out; }
		char t2[PATH_MAX];
		snprintf(t2, sizeof t2, "%s%s", sl, tail);
		bk_cpy(tail, sizeof tail, t2);
		if (sl == rest) { rest[1] = 0; } else *sl = 0;
	}
	size_t tl = strlen(tmp);
	if (tl > 1 && tmp[tl - 1] == '/') tmp[tl - 1] = 0;
	if (!strcmp(tmp, "/")) tmp[0] = 0;
	snprintf(out, n, "%s%s", tmp, tail);
	if (!out[0]) bk_cpy(out, n, "/");
	return out;
}
int bk_path_within(const char *child, const char *parent)
{
	char c[PATH_MAX], p[PATH_MAX];
	bk_realpath_loose(child, c, sizeof c);
	bk_realpath_loose(parent, p, sizeof p);
	size_t pl = strlen(p);
	if (pl > 1 && p[pl - 1] == '/') p[--pl] = 0;
	if (!strcmp(p, "/")) return 1;
	return !strncmp(c, p, pl) && (c[pl] == 0 || c[pl] == '/');
}

/* ------------------------------------------------------------ SHA-256 */
typedef struct { uint32_t h[8]; uint64_t len; unsigned char buf[64]; size_t bl; } Sha;
static const uint32_t K256[64] = {
	0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
	0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
	0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
	0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha_block(Sha *s, const unsigned char *b)
{
	uint32_t w[64], a, bb, c, d, e, f, g, h;
	for (int i = 0; i < 16; i++) w[i] = (uint32_t)b[i * 4] << 24 | (uint32_t)b[i * 4 + 1] << 16 | (uint32_t)b[i * 4 + 2] << 8 | b[i * 4 + 3];
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = s->h[0]; bb = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
	for (int i = 0; i < 64; i++) {
		uint32_t S1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25), ch = (e & f) ^ (~e & g), t1 = h + S1 + ch + K256[i] + w[i];
		uint32_t S0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22), mj = (a & bb) ^ (a & c) ^ (bb & c), t2 = S0 + mj;
		h = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
	}
	s->h[0] += a; s->h[1] += bb; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}
static void sha_init(Sha *s)
{
	static const uint32_t i0[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
	memcpy(s->h, i0, sizeof i0); s->len = 0; s->bl = 0;
}
static void sha_add(Sha *s, const void *d, size_t n)
{
	const unsigned char *p = d;
	s->len += n;
	while (n) {
		size_t k = 64 - s->bl; if (k > n) k = n;
		memcpy(s->buf + s->bl, p, k); s->bl += k; p += k; n -= k;
		if (s->bl == 64) { sha_block(s, s->buf); s->bl = 0; }
	}
}
static void sha_end(Sha *s, char out[65])
{
	uint64_t bits = s->len * 8;
	unsigned char pad = 0x80, z = 0;
	sha_add(s, &pad, 1);
	while (s->bl != 56) sha_add(s, &z, 1);
	unsigned char l[8];
	for (int i = 0; i < 8; i++) l[i] = (unsigned char)(bits >> (56 - 8 * i));
	sha_add(s, l, 8);
	for (int i = 0; i < 8; i++) snprintf(out + i * 8, 9, "%08x", s->h[i]);
}
int bk_sha256_bytes(const void *d, size_t n, char out[65]) { Sha s; sha_init(&s); sha_add(&s, d, n); sha_end(&s, out); return 0; }
void bk_sha256_file(const char *path, char out[65])
{
	out[0] = 0;
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) return;
	Sha s; sha_init(&s);
	static unsigned char buf[1 << 16];
	for (;;) {
		ssize_t r = read(fd, buf, sizeof buf);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) { if (r < 0) { close(fd); return; } break; }
		sha_add(&s, buf, (size_t)r);
	}
	close(fd);
	sha_end(&s, out);
}

/* ------------------------------------------------------------ 排除模式 */
/* 簡單萬用字元（* ? [..]），不用正規表示式。
 *   不含 / 的模式：比對路徑中任何一層的名稱（".cache" 會排除任何位置的 .cache 與其內容）
 *   含 / 的模式：開頭是 / 就從來源根目錄開始比；否則比對路徑尾端若干層
 * 路徑是相對於來源根目錄的（a/b/c）。 */
int bk_match_glob(const char *pat, const char *path)
{
	size_t pl = strlen(path);
	char *copy = strdup(path);
	if (!copy) return 0;
	int hit = 0, anchored = pat[0] == '/', hasslash = strchr(anchored ? pat + 1 : pat, '/') != NULL;
	const char *pp = anchored ? pat + 1 : pat;
	/* 對每個「到某層為止」的前綴比對（前綴比中就代表那一層的祖先被排除） */
	for (size_t end = 0; end <= pl && !hit; end++) {
		if (end != pl && copy[end] != '/') continue;
		if (end == 0) continue;
		char save = copy[end]; copy[end] = 0;
		if (anchored) hit = fnmatch(pp, copy, FNM_PATHNAME) == 0;
		else if (!hasslash) { const char *b = strrchr(copy, '/'); hit = fnmatch(pp, b ? b + 1 : copy, 0) == 0; }
		else {
			for (const char *s = copy; *s && !hit; s++) {
				if (s != copy && s[-1] != '/') continue;
				hit = fnmatch(pp, s, FNM_PATHNAME) == 0;
			}
		}
		copy[end] = save;
	}
	free(copy);
	return hit;
}
int bk_excluded(const BkPlan *p, const char *rel, int isdir)
{
	(void)isdir;
	for (int i = 0; i < p->nexcl; i++) if (bk_match_glob(p->excl[i], rel)) return 1;
	return 0;
}
void bk_default_excludes(char out[][BK_EXCLEN], int max, int *n)
{
	static const char *d[] = { ".cache", ".local/share/Trash", "node_modules", ".venv", "__pycache__", "*.tmp", "*.part",
		".local/share/containers", ".mozilla/firefox/*/cache2", ".config/*/Cache", ".config/*/Code Cache", ".config/*/GPUCache",
		"*.qcow2", "*.vdi", "*.vmdk", "/var/lib/docker" };
	int k = 0;
	for (size_t i = 0; i < LEN_(d) && k < max; i++) bk_cpy(out[k++], BK_EXCLEN, d[i]);
	*n = k;
}
char *bk_esc_arg(const char *s)
{
	Sb b; sb_init(&b); sb_add(&b, "'");
	for (; *s; s++) { if (*s == '\'') sb_add(&b, "'\\''"); else sb_addn(&b, s, 1); }
	sb_add(&b, "'");
	return b.p;
}
