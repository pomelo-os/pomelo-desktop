/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-sound — Pomelo 音效設定
 *
 * 透過 pactl 控制 PulseAudio / PipeWire（pipewire-pulse）：
 * 輸出 / 輸入音量、靜音、選擇預設裝置。每 2 秒重新讀取狀態。
 */
#define _GNU_SOURCE
#include <pomelo.h>

typedef struct { char name[256], desc[256]; int vol, mute; } Dev;

static Dev sinks[32], sources[32];
static int nsinks, nsources, ok = 1;
static char def_sink[256], def_source[256];
static double out_vol, in_vol;
static int out_mute, in_mute;
static long last_set;

static char *field(char *line, const char *key)
{
	while (*line == '\t' || *line == ' ') line++;
	size_t k = strlen(key);
	if (strncmp(line, key, k)) return NULL;
	line += k;
	while (*line == ' ') line++;
	line[strcspn(line, "\n")] = 0;
	return line;
}

/* 解析 `pactl list sinks` / `pactl list sources` */
static int parse_devs(const char *what, Dev *out, int max, int skip_monitor)
{
	char cmd[64];
	snprintf(cmd, sizeof cmd, "pactl list %s", what);
	char *txt = pm_run(cmd);
	if (!txt) return -1;
	int n = 0;
	Dev *d = NULL;
	char *save = NULL;
	for (char *l = strtok_r(txt, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		char *v;
		if (!strncmp(l, "Sink #", 6) || !strncmp(l, "Source #", 8)) {
			d = n < max ? &out[n++] : NULL;
			if (d) memset(d, 0, sizeof *d);
		} else if (d && (v = field(l, "Name:"))) {
			snprintf(d->name, sizeof d->name, "%s", v);
		} else if (d && (v = field(l, "Description:"))) {
			snprintf(d->desc, sizeof d->desc, "%s", v);
		} else if (d && (v = field(l, "Mute:"))) {
			d->mute = !strcmp(v, "yes");
		} else if (d && (v = field(l, "Volume:")) && !d->vol) {
			char *pct = strchr(v, '%');
			if (pct) {
				while (pct > v && pct[-1] >= '0' && pct[-1] <= '9') pct--;
				d->vol = atoi(pct);
			}
		}
	}
	free(txt);
	if (skip_monitor) {   /* 「監聽」來源不是麥克風 */
		int k = 0;
		for (int i = 0; i < n; i++)
			if (!strstr(out[i].name, ".monitor")) out[k++] = out[i];
		n = k;
	}
	return n;
}

static void get_default(const char *what, char *out, size_t n)
{
	char cmd[64];
	snprintf(cmd, sizeof cmd, "pactl get-default-%s", what);
	char *t = pm_run(cmd);
	snprintf(out, n, "%s", t ? t : "");
	out[strcspn(out, "\n")] = 0;
	free(t);
}

static Dev *find(Dev *v, int n, const char *name)
{
	for (int i = 0; i < n; i++)
		if (!strcmp(v[i].name, name)) return &v[i];
	return NULL;
}

static void refresh(PmUI *u)
{
	if (u && (u->active || pm_now_ms() - last_set < 1500)) return;   /* 拖曳中不要蓋掉 */
	if (!pm_have("pactl")) { ok = 0; return; }
	int a = parse_devs("sinks", sinks, 32, 0), b = parse_devs("sources", sources, 32, 1);
	ok = a >= 0 && b >= 0;
	nsinks = MAX(a, 0);
	nsources = MAX(b, 0);
	get_default("sink", def_sink, sizeof def_sink);
	get_default("source", def_source, sizeof def_source);
	Dev *s = find(sinks, nsinks, def_sink), *m = find(sources, nsources, def_source);
	out_vol = s ? s->vol : 0; out_mute = s ? s->mute : 0;
	in_vol = m ? m->vol : 0; in_mute = m ? m->mute : 0;
	if (u) pm_ui_redraw(u);
}

static void tick(PmUI *u) { refresh(u); }

/* 用 sh 執行，參數用單引號包起來（裝置名稱不會含單引號） */
static void pactl(const char *fmt, const char *dev, const char *arg)
{
	char cmd[640];
	snprintf(cmd, sizeof cmd, fmt, dev, arg);
	pm_spawn(cmd);
	last_set = pm_now_ms();
}

static void build(PmUI *u)
{
	char buf[32];
	static long last_drag;
	pm_ui_title(u, _("音效"), NULL);
	if (!ok) {
		pm_ui_group(u, NULL);
		pm_ui_info(u, _("找不到音效伺服器"), _("需要 pactl（pulseaudio-utils）"));
		pm_ui_end(u);
		pm_ui_note(u, _("請安裝 pulseaudio-utils，並確認 PipeWire 或 PulseAudio 正在執行。"));
		return;
	}
	pm_ui_group(u, _("輸出"));
	/* 拖曳時每 80 毫秒最多送一次指令 */
	if (pm_ui_slider(u, _("輸出音量"), &out_vol, 0, 100) && pm_now_ms() - last_drag > 80) {
		snprintf(buf, sizeof buf, "%d%%", (int)(out_vol + 0.5));
		pactl("pactl set-sink-volume '%s' %s", def_sink, buf);
		last_drag = pm_now_ms();
	}
	int on = !out_mute;
	if (pm_ui_switch(u, _("聲音"), &on)) { out_mute = !on; pactl("pactl set-sink-mute '%s' %s", def_sink, out_mute ? "1" : "0"); }
	pm_ui_end(u);

	pm_ui_group(u, _("輸出裝置"));
	for (int i = 0; i < nsinks; i++) {
		const char *ic = strcasestr(sinks[i].name, "headphone") || strcasestr(sinks[i].desc, _("耳機")) ? "audio-headphones" :
		                 strcasestr(sinks[i].name, "bluez") ? "bluetooth" : "audio-speakers";
		if (pm_ui_item(u, ic, sinks[i].desc[0] ? sinks[i].desc : sinks[i].name, NULL, NULL, !strcmp(sinks[i].name, def_sink))) {
			snprintf(def_sink, sizeof def_sink, "%s", sinks[i].name);
			pactl("pactl set-default-sink '%s'%s", def_sink, "");
		}
	}
	if (!nsinks) pm_ui_info(u, _("沒有輸出裝置"), NULL);
	pm_ui_end(u);

	pm_ui_group(u, _("輸入"));
	if (pm_ui_slider(u, _("輸入音量"), &in_vol, 0, 100) && pm_now_ms() - last_drag > 80) {
		snprintf(buf, sizeof buf, "%d%%", (int)(in_vol + 0.5));
		pactl("pactl set-source-volume '%s' %s", def_source, buf);
		last_drag = pm_now_ms();
	}
	int mic = !in_mute;
	if (pm_ui_switch(u, _("麥克風"), &mic)) { in_mute = !mic; pactl("pactl set-source-mute '%s' %s", def_source, in_mute ? "1" : "0"); }
	pm_ui_end(u);

	pm_ui_group(u, _("輸入裝置"));
	for (int i = 0; i < nsources; i++)
		if (pm_ui_item(u, "audio-input-microphone", sources[i].desc[0] ? sources[i].desc : sources[i].name, NULL, NULL,
		               !strcmp(sources[i].name, def_source))) {
			snprintf(def_source, sizeof def_source, "%s", sources[i].name);
			pactl("pactl set-default-source '%s'%s", def_source, "");
		}
	if (!nsources) pm_ui_info(u, _("沒有輸入裝置"), NULL);
	pm_ui_end(u);
	pm_ui_note(u, _("鍵盤上的音量鍵也可以調整輸出音量。"));
}

/* 程式圖示：喇叭 */
static cairo_surface_t *icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	pm_rrect(cr, 10, 10, 108, 108, 26, 26);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 10, 0, 118);
	cairo_pattern_add_color_stop_rgb(g, 0, 1.0, 0.42, 0.45);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.90, 0.20, 0.35);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_move_to(cr, 32, 52); cairo_line_to(cr, 46, 52); cairo_line_to(cr, 64, 36);
	cairo_line_to(cr, 64, 92); cairo_line_to(cr, 46, 76); cairo_line_to(cr, 32, 76);
	cairo_close_path(cr);
	cairo_fill(cr);
	cairo_set_line_width(cr, 6);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_arc(cr, 66, 64, 14, -0.8, 0.8);
	cairo_stroke(cr);
	cairo_arc(cr, 66, 64, 28, -0.8, 0.8);
	cairo_stroke(cr);
	cairo_destroy(cr);
	return s;
}

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	refresh(NULL);
	pm_ui_native = 1;   /* build() 裡沒有直接呼叫 X：Wayland 工作階段直接當原生程式 */
	return pm_ui_run(_("音效"), "pomelo-sound", 640, 640, build, tick, 2000, icon);
}
