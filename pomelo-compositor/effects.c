/* SPDX-License-Identifier: GPL-3.0-or-later */
/* picom.conf 的等價物：陰影＋淡入，數值抄自 pomelo-wm/picom.conf
 * （shadow-radius 22、shadow-opacity 0.42、offset -22/-16、fade-in-step 0.07／10ms）。
 * 陰影用很多層半透明的圓角矩形疊出模糊邊緣（跟 pomelo-wm/pomelo.c 的 overview() 畫陰影
 * 用的是同一招，只是這裡層數更多、是為一般視窗持續顯示用，不是總覽縮圖）。
 * 淡出沒做：client 一旦 unmap，它的畫面就沒了，要先把最後一幀另存成獨立 buffer 才能在
 * 淡出動畫期間繼續顯示，這次先不做，留作之後加強。 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <cairo/cairo.h>
#include "pomelo-compositor.h"
#include "config.h"

#define SHADOW_RADIUS 22
#define SHADOW_OPACITY 0.42
#define SHADOW_OFFSET_X -22
#define SHADOW_OFFSET_Y -16
#define FADE_STEP 0.12
#define FADE_INTERVAL_MS 12

static void rrect(cairo_t *cr, double x, double y, double w, double h, double r)
{
	if (r < 0.1) { cairo_rectangle(cr, x, y, w, h); return; }
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -M_PI_2, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI_2);
	cairo_arc(cr, x + r, y + h - r, r, M_PI_2, M_PI);
	cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI_2);
	cairo_close_path(cr);
}

/* 是不是 picom.conf 的 shadow-exclude 名單（我們的簡化版：只對應得到小柚這一條，
 * dock/desktop/dnd 本來就不是 decorated，已經被 pomelo_shadow_refresh 的呼叫端排除掉） */
static int is_shadow_excluded(struct pomelo_view *v)
{
	return !strcmp(pomelo_view_class(v), "pomelo-assistant");
}

/* 陰影只是畫面效果：wlr_scene_node_at 預設整塊 buffer 都算「點得到」，陰影超出視窗的那一圈
 * 會擋住後面視窗邊緣的點擊（點了沒反應，因為陰影不是任何程式的畫面） */
static bool no_input(struct wlr_scene_buffer *buffer, double *sx, double *sy)
{
	(void)buffer; (void)sx; (void)sy;
	return false;
}

/* 陰影是九宮格：所有視窗共用一張小範本（一個小視窗的陰影），四個角原樣貼、四條邊與中間拉長。
 * 以前每個視窗一張跟視窗一樣大的圖、每次改大小都重畫 22 層圓角矩形（大視窗一次要填幾千萬個像素），
 * 拖曳縮放時會卡、每個視窗還佔好幾 MB 記憶體；現在改大小只是移動九個節點（0.40）。
 * 每一層圓角矩形的彎曲部分離圖邊都是 SHADOW_RADIUS＋corner_r 以內，所以角落取這麼大、中間一欄一列是直的，
 * 拉長後跟直接畫的一模一樣。 */
#define TMPL_CORNER (SHADOW_RADIUS + corner_r + 2)
#define TMPL_SIZE (2 * TMPL_CORNER + 1)

/* 九片各自是一張小圖（不從同一張大圖裁切）：wlroots 0.17 的 pixman 繪製器（沒有 3D 顯示卡的虛擬機用它）
 * 在「裁切＋縮放」時取樣位置算錯，拉長的那幾片會整片不見 */
static struct wlr_buffer *slices[9];

static int shadow_slices(void)
{
	if (slices[0]) return 1;
	int pad = SHADOW_RADIUS, S = TMPL_SIZE, W = S - 2 * pad, C = TMPL_CORNER;
	cairo_surface_t *tmpl = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, S, S);
	cairo_t *cr = cairo_create(tmpl);
	int layers = SHADOW_RADIUS;
	double a = 1.0 - pow(1.0 - SHADOW_OPACITY, 1.0 / layers);
	cairo_set_source_rgba(cr, 0, 0, 0, a);
	for (int k = layers; k >= 1; k--) {
		rrect(cr, pad - k, pad - k, W + 2 * k, W + 2 * k, corner_r + k);
		cairo_fill(cr);
	}
	cairo_destroy(cr);
	int off[3] = { 0, C, C + 1 }, len[3] = { C, 1, C };
	for (int r = 0; r < 3; r++)
		for (int c = 0; c < 3; c++) {
			cairo_surface_t *piece = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, len[c], len[r]);
			cairo_t *pc = cairo_create(piece);
			cairo_set_source_surface(pc, tmpl, -off[c], -off[r]);
			cairo_set_operator(pc, CAIRO_OPERATOR_SOURCE);
			cairo_paint(pc);
			cairo_destroy(pc);
			slices[r * 3 + c] = pomelo_cairo_to_buffer(piece);   /* 一直留著（我們持有一個參考） */
			cairo_surface_destroy(piece);
		}
	cairo_surface_destroy(tmpl);
	for (int i = 0; i < 9; i++) if (!slices[i]) return 0;
	return 1;
}

void pomelo_shadow_refresh(struct pomelo_view *v)
{
	if (!v->decorated || v->csd || v->fullscreen || !v->frame_tree || is_shadow_excluded(v)) {
		if (v->shadow_tree) wlr_scene_node_set_enabled(&v->shadow_tree->node, false);
		return;
	}
	int C = TMPL_CORNER;
	int sw = pomelo_fw(v) + 2 * SHADOW_RADIUS, sh = pomelo_fh(v) + 2 * SHADOW_RADIUS;
	if (sw < 2 * C + 1 || sh < 2 * C + 1) {   /* 比範本還小的視窗（幾乎不會有）：不畫陰影 */
		if (v->shadow_tree) wlr_scene_node_set_enabled(&v->shadow_tree->node, false);
		return;
	}
	if (!shadow_slices()) return;
	if (!v->shadow_tree) {
		v->shadow_tree = wlr_scene_tree_create(v->frame_tree);
		wlr_scene_node_lower_to_bottom(&v->shadow_tree->node);
		for (int i = 0; i < 9; i++) {
			v->shadow[i] = wlr_scene_buffer_create(v->shadow_tree, slices[i]);
			v->shadow[i]->point_accepts_input = no_input;
			wlr_scene_buffer_set_opacity(v->shadow[i], v->opacity);
			/* 邊是 1 像素拉長：用最近鄰取樣才是精確的複製（雙線性在 pixman 下圖片外面當透明，整條邊會兩頭變淡） */
			wlr_scene_buffer_set_filter_mode(v->shadow[i], WLR_SCALE_FILTER_NEAREST);
		}
	}
	/* 3×3：欄是「左角、中間（拉長）、右角」，列也一樣 */
	int xs[3] = { 0, C, sw - C }, ws[3] = { C, sw - 2 * C, C };
	int ys[3] = { 0, C, sh - C }, hs[3] = { C, sh - 2 * C, C };
	for (int r = 0; r < 3; r++)
		for (int c = 0; c < 3; c++) {
			struct wlr_scene_buffer *b = v->shadow[r * 3 + c];
			wlr_scene_buffer_set_dest_size(b, ws[c], hs[r]);
			wlr_scene_node_set_position(&b->node, xs[c], ys[r]);
		}
	/* picom 的 shadow-offset 就是陰影圖左上角相對視窗左上角的位置，已經包含半徑那一圈
	 * （-22／-16：左右置中、往下 6 px），不能再減一次 pad，不然整片陰影往左上偏 22 px，右邊就沒有陰影 */
	wlr_scene_node_set_position(&v->shadow_tree->node, SHADOW_OFFSET_X, SHADOW_OFFSET_Y);
	wlr_scene_node_set_enabled(&v->shadow_tree->node, true);
}

/* 統一設定一個視窗（裝飾＋內容＋陰影）的整體不透明度，淡入動畫用 */
static void set_opacity(struct pomelo_view *v, double o)
{
	v->opacity = o;
	if (v->decorated) {
		pomelo_frame_set_opacity(v, o);
		if (v->shadow_tree) for (int i = 0; i < 9; i++) wlr_scene_buffer_set_opacity(v->shadow[i], o);
	}
	struct wlr_scene_buffer *cb = pomelo_content_buffer(v);
	if (cb) wlr_scene_buffer_set_opacity(cb, o);
}

static int fade_tick(void *data)
{
	struct pomelo_view *v = data;
	double o = v->opacity + FADE_STEP;
	if (o >= 1.0) {
		set_opacity(v, 1.0);
		wl_event_source_remove(v->fade_timer);
		v->fade_timer = NULL;
		return 0;
	}
	set_opacity(v, o);
	wl_event_source_timer_update(v->fade_timer, FADE_INTERVAL_MS);
	return 0;
}

void pomelo_fade_in(struct pomelo_view *v)
{
	if (!strcmp(pomelo_view_class(v), "pomelo-assistant")) {
		set_opacity(v, 1.0);
		return;
	}
	set_opacity(v, 0.0);
	v->fade_timer = wl_event_loop_add_timer(v->server->wl_event_loop, fade_tick, v);
	wl_event_source_timer_update(v->fade_timer, FADE_INTERVAL_MS);
}

void pomelo_fade_cancel(struct pomelo_view *v)
{
	if (v->fade_timer) {
		wl_event_source_remove(v->fade_timer);
		v->fade_timer = NULL;
	}
}
