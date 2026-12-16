/* SPDX-License-Identifier: GPL-3.0-or-later */
/* quick-lex.c — 快速通道的多國語言（由 quick.c #include）
 *
 * 做法：快速通道的句型（q_*）都是依「標準中文」寫的，維持原樣、一個字都不改（繁中行為與 quick-cases.tsv 不退步）。
 * 其他語言各有一份說法表（quick-lex/<語言>.tsv，gen-lex.py 編成 quick-lex-data.h）：
 * 「說法 → 標準中文」。繁中直接比對失敗時才輪到它：
 *   1. 簡體中文：轉成繁體（zh_convert）再比對，加上少數大陸用語（內存→記憶體）
 *   2. 各語言的說法表：依介面語言（pm_lang）優先，其次英文，再來其他語言（使用者可以用另一種語言下指令）
 * 說法表只做「句型換成標準中文」，不做判斷；要不要執行、對象存不存在，都還是原本的 q_* 決定，安全限制一樣。
 * 沒有母語者校對：各語言說法的自然度沒有驗證過，少一個說法的後果只是交給模型。
 */

typedef struct { int kind; const char *a, *b; } QlRule;   /* kind：0 規則、1 句首客套、2 句尾客套、3 數字、4 整句取代（zh_CN）、5 單位等詞（只換說法裡取出來的那一段） */
/* 每個語言的說法表在執行檔裡是 zlib 壓縮過的文字（每條 kind<Tab>a<Tab>b<換行>），第一次用到才解開成 r（ql_rules）；level：0 只有格式、1 部分支援、2 完整 */
typedef struct { const char *lang; QlRule *r; const unsigned char *z; unsigned zlen, rawlen; int level, n; } QlLang;
typedef struct { unsigned short up, lo; } QlLo;                /* 大寫 → 小寫（非 ASCII） */
typedef struct { unsigned short base, mark, comp; } QlCmp;     /* 基底字元＋組合符號 → 預組合字元（NFC） */
#include <zlib.h>
#include "quick-lex-data.h"

/* 取得這個語言的規則表（第一次用到時解壓縮並解析；失敗回傳只有結尾標記的空表，等於這個語言沒有說法） */
static const QlRule *ql_rules(const QlLang *cl)
{
	static const QlRule none[1] = { { -1, NULL, NULL } };
	QlLang *L = (QlLang *)cl;
	if (L->r) return L->r;
	char *raw = malloc((size_t)L->rawlen + 1);
	QlRule *r = malloc(((size_t)L->n + 1) * sizeof *r);
	uLongf rl = L->rawlen;
	if (!raw || !r || uncompress((Bytef *)raw, &rl, L->z, L->zlen) != Z_OK || rl != L->rawlen) { free(raw); free(r); L->r = (QlRule *)none; return L->r; }
	raw[rl] = 0;
	int k = 0;
	for (char *p = raw; *p && k < L->n;) {
		char *t1 = strchr(p, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL, *nl = t2 ? strchr(t2 + 1, '\n') : NULL;
		if (!nl) break;
		*t1 = *t2 = *nl = 0;
		r[k].kind = atoi(p); r[k].a = t1 + 1; r[k].b = t2 + 1;
		k++;
		p = nl + 1;
	}
	r[k] = (QlRule){ -1, NULL, NULL };
	L->r = r;   /* raw 不釋放：規則的字串指在裡面 */
	return L->r;
}

/* ---- 正規化（跟 gen-lex.py 的 fold() 做一樣的事，說法表的說法在產生時就用同一套處理過）----
 * NFC 組合（含韓文音節）→ 逐字：非 ASCII 字母轉小寫、土耳其文 İ ı → i、阿拉伯文去 tashkeel 與 tatweel 並統一 alef／ya、
 * 希伯來文去 niqqud、東阿拉伯／波斯／天城文／孟加拉文數字 → 0–9、零寬與方向控制字元去掉、NBSP → 空白、彎引號 → '
 * → 再組合一次。ASCII 的大小寫不動（比對時本來就不分大小寫，取出來的檔名、程式名稱才不會被改掉）。 */
static int ql_cmp_cmp(const void *a, const void *b)
{
	const QlCmp *x = a, *y = b;
	return x->base != y->base ? (int)x->base - (int)y->base : (int)x->mark - (int)y->mark;
}

static int ql_lo_cmp(const void *a, const void *b) { return (int)((const QlLo *)a)->up - (int)((const QlLo *)b)->up; }

static size_t ql_decode(const char *s, unsigned *cp, size_t max)
{
	size_t n = 0;
	for (const unsigned char *c = (const unsigned char *)s; *c && n < max;) {
		unsigned v; int l;
		if (*c < 0x80) { v = *c; l = 1; }
		else if ((*c & 0xe0) == 0xc0 && c[1]) { v = (*c & 0x1f) << 6 | (c[1] & 0x3f); l = 2; }
		else if ((*c & 0xf0) == 0xe0 && c[1] && c[2]) { v = (*c & 0x0f) << 12 | (c[1] & 0x3f) << 6 | (c[2] & 0x3f); l = 3; }
		else if ((*c & 0xf8) == 0xf0 && c[1] && c[2] && c[3]) { v = (*c & 0x07) << 18 | (c[1] & 0x3f) << 12 | (c[2] & 0x3f) << 6 | (c[3] & 0x3f); l = 4; }
		else { v = *c; l = 1; }
		cp[n++] = v;
		c += l;
	}
	return n;
}

static size_t ql_encode(const unsigned *cp, size_t n, char *out, size_t cap)
{
	size_t o = 0;
	for (size_t i = 0; i < n && o + 5 < cap; i++) {
		unsigned v = cp[i];
		if (v < 0x80) out[o++] = (char)v;
		else if (v < 0x800) { out[o++] = (char)(0xc0 | v >> 6); out[o++] = (char)(0x80 | (v & 0x3f)); }
		else if (v < 0x10000) { out[o++] = (char)(0xe0 | v >> 12); out[o++] = (char)(0x80 | ((v >> 6) & 0x3f)); out[o++] = (char)(0x80 | (v & 0x3f)); }
		else { out[o++] = (char)(0xf0 | v >> 18); out[o++] = (char)(0x80 | ((v >> 12) & 0x3f)); out[o++] = (char)(0x80 | ((v >> 6) & 0x3f)); out[o++] = (char)(0x80 | (v & 0x3f)); }
	}
	out[o] = 0;
	return o;
}

static size_t ql_compose(unsigned *cp, size_t n)
{
	size_t o = 0;
	for (size_t i = 0; i < n; i++) {
		unsigned v = cp[i];
		if (o && v >= 0x300) {
			unsigned p = cp[o - 1];
			if (p >= 0x1100 && p <= 0x1112 && v >= 0x1161 && v <= 0x1175) { cp[o - 1] = 0xAC00 + ((p - 0x1100) * 21 + (v - 0x1161)) * 28; continue; }
			if (p >= 0xAC00 && p <= 0xD7A3 && (p - 0xAC00) % 28 == 0 && v >= 0x11A8 && v <= 0x11C2) { cp[o - 1] = p + (v - 0x11A7); continue; }
			QlCmp key = { (unsigned short)p, (unsigned short)v, 0 };
			if (p < 0x10000 && v < 0x10000) {
				const QlCmp *h = bsearch(&key, ql_comp, LEN(ql_comp), sizeof ql_comp[0], ql_cmp_cmp);
				if (h) { cp[o - 1] = h->comp; continue; }
			}
		}
		cp[o++] = v;
	}
	return o;
}

static void ql_fold(char *s, size_t cap)
{
	if (!s || !*s) return;
	int ascii = 1;
	for (const unsigned char *c = (const unsigned char *)s; *c; c++) if (*c >= 0x80) { ascii = 0; break; }
	if (ascii) return;
	unsigned cp[1100], o2[1300];
	size_t n = ql_decode(s, cp, 1024);
	n = ql_compose(cp, n);
	size_t m = 0;
	for (size_t i = 0; i < n && m + 3 < LEN(o2); i++) {
		unsigned v = cp[i];
		if (v < 0x80) { o2[m++] = v; continue; }
		if (v == 0xA0 || v == 0x202F || v == 0x2009) { o2[m++] = ' '; continue; }
		if (v == 0x2019 || v == 0x2018 || v == 0x2BC) { o2[m++] = '\''; continue; }
		if (v == 0x200B || v == 0x200C || v == 0x200D || v == 0x200E || v == 0x200F || v == 0xFEFF || v == 0x2060 || v == 0x61C ||
		    (v >= 0x202A && v <= 0x202E) || (v >= 0x2066 && v <= 0x2069)) continue;
		if (v >= 0x660 && v <= 0x669) { o2[m++] = '0' + v - 0x660; continue; }
		if (v >= 0x6F0 && v <= 0x6F9) { o2[m++] = '0' + v - 0x6F0; continue; }
		if (v >= 0x966 && v <= 0x96F) { o2[m++] = '0' + v - 0x966; continue; }
		if (v >= 0x9E6 && v <= 0x9EF) { o2[m++] = '0' + v - 0x9E6; continue; }
		if ((v >= 0x64B && v <= 0x65F) || v == 0x670 || v == 0x640) continue;
		if (v == 0x622 || v == 0x623 || v == 0x625 || v == 0x671) { o2[m++] = 0x627; continue; }
		if (v == 0x649) { o2[m++] = 0x64A; continue; }
		if (v >= 0x591 && v <= 0x5C7 && v != 0x5BE) continue;
		if (v == 0x5F3) { o2[m++] = '\''; continue; }
		if (v == 0x5F4) { o2[m++] = '"'; continue; }
		if (v == 0x130 || v == 0x131) { o2[m++] = 'i'; continue; }
		if (v >= 0x958 && v <= 0x95F) {   /* NFC 本來就是分解式（組合排除）：क़ = क ＋ nukta */
			static const unsigned base[8] = { 0x915, 0x916, 0x917, 0x91C, 0x921, 0x922, 0x92B, 0x92F };
			o2[m++] = base[v - 0x958]; o2[m++] = 0x93C; continue;
		}
		if (v == 0x9DC || v == 0x9DD || v == 0x9DF) { o2[m++] = v == 0x9DC ? 0x9A1 : v == 0x9DD ? 0x9A2 : 0x9AF; o2[m++] = 0x9BC; continue; }
		QlLo k = { (unsigned short)v, 0 };
		if (v < 0x10000) {
			const QlLo *h = bsearch(&k, ql_lower, LEN(ql_lower), sizeof ql_lower[0], ql_lo_cmp);
			if (h) { o2[m++] = h->lo; continue; }
		}
		o2[m++] = v;
	}
	m = ql_compose(o2, m);
	size_t need = 0;
	char tmp[1400];
	need = ql_encode(o2, m, tmp, sizeof tmp);
	if (need + 1 <= cap) memcpy(s, tmp, need + 1);
}

typedef struct { const char *s; size_t n; } QlCap;

static int ql_al(int c) { return (c | 32) >= 'a' && (c | 32) <= 'z'; }

/* 比對說法 p 與句子 s（s0 是整句開頭）。空白：說法裡的空白對應句子裡零個以上空白 */
static int ql_m(const char *p, const char *s, const char *s0, QlCap *cap, int depth)
{
	if (depth > 12) return 0;
	unsigned char pc = 0;   /* 上一個比對過的說法位元組 */
	for (;;) {
		while (*p == ' ') { p++; while (*s == ' ') s++; }
		if (!*p) { while (*s == ' ') s++; return !*s; }
		if (*p == '[' || *p == '{') {
			char close = *p == '[' ? ']' : '}';
			const char *e = strchr(p, close);
			if (!e) return 0;
			const char *rest = e + 1, *a = p + 1;
			for (;;) {
				const char *bar = memchr(a, '|', (size_t)(e - a));
				size_t l = bar ? (size_t)(bar - a) : (size_t)(e - a);
				char tmp[640];
				if (l + strlen(rest) + 1 < sizeof tmp) {
					snprintf(tmp, sizeof tmp, "%.*s%s", (int)l, a, rest);
					if (ql_m(tmp, s, s0, cap, depth + 1)) return 1;
				}
				if (!bar) break;
				a = bar + 1;
			}
			if (*p == '[') return ql_m(rest, s, s0, cap, depth + 1);
			return 0;
		}
		if (*p == '$' && p[1] >= '1' && p[1] <= '3') {
			int k = p[1] - '1';
			const char *rest = p + 2;
			while (*s == ' ') s++;
			if (s > s0 && ql_al(s[-1]) && ql_al(*s)) return 0;
			const char *r2 = rest;
			while (*r2 == ' ') r2++;
			size_t len = strlen(s);
			if (!*r2) {   /* 最後一段：全部 */
				while (len && s[len - 1] == ' ') len--;
				if (!len) return 0;
				cap[k].s = s; cap[k].n = len;
				return 1;
			}
			for (size_t i = 1; i <= len; i++) {
				if (ql_al(s[i - 1]) && ql_al(s[i])) continue;   /* 不從英文單字中間切開 */
				size_t n = i;
				while (n && s[n - 1] == ' ') n--;
				if (!n) continue;
				cap[k].s = s; cap[k].n = n;
				if (ql_m(rest, s + i, s0, cap, depth + 1)) return 1;
			}
			return 0;
		}
		if ((unsigned char)*p >= 0x80) while (*s == ' ') s++;
		if (*p != *s && !(((unsigned char)*p < 0x80) && tolower((unsigned char)*p) == tolower((unsigned char)*s))) {
			/* 拉丁字母的大寫（Ö、É）：UTF-8 的第二個位元組差 0x20 */
			if (!(pc == 0xc3 && s > s0 && (unsigned char)s[-1] == 0xc3 &&
			      (unsigned char)*s >= 0x80 && (unsigned char)*s <= 0x9e && (unsigned char)*s != 0x97 && (unsigned char)*s + 0x20 == (unsigned char)*p)) return 0;
		}
		pc = (unsigned char)*p;
		p++; s++;
	}
}

/* 數字說法換成阿拉伯數字（twenty five → 25）；只換整個字 */
static void ql_numbers(const QlLang *L, char *w, size_t n)
{
	int any = 0;
	const QlRule *R = ql_rules(L);
	for (const QlRule *r = R; r->kind >= 0; r++) if (r->kind == 3) { any = 1; break; }
	if (!any) return;
	char out[1024];
	size_t o = 0;
	int prev_tens = -1;       /* 剛吃到的十位數的值（後面接個位數就加起來） */
	size_t prev_at = 0;
	for (const char *c = w; *c && o + 24 < sizeof out;) {
		if (!ql_al(*c) && (unsigned char)*c < 0x80) { out[o++] = *c++; if (!isspace((unsigned char)out[o - 1]) && out[o - 1] != '-') prev_tens = -1; continue; }
		const char *e = c;
		while (*e && (ql_al(*e) || (unsigned char)*e >= 0x80)) e++;
		size_t l = (size_t)(e - c);
		int val = -1;
		for (const QlRule *r = R; r->kind >= 0; r++)
			if (r->kind == 3 && strlen(r->a) == l && !strncasecmp(r->a, c, l)) { val = atoi(r->b); break; }
		if (val >= 0) {
			if (prev_tens >= 0 && val >= 1 && val <= 9) { o = prev_at; val += prev_tens; prev_tens = -1; }
			else prev_tens = val >= 20 && val % 10 == 0 ? val : -1;
			prev_at = o;
			o += (size_t)snprintf(out + o, sizeof out - o, "%d", val);
		} else { memcpy(out + o, c, l); o += l; prev_tens = -1; }
		c = e;
	}
	out[o] = 0;
	snprintf(w, n, "%s", out);
}

/* 取出來的那一段：去掉頭尾的引號，單位等詞（@unit）換成標準中文（kilometers → 公里）；整個字才換 */
static void ql_slot(const QlLang *L, const QlCap *c, char *out, size_t n)
{
	const QlRule *R = ql_rules(L);
	char t[512];
	size_t l = c->n < sizeof t - 1 ? c->n : sizeof t - 1;
	memcpy(t, c->s, l);
	t[l] = 0;
	char *b = t;
	for (;;) {   /* 頭尾的引號 */
		size_t k = strlen(b);
		if (k && strchr("\"'`", b[k - 1])) { b[k - 1] = 0; continue; }
		if (*b && strchr("\"'`", *b)) { b++; continue; }
		if (k >= 3 && (!strcmp(b + k - 3, "”") || !strcmp(b + k - 3, "」") || !strcmp(b + k - 3, "’"))) { b[k - 3] = 0; continue; }
		if (!strncmp(b, "“", 3) || !strncmp(b, "「", 3) || !strncmp(b, "‘", 3)) { b += 3; continue; }
		break;
	}
	size_t o = 0;
	for (const char *c2 = b; *c2 && o + 8 < n;) {
		if (ql_al(*c2)) {
			const char *e = c2;
			while (ql_al(*e)) e++;
			size_t wl = (size_t)(e - c2);
			const QlRule *hit = NULL;
			for (const QlRule *r = R; r->kind >= 0 && !hit; r++)
				if (r->kind == 5 && strlen(r->a) == wl && !strncasecmp(r->a, c2, wl)) hit = r;
			if (hit) o += (size_t)snprintf(out + o, n - o, "%s", hit->b);
			else { memcpy(out + o, c2, wl); o += wl; }
			c2 = e;
		} else out[o++] = *c2++;
	}
	out[o] = 0;
}

/* 一種語言的說法表：把 q 換成標準中文；回傳 1 = 有規則符合 */
static int ql_rewrite(const QlLang *L, const char *q, char *out, size_t n, int *cursor)
{
	const QlRule *R = ql_rules(L);
	if (strlen(q) > 160) return 0;   /* 固定指令都很短；太長的句子不比對（也避免說法裡的可有可無／二選一組合在長句上變慢） */
	char w[1024];
	snprintf(w, sizeof w, "%s", q);
	ql_fold(w, sizeof w);
	size_t l = strlen(w);
	for (;;) {   /* 句尾標點、空白 */
		while (l && (isspace((unsigned char)w[l - 1]) || strchr(".,!?;:", w[l - 1]))) w[--l] = 0;
		if (l >= 3 && (!strcmp(w + l - 3, "。") || !strcmp(w + l - 3, "！") || !strcmp(w + l - 3, "？") || !strcmp(w + l - 3, "।") || !strcmp(w + l - 3, "…"))) { w[l -= 3] = 0; continue; }
		if (l >= 2 && (!strcmp(w + l - 2, "؟") || !strcmp(w + l - 2, "،") || !strcmp(w + l - 2, "؛"))) { w[l -= 2] = 0; continue; }   /* 阿拉伯文的問號、逗號、分號 */
		break;
	}
	{   /* 句首的西班牙文問號、驚嘆號 */
		char *b = w;
		while (!strncmp(b, "¿", 2) || !strncmp(b, "¡", 2)) b += 2;
		if (b != w) memmove(w, b, strlen(b) + 1);
	}
	ql_numbers(L, w, sizeof w);
	for (int changed = 1; changed;) {   /* 句首、句尾的客套話 */
		changed = 0;
		char *b = w;
		while (*b == ' ') b++;
		for (const QlRule *r = R; r->kind >= 0; r++) {
			size_t pl = strlen(r->a);
			size_t bl = strlen(b);
			if (r->kind == 1 && bl > pl && !strncasecmp(b, r->a, pl) && !(ql_al(r->a[pl - 1]) && ql_al(b[pl]))) {
				memmove(w, b + pl, strlen(b + pl) + 1);
				b = w;
				while (*b == ' ' || *b == ',') b++;
				memmove(w, b, strlen(b) + 1);
				changed = 1;
			} else if (r->kind == 2 && bl > pl && !strcasecmp(b + bl - pl, r->a) && !(ql_al(r->a[0]) && ql_al(b[bl - pl - 1]))) {
				b[bl - pl] = 0;
				size_t k = strlen(b);
				while (k && (b[k - 1] == ' ' || b[k - 1] == ',')) b[--k] = 0;
				memmove(w, b, strlen(b) + 1);
				changed = 1;
			}
		}
	}
	for (const QlRule *r = R + *cursor; r->kind >= 0; r++) {
		if (r->kind) continue;
		QlCap cap[3] = { { 0 } };
		if (!ql_m(r->a, w, w, cap, 0)) continue;
		size_t o = 0;
		int final = r->b[0] == '!';   /* 輸出以 ! 開頭：這條說法很確定，換出來的句子接不住就不要再試後面的規則 */
		for (const char *t = r->b + final; *t && o + 2 < n; t++) {
			if (*t == '$' && t[1] >= '1' && t[1] <= '3' && cap[t[1] - '1'].s) {
				char sl[512];
				ql_slot(L, &cap[t[1] - '1'], sl, sizeof sl);
				for (size_t i = 0; sl[i] && o + 2 < n; i++) out[o++] = sl[i];
				t++;
			} else out[o++] = *t;
		}
		out[o] = 0;
		*cursor = (int)(r - R) + 1;   /* 這條換出來的句子接不住時，從下一條繼續 */
		return final ? 2 : 1;
	}
	return 0;
}

/* 簡體中文：轉成繁體，再把大陸用語換成台灣用語（說法表裡的 @sub）；沒有變化回傳 0 */
static int ql_simplified(const char *q, char *out, size_t n)
{
	int cjk = 0;
	for (const unsigned char *c = (const unsigned char *)q; *c; c++) if (*c >= 0xe3) { cjk = 1; break; }
	if (!cjk) return 0;
	char t[1024];
	zh_convert(q, ZH_TW, t, sizeof t);
	for (size_t i = 0; i < LEN(qlex_langs); i++) {
		if (strcmp(qlex_langs[i].lang, "zh_CN")) continue;
		for (const QlRule *r = ql_rules(&qlex_langs[i]); r->kind >= 0; r++) {
			if (r->kind != 4) continue;
			size_t al = strlen(r->a), bl = strlen(r->b);
			for (char *f = strstr(t, r->a); f; f = strstr(f + bl, r->a)) {
				if (strlen(t) - al + bl + 1 >= sizeof t) break;
				memmove(f + bl, f + al, strlen(f + al) + 1);
				memcpy(f, r->b, bl);
			}
		}
	}
	if (!strcmp(t, q)) return 0;
	snprintf(out, n, "%s", t);
	return 1;
}

/* 介面語言對應到說法表的名稱（pt_BR、pt_PT、zh_CN 照用，其餘取底線前面：de_DE → de、fil_PH → fil） */
static void ql_cur(char *out, size_t n)
{
	const char *l = pm_lang();
	snprintf(out, n, "%s", l ? l : "");
	if (strcmp(out, "pt_BR") && strcmp(out, "pt_PT") && strcmp(out, "zh_CN")) out[strcspn(out, "_")] = 0;
}

/* 說法表的支援程度（0 只有格式、1 部分、2 完整；-1 沒有這個語言） */
static int ql_level(const char *lang)
{
	for (size_t i = 0; i < LEN(qlex_langs); i++) if (!strcmp(qlex_langs[i].lang, lang)) return qlex_langs[i].level;
	return -1;
}

static int quick_parse0(const char *q, QPlan *p);

static int ql_ascii(const char *q)
{
	for (const unsigned char *c = (const unsigned char *)q; *c; c++) if (*c >= 0x80) return 0;
	return 1;
}

static int ql_ascii_letters(const char *q)
{
	int al = 0;
	for (const unsigned char *c = (const unsigned char *)q; *c; c++) { if (*c >= 0x80) return 0; if (ql_al(*c)) al = 1; }
	return al;
}

/* 依序試各語言的說法表（介面語言、英文、其他）：換成標準中文、而且 q_* 接得住才算 */
static int qlex_try(const char *q, QPlan *p)
{
	char cur[32], re[1024];
	int dbg = getenv("POMELO_QLEX_DEBUG") != NULL;
	ql_cur(cur, sizeof cur);
	const char *first[] = { cur, "en" };
	for (int pass = 0; pass < 3; pass++)
		for (size_t i = 0; i < LEN(qlex_langs); i++) {
			const QlLang *L = &qlex_langs[i];
			int isfirst = !strcmp(L->lang, first[0]) || !strcmp(L->lang, first[1]);
			int want = pass == 0 ? !strcmp(L->lang, first[0]) : pass == 1 ? (!strcmp(L->lang, first[1]) && strcmp(first[0], first[1])) : !isfirst;
			if (!want || !strcmp(L->lang, "zh_CN") || !strcmp(L->lang, "zh") || !L->n) continue;
			for (int cursor = 0, r; (r = ql_rewrite(L, q, re, sizeof re, &cursor));) {
				if (dbg) fprintf(stderr, "[qlex] %s → %s\n", L->lang, re);
				if (quick_parse0(re, p)) return 1;
				if (r == 2) return 0;
			}
		}
	return 0;
}

/* 整句只有英文字母、數字、標點：說法表優先（原本的比對會把「search for files named report」切成怪查詢），接不住再走原本的 */
static int qlex_first(const char *q, QPlan *p)
{
	return ql_ascii_letters(q) && qlex_try(q, p);
}

/* 繁中（原本的比對）失敗之後：簡體中文（轉成繁體）、中文共用的說法表（zh）、其他語言的說法表 */
static int qlex_parse(const char *q, QPlan *p)
{
	char conv[1024], re[1024];
	int dbg = getenv("POMELO_QLEX_DEBUG") != NULL;
	if (ql_ascii(q)) return 0;
	const char *cand[2] = { q, NULL };
	if (ql_simplified(q, conv, sizeof conv)) {
		if (dbg) fprintf(stderr, "[qlex] zh_CN → %s\n", conv);
		if (quick_parse0(conv, p)) return 1;
		cand[1] = conv;
	}
	for (size_t i = 0; i < LEN(qlex_langs); i++) {
		if (strcmp(qlex_langs[i].lang, "zh")) continue;
		for (int k = 0; k < 2 && cand[k]; k++)
			for (int cursor = 0, r; (r = ql_rewrite(&qlex_langs[i], cand[k], re, sizeof re, &cursor));) {
				if (dbg) fprintf(stderr, "[qlex] zh → %s\n", re);
				if (quick_parse0(re, p)) return 1;
				if (r == 2) break;
			}
	}
	return qlex_try(q, p);
}
