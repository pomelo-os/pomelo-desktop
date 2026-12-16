/* SPDX-License-Identifier: GPL-3.0-or-later */
/* models.c — AI 模型：載入在顯示記憶體裡的，以及磁碟上已安裝的。
 *
 * 偵測方式（可信度由高到低）：
 *   0 服務回報：Ollama /api/ps、llama-server /props 與 /v1/models、vLLM 等 OpenAI 相容服務的 /v1/models
 *   1 處理程序指令行：llama-server -m 模型.gguf --port 8080 -ngl 99 -c 4096
 *   2 推斷：使用顯卡的處理程序打開（fd／maps）的 .gguf／.safetensors／.onnx／.pt… 檔案，或由名稱與指令行認得的框架
 * 只查本機：127.0.0.1 與 UNIX socket，每次連線逾時 1 秒，失敗就略過；絕不掃描網路。
 * 只讀：只讀檔名與大小，不讀模型內容；唯一的寫入是使用者在設定開啟後的 Ollama「卸載」（keep_alive=0）。 */
#include "gpu.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ---------------------------------------------------------------- 迷你 HTTP 用戶端（只連本機） */
static long long mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000; }

int gp_http(const char *host, int port, const char *method, const char *path, const char *body, char **out, int tmo)
{
	*out = NULL;
	int unixs = host[0] == '/';
	if (!unixs && strcmp(host, "127.0.0.1")) return -1;      /* 只准連本機 */
	long long dl = mono() + tmo;
	int fd = socket(unixs ? AF_UNIX : AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) return -1;
	int r;
	if (unixs) {
		struct sockaddr_un a = { .sun_family = AF_UNIX };
		if (strlen(host) >= sizeof a.sun_path) { close(fd); return -1; }
		strcpy(a.sun_path, host);
		r = connect(fd, (struct sockaddr *)&a, sizeof a);
	} else {
		struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((unsigned short)port) };
		inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
		r = connect(fd, (struct sockaddr *)&a, sizeof a);
	}
	if (r < 0 && errno != EINPROGRESS) { close(fd); return -1; }
	if (r < 0) {
		struct pollfd pf = { fd, POLLOUT, 0 };
		long long left = dl - mono();
		if (left <= 0 || poll(&pf, 1, (int)left) <= 0) { close(fd); return -1; }
		int e = 0;
		socklen_t l = sizeof e;
		getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l);
		if (e) { close(fd); return -1; }
	}
	char req[2048];
	int rl = snprintf(req, sizeof req, "%s %s HTTP/1.0\r\nHost: localhost\r\nAccept: application/json\r\nConnection: close\r\n", method, path);
	if (body) rl += snprintf(req + rl, sizeof req - (size_t)rl, "Content-Type: application/json\r\nContent-Length: %zu\r\n", strlen(body));
	rl += snprintf(req + rl, sizeof req - (size_t)rl, "\r\n%s", body ? body : "");
	if (rl >= (int)sizeof req) { close(fd); return -1; }
	for (int off = 0; off < rl;) {
		struct pollfd pf = { fd, POLLOUT, 0 };
		long long left = dl - mono();
		if (left <= 0 || poll(&pf, 1, (int)left) <= 0) { close(fd); return -1; }
		ssize_t k = send(fd, req + off, (size_t)(rl - off), MSG_NOSIGNAL);
		if (k < 0 && errno != EAGAIN) { close(fd); return -1; }
		if (k > 0) off += (int)k;
	}
	size_t cap = 8192, n = 0;
	char *b = malloc(cap + 1);
	for (;;) {
		struct pollfd pf = { fd, POLLIN, 0 };
		long long left = dl - mono();
		if (left <= 0) { free(b); close(fd); return -1; }       /* 逾時：整個結果丟掉 */
		int pr = poll(&pf, 1, (int)left);
		if (pr <= 0) { free(b); close(fd); return -1; }
		if (n + 4096 > cap) { if (cap >= (4u << 20)) break; cap *= 2; b = realloc(b, cap + 1); }
		ssize_t k = recv(fd, b + n, cap - n, 0);
		if (k == 0) break;
		if (k < 0) { if (errno == EAGAIN) continue; break; }
		n += (size_t)k;
	}
	close(fd);
	b[n] = 0;
	int code = -1;
	if (n < 12 || strncmp(b, "HTTP/", 5)) { free(b); return -1; }
	code = atoi(b + 9);
	char *hb = strstr(b, "\r\n\r\n");
	if (!hb) { free(b); return code; }
	*hb = 0;
	char *bodyp = hb + 4;
	if (strcasestr(b, "transfer-encoding: chunked")) {                 /* 解 chunked */
		char *o = bodyp, *p = bodyp;
		for (;;) {
			unsigned long sz = strtoul(p, NULL, 16);
			char *nl = strstr(p, "\r\n");
			if (!nl || !sz) break;
			p = nl + 2;
			if (p + sz > b + n) sz = (unsigned long)(b + n - p);
			memmove(o, p, sz);
			o += sz; p += sz;
			if (!strncmp(p, "\r\n", 2)) p += 2;
		}
		*o = 0;
	}
	*out = strdup(bodyp);
	free(b);
	return code;
}

/* ---------------------------------------------------------------- 名稱解析 */
static int is_quant_at(const char *s, size_t *len)
{
	/* s 指向 token 開頭（大寫化後）；回傳 1 並設定長度 */
	size_t i = 0;
	static const char *const fixed[] = { "BF16", "F16", "F32", "FP16", "FP8", "MXFP4", "INT4", "INT8", "FP4" };
	for (size_t k = 0; k < LEN_(fixed); k++) { size_t l = strlen(fixed[k]); if (!strncmp(s, fixed[k], l) && !isalnum((unsigned char)s[l])) { *len = l; return 1; } }
	if (!strncmp(s, "IQ", 2) && isdigit((unsigned char)s[2])) i = 3;
	else if (s[0] == 'Q' && isdigit((unsigned char)s[1])) i = 2;
	else return 0;
	while (s[i] == '_' && (isupper((unsigned char)s[i + 1]) || isdigit((unsigned char)s[i + 1]))) { i++; while (isupper((unsigned char)s[i]) || isdigit((unsigned char)s[i])) i++; }
	*len = i;
	return 1;
}

void gp_parse_gguf_name(const char *file, char *quant, size_t qn, char *params, size_t pn)
{
	char up[256];
	quant[0] = params[0] = 0;
	const char *bn = strrchr(file, '/');
	bn = bn ? bn + 1 : file;
	size_t l = 0;
	for (; bn[l] && l < sizeof up - 1; l++) up[l] = (char)toupper((unsigned char)bn[l]);
	up[l] = 0;
	for (size_t i = 0; i < l; i++) {
		if (i && !strchr("-._ ", up[i - 1])) continue;
		size_t ql;
		if (!quant[0] && is_quant_at(up + i, &ql)) { snprintf(quant, qn, "%.*s", (int)ql, up + i); }
		if (!params[0] && isdigit((unsigned char)up[i])) {      /* 7B、8B、70B、1.5B、350M、8X7B */
			size_t j = i;
			while (isdigit((unsigned char)up[j]) || up[j] == '.') j++;
			if (up[j] == 'X' && isdigit((unsigned char)up[j + 1])) { j++; while (isdigit((unsigned char)up[j]) || up[j] == '.') j++; }
			if ((up[j] == 'B' || up[j] == 'M') && !isalpha((unsigned char)up[j + 1])) snprintf(params, pn, "%.*s", (int)(j - i + 1), up + i);
		}
	}
}

/* llama-server 的指令行：-m／--model、--port、-ngl／--n-gpu-layers、-c／--ctx-size */
int gp_cmd_model_info(const char *cmd, char *model, size_t mn, int *port, int *ngl, int *ctx)
{
	char t[600];
	gp_cpy(t, sizeof t, cmd);
	model[0] = 0; *port = 8080; *ngl = -1; *ctx = -1;
	int found = 0;
	char *sv, *tok = strtok_r(t, " ", &sv), *prev = NULL;
	while (tok) {
		const char *val = NULL;
		if (!strncmp(tok, "--model=", 8)) val = tok + 8;
		if (prev && (!strcmp(prev, "-m") || !strcmp(prev, "--model"))) { gp_cpy(model, mn, tok); found = 1; }
		else if (val) { gp_cpy(model, mn, val); found = 1; }
		else if (prev && !strcmp(prev, "--port")) *port = atoi(tok);
		else if (!strncmp(tok, "--port=", 7)) *port = atoi(tok + 7);
		else if (prev && (!strcmp(prev, "-ngl") || !strcmp(prev, "--n-gpu-layers") || !strcmp(prev, "--gpu-layers"))) *ngl = atoi(tok);
		else if (prev && (!strcmp(prev, "-c") || !strcmp(prev, "--ctx-size"))) *ctx = atoi(tok);
		prev = tok;
		tok = strtok_r(NULL, " ", &sv);
	}
	return found;
}

const char *gp_framework(const char *name, const char *cmd, int *conf)
{
	static const struct { const char *pat, *name; int conf; } fw[] = {
		{ "vllm", "vLLM", 1 }, { "llama-server", "llama.cpp", 1 }, { "llama-cli", "llama.cpp", 1 }, { "llama.cpp", "llama.cpp", 1 }, { "koboldcpp", "KoboldCpp", 1 },
		{ "ollama", "Ollama", 1 }, { "comfyui", "ComfyUI", 1 }, { "stable-diffusion-webui", "Stable Diffusion WebUI", 1 }, { "text-generation-webui", "text-generation-webui", 1 },
		{ "tritonserver", "Triton Inference Server", 1 }, { "lm studio", "LM Studio", 1 }, { "lm-studio", "LM Studio", 1 },
		{ "torchrun", "PyTorch", 2 }, { "tensorflow", "TensorFlow", 2 }, { "onnxruntime", "ONNX Runtime", 2 }, { "transformers", "Transformers", 2 },
	};
	char hay[700];
	snprintf(hay, sizeof hay, "%s %s", name, cmd);
	for (size_t i = 0; i < LEN_(fw); i++) if (strcasestr(hay, fw[i].pat)) { *conf = fw[i].conf; return fw[i].name; }
	*conf = 2;
	return NULL;
}

int gp_fit(long long size, const Snap *s)
{
	long long best = -1, sum = 0;
	for (int i = 0; i < s->n; i++) {
		const Gpu *g = &s->g[i];
		if (g->kind == GK_VIRTUAL || g->vtotal <= 0) continue;
		long long fr = g->vfree >= 0 ? g->vfree : g->vtotal - (g->vused > 0 ? g->vused : 0);
		if (fr > best) best = fr;
		sum += fr;
	}
	if (best < 0) return 3;
	long long need = size + size / 10 + (512LL << 20);      /* 模型 + 約 10% 開銷 + 約 512 MiB 的 KV cache 餘量（粗估） */
	return need <= best ? 0 : need <= sum ? 1 : 2;
}

/* ---------------------------------------------------------------- 取得服務 */
static int ollama_port(void)
{
	const char *t = getenv("POMELO_GPU_OLLAMA");
	if (t && *t) return atoi(t);
	const char *h = getenv("OLLAMA_HOST");
	if (h) { const char *c = strrchr(h, ':'); if (c && atoi(c + 1) > 0) return atoi(c + 1); }
	return 11434;
}

static void add_loaded(ModelSet *m, const GLoaded *l)
{
	if (m->nl < GP_MAXLOAD) m->l[m->nl++] = *l;
}

static int owner_gpu(const Snap *s, int pid, long long *vram)
{
	int g = -1;
	long long v = -1;
	for (int i = 0; i < s->np; i++) if (s->p[i].pid == pid) { g = s->p[i].gpu; if (s->p[i].vram >= 0) v = (v < 0 ? 0 : v) + s->p[i].vram; }
	if (vram) *vram = v;
	return g;
}

typedef struct { int pid; char name[64], cmd[300]; } PInfo_;

static int list_procs(PInfo_ *out, int max)
{
	char proc[PATH_MAX];
	gp_path(proc, sizeof proc, "proc", "");
	DIR *D = opendir(proc);
	int n = 0;
	if (!D) return 0;
	struct dirent *e;
	while ((e = readdir(D)) && n < max) {
		int pid = atoi(e->d_name);
		if (pid <= 1) continue;
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%d/cmdline", proc, pid);
		size_t len = 0;
		char *cl = gp_slurp(p, 4096, &len);
		if (!cl || !len) { free(cl); continue; }
		PInfo_ *pi = &out[n];
		pi->pid = pid;
		const char *av[48];
		int ac = 0;
		for (size_t i = 0; i < len && ac < 48;) { av[ac++] = cl + i; i += strlen(cl + i) + 1; }
		gp_mask_cmd(av, ac, pi->cmd, sizeof pi->cmd);
		const char *bn = strrchr(av[0], '/');
		gp_cpy(pi->name, sizeof pi->name, bn ? bn + 1 : av[0]);
		free(cl);
		n++;
	}
	closedir(D);
	return n;
}

static const char *base(const char *p) { const char *b = strrchr(p, '/'); return b ? b + 1 : p; }
static int model_ext(const char *f)
{
	static const char *const ex[] = { ".gguf", ".safetensors", ".onnx", ".pt", ".pth", ".ckpt", ".bin", ".engine", ".plan" };
	size_t l = strlen(f);
	for (size_t i = 0; i < LEN_(ex); i++) { size_t el = strlen(ex[i]); if (l > el && !strcmp(f + l - el, ex[i])) return 1; }
	return 0;
}

/* 處理程序開著（fd）或映射（maps）的模型檔；只看檔名與大小。回傳找到幾個 */
static int find_model_files(int pid, char paths[][300], int max)
{
	int n = 0;
	char proc[PATH_MAX], d[PATH_MAX];
	gp_path(proc, sizeof proc, "proc", "");
	snprintf(d, sizeof d, "%s/%d/fd", proc, pid);
	DIR *D = opendir(d);
	if (D) {
		struct dirent *e;
		while ((e = readdir(D)) && n < max) {
			if (e->d_name[0] == '.') continue;
			char lp[PATH_MAX], tg[PATH_MAX];
			snprintf(lp, sizeof lp, "%s/%s", d, e->d_name);
			ssize_t k = readlink(lp, tg, sizeof tg - 1);
			if (k <= 0) continue;
			tg[k] = 0;
			if (tg[0] == '/' && model_ext(tg)) { int dup = 0; for (int i = 0; i < n; i++) if (!strcmp(paths[i], tg)) dup = 1; if (!dup) gp_cpy(paths[n++], 300, tg); }
		}
		closedir(D);
	}
	snprintf(d, sizeof d, "%s/%d/maps", proc, pid);
	char *mp = gp_slurp(d, 1 << 20, NULL);
	if (mp) {
		for (char *l = strtok(mp, "\n"); l && n < max; l = strtok(NULL, "\n")) {
			char *s = strchr(l, '/');
			if (!s || !model_ext(s)) continue;
			char *dl = strstr(s, " (deleted)");
			if (dl) *dl = 0;
			int dup = 0;
			for (int i = 0; i < n; i++) if (!strcmp(paths[i], s)) dup = 1;
			if (!dup) gp_cpy(paths[n++], 300, s);
		}
		free(mp);
	}
	return n;
}

static long long fsize(const char *p) { struct stat st; return stat(p, &st) == 0 ? (long long)st.st_size : -1; }

static void query_openai(ModelSet *m, const char *host, int port, const char *src, int pid, const Snap *s, int conf, const char *unit_host)
{
	char *o;
	(void)unit_host;
	int c = gp_http(host, port, "GET", "/v1/models", NULL, &o, 1000);
	if (c != 200 || !o) { free(o); return; }
	JVal *j = gp_json(o);
	JVal *d = gp_jget(j, "data");
	for (int i = 0; d && i < d->n && i < 8; i++) {
		GLoaded l;
		memset(&l, 0, sizeof l);
		const char *id = gp_jstr(&d->kids[i], "id", "");
		if (!*id) continue;
		gp_cpy(l.name, sizeof l.name, base(id));
		gp_cpy(l.source, sizeof l.source, src);
		l.conf = conf; l.pid = pid; l.port = port; l.vram = l.size = -1; l.gpu = -1;
		if (pid > 0) l.gpu = owner_gpu(s, pid, &l.vram);
		snprintf(l.detail, sizeof l.detail, "%s", id);
		add_loaded(m, &l);
	}
	gp_json_free(j);
	free(o);
}

static void detect_ollama(const Snap *s, const GpCfg *cf, ModelSet *m, PInfo_ *pr, int np)
{
	int port = ollama_port();
	char *o = NULL;
	int c = gp_http("127.0.0.1", port, "GET", "/api/ps", NULL, &o, 1000);
	m->ollama_ok_http = c == 200;
	if (c == 200 && o) {
		m->ollama_up = 1;
		JVal *j = gp_json(o), *ms = gp_jget(j, "models");
		int ogpu = -1, multi = 0;
		for (int i = 0; i < s->np; i++) if (strcasestr(s->p[i].name, "ollama")) { if (ogpu >= 0 && ogpu != s->p[i].gpu) multi = 1; ogpu = s->p[i].gpu; }
		for (int i = 0; ms && i < ms->n; i++) {
			JVal *e = &ms->kids[i];
			GLoaded l;
			memset(&l, 0, sizeof l);
			gp_cpy(l.name, sizeof l.name, gp_jstr(e, "name", gp_jstr(e, "model", "?")));
			gp_cpy(l.source, sizeof l.source, "Ollama");
			l.size = (long long)gp_jnum(e, "size", -1);
			l.vram = (long long)gp_jnum(e, "size_vram", -1);
			l.ctx = (int)gp_jnum(e, "context_length", 0);
			l.port = port; l.conf = 0; l.gpu = -1; l.unloadable = cf->ollama_manage;
			JVal *dt = gp_jget(e, "details");
			snprintf(l.detail, sizeof l.detail, "%s %s %s", gp_jstr(dt, "family", ""), gp_jstr(dt, "parameter_size", ""), gp_jstr(dt, "quantization_level", ""));
			const char *ex = gp_jstr(e, "expires_at", "");
			time_t t = gp_parse_iso(ex);
			l.expires_at = !t ? 0 : t > time(NULL) + 3650L * 86400 ? -1 : t;
			if (ogpu >= 0 && !multi) l.gpu = ogpu;
			else if (!multi) { int cand = -1, k = 0; for (int g = 0; g < s->n; g++) if (s->g[g].kind != GK_VIRTUAL && s->g[g].vtotal > 0) { cand = g; k++; } if (k == 1) l.gpu = cand; }
			add_loaded(m, &l);
		}
		gp_json_free(j);
	}
	free(o);
	if (m->ollama_up) gp_cpy(m->ollama_state, sizeof m->ollama_state, "run");
	else {
		int have_proc = 0;
		for (int i = 0; i < np; i++) if (!strcmp(pr[i].name, "ollama")) have_proc = 1;
		if (have_proc) gp_cpy(m->ollama_state, sizeof m->ollama_state, "noresp");
		else if (gp_have("ollama") || gp_have("systemctl")) {
			if (gp_have("ollama")) {
				const char *av[] = { "systemctl", "is-active", "ollama", NULL };
				int st;
				char *r = gp_run(av, 1000, &st);
				gp_cpy(m->ollama_state, sizeof m->ollama_state, r && !strncmp(r, "active", 6) ? "noresp" : "stopped");
				free(r);
			}
		}
	}
}

void gp_models_detect(const Snap *s, const GpCfg *cf, ModelSet *m)
{
	m->nl = 0;
	m->ollama_up = m->ollama_ok_http = 0;
	m->ollama_state[0] = 0;
	static PInfo_ pr[2048];                             /* 只有背景執行緒會呼叫，不用鎖 */
	int np = list_procs(pr, 2048);
	detect_ollama(s, cf, m, pr, np);
	int handled_port[16], nh = 0;
	handled_port[nh++] = ollama_port();
	/* 小幫手自己的 llama-server（UNIX socket） */
	char socks[8][200];
	int ns = 0;
	const char *xr = getenv("XDG_RUNTIME_DIR");
	if (xr && *xr && strlen(xr) < 80) snprintf(socks[ns++], sizeof socks[0], "%s/pomelo-assistant.sock", xr);
	snprintf(socks[ns++], sizeof socks[0], "/tmp/pomelo-assistant-%d.sock", (int)getuid());
	const char *ex = getenv("POMELO_GPU_SOCKS");
	if (ex && *ex) { char t[400]; gp_cpy(t, sizeof t, ex); char *sv; for (char *p = strtok_r(t, ",", &sv); p && ns < 8; p = strtok_r(NULL, ",", &sv)) gp_cpy(socks[ns++], sizeof socks[0], p); }
	for (int k = 0; k < ns; k++) {
		if (access(socks[k], F_OK)) continue;
		char *o = NULL;
		int c = gp_http(socks[k], 0, "GET", "/props", NULL, &o, 1000);
		if (c != 200 || !o) { free(o); continue; }
		JVal *j = gp_json(o);
		GLoaded l;
		memset(&l, 0, sizeof l);
		char mp[300];
		gp_cpy(mp, sizeof mp, gp_jstr(j, "model_path", ""));
		JVal *gs = gp_jget(j, "default_generation_settings");
		l.ctx = (int)gp_jnum(gs, "n_ctx", gp_jnum(gp_jget(gs, "params"), "n_ctx", 0));
		gp_json_free(j);
		free(o);
		if (mp[0]) { gp_cpy(l.name, sizeof l.name, base(mp)); gp_cpy(l.path, sizeof l.path, mp); }
		else {
			free(NULL);
			char *o2 = NULL;
			if (gp_http(socks[k], 0, "GET", "/v1/models", NULL, &o2, 1000) == 200 && o2) { JVal *j2 = gp_json(o2); gp_cpy(l.name, sizeof l.name, base(gp_jstr(gp_jat(gp_jget(j2, "data"), 0), "id", "?"))); gp_json_free(j2); }
			free(o2);
		}
		gp_cpy(l.source, sizeof l.source, "llama.cpp（Pomelo）");
		l.conf = 0; l.size = l.path[0] ? fsize(l.path) : -1; l.vram = -1; l.gpu = -1;
		for (int i = 0; i < np; i++) if (strstr(pr[i].cmd, socks[k]) && strstr(pr[i].cmd, "llama")) { l.pid = pr[i].pid; break; }
		if (l.pid) l.gpu = owner_gpu(s, l.pid, &l.vram);
		snprintf(l.detail, sizeof l.detail, "UNIX socket");
		add_loaded(m, &l);
	}
	/* 一般的 llama-server（TCP）、vLLM：由處理程序反推出埠，再查 */
	for (int i = 0; i < np && m->nl < GP_MAXLOAD; i++) {
		int isl = !strncmp(pr[i].name, "llama-server", 12) || strstr(pr[i].cmd, "llama-server") == pr[i].cmd;
		int isv = strstr(pr[i].cmd, "vllm") != NULL && (strstr(pr[i].cmd, "serve") || strstr(pr[i].cmd, "api_server"));
		if (!isl && !isv) continue;
		int dup = 0;
		for (int k = 0; k < m->nl; k++) if (m->l[k].pid == pr[i].pid) dup = 1;
		if (dup || strstr(pr[i].cmd, "--host /")) continue;           /* UNIX socket 版已經處理過 */
		char model[300];
		int port, ngl, ctx;
		int has = gp_cmd_model_info(pr[i].cmd, model, sizeof model, &port, &ngl, &ctx);
		if (isv) {
			const char *pp = strstr(pr[i].cmd, "--port");
			port = pp ? atoi(pp + 6 + (pp[6] == '=' || pp[6] == ' ')) : 8000;
			if (port <= 0) port = 8000;
		}
		int before = m->nl;
		if (isl) {
			char *o = NULL;
			int c = gp_http("127.0.0.1", port, "GET", "/props", NULL, &o, 1000);
			if (c == 200 && o) {
				JVal *j = gp_json(o);
				const char *mp = gp_jstr(j, "model_path", model);
				GLoaded l;
				memset(&l, 0, sizeof l);
				gp_cpy(l.name, sizeof l.name, base(mp[0] ? mp : "?")); gp_cpy(l.path, sizeof l.path, mp);
				JVal *gs = gp_jget(j, "default_generation_settings");
				l.ctx = (int)gp_jnum(gs, "n_ctx", ctx);
				gp_cpy(l.source, sizeof l.source, "llama.cpp");
				l.conf = 0; l.pid = pr[i].pid; l.port = port; l.size = l.path[0] ? fsize(l.path) : -1;
				l.gpu = owner_gpu(s, l.pid, &l.vram);
				snprintf(l.detail, sizeof l.detail, "127.0.0.1:%d%s", port, ngl >= 0 ? (ngl > 0 ? "  -ngl " : "  -ngl 0") : "");
				if (ngl > 0) { size_t o2 = strlen(l.detail); snprintf(l.detail + o2, sizeof l.detail - o2, "%d", ngl); }
				add_loaded(m, &l);
				gp_json_free(j);
			} else if (has) {
				GLoaded l;
				memset(&l, 0, sizeof l);
				gp_cpy(l.name, sizeof l.name, base(model)); gp_cpy(l.path, sizeof l.path, model);
				gp_cpy(l.source, sizeof l.source, "llama.cpp");
				l.conf = 1; l.pid = pr[i].pid; l.port = port; l.ctx = ctx > 0 ? ctx : 0; l.size = fsize(model);
				l.gpu = owner_gpu(s, l.pid, &l.vram);
				snprintf(l.detail, sizeof l.detail, "127.0.0.1:%d（%s）", port, gp_tr("服務沒有回應，由指令行判斷"));
				add_loaded(m, &l);
			}
			free(o);
		} else query_openai(m, "127.0.0.1", port, "vLLM", pr[i].pid, s, 0, NULL);
		if (m->nl > before && nh < 16) handled_port[nh++] = port;
	}
	/* 選用：掃描本機常見的 AI 服務埠（使用者在設定勾選才做） */
	if (cf->scan_ports) {
		static const int ports[] = { 8000, 8080, 1234, 5000, 7860 };
		for (size_t k = 0; k < LEN_(ports); k++) {
			int h = 0;
			for (int i = 0; i < nh; i++) if (handled_port[i] == ports[k]) h = 1;
			if (h) continue;
			char src[28];
			snprintf(src, sizeof src, "%s", ports[k] == 1234 ? "LM Studio" : "OpenAI API");
			query_openai(m, "127.0.0.1", ports[k], src, 0, s, 0, NULL);
		}
	}
	/* 由處理程序反推（沒被服務回報涵蓋的 GPU 處理程序） */
	for (int i = 0; i < s->np && m->nl < GP_MAXLOAD; i++) {
		const GProc *p = &s->p[i];
		int dup = 0;
		for (int k = 0; k < m->nl; k++) if (m->l[k].pid == p->pid || (m->l[k].source[0] == 'O' && strcasestr(p->name, "ollama"))) dup = 1;
		if (dup || strcasestr(p->name, "ollama")) continue;
		int conf;
		const char *fw = gp_framework(p->name, p->cmd, &conf);
		char files[6][300];
		int nf = find_model_files(p->pid, files, 6);
		char model[300];
		int port, ngl, ctx;
		if (gp_cmd_model_info(p->cmd, model, sizeof model, &port, &ngl, &ctx) && model_ext(model)) { int have = 0; for (int q = 0; q < nf; q++) if (!strcmp(files[q], model)) have = 1; if (!have && nf < 6) gp_cpy(files[nf++], 300, model); }
		if (nf == 0 && !(fw && conf == 1)) continue;
		if (nf == 0) {
			GLoaded l;
			memset(&l, 0, sizeof l);
			gp_cpy(l.name, sizeof l.name, fw); gp_cpy(l.source, sizeof l.source, gp_tr("推斷"));
			l.conf = 2; l.pid = p->pid; l.vram = p->vram; l.gpu = p->gpu; l.size = -1;
			snprintf(l.detail, sizeof l.detail, "%s（PID %d）", gp_tr("由處理程序名稱判斷，沒有找到模型檔"), p->pid);
			add_loaded(m, &l);
			continue;
		}
		for (int q = 0; q < nf && m->nl < GP_MAXLOAD; q++) {
			GLoaded l;
			memset(&l, 0, sizeof l);
			gp_cpy(l.name, sizeof l.name, base(files[q])); gp_cpy(l.path, sizeof l.path, files[q]);
			gp_cpy(l.source, sizeof l.source, fw ? fw : gp_tr("推斷"));
			l.conf = fw && conf == 1 && !strstr(p->cmd, files[q]) ? 2 : (strstr(p->cmd, files[q]) ? 1 : 2);
			l.pid = p->pid; l.gpu = p->gpu; l.size = fsize(files[q]); l.vram = nf == 1 ? p->vram : -1;
			snprintf(l.detail, sizeof l.detail, "PID %d  %s", p->pid, p->name);
			add_loaded(m, &l);
		}
	}
	m->ts = time(NULL);
}

/* ---------------------------------------------------------------- 已安裝的模型 */
static void add_inst(ModelSet *m, const GInst *i) { if (m->ni < GP_MAXINST) m->i[m->ni++] = *i; }

static int dir_names(const char *path, char names[][256], int max)
{
	DIR *D = opendir(path);
	int n = 0;
	if (!D) return 0;
	struct dirent *e;
	while ((e = readdir(D)) && n < max) if (e->d_name[0] != '.') gp_cpy(names[n++], 256, e->d_name);
	closedir(D);
	return n;
}

/* Ollama：manifests/<主機>/<命名空間>/<模型>/<標籤>（JSON）；設定 blob 有格式、家族、參數量、量化 */
static void scan_ollama(const char *root, ModelSet *m)
{
	static char hs[8][256], ns[32][256], ms[64][256], ts[32][256];
	char d1[PATH_MAX];
	snprintf(d1, sizeof d1, "%s/manifests", root);
	int nh = dir_names(d1, hs, 8);
	for (int a = 0; a < nh; a++) {
		char p2[PATH_MAX];
		snprintf(p2, sizeof p2, "%s/%s", d1, hs[a]);
		int nn = dir_names(p2, ns, 32);
		for (int b = 0; b < nn; b++) {
			char p3[PATH_MAX];
			snprintf(p3, sizeof p3, "%s/%s", p2, ns[b]);
			char ns_[256];
			gp_cpy(ns_, sizeof ns_, ns[b]);
			int nm = dir_names(p3, ms, 64);
			static char mn[64][256];
			memcpy(mn, ms, sizeof mn);
			for (int c = 0; c < nm; c++) {
				char p4[PATH_MAX];
				snprintf(p4, sizeof p4, "%s/%s", p3, mn[c]);
				int nt = dir_names(p4, ts, 32);
				for (int d = 0; d < nt; d++) {
					char mf[PATH_MAX];
					snprintf(mf, sizeof mf, "%s/%s", p4, ts[d]);
					struct stat st;
					if (stat(mf, &st) || !S_ISREG(st.st_mode)) continue;
					char *t = gp_slurp(mf, 1 << 20, NULL);
					JVal *j = gp_json(t);
					free(t);
					if (!j) continue;
					GInst in;
					memset(&in, 0, sizeof in);
					snprintf(in.name, sizeof in.name, "%s%s%s:%s", strcmp(ns_, "library") ? ns_ : "", strcmp(ns_, "library") ? "/" : "", mn[c], ts[d]);
					gp_cpy(in.source, sizeof in.source, "Ollama");
					gp_cpy(in.path, sizeof in.path, mf);
					in.mtime = st.st_mtime;
					in.size = (long long)gp_jnum(gp_jget(j, "config"), "size", 0);
					JVal *ly = gp_jget(j, "layers");
					for (int k = 0; ly && k < ly->n; k++) in.size += (long long)gp_jnum(&ly->kids[k], "size", 0);
					const char *dg = gp_jstr(gp_jget(j, "config"), "digest", "");
					if (!strncmp(dg, "sha256:", 7)) {
						char bp[PATH_MAX];
						snprintf(bp, sizeof bp, "%s/blobs/sha256-%s", root, dg + 7);
						char *ct = gp_slurp(bp, 65536, NULL);
						JVal *cj = gp_json(ct);
						free(ct);
						if (cj) {
							gp_cpy(in.format, sizeof in.format, gp_jstr(cj, "model_format", "gguf"));
							gp_cpy(in.family, sizeof in.family, gp_jstr(cj, "model_family", ""));
							gp_cpy(in.params, sizeof in.params, gp_jstr(cj, "model_type", ""));
							gp_cpy(in.quant, sizeof in.quant, gp_jstr(cj, "file_type", ""));
							gp_json_free(cj);
						}
					}
					if (!in.format[0]) gp_cpy(in.format, sizeof in.format, "gguf");
					gp_json_free(j);
					add_inst(m, &in);
				}
			}
		}
	}
}

/* Hugging Face 快取：models--組織--名稱；大小 = blobs 內檔案加總 */
static void scan_hf(const char *hub, ModelSet *m)
{
	static char repos[128][256];
	int n = dir_names(hub, repos, 128);
	for (int r = 0; r < n; r++) {
		if (strncmp(repos[r], "models--", 8)) continue;
		GInst in;
		memset(&in, 0, sizeof in);
		gp_cpy(in.name, sizeof in.name, repos[r] + 8);
		for (char *p = in.name; (p = strstr(p, "--")); ) { *p = '/'; memmove(p + 1, p + 2, strlen(p + 2) + 1); }
		gp_cpy(in.source, sizeof in.source, "Hugging Face");
		snprintf(in.path, sizeof in.path, "%s/%s", hub, repos[r]);
		static char bl[256][256];
		char bd[PATH_MAX];
		snprintf(bd, sizeof bd, "%s/blobs", in.path);
		int nb = dir_names(bd, bl, 256);
		for (int b = 0; b < nb; b++) {
			char bp[PATH_MAX];
			snprintf(bp, sizeof bp, "%s/%s", bd, bl[b]);
			struct stat st;
			if (stat(bp, &st) == 0 && S_ISREG(st.st_mode)) { in.size += st.st_size; if (st.st_mtime > in.mtime) in.mtime = st.st_mtime; }
		}
		char sd[PATH_MAX];
		snprintf(sd, sizeof sd, "%s/snapshots", in.path);
		static char sn[8][256], fl[64][256];
		int nsn = dir_names(sd, sn, 8);
		for (int a = 0; a < nsn && !in.format[0]; a++) {
			char fd2[PATH_MAX];
			snprintf(fd2, sizeof fd2, "%s/%s", sd, sn[a]);
			int nf = dir_names(fd2, fl, 64);
			for (int f = 0; f < nf; f++) {
				if (strstr(fl[f], ".gguf")) { gp_cpy(in.format, sizeof in.format, "gguf"); gp_parse_gguf_name(fl[f], in.quant, sizeof in.quant, in.params, sizeof in.params); }
				else if (strstr(fl[f], ".safetensors")) gp_cpy(in.format, sizeof in.format, "safetensors");
				else if (!in.format[0] && strstr(fl[f], ".bin")) gp_cpy(in.format, sizeof in.format, "bin");
			}
		}
		if (!in.format[0]) gp_cpy(in.format, sizeof in.format, "—");
		if (in.size > 0) add_inst(m, &in);
	}
}

/* 資料夾裡的 .gguf／.onnx／.safetensors（最深 4 層） */
static void scan_dir(const char *dir, const char *src, int depth, ModelSet *m)
{
	if (depth > 4) return;
	DIR *D = opendir(dir);
	if (!D) return;
	struct dirent *e;
	while ((e = readdir(D)) && m->ni < GP_MAXINST) {
		if (e->d_name[0] == '.') continue;
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
		struct stat st;
		if (stat(p, &st)) continue;
		if (S_ISDIR(st.st_mode)) { scan_dir(p, src, depth + 1, m); continue; }
		const char *ext = strrchr(e->d_name, '.');
		if (!ext || (strcmp(ext, ".gguf") && strcmp(ext, ".onnx") && strcmp(ext, ".safetensors"))) continue;
		if (!strcmp(ext, ".safetensors") && st.st_size < (64 << 20)) continue;    /* 太小的是設定或分片的碎片 */
		GInst in;
		memset(&in, 0, sizeof in);
		gp_cpy(in.name, sizeof in.name, e->d_name);
		gp_cpy(in.source, sizeof in.source, strstr(p, "lmstudio") || strstr(p, "lm-studio") ? "LM Studio" : src);
		gp_cpy(in.path, sizeof in.path, p);
		gp_cpy(in.format, sizeof in.format, ext + 1);
		if (!strcmp(ext, ".gguf")) gp_parse_gguf_name(e->d_name, in.quant, sizeof in.quant, in.params, sizeof in.params);
		in.size = st.st_size; in.mtime = st.st_mtime;
		add_inst(m, &in);
	}
	closedir(D);
}

void gp_models_installed(const Snap *s, const GpCfg *cf, ModelSet *m)
{
	m->ni = 0;
	const char *home = getenv("HOME");
	if (!home) home = "/nonexistent";
	char p[PATH_MAX];
	const char *om = getenv("OLLAMA_MODELS");
	if (om && *om) scan_ollama(om, m);
	else { snprintf(p, sizeof p, "%s/.ollama/models", home); scan_ollama(p, m); if (access("/usr/share/ollama/.ollama/models/manifests", R_OK) == 0) scan_ollama("/usr/share/ollama/.ollama/models", m); }
	const char *hf = getenv("HUGGINGFACE_HUB_CACHE");
	if (hf && *hf) scan_hf(hf, m);
	else { const char *hh = getenv("HF_HOME"); if (hh && *hh) snprintf(p, sizeof p, "%s/hub", hh); else snprintf(p, sizeof p, "%s/.cache/huggingface/hub", home); scan_hf(p, m); }
	const char *xd = getenv("XDG_DATA_HOME");
	if (xd && *xd) snprintf(p, sizeof p, "%s/pomelo/assistant/models", xd); else snprintf(p, sizeof p, "%s/.local/share/pomelo/assistant/models", home);
	scan_dir(p, "llama.cpp（Pomelo）", 0, m);
	snprintf(p, sizeof p, "%s/models", home); scan_dir(p, gp_tr("資料夾"), 0, m);
	snprintf(p, sizeof p, "%s/.lmstudio/models", home); scan_dir(p, "LM Studio", 0, m);
	snprintf(p, sizeof p, "%s/.cache/lm-studio/models", home); scan_dir(p, "LM Studio", 0, m);
	char dirs[512];
	gp_cpy(dirs, sizeof dirs, cf->model_dirs);
	char *sv;
	for (char *d = strtok_r(dirs, ":", &sv); d; d = strtok_r(NULL, ":", &sv)) scan_dir(d, gp_tr("資料夾"), 0, m);
	/* 依最後修改時間，新的在前 */
	for (int i = 1; i < m->ni; i++) { GInst t = m->i[i]; int j = i - 1; while (j >= 0 && m->i[j].mtime < t.mtime) { m->i[j + 1] = m->i[j]; j--; } m->i[j + 1] = t; }
	for (int i = 0; i < m->ni; i++) {
		m->i[i].fit = gp_fit(m->i[i].size, s);
		m->i[i].loaded = 0;
		for (int k = 0; k < m->nl; k++) if (!strcmp(m->l[k].name, m->i[i].name) || (m->l[k].path[0] && !strcmp(m->l[k].path, m->i[i].path))) m->i[i].loaded = 1;
	}
}

/* ---------------------------------------------------------------- Ollama 的唯一寫入：卸載（keep_alive = 0），要使用者在設定勾選並確認 */
static void jq(char *out, size_t n, const char *s)
{
	size_t o = 0;
	for (; *s && o + 3 < n; s++) { if (*s == '"' || *s == '\\') out[o++] = '\\'; if ((unsigned char)*s >= 0x20) out[o++] = *s; }
	out[o] = 0;
}
int gp_ollama_unload(const char *name, char *err, size_t en)
{
	char q[300], body[400];
	jq(q, sizeof q, name);
	snprintf(body, sizeof body, "{\"model\":\"%s\",\"keep_alive\":0}", q);
	char *o = NULL;
	int c = gp_http("127.0.0.1", ollama_port(), "POST", "/api/generate", body, &o, 3000);
	free(o);
	if (c == 200) return 0;
	snprintf(err, en, "HTTP %d", c);
	return -1;
}
int gp_ollama_show(const char *name, char *params, size_t pn, char *quant, size_t qn, char *family, size_t fn)
{
	char q[300], body[400];
	jq(q, sizeof q, name);
	snprintf(body, sizeof body, "{\"model\":\"%s\"}", q);
	char *o = NULL;
	int c = gp_http("127.0.0.1", ollama_port(), "POST", "/api/show", body, &o, 2000);
	if (c != 200 || !o) { free(o); return -1; }
	JVal *j = gp_json(o), *d = gp_jget(j, "details");
	gp_cpy(params, pn, gp_jstr(d, "parameter_size", ""));
	gp_cpy(quant, qn, gp_jstr(d, "quantization_level", ""));
	gp_cpy(family, fn, gp_jstr(d, "family", ""));
	gp_json_free(j);
	free(o);
	return 0;
}
