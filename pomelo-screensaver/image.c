/* SPDX-License-Identifier: GPL-3.0-or-later */
/* image.c — 螢幕保護程式的圖片載入：PNG、JPEG（libpomelo）、GIF（第一格，自己解 LZW）、WebP（有 libwebp 才解，
 * 執行時才 dlopen，沒有就跳過那張圖，所以不增加任何套件相依）。
 * 每一種都先看檔頭的尺寸，太大（> 6400 萬像素）或壞掉的檔案直接回傳 NULL；成功時回傳「完整顯示在 maxw×maxh 裡」的圖
 * （等比例縮小，大圖不會整張留在記憶體裡）。 */
#define _GNU_SOURCE
#include "saver.h"
#include <pomelo.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PIXELS 64000000ULL

static unsigned char *slurp(const char *path, size_t *len, size_t max)
{
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	if (n <= 0 || (size_t)n > max) { fclose(f); return NULL; }
	rewind(f);
	unsigned char *b = malloc((size_t)n);
	if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
	fclose(f);
	*len = b ? (size_t)n : 0;
	return b;
}

/* ---------------- GIF ---------------- */
/* 解第一格。成功回傳 ARGB32（不透明，透明的地方是黑色），失敗 NULL */
cairo_surface_t *sv_gif_first_frame(const unsigned char *d, size_t n)
{
	if (n < 13 || memcmp(d, "GIF8", 4)) return NULL;
	int W = d[6] | d[7] << 8, H = d[8] | d[9] << 8;
	if (W <= 0 || H <= 0 || (unsigned long long)W * H > MAX_PIXELS) return NULL;
	size_t p = 13;
	unsigned char gct[768] = { 0 };
	int gn = 0;
	if (d[10] & 0x80) {
		gn = 2 << (d[10] & 7);
		if (p + (size_t)gn * 3 > n) return NULL;
		memcpy(gct, d + p, (size_t)gn * 3);
		p += (size_t)gn * 3;
	}
	int trans = -1;
	while (p < n) {
		unsigned char b = d[p++];
		if (b == 0x21) {   /* 擴充區塊 */
			if (p >= n) return NULL;
			unsigned char label = d[p++];
			if (label == 0xf9 && p + 5 < n && d[p] >= 4 && (d[p + 1] & 1)) trans = d[p + 4];
			while (p < n && d[p]) p += (size_t)d[p] + 1;
			p++;
		} else if (b == 0x2c) {
			if (p + 9 > n) return NULL;
			int ix = d[p] | d[p + 1] << 8, iy = d[p + 2] | d[p + 3] << 8, iw = d[p + 4] | d[p + 5] << 8, ih = d[p + 6] | d[p + 7] << 8;
			int fl = d[p + 8];
			p += 9;
			unsigned char lct[768];
			const unsigned char *ct = gct;
			int cn = gn;
			if (fl & 0x80) {
				cn = 2 << (fl & 7);
				if (p + (size_t)cn * 3 > n) return NULL;
				memcpy(lct, d + p, (size_t)cn * 3);
				ct = lct;
				p += (size_t)cn * 3;
			}
			if (!cn || p >= n || iw <= 0 || ih <= 0 || (unsigned long long)iw * ih > MAX_PIXELS) return NULL;
			int minc = d[p++];
			if (minc < 2 || minc > 11) return NULL;
			/* 收集資料子區塊 */
			size_t cap = 0, len = 0;
			unsigned char *data = NULL;
			while (p < n && d[p]) {
				size_t sz = d[p];
				if (p + 1 + sz > n) { free(data); return NULL; }
				if (len + sz > cap) { cap = (len + sz) * 2; unsigned char *nd = realloc(data, cap); if (!nd) { free(data); return NULL; } data = nd; }
				memcpy(data + len, d + p + 1, sz);
				len += sz;
				p += sz + 1;
			}
			if (!data) return NULL;
			size_t npix = (size_t)iw * ih;
			unsigned char *idx = calloc(npix, 1);
			uint16_t *prefix = malloc(4096 * sizeof *prefix);
			unsigned char *suffix = malloc(4096), *stack = malloc(4097);
			if (!idx || !prefix || !suffix || !stack) { free(idx); free(prefix); free(suffix); free(stack); free(data); return NULL; }
			int clear = 1 << minc, eoi = clear + 1, next = eoi + 1, size = minc + 1, prev = -1;
			unsigned bits = 0; int nb = 0; size_t ip = 0, op = 0;
			while (op < npix) {
				while (nb < size && ip < len) { bits |= (unsigned)data[ip++] << nb; nb += 8; }
				if (nb < size) break;
				int code = (int)(bits & ((1u << size) - 1));
				bits >>= size; nb -= size;
				if (code == clear) { next = eoi + 1; size = minc + 1; prev = -1; continue; }
				if (code == eoi) break;
				int cur = code < next ? code : prev, sp = 0;
				if (code > next || (code == next && prev < 0)) break;   /* 壞資料 */
				while (cur >= clear + 2 && sp < 4096) { stack[sp++] = suffix[cur]; cur = prefix[cur]; }
				if (cur >= clear) break;
				stack[sp++] = (unsigned char)cur;
				unsigned char first = (unsigned char)cur;
				while (sp > 0 && op < npix) idx[op++] = stack[--sp];
				if (code == next && op < npix) idx[op++] = first;
				if (prev >= 0 && next < 4096) {
					prefix[next] = (uint16_t)prev; suffix[next] = first; next++;
					if (next == (1 << size) && size < 12) size++;
				}
				prev = code;
			}
			free(prefix); free(suffix); free(stack); free(data);
			cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
			if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) { free(idx); return NULL; }
			unsigned char *px = cairo_image_surface_get_data(s);
			int stride = cairo_image_surface_get_stride(s);
			for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) ((uint32_t *)(px + (size_t)y * stride))[x] = 0xff000000;
			/* 交錯：四趟（每 8 列的第 0、第 4 列，每 4 列的第 2 列，每 2 列的第 1 列） */
			int c0 = (ih + 7) / 8, c1 = (ih + 3) / 8, c2 = (ih + 1) / 4;
			for (int y = 0; y < ih; y++) {
				int dy = y;
				if (fl & 0x40) {
					int r = y;
					if (r < c0) dy = r * 8;
					else if ((r -= c0) < c1) dy = 4 + r * 8;
					else if ((r -= c1) < c2) dy = 2 + r * 4;
					else dy = 1 + (r - c2) * 2;
				}
				if (dy + iy >= H) continue;
				for (int x = 0; x < iw && x + ix < W; x++) {
					int c = idx[(size_t)y * iw + x];
					if (c == trans || c >= cn) continue;
					((uint32_t *)(px + (size_t)(dy + iy) * stride))[x + ix] = 0xff000000u | (unsigned)ct[c * 3] << 16 | (unsigned)ct[c * 3 + 1] << 8 | ct[c * 3 + 2];
				}
			}
			free(idx);
			cairo_surface_mark_dirty(s);
			return s;
		} else if (b == 0x3b) break;
		else return NULL;
	}
	return NULL;
}

/* ---------------- WebP（有 libwebp 才解） ---------------- */
static void *webp_lib;
static int (*p_info)(const uint8_t *, size_t, int *, int *);
static uint8_t *(*p_decode)(const uint8_t *, size_t, int *, int *);
static void (*p_free)(void *);
static int webp_tried;

static int webp_open(void)
{
	if (webp_tried) return p_decode != NULL;
	webp_tried = 1;
	static const char *names[] = { "libwebp.so.7", "libwebp.so.6", "libwebp.so", NULL };
	for (int i = 0; names[i] && !webp_lib; i++) webp_lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
	if (!webp_lib) return 0;
	p_info = (int (*)(const uint8_t *, size_t, int *, int *))dlsym(webp_lib, "WebPGetInfo");
	p_decode = (uint8_t * (*)(const uint8_t *, size_t, int *, int *))dlsym(webp_lib, "WebPDecodeBGRA");
	p_free = (void (*)(void *))dlsym(webp_lib, "WebPFree");
	if (!p_info || !p_decode) p_decode = NULL;
	return p_decode != NULL;
}

static cairo_surface_t *webp_decode(const unsigned char *d, size_t n)
{
	int w, h;
	if (!webp_open() || !p_info(d, n, &w, &h) || w <= 0 || h <= 0 || (unsigned long long)w * h > MAX_PIXELS) return NULL;
	uint8_t *bgra = p_decode(d, n, &w, &h);
	if (!bgra) return NULL;
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	if (cairo_surface_status(s) == CAIRO_STATUS_SUCCESS) {
		unsigned char *px = cairo_image_surface_get_data(s);
		int stride = cairo_image_surface_get_stride(s);
		for (int y = 0; y < h; y++) {
			uint32_t *o = (uint32_t *)(px + (size_t)y * stride);
			const uint8_t *i = bgra + (size_t)y * w * 4;
			for (int x = 0; x < w; x++, i += 4) {   /* 轉成預乘 alpha，再壓在黑底上變不透明 */
				unsigned a = i[3];
				o[x] = 0xff000000u | ((i[2] * a / 255) << 16) | ((i[1] * a / 255) << 8) | (i[0] * a / 255);
			}
		}
		cairo_surface_mark_dirty(s);
	} else { cairo_surface_destroy(s); s = NULL; }
	if (p_free) p_free(bgra); else free(bgra);
	return s;
}

/* ---------------- 檔頭尺寸 ---------------- */
static int jpeg_dims(const unsigned char *d, size_t n, int *w, int *h)
{
	size_t p = 2;
	while (p + 9 < n) {
		if (d[p] != 0xff) { p++; continue; }
		int m = d[p + 1];
		if (m == 0xff) { p++; continue; }
		if ((m >= 0xc0 && m <= 0xcf) && m != 0xc4 && m != 0xc8 && m != 0xcc) {
			*h = d[p + 5] << 8 | d[p + 6]; *w = d[p + 7] << 8 | d[p + 8];
			return 1;
		}
		if (m == 0xd8 || (m >= 0xd0 && m <= 0xd7) || m == 0x01) { p += 2; continue; }
		p += 2 + (size_t)(d[p + 2] << 8 | d[p + 3]);
	}
	return 0;
}

/* 載入並縮成「完整顯示在 maxw×maxh」（長邊貼齊）；壞檔、太大的檔回傳 NULL */
cairo_surface_t *sv_image_load(const char *path, int maxw, int maxh)
{
	size_t n = 0;
	unsigned char *d = slurp(path, &n, 200u << 20);
	if (!d) return NULL;
	cairo_surface_t *src = NULL;
	int w = 0, h = 0, kind = 0;
	if (n >= 24 && !memcmp(d, "\x89PNG", 4)) {
		w = d[16] << 24 | d[17] << 16 | d[18] << 8 | d[19]; h = d[20] << 24 | d[21] << 16 | d[22] << 8 | d[23]; kind = 1;
	} else if (n > 10 && d[0] == 0xff && d[1] == 0xd8) kind = jpeg_dims(d, n, &w, &h) ? 2 : 0;
	else if (n > 13 && !memcmp(d, "GIF8", 4)) { w = d[6] | d[7] << 8; h = d[8] | d[9] << 8; kind = 3; }
	else if (n > 30 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4)) kind = 4;
	if (!kind) { free(d); return NULL; }
	if (kind == 3) src = sv_gif_first_frame(d, n);
	else if (kind == 4) src = webp_decode(d, n);
	free(d);
	if (kind == 3 || kind == 4) {
		if (!src) return NULL;
		w = cairo_image_surface_get_width(src); h = cairo_image_surface_get_height(src);
	}
	if (w <= 0 || h <= 0 || (unsigned long long)w * h > MAX_PIXELS) { if (src) cairo_surface_destroy(src); return NULL; }
	double k = (double)maxw / w < (double)maxh / h ? (double)maxw / w : (double)maxh / h;
	int tw = (int)(w * k + 0.5), th = (int)(h * k + 0.5);
	if (tw < 1) tw = 1;
	if (th < 1) th = 1;
	cairo_surface_t *out;
	if (src) {
		out = pm_image_fit(src, tw, th, 2);
		cairo_surface_destroy(src);
	} else {
		out = pm_image_load_fit(path, tw, th, 2);   /* JPEG 直接用縮小的解析度解碼 */
		if (out && cairo_surface_status(out) != CAIRO_STATUS_SUCCESS) { cairo_surface_destroy(out); out = NULL; }
	}
	return out;
}
