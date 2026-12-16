/* SPDX-License-Identifier: GPL-3.0-or-later */
/* topo-draw.c — 拓樸圖繪製（cairo）與匯出（PNG／SVG／PDF／JSON）。GUI 與無頭模式共用，不需要顯示器。
 * 色彩語意：綠＝正常、藍＝新出現、橘＝注意、紅＝衝突或問題、灰＝離線／消失、紫＝不明設備；
 * 色盲友善：每個狀態同時有不同形狀的徽章（✓ 圓、★ 星、▲ 三角、■ 方塊、— 橫線、◆ 菱形）與文字。 */
#include "topo.h"
#include <cairo/cairo-pdf.h>
#include <cairo/cairo-svg.h>
#include <math.h>

const char *tg_state_name(int st)
{
	static const char *const n[] = { N_("正常"), N_("新出現"), N_("注意"), N_("問題"), N_("離線／消失"), N_("不明設備") };
	return st >= 0 && st < 6 ? _(n[st]) : "";
}
void tg_state_color(int st, int dark, double *r, double *g, double *b)
{
	static const unsigned L[6] = { 0x1f8a4c, 0x2468d1, 0xc77412, 0xc92a2a, 0x7a808a, 0x7a49c4 };
	static const unsigned D[6] = { 0x4cc57d, 0x5aa2ff, 0xffa93a, 0xff6b6b, 0xa0a6b0, 0xb08cf5 };
	unsigned c = (dark ? D : L)[st < 0 || st > 5 ? 0 : st];
	*r = ((c >> 16) & 255) / 255.0; *g = ((c >> 8) & 255) / 255.0; *b = (c & 255) / 255.0;
}
static void col(cairo_t *cr, unsigned c, double a) { cairo_set_source_rgba(cr, ((c >> 16) & 255) / 255.0, ((c >> 8) & 255) / 255.0, (c & 255) / 255.0, a); }
static void rrect(cairo_t *cr, double x, double y, double w, double h, double r)
{
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
	cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
	cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
	cairo_close_path(cr);
}
static void font(cairo_t *cr, const char *fam, double size, int bold)
{
	cairo_select_font_face(cr, fam, CAIRO_FONT_SLANT_NORMAL, bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, size);
}
/* 有意義的截斷：太長時保留頭與尾（例如 nslab-dhcp-ok → nslab-…-ok；型號保留開頭的廠牌與結尾的編號），完整名稱放在提示與側欄 */
static void ell(cairo_t *cr, const char *s, double maxw, char *out, size_t n)
{
	char keep[400];
	ns_cpy(keep, sizeof keep, s);
	ns_cpy(out, n, keep);
	cairo_text_extents_t e;
	cairo_text_extents(cr, out, &e);
	if (e.x_advance <= maxw) return;
	size_t len = strlen(keep);
	/* 先試「頭…尾」：尾巴固定約 1/3，頭吃剩下的 */
	for (size_t keep_n = len; keep_n > 3; keep_n--) {
		size_t tail = keep_n / 3, head = keep_n - tail;
		while (head > 0 && ((unsigned char)keep[head] & 0xC0) == 0x80) head--;
		size_t ts = len - tail;
		while (ts < len && ((unsigned char)keep[ts] & 0xC0) == 0x80) ts++;
		snprintf(out, n, "%.*s…%s", (int)head, keep, keep + ts);
		cairo_text_extents(cr, out, &e);
		if (e.x_advance <= maxw) return;
	}
}

/* 類別圖示（向量）：中心 (cx,cy)，大小 sz */
static void icon(cairo_t *cr, int kind, int cat, double cx, double cy, double sz, unsigned c)
{
	cairo_new_path(cr);
	cairo_save(cr);
	cairo_translate(cr, cx, cy);
	cairo_scale(cr, sz / 24.0, sz / 24.0);
	col(cr, c, 1);
	cairo_set_line_width(cr, 1.8);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	int k = cat;
	if (kind == TK_INTERNET) {
		cairo_arc(cr, 0, 0, 10, 0, 2 * M_PI); cairo_stroke(cr);
		cairo_move_to(cr, -10, 0); cairo_line_to(cr, 10, 0); cairo_stroke(cr);
		cairo_save(cr); cairo_scale(cr, 0.45, 1); cairo_arc(cr, 0, 0, 10, 0, 2 * M_PI); cairo_restore(cr); cairo_stroke(cr);
	} else if (kind == TK_HUB) {
		for (int i = -1; i <= 1; i++) { cairo_arc(cr, i * 7, 0, 3, 0, 2 * M_PI); cairo_fill(cr); }
		cairo_move_to(cr, -7, 0); cairo_line_to(cr, 7, 0); cairo_stroke(cr);
	} else if (kind == TK_GROUP || kind == TK_UNKNOWN_UP) {
		rrect(cr, -10, -8, 20, 16, 3); cairo_stroke(cr);
		cairo_move_to(cr, -10, -3); cairo_line_to(cr, 10, -3); cairo_stroke(cr);
	} else switch (k) {
	case NS_CAT_ROUTER: rrect(cr, -10, 0, 20, 8, 2); cairo_stroke(cr); cairo_move_to(cr, -5, 0); cairo_line_to(cr, -8, -9); cairo_move_to(cr, 5, 0); cairo_line_to(cr, 8, -9); cairo_stroke(cr); cairo_arc(cr, -5, 4, 1.2, 0, 7); cairo_fill(cr); cairo_arc(cr, 0, 4, 1.2, 0, 7); cairo_fill(cr); break;
	case NS_CAT_SWITCH: rrect(cr, -11, -5, 22, 10, 2); cairo_stroke(cr); for (int i = 0; i < 5; i++) cairo_rectangle(cr, -8.5 + i * 4, -1.5, 2.4, 3.2), cairo_fill(cr); break;
	case NS_CAT_AP: cairo_arc(cr, 0, 6, 1.8, 0, 7); cairo_fill(cr); for (int i = 1; i <= 3; i++) { cairo_arc(cr, 0, 6, i * 4.5, -M_PI * 0.80, -M_PI * 0.20); cairo_stroke(cr); } break;
	case NS_CAT_PRINTER: rrect(cr, -10, -2, 20, 9, 2); cairo_stroke(cr); cairo_rectangle(cr, -6, -9, 12, 7); cairo_stroke(cr); cairo_rectangle(cr, -6, 4, 12, 6); cairo_fill(cr); break;
	case NS_CAT_CAMERA: rrect(cr, -10, -6, 15, 12, 3); cairo_stroke(cr); cairo_move_to(cr, 5, -2); cairo_line_to(cr, 11, -6); cairo_line_to(cr, 11, 6); cairo_line_to(cr, 5, 2); cairo_close_path(cr); cairo_stroke(cr); break;
	case NS_CAT_NAS: for (int i = 0; i < 3; i++) { rrect(cr, -10, -10 + i * 7, 20, 5.5, 1.5); cairo_stroke(cr); cairo_arc(cr, 6, -7.2 + i * 7, 1, 0, 7); cairo_fill(cr); } break;
	case NS_CAT_PC_WIN: case NS_CAT_PC_LINUX: case NS_CAT_PC_MAC: rrect(cr, -10, -9, 20, 13, 2); cairo_stroke(cr); cairo_move_to(cr, -4, 9); cairo_line_to(cr, 4, 9); cairo_move_to(cr, 0, 4); cairo_line_to(cr, 0, 9); cairo_stroke(cr); break;
	case NS_CAT_PHONE: rrect(cr, -6, -10, 12, 20, 3); cairo_stroke(cr); cairo_arc(cr, 0, 6.5, 1.2, 0, 7); cairo_fill(cr); break;
	case NS_CAT_TV: rrect(cr, -11, -8, 22, 14, 2); cairo_stroke(cr); cairo_move_to(cr, -5, 9); cairo_line_to(cr, 5, 9); cairo_stroke(cr); break;
	case NS_CAT_IOT: cairo_arc(cr, 0, 0, 3, 0, 7); cairo_fill(cr); cairo_arc(cr, 0, 0, 8, 0, 7); cairo_stroke(cr); break;
	case NS_CAT_SERVER: for (int i = 0; i < 2; i++) { rrect(cr, -9, -10 + i * 11, 18, 8.5, 2); cairo_stroke(cr); cairo_arc(cr, 5, -5.7 + i * 11, 1.1, 0, 7); cairo_fill(cr); } break;
	case NS_CAT_VM: cairo_move_to(cr, 0, -10); cairo_line_to(cr, 10, -4); cairo_line_to(cr, 10, 6); cairo_line_to(cr, 0, 11); cairo_line_to(cr, -10, 6); cairo_line_to(cr, -10, -4); cairo_close_path(cr); cairo_stroke(cr); break;
	default: cairo_arc(cr, 0, 0, 9, 0, 7); cairo_stroke(cr); cairo_move_to(cr, -3, -3); cairo_curve_to(cr, -3, -8, 4, -8, 4, -3); cairo_curve_to(cr, 4, 1, 0, 1, 0, 4); cairo_stroke(cr); cairo_arc(cr, 0, 7, 0.9, 0, 7); cairo_fill(cr); break;
	}
	cairo_restore(cr);
}
/* 狀態徽章：不同形狀（色盲友善） */
static void badge(cairo_t *cr, int st, double cx, double cy, double r, unsigned c)
{
	cairo_new_path(cr);
	col(cr, c, 1);
	switch (st) {
	case TS_OK: cairo_arc(cr, cx, cy, r, 0, 7); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_set_line_width(cr, r * 0.28); cairo_move_to(cr, cx - r * .45, cy); cairo_line_to(cr, cx - r * .1, cy + r * .4); cairo_line_to(cr, cx + r * .5, cy - r * .4); cairo_stroke(cr); break;
	case TS_NEW: for (int i = 0; i < 10; i++) { double a = -M_PI / 2 + i * M_PI / 5, rr = i % 2 ? r * .45 : r * 1.15; if (!i) cairo_move_to(cr, cx + rr * cos(a), cy + rr * sin(a)); else cairo_line_to(cr, cx + rr * cos(a), cy + rr * sin(a)); } cairo_close_path(cr); cairo_fill(cr); break;
	case TS_WARN: cairo_move_to(cr, cx, cy - r * 1.1); cairo_line_to(cr, cx + r * 1.1, cy + r * .9); cairo_line_to(cr, cx - r * 1.1, cy + r * .9); cairo_close_path(cr); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_rectangle(cr, cx - r * .12, cy - r * .35, r * .24, r * .6); cairo_fill(cr); break;
	case TS_BAD: rrect(cr, cx - r, cy - r, r * 2, r * 2, r * .3); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_set_line_width(cr, r * 0.28); cairo_move_to(cr, cx - r * .45, cy - r * .45); cairo_line_to(cr, cx + r * .45, cy + r * .45); cairo_move_to(cr, cx + r * .45, cy - r * .45); cairo_line_to(cr, cx - r * .45, cy + r * .45); cairo_stroke(cr); break;
	case TS_GONE: cairo_arc(cr, cx, cy, r, 0, 7); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_rectangle(cr, cx - r * .55, cy - r * .13, r * 1.1, r * .26); cairo_fill(cr); break;
	default: cairo_move_to(cr, cx, cy - r * 1.2); cairo_line_to(cr, cx + r * 1.0, cy); cairo_line_to(cr, cx, cy + r * 1.2); cairo_line_to(cr, cx - r * 1.0, cy); cairo_close_path(cr); cairo_fill(cr); cairo_set_source_rgb(cr, 1, 1, 1); cairo_set_font_size(cr, r * 1.3); cairo_move_to(cr, cx - r * .28, cy + r * .45); cairo_show_text(cr, "?"); break;
	}
}
void tg_fit(const TGraph *g, double w, double h, double *zoom, double *px, double *py)
{
	if (!g->nn) { *zoom = 1; *px = *py = 0; return; }
	double gw = g->maxx - g->minx + 80, gh = g->maxy - g->miny + 80;
	double z = fmin(w / gw, h / gh);
	if (z > 1.2) z = 1.2;
	*zoom = z;
	*px = (w - (g->maxx - g->minx) * z) / 2 - g->minx * z;
	*py = (h - (g->maxy - g->miny) * z) / 2 - g->miny * z;
}
static int query_match(const TNode *n, const NsDev *d, const char *q)
{
	if (!q[0]) return 1;
	if (strcasestr(n->label, q) || strcasestr(n->sub, q)) return 1;
	if (d && (strcasestr(d->vendor, q) || strcasestr(d->mac, q) || strcasestr(d->model, q) || strcasestr(ns_cat_name(d->cat), q) || strcasestr(d->l_loc, q))) return 1;
	return 0;
}

void tg_draw(cairo_t *cr, const TGraph *g, const NsDevs *s, const TView *v, double w, double h, int dark, const char *fam)
{
	unsigned bg = dark ? 0x17191d : 0xf4f6f9, card = dark ? 0x23262c : 0xffffff, line = dark ? 0x3a3f48 : 0xd3d8e0, text = dark ? 0xe8eaee : 0x1b1f27, dim = dark ? 0x9aa1ad : 0x626a77;
	col(cr, bg, 1);
	cairo_paint(cr);
	double zoom = v->zoom, px = v->panx, py = v->pany;
	if (zoom <= 0) tg_fit(g, w, h - 10, &zoom, &px, &py);
	cairo_save(cr);
	cairo_translate(cr, px, py);
	cairo_scale(cr, zoom, zoom);
	int filter_on = v->only_cat >= 0 || v->only_bad || v->only_new || v->query[0] || v->focus_dev >= 0;
	char *hl = calloc((size_t)g->nn + 1, 1);
	int *path = calloc((size_t)g->nn + 1, sizeof *path);
	if (v->focus_dev >= 0) { int np = tg_path_to_gw(g, v->focus_dev, path, g->nn); for (int i = 0; i < np; i++) hl[path[i]] = 1; }
	/* 連線。同一個上游下面 4 條以上「推論」的連線（沒有二層資訊）改畫成一個群組框＋一條主幹，不再畫一大把交叉的虛線 */
	char *skip = calloc((size_t)g->ne + 1, 1);
	char *keep = NULL;                                           /* 匯出選取：選取的節點＋它們到閘道的上游路徑 */
	if (v->sel_only && v->selmask) {
		keep = calloc((size_t)g->nn + 1, 1);
		for (int i = 0; i < g->nn; i++) if (v->selmask[i]) for (int j = i, k = 0; j >= 0 && !keep[j] && k < 16; j = g->n[j].parent, k++) keep[j] = 1;
	}
	for (int p = 0; p < g->nn; p++) {
		if (g->n[p].kind == TK_INTERNET || g->n[p].hidden || (keep && !keep[p])) continue;
		int cnt = 0;
		double x0 = 1e18, y0 = 1e18, x1 = -1e18, y1 = -1e18;
		int nbad = 0, nwarn = 0;
		for (int i = 0; i < g->ne; i++) {
			const TEdge *e = &g->e[i];
			if (e->a != p || e->confirmed || g->n[e->b].nchild || g->n[e->b].hidden || (keep && !keep[e->b])) continue;
			const TNode *c = &g->n[e->b];
			cnt++;
			x0 = fmin(x0, c->x); y0 = fmin(y0, c->y); x1 = fmax(x1, c->x + c->w); y1 = fmax(y1, c->y + c->h);
			if (c->state == TS_BAD) nbad++; else if (c->state == TS_WARN || c->state == TS_UNKNOWN) nwarn++;
		}
		if (cnt < 4) continue;
		for (int i = 0; i < g->ne; i++) { const TEdge *e = &g->e[i]; if (e->a == p && !e->confirmed && !g->n[e->b].nchild) skip[i] = 1; }
		const TNode *pn = &g->n[p];
		double dd[2] = { 6, 4 };
		col(cr, nbad ? (dark ? 0xff6b6b : 0xc92a2a) : line, nbad ? 0.30 : 0.55);
		rrect(cr, x0 - 10, y0 - 26, x1 - x0 + 20, y1 - y0 + 36, 14);
		cairo_set_line_width(cr, 1.4);
		cairo_set_dash(cr, dd, 2, 0);
		cairo_stroke_preserve(cr);
		cairo_set_dash(cr, NULL, 0, 0);
		col(cr, nbad ? (dark ? 0xff6b6b : 0xc92a2a) : line, 0.06);
		cairo_fill(cr);
		col(cr, line, 0.9);
		cairo_set_line_width(cr, nbad ? 2.6 : 1.8);
		if (nbad) col(cr, dark ? 0xff6b6b : 0xc92a2a, 0.85);
		cairo_set_dash(cr, dd, 2, 0);
		cairo_move_to(cr, pn->x + pn->w / 2, pn->y + pn->h);
		cairo_line_to(cr, (x0 + x1) / 2, y0 - 26);
		cairo_stroke(cr);
		cairo_set_dash(cr, NULL, 0, 0);
		char cap[200];
		snprintf(cap, sizeof cap, "%d %s%s", cnt, _("台（沒有二層資訊，推論連到上游）"), "");
		if (nbad) { size_t l = strlen(cap); snprintf(cap + l, sizeof cap - l, " · %d %s", nbad, _("台有問題")); }
		else if (nwarn) { size_t l = strlen(cap); snprintf(cap + l, sizeof cap - l, " · %d %s", nwarn, _("台要注意")); }
		font(cr, fam, 10.5, 1);
		col(cr, nbad ? (dark ? 0xff8a8a : 0xb02020) : dim, 1);
		cairo_move_to(cr, x0 - 2, y0 - 12);
		cairo_show_text(cr, cap);
	}
	for (int i = 0; i < g->ne; i++) {
		const TEdge *e = &g->e[i];
		if (skip[i]) continue;
		const TNode *a = &g->n[e->a], *b = &g->n[e->b];
		if (a->hidden || b->hidden || (keep && (!keep[e->a] || !keep[e->b]))) continue;
		double x1 = a->x + a->w / 2, y1 = a->y + a->h, x2 = b->x + b->w / 2, y2 = b->y;
		int onpath = hl[e->a] && hl[e->b];
		int bad = e->bad || (b->state == TS_BAD && b->kind == TK_DEVICE);
		double al = (v->focus_dev >= 0 && !onpath) ? 0.18 : 0.9;
		if (bad || onpath) col(cr, onpath ? 0x2468d1 : (dark ? 0xff6b6b : 0xc92a2a), al); else col(cr, line, al);
		cairo_set_line_width(cr, onpath ? 3.2 : bad ? 2.2 : 1.5);
		if (e->changed && v->compare) { col(cr, 0xe08a1e, 1.0); cairo_set_line_width(cr, 3.0); }
		if (e->confirmed) cairo_set_dash(cr, NULL, 0, 0);
		else { double d[2] = { 6, 4 }; cairo_set_dash(cr, d, 2, 0); }
		cairo_move_to(cr, x1, y1);
		double my = (y1 + y2) / 2;
		cairo_curve_to(cr, x1, my, x2, my, x2, y2);
		cairo_stroke(cr);
		cairo_set_dash(cr, NULL, 0, 0);
		if (e->label[0] && zoom > 0.55) { font(cr, fam, 10, 0); col(cr, dim, al); cairo_move_to(cr, x2 + 4, y2 - 6); cairo_show_text(cr, e->label); }
	}
	free(skip);
	/* 節點 */
	for (int i = 0; i < g->nn; i++) {
		const TNode *n = &g->n[i];
		if (n->hidden || (keep && !keep[i])) continue;
		if (n->x + n->w < -px / zoom - 40 || n->x > (w - px) / zoom + 40 || n->y + n->h < -py / zoom - 40 || n->y > (h - py) / zoom + 40) continue;     /* 畫面外的不畫 */
		const NsDev *d = n->dev >= 0 ? s->d[n->dev] : NULL;
		int matched = !filter_on || hl[i] || (query_match(n, d, v->query) && (v->only_cat < 0 || (d && (int)d->cat == v->only_cat)) && (!v->only_bad || n->state == TS_BAD || n->state == TS_WARN || n->state == TS_UNKNOWN) && (!v->only_new || n->has_new));
		if (v->query[0] || v->only_cat >= 0 || v->only_bad || v->only_new) { if (n->kind != TK_DEVICE && n->kind != TK_AP && n->kind != TK_SWITCH && n->kind != TK_GATEWAY) matched = 1; }
		/* 「一眼看懂」：總覽模式把正常的節點淡化，問題的節點放大加光暈 */
		int problem = n->state == TS_BAD || n->state == TS_WARN || n->state == TS_UNKNOWN;
		double alpha = matched ? 1.0 : 0.22;
		if (v->compare && matched && n->kind == TK_DEVICE && !n->has_new && n->state != TS_GONE && !n->chg) alpha = 0.42;    /* 比較模式：沒變的淡化，變化的突出 */
		if (v->emph && !problem && n->kind == TK_DEVICE) alpha = 0.5;
		double sc = (v->emph && problem && n->kind == TK_DEVICE) ? 1.08 : 1.0;
		double cx = n->x + n->w / 2, cy = n->y + n->h / 2;
		cairo_save(cr);
		cairo_translate(cr, cx, cy); cairo_scale(cr, sc, sc); cairo_translate(cr, -cx, -cy);
		double sr, sg, sb;
		tg_state_color(n->state, dark, &sr, &sg, &sb);
		if (v->emph && problem && n->kind == TK_DEVICE) {       /* 光暈（脈動由呼叫端改 pulse，低影格率） */
			double pr = 6 + 5 * v->pulse;
			cairo_set_source_rgba(cr, sr, sg, sb, 0.20 + 0.16 * v->pulse);
			rrect(cr, n->x - pr, n->y - pr, n->w + 2 * pr, n->h + 2 * pr, 14 + pr / 2);
			cairo_fill(cr);
		}
		if (n->has_new && v->compare) { cairo_set_source_rgba(cr, 0.18, 0.75, 0.38, 0.40); rrect(cr, n->x - 6, n->y - 6, n->w + 12, n->h + 12, 15); cairo_fill(cr); }
		if (n->chg && v->compare && !n->has_new) { cairo_set_source_rgba(cr, 0.88, 0.54, 0.12, 0.38); rrect(cr, n->x - 6, n->y - 6, n->w + 12, n->h + 12, 15); cairo_fill(cr); }
		/* 縮得很小時簡化（細節看不見，也省時間：500 節點拖曳要 30 fps 以上）：LOD 2 只畫狀態色塊；LOD 1 只畫卡片、色帶與名稱 */
		if (zoom < 0.34) {
			cairo_set_source_rgba(cr, sr, sg, sb, alpha * (n->state == TS_OK ? 0.85 : 1.0));
			rrect(cr, n->x, n->y, n->w, n->h, 10);
			cairo_fill(cr);
			if (n->kind != TK_DEVICE) { col(cr, card, 0.9); rrect(cr, n->x + 8, n->y + 8, n->w - 16, n->h - 16, 6); cairo_fill(cr); }
			cairo_restore(cr);
			continue;
		}
		/* 卡片 */
		cairo_set_source_rgba(cr, 0, 0, 0, dark ? 0.35 * alpha : 0.07 * alpha);
		rrect(cr, n->x + 1, n->y + 2, n->w, n->h, 10); cairo_fill(cr);
		col(cr, card, alpha); rrect(cr, n->x, n->y, n->w, n->h, 10); cairo_fill(cr);
		cairo_set_source_rgba(cr, sr, sg, sb, alpha);
		cairo_set_line_width(cr, (hl[i] || v->sel == i) ? 3.2 : problem ? 2.4 : 1.2);
		if (n->state == TS_GONE) { double dd[2] = { 4, 3 }; cairo_set_dash(cr, dd, 2, 0); }
		rrect(cr, n->x, n->y, n->w, n->h, 10); cairo_stroke(cr);
		cairo_set_dash(cr, NULL, 0, 0);
		if (v->selmask && v->selmask[i]) {                          /* 多選：藍色外框 */
			cairo_set_source_rgba(cr, 0.14, 0.41, 0.82, 0.95);
			cairo_set_line_width(cr, 2.6);
			rrect(cr, n->x - 3, n->y - 3, n->w + 6, n->h + 6, 12); cairo_stroke(cr);
			cairo_set_source_rgba(cr, 0.14, 0.41, 0.82, 0.10);
			rrect(cr, n->x, n->y, n->w, n->h, 10); cairo_fill(cr);
		}
		if (v->drop1 == i + 1) {                                    /* 拖曳放置目標（位置方塊） */
			cairo_set_source_rgba(cr, 0.18, 0.75, 0.38, 0.9);
			cairo_set_line_width(cr, 3.4);
			rrect(cr, n->x - 6, n->y - 6, n->w + 12, n->h + 12, 14); cairo_stroke(cr);
		}
		/* 狀態色帶（左） */
		cairo_save(cr); rrect(cr, n->x, n->y, n->w, n->h, 10); cairo_clip(cr);
		cairo_set_source_rgba(cr, sr, sg, sb, alpha); cairo_rectangle(cr, n->x, n->y, 5, n->h); cairo_fill(cr);
		cairo_restore(cr);
		int lod1 = zoom < 0.55;
		unsigned ic = ((unsigned)(sr * 255) << 16) | ((unsigned)(sg * 255) << 8) | (unsigned)(sb * 255);
		if (!lod1) icon(cr, n->kind, n->cat, n->x + 24, n->y + n->h / 2 - 3, 24, n->state == TS_OK ? (dark ? 0xc9ced8 : 0x4a5361) : ic);
		cairo_set_source_rgba(cr, 0, 0, 0, 0);
		char b[100];
		font(cr, fam, 12, 1);
		col(cr, text, alpha);
		const char *lab = n->label;
		char masked[100];
		if (v->anonymize && n->dev >= 0) { ns_mask_text(lab, masked, sizeof masked); lab = masked; }
		ell(cr, lab, n->w - 62, b, sizeof b);
		cairo_move_to(cr, n->x + 42, n->y + 20); cairo_show_text(cr, b);
		if (lod1) { badge(cr, n->state, n->x + n->w - 12, n->y + 12, 6.2, ic); cairo_restore(cr); continue; }
		font(cr, fam, 10.5, 0);
		col(cr, dim, alpha);
		ell(cr, n->sub, n->w - 48, b, sizeof b);
		if (v->anonymize && n->dev >= 0 && s->d[n->dev]->mac[0] && !s->d[n->dev]->ip[0]) { ns_mask_mac(s->d[n->dev]->mac, b); }
		cairo_move_to(cr, n->x + 42, n->y + 35); cairo_show_text(cr, b);
		/* OS 小徽章 */
		if (d && d->os_conf >= 50 && strcmp(d->os, _("無法判斷"))) {
			char o2[40];
			ns_cpy(o2, sizeof o2, d->os);
			char *pp = strstr(o2, "（");
			if (pp) *pp = 0;
			font(cr, fam, 9, 0);
			ell(cr, o2, n->w - 50, b, sizeof b);
			cairo_text_extents_t te; cairo_text_extents(cr, b, &te);
			col(cr, dark ? 0x333844 : 0xe9edf3, alpha); rrect(cr, n->x + 42, n->y + 40, te.x_advance + 8, 12, 5); cairo_fill(cr);
			col(cr, dim, alpha); cairo_move_to(cr, n->x + 46, n->y + 49); cairo_show_text(cr, b);
		}
		/* 狀態徽章（右上）、警示點 */
		badge(cr, n->state, n->x + n->w - 12, n->y + 12, 6.2, ic);
		cairo_new_path(cr);
		if (n->danger) { cairo_set_source_rgba(cr, 0.85, 0.2, 0.2, alpha); cairo_arc(cr, n->x + n->w - 12, n->y + n->h - 11, 4.5, 0, 7); cairo_fill(cr); }
		cairo_new_path(cr);
		if (n->policy && !n->danger) { cairo_set_source_rgba(cr, 0.85, 0.5, 0.1, alpha); cairo_arc(cr, n->x + n->w - 12, n->y + n->h - 11, 4, 0, 7); cairo_fill(cr); }
		if (n->kind == TK_GATEWAY || n->kind == TK_SWITCH || n->kind == TK_AP || n->kind == TK_HUB || n->kind == TK_GROUP) { font(cr, fam, 9, 0); }
		cairo_restore(cr);
	}
	if (v->box_on) {                                               /* 框選矩形（圖座標） */
		double bx = fmin(v->box[0], v->box[2]), by = fmin(v->box[1], v->box[3]), bw = fabs(v->box[2] - v->box[0]), bh = fabs(v->box[3] - v->box[1]);
		cairo_set_source_rgba(cr, 0.14, 0.41, 0.82, 0.12); cairo_rectangle(cr, bx, by, bw, bh); cairo_fill(cr);
		cairo_set_source_rgba(cr, 0.14, 0.41, 0.82, 0.9); cairo_set_line_width(cr, 1.5 / zoom); cairo_rectangle(cr, bx, by, bw, bh); cairo_stroke(cr);
	}
	cairo_restore(cr);
	free(hl); free(path); free(keep);
	if (v->compare) {                                              /* 比較模式圖例：新增＝綠光暈、消失＝灰色虛線框、連線變更＝橘線 */
		double lw = 236, lh = 86, lx = w - lw - 14, ly = 14;
		col(cr, card, 0.94); rrect(cr, lx, ly, lw, lh, 10); cairo_fill(cr);
		col(cr, line, 1); cairo_set_line_width(cr, 1); rrect(cr, lx, ly, lw, lh, 10); cairo_stroke(cr);
		font(cr, fam, 11, 1); col(cr, text, 1); cairo_move_to(cr, lx + 12, ly + 18); cairo_show_text(cr, _("與上一份掃描比較"));
		font(cr, fam, 11, 0);
		cairo_set_source_rgba(cr, 0.18, 0.75, 0.38, 0.45); rrect(cr, lx + 12, ly + 28, 22, 12, 4); cairo_fill(cr);
		col(cr, text, 1); cairo_move_to(cr, lx + 44, ly + 38); cairo_show_text(cr, _("新增"));
		double dd[2] = { 3, 2 }; cairo_set_dash(cr, dd, 2, 0); col(cr, dim, 1); cairo_set_line_width(cr, 1.4); rrect(cr, lx + 100, ly + 28, 22, 12, 4); cairo_stroke(cr); cairo_set_dash(cr, NULL, 0, 0);
		col(cr, text, 1); cairo_move_to(cr, lx + 132, ly + 38); cairo_show_text(cr, _("消失"));
		col(cr, 0xe08a1e, 1); cairo_set_line_width(cr, 3); cairo_move_to(cr, lx + 12, ly + 62); cairo_line_to(cr, lx + 34, ly + 62); cairo_stroke(cr);
		col(cr, text, 1); cairo_move_to(cr, lx + 44, ly + 66); cairo_show_text(cr, _("連線變更（換了上游或 AP）"));
	}
	if (v->show_legend) {
		double lx = 14, ly = h - 118;
		col(cr, card, 0.94); rrect(cr, lx, ly, 232, 104, 10); cairo_fill(cr);
		col(cr, line, 1); cairo_set_line_width(cr, 1); rrect(cr, lx, ly, 232, 104, 10); cairo_stroke(cr);
		font(cr, fam, 11, 0);
		for (int i = 0; i < 6; i++) {
			double sr, sg, sb;
			tg_state_color(i, dark, &sr, &sg, &sb);
			unsigned c = ((unsigned)(sr * 255) << 16) | ((unsigned)(sg * 255) << 8) | (unsigned)(sb * 255);
			double x = lx + 14 + (i % 2) * 112, y = ly + 18 + (i / 2) * 20;
			badge(cr, i, x, y - 3, 5.5, c);
			col(cr, text, 1); { char lb[80]; ell(cr, tg_state_name(i), 98, lb, sizeof lb); cairo_move_to(cr, x + 12, y); cairo_show_text(cr, lb); }
		}
		col(cr, dim, 1); cairo_set_line_width(cr, 1.6);
		cairo_move_to(cr, lx + 12, ly + 86); cairo_line_to(cr, lx + 44, ly + 86); cairo_stroke(cr);
		cairo_move_to(cr, lx + 50, ly + 90); cairo_show_text(cr, _("已確認連線"));
		double dd[2] = { 5, 3 }; cairo_set_dash(cr, dd, 2, 0);
		cairo_move_to(cr, lx + 122, ly + 86); cairo_line_to(cr, lx + 154, ly + 86); cairo_stroke(cr); cairo_set_dash(cr, NULL, 0, 0);
		cairo_move_to(cr, lx + 160, ly + 90); cairo_show_text(cr, _("推論"));
	}
}

/* ---------------------------------------------------------------- 匯出 */
int tg_export(const TGraph *g, const NsDevs *s, const TView *v0, const char *path, const char *fmt, const char *title)
{
	TView v = *v0;
	v.zoom = 0;
	char ts[40];
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	strftime(ts, sizeof ts, "%Y-%m-%d %H:%M", &tm);
	const char *fam = "Noto Sans CJK TC";
	if (!strcmp(fmt, "json")) {
		FILE *f = fopen(path, "w");
		if (!f) return -1;
		fprintf(f, "{\"generated\":\"%s\",\"anonymized\":%s,\"nodes\":[", ts, v.anonymize ? "true" : "false");
		for (int i = 0, first = 1; i < g->nn; i++) {
			const TNode *n = &g->n[i];
			if (v.sel_only && v.selmask && !v.selmask[i]) continue;
			char l[200], m[100];
			const char *lab = n->label;
			if (v.anonymize && n->dev >= 0) { ns_mask_text(lab, m, sizeof m); lab = m; }
			ns_json_esc(lab, l, sizeof l);
			char ip[80] = "";
			if (n->dev >= 0) ns_json_esc(s->d[n->dev]->ip, ip, sizeof ip);
			fprintf(f, "%s{\"id\":%d,\"kind\":%d,\"label\":\"%s\",\"ip\":\"%s\",\"state\":\"%s\",\"x\":%.0f,\"y\":%.0f}", first ? "" : ",", i, n->kind, l, ip, tg_state_name(n->state), n->x, n->y);
			first = 0;
		}
		fprintf(f, "],\"edges\":[");
		for (int i = 0; i < g->ne; i++) fprintf(f, "%s{\"from\":%d,\"to\":%d,\"confirmed\":%s,\"label\":\"%s\"}", i ? "," : "", g->e[i].a, g->e[i].b, g->e[i].confirmed ? "true" : "false", g->e[i].label);
		fprintf(f, "]}\n");
		fclose(f);
		return 0;
	}
	double W = 1400, H = 900;
	cairo_surface_t *sf;
	if (!strcmp(fmt, "svg")) sf = cairo_svg_surface_create(path, W, H);
	else if (!strcmp(fmt, "pdf")) { W = 1190; H = 842; sf = cairo_pdf_surface_create(path, W, H); }   /* A3 橫向（點，1190×842） */
	else sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)W * 2, (int)H * 2);
	if (cairo_surface_status(sf)) return -1;
	cairo_t *cr = cairo_create(sf);
	if (!strcmp(fmt, "png")) cairo_scale(cr, 2, 2);
	v.show_legend = 1;
	tg_draw(cr, g, s, &v, W, H, v.compare ? 0 : 0, fam);
	char t[300];
	snprintf(t, sizeof t, "%s  ·  %s%s", title ? title : _("網路拓樸圖"), ts, v.anonymize ? _("  ·  已去識別化（MAC 後半與主機名稱遮蔽）") : "");
	font(cr, fam, 13, 1);
	cairo_set_source_rgb(cr, 0.1, 0.12, 0.16);
	cairo_move_to(cr, 16, 22);
	cairo_show_text(cr, t);
	cairo_destroy(cr);
	int r = 0;
	if (!strcmp(fmt, "png")) r = cairo_surface_write_to_png(sf, path) == CAIRO_STATUS_SUCCESS ? 0 : -1;
	cairo_surface_finish(sf);
	cairo_surface_destroy(sf);
	return r;
}
