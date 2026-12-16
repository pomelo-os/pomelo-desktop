/* SPDX-License-Identifier: GPL-3.0-or-later */
/* harden.c — 安全強化：偵測、套用、備份、還原（核心，不需要顯示器；單元測試直接編）
 *
 * 設計：
 *  - 第一層（預設就生效）是套件裝在 /etc/sysctl.d/90-pomelo-hardening.conf 的獨立設定檔，不在這裡；這裡的偵測會把它顯示成「已套用」。
 *  - 第二層（使用者同意才做）每一項都是：偵測狀態 → 套用 → 備份 → 還原。全部用獨立的 drop-in 檔，不改發行版原檔；
 *    例外是防火牆與權限（ufw／firewalld 自己會寫它們的檔、權限是 chmod），這兩類套用前先備份被動到的檔案與權限。
 *  - 套用前只寫「不存在」的檔：同名檔案已經存在（不管是不是我們放的）一律不覆蓋；使用者改過就維持他的。
 *  - 備份放在 /var/lib/pomelo-doctor/hardening/backup/<時間>-<項目>/（manifest 記錄：檔案、權限、sysctl 原值、服務狀態），
 *    index 記錄哪些項目還可以還原；還原是反向執行，使用者在套用後又改過的檔案不會被蓋掉。
 *  - 外部指令（sysctl、sshd、systemctl、ufw、firewall-cmd、套件管理員）：假根目錄（測試）時只執行 $POMELO_DOCTOR_HARDEN_BIN/名稱，
 *    沒設就一概不執行，所以測試絕對碰不到真的系統。
 *  - 套用與還原只在管理員那一份（pomelo-doctor-harden-admin，經過 pkexec）或 root 執行；偵測是唯讀的，一般使用者就能跑。 */
#include "../doctor.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>

#ifndef HARDEN_SHARE
#define HARDEN_SHARE "/usr/share/pomelo/hardening"
#endif
#define HSTATE "/var/lib/pomelo-doctor/hardening"

/* ---------------------------------------------------------------- 路徑、指令 */

static char *hp(char *buf, size_t n, const char *p) { return dr_path(buf, n, p); }
static int hexists(const char *p) { char b[600]; struct stat st; return lstat(hp(b, sizeof b, p), &st) == 0; }

static int test_mode(void) { return getenv("POMELO_DOCTOR_HARDEN_TEST") != NULL; }

/* 執行外部指令，不經 shell。回傳結束碼（找不到＝127、逾時＝124）；out 收標準輸出與錯誤（可為 NULL） */
static int hrun(const char *const *argv, char *out, size_t on, int timeout_ms)
{
	char exe[700];
	if (out && on) out[0] = 0;
	const char *bin = getenv("POMELO_DOCTOR_HARDEN_BIN");
	const char *file = argv[0];
	if (*dr_root()) {   /* 假根目錄：只准用測試指定的假指令 */
		if (!bin || !*bin) return 127;
		snprintf(exe, sizeof exe, "%s/%s", bin, argv[0]);
		if (access(exe, X_OK)) return 127;
		file = exe;
	}
	int fd[2];
	if (pipe2(fd, O_CLOEXEC)) return 127;
	pid_t p = fork();
	if (p < 0) { close(fd[0]); close(fd[1]); return 127; }
	if (p == 0) {
		int nul = open("/dev/null", O_RDWR);
		dup2(fd[1], 1);
		dup2(fd[1], 2);
		if (nul >= 0) dup2(nul, 0);
		setenv("LC_ALL", "C.UTF-8", 1);
		setenv("DEBIAN_FRONTEND", "noninteractive", 1);
		setenv("SYSTEMD_COLORS", "0", 1);
		setenv("SYSTEMD_PAGER", "", 1);
		setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
		execvp(file, (char *const *)argv);
		_exit(127);
	}
	close(fd[1]);
	size_t n = 0;
	char buf[2048];
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	int timed = 0;
	for (;;) {
		struct timespec t1;
		clock_gettime(CLOCK_MONOTONIC, &t1);
		long el = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
		if (el >= timeout_ms) { timed = 1; break; }
		fd_set rf;
		FD_ZERO(&rf);
		FD_SET(fd[0], &rf);
		struct timeval tv = { (timeout_ms - el) / 1000, ((timeout_ms - el) % 1000) * 1000 };
		int r = select(fd[0] + 1, &rf, NULL, NULL, &tv);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) { timed = 1; break; }
		ssize_t k = read(fd[0], buf, sizeof buf);
		if (k <= 0) break;
		if (out && n + (size_t)k < on) { memcpy(out + n, buf, (size_t)k); n += (size_t)k; out[n] = 0; }
	}
	close(fd[0]);
	if (timed) kill(p, SIGKILL);
	int st = 0;
	waitpid(p, &st, 0);
	if (timed) return 124;
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}
static int hrun3(const char *a, const char *b, const char *c, int to)
{
	const char *av[] = { a, b, c, NULL };
	return hrun(av, NULL, 0, to);
}

static char *hread(const char *path, size_t *len) { char b[600]; return dr_slurp(hp(b, sizeof b, path), len); }

/* ---------------------------------------------------------------- 範本與標記 */

static const char *hshare(void)
{
	const char *e = getenv("POMELO_DOCTOR_HARDEN_SHARE");
	return e && *e ? e : HARDEN_SHARE;
}
static char *htemplate(const char *name)
{
	char p[700];
	snprintf(p, sizeof p, "%s/%s", hshare(), name);
	return dr_slurp(p, NULL);
}

/* 檔案第一行是 "# pomelo-hardening: 項目 [sha=八碼]"；回傳 1＝是我們放的。sha_ok：-1 沒有 sha、1 內容沒被改、0 被改過 */
static int hmarker(const char *text, char *id, size_t n, int *sha_ok)
{
	static const char M[] = "# pomelo-hardening: ";
	if (id) id[0] = 0;
	if (sha_ok) *sha_ok = -1;
	if (strncmp(text, M, sizeof M - 1)) return 0;
	const char *l = text + sizeof M - 1;
	const char *nl = strchr(l, '\n');
	size_t ll = nl ? (size_t)(nl - l) : strlen(l);
	char line[200];
	snprintf(line, sizeof line, "%.*s", (int)(ll < sizeof line - 1 ? ll : sizeof line - 1), l);
	char *sp = strchr(line, ' ');
	char *sha = sp ? strstr(sp, "sha=") : NULL;
	if (sp) *sp = 0;
	if (id) snprintf(id, n, "%s", line);
	if (sha && sha_ok) {
		unsigned want = (unsigned)strtoul(sha + 4, NULL, 16);
		const char *body = nl ? nl + 1 : "";
		*sha_ok = dr_crc32(body, strlen(body)) == want;
	}
	return 1;
}

/* 範本內容換上帶 sha 的標記行；呼叫者 free */
static char *hrender(const char *name, const char *id)
{
	char *t = htemplate(name);
	if (!t) return NULL;
	const char *nl = strchr(t, '\n');
	const char *body = nl ? nl + 1 : "";
	size_t bl = strlen(body);
	char *o = malloc(bl + 160);
	if (!o) { free(t); return NULL; }
	int k = snprintf(o, 160, "# pomelo-hardening: %s sha=%08x\n", id, dr_crc32(body, bl));
	memcpy(o + k, body, bl + 1);
	free(t);
	return o;
}

static int hmkdirs(const char *full)
{
	char b[700];
	snprintf(b, sizeof b, "%s", full);
	for (char *p = b + 1; *p; p++)
		if (*p == '/') { *p = 0; if (mkdir(b, 0755) && errno != EEXIST) return -1; *p = '/'; }
	return 0;
}

/* 原子寫入：同資料夾的暫存檔＋rename。mode 例如 0644 */
static int hwrite_file(const char *path, const char *data, size_t len, mode_t mode)
{
	char full[700], tmp[720];
	hp(full, sizeof full, path);
	char dir[700];
	snprintf(dir, sizeof dir, "%s", full);
	char *sl = strrchr(dir, '/');
	if (sl && sl != dir) { *sl = 0; if (hmkdirs(dir) == 0) mkdir(dir, 0755); }
	snprintf(tmp, sizeof tmp, "%s.pomelo-tmp.%d", full, (int)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
	if (fd < 0) return -1;
	int ok = write(fd, data, len) == (ssize_t)len && fchmod(fd, mode) == 0 && fsync(fd) == 0;
	if (close(fd)) ok = 0;
	if (!ok || rename(tmp, full)) { unlink(tmp); return -1; }
	return 0;
}

/* ---------------------------------------------------------------- 環境判斷 */

enum { FAM_NONE, FAM_APT, FAM_DNF5, FAM_DNF4 };
static int hfamily(void)
{
	if (hexists("/usr/bin/dnf5")) return FAM_DNF5;
	if (hexists("/usr/bin/dnf")) return FAM_DNF4;
	if (hexists("/usr/bin/apt-get")) return FAM_APT;
	return FAM_NONE;
}

static int have_sshd(void) { return hexists("/usr/sbin/sshd") || hexists("/usr/bin/sshd"); }

static int sshd_ports(int *ports, int max)
{
	int n = 0;
	ports[n++] = 22;
	char *all[2] = { hread("/etc/ssh/sshd_config", NULL), NULL };
	glob_t g;
	char gp[700];
	char extra[16384] = "";
	if (glob(hp(gp, sizeof gp, "/etc/ssh/sshd_config.d/*.conf"), 0, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc; i++) { char *t = dr_slurp(g.gl_pathv[i], NULL); if (t) { strncat(extra, t, sizeof extra - strlen(extra) - 2); strcat(extra, "\n"); free(t); } }
		globfree(&g);
	}
	all[1] = extra;
	for (int k = 0; k < 2; k++) {
		if (!all[k]) continue;
		for (const char *l = all[k]; *l; ) {
			const char *nl = strchr(l, '\n');
			size_t ll = nl ? (size_t)(nl - l) : strlen(l);
			char line[300];
			snprintf(line, sizeof line, "%.*s", (int)(ll < sizeof line - 1 ? ll : sizeof line - 1), l);
			l = nl ? nl + 1 : l + ll;
			char *p = line;
			while (*p == ' ' || *p == '\t') p++;
			if (strncasecmp(p, "Port", 4) || (p[4] != ' ' && p[4] != '\t')) continue;
			int v = atoi(p + 5);
			int dup = 0;
			for (int i = 0; i < n; i++) if (ports[i] == v) dup = 1;
			if (v > 0 && v < 65536 && !dup && n < max) ports[n++] = v;
		}
	}
	free(all[0]);
	return n;
}

/* 目前有幾個人從 SSH 連進來（本機 sshd 的埠上的已建立連線）；srcs 放來源位址（逗號分隔，只留 IP 字元） */
int dr_hard_ssh_sessions(char *srcs, size_t sn)
{
	if (srcs && sn) srcs[0] = 0;
	int ports[16], np = sshd_ports(ports, 16);
	DrSocks s;
	memset(&s, 0, sizeof s);
	dr_net_collect(&s, NULL, 1);
	int cnt = 0;
	for (int i = 0; i < s.n; i++) {
		const DrSock *k = &s.v[i];
		if (k->listen || strncmp(k->proto, "tcp", 3) || strcmp(k->state, "ESTABLISHED")) continue;
		int hit = 0;
		for (int j = 0; j < np; j++) if (k->lport == ports[j]) hit = 1;
		if (!hit) continue;
		cnt++;
		if (!srcs) continue;
		char ip[64];
		snprintf(ip, sizeof ip, "%s", k->raddr);
		if (!strncmp(ip, "::ffff:", 7)) memmove(ip, ip + 7, strlen(ip + 7) + 1);
		int okc = ip[0] != 0;
		for (char *c = ip; *c; c++) if (!isxdigit((unsigned char)*c) && *c != '.' && *c != ':') okc = 0;
		if (!okc) continue;
		char pat[80];
		snprintf(pat, sizeof pat, ",%s,", ip);
		char cur[600];
		snprintf(cur, sizeof cur, ",%s,", srcs);
		if (strstr(cur, pat)) continue;
		size_t l = strlen(srcs);
		if (l + strlen(ip) + 2 < sn) snprintf(srcs + l, sn - l, "%s%s", l ? "," : "", ip);
	}
	dr_socks_free(&s);
	return cnt;
}

/* root 本人正從 SSH 登入（who 的輸出：root pts/0 … (來源)）；-1＝不知道 */
static int root_ssh_session(void)
{
	const char *av[] = { "who", NULL };
	char out[4096];
	if (hrun(av, out, sizeof out, 3000) != 0) return -1;
	for (char *l = out; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		if (!strncmp(l, "root ", 5) && strchr(l, '(') && strchr(l, ')')) {
			char *q = strchr(l, '(');
			if (q[1] != ':' && q[1] != ')') return 1;   /* (:0) 是本機桌面 */
		}
		if (!nl) break;
		l = nl + 1;
	}
	return 0;
}

/* 有 Docker／Kubernetes／虛擬機的網路介面：防火牆規則可能影響它們 */
static int container_nets(char *out, size_t n)
{
	static const char *ifs[] = { "docker0", "cni0", "flannel.1", "virbr0", "cilium_host", "br-" };
	out[0] = 0;
	int c = 0;
	for (size_t i = 0; i < LEN(ifs); i++) {
		char p[300];
		int hit = 0;
		if (!strcmp(ifs[i], "br-")) {
			DIR *d = opendir(hp(p, sizeof p, "/sys/class/net"));
			if (d) { struct dirent *e; while ((e = readdir(d))) if (!strncmp(e->d_name, "br-", 3)) hit = 1; closedir(d); }
		} else { snprintf(p, sizeof p, "/sys/class/net/%s", ifs[i]); hit = hexists(p); }
		if (hit) { size_t l = strlen(out); snprintf(out + l, n - l, "%s%s", l ? "、" : "", ifs[i]); c++; }
	}
	return c;
}

static const char *hhome(int uid)
{
	static char home[600];
	const char *e = getenv("HOME");
	if (test_mode() && e && *e) { snprintf(home, sizeof home, "%s", e); return home; }
	if (uid < 0) uid = (int)getuid();
	struct passwd *pw = getpwuid((uid_t)uid);
	if (pw && pw->pw_dir && pw->pw_dir[0] == '/') { snprintf(home, sizeof home, "%s", pw->pw_dir); return home; }
	return NULL;
}

/* ---------------------------------------------------------------- sysctl 範本與目前值 */

/* 範本裡的「key = value」逐行（跳過註解，去掉開頭的 -）；回傳個數 */
typedef struct { char key[100], val[40]; } HKV;
static int sysctl_kv(const char *text, HKV *kv, int max)
{
	int n = 0;
	for (const char *l = text; *l && n < max; ) {
		const char *nl = strchr(l, '\n');
		size_t ll = nl ? (size_t)(nl - l) : strlen(l);
		char line[300];
		snprintf(line, sizeof line, "%.*s", (int)(ll < sizeof line - 1 ? ll : sizeof line - 1), l);
		l = nl ? nl + 1 : l + ll;
		char *p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (*p == '#' || !*p) continue;
		if (*p == '-') p++;
		char *eq = strchr(p, '=');
		if (!eq) continue;
		*eq = 0;
		char *k = p, *v = eq + 1;
		for (char *e = k + strlen(k); e > k && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
		while (*v == ' ' || *v == '\t') v++;
		for (char *e = v + strlen(v); e > v && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r'); ) *--e = 0;
		int good = k[0] != 0 && v[0] != 0;
		for (char *c = k; *c; c++) if (!isalnum((unsigned char)*c) && *c != '.' && *c != '_' && *c != '-') good = 0;
		for (char *c = v; *c; c++) if (!isalnum((unsigned char)*c) && *c != '-' && *c != ' ') good = 0;
		if (!good) continue;
		snprintf(kv[n].key, sizeof kv[n].key, "%s", k);
		snprintf(kv[n].val, sizeof kv[n].val, "%s", v);
		n++;
	}
	return n;
}
static int proc_sys_get(const char *key, char *val, size_t n)
{
	char p[300], rel[200];
	snprintf(rel, sizeof rel, "/proc/sys/%s", key);
	for (char *c = rel + 10; *c; c++) if (*c == '.') *c = '/';
	char *t = dr_slurp(hp(p, sizeof p, rel), NULL);
	if (!t) return -1;
	t[strcspn(t, "\n")] = 0;
	snprintf(val, n, "%s", t);
	free(t);
	return 0;
}
/* 0＝這個核心沒有任何一個參數、1＝有存在的參數全都已經是範本的值、2＝有不一樣的 */
static int sysctl_effective(const char *tpl_text)
{
	HKV kv[40];
	int n = sysctl_kv(tpl_text, kv, 40), seen = 0, diff = 0;
	for (int i = 0; i < n; i++) {
		char cur[64];
		if (proc_sys_get(kv[i].key, cur, sizeof cur)) continue;
		seen++;
		if (strcmp(cur, kv[i].val)) diff++;
	}
	return !seen ? 0 : diff ? 2 : 1;
}

/* ---------------------------------------------------------------- 項目表 */

typedef struct HCtx {
	int family, sshd, sessions, rootsess, nets, uid;
	char srcs[300], netnames[160];
	DrFirewall fw;
} HCtx;

typedef struct {
	const char *id;
	int level;
	const char *title, *why, *side;
	void (*detect)(DrHard *d, const HCtx *c);
} HItem;

#include <stdarg.h>
static void set_note(DrHard *d, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(d->note, sizeof d->note, fmt, ap);
	va_end(ap);
}

/* 檔案型項目的共同判斷：回傳 1＝已是我們的（HD_ON）、2＝存在但不是我們的（HD_KEEP）、0＝不存在 */
static int file_state(const char *path, int *edited)
{
	char *t = hread(path, NULL);
	if (edited) *edited = 0;
	if (!t) return hexists(path) ? 2 : 0;
	int sha;
	int ours = hmarker(t, NULL, 0, &sha);
	if (edited && ours && sha == 0) *edited = 1;
	free(t);
	return ours ? 1 : 2;
}

static void detect_sysctl(DrHard *d, const HCtx *c, const char *path, const char *tpl)
{
	(void)c;
	int edited;
	int fs = file_state(path, &edited);
	char *t = htemplate(tpl);
	if (fs == 1) {
		d->status = HD_ON;
		set_note(d, edited ? _("已套用（你改過內容，維持你的設定）。") : _("已套用。"));
	} else if (fs == 2) {
		d->status = HD_KEEP;
		set_note(d, _("已經有一個同名的檔案，不是主機醫生放的，我不會覆蓋它。要的話請自己改，或把它改名後再回來。"));
	} else {
		int e = t ? sysctl_effective(t) : 0;
		if (e == 1) { d->status = HD_ON; set_note(d, _("目前的值本來就符合（系統的其他設定檔已經設好了）。")); }
		else if (!t) { d->status = HD_NA; set_note(d, _("找不到安全強化的範本檔（套件沒裝好？）。")); }
		else { d->status = HD_OFF; d->can_apply = 1; set_note(d, _("還沒套用。")); }
	}
	free(t);
}

static void detect_net_sysctl(DrHard *d, const HCtx *c)
{
	detect_sysctl(d, c, "/etc/sysctl.d/90-pomelo-hardening.conf", "90-pomelo-hardening.conf");
	snprintf(d->what, sizeof d->what, "%s", "/etc/sysctl.d/90-pomelo-hardening.conf");
	if (d->status == HD_ON && file_state("/etc/sysctl.d/90-pomelo-hardening.conf", NULL) == 1) d->preset = 1;
}
static void detect_sysctl_extra(DrHard *d, const HCtx *c)
{
	detect_sysctl(d, c, "/etc/sysctl.d/91-pomelo-hardening-extra.conf", "91-pomelo-hardening-extra.conf");
	snprintf(d->what, sizeof d->what, "%s", "/etc/sysctl.d/91-pomelo-hardening-extra.conf");
}

/* ---- 自動安裝安全性更新 */
static const char *auto_files(int fam, char out[3][160], int *n)
{
	*n = 0;
	if (fam == FAM_APT) snprintf(out[(*n)++], 160, "/etc/apt/apt.conf.d/52pomelo-auto-security");
	else if (fam == FAM_DNF5) snprintf(out[(*n)++], 160, "/etc/dnf/automatic.conf.d/90-pomelo-security.conf");
	else if (fam == FAM_DNF4) {
		snprintf(out[(*n)++], 160, "/etc/dnf/pomelo-automatic.conf");
		snprintf(out[(*n)++], 160, "/etc/systemd/system/dnf-automatic-install.service.d/90-pomelo-security.conf");
	}
	return fam == FAM_APT ? "unattended-upgrades" : fam == FAM_DNF5 ? "dnf5-plugin-automatic" : fam == FAM_DNF4 ? "dnf-automatic" : NULL;
}
static const char *auto_timer(int fam) { return fam == FAM_DNF5 ? "dnf5-automatic.timer" : fam == FAM_DNF4 ? "dnf-automatic-install.timer" : NULL; }
static int unit_enabled(const char *unit)
{
	glob_t g;
	char pat[400], b[600];
	snprintf(pat, sizeof pat, "/etc/systemd/system/*.wants/%s", unit);
	int r = glob(hp(b, sizeof b, pat), 0, NULL, &g) == 0 && g.gl_pathc > 0;
	if (r) globfree(&g);
	return r;
}
static int unit_active(const char *unit)
{
	const char *av[] = { "systemctl", "is-active", "--quiet", unit, NULL };
	return hrun(av, NULL, 0, 3000) == 0;
}
static int apt_periodic_on(void)
{
	glob_t g;
	char b[600];
	int on = 0;
	if (glob(hp(b, sizeof b, "/etc/apt/apt.conf.d/*"), 0, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc; i++) {
			char *t = dr_slurp(g.gl_pathv[i], NULL);
			if (!t) continue;
			for (char *l = t; *l; ) {
				char *nl = strchr(l, '\n');
				if (nl) *nl = 0;
				char *p = strstr(l, "APT::Periodic::Unattended-Upgrade");
				if (p && !strstr(l, "//") && !strchr(l, '#')) { char *q = strchr(p, '"'); if (q) on = q[1] == '1'; }
				if (!nl) break;
				l = nl + 1;
			}
			free(t);
		}
		globfree(&g);
	}
	return on;
}

static void detect_auto(DrHard *d, const HCtx *c)
{
	char f[3][160];
	int nf;
	const char *pkg = auto_files(c->family, f, &nf);
	if (!pkg) {
		d->status = HD_NA;
		snprintf(d->what, sizeof d->what, "%s", _("（這個系統沒有 apt 或 dnf）"));
		set_note(d, _("找不到 apt 或 dnf，不知道怎麼自動更新這個系統。"));
		return;
	}
	char w[500] = "";
	for (int i = 0; i < nf; i++) { size_t l = strlen(w); snprintf(w + l, sizeof w - l, "%s%s", l ? "、" : "", f[i]); }
	snprintf(d->what, sizeof d->what, _("%s（只裝安全性更新；需要套件 %s，沒有的話會一併安裝）"), w, pkg);
	int ours = 0, keep = 0;
	for (int i = 0; i < nf; i++) { int s = file_state(f[i], NULL); if (s == 1) ours++; else if (s == 2) keep++; }
	const char *timer = auto_timer(c->family);
	if (c->family == FAM_APT) {
		if (ours || apt_periodic_on()) { d->status = HD_ON; set_note(d, ours ? _("已套用。") : _("系統本來就開著自動安裝更新。")); return; }
	} else if (ours == nf && timer && unit_enabled(timer)) { d->status = HD_ON; set_note(d, _("已套用。")); return; }
	if (keep) { d->status = HD_KEEP; set_note(d, _("已經有同名的設定檔，不是主機醫生放的，我不會覆蓋它。")); return; }
	d->status = HD_OFF;
	d->can_apply = 1;
	set_note(d, c->family == FAM_DNF5 ? _("還沒套用。（Fedora 的安全公告標示不完整，只會裝到有標示為安全性的更新。）") : _("還沒套用。"));
}

/* ---- SSH 不允許 root 登入 */
static int login_accounts(void)
{
	char *t = hread("/etc/passwd", NULL);
	int n = 0;
	if (!t) return -1;
	for (char *l = t; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		char *f[7];
		int k = 0;
		char *p = l;
		f[k++] = p;
		while (*p && k < 7) { if (*p == ':') { *p = 0; f[k++] = p + 1; } p++; }
		if (k == 7) {
			int uid = atoi(f[2]);
			if (uid >= 1000 && uid < 60000 && strstr(f[6], "nologin") == NULL && strstr(f[6], "/false") == NULL && f[6][0]) n++;
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
	return n;
}

static void read_sshd_all(char *all, size_t n)
{
	all[0] = 0;
	glob_t g;
	char b[700];
	if (glob(hp(b, sizeof b, "/etc/ssh/sshd_config.d/*.conf"), 0, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc; i++) { char *t = dr_slurp(g.gl_pathv[i], NULL); if (t) { strncat(all, t, n - strlen(all) - 2); strcat(all, "\n"); free(t); } }
		globfree(&g);
	}
	char *t = hread("/etc/ssh/sshd_config", NULL);
	if (t) { strncat(all, t, n - strlen(all) - 2); free(t); }
}

static void detect_ssh_root(DrHard *d, const HCtx *c)
{
	snprintf(d->what, sizeof d->what, "%s", _("/etc/ssh/sshd_config.d/00-pomelo-hardening.conf（PermitRootLogin no）；套用後先用 sshd -t 驗證再重新載入 sshd，不會中斷已經連上的 SSH"));
	if (!c->sshd) { d->status = HD_NA; set_note(d, _("這台電腦沒有安裝 SSH 伺服器（sshd），不需要處理。")); return; }
	char *main_conf = hread("/etc/ssh/sshd_config", NULL);
	int has_inc = main_conf && strstr(main_conf, "sshd_config.d");
	free(main_conf);
	int fs = file_state("/etc/ssh/sshd_config.d/00-pomelo-hardening.conf", NULL);
	if (fs == 1) { d->status = HD_ON; set_note(d, _("已套用。")); return; }
	if (fs == 2) { d->status = HD_KEEP; set_note(d, _("已經有同名的設定檔，不是主機醫生放的，我不會覆蓋它。")); return; }
	if (!has_inc) { d->status = HD_NA; set_note(d, _("sshd_config 沒有「Include /etc/ssh/sshd_config.d/*.conf」，主機醫生不改你的原檔，所以這一項不處理。")); return; }
	char *all = malloc(40000);
	int rl = -1, pa, ep;
	if (all) { read_sshd_all(all, 40000); dr_parse_sshd(all, &rl, &pa, &ep); free(all); }
	if (rl == 0) { d->status = HD_ON; set_note(d, _("設定本來就是不允許 root 登入。")); return; }
	int acc = login_accounts();
	if (acc == 0) {
		d->status = HD_NA;
		set_note(d, _("這台電腦沒有可以登入的一般帳號（只有 root），關掉 root 登入會把你鎖在外面，所以不處理。請先建立一般帳號並設好 sudo。"));
		return;
	}
	d->status = HD_OFF;
	d->can_apply = 1;
	if (c->rootsess == 1) {
		d->status = HD_WARN;
		set_note(d, _("警告：現在有人用 root 從 SSH 連進來。套用後已連上的不會斷，但下次起 root 就不能登入了。確定要套用請明確再確認。"));
	} else set_note(d, rl == 2 ? _("目前是只允許金鑰登入 root（預設），套用後完全不允許。") : _("還沒套用。"));
}

/* ---- 權限 */
static int path_bad_mode(const char *p, mode_t badbits)
{
	struct stat st;
	char b[700];
	if (stat(hp(b, sizeof b, p), &st)) return 0;
	return (st.st_mode & badbits) != 0;
}

static const char *const WDIRS[] = { "/etc", "/usr/bin", "/usr/sbin", "/usr/local/bin", "/bin", "/sbin", "/boot", "/etc/ssh", "/etc/cron.d", "/etc/sudoers.d", "/lib", "/usr/lib" };

static int world_bad(char (*out)[80], int max)
{
	int n = 0;
	for (size_t i = 0; i < LEN(WDIRS) && n < max; i++) {
		struct stat st;
		char b[700];
		if (stat(hp(b, sizeof b, WDIRS[i]), &st) == 0 && (st.st_mode & S_IWOTH) && !(st.st_mode & S_ISVTX)) snprintf(out[n++], 80, "%s", WDIRS[i]);
	}
	if (n < max && path_bad_mode("/etc/shadow", S_IROTH | S_IWOTH)) snprintf(out[n++], 80, "/etc/shadow");
	if (n < max && path_bad_mode("/etc/passwd", S_IWOTH)) snprintf(out[n++], 80, "/etc/passwd");
	return n;
}

static void detect_perm_world(DrHard *d, const HCtx *c)
{
	(void)c;
	snprintf(d->what, sizeof d->what, "%s", _("/etc、/usr/bin、/boot 等系統位置：拿掉「其他人」的寫入權限（chmod o-w；/etc/shadow 另外拿掉讀取）"));
	char bad[16][80];
	int n = world_bad(bad, 16);
	if (!n) { d->status = HD_ON; set_note(d, _("這些位置的權限都正常。")); return; }
	char l[400] = "";
	for (int i = 0; i < n; i++) { size_t k = strlen(l); snprintf(l + k, sizeof l - k, "%s%s", k ? "、" : "", bad[i]); }
	d->status = HD_OFF;
	d->can_apply = 1;
	set_note(d, _("任何人都能寫入：%s"), l);
}

/* ~/.ssh：資料夾 700；私鑰（id_* 不含 .pub）與 authorized_keys 不能有群組／其他人的權限 */
static int ssh_bad(const char *home, char (*out)[300], int max)
{
	int n = 0;
	char d[700];
	struct stat st;
	snprintf(d, sizeof d, "%s/.ssh", home);
	if (lstat(d, &st) || !S_ISDIR(st.st_mode)) return 0;
	if ((st.st_mode & (S_IRWXG | S_IRWXO)) && n < max) snprintf(out[n++], 300, "%s", d);
	DIR *dd = opendir(d);
	if (!dd) return n;
	struct dirent *e;
	while ((e = readdir(dd)) && n < max) {
		size_t l = strlen(e->d_name);
		int priv = (!strncmp(e->d_name, "id_", 3) && !(l > 4 && !strcmp(e->d_name + l - 4, ".pub"))) || !strcmp(e->d_name, "authorized_keys");
		if (!priv) continue;
		char f[1100];
		snprintf(f, sizeof f, "%s/%s", d, e->d_name);
		if (lstat(f, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & (S_IRWXG | S_IRWXO))) snprintf(out[n++], 300, "%s", f);
	}
	closedir(dd);
	return n;
}

static void detect_perm_ssh(DrHard *d, const HCtx *c)
{
	snprintf(d->what, sizeof d->what, "%s", _("你的 ~/.ssh（700）與裡面的私鑰、authorized_keys（600）"));
	const char *home = hhome(c->uid);
	struct stat st;
	char dd[700];
	if (!home) { d->status = HD_NA; set_note(d, _("找不到你的家目錄。")); return; }
	snprintf(dd, sizeof dd, "%s/.ssh", home);
	if (lstat(dd, &st) || !S_ISDIR(st.st_mode)) { d->status = HD_NA; set_note(d, _("你沒有 ~/.ssh 資料夾，不需要處理。")); return; }
	char bad[20][300];
	int n = ssh_bad(home, bad, 20);
	if (!n) { d->status = HD_ON; set_note(d, _("權限都正常。")); return; }
	d->status = HD_OFF;
	d->can_apply = 1;
	set_note(d, _("權限太寬：%s%s"), bad[0], n > 1 ? _(" 等") : "");
}

static void detect_perm_home(DrHard *d, const HCtx *c)
{
	snprintf(d->what, sizeof d->what, "%s", _("你的家目錄：拿掉「其他人」的所有權限（例如 755 → 750）"));
	const char *home = hhome(c->uid);
	struct stat st;
	if (!home || stat(home, &st)) { d->status = HD_NA; set_note(d, _("找不到你的家目錄。")); return; }
	if ((int)st.st_uid != c->uid && !test_mode()) { d->status = HD_NA; set_note(d, _("家目錄不是你的帳號擁有，不處理。")); return; }
	if (!(st.st_mode & S_IRWXO)) { d->status = HD_ON; set_note(d, _("目前其他人進不去（%03o）。"), (unsigned)(st.st_mode & 0777)); return; }
	d->status = HD_OFF;
	d->can_apply = 1;
	set_note(d, _("目前是 %03o，同一台電腦的其他帳號可以進去看。"), (unsigned)(st.st_mode & 0777));
}

/* ---- 停用用不到的網路服務：cups-browsed */
static int unit_exists(const char *unit)
{
	char p[300];
	snprintf(p, sizeof p, "/usr/lib/systemd/system/%s", unit);
	if (hexists(p)) return 1;
	snprintf(p, sizeof p, "/lib/systemd/system/%s", unit);
	return hexists(p);
}
static int net_printers(void)
{
	char *t = hread("/etc/cups/printers.conf", NULL);
	int r = 0;
	if (t) {
		for (char *l = t; *l; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			if (!strncmp(l, "DeviceURI ", 10) && (strstr(l, "ipp:") || strstr(l, "ipps:") || strstr(l, "dnssd:") || strstr(l, "socket:") || strstr(l, "lpd:") || strstr(l, "http:") || strstr(l, "https:") || strstr(l, "smb:"))) r = 1;
			if (!nl) break;
			l = nl + 1;
		}
		free(t);
	}
	return r;
}
static void detect_svc_cups(DrHard *d, const HCtx *c)
{
	(void)c;
	snprintf(d->what, sizeof d->what, "%s", _("systemctl disable --now cups-browsed.service（不刪套件；要還原時重新啟用）"));
	if (!unit_exists("cups-browsed.service")) { d->status = HD_NA; set_note(d, _("沒有安裝 cups-browsed，不需要處理。")); return; }
	int en = unit_enabled("cups-browsed.service"), act = unit_active("cups-browsed.service");
	if (!en && !act) { d->status = HD_ON; set_note(d, _("cups-browsed 本來就沒有啟用。")); return; }
	if (net_printers()) { d->status = HD_NA; set_note(d, _("你有設定網路印表機，cups-browsed 負責自動找到它們，可能正在用，所以不建議停用。")); return; }
	d->status = HD_OFF;
	d->can_apply = 1;
	set_note(d, _("正在執行，而且沒有設定網路印表機。它會在網路上自動找印表機，曾出現過遠端攻擊的漏洞。"));
}

/* ---- 防火牆 */
static int have_ufw(void) { return hexists("/usr/sbin/ufw") || hexists("/usr/bin/ufw"); }
static int have_fwd(void) { return hexists("/usr/sbin/firewalld") || hexists("/usr/bin/firewall-cmd"); }
static int ufw_default_drop(void)
{
	char *t = hread("/etc/default/ufw", NULL);
	int r = 0;
	if (t) {
		for (char *l = t; *l; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			if (!strncmp(l, "DEFAULT_INPUT_POLICY=", 21) && (strstr(l, "DROP") || strstr(l, "REJECT"))) r = 1;
			if (!nl) break;
			l = nl + 1;
		}
		free(t);
	}
	return r;
}
static void fwd_zone(char *z, size_t n)
{
	snprintf(z, n, "public");
	char *t = hread("/etc/firewalld/firewalld.conf", NULL);
	if (!t) return;
	for (char *l = t; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		if (!strncmp(l, "DefaultZone=", 12)) snprintf(z, n, "%s", l + 12);
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
}

static void detect_firewall(DrHard *d, const HCtx *c)
{
	snprintf(d->what, sizeof d->what, "%s", _("預設擋掉從外面連進來的連線，放行：已建立的連線、本機、DHCP，以及目前正在用的 SSH（沒有防火牆時先安裝 ufw 或 firewalld；套用前備份它們的設定檔）"));
	const DrFirewall *fw = &c->fw;
	int ufw_on = !strcmp(fw->kind, "ufw") && fw->enabled, fwd_on = !strcmp(fw->kind, "firewalld") && fw->active;
	if (ufw_on && ufw_default_drop()) { d->status = HD_ON; set_note(d, _("ufw 已啟用，預設擋掉進來的連線。")); return; }
	if (fwd_on) {
		char z[64];
		fwd_zone(z, sizeof z);
		if (strcmp(z, "trusted")) { d->status = HD_ON; set_note(d, _("firewalld 執行中，預設區域是 %s。"), z); return; }
	}
	int can = ufw_on || fwd_on || have_ufw() || have_fwd() || c->family == FAM_APT || c->family == FAM_DNF5 || c->family == FAM_DNF4;
	if (!can) { d->status = HD_NA; set_note(d, _("找不到 ufw、firewalld，也不知道怎麼安裝，請用 Pomelo 防火牆自己設定。")); return; }
	d->status = HD_OFF;
	d->can_apply = 1;
	char m[600];
	if (ufw_on) snprintf(m, sizeof m, "%s", _("ufw 已啟用，但預設放行進來的連線。"));
	else if (fwd_on) snprintf(m, sizeof m, "%s", _("firewalld 的預設區域是 trusted（全部放行）。"));
	else if (have_ufw()) snprintf(m, sizeof m, "%s", _("已安裝 ufw，但沒有啟用。"));
	else if (have_fwd()) snprintf(m, sizeof m, "%s", _("已安裝 firewalld，但沒有執行。"));
	else snprintf(m, sizeof m, "%s", _("沒有防火牆；套用時會先安裝（apt 系統裝 ufw、dnf 系統裝 firewalld）。"));
	char w[400] = "";
	if (c->sessions > 0) {
		snprintf(w, sizeof w, _("　警告：現在有 %d 條 SSH 連線連進來（來源 %s）。套用後已連上的不會斷，也會放行這些來源；但別的來源之後連不進來。預設不勾選，要套用請明確再確認。"), c->sessions, c->srcs[0] ? c->srcs : "?");
		d->status = HD_WARN;
	}
	if (c->nets > 0) {
		size_t l = strlen(w);
		snprintf(w + l, sizeof w - l, _("　警告：偵測到 Docker／Kubernetes／虛擬機的網路介面（%s），防火牆的轉送規則可能影響它們。預設不勾選，要套用請明確再確認。"), c->netnames);
		d->status = HD_WARN;
	}
	set_note(d, "%s%s", m, w);
}

/* ---------------------------------------------------------------- 項目清單 */

static const HItem ITEMS[] = {
	{ "net-sysctl", 1, N_("核心網路與檔案保護（sysctl）"),
	  N_("關掉用不到又容易被拿來攻擊的網路功能（ICMP 轉向、來源路由）、開啟 SYN cookie、不讓一般使用者看到核心位址、保護 /tmp 的連結、setuid 程式不留傾印；降低同一個網路裡的人攻擊你、或本機帳號提權的機會。"),
	  N_("不碰轉送、橋接、rp_filter、IPv6 路由器通告，所以 Docker、k3s、QEMU 橋接、VPN 伺服器不受影響。這一項安裝主機醫生時預設就已經套用。"),
	  detect_net_sysctl },
	{ "auto-updates", 1, N_("自動安裝安全性更新"),
	  N_("大多數入侵是從「早就有修補、但還沒裝」的漏洞進來的；自動安裝安全性更新能把這段空窗縮到一天以內。"),
	  N_("背景會自動更新套件，不會自動重新開機（核心與部分函式庫要重開機才完整生效）；更新當下偶爾會短暫佔用網路與磁碟。"),
	  detect_auto },
	{ "ssh-root", 1, N_("SSH 不允許 root 直接登入"),
	  N_("root 的帳號名稱人人都知道，攻擊者只要猜中或偷到密碼就拿到整台電腦；改用一般帳號登入再 sudo 多一道門，日誌也看得出是誰。"),
	  N_("之後想用 root 直接 SSH 登入的人（以及用 root 登入的自動化腳本、備份工具）會被拒絕，要改用一般帳號。套用前會確認有別的一般帳號可以登入。"),
	  detect_ssh_root },
	{ "perm-ssh", 1, N_("收緊 ~/.ssh 的權限"),
	  N_("私鑰被別人讀到就等於被偷走；權限太寬時 SSH 自己也會拒絕使用這把金鑰。"),
	  N_("只拿掉群組與其他人的權限，你自己的使用不受影響。"),
	  detect_perm_ssh },
	{ "perm-world", 1, N_("重要系統位置不讓任何人寫入"),
	  N_("任何使用者都能改這些地方，就能把惡意程式或設定放進系統，變成管理員。"),
	  N_("正常系統不會有這種權限；如果你自己裝的某個程式刻意要寫這些位置，之後會寫入失敗（請讓它改放在自己的資料夾）。"),
	  detect_perm_world },
	{ "sysctl-extra", 2, N_("更嚴格的核心設定（sysctl）"),
	  N_("限制一般使用者偵錯別的行程（ptrace）、載入 eBPF 程式、讀 dmesg 與核心位址，並保護 /tmp 裡別人擁有的 FIFO 與檔案；縮小本機帳號提權的路。"),
	  N_("gdb／strace 要接上不是自己子行程的行程要用 sudo；一般使用者自己跑 bpftrace 之類的會被擋；主機醫生的日誌頁讀 dmesg 要管理員密碼；perf 看不到核心函式名稱；少數舊程式寫入別人在 /tmp 放的檔案會失敗。Docker、k3s 用 root 執行，不受影響。"),
	  detect_sysctl_extra },
	{ "firewall-inbound", 2, N_("防火牆：預設擋掉進來的連線"),
	  N_("防火牆是最後一道門：就算某個程式不小心開了埠，沒有放行的連線也進不來。"),
	  N_("已建立的連線、本機與 DHCP 都會保留，目前正在用的 SSH 來源也會放行；但你之後想從別台電腦連進這台的服務（SSH 之外的網站、遠端桌面、檔案分享…）要自己再放行。Docker／k3s／虛擬機的轉送規則可能受影響，所以偵測到它們時預設不勾選。"),
	  detect_firewall },
	{ "svc-cups-browsed", 2, N_("停用用不到的網路服務（cups-browsed）"),
	  N_("cups-browsed 會在網路上自動找印表機，曾出現過遠端執行程式的漏洞；沒有網路印表機就用不到它。"),
	  N_("之後新增網路印表機時不會自動出現（手動加就可以）。不會刪套件，隨時可以還原。"),
	  detect_svc_cups },
	{ "perm-home", 2, N_("家目錄不讓其他人進入"),
	  N_("同一台電腦的其他帳號（或被入侵的服務帳號）就看不到你的文件、金鑰與瀏覽紀錄。"),
	  N_("你用家目錄分享網頁（~/public_html）、或讓其他帳號讀你的檔案時，對方會讀不到，要改用共用資料夾或 setfacl。新增使用者的預設不用處理：Ubuntu 21.04 以後是 750，Debian、Fedora、Rocky 是 700。"),
	  detect_perm_home },
};
#define NITEMS ((int)LEN(ITEMS))

static const HItem *find_item(const char *id)
{
	for (int i = 0; i < NITEMS; i++) if (!strcmp(ITEMS[i].id, id)) return &ITEMS[i];
	return NULL;
}
int dr_hard_valid_id(const char *id) { return id && find_item(id) != NULL; }

const char *dr_hard_status_name(int st)
{
	switch (st) {
	case HD_ON: return _("已套用");
	case HD_OFF: return _("未套用");
	case HD_NA: return _("不適用");
	case HD_WARN: return _("需要確認");
	default: return _("已有同名檔案");
	}
}

static int index_has(const char *id, int *which);

static void ctx_init(HCtx *c)
{
	memset(c, 0, sizeof *c);
	c->family = hfamily();
	c->sshd = have_sshd();
	c->uid = (int)getuid();
	c->sessions = dr_hard_ssh_sessions(c->srcs, sizeof c->srcs);
	c->rootsess = root_ssh_session();
	c->nets = container_nets(c->netnames, sizeof c->netnames);
	dr_firewall_detect(&c->fw, 0);
}

int dr_hard_detect(DrHard *out, int max)
{
	HCtx c;
	ctx_init(&c);
	int n = 0;
	for (int i = 0; i < NITEMS && n < max; i++) {
		DrHard *d = &out[n++];
		memset(d, 0, sizeof *d);
		snprintf(d->id, sizeof d->id, "%s", ITEMS[i].id);
		d->level = ITEMS[i].level;
		snprintf(d->title, sizeof d->title, "%s", _(ITEMS[i].title));
		snprintf(d->why, sizeof d->why, "%s", _(ITEMS[i].why));
		snprintf(d->side, sizeof d->side, "%s", _(ITEMS[i].side));
		ITEMS[i].detect(d, &c);
		d->restorable = index_has(ITEMS[i].id, NULL);
	}
	return n;
}

/* ---------------------------------------------------------------- 備份與還原 */

typedef struct { char kind; char a[320], b[320], c[64]; unsigned crc; } HEnt;
typedef struct {
	char id[24], dir[500], name[80];
	HEnt e[40];
	int n;
} HTx;

static char *hstate(char *b, size_t n, const char *rel) { char t[600]; snprintf(t, sizeof t, "%s%s%s", HSTATE, rel[0] ? "/" : "", rel); return hp(b, n, t); }

static int index_has(const char *id, int *which)
{
	char p[700];
	char *t = dr_slurp(hstate(p, sizeof p, "index"), NULL);
	int r = 0;
	(void)which;
	if (!t) return 0;
	for (char *l = t; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		char *tab = strchr(l, '\t');
		if (tab && !strncmp(tab + 1, id, strlen(id)) && (tab[1 + strlen(id)] == '\t' || tab[1 + strlen(id)] == 0)) r = 1;
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
	return r;
}

static void ent_add(HTx *t, char kind, const char *a, const char *b, const char *c, unsigned crc)
{
	if (t->n >= 40) return;
	HEnt *e = &t->e[t->n++];
	memset(e, 0, sizeof *e);
	e->kind = kind;
	snprintf(e->a, sizeof e->a, "%s", a ? a : "");
	snprintf(e->b, sizeof e->b, "%s", b ? b : "");
	snprintf(e->c, sizeof e->c, "%s", c ? c : "");
	e->crc = crc;
}

static unsigned file_crc(const char *path, int *exists)
{
	char *t = hread(path, NULL);
	if (exists) *exists = t != NULL;
	unsigned c = t ? dr_crc32(t, strlen(t)) : 0;
	free(t);
	return c;
}

static int manifest_write(HTx *t)
{
	char p[800];
	snprintf(p, sizeof p, "%s/manifest", t->dir);
	char *buf = malloc(40 * 800 + 100);
	if (!buf) return -1;
	size_t l = 0;
	for (int i = 0; i < t->n; i++) {
		const HEnt *e = &t->e[i];
		l += (size_t)snprintf(buf + l, 800, "%c\t%s\t%s\t%s\t%08x\n", e->kind, e->a, e->b, e->c, e->crc);
	}
	/* manifest 在 root 擁有的資料夾裡，不經 hp 以外的路徑；用 hwrite 以外的簡單寫法 */
	FILE *f = fopen(p, "w");
	int ok = f && fwrite(buf, 1, l, f) == l;
	if (f && fclose(f)) ok = 0;
	free(buf);
	return ok ? 0 : -1;
}

static int tx_begin(HTx *t, const char *id)
{
	memset(t, 0, sizeof *t);
	snprintf(t->id, sizeof t->id, "%s", id);
	time_t now = time(NULL);
	struct tm tmv;
	localtime_r(&now, &tmv);
	char ts[32];
	strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", &tmv);
	snprintf(t->name, sizeof t->name, "%s-%s", ts, id);
	char base[600];
	hstate(base, sizeof base, "backup");
	if (hmkdirs(base) == 0) mkdir(base, 0700);
	snprintf(t->dir, sizeof t->dir, "%s/%s", base, t->name);
	if (mkdir(t->dir, 0700) && errno != EEXIST) return -1;
	return 0;
}

/* 先備份：檔案存在就複製一份（saved），不存在就記「absent」 */
static int tx_file(HTx *t, const char *path)
{
	char *c = hread(path, NULL);
	if (!c) { ent_add(t, 'F', path, "absent", "", 0); return 0; }
	char bp[900];
	snprintf(bp, sizeof bp, "%s/f%d.bak", t->dir, t->n);
	FILE *f = fopen(bp, "w");
	int ok = f && fwrite(c, 1, strlen(c), f) == strlen(c);
	if (f && fclose(f)) ok = 0;
	free(c);
	if (!ok) return -1;
	char nm[40];
	snprintf(nm, sizeof nm, "f%d.bak", t->n);
	ent_add(t, 'F', path, "saved", nm, 0);
	return 0;
}
static void tx_mode(HTx *t, const char *abs_path, mode_t oldm, mode_t newm)
{
	char o[16], n[16];
	snprintf(o, sizeof o, "%04o", (unsigned)(oldm & 07777));
	snprintf(n, sizeof n, "%04o", (unsigned)(newm & 07777));
	ent_add(t, 'M', abs_path, o, n, 0);
}
static void tx_finish_crcs(HTx *t)
{
	for (int i = 0; i < t->n; i++) if (t->e[i].kind == 'F') t->e[i].crc = file_crc(t->e[i].a, NULL);
}

static void index_add(const HTx *t)
{
	char p[700];
	hstate(p, sizeof p, "");
	if (hmkdirs(p) == 0) mkdir(p, 0755);
	chmod(p, 0755);
	hstate(p, sizeof p, "index");
	FILE *f = fopen(p, "a");
	if (f) { fprintf(f, "%s\t%s\t%ld\n", t->name, t->id, (long)time(NULL)); fclose(f); chmod(p, 0644); }
}
static void index_remove(const char *name)
{
	char p[700], tmp[720];
	hstate(p, sizeof p, "index");
	char *t = dr_slurp(p, NULL);
	if (!t) return;
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	FILE *f = fopen(tmp, "w");
	if (f) {
		for (char *l = t; *l; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			if (*l && strncmp(l, name, strlen(name))) fprintf(f, "%s\n", l);
			if (!nl) break;
			l = nl + 1;
		}
		fclose(f);
		chmod(tmp, 0644);
		rename(tmp, p);
	}
	free(t);
}

static void rootlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void rootlog(const char *fmt, ...)
{
	char p[700], msg[500];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	hstate(p, sizeof p, "log");
	char d[700];
	hstate(d, sizeof d, "");
	if (hmkdirs(d) == 0) mkdir(d, 0755);
	FILE *f = fopen(p, "a");
	if (f) { fprintf(f, "%ld\t%s\n", (long)time(NULL), msg); fclose(f); chmod(p, 0644); }
}

/* ---------------------------------------------------------------- 套用 */

static void msgclean(char *s) { for (; *s; s++) if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' '; }

/* 寫「不存在」的標記檔；已存在（不管是誰的）一律不動。回傳 0 成功、1 已經是我們的（略過）、-1 失敗 */
static int put_template(HTx *t, const char *path, const char *tpl, const char *id, char *err, size_t en)
{
	int fs = file_state(path, NULL);
	if (fs == 1) return 1;
	if (fs == 2) { snprintf(err, en, _("%s 已經存在，不是主機醫生放的，沒有覆蓋"), path); return -1; }
	char *c = hrender(tpl, id);
	if (!c) { snprintf(err, en, _("找不到範本 %s"), tpl); return -1; }
	if (tx_file(t, path)) { free(c); snprintf(err, en, "%s", _("備份失敗，沒有動任何東西")); return -1; }
	int r = hwrite_file(path, c, strlen(c), 0644);
	free(c);
	if (r) { snprintf(err, en, _("寫入 %s 失敗：%s"), path, strerror(errno)); return -1; }
	return 0;
}

static int pkg_install(HTx *t, int fam, const char *pkg, char *err, size_t en)
{
	char out[600];
	int r;
	if (fam == FAM_APT) { const char *av[] = { "apt-get", "install", "-y", "--no-install-recommends", pkg, NULL }; r = hrun(av, out, sizeof out, 600000); }
	else { const char *av[] = { "dnf", "install", "-y", "--setopt=install_weak_deps=False", pkg, NULL }; r = hrun(av, out, sizeof out, 600000); }
	if (r) { snprintf(err, en, _("安裝套件 %s 失敗（結束碼 %d）"), pkg, r); return -1; }
	ent_add(t, 'P', pkg, "", "", 0);
	return 0;
}

static void svc_enable_now(HTx *t, const char *unit)
{
	int was_en = unit_enabled(unit), was_act = unit_active(unit);
	ent_add(t, 'E', unit, was_en ? "1" : "0", was_act ? "1" : "0", 0);
	const char *av[] = { "systemctl", "enable", "--now", unit, NULL };
	hrun(av, NULL, 0, 60000);
}

static int apply_sysctl(HTx *t, const char *path, const char *tpl, const char *id, char *err, size_t en)
{
	char *txt = htemplate(tpl);
	if (!txt) { snprintf(err, en, _("找不到範本 %s"), tpl); return -1; }
	HKV kv[40];
	int nk = sysctl_kv(txt, kv, 40);
	free(txt);
	int r = put_template(t, path, tpl, id, err, en);
	if (r) return r;
	/* 記下目前的值，還原時可以立刻改回去（不用等重新開機） */
	for (int i = 0; i < nk; i++) { char cur[64]; if (proc_sys_get(kv[i].key, cur, sizeof cur) == 0) ent_add(t, 'K', kv[i].key, cur, "", 0); }
	char full[700];
	hp(full, sizeof full, path);
	const char *av[] = { "sysctl", "-p", *dr_root() ? path : full, NULL };
	char out[300];
	int rc = hrun(av, out, sizeof out, 20000);
	if (rc && rc != 127) rootlog("sysctl -p %s 回傳 %d（略過不影響設定檔）", path, rc);
	return 0;
}

static int apply_item(const HItem *it, HTx *t, int uid, const HCtx *c, char *err, size_t en)
{
	const char *id = it->id;
	if (!strcmp(id, "net-sysctl")) return apply_sysctl(t, "/etc/sysctl.d/90-pomelo-hardening.conf", "90-pomelo-hardening.conf", id, err, en);
	if (!strcmp(id, "sysctl-extra")) return apply_sysctl(t, "/etc/sysctl.d/91-pomelo-hardening-extra.conf", "91-pomelo-hardening-extra.conf", id, err, en);

	if (!strcmp(id, "auto-updates")) {
		char f[3][160];
		int nf;
		const char *pkg = auto_files(c->family, f, &nf);
		if (!pkg) { snprintf(err, en, "%s", _("不知道怎麼自動更新這個系統")); return -1; }
		const char *tpls[3];
		if (c->family == FAM_APT) tpls[0] = "apt-52pomelo-auto-security";
		else if (c->family == FAM_DNF5) tpls[0] = "dnf5-automatic.conf";
		else { tpls[0] = "dnf4-pomelo-automatic.conf"; tpls[1] = "dnf4-service-dropin.conf"; }
		const char *timer = auto_timer(c->family);
		int need_pkg = c->family == FAM_APT ? !hexists("/usr/bin/unattended-upgrade") : !(timer && unit_exists(timer));
		if (need_pkg && pkg_install(t, c->family, pkg, err, en)) return -1;
		for (int i = 0; i < nf; i++) { int r = put_template(t, f[i], tpls[i], id, err, en); if (r < 0) return -1; }
		if (c->family == FAM_DNF4) { ent_add(t, 'R', "daemon-reload", "", "", 0); const char *av[] = { "systemctl", "daemon-reload", NULL }; hrun(av, NULL, 0, 30000); }
		if (c->family == FAM_APT) {
			if (!unit_enabled("apt-daily.timer")) svc_enable_now(t, "apt-daily.timer");
			if (!unit_enabled("apt-daily-upgrade.timer")) svc_enable_now(t, "apt-daily-upgrade.timer");
		} else if (timer && !unit_enabled(timer)) svc_enable_now(t, timer);
		return 0;
	}

	if (!strcmp(id, "ssh-root")) {
		const char *path = "/etc/ssh/sshd_config.d/00-pomelo-hardening.conf";
		int r = put_template(t, path, "00-pomelo-hardening.conf", id, err, en);
		if (r) return r < 0 ? -1 : 1;
		{ char rs[300]; mkdir(hp(rs, sizeof rs, "/run/sshd"), 0755); }
		const char *av[] = { "sshd", "-t", NULL };
		char out[400];
		int rc = hrun(av, out, sizeof out, 20000);
		if (rc != 0 && rc != 127) {   /* 驗證沒過：這個檔留著會讓 sshd 起不來，立刻拿掉 */
			char full[700];
			unlink(hp(full, sizeof full, path));
			msgclean(out);
			snprintf(err, en, _("sshd -t 驗證沒過，已經拿掉剛放的檔案（%s）"), out);
			return -2;
		}
		const char *unit = unit_exists("sshd.service") ? "sshd" : "ssh";
		const char *av2[] = { "systemctl", "reload", unit, NULL };
		hrun(av2, NULL, 0, 20000);
		ent_add(t, 'R', "sshd-reload", unit, "", 0);
		return 0;
	}

	if (!strcmp(id, "perm-world")) {
		char bad[16][80];
		int n = world_bad(bad, 16);
		for (int i = 0; i < n; i++) {
			char full[700];
			struct stat st;
			hp(full, sizeof full, bad[i]);
			if (stat(full, &st)) continue;
			mode_t nm = (st.st_mode & 07777) & (mode_t)~S_IWOTH;
			if (!strcmp(bad[i], "/etc/shadow")) nm &= (mode_t)~(S_IROTH | S_IWOTH);
			tx_mode(t, full, st.st_mode, nm);
			if (chmod(full, nm)) { snprintf(err, en, _("改 %s 的權限失敗：%s"), bad[i], strerror(errno)); return -1; }
		}
		return 0;
	}

	if (!strcmp(id, "perm-ssh")) {
		const char *home = hhome(uid);
		char bad[20][300];
		if (!home) { snprintf(err, en, "%s", _("找不到家目錄")); return -1; }
		struct stat hs;
		if (stat(home, &hs) || (!test_mode() && (int)hs.st_uid != uid)) { snprintf(err, en, "%s", _("家目錄不是這個帳號的")); return -1; }
		int n = ssh_bad(home, bad, 20);
		for (int i = 0; i < n; i++) {
			struct stat st;
			if (lstat(bad[i], &st) || S_ISLNK(st.st_mode)) continue;
			mode_t nm = S_ISDIR(st.st_mode) ? 0700 : (st.st_mode & 0100) ? 0700 : 0600;   /* 本來就有執行位元的檔（少見）：只留給自己 */
			tx_mode(t, bad[i], st.st_mode, nm);
			if (chmod(bad[i], nm)) { snprintf(err, en, _("改 %s 的權限失敗：%s"), bad[i], strerror(errno)); return -1; }
		}
		return 0;
	}

	if (!strcmp(id, "perm-home")) {
		const char *home = hhome(uid);
		struct stat st;
		if (!home || stat(home, &st)) { snprintf(err, en, "%s", _("找不到家目錄")); return -1; }
		if (!test_mode() && (int)st.st_uid != uid) { snprintf(err, en, "%s", _("家目錄不是這個帳號的")); return -1; }
		mode_t nm = (st.st_mode & 07777) & (mode_t)~S_IRWXO;
		tx_mode(t, home, st.st_mode, nm);
		if (chmod(home, nm)) { snprintf(err, en, _("改家目錄權限失敗：%s"), strerror(errno)); return -1; }
		return 0;
	}

	if (!strcmp(id, "svc-cups-browsed")) {
		if (net_printers()) { snprintf(err, en, "%s", _("有設定網路印表機，不停用")); return -1; }
		int was_en = unit_enabled("cups-browsed.service"), was_act = unit_active("cups-browsed.service");
		ent_add(t, 'S', "cups-browsed.service", was_en ? "1" : "0", was_act ? "1" : "0", 0);
		const char *av[] = { "systemctl", "disable", "--now", "cups-browsed.service", NULL };
		if (hrun(av, NULL, 0, 30000) != 0) { snprintf(err, en, "%s", _("systemctl disable --now cups-browsed 沒有成功")); return -1; }
		return 0;
	}

	if (!strcmp(id, "firewall-inbound")) {
		int ufw_choice = have_ufw() || (!have_fwd() && c->family == FAM_APT);
		if (!strcmp(c->fw.kind, "firewalld") && c->fw.active) ufw_choice = 0;
		if (!strcmp(c->fw.kind, "ufw") && c->fw.enabled) ufw_choice = 1;
		const char *pk = ufw_choice ? "ufw" : "firewalld";
		if (ufw_choice ? !have_ufw() : !have_fwd()) {
			if (c->family == FAM_NONE) { snprintf(err, en, "%s", _("不知道怎麼安裝防火牆")); return -1; }
			if (pkg_install(t, c->family, pk, err, en)) return -1;
		}
		int ports[16], np = sshd_ports(ports, 16);
		int sshd_up = unit_active("ssh.service") || unit_active("sshd.service");
		if (ufw_choice) {
			static const char *const files[] = { "/etc/default/ufw", "/etc/ufw/ufw.conf", "/etc/ufw/user.rules", "/etc/ufw/user6.rules" };
			for (size_t i = 0; i < LEN(files); i++) if (tx_file(t, files[i])) { snprintf(err, en, "%s", _("備份 ufw 設定失敗，沒有動任何東西")); return -1; }
			ent_add(t, 'R', c->fw.enabled ? "ufw-reload" : "ufw-disable", "", "", 0);
			char out[300];
			const char *a1[] = { "ufw", "default", "deny", "incoming", NULL };
			const char *a2[] = { "ufw", "default", "allow", "outgoing", NULL };
			if (hrun(a1, out, sizeof out, 30000) || hrun(a2, out, sizeof out, 30000)) { snprintf(err, en, "%s", _("ufw 設定預設政策失敗")); return -3; }
			/* 保留 SSH：目前連線的來源一定放行；sshd 在跑但沒有連線時，放行 SSH 的埠，避免把自己鎖在外面 */
			if (c->sessions > 0 && c->srcs[0]) {
				char srcs[300];
				snprintf(srcs, sizeof srcs, "%s", c->srcs);
				for (char *s = strtok(srcs, ","); s; s = strtok(NULL, ",")) {
					for (int i = 0; i < np; i++) {
						char ps[16];
						snprintf(ps, sizeof ps, "%d", ports[i]);
						const char *a[] = { "ufw", "allow", "from", s, "to", "any", "port", ps, "proto", "tcp", NULL };
						hrun(a, NULL, 0, 30000);
					}
				}
			} else if (sshd_up) {
				for (int i = 0; i < np; i++) {
					char ps[24];
					snprintf(ps, sizeof ps, "%d/tcp", ports[i]);
					const char *a[] = { "ufw", "allow", ps, NULL };
					hrun(a, NULL, 0, 30000);
				}
			}
			const char *a3[] = { "ufw", "--force", "enable", NULL };
			if (hrun(a3, out, sizeof out, 60000)) { snprintf(err, en, "%s", _("ufw enable 沒有成功")); return -3; }
		} else {
			static const char *const files[] = { "/etc/firewalld/firewalld.conf", "/etc/firewalld/zones/public.xml" };
			for (size_t i = 0; i < LEN(files); i++) if (tx_file(t, files[i])) { snprintf(err, en, "%s", _("備份 firewalld 設定失敗，沒有動任何東西")); return -1; }
			if (!(c->fw.active && !strcmp(c->fw.kind, "firewalld"))) svc_enable_now(t, "firewalld.service");
			char z[64];
			fwd_zone(z, sizeof z);
			if (!strcmp(z, "trusted")) { const char *a[] = { "firewall-cmd", "--set-default-zone=public", NULL }; hrun(a, NULL, 0, 30000); }
			for (int i = 0; i < np; i++) {
				if (ports[i] == 22 || !(sshd_up || c->sessions > 0)) continue;
				char ps[32];
				snprintf(ps, sizeof ps, "--add-port=%d/tcp", ports[i]);
				const char *a[] = { "firewall-cmd", "--permanent", ps, NULL };
				hrun(a, NULL, 0, 30000);
			}
			ent_add(t, 'R', "firewalld-reload", "", "", 0);
			const char *rl[] = { "firewall-cmd", "--reload", NULL };
			hrun(rl, NULL, 0, 30000);
		}
		return 0;
	}
	snprintf(err, en, "%s", _("不認得的項目"));
	return -1;
}

/* ---------------------------------------------------------------- 還原 */

static void run_symbol(const char *sym, const char *arg)
{
	if (!strcmp(sym, "sshd-reload")) { const char *av[] = { "systemctl", "reload", arg && *arg ? arg : "ssh", NULL }; hrun(av, NULL, 0, 20000); }
	else if (!strcmp(sym, "daemon-reload")) hrun3("systemctl", "daemon-reload", NULL, 30000);
	else if (!strcmp(sym, "ufw-disable")) hrun3("ufw", "disable", NULL, 30000);
	else if (!strcmp(sym, "ufw-reload")) hrun3("ufw", "reload", NULL, 30000);
	else if (!strcmp(sym, "firewalld-reload")) hrun3("firewall-cmd", "--reload", NULL, 30000);
}

static int restore_one(const char *name, const char *id, FILE *out)
{
	char mp[800], dir[700];
	snprintf(dir, sizeof dir, "%s/backup/%s", HSTATE, name);
	hp(mp, sizeof mp, dir);
	char mfile[900];
	snprintf(mfile, sizeof mfile, "%s/manifest", mp);
	char *t = dr_slurp(mfile, NULL);
	if (!t) { fprintf(out, "ITEM\t%s\tfail\t%s\n", id, _("找不到備份的記錄")); return -1; }
	HEnt e[40];
	int n = 0;
	for (char *l = t; *l && n < 40; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		char *f[5];
		int k = 0;
		f[k++] = l;
		for (char *p = l; *p && k < 5; p++) if (*p == '\t') { *p = 0; f[k++] = p + 1; }
		if (k == 5 && f[0][0] && !f[0][1]) {
			HEnt *x = &e[n++];
			memset(x, 0, sizeof *x);
			x->kind = f[0][0];
			snprintf(x->a, sizeof x->a, "%s", f[1]);
			snprintf(x->b, sizeof x->b, "%s", f[2]);
			snprintf(x->c, sizeof x->c, "%s", f[3]);
			x->crc = (unsigned)strtoul(f[4], NULL, 16);
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
	char notes[600] = "";
	int fails = 0;
	/* 兩輪（都是反向）：先還原 sysctl 原值、檔案、權限；再還原服務與重新載入（ufw disable 之類會自己改設定檔，所以放在檔案還原之後） */
	for (int pass = 0; pass < 2; pass++)
	for (int i = n - 1; i >= 0; i--) {
		HEnt *x = &e[i];
		int second = x->kind == 'S' || x->kind == 'E' || x->kind == 'R';
		if (second != (pass == 1)) continue;
		if (x->kind == 'K') {
			char kv[220];
			snprintf(kv, sizeof kv, "%s=%s", x->a, x->b);
			int ok = 1;
			for (char *c = x->a; *c; c++) if (!isalnum((unsigned char)*c) && *c != '.' && *c != '_' && *c != '-') ok = 0;
			if (ok) { const char *av[] = { "sysctl", "-w", kv, NULL }; hrun(av, NULL, 0, 10000); }
		} else if (x->kind == 'F') {
			if (strncmp(x->a, "/etc/", 5) || strstr(x->a, "..")) { fails++; continue; }
			int ex;
			unsigned cur = file_crc(x->a, &ex);
			char fullp[700];
			hp(fullp, sizeof fullp, x->a);
			if (x->crc && ex && cur != x->crc) {
				size_t l = strlen(notes);
				snprintf(notes + l, sizeof notes - l, _("%s 在套用之後被你改過，沒有動它（備份在 %s）；"), x->a, mfile);
				continue;
			}
			if (!strcmp(x->b, "absent")) { if (ex) unlink(fullp); }
			else {
				char bp[900];
				snprintf(bp, sizeof bp, "%s/%s", mp, x->c);
				size_t bl;
				char *c = dr_slurp(bp, &bl);
				if (!c) { fails++; continue; }
				unlink(fullp);
				if (hwrite_file(x->a, c, bl, 0644)) fails++;
				free(c);
			}
		} else if (x->kind == 'M') {
			char fullp[700];
			struct stat st;
			if (x->a[0] != '/') continue;
			snprintf(fullp, sizeof fullp, "%s", x->a);
			if (lstat(fullp, &st) || S_ISLNK(st.st_mode)) continue;
			unsigned cur = (unsigned)(st.st_mode & 07777), want_now = (unsigned)strtoul(x->c, NULL, 8), old = (unsigned)strtoul(x->b, NULL, 8);
			if (cur != want_now) { size_t l = strlen(notes); snprintf(notes + l, sizeof notes - l, _("%s 的權限套用後被你改過，沒有動它；"), x->a); continue; }
			if (chmod(fullp, (mode_t)old)) fails++;
		} else if (x->kind == 'S') {
			if (!strcmp(x->b, "1")) hrun3("systemctl", "enable", x->a, 30000);
			if (!strcmp(x->c, "1")) hrun3("systemctl", "start", x->a, 30000);
		} else if (x->kind == 'E') {
			if (!strcmp(x->b, "0")) { const char *av[] = { "systemctl", "disable", "--now", x->a, NULL }; hrun(av, NULL, 0, 30000); }
		} else if (x->kind == 'R') run_symbol(x->a, x->b);
		else if (x->kind == 'P') {
			size_t l = strlen(notes);
			snprintf(notes + l, sizeof notes - l, _("套件 %s 是套用時安裝的，不會移除；"), x->a);
		}
	}
	index_remove(name);
	rootlog("restore %s %s fails=%d", id, name, fails);
	msgclean(notes);
	{ size_t nl_ = strlen(notes), sl_ = strlen("；"); if (nl_ >= sl_ && !strcmp(notes + nl_ - sl_, "；")) notes[nl_ - sl_] = 0; }
	fprintf(out, "ITEM\t%s\t%s\t%s\n", id, fails ? "fail" : "ok", notes[0] ? notes : _("已還原"));
	return fails ? -1 : 0;
}

/* 還原：id＝NULL 全部（最新的先）；回傳成功還原的項目數，失敗的項目另外印 */
int dr_hard_restore(const char *id, FILE *out)
{
	char p[700];
	char *t = dr_slurp(hstate(p, sizeof p, "index"), NULL);
	if (!t) { fprintf(out, "DONE\trestore\t0\t0\n"); return 0; }
	char *lines[200];
	int nl = 0;
	for (char *l = t; *l && nl < 200; ) {
		char *e = strchr(l, '\n');
		if (e) *e = 0;
		if (*l) lines[nl++] = l;
		if (!e) break;
		l = e + 1;
	}
	int ok = 0, bad = 0;
	for (int i = nl - 1; i >= 0; i--) {
		char name[100], iid[40];
		if (sscanf(lines[i], "%99[^\t]\t%39[^\t]", name, iid) != 2) continue;
		if (id && strcmp(id, iid)) continue;
		if (restore_one(name, iid, out) == 0) ok++; else bad++;
	}
	free(t);
	fprintf(out, "DONE\trestore\t%d\t%d\n", ok, bad);
	return ok;
}

/* ---------------------------------------------------------------- 套用（管理員） */

/* 套用。ids＝NULL：依 level 選（level 1 基本、2 建議）；有 ids 就只做那些。confirm_risk：有警告的項目要這個才做。
 * 輸出：每項一行「ITEM\t項目\tok|skip|fail\t說明」，最後「DONE\tapply\t成功\t略過\t失敗」。回傳成功的項目數 */
int dr_hard_apply(int level, const char *const *ids, int nids, int confirm_risk, int uid, FILE *out)
{
	if (geteuid() != 0 && !test_mode()) { fprintf(out, "DONE\tapply\t0\t0\t%d\n", 1); return 0; }
	HCtx c;
	ctx_init(&c);
	c.uid = uid;
	int okn = 0, skipn = 0, failn = 0;
	for (int i = 0; i < NITEMS; i++) {
		const HItem *it = &ITEMS[i];
		int sel = 0;
		if (ids) { for (int k = 0; k < nids; k++) if (!strcmp(ids[k], it->id)) sel = 1; }
		else sel = it->level <= level;
		if (!sel) continue;
		DrHard d;
		memset(&d, 0, sizeof d);
		it->detect(&d, &c);
		char msg[700] = "";
		if (d.status == HD_ON) { fprintf(out, "ITEM\t%s\tskip\t%s\n", it->id, _("已經套用過了，不重複做")); skipn++; continue; }
		if (d.status == HD_NA || d.status == HD_KEEP) { snprintf(msg, sizeof msg, "%s", d.note); msgclean(msg); fprintf(out, "ITEM\t%s\tskip\t%s\n", it->id, msg); skipn++; continue; }
		if (d.status == HD_WARN && !confirm_risk) { snprintf(msg, sizeof msg, "%s", _("有警告，沒有明確確認，所以沒有套用")); fprintf(out, "ITEM\t%s\tskip\t%s\n", it->id, msg); skipn++; continue; }
		if (!d.can_apply) { fprintf(out, "ITEM\t%s\tskip\t%s\n", it->id, _("這台電腦不能處理")); skipn++; continue; }
		HTx t;
		if (tx_begin(&t, it->id)) { fprintf(out, "ITEM\t%s\tfail\t%s\n", it->id, _("無法建立備份資料夾，沒有動任何東西")); failn++; continue; }
		int rc = apply_item(it, &t, uid, &c, msg, sizeof msg);
		if (rc == 0 || rc == 1) {
			tx_finish_crcs(&t);
			if (manifest_write(&t)) { snprintf(msg, sizeof msg, "%s", _("備份記錄寫入失敗，已還原")); manifest_write(&t); rc = -9; }
		}
		if (rc == 0 || rc == 1) {
			index_add(&t);
			rootlog("apply %s %s", it->id, t.name);
			fprintf(out, "ITEM\t%s\tok\t%s\n", it->id, rc == 1 ? _("已經是主機醫生的設定") : _("已套用"));
			okn++;
		} else {
			/* 失敗：把已經動過的反向還原，不留半套 */
			tx_finish_crcs(&t);
			manifest_write(&t);
			index_add(&t);
			FILE *nul = fopen("/dev/null", "w");
			restore_one(t.name, it->id, nul ? nul : out);
			if (nul) fclose(nul);
			msgclean(msg);
			fprintf(out, "ITEM\t%s\tfail\t%s\n", it->id, msg[0] ? msg : _("沒有成功，已還原"));
			failn++;
		}
	}
	fprintf(out, "DONE\tapply\t%d\t%d\t%d\n", okn, skipn, failn);
	return okn;
}

/* ---------------------------------------------------------------- 管理員那一份（pomelo-doctor --harden-admin） */

/* 用法（參數逐項驗證，其他一律拒絕、結束碼 2；pkexec 會清環境變數，這裡也不信任環境）：
 *   apply 等級或項目 [--confirm-risk]    等級＝basic／recommended；項目＝用逗號隔開的項目代號（只能是白名單裡的）
 *   restore [項目]                        還原（沒寫項目＝全部）
 * 沒有任何參數可以指定路徑、指令或範本，所以不能被拿來寫任意檔案。 */
int dr_hard_admin_main(int argc, char **argv, FILE *out)
{
	if (!test_mode()) { unsetenv("POMELO_DOCTOR_ROOT"); unsetenv("POMELO_DOCTOR_HARDEN_BIN"); unsetenv("POMELO_DOCTOR_HARDEN_SHARE"); unsetenv("HOME"); }
	if (argc < 1) return 2;
	if (geteuid() != 0 && !test_mode()) { fprintf(out, "DONE\terror\tneed-root\n"); return 2; }
	int uid = 0;
	const char *pu = getenv("PKEXEC_UID");
	if (pu && *pu) uid = atoi(pu);
	else if (getenv("SUDO_UID")) uid = atoi(getenv("SUDO_UID"));
	else if (test_mode() && getenv("POMELO_DOCTOR_HARDEN_UID")) uid = atoi(getenv("POMELO_DOCTOR_HARDEN_UID"));
	umask(022);
	if (!strcmp(argv[0], "apply")) {
		if (argc < 2 || argc > 3) return 2;
		int risk = 0;
		if (argc == 3) { if (strcmp(argv[2], "--confirm-risk")) return 2; risk = 1; }
		const char *ids[DR_HARD_MAX];
		int n = 0, level = 0;
		char *spec = strdup(argv[1]);
		if (!spec) return 2;
		if (!strcmp(spec, "basic")) level = 1;
		else if (!strcmp(spec, "recommended")) level = 2;
		else {
			if (strlen(spec) > 400) { free(spec); return 2; }
			for (char *t = strtok(spec, ","); t; t = strtok(NULL, ",")) {
				if (!dr_hard_valid_id(t) || n >= DR_HARD_MAX) { free(spec); return 2; }
				ids[n++] = t;
			}
			if (!n) { free(spec); return 2; }
		}
		int ok = dr_hard_apply(level, level ? NULL : ids, n, risk, uid, out);
		(void)ok;
		free(spec);
		return 0;
	}
	if (!strcmp(argv[0], "restore")) {
		if (argc > 2) return 2;
		if (argc == 2 && !dr_hard_valid_id(argv[1])) return 2;
		dr_hard_restore(argc == 2 ? argv[1] : NULL, out);
		return 0;
	}
	return 2;
}

/* 把管理員那一份的輸出記進使用者的歷史（history.log 的 H 行）；回傳成功的項目數 */
int dr_hard_record_output(const char *text, const char *act, const char *by)
{
	DrHardEv e;
	memset(&e, 0, sizeof e);
	e.ts = time(NULL);
	snprintf(e.act, sizeof e.act, "%s", act);
	snprintf(e.by, sizeof e.by, "%s", by);
	char *t = strdup(text ? text : "");
	if (!t) return 0;
	for (char *l = t; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		char id[40], st[12];
		if (sscanf(l, "ITEM\t%39[^\t]\t%11[^\t]", id, st) == 2) {
			if (!strcmp(st, "ok")) {
				e.ok++;
				size_t k = strlen(e.items);
				snprintf(e.items + k, sizeof e.items - k, "%s%s", k ? "," : "", id);
			} else if (!strcmp(st, "skip")) e.skip++;
			else e.fail++;
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
	const char *dir = dr_dir();
	if (dir && (e.ok || e.skip || e.fail)) dr_store_add_hard(dir, &e);
	return e.ok;
}
