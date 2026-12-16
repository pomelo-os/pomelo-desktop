/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-network — Pomelo 網路設定
 *
 * 透過 nmcli 控制 NetworkManager：
 *   主畫面：實體網路卡（有線、Wi-Fi）的狀態；docker 等虛擬介面預設隱藏；
 *           Wi-Fi 開關、附近的網路（需要密碼時輸入）、加入隱藏網路
 *   點進網路卡：詳細資訊（IP、子網路遮罩、路由器、DNS、MAC），
 *           IPv4 設定（DHCP／手動）、DNS 伺服器、搜尋網域、IPv6、自動連線、連線／中斷、忘記這個網路
 *
 * 安全網：改 IP 很容易一改錯就連不上（遠端主機更是）。套用後 30 秒內沒有按「保留」就自動還原。
 * 指令都在背景依序執行，不會卡住畫面。
 *
 * VPN（0.40）：主畫面的「VPN」群組列出 NetworkManager 裡的 WireGuard／OpenVPN 連線，點進去開關連線、
 *   自動連線、「連上後所有流量走 VPN」、改名稱與 DNS、OpenVPN 的帳號密碼；右鍵選單：連線／中斷、編輯、刪除。
 *   匯入 WireGuard .conf、OpenVPN .ovpn（選檔或把檔案拖進視窗）。密碼一律不放命令列：
 *   存起來走 nmcli edit 的標準輸入，只連線不存走權限 0600 的 passwd-file（用完刪掉）。
 *   不做 L2TP／PPTP／IPsec。缺 NetworkManager-openvpn 時 OpenVPN 的項目灰掉，附「安裝」按鈕（pkexec）。
 * 企業 Wi-Fi（0.40）：掃描到的 SECURITY 有 802.1X（WPA-EAP）的網路，清單上有「企業」標示，點了開設定頁：
 *   EAP 方法（PEAP、TTLS）、階段 2（MSCHAPv2、PAP）、身分、密碼、匿名身分、CA 憑證（選檔、系統憑證，
 *   或「不驗證」——會警告並再問一次）。
 *
 * 檢查網路（0.40）：從近到遠一段一段查哪裡斷了（libpomelo 的健康檢查，見 pomelo-check.h），
 *   有修正方法的項目附按鈕（先問過才做）。pomelo-network --diagnose 直接打開這一頁。
 *
 * POMELO_NETWORK_DRYRUN=1：只顯示會執行的 nmcli 指令、不真的改（測試用）。
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <pomelo-check.h>
#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <signal.h>

typedef struct { char dev[64], type[32], state[64], conn[256], ip[64]; int virt; } Device;
typedef struct { char ssid[256], security[64]; int signal, inuse, known, ent; } Wifi;
enum { VPN_WG, VPN_OVPN, VPN_OTHER };
enum { VS_OFF, VS_BUSY, VS_ON };
typedef struct { char uuid[64], name[256]; int kind, state, autoconnect; } Vpn;

static Device devs[32];
static Wifi nets[64];
static int ndevs, nnets, wifi_on, have_nm = 1, has_wifi, show_virtual, dryrun;
static char known[64][256];
static int nknown;

static Vpn vpns[16];
static enum { A_NONE, A_VPN_TOGGLE, A_VPN_AUTO, A_VPN_EDIT, A_VPN_DEL, A_WIFI_CONNECT, A_WIFI_FORGET, A_DEV_OPEN, A_REFRESH } pend_act;
static int pend_idx;
static int nvpn, vpn_plugin = 1, wg_ok = 1;   /* NetworkManager-openvpn 裝了沒、核心有沒有 WireGuard */

static int pick = -1;              /* 選中、準備輸入密碼的網路 */
static char password[128];
static char status[512];

/* ------------------------------------------------------------------ */
/* 背景執行 nmcli：可以排好幾個指令依序執行，任何一個失敗就停           */
/* ------------------------------------------------------------------ */

#define QMAX 8
static char *queue[QMAX][40];
static char *queue_in[QMAX];       /* 送到標準輸入的內容（密碼用：不放命令列，ps 看不到） */
static char secret_file[160];      /* 給 nmcli passwd-file 用的暫存檔（權限 0600，在記憶體檔案系統，用完刪掉） */
static int qn, qi;
static pid_t job;
static int job_fd = -1;
static char job_out[1024];
static int job_len;
static void (*job_done)(int ok);

static void q_add(char *const argv[])
{
	if (qn >= QMAX) return;
	int k = 0;
	for (; argv[k] && k < 39; k++) queue[qn][k] = strdup(argv[k]);
	queue[qn][k] = NULL;
	queue_in[qn] = NULL;
	qn++;
}

/* 同 q_add，另外把 input 從標準輸入送給指令 */
static void q_add_in(char *const argv[], const char *input)
{
	int i = qn;
	q_add(argv);
	if (qn > i && input) queue_in[i] = strdup(input);
}

/* 把密碼寫成 nmcli passwd-file 的格式（一行「欄位:值」）；dry run 不真的建檔。回傳檔案路徑 */
static const char *make_secret_file(const char *key, const char *value)
{
	const char *dir = getenv("XDG_RUNTIME_DIR");
	if (!dir || !*dir) dir = "/dev/shm";
	snprintf(secret_file, sizeof secret_file, "%s/pomelo-network-XXXXXX", dir);
	if (dryrun) return secret_file;
	int fd = mkstemp(secret_file);
	if (fd < 0) { secret_file[0] = 0; return NULL; }
	fchmod(fd, 0600);
	char line[400];
	int n = snprintf(line, sizeof line, "%s:%s\n", key, value);
	if (n > 0 && write(fd, line, (size_t)n) != n) { close(fd); unlink(secret_file); secret_file[0] = 0; explicit_bzero(line, sizeof line); return NULL; }
	explicit_bzero(line, sizeof line);
	close(fd);
	return secret_file;
}

static void q_clear(void)
{
	for (int i = 0; i < qn; i++) {
		for (int k = 0; queue[i][k]; k++) free(queue[i][k]);
		if (queue_in[i]) { explicit_bzero(queue_in[i], strlen(queue_in[i])); free(queue_in[i]); queue_in[i] = NULL; }
	}
	if (secret_file[0] && !dryrun) unlink(secret_file);
	secret_file[0] = 0;
	qn = qi = 0;
}

static void q_start_next(void)
{
	char **argv = queue[qi];
	if (dryrun) {
		/* 只顯示指令 */
		size_t l = strlen(status);
		snprintf(status + l, sizeof status - l, "%s$", l ? "\n" : "");
		for (int k = 0; argv[k]; k++) { l = strlen(status); snprintf(status + l, sizeof status - l, " %s", argv[k]); }
		if (queue_in[qi]) {   /* 標準輸入的內容有密碼，只顯示有幾行 */
			int lines = 0;
			for (const char *c = queue_in[qi]; *c; c++) lines += *c == '\n';
			l = strlen(status);
			snprintf(status + l, sizeof status - l, " < （標準輸入 %d 行，內容不顯示）", lines);
		}
		fprintf(stderr, "pomelo-network（不執行）:");
		for (int k = 0; argv[k]; k++) fprintf(stderr, " %s", argv[k]);
		if (queue_in[qi]) fprintf(stderr, " < <標準輸入 %d 個位元組，內容不顯示>", (int)strlen(queue_in[qi]));
		fputc('\n', stderr);
		job = -2;   /* 假裝執行中，下一次 tick 完成 */
		return;
	}
	int fds[2], in[2] = { -1, -1 };
	if (pipe(fds)) { job = 0; return; }
	if (queue_in[qi] && pipe(in)) { close(fds[0]); close(fds[1]); job = 0; return; }
	signal(SIGCHLD, SIG_DFL);   /* 需要用 waitpid 取得結果 */
	signal(SIGPIPE, SIG_IGN);
	job = fork();
	if (job == 0) {
		if (in[0] >= 0) { dup2(in[0], 0); close(in[0]); close(in[1]); }
		dup2(fds[1], 1);
		dup2(fds[1], 2);
		close(fds[0]);
		setenv("LC_ALL", "C", 1);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(fds[1]);
	if (in[0] >= 0) {   /* 內容很短，一次寫得進管線 */
		close(in[0]);
		size_t l = strlen(queue_in[qi]);
		if (write(in[1], queue_in[qi], l) < 0) {}
		close(in[1]);
	}
	job_fd = fds[0];
	fcntl(job_fd, F_SETFL, O_NONBLOCK);
	job_len = 0;
}

static int busy(void) { return job != 0; }

/* 開始執行排好的指令；msg 顯示在畫面下方，done 在全部完成（或失敗）後呼叫 */
static void q_run(const char *msg, void (*done)(int ok))
{
	if (busy() || !qn) { q_clear(); return; }
	job_done = done;
	qi = 0;
	snprintf(status, sizeof status, "%s", dryrun ? "" : msg);
	q_start_next();
}

static void run_job(char *const argv[], const char *msg)
{
	if (busy()) return;
	q_clear();
	q_add(argv);
	q_run(msg, NULL);
}

/* ------------------------------------------------------------------ */
/* 讀取狀態                                                            */
/* ------------------------------------------------------------------ */

/* nmcli -t 的欄位用 : 分隔，值裡面的 : 會寫成 \: */
static int split(char *line, char **out, int max)
{
	int n = 0;
	char *w = line;
	out[n++] = w;
	for (char *r = line; *r; r++) {
		if (*r == '\\' && r[1]) { *w++ = *++r; continue; }
		if (*r == ':' && n < max) { *w++ = 0; out[n++] = w; continue; }
		*w++ = *r;   /* 欄位數到上限後，剩下的都屬於最後一欄 */
	}
	*w = 0;
	return n;
}

/* 執行 nmcli 取得輸出（引數不經過 shell） */
static char *nm_out(char *const argv[])
{
	int p[2];
	if (pipe(p)) return NULL;
	pid_t c = fork();
	if (c == 0) {
		dup2(p[1], 1);
		close(p[0]);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
		setenv("LC_ALL", "C", 1);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(p[1]);
	size_t cap = 4096, n = 0;
	char *buf = malloc(cap);
	ssize_t r;
	while (buf && (r = read(p[0], buf + n, cap - n - 1)) > 0) {
		n += (size_t)r;
		if (n + 1 >= cap) { char *nb = realloc(buf, cap *= 2); if (!nb) break; buf = nb; }
	}
	close(p[0]);
	waitpid(c, NULL, 0);
	if (buf) buf[n] = 0;
	return buf;
}

/* docker、虛擬機、VPN 等不是實體網路卡的介面 */
static int is_virtual(const char *dev, const char *type, const char *state)
{
	static const char *pre[] = { "veth", "docker", "br-", "virbr", "vnet", "tap", "tun", "zt", "lxc", "lxd", "podman", "cni", "flannel", "vmnet", "vboxnet", "wg" };
	for (unsigned i = 0; i < LEN(pre); i++) if (!strncmp(dev, pre[i], strlen(pre[i]))) return 1;
	if (strstr(state, "externally")) return 1;   /* 別的程式（例如 docker）自己管的 */
	return strcmp(type, "ethernet") && strcmp(type, "wifi");
}

/* VPN 種類（service-type）不會變：查過的記起來；WireGuard 模組只查一次。兩者都跟著狀態快照走 */
static struct { char uuid[64]; int kind; } kind_cache[32];
static int nkind_cache, wg_checked;
static void rf_cancel(void);

static void refresh(void)
{
	rf_cancel();   /* 同步的重新整理一定比還在跑的背景那份新 */
	if (!pm_have("nmcli")) { have_nm = 0; return; }
	char *a1[] = { "nmcli", "-t", "-f", "DEVICE,TYPE,STATE,CONNECTION", "device", NULL };
	char *t = nm_out(a1);
	ndevs = 0;
	has_wifi = 0;
	char *save = NULL;
	for (char *l = t ? strtok_r(t, "\n", &save) : NULL; l && ndevs < (int)LEN(devs); l = strtok_r(NULL, "\n", &save)) {
		char *f[4];
		if (split(l, f, 4) < 4) continue;
		if (!strcmp(f[1], "loopback") || !strncmp(f[1], "wifi-p2p", 8)) continue;
		Device *d = &devs[ndevs++];
		snprintf(d->dev, sizeof d->dev, "%s", f[0]);
		snprintf(d->type, sizeof d->type, "%s", f[1]);
		snprintf(d->state, sizeof d->state, "%s", f[2]);
		snprintf(d->conn, sizeof d->conn, "%s", f[3]);
		d->ip[0] = 0;
		d->virt = is_virtual(d->dev, d->type, d->state);
		if (!strcmp(d->type, "wifi")) has_wifi = 1;
	}
	free(t);
	for (int i = 0; i < ndevs; i++) {
		if (strncmp(devs[i].state, "connected", 9) || devs[i].virt) continue;
		char *a[] = { "nmcli", "-g", "IP4.ADDRESS", "device", "show", devs[i].dev, NULL };
		char *ip = nm_out(a);
		if (ip) { ip[strcspn(ip, "\n|")] = 0; snprintf(devs[i].ip, sizeof devs[i].ip, "%s", ip); free(ip); }
	}
	char *a2[] = { "nmcli", "radio", "wifi", NULL };
	t = nm_out(a2);
	wifi_on = t && !strncmp(t, "enabled", 7);
	free(t);

	/* 已儲存的 Wi-Fi（不需要再輸入密碼） */
	char *a3[] = { "nmcli", "-t", "-f", "NAME,UUID,TYPE,AUTOCONNECT", "connection", "show", NULL };
	t = nm_out(a3);
	nknown = 0;
	nvpn = 0;
	save = NULL;
	for (char *l = t ? strtok_r(t, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
		char *f[4];
		if (split(l, f, 4) < 4) continue;
		if (strstr(f[2], "wireless") && nknown < 64) snprintf(known[nknown++], sizeof known[0], "%s", f[0]);
		else if ((!strcmp(f[2], "wireguard") || !strcmp(f[2], "vpn")) && nvpn < (int)LEN(vpns)) {
			Vpn *v = &vpns[nvpn++];
			memset(v, 0, sizeof *v);
			snprintf(v->name, sizeof v->name, "%s", f[0]);
			snprintf(v->uuid, sizeof v->uuid, "%s", f[1]);
			v->kind = !strcmp(f[2], "wireguard") ? VPN_WG : VPN_OTHER;   /* vpn 的種類下面再查 */
			v->autoconnect = !strcmp(f[3], "yes");
		}
	}
	free(t);
	if (nvpn) {
		/* 狀態：VPN 的種類（service-type 結尾是 openvpn 才是 OpenVPN）與有沒有連著 */
		char *a5[] = { "nmcli", "-t", "-f", "UUID,STATE", "connection", "show", "--active", NULL };
		t = nm_out(a5);
		save = NULL;
		for (char *l = t ? strtok_r(t, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
			char *f[2];
			if (split(l, f, 2) < 2) continue;
			for (int i = 0; i < nvpn; i++)
				if (!strcmp(vpns[i].uuid, f[0])) vpns[i].state = !strcmp(f[1], "activated") ? VS_ON : !strcmp(f[1], "activating") ? VS_BUSY : VS_OFF;
		}
		free(t);
		/* 種類（service-type）不會變：查過的記在 kind_cache，之後每 5 秒的刷新不用再為每個 VPN 開一個 nmcli 子行程 */
		for (int i = 0; i < nvpn; i++) {
			if (vpns[i].kind != VPN_OTHER) continue;
			int hit = 0;
			for (int k = 0; k < nkind_cache; k++)
				if (!strcmp(kind_cache[k].uuid, vpns[i].uuid)) { vpns[i].kind = kind_cache[k].kind; hit = 1; break; }
			if (hit) continue;
			char *a6[] = { "nmcli", "-g", "vpn.service-type", "connection", "show", vpns[i].uuid, NULL };
			t = nm_out(a6);
			if (t) {
				t[strcspn(t, "\n")] = 0;
				if (strstr(t, "openvpn")) vpns[i].kind = VPN_OVPN;
				if (nkind_cache < (int)LEN(kind_cache)) {
					snprintf(kind_cache[nkind_cache].uuid, sizeof kind_cache[0].uuid, "%s", vpns[i].uuid);
					kind_cache[nkind_cache++].kind = vpns[i].kind;
				}
			}
			free(t);
		}
	}
	/* 需要的套件：NetworkManager-openvpn（外掛的 .name 檔）、核心的 WireGuard 模組（modinfo；沒有 modinfo 就當作有） */
	static const char *pl[] = { "/usr/lib/NetworkManager/VPN/nm-openvpn-service.name", "/usr/lib64/NetworkManager/VPN/nm-openvpn-service.name",
	                            "/etc/NetworkManager/VPN/nm-openvpn-service.name" };
	vpn_plugin = 0;
	for (unsigned i = 0; i < LEN(pl); i++) if (!access(pl[i], R_OK)) vpn_plugin = 1;
	if (dryrun && getenv("POMELO_NETWORK_FAKE_NO_OPENVPN")) vpn_plugin = 0;   /* 測試介面用（只在 dry run 有效） */
	if (!wg_checked) {
		wg_checked = 1;
		char *a7[] = { "modinfo", "-n", "wireguard", NULL };
		t = nm_out(a7);
		wg_ok = !pm_have("modinfo") || (t && t[0]);
		free(t);
	}

	nnets = 0;
	if (has_wifi && wifi_on) {
		char *a4[] = { "nmcli", "-t", "-f", "IN-USE,SSID,SIGNAL,SECURITY", "device", "wifi", "list", "--rescan", "no", NULL };
		t = nm_out(a4);
		save = NULL;
		for (char *l = t ? strtok_r(t, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
			char *f[4];
			if (split(l, f, 4) < 4 || !f[1][0]) continue;
			/* 同名的網路只留訊號最強的 */
			Wifi *w = NULL;
			for (int i = 0; i < nnets; i++) if (!strcmp(nets[i].ssid, f[1])) w = &nets[i];
			int sig = atoi(f[2]);
			if (w) { if (f[0][0] == '*') w->inuse = 1; if (sig > w->signal) w->signal = sig; continue; }
			if (nnets >= 64) continue;
			w = &nets[nnets++];
			snprintf(w->ssid, sizeof w->ssid, "%s", f[1]);
			snprintf(w->security, sizeof w->security, "%s", f[3]);
			w->ent = strstr(f[3], "802.1X") || strstr(f[3], "EAP");
			w->signal = sig;
			w->inuse = f[0][0] == '*';
			w->known = 0;
			for (int k = 0; k < nknown; k++) if (!strcmp(known[k], w->ssid)) w->known = 1;
		}
		free(t);
		/* 使用中的排最前面，其餘依訊號強度 */
		for (int i = 1; i < nnets; i++)
			for (int j = i; j > 0 && (nets[j].inuse * 1000 + nets[j].signal) > (nets[j - 1].inuse * 1000 + nets[j - 1].signal); j--) {
				Wifi tmp = nets[j]; nets[j] = nets[j - 1]; nets[j - 1] = tmp;
			}
	}
}

/* ------------------------------------------------------------------ */
/* 背景重新整理（0.41 效能）：畫面不用等 nmcli                          */
/* ------------------------------------------------------------------ */
/* 原本視窗開著時每 5 秒在主執行緒同步跑 4～5 個 nmcli（約 100 ms 卡頓，開啟時也要等它才出第一個畫面）。
 * 現在：fork 一個子行程做同一份 refresh()，把結果（狀態的原始位元組）從管線送回來，tick 收到就換上並重畫；
 * 開啟時先讀上次存的快取（~/.cache/pomelo/network-state.bin）立刻畫出來；再用 `nmcli monitor`（事件驅動）知道
 * 連線有變就重新整理，其餘定時重新整理降到 Wi-Fi 開著 10 秒、沒有就 30 秒。POMELO_NETWORK_DRYRUN 保持原來的同步行為。 */
#define SNAP_FIELDS(X) X(devs) X(nets) X(ndevs) X(nnets) X(wifi_on) X(has_wifi) X(known) X(nknown) X(vpns) X(nvpn) \
                       X(vpn_plugin) X(wg_ok) X(kind_cache) X(nkind_cache) X(wg_checked)
#define SNAP_SIZE_F(v) + sizeof v
#define SNAP_SIZE (0 SNAP_FIELDS(SNAP_SIZE_F))
#define SNAP_PACK_F(v) memcpy(b + o, &v, sizeof v), o += sizeof v;
#define SNAP_UNPACK_F(v) memcpy(&v, b + o, sizeof v), o += sizeof v;
static void snap_pack(char *b) { size_t o = 0; SNAP_FIELDS(SNAP_PACK_F) (void)o; }
static void snap_unpack(const char *b) { size_t o = 0; SNAP_FIELDS(SNAP_UNPACK_F) (void)o; }

static pid_t rf_pid = -1, mon_pid = -1;
static int rf_fd = -1, mon_fd = -1;
static char *rf_buf;
static size_t rf_len;
static long rf_next, rf_due;          /* 下一次定時重新整理、事件觸發的重新整理（0 = 沒有） */

#define SNAP_MAGIC 0x504e5331u   /* "PNS1"：結構大小變了就整個丟掉 */
static void snap_cache_path(char *out, size_t n)
{
	const char *cd = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
	if (cd && *cd) snprintf(out, n, "%s/pomelo/network-state.bin", cd);
	else snprintf(out, n, "%s/.cache/pomelo/network-state.bin", home ? home : "/tmp");
}

static void snap_cache_save(const char *snap)
{
	char path[PATH_MAX], tmp[PATH_MAX + 16], d[PATH_MAX];
	snap_cache_path(path, sizeof path);
	snprintf(d, sizeof d, "%s", path);
	for (char *q = d + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(d, 0700); *q = '/'; }
	snprintf(tmp, sizeof tmp, "%s.%d", path, (int)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) return;
	unsigned hdr[2] = { SNAP_MAGIC, (unsigned)SNAP_SIZE };
	int ok = write(fd, hdr, sizeof hdr) == (ssize_t)sizeof hdr && write(fd, snap, SNAP_SIZE) == (ssize_t)SNAP_SIZE;
	if (close(fd) || !ok || rename(tmp, path)) unlink(tmp);
}

/* 讀上次的快取；成功回傳 1（大小對不上、損壞就當沒有） */
static int snap_cache_load(void)
{
	char path[PATH_MAX];
	snap_cache_path(path, sizeof path);
	FILE *f = fopen(path, "rb");
	if (!f) return 0;
	unsigned hdr[2];
	char *b = malloc(SNAP_SIZE + 1);
	int ok = b && fread(hdr, sizeof hdr, 1, f) == 1 && hdr[0] == SNAP_MAGIC && hdr[1] == SNAP_SIZE &&
	         fread(b, 1, SNAP_SIZE + 1, f) == SNAP_SIZE;
	fclose(f);
	if (ok) {
		snap_unpack(b);
		/* 不信任檔案內容：計數超出範圍就整個丟掉 */
		if (ndevs < 0 || ndevs > (int)LEN(devs) || nnets < 0 || nnets > (int)LEN(nets) || nknown < 0 || nknown > 64 ||
		    nvpn < 0 || nvpn > (int)LEN(vpns) || nkind_cache < 0 || nkind_cache > (int)LEN(kind_cache)) { ndevs = nnets = nknown = nvpn = nkind_cache = 0; ok = 0; }
		for (int i = 0; ok && i < ndevs; i++) devs[i].dev[sizeof devs[i].dev - 1] = devs[i].type[sizeof devs[i].type - 1] = devs[i].state[sizeof devs[i].state - 1] = devs[i].conn[sizeof devs[i].conn - 1] = devs[i].ip[sizeof devs[i].ip - 1] = 0;
		for (int i = 0; ok && i < nnets; i++) nets[i].ssid[sizeof nets[i].ssid - 1] = nets[i].security[sizeof nets[i].security - 1] = 0;
		for (int i = 0; ok && i < nknown; i++) known[i][sizeof known[i] - 1] = 0;
		for (int i = 0; ok && i < nvpn; i++) vpns[i].uuid[sizeof vpns[i].uuid - 1] = vpns[i].name[sizeof vpns[i].name - 1] = 0;
		for (int i = 0; ok && i < nkind_cache; i++) kind_cache[i].uuid[sizeof kind_cache[i].uuid - 1] = 0;
	}
	free(b);
	return ok;
}

static void rf_cancel(void)
{
	if (rf_pid > 0) { kill(rf_pid, SIGKILL); waitpid(rf_pid, NULL, 0); }
	rf_pid = -1;
	if (rf_fd >= 0) close(rf_fd);
	rf_fd = -1;
	free(rf_buf);
	rf_buf = NULL;
	rf_len = 0;
}

static void refresh_async(void)
{
	if (rf_pid > 0) return;
	int p[2];
	if (pipe2(p, O_CLOEXEC)) return;
	pid_t c = fork();
	if (c < 0) { close(p[0]); close(p[1]); return; }
	if (c == 0) {
		prctl(PR_SET_PDEATHSIG, SIGTERM);
		signal(SIGPIPE, SIG_DFL);
		refresh();   /* 子行程裡的 rf_cancel() 沒有東西可取消 */
		char *b = malloc(SNAP_SIZE);
		if (b) { snap_pack(b); for (size_t o = 0; o < SNAP_SIZE;) { ssize_t k = write(p[1], b + o, SNAP_SIZE - o); if (k <= 0) _exit(1); o += (size_t)k; } }
		_exit(0);
	}
	close(p[1]);
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	rf_pid = c;
	rf_fd = p[0];
	rf_buf = malloc(SNAP_SIZE + 1);
	rf_len = 0;
}

/* 收背景結果；有新資料換上去回傳 1（內容沒變也回傳 0，不用重畫） */
static int refresh_poll(void)
{
	if (rf_pid <= 0) return 0;
	ssize_t k;
	while (rf_buf && rf_len < SNAP_SIZE + 1 && (k = read(rf_fd, rf_buf + rf_len, SNAP_SIZE + 1 - rf_len)) > 0) rf_len += (size_t)k;
	int st = 0;
	pid_t r = waitpid(rf_pid, &st, WNOHANG);
	int reaped = r < 0 && errno == ECHILD;   /* tick 最後的 waitpid(-1) 可能已經收走了：看資料收齊沒有就好 */
	if (r != rf_pid && !reaped) return 0;
	/* 子行程已經結束：管線裡剩下的也讀完 */
	while (rf_buf && rf_len < SNAP_SIZE + 1 && (k = read(rf_fd, rf_buf + rf_len, SNAP_SIZE + 1 - rf_len)) > 0) rf_len += (size_t)k;
	int ok = rf_buf && rf_len == SNAP_SIZE && (reaped || (WIFEXITED(st) && WEXITSTATUS(st) == 0)), changed = 0;
	if (ok) {
		char *cur = malloc(SNAP_SIZE);
		if (cur) { snap_pack(cur); changed = memcmp(cur, rf_buf, SNAP_SIZE) != 0; free(cur); }
		else changed = 1;
		static int saved;
		if (changed) snap_unpack(rf_buf);
		if (changed || !saved) { snap_cache_save(rf_buf); saved = 1; }   /* 開啟時用同步讀的、沒變化也要存一份給下次 */
	}
	rf_pid = -1;
	close(rf_fd);
	rf_fd = -1;
	free(rf_buf);
	rf_buf = NULL;
	rf_len = 0;
	rf_next = pm_now_ms() + (has_wifi && wifi_on ? 10000 : 30000);
	return changed;
}

/* nmcli monitor：連線、裝置、Wi-Fi 開關有變時才輸出一行（D-Bus 訊號，閒置不耗 CPU） */
static void monitor_start(void)
{
	if (mon_pid > 0 || !pm_have("nmcli")) return;
	int p[2];
	if (pipe2(p, O_CLOEXEC)) return;
	pid_t c = fork();
	if (c < 0) { close(p[0]); close(p[1]); return; }
	if (c == 0) {
		prctl(PR_SET_PDEATHSIG, SIGTERM);
		dup2(p[1], 1);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
		setenv("LC_ALL", "C", 1);
		char *argv[] = { "nmcli", "monitor", NULL };
		execvp(argv[0], argv);
		_exit(127);
	}
	close(p[1]);
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	mon_pid = c;
	mon_fd = p[0];
}

/* 有事件回傳 1（讀乾淨管線）；監看行程結束了就收掉，之後只靠定時重新整理 */
static int monitor_poll(void)
{
	if (mon_pid <= 0) return 0;
	char b[1024];
	ssize_t k;
	int ev = 0;
	while ((k = read(mon_fd, b, sizeof b)) > 0) ev = 1;
	if (k == 0 || (k < 0 && errno != EAGAIN && errno != EINTR)) {
		close(mon_fd); mon_fd = -1;
		waitpid(mon_pid, NULL, 0); mon_pid = -1;
		return ev;
	}
	return ev;
}

/* ------------------------------------------------------------------ */
/* 網路卡的詳細資訊與 TCP/IP 設定                                       */
/* ------------------------------------------------------------------ */

static char cur_dev[64];           /* 正在看的網路卡；空 = 主畫面 */
typedef struct {
	char uuid[64], name[256];
	int v4_manual, v6_mode, autoconnect, ignore_auto_dns;
	char addr[64], mask[32], gw[64], dns[256], search[256];
} Profile;
static Profile prof, orig;          /* 畫面上正在編的、讀進來時的原樣（還原用） */
static int prof_ok, dirty;
static char info_ip[256], info_mask[32], info_gw[64], info_dns[256], info_mac[64], info_ip6[256], info_speed[64];
static long revert_at;              /* 套用後等使用者按「保留」；時間到就還原 */
static Profile before_apply;

static const char *v6_modes[] = { "auto", "link-local", "disabled" };

/* 前綴長度 ↔ 子網路遮罩 */
static void prefix_to_mask(int p, char *out, size_t n)
{
	unsigned m = p <= 0 ? 0 : p >= 32 ? 0xffffffffu : ~((1u << (32 - p)) - 1);
	snprintf(out, n, "%u.%u.%u.%u", m >> 24, (m >> 16) & 255, (m >> 8) & 255, m & 255);
}

static int mask_to_prefix(const char *s)
{
	while (*s == ' ' || *s == '/') s++;
	if (!*s) return -1;
	if (!strchr(s, '.')) { char *e; long v = strtol(s, &e, 10); return *e || v < 1 || v > 32 ? -1 : (int)v; }
	struct in_addr a;
	if (inet_pton(AF_INET, s, &a) != 1) return -1;
	unsigned m = ntohl(a.s_addr);
	int p = 0;
	while (p < 32 && (m & (1u << (31 - p)))) p++;
	if (p < 32 && (m << p)) return -1;   /* 不是連續的 1 */
	return p ? p : -1;
}

static int valid_v4(const char *s) { struct in_addr a; return inet_pton(AF_INET, s, &a) == 1; }
static int valid_ip(const char *s) { unsigned char b[16]; return inet_pton(AF_INET, s, b) == 1 || inet_pton(AF_INET6, s, b) == 1; }

/* 「8.8.8.8,1.1.1.1」或「8.8.8.8 1.1.1.1」→ 逗號分隔；有不合法的回傳 0 */
static int norm_list(const char *in, char *out, size_t n, int ips)
{
	char tmp[256];
	snprintf(tmp, sizeof tmp, "%s", in);
	out[0] = 0;
	char *save = NULL;
	for (char *t = strtok_r(tmp, ", ;\t", &save); t; t = strtok_r(NULL, ", ;\t", &save)) {
		if (ips && !valid_ip(t)) return 0;
		size_t l = strlen(out);
		snprintf(out + l, n - l, "%s%s", l ? "," : "", t);
	}
	return 1;
}

static void load_profile(const Device *d)
{
	prof_ok = 0;
	memset(&prof, 0, sizeof prof);
	/* 裝置資訊（實際生效的） */
	info_ip[0] = info_mask[0] = info_gw[0] = info_dns[0] = info_mac[0] = info_ip6[0] = info_speed[0] = 0;
	char *a[] = { "nmcli", "-t", "-f", "GENERAL.HWADDR,IP4.ADDRESS,IP4.GATEWAY,IP4.DNS,IP6.ADDRESS,CAPABILITIES.SPEED,GENERAL.CONNECTION",
	              "device", "show", (char *)d->dev, NULL };
	char *t = nm_out(a), *save = NULL;
	for (char *l = t ? strtok_r(t, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
		char *f[2];
		if (split(l, f, 2) < 2) continue;
		size_t k;
		if (!strcmp(f[0], "GENERAL.HWADDR")) snprintf(info_mac, sizeof info_mac, "%s", f[1]);
		else if (!strncmp(f[0], "IP4.ADDRESS", 11) && !info_ip[0]) {
			char *sl = strchr(f[1], '/');
			if (sl) { *sl = 0; prefix_to_mask(atoi(sl + 1), info_mask, sizeof info_mask); }
			snprintf(info_ip, sizeof info_ip, "%s", f[1]);
		} else if (!strcmp(f[0], "IP4.GATEWAY")) snprintf(info_gw, sizeof info_gw, "%s", f[1]);
		else if (!strncmp(f[0], "IP4.DNS", 7)) { k = strlen(info_dns); snprintf(info_dns + k, sizeof info_dns - k, "%s%s", k ? ", " : "", f[1]); }
		else if (!strncmp(f[0], "IP6.ADDRESS", 11) && !info_ip6[0] && strncmp(f[1], "fe80", 4)) snprintf(info_ip6, sizeof info_ip6, "%s", f[1]);
		else if (!strcmp(f[0], "CAPABILITIES.SPEED") && strcmp(f[1], "unknown")) snprintf(info_speed, sizeof info_speed, "%s", f[1]);
	}
	free(t);
	if (!d->conn[0] || !strcmp(d->conn, "--")) return;
	/* 連線設定檔（下次連線用的設定） */
	char *b[] = { "nmcli", "-t", "-f", "connection.uuid,connection.id,connection.autoconnect,ipv4.method,ipv4.addresses,ipv4.gateway,"
	              "ipv4.dns,ipv4.dns-search,ipv4.ignore-auto-dns,ipv6.method,ipv6.dns", "connection", "show", (char *)d->conn, NULL };
	t = nm_out(b);
	save = NULL;
	for (char *l = t ? strtok_r(t, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
		char *f[2];
		if (split(l, f, 2) < 2) continue;
		if (!strcmp(f[0], "connection.uuid")) snprintf(prof.uuid, sizeof prof.uuid, "%s", f[1]);
		else if (!strcmp(f[0], "connection.id")) snprintf(prof.name, sizeof prof.name, "%s", f[1]);
		else if (!strcmp(f[0], "connection.autoconnect")) prof.autoconnect = !strcmp(f[1], "yes");
		else if (!strcmp(f[0], "ipv4.method")) prof.v4_manual = !strcmp(f[1], "manual");
		else if (!strcmp(f[0], "ipv4.addresses")) {
			char first[64];
			snprintf(first, sizeof first, "%s", f[1]);
			first[strcspn(first, ",")] = 0;
			char *sl = strchr(first, '/');
			if (sl) { *sl = 0; prefix_to_mask(atoi(sl + 1), prof.mask, sizeof prof.mask); }
			snprintf(prof.addr, sizeof prof.addr, "%s", first);
		} else if (!strcmp(f[0], "ipv4.gateway") && strcmp(f[1], "--")) snprintf(prof.gw, sizeof prof.gw, "%s", f[1]);
		else if (!strcmp(f[0], "ipv4.dns") && strcmp(f[1], "--")) snprintf(prof.dns, sizeof prof.dns, "%s", f[1]);
		else if (!strcmp(f[0], "ipv6.dns") && strcmp(f[1], "--") && f[1][0]) {
			size_t l = strlen(prof.dns);
			snprintf(prof.dns + l, sizeof prof.dns - l, "%s%s", l ? "," : "", f[1]);
		}
		else if (!strcmp(f[0], "ipv4.dns-search") && strcmp(f[1], "--")) snprintf(prof.search, sizeof prof.search, "%s", f[1]);
		else if (!strcmp(f[0], "ipv4.ignore-auto-dns")) prof.ignore_auto_dns = !strcmp(f[1], "yes");
		else if (!strcmp(f[0], "ipv6.method")) {
			prof.v6_mode = 0;
			for (unsigned i = 0; i < LEN(v6_modes); i++) if (!strcmp(f[1], v6_modes[i])) prof.v6_mode = (int)i;
			if (!strcmp(f[1], "ignore")) prof.v6_mode = 2;
		}
	}
	free(t);
	/* DHCP 時欄位先填目前拿到的值，切成手動比較好改 */
	if (!prof.v4_manual) {
		if (!prof.addr[0]) snprintf(prof.addr, sizeof prof.addr, "%s", info_ip);
		if (!prof.mask[0]) snprintf(prof.mask, sizeof prof.mask, "%s", info_mask);
		if (!prof.gw[0]) snprintf(prof.gw, sizeof prof.gw, "%s", info_gw);
	}
	for (char *c = prof.dns; *c; c++) if (*c == ',') *c = ' ';
	prof_ok = prof.uuid[0] != 0;
	orig = prof;
	dirty = 0;
}

static Device *find_dev(const char *name)
{
	for (int i = 0; i < ndevs; i++) if (!strcmp(devs[i].dev, name)) return &devs[i];
	return NULL;
}

/* 排好「把設定檔改成 p，然後重新連線」的指令；exact = 還原，所有選項照原樣 */
static int queue_apply(const Profile *p, char *err, size_t en, int exact)
{
	char addrs[96] = "", dns[256] = "", search[256] = "";
	if (p->v4_manual) {
		int pre = mask_to_prefix(p->mask);
		if (!valid_v4(p->addr)) { snprintf(err, en, "%s", _("IP 位址格式不對（例如 192.168.1.20）")); return 0; }
		if (pre < 0) { snprintf(err, en, "%s", _("子網路遮罩格式不對（例如 255.255.255.0 或 24）")); return 0; }
		if (p->gw[0] && !valid_v4(p->gw)) { snprintf(err, en, "%s", _("路由器位址格式不對")); return 0; }
		snprintf(addrs, sizeof addrs, "%s/%d", p->addr, pre);
	}
	if (!norm_list(p->dns, dns, sizeof dns, 1)) { snprintf(err, en, "%s", _("DNS 伺服器格式不對（多個用逗號或空白分開）")); return 0; }
	/* IPv4 與 IPv6 的 DNS 要分開放 */
	char dns4[256] = "", dns6[256] = "", tmp[256];
	snprintf(tmp, sizeof tmp, "%s", dns);
	char *sv = NULL;
	for (char *t = strtok_r(tmp, ",", &sv); t; t = strtok_r(NULL, ",", &sv)) {
		char *dst = strchr(t, ':') ? dns6 : dns4;
		size_t l = strlen(dst);
		snprintf(dst + l, 256 - l, "%s%s", l ? "," : "", t);
	}
	norm_list(p->search, search, sizeof search, 0);
	char *m[] = { "nmcli", "connection", "modify", (char *)p->uuid,
	              "ipv4.method", p->v4_manual ? "manual" : "auto",
	              "ipv4.addresses", addrs,
	              "ipv4.gateway", p->v4_manual ? (char *)p->gw : "",
	              "ipv4.dns", dns4, "ipv6.dns", dns6,
	              "ipv4.ignore-auto-dns", (exact ? p->ignore_auto_dns : dns4[0] != 0) ? "yes" : "no",   /* 自己填了 DNS 就只用自己填的 */
	              "ipv4.dns-search", search,
	              "ipv6.method", (char *)v6_modes[p->v6_mode],
	              "connection.autoconnect", p->autoconnect ? "yes" : "no", NULL };
	q_add(m);
	char *up[] = { "nmcli", "connection", "up", (char *)p->uuid, NULL };
	q_add(up);
	return 1;
}

static void after_apply(int ok)
{
	if (ok) {
		revert_at = pm_now_ms() + 30000;
		snprintf(status, sizeof status, "%s", _("已套用。如果網路正常，請按「保留」；30 秒內沒有按就會自動還原。"));
	}
	Device *d = find_dev(cur_dev);
	if (d) load_profile(d);
}

static void after_revert(int ok)
{
	snprintf(status, sizeof status, "%s", ok ? _("已還原成原本的網路設定") : _("還原失敗，請檢查網路設定"));
	Device *d = find_dev(cur_dev);
	if (d) load_profile(d);
}

static void do_revert(void)
{
	revert_at = 0;
	char err[256];
	q_clear();
	if (queue_apply(&before_apply, err, sizeof err, 1)) q_run(_("正在還原原本的設定…"), after_revert);
}

/* ------------------------------------------------------------------ */
/* 畫面                                                                */
/* ------------------------------------------------------------------ */

static void diag_tick(PmUI *u);
static void vpn_tick(PmUI *u);
static void pending_run(PmUI *u);

/* 狀態換新之後：使用者正在改的欄位不要被蓋掉，只有沒改東西時才重新讀設定 */
static void after_refresh(void)
{
	if (cur_dev[0] && !dirty && !revert_at && !memcmp(&prof, &orig, sizeof prof)) { Device *d = find_dev(cur_dev); if (d) load_profile(d); }
}

static void tick(PmUI *u)
{
	static int n;
	diag_tick(u);
	vpn_tick(u);
	if (pend_act != A_NONE) { pending_run(u); pm_ui_redraw(u); }
	if (job == -2) {   /* 測試模式：假裝執行完 */
		if (++qi < qn) { q_start_next(); pm_ui_redraw(u); return; }
		job = 0;
		q_clear();
		if (job_done) { void (*d)(int) = job_done; job_done = NULL; d(1); }
		refresh();
		pm_ui_redraw(u);
		return;
	}
	if (job > 0) {
		ssize_t k;
		while ((k = read(job_fd, job_out + job_len, sizeof job_out - job_len - 1)) > 0) job_len += (int)k;
		job_out[job_len] = 0;
		int st;
		if (waitpid(job, &st, WNOHANG) == job) {
			int okk = WIFEXITED(st) && WEXITSTATUS(st) == 0;
			close(job_fd);
			job_fd = -1;
			job = 0;
			if (okk && ++qi < qn) { q_start_next(); pm_ui_redraw(u); return; }
			job_out[strcspn(job_out, "\n")] = 0;
			/* nmcli 的錯誤訊息是「Error: ...」 */
			const char *e = strncmp(job_out, "Error: ", 7) ? job_out : job_out + 7;
			if (!okk) snprintf(status, sizeof status, "%s%s%s", _("失敗"), e[0] ? "：" : "", e);
			else if (!job_done) snprintf(status, sizeof status, "%s", _("完成"));
			q_clear();
			if (okk) { pick = -1; password[0] = 0; }
			refresh();
			if (job_done) { void (*d)(int) = job_done; job_done = NULL; d(okk); }
		}
		pm_ui_redraw(u);
		return;
	}
	if (revert_at) {
		if (pm_now_ms() >= revert_at) do_revert();
		pm_ui_redraw(u);   /* 倒數 */
	}
	if (dryrun) {   /* 測試模式：保持原來每 5 秒同步重新整理 */
		if (++n % 10 == 0) { refresh(); after_refresh(); pm_ui_redraw(u); }
	} else {
		long now = pm_now_ms();
		if (refresh_poll()) { after_refresh(); pm_ui_redraw(u); }
		if (monitor_poll()) { if (!rf_due) rf_due = now + 300; }   /* 事件常常一次來好幾個：合併成一次 */
		if (rf_pid <= 0 && ((rf_due && now >= rf_due) || now >= rf_next)) { rf_due = 0; rf_next = now + 30000; refresh_async(); }
	}
	while (waitpid(-1, NULL, WNOHANG) > 0);
}

/* ---- 檢查網路 ---- */
static int diag;                 /* 正在看檢查網路那一頁 */
static PmCheckJob *djob;
static PmReport *drep;
static PmCheckUI dui = PM_CHECK_UI_INIT;
static long dstart;

static void diag_start(void)
{
	if (djob) return;
	if (drep) { pm_report_free(drep); free(drep); drep = NULL; }
	djob = pm_check_start(PM_CHK_NETWORK, 0);
	dstart = pm_now_ms();
}

static void diag_tick(PmUI *u)
{
	if (djob && pm_check_done(djob)) { drep = pm_check_take(djob); djob = NULL; }
	if (djob || dui.fd >= 0) pm_ui_redraw(u);   /* 經過的秒數、修正做完了沒 */
	else if (diag && drep) pm_ui_redraw(u);
}

static void build_diag(PmUI *u)
{
	if (pm_ui_back(u, _("網路"))) { diag = 0; u->scroll = 0; return; }
	pm_ui_title(u, _("檢查網路"), _("從這台電腦一路檢查到網際網路，找出哪裡出了問題"));
	if (djob) {
		char t[160];
		snprintf(t, sizeof t, _("正在檢查…（%ld 秒）"), (pm_now_ms() - dstart) / 1000);
		pm_ui_hero(u, PM_CHK_SKIP, t, _("網路服務 → Wi-Fi → IP → 路由器 → DNS → 網際網路"), NULL);
		return;
	}
	if (!drep) return;
	int worst = pm_report_worst(drep);
	char sub[96];
	snprintf(sub, sizeof sub, _("花了 %.1f 秒"), drep->ms / 1000.0);
	if (pm_ui_hero(u, worst, worst <= PM_CHK_INFO ? _("網路看起來正常") : worst == PM_CHK_WARN ? _("找到需要注意的地方") : _("找到問題了"),
	               sub, _("重新檢查"))) { dui.last = -1; diag_start(); }
	if (pm_ui_check(u, drep, &dui)) { refresh(); diag_start(); }
}

static void connect_to(Wifi *w, const char *pw)
{
	char msg[300];
	snprintf(msg, sizeof msg, _("正在連線到「%s」…"), w->ssid);
	if (w->known) {
		char *argv[] = { "nmcli", "connection", "up", "id", w->ssid, NULL };
		run_job(argv, msg);
	} else if (pw) {
		char *argv[] = { "nmcli", "device", "wifi", "connect", w->ssid, "password", (char *)pw, NULL };
		run_job(argv, msg);
	} else {
		char *argv[] = { "nmcli", "device", "wifi", "connect", w->ssid, NULL };
		run_job(argv, msg);
	}
}

static const char *state_text(const char *s, int wifi)
{
	if (wifi && !strcmp(s, "unavailable")) return wifi_on ? _("無法使用") : _("已關閉");
	if (!strncmp(s, "connected", 9)) return _("已連線");
	if (!strncmp(s, "connecting", 10)) return _("連線中…");
	if (!strcmp(s, "disconnected")) return _("未連線");
	if (!strcmp(s, "unavailable")) return _("無法使用（沒有網路線？）");
	if (!strcmp(s, "unmanaged")) return _("不受 NetworkManager 管理");
	return s;
}

static const char *signal_icon(int s)
{
	return s > 75 ? "network-wireless-signal-excellent" : s > 50 ? "network-wireless-signal-good" :
	       s > 25 ? "network-wireless-signal-ok" : "network-wireless-signal-weak";
}

static const char *dev_title(const Device *d)
{
	return !strcmp(d->type, "wifi") ? "Wi-Fi" : !strcmp(d->type, "ethernet") ? _("有線網路") : d->type;
}

static cairo_surface_t *icon(int size);
static void pending_run(PmUI *u);

/* ------------------------------------------------------------------ */
/* VPN（WireGuard、OpenVPN）                                           */
/* ------------------------------------------------------------------ */

static int vpn_page;                 /* 正在看某個 VPN 的設定（vd） */
static struct {
	char uuid[64], name[256], dns[256], user[128], pw[128], remote[256], ctype[32];
	int kind, autoconnect, all_traffic, remember, has_secret;
} vd, vd0;
static char vd_note[256];            /* 設定頁上方的提示（例如「這個 VPN 需要帳號與密碼」） */
static char dropped[512];            /* 拖進視窗的檔案，tick 裡處理 */

static Vpn *find_vpn(const char *uuid)
{
	for (int i = 0; i < nvpn; i++) if (!strcmp(vpns[i].uuid, uuid)) return &vpns[i];
	return NULL;
}

static const char *vpn_kind_name(int k) { return k == VPN_WG ? "WireGuard" : k == VPN_OVPN ? "OpenVPN" : _("其他 VPN"); }

/* vpn.data 的格式：「remote = 1.2.3.4:1194, connection-type = password, username = x」 */
static int vdata_get(const char *data, const char *key, char *out, size_t n)
{
	size_t kl = strlen(key);
	out[0] = 0;
	for (const char *p = data; *p;) {
		while (*p == ' ' || *p == ',') p++;
		if (!strncmp(p, key, kl) && (p[kl] == ' ' || p[kl] == '=')) {
			p += kl;
			while (*p == ' ' || *p == '=') p++;
			size_t l = strcspn(p, ",");
			while (l && p[l - 1] == ' ') l--;
			snprintf(out, n, "%.*s", (int)l, p);
			return 1;
		}
		p += strcspn(p, ",");
	}
	return 0;
}

/* 把 DNS 清單分成 IPv4 與 IPv6（nmcli 兩邊的欄位是分開的） */
static void split_dns(const char *dns, char *d4, char *d6, size_t n)
{
	char tmp[256];
	snprintf(tmp, sizeof tmp, "%s", dns);
	d4[0] = d6[0] = 0;
	char *sv = NULL;
	for (char *t = strtok_r(tmp, ",", &sv); t; t = strtok_r(NULL, ",", &sv)) {
		char *dst = strchr(t, ':') ? d6 : d4;
		size_t l = strlen(dst);
		snprintf(dst + l, n - l, "%s%s", l ? "," : "", t);
	}
}

/* 有沒有已經儲存的 OpenVPN 密碼（只看有沒有，不留下內容） */
static int vpn_has_secret(const char *uuid)
{
	char *a[] = { "nmcli", "-s", "-g", "vpn.secrets", "connection", "show", (char *)uuid, NULL };
	char *t = nm_out(a);
	int has = t && strstr(t, "password");
	if (t) { explicit_bzero(t, strlen(t)); free(t); }
	return has != 0;
}

static void vpn_load(const char *uuid)
{
	memset(&vd, 0, sizeof vd);
	snprintf(vd.uuid, sizeof vd.uuid, "%s", uuid);
	Vpn *v = find_vpn(uuid);
	if (v) { vd.kind = v->kind; snprintf(vd.name, sizeof vd.name, "%s", v->name); vd.autoconnect = v->autoconnect; }
	vd.all_traffic = 1;
	vd.remember = 1;
	char *a[] = { "nmcli", "-t", "-f", "connection.id,connection.autoconnect,ipv4.never-default,ipv4.dns,ipv6.dns,vpn.data",
	              "connection", "show", (char *)uuid, NULL };
	char *t = nm_out(a), *save = NULL;
	for (char *l = t ? strtok_r(t, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
		char *f[2];
		if (split(l, f, 2) < 2) continue;
		if (!strcmp(f[0], "connection.id")) snprintf(vd.name, sizeof vd.name, "%s", f[1]);
		else if (!strcmp(f[0], "connection.autoconnect")) vd.autoconnect = !strcmp(f[1], "yes");
		else if (!strcmp(f[0], "ipv4.never-default")) vd.all_traffic = strcmp(f[1], "yes") != 0;
		else if ((!strcmp(f[0], "ipv4.dns") || !strcmp(f[0], "ipv6.dns")) && strcmp(f[1], "--") && f[1][0]) {
			size_t k = strlen(vd.dns);
			snprintf(vd.dns + k, sizeof vd.dns - k, "%s%s", k ? " " : "", f[1]);
		} else if (!strcmp(f[0], "vpn.data")) {
			char tmp[64];
			vdata_get(f[1], "remote", vd.remote, sizeof vd.remote);
			vdata_get(f[1], "connection-type", vd.ctype, sizeof vd.ctype);
			vdata_get(f[1], "username", vd.user, sizeof vd.user);
			if (vdata_get(f[1], "password-flags", tmp, sizeof tmp)) vd.remember = atoi(tmp) <= 1;   /* 0＝存在系統、1＝剛匯入的預設（沒有人幫忙記）；2＝每次詢問 */
		}
	}
	free(t);
	for (char *c = vd.dns; *c; c++) if (*c == ',') *c = ' ';
	if (vd.kind == VPN_OVPN && !strncmp(vd.ctype, "password", 8)) vd.has_secret = vd.remember && vpn_has_secret(uuid);
	vd0 = vd;
}

static int vpn_needs_login(void) { return vd.kind == VPN_OVPN && !strncmp(vd.ctype, "password", 8); }

static void vpn_open(const char *uuid, const char *note)
{
	vpn_load(uuid);
	snprintf(vd_note, sizeof vd_note, "%s", note ? note : "");
	vpn_page = 1;
	status[0] = 0;
}

static void after_vpn_change(int ok)
{
	if (vpn_page && find_vpn(vd.uuid)) vpn_load(vd.uuid);
}

static void vpn_up_argv(const char *uuid, const char *pw)
{
	if (pw && pw[0]) {
		/* 只連線、不存的密碼：放進權限 0600 的暫存檔交給 nmcli（不出現在命令列） */
		const char *f = make_secret_file("vpn.secrets.password", pw);
		if (f) { char *up[] = { "nmcli", "connection", "up", "uuid", (char *)uuid, "passwd-file", (char *)f, NULL }; q_add(up); return; }
	}
	char *up[] = { "nmcli", "connection", "up", "uuid", (char *)uuid, NULL };
	q_add(up);
}

/* 從清單（右鍵選單）連線：需要帳號密碼又還沒存的話，開設定頁請使用者填 */
static void vpn_connect_from_list(Vpn *v)
{
	if (busy()) return;
	if (v->kind == VPN_OVPN) {
		vpn_load(v->uuid);
		if (vpn_needs_login() && (!vd.user[0] || !vd.has_secret)) {
			vpn_open(v->uuid, _("這個 VPN 需要帳號與密碼。填好以後按右上角的「連線」。"));
			return;
		}
	}
	char msg[300];
	snprintf(msg, sizeof msg, _("正在連線到「%s」…"), v->name);
	q_clear();
	vpn_up_argv(v->uuid, NULL);
	q_run(msg, NULL);
}

static void vpn_disconnect(Vpn *v)
{
	char *argv[] = { "nmcli", "connection", "down", "uuid", v->uuid, NULL };
	run_job(argv, _("正在中斷 VPN…"));
}

/* 排好「儲存設定（connect = 1 的話再連線）」的指令 */
static void vpn_save(int connect)
{
	char dns[256], d4[256], d6[256], ud[200], pf[40];
	if (busy()) return;
	if (!norm_list(vd.dns, dns, sizeof dns, 1)) { snprintf(status, sizeof status, "%s", _("DNS 伺服器格式不對（多個用逗號或空白分開）")); return; }
	if (!vd.name[0]) { snprintf(status, sizeof status, "%s", _("名稱不能空白")); return; }
	if (vd.kind == VPN_OVPN && vd.pw[0] && vd.remember && strpbrk(vd.pw, ",\\")) {
		/* nmcli 的 vpn.secrets 是「名稱=值, 名稱=值」的格式，逗號和反斜線存不進去（實測會被截斷） */
		snprintf(status, sizeof status, "%s", _("密碼裡有逗號或反斜線，沒辦法記住（nmcli 的格式限制）。請關掉「記住密碼」，每次連線時輸入。"));
		return;
	}
	split_dns(dns, d4, d6, sizeof d4);
	q_clear();
	const char *nd = vd.all_traffic ? "no" : "yes";
	char *m[40];
	int k = 0;
	m[k++] = "nmcli"; m[k++] = "connection"; m[k++] = "modify"; m[k++] = "uuid"; m[k++] = vd.uuid;
	m[k++] = "connection.id"; m[k++] = vd.name;
	m[k++] = "connection.autoconnect"; m[k++] = vd.autoconnect ? "yes" : "no";
	m[k++] = "ipv4.never-default"; m[k++] = (char *)nd;
	m[k++] = "ipv6.never-default"; m[k++] = (char *)nd;
	m[k++] = "ipv4.dns"; m[k++] = d4;
	m[k++] = "ipv6.dns"; m[k++] = d6;
	if (vd.kind == VPN_OVPN && vpn_needs_login()) {
		snprintf(ud, sizeof ud, "username=%s", vd.user);
		snprintf(pf, sizeof pf, "password-flags=%d", vd.remember ? 0 : 2);
		m[k++] = "+vpn.data"; m[k++] = ud;
		m[k++] = "+vpn.data"; m[k++] = pf;
	}
	m[k] = NULL;
	q_add(m);
	if (vd.kind == VPN_OVPN && vd.pw[0] && vd.remember) {
		/* 密碼走 nmcli 編輯器的標準輸入（不放命令列，ps 看不到） */
		char in[400];
		char *e[] = { "nmcli", "connection", "edit", "uuid", vd.uuid, NULL };
		snprintf(in, sizeof in, "set vpn.secrets password=%s\nsave\nquit\n", vd.pw);
		q_add_in(e, in);
		explicit_bzero(in, sizeof in);
	}
	Vpn *v = find_vpn(vd.uuid);
	int active = v && v->state != VS_OFF;
	int route_changed = vd.all_traffic != vd0.all_traffic || strcmp(vd.dns, vd0.dns);
	if (connect || (active && route_changed)) {
		const char *pw = vd.kind == VPN_OVPN && !vd.remember ? vd.pw : NULL;
		vpn_up_argv(vd.uuid, pw);
	}
	explicit_bzero(vd.pw, sizeof vd.pw);
	q_run(connect ? _("正在儲存並連線…") : _("正在儲存…"), after_vpn_change);
}

static void vpn_delete(const char *uuid)
{
	char *argv[] = { "nmcli", "connection", "delete", "uuid", (char *)uuid, NULL };
	run_job(argv, _("正在刪除…"));
}

static int vpn_confirm_delete(const char *name)
{
	char msg[400];
	snprintf(msg, sizeof msg, _("確定要刪除 VPN「%s」？\n\n儲存的設定和密碼都會一起刪掉，沒辦法復原。"), name);
	const char *b[] = { _("取消"), _("刪除") };
	return pm_ask(_("刪除 VPN"), "pomelo-network", icon, msg, b, 2, 0, 0) == 1;
}

/* ---- 匯入 ---- */
static void after_import(int ok)
{
	if (!ok) return;
	/* 「Connection 'name' (uuid) successfully added.」 */
	char *e = strstr(job_out, ") successfully"), *s = e;
	while (s && s > job_out && *s != '(') s--;
	if (!e || !s || *s != '(') return;
	char uuid[64];
	snprintf(uuid, sizeof uuid, "%.*s", (int)(e - s - 1), s + 1);
	if (!find_vpn(uuid)) return;
	vpn_open(uuid, "");
	if (vpn_needs_login()) snprintf(vd_note, sizeof vd_note, "%s", _("匯入完成。這個 VPN 需要帳號與密碼，填好以後按右上角的「連線」。"));
	else snprintf(vd_note, sizeof vd_note, "%s", _("匯入完成。按右上角的「連線」就可以使用。"));
	snprintf(status, sizeof status, "%s", _("匯入完成"));
}

/* 看檔案內容判斷是哪一種設定檔：1 = WireGuard、2 = OpenVPN、0 = 看不出來 */
static int sniff_vpn_file(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) return -1;
	char buf[65536];
	size_t n = fread(buf, 1, sizeof buf - 1, f);
	fclose(f);
	buf[n] = 0;
	int ext_ovpn = strlen(path) > 5 && !strcasecmp(path + strlen(path) - 5, ".ovpn");
	if (strstr(buf, "[Interface]") && strstr(buf, "[Peer]")) return 1;
	if (ext_ovpn || strstr(buf, "\nremote ") || !strncmp(buf, "remote ", 7) || strstr(buf, "\nclient\n") || strstr(buf, "\ndev tun")) return 2;
	return 0;
}

static void vpn_import(const char *path)
{
	if (busy()) return;
	int kind = sniff_vpn_file(path);
	if (kind < 0) { snprintf(status, sizeof status, "%s", _("打不開這個檔案")); return; }
	if (!kind) { snprintf(status, sizeof status, "%s", _("看不出這是 WireGuard 還是 OpenVPN 的設定檔")); return; }
	if (kind == 2 && !vpn_plugin) { snprintf(status, sizeof status, "%s", _("要匯入 OpenVPN 設定檔，需要先安裝 NetworkManager-openvpn")); return; }
	if (nvpn >= (int)LEN(vpns)) { snprintf(status, sizeof status, "%s", _("VPN 太多了，先刪掉不用的")); return; }
	char *argv[] = { "nmcli", "connection", "import", "type", kind == 1 ? "wireguard" : "openvpn", "file", (char *)path, NULL };
	q_clear();
	q_add(argv);
	q_run(_("正在匯入…"), after_import);
}

static void vpn_pick_file(int wg)
{
	static const PmFileType wgt[] = { { N_("WireGuard 設定檔"), "conf" } };
	static const PmFileType ovt[] = { { N_("OpenVPN 設定檔"), "ovpn" } };
	PmFileType t[1] = { { _(wg ? wgt[0].label : ovt[0].label), wg ? "conf" : "ovpn" } };
	int type = 0;
	char path[1024];
	if (pm_file_dialog(wg ? _("匯入 WireGuard 設定檔") : _("匯入 OpenVPN 設定檔"), "pomelo-network", icon, 0, NULL, NULL, t, 1, &type, path, sizeof path))
		vpn_import(path);
}

static void on_drop(const char *path) { snprintf(dropped, sizeof dropped, "%s", path); }

/* 缺 NetworkManager-openvpn 時，用 pkexec 裝（不裝建議套件） */
static void vpn_install_plugin(void)
{
	const char *pkgs[] = { "network-manager-openvpn" };
	char *pa[16], *full[32] = { "pkexec", "env", "DEBIAN_FRONTEND=noninteractive", "LC_ALL=C" };
	int k = 4;
	if (!pm_pkg_argv("install-min", pkgs, 1, pa, 16)) { snprintf(status, sizeof status, "%s", _("這個系統沒有 NetworkManager-openvpn 套件")); return; }
	for (int i = 0; pa[i] && k < 31; i++) full[k++] = pa[i];
	full[k] = NULL;
	if (busy()) return;
	q_clear();
	q_add(full);
	q_run(_("正在安裝 NetworkManager-openvpn…（需要輸入管理員密碼）"), NULL);
}

static void vpn_tick(PmUI *u)
{
	if (dropped[0] && !busy()) { char p[512]; snprintf(p, sizeof p, "%s", dropped); dropped[0] = 0; vpn_import(p); pm_ui_redraw(u); }
}

/* ------------------------------------------------------------------ */
/* 企業 Wi-Fi（WPA-Enterprise：PEAP、TTLS）                             */
/* ------------------------------------------------------------------ */

static int ent_page;
static struct { char ssid[256], ident[128], pw[128], anon[128], ca[512], err[300]; int eap, p2, ca_mode; } ent;
static const char *eap_names[] = { "peap", "ttls" };
static const char *p2_names[] = { "mschapv2", "pap" };

static void ent_open(const Wifi *w)
{
	memset(&ent, 0, sizeof ent);
	snprintf(ent.ssid, sizeof ent.ssid, "%s", w->ssid);
	ent_page = 1;
	status[0] = 0;
}

static void after_ent(int ok)
{
	if (ok) { ent_page = 0; explicit_bzero(ent.pw, sizeof ent.pw); return; }
	/* 沒連上：把剛建的設定檔刪掉，使用者改一改可以再試（不會留下記錯密碼的設定） */
	snprintf(ent.err, sizeof ent.err, "%s", status);
	char *del[] = { "nmcli", "connection", "delete", "id", ent.ssid, NULL };
	q_clear();
	q_add(del);
	q_run("", NULL);
}

static void ent_connect(void)
{
	if (busy()) return;
	ent.err[0] = 0;
	char msg[300];
	snprintf(msg, sizeof msg, _("正在連線到「%s」…"), ent.ssid);
	const char *ifn = "*";
	for (int i = 0; i < ndevs; i++) if (!strcmp(devs[i].type, "wifi")) { ifn = devs[i].dev; break; }
	char *m[48];
	int k = 0;
	m[k++] = "nmcli"; m[k++] = "connection"; m[k++] = "add"; m[k++] = "type"; m[k++] = "wifi";
	m[k++] = "con-name"; m[k++] = ent.ssid; m[k++] = "ifname"; m[k++] = (char *)ifn; m[k++] = "ssid"; m[k++] = ent.ssid;
	m[k++] = "wifi-sec.key-mgmt"; m[k++] = "wpa-eap";
	m[k++] = "802-1x.eap"; m[k++] = (char *)eap_names[ent.eap];
	m[k++] = "802-1x.phase2-auth"; m[k++] = (char *)p2_names[ent.p2];
	m[k++] = "802-1x.identity"; m[k++] = ent.ident;
	if (ent.anon[0]) { m[k++] = "802-1x.anonymous-identity"; m[k++] = ent.anon; }
	if (ent.ca_mode == 0) { m[k++] = "802-1x.ca-cert"; m[k++] = ent.ca; }
	else if (ent.ca_mode == 1) { m[k++] = "802-1x.system-ca-certs"; m[k++] = "yes"; }
	m[k++] = "802-1x.password-flags"; m[k++] = "0";
	m[k++] = "connection.autoconnect"; m[k++] = "yes";
	m[k] = NULL;
	q_clear();
	q_add(m);
	/* 密碼走 nmcli 編輯器的標準輸入（不放命令列） */
	char in[400];
	char *e[] = { "nmcli", "connection", "edit", "id", ent.ssid, NULL };
	snprintf(in, sizeof in, "set 802-1x.password %s\nsave\nquit\n", ent.pw);
	q_add_in(e, in);
	explicit_bzero(in, sizeof in);
	char *up[] = { "nmcli", "connection", "up", "id", ent.ssid, NULL };
	q_add(up);
	q_run(msg, after_ent);
}

static void ent_pick_ca(void)
{
	PmFileType t[1] = { { _("CA 憑證"), "crt;pem;cer;der" } };
	int type = 0;
	char path[512];
	if (pm_file_dialog(_("選擇 CA 憑證"), "pomelo-network", icon, 0, getenv("HOME"), NULL, t, 1, &type, path, sizeof path)) snprintf(ent.ca, sizeof ent.ca, "%s", path);
}

static void build_ent(PmUI *u)
{
	if (pm_ui_back(u, _("網路"))) { ent_page = 0; explicit_bzero(ent.pw, sizeof ent.pw); u->scroll = 0; return; }
	pm_ui_title(u, _("企業 Wi-Fi"), ent.ssid);
	pm_ui_space(u, 8);
	pm_ui_note(u, _("這個網路用公司或學校的帳號登入（WPA-Enterprise）。帳號和密碼請向網路管理員詢問。"));

	const char *eap[] = { "PEAP", "TTLS" }, *p2[] = { "MSCHAPv2", "PAP" };
	pm_ui_group(u, _("登入方式"));
	pm_ui_segment(u, _("EAP 方法"), eap, 2, &ent.eap);
	pm_ui_segment(u, _("階段 2 驗證"), p2, 2, &ent.p2);
	pm_ui_end(u);

	pm_ui_group(u, _("帳號"));
	pm_ui_entry(u, _("身分（使用者名稱）"), ent.ident, sizeof ent.ident, 0);
	pm_ui_entry(u, _("密碼"), ent.pw, sizeof ent.pw, 1);
	pm_ui_entry(u, _("匿名身分（選填）"), ent.anon, sizeof ent.anon, 0);
	pm_ui_end(u);

	const char *ca[] = { _("指定憑證檔"), _("系統憑證"), _("不驗證") };
	pm_ui_group(u, _("伺服器憑證（CA）"));
	pm_ui_segment(u, _("驗證方式"), ca, 3, &ent.ca_mode);
	if (ent.ca_mode == 0) {
		const char *base = strrchr(ent.ca, '/');
		if (pm_ui_button(u, ent.ca[0] ? (base ? base + 1 : ent.ca) : _("還沒有選擇憑證檔（.crt、.pem、.cer）"), ent.ca[0] ? _("更換…") : _("選擇…"))) ent_pick_ca();
	}
	pm_ui_end(u);
	if (ent.ca_mode == 2) {
		pm_ui_hero(u, PM_CHK_BAD, _("不驗證伺服器憑證很危險"), _("別人可以假冒這個網路，騙走你的帳號和密碼。"), NULL);
		pm_ui_note(u, _("只有在你確定附近沒有惡意網路、又拿不到 CA 憑證時才這樣做。"));
	} else if (ent.ca_mode == 1) {
		pm_ui_note(u, _("系統憑證只適用於伺服器憑證由公開機構簽發的網路；多數公司、學校用自己的 CA，請選「指定憑證檔」。"));
	}

	int ok = ent.ident[0] && ent.pw[0] && (ent.ca_mode != 0 || ent.ca[0]);
	pm_ui_group(u, NULL);
	if (ok && !busy()) {
		if (pm_ui_button(u, ent.ca_mode == 2 ? _("連線（不驗證伺服器）") : _("用這個帳號連線"), _("連線"))) {
			int go = 1;
			if (ent.ca_mode == 2) {
				const char *b[] = { _("取消"), _("仍要連線") };
				go = pm_ask(_("不驗證伺服器憑證"), "pomelo-network", icon,
				            _("不驗證的話，別人可以假冒這個網路騙走你的密碼。\n\n確定要這樣連線嗎？"), b, 2, 0, 0) == 1;
			}
			if (go) ent_connect();
		}
	} else if (!ok) {
		pm_ui_info(u, _("還不能連線"), !ent.ident[0] ? _("請填身分") : !ent.pw[0] ? _("請填密碼") : _("請選擇憑證檔"));
	}
	pm_ui_end(u);
	if (ent.err[0]) pm_ui_note(u, ent.err);
	else if (status[0]) pm_ui_note(u, status);
}

/* ------------------------------------------------------------------ */
/* VPN 設定頁                                                          */
/* ------------------------------------------------------------------ */

static void build_vpn(PmUI *u)
{
	if (pm_ui_back(u, _("網路"))) { vpn_page = 0; explicit_bzero(vd.pw, sizeof vd.pw); u->scroll = 0; return; }
	Vpn *v = find_vpn(vd.uuid);
	if (!v) { vpn_page = 0; return; }
	pm_ui_title(u, vd0.name, vpn_kind_name(vd.kind));
	if (vd_note[0]) { pm_ui_space(u, 8); pm_ui_note(u, vd_note); pm_ui_space(u, 4); }

	int lvl = v->state == VS_ON ? PM_CHK_OK : v->state == VS_BUSY ? PM_CHK_INFO : PM_CHK_SKIP;
	const char *t = v->state == VS_ON ? _("已連線") : v->state == VS_BUSY ? _("連線中…") : _("未連線");
	const char *sub = v->state == VS_ON ? (vd0.all_traffic ? _("所有網路流量都經過這個 VPN") : _("只有要去 VPN 內部的流量經過這個 VPN"))
	                                    : _("按右邊的按鈕連線");
	if (!busy() && pm_ui_hero(u, lvl, t, sub, v->state == VS_OFF ? _("連線") : _("中斷"))) {
		if (v->state != VS_OFF) vpn_disconnect(v);
		else if (vd.kind == VPN_OTHER) {
			char *argv[] = { "nmcli", "connection", "up", "uuid", vd.uuid, NULL };
			run_job(argv, _("正在連線…"));
		} else if (vd.kind == VPN_OVPN && !vpn_plugin) snprintf(status, sizeof status, "%s", _("需要先安裝 NetworkManager-openvpn"));
		else if (vd.kind == VPN_OVPN && vpn_needs_login() && (!vd.user[0] || (!vd.pw[0] && !vd.has_secret)))
			snprintf(vd_note, sizeof vd_note, "%s", _("這個 VPN 需要帳號與密碼，請在下面填好再連線。"));
		else vpn_save(1);
	} else if (busy()) pm_ui_hero(u, lvl, t, sub, NULL);

	if (vd.kind == VPN_OTHER) {
		pm_ui_note(u, _("Pomelo 只能設定 WireGuard 和 OpenVPN；這種 VPN 可以在這裡連線、中斷或刪除，要改內容請用 nm-connection-editor。"));
	} else {
		pm_ui_group(u, NULL);
		pm_ui_switch(u, _("自動連線"), &vd.autoconnect);
		pm_ui_switch(u, _("連上後所有流量走 VPN"), &vd.all_traffic);
		pm_ui_end(u);
		pm_ui_note(u, vd.kind == VPN_WG
		           ? _("關掉的話，只有 VPN 內部的網路經過 VPN，其他照舊走原本的網路。WireGuard 要設定檔的 AllowedIPs 有 0.0.0.0/0 才會把所有流量導進來。")
		           : _("關掉的話，只有 VPN 內部的網路經過 VPN，其他照舊走原本的網路（會忽略伺服器要求的 redirect-gateway）。"));

		pm_ui_group(u, _("設定"));
		pm_ui_entry(u, _("名稱"), vd.name, sizeof vd.name, 0);
		pm_ui_entry(u, _("DNS 伺服器"), vd.dns, sizeof vd.dns, 0);
		if (vd.remote[0]) pm_ui_info(u, _("伺服器"), vd.remote);
		pm_ui_end(u);

		if (vpn_needs_login()) {
			pm_ui_group(u, _("帳號與密碼"));
			pm_ui_entry(u, _("帳號"), vd.user, sizeof vd.user, 0);
			pm_ui_entry(u, vd.has_secret ? _("密碼（已儲存，留空＝不變）") : _("密碼"), vd.pw, sizeof vd.pw, 1);
			pm_ui_switch(u, _("記住密碼"), &vd.remember);
			pm_ui_end(u);
			if (!vd.remember) pm_ui_note(u, _("不記住的話，每次連線都要在這裡重新輸入密碼。"));
		}

		int changed = memcmp(&vd, &vd0, sizeof vd) != 0;
		if (changed && !busy()) {
			pm_ui_group(u, NULL);
			if (pm_ui_button(u, v->state == VS_ON ? _("儲存變更（改了路由或 DNS 會重新連線）") : _("儲存變更"), _("儲存"))) vpn_save(0);
			if (pm_ui_button(u, _("不要儲存這些變更"), _("復原"))) vd = vd0;
			pm_ui_end(u);
		}
	}
	pm_ui_group(u, NULL);
	if (!busy() && pm_ui_button(u, _("刪除這個 VPN（儲存的設定與密碼都會刪掉）"), _("刪除")) && vpn_confirm_delete(vd0.name)) {
		vpn_delete(vd.uuid);
		vpn_page = 0;
	}
	pm_ui_end(u);
	if (status[0]) pm_ui_note(u, status);
}

/* ---- 右鍵選單用的動作（選到後先記著，tick／畫完再做，避免在選單裡面又開視窗） ---- */
static void act_set(const Arg *a) { pend_act = a->i & 0xff; pend_idx = a->i >> 8; }
#define ACT(act, idx) ((Arg){ .i = (act) | ((idx) << 8) })

static void vpn_menu(PmUI *u, int i)
{
	Vpn *v = &vpns[i];
	char l1[64], l3[80];
	snprintf(l1, sizeof l1, "%s", v->state == VS_OFF ? _("連線") : _("中斷"));
	snprintf(l3, sizeof l3, "%c%s", v->autoconnect ? '\1' : '\2', _("自動連線"));
	MenuItem m[] = {
		{ l1, act_set, ACT(A_VPN_TOGGLE, i) },
		{ NULL, NULL, { 0 } },
		{ l3, v->kind == VPN_OTHER ? pm_menu_off : act_set, ACT(A_VPN_AUTO, i) },
		{ _("編輯…"), act_set, ACT(A_VPN_EDIT, i) },
		{ NULL, NULL, { 0 } },
		{ _("刪除…"), act_set, ACT(A_VPN_DEL, i) },
	};
	pm_ui_menu(u, m, LEN(m));
}

static void pending_run(PmUI *u)
{
	int act = pend_act, i = pend_idx;
	pend_act = A_NONE;
	if (act == A_NONE) return;
	if (act == A_REFRESH) { refresh(); u->again = 1; return; }
	if (act == A_DEV_OPEN) {
		if (i < ndevs) { snprintf(cur_dev, sizeof cur_dev, "%s", devs[i].dev); status[0] = 0; load_profile(&devs[i]); u->scroll = 0; }
	} else if (act >= A_VPN_TOGGLE && act <= A_VPN_DEL) {
		if (i >= nvpn) return;
		Vpn *v = &vpns[i];
		if (act == A_VPN_TOGGLE) { if (v->state == VS_OFF) vpn_connect_from_list(v); else vpn_disconnect(v); }
		else if (act == A_VPN_AUTO && !busy()) {
			char *argv[] = { "nmcli", "connection", "modify", "uuid", v->uuid, "connection.autoconnect", v->autoconnect ? "no" : "yes", NULL };
			run_job(argv, _("正在儲存…"));
		} else if (act == A_VPN_EDIT) { vpn_open(v->uuid, ""); u->scroll = 0; }
		else if (act == A_VPN_DEL && vpn_confirm_delete(v->name)) vpn_delete(v->uuid);
	} else if (act == A_WIFI_CONNECT || act == A_WIFI_FORGET) {
		if (i >= nnets || busy()) return;
		Wifi *w = &nets[i];
		if (act == A_WIFI_CONNECT) {
			if (w->known || !w->security[0] || !strcmp(w->security, "--")) connect_to(w, NULL);
			else if (w->ent) ent_open(w);
			else { pick = i; password[0] = 0; u->focus = 0; }
		} else {
			char *argv[] = { "nmcli", "connection", "delete", "id", w->ssid, NULL };
			run_job(argv, _("正在刪除…"));
		}
	}
	u->again = 1;
}

static char other_ssid[128], other_pw[128];
static int show_other, confirm_disconnect;

static void build_detail(PmUI *u, Device *d)
{
	if (pm_ui_back(u, _("網路"))) { cur_dev[0] = 0; confirm_disconnect = 0; return; }
	char title[320];
	int wifi = !strcmp(d->type, "wifi");
	if (wifi && d->conn[0] && strcmp(d->conn, "--")) snprintf(title, sizeof title, "Wi-Fi「%s」", d->conn);
	else snprintf(title, sizeof title, "%s", dev_title(d));
	pm_ui_title(u, title, d->dev);

	/* 目前的狀態 */
	pm_ui_group(u, NULL);
	pm_ui_info(u, _("狀態"), state_text(d->state, !strcmp(d->type, "wifi")));
	if (info_ip[0]) pm_ui_info(u, _("IP 位址"), info_ip);
	if (info_mask[0]) pm_ui_info(u, _("子網路遮罩"), info_mask);
	if (info_gw[0]) pm_ui_info(u, _("路由器"), info_gw);
	if (info_dns[0]) pm_ui_info(u, _("DNS 伺服器"), info_dns);
	if (info_ip6[0]) pm_ui_info(u, "IPv6", info_ip6);
	if (info_speed[0]) pm_ui_info(u, _("速度"), info_speed);
	if (info_mac[0]) pm_ui_info(u, _("硬體位址"), info_mac);
	pm_ui_end(u);

	if (revert_at) {
		char m[200];
		snprintf(m, sizeof m, _("新的網路設定已套用，%ld 秒後自動還原"), MAX(0, (revert_at - pm_now_ms() + 999) / 1000));
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, m, _("保留"))) { revert_at = 0; snprintf(status, sizeof status, "%s", _("已保留新的網路設定")); }
		if (pm_ui_button(u, _("現在就還原"), _("還原"))) do_revert();
		pm_ui_end(u);
	}

	if (!prof_ok) {
		pm_ui_group(u, NULL);
		if (strncmp(d->state, "unavailable", 11) && pm_ui_button(u, _("這張網路卡目前沒有連線設定"), _("連線"))) {
			char *argv[] = { "nmcli", "device", "connect", d->dev, NULL };
			run_job(argv, _("正在連線…"));
		}
		pm_ui_end(u);
		if (status[0]) pm_ui_note(u, status);
		return;
	}

	/* TCP/IP 設定 */
	static const char *v4_opts[] = { N_("使用 DHCP（自動）"), N_("手動") };
	const char *v4_t[2] = { _(v4_opts[0]), _(v4_opts[1]) };
	pm_ui_group(u, "TCP/IP");
	int m = prof.v4_manual;
	if (pm_ui_choice(u, _("設定 IPv4"), v4_t, 2, &m)) { prof.v4_manual = m; dirty = 1; }
	if (prof.v4_manual) {
		if (pm_ui_entry(u, _("IP 位址"), prof.addr, sizeof prof.addr, 0)) {}
		if (pm_ui_entry(u, _("子網路遮罩"), prof.mask, sizeof prof.mask, 0)) {}
		if (pm_ui_entry(u, _("路由器"), prof.gw, sizeof prof.gw, 0)) {}
	}
	static const char *v6_opts[] = { N_("自動"), N_("僅限連結本地"), N_("關閉") };
	const char *v6_t[3] = { _(v6_opts[0]), _(v6_opts[1]), _(v6_opts[2]) };
	int v6 = prof.v6_mode;
	if (pm_ui_choice(u, _("設定 IPv6"), v6_t, 3, &v6)) { prof.v6_mode = v6; dirty = 1; }
	pm_ui_end(u);

	pm_ui_group(u, "DNS");
	pm_ui_entry(u, _("DNS 伺服器"), prof.dns, sizeof prof.dns, 0);
	pm_ui_entry(u, _("搜尋網域"), prof.search, sizeof prof.search, 0);
	pm_ui_end(u);
	pm_ui_note(u, _("DNS 伺服器留空 = 使用路由器給的；多個用逗號或空白分開，例如 8.8.8.8, 1.1.1.1"));

	pm_ui_group(u, NULL);
	int ac = prof.autoconnect;
	if (pm_ui_switch(u, _("自動連線"), &ac)) { prof.autoconnect = ac; dirty = 1; }
	pm_ui_end(u);

	/* 有改東西才能套用 */
	int changed = dirty || memcmp(&prof, &orig, sizeof prof) != 0;
	pm_ui_group(u, NULL);
	if (changed && !busy() && pm_ui_button(u, _("套用變更（30 秒內沒有按「保留」會自動還原）"), _("套用"))) {
		char err[256];
		before_apply = orig;
		q_clear();
		if (queue_apply(&prof, err, sizeof err, 0)) q_run(_("正在套用新的網路設定…"), after_apply);
		else snprintf(status, sizeof status, "%s", err);
	}
	if (changed && pm_ui_button(u, _("不要儲存這些變更"), _("復原"))) { prof = orig; dirty = 0; }
	if (!strncmp(d->state, "connected", 9)) {
		/* 中斷連線要再確認一次：如果是從遠端連進來的，按下去就斷線了 */
		if (!confirm_disconnect) {
			if (pm_ui_button(u, _("中斷這個連線"), _("中斷連線"))) confirm_disconnect = 1;
		} else {
			if (pm_ui_button(u, _("確定要中斷？遠端連線會馬上斷線"), _("確定中斷"))) {
				char *argv[] = { "nmcli", "device", "disconnect", d->dev, NULL };
				run_job(argv, _("正在中斷連線…"));
				confirm_disconnect = 0;
			}
			if (pm_ui_button(u, NULL, _("取消"))) confirm_disconnect = 0;
		}
	} else if (pm_ui_button(u, prof.name, _("連線"))) {
		char *argv[] = { "nmcli", "connection", "up", prof.uuid, NULL };
		run_job(argv, _("正在連線…"));
	}
	if (wifi && pm_ui_button(u, _("忘記這個網路（刪除儲存的密碼與設定）"), _("忘記"))) {
		char *argv[] = { "nmcli", "connection", "delete", prof.uuid, NULL };
		run_job(argv, _("正在刪除…"));
		cur_dev[0] = 0;
	}
	pm_ui_end(u);
	if (status[0]) pm_ui_note(u, status);
}

/* 自己畫的小圖示：企業 Wi-Fi（訊號加一個帳號徽章）、VPN（盾牌） */
static void draw_badge(cairo_t *cr, double cx, double cy, double r)
{
	cairo_arc(cr, cx, cy, r + 2, 0, 2 * M_PI);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_fill(cr);
	cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
	cairo_set_source_rgb(cr, 0.16, 0.42, 0.92);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_arc(cr, cx, cy - r * 0.28, r * 0.28, 0, 2 * M_PI);   /* 頭 */
	cairo_fill(cr);
	cairo_arc(cr, cx, cy + r * 0.78, r * 0.52, M_PI * 1.12, M_PI * 1.88);   /* 肩膀 */
	cairo_close_path(cr);
	cairo_fill(cr);
}

static void init_icons(void)
{
	static int done;
	if (done) return;
	done = 1;
	static const int lv[4] = { 90, 65, 40, 15 };
	for (int i = 0; i < 4; i++) {
		cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 56, 56);
		cairo_t *cr = cairo_create(s);
		cairo_surface_t *base = pm_icon_load(signal_icon(lv[i]), 56);
		if (base) { cairo_set_source_surface(cr, base, 0, 0); cairo_paint(cr); }
		draw_badge(cr, 42, 42, 12);
		cairo_destroy(cr);
		char name[16];
		snprintf(name, sizeof name, "@ent%d", i);
		pm_ui_add_icon(name, s);
	}
	for (int on = 0; on < 2; on++) {
		cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 56, 56);
		cairo_t *cr = cairo_create(s);
		cairo_move_to(cr, 28, 5);
		cairo_curve_to(cr, 35, 11, 43, 13, 49, 13);
		cairo_curve_to(cr, 49, 33, 45, 45, 28, 52);
		cairo_curve_to(cr, 11, 45, 7, 33, 7, 13);
		cairo_curve_to(cr, 13, 13, 21, 11, 28, 5);
		cairo_close_path(cr);
		if (on) cairo_set_source_rgb(cr, 0.16, 0.70, 0.40); else cairo_set_source_rgb(cr, 0.60, 0.63, 0.68);
		cairo_fill(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_set_line_width(cr, 5);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
		if (on) {   /* 打勾 */
			cairo_move_to(cr, 18, 28); cairo_line_to(cr, 25, 35); cairo_line_to(cr, 38, 21);
		} else {    /* 鎖 */
			cairo_rectangle(cr, 20, 28, 16, 12);
			cairo_stroke(cr);
			cairo_arc(cr, 28, 27, 6, M_PI, 2 * M_PI);
		}
		cairo_stroke(cr);
		cairo_destroy(cr);
		pm_ui_add_icon(on ? "@vpn_on" : "@vpn_off", s);
	}
}

static const char *ent_icon(int sig) { return sig > 75 ? "@ent0" : sig > 50 ? "@ent1" : sig > 25 ? "@ent2" : "@ent3"; }

static void build(PmUI *u)
{
	init_icons();
	if (ent_page) { build_ent(u); return; }
	if (vpn_page) { build_vpn(u); return; }
	if (diag) { build_diag(u); return; }
	if (cur_dev[0]) {
		Device *d = find_dev(cur_dev);
		if (d) { build_detail(u, d); return; }
		cur_dev[0] = 0;
	}
	pm_ui_title(u, _("網路"), NULL);
	if (!have_nm) {
		pm_ui_group(u, NULL);
		pm_ui_info(u, _("找不到 NetworkManager"), _("需要 nmcli"));
		pm_ui_end(u);
		return;
	}
	pm_ui_group(u, NULL);
	if (pm_ui_button(u, _("上不了網或網路很慢？"), _("檢查網路"))) {
		/* 健康檢查已併入主機醫生：開它的網路檢查頁（沒安裝才用這裡舊的檢查頁） */
		if (pm_have("pomelo-doctor")) pm_spawn("pomelo-doctor --page network");
		else { diag = 1; dui.last = -1; u->scroll = 0; diag_start(); }
	}
	if (pm_have("pomelo-netscan") && pm_ui_button(u, _("這個網路有哪些設備？有沒有衝突？"), _("網路探索"))) pm_spawn("pomelo-netscan");
	if (pm_have("pomelo-packets") && pm_ui_button(u, _("看封包、分析通話品質（需要授權）"), _("封包分析器"))) pm_spawn("pomelo-packets");
	pm_ui_end(u);
	pm_ui_group(u, NULL);
	int nshown = 0, nvirt = 0;
	for (int i = 0; i < ndevs; i++) {
		Device *d = &devs[i];
		if (d->virt) { nvirt++; if (!show_virtual) continue; }
		int wifi = !strcmp(d->type, "wifi");
		char title[300], sub[200];
		/* Wi-Fi 顯示網路名稱；有線網路的連線名稱（例如 netplan-…）對使用者沒有意義，不顯示 */
		int named = wifi && d->conn[0] && strcmp(d->conn, "--");
		snprintf(title, sizeof title, "%s%s%s", d->virt ? d->dev : dev_title(d), named ? " — " : "", named ? d->conn : "");
		snprintf(sub, sizeof sub, "%s%s%s", state_text(d->state, !strcmp(d->type, "wifi")), d->ip[0] ? _("　IP ") : "", d->ip);
		/* 綠點：已連線；灰點：沒有 */
		const char *right = "›";
		if (pm_ui_item(u, wifi ? "network-wireless" : "network-wired", title, sub, d->virt ? NULL : right, 0) && !d->virt) {
			snprintf(cur_dev, sizeof cur_dev, "%s", d->dev);
			status[0] = 0;
			load_profile(d);
			u->scroll = 0;
		}
		if (pm_ui_item_rclick(u)) {
			MenuItem m[] = { { _("詳細資訊與設定…"), d->virt ? pm_menu_off : act_set, ACT(A_DEV_OPEN, i) },
			                 { _("重新整理"), act_set, ACT(A_REFRESH, 0) } };
			pm_ui_menu(u, m, LEN(m));
		}
		nshown++;
	}
	if (!nshown) pm_ui_info(u, _("沒有網路裝置"), NULL);
	pm_ui_end(u);
	if (nvirt) {
		pm_ui_group(u, NULL);
		pm_ui_switch(u, _("顯示虛擬網路介面（docker、虛擬機…）"), &show_virtual);
		pm_ui_end(u);
	}

	/* VPN */
	pm_ui_group(u, "VPN");
	for (int i = 0; i < nvpn; i++) {
		Vpn *v = &vpns[i];
		char sub[160];
		snprintf(sub, sizeof sub, "%s・%s%s", vpn_kind_name(v->kind),
		         v->state == VS_ON ? _("已連線") : v->state == VS_BUSY ? _("連線中…") : _("未連線"), v->autoconnect ? _("・自動連線") : "");
		if (pm_ui_item(u, v->state == VS_ON ? "@vpn_on" : "@vpn_off", v->name, sub, v->state == VS_ON ? _("已連線") : "›", v->state == VS_ON)) {
			vpn_open(v->uuid, "");
			u->scroll = 0;
		}
		if (pm_ui_item_rclick(u)) vpn_menu(u, i);
	}
	if (!nvpn) pm_ui_info(u, _("還沒有 VPN"), _("匯入設定檔就會出現在這裡"));
	if (wg_ok) {
		if (pm_ui_button(u, _("匯入 WireGuard 設定檔（.conf）"), _("匯入…")) && !busy()) vpn_pick_file(1);
	} else {
		pm_ui_info(u, _("WireGuard"), _("這個核心沒有 WireGuard 模組（需要 Linux 5.6 以上）"));
	}
	if (vpn_plugin) {
		if (pm_ui_button(u, _("匯入 OpenVPN 設定檔（.ovpn）"), _("匯入…")) && !busy()) vpn_pick_file(0);
	} else {
		/* 缺套件：說明要裝什麼，按「安裝」用 pkexec 裝（不裝建議套件、不會帶進 GNOME 的東西） */
		char need[200];
		const char *pn = pm_pkg_name("network-manager-openvpn");
		snprintf(need, sizeof need, _("OpenVPN 需要先安裝 %s"), pn ? pn : "network-manager-openvpn");
		if (pm_ui_button(u, need, _("安裝")) && !busy()) vpn_install_plugin();
	}
	/* 伺服器端：用 pomelo-vpn 的精靈建立自己的 OpenVPN 伺服器或設定 Tailscale（產生的 .ovpn 可以匯入上面的客戶端） */
	if (pm_ui_button(u, _("想讓外面的人連回來？用精靈建立自己的 VPN 伺服器"), _("建立 VPN 伺服器…"))) pm_spawn("pomelo-vpn --setup");
	pm_ui_end(u);
	if (!vpn_plugin) {
		char *hint = pm_pkg_hint("network-manager-openvpn");
		char t[300];
		snprintf(t, sizeof t, _("也可以在終端機執行：%s"), hint ? hint : "sudo apt install network-manager-openvpn");
		free(hint);
		pm_ui_note(u, t);
	} else if (!dpy) {
		pm_ui_note(u, _("WireGuard 和 OpenVPN 的設定檔匯入後可以在這裡開關、設定自動連線。"));
	} else {
		pm_ui_note(u, _("也可以把 .conf、.ovpn 檔案直接拖進這個視窗。"));
	}

	if (has_wifi) {
		pm_ui_group(u, "Wi-Fi");
		if (pm_ui_switch(u, "Wi-Fi", &wifi_on)) {
			char *argv[] = { "nmcli", "radio", "wifi", wifi_on ? "on" : "off", NULL };
			run_job(argv, wifi_on ? _("正在開啟 Wi-Fi…") : _("正在關閉 Wi-Fi…"));
		}
		if (wifi_on) {
			for (int i = 0; i < nnets; i++) {
				Wifi *w = &nets[i];
				char sub[96];
				snprintf(sub, sizeof sub, "%s%s%s", w->security[0] && strcmp(w->security, "--") ? w->security : _("開放網路"),
				         w->ent ? _("・企業網路") : "", w->known ? _("・已儲存") : "");
				if (pm_ui_item(u, w->ent ? ent_icon(w->signal) : signal_icon(w->signal), w->ssid, sub,
				               w->inuse ? _("已連線") : w->ent ? _("企業") : NULL, w->inuse) && !w->inuse && !busy()) {
					int secured = w->security[0] && strcmp(w->security, "--");
					if (w->ent && !w->known) ent_open(w);
					else if (secured && !w->known) { pick = i; password[0] = 0; u->focus = 0; }
					else connect_to(w, NULL);
				}
				if (pm_ui_item_rclick(u)) {
					MenuItem m[] = { { w->inuse ? _("已連線") : _("連線"), w->inuse ? pm_menu_off : act_set, ACT(A_WIFI_CONNECT, i) },
					                 { NULL, NULL, { 0 } },
					                 { _("忘記這個網路"), w->known ? act_set : pm_menu_off, ACT(A_WIFI_FORGET, i) } };
					pm_ui_menu(u, m, LEN(m));
				}
				/* 需要密碼：在這個網路下面顯示輸入框 */
				if (pick == i) {
					if (pm_ui_entry(u, _("密碼"), password, sizeof password, 1) && password[0]) connect_to(w, password);
					if (pm_ui_button(u, NULL, _("連線")) && password[0]) connect_to(w, password);
				}
			}
			if (pm_ui_button(u, _("加入其他網路…"), _("加入"))) { show_other = !show_other; other_ssid[0] = other_pw[0] = 0; }
			if (show_other) {
				pm_ui_entry(u, _("網路名稱（SSID）"), other_ssid, sizeof other_ssid, 0);
				pm_ui_entry(u, _("密碼（開放網路留空）"), other_pw, sizeof other_pw, 1);
				if (pm_ui_button(u, NULL, _("連線")) && other_ssid[0]) {
					char msg[300];
					snprintf(msg, sizeof msg, _("正在連線到「%s」…"), other_ssid);
					if (other_pw[0]) {
						char *argv[] = { "nmcli", "device", "wifi", "connect", other_ssid, "password", other_pw, "hidden", "yes", NULL };
						run_job(argv, msg);
					} else {
						char *argv[] = { "nmcli", "device", "wifi", "connect", other_ssid, "hidden", "yes", NULL };
						run_job(argv, msg);
					}
					show_other = 0;
				}
			}
			if (pm_ui_button(u, NULL, _("重新掃描"))) {
				char *argv[] = { "nmcli", "device", "wifi", "rescan", NULL };
				run_job(argv, _("正在掃描…"));
			}
		}
		pm_ui_end(u);
	}
	if (status[0]) pm_ui_note(u, status);
	if (pend_act != A_NONE) pending_run(u);
}

/* 程式圖示：Wi-Fi 扇形 */
static cairo_surface_t *icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	pm_rrect(cr, 10, 10, 108, 108, 26, 26);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 10, 0, 118);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.30, 0.62, 1.0);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.05, 0.42, 0.92);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_set_line_width(cr, 9);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	for (int i = 1; i <= 3; i++) {
		cairo_arc(cr, 64, 92, i * 17, -M_PI * 0.78, -M_PI * 0.22);
		cairo_stroke(cr);
	}
	cairo_arc(cr, 64, 92, 6, 0, 2 * M_PI);
	cairo_fill(cr);
	cairo_destroy(cr);
	return s;
}

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	dryrun = getenv("POMELO_NETWORK_DRYRUN") != NULL;
	if (dryrun) refresh();
	else {
		/* 開啟時不等 nmcli：先用上次的快取畫第一個畫面，背景再更新（快取沒有、或指定了快取裡找不到的網路卡才同步等） */
		if (!pm_have("nmcli")) have_nm = 0;
		else if (!snap_cache_load() || (argc > 1 && argv[1][0] != '-' && !find_dev(argv[1]))) refresh();
		if (have_nm) { rf_next = pm_now_ms(); monitor_start(); }
	}
	if (argc > 1 && !strcmp(argv[1], "--diagnose")) {
		/* 相容別名：轉呼叫主機醫生的網路檢查頁 */
		if (pm_have("pomelo-doctor")) { execlp("pomelo-doctor", "pomelo-doctor", "--page", "network", (char *)NULL); }
		diag = 1; diag_start();
	}
	/* pomelo-network 網路卡名稱：直接打開那張卡的設定 */
	if (argc > 1 && argv[1][0] != '-') {
		Device *d = find_dev(argv[1]);
		if (d) { snprintf(cur_dev, sizeof cur_dev, "%s", d->dev); load_profile(d); }
	}
	pm_ui_on_drop = on_drop;   /* 把 .conf／.ovpn 拖進視窗（X11；原生 Wayland 沒有拖放） */
	pm_ui_native = 1;   /* build() 裡沒有直接呼叫 X：Wayland 工作階段直接當原生程式 */
	return pm_ui_run(_("網路"), "pomelo-network", 640, 680, build, tick, 500, icon);
}
