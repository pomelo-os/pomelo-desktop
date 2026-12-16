/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 視窗裝飾：標題列＋紅綠燈按鈕，畫法對齊 pomelo-wm/pomelo.c 的 draw_frame()。
 * wlr_scene 沒有「貼一張 cairo 畫出來的圖」這種現成節點，所以自己包一個最小的
 * struct wlr_buffer（只要能被讀取 pixel data 就夠，不需要 dmabuf/shm），
 * 每次要重畫（focus 變了、滑鼠移上按鈕…）就整張重新產生，title bar 很小，
 * 重新畫＋複製一次的成本可以忽略。 */
#include <dlfcn.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "pomelo-compositor.h"
#include "config.h"
#include <cairo/cairo.h>
#include <drm_fourcc.h>
#include <wlr/interfaces/wlr_buffer.h>

struct pomelo_deco_buffer {
	struct wlr_buffer base;
	void *data;
	size_t stride;
};

static void deco_buffer_destroy(struct wlr_buffer *wlr_buffer)
{
	struct pomelo_deco_buffer *buf = wl_container_of(wlr_buffer, buf, base);
	free(buf->data);
	free(buf);
}

static bool deco_buffer_begin_data_ptr_access(struct wlr_buffer *wlr_buffer, uint32_t flags,
                                               void **data, uint32_t *format, size_t *stride)
{
	(void)flags;
	struct pomelo_deco_buffer *buf = wl_container_of(wlr_buffer, buf, base);
	*data = buf->data;
	*format = DRM_FORMAT_ARGB8888;
	*stride = buf->stride;
	return true;
}

static void deco_buffer_end_data_ptr_access(struct wlr_buffer *wlr_buffer) { (void)wlr_buffer; }

static const struct wlr_buffer_impl deco_buffer_impl = {
	.destroy = deco_buffer_destroy,
	.begin_data_ptr_access = deco_buffer_begin_data_ptr_access,
	.end_data_ptr_access = deco_buffer_end_data_ptr_access,
};

struct wlr_buffer *pomelo_cairo_to_buffer(void *cairo_surface_arg)
{
	cairo_surface_t *surface = cairo_surface_arg;
	cairo_surface_flush(surface);
	int w = cairo_image_surface_get_width(surface);
	int h = cairo_image_surface_get_height(surface);
	size_t stride = cairo_image_surface_get_stride(surface);
	unsigned char *src = cairo_image_surface_get_data(surface);

	struct pomelo_deco_buffer *buf = calloc(1, sizeof *buf);
	buf->data = malloc(stride * h);
	memcpy(buf->data, src, stride * h);
	buf->stride = stride;
	wlr_buffer_init(&buf->base, &deco_buffer_impl, w, h);
	return &buf->base;
}

static void rgb(cairo_t *cr, unsigned int c, double a)
{
	cairo_set_source_rgba(cr, ((c >> 16) & 0xff) / 255.0, ((c >> 8) & 0xff) / 255.0,
	                      (c & 0xff) / 255.0, a);
}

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

static const unsigned int btn_color[3] = { 0xff5f57, 0xfebc2e, 0x28c840 };
static const unsigned int btn_edge[3]  = { 0xe0443e, 0xdea123, 0x1aab29 };

/* 第 i 顆按鈕（0 關閉、1 縮小、2 放大）的中心 x；按鈕靠右，跟 pomelo-wm 預設一致 */
static double btn_cx(int w, int i)
{
	static const int from_right[3] = { 0, 2, 1 };
	return w - border_w - 14 - from_right[i] * 20;
}

int pomelo_deco_btn_at(struct pomelo_view *v, int x, int y)
{
	if (y < 0 || y >= title_h) return -1;
	for (int i = 0; i < 3; i++)
		if (fabs(x - btn_cx(pomelo_fw(v), i)) <= 8) return i;
	return -1;
}

static const float border_rgba[4] = { 0.79f, 0.79f, 0.80f, 1.0f };

/* 標題列畫在整個外框寬度上、從 (0,0) 開始，連同上邊框跟左右邊框的最上面一段，上方兩個角是圓的、
 * 外面透明。畫法對齊 pomelo-wm 的 draw_frame()：先鋪邊框色，再往內縮一點畫標題列底色。 */
/* 標題文字的排版：阿拉伯、希伯來、天城文、孟加拉、泰文等需要 HarfBuzz 與字型遞補，這些在 libpomelo。
 * 執行時才 dlopen（找不到就退回 cairo 內建的簡單繪字），不增加編譯與封裝相依。 */
static void (*lp_show)(cairo_t *, const char *);
static void (*lp_extents)(cairo_t *, const char *, cairo_text_extents_t *);
static int lp_tried;
static int lp_load(void)
{
	if (!lp_tried) {
		lp_tried = 1;
		void *h = dlopen("libpomelo.so.0", RTLD_NOW | RTLD_LOCAL);
		if (h) {
			lp_show = (void (*)(cairo_t *, const char *))dlsym(h, "pm_show_text");
			lp_extents = (void (*)(cairo_t *, const char *, cairo_text_extents_t *))dlsym(h, "pm_text_extents");
			if (!lp_show || !lp_extents) lp_show = NULL, lp_extents = NULL;
		}
	}
	return lp_show != NULL;
}
/* 只有非 ASCII 才可能要排版；純 ASCII 與中日韓維持原路徑，外觀不變 */
static int title_needs_shaping(const char *t)
{
	for (const unsigned char *p = (const unsigned char *)t; *p; p++)
		if (*p >= 0xC4 && !(*p >= 0xE3 && *p <= 0xED)) return 1;
	return 0;
}

static void draw_titlebar(struct pomelo_view *v, cairo_t *cr, int w)
{
	int act = v == v->server->sel;
	cairo_save(cr);
	rrect(cr, 0, 0, w, title_h + corner_r, corner_r);
	cairo_clip(cr);
	cairo_set_source_rgba(cr, border_rgba[0], border_rgba[1], border_rgba[2], 1);
	cairo_paint(cr);
	rrect(cr, border_w, border_w, w - 2 * border_w, title_h + corner_r, corner_r - border_w);
	rgb(cr, act ? 0xe8e8ea : 0xeeeef0, 1);
	cairo_fill(cr);
	cairo_restore(cr);
	rgb(cr, 0xc9c9cc, 1);
	cairo_rectangle(cr, border_w, title_h - 1, w - 2 * border_w, 1);
	cairo_fill(cr);

	double cy = title_h / 2.0;
	for (int i = 0; i < 3; i++) {
		double cx = btn_cx(w, i);
		int colored = act || v->hover;
		cairo_arc(cr, cx, cy, 6, 0, 2 * M_PI);
		rgb(cr, colored ? btn_color[i] : 0xd0d0d2, 1);
		cairo_fill_preserve(cr);
		rgb(cr, colored ? btn_edge[i] : 0x000000, colored ? 1 : 0.12);
		cairo_set_line_width(cr, 0.8);
		cairo_stroke(cr);
		if (v->pressed == i + 1) {
			cairo_arc(cr, cx, cy, 6, 0, 2 * M_PI);
			rgb(cr, 0, 0.25);
			cairo_fill(cr);
		}
	}

	const char *title = pomelo_view_title(v);
	if (title) {
		cairo_select_font_face(cr, font_family, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
		cairo_set_font_size(cr, font_size);
		cairo_text_extents_t ext;
		int shaped = title_needs_shaping(title) && lp_load();
		if (shaped) lp_extents(cr, title, &ext);
		else cairo_text_extents(cr, title, &ext);
		int zone = border_w + 14 + 2 * 20 + 10;
		int room = w - 2 * (zone + 6);
		if (room > 20 && ext.width < room) {
			rgb(cr, act ? 0x1c1c1e : 0x8a8a8e, 1);
			cairo_move_to(cr, (w - ext.width) / 2 - ext.x_bearing, cy - ext.height / 2 - ext.y_bearing);
			if (shaped) lp_show(cr, title);
			else cairo_show_text(cr, title);
		}
	}
}

void pomelo_deco_redraw(struct pomelo_view *v)
{
	if (!v->decorated || v->csd || !v->frame_tree || !v->deco_buffer) return;
	int w = pomelo_fw(v);
	if (w < 1) w = 1;

	cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, title_h);
	cairo_t *cr = cairo_create(surf);
	draw_titlebar(v, cr, w);
	cairo_destroy(cr);
	struct wlr_buffer *buf = pomelo_cairo_to_buffer(surf);
	cairo_surface_destroy(surf);

	wlr_scene_buffer_set_buffer(v->deco_buffer, buf);
	wlr_buffer_drop(buf);
	pomelo_frame_layout(v);
}

/* ------------------------------------------------------------------ */
/* 圓角：wlroots 0.17 的 scene 沒辦法把程式的畫面裁成圓角（pomelo-wm 是靠 X 的 Shape 裁外框，
 * 程式視窗是外框的子視窗所以一起被裁；XWayland 底下 Shape 不會影響畫面）。上方兩角在我們自己畫的
 * 標題列裡；下方兩角的做法是把程式畫面最下面 rc 列從主畫面切掉，每一列另外用一個只取那一列、
 * 左右往內縮一點的 scene buffer 貼回去（同一張 buffer，不另外複製），內縮量排成圓弧，
 * 縮進去的地方就露出後面的東西；圓弧邊緣墊一塊邊框色的四分之一圓當作外框。 */

static int round_rows(void) { return corner_r - border_w; }

struct wlr_scene_buffer *pomelo_content_buffer(struct pomelo_view *v)
{
	if (!v->content_tree) return NULL;
	struct wlr_scene_node *n;
	wl_list_for_each(n, &v->content_tree->children, link)
		if (n->type == WLR_SCENE_NODE_BUFFER) return wlr_scene_buffer_from_node(n);
	return NULL;
}

/* 依目前狀態把程式畫面切好：主畫面去掉最下面 rc 列，細條各取一列。全螢幕、總覽、視窗太小時不切。 */
static void round_update(struct pomelo_view *v)
{
	struct wlr_scene_buffer *cb = pomelo_content_buffer(v);
	struct wlr_surface *s = pomelo_view_surface(v);
	int rc = round_rows();
	int W = s && s->buffer ? s->buffer->base.width : 0, H = s && s->buffer ? s->buffer->base.height : 0;
	int on = v->decorated && !v->csd && !v->fullscreen && !v->server->overview_active && cb &&
	         rc > 0 && rc <= ROUND_ROWS && W > 2 * rc && H > 2 * rc;
	for (int i = 0; i < ROUND_ROWS; i++)
		if (v->strip[i]) wlr_scene_node_set_enabled(&v->strip[i]->node, on && i < rc);
	if (!cb) return;
	if (v->server->overview_active) {
		/* 總覽中：程式送新畫面時 wlroots 會把大小設回原尺寸（例如終端機游標閃一下），要再縮回去 */
		if (v->ov_w > 0) {
			wlr_scene_buffer_set_source_box(cb, NULL);
			wlr_scene_buffer_set_dest_size(cb, v->ov_w, v->ov_h);
		}
		return;
	}
	if (!on) {
		wlr_scene_buffer_set_source_box(cb, NULL);
		if (s) {
			wlr_scene_buffer_set_dest_size(cb, s->current.width, s->current.height);
			wlr_scene_buffer_set_opaque_region(cb, &s->opaque_region);
		}
		return;
	}
	struct wlr_fbox src = { 0, 0, W, H - rc };
	wlr_scene_buffer_set_source_box(cb, &src);
	wlr_scene_buffer_set_dest_size(cb, W, H - rc);
	pixman_region32_t op;
	pixman_region32_init(&op);
	pixman_region32_intersect_rect(&op, &s->opaque_region, 0, 0, W, H - rc);
	wlr_scene_buffer_set_opaque_region(cb, &op);
	pixman_region32_fini(&op);
	for (int i = 0; i < rc; i++) {
		int y = H - rc + i;
		int inset = (int)lround(rc - sqrt(rc * rc - (i + 0.5) * (i + 0.5)));
		struct wlr_scene_buffer *sb = v->strip[i];
		wlr_scene_buffer_set_buffer(sb, &s->buffer->base);
		struct wlr_fbox row = { inset, y, W - 2 * inset, 1 };
		wlr_scene_buffer_set_source_box(sb, &row);
		wlr_scene_buffer_set_dest_size(sb, W - 2 * inset, 1);
		wlr_scene_node_set_position(&sb->node, inset, y);
	}
}

/* 程式送來新畫面：wlroots 先更新主畫面（它的監聽比較早註冊），這裡再切一次、細條換上新 buffer */
static void handle_commit(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_view *v = wl_container_of(listener, v, commit);
	round_update(v);
}

/* 外框各部分的位置、大小、要不要顯示（全螢幕時整個外框都不畫） */
void pomelo_frame_layout(struct pomelo_view *v)
{
	if (!v->decorated || v->csd || !v->frame_tree || !v->deco_buffer || v->server->overview_active) return;
	int on = !v->fullscreen, W = pomelo_fw(v), H = pomelo_fh(v), R = corner_r;
	wlr_scene_node_set_position(&v->deco_buffer->node, 0, 0);
	wlr_scene_node_set_enabled(&v->deco_buffer->node, on);
	wlr_scene_node_set_position(&v->border_rect->node, 0, R);
	wlr_scene_rect_set_size(v->border_rect, W, H - 2 * R > 0 ? H - 2 * R : 1);
	wlr_scene_node_set_enabled(&v->border_rect->node, on);
	wlr_scene_node_set_position(&v->border_bottom->node, R, H - R);
	wlr_scene_rect_set_size(v->border_bottom, W - 2 * R > 0 ? W - 2 * R : 1, R);
	wlr_scene_node_set_enabled(&v->border_bottom->node, on);
	wlr_scene_node_set_position(&v->corner[0]->node, 0, H - R);
	wlr_scene_node_set_position(&v->corner[1]->node, W - R, H - R);
	for (int i = 0; i < 2; i++) wlr_scene_node_set_enabled(&v->corner[i]->node, on);
	wlr_scene_node_set_position(&v->strip_tree->node, pomelo_bw(v), pomelo_th(v));
	round_update(v);
}

/* 總覽：外框縮成格子大小（w×h），圓角先不做，主畫面整張給總覽縮放 */
void pomelo_frame_overview(struct pomelo_view *v, int w, int h)
{
	if (!v->decorated || v->csd || !v->frame_tree) return;
	round_update(v);
	struct wlr_scene_buffer *cb = pomelo_content_buffer(v);
	if (cb) wlr_scene_buffer_set_source_box(cb, NULL);
	wlr_scene_node_set_position(&v->border_rect->node, 0, 0);
	wlr_scene_rect_set_size(v->border_rect, w, h);
	wlr_scene_node_set_enabled(&v->border_bottom->node, false);
	for (int i = 0; i < 2; i++) wlr_scene_node_set_enabled(&v->corner[i]->node, false);
	wlr_scene_buffer_set_dest_size(v->deco_buffer, w, title_h);
	if (v->shadow_tree) wlr_scene_node_set_enabled(&v->shadow_tree->node, false);   /* 陰影不會跟著縮，先藏起來 */
}

void pomelo_frame_set_opacity(struct pomelo_view *v, double o)
{
	if (!v->decorated || v->csd || !v->frame_tree || !v->deco_buffer) return;
	float color[4] = { border_rgba[0], border_rgba[1], border_rgba[2], (float)o };
	wlr_scene_rect_set_color(v->border_rect, color);
	wlr_scene_rect_set_color(v->border_bottom, color);
	for (int i = 0; i < 2; i++) wlr_scene_buffer_set_opacity(v->corner[i], o);
	for (int i = 0; i < ROUND_ROWS; i++) wlr_scene_buffer_set_opacity(v->strip[i], o);
	wlr_scene_buffer_set_opacity(v->deco_buffer, o);
}

/* 游標在細條上：細條不是 wlroots 認得的 surface 畫面，換算回程式畫面的座標 */
int pomelo_strip_surface_at(struct pomelo_view *v, struct wlr_scene_node *node, double lx, double ly,
                            struct wlr_surface **surface, double *sx, double *sy)
{
	if (!v || !v->strip_tree || !node || node->parent != v->strip_tree || !pomelo_view_surface(v)) return 0;
	int cx, cy;
	wlr_scene_node_coords(&v->strip_tree->node, &cx, &cy);
	*surface = pomelo_view_surface(v);
	*sx = lx - cx;
	*sy = ly - cy;
	return 1;
}

/* 四分之一圓（邊框色），墊在下方圓角的細條後面當外框 */
static struct wlr_buffer *corner_buffer(int right)
{
	int R = corner_r;
	cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, R, R);
	cairo_t *cr = cairo_create(surf);
	double cx = right ? 0 : R;
	cairo_move_to(cr, cx, 0);
	cairo_arc(cr, cx, 0, R, right ? 0 : M_PI_2, right ? M_PI_2 : M_PI);
	cairo_close_path(cr);
	cairo_set_source_rgba(cr, border_rgba[0], border_rgba[1], border_rgba[2], 1);
	cairo_fill(cr);
	cairo_destroy(cr);
	struct wlr_buffer *buf = pomelo_cairo_to_buffer(surf);
	cairo_surface_destroy(surf);
	return buf;
}

void pomelo_deco_create(struct pomelo_view *v)
{
	if (!v->decorated || v->csd || v->deco_buffer) return;
	/* 由下往上：外框（之後陰影會再墊到最底下）、程式畫面、細條、標題列 */
	v->border_bottom = wlr_scene_rect_create(v->frame_tree, 1, 1, border_rgba);
	wlr_scene_node_lower_to_bottom(&v->border_bottom->node);
	v->border_rect = wlr_scene_rect_create(v->frame_tree, 1, 1, border_rgba);
	wlr_scene_node_lower_to_bottom(&v->border_rect->node);
	for (int i = 0; i < 2; i++) {
		struct wlr_buffer *cb = corner_buffer(i);
		v->corner[i] = wlr_scene_buffer_create(v->frame_tree, cb);
		wlr_buffer_drop(cb);
		wlr_scene_node_lower_to_bottom(&v->corner[i]->node);
	}
	v->strip_tree = wlr_scene_tree_create(v->frame_tree);
	for (int i = 0; i < ROUND_ROWS; i++) {
		v->strip[i] = wlr_scene_buffer_create(v->strip_tree, NULL);
		wlr_scene_node_set_enabled(&v->strip[i]->node, false);
	}

	cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, title_h);
	struct wlr_buffer *buf = pomelo_cairo_to_buffer(surf);
	cairo_surface_destroy(surf);
	v->deco_buffer = wlr_scene_buffer_create(v->frame_tree, buf);
	wlr_buffer_drop(buf);

	v->commit.notify = handle_commit;
	wl_signal_add(&pomelo_view_surface(v)->events.commit, &v->commit);
	pomelo_deco_redraw(v);
}

/* frame_tree 拆掉前呼叫：場景節點跟著 frame_tree 一起釋放，這裡只要拿掉 commit 監聽 */
void pomelo_deco_destroy(struct pomelo_view *v)
{
	if (v->commit.link.next) {
		wl_list_remove(&v->commit.link);
		v->commit.link.next = v->commit.link.prev = NULL;
	}
	v->border_bottom = NULL;
	v->corner[0] = v->corner[1] = NULL;
	v->strip_tree = NULL;
	for (int i = 0; i < ROUND_ROWS; i++) v->strip[i] = NULL;
}

/* 視窗還在、但改成程式自己畫外框（原生 Wayland 的程式中途改了主意）：外框的節點整個拆掉，程式畫面不動 */
void pomelo_deco_remove(struct pomelo_view *v)
{
	struct wlr_scene_node *nodes[] = {
		v->deco_buffer ? &v->deco_buffer->node : NULL, v->border_rect ? &v->border_rect->node : NULL,
		v->border_bottom ? &v->border_bottom->node : NULL, v->corner[0] ? &v->corner[0]->node : NULL,
		v->corner[1] ? &v->corner[1]->node : NULL, v->strip_tree ? &v->strip_tree->node : NULL,
	};
	pomelo_deco_destroy(v);
	for (size_t i = 0; i < sizeof nodes / sizeof nodes[0]; i++) if (nodes[i]) wlr_scene_node_destroy(nodes[i]);
	v->deco_buffer = NULL;
	v->border_rect = NULL;
	struct wlr_scene_buffer *cb = pomelo_content_buffer(v);
	if (cb) wlr_scene_buffer_set_source_box(cb, NULL);   /* 下方圓角切掉的那幾列還回去 */
}
