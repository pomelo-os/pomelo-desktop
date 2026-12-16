/* SPDX-License-Identifier: GPL-3.0-or-later */
/* intr-integrity.c — 系統檔案完整性：用套件管理員記錄的雜湊，驗證 /usr/bin、/usr/sbin、/bin、/sbin、函式庫與 /boot 的檔案有沒有被換掉
 *
 * Debian／Ubuntu：自己讀 /var/lib/dpkg/info 裡每個套件的 .md5sums 逐檔計算 MD5 比對（不需要 debsums；有 debsums 的人結果會一致）。
 * Fedora／Rocky：呼叫 rpm -V（只驗證摘要與大小；設定檔、文件、ghost 另外處理）。
 * 預設只驗證「重點二進位」（系統執行檔與幾個關鍵函式庫：libc、PAM、OpenSSH、OpenSSL），--deep 才全掃。
 * 重 I/O：背景行程降到 nice 19／ionice idle，可取消，有進度；結果快取（檔案的修改時間與大小沒變就不重算——
 * 攻擊者可以偽造修改時間，所以 --deep 或 --no-cache 會強制重算）。
 *
 * 限制（誠實）：套件的雜湊本身存在這台機器上，攻擊者若同時改了 md5sums／rpm 資料庫就驗不出來；
 * 被改過的核心也可以讓讀檔看起來一切正常。所以「驗證通過」不等於「沒被改過」。 */
#include "intr.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>

void intr_prog(const ICtx *c, double frac)
{
	if (!c->o->progress) return;
	if (frac < 0) frac = 0;
	if (frac > 1) frac = 1;
	*c->o->progress = c->prog_lo + (int)((c->prog_hi - c->prog_lo) * frac);
}

static const char *const crown[] = { "ps", "ls", "netstat", "ss", "top", "lsof", "find", "ifconfig", "ip", "login", "sshd", "ssh", "sudo", "su", "passwd", "cron", "crond", "syslogd", "rsyslogd", "md5sum", "sha256sum",
	"kill", "killall", "pstree", "w", "who", "last", "lastlog", "dmesg", "lsmod", "modinfo", "insmod", "rmmod", "modprobe", "systemctl", "bash", "sh", "dash", "chmod", "chown", "cat", "cp", "mv", "rm", "grep", "sed", "awk", "gawk",
	"mount", "umount", "id", "env", "stat", "dpkg", "apt", "apt-get", "rpm", "dnf", "yum", "curl", "wget", "tar", "gzip", "journalctl", "pam_unix.so", "libc.so.6", "unix_chkpwd", "visudo", "sftp-server", "scp", "sshd-session", "chsh", "chfn", "newgrp", "gpasswd", "pkexec" };
static int is_crown(const char *path)
{
	const char *b = intr_base(path);
	for (size_t i = 0; i < LEN(crown); i++) if (!strcmp(b, crown[i]) || !strncmp(b, "libc-", 5) || !strncmp(b, "libc.so", 7) || !strncmp(b, "pam_unix", 8)) return 1;
	return 0;
}

static int in_key_dir(const char *rel, int deep)
{
	/* rel 不含開頭的 / */
	static const char *core[] = { "usr/bin/", "usr/sbin/", "bin/", "sbin/", "usr/lib/openssh/", "usr/libexec/openssh/", "usr/libexec/" };
	for (size_t i = 0; i < LEN(core); i++) if (!strncmp(rel, core[i], strlen(core[i]))) return 1;
	static const char *keylib[] = { "lib/*/libc.so*", "usr/lib/*/libc.so*", "lib64/libc.so*", "usr/lib64/libc.so*", "lib/*/libc-*", "lib/*/ld-linux*", "usr/lib/*/ld-linux*", "lib64/ld-linux*", "usr/lib64/ld-linux*", "usr/lib/ld-linux*",
		"*/security/pam_*.so", "lib/*/libpam.so*", "usr/lib/*/libpam.so*", "usr/lib64/libpam.so*", "lib64/libpam.so*", "usr/lib/*/libcrypto.so*", "lib/*/libcrypto.so*", "usr/lib64/libcrypto.so*", "usr/lib/*/libssl.so*", "usr/lib64/libssl.so*",
		"lib/*/libnss_*", "usr/lib/*/libnss_*", "usr/lib64/libnss_*", "lib/*/libselinux.so*", "usr/lib/systemd/systemd", "lib/systemd/systemd", "usr/lib/systemd/systemd-*", "boot/vmlinuz*", "boot/initrd*", "boot/initramfs*" };
	for (size_t i = 0; i < LEN(keylib); i++) if (!fnmatch(keylib[i], rel, 0)) return 1;
	if (deep) {
		static const char *deepd[] = { "usr/lib/", "usr/lib64/", "lib/", "lib64/", "boot/", "usr/libexec/" };
		for (size_t i = 0; i < LEN(deepd); i++) if (!strncmp(rel, deepd[i], strlen(deepd[i]))) return 1;
	}
	return 0;
}

/* ---- 快取 ---- */
typedef struct { char *path; long long mtime, size; char md5[33]; } CEnt;
typedef struct { CEnt *v; int n, cap; } Cache;
static void cache_load(Cache *c, const char *name)
{
	const char *d = dr_dir();
	char p[700];
	if (!d) return;
	snprintf(p, sizeof p, "%s/%s", d, name);
	char *t = intr_slurp_max(p, 64u << 20, NULL);
	if (!t) return;
	for (char *l = t; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		char path[INTR_PATH], md5[40];
		long long mt, sz;
		char *tab = strchr(l, '\t');
		if (tab) {
			*tab = 0;
			snprintf(path, sizeof path, "%s", l);
			if (sscanf(tab + 1, "%lld %lld %32s", &mt, &sz, md5) == 3) {
				if (c->n == c->cap) { c->cap = c->cap ? c->cap * 2 : 1024; c->v = realloc(c->v, (size_t)c->cap * sizeof *c->v); }
				CEnt *e = &c->v[c->n++];
				e->path = strdup(path); e->mtime = mt; e->size = sz; snprintf(e->md5, sizeof e->md5, "%s", md5);
			}
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
}
static int cmp_cent(const void *a, const void *b) { return strcmp(((const CEnt *)a)->path, ((const CEnt *)b)->path); }
static const CEnt *cache_find(const Cache *c, const char *path)
{
	CEnt k = { .path = (char *)path };
	return c->n ? bsearch(&k, c->v, (size_t)c->n, sizeof *c->v, cmp_cent) : NULL;
}
static void cache_free(Cache *c) { for (int i = 0; i < c->n; i++) free(c->v[i].path); free(c->v); memset(c, 0, sizeof *c); }

/* ---- Debian／Ubuntu ---- */
typedef struct { char *path; char md5[33]; } DEnt;

static int cmp_dent(const void *a, const void *b) { return strcmp(((const DEnt *)a)->path, ((const DEnt *)b)->path); }

static int is_elf(const char *path);
static void report_mismatch(ICtx *c, const char *path, const char *why, int *nrep, int nmis, int missing)
{
	if (*nrep >= 12) return;
	char full0[INTR_PATH];
	intr_R(full0, sizeof full0, path);
	/* 變成連結、而且連到 snap 或 alternatives 的（例如 Ubuntu 的 firefox 換成 snap）是套件系統自己的做法，不是被換掉 */
	if (!missing) {
		char tgt[INTR_PATH];
		ssize_t tl = readlink(full0, tgt, sizeof tgt - 1);
		if (tl > 0) { tgt[tl] = 0; if (!strncmp(tgt, "/snap/", 6) || !strncmp(tgt, "/etc/alternatives/", 18) || !strncmp(tgt, "/usr/bin/snap", 13)) return; }
	}
	(*nrep)++;
	int cr = is_crown(path);
	int elf = !missing && is_elf(full0);
	/* 程式（ELF）或關鍵檔案被換掉：高（關鍵嚴重）；只是腳本被改過：中（腳本常被使用者自己改） */
	IFind *f = intr_add(c->out, missing ? "intr.integ.missing" : "intr.integ.modified", IC_INTEG, missing ? DR_SEV_LOW : (cr ? DR_SEV_CRIT : (elf ? DR_SEV_HIGH : DR_SEV_MED)), missing ? 30 : (cr ? 90 : (elf ? 85 : 55)));
	if (missing) intr_set_title(f, _("套件檔案不見了：%s"), path);
	else intr_set_title(f, cr ? _("系統關鍵檔案內容跟套件記錄的不一樣：%s") : _("系統檔案內容跟套件記錄的不一樣：%s"), path);
	snprintf(f->why, sizeof f->why, "%s", missing ? _("套件裝了這個檔案，現在卻不在；可能是被移除，也可能被人刪掉。") : _("套件管理員記得每個檔案原本的內容。系統程式或函式庫被換成別的內容，是木馬與 rootkit 最典型的植入方式（例如換掉 ps、ls、sshd 來隱藏自己）。"));
	snprintf(f->evidence, sizeof f->evidence, "%s%s", path, why[0] ? "\n" : "");
	if (why[0]) { size_t l = strlen(f->evidence); snprintf(f->evidence + l, sizeof f->evidence - l, "%s", why); }
	snprintf(f->advice, sizeof f->advice, "%s", missing ? _("如果你沒有移除過這個軟體，重新安裝那個套件即可；同時留意有沒有其他異常。") : _("不要在這台機器上直接重新安裝覆蓋：先保存證據（建立證據包）。確認不是你自己改過（例如手動修補、換過函式庫）。確定是被換掉時，請依「被攻擊時的處置」處理。"));
	snprintf(f->fp, sizeof f->fp, "%s", _("你自己手動修補、用 dpkg-divert／替代檔取代、或套件更新到一半中斷，都會讓雜湊不符。"));
	intr_set_subject(f, path, 1);
	char full[INTR_PATH];
	f->when = missing ? 0 : intr_mtime(intr_R(full, sizeof full, path));
	(void)nmis;
}

static void integrity_dpkg(ICtx *c)
{
	char dir[INTR_PATH], p[INTR_PATH + 300];
	intr_R(dir, sizeof dir, "/var/lib/dpkg/info");
	DIR *d = opendir(dir);
	if (!d) return;
	/* 轉向（diversion）的檔案不比對 */
	char *div = intr_slurp_max(intr_R(p, sizeof p, "/var/lib/dpkg/diversions"), 4u << 20, NULL);
	int deep = c->o->deep;
	DEnt *ents = NULL;
	int ne = 0, cap = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (!intr_ends(e->d_name, ".md5sums")) continue;
		snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
		char *t = intr_slurp_max(p, 16u << 20, NULL);
		if (!t) continue;
		for (char *l = t; *l; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			if (strlen(l) > 34 && l[32] == ' ' && l[33] == ' ' && in_key_dir(l + 34, deep)) {
				char full[INTR_PATH];
				snprintf(full, sizeof full, "/%s", l + 34);
				int diverted = 0;
				if (div) { char nd[INTR_PATH + 2]; snprintf(nd, sizeof nd, "\n%s\n", full); diverted = strstr(div, nd) != NULL || !strncmp(div, nd + 1, strlen(full) + 1); }
				if (!diverted) {
					if (ne == cap) { cap = cap ? cap * 2 : 4096; ents = realloc(ents, (size_t)cap * sizeof *ents); }
					ents[ne].path = strdup(full);
					memcpy(ents[ne].md5, l, 32); ents[ne].md5[32] = 0;
					ne++;
				}
			}
			if (!nl) break;
			l = nl + 1;
		}
		free(t);
	}
	closedir(d);
	free(div);
	qsort(ents, (size_t)ne, sizeof *ents, cmp_dent);
	Cache cache = { 0 }, ncache = { 0 };
	if (!c->o->no_cache && !deep) cache_load(&cache, "intr-integ-cache.tsv");
	if (cache.n) qsort(cache.v, (size_t)cache.n, sizeof *cache.v, cmp_cent);
	int nmis = 0, nrep = 0, nunread = 0, ncached = 0, nmissing = 0;
	long long bytes = 0;
	for (int i = 0; i < ne; i++) {
		if (i % 64 == 0) {
			intr_prog(c, (double)i / (ne ? ne : 1));
			if (c->o->cancel && *c->o->cancel) break;
		}
		if (i && !strcmp(ents[i].path, ents[i - 1].path)) continue;
		char full[INTR_PATH];
		struct stat st;
		intr_R(full, sizeof full, ents[i].path);
		if (lstat(full, &st)) { if (errno == ENOENT) { nmissing++; if (!getenv("POMELO_INTR_NOMISSING")) report_mismatch(c, ents[i].path, "", &nrep, nmis, 1); } continue; }
		c->nfiles++;
		if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
			/* 套件裡是一般檔案，現在變成連結或別的類型：可疑（usr-merge 的 /bin 是目錄連結，不影響最後一層） */
			nmis++;
			report_mismatch(c, ents[i].path, _("原本是一般檔案，現在不是（可能被換成連結）"), &nrep, nmis, 0);
			continue;
		}
		const CEnt *ce = !c->o->no_cache && !deep ? cache_find(&cache, ents[i].path) : NULL;
		char hx[33];
		if (ce && ce->mtime == st.st_mtime && ce->size == st.st_size && !strcmp(ce->md5, ents[i].md5)) { ncached++; snprintf(hx, sizeof hx, "%s", ce->md5); }
		else {
			int r = intr_file_md5(full, hx, c->o->cancel, &bytes);
			if (r == -2) break;
			if (r != 0) { nunread++; continue; }
		}
		if (strcmp(hx, ents[i].md5)) {
			nmis++;
			char why[160];
			snprintf(why, sizeof why, _("預期 MD5 %.8s…，實際 %.8s…"), ents[i].md5, hx);
			report_mismatch(c, ents[i].path, why, &nrep, nmis, 0);
		} else {
			if (ncache.n == ncache.cap) { ncache.cap = ncache.cap ? ncache.cap * 2 : 1024; ncache.v = realloc(ncache.v, (size_t)ncache.cap * sizeof *ncache.v); }
			CEnt *ne2 = &ncache.v[ncache.n++];
			ne2->path = strdup(ents[i].path); ne2->mtime = st.st_mtime; ne2->size = st.st_size; snprintf(ne2->md5, sizeof ne2->md5, "%s", hx);
		}
	}
	c->mbhashed += (int)(bytes >> 20);
	if (nmis > nrep) {
		IFind *f = intr_add(c->out, "intr.integ.more", IC_INTEG, DR_SEV_HIGH, 85);
		intr_set_title(f, _("另外還有 %d 個檔案的內容跟套件記錄不一樣（上面只列前 %d 個）"), nmis - nrep, nrep);
		snprintf(f->why, sizeof f->why, "%s", _("大量系統檔案內容不符，常見於套件庫損壞、磁碟錯誤，或系統被大範圍修改。"));
		snprintf(f->advice, sizeof f->advice, "%s", _("用 pomelo-doctor --intrusion --json 看完整清單；也可以重新安裝受影響的套件（保存證據後）。"));
		intr_set_subject(f, "integ-more", 0);
	}
	if (nunread) { c->skipped++; snprintf(c->skip_why, sizeof c->skip_why, _("有 %d 個系統檔案沒有權限讀取，沒有驗證"), nunread); }
	/* 儲存快取（只寫主機醫生自己的資料夾） */
	if (!c->o->no_cache && !c->o->no_baseline_write && ncache.n && dr_dir() && !(c->o->cancel && *c->o->cancel)) {
		char cp[700], tmp[720];
		snprintf(cp, sizeof cp, "%s/intr-integ-cache.tsv", dr_dir());
		snprintf(tmp, sizeof tmp, "%s.tmp.%d", cp, (int)getpid());
		FILE *f = fopen(tmp, "w");
		if (f) {
			for (int i = 0; i < ncache.n; i++) fprintf(f, "%s\t%lld %lld %s\n", ncache.v[i].path, ncache.v[i].mtime, ncache.v[i].size, ncache.v[i].md5);
			fclose(f);
			if (rename(tmp, cp)) unlink(tmp);
		}
	}
	/* 統計資訊（INFO） */
	{
		IFind *f = intr_add(c->out, "intr.integ.summary", IC_INTEG, DR_SEV_INFO, 100);
		intr_set_title(f, _("驗證了 %d 個系統檔案（%d 個用快取、讀了 %lld MB），%d 個不符"), ne, ncached, bytes >> 20, nmis);
		snprintf(f->why, sizeof f->why, "%s", _("用 dpkg 記錄的 MD5 比對系統執行檔與關鍵函式庫。注意：記錄本身也在這台機器上，攻擊者若同時改了記錄就驗不出來。"));
		snprintf(f->evidence, sizeof f->evidence, "%s：%s", _("範圍"), deep ? _("完整（執行檔、函式庫、/boot）") : _("重點二進位（系統執行檔與關鍵函式庫）；加 --deep 驗證全部"));
		intr_set_subject(f, "integ-summary", 0);
	}
	for (int i = 0; i < ne; i++) free(ents[i].path);
	free(ents);
	cache_free(&cache); cache_free(&ncache);
	(void)nmissing;
}

/* ---- Fedora／Rocky ---- */
static const char *const rpm_keypkgs[] = { "bash", "coreutils", "util-linux", "util-linux-core", "procps-ng", "net-tools", "iproute", "openssh", "openssh-server", "openssh-clients", "sudo", "shadow-utils", "passwd", "pam", "glibc", "systemd", "cronie", "findutils", "kmod", "openssl-libs", "lsof", "psmisc", "audit", "grep", "sed", "gawk", "rpm", "dnf", "curl", "tar", "gzip", "login", "shadow-utils", "libselinux" };

static void integrity_rpm(ICtx *c)
{
	int deep = c->o->deep;
	const char *av[64];
	int ac = 0;
	av[ac++] = "rpm"; av[ac++] = "-V";
	av[ac++] = "--nodeps"; av[ac++] = "--noscripts"; av[ac++] = "--nolinkto"; av[ac++] = "--nouser"; av[ac++] = "--nogroup"; av[ac++] = "--nomode"; av[ac++] = "--nomtime"; av[ac++] = "--nocaps";
	if (deep) av[ac++] = "-a";
	else {
		/* 只驗證重點套件（已安裝的才加；rpm -q 先過濾） */
		const char *qa[48];
		int qc = 0;
		qa[qc++] = "rpm"; qa[qc++] = "-q"; qa[qc++] = "--qf"; qa[qc++] = "%{NAME}\\n";
		for (size_t i = 0; i < LEN(rpm_keypkgs) && qc < 46; i++) qa[qc++] = rpm_keypkgs[i];
		qa[qc] = NULL;
		char *inst = intr_run(qa, 30000, c->o->cancel, 1);
		static char pk[48][48];
		int np = 0;
		for (char *l = inst; l && *l && np < 40; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			if (*l && !strstr(l, "not installed") && !strchr(l, ' ')) { snprintf(pk[np], sizeof pk[0], "%s", l); av[ac++] = pk[np]; np++; }
			if (!nl) break;
			l = nl + 1;
		}
		free(inst);
		if (!np) return;
	}
	av[ac] = NULL;
	intr_prog(c, 0.05);
	char *o = intr_run(av, deep ? 1800000 : 300000, c->o->cancel, 1);
	if (!o) {
		if (!(c->o->cancel && *c->o->cancel)) { c->skipped++; snprintf(c->skip_why, sizeof c->skip_why, "%s", _("rpm -V 沒有在時限內完成或無法執行，沒有驗證系統檔案")); }
		return;
	}
	int nmis = 0, nrep = 0, ncfg = 0;
	char cfg[400] = "";
	for (char *l = o; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		/* 「S.5....T.  c /etc/foo」或「missing     /usr/…」或「missing   c /etc/…」 */
		char flags[16] = "", attr = ' ', path[INTR_PATH] = "";
		int miss = !strncmp(l, "missing", 7);
		const char *rest;
		if (miss) { rest = l + 7; while (*rest == ' ') rest++; if (rest[0] && rest[1] == ' ' && strchr("cdglr", rest[0])) { attr = rest[0]; rest += 2; } snprintf(path, sizeof path, "%s", rest); }
		else if (strlen(l) > 12) { snprintf(flags, sizeof flags, "%.9s", l); rest = l + 9; while (*rest == ' ') rest++; if (rest[0] && rest[1] == ' ' && strchr("cdglr", rest[0])) { attr = rest[0]; rest += 2; } snprintf(path, sizeof path, "%s", rest); }
		if (path[0] == '/') {
			if (miss) {
				if (attr == ' ' && in_key_dir(path + 1, deep)) { nmis++; report_mismatch(c, path, "", &nrep, nmis, 1); }
			} else if (attr == 'c') {
				if (strchr(flags, '5')) { ncfg++; if (strlen(cfg) < sizeof cfg - 120) snprintf(cfg + strlen(cfg), sizeof cfg - strlen(cfg), "%s%s", cfg[0] ? "\n" : "", path); }
			} else if (attr == ' ' && (flags[2] == '5' || flags[0] == 'S') && in_key_dir(path + 1, deep)) {
				nmis++;
				char why[160];
				snprintf(why, sizeof why, "rpm -V：%s", flags);
				report_mismatch(c, path, why, &nrep, nmis, 0);
			}
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(o);
	intr_prog(c, 0.9);
	if (nmis > nrep) {
		IFind *f = intr_add(c->out, "intr.integ.more", IC_INTEG, DR_SEV_HIGH, 85);
		intr_set_title(f, _("另外還有 %d 個檔案的內容跟套件記錄不一樣（上面只列前 %d 個）"), nmis - nrep, nrep);
		snprintf(f->why, sizeof f->why, "%s", _("大量系統檔案內容不符，常見於套件庫損壞、磁碟錯誤，或系統被大範圍修改。"));
		snprintf(f->advice, sizeof f->advice, "%s", _("用 pomelo-doctor --intrusion --json 看完整清單；保存證據後再重新安裝受影響的套件。"));
		intr_set_subject(f, "integ-more", 0);
	}
	if (ncfg) {
		IFind *f = intr_add(c->out, "intr.integ.config", IC_INTEG, DR_SEV_INFO, 90);
		intr_set_title(f, _("%d 個設定檔跟套件原本的內容不同（設定檔本來就會被使用者修改）"), ncfg);
		snprintf(f->why, sizeof f->why, "%s", _("設定檔（/etc 底下）被你或管理員改過是正常的，這裡只列出來讓你看有沒有不認得的。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", cfg);
		snprintf(f->advice, sizeof f->advice, "%s", _("不認得的設定檔改動，用 rpm -V 套件名 與 diff 看一下。"));
		intr_set_subject(f, "config-changed", 0);
	}
	IFind *f = intr_add(c->out, "intr.integ.summary", IC_INTEG, DR_SEV_INFO, 100);
	intr_set_title(f, _("用 rpm -V 驗證了系統檔案，%d 個執行檔或函式庫不符"), nmis);
	snprintf(f->why, sizeof f->why, "%s", _("用 rpm 資料庫記錄的摘要比對。注意：資料庫本身也在這台機器上，攻擊者若同時改了資料庫就驗不出來。"));
	snprintf(f->evidence, sizeof f->evidence, "%s：%s", _("範圍"), deep ? _("全部套件（-a）") : _("重點套件（bash、coreutils、openssh、sudo、pam、glibc、systemd…）；加 --deep 驗證全部"));
	intr_set_subject(f, "integ-summary", 0);
}

/* ---- 不屬於任何套件的執行檔 ---- */
static int is_elf(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) return 0;
	unsigned char m[4];
	ssize_t r = read(fd, m, 4);
	close(fd);
	return r == 4 && m[0] == 0x7f && m[1] == 'E' && m[2] == 'L' && m[3] == 'F';
}

static void unowned_exec(ICtx *c)
{
	if (!c->pkg || !intr_pkg_kind(c->pkg)) return;
	static const char *dirs[] = { "/usr/bin", "/usr/sbin", "/bin", "/sbin" };
	char (*names)[INTR_PATH] = NULL;
	int n = 0, cap = 0;
	for (size_t i = 0; i < LEN(dirs); i++) {
		char full[INTR_PATH];
		struct stat ds;
		intr_R(full, sizeof full, dirs[i]);
		if (lstat(full, &ds) || S_ISLNK(ds.st_mode)) continue;   /* /bin 是連結到 /usr/bin：不重複看 */
		DIR *d = opendir(full);
		struct dirent *e;
		while (d && (e = readdir(d))) {
			if (e->d_name[0] == '.') continue;
			char fp[INTR_PATH + 300];
			struct stat st;
			snprintf(fp, sizeof fp, "%s/%s", full, e->d_name);
			if (lstat(fp, &st) || !S_ISREG(st.st_mode) || !(st.st_mode & 0111)) continue;
			if (n == cap) { cap = cap ? cap * 2 : 512; names = realloc(names, (size_t)cap * sizeof *names); }
			snprintf(names[n++], INTR_PATH, "%s/%s", dirs[i], e->d_name);
		}
		if (d) closedir(d);
	}
	if (intr_pkg_kind(c->pkg) == 2) {
		const char **pp = malloc((size_t)(n ? n : 1) * sizeof *pp);
		for (int i = 0; i < n; i++) pp[i] = names[i];
		intr_pkg_prefetch(c->pkg, pp, n);
		free(pp);
	}
	char list[560] = "";
	int nel = 0, nscr = 0;
	for (int i = 0; i < n; i++) {
		if (c->o->cancel && *c->o->cancel) break;
		if (intr_pkg_owned(c->pkg, names[i]) != 0) continue;
		{   /* 映像檔與套件系統自己放的墊片腳本（不屬於套件，但是正常的） */
			static const char *ok[] = { "policy-rc.d", "initctl", "man", "pebble", "start", "stop", "restart", "reload", "status", "invoke-rc.d" };
			int benign = 0;
			for (size_t q = 0; q < LEN(ok); q++) if (!strcmp(intr_base(names[i]), ok[q])) benign = 1;
			if (benign) continue;
		}
		char full[INTR_PATH];
		intr_R(full, sizeof full, names[i]);
		int elf = is_elf(full);
		if (elf) nel++; else nscr++;
		if (strlen(list) < sizeof list - 120) snprintf(list + strlen(list), sizeof list - strlen(list), "%s%s%s", list[0] ? "\n" : "", names[i], elf ? "" : _("（腳本）"));
	}
	free(names);
	if (nel + nscr) {
		IFind *f = intr_add(c->out, "intr.integ.unowned", IC_INTEG, nel ? DR_SEV_MED : DR_SEV_LOW, nel ? 45 : 25);
		intr_set_title(f, _("系統執行檔目錄裡有 %d 個不屬於任何套件的檔案（%d 個是程式、%d 個是腳本）"), nel + nscr, nel, nscr);
		snprintf(f->why, sizeof f->why, "%s", _("/usr/bin 這類目錄的檔案該由套件管理員安裝。不屬於任何套件的執行檔，可能是你手動安裝的軟體，也可能是被放進去的木馬。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", list);
		snprintf(f->advice, sizeof f->advice, "%s", _("看一下有沒有不認得的名字；自己手動安裝的軟體標為正常即可。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("手動安裝的軟體（.run 安裝檔、直接複製的工具）與某些廠商的安裝腳本會把執行檔放進 /usr/bin。"));
		intr_set_subject(f, list, 0);
	}
}

void intr_check_integrity(ICtx *c)
{
	int k = intr_pkg_kind(c->pkg);
	if (k == 1) integrity_dpkg(c);
	else if (k == 2) integrity_rpm(c);
	else { c->skipped++; snprintf(c->skip_why, sizeof c->skip_why, "%s", _("找不到套件管理員（dpkg 或 rpm），無法驗證系統檔案")); return; }
	if (c->o->cancel && *c->o->cancel) return;
	unowned_exec(c);
}
