/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-dm 的控制 socket（M5）。跟 pomelo-dm 既有的 POMELO_DM_FD 協定一樣的風格：
 * SOCK_SEQPACKET，每則訊息用 \0 分隔欄位。
 *
 *   pomelo-dm → 這裡：INFO                      → 回 "OK\0<wayland socket 名稱>\0<XWayland :N>\0<X11 socket 路徑>"
 *               SETUID <uid>                   → 把 Wayland socket 檔與 X11 socket 檔 chown+chmod 0600 給 <uid>，
 *                                                 並且把這個 uid 加進 XWayland 的 SI:localuser 名單，回 "OK" 或 "ERR\0原因"
 *               USERSOCK <uid>                 → 在 /run/user/<uid> 裡再開一個 Wayland socket（0.40 起工作階段用這個），
 *                                                 回 "OK\0wayland-N" 或 "ERR\0原因"
 *
 * 只接受 root（或是跟我們同一個使用者，給 --test 巢狀測試用）送來的指令：用 SO_PEERCRED 核對，
 * 不是光靠檔案權限——socket 檔案本身開在 pomelo-dm 的 run_dir（它自己控制權限），這裡多一層確認。
 *
 * X11 認證（實測才發現原本的假設是錯的，見下）：wlroots 的 rootless XWayland 確實沒有傳
 * -auth／-ac 給 Xwayland（查過原始碼，xwayland/server.c 的 exec_xwayland 完全沒碰 auth），
 * 但這不代表「不需要認證」——Xwayland 自己預設仍然開著存取控制（沒有 -ac 的話就是開著），
 * 這層是 X11 協定層級的檢查，跟 /tmp/.X11-unix/X<N> 這個 socket 檔案的 Unix 權限是兩回事：
 * socket 權限只決定「connect() 能不能成功」，成功以後 Xwayland 還會再核對一次「這個連線的
 * peer UID 是不是跟 Xwayland 自己（也就是我們）同一個，或是 root」，不符合就以
 * "Authorization required, but no authorization protocol specified" 拒絕——pomelo-greeter
 * 刻意用沒有權限的帳號執行，UID 一定跟我們（root）不同，所以一定會被擋。
 * 修法不是另外管理一份 Xauthority cookie 檔，而是用 X11 本來就有的「SI:localuser:<帳號>」
 * 機制（ChangeHosts 協定請求，family=ServerInterpreted）明確把特定帳號加進 Xwayland 的信任
 * 名單，效果等同 `xhost +SI:localuser:<帳號>`；因為我們自己（pomelo-compositor）跟 Xwayland
 * 是同一個 UID（root）起的，我們發 ChangeHosts 一開始就有存取權，不需要先認證。 */
#define _GNU_SOURCE
#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <xcb/xcb.h>
#include "pomelo-compositor.h"

/* 把 uid 對應的帳號加進 Xwayland 的 SI:localuser 信任名單，讓這個帳號不需要 Xauthority
 * cookie 就能連線（詳見檔案開頭的說明）。失敗不當成致命錯誤：頂多那個帳號連不上畫面，
 * 不該連 Wayland socket 的 chown 都一起失敗。 */
static void grant_x11_access(struct pomelo_server *server, uid_t uid)
{
	if (!server->xwayland || !server->xwayland->server) return;
	struct passwd *pw = getpwuid(uid);
	if (!pw || !pw->pw_name[0]) return;

	xcb_connection_t *c = xcb_connect(server->xwayland->display_name, NULL);
	if (!c || xcb_connection_has_error(c)) { if (c) xcb_disconnect(c); return; }

	char addr[256];
	int name_len = snprintf(addr, sizeof addr, "localuser");
	size_t total = (size_t)name_len + 1 + strlen(pw->pw_name);
	if (total < sizeof addr) {
		memcpy(addr + name_len + 1, pw->pw_name, strlen(pw->pw_name));
		/* 用 checked 版本＋request_check 強制等伺服器真的處理完這個請求再斷線：
		 * xcb_change_hosts() 本身是非同步的，只 xcb_flush() 就馬上 xcb_disconnect()
		 * 會在請求送達但還沒處理完時就把連線關掉，伺服器往往直接丟棄——這是一開始
		 * 寫這段程式碼時踩到的坑，加好這一輪同步才會真的生效。 */
		xcb_void_cookie_t ck = xcb_change_hosts_checked(c, XCB_HOST_MODE_INSERT, XCB_FAMILY_SERVER_INTERPRETED,
				  (uint16_t)total, (const uint8_t *)addr);
		xcb_generic_error_t *e = xcb_request_check(c, ck);
		free(e);
	}
	xcb_disconnect(c);
}

static void reply(int fd, const char *s)
{
	if (send(fd, s, strlen(s), MSG_NOSIGNAL) < 0) { /* 對面可能已經斷線，不是致命錯誤 */ }
}

/* 把 Wayland socket 檔跟 XWayland 的 X11 socket 檔都 chown+chmod 0600 給 uid。
 * 兩個都是「一般檔案」的語意（AF_UNIX socket 在檔案系統上就是個特殊檔案），用 chown/chmod 即可。 */
static int setuid_sockets(struct pomelo_server *server, uid_t uid, char *errbuf, size_t errn)
{
	char wl_path[300];
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	snprintf(wl_path, sizeof wl_path, "%s/%s", runtime ? runtime : "/run/pomelo-dm",
		 getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "wayland-0");
	if (chown(wl_path, uid, (gid_t)-1) || chmod(wl_path, 0600)) {
		snprintf(errbuf, errn, "chown %s 失敗：%s", wl_path, strerror(errno));
		return -1;
	}
	if (server->xwayland && server->xwayland->server) {
		char x_path[64];
		snprintf(x_path, sizeof x_path, "/tmp/.X11-unix/X%d", server->xwayland->server->display);
		if (chown(x_path, uid, (gid_t)-1) || chmod(x_path, 0600)) {
			snprintf(errbuf, errn, "chown %s 失敗：%s", x_path, strerror(errno));
			return -1;
		}
	}
	return 0;
}

/* 使用者自己的 XDG_RUNTIME_DIR 裡的 Wayland socket（0.40 起程式直接用原生 Wayland）。
 * /run/pomelo-dm 裡那個 socket 使用者也連得到，但 snap 包的程式（Ubuntu 的 Firefox）被 AppArmor 限制只能連
 * $XDG_RUNTIME_DIR/wayland-*，Flatpak 也是照 $XDG_RUNTIME_DIR/$WAYLAND_DISPLAY 掛進沙箱，所以要開在這裡。
 * /run/user/<uid> 是 logind 在 pam_open_session 時才建立的，所以不能在 SETUID 時順便做。
 * 跟 libwayland 一樣用 .lock 檔避開別的 compositor 正在用的名字。登出後 logind 會把整個目錄刪掉；
 * 監聽中的 fd 沒辦法從 wl_display 拿掉，留著也連不到（檔案已經不在），每次登入多一個 fd 而已。 */
static int user_socket(struct pomelo_server *server, uid_t uid, char *name, size_t n, char *err, size_t errn)
{
	char dir[64];
	snprintf(dir, sizeof dir, "/run/user/%u", (unsigned)uid);
	struct stat st;
	if (stat(dir, &st) || !S_ISDIR(st.st_mode) || st.st_uid != uid) {
		snprintf(err, errn, "%s 不存在", dir);
		return -1;
	}
	for (int i = 0; i < 32; i++) {
		struct sockaddr_un a = { .sun_family = AF_UNIX };
		char lock[sizeof a.sun_path + 8];
		snprintf(a.sun_path, sizeof a.sun_path, "%s/wayland-%d", dir, i);
		snprintf(lock, sizeof lock, "%s.lock", a.sun_path);
		int lfd = open(lock, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0640);
		if (lfd < 0) continue;
		if (flock(lfd, LOCK_EX | LOCK_NB)) { close(lfd); continue; }   /* 別的 compositor 在用 */
		unlink(a.sun_path);
		int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 128) ||
		    chown(a.sun_path, uid, (gid_t)-1) || chmod(a.sun_path, 0600) || fchown(lfd, uid, (gid_t)-1) ||
		    wl_display_add_socket_fd(server->wl_display, fd)) {
			snprintf(err, errn, "%s：%s", a.sun_path, strerror(errno));
			if (fd >= 0) close(fd);
			unlink(a.sun_path);
			close(lfd);
			continue;
		}
		snprintf(name, n, "wayland-%d", i);   /* lfd 一直開著＝鎖著，直到 compositor 結束 */
		return 0;
	}
	return -1;
}

static void handle_client(struct pomelo_server *server, int fd)
{
	struct ucred cred;
	socklen_t cl = sizeof cred;
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cl) ||
	    (cred.uid != 0 && cred.uid != geteuid())) {
		reply(fd, "ERR\0不是信任的呼叫者");
		close(fd);
		return;
	}

	char buf[256];
	ssize_t n = recv(fd, buf, sizeof buf - 1, 0);
	if (n <= 0) { close(fd); return; }
	buf[n] = 0;

	if (!strcmp(buf, "INFO")) {
		char msg[512];
		const char *wl = getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "";
		const char *xd = server->xwayland ? server->xwayland->display_name : "";
		int x11_display = server->xwayland && server->xwayland->server ? server->xwayland->server->display : -1;
		int k = snprintf(msg, sizeof msg, "OK");
		k += snprintf(msg + k, sizeof msg - k, "%c%s", 0, wl);
		k += snprintf(msg + k, sizeof msg - k, "%c%s", 0, xd);
		k += snprintf(msg + k, sizeof msg - k, "%c%d", 0, x11_display);
		if (send(fd, msg, (size_t)k, MSG_NOSIGNAL) < 0) { /* 忽略：對面可能已斷線 */ }
	} else if (!strncmp(buf, "SETUID ", 7)) {
		uid_t uid = (uid_t)atoi(buf + 7);
		char err[200] = "";
		if (setuid_sockets(server, uid, err, sizeof err)) {
			char msg[256];
			int k = snprintf(msg, sizeof msg, "ERR");
			k += snprintf(msg + k, sizeof msg - k, "%c%s", 0, err);
			if (send(fd, msg, (size_t)k, MSG_NOSIGNAL) < 0) { }
		} else {
			grant_x11_access(server, uid);
			pomelo_ws_conf_user(uid);       /* 登入了：改讀這個使用者的設定（桌面數量、動畫…） */
			pomelo_x_spawn_clear(server);   /* 上一個帳號（例如登入畫面時）按的快捷鍵不要帶給下一個帳號 */
			reply(fd, "OK");
		}
	} else if (!strncmp(buf, "USERSOCK ", 9)) {
		char name[32], err[200] = "", msg[256];
		int k;
		if (user_socket(server, (uid_t)atoi(buf + 9), name, sizeof name, err, sizeof err) == 0)
			k = snprintf(msg, sizeof msg, "OK%c%s", 0, name);
		else
			k = snprintf(msg, sizeof msg, "ERR%c%s", 0, err);
		if (send(fd, msg, (size_t)k, MSG_NOSIGNAL) < 0) { }
	} else {
		reply(fd, "ERR\0不認得的指令");
	}
	close(fd);
}

static int ipc_readable(int fd, uint32_t mask, void *data)
{
	(void)mask;
	struct pomelo_server *server = data;
	int client = accept(fd, NULL, NULL);
	if (client >= 0) handle_client(server, client);
	return 0;
}

void pomelo_ipc_init(struct pomelo_server *server, const char *socket_path)
{
	if (!socket_path || !socket_path[0]) return;
	snprintf(server->ipc_socket_path, sizeof server->ipc_socket_path, "%s", socket_path);

	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	snprintf(addr.sun_path, sizeof addr.sun_path, "%s", socket_path);
	unlink(socket_path);
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0) { fprintf(stderr, "pomelo-compositor: 無法建立 IPC socket：%s\n", strerror(errno)); return; }
	if (bind(fd, (struct sockaddr *)&addr, sizeof addr) || listen(fd, 4)) {
		fprintf(stderr, "pomelo-compositor: 無法監聽 IPC socket %s：%s\n", socket_path, strerror(errno));
		close(fd);
		return;
	}
	chmod(socket_path, 0600);   /* 只有擁有者（通常是 root）能連線；再加上 SO_PEERCRED 核對 */
	server->ipc_listen_source = wl_event_loop_add_fd(server->wl_event_loop, fd, WL_EVENT_READABLE,
	                                                  ipc_readable, server);
}
