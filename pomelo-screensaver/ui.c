/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui.c — 螢幕保護程式的設定視窗（pomelo-screensaver --settings；系統設定的「螢幕保護程式」項目開啟它）
 * 縮圖是用真正的繪製函式畫出來的（每次 tick 畫一張，開窗不卡）；改了立刻存進 settings.conf。 */
#define _GNU_SOURCE
#include "saver.h"
#include <pomelo.h>
#include <pomelo-widgets.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NK 9     /* 八種加「隨機」 */
#define TW 172
#define TH 108
static cairo_surface_t *thumb[NK];
static int thumb_next;
static char buf_text[200], buf_dirs[1024];
static int bufs_init;

static void run_cmd(const char *a, const char *b)
{
	if (fork() == 0) {
		if (dpy) close(ConnectionNumber(dpy));
		setsid();
		execlp(a, a, b, (char *)NULL);
		_exit(127);
	}
}

/* 縮圖：用種類自己的 draw 畫在小圖上 */
static cairo_surface_t *make_thumb(int k)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, TW * 2, TH * 2);   /* 2 倍大小，高 DPI 也清楚；顯示時縮小 */
	cairo_t *cr = cairo_create(s);
	if (k < NK - 1) {
		const SvKind *kd = sv_kinds[k];
		SvConf c;
		sv_conf_load(&c, pm_conf_get);
		c.still = 1;
		void *st = kd->create(&c, TW * 2, TH * 2, 20240607u);
		if (st) {
			double t = !strcmp(kd->id, "clock") ? 120 : !strcmp(kd->id, "photos") ? 1.9 : !strcmp(kd->id, "pet") ? 0.5 :
			           !strcmp(kd->id, "stars") ? 14 : !strcmp(kd->id, "flow") ? 90 : !strcmp(kd->id, "bubbles") ? 3 : 25;
			if (!strcmp(kd->id, "bubbles") || !strcmp(kd->id, "pet")) { for (double tt = 0; tt < t; tt += 0.25) { cairo_t *tmp = cairo_create(s); kd->draw(st, tmp, TW * 2, TH * 2, tt); cairo_destroy(tmp); } }
			kd->draw(st, cr, TW * 2, TH * 2, t);
			kd->destroy(st);
		}
	} else {   /* 隨機：四張小圖拼起來太花，畫一個問號與骰子點 */
		cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, TW * 2, TH * 2);
		cairo_pattern_add_color_stop_rgb(g, 0, 0.30, 0.20, 0.55);
		cairo_pattern_add_color_stop_rgb(g, 1, 0.95, 0.50, 0.35);
		cairo_set_source(cr, g); cairo_paint(cr); cairo_pattern_destroy(g);
		cairo_set_source_rgba(cr, 1, 1, 1, 0.92);
		sv_text_center(cr, "?", TW, TH, TH * 1.3, 1);
	}
	cairo_destroy(cr);
	/* 縮成實際大小（畫起來平滑） */
	cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_RGB24, TW, TH);
	cairo_t *c2 = cairo_create(out);
	cairo_scale(c2, 0.5, 0.5);
	cairo_set_source_surface(c2, s, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(c2), CAIRO_FILTER_GOOD);
	cairo_paint(c2);
	cairo_destroy(c2);
	cairo_surface_destroy(s);
	return out;
}

static void tick(PmUI *u)
{
	if (thumb_next < NK) {
		thumb[thumb_next] = make_thumb(thumb_next);
		thumb_next++;
		pm_ui_redraw(u);
		pm_ui_tick_ms(thumb_next < NK ? 20 : 0);
	}
}

static const char *after_names[] = { N_("從不"), N_("1 分鐘"), N_("2 分鐘"), N_("5 分鐘"), N_("10 分鐘"), N_("15 分鐘"), N_("30 分鐘") };
static const int after_vals[] = { 0, 1, 2, 5, 10, 15, 30 };

static int sel_of(const int *vals, int n, int v) { for (int i = 0; i < n; i++) if (vals[i] == v) return i; return 0; }

static void sync_text(const char *key, const char *def, char *buf, size_t n, int *first)
{
	if (!*first) { snprintf(buf, n, "%s", pm_conf_get(key, def)); *first = 1; }
}

static void idle_info(PmUI *u, const SvConf *c)
{
	SvIdle t;
	sv_conf_idle(c, sv_on_battery(), &t);
	char s[512], line[640];
	sv_idle_sentence(&t, s, sizeof s, _("螢幕保護程式（%d 分鐘）"), _("鎖定螢幕（%d 分鐘）"), _("關閉螢幕（%d 分鐘）"), _("休眠（%d 分鐘）"),
	                 _("目前沒有任何自動動作。"), _(" → "), "");
	snprintf(line, sizeof line, _("閒置後依序：%s"), s);
	pm_ui_note(u, line);
	int w = sv_idle_warn(&t);
	if (w & SVW_OFF_FIRST) { snprintf(line, sizeof line, _("注意：關閉螢幕設在 %d 分鐘，比螢幕保護程式早（或同時），保護程式不會出現。請到「電源與鎖定」把關閉螢幕設晚一點。"), t.off_min); pm_ui_note(u, line); }
	if (w & SVW_LOCK_FIRST) { snprintf(line, sizeof line, _("注意：鎖定螢幕設在 %d 分鐘，比螢幕保護程式早（或同時），畫面會先鎖起來，看不到保護程式。"), t.lock_min); pm_ui_note(u, line); }
	if (w & SVW_SUSP_FIRST) { snprintf(line, sizeof line, _("注意：休眠設在 %d 分鐘，比螢幕保護程式早（或同時），保護程式不會出現。"), t.susp_min); pm_ui_note(u, line); }
}

static void build(PmUI *u)
{
	SvConf c;
	sv_conf_load(&c, pm_conf_get);
	static int f1, f2;
	sync_text("saver.text", "Pomelo", buf_text, sizeof buf_text, &f1);
	sync_text("saver.photos.dirs", "", buf_dirs, sizeof buf_dirs, &f2);
	(void)bufs_init;

	pm_ui_title(u, _("螢幕保護程式"), _("閒置一段時間後，用畫面蓋住螢幕，保護隱私也省電"));
	pm_ui_group(u, NULL);
	int on = c.enable;
	if (pm_ui_switch(u, _("啟用螢幕保護程式"), &on)) pm_conf_set_int("saver.enable", on);
	int sel = sel_of(after_vals, 7, c.after);
	if (pm_ui_choice(u, _("閒置多久後啟動"), after_names, 7, &sel)) pm_conf_set_int("saver.after", after_vals[sel]);
	pm_ui_end(u);
	idle_info(u, &c);
	{
		int hasp = access("/usr/bin/pomelo-system", X_OK) == 0 || pm_have("pomelo-system");
		pm_ui_group(u, NULL);
		if (hasp && pm_ui_button(u, _("鎖定、關閉螢幕與休眠的時間在「電源與鎖定」"), _("前往設定"))) run_cmd("pomelo-system", NULL);
		pm_ui_end(u);
	}

	/* 縮圖格 */
	int cur = !strcmp(c.kind, "random") ? NK - 1 : sv_kind_index(c.kind);
	if (cur < 0) cur = 0;
	cairo_surface_t *imgs[NK];
	const char *names[NK];
	char tr[NK][64];
	for (int i = 0; i < NK; i++) {
		imgs[i] = thumb[i];
		snprintf(tr[i], sizeof tr[i], "%s", i < NK - 1 ? _(sv_kinds[i]->name) : _("隨機"));
		names[i] = tr[i];
	}
	pm_ui_space(u, 4);
	if (pm_ui_images(u, imgs, names, NK, &cur, TW, TH)) pm_conf_set("saver.kind", cur < NK - 1 ? sv_kinds[cur]->id : "random");
	pm_ui_group(u, NULL);
	const char *desc = cur < NK - 1 ? _(sv_kinds[cur]->desc) : _("每次啟動隨機挑一種（在下面勾選要參加的）");
	pm_ui_info(u, _("這一種"), desc);
	if (pm_ui_button(u, _("全螢幕預覽（按任意鍵離開）"), _("預覽"))) {
		if (fork() == 0) {
			if (dpy) close(ConnectionNumber(dpy));
			setsid();
			execlp("pomelo-screensaver", "pomelo-screensaver", "--preview", "--kind", cur < NK - 1 ? sv_kinds[cur]->id : "random", (char *)NULL);
			_exit(127);
		}
	}
	pm_ui_end(u);

	/* 這一種的選項 */
	const char *id = cur < NK - 1 ? sv_kinds[cur]->id : "random";
	if (!strcmp(id, "clock")) {
		pm_ui_group(u, _("時鐘"));
		int v = c.clock_24h;
		if (pm_ui_switch(u, _("24 小時制"), &v)) pm_conf_set_int("saver.clock.24h", v);
		v = c.clock_seconds;
		if (pm_ui_switch(u, _("顯示秒"), &v)) pm_conf_set_int("saver.clock.seconds", v);
		v = c.clock_lunar;
		if (pm_ui_switch(u, _("顯示農曆"), &v)) pm_conf_set_int("saver.clock.lunar", v);
		unsigned cols[8];
		int n = sv_clock_ncolors();
		for (int i = 0; i < n; i++) cols[i] = sv_clock_rgb(i);
		int ci = c.clock_color;
		if (pm_ui_swatches(u, _("顏色"), cols, n, &ci)) pm_conf_set_int("saver.clock.color", ci);
		pm_ui_end(u);
		pm_ui_note(u, _("時鐘會慢慢地在畫面上移動，避免螢幕燒屏。"));
	} else if (!strcmp(id, "photos")) {
		pm_ui_group(u, _("照片幻燈片"));
		if (pm_ui_entry(u, _("資料夾（用冒號分隔多個）"), buf_dirs, sizeof buf_dirs, 0) || strcmp(buf_dirs, c.photos_dirs)) pm_conf_set("saver.photos.dirs", buf_dirs);
		static const char *iv[] = { N_("5 秒"), N_("10 秒"), N_("30 秒"), N_("1 分鐘") };
		static const int ivv[] = { 5, 10, 30, 60 };
		int si = sel_of(ivv, 4, c.photos_interval);
		if (pm_ui_choice(u, _("每張顯示"), iv, 4, &si)) pm_conf_set_int("saver.photos.interval", ivv[si]);
		int v = c.photos_random;
		if (pm_ui_switch(u, _("隨機順序"), &v)) pm_conf_set_int("saver.photos.random", v);
		v = c.photos_names;
		if (pm_ui_switch(u, _("顯示檔名"), &v)) pm_conf_set_int("saver.photos.names", v);
		if (pm_ui_button(u, _("恢復成「圖片」資料夾"), _("恢復預設"))) { buf_dirs[0] = 0; pm_conf_set("saver.photos.dirs", ""); }
		pm_ui_end(u);
		SvPhotoList l;
		int fb;
		sv_photos_scan(&l, c.photos_dirs, &fb);
		char note[300];
		if (fb) snprintf(note, sizeof note, "%s", _("這個資料夾裡沒有圖片（支援 JPEG、PNG、WebP、GIF），目前改用內建桌布。"));
		else snprintf(note, sizeof note, _("找到 %d 張圖片。損壞的圖片會自動跳過；資料夾留空就用「圖片」資料夾。"), l.n);
		sv_photos_free(&l);
		pm_ui_note(u, note);
	} else if (!strcmp(id, "text")) {
		pm_ui_group(u, _("文字訊息"));
		if (pm_ui_entry(u, _("文字"), buf_text, sizeof buf_text, 0) || strcmp(buf_text, c.text)) pm_conf_set("saver.text", buf_text[0] ? buf_text : "Pomelo");
		int v = c.text_float;
		if (pm_ui_switch(u, _("漂浮移動"), &v)) pm_conf_set_int("saver.text.float", v);
		pm_ui_end(u);
		pm_ui_note(u, _("想換行就在文字裡打 \\n；固定時文字也會每隔一陣子微微挪動，避免燒屏。"));
	} else if (!strcmp(id, "random")) {
		pm_ui_group(u, _("參加隨機的種類"));
		char set[200];
		snprintf(set, sizeof set, "%s", c.random_set);
		int changed = 0;
		for (int i = 0; sv_kinds[i]; i++) {
			if (!strcmp(sv_kinds[i]->id, "black")) continue;
			char key[40];
			snprintf(key, sizeof key, "%s", sv_kinds[i]->id);
			char *p = strstr(set, key);
			int in = p && (p == set || p[-1] == ',') && (p[strlen(key)] == ',' || !p[strlen(key)]);
			int v = in;
			if (pm_ui_switch(u, _(sv_kinds[i]->name), &v)) {
				char out[200] = "";
				for (int j = 0; sv_kinds[j]; j++) {
					if (!strcmp(sv_kinds[j]->id, "black")) continue;
					int want = j == i ? v : (strstr(set, sv_kinds[j]->id) != NULL);
					if (want) { size_t l = strlen(out); snprintf(out + l, sizeof out - l, "%s%s", l ? "," : "", sv_kinds[j]->id); }
				}
				snprintf(set, sizeof set, "%s", out);
				changed = 1;
			}
		}
		if (changed) pm_conf_set("saver.random_set", set);
		pm_ui_end(u);
	}

	/* 喚醒與例外 */
	pm_ui_group(u, _("喚醒與例外"));
	static const char *pwo[] = { N_("依鎖定時間"), N_("一律要密碼"), N_("不用密碼") };
	static const int pwv[] = { SV_PW_FOLLOW, SV_PW_YES, SV_PW_NO };
	int pi = sel_of(pwv, 3, c.require_pw);
	if (pm_ui_choice(u, _("喚醒時要求密碼"), pwo, 3, &pi)) pm_conf_set_int("saver.require_password", pwv[pi]);
	static const char *bo[] = { N_("照常顯示"), N_("不啟動"), N_("改成純黑") };
	int bi = c.battery;
	if (pm_ui_choice(u, _("使用電池時"), bo, 3, &bi)) pm_conf_set_int("saver.skip_on_battery", bi);
	int v = c.skip_playing;
	if (pm_ui_switch(u, _("播放影片或全螢幕程式時不啟動"), &v)) pm_conf_set_int("saver.skip_when_playing", v);
	static const char *jo[] = { N_("不容許（一動就離開）"), N_("5 像素"), N_("12 像素"), N_("30 像素"), N_("60 像素") };
	static const int jv[] = { 0, 5, 12, 30, 60 };
	int ji = sel_of(jv, 5, c.jitter);
	if (pm_ui_choice(u, _("滑鼠抖動容許量"), jo, 5, &ji)) pm_conf_set_int("saver.jitter", jv[ji]);
	v = c.fps_save;
	if (pm_ui_switch(u, _("省電模式（降到每秒 10 格）"), &v)) pm_conf_set_int("saver.power_save", v);
	pm_ui_end(u);
	{
		char note[400];
		if (c.require_pw == SV_PW_YES) snprintf(note, sizeof note, "%s", _("離開螢幕保護程式時，一定會先出現鎖定畫面要你輸入密碼。"));
		else if (c.require_pw == SV_PW_NO) snprintf(note, sizeof note, "%s", _("離開螢幕保護程式不需要密碼（鎖定時間到了仍然會鎖定）。"));
		else if (c.lock_after > 0) snprintf(note, sizeof note, _("依鎖定時間：保護程式出現後，到閒置 %d 分鐘就會自動鎖定，之後喚醒才需要密碼。"), c.lock_after);
		else snprintf(note, sizeof note, "%s", _("鎖定螢幕目前設成「從不」，所以喚醒不需要密碼。"));
		pm_ui_note(u, note);
	}
}

static cairo_surface_t *icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	double k = size / 56.0;
	cairo_scale(cr, k, k);
	pm_rrect(cr, 2, 2, 52, 52, 12, 12);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, 56);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.32, 0.30, 0.78);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.14, 0.12, 0.40);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	cairo_set_source_rgb(cr, 1, 0.92, 0.6);
	cairo_arc(cr, 26, 28, 11, 0, 2 * M_PI);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 0.2, 0.18, 0.5);
	cairo_arc(cr, 31, 24, 10, 0, 2 * M_PI);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	for (int i = 0; i < 5; i++) { cairo_arc(cr, 36 + (i * 7) % 13, 12 + (i * 11) % 30, 1.2, 0, 7); cairo_fill(cr); }
	cairo_destroy(cr);
	return s;
}

int ui_main(int argc, char **argv)
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	pm_ui_native = 1;
	int w = 620, h = 860;
	const char *sz = getenv("SV_UI_SIZE");   /* 測試截圖用：例如 620x1500 */
	if (sz) sscanf(sz, "%dx%d", &w, &h);
	return pm_ui_run(_("螢幕保護程式"), "pomelo-screensaver", w, h, build, tick, 20, icon);
}
