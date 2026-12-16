/* SPDX-License-Identifier: GPL-3.0-or-later */
/* store.c — 歷史儲存：單一文字檔 history.log，一行一筆，行首是 8 碼十六進位的 CRC32（算到行尾，不含換行）。
 *
 *   crc32 S 時間 欄位=值 …      採樣（指標）
 *   crc32 C 時間 …              完整體檢摘要
 *   crc32 R 時間 …              安全總覽摘要
 *
 * 為什麼不用 SQLite：一年份只有幾百行、整份讀進來不到 1 毫秒；自己的格式沒有新相依，壞一行不影響其他行。
 * 寫入：flock(history.lock) 之後 O_APPEND 一次 write 一整行（行本身 < 4 KB）；上一次寫到一半（沒有換行結尾）會先補換行。
 * 修剪／重建：讀入 → 丟掉過期與壞行 → 寫 tmp → fsync → rename，整個過程都在鎖裡，rename 之前舊檔不變。 */
#include "doctor.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

/* ---------------------------------------------------------------- 工具 */

unsigned dr_crc32(const char *s, size_t n)
{
	static unsigned tab[256];
	if (!tab[1]) for (unsigned i = 0; i < 256; i++) { unsigned c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1; tab[i] = c; }
	unsigned c = ~0u;
	for (size_t i = 0; i < n; i++) c = tab[(c ^ (unsigned char)s[i]) & 255] ^ (c >> 8);
	return ~c;
}

void dr_pct_enc(const char *s, char *out, size_t n)
{
	size_t o = 0;
	for (; *s && o + 4 < n; s++) {
		unsigned char c = *s;
		if (c <= 0x20 || c == '%' || c == ',' || c == '|' || c == '=' || c == ':' || c == ';' || c == 0x7f) o += snprintf(out + o, n - o, "%%%02X", c);
		else out[o++] = c;
	}
	out[o] = 0;
}

void dr_pct_dec(const char *s, char *out, size_t n)
{
	size_t o = 0;
	for (; *s && o + 1 < n; s++) {
		if (*s == '%' && s[1] && s[2]) { char h[3] = { s[1], s[2], 0 }; out[o++] = (char)strtol(h, NULL, 16); s += 2; }
		else out[o++] = *s;
	}
	out[o] = 0;
}

time_t dr_day_start(time_t t)
{
	struct tm tm;
	localtime_r(&t, &tm);
	tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
	tm.tm_isdst = -1;
	return mktime(&tm);
}

int dr_score_from(const int n[5])
{
	/* 100 分扣：問題 15、注意 5、提醒 1（最多扣 2）；最低 0 */
	int s = 100 - n[3] * 15 - n[2] * 5 - (n[1] > 2 ? 2 : n[1]);
	return s < 0 ? 0 : s;
}

const char *dr_level_name(int level)
{
	switch (level) { case 0: return _("沒有問題"); case 1: return _("提醒"); case 2: return _("注意"); default: return _("有問題"); }
}

const char *dr_root(void)
{
	const char *r = getenv("POMELO_DOCTOR_ROOT");
	return r ? r : "";
}

char *dr_path(char *buf, size_t n, const char *p)
{
	snprintf(buf, n, "%s%s", dr_root(), p);
	return buf;
}

char *dr_slurp(const char *path, size_t *len)
{
	FILE *f = fopen(path, "r");
	if (!f) return NULL;
	size_t cap = 4096, n = 0;
	char *b = malloc(cap + 1);
	for (;;) {
		size_t r = fread(b + n, 1, cap - n, f);
		n += r;
		if (n < cap) break;
		if (cap >= (8u << 20)) break;
		cap *= 2;
		b = realloc(b, cap + 1);
	}
	fclose(f);
	b[n] = 0;
	if (len) *len = n;
	return b;
}

const char *dr_dir(void)
{
	static char d[512];
	const char *e = getenv("POMELO_DOCTOR_DIR");
	if (e && *e) snprintf(d, sizeof d, "%s", e);
	else {
		const char *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
		if (x && *x) snprintf(d, sizeof d, "%s/pomelo/doctor", x);
		else if (h) snprintf(d, sizeof d, "%s/.local/share/pomelo/doctor", h);
		else return NULL;
	}
	char tmp[512];
	snprintf(tmp, sizeof tmp, "%s", d);
	for (char *p = tmp + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(tmp, 0700); *p = '/'; }
	mkdir(tmp, 0700);
	return d;
}

/* ---------------------------------------------------------------- 序列化 */

static void put(char *o, size_t n, size_t *p, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
#include <stdarg.h>
static void put(char *o, size_t n, size_t *p, const char *fmt, ...)
{
	if (*p >= n) return;
	va_list ap;
	va_start(ap, fmt);
	int r = vsnprintf(o + *p, n - *p, fmt, ap);
	va_end(ap);
	if (r > 0) *p += (size_t)r < n - *p ? (size_t)r : n - *p - 1;
}

void dr_sample_line(const DrSample *s, char *out, size_t n)
{
	size_t p = 0;
	put(out, n, &p, "S %ld", (long)s->ts);
	if (s->nmnt) {
		put(out, n, &p, " m=");
		for (int i = 0; i < s->nmnt; i++) {
			char e[160];
			dr_pct_enc(s->mnt[i].path, e, sizeof e);
			put(out, n, &p, "%s%s:%.0f:%.0f", i ? "," : "", e, s->mnt[i].total, s->mnt[i].avail);
		}
	}
	if (s->mem_total > 0) put(out, n, &p, " mem=%.0f:%.0f:%.0f:%.0f", s->mem_total, s->mem_avail, s->swap_total, s->swap_used);
	put(out, n, &p, " load=%.2f:%d", s->load1, s->ncpu);
	if (s->boot_s >= 0) put(out, n, &p, " boot=%.1f", s->boot_s);
	if (s->bat_health >= 0) put(out, n, &p, " bat=%.1f", s->bat_health);
	if (s->temp >= 0) put(out, n, &p, " temp=%.1f", s->temp);
	if (s->upd >= 0) put(out, n, &p, " upd=%d", s->upd);
	put(out, n, &p, " failed=%d", s->failed < 0 ? 0 : s->failed);
	if (s->pkgs >= 0) put(out, n, &p, " pkgs=%d", s->pkgs);
	if (s->risk >= 0) put(out, n, &p, " risk=%d", s->risk);
	if (s->kernel[0]) { char e[120]; dr_pct_enc(s->kernel, e, sizeof e); put(out, n, &p, " kernel=%s", e); }
	if (s->failed_names[0]) { char e[240]; dr_pct_enc(s->failed_names, e, sizeof e); put(out, n, &p, " fn=%s", e); }
	if (s->uptime_s > 0) put(out, n, &p, " up=%.0f", s->uptime_s);
	if (s->top[0]) { char e[240]; dr_pct_enc(s->top, e, sizeof e); put(out, n, &p, " top=%s", e); }
}

int dr_sample_parse(const char *body, DrSample *s)
{
	memset(s, 0, sizeof *s);
	s->boot_s = s->bat_health = s->temp = -1;
	s->upd = s->pkgs = s->risk = -1;
	if (body[0] != 'S' || body[1] != ' ') return -1;
	char *copy = strdup(body + 2), *sp = NULL;
	char *tok = strtok_r(copy, " ", &sp);
	if (!tok) { free(copy); return -1; }
	s->ts = atol(tok);
	if (s->ts < 1000000000) { free(copy); return -1; }
	while ((tok = strtok_r(NULL, " ", &sp))) {
		char *eq = strchr(tok, '=');
		if (!eq) continue;
		*eq = 0;
		const char *k = tok, *v = eq + 1;
		if (!strcmp(k, "m")) {
			char *vc = strdup(v), *sp2 = NULL;
			for (char *e = strtok_r(vc, ",", &sp2); e && s->nmnt < DR_MAXMNT; e = strtok_r(NULL, ",", &sp2)) {
				char *c1 = strchr(e, ':');
				if (!c1) continue;
				*c1 = 0;
				char *c2 = strchr(c1 + 1, ':');
				if (!c2) continue;
				*c2 = 0;
				dr_pct_dec(e, s->mnt[s->nmnt].path, sizeof s->mnt[0].path);
				s->mnt[s->nmnt].total = atof(c1 + 1);
				s->mnt[s->nmnt].avail = atof(c2 + 1);
				s->nmnt++;
			}
			free(vc);
		} else if (!strcmp(k, "mem")) sscanf(v, "%lf:%lf:%lf:%lf", &s->mem_total, &s->mem_avail, &s->swap_total, &s->swap_used);
		else if (!strcmp(k, "load")) sscanf(v, "%lf:%d", &s->load1, &s->ncpu);
		else if (!strcmp(k, "boot")) s->boot_s = atof(v);
		else if (!strcmp(k, "bat")) s->bat_health = atof(v);
		else if (!strcmp(k, "temp")) s->temp = atof(v);
		else if (!strcmp(k, "upd")) s->upd = atoi(v);
		else if (!strcmp(k, "failed")) s->failed = atoi(v);
		else if (!strcmp(k, "pkgs")) s->pkgs = atoi(v);
		else if (!strcmp(k, "risk")) s->risk = atoi(v);
		else if (!strcmp(k, "kernel")) dr_pct_dec(v, s->kernel, sizeof s->kernel);
		else if (!strcmp(k, "fn")) dr_pct_dec(v, s->failed_names, sizeof s->failed_names);
		else if (!strcmp(k, "up")) s->uptime_s = atof(v);
		else if (!strcmp(k, "top")) dr_pct_dec(v, s->top, sizeof s->top);
	}
	free(copy);
	return 0;
}

static void check_line(char type, const DrCheck *c, char *out, size_t n)
{
	size_t p = 0;
	put(out, n, &p, "%c %ld score=%d n=%d:%d:%d:%d:%d src=%d", type, (long)c->ts, c->score, c->n[0], c->n[1], c->n[2], c->n[3], c->n[4], c->source);
	if (c->nissue) {
		put(out, n, &p, " i=");
		for (int i = 0; i < c->nissue; i++) {
			char id[100], ti[360];
			dr_pct_enc(c->issue[i].id, id, sizeof id);
			dr_pct_enc(c->issue[i].title, ti, sizeof ti);
			put(out, n, &p, "%s%s:%d:%s", i ? "|" : "", id, c->issue[i].level, ti);
		}
	}
}

static int check_parse(const char *body, DrCheck *c)
{
	memset(c, 0, sizeof *c);
	char *copy = strdup(body + 2), *sp = NULL;
	char *tok = strtok_r(copy, " ", &sp);
	if (!tok) { free(copy); return -1; }
	c->ts = atol(tok);
	if (c->ts < 1000000000) { free(copy); return -1; }
	while ((tok = strtok_r(NULL, " ", &sp))) {
		char *eq = strchr(tok, '=');
		if (!eq) continue;
		*eq = 0;
		const char *k = tok, *v = eq + 1;
		if (!strcmp(k, "score")) c->score = atoi(v);
		else if (!strcmp(k, "n")) sscanf(v, "%d:%d:%d:%d:%d", &c->n[0], &c->n[1], &c->n[2], &c->n[3], &c->n[4]);
		else if (!strcmp(k, "src")) c->source = atoi(v);
		else if (!strcmp(k, "i")) {
			char *vc = strdup(v), *sp2 = NULL;
			for (char *e = strtok_r(vc, "|", &sp2); e && c->nissue < DR_MAXISS; e = strtok_r(NULL, "|", &sp2)) {
				char *c1 = strchr(e, ':');
				if (!c1) continue;
				*c1 = 0;
				char *c2 = strchr(c1 + 1, ':');
				if (!c2) continue;
				*c2 = 0;
				DrIssue *is = &c->issue[c->nissue++];
				dr_pct_dec(e, is->id, sizeof is->id);
				is->level = atoi(c1 + 1);
				dr_pct_dec(c2 + 1, is->title, sizeof is->title);
			}
			free(vc);
		}
	}
	free(copy);
	return 0;
}

/* ---------------------------------------------------------------- 檔案與鎖 */

static int lockfd(const char *dir)
{
	char p[600];
	snprintf(p, sizeof p, "%s/history.lock", dir);
	int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0) return -1;
	if (flock(fd, LOCK_EX) < 0) { close(fd); return -1; }
	return fd;
}

static int append_line(const char *dir, const char *body)
{
	char line[4200];
	int n = snprintf(line, sizeof line, "%08x %s\n", dr_crc32(body, strlen(body)), body);
	if (n <= 0 || n >= (int)sizeof line) return -1;
	int lk = lockfd(dir);
	if (lk < 0) return -1;
	char p[600];
	snprintf(p, sizeof p, "%s/history.log", dir);
	int fd = open(p, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
	int rc = -1;
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 && st.st_size > 0) {
			/* 上一次寫到一半：補一個換行，讓新的行不會接在壞行後面 */
			int rf = open(p, O_RDONLY | O_CLOEXEC);
			if (rf >= 0) {
				char last = '\n';
				if (pread(rf, &last, 1, st.st_size - 1) == 1 && last != '\n') { if (write(fd, "\n", 1) < 0) {} }
				close(rf);
			}
		}
		if (write(fd, line, n) == n) rc = 0;
		close(fd);
	}
	close(lk);
	return rc;
}

int dr_store_add_sample(const char *dir, const DrSample *s)
{
	char b[3000];
	dr_sample_line(s, b, sizeof b);
	return append_line(dir, b);
}
int dr_store_add_check(const char *dir, const DrCheck *c)
{
	char b[4000];
	check_line('C', c, b, sizeof b);
	return append_line(dir, b);
}
int dr_store_add_hard(const char *dir, const DrHardEv *e)
{
	char it[400], b[700];
	dr_pct_enc(e->items, it, sizeof it);
	snprintf(b, sizeof b, "H %ld act=%s by=%s ok=%d skip=%d fail=%d items=%s", (long)(e->ts ? e->ts : time(NULL)), e->act, e->by, e->ok, e->skip, e->fail, it[0] ? it : "-");
	return append_line(dir, b);
}
int dr_store_add_sec(const char *dir, const DrSec *r)
{
	char b[4000];
	check_line('R', r, b, sizeof b);
	return append_line(dir, b);
}

void dr_hist_free(DrHist *h)
{
	free(h->s); free(h->c); free(h->r); free(h->e);
	memset(h, 0, sizeof *h);
}

#define PUSH(arr, n, cap) do { if ((n) == (cap)) { (cap) = (cap) ? (cap) * 2 : 64; (arr) = realloc((arr), (cap) * sizeof *(arr)); } } while (0)

/* 解析一行（不含換行）；回傳 type 字元、0＝壞行；ok 時填入 h */
static int parse_into(DrHist *h, char *line, time_t since, time_t *tsout)
{
	size_t len = strlen(line);
	if (len < 12 || line[8] != ' ') return 0;
	char hex[9];
	memcpy(hex, line, 8);
	hex[8] = 0;
	char *end;
	unsigned want = (unsigned)strtoul(hex, &end, 16);
	if (*end) return 0;
	const char *body = line + 9;
	if (dr_crc32(body, strlen(body)) != want) return 0;
	if (body[1] != ' ') return 0;
	char t = body[0];
	if (t != 'S' && t != 'C' && t != 'R' && t != 'H') return 'x';   /* 不認得的類型：校驗碼是對的，保留但不載入 */
	if (tsout) *tsout = atol(body + 2);
	if (h) {
		time_t ts = atol(body + 2);
		if (ts < since) return t;
		if (t == 'H') {
			PUSH(h->e, h->ne, h->ce);
			DrHardEv *e = &h->e[h->ne];
			memset(e, 0, sizeof *e);
			e->ts = ts;
			char it[200] = "";
			if (sscanf(body + 2, "%*s act=%11s by=%7s ok=%d skip=%d fail=%d items=%199s", e->act, e->by, &e->ok, &e->skip, &e->fail, it) < 5) return 0;
			dr_pct_dec(it, e->items, sizeof e->items);
			h->ne++;
		}
		else if (t == 'S') { PUSH(h->s, h->ns, h->cs); if (dr_sample_parse(body, &h->s[h->ns]) == 0) h->ns++; else return 0; }
		else if (t == 'C') { PUSH(h->c, h->nc, h->cc); if (check_parse(body, &h->c[h->nc]) == 0) h->nc++; else return 0; }
		else { PUSH(h->r, h->nr, h->cr); if (check_parse(body, &h->r[h->nr]) == 0) h->nr++; else return 0; }
	}
	return t;
}

static int cmp_s(const void *a, const void *b) { time_t x = ((const DrSample *)a)->ts, y = ((const DrSample *)b)->ts; return x < y ? -1 : x > y; }
static int cmp_c(const void *a, const void *b) { time_t x = ((const DrCheck *)a)->ts, y = ((const DrCheck *)b)->ts; return x < y ? -1 : x > y; }

int dr_store_load(const char *dir, DrHist *h, time_t since)
{
	memset(h, 0, sizeof *h);
	char p[600];
	snprintf(p, sizeof p, "%s/history.log", dir);
	size_t len = 0;
	char *buf = dr_slurp(p, &len);
	if (!buf) return 0;
	h->bytes = (long)len;
	int good = 0;
	for (char *l = buf; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		if (*l) {
			if (parse_into(h, l, since, NULL)) good++; else h->bad_lines++;
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(buf);
	if (!good && h->bad_lines > 0 && len > 0) {
		/* 整個檔都壞了（被別的東西覆寫、磁碟錯誤）：留一份 .bad 供查看，重新開始 */
		int lk = lockfd(dir);
		char b[640];
		snprintf(b, sizeof b, "%s.bad", p);
		if (lk >= 0) { rename(p, b); close(lk); }
		return 0;
	}
	qsort(h->s, h->ns, sizeof *h->s, cmp_s);
	qsort(h->c, h->nc, sizeof *h->c, cmp_c);
	qsort(h->r, h->nr, sizeof *h->r, cmp_c);
	return good;
}

typedef struct { char *line; time_t ts; } Ln;
static int cmp_ln(const void *a, const void *b) { time_t x = ((const Ln *)a)->ts, y = ((const Ln *)b)->ts; return x < y ? -1 : x > y; }

int dr_store_prune(const char *dir, int keep_days, long max_bytes, time_t now)
{
	int lk = lockfd(dir);
	if (lk < 0) return -1;
	char p[600], tmp[640];
	snprintf(p, sizeof p, "%s/history.log", dir);
	snprintf(tmp, sizeof tmp, "%s.tmp.%d", p, (int)getpid());
	size_t len = 0;
	char *buf = dr_slurp(p, &len);
	if (!buf) { close(lk); return 0; }
	Ln *v = NULL;
	int n = 0, cap = 0, dropped = 0;
	time_t cut = now - (time_t)keep_days * DR_DAY;
	for (char *l = buf; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		if (*l) {
			time_t ts = 0;
			int t = parse_into(NULL, l, 0, &ts);
			if (t == 'x') ts = now;
			if (!t || (t != 'x' && ts < cut)) dropped++;
			else { PUSH(v, n, cap); v[n].line = l; v[n].ts = ts; n++; }
		}
		if (!nl) break;
		l = nl + 1;
	}
	qsort(v, n, sizeof *v, cmp_ln);
	/* 大小上限：從最舊的開始丟 */
	long total = 0;
	for (int i = 0; i < n; i++) total += (long)strlen(v[i].line) + 1;
	int first = 0;
	while (max_bytes > 0 && total > max_bytes && first < n - 1) { total -= (long)strlen(v[first].line) + 1; first++; dropped++; }
	int rc = dropped;
	if (dropped == 0) { free(v); free(buf); close(lk); return 0; }
	FILE *f = fopen(tmp, "w");
	if (!f) rc = -1;
	else {
		for (int i = first; i < n; i++) { fputs(v[i].line, f); fputc('\n', f); }
		fflush(f);
		fsync(fileno(f));
		if (fclose(f) != 0 || rename(tmp, p) != 0) { rc = -1; unlink(tmp); }
	}
	free(v);
	free(buf);
	close(lk);
	return rc;
}

int dr_hist_oldest(const char *dir, time_t *ts)
{
	char p[600];
	snprintf(p, sizeof p, "%s/history.log", dir);
	FILE *f = fopen(p, "r");
	if (!f) return -1;
	char line[4200];
	time_t best = 0;
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = 0;
		time_t t = 0;
		if (parse_into(NULL, line, 0, &t) && t && (!best || t < best)) best = t;
	}
	fclose(f);
	if (!best) return -1;
	*ts = best;
	return 0;
}

/* ---------------------------------------------------------------- last-check.tsv */

static void esc_to(FILE *f, const char *s)
{
	for (; *s; s++) { if (*s == '\n') fputs("\\n", f); else if (*s == '\t') fputs("\\t", f); else if (*s == '\\') fputs("\\\\", f); else fputc(*s, f); }
}
static void unesc(char *s)
{
	char *o = s;
	for (; *s; s++) {
		if (*s == '\\' && s[1] == 'n') { *o++ = '\n'; s++; }
		else if (*s == '\\' && s[1] == 't') { *o++ = '\t'; s++; }
		else if (*s == '\\' && s[1] == '\\') { *o++ = '\\'; s++; }
		else *o++ = *s;
	}
	*o = 0;
}

int dr_store_save_items(const char *dir, const DrItem *it, int n, time_t ts)
{
	char p[600], tmp[640];
	snprintf(p, sizeof p, "%s/last-check.tsv", dir);
	snprintf(tmp, sizeof tmp, "%s.tmp.%d", p, (int)getpid());
	FILE *f = fopen(tmp, "w");
	if (!f) return -1;
	fprintf(f, "#%ld\n", (long)ts);
	for (int i = 0; i < n; i++) {
		fprintf(f, "%s\t%d\t", it[i].id, it[i].level);
		esc_to(f, it[i].title); fputc('\t', f);
		esc_to(f, it[i].detail); fputc('\t', f);
		esc_to(f, it[i].advice); fputc('\t', f);
		fprintf(f, "%s\t", it[i].fix);
		esc_to(f, it[i].fix_arg); fputc('\t', f);
		esc_to(f, it[i].fix_label); fputc('\n', f);
	}
	fflush(f);
	fsync(fileno(f));
	if (fclose(f) || rename(tmp, p)) { unlink(tmp); return -1; }
	return 0;
}

int dr_store_load_items(const char *dir, DrItem **out, time_t *ts)
{
	char p[600];
	snprintf(p, sizeof p, "%s/last-check.tsv", dir);
	char *buf = dr_slurp(p, NULL);
	*out = NULL;
	if (!buf) return 0;
	int n = 0, cap = 0;
	DrItem *v = NULL;
	for (char *l = buf; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		if (*l == '#') { if (ts) *ts = atol(l + 1); }
		else if (*l) {
			char *f[8];
			int k = 0;
			char *q = l;
			while (k < 8) { f[k++] = q; char *t = strchr(q, '\t'); if (!t) break; *t = 0; q = t + 1; }
			if (k == 8) {
				PUSH(v, n, cap);
				DrItem *it = &v[n++];
				memset(it, 0, sizeof *it);
				snprintf(it->id, sizeof it->id, "%s", f[0]);
				it->level = atoi(f[1]);
				for (int i = 2; i < 8; i++) unesc(f[i]);
				snprintf(it->title, sizeof it->title, "%s", f[2]);
				snprintf(it->detail, sizeof it->detail, "%s", f[3]);
				snprintf(it->advice, sizeof it->advice, "%s", f[4]);
				snprintf(it->fix, sizeof it->fix, "%s", f[5]);
				snprintf(it->fix_arg, sizeof it->fix_arg, "%s", f[6]);
				snprintf(it->fix_label, sizeof it->fix_label, "%s", f[7]);
			}
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(buf);
	*out = v;
	return n;
}
