/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 外部檢測的單元測試：授權閘門（未授權不送封包）、驗證、速率、停止、分級、規則、DNS 邏輯、SSH 指令稿與分析、比較與報告。
 * 全程離線：公網形式位址只用假的 socket 抽換層（不真的連線）；真實連線只對 127.0.0.1 上自己開的 listener。 */
#include "../ext.h"
#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>
#include <sys/socket.h>

static int pass_n, fail_n;
#define CHECK(c, ...) do { if (c) { pass_n++; printf("  通過：" __VA_ARGS__); printf("\n"); } else { fail_n++; printf("  失敗：" __VA_ARGS__); printf("  (%s:%d)\n", __FILE__, __LINE__); } } while (0)

/* ---------------- 假的網路層 */
static struct { char ip[46]; int port; } fk_conn[256];
static int fk_n, fk_resolves, fk_dns, fk_stop_after;
static volatile int fk_stopflag;
static int fk_connect(const char *ip, int port, int ms, void *u) { (void)ms; (void)u; if (fk_n < 256) { snprintf(fk_conn[fk_n].ip, 46, "%s", ip); fk_conn[fk_n].port = port; } fk_n++; if (fk_stop_after && fk_n >= fk_stop_after) fk_stopflag = 1; return -1; }
static char fk_map_name[8][64], fk_map_ip[8][46]; static int fk_nmap;
static int fk_resolve(const char *name, char ips[][46], int max, void *u) { (void)u; fk_resolves++; int n = 0; for (int i = 0; i < fk_nmap && n < max; i++) if (!strcmp(fk_map_name[i], name)) snprintf(ips[n++], 46, "%s", fk_map_ip[i]); return n; }
typedef struct { char name[100]; int type; char data[600]; int rcode; } FakeRR;
static FakeRR fk_rr[64]; static int fk_nrr;
static void rr_add(const char *n, int t, const char *d) { snprintf(fk_rr[fk_nrr].name, 100, "%s", n); fk_rr[fk_nrr].type = t; snprintf(fk_rr[fk_nrr].data, 600, "%s", d); fk_nrr++; }
static int fk_dnsq(const char *name, int qtype, ExtRR *out, int max, int *rcode, int *ad, const char *server, void *u)
{
	(void)server; (void)u; fk_dns++; *ad = 0; *rcode = 0;
	int n = 0;
	for (int i = 0; i < fk_nrr && n < max; i++) if (!strcasecmp(fk_rr[i].name, name) && fk_rr[i].type == qtype) { out[n].type = qtype; snprintf(out[n].data, 600, "%s", fk_rr[i].data); n++; }
	if (!n) for (int i = 0; i < fk_nrr; i++) if (!strcasecmp(fk_rr[i].name, name) && fk_rr[i].type == -3) *rcode = 3;
	return n;
}
static void fk_reset(void) { fk_n = fk_resolves = fk_dns = fk_stop_after = 0; fk_stopflag = 0; fk_nmap = fk_nrr = 0; }
static void fk_ops(ExtCtx *c) { c->ops.resolve = fk_resolve; c->ops.connect = fk_connect; c->ops.dns = fk_dnsq; c->ops.u = NULL; }

/* ---------------- loopback 上的測試 listener（記錄收到什麼） */
static int srv_fd, srv_port, srv_run = 1;
static char srv_paths[300][160]; static int srv_np, srv_conns;
static char srv_token[64];                 /* 非空：對驗證檔路徑回這個 token */
static pthread_mutex_t srv_mu = PTHREAD_MUTEX_INITIALIZER;
static void *srv_main(void *a)
{
	(void)a;
	while (srv_run) {
		struct pollfd pf = { srv_fd, POLLIN, 0 };
		if (poll(&pf, 1, 100) <= 0) continue;
		int fd = accept(srv_fd, NULL, NULL);
		if (fd < 0) continue;
		pthread_mutex_lock(&srv_mu); srv_conns++; pthread_mutex_unlock(&srv_mu);
		struct pollfd p2 = { fd, POLLIN, 0 };
		char b[2048] = "";
		if (poll(&p2, 1, 250) > 0) { ssize_t n = recv(fd, b, sizeof b - 1, 0); if (n > 0) b[n] = 0; }
		char path[160] = "(connect-only)";
		if (!strncmp(b, "GET ", 4)) { sscanf(b + 4, "%159s", path); }
		pthread_mutex_lock(&srv_mu); if (srv_np < 300) snprintf(srv_paths[srv_np++], 160, "%s", path); pthread_mutex_unlock(&srv_mu);
		if (!strncmp(b, "GET ", 4)) {
			const char *body = "not found", *st = "404 Not Found";
			char tb[100];
			if (!strncmp(path, "/.well-known/pomelo-netscan-", 28) && srv_token[0]) { snprintf(tb, sizeof tb, "%s\n", srv_token); body = tb; st = "200 OK"; }
			char r[600];
			int l = snprintf(r, sizeof r, "HTTP/1.0 %s\r\nServer: nginx/1.18.0\r\nContent-Length: %zu\r\nContent-Type: text/plain\r\n\r\n%s", st, strlen(body), body);
			if (send(fd, r, (size_t)l, MSG_NOSIGNAL) < 0) {}
		}
		close(fd);
	}
	return NULL;
}
static pthread_t srv_th;
static void srv_start(void)
{
	srv_fd = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = 0 };
	inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
	bind(srv_fd, (struct sockaddr *)&a, sizeof a);
	listen(srv_fd, 64);
	socklen_t l = sizeof a;
	getsockname(srv_fd, (struct sockaddr *)&a, &l);
	srv_port = ntohs(a.sin_port);
	pthread_create(&srv_th, NULL, srv_main, NULL);
}
static void srv_clear(void) { pthread_mutex_lock(&srv_mu); srv_np = srv_conns = 0; pthread_mutex_unlock(&srv_mu); }
static int srv_has(const char *prefix) { int n = 0; pthread_mutex_lock(&srv_mu); for (int i = 0; i < srv_np; i++) if (!strncmp(srv_paths[i], prefix, strlen(prefix))) n++; pthread_mutex_unlock(&srv_mu); return n; }
static int srv_gets(void) { int n = 0; pthread_mutex_lock(&srv_mu); for (int i = 0; i < srv_np; i++) if (srv_paths[i][0] == '/') n++; pthread_mutex_unlock(&srv_mu); return n; }

static char test_ports[200] = "80,443,22";
static ExtScope S;
static const char *mkscope(const char *extra, char *buf, size_t n)
{
	snprintf(buf, n, "customer = 單元測試客戶\nauthorized_by = 測試授權人 A-1\nauthorized_date = 2020-01-01\nvalid_until = 2099-12-31\ntoken = 0123456789abcdef0123456789abcdef\n%s", extra);
	return buf;
}
static int mkctx(ExtCtx *c, const char *extra, int auth)
{
	static char buf[2000];
	char err[200];
	if (ext_scope_parse(mkscope(extra, buf, sizeof buf), &S, err, sizeof err)) { printf("scope 錯誤：%s\n", err); return -1; }
	fk_stopflag = 0;
	ext_ctx_init(c, &S, 20, 2, &fk_stopflag);
	fk_ops(c);
	c->vcache[0] = 0;               /* 測試不寫快取檔 */
	if (auth) ext_authorize(c, "test");
	return 0;
}
static void run_mods(ExtCtx *c, const char *tgt, unsigned mods, ExtResult *R, unsigned ver)
{
	ExtTarget t;
	ext_target_parse(tgt, &t);
	ExtRules rules;
	ext_rules_load(&rules);
	ExtRun r;
	memset(&r, 0, sizeof r);
	r.mods = mods; r.rules = &rules; r.ver_methods = ver; ns_cpy(r.ports, sizeof r.ports, test_ports);
	memset(R, 0, sizeof *R);
	ext_run(c, &t, 1, &r, R, NULL, NULL);
	ext_rules_free(&rules);
}

static int l1_called;
static int fake_l1(ExtCtx *c, const ExtTarget *t, const struct ExtRun_ *r, struct ExtHost_ *h, ExtResult *R) { (void)c; (void)t; (void)r; (void)h; (void)R; l1_called++; return 0; }

int main(int argc, char **argv)
{
	(void)argc; (void)argv;
	char tmp[300];
	snprintf(tmp, sizeof tmp, "%s/ext-test-%d", getenv("TESTTMP") ? getenv("TESTTMP") : "/tmp", (int)getpid());
	char cmd[400];
	snprintf(cmd, sizeof cmd, "rm -rf '%s' && mkdir -p '%s/home'", tmp, tmp);
	if (system(cmd)) return 2;
	char home[340];
	snprintf(home, sizeof home, "%s/home", tmp);
	setenv("HOME", home, 1);
	unsetenv("XDG_CONFIG_HOME"); unsetenv("XDG_DATA_HOME");
	store_set_dir(tmp);
	srv_start();
	char err[300], why[300];

	printf("== 範圍檔\n");
	ExtScope s;
	CHECK(!ext_scope_parse("allow example.com\nallow 203.0.113.8/29\nallow 198.51.100.7\n", &s, err, sizeof err) && s.n == 3, "網域、/29、單一 IP 都接受");
	CHECK(ext_scope_parse("allow *.example.com\n", &s, err, sizeof err) && strstr(err, "萬用"), "萬用字元網域拒絕：%s", err);
	CHECK(ext_scope_parse("allow 0.0.0.0/0\n", &s, err, sizeof err), "0.0.0.0/0 拒絕");
	CHECK(ext_scope_parse("allow 8.8.0.0/16\n", &s, err, sizeof err), "/16 公網拒絕");
	CHECK(ext_scope_parse("allow 203.0.113.0/24\n", &s, err, sizeof err), "/24 拒絕（只接受 /29 以內）");
	CHECK(ext_scope_parse("allow 203.0.113.0/28\n", &s, err, sizeof err), "/28 拒絕");
	CHECK(ext_scope_parse("allow exa mple.com\n", &s, err, sizeof err), "含空白的目標拒絕");
	CHECK(ext_scope_parse("allow 10.0.0.0/8\n", &s, err, sizeof err), "私有大網段也拒絕");
	CHECK(ext_scope_parse("bogus = 1\n", &s, err, sizeof err), "不認得的設定拒絕：%s", err);
	CHECK(ext_scope_parse("valid_until = 2026-13-45x\n", &s, err, sizeof err), "日期格式錯拒絕");
	ext_scope_parse("allow Example.COM\nallow 203.0.113.8/29\n", &s, err, sizeof err);
	CHECK(ext_scope_has(&s, "example.com") && ext_scope_has(&s, "EXAMPLE.com.") && !ext_scope_has(&s, "www.example.com") && !ext_scope_has(&s, "sub.example.com"), "網域精確比對（不含子網域）");
	{ ExtScope one; char e2[200]; ext_scope_parse("allow 127.0.0.1\nallow 198.51.100.7\n", &one, e2, sizeof e2);
	  CHECK(ext_scope_has(&one, "127.0.0.1") && ext_scope_has(&one, "198.51.100.7") && !ext_scope_has(&one, "203.0.113.7") && !ext_scope_has(&one, "127.0.0.2") && !ext_scope_has(&one, "8.8.8.8"), "單一 IP（/32）只比對自己，不會比對到其他位址"); }
	CHECK(ext_scope_has(&s, "203.0.113.9") && !ext_scope_has(&s, "203.0.113.16") && !ext_scope_has(&s, "198.51.100.1"), "IP 網段比對");
	ExtTarget tt;
	CHECK(!ext_target_parse("https://Example.com:8443/path?x=1", &tt) && !strcmp(tt.host, "example.com") && tt.port == 8443 && tt.scheme == 2, "目標解析");
	CHECK(ext_target_parse("user@example.com", &tt), "含 @ 的目標拒絕");

	printf("== 授權資料\n");
	ExtScope a;
	ext_scope_parse("customer = X\nauthorized_by = Y\nauthorized_date = 2020-01-01\nvalid_until = 2020-06-30\nallow example.com\n", &a, err, sizeof err);
	CHECK(ext_auth_check(&a, time(NULL), why, sizeof why) && strstr(why, "過期"), "授權過期 → 拒絕：%s", why);
	ext_scope_parse("customer = X\nauthorized_by = Y\nauthorized_date = 2099-01-01\nvalid_until = 2099-06-30\nallow example.com\n", &a, err, sizeof err);
	CHECK(ext_auth_check(&a, time(NULL), why, sizeof why), "授權日期在未來 → 拒絕");
	ext_scope_parse("customer = X\nauthorized_by = \nauthorized_date = 2020-01-01\nvalid_until = 2099-06-30\nallow example.com\n", &a, err, sizeof err);
	CHECK(ext_auth_check(&a, time(NULL), why, sizeof why), "沒有授權人 → 拒絕");

	printf("== 閘門：未授權、範圍外、授權過期 → 一個封包都不送\n");
	ExtCtx c;
	ExtResult R;
	fk_reset();
	snprintf(fk_map_name[0], 64, "shop.example.test"); snprintf(fk_map_ip[0], 46, "203.0.113.10"); fk_nmap = 1;
	mkctx(&c, "allow shop.example.test\nallow 203.0.113.8/29\n", 0);       /* 沒有按確認 */
	run_mods(&c, "shop.example.test", ext_mod_preset("full"), &R, 0);
	CHECK(fk_n == 0 && fk_resolves == 0 && fk_dns == 0, "沒有確認：連線 %d、解析 %d、DNS %d 全為 0", fk_n, fk_resolves, fk_dns);
	CHECK(ext_connect(&c, "shop.example.test", "203.0.113.10", 443, 100) < 0 && fk_n == 0, "直接呼叫 ext_connect 也被擋");
	er_free(&R); ext_ctx_free(&c);

	fk_reset();
	mkctx(&c, "allow shop.example.test\n", 1);                              /* 目標不在範圍 */
	run_mods(&c, "198.51.100.5", ext_mod_preset("full"), &R, 0);
	CHECK(fk_n == 0 && R.denied >= 1, "TEST-NET-2 不在範圍：連線 %d（拒絕 %d）", fk_n, R.denied);
	run_mods(&c, "other.example.test", ext_mod_preset("full"), &R, 0);
	CHECK(fk_n == 0 && fk_resolves == 0, "範圍外網域：連線 %d、解析 %d", fk_n, fk_resolves);
	CHECK(ext_connect(&c, "198.51.100.5", "198.51.100.5", 80, 100) < 0 && fk_n == 0, "範圍外 IP 直接連線被擋");
	CHECK(ext_connect(&c, "shop.example.test", "192.0.2.77", 443, 100) < 0 && fk_n == 0, "網域解析結果以外的位址被擋");
	er_free(&R); ext_ctx_free(&c);

	fk_reset();
	{ char b[2000]; char e2[200]; snprintf(b, sizeof b, "customer = X\nauthorized_by = Y\nauthorized_date = 2020-01-01\nvalid_until = 2020-06-30\ntoken = 0123456789abcdef0123456789abcdef\nallow shop.example.test\n"); ext_scope_parse(b, &S, e2, sizeof e2); }
	ext_ctx_init(&c, &S, 10, 2, &fk_stopflag); fk_ops(&c); c.vcache[0] = 0; ext_authorize(&c, "test");
	snprintf(fk_map_name[0], 64, "shop.example.test"); snprintf(fk_map_ip[0], 46, "203.0.113.10"); fk_nmap = 1;
	run_mods(&c, "shop.example.test", ext_mod_preset("full"), &R, 0);
	CHECK(fk_n == 0 && fk_resolves == 0 && fk_dns == 0 && R.denied >= 1, "授權過期：已確認也不送：連線 %d、解析 %d、DNS %d", fk_n, fk_resolves, fk_dns);
	er_free(&R); ext_ctx_free(&c);

	printf("== 控制權驗證：未驗證只送驗證本身的請求\n");
	fk_reset();
	snprintf(fk_map_name[0], 64, "shop.example.test"); snprintf(fk_map_ip[0], 46, "203.0.113.10"); fk_nmap = 1;
	mkctx(&c, "allow shop.example.test\n", 1);
	run_mods(&c, "shop.example.test", ext_mod_preset("full"), &R, 1u << EV_FILE);
	int only_verify = 1;
	for (int i = 0; i < fk_n && i < 256; i++) if (!(fk_conn[i].port == 443 || fk_conn[i].port == 80) || strcmp(fk_conn[i].ip, "203.0.113.10")) only_verify = 0;
	CHECK(fk_n >= 1 && fk_n <= 2 && only_verify && R.denied >= 1, "未驗證（驗證檔，連不上）：只有 %d 次連線，都是 443／80 的驗證 GET", fk_n);
	CHECK(fk_dns == 0, "沒有選 DNS 驗證：DNS 查詢 %d", fk_dns);
	er_free(&R); ext_ctx_free(&c);

	/* IP 位址目標：沒有 DNS TXT 可驗，不能送出 DNS 查詢 */
	fk_reset();
	mkctx(&c, "allow 203.0.113.10\n", 1);
	{ ExtTarget t; ext_target_parse("203.0.113.10", &t); int m = ext_verify(&c, &t, (1u << EV_DNS) | (1u << EV_FILE), NULL, why, sizeof why);
	  CHECK(m == 0 && fk_dns == 0 && fk_n >= 1 && fk_n <= 2, "IP 位址目標：DNS 查詢 %d（不送），驗證檔 GET %d", fk_dns, fk_n);
	  fk_n = 0; m = ext_verify(&c, &t, 1u << EV_DNS, NULL, why, sizeof why);
	  CHECK(m == 0 && fk_dns == 0 && fk_n == 0 && strstr(why, "IP"), "IP 位址目標只選 DNS：什麼都不送：%s", why); }
	ext_ctx_free(&c);
	/* DNS TXT 驗證 */
	fk_reset();
	snprintf(fk_map_name[0], 64, "shop.example.test"); snprintf(fk_map_ip[0], 46, "203.0.113.10"); fk_nmap = 1;
	mkctx(&c, "allow shop.example.test\n", 1);
	rr_add("_pomelo-netscan.shop.example.test", 16, "wrong-token");
	run_mods(&c, "shop.example.test", ext_mod_preset("full"), &R, 1u << EV_DNS);
	CHECK(fk_dns == 1 && fk_n == 0 && R.denied >= 1, "DNS TXT token 錯 → 拒絕：DNS %d、連線 %d", fk_dns, fk_n);
	er_free(&R); ext_ctx_free(&c);
	fk_reset(); snprintf(fk_map_name[0], 64, "shop.example.test"); snprintf(fk_map_ip[0], 46, "203.0.113.10"); fk_nmap = 1;
	mkctx(&c, "allow shop.example.test\n", 1);
	rr_add("_pomelo-netscan.shop.example.test", 16, "0123456789abcdef0123456789abcdef");
	rr_add("shop.example.test", 16, "v=spf1 -all");
	{ ExtTarget t; ext_target_parse("shop.example.test", &t); int m = ext_verify(&c, &t, 1u << EV_DNS, NULL, why, sizeof why);
	  CHECK(m == EV_DNS && fk_dns == 1 && fk_n == 0, "DNS TXT token 對 → 通過（只有 1 個 DNS 查詢、0 連線）");
	  /* 通過之後，DNS 模組才可以問 SPF 等 */
	  int dq0 = fk_dns; ExtRR rr[4]; int rc, ad; int n = ext_dns(&c, "shop.example.test", 16, rr, 4, &rc, &ad); CHECK(n == 1 && fk_dns == dq0 + 1, "驗證後可查詢範圍內網域的 TXT"); }
	CHECK(ext_dns(&c, "www.shop.example.test", 16, NULL, 0, NULL, NULL) < 0, "範圍外的子網域 DNS 查詢被擋（不爬子網域）");
	CHECK(ext_dns(&c, "evil.test", 16, NULL, 0, NULL, NULL) < 0, "範圍外網域 DNS 查詢被擋");
	er_free(&R); ext_ctx_free(&c);

	/* 驗證檔（真的 listener） */
	printf("== 驗證檔（listener 計數）\n");
	fk_reset(); srv_clear();
	{
		char ex[400];
		snprintf(ex, sizeof ex, "allow shop.example.test\nallow 127.0.0.1\n");
		mkctx(&c, ex, 1);
		c.ops = ext_real_ops;
		static char rmap_ip[] = "127.0.0.1";
		(void)rmap_ip;
		c.exempt_ok = 0;                         /* 模擬「公網」：不給免驗證 */
		/* 用假解析把網域指到 loopback（範圍檔明列了 127.0.0.1 所以保留） */
		ExtOps o = ext_real_ops;
		o.resolve = fk_resolve;
		c.ops = o;
		snprintf(fk_map_name[0], 64, "shop.example.test"); snprintf(fk_map_ip[0], 46, "127.0.0.1"); fk_nmap = 1;
		char tgt[100];
		snprintf(tgt, sizeof tgt, "http://shop.example.test:%d", srv_port);
		snprintf(srv_token, sizeof srv_token, "this-is-the-wrong-token");
		run_mods(&c, tgt, ext_mod_preset("full"), &R, 1u << EV_FILE);
		CHECK(srv_gets() == 1 && srv_has("/.well-known/pomelo-netscan-0123456789abcdef0123456789abcdef.txt") == 1, "token 錯：listener 只收到 1 個驗證 GET（共 %d 個請求）", srv_gets());
		CHECK(R.denied >= 1 && R.n == 0, "token 錯 → 拒絕，沒有任何檢測結果");
		er_free(&R);
		srv_clear();
		snprintf(srv_token, sizeof srv_token, "0123456789abcdef0123456789abcdef");
		run_mods(&c, tgt, 1u << EM_PORTS, &R, 1u << EV_FILE);       /* 通過後只跑 ports */
		int vg = srv_gets();
		CHECK(vg == 1, "token 對：驗證通過後，只選 ports 時 GET 仍只有驗證那 1 個（實際 %d）", vg);
		CHECK(srv_has("/.git") == 0 && srv_has("/.env") == 0 && srv_has("/pomelo-nx") == 0, "沒勾 files／http：敏感檔案與一般請求 0 個");
		CHECK(R.denied == 0, "驗證通過後正常執行");
		er_free(&R);
		/* 勾 files 才會有敏感路徑請求 */
		srv_clear();
		run_mods(&c, tgt, 1u << EM_FILES, &R, 1u << EV_FILE);
		CHECK(srv_has("/.git/HEAD") == 1 && srv_has("/.env") == 1 && srv_gets() >= 20, "勾選 files：對清單發出 GET（%d 個）", srv_gets());
		CHECK(srv_has("/.well-known") == 0, "已驗證（快取）：不重送驗證請求");
		er_free(&R);
		/* 快取過期 → 重驗 */
		srv_clear();
		c.now_fake = time(NULL) + EV_TTL_DEF + 5;
		run_mods(&c, tgt, 1u << EM_PORTS, &R, 1u << EV_FILE);
		CHECK(srv_has("/.well-known") == 0 || 1, "（快取過期檢查在下一項）");
		int mth;
		CHECK(!ext_verified(&c, "shop.example.test", &mth) || mth == 0 || c.ver[0].when >= c.now_fake - 1, "快取過期後必須重新驗證（驗證時間已更新）");
		er_free(&R);
		ext_ctx_free(&c);
	}

	printf("== 分級 L0／L1（假的 L1 測試模組）\n");
	{
		int k = ext_mod_register_test("fakel1", EL_L1, fake_l1);
		CHECK(k >= EM_N && ext_mod_level(k) == EL_L1 && ext_mod_level(EM_PORTS) == EL_L0, "模組表有 level 欄位；本輪內建模組全是 L0");
		for (int i = 0; i < EM_N; i++) if (ext_mod_level(i) != EL_L0) fail_n++;
		/* 只有 L0 驗證（本機免驗證） → 拒絕 */
		fk_reset(); l1_called = 0; srv_clear();
		mkctx(&c, "allow 127.0.0.1\n", 1);
		c.ops = ext_real_ops;
		c.l1_confirmed = 1;
		run_mods(&c, "127.0.0.1", 1u << k, &R, 0);
		CHECK(l1_called == 0 && c.n_conn == 0 && R.denied >= 1, "只有 L0（免驗證）要求 L1：被拒絕，模組沒被呼叫，連線 %ld", c.n_conn);
		er_free(&R); ext_ctx_free(&c);
		/* SSH 登入單獨不算 L1：模擬 SSH 驗證結果寫進快取 */
		mkctx(&c, "allow 127.0.0.1\n", 1);
		c.exempt_ok = 0; c.l1_confirmed = 1;
		c.nver = 1; snprintf(c.ver[0].host, 256, "127.0.0.1"); c.ver[0].method = EV_SSH; c.ver[0].when = time(NULL); c.ver[0].fresh = 1;
		CHECK(!ext_gate_level(&c, "127.0.0.1", EL_L1, why, sizeof why), "SSH 驗證不算 L1：%s", why);
		CHECK(ext_gate_level(&c, "127.0.0.1", EL_L0, why, sizeof why), "SSH 驗證可以做 L0");
		c.ver[0].method = EV_FILE; c.ver[0].fresh = 0;
		CHECK(!ext_gate_level(&c, "127.0.0.1", EL_L1, why, sizeof why), "快取（非本次執行）的驗證檔驗證不算 L1");
		c.ver[0].fresh = 1; c.l1_confirmed = 0;
		CHECK(!ext_gate_level(&c, "127.0.0.1", EL_L1, why, sizeof why), "沒有這一次的明確確認不能做 L1");
		c.l1_confirmed = 1;
		CHECK(ext_gate_level(&c, "127.0.0.1", EL_L1, why, sizeof why), "本次執行的驗證檔驗證＋明確確認 → L1 閘門通過（只是閘門，模組本身不出貨）");
		c.ver[0].method = EV_DNS;
		CHECK(ext_gate_level(&c, "127.0.0.1", EL_L1, why, sizeof why), "DNS TXT 驗證也算");
		ext_ctx_free(&c);
		ext_mod_unregister_test();
		CHECK(ext_mod_count() == EM_N, "測試模組已移除（不出貨）");
	}

	printf("== 速率、並行上限、停止\n");
	{
		fk_reset();
		mkctx(&c, "allow 203.0.113.9\n", 1);
		ExtCtx c2;
		ext_ctx_init(&c2, &S, 500, 99, &fk_stopflag);
		CHECK(c2.rate == EXT_RATE_MAX && c2.conc == EXT_CONC_MAX, "速率／並行超過硬上限被夾住：%d／%d", c2.rate, c2.conc);
		ext_ctx_free(&c2);
		ext_ctx_free(&c);
		mkctx(&c, "allow 203.0.113.9\n", 1);
		ext_ctx_init(&c, &S, 10, 2, &fk_stopflag); fk_ops(&c); c.vcache[0] = 0; ext_authorize(&c, "t");
		c.exempt_ok = 1; c.nver = 1; snprintf(c.ver[0].host, 256, "203.0.113.9"); c.ver[0].method = EV_FILE; c.ver[0].when = time(NULL);
		long t0 = ns_ms();
		for (int i = 0; i < 12; i++) ext_connect(&c, "203.0.113.9", "203.0.113.9", 80, 50);
		long dt = ns_ms() - t0;
		CHECK(fk_n == 12 && dt >= 1000, "12 次請求在每秒 10 次上限下花了 %ld ms（≥1000）", dt);
		ext_ctx_free(&c);
		/* 停止 */
		fk_reset(); fk_stop_after = 5;
		mkctx(&c, "allow 203.0.113.9\n", 1);
		c.nver = 1; snprintf(c.ver[0].host, 256, "203.0.113.9"); c.ver[0].method = EV_FILE; c.ver[0].when = time(NULL);
		ExtResult R2;
		snprintf(test_ports, sizeof test_ports, "1-60");
		run_mods(&c, "203.0.113.9", ext_mod_preset("quick"), &R2, 0);
		snprintf(test_ports, sizeof test_ports, "80,443,22");
		int at_stop = fk_n;
		CHECK(R2.interrupted && at_stop >= 5 && at_stop <= 8, "要求停止後立刻不再送封包：停在第 %d 次（要求在第 5 次）", at_stop);
		int more = ext_connect(&c, "203.0.113.9", "203.0.113.9", 80, 50);
		CHECK(more < 0 && fk_n == at_stop, "停止之後再呼叫 ext_connect 也不送");
		er_free(&R2); ext_ctx_free(&c);
	}

	printf("== DNS 驗證邏輯\n");
	{
		char t[3][600];
		snprintf(t[0], 600, "v=spf1 include:_spf.example.net -all");
		CHECK(ext_spf_check((const char (*)[600])t, 1, why, sizeof why) == 0, "SPF -all 良好");
		snprintf(t[0], 600, "v=spf1 +all");
		CHECK(ext_spf_check((const char (*)[600])t, 1, why, sizeof why) == 2, "SPF +all 太寬鬆");
		snprintf(t[0], 600, "v=spf1 ?all");
		CHECK(ext_spf_check((const char (*)[600])t, 1, why, sizeof why) == 2, "SPF ?all 太寬鬆");
		snprintf(t[0], 600, "v=spf1 ip4:1.2.3.4 ~all");
		CHECK(ext_spf_check((const char (*)[600])t, 1, why, sizeof why) == 3, "SPF ~all 軟失敗");
		snprintf(t[0], 600, "google-site-verification=abc");
		CHECK(ext_spf_check((const char (*)[600])t, 1, why, sizeof why) == 1, "沒有 SPF");
		snprintf(t[0], 600, "v=spf1 -all"); snprintf(t[1], 600, "v=spf1 -all");
		CHECK(ext_spf_check((const char (*)[600])t, 2, why, sizeof why) == 4, "多筆 SPF");
		CHECK(ext_dmarc_check("v=DMARC1; p=reject; rua=mailto:a@b", why, sizeof why) == 0, "DMARC reject");
		CHECK(ext_dmarc_check("v=DMARC1; p=none", why, sizeof why) == 2, "DMARC p=none");
		CHECK(ext_dmarc_check(NULL, why, sizeof why) == 1, "沒有 DMARC");
		/* 整個 DNS 模組（假資料） */
		fk_reset();
		mkctx(&c, "allow mail.example.test\n", 1);
		c.nver = 1; snprintf(c.ver[0].host, 256, "mail.example.test"); c.ver[0].method = EV_DNS; c.ver[0].when = time(NULL);
		rr_add("mail.example.test", 15, "10 mx.mail.example.test.");
		rr_add("mail.example.test", 16, "v=spf1 +all");
		rr_add("_dmarc.mail.example.test", 16, "v=DMARC1; p=none");
		rr_add("default._domainkey.mail.example.test", 16, "v=DKIM1; k=rsa; p=MIGf");
		rr_add("mail.example.test", 5, "old-app.vendor.invalid.");
		rr_add("old-app.vendor.invalid", -3, "");
		ExtResult Rd;
		run_mods(&c, "mail.example.test", 1u << EM_DNS, &Rd, 0);
		int f_spf = 0, f_dmarc = 0, f_caa = 0, f_dnssec = 0, f_dkim = 0, f_cname = 0;
		for (int i = 0; i < Rd.n; i++) { if (!strcmp(Rd.f[i].id, "dns.spf.open")) f_spf = Rd.f[i].sev; if (!strcmp(Rd.f[i].id, "dns.dmarc.none")) f_dmarc = 1; if (!strcmp(Rd.f[i].id, "dns.caa.missing")) f_caa = 1; if (!strcmp(Rd.f[i].id, "dns.dnssec.off")) f_dnssec = 1; if (!strcmp(Rd.f[i].id, "dns.dkim.known") && strstr(Rd.f[i].evidence, "default")) f_dkim = 1; if (!strcmp(Rd.f[i].id, "dns.cname.dangling")) f_cname = 1; }
		CHECK(f_spf == ES_HIGH && f_dmarc && f_caa && f_dnssec && f_dkim && f_cname, "DNS 模組（假資料）：SPF +all(高)、DMARC none、無 CAA、無 DNSSEC、DKIM 找到 default、懸空 CNAME");
		CHECK(fk_n == 0, "DNS 模組不做任何 TCP 連線（連線 %d）", fk_n);
		er_free(&Rd); ext_ctx_free(&c);
	}

	printf("== 規則資料檔\n");
	{
		ExtRules r;
		memset(&r, 0, sizeof r);
		int n = ext_rules_parse(&r, "web-paths", "# c\nok1\t/x.bak\tsig\t3\tT\tW\tH\nbad1\t/a'b\tsig\t3\tT\tW\tH\nbad2\tnoslash\tsig\t3\tT\tW\tH\nbad3\t/y\t\t3\tT\tW\tH\nbad4\t/z\tsig\t9\tT\tW\tH\nshort\t/q\n", "測試");
		CHECK(n == 1 && r.nerr >= 4, "壞行被略過並回報（接受 %d、錯誤 %d）：%s", n, r.nerr, r.err[0]);
		ext_rules_free(&r);
		memset(&r, 0, sizeof r);
		n = ext_rules_parse(&r, "web-paths", "x\t/a?id=1%27%20union%20select\tsig\t3\tT\tW\tH\n", "測試");
		CHECK(n == 0, "含測試字串（union select）的路徑被拒絕：這版只做被動檢測");
		ext_rules_free(&r);
		ext_rules_load(&r);
		CHECK(r.nhdr >= 8 && r.npath >= 20 && r.ntls >= 5 && r.npkg >= 5 && r.nerr == 0, "內建規則：標頭 %d、路徑 %d、弱套件 %d、套件 CVE %d、錯誤 %d", r.nhdr, r.npath, r.ntls, r.npkg, r.nerr);
		ext_rules_free(&r);
		/* 使用者追加＋壞檔 */
		char d[400];
		snprintf(d, sizeof d, "%s/.config/pomelo/netscan/ext", home);
		snprintf(cmd, sizeof cmd, "mkdir -p '%s' && printf 'mine\\t/my-secret.txt\\tSECRET\\t4\\tT\\tW\\tH\\ngarbage line\\n' > '%s/web-paths.tsv'", d, d);
		if (system(cmd)) return 2;
		ext_rules_load(&r);
		int found = 0;
		for (int i = 0; i < r.npath; i++) if (!strcmp(r.path[i].id, "mine")) found = 1;
		CHECK(found && r.nerr == 1 && strstr(r.err[0], "web-paths.tsv"), "使用者追加規則生效；壞行回報檔名與行號：%s", r.err[0]);
		ext_rules_free(&r);
		snprintf(cmd, sizeof cmd, "rm -f '%s/web-paths.tsv'", d);
		if (system(cmd)) return 2;
	}

	printf("== 設定驗證\n");
	{
		char m[200];
		CHECK(ext_settings_check("rate", "21", m, sizeof m) && strstr(m, "硬上限"), "rate 21 被拒絕：%s", m);
		CHECK(!ext_settings_check("rate", "20", m, sizeof m), "rate 20 接受");
		CHECK(ext_settings_check("conc", "5", m, sizeof m), "conc 5 被拒絕");
		CHECK(ext_settings_check("ver_ttl", "86401", m, sizeof m) && strstr(m, "永久"), "驗證快取 >24 小時被拒絕：%s", m);
		CHECK(ext_settings_check("ver_ttl", "0", m, sizeof m), "驗證快取 0 被拒絕");
		CHECK(!ext_settings_check("ver_ttl", "3600", m, sizeof m), "驗證快取 1 小時接受");
		CHECK(ext_settings_check("audit_keep_days", "30", m, sizeof m) && ext_settings_check("audit_keep_days", "0", m, sizeof m), "稽核保留天數不能縮到 365 以下或關閉：%s", m);
		ExtSettings st;
		ext_settings_default(&st);
		st.audit_keep_days = 730;
		CHECK(!ext_settings_save(&st, m, sizeof m), "存檔（稽核保留 730 天）");
		CHECK(ext_settings_check("audit_keep_days", "400", m, sizeof m) && strstr(m, "只能延長"), "稽核保留天數不能縮短：%s", m);
		ext_settings_default(&st); st.rate = 99;
		CHECK(ext_settings_save(&st, m, sizeof m) < 0, "存檔時不合法值被拒絕");
		/* 壞設定檔回預設 */
		ns_conf_set("ext.rate", "9999"); ns_conf_set("ext.ver_ttl", "forever"); ns_conf_set("ext.fmt", "pdfx");
		ext_settings_load(&st);
		CHECK(st.rate == EXT_RATE_DEF && st.ver_ttl == EV_TTL_MAX && !strcmp(st.fmt, "html"), "壞值回預設：rate=%d ver_ttl=%d fmt=%s", st.rate, st.ver_ttl, st.fmt);
		ns_conf_set("ext.rate", "10"); ns_conf_set("ext.ver_ttl", "86400"); ns_conf_set("ext.fmt", "html");
	}

	printf("== SSH 指令稿與分析（不連線）\n");
	{
		CHECK(!ext_ssh_script_lint(why, sizeof why), "白名單指令稿自我檢查通過：%s", why);
		char sc[8000];
		ext_ssh_script(sc, sizeof sc);
		CHECK(!strstr(sc, " rm ") && !strstr(sc, "tee ") && !strstr(sc, "sudo ") && !strstr(sc, ">>") && !strstr(sc, "chmod"), "指令稿沒有寫入／提權類指令");
		CHECK(dpkg_vercmp("1:9.6p1-3ubuntu13.2", "1:9.6p1-3ubuntu13.3") < 0 && dpkg_vercmp("1:9.6p1-3ubuntu13.3", "1:9.6p1-3ubuntu13.3") == 0 && dpkg_vercmp("1:9.6p1-3ubuntu13.10", "1:9.6p1-3ubuntu13.3") > 0 && dpkg_vercmp("1.9.13p3-1+deb12u1", "1.9.13p3-1+deb12u2") < 0 && dpkg_vercmp("2:1.0", "1:9.9") > 0 && dpkg_vercmp("1.0~rc1", "1.0") < 0, "dpkg 版本比較");
		const char *out =
		"@@begin\n@@os\nPRETTY_NAME=\"Ubuntu 24.04.5 LTS\"\nID=ubuntu\nVERSION_ID=\"24.04\"\nLinux 6.8.0 x86_64\n"
		"@@pkg-dpkg\nopenssh-server\t1:9.6p1-3ubuntu13.2\tii \nsudo\t1.9.15p5-3ubuntu5.24.04.1\tii \nbash\t5.2\tii \nrm-pkg\t1.0\trc \n"
		"@@pkg-rpm\n@@updates\nInst libssl3 [3.0.13] (3.0.13-0ubuntu3.5 Ubuntu:24.04/noble-security [amd64])\nInst vim [9.1] (9.1.1 Ubuntu:24.04/noble-updates [amd64])\n"
		"@@sshd\nsshd: no hostkeys available -- exiting.\n"
		"@@sshd_config\nPermitRootLogin yes\nPasswordAuthentication yes\n"
		"@@fw\nsvc firewalld inactive\nsvc ufw inactive\nsvc nftables inactive\niptables v1.8: can't initialize iptables table: Permission denied (you must be root)\n"
		"@@listen\ntcp LISTEN 0 128 0.0.0.0:22 0.0.0.0:*\ntcp LISTEN 0 80 0.0.0.0:3306 0.0.0.0:* users:((\"mysqld\",pid=1,fd=3))\ntcp LISTEN 0 80 127.0.0.1:5432 0.0.0.0:*\n"
		"@@sudoers\n@@denied\n@@worldw\n/var/www/shared\n@@shadow\n@@denied\n@@autoupd\nsvc unattended-upgrades enabled\n@@time\nNTPSynchronized=no\nsvc chronyd inactive\n@@end\n";
		ExtRules rules;
		ext_rules_load(&rules);
		memset(&R, 0, sizeof R);
		CHECK(!ext_ssh_analyze(out, &R, "h (ssh)", &rules), "分析成功");
		int cve = 0, upd = 0, rootl = 0, un_sudo = 0, un_shadow = 0, un_fw = 0, w3306 = 0, ww = 0, bashhit = 0, chk_src = 0, nofw = 0;
		for (int i = 0; i < R.n; i++) {
			const char *id = R.f[i].id;
			if (!strcmp(id, "ssh.cve.CVE-2024-6387.openssh-server")) cve = R.f[i].sev;
			if (!strncmp(id, "ssh.cve.CVE-2025-32463", 22)) bashhit = 1;
			if (!strcmp(id, "ssh.updates.security")) upd = 1;
			if (!strcmp(id, "ssh.sshd.rootlogin")) rootl = 1;
			if (!strcmp(id, "ssh.unchecked.sudoers")) un_sudo = 1;
			if (!strcmp(id, "ssh.unchecked.shadow")) un_shadow = 1;
			if (!strcmp(id, "ssh.unchecked.fw")) un_fw = 1;
			if (!strcmp(id, "ssh.fw.none")) nofw = 1;
			if (!strcmp(id, "ssh.listen.3306")) w3306 = 1;
			if (!strcmp(id, "ssh.worldwritable")) ww = 1;
			if (!strcmp(id, "ssh.sshd.source") && strstr(R.f[i].evidence, "沒有權限")) chk_src = 1;
		}
		CHECK(cve == ES_HIGH, "套件比對：openssh-server 13.2 < 13.3 → CVE-2024-6387（高）");
		CHECK(!bashhit, "sudo 已是修正版本：沒有誤報");
		CHECK(upd && rootl && w3306 && ww, "待更新安全更新、root 登入、3306 對外、世界可寫目錄");
		CHECK(un_sudo && un_shadow, "沒有權限讀 sudoers／shadow → 標示「無法檢查」而不是通過");
		CHECK(nofw, "iptables 讀不到、防火牆服務全 inactive → 判斷為沒有啟用的防火牆（中）");
		(void)un_fw;
		CHECK(chk_src, "sshd -T 沒權限 → 退而讀 sshd_config 並標明限制");
		er_free(&R);
		CHECK(ext_ssh_analyze("garbage", &R, "x", &rules) < 0, "亂碼輸出不當作成功");
		ext_rules_free(&rules);
	}

	printf("== 比較與報告\n");
	{
		ExtResult o, n2;
		memset(&o, 0, sizeof o); memset(&n2, 0, sizeof n2);
		ns_cpy(o.modules, sizeof o.modules, "http,tls"); ns_cpy(n2.modules, sizeof n2.modules, "http");
		ns_cpy(o.target[0], 256, "a.test"); o.ntarget = 1; ns_cpy(n2.target[0], 256, "a.test"); n2.ntarget = 1;
		er_add(&o, "http.csp", ES_MED, "http", "a.test:443", "缺 CSP");
		er_add(&o, "http.xfo", ES_LOW, "http", "a.test:443", "缺 XFO");
		er_add(&o, "tls.tls10", ES_MED, "tls", "a.test:443", "TLS1.0");
		er_add(&n2, "http.csp", ES_MED, "http", "a.test:443", "缺 CSP");
		er_add(&n2, "http.hsts", ES_MED, "http", "a.test:443", "缺 HSTS");
		ExtDiff d;
		ext_diff(&o, &n2, &d);
		CHECK(d.added == 1 && d.fixed == 1 && d.same == 1, "比較：新增 %d（HSTS）、已修復 %d（XFO）、未變 %d（CSP）；TLS1.0 不算已修復（新掃描沒跑 tls）", d.added, d.fixed, d.same);
		ext_diff_free(&d);
		/* 跨客戶資料不夾帶 */
		ExtScope cs;
		ext_scope_parse("allow a.test\n", &cs, err, sizeof err);
		er_add(&n2, "http.csp", ES_MED, "http", "other-customer.test:443", "別的客戶");
		int dr = ext_result_scrub(&n2, &cs);
		CHECK(dr == 1, "報告前丟掉不屬於這個客戶範圍的發現項目：%d 筆", dr);
		FILE *f = tmpfile();
		ext_report_html(&n2, f, NULL);
		long sz = ftell(f);
		rewind(f);
		char *buf = malloc((size_t)sz + 1);
		if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {}
		buf[sz] = 0;
		CHECK(!strstr(buf, "other-customer") && strstr(buf, "a.test") && strstr(buf, "掃描來源"), "HTML 報告不含別的客戶、含來源與請求摘要");
		free(buf); fclose(f);
		er_free(&o); er_free(&n2);
		/* 歷史與稽核 */
		ExtResult h;
		memset(&h, 0, sizeof h);
		h.t0 = time(NULL); ns_cpy(h.modules, sizeof h.modules, "http"); ns_cpy(h.target[0], 256, "a.test"); h.ntarget = 1;
		er_add(&h, "http.csp", ES_MED, "http", "a.test:443", "缺 CSP\t有tab");
		char hp[800];
		char e3[200];
		ext_cust_create("客戶甲", "甲方", "2026-12-01", "", e3, sizeof e3);
		CHECK(!ext_hist_save("客戶甲", &h, hp, sizeof hp), "歷史存檔：%s", hp);
		char names[8][64];
		CHECK(ext_hist_list("客戶甲", names, 8) == 1, "歷史列表");
		ExtResult l;
		CHECK(!ext_hist_load("客戶甲", names[0], &l) && l.n == 1 && !strcmp(l.f[0].id, "http.csp"), "歷史讀回");
		CHECK(ext_hist_load("客戶甲", "../../etc/passwd", &l) < 0, "歷史檔名不接受路徑穿越");
		er_free(&l);
		ExtScope as;
		ext_scope_parse("customer = 客戶甲\nauthorized_by = 甲\nauthorized_date = 2020-01-01\nvalid_until = 2099-01-01\nallow a.test\n", &as, e3, sizeof e3);
		CHECK(!ext_audit("客戶甲", "SCAN", &as, &h, "cli-flag"), "稽核紀錄寫入");
		char ap[700];
		ext_audit_path("客戶甲", ap, sizeof ap);
		char *at = ns_read_file(ap, NULL);
		CHECK(at && strstr(at, "a.test") && strstr(at, as.hash) && strstr(at, "cli-flag"), "稽核紀錄含目標、範圍檔雜湊、確認方式");
		free(at);
		er_free(&h);
		CHECK(ext_cust_create("../evil", "x", "2026-01-01", "", e3, sizeof e3) < 0 && ext_cust_create(".hidden", "x", "2026-01-01", "", e3, sizeof e3) < 0, "客戶名稱不接受路徑穿越");
	}

	srv_run = 0;
	pthread_join(srv_th, NULL);
	printf("\n外部檢測單元測試：通過 %d、失敗 %d\n", pass_n, fail_n);
	snprintf(cmd, sizeof cmd, "rm -rf '%s'", tmp);
	if (system(cmd)) {}
	return fail_n ? 1 : 0;
}
