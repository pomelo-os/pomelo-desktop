/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 螢幕輸出：建立、畫一幀、拆除。多螢幕排列/旋轉是 M2 才要對齊 pomelo-wm 的範圍，
 * 這裡先用 wlr_output_layout_add_auto() 讓 wlroots 自動橫向排列，夠 M1 用。 */
#include <stdlib.h>
#include <time.h>
#include <cairo/cairo.h>
#include "pomelo-compositor.h"

/* 螢幕的背景：跟開機畫面（pomelo-plymouth）、登入畫面（pomelo-greeter 的內建漸層＋上下暗角）一模一樣。
 * 開機畫面結束到登入畫面（或自動登入的桌面）畫出來之前，畫面上看到的就是這張，不會閃一下深灰色。 */
static struct wlr_buffer *bg_render(int w, int h)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	cairo_t *cr = cairo_create(s);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, w, h);
	cairo_pattern_add_color_stop_rgb(g, 0.0, 0.20, 0.36, 0.66);
	cairo_pattern_add_color_stop_rgb(g, 0.5, 0.52, 0.42, 0.74);
	cairo_pattern_add_color_stop_rgb(g, 1.0, 0.98, 0.62, 0.48);
	cairo_set_source(cr, g);
	cairo_paint(cr);
	cairo_pattern_destroy(g);
	cairo_pattern_t *r = cairo_pattern_create_radial(w * 0.7, h * 0.35, 0, w * 0.7, h * 0.35, w * 0.55);
	cairo_pattern_add_color_stop_rgba(r, 0, 1, 1, 1, 0.22);
	cairo_pattern_add_color_stop_rgba(r, 1, 1, 1, 1, 0);
	cairo_set_source(cr, r);
	cairo_paint(cr);
	cairo_pattern_destroy(r);
	cairo_pattern_t *v = cairo_pattern_create_linear(0, 0, 0, h);
	cairo_pattern_add_color_stop_rgba(v, 0.0, 0, 0, 0, 0.30);
	cairo_pattern_add_color_stop_rgba(v, 0.30, 0, 0, 0, 0.0);
	cairo_pattern_add_color_stop_rgba(v, 0.60, 0, 0, 0, 0.0);
	cairo_pattern_add_color_stop_rgba(v, 1.0, 0, 0, 0, 0.45);
	cairo_set_source(cr, v);
	cairo_paint(cr);
	cairo_pattern_destroy(v);
	cairo_destroy(cr);
	struct wlr_buffer *buf = pomelo_cairo_to_buffer(s);
	cairo_surface_destroy(s);
	return buf;
}

/* 每個螢幕的背景放到它在排列裡的位置；大小變了（換解析度、旋轉）才重畫 */
void pomelo_output_bg_update(struct pomelo_server *server)
{
	struct pomelo_output *o;
	wl_list_for_each(o, &server->outputs, link) {
		struct wlr_box box;
		wlr_output_layout_get_box(server->output_layout, o->wlr_output, &box);
		if (box.width <= 0 || box.height <= 0) continue;
		if (!o->bg || o->bg_w != box.width || o->bg_h != box.height) {
			/* 只有平滑的漸層：畫成四分之一大再放大，看不出差別，1080p 的螢幕從 8 MB 變成 0.5 MB（0.40） */
			struct wlr_buffer *buf = bg_render((box.width + 3) / 4, (box.height + 3) / 4);
			if (!buf) continue;
			if (!o->bg) o->bg = wlr_scene_buffer_create(server->bg_tree, buf);
			else wlr_scene_buffer_set_buffer(o->bg, buf);
			wlr_scene_buffer_set_dest_size(o->bg, box.width, box.height);
			wlr_buffer_drop(buf);
			o->bg_w = box.width;
			o->bg_h = box.height;
		}
		if (o->bg) wlr_scene_node_set_position(&o->bg->node, box.x, box.y);
	}
}

static void output_frame(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_output *output = wl_container_of(listener, output, frame);
	struct wlr_scene *scene = output->server->scene;
	struct wlr_scene_output *scene_output = wlr_scene_get_scene_output(scene, output->wlr_output);
	if (!scene_output) return;
	pomelo_lock_raise();   /* 鎖定畫面永遠在最上面（中間有誰被拉到最上層也一樣） */
	wlr_scene_output_commit(scene_output, NULL);
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(scene_output, &now);
}

static void output_request_state(struct wl_listener *listener, void *data)
{
	struct pomelo_output *output = wl_container_of(listener, output, request_state);
	const struct wlr_output_event_request_state *event = data;
	wlr_output_commit_state(output->wlr_output, event->state);
	pomelo_output_bg_update(output->server);
}

static void output_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct pomelo_output *output = wl_container_of(listener, output, destroy);
	wl_list_remove(&output->frame.link);
	wl_list_remove(&output->destroy.link);
	wl_list_remove(&output->request_state.link);
	wl_list_remove(&output->link);
	struct pomelo_server *server = output->server;
	if (output->bg) wlr_scene_node_destroy(&output->bg->node);
	pomelo_layers_output_gone(output->wlr_output);
	pomelo_ftl_output_gone(output->wlr_output);
	free(output);
	pomelo_sync_mons(server);
	pomelo_layers_arrange();
}

void pomelo_new_output(struct wl_listener *listener, void *data)
{
	struct pomelo_server *server = wl_container_of(listener, server, new_output);
	struct wlr_output *wlr_output = data;

	wlr_output_init_render(wlr_output, server->allocator, server->renderer);

	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	struct wlr_output_mode *mode = wlr_output_preferred_mode(wlr_output);
	if (mode) wlr_output_state_set_mode(&state, mode);
	wlr_output_commit_state(wlr_output, &state);
	wlr_output_state_finish(&state);

	struct pomelo_output *output = calloc(1, sizeof *output);
	output->server = server;
	output->wlr_output = wlr_output;
	output->frame.notify = output_frame;
	wl_signal_add(&wlr_output->events.frame, &output->frame);
	output->request_state.notify = output_request_state;
	wl_signal_add(&wlr_output->events.request_state, &output->request_state);
	output->destroy.notify = output_destroy;
	wl_signal_add(&wlr_output->events.destroy, &output->destroy);
	wl_list_insert(&server->outputs, &output->link);

	struct wlr_output_layout_output *l_output =
		wlr_output_layout_add_auto(server->output_layout, wlr_output);
	struct wlr_scene_output *scene_output = wlr_scene_output_create(server->scene, wlr_output);
	output->scene_output = scene_output;
	wlr_scene_output_layout_add_output(server->scene_layout, l_output, scene_output);
	pomelo_sync_mons(server);
	pomelo_layers_arrange();
}
