/* SPDX-License-Identifier: GPL-3.0-or-later */
/* restore.c — 驗證、瀏覽快照、還原
 *
 * 還原的原則：預設不覆蓋任何現有檔案。遇到同名檔案時由呼叫者選：
 *   保留現有（預設）／用備份覆蓋（現有的先搬到「還原前備份」資料夾，不是直接蓋掉）／兩者都留（備份版加上時間後綴）
 * 每個檔案先寫到暫存檔再改名，寫到一半失敗不會留下壞檔，也不會動到現有的檔案。 */
#include "bk.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utime.h>

static int snapdir_of(const BkPlan *p, const char *snap, char *out, size_t n)
{
	char root[BK_PATH];
	time_t t;
	if (bk_plan_root(p, root, sizeof root) || strlen(snap) != 17 || bk_snap_name_parse(snap, &t)) return -1;
	snprintf(out, n, "%s/%s", root, snap);
	return 0;
}
static int load_snap(const BkPlan *p, const char *snap, BkSnap *s, char *sd, size_t sdn)
{
	char root[BK_PATH], f[BK_PATH + 64];
	memset(s, 0, sizeof *s);
	if (snapdir_of(p, snap, sd, sdn)) return -1;
	bk_plan_root(p, root, sizeof root);
	snprintf(f, sizeof f, "%s/%s.meta", root, snap);
	if (bk_snap_read_marker(f, s) == 0) {
		s->archive = 1; bk_cpy(s->name, sizeof s->name, snap);
		const char *ex[] = { ".tar.zst", ".tar.gz", ".tar.zst.gpg", ".tar.gz.gpg" };
		for (int i = 0; i < 4; i++) { char a[BK_PATH + 96]; snprintf(a, sizeof a, "%s/%s%s", root, snap, ex[i]); if (!access(a, F_OK)) { snprintf(s->file, sizeof s->file, "%s%s", snap, ex[i]); break; } }
		return s->file[0] ? 0 : -1;
	}
	snprintf(f, sizeof f, "%s/.pomelo-backup", sd);
	if (bk_snap_read_marker(f, s)) return -1;
	bk_cpy(s->name, sizeof s->name, snap);
	return 0;
}
static const char *lab(const BkSnap *s, int i) { return s->archive ? s->orig[i] + 1 : s->label[i]; }   /* 封存檔的標籤＝來源路徑去掉開頭的 / */
static int rel_ok(const char *rel)
{
	if (rel[0] == '/') return 0;
	const char *p = rel;
	while (*p) {
		const char *e = p; while (*e && *e != '/') e++;
		if (e - p == 2 && p[0] == '.' && p[1] == '.') return 0;
		for (const char *q = p; q < e; q++) if ((unsigned char)*q < 0x20) return 0;
		p = *e ? e + 1 : e;
	}
	return 1;
}
int bk_snap_abs_to_rel(const BkSnap *s, const char *abs, char *rel, size_t n)
{
	size_t best = 0; int bi = -1;
	for (int i = 0; i < s->nsrc; i++) {
		size_t l = strlen(s->orig[i]);
		if (!strncmp(abs, s->orig[i], l) && (abs[l] == 0 || abs[l] == '/') && l >= best) { best = l; bi = i; }
	}
	if (bi < 0) return -1;
	const char *rest = abs + best;
	while (*rest == '/') rest++;
	if (*rest) snprintf(rel, n, "%s/%s", lab(s, bi), rest); else snprintf(rel, n, "%s", lab(s, bi));
	return 0;
}

/* ---------------------------------------------------------------- 瀏覽 */
static int cmp_ent(const void *a, const void *b) { const BkEntry *x = a, *y = b; if (x->isdir != y->isdir) return y->isdir - x->isdir; return strcasecmp(x->name, y->name); }
int bk_snap_readdir(const BkPlan *p, const char *snap, const char *rel, BkEntry **out, int *n)
{
	BkSnap s; char sd[BK_PATH];
	*out = NULL; *n = 0;
	if (load_snap(p, snap, &s, sd, sizeof sd) || s.archive || !rel_ok(rel)) return -1;
	if (!rel[0]) {
		BkEntry *v = calloc((size_t)(s.nsrc ? s.nsrc : 1), sizeof *v);
		for (int i = 0; i < s.nsrc; i++) { bk_cpy(v[i].name, sizeof v[i].name, s.label[i]); v[i].isdir = 1; }
		*out = v; *n = s.nsrc;
		return 0;
	}
	char d[BK_PATH * 2], real[PATH_MAX], rsd[PATH_MAX];
	snprintf(d, sizeof d, "%s/%s", sd, rel);
	if (!realpath(d, real) || !realpath(sd, rsd)) return -1;
	size_t l = strlen(rsd);
	if (strncmp(real, rsd, l) || (real[l] && real[l] != '/')) return -1;         /* 符號連結跳出快照：不給看 */
	DIR *D = opendir(real);
	if (!D) return -1;
	BkEntry *v = NULL; int cnt = 0, cap = 0;
	struct dirent *e;
	while ((e = readdir(D))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
		if (cnt >= 300000) break;
		struct stat st;
		if (fstatat(dirfd(D), e->d_name, &st, AT_SYMLINK_NOFOLLOW)) continue;
		if (cnt == cap) { cap = cap ? cap * 2 : 256; v = realloc(v, (size_t)cap * sizeof *v); }
		BkEntry *x = &v[cnt++];
		memset(x, 0, sizeof *x);
		bk_cpy(x->name, sizeof x->name, e->d_name);
		x->isdir = S_ISDIR(st.st_mode); x->islink = S_ISLNK(st.st_mode); x->size = (unsigned long long)st.st_size; x->mtime = st.st_mtime;
	}
	closedir(D);
	if (cnt) qsort(v, (size_t)cnt, sizeof *v, cmp_ent);
	*out = v; *n = cnt;
	return 0;
}
int bk_snap_find(const BkPlan *p, const char *abs, char vers[][48], BkEntry *ents, int max)
{
	BkSnap *sn; int n = bk_snap_list(p, &sn), k = 0;
	char root[BK_PATH];
	bk_plan_root(p, root, sizeof root);
	for (int i = 0; i < n && k < max; i++) {
		if (!sn[i].ok || sn[i].archive) continue;
		char rel[BK_PATH], f[BK_PATH * 2 + 40];
		if (bk_snap_abs_to_rel(&sn[i], abs, rel, sizeof rel) || !rel_ok(rel)) continue;
		snprintf(f, sizeof f, "%s/%s/%s", root, sn[i].name, rel);
		struct stat st;
		if (lstat(f, &st)) continue;
		bk_cpy(vers[k], 48, sn[i].name);
		memset(&ents[k], 0, sizeof ents[k]);
		const char *b = strrchr(abs, '/'); bk_cpy(ents[k].name, sizeof ents[k].name, b ? b + 1 : abs);
		ents[k].isdir = S_ISDIR(st.st_mode); ents[k].size = (unsigned long long)st.st_size; ents[k].mtime = st.st_mtime;
		k++;
	}
	free(sn);
	return k;
}

/* ---------------------------------------------------------------- 驗證 */
typedef struct { char path[BK_PATH]; } Samp;
static void walk_count(const char *dir, long *files, Samp *samp, int ns, long *seen, const char *rel)
{
	DIR *D = opendir(dir);
	if (!D) return;
	struct dirent *e;
	while ((e = readdir(D))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
		struct stat st;
		if (fstatat(dirfd(D), e->d_name, &st, AT_SYMLINK_NOFOLLOW)) continue;
		char f[BK_PATH * 2], r2[BK_PATH * 2];
		snprintf(f, sizeof f, "%s/%s", dir, e->d_name);
		snprintf(r2, sizeof r2, "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
		if (S_ISDIR(st.st_mode)) walk_count(f, files, samp, ns, seen, r2);
		else if (S_ISREG(st.st_mode)) {
			(*files)++;
			long k = (*seen)++;                                       /* 水塘抽樣 */
			if (k < ns) bk_cpy(samp[k].path, BK_PATH, r2);
			else { long j = random() % (k + 1); if (j < ns) bk_cpy(samp[j].path, BK_PATH, r2); }
		}
	}
	closedir(D);
}
static int verify_archive(const BkPlan *p, const BkSnap *s, BkVerify *v)
{
	char root[BK_PATH], f[BK_PATH + 96];
	bk_plan_root(p, root, sizeof root);
	snprintf(f, sizeof f, "%s/%s", root, s->file);
	size_t l = strlen(f);
	if (l > 4 && !strcmp(f + l - 4, ".gpg")) { snprintf(v->msg, sizeof v->msg, "%s", _("加密的封存檔需要密碼才能檢查內容（只確認檔案存在）")); v->checked = 1; return 0; }
	const char *a[] = { p->compress ? "gzip" : "zstd", "-t", "-q", f, NULL };
	int rc = bk_run_quiet(a);
	v->checked = 1;
	if (rc) { v->mismatch = 1; snprintf(v->msg, sizeof v->msg, "%s", _("封存檔損壞，無法解壓縮")); }
	else snprintf(v->msg, sizeof v->msg, "%s", _("封存檔完整"));
	return 0;
}
int bk_verify(const BkPlan *p, const char *snap, int full, BkVerify *v)
{
	BkSnap s; char sd[BK_PATH];
	memset(v, 0, sizeof *v);
	if (load_snap(p, snap, &s, sd, sizeof sd)) { snprintf(v->msg, sizeof v->msg, "%s", _("找不到這份快照")); return -1; }
	if (s.archive) return verify_archive(p, &s, v);
	/* 快速：檔案數與抽樣 SHA-256（來源在備份之後變動過的略過） */
	long files = 0;
	Samp *samp = calloc(24, sizeof *samp);
	srandom((unsigned)time(NULL) ^ (unsigned)getpid());
	for (int i = 0; i < s.nsrc; i++) {
		char d[BK_PATH * 2];
		snprintf(d, sizeof d, "%s/%s", sd, s.label[i]);
		Samp tmp[24]; memset(tmp, 0, sizeof tmp);
		long f2 = 0, seen2 = 0;
		walk_count(d, &f2, tmp, 24, &seen2, "");
		files += f2;
		for (int k = 0; k < 24 && k < f2; k++) {
			if (!tmp[k].path[0]) continue;
			char sn[BK_PATH * 2], so[BK_PATH * 2], h1[65], h2[65];
			snprintf(sn, sizeof sn, "%s/%s", d, tmp[k].path);
			snprintf(so, sizeof so, "%s/%s", s.orig[i], tmp[k].path);
			struct stat a, b;
			if (lstat(sn, &a) || lstat(so, &b) || !S_ISREG(b.st_mode) || a.st_size != b.st_size || b.st_mtime > s.start) { v->skipped++; continue; }
			bk_sha256_file(sn, h1); bk_sha256_file(so, h2);
			v->checked++;
			if (!h1[0] || !h2[0] || strcmp(h1, h2)) { v->mismatch++; if (v->nfirst < 8) bk_cpy(v->first[v->nfirst++], BK_PATH, so); }
		}
	}
	free(samp);
	if (!full) {
		long expect = s.files;
		if (files + s.skipped < expect) { v->missing = (int)(expect - s.skipped - files); if (v->missing < 0) v->missing = 0; }
		snprintf(v->msg, sizeof v->msg, v->mismatch || v->missing ? _("驗證發現問題：%d 個抽樣檔案與來源不同、少了 %d 個檔案") : _("快速驗證通過：檔案數相符，抽樣 %d 個檔案內容一致"), v->mismatch || v->missing ? v->mismatch : v->checked, v->missing);
		return 0;
	}
	/* 完整：rsync --checksum 乾跑，比較「來源」與「快照」 */
	v->checked = 0; v->mismatch = 0; v->missing = 0; v->nfirst = 0;
	for (int i = 0; i < s.nsrc; i++) {
		char *av[64]; int n = 0;
		char tmp[BK_PATH * 2];
		av[n++] = "rsync"; av[n++] = "-rlptn"; av[n++] = "--checksum"; av[n++] = "--out-format=%i %n"; av[n++] = "--no-inc-recursive";
		char exc[BK_MAXEXC][BK_EXCLEN + 16];
		for (int e = 0; e < p->nexcl && n < 56; e++) { snprintf(exc[e], sizeof exc[e], "--exclude=%s", p->excl[e]); av[n++] = exc[e]; }
		av[n++] = "--";
		snprintf(tmp, sizeof tmp, "%s/", s.orig[i]); char src[BK_PATH * 2]; bk_cpy(src, sizeof src, tmp); av[n++] = src;
		char dst[BK_PATH * 2]; snprintf(dst, sizeof dst, "%s/%s/", sd, s.label[i]); av[n++] = dst;
		av[n] = NULL;
		int rc = 0;
		char *o = bk_capture((const char *const *)av, 3600, &rc);
		if (!o) continue;
		char *sv = NULL;
		for (char *l = strtok_r(o, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
			if (strlen(l) < 13 || l[0] != '>' || l[1] != 'f') { continue; }
			if (!strncmp(l + 2, "+++++++++", 9)) { v->missing++; continue; }
			if (l[2] == 'c' || l[3] == 's') { v->mismatch++; if (v->nfirst < 8) snprintf(v->first[v->nfirst++], BK_PATH, "%s/%s", s.orig[i], l + 12); }
		}
		free(o);
		v->checked += 1;
	}
	snprintf(v->msg, sizeof v->msg, v->mismatch || v->missing ? _("完整驗證：%d 個檔案內容與來源不同、%d 個來源檔案不在快照裡（可能是備份之後來源改過，也可能是快照損壞，請看清單）") : _("完整驗證通過：快照與目前的來源完全一致"), v->mismatch, v->missing);
	return 0;
}

/* ---------------------------------------------------------------- 還原 */
typedef struct { BkRestore *r; char prebackup[BK_PATH]; int pre_made; time_t now; char stamp[24]; } RCtx;

static int copy_data(int in, int out)
{
	char buf[1 << 16];
	for (;;) {
		ssize_t r = read(in, buf, sizeof buf);
		if (r < 0) { if (errno == EINTR) continue; return -1; }
		if (!r) return 0;
		for (ssize_t o = 0; o < r;) { ssize_t w = write(out, buf + o, (size_t)(r - o)); if (w < 0) { if (errno == EINTR) continue; return -1; } o += w; }
	}
}
static void note_err(RCtx *c, const char *what, const char *path)
{
	c->r->failed++;
	if (!c->r->first_err[0]) snprintf(c->r->first_err, sizeof c->r->first_err, "%s：%s（%s）", what, path, strerror(errno));
}
static int copy_file_atomic(RCtx *c, const char *src, const char *dst, const struct stat *st)
{
	char tmp[BK_PATH * 2 + 40];
	snprintf(tmp, sizeof tmp, "%s.pomelo-restore.tmp", dst);
	int in = open(src, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (in < 0) { note_err(c, _("無法讀取備份"), src); return -1; }
	unlink(tmp);
	int out = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (out < 0) { close(in); note_err(c, _("無法寫入"), dst); return -1; }
	if (copy_data(in, out) || fsync(out)) { close(in); close(out); unlink(tmp); note_err(c, _("寫入失敗"), dst); return -1; }
	close(in);
	fchmod(out, st->st_mode & 07777);
	struct timespec ts[2] = { st->st_atim, st->st_mtim };
	futimens(out, ts);
	if (geteuid() == 0) { if (fchown(out, st->st_uid, st->st_gid)) {} }
	close(out);
	if (rename(tmp, dst)) { unlink(tmp); note_err(c, _("無法完成"), dst); return -1; }
	return 0;
}
static int move_away(RCtx *c, const char *dst)
{
	/* 把現有的檔案搬到「還原前備份」資料夾，保留完整路徑結構 */
	if (!c->pre_made) {
		if (!c->prebackup[0]) snprintf(c->prebackup, sizeof c->prebackup, "%s/還原前備份/%s", bk_home(), c->stamp);
		if (bk_mkdir_p(c->prebackup, 0700)) { note_err(c, _("無法建立「還原前備份」資料夾"), c->prebackup); return -1; }
		c->pre_made = 1;
	}
	char to[BK_PATH * 3];
	snprintf(to, sizeof to, "%s%s", c->prebackup, dst);
	char dir[BK_PATH * 3];
	bk_cpy(dir, sizeof dir, to);
	char *sl = strrchr(dir, '/'); if (sl) *sl = 0;
	bk_mkdir_p(dir, 0700);
	if (rename(dst, to) == 0) return 0;
	if (errno != EXDEV) { note_err(c, _("無法把現有的檔案移到還原前備份"), dst); return -1; }
	struct stat st;
	if (lstat(dst, &st) || !S_ISREG(st.st_mode)) { note_err(c, _("無法把現有的檔案移到還原前備份"), dst); return -1; }
	if (copy_file_atomic(c, dst, to, &st)) return -1;
	return unlink(dst);
}
static void suffix_name(RCtx *c, const char *dst, char *out, size_t n)
{
	for (int i = 0; i < 100; i++) {
		if (i) snprintf(out, n, "%s.restored-%s-%d", dst, c->stamp, i); else snprintf(out, n, "%s.restored-%s", dst, c->stamp);
		struct stat st;
		if (lstat(out, &st)) return;
	}
}
static void restore_node(RCtx *c, const char *src, const char *dst, int depth)
{
	BkRestore *r = c->r;
	if (r->cancel && *r->cancel) return;
	if (depth > 100) return;
	struct stat ss, ds;
	if (lstat(src, &ss)) { note_err(c, _("無法讀取備份"), src); return; }
	int exists = lstat(dst, &ds) == 0;
	if (S_ISDIR(ss.st_mode)) {
		if (exists && !S_ISDIR(ds.st_mode)) {                               /* 同名但不是資料夾 */
			r->conflicts++;
			if (r->policy == BK_CF_SKIP) { r->skipped++; return; }
			if (r->policy == BK_CF_OVERWRITE) { if (!r->dry && move_away(c, dst)) return; exists = 0; }
			else { char d2[BK_PATH * 2 + 80]; suffix_name(c, dst, d2, sizeof d2); restore_node(c, src, d2, depth); return; }
		}
		r->dirs++;
		if (!exists && !r->dry) {
			if (bk_mkdir_p(dst, 0700) && !bk_is_dir(dst)) { note_err(c, _("無法建立資料夾"), dst); return; }
		}
		DIR *D = opendir(src);
		if (!D) { note_err(c, _("無法讀取備份"), src); return; }
		struct dirent *e;
		while ((e = readdir(D))) {
			if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
			char s2[BK_PATH * 2], d2[BK_PATH * 2];
			snprintf(s2, sizeof s2, "%s/%s", src, e->d_name); snprintf(d2, sizeof d2, "%s/%s", dst, e->d_name);
			restore_node(c, s2, d2, depth + 1);
			if (r->cancel && *r->cancel) break;
		}
		closedir(D);
		if (!exists && !r->dry) { chmod(dst, ss.st_mode & 07777); struct timespec ts[2] = { ss.st_atim, ss.st_mtim }; utimensat(AT_FDCWD, dst, ts, 0); }
		return;
	}
	if (!S_ISREG(ss.st_mode) && !S_ISLNK(ss.st_mode)) { r->skipped++; return; }   /* 裝置檔、管線等不還原 */
	char target[BK_PATH * 2 + 80];
	bk_cpy(target, sizeof target, dst);
	if (r->dry) { r->files++; r->bytes += S_ISREG(ss.st_mode) ? (unsigned long long)ss.st_size : 0; }     /* 預估：不管衝突怎麼處理，都算「會碰到」的檔案 */
	if (exists) {
		r->conflicts++;
		if (r->policy == BK_CF_SKIP) { r->skipped++; return; }
		if (r->policy == BK_CF_BOTH) suffix_name(c, dst, target, sizeof target);
		else if (!r->dry && move_away(c, dst)) return;
	}
	if (r->dry) return;
	r->files++;
	r->bytes += S_ISREG(ss.st_mode) ? (unsigned long long)ss.st_size : 0;
	{
		char dir[BK_PATH * 2 + 80]; bk_cpy(dir, sizeof dir, target);
		char *sl = strrchr(dir, '/'); if (sl && sl != dir) { *sl = 0; if (!bk_is_dir(dir)) bk_mkdir_p(dir, 0700); }
	}
	if (S_ISLNK(ss.st_mode)) {
		char lt[PATH_MAX]; ssize_t l = readlink(src, lt, sizeof lt - 1);
		if (l < 0) { note_err(c, _("無法讀取備份"), src); return; }
		lt[l] = 0;
		if (symlink(lt, target)) { note_err(c, _("無法建立符號連結"), target); return; }
		r->copied++;
		return;
	}
	if (copy_file_atomic(c, src, target, &ss) == 0) r->copied++;
}
static void closefrom_(int n) { for (int fd = n; fd < 256; fd++) close(fd); }
const char *bk_restore_tmp_prefix = ".pomelo-restore-";
int bk_restore(const BkPlan *p, const char *snap, const char *const *items, int nitems, const char *to, BkRestore *r)
{
	BkSnap s; char sd[BK_PATH], err[200];
	long cf = 0, dirs = 0, files = 0, copied = 0, skipped = 0, failed = 0; (void)cf; (void)dirs; (void)files; (void)copied; (void)skipped; (void)failed;
	int pol = r->policy, dry = r->dry; volatile int *cancel = r->cancel; char pre[BK_PATH]; bk_cpy(pre, sizeof pre, r->prebackup);
	memset(r, 0, sizeof *r);
	r->policy = pol; r->dry = dry; r->cancel = cancel; bk_cpy(r->prebackup, sizeof r->prebackup, pre);
	if (load_snap(p, snap, &s, sd, sizeof sd)) { snprintf(r->first_err, sizeof r->first_err, "%s", _("找不到這份快照")); return -1; }
	if (to && !bk_valid_path(to, err, sizeof err)) { snprintf(r->first_err, sizeof r->first_err, "%s", err); return -1; }
	RCtx c = { r, "", 0, bk_now(), "" };
	bk_cpy(c.prebackup, sizeof c.prebackup, r->prebackup);
	{ struct tm tm; localtime_r(&c.now, &tm); strftime(c.stamp, sizeof c.stamp, "%Y%m%d-%H%M%S", &tm); }
	char tmpdir[BK_PATH] = "";
	for (int i = 0; i < nitems; i++) {
		const char *it = items[i];
		if (!rel_ok(it) || !*it) { snprintf(r->first_err, sizeof r->first_err, _("路徑不合法：%s"), it); r->failed++; continue; }
		/* 對應到來源標籤 */
		int li = -1; size_t ll = 0;
		for (int k = 0; k < s.nsrc; k++) { size_t l = strlen(lab(&s, k)); if (!strncmp(it, lab(&s, k), l) && (it[l] == 0 || it[l] == '/') && l >= ll) { li = k; ll = l; } }
		if (li < 0) { snprintf(r->first_err, sizeof r->first_err, _("快照裡沒有這個項目：%s"), it); r->failed++; continue; }
		const char *sub = it + ll; while (*sub == '/') sub++;
		char dst[BK_PATH * 2];
		if (to) snprintf(dst, sizeof dst, "%s/%s", to, it);
		else if (*sub) snprintf(dst, sizeof dst, "%s/%s", s.orig[li], sub);
		else bk_cpy(dst, sizeof dst, s.orig[li]);
		if (!to && s.archive) snprintf(dst, sizeof dst, "/%s", it);
		char src[BK_PATH * 2];
		if (!s.archive) {
			snprintf(src, sizeof src, "%s/%s", sd, it);
			char real[PATH_MAX], rsd[PATH_MAX];
			if (!realpath(src, real) && lstat(src, &(struct stat){0})) { snprintf(r->first_err, sizeof r->first_err, _("快照裡沒有這個項目：%s"), it); r->failed++; continue; }
			struct stat ls; if (lstat(src, &ls) == 0 && !S_ISLNK(ls.st_mode)) { if (realpath(src, real) && realpath(sd, rsd)) { size_t l = strlen(rsd); if (strncmp(real, rsd, l) || (real[l] && real[l] != '/')) { snprintf(r->first_err, sizeof r->first_err, _("路徑跑出快照之外：%s"), it); r->failed++; continue; } } }
		} else {
			/* 封存檔：先把要的項目解到暫存資料夾，再用同一套規則還原 */
			if (!tmpdir[0]) {
				char base[BK_PATH]; bk_cachedir(base, sizeof base); bk_mkdir_p(base, 0700);
				snprintf(tmpdir, sizeof tmpdir, "%s/restore-XXXXXX", base);
				if (!mkdtemp(tmpdir)) { snprintf(r->first_err, sizeof r->first_err, "%s", _("無法建立暫存資料夾")); tmpdir[0] = 0; return -1; }
			}
			char root[BK_PATH], arc[BK_PATH + 96];
			bk_plan_root(p, root, sizeof root);
			snprintf(arc, sizeof arc, "%s/%s", root, s.file);
			int enc = strlen(arc) > 4 && !strcmp(arc + strlen(arc) - 4, ".gpg");
			int gz = strstr(arc, ".tar.gz") != NULL;
			if (enc && (!bk_passphrase || !*bk_passphrase)) { snprintf(r->first_err, sizeof r->first_err, "%s", _("這個封存檔有加密，需要密碼")); return -1; }
			int pa[2], pb[2], pp[2] = { -1, -1 };
			if (pipe(pa) || pipe(pb)) return -1;
			char member[BK_PATH]; bk_cpy(member, sizeof member, it);
			pid_t g = 0, d, t;
			int fin = open(arc, O_RDONLY | O_CLOEXEC);
			if (fin < 0) { snprintf(r->first_err, sizeof r->first_err, "%s", _("找不到封存檔")); return -1; }
			if (enc) {
				if (pipe(pp)) return -1;
				g = fork();
				if (!g) { dup2(fin, 0); dup2(pa[1], 1); dup2(pp[0], 3); closefrom_(4); int dn = open("/dev/null", O_WRONLY); dup2(dn, 2); execlp("gpg", "gpg", "--batch", "--quiet", "--pinentry-mode", "loopback", "--passphrase-fd", "3", "--decrypt", (char *)NULL); _exit(127); }
				close(pp[0]); if (write(pp[1], bk_passphrase, strlen(bk_passphrase)) < 0) {} close(pp[1]); close(fin); close(pa[1]);
				d = fork();
				if (!d) { dup2(pa[0], 0); dup2(pb[1], 1); closefrom_(3); if (gz) execlp("gzip", "gzip", "-dc", (char *)NULL); execlp("zstd", "zstd", "-dcq", (char *)NULL); _exit(127); }
				close(pa[0]);
			} else {
				d = fork();
				if (!d) { dup2(fin, 0); dup2(pb[1], 1); closefrom_(3); if (gz) execlp("gzip", "gzip", "-dc", (char *)NULL); execlp("zstd", "zstd", "-dcq", (char *)NULL); _exit(127); }
				close(fin); close(pa[0]); close(pa[1]);
			}
			close(pb[1]);
			t = fork();
			if (!t) { dup2(pb[0], 0); int dn = open("/dev/null", O_WRONLY); dup2(dn, 1); dup2(dn, 2); closefrom_(3); execlp("tar", "tar", "-i", "-xf", "-", "-C", tmpdir, "--no-same-owner", "--", member, (char *)NULL); _exit(127); }
			close(pb[0]);
			int st; waitpid(t, &st, 0); if (g) waitpid(g, NULL, 0); waitpid(d, NULL, 0);
			if (!WIFEXITED(st) || WEXITSTATUS(st) > 1) { snprintf(r->first_err, sizeof r->first_err, "%s", enc ? _("無法解開封存檔（密碼錯誤或檔案損壞）") : _("無法解開封存檔")); r->failed++; continue; }
			snprintf(src, sizeof src, "%s/%s", tmpdir, it);
		}
		restore_node(&c, src, dst, 0);
		if (cancel && *cancel) break;
	}
	if (tmpdir[0]) bk_rmtree_nofollow(tmpdir, 0);
	if (c.pre_made) bk_cpy(r->prebackup, sizeof r->prebackup, c.prebackup);
	return r->failed ? -1 : 0;
}
