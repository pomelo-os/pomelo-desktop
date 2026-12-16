/* SPDX-License-Identifier: GPL-3.0-or-later */
/* intr-kmod.c — 核心與模組：不在模組目錄裡的模組、被藏起來的模組、tainted 位元的白話解釋、Secure Boot 與 sysctl 狀態
 *
 * 誠實說明：rootkit 載入之後可以把自己從 /proc/modules 移除；這裡拿 /sys/module 對照，抓得到不夠高明的。
 * 高明的核心層 rootkit 能欺騙所有本機檢查，這是這類檢查的根本限制。 */
#include "intr.h"
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>

static void norm(const char *in, char *out, size_t n)
{
	size_t i = 0;
	for (; in[i] && i < n - 1; i++) out[i] = in[i] == '-' ? '_' : in[i];
	out[i] = 0;
}

/* modules.dep／modules.builtin 的檔名集合 */
typedef struct { char (*v)[64]; int n, cap; } NameSet;
static void ns_add(NameSet *s, const char *name)
{
	if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 1024; s->v = realloc(s->v, (size_t)s->cap * sizeof *s->v); }
	norm(name, s->v[s->n++], 64);
}
static int ns_has(const NameSet *s, const char *name)
{
	char n[64];
	norm(name, n, sizeof n);
	for (int i = 0; i < s->n; i++) if (!strcmp(s->v[i], n)) return 1;
	return 0;
}
static int load_deps(const char *path, NameSet *s)
{
	char *t = intr_slurp_max(path, 16u << 20, NULL);
	if (!t) return 0;
	for (char *l = t; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		char *c = strchr(l, ':');
		if (c) *c = 0;
		char *b = strrchr(l, '/');
		b = b ? b + 1 : l;
		char nm[80];
		snprintf(nm, sizeof nm, "%s", b);
		char *dot = strstr(nm, ".ko");
		if (dot) *dot = 0;
		if (nm[0]) ns_add(s, nm);
		if (!nl) break;
		l = nl + 1;
	}
	free(t);
	return 1;
}

void intr_check_kernel(ICtx *c)
{
	char p[INTR_PATH], buf[256];
	/* ---- 載入的模組 ---- */
	char *mods = intr_slurp_max(intr_R(p, sizeof p, "/proc/modules"), 4u << 20, NULL);
	char rel[80] = "";
	{
		char *r = intr_slurp_max(intr_R(p, sizeof p, "/proc/sys/kernel/osrelease"), 100, NULL);
		if (r) { snprintf(rel, sizeof rel, "%.70s", r); rel[strcspn(rel, "\n")] = 0; free(r); }
	}
	NameSet deps = { 0 }, builtin = { 0 };
	int have_deps = 0;
	if (rel[0]) {
		char dp[INTR_PATH + 100];
		snprintf(dp, sizeof dp, "%s/lib/modules/%s/modules.dep", dr_root(), rel);
		have_deps = load_deps(dp, &deps);
		if (!have_deps) { snprintf(dp, sizeof dp, "%s/usr/lib/modules/%s/modules.dep", dr_root(), rel); have_deps = load_deps(dp, &deps); }
	}
	NameSet loaded = { 0 };
	int nunk = 0, nvendor = 0, nooe = 0, nunkbad = 0;
	char unk[400] = "", vend[200] = "";
	if (mods) {
		for (char *l = mods; *l; ) {
			char *nl = strchr(l, '\n');
			if (nl) *nl = 0;
			char name[64], flags[24] = "";
			if (sscanf(l, "%63s", name) == 1) {
				ns_add(&loaded, name);
				char *fl = strrchr(l, '(');
				if (fl) snprintf(flags, sizeof flags, "%.20s", fl);
				else {
					/* 新一點的核心不一定在 /proc/modules 顯示旗標：改讀 /sys/module/<名稱>/taint（P＝專有、O＝外部、E＝未簽章） */
					char tp[INTR_PATH + 120];
					snprintf(tp, sizeof tp, "%s/sys/module/%s/taint", dr_root(), name);
					char *tt = intr_slurp_max(tp, 16, NULL);
					if (tt) { tt[strcspn(tt, "\n")] = 0; if (tt[0]) snprintf(flags, sizeof flags, "(%s)", tt); free(tt); }
				}
				int oot = strchr(flags, 'O') != NULL, unsigned_ = strchr(flags, 'E') != NULL;
				if (oot || unsigned_) nooe++;
				if (have_deps && !ns_has(&deps, name)) {
					if (intr_known_vendor_module(name)) { nvendor++; if (strlen(vend) < sizeof vend - 30) snprintf(vend + strlen(vend), sizeof vend - strlen(vend), "%s%s", vend[0] ? "、" : "", name); }
					else {
						nunk++;
						if (oot || unsigned_) nunkbad++;
						if (strlen(unk) < sizeof unk - 60) snprintf(unk + strlen(unk), sizeof unk - strlen(unk), "%s%s %s", unk[0] ? "\n" : "", name, flags);
					}
				}
			}
			if (!nl) break;
			l = nl + 1;
		}
	}
	if (mods && have_deps) {
		if (nunk) {
			/* 沒簽章或外部編譯的更可疑 */
			int bad = nunkbad > 0;
			IFind *f = intr_add(c->out, "intr.kernel.unlisted", IC_KERNEL, bad ? DR_SEV_HIGH : DR_SEV_MED, bad ? 60 : 45);
			intr_set_title(f, _("有 %d 個載入中的核心模組，不在這個核心的模組清單裡"), nunk);
			snprintf(f->why, sizeof f->why, "%s", _("正常的模組都來自核心套件，會列在 modules.dep。不在清單裡的模組是用 insmod 手動載入的，或來自別處；rootkit 就是用這種方式進核心。"));
			snprintf(f->evidence, sizeof f->evidence, "%s", unk);
			snprintf(f->advice, sizeof f->advice, "%s", _("確認這些模組是你自己（或廠商驅動）載入的；不認得請保存證據，並用外部乾淨環境檢查。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("手動編譯的驅動、剛更新了核心但還沒重開機（模組檔已換成新版）、容器或虛擬機的客體驅動，都會讓模組不在清單裡。"));
			intr_set_subject(f, unk, 0);
		}
	} else if (mods && !have_deps) {
		c->skipped++;
		snprintf(c->skip_why, sizeof c->skip_why, "%s", _("找不到目前核心的模組清單（可能剛更新核心還沒重開機，或在容器裡）"));
	}
	/* ---- 藏起來的模組：/sys/module 有 initstate、/proc/modules 沒有 ---- */
	if (mods) {
		char sm[INTR_PATH];
		intr_R(sm, sizeof sm, "/sys/module");
		DIR *d = opendir(sm);
		struct dirent *e;
		char hid[300] = "";
		int nh = 0;
		while (d && (e = readdir(d))) {
			if (e->d_name[0] == '.') continue;
			char ip[INTR_PATH + 300];
			snprintf(ip, sizeof ip, "%s/%s/initstate", sm, e->d_name);
			if (access(ip, F_OK)) continue;
			if (ns_has(&loaded, e->d_name)) continue;
			nh++;
			if (strlen(hid) < sizeof hid - 50) snprintf(hid + strlen(hid), sizeof hid - strlen(hid), "%s%s", hid[0] ? "、" : "", e->d_name);
		}
		if (d) closedir(d);
		if (nh) {
			IFind *f = intr_add(c->out, "intr.kernel.hiddenmod", IC_KERNEL, DR_SEV_CRIT, 65);
			intr_set_title(f, _("有 %d 個核心模組被從模組清單中藏起來"), nh);
			snprintf(f->why, sizeof f->why, "%s", _("/sys/module 顯示這些模組已載入，但 lsmod（/proc/modules）沒有列出。rootkit 載入後常把自己從清單移除來躲避檢查。"));
			snprintf(f->evidence, sizeof f->evidence, "%s", hid);
			snprintf(f->advice, sizeof f->advice, "%s", _("先保存證據並斷開網路，再用外部乾淨的環境（開機光碟）檢查；不要在這台機器上嘗試卸載。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("模組剛好在讀取過程中被載入或卸載時可能短暫不一致；重新檢查一次若仍在才需要在意。"));
			intr_set_subject(f, hid, 0);
		}
	}
	free(mods);
	/* ---- tainted ---- */
	long taint = 0;
	{
		char *t = intr_slurp_max(intr_R(p, sizeof p, "/proc/sys/kernel/tainted"), 64, NULL);
		if (t) { taint = atol(t); free(t); }
	}
	if (taint) {
		char lines[560] = "";
		int ncommon_only = 1, important = 0;
		for (int b = 0; b < 32 && b < 63; b++) {
			if (!(taint & (1L << b))) continue;
			const char *common;
			const char *t = intr_taint_text(b, &common);
			if (strlen(lines) < sizeof lines - 200) snprintf(lines + strlen(lines), sizeof lines - strlen(lines), "%s位元 %d：%s", lines[0] ? "\n" : "", b, t);
			if (b == 1 || b == 3) { ncommon_only = 0; important = 1; }
			if (b == 7 || b == 14) ncommon_only = 0;
			if (b == 13 && !nvendor && !nooe) ncommon_only = 0;
		}
		/* 只有 專有／外部模組／未簽章，而且外部模組都是知名廠商（NVIDIA、VirtualBox…）：這是正常的 */
		int plain = !(taint & ~((1L << 0) | (1L << 12) | (1L << 13) | (1L << 9) | (1L << 10) | (1L << 4)));
		int sev = plain && ncommon_only && (nvendor || nunk == 0) ? DR_SEV_INFO : important ? DR_SEV_MED : (nunk ? DR_SEV_MED : DR_SEV_LOW);
		IFind *f = intr_add(c->out, "intr.kernel.tainted", IC_KERNEL, sev, sev == DR_SEV_INFO ? 90 : 40);
		intr_set_title(f, sev == DR_SEV_INFO ? _("核心有被「標記」（tainted=%ld），原因看起來是正常的驅動") : _("核心被標記為 tainted（%ld）：載入過非標準的東西"), taint);
		snprintf(f->why, sizeof f->why, "%s", _("tainted 是核心自己記的「曾經載入過不屬於官方核心的東西」。多半是顯示卡驅動（NVIDIA）、虛擬機驅動（VirtualBox）這類合法的外部模組；但 rootkit 載入時也會留下這個標記。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", lines);
		if (nvendor) intr_add_evidence(f, "%s：%s", _("常見的廠商模組"), vend);
		snprintf(f->advice, sizeof f->advice, "%s", sev == DR_SEV_INFO ? _("不用處理：這是安裝了廠商驅動的正常現象。") : _("確認你有沒有裝過外部驅動（NVIDIA、VirtualBox、VMware、ZFS）；沒有的話，看一下「不在清單的模組」那一項。"));
		snprintf(f->fp, sizeof f->fp, "%s", _("NVIDIA 專有驅動、VirtualBox、VMware、ZFS、DKMS 安裝的任何驅動，都會讓核心被標記，這很常見。"));
		intr_set_subject(f, "tainted", 0);
	}
	/* ---- Secure Boot 與其他狀態（提示） ---- */
	char st[600] = "";
	{
		DIR *efi = opendir(intr_R(p, sizeof p, "/sys/firmware/efi"));
		if (efi) {
			closedir(efi);
			char sb[INTR_PATH];
			intr_R(sb, sizeof sb, "/sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c");
			int fd = open(sb, O_RDONLY | O_CLOEXEC);
			unsigned char v[8];
			ssize_t r = fd >= 0 ? read(fd, v, sizeof v) : -1;
			if (fd >= 0) close(fd);
			if (r >= 5) snprintf(st + strlen(st), sizeof st - strlen(st), "Secure Boot：%s\n", v[4] ? _("開啟（只允許簽章過的核心模組）") : _("關閉（任何模組都能載入）"));
			else snprintf(st + strlen(st), sizeof st - strlen(st), "Secure Boot：%s\n", _("讀不到狀態"));
		} else snprintf(st + strlen(st), sizeof st - strlen(st), "Secure Boot：%s\n", _("不是 UEFI 開機（沒有這項保護）"));
		char *t = intr_slurp_max(intr_R(p, sizeof p, "/sys/kernel/security/lockdown"), 100, NULL);
		if (t) { t[strcspn(t, "\n")] = 0; snprintf(st + strlen(st), sizeof st - strlen(st), "lockdown：%s\n", t); free(t); }
		t = intr_slurp_max(intr_R(p, sizeof p, "/proc/sys/kernel/kptr_restrict"), 16, NULL);
		if (t) { int v2 = atoi(t); snprintf(st + strlen(st), sizeof st - strlen(st), "kptr_restrict = %d%s\n", v2, v2 == 0 ? _("（核心位址對所有人公開，利用核心漏洞比較容易）") : ""); free(t); }
		t = intr_slurp_max(intr_R(p, sizeof p, "/proc/sys/kernel/dmesg_restrict"), 16, NULL);
		if (t) { int v2 = atoi(t); snprintf(st + strlen(st), sizeof st - strlen(st), "dmesg_restrict = %d%s\n", v2, v2 == 0 ? _("（一般使用者能讀核心訊息）") : ""); free(t); }
		t = intr_slurp_max(intr_R(p, sizeof p, "/proc/sys/kernel/modules_disabled"), 16, NULL);
		if (t) { snprintf(st + strlen(st), sizeof st - strlen(st), "modules_disabled = %d\n", atoi(t)); free(t); }
	}
	(void)buf;
	if (st[0]) {
		st[strlen(st) - 1] = 0;
		IFind *f = intr_add(c->out, "intr.kernel.state", IC_KERNEL, DR_SEV_INFO, 100);
		intr_set_title(f, "%s", _("核心的安全狀態（提示）"));
		snprintf(f->why, sizeof f->why, "%s", _("這些設定決定核心有多難被利用或被載入惡意模組；不是入侵跡象，只是看看防護有沒有開。"));
		snprintf(f->evidence, sizeof f->evidence, "%s", st);
		snprintf(f->advice, sizeof f->advice, "%s", _("Secure Boot 關閉時，想載入未簽章模組的攻擊者更容易成功；可以考慮在韌體設定裡開啟。"));
		snprintf(f->dup_of, sizeof f->dup_of, "%s", "sec.secureboot");
		intr_set_subject(f, "kernel-state", 0);
	}
	/* ---- 完整模式：extra／updates 裡不屬於套件的 .ko ---- */
	if (c->o->deep && rel[0] && c->pkg) {
		static const char *sub[] = { "extra", "updates", "misc" };
		char list[400] = "";
		int n = 0, ndkms = 0;
		for (size_t i = 0; i < LEN(sub); i++) {
			char dir[INTR_PATH + 120];
			snprintf(dir, sizeof dir, "%s/lib/modules/%s/%s", dr_root(), rel, sub[i]);
			DIR *d = opendir(dir);
			struct dirent *e;
			while (d && (e = readdir(d))) {
				if (!strstr(e->d_name, ".ko")) continue;
				char disp[INTR_PATH + 200];
				snprintf(disp, sizeof disp, "/lib/modules/%s/%s/%s", rel, sub[i], e->d_name);
				if (intr_pkg_owned(c->pkg, disp) == 0) { n++; if (strlen(list) < sizeof list - 120) snprintf(list + strlen(list), sizeof list - strlen(list), "%s%s", list[0] ? "\n" : "", disp); }
			}
			if (d) closedir(d);
			snprintf(dir, sizeof dir, "%s/lib/modules/%s/%s/dkms", dr_root(), rel, sub[i]);
			d = opendir(dir);
			while (d && (e = readdir(d))) if (strstr(e->d_name, ".ko")) ndkms++;
			if (d) closedir(d);
		}
		if (n) {
			IFind *f = intr_add(c->out, "intr.kernel.kofile", IC_KERNEL, DR_SEV_LOW, 40);
			intr_set_title(f, _("核心模組目錄裡有 %d 個不屬於任何套件的模組檔"), n);
			snprintf(f->why, sizeof f->why, "%s", _("模組檔該由核心套件提供；手動放進去的檔案可能是自己編譯的驅動，也可能是被放進去的惡意模組。"));
			snprintf(f->evidence, sizeof f->evidence, "%s", list);
			snprintf(f->advice, sizeof f->advice, "%s", _("確認這些是你編譯或廠商提供的驅動。"));
			snprintf(f->fp, sizeof f->fp, "%s", _("DKMS、akmods 編譯的驅動（NVIDIA、VirtualBox）本來就不屬於套件。"));
			intr_set_subject(f, list, 0);
		}
		(void)ndkms;
	}
	free(deps.v); free(builtin.v); free(loaded.v);
}
