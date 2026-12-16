/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 視窗管理：幾何、焦點、多螢幕、workarea、鍵盤動作——對齊 pomelo-wm/pomelo.c 的同名邏輯，
 * 但「視窗」換成 XWayland surface 包在 wlr_scene_tree 裡，移動/縮放用 scene node 位置，
 * 不再是 X11 的 XMoveResizeWindow／XReparentWindow。 */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include "pomelo-compositor.h"
#include "config.h"

#define LEN_ARR(x) (sizeof(x) / sizeof((x)[0]))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))

/* main() 裡設一次；action 函式（给 config.h 的 Key[] 用）沒有另外帶 server 參數的管道，
 * 跟 pomelo-wm 用全域 dpy/clients/sel 是同一種風格 */
static struct pomelo_server *S;

int pomelo_bw(struct pomelo_view *v) { return (!v->decorated || v->csd || v->fullscreen) ? 0 : border_w; }
int pomelo_th(struct pomelo_view *v) { return (!v->decorated || v->csd || v->fullscreen) ? 0 : title_h; }
int pomelo_fw(struct pomelo_view *v) { return v->w + 2 * pomelo_bw(v); }
int pomelo_fh(struct pomelo_view *v) { return v->h + pomelo_th(v) + pomelo_bw(v); }

void pomelo_sync_mons(struct pomelo_server *server)
{
	server->nmons = 0;
	struct pomelo_output *o;
	wl_list_for_each(o, &server->outputs, link) {
		if (server->nmons >= MAXMONS) break;
		struct wlr_box box;
		wlr_output_layout_get_box(server->output_layout, o->wlr_output, &box);
		if (wlr_box_empty(&box)) continue;
		server->mons[server->nmons++] = (Rect){ box.x, box.y, box.width, box.height };
	}
	if (server->nmons == 0) server->mons[server->nmons++] = (Rect){ 0, 0, 1920, 1080 };
	server->pmon = 0;
	pomelo_output_bg_update(server);   /* 螢幕排列變了：背景漸層跟著搬、跟著換大小 */
	pomelo_lock_outputs_changed();
	pomelo_outmgr_update();
	/* 螢幕排列或大小變了（旋轉、改解析度、拔掉螢幕）：跑到螢幕外面的視窗搬回它所在的螢幕裡，
	 * 放到最大的照新的大小重新放到最大 */
	struct pomelo_view *v;
	wl_list_for_each(v, &server->views, link) {
		if (!v->decorated || !v->frame_tree || v->fullscreen) continue;
		if (v->zoomed) { pomelo_set_zoom(v, 0); pomelo_set_zoom(v, 1); continue; }
		int fw = pomelo_fw(v), fh = pomelo_fh(v);
		Rect r = server->mons[pomelo_mon_at(server, v->x + fw / 2, v->y + fh / 2)];
		int nx = MAX(r.x, MIN(v->x, r.x + r.w - fw)), ny = MAX(r.y, MIN(v->y, r.y + r.h - fh));
		if (nx != v->x || ny != v->y) { v->x = nx; v->y = ny; pomelo_apply_geom(v); }
	}
}

int pomelo_mon_at(struct pomelo_server *server, int x, int y)
{
	for (int i = 0; i < server->nmons; i++) {
		Rect m = server->mons[i];
		if (x >= m.x && x < m.x + m.w && y >= m.y && y < m.y + m.h) return i;
	}
	return server->pmon;
}

int pomelo_pointer_mon(struct pomelo_server *server)
{
	return pomelo_mon_at(server, (int)server->cursor->x, (int)server->cursor->y);
}

/* 扣掉面板用 strut_partial 保留的空間，邏輯跟 pomelo-wm/pomelo.c 的 workarea() 一致 */
Rect pomelo_workarea(struct pomelo_server *server, int mon)
{
	Rect m = server->mons[mon];
	int x1 = m.x, y1 = m.y, x2 = m.x + m.w, y2 = m.y + m.h;
	struct pomelo_dock *d;
	wl_list_for_each(d, &server->docks, link) {
		long *st = d->strut;
		if (st[2] > 0 && st[8] < m.x + m.w && st[9] >= m.x) y1 = MAX(y1, (int)st[2]);
		if (st[3] > 0 && st[10] < m.x + m.w && st[11] >= m.x) y2 = MIN(y2, m.y + m.h - (int)st[3]);
		if (st[0] > 0 && st[4] < m.y + m.h && st[5] >= m.y) x1 = MAX(x1, (int)st[0]);
		if (st[1] > 0 && st[6] < m.y + m.h && st[7] >= m.y) x2 = MIN(x2, m.x + m.w - (int)st[1]);
	}
	if (x2 - x1 < 100 || y2 - y1 < 100) return m;
	return pomelo_layers_usable(mon, (Rect){ x1, y1, x2 - x1, y2 - y1 });   /* 原生面板（layer-shell）保留的空間 */
}

static int mon_of(struct pomelo_view *v)
{
	return pomelo_mon_at(v->server, v->x + pomelo_fw(v) / 2, v->y + pomelo_fh(v) / 2);
}

void pomelo_apply_geom(struct pomelo_view *v)
{
	if (v->w < 1) v->w = 1;
	if (v->h < 1) v->h = 1;
	if (!v->frame_tree) return;
	wlr_scene_node_set_position(&v->frame_tree->node, v->x, v->y);
	int gx, gy;
	pomelo_view_geo_offset(v, &gx, &gy);   /* 原生 Wayland 的 CSD 程式：surface 外圍那一圈陰影要扣掉 */
	wlr_scene_node_set_position(&v->content_tree->node, pomelo_bw(v) - gx, pomelo_th(v) - gy);
	if (v->popup_tree) wlr_scene_node_set_position(&v->popup_tree->node, pomelo_bw(v) - gx, pomelo_th(v) - gy);
	pomelo_view_configure(v);
	pomelo_ftl_moved(v);
	pomelo_xbridge_moved(v);
	pomelo_xbridge_stack(v->server);
	if (v->decorated) pomelo_deco_redraw(v);   /* 連外框各部分的位置與圓角一起排好 */
	pomelo_im_reposition();
}

static void save_geom(struct pomelo_view *v) { v->sx = v->x; v->sy = v->y; v->sw = v->w; v->sh = v->h; }
static void restore_geom(struct pomelo_view *v) { v->x = v->sx; v->y = v->sy; v->w = v->sw; v->h = v->sh; }

void pomelo_set_fullscreen(struct pomelo_view *v, int on)
{
	if (on == v->fullscreen) return;
	if (on) {
		if (!v->zoomed) save_geom(v);
		v->fullscreen = 1;
		Rect m = v->server->mons[mon_of(v)];
		v->x = m.x; v->y = m.y; v->w = m.w; v->h = m.h;
	} else {
		v->fullscreen = 0;
		restore_geom(v);
		v->zoomed = 0;
	}
	pomelo_apply_geom(v);
	pomelo_shadow_refresh(v);
	pomelo_view_set_fullscreen(v, on);
	pomelo_xbridge_update(v);
	pomelo_ftl_update(v);
	if (v->server->sel == v) pomelo_restack(v->server);   /* 全螢幕時面板讓開、離開全螢幕再蓋回來 */
}

void pomelo_set_zoom(struct pomelo_view *v, int on)
{
	if (v->fullscreen || on == v->zoomed) return;
	if (on) {
		save_geom(v);
		Rect r = pomelo_workarea(v->server, mon_of(v));
		v->x = r.x; v->y = r.y;
		v->w = r.w - 2 * pomelo_bw(v);
		v->h = r.h - pomelo_th(v) - pomelo_bw(v);
	} else {
		restore_geom(v);
	}
	v->zoomed = on;
	pomelo_apply_geom(v);
	pomelo_shadow_refresh(v);
	pomelo_view_set_maximized(v, on);
	pomelo_xbridge_update(v);
	pomelo_ftl_update(v);
}

void pomelo_set_minimized(struct pomelo_view *v, int on)
{
	if (v->minimized == on) return;
	v->minimized = on;
	pomelo_ws_refresh(v);
	pomelo_view_set_minimized(v, on);
	pomelo_xbridge_update(v);
	pomelo_ftl_update(v);
	if (on && v->server->sel == v) pomelo_focus(v->server, NULL);
}

static void raise_view(struct pomelo_view *v)
{
	if (!v->frame_tree) return;
	wlr_scene_node_raise_to_top(&v->frame_tree->node);
	pomelo_view_stack(v, 1);
}

/* 跟 pomelo-wm 的 restack() 一樣：目前視窗、它的對話框、再來是面板（選單列、Dock、小柚，目前視窗
 * 全螢幕時除外），最後是選單／提示框／鎖定畫面這類 override-redirect 視窗，永遠在最上面。
 * 畫面上的順序跟 X 的堆疊順序一定要一起調：XWayland 是用 X 的堆疊順序判斷游標底下是哪個視窗，
 * 只調畫面的話，點在上層視窗的點擊會被送到 X 認為在上面、畫面上卻被蓋住的視窗
 * （實機上把系統設定拉到前面點，點擊卻跑到後面的終端機）。 */
void pomelo_restack(struct pomelo_server *server)
{
	struct pomelo_view *sel = server->sel, *v;
	if (sel && !sel->minimized) {
		raise_view(sel);
		wl_list_for_each(v, &server->views, link)
			if (v != sel && v->decorated && !v->minimized && pomelo_view_is_child_of(v, sel))
				raise_view(v);
	}
	if (!(sel && sel->fullscreen))
		wl_list_for_each(v, &server->views, link)
			if (v->dock) raise_view(v);
	/* 新 map 的視窗插在清單最前面，反著走才會讓最新的（例如子選單）在最上面 */
	wl_list_for_each_reverse(v, &server->views, link)
		if (!v->decorated && !v->dock && !v->desktop) raise_view(v);
	/* 桌布：畫面上壓在背景（素色＋漸層）正上方，X 那邊放到最底下（點在桌面空白處才會送給它） */
	struct wlr_scene_node *desk = &server->bg_tree->node;
	wl_list_for_each(v, &server->views, link)
		if (v->desktop && v->frame_tree) {
			wlr_scene_node_place_above(&v->frame_tree->node, &server->bg_tree->node);
			pomelo_view_stack(v, 0);
			desk = &v->frame_tree->node;
		}
	/* 原生的面板、通知（layer-shell）：background／bottom 壓在桌布上面，top／overlay 在視窗上面；
	 * X 的選單、提示框、鎖定畫面再拉到它們上面（overlay 也不能蓋過鎖定畫面） */
	pomelo_layers_restack(desk);
	/* 全螢幕中的視窗（例如播影片、遊戲）蓋過原生面板與 Dock；它的對話框跟著上去 */
	if (sel && sel->fullscreen && !sel->minimized && sel->frame_tree) {
		pomelo_layers_fullscreen_above(&sel->frame_tree->node);
		wl_list_for_each(v, &server->views, link)
			if (v != sel && v->decorated && !v->minimized && v->frame_tree && pomelo_view_is_child_of(v, sel))
				wlr_scene_node_place_above(&v->frame_tree->node, &sel->frame_tree->node);
	}
	pomelo_xbridge_stack(server);
	wl_list_for_each_reverse(v, &server->views, link)
		if (!v->decorated && !v->dock && !v->desktop && v->frame_tree) wlr_scene_node_raise_to_top(&v->frame_tree->node);
	pomelo_ws_stack_fix();   /* 桌面總覽、右鍵選單開著時留在最上層（面板之下） */
	pomelo_im_reposition();   /* 輸入法的選字列永遠在最上面 */
}

static void keyboard_enter(struct pomelo_server *server, struct pomelo_view *v)
{
	if (pomelo_locked()) return;   /* 鎖定中：鍵盤只給鎖定畫面（lock.c） */
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
	struct wlr_surface *s = pomelo_kbgrab_surface();   /* X 程式抓著鍵盤（鎖定畫面）：誰都拿不走 */
	if (!s) s = pomelo_layers_kb_surface();             /* 原生的啟動器、選區工具（layer-shell exclusive）也一樣 */
	if (!s && v) s = pomelo_view_surface(v);
	if (!s) return;
	wlr_seat_keyboard_notify_enter(server->seat, s,
		kb ? kb->keycodes : NULL, kb ? kb->num_keycodes : 0, kb ? &kb->modifiers : NULL);
}

/* 沒有一般視窗可以給焦點時，Wayland 的鍵盤焦點還是要放在某個 X 視窗上（桌布、面板、登入畫面…）：
 * 按鍵實際送給誰由 X 那邊的焦點決定，XWayland 只要有一個 surface 拿著鍵盤焦點就收得到按鍵；
 * 完全沒有的話連選單、啟動器、鎖定畫面抓鍵盤（XGrabKeyboard）都收不到。 */
void pomelo_keyboard_fallback(struct pomelo_server *server)
{
	if (pomelo_locked()) return;
	if (server->sel && pomelo_view_surface(server->sel)) { keyboard_enter(server, server->sel); return; }
	struct pomelo_view *v;
	wl_list_for_each(v, &server->views, link)
		if (v->frame_tree && pomelo_view_surface(v) && pomelo_ws_visible(v)) { keyboard_enter(server, v); return; }
	if (pomelo_layers_kb_surface()) { keyboard_enter(server, NULL); return; }   /* 原生啟動器之類拿著鍵盤 */
	if (!pomelo_kbgrab_surface()) wlr_seat_keyboard_clear_focus(server->seat);
}

void pomelo_focus(struct pomelo_server *server, struct pomelo_view *view)
{
	struct pomelo_view *old = server->sel;
	if (view && (view->minimized || !pomelo_ws_visible(view))) view = NULL;   /* 別的桌面的視窗不能拿焦點 */
	if (!view) view = pomelo_ws_pick();   /* 目前桌面上最近用過的（每個桌面各自記得上次的焦點） */
	server->sel = view;
	if (old && old != view && old->decorated) pomelo_deco_redraw(old);
	/* 舊的視窗要告訴它不是作用中了：原生視窗每個都要個別通知；X 換 X 由 xwm 自己把焦點移過去，
	 * 但 X 換到原生視窗時不說的話，xwm 以為焦點還在那個 X 視窗（_NET_ACTIVE_WINDOW 不變，面板顯示錯的程式名稱） */
	if (old && old != view && view && (old->xdg || !view->xsurface)) pomelo_view_activate(old, 0);
	if (view) {
		wl_list_remove(&view->link);
		wl_list_insert(&server->views, &view->link);
		pomelo_view_activate(view, 1);
		keyboard_enter(server, view);
		if (view->decorated) pomelo_deco_redraw(view);
	} else {
		if (old) pomelo_view_activate(old, 0);
		pomelo_keyboard_fallback(server);
	}
	pomelo_restack(server);
	pomelo_xbridge_focus(server);
	pomelo_ftl_focus(server);
}

void pomelo_activate_view(struct pomelo_view *v)
{
	if (v->minimized) pomelo_set_minimized(v, 0);
	if (v->decorated && !pomelo_ws_visible(v)) { pomelo_ws_goto(v->ws, v); return; }   /* 在別的桌面：切過去再給焦點 */
	pomelo_focus(v->server, v);
}

void pomelo_view_at(struct pomelo_server *server, double lx, double ly,
                     struct pomelo_view **view_out, struct wlr_surface **surface_out, double *sx, double *sy)
{
	*view_out = NULL;
	*surface_out = NULL;
	struct wlr_scene_node *node = wlr_scene_node_at(&server->scene->tree.node, lx, ly, sx, sy);
	if (!node) return;
	struct wlr_scene_tree *tree = node->parent;
	while (tree && !tree->node.data) tree = tree->node.parent;
	if (tree) *view_out = tree->node.data;
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
		struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(buffer);
		if (scene_surface) *surface_out = scene_surface->surface;
		else pomelo_strip_surface_at(*view_out, node, lx, ly, surface_out, sx, sy);   /* 下方圓角的細條 */
	}
}

/* ------------------------------------------------------------------ */
/* 動作：config.h 的 Key[] 表直接呼叫這些                              */
/* ------------------------------------------------------------------ */

void pomelo_spawn(const Arg *a)
{
	const char *cmd = (a && a->s) ? a->s : terminal;
	if (geteuid() == 0) { pomelo_x_spawn(S, cmd); return; }   /* 不用 root 執行，交給面板，見 xwayland.c */
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		signal(SIGCHLD, SIG_DFL);
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
}

static void close_view(struct pomelo_view *v)
{
	pomelo_view_close(v);
}

void pomelo_killclient(const Arg *a) { (void)a; if (S->sel) close_view(S->sel); }
void pomelo_minimize(const Arg *a)   { (void)a; if (S->sel) pomelo_set_minimized(S->sel, 1); }
void pomelo_zoom(const Arg *a)       { (void)a; if (S->sel) pomelo_set_zoom(S->sel, !S->sel->zoomed); }
void pomelo_unzoom(const Arg *a)     { (void)a; if (S->sel) pomelo_set_zoom(S->sel, 0); }
void pomelo_togglefs(const Arg *a)   { (void)a; if (S->sel) pomelo_set_fullscreen(S->sel, !S->sel->fullscreen); }

void pomelo_tile(const Arg *a)
{
	struct pomelo_view *v = S->sel;
	if (!v || v->fullscreen) return;
	if (!v->zoomed) save_geom(v);
	v->zoomed = 1;
	Rect r = pomelo_workarea(S, mon_of(v));
	int half = r.w / 2;
	v->x = a->i < 0 ? r.x : r.x + half;
	v->y = r.y;
	v->w = (a->i < 0 ? half : r.w - half) - 2 * pomelo_bw(v);
	v->h = r.h - pomelo_th(v) - pomelo_bw(v);
	pomelo_apply_geom(v);
	pomelo_shadow_refresh(v);
}

void pomelo_cycle(const Arg *a)
{
	(void)a;
	struct pomelo_view *c;
	int all = pomelo_ws_alt_tab_all();   /* 設定：Alt+Tab 也列別的桌面的視窗 */
	wl_list_for_each(c, &S->views, link)
		if (c->decorated && !c->minimized && c != S->sel && (all || pomelo_ws_visible(c))) { pomelo_activate_view(c); return; }
}

void pomelo_restart(const Arg *a)
{
	(void)a;
	/* pomelo-dm 底下（root）重新啟動會把 XWayland 連同整個工作階段一起關掉，不做；
	 * 選單的「重新啟動 Pomelo」在這裡是重開面板（面板自己處理） */
	if (geteuid() == 0) return;
	S->do_restart = 1;
	S->running = 0;
	wl_display_terminate(S->wl_display);
}
void pomelo_quit(const Arg *a)    { (void)a; S->running = 0; wl_display_terminate(S->wl_display); }

void pomelo_manage_init(struct pomelo_server *server)
{
	S = server;
	wl_list_init(&server->docks);
	wl_list_init(&server->views);   /* pomelo_sync_mons 一開始就會走過視窗清單 */
	server->running = 1;
}
