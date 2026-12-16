/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test-harden.c — 安全強化引擎的單元測試（不需要顯示器與 libpomelo）：make -C pomelo-doctor test-hard
 * 全部在假根目錄（POMELO_DOCTOR_ROOT）裡：偽 /etc、偽 /proc/sys、偽 sshd_config、偽 ufw／firewalld／systemctl／sysctl／sshd（hardening/test/fakes/ 的假指令，
 * 只記錄被呼叫的參數）。沒有任何一個測試會碰真的 /etc、sysctl、sshd、防火牆或 systemd。
 * 涵蓋：偵測狀態、套用、備份、還原、重複套用冪等、使用者改過的檔案不被蓋掉、沒有該服務標不適用、有 SSH 連線時的警告、驗證失敗自動還原、管理員參數白名單。 */
#ifndef DR_CORE_TEST
#define DR_CORE_TEST
#endif
#include <locale.h>
#include "../../doctor.h"
#include <dirent.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/wait.h>

static int nfail, npass;
#define CHECK(c) do { if (c) npass++; else { nfail++; printf("  失敗：%s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define SECTION(s) printf("== %s\n", s)

int dr_sec_cve_merge(DrFindings *f) { (void)f; return 0; }

static char T[600], R[700], LOG[760], HERE[600];

static void sh(const char *fmt, ...)
{
	char c[3000];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(c, sizeof c, fmt, ap);
	va_end(ap);
	if (system(c)) {}
}
static char *slurp(const char *rel)
{
	char p[900];
	snprintf(p, sizeof p, "%s%s", R, rel);
	return dr_slurp(p, NULL);
}
static int has(const char *rel) { char p[900]; struct stat st; snprintf(p, sizeof p, "%s%s", R, rel); return lstat(p, &st) == 0; }
static int contains(const char *rel, const char *needle) { char *t = slurp(rel); int r = t && strstr(t, needle); free(t); return r; }
static int logged(const char *needle) { char *t = dr_slurp(LOG, NULL); int r = t && strstr(t, needle); free(t); return r; }
static int logcount(const char *needle)
{
	char *t = dr_slurp(LOG, NULL);
	int n = 0;
	for (char *p = t; p && (p = strstr(p, needle)); p += strlen(needle)) n++;
	free(t);
	return n;
}
static unsigned modeof(const char *rel) { char p[900]; struct stat st; snprintf(p, sizeof p, "%s%s", R, rel); return stat(p, &st) ? 0 : (unsigned)(st.st_mode & 07777); }

/* 建一個假系統。flavor：apt（Ubuntu）、dnf5（Fedora）、dnf4（Rocky） */
static void mk_tree(const char *name, const char *flavor)
{
	snprintf(T, sizeof T, "%s/%s", getenv("TESTTMP") ? getenv("TESTTMP") : "/tmp", name);
	snprintf(R, sizeof R, "%s/root", T);
	snprintf(LOG, sizeof LOG, "%s/cmd.log", T);
	sh("rm -rf '%s'; mkdir -p '%s/etc/sysctl.d' '%s/etc/ssh/sshd_config.d' '%s/usr/sbin' '%s/usr/bin' '%s/home/u/.ssh' '%s/proc/net' '%s/sys/class/net' '%s/var/lib' "
	   "'%s/usr/lib/systemd/system' '%s/etc/systemd/system/multi-user.target.wants' '%s/state' '%s/hist'", T, R, R, R, R, R, R, R, R, R, R, T, T);
	sh("cd '%s'; chmod 755 etc usr usr/bin usr/sbin; chmod 755 home/u; chmod 700 home/u/.ssh; : > '%s'", R, LOG);
	/* 假的 /proc/sys：核心目前的值（跟範本不一樣，才分得出有沒有套用） */
	sh("cd '%s/proc'; mkdir -p sys/net/ipv4/conf/all sys/net/ipv4/conf/default sys/net/ipv6/conf/all sys/kernel sys/fs; "
	   "echo 0 > sys/net/ipv4/tcp_syncookies; echo 1 > sys/net/ipv4/conf/all/accept_redirects; echo 1 > sys/net/ipv4/conf/default/accept_redirects; "
	   "echo 1 > sys/net/ipv4/conf/all/send_redirects; echo 0 > sys/kernel/kptr_restrict; echo 2 > sys/fs/suid_dumpable; echo 1 > sys/net/ipv6/conf/all/accept_redirects", R);
	sh("printf 'root:x:0:0:root:/root:/bin/bash\\nu:x:1000:1000:u:/home/u:/bin/bash\\nnobody:x:65534:65534::/nonexistent:/usr/sbin/nologin\\n' > '%s/etc/passwd'", R);
	sh("printf 'Include /etc/ssh/sshd_config.d/*.conf\\nPermitRootLogin yes\\n' > '%s/etc/ssh/sshd_config'; touch '%s/usr/sbin/sshd'", R, R);
	sh("cp -r '%s/fakes-harden' '%s/fakes'", HERE, T);
	setenv("POMELO_DOCTOR_ROOT", R, 1);
	setenv("POMELO_DOCTOR_HARDEN_TEST", "1", 1);
	setenv("POMELO_DOCTOR_HARDEN_BIN", "", 1);
	{ char b[700]; snprintf(b, sizeof b, "%s/fakes", T); setenv("POMELO_DOCTOR_HARDEN_BIN", b, 1); }
	{ char b[700]; snprintf(b, sizeof b, "%s/..", HERE); setenv("POMELO_DOCTOR_HARDEN_SHARE", b, 1); }
	{ char b[700]; snprintf(b, sizeof b, "%s/home/u", R); setenv("HOME", b, 1); }
	{ char b[700]; snprintf(b, sizeof b, "%s/hist", T); setenv("POMELO_DOCTOR_DIR", b, 1); }
	setenv("FAKE_ROOT", R, 1);
	{ char b[700]; snprintf(b, sizeof b, "%s/state", T); setenv("FAKE_STATE", b, 1); }
	setenv("FAKE_LOG", LOG, 1);
	unsetenv("POMELO_DOCTOR_HARDEN_UID");
	if (!strcmp(flavor, "apt")) sh("touch '%s/usr/bin/apt-get'", R);
	else if (!strcmp(flavor, "dnf5")) sh("touch '%s/usr/bin/dnf5' '%s/usr/bin/dnf'", R, R);
	else sh("touch '%s/usr/bin/dnf'", R);
}

static DrHard dd[DR_HARD_MAX];
static int nd;
static DrHard *item(const char *id)
{
	nd = dr_hard_detect(dd, DR_HARD_MAX);
	for (int i = 0; i < nd; i++) if (!strcmp(dd[i].id, id)) return &dd[i];
	static DrHard none;
	memset(&none, 0, sizeof none);
	none.status = -1;
	return &none;
}

static char *run_apply(int level, const char *ids, int risk)
{
	char *buf = NULL;
	size_t bl = 0;
	FILE *m = open_memstream(&buf, &bl);
	const char *v[DR_HARD_MAX];
	int n = 0;
	char *copy = ids ? strdup(ids) : NULL;
	if (copy) for (char *t = strtok(copy, ","); t; t = strtok(NULL, ",")) v[n++] = t;
	dr_hard_apply(level, copy ? v : NULL, n, risk, (int)getuid(), m);
	fclose(m);
	free(copy);
	return buf ? buf : strdup("");
}
static char *run_restore(const char *id)
{
	char *buf = NULL;
	size_t bl = 0;
	FILE *m = open_memstream(&buf, &bl);
	dr_hard_restore(id, m);
	fclose(m);
	return buf ? buf : strdup("");
}
static int outhas(const char *out, const char *id, const char *st)
{
	char pat[200];
	snprintf(pat, sizeof pat, "ITEM\t%s\t%s\t", id, st);
	return strstr(out, pat) != NULL;
}

/* ------------------------------------------------------------------ */

static void t_detect(void)
{
	SECTION("偵測：全新的 Ubuntu 式系統");
	mk_tree("hd-detect", "apt");
	sh("chmod 777 '%s/etc/ssh'; chmod 755 '%s/home/u'; chmod 755 '%s/home/u/.ssh'; printf 'k' > '%s/home/u/.ssh/id_ed25519'; chmod 644 '%s/home/u/.ssh/id_ed25519'", R, R, R, R, R);
	DrHard *d = item("net-sysctl");
	CHECK(nd == 9);
	CHECK(d->status == HD_OFF && d->can_apply && d->level == 1 && !d->preset);
	CHECK(strstr(d->what, "90-pomelo-hardening.conf") != NULL);
	CHECK(item("auto-updates")->status == HD_OFF && item("auto-updates")->can_apply);
	CHECK(strstr(item("auto-updates")->what, "unattended-upgrades") != NULL);
	CHECK(item("ssh-root")->status == HD_OFF && item("ssh-root")->can_apply);
	CHECK(item("perm-world")->status == HD_OFF);   /* /etc/ssh 被設成 777 */
	CHECK(strstr(item("perm-world")->note, "/etc/ssh") != NULL);
	CHECK(item("perm-ssh")->status == HD_OFF);
	CHECK(item("perm-home")->status == HD_OFF && strstr(item("perm-home")->note, "755") != NULL);
	CHECK(item("svc-cups-browsed")->status == HD_NA);   /* 沒有這個服務 */
	CHECK(item("sysctl-extra")->status == HD_OFF);
	CHECK(item("firewall-inbound")->status == HD_OFF && item("firewall-inbound")->can_apply);   /* apt 系統：可以先安裝 ufw */
	CHECK(item("firewall-inbound")->level == 2 && item("sysctl-extra")->level == 2);
	for (int i = 0; i < nd; i++) CHECK(dd[i].why[0] && dd[i].side[0] && dd[i].title[0] && dd[i].what[0] && dd[i].note[0]);
	CHECK(!strcmp(dr_hard_status_name(HD_NA), "不適用") && !strcmp(dr_hard_status_name(HD_ON), "已套用") && !strcmp(dr_hard_status_name(HD_OFF), "未套用"));
	CHECK(!dr_hard_valid_id("../etc/passwd") && dr_hard_valid_id("ssh-root") && !dr_hard_valid_id(""));

	SECTION("偵測：第一層的檔案放好了＝套件預設已套用；範本值已經符合也算已套用");
	sh("cp '%s/../90-pomelo-hardening.conf' '%s/etc/sysctl.d/90-pomelo-hardening.conf'", HERE, R);
	d = item("net-sysctl");
	CHECK(d->status == HD_ON && d->preset && !d->can_apply);
	sh("rm '%s/etc/sysctl.d/90-pomelo-hardening.conf'", R);
	sh("cd '%s/proc/sys'; echo 1 > net/ipv4/tcp_syncookies; echo 0 > net/ipv4/conf/all/accept_redirects; echo 0 > net/ipv4/conf/default/accept_redirects; echo 0 > net/ipv4/conf/all/send_redirects; echo 1 > kernel/kptr_restrict; echo 0 > fs/suid_dumpable; echo 0 > net/ipv6/conf/all/accept_redirects", R);
	/* 還有一些參數這個假核心沒有（被略過），其餘都符合 → 其實是「本來就符合」；但 secure_redirects 等不存在於假 /proc，所以只比存在的 */
	d = item("net-sysctl");
	CHECK(d->status == HD_ON && strstr(d->note, "本來就符合") != NULL);

	SECTION("偵測：不適用與警告");
	mk_tree("hd-na", "apt");
	sh("rm '%s/usr/sbin/sshd'", R);
	CHECK(item("ssh-root")->status == HD_NA && strstr(item("ssh-root")->note, "沒有安裝 SSH") != NULL);
	sh("touch '%s/usr/sbin/sshd'; printf 'PermitRootLogin yes\\n' > '%s/etc/ssh/sshd_config'", R, R);
	CHECK(item("ssh-root")->status == HD_NA && strstr(item("ssh-root")->note, "Include") != NULL);   /* 沒有 Include：不改原檔 */
	sh("printf 'Include /etc/ssh/sshd_config.d/*.conf\\n' > '%s/etc/ssh/sshd_config'; printf 'root:x:0:0:root:/root:/bin/bash\\n' > '%s/etc/passwd'", R, R);
	CHECK(item("ssh-root")->status == HD_NA && strstr(item("ssh-root")->note, "鎖在外面") != NULL);   /* 只有 root 能登入：不處理 */
	sh("printf 'root:x:0:0:root:/root:/bin/bash\\nu:x:1000:1000:u:/home/u:/bin/bash\\n' > '%s/etc/passwd'", R);
	CHECK(item("ssh-root")->status == HD_OFF);
	sh("printf 'PermitRootLogin no\\n' > '%s/etc/ssh/sshd_config.d/10-mine.conf'", R);
	CHECK(item("ssh-root")->status == HD_ON && strstr(item("ssh-root")->note, "本來就") != NULL);
	sh("rm '%s/etc/ssh/sshd_config.d/10-mine.conf'", R);
	sh("printf '#!/bin/sh\\necho \"root     pts/0   2026-12-14 10:00 (203.0.113.9)\"\\n' > '%s/fakes/who'; chmod +x '%s/fakes/who'", T, T);
	d = item("ssh-root");
	CHECK(d->status == HD_WARN && d->can_apply);   /* root 正從 SSH 連著：要明確再確認 */
	sh("rm '%s/proc/sys' -rf; rm '%s/home/u/.ssh' -rf", R, R);
	CHECK(item("perm-ssh")->status == HD_NA);
	CHECK(item("sysctl-extra")->status == HD_OFF);
	mk_tree("hd-nosys", "apt");
	sh("rm -rf '%s/proc/sys' '%s/usr/bin/apt-get'", R, R);
	CHECK(item("auto-updates")->status == HD_NA);
	CHECK(item("firewall-inbound")->status == HD_NA);

	SECTION("偵測：cups-browsed 與防火牆");
	mk_tree("hd-svc", "apt");
	sh("touch '%s/usr/lib/systemd/system/cups-browsed.service'; ln -s /x '%s/etc/systemd/system/multi-user.target.wants/cups-browsed.service'; touch '%s/state/active-cups-browsed.service'", R, R, T);
	CHECK(item("svc-cups-browsed")->status == HD_OFF);
	sh("mkdir -p '%s/etc/cups'; printf '<Printer a>\\nDeviceURI ipp://192.168.1.5/ipp/print\\n</Printer>\\n' > '%s/etc/cups/printers.conf'", R, R);
	CHECK(item("svc-cups-browsed")->status == HD_NA && strstr(item("svc-cups-browsed")->note, "網路印表機") != NULL);   /* 有在用就不列 */
	sh("rm '%s/etc/cups/printers.conf' '%s/etc/systemd/system/multi-user.target.wants/cups-browsed.service' '%s/state/active-cups-browsed.service'", R, R, T);
	CHECK(item("svc-cups-browsed")->status == HD_ON);   /* 本來就沒啟用 */
	mk_tree("hd-fw", "apt");
	sh("mkdir -p '%s/etc/ufw' '%s/etc/default'; printf 'ENABLED=yes\\n' > '%s/etc/ufw/ufw.conf'; printf 'DEFAULT_INPUT_POLICY=\"DROP\"\\n' > '%s/etc/default/ufw'", R, R, R, R);
	CHECK(item("firewall-inbound")->status == HD_ON);
	sh("printf 'DEFAULT_INPUT_POLICY=\"ACCEPT\"\\n' > '%s/etc/default/ufw'", R);
	CHECK(item("firewall-inbound")->status == HD_OFF);
	sh("rm -rf '%s/etc/ufw'; touch '%s/run.pid'; mkdir -p '%s/run' '%s/etc/firewalld'; echo 1 > '%s/run/firewalld.pid'; printf 'DefaultZone=public\\n' > '%s/etc/firewalld/firewalld.conf'", R, R, R, R, R, R);
	CHECK(item("firewall-inbound")->status == HD_ON);
	sh("printf 'DefaultZone=trusted\\n' > '%s/etc/firewalld/firewalld.conf'", R);
	CHECK(item("firewall-inbound")->status == HD_OFF);
	sh("rm -rf '%s/run' '%s/etc/firewalld'; mkdir -p '%s/sys/class/net/docker0'", R, R, R);
	d = item("firewall-inbound");
	CHECK(d->status == HD_WARN && strstr(d->note, "docker0") != NULL);   /* 有 Docker 的網路介面：預設不勾選 */
}

static void t_sysctl(void)
{
	SECTION("套用與還原：第一層 sysctl（備份、冪等、還原原值）");
	mk_tree("hd-sysctl", "apt");
	char *o = run_apply(0, "net-sysctl", 0);
	CHECK(outhas(o, "net-sysctl", "ok"));
	CHECK(strstr(o, "DONE\tapply\t1\t0\t0") != NULL);
	free(o);
	CHECK(has("/etc/sysctl.d/90-pomelo-hardening.conf"));
	CHECK(contains("/etc/sysctl.d/90-pomelo-hardening.conf", "# pomelo-hardening: net-sysctl sha="));
	CHECK(contains("/etc/sysctl.d/90-pomelo-hardening.conf", "net.ipv4.tcp_syncookies = 1"));
	CHECK(modeof("/etc/sysctl.d/90-pomelo-hardening.conf") == 0644);
	CHECK(logged("sysctl -p "));
	CHECK(item("net-sysctl")->status == HD_ON && item("net-sysctl")->restorable);
	CHECK(has("/var/lib/pomelo-doctor/hardening/index"));
	{ char *m = NULL; DIR *dr; char bp[900]; snprintf(bp, sizeof bp, "%s/var/lib/pomelo-doctor/hardening/backup", R); dr = opendir(bp); int found = 0; struct dirent *e; while (dr && (e = readdir(dr))) if (strstr(e->d_name, "net-sysctl")) { found = 1; char mp[1200]; snprintf(mp, sizeof mp, "%s/%s/manifest", bp, e->d_name); m = dr_slurp(mp, NULL); } if (dr) closedir(dr); CHECK(found); CHECK(m && strstr(m, "K\tnet.ipv4.tcp_syncookies\t0\t") && strstr(m, "F\t/etc/sysctl.d/90-pomelo-hardening.conf\tabsent")); free(m); }
	int before = logcount("sysctl -p ");
	o = run_apply(0, "net-sysctl", 0);   /* 重複套用：冪等，什麼都不做 */
	CHECK(outhas(o, "net-sysctl", "skip") && strstr(o, "DONE\tapply\t0\t1\t0") != NULL);
	free(o);
	CHECK(logcount("sysctl -p ") == before);
	o = run_restore("net-sysctl");
	CHECK(outhas(o, "net-sysctl", "ok") && strstr(o, "DONE\trestore\t1\t0") != NULL);
	free(o);
	CHECK(!has("/etc/sysctl.d/90-pomelo-hardening.conf"));
	CHECK(logged("sysctl -w net.ipv4.tcp_syncookies=0") && logged("sysctl -w fs.suid_dumpable=2"));   /* 立刻改回原值，不用等重新開機 */
	CHECK(item("net-sysctl")->status == HD_OFF && !item("net-sysctl")->restorable);

	SECTION("使用者改過的檔案不被蓋掉");
	sh("printf '# 我自己的設定\\nnet.ipv4.tcp_syncookies = 0\\n' > '%s/etc/sysctl.d/90-pomelo-hardening.conf'", R);
	CHECK(item("net-sysctl")->status == HD_KEEP && !item("net-sysctl")->can_apply);
	o = run_apply(1, NULL, 0);
	CHECK(outhas(o, "net-sysctl", "skip"));
	free(o);
	CHECK(contains("/etc/sysctl.d/90-pomelo-hardening.conf", "我自己的設定") && !contains("/etc/sysctl.d/90-pomelo-hardening.conf", "pomelo-hardening: net"));
	sh("rm '%s/etc/sysctl.d/90-pomelo-hardening.conf'", R);
	o = run_apply(0, "sysctl-extra", 0);
	free(o);
	CHECK(has("/etc/sysctl.d/91-pomelo-hardening-extra.conf"));
	sh("printf '\\nnet.core.somaxconn = 4096\\n' >> '%s/etc/sysctl.d/91-pomelo-hardening-extra.conf'", R);   /* 套用之後使用者自己加了一行 */
	CHECK(item("sysctl-extra")->status == HD_ON && strstr(item("sysctl-extra")->note, "你改過") != NULL);
	o = run_restore(NULL);
	CHECK(strstr(o, "被你改過") != NULL);   /* 還原時發現被改過：不刪、說明 */
	free(o);
	CHECK(has("/etc/sysctl.d/91-pomelo-hardening-extra.conf") && contains("/etc/sysctl.d/91-pomelo-hardening-extra.conf", "somaxconn"));
}

static void t_ssh(void)
{
	SECTION("SSH root 登入：drop-in、sshd -t 驗證、重新載入、驗證失敗自動拿掉");
	mk_tree("hd-ssh", "apt");
	char *o = run_apply(0, "ssh-root", 0);
	CHECK(outhas(o, "ssh-root", "ok"));
	free(o);
	CHECK(contains("/etc/ssh/sshd_config.d/00-pomelo-hardening.conf", "PermitRootLogin no"));
	CHECK(logged("sshd -t") && logged("systemctl reload ssh"));
	CHECK(contains("/etc/ssh/sshd_config", "PermitRootLogin yes"));   /* 原檔沒動 */
	CHECK(item("ssh-root")->status == HD_ON);
	o = run_restore("ssh-root");
	free(o);
	CHECK(!has("/etc/ssh/sshd_config.d/00-pomelo-hardening.conf") && logcount("systemctl reload ssh") == 2);
	CHECK(item("ssh-root")->status == HD_OFF);
	sh("touch '%s/state/sshd_fail'", T);
	o = run_apply(0, "ssh-root", 0);
	CHECK(outhas(o, "ssh-root", "fail") && strstr(o, "sshd -t") != NULL);
	free(o);
	CHECK(!has("/etc/ssh/sshd_config.d/00-pomelo-hardening.conf"));   /* 驗證沒過：不留下會讓 sshd 起不來的檔案 */
	CHECK(!item("ssh-root")->restorable);

	SECTION("SSH 警告：root 正在用 SSH 連線，要明確確認才做");
	mk_tree("hd-ssh2", "apt");
	sh("printf '#!/bin/sh\\necho \"root     pts/0   2026-12-14 10:00 (203.0.113.9)\"\\n' > '%s/fakes/who'; chmod +x '%s/fakes/who'", T, T);
	o = run_apply(0, "ssh-root", 0);
	CHECK(outhas(o, "ssh-root", "skip") && strstr(o, "有警告") != NULL);
	free(o);
	CHECK(!has("/etc/ssh/sshd_config.d/00-pomelo-hardening.conf"));
	o = run_apply(0, "ssh-root", 1);
	CHECK(outhas(o, "ssh-root", "ok"));
	free(o);
	CHECK(has("/etc/ssh/sshd_config.d/00-pomelo-hardening.conf"));
}

static void t_perm(void)
{
	SECTION("權限：~/.ssh、重要位置、家目錄（備份舊權限、還原、套用後被改過不動）");
	mk_tree("hd-perm", "apt");
	sh("chmod 755 '%s/home/u/.ssh'; chmod 777 '%s/etc/ssh'; chmod 644 '%s/etc/passwd'; printf k > '%s/home/u/.ssh/id_rsa'; chmod 644 '%s/home/u/.ssh/id_rsa'; printf p > '%s/home/u/.ssh/id_rsa.pub'; chmod 644 '%s/home/u/.ssh/id_rsa.pub'; printf a > '%s/home/u/.ssh/authorized_keys'; chmod 664 '%s/home/u/.ssh/authorized_keys'", R, R, R, R, R, R, R, R, R);
	char *o = run_apply(0, "perm-world,perm-ssh,perm-home", 0);
	CHECK(outhas(o, "perm-world", "ok") && outhas(o, "perm-ssh", "ok") && outhas(o, "perm-home", "ok"));
	free(o);
	CHECK(modeof("/etc/ssh") == 0775 && modeof("/home/u/.ssh") == 0700 && modeof("/home/u/.ssh/id_rsa") == 0600 && modeof("/home/u/.ssh/authorized_keys") == 0600);
	CHECK(modeof("/home/u/.ssh/id_rsa.pub") == 0644);   /* 公鑰本來就可以公開，不動 */
	CHECK(modeof("/home/u") == 0750);
	CHECK(item("perm-world")->status == HD_ON && item("perm-ssh")->status == HD_ON && item("perm-home")->status == HD_ON);
	sh("ln -s /etc/passwd '%s/home/u/.ssh/id_ed25519'", R);   /* 符號連結不跟著改（避免被拿去改別的檔案權限） */
	o = run_restore("perm-world");
	free(o);
	CHECK(modeof("/etc/ssh") == 0777);
	sh("chmod 700 '%s/home/u/.ssh/id_rsa'", R);   /* 套用之後使用者自己改成 700 */
	o = run_restore("perm-ssh");
	CHECK(strstr(o, "你改過") != NULL);
	free(o);
	CHECK(modeof("/home/u/.ssh/id_rsa") == 0700 && modeof("/home/u/.ssh") == 0755 && modeof("/home/u/.ssh/authorized_keys") == 0664);
	o = run_restore("perm-home");
	free(o);
	CHECK(modeof("/home/u") == 0755);
	o = run_apply(0, "perm-ssh", 0);
	free(o);
	o = run_apply(0, "perm-ssh", 0);   /* 冪等 */
	CHECK(outhas(o, "perm-ssh", "skip"));
	free(o);
}

static void t_updates(void)
{
	SECTION("自動安裝安全性更新：apt、dnf5（Fedora）、dnf4（Rocky）");
	mk_tree("hd-up-apt", "apt");
	char *o = run_apply(0, "auto-updates", 0);
	CHECK(outhas(o, "auto-updates", "ok"));
	free(o);
	CHECK(logged("apt-get install -y --no-install-recommends unattended-upgrades"));   /* 沒裝就裝，而且不裝建議套件 */
	CHECK(contains("/etc/apt/apt.conf.d/52pomelo-auto-security", "Unattended-Upgrade \"1\""));
	CHECK(logged("systemctl enable --now apt-daily-upgrade.timer"));
	CHECK(item("auto-updates")->status == HD_ON);
	o = run_restore("auto-updates");
	free(o);
	CHECK(!has("/etc/apt/apt.conf.d/52pomelo-auto-security") && logged("systemctl disable --now apt-daily-upgrade.timer"));
	/* 系統本來就開著 */
	sh("mkdir -p '%s/etc/apt/apt.conf.d'; printf 'APT::Periodic::Unattended-Upgrade \"1\";\\n' > '%s/etc/apt/apt.conf.d/20auto-upgrades'", R, R);
	CHECK(item("auto-updates")->status == HD_ON && strstr(item("auto-updates")->note, "本來就") != NULL);
	/* 已經有 unattended-upgrade 就不再安裝 */
	mk_tree("hd-up-apt2", "apt");
	sh("touch '%s/usr/bin/unattended-upgrade'", R);
	o = run_apply(0, "auto-updates", 0);
	free(o);
	CHECK(!logged("apt-get install"));

	mk_tree("hd-up-dnf5", "dnf5");
	o = run_apply(0, "auto-updates", 0);
	CHECK(outhas(o, "auto-updates", "ok"));
	free(o);
	CHECK(logged("dnf install -y --setopt=install_weak_deps=False dnf5-plugin-automatic"));
	CHECK(contains("/etc/dnf/automatic.conf.d/90-pomelo-security.conf", "upgrade_type = security"));
	CHECK(logged("systemctl enable --now dnf5-automatic.timer"));
	CHECK(!has("/etc/dnf/automatic.conf"));   /* 不改系統原本的 automatic.conf */

	mk_tree("hd-up-dnf4", "dnf4");
	o = run_apply(0, "auto-updates", 0);
	CHECK(outhas(o, "auto-updates", "ok"));
	free(o);
	CHECK(logged("dnf-automatic") && contains("/etc/dnf/pomelo-automatic.conf", "upgrade_type = security"));
	CHECK(contains("/etc/systemd/system/dnf-automatic-install.service.d/90-pomelo-security.conf", "/etc/dnf/pomelo-automatic.conf"));
	CHECK(logged("systemctl daemon-reload") && logged("systemctl enable --now dnf-automatic-install.timer"));
	o = run_restore(NULL);
	free(o);
	CHECK(!has("/etc/dnf/pomelo-automatic.conf") && !has("/etc/systemd/system/dnf-automatic-install.service.d/90-pomelo-security.conf") && logcount("systemctl daemon-reload") == 2);
}

static void t_services(void)
{
	SECTION("停用用不到的網路服務：cups-browsed");
	mk_tree("hd-cups", "apt");
	sh("touch '%s/usr/lib/systemd/system/cups-browsed.service'; ln -s /x '%s/etc/systemd/system/multi-user.target.wants/cups-browsed.service'; touch '%s/state/active-cups-browsed.service'", R, R, T);
	char *o = run_apply(0, "svc-cups-browsed", 0);
	CHECK(outhas(o, "svc-cups-browsed", "ok"));
	free(o);
	CHECK(logged("systemctl disable --now cups-browsed.service"));
	CHECK(item("svc-cups-browsed")->status == HD_ON && item("svc-cups-browsed")->restorable);
	o = run_restore("svc-cups-browsed");
	free(o);
	CHECK(logged("systemctl enable cups-browsed.service") && logged("systemctl start cups-browsed.service"));   /* 原本是啟用且執行中，還原回去 */
	CHECK(logcount("avahi") == 0);   /* 不碰 avahi */
	mk_tree("hd-cups2", "apt");
	sh("touch '%s/usr/lib/systemd/system/cups-browsed.service'; ln -s /x '%s/etc/systemd/system/multi-user.target.wants/cups-browsed.service'; mkdir -p '%s/etc/cups'; printf 'DeviceURI dnssd://x\\n' > '%s/etc/cups/printers.conf'", R, R, R, R);
	o = run_apply(0, "svc-cups-browsed", 0);
	CHECK(outhas(o, "svc-cups-browsed", "skip") && !logged("disable"));   /* 有網路印表機：不硬關 */
	free(o);
}

static void t_firewall(void)
{
	SECTION("防火牆：ufw（預設擋進來、保留 SSH）、firewalld、備份還原");
	mk_tree("hd-ufw", "apt");
	sh("touch '%s/usr/sbin/ufw'; mkdir -p '%s/etc/ufw' '%s/etc/default'; printf 'ENABLED=no\\n' > '%s/etc/ufw/ufw.conf'; printf 'DEFAULT_INPUT_POLICY=\"ACCEPT\"\\n' > '%s/etc/default/ufw'; printf 'old-rules\\n' > '%s/etc/ufw/user.rules'", R, R, R, R, R, R);
	CHECK(item("firewall-inbound")->status == HD_OFF);
	char *o = run_apply(0, "firewall-inbound", 0);
	CHECK(outhas(o, "firewall-inbound", "ok"));
	free(o);
	CHECK(logged("ufw default deny incoming") && logged("ufw default allow outgoing") && logged("ufw --force enable"));
	CHECK(contains("/etc/ufw/ufw.conf", "ENABLED=yes") && contains("/etc/default/ufw", "DROP"));
	CHECK(item("firewall-inbound")->status == HD_ON);
	/* sshd 在跑、沒有連線：放行 SSH 的埠，不把自己鎖在外面 */
	CHECK(!logged("ufw allow 22/tcp"));   /* 假系統裡 sshd 沒在跑 */
	o = run_restore("firewall-inbound");
	CHECK(outhas(o, "firewall-inbound", "ok"));
	free(o);
	CHECK(contains("/etc/ufw/ufw.conf", "ENABLED=no") && contains("/etc/default/ufw", "ACCEPT") && contains("/etc/ufw/user.rules", "old-rules") && logged("ufw disable"));

	mk_tree("hd-ufw2", "apt");
	sh("touch '%s/usr/sbin/ufw'; mkdir -p '%s/etc/ufw' '%s/etc/default'; printf 'ENABLED=no\\n' > '%s/etc/ufw/ufw.conf'; printf 'DEFAULT_INPUT_POLICY=\"ACCEPT\"\\n' > '%s/etc/default/ufw'", R, R, R, R, R);
	sh("touch '%s/state/active-ssh.service'", T);
	o = run_apply(0, "firewall-inbound", 0);
	free(o);
	CHECK(logged("ufw allow 22/tcp"));   /* sshd 在跑：保留 SSH 埠 */
	mk_tree("hd-ufw3", "apt");
	sh("touch '%s/usr/sbin/ufw'; mkdir -p '%s/etc/ufw' '%s/etc/default'; printf 'ENABLED=no\\n' > '%s/etc/ufw/ufw.conf'; printf 'DEFAULT_INPUT_POLICY=\"ACCEPT\"\\n' > '%s/etc/default/ufw'", R, R, R, R, R);
	/* 有人正從 203.0.113.9 用 SSH 連進來（假的 /proc/net/tcp：本機 22 埠，已建立） */
	sh("printf '  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\\n   0: 0100007F:0016 0100007F:C350 01 00000000:00000000 00:00000000 00000000     0        0 12345 1 0000000000000000 100 0 0 10 0\\n   1: 0500A8C0:0016 097100CB:D2B2 01 00000000:00000000 00:00000000 00000000     0        0 12346 1 0000000000000000 100 0 0 10 0\\n' > '%s/proc/net/tcp'", R);
	char srcs[300];
	int ns = dr_hard_ssh_sessions(srcs, sizeof srcs);
	CHECK(ns == 2 && strstr(srcs, "203.0.113.9") != NULL && strstr(srcs, "127.0.0.1") != NULL);
	DrHard *d = item("firewall-inbound");
	CHECK(d->status == HD_WARN && strstr(d->note, "SSH 連線") != NULL);   /* 有人用 SSH 連著：警告，預設不套用 */
	o = run_apply(2, NULL, 0);   /* 整批套用「建議」也不會做這一項 */
	CHECK(outhas(o, "firewall-inbound", "skip") && !logged("ufw --force enable"));
	free(o);
	o = run_apply(0, "firewall-inbound", 1);   /* 明確再確認：放行目前的來源，才啟用 */
	CHECK(outhas(o, "firewall-inbound", "ok"));
	free(o);
	CHECK(logged("ufw allow from 203.0.113.9 to any port 22 proto tcp") && logged("ufw --force enable"));
	CHECK(logcount("ufw allow from ") == 2);   /* 兩個來源（127.0.0.1 與 192.168.0.5） */

	SECTION("防火牆：沒有任何防火牆時先安裝；firewalld 路徑");
	mk_tree("hd-fw-inst", "apt");
	o = run_apply(0, "firewall-inbound", 0);
	free(o);
	CHECK(logged("apt-get install -y --no-install-recommends ufw"));
	mk_tree("hd-fwd", "dnf5");
	sh("touch '%s/usr/sbin/firewalld'; mkdir -p '%s/etc/firewalld'; printf 'DefaultZone=public\\n' > '%s/etc/firewalld/firewalld.conf'", R, R, R);
	o = run_apply(0, "firewall-inbound", 0);
	CHECK(outhas(o, "firewall-inbound", "ok"));
	free(o);
	CHECK(logged("systemctl enable --now firewalld.service") && logged("firewall-cmd --reload"));
	CHECK(!logged("ufw"));
	o = run_restore(NULL);
	free(o);
	CHECK(logged("systemctl disable --now firewalld.service"));
}

static void t_level(void)
{
	SECTION("等級：基本只做第 1 級、建議包含基本；沒有該服務的標不適用");
	mk_tree("hd-level", "apt");
	char *o = run_apply(1, NULL, 0);
	CHECK(outhas(o, "net-sysctl", "ok") && outhas(o, "ssh-root", "ok") && outhas(o, "auto-updates", "ok"));
	CHECK(strstr(o, "sysctl-extra") == NULL && strstr(o, "firewall-inbound") == NULL && strstr(o, "perm-home") == NULL);
	CHECK(strstr(o, "ITEM\tperm-ssh\tskip") != NULL);   /* 沒有權限問題的 */
	free(o);
	o = run_apply(2, NULL, 0);
	CHECK(outhas(o, "net-sysctl", "skip") && outhas(o, "sysctl-extra", "ok") && outhas(o, "perm-home", "ok"));
	CHECK(outhas(o, "svc-cups-browsed", "skip"));
	free(o);
	o = run_restore(NULL);   /* 全部還原：最新的先 */
	free(o);
	CHECK(!has("/etc/sysctl.d/90-pomelo-hardening.conf") && !has("/etc/sysctl.d/91-pomelo-hardening-extra.conf") && !has("/etc/ssh/sshd_config.d/00-pomelo-hardening.conf") && modeof("/home/u") == 0755);
	CHECK(!item("net-sysctl")->restorable && !item("ssh-root")->restorable && !item("perm-home")->restorable);
}

static void t_safety(void)
{
	SECTION("安全閥：假根目錄沒指定假指令就一個指令都不執行；管理員參數白名單；歷史紀錄");
	mk_tree("hd-safe", "apt");
	setenv("POMELO_DOCTOR_HARDEN_BIN", "", 1);
	unsetenv("POMELO_DOCTOR_HARDEN_BIN");
	char *o = run_apply(0, "net-sysctl,ssh-root", 0);
	CHECK(outhas(o, "net-sysctl", "ok") && !logged("sysctl"));   /* 檔案寫在假根目錄，指令一個都沒跑 */
	free(o);
	{ char b[700]; snprintf(b, sizeof b, "%s/fakes", T); setenv("POMELO_DOCTOR_HARDEN_BIN", b, 1); }
	char *buf = NULL;
	size_t bl = 0;
	FILE *m = open_memstream(&buf, &bl);
	char *a1[] = { "apply", "../../etc/passwd" };
	char *a2[] = { "apply", "net-sysctl;rm" };
	char *a3[] = { "apply", "basic", "--yes" };
	char *a4[] = { "restore", "/etc/passwd" };
	char *a5[] = { "rm", "-rf" };
	char *a6[] = { "apply" };
	char *a7[] = { "apply", "net-sysctl,net-sysctl,net-sysctl,net-sysctl,net-sysctl,net-sysctl,net-sysctl,net-sysctl,net-sysctl,net-sysctl,net-sysctl,net-sysctl,net-sysctl,net-sysctl,net-sysctl,net-sysctl,net-sysctl" };
	CHECK(dr_hard_admin_main(2, a1, m) == 2);
	CHECK(dr_hard_admin_main(2, a2, m) == 2);
	CHECK(dr_hard_admin_main(3, a3, m) == 2);
	CHECK(dr_hard_admin_main(2, a4, m) == 2);
	CHECK(dr_hard_admin_main(2, a5, m) == 2);
	CHECK(dr_hard_admin_main(1, a6, m) == 2);
	CHECK(dr_hard_admin_main(0, NULL, m) == 2);
	CHECK(dr_hard_admin_main(2, a7, m) == 2);   /* 項目數量有上限 */
	fclose(m);
	free(buf);
	m = open_memstream(&buf, &bl);
	char *ok1[] = { "apply", "recommended" };
	CHECK(dr_hard_admin_main(2, ok1, m) == 0);
	fclose(m);
	CHECK(buf && strstr(buf, "DONE\tapply") != NULL);
	free(buf);
	/* 不是 root 又沒有測試旗標：拒絕（在子行程裡試，因為旗標是環境變數） */
	pid_t p = fork();
	if (p == 0) {
		unsetenv("POMELO_DOCTOR_HARDEN_TEST");
		char *b = NULL;
		size_t l = 0;
		FILE *mm = open_memstream(&b, &l);
		char *av[] = { "apply", "basic" };
		int r = dr_hard_admin_main(2, av, mm);
		_exit(geteuid() != 0 && r == 2 ? 0 : (geteuid() == 0 ? 0 : 1));
	}
	int st = 0;
	waitpid(p, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);

	SECTION("歷史紀錄：H 行寫入與讀回、不影響其他行");
	sh("rm -rf '%s/hist'; mkdir -p '%s/hist'", T, T);
	const char *out = "ITEM\tnet-sysctl\tok\t已套用\nITEM\tssh-root\tskip\tx\nITEM\tperm-home\tfail\ty\nDONE\tapply\t1\t1\t1\n";
	CHECK(dr_hard_record_output(out, "apply", "gui") == 1);
	DrSample s;
	memset(&s, 0, sizeof s);
	s.ts = time(NULL); s.nmnt = 0; s.boot_s = -1; s.bat_health = -1; s.temp = -1;
	dr_store_add_sample(dr_dir(), &s);
	DrHist h;
	dr_store_load(dr_dir(), &h, 0);
	CHECK(h.ne == 1 && h.ns == 1 && h.bad_lines == 0);
	CHECK(h.ne == 1 && !strcmp(h.e[0].act, "apply") && !strcmp(h.e[0].by, "gui") && h.e[0].ok == 1 && h.e[0].skip == 1 && h.e[0].fail == 1 && !strcmp(h.e[0].items, "net-sysctl"));
	dr_hist_free(&h);
	CHECK(dr_store_prune(dr_dir(), 180, 8 << 20, time(NULL)) >= 0);
	dr_store_load(dr_dir(), &h, 0);
	CHECK(h.ne == 1);
	dr_hist_free(&h);
}

static void t_templates(void)
{
	SECTION("範本檔：標記、sysctl 語法、每項都有說明");
	const char *files[] = { "90-pomelo-hardening.conf", "91-pomelo-hardening-extra.conf", "00-pomelo-hardening.conf", "apt-52pomelo-auto-security", "dnf5-automatic.conf", "dnf4-pomelo-automatic.conf", "dnf4-service-dropin.conf" };
	for (size_t i = 0; i < LEN(files); i++) {
		char p[900];
		snprintf(p, sizeof p, "%s/../%s", HERE, files[i]);
		char *t = dr_slurp(p, NULL);
		CHECK(t && !strncmp(t, "# pomelo-hardening: ", 20));
		free(t);
	}
	char p[900];
	snprintf(p, sizeof p, "%s/../90-pomelo-hardening.conf", HERE);
	char *t = dr_slurp(p, NULL);
	/* 第一層不能有會弄壞 Docker／k3s／VM／VPN 的項目 */
	static const char *const forbidden[] = { "ip_forward", "rp_filter", "accept_ra", "bridge-nf", "forwarding", "ip_nonlocal_bind", "route_localnet", "tcp_tw", "disable_ipv6" };
	for (size_t i = 0; i < LEN(forbidden); i++) {
		int bad = 0;
		for (char *l = t; l && *l; ) {
			char *nl = strchr(l, '\n');
			if (l[0] != '#' && strstr(l, forbidden[i]) && (!nl || strstr(l, forbidden[i]) < nl)) bad = 1;
			l = nl ? nl + 1 : NULL;
		}
		CHECK(!bad);   /* 註解可以提到，設定行不行 */
	}
	CHECK(t && strstr(t, "net.ipv4.tcp_syncookies = 1") && strstr(t, "fs.suid_dumpable = 0") && strstr(t, "kernel.kptr_restrict = 1") && strstr(t, "kernel.dmesg_restrict") == NULL);
	free(t);
}

int main(int argc, char **argv)
{
	setlocale(LC_ALL, "C");
	snprintf(HERE, sizeof HERE, "%s", argc > 1 ? argv[1] : "hardening/test");
	t_detect();
	t_sysctl();
	t_ssh();
	t_perm();
	t_updates();
	t_services();
	t_firewall();
	t_level();
	t_safety();
	t_templates();
	printf("\n通過 %d 項，失敗 %d 項\n", npass, nfail);
	return nfail ? 1 : 0;
}
