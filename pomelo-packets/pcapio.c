/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pcapio.c — pcap（微秒／奈秒、大小端）與 pcapng（SHB、IDB、EPB、SPB、NRB、ISB、註解）的讀寫
 *
 * 全部自己實作。讀取時嚴格驗證區塊長度（防畸形檔案）：長度必須 ≥ 最小值、4 的倍數、不超過剩餘位元組、
 * 前後長度欄位一致；封包長度不得超過區塊。檔案用 mmap 唯讀映射，只建索引（每筆 32 位元組），不整檔載入。
 * .gz 用 zlib（執行時 dlopen libz.so.1，沒有就明說不支援），解壓到記憶體並設上限。 */
#include "pk.h"
#include <errno.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

void pk_cap_init(PkCap *c) { memset(c, 0, sizeof *c); pthread_mutex_init(&c->mu, NULL); }
void pk_cap_clear(PkCap *c)
{
	pthread_mutex_lock(&c->mu);
	if (c->mapped) { if (c->buf) munmap(c->buf, c->maplen); } else free(c->buf);
	c->buf = NULL; c->buflen = c->bufcap = c->maplen = 0; c->mapped = 0;
	free(c->rec); c->rec = NULL; c->n = c->cap = c->base = 0;
	for (int i = 0; i < c->ncom; i++) free(c->com[i].text);
	free(c->com); c->com = NULL; c->ncom = 0;
	c->dropped = 0; c->truncated = 0; c->path[0] = 0; c->linktype = 0;
	pthread_mutex_unlock(&c->mu);
}
void pk_cap_free(PkCap *c) { pk_cap_clear(c); pthread_mutex_destroy(&c->mu); }
const uint8_t *pk_data(const PkCap *c, size_t i) { return c->buf + c->rec[i].off; }

const char *pk_comment_get(const PkCap *c, uint32_t idx)
{
	for (int i = 0; i < c->ncom; i++) if (c->com[i].idx == idx) return c->com[i].text;
	return NULL;
}
void pk_comment_set(PkCap *c, uint32_t idx, const char *text)
{
	for (int i = 0; i < c->ncom; i++)
		if (c->com[i].idx == idx) {
			free(c->com[i].text);
			if (text && *text) c->com[i].text = strdup(text);
			else { c->com[i] = c->com[--c->ncom]; }
			return;
		}
	if (!text || !*text || c->ncom >= 100000) return;
	c->com = realloc(c->com, (size_t)(c->ncom + 1) * sizeof *c->com);
	c->com[c->ncom].idx = idx; c->com[c->ncom].text = strdup(text); c->ncom++;
}

static int rec_push(PkCap *c, uint64_t off, uint64_t ts, uint32_t cap, uint32_t len, int link)
{
	if (c->n >= PK_MAXREC) { c->truncated = 1; return -1; }
	if (c->n == c->cap) {
		size_t nc = c->cap ? c->cap * 2 : 1024;
		PkRec *r = realloc(c->rec, nc * sizeof *r);
		if (!r) { c->truncated = 1; return -1; }
		c->rec = r; c->cap = nc;
	}
	PkRec *r = &c->rec[c->n++];
	r->off = off; r->ts = ts; r->cap = cap; r->len = len; r->link = (uint16_t)link; r->flags = 0;
	return 0;
}

/* 即時擷取：把封包複製進記憶體緩衝 */
int pk_cap_add(PkCap *c, uint64_t ts_ns, const uint8_t *data, uint32_t cap, uint32_t len, int link)
{
	if (cap > PK_MAXPKT) cap = PK_MAXPKT;
	if (c->buflen + cap > c->bufcap) {
		size_t nc = c->bufcap ? c->bufcap * 2 : (1u << 20);
		while (nc < c->buflen + cap) nc *= 2;
		uint8_t *b = realloc(c->buf, nc);
		if (!b) return -1;
		c->buf = b; c->bufcap = nc;
	}
	memcpy(c->buf + c->buflen, data, cap);
	int r = rec_push(c, c->buflen, ts_ns, cap, len, link);
	if (r == 0) c->buflen += cap;
	if (!c->linktype) c->linktype = link;
	return r;
}
/* 環形緩衝：資料量超過 max_bytes 就丟掉最舊的封包（整批搬移，攤提成本很小） */
void pk_cap_ring_trim(PkCap *c, size_t max_bytes)
{
	if (c->mapped || c->buflen <= max_bytes + max_bytes / 4 || !c->n) return;
	size_t drop = 0, off = c->buflen - max_bytes;
	while (drop < c->n && c->rec[drop].off < off) drop++;
	if (!drop) return;
	size_t cut = drop < c->n ? c->rec[drop].off : c->buflen;
	memmove(c->buf, c->buf + cut, c->buflen - cut);
	c->buflen -= cut;
	memmove(c->rec, c->rec + drop, (c->n - drop) * sizeof *c->rec);
	c->n -= drop; c->base += drop;
	for (size_t i = 0; i < c->n; i++) c->rec[i].off -= cut;
	int k = 0;
	for (int i = 0; i < c->ncom; i++) {
		if (c->com[i].idx < drop) free(c->com[i].text);
		else { c->com[k] = c->com[i]; c->com[k].idx -= (uint32_t)drop; k++; }
	}
	c->ncom = k;
}

/* ------------------------------------------------------------------ 讀取 */
static uint16_t g16(const uint8_t *p, int be) { return be ? (uint16_t)(p[0] << 8 | p[1]) : (uint16_t)(p[1] << 8 | p[0]); }
static uint32_t g32(const uint8_t *p, int be) { return be ? (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3] : (uint32_t)p[3] << 24 | p[2] << 16 | p[1] << 8 | p[0]; }

static int parse_pcap(PkCap *c, int be, int nano)
{
	const uint8_t *b = c->buf; size_t n = c->buflen;
	if (n < 24) return -1;
	int link = (int)(g32(b + 20, be) & 0xfffffff);
	c->linktype = link;
	size_t p = 24;
	while (p + 16 <= n) {
		uint32_t sec = g32(b + p, be), sub = g32(b + p + 4, be), cap = g32(b + p + 8, be), len = g32(b + p + 12, be);
		if (cap > PK_MAXPKT || p + 16 + cap > n) { c->truncated = 1; break; }
		if (cap > len && len) { /* 不合理但不致命：以 cap 為準 */ len = cap; }
		uint64_t ts = (uint64_t)sec * 1000000000ull + (nano ? (uint64_t)(sub % 1000000000u) : (uint64_t)(sub % 1000000u) * 1000u);
		if (rec_push(c, p + 16, ts, cap, len, link)) break;
		p += 16 + cap;
	}
	if (p != n && !c->truncated) c->truncated = 1;
	return 0;
}

typedef struct { int link; uint32_t snap; uint64_t unit_ns_num; double mul; int pow2; } Ifc;     /* 時間戳單位 = 1/res 秒 */
static uint64_t ts_to_ns(uint64_t v, uint8_t res)
{
	if (res & 0x80) { int e = res & 0x7f; if (e > 62) e = 62; unsigned __int128 x = (unsigned __int128)v * 1000000000ull; return (uint64_t)(x >> e); }
	if (res > 18) return 0;
	uint64_t d = 1; for (int i = 0; i < res; i++) d *= 10;
	unsigned __int128 x = (unsigned __int128)v * 1000000000ull;
	return (uint64_t)(x / d);
}
static int parse_pcapng(PkCap *c)
{
	const uint8_t *b = c->buf; size_t n = c->buflen, p = 0;
	int be = 0; Ifc ifs[64]; uint8_t res[64]; int nif = 0;
	char *names_unused = NULL; (void)names_unused;
	int first_link = 0;
	while (p + 12 <= n) {
		uint32_t type = g32(b + p, be);
		if (type == 0x0A0D0D0A) {                          /* SHB：先看位元組序魔數 */
			if (p + 12 > n) break;
			uint32_t bom = g32(b + p + 8, 0);
			if (bom == 0x1A2B3C4D) be = 0; else if (bom == 0x4D3C2B1A) be = 1; else { c->truncated = 1; break; }
			nif = 0;
		}
		uint32_t tl = g32(b + p + 4, be);
		if (tl < 12 || (tl & 3) || tl > n - p || g32(b + p + tl - 4, be) != tl) { c->truncated = 1; break; }
		const uint8_t *body = b + p + 8; uint32_t bl = tl - 12;
		type = g32(b + p, be);
		if (type == 1 && bl >= 8) {                          /* IDB */
			if (nif < 64) {
				ifs[nif].link = g16(body, be); ifs[nif].snap = g32(body + 4, be); res[nif] = 6;
				uint32_t o = 8;
				while (o + 4 <= bl) {
					uint16_t oc = g16(body + o, be), ol = g16(body + o + 2, be);
					if (oc == 0) break;
					if (o + 4 + ol > bl) break;
					if (oc == 9 && ol >= 1) res[nif] = body[o + 4];
					o += 4 + ((ol + 3u) & ~3u);
				}
				if (!first_link) first_link = ifs[nif].link;
				nif++;
			}
		} else if (type == 6 && bl >= 20) {                  /* EPB */
			uint32_t ifid = g32(body, be), th = g32(body + 4, be), tlw = g32(body + 8, be), cap = g32(body + 12, be), len = g32(body + 16, be);
			if (cap > PK_MAXPKT || cap > bl - 20) { c->truncated = 1; p += tl; continue; }
			int link = ifid < (uint32_t)nif ? ifs[ifid].link : 1;
			uint8_t rs = ifid < (uint32_t)nif ? res[ifid] : 6;
			uint64_t ts = ts_to_ns(((uint64_t)th << 32) | tlw, rs);
			if (rec_push(c, (uint64_t)(body + 20 - b), ts, cap, len, link)) break;
			/* 選項：註解（opt 1） */
			uint32_t o = 20 + ((cap + 3u) & ~3u);
			while (o + 4 <= bl) {
				uint16_t oc = g16(body + o, be), ol = g16(body + o + 2, be);
				if (oc == 0 || o + 4 + ol > bl) break;
				if (oc == 1 && ol > 0 && ol < 1000) { char t[1001]; memcpy(t, body + o + 4, ol); t[ol] = 0; pk_comment_set(c, (uint32_t)(c->n - 1), t); }
				o += 4 + ((ol + 3u) & ~3u);
			}
		} else if (type == 3 && bl >= 4) {                   /* SPB：沒有時間戳 */
			uint32_t len = g32(body, be), cap = bl - 4;
			if (len < cap) cap = len;
			int link = nif ? ifs[0].link : 1;
			if (cap > PK_MAXPKT || rec_push(c, (uint64_t)(body + 4 - b), 0, cap, len, link)) break;
		}
		/* NRB（4）名稱解析、ISB（5）統計：讀取時略過（不影響封包解析），區塊長度仍已驗證 */
		p += tl;
	}
	if (p != n) c->truncated = 1;
	c->linktype = first_link ? first_link : 1;
	return 0;
}

/* gzip：用 zlib 的 inflateInit2（dlopen；沒有 libz 就回報不支援） */
static int gunzip_mem(const uint8_t *in, size_t n, uint8_t **out, size_t *outn, size_t limit)
{
	void *h = dlopen("libz.so.1", RTLD_NOW);
	if (!h) return -2;
	typedef struct { const uint8_t *next_in; unsigned avail_in; unsigned long total_in; uint8_t *next_out; unsigned avail_out; unsigned long total_out; char *msg; void *state; void *za, *zf, *op; int dt; unsigned long ad, rs; } ZS;
	int (*iinit)(ZS *, int, const char *, int) = dlsym(h, "inflateInit2_");
	int (*inf)(ZS *, int) = dlsym(h, "inflate");
	int (*iend)(ZS *) = dlsym(h, "inflateEnd");
	if (!iinit || !inf || !iend) { dlclose(h); return -2; }
	ZS z; memset(&z, 0, sizeof z);
	if (iinit(&z, 15 + 32, "1.2.11", (int)sizeof z)) { dlclose(h); return -1; }
	size_t cap = n * 4 + 65536, used = 0; uint8_t *o = malloc(cap);
	z.next_in = in; z.avail_in = (unsigned)(n > 0xffffffffu ? 0xffffffffu : n);
	int rc = 0;
	for (;;) {
		if (used == cap) { if (cap >= limit) { rc = -3; break; } cap *= 2; if (cap > limit) cap = limit; uint8_t *t = realloc(o, cap); if (!t) { rc = -3; break; } o = t; }
		z.next_out = o + used; z.avail_out = (unsigned)(cap - used > 0x40000000 ? 0x40000000 : cap - used);
		unsigned before = z.avail_out;
		int r = inf(&z, 0);
		used += before - z.avail_out;
		if (r == 1) break;                              /* Z_STREAM_END */
		if (r != 0 && r != -5) { rc = -1; break; }      /* -5 Z_BUF_ERROR：要更多輸出空間 */
		if (r == -5 && z.avail_in == 0) break;
	}
	iend(&z); dlclose(h);
	if (rc) { free(o); return rc; }
	*out = o; *outn = used;
	return 0;
}

int pk_open(PkCap *c, const char *path, char *err, size_t en)
{
	pk_cap_clear(c);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) { snprintf(err, en, _("無法開啟檔案：%s"), strerror(errno)); return -1; }
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); snprintf(err, en, _("不是一般檔案")); return -1; }
	if (st.st_size < 24) { close(fd); snprintf(err, en, _("檔案太小，不是封包擷取檔")); return -1; }
	void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (m == MAP_FAILED) { snprintf(err, en, _("無法映射檔案：%s"), strerror(errno)); return -1; }
	c->buf = m; c->buflen = c->maplen = (size_t)st.st_size; c->mapped = 1;
	snprintf(c->path, sizeof c->path, "%s", path);
	if (c->buf[0] == 0x1f && c->buf[1] == 0x8b) {
		uint8_t *o; size_t on;
		int r = gunzip_mem(c->buf, c->buflen, &o, &on, (size_t)2 << 30);
		if (r == -2) { snprintf(err, en, _("系統沒有 zlib（libz.so.1），不支援 .gz；請先解壓縮")); pk_cap_clear(c); return -1; }
		if (r) { snprintf(err, en, _("解壓縮失敗，或解壓後超過 2 GB 上限")); pk_cap_clear(c); return -1; }
		munmap(c->buf, c->maplen);
		c->buf = o; c->buflen = c->bufcap = on; c->mapped = 0; c->maplen = 0;
		snprintf(c->path, sizeof c->path, "%s", path);
		if (on < 24) { snprintf(err, en, _("解壓後太小")); pk_cap_clear(c); return -1; }
	}
	uint32_t magic = g32(c->buf, 0);
	int r = -1;
	if (magic == 0xa1b2c3d4 || magic == 0xa1b23c4d) r = parse_pcap(c, 0, magic == 0xa1b23c4d);
	else if (magic == 0xd4c3b2a1 || magic == 0x4d3cb2a1) r = parse_pcap(c, 1, magic == 0x4d3cb2a1);
	else if (magic == 0x0A0D0D0A) r = parse_pcapng(c);
	else { snprintf(err, en, _("不認得的檔案格式（只支援 pcap 與 pcapng）")); pk_cap_clear(c); return -1; }
	if (r) { snprintf(err, en, _("檔案損毀")); pk_cap_clear(c); return -1; }
	if (c->mapped) madvise(c->buf, c->buflen, MADV_SEQUENTIAL);
	snprintf(c->path, sizeof c->path, "%s", path);
	return 0;
}

/* ------------------------------------------------------------------ 寫入 */
static void p16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { p16(p, (uint16_t)v); p16(p + 2, (uint16_t)(v >> 16)); }
int pk_pcap_header(uint8_t *o, int link, int snaplen)
{
	p32(o, 0xa1b23c4d); p16(o + 4, 2); p16(o + 6, 4); p32(o + 8, 0); p32(o + 12, 0); p32(o + 16, (uint32_t)snaplen); p32(o + 20, (uint32_t)link);
	return 24;
}
size_t pk_pcap_rec(uint8_t *o, uint64_t ts, uint32_t cap, uint32_t len)
{
	p32(o, (uint32_t)(ts / 1000000000ull)); p32(o + 4, (uint32_t)(ts % 1000000000ull)); p32(o + 8, cap); p32(o + 12, len);
	return 16;
}
int pk_write(const PkCap *c, const char *path, const uint32_t *idx, size_t n, int fmt, int unused, char *err, size_t en)
{
	(void)unused;
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);     /* 擷取檔一律 0600 */
	if (fd < 0) { snprintf(err, en, _("無法寫入：%s"), strerror(errno)); return -1; }
	fchmod(fd, 0600);
	FILE *f = fdopen(fd, "wb");
	uint8_t h[64];
	int link = c->linktype ? c->linktype : 1;
	if (fmt == PK_FMT_PCAPNG) {
		/* SHB（含 shb_userappl 選項）＋ 每種 linktype 一個 IDB（奈秒） */
		uint8_t shb[28 + 24]; memset(shb, 0, sizeof shb);
		static const char app[] = "pomelo-packets";
		p32(shb, 0x0A0D0D0A); p32(shb + 4, 28 + 4 + 20 + 4 - 4 + 4); /* 稍後重算 */
		int o = 8; p32(shb + o, 0x1A2B3C4D); o += 4; p16(shb + o, 1); p16(shb + o + 2, 0); o += 4; p32(shb + o, 0xffffffff); p32(shb + o + 4, 0xffffffff); o += 8;
		p16(shb + o, 4); p16(shb + o + 2, (uint16_t)(sizeof app - 1)); o += 4; memcpy(shb + o, app, sizeof app - 1); o += (int)((sizeof app - 1 + 3) & ~3u);
		p16(shb + o, 0); p16(shb + o + 2, 0); o += 4;
		p32(shb + o, (uint32_t)(o + 4)); o += 4; p32(shb + 4, (uint32_t)o);
		fwrite(shb, 1, (size_t)o, f);
		int links[8], nl = 0;
		for (size_t i = 0; i < n; i++) {
			int l = c->rec[idx ? idx[i] : i].link, k;
			for (k = 0; k < nl; k++) if (links[k] == l) break;
			if (k == nl && nl < 8) links[nl++] = l;
		}
		if (!nl) links[nl++] = link;
		for (int k = 0; k < nl; k++) {
			uint8_t idb[40]; memset(idb, 0, sizeof idb);
			p32(idb, 1); p32(idb + 4, 32); p16(idb + 8, (uint16_t)links[k]); p32(idb + 12, 262144);
			p16(idb + 16, 9); p16(idb + 18, 1); idb[20] = 9; p16(idb + 24, 0); p16(idb + 26, 0); p32(idb + 28, 32);
			fwrite(idb, 1, 32, f);
		}
		for (size_t i = 0; i < n; i++) {
			uint32_t ix = idx ? idx[i] : (uint32_t)i;
			const PkRec *r = &c->rec[ix];
			int k; for (k = 0; k < nl; k++) if (links[k] == r->link) break;
			if (k == nl) k = 0;
			const char *cm = pk_comment_get(c, ix);
			uint32_t cl = cm ? (uint32_t)strlen(cm) : 0; if (cl > 900) cl = 900;
			uint32_t padc = (r->cap + 3u) & ~3u, opt = cl ? 4 + ((cl + 3u) & ~3u) + 4 : 0, tot = 32 + padc + opt;
			uint64_t t = r->ts;
			p32(h, 6); p32(h + 4, tot); p32(h + 8, (uint32_t)k); p32(h + 12, (uint32_t)(t >> 32)); p32(h + 16, (uint32_t)t); p32(h + 20, r->cap); p32(h + 24, r->len);
			fwrite(h, 1, 28, f); fwrite(c->buf + r->off, 1, r->cap, f);
			static const uint8_t z[4] = { 0 };
			fwrite(z, 1, padc - r->cap, f);
			if (cl) { p16(h, 1); p16(h + 2, (uint16_t)cl); fwrite(h, 1, 4, f); fwrite(cm, 1, cl, f); fwrite(z, 1, ((cl + 3u) & ~3u) - cl, f); p32(h, 0); fwrite(h, 1, 4, f); }
			p32(h, tot); fwrite(h, 1, 4, f);
		}
	} else {
		int nano = fmt == PK_FMT_PCAPNS;
		pk_pcap_header(h, link, 262144);
		if (!nano) p32(h, 0xa1b2c3d4);
		fwrite(h, 1, 24, f);
		for (size_t i = 0; i < n; i++) {
			const PkRec *r = &c->rec[idx ? idx[i] : i];
			if (r->link != link) continue;                              /* pcap 只能一種 linktype */
			pk_pcap_rec(h, r->ts, r->cap, r->len);
			if (!nano) p32(h + 4, (uint32_t)(r->ts % 1000000000ull / 1000));
			fwrite(h, 1, 16, f); fwrite(c->buf + r->off, 1, r->cap, f);
		}
	}
	int bad = ferror(f);
	if (fclose(f) || bad) { snprintf(err, en, _("寫入失敗")); return -1; }
	return 0;
}

/* gpg 對稱加密：密碼從管線傳給 gpg（不放在命令列），不經 shell；輸出 path.gpg，成功後刪除明文 */
int pk_encrypt_file(const char *path, const char *pass, char *err, size_t en)
{
	if (!pass || !*pass) { snprintf(err, en, _("沒有密碼")); return -1; }
	char out[600]; snprintf(out, sizeof out, "%s.gpg", path);
	int pf[2]; if (pipe(pf)) return -1;
	pid_t pid = fork();
	if (pid < 0) return -1;
	if (!pid) {
		dup2(pf[0], 3); close(pf[1]);
		int dn = open("/dev/null", O_RDWR); dup2(dn, 0); dup2(dn, 1); dup2(dn, 2);
		execlp("gpg", "gpg", "--batch", "--yes", "--pinentry-mode", "loopback", "--passphrase-fd", "3", "--symmetric", "--cipher-algo", "AES256", "-o", out, "--", path, (char *)NULL);
		_exit(127);
	}
	close(pf[0]);
	if (write(pf[1], pass, strlen(pass)) < 0) {}
	close(pf[1]);
	int st = 0; waitpid(pid, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { snprintf(err, en, WEXITSTATUS(st) == 127 ? _("系統沒有安裝 gpg，無法加密") : _("gpg 加密失敗")); return -1; }
	chmod(out, 0600); unlink(path);
	return 0;
}
