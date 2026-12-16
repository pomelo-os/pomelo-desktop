/* SPDX-License-Identifier: GPL-3.0-or-later */
/* caldav.c — CalDAV 同步（RFC 4791）：帳號設定、找行事曆、雙向同步。
 *
 * 連線用 curl 子行程（執行時相依 curl；TLS 一律驗證，沒有 -k）。帳號密碼只經由標準輸入交給 curl（-K -），
 * 不會出現在命令列、環境變數或日誌。增量同步靠 CTag（整個行事曆有沒有變）加每個資源的 ETag，
 * 本機端的變動用「上次同步時行程內容的雜湊」判斷。衝突（雙方都改了）以伺服器為準，並在訊息裡告知。
 * 密碼存放：~/.config/pomelo/calendar/accounts.conf，權限 0600（沒有用鑰匙圈）。 */
#define _GNU_SOURCE
#include <pomelo.h>
#include "app.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>

/* ---------------------------------------------------------------- 帳號 */

static const char *acc_path(void)
{
	static char p[PATH_MAX];
	const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
	if (x && *x) snprintf(p, sizeof p, "%s/pomelo/calendar/accounts.conf", x);
	else snprintf(p, sizeof p, "%s/.config/pomelo/calendar/accounts.conf", h ? h : "/tmp");
	return p;
}

static void mkdirs(const char *path)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s", path);
	for (char *c = p + 1; *c; c++) if (*c == '/') { *c = 0; mkdir(p, 0700); *c = '/'; }
	mkdir(p, 0700);
}

int caldav_accounts(CalAccount *v, int max)
{
	FILE *f = fopen(acc_path(), "r");
	if (!f) return 0;
	int n = 0;
	char line[1500];
	while (n < max && fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!line[0] || line[0] == '#') continue;
		char *fld[4] = { 0 }, *p = line;
		for (int i = 0; i < 4; i++) { fld[i] = p; char *t = strchr(p, '\t'); if (!t) { if (i < 3) goto skip; break; } *t = 0; p = t + 1; }
		memset(&v[n], 0, sizeof v[n]);
		snprintf(v[n].name, sizeof v[n].name, "%s", fld[0]);
		snprintf(v[n].url, sizeof v[n].url, "%s", fld[1]);
		snprintf(v[n].user, sizeof v[n].user, "%s", fld[2]);
		snprintf(v[n].pass, sizeof v[n].pass, "%s", fld[3]);
		v[n].enabled = 1;
		n++;
	skip:;
	}
	fclose(f);
	return n;
}

int caldav_save_accounts(const CalAccount *v, int n)
{
	const char *path = acc_path();
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", path);
	*strrchr(dir, '/') = 0;
	mkdirs(dir);
	char tmp[PATH_MAX + 8];
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);   /* 一開始就是 0600，沒有被別人讀到的空檔 */
	if (fd < 0) return -1;
	FILE *f = fdopen(fd, "w");
	fputs("# pomelo-calendar CalDAV 帳號：名稱<Tab>網址<Tab>帳號<Tab>密碼（這個檔案只有你自己讀得到）\n", f);
	for (int i = 0; i < n; i++) {
		char name[64], url[512], user[128], pass[256];
		snprintf(name, sizeof name, "%s", v[i].name);
		snprintf(url, sizeof url, "%s", v[i].url);
		snprintf(user, sizeof user, "%s", v[i].user);
		snprintf(pass, sizeof pass, "%s", v[i].pass);
		for (char *s = name; *s; s++) if (*s == '\t' || *s == '\n') *s = ' ';
		for (char *s = user; *s; s++) if (*s == '\t' || *s == '\n') *s = ' ';
		for (char *s = pass; *s; s++) if (*s == '\t' || *s == '\n') *s = ' ';
		fprintf(f, "%s\t%s\t%s\t%s\n", name, url, user, pass);
	}
	fflush(f);
	fsync(fileno(f));
	fclose(f);
	chmod(tmp, 0600);
	return rename(tmp, path);
}

static const CalAccount *find_account(CalAccount *v, int n, const char *name, const char *url)
{
	for (int i = 0; i < n; i++) if (name && !strcmp(v[i].name, name)) return &v[i];
	/* 帳號名稱對不到：用網址的主機比對 */
	for (int i = 0; i < n; i++) {
		const char *h = strstr(v[i].url, "://");
		h = h ? h + 3 : v[i].url;
		size_t l = strcspn(h, "/");
		if (url && strstr(url, "://") && !strncmp(strstr(url, "://") + 3, h, l)) return &v[i];
	}
	return n ? &v[0] : NULL;
}

/* ---------------------------------------------------------------- HTTP（curl 子行程） */

static char http_err[300];
static char tmpdir_path[PATH_MAX];

static const char *tmpdir(void)
{
	if (!tmpdir_path[0]) {
		snprintf(tmpdir_path, sizeof tmpdir_path, "%s/caldav-tmp", cal_state_dir());
		mkdir(tmpdir_path, 0700);
	}
	return tmpdir_path;
}

static char *slurp(const char *path, size_t *n)
{
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long l = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *b = malloc(l + 1);
	*n = fread(b, 1, l, f);
	b[*n] = 0;
	fclose(f);
	return b;
}

static int local_http_ok(const char *url)
{
	return !strncmp(url, "http://localhost", 16) || !strncmp(url, "http://127.0.0.1", 16) || !strncmp(url, "http://[::1]", 12);
}

/* 送一個 HTTP 請求。回傳狀態碼（0 = 連不上），*resp 是回應內容（呼叫者 free），etag 是回應標頭的 ETag */
static int http(const char *method, const char *url, const CalAccount *a, const char *const *hdrs, const char *body, char **resp, char *etag, size_t etn)
{
	http_err[0] = 0;
	if (resp) *resp = NULL;
	if (etag) etag[0] = 0;
	if (strncmp(url, "https://", 8) && !local_http_ok(url)) { snprintf(http_err, sizeof http_err, "%s", _("網址要用 https://")); return 0; }
	char bodyf[PATH_MAX + 16], outf[PATH_MAX + 16], hdrf[PATH_MAX + 16];
	snprintf(bodyf, sizeof bodyf, "%s/req-body-%d", tmpdir(), (int)getpid());
	snprintf(outf, sizeof outf, "%s/resp-body-%d", tmpdir(), (int)getpid());
	snprintf(hdrf, sizeof hdrf, "%s/resp-hdr-%d", tmpdir(), (int)getpid());
	if (body) {
		int fd = open(bodyf, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
		if (fd < 0) { snprintf(http_err, sizeof http_err, "%s", _("寫不了暫存檔")); return 0; }
		size_t l = strlen(body), o = 0;
		while (o < l) { ssize_t w = write(fd, body + o, l - o); if (w <= 0) break; o += (size_t)w; }
		close(fd);
	}
	int in[2], out[2];
	if (pipe(in) || pipe(out)) return 0;
	pid_t pid = fork();
	if (pid < 0) return 0;
	if (pid == 0) {
		dup2(in[0], 0); dup2(out[1], 1);
		int nul = open("/dev/null", O_WRONLY);
		if (nul >= 0) dup2(nul, 2);
		close(in[1]); close(out[0]);
		const char *argv[40];
		int n = 0;
		argv[n++] = "curl"; argv[n++] = "-sS"; argv[n++] = "-X"; argv[n++] = method;
		argv[n++] = "--proto"; argv[n++] = local_http_ok(url) ? "=http,https" : "=https";
		argv[n++] = "--connect-timeout"; argv[n++] = "10"; argv[n++] = "--max-time"; argv[n++] = "45";
		argv[n++] = "-K"; argv[n++] = "-";            /* 帳號密碼從標準輸入 */
		argv[n++] = "-o"; argv[n++] = outf; argv[n++] = "-D"; argv[n++] = hdrf;
		argv[n++] = "-w"; argv[n++] = "%{http_code}";
		argv[n++] = "-A"; argv[n++] = "pomelo-calendar";
		for (int i = 0; hdrs && hdrs[i] && n < 30; i++) { argv[n++] = "-H"; argv[n++] = hdrs[i]; }
		if (body) { argv[n++] = "--data-binary"; char *at = malloc(PATH_MAX + 20); snprintf(at, PATH_MAX + 20, "@%s", bodyf); argv[n++] = at; }
		argv[n++] = url;
		argv[n] = NULL;
		execvp("curl", (char *const *)argv);
		_exit(127);
	}
	close(in[0]); close(out[1]);
	/* 設定檔：user = "帳號:密碼"（引號與反斜線要跳脫） */
	if (a && a->user[0]) {
		char cfg[900], *o = cfg;
		o += sprintf(o, "user = \"");
		for (const char *s = a->user; *s && o < cfg + 300; s++) { if (*s == '"' || *s == '\\') *o++ = '\\'; *o++ = *s; }
		*o++ = ':';
		for (const char *s = a->pass; *s && o < cfg + 700; s++) { if (*s == '"' || *s == '\\') *o++ = '\\'; *o++ = *s; }
		o += sprintf(o, "\"\n");
		ssize_t w = write(in[1], cfg, (size_t)(o - cfg));
		(void)w;
		memset(cfg, 0, sizeof cfg);
	}
	close(in[1]);
	char code[16] = "";
	size_t k = 0;
	ssize_t r;
	while (k < sizeof code - 1 && (r = read(out[0], code + k, sizeof code - 1 - k)) > 0) k += (size_t)r;
	code[k] = 0;
	close(out[0]);
	int st = 0;
	waitpid(pid, &st, 0);
	int status = atoi(code);
	if (!WIFEXITED(st) || WEXITSTATUS(st) == 127) { snprintf(http_err, sizeof http_err, "%s", _("找不到 curl（請安裝 curl）")); status = 0; }
	else if (WEXITSTATUS(st) == 60 || WEXITSTATUS(st) == 51 || WEXITSTATUS(st) == 35) { snprintf(http_err, sizeof http_err, "%s", _("伺服器的 TLS 憑證不被信任（不能連線）")); status = 0; }
	else if (WEXITSTATUS(st) != 0 && !status) { snprintf(http_err, sizeof http_err, _("連不上伺服器（curl 結束碼 %d）"), WEXITSTATUS(st)); }
	if (body) unlink(bodyf);
	if (resp) { size_t rn; *resp = slurp(outf, &rn); }
	if (etag) {
		size_t hn;
		char *h = slurp(hdrf, &hn);
		if (h) {
			for (char *l = h; l && *l; ) {
				char *nl = strchr(l, '\n');
				if (!strncasecmp(l, "etag:", 5)) {
					char *v = l + 5;
					while (*v == ' ') v++;
					size_t len = nl ? (size_t)(nl - v) : strlen(v);
					while (len && (v[len - 1] == '\r' || v[len - 1] == ' ')) len--;
					snprintf(etag, etn, "%.*s", (int)len, v);
				}
				l = nl ? nl + 1 : NULL;
			}
			free(h);
		}
	}
	unlink(outf); unlink(hdrf);
	if (status == 401 || status == 403) snprintf(http_err, sizeof http_err, "%s", _("帳號或密碼不對（或沒有權限）"));
	return status;
}

/* ---------------------------------------------------------------- 簡易 XML */

/* 找 <前綴:local ...>…</前綴:local>，回傳內容的範圍（忽略命名空間前綴）。from 之後找 */
static const char *xml_tag(const char *s, const char *end, const char *local, const char **cs, const char **ce, const char **next)
{
	size_t ll = strlen(local);
	for (const char *p = s; p && p < end && (p = memchr(p, '<', (size_t)(end - p))); p++) {
		const char *q = p + 1;
		if (*q == '/' || *q == '?' || *q == '!') continue;
		const char *name = q;
		while (q < end && *q != '>' && *q != ' ' && *q != '/' && *q != '\t' && *q != '\n' && *q != '\r') q++;
		const char *colon = memchr(name, ':', (size_t)(q - name));
		const char *ln = colon ? colon + 1 : name;
		if ((size_t)(q - ln) != ll || strncmp(ln, local, ll)) continue;
		const char *gt = memchr(q, '>', (size_t)(end - q));
		if (!gt) return NULL;
		if (gt[-1] == '/') { *cs = *ce = gt; if (next) *next = gt + 1; return gt; }   /* 空元素 */
		/* 找對應的結束標籤（同名的巢狀很少見：calendar-data、href 等不會巢狀） */
		char closing[80];
		snprintf(closing, sizeof closing, "</%.*s>", (int)(q - name), name);
		const char *ec = strstr(gt + 1, closing);
		if (!ec || ec > end) return NULL;
		*cs = gt + 1; *ce = ec;
		if (next) *next = ec + strlen(closing);
		return gt;
	}
	return NULL;
}

static char *xml_decode(const char *s, const char *e)
{
	char *o = malloc((size_t)(e - s) + 1), *w = o;
	while (s < e) {
		if (!strncmp(s, "<![CDATA[", 9)) {
			s += 9;
			const char *c = strstr(s, "]]>");
			size_t l = c && c < e ? (size_t)(c - s) : (size_t)(e - s);
			memcpy(w, s, l); w += l; s += l + 3;
			continue;
		}
		if (*s == '&') {
			if (!strncmp(s, "&lt;", 4)) { *w++ = '<'; s += 4; }
			else if (!strncmp(s, "&gt;", 4)) { *w++ = '>'; s += 4; }
			else if (!strncmp(s, "&amp;", 5)) { *w++ = '&'; s += 5; }
			else if (!strncmp(s, "&quot;", 6)) { *w++ = '"'; s += 6; }
			else if (!strncmp(s, "&apos;", 6)) { *w++ = '\''; s += 6; }
			else if (!strncmp(s, "&#13;", 5)) { *w++ = '\r'; s += 5; }
			else if (!strncmp(s, "&#10;", 5)) { *w++ = '\n'; s += 5; }
			else *w++ = *s++;
		} else *w++ = *s++;
	}
	*w = 0;
	return o;
}

static char *xml_get(const char *s, const char *e, const char *local)
{
	const char *cs, *ce;
	if (!xml_tag(s, e, local, &cs, &ce, NULL)) return NULL;
	char *t = xml_decode(cs, ce);
	/* 去頭尾空白 */
	char *a = t;
	while (*a == ' ' || *a == '\n' || *a == '\r' || *a == '\t') a++;
	size_t l = strlen(a);
	while (l && strchr(" \n\r\t", a[l - 1])) a[--l] = 0;
	char *r = strdup(a);
	free(t);
	return r;
}

/* ---------------------------------------------------------------- URL */

/* 把 href（/user/cal/x.ics 或完整網址）接到 base 的主機上 */
static void abs_url(const char *base, const char *href, char *out, size_t n)
{
	if (!strncmp(href, "http://", 7) || !strncmp(href, "https://", 8)) { snprintf(out, n, "%s", href); return; }
	const char *h = strstr(base, "://");
	size_t hl = h ? (size_t)(strchr(h + 3, '/') ? strchr(h + 3, '/') - base : (long)strlen(base)) : 0;
	if (*href == '/') snprintf(out, n, "%.*s%s", (int)hl, base, href);
	else snprintf(out, n, "%s%s%s", base, base[strlen(base) - 1] == '/' ? "" : "/", href);
}

static const char *path_of(const char *url)
{
	const char *h = strstr(url, "://");
	if (!h) return url;
	const char *p = strchr(h + 3, '/');
	return p ? p : "/";
}

static void unescape_pct(const char *in, char *out, size_t n)
{
	size_t o = 0;
	for (const char *p = in; *p && o + 1 < n; p++) {
		if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) { char b[3] = { p[1], p[2], 0 }; out[o++] = (char)strtol(b, NULL, 16); p += 2; }
		else out[o++] = *p;
	}
	out[o] = 0;
}

static int same_path(const char *a, const char *b)
{
	char x[700], y[700];
	unescape_pct(path_of(a), x, sizeof x);
	unescape_pct(path_of(b), y, sizeof y);
	size_t lx = strlen(x), ly = strlen(y);
	while (lx > 1 && x[lx - 1] == '/') x[--lx] = 0;
	while (ly > 1 && y[ly - 1] == '/') y[--ly] = 0;
	return !strcmp(x, y);
}

/* ---------------------------------------------------------------- 找行事曆 */

static const char *propfind_discover =
	"<?xml version=\"1.0\" encoding=\"utf-8\"?><d:propfind xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\"><d:prop>"
	"<d:resourcetype/><d:displayname/><d:current-user-principal/><c:calendar-home-set/></d:prop></d:propfind>";

int caldav_discover(const CalAccount *a, CalRemote *out, int max, char *msg, size_t n)
{
	const char *h0[] = { "Depth: 0", "Content-Type: application/xml; charset=utf-8", NULL };
	const char *h1[] = { "Depth: 1", "Content-Type: application/xml; charset=utf-8", NULL };
	char *r = NULL;
	char url[700];
	snprintf(url, sizeof url, "%s", a->url);
	int code = http("PROPFIND", url, a, h0, propfind_discover, &r, NULL, 0);
	if (code != 207) {
		snprintf(msg, n, "%s", http_err[0] ? http_err : code ? _("伺服器沒有回應 CalDAV（請確認網址）") : _("連不上伺服器"));
		free(r);
		return -1;
	}
	int cnt = 0;
	/* 網址本身就是一個行事曆 */
	{
		const char *cs, *ce;
		if (xml_tag(r, r + strlen(r), "resourcetype", &cs, &ce, NULL) && xml_tag(cs, ce, "calendar", &cs, &ce, NULL)) {
			char *dn = xml_get(r, r + strlen(r), "displayname");
			snprintf(out[0].url, sizeof out[0].url, "%s", url);
			snprintf(out[0].name, sizeof out[0].name, "%s", dn && *dn ? dn : a->name);
			free(dn); free(r);
			snprintf(msg, n, "%s", _("連線成功，找到 1 個行事曆"));
			return 1;
		}
	}
	/* 家目錄：calendar-home-set，沒有就先找 principal */
	char *home = NULL;
	{
		const char *cs, *ce;
		if (xml_tag(r, r + strlen(r), "calendar-home-set", &cs, &ce, NULL)) home = xml_get(cs, ce, "href");
		if (!home) {
			char *pr = NULL;
			if (xml_tag(r, r + strlen(r), "current-user-principal", &cs, &ce, NULL)) pr = xml_get(cs, ce, "href");
			free(r); r = NULL;
			if (pr) {
				char pu[700];
				abs_url(url, pr, pu, sizeof pu);
				code = http("PROPFIND", pu, a, h0, propfind_discover, &r, NULL, 0);
				if (code == 207 && xml_tag(r, r + strlen(r), "calendar-home-set", &cs, &ce, NULL)) home = xml_get(cs, ce, "href");
				free(pr);
			}
		}
	}
	free(r); r = NULL;
	char hu[700];
	if (home) abs_url(url, home, hu, sizeof hu); else snprintf(hu, sizeof hu, "%s", url);
	free(home);
	code = http("PROPFIND", hu, a, h1, propfind_discover, &r, NULL, 0);
	if (code != 207) { snprintf(msg, n, "%s", http_err[0] ? http_err : _("讀不到行事曆清單")); free(r); return -1; }
	const char *p = r, *end = r + strlen(r), *cs, *ce, *next;
	while (cnt < max && xml_tag(p, end, "response", &cs, &ce, &next)) {
		const char *rc, *re;
		if (xml_tag(cs, ce, "resourcetype", &rc, &re, NULL) && xml_tag(rc, re, "calendar", &rc, &re, NULL)) {
			char *href = xml_get(cs, ce, "href"), *dn = xml_get(cs, ce, "displayname");
			if (href) {
				abs_url(hu, href, out[cnt].url, sizeof out[cnt].url);
				if (dn && *dn) snprintf(out[cnt].name, sizeof out[cnt].name, "%s", dn);
				else {
					char dec[300];
					unescape_pct(href, dec, sizeof dec);
					size_t l = strlen(dec);
					while (l > 1 && dec[l - 1] == '/') dec[--l] = 0;
					const char *sl = strrchr(dec, '/');
					snprintf(out[cnt].name, sizeof out[cnt].name, "%s", sl ? sl + 1 : dec);
				}
				cnt++;
			}
			free(href); free(dn);
		}
		p = next;
	}
	free(r);
	snprintf(msg, n, cnt ? _("連線成功，找到 %d 個行事曆") : _("連線成功，但帳號底下沒有行事曆"), cnt);
	return cnt;
}

/* ---------------------------------------------------------------- 同步狀態 */

typedef struct { char uid[300], href[600], etag[200]; unsigned long long hash; int seen; } Rec;
typedef struct { Rec *v; int n, cap; char ctag[200]; } SyncState;

static unsigned long long fnv(const char *s, size_t n)
{
	unsigned long long h = 1469598103934665603ULL;
	for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * 1099511628211ULL;
	return h;
}

static void state_path(const CalCal *c, char *out, size_t n) { snprintf(out, n, "%s.sync", c->file); }

static void state_load(const CalCal *c, SyncState *s)
{
	memset(s, 0, sizeof *s);
	char p[PATH_MAX + 8];
	state_path(c, p, sizeof p);
	FILE *f = fopen(p, "r");
	if (!f) return;
	char line[1500];
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!strncmp(line, "ctag\t", 5)) { snprintf(s->ctag, sizeof s->ctag, "%s", line + 5); continue; }
		char *fl[4] = { 0 }, *q = line;
		for (int i = 0; i < 4; i++) { fl[i] = q; char *t = strchr(q, '\t'); if (!t) { if (i < 3) goto skip; break; } *t = 0; q = t + 1; }
		if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 64; s->v = realloc(s->v, sizeof(Rec) * s->cap); }
		Rec *r = &s->v[s->n++];
		memset(r, 0, sizeof *r);
		snprintf(r->uid, sizeof r->uid, "%s", fl[0]);
		snprintf(r->href, sizeof r->href, "%s", fl[1]);
		snprintf(r->etag, sizeof r->etag, "%s", fl[2]);
		r->hash = strtoull(fl[3], NULL, 16);
	skip:;
	}
	fclose(f);
}

static void state_save(const CalCal *c, const SyncState *s)
{
	char p[PATH_MAX + 8], tmp[PATH_MAX + 16];
	state_path(c, p, sizeof p);
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	fprintf(f, "ctag\t%s\n", s->ctag);
	for (int i = 0; i < s->n; i++) fprintf(f, "%s\t%s\t%s\t%llx\n", s->v[i].uid, s->v[i].href, s->v[i].etag, s->v[i].hash);
	fflush(f);
	fsync(fileno(f));
	fclose(f);
	rename(tmp, p);
}

static Rec *rec_find(SyncState *s, const char *uid)
{
	for (int i = 0; i < s->n; i++) if (!strcmp(s->v[i].uid, uid)) return &s->v[i];
	return NULL;
}
static Rec *rec_by_href(SyncState *s, const char *href)
{
	for (int i = 0; i < s->n; i++) if (same_path(s->v[i].href, href)) return &s->v[i];
	return NULL;
}
static void rec_drop(SyncState *s, Rec *r) { *r = s->v[--s->n]; }

static unsigned long long group_hash(const CalCal *c, const char *uid)
{
	size_t n;
	char *ics = cal_ics_write_group(c, uid, &n);
	/* DTSTAMP 每次寫出來都可能不同：雜湊前拿掉 */
	char *out = malloc(n + 1);
	size_t o = 0;
	for (char *l = ics; *l; ) {
		char *nl = strstr(l, "\r\n");
		size_t len = nl ? (size_t)(nl - l) + 2 : strlen(l);
		if (strncmp(l, "DTSTAMP", 7)) { memcpy(out + o, l, len); o += len; }
		l += len;
	}
	unsigned long long h = fnv(out, o);
	free(out); free(ics);
	return h;
}

static void href_for_uid(const char *base, const char *uid, char *out, size_t n)
{
	char safe[300], *w = safe;
	for (const char *p = uid; *p && w < safe + 280; p++) *w++ = (isalnum((unsigned char)*p) || strchr("-_.@", *p)) ? *p : '_';
	*w = 0;
	snprintf(out, n, "%s%s%s.ics", base, base[strlen(base) - 1] == '/' ? "" : "/", safe);
}

/* ---------------------------------------------------------------- 同步 */

static const char *propfind_list =
	"<?xml version=\"1.0\" encoding=\"utf-8\"?><d:propfind xmlns:d=\"DAV:\" xmlns:cs=\"http://calendarserver.org/ns/\"><d:prop>"
	"<d:getetag/><cs:getctag/><d:resourcetype/></d:prop></d:propfind>";

typedef struct { char href[600], etag[200]; } Remote;

static int fetch_list(const char *url, const CalAccount *a, Remote **out, int *nout, char *ctag, size_t ctn)
{
	const char *h1[] = { "Depth: 1", "Content-Type: application/xml; charset=utf-8", NULL };
	char *r;
	int code = http("PROPFIND", url, a, h1, propfind_list, &r, NULL, 0);
	if (code != 207) { free(r); return -1; }
	Remote *v = NULL;
	int n = 0, cap = 0;
	ctag[0] = 0;
	const char *p = r, *end = r + strlen(r), *cs, *ce, *next;
	while (xml_tag(p, end, "response", &cs, &ce, &next)) {
		char *href = xml_get(cs, ce, "href"), *et = xml_get(cs, ce, "getetag"), *ct = xml_get(cs, ce, "getctag");
		const char *rc, *re;
		int is_coll = xml_tag(cs, ce, "resourcetype", &rc, &re, NULL) && xml_tag(rc, re, "collection", &rc, &re, NULL);
		char u[700];
		if (href) abs_url(url, href, u, sizeof u);
		if (href && same_path(u, url)) { if (ct) snprintf(ctag, ctn, "%s", ct); }
		else if (href && !is_coll && et) {
			if (n == cap) { cap = cap ? cap * 2 : 64; v = realloc(v, sizeof(Remote) * cap); }
			snprintf(v[n].href, sizeof v[n].href, "%s", u);
			snprintf(v[n].etag, sizeof v[n].etag, "%s", et);
			n++;
		}
		free(href); free(et); free(ct);
		p = next;
	}
	free(r);
	*out = v; *nout = n;
	return 0;
}

static void esc_xml(const char *s, char *out, size_t n)
{
	size_t o = 0;
	for (; *s && o + 7 < n; s++) {
		if (*s == '&') { memcpy(out + o, "&amp;", 5); o += 5; }
		else if (*s == '<') { memcpy(out + o, "&lt;", 4); o += 4; }
		else if (*s == '>') { memcpy(out + o, "&gt;", 4); o += 4; }
		else out[o++] = *s;
	}
	out[o] = 0;
}

/* 抓一批資源（calendar-multiget）。每個資源套用到 c：先移除同 UID，再加進來。回傳套用筆數 */
static int pull_batch(CalCal *c, SyncState *st, const char *url, const CalAccount *a, Remote *rm, int count, int *conflicts)
{
	char *body = malloc(400 + (size_t)count * 700);
	char *o = body;
	o += sprintf(o, "<?xml version=\"1.0\" encoding=\"utf-8\"?><c:calendar-multiget xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\"><d:prop><d:getetag/><c:calendar-data/></d:prop>");
	for (int i = 0; i < count; i++) { char e[900]; esc_xml(path_of(rm[i].href), e, sizeof e); o += sprintf(o, "<d:href>%s</d:href>", e); }
	o += sprintf(o, "</c:calendar-multiget>");
	const char *h1[] = { "Depth: 1", "Content-Type: application/xml; charset=utf-8", NULL };
	char *r;
	int code = http("REPORT", url, a, h1, body, &r, NULL, 0);
	free(body);
	if (code != 207) { free(r); return -1; }
	int applied = 0;
	const char *p = r, *end = r + strlen(r), *cs, *ce, *next;
	while (xml_tag(p, end, "response", &cs, &ce, &next)) {
		char *href = xml_get(cs, ce, "href"), *et = xml_get(cs, ce, "getetag");
		const char *dc, *de;
		if (href && xml_tag(cs, ce, "calendar-data", &dc, &de, NULL)) {
			char *ics = xml_decode(dc, de);
			CalCal tmp = { 0 };
			int ne = cal_ics_parse(&tmp, ics, strlen(ics));
			free(ics);
			if (ne > 0) {
				const char *uid = tmp.ev[0]->uid;
				char hu[700];
				abs_url(url, href, hu, sizeof hu);
				Rec *rec = rec_find(st, uid);
				if (rec && cal_find(c, uid, 0, 0) && group_hash(c, uid) != rec->hash) (*conflicts)++;   /* 本機也改過：以伺服器為準 */
				cal_remove(c, uid, 0, 0);
				for (int i = 0; i < tmp.nev; i++) { tmp.ev[i]->cal = (int)(c - g_cals); cal_add(c, tmp.ev[i]); tmp.ev[i] = NULL; }
				free(tmp.ev);
				tmp.ev = NULL;
				tmp.nev = 0;
				if (!rec) {
					if (st->n == st->cap) { st->cap = st->cap ? st->cap * 2 : 64; st->v = realloc(st->v, sizeof(Rec) * st->cap); }
					rec = &st->v[st->n++];
					memset(rec, 0, sizeof *rec);
					snprintf(rec->uid, sizeof rec->uid, "%s", uid);
				}
				snprintf(rec->href, sizeof rec->href, "%s", hu);
				snprintf(rec->etag, sizeof rec->etag, "%s", et ? et : "");
				rec->hash = group_hash(c, uid);
				rec->seen = 1;
				applied++;
			}
			cal_free(&tmp);
		}
		free(href); free(et);
		p = next;
	}
	free(r);
	return applied;
}

int caldav_sync(int ci, char *msg, size_t n)
{
	if (ci < 0 || ci >= g_ncal || !g_cals[ci].remote || !*g_cals[ci].remote) { snprintf(msg, n, "%s", _("這個行事曆沒有設定 CalDAV")); return -1; }
	CalAccount accs[8];
	int na = caldav_accounts(accs, 8);
	const CalAccount *a = find_account(accs, na, g_cals[ci].account, g_cals[ci].remote);
	if (!a) { snprintf(msg, n, "%s", _("找不到這個行事曆的帳號設定")); return -1; }
	CalAccount acc = *a;
	memset(accs, 0, sizeof accs);
	char url[700];
	snprintf(url, sizeof url, "%s", g_cals[ci].remote);
	size_t ul = strlen(url);
	if (url[ul - 1] != '/') { url[ul] = '/'; url[ul + 1] = 0; }
	CalCal *c = &g_cals[ci];
	int fd = cal_store_lock();
	if (cal_store_changed(c)) { int v = c->visible; cal_store_load_one(c); c->visible = v; }
	SyncState st;
	state_load(c, &st);
	Remote *rem = NULL;
	int nrem = 0;
	char ctag[200];
	if (fetch_list(url, &acc, &rem, &nrem, ctag, sizeof ctag) < 0) {
		snprintf(msg, n, "%s", http_err[0] ? http_err : _("連不上伺服器"));
		cal_store_unlock(fd);
		free(st.v);
		memset(&acc, 0, sizeof acc);
		return -1;
	}
	int pulled = 0, pushed = 0, deleted_local = 0, deleted_remote = 0, conflicts = 0, errors = 0;
	/* ---- 拉：新的或 ETag 變了的 ---- */
	Remote *want = malloc(sizeof(Remote) * (nrem + 1));
	int nw = 0;
	for (int i = 0; i < nrem; i++) {
		Rec *r = rec_by_href(&st, rem[i].href);
		if (!r || strcmp(r->etag, rem[i].etag)) want[nw++] = rem[i];
		if (r) r->seen = 1;
	}
	for (int i = 0; i < nw; i += 40) {
		int cnt = nw - i < 40 ? nw - i : 40;
		int k = pull_batch(c, &st, url, &acc, want + i, cnt, &conflicts);
		if (k < 0) errors++; else pulled += k;
	}
	free(want);
	/* ---- 伺服器上沒有了：本機也刪（伺服器為準；本機有改過的算衝突） ---- */
	for (int i = 0; i < st.n; i++) {
		Rec *r = &st.v[i];
		int present = 0;
		for (int k = 0; k < nrem && !present; k++) present = same_path(rem[k].href, r->href);
		if (present) continue;
		if (cal_find(c, r->uid, 0, 0)) {
			if (group_hash(c, r->uid) != r->hash) conflicts++;
			cal_remove(c, r->uid, 0, 0);
			deleted_local++;
		}
		rec_drop(&st, r);
		i--;
	}
	/* ---- 推：本機新增或修改的 ---- */
	const char *hput_new[] = { "Content-Type: text/calendar; charset=utf-8", "If-None-Match: *", NULL };
	char *seen_uid[8192];
	int nseen = 0;
	for (int i = 0; i < c->nev && nseen < 8192; i++) {
		CalEvent *e = c->ev[i];
		if (!e->uid) continue;
		int dup = 0;
		for (int k = 0; k < nseen && !dup; k++) dup = !strcmp(seen_uid[k], e->uid);
		if (dup) continue;
		seen_uid[nseen++] = e->uid;
		unsigned long long h = group_hash(c, e->uid);
		Rec *r = rec_find(&st, e->uid);
		if (r && r->hash == h) continue;
		size_t len;
		char *ics = cal_ics_write_group(c, e->uid, &len);
		char etag[200] = "", target[700];
		int code;
		if (!r) {
			href_for_uid(url, e->uid, target, sizeof target);
			code = http("PUT", target, &acc, hput_new, ics, NULL, etag, sizeof etag);
		} else {
			char ifm[260];
			snprintf(ifm, sizeof ifm, "If-Match: %s", r->etag);
			const char *hm[] = { "Content-Type: text/calendar; charset=utf-8", ifm, NULL };
			snprintf(target, sizeof target, "%s", r->href);
			code = http("PUT", target, &acc, r->etag[0] ? hm : hput_new + 0, ics, NULL, etag, sizeof etag);
		}
		free(ics);
		if (code == 201 || code == 204 || code == 200) {
			if (!r) {
				if (st.n == st.cap) { st.cap = st.cap ? st.cap * 2 : 64; st.v = realloc(st.v, sizeof(Rec) * st.cap); }
				r = &st.v[st.n++];
				memset(r, 0, sizeof *r);
				snprintf(r->uid, sizeof r->uid, "%s", e->uid);
			}
			snprintf(r->href, sizeof r->href, "%s", target);
			snprintf(r->etag, sizeof r->etag, "%s", etag);
			r->hash = h;
			pushed++;
		} else if (code == 412) {   /* 伺服器上那筆在這之間被改了：以伺服器為準，下次同步會拉下來 */
			if (r) r->etag[0] = 'X', r->etag[1] = 0;
			conflicts++;
		} else errors++;
	}
	/* ---- 推：本機刪掉的 ---- */
	for (int i = 0; i < st.n; i++) {
		Rec *r = &st.v[i];
		if (cal_find(c, r->uid, 0, 0)) continue;
		char ifm[260];
		snprintf(ifm, sizeof ifm, "If-Match: %s", r->etag);
		const char *hm[] = { ifm, NULL };
		int code = http("DELETE", r->href, &acc, r->etag[0] ? hm : NULL, NULL, NULL, NULL, 0);
		if (code == 204 || code == 200 || code == 404) { deleted_remote++; rec_drop(&st, r); i--; }
		else if (code == 412) { r->etag[0] = 'X'; r->etag[1] = 0; conflicts++; }
		else errors++;
	}
	/* 重新讀一次 CTag（我們自己的寫入也會讓它變），下次才不會白拉一次 */
	free(rem);
	Remote *rem2 = NULL;
	int n2 = 0;
	char ct2[200] = "";
	if (fetch_list(url, &acc, &rem2, &n2, ct2, sizeof ct2) == 0) {
		snprintf(st.ctag, sizeof st.ctag, "%s", ct2);
		/* 剛推上去的資源 ETag 若伺服器沒回，從清單補上 */
		for (int i = 0; i < n2; i++) { Rec *r = rec_by_href(&st, rem2[i].href); if (r && !r->etag[0]) snprintf(r->etag, sizeof r->etag, "%s", rem2[i].etag); }
	}
	free(rem2);
	if (pulled || deleted_local) { c->dirty = 1; cal_link(c); }
	if (c->dirty) cal_store_save(c);
	for (int i = 0; i < g_cals[ci].nev; i++) g_cals[ci].ev[i]->cal = ci;
	state_save(c, &st);
	cal_store_unlock(fd);
	free(st.v);
	memset(&acc, 0, sizeof acc);
	size_t o = (size_t)snprintf(msg, n, _("「%s」同步完成：下載 %d、上傳 %d、刪除 %d"), c->name, pulled, pushed, deleted_local + deleted_remote);
	if (conflicts && o < n) o += (size_t)snprintf(msg + o, n - o, _("；%d 筆衝突，已以伺服器為準"), conflicts);
	if (errors && o < n) snprintf(msg + o, n - o, _("；%d 筆失敗"), errors);
	return errors ? 1 : conflicts ? 1 : 0;
}

int caldav_push_all(char *msg, size_t n)
{
	int any = 0, worst = 0;
	size_t o = 0;
	msg[0] = 0;
	for (int i = 0; i < g_ncal; i++) {
		if (!g_cals[i].remote || !*g_cals[i].remote) continue;
		any = 1;
		char m[400];
		int r = caldav_sync(i, m, sizeof m);
		if (r < 0) worst = -1; else if (r > 0 && worst == 0) worst = 1;
		if (o < n) o += (size_t)snprintf(msg + o, n - o, "%s%s", o ? "\n" : "", m);
	}
	if (!any) snprintf(msg, n, "%s", _("沒有設定 CalDAV 的行事曆"));
	return worst;
}
