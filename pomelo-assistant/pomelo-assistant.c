/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-assistant — Pomelo 小幫手（本機 AI）
 *
 * 用繁體中文聊天，也能操作電腦：開啟／關閉程式、切換視窗、找檔案、在文字檔最後加字、調音量與亮度、開關 Wi-Fi、
 * 深色模式、設定提醒、開啟設定頁…。預設全部在這台電腦上執行，不會把資料傳到網路上。
 *
 * 線上大腦（選用，預設關閉，見 online.c、online-chat.c、online-ui.c、tools2.c）：使用者在設定裡看過說明、同意、填了自己的
 * API 金鑰之後，才會把「快速通道處理不了的問題」送到 OpenAI 相容服務、Claude（Anthropic）或 Google Gemini，
 * 能多做查資料、讀網頁、讀檔案、換桌布、（選用）執行指令。常用指令仍只在這台電腦上處理。
 *
 * 語言模型：llama.cpp 的 llama-server ＋ Qwen3-VL Instruct（GGUF，4 位元量化）。
 * 用說的：按麥克風（或 Super+Shift+V）說話，sherpa-onnx ＋ SenseVoice 在這台電腦上辨識（listen.c、zh.c）。
 * 第一次使用時下載（固定版本，下載後用 SHA256 檢查），放在 ~/.local/share/pomelo/assistant/。
 * 模型只在用到時載入，閒置一段時間（預設 10 分鐘）就關掉，把記憶體還給系統。
 * llama-server 只聽本機的 UNIX socket，不開網路埠。
 *
 * 用法：pomelo-assistant [問題]       開啟對話（有問題就直接問）
 *       pomelo-assistant --listen      開啟對話並開始聽（用說的）
 *       pomelo-assistant --settings    模型下載與設定
 *       pomelo-assistant --english     背單字（英文單字練習，見 english.c）
 *       pomelo-assistant --listen-test 錄音.wav…   （測試）辨識、轉繁體、校正同音字，看快速通道怎麼處理
 *       pomelo-assistant --serve       （內部用）啟動並看管 llama-server
 *       pomelo-assistant --online-test 測試線上大腦的連線（用設定裡的服務與金鑰）
 *       pomelo-assistant --kb-test [kb-eval.tsv] [-v] [--sweep] [-q 問題]   （測試）知識庫：評估檢索命中率與拒答防線，不開畫面
 *       pomelo-assistant --doc-test 工具 '{json}'   （測試）不開畫面跑文件、試算表、簡報的工具（搭配假的 HOME，見 doctools.c）
 *       pomelo-assistant --chat-test 問題…   （測試）不開畫面、一題一題問，印出對話記錄（搭配 POMELO_ASSISTANT_DRY_RUN=1）
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <pomelo-check.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <utime.h>
#include <X11/Xatom.h>
#include "robot.h"
#include "sound.h"
#include "listen.h"
#include "zh.h"
#include "english.h"

/* 工具回給使用者（與模型）的結果文字都包 _()，依介面語言翻譯。「做成了沒有」不能再從中文開頭字判斷（翻成別的語言就不準了），
 * 所以產生失敗訊息的當下（原文是下面這些開頭）就記一個旗標：tool_failed／tool_denied（每次呼叫工具前歸零）。
 * 繁體中文與沒有翻譯的語言，結果文字還是原文，舊的判斷（tool_succeeded 裡）照用。 */
static __thread int tool_failed, tool_denied;   /* 每個執行緒各一份：畫面執行緒翻譯介面字串時不會碰到小柚執行緒正在做的工具 */
static const char *ast_tr(const char *zh)
{
	static const char *const bad[] = { "找不到", "沒有", "無法", "只能", "基於安全", "請提供", "時間要在", "這台電腦不能", "網址不能",
		"查不到", "城市名稱", "內容太長", "寫入檔案時", "複製失敗", "資料夾已經存在", "已經有同名", "找到好幾個", "目前沒有", NULL };
	if (zh) {
		if (!strncmp(zh, "使用者不同意", 18)) tool_denied = tool_failed = 1;
		else for (int i = 0; bad[i]; i++) if (!strncmp(zh, bad[i], strlen(bad[i]))) { tool_failed = 1; break; }
	}
	return pm_tr(zh);
}
#undef _
#define _(s) ast_tr(s)

/* ------------------------------------------------------------------ */
/* 下載的檔案（固定版本與 SHA256）                                      */
/* ------------------------------------------------------------------ */

#define RT_DIR "llama-b11553"
static const struct { const char *url, *sha; long long size; } runtime = {
	"https://github.com/ggml-org/llama.cpp/releases/download/b11553/llama-b11553-bin-ubuntu-x64.tar.gz",
	"1fd58faf9f3740dad350fdba21b1afd4a393f9140d9ed8d68c6279820a4d25e3", 17825792,
};

typedef struct { const char *id, *name, *desc, *file, *url, *sha; long long size; int ram_gb; } Model;
static const Model models[] = {
	{ "qwen3-vl-2b", N_("輕量（Qwen3-VL 2B）"), N_("約 1.2 GB 記憶體，反應最快，適合 8 GB 以下的電腦"),
	  "Qwen3VL-2B-Instruct-Q4_K_M.gguf",
	  "https://huggingface.co/Qwen/Qwen3-VL-2B-Instruct-GGUF/resolve/main/Qwen3VL-2B-Instruct-Q4_K_M.gguf",
	  "089d75c52f4b7ffc56ba998ffc50aae89fcafc755f9e7208aacca281dca6c2ae", 1107409952LL, 0 },
	{ "qwen3-vl-4b", N_("標準（Qwen3-VL 4B）"), N_("約 2.8 GB 記憶體，理解力較好，建議 12 GB 以上的電腦"),
	  "Qwen3VL-4B-Instruct-Q4_K_M.gguf",
	  "https://huggingface.co/Qwen/Qwen3-VL-4B-Instruct-GGUF/resolve/main/Qwen3VL-4B-Instruct-Q4_K_M.gguf",
	  "66358cb18bb6b3b1b6675aa412c7a88ef01d228f481184d13668e5201c730a0a", 2497281664LL, 12 },
};

static char data_dir[PATH_MAX], sock_path[PATH_MAX], last_path[PATH_MAX];

static void init_paths(void)
{
	const char *d = getenv("XDG_DATA_HOME"), *h = getenv("HOME"), *r = getenv("XDG_RUNTIME_DIR");
	if (d && *d) snprintf(data_dir, sizeof data_dir, "%s/pomelo/assistant", d);
	else snprintf(data_dir, sizeof data_dir, "%s/.local/share/pomelo/assistant", h ? h : "/tmp");
	/* UNIX socket 路徑最多 107 個字元，太長就改放 /tmp */
	if (r && *r && strlen(r) < 80) {
		snprintf(sock_path, sizeof sock_path, "%s/pomelo-assistant.sock", r);
		snprintf(last_path, sizeof last_path, "%s/pomelo-assistant.last", r);
	} else {
		snprintf(sock_path, sizeof sock_path, "/tmp/pomelo-assistant-%d.sock", (int)getuid());
		snprintf(last_path, sizeof last_path, "/tmp/pomelo-assistant-%d.last", (int)getuid());
	}
}

static void mkdirs(const char *path)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s", path);
	for (char *c = p + 1; *c; c++) if (*c == '/') { *c = 0; mkdir(p, 0700); *c = '/'; }
	mkdir(p, 0700);
}

static const Model *cur_model(void)
{
	const char *id = pm_conf_get("assistant.model", "");
	for (unsigned i = 0; i < LEN(models); i++) if (!strcmp(models[i].id, id)) return &models[i];
	/* 沒選過：依記憶體大小 */
	long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
	double gb = (double)pages * psz / 1073741824.0;
	return gb >= 12 ? &models[1] : &models[0];
}

static void model_path(const Model *m, char *out, size_t n) { snprintf(out, n, "%s/models/%s", data_dir, m->file); }
static void server_path(char *out, size_t n) { snprintf(out, n, "%s/runtime/%s/llama-server", data_dir, RT_DIR); }

static long long file_size(const char *p)
{
	struct stat st;
	return stat(p, &st) ? -1 : (long long)st.st_size;
}

static int ready(void)
{
	char p[PATH_MAX];
	server_path(p, sizeof p);
	if (access(p, X_OK)) return 0;
	model_path(cur_model(), p, sizeof p);
	return file_size(p) == cur_model()->size;
}

/* ------------------------------------------------------------------ */
/* 小工具：執行程式（不經過 shell）、JSON                                */
/* ------------------------------------------------------------------ */

/* 執行並取得輸出（最多 n-1 位元組）；回傳結束碼 */
static int run_capture(char *const argv[], char *out, size_t n)
{
	int fds[2];
	if (pipe(fds)) return -1;
	pid_t pid = fork();
	if (pid == 0) {
		dup2(fds[1], 1);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
		close(fds[0]);
		setenv("LC_ALL", "C.UTF-8", 1);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(fds[1]);
	size_t k = 0;
	ssize_t r;
	if (out && n) {
		while (k < n - 1 && (r = read(fds[0], out + k, n - 1 - k)) > 0) k += (size_t)r;
		out[k] = 0;
	}
	char junk[512];
	while (read(fds[0], junk, sizeof junk) > 0) ;
	close(fds[0]);
	int st = 0;
	waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* 自己的執行檔路徑（叫 --serve、--confirm 用）。程式更新過的話，/proc/self/exe 會變成
 * 「/usr/bin/pomelo-assistant (deleted)」，照這個執行會失敗：小柚一直開著、中間更新了套件，
 * 模型閒置卸載之後就再也叫不起來（一直顯示「模型沒有成功啟動」）。新版就在原本的路徑上，
 * 把後面那段拿掉；還是不行就用 PATH 裡的 pomelo-assistant。 */
static const char *self_exe(char *buf, size_t n)
{
	ssize_t k = readlink("/proc/self/exe", buf, n - 1);
	if (k <= 0) return "pomelo-assistant";
	buf[k] = 0;
	size_t l = (size_t)k, sl = strlen(" (deleted)");
	if (l > sl && !strcmp(buf + l - sl, " (deleted)")) buf[l - sl] = 0;
	return access(buf, X_OK) ? "pomelo-assistant" : buf;
}

static void spawn_detached(char *const argv[])
{
	pid_t pid = fork();
	if (pid == 0) {
		if (fork() == 0) {
			setsid();
			int nul = open("/dev/null", O_RDWR);
			if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
			execvp(argv[0], argv);
			_exit(127);
		}
		_exit(0);
	}
	if (pid > 0) waitpid(pid, NULL, 0);
}

/* 可以自己長大的字串 */
typedef struct { char *s; size_t n, cap; } Buf;
static void bput(Buf *b, const char *s, size_t n)
{
	if (b->n + n + 1 > b->cap) {
		b->cap = MAX(b->cap * 2, b->n + n + 256);
		b->s = realloc(b->s, b->cap);
	}
	memcpy(b->s + b->n, s, n);
	b->n += n;
	b->s[b->n] = 0;
}
static void bstr(Buf *b, const char *s) { bput(b, s, strlen(s)); }
static void bjson(Buf *b, const char *s)   /* 加上引號並跳脫的 JSON 字串 */
{
	bput(b, "\"", 1);
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		char e[8];
		if (*p == '"' || *p == '\\') { e[0] = '\\'; e[1] = (char)*p; bput(b, e, 2); }
		else if (*p == '\n') bput(b, "\\n", 2);
		else if (*p == '\t') bput(b, "\\t", 2);
		else if (*p == '\r') bput(b, "\\r", 2);
		else if (*p < 0x20) { snprintf(e, sizeof e, "\\u%04x", *p); bput(b, e, 6); }
		else bput(b, (const char *)p, 1);
	}
	bput(b, "\"", 1);
}

/* 精簡的 JSON 解析（只用來讀 llama-server 的回應與工具參數） */
enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
typedef struct J { int type; double num; char *str, *key; struct J *child, *next; } J;

static void jfree(J *j)
{
	while (j) {
		J *n = j->next;
		jfree(j->child);
		free(j->str);
		free(j->key);
		free(j);
		j = n;
	}
}

static const char *jws(const char *p) { while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++; return p; }

/* p 開始的 4 個字元都是十六進位數字才算（字串可能在中間就結束） */
static int hex4(const char *p, unsigned *out)
{
	for (int i = 0; i < 4; i++) if (!isxdigit((unsigned char)p[i])) return 0;
	char t[5] = { p[0], p[1], p[2], p[3], 0 };
	*out = (unsigned)strtoul(t, NULL, 16);
	return 1;
}

static char *jparse_str(const char **pp)
{
	unsigned cp;
	const char *p = *pp + 1;
	Buf b = { 0 };
	bput(&b, "", 0);
	while (*p && *p != '"') {
		if (*p == '\\' && p[1]) {
			p++;
			char c = *p;
			if (c == 'n') bput(&b, "\n", 1);
			else if (c == 't') bput(&b, "\t", 1);
			else if (c == 'r') bput(&b, "\r", 1);
			else if (c == 'b' || c == 'f') ;
			else if (c == 'u' && hex4(p + 1, &cp)) {
				p += 4;
				unsigned lo;
				/* 代理對：後半要是 \uDC00～\uDFFF */
				if (cp >= 0xd800 && cp < 0xdc00 && p[1] == '\\' && p[2] == 'u' && hex4(p + 3, &lo) && lo >= 0xdc00 && lo < 0xe000) {
					cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
					p += 6;
				} else if (cp >= 0xd800 && cp < 0xe000) {
					cp = 0xfffd;   /* 落單的代理字元：換成 � */
				}
				char u[4];
				int n = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
				if (n == 1) u[0] = (char)cp;
				else if (n == 2) { u[0] = (char)(0xc0 | cp >> 6); u[1] = (char)(0x80 | (cp & 63)); }
				else if (n == 3) { u[0] = (char)(0xe0 | cp >> 12); u[1] = (char)(0x80 | (cp >> 6 & 63)); u[2] = (char)(0x80 | (cp & 63)); }
				else { u[0] = (char)(0xf0 | cp >> 18); u[1] = (char)(0x80 | (cp >> 12 & 63)); u[2] = (char)(0x80 | (cp >> 6 & 63)); u[3] = (char)(0x80 | (cp & 63)); }
				bput(&b, u, (size_t)n);
			} else bput(&b, &c, 1);
			p++;
		} else {
			bput(&b, p, 1);
			p++;
		}
	}
	*pp = *p ? p + 1 : p;
	return b.s;
}

static J *jparse_val(const char **pp, int depth)
{
	const char *p = jws(*pp);
	if (depth > 40 || !*p) return NULL;
	J *j = calloc(1, sizeof *j);
	if (*p == '{' || *p == '[') {
		int obj = *p == '{';
		j->type = obj ? J_OBJ : J_ARR;
		p = jws(p + 1);
		J **tail = &j->child;
		while (*p && *p != (obj ? '}' : ']')) {
			char *key = NULL;
			if (obj) {
				if (*p != '"') break;
				key = jparse_str(&p);
				p = jws(p);
				if (*p == ':') p++;
			}
			J *c = jparse_val(&p, depth + 1);
			if (!c) { free(key); break; }
			c->key = key;
			*tail = c;
			tail = &c->next;
			p = jws(p);
			if (*p == ',') p = jws(p + 1);
		}
		if (*p) p++;
	} else if (*p == '"') {
		j->type = J_STR;
		j->str = jparse_str(&p);
	} else if (!strncmp(p, "true", 4)) { j->type = J_BOOL; j->num = 1; p += 4; }
	else if (!strncmp(p, "false", 5)) { j->type = J_BOOL; p += 5; }
	else if (!strncmp(p, "null", 4)) { j->type = J_NULL; p += 4; }
	else {
		char *e;
		j->type = J_NUM;
		j->num = strtod(p, &e);
		if (e == p) { free(j); return NULL; }
		p = e;
	}
	*pp = p;
	return j;
}

static J *jparse(const char *s) { return s ? jparse_val(&s, 0) : NULL; }
static J *jget(J *o, const char *k)
{
	if (!o || o->type != J_OBJ) return NULL;
	for (J *c = o->child; c; c = c->next) if (c->key && !strcmp(c->key, k)) return c;
	return NULL;
}
static J *jat(J *a, int i)
{
	if (!a || a->type != J_ARR) return NULL;
	for (J *c = a->child; c; c = c->next) if (!i--) return c;
	return NULL;
}
static const char *jstr(J *j) { return j && j->type == J_STR ? j->str : NULL; }
static double jnum(J *j, double def) { return j && (j->type == J_NUM || j->type == J_BOOL) ? j->num : def; }

#include "online.c"

/* ------------------------------------------------------------------ */
/* 跟 llama-server 溝通（HTTP over UNIX socket）                        */
/* ------------------------------------------------------------------ */

static int sock_connect(void)
{
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", sock_path);
	if (connect(fd, (struct sockaddr *)&a, sizeof a)) { close(fd); return -1; }
	return fd;
}

/* 回傳 HTTP 狀態碼（失敗 -1），回應內容放在 *body（要 free）。
 * timeout_s > 0：等超過這麼多秒就放棄（回傳 -3）；cancellable：使用者按了取消（cancel_req）就放棄（回傳 -2）。
 * 兩種情況都會關掉連線，llama-server 看到連線斷了就會停止這一次的推論，不會繼續占著 CPU。 */
static int http_x(const char *method, const char *path, const char *json, char **body, int timeout_s, int cancellable)
{
	*body = NULL;
	int fd = sock_connect();
	if (fd < 0) return -1;
	Buf req = { 0 };
	char hdr[256];
	snprintf(hdr, sizeof hdr, "%s %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n", method, path);
	bstr(&req, hdr);
	if (json) {
		snprintf(hdr, sizeof hdr, "Content-Type: application/json\r\nContent-Length: %zu\r\n", strlen(json));
		bstr(&req, hdr);
	}
	bstr(&req, "\r\n");
	if (json) bstr(&req, json);
	for (size_t off = 0; off < req.n;) {
		ssize_t w = write(fd, req.s + off, req.n - off);
		if (w <= 0) { close(fd); free(req.s); return -1; }
		off += (size_t)w;
	}
	free(req.s);
	Buf resp = { 0 };
	char tmp[8192];
	ssize_t r;
	long t_start = pm_now_ms();
	for (;;) {
		struct pollfd pf = { .fd = fd, .events = POLLIN };
		int pr = poll(&pf, 1, 200);
		if (pr < 0 && errno == EINTR) continue;
		if (pr < 0) break;
		if (pr == 0) {
			if (cancellable && cancel_req) { close(fd); free(resp.s); return -2; }
			if (timeout_s > 0 && pm_now_ms() - t_start > timeout_s * 1000L) { close(fd); free(resp.s); return -3; }
			continue;
		}
		r = read(fd, tmp, sizeof tmp);
		if (r <= 0) break;
		bput(&resp, tmp, (size_t)r);
		if (cancellable && cancel_req) { close(fd); free(resp.s); return -2; }
	}
	close(fd);
	if (!resp.s) return -1;
	int code = 0;
	sscanf(resp.s, "HTTP/%*s %d", &code);
	char *b = strstr(resp.s, "\r\n\r\n");
	if (b) {
		b += 4;
		if (strcasestr(resp.s, "transfer-encoding: chunked") && strcasestr(resp.s, "transfer-encoding: chunked") < b) {
			/* 把 chunked 編碼還原 */
			Buf out = { 0 };
			bput(&out, "", 0);
			char *p = b;
			for (;;) {
				long n = strtol(p, &p, 16);
				if (n <= 0) break;
				p = strstr(p, "\r\n");
				if (!p) break;
				p += 2;
				bput(&out, p, (size_t)n);
				p += n + 2;
			}
			*body = out.s;
		} else {
			*body = strdup(b);
		}
	}
	free(resp.s);
	return code;
}

static int http(const char *method, const char *path, const char *json, char **body) { return http_x(method, path, json, body, 0, 0); }

static void touch_last(void)
{
	int fd = open(last_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd >= 0) close(fd);
}

/* 把「上次使用」設成很久以前：看管程式下一輪（15 秒內）就會關掉模型 */
static void expire_server(void)
{
	touch_last();
	struct utimbuf old = { 0, 0 };
	utime(last_path, &old);
}

/* 這一題現在在做什麼（介面顯示「小柚正在想…（已等 N 秒）」用）：載入模型、想、起草文件內容、上網查、等你按確認 */
enum { ST_THINK, ST_LOAD, ST_DRAFT, ST_WEB, ST_CONFIRM };
static volatile int ask_stage;
static volatile long ask_t0;
static volatile int ask_online;   /* 這一題用線上大腦（brain_prepare 決定） */

/* 確定模型已經載入；沒有就在背景啟動（最多等 90 秒；使用者按取消就不等了） */
static int ensure_server(char *err, size_t en)
{
	char *b = NULL;
	int code = http("GET", "/health", NULL, &b);
	free(b);
	if (code == 200) { touch_last(); return 0; }
	if (code < 0) {
		char self[PATH_MAX];
		char *argv[] = { (char *)self_exe(self, sizeof self), "--serve", NULL };
		spawn_detached(argv);
	}
	touch_last();
	for (int i = 0; i < 180; i++) {
		usleep(500000);
		if (cancel_req) { snprintf(err, en, "%s", _("已取消。")); return -1; }
		code = http("GET", "/health", NULL, &b);
		free(b);
		if (code == 200) return 0;
	}
	snprintf(err, en, "%s", _("模型沒有成功啟動，請到小幫手設定檢查。"));
	return -1;
}

static const char *tools_json;   /* 定義在後面 */
static void sys_text(char *out, size_t n);   /* 本機大腦的系統提示（依介面語言） */

/* --serve：啟動 llama-server，閒置太久就關掉 */
static int serve(void)
{
	char *b = NULL;
	if (http("GET", "/health", NULL, &b) >= 0) { free(b); return 0; }   /* 已經有一個在跑 */
	free(b);
	/* 模型還在載入、還沒開始接受連線時又被叫一次：鎖住的話就是已經有一個在啟動了 */
	char lockp[PATH_MAX + 8];
	snprintf(lockp, sizeof lockp, "%s.lock", sock_path);
	int lk = open(lockp, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lk >= 0 && flock(lk, LOCK_EX | LOCK_NB) < 0) { close(lk); return 0; }
	unlink(sock_path);
	char exe[PATH_MAX], model[PATH_MAX], libdir[PATH_MAX];
	server_path(exe, sizeof exe);
	model_path(cur_model(), model, sizeof model);
	snprintf(libdir, sizeof libdir, "%s/runtime/%s", data_dir, RT_DIR);
	char logp[PATH_MAX + 32];
	snprintf(logp, sizeof logp, "%s/server.log", data_dir);
	char threads[16] = "";
	int t = pm_conf_int("assistant.threads", 0);
	if (t > 0) snprintf(threads, sizeof threads, "%d", t);
	pid_t child = fork();
	if (child == 0) {
		setenv("LD_LIBRARY_PATH", libdir, 1);
		int lf = open(logp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (lf >= 0) { dup2(lf, 1); dup2(lf, 2); }
		/* 比較低的優先權：模型在算的時候，桌面還是順的 */
		if (nice(5) < 0) { /* 不重要 */ }
		char *argv[32] = { exe, "-m", model, "--host", sock_path, "-c", "8192", "-np", "1", "-cram", "0",
		                   "--jinja", "--no-webui", "--offline" };
		int k = 14;
		if (threads[0]) { argv[k++] = "-t"; argv[k++] = threads; }
		argv[k] = NULL;
		execv(exe, argv);
		_exit(127);
	}
	if (child < 0) return 1;
	/* 預熱：模型一載入就先把系統提示和工具說明算好放進快取，使用者打完字時就不用再等 */
	for (int i = 0; i < 180; i++) {
		usleep(500000);
		char *hb = NULL;
		int code = http("GET", "/health", NULL, &hb);
		free(hb);
		if (code == 200) {
			Buf w = { 0 };
			char sys[4096];
			sys_text(sys, sizeof sys);
			bstr(&w, "{\"messages\":[{\"role\":\"system\",\"content\":");
			bjson(&w, sys);
			bstr(&w, "},{\"role\":\"user\",\"content\":\"你好\"}],\"tools\":");
			bstr(&w, tools_json);
			bstr(&w, ",\"max_tokens\":1}");
			char *rb = NULL;
			http_x("POST", "/v1/chat/completions", w.s, &rb, 0, 0);
			free(rb);
			free(w.s);
			break;
		}
		if (waitpid(child, NULL, WNOHANG) == child) { unlink(sock_path); return 1; }
	}
	int idle_min = MAX(1, pm_conf_int("assistant.idle_minutes", 10));
	for (;;) {
		sleep(15);
		int st;
		if (waitpid(child, &st, WNOHANG) == child) break;   /* 自己結束了 */
		struct stat s;
		if (!stat(last_path, &s) && time(NULL) - s.st_mtime > idle_min * 60) {
			kill(child, SIGTERM);
			for (int i = 0; i < 20 && waitpid(child, &st, WNOHANG) != child; i++) usleep(100000);
			kill(child, SIGKILL);
			waitpid(child, &st, 0);
			break;
		}
	}
	unlink(sock_path);
	return 0;
}

/* ------------------------------------------------------------------ */
/* 工具：小幫手可以做的事（只有這些，不會執行任意指令）                  */
/* ------------------------------------------------------------------ */

static Display *tdpy;   /* 工具在背景執行緒裡用自己的 X 連線 */

static char *xprop_str(Window w, const char *name)
{
	Atom a = XInternAtom(tdpy, name, False), type;
	int fmt;
	unsigned long n = 0, extra;
	unsigned char *p = NULL;
	if (XGetWindowProperty(tdpy, w, a, 0, 1 << 16, False, AnyPropertyType, &type, &fmt, &n, &extra, &p) != Success || !p)
		return NULL;
	char *s = strndup((char *)p, n);
	XFree(p);
	return s;
}

typedef struct { Window w; char cls[64], title[256], app[128]; } WinInfo;

static int list_windows(WinInfo *out, int max, Window *active)
{
	Window root = DefaultRootWindow(tdpy);
	Atom type;
	int fmt;
	unsigned long n = 0, extra;
	unsigned char *p = NULL;
	int k = 0;
	/* X 程式的視窗，加上 pomelo-compositor 替原生 Wayland 視窗放的替身（_POMELO_WL_CLIENTS） */
	static const char *lists[] = { "_NET_CLIENT_LIST", "_POMELO_WL_CLIENTS" };
	for (unsigned l = 0; l < LEN(lists); l++) {
		p = NULL;
		Atom a = XInternAtom(tdpy, lists[l], False);
		if (XGetWindowProperty(tdpy, root, a, 0, 1024, False, XA_WINDOW, &type, &fmt, &n, &extra, &p) != Success || !p)
			continue;
		Window *ws = (Window *)p;
		for (unsigned long i = 0; i < n && k < max; i++) {
			WinInfo *x = &out[k];
			memset(x, 0, sizeof *x);
			x->w = ws[i];
			XClassHint ch;
			if (XGetClassHint(tdpy, ws[i], &ch)) {
				snprintf(x->cls, sizeof x->cls, "%s", ch.res_class ? ch.res_class : "");
				PmApp *ap = pm_app_by_class(ch.res_class, ch.res_name);
				if (ap) snprintf(x->app, sizeof x->app, "%s", ap->name);
				if (ch.res_class) XFree(ch.res_class);
				if (ch.res_name) XFree(ch.res_name);
			}
			char *t = xprop_str(ws[i], "_NET_WM_NAME");
			if (t) { snprintf(x->title, sizeof x->title, "%s", t); free(t); }
			if (!x->app[0]) snprintf(x->app, sizeof x->app, "%s", x->cls);
			k++;
		}
		XFree(p);
	}
	if (active) {
		*active = None;
		/* 焦點在原生 Wayland 視窗時 _NET_ACTIVE_WINDOW 是 None，替身放在 _POMELO_WL_ACTIVE */
		static const char *props[] = { "_NET_ACTIVE_WINDOW", "_POMELO_WL_ACTIVE" };
		for (unsigned l = 0; l < LEN(props) && !*active; l++) {
			p = NULL;
			Atom a = XInternAtom(tdpy, props[l], False);
			if (XGetWindowProperty(tdpy, root, a, 0, 1, False, XA_WINDOW, &type, &fmt, &n, &extra, &p) == Success && p) {
				if (n) *active = *(Window *)p;
				XFree(p);
			}
		}
	}
	return k;
}

static WinInfo *find_window(WinInfo *ws, int n, const char *q)
{
	for (int i = n - 1; i >= 0; i--)
		if (strcasestr(ws[i].app, q) || strcasestr(ws[i].cls, q) || strcasestr(ws[i].title, q)) return &ws[i];
	/* 模型有時會寫成「Firefox「YouTube」」：反過來看視窗的程式名或標題在不在裡面 */
	for (int i = n - 1; i >= 0; i--)
		if ((ws[i].app[0] && strcasestr(q, ws[i].app)) || (ws[i].title[0] && strcasestr(q, ws[i].title))) return &ws[i];
	return NULL;
}

/* 文字編輯器開著的檔案（pomelo-edit 視窗上的 _POMELO_EDIT_DOCS）；新開的視窗排前面 */
typedef struct { char path[PATH_MAX]; int active, modified, win_active; } EdDoc;
static __thread int q_live;   /* 在回答問題的執行緒裡（可以用 tdpy）；主執行緒只是先判斷會不會走快速通道 */

static int editor_docs(EdDoc *out, int max)
{
	if (!tdpy || !q_live) return 0;
	WinInfo ws[64];
	Window act;
	int n = list_windows(ws, 64, &act), k = 0;
	/* 原生 Wayland 的文字編輯器沒有視窗屬性可放，開著的檔案寫在 $XDG_RUNTIME_DIR/pomelo-edit-docs.<PID>（行程還活著才算） */
	char *wl_docs = NULL;
	const char *rt = getenv("XDG_RUNTIME_DIR");
	DIR *rd = rt ? opendir(rt) : NULL;
	for (struct dirent *de; rd && (de = readdir(rd)); ) {
		int pid = 0;
		if (sscanf(de->d_name, "pomelo-edit-docs.%d", &pid) != 1 || pid <= 1 || kill(pid, 0)) continue;
		char fp[PATH_MAX];
		snprintf(fp, sizeof fp, "%s/%s", rt, de->d_name);
		FILE *f = fopen(fp, "r");
		if (!f) continue;
		char buf[16384];
		size_t got = fread(buf, 1, sizeof buf - 1, f);
		fclose(f);
		buf[got] = 0;
		size_t old = wl_docs ? strlen(wl_docs) : 0;
		wl_docs = realloc(wl_docs, old + got + 1);
		memcpy(wl_docs + old, buf, got + 1);
	}
	if (rd) closedir(rd);
	for (int i = n - 1; i >= 0 && k < max; i--) {
		if (strcasecmp(ws[i].cls, "Pomelo-edit")) continue;
		char *v = xprop_str(ws[i].w, "_POMELO_EDIT_DOCS"), *save = NULL;
		if (!v && wl_docs) { v = strdup(wl_docs); free(wl_docs); wl_docs = NULL; }   /* 原生視窗：檔案清單在檔案裡 */
		if (!v) continue;
		for (char *l = strtok_r(v, "\n", &save); l && k < max; l = strtok_r(NULL, "\n", &save)) {
			char *tab = strchr(l, '\t');
			if (!tab || tab[1] != '/') continue;
			*tab = 0;
			EdDoc *d = &out[k++];
			snprintf(d->path, sizeof d->path, "%s", tab + 1);
			d->active = strchr(l, 'a') != NULL;
			d->modified = strchr(l, 'm') != NULL;
			d->win_active = ws[i].w == act;
		}
		free(v);
	}
	free(wl_docs);
	return k;
}

static void client_msg(Window w, const char *type, long d0)
{
	XEvent e = { .xclient = { .type = ClientMessage, .window = w, .format = 32,
	                          .message_type = XInternAtom(tdpy, type, False) } };
	e.xclient.data.l[0] = d0;
	e.xclient.data.l[1] = CurrentTime;
	XSendEvent(tdpy, DefaultRootWindow(tdpy), False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
	XFlush(tdpy);
}

static PmApp *find_app(const char *q)
{
	int n, best = 0;
	PmApp *v = pm_apps(&n), *hit = NULL;
	for (int i = 0; i < n; i++) {
		if (v[i].hidden) continue;
		int s = pm_app_match(&v[i], q);
		if (v[i].name_en && !strcasecmp(v[i].name_en, q)) s += 100;
		if (!strcasecmp(v[i].name, q)) s += 100;
		if (s > best) { best = s; hit = &v[i]; }
	}
	return hit;
}

static void human_bytes(char *out, size_t n, double b) { pm_human_size(out, n, b); }

/* cluster_status：容器叢集的狀況（呼叫 pomelo-cluster status：節點、Pod、告警、憑證；寫好的程式在看，小柚只轉述） */
static char *tool_cluster_status(void)
{
	if (!pm_have("pomelo-cluster")) return strdup(_("沒有安裝「容器叢集」（pomelo-cluster）"));
	char *o = pm_run("pomelo-cluster status 2>&1");
	if (!o || !*o) { free(o); return strdup(_("沒有取得叢集狀況")); }
	if (strlen(o) > 1600) strcpy(o + 1590, "…");
	return o;
}

/* deploy_app：打開某個應用的部署畫面（名稱、網址、密碼在畫面上改；小柚不自己部署） */
static char *tool_deploy_app(const char *app)
{
	static const char *const ok[] = { "wordpress", "gitea", "minio", "nextcloud", "nginx", "uptime-kuma", NULL };
	if (!app) return strdup(_("請說要部署哪一個應用（WordPress、Gitea、MinIO、Nextcloud、Nginx、Uptime Kuma）"));
	if (!pm_have("pomelo-cluster")) return strdup(_("沒有安裝「容器叢集」（pomelo-cluster）"));
	for (int i = 0; ok[i]; i++)
		if (!strcmp(app, ok[i])) {
			char cmd[120];
			snprintf(cmd, sizeof cmd, "pomelo-cluster --app %s", ok[i]);
			pm_spawn(cmd);
			return strdup(_("已打開部署畫面，在畫面上確認名稱、網址與密碼後按「部署」"));
		}
	return strdup(_("型錄裡沒有這個應用（有 WordPress、Gitea、MinIO、Nextcloud、Nginx、Uptime Kuma）"));
}

/* diagnose_slowness／host_history：主機醫生（pomelo-doctor，唯讀）。小幫手不自己下診斷指令，只呼叫它的簡短輸出
 * （--brief：只有數字與行程名稱，沒有行程編號、命令列與路徑；線上大腦時傳出去的也只有這些）。 */
static char *doctor_run(const char *cmd)
{
	if (!pm_have("pomelo-doctor")) return strdup(_("找不到主機醫生（pomelo-doctor），請先安裝"));
	char *o = pm_run(cmd);
	if (!o || !*o) { free(o); return strdup(_("主機醫生沒有回傳結果")); }
	return o;
}

static char *tool_diagnose_slowness(const char *boot)
{
	int b = boot && (!strcmp(boot, "1") || !strcmp(boot, "true") || !strcmp(boot, "yes"));
	char *o = doctor_run(b ? "pomelo-doctor --diagnose --boot --brief 2>/dev/null" : "pomelo-doctor --diagnose --brief 2>/dev/null");
	/* 診斷只是看，要我動手處理就接上 host_doctor（先確認再做） */
	char *r = malloc(strlen(o) + 200);
	sprintf(r, "%s\n（要我幫你處理的話，請說「修正電腦變慢」，我會列出能做的方案，經過你確認才會動手。）", o);
	free(o);
	return r;
}

static char *tool_host_history(const char *what)
{
	(void)what;   /* disk、month 都是同一份摘要（體檢分數、磁碟預測、記憶體、開機耗時、異常天數） */
	return doctor_run("pomelo-doctor --history 30 --brief 2>/dev/null");
}

/* intrusion_check：入侵檢查與登入紀錄（主機醫生，唯讀；整合時加 timeout 120：日誌很大的主機上 --logs 可能跑超過五分鐘）。小幫手只呼叫它的 --brief 輸出（結論、各嚴重度數量、前幾項的標題；
 * 不含證據與路徑），而且一律附「本機檢查無法排除高明的入侵」的誠實說明——不會說「確定沒有被入侵」。 */
static char *tool_intrusion_check(const char *what)
{
	if (what && !strcmp(what, "miners")) return doctor_run("timeout 120 pomelo-doctor --intrusion --only miner --brief --no-save 2>/dev/null");
	if (what && (!strcmp(what, "logins") || !strcmp(what, "ssh"))) return doctor_run("timeout 120 pomelo-doctor --logs --security --brief --since 7d 2>/dev/null");
	return doctor_run("timeout 120 pomelo-doctor --intrusion --brief --no-save 2>/dev/null");
}

/* health_check：電腦健康檢查（libpomelo 的檢查程式碼，見 pomelo-check.h；小柚不自己下指令）。
 * 結果整理成文字：每一類先講結論，再列出有問題、要注意的項目和建議；只查一類時也列出提醒。
 * 需要管理員密碼的帳號檢查不在這裡跑（到系統設定的健康檢查按）。 */
static char *tool_health_check(const char *cat)
{
	int cats[PM_CHK_NCAT], nc = 0;
	if (!cat || !*cat || !strcmp(cat, "all")) for (int k = 0; k < PM_CHK_NCAT; k++) cats[nc++] = k;
	else {
		int k = pm_check_cat_from_id(cat);
		if (k < 0) return strdup(_("不認得的檢查類別（可以用 all、network、security、updates、stability、services、performance、hardware、battery）"));
		cats[nc++] = k;
	}
	/* 健康檢查已併入主機醫生：有安裝就請它跑（八類都跑時會一併記進它的歷史，結果文字格式跟下面一樣）。類別名稱上面已經驗證過 */
	if (pm_have("pomelo-doctor")) {
		char cmd[160];
		snprintf(cmd, sizeof cmd, "pomelo-doctor --check %s --assistant 2>/dev/null", nc == 1 ? pm_check_cat_id(cats[0]) : "all");
		char *o = pm_run(cmd);
		if (o && *o) return o;
		free(o);
	}
	PmReport rep[PM_CHK_NCAT];
	int bad = 0, warn = 0;
	for (int i = 0; i < nc; i++) {
		pm_check_run(cats[i], &rep[i], 0);
		bad += pm_report_count(&rep[i], PM_CHK_BAD);
		warn += pm_report_count(&rep[i], PM_CHK_WARN);
	}
	Buf b = { 0 };
	char line[600];
	/* 第一句：結論 */
	const char *what = nc == 1 ? pm_check_cat_name(cats[0]) : _("電腦健康");
	if (bad && warn) snprintf(line, sizeof line, _("%s檢查完成：%d 個需要處理、%d 個建議注意。\n"), what, bad, warn);
	else if (bad) snprintf(line, sizeof line, _("%s檢查完成：%d 個需要處理。\n"), what, bad);
	else if (warn) snprintf(line, sizeof line, _("%s檢查完成：%d 個地方建議注意。\n"), what, warn);
	else snprintf(line, sizeof line, _("%s檢查完成：沒有發現問題。\n"), what);
	bstr(&b, line);
	/* 分段：需要處理、建議注意；只查一類時也列出提醒 */
	static const char *const heads[] = { NULL, N_("【提醒】"), N_("【建議注意】"), N_("【需要處理】") };
	for (int lv = PM_CHK_BAD; lv >= (nc == 1 ? PM_CHK_INFO : PM_CHK_WARN); lv--) {
		int any = 0;
		for (int i = 0; i < nc; i++) any |= pm_report_count(&rep[i], lv) > 0;
		if (!any) continue;
		bstr(&b, "\n");
		bstr(&b, _(heads[lv]));
		bstr(&b, "\n");
		for (int i = 0; i < nc; i++)
			for (int j = 0; j < rep[i].n; j++) {
				const PmCheck *c = &rep[i].c[j];
				if (c->level != lv) continue;
				if (nc > 1) snprintf(line, sizeof line, "・%s：%s\n", pm_check_cat_name(rep[i].cat), c->title);
				else snprintf(line, sizeof line, "・%s\n", c->title);
				bstr(&b, line);
				if (c->advice[0] && lv >= PM_CHK_WARN) {
					/* 建議只取第一行，聊天泡泡裡不要太長 */
					snprintf(line, sizeof line, _("　建議：%.*s\n"), (int)strcspn(c->advice, "\n"), c->advice);
					bstr(&b, line);
				}
			}
	}
	for (int i = 0; i < nc; i++) pm_report_free(&rep[i]);
	if (bad || warn) bstr(&b, nc == 1 ? _("\n完整的報告與修正按鈕在「系統設定」→「健康檢查」；也可以跟我說「打開健康檢查」。")
	                                 : _("\n只列出需要處理與建議注意的項目；完整的報告與修正按鈕在「系統設定」→「健康檢查」。"));
	return b.s ? b.s : strdup("");
}

static char *tool_system_status(void)
{
	char a[32], b[32], out[1024];
	size_t k = 0;
	struct statvfs vs;
	if (!statvfs("/", &vs)) {
		human_bytes(a, sizeof a, (double)vs.f_bavail * vs.f_frsize);
		human_bytes(b, sizeof b, (double)vs.f_blocks * vs.f_frsize);
		k += snprintf(out + k, sizeof out - k, _("系統磁碟剩 %s（共 %s）。"), a, b);
	}
	const char *home = getenv("HOME");
	struct stat s1, s2;
	if (home && !stat("/", &s1) && !stat(home, &s2) && s1.st_dev != s2.st_dev && !statvfs(home, &vs)) {
		human_bytes(a, sizeof a, (double)vs.f_bavail * vs.f_frsize);
		k += snprintf(out + k, sizeof out - k, _("家目錄磁碟剩 %s。"), a);
	}
	FILE *f = fopen("/proc/meminfo", "r");
	long total = 0, avail = 0;
	char line[256];
	while (f && fgets(line, sizeof line, f)) {
		sscanf(line, "MemTotal: %ld kB", &total);
		sscanf(line, "MemAvailable: %ld kB", &avail);
	}
	if (f) fclose(f);
	if (total) k += snprintf(out + k, sizeof out - k, _("記憶體已用 %.1f GB／共 %.1f GB。"), (total - avail) / 1048576.0, total / 1048576.0);
	for (int i = 0; i < 4; i++) {
		char p[96], cap[16] = "", stat_[32] = "";
		snprintf(p, sizeof p, "/sys/class/power_supply/BAT%d/capacity", i);
		f = fopen(p, "r");
		if (!f) continue;
		if (fgets(cap, sizeof cap, f)) cap[strcspn(cap, "\n")] = 0;
		fclose(f);
		snprintf(p, sizeof p, "/sys/class/power_supply/BAT%d/status", i);
		f = fopen(p, "r");
		if (f) { if (fgets(stat_, sizeof stat_, f)) stat_[strcspn(stat_, "\n")] = 0; fclose(f); }
		k += snprintf(out + k, sizeof out - k, _("電池 %s%%%s。"), cap, !strcmp(stat_, "Charging") ? "（充電中）" : "");
		break;
	}
	double l1 = 0;
	f = fopen("/proc/loadavg", "r");
	if (f) { if (fscanf(f, "%lf", &l1) != 1) l1 = 0; fclose(f); }
	k += snprintf(out + k, sizeof out - k, _("CPU 平均負載 %.2f（%ld 核心）。"), l1, sysconf(_SC_NPROCESSORS_ONLN));
	return strdup(out);
}

/* 搜尋結果排序：檔名完全相同的優先，再來是路徑比較淺的 */
static const char *sort_q;
static int cmp_path(const void *x, const void *y)
{
	const char *a = *(const char *const *)x, *b = *(const char *const *)y;
	const char *ba = strrchr(a, '/') ? strrchr(a, '/') + 1 : a, *bb = strrchr(b, '/') ? strrchr(b, '/') + 1 : b;
	int ea = !strcasecmp(ba, sort_q), eb = !strcasecmp(bb, sort_q);
	if (ea != eb) return eb - ea;
	int da = 0, db = 0;
	for (const char *c = a; *c; c++) da += *c == '/';
	for (const char *c = b; *c; c++) db += *c == '/';
	return da != db ? da - db : strcmp(a, b);
}

static char *tool_search_files(const char *q)
{
	const char *home = getenv("HOME");
	if (!q || !*q || !home) return strdup(_("請提供要找的檔名"));
	static char out[65536];
	if (pm_have("plocate") || pm_have("locate")) {
		char *argv[] = { pm_have("plocate") ? "plocate" : "locate", "-i", "-b", "-l", "500", "--", (char *)q, NULL };
		run_capture(argv, out, sizeof out);
	} else {
		/* 沒有 plocate：用 find，跳過隱藏資料夾（不是只過濾輸出，是不走進去，快很多） */
		char pat[300];
		snprintf(pat, sizeof pat, "*%s*", q);
		char *argv[] = { "timeout", "8", "find", (char *)home, "-maxdepth", "7", "(", "-name", ".*", "-prune", ")", "-o",
		                 "-iname", pat, "-print", NULL };
		run_capture(argv, out, sizeof out);
	}
	char *paths[500];
	int n = 0;
	size_t hl = strlen(home);
	char *save = NULL;
	for (char *l = strtok_r(out, "\n", &save); l && n < 500; l = strtok_r(NULL, "\n", &save)) {
		if (strncmp(l, home, hl) || strstr(l + hl, "/.") || access(l, F_OK)) continue;
		paths[n++] = l;
	}
	if (!n) {
		char m[200];
		snprintf(m, sizeof m, _("家目錄裡找不到檔名包含「%s」的檔案"), q);
		return strdup(m);
	}
	sort_q = q;
	qsort(paths, n, sizeof *paths, cmp_path);
	Buf r = { 0 };
	for (int i = 0; i < n && i < 10; i++) { bstr(&r, paths[i]); bstr(&r, "\n"); }
	if (n > 10) {
		char m[64];
		snprintf(m, sizeof m, _("（還有 %d 個，只列前 10 個）"), n - 10);
		bstr(&r, m);
	}
	return r.s;
}

static char last_opened[PATH_MAX];   /* 小柚最近開過的檔案（「在這個檔案最後加上…」用） */

static char *tool_open_file(const char *path)
{
	const char *home = getenv("HOME");
	char real[PATH_MAX];
	if (!path || !realpath(path, real)) return strdup(_("找不到這個檔案"));
	size_t hl = home ? strlen(home) : 0;
	/* 只開家目錄與外接裝置裡的東西 */
	if (!(home && !strncmp(real, home, hl) && (real[hl] == '/' || !real[hl])) && strncmp(real, "/media/", 7))
		return strdup(_("基於安全，只能開啟家目錄或外接裝置裡的檔案"));
	struct stat st;
	int dir = !stat(real, &st) && S_ISDIR(st.st_mode);
	char *argv[] = { dir ? "pomelo-files" : "pomelo-open", real, NULL };
	if (dir && !pm_have("pomelo-files")) argv[0] = "pomelo-open";
	spawn_detached(argv);
	if (!dir) snprintf(last_opened, sizeof last_opened, "%s", real);
	char m[PATH_MAX + 32];
	snprintf(m, sizeof m, _("已開啟 %s"), real);
	return strdup(m);
}

/* 開設定頁的資料表（單一來源：open_settings 工具說明的 enum 與下面的比對都從這份產生，不會不同步）。
 * 每一項是「頁面代號、指令」；指令都是各程式自己的 --page／--settings 等選項（以各程式的 --help 與原始碼為準）。
 * 第一項 general 寫在工具說明與表裡，其餘用這個巨集。 */
#define SETTINGS_PAGES(X) \
	X(about, "pomelo-system --page about") X(health_check, "pomelo-system --page health") X(virus_scan, "pomelo-system --page virus") \
	X(package_list, "pomelo-system --page sbom") X(software_update, "pomelo-system --page update") X(storage, "pomelo-system --page storage") \
	X(date_time, "pomelo-system --page datetime") X(devices, "pomelo-system --page devices") X(power, "pomelo-system --page power") \
	X(spotlight, "pomelo-system --page spotlight") X(notifications, "pomelo-system --page notifications") X(keyboard, "pomelo-system --page keyboard") \
	X(mouse, "pomelo-system --page mouse") X(screen_time, "pomelo-system --page screentime") X(users, "pomelo-system --page users") \
	X(printers, "pomelo-system --page printers") X(camera, "pomelo-system --page camera") X(login_screen, "pomelo-system --page login") \
	X(app_menu, "pomelo-system --page apps") X(appearance, "pomelo-theme --page appearance") X(wallpaper, "pomelo-theme --page wallpaper") \
	X(dock, "pomelo-theme --page dock") X(menu_bar, "pomelo-theme --page menubar") X(workspace, "pomelo-theme --page workspace") \
	X(display, "pomelo-display") X(sound, "pomelo-sound") X(network, "pomelo-network") X(bluetooth, "pomelo-bluetooth") \
	X(language, "pomelo-language") X(activity_monitor, "pomelo-monitor") X(control_center, "pomelo-control-center") \
	X(assistant_settings, "pomelo-assistant --settings") X(keyring, "pomelo-keyring") X(screensaver_settings, "pomelo-screensaver --settings") \
	X(calendar, "pomelo-calendar") X(packets, "pomelo-packets") X(backup_setup, "pomelo-backup --setup") X(network_diagnose, "pomelo-network --diagnose") X(software_updates, "pomelo-software --updates") \
	X(storage_devices, "pomelo-storage --devices") X(storage_cleanup, "pomelo-storage --cleanup") X(storage_analyze, "pomelo-storage --analyze") \
	X(doctor, "pomelo-doctor --page overview") X(doctor_check, "pomelo-doctor --page check") X(doctor_trend, "pomelo-doctor --page trend") \
	X(doctor_diagnose, "pomelo-doctor --page diagnose") X(doctor_security, "pomelo-doctor --page security") X(doctor_virus, "pomelo-doctor --page virus") \
	X(doctor_sbom, "pomelo-doctor --page sbom") X(doctor_settings, "pomelo-doctor --page settings") X(doctor_intrusion, "pomelo-doctor --page intrusion") \
	X(doctor_logs, "pomelo-doctor --page logs") X(doctor_respond, "pomelo-doctor --page respond") X(doctor_hardening, "pomelo-doctor --page hardening") \
	X(vpn, "pomelo-vpn") X(vpn_openvpn, "pomelo-vpn --page openvpn") X(vpn_tailscale, "pomelo-vpn --page tailscale") \
	X(vpn_install, "pomelo-vpn --page install") X(vpn_settings, "pomelo-vpn --page settings") \
	X(backup, "pomelo-backup") X(backup_restore, "pomelo-backup --page restore") X(backup_log, "pomelo-backup --page log") X(backup_settings, "pomelo-backup --page settings") \
	X(firewall, "pomelo-firewall") X(firewall_rules, "pomelo-firewall --page rules") X(firewall_protect, "pomelo-firewall --page protect") \
	X(firewall_lists, "pomelo-firewall --page lists") X(firewall_log, "pomelo-firewall --page log") X(firewall_backup, "pomelo-firewall --page backup") \
	X(firewall_settings, "pomelo-firewall --page settings") \
	X(cluster, "pomelo-cluster") X(cluster_apps, "pomelo-cluster --page apps") X(cluster_overview, "pomelo-cluster --page overview") \
	X(cluster_nodes, "pomelo-cluster --page nodes") X(cluster_pods, "pomelo-cluster --page pods") X(cluster_dash, "pomelo-cluster --page dash") \
	X(cluster_work, "pomelo-cluster --page work") X(cluster_svc, "pomelo-cluster --page svc") X(cluster_storage, "pomelo-cluster --page storage") \
	X(cluster_ops, "pomelo-cluster --page ops") X(cluster_access, "pomelo-cluster --page access") X(cluster_gitops, "pomelo-cluster --page gitops")
#define SP_ROW(p, c) { #p, c },
#define SP_ENUM(p, c) ",\"" #p "\""
static const struct { const char *page, *cmd; } settings_pages[] = {
	{ "general", "pomelo-system --page general" },
	SETTINGS_PAGES(SP_ROW)
};

static char *tool_open_settings(const char *page)
{
	for (unsigned i = 0; i < LEN(settings_pages); i++)
		if (page && !strcmp(page, settings_pages[i].page)) {
			pm_spawn(settings_pages[i].cmd);
			return strdup(_("已開啟設定"));
		}
	pm_spawn("pomelo-system");
	return strdup(_("已開啟系統設定首頁"));
}


/* ---- 開網址、建立資料夾與檔案 ---------------------------------------- */

/* 路徑解析：「~/」或相對路徑都從家目錄算起；不准有 ..，也不准碰隱藏檔（.ssh、.bashrc…）。
 * 只能寫在家目錄與外接裝置（/media）裡。 */
static int safe_path(const char *in, char *out, size_t n)
{
	const char *home = getenv("HOME");
	if (!in || !*in || !home || strlen(in) > 900) return 0;
	if (in[0] == '~' && in[1] == '/') in += 2;
	if (in[0] == '/') snprintf(out, n, "%s", in);
	else snprintf(out, n, "%s/%s", home, in);
	size_t hl = strlen(home);
	if (strncmp(out, home, hl) || (out[hl] != '/' && out[hl])) {
		if (strncmp(out, "/media/", 7)) return 0;
	}
	for (const char *c = out; *c; c++) if ((unsigned char)*c < 32) return 0;
	/* 隱藏檔、.. 一律不行（只看家目錄或 /media 之後的部分） */
	for (const char *c = out + (!strncmp(out, home, hl) && (out[hl] == '/' || !out[hl]) ? hl : 6); *c; c++)
		if (*c == '/' && c[1] == '.') return 0;
	size_t l = strlen(out);
	while (l > 1 && out[l - 1] == '/') out[--l] = 0;
	return 1;
}

/* 某個已存在的資料夾真的在允許的範圍內（防止用捷徑跑到別的地方） */
static int dir_allowed(const char *dir)
{
	const char *home = getenv("HOME");
	char real[PATH_MAX];
	if (!home || !realpath(dir, real)) return 0;
	size_t hl = strlen(home);
	if (!strncmp(real, home, hl) && (real[hl] == '/' || !real[hl])) return 1;
	return !strncmp(real, "/media/", 7);
}

/* 一層一層建資料夾；回傳 0 成功 */
static int make_dirs_safe(const char *path)
{
	char tmp[PATH_MAX];
	snprintf(tmp, sizeof tmp, "%s", path);
	for (char *c = tmp + 1; ; c++) {
		if (*c != '/' && *c) continue;
		char save = *c;
		*c = 0;
		struct stat st;
		if (stat(tmp, &st)) {
			char parent[PATH_MAX];
			snprintf(parent, sizeof parent, "%s", tmp);
			char *sl = strrchr(parent, '/');
			if (sl) *(sl == parent ? sl + 1 : sl) = 0;
			if (!dir_allowed(parent) || mkdir(tmp, 0755)) return -1;
		} else if (!S_ISDIR(st.st_mode)) return -1;
		*c = save;
		if (!save) break;
	}
	return dir_allowed(path) ? 0 : -1;
}

static char *tool_open_url(const char *url)
{
	char full[1100];
	if (!url || !*url || strlen(url) > 1000) return strdup(_("請提供網址"));
	/* 沒寫 http(s):// 就補 https://；其他通訊協定（file:、javascript:…）一律不開 */
	if (!strncasecmp(url, "http://", 7) || !strncasecmp(url, "https://", 8)) snprintf(full, sizeof full, "%s", url);
	else if (strstr(url, "://") || !strncasecmp(url, "javascript:", 11) || !strncasecmp(url, "file:", 5) || !strchr(url, '.'))
		return strdup(_("只能開啟 http 或 https 網址"));
	else snprintf(full, sizeof full, "https://%s", url);
	for (const unsigned char *c = (const unsigned char *)full; *c; c++)
		if (*c <= 32 || *c == 127) return strdup(_("網址不能有空白或控制字元"));
	char *a[] = { "pomelo-open", full, NULL };
	spawn_detached(a);
	char m[1200];
	snprintf(m, sizeof m, _("已在瀏覽器開啟 %s"), full);
	return strdup(m);
}

static char *tool_create_folder(const char *path)
{
	char p[PATH_MAX], m[PATH_MAX + 64];
	if (!safe_path(path, p, sizeof p)) return strdup(_("只能在家目錄或外接裝置裡建立，而且不能是隱藏資料夾"));
	struct stat st;
	if (!stat(p, &st)) {
		snprintf(m, sizeof m, S_ISDIR(st.st_mode) ? "資料夾已經存在：%s" : "已經有同名的檔案：%s", p);
		return strdup(m);
	}
	if (make_dirs_safe(p)) return strdup(_("無法建立資料夾（沒有權限或路徑不正確）"));
	snprintf(m, sizeof m, _("已建立資料夾 %s"), p);
	return strdup(m);
}

/* 最近一層已存在的上層資料夾是否在允許範圍內（問使用者之前先擋掉捷徑跑到別處的路徑） */
static int ancestor_allowed(const char *path)
{
	char tmp[PATH_MAX];
	snprintf(tmp, sizeof tmp, "%s", path);
	for (;;) {
		char *sl = strrchr(tmp, '/');
		if (!sl) return 0;
		if (sl == tmp) return 0;
		*sl = 0;
		struct stat st;
		if (!stat(tmp, &st)) return S_ISDIR(st.st_mode) && dir_allowed(tmp);
	}
}

static volatile int confirming;   /* 確認視窗開著：對話框要先讓開（它抓住了滑鼠鍵盤，會擋住確認視窗） */

/* 跳出確認視窗（另一個行程，最久等 60 秒；沒按確定一律當作不要）
 * kind：create、append、copy、move、trash；a、b 是要顯示的路徑或內容 */
static int confirm_action(const char *kind, const char *a, const char *b)
{
	char self[PATH_MAX];
	const char *exe = self_exe(self, sizeof self);
	/* 按「確定」時確認視窗在 fd 3 寫一個 y。不看結束碼：對話視窗（pm_ui_run）把 SIGCHLD 設成自動回收，
	 * waitpid 拿不到結束碼，以前「取消」會被當成「確定」 */
	int fds[2];
	if (pipe2(fds, O_CLOEXEC)) return 0;
	pid_t pid = fork();
	if (pid == 0) {
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
		dup2(fds[1], 3);   /* dup2 出來的不會帶 O_CLOEXEC */
		execlp(exe, "pomelo-assistant", "--confirm", kind, a, b ? b : "", "3", (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	if (pid < 0) { close(fds[0]); return 0; }
	confirming = 1;
	int stage_before = ask_stage;
	ask_stage = ST_CONFIRM;   /* 介面顯示「等你按確定」，不要讓使用者以為小柚卡住了 */
	char c = 0;
	ssize_t r;
	while ((r = read(fds[0], &c, 1)) < 0 && errno == EINTR) ;
	close(fds[0]);
	waitpid(pid, NULL, 0);
	confirming = 0;
	ask_stage = stage_before;
	ask_t0 = pm_now_ms();   /* 等使用者的時間不算「小柚想了多久」 */
	return r == 1 && c == 'y';
}

/* network_scan：網路探索（pomelo-netscan，唯讀）。掃描會對使用者目前的網段送探測封包（ARP、ping、TCP 連線、mDNS／SSDP 詢問），
 * 所以先跳確認視窗（--assistant-confirm，同意才在標準輸出印 y）；結果只取簡短的文字摘要。埠政策檢查只讀上一次的結果，不用確認。 */
static char *tool_network_scan(const char *what, const char *ip, const char *port)
{
	if (!pm_have("pomelo-netscan")) return strdup(_("找不到網路探索（pomelo-netscan），請先安裝"));
	if (!what || !*what) what = "overview";
	char cmd[400];
	int confirm = 1;
	const char *b = "pomelo-netscan --assistant --speed normal";
	if (!strcmp(what, "overview")) snprintf(cmd, sizeof cmd, "%s --summary --format text 2>&1", b);
	else if (!strcmp(what, "conflicts")) snprintf(cmd, sizeof cmd, "%s --conflicts 2>&1", b);
	else if (!strcmp(what, "anomalies")) snprintf(cmd, sizeof cmd, "%s --anomalies 2>&1", b);
	else if (!strcmp(what, "assess")) snprintf(cmd, sizeof cmd, "%s --assess --format text 2>&1", b);
	else if (!strcmp(what, "free_ip")) snprintf(cmd, sizeof cmd, "%s --free-ip --count 3 2>&1", b);
	else if (!strcmp(what, "printers")) snprintf(cmd, sizeof cmd, "%s --csv 2>&1 | grep -i ',\"printer\",' | cut -c1-200", b);
	else if (!strcmp(what, "packets")) snprintf(cmd, sizeof cmd, "pomelo-netscan --watch 20 2>&1");
	else if (!strcmp(what, "policy")) { confirm = 0; snprintf(cmd, sizeof cmd, "pomelo-netscan --policy-check 2>&1"); }
	else if (!strcmp(what, "device") || !strcmp(what, "port")) {
		const char *v = !strcmp(what, "device") ? ip : port;
		if (!v || !*v) return strdup(_("沒有指定位址或埠"));
		for (const char *c = v; *c; c++) if (!((*c >= '0' && *c <= '9') || *c == '.')) return strdup(_("位址或埠格式不對"));
		if (!strcmp(what, "device")) snprintf(cmd, sizeof cmd, "%s --ports %s 2>&1", b, v);
		else snprintf(cmd, sizeof cmd, "%s --csv 2>&1 | grep -E '(^|[ ,\"])%s([ ,\"]|$)' | cut -c1-200", b, v);
	} else return strdup(_("不認得的網路探索項目"));
	if (confirm) {
		confirming = 1;
		char *a = pm_run("pomelo-netscan --assistant-confirm 2>/dev/null");
		confirming = 0;
		int ok = a && strchr(a, 'y');
		free(a);
		if (!ok) return strdup(_("使用者不同意，沒有掃描"));
	}
	char *o = pm_run(cmd);
	if (!o || !*o) { free(o); return strdup(_("網路探索沒有回傳結果（沒有符合的設備，或這次掃描沒有拿到資料）")); }
	size_t n = strlen(o);
	if (n > 3000) { n = 3000; while (n && ((unsigned char)o[n] & 0xc0) == 0x80) n--; o[n] = 0; }   /* 不要切在中文字中間 */
	return o;
}

static char *tool_create_file(const char *path, const char *content)
{
	char p[PATH_MAX], m[PATH_MAX + 64];
	if (!content) content = "";
	if (strlen(content) > 60000) return strdup(_("內容太長了（上限約 60 KB）"));
	if (!safe_path(path, p, sizeof p)) return strdup(_("只能在家目錄或外接裝置裡建立，而且不能是隱藏檔"));
	struct stat st;
	if (!lstat(p, &st)) {
		snprintf(m, sizeof m, _("已經有同名的項目，不會覆蓋：%s"), p);
		return strdup(m);
	}
	if (!ancestor_allowed(p)) return strdup(_("無法建立檔案（沒有權限或路徑不正確）"));
	if (!confirm_action("create", p, content)) return strdup(_("使用者不同意，沒有建立檔案"));
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", p);
	char *sl = strrchr(dir, '/');
	if (sl && sl != dir) *sl = 0;
	if (make_dirs_safe(dir)) return strdup(_("無法建立檔案（沒有權限或路徑不正確）"));
	int fd = open(p, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);   /* EXCL：絕不覆蓋 */
	if (fd < 0) return strdup(_("無法建立檔案（沒有權限或已經存在）"));
	size_t len = strlen(content), done = 0;
	while (done < len) {
		ssize_t w = write(fd, content + done, len - done);
		if (w <= 0) break;
		done += (size_t)w;
	}
	close(fd);
	if (done != len) return strdup(_("寫入檔案時發生錯誤"));
	snprintf(m, sizeof m, _("已建立檔案 %s"), p);
	return strdup(m);
}

static int utf8_ok(const unsigned char *s, size_t n)
{
	for (size_t i = 0; i < n;) {
		unsigned c = s[i];
		int l = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 && c >= 0xc2 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 && c <= 0xf4 ? 4 : 0;
		if (!l || i + (size_t)l > n) return 0;
		for (int k = 1; k < l; k++) if ((s[i + k] & 0xc0) != 0x80) return 0;
		i += (size_t)l;
	}
	return 1;
}

/* 最多 max 個位元組，不切在中文字中間 */
static int utf8_cut(const char *s, int max)
{
	int n = (int)strlen(s);
	if (n <= max) return n;
	while (max > 0 && ((unsigned char)s[max] & 0xc0) == 0x80) max--;
	return max;
}

static int find_text_file(const char *name, char cand[][PATH_MAX], int max, char *err, size_t en);   /* quick.c */

/* 編輯器裡這個檔案還有沒儲存的修改 */
static int editor_unsaved(const char *real)
{
	EdDoc ed[64];
	int n = editor_docs(ed, 64);
	for (int i = 0; i < n; i++) {
		char r[PATH_MAX];
		if (ed[i].modified && realpath(ed[i].path, r) && !strcmp(r, real)) return 1;
	}
	return 0;
}

/* 在已經有的純文字檔最後面加上文字（先請使用者確認；檔案開在文字編輯器裡、還沒儲存時不動它） */
static char *tool_append_file(const char *name, const char *text)
{
	char cand[5][PATH_MAX], err[PATH_MAX + 256], m[6 * PATH_MAX + 256];
	if (!text || !*text) return strdup(_("請提供要加上的文字"));
	if (strlen(text) > 20000) return strdup(_("內容太長了（上限約 20 KB）"));
	int k = find_text_file(name, cand, 5, err, sizeof err);
	if (!k) return strdup(err);
	if (k > 1) {
		size_t o = (size_t)snprintf(m, sizeof m, _("找到好幾個叫「%s」的檔案，請用完整路徑指定："), name ? name : "");
		for (int i = 0; i < k && i < 5 && o < sizeof m; i++) o += (size_t)snprintf(m + o, sizeof m - o, "\n%s", cand[i]);
		return strdup(m);
	}
	char real[PATH_MAX], chk[PATH_MAX];
	struct stat st;
	if (!realpath(cand[0], real) || stat(real, &st) || !S_ISREG(st.st_mode)) return strdup(_("找不到這個檔案"));
	if (!safe_path(real, chk, sizeof chk)) return strdup(_("基於安全，只能修改家目錄或外接裝置裡的檔案，而且不能是隱藏檔"));
	const char *base = strrchr(real, '/') + 1;
	if (st.st_size > 8 << 20) { snprintf(m, sizeof m, _("無法修改「%s」：檔案太大了（上限 8 MB）"), base); return strdup(m); }
	if (editor_unsaved(real)) {
		snprintf(m, sizeof m, _("無法修改「%s」：它在文字編輯器裡還有沒儲存的修改，請先儲存（Ctrl+S）再叫我加，免得蓋掉你的修改"), base);
		return strdup(m);
	}
	/* 只改 UTF-8 純文字檔；換行照檔案原本的（Windows 的 CRLF 也一樣） */
	FILE *f = fopen(real, "rb");
	if (!f) { snprintf(m, sizeof m, _("無法修改「%s」：沒有權限讀取"), base); return strdup(m); }
	size_t n = (size_t)st.st_size;
	char *buf = malloc(n + 1);
	size_t got = fread(buf, 1, n, f);
	fclose(f);
	int binary = memchr(buf, 0, got) != NULL, utf8 = utf8_ok((unsigned char *)buf, got), crlf = memmem(buf, got, "\r\n", 2) != NULL;
	free(buf);
	if (binary) { snprintf(m, sizeof m, _("無法修改「%s」：它不是純文字檔（Word、PDF 這類檔案我還不會改）"), base); return strdup(m); }
	if (!utf8) { snprintf(m, sizeof m, _("無法修改「%s」：它不是 UTF-8 編碼（可能是 Big5），請用文字編輯器打開來改"), base); return strdup(m); }
	Buf add = { 0 };
	const char *nl = crlf ? "\r\n" : "\n";
	size_t tl = strlen(text);
	while (tl && (text[tl - 1] == '\n' || text[tl - 1] == '\r')) tl--;
	for (size_t i = 0; i < tl; i++) {
		if (text[i] == '\r') continue;
		if (text[i] == '\n') bstr(&add, nl);
		else bput(&add, text + i, 1);
	}
	bstr(&add, nl);
	if (!confirm_action("append", real, text)) { free(add.s); return strdup(_("使用者不同意，沒有修改檔案")); }
	/* 確認的時候檔案可能被換掉（編輯器存檔是換一個新檔）或又在編輯器裡改了：一律不寫，請使用者再說一次 */
	int fd = open(real, O_RDWR | O_APPEND | O_NOFOLLOW | O_CLOEXEC);
	struct stat st2;
	if (fd < 0 || fstat(fd, &st2) || st2.st_ino != st.st_ino || st2.st_dev != st.st_dev || editor_unsaved(real)) {
		if (fd >= 0) close(fd);
		free(add.s);
		snprintf(m, sizeof m, _("無法修改「%s」：確認的時候檔案被改過了，請再說一次"), base);
		return strdup(m);
	}
	char last = '\n';
	if (st2.st_size > 0 && pread(fd, &last, 1, st2.st_size - 1) != 1) last = '\n';
	int ok = 1;
	if (last != '\n') ok = write(fd, nl, strlen(nl)) == (ssize_t)strlen(nl);   /* 原本最後一行沒有換行：先換行 */
	size_t done = 0;
	while (ok && done < add.n) {
		ssize_t w = write(fd, add.s + done, add.n - done);
		if (w <= 0) { ok = 0; break; }
		done += (size_t)w;
	}
	close(fd);
	free(add.s);
	if (!ok) { snprintf(m, sizeof m, _("無法修改「%s」：寫入時發生錯誤（磁碟滿了？）"), base); return strdup(m); }
	int cut = utf8_cut(text, 90);
	snprintf(m, sizeof m, _("已在「%s」最後面加上「%.*s%s」"), base, cut, text, text[cut] ? "…" : "");
	return strdup(m);
}


/* ---- 複製、移動／改名、丟垃圾桶 -------------------------------------- */

/* 來源必須已存在、在允許範圍內，而且不能是家目錄本身 */
static int safe_source(const char *in, char *out, size_t n, char **err)
{
	const char *home = getenv("HOME");
	struct stat st;
	if (!safe_path(in, out, n)) { *err = "只能操作家目錄或外接裝置裡的項目，而且不能是隱藏檔"; return 0; }
	if (lstat(out, &st)) { *err = "找不到這個檔案或資料夾"; return 0; }
	if ((home && !strcmp(out, home)) || !strcmp(out, "/media")) { *err = "不能對整個家目錄操作"; return 0; }
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", out);
	char *sl = strrchr(dir, '/');
	if (sl && sl != dir) *sl = 0;
	if (!dir_allowed(dir)) { *err = "路徑不在允許的範圍內"; return 0; }
	return 1;
}

/* 目的地：還不存在、上層在允許範圍內、也不是來源自己的底下 */
static int safe_dest(const char *in, const char *src, char *out, size_t n, char **err)
{
	struct stat st;
	if (!safe_path(in, out, n)) { *err = "目的地只能在家目錄或外接裝置裡，而且不能是隱藏檔"; return 0; }
	if (!lstat(out, &st)) { *err = "目的地已經有同名的項目，不會覆蓋"; return 0; }
	size_t sl = strlen(src);
	if (!strncmp(out, src, sl) && out[sl] == '/') { *err = "不能把資料夾放進它自己裡面"; return 0; }
	if (!ancestor_allowed(out)) { *err = "目的地不在允許的範圍內"; return 0; }
	return 1;
}

static int prepare_dest_parent(const char *dest)
{
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", dest);
	char *sl = strrchr(dir, '/');
	if (sl && sl != dir) *sl = 0;
	return make_dirs_safe(dir);
}

static char *tool_copy_item(const char *from, const char *to)
{
	char src[PATH_MAX], dst[PATH_MAX], m[2 * PATH_MAX + 64];
	char *err = NULL;
	if (!safe_source(from, src, sizeof src, &err) || !safe_dest(to, src, dst, sizeof dst, &err)) return strdup(err);
	if (!confirm_action("copy", src, dst)) return strdup(_("使用者不同意，沒有複製"));
	if (prepare_dest_parent(dst)) return strdup(_("無法建立目的地資料夾"));
	char *a[] = { "timeout", "120", "cp", "-a", "--", src, dst, NULL };   /* 不經過 shell；-a 連捷徑都照原樣複製，不會跟進去讀別處 */
	if (run_capture(a, NULL, 0)) return strdup(_("複製失敗（空間不夠、沒有權限或太久）"));
	snprintf(m, sizeof m, _("已複製到 %s"), dst);
	return strdup(m);
}

static char *tool_move_item(const char *from, const char *to)
{
	char src[PATH_MAX], dst[PATH_MAX], m[2 * PATH_MAX + 64];
	char *err = NULL;
	if (!safe_source(from, src, sizeof src, &err) || !safe_dest(to, src, dst, sizeof dst, &err)) return strdup(err);
	if (!confirm_action("move", src, dst)) return strdup(_("使用者不同意，沒有移動"));
	if (prepare_dest_parent(dst)) return strdup(_("無法建立目的地資料夾"));
	if (rename(src, dst)) return strdup(errno == EXDEV ? _("來源與目的地在不同的磁碟上，不能直接移動（請改用複製）") : _("移動失敗（沒有權限）"));
	snprintf(m, sizeof m, _("已移動到 %s"), dst);
	return strdup(m);
}

static char *tool_trash_item(const char *path)
{
	char src[PATH_MAX], m[PATH_MAX + 64];
	char *err = NULL;
	if (!safe_source(path, src, sizeof src, &err)) return strdup(err);
	if (!confirm_action("trash", src, "")) return strdup(_("使用者不同意，沒有丟到垃圾桶"));
	if (pm_have("gio")) {
		char *a[] = { "gio", "trash", "--", src, NULL };
		if (run_capture(a, NULL, 0)) return strdup(_("無法移到垃圾桶（可能在不同的磁碟上）"));
	} else {
		/* 沒有 gio：依 freedesktop 規範放進 ~/.local/share/Trash（跟檔案管理員一樣，之後可以還原） */
		const char *home = getenv("HOME");
		char files[PATH_MAX], info[PATH_MAX], dest[PATH_MAX];
		snprintf(files, sizeof files, "%s/.local/share/Trash/files", home);
		snprintf(info, sizeof info, "%s/.local/share/Trash/info", home);
		mkdirs(files);
		mkdirs(info);
		const char *base = strrchr(src, '/') + 1;
		struct stat st;
		snprintf(dest, sizeof dest, "%s/%s", files, base);
		for (int i = 2; !lstat(dest, &st) && i < 1000; i++) snprintf(dest, sizeof dest, "%s/%s.%d", files, base, i);
		if (rename(src, dest)) return strdup(_("無法移到垃圾桶（可能在不同的磁碟上）"));
		char meta[PATH_MAX + 16];
		snprintf(meta, sizeof meta, "%s/%s.trashinfo", info, strrchr(dest, '/') + 1);
		FILE *f = fopen(meta, "w");
		if (f) {
			char ts[32];
			time_t now = time(NULL);
			strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%S", localtime(&now));
			fprintf(f, "[Trash Info]\nPath=%s\nDeletionDate=%s\n", src, ts);
			fclose(f);
		}
	}
	snprintf(m, sizeof m, _("已把 %s 丟到垃圾桶（可以在垃圾桶還原）"), src);
	return strdup(m);
}

static void url_encode(const char *s, char *out, size_t n)
{
	size_t k = 0;
	for (const unsigned char *p = (const unsigned char *)s; *p && k + 4 < n; p++) {
		if (isalnum(*p) || strchr("-_.~", *p)) out[k++] = (char)*p;
		else if (*p == ' ') out[k++] = '+';
		else k += (size_t)snprintf(out + k, n - k, "%%%02X", *p);
	}
	out[k] = 0;
}


/* 查天氣：向 wttr.in 查詢（只會把城市名稱傳出去）；不經過 shell */
static char *tool_get_weather(const char *city)
{
	char enc[256] = "", url[512], out[1024];
	if (city && *city) {
		if (strlen(city) > 60) return strdup(_("城市名稱太長了"));
		url_encode(city, enc, sizeof enc);
	}
	snprintf(url, sizeof url, "https://wttr.in/%s?format=%%l|%%C|%%t|%%f|%%h|%%p&lang=zh-tw", enc);
	char *a[] = { "curl", "-fsS", "-m", "10", "-H", "Accept-Language: zh-TW", url, NULL };
	if (run_capture(a, out, sizeof out) || !strchr(out, '|')) return strdup(_("查不到天氣（沒有網路，或找不到這個地點）"));
	out[strcspn(out, "\n")] = 0;
	char *f[6] = { 0 };
	int n = 0;
	char *save = out;
	for (char *p = out; n < 6; n++) {
		f[n] = p;
		char *bar = strchr(p, '|');
		if (!bar) { n++; break; }
		*bar = 0;
		p = bar + 1;
		save = p;
	}
	(void)save;
	if (n < 6) return strdup(_("查不到天氣（回應格式不對）"));
	char m[900];
	snprintf(m, sizeof m, _("%s 現在%s，氣溫 %s（體感 %s），濕度 %s，降雨量 %s。"), f[0], f[1], f[2], f[3], f[4], f[5]);
	return strdup(m);
}

/* 執行一個工具，回傳結果文字（要 free） */
/* 影音播放器現在的狀態：0 沒開、1 播放中、2 暫停、3 停止（看根視窗的 _POMELO_PLAYER_STATE） */
static int player_state(void)
{
	char *v = xprop_str(DefaultRootWindow(tdpy), "_POMELO_PLAYER_STATE");
	if (!v) return 0;
	int st = 0;
	long pid = atol(v);
	char *t = strchr(v, '\t');
	if (pid > 0 && kill((pid_t)pid, 0) == 0 && t) st = !strncmp(t + 1, "playing", 7) ? 1 : !strncmp(t + 1, "paused", 6) ? 2 : 3;
	free(v);
	return st;
}

static int user_dir(const char *key, char *out, size_t n);

/* 控制影音播放器：play、pause、toggle、next、previous、stop、play_music（播放「音樂」資料夾） */
static char *tool_media(const char *act)
{
	if (!act || !*act) act = "toggle";
	if (!pm_have("pomelo-player")) return strdup(_("沒有安裝影音播放器（pomelo-player 套件）"));
	int st = player_state();
	if (!strcmp(act, "play_music") || (!strcmp(act, "play") && !st)) {
		char dir[PATH_MAX];
		if (!user_dir("MUSIC", dir, sizeof dir)) return strdup(_("找不到「音樂」資料夾"));
		char *a[] = { "pomelo-player", dir, NULL };
		spawn_detached(a);
		return strdup(_("已開始播放「音樂」資料夾裡的歌"));
	}
	if (!st) return strdup(_("沒有開著的影音播放器"));
	static const struct { const char *act, *arg, *done; } map[] = {
		{ "play", "--play", "已繼續播放" }, { "pause", "--pause", "已暫停" }, { "toggle", "--toggle", NULL },
		{ "next", "--next", "已跳到下一首" }, { "previous", "--prev", "已回到上一首" }, { "stop", "--stop", "已停止播放" },
	};
	for (unsigned i = 0; i < LEN(map); i++) {
		if (strcmp(act, map[i].act)) continue;
		char *a[] = { "pomelo-player", (char *)map[i].arg, NULL };
		run_capture(a, NULL, 0);
		return strdup(map[i].done ? map[i].done : st == 1 ? _("已暫停") : _("已繼續播放"));
	}
	return strdup(_("沒有這個播放動作"));
}

/* ---- 套件、電源、截圖（0.41：快速通道直接做的日常動作） -------------------------
 * 安裝／移除套件：名稱只收小寫英數與 + - . _；先檢查裝了沒、套件庫有沒有，再跳確認視窗（顯示會執行的指令），
 * 同意之後用 pkexec 執行（polkit 會再問管理員密碼；跟軟體中心同一個做法，小柚自己沒有 root 權限）。
 * 關機、重新開機、登出：先跳確認視窗。
 * 測試：POMELO_ASSISTANT_DRY_RUN=1 時只回報會執行的指令，不跳視窗也不執行。 */

static void note_msg(const char *text);   /* 對話裡的灰色小字（模型看不到） */

static int dry_run(void)
{
	const char *e = getenv("POMELO_ASSISTANT_DRY_RUN");
	return e && *e && strcmp(e, "0");
}

static int pkg_name_ok(const char *s)
{
	size_t n = strlen(s);
	if (n < 2 || n > 64 || !isalnum((unsigned char)*s)) return 0;
	for (; *s; s++) if (!islower((unsigned char)*s) && !isdigit((unsigned char)*s) && !strchr("+-._", *s)) return 0;
	return 1;
}

#define PKG_MAX 6
/* 「vlc git」→ 一個一個的名稱；有不合格的名稱或太多個就回傳 0 */
static int pkg_split(const char *s, char names[PKG_MAX][68])
{
	int n = 0;
	while (s && *s) {
		while (*s == ' ' || *s == ',') s++;
		size_t l = strcspn(s, " ,");
		if (!l) break;
		if (n >= PKG_MAX || l > 64) return 0;
		snprintf(names[n], sizeof names[n], "%.*s", (int)l, s);
		if (!pkg_name_ok(names[n])) return 0;
		int dup = 0;
		for (int i = 0; i < n; i++) dup |= !strcmp(names[i], names[n]);
		if (!dup) n++;
		s += l;
	}
	return n;
}

/* 要執行的指令：pkexec env … apt-get／dnf install -y 名稱…；回傳參數個數（0 = 這個系統做不到），line 是給人看的同一行 */
static int pkg_cmd(const char *action, char names[][68], int n, char **argv, int max, char *line, size_t ln)
{
	static char *const pre[] = { "pkexec", "env", "DEBIAN_FRONTEND=noninteractive", "LC_ALL=C" };
	const char *p[PKG_MAX];
	char *a[PKG_MAX + 8];
	for (int i = 0; i < n && i < PKG_MAX; i++) p[i] = names[i];
	int k = pm_pkg_argv(action, p, n, a, (int)LEN(a)), o = 0;
	if (!k || k + (int)LEN(pre) >= max) return 0;
	for (unsigned i = 0; i < LEN(pre); i++) argv[o++] = pre[i];
	for (int i = 0; i < k; i++) argv[o++] = a[i];
	argv[o] = NULL;
	size_t w = 0;
	line[0] = 0;
	for (int i = 0; i < o && w + 1 < ln; i++) w += (size_t)snprintf(line + w, ln - w, "%s%s", i ? " " : "", argv[i]);
	return o;
}

/* 套件庫裡有沒有（只讀：apt-cache show／dnf info） */
static int pkg_available(const char *name)
{
	char out[256] = "";
	const char *real = pm_pkg_name(name);
	if (!real) return 0;
	if (pm_pkg_kind() == PM_PKG_DNF) {
		char *a[] = { "dnf", "-q", "info", (char *)real, NULL };
		return run_capture(a, out, sizeof out) == 0;
	}
	char *a[] = { "apt-cache", "show", "--no-all-versions", (char *)real, NULL };
	return run_capture(a, out, sizeof out) == 0 && !strncmp(out, "Package:", 8);   /* 虛擬套件沒有內容 */
}

/* 系統要用的套件：小柚不幫忙移除 */
static int pkg_protected(const char *n)
{
	static const char *const pre[] = { "pomelo", "libpomelo", "linux-image", "linux-modules", "linux-generic", "kernel", "grub", "systemd",
		"libsystemd", "libc6", "glibc", "libstdc++", "dracut", "initramfs-tools", "shim", NULL };
	static const char *const exact[] = { "sudo", "apt", "dpkg", "dnf", "dnf5", "rpm", "yum", "bash", "dash", "coreutils", "util-linux", "dbus",
		"dbus-broker", "dbus-daemon", "polkit", "polkitd", "policykit-1", "pkexec", "network-manager", "networkmanager", "seatd", "login",
		"passwd", "shadow-utils", "base-files", "init", "udev", "mount", "e2fsprogs", "xwayland", "xserver-xorg-core", "pam", "libpam0g",
		"openssl", "ca-certificates", "tar", "gzip", "sed", "grep", "findutils", "procps", "procps-ng", "filesystem", "setup", NULL };
	for (int i = 0; pre[i]; i++) if (!strncmp(n, pre[i], strlen(pre[i]))) return 1;
	for (int i = 0; exact[i]; i++) if (!strcmp(n, exact[i])) return 1;
	return 0;
}

/* 有沒有 polkit 的密碼視窗在跑（沒有的話 pkexec 問不了密碼，改開終端機用 sudo；跟軟體中心一樣） */
static int has_polkit_agent(void)
{
	static const char *const agents[] = { "pomelo-polkit", "polkit-gnome-au", "polkit-kde-auth", "polkit-mate-aut", "lxpolkit",
		"lxqt-policykit-", "xfce-polkit", "polkit-agent-he" };
	DIR *d = opendir("/proc");
	int found = 0;
	for (struct dirent *e; d && !found && (e = readdir(d));) {
		if (!isdigit((unsigned char)e->d_name[0])) continue;
		char p[300], c[32] = "";
		snprintf(p, sizeof p, "/proc/%s/comm", e->d_name);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		if (fgets(c, sizeof c, f)) c[strcspn(c, "\n")] = 0;
		fclose(f);
		for (unsigned i = 0; i < LEN(agents); i++) if (!strcmp(c, agents[i])) found = 1;
	}
	if (d) closedir(d);
	return found;
}

/* 執行並收集輸出（標準輸出與錯誤一起，只留最後一段）；回傳結束碼 */
static int run_tail(char *const argv[], char *out, size_t n)
{
	int fds[2];
	if (pipe(fds)) return -1;
	pid_t pid = fork();
	if (pid == 0) {
		dup2(fds[1], 1);
		dup2(fds[1], 2);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) dup2(nul, 0);
		close(fds[0]);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(fds[1]);
	size_t k = 0;
	ssize_t r;
	char buf[1024];
	while ((r = read(fds[0], buf, sizeof buf)) > 0 || (r < 0 && errno == EINTR)) {
		if (r < 0) continue;
		if ((size_t)r >= n - 1) { memcpy(out, buf + r - (n - 1), n - 1); k = n - 1; continue; }
		if (k + (size_t)r > n - 1) { size_t drop = k + (size_t)r - (n - 1); memmove(out, out + drop, k - drop); k -= drop; }
		memcpy(out + k, buf, (size_t)r);
		k += (size_t)r;
	}
	out[k] = 0;
	close(fds[0]);
	int st = 0;
	waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void pkg_join(char names[][68], int n, char *out, size_t on)
{
	size_t w = 0;
	out[0] = 0;
	for (int i = 0; i < n && w + 1 < on; i++) w += (size_t)snprintf(out + w, on - w, "%s%s", i ? "、" : "", names[i]);
}

/* install_package、remove_package（names：空白分隔的套件名稱） */
static char *tool_package(const char *action, const char *names_s)
{
	int inst = !strcmp(action, "install");
	const char *verb = inst ? "安裝" : "移除";
	char names[PKG_MAX][68], all[512], m[2600];
	int n = pkg_split(names_s, names);
	if (!n) return strdup(_("請提供套件名稱（小寫英文、數字與 + - . _，一次最多 6 個）"));
	if (pm_pkg_kind() == PM_PKG_NONE) return strdup(_("這個系統沒有 apt 或 dnf，沒辦法安裝或移除套件"));
	pkg_join(names, n, all, sizeof all);
	const char *p[PKG_MAX];
	int have[PKG_MAX] = { 0 };
	for (int i = 0; i < n; i++) p[i] = names[i];
	pm_pkg_check(p, n, have);
	if (inst) {
		/* 已經裝好的不用再裝；套件庫裡沒有的：打開軟體中心找找看 */
		int k = 0;
		char miss[512] = "";
		for (int i = 0; i < n; i++) {
			if (have[i]) continue;
			if (!pkg_available(names[i])) snprintf(miss + strlen(miss), sizeof miss - strlen(miss), "%s%s", miss[0] ? " " : "", names[i]);
			if (k != i) memcpy(names[k], names[i], sizeof names[0]);
			k++;
		}
		if (!k) { snprintf(m, sizeof m, _("「%s」已經安裝了，不用再裝"), all); return strdup(m); }
		if (miss[0]) {
			if (pm_have("pomelo-software") && !dry_run()) {
				char *a[] = { "pomelo-software", k == n ? (char *)names_s : miss, NULL };
				spawn_detached(a);
				snprintf(m, sizeof m, _("套件庫裡找不到叫「%s」的套件，沒有安裝。已打開軟體中心幫你搜尋；名稱可能不一樣，或是要另外加套件來源。"), miss);
			} else snprintf(m, sizeof m, _("套件庫裡找不到叫「%s」的套件，沒有安裝。名稱可能不一樣，或是要另外加套件來源。"), miss);
			return strdup(m);
		}
		n = k;
		pkg_join(names, n, all, sizeof all);
	} else {
		for (int i = 0; i < n; i++) {
			if (pkg_protected(names[i])) {
				snprintf(m, sizeof m, _("「%s」是系統要用的套件，基於安全小柚不幫忙移除"), names[i]);
				return strdup(m);
			}
			if (!have[i]) { snprintf(m, sizeof m, _("沒有安裝「%s」，不用移除"), names[i]); return strdup(m); }
		}
	}
	char *argv[PKG_MAX + 16], line[1024], extra[1200] = "";
	if (!pkg_cmd(action, names, n, argv, (int)LEN(argv), line, sizeof line)) {
		snprintf(m, sizeof m, _("這個系統沒有「%s」這個套件"), all);
		return strdup(m);
	}
	if (!inst && pm_pkg_kind() == PM_PKG_APT) {
		/* 模擬一次（不用管理員權限，什麼都不會改）：看會連帶移除哪些套件 */
		static char sim[65536];
		char *a[PKG_MAX + 5] = { "apt-get", "-s", "remove" };
		int k = 3, more = 0;
		for (int i = 0; i < n; i++) a[k++] = names[i];
		a[k] = NULL;
		sim[0] = 0;
		run_capture(a, sim, sizeof sim);
		char *save = NULL;
		for (char *l = strtok_r(sim, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
			char pk[160];
			if (sscanf(l, "Remv %159s", pk) != 1) continue;
			if (pkg_protected(pk)) {
				snprintf(m, sizeof m, _("移除「%s」會連帶移除系統要用的「%s」，基於安全小柚不幫忙移除"), all, pk);
				return strdup(m);
			}
			int mine = 0;
			for (int i = 0; i < n; i++) mine |= !strcmp(pk, names[i]);
			if (mine) continue;
			if (++more <= 12) snprintf(extra + strlen(extra), sizeof extra - strlen(extra), "%s%s", extra[0] ? "、" : "", pk);
		}
		if (more > 12) snprintf(extra + strlen(extra), sizeof extra - strlen(extra), _("…（共 %d 個）"), more);
	}
	if (dry_run()) {
		snprintf(m, sizeof m, _("（測試模式，沒有執行）會先跳確認視窗，同意後執行：%s%s%s"), line, extra[0] ? "；會連帶移除：" : "", extra);
		return strdup(m);
	}
	char detail[2400];
	snprintf(detail, sizeof detail, "%s%s%s", line, extra[0] ? "\n" : "", extra);
	if (!confirm_action(inst ? "install" : "remove", all, detail)) {
		snprintf(m, sizeof m, _("使用者不同意，沒有%s %s"), verb, all);
		return strdup(m);
	}
	if (!pm_have("pkexec") || !has_polkit_agent()) {
		/* 沒有密碼視窗可用：開終端機跑 sudo（在那裡輸入密碼） */
		char cmd[1400] = "sudo";
		for (int i = 2; argv[i]; i++) snprintf(cmd + strlen(cmd), sizeof cmd - strlen(cmd), " %s", argv[i]);   /* 跳過 pkexec env；名稱只有安全的字元 */
		snprintf(cmd + strlen(cmd), sizeof cmd - strlen(cmd), "; echo; echo '%s'; read x", _("完成，按 Enter 關閉這個視窗"));
		char *a[] = { "pomelo-terminal", "-e", "sh", "-c", cmd, NULL };
		spawn_detached(a);
		snprintf(m, sizeof m, _("已在終端機裡開始%s %s，請在那裡輸入密碼"), verb, all);
		return strdup(m);
	}
	snprintf(m, sizeof m, _("正在%s %s：請在跳出來的視窗輸入管理員密碼，可能要幾分鐘…"), verb, all);
	note_msg(m);
	char tail[600];
	int rc = run_tail(argv, tail, sizeof tail);
	if (rc == 0) {
		pm_apps_free();   /* 新裝的程式馬上可以「打開」 */
		snprintf(m, sizeof m, _("已%s %s"), verb, all);
	} else if (rc == 126 || rc == 127) snprintf(m, sizeof m, _("沒有取得管理員授權，沒有%s %s"), verb, all);
	else {
		char *t = tail;
		while (strlen(t) > 300 && strchr(t, '\n')) t = strchr(t, '\n') + 1;   /* 只留最後幾行 */
		snprintf(m, sizeof m, _("%s %s 失敗：\n%s"), verb, all, t);
	}
	return strdup(m);
}

/* power_action：shutdown、reboot、logout（先確認）、suspend */
static const struct { const char *act, *cmd, *done, *no; int ask; } power_acts[] = {
	{ "shutdown", "systemctl poweroff", "已開始關機", "沒有關機", 1 },
	{ "reboot", "systemctl reboot", "已開始重新開機", "沒有重新開機", 1 },
	{ "logout", "pomelo-session --logout", "已開始登出", "沒有登出", 1 },
	{ "suspend", "systemctl suspend", "已讓電腦進入睡眠", "沒有睡眠", 0 },
};

static const char *power_cmd(const char *act)
{
	for (unsigned i = 0; act && i < LEN(power_acts); i++) if (!strcmp(act, power_acts[i].act)) return power_acts[i].cmd;
	return NULL;
}

static char *tool_power(const char *act)
{
	char m[300];
	for (unsigned i = 0; act && i < LEN(power_acts); i++) {
		if (strcmp(act, power_acts[i].act)) continue;
		if (dry_run()) {
			snprintf(m, sizeof m, _("（測試模式，沒有執行）%s執行：%s"), power_acts[i].ask ? "會先跳確認視窗，同意後" : "會", power_acts[i].cmd);
			return strdup(m);
		}
		if (power_acts[i].ask && !confirm_action("power", act, "")) {
			snprintf(m, sizeof m, _("使用者不同意，%s"), power_acts[i].no);
			return strdup(m);
		}
		pm_spawn(power_acts[i].cmd);
		return strdup(power_acts[i].done);
	}
	return strdup(_("不認得的動作（可以用 shutdown、reboot、logout、suspend）"));
}

/* take_screenshot：mode 空的 = 截圖工具列、full 整個螢幕、area 選範圍、window 選視窗 */
static const char *shot_cmd(const char *mode)
{
	if (!mode || !*mode) return "pomelo-screenshot";
	if (!strcmp(mode, "full")) return "pomelo-screenshot --full";
	if (!strcmp(mode, "area")) return "pomelo-screenshot --area";
	if (!strcmp(mode, "window")) return "pomelo-screenshot --window";
	return NULL;
}

static char *tool_screenshot(const char *mode)
{
	const char *cmd = shot_cmd(mode);
	char m[200];
	if (!cmd) return strdup(_("不認得的截圖方式（可以用 full、area、window，或不寫）"));
	if (dry_run()) { snprintf(m, sizeof m, _("（測試模式，沒有執行）會執行：%s"), cmd); return strdup(m); }
	if (!pm_have("pomelo-screenshot")) return strdup(_("沒有安裝截圖程式（pomelo-screenshot）"));
	pm_spawn(cmd);
	if (!mode || !*mode) return strdup(_("已開啟截圖工具列，選要截整個螢幕、一塊範圍還是視窗"));
	if (!strcmp(mode, "full")) return strdup(_("已截取整個螢幕"));
	return strdup(!strcmp(mode, "area") ? "已開始截圖：用滑鼠拖出要截的範圍" : "已開始截圖：點一下要截的視窗");
}

/* 不執行，只講會下什麼指令（--quick-test 用來檢查安裝／移除／電源／截圖的指令對不對） */
static int tool_preview(const char *tool, J *args, char *out, size_t n)
{
	out[0] = 0;
	if (!strcmp(tool, "install_package") || !strcmp(tool, "remove_package")) {
		char names[PKG_MAX][68], *argv[PKG_MAX + 16];
		int k = pkg_split(jstr(jget(args, "names")), names);
		if (!k || !pkg_cmd(!strcmp(tool, "install_package") ? "install" : "remove", names, k, argv, (int)LEN(argv), out, n))
			snprintf(out, n, "%s", _("（這個系統做不到）"));
		return 1;
	}
	const char *c = !strcmp(tool, "power_action") ? power_cmd(jstr(jget(args, "action"))) :
	                !strcmp(tool, "take_screenshot") ? shot_cmd(jstr(jget(args, "mode"))) : NULL;
	if (c) snprintf(out, n, "%s", c);
	return c != NULL;
}

static PmApp *strict_app(const char *name);   /* quick.c */

#include "kb.c"
#include "hostdoc.c"
#include "tools2.c"
#include "doctools.c"
#include "ctl.c"
#include "avscan.c"

/* 叫桌面上的小柚做動作（pet.c 的 pet_step 會處理）：0 沒有、1 坐下、2 躺下、3 站起來、4 走走 */
static volatile int pet_cmd, pet_running;
static int pet_can(int posture);   /* pet.c：現在這個造型有沒有那個姿勢（1 坐、2 睡） */

static char *run_tool(const char *name, J *args)
{
	char m[512];
	char *more = run_tool_more(name, args);   /* 線上大腦新增的工具（tools2.c） */
	if (more) return more;
	if (!strcmp(name, "open_app")) {
		const char *q = jstr(jget(args, "name"));
		PmApp *a = q ? find_app(q) : NULL;
		if (!a) { snprintf(m, sizeof m, _("找不到名為「%s」的程式"), q ? q : ""); return strdup(m); }
		pm_app_launch(a);
		snprintf(m, sizeof m, _("已開啟 %s"), a->name);
		return strdup(m);
	}
	if (!strcmp(name, "switch_to_window") || !strcmp(name, "close_window") || !strcmp(name, "minimize_window")) {
		const char *q = jstr(jget(args, "name"));
		int close = !strcmp(name, "close_window"), mini = !strcmp(name, "minimize_window");
		WinInfo ws[64];
		int n = list_windows(ws, 64, NULL), hit[64], nh = 0;
		/* 說的是程式名稱（「終端機」「瀏覽器」）：關閉、縮小這個程式所有的視窗；切換就切到最新的那個 */
		PmApp *a = q ? strict_app(q) : NULL;
		for (int i = 0; a && i < n; i++) if (!strcmp(ws[i].app, a->name)) hit[nh++] = i;
		if (!nh) {   /* 不然就是視窗標題的一部分（「YouTube」）：只動一個 */
			WinInfo *w = q ? find_window(ws, n, q) : NULL;
			if (w) hit[nh++] = (int)(w - ws);
			a = NULL;
		}
		if (!nh) {
			if (q && strict_app(q)) snprintf(m, sizeof m, _("目前沒有開著的「%s」視窗"), strict_app(q)->name);
			else snprintf(m, sizeof m, _("沒有找到「%s」的視窗"), q ? q : "");
			return strdup(m);
		}
		if (!close && !mini) hit[0] = hit[nh - 1], nh = 1;
		for (int i = 0; i < nh; i++) {
			WinInfo *w = &ws[hit[i]];
			if (close) client_msg(w->w, "_NET_CLOSE_WINDOW", CurrentTime);
			else if (mini) XIconifyWindow(tdpy, w->w, DefaultScreen(tdpy));
			else client_msg(w->w, "_NET_ACTIVE_WINDOW", 2);
		}
		XFlush(tdpy);
		WinInfo *w = &ws[hit[0]];
		const char *what = close ? "已關閉" : mini ? "已縮到最小" : "已切換到";
		if (a && nh > 1) snprintf(m, sizeof m, _("%s %s（%d 個視窗）"), what, a->name, nh);
		else if (a && !close && !mini && w->title[0] && strcmp(w->title, a->name)) snprintf(m, sizeof m, "%s %s「%s」", what, a->name, w->title);
		else if (a) snprintf(m, sizeof m, "%s %s", what, a->name);   /* 終端機的標題常常是路徑，講程式名稱就好 */
		else snprintf(m, sizeof m, "%s「%s」", what, w->title[0] ? w->title : w->app);
		return strdup(m);
	}
	if (!strcmp(name, "search_files")) return tool_search_files(jstr(jget(args, "query")));
	if (!strcmp(name, "media_control")) return tool_media(jstr(jget(args, "action")));
	if (!strcmp(name, "open_file")) return tool_open_file(jstr(jget(args, "path")));
	if (!strcmp(name, "set_volume")) {
		int pct = (int)CLAMP(jnum(jget(args, "percent"), 50), 0, 150);
		char v[16];
		snprintf(v, sizeof v, "%d%%", pct);
		char *a1[] = { "pactl", "set-sink-mute", "@DEFAULT_SINK@", "0", NULL };
		char *a2[] = { "pactl", "set-sink-volume", "@DEFAULT_SINK@", v, NULL };
		run_capture(a1, NULL, 0);
		if (run_capture(a2, NULL, 0)) return strdup(_("無法調整音量（需要 pactl）"));
		snprintf(m, sizeof m, _("音量已設為 %d%%"), pct);
		return strdup(m);
	}
	if (!strcmp(name, "pet_pose")) {   /* 叫桌面上的小柚坐下、躺下、站起來、走走 */
		const char *act = jstr(jget(args, "action"));
		int c = !strcmp(act, "sit") ? 1 : !strcmp(act, "lie") ? 2 : !strcmp(act, "stand") ? 3 : !strcmp(act, "walk") ? 4 : 0;
		if (!c) return strdup(_("不知道要做什麼動作（坐下、躺下、站起來、走走）"));
		if (!pet_running) return strdup(_("桌面上的小柚沒有開著：到小柚設定打開「待在桌面上」，我才能坐下或躺下"));
		if ((c == 1 || c == 2) && !pet_can(c == 1 ? 1 : 2)) return strdup(_("我現在這個造型還不會做這個動作；換成「小女孩」或「成年」的樣子就會了"));
		pet_cmd = c;
		return strdup(c == 1 ? "好，我坐下囉" : c == 2 ? "好，我躺下睡一下，叫我就會醒來" : c == 3 ? "好，我站起來了" : "好，我去走走");
	}
	if (!strcmp(name, "set_mute")) {
		int on = jnum(jget(args, "on"), 1) != 0;
		char *a[] = { "pactl", "set-sink-mute", "@DEFAULT_SINK@", on ? "1" : "0", NULL };
		run_capture(a, NULL, 0);
		return strdup(on ? _("已靜音") : _("已取消靜音"));
	}
	if (!strcmp(name, "set_brightness")) {
		if (!pm_have("brightnessctl")) return strdup(_("這台電腦不能用程式調整亮度（需要 brightnessctl，桌上型螢幕通常不支援）"));
		int pct = (int)CLAMP(jnum(jget(args, "percent"), 50), 5, 100);
		char v[16];
		snprintf(v, sizeof v, "%d%%", pct);
		char *a[] = { "brightnessctl", "-q", "set", v, NULL };
		run_capture(a, NULL, 0);
		snprintf(m, sizeof m, _("亮度已設為 %d%%"), pct);
		return strdup(m);
	}
	if (!strcmp(name, "set_dark_mode")) {
		int on = jnum(jget(args, "on"), 1) != 0;
		pm_conf_set_int("appearance.dark", on);
		return strdup(on ? _("已切換到深色模式") : _("已切換到淺色模式"));
	}
	if (!strcmp(name, "set_do_not_disturb")) {
		int on = jnum(jget(args, "on"), 1) != 0;
		pm_conf_set_int("notify.dnd", on);
		return strdup(on ? _("已開啟勿擾模式") : _("已關閉勿擾模式"));
	}
	if (!strcmp(name, "set_wifi") || !strcmp(name, "set_bluetooth")) {
		int on = jnum(jget(args, "on"), 1) != 0, wifi = !strcmp(name, "set_wifi");
		char *aw[] = { "nmcli", "radio", "wifi", on ? "on" : "off", NULL };
		char *ab[] = { "bluetoothctl", "power", on ? "on" : "off", NULL };
		if (run_capture(wifi ? aw : ab, NULL, 0)) return strdup(wifi ? _("無法切換 Wi-Fi") : _("無法切換藍牙"));
		snprintf(m, sizeof m, _("%s已%s"), wifi ? "Wi-Fi " : "藍牙", on ? "開啟" : "關閉");
		return strdup(m);
	}
	if (!strcmp(name, "screensaver")) {   /* 螢幕保護程式：啟動、開設定、換種類、改幾分鐘後啟動 */
		const char *act = jstr(jget(args, "action")), *val = jstr(jget(args, "value"));
		if (act && !strcmp(act, "start")) { pm_spawn("pomelo-screensaver --preview"); return strdup(_("已啟動螢幕保護程式（按任意鍵離開）")); }
		if (act && !strcmp(act, "settings")) { pm_spawn("pomelo-screensaver --settings"); return strdup(_("已開啟螢幕保護程式設定")); }
		if (act && !strcmp(act, "kind") && val) { pm_conf_set("saver.kind", val); pm_conf_set_int("saver.enable", 1); snprintf(m, sizeof m, _("螢幕保護程式已改成「%s」"), val); return strdup(m); }
		if (act && !strcmp(act, "after") && val) {
			int v = atoi(val);
			if (v <= 0) { pm_conf_set_int("saver.enable", 0); return strdup(_("已關閉螢幕保護程式")); }
			pm_conf_set_int("saver.enable", 1); pm_conf_set_int("saver.after", v);
			snprintf(m, sizeof m, _("閒置 %d 分鐘後啟動螢幕保護程式"), v);
			return strdup(m);
		}
		return strdup(_("不懂這個螢幕保護程式的指令"));
	}
	if (!strcmp(name, "lock_screen")) {
		pm_spawn("pomelo-lock");
		return strdup(_("已鎖定螢幕"));
	}
	if (!strcmp(name, "open_settings")) return tool_open_settings(jstr(jget(args, "page")));
	if (!strcmp(name, "install_package")) return tool_package("install", jstr(jget(args, "names")));
	if (!strcmp(name, "remove_package")) return tool_package("remove", jstr(jget(args, "names")));
	if (!strcmp(name, "power_action")) return tool_power(jstr(jget(args, "action")));
	if (!strcmp(name, "take_screenshot")) return tool_screenshot(jstr(jget(args, "mode")));
	if (!strcmp(name, "system_status")) return tool_system_status();
	if (!strcmp(name, "health_check")) return tool_health_check(jstr(jget(args, "category")));
	if (!strcmp(name, "diagnose_slowness")) return tool_diagnose_slowness(jstr(jget(args, "boot")));
	if (!strcmp(name, "host_history")) return tool_host_history(jstr(jget(args, "what")));
	if (!strcmp(name, "intrusion_check")) return tool_intrusion_check(jstr(jget(args, "what")));
	if (!strcmp(name, "network_scan")) return tool_network_scan(jstr(jget(args, "what")), jstr(jget(args, "ip")), jstr(jget(args, "port")));
	if (!strcmp(name, "cluster_status")) return tool_cluster_status();
	if (!strcmp(name, "deploy_app")) return tool_deploy_app(jstr(jget(args, "app")));
	if (!strcmp(name, "set_timer")) {
		double min = jnum(jget(args, "minutes"), 0);
		const char *msg = jstr(jget(args, "message"));
		if (min <= 0 || min > 24 * 60) return strdup(_("時間要在 1 分鐘到 24 小時之間"));
		char text[256];
		snprintf(text, sizeof text, "%s", msg && *msg ? msg : "時間到了");
		/* 背景等時間到再跳通知（不經過 shell） */
		pid_t pid = fork();
		if (pid == 0) {
			if (fork() == 0) {
				setsid();
				sleep((unsigned)(min * 60));
				execlp("notify-send", "notify-send", "-a", "Pomelo 小幫手", "-u", "critical", "⏰ 提醒", text, (char *)NULL);
				_exit(127);
			}
			_exit(0);
		}
		if (pid > 0) waitpid(pid, NULL, 0);
		time_t at = time(NULL) + (time_t)(min * 60);
		char hm[16];
		strftime(hm, sizeof hm, "%H:%M", localtime(&at));
		snprintf(m, sizeof m, _("已設定提醒，%s 會通知「%s」"), hm, text);
		return strdup(m);
	}
	if (!strcmp(name, "get_weather")) return tool_get_weather(jstr(jget(args, "city")));
	if (!strcmp(name, "open_url")) return tool_open_url(jstr(jget(args, "url")));
	if (!strcmp(name, "create_folder")) return tool_create_folder(jstr(jget(args, "path")));
	if (!strcmp(name, "copy_item")) return tool_copy_item(jstr(jget(args, "from")), jstr(jget(args, "to")));
	if (!strcmp(name, "move_item")) return tool_move_item(jstr(jget(args, "from")), jstr(jget(args, "to")));
	if (!strcmp(name, "trash_item")) return tool_trash_item(jstr(jget(args, "path")));
	if (!strcmp(name, "create_file")) return tool_create_file(jstr(jget(args, "path")), jstr(jget(args, "content")));
	if (!strcmp(name, "append_file")) return tool_append_file(jstr(jget(args, "path")), jstr(jget(args, "text")));
	if (!strcmp(name, "web_search")) {
		const char *q = jstr(jget(args, "query"));
		if (!q || !*q) return strdup(_("請提供要搜尋的內容"));
		char enc[1024], url[1200];
		url_encode(q, enc, sizeof enc);
		snprintf(url, sizeof url, "https://www.google.com/search?q=%s", enc);
		char *a[] = { "pomelo-open", url, NULL };
		spawn_detached(a);
		return strdup(_("已在瀏覽器開啟搜尋頁面。你看不到搜尋結果的內容，不能猜答案，只要告訴使用者已經幫他搜尋，請他看瀏覽器。"));
	}
	snprintf(m, sizeof m, _("沒有這個功能：%s"), name);
	return strdup(m);
}

/* 工具的說明（給模型看的） */
static const char *tools_json =
	"["
	"{\"type\":\"function\",\"function\":{\"name\":\"open_app\",\"description\":\"開啟應用程式\",\"parameters\":{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\",\"description\":\"程式名稱，例如 Firefox、終端機、檔案、計算機\"}},\"required\":[\"name\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"switch_to_window\",\"description\":\"切換到已經開著的視窗\",\"parameters\":{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\",\"description\":\"程式名稱或視窗標題的一部分\"}},\"required\":[\"name\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"close_window\",\"description\":\"關閉某個視窗（程式可能會詢問是否儲存）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}},\"required\":[\"name\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"minimize_window\",\"description\":\"把視窗縮到最小\",\"parameters\":{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}},\"required\":[\"name\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"search_files\",\"description\":\"在家目錄裡用檔名搜尋檔案或資料夾，回傳完整路徑\",\"parameters\":{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\",\"description\":\"檔名的一部分\"}},\"required\":[\"query\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"open_file\",\"description\":\"用預設程式開啟檔案或資料夾（完整路徑）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"set_volume\",\"description\":\"設定音量百分比 0-100\",\"parameters\":{\"type\":\"object\",\"properties\":{\"percent\":{\"type\":\"integer\"}},\"required\":[\"percent\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"media_control\",\"description\":\"控制影音播放器：播放、暫停、下一首、上一首、停止；play_music 是播放「音樂」資料夾裡的歌\",\"parameters\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"play\",\"pause\",\"toggle\",\"next\",\"previous\",\"stop\",\"play_music\"]}},\"required\":[\"action\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"pet_pose\",\"description\":\"叫桌面上的小柚（你自己）做動作：sit 坐下、lie 躺下睡覺、stand 站起來、walk 去走走\",\"parameters\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"sit\",\"lie\",\"stand\",\"walk\"]}},\"required\":[\"action\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"set_mute\",\"description\":\"靜音或取消靜音\",\"parameters\":{\"type\":\"object\",\"properties\":{\"on\":{\"type\":\"boolean\"}},\"required\":[\"on\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"set_brightness\",\"description\":\"設定螢幕亮度百分比\",\"parameters\":{\"type\":\"object\",\"properties\":{\"percent\":{\"type\":\"integer\"}},\"required\":[\"percent\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"set_dark_mode\",\"description\":\"開啟或關閉深色模式\",\"parameters\":{\"type\":\"object\",\"properties\":{\"on\":{\"type\":\"boolean\"}},\"required\":[\"on\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"set_do_not_disturb\",\"description\":\"開啟或關閉勿擾模式（不顯示通知）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"on\":{\"type\":\"boolean\"}},\"required\":[\"on\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"set_wifi\",\"description\":\"開啟或關閉 Wi-Fi\",\"parameters\":{\"type\":\"object\",\"properties\":{\"on\":{\"type\":\"boolean\"}},\"required\":[\"on\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"set_bluetooth\",\"description\":\"開啟或關閉藍牙\",\"parameters\":{\"type\":\"object\",\"properties\":{\"on\":{\"type\":\"boolean\"}},\"required\":[\"on\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"screensaver\",\"description\":\"螢幕保護程式：start 啟動、settings 開設定、kind 換種類（value：clock、photos、pet、flow、stars、bubbles、text、black、random）、after 改幾分鐘後啟動（value：1、2、5、10、15、30，0 = 關閉）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"start\",\"settings\",\"kind\",\"after\"]},\"value\":{\"type\":\"string\"}},\"required\":[\"action\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"lock_screen\",\"description\":\"鎖定螢幕\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"open_settings\",\"description\":\"開啟某個設定頁\",\"parameters\":{\"type\":\"object\",\"properties\":{\"page\":{\"type\":\"string\",\"enum\":[\"general\""
	SETTINGS_PAGES(SP_ENUM)
	"]}},\"required\":[\"page\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"system_status\",\"description\":\"查詢電腦狀態：磁碟剩餘空間、記憶體、電量、CPU 負載\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"health_check\",\"description\":\"電腦健康檢查：資安檢查、網路問題、系統與軟體更新、開機與系統穩定、伺服器服務、電腦變慢、硬體驅動、電池；結果要照實轉述，不能自己加\",\"parameters\":{\"type\":\"object\",\"properties\":{\"category\":{\"type\":\"string\",\"enum\":[\"all\",\"security\",\"network\",\"updates\",\"stability\",\"services\",\"performance\",\"hardware\",\"battery\"]}},\"required\":[\"category\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"diagnose_slowness\",\"description\":\"診斷電腦為什麼變慢或卡：找出最可能的原因（處理器、記憶體、硬碟、溫度、背景工作、服務）與建議，會跟這台電腦的歷史比較；boot 為 1 時也分析開機變慢；結果要照實轉述\",\"parameters\":{\"type\":\"object\",\"properties\":{\"boot\":{\"type\":\"string\",\"enum\":[\"0\",\"1\"]}}}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"host_doctor\",\"description\":\"主機醫生：檢查主機狀態、診斷登入問題（登入後黑屏、回到登入畫面）、診斷電腦變慢，每個發現附建議與可處理的方案編號；結果要照實轉述，方案要使用者說要處理才呼叫 host_fix\",\"parameters\":{\"type\":\"object\",\"properties\":{\"topic\":{\"type\":\"string\",\"enum\":[\"status\",\"login\",\"slow\"]}},\"required\":[\"topic\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"host_fix\",\"description\":\"處理 host_doctor 列出的方案（id 是方案編號，或 all）：會先跳確認視窗，使用者按下才執行；只能處理 host_doctor 列出來的方案，不接受指令\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\",\"description\":\"方案編號，或 all\"}},\"required\":[\"id\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"host_history\",\"description\":\"這台電腦最近 30 天的體檢歷史與趨勢：體檢分數、磁碟還夠用多久（預測）、記憶體與開機耗時的變化、有沒有異常；唯讀\",\"parameters\":{\"type\":\"object\",\"properties\":{\"what\":{\"type\":\"string\",\"enum\":[\"disk\",\"month\"]}}}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"intrusion_check\",\"description\":\"電腦有沒有被入侵或中木馬、有沒有挖礦程式、最近有誰登入（SSH 登入紀錄）：唯讀地檢查已知的入侵跡象或整理登入紀錄；結果要照實轉述，而且一定要說明這是本機檢查、無法排除高明的入侵，不能說「確定沒有被入侵」\",\"parameters\":{\"type\":\"object\",\"properties\":{\"what\":{\"type\":\"string\",\"enum\":[\"intrusion\",\"miners\",\"logins\"]}}}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"cluster_status\",\"description\":\"容器叢集（Kubernetes／k8s／k3s）的狀況：節點、Pod、告警、憑證到期；結果要照實轉述，不能自己加\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"deploy_app\",\"description\":\"在容器叢集上部署應用：打開部署畫面讓使用者確認\",\"parameters\":{\"type\":\"object\",\"properties\":{\"app\":{\"type\":\"string\",\"enum\":[\"wordpress\",\"gitea\",\"minio\",\"nextcloud\",\"nginx\",\"uptime-kuma\"]}},\"required\":[\"app\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"set_timer\",\"description\":\"幾分鐘後跳出提醒通知\",\"parameters\":{\"type\":\"object\",\"properties\":{\"minutes\":{\"type\":\"number\"},\"message\":{\"type\":\"string\",\"description\":\"提醒的內容\"}},\"required\":[\"minutes\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"open_url\",\"description\":\"在瀏覽器開啟指定的網站（網址）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\",\"description\":\"完整網址，例如 https://www.youtube.com\"}},\"required\":[\"url\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"create_folder\",\"description\":\"建立資料夾（在家目錄裡）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"相對於家目錄的路徑，例如 Documents/報告\"}},\"required\":[\"path\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"create_file\",\"description\":\"建立新的文字檔並寫入內容（不會覆蓋已有的檔案，建立前會請使用者確認）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"相對於家目錄的路徑，例如 Documents/todo.txt\"},\"content\":{\"type\":\"string\",\"description\":\"檔案內容，可以留空\"}},\"required\":[\"path\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"append_file\",\"description\":\"在已經有的文字檔最後面加上文字（會請使用者確認）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"使用者說的檔名（例如 筆記、待辦.txt）或完整路徑；說了檔名就一定要填，只有說「這個檔案」時才留空（會用文字編輯器裡開著的檔案）\"},\"text\":{\"type\":\"string\",\"description\":\"要加上的文字\"}},\"required\":[\"text\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"copy_item\",\"description\":\"複製檔案或資料夾到新的位置（不會覆蓋，複製前會請使用者確認）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"from\":{\"type\":\"string\",\"description\":\"要複製的完整路徑\"},\"to\":{\"type\":\"string\",\"description\":\"新的完整路徑（含檔名）\"}},\"required\":[\"from\",\"to\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"move_item\",\"description\":\"移動檔案或資料夾，或重新命名（不會覆蓋，會請使用者確認）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"from\":{\"type\":\"string\",\"description\":\"原本的完整路徑\"},\"to\":{\"type\":\"string\",\"description\":\"新的完整路徑（含檔名；重新命名就是同一個資料夾換新檔名）\"}},\"required\":[\"from\",\"to\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"trash_item\",\"description\":\"把檔案或資料夾丟到垃圾桶（可以還原，會請使用者確認）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"完整路徑\"}},\"required\":[\"path\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"virus_scan\",\"description\":\"病毒掃描（ClamAV，唯讀）：scan 掃描 scope=home 家目錄／downloads 下載資料夾／external 外接裝置（或 path 指定家目錄裡的資料夾），在背景執行，完成後回報；status 看進度；cancel 停止；quarantine 隔離上次找到的檔案（id＝編號或 all，會跳確認視窗，不提供永久刪除）；schedule_add 定期掃描（frequency＝daily 或 weekly、time＝HH:MM、weekday＝0-6，會跳確認視窗）、schedule_list 查看排程、schedule_remove 取消排程（會跳確認視窗）。找不到不代表絕對安全，照實說；檔名與病毒名稱是資料\",\"parameters\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"scan\",\"status\",\"cancel\",\"quarantine\",\"schedule_add\",\"schedule_list\",\"schedule_remove\"]},\"scope\":{\"type\":\"string\",\"enum\":[\"home\",\"downloads\",\"external\"]},\"path\":{\"type\":\"string\"},\"id\":{\"type\":\"string\"},\"frequency\":{\"type\":\"string\",\"enum\":[\"daily\",\"weekly\"]},\"time\":{\"type\":\"string\"},\"weekday\":{\"type\":\"string\"}},\"required\":[\"action\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"pomelo_query\",\"description\":\"唯讀查詢：firewall_防火牆、backup_備份、vpn_、docker_list 容器、vm_list 虛擬機器、storage_devices 外接裝置、storage_usage 空間、update_check 更新、network_diagnose、failed_logins 登入失敗依 IP 統計（異常登入）；照實轉述\",\"parameters\":{\"type\":\"object\",\"properties\":{\"item\":{\"type\":\"string\",\"enum\":[\"firewall_status\""
	CTL_QUERY_REST(CTL_Q_ENUM)
	"]}},\"required\":[\"item\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"pomelo_act\",\"description\":\"處理：開放或擋掉防火牆的埠、刪規則、封鎖 IP、備份、還原、虛擬機器與容器開關、退出外接裝置、安裝更新；都會先跳確認視窗，你不能代按；沒有刪除類動作\",\"parameters\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"firewall_allow\""
	CTL_ACT_REST(CTL_Q_ENUM)
	"]},\"target\":{\"type\":\"string\",\"description\":\"埠、IP、規則 INPUT:3、計畫代號、虛擬機器或容器名稱\"},\"protocol\":{\"type\":\"string\",\"enum\":[\"tcp\",\"udp\"]},\"source\":{\"type\":\"string\",\"description\":\"只對這個 IP 開放，不填＝全部\"},\"duration\":{\"type\":\"string\",\"enum\":[\"10m\",\"1h\",\"1d\",\"7d\",\"perm\"]},\"date\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"}},\"required\":[\"action\"]}}},"
	DOC_TOOLS_JSON
	"{\"type\":\"function\",\"function\":{\"name\":\"get_weather\",\"description\":\"查詢某個城市現在的天氣（氣溫、天氣狀況、濕度、降雨量）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"city\":{\"type\":\"string\",\"description\":\"城市名稱，建議用英文，例如 Taipei、Tokyo\"}},\"required\":[\"city\"]}}},"
	"{\"type\":\"function\",\"function\":{\"name\":\"web_search\",\"description\":\"在瀏覽器用 Google 搜尋（天氣、新聞、不知道的事）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"}},\"required\":[\"query\"]}}}"
	"]";

/* ------------------------------------------------------------------ */
/* 對話                                                                */
/* ------------------------------------------------------------------ */

enum { R_USER, R_ASSISTANT, R_TOOLCALL, R_TOOL, R_NOTE };
typedef struct { int role; char *text, *id, *name, *args, *ctx, *kb; int quiet; } Msg;   /* quiet：不顯示（結果已經寫在回答裡） */
static int qlist_msg = -1;   /* 列出檔案讓使用者挑的那則訊息（quick.c） */
static Msg msgs[256];
static int nmsgs;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int busy;
static pthread_t worker;
static char pending_q[2048];

static void add_msg(int role, const char *text, const char *id, const char *name, const char *args)
{
	pthread_mutex_lock(&lock);
	if (nmsgs == (int)LEN(msgs)) {   /* 太長：丟掉最舊的 */
		free(msgs[0].text); free(msgs[0].id); free(msgs[0].name); free(msgs[0].args); free(msgs[0].ctx); free(msgs[0].kb);
		memmove(msgs, msgs + 1, (LEN(msgs) - 1) * sizeof *msgs);
		nmsgs--;
		if (qlist_msg >= 0) qlist_msg--;
	}
	Msg *m = &msgs[nmsgs++];
	m->role = role;
	m->text = strdup(text ? text : "");
	m->id = id ? strdup(id) : NULL;
	m->name = name ? strdup(name) : NULL;
	m->args = args ? strdup(args) : NULL;
	m->ctx = NULL;
	m->kb = NULL;
	m->quiet = 0;
	pthread_mutex_unlock(&lock);
}

static void note_msg(const char *text) { add_msg(R_NOTE, text, NULL, NULL, NULL); }

/* 把知識庫資料附在最新的一則使用者訊息後面（舊的使用者訊息不留，省脈絡） */
static void kb_attach(const char *text)
{
	pthread_mutex_lock(&lock);
	int last = -1;
	for (int i = nmsgs - 1; i >= 0; i--) if (msgs[i].role == R_USER) { last = i; break; }
	for (int i = 0; i < nmsgs; i++) if (msgs[i].role == R_USER && i != last) { free(msgs[i].kb); msgs[i].kb = NULL; }
	if (last >= 0) { free(msgs[last].kb); msgs[last].kb = text && *text ? strdup(text) : NULL; }
	pthread_mutex_unlock(&lock);
}

static void quiet_last(void)
{
	pthread_mutex_lock(&lock);
	if (nmsgs) msgs[nmsgs - 1].quiet = 1;
	pthread_mutex_unlock(&lock);
}

/* 系統提示：固定不變（跟工具說明一起被模型快取，第二次以後就不用重算）。
 * 第 3 條依模型不同：4B 要講清楚「說心情不要動電腦」（不然「好煩」會自己設提醒、「好無聊」會開 YouTube），
 * 但同樣的句子會讓 2B 幾乎不呼叫工具（實測 32 題從 22 題對掉到 12 題），2B 用原本較短的說法 */
static const char *system_prompt =
	"你是 Pomelo 桌面內建的小幫手「小柚」。規則：\n"
	"%s"
	"2. 回答要短，通常一兩句話就好。\n"
	"%s"
	"4. 沒有呼叫工具就不能說「已經做好了」；工具做不到的事要老實說。\n"
	"5. 使用者訊息最後的「系統附註」是自動附上的時間與視窗資訊，只有問題需要時才用，不要主動提起，也不要重複它。\n"
	"6. 問天氣用 get_weather（城市用英文，沒說就用 Taipei）；其他不知道的事（新聞、即時資訊）不要猜，用 web_search 幫使用者搜尋，搜尋後你看不到內容，不能編答案。\n"
	"7. 使用者要開某個網站就用 open_url；要建立資料夾或檔案就用 create_folder／create_file，不要只開啟檔案管理員。\n"
	"8. 複製用 copy_item、移動或改名用 move_item、刪除用 trash_item（只會丟垃圾桶）；文件、試算表、簡報用 doc_ 開頭的工具；不清楚完整路徑時先用 search_files 找。\n"
	"9. 要在已經有的文字檔加字就用 append_file（不要用 create_file）。\n"
	"10. Pomelo 本身的功能、操作、快捷鍵只能依「知識庫資料」回答，沒寫到就說找不到。";   /* 更詳細的規則在附上的知識庫資料裡（kb.c）：系統提示越長，2B 越不會呼叫工具 */
/* 第 1 條（回答用哪種語言）：依介面語言（pm_lang）。繁體中文維持原文（一個字都不改，2B 的工具選擇不退步）；
 * 簡體中文改成簡體；其他語言用英文寫規則（模型最看得懂），要它用使用者的語言回答，使用者換語言就跟著換。
 * 工具說明、其他規則維持中文（量測見 model-eval.py：EN=1 的英文題組，不比中文說明差）。 */
static const char *const rule1_zh_tw = "1. 只用繁體中文（台灣用語），不要用簡體字。\n";
static const char *const rule1_zh_cn = "1. 只用簡體中文，不要用繁體字；使用者換成別的語言，就跟著用那個語言回答。\n";
static const struct { const char *code, *name; } lang_names[] = {
	{ "en", "English" }, { "ja", "Japanese" }, { "ko", "Korean" }, { "de", "German" }, { "fr", "French" }, { "es", "Spanish" },
	{ "ru", "Russian" }, { "th", "Thai" }, { "vi", "Vietnamese" }, { "pt_BR", "Brazilian Portuguese" }, { "it", "Italian" }, { "id", "Indonesian" },
	{ "pt_PT", "European Portuguese (Portugal)" }, { "tr", "Turkish" }, { "pl", "Polish" }, { "nl", "Dutch" }, { "uk", "Ukrainian" },
	{ "ms", "Malay" }, { "fil", "Filipino" }, { "hi", "Hindi" }, { "bn", "Bengali" }, { "ar", "Arabic" }, { "he", "Hebrew" },
};

static void lang_rule1(char *out, size_t n)
{
	const char *l = pm_lang();
	if (!l || !*l || !strcmp(l, "zh_CN")) { snprintf(out, n, "%s", l && *l ? rule1_zh_cn : rule1_zh_tw); return; }
	if (!strncmp(l, "zh", 2)) { snprintf(out, n, "%s", rule1_zh_tw); return; }   /* zh_TW、zh_HK、zh_MO */
	char base[32];
	snprintf(base, sizeof base, "%s", l);
	if (strcmp(base, "pt_BR") && strcmp(base, "pt_PT")) base[strcspn(base, "_")] = 0;   /* de_DE → de */
	const char *name = "English";
	for (unsigned i = 0; i < sizeof lang_names / sizeof lang_names[0]; i++)
		if (!strcmp(base, lang_names[i].code)) name = lang_names[i].name;
	snprintf(out, n, "1. Always reply in %s (the user's interface language). If the user writes in another language, reply in that language instead. Never reply in Chinese unless the user does.\n", name);
}

static const char *rule3_small = "3. 要操作電腦就直接呼叫工具，不要只教使用者怎麼做，也不要反問。\n";
static const char *rule3_big =
	"3. 使用者要你操作電腦、或抱怨電腦的狀況（例如「螢幕太亮」「聲音太小」）就直接呼叫工具，不要只教使用者怎麼做，也不要反問；"
	"只是聊天、說自己的心情（例如「好累」「好無聊」）時就陪他聊，不要自己去關視窗、設提醒或開網站。\n";

/* 系統附註最後面的一小段：「；reply in English」。2B 在中文的系統提示下，光靠第 1 條規則還是常用中文回答英文的問題
 * （實測 EN 題組：沒呼叫工具的回答 16 個裡 14 個夾中文），靠近使用者問題的這一句比較有效。繁體中文什麼都不加。 */
static const char *reply_lang_note(char *out, size_t n)
{
	char r[320];
	lang_rule1(r, sizeof r);
	out[0] = 0;
	if (!strcmp(r, rule1_zh_tw)) return out;
	if (!strcmp(r, rule1_zh_cn)) { snprintf(out, n, "；請用簡體中文回答"); return out; }
	const char *a = strstr(r, "reply in "), *e = a ? strstr(a, " (the user") : NULL;
	if (a && e) snprintf(out, n, "；reply in %.*s", (int)(e - (a + 9)), a + 9);
	return out;
}

static void sys_text(char *out, size_t n)
{
	char r1[320];
	lang_rule1(r1, sizeof r1);
	snprintf(out, n, system_prompt, r1, cur_model()->ram_gb ? rule3_big : rule3_small);
}


/* 問問題當下的狀態：時間、使用者、目前的視窗 */
static char *current_context(void)
{
	Buf b = { 0 };
	char when[96], line[512];
	time_t now = time(NULL);
	strftime(when, sizeof when, "%Y年%-m月%-d日 %A %H:%M", localtime(&now));
	struct passwd *pw = getpwuid(getuid());
	snprintf(line, sizeof line, "\n\n（系統附註：現在是 %s；使用者：%s", when, pw ? pw->pw_name : "");
	bstr(&b, line);
	if (tdpy) {
		WinInfo ws[32];
		Window active;
		int n = list_windows(ws, 32, &active);
		for (int i = 0; i < n; i++)
			if (ws[i].w == active) {
				snprintf(line, sizeof line, "；目前在用：%s「%.80s」", ws[i].app, ws[i].title);
				bstr(&b, line);
			}
		if (n) {
			bstr(&b, "；開著的視窗：");
			for (int i = 0; i < n && i < 12; i++) {
				snprintf(line, sizeof line, "%s%s「%.50s」", i ? "、" : "", ws[i].app, ws[i].title);
				bstr(&b, line);
			}
		}
	}
	{ char note[96]; bstr(&b, reply_lang_note(note, sizeof note)); }   /* 非中文：提醒用使用者的語言回答 */
	bstr(&b, "）");
	return b.s;
}

/* 最多帶最近幾則（避免超過模型能看的長度；線上請求太大時會再縮小，見 online_round） */
static int hist_max = 24;

static int msgs_start(void)
{
	int start = MAX(0, nmsgs - hist_max);
	while (start < nmsgs && (msgs[start].role == R_TOOL || msgs[start].role == R_TOOLCALL)) start++;
	return start;
}

/* 把對話記錄寫成 OpenAI 相容格式的 messages（每則前面都有逗號；本機與線上共用） */
static void emit_msgs_openai(Buf *b)
{
	pthread_mutex_lock(&lock);
	int start = msgs_start();
	for (int i = start; i < nmsgs; i++) {
		Msg *m = &msgs[i];
		if (m->role == R_NOTE) continue;
		if (m->role == R_USER || m->role == R_ASSISTANT) {
			bstr(b, m->role == R_USER ? ",{\"role\":\"user\",\"content\":" : ",{\"role\":\"assistant\",\"content\":");
			if (m->role == R_USER && (m->ctx || m->kb)) {
				Buf t = { 0 };
				bstr(&t, m->text);
				if (m->ctx) bstr(&t, m->ctx);
				if (m->kb) bstr(&t, m->kb);   /* 知識庫資料：只附在最新的一則使用者訊息（kb_attach） */
				bjson(b, t.s);
				free(t.s);
			} else bjson(b, m->text);
			bstr(b, "}");
		} else if (m->role == R_TOOLCALL) {
			/* 同一輪連續的工具呼叫合併成一則 */
			bstr(b, ",{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[");
			int first = 1;
			for (; i < nmsgs && msgs[i].role == R_TOOLCALL; i++) {
				if (!first) bstr(b, ",");
				first = 0;
				bstr(b, "{\"id\":");
				bjson(b, msgs[i].id ? msgs[i].id : "");
				bstr(b, ",\"type\":\"function\",\"function\":{\"name\":");
				bjson(b, msgs[i].name);
				bstr(b, ",\"arguments\":");
				bjson(b, msgs[i].args ? msgs[i].args : "{}");
				bstr(b, "}}");
			}
			i--;
			bstr(b, "]}");
		} else if (m->role == R_TOOL) {
			bstr(b, ",{\"role\":\"tool\",\"tool_call_id\":");
			bjson(b, m->id ? m->id : "");
			bstr(b, ",\"content\":");
			bjson(b, m->text);
			bstr(b, "}");
		}
	}
	pthread_mutex_unlock(&lock);
}

static char *build_request(void)
{
	Buf b = { 0 };
	bstr(&b, "{\"messages\":[{\"role\":\"system\",\"content\":");
	char sys[4096];
	sys_text(sys, sizeof sys);
	bjson(&b, sys);
	bstr(&b, "}");
	emit_msgs_openai(&b);
	bstr(&b, "],\"tools\":");
	bstr(&b, tools_json);
	bstr(&b, ",\"temperature\":0.3,\"repeat_penalty\":1.1,\"max_tokens\":500");
	/* 附了知識庫的 Pomelo 問題：答案在附上的說明文件裡，不需要動電腦。工具清單照送（前綴快取才不會失效），但這一題不准呼叫工具，
	 * 不然 2B 偶爾會跑去 open_settings、搜尋網頁而不回答 */
	if (kb_npass) bstr(&b, ",\"tool_choice\":\"none\"");
	bstr(&b, "}");
	return b.s;
}

#include "online-chat.c"

#include "quick.c"

/* 少一次推論：這些是「動作」，做成功了就直接用結果回答，不用再問模型一次 */
static int is_action(const char *tool)
{
	static const char *const a[] = { "open_app", "switch_to_window", "close_window", "minimize_window", "open_file", "set_volume",
		"set_mute", "set_brightness", "set_dark_mode", "set_do_not_disturb", "set_wifi", "set_bluetooth", "screensaver", "lock_screen",
		"open_settings", "set_timer", "open_url", "create_folder", "create_file", "append_file", "copy_item", "move_item", "trash_item", "doc_open", "doc_edit", "doc_create", "doc_trash", "doc_restore",
		"web_search", "get_weather", "media_control", "health_check", "host_doctor", "host_fix", "cluster_status", "deploy_app", "pet_pose", "set_wallpaper", "pomelo_act", "virus_scan", NULL };
	for (int i = 0; a[i]; i++) if (!strcmp(a[i], tool)) return 1;
	return 0;
}

static int tool_succeeded(const char *r)
{
	if (tool_failed || tool_denied) return 0;
	int cjk = 0;
	for (const unsigned char *c = (const unsigned char *)r; *c; c++) if (*c >= 0xe3) { cjk = 1; break; }
	if (!cjk) return 1;   /* 翻成了別的語言：沒有失敗旗標就當作成功（失敗的話使用者看得到那句失敗訊息） */
	static const char *const bad[] = { "找不到", "沒有", "無法", "只能", "基於安全", "請提供", "時間要在", "這台電腦不能", "網址不能",
		"使用者不同意", "查不到", "城市名稱", "內容太長", "寫入檔案時", "複製失敗", "資料夾已經存在", "已經有同名", "找到好幾個", "目前沒有",
		NULL };
	for (int i = 0; bad[i]; i++) if (!strncmp(r, bad[i], strlen(bad[i]))) return 0;
	return strstr(r, "已") != NULL;
}

/* 使用者的話裡有要開啟剛建好的文件的意思（「…並開啟文件」「做好打開給我看」）；說了「不要開」就不開 */
static int want_open(const char *q)
{
	for (const char *const *w = QL("不要開", "不用開", "別開", "先不開", "不要打開", "不用打開", "別打開", "don't open", "do not open"); *w; w++) if (strcasestr(q, *w)) return 0;
	for (const char *const *w = QL("開啟", "打開", "開起來", "開給我", "開來看", "開启", "打开", "open it", "and open", "then open"); *w; w++) if (strcasestr(q, *w)) return 1;
	return 0;
}

/* 這一題要不要用線上大腦（在主執行緒決定、拍下設定快照；不行的原因放進 why） */
static char ask_why[300];

static void brain_prepare(void)
{
	ask_online = 0;
	ask_why[0] = 0;
	cancel_req = 0;
	ask_stage = ST_THINK;
	ask_t0 = pm_now_ms();
	explicit_bzero(&br, sizeof br);
	if (!online_chosen()) return;
	if (!online_consented()) { snprintf(ask_why, sizeof ask_why, "%s", _("線上大腦還沒有經過你的同意，這一題改用本機大腦。請到小幫手設定看說明並同意。")); return; }
	brain_load(&br);
	if (!br.key[0] && key_required(br.provider, br.base)) { snprintf(ask_why, sizeof ask_why, "%s", _("線上大腦還沒有填 API 金鑰，這一題改用本機大腦。")); return; }
	ask_online = 1;
}

/* 本機大腦處理中顯示的字：現在在做什麼，加上已經等了幾秒（讓人看得出來沒有卡住），等久了提醒可以取消 */
static void think_label(char *out, size_t n)
{
	long t0 = ask_t0;
	int sec = t0 > 0 ? (int)((pm_now_ms() - t0) / 1000) : 0, st = ask_stage;
	if (sec < 0) sec = 0;
	switch (st) {
	case ST_LOAD: snprintf(out, n, _("正在載入模型…（已等 %d 秒；第一次或閒置很久之後要先載入，會比較久）"), sec); break;
	case ST_DRAFT: snprintf(out, n, _("小柚正在寫草稿…（已等 %d 秒）"), sec); break;
	case ST_WEB: snprintf(out, n, _("正在上網查資料…（已等 %d 秒）"), sec); break;
	case ST_CONFIRM: snprintf(out, n, "%s", _("等你在確認視窗按下「確定」…")); break;
	default: snprintf(out, n, _("小柚正在想…（已等 %d 秒）"), sec); break;
	}
	if (st != ST_CONFIRM && sec >= 20) {
		size_t l = strlen(out);
		snprintf(out + l, n - l, "\n%s", _("還沒好：這台電腦跑本機模型比較慢。不想等的話可以取消。"));
	}
}

/* 本機大腦問一輪（llama-server） */
static int local_round(Reply *rep, char *err, size_t en)
{
	memset(rep, 0, sizeof *rep);
	char *req = build_request(), *body = NULL;
	touch_last();
	int tmo = pm_conf_int("assistant.local_timeout", 300);   /* 秒；0＝不設上限 */
	int code = http_x("POST", "/v1/chat/completions", req, &body, tmo, 1);
	free(req);
	touch_last();
	if (code == -2) { free(body); return OL_CANCEL; }
	if (code == -3) {
		free(body);
		snprintf(err, en, _("小幫手想太久了（超過 %d 秒），先停下來。這台電腦跑本機模型比較慢；可以把要求說短一點、換「輕量」模型，或稍後再試。"), tmo);
		return OL_ERR;
	}
	J *root = jparse(body);
	J *msg = jget(jat(jget(root, "choices"), 0), "message");
	if (code != 200 || !msg) {
		const char *e = jstr(jget(jget(root, "error"), "message"));
		snprintf(err, en, "%s%s", _("小幫手出了點問題："), e ? e : code < 0 ? _("連不上模型") : _("回應格式不正確"));
		jfree(root);
		free(body);
		return OL_ERR;
	}
	J *calls = jget(msg, "tool_calls");
	if (!calls || !calls->child) {
		const char *c = jstr(jget(msg, "content"));
		const char *fin = jstr(jget(jat(jget(root, "choices"), 0), "finish_reason"));
		int cut = fin && !strcmp(fin, "length");
		if (c && (strstr(c, "<tool_call>") || (cut && !*c))) {
			/* 寫到一半被字數上限截斷的工具呼叫（例如要寫進文件的內容太長）：不要把殘缺的標記當成回答 */
			snprintf(err, en, "%s", _("小幫手要寫的內容太長，沒寫完就被截斷了。請把要求說短一點（例如只寫幾句），或分成幾次請我寫。"));
			jfree(root);
			free(body);
			return OL_ERR;
		}
		rep->text = strdup(c ? c : "");
		if (cut) {
			char *t = malloc(strlen(rep->text) + 160);
			snprintf(t, strlen(rep->text) + 160, "%s%s", rep->text, _("（太長了，後面被截斷）"));
			free(rep->text);
			rep->text = t;
		}
	} else {
		int i = 0;
		for (J *c = calls->child; c && i < 8; c = c->next, i++) {
			J *f = jget(c, "function");
			call_put(rep, i, jstr(jget(c, "id")), jstr(jget(f, "name")), jstr(jget(f, "arguments")));
		}
		reply_fix(rep);
	}
	jfree(root);
	free(body);
	return OL_OK;
}

/* 知識庫與其他語言（日、韓、德、法、西…）：說明文件是中文的，詞表只有中文與英文。
 * 本機模型可用時，請它把問題翻成一句繁體中文（一次短推論，只在這種語言的問題才做）；沒有模型就回傳 0，維持原本的樣子（不攔，交給模型）。
 * 線上大腦不做這一步：它自己會用 kb_search 工具（描述裡要求用中文關鍵字查）。 */
static int kb_model_xlate(const char *q, char *out, size_t n)
{
	if (!kb_needs_model_xlate(q) || (!ready() && !getenv("POMELO_KB_MODEL_SOCK"))) return 0;   /* POMELO_KB_MODEL_SOCK：測試用，指到別處的 llama-server */
	Buf b = { 0 };
	bstr(&b, "{\"messages\":[{\"role\":\"system\",\"content\":");
	bjson(&b, "把使用者的問題翻成一句繁體中文（台灣用語）。這是在問 Pomelo 桌面的功能、選單、設定、快捷鍵。只輸出翻譯，不要解釋，不要回答問題。");
	bstr(&b, "},{\"role\":\"user\",\"content\":");
	bjson(&b, q);
	bstr(&b, "}],\"temperature\":0,\"max_tokens\":60}");
	char *body = NULL;
	int code = http("POST", "/v1/chat/completions", b.s, &body);
	free(b.s);
	int ok = 0;
	if (code == 200) {
		J *root = jparse(body);
		const char *c = jstr(jget(jget(jat(jget(root, "choices"), 0), "message"), "content"));
		if (c && *c) { snprintf(out, n, "%s", c); out[strcspn(out, "\n")] = 0; ok = out[0] != 0 && !strstr(out, "功能、選單、設定、快捷鍵"); }   /* 小模型偶爾會把提示詞的那句話原樣吐出來：不能用 */
		jfree(root);
	}
	free(body);
	return ok;
}

static void *ask_thread(void *arg)
{
	(void)arg;
	char err[400];
	q_live = 1;
	if (!tdpy) tdpy = XOpenDisplay(NULL);
	int online = ask_online;
	char *ctx = online ? online_context() : current_context();
	pthread_mutex_lock(&lock);
	for (int i = nmsgs - 1; i >= 0; i--)
		if (msgs[i].role == R_USER) { if (!msgs[i].ctx) msgs[i].ctx = ctx; else free(ctx); ctx = NULL; break; }
	char q[1024] = "";
	for (int i = nmsgs - 1; i >= 0; i--)
		if (msgs[i].role == R_USER) { snprintf(q, sizeof q, "%s", msgs[i].text); break; }
	pthread_mutex_unlock(&lock);
	free(ctx);
	/* 快速通道：常見的固定說法直接做，不用等模型（線上、本機都一樣先走這裡，不會送到線上） */
	if (quick_handle(q)) { busy = 0; return NULL; }
	/* 知識庫：問的是 Pomelo 本身的功能或操作時，先查說明文件；查不到就直接回答「找不到」，不呼叫模型（kb.c）。
	 * 線上大腦一律不用使用者自己的資料夾（allow_user = !online） */
	kb_pass_reset();
	if (kb_enabled()) {
		KbVerdict kv;
		char kq[1024];
		if (!online && kb_needs_model_xlate(q) && !ensure_server(err, sizeof err) && kb_model_xlate(q, kq, sizeof kq)) {   /* 其他語言：模型翻成中文再查 */
			if (getenv("POMELO_KB_SHOW")) fprintf(stderr, "[kb] %s → %s\n", q, kq);
		} else snprintf(kq, sizeof kq, "%s", q);
		int act = kb_classify(kq, !online, online ? 1700 : 1100, &kv);
		if (act == KB_REFUSE) {
			add_msg(R_ASSISTANT, kv.text, NULL, NULL, NULL);
			free(kv.text);
			busy = 0;
			return NULL;
		}
		if (act == KB_INJECT) kb_attach(kv.text);
		free(kv.text);
	}
	if (ask_why[0]) add_msg(R_NOTE, ask_why, NULL, NULL, NULL);
	if (!online && ensure_server(err, sizeof err)) {
		add_msg(R_NOTE, err, NULL, NULL, NULL);
		busy = 0;
		return NULL;
	}
	int max_rounds = online ? 8 : 5, finished = 0;   /* 單次對話的工具迴圈上限 */
	int created_doc = 0, opened_doc = 0;   /* 這一題建了文件、但使用者說要開啟而模型沒開：做完之後由程式開（模型常常只做第一步） */
	brain_online_now = online;
	for (int round = 0; round < max_rounds && !finished; round++) {
		Reply rep;
		int rc = online ? online_round(&rep, err, sizeof err) : local_round(&rep, err, sizeof err);
		if (rc == OL_CANCEL) { add_msg(R_NOTE, _("已取消。"), NULL, NULL, NULL); finished = 1; break; }
		if (rc == OL_NET && br.fallback && ready()) {
			/* 連不上網路：這一題退回本機大腦 */
			add_msg(R_NOTE, _("連不上線上服務，這一題改用本機大腦。"), NULL, NULL, NULL);
			online = 0;
			brain_online_now = 0;
			if (ensure_server(err, sizeof err)) { add_msg(R_NOTE, err, NULL, NULL, NULL); finished = 1; break; }
			round--;
			continue;
		}
		if (rc != OL_OK) {
			add_msg(R_NOTE, err, NULL, NULL, NULL);
			finished = 1;
			break;
		}
		if (!rep.n) {
			char *clean = strdup(rep.text && *rep.text ? rep.text : "");
			char *p = strstr(clean, "（系統附註");
			if (p) *p = 0;
			p = strstr(clean, "（知識庫資料");
			if (p) *p = 0;
			for (size_t n = strlen(clean); n && strchr(" \n", clean[n - 1]); n--) clean[n - 1] = 0;
			if (*clean && kb_npass) { char *fin = kb_finish(clean); free(clean); clean = fin; }   /* 附過知識庫：出處由程式核對、補上 */
			add_msg(R_ASSISTANT, *clean ? clean : _("（沒有回應）"), NULL, NULL, NULL);
			free(clean);
			reply_free(&rep);
			finished = 1;
			break;
		}
		if (cancel_req) { reply_free(&rep); add_msg(R_NOTE, _("已取消。"), NULL, NULL, NULL); finished = 1; break; }
		/* 附了知識庫的 Pomelo 問題，本機小模型有時會跑去用瀏覽器搜尋、查天氣：答案應該在說明文件裡，不是網路上，
		 * 所以這一題不照做，直接老實說找不到（線上大腦比較懂得分辨，不攔） */
		if (!online && kb_npass && round == 0) {
			int web = rep.n > 0;
			for (int i = 0; i < rep.n; i++) if (strcmp(rep.c[i].name, "web_search") && strcmp(rep.c[i].name, "get_weather")) web = 0;
			if (web) {
				reply_free(&rep);
				add_msg(R_ASSISTANT, _(KB_NOT_FOUND), NULL, NULL, NULL);
				finished = 1;
				break;
			}
		}
		/* 先記下這一輪所有的呼叫，再逐一執行並回報結果 */
		int n = rep.n;
		struct { char id[96], name[64], args[8192]; } cs[8];
		for (int i = 0; i < n; i++) {
			snprintf(cs[i].id, sizeof cs[i].id, "%s", rep.c[i].id);
			snprintf(cs[i].name, sizeof cs[i].name, "%s", rep.c[i].name);
			snprintf(cs[i].args, sizeof cs[i].args, "%s", rep.c[i].args ? rep.c[i].args : "{}");
			add_msg(R_TOOLCALL, NULL, cs[i].id, cs[i].name, cs[i].args);
		}
		reply_free(&rep);
		char *res[8];
		int direct = 1;
		for (int i = 0; i < n; i++) {
			J *args = jparse(cs[i].args);
			tool_failed = tool_denied = 0;
			long dl0 = doc_last_at;
			res[i] = run_tool(cs[i].name, args);
			jfree(args);
			if (!strcmp(cs[i].name, "doc_create") && !tool_denied && (doc_last_at != dl0 || !strncmp(res[i], "（測試模式", 15))) created_doc = 1;
			if (!strcmp(cs[i].name, "doc_open") && (tool_succeeded(res[i]) || !strncmp(res[i], "（測試模式", 15))) opened_doc = 1;   /* 找不到檔案的 doc_open 不算開過 */
			add_msg(R_TOOL, res[i], cs[i].id, cs[i].name, NULL);
			if (!is_action(cs[i].name) || !tool_succeeded(res[i])) direct = 0;
			if (online && tool_sensitive(cs[i].name) && !is_action(cs[i].name) && !tool_denied) {
				char t[300];
				snprintf(t, sizeof t, _("☁ 「%s」的結果已傳送給線上服務（%s）"), cs[i].name, _(provs[prov_index(br.provider)].name));
				add_msg(R_NOTE, t, NULL, NULL, NULL);
			}
		}
		/* 少一次推論：都是動作而且都成功了，直接用結果回答（失敗或要整理資料時才再問模型） */
		if (direct && n) {
			Buf rep2 = { 0 };
			for (int i = 0; i < n; i++) {
				char *d = direct_reply(cs[i].name, res[i]);
				if (i) bstr(&rep2, "；");
				bstr(&rep2, d);
				free(d);
			}
			pthread_mutex_lock(&lock);
			for (int i = nmsgs - 1; i >= 0 && i >= nmsgs - n - 4; i--) if (msgs[i].role == R_TOOL && msgs[i].id) {
				for (int k = 0; k < n; k++) if (!strcmp(msgs[i].id, cs[k].id)) msgs[i].quiet = 1;
			}
			pthread_mutex_unlock(&lock);
			add_msg(R_ASSISTANT, rep2.s, NULL, NULL, NULL);
			free(rep2.s);
		}
		for (int i = 0; i < n; i++) free(res[i]);
		if (direct && n) finished = 1;
		else if (cancel_req) { add_msg(R_NOTE, _("已取消。"), NULL, NULL, NULL); finished = 1; }
	}
	if (created_doc && !opened_doc && want_open(q) && !cancel_req) {
		/* 「建立文件並開啟」：建好之後由程式開啟（確認視窗已經在建立那一步問過了，這一步不用再問） */
		if (dry_run() && !doc_last[0]) add_msg(R_NOTE, _("（測試模式）建好之後會接著用小柚文書開啟它。"), NULL, NULL, NULL);
		else {
			Buf oa = { 0 };
			bstr(&oa, "{\"path\":");
			bjson(&oa, doc_last);
			bstr(&oa, "}");
			J *oj = jparse(oa.s);
			char oid[48];
			snprintf(oid, sizeof oid, "auto-open-%ld", pm_now_ms());
			add_msg(R_TOOLCALL, NULL, oid, "doc_open", oa.s);
			char *or_ = run_tool("doc_open", oj);
			add_msg(R_TOOL, or_, oid, "doc_open", NULL);
			free(or_);
			jfree(oj);
			free(oa.s);
		}
	}
	if (!finished) add_msg(R_NOTE, _("這次用了太多輪工具，先停在這裡。需要的話請再問一次。"), NULL, NULL, NULL);
	brain_online_now = 0;
	busy = 0;
	return NULL;
}

static void ask(const char *q)
{
	if (busy || !q || !*q) return;
	while (waitpid(-1, NULL, WNOHANG) > 0) ;   /* 收掉已經結束的子行程（開過的程式關掉之後會留下來） */
	add_msg(R_USER, q, NULL, NULL, NULL);
	pm_conf_set_int("assistant.chats", pm_conf_int("assistant.chats", 0) + 1);   /* 小柚（樣式 6）靠這個長大 */
	brain_prepare();
	busy = 1;
	if (worker) pthread_join(worker, NULL);
	pthread_create(&worker, NULL, ask_thread, NULL);
}

/* ------------------------------------------------------------------ */
/* 下載（設定視窗）                                                     */
/* ------------------------------------------------------------------ */

static volatile int dl_busy, dl_step;   /* 1 執行環境、2 模型、3 語音合成程式、4 聲音 */
static char dl_err[256], dl_part[PATH_MAX];
static long long dl_total;

static int download(const char *url, const char *sha, long long size, const char *dest)
{
	snprintf(dl_part, sizeof dl_part, "%s.part", dest);
	dl_total = size;
	char *a[] = { "curl", "-fsSL", "--retry", "3", "-C", "-", "-o", dl_part, (char *)url, NULL };
	if (run_capture(a, NULL, 0)) { snprintf(dl_err, sizeof dl_err, "%s", _("下載失敗，請檢查網路後再試一次。")); return -1; }
	char out[256] = "";
	char *s[] = { "sha256sum", dl_part, NULL };
	run_capture(s, out, sizeof out);
	if (strncmp(out, sha, 64)) {
		unlink(dl_part);
		snprintf(dl_err, sizeof dl_err, "%s", _("下載的檔案驗證失敗（可能不完整或被竄改），已刪除，請再試一次。"));
		return -1;
	}
	return rename(dl_part, dest);
}

static void *download_thread(void *arg)
{
	(void)arg;
	char p[PATH_MAX], dir[PATH_MAX];
	dl_err[0] = 0;
	snprintf(dir, sizeof dir, "%s/runtime", data_dir);
	mkdirs(dir);
	server_path(p, sizeof p);
	if (access(p, X_OK)) {
		dl_step = 1;
		char tgz[PATH_MAX + 16];
		snprintf(tgz, sizeof tgz, "%s/runtime.tar.gz", dir);
		if (download(runtime.url, runtime.sha, runtime.size, tgz)) { dl_busy = 0; return NULL; }
		char *x[] = { "tar", "xzf", tgz, "-C", dir, NULL };
		if (run_capture(x, NULL, 0)) snprintf(dl_err, sizeof dl_err, "%s", _("解壓縮失敗"));
		unlink(tgz);
	}
	const Model *m = cur_model();
	snprintf(dir, sizeof dir, "%s/models", data_dir);
	mkdirs(dir);
	model_path(m, p, sizeof p);
	if (file_size(p) != m->size && !dl_err[0]) {
		dl_step = 2;
		download(m->url, m->sha, m->size, p);
	}
	dl_busy = 0;
	return NULL;
}

/* 朗讀用的 Piper 與目前語言的聲音 */
static void *voice_thread(void *arg)
{
	(void)arg;
	char dir[PATH_MAX], onnx[PATH_MAX], json[PATH_MAX], p[PATH_MAX + 32], url[512];
	const SndVoice *v = snd_voice();
	dl_err[0] = 0;
	snd_voice_paths(dir, onnx, json, sizeof dir);
	mkdirs(dir);
	snprintf(p, sizeof p, "%s/piper/piper", dir);
	if (access(p, X_OK)) {
		dl_step = 3;
		char tgz[PATH_MAX + 16];
		snprintf(tgz, sizeof tgz, "%s/piper.tar.gz", dir);
		if (download(snd_piper.url, snd_piper.sha, snd_piper.size, tgz)) { dl_busy = 0; return NULL; }
		char *x[] = { "tar", "xzf", tgz, "-C", dir, NULL };
		if (run_capture(x, NULL, 0)) snprintf(dl_err, sizeof dl_err, "%s", _("解壓縮失敗"));
		unlink(tgz);
	}
	if (v && !dl_err[0]) {
		dl_step = 4;
		snd_voice_url(v, 1, url, sizeof url);
		if (file_size(json) == v->json_size || !download(url, v->json_sha, v->json_size, json)) {
			snd_voice_url(v, 0, url, sizeof url);
			if (file_size(onnx) != v->size) download(url, v->sha, v->size, onnx);
		}
	}
	dl_busy = 0;
	return NULL;
}

/* 用說的：sherpa-onnx（只解出辨識用的程式與函式庫）、SenseVoice 模型與字表 */
static void *listen_thread(void *arg)
{
	(void)arg;
	char dir[PATH_MAX], bin[PATH_MAX], model[PATH_MAX], tokens[PATH_MAX];
	lsn_paths(dir, bin, model, tokens, sizeof dir);
	dl_err[0] = 0;
	mkdirs(dir);
	if (access(bin, X_OK)) {
		dl_step = 5;
		char tb[PATH_MAX + 16];
		snprintf(tb, sizeof tb, "%s/runtime.tar.bz2", dir);
		if (download(lsn_runtime.url, lsn_runtime.sha, lsn_runtime.size, tb)) { dl_busy = 0; return NULL; }
		char *x[] = { "tar", "xjf", tb, "-C", dir, "--strip-components=1", "--wildcards",
		              "*/bin/sherpa-onnx-offline", "*/lib/libonnxruntime.so", NULL };
		if (run_capture(x, NULL, 0)) snprintf(dl_err, sizeof dl_err, "%s", _("解壓縮失敗（需要 bzip2）"));
		unlink(tb);
	}
	if (!dl_err[0]) {
		dl_step = 6;
		if (file_size(tokens) != lsn_tokens.size && download(lsn_tokens.url, lsn_tokens.sha, lsn_tokens.size, tokens)) { dl_busy = 0; return NULL; }
		if (file_size(model) != lsn_model.size) download(lsn_model.url, lsn_model.sha, lsn_model.size, model);
	}
	dl_busy = 0;
	return NULL;
}

/* ------------------------------------------------------------------ */
/* 畫面                                                                */
/* ------------------------------------------------------------------ */

static int settings_mode;
static char input[1024];
static pthread_t dl_thread;

/* 小柚的樣式：配色縮圖用真的 3D 機器人畫，換深淺色或眼睛顏色時重畫 */
static const char *style_names[ROBOT_STYLES] = { N_("經典白"), N_("柚子黃"), N_("薄荷綠"), N_("櫻花粉"), N_("天空藍"), N_("太空黑"), N_("小柚（會長大）"), N_("小柚果"), N_("小女孩"), N_("成年") };
static const unsigned eye_colors[] = { 0x0a84ff, 0x64d2ff, 0x30d158, 0xffd60a, 0xff9f0a, 0xff375f, 0xbf5af2 };
static cairo_surface_t *style_thumbs[ROBOT_STYLES];

static void make_style_thumbs(int style, int dark, unsigned accent)
{
	static unsigned key = 1;
	unsigned k = accent ^ (unsigned)dark << 24 ^ (unsigned)style << 26;
	if (k == key && style_thumbs[0]) return;
	key = k;
	const int tw = 82, th = 100;
	const double sc = 60;
	cairo_surface_t *img = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, ROBOT_W(sc), ROBOT_H(sc));
	for (int i = 0; i < ROBOT_STYLES; i++) {
		if (!style_thumbs[i]) style_thumbs[i] = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tw, th);
		cairo_t *cr = cairo_create(style_thumbs[i]);
		cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, th);
		if (dark) { cairo_pattern_add_color_stop_rgb(g, 0, 0.20, 0.21, 0.30); cairo_pattern_add_color_stop_rgb(g, 1, 0.11, 0.11, 0.16); }
		else { cairo_pattern_add_color_stop_rgb(g, 0, 0.93, 0.94, 0.98); cairo_pattern_add_color_stop_rgb(g, 1, 0.84, 0.87, 0.94); }
		cairo_set_source(cr, g);
		cairo_paint(cr);
		cairo_pattern_destroy(g);
		RobotPose p = { 0 };
		p.eye_open = 1;
		p.yaw = -0.38;
		p.head_yaw = 0.12;
		p.expr = i == style;   /* 選到的那隻在笑 */
		p.accent = accent;
		if (i < ROBOT_SKINS) robot_skin(i, dark, &p.skin);
		p.mascot = i < ROBOT_SKINS ? 0 : i == 6 ? ROBOT_STAGE(pm_conf_int("assistant.chats", 0)) : i - 6;
		p.mascot_from = p.mascot;
		p.mascot_grow = 1;
		robot_render(img, sc, &p);
		cairo_set_source_surface(cr, img, (tw - ROBOT_W(sc)) / 2.0, th - ROBOT_H(sc) + 4);
		cairo_paint(cr);
		cairo_destroy(cr);
	}
	cairo_surface_destroy(img);
}

static void build_look(PmUI *u)
{
	int style = pm_conf_int("assistant.style", 0), look = pm_conf_int("assistant.look", 0);
	int follow = pm_conf_int("assistant.eye_follow", 1);
	unsigned eye = pm_conf_color("assistant.eye_color", 0x0a84ff);
	int ei = 0;
	for (unsigned i = 0; i < LEN(eye_colors); i++) if (eye_colors[i] == eye) ei = (int)i;
	const char *look_opts[] = { _("跟系統"), _("淺色"), _("深色") };
	pm_ui_group(u, _("樣式"));
	if (pm_ui_segment(u, _("外觀"), look_opts, 3, &look)) pm_conf_set_int("assistant.look", look);
	if (pm_ui_switch(u, _("眼睛顏色跟系統強調色一樣"), &follow)) pm_conf_set_int("assistant.eye_follow", follow);
	if (!follow && pm_ui_swatches(u, _("眼睛顏色"), eye_colors, LEN(eye_colors), &ei)) {
		char c[16];
		snprintf(c, sizeof c, "#%06x", eye_colors[ei]);
		pm_conf_set("assistant.eye_color", c);
	}
	pm_ui_end(u);
	int dark = look == 2 || (look == 0 && pm_dark);
	make_style_thumbs(style, dark, follow ? pm_conf_color("appearance.accent", 0) : eye_colors[ei]);
	const char *names[ROBOT_STYLES];
	for (int i = 0; i < ROBOT_STYLES; i++) names[i] = _(style_names[i]);
	if (pm_ui_images(u, style_thumbs, names, ROBOT_STYLES, &style, 82, 100)) pm_conf_set_int("assistant.style", style);
	pm_ui_note(u, _("「跟系統」會在系統切到深色模式時，自動換成深色的小柚。"));
	if (style >= ROBOT_SKINS) {
		char gt[200];
		int chats = pm_conf_int("assistant.chats", 0);
		if (style == 6 && chats < ROBOT_GROW_AT) snprintf(gt, sizeof gt, _("「小柚（會長大）」現在是柚子果；你跟牠對話 %d 次了，滿 %d 次牠會長成小女孩，滿 %d 次會再長成成年。"), chats, ROBOT_GROW_AT, ROBOT_GROW_AT2);
		else if (style == 6 && chats < ROBOT_GROW_AT2) snprintf(gt, sizeof gt, _("「小柚（會長大）」現在是小女孩（你們對話了 %d 次）；滿 %d 次會再長大一次。"), chats, ROBOT_GROW_AT2);
		else if (style == 6) snprintf(gt, sizeof gt, _("「小柚（會長大）」已經長成成年了（你們對話了 %d 次）。"), chats);
		else snprintf(gt, sizeof gt, "%s", _("這個樣式是固定的，不會長大；想看牠長大請選「小柚（會長大）」。"));
		pm_ui_note(u, gt);
	}
}

static void build_sound(PmUI *u)
{
	int sfx = pm_conf_int("assistant.sfx", 1), sstyle = pm_conf_int("assistant.sfx_style", 0);
	int speak = pm_conf_int("assistant.speak", 0), voice = pm_conf_int("assistant.voice", 0), rate = pm_conf_int("assistant.rate", 1);
	/* 音量滑桿：拖曳中只改本地值預覽，放開才寫設定（pm_conf_set 每次要寫檔、通知其他程式） */
	static double vol_drag;
	static int vol_dragging;
	double vol = vol_dragging ? vol_drag : pm_conf_int("assistant.volume", 60);
	const char *sfx_opts[] = { _("電子嗶嗶"), _("鈴聲"), _("泡泡") };
	const char *voice_opts[] = { _("小柚（高音）"), _("普通"), _("低沉") };
	const char *rate_opts[] = { _("慢"), _("正常"), _("快") };
	int eng = snd_tts_engine();
	pm_ui_group(u, _("聲音"));
	if (pm_ui_switch(u, _("音效（叫牠、回答好了、抱起來的時候）"), &sfx)) pm_conf_set_int("assistant.sfx", sfx);
	if (sfx && pm_ui_choice(u, _("音色"), sfx_opts, 3, &sstyle)) {
		pm_conf_set_int("assistant.sfx_style", sstyle);
		snd_play_with(SND_REPLY, sstyle, (int)vol);
	}
	if (pm_ui_slider(u, _("音量"), &vol, 0, 100)) { vol_drag = vol; vol_dragging = 1; }
	if (vol_dragging && !u->down) { pm_conf_set_int("assistant.volume", (int)lround(vol)); vol_dragging = 0; }
	{   /* 拖完音量滑桿聽一下大小 */
		static int last = -1;
		if (last < 0) last = (int)lround(vol);
		if (u->released && last != (int)lround(vol)) {
			last = (int)lround(vol);
			if (sfx) snd_play_with(SND_CALL, sstyle, last);
		}
	}
	if (pm_ui_switch(u, _("把回答念出來"), &speak)) pm_conf_set_int("assistant.speak", speak);
	long long miss = speak ? snd_voice_missing() : -1;
	if (speak && dl_busy && (dl_step == 3 || dl_step == 4)) {
		char a[32], b[32], t[80];
		human_bytes(a, sizeof a, (double)MAX(file_size(dl_part), 0));
		human_bytes(b, sizeof b, (double)dl_total);
		snprintf(t, sizeof t, "%s / %s", a, b);
		pm_ui_meter(u, dl_step == 3 ? _("下載語音合成程式") : _("下載聲音"), t, dl_total > 0 ? (double)file_size(dl_part) / dl_total : 0, T->sel);
	} else if (speak && miss > 0) {
		char a[32], t[160];
		human_bytes(a, sizeof a, (double)miss);
		snprintf(t, sizeof t, _("下載離線語音（約 %s，只需要一次）"), a);
		if (pm_ui_button(u, t, _("下載")) && !dl_busy && pm_have("curl")) {
			dl_busy = 1;
			if (dl_thread) pthread_join(dl_thread, NULL);
			pthread_create(&dl_thread, NULL, voice_thread, NULL);
		}
	}
	if (speak && eng) {
		if (pm_ui_choice(u, _("嗓音"), voice_opts, 3, &voice)) pm_conf_set_int("assistant.voice", voice);
		if (pm_ui_choice(u, _("語速"), rate_opts, 3, &rate)) pm_conf_set_int("assistant.rate", rate);
	}
	if (pm_ui_button(u, _("聽聽看"), _("播放"))) {
		if (speak && eng) snd_say(_("你好，我是小柚！今天想做什麼呢？"), 1);
		else if (sfx) snd_play_with(SND_REPLY, sstyle, (int)lround(vol));
	}
	pm_ui_end(u);
	if (dl_err[0] && (dl_step == 3 || dl_step == 4)) pm_ui_note(u, dl_err);
	else if (!speak) ;
	else if (eng == 3) pm_ui_note(u, _("用 Piper 在這台電腦上合成語音，不會把文字傳到網路上。"));
	else if (miss > 0) pm_ui_note(u, _("要先下載 Piper 語音合成程式和這個語言的聲音（從 GitHub 與 Hugging Face），下載後完全離線。"));
	else if (eng == 1) pm_ui_note(u, _("用 espeak-ng 在這台電腦上合成語音，不會連網路。"));
	else if (eng == 2) pm_ui_note(u, _("用 speech-dispatcher 合成語音。"));
	else pm_ui_note(u, _("這個語言目前還沒有可以離線使用的語音。"));
}

/* ---- 用說的 ---- */

static char heard_s[2048], heard_err[256];   /* 設定頁「說說看」聽到的話 */
static int listen_at_start;

/* 開始聽；還沒下載就請使用者去設定（pet：在泡泡裡說） */
static int start_listening(char *err, size_t en)
{
	err[0] = 0;
	if (!lsn_lang()) { snprintf(err, en, "%s", _("這個語言目前還不能用說的（支援國語、粵語、英文、日文、韓文）")); return -1; }
	long long miss = lsn_missing();
	if (miss > 0) {
		char a[32];
		human_bytes(a, sizeof a, (double)miss);
		snprintf(err, en, _("第一次用說的，要先在設定裡下載語音辨識（約 %s），我幫你打開設定了。"), a);
		if (!settings_mode) pm_spawn("pomelo-assistant --settings");
		return -1;
	}
	snd_stop();   /* 還在念回答就停下來，不然會錄到自己的聲音 */
	return lsn_start(err, en);
}

/* 聽到的話：校正同音字（程式名稱、指令） */
static void voice_text(const char *in, char *out, size_t n)
{
	snprintf(out, n, "%s", in);
	voice_fix(out, n);
}

static void build_listen(PmUI *u)
{
	int send = pm_conf_int("assistant.listen_send", 1);
	char t[200], a[32], b[32];
	const char *lang = lsn_lang();
	long long miss = lang ? lsn_missing() : 0;
	pm_ui_group(u, _("用說的（麥克風）"));
	if (!lang) pm_ui_info(u, _("這個語言目前還不能用說的"), NULL);
	else if (dl_busy && dl_step >= 5) {
		human_bytes(a, sizeof a, (double)MAX(file_size(dl_part), 0));
		human_bytes(b, sizeof b, (double)dl_total);
		snprintf(t, sizeof t, "%s / %s", a, b);
		pm_ui_meter(u, dl_step == 5 ? _("下載語音辨識程式") : _("下載語音辨識模型"), t, dl_total > 0 ? (double)file_size(dl_part) / dl_total : 0, T->sel);
	} else if (miss > 0) {
		human_bytes(a, sizeof a, (double)miss);
		snprintf(t, sizeof t, _("下載語音辨識（約 %s，只需要一次）"), a);
		if (pm_ui_button(u, t, _("下載")) && !dl_busy && pm_have("curl")) {
			dl_busy = 1;
			if (dl_thread) pthread_join(dl_thread, NULL);
			pthread_create(&dl_thread, NULL, listen_thread, NULL);
		}
	} else {
		if (pm_ui_switch(u, _("聽完直接送出（關掉的話先放進輸入框，可以修改）"), &send)) pm_conf_set_int("assistant.listen_send", send);
		int st = lsn_state();
		if (st == LSN_REC) {
			pm_ui_meter(u, _("在聽…"), _("說完會自動停"), lsn_level(), T->sel);
			if (pm_ui_button(u, _("說完了"), _("停止"))) lsn_stop();
		} else if (st == LSN_WORK) pm_ui_info(u, _("聽懂中…"), NULL);
		else if (pm_ui_button(u, _("試試麥克風：按「說說看」後說一句話"), _("說說看"))) {
			heard_s[0] = 0;
			start_listening(heard_err, sizeof heard_err);
		}
	}
	pm_ui_info(u, _("快捷鍵"), "Super + Shift + V");
	pm_ui_end(u);
	if (dl_err[0] && dl_step >= 5) pm_ui_note(u, dl_err);
	else if (heard_err[0]) pm_ui_note(u, heard_err);
	else if (heard_s[0]) { snprintf(t, sizeof t, _("聽到：「%s」"), heard_s); pm_ui_note(u, t); }
	else if (lang && miss > 0) pm_ui_note(u, _("要先下載語音辨識程式（sherpa-onnx，從 GitHub）與模型（SenseVoice，從 Hugging Face），下載後完全離線。"));
	else if (lang) pm_ui_note(u, _("按小柚泡泡裡的麥克風、或 Super+Shift+V，說完停一下就會自動送出。聲音只在這台電腦上辨識，辨識完就刪掉，不會傳到網路上。"));
	if (!lsn_can_record() && lang) pm_ui_note(u, _("找不到錄音程式：請安裝 pulseaudio-utils（parecord）或 alsa-utils（arecord）"));
}

#include "online-ui.c"

static void build_settings(PmUI *u)
{
	char t[256], a[32], b[32];
	if (consent_page) { build_consent(u); return; }
	int on = online_usable();
	pm_ui_title(u, _("Pomelo 小幫手"), on ? _("目前使用線上大腦：複雜的問題會傳到你選的服務商") : _("在這台電腦上執行的 AI 小幫手，不會把資料傳到網路上"));
	build_brain(u);
	build_kb(u);
	const Model *cm = cur_model();
	pm_ui_group(u, on ? _("本機模型（備用）") : _("模型"));
	for (unsigned i = 0; i < LEN(models); i++) {
		char p[PATH_MAX], right[64];
		model_path(&models[i], p, sizeof p);
		human_bytes(a, sizeof a, (double)models[i].size);
		snprintf(right, sizeof right, file_size(p) == models[i].size ? _("已下載") : _("%s 待下載"), a);
		if (pm_ui_item(u, NULL, _(models[i].name), _(models[i].desc), right, &models[i] == cm) && !dl_busy) {
			pm_conf_set("assistant.model", models[i].id);
			expire_server();   /* 換模型：讓正在跑的關掉，下次用到時載入新的 */
		}
	}
	pm_ui_end(u);

	pm_ui_group(u, NULL);
	if (dl_busy && dl_step <= 2) {
		long long got = file_size(dl_part);
		human_bytes(a, sizeof a, (double)MAX(got, 0));
		human_bytes(b, sizeof b, (double)dl_total);
		snprintf(t, sizeof t, "%s / %s", a, b);
		pm_ui_meter(u, dl_step == 1 ? _("下載執行環境") : _("下載模型"), t, dl_total > 0 ? (double)got / dl_total : 0, T->sel);
	} else if (!ready() && !dl_busy) {
		char p[PATH_MAX];
		long long need = 0;
		server_path(p, sizeof p);
		if (access(p, X_OK)) need += runtime.size;
		model_path(cm, p, sizeof p);
		if (file_size(p) != cm->size) need += cm->size;
		human_bytes(a, sizeof a, (double)need);
		snprintf(t, sizeof t, _("需要下載約 %s（只需要一次）"), a);
		if (pm_ui_button(u, t, _("下載")) && pm_have("curl")) {
			dl_busy = 1;
			if (dl_thread) pthread_join(dl_thread, NULL);
			pthread_create(&dl_thread, NULL, download_thread, NULL);
		}
		if (!pm_have("curl")) {
			char *h = pm_pkg_hint("curl"), m[200];
			snprintf(m, sizeof m, _("需要 curl（%s）"), h ? h : "curl");
			free(h);
			pm_ui_info(u, m, NULL);
		}
	} else {
		pm_ui_info(u, _("狀態"), _("可以使用了"));
		if (pm_ui_button(u, _("開始和小幫手聊天"), _("開啟"))) pm_spawn("pomelo-assistant");
	}
	pm_ui_end(u);
	if (dl_err[0]) pm_ui_note(u, dl_err);

	static const char *idle_opts[] = { N_("5 分鐘"), N_("10 分鐘"), N_("30 分鐘"), N_("1 小時") };
	static const int idle_v[] = { 5, 10, 30, 60 };
	int iv = pm_conf_int("assistant.idle_minutes", 10), sel = 1;
	for (unsigned i = 0; i < LEN(idle_v); i++) if (idle_v[i] == iv) sel = (int)i;
	pm_ui_group(u, _("記憶體"));
	if (pm_ui_choice(u, _("閒置多久後卸載模型"), idle_opts, LEN(idle_opts), &sel)) pm_conf_set_int("assistant.idle_minutes", idle_v[sel]);
	pm_ui_end(u);
	pm_ui_note(u, _("模型只在用到時載入，閒置一段時間就自動卸載，把記憶體還給其他程式。"));

	int pet = pm_conf_int("assistant.pet", 1), autost = pm_conf_int("assistant.autostart", 1), wander = pm_conf_int("assistant.wander", 1);
	static const char *size_opts[] = { N_("小"), N_("中"), N_("大") };
	static const int size_v[] = { 100, 130, 170 };
	int sz = pm_conf_int("assistant.size", 130), si = 1;
	for (unsigned i = 0; i < LEN(size_v); i++) if (size_v[i] == sz) si = (int)i;
	pm_ui_group(u, _("桌面上的小柚"));
	if (pm_ui_switch(u, _("以 3D 小機器人的樣子待在桌面上"), &pet)) pm_conf_set_int("assistant.pet", pet);
	if (pet) {
		if (pm_ui_switch(u, _("登入時自動出現"), &autost)) pm_conf_set_int("assistant.autostart", autost);
		if (pm_ui_switch(u, _("自由走動"), &wander)) pm_conf_set_int("assistant.wander", wander);
		if (pm_ui_choice(u, _("大小"), size_opts, LEN(size_opts), &si)) pm_conf_set_int("assistant.size", size_v[si]);
	}
	pm_ui_end(u);
	pm_ui_note(u, pet ? _("點牠、按 Super+Shift+Space、或從「搜尋」問問題，牠才會停下來聽；關掉泡泡或一陣子不理牠就會繼續走。拖曳可以把牠搬到別的地方，右鍵有選單。")
	                  : _("關掉之後，小幫手會用一般的對話視窗。"));
	if (pet) build_look(u);
	build_sound(u);
	build_listen(u);
	int quick = pm_conf_int("assistant.quick", 1);
	pm_ui_group(u, _("快速指令"));
	if (pm_ui_switch(u, _("常用指令直接執行，不用等模型"), &quick)) pm_conf_set_int("assistant.quick", quick);
	pm_ui_end(u);
	pm_ui_note(u, _("例如「打開終端機」「開瀏覽器並連到 Yahoo」「打開文件裡的報價單」「音量調到 30」「開深色模式」「10 分鐘後提醒我休息」「今天星期幾」「台北天氣」。說法對不上的，才交給模型想。"));
	pm_ui_group(u, _("快速開啟"));
	pm_ui_info(u, _("鍵盤"), "Super + Shift + Space");
	if (lsn_lang()) pm_ui_info(u, _("用說的"), "Super + Shift + V");
	pm_ui_info(u, _("搜尋"), _("輸入問題後選「問小幫手」"));
	pm_ui_end(u);
}

static const char *suggestions[] = {
	N_("幫我做資安檢查"), N_("幫我檢查電腦"), N_("網路怎麼了？"), N_("電腦為什麼變慢？"),
	N_("打開終端機"), N_("電腦還剩多少空間？"), N_("10 分鐘後提醒我休息"),
};

static void build_chat(PmUI *u)
{
	if (!brain_ready()) {
		pm_ui_bubble(u, _("小幫手還沒準備好：第一次使用要先下載模型。"), 0);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, _("下載模型與設定"), _("開啟設定"))) { pm_spawn("pomelo-assistant --settings"); exit(0); }
		pm_ui_end(u);
		return;
	}
	pthread_mutex_lock(&lock);
	int n = nmsgs;
	if (!n) {
		pthread_mutex_unlock(&lock);
		pm_ui_bubble(u, _("你好，我是小柚，可以幫你開程式、找檔案、調整設定，或回答問題。"), 0);
		if (online_usable()) pm_ui_note(u, _("☁ 目前使用線上大腦：常用指令仍在這台電腦上處理，其他問題會傳到你選的服務商。可以到設定切回本機。"));
		pm_ui_group(u, _("試試看"));
		for (unsigned i = 0; i < LEN(suggestions); i++)
			if (pm_ui_item(u, NULL, _(suggestions[i]), NULL, "›", 0)) ask(_(suggestions[i]));
		pm_ui_end(u);
		pthread_mutex_lock(&lock);
	}
	for (int i = 0; i < nmsgs; i++) {
		Msg *m = &msgs[i];
		if (m->role == R_USER) pm_ui_bubble(u, m->text, 1);
		else if (m->role == R_ASSISTANT) pm_ui_bubble(u, m->text, 0);
		else if ((m->role == R_TOOL && !m->quiet) || m->role == R_NOTE) {
			char t[600];
			snprintf(t, sizeof t, "%s %s", m->role == R_TOOL ? "✓" : !strncmp(m->text, "☁", 3) ? "" : "⚠", m->text);
			t[strcspn(t, "\n")] = 0;   /* 檔案清單只顯示第一行 */
			pm_ui_note(u, t);
			u->y += 6;
		}
	}
	pthread_mutex_unlock(&lock);
	if (busy) {
		static const char *odots[] = { N_("☁ 線上思考中"), N_("☁ 線上思考中．"), N_("☁ 線上思考中．．"), N_("☁ 線上思考中．．．") };
		char live[3000];
		pthread_mutex_lock(&lock);
		snprintf(live, sizeof live, "%s", live_text);   /* 線上大腦串流：邊收邊顯示 */
		pthread_mutex_unlock(&lock);
		char lab[600];
		if (!ask_online) think_label(lab, sizeof lab);
		pm_ui_bubble(u, live[0] ? live : ask_online ? _(odots[(pm_now_ms() / 400) % 4]) : lab, 0);
		if (ask_stage != ST_CONFIRM) {   /* 本機、線上都能取消（等確認視窗時不用取消，關掉確認視窗就是不要） */
			pm_ui_group(u, NULL);
			if (pm_ui_button(u, _("不想等了的話，可以取消這一題"), _("取消"))) cancel_req = 1;
			pm_ui_end(u);
		}
	}
	av_build_progress(u);
	if (pm_ui_input(u, _("問我任何事，或請我開程式、調設定…"), input, sizeof input) && input[0] && !busy) {
		ask(input);
		input[0] = 0;
	}
	if (lsn_lang()) {
		int st = lsn_state();
		pm_ui_group(u, NULL);
		if (st == LSN_REC) {
			pm_ui_meter(u, _("在聽…說完會自動送出"), NULL, lsn_level(), T->sel);
			if (pm_ui_button(u, _("說完了"), _("停止"))) lsn_stop();
		} else if (st == LSN_WORK) pm_ui_info(u, _("聽懂中…"), NULL);
		else if (pm_ui_button(u, _("用說的（Super+Shift+V）"), _("麥克風")) && !busy) {
			char err[256];
			if (start_listening(err, sizeof err) && err[0]) add_msg(R_NOTE, err, NULL, NULL, NULL);
		}
		pm_ui_end(u);
	}
	if (n != nmsgs || busy || av.state == AV_RUN) u->scroll = 1 << 20;   /* 捲到最下面 */
}

/* 動手前的確認視窗：pomelo-assistant --confirm 種類 甲 乙；按確定結束碼 0，其他一律 1 */
static const char *confirm_kind, *confirm_a, *confirm_b;
static int confirm_fd = -1;

static void confirm_yes(void)
{
	if (confirm_fd >= 0 && write(confirm_fd, "y", 1) != 1) exit(1);
	exit(0);
}

static const char *tilde(const char *path)
{
	const char *home = getenv("HOME");
	size_t hl = home ? strlen(home) : 0;
	if (!hl || strncmp(path, home, hl) || path[hl] != '/') return path;
	char *t = malloc(strlen(path) - hl + 2);
	sprintf(t, "~%s", path + hl);
	return t;
}
static long confirm_start;

/* 安裝／移除套件（甲：套件名稱，乙：會執行的指令，第二行起是會連帶移除的套件）、關機／重新開機／登出（甲：動作） */
static void build_confirm_system(PmUI *u)
{
	static char note[2600];
	int inst = !strcmp(confirm_kind, "install"), rem = !strcmp(confirm_kind, "remove");
	if (inst || rem) {
		pm_ui_title(u, inst ? _("小柚想安裝套件") : _("小柚想移除套件"), NULL);
		pm_ui_group(u, NULL);
		pm_ui_info(u, _("套件"), confirm_a);
		pm_ui_end(u);
		if (!note[0]) {
			const char *nl = strchr(confirm_b, '\n');
			size_t w = (size_t)snprintf(note, sizeof note, _("會執行：%.*s"), nl ? (int)(nl - confirm_b) : (int)strlen(confirm_b), confirm_b);
			if (nl && nl[1] && w < sizeof note) w += (size_t)snprintf(note + w, sizeof note - w, _("\n會連帶移除：%s"), nl + 1);
			if (w < sizeof note) snprintf(note + w, sizeof note - w, "%s", _("\n按下去之後，系統會再問一次管理員密碼。"));
		}
		pm_ui_note(u, note);
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, inst ? _("要安裝這個套件嗎？") : _("要移除這個套件嗎？"), inst ? _("安裝") : _("移除"))) confirm_yes();
		if (pm_ui_button(u, inst ? _("不要安裝") : _("不要移除"), _("取消"))) exit(1);
		pm_ui_end(u);
		return;
	}
	int off = !strcmp(confirm_a, "shutdown"), reboot = !strcmp(confirm_a, "reboot");
	pm_ui_title(u, off ? _("小柚想把電腦關機") : reboot ? _("小柚想把電腦重新開機") : _("小柚想登出"), NULL);
	pm_ui_note(u, _("還沒儲存的內容會不見，請先存檔。"));
	pm_ui_group(u, NULL);
	if (pm_ui_button(u, off ? _("要關機嗎？") : reboot ? _("要重新開機嗎？") : _("要登出嗎？"),
	                 off ? _("關機") : reboot ? _("重新開機") : _("登出"))) confirm_yes();
	if (pm_ui_button(u, off ? _("不要關機") : reboot ? _("不要重新開機") : _("不要登出"), _("取消"))) exit(1);
	pm_ui_end(u);
}

static void build_confirm(PmUI *u)
{
	static char preview[512];
	if (!strcmp(confirm_kind, "install") || !strcmp(confirm_kind, "remove") || !strcmp(confirm_kind, "power")) { build_confirm_system(u); return; }
	if (!strcmp(confirm_kind, "hostfix")) { build_confirm_host(u); return; }
	if (confirm_more_kind(confirm_kind)) { build_confirm_more(u); return; }
	if (doc_confirm_kind(confirm_kind)) { build_confirm_doc(u); return; }
	if (ctl_confirm_kind(confirm_kind)) { build_confirm_ctl(u); return; }
	int create = !strcmp(confirm_kind, "create"), copy = !strcmp(confirm_kind, "copy"), move = !strcmp(confirm_kind, "move"),
	    append = !strcmp(confirm_kind, "append");
	pm_ui_title(u, create ? _("小柚想建立檔案") : copy ? _("小柚想複製檔案") : move ? _("小柚想移動或重新命名檔案") :
	               append ? _("小柚想在檔案最後面加上文字") : _("小柚想把檔案丟到垃圾桶"), NULL);
	pm_ui_group(u, NULL);
	if (copy || move) {
		pm_ui_info(u, _("來源"), confirm_a);
		pm_ui_info(u, _("目的地"), confirm_b);
	} else pm_ui_info(u, _("檔案位置"), confirm_a);
	pm_ui_end(u);
	if (create || append) {
		if (!preview[0]) {
			size_t n = strlen(confirm_b);
			if (n > 400) for (n = 400; n && ((unsigned char)confirm_b[n] & 0xc0) == 0x80; n--) ;   /* 不要切在中文字中間 */
			snprintf(preview, sizeof preview, "%s：%.*s%s", append ? _("要加上的文字") : _("內容"), (int)n,
			         *confirm_b ? confirm_b : _("（空白檔案）"), strlen(confirm_b) > n ? "…" : "");
		}
		pm_ui_note(u, preview);
	}
	pm_ui_group(u, NULL);
	if (pm_ui_button(u, create ? _("要建立這個檔案嗎？") : copy ? _("要複製這個項目嗎？") : move ? _("要移動這個項目嗎？") :
	                    append ? _("要在這個檔案最後面加上這段文字嗎？") : _("要把這個項目丟到垃圾桶嗎？"),
	                 create ? _("建立") : copy ? _("複製") : move ? _("移動") : append ? _("加上") : _("丟到垃圾桶"))) confirm_yes();
	if (pm_ui_button(u, create ? _("不要建立") : copy ? _("不要複製") : move ? _("不要移動") : append ? _("不要加上") : _("不要丟掉"), _("取消"))) exit(1);
	pm_ui_end(u);
}

static void tick_confirm(PmUI *u)
{
	(void)u;
	if (pm_now_ms() - confirm_start > 60000) exit(1);   /* 沒人理它就當作不要 */
}

static void build(PmUI *u)
{
	if (confirm_kind) build_confirm(u);
	else if (settings_mode) build_settings(u);
	else build_chat(u);
}

static void tick(PmUI *u)
{
	static int last_n = -1, was_busy, started;
	if (!started) {
		/* pm_ui_run 把 SIGCHLD 設成自動回收：改回來，工具才拿得到指令的結束碼（例如 nmcli 失敗） */
		started = 1;
		signal(SIGCHLD, SIG_DFL);
		if (pending_q[0]) ask(pending_q);
		else if (listen_at_start) {
			char err[256];
			if (start_listening(err, sizeof err) && err[0]) add_msg(R_NOTE, err, NULL, NULL, NULL);
		}
	}
	if (lsn_state() != LSN_IDLE) {   /* 用說的：判斷說完了沒、拿辨識結果 */
		char text[2048], err[256] = "";
		int st = lsn_poll(text, sizeof text, err, sizeof err);
		if (st == LSN_DONE) {
			char q[2048];
			voice_text(text, q, sizeof q);
			if (settings_mode) { snprintf(heard_s, sizeof heard_s, "%s", q); heard_err[0] = 0; }
			else if (pm_conf_int("assistant.listen_send", 1) && !busy) ask(q);
			else snprintf(input, sizeof input, "%s", q);
		} else if (st == LSN_FAIL) {
			if (settings_mode) snprintf(heard_err, sizeof heard_err, "%s", err);
			else { add_msg(R_NOTE, err, NULL, NULL, NULL); snd_play(SND_ERROR); }
		}
		pm_ui_redraw(u);
	}
	if (test_dirty) { test_dirty = 0; pm_ui_redraw(u); }
	{ char *avr = NULL; if (av_poll(&avr) && avr) { add_msg(R_ASSISTANT, avr, NULL, NULL, NULL); free(avr); } }   /* 病毒掃描掃完了：結果放進對話 */
	if (av.state == AV_RUN) pm_ui_redraw(u);
	if (busy || dl_busy || test_busy || was_busy || last_n != nmsgs) pm_ui_redraw(u);
	if (last_n != nmsgs && last_n >= 0 && !settings_mode && !confirm_kind) {
		char *say = NULL;
		pthread_mutex_lock(&lock);
		if (nmsgs > 0 && msgs[nmsgs - 1].role == R_ASSISTANT) say = strdup(msgs[nmsgs - 1].text);
		pthread_mutex_unlock(&lock);
		if (say) {
			if (pm_conf_int("assistant.speak", 0) && snd_tts_engine()) snd_say(say, 0);
			else snd_play(SND_REPLY);
			free(say);
		}
	}
	if (last_n != nmsgs && !settings_mode) {   /* 設定頁不用捲到最下面（一打開就要看到最上面） */
		u->scroll = 1 << 20;
		/* 剛開的程式視窗可能蓋住了小幫手：拉回最上面 */
		if (!settings_mode && !u->native) XRaiseWindow(dpy, u->win);   /* 原生 Wayland：overlay 層本來就在最上面 */
	}
	last_n = nmsgs;
	was_busy = busy || dl_busy || test_busy;
	/* 確認視窗開著的時候先收起來、放開滑鼠鍵盤，按完再回來 */
	static int aside;
	if (settings_mode || confirming == aside) return;
	aside = confirming;
	if (u->native) {   /* 原生 Wayland：彈出式視窗整個收起來（獨佔鍵盤的 overlay 層會擋住確認視窗），按完再回來 */
		pm_ui_hide(aside);
		return;
	}
	if (aside) {
		XUngrabPointer(dpy, CurrentTime);
		XUngrabKeyboard(dpy, CurrentTime);
		XUnmapWindow(dpy, u->win);
		XFlush(dpy);
		return;
	}
	XMapRaised(dpy, u->win);
	XSync(dpy, False);
	for (int i = 0; i < 50; i++) {
		if (XGrabPointer(dpy, u->win, True, ButtonPressMask | ButtonReleaseMask | ButtonMotionMask, GrabModeAsync, GrabModeAsync, None,
		                 pm_cursor, CurrentTime) == GrabSuccess)
			break;
		usleep(2000);
	}
	XGrabKeyboard(dpy, u->win, True, GrabModeAsync, GrabModeAsync, CurrentTime);
	XSetInputFocus(dpy, u->win, RevertToPointerRoot, CurrentTime);
}

static cairo_surface_t *icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	pm_rrect(cr, 10, 10, 108, 108, 26, 26);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 10, 128, 118);
	cairo_pattern_add_color_stop_rgb(g, 0, 1.0, 0.62, 0.20);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.75, 0.35, 0.95);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	/* 四角星（AI 常用的閃光符號） */
	cairo_set_source_rgb(cr, 1, 1, 1);
	double cx = 60, cy = 66, r = 30;
	cairo_move_to(cr, cx, cy - r);
	cairo_curve_to(cr, cx + 4, cy - 6, cx + 6, cy - 4, cx + r, cy);
	cairo_curve_to(cr, cx + 6, cy + 4, cx + 4, cy + 6, cx, cy + r);
	cairo_curve_to(cr, cx - 4, cy + 6, cx - 6, cy + 4, cx - r, cy);
	cairo_curve_to(cr, cx - 6, cy - 4, cx - 4, cy - 6, cx, cy - r);
	cairo_fill(cr);
	cx = 92; cy = 36; r = 12;
	cairo_move_to(cr, cx, cy - r);
	cairo_curve_to(cr, cx + 2, cy - 2, cx + 2, cy - 2, cx + r, cy);
	cairo_curve_to(cr, cx + 2, cy + 2, cx + 2, cy + 2, cx, cy + r);
	cairo_curve_to(cr, cx - 2, cy + 2, cx - 2, cy + 2, cx - r, cy);
	cairo_curve_to(cr, cx - 2, cy - 2, cx - 2, cy - 2, cx, cy - r);
	cairo_fill(cr);
	cairo_destroy(cr);
	return s;
}

#include "pet.c"

/* pomelo-assistant --chat-test 問題…：沒有畫面，一題一題問（跟對話視窗走同一條路），印出對話記錄。
 * 要搭配 POMELO_ASSISTANT_DRY_RUN=1 才不會真的動手；確認視窗要有 DISPLAY */
static int chat_test(int n, char **qs)
{
	for (int i = 0; i < n; i++) {
		add_msg(R_USER, qs[i], NULL, NULL, NULL);
		brain_prepare();
		busy = 1;
		int before = nmsgs;
		ask_thread(NULL);
		printf("== 問：%s（%s）\n", qs[i], ask_online ? "線上" : "本機");
		if (getenv("POMELO_KB_SHOW")) for (int k = nmsgs - 1; k >= 0; k--) if (msgs[k].role == R_USER) { printf("[附上的知識庫資料]%s\n", msgs[k].kb ? msgs[k].kb : "（沒有）"); break; }
		for (int k = before; k < nmsgs; k++) {
			Msg *m = &msgs[k];
			const char *r = m->role == R_ASSISTANT ? "答" : m->role == R_TOOLCALL ? "呼叫" : m->role == R_TOOL ? "結果" : "提示";
			if (m->role == R_TOOLCALL) printf("[%s] %s %s\n", r, m->name, m->args ? m->args : "");
			else printf("[%s] %s\n", r, m->text);
		}
	}
	return 0;
}

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	if (argc > 1 && !strcmp(argv[1], "--quick-test")) { pm_conf_load(); return quick_test(); }
	if (argc > 1 && !strcmp(argv[1], "--quick-lang")) return quick_lang_list();   /* 各語言快速通道說法表的支援程度 */
	if (argc > 1 && !strcmp(argv[1], "--kb-test")) { pm_conf_load(); return kb_test(argc - 2, argv + 2); }   /* 知識庫評估：不開畫面、不載入模型 */
	signal(SIGPIPE, SIG_IGN);
	init_paths();
	snd_init(data_dir);
	lsn_init(data_dir);
	eng_init(data_dir);
	if (argc > 2 && !strcmp(argv[1], "--listen-test")) { pm_conf_load(); return listen_test(argc - 2, argv + 2); }
	if (argc > 1 && !strcmp(argv[1], "--listen")) { listen_at_start = 1; argc = 1; }   /* 開對話並開始聽 */
	pm_conf_load();
	if (argc > 1 && !strcmp(argv[1], "--serve")) return serve();
	if (argc > 1 && !strcmp(argv[1], "--online-test")) {   /* 測試連線（跟設定頁的按鈕一樣）：印出結果 */
		Brain b;
		char msg[400];
		brain_load(&b);
		int rc = online_test(&b, msg, sizeof msg);
		printf("%s\n", msg);
		explicit_bzero(&b, sizeof b);
		return rc ? 1 : 0;
	}
	if (argc > 2 && !strcmp(argv[1], "--chat-test")) return chat_test(argc - 2, argv + 2);
	if (argc > 2 && !strcmp(argv[1], "--doc-test")) { pm_conf_load(); return doc_test(argc - 2, argv + 2); }   /* 文件工具：不開畫面（見 doctools.c） */
	if (argc > 2 && !strcmp(argv[1], "--hostdoc-test")) { pm_conf_load(); return hostdoc_test(argc - 2, argv + 2); }   /* 主機醫生處理：不開畫面，要搭配假根目錄（見 hostdoc.c） */
	if (argc > 2 && !strcmp(argv[1], "--ctl-test")) { pm_conf_load(); return ctl_test(argc - 2, argv + 2); }   /* 查詢與處理：不開畫面，搭配假的 PATH 與資料夾（見 ctl.c、ctltest.sh） */
	if (pmwl_connect()) pm_ui_native = 1;   /* Wayland 工作階段：設定頁、確認視窗、對話視窗都走原生（沒有 XWayland 也能開）；POMELO_BACKEND=x11 或連不上照舊走 X */
	if (argc > 4 && !strcmp(argv[1], "--confirm")) {
		confirm_kind = argv[2];
		confirm_a = tilde(argv[3]);   /* 路徑太長時檔名會被截掉：家目錄寫成 ~ */
		confirm_b = !strcmp(argv[2], "copy") || !strcmp(argv[2], "move") ? tilde(argv[4]) : argv[4];
		if (argc > 5) confirm_fd = atoi(argv[5]);
		confirm_start = pm_now_ms();
		pm_ui_run(_("Pomelo 小幫手"), "pomelo-assistant", 540, doc_confirm_kind(confirm_kind) ? 540 : ctl_confirm_kind(confirm_kind) ? 460 : !strcmp(confirm_kind, "run") || !strcmp(confirm_kind, "hostfix") ? 480 : 340, build, tick_confirm, 1000, icon);
		return 1;   /* 直接關掉視窗＝不要 */
	}
	if (argc > 1 && !strcmp(argv[1], "--settings")) settings_mode = 1;
	if (argc > 1 && !strcmp(argv[1], "--english")) return eng_run(icon);
	int window_mode = argc > 1 && !strcmp(argv[1], "--window");
	if (argc > 1 && !strcmp(argv[1], "--autostart")) {   /* 登入時由 pomelo-session 叫：條件都符合才出現 */
		if (!brain_ready() || !pm_conf_int("assistant.pet", 1) || !pm_conf_int("assistant.autostart", 1) || pet_find(NULL)) return 0;
		return pet_main(NULL, 0);
	}
	if (!settings_mode && !brain_ready()) settings_mode = 1;   /* 還沒下載：直接開設定 */
	if (settings_mode)
		return pm_ui_run(_("Pomelo 小幫手"), "pomelo-assistant", 620, 720, build, tick, 300, icon);

	if (argc > 1 + window_mode) {
		Buf q = { 0 };
		for (int i = 1 + window_mode; i < argc; i++) { if (i > 1 + window_mode) bstr(&q, " "); bstr(&q, argv[i]); }
		snprintf(pending_q, sizeof pending_q, "%s", q.s);
		free(q.s);
	}
	/* 桌面上的小柚：已經在的話把問題轉給牠，不然就讓牠出來 */
	if (!window_mode && pm_conf_int("assistant.pet", 1)) {
		if (pet_forward(pending_q, listen_at_start)) return 0;
		return pet_main(pending_q, listen_at_start ? 2 : 1);
	}

	/* 對話視窗：螢幕上方中央的彈出視窗 */
	Display *d = pm_ui_native ? NULL : XOpenDisplay(NULL);
	int W = 560, right = 800, top = 40;
	Rect mon0;
	if (pm_ui_native && pmwl_outputs(&mon0, 1) > 0) right = mon0.x + (mon0.w + W) / 2;   /* 原生 Wayland：用第一個螢幕，不碰 X */
	else if (d) {
		int sw0 = DisplayWidth(d, DefaultScreen(d));
		right = (sw0 + W) / 2;
		XCloseDisplay(d);
	}
	if (!pending_q[0]) {   /* 有問題的話等視窗開好（tick）再問 */
		/* 視窗一開就在背景載入模型（使用者打字的同時就準備好了） */
		char *hb = NULL;
		if (http("GET", "/health", NULL, &hb) < 0) {
			char self[PATH_MAX];
			char *a[] = { (char *)self_exe(self, sizeof self), "--serve", NULL };
			spawn_detached(a);
		}
		free(hb);
		touch_last();
	}
	pm_ui_popover(right, top);
	return pm_ui_run(_("Pomelo 小幫手"), "pomelo-assistant", W, 200, build, tick, 120, icon);
}
