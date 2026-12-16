/* SPDX-License-Identifier: GPL-3.0-or-later */
/* k-pet.c — 小柚：桌寵在夜晚的房間裡走來走去、坐下、打哈欠、睡覺。
 * 造型與圖資直接連結 ../pomelo-assistant 的 robot.c 與 mascot-*-data.c（沒有複製任何圖）；
 * 哪一個階段（柚子果／小女孩／成年）跟桌面上的小柚一致（assistant.style、assistant.chats）。 */
#include "saver.h"
#include <pomelo.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../pomelo-assistant/robot.h"

enum { P_STAND, P_WALK, P_SIT, P_YAWN, P_SLEEP, P_WAKE };
typedef struct {
	int w, h, stage, state, posture, posture_from;
	double scale, x, tx, face, mix, walk, state_t, until, last, bob, moon_x;
	cairo_surface_t *spr, *bg;
	SvRng rng;
	unsigned seed;
	int ngo;
} Pet;

static int stage_now(void)
{
	int style = pm_conf_int("assistant.style", 0);
	if (style == 7 || style == 8 || style == 9) return style - 6;
	if (style == 6) return ROBOT_STAGE(pm_conf_int("assistant.chats", 0));
	return 2;   /* 沒有設成小柚造型：用小女孩（有走路、坐下、睡覺的逐格圖） */
}

static void make_bg(Pet *p)
{
	int w = p->w, h = p->h;
	p->bg = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
	cairo_t *c = cairo_create(p->bg);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, h);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.06, 0.07, 0.17);
	cairo_pattern_add_color_stop_rgb(g, 0.72, 0.13, 0.11, 0.26);
	cairo_pattern_add_color_stop_rgb(g, 0.72, 0.10, 0.09, 0.20);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.05, 0.045, 0.11);
	cairo_set_source(c, g);
	cairo_paint(c);
	cairo_pattern_destroy(g);
	SvRng r = { 777 };
	for (int i = 0; i < 70; i++) {   /* 遠處的小星星 */
		double x = sv_randf(&r) * w, y = sv_randf(&r) * h * 0.66, a = 0.15 + 0.5 * sv_randf(&r);
		cairo_set_source_rgba(c, 1, 1, 0.95, a);
		cairo_arc(c, x, y, 0.6 + 0.9 * sv_randf(&r), 0, 6.3);
		cairo_fill(c);
	}
	/* 地板的反光 */
	cairo_pattern_t *fl = cairo_pattern_create_radial(w / 2.0, h * 0.84, 0, w / 2.0, h * 0.84, w * 0.55);
	cairo_pattern_add_color_stop_rgba(fl, 0, 0.55, 0.45, 0.95, 0.16);
	cairo_pattern_add_color_stop_rgba(fl, 1, 0.55, 0.45, 0.95, 0);
	cairo_save(c);
	cairo_translate(c, 0, h * 0.84);
	cairo_scale(c, 1, 0.22);
	cairo_translate(c, 0, -h * 0.84);
	cairo_set_source(c, fl);
	cairo_paint(c);
	cairo_restore(c);
	cairo_pattern_destroy(fl);
	cairo_destroy(c);
}

static void *create(const SvConf *cf, int w, int h, unsigned seed)
{
	(void)cf;
	Pet *p = calloc(1, sizeof *p);
	if (!p) return NULL;
	p->w = w; p->h = h; p->seed = seed;
	p->rng.s = seed ? seed : 31337;
	p->stage = stage_now();
	p->scale = h * 0.30;
	if (p->scale < 120) p->scale = 120;
	p->x = w * (0.3 + 0.4 * sv_randf(&p->rng));
	p->tx = p->x; p->face = 1; p->state = P_STAND; p->until = 1.5; p->mix = 1;
	p->spr = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, ROBOT_W(p->scale), ROBOT_H(p->scale));
	make_bg(p);
	return p;
}

static void set_state(Pet *p, int s, double now, double dur)
{
	p->state = s; p->state_t = now; p->until = now + dur;
	int want = (s == P_SIT || s == P_YAWN || s == P_WAKE) ? POSTURE_SIT : s == P_SLEEP ? POSTURE_SLEEP : POSTURE_STAND;
	if (want != p->posture) { p->posture_from = p->posture; p->posture = want; p->mix = 0; }
}

static void zzz(cairo_t *cr, double x, double y, double size, double t)
{
	for (int i = 0; i < 3; i++) {
		double ph = fmod(t * 0.45 + i / 3.0, 1.0);
		double a = sin(ph * M_PI) * 0.85;
		pm_font(cr, size * (0.55 + 0.45 * ph), 1);
		cairo_set_source_rgba(cr, 0.8, 0.85, 1, a);
		cairo_move_to(cr, x + ph * size * 1.4 + i * 4, y - ph * size * 2.6);
		cairo_show_text(cr, "Z");
	}
}

static int draw(void *st, cairo_t *cr, int w, int h, double t)
{
	Pet *p = st;
	double dt = p->last > 0 && t > p->last ? MIN(t - p->last, 0.3) : 0.08;
	p->last = t;
	cairo_set_source_surface(cr, p->bg, 0, 0);
	cairo_paint(cr);
	/* 月亮：很慢地在上半部飄移 */
	{
		double mx, my, R = h * 0.07;
		sv_drift(t, w, (int)(h * 0.5), (int)(R * 3), (int)(R * 3), p->seed, &mx, &my);
		mx += R * 1.5; my += R * 1.5;
		cairo_pattern_t *g = cairo_pattern_create_radial(mx, my, R * 0.9, mx, my, R * 3);
		cairo_pattern_add_color_stop_rgba(g, 0, 1, 0.95, 0.8, 0.22);
		cairo_pattern_add_color_stop_rgba(g, 1, 1, 0.95, 0.8, 0);
		cairo_set_source(cr, g); cairo_paint(cr); cairo_pattern_destroy(g);
		cairo_save(cr);   /* 月牙：圓減去偏一點的圓 */
		cairo_arc(cr, mx, my, R, 0, 2 * M_PI);
		cairo_clip(cr);
		cairo_new_path(cr);
		cairo_rectangle(cr, mx - R * 2, my - R * 2, R * 4, R * 4);
		cairo_arc(cr, mx + R * 0.5, my - R * 0.25, R * 0.88, 0, 2 * M_PI);
		cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
		cairo_set_source_rgb(cr, 0.99, 0.95, 0.82);
		cairo_fill(cr);
		cairo_restore(cr);
	}
	/* 狀態機 */
	double gy = h * 0.84;
	double speed = p->scale * 1.0;
	if (p->state == P_WALK) {
		double d = p->tx - p->x, step = speed * dt;
		if (fabs(d) <= step) { p->x = p->tx; set_state(p, P_STAND, t, 1.2 + 2 * sv_randf(&p->rng)); }
		else { p->x += d > 0 ? step : -step; p->face = d > 0 ? -1 : 1; p->walk += step / (0.95 * p->scale) * 2 * M_PI; }
	} else if (t >= p->until) {
		switch (p->state) {
		case P_STAND:
			if (p->ngo % 5 == 4 && robot_has_posture(p->stage, POSTURE_SIT)) { p->ngo++; set_state(p, P_SIT, t, 3.2); }
			else {
				p->ngo++;
				p->tx = w * (0.14 + 0.72 * sv_randf(&p->rng));
				if (fabs(p->tx - p->x) < w * 0.12) p->tx = p->x < w / 2 ? p->x + w * 0.3 : p->x - w * 0.3;
				set_state(p, P_WALK, t, 999);
			}
			break;
		case P_SIT: set_state(p, P_YAWN, t, 2.6); break;
		case P_YAWN:
			if (robot_has_posture(p->stage, POSTURE_SLEEP)) set_state(p, P_SLEEP, t, 22 + 20 * sv_randf(&p->rng));
			else set_state(p, P_STAND, t, 1.5);
			break;
		case P_SLEEP: set_state(p, P_WAKE, t, 3.0); break;
		case P_WAKE: set_state(p, P_STAND, t, 1.5); break;
		}
	}
	double dur = p->stage == 2 ? (p->posture == POSTURE_SLEEP || p->posture_from == POSTURE_SLEEP ? 2.4 : 1.6) : 0.25;
	p->mix = MIN(1.0, p->mix + dt / dur);
	/* 畫小柚 */
	RobotPose pose;
	memset(&pose, 0, sizeof pose);
	robot_skin(0, 1, &pose.skin);
	pose.mascot = pose.mascot_from = p->stage; pose.mascot_grow = 1;
	pose.posture = p->posture; pose.posture_from = p->posture_from; pose.posture_mix = p->mix;
	pose.facing = p->face; pose.eye_open = 1; pose.expr = p->state == P_SLEEP ? 3 : 0;
	pose.walk = p->walk; pose.walk_amt = p->state == P_WALK ? 1 : 0;
	pose.bob = p->state == P_WALK ? 0.012 * fabs(sin(p->walk)) : 0;
	robot_shadow = 1;
	robot_render(p->spr, p->scale, &pose);
	double gx, gyy;
	robot_ground(p->scale, &gx, &gyy);
	double yawn = p->state == P_YAWN ? sin(MIN(1.0, (t - p->state_t) / 2.6) * M_PI) : 0;
	cairo_save(cr);
	cairo_translate(cr, p->x, gy);   /* 腳底對到地板；打哈欠時伸懶腰：往上拉長一點 */
	cairo_scale(cr, 1 - 0.015 * yawn, 1 + 0.04 * yawn);
	cairo_set_source_surface(cr, p->spr, -gx, -gyy);
	cairo_paint(cr);
	cairo_restore(cr);
	double hx = p->x, hy = gy - p->scale * 1.12;
	if (p->state == P_SLEEP || (p->state == P_WAKE && t - p->state_t < 1.2)) zzz(cr, hx + p->scale * 0.15, hy + p->scale * 0.15, p->scale * 0.13, t);
	if (p->state == P_YAWN && yawn > 0.2) {   /* 哈欠的對話泡泡 */
		double bw = p->scale * 0.62, bh = p->scale * 0.26, bx = hx + p->scale * 0.22, by = hy - p->scale * 0.05;
		cairo_set_source_rgba(cr, 1, 1, 1, 0.92 * MIN(1.0, yawn * 2));
		pm_rrect(cr, bx, by, bw, bh, bh / 2, bh / 2);
		cairo_fill(cr);
		cairo_set_source_rgba(cr, 0.25, 0.2, 0.4, MIN(1.0, yawn * 2));
		sv_text_center(cr, _("哈～欠"), bx + bw / 2, by + bh / 2, bh * 0.52, 0);
	}
	/* 下次重畫：走路、換姿勢時 12 fps；坐著／站著 5 fps；睡覺 8 fps（要動 zzz） */
	if (p->state == P_WALK || p->mix < 1) return 83;
	if (p->state == P_SLEEP || p->state == P_YAWN) return 125;
	return 200;
}

static void destroy(void *st)
{
	Pet *p = st;
	if (!p) return;
	cairo_surface_destroy(p->spr); cairo_surface_destroy(p->bg);
	free(p);
}

const SvKind sv_k_pet = { "pet", N_("小柚"), N_("桌寵小柚在夜晚的房間裡散步、打哈欠、睡覺"), 12, create, draw, destroy };
