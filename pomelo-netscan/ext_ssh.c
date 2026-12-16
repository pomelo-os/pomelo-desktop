/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ext_ssh.c — 已授權主機的弱點檢查（SSH 唯讀、無代理）
 *
 * 設計：
 *  - 用系統的 ssh 執行檔（fork/exec，argv 陣列，不經 shell），不實作 SSH 協定、不依賴 libssh。
 *  - 對方只會執行一件事：「sh -s」，指令稿從標準輸入送進去。指令稿是這個檔案裡寫死的白名單（SCRIPT），
 *    不接受任何外部輸入，也不會把任何使用者輸入插進指令稿。ext_ssh_script_lint() 會檢查沒有寫入類指令與重新導向到檔案。
 *  - 不寫入對方任何檔案、不安裝任何東西；連線在指令稿結束後關閉。對方 auth.log 會留下一筆 SSH 登入紀錄。
 *  - 主機金鑰用專用的 known_hosts 驗證，StrictHostKeyChecking 固定是 yes；第一次連線只顯示指紋，由使用者確認後才加入。
 *  - 只用使用者提供的金鑰或 ssh-agent；BatchMode，不接受密碼、不猜帳密、不試其他帳號。
 *  - 無權限讀的項目標示「無法檢查」，不猜。 */
#include "ext.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>

/* ---------------------------------------------------------------- 白名單指令稿（唯一會送到對方的內容） */
static const char SCRIPT[] =
"LC_ALL=C; export LC_ALL\n"
"echo '@@begin'\n"
"echo '@@os'; cat /etc/os-release </dev/null 2>/dev/null; uname -srm </dev/null 2>/dev/null\n"
"echo '@@pkg-dpkg'; command -v dpkg-query >/dev/null 2>&1 && dpkg-query -W -f='${Package}\\t${Version}\\t${db:Status-Abbrev}\\n' </dev/null 2>/dev/null\n"
"echo '@@pkg-rpm'; command -v rpm >/dev/null 2>&1 && rpm -qa --qf '%{NAME}\\t%{VERSION}-%{RELEASE}\\n' </dev/null 2>/dev/null\n"
"echo '@@updates'; command -v apt-get >/dev/null 2>&1 && apt-get -s -o Debug::NoLocking=1 dist-upgrade </dev/null 2>/dev/null | grep '^Inst' | cut -c1-160 | head -n 400\n"
"echo '@@sshd'; (sshd -T </dev/null 2>&1 || /usr/sbin/sshd -T </dev/null 2>&1) | head -n 200\n"
"echo '@@sshd_config'; cat /etc/ssh/sshd_config /etc/ssh/sshd_config.d/*.conf </dev/null 2>/dev/null | grep -v '^[[:space:]]*#' | grep -v '^[[:space:]]*$' | head -n 200\n"
"echo '@@fw'; for s in firewalld ufw nftables; do printf 'svc %s ' $s; systemctl is-active $s </dev/null 2>&1; done; iptables -S </dev/null 2>&1 | head -n 20\n"
"echo '@@listen'; ss -H -tulpn </dev/null 2>/dev/null | head -n 100\n"
"echo '@@sudoers'; if [ -r /etc/sudoers ]; then grep -rs NOPASSWD /etc/sudoers /etc/sudoers.d </dev/null | head -n 50; echo '@@readable'; else echo '@@denied'; fi\n"
"echo '@@worldw'; nice -n 19 find /etc /usr /var /opt /srv /home -xdev -maxdepth 6 -type d -perm -0002 ! -perm -1000 </dev/null 2>/dev/null | head -n 50\n"
"echo '@@shadow'; if [ -r /etc/shadow ]; then awk -F: '$2==\"\" {print $1}' /etc/shadow; echo '@@readable'; else echo '@@denied'; fi\n"
"echo '@@autoupd'; cat /etc/apt/apt.conf.d/20auto-upgrades </dev/null 2>/dev/null; for s in unattended-upgrades dnf-automatic.timer dnf-automatic-install.timer; do printf 'svc %s ' $s; systemctl is-enabled $s </dev/null 2>&1; done\n"
"echo '@@time'; timedatectl show -p NTPSynchronized -p Timezone </dev/null 2>&1; for s in chronyd chrony systemd-timesyncd ntp ntpd; do printf 'svc %s ' $s; systemctl is-active $s </dev/null 2>&1; done\n"
"echo '@@end'\n";
static const char VERIFY_SCRIPT[] = "echo pomelo-netscan-verify\n";

int ext_ssh_script(char *out, size_t n) { return snprintf(out, n, "%s", SCRIPT); }
/* 自我檢查：重新導向只能到 /dev/null 或 &1；沒有寫入／安裝／提權類指令；沒有命令替換 */
static int lint_one(const char *s, char *why, size_t wn)
{
	for (const char *p = s; *p; p++) {
		if (*p == '>') {
			if (strncmp(p, ">/dev/null", 10) && strncmp(p, ">&1", 3)) { snprintf(why, wn, "重新導向到檔案：%.30s", p); return -1; }
			if (p[1] == '>') { snprintf(why, wn, "附加寫入"); return -1; }
		}
		if (*p == '`' || (p[0] == '$' && p[1] == '(')) { snprintf(why, wn, "命令替換"); return -1; }
	}
	static const char *const deny[] = { " rm ", " mv ", " cp ", "tee ", " dd ", "chmod", "chown", "touch ", "mkdir", "curl", "wget", " install ", "kill", "sudo ", " sudo", " su ", "eval ", "apt-get install", "apt-get upgrade", "apt-get update", "dnf ", "yum ", "systemctl start", "systemctl stop", "systemctl restart", "systemctl enable", "systemctl disable", "ssh ", "nc ", "ncat", "bash", "python", "perl", "useradd", "passwd", "iptables -A", "iptables -I", "iptables -F", "sed -i", NULL };
	for (int i = 0; deny[i]; i++) if (strstr(s, deny[i])) { snprintf(why, wn, "不允許的指令：%s", deny[i]); return -1; }
	return 0;
}
int ext_ssh_script_lint(char *why, size_t wn)
{
	why[0] = 0;
	if (lint_one(SCRIPT, why, wn)) return -1;
	return lint_one(VERIFY_SCRIPT, why, wn);
}

/* ---------------------------------------------------------------- 子行程 */
/* 用 argv 執行（不經 shell）；stdin 送 in；收集 stdout（最多 cap-1）與 stderr 前 400 位元組；timeout_ms 後或要求停止就殺掉。回傳結束碼；-1＝無法執行；-2＝逾時／停止 */
static int run_cmd(char *const argv[], const char *in, char *out, size_t cap, char *err, size_t en, int timeout_ms, volatile int *stop, const char *ssh_sock)
{
	int pi[2], po[2], pe[2];
	if (pipe2(pi, O_CLOEXEC) || pipe2(po, O_CLOEXEC) || pipe2(pe, O_CLOEXEC)) return -1;
	pid_t pid = fork();
	if (pid < 0) return -1;
	if (pid == 0) {
		dup2(pi[0], 0); dup2(po[1], 1); dup2(pe[1], 2);
		const char *path = getenv("PATH"), *home = getenv("HOME");
		clearenv();
		setenv("PATH", path ? path : "/usr/bin:/bin", 1);
		setenv("HOME", home ? home : "/tmp", 1);
		setenv("LC_ALL", "C", 1);
		if (ssh_sock) setenv("SSH_AUTH_SOCK", ssh_sock, 1);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(pi[0]); close(po[1]); close(pe[1]);
	size_t inl = in ? strlen(in) : 0, sent = 0, no = 0, ne = 0;
	if (!inl) { close(pi[1]); pi[1] = -1; }
	if (out && cap) out[0] = 0;
	if (err && en) err[0] = 0;
	long end = ns_ms() + timeout_ms;
	int killed = 0;
	signal(SIGPIPE, SIG_IGN);
	for (;;) {
		if ((stop && *stop) || ns_ms() > end) { kill(pid, SIGKILL); killed = 1; break; }
		struct pollfd pf[3] = { { pi[1], POLLOUT, 0 }, { po[0], POLLIN, 0 }, { pe[0], POLLIN, 0 } };
		if (pi[1] < 0) pf[0].fd = -1;
		if (po[0] < 0) pf[1].fd = -1;
		if (pe[0] < 0) pf[2].fd = -1;
		if (pf[0].fd < 0 && pf[1].fd < 0 && pf[2].fd < 0) break;
		if (poll(pf, 3, 200) < 0 && errno != EINTR) break;
		if (pf[0].fd >= 0 && (pf[0].revents & (POLLOUT | POLLERR))) {
			ssize_t w = write(pi[1], in + sent, inl - sent);
			if (w > 0) sent += (size_t)w;
			if (w < 0 || sent >= inl) { close(pi[1]); pi[1] = -1; }
		}
		if (pf[1].fd >= 0 && (pf[1].revents & (POLLIN | POLLHUP))) {
			char b[4096];
			ssize_t r = read(po[0], b, sizeof b);
			if (r <= 0) { close(po[0]); po[0] = -1; }
			else if (out && no + (size_t)r < cap) { memcpy(out + no, b, (size_t)r); no += (size_t)r; out[no] = 0; }
			else if (no + (size_t)r >= cap) { kill(pid, SIGKILL); killed = 1; break; }       /* 輸出過大：中止 */
		}
		if (pf[2].fd >= 0 && (pf[2].revents & (POLLIN | POLLHUP))) {
			char b[512];
			ssize_t r = read(pe[0], b, sizeof b);
			if (r <= 0) { close(pe[0]); pe[0] = -1; }
			else if (err && ne + (size_t)r < en) { memcpy(err + ne, b, (size_t)r); ne += (size_t)r; err[ne] = 0; }
		}
	}
	if (pi[1] >= 0) close(pi[1]);
	if (po[0] >= 0) close(po[0]);
	if (pe[0] >= 0) close(pe[0]);
	int st = 0;
	waitpid(pid, &st, 0);
	if (killed) return -2;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* ---------------------------------------------------------------- known_hosts 與指紋 */
const char *ext_ssh_known_path(const ExtScope *s, char *out, size_t n)
{
	ExtSettings st;
	ext_settings_load(&st);
	if (st.ssh_known[0] == '/') { ns_cpy(out, n, st.ssh_known); return out; }
	if (s->customer[0] && ext_cust_valid(s->customer)) { char d[600]; ext_cust_dir(s->customer, d, sizeof d); ns_mkdir_p(d); snprintf(out, n, "%s/known_hosts", d); }
	else { snprintf(out, n, "%s/adhoc", ns_data_dir()); ns_mkdir_p(out); strncat(out, "/known_hosts", n - strlen(out) - 1); }
	return out;
}
static int known_has(const char *kh, const char *alias)
{
	char *a[] = { "ssh-keygen", "-F", (char *)alias, "-f", (char *)kh, NULL };
	if (access(kh, F_OK)) return 0;
	char o[600];
	return run_cmd(a, NULL, o, sizeof o, NULL, 0, 5000, NULL, NULL) == 0 && o[0];
}
int ext_ssh_fingerprint(ExtCtx *c, const ExtTarget *t, const ExtSshEnt *e, char *fp, size_t fn, char *line, size_t ln)
{
	char ips[8][46], why[200];
	if (!ext_resolve(c, t->host, ips, 8)) return -1;
	if (ext_permit(c, t->host, ips[0], why, sizeof why)) return -1;
	char port[8];
	snprintf(port, sizeof port, "%d", e->port ? e->port : 22);
	char *a[] = { "ssh-keyscan", "-T", "8", "-p", port, "-t", "ed25519,ecdsa,rsa", ips[0], NULL };
	char out[4000];
	int rc = run_cmd(a, NULL, out, sizeof out, NULL, 0, 15000, c->stop, NULL);
	if (rc != 0 && !out[0]) return -1;
	char best[1200] = "";
	int bestrank = 9;
	for (char *ln2 = strtok(out, "\n"); ln2; ln2 = strtok(NULL, "\n")) {
		if (*ln2 == '#') continue;
		char host[64], type[40], key[900];
		if (sscanf(ln2, "%63s %39s %899s", host, type, key) != 3) continue;
		int rank = !strcmp(type, "ssh-ed25519") ? 0 : !strncmp(type, "ecdsa", 5) ? 1 : 2;
		if (rank < bestrank) { bestrank = rank; snprintf(best, sizeof best, "%s %s %s", t->host, type, key); }
	}
	if (!best[0]) return -1;
	if (line) ns_cpy(line, ln, best);
	/* 指紋：寫到本機暫存檔讓 ssh-keygen 算 */
	char tmp[700];
	snprintf(tmp, sizeof tmp, "%s/adhoc", ns_data_dir());
	ns_mkdir_p(tmp);
	strncat(tmp, "/fp-XXXXXX", sizeof tmp - strlen(tmp) - 1);
	int fd = mkstemp(tmp);
	if (fd < 0) return -1;
	if (write(fd, best, strlen(best)) < 0 || write(fd, "\n", 1) < 0) {}
	close(fd);
	char *b[] = { "ssh-keygen", "-l", "-E", "sha256", "-f", tmp, NULL };
	char fo[400];
	int r2 = run_cmd(b, NULL, fo, sizeof fo, NULL, 0, 5000, NULL, NULL);
	unlink(tmp);
	if (r2 != 0) return -1;
	char *s = strstr(fo, "SHA256:");
	if (!s) return -1;
	size_t l = strcspn(s, " \n");
	snprintf(fp, fn, "%.*s", (int)l, s);
	return 0;
}
int ext_ssh_trust(const ExtSshEnt *e, const char *alias, const char *line)
{
	(void)e;
	(void)alias;
	return line ? 0 : -1;       /* 實際寫入由 trust_write 完成（需要 known_hosts 路徑） */
}
static int trust_write(const char *kh, const char *line)
{
	char dir[700];
	ns_cpy(dir, sizeof dir, kh);
	char *sl = strrchr(dir, '/');
	if (sl) { *sl = 0; ns_mkdir_p(dir); }
	int fd = open(kh, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
	if (fd < 0) return -1;
	int rc = (write(fd, line, strlen(line)) < 0 || write(fd, "\n", 1) < 0) ? -1 : 0;
	close(fd);
	return rc;
}

/* ---------------------------------------------------------------- 執行 */
static int ssh_exec(ExtCtx *c, const ExtTarget *t, const ExtSshEnt *e, const char *ip, const char *script, char *out, size_t cap, char *err, size_t en, int *rc)
{
	char kh[700], port[8], to[16], opt_alias[300], opt_kh[760];
	ext_ssh_known_path(c->scope, kh, sizeof kh);
	ExtSettings st;
	ext_settings_load(&st);
	snprintf(port, sizeof port, "%d", e->port ? e->port : 22);
	snprintf(to, sizeof to, "%d", st.ssh_timeout);
	snprintf(opt_alias, sizeof opt_alias, "HostKeyAlias=%s", t->host);
	snprintf(opt_kh, sizeof opt_kh, "UserKnownHostsFile=%s", kh);
	char *argv[40];
	int k = 0;
	argv[k++] = "ssh"; argv[k++] = "-F"; argv[k++] = "/dev/null"; argv[k++] = "-T";
	argv[k++] = "-p"; argv[k++] = port; argv[k++] = "-l"; argv[k++] = (char *)e->user;
	static const char *const fixed[] = { "BatchMode=yes", "StrictHostKeyChecking=yes", "GlobalKnownHostsFile=/dev/null", "CheckHostIP=no", "UpdateHostKeys=no",
	                                      "PasswordAuthentication=no", "KbdInteractiveAuthentication=no", "ForwardAgent=no", "ForwardX11=no", "ClearAllForwardings=yes",
	                                      "ProxyCommand=none", "PermitLocalCommand=no", "ServerAliveInterval=10", "ServerAliveCountMax=3", "LogLevel=ERROR", NULL };
	for (int i = 0; fixed[i]; i++) { argv[k++] = "-o"; argv[k++] = (char *)fixed[i]; }
	argv[k++] = "-o"; argv[k++] = opt_kh;
	argv[k++] = "-o"; argv[k++] = opt_alias;
	char ct[40];
	snprintf(ct, sizeof ct, "ConnectTimeout=%s", to);
	argv[k++] = "-o"; argv[k++] = ct;
	if (e->key[0]) { argv[k++] = "-o"; argv[k++] = "IdentitiesOnly=yes"; argv[k++] = "-i"; argv[k++] = (char *)e->key; }
	argv[k++] = (char *)ip;
	argv[k++] = "--";
	argv[k++] = "sh"; argv[k++] = "-s";
	argv[k] = NULL;
	*rc = run_cmd(argv, script, out, cap, err, en, 120000, c->stop, getenv("SSH_AUTH_SOCK"));
	return 0;
}
/* 0＝已知或剛確認；1＝指紋尚未確認（fp 是目前看到的）；-1＝取不到金鑰。永遠不自動接受：要有使用者提供的指紋且完全相符 */
static int ensure_known(ExtCtx *c, const ExtTarget *t, const ExtSshEnt *e, char *fp, size_t fpn)
{
	char kh[700], line[1300];
	ext_ssh_known_path(c->scope, kh, sizeof kh);
	if (known_has(kh, t->host)) return 0;
	if (ext_ssh_fingerprint(c, t, e, fp, fpn, line, sizeof line)) return -1;
	if (c->ssh_accept_fp[0] && !strcmp(c->ssh_accept_fp, fp)) { trust_write(kh, line); return 0; }
	return 1;
}
int ext_ssh_verify(ExtCtx *c, const ExtTarget *t, const ExtSshEnt *e, char *why, size_t wn)
{
	char ips[8][46];
	if (!e || !e->user[0]) { snprintf(why, wn, "%s", _("沒有 SSH 登入資訊")); return -1; }
	if (!ext_resolve(c, t->host, ips, 8)) { snprintf(why, wn, "%s", _("解析不到位址")); return -1; }
	char pw[200], fp[120] = "";
	int kn = ensure_known(c, t, e, fp, sizeof fp);
	if (kn == 1) { snprintf(why, wn, _("SSH 主機指紋 %s 尚未確認：與客戶確認後用 --ssh-accept-hostkey 帶入（或在視窗內確認）"), fp); return -1; }
	if (kn < 0) { snprintf(why, wn, "%s", _("取不到 SSH 主機金鑰")); return -1; }
	if (ext_permit(c, t->host, ips[0], pw, sizeof pw)) { snprintf(why, wn, "%s", pw); return -1; }
	char out[400], err[400];
	int rc;
	ssh_exec(c, t, e, ips[0], VERIFY_SCRIPT, out, sizeof out, err, sizeof err, &rc);
	if (rc == 0 && strstr(out, "pomelo-netscan-verify")) return 0;
	snprintf(why, wn, _("登入失敗（結束碼 %d）：%.120s"), rc, err);
	return -1;
}

/* ---------------------------------------------------------------- dpkg 版本比較 */
static int dord(int ch) { if (ch == '~') return -1; if (!ch) return 0; if (isalpha(ch)) return ch; return ch + 256; }
static int dpkg_part(const char *a, const char *b)
{
	while (*a || *b) {
		int fd = 0;
		while ((*a && !isdigit((unsigned char)*a)) || (*b && !isdigit((unsigned char)*b))) {
			int ac = dord((unsigned char)*a), bc = dord((unsigned char)*b);
			if (ac != bc) return ac < bc ? -1 : 1;
			if (*a) a++;
			if (*b) b++;
		}
		while (*a == '0') a++;
		while (*b == '0') b++;
		while (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) { if (!fd) fd = *a - *b; a++; b++; }
		if (isdigit((unsigned char)*a)) return 1;
		if (isdigit((unsigned char)*b)) return -1;
		if (fd) return fd < 0 ? -1 : 1;
	}
	return 0;
}
int dpkg_vercmp(const char *a, const char *b)
{
	long ea = 0, eb = 0;
	const char *ca = strchr(a, ':'), *cb = strchr(b, ':');
	if (ca) { ea = atol(a); a = ca + 1; }
	if (cb) { eb = atol(b); b = cb + 1; }
	if (ea != eb) return ea < eb ? -1 : 1;
	char ua[200], ra[100] = "", ub[200], rb[100] = "";
	ns_cpy(ua, sizeof ua, a); ns_cpy(ub, sizeof ub, b);
	char *h = strrchr(ua, '-');
	if (h) { *h = 0; ns_cpy(ra, sizeof ra, h + 1); }
	h = strrchr(ub, '-');
	if (h) { *h = 0; ns_cpy(rb, sizeof rb, h + 1); }
	int c = dpkg_part(ua, ub);
	return c ? c : dpkg_part(ra, rb);
}

/* ---------------------------------------------------------------- 分析 */
static const char *const SECS[] = { "begin", "os", "pkg-dpkg", "pkg-rpm", "updates", "sshd", "sshd_config", "fw", "listen", "sudoers", "worldw", "shadow", "autoupd", "time", "end", NULL };
static int is_sec_start(const char *p)
{
	if (strncmp(p, "@@", 2)) return 0;
	for (int i = 0; SECS[i]; i++) { size_t l = strlen(SECS[i]); if (!strncmp(p + 2, SECS[i], l) && (p[2 + l] == '\n' || !p[2 + l])) return 1; }
	return 0;
}
static char *section(const char *out, const char *name, size_t *len)
{
	char key[40];
	snprintf(key, sizeof key, "@@%s\n", name);
	const char *p = strstr(out, key);
	if (!p) return NULL;
	p += strlen(key);
	const char *e = p;
	while (*e && !(is_sec_start(e) && (e == p || e[-1] == '\n'))) { const char *nl = strchr(e, '\n'); if (!nl) { e += strlen(e); break; } e = nl + 1; }
	if (len) *len = (size_t)(e - p);
	return (char *)p;
}
static char *sec_dup(const char *out, const char *name)
{
	size_t l;
	const char *s = section(out, name, &l);
	if (!s) return NULL;
	char *d = malloc(l + 2);
	if (!d) return NULL;
	memcpy(d, s, l);
	d[l] = 0;
	return d;
}
static int starts_word(const char *l, const char *w) { size_t n = strlen(w); return !strncasecmp(l, w, n) && (l[n] == ' ' || l[n] == '\t' || l[n] == '=' || !l[n]); }
static const char *val_of(const char *l) { l += strcspn(l, " \t="); while (*l == ' ' || *l == '\t' || *l == '=') l++; return l; }
static int denied_text(const char *s) { return !s || !*s || strcasestr(s, "permission denied") || strcasestr(s, "must be root") || strcasestr(s, "no hostkeys") || strcasestr(s, "not found") || strcasestr(s, "cannot") ; }
static void unchecked(ExtResult *R, const char *ep, const char *id, const char *what, const char *why)
{
	char title[200], idd[64];
	snprintf(idd, sizeof idd, "ssh.unchecked.%s", id);
	snprintf(title, sizeof title, _("無法檢查：%s"), what);
	ExtFinding *f = er_add(R, idd, ES_INFO, "ssh", ep, title);
	if (f) { er_why(f, "%s", why); er_how(f, "%s", _("若要檢查這一項，請改用有讀取權限的帳號（工具不會提權）。")); er_evid(f, "%s", _("沒有權限或對方沒有這個指令；結果未知，不代表通過")); }
}
int ext_ssh_analyze(const char *out, ExtResult *R, const char *ep, const ExtRules *rules)
{
	ExtFinding *f;
	if (!strstr(out, "@@begin")) return -1;
	/* 作業系統 */
	char *os = sec_dup(out, "os");
	char distro[48] = "", pretty[160] = "", kernel[160] = "";
	if (os) {
		char id[40] = "", ver[24] = "";
		for (char *ln = strtok(os, "\n"); ln; ln = strtok(NULL, "\n")) {
			if (!strncmp(ln, "ID=", 3)) { ns_cpy(id, sizeof id, ln + 3); }
			else if (!strncmp(ln, "VERSION_ID=", 11)) ns_cpy(ver, sizeof ver, ln + 11);
			else if (!strncmp(ln, "PRETTY_NAME=", 12)) ns_cpy(pretty, sizeof pretty, ln + 12);
			else if (!strncmp(ln, "Linux ", 6)) ns_cpy(kernel, sizeof kernel, ln);
		}
		for (char *q = id; *q; q++) if (*q == '"') memmove(q, q + 1, strlen(q));
		for (char *q = ver; *q; q++) if (*q == '"') memmove(q, q + 1, strlen(q));
		for (char *q = pretty; *q; q++) if (*q == '"') memmove(q, q + 1, strlen(q));
		snprintf(distro, sizeof distro, "%s%s", id, ver);
		free(os);
	}
	f = er_add(R, "ssh.os", ES_INFO, "ssh", ep, _("作業系統與核心"));
	if (f) { er_why(f, "%s", _("確認受檢主機的發行版與核心版本，用於判斷安全性更新與已知弱點。")); er_how(f, "%s", _("（資訊）")); er_evid(f, "%s；%s", pretty[0] ? pretty : _("未知"), kernel[0] ? kernel : "-"); }
	/* 套件 → CVE（用發行版自己的修正版本，dpkg 版本比較） */
	char *pk = sec_dup(out, "pkg-dpkg");
	int npk = 0, nhit = 0;
	if (pk && *pk) {
		for (char *ln = strtok(pk, "\n"); ln; ln = strtok(NULL, "\n")) {
			char name[100], ver[100], st[16];
			if (sscanf(ln, "%99[^\t]\t%99[^\t]\t%15s", name, ver, st) != 3 || st[0] != 'i') continue;
			npk++;
			for (int i = 0; i < rules->npkg; i++) {
				const ExtPkgRule *r = &rules->pkg[i];
				if (strcmp(r->pkg, name) || strcmp(r->distro, distro)) continue;
				if (dpkg_vercmp(ver, r->fixed) >= 0) continue;
				char id[96], title[200];
				snprintf(id, sizeof id, "ssh.cve.%s.%s", r->cve, name);
				snprintf(title, sizeof title, _("已安裝的 %s 有已知弱點 %s"), name, r->cve);
				f = er_add(R, id, r->cvss >= 9 ? ES_CRIT : r->cvss >= 7 ? ES_HIGH : r->cvss >= 4 ? ES_MED : ES_LOW, "ssh", ep, title);
				if (f) { er_why(f, _("%s。依套件版本與發行版的修正版本比對（比 banner 準確，但資料庫只收錄少數項目，沒列出不代表沒有弱點）。"), r->summary); er_how(f, _("升級 %s 到 %s 或以上（apt update && apt upgrade）。"), name, r->fixed); er_evid(f, _("已安裝 %s %s；%s 的修正版本 %s；CVSS %.1f"), name, ver, distro, r->fixed, r->cvss); }
				nhit++;
			}
		}
	}
	free(pk);
	char *pr = sec_dup(out, "pkg-rpm");
	if (pr && *pr) { for (char *p = pr; *p; p++) if (*p == '\n') npk++; er_note(R, _("%s：rpm 系統：已讀到 %d 個套件；目前只內建 dpkg 系的修正版本資料，rpm 的比對請以發行版安全公告為準"), ep, npk); }
	free(pr);
	if (!npk) unchecked(R, ep, "pkg", _("已安裝套件清單"), _("對方沒有 dpkg／rpm，或沒有權限查詢，無法比對套件弱點。"));
	else if (!nhit) er_pass(R);
	/* 待更新 */
	char *up = sec_dup(out, "updates");
	if (up && *up) {
		int total = 0, sec = 0;
		for (char *ln = strtok(up, "\n"); ln; ln = strtok(NULL, "\n")) if (!strncmp(ln, "Inst", 4)) { total++; if (strcasestr(ln, "security")) sec++; }
		if (sec > 0) { f = er_add(R, "ssh.updates.security", sec >= 10 ? ES_HIGH : ES_MED, "ssh", ep, _("有待安裝的安全性更新")); if (f) { er_why(f, "%s", _("未安裝的安全性更新代表已公開的弱點仍存在。")); er_how(f, "%s", _("盡快安裝（apt update && apt upgrade），並考慮啟用自動安全更新。")); er_evid(f, _("模擬升級：共 %d 個待更新，其中 %d 個來自安全來源（依對方最後一次 apt update 的索引，可能不是最新）"), total, sec); } }
		else if (total > 0) { f = er_add(R, "ssh.updates.pending", ES_LOW, "ssh", ep, _("有待安裝的更新（非安全性）")); if (f) { er_why(f, "%s", _("一般更新累積過多也會增加風險。")); er_how(f, "%s", _("安排更新維護窗口。")); er_evid(f, _("共 %d 個待更新（依對方最後一次 apt update 的索引）"), total); } }
		else er_pass(R);
	} else unchecked(R, ep, "updates", _("待更新的安全性更新"), _("只支援 apt 系統；dnf 的檢查會寫入快取，為了不在對方留下檔案而不做。"));
	free(up);
	/* sshd 設定 */
	char *sd = sec_dup(out, "sshd"), *sc = sec_dup(out, "sshd_config");
	int eff = sd && !denied_text(sd) && strcasestr(sd, "permitrootlogin");
	char *src = eff ? sd : sc;
	char srcnote[200];
	snprintf(srcnote, sizeof srcnote, "%s", eff ? _("來源：sshd -T（有效設定）") : _("來源：讀取 sshd_config（沒有權限執行 sshd -T，所以沒有計入預設值與 Match 區塊，結果有限制）"));
	if (src && *src) {
		char root[40] = "", pw[40] = "", empty[40] = "", x11[40] = "", proto[40] = "";
		for (char *ln = strtok(src, "\n"); ln; ln = strtok(NULL, "\n")) {
			while (*ln == ' ' || *ln == '\t') ln++;
			if (starts_word(ln, "PermitRootLogin")) ns_cpy(root, sizeof root, val_of(ln));
			else if (starts_word(ln, "PasswordAuthentication")) ns_cpy(pw, sizeof pw, val_of(ln));
			else if (starts_word(ln, "PermitEmptyPasswords")) ns_cpy(empty, sizeof empty, val_of(ln));
			else if (starts_word(ln, "X11Forwarding")) ns_cpy(x11, sizeof x11, val_of(ln));
			else if (starts_word(ln, "Protocol")) ns_cpy(proto, sizeof proto, val_of(ln));
		}
		for (char *v = root; *v; v++) *v = (char)tolower((unsigned char)*v);
		for (char *v = pw; *v; v++) *v = (char)tolower((unsigned char)*v);
		for (char *v = empty; *v; v++) *v = (char)tolower((unsigned char)*v);
		if (!strcmp(root, "yes")) { f = er_add(R, "ssh.sshd.rootlogin", ES_HIGH, "ssh", ep, _("sshd 允許 root 直接登入")); if (f) { er_why(f, "%s", _("root 是最常被暴力破解的帳號；允許密碼登入 root 風險最高。")); er_how(f, "%s", _("設 PermitRootLogin prohibit-password（或 no），用一般帳號加 sudo。")); er_evid(f, "PermitRootLogin yes；%s", srcnote); } }
		else if (root[0]) er_pass(R);
		if (!strcmp(pw, "yes")) { f = er_add(R, "ssh.sshd.password", ES_MED, "ssh", ep, _("sshd 允許密碼登入")); if (f) { er_why(f, "%s", _("密碼登入容易被暴力破解；金鑰登入較安全。")); er_how(f, "%s", _("確認所有管理者都已設定金鑰後，設 PasswordAuthentication no。")); er_evid(f, "PasswordAuthentication yes；%s", srcnote); } }
		else if (!pw[0] && !eff) { f = er_add(R, "ssh.sshd.password-default", ES_LOW, "ssh", ep, _("sshd 設定沒有明確關閉密碼登入")); if (f) { er_why(f, "%s", _("OpenSSH 預設允許密碼登入；設定檔沒有明確寫 no（但不確定其他設定檔或 Match 區塊）。")); er_how(f, "%s", _("明確設定 PasswordAuthentication no。")); er_evid(f, "%s", srcnote); } }
		else if (pw[0]) er_pass(R);
		if (!strcmp(empty, "yes")) { f = er_add(R, "ssh.sshd.empty", ES_CRIT, "ssh", ep, _("sshd 允許空密碼登入")); if (f) { er_why(f, "%s", _("沒有密碼的帳號可以直接登入。")); er_how(f, "%s", _("設 PermitEmptyPasswords no。")); er_evid(f, "PermitEmptyPasswords yes；%s", srcnote); } }
		if (!strcmp(proto, "1")) { f = er_add(R, "ssh.sshd.proto1", ES_CRIT, "ssh", ep, _("sshd 啟用 SSH 協定 1")); if (f) { er_why(f, "%s", _("協定 1 有嚴重的已知缺陷。")); er_how(f, "%s", _("移除 Protocol 1。")); er_evid(f, "%s", srcnote); } }
		f = er_add(R, "ssh.sshd.source", ES_INFO, "ssh", ep, eff ? _("sshd 設定：有效設定") : _("sshd 設定：僅讀設定檔（有限制）"));
		if (f) { er_why(f, "%s", _("說明這一項檢查的資料來源與限制。")); er_how(f, "%s", _("要取得有效設定，需要能執行 sshd -T 的帳號。")); er_evid(f, "%s", srcnote); }
	} else unchecked(R, ep, "sshd", _("sshd 設定"), _("沒有權限執行 sshd -T，也讀不到 /etc/ssh/sshd_config。"));
	free(sd); free(sc);
	/* 防火牆 */
	char *fw = sec_dup(out, "fw");
	if (fw) {
		int active = 0, known = 0, nrules = 0, denied = 0;
		for (char *ln = strtok(fw, "\n"); ln; ln = strtok(NULL, "\n")) {
			if (!strncmp(ln, "svc ", 4)) { char s[40], st[40] = ""; if (sscanf(ln + 4, "%39s %39s", s, st) >= 1) { if (!strcmp(st, "active")) active = 1; if (!strcmp(st, "active") || !strcmp(st, "inactive")) known = 1; } }
			else if (!strncmp(ln, "-P", 2) || !strncmp(ln, "-A", 2)) nrules++;
			else if (denied_text(ln)) denied = 1;
		}
		if (active || nrules > 3) er_pass(R);
		else if (known || nrules) { f = er_add(R, "ssh.fw.none", ES_MED, "ssh", ep, _("沒有偵測到啟用中的防火牆")); if (f) { er_why(f, "%s", _("沒有主機防火牆時，所有監聽中的服務都直接暴露（除非有網路層防火牆）。")); er_how(f, "%s", _("啟用 ufw／firewalld／nftables 並只開放需要的埠；或確認有上游防火牆。")); er_evid(f, _("firewalld、ufw、nftables 皆非 active；iptables 規則 %d 條"), nrules); } }
		else unchecked(R, ep, "fw", _("防火牆狀態"), denied ? _("沒有權限讀取防火牆規則，服務管理也查不到。") : _("對方沒有 systemctl 或防火牆工具。"));
	}
	free(fw);
	/* 監聽埠 */
	char *ls = sec_dup(out, "listen");
	if (ls && *ls) {
		char list[400] = "";
		int nl = 0;
		for (char *ln = strtok(ls, "\n"); ln; ln = strtok(NULL, "\n")) {
			char net[8], st[16], rq[16], sq[16], local[100], peer[100], proc[160] = "";
			if (sscanf(ln, "%7s %15s %15s %15s %99s %99s %159[^\n]", net, st, rq, sq, local, peer, proc) < 6) continue;
			char *cp = strrchr(local, ':');
			if (!cp) continue;
			int port = atoi(cp + 1);
			int pub = !strncmp(local, "0.0.0.0", 7) || !strncmp(local, "*:", 2) || !strncmp(local, "[::]", 4);
			nl++;
			char b[40];
			snprintf(b, sizeof b, "%s%d/%s%s", list[0] ? "," : "", port, net, pub ? "" : "(lo)");
			if (strlen(list) + strlen(b) < sizeof list) strcat(list, b);
			char why[200];
			int risk = pub ? ns_port_risk(port, !strncmp(net, "udp", 3), why, sizeof why) : 0;
			if (risk >= 1 && port != 22 && port != 80 && port != 443) {
				char id[64], title[160];
				snprintf(id, sizeof id, "ssh.listen.%d", port);
				snprintf(title, sizeof title, _("%d 埠對所有網路介面開放"), port);
				f = er_add(R, id, risk >= 2 ? ES_HIGH : ES_MED, "ssh", ep, title);
				if (f) { er_why(f, "%s", why[0] ? why : _("這類服務通常只該給內部使用。")); er_how(f, "%s", _("改成只監聽 127.0.0.1 或內網位址，或用防火牆限制來源。")); er_evid(f, _("%s %s；行程：%s"), net, local, proc[0] ? proc : _("（無權限看行程名稱）")); }
			}
		}
		f = er_add(R, "ssh.listen.list", ES_INFO, "ssh", ep, _("監聽中的埠（含行程）"));
		if (f) { er_why(f, "%s", _("列出主機上所有監聽中的服務；沒有 root 權限時看不到其他使用者的行程名稱。")); er_how(f, "%s", _("（資訊）")); er_evid(f, "%d：%s", nl, list); }
	} else unchecked(R, ep, "listen", _("監聽埠與行程"), _("對方沒有 ss 指令或沒有權限。"));
	free(ls);
	/* sudoers */
	char *su = sec_dup(out, "sudoers");
	if (su) {
		if (strstr(su, "@@denied")) unchecked(R, ep, "sudoers", _("sudoers 的 NOPASSWD 設定"), _("沒有權限讀取 /etc/sudoers。"));
		else {
			int n = 0;
			char ev[300] = "";
			for (char *ln = strtok(su, "\n"); ln; ln = strtok(NULL, "\n")) if (strcasestr(ln, "NOPASSWD") && ln[0] != '@' && !(strchr(ln, ':') && strchr(strchr(ln, ':') + 1, '#') == strchr(ln, ':') + 1 + strspn(strchr(ln, ':') + 1, " \t"))) { n++; if (strlen(ev) < 200) { strncat(ev, ln, 90); strcat(ev, "；"); } }
			if (n) { f = er_add(R, "ssh.sudoers.nopasswd", ES_MED, "ssh", ep, _("sudoers 有 NOPASSWD 設定")); if (f) { er_why(f, "%s", _("不需密碼的 sudo 讓任何取得該帳號的人立刻取得管理權限。")); er_how(f, "%s", _("只對必要的指令設定 NOPASSWD，並限制可用帳號。")); er_evid(f, "%s", ev); } }
			else er_pass(R);
		}
	}
	free(su);
	/* 世界可寫目錄 */
	char *ww = sec_dup(out, "worldw");
	if (ww) {
		int n = 0;
		char ev[300] = "";
		for (char *ln = strtok(ww, "\n"); ln; ln = strtok(NULL, "\n")) { n++; if (strlen(ev) + strlen(ln) < 260) { strcat(ev, ln); strcat(ev, "、"); } }
		if (n) { f = er_add(R, "ssh.worldwritable", ES_MED, "ssh", ep, _("有任何人都能寫入（且沒有 sticky 位元）的目錄")); if (f) { er_why(f, "%s", _("任何本機使用者都能在這些目錄放檔案，可被用來提權或竄改服務。")); er_how(f, "%s", _("chmod o-w 這些目錄，或加上 sticky 位元（chmod +t）。")); er_evid(f, _("共 %d 個（只列前幾個，搜尋範圍：/etc /usr /var /opt /srv /home，深度 6）：%s"), n, ev); } }
		else er_pass(R);
	}
	free(ww);
	/* 空密碼 */
	char *sh = sec_dup(out, "shadow");
	if (sh) {
		if (strstr(sh, "@@denied")) unchecked(R, ep, "shadow", _("空密碼帳號"), _("沒有權限讀取 /etc/shadow（不是通過）。"));
		else {
			int n = 0;
			char ev[200] = "";
			for (char *ln = strtok(sh, "\n"); ln; ln = strtok(NULL, "\n")) if (ln[0] != '@') { n++; if (strlen(ev) + strlen(ln) < 180) { strcat(ev, ln); strcat(ev, "、"); } }
			if (n) { f = er_add(R, "ssh.emptypw", ES_CRIT, "ssh", ep, _("有空密碼的帳號")); if (f) { er_why(f, "%s", _("沒有密碼的帳號可能被直接登入。")); er_how(f, "%s", _("為帳號設定密碼，或用 passwd -l 鎖定。")); er_evid(f, _("帳號：%s"), ev); } }
			else er_pass(R);
		}
	}
	free(sh);
	/* 自動更新 */
	char *au = sec_dup(out, "autoupd");
	if (au) {
		int on = strstr(au, "Unattended-Upgrade \"1\"") != NULL, known = 0;
		for (char *ln = strtok(au, "\n"); ln; ln = strtok(NULL, "\n")) if (!strncmp(ln, "svc ", 4)) { char s[60], st[40] = ""; sscanf(ln + 4, "%59s %39s", s, st); if (!strcmp(st, "enabled")) { if (strcmp(s, "unattended-upgrades")) on = 1; else on = on || 0; } if (!strcmp(st, "enabled") || !strcmp(st, "disabled")) known = 1; }
		if (on) er_pass(R);
		else { f = er_add(R, "ssh.autoupdate.off", ES_LOW, "ssh", ep, known || strstr(out, "20auto") ? _("沒有啟用自動安全更新") : _("沒有偵測到自動安全更新")); if (f) { er_why(f, "%s", _("沒有自動安全更新時，修補完全依賴人工，容易拖延。")); er_how(f, "%s", _("Debian／Ubuntu：安裝並啟用 unattended-upgrades；RHEL 系：啟用 dnf-automatic。")); er_evid(f, "%s", _("未找到 APT::Periodic::Unattended-Upgrade \"1\" 或 dnf-automatic 已啟用的跡象")); } }
	}
	free(au);
	/* 時間同步 */
	char *tm = sec_dup(out, "time");
	if (tm) {
		int sync = strstr(tm, "NTPSynchronized=yes") != NULL, act = 0, known = strstr(tm, "NTPSynchronized=") != NULL;
		for (char *ln = strtok(tm, "\n"); ln; ln = strtok(NULL, "\n")) if (!strncmp(ln, "svc ", 4)) { char s[60], st[40] = ""; sscanf(ln + 4, "%59s %39s", s, st); if (!strcmp(st, "active")) act = 1; if (!strcmp(st, "inactive")) known = 1; }
		if (sync || act) er_pass(R);
		else if (known) { f = er_add(R, "ssh.time.off", ES_LOW, "ssh", ep, _("沒有偵測到時間同步")); if (f) { er_why(f, "%s", _("時鐘漂移會讓日誌時間不可信、憑證與 Kerberos 驗證失敗。")); er_how(f, "%s", _("啟用 chrony 或 systemd-timesyncd。")); er_evid(f, "%s", _("NTPSynchronized 不是 yes，也沒有 chrony／timesyncd／ntp 在執行")); } }
		else unchecked(R, ep, "time", _("時間同步"), _("對方沒有 timedatectl／systemctl。"));
	}
	free(tm);
	return 0;
}
int ext_mod_ssh(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R)
{
	char ep[128], why[300];
	snprintf(ep, sizeof ep, "%s (ssh)", t->host);
	uint32_t x;
	(void)x;
	if (!r->has_ssh || strcmp(r->ssh.host, t->host)) { er_note(R, _("%s：沒有這台主機的 SSH 登入資訊（範圍檔 ssh = 主機 使用者 金鑰），略過主機檢查"), t->host); return 0; }
	if (!h->nips) { er_note(R, _("%s：解析不到位址，略過主機檢查"), t->host); return 0; }
	const ExtSshEnt *e = &r->ssh;
	char fp[120] = "";
	int kn = ensure_known(c, t, e, fp, sizeof fp);
	if (kn < 0) { er_note(R, _("%s：取不到 SSH 主機金鑰（連不上或對方沒有開 SSH）"), t->host); return 0; }
	if (kn == 1) {
		ExtFinding *f = er_add(R, "ssh.hostkey.unconfirmed", ES_INFO, "ssh", ep, _("SSH 主機指紋尚未確認，沒有登入"));
		if (f) { er_why(f, "%s", _("第一次連線要先與對方確認指紋，避免連到被冒充的主機；工具不會自動接受。")); er_how(f, _("與客戶確認指紋後，用 --ssh-accept-hostkey %s 重新執行（或在視窗內確認）。"), fp); er_evid(f, _("目前看到的指紋：%s"), fp); }
		er_note(R, _("%s：SSH 主機指紋 %s 尚未確認，沒有登入"), t->host, fp);
		return 0;
	}
	if (ext_permit(c, t->host, h->ips[0], why, sizeof why)) { er_note(R, _("%s：SSH 被閘門拒絕（%s）"), t->host, why); return 0; }
	char *out = malloc(1 << 20);
	char err[400];
	if (!out) return -1;
	int rc;
	ssh_exec(c, t, e, h->ips[0], SCRIPT, out, 1 << 20, err, sizeof err, &rc);
	if (rc == 255 && strcasestr(err, "host key verification failed")) {
		ExtFinding *f = er_add(R, "ssh.hostkey.mismatch", ES_HIGH, "ssh", ep, _("SSH 主機金鑰與已確認的不一致"));
		if (f) { er_why(f, "%s", _("對方的主機金鑰變了：可能是重灌，也可能是有人在中間冒充。工具已拒絕連線，沒有送出任何指令。")); er_how(f, "%s", _("向客戶確認是否有重灌；確認無誤後，從 known_hosts 移除舊的記錄再重新確認指紋。")); er_evid(f, "%.200s", err); }
	} else if (rc != 0 || !strstr(out, "@@end")) er_note(R, _("%s：SSH 檢查沒有完成（結束碼 %d）：%.150s"), t->host, rc, err);
	else ext_ssh_analyze(out, R, ep, r->rules);
	free(out);
	return 0;
}
