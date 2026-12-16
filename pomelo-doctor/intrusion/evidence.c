/* SPDX-License-Identifier: GPL-3.0-or-later */
/* evidence.c — 證據包：把入侵檢查結果、被標記的日誌、時間線、行程與連線快照、已載入核心模組、排程與服務清單、重要檔案雜湊與屬性
 * 打包成 .tar.gz（可用 gpg 對稱加密），附 README 與整包 SHA-256。
 *
 * 不複製密碼雜湊與私鑰：不讀 /etc/shadow，不複製任何 authorized_keys 內容（只留指紋）、不複製檔案本體（只留雜湊與屬性）；
 * 寫入前所有文字都經過 intr_redact（遮蔽 crypt 雜湊、私鑰區塊、password=／token= 之類），最後再用 intr_has_secret 檢查一次，
 * 還有殘留就拒絕建立。 */
#define _GNU_SOURCE
#include "intr.h"
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <glob.h>
#include <sys/wait.h>

/* ---------------------------------------------------------------- 遮蔽 */

static int is_b64ish(char c) { return isalnum((unsigned char)c) || c == '.' || c == '/' || c == '+' || c == '=' || c == '-'; }

/* 比對 crypt 雜湊：$id$[params$]salt$hash，其中 id 是 1、5、6、y、7、2a、2b、2y、argon2… */
static size_t crypt_hash_len(const char *p)
{
	if (*p != '$') return 0;
	const char *q = p + 1;
	size_t idl = 0;
	while (isalnum((unsigned char)q[idl]) && idl < 8) idl++;
	if (!idl || q[idl] != '$') return 0;
	q += idl + 1;
	/* 後面至少還要有 $ 分隔的 salt 與 hash，總長度 >= 12 */
	size_t l = 0;
	int dollars = 0;
	while (q[l] && (is_b64ish(q[l]) || q[l] == '$' || q[l] == ',')) { if (q[l] == '$') dollars++; l++; }
	if (l < 8 || (!dollars && l < 20)) return 0;
	return 1 + idl + 1 + l;
}

int intr_has_secret(const char *s)
{
	if (strstr(s, "PRIVATE KEY-----")) return 1;
	for (const char *p = s; (p = strchr(p, '$')); p++) {
		if (p > s && (isalnum((unsigned char)p[-1]) )) continue;
		if (crypt_hash_len(p) >= 20) {
			const char *id = p + 1;
			if (!strncmp(id, "1$", 2) || !strncmp(id, "5$", 2) || !strncmp(id, "6$", 2) || !strncmp(id, "y$", 2) || !strncmp(id, "7$", 2) || !strncmp(id, "2a$", 3) || !strncmp(id, "2b$", 3) || !strncmp(id, "2y$", 3) || !strncmp(id, "argon2", 6)) return 1;
		}
	}
	return 0;
}

static void erase(char *p, size_t n, const char *repl)
{
	size_t rl = strlen(repl);
	if (rl > n) rl = n;
	memcpy(p, repl, rl);
	memmove(p + rl, p + n, strlen(p + n) + 1);
}

void intr_redact(char *s)
{
	/* 私鑰區塊 */
	for (char *b; (b = strstr(s, "-----BEGIN ")) != NULL; ) {
		char *pk = strstr(b, "PRIVATE KEY-----");
		if (!pk || pk - b > 40) { memcpy(b, "-----BEGIN(redacted)", 14); b[5] = ' '; memmove(b + 6, b + 11, strlen(b + 11) + 1); continue; }
		char *e = strstr(pk + 16, "-----END ");
		size_t len;
		if (e) { char *e2 = strstr(e + 9, "-----"); len = e2 ? (size_t)(e2 + 5 - b) : strlen(b); }
		else len = strlen(b);
		erase(b, len, "[PRIVATE-KEY]");
	}
	/* crypt 雜湊 */
	for (char *p = s; (p = strchr(p, '$')); ) {
		if (p > s && isalnum((unsigned char)p[-1])) { p++; continue; }
		size_t l = crypt_hash_len(p);
		if (l >= 20) {
			const char *id = p + 1;
			int known = !strncmp(id, "1$", 2) || !strncmp(id, "5$", 2) || !strncmp(id, "6$", 2) || !strncmp(id, "y$", 2) || !strncmp(id, "7$", 2) || !strncmp(id, "2a$", 3) || !strncmp(id, "2b$", 3) || !strncmp(id, "2y$", 3) || !strncmp(id, "argon2", 6);
			if (known) { erase(p, l, "[HASH]"); p += 6; continue; }
		}
		p++;
	}
	/* key=value 的機密 */
	static const char *keys[] = { "password=", "passwd=", "pwd=", "secret=", "token=", "api_key=", "apikey=", "api-key=", "access_key=", "secret_key=", "auth=", "PASSWORD=", "TOKEN=", "SECRET=", "--password ", "--passwd ", "--token ", "--secret ", "--api-key ", "-p=" };
	for (size_t k = 0; k < LEN(keys); k++) {
		size_t kl = strlen(keys[k]);
		for (char *p = s; (p = strcasestr(p, keys[k])); ) {
			char *v = p + kl;
			size_t vl = 0;
			char q = (*v == '"' || *v == '\'') ? *v : 0;
			if (q) { v++; while (v[vl] && v[vl] != q) vl++; }
			else while (v[vl] && !isspace((unsigned char)v[vl]) && v[vl] != '&' && v[vl] != ';' && v[vl] != ',') vl++;
			if (vl) { memset(v, '*', vl > 3 ? 3 : vl); if (vl > 3) memmove(v + 3, v + vl, strlen(v + vl) + 1); }
			p = v + 1;
		}
	}
	/* mysql -pSECRET、sshpass -p SECRET */
	for (char *p = s; (p = strstr(p, " -p")); ) {
		char *v = p + 3;
		if (*v && !isspace((unsigned char)*v) && *v != '=' && (p == s || 1)) {
			size_t vl = 0;
			while (v[vl] && !isspace((unsigned char)v[vl])) vl++;
			/* 太短的（-pa 之類的旗標）或看起來像旗標的 -p22 不處理 */
			if (vl >= 4 && !isdigit((unsigned char)*v)) { memset(v, '*', vl > 3 ? 3 : vl); if (vl > 3) memmove(v + 3, v + vl, strlen(v + vl) + 1); }
		}
		p += 3;
	}
	/* Authorization 標頭與 curl -u 使用者:密碼 */
	for (char *p = s; (p = strcasestr(p, "authorization: ")); ) {
		char *v = p + 15;
		size_t vl = 0;
		while (v[vl] && v[vl] != '\n' && v[vl] != '"' && v[vl] != '\'') vl++;
		if (vl > 7) { memset(v + 7, '*', vl > 10 ? 3 : vl - 7); if (vl > 10) memmove(v + 10, v + vl, strlen(v + vl) + 1); }
		p = v;
	}
	for (char *p = s; (p = strstr(p, " -u ")); ) {
		char *v = p + 4;
		char *c = strchr(v, ':');
		size_t sp = strcspn(v, " \t\n");
		if (c && (size_t)(c - v) < sp) { size_t vl = sp - (size_t)(c - v) - 1; if (vl) { memset(c + 1, '*', vl > 3 ? 3 : vl); if (vl > 3) memmove(c + 4, c + 1 + vl, strlen(c + 1 + vl) + 1); } }
		p = v;
	}
}

/* ---------------------------------------------------------------- 檔案寫入 */

typedef struct { char dir[INTR_PATH]; int n; int bad; char list[2048]; } Stage;

static void sput(Stage *st, const char *name, const char *purpose, const char *text)
{
	char path[INTR_PATH + 80];
	snprintf(path, sizeof path, "%s/%s", st->dir, name);
	size_t l = strlen(text);
	char *copy = malloc(l + 1);
	memcpy(copy, text, l + 1);
	intr_redact(copy);
	if (intr_has_secret(copy)) { st->bad++; free(copy); return; }
	FILE *f = fopen(path, "w");
	if (f) {
		fputs(copy, f);
		fclose(f);
		chmod(path, 0600);
		st->n++;
		size_t ll = strlen(st->list);
		snprintf(st->list + ll, sizeof st->list - ll, "  %-22s %s\n", name, purpose);
	}
	free(copy);
}

typedef struct { char *b; size_t n, cap; } Buf;
static void bput(Buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void bput(Buf *b, const char *fmt, ...)
{
	va_list ap;
	for (;;) {
		va_start(ap, fmt);
		int r = vsnprintf(b->b ? b->b + b->n : NULL, b->cap - b->n, fmt, ap);
		va_end(ap);
		if (r < 0) return;
		if ((size_t)r < b->cap - b->n) { b->n += (size_t)r; return; }
		if (b->cap > (64u << 20)) return;
		b->cap = b->cap ? b->cap * 2 : 8192;
		while (b->cap - b->n <= (size_t)r) b->cap *= 2;
		b->b = realloc(b->b, b->cap);
	}
}

static void fmt_time(time_t t, char *out, size_t n)
{
	struct tm tm;
	localtime_r(&t, &tm);
	strftime(out, n, "%Y-%m-%d %H:%M:%S %z", &tm);
}

static void hash_line(Buf *b, const char *disp)
{
	char full[INTR_PATH], h[65] = "-";
	struct stat st;
	intr_R(full, sizeof full, disp);
	if (lstat(full, &st)) { bput(b, "%s\t%s\n", disp, "（不存在）"); return; }
	if (S_ISREG(st.st_mode) && st.st_size < (512 << 20)) { if (intr_file_sha256(full, h, NULL)) snprintf(h, sizeof h, "%s", "（無法讀取）"); }
	char tm[40];
	fmt_time(st.st_mtime, tm, sizeof tm);
	bput(b, "%s\tsha256=%s\tmode=%o\tuid=%d\tgid=%d\tsize=%lld\tmtime=%s\n", disp, h, (unsigned)(st.st_mode & 07777), (int)st.st_uid, (int)st.st_gid, (long long)st.st_size, tm);
}

static char *run1(const char *a, const char *b, const char *c, const char *d)
{
	const char *av[6] = { a, b, c, d, NULL, NULL };
	return intr_run(av, 20000, NULL, 1);
}

/* /proc 的行程清單（沒有 ps 時用）：pid ppid uid comm exe cmdline */
static void proc_list(Buf *b)
{
	char p[INTR_PATH];
	snprintf(p, sizeof p, "%s/proc", dr_root());
	DIR *d = opendir(p);
	struct dirent *e;
	bput(b, "PID\tPPID\tUID\tNAME\tEXE\tCMDLINE\n");
	while (d && (e = readdir(d))) {
		if (!isdigit((unsigned char)e->d_name[0])) continue;
		char f[INTR_PATH + 40], comm[40] = "", exe[INTR_PATH] = "", cmd[400] = "", st[600] = "";
		snprintf(f, sizeof f, "%s/proc/%s/comm", dr_root(), e->d_name);
		char *t = intr_slurp_max(f, 100, NULL);
		if (t) { snprintf(comm, sizeof comm, "%s", t); comm[strcspn(comm, "\n")] = 0; free(t); }
		snprintf(f, sizeof f, "%s/proc/%s/exe", dr_root(), e->d_name);
		ssize_t l = readlink(f, exe, sizeof exe - 1);
		if (l > 0) exe[l] = 0; else exe[0] = 0;
		snprintf(f, sizeof f, "%s/proc/%s/cmdline", dr_root(), e->d_name);
		size_t cl;
		t = intr_slurp_max(f, 399, &cl);
		if (t) { for (size_t i = 0; i < cl; i++) if (!t[i]) t[i] = ' '; snprintf(cmd, sizeof cmd, "%s", t); free(t); }
		snprintf(f, sizeof f, "%s/proc/%s/stat", dr_root(), e->d_name);
		t = intr_slurp_max(f, 599, NULL);
		int ppid = 0;
		if (t) { snprintf(st, sizeof st, "%s", t); free(t); char *rp = strrchr(st, ')'); if (rp) sscanf(rp + 2, "%*c %d", &ppid); }
		int uid = -1;
		snprintf(f, sizeof f, "%s/proc/%s/status", dr_root(), e->d_name);
		t = intr_slurp_max(f, 2000, NULL);
		if (t) { char *u = strstr(t, "\nUid:"); if (u) uid = atoi(u + 5); free(t); }
		bput(b, "%s\t%d\t%d\t%s\t%s\t%s\n", e->d_name, ppid, uid, comm, exe, cmd);
	}
	if (d) closedir(d);
}

static void persist_lists(Buf *b)
{
	static const char *pats[] = { "/etc/crontab", "/etc/cron.d/*", "/etc/cron.hourly/*", "/etc/cron.daily/*", "/etc/cron.weekly/*", "/etc/cron.monthly/*", "/var/spool/cron/*", "/var/spool/cron/crontabs/*", "/etc/rc.local", "/etc/profile.d/*",
		"/etc/systemd/system/*.service", "/etc/systemd/system/*.timer", "/usr/local/lib/systemd/system/*", "/etc/xdg/autostart/*.desktop" };
	for (size_t k = 0; k < LEN(pats); k++) {
		char p[INTR_PATH];
		glob_t g;
		intr_R(p, sizeof p, pats[k]);
		if (glob(p, 0, NULL, &g)) continue;
		for (size_t i = 0; i < g.gl_pathc && i < 300; i++) {
			struct stat st;
			if (lstat(g.gl_pathv[i], &st) || !S_ISREG(st.st_mode)) continue;
			const char *disp = g.gl_pathv[i] + strlen(dr_root());
			bput(b, "== %s\n", disp);
			char *t = intr_slurp_max(g.gl_pathv[i], 64 * 1024, NULL);
			if (!t) { bput(b, "（無法讀取：權限不足）\n"); continue; }
			for (char *l = t; *l; ) {
				char *nl = strchr(l, '\n');
				if (nl) *nl = 0;
				char *s = l;
				while (*s == ' ' || *s == '\t') s++;
				if (*s && *s != '#' && (strlen(s) < 400)) bput(b, "%s\n", s);
				if (!nl) break;
				l = nl + 1;
			}
			free(t);
		}
		globfree(&g);
	}
}

static int run_stdin(const char *const *argv, const char *input)
{
	int fd[2];
	if (pipe2(fd, O_CLOEXEC)) return -1;
	pid_t p = fork();
	if (p < 0) return -1;
	if (p == 0) {
		dup2(fd[0], 0);
		int nul = open("/dev/null", O_RDWR);
		dup2(nul, 1); dup2(nul, 2);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(fd[0]);
	if (write(fd[1], input, strlen(input)) < 0) {}
	close(fd[1]);
	int st;
	waitpid(p, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

void intr_rmtree(const char *path)
{
	struct stat st;
	if (lstat(path, &st)) return;
	if (S_ISDIR(st.st_mode)) {
		DIR *d = opendir(path);
		struct dirent *e;
		while (d && (e = readdir(d))) {
			if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
			char c[INTR_PATH + 300];
			snprintf(c, sizeof c, "%s/%s", path, e->d_name);
			intr_rmtree(c);
		}
		if (d) closedir(d);
		rmdir(path);
	} else unlink(path);
}

int intr_evidence_build(IEvid *ev)
{
	ev->msg[0] = 0; ev->out_path[0] = 0; ev->sha256[0] = 0; ev->nfiles = 0;
	if (!ev->outdir || !*ev->outdir) { snprintf(ev->msg, sizeof ev->msg, "%s", _("沒有指定存放的資料夾")); return -1; }
	struct stat ds;
	if (stat(ev->outdir, &ds) || !S_ISDIR(ds.st_mode) || access(ev->outdir, W_OK)) { snprintf(ev->msg, sizeof ev->msg, "%s", _("存放的資料夾不存在或不能寫入")); return -1; }
	if (ev->passphrase && !dr_have("gpg")) { snprintf(ev->msg, sizeof ev->msg, "%s", _("沒有安裝 gpg，無法加密。可以安裝 gnupg 後再試，或不加密建立（之後自行用其他工具加密）")); return -1; }
	time_t now = time(NULL);
	char stamp[40], host[80] = "";
	struct tm tm;
	localtime_r(&now, &tm);
	strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
	dr_hostname(host, sizeof host);
	for (char *p = host; *p; p++) if (!isalnum((unsigned char)*p) && *p != '-') *p = '_';
	Stage st = { 0 };
	char base[160];
	snprintf(base, sizeof base, "pomelo-evidence-%s-%s", host[0] ? host : "host", stamp);
	snprintf(st.dir, sizeof st.dir, "%s/.%s.staging", ev->outdir, base);
	intr_rmtree(st.dir);
	if (mkdir(st.dir, 0700)) { snprintf(ev->msg, sizeof ev->msg, "%s", _("無法在存放的資料夾建立暫存資料夾")); return -1; }
	IResult local;
	const IResult *r = ev->res;
	int own = 0;
	if (!r) { if (intr_load_last(&local) == 0) { r = &local; own = 1; } }
	Buf b = { 0 };
	/* 入侵檢查結果 */
	if (r) {
		char *mem = NULL;
		size_t ml = 0;
		FILE *f = open_memstream(&mem, &ml);
		intr_print_text(r, f, 0, 0);
		fclose(f);
		sput(&st, "intrusion.txt", _("入侵檢查結果（文字）：每項的嚴重度、證據、建議"), mem);
		free(mem);
		f = open_memstream(&mem, &ml);
		intr_print_json(r, f, 0);
		fclose(f);
		sput(&st, "intrusion.json", _("入侵檢查結果（JSON，給資安人員的工具用）"), mem);
		free(mem);
	}
	/* 時間線與被標記的日誌 */
	if (ev->tl && ev->tl->n) {
		b.n = 0;
		Buf bj = { 0 };
		bput(&b, "%s\n\n", _("事件時間線（依時間排序；[證據] 表示你標記為證據的日誌行）"));
		bput(&bj, "[");
		Buf marked = { 0 };
		bput(&marked, "%s\n\n", _("被標記為證據的日誌行與事件"));
		for (int i = 0; i < ev->tl->n; i++) {
			const TEvent *e = &ev->tl->v[i];
			char ts[48];
			fmt_time(e->ts, ts, sizeof ts);
			bput(&b, "%s  [%s]%s %s%s%s\n", ts, dr_sev_name(e->sev), e->evidence ? _(" [證據]") : "", e->text, e->note[0] ? "  # " : "", e->note);
			bput(&bj, "%s{\"time\":%ld,\"severity\":\"%s\",\"evidence\":%s,\"user\":\"%s\",\"ip\":\"%s\",\"text\":\"", i ? "," : "", (long)e->ts, dr_sev_name(e->sev), e->evidence ? "true" : "false", e->user, e->ip);
			for (const char *q = e->text; *q; q++) { if (*q == '"' || *q == '\\') bput(&bj, "\\%c", *q); else if ((unsigned char)*q < 0x20) bput(&bj, " "); else bput(&bj, "%c", *q); }
			bput(&bj, "\"}");
			if (e->evidence) bput(&marked, "%s  %s\n", ts, e->text);
		}
		bput(&bj, "]\n");
		char nar[1600];
		tl_narrative(ev->tl, nar, sizeof nar);
		bput(&b, "\n%s\n%s\n", _("自動整理的敘述："), nar);
		sput(&st, "timeline.txt", _("事件時間線與自動整理的敘述"), b.b ? b.b : "");
		sput(&st, "timeline.json", _("事件時間線（JSON）"), bj.b ? bj.b : "[]");
		sput(&st, "logs-marked.txt", _("你標記為證據的日誌行"), marked.b ? marked.b : "");
		free(bj.b); free(marked.b);
		b.n = 0;
	}
	/* 目前篩選的日誌（最多 20000 行） */
	if (ev->view && ev->filter && intr_view_count(ev->view) > 0) {
		char tmpf[INTR_PATH + 40];
		snprintf(tmpf, sizeof tmpf, "%s/logs-filtered.txt", st.dir);
		if (intr_view_export(ev->view, tmpf, 0, 0, ev->filter, 20000) == 0) {
			char *t = intr_slurp_max(tmpf, 8u << 20, NULL);
			if (t) { unlink(tmpf); sput(&st, "logs-filtered.txt", _("目前日誌檢視器篩選出來的日誌（最多 20000 行）"), t); free(t); }
		}
	}
	/* 行程與連線快照 */
	{
		char *o = run1("ps", "-eo", "pid,ppid,uid,user,etime,stat,args", "--forest");
		if (o) { sput(&st, "processes.txt", _("行程清單（ps，含樹狀關係；參數裡的密碼已遮蔽）"), o); free(o); }
		b.n = 0;
		proc_list(&b);
		sput(&st, "processes-proc.txt", _("行程清單（直接讀 /proc：名稱、執行檔、參數）；跟 ps 對照可以看出被藏起來的行程"), b.b ? b.b : "");
		b.n = 0;
		o = run1("ss", "-tunap", NULL, NULL);
		if (!o) o = run1("ss", "-tuna", NULL, NULL);
		if (o) { sput(&st, "connections.txt", _("網路連線（ss -tunap）：誰連到哪裡、誰在監聽"), o); free(o); }
		static const char *nf[] = { "/proc/net/tcp", "/proc/net/tcp6", "/proc/net/udp", "/proc/net/udp6" };
		for (size_t i = 0; i < LEN(nf); i++) {
			char p[INTR_PATH];
			char *t = intr_slurp_max(intr_R(p, sizeof p, nf[i]), 4u << 20, NULL);
			if (t) { bput(&b, "== %s\n%s\n", nf[i], t); free(t); }
		}
		sput(&st, "connections-proc.txt", _("網路連線（直接讀 /proc/net，不經過 ss）"), b.b ? b.b : "");
		b.n = 0;
	}
	/* 核心模組 */
	{
		char p[INTR_PATH];
		char *t = intr_slurp_max(intr_R(p, sizeof p, "/proc/modules"), 4u << 20, NULL);
		bput(&b, "== /proc/modules\n%s\n", t ? t : "(無法讀取)\n");
		free(t);
		t = intr_slurp_max(intr_R(p, sizeof p, "/proc/sys/kernel/tainted"), 32, NULL);
		bput(&b, "== tainted\n%s\n", t ? t : "?\n");
		free(t);
		DIR *d = opendir(intr_R(p, sizeof p, "/sys/module"));
		struct dirent *e;
		bput(&b, "== /sys/module（有 initstate 的＝可載入模組）\n");
		while (d && (e = readdir(d))) {
			char ip[INTR_PATH + 300];
			snprintf(ip, sizeof ip, "%s/%s/initstate", p, e->d_name);
			if (!access(ip, F_OK)) bput(&b, "%s\n", e->d_name);
		}
		if (d) closedir(d);
		sput(&st, "modules.txt", _("已載入的核心模組（/proc/modules 與 /sys/module 兩個來源，可以對照有沒有被藏起來的）、tainted 位元"), b.b ? b.b : "");
		b.n = 0;
	}
	/* 排程、服務、啟動項 */
	persist_lists(&b);
	sput(&st, "persistence.txt", _("排程（cron）、systemd 單元、rc.local、profile.d、桌面自動啟動項的內容（不含註解；機密已遮蔽）"), b.b ? b.b : "");
	b.n = 0;
	/* 重要檔案雜湊與屬性 */
	{
		static const char *files[] = { "/etc/passwd", "/etc/group", "/etc/hosts", "/etc/ssh/sshd_config", "/etc/ld.so.preload", "/etc/ld.so.conf", "/etc/crontab", "/etc/profile", "/etc/environment", "/etc/rc.local", "/etc/sudoers", "/etc/pam.d/sshd", "/etc/pam.d/sudo", "/etc/pam.d/login", "/etc/pam.d/common-auth", "/etc/pam.d/system-auth",
			"/usr/bin/ps", "/usr/bin/ls", "/usr/bin/ss", "/usr/bin/netstat", "/usr/bin/top", "/usr/bin/lsof", "/usr/bin/find", "/usr/bin/ssh", "/usr/sbin/sshd", "/usr/bin/sudo", "/usr/bin/su", "/usr/bin/passwd", "/bin/login", "/usr/bin/login", "/usr/bin/bash", "/bin/bash", "/usr/bin/sh", "/usr/sbin/cron", "/usr/sbin/crond", "/usr/bin/systemctl" };
		bput(&b, "# %s\n", _("路徑 / SHA-256 / 權限 / 擁有者 / 大小 / 修改時間。/etc/shadow 不收（含密碼雜湊）。"));
		for (size_t i = 0; i < LEN(files); i++) hash_line(&b, files[i]);
		if (r) for (int i = 0; i < r->f.n; i++) { const IFind *f = &r->f.v[i]; if (f->subject[0] == '/' && f->sev >= DR_SEV_LOW) hash_line(&b, f->subject); }
		/* 帳號清單（只有名稱、UID、shell，不含密碼） */
		char p[INTR_PATH];
		char *t = intr_slurp_max(intr_R(p, sizeof p, "/etc/passwd"), 1 << 20, NULL);
		if (t) { bput(&b, "\n== /etc/passwd（只有帳號、UID、家目錄、shell）\n"); for (char *l = t; *l; ) { char *nl = strchr(l, '\n'); if (nl) *nl = 0; char *c = strchr(l, ':'); if (c) { char *c2 = strchr(c + 1, ':'); if (c2) bput(&b, "%.*s:x%s\n", (int)(c - l), l, c2); } if (!nl) break; l = nl + 1; } free(t); }
		sput(&st, "file-hashes.txt", _("重要檔案的雜湊與屬性（不含 /etc/shadow）；日後可拿來比對有沒有被改"), b.b ? b.b : "");
		b.n = 0;
	}
	/* 系統資訊 */
	{
		char p[INTR_PATH];
		char *o = run1("uname", "-a", NULL, NULL);
		char *t = intr_slurp_max(intr_R(p, sizeof p, "/etc/os-release"), 4096, NULL);
		char *u = intr_slurp_max(intr_R(p, sizeof p, "/proc/uptime"), 100, NULL);
		char ts[48];
		fmt_time(now, ts, sizeof ts);
		bput(&b, "%s：%s\n%s：%s\n== uname\n%s\n== os-release\n%s\n== uptime（秒）\n%s\n", _("建立時間"), ts, _("主機名稱"), host, o ? o : "?\n", t ? t : "?\n", u ? u : "?\n");
		free(o); free(t); free(u);
		sput(&st, "system.txt", _("系統與核心版本、開機時間"), b.b ? b.b : "");
		b.n = 0;
	}
	/* README */
	{
		char ts[48];
		fmt_time(now, ts, sizeof ts);
		bput(&b, "%s\n=========\n\n", _("主機醫生 證據包"));
		bput(&b, "%s：%s\n%s：%s\n\n", _("建立時間"), ts, _("主機名稱"), host);
		bput(&b, "%s\n\n%s", _("這是在懷疑電腦被入侵時，保存當時狀態用的資料。它只讀取、只保存文字與雜湊，沒有改動任何系統檔案。\n"
			"重要：\n"
			"  1. 請把這個檔案搬到外部媒體（隨身碟、另一台電腦），不要只放在這台機器上——如果它真的被入侵了，攻擊者看得到、也改得到。\n"
			"  2. 這個包裡「沒有」密碼雜湊（不讀 /etc/shadow）、沒有私鑰、沒有 authorized_keys 的內容（只有指紋）、沒有檔案本體（只有雜湊與屬性）；文字中的 password=、token= 之類也已遮蔽。\n"
			"  3. 這些是在本機上收集的；被攻陷的核心（例如核心層的 rootkit）可以讓看到的內容不真實。若要認真鑑識，請用外部乾淨環境（開機光碟）重新取證。\n\n"
			"檔案說明：\n"), st.list);
		bput(&b, "\n%s\n  sha256sum -c %s.tar.gz.sha256\n%s\n", _("驗證整包沒有被改過（在別台電腦上）："), base, _("（整包的 SHA-256 在建立完成時也會顯示在畫面上；請另外抄下來。）"));
		sput(&st, "README.txt", _("這份說明"), b.b ? b.b : "");
		free(b.b);
	}
	if (own) intr_result_free(&local);
	if (st.bad) { snprintf(ev->msg, sizeof ev->msg, "%s", _("有檔案含有密碼雜湊或私鑰特徵，為了安全沒有建立證據包")); intr_rmtree(st.dir); return -1; }
	/* 打包：tar 排序、擁有者歸零，讓同樣的內容得到同樣的整包 */
	char out[INTR_PATH + 200], outtar[INTR_PATH + 200];
	snprintf(outtar, sizeof outtar, "%s/%s.tar.gz", ev->outdir, base);
	snprintf(out, sizeof out, "%s", outtar);
	const char *av[] = { "tar", "--sort=name", "--owner=0", "--group=0", "--numeric-owner", "-czf", outtar, "-C", st.dir, ".", NULL };
	char *o = intr_run(av, 120000, NULL, 1);
	intr_rmtree(st.dir);
	struct stat os;
	if (!o || stat(outtar, &os)) { free(o); snprintf(ev->msg, sizeof ev->msg, "%s", _("打包失敗（需要 tar）")); return -1; }
	free(o);
	chmod(outtar, 0600);
	if (ev->passphrase && *ev->passphrase) {
		char gpgout[INTR_PATH + 220];
		snprintf(gpgout, sizeof gpgout, "%s.gpg", outtar);
		unlink(gpgout);
		const char *gv[] = { "gpg", "--batch", "--yes", "--pinentry-mode", "loopback", "--passphrase-fd", "0", "--symmetric", "--cipher-algo", "AES256", "-o", gpgout, outtar, NULL };
		int rc = run_stdin(gv, ev->passphrase);
		if (rc != 0 || stat(gpgout, &os)) { snprintf(ev->msg, sizeof ev->msg, "%s", _("加密失敗；沒有加密的證據包仍保留在存放的資料夾")); snprintf(ev->out_path, sizeof ev->out_path, "%s", outtar); intr_file_sha256(outtar, ev->sha256, NULL); return -1; }
		unlink(outtar);   /* 只留加密的那份 */
		chmod(gpgout, 0600);
		snprintf(out, sizeof out, "%s", gpgout);
	}
	char hx[65];
	intr_file_sha256(out, hx, NULL);
	char shaf[INTR_PATH + 240];
	snprintf(shaf, sizeof shaf, "%s.sha256", out);
	FILE *f = fopen(shaf, "w");
	if (f) { fprintf(f, "%s  %s\n", hx, intr_base(out)); fclose(f); }
	snprintf(ev->out_path, sizeof ev->out_path, "%s", out);
	snprintf(ev->sha256, sizeof ev->sha256, "%s", hx);
	ev->nfiles = st.n;
	snprintf(ev->msg, sizeof ev->msg, _("已建立證據包（%d 個檔案）：%s"), st.n, intr_base(out));
	return 0;
}

int intr_evidence_verify(const char *path, const char *sha_file, char *msg, size_t n)
{
	char hx[65];
	if (intr_file_sha256(path, hx, NULL)) { snprintf(msg, n, "%s", _("讀不到證據包")); return 2; }
	char *t = intr_slurp_max(sha_file, 4096, NULL);
	if (!t) { snprintf(msg, n, _("整包的 SHA-256：%s（沒有可以比對的 .sha256 檔）"), hx); return 1; }
	int ok = !strncmp(t, hx, 64);
	free(t);
	snprintf(msg, n, ok ? _("符合：%s") : _("不符合！檔案可能被改過或損壞（目前是 %s）"), hx);
	return ok ? 0 : 1;
}

/* ---------------------------------------------------------------- 命令列 */
int intr_evidence_cli(int argc, char **argv)
{
	const char *dir = NULL, *pf = NULL, *ver = NULL;
	for (int i = 1; i + 1 < argc; i++) {
		if (!strcmp(argv[i], "--evidence")) dir = argv[i + 1];
		if (!strcmp(argv[i], "--passphrase-file")) pf = argv[i + 1];
		if (!strcmp(argv[i], "--verify-evidence")) ver = argv[i + 1];
	}
	if (ver) {
		char sf[INTR_PATH + 16], msg[300];
		snprintf(sf, sizeof sf, "%s.sha256", ver);
		int rc = intr_evidence_verify(ver, sf, msg, sizeof msg);
		printf("%s\n", msg);
		return rc;
	}
	if (!dir) return 3;
	char pass[256] = "";
	if (pf) {
		char *t = intr_slurp_max(pf, 255, NULL);
		if (t) { snprintf(pass, sizeof pass, "%s", t); pass[strcspn(pass, "\n")] = 0; free(t); }
	}
	Timeline tl;
	tl_load(&tl);
	IEvid ev;
	memset(&ev, 0, sizeof ev);
	ev.outdir = dir; ev.passphrase = pass[0] ? pass : NULL; ev.tl = &tl;
	int rc = intr_evidence_build(&ev);
	printf("%s\n", ev.msg);
	if (rc == 0 || ev.out_path[0]) printf("SHA-256: %s\n%s\n", ev.sha256, ev.out_path);
	tl_free(&tl);
	return rc ? 3 : 0;
}

/* ---------------------------------------------------------------- 處置：網路與步驟文字 */
void intr_respond_probe(IRespond *r)
{
	memset(r, 0, sizeof *r);
	r->nmcli = dr_have("nmcli"); r->rfkill = dr_have("rfkill"); r->pfw = dr_have("pomelo-firewall"); r->gpg = dr_have("gpg");
	if (getenv("POMELO_INTR_FAKE_NET")) { r->nmcli = 1; r->rfkill = 1; }
}

static int fake_net(const char *what)
{
	const char *log = getenv("POMELO_INTR_NETLOG");
	if (!getenv("POMELO_INTR_FAKE_NET")) return 0;
	if (log) { FILE *f = fopen(log, "a"); if (f) { fprintf(f, "%s\n", what); fclose(f); } }
	return 1;
}

int intr_net_down(char *msg, size_t n)
{
	if (fake_net("down")) { snprintf(msg, n, "%s", _("（測試模式：沒有真的斷網）")); return 0; }
	if (dr_have("nmcli")) {
		const char *av[] = { "nmcli", "networking", "off", NULL };
		char *o = intr_run(av, 15000, NULL, 0);
		free(o);
		const char *st[] = { "nmcli", "networking", NULL };
		char *s = intr_run(st, 5000, NULL, 0);
		int off = s && strstr(s, "disabled");
		free(s);
		if (off) { snprintf(msg, n, "%s", _("已暫時斷網。要恢復請按「恢復網路」。")); return 0; }
	}
	if (dr_have("rfkill")) {
		const char *av[] = { "rfkill", "block", "all", NULL };
		char *o = intr_run(av, 10000, NULL, 0);
		free(o);
		snprintf(msg, n, "%s", _("已用 rfkill 關閉無線（有線網路沒有關：請拔掉網路線）。要恢復請按「恢復網路」。"));
		return 0;
	}
	snprintf(msg, n, "%s", _("沒有 nmcli 也沒有 rfkill，無法自動斷網。請直接拔掉網路線、關閉 Wi-Fi。"));
	return -1;
}

int intr_net_up(char *msg, size_t n)
{
	if (fake_net("up")) { snprintf(msg, n, "%s", _("（測試模式）")); return 0; }
	if (dr_have("nmcli")) { const char *av[] = { "nmcli", "networking", "on", NULL }; free(intr_run(av, 15000, NULL, 0)); }
	if (dr_have("rfkill")) { const char *av[] = { "rfkill", "unblock", "all", NULL }; free(intr_run(av, 10000, NULL, 0)); }
	snprintf(msg, n, "%s", _("已恢復網路（連線會在幾秒內回來）。"));
	return 0;
}

static const char *const step_title[] = {
	N_("先別關機，也別刪檔"), N_("斷開網路"), N_("保存證據"), N_("變更所有密碼與金鑰"), N_("從乾淨的環境重新安裝或還原"), N_("通報與求助"),
};
static const char *const step_body[] = {
	N_("關機或重新開機會讓記憶體裡的證據消失（執行中的惡意程式、網路連線、解密後的內容）；刪除檔案會破壞證據、也可能讓攻擊者察覺。先保持現狀，照下面的步驟保存證據。"),
	N_("斷開網路能阻止攻擊者繼續操作、外傳資料。可以按下面的「暫時斷網」（會先請你確認），或直接拔掉網路線、關閉 Wi-Fi。不要用關機代替斷網。\n如果你已經安裝了 pomelo-firewall，也可以用它的「封鎖所有出入站（保留本機管理連線）」。這只是提示，主機醫生不依賴它。"),
	N_("按「建立證據包」，把入侵檢查結果、你標記的日誌、時間線、行程與連線快照、已載入的核心模組、排程與服務清單、重要檔案的雜湊打包成一個檔案，並算出整包的 SHA-256。證據包「不含」密碼雜湊與私鑰。請把它搬到外部媒體（隨身碟或另一台電腦），不要只留在這台機器上。"),
	N_("假設攻擊者已經拿到這台電腦上能看到的一切。從另一台沒有問題的電腦，依序更換：\n  • 本機使用者密碼（尤其是管理員與 root）\n  • SSH 金鑰（在其他伺服器上移除這台的舊公開金鑰，重新產生一組）\n  • 瀏覽器儲存的密碼與登入狀態、密碼管理員\n  • 雲端帳號（電子郵件、雲端硬碟、程式碼託管、銀行）與 API 金鑰、存取權杖\n  • 開啟雙重驗證。\n不要在這台懷疑被入侵的電腦上做這些事。"),
	N_("已經被入侵的系統，無法保證清得乾淨（尤其是核心層的 rootkit）。最穩妥的做法：把重要資料備份（只備份資料檔，不要備份執行檔與設定），用乾淨的安裝光碟重新安裝；或還原到確定入侵發生之前的備份。重新安裝後，資料要先掃描再放回去，所有密碼與金鑰都用新的。"),
	N_("依你的情況：公司或學校的電腦，立刻通知資訊或資安人員；有個人資料外洩的疑慮，依當地法規向主管機關通報；金融帳號有異常，聯絡該金融機構。可以向當地的資安事件通報單位、你的網路服務提供者或可信任的資安專業人員求助，並帶著證據包。保留所有可能相關的訊息與時間。"),
};
const char *intr_steps_text(int i) { return i >= 0 && i < 6 ? _(step_title[i]) : ""; }
const char *intr_step_body(int i) { return i >= 0 && i < 6 ? _(step_body[i]) : ""; }
