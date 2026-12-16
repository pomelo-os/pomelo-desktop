/* SPDX-License-Identifier: GPL-3.0-or-later */
/* conf.c — 螢幕保護程式的設定讀取與驗證（不依賴 libpomelo：值從 get 回呼拿，測試時可以給假的） */
#include "saver.h"
#include <stdlib.h>
#include <string.h>

static int geti(SvGet g, const char *k, int def) { const char *v = g(k, NULL); return v && *v ? atoi(v) : def; }
static void gets_(SvGet g, const char *k, const char *def, char *out, size_t n) { snprintf(out, n, "%s", g(k, def)); }
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

void sv_conf_load(SvConf *c, SvGet g)
{
	memset(c, 0, sizeof *c);
	c->enable = geti(g, "saver.enable", 1) != 0;
	c->after = geti(g, "saver.after", 5);
	if (!sv_after_valid(c->after)) c->after = 5;
	gets_(g, "saver.kind", "clock", c->kind, sizeof c->kind);
	if (strcmp(c->kind, "random") && !sv_kind_find(c->kind)) snprintf(c->kind, sizeof c->kind, "clock");
	gets_(g, "saver.random_set", "clock,photos,pet,flow,stars,bubbles,text", c->random_set, sizeof c->random_set);
	c->require_pw = clampi(geti(g, "saver.require_password", SV_PW_FOLLOW), 0, 2);
	c->battery = clampi(geti(g, "saver.skip_on_battery", SV_BAT_BLACK), 0, 2);
	c->skip_playing = geti(g, "saver.skip_when_playing", 1) != 0;
	c->jitter = clampi(geti(g, "saver.jitter", 12), 0, 200);
	c->fps_save = geti(g, "saver.power_save", 0) != 0;
	c->clock_24h = geti(g, "saver.clock.24h", 1) != 0;
	c->clock_seconds = geti(g, "saver.clock.seconds", 0) != 0;
	c->clock_color = clampi(geti(g, "saver.clock.color", 0), 0, sv_clock_ncolors() - 1);
	c->clock_lunar = geti(g, "saver.clock.lunar", 0) != 0;
	gets_(g, "saver.photos.dirs", "", c->photos_dirs, sizeof c->photos_dirs);
	c->photos_interval = geti(g, "saver.photos.interval", 10);
	if (c->photos_interval != 5 && c->photos_interval != 10 && c->photos_interval != 30 && c->photos_interval != 60) c->photos_interval = 10;
	c->photos_random = geti(g, "saver.photos.random", 1) != 0;
	c->photos_names = geti(g, "saver.photos.names", 0) != 0;
	gets_(g, "saver.text", "Pomelo", c->text, sizeof c->text);
	if (!c->text[0]) snprintf(c->text, sizeof c->text, "Pomelo");
	c->text_float = geti(g, "saver.text.float", 1) != 0;
	c->lock_after = geti(g, "power.lock_after", 10);
	c->off_after = geti(g, "power.screen_off_after", 15);
	c->susp_ac = geti(g, "power.suspend_after", 0);
	c->susp_bat = geti(g, "power.suspend_after_battery", 30);
}

int sv_conf_valid(const SvConf *c)
{
	return sv_after_valid(c->after) && (!strcmp(c->kind, "random") || sv_kind_find(c->kind)) &&
	       c->require_pw >= 0 && c->require_pw <= 2 && c->battery >= 0 && c->battery <= 2 &&
	       c->jitter >= 0 && c->jitter <= 200 && c->text[0] &&
	       (c->photos_interval == 5 || c->photos_interval == 10 || c->photos_interval == 30 || c->photos_interval == 60);
}

void sv_conf_idle(const SvConf *c, int on_battery, SvIdle *t)
{
	t->saver_on = c->enable;
	t->saver_min = c->after;
	t->lock_min = c->lock_after;
	t->off_min = c->off_after;
	t->susp_min = on_battery ? c->susp_bat : c->susp_ac;
}

/* ---- 隨機 ---- */
const char *sv_pick_random(const char *set, unsigned rnd)
{
	const char *ok[16];
	int n = 0;
	char buf[200], *save = NULL;
	snprintf(buf, sizeof buf, "%s", set ? set : "");
	for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
		const SvKind *k = sv_kind_find(t);
		if (k && strcmp(k->id, "black") && n < 16) ok[n++] = k->id;
	}
	if (!n) for (int i = 0; sv_kinds[i] && n < 16; i++) if (strcmp(sv_kinds[i]->id, "black")) ok[n++] = sv_kinds[i]->id;
	return ok[rnd % (unsigned)n];
}
