/* SPDX-License-Identifier: GPL-3.0-or-later */
/* logview.c — 日誌檢視器的引擎：來源偵測、串流建立索引、篩選、全文搜尋、匯出
 *
 * 設計重點（效能預算）：
 *  - 不預載：開啟分頁只畫畫面；進入分頁才呼叫 intr_view_load。
 *  - 不把日誌讀進記憶體：每一行只在索引裡留 24 位元組（時間、等級、事件類別、程式、來源檔與偏移）。
 *    文字行留在原來的日誌檔（以固定大小的視窗 pread 讀）；journald 的 JSON 正規化成一行文字後存到磁碟暫存檔
 *    （建立後立刻 unlink，行程結束就消失）。索引有上限（預設 200 萬行 ≈ 48 MB），超過就丟掉最舊的並標示「已截斷」。
 *  - 搜尋是對符合其他條件的行逐行掃描（子字串、不分大小寫；不用正規表示式，沒有 ReDoS 問題）。
 *  - 只在使用者要求時才讀；即時追蹤（follow）用 inotify 與 journalctl -f，閒置不輪詢。 */
#define _GNU_SOURCE
#include "intr.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <signal.h>

#define WIN (1 << 20)
#define MAXLINE 4000
#define MAXSRC 24
#define DEFAULT_MAX 2000000

typedef struct { uint32_t ts; uint16_t unit, cls; uint64_t off; uint32_t len; uint8_t src, level; uint16_t pid_lo; } Ent;   /* 24 位元組 */
enum { SK_SYSLOG, SK_DPKG, SK_DNF, SK_JOURNAL, SK_UTMPBIN, SK_UTMPTXT, SK_DMESG, SK_CACHE };
#define CLS_ROOT 0x4000u
#define CLS_NEWIP 0x8000u
#define CLS_MASK (EV_ALL)

typedef struct {
	int id, kind, fd, owns_fd;
	char path[INTR_PATH];
	off_t size;
	time_t mtime;
	char *win; off_t wbase; size_t wlen;
	off_t pos;               /* 即時追蹤：已讀到哪裡 */
	long nlines;
} VSrc;

struct IView {
	VSrc src[MAXSRC]; int nsrc;
	Ent *e; long n, cap;
	long *view; long nview, viewcap;
	char (*units)[48]; int nunits; int *uhash; int uhcap;
	long ev_count[EV_N]; long lvl_count[3];
	int truncated; long maxlines;
	int jpartial; long jlines;   /* journald：是否只讀了最近的一部分、讀到幾行 */
	IFilter flt;
	char admin_dir[INTR_PATH];
	/* 即時追蹤 */
	int inofd; int jpid, jfd; char jbuf[1 << 16]; size_t jbl;
	int cfd[LS_N], csrc[LS_N]; off_t cpos[LS_N];   /* 各來源（journald、wtmp、btmp、dmesg）正規化後的文字暫存檔 */
	/* 目前時區快取（傳統格式日期轉換） */
	int tz_key; time_t tz_base;
};

static int open_cache(IView *v, int id);

/* ---------------------------------------------------------------- 來源偵測 */

static const struct { int id; const char *name, *path, *label; } SRC[] = {
	{ LS_JOURNAL, "journal", "", N_("系統日誌（journald）") },
	{ LS_AUTH, "auth", "/var/log/auth.log", N_("登入與驗證（auth.log）") },
	{ LS_SECURE, "secure", "/var/log/secure", N_("登入與驗證（secure）") },
	{ LS_SYSLOG, "syslog", "/var/log/syslog", N_("系統訊息（syslog）") },
	{ LS_MESSAGES, "messages", "/var/log/messages", N_("系統訊息（messages）") },
	{ LS_KERN, "kern", "/var/log/kern.log", N_("核心訊息（kern.log）") },
	{ LS_DPKG, "dpkg", "/var/log/dpkg.log", N_("套件紀錄（dpkg）") },
	{ LS_DNF, "dnf", "/var/log/dnf.rpm.log", N_("套件紀錄（dnf）") },
	{ LS_UFW, "ufw", "/var/log/ufw.log", N_("防火牆紀錄（ufw）") },
	{ LS_CRON, "cron", "/var/log/cron", N_("排程紀錄（cron）") },
	{ LS_DMESG, "dmesg", "", N_("核心環形緩衝（dmesg）") },
	{ LS_WTMP, "wtmp", "/var/log/wtmp", N_("登入紀錄（wtmp）") },
	{ LS_BTMP, "btmp", "/var/log/btmp", N_("失敗登入（btmp）") },
	{ LS_AUDIT, "audit", "/var/log/audit/audit.log", N_("稽核紀錄（audit）") },
};

const char *intr_source_name(int id) { for (size_t i = 0; i < LEN(SRC); i++) if (SRC[i].id == id) return SRC[i].name; return ""; }

int intr_sources(ISource *out, int max)
{
	int n = 0;
	for (size_t i = 0; i < LEN(SRC) && n < max; i++) {
		ISource *s = &out[n];
		memset(s, 0, sizeof *s);
		s->id = SRC[i].id;
		snprintf(s->name, sizeof s->name, "%s", SRC[i].name);
		snprintf(s->label, sizeof s->label, "%s", _(SRC[i].label));
		if (SRC[i].path[0]) {
			intr_R(s->path, sizeof s->path, SRC[i].path);
			struct stat st;
			if (stat(s->path, &st) == 0 && S_ISREG(st.st_mode)) { if (access(s->path, R_OK) == 0) s->avail = 1; else s->need_admin = 1; }
		} else if (SRC[i].id == LS_JOURNAL) {
			if (getenv("POMELO_INTR_JOURNAL") || (!*dr_root() && dr_have("journalctl"))) s->avail = 1;
			if (s->avail && !getenv("POMELO_INTR_JOURNAL")) {
				/* 一般使用者讀不到系統 journal（不在 adm／systemd-journal 群組）時，journalctl 只會給使用者自己的；標示需要管理員 */
				if (geteuid() != 0 && access("/var/log/journal", R_OK | X_OK) != 0 && access("/run/log/journal", R_OK | X_OK) != 0) s->need_admin = 1;
			}
		} else if (SRC[i].id == LS_DMESG) {
			if (getenv("POMELO_INTR_DMESG") || (!*dr_root() && dr_have("dmesg"))) s->avail = 1;
		}
		n++;
	}
	return n;
}

/* ---------------------------------------------------------------- 索引 */

static int unit_id(IView *v, const char *u)
{
	if (!u[0]) return 0;
	if (!v->uhash) { v->uhcap = 4096; v->uhash = malloc((size_t)v->uhcap * sizeof(int)); memset(v->uhash, -1, (size_t)v->uhcap * sizeof(int)); v->units = realloc(v->units, 64 * 48); v->nunits = 1; v->units[0][0] = 0; }
	uint32_t h = 2166136261u;
	for (const char *p = u; *p; p++) { h ^= (unsigned char)*p; h *= 16777619u; }
	uint32_t i = h & (uint32_t)(v->uhcap - 1);
	while (v->uhash[i] >= 0) { if (!strcmp(v->units[v->uhash[i]], u)) return v->uhash[i]; i = (i + 1) & (uint32_t)(v->uhcap - 1); }
	if (v->nunits >= 4000) return 0;
	if (v->nunits % 64 == 0) v->units = realloc(v->units, (size_t)(v->nunits + 64) * 48);
	snprintf(v->units[v->nunits], 48, "%s", u);
	v->uhash[i] = v->nunits;
	return v->nunits++;
}

static void add_ent(IView *v, int si, uint64_t off, uint32_t len, time_t ts, int level, const char *ident, unsigned cls)
{
	if (ts < 0) ts = 0;
	if (v->flt.from && ts < v->flt.from) return;
	if (v->flt.until && ts > v->flt.until) return;
	if (v->n >= v->maxlines) {
		/* 丟掉最舊的 1/4（截斷）；索引固定上限 */
		long drop = v->maxlines / 4;
		memmove(v->e, v->e + drop, (size_t)(v->n - drop) * sizeof *v->e);
		v->n -= drop;
		v->truncated = 1;
	}
	if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 65536; if (v->cap > v->maxlines + 16) v->cap = v->maxlines + 16; v->e = realloc(v->e, (size_t)v->cap * sizeof *v->e); }
	Ent *x = &v->e[v->n++];
	x->ts = (uint32_t)ts; x->unit = (uint16_t)unit_id(v, ident); x->cls = (uint16_t)cls; x->off = off; x->len = len > MAXLINE ? MAXLINE : len;
	x->src = (uint8_t)si; x->level = (uint8_t)level; x->pid_lo = 0;
	v->src[si].nlines++;
}

/* 民用日期 → 天數（Howard Hinnant） */
static long days_civil(int y, int m, int d)
{
	y -= m <= 2;
	long era = (y >= 0 ? y : y - 399) / 400;
	unsigned yoe = (unsigned)(y - era * 400);
	unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2) / 5 + (unsigned)d - 1;
	unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + (long)doe - 719468;
}

static int dig2(const char *p) { return (p[0] - '0') * 10 + (p[1] - '0'); }
static int isd(char c) { return c >= '0' && c <= '9'; }

/* 解析行首時間；回傳訊息起點（時間與主機名稱之後）；失敗 NULL。year_hint＝傳統格式用的年份 */
static const char *parse_ts(IView *v, const char *l, size_t len, int year_hint, time_t *out)
{
	if (len >= 20 && isd(l[0]) && isd(l[1]) && isd(l[2]) && isd(l[3]) && l[4] == '-' && isd(l[5]) && l[7] == '-' && (l[10] == 'T' || l[10] == ' ') && l[13] == ':' && l[16] == ':') {
		int y = (l[0] - '0') * 1000 + (l[1] - '0') * 100 + (l[2] - '0') * 10 + (l[3] - '0');
		long t = days_civil(y, dig2(l + 5), dig2(l + 8)) * 86400 + dig2(l + 11) * 3600 + dig2(l + 14) * 60 + dig2(l + 17);
		const char *p = l + 19;
		if (*p == '.' || *p == ',') { p++; while (isd(*p)) p++; }
		long off = 0;
		int hasz = 0;
		if (*p == 'Z') { hasz = 1; p++; }
		else if ((*p == '+' || *p == '-') && isd(p[1]) && isd(p[2])) {
			int sign = *p == '-' ? -1 : 1;
			int oh = dig2(p + 1), om = 0;
			if (p[3] == ':' && isd(p[4])) { om = dig2(p + 4); p += 6; }
			else if (isd(p[3])) { om = dig2(p + 3); p += 5; }
			else p += 3;
			off = sign * (oh * 3600 + om * 60);
			hasz = 1;
		}
		if (hasz) *out = (time_t)(t - off);
		else {
			struct tm tm = { .tm_year = y - 1900, .tm_mon = dig2(l + 5) - 1, .tm_mday = dig2(l + 8), .tm_hour = dig2(l + 11), .tm_min = dig2(l + 14), .tm_sec = dig2(l + 17), .tm_isdst = -1 };
			*out = mktime(&tm);
		}
		while (*p == ' ') p++;
		const char *q = p;
		while (*q && *q != ' ' && (size_t)(q - l) < len) q++;
		while (*q == ' ') q++;
		return (size_t)(q - l) > len ? l + len : q;
	}
	static const char *mon[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
	if (len >= 15 && l[3] == ' ' && isupper((unsigned char)l[0])) {
		int mo = -1;
		for (int i = 0; i < 12; i++) if (!memcmp(l, mon[i], 3)) mo = i;
		if (mo < 0) return NULL;
		int d = (l[4] == ' ' ? 0 : (l[4] - '0') * 10) + (l[5] - '0');
		if (!isd(l[5]) || l[6] != ' ' || l[9] != ':' || l[12] != ':') return NULL;
		int h = dig2(l + 7), mi = dig2(l + 10), se = dig2(l + 13);
		int key = (mo * 32 + d) * 24 + h + year_hint * 100000;
		if (v->tz_key != key) {
			struct tm tm = { .tm_year = year_hint - 1900, .tm_mon = mo, .tm_mday = d, .tm_hour = h, .tm_isdst = -1 };
			v->tz_base = mktime(&tm);
			v->tz_key = key;
		}
		*out = v->tz_base + mi * 60 + se;
		const char *q = l + 15;
		while (*q == ' ') q++;
		while (*q && *q != ' ' && (size_t)(q - l) < len) q++;   /* 主機名稱 */
		while (*q == ' ') q++;
		return (size_t)(q - l) > len ? l + len : q;
	}
	return NULL;
}

static void ident_of(const char *m, size_t len, char *out, size_t n)
{
	size_t k = 0;
	while (k < len && k + 1 < n && m[k] != '[' && m[k] != ':' && m[k] != ' ') { out[k] = m[k]; k++; }
	out[k] = 0;
	/* 後面不是 [ 或 : 就不是程式名稱（例如沒有程式名稱的行） */
	if (k >= len || (m[k] != '[' && m[k] != ':')) out[0] = 0;
}

static int cls_of(const char *ident, const char *msg, size_t mlen, int *level_out, int *prio_level)
{
	char b[MAXLINE + 1];
	size_t k = mlen > MAXLINE ? MAXLINE : mlen;
	memcpy(b, msg, k); b[k] = 0;
	/* 訊息本體：跳過「ident[pid]: 」 */
	const char *body = b;
	const char *c = strstr(b, ": ");
	if (c && c - b < 60) body = c + 2;
	IEvent e;
	unsigned ev = intr_classify(ident, body, &e);
	unsigned cls = ev & CLS_MASK;
	if (e.root && ev) cls |= CLS_ROOT;
	*level_out = prio_level && *prio_level >= 0 ? *prio_level : e.level;
	return (int)cls;
}

typedef struct { IView *v; int si; int kind; int year; time_t last_ts; char last_ident[48]; int pri_level; } LCtx;

static void do_line(LCtx *c, const char *l, size_t len, uint64_t line_off)
{
	IView *v = c->v;
	if (!len) return;
	while (len && (l[len - 1] == '\r' || l[len - 1] == '\n')) len--;
	if (!len) return;
	time_t ts;
	const char *m = NULL;
	char ident[48] = "";
	switch (c->kind) {
	case SK_SYSLOG:
	case SK_DMESG:
		m = parse_ts(v, l, len, c->year, &ts);
		if (!m) { ts = c->last_ts; m = l; snprintf(ident, sizeof ident, "%s", c->last_ident); if (!ts) return; }
		else {
			if (c->kind == SK_DMESG) snprintf(ident, sizeof ident, "kernel");
			else ident_of(m, len - (size_t)(m - l), ident, sizeof ident);
			c->last_ts = ts; snprintf(c->last_ident, sizeof c->last_ident, "%s", ident);
		}
		break;
	case SK_DPKG: {
		m = parse_ts(v, l, len, c->year, &ts);
		if (!m) return;
		/* dpkg.log 沒有主機名稱欄：「2026-11-14 09:00:00 install foo」；parse_ts 會把「install」當主機跳過，所以退一步自己處理 */
		m = l + 20 > l + len ? l + len : l + 20;
		snprintf(ident, sizeof ident, "dpkg");
		/* 「status」行太多，只留動作行 */
		if (!strncmp(m, "status ", 7) || !strncmp(m, "trigproc", 8) || !strncmp(m, "startup", 7) || !strncmp(m, "configure", 9)) { return; }
		break;
	}
	case SK_DNF: {
		m = parse_ts(v, l, len, c->year, &ts);
		if (!m) return;
		m = l + 20 > l + len ? l + len : l + 20;
		if (!strncmp(m, "DEBUG", 5) || !strncmp(m, "TRACE", 5)) return;
		/* 「SUBDEBUG Installed: foo」 */
		const char *a = strstr(l, "Installed:"); if (!a) a = strstr(l, "Erased:"); if (!a) a = strstr(l, "Upgraded:"); if (!a) a = strstr(l, "Removed:"); if (!a) a = strstr(l, "Upgrade:"); if (!a) a = strstr(l, "Install:");
		if (!a) return;
		m = a;
		snprintf(ident, sizeof ident, "dnf");
		break;
	}
	default: return;
	}
	size_t mlen = len - (size_t)(m - l);
	int lvl, pl = -1;
	unsigned cls = (unsigned)cls_of(ident, m, mlen, &lvl, c->pri_level >= 0 ? &c->pri_level : &pl);
	(void)pl;
	add_ent(v, c->si, line_off + (uint64_t)(m - l), (uint32_t)mlen, ts, lvl, ident, cls);
}

/* 串流讀檔：每次讀 1 MB，行不會跨區塊遺失（保留尾端半行） */
static int index_file(IView *v, int si, volatile int *cancel, volatile int *progress, int base, int span)
{
	VSrc *s = &v->src[si];
	LCtx c = { .v = v, .si = si, .kind = s->kind, .pri_level = -1 };
	struct tm tm;
	localtime_r(&s->mtime, &tm);
	c.year = tm.tm_year + 1900;
	/* 傳統格式沒有年份：檔案修改時間的年份；若解析出來比檔案修改時間晚，就是去年（跨年的日誌）——交給 fix 階段處理 */
	char *buf = malloc(WIN + MAXLINE + 8);
	size_t carry = 0;
	off_t pos = 0;
	uint64_t carry_off = 0;
	for (;;) {
		if (cancel && *cancel) { free(buf); return -1; }
		ssize_t r = pread(s->fd, buf + carry, WIN, pos);
		if (r <= 0) break;
		size_t total = carry + (size_t)r;
		uint64_t base_off = (uint64_t)pos - carry;
		pos += r;
		size_t i = 0;
		while (i < total) {
			char *nl = memchr(buf + i, '\n', total - i);
			if (!nl) break;
			do_line(&c, buf + i, (size_t)(nl - (buf + i)), base_off + i);
			i = (size_t)(nl - buf) + 1;
		}
		carry = total - i;
		if (carry > MAXLINE * 2) { carry = 0; i = total; }   /* 超長的行（二進位垃圾）：丟掉 */
		memmove(buf, buf + i, carry);
		carry_off = base_off + i;
		if (progress && s->size > 0) *progress = base + (int)((double)span * (double)pos / (double)s->size);
	}
	if (carry) do_line(&c, buf, carry, carry_off);
	s->pos = pos;
	free(buf);
	return 0;
}

/* ---------------------------------------------------------------- journald JSON（最小解析器） */

typedef struct { char rt[24], prio[4], ident[64], comm[48], pid[16], msg[MAXLINE + 1], transport[24], unit[64]; int have_msg; } JRec;

static int hexv(int c) { return isdigit(c) ? c - '0' : (c | 32) - 'a' + 10; }

/* 解碼一個 JSON 字串（p 指向開頭的引號）；回傳結尾引號之後的位置，失敗 NULL */
static const char *jstring(const char *p, const char *end, char *out, size_t n)
{
	size_t k = 0;
	if (p >= end || *p != '"') return NULL;
	p++;
	while (p < end && *p != '"') {
		unsigned c = (unsigned char)*p++;
		if (c == '\\' && p < end) {
			char e = *p++;
			switch (e) {
			case 'n': c = '\n'; break; case 't': c = '\t'; break; case 'r': c = '\r'; break; case 'b': c = '\b'; break; case 'f': c = '\f'; break;
			case 'u': {
				unsigned u = 0;
				for (int i = 0; i < 4 && p < end && isxdigit((unsigned char)*p); i++) u = u << 4 | (unsigned)hexv(*p++);
				if (u >= 0xd800 && u < 0xdc00 && p + 5 < end && p[0] == '\\' && p[1] == 'u') {
					unsigned lo = 0;
					const char *q = p + 2;
					for (int i = 0; i < 4 && q < end && isxdigit((unsigned char)*q); i++) lo = lo << 4 | (unsigned)hexv(*q++);
					if (lo >= 0xdc00 && lo < 0xe000) { u = 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00); p = q; }
				}
				if (u < 0x80) c = u;
				else if (u < 0x800) { if (k + 2 < n) { out[k++] = (char)(0xc0 | u >> 6); } c = 0x80 | (u & 63); }
				else if (u < 0x10000) { if (k + 3 < n) { out[k++] = (char)(0xe0 | u >> 12); out[k++] = (char)(0x80 | ((u >> 6) & 63)); } c = 0x80 | (u & 63); }
				else { if (k + 4 < n) { out[k++] = (char)(0xf0 | u >> 18); out[k++] = (char)(0x80 | ((u >> 12) & 63)); out[k++] = (char)(0x80 | ((u >> 6) & 63)); } c = 0x80 | (u & 63); }
				break;
			}
			default: c = (unsigned char)e;
			}
		}
		if (k + 1 < n) out[k++] = (char)c;
	}
	out[k] = 0;
	return p < end ? p + 1 : NULL;
}

static const char *jskip(const char *p, const char *end)
{
	int depth = 0, instr = 0;
	while (p < end) {
		char c = *p;
		if (instr) { if (c == '\\') p++; else if (c == '"') instr = 0; }
		else if (c == '"') instr = 1;
		else if (c == '[' || c == '{') depth++;
		else if (c == ']' || c == '}') { if (depth == 0) return p; depth--; }
		else if (c == ',' && depth == 0) return p;
		p++;
	}
	return end;
}

static int jparse(const char *l, size_t len, JRec *r)
{
	memset(r, 0, sizeof *r);
	const char *p = l, *end = l + len;
	while (p < end && *p != '{') p++;
	if (p >= end) return 0;
	p++;
	for (;;) {
		while (p < end && (*p == ' ' || *p == ',' || *p == '\n' || *p == '\t')) p++;
		if (p >= end || *p == '}') break;
		char key[48];
		const char *q = jstring(p, end, key, sizeof key);
		if (!q) return 0;
		while (q < end && (*q == ' ' || *q == ':')) q++;
		if (q >= end) return 0;
		char val[MAXLINE + 1];
		const char *e;
		if (*q == '"') {
			e = jstring(q, end, val, sizeof val);
			if (!e) return 0;
			if (!strcmp(key, "__REALTIME_TIMESTAMP")) snprintf(r->rt, sizeof r->rt, "%s", val);
			else if (!strcmp(key, "PRIORITY")) snprintf(r->prio, sizeof r->prio, "%s", val);
			else if (!strcmp(key, "SYSLOG_IDENTIFIER")) snprintf(r->ident, sizeof r->ident, "%s", val);
			else if (!strcmp(key, "_COMM")) snprintf(r->comm, sizeof r->comm, "%s", val);
			else if (!strcmp(key, "_PID")) snprintf(r->pid, sizeof r->pid, "%s", val);
			else if (!strcmp(key, "MESSAGE")) { snprintf(r->msg, sizeof r->msg, "%s", val); r->have_msg = 1; }
			else if (!strcmp(key, "_TRANSPORT")) snprintf(r->transport, sizeof r->transport, "%s", val);
			else if (!strcmp(key, "_SYSTEMD_UNIT")) snprintf(r->unit, sizeof r->unit, "%s", val);
		} else if (*q == '[' && !strcmp(key, "MESSAGE")) {
			/* 含不可印字元的訊息是位元組陣列 */
			size_t k = 0;
			const char *a = q + 1;
			while (a < end && *a != ']') {
				while (a < end && (*a == ' ' || *a == ',')) a++;
				if (a < end && isdigit((unsigned char)*a)) { int b = atoi(a); while (a < end && isdigit((unsigned char)*a)) a++; if (k + 1 < sizeof r->msg) r->msg[k++] = (b >= 32 || b == '\t') && b < 256 ? (char)b : '?'; }
				else if (a < end && *a != ']') a++;
			}
			r->msg[k] = 0; r->have_msg = 1;
			e = a < end ? a + 1 : end;
		} else e = jskip(q, end);
		p = e;
		if (p >= end) break;
	}
	return r->rt[0] != 0;
}

/* 一行 JSON → 索引。cache：正規化後的文字追加到這個檔 */
static void journal_line(IView *v, const char *l, size_t len, int *last_si_unused)
{
	(void)last_si_unused;
	JRec r;
	if (!jparse(l, len, &r) || !r.have_msg) return;
	time_t ts = (time_t)(strtoull(r.rt, NULL, 10) / 1000000ull);
	const char *ident = r.ident[0] ? r.ident : r.comm[0] ? r.comm : r.unit;
	if (!strcmp(r.transport, "kernel") && !r.ident[0]) ident = "kernel";
	if (!ident[0]) ident = "?";
	char line[MAXLINE + 160];
	int n = r.pid[0] ? snprintf(line, sizeof line, "%s[%s]: %s\n", ident, r.pid, r.msg) : snprintf(line, sizeof line, "%s: %s\n", ident, r.msg);
	if (n <= 0) return;
	if (n >= (int)sizeof line) n = (int)sizeof line - 1;
	/* 新的訊息一行；訊息裡的換行改成空白，維持一行一筆 */
	for (int i = 0; i < n - 1; i++) if (line[i] == '\n') line[i] = ' ';
	line[n - 1] = '\n';
	int si = open_cache(v, LS_JOURNAL);
	if (si < 0) return;
	if (write(v->cfd[LS_JOURNAL], line, (size_t)n) != n) return;
	int pr = atoi(r.prio[0] ? r.prio : "6");
	int lvl = pr <= 3 ? 0 : pr == 4 ? 1 : 2;
	int dummy = lvl;
	int lv2;
	unsigned cls = (unsigned)cls_of(ident, line, (size_t)n - 1, &lv2, &dummy);
	add_ent(v, si, (uint64_t)v->cpos[LS_JOURNAL], (uint32_t)(n - 1), ts, lvl, ident, cls);
	v->cpos[LS_JOURNAL] += n;
}

static int open_cache(IView *v, int id)
{
	if (v->cfd[id] >= 0) return v->csrc[id];
	const char *x = getenv("XDG_CACHE_HOME"), *h = getenv("HOME");
	char dir[600], tmpl[700];
	if (x && *x) snprintf(dir, sizeof dir, "%s/pomelo/doctor-logs", x);
	else if (h) snprintf(dir, sizeof dir, "%s/.cache/pomelo/doctor-logs", h);
	else snprintf(dir, sizeof dir, "/var/tmp");
	char tmp[600];
	snprintf(tmp, sizeof tmp, "%s", dir);
	for (char *p = tmp + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(tmp, 0700); *p = '/'; }
	mkdir(tmp, 0700);
	snprintf(tmpl, sizeof tmpl, "%s/j-XXXXXX", dir);
	int fd = mkstemp(tmpl);
	if (fd < 0) return -1;
	fchmod(fd, 0600);
	unlink(tmpl);   /* 行程結束檔案就消失 */
	if (v->nsrc >= MAXSRC) { close(fd); return -1; }
	VSrc *s = &v->src[v->nsrc];
	memset(s, 0, sizeof *s);
	s->id = id; s->kind = SK_CACHE;
	s->fd = dup(fd); s->owns_fd = 1;
	snprintf(s->path, sizeof s->path, "%s", intr_source_name(id));
	v->cfd[id] = fd;
	v->csrc[id] = v->nsrc++;
	return v->csrc[id];
}

/* 讀 journalctl 的輸出。deadline（單調時鐘秒，0＝不限）到了或行數達上限就停（回傳 1＝只讀了一部分），取消回傳 -1 */
static int read_json_stream(IView *v, int fd, volatile int *cancel, double deadline, long limit, volatile int *progress, int base, int span)
{
	char *buf = malloc(WIN + MAXLINE * 4);
	size_t carry = 0;
	int partial = 0;
	for (;;) {
		if (cancel && *cancel) { free(buf); return -1; }
		if (deadline > 0) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); if (t.tv_sec + t.tv_nsec / 1e9 > deadline) { partial = 1; break; } }
		struct pollfd pf = { .fd = fd, .events = POLLIN };
		int pr = poll(&pf, 1, 250);   /* journalctl 在掃檔案、還沒有輸出時，也要能取消與逾時 */
		if (pr < 0 && errno == EINTR) continue;
		if (pr == 0) continue;
		ssize_t r = read(fd, buf + carry, WIN);
		if (r <= 0) break;
		size_t total = carry + (size_t)r, i = 0;
		while (i < total) {
			char *nl = memchr(buf + i, '\n', total - i);
			if (!nl) break;
			journal_line(v, buf + i, (size_t)(nl - (buf + i)), NULL);
			v->jlines++;
			i = (size_t)(nl - buf) + 1;
		}
		carry = total - i;
		if (carry > MAXLINE * 3) { carry = 0; i = total; }
		memmove(buf, buf + i, carry);
		if (progress && limit > 0) { long pc = v->jlines * span / limit; *progress = base + (int)(pc > span ? span : pc); }
		if (limit > 0 && v->jlines >= limit) { partial = 1; break; }
	}
	free(buf);
	return partial;
}

static int load_journal(IView *v, const IFilter *f, volatile int *cancel, volatile int *progress, int base, int span)
{
	if (open_cache(v, LS_JOURNAL) < 0) return -1;
	const char *jf = getenv("POMELO_INTR_JOURNAL");
	char adm[INTR_PATH + 40];
	snprintf(adm, sizeof adm, "%s/journal.txt", v->admin_dir);
	int fd = -1;
	pid_t pid = 0;
	long limit = f->journal_lines > 0 ? f->journal_lines : 100000;
	if (limit > v->maxlines) limit = v->maxlines;
	double deadline = 0;
	if (f->time_limit > 0) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); deadline = t.tv_sec + t.tv_nsec / 1e9 + f->time_limit; }
	if (v->admin_dir[0] && access(adm, R_OK) == 0) fd = open(adm, O_RDONLY | O_CLOEXEC);
	else if (jf && *jf) fd = open(jf, O_RDONLY | O_CLOEXEC);
	else if (!*dr_root() && dr_have("journalctl")) {
		int p[2];
		if (pipe2(p, O_CLOEXEC)) return -1;
		/* journalctl 的參數：由新到舊（-r）加行數上限（-n），它從尾端往回讀、讀夠就結束，不掃整個 journal；
		 * 只看安全事件時在 journalctl 端先依程式名稱過濾；只要用得到的欄位 */
		char since[40], until[40], nn[24];
		time_t now = time(NULL);
		time_t from = f->from ? f->from : now - 24 * 3600;
		snprintf(since, sizeof since, "@%ld", (long)from);
		snprintf(nn, sizeof nn, "%ld", limit);
		const char *av[48];
		int ac = 0;
		av[ac++] = "journalctl"; av[ac++] = "--no-pager"; av[ac++] = "-q"; av[ac++] = "-r"; av[ac++] = "-n"; av[ac++] = nn;
		av[ac++] = "-o"; av[ac++] = "json";
		av[ac++] = "--output-fields=PRIORITY,SYSLOG_IDENTIFIER,_COMM,_PID,MESSAGE,_TRANSPORT,_SYSTEMD_UNIT";
		av[ac++] = "--since"; av[ac++] = since;
		if (f->until) { snprintf(until, sizeof until, "@%ld", (long)f->until); av[ac++] = "--until"; av[ac++] = until; }
		if (f->security) {
			static const char *const ids[] = { "sshd", "sshd-session", "sudo", "su", "su-l", "login", "systemd-logind", "useradd", "userdel", "usermod", "groupadd", "groupdel", "passwd", "chpasswd", "CRON", "cron", "crond", "systemd-coredump", "pkexec" };
			for (size_t i = 0; i < LEN(ids); i++) { av[ac++] = "-t"; av[ac++] = ids[i]; }
		}
		av[ac] = NULL;
		pid = fork();
		if (pid < 0) { close(p[0]); close(p[1]); return -1; }
		if (pid == 0) {
			intr_lowprio_self();
			int nul = open("/dev/null", O_RDWR);
			dup2(p[1], 1); dup2(nul, 0); dup2(nul, 2);
			setenv("SYSTEMD_COLORS", "0", 1);
			execvp("journalctl", (char *const *)av);
			_exit(127);
		}
		close(p[1]);
		fd = p[0];
	}
	if (fd < 0) return 0;
	if (!pid) limit = 0;   /* 檔案（測試用、管理員那份）不限行數；只有 journalctl 才需要上限 */
	int rc = read_json_stream(v, fd, cancel, deadline, limit, progress, base, span);
	close(fd);
	if (rc == 1) { v->jpartial = 1; }
	if (pid > 0) { if (rc) kill(pid, SIGTERM); int st; waitpid(pid, &st, 0); }
	return rc == 1 ? 0 : rc;
}

/* ---------------------------------------------------------------- utmp（wtmp／btmp）：轉成文字行存到暫存檔，沿用同一套索引 */

typedef struct { IView *v; int btmp; } UC;
static int utmp_cb(const IUtmp *u, void *ud)
{
	UC *c = ud;
	IView *v = c->v;
	char line[700];
	int n = 0;
	unsigned cls = 0;
	const char *ident = c->btmp ? "btmp" : "wtmp";
	int level = 2;
	if (c->btmp) {
		n = snprintf(line, sizeof line, "%s: FAILED LOGIN user=%s from %s tty=%s\n", ident, u->user[0] ? u->user : "?", u->host[0] ? u->host : (u->addr[0] ? u->addr : "?"), u->line);
		cls = EV_BIT(EV_FAIL_LOGIN); level = 1;
	} else if (u->type == 7) {   /* USER_PROCESS */
		n = snprintf(line, sizeof line, "%s: login user=%s from %s tty=%s\n", ident, u->user, u->host[0] ? u->host : (u->addr[0] ? u->addr : "-"), u->line);
		cls = EV_BIT(EV_OK_LOGIN);
		if (!strcmp(u->user, "root")) cls |= CLS_ROOT;
	} else if (u->type == 2) { n = snprintf(line, sizeof line, "%s: system boot (%s)\n", ident, u->host); cls = EV_BIT(EV_SERVICE); }
	else if (u->type == 1 && !strcmp(u->user, "shutdown")) { n = snprintf(line, sizeof line, "%s: system shutdown\n", ident); cls = EV_BIT(EV_SERVICE); }
	else return 0;
	int id = c->btmp ? LS_BTMP : LS_WTMP;
	int si = open_cache(v, id);
	if (si < 0) return 1;
	if (write(v->cfd[id], line, (size_t)n) != n) return 1;
	add_ent(v, si, (uint64_t)v->cpos[id], (uint32_t)(n - 1), u->ts, level, ident, cls);
	v->cpos[id] += n;
	return 0;
}
static void load_utmp_file(IView *v, const char *path, int btmp, time_t since)
{
	size_t n;
	char *t = intr_slurp_max(path, 64u << 20, &n);
	if (!t) return;
	UC c = { v, btmp };
	intr_utmp_parse((unsigned char *)t, n, 0, utmp_cb, &c);
	(void)since;
	free(t);
}
/* 管理員那一份的 UTMP 文字行 */
static void load_utmp_text(IView *v, const char *path, int btmp)
{
	char *t = intr_slurp_max(path, 64u << 20, NULL);
	if (!t) return;
	for (char *l = t; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		if (!strncmp(l, "UTMP\t", 5)) {
			IUtmp u;
			memset(&u, 0, sizeof u);
			long ts; int type, pid;
			char us[64], li[64], ho[300], ad[48];
			if (sscanf(l + 5, "%ld %d %63s %63s %299s %d %47s", &ts, &type, us, li, ho, &pid, ad) >= 7) {
				u.ts = ts; u.type = type; u.pid = pid;
				dr_pct_dec(us, u.user, sizeof u.user); dr_pct_dec(li, u.line, sizeof u.line); dr_pct_dec(ho, u.host, sizeof u.host);
				if (!strcmp(u.user, "-")) u.user[0] = 0;
				if (!strcmp(u.line, "-")) u.line[0] = 0;
				if (!strcmp(u.host, "-")) u.host[0] = 0;
				snprintf(u.addr, sizeof u.addr, "%s", strcmp(ad, "-") ? ad : "");
				UC c = { v, btmp };
				utmp_cb(&u, &c);
			}
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
}

/* ---------------------------------------------------------------- 載入 */

static int cmp_ent(const void *a, const void *b)
{
	const Ent *x = a, *y = b;
	if (x->ts != y->ts) return x->ts < y->ts ? -1 : 1;
	if (x->src != y->src) return x->src < y->src ? -1 : 1;
	return x->off < y->off ? -1 : x->off > y->off;
}

IView *intr_view_new(void)
{
	IView *v = calloc(1, sizeof *v);
	for (int i = 0; i < LS_N; i++) v->cfd[i] = -1;
	v->maxlines = DEFAULT_MAX; v->tz_key = -1; v->inofd = -1; v->jfd = -1;
	intr_filter_default(&v->flt);
	return v;
}

static void reset_index(IView *v)
{
	for (int i = 0; i < v->nsrc; i++) { if (v->src[i].fd >= 0 && v->src[i].owns_fd) close(v->src[i].fd); free(v->src[i].win); }
	for (int i = 0; i < LS_N; i++) { if (v->cfd[i] >= 0) close(v->cfd[i]); v->cfd[i] = -1; v->cpos[i] = 0; }
	v->nsrc = 0; v->n = 0; v->nview = 0; v->truncated = 0; v->jpartial = 0; v->jlines = 0;
	memset(v->ev_count, 0, sizeof v->ev_count); memset(v->lvl_count, 0, sizeof v->lvl_count);
	if (v->uhash) { memset(v->uhash, -1, (size_t)v->uhcap * sizeof(int)); v->nunits = 1; }
	v->tz_key = -1;
}

void intr_view_free(IView *v)
{
	if (!v) return;
	reset_index(v);
	if (v->inofd >= 0) close(v->inofd);
	if (v->jfd >= 0) close(v->jfd);
	if (v->jpid > 0) { kill(v->jpid, SIGTERM); waitpid(v->jpid, NULL, 0); }
	free(v->e); free(v->view); free(v->units); free(v->uhash);
	free(v);
}

void intr_filter_default(IFilter *f)
{
	memset(f, 0, sizeof *f);
	f->level_max = 2; f->ev_mask = EV_ALL; f->max_lines = DEFAULT_MAX; f->journal_lines = 100000; f->time_limit = 0;
}

static int add_text_source(IView *v, int id, const char *path, int kind)
{
	if (v->nsrc >= MAXSRC) return -1;
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) return -1;
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return -1; }
	VSrc *s = &v->src[v->nsrc];
	memset(s, 0, sizeof *s);
	s->id = id; s->kind = kind; s->fd = fd; s->owns_fd = 1; s->size = st.st_size; s->mtime = st.st_mtime;
	snprintf(s->path, sizeof s->path, "%s", path);
	return v->nsrc++;
}

static void fix_new_ips(IView *v)
{
	/* 成功登入：第一次出現的來源位址標成「新來源」（在載入範圍內第一次見到） */
	char (*seen)[64] = NULL;
	int ns = 0, cap = 0;
	for (long i = 0; i < v->n; i++) {
		Ent *x = &v->e[i];
		if (!(x->cls & EV_BIT(EV_OK_LOGIN))) continue;
		ILine l;
		if (intr_view_raw(v, i, &l)) continue;
		IEvent e;
		intr_classify(l.unit, l.text, &e);
		if (!e.ip[0]) { const char *h = strstr(l.text, " from "); if (h) { size_t k = 0; h += 6; while (h[k] && h[k] != ' ' && k < sizeof e.ip - 1) { e.ip[k] = h[k]; k++; } e.ip[k] = 0; } }
		if (!e.ip[0] || !strcmp(e.ip, "-") || !strcmp(e.ip, "?") || !strcmp(e.ip, ":0") || !strncmp(e.ip, "tty", 3) || e.ip[0] == ':') continue;
		int found = 0;
		for (int j = 0; j < ns; j++) if (!strcmp(seen[j], e.ip)) { found = 1; break; }
		if (!found) {
			if (ns == cap) { cap = cap ? cap * 2 : 64; seen = realloc(seen, (size_t)cap * sizeof *seen); }
			snprintf(seen[ns++], 64, "%s", e.ip);
			if (i > 0 || ns > 1) x->cls |= CLS_NEWIP;
		}
	}
	free(seen);
}

int intr_view_load(IView *v, const IFilter *f, const char *admin_dir, volatile int *cancel, volatile int *progress)
{
	reset_index(v);
	v->flt = *f;
	v->maxlines = f->max_lines > 1000 ? f->max_lines : DEFAULT_MAX;
	snprintf(v->admin_dir, sizeof v->admin_dir, "%s", admin_dir ? admin_dir : "");
	struct { int id; const char *name; int kind; } files[] = {
		{ LS_AUTH, "auth", SK_SYSLOG }, { LS_SECURE, "secure", SK_SYSLOG }, { LS_SYSLOG, "syslog", SK_SYSLOG }, { LS_MESSAGES, "messages", SK_SYSLOG }, { LS_KERN, "kern", SK_SYSLOG },
		{ LS_UFW, "ufw", SK_SYSLOG }, { LS_CRON, "cron", SK_SYSLOG }, { LS_DPKG, "dpkg", SK_DPKG }, { LS_DNF, "dnf", SK_DNF }, { LS_AUDIT, "audit", SK_SYSLOG },
	};
	ISource srcs[LS_N];
	int ns = intr_sources(srcs, LS_N);
	int order[LS_N], no = 0;
	for (int i = 0; i < ns; i++) if (!f->src_mask || (f->src_mask & (1u << srcs[i].id))) order[no++] = i;
	int step = 0, total = no ? no : 1;
	if (progress) *progress = 0;
	for (int oi = 0; oi < no; oi++) {
		const ISource *s = &srcs[order[oi]];
		int base = 100 * step / total, span = 100 / total;
		step++;
		if (cancel && *cancel) return -1;
		char adm[INTR_PATH + 40];
		/* 一般檔案來源 */
		for (size_t k = 0; k < LEN(files); k++) {
			if (files[k].id != s->id) continue;
			const char *use = NULL;
			snprintf(adm, sizeof adm, "%s/%s.txt", v->admin_dir, files[k].name);
			if (s->avail) use = s->path;
			else if (v->admin_dir[0] && access(adm, R_OK) == 0) use = adm;
			if (!use) break;
			int si = add_text_source(v, s->id, use, files[k].kind);
			if (si >= 0) {
				if (index_file(v, si, cancel, progress, base, span)) return -1;
				/* dpkg.log 的「install」之類：時間列在行首 */
			}
			break;
		}
		if (s->id == LS_JOURNAL && (s->avail || (v->admin_dir[0]))) { if (load_journal(v, f, cancel, progress, base, span) < 0 && cancel && *cancel) return -1; }
		else if (s->id == LS_DMESG && s->avail) {
			const char *df = getenv("POMELO_INTR_DMESG");
			char *o = NULL;
			if (df && *df) o = intr_slurp_max(df, 64u << 20, NULL);
			else { const char *av[] = { "dmesg", "--time-format=iso", NULL }; o = intr_run(av, 15000, cancel, 1); }
			if (o) {
				int si = open_cache(v, LS_DMESG);
				if (si >= 0) {
					LCtx c = { .v = v, .si = si, .kind = SK_DMESG, .pri_level = -1 };
					c.year = 2026;
					/* 把 dmesg 輸出寫進暫存檔，重用同一套解析 */
					size_t ol = strlen(o);
					off_t start = v->cpos[LS_DMESG];
					if (write(v->cfd[LS_DMESG], o, ol) == (ssize_t)ol) {
						v->cpos[LS_DMESG] += (off_t)ol;
						for (char *l = o; *l; ) {
							char *nl = strchr(l, '\n');
							if (nl) *nl = 0;
							do_line(&c, l, strlen(l), (uint64_t)(start + (l - o)));
							if (!nl) break;
							l = nl + 1;
						}
					}
				}
				free(o);
			}
		} else if (s->id == LS_WTMP || s->id == LS_BTMP) {
			snprintf(adm, sizeof adm, "%s/%s.txt", v->admin_dir, s->name);
			if (s->avail) load_utmp_file(v, s->path, s->id == LS_BTMP, f->from);
			else if (v->admin_dir[0] && access(adm, R_OK) == 0) load_utmp_text(v, adm, s->id == LS_BTMP);
		}
		if (progress) *progress = 100 * step / total;
	}
	/* 排序（各來源內本來就大致有序；跨來源要合併） */
	int sorted = 1;
	for (long i = 1; i < v->n; i++) if (v->e[i].ts < v->e[i - 1].ts) { sorted = 0; break; }
	if (!sorted) qsort(v->e, (size_t)v->n, sizeof *v->e, cmp_ent);
	/* 傳統時間格式沒有年份：猜錯年份（未來的時間）的行，往前一年修正——這裡只處理「比現在晚一天以上」的行 */
	time_t now = time(NULL);
	for (long i = v->n - 1; i >= 0 && v->e[i].ts > (uint32_t)(now + 86400); i--) {
		time_t t = v->e[i].ts;
		struct tm tm;
		localtime_r(&t, &tm);
		tm.tm_year--; tm.tm_isdst = -1;
		v->e[i].ts = (uint32_t)mktime(&tm);
	}
	if (!sorted || 1) { int resort = 0; for (long i = 1; i < v->n; i++) if (v->e[i].ts < v->e[i - 1].ts) { resort = 1; break; } if (resort) qsort(v->e, (size_t)v->n, sizeof *v->e, cmp_ent); }
	/* 索引完成後才可以讀文字：標示新來源 IP，並累計統計 */
	fix_new_ips(v);
	for (long i = 0; i < v->n; i++) {
		const Ent *x = &v->e[i];
		if (x->level < 3) v->lvl_count[x->level]++;
		for (int k = 0; k < EV_N; k++) if (x->cls & (1u << k)) v->ev_count[k]++;
	}
	if (progress) *progress = 100;
	return 0;
}

/* ---------------------------------------------------------------- 讀一行文字 */

static const char *get_text(IView *v, const Ent *x, char *tmp, size_t *len)
{
	VSrc *s = &v->src[x->src];
	size_t l = x->len;
	if (s->win && (off_t)x->off >= s->wbase && (off_t)(x->off + l) <= s->wbase + (off_t)s->wlen) { *len = l; return s->win + (x->off - (uint64_t)s->wbase); }
	if (!s->win) s->win = malloc(WIN + MAXLINE + 8);
	ssize_t r = pread(s->fd, s->win, WIN + MAXLINE, (off_t)x->off);
	if (r <= 0) { *len = 0; s->wlen = 0; return ""; }
	s->wbase = (off_t)x->off; s->wlen = (size_t)r;
	if (l > (size_t)r) l = (size_t)r;
	*len = l;
	(void)tmp;
	return s->win;
}

static void fill_line(IView *v, long idx, ILine *o)
{
	const Ent *x = &v->e[idx];
	char tmp[8];
	size_t len;
	const char *t = get_text(v, x, tmp, &len);
	memset(o, 0, sizeof *o);
	o->ts = x->ts; o->src = v->src[x->src].id; o->level = x->level; o->evmask = x->cls;
	o->ev = -1;
	for (int k = 0; k < EV_N; k++) if (x->cls & (1u << k)) { o->ev = k; break; }
	snprintf(o->unit, sizeof o->unit, "%s", v->units ? v->units[x->unit] : "");
	size_t k = len < sizeof o->text - 1 ? len : sizeof o->text - 1;
	memcpy(o->text, t, k);
	o->text[k] = 0;
	intr_utf8_fix(o->text);
	k = strlen(o->text);
	/* 不可印的控制字元換成空白（日誌可能被塞控制字元來騙終端機） */
	for (size_t i = 0; i < k; i++) if ((unsigned char)o->text[i] < 0x20 && o->text[i] != '\t') o->text[i] = ' ';
	o->idx = idx;
	snprintf(o->file, sizeof o->file, "%s", v->src[x->src].path);
	o->off = (long)x->off;
}

int intr_view_raw(IView *v, long idx, ILine *o)
{
	if (idx < 0 || idx >= v->n) return -1;
	fill_line(v, idx, o);
	return 0;
}
long intr_view_total(const IView *v) { return v->n; }
long intr_view_count(const IView *v) { return v->nview; }
int intr_view_truncated(const IView *v) { return v->truncated; }
int intr_view_partial(const IView *v, long *jlines) { if (jlines) *jlines = v->jlines; return v->jpartial; }
size_t intr_view_mem(const IView *v) { return (size_t)v->cap * sizeof *v->e + (size_t)v->viewcap * sizeof *v->view + (size_t)v->nunits * 48 + (size_t)v->nsrc * (WIN + MAXLINE); }

int intr_view_line(IView *v, long row, ILine *o)
{
	if (row < 0 || row >= v->nview) return -1;
	fill_line(v, v->view[row], o);
	return 0;
}

long intr_view_row_of(IView *v, long idx)
{
	long lo = 0, hi = v->nview - 1;
	while (lo <= hi) { long m = (lo + hi) / 2; if (v->view[m] == idx) return m; if (v->view[m] < idx) lo = m + 1; else hi = m - 1; }
	return -1;
}

long intr_view_raw_find(IView *v, time_t t)
{
	long lo = 0, hi = v->n;
	while (lo < hi) { long m = (lo + hi) / 2; if ((time_t)v->e[m].ts < t) lo = m + 1; else hi = m; }
	return lo;
}

long intr_view_find_time(IView *v, time_t t)
{
	long lo = 0, hi = v->nview;
	while (lo < hi) { long m = (lo + hi) / 2; if ((time_t)v->e[v->view[m]].ts < t) lo = m + 1; else hi = m; }
	return lo;
}

void intr_view_stats(const IView *v, int *per_ev, int ev_n, long *per_level3)
{
	for (int i = 0; i < ev_n && i < EV_N; i++) per_ev[i] = (int)(v->ev_count[i] > 2000000000L ? 2000000000L : v->ev_count[i]);
	if (per_level3) for (int i = 0; i < 3; i++) per_level3[i] = v->lvl_count[i];
}

int intr_view_sources_used(const IView *v, char (*names)[24], int max)
{
	int n = 0;
	for (int i = 0; i < v->nsrc && n < max; i++) {
		const char *nm = intr_source_name(v->src[i].id);
		int dup = 0;
		for (int j = 0; j < n; j++) if (!strcmp(names[j], nm)) dup = 1;
		if (!dup) snprintf(names[n++], 24, "%s", nm);
	}
	return n;
}

/* ---------------------------------------------------------------- 篩選與搜尋 */

typedef struct { char t[96]; size_t len; int neg; } Term;
static int parse_terms(const char *q, Term *out, int max)
{
	int n = 0;
	const char *p = q;
	while (*p && n < max) {
		while (*p == ' ' || *p == '\t') p++;
		if (!*p) break;
		int neg = 0;
		if (*p == '-' && p[1] && p[1] != ' ') { neg = 1; p++; }
		const char *s;
		size_t l = 0;
		if (*p == '"') { p++; s = p; while (*p && *p != '"') { p++; l++; } if (*p == '"') p++; }
		else { s = p; while (*p && *p != ' ' && *p != '\t') { p++; l++; } }
		if (!l) continue;
		if (l > sizeof out[n].t - 1) l = sizeof out[n].t - 1;
		for (size_t i = 0; i < l; i++) out[n].t[i] = (char)tolower((unsigned char)s[i]);
		out[n].t[l] = 0; out[n].len = l; out[n].neg = neg;
		n++;
	}
	return n;
}

static int unit_match(const char *ident, const char *want)
{
	size_t wl = strlen(want);
	if (intr_ends(want, ".service") && wl > 8) wl -= 8;
	if (strncasecmp(ident, want, wl)) return 0;
	return ident[wl] == 0 || ident[wl] == '-' || ident[wl] == '.' || ident[wl] == '@';
}

int intr_view_filter(IView *v, const IFilter *f, volatile int *cancel)
{
	v->flt.from = f->from; v->flt.until = f->until;
	long lo = f->from ? intr_view_raw_find(v, f->from) : 0;
	long hi = f->until ? intr_view_raw_find(v, f->until + 1) : v->n;
	Term terms[8];
	int nt = parse_terms(f->text, terms, 8);
	uint8_t *umatch = NULL;
	if (f->unit[0] && v->units) { umatch = calloc((size_t)v->nunits + 1, 1); for (int i = 0; i < v->nunits; i++) if (unit_match(v->units[i], f->unit)) umatch[i] = 1; }
	if (v->viewcap < (hi - lo) + 1) { v->viewcap = (hi - lo) + 1024; v->view = realloc(v->view, (size_t)v->viewcap * sizeof *v->view); }
	v->nview = 0;
	unsigned evm = f->ev_mask ? f->ev_mask : EV_ALL;
	for (long i = lo; i < hi; i++) {
		const Ent *x = &v->e[i];
		if ((i & 0xffff) == 0 && cancel && *cancel) { free(umatch); return -1; }
		if (x->level > f->level_max) continue;
		if (f->src_mask && !(f->src_mask & (1u << v->src[x->src].id))) continue;
		unsigned cls = x->cls & CLS_MASK;
		if (f->security) { if (!(cls & evm)) continue; }
		else if (cls && evm != EV_ALL && !(cls & evm)) continue;
		if (umatch && !umatch[x->unit]) continue;
		if (nt) {
			char tmp[8], lo_buf[MAXLINE + 160];
			size_t len;
			const char *t = get_text(v, x, tmp, &len);
			size_t k = 0;
			const char *un = v->units[x->unit];
			for (; un[k] && k < 48; k++) lo_buf[k] = (char)tolower((unsigned char)un[k]);
			lo_buf[k++] = ' ';
			for (size_t j = 0; j < len && k < sizeof lo_buf - 1; j++) lo_buf[k++] = (char)tolower((unsigned char)t[j]);
			int ok = 1;
			for (int j = 0; j < nt && ok; j++) {
				int found = memmem(lo_buf, k, terms[j].t, terms[j].len) != NULL;
				if (terms[j].neg ? found : !found) ok = 0;
			}
			if (!ok) continue;
		}
		v->view[v->nview++] = i;
	}
	free(umatch);
	return (int)v->nview;
}

/* ---------------------------------------------------------------- 匯出（可去識別化） */

typedef struct { char users[24][48]; int nu; char host[96]; } Anon;

static void anon_init(Anon *a)
{
	memset(a, 0, sizeof *a);
	dr_hostname(a->host, sizeof a->host);
	char p[INTR_PATH];
	char *t = intr_slurp_max(intr_R(p, sizeof p, "/etc/passwd"), 1 << 20, NULL);
	for (char *l = t; t && *l && a->nu < 24; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		char name[48]; int uid;
		if (sscanf(l, "%47[^:]:%*[^:]:%d", name, &uid) == 2 && uid >= 1000 && uid < 60000 && strlen(name) >= 3 && strcmp(name, "nobody")) snprintf(a->users[a->nu++], 48, "%s", name);
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
}

static void anon_text(const Anon *a, const char *in, char *out, size_t n)
{
	size_t o = 0;
	const char *p = in;
	while (*p && o + 12 < n) {
		/* 使用者名稱：已知帳號，以及「for X」「user X」「user=X」之後的詞 */
		int done = 0;
		static const char *kw[] = { " for invalid user ", " for user ", "Invalid user ", " for ", "user=", "USER=", " user ", "login user=" };
		for (size_t k = 0; k < LEN(kw) && !done; k++) {
			size_t kl = strlen(kw[k]);
			if (!strncmp(p, kw[k], kl)) {
				const char *q = p + kl;
				size_t wl = 0;
				while (q[wl] && q[wl] != ' ' && q[wl] != ',' && q[wl] != ';' && q[wl] != ')' && q[wl] != '\'' && q[wl] != ':') wl++;
				if (wl && strncmp(q, "from", 4) && strncmp(q, "user", 4)) {
					o += (size_t)snprintf(out + o, n - o, "%.*s%s", (int)kl, p, _("（使用者）"));
					p = q + wl;
					done = 1;
				}
			}
		}
		if (done) continue;
		for (int i = 0; i < a->nu && !done; i++) {
			size_t l = strlen(a->users[i]);
			if (!strncmp(p, a->users[i], l) && !isalnum((unsigned char)p[l]) && (p == in || !isalnum((unsigned char)p[-1]))) { o += (size_t)snprintf(out + o, n - o, "%s", _("（使用者）")); p += l; done = 1; }
		}
		if (!done && a->host[0] && strlen(a->host) >= 3 && !strncmp(p, a->host, strlen(a->host))) { o += (size_t)snprintf(out + o, n - o, "%s", _("（主機）")); p += strlen(a->host); done = 1; }
		if (!done && isdigit((unsigned char)*p) && (p == in || (!isdigit((unsigned char)p[-1]) && p[-1] != '.'))) {
			unsigned x1, x2, x3, x4;
			int len = 0;
			if (sscanf(p, "%u.%u.%u.%u%n", &x1, &x2, &x3, &x4, &len) == 4 && x1 < 256 && x2 < 256 && x3 < 256 && x4 < 256 && !isdigit((unsigned char)p[len]) && p[len] != '.') {
				o += (size_t)snprintf(out + o, n - o, "%u.%u.%u.x", x1, x2, x3);
				p += len; done = 1;
			}
		}
		if (!done && (isxdigit((unsigned char)*p)) && (p == in || p[-1] == ' ' || p[-1] == '=')) {
			/* IPv6：保留前 3 組 */
			const char *q = p;
			int colons = 0;
			while (isxdigit((unsigned char)*q) || *q == ':') { if (*q == ':') colons++; q++; }
			if (colons >= 4 && q - p >= 7) {
				int g = 0;
				const char *r = p;
				while (r < q && g < 3) { if (*r == ':') g++; r++; }
				o += (size_t)snprintf(out + o, n - o, "%.*s:x", (int)(r - p - 1), p);
				p = q; done = 1;
			}
		}
		if (!done) out[o++] = *p++;
	}
	out[o] = 0;
}

static void jputs(FILE *f, const char *s)
{
	fputc('"', f);
	for (; *s; s++) { unsigned char c = (unsigned char)*s; if (c == '"' || c == '\\') { fputc('\\', f); fputc(c, f); } else if (c < 0x20) fprintf(f, "\\u%04x", c); else fputc(c, f); }
	fputc('"', f);
}

static void fmt_ts(time_t t, char *out, size_t n)
{
	struct tm tm;
	localtime_r(&t, &tm);
	strftime(out, n, "%Y-%m-%d %H:%M:%S", &tm);
}

int intr_view_export(IView *v, const char *path, int json, int anon, const IFilter *f, long max_rows)
{
	FILE *o = fopen(path, "w");
	if (!o) return -1;
	Anon a;
	if (anon) anon_init(&a);
	long rows = v->nview;
	if (max_rows > 0 && rows > max_rows) rows = max_rows;
	char t0[40] = "-", t1[40] = "-";
	if (rows) { ILine l; intr_view_line(v, 0, &l); fmt_ts(l.ts, t0, sizeof t0); intr_view_line(v, rows - 1, &l); fmt_ts(l.ts, t1, sizeof t1); }
	time_t now = time(NULL);
	char tn[40];
	fmt_ts(now, tn, sizeof tn);
	if (json) {
		fprintf(o, "{\"title\":");
		jputs(o, _("主機醫生日誌匯出"));
		fprintf(o, ",\"exported\":\"%s\",\"anonymized\":%s,\"range\":{\"from\":\"%s\",\"to\":\"%s\"},\"filter\":{\"level_max\":%d,\"security_only\":%s,\"unit\":", tn, anon ? "true" : "false", t0, t1, f->level_max, f->security ? "true" : "false");
		jputs(o, anon ? "" : f->unit);
		fprintf(o, ",\"text\":");
		jputs(o, anon ? "" : f->text);
		fprintf(o, "},\"count\":%ld,\"lines\":[", rows);
	} else {
		fprintf(o, "# %s\n# %s：%s\n# %s：%s ～ %s\n# %s：%ld%s\n", _("主機醫生日誌匯出"), _("匯出時間"), tn, _("時間範圍"), t0, t1, _("行數"), rows, anon ? _("（已去識別化：遮蔽使用者名稱、主機名稱與 IP 末段）") : "");
		if (f->text[0] || f->unit[0] || f->security) fprintf(o, "# %s：%s%s%s%s\n", _("篩選"), f->security ? _("只看安全事件 ") : "", f->unit[0] && !anon ? f->unit : "", f->text[0] && !anon ? " " : "", f->text[0] && !anon ? f->text : "");
		fprintf(o, "#\n");
	}
	static const char *lv[] = { "error", "warning", "info" };
	for (long r = 0; r < rows; r++) {
		ILine l;
		if (intr_view_line(v, r, &l)) continue;
		char ts[40], txt[2400];
		fmt_ts(l.ts, ts, sizeof ts);
		if (anon) anon_text(&a, l.text, txt, sizeof txt); else snprintf(txt, sizeof txt, "%s", l.text);
		if (json) {
			fprintf(o, "%s{\"time\":\"%s\",\"source\":\"%s\",\"level\":\"%s\",\"event\":", r ? "," : "", ts, intr_source_name(l.src), lv[l.level < 3 ? l.level : 2]);
			if (l.ev >= 0) jputs(o, intr_ev_name(l.ev)); else fputs("null", o);
			fprintf(o, ",\"message\":"); jputs(o, txt); fputc('}', o);
		} else if (l.ev >= 0) fprintf(o, "%s [%s] (%s) %s\n", ts, intr_source_name(l.src), intr_ev_name(l.ev), txt);
		else fprintf(o, "%s [%s] %s\n", ts, intr_source_name(l.src), txt);
	}
	if (json) fprintf(o, "]}\n");
	fclose(o);
	return 0;
}

/* ---------------------------------------------------------------- 時間文字 */

int intr_parse_when(const char *s, time_t now, time_t *out)
{
	if (!s || !*s) return 0;
	char *e;
	if (*s == '@') { long long v = strtoll(s + 1, &e, 10); if (*e) return 0; *out = (time_t)v; return 1; }
	if (!strcmp(s, "today") || !strcmp(s, "今天")) { struct tm tm; localtime_r(&now, &tm); tm.tm_hour = tm.tm_min = tm.tm_sec = 0; tm.tm_isdst = -1; *out = mktime(&tm); return 1; }
	if (!strcmp(s, "yesterday") || !strcmp(s, "昨天")) { struct tm tm; localtime_r(&now, &tm); tm.tm_hour = tm.tm_min = tm.tm_sec = 0; tm.tm_mday--; tm.tm_isdst = -1; *out = mktime(&tm); return 1; }
	if (!strcmp(s, "now")) { *out = now; return 1; }
	/* 1h 30m 24h 7d 2w（往前多久；也接受前面有 - 號） */
	const char *p = s;
	if (*p == '-') p++;
	long v = strtol(p, &e, 10);
	if (e != p && v >= 0 && (!strcmp(e, "s") || !strcmp(e, "m") || !strcmp(e, "min") || !strcmp(e, "h") || !strcmp(e, "d") || !strcmp(e, "w"))) {
		long mul = e[0] == 's' ? 1 : e[0] == 'm' ? 60 : e[0] == 'h' ? 3600 : e[0] == 'd' ? 86400 : 604800;
		if (v > 366L * 86400 / mul) v = 366L * 86400 / mul;
		*out = now - v * mul;
		return 1;
	}
	int y, mo, d, h = 0, mi = 0, se = 0;
	int n = sscanf(s, "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se);
	if (n < 3) n = sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se);
	if (n >= 3 && y > 1970 && y < 2200 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31) {
		struct tm tm = { .tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d, .tm_hour = h, .tm_min = mi, .tm_sec = se, .tm_isdst = -1 };
		*out = mktime(&tm);
		return 1;
	}
	return 0;
}

/* ---------------------------------------------------------------- 即時追蹤（只在使用者開啟時；用 inotify 與 journalctl -f，沒有輪詢） */

int intr_view_follow_start(IView *v, int *fds, int max)
{
	int n = 0;
	if (v->inofd < 0) {
		v->inofd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
		if (v->inofd >= 0) for (int i = 0; i < v->nsrc; i++) if (v->src[i].kind != SK_CACHE && v->src[i].fd >= 0 && v->src[i].path[0] == '/') inotify_add_watch(v->inofd, v->src[i].path, IN_MODIFY);
	}
	if (v->inofd >= 0 && n < max) fds[n++] = v->inofd;
	if (v->jfd < 0 && !getenv("POMELO_INTR_JOURNAL") && !*dr_root() && dr_have("journalctl") && open_cache(v, LS_JOURNAL) >= 0) {
		int p[2];
		if (!pipe2(p, O_CLOEXEC | O_NONBLOCK)) {
			pid_t pid = fork();
			if (pid == 0) {
				int nul = open("/dev/null", O_RDWR);
				int fl = fcntl(p[1], F_GETFL);
				fcntl(p[1], F_SETFL, fl & ~O_NONBLOCK);
				dup2(p[1], 1); dup2(nul, 0); dup2(nul, 2);
				execlp("journalctl", "journalctl", "--no-pager", "-q", "-o", "json", "-f", "-n", "0", (char *)NULL);
				_exit(127);
			}
			close(p[1]);
			if (pid > 0) { v->jpid = pid; v->jfd = p[0]; } else close(p[0]);
		}
	}
	if (v->jfd >= 0 && n < max) fds[n++] = v->jfd;
	return n;
}

void intr_view_follow_stop(IView *v)
{
	if (v->inofd >= 0) { close(v->inofd); v->inofd = -1; }
	if (v->jfd >= 0) { close(v->jfd); v->jfd = -1; }
	if (v->jpid > 0) { kill(v->jpid, SIGTERM); waitpid(v->jpid, NULL, 0); v->jpid = 0; }
}

/* 有事件時呼叫：讀新增的內容並加進索引；回傳新增行數（需要重新篩選） */
int intr_view_follow_pump(IView *v)
{
	long before = v->n;
	if (v->inofd >= 0) {
		char b[4096];
		while (read(v->inofd, b, sizeof b) > 0) { }
		for (int i = 0; i < v->nsrc; i++) {
			VSrc *s = &v->src[i];
			if (s->kind == SK_CACHE || s->fd < 0) continue;
			struct stat st;
			if (fstat(s->fd, &st) || st.st_size <= s->pos) continue;
			LCtx c = { .v = v, .si = i, .kind = s->kind, .pri_level = -1 };
			struct tm tm; localtime_r(&s->mtime, &tm); c.year = tm.tm_year + 1900;
			char *buf = malloc((size_t)(st.st_size - s->pos > (4 << 20) ? (4 << 20) : st.st_size - s->pos) + 1);
			ssize_t r = pread(s->fd, buf, (size_t)(st.st_size - s->pos > (4 << 20) ? (4 << 20) : st.st_size - s->pos), s->pos);
			if (r > 0) {
				size_t last = 0;
				for (size_t j = 0; j < (size_t)r; j++) if (buf[j] == '\n') { do_line(&c, buf + last, j - last, (uint64_t)s->pos + last); last = j + 1; }
				s->pos += (off_t)last;
			}
			free(buf);
			s->size = st.st_size;
		}
	}
	if (v->jfd >= 0) {
		ssize_t r;
		while ((r = read(v->jfd, v->jbuf + v->jbl, sizeof v->jbuf - v->jbl - 1)) > 0) {
			v->jbl += (size_t)r;
			size_t last = 0;
			for (size_t j = 0; j < v->jbl; j++) if (v->jbuf[j] == '\n') { journal_line(v, v->jbuf + last, j - last, NULL); last = j + 1; }
			memmove(v->jbuf, v->jbuf + last, v->jbl - last);
			v->jbl -= last;
			if (v->jbl > sizeof v->jbuf - 2) v->jbl = 0;
		}
	}
	/* 新行的時間通常最大；有亂序的話整個重排 */
	for (long i = before > 0 ? before : 1; i < v->n; i++) if (v->e[i].ts < v->e[i - 1].ts) { qsort(v->e, (size_t)v->n, sizeof *v->e, cmp_ent); break; }
	for (long i = before; i < v->n; i++) { for (int k = 0; k < EV_N; k++) if (v->e[i].cls & (1u << k)) v->ev_count[k]++; if (v->e[i].level < 3) v->lvl_count[v->e[i].level]++; }
	return (int)(v->n - before);
}
