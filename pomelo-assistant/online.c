/* SPDX-License-Identifier: GPL-3.0-or-later */
/* online.c — 線上大腦：設定、API 金鑰、用 curl 子行程連 HTTPS（由 pomelo-assistant.c 直接 #include）
 *
 * 預設一律用本機的模型。使用者在設定裡看過說明、按了同意、填了 API 金鑰，才會把問題送到線上服務。
 *
 * 金鑰與連線的做法（重點是金鑰不外洩）：
 *   - 金鑰存在 ~/.config/pomelo/assistant-keys/<服務>（資料夾 0700、檔案 0600），不放在 settings.conf（明文設定檔）。
 *   - 連線用 curl 子行程；網址、標頭（含金鑰）、請求內容全部從 stdin 的 --config 傳入：
 *     命令列只有「curl -q -K -」，ps 看不到；請求內容也不經過磁碟。
 *   - 一律驗證憑證（不用 -k）；-q 讓 curl 不讀 ~/.curlrc（裡面可能有 insecure）；不跟隨轉址（金鑰不會被帶到別處）。
 *   - http:// 只允許本機與內網位址（Ollama、LM Studio…），其他位址一律要 https。
 *   - 錯誤訊息、日誌都不含金鑰（錯誤文字裡出現金鑰會被蓋掉）。
 */
#include <netdb.h>
#include <poll.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define ONLINE_CONSENT_VER 1   /* 同意書的版本：說明改了就要重新同意 */

typedef struct {
	char provider[12];                 /* openai、anthropic、gemini */
	char model[100], base[260], key[420];
	int stream, max_tokens, fallback;  /* 串流、單次回應 token 上限、連不上時退回本機 */
	int timeout;                       /* 逾時秒數（0＝預設；測試用 assistant.online.timeout） */
} Brain;
static Brain br;                       /* 這一次對話用的設定（在主執行緒拍下快照，背景執行緒只讀它） */
static volatile int cancel_req;        /* 使用者按了「取消」 */

static const struct { const char *id, *name, *base, *model; } provs[] = {
	{ "openai", N_("OpenAI 相容"), "https://api.openai.com/v1", "gpt-4o-mini" },
	{ "anthropic", N_("Claude（Anthropic）"), "https://api.anthropic.com/v1", "claude-sonnet-5-5" },
	{ "gemini", N_("Google Gemini"), "https://generativelanguage.googleapis.com/v1beta/openai", "gemini-2.5-flash" },
};
static const char *const claude_models[] = { "claude-sonnet-5-5", "claude-haiku-5-5", "claude-opus-5-5", "claude-fable-5-2" };

static int prov_index(const char *id)
{
	for (unsigned i = 0; id && i < LEN(provs); i++) if (!strcmp(provs[i].id, id)) return (int)i;
	return 0;
}

/* ---- 金鑰檔 ---- */

static void cfg_dir(char *out, size_t n)
{
	const char *cfg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	if (cfg && *cfg) snprintf(out, n, "%s/pomelo", cfg);
	else snprintf(out, n, "%s/.config/pomelo", home ? home : "/tmp");
}

static void key_path(const char *prov, char *out, size_t n)
{
	char d[PATH_MAX - 64];
	cfg_dir(d, sizeof d);
	snprintf(out, n, "%s/assistant-keys/%s", d, prov);
}

/* 金鑰只能是可印的 ASCII（不能有空白、引號、反斜線），不然寫進 curl 設定會出事 */
static int key_ok(const char *k)
{
	size_t l = strlen(k);
	if (l < 8 || l > 400) return 0;
	for (; *k; k++) if ((unsigned char)*k < 0x21 || (unsigned char)*k > 0x7e || *k == '"' || *k == '\\') return 0;
	return 1;
}

/* 讀金鑰；沒有或格式不對回傳 0 */
static int key_load(const char *prov, char *out, size_t n)
{
	char p[PATH_MAX];
	key_path(prov, p, sizeof p);
	out[0] = 0;
	int fd = open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) return 0;
	struct stat st;
	if (fstat(fd, &st) || (st.st_mode & 077) || st.st_uid != getuid()) { close(fd); return 0; }   /* 別人讀得到的金鑰檔不用 */
	ssize_t r = read(fd, out, n - 1);
	close(fd);
	if (r <= 0) { out[0] = 0; return 0; }
	out[r] = 0;
	while (r > 0 && isspace((unsigned char)out[r - 1])) out[--r] = 0;
	if (!key_ok(out)) { explicit_bzero(out, n); return 0; }
	return 1;
}

/* 存金鑰（空字串＝刪掉）：先寫 0600 的暫存檔再改名 */
static int key_save(const char *prov, const char *key)
{
	char p[PATH_MAX], d[PATH_MAX], tmp[PATH_MAX + 8];
	key_path(prov, p, sizeof p);
	snprintf(d, sizeof d, "%s", p);
	*strrchr(d, '/') = 0;
	if (!*key) { unlink(p); return 0; }
	if (!key_ok(key)) return -1;
	mkdirs(d);
	chmod(d, 0700);
	snprintf(tmp, sizeof tmp, "%s.new", p);
	unlink(tmp);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0) return -1;
	size_t l = strlen(key);
	int bad = write(fd, key, l) != (ssize_t)l || write(fd, "\n", 1) != 1;
	close(fd);
	if (bad || rename(tmp, p)) { unlink(tmp); return -1; }
	return 0;
}

/* ---- 設定 ---- */

static void conf_key_for(char *out, size_t n, const char *what, const char *prov)
{
	snprintf(out, n, "assistant.online.%s.%s", what, prov);
}

static const char *prov_conf(const char *what, const char *prov, const char *def)
{
	char k[64];
	conf_key_for(k, sizeof k, what, prov);
	return pm_conf_get(k, def);
}

static const char *cur_prov_id(void) { return provs[prov_index(pm_conf_get("assistant.online.provider", "openai"))].id; }

static int online_chosen(void) { return !strcmp(pm_conf_get("assistant.brain", "local"), "online"); }
static int online_consented(void) { return pm_conf_int("assistant.online.consent", 0) == ONLINE_CONSENT_VER; }

/* 網址的主機部分（host），回傳 1 = https、0 = http、-1 = 不是 http(s) */
static int url_host(const char *url, char *host, size_t n)
{
	int https = !strncasecmp(url, "https://", 8);
	if (!https && strncasecmp(url, "http://", 7)) return -1;
	const char *p = url + (https ? 8 : 7);
	size_t l = strcspn(p, "/:?#");
	if (*p == '[') {   /* IPv6：[::1]:8080 */
		const char *e = strchr(p, ']');
		if (!e) return -1;
		snprintf(host, n, "%.*s", (int)(e - p - 1), p + 1);
		return https;
	}
	const char *at = memchr(p, '@', strcspn(p, "/?#"));   /* 不接受 user@host（容易被拿來混淆） */
	if (at) return -1;
	if (!l || l >= n) return -1;
	snprintf(host, n, "%.*s", (int)l, p);
	return https;
}

static int addr_private(const struct sockaddr *sa)
{
	if (sa->sa_family == AF_INET) {
		unsigned a = ntohl(((const struct sockaddr_in *)sa)->sin_addr.s_addr);
		return (a >> 24) == 127 || (a >> 24) == 10 || (a >> 16) == 0xc0a8 || (a >> 20) == 0xac1 || (a >> 16) == 0xa9fe || (a >> 24) == 0 ||
		       (a >> 22) == 0x191;   /* 127/8 10/8 192.168/16 172.16/12 169.254/16 0/8 100.64/10 */
	}
	if (sa->sa_family == AF_INET6) {
		const unsigned char *b = ((const struct sockaddr_in6 *)sa)->sin6_addr.s6_addr;
		static const unsigned char lo[16] = { [15] = 1 }, zero[16];
		if (!memcmp(b, lo, 16) || !memcmp(b, zero, 16)) return 1;
		if ((b[0] & 0xfe) == 0xfc || (b[0] == 0xfe && (b[1] & 0xc0) == 0x80)) return 1;   /* fc00::/7、fe80::/10 */
		static const unsigned char v4m[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
		if (!memcmp(b, v4m, 12)) {
			struct sockaddr_in s4 = { .sin_family = AF_INET };
			memcpy(&s4.sin_addr, b + 12, 4);
			return addr_private((struct sockaddr *)&s4);
		}
	}
	return 0;
}

/* 主機名稱是本機或內網：解析出來的位址全部都是私有位址才算（解析不到算「不是」） */
static int host_private(const char *host)
{
	if (!strcasecmp(host, "localhost")) return 1;
	struct addrinfo hints = { .ai_socktype = SOCK_STREAM }, *res = NULL;
	if (getaddrinfo(host, NULL, &hints, &res) || !res) return 0;
	int all = 1;
	for (struct addrinfo *a = res; a; a = a->ai_next) if (!addr_private(a->ai_addr)) all = 0;
	freeaddrinfo(res);
	return all;
}

/* 這個設定下的服務網址（base 去掉結尾的 /）；沒填就用預設 */
static void brain_base(const char *prov, const char *conf_base, char *out, size_t n)
{
	snprintf(out, n, "%s", conf_base && *conf_base ? conf_base : provs[prov_index(prov)].base);
	size_t l = strlen(out);
	while (l > 8 && out[l - 1] == '/') out[--l] = 0;
}

static int allow_exec(void) { return pm_conf_int("assistant.allow_exec", 0); }   /* 「允許小幫手執行指令」（預設關閉） */

/* 金鑰可以不填：自己架的服務（Ollama、LM Studio…），網址在本機或內網的 OpenAI 相容服務 */
static int key_required(const char *prov, const char *base)
{
	char host[260];
	if (strcmp(prov, "openai")) return 1;
	return url_host(base, host, sizeof host) < 0 || !host_private(host);
}

/* 在主執行緒讀設定與金鑰，拍成快照 */
static void brain_load(Brain *b)
{
	memset(b, 0, sizeof *b);
	snprintf(b->provider, sizeof b->provider, "%s", cur_prov_id());
	int pi = prov_index(b->provider);
	snprintf(b->model, sizeof b->model, "%s", prov_conf("model", b->provider, provs[pi].model));
	brain_base(b->provider, prov_conf("base", b->provider, ""), b->base, sizeof b->base);
	key_load(b->provider, b->key, sizeof b->key);
	b->stream = pm_conf_int("assistant.online.stream", 1);
	b->max_tokens = CLAMP(pm_conf_int("assistant.online.max_tokens", 1024), 128, 8192);
	b->fallback = pm_conf_int("assistant.online.fallback", 1);
	b->timeout = CLAMP(pm_conf_int("assistant.online.timeout", 0), 0, 600);
}

/* 線上大腦現在可以用：選了線上、同意過、金鑰（需要的話）也填了 */
static int online_usable(void)
{
	if (!online_chosen() || !online_consented()) return 0;
	Brain b;
	brain_load(&b);
	int ok = b.key[0] || !key_required(b.provider, b.base);
	explicit_bzero(&b, sizeof b);
	return ok;
}

/* 可以開始對話：線上大腦設好了，或本機模型下載好了 */
static int brain_ready(void) { return online_usable() || ready(); }

/* ---- 連線（curl 子行程） ---- */

typedef struct { int status, rc; Buf raw; } HttpRes;   /* status：HTTP 狀態碼（0＝沒有收到）；rc：curl 的結束碼（-2＝被取消） */
typedef void (*DataCb)(const char *chunk, size_t n, void *ud);

/* 設定檔的字串：加引號並跳脫（curl 設定檔的格式） */
static void cfg_str(Buf *c, const char *key, const char *val)
{
	bstr(c, key);
	bstr(c, " = \"");
	for (const char *p = val; *p; p++) {
		if (*p == '"' || *p == '\\') { char e[2] = { '\\', *p }; bput(c, e, 2); }
		else if (*p == '\n') bstr(c, "\\n");
		else if (*p == '\r') bstr(c, "\\r");
		else if (*p == '\t') bstr(c, "\\t");
		else if ((unsigned char)*p < 0x20) bput(c, " ", 1);
		else bput(c, p, 1);
	}
	bstr(c, "\"\n");
}

static const char *const HTTP_MARK = "\n__PMHTTP__";

/* 送出一個請求並收回應。headers 以 NULL 結尾（含金鑰的標頭也在這裡，只走 stdin）。
 * stream：不緩衝，每收到一段就呼叫 cb。max_bytes：回應超過就中止。
 * 回傳 0 = 有跟對方講完話（看 res->status），-1 = 連線失敗（看 res->rc） */
static int curl_run(const char *method, const char *url, const char *const *headers, const char *body, int allow_http, int stream,
                    int max_time, size_t max_bytes, DataCb cb, void *ud, HttpRes *res)
{
	memset(res, 0, sizeof *res);
	res->rc = -1;
	Buf cfg = { 0 };
	bstr(&cfg, "silent\nshow-error\n");
	cfg_str(&cfg, "url", url);
	cfg_str(&cfg, "proto", allow_http ? "=https,http" : "=https");
	int has_ua = 0;
	for (int i = 0; headers && headers[i]; i++) if (!strncasecmp(headers[i], "User-Agent:", 11)) has_ua = 1;
	if (!has_ua) cfg_str(&cfg, "user-agent", "pomelo-assistant");
	cfg_str(&cfg, "request", method);
	for (int i = 0; headers && headers[i]; i++) cfg_str(&cfg, "header", headers[i]);
	if (body) cfg_str(&cfg, "data-raw", body);
	char num[64];
	snprintf(num, sizeof num, "%d", max_time);
	cfg_str(&cfg, "max-time", num);
	cfg_str(&cfg, "connect-timeout", "10");
	if (stream) bstr(&cfg, "no-buffer\n");
	cfg_str(&cfg, "write-out", "\\n__PMHTTP__%{http_code}\\n");   /* 設定檔裡的 \\n 由 curl 轉成換行 */
	int in[2], out[2];
	if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC)) { explicit_bzero(cfg.s, cfg.n); free(cfg.s); return -1; }
	pid_t pid = fork();
	if (pid == 0) {
		int nul = open("/dev/null", O_WRONLY);
		dup2(in[0], 0);
		dup2(out[1], 1);
		if (nul >= 0) dup2(nul, 2);
		/* -q 一定要放第一個：不讀 ~/.curlrc；其餘一切（網址、金鑰）都從 stdin */
		execlp("curl", "curl", "-q", "-K", "-", (char *)NULL);
		_exit(127);
	}
	close(in[0]);
	close(out[1]);
	if (pid < 0) { close(in[1]); close(out[0]); explicit_bzero(cfg.s, cfg.n); free(cfg.s); return -1; }
	/* 設定檔一次寫完（curl 一開始就整份讀進去，不會卡住） */
	for (size_t off = 0; off < cfg.n;) {
		ssize_t w = write(in[1], cfg.s + off, cfg.n - off);
		if (w <= 0) break;
		off += (size_t)w;
	}
	close(in[1]);
	explicit_bzero(cfg.s, cfg.n);
	free(cfg.s);
	int killed = 0;
	for (;;) {
		struct pollfd pf = { out[0], POLLIN, 0 };
		int pr = poll(&pf, 1, 200);
		if (cancel_req && !killed) { kill(pid, SIGTERM); killed = -2; }
		if (pr < 0 && errno != EINTR) break;
		if (pr <= 0) continue;
		char tmp[8192];
		ssize_t r = read(out[0], tmp, sizeof tmp);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) break;
		if (res->raw.n + (size_t)r > max_bytes + 64) { if (!killed) { kill(pid, SIGTERM); killed = -3; } continue; }
		bput(&res->raw, tmp, (size_t)r);
		if (cb && !killed) cb(tmp, (size_t)r, ud);
	}
	close(out[0]);
	int st = 0;
	pid_t w;
	while ((w = waitpid(pid, &st, 0)) < 0 && errno == EINTR) ;
	res->rc = killed ? killed : w == pid && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
	/* 結尾的狀態碼 */
	if (res->raw.s) {
		char *m = NULL, *q = res->raw.s;
		while ((q = strstr(q, HTTP_MARK))) { m = q; q++; }
		if (m) {
			res->status = atoi(m + strlen(HTTP_MARK));
			res->raw.n = (size_t)(m - res->raw.s);
			res->raw.s[res->raw.n] = 0;
		}
	}
	return res->rc == 0 && res->status > 0 ? 0 : -1;
}

/* 把錯誤文字裡的金鑰蓋掉（有些服務會把金鑰的一部分回在錯誤訊息裡） */
static void scrub_key(char *s, const char *key)
{
	size_t kl = strlen(key);
	if (kl < 6) return;
	for (char *p = s; (p = strstr(p, key)); ) memset(p, '*', kl);
	/* 也蓋掉金鑰的前綴（例如 sk-abc…） */
	char pre[13] = "";
	snprintf(pre, sizeof pre, "%.12s", key);
	for (char *p = s; strlen(pre) >= 10 && (p = strstr(p, pre)); ) memset(p, '*', strlen(pre));
}

/* 友善的錯誤訊息。netfail：沒連上網路、逾時這類「換本機可能就行」的情況 */
static void online_error(const HttpRes *r, const char *key, char *out, size_t n, int *netfail)
{
	if (netfail) *netfail = 0;
	if (r->rc == -2) { snprintf(out, n, "%s", _("已取消。")); return; }
	if (r->status == 0 || r->rc > 0) {
		switch (r->rc) {
		case 6: case 7: case 52: case 56: case 18: case 55:
			if (netfail) *netfail = 1;
			snprintf(out, n, "%s", _("連不上網路，或找不到服務的網址。請檢查網路，也可以到設定把大腦切回本機。"));
			return;
		case 28:
			if (netfail) *netfail = 1;
			snprintf(out, n, "%s", _("等了太久，服務沒有回應（逾時）。可以稍後再試，或到設定把大腦切回本機。"));
			return;
		case 35: case 51: case 58: case 59: case 60: case 77: case 83:
			snprintf(out, n, "%s", _("無法確認對方的身分（憑證不被信任或已過期），為了安全已經中止，沒有送出任何資料。"));
			return;
		case 1: case 3:
			snprintf(out, n, "%s", _("服務網址不正確，或不是 https 網址。請到設定檢查。"));
			return;
		case 127:
			snprintf(out, n, "%s", _("找不到 curl，請先安裝 curl。"));
			return;
		case -3:
			snprintf(out, n, "%s", _("回應太大，已經中止。"));
			return;
		default:
			if (netfail) *netfail = 1;
			snprintf(out, n, "%s", _("連線失敗了，請稍後再試，或到設定把大腦切回本機。"));
			return;
		}
	}
	int s = r->status;
	if (s == 401 || s == 403) snprintf(out, n, "%s", _("金鑰不對、已失效，或沒有使用這個模型的權限（%d）。請到小幫手設定檢查 API 金鑰。"));
	else if (s == 404) snprintf(out, n, "%s", _("找不到這個模型或服務網址（404）。請檢查模型名稱與網址。"));
	else if (s == 429) snprintf(out, n, "%s", _("額度用完了，或請求太頻繁（429）。請稍後再試，或到服務商的帳號頁面檢查額度。"));
	else if (s >= 500) snprintf(out, n, "%s", _("服務商那邊暫時出了問題（%d），請稍後再試。"));
	else snprintf(out, n, "%s", _("服務商拒絕了這個請求（%d）"));
	if (strstr(out, "%d")) {
		char t[400];
		snprintf(t, sizeof t, out, s);
		snprintf(out, n, "%s", t);
	}
	if (s == 400 || s == 413 || s == 422) {   /* 這類多半是模型名稱或內容的問題，附上服務商的說明（蓋掉金鑰、截短） */
		J *j = jparse(r->raw.s);
		J *e = jget(j, "error");
		const char *m = jstr(jget(e, "message"));
		if (!m && e && e->type == J_ARR) m = jstr(jget(jat(e, 0), "message"));
		if (m) {
			char t[240];
			snprintf(t, sizeof t, "%.200s", m);
			scrub_key(t, key);
			size_t l = strlen(out);
			snprintf(out + l, n - l, "%s%s", _("："), t);
		}
		jfree(j);
	}
}
