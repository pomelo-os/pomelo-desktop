/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-remote — Pomelo 遠端桌面
 *
 * 連到 Windows（或其他 RDP 伺服器）的桌面：存常用的電腦、密碼放鑰匙圈、解析度跟著視窗、全螢幕、
 * 剪貼簿文字雙向、聲音帶回來。協定用 FreeRDP 函式庫；視窗與介面是自己畫的（見 session.c）。
 *
 * 用法：pomelo-remote                         電腦清單
 *       pomelo-remote --connect 名稱           連到清單裡的電腦
 *       pomelo-remote 主機[:埠] [--user 使用者] [--domain 網域] [--full | --size 寬x高] [--no-sound] [--no-clipboard]
 */
#define _GNU_SOURCE
#include <freerdp/freerdp.h>
#include <freerdp/client.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/cmdline.h>   /* FreeRDP 2 的 freerdp_client_load_addins 在這裡 */
#include <freerdp/client/cliprdr.h>
#include <freerdp/client/disp.h>
#include <freerdp/client/rdpgfx.h>
#include <freerdp/channels/channels.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/gdi/gfx.h>
#include <freerdp/codec/color.h>
#include <freerdp/input.h>
#include <freerdp/scancode.h>
#include <freerdp/error.h>
#include <freerdp/version.h>
#include <winpr/synch.h>
#include <X11/XKBlib.h>
#include <X11/Xcursor/Xcursor.h>
#include <X11/extensions/Xfixes.h>
#undef MIN
#undef MAX
#include <pomelo.h>
#include <pomelo-widgets.h>
#include <pomelo-wl.h>
#include <fcntl.h>
#include <pthread.h>
#include <errno.h>

#include "secret.c"
#include "session.c"

/* ------------------------------------------------------------------ */
/* 電腦清單（~/.config/pomelo/remote.tsv）                                */
/* ------------------------------------------------------------------ */

#define MAX_HOSTS 128
static Host hosts[MAX_HOSTS];
static int nhosts;

static void hosts_path(char *out, size_t n)
{
	const char *cfg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	if (cfg && *cfg) snprintf(out, n, "%s/pomelo/remote.tsv", cfg);
	else snprintf(out, n, "%s/.config/pomelo/remote.tsv", home ? home : "/tmp");
}

static void hosts_load(void)
{
	char path[PATH_MAX];
	hosts_path(path, sizeof path);
	FILE *f = fopen(path, "r");
	nhosts = 0;
	if (!f) return;
	char line[1024];
	while (fgets(line, sizeof line, f) && nhosts < MAX_HOSTS) {
		if (line[0] == '#' || line[0] == '\n') continue;
		line[strcspn(line, "\n")] = 0;
		Host *h = &hosts[nhosts];
		memset(h, 0, sizeof *h);
		h->sound = h->clip = 1;
		char *s = line, *f0;
		int i = 0;
		while ((f0 = strsep(&s, "\t"))) {
			switch (i++) {
			case 0: snprintf(h->name, sizeof h->name, "%s", f0); break;
			case 1: snprintf(h->host, sizeof h->host, "%s", f0); break;
			case 2: snprintf(h->user, sizeof h->user, "%s", f0); break;
			case 3: snprintf(h->domain, sizeof h->domain, "%s", f0); break;
			case 4: h->size = atoi(f0); break;
			case 5: h->w = atoi(f0); break;
			case 6: h->h = atoi(f0); break;
			case 7: h->sound = atoi(f0); break;
			case 8: h->clip = atoi(f0); break;
			case 9: h->console = atoi(f0); break;
			case 10: h->depth = atoi(f0); break;
			case 11: h->bandwidth = atoi(f0); break;
			case 12: h->drive = atoi(f0); break;
			case 13: h->printer = atoi(f0); break;
			case 14: snprintf(h->drive_path, sizeof h->drive_path, "%s", f0); break;
			}
		}
		if (h->host[0]) nhosts++;
	}
	fclose(f);
}

static void hosts_save(void)
{
	char path[PATH_MAX], tmp[PATH_MAX + 8];
	hosts_path(path, sizeof path);
	char *slash = strrchr(path, '/');
	if (slash) { *slash = 0; mkdir(path, 0700); *slash = '/'; }
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	fprintf(f, "# Pomelo 遠端桌面的電腦清單：名稱、主機、使用者、網域、大小模式、寬、高、聲音、剪貼簿、主控台、"
	           "顏色深度、頻寬、分享資料夾、分享印表機、資料夾路徑（密碼在鑰匙圈）\n");
	for (int i = 0; i < nhosts; i++) {
		Host *h = &hosts[i];
		char path[300];
		snprintf(path, sizeof path, "%s", h->drive_path);
		for (char *p = path; *p; p++) if (*p == '\t' || *p == '\n') *p = ' ';
		fprintf(f, "%s\t%s\t%s\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%s\n",
		        h->name, h->host, h->user, h->domain, h->size, h->w, h->h, h->sound, h->clip, h->console,
		        h->depth, h->bandwidth, h->drive, h->printer, path);
	}
	fclose(f);
	chmod(tmp, 0600);
	rename(tmp, path);
}

static Host *host_by_name(const char *name)
{
	for (int i = 0; i < nhosts; i++)
		if (!strcmp(hosts[i].name, name)) return &hosts[i];
	for (int i = 0; i < nhosts; i++)
		if (!strcmp(hosts[i].host, name)) return &hosts[i];
	return NULL;
}

/* ------------------------------------------------------------------ */
/* 圖示                                                                 */
/* ------------------------------------------------------------------ */

static cairo_surface_t *icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	/* 藍色圓角底、一台螢幕、右下角一個往外連的箭頭圈 */
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, 128);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.20, 0.55, 0.98);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.05, 0.33, 0.80);
	pm_rrect(cr, 8, 8, 112, 112, 28, 28);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	/* 螢幕 */
	pm_rrect(cr, 24, 30, 80, 52, 7, 7);
	cairo_set_source_rgb(cr, 0.96, 0.97, 1.0);
	cairo_fill(cr);
	pm_rrect(cr, 30, 36, 68, 40, 3, 3);
	cairo_set_source_rgb(cr, 0.10, 0.14, 0.24);
	cairo_fill(cr);
	/* 畫面裡的小視窗 */
	cairo_set_source_rgb(cr, 0.30, 0.70, 1.0);
	pm_rrect(cr, 36, 42, 26, 16, 2, 2); cairo_fill(cr);
	cairo_set_source_rgb(cr, 0.55, 0.85, 0.65);
	pm_rrect(cr, 66, 50, 26, 20, 2, 2); cairo_fill(cr);
	/* 腳架 */
	cairo_set_source_rgb(cr, 0.96, 0.97, 1.0);
	cairo_rectangle(cr, 58, 82, 12, 8); cairo_fill(cr);
	pm_rrect(cr, 44, 90, 40, 6, 3, 3); cairo_fill(cr);
	/* 連線箭頭（右下） */
	cairo_arc(cr, 96, 96, 20, 0, 2 * M_PI);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 0.05, 0.40, 0.90);
	cairo_set_line_width(cr, 5);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_move_to(cr, 86, 106); cairo_line_to(cr, 106, 86); cairo_stroke(cr);
	cairo_move_to(cr, 92, 86); cairo_line_to(cr, 106, 86); cairo_line_to(cr, 106, 100); cairo_stroke(cr);
	cairo_destroy(cr);
	return s;
}

static cairo_surface_t *pc_icon(void)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 56, 56);
	cairo_t *cr = cairo_create(s);
	pm_rrect(cr, 0, 0, 56, 56, 12, 12);
	cairo_set_source_rgb(cr, 0.16, 0.50, 0.96);
	cairo_fill(cr);
	pm_rrect(cr, 11, 14, 34, 22, 3, 3);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_fill(cr);
	pm_rrect(cr, 14, 17, 28, 16, 1.5, 1.5);
	cairo_set_source_rgb(cr, 0.10, 0.14, 0.24);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_rectangle(cr, 25, 36, 6, 4); cairo_fill(cr);
	pm_rrect(cr, 18, 40, 20, 3, 1.5, 1.5); cairo_fill(cr);
	cairo_destroy(cr);
	return s;
}

/* ------------------------------------------------------------------ */
/* 清單介面                                                              */
/* ------------------------------------------------------------------ */

static int page;             /* 0 = 清單、1 = 編輯 */
static int edit_idx;         /* -1 = 新增 */
static Host edit;
static char edit_pass[128];
static int size_choice;
static char custom_w[8] = "1280", custom_h[8] = "800";   /* 自訂解析度的輸入框 */
static int confirm_delete;
static char quick[160];
static char status[256];
static int have_keyring;

static const char *size_opts[] = { N_("符合視窗"), N_("全螢幕"), "1280×720", "1366×768", "1920×1080", "2560×1440", N_("自訂…") };
static const int size_wh[][2] = { { 0, 0 }, { 0, 0 }, { 1280, 720 }, { 1366, 768 }, { 1920, 1080 }, { 2560, 1440 }, { 0, 0 } };
#define SIZE_CUSTOM ((int)LEN(size_wh) - 1)

static const char *depth_opts[] = { N_("32 位元（預設）"), N_("24 位元"), N_("16 位元（較省頻寬）") };
static const int depth_vals[] = { 32, 24, 16 };

static const char *bw_opts[] = { N_("自動偵測"), N_("數據機"), N_("中速寬頻"), N_("高速寬頻"), N_("區域網路") };

static void launch(const Host *h)
{
	char cmd[1200], arg[600];
	if (h->name[0] && host_by_name(h->name) == h) {
		snprintf(arg, sizeof arg, "%s", h->name);
		for (char *p = arg; *p; p++) if (*p == '\'') *p = ' ';
		snprintf(cmd, sizeof cmd, "exec '%s' --connect '%s'", "pomelo-remote", arg);
	} else {
		char host[130], user[66];
		snprintf(host, sizeof host, "%s", h->host);
		snprintf(user, sizeof user, "%s", h->user);
		for (char *p = host; *p; p++) if (*p == '\'') *p = ' ';
		for (char *p = user; *p; p++) if (*p == '\'') *p = ' ';
		snprintf(cmd, sizeof cmd, "exec pomelo-remote '%s'%s%s%s%s", host, user[0] ? " --user '" : "", user, user[0] ? "'" : "",
		         h->size == SIZE_FULL ? " --full" : "");
	}
	/* 在原始碼目錄直接跑時，用同一個執行檔 */
	static char self[PATH_MAX];
	if (!self[0]) {
		ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
		if (n > 0) self[n] = 0;
	}
	if (self[0] && access(self, X_OK) == 0) {
		char *p = strstr(cmd, "pomelo-remote");
		char full[1600];
		snprintf(full, sizeof full, "exec '%s'%s", self, p + strlen("pomelo-remote") + (cmd[5] == '\'' ? 1 : 0));
		pm_spawn(full);
	} else
		pm_spawn(cmd);
	snprintf(status, sizeof status, _("正在開啟 %s 的連線視窗…"), h->name[0] ? h->name : h->host);
}

static void start_edit(int idx)
{
	edit_idx = idx;
	if (idx >= 0) edit = hosts[idx];
	else { memset(&edit, 0, sizeof edit); edit.sound = edit.clip = 1; }
	edit_pass[0] = 0;
	confirm_delete = 0;
	size_choice = edit.size == SIZE_FIT ? 0 : edit.size == SIZE_FULL ? 1 : SIZE_CUSTOM;   /* 固定大小先假設是自訂，比對到預設再改 */
	if (edit.size == SIZE_FIXED) {
		for (int i = 2; i < SIZE_CUSTOM; i++)
			if (size_wh[i][0] == edit.w && size_wh[i][1] == edit.h) size_choice = i;
		if (size_choice == SIZE_CUSTOM && edit.w >= 200 && edit.h >= 200) {
			snprintf(custom_w, sizeof custom_w, "%d", edit.w);
			snprintf(custom_h, sizeof custom_h, "%d", edit.h);
		}
	}
	page = 1;
}

static int save_edit(void)
{
	if (!edit.host[0]) { snprintf(status, sizeof status, "%s", _("請輸入電腦的位址")); return 0; }
	if (!edit.name[0]) snprintf(edit.name, sizeof edit.name, "%s", edit.host);
	edit.size = size_choice == 0 ? SIZE_FIT : size_choice == 1 ? SIZE_FULL : SIZE_FIXED;
	if (size_choice == SIZE_CUSTOM) {
		edit.w = CLAMP(atoi(custom_w), 200, 7680);
		edit.h = CLAMP(atoi(custom_h), 200, 4320);
	} else {
		edit.w = size_wh[size_choice][0];
		edit.h = size_wh[size_choice][1];
	}
	if (edit_idx < 0) {
		if (nhosts >= MAX_HOSTS) return 0;
		edit_idx = nhosts++;
	}
	/* 主機或使用者改了：舊的密碼項目就用不到了 */
	Host *old = &hosts[edit_idx];
	if (old->host[0] && (strcmp(old->host, edit.host) || strcmp(old->user, edit.user))) secret_forget(old->host, old->user);
	hosts[edit_idx] = edit;
	hosts_save();
	if (edit_pass[0]) {
		if (!secret_store(edit.host, edit.user, edit_pass)) snprintf(status, sizeof status, "%s", _("鑰匙圈不在或鎖著，密碼沒有存起來；連線時會再問你"));
		memset(edit_pass, 0, sizeof edit_pass);
	}
	return 1;
}

static void build_edit(PmUI *u)
{
	if (pm_ui_back(u, _("遠端桌面"))) { page = 0; return; }
	pm_ui_title(u, edit_idx >= 0 ? hosts[edit_idx].name : _("新增電腦"), edit_idx >= 0 ? hosts[edit_idx].host : NULL);

	pm_ui_group(u, NULL);
	pm_ui_entry(u, _("名稱"), edit.name, sizeof edit.name, 0);
	pm_ui_entry(u, _("電腦位址"), edit.host, sizeof edit.host, 0);
	pm_ui_entry(u, _("使用者名稱"), edit.user, sizeof edit.user, 0);
	pm_ui_entry(u, _("密碼"), edit_pass, sizeof edit_pass, 1);
	pm_ui_entry(u, _("網域（可留空）"), edit.domain, sizeof edit.domain, 0);
	pm_ui_end(u);
	pm_ui_note(u, have_keyring ? _("位址可以是電腦名稱或 IP，不是 3389 埠時寫成 位址:埠。密碼存在鑰匙圈，不會寫進設定檔；留空就在連線時問。")
	                           : _("位址可以是電腦名稱或 IP，不是 3389 埠時寫成 位址:埠。沒有鑰匙圈可以存密碼，連線時會問你。"));

	const char *opts[LEN(size_opts)];
	for (size_t i = 0; i < LEN(size_opts); i++) opts[i] = _(size_opts[i]);
	pm_ui_group(u, _("畫面"));
	pm_ui_choice(u, _("大小"), opts, (int)LEN(size_opts), &size_choice);
	if (size_choice == SIZE_CUSTOM) {
		pm_ui_entry(u, _("寬"), custom_w, sizeof custom_w, 0);
		pm_ui_entry(u, _("高"), custom_h, sizeof custom_h, 0);
	}
	int depth_choice = edit.depth == 24 ? 1 : edit.depth == 16 ? 2 : 0;
	const char *dopts[LEN(depth_opts)];
	for (size_t i = 0; i < LEN(depth_opts); i++) dopts[i] = _(depth_opts[i]);
	if (pm_ui_choice(u, _("顏色深度"), dopts, (int)LEN(depth_opts), &depth_choice)) edit.depth = depth_vals[depth_choice];
	const char *bopts[LEN(bw_opts)];
	for (size_t i = 0; i < LEN(bw_opts); i++) bopts[i] = _(bw_opts[i]);
	pm_ui_choice(u, _("網路品質"), bopts, (int)LEN(bw_opts), &edit.bandwidth);
	pm_ui_switch(u, _("聲音在這台電腦播放"), &edit.sound);
	pm_ui_switch(u, _("共用剪貼簿（複製的文字兩邊都能貼）"), &edit.clip);
	pm_ui_switch(u, _("連到主控台工作階段（管理員用）"), &edit.console);
	pm_ui_end(u);
	pm_ui_note(u, _("「符合視窗」會請 Windows 把解析度改成視窗的大小，拉視窗時跟著變。連線後按 Ctrl+Alt+Enter 切換全螢幕。"
	                "頻寬越窄，桌布、視窗動畫、佈景主題這些效果會自動關掉，連線比較不卡。"));

	pm_ui_group(u, _("裝置"));
	pm_ui_switch(u, _("把本機的資料夾分享給遠端電腦（當作一個磁碟機）"), &edit.drive);
	if (edit.drive) pm_ui_entry(u, _("資料夾路徑（留空＝家目錄）"), edit.drive_path, sizeof edit.drive_path, 0);
	pm_ui_switch(u, _("分享本機的印表機"), &edit.printer);
	pm_ui_end(u);
	pm_ui_note(u, _("分享資料夾後，Windows 那邊的「本機」／「檔案總管」會多一個磁碟機，可以互相存取檔案。"));

	pm_ui_group(u, NULL);
	if (pm_ui_button(u, _("現在就連線"), _("連線"))) { if (save_edit()) { launch(&hosts[edit_idx]); page = 0; } }
	if (pm_ui_button(u, edit_idx >= 0 ? _("儲存變更") : _("加進清單"), _("儲存"))) { if (save_edit()) page = 0; }
	if (edit_idx >= 0) {
		if (!confirm_delete) { if (pm_ui_button(u, _("從清單移除（存的密碼也會刪掉）"), _("移除"))) confirm_delete = 1; }
		else if (pm_ui_button(u, _("確定要移除嗎？"), _("確定移除"))) {
			secret_forget(hosts[edit_idx].host, hosts[edit_idx].user);
			memmove(&hosts[edit_idx], &hosts[edit_idx + 1], (size_t)(nhosts - edit_idx - 1) * sizeof(Host));
			nhosts--;
			hosts_save();
			page = 0;
		}
	}
	pm_ui_end(u);
	if (status[0]) pm_ui_note(u, status);
}

static void build(PmUI *u)
{
	if (page == 1) { build_edit(u); return; }
	pm_ui_title(u, _("遠端桌面"), _("連到 Windows 電腦的桌面"));

	pm_ui_group(u, NULL);
	if (pm_ui_entry(u, _("快速連線"), quick, sizeof quick, 0) && quick[0]) {
		Host h = { 0 };
		h.sound = h.clip = 1;
		char *at = strrchr(quick, '@');
		if (at) { *at = 0; snprintf(h.user, sizeof h.user, "%s", quick); snprintf(h.host, sizeof h.host, "%s", at + 1); *at = '@'; }
		else snprintf(h.host, sizeof h.host, "%s", quick);
		launch(&h);
	}
	pm_ui_end(u);
	pm_ui_note(u, _("輸入電腦名稱或 IP（也可以寫 使用者@電腦）後按 Enter 就連線。"));

	if (nhosts) {
		pm_ui_group(u, _("我的電腦"));
		for (int i = 0; i < nhosts; i++) {
			Host *h = &hosts[i];
			char sub[260];
			if (h->user[0]) snprintf(sub, sizeof sub, "%s@%s", h->user, h->host);
			else snprintf(sub, sizeof sub, "%s", h->host);
			if (pm_ui_item(u, "@pc", h->name, sub, _("連線 ›"), 0)) {
				if (u->dbl) launch(h);
				else start_edit(i);
			}
		}
		pm_ui_end(u);
	}

	pm_ui_group(u, NULL);
	if (pm_ui_button(u, _("把常用的電腦加進清單，之後點一下就能連"), _("新增電腦"))) start_edit(-1);
	pm_ui_end(u);
	pm_ui_note(u, _("點一下電腦可以修改設定或連線，點兩下直接連線。Windows 那邊要先開啟「允許遠端連線到這台電腦」（Windows 專業版以上）。"));
	if (status[0]) pm_ui_note(u, status);
}

/* ------------------------------------------------------------------ */

static void usage(void)
{
	printf("%s:\n  pomelo-remote\n  pomelo-remote --connect %s\n"
	       "  pomelo-remote %s[:%s] [--user %s] [--domain %s] [--full | --size %sx%s] [--depth 16|24|32]\n"
	       "                [--bandwidth auto|modem|low|high|lan] [--drive[:%s]] [--printer] [--no-sound] [--no-clipboard] [--console]\n",
	       _("用法"), _("名稱"), _("主機"), _("埠"), _("使用者"), _("網域"), _("寬"), _("高"), _("路徑"));
}

static int bandwidth_from_name(const char *s)
{
	if (!strcmp(s, "modem")) return BW_MODEM;
	if (!strcmp(s, "low")) return BW_LOW;
	if (!strcmp(s, "high")) return BW_HIGH;
	if (!strcmp(s, "lan")) return BW_LAN;
	return BW_AUTO;
}

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	if (argc > 1 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) { usage(); return 0; }
	setlocale(LC_ALL, "");
	if (argc > 3 && !strcmp(argv[1], "--secret")) {   /* 測試鑰匙圈：--secret 主機 使用者 [密碼 | -] */
		if (argc > 4 && strcmp(argv[4], "-")) { printf("store: %d\n", secret_store(argv[2], argv[3], argv[4])); }
		else if (argc > 4) { secret_forget(argv[2], argv[3]); printf("forgot\n"); }
		char *pw = secret_lookup(argv[2], argv[3]);
		printf("lookup: %s\n", pw ? pw : "(none)");
		free(pw);
		return 0;
	}
	hosts_load();

	if (argc > 2 && !strcmp(argv[1], "--connect")) {
		Host *h = host_by_name(argv[2]);
		if (!h) { fprintf(stderr, "pomelo-remote: %s: %s\n", argv[2], _("清單裡沒有這台電腦")); return 1; }
		H = *h;
		return session_main(icon);
	}
	if (argc > 1 && argv[1][0] != '-') {
		memset(&H, 0, sizeof H);
		H.sound = H.clip = 1;
		snprintf(H.host, sizeof H.host, "%s", argv[1]);
		for (int i = 2; i < argc; i++) {
			if (!strcmp(argv[i], "--user") && i + 1 < argc) snprintf(H.user, sizeof H.user, "%s", argv[++i]);
			else if (!strcmp(argv[i], "--domain") && i + 1 < argc) snprintf(H.domain, sizeof H.domain, "%s", argv[++i]);
			else if (!strcmp(argv[i], "--full")) H.size = SIZE_FULL;
			else if (!strcmp(argv[i], "--size") && i + 1 < argc) { H.size = SIZE_FIXED; sscanf(argv[++i], "%dx%d", &H.w, &H.h); }
			else if (!strcmp(argv[i], "--depth") && i + 1 < argc) H.depth = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--bandwidth") && i + 1 < argc) H.bandwidth = bandwidth_from_name(argv[++i]);
			else if (!strncmp(argv[i], "--drive", 7)) { H.drive = 1; if (argv[i][7] == ':') snprintf(H.drive_path, sizeof H.drive_path, "%s", argv[i] + 8); }
			else if (!strcmp(argv[i], "--printer")) H.printer = 1;
			else if (!strcmp(argv[i], "--no-sound")) H.sound = 0;
			else if (!strcmp(argv[i], "--no-clipboard")) H.clip = 0;
			else if (!strcmp(argv[i], "--console")) H.console = 1;
			else { usage(); return 1; }
		}
		char *at = strrchr(H.host, '@');
		if (at) { *at = 0; snprintf(H.user, sizeof H.user, "%s", H.host); memmove(H.host, at + 1, strlen(at + 1) + 1); }
		return session_main(icon);
	}

	have_keyring = secret_available();
	pm_ui_add_icon("@pc", pc_icon());
	pm_ui_native = 1;   /* 連線清單沒有直接呼叫 X（連線畫面 session.c 照舊走 X11）：Wayland 工作階段直接當原生程式 */
	return pm_ui_run(_("遠端桌面"), "pomelo-remote", 640, 640, build, NULL, 0, icon);
}
