/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-compositor 的設定檔——內容對齊 pomelo-wm/config.h，只是修飾鍵常數換成
 * wlroots 的 WLR_MODIFIER_*（跟 X11 的 ShiftMask/ControlMask/Mod1Mask/Mod4Mask 不是同一套位元）。
 * 鍵符號（XK_*／XF86XK_*）數值跟 xkbcommon 相容，只借用 X11 標頭的整數常數定義，不連結 libX11。 */
#define XK_MISCELLANY
#define XK_LATIN1
#include <X11/keysymdef.h>
#include <X11/XF86keysym.h>

#define MODKEY WLR_MODIFIER_LOGO

/* config.h 被 seat.c/manage.c/deco.c 各自 #include，每個檔案只用得到其中一部分常數，
 * 加 unused 屬性避免編譯警告（不是每個 .c 都用到全部設定值） */
#define UNUSED_OK __attribute__((unused))
static const char  *font_family UNUSED_OK = "Noto Sans CJK TC";
static const double font_size   UNUSED_OK = 13.0;
static const int    dark_mode   UNUSED_OK = 0;
static const int    title_h     UNUSED_OK = 28;
static const int    border_w    UNUSED_OK = 1;
static const int    corner_r    UNUSED_OK = 10;
static const char  *terminal    UNUSED_OK = "pomelo-terminal";

static const Key keys[] = {
	/* 修飾鍵                            鍵symbol        功能              參數 */
	{ MODKEY,                           XK_Return,      pomelo_spawn,      {.s = NULL} },
	{ MODKEY,                           XK_q,           pomelo_killclient, {0} },
	{ MODKEY,                           XK_w,           pomelo_killclient, {0} },
	{ MODKEY,                           XK_m,           pomelo_minimize,   {0} },
	{ MODKEY,                           XK_h,           pomelo_minimize,   {0} },
	{ MODKEY,                           XK_f,           pomelo_zoom,       {0} },
	{ MODKEY,                           XK_Up,          pomelo_zoom,       {0} },
	{ MODKEY,                           XK_Down,        pomelo_unzoom,     {0} },
	{ MODKEY,                           XK_Left,        pomelo_tile,       {.i = -1} },
	{ MODKEY,                           XK_Right,       pomelo_tile,       {.i = +1} },
	{ MODKEY|WLR_MODIFIER_CTRL,         XK_f,           pomelo_togglefs,   {0} },
	{ WLR_MODIFIER_ALT,                 XK_Tab,         pomelo_cycle,      {0} },
	{ MODKEY,                           XK_Tab,         pomelo_overview,   {0} },   /* 桌面總覽 */
	{ MODKEY,                           XK_e,           pomelo_overview,   {0} },
	/* 多桌面：Ctrl+Alt+←／→ 前後切換、Super+1～9 直接跳、Super+Alt+1～9 把目前視窗移過去（Super+Shift+3／4／5 是截圖）、
	 * Ctrl+Alt+Shift+←／→ 把視窗移到前／後一個桌面、Ctrl+Alt+↑ 桌面總覽 */
	{ WLR_MODIFIER_CTRL|WLR_MODIFIER_ALT,                      XK_Left,  pomelo_ws_step,      {.i = -1} },
	{ WLR_MODIFIER_CTRL|WLR_MODIFIER_ALT,                      XK_Right, pomelo_ws_step,      {.i = +1} },
	{ WLR_MODIFIER_CTRL|WLR_MODIFIER_ALT,                      XK_Up,    pomelo_overview,     {0} },
	{ WLR_MODIFIER_CTRL|WLR_MODIFIER_ALT|WLR_MODIFIER_SHIFT,   XK_Left,  pomelo_ws_move_step,  {.i = -1} },
	{ WLR_MODIFIER_CTRL|WLR_MODIFIER_ALT|WLR_MODIFIER_SHIFT,   XK_Right, pomelo_ws_move_step,  {.i = +1} },
	{ MODKEY,                           XK_a,           pomelo_spawn,      {.s = "pomelo-launcher"} },
	{ MODKEY,                           XK_l,           pomelo_spawn,      {.s = "pomelo-lock"} },
	{ MODKEY|WLR_MODIFIER_CTRL,         XK_q,           pomelo_spawn,      {.s = "pomelo-lock"} },
	{ MODKEY|WLR_MODIFIER_SHIFT,        XK_3,           pomelo_spawn,      {.s = "pomelo-screenshot --full"} },
	{ MODKEY|WLR_MODIFIER_SHIFT,        XK_4,           pomelo_spawn,      {.s = "pomelo-screenshot --area"} },
	{ MODKEY|WLR_MODIFIER_SHIFT,        XK_5,           pomelo_spawn,      {.s = "pomelo-screenshot"} },
	{ MODKEY,                           XK_1,           pomelo_ws_goto_key, {.i = 0} },
	{ MODKEY|WLR_MODIFIER_ALT,          XK_1,           pomelo_ws_move_key, {.i = 0} },
	{ MODKEY,                           XK_2,           pomelo_ws_goto_key, {.i = 1} },
	{ MODKEY|WLR_MODIFIER_ALT,          XK_2,           pomelo_ws_move_key, {.i = 1} },
	{ MODKEY,                           XK_3,           pomelo_ws_goto_key, {.i = 2} },
	{ MODKEY|WLR_MODIFIER_ALT,          XK_3,           pomelo_ws_move_key, {.i = 2} },
	{ MODKEY,                           XK_4,           pomelo_ws_goto_key, {.i = 3} },
	{ MODKEY|WLR_MODIFIER_ALT,          XK_4,           pomelo_ws_move_key, {.i = 3} },
	{ MODKEY,                           XK_5,           pomelo_ws_goto_key, {.i = 4} },
	{ MODKEY|WLR_MODIFIER_ALT,          XK_5,           pomelo_ws_move_key, {.i = 4} },
	{ MODKEY,                           XK_6,           pomelo_ws_goto_key, {.i = 5} },
	{ MODKEY|WLR_MODIFIER_ALT,          XK_6,           pomelo_ws_move_key, {.i = 5} },
	{ MODKEY,                           XK_7,           pomelo_ws_goto_key, {.i = 6} },
	{ MODKEY|WLR_MODIFIER_ALT,          XK_7,           pomelo_ws_move_key, {.i = 6} },
	{ MODKEY,                           XK_8,           pomelo_ws_goto_key, {.i = 7} },
	{ MODKEY|WLR_MODIFIER_ALT,          XK_8,           pomelo_ws_move_key, {.i = 7} },
	{ MODKEY,                           XK_9,           pomelo_ws_goto_key, {.i = 8} },
	{ MODKEY|WLR_MODIFIER_ALT,          XK_9,           pomelo_ws_move_key, {.i = 8} },
	{ MODKEY|WLR_MODIFIER_SHIFT,        XK_r,           pomelo_restart,    {0} },
	{ MODKEY|WLR_MODIFIER_SHIFT,        XK_q,           pomelo_quit,       {0} },
	{ 0, XF86XK_AudioRaiseVolume, pomelo_spawn, {.s = "pactl set-sink-mute @DEFAULT_SINK@ 0; pactl set-sink-volume @DEFAULT_SINK@ +5%"} },
	{ 0, XF86XK_AudioLowerVolume, pomelo_spawn, {.s = "pactl set-sink-volume @DEFAULT_SINK@ -5%"} },
	{ 0, XF86XK_AudioMute,        pomelo_spawn, {.s = "pactl set-sink-mute @DEFAULT_SINK@ toggle"} },
};
