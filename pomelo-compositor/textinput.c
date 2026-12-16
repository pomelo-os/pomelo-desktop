/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 原生 Wayland 程式的輸入法：程式那邊是 text-input-v3（GTK3／GTK4、Firefox、Qt6），輸入法那邊是
 * input-method-v2（pomelo-input、fcitx5），compositor 在中間轉接（做法跟 sway 一樣）：
 *   - 鍵盤焦點換到哪個 surface，就對那個程式的 text-input 送 enter（別的送 leave）；
 *   - 程式啟用文字輸入（點進輸入框）→ 通知輸入法 activate，之後游標位置、前後文字一有變就轉過去；
 *   - 輸入法送回的字（組字中的 preedit、打好的 commit、刪字）→ 轉給程式；
 *   - 輸入法抓鍵盤（keyboard grab）時，實體鍵盤的按鍵先給它，它不要的再用自己的虛擬鍵盤送回來
 *     （那個虛擬鍵盤的按鍵不能再轉給它，不然會繞圈）；X 程式搶著鍵盤時（鎖定畫面）不轉；
 *   - 選字列是輸入法的 popup surface，擺在程式的文字游標下面（放不下就放上面），永遠在最上層。
 * X 程式（XWayland）照舊走 XIM，跟這裡無關。 */
#include <stdlib.h>
#include "pomelo-compositor.h"
#include <wlr/types/wlr_text_input_v3.h>
#include <wlr/types/wlr_input_method_v2.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>

struct ti {
	struct wl_list link;
	struct wlr_text_input_v3 *wlr;
	struct wl_listener enable, commit, disable, destroy;
};

struct popup {
	struct wl_list link;
	struct wlr_input_popup_surface_v2 *wlr;
	struct wlr_scene_tree *tree;
	struct wl_listener map, unmap, commit, destroy;
};

static struct pomelo_server *S_;
static struct wlr_text_input_manager_v3 *ti_mgr;
static struct wlr_input_method_manager_v2 *im_mgr;
static struct wlr_input_method_v2 *im;
static struct wlr_input_method_keyboard_grab_v2 *grab;
static struct wl_list tis, popups;
static struct wlr_scene_tree *layer;      /* 選字列放這裡，畫面最上層 */
static struct wl_listener new_ti_l, new_im_l, im_commit_l, im_grab_l, im_popup_l, im_destroy_l, grab_destroy_l, focus_l;

/* 目前有焦點、而且啟用了文字輸入的那一個 */
static struct ti *focused_ti(void)
{
	struct ti *t;
	wl_list_for_each(t, &tis, link)
		if (t->wlr->focused_surface && t->wlr->current_enabled) return t;
	return NULL;
}

static void send_state(struct wlr_text_input_v3 *w)
{
	if (!im) return;
	if (w->active_features & WLR_TEXT_INPUT_V3_FEATURE_SURROUNDING_TEXT)
		wlr_input_method_v2_send_surrounding_text(im, w->current.surrounding.text ? w->current.surrounding.text : "",
		                                          w->current.surrounding.cursor, w->current.surrounding.anchor);
	wlr_input_method_v2_send_text_change_cause(im, w->current.text_change_cause);
	if (w->active_features & WLR_TEXT_INPUT_V3_FEATURE_CONTENT_TYPE)
		wlr_input_method_v2_send_content_type(im, w->current.content_type.hint, w->current.content_type.purpose);
	wlr_input_method_v2_send_done(im);
}

/* 文字游標在畫面上的位置（surface 是程式的主視窗；找不到就用滑鼠位置） */
static int cursor_box(struct ti *t, struct wlr_box *out)
{
	struct pomelo_view *v;
	wl_list_for_each(v, &S_->views, link) {
		if (!v->content_tree || pomelo_view_surface(v) != t->wlr->focused_surface) continue;
		int lx, ly;
		wlr_scene_node_coords(&v->content_tree->node, &lx, &ly);
		struct wlr_box r = t->wlr->current.cursor_rectangle;
		if (!(t->wlr->active_features & WLR_TEXT_INPUT_V3_FEATURE_CURSOR_RECTANGLE) || (r.width <= 0 && r.height <= 0 && !r.x && !r.y)) {
			r.x = 8; r.y = v->h - 40; r.width = 1; r.height = 20;   /* 程式沒說：放在視窗左下 */
		}
		*out = (struct wlr_box){ lx + r.x, ly + r.y, r.width, r.height };
		return 1;
	}
	*out = (struct wlr_box){ (int)S_->cursor->x, (int)S_->cursor->y, 1, 20 };
	return 0;
}

static void place_popup(struct popup *p)
{
	struct ti *t = focused_ti();
	struct wlr_surface *s = p->wlr->surface;
	if (!t || !s->mapped) { wlr_scene_node_set_enabled(&p->tree->node, 0); return; }
	struct wlr_box c;
	cursor_box(t, &c);
	int w = s->current.width, h = s->current.height;
	Rect m = S_->mons[pomelo_mon_at(S_, c.x, c.y)];
	int x = c.x, y = c.y + c.height + 4;
	if (y + h > m.y + m.h) y = c.y - h - 4;        /* 下面放不下：放到游標上面 */
	if (x + w > m.x + m.w) x = m.x + m.w - w;
	if (x < m.x) x = m.x;
	if (y < m.y) y = m.y;
	wlr_scene_node_set_position(&p->tree->node, x, y);
	wlr_scene_node_set_enabled(&p->tree->node, 1);
	wlr_scene_node_raise_to_top(&layer->node);
	struct wlr_box rel = { c.x - x, c.y - y, c.width, c.height };
	wlr_input_popup_surface_v2_send_text_input_rectangle(p->wlr, &rel);
}

static void place_popups(void)
{
	struct popup *p;
	wl_list_for_each(p, &popups, link) place_popup(p);
}

/* ---- text-input（程式那邊） ---- */

static void ti_enable(struct wl_listener *l, void *data)
{
	(void)data;
	struct ti *t = wl_container_of(l, t, enable);
	if (!im) return;
	wlr_input_method_v2_send_activate(im);
	send_state(t->wlr);
}

static void ti_commit(struct wl_listener *l, void *data)
{
	(void)data;
	struct ti *t = wl_container_of(l, t, commit);
	if (!t->wlr->current_enabled || !im) return;
	send_state(t->wlr);
	place_popups();
}

static void deactivate(void)
{
	if (!im) return;
	wlr_input_method_v2_send_deactivate(im);
	wlr_input_method_v2_send_done(im);
}

static void ti_disable(struct wl_listener *l, void *data)
{
	(void)l; (void)data;
	if (!focused_ti()) deactivate();
}

static void ti_destroy(struct wl_listener *l, void *data)
{
	(void)data;
	struct ti *t = wl_container_of(l, t, destroy);
	int was = t->wlr->focused_surface && t->wlr->current_enabled;
	wl_list_remove(&t->link);
	wl_list_remove(&t->enable.link);
	wl_list_remove(&t->commit.link);
	wl_list_remove(&t->disable.link);
	wl_list_remove(&t->destroy.link);
	free(t);
	if (was) deactivate();
}

static void ti_set_focus(struct ti *t, struct wlr_surface *s)
{
	if (t->wlr->focused_surface == s) return;
	if (t->wlr->focused_surface) {
		int was = t->wlr->current_enabled;
		wlr_text_input_v3_send_leave(t->wlr);
		if (was) deactivate();
	}
	if (s && wl_resource_get_client(t->wlr->resource) == wl_resource_get_client(s->resource))
		wlr_text_input_v3_send_enter(t->wlr, s);
}

static void new_ti(struct wl_listener *l, void *data)
{
	(void)l;
	struct wlr_text_input_v3 *w = data;
	struct ti *t = calloc(1, sizeof *t);
	if (!t) return;
	t->wlr = w;
	t->enable.notify = ti_enable;   wl_signal_add(&w->events.enable, &t->enable);
	t->commit.notify = ti_commit;   wl_signal_add(&w->events.commit, &t->commit);
	t->disable.notify = ti_disable; wl_signal_add(&w->events.disable, &t->disable);
	t->destroy.notify = ti_destroy; wl_signal_add(&w->events.destroy, &t->destroy);
	wl_list_insert(&tis, &t->link);
	ti_set_focus(t, S_->seat->keyboard_state.focused_surface);   /* 程式拿到焦點後才建 text-input 的情況 */
}

static void focus_change(struct wl_listener *l, void *data)
{
	(void)l;
	struct wlr_seat_keyboard_focus_change_event *e = data;
	struct ti *t;
	wl_list_for_each(t, &tis, link) ti_set_focus(t, e->new_surface);
}

/* ---- input-method（輸入法那邊） ---- */

static void im_commit(struct wl_listener *l, void *data)
{
	(void)l; (void)data;
	struct ti *t = focused_ti();
	if (!t || !im) return;
	struct wlr_input_method_v2_state *st = &im->current;
	if (st->preedit.text)
		wlr_text_input_v3_send_preedit_string(t->wlr, st->preedit.text, st->preedit.cursor_begin, st->preedit.cursor_end);
	if (st->commit_text) wlr_text_input_v3_send_commit_string(t->wlr, st->commit_text);
	if (st->delete.before_length || st->delete.after_length)
		wlr_text_input_v3_send_delete_surrounding_text(t->wlr, st->delete.before_length, st->delete.after_length);
	wlr_text_input_v3_send_done(t->wlr);
}

/* 這個鍵盤是不是輸入法自己的虛擬鍵盤（它不要的按鍵從這裡送回來） */
static int from_im(struct wlr_keyboard *kb)
{
	struct wlr_virtual_keyboard_v1 *vk = wlr_input_device_get_virtual_keyboard(&kb->base);
	return vk && im && wl_resource_get_client(vk->resource) == wl_resource_get_client(im->resource);
}

static void grab_destroy(struct wl_listener *l, void *data)
{
	(void)l; (void)data;
	wl_list_remove(&grab_destroy_l.link);
	grab = NULL;
	/* 程式那邊的修飾鍵狀態要重新同步（抓取期間可能按著 Shift 放開了） */
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(S_->seat);
	if (kb) wlr_seat_keyboard_notify_modifiers(S_->seat, &kb->modifiers);
}

static void im_grab(struct wl_listener *l, void *data)
{
	(void)l;
	grab = data;
	grab_destroy_l.notify = grab_destroy;
	wl_signal_add(&grab->events.destroy, &grab_destroy_l);
	/* 先給一個有配置的鍵盤，輸入法才知道 keymap：seat 現在的鍵盤（不能是輸入法自己的虛擬鍵盤），
	 * 不然找一個實體鍵盤；都沒有就等第一個按鍵時再給 */
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(S_->seat);
	if (!kb || !kb->keymap || from_im(kb)) {
		kb = NULL;
		struct pomelo_keyboard *k;
		wl_list_for_each(k, &S_->keyboards, link)
			if (k->wlr_keyboard->keymap && !from_im(k->wlr_keyboard)) { kb = k->wlr_keyboard; break; }
	}
	if (kb) wlr_input_method_keyboard_grab_v2_set_keyboard(grab, kb);
}

static void popup_map(struct wl_listener *l, void *data) { (void)data; struct popup *p = wl_container_of(l, p, map); place_popup(p); }
static void popup_unmap(struct wl_listener *l, void *data) { (void)data; struct popup *p = wl_container_of(l, p, unmap); wlr_scene_node_set_enabled(&p->tree->node, 0); }
static void popup_commit(struct wl_listener *l, void *data) { (void)data; struct popup *p = wl_container_of(l, p, commit); if (p->wlr->surface->mapped) place_popup(p); }

static void popup_destroy(struct wl_listener *l, void *data)
{
	(void)data;
	struct popup *p = wl_container_of(l, p, destroy);
	wl_list_remove(&p->link);
	wl_list_remove(&p->map.link);
	wl_list_remove(&p->unmap.link);
	wl_list_remove(&p->commit.link);
	wl_list_remove(&p->destroy.link);
	wlr_scene_node_destroy(&p->tree->node);
	free(p);
}

static void im_popup(struct wl_listener *l, void *data)
{
	(void)l;
	struct wlr_input_popup_surface_v2 *w = data;
	struct popup *p = calloc(1, sizeof *p);
	if (!p) return;
	p->wlr = w;
	p->tree = wlr_scene_tree_create(layer);
	wlr_scene_subsurface_tree_create(p->tree, w->surface);
	wlr_scene_node_set_enabled(&p->tree->node, 0);
	p->map.notify = popup_map;       wl_signal_add(&w->surface->events.map, &p->map);
	p->unmap.notify = popup_unmap;   wl_signal_add(&w->surface->events.unmap, &p->unmap);
	p->commit.notify = popup_commit; wl_signal_add(&w->surface->events.commit, &p->commit);
	p->destroy.notify = popup_destroy; wl_signal_add(&w->events.destroy, &p->destroy);
	wl_list_insert(&popups, &p->link);
	if (w->surface->mapped) place_popup(p);
}

static void im_destroy(struct wl_listener *l, void *data)
{
	(void)l; (void)data;
	wl_list_remove(&im_commit_l.link);
	wl_list_remove(&im_grab_l.link);
	wl_list_remove(&im_popup_l.link);
	wl_list_remove(&im_destroy_l.link);
	im = NULL;
	/* 輸入法結束了：程式那邊組到一半的字清掉 */
	struct ti *t = focused_ti();
	if (t) { wlr_text_input_v3_send_preedit_string(t->wlr, "", 0, 0); wlr_text_input_v3_send_done(t->wlr); }
}

static void new_im(struct wl_listener *l, void *data)
{
	(void)l;
	struct wlr_input_method_v2 *w = data;
	if (im) { wlr_input_method_v2_send_unavailable(w); return; }   /* 同時只能有一個輸入法 */
	im = w;
	im_commit_l.notify = im_commit;   wl_signal_add(&w->events.commit, &im_commit_l);
	im_grab_l.notify = im_grab;       wl_signal_add(&w->events.grab_keyboard, &im_grab_l);
	im_popup_l.notify = im_popup;     wl_signal_add(&w->events.new_popup_surface, &im_popup_l);
	im_destroy_l.notify = im_destroy; wl_signal_add(&w->events.destroy, &im_destroy_l);
	struct ti *t = focused_ti();   /* 輸入法比程式晚啟動（或重新啟動）：已經在打字的輸入框直接接上 */
	if (t) { wlr_input_method_v2_send_activate(im); send_state(t->wlr); }
}

static int routed(struct wlr_keyboard *kb)
{
	return grab && !from_im(kb) && !pomelo_kbgrab_surface() && focused_ti();
}

/* seat.c 的按鍵：回傳 1 = 交給輸入法了 */
int pomelo_im_key(struct wlr_keyboard *kb, struct wlr_keyboard_key_event *ev)
{
	if (!routed(kb)) return 0;
	wlr_input_method_keyboard_grab_v2_set_keyboard(grab, kb);
	wlr_input_method_keyboard_grab_v2_send_key(grab, ev->time_msec, ev->keycode, ev->state);
	return 1;
}

int pomelo_im_modifiers(struct wlr_keyboard *kb)
{
	if (!routed(kb)) return 0;
	wlr_input_method_keyboard_grab_v2_set_keyboard(grab, kb);
	wlr_input_method_keyboard_grab_v2_send_modifiers(grab, &kb->modifiers);
	return 1;
}

/* 視窗移動、縮放後選字列跟著走 */
void pomelo_im_reposition(void) { if (!wl_list_empty(&popups)) place_popups(); }

void pomelo_textinput_init(struct pomelo_server *server)
{
	S_ = server;
	wl_list_init(&tis);
	wl_list_init(&popups);
	layer = wlr_scene_tree_create(&server->scene->tree);
	ti_mgr = wlr_text_input_manager_v3_create(server->wl_display);
	im_mgr = wlr_input_method_manager_v2_create(server->wl_display);
	pomelo_privileged(im_mgr->global);
	new_ti_l.notify = new_ti;
	wl_signal_add(&ti_mgr->events.text_input, &new_ti_l);
	new_im_l.notify = new_im;
	wl_signal_add(&im_mgr->events.input_method, &new_im_l);
	focus_l.notify = focus_change;
	wl_signal_add(&server->seat->keyboard_state.events.focus_change, &focus_l);
}

void pomelo_textinput_finish(void)
{
	struct wl_listener *ls[] = { &new_ti_l, &new_im_l, &focus_l };
	for (unsigned i = 0; i < sizeof ls / sizeof ls[0]; i++) if (ls[i]->link.next) wl_list_remove(&ls[i]->link);
}
