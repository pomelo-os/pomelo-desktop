/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cli.c — pomelo-vpn 命令列：
 *   pomelo-vpn [--status] [--json] [--page overview|openvpn|tailscale|install] [--clients]
 *              [--add-client 名稱 --out 檔] [--revoke 名稱] [--diagnose] [--help]
 * 結束碼：0 正常、1 有注意事項、2 有問題、3 尚未設定 VPN、4 用法錯誤、5 操作失敗。
 * 改變系統的指令一律走 pkexec 輔助程式（以 root 執行時直接呼叫）。 */
#include "vpn.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

/* 輔助程式路徑：POMELO_VPN_ADMIN 可覆蓋（測試用）；POMELO_VPN_NOPKEXEC=1 不經 pkexec */
const char *vp_admin_path(void)
{
	const char *e = getenv("POMELO_VPN_ADMIN");
	return e && *e == '/' ? e : LIBEXEC_DEFAULT "/pomelo-vpn-admin";
}
int vp_admin_argv(char **out, int max, char *const *args)
{
	int k = 0;
	if (geteuid() != 0 && !getenv("POMELO_VPN_NOPKEXEC")) out[k++] = "pkexec";
	out[k++] = (char *)vp_admin_path();
	for (; *args && k < max - 1; args++) out[k++] = *args;
	out[k] = NULL;
	return k;
}
/* 同步執行輔助程式；out 是輸出（呼叫者 free）。回傳結束碼 */
int vp_admin_run(char *const *args, const char *in, char **out)
{
	char *av[40];
	vp_admin_argv(av, 40, args);
	return vp_run(av, in, NULL, out, 1 << 20, 900);
}
/* 從輔助程式輸出取最後的 ERR: 訊息（沒有就回傳 NULL） */
const char *vp_admin_err(const char *out)
{
	const char *e = NULL;
	for (const char *p = out; p && (p = strstr(p, "ERR: ")); p += 5) if (p == out || p[-1] == '\n') e = p + 5;
	return e;
}
/* 取出 OVPN-BEGIN…OVPN-END 之間的內容（呼叫者 free） */
char *vp_admin_ovpn(const char *out)
{
	const char *b = strstr(out, "OVPN-BEGIN\n");
	if (!b) return NULL;
	b += 11;
	const char *e = strstr(b, "OVPN-END\n");
	if (!e) return NULL;
	char *r = malloc((size_t)(e - b) + 1);
	if (!r) return NULL;
	memcpy(r, b, (size_t)(e - b)); r[e - b] = 0;
	return r;
}
/* 把 .ovpn 存成檔案：0600、不跟隨符號連結、不覆蓋既有檔案（除非 overwrite 且它是一般檔案） */
int vp_save_private(const char *path, const char *data, int overwrite)
{
	int flags = O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | (overwrite ? O_TRUNC : O_EXCL);
	int fd = open(path, flags, 0600);
	if (fd < 0) return errno == EEXIST ? -2 : -1;
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return -1; }
	fchmod(fd, 0600);
	size_t l = strlen(data), o = 0;
	while (o < l) { ssize_t w = write(fd, data + o, l - o); if (w <= 0) { close(fd); return -1; } o += (size_t)w; }
	close(fd);
	return 0;
}

static void jstr(const char *s)
{
	putchar('"');
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (*p == '"' || *p == '\\') { putchar('\\'); putchar(*p); }
		else if (*p < 0x20) printf("\\u%04x", *p);
		else putchar(*p);
	}
	putchar('"');
}
static void help(FILE *f)
{
	fputs(_("用法：pomelo-vpn [選項]\n"
	        "  （沒有選項）           開啟圖形介面\n"
	        "  --status [--json]      顯示 VPN 狀態（結束碼 0 正常、1 注意、2 問題、3 尚未設定）\n"
	        "  --page 名稱            開啟指定頁面：overview、openvpn、tailscale、install\n"
	        "  --clients              列出 OpenVPN 客戶端\n"
	        "  --add-client 名稱 --out 檔   新增客戶端並存成 .ovpn（權限 0600，不覆蓋既有檔案）\n"
	        "  --revoke 名稱          撤銷客戶端\n"
	        "  --diagnose             為什麼連不上：逐項檢查\n"
	        "  --help                 顯示這段說明\n"), f);
}
static const char *lvname(int l) { return l == VP_OK ? "ok" : l == VP_WARN ? "warn" : l == VP_BAD ? "bad" : "off"; }
static const char *lvtext(int l) { return l == VP_OK ? _("正常") : l == VP_WARN ? _("注意") : l == VP_BAD ? _("問題") : _("未設定"); }
static int exit_of(int lv) { return lv == VP_OK ? 0 : lv == VP_WARN ? 1 : lv == VP_BAD ? 2 : 3; }

static int cmd_status(int json)
{
	static VpnState s;
	vp_state_load(&s, 1);
	if (json) {
		printf("{\"level\":\"%s\",\"head\":", lvname(s.level)); jstr(s.head);
		printf(",\"sub\":"); jstr(s.sub);
		printf(",\"openvpn\":{\"installed\":%d,\"configured\":%d,\"active\":%d,\"connected\":%d,\"clients\":%d,\"revoked\":%d,\"port\":%d,\"proto\":\"%s\",\"subnet\":",
		       s.installed, s.configured, s.active, s.nconn, s.ncl - s.nrevoked, s.nrevoked, s.cfg.port, s.cfg.tcp ? "tcp" : "udp");
		jstr(s.cfg.subnet);
		printf(",\"host\":"); jstr(s.cfg.host);
		printf(",\"ca_end\":%lld,\"server_end\":%lld,\"crl_end\":%lld}", (long long)s.ca_end, (long long)s.srv_end, (long long)s.crl_end);
		printf(",\"tailscale\":{\"installed\":%d,\"daemon\":%d,\"state\":", s.ts_installed, s.ts_daemon); jstr(s.ts.backend);
		printf(",\"ip4\":"); jstr(s.ts.ip4); printf(",\"name\":"); jstr(s.ts.self_dns[0] ? s.ts.self_dns : s.ts.self_name); printf(",\"peers\":%d}", s.ts.npeers);
		printf(",\"perms_ok\":%d,\"compat\":%d,\"nrevoked\":%d", !s.perms_bad, s.cfg.level == VP_LV_COMPAT, s.nrevoked);
		printf(",\"notes\":[");
		for (int i = 0; i < s.nitems; i++) { if (i) putchar(','); printf("{\"level\":\"%s\",\"title\":", lvname(s.items[i].level)); jstr(s.items[i].title); putchar('}'); }
		printf("]}\n");
		return exit_of(s.level);
	}
	printf("%s：%s\n%s\n", lvtext(s.level), s.head, s.sub);
	if (s.configured) {
		printf(_("OpenVPN：%s，%s %d，子網路 %s，已連線 %d 台，客戶端 %d 個（已撤銷 %d）\n"), s.active ? _("運作中") : _("已停止"), s.cfg.tcp ? "TCP" : "UDP", s.cfg.port, s.cfg.subnet, s.nconn, s.ncl - s.nrevoked, s.nrevoked);
		printf(_("對外位址：%s\n"), s.cfg.host);
	} else printf("%s\n", s.installed ? _("OpenVPN：已安裝，尚未設定") : _("OpenVPN：尚未安裝"));
	if (s.ts_installed) printf(_("Tailscale：%s %s %s，對等裝置 %d 台\n"), s.ts.backend[0] ? s.ts.backend : _("狀態不明"), s.ts.ip4, s.ts.self_dns, s.ts.npeers);
	else printf("%s\n", _("Tailscale：尚未安裝"));
	for (int i = 0; i < s.nitems; i++) printf("  [%s] %s\n", lvtext(s.items[i].level), s.items[i].title);
	return exit_of(s.level);
}
static int cmd_clients(void)
{
	static VpnState s;
	vp_state_load(&s, 0);
	if (!s.configured) { fprintf(stderr, "%s\n", _("尚未設定 OpenVPN 伺服器")); return 3; }
	for (int i = 0; i < s.ncl; i++) {
		const VpnClient *c = &s.cl[i];
		const VpnConn *cn = NULL;
		for (int j = 0; j < s.nconn; j++) if (!strcmp(s.conn[j].name, c->name)) cn = &s.conn[j];
		char d[32] = "-"; if (c->notafter) { struct tm tm; time_t e = c->notafter; gmtime_r(&e, &tm); strftime(d, sizeof d, "%Y-%m-%d", &tm); }
		printf("%-24s %-8s %s %s\n", c->name, c->st == 'R' ? _("已撤銷") : cn ? _("已連線") : _("離線"), d, cn ? cn->virt : "");
	}
	return 0;
}
static int cmd_diagnose(void)
{
	static VpnState s;
	vp_state_load(&s, 0);
	VpnItem it[24];
	int n = vp_diagnose(&s, it, 24), worst = VP_OK;
	for (int i = 0; i < n; i++) {
		printf("[%s] %s\n    %s\n", lvtext(it[i].level), it[i].title, it[i].why);
		if (it[i].advice[0]) printf("    → %s\n", it[i].advice);
		if (it[i].level > worst && it[i].level != VP_OFF) worst = it[i].level;
	}
	return exit_of(worst);
}
static int cmd_add(const char *name, const char *out)
{
	if (!vp_valid_name(name)) { fprintf(stderr, "%s\n", _("客戶端名稱不合法（只能用字母數字與 - _ .，最長 32 字元）")); return 4; }
	if (!out || !*out) { fprintf(stderr, "%s\n", _("請用 --out 指定要存的檔案（內含私鑰，不會印在螢幕上）")); return 4; }
	static VpnState s;
	vp_state_load(&s, 0);
	if (!s.configured) { fprintf(stderr, "%s\n", _("尚未設定 OpenVPN 伺服器")); return 3; }
	char *args[6]; int k = 0; char pw[256] = "";
	args[k++] = "client-add"; args[k++] = (char *)name;
	if (s.capass) {
		args[k++] = "--ca-pass";
		fprintf(stderr, "%s", _("CA 密碼："));
		if (!fgets(pw, sizeof pw, stdin)) return 4;
	}
	args[k] = NULL;
	char *o = NULL;
	int r = vp_admin_run(args, s.capass ? pw : NULL, &o);
	memset(pw, 0, sizeof pw);
	char *ov = o ? vp_admin_ovpn(o) : NULL;
	if (r != 0 || !ov) { const char *e = o ? vp_admin_err(o) : NULL; fprintf(stderr, "%s%s\n", _("失敗："), e ? _(e) : o ? o : ""); free(o); return 5; }
	int w = vp_save_private(out, ov, 0);
	free(ov); free(o);
	if (w == -2) { fprintf(stderr, "%s\n", _("輸出檔已經存在，沒有覆蓋")); return 5; }
	if (w) { fprintf(stderr, "%s\n", _("無法寫入輸出檔")); return 5; }
	printf(_("已建立客戶端 %s，設定檔存到 %s（權限 0600）\n"), name, out);
	return 0;
}
static int cmd_revoke(const char *name)
{
	if (!vp_valid_name(name)) { fprintf(stderr, "%s\n", _("客戶端名稱不合法")); return 4; }
	static VpnState s;
	vp_state_load(&s, 0);
	char *args[5]; int k = 0; char pw[256] = "";
	args[k++] = "client-revoke"; args[k++] = (char *)name;
	if (s.capass) { args[k++] = "--ca-pass"; fprintf(stderr, "%s", _("CA 密碼：")); if (!fgets(pw, sizeof pw, stdin)) return 4; }
	args[k] = NULL;
	char *o = NULL;
	int r = vp_admin_run(args, s.capass ? pw : NULL, &o);
	memset(pw, 0, sizeof pw);
	if (r != 0) { const char *e = o ? vp_admin_err(o) : NULL; fprintf(stderr, "%s%s\n", _("失敗："), e ? _(e) : ""); free(o); return 5; }
	free(o);
	printf(_("已撤銷 %s，連線中的也已中斷\n"), name);
	return 0;
}

int vp_cli_main(int argc, char **argv)
{
	int json = 0, status = 0;
	const char *add = NULL, *out = NULL, *revoke = NULL;
	int clients = 0, diag = 0;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--help") || !strcmp(a, "-h")) { help(stdout); return 0; }
		else if (!strcmp(a, "--status")) status = 1;
		else if (!strcmp(a, "--json")) { json = 1; status = 1; }
		else if (!strcmp(a, "--clients")) clients = 1;
		else if (!strcmp(a, "--diagnose")) diag = 1;
		else if (!strcmp(a, "--add-client") && i + 1 < argc) add = argv[++i];
		else if (!strcmp(a, "--out") && i + 1 < argc) out = argv[++i];
		else if (!strcmp(a, "--revoke") && i + 1 < argc) revoke = argv[++i];
		else if (!strcmp(a, "--page") && i + 1 < argc) {
			const char *p = argv[++i];
			if (strcmp(p, "overview") && strcmp(p, "openvpn") && strcmp(p, "tailscale") && strcmp(p, "install") && strcmp(p, "settings")) { help(stderr); return 4; }
		} else if ((!strcmp(a, "--wizard-step") || !strcmp(a, "--sub")) && i + 1 < argc) { i++; }
		else if (!strcmp(a, "--setup") || !strcmp(a, "--icon")) { }
		else { help(stderr); return 4; }
	}
	if (add) return cmd_add(add, out);
	if (revoke) return cmd_revoke(revoke);
	if (clients) return cmd_clients();
	if (diag) return cmd_diagnose();
	if (status) return cmd_status(json);
	return -1;
}
