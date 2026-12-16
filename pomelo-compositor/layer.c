/* SPDX-License-Identifier: GPL-3.0-or-later */
/* layer-shell：面板、桌布、通知、啟動器、選區工具這類「不是一般視窗」的原生 Wayland 程式（0.40）。
 * Pomelo 自己的面板與 Dock 還是 X 程式（階段 3 才改），但第三方的工具（例如 swaybg、mako、fuzzel、slurp，
 * 以及螢幕分享選範圍時用的選擇器）都用這個協定；以前只立了 global 沒有實作，它們連上來會「開了卻看不到」。
 *
 * 四層由下往上：background、bottom（都在一般視窗下面）、top、overlay（在視窗上面）。X 的選單、提示框、
 * 鎖定畫面這些 override-redirect 視窗一樣永遠在最上面，overlay 也蓋不過鎖定畫面。
 * 要保留空間的（exclusive zone，例如面板）會從工作區扣掉，最大化、擺放新視窗都會避開。
 * 要鍵盤的：exclusive 一出現就拿走鍵盤直到關掉（啟動器、選區工具）；on_demand 點到才給。 */
#include <stdlib.h>
#include "pomelo-compositor.h"

struct layer {
	struct wl_list link;
	struct wlr_layer_surface_v1 *wlr;
	struct wlr_scene_layer_surface_v1 *scene;
	struct wl_listener map, unmap, commit, destroy, new_popup, output_destroy;
};

static struct pomelo_server *S_;
static struct wl_list layers;
static struct wlr_scene_tree *trees[4];   /* ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND … OVERLAY */
static struct wlr_layer_surface_v1 *kb_owner;   /* exclusive 鍵盤的 layer surface */
static Rect usable[MAXMONS];             /* 每個螢幕扣掉保留空間後的範圍（w = 0：沒有任何保留） */
static struct wl_listener new_surface_l;

static int mon_of_output(struct wlr_output *o, struct wlr_box *box)
{
	wlr_output_layout_get_box(S_->output_layout, o, box);
	for (int i = 0; i < S_->nmons; i++)
		if (S_->mons[i].x == box->x && S_->mons[i].y == box->y) return i;
	return -1;
}

/* 一個螢幕上的 layer surface 照順序排好：overlay 先（它的保留空間最優先），background 最後 */
static void arrange_output(struct wlr_output *o)
{
	struct wlr_box full, usable_box;
	int mon = mon_of_output(o, &full);
	if (full.width <= 0) return;
	usable_box = full;
	for (int l = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; l >= ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND; l--) {
		struct layer *ly;
		wl_list_for_each(ly, &layers, link) {
			if (ly->wlr->output != o || (int)ly->wlr->current.layer != l || !ly->wlr->initialized) continue;
			wlr_scene_layer_surface_v1_configure(ly->scene, &full, &usable_box);
		}
	}
	if (mon >= 0) {
		int same = usable_box.x == full.x && usable_box.y == full.y && usable_box.width == full.width && usable_box.height == full.height;
		usable[mon] = same ? (Rect){ 0 } : (Rect){ usable_box.x, usable_box.y, usable_box.width, usable_box.height };
	}
}

void pomelo_layers_arrange(void)
{
	if (!S_) return;
	struct pomelo_output *o;
	wl_list_for_each(o, &S_->outputs, link) arrange_output(o->wlr_output);
}

/* 工作區再扣掉 layer surface 保留的空間（manage.c 的 pomelo_workarea 呼叫） */
Rect pomelo_layers_usable(int mon, Rect r)
{
	if (mon < 0 || mon >= MAXMONS || usable[mon].w <= 0) return r;
	Rect u = usable[mon];
	int x1 = r.x > u.x ? r.x : u.x, y1 = r.y > u.y ? r.y : u.y;
	int x2 = r.x + r.w < u.x + u.w ? r.x + r.w : u.x + u.w, y2 = r.y + r.h < u.y + u.h ? r.y + r.h : u.y + u.h;
	if (x2 - x1 < 100 || y2 - y1 < 100) return r;
	return (Rect){ x1, y1, x2 - x1, y2 - y1 };
}

/* 堆疊：background、bottom 放在桌布正上方，top、overlay 拉到最上面（pomelo_restack 之後再把 X 的選單、
 * 鎖定畫面拉到它們上面） */
void pomelo_layers_restack(struct wlr_scene_node *above)
{
	if (!trees[0]) return;
	wlr_scene_node_place_above(&trees[0]->node, above);
	wlr_scene_node_place_above(&trees[1]->node, &trees[0]->node);
	wlr_scene_node_raise_to_top(&trees[2]->node);
	wlr_scene_node_raise_to_top(&trees[3]->node);
}

/* 桌面總覽：面板、Dock、通知（top、overlay 層）要留在總覽上面 */
void pomelo_layers_raise_top(void)
{
	if (!trees[2]) return;
	wlr_scene_node_raise_to_top(&trees[2]->node);
	wlr_scene_node_raise_to_top(&trees[3]->node);
}

/* 全螢幕的視窗要壓過 top 層（面板、Dock），但還是在 overlay 層（鎖定畫面、通知）下面 */
void pomelo_layers_fullscreen_above(struct wlr_scene_node *n)
{
	if (!trees[2] || !n) return;
	wlr_scene_node_place_above(n, &trees[2]->node);
}

static void give_keyboard(struct wlr_surface *s)
{
	if (pomelo_locked()) return;   /* 鎖定中：鍵盤只給鎖定畫面 */
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(S_->seat);
	wlr_seat_keyboard_notify_enter(S_->seat, s, kb ? kb->keycodes : NULL, kb ? kb->num_keycodes : 0, kb ? &kb->modifiers : NULL);
}

/* exclusive 鍵盤的 layer surface 正拿著鍵盤：一般視窗換焦點時不要搶（manage.c） */
struct wlr_surface *pomelo_layers_kb_surface(void)
{
	return kb_owner && kb_owner->surface->mapped ? kb_owner->surface : NULL;
}

/* 點到 on_demand 的 layer surface：給它鍵盤（seat.c） */
void pomelo_layers_click(struct wlr_surface *s)
{
	if (!s) return;
	struct wlr_surface *root = wlr_surface_get_root_surface(s);
	struct wlr_layer_surface_v1 *l = wlr_layer_surface_v1_try_from_wlr_surface(root);
	if (l && l->current.keyboard_interactive != ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) give_keyboard(root);
}

static void update_keyboard(struct layer *ly)
{
	struct wlr_layer_surface_v1 *l = ly->wlr;
	int wants = l->surface->mapped && l->current.keyboard_interactive == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE &&
	            l->current.layer >= ZWLR_LAYER_SHELL_V1_LAYER_TOP;
	if (wants && !pomelo_kbgrab_surface()) {   /* X 程式抓著鍵盤（鎖定畫面）時不給 */
		kb_owner = l;
		give_keyboard(l->surface);
	} else if (kb_owner == l && !wants) {
		kb_owner = NULL;
		pomelo_keyboard_fallback(S_);
	}
}

static void layer_commit(struct wl_listener *li, void *data)
{
	(void)data;
	struct layer *ly = wl_container_of(li, ly, commit);
	struct wlr_layer_surface_v1 *l = ly->wlr;
	if (!l->output) return;
	/* 換了層：搬到對應的樹 */
	struct wlr_scene_tree *want = trees[l->current.layer];
	if (ly->scene->tree->node.parent != want) wlr_scene_node_reparent(&ly->scene->tree->node, want);
	if (l->initial_commit || l->current.committed) {
		arrange_output(l->output);
		update_keyboard(ly);
	}
}

static void layer_map(struct wl_listener *li, void *data)
{
	(void)data;
	struct layer *ly = wl_container_of(li, ly, map);
	if (ly->wlr->output) arrange_output(ly->wlr->output);
	update_keyboard(ly);
	/* on_demand 的 layer 視窗（小柚的對話泡泡）：一出現就給鍵盤，之後點別的視窗焦點照常移走 */
	if (ly->wlr->current.keyboard_interactive == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND &&
	    ly->wlr->current.layer >= ZWLR_LAYER_SHELL_V1_LAYER_TOP && !pomelo_kbgrab_surface() && !kb_owner)
		give_keyboard(ly->wlr->surface);
	pomelo_restack(S_);
	pomelo_cursor_refresh(S_);
}

static void layer_unmap(struct wl_listener *li, void *data)
{
	(void)data;
	struct layer *ly = wl_container_of(li, ly, unmap);
	if (ly->wlr->output) arrange_output(ly->wlr->output);
	if (kb_owner == ly->wlr) { kb_owner = NULL; pomelo_keyboard_fallback(S_); }
	pomelo_cursor_refresh(S_);
}

static void layer_destroy(struct wl_listener *li, void *data)
{
	(void)data;
	struct layer *ly = wl_container_of(li, ly, destroy);
	if (kb_owner == ly->wlr) { kb_owner = NULL; pomelo_keyboard_fallback(S_); }
	struct wlr_output *o = ly->wlr->output;
	wl_list_remove(&ly->link);
	wl_list_remove(&ly->map.link);
	wl_list_remove(&ly->unmap.link);
	wl_list_remove(&ly->commit.link);
	wl_list_remove(&ly->destroy.link);
	wl_list_remove(&ly->new_popup.link);
	free(ly);   /* 場景節點由 wlr_scene_layer_surface_v1 自己跟著 surface 拆掉 */
	if (o) arrange_output(o);
}

/* 面板上的選單（xdg_popup）：掛在 layer surface 的樹底下，超出螢幕時請程式自己挪進來 */
static void layer_new_popup(struct wl_listener *li, void *data)
{
	struct layer *ly = wl_container_of(li, ly, new_popup);
	struct wlr_xdg_popup *popup = data;
	struct wlr_scene_tree *t = wlr_scene_xdg_surface_create(ly->scene->tree, popup->base);
	if (!t) return;
	popup->base->data = t;   /* 子選單（xdg.c 的 new_popup）照這個找父節點 */
	pomelo_popup_track(popup);
	if (!ly->wlr->output) return;
	struct wlr_box ob;
	wlr_output_layout_get_box(S_->output_layout, ly->wlr->output, &ob);
	int lx, ly_;
	wlr_scene_node_coords(&ly->scene->tree->node, &lx, &ly_);
	struct wlr_box box = { ob.x - lx, ob.y - ly_, ob.width, ob.height };
	wlr_xdg_popup_unconstrain_from_box(popup, &box);
}

static void new_surface(struct wl_listener *li, void *data)
{
	(void)li;
	struct wlr_layer_surface_v1 *l = data;
	if (!l->output) {   /* 程式沒指定螢幕：放在游標所在的螢幕 */
		struct wlr_output *o = wlr_output_layout_output_at(S_->output_layout, S_->cursor->x, S_->cursor->y);
		if (!o && !wl_list_empty(&S_->outputs)) {
			struct pomelo_output *po = wl_container_of(S_->outputs.next, po, link);
			o = po->wlr_output;
		}
		if (!o) { wlr_layer_surface_v1_destroy(l); return; }
		l->output = o;
	}
	struct layer *ly = calloc(1, sizeof *ly);
	if (!ly) { wlr_layer_surface_v1_destroy(l); return; }
	ly->wlr = l;
	ly->scene = wlr_scene_layer_surface_v1_create(trees[l->pending.layer], l);
	l->data = ly;
	ly->map.notify = layer_map;           wl_signal_add(&l->surface->events.map, &ly->map);
	ly->unmap.notify = layer_unmap;       wl_signal_add(&l->surface->events.unmap, &ly->unmap);
	ly->commit.notify = layer_commit;     wl_signal_add(&l->surface->events.commit, &ly->commit);
	ly->destroy.notify = layer_destroy;   wl_signal_add(&l->events.destroy, &ly->destroy);
	ly->new_popup.notify = layer_new_popup; wl_signal_add(&l->events.new_popup, &ly->new_popup);
	wl_list_insert(&layers, &ly->link);
}

/* 螢幕拔掉：上面的 layer surface 都關掉（程式會自己重開到別的螢幕） */
void pomelo_layers_output_gone(struct wlr_output *o)
{
	struct layer *ly, *tmp;
	wl_list_for_each_safe(ly, tmp, &layers, link)
		if (ly->wlr->output == o) { ly->wlr->output = NULL; wlr_layer_surface_v1_destroy(ly->wlr); }
}

void pomelo_layers_init(struct pomelo_server *server)
{
	S_ = server;
	wl_list_init(&layers);
	for (int i = 0; i < 4; i++) trees[i] = wlr_scene_tree_create(&server->scene->tree);
	struct wlr_layer_shell_v1 *shell = wlr_layer_shell_v1_create(server->wl_display, 4);
	pomelo_privileged(shell->global);
	new_surface_l.notify = new_surface;
	wl_signal_add(&shell->events.new_surface, &new_surface_l);
	pomelo_layers_restack(&server->bg_tree->node);
}

/* 結束前拆掉掛在全域物件上的監聽器（wlroots 在 wl_display_destroy 時會檢查） */
void pomelo_layers_finish(void) { wl_list_remove(&new_surface_l.link); }
