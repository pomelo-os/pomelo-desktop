/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lock.c — 螢幕鎖定（ext-session-lock-v1）：由 compositor 保證鎖住
 *
 * 鎖定程式（pomelo-lock）要求鎖定時，先用不透明的底色蓋住每個螢幕，再回答「鎖好了」。之後：
 *  - 鍵盤、滑鼠只給鎖定畫面：直接送（wlr_seat_keyboard_send_key 這類，不經過一般的焦點、grab），
 *    快捷鍵只留不帶修飾鍵的音量鍵，不經過輸入法（密碼不能被輸入法看到）；
 *  - 其他地方要把鍵盤焦點給別的視窗一律不動（manage.c、layer.c、kbgrab.c、xwayland.c 都先問 pomelo_locked()）；
 *  - 每一格畫面送出前把鎖定畫面拉回最上層，中間有誰被拉到最上面也蓋不過它。
 * 只有鎖定程式說「解鎖」才解開。它當掉或斷線時畫面維持蓋住，自動重開 pomelo-lock（一分鐘最多五次，
 * 超過就一分鐘後再試；這段時間按任何鍵也會馬上重開，最多三秒一次）。
 * 同一時間只接受一個鎖定程式。鎖定期間在 XWayland 的根視窗寫 _POMELO_LOCKED（值是鎖定程式的 PID），
 * 還是 X 程式的通知、電源、小柚看這個暫停。這個協定只給沒在沙箱裡的程式（不然可以假裝鎖定畫面騙密碼）。 */
#include "pomelo-compositor.h"
#include <wlr/types/wlr_session_lock_v1.h>
#include <string.h>
#include <time.h>

struct lsurf {
	struct wl_list link;
	struct wlr_session_lock_surface_v1 *ls;
	struct wlr_scene_tree *tree;
	struct wl_listener map, destroy;
};

static struct pomelo_server *S;
static struct wlr_session_lock_manager_v1 *mgr;
static struct wlr_session_lock_v1 *cur;       /* 目前的鎖定程式（NULL：沒有；鎖定程式當掉時畫面仍然鎖著） */
static int locked;
static struct wlr_scene_tree *tree;           /* 最上層：每個螢幕的底色＋鎖定畫面 */
static struct wlr_scene_rect *blank[MAXMONS];
static struct wl_list surfaces;               /* struct lsurf */
static struct wl_listener l_new_lock, l_new_surface, l_unlock, l_destroy;
static long long spawned[5];                  /* 最近幾次自動重開鎖定程式的時間 */
static long long key_spawned;                 /* 沒有鎖定程式時按鍵重開的時間 */
static struct wl_event_source *retry;         /* 重開太多次之後：一分鐘後再試 */

int pomelo_locked(void) { return locked; }

void pomelo_lock_raise(void)
{
	if (tree) wlr_scene_node_raise_to_top(&tree->node);
}

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* 每個螢幕蓋一塊不透明的底色（鎖定畫面還沒畫好、或鎖定程式不見了的時候，看不到桌面） */
static void cover(void)
{
	for (int i = 0; i < MAXMONS; i++)
		if (blank[i]) { wlr_scene_node_destroy(&blank[i]->node); blank[i] = NULL; }
	if (!tree) return;
	static const float bg[4] = { 0.08f, 0.08f, 0.10f, 1.0f };
	for (int i = 0; i < S->nmons && i < MAXMONS; i++) {
		Rect m = S->mons[i];
		blank[i] = wlr_scene_rect_create(tree, m.w, m.h, bg);
		wlr_scene_node_set_position(&blank[i]->node, m.x, m.y);
		wlr_scene_node_lower_to_bottom(&blank[i]->node);
	}
}

/* 鍵盤給游標所在螢幕的鎖定畫面（沒有的話給第一個畫好的） */
static struct wlr_surface *kb_target(void)
{
	struct wlr_output *o = wlr_output_layout_output_at(S->output_layout, S->cursor->x, S->cursor->y);
	struct lsurf *l, *first = NULL;
	wl_list_for_each(l, &surfaces, link) {
		if (!l->ls->surface->mapped) continue;
		if (!first) first = l;
		if (l->ls->output == o) return l->ls->surface;
	}
	return first ? first->ls->surface : NULL;
}

/* force：換了鍵盤（例如剛插上）時，焦點本來就在鎖定畫面也要重新 enter 一次——程式在沒有鍵盤時拿的 wl_keyboard
 * 收不到 enter（wlroots 只在 seat 已經有鍵盤時補送），沒收到 enter 的程式會把按鍵丟掉，密碼就打不進去 */
static void focus_lock(int force)
{
	struct wlr_surface *s = kb_target();
	if (!s) { if (S->seat->keyboard_state.focused_surface) wlr_seat_keyboard_clear_focus(S->seat); return; }
	if (S->seat->keyboard_state.focused_surface == s) {
		if (!force) return;
		wlr_seat_keyboard_clear_focus(S->seat);
	}
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(S->seat);
	wlr_seat_keyboard_enter(S->seat, s, kb ? kb->keycodes : NULL, kb ? kb->num_keycodes : 0, kb ? &kb->modifiers : NULL);
}

void pomelo_lock_key(struct wlr_keyboard *kb, struct wlr_keyboard_key_event *e)
{
	/* 鎖定程式不見了、畫面只剩底色：按任何鍵就重開它（最多三秒一次） */
	if (!cur && e->state == WL_KEYBOARD_KEY_STATE_PRESSED && now_ms() - key_spawned > 3000) {
		key_spawned = now_ms();
		fprintf(stderr, "pomelo-compositor: 按鍵重開鎖定程式\n");
		pomelo_spawn(&(Arg){ .s = "pomelo-lock" });
	}
	int changed = S->seat->keyboard_state.keyboard != kb;
	wlr_seat_set_keyboard(S->seat, kb);
	focus_lock(changed);
	if (S->seat->keyboard_state.focused_surface) wlr_seat_keyboard_send_key(S->seat, e->time_msec, e->keycode, e->state);
}

void pomelo_lock_modifiers(struct wlr_keyboard *kb)
{
	int changed = S->seat->keyboard_state.keyboard != kb;
	wlr_seat_set_keyboard(S->seat, kb);
	focus_lock(changed);
	if (S->seat->keyboard_state.focused_surface) wlr_seat_keyboard_send_modifiers(S->seat, &kb->modifiers);
}

/* 游標底下的鎖定畫面（只看鎖定的那一層） */
static struct wlr_surface *surface_at(double x, double y, double *sx, double *sy)
{
	if (!tree) return NULL;
	struct wlr_scene_node *n = wlr_scene_node_at(&tree->node, x, y, sx, sy);
	if (!n || n->type != WLR_SCENE_NODE_BUFFER) return NULL;
	struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(n));
	if (!ss) return NULL;
	struct lsurf *l;
	struct wlr_surface *root = wlr_surface_get_root_surface(ss->surface);
	wl_list_for_each(l, &surfaces, link) if (l->ls->surface == root) return ss->surface;
	return NULL;
}

void pomelo_lock_pointer(uint32_t time)
{
	double sx, sy;
	struct wlr_surface *s = surface_at(S->cursor->x, S->cursor->y, &sx, &sy);
	if (!s) {
		if (S->seat->pointer_state.focused_surface) wlr_seat_pointer_clear_focus(S->seat);
		wlr_cursor_set_xcursor(S->cursor, S->xcursor_mgr, "default");
		return;
	}
	if (S->seat->pointer_state.focused_surface != s) wlr_seat_pointer_enter(S->seat, s, sx, sy);
	wlr_seat_pointer_send_motion(S->seat, time, sx, sy);
}

void pomelo_lock_button(uint32_t time, uint32_t button, uint32_t state)
{
	pomelo_lock_pointer(time);
	if (state == WLR_BUTTON_PRESSED) focus_lock(0);   /* 點到另一個螢幕的鎖定畫面：鍵盤跟過去 */
	if (S->seat->pointer_state.focused_surface) wlr_seat_pointer_send_button(S->seat, time, button, (enum wlr_button_state)state);
}

void pomelo_lock_axis(struct wlr_pointer_axis_event *e)
{
	if (S->seat->pointer_state.focused_surface)
		wlr_seat_pointer_send_axis(S->seat, e->time_msec, e->orientation, e->delta, e->delta_discrete, e->source);
}

void pomelo_lock_frame(void)
{
	if (S->seat->pointer_state.focused_surface) wlr_seat_pointer_send_frame(S->seat);
}

/* 螢幕插拔、改解析度：底色重新蓋，鎖定畫面換位置、換大小 */
void pomelo_lock_outputs_changed(void)
{
	if (!locked) return;
	cover();
	struct lsurf *l;
	wl_list_for_each(l, &surfaces, link) {
		struct wlr_box box;
		wlr_output_layout_get_box(S->output_layout, l->ls->output, &box);
		if (wlr_box_empty(&box)) continue;
		wlr_scene_node_set_position(&l->tree->node, box.x, box.y);
		wlr_session_lock_surface_v1_configure(l->ls, (uint32_t)box.width, (uint32_t)box.height);
	}
}

static void lsurf_map(struct wl_listener *li, void *data)
{
	(void)li; (void)data;
	if (!locked) return;
	focus_lock(0);
	pomelo_lock_pointer(0);
}

static void lsurf_destroy(struct wl_listener *li, void *data)
{
	(void)data;
	struct lsurf *l = wl_container_of(li, l, destroy);
	wl_list_remove(&l->map.link);
	wl_list_remove(&l->destroy.link);
	wl_list_remove(&l->link);
	free(l);
	if (locked) focus_lock(0);
}

static void handle_new_surface(struct wl_listener *li, void *data)
{
	(void)li;
	struct wlr_session_lock_surface_v1 *ls = data;
	struct lsurf *l = calloc(1, sizeof *l);
	if (!l || !tree) { free(l); return; }
	l->ls = ls;
	l->tree = wlr_scene_subsurface_tree_create(tree, ls->surface);
	struct wlr_box box;
	wlr_output_layout_get_box(S->output_layout, ls->output, &box);
	wlr_scene_node_set_position(&l->tree->node, box.x, box.y);
	wlr_session_lock_surface_v1_configure(ls, (uint32_t)(box.width > 0 ? box.width : 1), (uint32_t)(box.height > 0 ? box.height : 1));
	l->map.notify = lsurf_map;
	wl_signal_add(&ls->surface->events.map, &l->map);
	l->destroy.notify = lsurf_destroy;
	wl_signal_add(&ls->events.destroy, &l->destroy);
	wl_list_insert(&surfaces, &l->link);
}

static void detach(void)
{
	wl_list_remove(&l_new_surface.link);
	wl_list_remove(&l_unlock.link);
	wl_list_remove(&l_destroy.link);
	cur = NULL;
}

static void handle_unlock(struct wl_listener *li, void *data)
{
	(void)li; (void)data;
	locked = 0;
	if (tree) wlr_scene_node_destroy(&tree->node);   /* 鎖定畫面的場景節點跟著拆掉；lsurf 等 surface 自己 destroy 時再收 */
	tree = NULL;
	for (int i = 0; i < MAXMONS; i++) blank[i] = NULL;
	pomelo_xbridge_locked(S, 0);
	wlr_seat_keyboard_clear_focus(S->seat);
	wlr_seat_pointer_clear_focus(S->seat);
	pomelo_focus(S, S->sel);   /* 鍵盤還給原本的視窗 */
	fprintf(stderr, "pomelo-compositor: 解除鎖定\n");
}

static void respawn(void)
{
	memmove(spawned, spawned + 1, sizeof spawned - sizeof spawned[0]);
	spawned[4] = now_ms();
	pomelo_spawn(&(Arg){ .s = "pomelo-lock" });
}

static int retry_timer(void *data)
{
	(void)data;
	if (locked && !cur) { fprintf(stderr, "pomelo-compositor: 再試一次開啟鎖定程式\n"); respawn(); }
	return 0;
}

/* 鎖定物件不見了：解鎖後的正常收尾，或是鎖定程式當掉、斷線（這時畫面維持鎖住，重開鎖定程式） */
static void handle_destroy(struct wl_listener *li, void *data)
{
	(void)li; (void)data;
	detach();
	if (!locked) return;
	long long t = now_ms();
	int n = 0;
	for (int i = 0; i < 5; i++) if (spawned[i] && t - spawned[i] < 60000) n++;
	fprintf(stderr, "pomelo-compositor: 鎖定程式沒有解鎖就結束了，畫面維持鎖住%s\n",
	        n < 5 ? "，重新開啟鎖定程式" : "（一分鐘內重開太多次，一分鐘後再試，按任何鍵也會重開）");
	if (n < 5) { respawn(); return; }
	if (!retry) retry = wl_event_loop_add_timer(S->wl_event_loop, retry_timer, NULL);
	if (retry) wl_event_source_timer_update(retry, 60000);
}

static void handle_new_lock(struct wl_listener *li, void *data)
{
	(void)li;
	struct wlr_session_lock_v1 *lock = data;
	if (cur) { wlr_session_lock_v1_destroy(lock); return; }   /* 已經有鎖定程式：不接受第二個（對方收到 finished） */
	cur = lock;
	l_new_surface.notify = handle_new_surface;
	wl_signal_add(&lock->events.new_surface, &l_new_surface);
	l_unlock.notify = handle_unlock;
	wl_signal_add(&lock->events.unlock, &l_unlock);
	l_destroy.notify = handle_destroy;
	wl_signal_add(&lock->events.destroy, &l_destroy);
	pid_t pid = 0;
	wl_client_get_credentials(wl_resource_get_client(lock->resource), &pid, NULL, NULL);
	if (!locked) {
		locked = 1;
		tree = wlr_scene_tree_create(&S->scene->tree);
		cover();
		pomelo_lock_raise();
		/* 誰都拿不到鍵盤滑鼠；拖曳、縮放、總覽都停掉 */
		wlr_seat_keyboard_clear_focus(S->seat);
		wlr_seat_pointer_clear_focus(S->seat);
		S->cursor_mode = POMELO_CURSOR_PASSTHROUGH;
		S->grabbed_view = NULL;
		if (S->overview_active) pomelo_overview_cancel(S);
		fprintf(stderr, "pomelo-compositor: 螢幕鎖定（PID %d）\n", (int)pid);
	}
	pomelo_xbridge_locked(S, pid);
	wlr_session_lock_v1_send_locked(lock);
}

void pomelo_lock_init(struct pomelo_server *s)
{
	S = s;
	wl_list_init(&surfaces);
	mgr = wlr_session_lock_manager_v1_create(s->wl_display);
	pomelo_privileged(mgr->global);
	l_new_lock.notify = handle_new_lock;
	wl_signal_add(&mgr->events.new_lock, &l_new_lock);
}

void pomelo_lock_finish(void) { wl_list_remove(&l_new_lock.link); }
