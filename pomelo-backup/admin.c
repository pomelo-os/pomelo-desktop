/* SPDX-License-Identifier: GPL-3.0-or-later */
/* admin.c — pomelo-backup-admin：特權輔助程式（由 pkexec 執行；不是 setuid）
 *
 * 只接受固定的子命令與驗證過的參數，不接受任意指令：
 *   export-now <uid>      把系統設定（/etc、已安裝套件清單、crontab、systemd 單元清單、使用者清單）匯出到 /var/lib/pomelo-backup/<uid>/system/
 *                         匯出的檔案擁有者是那個使用者、權限 0600；使用者自己的備份計畫再把這個資料夾當成一般來源
 *   install-timer <uid>   安裝每天一次的系統定時器（root 的 systemd 單元），時間到才執行匯出，跑完就結束
 *   remove-timer <uid>    移除定時器與匯出的檔案
 * 預設不啟用；使用者在精靈裡勾選「系統設定」並同意之後才由 pkexec 呼叫 install-timer。 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef LIBEXEC
#define LIBEXEC "/usr/libexec/pomelo"
#endif
static int valid_uid(const char *s, unsigned *u)
{
	if (!*s || strlen(s) > 9) return 0;
	for (const char *p = s; *p; p++) if (*p < '0' || *p > '9') return 0;
	*u = (unsigned)strtoul(s, NULL, 10);
	return *u >= 1 && *u < 4000000000u;
}
static int run(char *const *argv, const char *outfile)
{
	pid_t p = fork();
	if (p < 0) return -1;
	if (!p) {
		if (outfile) { int fd = open(outfile, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600); if (fd < 0) _exit(126); dup2(fd, 1); }
		int dn = open("/dev/null", O_WRONLY); dup2(dn, 2);
		setenv("LC_ALL", "C", 1);
		execvp(argv[0], argv);
		_exit(127);
	}
	int st; waitpid(p, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static int export_now(unsigned uid)
{
	char base[128], dir[160], tmp[200], f[300];
	snprintf(base, sizeof base, "/var/lib/pomelo-backup/%u", uid);
	if (mkdir("/var/lib/pomelo-backup", 0755) && errno != EEXIST) return 1;
	if (mkdir(base, 0700) && errno != EEXIST) return 1;
	if (chown(base, uid, (gid_t)-1)) return 1;
	snprintf(dir, sizeof dir, "%s/system", base);
	snprintf(tmp, sizeof tmp, "%s/.system.tmp", base);
	char *rmv[] = { "rm", "-rf", "--", tmp, NULL };
	run(rmv, NULL);
	if (mkdir(tmp, 0700)) return 1;
	snprintf(f, sizeof f, "%s/etc.tar", tmp);
	char *tar[] = { "tar", "-cf", f, "--ignore-failed-read", "-C", "/", "etc", NULL };
	run(tar, NULL);
	snprintf(f, sizeof f, "%s/packages.txt", tmp);
	if (access("/usr/bin/dpkg-query", X_OK) == 0) { char *a[] = { "dpkg-query", "-W", "-f=${Package}\t${Version}\n", NULL }; run(a, f); }
	else if (access("/usr/bin/rpm", X_OK) == 0) { char *a[] = { "rpm", "-qa", "--qf", "%{NAME}\t%{VERSION}-%{RELEASE}\n", NULL }; run(a, f); }
	snprintf(f, sizeof f, "%s/units.txt", tmp);
	{ char *a[] = { "systemctl", "list-unit-files", "--no-pager", "--no-legend", NULL }; run(a, f); }
	snprintf(f, sizeof f, "%s/users.txt", tmp);
	{ char *a[] = { "getent", "passwd", NULL }; run(a, f); }
	snprintf(f, sizeof f, "%s/crontab-root.txt", tmp);
	{ char *a[] = { "crontab", "-l", NULL }; run(a, f); }
	snprintf(f, sizeof f, "%s/exported-at.txt", tmp);
	{ FILE *o = fopen(f, "w"); if (o) { fprintf(o, "%ld\n", (long)time(NULL)); fclose(o); } }
	char *own[] = { "chown", "-R", "--no-dereference", NULL, NULL };
	char ow[40]; snprintf(ow, sizeof ow, "%u", uid); own[3] = ow;
	char *own2[] = { "chown", "-R", "--no-dereference", ow, tmp, NULL };
	(void)own;
	run(own2, NULL);
	char *rm2[] = { "rm", "-rf", "--", dir, NULL };
	run(rm2, NULL);
	if (rename(tmp, dir)) return 1;
	return 0;
}
static int unit_paths(unsigned uid, char *svc, size_t n1, char *tmr, size_t n2)
{
	snprintf(svc, n1, "/etc/systemd/system/pomelo-backup-system@%u.service", uid);
	snprintf(tmr, n2, "/etc/systemd/system/pomelo-backup-system@%u.timer", uid);
	return 0;
}
static int install_timer(unsigned uid)
{
	char s[160], t[160];
	unit_paths(uid, s, sizeof s, t, sizeof t);
	FILE *f = fopen(s, "w");
	if (!f) return 1;
	fprintf(f, "[Unit]\nDescription=Pomelo Backup: export system settings for uid %u\n\n[Service]\nType=oneshot\nExecStart=%s/pomelo-backup-admin export-now %u\nNice=19\nIOSchedulingClass=idle\n", uid, LIBEXEC, uid);
	fclose(f);
	f = fopen(t, "w");
	if (!f) return 1;
	fprintf(f, "[Unit]\nDescription=Pomelo Backup: daily export of system settings (uid %u)\n\n[Timer]\nOnCalendar=*-*-* 01:30:00\nPersistent=true\nRandomizedDelaySec=15min\n\n[Install]\nWantedBy=timers.target\n", uid);
	fclose(f);
	char unit[100]; snprintf(unit, sizeof unit, "pomelo-backup-system@%u.timer", uid);
	char *a1[] = { "systemctl", "daemon-reload", NULL }, *a2[] = { "systemctl", "enable", "--now", unit, NULL };
	run(a1, NULL);
	return run(a2, NULL) ? 1 : export_now(uid);
}
static int remove_timer(unsigned uid)
{
	char s[160], t[160], unit[100], base[128];
	unit_paths(uid, s, sizeof s, t, sizeof t);
	snprintf(unit, sizeof unit, "pomelo-backup-system@%u.timer", uid);
	char *a1[] = { "systemctl", "disable", "--now", unit, NULL };
	run(a1, NULL);
	unlink(s); unlink(t);
	snprintf(base, sizeof base, "/var/lib/pomelo-backup/%u", uid);
	char *rm[] = { "rm", "-rf", "--", base, NULL };
	run(rm, NULL);
	char *a2[] = { "systemctl", "daemon-reload", NULL };
	run(a2, NULL);
	return 0;
}
int main(int argc, char **argv)
{
	unsigned uid;
	if (argc == 2 && !strcmp(argv[1], "--version")) { puts("pomelo-backup-admin 0.42"); return 0; }
	if (argc != 3 || !valid_uid(argv[2], &uid)) { fprintf(stderr, "usage: pomelo-backup-admin export-now|install-timer|remove-timer <uid>\n"); return 2; }
	if (geteuid() != 0) { fprintf(stderr, "pomelo-backup-admin: must run as root (via pkexec)\n"); return 2; }
	/* pkexec 會設 PKEXEC_UID：只能替「呼叫的使用者自己」操作 */
	const char *pu = getenv("PKEXEC_UID");
	if (pu && strtoul(pu, NULL, 10) != uid) { fprintf(stderr, "pomelo-backup-admin: uid mismatch\n"); return 2; }
	if (!strcmp(argv[1], "export-now")) return export_now(uid);
	if (!strcmp(argv[1], "install-timer")) return install_timer(uid);
	if (!strcmp(argv[1], "remove-timer")) return remove_timer(uid);
	fprintf(stderr, "unknown command\n");
	return 2;
}
