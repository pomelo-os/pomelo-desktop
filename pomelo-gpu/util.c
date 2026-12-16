/* SPDX-License-Identifier: GPL-3.0-or-later */
/* util.c — 小工具：字串、檔案、子行程、JSON、容器 ID 解析、敏感參數遮蔽、pci.ids */
#include "gpu.h"
#include <ctype.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/stat.h>

const char *(*gp_tr_hook)(const char *);
const char *gp_tr(const char *s) { return gp_tr_hook ? gp_tr_hook(s) : s; }

size_t gp_cpy(char *d, size_t n, const char *s)
{
	if (!n) return 0;
	if (!s) s = "";
	size_t l = strlen(s);
	if (l >= n) {
		l = n - 1;
		while (l && ((unsigned char)s[l] & 0xC0) == 0x80) l--;      /* 不切在 UTF-8 字元中間 */
	}
	memcpy(d, s, l);
	d[l] = 0;
	return l;
}

char *gp_slurp(const char *path, size_t max, size_t *len)
{
	FILE *f = fopen(path, "re");
	if (!f) return NULL;
	size_t cap = 4096, n = 0;
	char *b = malloc(cap + 1);
	while (b) {
		size_t r = fread(b + n, 1, cap - n, f);
		n += r;
		if (n < cap) break;
		if (max && n >= max) break;
		cap *= 2;
		char *nb = realloc(b, cap + 1);
		if (!nb) { free(b); b = NULL; break; }
		b = nb;
	}
	fclose(f);
	if (!b) return NULL;
	if (max && n > max) n = max;
	b[n] = 0;
	if (len) *len = n;
	return b;
}

int gp_readstr(const char *path, char *out, size_t n)
{
	out[0] = 0;
	FILE *f = fopen(path, "re");
	if (!f) return 0;
	if (!fgets(out, (int)n, f)) { fclose(f); out[0] = 0; return 0; }
	fclose(f);
	out[strcspn(out, "\r\n")] = 0;
	return 1;
}

long long gp_readll(const char *path, long long def)
{
	char b[64];
	if (!gp_readstr(path, b, sizeof b) || !b[0]) return def;
	char *e;
	long long v = strtoll(b, &e, 0);
	return e == b ? def : v;
}

const char *gp_root(const char *what)
{
	const char *e = getenv(!strcmp(what, "sys") ? "POMELO_GPU_SYSFS" : "POMELO_GPU_PROC");
	if (e && *e) return e;
	return !strcmp(what, "sys") ? "/sys" : "/proc";
}

void gp_path(char *out, size_t n, const char *root, const char *rel)
{
	snprintf(out, n, "%s%s%s", gp_root(root), *rel == '/' ? "" : "/", rel);
}

void gp_human(char *out, size_t n, double b)
{
	static const char *u[] = { "B", "KiB", "MiB", "GiB", "TiB" };
	int i = 0;
	if (b < 0) { gp_cpy(out, n, "—"); return; }
	while (b >= 1024 && i < 4) { b /= 1024; i++; }
	if (i == 0) snprintf(out, n, "%.0f %s", b, u[i]);
	else snprintf(out, n, b >= 100 ? "%.0f %s" : b >= 10 ? "%.1f %s" : "%.2f %s", b, u[i]);
}

int gp_have(const char *cmd)
{
	const char *p = getenv("PATH");
	char buf[PATH_MAX];
	if (strchr(cmd, '/')) return access(cmd, X_OK) == 0;
	while (p && *p) {
		size_t l = strcspn(p, ":");
		snprintf(buf, sizeof buf, "%.*s/%s", (int)l, p, cmd);
		struct stat st;
		if (!stat(buf, &st) && S_ISREG(st.st_mode) && access(buf, X_OK) == 0) return 1;
		p += l + (p[l] ? 1 : 0);
	}
	return 0;
}

/* 執行 argv，收標準輸出（標準錯誤併進去）；逾時就砍掉。沒有經過 shell。 */
char *gp_run(const char *const *argv, int timeout_ms, int *status)
{
	int fd[2];
	if (status) *status = -1;
	if (pipe2(fd, O_CLOEXEC)) return NULL;
	pid_t pid = fork();
	if (pid < 0) { close(fd[0]); close(fd[1]); return NULL; }
	if (pid == 0) {
		setsid();
		int nul = open("/dev/null", O_RDONLY);
		if (nul >= 0) dup2(nul, 0);
		dup2(fd[1], 1);
		dup2(fd[1], 2);
		setenv("LC_ALL", "C", 1);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(fd[1]);
	size_t cap = 4096, n = 0;
	char *b = malloc(cap + 1);
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	int killed = 0;
	for (;;) {
		clock_gettime(CLOCK_MONOTONIC, &t1);
		long el = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
		if (el >= timeout_ms) { kill(-pid, SIGKILL); killed = 1; break; }
		struct pollfd pf = { fd[0], POLLIN, 0 };
		int r = poll(&pf, 1, (int)(timeout_ms - el));
		if (r < 0) break;
		if (r == 0) continue;
		if (n + 4096 > cap && cap < (1u << 22)) { cap *= 2; b = realloc(b, cap + 1); }
		ssize_t k = read(fd[0], b + n, cap - n);
		if (k <= 0) break;
		n += (size_t)k;
		if (n >= cap) break;
	}
	b[n] = 0;
	close(fd[0]);
	int st = 0;
	waitpid(pid, &st, 0);
	if (status) *status = killed ? -2 : WIFEXITED(st) ? WEXITSTATUS(st) : -1;
	return b;
}

/* ---------------------------------------------------------------- 設定 */
void gp_cfg_load(GpCfg *c)
{
	*c = (GpCfg){ .interval_ms = 1000, .temp_warn = 85, .temp_crit = 90, .mem_warn = 90, .mem_crit = 97 };
	const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
	char p[PATH_MAX];
	if (x && *x) snprintf(p, sizeof p, "%s/pomelo/settings.conf", x);
	else snprintf(p, sizeof p, "%s/.config/pomelo/settings.conf", h ? h : "/nonexistent");
	char *t = gp_slurp(p, 1 << 20, NULL);
	if (!t) return;
	for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) {
		while (*l == ' ') l++;
		if (strncmp(l, "gpu.", 4)) continue;
		char *eq = strchr(l, '=');
		if (!eq) continue;
		*eq = 0;
		char *k = l + 4, *v = eq + 1;
		for (char *e = eq - 1; e >= l && *e == ' '; e--) *e = 0;
		while (*v == ' ') v++;
		for (char *e = v + strlen(v); e > v && (e[-1] == ' ' || e[-1] == '\r'); e--) e[-1] = 0;
		int iv = atoi(v);
		if (!strcmp(k, "backend")) c->backend = !strcmp(v, "nvml") ? 1 : !strcmp(v, "smi") ? 2 : 0;
		else if (!strcmp(k, "interval")) c->interval_ms = iv < 500 ? 500 : iv > 5000 ? 5000 : iv;
		else if (!strcmp(k, "temp_warn")) c->temp_warn = iv;
		else if (!strcmp(k, "temp_crit")) c->temp_crit = iv;
		else if (!strcmp(k, "mem_warn")) c->mem_warn = iv;
		else if (!strcmp(k, "mem_crit")) c->mem_crit = iv;
		else if (!strcmp(k, "notify")) c->notify = iv;
		else if (!strcmp(k, "scan_ports")) c->scan_ports = iv;
		else if (!strcmp(k, "ollama_manage")) c->ollama_manage = iv;
		else if (!strcmp(k, "model_dirs")) gp_cpy(c->model_dirs, sizeof c->model_dirs, v);
		else if (!strcmp(k, "off")) gp_cpy(c->off, sizeof c->off, v);
	}
	free(t);
}

/* ---------------------------------------------------------------- 敏感參數遮蔽 */
static int has_word(const char *s, size_t l, const char *w)
{
	size_t wl = strlen(w);
	for (size_t i = 0; i + wl <= l; i++) if (!strncasecmp(s + i, w, wl)) return 1;
	return 0;
}
static int sens_key(const char *s, size_t l)
{
	static const char *const w[] = { "token", "password", "passwd", "secret", "apikey", "api-key", "api_key", "auth", "credential", "bearer", "pwd", "passphrase", "private" };
	for (size_t i = 0; i < LEN_(w); i++) if (has_word(s, l, w[i])) return 1;
	/* 單獨的 key（例如 --key、-key）也算；hf-hub-key 等含 key 但其實是檔案的情況寧可遮 */
	return has_word(s, l, "key") && !has_word(s, l, "keep") && !has_word(s, l, "keyboard");
}
static int sens_value(const char *s)
{
	static const char *const pre[] = { "hf_", "sk-", "ghp_", "gho_", "xoxb-", "xoxp-", "AKIA", "eyJ", "glpat-", "AIza", "Bearer " };
	for (size_t i = 0; i < LEN_(pre); i++) if (!strncmp(s, pre[i], strlen(pre[i])) && strlen(s) >= strlen(pre[i]) + 6) return 1;
	return 0;
}
void gp_mask_cmd(const char *const *argv, int n, char *out, size_t on)
{
	size_t o = 0;
	int mask_next = 0;
	out[0] = 0;
	for (int i = 0; i < n && o + 2 < on; i++) {
		char tmp[512];
		const char *a = argv[i];
		if (mask_next) { gp_cpy(tmp, sizeof tmp, "***"); mask_next = 0; }
		else {
			const char *eq = strchr(a, '=');
			const char *at = strstr(a, "://");
			if (a[0] == '-' && a[1] == '-' && !eq && sens_key(a, strlen(a))) { gp_cpy(tmp, sizeof tmp, a); mask_next = 1; }
			else if (eq && (a[0] == '-' || isupper((unsigned char)a[0]) || islower((unsigned char)a[0])) && sens_key(a, (size_t)(eq - a))) snprintf(tmp, sizeof tmp, "%.*s=***", (int)(eq - a), a);
			else if (sens_value(a)) gp_cpy(tmp, sizeof tmp, "***");
			else if (at && strchr(at + 3, '@') && strchr(at + 3, ':') && strchr(at + 3, ':') < strchr(at + 3, '@') && strchr(at + 3, '@') < at + 3 + strcspn(at + 3, "/")) {
				snprintf(tmp, sizeof tmp, "%.*s***@%s", (int)(at + 3 - a), a, strchr(at + 3, '@') + 1);   /* user:pass@host */
			} else gp_cpy(tmp, sizeof tmp, a);
		}
		size_t l = strlen(tmp);
		if (o + l + 2 >= on) break;
		if (o) out[o++] = ' ';
		memcpy(out + o, tmp, l);
		o += l;
		out[o] = 0;
	}
}

/* ---------------------------------------------------------------- 容器 ID */
static int is_hex64(const char *s) { for (int i = 0; i < 64; i++) if (!isxdigit((unsigned char)s[i]) || isupper((unsigned char)s[i])) return 0; return !isxdigit((unsigned char)s[64]); }

/* 解析 /proc/<pid>/cgroup 的內容（cgroup v1 與 v2 都適用）。回傳 1 = 在容器裡；unit = systemd 服務（沒有就空字串） */
int gp_container_parse(const char *cg, char *kind, size_t kn, char *id, size_t in, char *unit, size_t un)
{
	static const struct { const char *pre, *kind; } pats[] = {
		{ "docker-", "docker" }, { "docker/", "docker" }, { "libpod-", "podman" }, { "libpod_parent/libpod-", "podman" }, { "cri-containerd-", "k3s" },
		{ "crio-", "cri-o" }, { "containerd/", "containerd" }, { "k3s/", "k3s" }, { "kubepods/", "k3s" }, { "garden/", "garden" }, { "lxc/", "lxc" },
	};
	kind[0] = id[0] = unit[0] = 0;
	const char *p = cg;
	int found = 0;
	while (*p) {
		const char *e = strchr(p, '\n');
		size_t l = e ? (size_t)(e - p) : strlen(p);
		char line[1024];
		snprintf(line, sizeof line, "%.*s", (int)(l < sizeof line - 1 ? l : sizeof line - 1), p);
		p += l + (e ? 1 : 0);
		char *path = strchr(line, ':');
		if (!path) continue;
		path = strchr(path + 1, ':');
		if (!path) continue;
		path++;
		/* 服務：最後一個 .service（user@1000.service 算使用者管理器，不是服務） */
		if (!unit[0]) {
			char *sv = NULL;
			for (char *q = path; (q = strstr(q, ".service")); q += 8) {
				char *st = q;
				while (st > path && st[-1] != '/') st--;
				if (strncmp(st, "user@", 5) && strncmp(st, "docker-", 7) && strncmp(st, "containerd", 10)) sv = st;
				if (sv == st) { char *en = q + 8; gp_cpy(unit, un, sv); if ((size_t)(en - sv) < un) unit[en - sv] = 0; }
			}
		}
		if (found) continue;
		for (size_t i = 0; i < LEN_(pats) && !found; i++) {
			char *m = strstr(path, pats[i].pre);
			if (!m) continue;
			m += strlen(pats[i].pre);
			if (!strcmp(pats[i].kind, "lxc")) { gp_cpy(kind, kn, "lxc"); size_t k = strcspn(m, "/"); snprintf(id, in, "%.*s", (int)(k < in - 1 ? k : in - 1), m); found = 1; break; }
			/* kubepods/burstable/podXXX/<64hex> 與 containerd/<hex> 等：往後找 64 碼十六進位 */
			const char *h = m;
			while (*h && !is_hex64(h)) { h = strpbrk(h, "/-"); if (!h) break; h++; }
			if (h && is_hex64(h)) { gp_cpy(kind, kn, pats[i].kind); snprintf(id, in, "%.12s", h); found = 1; }
		}
		if (!found && (strstr(path, "kubepods"))) {
			const char *h = path;
			while (*h && !is_hex64(h)) { h = strpbrk(h, "/-"); if (!h) break; h++; }
			if (h && is_hex64(h)) { gp_cpy(kind, kn, "k3s"); snprintf(id, in, "%.12s", h); found = 1; }
		}
	}
	return found;
}

/* ---------------------------------------------------------------- pci.ids */
static char *pci_ids_text;
static int pci_ids_tried;
static void pci_load(void)
{
	if (pci_ids_tried) return;
	pci_ids_tried = 1;
	static const char *const f[] = { "/usr/share/hwdata/pci.ids", "/usr/share/misc/pci.ids", "/usr/share/pci.ids", "/usr/share/hwdata/pci.ids.gz" };
	const char *ov = getenv("POMELO_GPU_PCIIDS");
	if (ov && *ov) { pci_ids_text = gp_slurp(ov, 16 << 20, NULL); return; }
	for (size_t i = 0; i < 3 && !pci_ids_text; i++) pci_ids_text = gp_slurp(f[i], 16 << 20, NULL);
}
void gp_pci_vendor(unsigned vid, char *out, size_t n)
{
	out[0] = 0;
	pci_load();
	if (!pci_ids_text) return;
	char key[8];
	snprintf(key, sizeof key, "\n%04x  ", vid);
	char *p = strstr(pci_ids_text, key);
	if (!p) return;
	p += 7;
	gp_cpy(out, n, p);
	out[strcspn(out, "\n")] = 0;
}
void gp_pci_name(unsigned vid, unsigned did, char *out, size_t n)
{
	out[0] = 0;
	pci_load();
	if (!pci_ids_text) return;
	char key[8];
	snprintf(key, sizeof key, "\n%04x  ", vid);
	char *p = strstr(pci_ids_text, key);
	if (!p) return;
	p += 7;
	char vend[96];
	gp_cpy(vend, sizeof vend, p);
	vend[strcspn(vend, "\n")] = 0;
	p = strchr(p, '\n');
	char dk[8];
	snprintf(dk, sizeof dk, "\t%04x  ", did);
	while (p && *p) {
		p++;
		if (*p == '#') { p = strchr(p, '\n'); continue; }
		if (*p != '\t') break;            /* 下一個廠商 */
		if (!strncmp(p, dk, 7)) {
			char nm[120];
			gp_cpy(nm, sizeof nm, p + 7);
			nm[strcspn(nm, "\n")] = 0;
			char *br = strrchr(nm, '[');        /* 「GA102 [GeForce RTX 3090]」→ 取括號裡 */
			if (br && strchr(br, ']')) { br++; *strchr(br, ']') = 0; memmove(nm, br, strlen(br) + 1); }
			const char *vs = !strncmp(vend, "NVIDIA", 6) ? "NVIDIA" : !strncmp(vend, "Advanced Micro", 14) ? "AMD" : !strncmp(vend, "Intel", 5) ? "Intel" : vend;
			if (!strncasecmp(nm, vs, strlen(vs))) snprintf(out, n, "%s", nm);
			else if (!strncmp(nm, "Radeon", 6) || !strncmp(nm, "GeForce", 7)) snprintf(out, n, "%s %s", vs, nm);
			else snprintf(out, n, "%s %s", vs, nm);
			return;
		}
		p = strchr(p, '\n');
	}
}

/* ---------------------------------------------------------------- JSON（只夠讀 Ollama、llama-server 的回應） */
static const char *jskip(const char *s) { while (*s == ' ' || *s == '\n' || *s == '\t' || *s == '\r') s++; return s; }
static const char *jparse(const char *s, JVal *v, int depth);
static char *jstr_parse(const char **ps)
{
	const char *s = *ps + 1;
	size_t cap = 64, n = 0;
	char *o = malloc(cap);
	while (*s && *s != '"') {
		if (n + 8 > cap) { cap *= 2; o = realloc(o, cap); }
		if (*s == '\\') {
			s++;
			switch (*s) {
			case 'n': o[n++] = '\n'; break;
			case 't': o[n++] = '\t'; break;
			case 'r': o[n++] = '\r'; break;
			case 'b': o[n++] = '\b'; break;
			case 'f': o[n++] = '\f'; break;
			case 'u': {
				unsigned c = 0;
				for (int i = 1; i <= 4 && isxdigit((unsigned char)s[i]); i++) c = c * 16 + (unsigned)(isdigit((unsigned char)s[i]) ? s[i] - '0' : (s[i] | 32) - 'a' + 10);
				s += 4;
				if (c >= 0xD800 && c < 0xDC00 && s[1] == '\\' && s[2] == 'u') {
					unsigned d = 0;
					for (int i = 3; i <= 6 && isxdigit((unsigned char)s[i]); i++) d = d * 16 + (unsigned)(isdigit((unsigned char)s[i]) ? s[i] - '0' : (s[i] | 32) - 'a' + 10);
					c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00);
					s += 6;
				}
				if (c < 0x80) o[n++] = (char)c;
				else if (c < 0x800) { o[n++] = (char)(0xC0 | c >> 6); o[n++] = (char)(0x80 | (c & 63)); }
				else if (c < 0x10000) { o[n++] = (char)(0xE0 | c >> 12); o[n++] = (char)(0x80 | ((c >> 6) & 63)); o[n++] = (char)(0x80 | (c & 63)); }
				else { o[n++] = (char)(0xF0 | c >> 18); o[n++] = (char)(0x80 | ((c >> 12) & 63)); o[n++] = (char)(0x80 | ((c >> 6) & 63)); o[n++] = (char)(0x80 | (c & 63)); }
				break;
			}
			default: o[n++] = *s;
			}
			if (*s) s++;
		} else o[n++] = *s++;
	}
	o[n] = 0;
	*ps = *s ? s + 1 : s;
	return o;
}
static const char *jparse(const char *s, JVal *v, int depth)
{
	memset(v, 0, sizeof *v);
	s = jskip(s);
	if (depth > 24 || !*s) return NULL;
	if (*s == '"') { v->t = J_STR; v->s = jstr_parse(&s); return s; }
	if (*s == '{' || *s == '[') {
		int obj = *s == '{';
		v->t = obj ? J_OBJ : J_ARR;
		s = jskip(s + 1);
		int cap = 0;
		while (*s && *s != '}' && *s != ']') {
			if (v->n >= cap) { cap = cap ? cap * 2 : 8; v->kids = realloc(v->kids, (size_t)cap * sizeof(JVal)); }
			JVal *k = &v->kids[v->n];
			char *key = NULL;
			if (obj) {
				if (*s != '"') return NULL;
				key = jstr_parse(&s);
				s = jskip(s);
				if (*s != ':') { free(key); return NULL; }
				s++;
			}
			s = jparse(s, k, depth + 1);
			if (!s) { free(key); return NULL; }
			k->key = key;
			v->n++;
			s = jskip(s);
			if (*s == ',') s = jskip(s + 1);
		}
		return *s ? s + 1 : s;
	}
	if (!strncmp(s, "true", 4)) { v->t = J_BOOL; v->num = 1; return s + 4; }
	if (!strncmp(s, "false", 5)) { v->t = J_BOOL; return s + 5; }
	if (!strncmp(s, "null", 4)) { v->t = J_NULL; return s + 4; }
	char *e;
	double d = strtod(s, &e);
	if (e == s) return NULL;
	v->t = J_NUM; v->num = d;
	return e;
}
static void jfree_in(JVal *v)
{
	for (int i = 0; i < v->n; i++) { jfree_in(&v->kids[i]); }
	free(v->kids); free(v->s); free(v->key);
}
JVal *gp_json(const char *t)
{
	JVal *v = calloc(1, sizeof *v);
	if (!t || !jparse(t, v, 0)) { jfree_in(v); free(v); return NULL; }
	return v;
}
void gp_json_free(JVal *v) { if (v) { jfree_in(v); free(v); } }
JVal *gp_jget(const JVal *o, const char *key)
{
	if (!o || o->t != J_OBJ) return NULL;
	for (int i = 0; i < o->n; i++) if (o->kids[i].key && !strcmp(o->kids[i].key, key)) return &o->kids[i];
	return NULL;
}
JVal *gp_jat(const JVal *a, int i) { return a && a->t == J_ARR && i >= 0 && i < a->n ? &a->kids[i] : NULL; }
const char *gp_jstr(const JVal *o, const char *key, const char *def) { JVal *v = gp_jget(o, key); return v && v->t == J_STR ? v->s : def; }
double gp_jnum(const JVal *o, const char *key, double def) { JVal *v = gp_jget(o, key); return v && v->t == J_NUM ? v->num : def; }
void gp_jesc(FILE *f, const char *s)
{
	fputc('"', f);
	for (; s && *s; s++) {
		unsigned char c = (unsigned char)*s;
		if (c == '"' || c == '\\') { fputc('\\', f); fputc(c, f); }
		else if (c == '\n') fputs("\\n", f);
		else if (c == '\t') fputs("\\t", f);
		else if (c < 0x20) fprintf(f, "\\u%04x", c);
		else fputc(c, f);
	}
	fputc('"', f);
}

time_t gp_parse_iso(const char *s)
{
	int Y, M, D, h, m, sec;
	if (!s || sscanf(s, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &sec) != 6) return 0;
	struct tm tm = { .tm_year = Y - 1900, .tm_mon = M - 1, .tm_mday = D, .tm_hour = h, .tm_min = m, .tm_sec = sec };
	time_t t = timegm(&tm);
	const char *z = s + 19;
	if (*z == '.') { z++; while (isdigit((unsigned char)*z)) z++; }
	if (*z == '+' || *z == '-') {
		int th = 0, tmn = 0;
		sscanf(z + 1, "%d:%d", &th, &tmn);
		long off = th * 3600L + tmn * 60L;
		t -= *z == '+' ? off : -off;
	}
	return t;
}
