/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ext_core.c — 外部檢測的授權閘門：範圍檔、客戶資料夾、授權資料、控制權驗證、速率與停止、設定
 *
 * 閘門的順序（任何一步不過，就一個封包都不送）：
 *   授權資料未過期 → 範圍檔列了這個目標 → 這一次執行有被使用者確認（ext_authorize）→ 控制權驗證（私有／loopback 免）
 *   → 速率 → 沒有被要求停止。驗證通過之前，只有驗證本身的那一個請求／查詢可以送出（verify_budget）。 */
#include "ext.h"
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/random.h>
#include <dirent.h>

/* ---------------------------------------------------------------- 小工具 */
static void hexs(const uint8_t *b, int n, char *out) { for (int i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]); }
static void lower(char *s) { for (; *s; s++) *s = (char)tolower((unsigned char)*s); }
time_t ext_now(const ExtCtx *c) { return c && c->now_fake ? c->now_fake : time(NULL); }
void ext_token_new(char *out, size_t n)
{
	uint8_t r[16];
	if (getrandom(r, sizeof r, 0) != (ssize_t)sizeof r) { for (int i = 0; i < 16; i++) r[i] = (uint8_t)(rand() ^ (int)ns_ms()); }
	char h[40];
	hexs(r, 16, h);
	snprintf(out, n, "%s", h);
}
static int valid_domain(const char *s)
{
	size_t l = strlen(s);
	if (l == 0 || l > 253 || s[0] == '.' || s[l - 1] == '.' || s[0] == '-') return 0;
	int dots = 0, alpha = 0;
	for (size_t i = 0; i < l; i++) {
		unsigned char ch = (unsigned char)s[i];
		if (!(isalnum(ch) || ch == '-' || ch == '.')) return 0;
		if (ch == '.') { dots++; if (i && s[i - 1] == '.') return 0; }
		if (isalpha(ch)) alpha = 1;
	}
	(void)dots;
	return alpha;       /* 全是數字與點的不是網域（那是 IP 寫法，要走 IP 規則） */
}
static int date_ok(const char *d)
{
	int y, m, dd;
	if (strlen(d) != 10 || sscanf(d, "%4d-%2d-%2d", &y, &m, &dd) != 3 || d[4] != '-' || d[7] != '-') return 0;
	return y >= 2000 && y < 2200 && m >= 1 && m <= 12 && dd >= 1 && dd <= 31;
}
static void today(time_t t, char *out)
{
	struct tm tm;
	localtime_r(&t, &tm);
	strftime(out, 16, "%Y-%m-%d", &tm);
}

/* ---------------------------------------------------------------- 範圍檔 */
/* 一個 allow 值：網域（精確）、單一 IPv4、或 /29 以內的 IPv4 網段。萬用字元與大網段一律拒絕。 */
static int parse_allow(const char *v, ExtScopeEnt *e, char *err, size_t en)
{
	memset(e, 0, sizeof *e);
#define BADA(...) do { if (err) snprintf(err, en, __VA_ARGS__); return -1; } while (0)
	if (!*v) BADA("%s", _("allow 後面沒有目標"));
	if (strchr(v, '*') || strchr(v, '?')) BADA(_("不接受萬用字元：「%s」。請逐一列出網域或 IP"), v);
	if (strchr(v, ' ') || strchr(v, '\t')) BADA(_("範圍項目格式不對：「%s」"), v);
	uint32_t ip;
	if (strchr(v, '/')) {
		NsCidr c;
		char hostpart[64];
		ns_cpy(hostpart, sizeof hostpart, v);
		*strchr(hostpart, '/') = 0;
		if (ns_ip_parse(hostpart, &ip) || ns_range_parse(v, &c)) BADA(_("看不懂的網段：「%s」"), v);
		if (c.prefix < EXT_MIN_PREFIX) BADA(_("範圍太大：「%s」。外部檢測只接受單一網域，或 /%d 以內（最多 %d 個位址）的 IP 網段；請逐一列出你被授權的機器"), v, EXT_MIN_PREFIX, 1 << (32 - EXT_MIN_PREFIX));
		e->kind = 1; e->base = c.base; e->prefix = c.prefix;
	} else if (!ns_ip_parse(v, &ip)) {
		e->kind = 1; e->base = ip; e->prefix = 32;
		if (ip == 0) BADA("%s", _("不接受 0.0.0.0"));
	} else if (valid_domain(v) || !strcmp(v, "localhost")) {
		e->kind = 0;
	} else {
		if (strchr(v, ':')) BADA(_("目前只支援 IPv4 位址與網域：「%s」"), v);
		BADA(_("看不懂的目標：「%s」（網域只能含英數、減號、點；IP 要寫成 1.2.3.4 或 1.2.3.0/29）"), v);
	}
	ns_cpy(e->name, sizeof e->name, v);
	if (e->kind == 0) lower(e->name);
	return 0;
#undef BADA
}
int ext_scope_parse(const char *text, ExtScope *s, char *err, size_t en)
{
	memset(s, 0, sizeof *s);
	uint8_t d[32];
	ns_hash(NSH_SHA256, (const uint8_t *)text, strlen(text), d);
	hexs(d, 32, s->hash);
	if (err) err[0] = 0;
	const char *p = text;
	int ln = 0;
	while (*p) {
		const char *e = strchr(p, '\n');
		size_t ll = e ? (size_t)(e - p) : strlen(p);
		char l[700];
		snprintf(l, sizeof l, "%.*s", (int)(ll < sizeof l - 1 ? ll : sizeof l - 1), p);
		p = e ? e + 1 : p + ll;
		ln++;
		char *h = strchr(l, '#');
		if (h) *h = 0;
		ns_trim(l);
		if (!l[0]) continue;
		char m[300];
#define BAD(...) do { snprintf(m, sizeof m, __VA_ARGS__); if (err) snprintf(err, en, _("第 %d 行：%s"), ln, m); return -1; } while (0)
		if (!strncmp(l, "allow", 5) && isspace((unsigned char)l[5])) {
			char *v = l + 5;
			while (isspace((unsigned char)*v)) v++;
			if (s->n >= EXT_MAXSCOPE) BAD(_("範圍項目太多（上限 %d）"), EXT_MAXSCOPE);
			char em[240];
			if (parse_allow(v, &s->e[s->n], em, sizeof em)) BAD("%s", em);
			s->n++;
			continue;
		}
		char *eq = strchr(l, '=');
		if (!eq) BAD(_("看不懂：「%s」（每行是 allow 目標，或 鍵 = 值）"), l);
		*eq = 0;
		char *k = l, *v = eq + 1;
		ns_trim(k); ns_trim(v);
		if (!strcmp(k, "customer")) ns_cpy(s->customer, sizeof s->customer, v);
		else if (!strcmp(k, "authorized_by")) ns_cpy(s->auth_by, sizeof s->auth_by, v);
		else if (!strcmp(k, "authorized_date")) { if (*v && !date_ok(v)) BAD(_("authorized_date 要寫 YYYY-MM-DD：「%s」"), v); ns_cpy(s->auth_date, sizeof s->auth_date, v); }
		else if (!strcmp(k, "valid_until")) { if (*v && !date_ok(v)) BAD(_("valid_until 要寫 YYYY-MM-DD：「%s」"), v); ns_cpy(s->valid_until, sizeof s->valid_until, v); }
		else if (!strcmp(k, "note")) ns_cpy(s->note, sizeof s->note, v);
		else if (!strcmp(k, "token")) { for (const char *q = v; *q; q++) if (!isxdigit((unsigned char)*q)) BAD("%s", _("token 只能是十六進位字元")); ns_cpy(s->token, sizeof s->token, v); }
		else if (!strcmp(k, "profile")) { if (strcmp(v, "quick") && strcmp(v, "full") && strcmp(v, "host") && strcmp(v, "custom")) BAD("%s", _("profile 只能是 quick、full、host、custom")); ns_cpy(s->profile, sizeof s->profile, v); }
		else if (!strcmp(k, "modules")) ns_cpy(s->modules, sizeof s->modules, v);
		else if (!strcmp(k, "ssh")) {
			if (s->nssh >= 8) BAD("%s", _("ssh 項目太多"));
			char host[256], user[64], key[300], port[8] = "";
			int nf = sscanf(v, "%255s %63s %299s %7s", host, user, key, port);
			if (nf < 2) BAD("%s", _("ssh 要寫：ssh = 主機 使用者 [金鑰路徑或 -] [連接埠]"));
			ExtSshEnt *x = &s->ssh[s->nssh++];
			memset(x, 0, sizeof *x);
			ns_cpy(x->host, sizeof x->host, host); lower(x->host);
			ns_cpy(x->user, sizeof x->user, user);
			if (nf >= 3 && strcmp(key, "-")) ns_cpy(x->key, sizeof x->key, key);
			x->port = nf >= 4 ? atoi(port) : 22;
			if (x->port < 1 || x->port > 65535) BAD("%s", _("ssh 連接埠不合法"));
			for (const char *q = x->user; *q; q++) if (!(isalnum((unsigned char)*q) || *q == '_' || *q == '-' || *q == '.')) BAD("%s", _("ssh 使用者名稱只能含英數、底線、減號、點"));
			if (x->host[0] == '-' || x->key[0] == '-') BAD("%s", _("ssh 主機或金鑰路徑不合法"));
		} else BAD(_("不認得的設定「%s」"), k);
#undef BAD
	}
	return 0;
}
int ext_scope_load(const char *path, ExtScope *s, char *err, size_t en)
{
	size_t n;
	char *t = ns_read_file(path, &n);
	if (!t) { memset(s, 0, sizeof *s); if (err) snprintf(err, en, _("讀不到範圍檔：%s"), path); return -1; }
	int rc = ext_scope_parse(t, s, err, en);
	free(t);
	ns_cpy(s->path, sizeof s->path, path);
	return rc;
}
int ext_scope_has_ip(const ExtScope *s, uint32_t ip)
{
	for (int i = 0; i < s->n; i++) {
		if (s->e[i].kind != 1) continue;
		int pf = s->e[i].prefix;
		if (pf < 1) continue;                                  /* /0 不存在（解析就拒絕）；保險 */
		uint32_t m = pf >= 32 ? 0xffffffffu : ~(0xffffffffu >> pf);      /* 不能寫 >> 32：未定義行為，x86 上會變成不位移 */
		if ((ip & m) == (s->e[i].base & m)) return 1;
	}
	return 0;
}
int ext_scope_has(const ExtScope *s, const char *host)
{
	if (!host || !*host) return 0;
	uint32_t ip;
	if (!ns_ip_parse(host, &ip)) return ext_scope_has_ip(s, ip);
	char h[256];
	ns_cpy(h, sizeof h, host);
	lower(h);
	size_t l = strlen(h);
	if (l && h[l - 1] == '.') h[l - 1] = 0;
	for (int i = 0; i < s->n; i++) if (s->e[i].kind == 0 && !strcmp(s->e[i].name, h)) return 1;
	return 0;
}
int ext_scope_save(const char *path, const ExtScope *s)
{
	char *b = malloc(16000);
	if (!b) return -1;
	size_t o = 0;
#define W(...) o += (size_t)snprintf(b + o, 16000 - o, __VA_ARGS__)
	W("# pomelo-netscan 外部檢測範圍檔（可手動編輯）。只有這裡明確列出的目標才會被檢測。\n");
	W("customer = %s\nauthorized_by = %s\nauthorized_date = %s\nvalid_until = %s\nnote = %s\n", s->customer, s->auth_by, s->auth_date, s->valid_until, s->note);
	W("token = %s\nprofile = %s\nmodules = %s\n", s->token, s->profile, s->modules);
	for (int i = 0; i < s->nssh; i++) W("ssh = %s %s %s %d\n", s->ssh[i].host, s->ssh[i].user, s->ssh[i].key[0] ? s->ssh[i].key : "-", s->ssh[i].port);
	for (int i = 0; i < s->n; i++) {
		if (s->e[i].kind == 1 && s->e[i].prefix < 32) { char ipb[20]; ns_ip_str(s->e[i].base, ipb); W("allow %s/%d\n", ipb, s->e[i].prefix); }
		else W("allow %s\n", s->e[i].name);
	}
#undef W
	char dir[600];
	ns_cpy(dir, sizeof dir, path);
	char *sl = strrchr(dir, '/');
	if (sl) { *sl = 0; ns_mkdir_p(dir); }
	int rc = ns_atomic_write(path, b, o);
	free(b);
	return rc;
}
int ext_auth_check(const ExtScope *s, time_t now, char *why, size_t wn)
{
	char td[16];
	today(now, td);
	if (!s->customer[0] || !s->auth_by[0] || !s->auth_date[0] || !s->valid_until[0]) {
		snprintf(why, wn, "%s", _("授權資料不完整：需要客戶名稱、授權人（或授權書編號）、授權日期、有效期限"));
		return -1;
	}
	if (!date_ok(s->auth_date) || !date_ok(s->valid_until)) { snprintf(why, wn, "%s", _("授權日期或期限格式不對（YYYY-MM-DD）")); return -1; }
	if (strcmp(s->auth_date, td) > 0) { snprintf(why, wn, _("授權日期 %s 在未來"), s->auth_date); return -1; }
	if (strcmp(s->valid_until, td) < 0) { snprintf(why, wn, _("授權已在 %s 過期：請與客戶更新授權後再檢測"), s->valid_until); return -1; }
	if (!s->n) { snprintf(why, wn, "%s", _("範圍檔沒有任何目標")); return -1; }
	return 0;
}

/* ---------------------------------------------------------------- 客戶資料夾 */
int ext_cust_valid(const char *n)
{
	if (!n || !*n || strlen(n) > 60 || n[0] == '.') return 0;
	for (const unsigned char *p = (const unsigned char *)n; *p; p++) if (*p < 32 || *p == '/' || *p == '\\' || *p == 127) return 0;
	return 1;
}
int ext_cust_dir(const char *name, char *out, size_t n)
{
	if (!ext_cust_valid(name)) return -1;
	snprintf(out, n, "%s/customers/%s", ns_data_dir(), name);
	return 0;
}
int ext_cust_scope_path(const char *name, char *out, size_t n)
{
	char d[600];
	if (ext_cust_dir(name, d, sizeof d)) return -1;
	snprintf(out, n, "%s/scope.txt", d);
	return 0;
}
int ext_cust_create(const char *name, const char *by, const char *date, const char *note, char *err, size_t en)
{
	char d[600], sp[700];
	if (ext_cust_dir(name, d, sizeof d)) { snprintf(err, en, "%s", _("客戶名稱不合法（不能含 / 或 \\，不能以點開頭，最長 60 位元組）")); return -1; }
	ns_mkdir_p(d);
	char h[700];
	snprintf(h, sizeof h, "%s/history", d);
	ns_mkdir_p(h);
	ext_cust_scope_path(name, sp, sizeof sp);
	ExtScope s;
	char e2[200];
	if (!access(sp, F_OK)) { snprintf(err, en, "%s", _("這個客戶已經存在")); return -1; }
	memset(&s, 0, sizeof s);
	ns_cpy(s.customer, sizeof s.customer, name);
	ns_cpy(s.auth_by, sizeof s.auth_by, by ? by : "");
	ns_cpy(s.auth_date, sizeof s.auth_date, date ? date : "");
	ns_cpy(s.note, sizeof s.note, note ? note : "");
	ns_cpy(s.profile, sizeof s.profile, "quick");
	ext_token_new(s.token, sizeof s.token);
	(void)e2;
	return ext_scope_save(sp, &s);
}
int ext_cust_list(char names[][64], int max)
{
	char d[600];
	snprintf(d, sizeof d, "%s/customers", ns_data_dir());
	DIR *dp = opendir(d);
	if (!dp) return 0;
	int n = 0;
	struct dirent *de;
	while ((de = readdir(dp)) && n < max) if (de->d_name[0] != '.' && ext_cust_valid(de->d_name)) ns_cpy(names[n++], 64, de->d_name);
	closedir(dp);
	for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++) if (strcmp(names[i], names[j]) > 0) { char t[64]; memcpy(t, names[i], 64); memcpy(names[i], names[j], 64); memcpy(names[j], t, 64); }
	return n;
}

/* ---------------------------------------------------------------- 目標 */
int ext_target_parse(const char *s, ExtTarget *t)
{
	memset(t, 0, sizeof *t);
	char b[300];
	ns_cpy(b, sizeof b, s);
	ns_trim(b);
	char *p = b;
	if (!strncasecmp(p, "https://", 8)) { t->scheme = 2; p += 8; }
	else if (!strncasecmp(p, "http://", 7)) { t->scheme = 1; p += 7; }
	char *sl = strpbrk(p, "/?#");
	if (sl) *sl = 0;
	char *at = strchr(p, '@');
	if (at) return -1;
	char *col = strrchr(p, ':');
	if (col) { if (strchr(p, ':') != col) return -1; *col = 0; t->port = atoi(col + 1); if (t->port < 1 || t->port > 65535) return -1; }
	lower(p);
	if (!*p || strlen(p) > 253) return -1;
	uint32_t ip;
	if (ns_ip_parse(p, &ip) && !valid_domain(p) && strcmp(p, "localhost")) return -1;
	ns_cpy(t->host, sizeof t->host, p);
	return 0;
}

/* ---------------------------------------------------------------- 執行環境 */
static void vcache_load(ExtCtx *c)
{
	char *t = c->vcache[0] ? ns_read_file(c->vcache, NULL) : NULL;
	if (!t) return;
	time_t now = ext_now(c);
	for (char *ln = strtok(t, "\n"); ln; ln = strtok(NULL, "\n")) {
		char host[256]; int m; long w;
		if (sscanf(ln, "%255[^\t]\t%d\t%ld", host, &m, &w) != 3) continue;
		if (m < EV_FILE || m > EV_SSH || now - w > c->ver_ttl || w > now + 60 || c->nver >= EXT_MAXTGT) continue;
		ns_cpy(c->ver[c->nver].host, sizeof c->ver[0].host, host);
		c->ver[c->nver].method = m; c->ver[c->nver].when = w; c->ver[c->nver].fresh = 0;
		c->nver++;
	}
	free(t);
}
static void vcache_save(ExtCtx *c)
{
	if (!c->vcache[0]) return;
	char b[EXT_MAXTGT * 300];
	size_t o = 0;
	for (int i = 0; i < c->nver; i++) o += (size_t)snprintf(b + o, sizeof b - o, "%s\t%d\t%ld\n", c->ver[i].host, c->ver[i].method, (long)c->ver[i].when);
	ns_atomic_write(c->vcache, b, o);
}
void ext_ctx_init(ExtCtx *c, const ExtScope *s, int rate, int conc, volatile int *stop)
{
	memset(c, 0, sizeof *c);
	c->scope = s;
	c->rate = CLAMP_(rate, 1, EXT_RATE_MAX);
	c->conc = CLAMP_(conc, 1, EXT_CONC_MAX);
	nl_init(&c->lim, c->rate);
	c->lim.tokens = 1;                     /* 沒有突發：從第一個請求起就是每秒 rate 個 */
	c->stop = stop;
	c->ops = ext_real_ops;
	pthread_mutex_init(&c->mu, NULL);
	c->ver_ttl = EV_TTL_DEF;
	{ const char *st = getenv("POMELO_NETSCAN_STRICT"); c->exempt_ok = !(st && *st == '1'); }      /* 環境變數只會讓規則更嚴：本機也要驗證（靶場與測試用） */
	ns_cpy(c->token, sizeof c->token, s->token);
	if (s->customer[0] && ext_cust_valid(s->customer)) { char d[600]; ext_cust_dir(s->customer, d, sizeof d); ns_mkdir_p(d); snprintf(c->vcache, sizeof c->vcache, "%s/verified.tsv", d); }
	else { char d[600]; snprintf(d, sizeof d, "%s/adhoc", ns_data_dir()); ns_mkdir_p(d); snprintf(c->vcache, sizeof c->vcache, "%s/verified.tsv", d); }
}
void ext_ctx_load_cache(ExtCtx *c) { vcache_load(c); }
void ext_ctx_free(ExtCtx *c) { pthread_mutex_destroy(&c->mu); }
void ext_authorize(ExtCtx *c, const char *how) { c->authorized = 1; ns_cpy(c->auth_how, sizeof c->auth_how, how); }
int ext_stopped(const ExtCtx *c) { return c->stop && *c->stop; }
long ext_stop_sleep(ExtCtx *c, int ms)
{
	for (int i = 0; i < ms / 20 + 1 && !ext_stopped(c); i++) usleep(20000);
	return ext_stopped(c);
}
void ext_mod_begin(ExtCtx *c, const char *mod)
{
	pthread_mutex_lock(&c->mu);
	ns_cpy(c->module, sizeof c->module, mod);
	int i;
	for (i = 0; i < c->nmod; i++) if (!strcmp(c->mod_name[i], mod)) break;
	if (i == c->nmod && c->nmod < 16) { ns_cpy(c->mod_name[c->nmod], 16, mod); c->nmod++; }
	pthread_mutex_unlock(&c->mu);
}
static void count_mod(ExtCtx *c)
{
	for (int i = 0; i < c->nmod; i++) if (!strcmp(c->mod_name[i], c->module)) c->mod_conn[i]++;
}
static int is_priv_ip_str(const char *ip) { uint32_t a; return !ns_ip_parse(ip, &a) && ns_ip_private(a); }

int ext_target_is_local(ExtCtx *c, const ExtTarget *t)
{
	uint32_t ip;
	if (!ns_ip_parse(t->host, &ip)) return ns_ip_private(ip) && ext_scope_has_ip(c->scope, ip);
	for (int i = 0; i < c->nres; i++)
		if (!strcmp(c->res[i].name, t->host)) {
			if (!c->res[i].n) return 0;
			for (int k = 0; k < c->res[i].n; k++) { if (!is_priv_ip_str(c->res[i].ips[k])) return 0; uint32_t a; ns_ip_parse(c->res[i].ips[k], &a); if (!ext_scope_has_ip(c->scope, a)) return 0; }
			return 1;
		}
	return 0;
}
int ext_verified(ExtCtx *c, const char *host, int *method)
{
	time_t now = ext_now(c);
	for (int i = 0; i < c->nver; i++)
		if (!strcmp(c->ver[i].host, host)) {
			if (now - c->ver[i].when > c->ver_ttl) return 0;      /* 快取過期：要重驗 */
			if (method) *method = c->ver[i].method;
			return 1;
		}
	return 0;
}
int ext_ver_forget(ExtCtx *c, const char *host)
{
	for (int i = 0; i < c->nver; i++) if (!strcmp(c->ver[i].host, host)) { c->ver[i] = c->ver[--c->nver]; vcache_save(c); return 1; }
	return 0;
}
static int auth_gate(ExtCtx *c, char *why, size_t wn)
{
	if (!c->authorized) { snprintf(why, wn, "%s", _("這一次執行尚未由使用者確認（沒有確認就不送任何封包）")); return -1; }
	if (ext_auth_check(c->scope, ext_now(c), why, wn)) return -1;
	if (ext_stopped(c)) { snprintf(why, wn, "%s", _("已要求停止")); return -1; }
	return 0;
}
/* 核心判斷（不消耗額度）：回傳 1＝允許；*need_verify＝1 表示目標還沒通過控制權驗證，只能送驗證本身的請求 */
static int gate_core(ExtCtx *c, const char *name, const char *ip, int *need_verify, char *why, size_t wn)
{
	*need_verify = 0;
	if (auth_gate(c, why, wn)) return 0;
	if (!ext_scope_has(c->scope, name)) { snprintf(why, wn, _("「%s」不在範圍檔內"), name); return 0; }
	uint32_t a;
	if (ns_ip_parse(ip, &a)) { snprintf(why, wn, _("位址格式不對：%s"), ip); return 0; }
	int ok = 0;
	uint32_t nip;
	if (!ns_ip_parse(name, &nip)) ok = nip == a;
	else {
		for (int i = 0; i < c->nres && !ok; i++) if (!strcmp(c->res[i].name, name)) for (int k = 0; k < c->res[i].n; k++) if (!strcmp(c->res[i].ips[k], ip)) ok = 1;
		if (!ok && ext_scope_has_ip(c->scope, a)) ok = 1;
	}
	if (!ok) { snprintf(why, wn, _("%s 不是「%s」解析出來的位址，也不在範圍內"), ip, name); return 0; }
	ExtTarget t;
	memset(&t, 0, sizeof t);
	ns_cpy(t.host, sizeof t.host, name);
	if (c->exempt_ok && ext_target_is_local(c, &t)) return 1;
	if (!ext_verified(c, name, NULL)) *need_verify = 1;
	return 1;
}
int ext_gate(ExtCtx *c, const char *name, const char *ip, char *why, size_t wn)
{
	int nv;
	int r = gate_core(c, name, ip, &nv, why, wn);
	if (r && nv) { snprintf(why, wn, "%s", _("尚未通過控制權驗證")); return 0; }
	return r;
}
int ext_target_ok(ExtCtx *c, const ExtTarget *t, char *why, size_t wn)
{
	if (auth_gate(c, why, wn)) return 0;
	if (!ext_scope_has(c->scope, t->host)) { snprintf(why, wn, _("「%s」不在範圍檔內"), t->host); return 0; }
	if (!(c->exempt_ok && ext_target_is_local(c, t)) && !ext_verified(c, t->host, NULL)) { snprintf(why, wn, "%s", _("尚未通過控制權驗證")); return 0; }
	return 1;
}
int ext_gate_level(ExtCtx *c, const char *host, int level, char *why, size_t wn)
{
	if (auth_gate(c, why, wn)) return 0;
	if (!ext_scope_has(c->scope, host)) { snprintf(why, wn, _("「%s」不在範圍檔內"), host); return 0; }
	ExtTarget t;
	memset(&t, 0, sizeof t);
	ns_cpy(t.host, sizeof t.host, host);
	int m = 0;
	if (level == EL_L0) {
		if (c->exempt_ok && ext_target_is_local(c, &t)) return 1;
		if (ext_verified(c, host, &m)) return 1;
		snprintf(why, wn, "%s", _("尚未通過控制權驗證"));
		return 0;
	}
	/* L1：不接受免驗證、不吃快取、SSH 登入單獨不算；而且這一次執行要明確確認 */
	if (!c->l1_confirmed) { snprintf(why, wn, "%s", _("主動檢測需要這一次執行的明確確認")); return 0; }
	for (int i = 0; i < c->nver; i++)
		if (!strcmp(c->ver[i].host, host) && c->ver[i].fresh && (c->ver[i].method == EV_FILE || c->ver[i].method == EV_DNS) && ext_now(c) - c->ver[i].when <= c->ver_ttl) return 1;
	snprintf(why, wn, "%s", _("主動檢測需要更高等級的驗證：這一次執行內用網站驗證檔或 DNS TXT 證明控制權（私有網段免驗證、SSH 登入、快取都不算）"));
	return 0;
}
/* 消耗一次額度：通過閘門、取速率令牌、計數。fd 的實際連線由呼叫者做。0＝允許 */
int ext_permit(ExtCtx *c, const char *name, const char *ip, char *why, size_t wn)
{
	int nv;
	pthread_mutex_lock(&c->mu);
	if (!gate_core(c, name, ip, &nv, why, wn)) { c->n_denied++; ns_cpy(c->deny_why, sizeof c->deny_why, why); pthread_mutex_unlock(&c->mu); return -1; }
	if (nv) {
		if (c->verify_budget <= 0) { snprintf(why, wn, "%s", _("尚未通過控制權驗證：在驗證通過前，只有驗證本身的請求可以送出")); c->n_denied++; ns_cpy(c->deny_why, sizeof c->deny_why, why); pthread_mutex_unlock(&c->mu); return -1; }
		c->verify_budget--; c->n_verify++;
	}
	pthread_mutex_unlock(&c->mu);
	/* 速率：睡到有令牌；睡眠中收到停止就放棄 */
	while (!nl_try(&c->lim)) {
		if (ext_stopped(c)) { snprintf(why, wn, "%s", _("已要求停止")); return -1; }
		usleep(5000);
	}
	if (ext_stopped(c)) { snprintf(why, wn, "%s", _("已要求停止")); return -1; }
	pthread_mutex_lock(&c->mu);
	c->n_conn++; count_mod(c);
	pthread_mutex_unlock(&c->mu);
	return 0;
}
int ext_resolve(ExtCtx *c, const char *name, char ips[][46], int max)
{
	char why[200];
	if (auth_gate(c, why, sizeof why) || !ext_scope_has(c->scope, name)) return 0;
	uint32_t a;
	if (!ns_ip_parse(name, &a)) { ns_cpy(ips[0], 46, name); return 1; }
	for (int i = 0; i < c->nres; i++) if (!strcmp(c->res[i].name, name)) { int n = c->res[i].n < max ? c->res[i].n : max; for (int k = 0; k < n; k++) ns_cpy(ips[k], 46, c->res[i].ips[k]); return n; }
	char tmp[8][46];
	int n = c->ops.resolve ? c->ops.resolve(name, tmp, 8, c->ops.u) : 0;
	pthread_mutex_lock(&c->mu);
	if (c->nres < EXT_MAXTGT) {
		int k = c->nres++, m = 0;
		ns_cpy(c->res[k].name, sizeof c->res[k].name, name);
		for (int i = 0; i < n && m < 8; i++) {
			/* 網域解析到私有／loopback 位址且該位址不在範圍內：丟棄（避免被 DNS 騙去連內網） */
			uint32_t x;
			if (ns_ip_parse(tmp[i], &x)) continue;
			if ((ns_ip_private(x) || x == 0) && !ext_scope_has_ip(c->scope, x)) continue;
			ns_cpy(c->res[k].ips[m++], 46, tmp[i]);
		}
		c->res[k].n = m;
	}
	pthread_mutex_unlock(&c->mu);
	for (int i = 0; i < c->nres; i++) if (!strcmp(c->res[i].name, name)) { int m = c->res[i].n < max ? c->res[i].n : max; for (int k = 0; k < m; k++) ns_cpy(ips[k], 46, c->res[i].ips[k]); return m; }
	return 0;
}
int ext_connect(ExtCtx *c, const char *name, const char *ip, int port, int ms)
{
	char why[200];
	if (port < 1 || port > 65535) return -1;
	if (ext_permit(c, name, ip, why, sizeof why)) return -1;
	return c->ops.connect ? c->ops.connect(ip, port, ms, c->ops.u) : -1;
}
/* DNS 查詢可以問的名稱：範圍內的網域本身，或它底下以底線開頭的服務記錄名稱（_dmarc、_pomelo-netscan、selector._domainkey…）；不爬子網域 */
static int dns_name_ok(const ExtCtx *c, const char *name)
{
	const ExtScope *s = c->scope;
	for (int i = 0; i < c->ndns_extra; i++) if (!strcasecmp(c->dns_extra[i], name)) return 1;
	for (const char *p = name; *p; p++) if (!(isalnum((unsigned char)*p) || *p == '-' || *p == '.' || *p == '_')) return 0;
	if (ext_scope_has(s, name)) return 1;
	const char *dot = strchr(name, '.');
	if (!dot) return 0;
	if (name[0] == '_') return ext_scope_has(s, dot + 1);                                     /* _dmarc.網域、_pomelo-netscan.網域 */
	if (!strncmp(dot + 1, "_domainkey.", 11)) return ext_scope_has(s, dot + 12);               /* selector._domainkey.網域 */
	return 0;
}
int ext_dns(ExtCtx *c, const char *name, int qtype, ExtRR *out, int max, int *rcode, int *ad)
{
	char why[200];
	if (auth_gate(c, why, sizeof why) || !dns_name_ok(c, name)) { pthread_mutex_lock(&c->mu); c->n_denied++; pthread_mutex_unlock(&c->mu); return -1; }
	int is_extra = 0;
	for (int i = 0; i < c->ndns_extra; i++) if (!strcasecmp(c->dns_extra[i], name)) is_extra = 1;
	/* 驗證前只允許 _pomelo-netscan.<網域> 的 TXT 查詢；本機（免驗證）目標不需要 */
	char root[256];
	const char *dot = strchr(name, '.');
	ns_cpy(root, sizeof root, ext_scope_has(c->scope, name) ? name : name[0] == '_' && dot ? dot + 1 : dot ? dot + 12 : name);
	ExtTarget t;
	memset(&t, 0, sizeof t);
	ns_cpy(t.host, sizeof t.host, root);
	if (!is_extra && !(c->exempt_ok && ext_target_is_local(c, &t)) && !ext_verified(c, root, NULL)) {
		pthread_mutex_lock(&c->mu);
		if (!(c->verify_budget > 0 && !strncmp(name, "_pomelo-netscan.", 16) && qtype == 16)) { c->n_denied++; pthread_mutex_unlock(&c->mu); return -1; }
		c->verify_budget--; c->n_verify++;
		pthread_mutex_unlock(&c->mu);
	}
	while (!nl_try(&c->lim)) { if (ext_stopped(c)) return -1; usleep(5000); }
	if (ext_stopped(c)) return -1;
	pthread_mutex_lock(&c->mu); c->n_dns++; pthread_mutex_unlock(&c->mu);
	int rc2 = 0, ad2 = 0;
	int n = c->ops.dns ? c->ops.dns(name, qtype, out, max, rcode ? rcode : &rc2, ad ? ad : &ad2, c->dns_server[0] ? c->dns_server : NULL, c->ops.u) : -1;
	return n;
}

/* ---------------------------------------------------------------- 控制權驗證 */
void ext_verify_instructions(const ExtScope *s, const char *host, char *out, size_t n)
{
	snprintf(out, n, _("要證明你控制「%s」，請做以下其中一項，再按「驗證」：\n\n"
	                    "A. 網站驗證檔：在網站根目錄建立檔案 /.well-known/pomelo-netscan-%s.txt，內容就是這串 token：\n   %s\n\n"
	                    "B. DNS TXT 記錄：新增 _pomelo-netscan.%s 的 TXT 記錄，值為：\n   %s\n\n"
	                    "C. SSH：用你提供的金鑰登入這台主機（確認主機指紋後）。只執行唯讀白名單指令。\n\n"
	                    "驗證本身只會送一個請求（A：一個 GET；B：一個 DNS 查詢；C：一次 SSH 登入）。通過後 24 小時內有效。"),
	         host, s->token, s->token, host, s->token);
}
static void ver_record(ExtCtx *c, const char *host, int method)
{
	pthread_mutex_lock(&c->mu);
	int i;
	for (i = 0; i < c->nver; i++) if (!strcmp(c->ver[i].host, host)) break;
	if (i == c->nver && c->nver < EXT_MAXTGT) c->nver++;
	if (i < EXT_MAXTGT) { ns_cpy(c->ver[i].host, sizeof c->ver[0].host, host); c->ver[i].method = method; c->ver[i].when = ext_now(c); c->ver[i].fresh = 1; }
	vcache_save(c);
	pthread_mutex_unlock(&c->mu);
}
int ext_ssh_verify(ExtCtx *c, const ExtTarget *t, const ExtSshEnt *e, char *why, size_t wn);
int ext_verify(ExtCtx *c, const ExtTarget *t, unsigned methods, const ExtSshEnt *ssh, char *why, size_t wn)
{
	why[0] = 0;
	if (auth_gate(c, why, wn)) return 0;
	if (!ext_scope_has(c->scope, t->host)) { snprintf(why, wn, _("「%s」不在範圍檔內"), t->host); return 0; }
	if (!c->token[0] || strlen(c->token) < 16) { snprintf(why, wn, "%s", _("範圍檔沒有驗證 token（token = …）")); return 0; }
	char ips[8][46];
	int ni = ext_resolve(c, t->host, ips, 8);
	if (ni <= 0 && ns_ip_parse(t->host, &(uint32_t){ 0 })) { snprintf(why, wn, _("「%s」解析不到可用的位址（或只解析到不在範圍內的私有位址）"), t->host); return 0; }
	if (c->exempt_ok && ext_target_is_local(c, t)) return EV_EXEMPT;       /* 私有／loopback：免驗證（不寫入快取檔） */
	if (ext_verified(c, t->host, NULL)) { int m = 0; ext_verified(c, t->host, &m); return m; }
	char fail[400] = "";
	uint32_t lit_ip;
	int is_lit = !ns_ip_parse(t->host, &lit_ip);          /* IP 字面值沒有 DNS TXT 可驗：不送 DNS 查詢 */
	if (is_lit && !(methods & ((1u << EV_FILE) | (1u << EV_SSH)))) { snprintf(why, wn, "%s", _("IP 位址不能用 DNS TXT 驗證：請用網站驗證檔或 SSH")); return 0; }
	if ((methods & (1u << EV_DNS)) && !is_lit) {
		char q[300];
		snprintf(q, sizeof q, "_pomelo-netscan.%s", t->host);
		ExtRR rr[16];
		c->verify_budget = 1;
		int n = ext_dns(c, q, 16, rr, 16, NULL, NULL);
		if (n < 0) { /* 預算被用掉或查詢失敗 */ }
		c->verify_budget = 0;
		int hit = 0;
		for (int i = 0; i < n; i++) if (rr[i].type == 16 && strstr(rr[i].data, c->token)) hit = 1;
		if (hit) { ver_record(c, t->host, EV_DNS); return EV_DNS; }
		snprintf(fail + strlen(fail), sizeof fail - strlen(fail), "%s", _("DNS TXT：沒有找到正確的 token；"));
	}
	if (methods & (1u << EV_FILE)) {
		char path[200];
		snprintf(path, sizeof path, "/.well-known/pomelo-netscan-%s.txt", c->token);
		/* 一個 GET：先試 https（443 或使用者指定的埠），連不上才改 http（80）；有回應的 GET 只有一個 */
		int at[2][2], na = 0;
		if (t->port) { at[na][0] = t->scheme == 2 || (t->scheme == 0 && (t->port == 443 || t->port == 8443)); at[na++][1] = t->port; }
		else {
			if (t->scheme != 1) { at[na][0] = 1; at[na++][1] = 443; }
			if (t->scheme != 2) { at[na][0] = 0; at[na++][1] = 80; }
		}
		int done = 0;
		for (int a = 0; a < na && !done && ni > 0; a++) {
			ExtHttp h;
			c->verify_budget = 1;
			int rc = ext_http_get(c, t->host, ips[0], at[a][1], at[a][0], t->host, path, NULL, &h);
			c->verify_budget = 0;
			if (rc == 0) {
				done = 1;
				if (h.status == 200 && strstr(h.body, c->token)) { ver_record(c, t->host, EV_FILE); return EV_FILE; }
				snprintf(fail + strlen(fail), sizeof fail - strlen(fail), _("驗證檔：伺服器回應 HTTP %d，內容沒有正確的 token；"), h.status);
			}
		}
		if (!done) snprintf(fail + strlen(fail), sizeof fail - strlen(fail), "%s", _("驗證檔：連不上網站；"));
	}
	if ((methods & (1u << EV_SSH)) && ssh) {
		char w2[300] = "";
		c->verify_budget = 2;           /* 取主機金鑰指紋一次＋登入一次 */
		int sv = ext_ssh_verify(c, t, ssh, w2, sizeof w2);
		c->verify_budget = 0;
		if (sv == 0) { ver_record(c, t->host, EV_SSH); return EV_SSH; }
		snprintf(fail + strlen(fail), sizeof fail - strlen(fail), _("SSH：%s；"), w2);
	}
	if (!fail[0]) snprintf(fail, sizeof fail, "%s", _("沒有可用的驗證方式"));
	{ size_t fl = strlen(fail); if (fl >= 3 && !strcmp(fail + fl - 3, "；")) fail[fl - 3] = 0; }
	snprintf(why, wn, "%s", fail);
	return 0;
}

/* ---------------------------------------------------------------- 發現項目 */
void er_free(ExtResult *r) { free(r->f); memset(r, 0, sizeof *r); }
ExtFinding *er_add(ExtResult *r, const char *id, int sev, const char *module, const char *endpoint, const char *title)
{
	if (r->n == r->cap) { int nc = r->cap ? r->cap * 2 : 64; ExtFinding *nf = realloc(r->f, (size_t)nc * sizeof *nf); if (!nf) return NULL; r->f = nf; r->cap = nc; }
	ExtFinding *f = &r->f[r->n++];
	memset(f, 0, sizeof *f);
	ns_cpy(f->id, sizeof f->id, id); f->sev = sev; ns_cpy(f->module, sizeof f->module, module);
	ns_cpy(f->endpoint, sizeof f->endpoint, endpoint); ns_cpy(f->title, sizeof f->title, title);
	r->counts[CLAMP_(sev, 1, 5)]++;
	return f;
}
#define VSET(fn, field) void fn(ExtFinding *f, const char *fmt, ...) { va_list ap; va_start(ap, fmt); vsnprintf(f->field, sizeof f->field, fmt, ap); va_end(ap); ns_clean(f->field); }
VSET(er_why, why)
VSET(er_how, how)
VSET(er_evid, evidence)
void er_note(ExtResult *r, const char *fmt, ...)
{
	if (r->nnote >= 24) return;
	va_list ap; va_start(ap, fmt); vsnprintf(r->notes[r->nnote++], sizeof r->notes[0], fmt, ap); va_end(ap);
}
void er_pass(ExtResult *r) { r->pass++; }
static int cmp_f(const void *a, const void *b) { const ExtFinding *x = a, *y = b; if (x->sev != y->sev) return y->sev - x->sev; int c = strcmp(x->endpoint, y->endpoint); return c ? c : strcmp(x->id, y->id); }
void er_sort(ExtResult *r) { if (r->n > 1) qsort(r->f, (size_t)r->n, sizeof *r->f, cmp_f); }
const char *ext_sev_name(int s) { return s >= 5 ? _("嚴重") : s == 4 ? _("高") : s == 3 ? _("中") : s == 2 ? _("低") : _("資訊"); }
const char *ext_sev_key(int s) { return s >= 5 ? "critical" : s == 4 ? "high" : s == 3 ? "medium" : s == 2 ? "low" : "info"; }
int ext_exit_code(const ExtResult *r) { return r->counts[ES_CRIT] || r->counts[ES_HIGH] ? 2 : r->counts[ES_MED] ? 1 : 0; }

/* ---------------------------------------------------------------- 設定 */
void ext_settings_default(ExtSettings *s)
{
	memset(s, 0, sizeof *s);
	ns_cpy(s->preset, sizeof s->preset, "quick");
	s->rate = EXT_RATE_DEF; s->conc = EXT_CONC_DEF;
	s->ver_file = s->ver_dns = 1; s->ver_ssh = 0;
	s->ver_ttl = EV_TTL_MAX;
	ns_cpy(s->fmt, sizeof s->fmt, "html");
	s->rpt_src = s->rpt_req = 1;
	ns_cpy(s->lang, sizeof s->lang, "auto");
	s->ssh_timeout = 15;
	s->audit_keep_days = 365;
}
static const char *const ext_keys[] = { "preset", "modules", "rate", "conc", "ver_file", "ver_dns", "ver_ssh", "ver_ttl", "fmt", "rpt_src", "rpt_req", "lang", "ssh_key", "ssh_known", "ssh_timeout", "audit_keep_days", NULL };
int ext_settings_check(const char *key, const char *v, char *m, size_t mn)
{
	m[0] = 0;
	long n = atol(v);
	int isnum = *v && strspn(v, "0123456789") == strlen(v);
#define NUM(lo, hi, what) do { if (!isnum || n < (lo) || n > (hi)) { snprintf(m, mn, _("%s 必須是 %d 到 %d 的整數"), what, (int)(lo), (int)(hi)); return 1; } } while (0)
	if (!strcmp(key, "preset")) { if (strcmp(v, "quick") && strcmp(v, "full") && strcmp(v, "host") && strcmp(v, "custom")) { snprintf(m, mn, "%s", _("預設組合只能是 快速、完整、含主機檢查、自訂")); return 1; } }
	else if (!strcmp(key, "modules")) { unsigned mk; char e[100]; if (*v && ext_mod_parse(v, &mk, e, sizeof e)) { snprintf(m, mn, "%s", e); return 1; } }
	else if (!strcmp(key, "rate")) { if (isnum && n > EXT_RATE_MAX) { snprintf(m, mn, _("每秒請求數不能超過硬上限 %d（保護客戶的主機）"), EXT_RATE_MAX); return 1; } NUM(1, EXT_RATE_MAX, _("每秒請求數")); }
	else if (!strcmp(key, "conc")) { if (isnum && n > EXT_CONC_MAX) { snprintf(m, mn, _("每主機並行不能超過硬上限 %d"), EXT_CONC_MAX); return 1; } NUM(1, EXT_CONC_MAX, _("每主機並行")); }
	else if (!strcmp(key, "ver_file") || !strcmp(key, "ver_dns") || !strcmp(key, "ver_ssh") || !strcmp(key, "rpt_src") || !strcmp(key, "rpt_req")) NUM(0, 1, key);
	else if (!strcmp(key, "ver_ttl")) { if (isnum && n > EV_TTL_MAX) { snprintf(m, mn, _("驗證快取最長 %d 小時，不能設成永久"), EV_TTL_MAX / 3600); return 1; } NUM(60, EV_TTL_MAX, _("驗證快取秒數")); }
	else if (!strcmp(key, "fmt")) { if (strcmp(v, "html") && strcmp(v, "json") && strcmp(v, "text")) { snprintf(m, mn, "%s", _("報告格式只能是 html、json、text")); return 1; } }
	else if (!strcmp(key, "lang")) { if (!*v || strlen(v) > 7) { snprintf(m, mn, "%s", _("語言代碼不合法")); return 1; } }
	else if (!strcmp(key, "ssh_key") || !strcmp(key, "ssh_known")) { if (*v && (v[0] != '/' && v[0] != '~')) { snprintf(m, mn, "%s", _("請用完整路徑（/ 或 ~ 開頭）")); return 1; } if (strchr(v, '\n') || v[0] == '-') { snprintf(m, mn, "%s", _("路徑不合法")); return 1; } }
	else if (!strcmp(key, "ssh_timeout")) NUM(3, 60, _("SSH 逾時秒數"));
	else if (!strcmp(key, "audit_keep_days")) {
		if (!isnum || n < 365 || n > 3650) { snprintf(m, mn, "%s", _("稽核紀錄至少保留 365 天（不能關閉），最多設 3650 天")); return 1; }
		char k[64]; snprintf(k, sizeof k, "ext.%s", key);
		int cur = ns_conf_int(k, 365);
		if (n < cur) { snprintf(m, mn, _("稽核紀錄保留天數只能延長，不能縮短（目前 %d 天）"), cur); return 1; }
	}
	else { snprintf(m, mn, _("不認得的設定：%s"), key); return 1; }
#undef NUM
	return 0;
}
static void cfg_get(const char *key, char *out, size_t n, const char *def)
{
	char k[64];
	snprintf(k, sizeof k, "ext.%s", key);
	const char *v = ns_conf_get(k, NULL);
	char m[200];
	if (v && !ext_settings_check(key, v, m, sizeof m)) ns_cpy(out, n, v); else ns_cpy(out, n, def);     /* 壞值回預設 */
}
void ext_settings_load(ExtSettings *s)
{
	ExtSettings d;
	ext_settings_default(&d);
	*s = d;
	char b[320], df[320];
#define GS(f, key) cfg_get(key, s->f, sizeof s->f, d.f)
#define GI(f, key) do { snprintf(df, sizeof df, "%d", d.f); cfg_get(key, b, sizeof b, df); s->f = atoi(b); } while (0)
	GS(preset, "preset"); GS(modules, "modules"); GI(rate, "rate"); GI(conc, "conc"); GI(ver_file, "ver_file"); GI(ver_dns, "ver_dns"); GI(ver_ssh, "ver_ssh");
	GI(ver_ttl, "ver_ttl"); GS(fmt, "fmt"); GI(rpt_src, "rpt_src"); GI(rpt_req, "rpt_req"); GS(lang, "lang"); GS(ssh_key, "ssh_key"); GS(ssh_known, "ssh_known"); GI(ssh_timeout, "ssh_timeout");
	{ char k[64] = "ext.audit_keep_days"; int v = ns_conf_int(k, 365); s->audit_keep_days = v >= 365 && v <= 3650 ? v : 365; }
#undef GS
#undef GI
	if (!s->ver_file && !s->ver_dns && !s->ver_ssh) s->ver_file = s->ver_dns = 1;
}
int ext_settings_save(const ExtSettings *s, char *msg, size_t mn)
{
	char v[8][320];
	(void)v;
	struct { const char *k; char val[320]; } kv[16];
	int n = 0;
#define PS(f, key) do { kv[n].k = key; ns_cpy(kv[n].val, sizeof kv[n].val, s->f); n++; } while (0)
#define PI(f, key) do { kv[n].k = key; snprintf(kv[n].val, sizeof kv[n].val, "%d", s->f); n++; } while (0)
	PS(preset, "preset"); PS(modules, "modules"); PI(rate, "rate"); PI(conc, "conc"); PI(ver_file, "ver_file"); PI(ver_dns, "ver_dns"); PI(ver_ssh, "ver_ssh"); PI(ver_ttl, "ver_ttl");
	PS(fmt, "fmt"); PI(rpt_src, "rpt_src"); PI(rpt_req, "rpt_req"); PS(lang, "lang"); PS(ssh_key, "ssh_key"); PS(ssh_known, "ssh_known"); PI(ssh_timeout, "ssh_timeout"); PI(audit_keep_days, "audit_keep_days");
#undef PS
#undef PI
	if (!s->ver_file && !s->ver_dns && !s->ver_ssh) { snprintf(msg, mn, "%s", _("至少要保留一種驗證方式")); return -1; }
	for (int i = 0; i < n; i++) if (ext_settings_check(kv[i].k, kv[i].val, msg, mn)) return -1;
	for (int i = 0; i < n; i++) { char k[64]; snprintf(k, sizeof k, "ext.%s", kv[i].k); ns_conf_set(k, kv[i].val); }
	(void)ext_keys;
	return 0;
}
