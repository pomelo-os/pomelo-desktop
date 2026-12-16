/* SPDX-License-Identifier: GPL-3.0-or-later */
/* engine.c — 備份引擎：rsync 硬連結快照、封存模式、進度、紀錄、保留策略執行
 *
 * 格式：<備份位置>/pomelo-backup/<計畫>/ 底下，
 *   .pomelo-plan                   計畫根目錄標記（沒有它，任何刪除都不會進行）
 *   2026-11-18_020000/             一份完整快照（用檔案管理員就能瀏覽；用 --link-dest 讓沒變的檔案共用硬連結）
 *     .pomelo-backup               快照標記檔（計畫、版本、起訖時間、檔案數、位元組數、狀態、各來源的標籤與原路徑）
 *     <標籤>/…                     每個來源資料夾一個子資料夾
 *   2026-11-18_020000.partial/     進行中（成功後原子改名；失敗或被中斷會清掉）
 *   latest -> 2026-11-18_020000    最新一份完整快照的符號連結
 * 封存模式：<日期>.tar.zst[.gpg] 加 <日期>.meta（標記檔），每次完整備份。 */
#include "bk.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

const char *bk_passphrase;
static volatile sig_atomic_t g_cancel;
static volatile pid_t g_child;
void bk_engine_signal(int sig) { (void)sig; g_cancel = 1; if (g_child > 0) kill(g_child, SIGTERM); }

int bk_plan_root(const BkPlan *p, char *out, size_t n)
{
	if (p->kind == BK_KIND_SSH) return -1;
	if ((size_t)snprintf(out, n, "%s/pomelo-backup/%s", p->dest, p->id) >= n) return -1;
	return 0;
}

/* ---------------------------------------------------------------- 標記檔與快照清單 */
static int marker_write(const char *path, const BkPlan *p, const BkResult *r, const char (*labels)[64], int nl)
{
	Sb s; sb_init(&s);
	sb_add(&s, "pomelo-backup=1\n");
	sb_printf(&s, "plan=%s\nversion=%s\nstart=%ld\nend=%ld\nstatus=%s\nfiles=%ld\nbytes=%llu\nxfer=%llu\nskipped=%d\n", p->id, BK_VERSION, (long)r->start, (long)r->end, r->status == BK_EXIT_WARN ? "warn" : "ok", r->files, r->bytes, r->xfer, r->skipped);
	sb_printf(&s, "mode=%s\n", p->mode == BK_MODE_ARCHIVE ? "archive" : "snapshot");
	for (int i = 0; i < nl; i++) sb_printf(&s, "src=%s\t%s\n", labels[i], p->src[i]);
	int rc = bk_write_atomic(path, s.p, s.n, 0644);
	sb_free(&s);
	return rc;
}
int bk_snap_read_marker(const char *file, BkSnap *s)
{
	char *t = bk_read_file(file, 1 << 20, NULL);
	if (!t) return -1;
	int ok = 0;
	s->nsrc = 0;
	char *sv = NULL;
	for (char *l = strtok_r(t, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
		char *v = strchr(l, '=');
		if (!v) continue;
		*v++ = 0;
		if (!strcmp(l, "pomelo-backup")) ok = 1;
		else if (!strcmp(l, "start")) s->start = atol(v);
		else if (!strcmp(l, "end")) s->end = atol(v);
		else if (!strcmp(l, "status")) s->status = !strcmp(v, "warn");
		else if (!strcmp(l, "files")) s->files = atol(v);
		else if (!strcmp(l, "bytes")) s->bytes = strtoull(v, NULL, 10);
		else if (!strcmp(l, "xfer")) s->xfer = strtoull(v, NULL, 10);
		else if (!strcmp(l, "skipped")) s->skipped = atoi(v);
		else if (!strcmp(l, "mode")) s->archive = !strcmp(v, "archive");
		else if (!strcmp(l, "src") && s->nsrc < BK_MAXSRC) {
			char *tab = strchr(v, '\t');
			if (!tab) continue;
			*tab = 0;
			bk_cpy(s->label[s->nsrc], 64, v); bk_cpy(s->orig[s->nsrc], BK_PATH, tab + 1);
			s->nsrc++;
		}
	}
	free(t);
	return ok ? 0 : -1;
}
static int cmp_snap(const void *a, const void *b) { time_t x = ((const BkSnap *)a)->t, y = ((const BkSnap *)b)->t; return x < y ? 1 : x > y ? -1 : 0; }
int bk_snap_list(const BkPlan *p, BkSnap **out)
{
	char root[BK_PATH];
	*out = NULL;
	if (bk_plan_root(p, root, sizeof root)) return 0;
	DIR *D = opendir(root);
	if (!D) return 0;
	BkSnap *v = NULL; int n = 0, cap = 0;
	struct dirent *e;
	while ((e = readdir(D))) {
		time_t t;
		if (bk_snap_name_parse(e->d_name, &t)) continue;
		size_t l = strlen(e->d_name);
		int arch = l > 5 && !strcmp(e->d_name + l - 5, ".meta");
		if (l != 17 && !arch) continue;                   /* 略過 .partial、.deleting 與封存檔本體 */
		BkSnap s; memset(&s, 0, sizeof s);
		snprintf(s.name, sizeof s.name, "%.17s", e->d_name);
		s.t = t;
		char f[BK_PATH + 64];
		snprintf(f, sizeof f, "%s/%s%s", root, e->d_name, arch ? "" : "/.pomelo-backup");
		struct stat st;
		if (!arch) { snprintf(f, sizeof f, "%s/%s", root, e->d_name); if (lstat(f, &st) || !S_ISDIR(st.st_mode)) continue; snprintf(f, sizeof f, "%s/%s/.pomelo-backup", root, e->d_name); }
		s.ok = bk_snap_read_marker(f, &s) == 0;
		if (arch) {
			s.archive = 1;
			const char *ex[] = { ".tar.zst", ".tar.gz", ".tar.zst.gpg", ".tar.gz.gpg" };
			for (int i = 0; i < 4; i++) { char a[BK_PATH + 80]; snprintf(a, sizeof a, "%s/%.17s%s", root, e->d_name, ex[i]); if (!access(a, F_OK)) { snprintf(s.file, sizeof s.file, "%.17s%s", e->d_name, ex[i]); break; } }
			if (!s.file[0]) s.ok = 0;
		}
		if (n == cap) { cap = cap ? cap * 2 : 32; v = realloc(v, (size_t)cap * sizeof *v); }
		v[n++] = s;
	}
	closedir(D);
	if (n) qsort(v, (size_t)n, sizeof *v, cmp_snap);
	*out = v;
	return n;
}

/* ---------------------------------------------------------------- 進度檔與紀錄 */
static void progress_write(const char *id, const char *state, long files, long total, unsigned long long bytes, double speed, long eta, const char *cur)
{
	char d[BK_PATH], f[BK_PATH + 80];
	bk_cachedir(d, sizeof d);
	bk_mkdir_p(d, 0700);
	snprintf(f, sizeof f, "%s/progress-%s.json", d, id);
	Sb s; sb_init(&s);
	sb_printf(&s, "{\"plan\":\"%s\",\"state\":\"%s\",\"pid\":%d,\"files\":%ld,\"total\":%ld,\"bytes\":%llu,\"speed\":%.0f,\"eta\":%ld,\"ts\":%ld,\"cur\":", id, state, (int)getpid(), files, total, bytes, speed, eta, (long)time(NULL));
	sb_json_str(&s, cur ? cur : "");
	sb_add(&s, "}\n");
	bk_write_atomic(f, s.p, s.n, 0600);
	sb_free(&s);
}
static char *jfield(const char *line, const char *key, char *out, size_t n)
{
	char pat[48];
	snprintf(pat, sizeof pat, "\"%s\":", key);
	const char *p = strstr(line, pat);
	if (!p || (p != line + 1 && p[-1] != ',' && p[-1] != '{')) { out[0] = 0; return NULL; }
	p += strlen(pat);
	size_t k = 0;
	if (*p == '"') {
		for (p++; *p && *p != '"' && k + 1 < n; p++) {
			if (*p == '\\' && p[1]) { p++; out[k++] = *p == 'n' ? '\n' : *p == 't' ? '\t' : *p; }
			else out[k++] = *p;
		}
	} else while (*p && *p != ',' && *p != '}' && k + 1 < n) out[k++] = *p++;
	out[k] = 0;
	return out;
}
int bk_progress_read(const char *id, char *state, size_t sn, long *files, long *total, unsigned long long *bytes, double *speed, long *eta, char *cur, size_t cn, long *pid)
{
	char d[BK_PATH], f[BK_PATH + 80], v[600];
	bk_cachedir(d, sizeof d);
	snprintf(f, sizeof f, "%s/progress-%s.json", d, id);
	char *t = bk_read_file(f, 8192, NULL);
	if (!t) return -1;
	jfield(t, "state", state, sn);
	jfield(t, "files", v, sizeof v); *files = atol(v);
	jfield(t, "total", v, sizeof v); *total = atol(v);
	jfield(t, "bytes", v, sizeof v); *bytes = strtoull(v, NULL, 10);
	jfield(t, "speed", v, sizeof v); *speed = atof(v);
	jfield(t, "eta", v, sizeof v); *eta = atol(v);
	jfield(t, "cur", cur, cn);
	jfield(t, "pid", v, sizeof v); *pid = atol(v);
	free(t);
	if (*pid > 0 && kill((pid_t)*pid, 0) && errno == ESRCH) return -2;   /* 程序已經不在了（被殺）：過期的進度檔 */
	return 0;
}
void bk_log_append(const char *id, const BkResult *r, const char *kind)
{
	char d[BK_PATH], f[BK_PATH + 80];
	bk_statedir(d, sizeof d);
	bk_mkdir_p(d, 0700);
	snprintf(f, sizeof f, "%s/%s.jsonl", d, id);
	Sb s; sb_init(&s);
	sb_printf(&s, "{\"ts\":%ld,\"kind\":\"%s\",\"status\":%d,\"start\":%ld,\"end\":%ld,\"files\":%ld,\"bytes\":%llu,\"xfer\":%llu,\"skipped\":%d,\"rc\":%d,\"snap\":", (long)(r->end ? r->end : bk_now()), kind, r->status, (long)r->start, (long)r->end, r->files, r->bytes, r->xfer, r->skipped, r->rsync_rc);
	sb_json_str(&s, r->snap);
	sb_add(&s, ",\"msg\":");
	sb_json_str(&s, r->msg);
	sb_add(&s, ",\"warn\":");
	Sb w; sb_init(&w);
	for (int i = 0; i < r->nwarn && i < 8; i++) { if (i) sb_add(&w, "\x1f"); sb_add(&w, r->warn[i]); }
	sb_json_str(&s, w.p ? w.p : "");
	sb_free(&w);
	sb_add(&s, "}\n");
	char *old = bk_read_file(f, 1 << 20, NULL);
	size_t ol = old ? strlen(old) : 0;
	if (old && ol > 200000) {                       /* 大小上限：只留最後 300 行 */
		int lines = 0; char *p = old + ol;
		while (p > old && lines < 300) { p--; if (*p == '\n' && p != old + ol - 1) lines++; }
		if (*p == '\n') p++;
		memmove(old, p, strlen(p) + 1); ol = strlen(old);
	}
	Sb all; sb_init(&all);
	if (old) sb_addn(&all, old, ol);
	sb_addn(&all, s.p, s.n);
	bk_write_atomic(f, all.p, all.n, 0600);
	sb_free(&all); sb_free(&s); free(old);
}
int bk_log_read(const char *id, BkResult *out, char kinds[][12], time_t *ts, int max)
{
	char d[BK_PATH], f[BK_PATH + 80];
	bk_statedir(d, sizeof d);
	snprintf(f, sizeof f, "%s/%s.jsonl", d, id);
	char *t = bk_read_file(f, 1 << 21, NULL);
	if (!t) return 0;
	char **ls = NULL; int nl = 0, cap = 0;
	char *sv = NULL;
	for (char *l = strtok_r(t, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) { if (nl == cap) { cap = cap ? cap * 2 : 128; ls = realloc(ls, (size_t)cap * sizeof *ls); } ls[nl++] = l; }
	int n = 0;
	for (int i = nl - 1; i >= 0 && n < max; i--) {
		char v[800];
		if (ls[i][0] != '{') continue;
		BkResult *r = &out[n];
		memset(r, 0, sizeof *r);
		if (!jfield(ls[i], "ts", v, sizeof v)) continue;
		if (ts) ts[n] = atol(v);
		jfield(ls[i], "kind", v, sizeof v); if (kinds) bk_cpy(kinds[n], 12, v);
		jfield(ls[i], "status", v, sizeof v); r->status = atoi(v);
		jfield(ls[i], "start", v, sizeof v); r->start = atol(v);
		jfield(ls[i], "end", v, sizeof v); r->end = atol(v);
		jfield(ls[i], "files", v, sizeof v); r->files = atol(v);
		jfield(ls[i], "bytes", v, sizeof v); r->bytes = strtoull(v, NULL, 10);
		jfield(ls[i], "xfer", v, sizeof v); r->xfer = strtoull(v, NULL, 10);
		jfield(ls[i], "skipped", v, sizeof v); r->skipped = atoi(v);
		jfield(ls[i], "rc", v, sizeof v); r->rsync_rc = atoi(v);
		jfield(ls[i], "snap", r->snap, sizeof r->snap);
		jfield(ls[i], "msg", r->msg, sizeof r->msg);
		jfield(ls[i], "warn", v, sizeof v);
		char *sv2 = NULL;
		for (char *w = strtok_r(v, "\x1f", &sv2); w && r->nwarn < 8; w = strtok_r(NULL, "\x1f", &sv2)) bk_cpy(r->warn[r->nwarn++], 320, w);
		n++;
	}
	free(ls); free(t);
	return n;
}

/* rsync 退出碼 → 本工具結束碼。nperm＝「權限不足」的錯誤數、nother＝其他錯誤數 */
int bk_rsync_exit_map(int rc, int nperm, int nother)
{
	(void)nperm;
	if (rc == 0) return BK_EXIT_OK;
	if (rc == 24) return BK_EXIT_WARN;                   /* 傳輸中來源檔案消失：警告 */
	if (rc == 23) return nother > 0 ? BK_EXIT_FAIL : BK_EXIT_WARN;   /* 部分傳輸：只有權限問題算警告 */
	return BK_EXIT_FAIL;
}

/* ---------------------------------------------------------------- 外部指令 */
static int have_cmd(const char *c)
{
	const char *path = getenv("PATH");
	if (!path) path = "/usr/bin:/bin";
	char *cp = strdup(path), *sv = NULL;
	int ok = 0;
	for (char *d = strtok_r(cp, ":", &sv); d && !ok; d = strtok_r(NULL, ":", &sv)) { char f[BK_PATH]; snprintf(f, sizeof f, "%s/%s", d, c); ok = access(f, X_OK) == 0; }
	free(cp);
	return ok;
}
typedef struct { int xattr; } RsyncCaps;
static int rsync_has(const char *word)
{
	const char *a[] = { "rsync", "--version", NULL };
	char *o = bk_capture(a, 5, NULL);
	int r = o && strstr(o, word) != NULL;
	free(o);
	return r;
}
static void lowprio(void)
{
	if (nice(19) == -1 && errno) {}
#ifdef SYS_ioprio_set
	syscall(SYS_ioprio_set, 1, 0, (3 << 13));            /* IOPRIO_CLASS_IDLE */
#endif
}
static void add_arg(char **av, int *n, const char *a) { av[(*n)++] = strdup(a); }

typedef struct {
	long reg, files_listed, xfer_files;
	unsigned long long total, xfer;
	int nperm, nother, vanished;
	char first[8][320]; int nfirst;
	int rc;
} RStat;
static void stat_line(RStat *st, const char *l)
{
	char num[64]; const char *p;
	#define NUM(tag, dst, T) if ((p = strstr(l, tag))) { size_t k = 0; for (p += strlen(tag); *p && k < 62; p++) if (isdigit((unsigned char)*p)) num[k++] = *p; else if (*p != ',' && *p != ' ') break; num[k] = 0; dst = (T)strtoull(num, NULL, 10); return; }
	if (!strncmp(l, "Number of files:", 16)) {
		const char *r = strstr(l, "reg: ");
		char t1[40] = "", t2[40] = ""; size_t k = 0;
		for (const char *q = l + 16; *q && k < 38; q++) { if (*q >= '0' && *q <= '9') t1[k++] = *q; else if (*q == ',' || *q == ' ') { if (k) break; } else break; }
		k = 0;
		if (r) for (const char *q = r + 5; *q && k < 38; q++) { if (*q >= '0' && *q <= '9') t2[k++] = *q; else if (*q != ',') break; }   /* 數字有千分位逗號：100,000 */
		st->files_listed = atol(t1);
		st->reg = r ? atol(t2) : st->files_listed;
		return;
	}
	if (!strncmp(l, "Number of regular files transferred:", 36)) { NUM("transferred:", st->xfer_files, long) }
	if (!strncmp(l, "Total file size:", 16)) { NUM("size:", st->total, unsigned long long) }
	if (!strncmp(l, "Total transferred file size:", 28)) { NUM("size:", st->xfer, unsigned long long) }
	#undef NUM
}
/* 讀 rsync 的 stdout：\r 或 \n 分隔；進度行更新進度，其他行是檔名；回傳 rsync 的結束碼（被取消回傳 -1） */
typedef struct { const char *id; int pass; long base_files; unsigned long long base_bytes; long total_est; unsigned long long total_bytes; } ProgCtx;
static int run_rsync(char *const *argv, const char *errfile, RStat *st, ProgCtx *pc, volatile int *cancel, int low)
{
	int pf[2];
	if (pipe(pf)) return -2;
	pid_t pid = fork();
	if (pid < 0) return -2;
	if (pid == 0) {
		if (low) lowprio();
		int e = open(errfile, O_WRONLY | O_CREAT | O_TRUNC, 0600), dn = open("/dev/null", O_RDONLY);
		dup2(dn, 0); dup2(pf[1], 1); if (e >= 0) dup2(e, 2);
		close(pf[0]); close(pf[1]);
		setenv("LC_ALL", "C", 1);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(pf[1]);
	g_child = pid;
	char line[2048]; size_t ll = 0;
	long last_wr = 0; char cur[400] = "";
	long done_files = 0; unsigned long long done_bytes = 0; double speed = 0; long eta = 0, total = 0;
	for (;;) {
		struct pollfd pfd = { pf[0], POLLIN, 0 };
		int r = poll(&pfd, 1, 500);
		if ((cancel && *cancel) || g_cancel) { kill(pid, SIGTERM); break; }
		if (r < 0 && errno == EINTR) continue;
		if (r == 0) continue;
		char buf[4096];
		ssize_t n = read(pf[0], buf, sizeof buf);
		if (n <= 0) break;
		for (ssize_t i = 0; i < n; i++) {
			if (buf[i] != '\n' && buf[i] != '\r') { if (ll < sizeof line - 1) line[ll++] = buf[i]; continue; }
			line[ll] = 0; ll = 0;
			if (!line[0]) continue;
			const char *ck = strstr(line, "to-chk=");
			if (!ck) ck = strstr(line, "ir-chk=");
			char b1[64], sp[64], et[64]; int pct;
			if (sscanf(line, " %63s %d%% %63s %63s", b1, &pct, sp, et) == 4 && strchr(line, '%')) {
				char c2[64]; size_t k = 0;
				for (const char *q = b1; *q && k < 62; q++) if (isdigit((unsigned char)*q)) c2[k++] = *q;
				c2[k] = 0;
				done_bytes = strtoull(c2, NULL, 10);
				double v = atof(sp); speed = v * (strstr(sp, "GB") ? 1e9 : strstr(sp, "MB") ? 1e6 : strstr(sp, "kB") ? 1e3 : 1);
				int h = 0, m = 0, s = 0; if (sscanf(et, "%d:%d:%d", &h, &m, &s) == 3) eta = h * 3600L + m * 60 + s;
				if (ck) { long rem = 0, tot = 0; if (sscanf(ck + 7, "%ld/%ld", &rem, &tot) == 2) { done_files = tot - rem; total = tot; } }
				long nowms = (long)(time(NULL));
				if (pc && nowms != last_wr) {
					last_wr = nowms;
					long fl = pc->base_files + done_files, ft = pc->total_est > 0 ? pc->total_est : pc->base_files + total;
					if (!ck && pc->total_bytes > 0) fl = (long)((double)ft * (double)(pc->base_bytes + done_bytes) / (double)pc->total_bytes);   /* 大檔案傳到一半時 rsync 不報檔案數：用位元組比例估 */
					if (fl > ft) fl = ft;
					progress_write(pc->id, "run", fl, ft, pc->base_bytes + done_bytes, speed, eta, cur);
				}
			} else if (!strncmp(line, "Number of", 9) || !strncmp(line, "Total ", 6)) stat_line(st, line);
			else if (line[0] != ' ' && strncmp(line, "sent ", 5) && strncmp(line, "total size", 10) && strncmp(line, "Literal", 7) && strncmp(line, "Matched", 7) && strncmp(line, "File list", 9) && strncmp(line, "Number", 6) && strncmp(line, "building", 8) && strncmp(line, "created dir", 11)) bk_cpy(cur, sizeof cur, line);
		}
	}
	close(pf[0]);
	int ws = 0;
	waitpid(pid, &ws, 0);
	g_child = 0;
	if ((cancel && *cancel) || g_cancel) return -1;
	return WIFEXITED(ws) ? WEXITSTATUS(ws) : 128 + WTERMSIG(ws);
}
static void scan_err(const char *f, RStat *st)
{
	char *t = bk_read_file(f, 4 << 20, NULL);
	if (!t) return;
	char *sv = NULL;
	for (char *l = strtok_r(t, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
		if (!strncmp(l, "rsync error:", 12) || !strncmp(l, "rsync warning:", 14) || !strncmp(l, "sent ", 5)) continue;
		if (strstr(l, "file has vanished") || strstr(l, "vanished")) { st->vanished++; continue; }
		if (strstr(l, "Permission denied")) { st->nperm++; if (st->nfirst < 8) bk_cpy(st->first[st->nfirst++], 320, l); continue; }
		if (!strncmp(l, "rsync:", 6) || !strncmp(l, "rsync_", 6) || strstr(l, "failed:") || strstr(l, "No space left")) { st->nother++; if (st->nfirst < 8) bk_cpy(st->first[st->nfirst++], 320, l); }
	}
	free(t);
}


static void fmt_msg(BkResult *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void fmt_msg(BkResult *r, const char *fmt, ...) { va_list ap; va_start(ap, fmt); vsnprintf(r->msg, sizeof r->msg, fmt, ap); va_end(ap); }

static const char *xattr_fs[] = { "ext2", "ext3", "ext4", "xfs", "btrfs", "f2fs", "zfs", NULL };

/* ---------------------------------------------------------------- 一次備份：快照模式 */
static int run_snapshot(const BkPlan *p, const BkRunOpt *o, BkResult *r, const char *root, const BkDest *dst)
{
	char name[48], partial[BK_PATH + 64], tmpd[BK_PATH], errf[BK_PATH + 96];
	BkSnap *sn = NULL;
	int nsn = bk_snap_list(p, &sn);
	const BkSnap *base = NULL;
	for (int i = 0; i < nsn; i++) if (sn[i].ok && !sn[i].archive) { base = &sn[i]; break; }
	time_t t0 = r->start;
	for (int k = 0;; k++) {
		bk_snap_name(t0 + k, name, sizeof name);
		char a[BK_PATH + 80], b[BK_PATH + 80];
		snprintf(a, sizeof a, "%s/%s", root, name); snprintf(b, sizeof b, "%s/%s.partial", root, name);
		if (access(a, F_OK) && access(b, F_OK)) break;
	}
	snprintf(partial, sizeof partial, "%s/%s.partial", root, name);
	bk_cachedir(tmpd, sizeof tmpd);
	snprintf(errf, sizeof errf, "%s/rsync-err-%s.txt", tmpd, p->id);

	/* 標籤：資料夾名稱，重複的加編號 */
	char labels[BK_MAXSRC][64];
	for (int i = 0; i < p->nsrc; i++) {
		const char *b = strrchr(p->src[i], '/'); b = b ? b + 1 : p->src[i];
		char l[64]; int k = 0;
		for (; *b && k < 50; b++) l[k++] = (*b == '/' || (unsigned char)*b < 0x20) ? '_' : *b;
		l[k] = 0;
		if (!l[0] || !strcmp(l, ".") || !strcmp(l, "..")) bk_cpy(l, sizeof l, "folder");
		bk_cpy(labels[i], 64, l);
		for (int j = 0, c = 1; j < i; j++) if (!strcmp(labels[j], labels[i])) { snprintf(labels[i], 64, "%.50s-%d", l, ++c); j = -1; }
	}
	int usex = 0;
	for (int i = 0; xattr_fs[i]; i++) if (!strcmp(dst->fstype, xattr_fs[i])) usex = 1;
	if (usex && !rsync_has("xattrs")) usex = 0;

	/* ---- 預估要傳多少（乾跑）並檢查空間 ---- */
	unsigned long long need = 0, total_src = 0;
	long total_files = 0;
	progress_write(p->id, "scan", 0, 0, 0, 0, 0, "");
	char usable[BK_MAXSRC]; memset(usable, 0, sizeof usable);
	int nusable = 0;
	for (int i = 0; i < p->nsrc; i++) {
		struct stat st;
		if (stat(p->src[i], &st) || !S_ISDIR(st.st_mode)) { if (r->nwarn < 8) snprintf(r->warn[r->nwarn++], 320, _("找不到要備份的資料夾：%s（已略過）"), p->src[i]); r->skipped++; continue; }
		usable[i] = 1; nusable++;
		char *av[80]; int n = 0;
		add_arg(av, &n, "rsync"); add_arg(av, &n, "-aHn"); add_arg(av, &n, "--stats"); add_arg(av, &n, "--no-inc-recursive");
		if (usex) { add_arg(av, &n, "-A"); add_arg(av, &n, "-X"); }
		char tmp[BK_PATH + 64];
		if (base) { snprintf(tmp, sizeof tmp, "--link-dest=%s/%s/%s", root, base->name, labels[i]); add_arg(av, &n, tmp); }
		if (p->maxsize_mb) { snprintf(tmp, sizeof tmp, "--max-size=%ldM", p->maxsize_mb); add_arg(av, &n, tmp); }
		for (int e = 0; e < p->nexcl; e++) { snprintf(tmp, sizeof tmp, "--exclude=%s", p->excl[e]); add_arg(av, &n, tmp); }
		add_arg(av, &n, "--");
		snprintf(tmp, sizeof tmp, "%s/", p->src[i]); add_arg(av, &n, tmp);
		snprintf(tmp, sizeof tmp, "%s/%s/", partial, labels[i]); add_arg(av, &n, tmp);
		av[n] = NULL;
		RStat st2; memset(&st2, 0, sizeof st2);
		int rc = run_rsync(av, errf, &st2, NULL, o->cancel, p->lowprio);
		for (int k = 0; k < n; k++) free(av[k]);
		if (rc == -1) { fmt_msg(r, "%s", _("已取消")); free(sn); return BK_EXIT_FAIL; }
		if (rc != 0 && rc != 23 && rc != 24) { scan_err(errf, &st2); fmt_msg(r, _("無法預估備份大小（rsync 結束碼 %d）：%s"), rc, st2.first[0]); r->rsync_rc = rc; free(sn); return BK_EXIT_FAIL; }
		need += st2.xfer; total_src += st2.total; total_files += st2.reg;
	}
	if (!nusable) { fmt_msg(r, "%s", _("沒有任何可以備份的資料夾")); free(sn); return BK_EXIT_FAIL; }
	unsigned long long margin = dst->total / 20 > (1ULL << 30) ? dst->total / 20 : (1ULL << 30);
	if (dst->total && margin > dst->total / 4) margin = dst->total / 4;     /* 很小的目的地（測試或小隨身碟）：餘量最多 1/4 */
	if (dst->avail < need + margin) {
		int freed = 0;
		if (p->autoprune && nsn > 1 && !o->dry) {
			/* 使用者同意「空間不足時自動刪最舊的」：由舊到新刪，至少留最新一份（它是這次的比對基準） */
			for (int i = nsn - 1; i >= 1 && dst->avail < need + margin; i--) {
				if (!sn[i].ok) continue;
				char er[200];
				if (bk_delete_snapshot(p, sn[i].name, er, sizeof er) == 0) { freed++; BkDest d2; bk_dest_probe(root, p, &d2); ((BkDest *)dst)->avail = d2.avail; }
			}
		}
		if (dst->avail < need + margin) {
			char a[32], b[32];
			bk_fmt_bytes(need, a, sizeof a); bk_fmt_bytes(dst->avail, b, sizeof b);
			fmt_msg(r, _("備份位置的空間不夠：這次大約要 %s（外加安全餘量），只剩 %s。已停止，沒有動到原有的備份"), a, b);
			free(sn);
			return BK_EXIT_FAIL;
		}
		(void)freed;
	}
	if (o->dry) { snprintf(r->msg, sizeof r->msg, "%s", _("預估完成")); r->bytes = total_src; r->xfer = need; r->files = total_files; free(sn); return BK_EXIT_OK; }

	/* ---- 正式備份 ---- */
	if (mkdir(partial, 0700) && errno != EEXIST) { fmt_msg(r, "%s", _("無法在備份位置建立資料夾")); free(sn); return BK_EXIT_FAIL; }
	RStat tot; memset(&tot, 0, sizeof tot);
	int worst = BK_EXIT_OK;
	long base_files = 0; unsigned long long base_bytes = 0;
	for (int i = 0; i < p->nsrc; i++) {
		if (!usable[i]) continue;
		char *av[80]; int n = 0, nl_i = 0;
		(void)nl_i;
		add_arg(av, &n, "rsync"); add_arg(av, &n, "-aH"); add_arg(av, &n, "--delete"); add_arg(av, &n, "--sparse");
		add_arg(av, &n, "--info=name1,progress2,stats2"); add_arg(av, &n, "--no-inc-recursive");
		if (usex) { add_arg(av, &n, "-A"); add_arg(av, &n, "-X"); }
		char tmp[BK_PATH + 64];
		if (base) { snprintf(tmp, sizeof tmp, "--link-dest=%s/%s/%s", root, base->name, labels[i]); add_arg(av, &n, tmp); }
		if (p->maxsize_mb) { snprintf(tmp, sizeof tmp, "--max-size=%ldM", p->maxsize_mb); add_arg(av, &n, tmp); }
		if (p->kind == BK_KIND_SSH && p->bwlimit_kb) { snprintf(tmp, sizeof tmp, "--bwlimit=%d", p->bwlimit_kb); add_arg(av, &n, tmp); }
		for (int e = 0; e < p->nexcl; e++) { snprintf(tmp, sizeof tmp, "--exclude=%s", p->excl[e]); add_arg(av, &n, tmp); }
		add_arg(av, &n, "--");
		snprintf(tmp, sizeof tmp, "%s/", p->src[i]); add_arg(av, &n, tmp);
		snprintf(tmp, sizeof tmp, "%s/%s/", partial, labels[i]); add_arg(av, &n, tmp);
		av[n] = NULL;
		RStat st2; memset(&st2, 0, sizeof st2);
		ProgCtx pc = { p->id, 0, base_files, base_bytes, total_files, total_src };
		int rc = run_rsync(av, errf, &st2, &pc, o->cancel, p->lowprio);
		for (int k = 0; k < n; k++) free(av[k]);
		if (rc == -1) { fmt_msg(r, "%s", _("備份被中斷，已清掉未完成的部分；原有的備份沒有動")); bk_rmtree_safe(root, strrchr(partial, '/') + 1, NULL, 0); free(sn); return BK_EXIT_FAIL; }
		scan_err(errf, &st2);
		r->rsync_rc = rc;
		int m = bk_rsync_exit_map(rc, st2.nperm, st2.nother);
		if (m == BK_EXIT_FAIL) {
			fmt_msg(r, _("備份失敗（rsync 結束碼 %d）：%s"), rc, st2.nfirst ? st2.first[0] : "");
			bk_rmtree_safe(root, strrchr(partial, '/') + 1, NULL, 0);
			free(sn);
			return BK_EXIT_FAIL;
		}
		if (m == BK_EXIT_WARN) worst = BK_EXIT_WARN;
		tot.reg += st2.reg; tot.total += st2.total; tot.xfer += st2.xfer; tot.nperm += st2.nperm; tot.vanished += st2.vanished;
		for (int k = 0; k < st2.nfirst && r->nwarn < 8; k++) bk_cpy(r->warn[r->nwarn++], 320, st2.first[k]);
		base_files += st2.reg; base_bytes += st2.total;
	}
	r->files = tot.reg; r->bytes = tot.total; r->xfer = tot.xfer; r->skipped += tot.nperm + tot.vanished;
	r->end = bk_now();
	if (r->end < r->start) r->end = r->start;
	r->status = worst;
	bk_cpy(r->snap, sizeof r->snap, name);
	char mk[BK_PATH + 96];
	snprintf(mk, sizeof mk, "%s/.pomelo-backup", partial);
	BkResult rr = *r;
	if (marker_write(mk, p, &rr, (const char (*)[64])labels, p->nsrc)) { fmt_msg(r, "%s", _("無法寫入快照標記檔")); bk_rmtree_safe(root, strrchr(partial, '/') + 1, NULL, 0); free(sn); return BK_EXIT_FAIL; }
	/* 寫到磁碟之後才改名：改名那一刻之前，上一份快照都完好無缺 */
	{ int dfd = open(partial, O_RDONLY | O_DIRECTORY); if (dfd >= 0) { fsync(dfd); close(dfd); } }
	char fin[BK_PATH + 64];
	snprintf(fin, sizeof fin, "%s/%s", root, name);
	if (rename(partial, fin)) { fmt_msg(r, "%s", _("無法完成快照（改名失敗）")); bk_rmtree_safe(root, strrchr(partial, '/') + 1, NULL, 0); free(sn); return BK_EXIT_FAIL; }
	char lt[BK_PATH + 64], ln[BK_PATH + 64];
	snprintf(lt, sizeof lt, "%s/.latest.tmp", root); snprintf(ln, sizeof ln, "%s/latest", root);
	unlink(lt);
	if (symlink(name, lt) == 0) rename(lt, ln);
	free(sn);
	return worst;
}

/* ---------------------------------------------------------------- 封存模式（tar ＋ zstd／gzip ＋ 選用 gpg 對稱加密） */
static pid_t spawn(char *const *argv, int in, int out, int errfd, int extra3, int low)
{
	pid_t pid = fork();
	if (pid) return pid;
	if (low) lowprio();
	if (in >= 0) dup2(in, 0);
	if (out >= 0) dup2(out, 1);
	if (errfd >= 0) dup2(errfd, 2);
	if (extra3 >= 0 && extra3 != 3) dup2(extra3, 3);
	for (int fd = 4; fd < 256; fd++) close(fd);
	setenv("LC_ALL", "C", 1);
	execvp(argv[0], argv);
	_exit(127);
}
static int run_archive(const BkPlan *p, const BkRunOpt *o, BkResult *r, const char *root, const BkDest *dst)
{
	char name[48], tmpd[BK_PATH], errf[BK_PATH + 96];
	time_t t0 = r->start;
	const char *ext = p->compress ? ".tar.gz" : ".tar.zst";
	for (int k = 0;; k++) {
		bk_snap_name(t0 + k, name, sizeof name);
		char a[BK_PATH + 80], b[BK_PATH + 80];
		snprintf(a, sizeof a, "%s/%s.meta", root, name); snprintf(b, sizeof b, "%s/%s.partial", root, name);
		if (access(a, F_OK) && access(b, F_OK)) break;
	}
	if (p->compress ? !have_cmd("gzip") : !have_cmd("zstd")) { fmt_msg(r, _("找不到壓縮程式 %s，請先安裝"), p->compress ? "gzip" : "zstd"); return BK_EXIT_FAIL; }
	if (!have_cmd("tar")) { fmt_msg(r, "%s", _("找不到 tar，請先安裝")); return BK_EXIT_FAIL; }
	const char *pass = o->passphrase ? o->passphrase : bk_passphrase;
	if (p->encrypt && (!have_cmd("gpg") || !pass || !*pass)) { fmt_msg(r, "%s", _("加密備份需要 gpg 與你輸入的密碼")); return BK_EXIT_FAIL; }
	unsigned long long est = 0;
	for (int i = 0; i < p->nsrc; i++) { int comp; est += bk_dir_estimate(p->src[i], p, o->cancel, 120000, &comp); }
	unsigned long long margin = dst->total / 20 > (1ULL << 30) ? dst->total / 20 : (1ULL << 30);
	if (dst->total && margin > dst->total / 4) margin = dst->total / 4;
	if (dst->avail < est + margin) {
		char a[32], b[32]; bk_fmt_bytes(est, a, sizeof a); bk_fmt_bytes(dst->avail, b, sizeof b);
		fmt_msg(r, _("備份位置的空間不夠：這次大約要 %s（外加安全餘量），只剩 %s。已停止，沒有動到原有的備份"), a, b);
		return BK_EXIT_FAIL;
	}
	if (o->dry) { snprintf(r->msg, sizeof r->msg, "%s", _("預估完成")); r->bytes = est; r->xfer = est; return BK_EXIT_OK; }
	bk_cachedir(tmpd, sizeof tmpd);
	snprintf(errf, sizeof errf, "%s/tar-err-%s.txt", tmpd, p->id);
	char part[BK_PATH + 96], fin[BK_PATH + 96], meta[BK_PATH + 96];
	snprintf(part, sizeof part, "%s/%s.partial", root, name);
	snprintf(fin, sizeof fin, "%s/%s%s%s", root, name, ext, p->encrypt ? ".gpg" : "");
	snprintf(meta, sizeof meta, "%s/%s.meta", root, name);
	int outfd = open(part, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
	if (outfd < 0) { fmt_msg(r, "%s", _("無法在備份位置建立檔案")); return BK_EXIT_FAIL; }
	int errfd = open(errf, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	int p1[2], p2[2], pp[2] = { -1, -1 };
	if (pipe(p1) || pipe(p2)) { close(outfd); unlink(part); return BK_EXIT_FAIL; }
	/* 每個來源各跑一次 tar（-C 來源 .）：成員名稱是相對路徑，排除規則只比來源之內的路徑（不會被來源上層的資料夾名稱誤傷）；
	 * 成員名稱用 --transform 加上來源路徑當前綴，還原時就知道原本在哪裡。串起來的 tar 讀取時用 -i（--ignore-zeros） */
	char *zargv_z[] = { "zstd", "-q", "-T1", "-c", NULL }, *zargv_g[] = { "gzip", "-c", NULL };
	char *gpg[] = { "gpg", "--batch", "--yes", "--quiet", "--pinentry-mode", "loopback", "--passphrase-fd", "3", "--symmetric", "--cipher-algo", "AES256", "--no-symkey-cache", "-o", "-", NULL };
	int devnull = open("/dev/null", O_RDONLY);
	pid_t ptar = fork();
	if (ptar == 0) {                                          /* feeder：依序跑每個來源的 tar，結束碼取最大的 */
		int worst_rc = 0;
		for (int i = 0; i < p->nsrc; i++) {
			char *av[BK_MAXEXC + 16]; int k = 0;
			char tf[BK_PATH * 2 + 16], lab[BK_PATH * 2], *q = lab;
			for (const char *c = p->src[i] + 1; *c && q < lab + sizeof lab - 4; c++) { if (*c == '\\' || *c == '&' || *c == ',') *q++ = '\\'; *q++ = *c; }
			*q = 0;
			snprintf(tf, sizeof tf, "--transform=s,^\\./,%s/,", lab);
			av[k++] = "tar"; av[k++] = "-C"; av[k++] = (char *)p->src[i]; av[k++] = "-cf"; av[k++] = "-"; av[k++] = "--sparse"; av[k++] = "--ignore-failed-read"; av[k++] = tf;
			char ex[BK_MAXEXC][BK_EXCLEN + 16];
			for (int e2 = 0; e2 < p->nexcl && k < BK_MAXEXC + 10; e2++) { snprintf(ex[e2], sizeof ex[e2], "--exclude=%s", p->excl[e2]); av[k++] = ex[e2]; }
			av[k++] = "--"; av[k++] = "."; av[k] = NULL;
			pid_t c = spawn(av, devnull, p1[1], errfd, -1, p->lowprio);
			int ws = 0; waitpid(c, &ws, 0);
			int rc = WIFEXITED(ws) ? WEXITSTATUS(ws) : 99;
			if (rc > worst_rc) worst_rc = rc;
		}
		_exit(worst_rc);
	}
	close(p1[1]);
	pid_t pcomp = spawn(p->compress ? zargv_g : zargv_z, p1[0], p->encrypt ? p2[1] : outfd, errfd, -1, p->lowprio);
	close(p1[0]); close(p2[1]);
	pid_t pgpg = 0;
	if (p->encrypt) {
		if (pipe(pp)) { kill(ptar, SIGKILL); kill(pcomp, SIGKILL); unlink(part); return BK_EXIT_FAIL; }
		pgpg = spawn(gpg, p2[0], outfd, errfd, pp[0], p->lowprio);
		close(pp[0]);
		size_t pl = strlen(pass);
		if (write(pp[1], pass, pl) < 0) {}
		close(pp[1]);                                     /* 密碼只經過這條管線，不寫入任何檔案、不放在指令列 */
	}
	close(p2[0]); close(devnull);
	g_child = ptar;
	int st_t = 0, st_c = 0, st_g = 0, done_t = 0, done_c = 0, done_g = !pgpg;
	long lastw = 0;
	while (!(done_t && done_c && done_g)) {
		if ((o->cancel && *o->cancel) || g_cancel) { kill(ptar, SIGTERM); kill(pcomp, SIGTERM); if (pgpg) kill(pgpg, SIGTERM); }
		if (!done_t && waitpid(ptar, &st_t, WNOHANG) > 0) done_t = 1;
		if (!done_c && waitpid(pcomp, &st_c, WNOHANG) > 0) done_c = 1;
		if (!done_g && waitpid(pgpg, &st_g, WNOHANG) > 0) done_g = 1;
		long now = (long)time(NULL);
		if (now != lastw) { lastw = now; struct stat st; if (!fstat(outfd, &st)) progress_write(p->id, "run", 0, 0, (unsigned long long)st.st_size, 0, 0, name); }
		usleep(100000);
	}
	g_child = 0;
	close(outfd); if (errfd >= 0) close(errfd);
	RStat es; memset(&es, 0, sizeof es);
	scan_err(errf, &es);
	int tarrc = WIFEXITED(st_t) ? WEXITSTATUS(st_t) : 99, crc = WIFEXITED(st_c) ? WEXITSTATUS(st_c) : 99, grc = pgpg ? (WIFEXITED(st_g) ? WEXITSTATUS(st_g) : 99) : 0;
	if ((o->cancel && *o->cancel) || g_cancel) { unlink(part); fmt_msg(r, "%s", _("備份被中斷，已清掉未完成的部分；原有的備份沒有動")); return BK_EXIT_FAIL; }
	if (tarrc > 1 || crc || grc) { unlink(part); r->rsync_rc = tarrc; fmt_msg(r, _("封存失敗（tar %d、壓縮 %d、加密 %d）：%s"), tarrc, crc, grc, es.nfirst ? es.first[0] : ""); return BK_EXIT_FAIL; }
	struct stat st;
	if (stat(part, &st) || st.st_size == 0) { unlink(part); fmt_msg(r, "%s", _("封存檔是空的")); return BK_EXIT_FAIL; }
	{ int fd = open(part, O_RDONLY); if (fd >= 0) { fsync(fd); close(fd); } }
	if (rename(part, fin)) { unlink(part); fmt_msg(r, "%s", _("無法完成封存檔（改名失敗）")); return BK_EXIT_FAIL; }
	r->bytes = (unsigned long long)est; r->xfer = (unsigned long long)st.st_size; r->skipped += es.nperm;
	for (int k = 0; k < es.nfirst && r->nwarn < 8; k++) bk_cpy(r->warn[r->nwarn++], 320, es.first[k]);
	r->end = bk_now(); if (r->end < r->start) r->end = r->start;
	r->status = (tarrc == 1 || es.nperm) ? BK_EXIT_WARN : BK_EXIT_OK;
	bk_cpy(r->snap, sizeof r->snap, name);
	char labels[BK_MAXSRC][64];
	for (int i = 0; i < p->nsrc; i++) snprintf(labels[i], 64, "%s", p->src[i] + 1);
	BkResult rr = *r;
	if (marker_write(meta, p, &rr, (const char (*)[64])labels, p->nsrc)) { unlink(fin); fmt_msg(r, "%s", _("無法寫入標記檔")); return BK_EXIT_FAIL; }
	return r->status;
}

/* ---------------------------------------------------------------- 保留策略與刪除 */
int bk_delete_snapshot(const BkPlan *p, const char *name, char *err, size_t en)
{
	char root[BK_PATH], e2[200];
	if (!err) { err = e2; en = sizeof e2; }
	if (bk_plan_root(p, root, sizeof root)) { snprintf(err, en, "%s", _("不支援這種備份位置")); return -1; }
	time_t t;
	if (bk_snap_name_parse(name, &t) || strlen(name) != 17) { snprintf(err, en, "%s", _("名稱不是備份快照")); return -1; }
	char mk[BK_PATH + 64];
	snprintf(mk, sizeof mk, "%s/.pomelo-plan", root);
	struct stat st;
	if (lstat(mk, &st) || !S_ISREG(st.st_mode)) { snprintf(err, en, "%s", _("這個資料夾不是 Pomelo 備份建立的（沒有標記檔），不會刪除")); return -1; }
	char meta[BK_PATH + 64];
	snprintf(meta, sizeof meta, "%s/%s.meta", root, name);
	if (!lstat(meta, &st) && S_ISREG(st.st_mode)) {              /* 封存檔 */
		const char *ex[] = { ".tar.zst", ".tar.gz", ".tar.zst.gpg", ".tar.gz.gpg" };
		for (int i = 0; i < 4; i++) { char a[BK_PATH + 96]; snprintf(a, sizeof a, "%s/%s%s", root, name, ex[i]); if (!lstat(a, &st) && S_ISREG(st.st_mode)) unlink(a); }
		return unlink(meta) ? (snprintf(err, en, "%s", _("無法刪除")), -1) : 0;
	}
	if (bk_rmtree_safe(root, name, err, en)) return -1;
	/* 更新 latest */
	BkSnap *sn; int n = bk_snap_list(p, &sn);
	char lt[BK_PATH + 64], tmp[BK_PATH + 64];
	snprintf(lt, sizeof lt, "%s/latest", root); snprintf(tmp, sizeof tmp, "%s/.latest.tmp", root);
	for (int i = 0; i < n; i++) if (sn[i].ok && !sn[i].archive) { unlink(tmp); if (symlink(sn[i].name, tmp) == 0) rename(tmp, lt); n = -1; break; }
	if (n >= 0) unlink(lt);
	free(sn);
	return 0;
}
int bk_prune(const BkPlan *p, int dry, char *report, size_t rn)
{
	BkSnap *sn;
	int n = bk_snap_list(p, &sn), cnt = 0;
	if (report) report[0] = 0;
	time_t *ts = malloc(sizeof(time_t) * (size_t)(n ? n : 1));
	int *idx = malloc(sizeof(int) * (size_t)(n ? n : 1)), *keep = malloc(sizeof(int) * (size_t)(n ? n : 1)), m = 0;
	for (int i = 0; i < n; i++) if (sn[i].ok) { ts[m] = sn[i].t; idx[m++] = i; }      /* 沒有標記的不是我們確定的快照：不處理 */
	BkKeep k = { p->keep_h, p->keep_d, p->keep_w, p->keep_m };
	if (!k.keep_h && !k.keep_d && !k.keep_w && !k.keep_m) { free(ts); free(idx); free(keep); free(sn); return 0; }   /* 全部是 0＝不自動刪 */
	bk_retain(ts, m, bk_now(), &k, keep);
	for (int j = 0; j < m; j++) {
		if (keep[j]) continue;
		const BkSnap *s = &sn[idx[j]];
		if (report && strlen(report) + 40 < rn) { strcat(report, s->name); strcat(report, "\n"); }
		if (!dry) { char er[200]; if (bk_delete_snapshot(p, s->name, er, sizeof er) == 0) cnt++; }
		else cnt++;
	}
	free(ts); free(idx); free(keep); free(sn);
	return cnt;
}

/* ---------------------------------------------------------------- 完整的一次備份 */
static void cleanup_stale(const char *root)
{
	DIR *D = opendir(root);
	if (!D) return;
	struct dirent *e;
	while ((e = readdir(D))) {
		size_t l = strlen(e->d_name);
		if (l < 18 || bk_snap_name_parse(e->d_name, NULL)) continue;
		if (!strcmp(e->d_name + 17, ".partial") || !strcmp(e->d_name + 17, ".deleting")) {
			char f[BK_PATH + 64]; struct stat st;
			snprintf(f, sizeof f, "%s/%s", root, e->d_name);
			if (lstat(f, &st)) continue;
			if (S_ISREG(st.st_mode)) unlink(f);                 /* 封存模式的 .partial 是檔案 */
			else bk_rmtree_safe(root, e->d_name, NULL, 0);
		}
	}
	closedir(D);
}
static void finish(const BkPlan *p, BkResult *r, int code, const BkRunOpt *o)
{
	r->status = code;
	if (!r->end) r->end = bk_now();
	if (!o->dry) {
		bk_log_append(p->id, r, "run");
		char key[80], title[200], body[700];
		if (code == BK_EXIT_FAIL && p->notify != BK_NOTE_NEVER) {
			snprintf(key, sizeof key, "fail-%s", p->id); snprintf(title, sizeof title, _("備份失敗：%s"), p->name);
			snprintf(body, sizeof body, "%s", r->msg);
			bk_notify(key, title, body, "backup");
		} else if (code == BK_EXIT_WARN && p->notify == BK_NOTE_ALWAYS) {
			snprintf(key, sizeof key, "warn-%s", p->id); snprintf(title, sizeof title, _("備份完成，但有些檔案沒有備份：%s"), p->name);
			snprintf(body, sizeof body, _("略過了 %d 個檔案。"), r->skipped);
			bk_notify(key, title, body, "backup");
		} else if (code == BK_EXIT_OK && p->notify == BK_NOTE_ALWAYS) {
			snprintf(key, sizeof key, "ok-%s", p->id); snprintf(title, sizeof title, _("備份完成：%s"), p->name);
			snprintf(body, sizeof body, "%s", r->msg);
			bk_notify(key, title, body, "backup");
		}
	}
}
int bk_run(const BkPlan *p, const BkRunOpt *o, BkResult *r)
{
	memset(r, 0, sizeof *r);
	r->start = bk_now();
	g_cancel = 0;
	char err[300], why[300];
	if (bk_plan_validate(p, err, sizeof err)) { fmt_msg(r, "%s", err); finish(p, r, BK_EXIT_FAIL, o); return BK_EXIT_FAIL; }
	int lk = bk_lock(p->id);
	if (lk < 0) { fmt_msg(r, "%s", _("這個計畫已經有備份正在進行")); return BK_EXIT_BUSY; }   /* 不寫紀錄：正在跑的那次會寫 */
	#define DONE(code) do { int c_ = (code); bk_unlock(lk); finish(p, r, c_, o); { char d_[BK_PATH], f_[BK_PATH + 80]; bk_cachedir(d_, sizeof d_); snprintf(f_, sizeof f_, "%s/progress-%s.json", d_, p->id); unlink(f_); } return c_; } while (0)
	if (p->onlyac && !bk_on_ac()) { fmt_msg(r, "%s", _("現在用電池，依設定略過這次備份")); r->end = bk_now(); bk_unlock(lk); if (!o->dry) bk_log_append(p->id, r, "skip"); return BK_EXIT_OK; }
	if (!bk_dest_available(p, why, sizeof why)) { fmt_msg(r, "%s", why); DONE(BK_EXIT_UNAVAIL); }
	if (bk_check_overlap(p, err, sizeof err)) { fmt_msg(r, "%s", err); DONE(BK_EXIT_FAIL); }
	if (p->kind == BK_KIND_SSH) { fmt_msg(r, "%s", _("SSH 備份位置目前還不支援，請先把遠端位置掛載（例如 SMB、NFS、sshfs）再選它")); DONE(BK_EXIT_FAIL); }
	if (!have_cmd("rsync") && p->mode == BK_MODE_SNAP) { fmt_msg(r, "%s", _("找不到 rsync，請先安裝（備份快照要用它）")); DONE(BK_EXIT_FAIL); }
	if (p->lowprio) lowprio();
	char root[BK_PATH], mk[BK_PATH + 64];
	bk_plan_root(p, root, sizeof root);
	if (!bk_is_dir(p->dest) && bk_mkdir_p(p->dest, 0700)) { fmt_msg(r, "%s", _("無法建立備份資料夾")); DONE(BK_EXIT_FAIL); }
	char base[BK_PATH + 32];
	snprintf(base, sizeof base, "%s/pomelo-backup", p->dest);
	mkdir(base, 0700);
	snprintf(mk, sizeof mk, "%s/.pomelo-plan", root);
	if (!bk_is_dir(root)) {
		if (mkdir(root, 0700)) { fmt_msg(r, "%s", _("無法在備份位置建立資料夾（沒有寫入權限？）")); DONE(BK_EXIT_FAIL); }
	} else if (access(mk, F_OK)) {
		DIR *D = opendir(root); int has = 0; struct dirent *e;
		while (D && (e = readdir(D))) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) has = 1;
		if (D) closedir(D);
		if (has) { fmt_msg(r, "%s", _("備份位置裡已經有一個不是這個計畫建立的同名資料夾，為了不混在一起，已停止")); DONE(BK_EXIT_FAIL); }
	}
	if (access(mk, F_OK)) {
		char c[200]; int k = snprintf(c, sizeof c, "pomelo-backup-plan=1\nplan=%s\ncreated=%ld\n", p->id, (long)bk_now());
		if (bk_write_atomic(mk, c, (size_t)k, 0644)) { fmt_msg(r, "%s", _("無法寫入備份位置（沒有寫入權限？）")); DONE(BK_EXIT_FAIL); }
	}
	BkDest dst;
	bk_dest_probe(root, p, &dst);
	if (!dst.writable) { fmt_msg(r, "%s", _("備份位置不能寫入")); DONE(BK_EXIT_FAIL); }
	if (p->mode == BK_MODE_SNAP && !dst.hardlink) { fmt_msg(r, "%s", _("這個備份位置的檔案系統不支援硬連結（例如 FAT／exFAT），請改用「封存模式」")); DONE(BK_EXIT_FAIL); }
	{ BkDest h; char hd[BK_PATH]; bk_cachedir(hd, sizeof hd); bk_mkdir_p(hd, 0700); bk_dest_probe(hd, NULL, &h); if (h.avail < (64ULL << 20)) { fmt_msg(r, "%s", _("系統磁碟的剩餘空間太少（不到 64 MB），已停止備份")); DONE(BK_EXIT_FAIL); } }
	cleanup_stale(root);
	int code = p->mode == BK_MODE_ARCHIVE ? run_archive(p, o, r, root, &dst) : run_snapshot(p, o, r, root, &dst);
	if (o->dry) { bk_unlock(lk); return code; }
	if (code == BK_EXIT_OK || code == BK_EXIT_WARN) {
		progress_write(p->id, "verify", r->files, r->files, r->bytes, 0, 0, "");
		if (p->verify) {
			BkVerify v;
			if (bk_verify(p, r->snap, 0, &v) == 0 && (v.mismatch || v.missing)) {
				snprintf(r->warn[r->nwarn < 8 ? r->nwarn++ : 7], 320, _("快速驗證發現 %d 個檔案與來源不同、%d 個遺失"), v.mismatch, v.missing);
				if (code == BK_EXIT_OK) code = BK_EXIT_WARN;
			}
		}
		progress_write(p->id, "prune", r->files, r->files, r->bytes, 0, 0, "");
		char rep[2000]; int np = bk_prune(p, 0, rep, sizeof rep);
		char a[32]; bk_fmt_bytes(r->xfer, a, sizeof a);
		if (code == BK_EXIT_OK && p->mode == BK_MODE_ARCHIVE) snprintf(r->msg, sizeof r->msg, _("備份完成：封存檔大小 %s"), a);
		else if (code == BK_EXIT_OK) snprintf(r->msg, sizeof r->msg, _("備份完成：%ld 個檔案，這次新增 %s"), r->files, a);
		else snprintf(r->msg, sizeof r->msg, _("備份完成，但有 %d 個檔案沒有備份（沒有權限或備份時消失）"), r->skipped);
		if (np) { size_t l = strlen(r->msg); snprintf(r->msg + l, sizeof r->msg - l, _("；依保留策略清掉 %d 份舊快照"), np); }
	}
	DONE(code);
	#undef DONE
}
