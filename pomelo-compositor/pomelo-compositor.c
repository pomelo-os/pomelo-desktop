/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-compositor — Pomelo 的 Wayland compositor，取代 Xorg＋picom＋pomelo-wm。
 *
 * M1（目前範圍）：開 output、起內嵌 XWayland，讓既有（Xlib）的 pomelo-* 程式原封不動
 * 當 X11 client 顯示跟互動。視窗管理／陰影淡出／面板保留區／pomelo-dm 串接是後續里程碑，
 * 細節見 /home/pake/.claude/plans/misty-riding-nautilus.md。
 *
 * 本機開發測試：有 $DISPLAY 或 $WAYLAND_DISPLAY 時 wlroots 會自動開一個巢狀視窗
 * （等同今天 pomelo-dm --test 用 Xephyr 的巢狀測試法），不用額外參數。
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "pomelo-compositor.h"
#include <wlr/backend/headless.h>
#include <wlr/util/log.h>

static int handle_term_signal(int sig, void *data)
{
	(void)sig;
	struct wl_display *display = data;
	wl_display_terminate(display);
	return 0;
}

void pomelo_signal_ready(struct pomelo_server *server)
{
	if (server->ready_fd < 0) return;
	char byte = 1;
	if (write(server->ready_fd, &byte, 1) < 0) {
		/* pomelo-dm 那端可能已經不在等了，不是致命錯誤 */
	}
	close(server->ready_fd);
	server->ready_fd = -1;
}

/* 沒有硬體 3D 加速時（VirtualBox、VMware、QEMU、Hyper-V 的虛擬顯示卡，或 UEFI／GRUB 留下的 simple-framebuffer）
 * wlroots 會用 GLES2 跑在 llvmpipe（軟體 OpenGL）上，這個組合下 XWayland 的視窗常常停在舊畫面，
 * 要等到別的視窗剛好更新才補上（選單列空白到下一分鐘、終端機後面的字不出來）。這時改用 pixman：
 * 純 CPU 的 2D 合成，在沒有 GPU 的機器上本來就比 llvmpipe 合適。
 * 判斷方式是「有沒有認得的硬體顯示卡驅動」，不是列舉虛擬顯示卡：認不得的一律走 pixman 比較安全。
 * 已經設了 WLR_RENDERER 就照使用者的。 */
static void pick_renderer(void)
{
	static const char *const hw[] = { "i915", "xe", "amdgpu", "radeon", "nouveau", "nvidia", "nvidia-drm",
	                                  "msm", "panfrost", "panthor", "lima", "v3d", "vc4", "etnaviv", "tegra",
	                                  "asahi", "powervr", NULL };
	if (getenv("WLR_RENDERER")) return;
	DIR *d = opendir("/sys/class/drm");
	if (!d) return;
	int real = 0;
	char seen[256] = "";
	struct dirent *e;
	while ((e = readdir(d))) {
		if (strncmp(e->d_name, "card", 4) || strchr(e->d_name, '-')) continue;   /* 只看 cardN，不看 cardN-HDMI-A-1 這類接頭 */
		char path[PATH_MAX], link[PATH_MAX];
		snprintf(path, sizeof path, "/sys/class/drm/%s/device/driver", e->d_name);
		ssize_t n = readlink(path, link, sizeof link - 1);
		if (n <= 0) continue;
		link[n] = 0;
		const char *drv = strrchr(link, '/') ? strrchr(link, '/') + 1 : link;
		for (int i = 0; hw[i]; i++) if (!strcmp(drv, hw[i])) real = 1;
		size_t l = strlen(seen);
		snprintf(seen + l, sizeof seen - l, "%s%s=%s", l ? " " : "", e->d_name, drv);
	}
	closedir(d);
	if (!real) {
		setenv("WLR_RENDERER", "pixman", 1);
		fprintf(stderr, "pomelo-compositor: 沒有硬體 3D 顯示卡（%s），畫面合成改用 pixman\n", seen);
	} else
		fprintf(stderr, "pomelo-compositor: 顯示卡 %s，用 GLES2\n", seen);
}

int main(int argc, char *argv[])
{
	struct pomelo_server server = { .ready_fd = -1 };
	server.argv = argv;
	const char *ipc_socket = NULL;

	/* --ready-fd N：就緒時寫一個 byte（取代 Xorg 的 SIGUSR1）
	 * --ipc-socket PATH：給 pomelo-dm 的控制 socket（查 Wayland/X11 socket、登入時 SETUID） */
	static const struct option opts[] = {
		{ "ready-fd",   required_argument, NULL, 'r' },
		{ "ipc-socket", required_argument, NULL, 'i' },
		{ "nested",     no_argument,       NULL, 'n' },  /* 目前無作用，wlroots 自動偵測巢狀環境 */
		{ 0, 0, 0, 0 },
	};
	int c;
	while ((c = getopt_long(argc, argv, "r:i:n", opts, NULL)) != -1) {
		switch (c) {
		case 'r': server.ready_fd = atoi(optarg); break;
		case 'i': ipc_socket = optarg; break;
		case 'n': break;
		default:
			fprintf(stderr, "用法：%s [--ready-fd N] [--ipc-socket PATH] [--nested]\n", argv[0]);
			return 1;
		}
	}

	wlr_log_init(WLR_INFO, NULL);

	server.wl_display = wl_display_create();
	server.wl_event_loop = wl_display_get_event_loop(server.wl_display);
	wl_event_loop_add_signal(server.wl_event_loop, SIGTERM, handle_term_signal, server.wl_display);
	wl_event_loop_add_signal(server.wl_event_loop, SIGINT, handle_term_signal, server.wl_display);

	pick_renderer();
	server.backend = wlr_backend_autocreate(server.wl_display, NULL);
	if (!server.backend) {
		fprintf(stderr, "pomelo-compositor: wlr_backend_autocreate 失敗\n");
		return 1;
	}
	server.renderer = wlr_renderer_autocreate(server.backend);
	wlr_renderer_init_wl_display(server.renderer, server.wl_display);
	server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
	server.compositor = wlr_compositor_create(server.wl_display, 5, server.renderer);
	wlr_subcompositor_create(server.wl_display);
	wlr_data_device_manager_create(server.wl_display);
	pomelo_privileged(wlr_screencopy_manager_v1_create(server.wl_display)->global);

	/* headless backend 預設沒有任何輸出；開發/測試時自己加一個，才有畫面可以用
	 * grim（wlr-screencopy protocol）截圖驗證效果，等同有真正螢幕的情況 */
	if (wlr_backend_is_headless(server.backend))
		wlr_headless_add_output(server.backend, 1920, 1080);

	server.output_layout = wlr_output_layout_create();
	server.scene = wlr_scene_create();
	server.scene_layout = wlr_scene_attach_output_layout(server.scene, server.output_layout);
	wlr_xdg_output_manager_v1_create(server.wl_display, server.output_layout);

	wl_list_init(&server.outputs);
	server.new_output.notify = pomelo_new_output;
	wl_signal_add(&server.backend->events.new_output, &server.new_output);

	/* 素色底：登入畫面跟桌布還沒畫出來前看到的就是這個。桌布由 pomelo-panel 畫成
	 * _NET_WM_WINDOW_TYPE_DESKTOP 視窗，擺在這層正上方（見 pomelo_restack）。 */
	float bg_color[4] = { 0.1f, 0.1f, 0.11f, 1.0f };
	server.bg_tree = wlr_scene_tree_create(&server.scene->tree);
	server.bg = wlr_scene_rect_create(server.bg_tree, 8192, 8192, bg_color);
	wlr_scene_node_set_position(&server.bg->node, -4096, -4096);
	wlr_scene_node_lower_to_bottom(&server.bg_tree->node);

	pomelo_manage_init(&server);
	pomelo_sync_mons(&server);
	pomelo_seat_init(&server);
	pomelo_kbgrab_init(&server);   /* 要在 XWayland 啟動前登記，它啟動時才看得到 */
	pomelo_xwayland_init(&server);
	pomelo_xdg_init(&server);   /* 原生 Wayland 程式（0.40 起） */
	pomelo_xbridge_init(&server);
	pomelo_lock_init(&server);
	pomelo_outmgr_init(&server);
	pomelo_textinput_init(&server);
	pomelo_protocols_init(&server);
	pomelo_layers_init(&server);
	pomelo_ws_init(&server);   /* 多桌面（要在座位、layer 之後） */
	pomelo_ftl_init(&server);   /* 原生的面板、通知、選區工具（layer-shell） */

	const char *socket = wl_display_add_socket_auto(server.wl_display);
	if (!socket) {
		fprintf(stderr, "pomelo-compositor: wl_display_add_socket_auto 失敗\n");
		return 1;
	}
	setenv("WAYLAND_DISPLAY", socket, true);
	pomelo_ipc_init(&server, ipc_socket);

	/* pomelo-dm-switch try 的 chvt 7 偶爾會跟 libseat 內建 seatd 自己的啟用程序時間點重疊
	 * （實測看到 seatd 把 client 標成 disabled 之後，libinput 緊接著去開裝置被全部拒絕，
	 * wlr_backend_start 因此失敗）——這個競爭通常一兩百毫秒內就會自己解開，失敗了先重試
	 * 幾次，不要整個行程直接退出讓 systemd 重新 fork 一份（既慢、又要重建一次所有狀態）。 */
	int backend_started = wlr_backend_start(server.backend);
	for (int tries = 0; !backend_started && tries < 5; tries++) {
		usleep(300000);
		backend_started = wlr_backend_start(server.backend);
	}
	if (!backend_started) {
		fprintf(stderr, "pomelo-compositor: wlr_backend_start 失敗\n");
		wl_display_destroy(server.wl_display);
		return 1;
	}

	fprintf(stderr, "pomelo-compositor: 就緒，WAYLAND_DISPLAY=%s\n", socket);
	if (!server.xwayland) pomelo_signal_ready(&server);  /* 沒有 XWayland 也不要卡住 pomelo-dm */

	wl_display_run(server.wl_display);

	if (server.ipc_socket_path[0]) unlink(server.ipc_socket_path);
	pomelo_xwayland_finish(&server);   /* 一定要在 wl_display_destroy_clients 之前，見 xwayland.c */
	wl_display_destroy_clients(server.wl_display);
	pomelo_layers_finish(); pomelo_lock_finish(); pomelo_xbridge_finish(); pomelo_xdg_finish(&server);
	pomelo_protocols_finish(); pomelo_outmgr_finish(); pomelo_textinput_finish(); pomelo_seat_finish(&server); pomelo_ws_finish();
	/* 先關後端（螢幕會一個個 destroy，output_destroy 還會動背景、layer、鎖定畫面的 scene 節點），
	 * 所以 scene 要留到後端關完才能拆；反過來拆會在結束時用到已釋放的節點而當掉（sway 也是這個順序） */
	wlr_backend_destroy(server.backend);
	wlr_scene_node_destroy(&server.scene->tree.node);
	wlr_output_layout_destroy(server.output_layout);
	wlr_allocator_destroy(server.allocator);
	wlr_renderer_destroy(server.renderer);
	wl_display_destroy(server.wl_display);

	if (server.do_restart) execvp(server.argv[0], server.argv);
	return 0;
}
