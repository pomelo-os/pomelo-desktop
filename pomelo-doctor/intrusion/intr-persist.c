/* SPDX-License-Identifier: GPL-3.0-or-later */
/* intr-persist.c — 持久化機制稽核：木馬重新開機後還想活著，常用的幾十個落腳處
 *
 * 排程（cron／at）、systemd 單元與定時器、rc.local、/etc/profile.d、shell 啟動檔、ld.so.preload、PAM、sudoers、
 * authorized_keys、帳號、sshd 設定、XDG autostart、核心模組載入設定。全部唯讀。
 *
 * 判斷靠三種訊號：(1) 內容有可疑的用法（curl|sh、反向 shell、base64 解碼執行…，見 intr-data.c 的規則表）；
 * (2) 指向暫存資料夾、隱藏路徑；(3) 跟「基準」比多出來的東西（第一次檢查時的狀態；基準本身可能已被污染，這點會寫在結果裡）。 */
#include "intr.h"
#include <ctype.h>
#include <dirent.h>
#include <fnmatch.h>
#include <glob.h>
#include <pwd.h>

typedef struct { char name[48]; int uid, gid; char home[INTR_PATH]; char shell[64]; } IUser;

static const char *D(const ICtx *c, const char *full)   /* 去掉假根目錄前綴，顯示用 */
{
	(void)c;
	size_t rl = strlen(dr_root());
	return rl && !strncmp(full, dr_root(), rl) ? full + rl : full;
}

static int load_users(IUser *u, int max)
{
	char p[INTR_PATH];
	char *t = intr_slurp_max(intr_R(p, sizeof p, "/etc/passwd"), 1 << 20, NULL);
	int n = 0;
	if (!t) return 0;
	for (char *l = t; *l && n < max; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		char *f[8];
		int k = 0;
		for (char *q = l; k < 7; ) { f[k++] = q; char *c = strchr(q, ':'); if (!c) break; *c = 0; q = c + 1; }
		if (k == 7) {
			IUser *x = &u[n++];
			snprintf(x->name, sizeof x->name, "%s", f[0]);
			x->uid = atoi(f[2]); x->gid = atoi(f[3]);
			snprintf(x->home, sizeof x->home, "%s", f[5]);
			snprintf(x->shell, sizeof x->shell, "%s", f[6]);
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
	return n;
}

static int is_login_shell(const char *s)
{
	return *s && !strstr(s, "nologin") && !strstr(s, "/false") && strcmp(s, "/bin/sync") && strcmp(s, "/sbin/shutdown") && strcmp(s, "/sbin/halt");
}

/* ---------------------------------------------------------------- 共用：掃一個檔案裡的可疑行 */

typedef struct { ICtx *c; const char *id; const char *what; const char *why; const char *advice; const char *dup; int cat; int found; int sevmax; char first[300]; char rule[80]; const ISuspRule *best; int nlines; char ev[400]; } SuspScan;

static int susp_cb(const char *line, void *ud)
{
	SuspScan *s = ud;
	const ISuspRule *r = intr_susp_line(line);
	if (!r) return 0;
	s->found++;
	if (!s->best || r->sev > s->best->sev) s->best = r;
	size_t l = strlen(s->ev);
	if (l < sizeof s->ev - 200) {
		char shown[180];
		snprintf(shown, sizeof shown, "%.170s", line);
		intr_trim(shown);
		snprintf(s->ev + l, sizeof s->ev - l, "%s%s", l ? "\n" : "", shown);
	}
	return 0;
}

/* 掃一個檔案；有可疑行就新增一個發現。回傳發現數（0 或 1） */
static int scan_susp_file(ICtx *c, const char *fullpath, const char *id, const char *what, const char *advice, const char *dup, int sev_cap)
{
	SuspScan s = { .c = c, .id = id };
	intr_each_line(fullpath, 512 * 1024, susp_cb, &s);
	c->nfiles++;
	if (!s.found) return 0;
	int sev = s.best->sev;
	if (sev_cap && sev > sev_cap) sev = sev_cap;
	IFind *f = intr_add(c->out, id, IC_PERSIST, sev, s.best->conf);
	intr_set_title(f, _("%s 裡有可疑的內容：%s"), what, _(s.best->why));
	snprintf(f->why, sizeof f->why, "%s", _("這個位置的內容會在開機、登入或排程時自動執行；攻擊者很愛把後門放在這裡，因為重新開機之後仍然有效。"));
	snprintf(f->evidence, sizeof f->evidence, "%s\n%s", D(c, fullpath), s.ev);
	snprintf(f->advice, sizeof f->advice, "%s", advice ? advice : _("打開這個檔案確認每一行是不是你（或你信任的軟體）寫的；不認得就先別刪，備份一份給懂的人看，再移除並檢查有沒有被入侵。"));
	snprintf(f->fp, sizeof f->fp, "%s", s.best->fp[0] ? _(s.best->fp) : _("如果那一行是你自己寫的（例如部署腳本），可以標為正常。"));
	if (dup) snprintf(f->dup_of, sizeof f->dup_of, "%s", dup);
	intr_set_subject(f, D(c, fullpath), 1);
	f->when = intr_mtime(fullpath);
	return 1;
}

static int scan_glob(ICtx *c, const char *pat, const char *id, const char *what, const char *dup, int sev_cap)
{
	char full[INTR_PATH];
	glob_t g;
	int n = 0;
	intr_R(full, sizeof full, pat);
	if (glob(full, GLOB_NOSORT, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc && i < 400; i++) {
			struct stat st;
			if (lstat(g.gl_pathv[i], &st) || !S_ISREG(st.st_mode)) continue;
			n += scan_susp_file(c, g.gl_pathv[i], id, what, NULL, dup, sev_cap);
		}
		globfree(&g);
	}
	return n;
}

/* ---------------------------------------------------------------- 指令中的路徑 */

/* 在一行指令裡找出指向暫存資料夾或隱藏路徑的字詞；回傳 0 沒有、1 隱藏、2 暫存 */
static int path_risk(const char *line, char *tok, size_t n)
{
	int best = 0;
	const char *p = line;
	while (*p) {
		while (*p == ' ' || *p == '\t' || *p == '"' || *p == '\'' || *p == '=' || *p == ';' || *p == '(' || *p == '`') p++;
		const char *s = p;
		while (*p && *p != ' ' && *p != '\t' && *p != '"' && *p != '\'' && *p != ';' && *p != ')' && *p != '`') p++;
		if (p == s) { p++; continue; }
		size_t l = (size_t)(p - s);
		if (l < 3 || l > 300 || *s != '/') continue;
		char w[320];
		snprintf(w, sizeof w, "%.*s", (int)l, s);
		int r = 0;
		if (intr_is_tmpdir(w)) r = intr_benign_tmp_exe(w) ? 0 : 2;
		else {
			/* 隱藏的路徑元件（不含合理的家目錄設定資料夾與 /.. 之類） */
			for (const char *q = w; (q = strstr(q, "/.")) != NULL; q++) {
				const char *e = q + 2;
				if (*e == '/' || *e == 0 || (*e == '.' && (e[1] == '/' || e[1] == 0))) continue;
				char nm[80];
				size_t k = 0;
				q++;
				while (q[k] && q[k] != '/' && k < sizeof nm - 1) { nm[k] = q[k]; k++; }
				nm[k] = 0;
				if (!intr_allowed_hidden("", nm) && !intr_benign_home_hidden(w)) { r = 1; break; }
				q += k - 1;
			}
		}
		if (r > best) { best = r; snprintf(tok, n, "%s", w); }
	}
	return best;
}

/* ---------------------------------------------------------------- 排程 */

typedef struct { ICtx *c; const char *file; int nuser; int bad; char owner[48]; char list[400]; const char **bl; } CronScan;
static int cron_cb(const char *line, void *ud)
{
	CronScan *s = ud;
	const char *p = line;
	while (*p == ' ' || *p == '\t') p++;
	if (!*p || *p == '#') return 0;
	/* 環境變數設定（MAILTO=… PATH=…）不是排程 */
	const char *eq = strchr(p, '=');
	if (eq) { const char *q = p; while (q < eq && (isalnum((unsigned char)*q) || *q == '_')) q++; if (q == eq) return 0; }
	s->nuser++;
	char tok[320];
	int r = path_risk(p, tok, sizeof tok);
	if (r) {
		IFind *f = intr_add(s->c->out, "intr.cron.path", IC_PERSIST, r == 2 ? DR_SEV_HIGH : DR_SEV_MED, r == 2 ? 70 : 45);
		intr_set_title(f, r == 2 ? _("排程會執行暫存資料夾裡的程式：%s") : _("排程會執行隱藏路徑裡的程式：%s"), tok);
		snprintf(f->why, sizeof f->why, "%s", _("暫存資料夾與隱藏資料夾不是正常軟體放程式的地方；惡意程式常把自己放在那裡再用排程定時啟動。"));
		intr_add_evidence(f, "%s", D(s->c, s->file));
		intr_add_evidence(f, "%.200s", p);
		snprintf(f->advice, sizeof f->advice, "%s", _("確認這條排程是不是你加的；不認得的話先用 crontab -l 或打開檔案看完整內容、保留證據，再移除，並檢查那個檔案是什麼。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("有些備份或同步工具會把腳本放在隱藏資料夾；是你自己設的可以標為正常。"));
		char subj[INTR_PATH + 40];
		snprintf(subj, sizeof subj, "%s:%s", D(s->c, s->file), tok);
		intr_set_subject(f, subj, 0);
		s->bad++;
	}
	return 0;
}

static void check_cron(ICtx *c)
{
	static const char *pats[] = { "/etc/crontab", "/etc/anacrontab", "/etc/cron.d/*", "/etc/cron.hourly/*", "/etc/cron.daily/*", "/etc/cron.weekly/*", "/etc/cron.monthly/*",
		"/var/spool/cron/*", "/var/spool/cron/crontabs/*", "/var/spool/at/*", "/var/spool/cron/atjobs/*", "/etc/cron.deny", "/etc/init.d/*" };
	char owners_unreadable[160] = "";
	int unread = 0;
	static char cron_pool[256][INTR_PATH + 40];
	const char *cron_items[256];
	int ncron = 0, cron_have_base = intr_base_has("cron");
	for (size_t k = 0; k < LEN(pats); k++) {
		char full[INTR_PATH];
		glob_t g;
		intr_R(full, sizeof full, pats[k]);
		if (glob(full, GLOB_NOSORT, NULL, &g)) continue;
		for (size_t i = 0; i < g.gl_pathc && i < 500; i++) {
			struct stat st;
			if (lstat(g.gl_pathv[i], &st) || !S_ISREG(st.st_mode)) continue;
			int is_user = intr_starts(D(c, g.gl_pathv[i]), "/var/spool/");
			if (access(g.gl_pathv[i], R_OK)) { unread++; if (strlen(owners_unreadable) < 100) snprintf(owners_unreadable + strlen(owners_unreadable), sizeof owners_unreadable - strlen(owners_unreadable), "%s%s", owners_unreadable[0] ? "、" : "", intr_base(g.gl_pathv[i])); continue; }
			scan_susp_file(c, g.gl_pathv[i], "intr.cron", is_user ? _("使用者的排程") : _("排程檔"), NULL, NULL, 0);
			if (strstr(pats[k], "cron.d") || strstr(pats[k], "crontab") || is_user) {
				CronScan s = { .c = c, .file = g.gl_pathv[i] };
				intr_each_line(g.gl_pathv[i], 256 * 1024, cron_cb, &s);
			}
			/* 基準：沒有基準就建立；之後新增或內容被改過的排程檔（不屬於套件）列為「新增」 */
			if (is_user || (c->pkg && intr_pkg_owned(c->pkg, D(c, g.gl_pathv[i])) == 0)) {
				char item[INTR_PATH + 40], h[65];
				if (intr_file_sha256(g.gl_pathv[i], h, NULL) == 0) {
					snprintf(item, sizeof item, "cron|%s|%.16s", D(c, g.gl_pathv[i]), h);
					if (ncron < 256) { snprintf(cron_pool[ncron], sizeof cron_pool[0], "%s", item); cron_items[ncron] = cron_pool[ncron]; ncron++; }
					if (cron_have_base && !intr_base_contains("cron", item)) {
						IFind *f = intr_add(c->out, "intr.cron.new", IC_PERSIST, DR_SEV_LOW, 35);
						intr_set_title(f, _("新增或修改了排程：%s"), intr_base(g.gl_pathv[i]));
						snprintf(f->why, sizeof f->why, "%s", _("新排程要確認是你做的：木馬很常用定時排程讓自己活下去，或定時把後門拉回來。"));
						intr_add_evidence(f, "%s", D(c, g.gl_pathv[i]));
						snprintf(f->advice, sizeof f->advice, "%s", _("用 crontab -l（或打開那個檔案）確認每一行；是你加的就標為正常。"));
						snprintf(f->fp, sizeof f->fp, "%s", _("你自己新增排程、或安裝的軟體加了排程都會出現。"));
						intr_set_subject(f, item, 0);
						f->when = intr_mtime(g.gl_pathv[i]);
					}
				}
			}
		}
		globfree(&g);
	}
	if (unread) {
		c->skipped += 1;
		snprintf(c->skip_why, sizeof c->skip_why, _("排程檔需要管理員權限才讀得到：%s"), owners_unreadable);
	}
	if (!c->o->no_baseline_write && !cron_have_base && (!unread || c->o->admin)) intr_base_save("cron", cron_items, ncron);
}

/* ---------------------------------------------------------------- systemd */

static const char *const mimic_prefix[] = { "systemd-", "dbus", "udev", "network", "sshd", "ssh.", "cron", "rsyslog", "kernel", "kworker", "polkit", "gdm", "lightdm", "NetworkManager", "bluetooth", "avahi", "cups", "apache", "nginx", "mysql", "postgres", "auditd", "irqbalance", "chrony", "ntp", "firewalld", "ufw", "docker", "containerd", "snapd", "accounts-daemon", "gnome", "pulse", "pipewire", "wpa_supplicant" };

typedef struct { ICtx *c; const char *file; const char *dispname; int user; int sev; int hit; int owned; } UnitScan;
static char g_unit_pool[256][INTR_PATH + 8];
static const char *g_unit_items[256];
static int g_nunit;

static int exec_value(const char *line, char *out, size_t n)
{
	static const char *keys[] = { "ExecStart=", "ExecStartPre=", "ExecStartPost=", "ExecStop=", "ExecStopPost=", "ExecReload=", "ExecCondition=" };
	for (size_t i = 0; i < LEN(keys); i++)
		if (intr_starts(line, keys[i])) {
			const char *v = line + strlen(keys[i]);
			while (*v == '-' || *v == '@' || *v == '+' || *v == '!' || *v == ':' || *v == ' ') v++;
			snprintf(out, n, "%s", v);
			return 1;
		}
	return 0;
}

static int unit_cb(const char *line, void *ud)
{
	UnitScan *u = ud;
	ICtx *c = u->c;
	char ev[320];
	const ISuspRule *sr = NULL;
	int is_exec = exec_value(line, ev, sizeof ev);
	if (!is_exec && !intr_starts(line, "Environment=")) {
		return 0;
	}
	if (!is_exec) snprintf(ev, sizeof ev, "%s", line + 12);
	sr = intr_susp_line(ev);
	char tok[320] = "";
	int pr = is_exec ? path_risk(ev, tok, sizeof tok) : 0;
	if (pr && !sr && u->owned == 1) pr = 0;   /* 套件裝的單元，路徑的隱藏／暫存判斷不算（套件自己負責） */
	if (!sr && !pr) return 0;
	int sev = sr ? sr->sev : (pr == 2 ? DR_SEV_HIGH : DR_SEV_MED);
	int conf = sr ? sr->conf : (pr == 2 ? 70 : 50);
	/* 使用者自己的單元（~/.config/systemd/user）跑家目錄隱藏路徑很常見：降一級 */
	if (!sr && pr == 1 && u->user) { sev = DR_SEV_LOW; conf = 35; }
	IFind *f = intr_add(c->out, "intr.unit", IC_PERSIST, sev, conf);
	if (sr) intr_set_title(f, _("systemd 單元「%s」的啟動指令有可疑內容：%s"), u->dispname, _(sr->why));
	else intr_set_title(f, pr == 2 ? _("systemd 單元「%s」會執行暫存資料夾裡的程式") : _("systemd 單元「%s」會執行隱藏路徑裡的程式"), u->dispname);
	snprintf(f->why, sizeof f->why, "%s", _("systemd 單元會在開機或定時自動啟動；惡意程式常裝成一個看起來正常的服務，重開機後繼續在背景執行。"));
	intr_add_evidence(f, "%s", D(c, u->file));
	intr_add_evidence(f, "%.220s", line);
	snprintf(f->advice, sizeof f->advice, "%s", _("用 systemctl cat 看完整單元、確認它是你（或你裝的軟體）建立的；不認得就先 systemctl disable --now 停用並保留檔案當證據，再檢查它執行的程式。"));
	snprintf(f->fp, sizeof f->fp, "%s", sr && sr->fp[0] ? _(sr->fp) : _("自己寫的服務、開發用的服務常放在家目錄；確認是你的就可以標為正常。"));
	char subj[INTR_PATH + 8];
	snprintf(subj, sizeof subj, "%s", D(c, u->file));
	intr_set_subject(f, subj, 1);
	f->when = intr_mtime(u->file);
	u->hit++;
	return 1;   /* 一個單元只報一次 */
}

static void check_unit_file(ICtx *c, const char *full, int user, int sysdir_pkg, char *customs, size_t cn, int *ncustom)
{
	const char *name = intr_base(full);
	if (!intr_ends(name, ".service") && !intr_ends(name, ".timer") && !intr_ends(name, ".socket") && !intr_ends(name, ".path") && !intr_ends(name, ".conf")) return;
	struct stat st;
	if (lstat(full, &st) || !S_ISREG(st.st_mode)) return;
	UnitScan u = { .c = c, .file = full, .dispname = name, .user = user, .owned = c->pkg ? intr_pkg_owned(c->pkg, D(c, full)) : -1 };
	intr_each_line(full, 128 * 1024, unit_cb, &u);
	c->nfiles++;
	if (intr_ends(name, ".conf")) return;
	int owned = c->pkg ? intr_pkg_owned(c->pkg, D(c, full)) : -1;
	/* 名稱偽裝成系統服務、卻不屬於任何套件 */
	if (owned == 0 && !user) {
		for (size_t i = 0; i < LEN(mimic_prefix); i++)
			if (!strncmp(name, mimic_prefix[i], strlen(mimic_prefix[i]))) {
				IFind *f = intr_add(c->out, "intr.unit.mimic", IC_PERSIST, DR_SEV_MED, 55);
				intr_set_title(f, _("單元「%s」名字像系統服務，但不屬於任何套件"), name);
				snprintf(f->why, sizeof f->why, "%s", _("攻擊者常把後門取成像 systemd-xxx、sshd、dbus 之類的名字，讓人一眼看過去以為是系統的。"));
				intr_add_evidence(f, "%s", D(c, full));
				snprintf(f->advice, sizeof f->advice, "%s", _("用 systemctl cat 看它執行什麼；如果是你自己（或公司）建立的就標為正常，不是的話請先停用並保留證據。"));
				snprintf(f->fp, sizeof f->fp, "%s", _("自己寫的服務也可能取這種名字；Docker、k3s 等官方安裝腳本裝的單元不屬於套件但是正常的。"));
				intr_set_subject(f, D(c, full), 1);
				f->when = intr_mtime(full);
				break;
			}
	}
	/* 在套件目錄裡卻不屬於任何套件 */
	if (owned == 0 && sysdir_pkg) {
		IFind *f = intr_add(c->out, "intr.unit.unowned", IC_PERSIST, DR_SEV_LOW, 40);
		intr_set_title(f, _("系統單元目錄裡有不屬於任何套件的單元：%s"), name);
		snprintf(f->why, sizeof f->why, "%s", _("這個資料夾是給套件放單元的；有檔案不是任何套件裝的，可能是手動放進去的（正常的軟體會放在 /etc/systemd/system）。"));
		intr_add_evidence(f, "%s", D(c, full));
		snprintf(f->advice, sizeof f->advice, "%s", _("確認來源；不認得就停用並保留證據。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("手動安裝的軟體（例如 .run 安裝檔）有時會把單元放在這裡。"));
		intr_set_subject(f, D(c, full), 1);
		f->when = intr_mtime(full);
	}
	/* 近期新增或修改（不屬於套件的）；家目錄的使用者單元也算 */
	if (owned != 1 && (user || !sysdir_pkg)) {
		(*ncustom)++;
		if (g_nunit < 256) { snprintf(g_unit_pool[g_nunit], sizeof g_unit_pool[0], "unit|%s", D(c, full)); g_unit_items[g_nunit] = g_unit_pool[g_nunit]; g_nunit++; }
		if (strlen(customs) < cn - 120) snprintf(customs + strlen(customs), cn - strlen(customs), "%s%s%s", customs[0] ? "\n" : "", D(c, full), user ? _("（使用者）") : "");
		time_t mt = intr_mtime(full);
		int recent = mt > 0 && c->now - mt < (time_t)c->o->days * DR_DAY;
		char item[INTR_PATH + 8];
		snprintf(item, sizeof item, "unit|%s", D(c, full));
		int known = intr_base_contains("units", item);
		if (recent || (intr_base_has("units") && !known)) {
			IFind *f = intr_add(c->out, "intr.unit.new", IC_PERSIST, DR_SEV_LOW, recent && !known ? 40 : 30);
			intr_set_title(f, _("最近新增或修改了單元：%s"), name);
			snprintf(f->why, sizeof f->why, "%s", _("新出現的自動啟動項目要確認是你做的：木馬很常用新增單元的方式留下後門。"));
			char when[40];
			struct tm tm;
			localtime_r(&mt, &tm);
			strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm);
			intr_add_evidence(f, "%s（%s %s）", D(c, full), _("修改時間"), when);
			snprintf(f->advice, sizeof f->advice, "%s", _("確認是你或你裝的軟體建立的；是的話標為正常。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("你自己新增服務、安裝了不透過套件管理員的軟體，都會出現這一項。"));
			intr_set_subject(f, D(c, full), 1);
			f->when = mt;
		}
	}
}

static void check_units(ICtx *c)
{
	static const struct { const char *dir; int user; int pkgdir; } dirs[] = {
		{ "/etc/systemd/system", 0, 0 }, { "/etc/systemd/user", 0, 0 }, { "/usr/lib/systemd/system", 0, 1 }, { "/usr/lib/systemd/user", 0, 1 },
		{ "/usr/local/lib/systemd/system", 0, 0 }, { "/run/systemd/system", 0, 0 },
	};
	char customs[1400] = "";
	int ncustom = 0;
	g_nunit = 0;
	for (size_t i = 0; i < LEN(dirs); i++) {
		char full[INTR_PATH];
		intr_R(full, sizeof full, dirs[i].dir);
		DIR *d = opendir(full);
		if (!d) continue;
		struct dirent *e;
		while ((e = readdir(d))) {
			char f[INTR_PATH + 300];
			if (e->d_name[0] == '.') continue;
			snprintf(f, sizeof f, "%s/%s", full, e->d_name);
			struct stat st;
			if (lstat(f, &st)) continue;
			if (S_ISREG(st.st_mode)) check_unit_file(c, f, dirs[i].user, dirs[i].pkgdir, customs, sizeof customs, &ncustom);
			else if (S_ISDIR(st.st_mode) && intr_ends(e->d_name, ".d")) {   /* drop-in */
				DIR *dd = opendir(f);
				struct dirent *e2;
				while (dd && (e2 = readdir(dd))) {
					char g[INTR_PATH + 600];
					snprintf(g, sizeof g, "%s/%s", f, e2->d_name);
					check_unit_file(c, g, dirs[i].user, dirs[i].pkgdir, customs, sizeof customs, &ncustom);
				}
				if (dd) closedir(dd);
			}
		}
		closedir(d);
	}
	/* 使用者單元 */
	IUser us[128];
	int nu = load_users(us, 128);
	for (int k = 0; k < nu; k++) {
		if (!us[k].home[0] || (us[k].uid != 0 && us[k].uid < 1000) || us[k].uid >= 60000) continue;
		char full[INTR_PATH];
		snprintf(full, sizeof full, "%s%s/.config/systemd/user", dr_root(), us[k].home);
		DIR *d = opendir(full);
		if (!d) continue;
		struct dirent *e;
		while ((e = readdir(d))) {
			char f[INTR_PATH + 300];
			if (e->d_name[0] == '.') continue;
			snprintf(f, sizeof f, "%s/%s", full, e->d_name);
			check_unit_file(c, f, 1, 0, customs, sizeof customs, &ncustom);
		}
		closedir(d);
	}
	if (ncustom) {
		IFind *f = intr_add(c->out, "intr.unit.custom", IC_PERSIST, DR_SEV_INFO, 100);
		intr_set_title(f, _("有 %d 個不屬於套件的自訂單元（自動啟動項目）"), ncustom);
		snprintf(f->why, sizeof f->why, "%s", _("這只是清單：自己裝的服務（Docker、k3s、你寫的腳本）都在這裡；看一下有沒有不認得的。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", customs);
		snprintf(f->advice, sizeof f->advice, "%s", _("不認得的單元，用 systemctl cat 名稱 看它做什麼。"));
		intr_set_subject(f, "units-inventory", 0);
	}
}

/* ---------------------------------------------------------------- shell 啟動檔、profile.d、rc.local */

static void check_shells(ICtx *c)
{
	scan_glob(c, "/etc/rc.local", "intr.rclocal", _("/etc/rc.local"), NULL, 0);
	scan_glob(c, "/etc/rc.d/rc.local", "intr.rclocal", _("/etc/rc.d/rc.local"), NULL, 0);
	scan_glob(c, "/etc/profile", "intr.profiled", _("/etc/profile"), NULL, 0);
	scan_glob(c, "/etc/bash.bashrc", "intr.profiled", _("/etc/bash.bashrc"), NULL, 0);
	scan_glob(c, "/etc/bashrc", "intr.profiled", _("/etc/bashrc"), NULL, 0);
	scan_glob(c, "/etc/profile.d/*", "intr.profiled", _("/etc/profile.d 的腳本"), NULL, 0);
	scan_glob(c, "/etc/environment", "intr.profiled", _("/etc/environment"), NULL, 0);
	/* profile.d 裡不屬於套件的腳本 */
	{
		char full[INTR_PATH];
		glob_t g;
		intr_R(full, sizeof full, "/etc/profile.d/*");
		if (c->pkg && glob(full, 0, NULL, &g) == 0) {
			for (size_t i = 0; i < g.gl_pathc && i < 200; i++) {
				if (intr_pkg_owned(c->pkg, D(c, g.gl_pathv[i])) != 0) continue;
				time_t mt = intr_mtime(g.gl_pathv[i]);
				if (mt <= 0 || c->now - mt > (time_t)c->o->days * DR_DAY) continue;
				IFind *f = intr_add(c->out, "intr.profiled.new", IC_PERSIST, DR_SEV_LOW, 40);
				intr_set_title(f, _("最近新增了登入時執行的腳本：%s"), intr_base(g.gl_pathv[i]));
				snprintf(f->why, sizeof f->why, "%s", _("/etc/profile.d 的腳本每個人登入時都會執行，是放後門的好地方。"));
				intr_add_evidence(f, "%s", D(c, g.gl_pathv[i]));
				snprintf(f->advice, sizeof f->advice, "%s", _("確認是你或你裝的軟體加的。"));
				snprintf(f->fp, sizeof f->fp, "%s", _("自己加的環境設定（例如 JAVA_HOME）會這樣。"));
				intr_set_subject(f, D(c, g.gl_pathv[i]), 1);
				f->when = mt;
			}
			globfree(&g);
		}
	}
	/* 每個使用者的 shell 啟動檔 */
	static const char *rcs[] = { ".bashrc", ".profile", ".bash_profile", ".bash_login", ".bash_logout", ".zshrc", ".zshenv", ".zprofile", ".zlogin", ".xprofile", ".xsessionrc", ".xinitrc", ".xsession", ".pam_environment", ".config/fish/config.fish", ".config/environment.d/*.conf", ".config/openbox/autostart", ".kshrc" };
	IUser us[128];
	int nu = load_users(us, 128), unread = 0;
	for (int k = 0; k < nu; k++) {
		if (!us[k].home[0] || us[k].home[0] != '/' || (us[k].uid != 0 && us[k].uid < 1000) || us[k].uid >= 60000) continue;
		char hp[INTR_PATH];
		snprintf(hp, sizeof hp, "%s%s", dr_root(), us[k].home);
		struct stat st;
		if (stat(hp, &st)) continue;
		if (access(hp, R_OK | X_OK)) { unread++; continue; }
		for (size_t i = 0; i < LEN(rcs); i++) {
			char pat[INTR_PATH + 80], what[160];
			snprintf(pat, sizeof pat, "%s/%s", hp, rcs[i]);
			snprintf(what, sizeof what, _("%s 的 %s"), us[k].name, rcs[i]);
			glob_t g;
			if (glob(pat, 0, NULL, &g) == 0) {
				for (size_t j = 0; j < g.gl_pathc; j++) scan_susp_file(c, g.gl_pathv[j], "intr.shellrc", what, NULL, NULL, 0);
				globfree(&g);
			}
		}
	}
	if (unread) { c->skipped++; snprintf(c->skip_why, sizeof c->skip_why, "%s", _("有些使用者的家目錄需要管理員權限才讀得到（含 root）")); }
}

/* ---------------------------------------------------------------- ld.so.preload 與函式庫路徑 */

static int lib_suspicious(ICtx *c, const char *lib, char *why, size_t wn)
{
	if (intr_is_tmpdir(lib)) { snprintf(why, wn, "%s", _("在暫存資料夾")); return 2; }
	if (strstr(lib, "/.")) { snprintf(why, wn, "%s", _("在隱藏路徑")); return 2; }
	char full[INTR_PATH];
	struct stat st;
	intr_R(full, sizeof full, lib);
	if (stat(full, &st)) { snprintf(why, wn, "%s", _("檔案不存在")); return 1; }
	if (c->pkg && intr_pkg_owned(c->pkg, lib) == 0) { snprintf(why, wn, "%s", _("不屬於任何套件")); return 1; }
	return 0;
}

static int ldp_cb(const char *line, void *ud)
{
	ICtx *c = ud;
	char l[INTR_PATH];
	snprintf(l, sizeof l, "%s", line);
	char *h = strchr(l, '#');
	if (h) *h = 0;
	intr_trim(l);
	if (!l[0]) return 0;
	/* 一行可以有多個路徑（空白或冒號分隔） */
	for (char *sp = NULL, *w = strtok_r(l, " \t:", &sp); w; w = strtok_r(NULL, " \t:", &sp)) {
		char why[80] = "";
		int sus = lib_suspicious(c, w, why, sizeof why);
		int benign = intr_benign_preload(w);
		IFind *f = intr_add(c->out, "intr.ldpreload", IC_PERSIST, sus ? DR_SEV_CRIT : (benign ? DR_SEV_MED : DR_SEV_HIGH), sus ? 85 : 60);
		intr_set_title(f, sus ? _("/etc/ld.so.preload 設定了函式庫 %s（%s）") : _("/etc/ld.so.preload 設定了函式庫 %s"), w, why);
		snprintf(f->why, sizeof f->why, "%s", _("ld.so.preload 會讓系統上「每一個」程式啟動時先載入這個函式庫；這是 rootkit 隱藏行程、檔案與連線的經典手法。正常系統沒有這個檔案。"));
		intr_add_evidence(f, "/etc/ld.so.preload → %s", w);
		snprintf(f->advice, sizeof f->advice, "%s", _("別直接刪除。先保存證據（建立證據包）、斷開網路，再用外部乾淨的環境檢查；如果你確定這個函式庫是你自己裝的（例如除錯工具），可以標為正常。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("極少數安全軟體或除錯工具會用它（例如某些 EDR 代理程式）。如果是你公司裝的，請向管理員確認。"));
		char subj[INTR_PATH + 8];
		snprintf(subj, sizeof subj, "ld.so.preload:%s", w);
		intr_set_subject(f, subj, 0);
		{ char lp[INTR_PATH]; f->when = intr_mtime(intr_R(lp, sizeof lp, "/etc/ld.so.preload")); }
	}
	return 0;
}

static int ldconf_cb(const char *line, void *ud)
{
	ICtx *c = ud;
	char l[INTR_PATH];
	snprintf(l, sizeof l, "%s", line);
	intr_trim(l);
	if (!l[0] || l[0] == '#' || l[0] != '/') return 0;
	if (!(intr_is_tmpdir(l) || strstr(l, "/.") || intr_starts(l, "/home/") || intr_starts(l, "/root/"))) return 0;
	IFind *f = intr_add(c->out, "intr.ldconf", IC_PERSIST, DR_SEV_HIGH, 65);
	intr_set_title(f, _("函式庫搜尋路徑包含不尋常的位置：%s"), l);
	snprintf(f->why, sizeof f->why, "%s", _("系統找函式庫時會先看這些資料夾；如果裡面有同名的假函式庫，所有程式都會載入它（函式庫劫持）。"));
	intr_add_evidence(f, "/etc/ld.so.conf.d → %s", l);
	snprintf(f->advice, sizeof f->advice, "%s", _("確認是你加的；不是的話請移除該行並檢查那個資料夾裡有什麼。"));
	snprintf(f->fp, sizeof f->fp, "%s", _("自己編譯的軟體有時會把它的 lib 資料夾加進來。"));
	intr_set_subject(f, l, 0);
	return 0;
}

static void check_ldpreload(ICtx *c)
{
	char p[INTR_PATH];
	struct stat st;
	intr_R(p, sizeof p, "/etc/ld.so.preload");
	if (!lstat(p, &st) && st.st_size > 0) intr_each_line(p, 64 * 1024, ldp_cb, c);
	glob_t g;
	intr_R(p, sizeof p, "/etc/ld.so.conf.d/*.conf");
	if (glob(p, 0, NULL, &g) == 0) { for (size_t i = 0; i < g.gl_pathc && i < 100; i++) intr_each_line(g.gl_pathv[i], 64 * 1024, ldconf_cb, c); globfree(&g); }
	intr_R(p, sizeof p, "/etc/ld.so.conf");
	intr_each_line(p, 64 * 1024, ldconf_cb, c);
	/* 環境設定裡的 LD_PRELOAD／LD_LIBRARY_PATH：/etc/environment、pam_env、systemd 的預設環境 */
	static const char *envf[] = { "/etc/environment", "/etc/security/pam_env.conf", "/etc/systemd/system.conf", "/etc/systemd/user.conf", "/etc/environment.d/*.conf", "/etc/sudoers" };
	for (size_t i = 0; i + 1 < LEN(envf); i++) {
		glob_t g2;
		intr_R(p, sizeof p, envf[i]);
		if (glob(p, 0, NULL, &g2)) continue;
		for (size_t j = 0; j < g2.gl_pathc; j++) {
			char *t = intr_slurp_max(g2.gl_pathv[j], 256 * 1024, NULL);
			if (!t) continue;
			for (char *l = t; *l; ) {
				char *nl = strchr(l, '\n');
				if (nl) *nl = 0;
				char *s = l;
				while (*s == ' ' || *s == '\t') s++;
				if (*s != '#' && (strstr(s, "LD_PRELOAD") || strstr(s, "LD_LIBRARY_PATH") || strstr(s, "LD_AUDIT"))) {
					const char *v = strchr(s, '=');
					char val[260] = "";
					if (v) snprintf(val, sizeof val, "%s", v + 1);
					intr_trim(val);
					int benign = val[0] && intr_benign_preload(val);
					if (!benign && val[0]) {
						IFind *f = intr_add(c->out, "intr.ldenv", IC_PERSIST, DR_SEV_HIGH, 60);
						intr_set_title(f, _("系統環境設定了 %s"), strstr(s, "LD_PRELOAD") ? "LD_PRELOAD" : strstr(s, "LD_AUDIT") ? "LD_AUDIT" : "LD_LIBRARY_PATH");
						snprintf(f->why, sizeof f->why, "%s", _("透過環境變數讓程式先載入指定的函式庫，是 rootkit 與函式庫劫持的常見手法。"));
						intr_add_evidence(f, "%s：%.200s", D(c, g2.gl_pathv[j]), s);
						snprintf(f->advice, sizeof f->advice, "%s", _("確認這是你設的；不是的話請移除並檢查函式庫。"));
						snprintf(f->fp, sizeof f->fp, "%s", _("某些開發環境、遊戲平台、除錯工具會設。"));
						intr_set_subject(f, D(c, g2.gl_pathv[j]), 1);
						f->when = intr_mtime(g2.gl_pathv[j]);
						break;
					}
				}
				if (!nl) break;
				l = nl + 1;
			}
			free(t);
		}
		globfree(&g2);
	}
}

/* ---------------------------------------------------------------- PAM */

static int pam_dirs(char (*out)[INTR_PATH])
{
	static const char *d[] = { "/lib/security", "/lib64/security", "/usr/lib/security", "/usr/lib64/security", "/lib/x86_64-linux-gnu/security", "/lib/aarch64-linux-gnu/security", "/usr/lib/x86_64-linux-gnu/security", "/usr/lib/aarch64-linux-gnu/security" };
	for (size_t i = 0; i < LEN(d); i++) snprintf(out[i], INTR_PATH, "%s", d[i]);
	return (int)LEN(d);
}

static int pam_line_cb(const char *line, void *ud)
{
	ICtx *c = ud;
	char l[600];
	snprintf(l, sizeof l, "%s", line);
	intr_trim(l);
	if (!l[0] || l[0] == '#' || l[0] == '@') return 0;
	char type[24], ctl[120], mod[300];
	int k = 0;
	const char *p = l;
	/* control 可能是 [success=1 default=ignore] */
	if (sscanf(p, "%23s%n", type, &k) != 1) return 0;
	p += k;
	while (*p == ' ' || *p == '\t') p++;
	if (*p == '[') { const char *e = strchr(p, ']'); if (!e) return 0; snprintf(ctl, sizeof ctl, "%.*s", (int)(e - p + 1), p); p = e + 1; }
	else { if (sscanf(p, "%119s%n", ctl, &k) != 1) return 0; p += k; }
	if (sscanf(p, "%299s", mod) != 1) return 0;
	int is_auth = !strcmp(type, "auth") || !strcmp(type, "-auth");
	if (strstr(mod, "pam_permit") && is_auth && (strstr(ctl, "sufficient") || strstr(ctl, "success=") || strstr(ctl, "done") || strstr(ctl, "ok"))) {
		IFind *f = intr_add(c->out, "intr.pam.permit", IC_PERSIST, DR_SEV_CRIT, 80);
		intr_set_title(f, "%s", _("PAM 驗證規則裡有「直接放行」：任何人都可能不用密碼通過"));
		snprintf(f->why, sizeof f->why, "%s", _("pam_permit 加上 sufficient 的意思是「只要走到這一行就算驗證成功」。這是把登入、sudo 或 su 變成免密碼的常見後門。"));
		intr_add_evidence(f, "%.250s", l);
		snprintf(f->advice, sizeof f->advice, "%s", _("別直接修改；先保存證據並斷網。這種設定幾乎不會是正常的。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("極少數特殊的單機展示或自動化環境會這樣設。"));
		intr_set_subject(f, l, 0);
		return 0;
	}
	if (strstr(mod, "pam_exec")) {
		char tok[300];
		if (path_risk(l, tok, sizeof tok) == 2 || intr_susp_line(l)) {
			IFind *f = intr_add(c->out, "intr.pam.exec", IC_PERSIST, DR_SEV_HIGH, 70);
			intr_set_title(f, "%s", _("PAM 規則會在驗證時執行可疑的程式"));
			snprintf(f->why, sizeof f->why, "%s", _("pam_exec 能在你每次登入、sudo 時執行任何程式，這是竊取密碼的後門手法。"));
			intr_add_evidence(f, "%.250s", l);
			snprintf(f->advice, sizeof f->advice, "%s", _("確認這條規則是你設的；不是的話請保存證據並移除。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("有些環境用 pam_exec 做稽核或掛載家目錄。"));
			intr_set_subject(f, l, 0);
		}
	}
	if (mod[0] == '/' && !intr_starts(mod, "/lib") && !intr_starts(mod, "/usr/lib")) {
		IFind *f = intr_add(c->out, "intr.pam.path", IC_PERSIST, DR_SEV_HIGH, 65);
		intr_set_title(f, _("PAM 規則載入了系統目錄以外的模組：%s"), mod);
		snprintf(f->why, sizeof f->why, "%s", _("PAM 模組正常放在系統的 security 資料夾；指到別處的模組可能是偷密碼或繞過驗證的後門。"));
		intr_add_evidence(f, "%.250s", l);
		snprintf(f->advice, sizeof f->advice, "%s", _("確認這個模組是你裝的；不是的話請保存證據。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("企業的單一登入軟體有時把模組放在 /opt。"));
		intr_set_subject(f, l, 0);
	}
	return 0;
}

static void check_pam(ICtx *c)
{
	char p[INTR_PATH];
	glob_t g;
	intr_R(p, sizeof p, "/etc/pam.d/*");
	if (glob(p, 0, NULL, &g) == 0) { for (size_t i = 0; i < g.gl_pathc && i < 300; i++) intr_each_line(g.gl_pathv[i], 64 * 1024, pam_line_cb, c); globfree(&g); }
	/* 不屬於套件的 pam_*.so */
	char dirs[8][INTR_PATH];
	int nd = pam_dirs(dirs);
	for (int i = 0; i < nd; i++) {
		char full[INTR_PATH];
		intr_R(full, sizeof full, dirs[i]);
		DIR *d = opendir(full);
		if (!d) continue;
		struct dirent *e;
		while ((e = readdir(d))) {
			if (!intr_ends(e->d_name, ".so")) continue;
			char f[INTR_PATH + 300], disp[INTR_PATH + 300];
			snprintf(f, sizeof f, "%s/%s", full, e->d_name);
			snprintf(disp, sizeof disp, "%s/%s", dirs[i], e->d_name);
			struct stat st;
			if (lstat(f, &st) || !S_ISREG(st.st_mode)) continue;
			c->nfiles++;
			if (c->pkg && intr_pkg_owned(c->pkg, disp) == 0) {
				IFind *fd = intr_add(c->out, "intr.pam.module", IC_PERSIST, DR_SEV_HIGH, 60);
				intr_set_title(fd, _("PAM 模組「%s」不屬於任何套件"), e->d_name);
				snprintf(fd->why, sizeof fd->why, "%s", _("PAM 模組能看到你輸入的每一個密碼，也能決定誰通過驗證；不是套件裝進來的模組，是後門的常見形式。"));
				intr_add_evidence(fd, "%s", disp);
				snprintf(fd->advice, sizeof fd->advice, "%s", _("確認它是你自己編譯或公司提供的；不是的話請保存證據並用乾淨環境檢查。"));
				snprintf(fd->fp, sizeof fd->fp, "%s", _("自己編譯安裝的驗證模組（例如公司內部的單一登入）會出現。"));
				intr_set_subject(fd, disp, 1);
				fd->when = st.st_mtime;
			}
		}
		closedir(d);
	}
}

/* ---------------------------------------------------------------- sudoers（需要管理員權限） */

static void check_sudoers(ICtx *c)
{
	char p[INTR_PATH];
	glob_t g;
	int read_any = 0, denied = 0;
	const char *pats[] = { "/etc/sudoers", "/etc/sudoers.d/*" };
	const char *items[256];
	int ni = 0;
	static char pool[256][300];
	int have_base = intr_base_has("sudo");
	for (int k = 0; k < 2; k++) {
		intr_R(p, sizeof p, pats[k]);
		if (glob(p, 0, NULL, &g)) continue;
		for (size_t i = 0; i < g.gl_pathc; i++) {
			struct stat st;
			if (stat(g.gl_pathv[i], &st) || !S_ISREG(st.st_mode)) continue;
			if (access(g.gl_pathv[i], R_OK)) { denied++; continue; }
			read_any = 1;
			char *t = intr_slurp_max(g.gl_pathv[i], 256 * 1024, NULL);
			if (!t) continue;
			for (char *l = t; *l; ) {
				char *nl = strchr(l, '\n');
				if (nl) *nl = 0;
				char ln[300];
				snprintf(ln, sizeof ln, "%.290s", l);
				intr_trim(ln);
				int bad_env = ln[0] != '#' && (strstr(ln, "env_keep") && (strstr(ln, "LD_PRELOAD") || strstr(ln, "LD_LIBRARY_PATH")));
				if (ln[0] && ln[0] != '#' && (strstr(ln, "NOPASSWD") || strstr(ln, "!authenticate") || bad_env)) {
					char item[320];
					snprintf(item, sizeof item, "%s|%s", intr_base(g.gl_pathv[i]), ln);
					if (ni < 256) { snprintf(pool[ni], sizeof pool[0], "%s", item); items[ni] = pool[ni]; ni++; }
					int all_all = !strncmp(ln, "ALL", 3) || !strncmp(ln, "%", 1) ? 0 : 0;
					(void)all_all;
					int everyone = !strncmp(ln, "ALL ", 4) && strstr(ln, "NOPASSWD") && strstr(ln, "ALL");
					int known = intr_base_contains("sudo", item);
					if (bad_env || everyone || (have_base && !known)) {
						IFind *f = intr_add(c->out, bad_env ? "intr.sudo.env" : "intr.sudo.nopasswd", IC_PERSIST, bad_env || everyone ? DR_SEV_HIGH : DR_SEV_MED, bad_env ? 70 : everyone ? 75 : 50);
						intr_set_title(f, "%s", bad_env ? _("sudo 設定讓 LD_PRELOAD 傳進特權指令（可用來提權）") : everyone ? _("sudoers 讓「所有人」不用密碼就能 sudo") : _("sudoers 新增了免密碼 sudo 的規則"));
						snprintf(f->why, sizeof f->why, "%s", _("免密碼 sudo 代表一旦有人進入你的帳號，就能直接取得 root，不會再被擋下。"));
						intr_add_evidence(f, "%s（%s）", ln, D(c, g.gl_pathv[i]));
						snprintf(f->advice, sizeof f->advice, "%s", _("確認是你設的；不是的話請保存證據，並用 visudo 移除。"));
						snprintf(f->fp, sizeof f->fp, "%s", _("雲端主機（cloud-init）、自動化部署會設免密碼 sudo。"));
						intr_set_subject(f, item, 0);
						f->when = st.st_mtime;
					}
				}
				if (!nl) break;
				l = nl + 1;
			}
			free(t);
		}
		globfree(&g);
	}
	if (denied && !read_any) { c->skipped++; snprintf(c->skip_why, sizeof c->skip_why, "%s", _("sudoers 需要管理員權限才讀得到")); }
	if (read_any && !c->o->no_baseline_write && !have_base) intr_base_save("sudo", items, ni);
}

/* ---------------------------------------------------------------- authorized_keys */

static void fingerprint(const char *b64, char *out, size_t n)
{
	unsigned char blob[2048];
	int bl = intr_b64_decode(b64, strlen(b64), blob, sizeof blob);
	out[0] = 0;
	if (bl <= 0) return;
	ISha s;
	unsigned char h[32];
	intr_sha_init(&s); intr_sha_add(&s, blob, (size_t)bl); intr_sha_end(&s, h);
	static const char *b = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	char enc[64];
	int o = 0;
	for (int i = 0; i < 32; i += 3) {
		unsigned v = (unsigned)h[i] << 16 | (i + 1 < 32 ? (unsigned)h[i + 1] << 8 : 0) | (i + 2 < 32 ? h[i + 2] : 0u);
		enc[o++] = b[v >> 18 & 63]; enc[o++] = b[v >> 12 & 63];
		if (i + 1 < 32) enc[o++] = b[v >> 6 & 63];
		if (i + 2 < 32) enc[o++] = b[v & 63];
	}
	enc[o] = 0;
	snprintf(out, n, "SHA256:%s", enc);
}

static void check_keys(ICtx *c)
{
	IUser us[128];
	int nu = load_users(us, 128), unread = 0;
	int have_base = intr_base_has("keys");
	static char pool[512][200];
	const char *items[512];
	int ni = 0;
	int ncurrent = 0;
	char myhome[INTR_PATH] = "";
	{ const char *h = getenv("HOME"); if (h) snprintf(myhome, sizeof myhome, "%s", h); }
	for (int k = 0; k < nu; k++) {
		if (!us[k].home[0] || us[k].home[0] != '/') continue;
		if (us[k].uid != 0 && (us[k].uid < 1000 && !is_login_shell(us[k].shell))) continue;
		int duph = 0;
		for (int q = 0; q < k; q++) if (!strcmp(us[q].home, us[k].home)) duph = 1;
		if (duph) continue;
		static const char *names[] = { "/.ssh/authorized_keys", "/.ssh/authorized_keys2" };
		for (size_t nm = 0; nm < LEN(names); nm++) {
			char path[INTR_PATH + 40];
			snprintf(path, sizeof path, "%s%s%s", dr_root(), us[k].home, names[nm]);
			struct stat st;
			if (stat(path, &st) || !S_ISREG(st.st_mode)) continue;
			if (access(path, R_OK)) { unread++; continue; }
			char *t = intr_slurp_max(path, 256 * 1024, NULL);
			if (!t) continue;
			c->nfiles++;
			/* 檔案權限：別人可以寫 */
			if (st.st_mode & 0022) {
				IFind *f = intr_add(c->out, "intr.keys.perm", IC_PERSIST, DR_SEV_MED, 70);
				intr_set_title(f, _("%s 的 authorized_keys 別人也能寫入"), us[k].name);
				snprintf(f->why, sizeof f->why, "%s", _("任何能寫入這個檔案的人都能替自己加登入金鑰，等於拿到這個帳號。"));
				intr_add_evidence(f, "%s（%o）", D(c, path), (unsigned)(st.st_mode & 0777));
				snprintf(f->advice, sizeof f->advice, "%s", _("改成只有擁有者能寫：chmod 600 authorized_keys，並檢查裡面有沒有不認得的金鑰。"));
				intr_set_subject(f, D(c, path), 1);
			}
			for (char *l = t; *l; ) {
				char *nl = strchr(l, '\n');
				if (nl) *nl = 0;
				char ln[4096];
				snprintf(ln, sizeof ln, "%s", l);
				intr_trim(ln);
				if (ln[0] && ln[0] != '#') {
					/* 找到金鑰類型欄位：選項可能含空白（在引號裡），逐字解析 */
					char opts[1024] = "";
					const char *p = ln;
					int inq = 0;
					const char *q = p;
					while (*q) { if (*q == '"') inq = !inq; if ((*q == ' ' || *q == '\t') && !inq) break; q++; }
					char first[64];
					snprintf(first, sizeof first, "%.*s", (int)(q - p < 63 ? q - p : 63), p);
					int has_type = !strncmp(first, "ssh-", 4) || !strncmp(first, "ecdsa-", 6) || !strncmp(first, "sk-", 3);
					if (!has_type) { snprintf(opts, sizeof opts, "%.*s", (int)(q - p < 1023 ? q - p : 1023), p); p = q; while (*p == ' ' || *p == '\t') p++; }
					char type[48] = "", b64[2048] = "", com[100] = "";
					sscanf(p, "%47s %2047s %99[^\n]", type, b64, com);
					char fp[80];
					fingerprint(b64, fp, sizeof fp);
					ncurrent++;
					char item[200];
					snprintf(item, sizeof item, "%s|%s", us[k].name, fp[0] ? fp : "?");
					if (ni < 512) { snprintf(pool[ni], sizeof pool[0], "%s", item); items[ni] = pool[ni]; ni++; }
					int known = intr_base_contains("keys", item);
					int cmd = opts[0] && (strstr(opts, "command=") != NULL);
					const ISuspRule *sr = opts[0] ? intr_susp_line(opts) : NULL;
					char optok[300];
					int pr = opts[0] ? path_risk(opts, optok, sizeof optok) : 0;
					int env = opts[0] && strstr(opts, "environment=");
					int mine = myhome[0] && !strcmp(myhome, us[k].home);
					if (sr || (cmd && pr) || env) {
						IFind *f = intr_add(c->out, "intr.keys.command", IC_PERSIST, DR_SEV_HIGH, sr ? 75 : 65);
						intr_set_title(f, env ? _("%s 的 SSH 金鑰帶有 environment= 選項（可用來載入惡意函式庫）") : _("%s 的 SSH 金鑰帶有可疑的 command= 前綴"), us[k].name);
						snprintf(f->why, sizeof f->why, "%s", _("金鑰前面的選項可以在登入時強制執行指令；攻擊者用它在登入時啟動後門。"));
						intr_add_evidence(f, "%s（%s）", D(c, path), fp);
						intr_add_evidence(f, "%.220s", opts);
						snprintf(f->advice, sizeof f->advice, "%s", _("確認這把金鑰是你加的；不是的話請保存證據並刪掉那一行。"));
						snprintf(f->fp, sizeof f->fp, "%s", _("備份工具（borg、rsync）與 git-shell 會合法地使用 command=。"));
						intr_set_subject(f, item, 0);
					} else if (cmd && have_base && !known) {
						IFind *f = intr_add(c->out, "intr.keys.command", IC_PERSIST, DR_SEV_LOW, 35);
						intr_set_title(f, _("%s 新增了帶 command= 限制的 SSH 金鑰"), us[k].name);
						snprintf(f->why, sizeof f->why, "%s", _("帶 command= 的金鑰只能執行指定指令，通常是備份或自動化用；仍要確認是你加的。"));
						intr_add_evidence(f, "%s（%s）", D(c, path), fp);
						snprintf(f->advice, sizeof f->advice, "%s", _("確認是你加的。"));
						intr_set_subject(f, item, 0);
					}
					if (have_base && !known) {
						IFind *f = intr_add(c->out, "intr.keys.new", IC_PERSIST, us[k].uid == 0 ? DR_SEV_HIGH : DR_SEV_MED, 60);
						intr_set_title(f, us[k].uid == 0 ? _("root 新增了一把 SSH 登入金鑰") : _("%s 新增了一把 SSH 登入金鑰"), us[k].name);
						snprintf(f->why, sizeof f->why, "%s", _("有了金鑰，持有的人不用密碼就能登入這個帳號，而且重設密碼也擋不住；這是攻擊者最常留下的後門之一。"));
						intr_add_evidence(f, "%s %s %s", D(c, path), type, fp);
						if (com[0]) intr_add_evidence(f, "%s：%.60s", _("註解"), com);
						snprintf(f->advice, sizeof f->advice, "%s", _("確認是你自己加的；不是的話刪掉那一行，並檢查有沒有被入侵。"));
						snprintf(f->fp, sizeof f->fp, "%s", _("你自己換電腦、加了新裝置的金鑰時會出現。"));
						intr_set_subject(f, item, 0);
						f->when = st.st_mtime;
						snprintf(f->user, sizeof f->user, "%s", us[k].name);
						if (mine) snprintf(f->dup_of, sizeof f->dup_of, "%s", "sec.keys.new");
					}
				}
				if (!nl) break;
				l = nl + 1;
			}
			free(t);
		}
	}
	if (unread) { c->skipped++; snprintf(c->skip_why, sizeof c->skip_why, "%s", _("其他使用者與 root 的 authorized_keys 需要管理員權限才讀得到")); }
	if (!c->o->no_baseline_write && !have_base && !unread) intr_base_save("keys", items, ni);
	else if (!c->o->no_baseline_write && !have_base && c->o->admin) intr_base_save("keys", items, ni);
}

/* ---------------------------------------------------------------- 帳號與群組 */

static void check_accounts(ICtx *c)
{
	IUser us[256];
	int nu = load_users(us, 256);
	int have_base = intr_base_has("accounts");
	static char pool[256][120];
	const char *items[256];
	int ni = 0;
	for (int i = 0; i < nu; i++) {
		const IUser *u = &us[i];
		snprintf(pool[ni], sizeof pool[0], "%s:%d", u->name, u->uid);
		items[ni] = pool[ni]; ni++;
		int known = intr_base_contains("accounts", pool[ni - 1]);
		if (u->uid == 0 && strcmp(u->name, "root")) {
			IFind *f = intr_add(c->out, "intr.acct.uid0", IC_PERSIST, DR_SEV_CRIT, 90);
			intr_set_title(f, _("帳號「%s」的 UID 是 0（等於 root）"), u->name);
			snprintf(f->why, sizeof f->why, "%s", _("UID 0 就是系統管理員。除了 root 以外，正常系統不會有第二個 UID 0 的帳號；這是常見的後門帳號。"));
			intr_add_evidence(f, "/etc/passwd：%s uid=0 shell=%s", u->name, u->shell);
			snprintf(f->advice, sizeof f->advice, "%s", _("先保存證據、斷開網路，再用外部乾淨的環境處理；不要直接刪除帳號。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("極少數舊系統刻意設了 toor 這類備用帳號；你確定是你設的才標為正常。"));
			intr_set_subject(f, pool[ni - 1], 0);
			snprintf(f->user, sizeof f->user, "%s", u->name);
			char p[INTR_PATH];
			f->when = intr_mtime(intr_R(p, sizeof p, "/etc/passwd"));
			continue;
		}
		if (u->uid > 0 && u->uid < 1000 && is_login_shell(u->shell) && strcmp(u->name, "sync")) {
			/* 系統帳號卻有登入 shell：Debian 的 sync、Fedora 的 halt 等已排除 */
			if (!(!strcmp(u->name, "postgres") || !strcmp(u->name, "git") || !strcmp(u->name, "oracle") || !strcmp(u->name, "mysql") || !strcmp(u->name, "nobody") || !strcmp(u->name, "pi")) || (have_base && !known)) {
				IFind *f = intr_add(c->out, "intr.acct.sysshell", IC_PERSIST, have_base && !known ? DR_SEV_MED : DR_SEV_LOW, have_base && !known ? 55 : 35);
				intr_set_title(f, _("系統帳號「%s」有可以登入的 shell（%s）"), u->name, u->shell);
				snprintf(f->why, sizeof f->why, "%s", _("系統帳號（UID 小於 1000）通常是 nologin：只給服務用，不能登入。有登入 shell 的系統帳號可能是攻擊者新增的後門。"));
				intr_add_evidence(f, "/etc/passwd：%s uid=%d shell=%s", u->name, u->uid, u->shell);
				snprintf(f->advice, sizeof f->advice, "%s", _("確認這個帳號是你（或某個服務的安裝說明）建立的；不是的話請保存證據。"));
				snprintf(f->fp, sizeof f->fp, "%s", _("資料庫、git 伺服器等服務有時刻意給系統帳號 shell。"));
				intr_set_subject(f, pool[ni - 1], 0);
				snprintf(f->user, sizeof f->user, "%s", u->name);
			}
		}
		if (have_base && !known && u->uid >= 1000) {
			IFind *f = intr_add(c->out, "intr.acct.new", IC_PERSIST, DR_SEV_MED, 50);
			intr_set_title(f, _("新增了使用者帳號：%s"), u->name);
			snprintf(f->why, sizeof f->why, "%s", _("入侵者常新增一個帳號當作之後回來的入口。如果你沒有新增過帳號，請確認。"));
			intr_add_evidence(f, "/etc/passwd：%s uid=%d home=%s shell=%s", u->name, u->uid, u->home, u->shell);
			snprintf(f->advice, sizeof f->advice, "%s", _("確認是你或家人新增的；不是的話請保存證據，並看日誌檢視器裡這個帳號被建立的時間。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("你自己新增使用者、或安裝了會建立帳號的軟體都會這樣。"));
			intr_set_subject(f, pool[ni - 1], 0);
			snprintf(f->user, sizeof f->user, "%s", u->name);
			char p[INTR_PATH];
			f->when = intr_mtime(intr_R(p, sizeof p, "/etc/passwd"));
		}
	}
	/* /etc/passwd 的密碼欄是空的（不是 x）：沒有密碼就能登入 */
	{
		char p[INTR_PATH];
		char *t = intr_slurp_max(intr_R(p, sizeof p, "/etc/passwd"), 1 << 20, NULL);
		for (char *l = t; t && *l; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			char name[48] = "", pw[8] = "";
			const char *c1 = strchr(l, ':');
			const char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
			int havepw = c1 && c2;
			if (havepw) { snprintf(name, sizeof name, "%.*s", (int)(c1 - l < 47 ? c1 - l : 47), l); snprintf(pw, sizeof pw, "%.*s", (int)(c2 - c1 - 1 < 7 ? c2 - c1 - 1 : 7), c1 + 1); }
			if (havepw && name[0] && strcmp(pw, "x") && strcmp(pw, "*") && strcmp(pw, "!")) {
				IFind *f = intr_add(c->out, "intr.acct.passwdfield", IC_PERSIST, DR_SEV_HIGH, 80);
				intr_set_title(f, pw[0] ? _("帳號「%s」的密碼欄寫在 /etc/passwd 裡（不是 x）") : _("帳號「%s」在 /etc/passwd 的密碼欄是空的（沒有密碼就能登入）"), name);
				snprintf(f->why, sizeof f->why, "%s", _("現代系統的密碼雜湊放在 /etc/shadow，passwd 的密碼欄應該是 x。不是 x 可能代表這個帳號沒有密碼或是手動寫入的。"));
				intr_add_evidence(f, "/etc/passwd：%s（密碼欄不是 x）", name);
				snprintf(f->advice, sizeof f->advice, "%s", _("請保存證據並確認帳號來源。"));
				intr_set_subject(f, name, 0);
			}
			if (!nl) break;
			l = nl + 1;
		}
		free(t);
	}
	if (!c->o->no_baseline_write && !have_base) intr_base_save("accounts", items, ni);
	/* sudo／wheel／admin 群組新成員 */
	{
		char p[INTR_PATH];
		char *t = intr_slurp_max(intr_R(p, sizeof p, "/etc/group"), 1 << 20, NULL);
		static char gpool[256][120];
		const char *gitems[256];
		int gn = 0, have_gb = intr_base_has("groups");
		for (char *l = t; t && *l; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			char gname[48], members[512] = "";
			if (sscanf(l, "%47[^:]:%*[^:]:%*[^:]:%511[^\n]", gname, members) >= 1 && (!strcmp(gname, "sudo") || !strcmp(gname, "wheel") || !strcmp(gname, "admin") || !strcmp(gname, "root") || !strcmp(gname, "docker") || !strcmp(gname, "disk"))) {
				for (char *sp = NULL, *m = strtok_r(members, ",", &sp); m; m = strtok_r(NULL, ",", &sp)) {
					if (gn < 256) { snprintf(gpool[gn], sizeof gpool[0], "%s:%s", gname, m); gitems[gn] = gpool[gn]; gn++; }
					if (have_gb && !intr_base_contains("groups", gpool[gn - 1])) {
						IFind *f = intr_add(c->out, "intr.group.new", IC_PERSIST, DR_SEV_MED, 55);
						intr_set_title(f, _("使用者「%s」被加進了特權群組「%s」"), m, gname);
						snprintf(f->why, sizeof f->why, "%s", _("sudo、wheel、admin、docker、disk 群組的成員幾乎等於 root；入侵者常把自己的帳號加進去。"));
						intr_add_evidence(f, "/etc/group：%s 的成員包含 %s", gname, m);
						snprintf(f->advice, sizeof f->advice, "%s", _("確認是你加的；不是的話請保存證據。"));
						snprintf(f->fp, sizeof f->fp, "%s", _("你自己讓某位使用者能用 sudo 或 docker 時會出現。"));
						intr_set_subject(f, gpool[gn - 1], 0);
						snprintf(f->user, sizeof f->user, "%s", m);
					}
				}
			}
			if (!nl) break;
			l = nl + 1;
		}
		free(t);
		if (!c->o->no_baseline_write && !have_gb) intr_base_save("groups", gitems, gn);
	}
}

/* ---------------------------------------------------------------- sshd 設定 */

static const char *kw_val(const char *l, const char *key)
{
	size_t kl = strlen(key);
	if (strncasecmp(l, key, kl) || (l[kl] != ' ' && l[kl] != '\t' && l[kl] != '=')) return NULL;
	const char *v = l + kl;
	while (*v == ' ' || *v == '\t' || *v == '=') v++;
	return v;
}

typedef struct { ICtx *c; const char *file; int in_match; char match[120]; time_t mt; } SshdScan;

static int sshd_cb(const char *line, void *ud)
{
	SshdScan *s = ud;
	ICtx *c = s->c;
	char l[600];
	snprintf(l, sizeof l, "%s", line);
	intr_trim(l);
	if (!l[0] || l[0] == '#') return 0;
	const char *v;
	if ((v = kw_val(l, "Match"))) { s->in_match = 1; snprintf(s->match, sizeof s->match, "%.110s", v); return 0; }
	int recent = s->mt > 0 && c->now - s->mt < (time_t)c->o->days * DR_DAY;
	if ((v = kw_val(l, "AuthorizedKeysFile"))) {
		char vv[300];
		snprintf(vv, sizeof vv, "%s", v);
		int weird = 0;
		for (char *sp = NULL, *w = strtok_r(vv, " \t", &sp); w; w = strtok_r(NULL, " \t", &sp))
			if (intr_is_tmpdir(w) || strstr(w, "/.") || (w[0] == '/' && !intr_starts(w, "/etc/ssh/") && !intr_starts(w, "/var/lib/") && !intr_starts(w, "/etc/"))) weird = 1;
		if (weird) {
			IFind *f = intr_add(c->out, "intr.sshd.keysfile", IC_PERSIST, DR_SEV_HIGH, 70);
			intr_set_title(f, _("sshd 的 AuthorizedKeysFile 指到不尋常的位置：%s"), v);
			snprintf(f->why, sizeof f->why, "%s", _("sshd 會讀這個位置的金鑰決定誰能登入；指到隱藏或暫存位置，是讓後門金鑰躲過你檢查 ~/.ssh 的手法。"));
			intr_add_evidence(f, "%s：%s", D(c, s->file), l);
			snprintf(f->advice, sizeof f->advice, "%s", _("確認這是你設的；不是的話請保存證據並檢查那個位置的金鑰檔。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("集中管理金鑰的環境會把它設到 /etc/ssh/authorized_keys/%u。"));
			intr_set_subject(f, l, 0);
			f->when = s->mt;
		}
	} else if ((v = kw_val(l, "AuthorizedKeysCommand")) && strcasecmp(v, "none")) {
		IFind *f = intr_add(c->out, "intr.sshd.keyscmd", IC_PERSIST, DR_SEV_MED, 55);
		intr_set_title(f, _("sshd 設了 AuthorizedKeysCommand：%s"), v);
		snprintf(f->why, sizeof f->why, "%s", _("sshd 會執行這個指令來決定誰能登入；被改過的話，等於把登入權交給那個程式。"));
		intr_add_evidence(f, "%s：%s", D(c, s->file), l);
		snprintf(f->advice, sizeof f->advice, "%s", _("確認這是你（或你的目錄服務，如 SSSD）設的。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("使用 SSSD、FreeIPA、AWS 等單一登入的機器會設。"));
		intr_set_subject(f, l, 0);
	} else if (((v = kw_val(l, "PermitEmptyPasswords")) && !strcasecmp(v, "yes")) ) {
		IFind *f = intr_add(c->out, "intr.sshd.empty", IC_PERSIST, DR_SEV_HIGH, 75);
		intr_set_title(f, "%s", _("sshd 允許空白密碼登入"));
		snprintf(f->why, sizeof f->why, "%s", _("允許空白密碼，沒設密碼的帳號可以直接從網路登入。"));
		intr_add_evidence(f, "%s：%s%s%s", D(c, s->file), l, s->in_match ? "（Match " : "", s->in_match ? s->match : "");
		snprintf(f->advice, sizeof f->advice, "%s", _("改成 no，並確認每個帳號都有密碼。"));
		intr_set_subject(f, l, 0);
	} else if (s->in_match && ((v = kw_val(l, "ForceCommand")) || ((v = kw_val(l, "PermitRootLogin")) && !strcasecmp(v, "yes")) || ((v = kw_val(l, "PasswordAuthentication")) && !strcasecmp(v, "yes")))) {
		IFind *f = intr_add(c->out, "intr.sshd.match", IC_PERSIST, DR_SEV_MED, 45);
		intr_set_title(f, _("sshd 的 Match 區塊對特定使用者或位址放寬了設定：%s"), l);
		snprintf(f->why, sizeof f->why, "%s", _("Match 區塊只對符合條件的人生效，容易被忽略；攻擊者會用它替自己的來源位址開後門，同時讓全域設定看起來很安全。"));
		intr_add_evidence(f, "%s：Match %s → %s", D(c, s->file), s->match, l);
		snprintf(f->advice, sizeof f->advice, "%s", _("確認這個例外是你設的；不是的話請保存證據。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("管理者常用 Match 對內網位址允許密碼登入，或對 sftp 使用者設 ForceCommand。"));
		intr_set_subject(f, l, 0);
	} else if (recent && ((v = kw_val(l, "PermitRootLogin")) && !strcasecmp(v, "yes")) && !s->in_match) {
		IFind *f = intr_add(c->out, "intr.sshd.recent", IC_PERSIST, DR_SEV_LOW, 40);
		intr_set_title(f, "%s", _("sshd 設定最近被改過，而且允許 root 直接登入"));
		snprintf(f->why, sizeof f->why, "%s", _("允許 root 從網路用密碼登入，是暴力破解的主要目標。設定檔最近才被改，要確認是你改的。"));
		intr_add_evidence(f, "%s：%s", D(c, s->file), l);
		snprintf(f->advice, sizeof f->advice, "%s", _("如果不需要，改成 PermitRootLogin no（或 prohibit-password）。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("雲端主機的映像常預設如此；是你自己改的就標為正常。"));
		intr_set_subject(f, l, 0);
		f->when = s->mt;
	}
	return 0;
}

static void check_sshd(ICtx *c)
{
	char p[INTR_PATH];
	SshdScan s = { .c = c };
	intr_R(p, sizeof p, "/etc/ssh/sshd_config");
	s.file = p; s.mt = intr_mtime(p);
	intr_each_line(p, 256 * 1024, sshd_cb, &s);
	glob_t g;
	char gp[INTR_PATH];
	intr_R(gp, sizeof gp, "/etc/ssh/sshd_config.d/*.conf");
	if (glob(gp, 0, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc && i < 50; i++) {
			SshdScan s2 = { .c = c, .file = g.gl_pathv[i], .mt = intr_mtime(g.gl_pathv[i]) };
			intr_each_line(g.gl_pathv[i], 256 * 1024, sshd_cb, &s2);
		}
		globfree(&g);
	}
}

/* ---------------------------------------------------------------- XDG autostart 與桌面啟動項 */

static int desktop_cb(const char *line, void *ud)
{
	SuspScan *s = ud;
	if (strncmp(line, "Exec=", 5) && strncmp(line, "TryExec=", 8)) return 0;
	const char *v = strchr(line, '=') + 1;
	char tok[320];
	const ISuspRule *r = intr_susp_line(v);
	int pr = path_risk(v, tok, sizeof tok);
	if (!r && !pr) return 0;
	s->found++;
	s->nlines = pr;
	if (r && (!s->best || r->sev > s->best->sev)) s->best = r;
	snprintf(s->ev, sizeof s->ev, "%.300s", line);
	return 0;
}

static void check_autostart(ICtx *c)
{
	IUser us[128];
	int nu = load_users(us, 128);
	char dirs[130][INTR_PATH];
	int nd = 0;
	snprintf(dirs[nd++], INTR_PATH, "%s/etc/xdg/autostart", dr_root());
	for (int k = 0; k < nu && nd < 129; k++) {
		if (!us[k].home[0] || us[k].home[0] != '/' || (us[k].uid != 0 && us[k].uid < 1000) || us[k].uid >= 60000) continue;
		snprintf(dirs[nd++], INTR_PATH, "%s%s/.config/autostart", dr_root(), us[k].home);
	}
	for (int i = 0; i < nd; i++) {
		DIR *d = opendir(dirs[i]);
		struct dirent *e;
		while (d && (e = readdir(d))) {
			if (!intr_ends(e->d_name, ".desktop")) continue;
			char f[INTR_PATH + 300];
			snprintf(f, sizeof f, "%s/%s", dirs[i], e->d_name);
			SuspScan s = { .c = c };
			intr_each_line(f, 64 * 1024, desktop_cb, &s);
			c->nfiles++;
			if (s.found) {
				int sev = s.best ? s.best->sev : (s.nlines == 2 ? DR_SEV_HIGH : DR_SEV_MED);
				IFind *fd = intr_add(c->out, "intr.autostart", IC_PERSIST, sev, s.best ? s.best->conf : (s.nlines == 2 ? 70 : 45));
				intr_set_title(fd, _("登入時自動啟動的項目「%s」有可疑的啟動指令"), e->d_name);
				snprintf(fd->why, sizeof fd->why, "%s", _("桌面登入時會自動執行這些項目；惡意程式常用它在你登入後啟動。"));
				intr_add_evidence(fd, "%s", D(c, f));
				intr_add_evidence(fd, "%s", s.ev);
				snprintf(fd->advice, sizeof fd->advice, "%s", _("確認這是你或你裝的軟體建立的；不認得就先保留檔案當證據，再移除。"));
				snprintf(fd->fp, sizeof fd->fp, "%s", _("自己寫的啟動腳本放在隱藏資料夾時會出現。"));
				snprintf(fd->dup_of, sizeof fd->dup_of, "%s", "sec.autostart");
				intr_set_subject(fd, D(c, f), 1);
				fd->when = intr_mtime(f);
			}
		}
		if (d) closedir(d);
	}
}

/* ---------------------------------------------------------------- 核心模組載入設定 */

static int modconf_cb(const char *line, void *ud)
{
	ICtx *c = ud;
	char l[600];
	snprintf(l, sizeof l, "%s", line);
	intr_trim(l);
	if (!intr_starts(l, "install ")) return 0;
	const ISuspRule *r = intr_susp_line(l);
	char *cmd = l + 8;
	cmd += strcspn(cmd, " \t");
	while (*cmd == ' ' || *cmd == '\t') cmd++;
	int plain = !strncmp(cmd, "/bin/true", 9) || !strncmp(cmd, "/bin/false", 10) || !strncmp(cmd, "/usr/bin/true", 13) || !strncmp(cmd, "/usr/bin/false", 14) || strstr(cmd, "modprobe") || !strncmp(cmd, "true", 4) || !strncmp(cmd, "false", 5) || !strncmp(cmd, ":", 1);
	if (plain && !r) return 0;
	IFind *f = intr_add(c->out, "intr.modprobe.install", IC_PERSIST, r ? DR_SEV_HIGH : DR_SEV_MED, r ? 70 : 45);
	intr_set_title(f, "%s", _("modprobe 設定了「載入模組時順便執行指令」"));
	snprintf(f->why, sizeof f->why, "%s", _("install 規則會在某個模組被載入時以 root 身分執行指令；這是在開機時啟動後門的隱蔽方式。"));
	intr_add_evidence(f, "%.250s", l);
	snprintf(f->advice, sizeof f->advice, "%s", _("確認這條規則是你（或你裝的驅動）設的；不是的話請保存證據。"));
	snprintf(f->fp, sizeof f->fp, "%s", _("某些驅動套件（例如 NVIDIA、v4l2loopback 的設定）會設 install 規則。"));
	intr_set_subject(f, l, 0);
	return 0;
}

static void check_modconf(ICtx *c)
{
	static const char *pats[] = { "/etc/modprobe.d/*.conf", "/usr/lib/modprobe.d/*.conf", "/lib/modprobe.d/*.conf", "/etc/modprobe.conf" };
	for (size_t k = 0; k < LEN(pats); k++) {
		char p[INTR_PATH];
		glob_t g;
		intr_R(p, sizeof p, pats[k]);
		if (glob(p, 0, NULL, &g)) continue;
		for (size_t i = 0; i < g.gl_pathc && i < 100; i++) intr_each_line(g.gl_pathv[i], 128 * 1024, modconf_cb, c);
		globfree(&g);
	}
	/* /etc/modules、modules-load.d：載入的模組名稱交給核心檢查；這裡只看路徑形式的可疑內容 */
	scan_glob(c, "/etc/modules", "intr.modload", _("/etc/modules"), NULL, 0);
	scan_glob(c, "/etc/modules-load.d/*.conf", "intr.modload", _("modules-load.d 的設定"), NULL, 0);
}

/* ---------------------------------------------------------------- 對外 */

void intr_check_persist(ICtx *c)
{
	check_cron(c);
	check_units(c);
	check_shells(c);
	check_ldpreload(c);
	check_pam(c);
	check_sudoers(c);
	check_keys(c);
	check_accounts(c);
	check_sshd(c);
	check_autostart(c);
	check_modconf(c);
	if (!c->o->no_baseline_write && !intr_base_has("units")) intr_base_save("units", g_unit_items, g_nunit);
}
