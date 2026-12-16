/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-image.c — 圖片：取樣資料 → cairo 圖面
 *
 * DCT 用 libjpeg；CCITT G3／G4 自己解；JPEG 2000（libopenjp2）與 JBIG2（libjbig2dec）用 dlopen，沒有就畫灰框。
 * 色彩空間、/Decode、/SMask（軟遮罩）、/Mask（遮罩圖或色鍵）、/ImageMask（只用目前顏色畫的遮罩圖）。
 * 很大的圖會在解的時候就先縮小（平均），省記憶體也比較快。
 */
#define _GNU_SOURCE
#include "pdf.h"
#include <dlfcn.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>

#define MAXPIX (16384 * 16384)

typedef struct {   /* 解出來的取樣：每個分量 bpc 位元，一列 stride 位元組 */
	unsigned char *d;
	int w, h, ncomp, bpc;
	size_t stride;
	unsigned char *alpha;            /* JPX 內含的 alpha（SMaskInData），8 位元 */
	int jpeg_cmyk_inv;
} Samples;

/* ------------------------------------------------------------------ */
/* DCT（JPEG）                                                          */
/* ------------------------------------------------------------------ */

typedef struct { struct jpeg_error_mgr pub; jmp_buf jb; } JErr;
static void jerr_exit(j_common_ptr c) { longjmp(((JErr *)c->err)->jb, 1); }
static void jerr_msg(j_common_ptr c) { (void)c; }

static int decode_dct(const unsigned char *in, size_t n, int ctrans, int want, Samples *s)
{
	struct jpeg_decompress_struct ci;
	JErr je;
	unsigned char *volatile out = NULL;
	ci.err = jpeg_std_error(&je.pub);
	je.pub.error_exit = jerr_exit;
	je.pub.output_message = jerr_msg;
	if (setjmp(je.jb)) {
		/* 中途壞掉：已經解出來的列照樣用 */
		int ok = out && ci.output_scanline > 0;
		if (ok) s->h = (int)ci.output_scanline;
		else free(out);
		jpeg_destroy_decompress(&ci);
		if (ok) s->d = out;
		return ok ? 0 : -1;
	}
	jpeg_create_decompress(&ci);
	jpeg_mem_src(&ci, (unsigned char *)in, (unsigned long)n);
	jpeg_save_markers(&ci, JPEG_APP0 + 14, 64);
	if (jpeg_read_header(&ci, TRUE) != JPEG_HEADER_OK) { jpeg_destroy_decompress(&ci); return -1; }
	if (ci.num_components == 3 && ctrans == 0) { ci.jpeg_color_space = JCS_RGB; ci.out_color_space = JCS_RGB; }
	if (ci.num_components == 4 && ctrans == 1) { ci.jpeg_color_space = JCS_YCCK; ci.out_color_space = JCS_CMYK; }
	/* 很大的 JPEG：讓 libjpeg 直接縮小 1/2、1/4、1/8 */
	if (want > 0) {
		unsigned m = ci.image_width > ci.image_height ? ci.image_width : ci.image_height;
		int den = 1;
		while (den < 8 && m / (unsigned)(den * 2) >= (unsigned)want) den *= 2;
		ci.scale_num = 1;
		ci.scale_denom = (unsigned)den;
	}
	jpeg_start_decompress(&ci);
	s->w = (int)ci.output_width;
	s->h = (int)ci.output_height;
	s->ncomp = ci.output_components;
	s->bpc = 8;
	s->stride = (size_t)s->w * (size_t)s->ncomp;
	if ((long long)s->w * s->h > MAXPIX) longjmp(je.jb, 1);
	out = malloc(s->stride * (size_t)s->h);
	if (!out) longjmp(je.jb, 1);
	while (ci.output_scanline < ci.output_height) {
		JSAMPROW row = out + ci.output_scanline * s->stride;
		jpeg_read_scanlines(&ci, &row, 1);
	}
	/* Adobe 的 CMYK JPEG 是反過來存的 */
	if (s->ncomp == 4) {
		for (jpeg_saved_marker_ptr m = ci.marker_list; m; m = m->next)
			if (m->marker == JPEG_APP0 + 14 && m->data_length >= 5 && !memcmp(m->data, "Adobe", 5)) s->jpeg_cmyk_inv = 1;
	}
	jpeg_finish_decompress(&ci);
	jpeg_destroy_decompress(&ci);
	s->d = out;
	return 0;
}

/* ------------------------------------------------------------------ */
/* CCITT G3／G4                                                         */
/* ------------------------------------------------------------------ */

static const struct { unsigned short run; unsigned char len; const char *code; } white_codes[] = {
	{ 0, 8, "00110101" }, { 1, 6, "000111" }, { 2, 4, "0111" }, { 3, 4, "1000" }, { 4, 4, "1011" }, { 5, 4, "1100" }, { 6, 4, "1110" }, { 7, 4, "1111" },
	{ 8, 5, "10011" }, { 9, 5, "10100" }, { 10, 5, "00111" }, { 11, 5, "01000" }, { 12, 6, "001000" }, { 13, 6, "000011" }, { 14, 6, "110100" },
	{ 15, 6, "110101" }, { 16, 6, "101010" }, { 17, 6, "101011" }, { 18, 7, "0100111" }, { 19, 7, "0001100" }, { 20, 7, "0001000" },
	{ 21, 7, "0010111" }, { 22, 7, "0000011" }, { 23, 7, "0000100" }, { 24, 7, "0101000" }, { 25, 7, "0101011" }, { 26, 7, "0010011" },
	{ 27, 7, "0100100" }, { 28, 7, "0011000" }, { 29, 8, "00000010" }, { 30, 8, "00000011" }, { 31, 8, "00011010" }, { 32, 8, "00011011" },
	{ 33, 8, "00010010" }, { 34, 8, "00010011" }, { 35, 8, "00010100" }, { 36, 8, "00010101" }, { 37, 8, "00010110" }, { 38, 8, "00010111" },
	{ 39, 8, "00101000" }, { 40, 8, "00101001" }, { 41, 8, "00101010" }, { 42, 8, "00101011" }, { 43, 8, "00101100" }, { 44, 8, "00101101" },
	{ 45, 8, "00000100" }, { 46, 8, "00000101" }, { 47, 8, "00001010" }, { 48, 8, "00001011" }, { 49, 8, "01010010" }, { 50, 8, "01010011" },
	{ 51, 8, "01010100" }, { 52, 8, "01010101" }, { 53, 8, "00100100" }, { 54, 8, "00100101" }, { 55, 8, "01011000" }, { 56, 8, "01011001" },
	{ 57, 8, "01011010" }, { 58, 8, "01011011" }, { 59, 8, "01001010" }, { 60, 8, "01001011" }, { 61, 8, "00110010" }, { 62, 8, "00110011" },
	{ 63, 8, "00110100" },
	{ 64, 5, "11011" }, { 128, 5, "10010" }, { 192, 6, "010111" }, { 256, 7, "0110111" }, { 320, 8, "00110110" }, { 384, 8, "00110111" },
	{ 448, 8, "01100100" }, { 512, 8, "01100101" }, { 576, 8, "01101000" }, { 640, 8, "01100111" }, { 704, 9, "011001100" }, { 768, 9, "011001101" },
	{ 832, 9, "011010010" }, { 896, 9, "011010011" }, { 960, 9, "011010100" }, { 1024, 9, "011010101" }, { 1088, 9, "011010110" },
	{ 1152, 9, "011010111" }, { 1216, 9, "011011000" }, { 1280, 9, "011011001" }, { 1344, 9, "011011010" }, { 1408, 9, "011011011" },
	{ 1472, 9, "010011000" }, { 1536, 9, "010011001" }, { 1600, 9, "010011010" }, { 1664, 6, "011000" }, { 1728, 9, "010011011" },
};
static const struct { unsigned short run; unsigned char len; const char *code; } black_codes[] = {
	{ 0, 10, "0000110111" }, { 1, 3, "010" }, { 2, 2, "11" }, { 3, 2, "10" }, { 4, 3, "011" }, { 5, 4, "0011" }, { 6, 4, "0010" }, { 7, 5, "00011" },
	{ 8, 6, "000101" }, { 9, 6, "000100" }, { 10, 7, "0000100" }, { 11, 7, "0000101" }, { 12, 7, "0000111" }, { 13, 8, "00000100" },
	{ 14, 8, "00000111" }, { 15, 9, "000011000" }, { 16, 10, "0000010111" }, { 17, 10, "0000011000" }, { 18, 10, "0000001000" },
	{ 19, 11, "00001100111" }, { 20, 11, "00001101000" }, { 21, 11, "00001101100" }, { 22, 11, "00000110111" }, { 23, 11, "00000101000" },
	{ 24, 11, "00000010111" }, { 25, 11, "00000011000" }, { 26, 12, "000011001010" }, { 27, 12, "000011001011" }, { 28, 12, "000011001100" },
	{ 29, 12, "000011001101" }, { 30, 12, "000001101000" }, { 31, 12, "000001101001" }, { 32, 12, "000001101010" }, { 33, 12, "000001101011" },
	{ 34, 12, "000011010010" }, { 35, 12, "000011010011" }, { 36, 12, "000011010100" }, { 37, 12, "000011010101" }, { 38, 12, "000011010110" },
	{ 39, 12, "000011010111" }, { 40, 12, "000001101100" }, { 41, 12, "000001101101" }, { 42, 12, "000011011010" }, { 43, 12, "000011011011" },
	{ 44, 12, "000001010100" }, { 45, 12, "000001010101" }, { 46, 12, "000001010110" }, { 47, 12, "000001010111" }, { 48, 12, "000001100100" },
	{ 49, 12, "000001100101" }, { 50, 12, "000001010010" }, { 51, 12, "000001010011" }, { 52, 12, "000000100100" }, { 53, 12, "000000110111" },
	{ 54, 12, "000000111000" }, { 55, 12, "000000100111" }, { 56, 12, "000000101000" }, { 57, 12, "000001011000" }, { 58, 12, "000001011001" },
	{ 59, 12, "000000101011" }, { 60, 12, "000000101100" }, { 61, 12, "000001011010" }, { 62, 12, "000001100110" }, { 63, 12, "000001100111" },
	{ 64, 10, "0000001111" }, { 128, 12, "000011001000" }, { 192, 12, "000011001001" }, { 256, 12, "000001011011" }, { 320, 12, "000000110011" },
	{ 384, 12, "000000110100" }, { 448, 12, "000000110101" }, { 512, 13, "0000001101100" }, { 576, 13, "0000001101101" }, { 640, 13, "0000001001010" },
	{ 704, 13, "0000001001011" }, { 768, 13, "0000001001100" }, { 832, 13, "0000001001101" }, { 896, 13, "0000001110010" }, { 960, 13, "0000001110011" },
	{ 1024, 13, "0000001110100" }, { 1088, 13, "0000001110101" }, { 1152, 13, "0000001110110" }, { 1216, 13, "0000001110111" },
	{ 1280, 13, "0000001010010" }, { 1344, 13, "0000001010011" }, { 1408, 13, "0000001010100" }, { 1472, 13, "0000001010101" },
	{ 1536, 13, "0000001011010" }, { 1600, 13, "0000001011011" }, { 1664, 13, "0000001100100" }, { 1728, 13, "0000001100101" },
};
static const struct { unsigned short run; unsigned char len; const char *code; } ext_codes[] = {   /* 黑白共用的長延伸碼 */
	{ 1792, 11, "00000001000" }, { 1856, 11, "00000001100" }, { 1920, 11, "00000001101" }, { 1984, 12, "000000010010" },
	{ 2048, 12, "000000010011" }, { 2112, 12, "000000010100" }, { 2176, 12, "000000010101" }, { 2240, 12, "000000010110" },
	{ 2304, 12, "000000010111" }, { 2368, 12, "000000011100" }, { 2432, 12, "000000011101" }, { 2496, 12, "000000011110" },
	{ 2560, 12, "000000011111" },
};

static unsigned short wtab[14][8192], btab[14][8192];   /* [長度][碼] = 長度 + 1（0 = 沒有這個碼） */
static pthread_once_t tab_once = PTHREAD_ONCE_INIT;

static unsigned bits_of(const char *s) { unsigned v = 0; for (; *s; s++) v = v << 1 | (unsigned)(*s - '0'); return v; }
static void build_tabs(void)
{
	for (unsigned i = 0; i < sizeof white_codes / sizeof white_codes[0]; i++) wtab[white_codes[i].len][bits_of(white_codes[i].code)] = (unsigned short)(white_codes[i].run + 1);
	for (unsigned i = 0; i < sizeof black_codes / sizeof black_codes[0]; i++) btab[black_codes[i].len][bits_of(black_codes[i].code)] = (unsigned short)(black_codes[i].run + 1);
	for (unsigned i = 0; i < sizeof ext_codes / sizeof ext_codes[0]; i++) {
		wtab[ext_codes[i].len][bits_of(ext_codes[i].code)] = (unsigned short)(ext_codes[i].run + 1);
		btab[ext_codes[i].len][bits_of(ext_codes[i].code)] = (unsigned short)(ext_codes[i].run + 1);
	}
}

typedef struct { const unsigned char *d; size_t n, bit; } Bits;
static int getbit(Bits *b) { if (b->bit / 8 >= b->n) return -1; int v = (b->d[b->bit / 8] >> (7 - b->bit % 8)) & 1; b->bit++; return v; }
static int peekbits(Bits *b, int k)
{
	unsigned v = 0;
	for (int i = 0; i < k; i++) {
		size_t bit = b->bit + (size_t)i;
		int x = bit / 8 < b->n ? (b->d[bit / 8] >> (7 - bit % 8)) & 1 : 0;
		v = v << 1 | (unsigned)x;
	}
	return (int)v;
}

/* 讀一段（黑或白）的長度，含 makeup 碼；-1 = 錯誤 */
static int read_run(Bits *b, int black)
{
	int total = 0;
	for (int guard = 0; guard < 64; guard++) {
		unsigned code = 0;
		int run = -1;
		for (int len = 1; len <= 13; len++) {
			int x = getbit(b);
			if (x < 0) return -1;
			code = code << 1 | (unsigned)x;
			if (len < 2) continue;
			unsigned short e = black ? btab[len][code] : wtab[len][code];
			if (e) { run = e - 1; break; }
		}
		if (run < 0) return -1;
		total += run;
		if (run < 64) return total;
	}
	return -1;
}

/* 2D 的模式碼：0 Pass、1 Horizontal、2～8 Vertical（-3～+3 → 2+k+3）、-1 錯誤、-2 EOL */
static int read_mode(Bits *b)
{
	if (peekbits(b, 12) == 1) { b->bit += 12; return -2; }
	int x = getbit(b);
	if (x == 1) return 5;                         /* V0：1 */
	if (x < 0) return -1;
	int y = getbit(b), z;
	if (y < 0) return -1;
	if (y == 1) { z = getbit(b); return z < 0 ? -1 : z ? 6 : 4; }   /* 011 VR1、010 VL1 */
	z = getbit(b);
	if (z < 0) return -1;
	if (z == 1) return 1;                         /* 001 Horizontal */
	int w = getbit(b);
	if (w < 0) return -1;
	if (w == 1) return 0;                         /* 0001 Pass */
	int v = getbit(b);
	if (v < 0) return -1;
	if (v == 1) { int u = getbit(b); return u < 0 ? -1 : u ? 7 : 3; }   /* 000011 VR2、000010 VL2 */
	int u = getbit(b);
	if (u < 0) return -1;
	if (u == 1) { int t = getbit(b); return t < 0 ? -1 : t ? 8 : 2; }   /* 0000011 VR3、0000010 VL3 */
	return -1;
}

static void put_run(unsigned char *row, int from, int to, int black, int black1)
{
	/* 輸出的位元：black1 = 1 時黑是 1，否則黑是 0 */
	int bitval = black ? black1 : !black1;
	if (!bitval) return;   /* 一開始整列填 0 */
	for (int x = from; x < to; x++) row[x / 8] |= (unsigned char)(0x80 >> (x % 8));
}

static int decode_ccitt(Pdf *p, PObj *parms, const unsigned char *in, size_t n, int w_hint, int h_hint, Samples *s)
{
	pthread_once(&tab_once, build_tabs);
	int K = (int)pdf_int(pdf_get(p, parms, "K"), 0);
	int cols = (int)pdf_int(pdf_get(p, parms, "Columns"), w_hint > 0 ? w_hint : 1728);
	int rows = (int)pdf_int(pdf_get(p, parms, "Rows"), h_hint > 0 ? h_hint : 0);
	int black1 = pdf_bool(pdf_get(p, parms, "BlackIs1"), 0);
	int align = pdf_bool(pdf_get(p, parms, "EncodedByteAlign"), 0);
	if (cols < 1 || cols > 65536) return -1;
	if (rows <= 0) rows = h_hint > 0 ? h_hint : 100000;
	size_t stride = (size_t)(cols + 7) / 8;
	if ((long long)cols * rows > MAXPIX) return -1;
	unsigned char *out = calloc(stride, (size_t)rows);
	int *ref = malloc(((size_t)cols + 4) * sizeof *ref), *cur = malloc(((size_t)cols + 4) * sizeof *cur);
	if (!out || !ref || !cur) { free(out); free(ref); free(cur); return -1; }
	int nref = 0, ncur;
	ref[0] = ref[1] = cols;   /* 第一列的參考列：全白 */
	Bits b = { in, n, 0 };
	int y;
	for (y = 0; y < rows; y++) {
		if (align && K < 0 && b.bit % 8) b.bit += 8 - b.bit % 8;
		int twod = K < 0;
		if (K >= 0) {
			/* 找 EOL（可能前面補了 0），G3 2D 後面跟一個位元說這列是 1D 還是 2D */
			size_t save = b.bit;
			int zeros = 0;
			while (b.bit / 8 < b.n) { int x = getbit(&b); if (x == 0) zeros++; else { if (zeros >= 11) break; b.bit = save; zeros = 0; break; } }
			if (zeros < 11) b.bit = save;
			if (K > 0) { int t = getbit(&b); if (t < 0) break; twod = !t; }
		}
		unsigned char *row = out + (size_t)y * stride;
		ncur = 0;
		int a0 = -1, color = 0, err = 0, done = 0;
		if (!twod) {
			int x = 0;
			while (x < cols) {
				int r = read_run(&b, color);
				if (r < 0) { err = 1; break; }
				int e = x + r > cols ? cols : x + r;
				put_run(row, x, e, color, black1);
				x = e;
				if (ncur < cols + 2) cur[ncur++] = x;
				color = !color;
			}
		} else {
			while (a0 < cols) {
				/* b1：參考列上 a0 右邊第一個「變成另一個顏色」的位置；b2：下一個 */
				int i = 0;
				while (i < nref && (ref[i] <= a0 || (i % 2) != color)) i++;
				int b1 = i < nref ? ref[i] : cols, b2 = i + 1 < nref ? ref[i + 1] : cols;
				int mode = read_mode(&b);
				if (mode == -2 && a0 < 0) { done = 1; break; }   /* EOFB：資料結束 */
				if (mode < 0) { err = 1; break; }
				int start = a0 < 0 ? 0 : a0;
				if (mode == 0) {   /* Pass */
					put_run(row, start, b2, color, black1);
					a0 = b2;
				} else if (mode == 1) {   /* Horizontal */
					int r1 = read_run(&b, color), r2 = r1 < 0 ? -1 : read_run(&b, !color);
					if (r1 < 0 || r2 < 0) { err = 1; break; }
					int a1 = start + r1 > cols ? cols : start + r1, a2 = a1 + r2 > cols ? cols : a1 + r2;
					put_run(row, start, a1, color, black1);
					put_run(row, a1, a2, !color, black1);
					if (ncur < cols + 2) cur[ncur++] = a1;
					if (ncur < cols + 2) cur[ncur++] = a2;
					a0 = a2;
				} else {   /* Vertical */
					int a1 = b1 + (mode - 5);
					if (a1 < start) a1 = start;
					if (a1 > cols) a1 = cols;
					put_run(row, start, a1, color, black1);
					if (ncur < cols + 2) cur[ncur++] = a1;
					a0 = a1;
					color = !color;
				}
				if (a0 >= cols) break;
			}
			if (done) break;
			/* 最後一段沒寫到的：照目前顏色補滿 */
			if (!err && a0 < cols) put_run(row, a0 < 0 ? 0 : a0, cols, color, black1);
		}
		if (err) {
			if (y == 0) break;
			/* 壞掉：這一列填白（照 BlackIs1），停止 */
			memset(row, black1 ? 0 : 0xff, stride);
			y++;
			break;
		}
		/* 這一列變成下一列的參考 */
		memcpy(ref, cur, (size_t)ncur * sizeof *cur);
		nref = ncur;
		ref[nref] = cols;
		ref[nref + 1] = cols;
		if (b.bit / 8 >= b.n && y + 1 < rows) { y++; break; }
	}
	free(ref);
	free(cur);
	if (y < rows) {   /* 資料提早結束：剩下的列填白 */
		for (int k = y; k < rows; k++) memset(out + (size_t)k * stride, black1 ? 0 : 0xff, stride);
		if (h_hint <= 0) rows = y;
	}
	s->d = out;
	s->w = cols;
	s->h = rows;
	s->ncomp = 1;
	s->bpc = 1;
	s->stride = stride;
	return 0;
}

/* ------------------------------------------------------------------ */
/* JPEG 2000（libopenjp2，dlopen）                                        */
/* ------------------------------------------------------------------ */

typedef struct { uint32_t dx, dy, w, h, x0, y0, prec, bpp, sgnd, resno, factor; int32_t *data; uint16_t alpha; } OpjComp;
typedef struct { uint32_t x0, y0, x1, y1, numcomps; int color_space; OpjComp *comps; unsigned char *icc; uint32_t icclen; } OpjImage;
static struct {
	int tried, ok;
	void *(*create_decompress)(int);
	void (*set_default)(void *);
	int (*setup)(void *, void *);
	void *(*stream_create)(size_t, int);
	void (*set_read)(void *, size_t (*)(void *, size_t, void *));
	void (*set_skip)(void *, int64_t (*)(int64_t, void *));
	void (*set_seek)(void *, int (*)(int64_t, void *));
	void (*set_data)(void *, void *, void (*)(void *));
	void (*set_len)(void *, uint64_t);
	int (*read_header)(void *, void *, OpjImage **);
	int (*decode)(void *, void *, OpjImage *);
	int (*end)(void *, void *);
	void (*img_free)(OpjImage *);
	void (*codec_free)(void *);
	void (*stream_free)(void *);
} opj;
static pthread_mutex_t dl_mu = PTHREAD_MUTEX_INITIALIZER;

static int load_opj(void)
{
	pthread_mutex_lock(&dl_mu);
	if (!opj.tried) {
		opj.tried = 1;
		void *h = dlopen("libopenjp2.so.7", RTLD_NOW | RTLD_LOCAL);
		if (h) {
#define SYM(f, n) *(void **)&opj.f = dlsym(h, n)
			SYM(create_decompress, "opj_create_decompress"); SYM(set_default, "opj_set_default_decoder_parameters");
			SYM(setup, "opj_setup_decoder"); SYM(stream_create, "opj_stream_create"); SYM(set_read, "opj_stream_set_read_function");
			SYM(set_skip, "opj_stream_set_skip_function"); SYM(set_seek, "opj_stream_set_seek_function"); SYM(set_data, "opj_stream_set_user_data");
			SYM(set_len, "opj_stream_set_user_data_length"); SYM(read_header, "opj_read_header"); SYM(decode, "opj_decode");
			SYM(end, "opj_end_decompress"); SYM(img_free, "opj_image_destroy"); SYM(codec_free, "opj_destroy_codec");
			SYM(stream_free, "opj_stream_destroy");
#undef SYM
			opj.ok = opj.create_decompress && opj.set_default && opj.setup && opj.stream_create && opj.set_read && opj.set_skip &&
			         opj.set_seek && opj.set_data && opj.set_len && opj.read_header && opj.decode && opj.img_free && opj.codec_free && opj.stream_free;
		}
	}
	pthread_mutex_unlock(&dl_mu);
	return opj.ok;
}

typedef struct { const unsigned char *d; size_t n, pos; } MemStream;
static size_t ms_read(void *buf, size_t n, void *u)
{
	MemStream *m = u;
	if (m->pos >= m->n) return (size_t)-1;
	size_t k = m->n - m->pos < n ? m->n - m->pos : n;
	memcpy(buf, m->d + m->pos, k);
	m->pos += k;
	return k;
}
static int64_t ms_skip(int64_t n, void *u) { MemStream *m = u; if (n < 0 || (size_t)n > m->n - m->pos) n = (int64_t)(m->n - m->pos); m->pos += (size_t)n; return n; }
static int ms_seek(int64_t n, void *u) { MemStream *m = u; if (n < 0 || (size_t)n > m->n) return 0; m->pos = (size_t)n; return 1; }

static int decode_jpx(const unsigned char *in, size_t n, int want, int smask_in_data, Samples *s, int *cs_kind)
{
	if (!load_opj() || n < 12) return -1;
	int fmt = !memcmp(in, "\xff\x4f\xff\x51", 4) ? 0 : 2;   /* 裸的 codestream 或 JP2 檔 */
	void *codec = opj.create_decompress(fmt);
	if (!codec) return -1;
	static __thread unsigned char params[1 << 16] __attribute__((aligned(16)));
	memset(params, 0, sizeof params);
	opj.set_default(params);
	OpjImage *img = NULL;
	int ok = 0;
	void *st = opj.stream_create(1 << 20, 1);
	MemStream ms = { in, n, 0 };
	if (st) {
		opj.set_read(st, ms_read);
		opj.set_skip(st, ms_skip);
		opj.set_seek(st, ms_seek);
		opj.set_data(st, &ms, NULL);
		opj.set_len(st, n);
		if (opj.setup(codec, params) && opj.read_header(st, codec, &img) && img) {
			/* 先看大小決定要不要少解幾層（cp_reduce 是參數結構的第一個欄位） */
			uint32_t m = img->x1 - img->x0 > img->y1 - img->y0 ? img->x1 - img->x0 : img->y1 - img->y0;
			uint32_t reduce = 0;
			while (want > 0 && reduce < 4 && m >> (reduce + 1) >= (uint32_t)want) reduce++;
			if (reduce) {
				opj.img_free(img);
				img = NULL;
				opj.codec_free(codec);
				opj.stream_free(st);
				codec = opj.create_decompress(fmt);
				st = opj.stream_create(1 << 20, 1);
				ms.pos = 0;
				memset(params, 0, sizeof params);
				opj.set_default(params);
				*(uint32_t *)params = reduce;
				if (codec && st) {
					opj.set_read(st, ms_read); opj.set_skip(st, ms_skip); opj.set_seek(st, ms_seek);
					opj.set_data(st, &ms, NULL); opj.set_len(st, n);
					if (!(opj.setup(codec, params) && opj.read_header(st, codec, &img))) img = NULL;
				}
			}
			if (img && opj.decode(codec, st, img)) { if (opj.end) opj.end(codec, st); ok = 1; }
		}
	}
	if (ok && img && img->numcomps > 0 && img->comps[0].data) {
		int nc = (int)img->numcomps, alpha = -1;
		for (int i = 0; i < nc; i++) if (img->comps[i].alpha) alpha = i;
		if (alpha < 0 && smask_in_data && (nc == 2 || nc == 4 || nc == 5)) alpha = nc - 1;
		int ncol = alpha >= 0 ? nc - 1 : nc;
		if (ncol > 4) ncol = 4;
		OpjComp *c0 = &img->comps[0];
		int w = (int)c0->w, h = (int)c0->h;
		if (w <= 0 || h <= 0 || (long long)w * h > MAXPIX) ok = 0;
		if (ok) {
			s->w = w; s->h = h; s->ncomp = ncol; s->bpc = 8; s->stride = (size_t)w * (size_t)ncol;
			s->d = malloc(s->stride * (size_t)h);
			if (alpha >= 0) s->alpha = malloc((size_t)w * (size_t)h);
			if (!s->d) ok = 0;
		}
		if (ok) {
			for (int k = 0; k < ncol + (alpha >= 0); k++) {
				OpjComp *c = &img->comps[k < ncol ? k : alpha];
				if (!c->data) continue;
				int prec = (int)c->prec ? (int)c->prec : 8, off = c->sgnd ? 1 << (prec - 1) : 0;
				int dx = c->dx ? (int)c->dx : 1, dy = c->dy ? (int)c->dy : 1;
				for (int y = 0; y < h; y++)
					for (int x = 0; x < w; x++) {
						int sx = x * (int)c0->dx / dx, sy = y * (int)c0->dy / dy;
						if (sx >= (int)c->w) sx = (int)c->w - 1;
						if (sy >= (int)c->h) sy = (int)c->h - 1;
						long v = c->data[(size_t)sy * c->w + (size_t)sx] + off;
						v = prec > 8 ? v >> (prec - 8) : v << (8 - prec);
						if (v < 0) v = 0;
						if (v > 255) v = 255;
						if (k < ncol) s->d[(size_t)y * s->stride + (size_t)x * (size_t)ncol + (size_t)k] = (unsigned char)v;
						else if (s->alpha) s->alpha[(size_t)y * (size_t)w + (size_t)x] = (unsigned char)v;
					}
			}
			/* YCC → RGB */
			if ((img->color_space == 3 || (img->color_space == 0 && ncol == 3 && (img->comps[1].dx > 1 || img->comps[1].dy > 1))) && ncol == 3)
				for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
					unsigned char *px = s->d + i * 3;
					float Y = px[0], Cb = px[1] - 128.0f, Cr = px[2] - 128.0f;
					float r = Y + 1.402f * Cr, g = Y - 0.344136f * Cb - 0.714136f * Cr, b = Y + 1.772f * Cb;
					px[0] = (unsigned char)(r < 0 ? 0 : r > 255 ? 255 : r);
					px[1] = (unsigned char)(g < 0 ? 0 : g > 255 ? 255 : g);
					px[2] = (unsigned char)(b < 0 ? 0 : b > 255 ? 255 : b);
				}
			*cs_kind = ncol == 1 ? CS_GRAY : ncol == 4 ? CS_CMYK : CS_RGB;
		} else { free(s->d); free(s->alpha); s->d = NULL; s->alpha = NULL; }
	} else ok = 0;
	if (img) opj.img_free(img);
	if (codec) opj.codec_free(codec);
	if (st) opj.stream_free(st);
	return ok ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* JBIG2（libjbig2dec，dlopen）                                          */
/* ------------------------------------------------------------------ */

typedef struct { uint32_t width, height, stride; uint8_t *data; int refcount; } JbImage;
static struct {
	int tried, ok;
	void *(*ctx_new_imp)(void *, int, void *, void (*)(void *, const char *, int, uint32_t), void *, int, int);
	void *(*ctx_new)(void *, int, void *, void (*)(void *, const char *, int, uint32_t), void *);
	void *(*ctx_free)(void *);
	void *(*make_global)(void *);
	void *(*global_free)(void *);
	int (*data_in)(void *, const unsigned char *, size_t);
	int (*complete)(void *);
	JbImage *(*page_out)(void *);
	void (*release)(void *, JbImage *);
	int minor;
} jb;
static void jb_err(void *d, const char *m, int sev, uint32_t seg) { (void)d; (void)m; (void)sev; (void)seg; }

static int load_jb(void)
{
	pthread_mutex_lock(&dl_mu);
	if (!jb.tried) {
		jb.tried = 1;
		void *h = dlopen("libjbig2dec.so.0", RTLD_NOW | RTLD_LOCAL);
		if (h) {
			*(void **)&jb.ctx_new_imp = dlsym(h, "jbig2_ctx_new_imp");
			*(void **)&jb.ctx_new = dlsym(h, "jbig2_ctx_new");
			*(void **)&jb.ctx_free = dlsym(h, "jbig2_ctx_free");
			*(void **)&jb.make_global = dlsym(h, "jbig2_make_global_ctx");
			*(void **)&jb.global_free = dlsym(h, "jbig2_global_ctx_free");
			*(void **)&jb.data_in = dlsym(h, "jbig2_data_in");
			*(void **)&jb.complete = dlsym(h, "jbig2_complete_page");
			*(void **)&jb.page_out = dlsym(h, "jbig2_page_out");
			*(void **)&jb.release = dlsym(h, "jbig2_release_page");
			jb.ok = (jb.ctx_new_imp || jb.ctx_new) && jb.ctx_free && jb.data_in && jb.complete && jb.page_out && jb.release;
			jb.minor = -1;
		}
	}
	pthread_mutex_unlock(&dl_mu);
	return jb.ok;
}

static void *jb_new(void *global)
{
	if (jb.ctx_new_imp) {
		/* 新版要帶標頭的版本號：不知道系統上的是哪一版，從 0.17 試到 0.30 */
		if (jb.minor >= 0) return jb.ctx_new_imp(NULL, 1, global, jb_err, NULL, 0, jb.minor);
		for (int m = 17; m <= 30; m++) {
			void *c = jb.ctx_new_imp(NULL, 1, global, jb_err, NULL, 0, m);
			if (c) { jb.minor = m; return c; }
		}
		return NULL;
	}
	return jb.ctx_new(NULL, 1, global, jb_err, NULL);
}

static int decode_jbig2(Pdf *p, PObj *parms, const unsigned char *in, size_t n, Samples *s)
{
	if (!load_jb()) return -1;
	void *global = NULL, *gctx = NULL;
	PObj *g = pdf_get(p, parms, "JBIG2Globals");
	if (g->t == PO_STREAM && jb.make_global) {
		size_t gl;
		unsigned char *gd = pdf_stream(p, g, &gl);
		if (gd) {
			gctx = jb_new(NULL);
			if (gctx) { jb.data_in(gctx, gd, gl); global = jb.make_global(gctx); }
			free(gd);
		}
	}
	void *ctx = jb_new(global);
	int ok = -1;
	if (ctx) {
		jb.data_in(ctx, in, n);
		jb.complete(ctx);
		JbImage *img = jb.page_out(ctx);
		if (img && img->width && img->height && (long long)img->width * img->height <= MAXPIX) {
			s->w = (int)img->width; s->h = (int)img->height; s->ncomp = 1; s->bpc = 1;
			s->stride = img->stride;
			s->d = malloc(s->stride * (size_t)s->h);
			if (s->d) {
				/* JBIG2 的 1 是黑；PDF 灰階 1 位元的 1 是白 */
				for (size_t i = 0; i < s->stride * (size_t)s->h; i++) s->d[i] = (unsigned char)~img->data[i];
				ok = 0;
			}
		}
		if (img) jb.release(ctx, img);
		jb.ctx_free(ctx);
	}
	if (global && jb.global_free) jb.global_free(global);
	else if (gctx) jb.ctx_free(gctx);
	return ok;
}

/* ------------------------------------------------------------------ */
/* 取樣 → 像素                                                          */
/* ------------------------------------------------------------------ */

static inline unsigned sample_at(const unsigned char *row, int i, int bpc)
{
	switch (bpc) {
	case 8: return row[i];
	case 1: return (row[i >> 3] >> (7 - (i & 7))) & 1;
	case 2: return (row[i >> 2] >> (6 - 2 * (i & 3))) & 3;
	case 4: return (row[i >> 1] >> (4 - 4 * (i & 1))) & 15;
	case 16: return (unsigned)(row[2 * i] << 8 | row[2 * i + 1]);
	default: return 0;
	}
}

typedef struct {
	int w, h;            /* 輸出大小 */
	int fx, fy;          /* 縮小倍數 */
} Shrink;

static void shrink_dims(int w, int h, int maxw, int maxh, Shrink *k)
{
	k->fx = k->fy = 1;
	if (maxw > 0 && maxh > 0) {
		while (w / (k->fx * 2) >= maxw && k->fx < 64) k->fx *= 2;
		while (h / (k->fy * 2) >= maxh && k->fy < 64) k->fy *= 2;
	}
	k->w = (w + k->fx - 1) / k->fx;
	k->h = (h + k->fy - 1) / k->fy;
}

static PObj *dget(Pdf *p, PObj *d, const char *k, const char *alt) { return pdf_get2(p, d, k, alt); }

/* 行內影像：自己套用篩選器 */
static unsigned char *inline_decode(Pdf *p, PObj *d, const unsigned char *raw, size_t n, size_t *outn, const char **filter, PObj **parms)
{
	PObj *fl = dget(p, d, "Filter", "F"), *dp = dget(p, d, "DecodeParms", "DP");
	unsigned char *cur = malloc(n ? n : 1);
	if (!cur) return NULL;
	memcpy(cur, raw, n);
	size_t curn = n;
	*filter = NULL;
	*parms = NULL;
	int nf = fl->t == PO_ARRAY ? fl->u.a.n : fl->t == PO_NAME ? 1 : 0;
	for (int i = 0; i < nf; i++) {
		PObj *f = fl->t == PO_ARRAY ? pdf_at(p, fl, i) : fl, *pa = dp->t == PO_ARRAY ? pdf_at(p, dp, i) : dp;
		const char *fn = pdf_name(f);
		if (!fn) continue;
		if (!strcmp(fn, "DCT") || !strcmp(fn, "DCTDecode") || !strcmp(fn, "CCF") || !strcmp(fn, "CCITTFaxDecode") || !strcmp(fn, "JPXDecode") || !strcmp(fn, "JBIG2Decode")) {
			*filter = !strcmp(fn, "DCT") ? "DCTDecode" : !strcmp(fn, "CCF") ? "CCITTFaxDecode" : fn;
			*parms = pa;
			break;
		}
		size_t on;
		unsigned char *o = pdf_decode_filter(p, fn, pa, cur, curn, &on);
		free(cur);
		if (!o) return NULL;
		cur = o;
		curn = on;
	}
	*outn = curn;
	return cur;
}

/* 取得（解碼後的）取樣 */
static int get_samples(Pdf *p, PObj *obj, PObj *d, const unsigned char *raw, size_t rawn, int want, int *cs_kind, Samples *s)
{
	memset(s, 0, sizeof *s);
	size_t n;
	const char *filter;
	PObj *parms;
	unsigned char *data = raw ? inline_decode(p, d, raw, rawn, &n, &filter, &parms) : pdf_stream_img(p, obj, &n, &filter, &parms);
	if (!data) return -1;
	int w = (int)pdf_int(dget(p, d, "Width", "W"), 0), h = (int)pdf_int(dget(p, d, "Height", "H"), 0);
	int r = 0;
	if (filter && !strcmp(filter, "DCTDecode")) {
		int ct = (int)pdf_int(pdf_get(p, parms, "ColorTransform"), -1);
		r = decode_dct(data, n, ct, want, s);
	} else if (filter && !strcmp(filter, "CCITTFaxDecode")) {
		r = decode_ccitt(p, parms, data, n, w, h, s);
	} else if (filter && !strcmp(filter, "JPXDecode")) {
		r = decode_jpx(data, n, want, (int)pdf_int(pdf_get(p, d, "SMaskInData"), 0), s, cs_kind);
	} else if (filter && !strcmp(filter, "JBIG2Decode")) {
		r = decode_jbig2(p, parms, data, n, s);
	} else {
		s->d = data;
		data = NULL;
		s->w = w;
		s->h = h;
		s->stride = n;   /* 由呼叫的人依 bpc／分量重算 */
		s->ncomp = 0;
	}
	free(data);
	return r;
}

/* 遮罩用：任何一張單色或灰階的圖 → 每個像素 0～255（縮放到 tw×th） */
static unsigned char *load_gray_mask(Pdf *p, PObj *stm, int tw, int th, int stencil)
{
	PObj *d = pdf_dict_of(stm);
	if (!d) return NULL;
	Samples s;
	int csk = CS_GRAY;
	if (get_samples(p, stm, d, NULL, 0, 0, &csk, &s)) return NULL;
	int w = s.w, h = s.h, bpc = s.bpc ? s.bpc : stencil ? 1 : (int)pdf_int(dget(p, d, "BitsPerComponent", "BPC"), 8);
	int ncomp = s.ncomp ? s.ncomp : 1;
	if (w <= 0 || h <= 0 || (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16)) { free(s.d); free(s.alpha); return NULL; }
	size_t stride = s.ncomp ? s.stride : (size_t)((w * ncomp * bpc + 7) / 8);
	size_t have = s.ncomp ? s.stride * (size_t)h : s.stride;
	unsigned char *out = malloc((size_t)tw * (size_t)th);
	if (!out) { free(s.d); free(s.alpha); return NULL; }
	PObj *dec = dget(p, d, "Decode", "D");
	float d0 = (float)pdf_num(pdf_at(p, dec, 0), 0), d1 = (float)pdf_num(pdf_at(p, dec, 1), 1);
	float maxv = (float)((1u << bpc) - 1);
	for (int y = 0; y < th; y++) {
		int sy = (int)((long long)y * h / th);
		const unsigned char *row = s.d + (size_t)sy * stride;
		for (int x = 0; x < tw; x++) {
			int sx = (int)((long long)x * w / tw);
			float v = 0;
			if ((size_t)sy * stride + stride <= have) v = sample_at(row, sx * ncomp, bpc) / maxv;
			v = d0 + v * (d1 - d0);
			if (stencil) v = 1 - v;   /* 遮罩圖：0 = 畫，1 = 不畫 */
			out[(size_t)y * (size_t)tw + (size_t)x] = (unsigned char)(v < 0 ? 0 : v > 1 ? 255 : v * 255 + 0.5f);
		}
	}
	free(s.d);
	free(s.alpha);
	return out;
}

int pdf_image_load(Pdf *p, PObj *obj, PObj *res, const unsigned char *raw, size_t rawn, int maxw, int maxh, PdfImg *out)
{
	memset(out, 0, sizeof *out);
	PObj *d = raw ? obj : pdf_dict_of(pdf_resolve(p, obj));
	if (!d) return -1;
	int w = (int)pdf_int(dget(p, d, "Width", "W"), 0), h = (int)pdf_int(dget(p, d, "Height", "H"), 0);
	if (w <= 0 || h <= 0 || (long long)w * h > (long long)MAXPIX * 4) return -1;
	int stencil = pdf_bool(dget(p, d, "ImageMask", "IM"), 0);
	int bpc = (int)pdf_int(dget(p, d, "BitsPerComponent", "BPC"), stencil ? 1 : 8);
	PdfCS *cs = NULL;
	int csk = -1;
	if (!stencil) {
		PObj *cso = dget(p, d, "ColorSpace", "CS");
		if (cso->t != PO_NULL) cs = pdf_cs_load(p, cso, res);
	}
	int want = maxw > maxh ? maxw : maxh;
	Samples s;
	if (get_samples(p, raw ? NULL : pdf_resolve(p, obj), d, raw, rawn, want, &csk, &s)) { pdf_cs_free(cs); return -1; }
	if (s.ncomp) { bpc = s.bpc; w = s.w; h = s.h; }
	if (!cs && !stencil) cs = pdf_cs_load(p, &(PObj){ .t = PO_NAME, .u.s = { csk == CS_CMYK || s.ncomp == 4 ? "DeviceCMYK" : csk == CS_GRAY || s.ncomp == 1 ? "DeviceGray" : "DeviceRGB", 0 } }, NULL);
	if (stencil) { bpc = 1; }
	int ncomp = stencil ? 1 : cs ? cs->n : 1;
	if (s.ncomp && !stencil && s.ncomp != ncomp) {
		/* 宣告的色彩空間跟 JPEG 實際的分量數不合：照實際的 */
		pdf_cs_free(cs);
		cs = pdf_cs_load(p, &(PObj){ .t = PO_NAME, .u.s = { s.ncomp == 4 ? "DeviceCMYK" : s.ncomp == 1 ? "DeviceGray" : "DeviceRGB", 0 } }, NULL);
		ncomp = s.ncomp;
	}
	if (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16) { free(s.d); free(s.alpha); pdf_cs_free(cs); return -1; }
	size_t stride = s.ncomp ? s.stride : (size_t)(((long long)w * ncomp * bpc + 7) / 8);
	size_t have = s.ncomp ? s.stride * (size_t)h : s.stride;
	Shrink k;
	shrink_dims(w, h, maxw, maxh, &k);
	/* /Decode */
	float dmin[32], dmax[32];
	PObj *dec = dget(p, d, "Decode", "D");
	float maxv = (float)((1u << bpc) - 1);
	for (int c = 0; c < ncomp && c < 32; c++) {
		float lo = 0, hi = 1;
		if (cs && cs->kind == CS_INDEXED) hi = maxv;
		if (cs && cs->kind == CS_LAB) { lo = c == 0 ? 0 : cs->range[2 * (c - 1)]; hi = c == 0 ? 100 : cs->range[2 * (c - 1) + 1]; }
		if (pdf_len(dec) >= 2 * ncomp) { lo = (float)pdf_num(pdf_at(p, dec, 2 * c), lo); hi = (float)pdf_num(pdf_at(p, dec, 2 * c + 1), hi); }
		/* Adobe 的 CMYK JPEG 雖然是反過來存的，PDF 裡會用 /Decode [1 0 …] 自己轉回來，這裡不另外反轉 */
		dmin[c] = lo;
		dmax[c] = hi;
	}
	/* 色鍵遮罩 */
	PObj *mask = dget(p, d, "Mask", NULL);
	int ckey[64], nkey = 0;
	if (mask->t == PO_ARRAY) for (int i = 0; i < mask->u.a.n && i < 64; i++) ckey[nkey++] = (int)pdf_int(pdf_at(p, mask, i), 0);
	unsigned char *alpha = NULL;
	PObj *smask = pdf_get(p, d, "SMask");
	if (!stencil && smask->t == PO_STREAM) alpha = load_gray_mask(p, smask, k.w, k.h, 0);
	else if (!stencil && mask->t == PO_STREAM) alpha = load_gray_mask(p, mask, k.w, k.h, 1);
	else if (!stencil && s.alpha) {
		alpha = malloc((size_t)k.w * (size_t)k.h);
		if (alpha) for (int y = 0; y < k.h; y++) for (int x = 0; x < k.w; x++) alpha[(size_t)y * k.w + x] = s.alpha[(size_t)(y * k.fy) * (size_t)w + (size_t)(x * k.fx)];
	}
	int has_alpha = alpha || nkey >= 2 * ncomp;
	cairo_surface_t *surf = cairo_image_surface_create(stencil ? CAIRO_FORMAT_A8 : has_alpha ? CAIRO_FORMAT_ARGB32 : CAIRO_FORMAT_RGB24, k.w, k.h);
	if (cairo_surface_status(surf)) { cairo_surface_destroy(surf); free(s.d); free(s.alpha); free(alpha); pdf_cs_free(cs); return -1; }
	cairo_surface_flush(surf);
	unsigned char *px = cairo_image_surface_get_data(surf);
	int ostride = cairo_image_surface_get_stride(surf);
	/* 1 個分量、8 位元以下：先算好每個值的顏色 */
	unsigned lut[256];
	int use_lut = !stencil && ncomp == 1 && bpc <= 8;
	if (use_lut) {
		for (int v = 0; v <= (int)maxv; v++) {
			float x = dmin[0] + v * (dmax[0] - dmin[0]) / maxv, rgb[3];
			if (cs && cs->kind == CS_INDEXED) x = dmin[0] + v * (dmax[0] - dmin[0]) / maxv;
			pdf_cs_rgb(cs, &x, rgb);
			lut[v] = 0xff000000u | (unsigned)(rgb[0] * 255 + 0.5f) << 16 | (unsigned)(rgb[1] * 255 + 0.5f) << 8 | (unsigned)(rgb[2] * 255 + 0.5f);
		}
	}
	int fast_rgb = !stencil && cs && cs->kind == CS_RGB && bpc == 8 && dmin[0] == 0 && dmax[0] == 1 && dmin[1] == 0 && dmax[1] == 1 && dmin[2] == 0 && dmax[2] == 1;
	for (int oy = 0; oy < k.h; oy++) {
		unsigned char *orow = px + (size_t)oy * (size_t)ostride;
		for (int ox = 0; ox < k.w; ox++) {
			/* 縮小時取區塊平均 */
			unsigned sum[4] = { 0 }, cnt = 0, keyed = 0, stv = 0;
			for (int dy = 0; dy < k.fy; dy++) {
				int sy = oy * k.fy + dy;
				if (sy >= h) break;
				if ((size_t)sy * stride + stride > have) break;
				const unsigned char *row = s.d + (size_t)sy * stride;
				for (int dx = 0; dx < k.fx; dx++) {
					int sx = ox * k.fx + dx;
					if (sx >= w) break;
					cnt++;
					if (stencil) {
						unsigned v = sample_at(row, sx, 1);
						float x = dmin[0] + v * (dmax[0] - dmin[0]);
						stv += x < 0.5f ? 255 : 0;   /* 0 = 畫 */
						continue;
					}
					unsigned argb;
					if (fast_rgb) { const unsigned char *q = row + sx * 3; argb = (unsigned)q[0] << 16 | (unsigned)q[1] << 8 | q[2]; }
					else if (use_lut) argb = lut[sample_at(row, sx, bpc)];
					else {
						float c[32], rgb[3];
						for (int i = 0; i < ncomp && i < 32; i++) c[i] = dmin[i] + sample_at(row, sx * ncomp + i, bpc) * (dmax[i] - dmin[i]) / maxv;
						pdf_cs_rgb(cs, c, rgb);
						argb = (unsigned)(rgb[0] * 255 + 0.5f) << 16 | (unsigned)(rgb[1] * 255 + 0.5f) << 8 | (unsigned)(rgb[2] * 255 + 0.5f);
					}
					if (nkey >= 2 * ncomp) {
						int in = 1;
						for (int i = 0; i < ncomp && in; i++) { int v = (int)sample_at(row, sx * ncomp + i, bpc); if (v < ckey[2 * i] || v > ckey[2 * i + 1]) in = 0; }
						if (in) { keyed++; continue; }
					}
					sum[0] += argb >> 16 & 255; sum[1] += argb >> 8 & 255; sum[2] += argb & 255;
				}
			}
			if (stencil) { orow[ox] = (unsigned char)(cnt ? stv / cnt : 0); continue; }
			unsigned painted = cnt - keyed;
			unsigned a = alpha ? alpha[(size_t)oy * k.w + ox] : 255;
			if (cnt && keyed) a = a * painted / cnt;
			unsigned r = painted ? sum[0] / painted : 0, g = painted ? sum[1] / painted : 0, b = painted ? sum[2] / painted : 0;
			if (has_alpha) { r = r * a / 255; g = g * a / 255; b = b * a / 255; }
			((uint32_t *)orow)[ox] = a << 24 | r << 16 | g << 8 | b;
		}
	}
	cairo_surface_mark_dirty(surf);
	free(s.d);
	free(s.alpha);
	free(alpha);
	pdf_cs_free(cs);
	out->s = surf;
	out->stencil = stencil;
	out->w = w;
	out->h = h;
	out->interpolate = pdf_bool(dget(p, d, "Interpolate", "I"), 0);
	return 0;
}
