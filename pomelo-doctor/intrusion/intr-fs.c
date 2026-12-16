/* SPDX-License-Identifier: GPL-3.0-or-later */
/* intr-fs.c — 檔案系統跡象：隱藏或混淆名稱的資料夾、近期被改的重要設定檔、新增的 setuid、可寫入的系統位置、/dev 裡的一般檔案、
 * 網頁目錄的可疑腳本（webshell 特徵字串；只標示「可疑」，不宣稱確定）
 *
 * 不讀 /etc/shadow 的內容（只看修改時間）；不輸出任何檔案內容，只輸出路徑與屬性。 */
#include "intr.h"
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <glob.h>

/* 名稱是不是「混淆」：只有點與空白、結尾空白、含控制字元、或「...」 */
static int obfuscated_name(const char *n)
{
	size_t l = strlen(n);
	if (!l) return 1;
	int alldots = 1, ctrl = 0;
	for (size_t i = 0; i < l; i++) {
		if (n[i] != '.' && n[i] != ' ') alldots = 0;
		if ((unsigned char)n[i] < 0x20 || n[i] == 0x7f) ctrl = 1;
	}
	if (!strcmp(n, ".") || !strcmp(n, "..")) return 0;
	if (alldots) return 1;
	if (ctrl) return 1;
	if (n[l - 1] == ' ' && n[0] == '.') return 1;   /* 「. 」「.. 」 */
	if (!strncmp(n, "...", 3)) return 1;
	return 0;
}

typedef struct { ICtx *c; char list[620]; int n; int obf; char obflist[400]; } HidScan;

static void hid_dir(ICtx *c, const char *disp, int maxdepth, HidScan *h, int depth)
{
	char full[INTR_PATH];
	intr_R(full, sizeof full, disp);
	DIR *d = opendir(full);
	struct dirent *e;
	if (!d) return;
	while ((e = readdir(d))) {
		const char *n = e->d_name;
		if (!strcmp(n, ".") || !strcmp(n, "..")) continue;
		if (c->o->cancel && *c->o->cancel) break;
		char child[INTR_PATH + 300], cdisp[INTR_PATH + 300];
		snprintf(child, sizeof child, "%s/%s", full, n);
		snprintf(cdisp, sizeof cdisp, "%s/%s", strcmp(disp, "/") ? disp : "", n);
		struct stat st;
		if (lstat(child, &st)) continue;
		c->nfiles++;
		if (obfuscated_name(n)) {
			h->obf++;
			if (strlen(h->obflist) < sizeof h->obflist - 200) {
				char shown[200];
				size_t k = 0;
				for (const char *q = cdisp; *q && k < sizeof shown - 8; q++) { if ((unsigned char)*q < 0x20) k += (size_t)snprintf(shown + k, sizeof shown - k, "\\x%02x", (unsigned char)*q); else shown[k++] = *q; }
				shown[k] = 0;
				snprintf(h->obflist + strlen(h->obflist), sizeof h->obflist - strlen(h->obflist), "%s「%s」", h->obflist[0] ? "\n" : "", shown);
			}
		} else if (n[0] == '.' && !intr_allowed_hidden(disp, n)) {
			/* 空的隱藏檔不算；有內容的資料夾，或可以執行的檔案才算 */
			int interesting = S_ISDIR(st.st_mode) || (S_ISREG(st.st_mode) && ((st.st_mode & 0111) || st.st_size > 4096));
			if (interesting) {
				h->n++;
				if (strlen(h->list) < sizeof h->list - 160) snprintf(h->list + strlen(h->list), sizeof h->list - strlen(h->list), "%s%s%s", h->list[0] ? "\n" : "", cdisp, S_ISDIR(st.st_mode) ? "/" : "");
			}
		}
		if (S_ISDIR(st.st_mode) && depth + 1 < maxdepth && !(n[0] == '.' && intr_allowed_hidden(disp, n))) hid_dir(c, cdisp, maxdepth, h, depth + 1);
	}
	closedir(d);
}

static void check_hidden(ICtx *c)
{
	HidScan tmp = { .c = c }, sys = { .c = c };
	hid_dir(c, "/tmp", 3, &tmp, 0);
	hid_dir(c, "/dev/shm", 3, &tmp, 0);
	hid_dir(c, "/var/tmp", 3, &tmp, 0);
	static const char *sysd[] = { "/usr", "/etc", "/bin", "/sbin", "/lib", "/lib64", "/boot", "/var/lib", "/usr/lib", "/usr/bin", "/usr/sbin", "/usr/local", "/opt" };
	for (size_t i = 0; i < LEN(sysd); i++) hid_dir(c, sysd[i], 1, &sys, 0);
	if (tmp.obf || sys.obf) {
		IFind *f = intr_add(c->out, "intr.fs.obfuscated", IC_FS, DR_SEV_HIGH, 75);
		intr_set_title(f, _("發現 %d 個用混淆名稱（只有點、空白或控制字元）的檔案或資料夾"), tmp.obf + sys.obf);
		snprintf(f->why, sizeof f->why, "%s", _("名稱像「. 」「.. 」「...」或帶控制字元，是為了讓人在檔案清單裡看漏、或以為是上一層資料夾；攻擊者常把工具藏在裡面。"));
		snprintf(f->evidence, sizeof f->evidence, "%s%s%s", tmp.obflist, tmp.obflist[0] && sys.obflist[0] ? "\n" : "", sys.obflist);
		snprintf(f->advice, sizeof f->advice, "%s", _("別直接刪除；先保存證據，再用 ls -la 與 ls -b 看裡面有什麼。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("極少數正常軟體會這樣命名；如果是你自己建立的才標為正常。"));
		intr_set_subject(f, f->evidence, 0);
	}
	if (sys.n) {
		IFind *f = intr_add(c->out, "intr.fs.hiddensys", IC_FS, DR_SEV_MED, 50);
		intr_set_title(f, _("系統目錄裡有 %d 個隱藏的資料夾或檔案"), sys.n);
		snprintf(f->why, sizeof f->why, "%s", _("/usr、/etc 這類系統目錄裡通常沒有以點開頭的資料夾；攻擊者有時把工具藏在這裡，因為很少人會去看。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", sys.list);
		snprintf(f->advice, sizeof f->advice, "%s", _("確認這些是軟體建立的；不認得請看裡面有什麼。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("etckeeper、dwz、build-id 等工具會建立隱藏資料夾（已排除常見的）；自己裝的軟體也可能。"));
		intr_set_subject(f, sys.list, 0);
	}
	if (tmp.n) {
		IFind *f = intr_add(c->out, "intr.fs.hiddentmp", IC_FS, DR_SEV_LOW, 35);
		intr_set_title(f, _("暫存資料夾裡有 %d 個隱藏的資料夾或可執行檔"), tmp.n);
		snprintf(f->why, sizeof f->why, "%s", _("惡意程式常把自己和工具藏在 /tmp、/dev/shm 的隱藏資料夾裡。許多合法的軟體也會，所以只是提示。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", tmp.list);
		snprintf(f->advice, sizeof f->advice, "%s", _("看看有沒有不認得的；暫存資料夾的內容重新開機會清掉（/dev/shm 與多數 /tmp）。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("瀏覽器、Electron 應用程式、IDE、容器工具都會在 /tmp 建隱藏資料夾。"));
		snprintf(f->dup_of, sizeof f->dup_of, "%s", "sec.tmpexec");
		intr_set_subject(f, "hidden-tmp", 0);
	}
}

/* ---------------------------------------------------------------- 近期被修改的重要檔案 */

static void check_recent(ICtx *c)
{
	static const char *files[] = { "/etc/passwd", "/etc/shadow", "/etc/group", "/etc/sudoers", "/etc/ssh/sshd_config", "/etc/hosts", "/etc/crontab", "/etc/ld.so.preload", "/etc/ld.so.conf", "/etc/profile", "/etc/pam.d/sshd", "/etc/pam.d/sudo", "/etc/pam.d/common-auth", "/etc/pam.d/system-auth" };
	char list[560] = "";
	int n = 0, important = 0;
	/* 容器：啟動時 Docker 會寫 /etc/hosts，不算 */
	char cp1[INTR_PATH], cp2[INTR_PATH];
	int in_ct = !access(intr_R(cp1, sizeof cp1, "/.dockerenv"), F_OK) || !access(intr_R(cp2, sizeof cp2, "/run/.containerenv"), F_OK);
	time_t cut = c->now - (time_t)c->o->days * DR_DAY;
	for (size_t i = 0; i < LEN(files); i++) {
		char full[INTR_PATH];
		intr_R(full, sizeof full, files[i]);
		struct stat st;
		if (lstat(full, &st)) continue;
		if (S_ISLNK(st.st_mode)) continue;
		if (in_ct && !strcmp(files[i], "/etc/hosts")) continue;
		if (st.st_mtime < cut) continue;
		n++;
		if (!strcmp(files[i], "/etc/sudoers") || !strcmp(files[i], "/etc/ssh/sshd_config") || !strcmp(files[i], "/etc/ld.so.preload") || !strncmp(files[i], "/etc/pam.d", 10)) important = 1;
		char when[40];
		struct tm tm;
		localtime_r(&st.st_mtime, &tm);
		strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm);
		if (strlen(list) < sizeof list - 100) snprintf(list + strlen(list), sizeof list - strlen(list), "%s%s（%s）", list[0] ? "\n" : "", files[i], when);
	}
	/* sudoers.d 與 cron.d、systemd 的 /etc 單元 */
	glob_t g;
	char pat[INTR_PATH];
	intr_R(pat, sizeof pat, "/etc/sudoers.d/*");
	if (glob(pat, 0, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc; i++) {
			struct stat st;
			if (lstat(g.gl_pathv[i], &st) || st.st_mtime < cut) continue;
			n++; important = 1;
			char when[40]; struct tm tm; localtime_r(&st.st_mtime, &tm); strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm);
			if (strlen(list) < sizeof list - 100) snprintf(list + strlen(list), sizeof list - strlen(list), "%s/etc/sudoers.d/%s（%s）", list[0] ? "\n" : "", intr_base(g.gl_pathv[i]), when);
		}
		globfree(&g);
	}
	if (n) {
		IFind *f = intr_add(c->out, "intr.fs.recent", IC_FS, important ? DR_SEV_MED : DR_SEV_LOW, important ? 35 : 25);
		intr_set_title(f, _("最近 %d 天內有 %d 個重要的系統設定檔被修改過"), c->o->days, n);
		snprintf(f->why, sizeof f->why, "%s", _("帳號、sudo、SSH、PAM、hosts 這些檔案被改，是入侵後最常見的動作（新增帳號、開後門、轉向網址）。這裡只看「修改時間」，不讀 /etc/shadow 的內容。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", list);
		snprintf(f->advice, sizeof f->advice, "%s", _("回想最近有沒有新增使用者、改過密碼、設定過 sudo／SSH；沒有的話，到日誌檢視器看那個時間點前後有誰登入。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("新增使用者、改密碼、安裝或更新軟體、使用網路管理員，都會讓這些檔案的修改時間變新。"));
		intr_set_subject(f, "recent-config", 0);
		struct stat st0;
		char first[INTR_PATH];
		f->when = !lstat(intr_R(first, sizeof first, "/etc/passwd"), &st0) ? st0.st_mtime : 0;
	}
}

/* ---------------------------------------------------------------- setuid／setgid */

static void check_setuid(ICtx *c)
{
	if (c->o->light) return;
	static char cur[400][200];
	int n = dr_setuid_scan(cur, 400);
	int have_base = intr_base_has("setuid");
	const char *items[400];
	for (int i = 0; i < n; i++) {
		items[i] = cur[i];
		const char *rel = cur[i];
		size_t rl = strlen(dr_root());
		if (rl && !strncmp(rel, dr_root(), rl)) rel += rl;
		int tmp = intr_is_tmpdir(rel) || intr_starts(rel, "/home/") || intr_starts(rel, "/root/");
		int known = intr_base_contains("setuid", cur[i]);
		if (tmp) {
			IFind *f = intr_add(c->out, "intr.fs.suid.tmp", IC_FS, DR_SEV_CRIT, 85);
			intr_set_title(f, _("暫存或家目錄裡有 setuid 檔案：%s"), rel);
			snprintf(f->why, sizeof f->why, "%s", _("setuid 檔案不論誰執行都以擁有者（常是 root）身分執行。放在暫存或家目錄，通常是攻擊者留下的提權後門（例如複製一份 shell 再加上 setuid）。"));
			intr_add_evidence(f, "%s", rel);
			snprintf(f->advice, sizeof f->advice, "%s", _("別執行它；保存證據。可以先用 ls -l 與 sha256sum 記錄它。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("極少數：你自己測試用的 setuid 程式。"));
			snprintf(f->dup_of, sizeof f->dup_of, "%s", "sec.setuid.new");
			intr_set_subject(f, rel, 1);
			f->when = intr_mtime(cur[i]);
		} else if (have_base && !known) {
			IFind *f = intr_add(c->out, "intr.fs.suid.new", IC_FS, DR_SEV_MED, 50);
			intr_set_title(f, _("新增了 setuid 檔案：%s"), rel);
			snprintf(f->why, sizeof f->why, "%s", _("跟第一次檢查比，多了一個 setuid 檔案。新安裝的軟體可能帶 setuid（例如 sudo、mount 類工具），但攻擊者提權也常這樣。"));
			intr_add_evidence(f, "%s", rel);
			snprintf(f->advice, sizeof f->advice, "%s", _("想想最近有沒有安裝新軟體；不是的話請保存證據。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("安裝或更新軟體（套件管理員）後出現的 setuid 檔案是正常的。"));
			snprintf(f->dup_of, sizeof f->dup_of, "%s", "sec.setuid.new");
			intr_set_subject(f, rel, 1);
			f->when = intr_mtime(cur[i]);
		}
	}
	if (!c->o->no_baseline_write && !have_base) intr_base_save("setuid", items, n);
}

/* ---------------------------------------------------------------- 可寫入的系統位置與 /dev 的一般檔案 */

static int own_check;
static void walk_perm(ICtx *c, const char *disp, int depth, char *list, size_t ln, int *n, int *crit)
{
	char full[INTR_PATH];
	intr_R(full, sizeof full, disp);
	DIR *d = opendir(full);
	struct dirent *e;
	if (!d) return;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.' && (!e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2]))) continue;
		char child[INTR_PATH + 300], cdisp[INTR_PATH + 300];
		snprintf(child, sizeof child, "%s/%s", full, e->d_name);
		snprintf(cdisp, sizeof cdisp, "%s/%s", disp, e->d_name);
		struct stat st;
		if (lstat(child, &st) || S_ISLNK(st.st_mode)) continue;
		c->nfiles++;
		int bad = 0;
		if ((st.st_mode & 0002) && !(S_ISDIR(st.st_mode) && (st.st_mode & S_ISVTX))) bad = 1;
		if (own_check && st.st_uid >= 1000 && st.st_uid < 60000 && !S_ISDIR(st.st_mode)) bad = 1;
		if (bad) {
			(*n)++;
			if (!strcmp(cdisp, "/etc/passwd") || !strcmp(cdisp, "/etc/shadow") || !strcmp(cdisp, "/etc/sudoers") || !strncmp(cdisp, "/etc/sudoers.d", 14) || !strcmp(cdisp, "/etc/ld.so.preload") || !strncmp(cdisp, "/etc/pam.d", 10) || !strncmp(cdisp, "/usr/bin", 8) || !strncmp(cdisp, "/usr/sbin", 9)) (*crit)++;
			if (strlen(list) < ln - 140) snprintf(list + strlen(list), ln - strlen(list), "%s%s（%o %s）", list[0] ? "\n" : "", cdisp, (unsigned)(st.st_mode & 07777), st.st_uid ? _("擁有者非 root") : "");
		}
		if (S_ISDIR(st.st_mode) && depth < 2 && (c->o->deep || depth < 1 || strncmp(disp, "/etc", 4) == 0)) walk_perm(c, cdisp, depth + 1, list, ln, n, crit);
		if (c->o->cancel && *c->o->cancel) break;
	}
	closedir(d);
}

static void check_writable(ICtx *c)
{
	char list[620] = "";
	int n = 0, crit = 0;
	/* 只有真的以 root 執行，檔案擁有者才有意義（假根目錄裡的擁有者都是測試的使用者） */
	own_check = (!*dr_root() && geteuid() == 0) || getenv("POMELO_INTR_OWNER");
	static const char *dirs[] = { "/etc", "/usr/bin", "/usr/sbin", "/bin", "/sbin", "/usr/lib", "/usr/lib64", "/usr/libexec", "/boot", "/lib", "/lib64" };
	for (size_t i = 0; i < LEN(dirs); i++) {
		char full[INTR_PATH];
		struct stat st;
		intr_R(full, sizeof full, dirs[i]);
		if (lstat(full, &st) || S_ISLNK(st.st_mode)) continue;
		if ((st.st_mode & 0002) && !(st.st_mode & S_ISVTX)) { n++; crit++; if (strlen(list) < sizeof list - 100) snprintf(list + strlen(list), sizeof list - strlen(list), "%s%s/（%o）", list[0] ? "\n" : "", dirs[i], (unsigned)(st.st_mode & 07777)); }
		/* /usr/lib 太大：非完整模式只看第一層 */
		if (!strncmp(dirs[i], "/usr/lib", 8) || !strcmp(dirs[i], "/lib") || !strcmp(dirs[i], "/lib64")) {
			if (!c->o->deep) continue;
		}
		walk_perm(c, dirs[i], 0, list, sizeof list, &n, &crit);
	}
	if (n) {
		IFind *f = intr_add(c->out, "intr.fs.writable", IC_FS, crit ? DR_SEV_HIGH : DR_SEV_MED, crit ? 80 : 65);
		intr_set_title(f, _("有 %d 個系統檔案或資料夾任何人都能寫入"), n);
		snprintf(f->why, sizeof f->why, "%s", _("系統目錄與設定檔該只有 root 能改。任何人可寫，代表一般使用者（或入侵的程式）能改系統行為、替換執行檔，等於提權。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", list);
		snprintf(f->advice, sizeof f->advice, "%s", _("用 chmod o-w 取消其他人的寫入權限；並想想為什麼會被改成這樣。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("極少數系統刻意開放（例如某些共享的 /etc 子資料夾）；Docker 或 k3s 的 socket 不在這裡。"));
		intr_set_subject(f, list, 0);
	}
}

static void check_dev(ICtx *c)
{
	char full[INTR_PATH];
	intr_R(full, sizeof full, "/dev");
	DIR *d = opendir(full);
	struct dirent *e;
	char list[400] = "";
	int n = 0, exe = 0;
	while (d && (e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
		if (!strcmp(e->d_name, "shm") || !strcmp(e->d_name, "mqueue") || !strcmp(e->d_name, "pts") || !strcmp(e->d_name, "hugepages") || !strcmp(e->d_name, "disk") || !strcmp(e->d_name, "mapper") || !strcmp(e->d_name, "block") || !strcmp(e->d_name, "char") || !strcmp(e->d_name, "bus") || !strcmp(e->d_name, "dri") || !strcmp(e->d_name, "snd") || !strcmp(e->d_name, "input") || !strcmp(e->d_name, "net")) continue;
		char child[INTR_PATH + 300];
		snprintf(child, sizeof child, "%s/%s", full, e->d_name);
		struct stat st;
		if (lstat(child, &st) || !S_ISREG(st.st_mode)) continue;
		/* 在 /dev 裡的一般檔案（常見的合法例外：.udev 目錄、MAKEDEV 留下的空檔） */
		if (!strcmp(e->d_name, ".initramfs") || !strcmp(e->d_name, ".udev") || !strcmp(e->d_name, ".lxc") || !strcmp(e->d_name, ".blkid.tab") || !strcmp(e->d_name, ".blkid.tab.old")) continue;
		n++;
		if (st.st_mode & 0111) exe++;
		if (strlen(list) < sizeof list - 120) snprintf(list + strlen(list), sizeof list - strlen(list), "%s/dev/%s（%lld %s）", list[0] ? "\n" : "", e->d_name, (long long)st.st_size, _("位元組"));
	}
	if (d) closedir(d);
	if (n) {
		IFind *f = intr_add(c->out, "intr.fs.devfile", IC_FS, exe ? DR_SEV_HIGH : DR_SEV_MED, exe ? 75 : 65);
		intr_set_title(f, _("/dev 裡有 %d 個一般檔案（正常只會有裝置檔）"), n);
		snprintf(f->why, sizeof f->why, "%s", _("/dev 應該只放裝置檔案。出現一般檔案，常是攻擊者把工具或資料藏在這裡，因為很少有人會看。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", list);
		snprintf(f->advice, sizeof f->advice, "%s", _("保存證據；看看它是什麼（file、strings）。不要執行。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("某些舊的系統腳本或容器初始化會在 /dev 留下一般檔案。"));
		intr_set_subject(f, list, 0);
	}
}

/* ---------------------------------------------------------------- 網頁目錄的可疑腳本 */

static const char *const web_sigs[] = {
	"eval(base64_decode", "eval(gzinflate", "eval(str_rot13", "eval(gzuncompress", "assert($_", "assert(base64_decode", "system($_get", "system($_post", "system($_request", "passthru($_", "shell_exec($_", "exec($_post", "exec($_get", "exec($_request",
	"popen($_", "proc_open($_", "$_post[cmd]", "$_request[cmd]", "base64_decode($_post", "base64_decode($_request", "filesman", "c99shell", "r57shell", "b374k", "wso_version", "webshell", "preg_replace(\"/.*/e\"", "createfunction($_",
	"runtime.getruntime().exec(request" };
typedef struct { ICtx *c; char list[500]; int n; int uploads; char ulist[300]; long long total; double t0; } WebScan;
static WebScan WS;
static int web_cb(const char *path, const struct stat *sb, int flag, struct FTW *ft)
{
	ICtx *c = WS.c;
	if (c->o->cancel && *c->o->cancel) return FTW_STOP;
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	if ((double)t.tv_sec + t.tv_nsec / 1e9 - WS.t0 > 20) return FTW_STOP;
	if (flag == FTW_D) return ft->level > 7 ? FTW_SKIP_SUBTREE : FTW_CONTINUE;
	if (flag != FTW_F || !S_ISREG(sb->st_mode)) return FTW_CONTINUE;
	const char *n = path + ft->base;
	const char *ext = strrchr(n, '.');
	if (!ext) return FTW_CONTINUE;
	if (strcasecmp(ext, ".php") && strcasecmp(ext, ".phtml") && strcasecmp(ext, ".php5") && strcasecmp(ext, ".php7") && strcasecmp(ext, ".jsp") && strcasecmp(ext, ".jspx") && strcasecmp(ext, ".asp") && strcasecmp(ext, ".aspx") && strcasecmp(ext, ".cgi") && strcasecmp(ext, ".pl")) return FTW_CONTINUE;
	if (sb->st_size > (1 << 20) || sb->st_size == 0) return FTW_CONTINUE;
	WS.total++;
	c->nfiles++;
	const char *disp = path + strlen(dr_root());
	int upload = strstr(disp, "/uploads/") || strstr(disp, "/upload/") || strstr(disp, "/files/") || strstr(disp, "/images/") || strstr(disp, "/cache/");
	if (upload && !strcasecmp(ext, ".php") && !strstr(n, "index.php") && strncmp(n, "index", 5)) {
		WS.uploads++;
		if (strlen(WS.ulist) < sizeof WS.ulist - 150) snprintf(WS.ulist + strlen(WS.ulist), sizeof WS.ulist - strlen(WS.ulist), "%s%s", WS.ulist[0] ? "\n" : "", disp);
	}
	/* 內容比對：去掉空白後再找特徵（不分大小寫） */
	size_t len;
	char *t2 = intr_slurp_max(path, 1 << 20, &len);
	if (!t2) return FTW_CONTINUE;
	char *w = malloc(len + 1);
	size_t k = 0;
	for (size_t i = 0; i < len; i++) { unsigned char ch = (unsigned char)t2[i]; if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\'' ) continue; w[k++] = (char)tolower(ch); }
	w[k] = 0;
	const char *hit = NULL;
	for (size_t i = 0; i < LEN(web_sigs); i++) {
		char sg[80];
		size_t sk = 0;
		for (const char *q = web_sigs[i]; *q; q++) if (*q != ' ' && *q != '\'') sg[sk++] = (char)tolower((unsigned char)*q);
		sg[sk] = 0;
		if (strstr(w, sg)) { hit = web_sigs[i]; break; }
	}
	free(w); free(t2);
	if (hit) {
		WS.n++;
		if (strlen(WS.list) < sizeof WS.list - 150) snprintf(WS.list + strlen(WS.list), sizeof WS.list - strlen(WS.list), "%s%s（%s）", WS.list[0] ? "\n" : "", disp, hit);
	}
	return FTW_CONTINUE;
}

static void check_web(ICtx *c)
{
	if (!c->o->web && !c->o->deep) return;
	static const char *roots[] = { "/var/www", "/srv/www", "/usr/share/nginx/html", "/srv/http", "/var/www/html" };
	memset(&WS, 0, sizeof WS);
	WS.c = c;
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	WS.t0 = (double)t.tv_sec + t.tv_nsec / 1e9;
	int found = 0;
	for (size_t i = 0; i < LEN(roots); i++) {
		char full[INTR_PATH];
		struct stat st;
		intr_R(full, sizeof full, roots[i]);
		if (stat(full, &st) || !S_ISDIR(st.st_mode)) continue;
		if (i == 4 && found) continue;   /* /var/www/html 已在 /var/www 裡 */
		found = 1;
		nftw(full, web_cb, 12, FTW_PHYS | FTW_ACTIONRETVAL);
	}
	if (!found) return;
	if (WS.n) {
		IFind *f = intr_add(c->out, "intr.fs.webshell", IC_FS, DR_SEV_HIGH, 55);
		intr_set_title(f, _("網頁目錄裡有 %d 個檔案含有網頁木馬（webshell）的常見特徵"), WS.n);
		snprintf(f->why, sizeof f->why, "%s", _("網頁木馬讓攻擊者透過網站執行指令。這裡只是比對常見的特徵字串（例如 eval(base64_decode…），結果是「可疑」，不是確定。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", WS.list);
		snprintf(f->advice, sizeof f->advice, "%s", _("打開檔案看是不是你的程式；不是的話保存證據、換掉被入侵的網站程式，並更新網站套件（WordPress 外掛等）。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("有些合法的外掛、混淆過的商業程式或安裝程式會用 eval 與 base64，容易誤判。"));
		intr_set_subject(f, WS.list, 0);
	}
	if (WS.uploads) {
		IFind *f = intr_add(c->out, "intr.fs.webupload", IC_FS, DR_SEV_MED, 50);
		intr_set_title(f, _("網站的上傳資料夾裡有 %d 個 PHP 檔"), WS.uploads);
		snprintf(f->why, sizeof f->why, "%s", _("上傳資料夾只該放圖片與文件；裡面有 PHP 腳本，是攻擊者透過上傳漏洞放網頁木馬的典型情形。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", WS.ulist);
		snprintf(f->advice, sizeof f->advice, "%s", _("確認這些檔案是不是網站自己的；不是的話保存證據並移除。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("少數外掛會把自己的 PHP 檔放在 uploads 或 cache。"));
		intr_set_subject(f, WS.ulist, 0);
	}
}

void intr_check_fs(ICtx *c)
{
	check_hidden(c);
	check_recent(c);
	check_setuid(c);
	check_writable(c);
	check_dev(c);
	check_web(c);
}
