/* SPDX-License-Identifier: GPL-3.0-or-later */
/* intr-admin.c — 管理員那一份（pomelo-doctor --intr-admin 操作 [參數]，由 pomelo-doctor-intr-admin 經 pkexec 以 root 執行）
 *
 * 只讀，只輸出結論與日誌行：
 *   scan／scan-deep         跑一次入侵檢查（含 /root、其他使用者、sudoers），輸出序列化的發現（不含密碼雜湊與檔案內容）
 *   log 來源 [秒數]         輸出某個日誌來源最近的內容（只有日誌行；來源名稱在白名單內，秒數 60～一年）
 *   其他任何操作一律拒絕。不接受檔案路徑參數，所以不能被拿來讀任意檔案。
 * 安全：pkexec 會清掉環境變數；這裡還是不信任環境，忽略 POMELO_DOCTOR_ROOT（除非明確設了測試旗標）。 */
#include "intr.h"
#include <ctype.h>
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>

static int tail_file(FILE *out, const char *path, long maxb)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) return -1;
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return -1; }
	off_t start = st.st_size > maxb ? st.st_size - maxb : 0;
	if (start) lseek(fd, start, SEEK_SET);
	char buf[1 << 16];
	int skipping = start > 0;
	ssize_t r;
	while ((r = read(fd, buf, sizeof buf)) > 0) {
		ssize_t i = 0;
		if (skipping) { while (i < r && buf[i] != '\n') i++; if (i < r) { i++; skipping = 0; } }
		if (i < r) fwrite(buf + i, 1, (size_t)(r - i), out);
	}
	close(fd);
	return 0;
}

typedef struct { FILE *out; time_t since; } UCtx;
static int ucb(const IUtmp *u, void *ud)
{
	UCtx *c = ud;
	if (u->ts < c->since) return 0;
	char us[64], ho[300], li[64];
	dr_pct_enc(u->user, us, sizeof us); dr_pct_enc(u->host, ho, sizeof ho); dr_pct_enc(u->line, li, sizeof li);
	fprintf(c->out, "UTMP\t%ld\t%d\t%s\t%s\t%s\t%d\t%s\n", (long)u->ts, u->type, us[0] ? us : "-", li[0] ? li : "-", ho[0] ? ho : "-", u->pid, u->addr[0] ? u->addr : "-");
	return 0;
}

static void use_user_dir(void)
{
	/* 讀呼叫者（PKEXEC_UID）的「標為正常」與基準；不寫、也不在他的家目錄建資料夾 */
	const char *uid = getenv("PKEXEC_UID");
	char d[600] = "";
	if (uid && *uid) {
		struct passwd *pw = getpwuid((uid_t)atoi(uid));
		if (pw && pw->pw_dir) {
			snprintf(d, sizeof d, "%s/.local/share/pomelo/doctor", pw->pw_dir);
			struct stat st;
			if (stat(d, &st) || !S_ISDIR(st.st_mode)) d[0] = 0;
		}
	}
	if (!d[0]) snprintf(d, sizeof d, "/run/pomelo-doctor-admin");
	setenv("POMELO_DOCTOR_DIR", d, 1);
}

int intr_admin_main(int argc, char **argv, FILE *out)
{
	if (argc < 1) return 2;
	const char *op = argv[0];
	if (!getenv("POMELO_DOCTOR_INTR_TEST")) unsetenv("POMELO_DOCTOR_ROOT");
	if (!strcmp(op, "scan") || !strcmp(op, "scan-deep")) {
		if (argc != 1) return 2;
		if (!getenv("POMELO_DOCTOR_INTR_TEST") || !getenv("POMELO_DOCTOR_DIR")) use_user_dir();
		IOpts o;
		intr_opts_default(&o);
		o.admin = 1; o.deep = !strcmp(op, "scan-deep"); o.no_baseline_write = 1; o.web = o.deep;
		IResult r;
		intr_scan(&r, &o);
		intr_print_serial(&r, out);
		intr_result_free(&r);
		return 0;
	}
	if (!strcmp(op, "log")) {
		if (argc < 2 || argc > 3 || !intr_valid_srcname(argv[1])) return 2;
		long secs = 7 * 86400;
		if (argc == 3) {
			char *e;
			secs = strtol(argv[2], &e, 10);
			if (*e || secs < 60 || secs > 366L * 86400) return 2;
		}
		const char *s = argv[1];
		char p[INTR_PATH];
		const long MAXB = 96L << 20;
		struct { const char *n, *f; } files[] = { { "auth", "/var/log/auth.log" }, { "secure", "/var/log/secure" }, { "syslog", "/var/log/syslog" }, { "messages", "/var/log/messages" }, { "kern", "/var/log/kern.log" },
			{ "ufw", "/var/log/ufw.log" }, { "cron", "/var/log/cron" }, { "dpkg", "/var/log/dpkg.log" }, { "dnf", "/var/log/dnf.rpm.log" }, { "audit", "/var/log/audit/audit.log" } };
		for (size_t i = 0; i < LEN(files); i++)
			if (!strcmp(s, files[i].n)) return tail_file(out, intr_R(p, sizeof p, files[i].f), MAXB) ? 1 : 0;
		if (!strcmp(s, "wtmp") || !strcmp(s, "btmp")) {
			size_t n;
			char *t = intr_slurp_max(intr_R(p, sizeof p, !strcmp(s, "wtmp") ? "/var/log/wtmp" : "/var/log/btmp"), 64u << 20, &n);
			if (!t) return 1;
			UCtx c = { out, time(NULL) - secs };
			intr_utmp_parse((unsigned char *)t, n, 0, ucb, &c);
			free(t);
			return 0;
		}
		if (!strcmp(s, "journal") || !strcmp(s, "dmesg")) {
			char since[32];
			snprintf(since, sizeof since, "@%ld", (long)(time(NULL) - secs));
			const char *av1[] = { "journalctl", "--no-pager", "-q", "-o", "json", "--since", since, NULL };
			const char *av2[] = { "dmesg", "--time-format=iso", NULL };
			char *o = intr_run(!strcmp(s, "journal") ? av1 : av2, 120000, NULL, 1);
			if (!o) return 1;
			fputs(o, out);
			free(o);
			return 0;
		}
		return 2;
	}
	return 2;
}
