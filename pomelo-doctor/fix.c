/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fix.c — 診斷與安全總覽的修正動作：只產生「要執行的指令」與給確認視窗的說明，執行與確認由畫面負責（先問過才做，需要管理員的走 pkexec）。
 * 參數一律驗證（編號、服務名稱、埠號），白名單以外的一概不做；絕不自動執行。 */
#include "doctor.h"
#include <pomelo.h>
#include <ctype.h>

/* 結束行程：只允許自己的行程，而且名稱要跟快照時一樣（避免編號被別的行程用掉） */
static int check_pid(const char *arg, int *pid, char *comm, size_t n)
{
	char *c = strchr(arg, ':');
	if (!c) return 0;
	*pid = atoi(arg);
	snprintf(comm, n, "%s", c + 1);
	if (*pid <= 1) return 0;
	char p[300];
	snprintf(p, sizeof p, "%s/proc/%d/comm", dr_root(), *pid);
	char *t = dr_slurp(p, NULL);
	if (!t) return 0;
	t[strcspn(t, "\n")] = 0;
	int ok = !strncmp(t, comm, 15) || !strcmp(t, comm);
	free(t);
	if (!ok) return 0;
	snprintf(p, sizeof p, "%s/proc/%d", dr_root(), *pid);
	struct stat st;
	if (stat(p, &st) || (int)st.st_uid != (int)getuid()) return 0;
	return 1;
}

static char argbuf[8][300];
static char *dup_arg(int i, const char *s) { snprintf(argbuf[i], sizeof argbuf[i], "%s", s); return argbuf[i]; }

int dr_fix_argv(const char *fix, const char *arg, char **argv, int max, int *admin, char *msg, size_t n)
{
	*admin = 0;
	msg[0] = 0;
	if (!fix || !*fix || max < 8) return 0;
	if (!strcmp(fix, "open")) {
		static const char *ok[] = { "pomelo-monitor", "pomelo-storage", "pomelo-software", "pomelo-system", "pomelo-doctor", "pomelo-network", "pomelo-firewall", "pomelo-gpu", "pomelo-backup", "pomelo-vpn" };
		int good = 0;
		for (size_t i = 0; i < LEN(ok); i++) if (!strncmp(arg, ok[i], strlen(ok[i])) && (arg[strlen(ok[i])] == 0 || arg[strlen(ok[i])] == ' ') && !strpbrk(arg, ";|&$`<>\n")) good = 1;
		if (!good) return 0;
		argv[0] = "@open";
		argv[1] = dup_arg(0, arg);
		return 2;
	}
	if (!strcmp(fix, "kill")) {
		int pid;
		char comm[40];
		if (!check_pid(arg, &pid, comm, sizeof comm)) return 0;
		argv[0] = "kill"; argv[1] = "-TERM"; argv[2] = dup_arg(0, arg);
		snprintf(argbuf[0], sizeof argbuf[0], "%d", pid);
		snprintf(msg, n, _("會請「%s」（編號 %d）正常結束。它還沒存檔的資料會遺失。"), comm, pid);
		return 3;
	}
	if (!strcmp(fix, "svc-restart")) {
		if (!dr_valid_unit(arg)) return 0;
		*admin = 1;
		argv[0] = "systemctl"; argv[1] = "restart"; argv[2] = dup_arg(0, arg);
		snprintf(msg, n, _("會重新啟動服務 %s。需要管理員權限。"), arg);
		return 3;
	}
	if (!strcmp(fix, "svc-disable")) {
		if (strcmp(arg, "NetworkManager-wait-online.service") && strcmp(arg, "systemd-networkd-wait-online.service")) return 0;
		*admin = 1;
		argv[0] = "systemctl"; argv[1] = "disable"; argv[2] = dup_arg(0, arg);
		snprintf(msg, n, _("會停用 %s（下次開機不再等待它；要還原時執行 systemctl enable %s）。"), arg, arg);
		return 3;
	}
	if (!strcmp(fix, "journal-vacuum")) {
		*admin = 1;
		argv[0] = "journalctl"; argv[1] = "--vacuum-size=500M";
		snprintf(msg, n, "%s", _("會刪掉最舊的日誌，只留 500 MB。已經刪掉的日誌無法復原。"));
		return 2;
	}
	return 0;
}

int dr_fw_argv(const char *op, const char *arg, char **argv, int max, int *admin, char *msg, size_t n)
{
	*admin = 0;
	msg[0] = 0;
	if (!op || !*op || max < 8 || !dr_fw_write()) return 0;   /* 預設不改防火牆 */
	if (!strcmp(op, "ufw-enable")) {
		*admin = 1;
		argv[0] = "ufw"; argv[1] = "--force"; argv[2] = "enable";
		snprintf(msg, n, "%s", _("會啟用 ufw：預設擋掉所有進來的連線。如果你正在用 SSH 遠端連線，請先放行 22 埠，否則連線會中斷。"));
		return 3;
	}
	if (!strcmp(op, "ufw-disable")) {
		*admin = 1;
		argv[0] = "ufw"; argv[1] = "disable";
		snprintf(msg, n, "%s", _("會關閉 ufw，所有埠都不再受防火牆保護。"));
		return 2;
	}
	if (!strcmp(op, "ufw-allow") || !strcmp(op, "ufw-deny")) {
		if (!dr_valid_port(arg)) return 0;
		int allow = op[4] == 'a';
		*admin = 1;
		argv[0] = "ufw"; argv[1] = allow ? "allow" : "deny"; argv[2] = dup_arg(0, arg);
		snprintf(msg, n, allow ? _("會讓 %s 可以從外面連進來。") : _("會擋掉從外面連到 %s 的連線。"), arg);
		return 3;
	}
	if (!strcmp(op, "fwd-allow") || !strcmp(op, "fwd-block")) {
		if (!dr_valid_port(arg) || !strchr(arg, '/')) return 0;   /* firewalld 要寫 8080/tcp */
		int allow = op[4] == 'a';
		*admin = 1;
		argv[0] = "sh"; argv[1] = "-c";
		argv[2] = dup_arg(0, allow ? "firewall-cmd --permanent --add-port=\"$1\" && firewall-cmd --reload" : "firewall-cmd --permanent --remove-port=\"$1\" && firewall-cmd --reload");
		argv[3] = "sh"; argv[4] = dup_arg(1, arg);
		snprintf(msg, n, allow ? _("會在 firewalld 放行 %s（永久）。") : _("會在 firewalld 移除 %s 的放行（永久）。"), arg);
		return 5;
	}
	if (!strcmp(op, "fwd-enable")) {
		*admin = 1;
		argv[0] = "systemctl"; argv[1] = "enable"; argv[2] = "--now"; argv[3] = "firewalld";
		snprintf(msg, n, "%s", _("會啟用並啟動 firewalld（預設只放行 SSH 等少數服務）。"));
		return 4;
	}
	if (!strcmp(op, "fw-install")) {
		const char *deb[] = { "ufw" };
		const char *pkg = pm_pkg_name("ufw");
		if (!pkg) { deb[0] = "firewalld"; pkg = pm_pkg_name("firewalld"); }
		if (!pkg) return 0;
		int k = pm_pkg_argv("install", deb, 1, argv, max);
		if (k <= 0) return 0;
		*admin = 1;
		snprintf(msg, n, _("會安裝 %s（防火牆）。安裝後再回來按「啟用防火牆」。"), pkg);
		return k;
	}
	return 0;
}
