/* SPDX-License-Identifier: GPL-3.0-or-later */
/* logclass.c — 日誌行的安全事件分類：失敗／成功登入、sudo／su、帳號與群組、密碼變更、SSH 金鑰、服務啟停、核心錯誤與 OOM、
 * 模組載入、防火牆、套件、排程、sshd 異常、segfault
 *
 * 全部是「子字串比對」，不用正規表示式（沒有 ReDoS 風險，而且快：一百萬行大約一秒）；每一行先用程式名稱（ident）分流，
 * 只對可能有關的規則比對。分類是輔助標示，不是判決：一條 "Failed password" 可能是你自己打錯密碼。 */
#include "intr.h"
#include <ctype.h>

const char *intr_ev_name(int ev)
{
	switch (ev) {
	case EV_FAIL_LOGIN: return _("失敗登入");
	case EV_OK_LOGIN: return _("成功登入");
	case EV_SUDO: return _("sudo／su");
	case EV_ACCOUNT: return _("帳號與群組變更");
	case EV_PASSWD: return _("密碼變更");
	case EV_SSHKEY: return _("SSH 金鑰登入");
	case EV_SERVICE: return _("服務啟停");
	case EV_KERNEL: return _("核心錯誤與 OOM");
	case EV_MODULE: return _("核心模組");
	case EV_FIREWALL: return _("防火牆");
	case EV_PKG: return _("套件安裝與移除");
	case EV_CRON: return _("排程執行");
	case EV_SSHD_ODD: return _("sshd 異常");
	case EV_SEGFAULT: return _("程式當掉（segfault）");
	}
	return "";
}

const char *intr_ev_glyph(int ev)
{
	static const char *g[EV_N] = { "×", "→", "$", "◆", "*", "K", "▶", "⚠", "▣", "▦", "▤", "○", "?", "#" };
	return ev >= 0 && ev < EV_N ? g[ev] : "·";
}

int intr_ev_sev(int ev, int root)
{
	switch (ev) {
	case EV_FAIL_LOGIN: return DR_SEV_LOW;
	case EV_OK_LOGIN: return root ? DR_SEV_HIGH : DR_SEV_INFO;
	case EV_SUDO: return DR_SEV_LOW;
	case EV_ACCOUNT: return DR_SEV_MED;
	case EV_PASSWD: return DR_SEV_MED;
	case EV_SSHKEY: return DR_SEV_LOW;
	case EV_SERVICE: return DR_SEV_INFO;
	case EV_KERNEL: return DR_SEV_MED;
	case EV_MODULE: return DR_SEV_MED;
	case EV_FIREWALL: return DR_SEV_INFO;
	case EV_PKG: return DR_SEV_INFO;
	case EV_CRON: return DR_SEV_INFO;
	case EV_SSHD_ODD: return DR_SEV_LOW;
	case EV_SEGFAULT: return DR_SEV_LOW;
	}
	return DR_SEV_INFO;
}

int intr_level_from_text(const char *m)
{
	/* 0 錯誤、1 警告、2 資訊 */
	static const char *err[] = { "error", "fail", "fatal", "panic", "critical", "denied", "refused", "segfault", "oom", "killed process", "cannot", "unable to", "invalid" };
	static const char *warn[] = { "warn", "timeout", "timed out", "deprecated", "retry", "reject", "drop", "block" };
	char lo[256];
	size_t k = 0;
	for (; m[k] && k < sizeof lo - 1; k++) lo[k] = (char)tolower((unsigned char)m[k]);
	lo[k] = 0;
	for (size_t i = 0; i < LEN(err); i++) if (strstr(lo, err[i])) return 0;
	for (size_t i = 0; i < LEN(warn); i++) if (strstr(lo, warn[i])) return 1;
	return 2;
}

static void grab(const char *p, char *out, size_t n)
{
	size_t k = 0;
	while (*p && *p != ' ' && *p != '\t' && *p != ',' && *p != ';' && *p != ')' && *p != '\'' && *p != '"' && k + 1 < n) out[k++] = *p++;
	out[k] = 0;
}

static const char *after(const char *m, const char *key)
{
	const char *p = strstr(m, key);
	return p ? p + strlen(key) : NULL;
}

static void user_from(const char *m, IEvent *e)
{
	const char *p;
	if (!e) return;
	if ((p = after(m, " for invalid user "))) grab(p, e->user, sizeof e->user);
	else if ((p = after(m, " for user "))) grab(p, e->user, sizeof e->user);
	else if ((p = after(m, "Invalid user "))) grab(p, e->user, sizeof e->user);
	else if ((p = after(m, " for "))) grab(p, e->user, sizeof e->user);
	else if ((p = after(m, "user=")) || (p = after(m, "USER="))) grab(p, e->user, sizeof e->user);
	else if ((p = after(m, "user "))) grab(p, e->user, sizeof e->user);
	if (!e->user[0] && (p = after(m, "of user "))) grab(p, e->user, sizeof e->user);
	if (!strcmp(e->user, "root")) e->root = 1;
}
static void ip_from(const char *m, IEvent *e)
{
	const char *p;
	if (!e) return;
	if ((p = after(m, " from "))) {
		grab(p, e->ip, sizeof e->ip);
		/* 只接受像位址的內容（數字、點、冒號、十六進位字母） */
		for (char *q = e->ip; *q; q++) if (!isxdigit((unsigned char)*q) && *q != '.' && *q != ':') { e->ip[0] = 0; break; }
	}
	if (!e->ip[0] && (p = after(m, "SRC="))) grab(p, e->ip, sizeof e->ip);
	if (!e->ip[0] && (p = after(m, "rhost="))) grab(p, e->ip, sizeof e->ip);
	if (!e->ip[0] && (p = after(m, "addr="))) grab(p, e->ip, sizeof e->ip);
}

static int ident_is(const char *ident, const char *a) { return !strcmp(ident, a); }
static int ident_pre(const char *ident, const char *a) { return !strncmp(ident, a, strlen(a)); }

unsigned intr_classify(const char *ident, const char *m, IEvent *e)
{
	unsigned ev = 0;
	if (e) { memset(e, 0, sizeof *e); e->ev = -1; e->level = intr_level_from_text(m); snprintf(e->unit, sizeof e->unit, "%s", ident); }
	/* --- sshd --- */
	if (ident_pre(ident, "sshd")) {
		if (strstr(m, "Failed password") || strstr(m, "Failed publickey") || strstr(m, "Failed keyboard") || strstr(m, "Invalid user") || strstr(m, "authentication failure") || strstr(m, "maximum authentication attempts") || strstr(m, "Failed none") || strstr(m, "Connection closed by authenticating user") || strstr(m, "Disconnected from authenticating user") || strstr(m, "Connection reset by authenticating")) {
			ev |= EV_BIT(EV_FAIL_LOGIN);
			if (e) { user_from(m, e); ip_from(m, e); snprintf(e->method, sizeof e->method, "%s", strstr(m, "publickey") ? "publickey" : strstr(m, "password") ? "password" : "ssh"); }
		}
		if (strstr(m, "Accepted password") || strstr(m, "Accepted publickey") || strstr(m, "Accepted keyboard-interactive") || strstr(m, "Accepted gssapi") || strstr(m, "Accepted hostbased")) {
			ev |= EV_BIT(EV_OK_LOGIN);
			if (strstr(m, "Accepted publickey")) ev |= EV_BIT(EV_SSHKEY);
			if (e) { user_from(m, e); ip_from(m, e); snprintf(e->method, sizeof e->method, "%s", strstr(m, "publickey") ? "publickey" : strstr(m, "password") ? "password" : "ssh"); }
		}
		if (strstr(m, "Did not receive identification") || strstr(m, "Bad protocol version") || strstr(m, "kex_exchange_identification") || strstr(m, "Unable to negotiate") || strstr(m, "banner exchange") || strstr(m, "Protocol major versions differ") || strstr(m, "Corrupted MAC") || strstr(m, "error: maximum") || strstr(m, "Bad packet length") || strstr(m, "Timeout before authentication") || strstr(m, "Received disconnect") || strstr(m, "ssh_dispatch_run_fatal") || strstr(m, "PAM: ") || strstr(m, "reverse mapping checking")) {
			ev |= EV_BIT(EV_SSHD_ODD);
			if (e && !e->ip[0]) ip_from(m, e);
		}
		if (strstr(m, "Server listening") || strstr(m, "Received signal") || strstr(m, "Received SIGHUP") || strstr(m, "Exiting")) ev |= EV_BIT(EV_SERVICE);
	}
	/* --- sudo／su --- */
	else if (ident_is(ident, "sudo") || ident_is(ident, "su") || ident_is(ident, "su-l") || ident_is(ident, "doas") || ident_is(ident, "pkexec")) {
		if (strstr(m, "COMMAND=") || strstr(m, "session opened") || strstr(m, "Successful su") || strstr(m, "(to ") || strstr(m, "Executing command")) {
			ev |= EV_BIT(EV_SUDO);
			if (e) { const char *p = strstr(m, "USER="); if (p) { grab(p + 5, e->target, sizeof e->target); if (!strcmp(e->target, "root")) e->root = 1; } const char *q = strstr(m, " : "); if (q) { size_t k = 0; const char *s = m; while (*s == ' ') s++; while (s < q && k + 1 < sizeof e->user && *s != ' ') e->user[k++] = *s++; e->user[k] = 0; } else user_from(m, e); }
			if (strstr(m, "insmod") || strstr(m, "modprobe") || strstr(m, "rmmod")) ev |= EV_BIT(EV_MODULE);
		}
		if (strstr(m, "incorrect password") || strstr(m, "authentication failure") || strstr(m, "FAILED su") || strstr(m, "NOT in sudoers") || strstr(m, "not allowed") || strstr(m, "user NOT") || strstr(m, "pam_authenticate")) {
			ev |= EV_BIT(EV_SUDO) | EV_BIT(EV_FAIL_LOGIN);
			if (e) user_from(m, e);
		}
	}
	/* --- 登入管理 --- */
	else if (ident_is(ident, "login") || ident_is(ident, "systemd-logind") || ident_is(ident, "gdm-password") || ident_is(ident, "lightdm") || ident_is(ident, "pomelo-dm") || ident_is(ident, "sddm") || ident_is(ident, "gdm-launch-environment")) {
		if (strstr(m, "FAILED LOGIN") || strstr(m, "authentication failure") || strstr(m, "Failed to authenticate")) { ev |= EV_BIT(EV_FAIL_LOGIN); if (e) { user_from(m, e); ip_from(m, e); } }
		else if (strstr(m, "ROOT LOGIN") || strstr(m, "LOGIN ON") || strstr(m, "New session") || strstr(m, "session opened") || strstr(m, "Logged in") || strstr(m, "Accepted login")) {
			ev |= EV_BIT(EV_OK_LOGIN);
			if (e) { user_from(m, e); if (strstr(m, "ROOT LOGIN")) { e->root = 1; snprintf(e->user, sizeof e->user, "root"); } }
		}
	}
	/* --- 帳號與群組 --- */
	else if (ident_is(ident, "useradd") || ident_is(ident, "userdel") || ident_is(ident, "usermod") || ident_is(ident, "groupadd") || ident_is(ident, "groupdel") || ident_is(ident, "groupmod") || ident_is(ident, "adduser") || ident_is(ident, "deluser") || ident_is(ident, "newusers") || ident_is(ident, "gpasswd") || ident_is(ident, "addgroup") || ident_is(ident, "delgroup")) {
		ev |= EV_BIT(EV_ACCOUNT);
		if (e) { const char *p = after(m, "new user: name="); if (!p) p = after(m, "delete user '"); if (!p) p = after(m, "add '"); if (p) grab(p, e->user, sizeof e->user); for (char *q = e->user; *q; q++) if (*q == '\'' ) *q = 0; if (strstr(m, "UID=0") || strstr(m, "uid=0")) e->root = 1; }
	}
	else if (ident_is(ident, "passwd") || ident_is(ident, "chpasswd") || ident_is(ident, "chage") || ident_is(ident, "chfn") || ident_is(ident, "chsh")) {
		if (strstr(m, "password changed") || strstr(m, "password expiry") || ident_is(ident, "chpasswd") || strstr(m, "chauthtok")) { ev |= EV_BIT(EV_PASSWD); if (e) user_from(m, e); }
	}
	/* --- 排程 --- */
	else if (ident_is(ident, "CRON") || ident_is(ident, "cron") || ident_is(ident, "crond") || ident_is(ident, "anacron") || ident_is(ident, "atd")) {
		if (strstr(m, "CMD (") || strstr(m, "CMD(") || strstr(m, "REPLACE (") || strstr(m, "BEGIN EDIT") || strstr(m, "DELETE (") || strstr(m, "RELOAD") || strstr(m, "Job ")) {
			ev |= EV_BIT(EV_CRON);
			if (e) { const char *p = strchr(m, '('); if (p) { size_t k = 0; p++; while (*p && *p != ')' && k + 1 < sizeof e->user) e->user[k++] = *p++; e->user[k] = 0; if (!strcmp(e->user, "root")) e->root = 1; } }
			if (strstr(m, "REPLACE (") || strstr(m, "BEGIN EDIT") || strstr(m, "DELETE (")) ev |= EV_BIT(EV_ACCOUNT);   /* 有人改了 crontab */
		}
	}
	/* --- 核心 --- */
	else if (ident_is(ident, "kernel") || ident_is(ident, "kern")) {
		if (strstr(m, "SRC=") && strstr(m, "DST=") && (strstr(m, "PROTO=") || strstr(m, "IN="))) { ev |= EV_BIT(EV_FIREWALL); if (e) { ip_from(m, e); const char *p = strstr(m, "DPT="); if (p) grab(p + 4, e->target, sizeof e->target); } }
		if (strstr(m, "Out of memory") || strstr(m, "oom-kill") || strstr(m, "Killed process") || strstr(m, "oom_reaper") || strstr(m, "invoked oom-killer") || strstr(m, "BUG:") || strstr(m, "Oops") || strstr(m, "kernel panic") || strstr(m, "Kernel panic") || strstr(m, "Call Trace") || strstr(m, "general protection fault") || strstr(m, "Hardware Error") || strstr(m, "I/O error") || strstr(m, "EXT4-fs error") || strstr(m, "XFS (") || strstr(m, "Machine check") || strstr(m, "blocked for more than") || strstr(m, "soft lockup") || strstr(m, "hung_task")) ev |= EV_BIT(EV_KERNEL);
		if (strstr(m, "segfault at") || strstr(m, "traps:")) ev |= EV_BIT(EV_SEGFAULT);
		if (strstr(m, "taints kernel") || strstr(m, "module verification failed") || strstr(m, "Unknown symbol") || strstr(m, "module: ") || strstr(m, "loading out-of-tree module")) ev |= EV_BIT(EV_MODULE);
	}
	/* --- systemd 與模組載入 --- */
	else if (ident_is(ident, "systemd") || ident_is(ident, "init")) {
		if ((strstr(m, "Started ") || strstr(m, "Stopped ") || strstr(m, "Starting ") || strstr(m, "Stopping ")) &&
		    (strstr(m, "OpenBSD Secure Shell") || strstr(m, "ssh.service") || strstr(m, "sshd") || strstr(m, "Cron") || strstr(m, "cron.service") || strstr(m, "crond") || strstr(m, "irewall") || strstr(m, "ufw") || strstr(m, "nftables") || strstr(m, "iptables") || strstr(m, "fail2ban") || strstr(m, "auditd"))) ev |= EV_BIT(EV_SERVICE);
		if (strstr(m, "Failed with result") || strstr(m, "Failed to start") || strstr(m, "entered failed state") || strstr(m, "start request repeated too quickly")) ev |= EV_BIT(EV_SERVICE);
	}
	else if (ident_is(ident, "systemd-modules-load") || ident_is(ident, "modprobe") || ident_is(ident, "insmod") || ident_is(ident, "kmod")) ev |= EV_BIT(EV_MODULE);
	else if (ident_is(ident, "systemd-coredump") || ident_is(ident, "abrt-hook-ccpp") || ident_is(ident, "apport")) { if (strstr(m, "dumped core") || strstr(m, "Process ") || strstr(m, "crashed")) ev |= EV_BIT(EV_SEGFAULT); }
	else if (ident_is(ident, "ufw") || ident_pre(ident, "UFW") || ident_is(ident, "firewalld") || ident_is(ident, "nft") || ident_is(ident, "pomelo-firewall")) {
		if (strstr(m, "BLOCK") || strstr(m, "DROP") || strstr(m, "REJECT") || (strstr(m, "SRC=") && strstr(m, "DST="))) { ev |= EV_BIT(EV_FIREWALL); if (e) { ip_from(m, e); const char *p = strstr(m, "DPT="); if (p) grab(p + 4, e->target, sizeof e->target); } }
	}
	/* --- 套件 --- */
	else if (ident_is(ident, "dpkg") || ident_is(ident, "apt") || ident_is(ident, "dnf") || ident_is(ident, "rpm") || ident_is(ident, "yum") || ident_is(ident, "packagekitd")) {
		if (strstr(m, "install ") || strstr(m, "remove ") || strstr(m, "purge ") || strstr(m, "upgrade ") || strstr(m, "Installed:") || strstr(m, "Erased:") || strstr(m, "Upgraded:") || strstr(m, "Removed:")) ev |= EV_BIT(EV_PKG);
	}
	/* 任何來源的 segfault 與核心訊息（例如 ident 是 kernel 以外的 syslog 轉送） */
	if (!(ev & EV_BIT(EV_SEGFAULT)) && strstr(m, " segfault at ")) ev |= EV_BIT(EV_SEGFAULT);
	if (!(ev & EV_BIT(EV_FIREWALL)) && strstr(m, "SRC=") && strstr(m, "DST=") && strstr(m, "PROTO=")) { ev |= EV_BIT(EV_FIREWALL); if (e) ip_from(m, e); }
	/* PAM 的失敗與成功（任何服務） */
	if (!(ev & (EV_BIT(EV_FAIL_LOGIN) | EV_BIT(EV_OK_LOGIN))) && strstr(m, "pam_unix(")) {
		if (strstr(m, "authentication failure")) { ev |= EV_BIT(EV_FAIL_LOGIN); if (e) { user_from(m, e); ip_from(m, e); } }
		else if (strstr(m, "session opened for user") && !strstr(ident, "cron") && !strstr(ident, "CRON") && !ident_is(ident, "sudo") && !ident_is(ident, "su") && !strstr(m, "by (uid=0)")) { ev |= EV_BIT(EV_OK_LOGIN); if (e) user_from(m, e); }
	}
	if (e && ev) {
		for (int i = 0; i < EV_N; i++) if (ev & EV_BIT(i)) { e->ev = i; break; }
		if (!e->root && strstr(m, "root") && (ev & (EV_BIT(EV_OK_LOGIN) | EV_BIT(EV_SUDO))) && (strstr(m, "for root") || strstr(m, "user root") || strstr(m, "USER=root"))) e->root = 1;
	}
	return ev;
}

void intr_events_text(const IEvent *e, char *out, size_t n)
{
	out[0] = 0;
	size_t o = 0;
	if (e->ev >= 0) o += (size_t)snprintf(out + o, n - o, "%s：%s\n", _("事件類型"), intr_ev_name(e->ev));
	if (e->unit[0] && o < n) o += (size_t)snprintf(out + o, n - o, "%s：%s\n", _("程式／服務"), e->unit);
	if (e->user[0] && o < n) o += (size_t)snprintf(out + o, n - o, "%s：%s%s\n", _("使用者"), e->user, e->root ? _("（root）") : "");
	if (e->ip[0] && o < n) o += (size_t)snprintf(out + o, n - o, "%s：%s\n", _("來源位址"), e->ip);
	if (e->method[0] && o < n) o += (size_t)snprintf(out + o, n - o, "%s：%s\n", _("方式"), e->method);
	if (e->target[0] && o < n) o += (size_t)snprintf(out + o, n - o, "%s：%s\n", _("目標"), e->target);
	if (e->pid && o < n) o += (size_t)snprintf(out + o, n - o, "PID：%d\n", e->pid);
	if (o && out[o - 1] == '\n') out[o - 1] = 0;
}
