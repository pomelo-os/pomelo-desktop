/* SPDX-License-Identifier: GPL-3.0-or-later */
/* zh.c — 語音輸入的文字整理（資料表在 zh-data.c，由 gen-zh.py 產生）
 *
 * 語音辨識（SenseVoice）說國語時輸出簡體字：介面是台灣、香港的中文時轉成繁體。
 * 短短一句指令沒有上下文，常常聽成同音的別的字（「終端機」→「中断剂」）：跟已知的詞比對讀音，一樣就換回來。
 */
#include "zh.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXCP 1024

static int dec(const char *s, unsigned *cp, int max)
{
	int n = 0;
	const unsigned char *p = (const unsigned char *)s;
	while (*p && n < max) {
		unsigned c = *p;
		int l = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
		if (l > 1) {
			c &= l == 2 ? 0x1f : l == 3 ? 0x0f : 0x07;
			for (int i = 1; i < l; i++) {
				if ((p[i] & 0xc0) != 0x80) { l = 1; c = 0xfffd; break; }
				c = c << 6 | (p[i] & 0x3f);
			}
		}
		cp[n++] = c;
		p += l;
	}
	return n;
}

static size_t enc(unsigned c, char *o)
{
	if (c < 0x80) { o[0] = (char)c; return 1; }
	if (c < 0x800) { o[0] = (char)(0xc0 | c >> 6); o[1] = (char)(0x80 | (c & 63)); return 2; }
	if (c < 0x10000) { o[0] = (char)(0xe0 | c >> 12); o[1] = (char)(0x80 | (c >> 6 & 63)); o[2] = (char)(0x80 | (c & 63)); return 3; }
	o[0] = (char)(0xf0 | c >> 18); o[1] = (char)(0x80 | (c >> 12 & 63)); o[2] = (char)(0x80 | (c >> 6 & 63)); o[3] = (char)(0x80 | (c & 63));
	return 4;
}

static unsigned map(const unsigned (*t)[2], int n, unsigned c)
{
	int lo = 0, hi = n - 1;
	while (lo <= hi) {
		int m = (lo + hi) / 2;
		if (t[m][0] == c) return t[m][1];
		if (t[m][0] < c) lo = m + 1; else hi = m - 1;
	}
	return c;
}

/* 從 s 開始、剛好 len 個位元組的詞組；回傳繁體，沒有 NULL */
static const char *phrase(const char *s, size_t len)
{
	int lo = 0, hi = zh_phr_n - 1;
	while (lo <= hi) {
		int m = (lo + hi) / 2;
		const char *k = zh_phr + zh_phr_off[m];
		size_t kl = strlen(k);
		int c = memcmp(k, s, kl < len ? kl : len);
		if (!c) c = kl < len ? -1 : kl > len ? 1 : 0;
		if (!c) return k + kl + 1;
		if (c < 0) lo = m + 1; else hi = m - 1;
	}
	return NULL;
}

void zh_convert(const char *in, int to, char *out, size_t n)
{
	if (!n) return;
	if (to == ZH_KEEP) { snprintf(out, n, "%s", in); return; }
	unsigned cp[MAXCP];
	int nc = dec(in, cp, MAXCP);
	size_t o = 0;
	for (int i = 0; i < nc;) {
		/* 最長的詞組（最多 6 個字） */
		int took = 0;
		for (int len = nc - i < 6 ? nc - i : 6; len >= 2 && !took; len--) {
			char key[32];
			size_t kl = 0;
			for (int k = 0; k < len; k++) kl += enc(cp[i + k], key + kl);
			const char *t = phrase(key, kl);
			if (!t) continue;
			unsigned tc[8];
			int tn = dec(t, tc, 8);
			for (int k = 0; k < tn && o + 5 < n; k++) {
				unsigned c = tc[k];
				c = map(to == ZH_TW ? zh_tw : zh_hk, to == ZH_TW ? zh_tw_n : zh_hk_n, c);
				o += enc(c, out + o);
			}
			i += len;
			took = 1;
		}
		if (took) continue;
		unsigned c = cp[i] == 0x53f0 && to == ZH_TW ? 0x53f0 : map(zh_s2t, zh_s2t_n, cp[i]);   /* 台灣慣用「台」（不轉成「臺」） */
		c = map(to == ZH_TW ? zh_tw : zh_hk, to == ZH_TW ? zh_tw_n : zh_hk_n, c);
		if (o + 5 >= n) break;
		o += enc(c, out + o);
		i++;
	}
	out[o] = 0;
	if (to == ZH_TW) {
		/* 詞組裡的「臺」也換成台灣慣用的「台」（台北、台灣）；「荧幕」在台灣寫「螢幕」 */
		for (char *p = strstr(out, "臺"); p; p = strstr(p, "臺")) memcpy(p, "台", 3);
		static const char *const tw[][2] = { { "熒幕", "螢幕" }, { "熒光", "螢光" }, { "熒屏", "螢幕" } };
		for (unsigned k = 0; k < sizeof tw / sizeof tw[0]; k++)
			for (char *p = strstr(out, tw[k][0]); p; p = strstr(p + 6, tw[k][0])) memcpy(p, tw[k][1], 6);
	}
}

static int readings(unsigned c, const unsigned short **r)
{
	if (c > 0xffff) return 0;
	int lo = 0, hi = zh_py_n - 1;
	while (lo <= hi) {
		int m = (lo + hi) / 2;
		if (zh_py_cp[m] == c) { *r = zh_py_rd + zh_py_off[m]; return zh_py_off[m + 1] - zh_py_off[m]; }
		if (zh_py_cp[m] < c) lo = m + 1; else hi = m - 1;
	}
	return 0;
}

int zh_same_sound(unsigned a, unsigned b)
{
	if (a == b) return 1;
	const unsigned short *ra, *rb;
	int na = readings(a, &ra), nb = readings(b, &rb);
	for (int i = 0; i < na; i++)
		for (int k = 0; k < nb; k++) if (ra[i] == rb[k]) return 1;
	return 0;
}

static int is_han(unsigned c) { return (c >= 0x4e00 && c <= 0x9fff) || (c >= 0x3400 && c <= 0x4dbf); }

int zh_fix_sound(char *s, size_t n, const char *const *words, int nwords)
{
	unsigned cp[MAXCP];
	unsigned char fixed[MAXCP] = { 0 };
	int nc = dec(s, cp, MAXCP), changes = 0;
	/* 長的詞先比 */
	for (int want = 8; want >= 2; want--) {
		for (int w = 0; w < nwords; w++) {
			unsigned wc[16];
			int wn = dec(words[w], wc, 16);
			if (wn != want) continue;
			int ok = 1;
			for (int k = 0; k < wn && ok; k++) if (!is_han(wc[k])) ok = 0;
			if (!ok) continue;
			for (int i = 0; i + wn <= nc; i++) {
				int same = 1, diff = 0;
				for (int k = 0; k < wn && same; k++) {
					if (fixed[i + k] || !is_han(cp[i + k]) || !zh_same_sound(cp[i + k], wc[k])) same = 0;
					else if (cp[i + k] != wc[k]) diff = 1;
				}
				if (!same) continue;
				for (int k = 0; k < wn; k++) { cp[i + k] = wc[k]; fixed[i + k] = 1; }
				changes += diff;
				i += wn - 1;
			}
		}
	}
	if (!changes) return 0;
	size_t o = 0;
	for (int i = 0; i < nc && o + 5 < n; i++) o += enc(cp[i], s + o);
	s[o] = 0;
	return changes;
}
