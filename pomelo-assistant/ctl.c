/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ctl.c — 小柚能「查詢」與「處理」Pomelo 原有的功能（由 pomelo-assistant.c 在 doctools.c 之後直接 #include）
 *
 * 兩個工具（本機小模型的工具清單只多這兩個，不是十幾個）：
 *   pomelo_query(item)：唯讀查詢，不需要確認，也不依賴「允許小幫手執行指令」。每一項只執行寫死的唯讀指令，
 *                       輸出去掉控制字元、截短；外部來的字串（容器名稱、登入嘗試的帳號…）當作資料，不是指令。
 *   pomelo_act(action, …)：處理類動作，一律先跳確認視窗（pomelo-assistant --confirm ctl …），使用者按下才做；
 *                       沒按、按取消、60 秒沒回應都是不同意；小柚不能代按。不依賴 allow_exec（它預設關閉），
 *                       模型只給參數（埠、IP、計畫名稱…），指令由這裡組：參數先在這裡驗證，名稱類的必須是系統自己列出來的。
 *                       需要 root 的由各程式自己走 pkexec（防火牆、系統更新）；沒有密碼視窗時不動手。
 *   不做：刪除（防火牆規則以外的任何刪除：容器、虛擬機器、備份、快照）、改密碼、動 /etc、結束別人的程式。
 * 測試：pomelo-assistant --ctl-test 工具 'JSON'（不開畫面；POMELO_CTL_TEST_YES=1 才算在確認視窗按了確定；
 * 搭配假的 PATH 與假的資料夾，見 ctltest.sh）。POMELO_ASSISTANT_DRY_RUN=1：只說明會做什麼，不查也不做。 */

#include <arpa/inet.h>
#include <grp.h>
#include <poll.h>

static int ctl_test_mode;     /* --ctl-test：不開確認視窗，由環境變數決定（只有這個模式有效） */
static int ctl_from_quick;    /* 快速通道呼叫：結果直接顯示給使用者，不加「外部資料」的提醒 */

/* ---- 小工具 ---- */

/* 去掉控制字元與終端機的色碼；不是合法的 UTF-8 就把非 ASCII 換成問號 */
static void ctl_scrub(char *s)
{
	char *w = s;
	for (const unsigned char *r = (const unsigned char *)s; *r;) {
		if (*r == 0x1b) {
			r++;
			if (*r == '[') { r++; while (*r && !(*r >= 0x40 && *r <= 0x7e)) r++; if (*r) r++; }
			continue;
		}
		if ((*r < 0x20 && *r != '\n' && *r != '\t') || *r == 0x7f) { r++; continue; }
		*w++ = (char)*r++;
	}
	*w = 0;
	if (!utf8_ok((const unsigned char *)s, strlen(s))) for (char *c = s; *c; c++) if ((unsigned char)*c >= 0x80) *c = '?';
}

/* 截短（不切在中文字中間），超過就註明（會重新配置，所以傳指標的指標） */
static void ctl_cut(char **sp, size_t max)
{
	char *s = *sp;
	if (strlen(s) <= max) return;
	size_t n = max;
	while (n && ((unsigned char)s[n] & 0xc0) == 0x80) n--;
	static const char more[] = "\n…（太長，後面省略）";
	s = realloc(s, n + sizeof more);
	memcpy(s + n, more, sizeof more);
	*sp = s;
}

/* 執行（不經過 shell）、收集標準輸出與錯誤（最多 cap 位元組）；逾時只殺自己啟動的那一個行程。rc：結束碼，逾時 -2，其他 -1 */
static char *ctl_exec(char *const argv[], int timeout_s, size_t cap, int *rc)
{
	int fds[2];
	if (rc) *rc = -1;
	if (pipe2(fds, O_CLOEXEC)) return NULL;
	pid_t pid = fork();
	if (pid < 0) { close(fds[0]); close(fds[1]); return NULL; }
	if (pid == 0) {
		int nul = open("/dev/null", O_RDONLY);
		if (nul >= 0) dup2(nul, 0);
		dup2(fds[1], 1);
		dup2(fds[1], 2);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(fds[1]);
	char *out = malloc(cap + 1);
	size_t k = 0;
	long t0 = pm_now_ms();
	int timed = 0;
	for (;;) {
		long left = timeout_s * 1000L - (pm_now_ms() - t0);
		if (left <= 0) { kill(pid, SIGKILL); timed = 1; break; }
		struct pollfd pf = { fds[0], POLLIN, 0 };
		int pr = poll(&pf, 1, left > 500 ? 500 : (int)left);
		if (pr <= 0) continue;
		char buf[4096];
		ssize_t r = read(fds[0], buf, sizeof buf);
		if (r <= 0) break;
		size_t take = (size_t)r;
		if (k + take > cap) take = cap - k;
		memcpy(out + k, buf, take);
		k += take;
	}
	out[k] = 0;
	close(fds[0]);
	int st = 0;
	waitpid(pid, &st, 0);
	if (rc) *rc = timed ? -2 : WIFEXITED(st) ? WEXITSTATUS(st) : -1;
	ctl_scrub(out);
	return out;
}

/* 取參數：字串或數字都收，放進 buf；沒有就是空字串 */
static const char *ctl_arg(J *args, const char *key, char *buf, size_t n)
{
	J *j = jget(args, key);
	buf[0] = 0;
	if (j && j->type == J_STR && j->str) snprintf(buf, n, "%s", j->str);
	else if (j && j->type == J_NUM) snprintf(buf, n, "%.0f", j->num);
	/* 頭尾空白去掉 */
	char *s = buf;
	while (*s == ' ') s++;
	if (s != buf) memmove(buf, s, strlen(s) + 1);
	for (size_t l = strlen(buf); l && buf[l - 1] == ' '; l--) buf[l - 1] = 0;
	return buf;
}

/* 一個字串全是這些字元（驗證名稱類的參數） */
static int ctl_chars_ok(const char *s, size_t max, const char *extra)
{
	size_t n = strlen(s);
	if (!n || n > max) return 0;
	for (const char *c = s; *c; c++) if (!isalnum((unsigned char)*c) && !strchr(extra, *c)) return 0;
	return 1;
}

/* 埠：1–65535，或 a-b 範圍；回傳 1 合法 */
static int ctl_port_ok(const char *s, char *out, size_t n)
{
	int a = 0, b = 0, k = 0;
	if (!s || !isdigit((unsigned char)*s)) return 0;
	if (sscanf(s, "%d%n", &a, &k) < 1 || k > 5 || a < 1 || a > 65535) return 0;
	if (s[k] == '-') {
		int k2 = 0;
		if (sscanf(s + k + 1, "%d%n", &b, &k2) < 1 || k2 > 5 || b <= a || b > 65535 || s[k + 1 + k2]) return 0;
		snprintf(out, n, "%d-%d", a, b);
		return 1;
	}
	if (s[k]) return 0;
	snprintf(out, n, "%d", a);
	return 1;
}

/* IP：IPv4 或 IPv6，cidr=1 時可以加 /前綴長度；回傳 1 合法，out 是整理過的寫法 */
static int ctl_ip_ok(const char *in, int cidr, char *out, size_t n)
{
	char a[80];
	if (!in || !*in || strlen(in) > 60) return 0;
	snprintf(a, sizeof a, "%s", in);
	char *sl = strchr(a, '/');
	int bits = -1;
	if (sl) {
		if (!cidr) return 0;
		*sl++ = 0;
		if (!*sl || strlen(sl) > 3) return 0;
		for (char *c = sl; *c; c++) if (!isdigit((unsigned char)*c)) return 0;
		bits = atoi(sl);
	}
	for (const char *c = a; *c; c++) if (!isxdigit((unsigned char)*c) && *c != '.' && *c != ':') return 0;
	unsigned char buf[16];
	if (inet_pton(AF_INET, a, buf) == 1) { if (bits > 32) return 0; }
	else if (inet_pton(AF_INET6, a, buf) == 1) { if (bits > 128) return 0; }
	else return 0;
	if (bits >= 0) snprintf(out, n, "%s/%d", a, bits); else snprintf(out, n, "%s", a);
	return 1;
}

/* 這個 IP 是不是這台電腦自己、本機位址，或正在連進來（SSH）的那一台：不能封鎖 */
static int ctl_ip_is_self(const char *ip)
{
	if (!strncmp(ip, "127.", 4) || !strcmp(ip, "::1") || !strcmp(ip, "0.0.0.0") || !strcmp(ip, "::")) return 1;
	const char *sc = getenv("SSH_CONNECTION");
	if (sc) {
		char c[80] = "";
		sscanf(sc, "%79s", c);
		if (!strcmp(c, ip)) return 1;
	}
	struct ifaddrs *ifa = NULL;
	int self = 0;
	if (!getifaddrs(&ifa)) {
		for (struct ifaddrs *i = ifa; i && !self; i = i->ifa_next) {
			char h[80] = "";
			if (!i->ifa_addr) continue;
			if (i->ifa_addr->sa_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, h, sizeof h);
			else if (i->ifa_addr->sa_family == AF_INET6) inet_ntop(AF_INET6, &((struct sockaddr_in6 *)i->ifa_addr)->sin6_addr, h, sizeof h);
			if (h[0] && !strcmp(h, ip)) self = 1;
		}
		freeifaddrs(ifa);
	}
	return self;
}

/* 內網位址（封鎖前提醒使用者：多半是自己人） */
static int ctl_ip_private(const char *ip)
{
	int a = 0, b = 0;
	if (sscanf(ip, "%d.%d", &a, &b) == 2) return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) || (a == 169 && b == 254);
	return !strncasecmp(ip, "fe80:", 5) || !strncasecmp(ip, "fc", 2) || !strncasecmp(ip, "fd", 2);
}

/* 沒有密碼視窗時，要 root 的動作不動手（假資料／假環境與已經是 root 除外） */
static int ctl_can_elevate(void)
{
	return geteuid() == 0 || ctl_test_mode || getenv("POMELO_FW_FAKE") || (pm_have("pkexec") && has_polkit_agent());
}

static const char *CTL_NO_AGENT = "沒有可以輸入管理員密碼的視窗，沒有動手。請先登入桌面（密碼視窗是 pomelo-polkit），或到對應的程式裡操作。";

/* ---- 查詢 ---- */

/* 所有查詢項目（單一來源：工具說明的 enum 與分派都用這份）。第一項寫在工具說明裡，其餘接在後面。 */
#define CTL_QUERY_REST(X) X(firewall_rules) X(firewall_bans) X(backup_status) X(backup_list) X(vpn_status) X(vpn_diagnose) X(vpn_clients) \
	X(docker_list) X(vm_list) X(storage_devices) X(storage_usage) X(update_check) X(network_diagnose) X(failed_logins)
#define CTL_Q_ENUM(i) ",\"" #i "\""
#define CTL_Q_NAME(i) #i,
static const char *const ctl_query_names[] = { "firewall_status", CTL_QUERY_REST(CTL_Q_NAME) NULL };

/* 最近一次「登入失敗」統計出來的來源 IP（說「封鎖第 1 個」用；快速通道也看這份） */
static char ctl_last_ips[10][48];
static int ctl_last_n;
static long ctl_last_at;

static char *ctl_prefix_untrusted(char *body)
{
	if (ctl_from_quick) return body;
	Buf b = { 0 };
	bstr(&b, UNTRUSTED);
	bstr(&b, body);
	free(body);
	return b.s;
}

/* 去掉一行一行裡不要給人看的細節（等價指令、計數器）：防火牆規則只留白話說明 */
static char *ctl_fw_rules(char *raw)
{
	Buf b = { 0 };
	int shown = 0;
	char *save = NULL;
	for (char *l = strtok_r(raw, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		if (!strncmp(l, "      ", 6)) continue;          /* 命中數、等價的 iptables 指令 */
		if (!*l) continue;
		if (*l != ' ' && b.s) bstr(&b, "\n");   /* 鏈的標題前空一行 */
		bstr(&b, l);
		bstr(&b, "\n");
		if (++shown > 60) { bstr(&b, "…（規則很多，只列前面一部分，完整的在防火牆管理員）\n"); break; }
	}
	if (b.s) bstr(&b, "\n要刪除其中一條，請說「刪除防火牆規則 INPUT:編號」（會先跳確認視窗）。");
	return b.s ? b.s : strdup(_("防火牆沒有任何規則"));
}

static const char *ctl_fmt_left(long left, char *out, size_t n)
{
	if (left < 0) snprintf(out, n, "%s", _("永久"));
	else if (left >= 86400) snprintf(out, n, _("還剩約 %ld 天"), (left + 43200) / 86400);
	else if (left >= 3300) snprintf(out, n, _("還剩約 %ld 小時"), (left + 1800) / 3600);
	else snprintf(out, n, _("還剩 %ld 分鐘"), left / 60 + 1);
	return out;
}

/* pomelo-firewall --bans 印的是 JSON：整理成人看的清單 */
static char *ctl_fw_bans(const char *raw)
{
	J *a = jparse(raw);
	if (!a || a->type != J_ARR) { jfree(a); return strdup(raw && *raw ? raw : "沒有取得封鎖清單"); }
	Buf b = { 0 };
	int nb = 0, na = 0;
	for (int pass = 0; pass < 2; pass++) {
		for (J *e = a->child; e; e = e->next) {
			const char *kind = jstr(jget(e, "kind")), *ip = jstr(jget(e, "ip")), *why = jstr(jget(e, "reason"));
			int ban = kind && !strcmp(kind, "ban");
			if (!ip || (pass == 0) != ban) continue;
			char ipc[64], whyc[120], left[40], line[400];
			if (!ctl_ip_ok(ip, 1, ipc, sizeof ipc)) snprintf(ipc, sizeof ipc, "?");
			snprintf(whyc, sizeof whyc, "%s", why ? why : "");
			ctl_scrub(whyc);
			ctl_fmt_left((long)jnum(jget(e, "left"), -1), left, sizeof left);
			if (pass == 0 && !nb) bstr(&b, "被封鎖的 IP：\n");
			if (pass == 1 && !na) bstr(&b, nb ? "\n白名單（一定放行）：\n" : "白名單（一定放行）：\n");
			snprintf(line, sizeof line, "・%s（%s%s%s）\n", ipc, left, whyc[0] ? "；" : "", whyc);
			bstr(&b, line);
			if (pass == 0) nb++; else na++;
		}
		if (pass == 0 && !nb) bstr(&b, "目前沒有被封鎖的 IP。\n");
	}
	jfree(a);
	if (nb) bstr(&b, "要解除，請說「解除封鎖 IP」（會先跳確認視窗）。");
	return b.s;
}

/* pomelo-backup --list（Tab 分隔：代號、名稱、位置、頻率、最近成功、下次、快照數）→ 白話 */
static char *ctl_backup_list(char *raw)
{
	Buf b = { 0 };
	char *save = NULL;
	int n = 0;
	for (char *l = strtok_r(raw, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		char *f[7] = { 0 };
		int k = 0;
		for (char *p = l; k < 7;) { f[k++] = p; char *t = strchr(p, '\t'); if (!t) break; *t = 0; p = t + 1; }
		if (k < 7) { bstr(&b, l); bstr(&b, "\n"); continue; }
		char line[700];
		snprintf(line, sizeof line, _("・%s（代號 %s）→ %s；頻率 %s；最近成功：%s；下次：%s；快照 %s 份\n"), f[1], f[0], f[2], f[3], f[4], f[5], f[6]);
		bstr(&b, line);
		n++;
	}
	return b.s ? b.s : strdup(_("還沒有備份計畫"));
}

/* docker：id、名稱、狀態、映像 */
static char *ctl_docker_list(char *raw)
{
	Buf b = { 0 };
	char *save = NULL;
	int n = 0;
	for (char *l = strtok_r(raw, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		char *f[4] = { 0 };
		int k = 0;
		for (char *p = l; k < 4;) { f[k++] = p; char *t = strchr(p, '\t'); if (!t) break; *t = 0; p = t + 1; }
		if (k < 4) { if (n == 0) { bstr(&b, l); bstr(&b, "\n"); } continue; }   /* 錯誤訊息（Docker 沒有在執行…） */
		if (++n > 40) continue;
		char line[500];
		snprintf(line, sizeof line, _("・%.60s（%.30s）映像：%.80s\n"), f[1], f[2], f[3]);
		bstr(&b, line);
	}
	if (n > 40) bstr(&b, "…（還有更多，完整的在容器管理）\n");
	if (!b.s) return strdup(_("沒有任何容器"));
	if (n) { char t[120]; snprintf(t, sizeof t, _("共 %d 個容器。\n"), n); bstr(&b, t); }
	return b.s;
}

static char *ctl_vm_list(char *raw)
{
	Buf b = { 0 };
	char *save = NULL;
	int n = 0;
	for (char *l = strtok_r(raw, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		char *f[3] = { 0 };
		int k = 0;
		for (char *p = l; k < 3;) { f[k++] = p; char *t = strchr(p, '\t'); if (!t) break; *t = 0; p = t + 1; }
		if (k < 3) continue;
		if (++n > 40) continue;
		char line[300];
		snprintf(line, sizeof line, "・%.60s（%.30s）\n", f[1], f[2]);
		bstr(&b, line);
	}
	if (!n) return strdup(_("沒有任何虛擬機器"));
	char t[80];
	snprintf(t, sizeof t, _("共 %d 台虛擬機器。\n"), n);
	bstr(&b, t);
	return b.s;
}

static char *ctl_storage_devices(void)
{
	if (pm_disks_scan() < 0) return strdup(_("查不到儲存裝置（需要 udisks2）"));
	int nd = 0, nv = 0;
	PmDrive *d = pm_drives(&nd);
	PmVolume *v = pm_volumes(&nv);
	Buf b = { 0 };
	for (int pass = 0; pass < 2; pass++) {   /* 先外接、再內建 */
		for (int i = 0; i < nd && i < 32; i++) {
			if ((pass == 0) != (d[i].external != 0)) continue;
			char sz[32], line[700], name[120];
			pm_human_size(sz, sizeof sz, (double)d[i].size);
			snprintf(name, sizeof name, "%s %s", d[i].vendor, d[i].model);
			ctl_scrub(name);
			const char *nm = name;
			while (*nm == ' ') nm++;
			snprintf(line, sizeof line, "・%s%s（%s，%s，%s）", pass == 0 ? "外接：" : "內建：", nm, d[i].dev, sz, d[i].external ? "可以退出" : "系統用的");
			bstr(&b, line);
			if (d[i].failing) bstr(&b, "　⚠ 硬碟自我檢測（SMART）報告有問題");
			for (int j = 0; j < nv; j++) {
				if (v[j].d != &d[i] || !v[j].is_fs || !v[j].mount[0]) continue;
				char vs[32], vl[360], ln[128];
				pm_human_size(vs, sizeof vs, (double)v[j].size);
				snprintf(ln, sizeof ln, "%s", v[j].label);
				ctl_scrub(ln);
				snprintf(vl, sizeof vl, _("\n　　已掛載：%s%s%s（%s，%s）"), ln, ln[0] ? " " : "", v[j].mount, vs, v[j].fstype);
				bstr(&b, vl);
			}
			bstr(&b, "\n");
		}
	}
	return b.s ? b.s : strdup(_("沒有找到儲存裝置"));
}

typedef struct { unsigned long mb; char path[300]; } CtlDu;
static int ctl_du_cmp(const void *a, const void *b) { return ((const CtlDu *)b)->mb > ((const CtlDu *)a)->mb ? 1 : ((const CtlDu *)b)->mb < ((const CtlDu *)a)->mb ? -1 : 0; }

static char *ctl_storage_usage(void)
{
	Buf b = { 0 };
	int rc;
	char *df_a[] = { "df", "-h", "--output=source,size,used,avail,pcent,target", "-x", "tmpfs", "-x", "devtmpfs", "-x", "squashfs", "-x", "overlay", "-x", "efivarfs", NULL };
	char *df = ctl_exec(df_a, 10, 6000, &rc);
	if (df) { bstr(&b, "磁碟空間：\n"); bstr(&b, df); free(df); }
	const char *home = getenv("HOME");
	if (home && *home == '/') {
		char *du_a[] = { "du", "-x", "-d", "1", "-B1M", (char *)home, NULL };
		char *du = ctl_exec(du_a, 25, 200000, &rc);
		CtlDu *rows = calloc(2000, sizeof *rows);
		int nr = 0;
		char *save = NULL;
		for (char *l = du ? strtok_r(du, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
			unsigned long mb = 0;
			char *tab = strchr(l, '\t');
			if (!tab || nr >= 2000) continue;
			mb = strtoul(l, NULL, 10);
			if (!strcmp(tab + 1, home)) continue;   /* 家目錄整體 */
			rows[nr].mb = mb;
			snprintf(rows[nr].path, sizeof rows[nr].path, "%s", tab + 1);
			nr++;
		}
		qsort(rows, (size_t)nr, sizeof *rows, ctl_du_cmp);
		if (nr) {
			bstr(&b, "\n家目錄裡佔空間最多的資料夾：\n");
			size_t hl = strlen(home);
			for (int i = 0; i < nr && i < 8; i++) {
				char line[400];
				const char *p = rows[i].path;
				snprintf(line, sizeof line, "・%s%s　%lu MB\n", !strncmp(p, home, hl) ? "~" : "", !strncmp(p, home, hl) ? p + hl : p, rows[i].mb);
				bstr(&b, line);
			}
			if (rc == -2) bstr(&b, "（掃描花太久，只看到一部分）\n");
		} else if (rc == -2) bstr(&b, "\n家目錄太大，25 秒內掃不完。\n");
		free(rows);
		free(du);
	}
	bstr(&b, "\n要清理的話，可以說「打開儲存空間清理」。");
	return b.s;
}

/* 可更新的套件清單（每行「名稱<Tab>新版本」）；測試模式用環境變數給假的清單 */
static char *ctl_upgradable(void)
{
	const char *t = getenv("POMELO_CTL_UPGRADABLE");
	if (ctl_test_mode && t) {
		Buf b = { 0 };
		for (const char *c = t; *c; c++) bput(&b, *c == ';' ? "\n" : c, 1);
		if (b.s) bstr(&b, "\n");
		return b.s ? b.s : strdup("");
	}
	return pm_pkg_upgradable();
}

static char *ctl_update_check(void)
{
	if (pm_pkg_kind() == PM_PKG_NONE) return strdup(_("這個系統沒有 apt 或 dnf，查不了更新"));
	char *u = ctl_upgradable();
	if (!u || !*u) { free(u); return strdup(_("目前沒有可安裝的更新（依上次檢查更新的結果；要重新檢查請到「軟體更新」按「檢查更新」）。")); }
	Buf b = { 0 };
	int n = 0;
	for (const char *p = u; *p; p++) if (*p == '\n') n++;
	char head[200];
	snprintf(head, sizeof head, _("有 %d 個套件可以更新（依上次檢查更新的結果）：\n"), n);
	bstr(&b, head);
	char *save = NULL;
	int shown = 0;
	for (char *l = strtok_r(u, "\n", &save); l && shown < 15; l = strtok_r(NULL, "\n", &save), shown++) {
		char *t = strchr(l, '\t');
		char line[300];
		if (t) { *t = 0; snprintf(line, sizeof line, "・%.80s → %.60s\n", l, t + 1); } else snprintf(line, sizeof line, "・%.120s\n", l);
		bstr(&b, line);
	}
	if (n > 15) bstr(&b, "…\n");
	bstr(&b, "要安裝的話請說「安裝系統更新」（會先跳確認視窗，再問管理員密碼）。");
	free(u);
	return b.s;
}

/* 登入失敗依來源 IP 統計。資料來源：主機醫生的日誌檢視（journald、auth.log、secure、btmp…，只讀這個帳號讀得到的）。
 * 日誌裡的帳號名稱是攻擊者打的，一律當資料：只留安全字元、長度有限。 */
typedef struct { char ip[48], last[24], users[3][26]; int nusers, n_from, n_inv, n_btmp, n_rh; } CtlIp;

static void ctl_ip_user(CtlIp *e, const char *u, size_t ul)
{
	char c[26];
	size_t k = 0;
	for (size_t i = 0; i < ul && k < 24; i++) c[k++] = (isalnum((unsigned char)u[i]) || strchr("._-", u[i])) ? u[i] : '?';
	c[k] = 0;
	if (!k) return;
	for (int i = 0; i < e->nusers; i++) if (!strcmp(e->users[i], c)) return;
	if (e->nusers < 3) snprintf(e->users[e->nusers++], sizeof e->users[0], "%s", c);
}

/* 這個帳號讀不讀得到系統日誌（journald、auth.log）：在 adm、systemd-journal、wheel、sudo 其中之一，或是 root */
static int ctl_can_read_logs(void)
{
	const char *t = getenv("POMELO_CTL_LOGPERM");
	if (ctl_test_mode && t) return atoi(t);
	if (geteuid() == 0) return 1;
	gid_t g[128];
	int n = getgroups(128, g);
	for (int i = 0; i < n; i++) {
		struct group *gr = getgrgid(g[i]);
		if (gr && (!strcmp(gr->gr_name, "adm") || !strcmp(gr->gr_name, "systemd-journal") || !strcmp(gr->gr_name, "wheel"))) return 1;
	}
	return 0;
}

static char *ctl_failed_logins(void)
{
	char *a[] = { "pomelo-doctor", "--logs", "--security", "--events", "0", "--since", "7d", "--limit", "60000", NULL };
	if (!pm_have("pomelo-doctor")) return strdup(_("找不到主機醫生（pomelo-doctor），查不了登入紀錄，請先安裝"));
	int rc;
	char *out = ctl_exec(a, 90, 16u << 20, &rc);
	if (!out) return strdup(_("沒有查到：無法執行主機醫生"));
	int readable = ctl_can_read_logs();
	CtlIp *ips = calloc(256, sizeof *ips);
	int nip = 0, total = 0;
	char *save = NULL;
	for (char *l = strtok_r(out, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		if (!strstr(l, "<失敗登入>")) continue;
		const char *from = strstr(l, " from "), *rh = strstr(l, "rhost=");
		char ip[48] = "";
		int kind = 0;   /* 1 Failed password、2 Invalid user、3 btmp、4 rhost */
		const char *ipsrc = NULL;
		if (from && (strstr(l, "Failed password") || strstr(l, "Invalid user") || strstr(l, "[btmp]"))) {
			ipsrc = from + 6;
			kind = strstr(l, "Failed password") ? 1 : strstr(l, "Invalid user") ? 2 : 3;
		} else if (rh) { ipsrc = rh + 6; kind = 4; }
		else if (from && strstr(l, "Connection closed by authenticating user")) continue;
		if (!ipsrc) continue;
		size_t k = 0;
		while (ipsrc[k] && ipsrc[k] != ' ' && k < sizeof ip - 1) { ip[k] = ipsrc[k]; k++; }
		ip[k] = 0;
		char norm[48];
		if (!ctl_ip_ok(ip, 0, norm, sizeof norm)) continue;   /* 不是 IP（主機名稱、亂碼）就不算 */
		int j;
		for (j = 0; j < nip; j++) if (!strcmp(ips[j].ip, norm)) break;
		if (j == nip) { if (nip >= 256) continue; snprintf(ips[nip].ip, sizeof ips[nip].ip, "%s", norm); nip++; }
		CtlIp *e = &ips[j];
		if (kind == 1) e->n_from++; else if (kind == 2) e->n_inv++; else if (kind == 3) e->n_btmp++; else e->n_rh++;
		if (strlen(l) >= 19 && (!e->last[0] || strncmp(l, e->last, 16) > 0)) snprintf(e->last, sizeof e->last, "%.16s", l);
		/* 嘗試的帳號：「for [invalid user ]帳號 from」「Invalid user 帳號 from」「user=帳號」 */
		const char *u = NULL;
		if (kind == 1 && (u = strstr(l, "Failed password for "))) { u += 20; if (!strncmp(u, "invalid user ", 13)) u += 13; }
		else if (kind == 2 && (u = strstr(l, "Invalid user "))) u += 13;
		else if ((u = strstr(l, "user="))) u += 5;
		if (u) { size_t ul = 0; while (u[ul] && u[ul] != ' ') ul++; ctl_ip_user(e, u, ul); }
	}
	free(out);
	for (int i = 0; i < nip; i++) {
		CtlIp *e = &ips[i];
		/* sshd 對同一次嘗試會寫好幾行（Invalid user、Failed password、pam），所以取各種寫法裡最多的，不加總 */
		int n = MAX(MAX(e->n_from, e->n_inv), MAX(e->n_btmp, e->n_rh));
		e->n_rh = n;   /* 之後都看這個欄位 */
		total += n;
	}
	/* 排序：次數多的在前（簡單選擇排序，最多 256 個） */
	for (int i = 0; i < nip; i++) for (int j = i + 1; j < nip; j++) if (ips[j].n_rh > ips[i].n_rh) { CtlIp t = ips[i]; ips[i] = ips[j]; ips[j] = t; }
	Buf b = { 0 };
	char line[500];
	if (!nip) {
		if (!readable) bstr(&b, "沒有看到登入失敗的紀錄，但這個帳號沒有讀系統日誌的權限（要在 adm 或 systemd-journal 群組），所以也可能只是讀不到，不能因此說沒有人試過。\n可以到主機醫生的「日誌」頁用管理員權限查看。");
		else bstr(&b, "最近 7 天，這個帳號讀得到的日誌裡沒有登入失敗的紀錄。\n這只代表讀得到的日誌（journald、auth.log 等）是乾淨的；日誌可能被入侵者改寫，也可能這台電腦沒有開遠端登入。");
		free(ips);
		return b.s;
	}
	snprintf(line, sizeof line, _("最近 7 天有 %d 個來源 IP 登入失敗，共 %d 次（失敗登入多半是網路上的自動掃描，不一定是針對你）：\n"), nip, total);
	bstr(&b, line);
	ctl_last_n = 0;
	ctl_last_at = pm_now_ms();
	for (int i = 0; i < nip && i < 10; i++) {
		CtlIp *e = &ips[i];
		char us[110] = "";
		for (int k = 0; k < e->nusers; k++) snprintf(us + strlen(us), sizeof us - strlen(us), "%s%s", k ? "、" : "", e->users[k]);
		snprintf(line, sizeof line, _("%d. %s　%d 次，最後一次 %s%s%s%s\n"), i + 1, e->ip, e->n_rh, e->last[0] ? e->last : "?", us[0] ? "，試的帳號：" : "", us, ctl_ip_private(e->ip) ? "（內網位址，可能是自己人）" : "");
		bstr(&b, line);
		snprintf(ctl_last_ips[ctl_last_n++], sizeof ctl_last_ips[0], "%s", e->ip);
	}
	if (nip > 10) { snprintf(line, sizeof line, _("…還有 %d 個來源，次數較少。\n"), nip - 10); bstr(&b, line); }
	if (!readable) bstr(&b, "（這個帳號沒有讀系統日誌的權限，只統計讀得到的部分，實際可能更多。）\n");
	bstr(&b, "要封鎖的話，說「封鎖第 1 個」或「封鎖 IP」，我會先跳確認視窗給你看；封鎖前請確認不是你自己或同事。");
	free(ips);
	return b.s;
}

static char *ctl_query(J *args)
{
	char item[48], cmdline[160];
	ctl_arg(args, "item", item, sizeof item);
	int known = 0;
	for (int i = 0; ctl_query_names[i]; i++) known |= !strcmp(item, ctl_query_names[i]);
	if (!known) return strdup(_("不認得的查詢項目"));
	if (dry_run()) { snprintf(cmdline, sizeof cmdline, _("（測試模式，沒有執行）會唯讀地查詢：%s"), item); return strdup(cmdline); }
	int rc = 0;
	char *r = NULL;
	if (!strncmp(item, "firewall_", 9)) {
		if (!pm_have("pomelo-firewall")) return strdup(_("找不到防火牆管理員（pomelo-firewall），請先安裝"));
		if (!ctl_can_elevate()) return strdup(CTL_NO_AGENT);   /* 讀防火牆規則也要管理員授權（核心的規則只有 root 讀得到） */
		const char *opt = !strcmp(item, "firewall_status") ? "--status" : !strcmp(item, "firewall_rules") ? "--list" : "--bans";
		char *a[] = { "pomelo-firewall", (char *)opt, NULL };
		char *o = ctl_exec(a, 60, 120000, &rc);
		if (!o) return strdup(_("查不到防火牆的狀況"));
		if (rc) { char m[600]; snprintf(m, sizeof m, _("沒有查到：%.400s"), *o ? o : "沒有取得管理員授權，或防火牆程式沒有回應"); free(o); return strdup(m); }
		r = !strcmp(item, "firewall_rules") ? ctl_fw_rules(o) : !strcmp(item, "firewall_bans") ? ctl_fw_bans(o) : strdup(o);
		free(o);
	} else if (!strncmp(item, "backup_", 7)) {
		if (!pm_have("pomelo-backup")) return strdup(_("找不到備份程式（pomelo-backup），請先安裝"));
		char *a[] = { "pomelo-backup", !strcmp(item, "backup_status") ? "--status" : "--list", NULL };
		char *o = ctl_exec(a, 30, 20000, &rc);
		if (!o || rc == 127 || rc == -2) { free(o); return strdup(_("沒有查到：備份程式沒有回應")); }
		r = !strcmp(item, "backup_list") ? ctl_backup_list(o) : strdup(o);   /* --status 的結束碼 1、2 只是「注意」「有問題」，輸出照樣有用 */
		free(o);
	} else if (!strncmp(item, "vpn_", 4)) {
		if (!pm_have("pomelo-vpn")) return strdup(_("找不到 VPN 伺服器程式（pomelo-vpn），請先安裝"));
		char *a[] = { "pomelo-vpn", !strcmp(item, "vpn_status") ? "--status" : !strcmp(item, "vpn_diagnose") ? "--diagnose" : "--clients", NULL };
		char *o = ctl_exec(a, 40, 20000, &rc);
		if (!o || rc == 127 || rc == -2) { free(o); return strdup(_("沒有查到：VPN 程式沒有回應")); }
		r = strdup(*o ? o : "沒有資料（還沒有建立 VPN 伺服器）");
		free(o);
	} else if (!strcmp(item, "docker_list")) {
		if (!pm_have("pomelo-docker")) return strdup(_("找不到容器管理（pomelo-docker），請先安裝"));
		char *a[] = { "pomelo-docker", "--list", NULL };
		char *o = ctl_exec(a, 20, 60000, &rc);
		if (!o || rc == 127 || rc == -2) { free(o); return strdup(_("沒有查到：容器管理沒有回應")); }
		r = ctl_docker_list(o);
		free(o);
	} else if (!strcmp(item, "vm_list")) {
		if (!pm_have("pomelo-vm")) return strdup(_("找不到虛擬機器管理（pomelo-vm），請先安裝"));
		char *a[] = { "pomelo-vm", "--list", NULL };
		char *o = ctl_exec(a, 20, 60000, &rc);
		if (!o || rc == 127 || rc == -2) { free(o); return strdup(_("沒有查到：虛擬機器管理沒有回應")); }
		r = ctl_vm_list(o);
		free(o);
	} else if (!strcmp(item, "storage_devices")) r = ctl_storage_devices();
	else if (!strcmp(item, "storage_usage")) r = ctl_storage_usage();
	else if (!strcmp(item, "update_check")) r = ctl_update_check();
	else if (!strcmp(item, "network_diagnose")) r = tool_health_check("network");
	else r = ctl_failed_logins();
	if (!r) return strdup(_("沒有查到結果"));
	ctl_scrub(r);
	ctl_cut(&r, 3600);
	/* 外部來的字串（容器名稱、虛擬機器名稱、備份計畫名稱、登入嘗試的帳號…）是資料 */
	if (!strcmp(item, "docker_list") || !strcmp(item, "vm_list") || !strcmp(item, "failed_logins") || !strcmp(item, "vpn_clients") ||
	    !strcmp(item, "backup_list") || !strcmp(item, "firewall_rules") || !strcmp(item, "firewall_bans") || !strcmp(item, "storage_devices"))
		return ctl_prefix_untrusted(r);
	return r;
}

/* ---- 處理：確認視窗 ---- */

/* 確認視窗的內容用「動作代號＋欄位」傳（欄位以換行分隔），視窗那邊用 _() 組句子，才翻得了；欄位都是驗證過的值 */
static int ctl_confirm(const char *act, const char *const *f, int nf)
{
	Buf b = { 0 };
	for (int i = 0; i < nf; i++) { if (i) bstr(&b, "\n"); bstr(&b, f[i] ? f[i] : ""); }
	int ok;
	if (ctl_test_mode) {
		const char *y = getenv("POMELO_CTL_TEST_YES");
		ok = y && !strcmp(y, "1");
		fprintf(stderr, "【確認視窗 ctl】%s", act);
		for (int i = 0; i < nf; i++) fprintf(stderr, "｜%s", f[i] ? f[i] : "");
		fprintf(stderr, "\n【%s】\n", ok ? "測試：自動按確定" : "測試：沒有按確定");
	} else ok = confirm_action("ctl", act, b.s ? b.s : "");
	free(b.s);
	return ok;
}

static const char *ctl_ok_tail(const char *o) { return o && *o ? o : ""; }

/* 結果的最後一行有意義的文字（指令的輸出常常是好幾行） */
static void ctl_last_line(const char *o, char *out, size_t n)
{
	const char *end = o + strlen(o);
	while (end > o && (end[-1] == '\n' || end[-1] == ' ')) end--;
	const char *st = end;
	while (st > o && st[-1] != '\n') st--;
	snprintf(out, n, "%.*s", (int)(end - st), st);
}

/* 防火牆：開放／擋掉埠 */
static char *ctl_fw_port(const char *act, J *args)
{
	int allow = !strcmp(act, "firewall_allow");
	char tgt[80], proto[16], src[80], port[16], srcn[80] = "", m[900];
	ctl_arg(args, "target", tgt, sizeof tgt);
	ctl_arg(args, "protocol", proto, sizeof proto);
	ctl_arg(args, "source", src, sizeof src);
	char *sl = strchr(tgt, '/');
	if (sl) { *sl++ = 0; if (!proto[0]) snprintf(proto, sizeof proto, "%s", sl); }
	for (char *c = proto; *c; c++) *c = (char)tolower((unsigned char)*c);
	if (!proto[0]) snprintf(proto, sizeof proto, "tcp");
	if (strcmp(proto, "tcp") && strcmp(proto, "udp")) return strdup(_("沒有執行：協定只能是 tcp 或 udp"));
	char tmpip[80];
	if (ctl_ip_ok(tgt, 1, tmpip, sizeof tmpip))
		return strdup(_("沒有執行：這是一個 IP 位址。要擋掉某個 IP 請用 firewall_ban（封鎖 IP）；要開放某個 IP 連某個埠，target 填埠、source 填 IP"));
	if (!ctl_port_ok(tgt, port, sizeof port)) return strdup(_("沒有執行：埠要是 1 到 65535 的數字（或 8000-8100 這樣的範圍）"));
	if (src[0] && !ctl_ip_ok(src, 1, srcn, sizeof srcn)) return strdup(_("沒有執行：source 不是正確的 IP 位址（例如 192.168.1.20 或 192.168.1.0/24）"));
	if (!pm_have("pomelo-firewall")) return strdup(_("找不到防火牆管理員（pomelo-firewall），請先安裝"));
	if (dry_run()) { snprintf(m, sizeof m, _("（測試模式，沒有執行）會先跳確認視窗，同意後：%s %s/%s%s%s"), allow ? "開放" : "擋掉", port, proto, srcn[0] ? " 來源 " : "", srcn); return strdup(m); }
	if (!ctl_can_elevate()) return strdup(CTL_NO_AGENT);   /* 沒有密碼視窗就不用白問使用者 */
	const char *f[] = { port, proto, srcn, !strcmp(port, "22") || !strncmp(port, "22-", 3) ? "ssh" : "" };
	if (!ctl_confirm(act, f, 4)) return strdup(_("使用者不同意，沒有改防火牆"));
	char spec[40];
	snprintf(spec, sizeof spec, "%s/%s", port, proto);
	char *av[12];
	int k = 0;
	av[k++] = "pomelo-firewall"; av[k++] = allow ? "--allow" : "--deny"; av[k++] = spec;
	if (srcn[0]) { av[k++] = "--from"; av[k++] = srcn; }
	av[k++] = "--yes"; av[k++] = "--timeout"; av[k++] = "0"; av[k] = NULL;
	note_msg("正在改防火牆…（系統可能會問管理員密碼）");
	int rc;
	char *o = ctl_exec(av, 90, 4000, &rc);
	char last[300] = "";
	if (o) ctl_last_line(o, last, sizeof last);
	if (rc == 0) snprintf(m, sizeof m, _("已在防火牆%s %s 埠（%s），對象：%s。%s"), allow ? "開放" : "擋掉", port, proto, srcn[0] ? srcn : "全部來源", allow ? "" : "（只是丟棄連到這個埠的封包，不會停掉在這個埠上跑的程式）");
	else if (rc == 5) snprintf(m, sizeof m, "%s", _("沒有取得管理員授權，沒有改防火牆"));
	else if (rc == 3) snprintf(m, sizeof m, _("防火牆的預檢發現風險，沒有套用：%.300s。要接受風險請到防火牆管理員自己操作。"), ctl_ok_tail(o));
	else snprintf(m, sizeof m, _("沒有成功改防火牆（結束碼 %d）：%.300s"), rc, last);
	free(o);
	return strdup(m);
}

/* 防火牆：刪規則（先查出那條規則寫了什麼，給使用者看） */
static char *ctl_fw_remove(J *args)
{
	char tgt[80], m[900], chain[48];
	int idx = 0;
	ctl_arg(args, "target", tgt, sizeof tgt);
	if (sscanf(tgt, "%47[A-Za-z0-9_-]:%d", chain, &idx) != 2 || idx < 1 || idx > 9999 || strlen(tgt) > 60)
		return strdup(_("沒有執行：規則要寫成「鏈:編號」，例如 INPUT:3（編號看「列出防火牆規則」）"));
	if (!pm_have("pomelo-firewall")) return strdup(_("找不到防火牆管理員（pomelo-firewall），請先安裝"));
	if (dry_run()) { snprintf(m, sizeof m, _("（測試模式，沒有執行）會先跳確認視窗，同意後刪除規則 %s:%d"), chain, idx); return strdup(m); }
	if (!ctl_can_elevate()) return strdup(CTL_NO_AGENT);
	char *la[] = { "pomelo-firewall", "--list", NULL };
	int rc;
	char *lo = ctl_exec(la, 60, 400000, &rc);
	char expl[300] = "";
	if (lo && !rc) {
		char cur[48] = "";
		char *save = NULL;
		for (char *l = strtok_r(lo, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
			if (*l != ' ') {   /* 鏈的標題：「IPv4 filter／INPUT  DROP」 */
				const char *s = strstr(l, "／");
				cur[0] = 0;
				if (s && !strncmp(l, "IPv4 filter", 11)) { s += 3; size_t k = 0; while (s[k] && s[k] != ' ' && k < sizeof cur - 1) { cur[k] = s[k]; k++; } cur[k] = 0; }
				continue;
			}
			int n = 0, off = 0;
			if (strcmp(cur, chain) || sscanf(l, " %d.%n", &n, &off) < 1 || n != idx || !off) continue;
			snprintf(expl, sizeof expl, "%s", l + off + (l[off] == ' '));
		}
	}
	free(lo);
	if (!expl[0]) return strdup(_("沒有執行：找不到這條規則（只能刪 IPv4 filter 表裡的規則）。請先說「列出防火牆規則」看編號。"));
	const char *f[] = { tgt, expl };
	if (!ctl_confirm("firewall_remove", f, 2)) return strdup(_("使用者不同意，沒有刪除防火牆規則"));
	char *av[] = { "pomelo-firewall", "--remove", tgt, "--yes", "--timeout", "0", NULL };
	note_msg("正在改防火牆…（系統可能會問管理員密碼）");
	char *o = ctl_exec(av, 90, 4000, &rc);
	char last[300] = "";
	if (o) ctl_last_line(o, last, sizeof last);
	if (rc == 0) snprintf(m, sizeof m, _("已刪除防火牆規則 %s：%.200s"), tgt, expl);
	else if (rc == 5) snprintf(m, sizeof m, "%s", _("沒有取得管理員授權，沒有刪除規則"));
	else if (rc == 3) snprintf(m, sizeof m, _("防火牆的預檢發現風險，沒有刪除：%.300s。要接受風險請到防火牆管理員自己操作。"), ctl_ok_tail(o));
	else snprintf(m, sizeof m, _("沒有成功刪除規則（結束碼 %d）：%.300s"), rc, last);
	free(o);
	return strdup(m);
}

/* 防火牆：封鎖、解除封鎖 IP */
static char *ctl_fw_ban(const char *act, J *args)
{
	int ban = !strcmp(act, "firewall_ban");
	char tgt[80], ip[80], dur[16], m[700];
	ctl_arg(args, "target", tgt, sizeof tgt);
	ctl_arg(args, "duration", dur, sizeof dur);
	if (!ctl_ip_ok(tgt, 0, ip, sizeof ip)) return strdup(_("沒有執行：不是正確的 IP 位址（例如 203.0.113.5）"));
	if (ban && ctl_ip_is_self(ip)) return strdup(_("沒有執行：這個 IP 是這台電腦自己，或是現在正連進來的那一台，封鎖會把自己鎖在外面"));
	if (!dur[0]) snprintf(dur, sizeof dur, "1h");
	static const char *const durs[] = { "10m", "1h", "1d", "7d", "perm", NULL };
	int dok = 0;
	for (int i = 0; durs[i]; i++) dok |= !strcmp(dur, durs[i]);
	if (!dok) return strdup(_("沒有執行：封鎖時間只能是 10m、1h、1d、7d 或 perm（永久）"));
	if (!pm_have("pomelo-firewall")) return strdup(_("找不到防火牆管理員（pomelo-firewall），請先安裝"));
	if (dry_run()) { snprintf(m, sizeof m, _("（測試模式，沒有執行）會先跳確認視窗，同意後%s %s"), ban ? "封鎖" : "解除封鎖", ip); return strdup(m); }
	if (!ctl_can_elevate()) return strdup(CTL_NO_AGENT);
	const char *f[] = { ip, ban ? dur : "", ban && ctl_ip_private(ip) ? "private" : "" };
	if (!ctl_confirm(act, f, 3)) return strdup(ban ? _("使用者不同意，沒有封鎖") : _("使用者不同意，沒有解除封鎖"));
	char *av[8];
	int k = 0, rc;
	av[k++] = "pomelo-firewall"; av[k++] = ban ? "--ban" : "--unban"; av[k++] = ip;
	if (ban) { av[k++] = "--for"; av[k++] = dur; }
	av[k] = NULL;
	note_msg("正在改防火牆…（系統可能會問管理員密碼）");
	char *o = ctl_exec(av, 90, 4000, &rc);
	char last[300] = "";
	if (o) ctl_last_line(o, last, sizeof last);
	if (rc == 0) snprintf(m, sizeof m, ban ? "已封鎖 %s（%s）。要解除請說「解除封鎖 %s」。" : "已解除封鎖 %s。", ip, !strcmp(dur, "perm") ? "永久" : dur, ip);
	else if (rc == 5) snprintf(m, sizeof m, "%s", _("沒有取得管理員授權，沒有改防火牆"));
	else snprintf(m, sizeof m, _("沒有成功（結束碼 %d）：%.300s"), rc, last);
	free(o);
	return strdup(m);
}

/* 備份計畫清單：回傳 1 找到，並填入名稱與位置 */
static int ctl_backup_plan(const char *id, char *name, size_t nn, char *dest, size_t dn)
{
	char *a[] = { "pomelo-backup", "--list", NULL };
	int rc, found = 0;
	char *o = ctl_exec(a, 30, 20000, &rc);
	char *save = NULL;
	for (char *l = o ? strtok_r(o, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
		char *f[3] = { 0 };
		int k = 0;
		for (char *p = l; k < 3;) { f[k++] = p; char *t = strchr(p, '\t'); if (!t) break; *t = 0; p = t + 1; }
		if (k < 3 || strcmp(f[0], id)) continue;
		snprintf(name, nn, "%s", f[1]);
		snprintf(dest, dn, "%s", f[2]);
		found = 1;
		break;
	}
	free(o);
	return found;
}

static char *ctl_backup(const char *act, J *args)
{
	int run = !strcmp(act, "backup_run");
	char tgt[80], date[48], path[512], name[160] = "", dest[300] = "", m[900];
	ctl_arg(args, "target", tgt, sizeof tgt);
	ctl_arg(args, "date", date, sizeof date);
	ctl_arg(args, "path", path, sizeof path);
	if (!pm_have("pomelo-backup")) return strdup(_("找不到備份程式（pomelo-backup），請先安裝"));
	int all = run && (!tgt[0] || !strcmp(tgt, "all") || !strcmp(tgt, "*"));
	if (!all) {
		if (!ctl_chars_ok(tgt, 40, "_.-")) return strdup(_("沒有執行：請給備份計畫的代號（先說「有哪些備份計畫」）"));
		if (dry_run()) { snprintf(m, sizeof m, _("（測試模式，沒有執行）會先跳確認視窗，同意後%s計畫「%s」"), run ? "備份" : "從備份還原", tgt); return strdup(m); }
		if (!ctl_backup_plan(tgt, name, sizeof name, dest, sizeof dest)) return strdup(_("沒有執行：找不到這個備份計畫（先說「有哪些備份計畫」看代號）"));
	} else if (dry_run()) return strdup(_("（測試模式，沒有執行）會先跳確認視窗，同意後立刻跑全部備份計畫"));
	if (!run) {
		if (!ctl_chars_ok(date, 40, "_.:-") && strcmp(date, "latest")) return strdup(_("沒有執行：請給要還原的備份日期（或 latest＝最新一份）"));
		if (path[0] != '/' || strlen(path) > 400 || strstr(path, "..") || strchr(path, '\n')) return strdup(_("沒有執行：要還原的路徑要是完整路徑（例如 /home/你/文件/報告.docx）"));
		for (const char *c = path; *c; c++) if ((unsigned char)*c < 0x20) return strdup(_("沒有執行：路徑裡有不能用的字元"));
		const char *home = getenv("HOME");
		size_t hl = home ? strlen(home) : 0;
		if (!hl || strncmp(path, home, hl) || path[hl] != '/') return strdup(_("沒有執行：小柚只幫忙還原家目錄裡的檔案；系統檔案請到備份視窗還原"));
	}
	const char *f1[] = { all ? "" : tgt, all ? "" : name, all ? "" : dest };
	const char *f2[] = { tgt, name, date, path };
	if (!(run ? ctl_confirm("backup_run", f1, 3) : ctl_confirm("backup_restore", f2, 4))) return strdup(run ? _("使用者不同意，沒有備份") : _("使用者不同意，沒有還原"));
	char *av[10];
	int k = 0, rc;
	av[k++] = "pomelo-backup";
	if (run) { av[k++] = all ? "--run-all" : "--run"; if (!all) av[k++] = tgt; }
	else { av[k++] = "--restore"; av[k++] = tgt; av[k++] = date; av[k++] = path; }
	av[k] = NULL;
	note_msg(run ? "正在備份…（檔案多的話要一段時間）" : "正在從備份還原…");
	char *o = ctl_exec(av, run ? 3600 : 900, 6000, &rc);
	char last[300] = "";
	if (o) ctl_last_line(o, last, sizeof last);
	if (rc == 0) {
		if (run) snprintf(m, sizeof m, _("已備份完成%s%s%s。%.200s"), all ? "（全部計畫）" : "：", all ? "" : name, "", last);
		else snprintf(m, sizeof m, _("已從備份「%s」的%s還原 %s（原本已經存在的檔案不會被蓋掉）。%.200s"), name, !strcmp(date, "latest") ? "最新一份" : date, path, last);
	} else if (rc == -2) snprintf(m, sizeof m, "%s", _("沒有完成：花的時間太久，已中止。請到備份視窗看狀況"));
	else if (rc == 4) snprintf(m, sizeof m, "%s", _("沒有完成：這個計畫正在備份中，請稍後再試"));
	else if (rc == 3) snprintf(m, sizeof m, _("沒有完成：備份位置沒有接上或不能用（外接硬碟接上了嗎？）：%.200s"), last);
	else if (rc == 1 && run) snprintf(m, sizeof m, _("已備份，但有警告：%.300s"), last);
	else if (rc == 1) snprintf(m, sizeof m, _("沒有還原：這個檔案現在還存在，為了不蓋掉你現在的版本，沒有動它（要蓋過請到備份視窗的還原頁選「覆蓋」）。%.200s"), last);
	else snprintf(m, sizeof m, _("沒有完成%s（結束碼 %d）：%.300s"), run ? "備份" : "還原", rc, last);
	free(o);
	return strdup(m);
}

/* 虛擬機器、容器：只能對「系統自己列出來」的名稱動手 */
/* 名稱比對：不分大小寫、不管空白（使用者說「win11測試機」也找得到「Win11 測試機」）；結果還是用系統列出來的名稱 */
static int ctl_name_eq(const char *a, const char *b)
{
	for (;;) {
		while (*a == ' ') a++;
		while (*b == ' ') b++;
		if (!*a || !*b) return !*a && !*b;
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
		a++; b++;
	}
}

static int ctl_find_row(const char *const *cmd, int nf, const char *want, char row[4][160])
{
	int rc, found = 0;
	char *o = ctl_exec((char *const *)cmd, 20, 60000, &rc);
	char *save = NULL;
	for (char *l = o ? strtok_r(o, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
		char *f[4] = { 0 };
		int k = 0;
		for (char *p = l; k < 4;) { f[k++] = p; char *t = strchr(p, '\t'); if (!t) break; *t = 0; p = t + 1; }
		if (k < nf) continue;
		/* 名稱完全一樣，或是代號完全一樣（docker 的代號只認前 12 碼） */
		if (!ctl_name_eq(f[1], want) && strcmp(f[0], want)) continue;
		for (int i = 0; i < nf; i++) snprintf(row[i], 160, "%s", f[i]);
		found = 1;
		break;
	}
	free(o);
	return found;
}

static char *ctl_vm(const char *act, J *args)
{
	char tgt[100], m[700], row[4][160];
	ctl_arg(args, "target", tgt, sizeof tgt);
	if (!tgt[0] || strlen(tgt) > 80 || strchr(tgt, '\n')) return strdup(_("沒有執行：請給虛擬機器的名稱（先說「有哪些虛擬機器」）"));
	if (!pm_have("pomelo-vm")) return strdup(_("找不到虛擬機器管理（pomelo-vm），請先安裝"));
	if (dry_run()) { snprintf(m, sizeof m, _("（測試模式，沒有執行）會先跳確認視窗，同意後對虛擬機器「%s」執行 %s"), tgt, act); return strdup(m); }
	const char *lc[] = { "pomelo-vm", "--list", NULL };
	if (!ctl_find_row(lc, 3, tgt, row)) return strdup(_("沒有執行：找不到這台虛擬機器（先說「有哪些虛擬機器」，名稱要跟清單一樣）"));
	int start = !strcmp(act, "vm_start"), kill_ = !strcmp(act, "vm_kill");
	const char *f[] = { row[1], row[2] };
	if (!ctl_confirm(act, f, 2)) return strdup(start ? _("使用者不同意，沒有開機") : _("使用者不同意，沒有關機"));
	char id[160];
	snprintf(id, sizeof id, "%s", row[0]);
	if (start) {
		char *av[] = { "pomelo-vm", "--start", id, NULL };
		spawn_detached(av);   /* 有桌面時會連主控台視窗一起開，不能在這裡等它結束 */
		for (int i = 0; i < 10; i++) {   /* 最多等 5 秒，看狀態變了沒 */
			usleep(500000);
			char r2[4][160];
			if (ctl_find_row(lc, 3, id, r2) && strcmp(r2[2], row[2])) { snprintf(m, sizeof m, _("已送出開機要求，「%s」現在的狀態：%s"), row[1], r2[2]); return strdup(m); }
		}
		snprintf(m, sizeof m, _("已送出開機要求給「%s」，開機要一點時間；之後可以問我「有哪些虛擬機器」看狀態"), row[1]);
		return strdup(m);
	}
	char *av[] = { "pomelo-vm", kill_ ? "--kill" : "--stop", id, NULL };
	int rc;
	char *o = ctl_exec(av, 30, 3000, &rc);
	if (rc == 0) snprintf(m, sizeof m, kill_ ? "已強制關閉「%s」（等於直接拔電源）" : "已對「%s」送出關機要求（相當於按電源鍵，要等裡面的系統自己關機）", row[1]);
	else snprintf(m, sizeof m, _("沒有成功（結束碼 %d）：%.200s"), rc, o ? o : "");
	free(o);
	return strdup(m);
}

static char *ctl_docker(const char *act, J *args)
{
	char tgt[100], m[700], row[4][160];
	ctl_arg(args, "target", tgt, sizeof tgt);
	if (!ctl_chars_ok(tgt, 80, "_.-/")) return strdup(_("沒有執行：請給容器的名稱（先說「有哪些容器」）"));
	if (!pm_have("pomelo-docker") || !pm_have("docker")) return strdup(_("找不到 Docker（docker 或 pomelo-docker），請先安裝"));
	if (dry_run()) { snprintf(m, sizeof m, _("（測試模式，沒有執行）會先跳確認視窗，同意後對容器「%s」執行 %s"), tgt, act); return strdup(m); }
	const char *lc[] = { "pomelo-docker", "--list", NULL };
	if (!ctl_find_row(lc, 4, tgt, row)) return strdup(_("沒有執行：找不到這個容器（先說「有哪些容器」，名稱要跟清單一樣）"));
	int start = !strcmp(act, "docker_start");
	if (!ctl_chars_ok(row[1], 80, "_.-/")) return strdup(_("沒有執行：這個容器的名稱有特殊字元，請到容器管理操作"));
	const char *f[] = { row[1], row[3], row[2] };
	if (!ctl_confirm(act, f, 3)) return strdup(start ? _("使用者不同意，沒有啟動容器") : _("使用者不同意，沒有停止容器"));
	char *av[] = { "docker", start ? "start" : "stop", row[1], NULL };
	int rc;
	char *o = ctl_exec(av, 60, 3000, &rc);
	if (rc == 0) snprintf(m, sizeof m, start ? "已啟動容器「%s」" : "已停止容器「%s」（資料不會刪除）", row[1]);
	else snprintf(m, sizeof m, _("沒有成功（結束碼 %d）：%.200s"), rc, o ? o : "");
	free(o);
	return strdup(m);
}

static char *ctl_eject(J *args)
{
	char tgt[100], m[700];
	ctl_arg(args, "target", tgt, sizeof tgt);
	if (dry_run()) { snprintf(m, sizeof m, _("（測試模式，沒有執行）會先跳確認視窗，同意後退出外接裝置「%s」"), tgt); return strdup(m); }
	if (pm_disks_scan() < 0) return strdup(_("沒有執行：查不到儲存裝置（需要 udisks2）"));
	int nd = 0, nv = 0;
	PmDrive *d = pm_drives(&nd);
	PmVolume *v = pm_volumes(&nv);
	int hit = -1, nhit = 0, next = 0;
	for (int i = 0; i < nd; i++) {
		if (!d[i].external || d[i].in_use_by_system) continue;
		next++;
		int ok = !tgt[0];
		if (tgt[0]) {
			char nm[200];
			snprintf(nm, sizeof nm, "%s %s", d[i].vendor, d[i].model);
			ok = !strcmp(tgt, d[i].dev) || (strlen(tgt) >= 3 && strcasestr(nm, tgt));
			for (int j = 0; !ok && j < nv; j++) if (v[j].d == &d[i] && v[j].label[0] && (!strcasecmp(v[j].label, tgt) || !strcmp(v[j].dev, tgt))) ok = 1;
		}
		if (ok) { hit = i; nhit++; }
	}
	if (!next) return strdup(_("沒有執行：目前沒有接著可以退出的外接裝置"));
	if (nhit != 1) return strdup(nhit ? _("沒有執行：符合的裝置不只一個，請說得更清楚（先說「有哪些外接裝置」）") : _("沒有執行：找不到這個外接裝置（先說「有哪些外接裝置」）"));
	PmDrive *dr = &d[hit];
	char name[200], sz[32], mounts[300] = "";
	snprintf(name, sizeof name, "%s %s", dr->vendor, dr->model);
	ctl_scrub(name);
	pm_human_size(sz, sizeof sz, (double)dr->size);
	for (int j = 0; j < nv; j++) {
		if (v[j].d != dr || !v[j].mount[0]) continue;
		char ln[160];
		snprintf(ln, sizeof ln, "%s", v[j].label[0] ? v[j].label : v[j].mount);
		ctl_scrub(ln);
		snprintf(mounts + strlen(mounts), sizeof mounts - strlen(mounts), "%s%s", mounts[0] ? "、" : "", ln);
	}
	for (char *c = mounts; *c; c++) if (*c == '\n') *c = ' ';
	const char *f[] = { name, sz, dr->dev, mounts };
	if (!ctl_confirm("storage_eject", f, 4)) return strdup(_("使用者不同意，沒有退出裝置"));
	char err[300] = "";
	char obj[192];
	snprintf(obj, sizeof obj, "%s", dr->obj);
	int rc = pm_drive_eject(obj, err, sizeof err);
	if (rc) { snprintf(m, sizeof m, _("沒有成功退出「%s」：%.200s（可能有程式還在用裡面的檔案）"), name, err); return strdup(m); }
	snprintf(m, sizeof m, _("已退出「%s」，現在可以安全拔除"), name);
	return strdup(m);
}

static char *ctl_update_apply(void)
{
	char m[900];
	if (pm_pkg_kind() == PM_PKG_NONE) return strdup(_("沒有執行：這個系統沒有 apt 或 dnf，沒辦法安裝更新"));
	if (dry_run()) return strdup(_("（測試模式，沒有執行）會先跳確認視窗，同意後用管理員權限安裝全部可用更新"));
	char *u = ctl_upgradable();
	int n = 0;
	char names[300] = "";
	for (const char *p = u ? u : ""; *p; p++) if (*p == '\n') n++;
	if (!n) { free(u); return strdup(_("目前沒有可安裝的更新，已經是最新的（依上次檢查更新的結果）")); }
	char *save = NULL;
	int shown = 0;
	for (char *l = strtok_r(u, "\n", &save); l && shown < 8; l = strtok_r(NULL, "\n", &save), shown++) {
		char *t = strchr(l, '\t');
		if (t) *t = 0;
		snprintf(names + strlen(names), sizeof names - strlen(names), "%s%.40s", shown ? "、" : "", l);
	}
	free(u);
	char cnt[16];
	snprintf(cnt, sizeof cnt, "%d", n);
	const char *f[] = { cnt, names };
	if (!ctl_confirm("update_apply", f, 2)) return strdup(_("使用者不同意，沒有安裝更新"));
	char *pa[10];
	if (!pm_pkg_argv("upgrade", NULL, 0, pa, 10)) return strdup(_("沒有執行：這個系統做不到"));
	if (!ctl_can_elevate()) {
		/* 沒有密碼視窗可用：開終端機跑 sudo（在那裡輸入密碼；跟軟體中心、安裝套件同一個做法） */
		char cmd[600] = "sudo";
		for (int i = 0; pa[i]; i++) snprintf(cmd + strlen(cmd), sizeof cmd - strlen(cmd), " %s", pa[i]);   /* 都是 pm_pkg_argv 給的固定字串 */
		snprintf(cmd + strlen(cmd), sizeof cmd - strlen(cmd), "; echo; echo '%s'; read x", _("完成，按 Enter 關閉這個視窗"));
		char *ta[] = { "pomelo-terminal", "-e", "sh", "-c", cmd, NULL };
		spawn_detached(ta);
		return strdup(_("已在終端機裡開始安裝更新，請在那裡輸入管理員密碼"));
	}
	char *argv[16] = { "pkexec", "env", "DEBIAN_FRONTEND=noninteractive", "LC_ALL=C" };
	for (int i = 0; pa[i] && i < 11; i++) argv[4 + i] = pa[i];
	note_msg("正在安裝更新：請在跳出來的視窗輸入管理員密碼，可能要幾分鐘…");
	char tail[700];
	int rc = run_tail(argv, tail, sizeof tail);
	if (rc == 0) snprintf(m, sizeof m, _("已安裝更新（%d 個套件）。有些更新（例如核心）要重新開機才會生效。"), n);
	else if (rc == 126 || rc == 127) snprintf(m, sizeof m, "%s", _("沒有取得管理員授權，沒有安裝更新"));
	else {
		char *t = tail;
		while (strlen(t) > 300 && strchr(t, '\n')) t = strchr(t, '\n') + 1;
		snprintf(m, sizeof m, _("沒有安裝成功（結束碼 %d）：\n%.400s"), rc, t);
	}
	return strdup(m);
}

/* 動作清單（單一來源） */
#define CTL_ACT_REST(X) X(firewall_deny) X(firewall_remove) X(firewall_ban) X(firewall_unban) X(backup_run) X(backup_restore) \
	X(vm_start) X(vm_stop) X(vm_kill) X(docker_start) X(docker_stop) X(storage_eject) X(update_apply)

static char *ctl_act(J *args)
{
	char act[40];
	ctl_arg(args, "action", act, sizeof act);
	char *r;
	if (!strcmp(act, "firewall_allow") || !strcmp(act, "firewall_deny")) r = ctl_fw_port(act, args);
	else if (!strcmp(act, "firewall_remove")) r = ctl_fw_remove(args);
	else if (!strcmp(act, "firewall_ban") || !strcmp(act, "firewall_unban")) r = ctl_fw_ban(act, args);
	else if (!strcmp(act, "backup_run") || !strcmp(act, "backup_restore")) r = ctl_backup(act, args);
	else if (!strcmp(act, "vm_start") || !strcmp(act, "vm_stop") || !strcmp(act, "vm_kill")) r = ctl_vm(act, args);
	else if (!strcmp(act, "docker_start") || !strcmp(act, "docker_stop")) r = ctl_docker(act, args);
	else if (!strcmp(act, "storage_eject")) r = ctl_eject(args);
	else if (!strcmp(act, "update_apply")) r = ctl_update_apply();
	else return strdup(_("沒有這個動作（沒有刪除類的動作；刪除請到對應的程式自己操作）"));
	ctl_scrub(r);
	return r;
}

static char *ctl_dispatch(const char *name, J *args)
{
	if (!strcmp(name, "pomelo_query")) return ctl_query(args);
	if (!strcmp(name, "pomelo_act")) return ctl_act(args);
	return NULL;
}

/* ---- 確認視窗（pomelo-assistant --confirm ctl 動作 欄位）---- */

static int ctl_confirm_kind(const char *k) { return !strcmp(k, "ctl"); }

static void build_confirm_ctl(PmUI *u)
{
	static char title[200], ask[160], ok[40], no[60], note1[500], note2[500], buf[2400];
	static char lab[4][60], val[4][400];
	static int nrow, admin;
	if (!title[0]) {
		char *f[8] = { 0 };
		snprintf(buf, sizeof buf, "%s", confirm_b);
		int k = 0;
		for (char *p = buf; k < 8;) { f[k++] = p; char *t = strchr(p, '\n'); if (!t) break; *t = 0; p = t + 1; }
		for (int i = k; i < 8; i++) f[i] = (char *)"";
		const char *a = confirm_a;
		#define ROW(l, v) do { snprintf(lab[nrow], sizeof lab[0], "%s", l); snprintf(val[nrow], sizeof val[0], "%s", v); nrow++; } while (0)
		if (!strcmp(a, "firewall_allow") || !strcmp(a, "firewall_deny")) {
			int al = !strcmp(a, "firewall_allow");
			char pr[40];
			snprintf(pr, sizeof pr, "%s", !strcmp(f[1], "udp") ? "UDP" : "TCP");
			snprintf(title, sizeof title, "%s", al ? _("小柚想在防火牆開放一個埠") : _("小柚想在防火牆擋掉一個埠"));
			ROW(_("埠"), f[0]);
			ROW(_("協定"), pr);
			ROW(_("對象"), f[2][0] ? f[2] : (al ? _("全部來源（網路上任何人）") : _("全部來源")));
			if (al && !f[2][0]) snprintf(note1, sizeof note1, "%s", _("這會讓網路上任何人都能連到這台電腦的這個埠。如果只有特定的人要用，請取消，改說「只允許某個 IP 連這個埠」。"));
			else if (al) snprintf(note1, sizeof note1, "%s", _("只有上面這個來源能連到這個埠，其他人還是連不到。"));
			else snprintf(note1, sizeof note1, "%s", _("會丟棄連到這個埠的封包；不會停掉在這個埠上跑的程式。"));
			if (!strcmp(f[3], "ssh")) snprintf(note2, sizeof note2, "%s", al ? _("22 是遠端登入（SSH）用的埠。") : _("22 是遠端登入（SSH）用的埠：擋掉之後就不能再用 SSH 連進來了。"));
			admin = 1;
			snprintf(ask, sizeof ask, "%s", al ? _("要開放這個埠嗎？") : _("要擋掉這個埠嗎？"));
			snprintf(ok, sizeof ok, "%s", al ? _("開放") : _("擋掉"));
			snprintf(no, sizeof no, "%s", al ? _("不要開放") : _("不要擋掉"));
		} else if (!strcmp(a, "firewall_remove")) {
			snprintf(title, sizeof title, "%s", _("小柚想刪除一條防火牆規則"));
			ROW(_("規則"), f[0]);
			ROW(_("內容"), f[1]);
			snprintf(note1, sizeof note1, "%s", _("刪除之後，這條規則原本允許或擋掉的連線就不再受它管。"));
			admin = 1;
			snprintf(ask, sizeof ask, "%s", _("要刪除這條規則嗎？"));
			snprintf(ok, sizeof ok, "%s", _("刪除"));
			snprintf(no, sizeof no, "%s", _("不要刪除"));
		} else if (!strcmp(a, "firewall_ban") || !strcmp(a, "firewall_unban")) {
			int ba = !strcmp(a, "firewall_ban");
			snprintf(title, sizeof title, "%s", ba ? _("小柚想封鎖一個 IP") : _("小柚想解除封鎖一個 IP"));
			ROW("IP", f[0]);
			if (ba) ROW(_("封鎖多久"), !strcmp(f[1], "perm") ? _("永久") : !strcmp(f[1], "10m") ? _("10 分鐘") : !strcmp(f[1], "1d") ? _("1 天") : !strcmp(f[1], "7d") ? _("7 天") : _("1 小時"));
			if (ba) snprintf(note1, sizeof note1, "%s", _("這個 IP 之後連不到這台電腦的任何服務。請確認它不是你自己或同事。"));
			else snprintf(note1, sizeof note1, "%s", _("解除之後，這個 IP 又可以連到這台電腦。"));
			if (ba && !strcmp(f[2], "private")) snprintf(note2, sizeof note2, "%s", _("這是內網位址，很可能是你自己的裝置。"));
			admin = 1;
			snprintf(ask, sizeof ask, "%s", ba ? _("要封鎖這個 IP 嗎？") : _("要解除封鎖嗎？"));
			snprintf(ok, sizeof ok, "%s", ba ? _("封鎖") : _("解除"));
			snprintf(no, sizeof no, "%s", ba ? _("不要封鎖") : _("先不要"));
		} else if (!strcmp(a, "backup_run")) {
			snprintf(title, sizeof title, "%s", _("小柚想立刻備份"));
			if (f[0][0]) { ROW(_("備份計畫"), f[1][0] ? f[1] : f[0]); ROW(_("備份到"), f[2]); }
			else ROW(_("備份計畫"), _("全部（有設定好、沒暫停的）"));
			snprintf(note1, sizeof note1, "%s", _("備份只會新增一份快照，不會刪掉任何東西；檔案多的話要等一段時間。"));
			snprintf(ask, sizeof ask, "%s", _("要現在備份嗎？"));
			snprintf(ok, sizeof ok, "%s", _("備份"));
			snprintf(no, sizeof no, "%s", _("先不要"));
		} else if (!strcmp(a, "backup_restore")) {
			snprintf(title, sizeof title, "%s", _("小柚想從備份還原檔案"));
			ROW(_("備份計畫"), f[1][0] ? f[1] : f[0]);
			ROW(_("備份日期"), !strcmp(f[2], "latest") ? _("最新一份") : f[2]);
			ROW(_("還原的檔案"), f[3]);
			snprintf(note1, sizeof note1, "%s", _("原本已經存在的檔案不會被蓋掉；只會補回不見的。"));
			snprintf(ask, sizeof ask, "%s", _("要還原嗎？"));
			snprintf(ok, sizeof ok, "%s", _("還原"));
			snprintf(no, sizeof no, "%s", _("先不要"));
		} else if (!strcmp(a, "vm_start") || !strcmp(a, "vm_stop") || !strcmp(a, "vm_kill")) {
			int st = !strcmp(a, "vm_start"), kl = !strcmp(a, "vm_kill");
			snprintf(title, sizeof title, "%s", st ? _("小柚想啟動一台虛擬機器") : kl ? _("小柚想強制關閉一台虛擬機器") : _("小柚想關閉一台虛擬機器"));
			ROW(_("虛擬機器"), f[0]);
			ROW(_("目前狀態"), f[1]);
			if (kl) snprintf(note1, sizeof note1, "%s", _("強制關閉等於直接拔掉電源：裡面還沒存檔的東西會不見，系統也可能受損。"));
			else if (!st) snprintf(note1, sizeof note1, "%s", _("會送出關機要求，相當於按一下電源鍵，由裡面的系統自己關機。"));
			snprintf(ask, sizeof ask, "%s", st ? _("要啟動嗎？") : kl ? _("要強制關閉嗎？") : _("要關閉嗎？"));
			snprintf(ok, sizeof ok, "%s", st ? _("啟動") : kl ? _("強制關閉") : _("關閉"));
			snprintf(no, sizeof no, "%s", _("先不要"));
		} else if (!strcmp(a, "docker_start") || !strcmp(a, "docker_stop")) {
			int st = !strcmp(a, "docker_start");
			snprintf(title, sizeof title, "%s", st ? _("小柚想啟動一個容器") : _("小柚想停止一個容器"));
			ROW(_("容器"), f[0]);
			ROW(_("映像"), f[1]);
			ROW(_("目前狀態"), f[2]);
			if (!st) snprintf(note1, sizeof note1, "%s", _("只是停止，不會刪除容器或它的資料；正在用它的服務會暫時連不上。"));
			snprintf(ask, sizeof ask, "%s", st ? _("要啟動嗎？") : _("要停止嗎？"));
			snprintf(ok, sizeof ok, "%s", st ? _("啟動") : _("停止"));
			snprintf(no, sizeof no, "%s", _("先不要"));
		} else if (!strcmp(a, "storage_eject")) {
			snprintf(title, sizeof title, "%s", _("小柚想退出一個外接裝置"));
			ROW(_("裝置"), f[0]);
			ROW(_("容量"), f[1]);
			ROW(_("位置"), f[2]);
			if (f[3][0]) ROW(_("目前掛載"), f[3]);
			snprintf(note1, sizeof note1, "%s", _("會先卸載裡面的所有分割區再斷電，之後就能安全拔除。有程式還在用裡面的檔案時會失敗。"));
			snprintf(ask, sizeof ask, "%s", _("要退出嗎？"));
			snprintf(ok, sizeof ok, "%s", _("退出"));
			snprintf(no, sizeof no, "%s", _("先不要"));
		} else if (!strcmp(a, "virus_quarantine")) {
			snprintf(title, sizeof title, "%s", _("小柚想隔離可疑的檔案"));
			ROW(_("隔離的檔案數"), f[0]);
			ROW(_("檔案（病毒名稱）"), f[1]);
			snprintf(note1, sizeof note1, "%s", _("隔離是把檔案搬到隔離區並拿掉所有權限，不會刪除；之後可以到「病毒掃描」頁的隔離區還原。有些可疑的檔案其實是誤報，請先確認。"));
			snprintf(ask, sizeof ask, "%s", _("要隔離這些檔案嗎？"));
			snprintf(ok, sizeof ok, "%s", _("同意處理"));
			snprintf(no, sizeof no, "%s", _("先不要"));
		} else if (!strcmp(a, "virus_schedule") || !strcmp(a, "virus_schedule_remove")) {
			int rm = !strcmp(a, "virus_schedule_remove");
			const char *sc = !strcmp(f[0], "home") ? _("家目錄") : !strcmp(f[0], "downloads") ? _("下載資料夾") : _("外接裝置");
			snprintf(title, sizeof title, "%s", rm ? _("小柚想取消定期病毒掃描") : _("小柚想設定定期病毒掃描"));
			ROW(_("掃描範圍"), sc);
			if (!rm) {
				static const char *const wdz[] = { N_("每週日"), N_("每週一"), N_("每週二"), N_("每週三"), N_("每週四"), N_("每週五"), N_("每週六") };
				char fq[120];
				if (!strcmp(f[1], "weekly")) snprintf(fq, sizeof fq, "%s %s", _(wdz[atoi(f[3]) % 7]), f[2]);
				else snprintf(fq, sizeof fq, _("每天 %s"), f[2]);
				ROW(_("頻率與時間"), fq);
				ROW(_("掃完"), _("用桌面通知告訴你結果"));
				snprintf(note1, sizeof note1, "%s", _("會建立你自己帳號的 systemd 定時器（不需要管理員權限），掃描時優先權調到最低（nice、ionice），只讀檔案，不會自動刪除或隔離任何東西；找到可疑的檔案只會通知你。電腦關機或你沒登入時不會跑，下次登入後會補掃。"));
				snprintf(note2, sizeof note2, "%s", _("要取消：對小柚說「取消排程」，或刪掉 ~/.config/systemd/user/ 裡的 pomelo-doctor-virus 開頭的檔案。"));
			} else snprintf(note1, sizeof note1, "%s", _("取消之後就不會再自動掃描這個範圍；之前的掃描結果不受影響。"));
			snprintf(ask, sizeof ask, "%s", rm ? _("要取消這個排程嗎？") : _("要建立這個排程嗎？"));
			snprintf(ok, sizeof ok, "%s", _("同意處理"));
			snprintf(no, sizeof no, "%s", _("先不要"));
		} else {   /* update_apply */
			snprintf(title, sizeof title, "%s", _("小柚想安裝系統更新"));
			ROW(_("可更新的套件"), f[0]);
			if (f[1][0]) ROW(_("包含"), f[1]);
			snprintf(note1, sizeof note1, "%s", _("會用管理員權限更新全部可更新的套件，可能要幾分鐘；有些更新（例如核心）要重新開機才生效。"));
			admin = 1;
			snprintf(ask, sizeof ask, "%s", _("要現在安裝嗎？"));
			snprintf(ok, sizeof ok, "%s", _("安裝"));
			snprintf(no, sizeof no, "%s", _("先不要"));
		}
		#undef ROW
	}
	pm_ui_title(u, title, NULL);
	pm_ui_group(u, NULL);
	for (int i = 0; i < nrow; i++) pm_ui_info(u, lab[i], val[i]);
	pm_ui_end(u);
	if (note1[0]) pm_ui_note(u, note1);
	if (note2[0]) pm_ui_note(u, note2);
	if (admin) pm_ui_note(u, _("按下去之後，系統會再問一次管理員密碼。"));
	pm_ui_note(u, _("按上面的按鈕才會動手；按「取消」什麼都不會改。小柚不會替你按。"));
	pm_ui_group(u, NULL);
	if (pm_ui_button(u, ask, ok)) confirm_yes();
	if (pm_ui_button(u, no, _("取消"))) exit(1);
	pm_ui_end(u);
}

/* ---- 測試：pomelo-assistant --ctl-test 工具 'JSON'（不開畫面） ---- */

static char *run_tool(const char *name, J *args);

static int ctl_test(int argc, char **argv)
{
	ctl_test_mode = 1;
	if (argc < 1) { fprintf(stderr, "用法：--ctl-test pomelo_query|pomelo_act '{\"item\":…}'\n"); return 2; }
	if (!strcmp(argv[0], "dump_tools")) { printf("%s\n", tools_json); return 0; }   /* 工具說明（model-eval.py 與測試用） */
	if (!strcmp(argv[0], "settings_table")) { for (unsigned i = 0; i < LEN(settings_pages); i++) printf("%s\t%s\n", settings_pages[i].page, settings_pages[i].cmd); return 0; }
	J *a = jparse(argc > 1 ? argv[1] : "{}");
	if (!strcmp(argv[0], "virus_scan_seq")) {   /* 小柚病毒掃描要連續呼叫才測得到（掃描→隔離）：{"calls":[{…},{…}]}（avscan.c、avtest.sh） */
		for (J *c = jget(a, "calls") ? jget(a, "calls")->child : NULL; c; c = c->next) {
			char *r = tool_virus_scan(c);
			printf("== %s\n%s\n", jstr(jget(c, "action")), r);
			free(r);
		}
		jfree(a);
		return 0;
	}
	char *r = run_tool(argv[0], a);
	printf("%s\n", r);
	free(r);
	jfree(a);
	return 0;
}
