/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ops.c — 繪圖：像素層的運算（不碰 X，被 pomelo-paint.c #include；也可以單獨拿來測試）
 *
 * 圖一律是 cairo 的 ARGB32（預先乘上透明度）。顏色參數是 0xRRGGBB（不透明）。
 */
#include <jpeglib.h>

static cairo_surface_t *surf_new(int w, int h)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, MAX(w, 1), MAX(h, 1));
	if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) { cairo_surface_destroy(s); return NULL; }
	return s;
}

static int surf_w(cairo_surface_t *s) { return cairo_image_surface_get_width(s); }
static int surf_h(cairo_surface_t *s) { return cairo_image_surface_get_height(s); }

/* 從 src 拷貝 (x, y, w, h) 這一塊（超出的部分是透明的） */
static cairo_surface_t *surf_sub(cairo_surface_t *src, int x, int y, int w, int h)
{
	cairo_surface_t *s = surf_new(w, h);
	if (!s) return NULL;
	cairo_t *cr = cairo_create(s);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_surface(cr, src, -x, -y);
	cairo_paint(cr);
	cairo_destroy(cr);
	return s;
}

static cairo_surface_t *surf_copy(cairo_surface_t *src) { return surf_sub(src, 0, 0, surf_w(src), surf_h(src)); }

/* 把 src 原樣（含透明度）放到 dst 的 (x, y) */
static void surf_put(cairo_surface_t *dst, cairo_surface_t *src, int x, int y)
{
	cairo_t *cr = cairo_create(dst);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_rectangle(cr, x, y, surf_w(src), surf_h(src));
	cairo_set_source_surface(cr, src, x, y);
	cairo_fill(cr);
	cairo_destroy(cr);
}

static void set_rgb(cairo_t *cr, unsigned c) { cairo_set_source_rgb(cr, (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0); }

static void fill_rect(cairo_surface_t *s, int x, int y, int w, int h, unsigned rgb)
{
	cairo_t *cr = cairo_create(s);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	set_rgb(cr, rgb);
	cairo_rectangle(cr, x, y, w, h);
	cairo_fill(cr);
	cairo_destroy(cr);
}

/* 某一點的顏色（還原成沒乘透明度的 0xRRGGBB）；*alpha 是 0～255 */
static unsigned pixel_rgb(cairo_surface_t *s, int x, int y, int *alpha)
{
	if (x < 0 || y < 0 || x >= surf_w(s) || y >= surf_h(s)) { if (alpha) *alpha = 0; return 0xffffff; }
	cairo_surface_flush(s);
	uint32_t p = *(uint32_t *)(cairo_image_surface_get_data(s) + (size_t)y * cairo_image_surface_get_stride(s) + (size_t)x * 4);
	unsigned a = p >> 24, r = p >> 16 & 255, g = p >> 8 & 255, b = p & 255;
	if (alpha) *alpha = (int)a;
	if (!a) return 0xffffff;
	if (a < 255) { r = r * 255 / a; g = g * 255 / a; b = b * 255 / a; }
	return MIN(r, 255u) << 16 | MIN(g, 255u) << 8 | MIN(b, 255u);
}

/* 有沒有不是完全不透明的像素（要畫棋盤格、存 JPEG 時要墊白底） */
static int surf_has_alpha(cairo_surface_t *s)
{
	cairo_surface_flush(s);
	int w = surf_w(s), h = surf_h(s), st = cairo_image_surface_get_stride(s);
	const unsigned char *d = cairo_image_surface_get_data(s);
	for (int y = 0; y < h; y++) {
		const uint32_t *row = (const uint32_t *)(d + (size_t)y * st);
		for (int x = 0; x < w; x++) if ((row[x] >> 24) != 255) return 1;
	}
	return 0;
}

static int close_enough(uint32_t a, uint32_t b, int tol)
{
	for (int sh = 0; sh < 32; sh += 8) {
		int d = (int)(a >> sh & 255) - (int)(b >> sh & 255);
		if (d > tol || d < -tol) return 0;
	}
	return 1;
}

/* 油漆桶：從 (x, y) 開始，把顏色接近（每個色版差 tol 以內）而且連在一起的像素換成 rgb。
 * 掃描線演算法；回傳 1＝有改，*dirty 是改到的範圍 */
static int flood_fill(cairo_surface_t *s, int x, int y, unsigned rgb, int tol, int *dx, int *dy, int *dw, int *dh)
{
	int w = surf_w(s), h = surf_h(s);
	if (x < 0 || y < 0 || x >= w || y >= h) return 0;
	cairo_surface_flush(s);
	unsigned char *d = cairo_image_surface_get_data(s);
	int st = cairo_image_surface_get_stride(s);
#define PX(xx, yy) (((uint32_t *)(d + (size_t)(yy) * st))[xx])
	uint32_t target = PX(x, y), fill = 0xff000000u | (rgb & 0xffffff);
	if (target == fill) return 0;
	/* 走過的像素另外記，不然換成的顏色剛好也「接近」原本的顏色時會一直重填 */
	unsigned char *seen = calloc((size_t)w * h, 1);
	size_t cap = 4096, n = 0;
	int *stack = malloc(cap * 2 * sizeof(int));
	if (!seen || !stack) { free(seen); free(stack); return 0; }
	int minx = x, maxx = x, miny = y, maxy = y;
	stack[n * 2] = x; stack[n * 2 + 1] = y; n++;
	while (n) {
		n--;
		int sx = stack[n * 2], sy = stack[n * 2 + 1];
		if (seen[(size_t)sy * w + sx] || !close_enough(PX(sx, sy), target, tol)) continue;
		int l = sx, r = sx;
		while (l > 0 && !seen[(size_t)sy * w + l - 1] && close_enough(PX(l - 1, sy), target, tol)) l--;
		while (r < w - 1 && !seen[(size_t)sy * w + r + 1] && close_enough(PX(r + 1, sy), target, tol)) r++;
		for (int i = l; i <= r; i++) { PX(i, sy) = fill; seen[(size_t)sy * w + i] = 1; }
		minx = MIN(minx, l); maxx = MAX(maxx, r); miny = MIN(miny, sy); maxy = MAX(maxy, sy);
		/* 上下兩行：每一段接近的像素推一個進去 */
		for (int dy2 = -1; dy2 <= 1; dy2 += 2) {
			int ny = sy + dy2;
			if (ny < 0 || ny >= h) continue;
			int in = 0;
			for (int i = l; i <= r; i++) {
				int ok = !seen[(size_t)ny * w + i] && close_enough(PX(i, ny), target, tol);
				if (ok && !in) {
					if (n == cap) {
						int *ns = realloc(stack, cap * 4 * sizeof(int));
						if (!ns) { free(stack); free(seen); cairo_surface_mark_dirty(s); return 1; }
						stack = ns;
						cap *= 2;
					}
					stack[n * 2] = i; stack[n * 2 + 1] = ny; n++;
				}
				in = ok;
			}
		}
	}
#undef PX
	free(stack);
	free(seen);
	cairo_surface_mark_dirty(s);
	*dx = minx; *dy = miny; *dw = maxx - minx + 1; *dh = maxy - miny + 1;
	return 1;
}

/* 旋轉：1 = 順時針 90°、-1 = 逆時針 90°、2 = 180° */
static cairo_surface_t *surf_rotate(cairo_surface_t *src, int dir)
{
	int w = surf_w(src), h = surf_h(src), nw = dir == 2 ? w : h, nh = dir == 2 ? h : w;
	cairo_surface_t *s = surf_new(nw, nh);
	if (!s) return NULL;
	cairo_t *cr = cairo_create(s);
	cairo_translate(cr, nw / 2.0, nh / 2.0);
	cairo_rotate(cr, dir == 2 ? M_PI : dir * M_PI / 2);
	cairo_translate(cr, -w / 2.0, -h / 2.0);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_surface(cr, src, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
	cairo_paint(cr);
	cairo_destroy(cr);
	return s;
}

static cairo_surface_t *surf_flip(cairo_surface_t *src, int horiz)
{
	int w = surf_w(src), h = surf_h(src);
	cairo_surface_t *s = surf_new(w, h);
	if (!s) return NULL;
	cairo_t *cr = cairo_create(s);
	if (horiz) { cairo_translate(cr, w, 0); cairo_scale(cr, -1, 1); }
	else { cairo_translate(cr, 0, h); cairo_scale(cr, 1, -1); }
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_surface(cr, src, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
	cairo_paint(cr);
	cairo_destroy(cr);
	return s;
}

/* 縮放成 w×h：縮小用 GOOD（cairo 會平均），放大用雙線性；邊緣不要變透明 */
static cairo_surface_t *surf_scale(cairo_surface_t *src, int w, int h)
{
	cairo_surface_t *s = surf_new(w, h);
	if (!s) return NULL;
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, (double)w / surf_w(src), (double)h / surf_h(src));
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_surface(cr, src, 0, 0);
	cairo_pattern_t *p = cairo_get_source(cr);
	cairo_pattern_set_extend(p, CAIRO_EXTEND_PAD);
	cairo_pattern_set_filter(p, w < surf_w(src) || h < surf_h(src) ? CAIRO_FILTER_GOOD : CAIRO_FILTER_BILINEAR);
	cairo_rectangle(cr, 0, 0, surf_w(src), surf_h(src));
	cairo_fill(cr);
	cairo_destroy(cr);
	return s;
}

/* 反轉色彩（透明度不變） */
static void surf_invert(cairo_surface_t *s, int x0, int y0, int w, int h)
{
	cairo_surface_flush(s);
	unsigned char *d = cairo_image_surface_get_data(s);
	int st = cairo_image_surface_get_stride(s);
	for (int y = MAX(y0, 0); y < MIN(y0 + h, surf_h(s)); y++) {
		uint32_t *row = (uint32_t *)(d + (size_t)y * st);
		for (int x = MAX(x0, 0); x < MIN(x0 + w, surf_w(s)); x++) {
			uint32_t p = row[x], a = p >> 24;
			/* 預先乘過透明度：反轉是 a - c */
			row[x] = a << 24 | (a - (p >> 16 & 255)) << 16 | (a - (p >> 8 & 255)) << 8 | (a - (p & 255));
		}
	}
	cairo_surface_mark_dirty(s);
}

/* ---- 存檔 ---- */

/* 一行像素墊白底，換成 RGB（JPEG、BMP 沒有透明度） */
static void row_rgb(const uint32_t *src, int w, unsigned char *out, int bgr)
{
	for (int x = 0; x < w; x++) {
		uint32_t p = src[x];
		unsigned a = p >> 24, r = (p >> 16 & 255) + (255 - a), g = (p >> 8 & 255) + (255 - a), b = (p & 255) + (255 - a);
		out[x * 3] = (unsigned char)(bgr ? b : r);
		out[x * 3 + 1] = (unsigned char)g;
		out[x * 3 + 2] = (unsigned char)(bgr ? r : b);
	}
}

static int write_jpeg(cairo_surface_t *s, FILE *f, int quality)
{
	struct jpeg_compress_struct c;
	struct jpeg_error_mgr e;
	c.err = jpeg_std_error(&e);
	jpeg_create_compress(&c);
	jpeg_stdio_dest(&c, f);
	c.image_width = (JDIMENSION)surf_w(s);
	c.image_height = (JDIMENSION)surf_h(s);
	c.input_components = 3;
	c.in_color_space = JCS_RGB;
	jpeg_set_defaults(&c);
	jpeg_set_quality(&c, quality, TRUE);
	jpeg_start_compress(&c, TRUE);
	cairo_surface_flush(s);
	unsigned char *row = malloc((size_t)surf_w(s) * 3);
	const unsigned char *d = cairo_image_surface_get_data(s);
	int st = cairo_image_surface_get_stride(s);
	while (row && c.next_scanline < c.image_height) {
		row_rgb((const uint32_t *)(d + (size_t)c.next_scanline * st), surf_w(s), row, 0);
		JSAMPROW rp = row;
		jpeg_write_scanlines(&c, &rp, 1);
	}
	jpeg_finish_compress(&c);
	jpeg_destroy_compress(&c);
	int ok = row != NULL;
	free(row);
	return ok ? 0 : -1;
}

static void le16(unsigned char *p, unsigned v) { p[0] = v & 255; p[1] = v >> 8 & 255; }
static void le32(unsigned char *p, unsigned v) { p[0] = v & 255; p[1] = v >> 8 & 255; p[2] = v >> 16 & 255; p[3] = v >> 24 & 255; }

/* 24 位元的 BMP（由下往上，每行補到 4 的倍數） */
static int write_bmp(cairo_surface_t *s, FILE *f)
{
	int w = surf_w(s), h = surf_h(s);
	unsigned rowb = (unsigned)(w * 3 + 3) & ~3u, size = 54 + rowb * (unsigned)h;
	unsigned char hd[54] = { 'B', 'M' };
	le32(hd + 2, size); le32(hd + 10, 54); le32(hd + 14, 40);
	le32(hd + 18, (unsigned)w); le32(hd + 22, (unsigned)h); le16(hd + 26, 1); le16(hd + 28, 24);
	le32(hd + 34, rowb * (unsigned)h); le32(hd + 38, 2835); le32(hd + 42, 2835);   /* 72 dpi */
	if (fwrite(hd, 1, 54, f) != 54) return -1;
	unsigned char *row = calloc(rowb, 1);
	if (!row) return -1;
	cairo_surface_flush(s);
	const unsigned char *d = cairo_image_surface_get_data(s);
	int st = cairo_image_surface_get_stride(s), ok = 1;
	for (int y = h - 1; y >= 0 && ok; y--) {
		row_rgb((const uint32_t *)(d + (size_t)y * st), w, row, 1);
		ok = fwrite(row, 1, rowb, f) == rowb;
	}
	free(row);
	return ok ? 0 : -1;
}

/* 副檔名決定格式：0 PNG、1 JPEG、2 BMP；不支援的回傳 -1 */
static int format_of(const char *p)
{
	const char *dot = strrchr(p, '.'), *sl = strrchr(p, '/');
	if (!dot || (sl && dot < sl)) return -1;
	if (!strcasecmp(dot, ".png")) return 0;
	if (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg") || !strcasecmp(dot, ".jpe")) return 1;
	if (!strcasecmp(dot, ".bmp")) return 2;
	return -1;
}

/* 先寫到同一個資料夾的暫存檔再改名，存到一半失敗也不會弄壞原本的檔案。0 = 成功、-1 = 寫不進去、-2 = 不支援的格式 */
static int save_image(cairo_surface_t *s, const char *path)
{
	int fmt = format_of(path);
	if (fmt < 0) return -2;
	char tmp[PATH_MAX + 32];
	snprintf(tmp, sizeof tmp, "%s.tmp-%d", path, (int)getpid());
	int rc;
	if (fmt == 0) rc = cairo_surface_write_to_png(s, tmp) == CAIRO_STATUS_SUCCESS ? 0 : -1;
	else {
		FILE *f = fopen(tmp, "wb");
		if (!f) return -1;
		rc = fmt == 1 ? write_jpeg(s, f, 92) : write_bmp(s, f);
		if (fclose(f)) rc = -1;
	}
	if (!rc) {
		/* 蓋過原本的檔案時保留它的權限 */
		struct stat st;
		if (!stat(path, &st)) chmod(tmp, st.st_mode & 07777);
		if (rename(tmp, path)) rc = -1;
	}
	if (rc) unlink(tmp);
	return rc;
}
