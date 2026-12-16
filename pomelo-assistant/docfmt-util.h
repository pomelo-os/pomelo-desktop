/* SPDX-License-Identifier: GPL-3.0-or-later */
/* docfmt-util.h — 三個格式層共用的小函式（static inline，每個編譯單元各有一份） */
#ifndef POMELO_ASSISTANT_DOCFMT_UTIL_H
#define POMELO_ASSISTANT_DOCFMT_UTIL_H
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct { char *s; size_t n, cap; } DfB;

static inline void dfb_put(DfB *b, const char *s, size_t n)
{
	if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2 + 64; b->s = realloc(b->s, b->cap); }
	memcpy(b->s + b->n, s, n);
	b->n += n;
	b->s[b->n] = 0;
}
static inline void dfb_str(DfB *b, const char *s) { dfb_put(b, s, strlen(s)); }
static inline void dfb_fmt(DfB *b, const char *fmt, ...)
{
	char tmp[2048];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	dfb_str(b, tmp);
}
static inline char *dfb_take(DfB *b) { return b->s ? b->s : strdup(""); }

static inline void df_seterr(char *err, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, 320, fmt, ap);
	va_end(ap);
}

/* UTF-8：往後數 nchar 個字（不是位元組）的位元組長度 */
static inline size_t df_u8len(const char *s, int nchar)
{
	size_t i = 0;
	while (s[i] && nchar > 0) {
		i++;
		while (((unsigned char)s[i] & 0xc0) == 0x80) i++;
		nchar--;
	}
	return i;
}
static inline int df_u8count(const char *s)
{
	int n = 0;
	for (; *s; s++) if (((unsigned char)*s & 0xc0) != 0x80) n++;
	return n;
}

/* 摘錄 s 的前 maxchar 個字，換行換成「⏎」，太長加「…」；寫進 out */
static inline void df_snip(char *out, size_t n, const char *s, int maxchar)
{
	size_t l = df_u8len(s, maxchar), o = 0;
	for (size_t i = 0; i < l && o + 4 < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if (c == '\n') { memcpy(out + o, "⏎", 3); o += 3; }
		else if (c < 0x20 || c == 0x7f) out[o++] = ' ';
		else out[o++] = (char)c;
	}
	if (s[l] && o + 4 < n) { memcpy(out + o, "…", 3); o += 3; }
	out[o] = 0;
}

/* 內容是否合法：UTF-8、沒有 NUL 以外的控制字元（換行、tab 可以）；長度上限 */
static inline int df_text_ok(const char *s, size_t maxlen)
{
	size_t n = strlen(s);
	if (n > maxlen) return 0;
	for (size_t i = 0; i < n;) {
		unsigned c = (unsigned char)s[i];
		int l = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 && c >= 0xc2 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 && c <= 0xf4 ? 4 : 0;
		if (!l || i + (size_t)l > n) return 0;
		for (int k = 1; k < l; k++) if (((unsigned char)s[i + (size_t)k] & 0xc0) != 0x80) return 0;
		if (l == 1 && (c < 0x20 || c == 0x7f) && c != '\n' && c != '\t' && c != '\r') return 0;
		i += (size_t)l;
	}
	return 1;
}

static inline const char *df_ext(const char *path)
{
	const char *d = strrchr(path, '.'), *sl = strrchr(path, '/');
	return d && (!sl || d > sl) ? d + 1 : "";
}

/* 把 \r\n 變成 \n，去掉結尾的換行（複製一份，呼叫者 free） */
static inline char *df_norm_nl(const char *s)
{
	size_t n = strlen(s), o = 0;
	char *r = malloc(n + 1);
	for (size_t i = 0; i < n; i++) {
		if (s[i] == '\r') { if (i + 1 < n && s[i + 1] == '\n') continue; r[o++] = '\n'; continue; }
		r[o++] = s[i];
	}
	while (o && r[o - 1] == '\n') o--;
	r[o] = 0;
	return r;
}
#endif
