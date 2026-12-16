/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Pomelo 的 Wayland compositor（取代 Xorg＋picom＋pomelo-wm，見 docs 的分期計畫）
 * M1：空桌面 + 內嵌 XWayland。
 * M2（目前範圍）：視窗管理對齊 pomelo-wm——移動/縮放、最小化/縮放鍵/全螢幕、左右半邊、
 *   Alt-Tab 循環、總覽、多螢幕、面板保留區（用 override_redirect+strut_partial 簡化判斷，
 *   正式的 layer-shell 等價物是 M4）。陰影/淡出（M3）、pomelo-dm 串接（M5）還沒做。 */
#ifndef POMELO_COMPOSITOR_H
#define POMELO_COMPOSITOR_H

#define WLR_USE_UNSTABLE
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/box.h>
#include <wlr/xwayland.h>
#include <xkbcommon/xkbcommon.h>

#define MAXMONS 16
#define MAXDOCKS 16
#define ROUND_ROWS 16   /* 下方圓角最多切幾列（corner_r - border_w 不能超過） */

/* 一個螢幕的可用範圍，取代 pomelo-wm 的 Rect/mons[]（直接讀 wlr_output_layout，不用 XRandR） */
typedef struct { int x, y, w, h; } Rect;

enum pomelo_cursor_mode { POMELO_CURSOR_PASSTHROUGH, POMELO_CURSOR_MOVE, POMELO_CURSOR_RESIZE };

#define EDGE_L 1
#define EDGE_R 2
#define EDGE_T 4
#define EDGE_B 8

struct pomelo_dock {
	struct wl_list link;
	struct wlr_xwayland_surface *xsurface;   /* override_redirect + 非空 strut_partial */
	long strut[12];
};

struct pomelo_server {
	struct wl_display *wl_display;
	struct wl_event_loop *wl_event_loop;
	struct wlr_backend *backend;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_compositor *compositor;

	struct wlr_output_layout *output_layout;
	struct wlr_scene *scene;
	struct wlr_scene_output_layout *scene_layout;
	struct wl_list outputs;        /* pomelo_output.link */
	struct wl_listener new_output;

	Rect mons[MAXMONS];
	int nmons, pmon;                /* pmon：主要顯示器在 mons[] 的索引 */

	struct wlr_seat *seat;
	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *xcursor_mgr;
	struct wl_listener cursor_motion;
	struct wl_listener cursor_motion_absolute;
	struct wl_listener cursor_button;
	struct wl_listener cursor_axis;
	struct wl_listener cursor_frame;
	struct wl_listener new_input;
	struct wl_listener request_cursor;
	struct wl_listener request_set_selection;
	struct wl_list keyboards;      /* pomelo_keyboard.link */

	struct wlr_virtual_keyboard_manager_v1 *virtual_keyboard_mgr;
	struct wl_listener new_virtual_keyboard;
	struct wlr_virtual_pointer_manager_v1 *virtual_pointer_mgr;
	struct wl_listener new_virtual_pointer;

	/* 互動式移動/縮放：wlroots 是事件驅動，不能像 pomelo-wm 那樣在 for(;;) 裡等 X 事件，
	 * 只能記住「正在拖哪個視窗」，後續的 cursor_motion/cursor_button 事件照這個狀態處理 */
	enum pomelo_cursor_mode cursor_mode;
	struct pomelo_view *grabbed_view;
	double grab_x, grab_y;                  /* 按下時指標相對視窗左上角的位移（移動用） */
	double grab_start_x, grab_start_y;      /* 按下時指標的絕對位置（縮放算 delta 用） */
	int grab_edges;                          /* 縮放用：EDGE_* */
	int grab_ox, grab_oy, grab_ow, grab_oh;  /* 按下時的視窗幾何（縮放用） */

	/* 總覽（overview）：事件驅動，不能用 pomelo-wm 那種 for(;;) 等事件的寫法，
	 * 用這組狀態記住「正在總覽中」跟每個視窗原本的位置，等點擊/按鍵事件再處理 */
	int overview_active;            /* 桌面總覽開著（workspace.c） */
	int ws_count, ws_cur;           /* 多桌面：桌面數量與目前的桌面（編號從 0 開始），見 workspace.c */

	/* 原生 Wayland 程式（xdg-shell，0.40 起）：一般視窗跟 XWayland 的視窗一樣進 views、一樣的外框與焦點，
	 * 見 xdg.c；view.c 把兩種視窗的差異包起來 */
	struct wlr_xdg_shell *xdg_shell;
	struct wl_listener new_xdg_surface;
	struct wlr_xdg_decoration_manager_v1 *xdg_deco_mgr;
	struct wl_listener new_xdg_deco;

	struct wlr_xwayland *xwayland;
	struct wl_listener xwayland_ready;
	struct wl_listener xwayland_new_surface;
	xcb_atom_t net_wm_window_type_dock;   /* is_dock() 用，XWayland 就緒時查好，見 xwayland.c */
	xcb_atom_t net_wm_window_type_desktop;
	/* xwayland.c 自己的一條 X 連線（跟 wlroots 內部 xwm 那條分開）：收 _POMELO_ACTION、
	 * 寫 _POMELO_SPAWN。XWayland 還沒就緒或斷線時是 NULL。 */
	xcb_connection_t *xc;
	xcb_window_t x_root;
	xcb_atom_t action_atom, spawn_atom, utf8_string;
	struct wl_event_source *x_source;
	struct wlr_scene_tree *bg_tree;   /* 最底層的背景（素色＋每個螢幕一張漸層）；桌布視窗（desktop）擺在它正上方 */
	struct wlr_scene_rect *bg;        /* bg_tree 裡最底下的素色（漸層還沒畫好、螢幕之間的空隙） */
	struct wl_list views;          /* pomelo_view.link，焦點堆疊，最前面是目前選中的 */
	struct pomelo_view *sel;       /* 目前有 focus 的視窗，NULL = 沒有 */

	struct wl_list docks;          /* pomelo_dock.link，面板/Dock，見 struct pomelo_dock */

	int ready_fd;   /* -1 = 沒有人要等；就緒時寫一個 byte 再關閉（給 pomelo-dm 用） */
	int running, do_restart;
	char **argv;

	/* ipc.c：給 pomelo-dm 的控制 socket（M5）。pomelo-dm 用這個查 Wayland socket 名稱／
	 * XWayland 的 :N，並在登入前後切換誰能連線（SETUID）。見 ipc.c 開頭的協定說明。 */
	char ipc_socket_path[256];
	struct wl_event_source *ipc_listen_source;
};

struct pomelo_output {
	struct wl_list link;
	struct pomelo_server *server;
	struct wlr_output *wlr_output;
	struct wlr_scene_output *scene_output;
	struct wl_listener frame;
	struct wl_listener destroy;
	struct wl_listener request_state;
	struct wlr_scene_buffer *bg;      /* 這個螢幕的背景漸層（跟開機畫面、登入畫面一樣） */
	int bg_w, bg_h;
};

struct pomelo_keyboard {
	struct wl_list link;
	struct pomelo_server *server;
	struct wlr_keyboard *wlr_keyboard;
	int is_virtual;                 /* 螢幕鍵盤、輸入法、wtype：配置由程式自己給，換配置時不動它 */
	struct wl_listener modifiers;
	struct wl_listener key;
	struct wl_listener destroy;
};

/* 一個管理中的視窗：一個已經 map 的、非 override-redirect 的 XWayland surface。
 * frame_tree 是整個外框（含裝飾），content_tree 是裡面的實際程式畫面。
 * override-redirect 的 surface（面板、選單、小柚……）也會建立 pomelo_view，但
 * decorated=0，不裝飾、不能被選取/移動，純粹顯示在原位置。 */
struct pomelo_view {
	struct wl_list link;
	struct pomelo_server *server;
	struct wlr_xwayland_surface *xsurface;   /* XWayland 的視窗；跟 xdg 二選一 */
	struct wlr_xdg_toplevel *xdg;            /* 原生 Wayland 的視窗（xdg-shell） */
	int csd;                                 /* 程式自己畫標題列與陰影（GTK4 等）：不加 Pomelo 的外框 */
	struct wlr_xdg_toplevel_decoration_v1 *xdg_deco;
	struct wl_listener deco_request_mode, deco_destroy;
	struct wl_listener request_move, request_resize, set_app_id, xdg_commit;

	struct wlr_scene_tree *frame_tree;    /* 只在 mapped 狀態下非 NULL；minimized 時 disabled */
	struct wlr_scene_tree *content_tree;  /* frame_tree 的子節點，放實際畫面 */
	struct wlr_scene_tree *popup_tree;    /* 原生程式的彈出選單：外框裡最上層（不然下方圓角的細條、標題列會蓋住選單），
	                                         位置跟 content_tree 一樣 */
	struct wlr_scene_rect *border_rect;   /* decorated 才有：左右邊框（圓角以外的部分，總覽時整個外框） */
	struct wlr_scene_rect *border_bottom; /* decorated 才有：底邊（兩個圓角中間） */
	struct wlr_scene_buffer *corner[2];   /* decorated 才有：左下、右下圓角 */
	struct wlr_scene_tree *strip_tree;    /* decorated 才有：程式畫面最下面幾列切成的細條，排成下方圓角 */
	struct wlr_scene_buffer *strip[ROUND_ROWS];
	struct wl_listener commit;            /* 程式畫面更新時，細條跟著換（見 deco.c） */
	struct wlr_scene_buffer *deco_buffer; /* decorated 才有：標題列（含上方圓角） */
	struct wlr_scene_tree *shadow_tree;   /* decorated 才有：陰影（九宮格，見 effects.c），picom.conf 的等價物 */
	struct wlr_scene_buffer *shadow[9];
	double opacity;                       /* 0..1，淡入動畫用 */
	struct wl_event_source *fade_timer;

	int decorated;                 /* !override_redirect && 不是面板 */
	int dock;                      /* _NET_WM_WINDOW_TYPE_DOCK（選單列、Dock、小柚）：不加外框、位置照程式要求 */
	int desktop;                   /* _NET_WM_WINDOW_TYPE_DESKTOP（pomelo-panel 畫的桌布）：永遠在最底層、不給焦點 */
	int x, y, w, h;                /* 內容區位置/大小（不含外框），跟 pomelo-wm 的 Client 一致 */
	int sx, sy, sw, sh;             /* 縮放/全螢幕前的位置，給 zoom/fullscreen 復原用 */
	int ov_w, ov_h;                 /* 總覽中程式畫面縮成的大小（0 = 不在總覽） */
	int want_focus;                 /* 還沒 map 就要求焦點（_NET_ACTIVE_WINDOW）：map 時再給 */
	int minimized, zoomed, fullscreen;
	int ws;                         /* 所在的桌面（0 起算）；只有 decorated 的視窗受桌面管理 */
	int sticky;                     /* 在所有桌面顯示 */
	int hover, pressed;             /* 標題列按鈕的游標狀態：-1 或 0/1/2（關閉/縮小/放大） */
	unsigned long seq;              /* manage 順序，_NET_CLIENT_LIST 風格排序用 */
	xcb_window_t xproxy;            /* 原生視窗在 X 那邊的替身（給 X 的面板、Dock 看），見 xbridge.c */
	int xorigin[2], xorigin_set;     /* 上次寫到替身上的畫面位置（沒變就不再寫，免得一直叫醒面板） */
	struct wlr_foreign_toplevel_handle_v1 *ftl;   /* 視窗清單協定裡的這個視窗（foreign.c） */
	struct wlr_output *ftl_output;
	struct wl_listener ftl_activate, ftl_minimize, ftl_maximize, ftl_fullscreen, ftl_close;

	struct wl_listener destroy;
	struct wl_listener request_configure;
	struct wl_listener request_fullscreen;
	struct wl_listener request_minimize;
	struct wl_listener request_maximize;
	struct wl_listener request_activate;
	struct wl_listener associate;
	struct wl_listener dissociate;
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener set_title;
	struct wl_listener set_geometry;
	struct wl_listener set_strut_partial;
};

/* 跟 pomelo-wm/config.h 一樣的小工具型別 */
typedef union { int i; const void *v; const char *s; } Arg;
typedef struct { unsigned int mod; xkb_keysym_t sym; void (*fn)(const Arg *); Arg arg; } Key;

void pomelo_signal_ready(struct pomelo_server *server);

void pomelo_new_output(struct wl_listener *listener, void *data);
void pomelo_sync_mons(struct pomelo_server *server);
void pomelo_output_bg_update(struct pomelo_server *server);

void pomelo_seat_init(struct pomelo_server *server);
void pomelo_cursor_refresh(struct pomelo_server *server);   /* 滑鼠沒動也重新算它在誰上面 */
void pomelo_handle_new_input(struct pomelo_server *server, struct wlr_input_device *device);
void pomelo_begin_interactive(struct pomelo_view *view, enum pomelo_cursor_mode mode, int edges);
void pomelo_keymap_set(struct pomelo_server *server, const char *const rmlvo[5]);

/* view.c：XWayland 視窗與原生 Wayland 視窗共用的操作 */
struct wlr_surface *pomelo_view_surface(struct pomelo_view *v);
const char *pomelo_view_title(struct pomelo_view *v);
const char *pomelo_view_class(struct pomelo_view *v);
int pomelo_view_is_child_of(struct pomelo_view *v, struct pomelo_view *parent);
void pomelo_view_configure(struct pomelo_view *v);
void pomelo_view_set_fullscreen(struct pomelo_view *v, int on);
void pomelo_view_set_maximized(struct pomelo_view *v, int on);
void pomelo_view_set_minimized(struct pomelo_view *v, int on);
void pomelo_view_activate(struct pomelo_view *v, int on);
void pomelo_view_close(struct pomelo_view *v);
void pomelo_view_stack(struct pomelo_view *v, int above);
void pomelo_place_initial(struct pomelo_view *v);
void pomelo_view_geo_offset(struct pomelo_view *v, int *gx, int *gy);
void pomelo_view_teardown(struct pomelo_view *v);

/* xdg.c */
void pomelo_xdg_init(struct pomelo_server *server);
void pomelo_popup_track(struct wlr_xdg_popup *popup);   /* 有 grab 的 popup：出現時給鍵盤焦點、收掉還回去 */
void pomelo_set_zoom(struct pomelo_view *v, int on);

void pomelo_xwayland_init(struct pomelo_server *server);
void pomelo_xwayland_finish(struct pomelo_server *server);
/* 結束時拆掉各模組掛在全域物件上的監聽器（在 wl_display_destroy 之前呼叫） */
void pomelo_layers_finish(void);
void pomelo_lock_finish(void);
void pomelo_xbridge_finish(void);
void pomelo_xdg_finish(struct pomelo_server *server);
void pomelo_protocols_finish(void);
void pomelo_outmgr_finish(void);
void pomelo_textinput_finish(void);
void pomelo_seat_finish(struct pomelo_server *server);
void pomelo_x_spawn(struct pomelo_server *server, const char *cmd);
void pomelo_x_spawn_clear(struct pomelo_server *server);

/* xbridge.c：原生 Wayland 視窗與 X11 桌面程式（面板、Dock、pomelo-power）之間的橋 */
void pomelo_xbridge_init(struct pomelo_server *server);
void pomelo_xbridge_setup(struct pomelo_server *server);
void pomelo_xbridge_reset(struct pomelo_server *server);
int pomelo_xbridge_is_holder(xcb_window_t w);
void pomelo_xbridge_map(struct pomelo_view *v);
void pomelo_xbridge_unmap(struct pomelo_view *v);
void pomelo_xbridge_update(struct pomelo_view *v);
void pomelo_xbridge_moved(struct pomelo_view *v);
void pomelo_xbridge_focus(struct pomelo_server *server);
int pomelo_xbridge_message(struct pomelo_server *server, xcb_client_message_event_t *cm);
void pomelo_xbridge_activity(struct pomelo_server *server);

/* kbgrab.c：X 程式搶鍵盤（鎖定畫面等）時，鍵盤焦點固定在它身上 */
void pomelo_kbgrab_init(struct pomelo_server *server);
struct wlr_surface *pomelo_kbgrab_surface(void);
const struct wl_global *pomelo_kbgrab_global(void);

/* textinput.c：原生程式的輸入法（text-input-v3 ↔ input-method-v2） */
void pomelo_textinput_init(struct pomelo_server *server);
int pomelo_im_key(struct wlr_keyboard *kb, struct wlr_keyboard_key_event *ev);
int pomelo_im_modifiers(struct wlr_keyboard *kb);
void pomelo_im_reposition(void);

/* protocols.c：剪貼簿、游標形狀、要求到前景、滑鼠鎖定、快捷鍵交給程式…（0.40） */
void pomelo_protocols_init(struct pomelo_server *server);
int pomelo_pointer_motion(uint32_t time_msec, double *dx, double *dy, double ux, double uy);
int pomelo_shortcuts_inhibited(void);
void pomelo_privileged(const struct wl_global *g);

/* layer.c：原生的面板、桌布、通知、選區工具（layer-shell） */
void pomelo_layers_init(struct pomelo_server *server);
void pomelo_layers_arrange(void);
void pomelo_layers_restack(struct wlr_scene_node *above);
void pomelo_layers_fullscreen_above(struct wlr_scene_node *n);
void pomelo_layers_output_gone(struct wlr_output *o);
void pomelo_layers_click(struct wlr_surface *s);
struct wlr_surface *pomelo_layers_kb_surface(void);
Rect pomelo_layers_usable(int mon, Rect r);

/* foreign.c：視窗清單協定（第三方工作列、之後原生的面板） */
void pomelo_ftl_init(struct pomelo_server *server);
void pomelo_ftl_map(struct pomelo_view *v);
void pomelo_ftl_unmap(struct pomelo_view *v);
void pomelo_ftl_update(struct pomelo_view *v);
void pomelo_ftl_moved(struct pomelo_view *v);
void pomelo_ftl_focus(struct pomelo_server *server);
void pomelo_ftl_output_gone(struct wlr_output *o);

/* ipc.c */
void pomelo_ipc_init(struct pomelo_server *server, const char *socket_path);

/* manage.c：幾何、焦點、動作（給 config.h 的 Key[] 用），以及 workarea 計算 */
int pomelo_bw(struct pomelo_view *v);
int pomelo_th(struct pomelo_view *v);
int pomelo_fw(struct pomelo_view *v);
int pomelo_fh(struct pomelo_view *v);
Rect pomelo_workarea(struct pomelo_server *server, int mon);
int pomelo_mon_at(struct pomelo_server *server, int x, int y);
int pomelo_pointer_mon(struct pomelo_server *server);
void pomelo_apply_geom(struct pomelo_view *v);
void pomelo_set_fullscreen(struct pomelo_view *v, int on);
void pomelo_set_minimized(struct pomelo_view *v, int on);
void pomelo_focus(struct pomelo_server *server, struct pomelo_view *view);
void pomelo_activate_view(struct pomelo_view *v);
void pomelo_keyboard_fallback(struct pomelo_server *server);
void pomelo_restack(struct pomelo_server *server);
void pomelo_view_at(struct pomelo_server *server, double lx, double ly,
                     struct pomelo_view **view_out, struct wlr_surface **surface_out, double *sx, double *sy);

void pomelo_spawn(const Arg *a);

/* lock.c：螢幕鎖定（ext-session-lock，compositor 保證鎖住） */
struct wlr_keyboard_key_event;
struct wlr_pointer_axis_event;
void pomelo_lock_init(struct pomelo_server *s);
int pomelo_xdnd_message(struct pomelo_server *s, xcb_client_message_event_t *cm);   /* xdnd.c：X 程式 → 原生程式的拖放橋 */
int pomelo_xdnd_event(struct pomelo_server *s, xcb_generic_event_t *ev);
int pomelo_xdnd_pointer(struct pomelo_server *s, uint32_t time_msec);
void pomelo_xdnd_released(struct pomelo_server *s);
void pomelo_xdnd_setup(struct pomelo_server *s);
void pomelo_xdnd_reset(void);
int pomelo_xdnd_is_proxy(xcb_window_t w);
int pomelo_xdnd_bridging(void);
int pomelo_drag_active(void);           /* 拖放進行中（seat.c） */
int pomelo_locked(void);                 /* 畫面鎖著（鎖定程式當掉、還沒重開時也算） */
void pomelo_lock_raise(void);            /* 每一格畫面前：鎖定畫面拉回最上層 */
void pomelo_lock_key(struct wlr_keyboard *kb, struct wlr_keyboard_key_event *e);   /* 鎖定中的按鍵直接給鎖定畫面 */
void pomelo_lock_modifiers(struct wlr_keyboard *kb);
void pomelo_lock_pointer(uint32_t time);
void pomelo_lock_button(uint32_t time, uint32_t button, uint32_t state);
void pomelo_lock_axis(struct wlr_pointer_axis_event *e);
void pomelo_lock_frame(void);
void pomelo_lock_outputs_changed(void);  /* 螢幕插拔、改解析度（pomelo_sync_mons） */
void pomelo_xbridge_locked(struct pomelo_server *s, pid_t pid);
void pomelo_xbridge_stack(struct pomelo_server *s);

/* outmgr.c：螢幕電源（閒置關螢幕）與顯示器設定（wlr-output-management） */
void pomelo_outmgr_init(struct pomelo_server *s);
void pomelo_outmgr_update(void);   /* 螢幕插拔、改了設定（pomelo_sync_mons） */
void pomelo_power_wake(void);      /* 有輸入：關掉的螢幕亮回來 */   /* 視窗順序或範圍變了：稍後更新 _POMELO_WL_STACK（截圖點選視窗用） */   /* XWayland 根視窗的 _POMELO_LOCKED（0 = 拿掉） */
void pomelo_killclient(const Arg *a);
void pomelo_minimize(const Arg *a);
void pomelo_zoom(const Arg *a);
void pomelo_unzoom(const Arg *a);
void pomelo_tile(const Arg *a);
void pomelo_togglefs(const Arg *a);
void pomelo_cycle(const Arg *a);
void pomelo_overview(const Arg *a);                       /* 桌面總覽（workspace.c） */
void pomelo_overview_cancel(struct pomelo_server *server);
void pomelo_restart(const Arg *a);
void pomelo_quit(const Arg *a);

void pomelo_manage_init(struct pomelo_server *server);

/* workspace.c：多桌面（虛擬桌面）、桌面總覽、視窗右鍵選單、觸控板手勢、EWMH、自訂協定 */
void pomelo_ws_init(struct pomelo_server *server);
void pomelo_ws_finish(void);
int pomelo_ws_visible(struct pomelo_view *v);             /* 在目前的桌面上看得到（不含最小化） */
void pomelo_ws_view_map(struct pomelo_view *v);           /* 新視窗 map：落在目前的桌面（對話框跟著主視窗） */
void pomelo_ws_view_gone(struct pomelo_view *v);
void pomelo_ws_refresh(struct pomelo_view *v);            /* 依桌面與最小化狀態決定畫面上顯不顯示 */
void pomelo_ws_goto(int n, struct pomelo_view *prefer);   /* 切到第 n 桌（prefer：切過去後要拿焦點的視窗） */
void pomelo_ws_step(const Arg *a);                        /* .i = -1／+1 */
void pomelo_ws_goto_key(const Arg *a);                    /* .i = 桌面編號 */
void pomelo_ws_move_key(const Arg *a);                    /* .i = 桌面編號：把目前視窗移過去 */
void pomelo_ws_move_step(const Arg *a);                   /* .i = -1／+1 */
void pomelo_ws_move(struct pomelo_view *v, int n, int follow);
void pomelo_ws_sticky(struct pomelo_view *v, int mode);   /* 0 取消、1 設定、2 切換 */
int pomelo_ws_add(void);
int pomelo_ws_remove(int n);
int pomelo_ws_alt_tab_all(void);
void pomelo_ws_open_view_menu(struct pomelo_view *v, double x, double y);
int pomelo_ws_pointer_motion(double x, double y);         /* 總覽／選單開著時吃掉滑鼠移動 */
int pomelo_ws_pointer_button(uint32_t button, int pressed, double x, double y);
int pomelo_ws_pointer_axis(double dy);
int pomelo_ws_key(xkb_keysym_t sym, unsigned mods);                      /* 總覽／選單開著時吃掉按鍵 */
void pomelo_ws_stack_fix(void);                           /* pomelo_restack 之後：總覽、選單拉回最上層 */
void pomelo_ws_x_setup(struct pomelo_server *s);          /* XWayland 就緒：EWMH 屬性 */
void pomelo_ws_x_view(struct pomelo_view *v);             /* 把 _NET_WM_DESKTOP 寫到這個視窗 */
int pomelo_ws_x_message(struct pomelo_server *s, xcb_client_message_event_t *cm);
void pomelo_ws_conf_user(uid_t uid);                      /* 登入：改讀這個使用者的設定 */
void pomelo_ws_swipe_begin(int fingers);
void pomelo_ws_swipe_update(double dx, double dy);
void pomelo_ws_swipe_end(int cancelled);
void pomelo_ws_x_root(void);
void pomelo_ws_set_count_internal(int n);
void pomelo_ws_notify_window(struct pomelo_view *v);      /* 視窗清單 handle 剛建好：告訴自訂協定的客戶端它在哪個桌面 */
struct pomelo_view *pomelo_ws_pick(void);                 /* 目前桌面上該拿焦點的視窗（最近用過的） */
void pomelo_layers_raise_top(void);
const char *pomelo_tr(const char *s);                     /* 介面翻譯（讀 libpomelo 的 i18n 檔） */
#define _(s) pomelo_tr(s)
#define N_(s) (s)

/* deco.c */
void pomelo_deco_create(struct pomelo_view *v);
void pomelo_deco_destroy(struct pomelo_view *v);
void pomelo_deco_remove(struct pomelo_view *v);
void pomelo_deco_redraw(struct pomelo_view *v);
void pomelo_frame_layout(struct pomelo_view *v);
void pomelo_frame_overview(struct pomelo_view *v, int w, int h);
void pomelo_frame_set_opacity(struct pomelo_view *v, double o);
struct wlr_scene_buffer *pomelo_content_buffer(struct pomelo_view *v);
int pomelo_strip_surface_at(struct pomelo_view *v, struct wlr_scene_node *node, double lx, double ly,
                            struct wlr_surface **surface, double *sx, double *sy);
int pomelo_deco_btn_at(struct pomelo_view *v, int x, int y);
struct wlr_buffer *pomelo_cairo_to_buffer(void *cairo_surface);

/* effects.c：picom.conf 的等價物——陰影、淡入。M3 範圍不做淡出（需要先把最後一幀畫面
 * 另存成獨立 buffer 才能在 client 消失後繼續顯示，留作之後加強） */
void pomelo_shadow_refresh(struct pomelo_view *v);
void pomelo_fade_in(struct pomelo_view *v);
void pomelo_fade_cancel(struct pomelo_view *v);

#endif
