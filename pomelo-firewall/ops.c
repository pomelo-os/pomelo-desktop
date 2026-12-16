/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ops.c — 防護（POMELO_* 鏈與 ipset）、封鎖清單、安全網（待確認的還原）、變更紀錄 */
#include "fw.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/wait.h>

const char *fw_var_dir(void) { const char *e = getenv("POMELO_FW_VAR"); return e && *e ? e : "/var/lib/pomelo-firewall"; }
static void vpath(char *o, size_t n, const char *f) { snprintf(o, n, "%s/%s", fw_var_dir(), f); }

int fw_valid_target_ip(const char *in, char *norm, size_t n)
{
	if (!in) return -1;
	int v6 = strchr(in, ':') != NULL;
	return fw_valid_addr_list(in, v6, norm, n) || strchr(norm, ',') ? -1 : 0;
}
void fw_history_add(const char *action, const char *detail)
{
	char p[300], line[600];
	fw_mkdir_p(fw_var_dir(), 0755);
	vpath(p, sizeof p, "history.log");
	const char *u = getenv("PKEXEC_UID");
	char d2[400]; fw_cpy(d2, sizeof d2, detail ? detail : "");
	for (char *c = d2; *c; c++) if ((unsigned char)*c < 0x20) *c = ' ';
	snprintf(line, sizeof line, "%ld\t%s\t%s\t%s\n", (long)time(NULL), u ? u : "root", action, d2);
	int fd = open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0644);
	if (fd >= 0) { if (write(fd, line, strlen(line)) < 0) {} close(fd); }
}

/* ------------------------------------------------------------ 防護設定檔 */
int fw_protect_format_kv(const FwProtect *p, Sb *o)
{
#define I(k) sb_printf(o, #k "=%d\n", p->k)
#define S(k) sb_printf(o, #k "=%s\n", p->k)
	I(on); I(level); I(invalid); I(badflags); I(syn_on); I(syn_rate); I(syn_burst); I(icmp_on); I(icmp_rate); I(conn_on); I(conn_max); S(conn_ports);
	I(newrate_on); I(newrate); I(ab_on); S(ab_ports); I(ab_count); I(ab_window); I(ab_ban); I(ab_escalate); I(scan_on); I(scan_rate); I(exempt_private); I(spoof_on); I(log_on); I(v6);
	return 0;
#undef I
#undef S
}
int fw_protect_parse_kv(FwProtect *p, const char *text, char *err, size_t en)
{
	fw_protect_defaults(p, 1);
	struct { const char *k; void *v; int str; } m[] = {
#define I(k) { #k, &p->k, 0 }
#define S(k) { #k, p->k, 1 }
		I(on), I(level), I(invalid), I(badflags), I(syn_on), I(syn_rate), I(syn_burst), I(icmp_on), I(icmp_rate), I(conn_on), I(conn_max), S(conn_ports), I(newrate_on), I(newrate),
		I(ab_on), S(ab_ports), I(ab_count), I(ab_window), I(ab_ban), I(ab_escalate), I(scan_on), I(scan_rate), I(exempt_private), I(spoof_on), I(log_on), I(v6),
	};
#undef I
#undef S
	if (strlen(text) > 8192) { snprintf(err, en, "%s", _("設定太長")); return -1; }
	for (const char *s = text; *s; ) {
		const char *e = strchr(s, '\n'); size_t l = e ? (size_t)(e - s) : strlen(s);
		char line[200];
		if (l >= sizeof line) { snprintf(err, en, "%s", _("設定行太長")); return -1; }
		memcpy(line, s, l); line[l] = 0;
		s += l + (e ? 1 : 0);
		if (!line[0]) continue;
		char *eq = strchr(line, '=');
		if (!eq) { snprintf(err, en, "%s", _("設定格式不對")); return -1; }
		*eq++ = 0;
		int ok = 0;
		for (size_t i = 0; i < LEN_(m); i++) if (!strcmp(m[i].k, line)) {
			if (m[i].str) { if (strlen(eq) >= 64) { snprintf(err, en, "%s", _("設定值太長")); return -1; } strcpy((char *)m[i].v, eq); }
			else {
				char *end; long v = strtol(eq, &end, 10);
				if (*end || end == eq || v < -1 || v > 100000000L) { snprintf(err, en, "%s %s", _("設定值不是數字："), line); return -1; }
				*(int *)m[i].v = (int)v;
			}
			ok = 1;
		}
		if (!ok) { snprintf(err, en, "%s %.30s", _("不認得的設定項目："), line); return -1; }
	}
	return fw_protect_validate(p, err, en);
}
int fw_protect_load(FwProtect *p)
{
	char path[300], err[100];
	vpath(path, sizeof path, "protect.conf");
	char *t = fw_slurp(path, 8192, NULL);
	if (!t) { fw_protect_defaults(p, 1); return -1; }
	int r = fw_protect_parse_kv(p, t, err, sizeof err);
	free(t);
	if (r) fw_protect_defaults(p, 1);
	return r;
}
int fw_protect_save(const FwProtect *p)
{
	Sb o; sb_init(&o);
	fw_protect_format_kv(p, &o);
	char path[300];
	fw_mkdir_p(fw_var_dir(), 0755);
	vpath(path, sizeof path, "protect.conf");
	int r = fw_atomic_write(path, o.p, o.n, 0644);
	sb_free(&o);
	return r;
}

/* ------------------------------------------------------------ ipset */
static int sh(char *const av[], char *err, size_t en)
{
	char *o = NULL;
	int r = fw_run(av, NULL, &o, 2000, 30);
	if (r != 0 && err && en) snprintf(err, en, "%s %s：%.150s", av[0], _("失敗"), o ? o : "");
	free(o);
	return r;
}
static int have_ipset(void) { return access("/usr/sbin/ipset", X_OK) == 0 || access("/sbin/ipset", X_OK) == 0 || access("/usr/bin/ipset", X_OK) == 0; }
static int ipset_create_all(char *err, size_t en)
{
	static const struct { const char *name; const char *type; int v6; int comment; } sets[] = {
		{ "pomelo_allow4", "hash:net", 0, 0 }, { "pomelo_allow6", "hash:net", 1, 0 }, { "pomelo_ban4", "hash:net", 0, 0 }, { "pomelo_ban6", "hash:net", 1, 0 },
		{ "pomelo_scan4", "hash:ip", 0, 0 }, { "pomelo_scan6", "hash:ip", 1, 0 }, { "pomelo_strike1_4", "hash:ip", 0, 0 }, { "pomelo_strike1_6", "hash:ip", 1, 0 },
		{ "pomelo_strike2_4", "hash:ip", 0, 0 }, { "pomelo_strike2_6", "hash:ip", 1, 0 },
	};
	for (size_t i = 0; i < LEN_(sets); i++) {
		char *av[16]; int k = 0;
		av[k++] = "ipset"; av[k++] = "create"; av[k++] = "-exist"; av[k++] = (char *)sets[i].name; av[k++] = (char *)sets[i].type;
		av[k++] = "family"; av[k++] = sets[i].v6 ? "inet6" : "inet"; av[k++] = "timeout"; av[k++] = "0"; av[k++] = "maxelem"; av[k++] = "262144";
		if (sets[i].comment) av[k++] = "comment";
		av[k] = NULL;
		if (sh(av, err, en)) return -1;
	}
	return 0;
}
int fw_ops_protect_active(void)
{
	char *av[] = { "iptables", "-C", "INPUT", "-j", "POMELO_INPUT", NULL };
	return sh(av, NULL, 0) == 0;
}
int fw_ops_protect_apply(const FwProtect *p, char *err, size_t en)
{
	if (fw_protect_validate(p, err, en)) return -1;
	int ipset = have_ipset(), v6skip = 0;
	if (ipset && ipset_create_all(err, en)) return -1;
	char name[48];
	if (fw_backup_make("防護套用前自動備份", name, sizeof name)) { snprintf(err, en, "%s", _("無法建立備份")); return -1; }
	for (int v6 = 0; v6 < 2; v6++) {
		if (v6 && !p->v6) break;
		if (v6) { char *t6[] = { "ip6tables", "-S", "INPUT", NULL }; if (sh(t6, NULL, 0) != 0) { v6skip = 1; break; } }
		Sb t; sb_init(&t);
		fw_protect_restore_text(p, v6, ipset, NULL, 0, &t);
		char *av[] = { v6 ? "ip6tables-restore" : "iptables-restore", "--noflush", NULL };
		char *o = NULL;
		int r = fw_run(av, t.p, &o, 4000, 60);
		sb_free(&t);
		if (r != 0) { snprintf(err, en, "%s：%.200s", _("防護規則載入失敗（沒有改動任何東西）"), o ? o : ""); free(o); return -1; }
		free(o);
		char *c[] = { v6 ? "ip6tables" : "iptables", "-C", "INPUT", "-j", "POMELO_INPUT", NULL };
		if (sh(c, NULL, 0) != 0) {
			char *ins[] = { v6 ? "ip6tables" : "iptables", "-I", "INPUT", "1", "-j", "POMELO_INPUT", NULL };
			if (sh(ins, err, en)) return -1;
		}
	}
	/* 白名單：本機與目前連線的來源 */
	FwSession ses[16]; int ns = fw_sessions(ses, 16);
	for (int i = 0; i < ns && ipset; i++) { char e2[100]; fw_ops_allow(ses[i].ip, 1, e2, sizeof e2); }
	fw_protect_save(p);
	fw_history_add("protect-apply", ipset ? "ipset" : "no-ipset");
	if (!ipset) snprintf(err, en, "%s", _("沒有安裝 ipset：已套用洪水與連線限制，但自動封鎖需要 ipset（請安裝 ipset 套件）"));
	else if (v6skip) snprintf(err, en, "%s", _("這個系統的 IPv6 防火牆不可用（核心沒有 ip6tables 表），只套用了 IPv4"));
	return ipset && !v6skip ? 0 : 2;
}
int fw_ops_protect_remove(char *err, size_t en)
{
	for (int v6 = 0; v6 < 2; v6++) {
		const char *t = v6 ? "ip6tables" : "iptables";
		for (int i = 0; i < 8; i++) { char *av[] = { (char *)t, "-D", "INPUT", "-j", "POMELO_INPUT", NULL }; if (sh(av, NULL, 0)) break; }
		static const char *const ch[] = { "POMELO_INPUT", "POMELO_BAN1", "POMELO_BAN2", "POMELO_BAN3", "POMELO_BANS", "POMELO_DROP" };
		for (size_t i = 0; i < LEN_(ch); i++) { char *f[] = { (char *)t, "-F", (char *)ch[i], NULL }; sh(f, NULL, 0); }
		for (size_t i = 0; i < LEN_(ch); i++) { char *x[] = { (char *)t, "-X", (char *)ch[i], NULL }; sh(x, NULL, 0); }
	}
	static const char *const sets[] = { "pomelo_allow4", "pomelo_allow6", "pomelo_ban4", "pomelo_ban6", "pomelo_scan4", "pomelo_scan6", "pomelo_strike1_4", "pomelo_strike1_6", "pomelo_strike2_4", "pomelo_strike2_6" };
	if (have_ipset()) for (size_t i = 0; i < LEN_(sets); i++) { char *d[] = { "ipset", "destroy", (char *)sets[i], NULL }; sh(d, NULL, 0); }
	char p[300]; vpath(p, sizeof p, "protect.conf"); unlink(p);
	fw_history_add("protect-remove", "");
	(void)err; (void)en;
	return 0;
}

/* ------------------------------------------------------------ 封鎖／允許 */
/* 封鎖原因：不使用 ipset 的 comment 擴充（Debian 13 的 ipset 7.22 在加入帶 comment 的元素時會 segfault），改存旁邊的檔案 */
static void meta_path(char *o, size_t n) { snprintf(o, n, "%s/ban-reasons.tsv", fw_var_dir()); }
static void meta_rewrite(const char *ip, const char *reason)
{
	char p[300]; meta_path(p, sizeof p);
	char *old = fw_slurp(p, 4 << 20, NULL);
	Sb o; sb_init(&o);
	if (old) for (char *sp, *line = strtok_r(old, "\n", &sp); line; line = strtok_r(NULL, "\n", &sp)) {
		char *t = strchr(line, '\t'); if (!t) continue;
		if ((size_t)(t - line) == strlen(ip) && !strncmp(line, ip, strlen(ip))) continue;
		sb_add(&o, line); sb_add(&o, "\n");
	}
	if (reason) sb_printf(&o, "%s\t%ld\t%s\n", ip, (long)time(NULL), reason);
	fw_mkdir_p(fw_var_dir(), 0755);
	if (o.n > (2u << 20)) { char *cut = strchr(o.p + o.n / 2, '\n'); if (cut) { char *dup = strdup(cut + 1); sb_free(&o); sb_init(&o); sb_add(&o, dup); free(dup); } }
	fw_atomic_write(p, o.p ? o.p : "", o.n, 0644);
	sb_free(&o); free(old);
}
static void meta_set(const char *ip, const char *reason) { meta_rewrite(ip, reason); }
static void meta_del(const char *ip) { meta_rewrite(ip, NULL); }
static int meta_get(const char *ip, char *reason, size_t rn, long *when)
{
	char p[300]; meta_path(p, sizeof p);
	char *t = fw_slurp(p, 4 << 20, NULL);
	int found = 0;
	if (t) for (char *sp, *line = strtok_r(t, "\n", &sp); line; line = strtok_r(NULL, "\n", &sp)) {
		char *a = strchr(line, '\t'); if (!a) continue; *a++ = 0;
		if (strcmp(line, ip)) continue;
		char *b = strchr(a, '\t'); if (!b) continue; *b++ = 0;
		*when = atol(a); fw_cpy(reason, rn, b); found = 1;
	}
	free(t);
	return found;
}

int fw_ops_ban(const char *ip, long secs, const char *reason, char *err, size_t en)
{
	char norm[100];
	if (fw_valid_target_ip(ip, norm, sizeof norm)) { snprintf(err, en, "%s", _("IP 格式不對")); return -1; }
	if (reason && (strlen(reason) > 60 || !fw_valid_comment(reason))) { snprintf(err, en, "%s", _("原因含有不允許的字元")); return -1; }
	int v6 = strchr(norm, ':') != NULL;
	if (!have_ipset()) {
		/* 退回逐條規則：放在 POMELO_INPUT 最前面（沒有逾時；數量上限 500） */
		char *c[] = { v6 ? "ip6tables" : "iptables", "-N", "POMELO_BANLIST", NULL }; sh(c, NULL, 0);
		char *chk[] = { v6 ? "ip6tables" : "iptables", "-C", "INPUT", "-j", "POMELO_BANLIST", NULL };
		if (sh(chk, NULL, 0)) { char *ins[] = { v6 ? "ip6tables" : "iptables", "-I", "INPUT", "1", "-j", "POMELO_BANLIST", NULL }; if (sh(ins, err, en)) return -1; }
		char *a[] = { v6 ? "ip6tables" : "iptables", "-A", "POMELO_BANLIST", "-s", norm, "-j", "DROP", NULL };
		return sh(a, err, en);
	}
	if (ipset_create_all(err, en)) return -1;
	char ts[24]; snprintf(ts, sizeof ts, "%ld", secs);
	char *av[16]; int k = 0;
	av[k++] = "ipset"; av[k++] = "add"; av[k++] = "-exist"; av[k++] = v6 ? "pomelo_ban6" : "pomelo_ban4"; av[k++] = norm;
	if (secs > 0) { av[k++] = "timeout"; av[k++] = ts; }
	av[k] = NULL;
	int r = sh(av, err, en);
	if (!r) { meta_set(norm, reason && *reason ? reason : "manual"); fw_history_add("ban", norm); }
	return r;
}
int fw_ops_unban(const char *ip, char *err, size_t en)
{
	char norm[100];
	if (fw_valid_target_ip(ip, norm, sizeof norm)) { snprintf(err, en, "%s", _("IP 格式不對")); return -1; }
	int v6 = strchr(norm, ':') != NULL;
	int r = 0;
	if (have_ipset()) {
		static const char *const a4[] = { "pomelo_ban4", "pomelo_scan4", "pomelo_strike1_4", "pomelo_strike2_4" }, *const a6[] = { "pomelo_ban6", "pomelo_scan6", "pomelo_strike1_6", "pomelo_strike2_6" };
		for (int i = 0; i < 4; i++) { char *av[] = { "ipset", "del", "-exist", (char *)(v6 ? a6[i] : a4[i]), norm, NULL }; sh(av, NULL, 0); }
	}
	char *d[] = { v6 ? "ip6tables" : "iptables", "-D", "POMELO_BANLIST", "-s", norm, "-j", "DROP", NULL };
	sh(d, NULL, 0);
	if (!r) { meta_del(norm); fw_history_add("unban", norm); }
	(void)err; (void)en;
	return r;
}
int fw_ops_allow(const char *ip, int add, char *err, size_t en)
{
	char norm[100];
	if (fw_valid_target_ip(ip, norm, sizeof norm)) { snprintf(err, en, "%s", _("IP 格式不對")); return -1; }
	if (!have_ipset()) { snprintf(err, en, "%s", _("需要 ipset")); return -1; }
	if (ipset_create_all(err, en)) return -1;
	int v6 = strchr(norm, ':') != NULL;
	char *av[] = { "ipset", add ? "add" : "del", "-exist", v6 ? "pomelo_allow6" : "pomelo_allow4", norm, NULL };
	return sh(av, err, en);
}
int fw_ops_bans_json(Sb *o)
{
	static const struct { const char *set; const char *kind; } sets[] = { { "pomelo_ban4", "ban" }, { "pomelo_ban6", "ban" }, { "pomelo_scan4", "scan" }, { "pomelo_scan6", "scan" }, { "pomelo_allow4", "allow" }, { "pomelo_allow6", "allow" } };
	sb_add(o, "[");
	int first = 1;
	if (have_ipset()) for (size_t i = 0; i < LEN_(sets); i++) {
		char *av[] = { "ipset", "list", (char *)sets[i].set, NULL };
		char *t = NULL;
		if (fw_run(av, NULL, &t, 8 << 20, 20) != 0 || !t) { free(t); continue; }
		char *m = strstr(t, "Members:");
		if (m) {
			m += 8;
			int cnt = 0;
			for (char *sp, *line = strtok_r(m, "\n", &sp); line && cnt < 20000; line = strtok_r(NULL, "\n", &sp), cnt++) {
				char ip[64] = "", rs[80] = ""; long left = -1;
				if (sscanf(line, "%63s", ip) != 1 || fw_valid_target_ip(ip, ip, sizeof ip) == -1) continue;
				char *tm = strstr(line, " timeout "); if (tm) left = atol(tm + 9); if (left == 0) left = -1;
				long when = 0; if (!meta_get(ip, rs, sizeof rs, &when) && !strcmp(sets[i].kind, "scan")) fw_cpy(rs, sizeof rs, "scan");
				if (!first) sb_add(o, ",");
				first = 0;
				sb_add(o, "{\"ip\":"); sb_json_str(o, ip);
				sb_printf(o, ",\"kind\":\"%s\",\"left\":%ld,\"since\":%ld,\"reason\":", sets[i].kind, left, when); sb_json_str(o, rs);
				sb_add(o, "}");
			}
		}
		free(t);
	}
	sb_add(o, "]");
	return 0;
}

/* ------------------------------------------------------------ 安全網 */
int fw_pending_info(long *deadline, char *backup, size_t n)
{
	char p[300]; vpath(p, sizeof p, "pending");
	char *t = fw_slurp(p, 512, NULL);
	if (!t) return -1;
	char b[64]; long d;
	int ok = sscanf(t, "%63s %ld", b, &d) == 2;
	free(t);
	if (!ok) return -1;
	if (deadline) *deadline = d;
	if (backup) fw_cpy(backup, n, b);
	return 0;
}
int fw_pending_confirm(void)
{
	char p[300]; vpath(p, sizeof p, "pending");
	int had = access(p, F_OK) == 0;
	unlink(p);
	char *a[] = { "systemctl", "stop", "pomelo-firewall-revert.timer", NULL };
	if (access("/run/systemd/system", F_OK) == 0) sh(a, NULL, 0);
	if (had) fw_history_add("confirm", "");
	return had ? 0 : 1;
}
int fw_pending_revert(int force)
{
	char p[300], b[64]; long d;
	if (fw_pending_info(&d, b, sizeof b)) return 1;
	if (!force && time(NULL) < d) return 2;
	vpath(p, sizeof p, "pending");
	unlink(p);
	int r = fw_restore_backup(b);
	fw_history_add(r == 0 ? "auto-revert" : "auto-revert-failed", b);
	char ev[300]; vpath(ev, sizeof ev, "event-revert");
	char msg[80]; snprintf(msg, sizeof msg, "%ld %s\n", (long)time(NULL), b);
	fw_atomic_write(ev, msg, strlen(msg), 0644);
	return r;
}
int fw_pending_start(const char *backup, int secs, const char *helper_path, char *err, size_t en)
{
	char p[300]; vpath(p, sizeof p, "pending");
	char buf[120]; snprintf(buf, sizeof buf, "%s %ld\n", backup, (long)time(NULL) + secs);
	fw_mkdir_p(fw_var_dir(), 0755);
	if (fw_atomic_write(p, buf, strlen(buf), 0644)) { snprintf(err, en, "%s", _("無法建立待確認標記")); return -1; }
	if (access("/run/systemd/system", F_OK) == 0) {
		char on[24]; snprintf(on, sizeof on, "--on-active=%ds", secs);
		char *a[] = { "systemd-run", "--quiet", "--collect", "--unit=pomelo-firewall-revert", on, (char *)helper_path, "revert-pending", NULL };
		char *a0[] = { "systemctl", "stop", "pomelo-firewall-revert.timer", NULL };
		sh(a0, NULL, 0);
		if (sh(a, NULL, 0) == 0) return 0;
	}
	/* 沒有 systemd（或失敗）：脫離的子行程，GUI 當掉、連線中斷也會還原 */
	pid_t pid = fork();
	if (pid < 0) { snprintf(err, en, "%s", _("無法啟動還原計時器")); return -1; }
	if (pid == 0) {
		setsid();
		pid_t p2 = fork();
		if (p2 != 0) _exit(0);
		for (int fd = 0; fd < 1024; fd++) close(fd);
		if (open("/dev/null", O_RDWR) >= 0) { if (dup(0) < 0) {} if (dup(0) < 0) {} }
		for (;;) {
			long d; if (fw_pending_info(&d, NULL, 0)) _exit(0);      /* 已確認或已還原 */
			time_t now = time(NULL);
			if (now >= d) { fw_pending_revert(0); _exit(0); }
			sleep(d - now > 1 ? 1 : 1);
		}
	}
	int st; waitpid(pid, &st, 0);
	return 0;
}
