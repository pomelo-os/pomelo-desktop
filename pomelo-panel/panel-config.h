/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Pomelo 面板（選單列 + Dock）設定檔 — 修改後執行 make 重新編譯 */

/* 預設值；pomelo-theme 改的設定存在 ~/.config/pomelo/settings.conf，會優先使用 */
static const char  *def_font_family   = "Noto Sans CJK TC";
static const double def_font_size     = 13.0;
static const int    def_dark_mode     = 0;     /* 1 = 深色模式 */
static const char  *def_icon_theme    = "Yaru";
static const int    bar_h         = 26;    /* 頂端選單列高度 */
static const char  *def_clock_fmt     = N_("%-m月%-d日 %A  %H:%M");
static const int    def_dock_icon     = 48;    /* Dock 圖示大小 */
static const int    def_dock_show     = 1;     /* 0 = 不顯示 Dock */
static const int    def_dock_autohide = 0;     /* 1 = Dock 自動隱藏，滑鼠移到螢幕底部才出現 */

/* Dock 預設固定的程式（.desktop 檔名，用逗號分隔；沒安裝的會自動略過）。
 * 使用者在 Dock 或啟動台按右鍵調整後，存在 settings.conf 的 dock.apps */
static const char  *def_dock_apps = "pomelo-launcher,pomelo-files,pomelo-terminal,pomelo-browser,firefox_firefox,firefox,"
                                    "pomelo-software,pomelo-system";

/* 左上角 Pomelo 選單的內建項目：代號 → 動作。
 * 選單本身（順序、名稱、自己加的程式與指令）由使用者在「系統設定 → 選單列」編輯，
 * 存在 ~/.config/pomelo/menu.conf；預設選單與項目名稱在 libpomelo/logomenu.c */
static const struct { const char *id; void (*fn)(const Arg *); Arg arg; } logo_actions[] = {
	{ "about",          about,  {0} },
	{ "settings",       spawn,  {.s = "pomelo-system"} },
	{ "software",       spawn,  {.s = "pomelo-software"} },
	{ "monitor",        spawn,  {.s = "pomelo-monitor"} },
	{ "storage",        spawn,  {.s = "pomelo-storage"} },
	{ "launcher",       spawn,  {.s = "pomelo-launcher"} },
	{ "search",         action, {.i = ACT_SPOTLIGHT} },
	{ "overview",       action, {.i = ACT_OVERVIEW} },
	{ "lock",           spawn,  {.s = "pomelo-lock"} },
	{ "sleep",          spawn,  {.s = "systemctl suspend"} },
	{ "restart",        power,  {.i = 1} },
	{ "shutdown",       power,  {.i = 2} },
	{ "restart-pomelo", action, {.i = ACT_RESTART} },
	{ "logout",         power,  {.i = 0} },
};

/* 點選單列上的程式名稱時出現的選單（作用在目前的視窗） */
static const MenuItem app_menu[] = {
	{ N_("縮到最小"),  win_minimize,   {0} },
	{ N_("縮放"),      win_zoom,       {0} },
	{ N_("全螢幕"),    win_fullscreen, {0} },
	{ NULL,        NULL,           {0} },
	{ N_("關閉視窗"),  win_close,      {0} },
};
