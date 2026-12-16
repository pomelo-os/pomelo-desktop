/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-kit.h — 自繪介面的小工具（配色、文字、按鈕、開關、分段、輸入框）；做法與網路探索一致 */
#ifndef VP_GUI_KIT_H
#define VP_GUI_KIT_H
typedef struct { unsigned bg, side, card, line, text, dim, accent, good, warn, bad, hover, info, purple, gray; int dark; } Pal;
static Pal P;
static PmUI *U;
static int W_, H_, mx_, my_, modal_open, focus_id, pulse_phase;
static double clip_top_, clip_bot_ = 1e9;
static int wheel_;
static int input_secret;   /* 1 = 輸入框以圓點遮蔽內容（CA 密碼） */

static void pal_set(int dark)
{
	/* 色彩語意與網路探索一致：綠＝正常、藍＝新或資訊、橘＝注意、紅＝問題、灰＝停用、紫＝可疑 */
	if (dark) P = (Pal){ .bg = 0x17191d, .side = 0x1f2227, .card = 0x23262c, .line = 0x383d46, .text = 0xe8eaee, .dim = 0x9aa1ad, .accent = 0x5aa2ff, .good = 0x4cc57d, .warn = 0xffa93a, .bad = 0xff6b6b, .hover = 0x2d3139, .info = 0x5aa2ff, .purple = 0xb08cf5, .gray = 0x8b919c, .dark = 1 };
	else P = (Pal){ .bg = 0xf4f6f9, .side = 0xe9edf2, .card = 0xffffff, .line = 0xd6dbe3, .text = 0x1b1f27, .dim = 0x626a77, .accent = 0x2468d1, .good = 0x1f8a4c, .warn = 0xc77412, .bad = 0xc92a2a, .hover = 0xe6eaf0, .info = 0x2468d1, .purple = 0x7a49c4, .gray = 0x7a808a, .dark = 0 };
}
static void fillc(cairo_t *cr, unsigned c, double a) { cairo_set_source_rgba(cr, ((c >> 16) & 255) / 255.0, ((c >> 8) & 255) / 255.0, (c & 255) / 255.0, a); }
static unsigned mix(unsigned a, unsigned b, double t)
{
	int r = (int)(((a >> 16) & 255) * (1 - t) + ((b >> 16) & 255) * t), g = (int)(((a >> 8) & 255) * (1 - t) + ((b >> 8) & 255) * t), bl = (int)((a & 255) * (1 - t) + (b & 255) * t);
	return (unsigned)(r << 16 | g << 8 | bl);
}
static void box(cairo_t *cr, double x, double y, double w, double h, double r, unsigned c, double a)
{
	if (w <= 0 || h <= 0) return;
	pm_rrect(cr, x, y, w, h, r, r);
	fillc(cr, c, a);
	cairo_fill(cr);
}
static void card(cairo_t *cr, double x, double y, double w, double h)
{
	box(cr, x - 0.5, y - 0.5, w + 1, h + 1, 12, P.line, 1);
	box(cr, x, y, w, h, 11.5, P.card, 1);
}
static void txt(cairo_t *cr, double x, double yc, double size, int bold, unsigned col, const char *s)
{
	char b[1200]; vp_cpy(b, sizeof b, s);
	pm_font(cr, size, bold); fillc(cr, col, 1); pm_text(cr, x, yc, b);
}
static void txtr(cairo_t *cr, double xr, double yc, double size, int bold, unsigned col, const char *s)
{
	pm_font(cr, size, bold); fillc(cr, col, 1);
	char b[1200]; vp_cpy(b, sizeof b, s);
	pm_text(cr, xr - pm_textw(cr, b), yc, b);
}
static void txtc(cairo_t *cr, double xc, double yc, double size, int bold, unsigned col, const char *s)
{
	pm_font(cr, size, bold); fillc(cr, col, 1);
	char b[1200]; vp_cpy(b, sizeof b, s);
	pm_text(cr, xc - pm_textw(cr, b) / 2, yc, b);
}
static void txte(cairo_t *cr, double x, double yc, double w, double size, int bold, unsigned col, const char *s)
{
	char b[500], c2[900];
	pm_font(cr, size, bold);
	vp_cpy(c2, sizeof c2, s);
	pm_ellipsize(cr, c2, w, b, sizeof b);
	fillc(cr, col, 1);
	pm_text(cr, x, yc, b);
}
/* 自動換行的段落；回傳高度 */
static double para(cairo_t *cr, double x, double y, double w, double size, unsigned col, double lh, const char *s, int draw)
{
	pm_font(cr, size, 0);
	double yy = y;
	const char *p = s;
	while (*p) {
		size_t ll = strcspn(p, "\n"), done = 0;
		if (ll == 0) { yy += lh * 0.6; p++; continue; }
		while (done < ll) {
			size_t k = pm_text_fit(cr, p + done, ll - done, w);
			if (draw) { char b[500]; snprintf(b, sizeof b, "%.*s", (int)(k < sizeof b - 1 ? k : sizeof b - 1), p + done); fillc(cr, col, 1); pm_text(cr, x, yy + lh / 2, b); }
			yy += lh; done += k;
			while (done < ll && p[done] == ' ') done++;
		}
		p += ll;
		if (*p) p++;
	}
	return yy - y;
}
static int inside(double x, double y, double w, double h) { return mx_ >= x && mx_ < x + w && my_ >= y && my_ < y + h && my_ >= clip_top_ && my_ < clip_bot_; }
static int hov(double x, double y, double w, double h) { return !modal_open && inside(x, y, w, h); }
static int clk(double x, double y, double w, double h)
{
	if (modal_open || !U->clicked || U->claimed || !inside(x, y, w, h)) return 0;
	U->claimed = 1;
	return 1;
}
enum { B_NORMAL, B_PRIMARY, B_DANGER, B_GHOST, B_WARN };
static int button(cairo_t *cr, double x, double y, double w, double h, const char *label, int style)
{
	int hv = hov(x, y, w, h);
	unsigned bg = style == B_PRIMARY ? P.accent : style == B_DANGER ? P.bad : style == B_WARN ? P.warn : P.card;
	if (style == B_GHOST) { if (hv) box(cr, x, y, w, h, 8, P.hover, 1); }
	else {
		if (style == B_NORMAL) box(cr, x - 0.5, y - 0.5, w + 1, h + 1, 8.5, P.line, 1);
		box(cr, x, y, w, h, 8, hv ? mix(bg, P.dark ? 0xffffff : 0x000000, 0.1) : bg, 1);
	}
	int solid = style == B_PRIMARY || style == B_DANGER || style == B_WARN;
	txtc(cr, x + w / 2, y + h / 2, 13, solid, solid ? 0xffffff : style == B_GHOST ? P.accent : P.text, label);
	return clk(x, y, w, h);
}
static double btn_w(cairo_t *cr, const char *l) { pm_font(cr, 13, 0); return pm_textw(cr, l) + 28; }
static int toggle(cairo_t *cr, double x, double y, int *v)
{
	box(cr, x, y, 42, 24, 12, *v ? P.good : (P.dark ? 0x48484c : 0xcfd3da), 1);
	cairo_arc(cr, x + (*v ? 30 : 12), y + 12, 9.5, 0, 2 * M_PI);
	fillc(cr, 0xffffff, 1); cairo_fill(cr);
	if (clk(x, y, 42, 24)) { *v = !*v; return 1; }
	return 0;
}
static int checkbox(cairo_t *cr, double x, double yc, const char *label, int *v, double maxw)
{
	box(cr, x - 0.5, yc - 9.5, 19, 19, 5.5, *v ? P.accent : P.line, 1);
	box(cr, x, yc - 9, 18, 18, 5, *v ? P.accent : P.card, 1);
	if (*v) { cairo_set_source_rgb(cr, 1, 1, 1); cairo_set_line_width(cr, 2); cairo_move_to(cr, x + 4, yc); cairo_line_to(cr, x + 8, yc + 4); cairo_line_to(cr, x + 14, yc - 4); cairo_stroke(cr); }
	txte(cr, x + 28, yc, maxw - 28, 13, 0, P.text, label);
	pm_font(cr, 13, 0);
	double w = 28 + pm_textw(cr, label);
	if (w > maxw) w = maxw;
	if (clk(x, yc - 12, w, 24)) { *v = !*v; return 1; }
	return 0;
}
static double segment_w(cairo_t *cr, const char *const *labels, int n) { double tot = 4; pm_font(cr, 13, 0); for (int i = 0; i < n; i++) tot += pm_textw(cr, _(labels[i])) + 24; return tot; }
static int segment(cairo_t *cr, double x, double y, double h, const char *const *labels, int n, int *v)
{
	double ws[10], tot = 0;
	for (int i = 0; i < n; i++) { pm_font(cr, 13, 0); ws[i] = pm_textw(cr, _(labels[i])) + 24; tot += ws[i]; }
	box(cr, x, y, tot + 4, h, 9, P.dark ? 0x353941 : 0xe2e6ec, 1);
	double xx = x + 2; int ch = 0;
	for (int i = 0; i < n; i++) {
		int sel = *v == i;
		if (sel) box(cr, xx, y + 2, ws[i], h - 4, 7, P.dark ? 0x5b616d : 0xffffff, 1);
		txtc(cr, xx + ws[i] / 2, y + h / 2, 13, sel, sel ? P.text : P.dim, _(labels[i]));
		if (clk(xx, y, ws[i], h) && *v != i) { *v = i; ch = 1; }
		xx += ws[i];
	}
	return ch;
}
static int input(cairo_t *cr, double x, double y, double w, double h, char *buf, size_t n, int id, const char *hint, int bad)
{
	int foc = focus_id == id, ch = 0;
	box(cr, x - 1, y - 1, w + 2, h + 2, 8, bad ? P.bad : foc ? P.accent : P.line, 1);
	box(cr, x, y, w, h, 7, P.card, 1);
	if (clk(x, y, w, h)) { focus_id = id; foc = 1; }
	else if (U->clicked && !U->claimed && !inside(x, y, w, h) && focus_id == id) focus_id = 0;
	if (foc && U->key == XK_BackSpace) { size_t l = strlen(buf); if (l) { while (l > 0 && ((unsigned char)buf[l - 1] & 0xC0) == 0x80) l--; if (l) l--; while (l > 0 && ((unsigned char)buf[l] & 0xC0) == 0x80) l--; buf[l] = 0; ch = 1; } }
	else if (foc && U->keylen > 0 && !(U->keystate & (ControlMask | Mod1Mask)) && (unsigned char)U->keybuf[0] >= 32 && strlen(buf) + (size_t)U->keylen < n) { strncat(buf, U->keybuf, (size_t)U->keylen); ch = 1; }
	if (!buf[0] && !foc) txte(cr, x + 10, y + h / 2, w - 20, 13, 0, P.dim, hint);
	else if (input_secret) { char dots[130]; size_t nd = 0; for (const char *q = buf; *q && nd < 120; q++) if (((unsigned char)*q & 0xC0) != 0x80) { memcpy(dots + nd, "\xe2\x80\xa2", 3); nd += 3; } dots[nd] = 0; txte(cr, x + 10, y + h / 2, w - 20, 13, 0, P.text, dots); }
	else txte(cr, x + 10, y + h / 2, w - 20, 13, 0, P.text, buf);
	if (foc && (pulse_phase & 2)) { pm_font(cr, 13, 0); double tw = pm_textw(cr, buf); fillc(cr, P.text, 1); cairo_rectangle(cr, x + 11 + tw, y + 7, 1.5, h - 14); cairo_fill(cr); }
	return ch;
}
/* 狀態徽章：形狀＋文字（色盲友善） */
enum { S_OK, S_NEW, S_WARN, S_BAD, S_OFF, S_SUS };
static unsigned state_col(int st)
{
	static const unsigned lite[6] = { 0x1f8a4c, 0x2468d1, 0xc77412, 0xc92a2a, 0x7a808a, 0x7a49c4 }, dark[6] = { 0x4cc57d, 0x5aa2ff, 0xffa93a, 0xff6b6b, 0xa0a6b0, 0xb08cf5 };
	return (P.dark ? dark : lite)[st < 0 || st > 5 ? 0 : st];
}
static void badge(cairo_t *cr, int st, double cx, double cy, double r)
{
	unsigned c = state_col(st);
	cairo_new_path(cr); fillc(cr, c, 1);
	switch (st) {
	case S_OK: cairo_arc(cr, cx, cy, r, 0, 7); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_set_line_width(cr, r * .28); cairo_move_to(cr, cx - r * .45, cy); cairo_line_to(cr, cx - r * .1, cy + r * .4); cairo_line_to(cr, cx + r * .5, cy - r * .4); cairo_stroke(cr); break;
	case S_NEW: for (int i = 0; i < 10; i++) { double a = -M_PI / 2 + i * M_PI / 5, rr = i % 2 ? r * .45 : r * 1.15; if (!i) cairo_move_to(cr, cx + rr * cos(a), cy + rr * sin(a)); else cairo_line_to(cr, cx + rr * cos(a), cy + rr * sin(a)); } cairo_close_path(cr); cairo_fill(cr); break;
	case S_WARN: cairo_move_to(cr, cx, cy - r * 1.1); cairo_line_to(cr, cx + r * 1.1, cy + r * .9); cairo_line_to(cr, cx - r * 1.1, cy + r * .9); cairo_close_path(cr); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_rectangle(cr, cx - r * .12, cy - r * .35, r * .24, r * .6); cairo_fill(cr); break;
	case S_BAD: pm_rrect(cr, cx - r, cy - r, r * 2, r * 2, r * .3, r * .3); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_set_line_width(cr, r * .28); cairo_move_to(cr, cx - r * .45, cy - r * .45); cairo_line_to(cr, cx + r * .45, cy + r * .45); cairo_move_to(cr, cx + r * .45, cy - r * .45); cairo_line_to(cr, cx - r * .45, cy + r * .45); cairo_stroke(cr); break;
	case S_OFF: cairo_arc(cr, cx, cy, r, 0, 7); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_rectangle(cr, cx - r * .55, cy - r * .13, r * 1.1, r * .26); cairo_fill(cr); break;
	default: cairo_move_to(cr, cx, cy - r * 1.2); cairo_line_to(cr, cx + r, cy); cairo_line_to(cr, cx, cy + r * 1.2); cairo_line_to(cr, cx - r, cy); cairo_close_path(cr); cairo_fill(cr); break;
	}
}
/* 靠右對齊的小標籤（右緣在 xr） */
static double pill_w(cairo_t *cr, const char *label) { pm_font(cr, 11.5, 1); return pm_textw(cr, label) + 16; }
static void pill(cairo_t *cr, double x, double yc, const char *label, unsigned col, double *wout)
{
	pm_font(cr, 11.5, 1);
	double w = pm_textw(cr, label) + 16;
	box(cr, x, yc - 10, w, 20, 10, col, P.dark ? 0.22 : 0.14);
	txt(cr, x + 8, yc, 11.5, 1, col, label);
	if (wout) *wout = w;
}
#endif
