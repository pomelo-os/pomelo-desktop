/* SPDX-License-Identifier: GPL-3.0-or-later */
/* util.c — 執行外部指令（不經 shell、有逾時）、簡單的狀態檔（key=value） */
#include "doctor.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/file.h>

char *dr_cmd(const char *const *argv, int timeout_ms)
{
	int fd[2];
	if (pipe2(fd, O_CLOEXEC)) return NULL;
	pid_t p = fork();
	if (p < 0) { close(fd[0]); close(fd[1]); return NULL; }
	if (p == 0) {
		int nul = open("/dev/null", O_RDWR);
		dup2(fd[1], 1);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
		setenv("LC_ALL", "C.UTF-8", 1);
		setenv("SYSTEMD_COLORS", "0", 1);
		setenv("SYSTEMD_PAGER", "", 1);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(fd[1]);
	size_t cap = 4096, n = 0;
	char *b = malloc(cap + 1);
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	int timed_out = 0;
	for (;;) {
		struct timespec t1;
		clock_gettime(CLOCK_MONOTONIC, &t1);
		long el = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
		if (el >= timeout_ms) { timed_out = 1; break; }
		struct pollfd pf = { .fd = fd[0], .events = POLLIN };
		int r = poll(&pf, 1, (int)(timeout_ms - el));
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) { timed_out = 1; break; }
		if (n + 4096 > cap) { if (cap >= (16u << 20)) break; cap *= 2; b = realloc(b, cap + 1); }
		ssize_t k = read(fd[0], b + n, cap - n);
		if (k <= 0) break;
		n += (size_t)k;
	}
	close(fd[0]);
	if (timed_out) kill(p, SIGKILL);
	int st;
	waitpid(p, &st, 0);
	b[n] = 0;
	if (timed_out || (WIFEXITED(st) && WEXITSTATUS(st) == 127)) { free(b); return NULL; }
	return b;
}

int dr_have(const char *cmd)
{
	const char *path = getenv("PATH");
	if (!path) return 0;
	char *pc = strdup(path), *sp = NULL;
	int found = 0;
	for (char *d = strtok_r(pc, ":", &sp); d && !found; d = strtok_r(NULL, ":", &sp)) {
		char f[600];
		snprintf(f, sizeof f, "%s/%s", d, cmd);
		if (access(f, X_OK) == 0) found = 1;
	}
	free(pc);
	return found;
}

void dr_hostname(char *out, size_t n)
{
	if (gethostname(out, n) != 0) snprintf(out, n, "localhost");
	out[n - 1] = 0;
}

/* 狀態檔：dir/state，每行 key=value；整檔讀寫（很小） */
void dr_state_get(const char *dir, const char *key, char *out, size_t n)
{
	out[0] = 0;
	char p[600];
	snprintf(p, sizeof p, "%s/state", dir);
	char *t = dr_slurp(p, NULL);
	if (!t) return;
	size_t kl = strlen(key);
	for (char *l = t; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		if (!strncmp(l, key, kl) && l[kl] == '=') { snprintf(out, n, "%s", l + kl + 1); break; }
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
}

void dr_state_set(const char *dir, const char *key, const char *val)
{
	char p[600], tmp[640], lk[600];
	snprintf(p, sizeof p, "%s/state", dir);
	snprintf(tmp, sizeof tmp, "%s.tmp.%d", p, (int)getpid());
	snprintf(lk, sizeof lk, "%s/state.lock", dir);
	int lf = open(lk, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lf >= 0) flock(lf, LOCK_EX);
	char *t = dr_slurp(p, NULL);
	FILE *f = fopen(tmp, "w");
	if (f) {
		size_t kl = strlen(key);
		if (t)
			for (char *l = t; *l; ) {
				char *nl = strchr(l, '\n');
				if (nl) *nl = 0;
				if (*l && !(!strncmp(l, key, kl) && l[kl] == '=')) fprintf(f, "%s\n", l);
				if (!nl) break;
				l = nl + 1;
			}
		fprintf(f, "%s=%s\n", key, val);
		fclose(f);
		if (rename(tmp, p)) unlink(tmp);
	}
	free(t);
	if (lf >= 0) close(lf);
}

/* ---- 參數驗證（修正動作用） ---- */
#include <ctype.h>
int dr_valid_unit(const char *u)
{
	if (!u || !*u || strlen(u) > 63) return 0;
	for (; *u; u++) if (!isalnum((unsigned char)*u) && !strchr("@._:-", *u)) return 0;
	return 1;
}

int dr_valid_port(const char *p)
{
	if (!p || !*p) return 0;
	const char *s = p;
	int n = 0;
	while (isdigit((unsigned char)*s)) { n = n * 10 + (*s - '0'); s++; if (n > 65535) return 0; }
	if (s == p || n < 1) return 0;
	if (*s == 0) return 1;
	return !strcmp(s, "/tcp") || !strcmp(s, "/udp");
}


/* ---- 去識別化：遮蔽主機名稱、使用者名稱、IPv4 末段 ---- */
#include <pwd.h>
void dr_anonymize(const char *in, char *out, size_t n)
{
	char host[128] = "";
	dr_hostname(host, sizeof host);
	char users[16][48];
	int nu = 0;
	const char *u = getenv("USER");
	if (u && *u) snprintf(users[nu++], 48, "%s", u);
	struct passwd *pw = getpwuid(getuid());
	if (pw && pw->pw_name && (!nu || strcmp(users[0], pw->pw_name))) snprintf(users[nu++], 48, "%s", pw->pw_name);
	char *pwf = dr_slurp("/etc/passwd", NULL);
	if (pwf) {
		for (char *l = pwf; *l && nu < 16; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			char name[48]; int uid;
			if (sscanf(l, "%47[^:]:%*[^:]:%d", name, &uid) == 2 && uid >= 1000 && uid < 60000 && strcmp(name, "nobody")) {
				int dup = 0;
				for (int i = 0; i < nu; i++) if (!strcmp(users[i], name)) dup = 1;
				if (!dup) snprintf(users[nu++], 48, "%s", name);
			}
			if (!nl) break;
			l = nl + 1;
		}
		free(pwf);
	}
	size_t o = 0;
	for (const char *p = in; *p && o + 8 < n; ) {
		int done = 0;
		if (host[0] && strlen(host) >= 2 && !strncmp(p, host, strlen(host))) { o += snprintf(out + o, n - o, "%s", _("（主機）")); p += strlen(host); done = 1; }
		for (int i = 0; i < nu && !done; i++) {
			size_t l = strlen(users[i]);
			if (l >= 3 && !strncmp(p, users[i], l) && !isalnum((unsigned char)p[l]) && (p == in || !isalnum((unsigned char)p[-1]))) { o += snprintf(out + o, n - o, "%s", _("（使用者）")); p += l; done = 1; }
		}
		if (!done && isdigit((unsigned char)*p) && (p == in || (!isdigit((unsigned char)p[-1]) && p[-1] != '.'))) {
			unsigned a, b, c, d;
			int len = 0;
			if (sscanf(p, "%u.%u.%u.%u%n", &a, &b, &c, &d, &len) == 4 && a < 256 && b < 256 && c < 256 && d < 256 && !isdigit((unsigned char)p[len])) {
				o += snprintf(out + o, n - o, "%u.%u.%u.x", a, b, c);
				p += len; done = 1;
			}
		}
		if (!done) out[o++] = *p++;
	}
	out[o] = 0;
}


/* ---- 設定預設值 ---- */
void dr_conf_default(DrConf *c)
{
	*c = (DrConf){ .interval = 1, .keep_days = 180, .max_kb = 8192, .notify = 1, .names = 0, .check_days = 7 };
}


/* ---- 磁碟用量：statvfs。測試用 POMELO_DOCTOR_FAKE_DISK="掛載點=已用百分比,…" 可以假裝某個掛載點快滿了（沒有權限真的塞滿磁碟時用） ---- */
#include <sys/statvfs.h>
int dr_disk_stat(const char *mp, double *total, double *avail, double *inode_pct)
{
	struct statvfs sv;
	char full[500];
	snprintf(full, sizeof full, "%s%s", dr_root(), mp);
	if (statvfs(full, &sv) != 0 || sv.f_blocks == 0) return -1;
	*total = (double)sv.f_blocks * sv.f_frsize;
	*avail = (double)sv.f_bavail * sv.f_frsize;
	if (inode_pct) *inode_pct = sv.f_files > 0 ? 100.0 * (1.0 - (double)sv.f_favail / sv.f_files) : 0;
	const char *fake = getenv("POMELO_DOCTOR_FAKE_DISK");
	if (fake) {
		size_t l = strlen(mp);
		for (const char *p = fake; *p; ) {
			if (!strncmp(p, mp, l) && p[l] == '=') { double used = atof(p + l + 1); *avail = *total * (100.0 - used) / 100.0; break; }
			p = strchr(p, ',');
			if (!p) break;
			p++;
		}
	}
	return 0;
}

/* 防火牆「改系統」的動作（啟用／關閉、允許／封鎖埠、安裝防火牆）預設關閉：只顯示狀態與建議。
 * 設環境變數 POMELO_DOCTOR_FW_WRITE=1 才會出現按鈕（程式碼都在，測試與日後開放用）。 */
int dr_fw_write(void)
{
	const char *e = getenv("POMELO_DOCTOR_FW_WRITE");
	return e && *e && strcmp(e, "0");
}
