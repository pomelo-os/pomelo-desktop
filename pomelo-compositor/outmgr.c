/* SPDX-License-Identifier: GPL-3.0-or-later */
/* outmgr.c — 螢幕的電源與設定（Wayland 工作階段的顯示器設定、關螢幕）
 *
 * wlr-output-power-management：pomelo-power 閒置時關螢幕（X 的 DPMS 管不到真正的螢幕）。關掉的螢幕只是不亮，
 *   排列不變（視窗不會被搬走）；有人動滑鼠鍵盤就自己亮回來（pomelo-power 萬一不見了，螢幕也不會一直黑著）。
 * wlr-output-management：顯示器設定（pomelo-display）與 wlr-randr、kanshi 這類工具。列出每個螢幕的解析度、
 *   位置、旋轉、縮放；套用前先測試（test），整組都可以才真的設（apply）。
 * 兩個都只給沒在沙箱裡的程式。 */
#include "pomelo-compositor.h"
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_output_management_v1.h>

static struct pomelo_server *S;
static struct wlr_output_manager_v1 *om;
static struct wl_listener l_power, l_apply, l_test;
static int screens_off;   /* 有螢幕被 output-power 關掉了 */

static int set_enabled(struct wlr_output *o, int on)
{
	struct wlr_output_state st;
	wlr_output_state_init(&st);
	wlr_output_state_set_enabled(&st, on);
	int ok = wlr_output_commit_state(o, &st);
	wlr_output_state_finish(&st);
	return ok;
}

static void handle_power(struct wl_listener *li, void *data)
{
	(void)li;
	struct wlr_output_power_v1_set_mode_event *e = data;
	int on = e->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON;
	if (!set_enabled(e->output, on)) fprintf(stderr, "pomelo-compositor: %s 螢幕 %s 失敗\n", on ? "打開" : "關掉", e->output->name);
	if (!on) screens_off = 1;
}

/* 有輸入（seat.c）：關掉的螢幕亮回來 */
void pomelo_power_wake(void)
{
	if (!screens_off) return;
	screens_off = 0;
	struct pomelo_output *o;
	wl_list_for_each(o, &S->outputs, link)
		if (!o->wlr_output->enabled && wlr_output_layout_get(S->output_layout, o->wlr_output)) set_enabled(o->wlr_output, 1);
}

/* 目前的設定給 output-management 的用戶端（螢幕插拔、改了設定之後；pomelo_sync_mons 會呼叫） */
void pomelo_outmgr_update(void)
{
	if (!om) return;
	struct wlr_output_configuration_v1 *cfg = wlr_output_configuration_v1_create();
	struct pomelo_output *o;
	wl_list_for_each(o, &S->outputs, link) {
		struct wlr_output_configuration_head_v1 *h = wlr_output_configuration_head_v1_create(cfg, o->wlr_output);
		struct wlr_box box;
		wlr_output_layout_get_box(S->output_layout, o->wlr_output, &box);
		if (!wlr_box_empty(&box)) { h->state.x = box.x; h->state.y = box.y; }
		/* 被 output-power 關掉的只是暫時不亮，對設定工具來說還是開著的 */
		if (screens_off && wlr_output_layout_get(S->output_layout, o->wlr_output)) h->state.enabled = true;
	}
	wlr_output_manager_v1_set_configuration(om, cfg);
}

static struct pomelo_output *find(struct wlr_output *wo)
{
	struct pomelo_output *o;
	wl_list_for_each(o, &S->outputs, link) if (o->wlr_output == wo) return o;
	return NULL;
}

static void configure(struct wlr_output_configuration_v1 *cfg, int test)
{
	struct wlr_output_configuration_head_v1 *h;
	int ok = 1, enabled = 0;
	/* 先全部測試過，整組都可以才真的設（不會設到一半） */
	wl_list_for_each(h, &cfg->heads, link) {
		struct wlr_output_state st;
		wlr_output_state_init(&st);
		wlr_output_head_v1_state_apply(&h->state, &st);
		ok = wlr_output_test_state(h->state.output, &st);
		wlr_output_state_finish(&st);
		if (!ok) break;
		enabled += h->state.enabled;
	}
	if (ok && !enabled) ok = 0;   /* 全部關掉就看不到東西了 */
	if (!ok || test) {
		if (ok) wlr_output_configuration_v1_send_succeeded(cfg);
		else wlr_output_configuration_v1_send_failed(cfg);
		wlr_output_configuration_v1_destroy(cfg);
		return;
	}
	wl_list_for_each(h, &cfg->heads, link) {
		struct wlr_output_state st;
		wlr_output_state_init(&st);
		wlr_output_head_v1_state_apply(&h->state, &st);
		if (!wlr_output_commit_state(h->state.output, &st)) ok = 0;
		wlr_output_state_finish(&st);
		struct pomelo_output *o = find(h->state.output);
		if (!o) continue;
		if (h->state.enabled) {
			struct wlr_output_layout_output *lo = wlr_output_layout_get(S->output_layout, h->state.output);
			int was = lo != NULL;
			lo = wlr_output_layout_add(S->output_layout, h->state.output, h->state.x, h->state.y);
			if (!was && lo && o->scene_output) wlr_scene_output_layout_add_output(S->scene_layout, lo, o->scene_output);
		} else {
			wlr_output_layout_remove(S->output_layout, h->state.output);
		}
	}
	if (ok) wlr_output_configuration_v1_send_succeeded(cfg);
	else wlr_output_configuration_v1_send_failed(cfg);
	wlr_output_configuration_v1_destroy(cfg);
	screens_off = 0;
	pomelo_sync_mons(S);   /* 螢幕範圍、背景、鎖定畫面、工作區都跟著重算（也會呼叫 pomelo_outmgr_update） */
	pomelo_layers_arrange();
	fprintf(stderr, "pomelo-compositor: 套用顯示器設定%s\n", ok ? "" : "（有螢幕設定失敗）");
}

static void handle_apply(struct wl_listener *li, void *data) { (void)li; configure(data, 0); }
static void handle_test(struct wl_listener *li, void *data) { (void)li; configure(data, 1); }

void pomelo_outmgr_init(struct pomelo_server *s)
{
	S = s;
	struct wlr_output_power_manager_v1 *pm = wlr_output_power_manager_v1_create(s->wl_display);
	pomelo_privileged(pm->global);
	l_power.notify = handle_power;
	wl_signal_add(&pm->events.set_mode, &l_power);
	om = wlr_output_manager_v1_create(s->wl_display);
	pomelo_privileged(om->global);
	l_apply.notify = handle_apply;
	wl_signal_add(&om->events.apply, &l_apply);
	l_test.notify = handle_test;
	wl_signal_add(&om->events.test, &l_test);
	pomelo_outmgr_update();
}

void pomelo_outmgr_finish(void)
{
	wl_list_remove(&l_power.link);
	wl_list_remove(&l_apply.link);
	wl_list_remove(&l_test.link);
}
