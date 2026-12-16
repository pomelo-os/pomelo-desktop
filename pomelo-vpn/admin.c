/* SPDX-License-Identifier: GPL-3.0-or-later */
/* admin.c — pomelo-vpn-admin：特權輔助程式（由 pkexec 執行；不是 setuid）
 *
 * 只接受固定的子命令與驗證過的結構化參數；設定檔由這裡自己產生，不接受任何設定文字。不執行任意指令、不經 shell。
 * 祕密（CA 密碼）只從標準輸入讀、只用環境變數交給 easy-rsa 的子行程，不上命令列、不寫檔、不進日誌。
 *
 *   check                                  環境檢查（輸出事實，不改任何東西）
 *   pki-init --curve p384|p256 [--ca-pass] 建立 PKI：CA、伺服器憑證、tls-crypt 金鑰、撤銷清單（密碼在標準輸入第一行）
 *   server-conf --host H --port N --proto udp|tcp --subnet C --access host|lan|all [--lan C]… [--dns I]… [--c2c]
 *               --level modern|compat --curve p384|p256     寫入 /etc/openvpn/server/pomelo.conf 與公開資訊
 *   client-add NAME [--ca-pass]            簽發客戶端憑證並把內嵌式 .ovpn 印到標準輸出（OVPN-BEGIN／OVPN-END 之間）
 *   client-export NAME                     重新匯出
 *   client-revoke NAME [--ca-pass]         撤銷並更新撤銷清單、立即中斷連線
 *   client-delete NAME [--ca-pass]         撤銷並刪除保存的私鑰
 *   client-renew NAME [--ca-pass]          續期（簽新的，撤銷舊的）；server-renew、crl-renew 同理
 *   service start|stop|restart|reload|enable|disable
 *   fw-apply --mode auto|ufw|firewalld|iptables|none   放行連接埠、IP 轉送、NAT（改前備份）；fw-remove 還原
 *   nat-up｜nat-down                       給 pomelo-vpn-nat.service 用：只管理 POMELO_VPN_* 鏈
 *   selinux-port                           非標準埠的 SELinux 標籤
 *   backup-export --out PATH               加密封存（密碼在標準輸入）
 *   uninstall --keep-pki|--all --confirm pomelo
 *   ts-repo-add --id ID｜ts-repo-remove｜ts-operator｜ts-sysctl on|off｜ts-service enable|disable
 *   結束碼：0 成功、1 失敗（最後一行 ERR: 原因）、2 用法錯誤或沒有權限 */
#define _GNU_SOURCE
#include "vpn.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef LIBEXEC
#define LIBEXEC "/usr/libexec/pomelo"
#endif
#define SVC "openvpn-server@" VP_NAME ".service"
#define CAPASS_ENV "POMELO_CAPASS"

static char caps[256];     /* CA 密碼（只在記憶體） */
static int have_caps;

static int fail(const char *m) { printf("ERR: %s\n", m); fflush(stdout); return 1; }
static int usage(const char *m) { printf("ERR: %s\n", m); fflush(stdout); return 2; }

/* 執行並收集輸出；失敗時把輸出尾端也印出來方便診斷（輸出不含祕密） */
static int run(char *const *argv, const char *in, const char *const *env, char **out)
{
	char *o = NULL;
	int r = vp_run(argv, in, env, &o, 1 << 20, 600);
	if (out) *out = o; else free(o);
	return r;
}
static int runq(char *const *argv) { return run(argv, NULL, NULL, NULL); }
static int run_show(char *const *argv, const char *in, const char *const *env)
{
	char *o = NULL;
	int r = run(argv, in, env, &o);
	if (r != 0 && o) { size_t l = strlen(o); const char *t = l > 1500 ? o + l - 1500 : o; printf("%s\n", t); }
	free(o);
	return r;
}
static int mkdir_p(const char *p, mode_t m) { if (mkdir(p, m) && errno != EEXIST) return -1; return chmod(p, m); }

/* ---- 設定與環境 */
static int load_cfg(VpnCfg *c)
{
	char *t = vp_read_file(VP_PUB_DIR "/info.conf", 4096, NULL);
	if (!t) return -1;
	int r = vp_info_parse(t, c);
	free(t);
	return r;
}
static const char *easyrsa_path(void)
{
	static const char *const ez[] = { "/usr/share/easy-rsa/easyrsa", "/usr/share/easy-rsa/3/easyrsa", "/usr/bin/easyrsa", "/usr/local/bin/easyrsa" };
	for (size_t i = 0; i < LEN_(ez); i++) if (!access(ez[i], X_OK)) return ez[i];
	return NULL;
}
static int group_exists(const char *g) { return getgrnam(g) != NULL; }

/* easy-rsa：環境變數決定演算法與效期 */
static int easyrsa(const char *curve, int usepass, char *const *args, char **out)
{
	const char *ez = easyrsa_path();
	if (!ez) return -1;
	char *argv[12]; int k = 0;
	const char *subcmd = args[0] ? args[0] : "";
	argv[k++] = (char *)ez;
	argv[k++] = "--batch";
	for (; *args && k < 11; args++) argv[k++] = *args;
	argv[k] = NULL;
	char pki[200], curveE[64], passE[300], passin[64], passout[64];
	snprintf(pki, sizeof pki, "EASYRSA_PKI=%s/pki", VP_PKI_DIR);
	snprintf(curveE, sizeof curveE, "EASYRSA_CURVE=%s", curve);
	snprintf(passin, sizeof passin, "EASYRSA_PASSIN=env:" CAPASS_ENV);
	snprintf(passout, sizeof passout, "EASYRSA_PASSOUT=env:" CAPASS_ENV);
	snprintf(passE, sizeof passE, CAPASS_ENV "=%s", usepass && have_caps ? caps : "");
	const char *env[16]; int e = 0;
	env[e++] = pki; env[e++] = "EASYRSA_BATCH=1"; env[e++] = "EASYRSA_ALGO=ec"; env[e++] = curveE;
	env[e++] = "EASYRSA_DIGEST=sha384"; env[e++] = "EASYRSA_CA_EXPIRE=3650"; env[e++] = "EASYRSA_CERT_EXPIRE=1095";
	env[e++] = "EASYRSA_CRL_DAYS=3650"; if (!strcmp(subcmd, "build-ca")) env[e++] = "EASYRSA_REQ_CN=Pomelo VPN CA";
	if (usepass && have_caps) { env[e++] = passin; if (!strcmp(subcmd, "build-ca")) env[e++] = passout; env[e++] = passE; }
	env[e] = NULL;
	if (chdir(VP_PKI_DIR)) return -1;
	return run(argv, NULL, env, out);
}
static int capass_flag(void)
{
	char *t = vp_read_file(VP_PUB_DIR "/info.conf", 4096, NULL);
	int r = t && strstr(t, "capass=1");
	free(t);
	return r;
}
static void read_pass(void)
{
	if (!fgets(caps, sizeof caps, stdin)) { caps[0] = 0; return; }
	caps[strcspn(caps, "\r\n")] = 0;
	have_caps = caps[0] != 0;
}

/* ---- 公開摘要 */
static time_t cert_end(const char *kind, const char *path)
{
	char *argv[] = { "openssl", (char *)kind, "-noout", (char *)(!strcmp(kind, "crl") ? "-nextupdate" : "-enddate"), "-in", (char *)path, NULL };
	char *o = NULL;
	if (run(argv, NULL, NULL, &o) != 0) { free(o); return 0; }
	time_t t = vp_parse_openssl_date(o);
	free(o);
	return t;
}
static int copy_file(const char *from, const char *to, unsigned mode)
{
	size_t n; char *d = vp_read_file(from, 1 << 20, &n);
	if (!d) return -1;
	int r = vp_write_atomic(to, d, n, mode);
	free(d);
	return r;
}
static void refresh_public(void)
{
	mkdir_p(VP_PUB_DIR, 0755);
	char buf[8192]; int o = 0;
	time_t ca = cert_end("x509", VP_PKI_DIR "/pki/ca.crt"), sv = cert_end("x509", VP_PKI_DIR "/pki/issued/server.crt"), cr = cert_end("crl", VP_PKI_DIR "/pki/crl.pem");
	unsigned pm_ = 0, km_ = 0; int u1 = 0, u2 = 0;
	if (vp_file_mode(VP_PKI_DIR, &pm_, &u1)) { pm_ = 0; u1 = -1; }
	if (vp_file_mode(VP_PKI_DIR "/pki/private/ca.key", &km_, &u2)) { km_ = 0; u2 = -1; }
	o += snprintf(buf + o, sizeof buf - (size_t)o, "ca_end=%lld\nsrv_end=%lld\ncrl_end=%lld\npki_mode=%o:%d\ncakey_mode=%o:%d\n", (long long)ca, (long long)sv, (long long)cr, pm_, u1, km_, u2);
	vp_write_atomic(VP_PUB_DIR "/certs.txt", buf, strlen(buf), 0644);
	char *idx = vp_read_file(VP_PKI_DIR "/pki/index.txt", 1 << 20, NULL);
	static VpnClient cl[256];
	int n = idx ? vp_parse_index(idx, cl, 256) : 0;
	free(idx);
	char *tsv = malloc(256 * 160 + 16);
	if (!tsv) return;
	size_t l = 0;
	for (int i = 0; i < n; i++) {
		/* 同名多筆（續期後）：只留最新一筆有效，其他撤銷的略過 */
		int dup = 0;
		for (int j = 0; j < n; j++) if (j != i && !strcmp(cl[i].name, cl[j].name) && (cl[j].st == 'V' && cl[i].st != 'V')) dup = 1;
		if (dup) continue;
		l += (size_t)snprintf(tsv + l, 160, "%s\t%c\t%lld\t%lld\t%s\n", cl[i].name, cl[i].st, (long long)cl[i].notafter, (long long)cl[i].revoked, cl[i].serial);
	}
	tsv[l] = 0;
	vp_write_atomic(VP_PUB_DIR "/clients.tsv", tsv, l, 0644);
	free(tsv);
	if (!access(VP_PKI_DIR "/pki/crl.pem", R_OK)) copy_file(VP_PKI_DIR "/pki/crl.pem", VP_PUB_DIR "/crl.pem", 0644);
}

static int mgmt_kill(const char *name)
{
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", VP_MGMT_SOCK);
	struct timeval tv = { 2, 0 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	if (connect(fd, (struct sockaddr *)&a, sizeof a)) { close(fd); return -1; }
	char b[200]; (void)!read(fd, b, sizeof b);
	char cmd[100]; int l = snprintf(cmd, sizeof cmd, "kill %s\nquit\n", name);
	(void)!write(fd, cmd, (size_t)l);
	usleep(200000);
	close(fd);
	return 0;
}

/* ---- 子命令 */
static int cmd_check(void)
{
	printf("root=%d\neasyrsa=%s\n", geteuid() == 0, easyrsa_path() ? easyrsa_path() : "");
	printf("os=%s\ngroup_nogroup=%d\n", vp_os_id(), group_exists("nogroup"));
	printf("ufw=%d\nfirewalld=%d\niptables=%d\nsemanage=%d\ngpg=%d\ncurl=%d\n", vp_have("ufw"), vp_have("firewall-cmd"), vp_have("iptables"), vp_have("semanage"), vp_have("gpg"), vp_have("curl"));
	printf("OK\n");
	return 0;
}

static int cmd_pki_init(int argc, char **argv)
{
	int curve = VP_CURVE_P384, pass = 0;
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--curve") && i + 1 < argc) { i++; if (!strcmp(argv[i], "p384")) curve = VP_CURVE_P384; else if (!strcmp(argv[i], "p256")) curve = VP_CURVE_P256; else return usage("curve"); }
		else if (!strcmp(argv[i], "--ca-pass")) pass = 1;
		else return usage(N_("不認得的參數"));
	}
	if (!easyrsa_path()) return fail(N_("找不到 easy-rsa，請先安裝"));
	if (!vp_have("openvpn") && access("/usr/sbin/openvpn", X_OK)) return fail(N_("找不到 openvpn，請先安裝"));
	if (!access(VP_PKI_DIR "/pki/ca.crt", F_OK)) return fail(N_("已經有 PKI 了；要重建請先解除安裝並刪除全部資料"));
	if (pass) { read_pass(); if (!have_caps || strlen(caps) < 8) return fail(N_("CA 密碼至少 8 個字元")); }
	const char *cv = curve == VP_CURVE_P256 ? "prime256v1" : "secp384r1";
	mkdir_p("/etc/openvpn", 0755);
	if (mkdir_p(VP_PKI_DIR, 0700)) return fail(N_("無法建立 PKI 目錄"));
	char *a1[] = { "init-pki", NULL };
	if (easyrsa(cv, 0, a1, NULL) != 0) return fail(N_("easy-rsa 初始化失敗"));
	char *a2[] = { "build-ca", pass ? "" : "nopass", NULL };
	if (!pass) { char *b[] = { "build-ca", "nopass", NULL }; if (easyrsa(cv, 0, b, NULL) != 0) return fail(N_("建立 CA 失敗")); }
	else { char *b[] = { "build-ca", NULL }; if (easyrsa(cv, 1, b, NULL) != 0) return fail(N_("建立 CA 失敗")); }
	(void)a2;
	char *a3[] = { "build-server-full", "server", "nopass", NULL };
	if (easyrsa(cv, pass, a3, NULL) != 0) return fail(N_("建立伺服器憑證失敗"));
	char *a4[] = { "gen-crl", NULL };
	if (easyrsa(cv, pass, a4, NULL) != 0) return fail(N_("建立撤銷清單失敗"));
	/* tls-crypt 金鑰 */
	char *g1[] = { "openvpn", "--genkey", "secret", VP_PKI_DIR "/tc.key", NULL };
	if (runq(g1) != 0) { char *g2[] = { "openvpn", "--genkey", "--secret", VP_PKI_DIR "/tc.key", NULL }; if (runq(g2) != 0) return fail(N_("無法產生 tls-crypt 金鑰")); }
	chmod(VP_PKI_DIR "/tc.key", 0600);
	chmod(VP_PKI_DIR, 0700);
	mkdir_p(VP_PUB_DIR, 0755);
	if (pass) {
		char *t = vp_read_file(VP_PUB_DIR "/info.conf", 4096, NULL);
		(void)t; free(t);
		vp_write_atomic(VP_PUB_DIR "/capass", "1\n", 2, 0644);
	}
	refresh_public();
	printf("OK\n");
	return 0;
}

static const char *pick_group(void) { return group_exists("nogroup") ? "nogroup" : "nobody"; }

static int cmd_server_conf(int argc, char **argv)
{
	VpnCfg c;
	vp_cfg_defaults(&c);
	vp_cpy(c.group, sizeof c.group, pick_group());
	if (getpwnam("openvpn") && group_exists("openvpn")) { vp_cpy(c.user, sizeof c.user, "openvpn"); vp_cpy(c.group, sizeof c.group, "openvpn"); }   /* Fedora／Rocky 的套件有專用帳號 */
	int have_host = 0;
	for (int i = 0; i < argc; i++) {
		const char *a = argv[i];
		const char *v = i + 1 < argc ? argv[i + 1] : NULL;
		if (!strcmp(a, "--host") && v) { vp_cpy(c.host, sizeof c.host, v); have_host = 1; i++; }
		else if (!strcmp(a, "--port") && v) { char *e; long p = strtol(v, &e, 10); if (*e || *v == 0) return usage("port"); c.port = (int)p; i++; }
		else if (!strcmp(a, "--proto") && v) { if (!strcmp(v, "tcp")) c.tcp = 1; else if (!strcmp(v, "udp")) c.tcp = 0; else return usage("proto"); i++; }
		else if (!strcmp(a, "--subnet") && v) { vp_cpy(c.subnet, sizeof c.subnet, v); i++; }
		else if (!strcmp(a, "--access") && v) { c.access = !strcmp(v, "host") ? VP_ACC_HOST : !strcmp(v, "lan") ? VP_ACC_LAN : !strcmp(v, "all") ? VP_ACC_ALL : -1; if (c.access < 0) return usage("access"); i++; }
		else if (!strcmp(a, "--lan") && v) { if (c.nlan >= 4) return usage("lan"); vp_cpy(c.lan[c.nlan++], sizeof c.lan[0], v); i++; }
		else if (!strcmp(a, "--dns") && v) { if (c.ndns >= 2) return usage("dns"); vp_cpy(c.dns[c.ndns++], sizeof c.dns[0], v); i++; }
		else if (!strcmp(a, "--c2c")) c.c2c = 1;
		else if (!strcmp(a, "--level") && v) { c.level = !strcmp(v, "compat") ? VP_LV_COMPAT : !strcmp(v, "modern") ? VP_LV_MODERN : -1; if (c.level < 0) return usage("level"); i++; }
		else if (!strcmp(a, "--curve") && v) { c.curve = !strcmp(v, "p256") ? VP_CURVE_P256 : VP_CURVE_P384; i++; }
		else return usage(N_("不認得的參數"));
	}
	char err[200];
	if (!have_host || !vp_cfg_validate(&c, err, sizeof err)) return usage(have_host ? err : "host");
	char conf[8192], info[2048];
	if (vp_server_conf(&c, conf, sizeof conf)) return fail(N_("無法產生設定檔"));
	vp_info_conf(&c, info, sizeof info);
	if (mkdir_p(VP_CONF_DIR, 0755)) { mkdir_p("/etc/openvpn", 0755); if (mkdir_p(VP_CONF_DIR, 0755)) return fail(N_("無法建立設定目錄")); }
	mkdir_p(VP_PUB_DIR, 0755);
	/* 降權後的 openvpn 要能寫狀態檔：專用資料夾（owner 是降權帳號），開機時由 tmpfiles.d 重建 */
	{
		char tf[256]; snprintf(tf, sizeof tf, "d %s 0750 %s %s -\n", VP_RUN_PRIV, c.user, c.group);
		mkdir_p("/etc/tmpfiles.d", 0755);
		vp_write_atomic(VP_TMPFILES, tf, strlen(tf), 0644);
		mkdir_p(VP_RUN_PRIV, 0750);
		struct passwd *pw = getpwnam(c.user); struct group *gr = getgrnam(c.group);
		if (pw && gr) (void)!chown(VP_RUN_PRIV, pw->pw_uid, gr->gr_gid);
	}
	if (vp_write_atomic(VP_CONF_FILE, conf, strlen(conf), 0600)) return fail(N_("無法寫入設定檔"));
	size_t il = strlen(info);
	char info2[2200];
	snprintf(info2, sizeof info2, "%s%s", info, !access(VP_PUB_DIR "/capass", F_OK) ? "capass=1\n" : "");
	il = strlen(info2);
	if (vp_write_atomic(VP_PUB_DIR "/info.conf", info2, il, 0644)) return fail(N_("無法寫入公開資訊"));
	refresh_public();
	printf("OK\n");
	return 0;
}

static int load_pem(const char *path, char **out) { *out = vp_read_file(path, 65536, NULL); return *out ? 0 : -1; }
static int emit_ovpn(const char *name)
{
	VpnCfg c;
	if (load_cfg(&c)) return fail(N_("還沒有設定伺服器"));
	char p[300];
	char *ca, *crt, *key, *tc;
	snprintf(p, sizeof p, "%s/pki/ca.crt", VP_PKI_DIR); if (load_pem(p, &ca)) return fail(N_("讀不到 CA 憑證"));
	snprintf(p, sizeof p, "%s/pki/issued/%s.crt", VP_PKI_DIR, name); if (load_pem(p, &crt)) { free(ca); return fail(N_("找不到這個客戶端的憑證")); }
	snprintf(p, sizeof p, "%s/pki/private/%s.key", VP_PKI_DIR, name); if (load_pem(p, &key)) { free(ca); free(crt); return fail(N_("找不到這個客戶端的私鑰（可能已刪除）")); }
	snprintf(p, sizeof p, "%s/tc.key", VP_PKI_DIR); if (load_pem(p, &tc)) { free(ca); free(crt); free(key); return fail(N_("讀不到 tls-crypt 金鑰")); }
	char *out = malloc(32768);
	int r = out ? vp_client_ovpn(&c, ca, crt, key, tc, out, 32768) : -1;
	if (r == 0) printf("OVPN-BEGIN\n%sOVPN-END\nOK\n", out);
	free(out); free(ca); free(crt); free(key); free(tc);
	return r == 0 ? 0 : fail(N_("無法產生客戶端設定檔"));
}
static int in_index(const char *name, char *state)
{
	char *idx = vp_read_file(VP_PKI_DIR "/pki/index.txt", 1 << 20, NULL);
	static VpnClient cl[256];
	int n = idx ? vp_parse_index(idx, cl, 256) : 0;
	free(idx);
	int found = 0;
	for (int i = 0; i < n; i++) if (!strcmp(cl[i].name, name)) { found = 1; if (state && (cl[i].st == 'V' || *state != 'V')) *state = cl[i].st; }
	return found;
}
static const char *curve_name(void) { VpnCfg c; return load_cfg(&c) == 0 && c.curve == VP_CURVE_P256 ? "prime256v1" : "secp384r1"; }

static int cmd_client(const char *sub, int argc, char **argv)
{
	if (argc < 1 || !vp_valid_name(argv[0])) return usage(N_("客戶端名稱不合法（只能用字母數字與 - _ .）"));
	const char *name = argv[0];
	int pass = 0;
	for (int i = 1; i < argc; i++) { if (!strcmp(argv[i], "--ca-pass")) pass = 1; else return usage(N_("不認得的參數")); }
	if (pass) { read_pass(); if (!have_caps) return fail(N_("需要 CA 密碼")); }
	else if (capass_flag() || !access(VP_PUB_DIR "/capass", F_OK)) { /* 呼叫端忘了給密碼 */
		if (strcmp(sub, "client-export")) return fail(N_("這個 CA 有密碼，需要輸入 CA 密碼"));
	}
	const char *cv = curve_name();
	char st = 0;
	int exists = in_index(name, &st);
	if (!strcmp(sub, "client-add")) {
		if (exists) return fail(N_("已經有同名的客戶端"));
		char *a[] = { "build-client-full", (char *)name, "nopass", NULL };
		if (easyrsa(cv, pass, a, NULL) != 0) return fail(N_("簽發憑證失敗（CA 密碼不對？）"));
		refresh_public();
		return emit_ovpn(name);
	}
	if (!exists) return fail(N_("沒有這個客戶端"));
	if (!strcmp(sub, "client-export")) { if (st == 'R') return fail(N_("這個客戶端已經撤銷")); return emit_ovpn(name); }
	if (!strcmp(sub, "client-renew")) {
		if (st != 'V') return fail(N_("這個客戶端已經撤銷"));
		char *a[] = { "renew", (char *)name, "nopass", NULL };
		if (easyrsa(cv, pass, a, NULL) != 0) return fail(N_("續期失敗"));
		char *b[] = { "revoke-renewed", (char *)name, NULL };
		if (easyrsa(cv, pass, b, NULL) != 0) return fail(N_("撤銷舊憑證失敗"));
		char *g[] = { "gen-crl", NULL };
		if (easyrsa(cv, pass, g, NULL) != 0) return fail(N_("更新撤銷清單失敗"));
		refresh_public();
		return emit_ovpn(name);
	}
	/* revoke、delete */
	if (st == 'V') {
		char *a[] = { "revoke", (char *)name, NULL };
		if (easyrsa(cv, pass, a, NULL) != 0) return fail(N_("撤銷失敗（CA 密碼不對？）"));
	}
	char *g[] = { "gen-crl", NULL };
	if (easyrsa(cv, pass, g, NULL) != 0) return fail(N_("更新撤銷清單失敗"));
	refresh_public();
	mgmt_kill(name);
	if (!strcmp(sub, "client-delete")) {
		char p[300];
		snprintf(p, sizeof p, "%s/pki/private/%s.key", VP_PKI_DIR, name); unlink(p);
		snprintf(p, sizeof p, "%s/pki/reqs/%s.req", VP_PKI_DIR, name); unlink(p);
	}
	printf("OK\n");
	return 0;
}

static int cmd_renew_srv(const char *sub, int argc, char **argv)
{
	int pass = 0;
	for (int i = 0; i < argc; i++) { if (!strcmp(argv[i], "--ca-pass")) pass = 1; else return usage(N_("不認得的參數")); }
	if (pass) { read_pass(); if (!have_caps) return fail(N_("需要 CA 密碼")); }
	else if (!access(VP_PUB_DIR "/capass", F_OK)) return fail(N_("這個 CA 有密碼，需要輸入 CA 密碼"));
	const char *cv = curve_name();
	if (!strcmp(sub, "server-renew")) {
		char *a[] = { "renew", "server", "nopass", NULL };
		if (easyrsa(cv, pass, a, NULL) != 0) return fail(N_("續期失敗"));
		char *b[] = { "revoke-renewed", "server", NULL };
		easyrsa(cv, pass, b, NULL);
	}
	char *g[] = { "gen-crl", NULL };
	if (easyrsa(cv, pass, g, NULL) != 0) return fail(N_("更新撤銷清單失敗"));
	refresh_public();
	printf("OK\n");
	return 0;
}

static int cmd_service(int argc, char **argv)
{
	if (argc != 1) return usage("service");
	const char *a = argv[0];
	char *args[8]; int k = 0;
	args[k++] = "systemctl";
	if (!strcmp(a, "start") || !strcmp(a, "stop") || !strcmp(a, "restart")) { args[k++] = (char *)a; }
	else if (!strcmp(a, "reload")) { args[k++] = "kill"; args[k++] = "--signal=SIGHUP"; }
	else if (!strcmp(a, "enable")) { args[k++] = "enable"; }
	else if (!strcmp(a, "disable")) { args[k++] = "disable"; }
	else return usage("service");
	args[k++] = SVC; args[k] = NULL;
	if (run_show(args, NULL, NULL) != 0) return fail(N_("systemctl 執行失敗"));
	printf("OK\n");
	return 0;
}

/* ---- 防火牆 */
static int ipt(const char *table, char *const *rest, int n)
{
	char *argv[40]; int k = 0;
	argv[k++] = "iptables"; argv[k++] = "-w"; argv[k++] = "-t"; argv[k++] = (char *)table;
	for (int i = 0; i < n && k < 38; i++) argv[k++] = rest[i];
	argv[k] = NULL;
	return runq(argv);
}
static int ipt_steps(const VpnCfg *c, int add)
{
	char *buf = malloc(8192);
	if (!buf || vp_fw_ipt_cmds(c, add, buf, 8192)) { free(buf); return -1; }
	int rc = 0;
	for (char *save = NULL, *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char *f[24]; int nf = 0;
		for (char *p = line; nf < 24; ) { f[nf++] = p; char *s = strchr(p, '\x1f'); if (!s) break; *s = 0; p = s + 1; }
		char op = f[0][0];
		if (op == 'N' && nf == 3) { char *a[] = { "-N", f[2] }; ipt(f[1], a, 2); char *b[] = { "-F", f[2] }; ipt(f[1], b, 2); }
		else if (op == 'A' && nf >= 4) { char *a[30]; int k = 0; a[k++] = "-A"; a[k++] = f[2]; for (int i = 3; i < nf; i++) a[k++] = f[i]; if (ipt(f[1], a, k) != 0) rc = -1; }
		else if (op == 'J' && nf == 4) { char *c1[] = { "-C", f[2], "-j", f[3] }; if (ipt(f[1], c1, 4) != 0) { char *i1[] = { "-I", f[2], "1", "-j", f[3] }; if (ipt(f[1], i1, 5) != 0) rc = -1; } }
		else if (op == 'D' && nf == 4) { for (int t = 0; t < 10; t++) { char *c1[] = { "-C", f[2], "-j", f[3] }; if (ipt(f[1], c1, 4) != 0) break; char *d1[] = { "-D", f[2], "-j", f[3] }; ipt(f[1], d1, 4); } }
		else if (op == 'X' && nf == 3) { char *a[] = { "-F", f[2] }; ipt(f[1], a, 2); char *b[] = { "-X", f[2] }; ipt(f[1], b, 2); }
	}
	free(buf);
	return rc;
}
static int cmd_nat(int up)
{
	VpnCfg c;
	if (load_cfg(&c)) return up ? fail(N_("還沒有設定伺服器")) : 0;
	return ipt_steps(&c, up) == 0 ? 0 : 1;
}

static char *capture(char *const *argv) { char *o = NULL; int r = run(argv, NULL, NULL, &o); if (r != 0) { free(o); return NULL; } return o; }
static void backup_fw(void)
{
	char dir[200];
	snprintf(dir, sizeof dir, VP_PUB_DIR "/backup");
	mkdir_p(VP_PUB_DIR, 0755);
	mkdir_p(dir, 0700);
	char sub[260]; snprintf(sub, sizeof sub, "%s/%lld", dir, (long long)time(NULL));
	mkdir_p(sub, 0700);
	char p[330];
	if (vp_have("iptables-save")) { char *a[] = { "iptables-save", NULL }; char *o = capture(a); if (o) { snprintf(p, sizeof p, "%s/iptables.save", sub); vp_write_atomic(p, o, strlen(o), 0600); free(o); } }
	const char *files[] = { "/etc/ufw/before.rules", "/etc/default/ufw", "/etc/ufw/user.rules", "/etc/sysctl.d/99-pomelo-vpn.conf" };
	for (size_t i = 0; i < LEN_(files); i++) { snprintf(p, sizeof p, "%s/%s", sub, strrchr(files[i], '/') + 1); copy_file(files[i], p, 0600); }
	if (!access("/etc/firewalld", F_OK)) { snprintf(p, sizeof p, "%s/firewalld.tar", sub); char *a[] = { "tar", "-cf", p, "-C", "/etc", "firewalld", NULL }; runq(a); chmod(p, 0600); }
	printf("備份：%s\n", sub);
}

#define UFW_BEGIN "# BEGIN pomelo-vpn"
#define UFW_END "# END pomelo-vpn\n"
static int ufw_block_remove(void)
{
	size_t n; char *t = vp_read_file("/etc/ufw/before.rules", 1 << 20, &n);
	if (!t) return 0;
	char *b = strstr(t, UFW_BEGIN), *e = b ? strstr(b, UFW_END) : NULL;
	if (!b || !e) { free(t); return 0; }
	e += strlen(UFW_END);
	char *o = malloc(n + 1);
	size_t l = (size_t)(b - t);
	memcpy(o, t, l); memcpy(o + l, e, strlen(e)); o[l + strlen(e)] = 0;
	int r = vp_write_atomic("/etc/ufw/before.rules", o, strlen(o), 0640);
	free(o); free(t);
	return r;
}
static int ufw_block_add(const VpnCfg *c)
{
	char blk[1024];
	if (vp_ufw_block(c, blk, sizeof blk)) return -1;
	ufw_block_remove();
	size_t n; char *t = vp_read_file("/etc/ufw/before.rules", 1 << 20, &n);
	if (!t) return -1;
	char *f = strstr(t, "\n*filter");
	if (!f && !strncmp(t, "*filter", 7)) f = t - 1;
	char *o = malloc(n + strlen(blk) + 8);
	size_t pre = f ? (size_t)(f + 1 - t) : 0;
	memcpy(o, t, pre);
	size_t l = pre;
	l += (size_t)sprintf(o + l, "%s\n", blk);
	memcpy(o + l, t + pre, n - pre); l += n - pre; o[l] = 0;
	struct stat st; unsigned mode = 0640;
	if (!stat("/etc/ufw/before.rules", &st)) mode = st.st_mode & 0777;
	int r = f ? vp_write_atomic("/etc/ufw/before.rules", o, l, mode) : -1;
	free(o); free(t);
	return r;
}
static int fwd_run(const char *a1, const char *a2, const char *a3, const char *a4, const char *a5, const char *a6)
{
	char *argv[10]; int k = 0;
	argv[k++] = "firewall-cmd";
	const char *a[] = { a1, a2, a3, a4, a5, a6 };
	for (int i = 0; i < 6; i++) if (a[i]) argv[k++] = (char *)a[i];
	argv[k] = NULL;
	return runq(argv);
}
static int firewalld_apply(const VpnCfg *c, int add)
{
	char port[32]; snprintf(port, sizeof port, "%d/%s", c->port, c->tcp ? "tcp" : "udp");
	char sub[40]; snprintf(sub, sizeof sub, "--add-source=%s", c->subnet);
	char rsub[40]; snprintf(rsub, sizeof rsub, "--remove-source=%s", c->subnet);
	char aport[48]; snprintf(aport, sizeof aport, "--%s-port=%s", add ? "add" : "remove", port);
	int rc = 0;
	if (fwd_run("--permanent", aport, NULL, NULL, NULL, NULL) != 0 && add) rc = -1;
	if (c->access != VP_ACC_HOST || !add) {
		if (add) {
			fwd_run("--permanent", "--new-policy", "pomelo-vpn", NULL, NULL, NULL);
			fwd_run("--permanent", "--policy", "pomelo-vpn", "--add-ingress-zone", "trusted", NULL);
			fwd_run("--permanent", "--policy", "pomelo-vpn", "--add-egress-zone", "ANY", NULL);
			fwd_run("--permanent", "--policy", "pomelo-vpn", "--set-target", "ACCEPT", NULL);
			fwd_run("--permanent", "--policy", "pomelo-vpn", "--add-masquerade", NULL, NULL);
		} else fwd_run("--permanent", "--delete-policy", "pomelo-vpn", NULL, NULL, NULL);
	}
	if (fwd_run("--permanent", "--zone=trusted", add ? sub : rsub, NULL, NULL, NULL) != 0 && add) rc = -1;
	fwd_run("--reload", NULL, NULL, NULL, NULL, NULL);
	return rc;
}
static int ufw_apply(const VpnCfg *c, int add)
{
	char port[32]; snprintf(port, sizeof port, "%d/%s", c->port, c->tcp ? "tcp" : "udp");
	if (add) {
		char *a[] = { "ufw", "allow", port, NULL }; (void)a;
		char *b[] = { "ufw", "allow", port, "comment", "pomelo-vpn", NULL };
		if (runq(b) != 0) return -1;
		char *t[] = { "ufw", "allow", "in", "on", "tun0", "from", (char *)c->subnet, NULL };
		runq(t);
		if (c->access != VP_ACC_HOST) {
			char *r[] = { "ufw", "route", "allow", "from", (char *)c->subnet, "comment", "pomelo-vpn", NULL };
			runq(r);
			if (ufw_block_add(c)) return -1;
		}
	} else {
		char *b[] = { "ufw", "delete", "allow", port, NULL }; runq(b);
		char *t[] = { "ufw", "delete", "allow", "in", "on", "tun0", "from", (char *)c->subnet, NULL }; runq(t);
		char *r[] = { "ufw", "route", "delete", "allow", "from", (char *)c->subnet, NULL }; runq(r);
		ufw_block_remove();
	}
	char *rl[] = { "ufw", "reload", NULL };
	runq(rl);
	return 0;
}
static const char *detect_fw(void)
{
	if (vp_have("firewall-cmd")) { char *a[] = { "firewall-cmd", "--state", NULL }; char *o = capture(a); int ok = o && strstr(o, "running"); free(o); if (ok) return "firewalld"; }
	if (vp_have("ufw")) { char *t = vp_read_file("/etc/ufw/ufw.conf", 4096, NULL); int ok = t && strstr(t, "ENABLED=yes"); free(t); if (ok) return "ufw"; }
	return "iptables";
}
static int write_sysctl(int ts, int on, int ipv6)
{
	const char *path = ts ? VP_SYSCTL_TS : VP_SYSCTL_VPN;
	if (!on) { unlink(path); return 0; }
	char b[512];
	vp_sysctl_conf(ipv6, b, sizeof b, ts);
	mkdir_p("/etc/sysctl.d", 0755);
	if (vp_write_atomic(path, b, strlen(b), 0644)) return -1;
	char *a[] = { "sysctl", "-w", "net.ipv4.ip_forward=1", NULL };
	runq(a);
	return 0;
}
static int cmd_fw_apply(int argc, char **argv)
{
	const char *mode = "auto";
	for (int i = 0; i < argc; i++) { if (!strcmp(argv[i], "--mode") && i + 1 < argc) mode = argv[++i]; else return usage(N_("不認得的參數")); }
	VpnCfg c;
	if (load_cfg(&c)) return fail(N_("還沒有設定伺服器"));
	if (!strcmp(mode, "auto")) mode = detect_fw();
	if (strcmp(mode, "ufw") && strcmp(mode, "firewalld") && strcmp(mode, "iptables") && strcmp(mode, "none")) return usage("mode");
	/* 改設定時先移除舊的 */
	char *old = vp_read_file(VP_PUB_DIR "/fw.txt", 1024, NULL);
	free(old);
	backup_fw();
	if (c.access != VP_ACC_HOST) { if (write_sysctl(0, 1, 0)) return fail(N_("無法寫入 sysctl 設定")); }
	int rc = 0;
	if (!strcmp(mode, "firewalld")) rc = firewalld_apply(&c, 1);
	else if (!strcmp(mode, "ufw")) rc = ufw_apply(&c, 1);
	else if (!strcmp(mode, "iptables")) {
		char helper[200]; snprintf(helper, sizeof helper, "%s/pomelo-vpn-admin", LIBEXEC);
		char unit[1024];
		if (vp_nat_unit(unit, sizeof unit, helper)) return fail("unit");
		mkdir_p("/etc/systemd/system", 0755);
		if (vp_write_atomic(VP_NAT_UNIT, unit, strlen(unit), 0644)) return fail(N_("無法寫入 systemd 單元"));
		char *dr[] = { "systemctl", "daemon-reload", NULL }; runq(dr);
		char *en[] = { "systemctl", "enable", "pomelo-vpn-nat.service", NULL }; runq(en);
		char *rs[] = { "systemctl", "restart", "pomelo-vpn-nat.service", NULL };
		if (runq(rs) != 0) rc = ipt_steps(&c, 1);   /* 沒有 systemd（例如容器）：直接套用 */
	}
	if (rc != 0) return fail(N_("套用防火牆設定失敗；已備份原本的設定"));
	char fw[512];
	snprintf(fw, sizeof fw, "mode=%s\napplied=1\nport=%d\nproto=%s\nsubnet=%s\naccess=%d\n", mode, c.port, c.tcp ? "tcp" : "udp", c.subnet, c.access);
	vp_write_atomic(VP_PUB_DIR "/fw.txt", fw, strlen(fw), 0644);
	printf("OK\n");
	return 0;
}
static int fw_remove_all(void)
{
	char *t = vp_read_file(VP_PUB_DIR "/fw.txt", 1024, NULL);
	VpnCfg c; int have = 0;
	if (t) {
		vp_cfg_defaults(&c);
		char mode[24] = "", proto[8] = "udp", subnet[24] = "10.8.0.0/24"; int port = 1194, access = 0;
		for (char *save = NULL, *l = strtok_r(t, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
			if (!strncmp(l, "mode=", 5)) vp_cpy(mode, sizeof mode, l + 5);
			else if (!strncmp(l, "port=", 5)) port = atoi(l + 5);
			else if (!strncmp(l, "proto=", 6)) vp_cpy(proto, sizeof proto, l + 6);
			else if (!strncmp(l, "subnet=", 7)) vp_cpy(subnet, sizeof subnet, l + 7);
			else if (!strncmp(l, "access=", 7)) access = atoi(l + 7);
		}
		vp_cpy(c.host, sizeof c.host, "example.com");
		c.port = port; c.tcp = !strcmp(proto, "tcp"); vp_cpy(c.subnet, sizeof c.subnet, subnet); c.access = access;
		if (c.access == VP_ACC_LAN) { c.nlan = 1; vp_cpy(c.lan[0], sizeof c.lan[0], "192.168.0.0/16"); }
		have = vp_cfg_validate(&c, NULL, 0);
		if (have) {
			if (!strcmp(mode, "firewalld")) firewalld_apply(&c, 0);
			else if (!strcmp(mode, "ufw")) ufw_apply(&c, 0);
		}
		free(t);
	}
	/* 自己的鏈與單元一律清掉（冪等） */
	VpnCfg d; vp_cfg_defaults(&d); vp_cpy(d.host, sizeof d.host, "example.com");
	ipt_steps(&d, 0);
	char *dis[] = { "systemctl", "disable", "--now", "pomelo-vpn-nat.service", NULL }; runq(dis);
	unlink(VP_NAT_UNIT);
	char *dr[] = { "systemctl", "daemon-reload", NULL }; runq(dr);
	unlink(VP_SYSCTL_VPN);
	unlink(VP_PUB_DIR "/fw.txt");
	return 0;
}

static int cmd_selinux(void)
{
	VpnCfg c;
	if (load_cfg(&c)) return fail(N_("還沒有設定伺服器"));
	if (!vp_have("semanage")) { printf("OK\n"); return 0; }
	/* 狀態檔資料夾要有 openvpn 的標籤，降權後的 openvpn 才寫得進去（SELinux 開著時） */
	char *f1[] = { "semanage", "fcontext", "-a", "-t", "openvpn_var_run_t", "/run/pomelo-vpn(/.*)?", NULL };
	if (runq(f1) != 0) { f1[2] = "-m"; runq(f1); }
	if (vp_have("restorecon")) { char *rc[] = { "restorecon", "-R", VP_RUN_PRIV, NULL }; runq(rc); }
	if (c.port != 1194) {
		char port[16]; snprintf(port, sizeof port, "%d", c.port);
		char *a2[] = { "semanage", "port", "-a", "-t", "openvpn_port_t", "-p", c.tcp ? "tcp" : "udp", port, NULL };
		if (runq(a2) != 0) { a2[2] = "-m"; if (runq(a2) != 0) return fail(N_("無法設定 SELinux 連接埠標籤")); }
	}
	printf("OK\n");
	return 0;
}

static int rm_tree(const char *p)
{
	/* 只刪我們自己的固定路徑；用 rm -rf 不跟隨符號連結（rm 預設如此）。 */
	char *a[] = { "rm", "-rf", "--", (char *)p, NULL };
	return runq(a);
}
static int cmd_uninstall(int argc, char **argv)
{
	int all = 0, ok = 0, keep = 0;
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--all")) all = 1;
		else if (!strcmp(argv[i], "--keep-pki")) keep = 1;
		else if (!strcmp(argv[i], "--confirm") && i + 1 < argc) { ok = !strcmp(argv[++i], VP_NAME); }
		else return usage(N_("不認得的參數"));
	}
	if (all == keep) return usage("uninstall");
	if (!ok) return usage(N_("需要輸入伺服器名稱確認"));
	char *s1[] = { "systemctl", "disable", "--now", SVC, NULL }; runq(s1);
	fw_remove_all();
	unlink(VP_CONF_FILE);
	unlink(VP_TMPFILES);
	rm_tree(VP_RUN_PRIV);
	if (all) {
		rm_tree(VP_PKI_DIR);
		rm_tree(VP_PUB_DIR);
	} else {
		unlink(VP_PUB_DIR "/info.conf");
	}
	printf("OK\n");
	return 0;
}

static int cmd_backup(int argc, char **argv)
{
	const char *out = NULL;
	for (int i = 0; i < argc; i++) { if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i]; else return usage(N_("不認得的參數")); }
	if (!out || out[0] != '/' || strlen(out) > 400 || strstr(out, "/../") || !vp_have("gpg")) return usage(N_("需要完整路徑與 gpg"));
	const char *pu = getenv("PKEXEC_UID");
	uid_t uid = pu ? (uid_t)strtoul(pu, NULL, 10) : 0;
	read_pass();
	if (!have_caps || strlen(caps) < 8) return fail(N_("封存密碼至少 8 個字元"));
	/* 以呼叫者的身分開檔：他沒權限寫的地方我們也寫不進去；不跟隨符號連結、不覆蓋既有檔案 */
	int fd;
	if (uid) {
		if (seteuid(uid)) return fail(N_("無法切換身分"));
		fd = open(out, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
		(void)!seteuid(0);
	} else fd = open(out, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) return fail(N_("無法建立輸出檔（已存在或沒有權限）"));
	int tp[2], pp[2];
	if (pipe(tp) || pipe(pp)) return fail("pipe");
	pid_t t = fork();
	if (!t) {
		dup2(tp[1], 1); close(tp[0]); close(tp[1]); close(pp[0]); close(pp[1]); close(fd);
		execlp("tar", "tar", "-cf", "-", "-C", "/", "etc/openvpn/pomelo-pki", "etc/openvpn/server/pomelo.conf", "var/lib/pomelo-vpn", (char *)NULL);
		_exit(127);
	}
	pid_t g = fork();
	if (!g) {
		dup2(tp[0], 0); dup2(fd, 1);
		if (pp[0] != 3) { dup2(pp[0], 3); }
		close(tp[0]); close(tp[1]); close(pp[1]);
		execlp("gpg", "gpg", "--batch", "--yes", "--pinentry-mode", "loopback", "--passphrase-fd", "3", "--symmetric", "--cipher-algo", "AES256", "-o", "-", (char *)NULL);
		_exit(127);
	}
	close(tp[0]); close(tp[1]); close(pp[0]); close(fd);
	(void)!write(pp[1], caps, strlen(caps)); close(pp[1]);
	int s1, s2; waitpid(t, &s1, 0); waitpid(g, &s2, 0);
	memset(caps, 0, sizeof caps);
	if (!WIFEXITED(s1) || WEXITSTATUS(s1) > 1 || !WIFEXITED(s2) || WEXITSTATUS(s2) != 0) { unlink(out); return fail(N_("加密封存失敗")); }
	printf("OK\n");
	return 0;
}

/* ---- Tailscale */
static int download_key(const char *url, const char *dest)
{
	if (!vp_valid_https_url(url)) return -1;
	char *a[] = { "curl", "--proto", "=https", "--tlsv1.2", "--fail", "--silent", "--show-error", "--location", "--max-redirs", "3", "--max-time", "30", "--max-filesize", "1048576", "-o", (char *)dest, (char *)url, NULL };
	return run_show(a, NULL, NULL);
}
static int cmd_ts_repo_add(int argc, char **argv)
{
	const char *id = NULL, *keyurl_override = NULL, *fpr_override = NULL;
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--id") && i + 1 < argc) id = argv[++i];
#ifdef VPN_TEST_HOOKS
		else if (!strcmp(argv[i], "--key-url") && i + 1 < argc) keyurl_override = argv[++i];
		else if (!strcmp(argv[i], "--fpr") && i + 1 < argc) fpr_override = argv[++i];
#endif
		else return usage(N_("不認得的參數"));
	}
	const VpnTsRepo *r = NULL;
	extern const VpnTsRepo *vp_ts_repo_by_id(const char *);
	if (id) r = vp_ts_repo_by_id(id);
	if (!r) return usage(N_("不認得的軟體庫代號"));
	if (!vp_have("gpg")) return fail(N_("需要 gpg 才能核對金鑰指紋；請先安裝 gnupg（Debian／Ubuntu）或 gnupg2（Fedora／Rocky）"));
	if (!vp_have("curl")) return fail(N_("需要 curl 才能下載金鑰；請先安裝 curl"));
	char keypath[200], listpath[200], body[1024];
	vp_ts_repo_files(r, keypath, sizeof keypath, listpath, sizeof listpath, body, sizeof body);
	char tmpdir[] = "/var/lib/pomelo-vpn-keyXXXXXX";
	if (!mkdtemp(tmpdir)) return fail(N_("無法建立暫存資料夾"));
	char tmp[300]; snprintf(tmp, sizeof tmp, "%s/key", tmpdir);
	int rc = 1;
	if (download_key(keyurl_override ? keyurl_override : r->key_url, tmp) != 0) { rm_tree(tmpdir); return fail(N_("下載簽章金鑰失敗（網路或 TLS 驗證失敗）；稍後重試")); }
	char *gp[] = { "gpg", "--batch", "--show-keys", "--with-colons", tmp, NULL };
	char *o = capture(gp);
	char fprs[4][48];
	int n = o ? vp_fpr_from_colons(o, fprs, 4) : 0;
	free(o);
	char want[48];
	if (vp_fpr_norm(fpr_override ? fpr_override : r->fpr, want, sizeof want)) { rm_tree(tmpdir); return fail("fpr"); }
	if (n != 1 || strcmp(fprs[0], want)) { rm_tree(tmpdir); return fail(N_("金鑰指紋與預期不符，已中止，沒有新增軟體庫")); }
	printf("指紋核對相符：%s\n", want);
	if (r->apt) mkdir_p("/usr/share/keyrings", 0755); else mkdir_p("/etc/pki/rpm-gpg", 0755);
	if (copy_file(tmp, keypath, 0644) || vp_write_atomic(listpath, body, strlen(body), 0644)) { rm_tree(tmpdir); return fail(N_("無法寫入軟體庫設定")); }
	rm_tree(tmpdir);
	if (r->apt) { char *u[] = { "apt-get", "update", NULL }; rc = run_show(u, NULL, NULL); }
	else { char *u[] = { "dnf", "-y", "makecache", NULL }; rc = run_show(u, NULL, NULL); }
	if (rc != 0) return fail(N_("軟體庫已新增，但更新套件清單失敗"));
	printf("OK\n");
	return 0;
}
static int cmd_ts_repo_remove(void)
{
	const char *files[] = { "/etc/apt/sources.list.d/tailscale.list", "/usr/share/keyrings/tailscale-archive-keyring.gpg", "/etc/yum.repos.d/tailscale.repo", "/etc/pki/rpm-gpg/RPM-GPG-KEY-tailscale" };
	for (size_t i = 0; i < LEN_(files); i++) unlink(files[i]);
	if (vp_have("apt-get")) { char *u[] = { "apt-get", "update", NULL }; runq(u); }
	printf("OK\n");
	return 0;
}
static int cmd_ts_operator(void)
{
	const char *pu = getenv("PKEXEC_UID");
	if (!pu) return fail(N_("需要透過 pkexec 執行"));
	struct passwd *pw = getpwuid((uid_t)strtoul(pu, NULL, 10));
	if (!pw || !pw->pw_uid) return fail(N_("無法判斷使用者"));
	for (const char *p = pw->pw_name; *p; p++) if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-' && *p != '.') return fail(N_("使用者名稱不合法"));
	char arg[100]; snprintf(arg, sizeof arg, "--operator=%s", pw->pw_name);
	char *a[] = { "tailscale", "set", arg, NULL };
	if (run_show(a, NULL, NULL) != 0) return fail(N_("設定 Tailscale 操作者失敗"));
	printf("OK\n");
	return 0;
}
static int cmd_ts_service(int argc, char **argv)
{
	if (argc != 1) return usage("ts-service");
	char *a[] = { "systemctl", NULL, "--now", "tailscaled.service", NULL };
	if (!strcmp(argv[0], "enable")) a[1] = "enable"; else if (!strcmp(argv[0], "disable")) a[1] = "disable"; else return usage("ts-service");
	if (run_show(a, NULL, NULL) != 0) return fail(N_("systemctl 執行失敗"));
	printf("OK\n");
	return 0;
}

int vp_admin_main(int argc, char **argv)
{
	umask(077);
	setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
	if (argc < 2) return usage(N_("用法：pomelo-vpn-admin 子命令 …"));
	if (geteuid() != 0) return usage(N_("需要管理員權限"));
	const char *c = argv[1];
	int n = argc - 2; char **a = argv + 2;
	if (!strcmp(c, "check")) return cmd_check();
	if (!strcmp(c, "pki-init")) return cmd_pki_init(n, a);
	if (!strcmp(c, "server-conf")) return cmd_server_conf(n, a);
	if (!strcmp(c, "client-add") || !strcmp(c, "client-export") || !strcmp(c, "client-revoke") || !strcmp(c, "client-delete") || !strcmp(c, "client-renew")) return cmd_client(c, n, a);
	if (!strcmp(c, "server-renew") || !strcmp(c, "crl-renew")) return cmd_renew_srv(c, n, a);
	if (!strcmp(c, "service")) return cmd_service(n, a);
	if (!strcmp(c, "fw-apply")) return cmd_fw_apply(n, a);
	if (!strcmp(c, "fw-remove")) { fw_remove_all(); printf("OK\n"); return 0; }
	if (!strcmp(c, "nat-up")) return cmd_nat(1);
	if (!strcmp(c, "nat-down")) return cmd_nat(0);
	if (!strcmp(c, "sysctl")) { if (n == 1 && (!strcmp(a[0], "on") || !strcmp(a[0], "off"))) { write_sysctl(0, !strcmp(a[0], "on"), 0); printf("OK\n"); return 0; } return usage("sysctl"); }
	if (!strcmp(c, "selinux-port")) return cmd_selinux();
	if (!strcmp(c, "backup-export")) return cmd_backup(n, a);
	if (!strcmp(c, "uninstall")) return cmd_uninstall(n, a);
	if (!strcmp(c, "ts-repo-add")) return cmd_ts_repo_add(n, a);
	if (!strcmp(c, "ts-repo-remove")) return cmd_ts_repo_remove();
	if (!strcmp(c, "ts-operator")) return cmd_ts_operator();
	if (!strcmp(c, "ts-sysctl")) { if (n == 1 && (!strcmp(a[0], "on") || !strcmp(a[0], "off"))) { write_sysctl(1, !strcmp(a[0], "on"), 0); printf("OK\n"); return 0; } return usage("ts-sysctl"); }
	if (!strcmp(c, "ts-service")) return cmd_ts_service(n, a);
	return usage(N_("不認得的子命令"));
}
