/* SPDX-License-Identifier: GPL-3.0-or-later */
/* intr-data.c — 資料驅動的規則表（挖礦與殭屍網路名稱、可疑指令特徵、埠、核心 tainted 位元、合理的例外）
 *
 * 這些表都是「自行整理」的啟發式清單，來源是公開資安報告與常見的檔名；不是廠商的病毒碼，也不完整：
 * 改個名字就能躲開名稱比對。所以名稱命中只代表「值得看一眼」，可信度不會給到 100。
 * 想補規則只要加表格的一列，不用改程式。比對不用正規表示式（沒有 ReDoS 的問題）：全部是「這幾個子字串都要出現」。 */
#include "intr.h"
#include <ctype.h>
#include <fnmatch.h>

const IMinerName intr_miners[] = {
	/* 挖礦程式（常見名稱） */
	{ "xmrig", "miner" }, { "xmr-stak", "miner" }, { "xmrigdaemon", "miner" }, { "minerd", "miner" }, { "cpuminer", "miner" }, { "cpuminer-multi", "miner" },
	{ "ccminer", "miner" }, { "bfgminer", "miner" }, { "cgminer", "miner" }, { "ethminer", "miner" }, { "nbminer", "miner" }, { "t-rex", "miner" },
	{ "lolminer", "miner" }, { "phoenixminer", "miner" }, { "nanominer", "miner" }, { "teamredminer", "miner" }, { "gminer", "miner" }, { "srbminer", "miner" },
	{ "srbminer-multi", "miner" }, { "minergate", "miner" }, { "minergate-cli", "miner" }, { "nscpucnminer", "miner" }, { "nscpucnminer64", "miner" },
	{ "xmrminer", "miner" }, { "randomx", "miner" }, { "monerod-miner", "miner" }, { "wildrig", "miner" }, { "rigel", "miner" }, { "hellminer", "miner" },
	/* 常見的挖礦木馬／殭屍網路檔名（Linux） */
	{ "kdevtmpfsi", "botnet" }, { "kinsing", "botnet" }, { "kthreaddi", "botnet" }, { "kworkerds", "botnet" }, { "ksoftirqds", "botnet" }, { "kerberods", "botnet" },
	{ "sysupdate", "botnet" }, { "networkservice", "botnet" }, { "sysguard", "botnet" }, { "dbused", "botnet" }, { "watchdogs", "botnet" }, { "ddgs", "botnet" },
	{ "pnscan", "scanner" }, { "masscan", "scanner" }, { "zmap", "scanner" }, { "mirai", "botnet" }, { "gafgyt", "botnet" }, { "bashlite", "botnet" },
	{ "tsunami", "botnet" }, { "kaiten", "botnet" }, { "xorddos", "botnet" }, { "billgates", "botnet" }, { "ebury", "backdoor" }, { "mumblehard", "botnet" },
	{ "tntbotinger", "botnet" }, { "sshdd", "botnet" }, { "rsync-backdoor", "backdoor" }, { "libprocesshider", "rootkit" }, { "diamorphine", "rootkit" },
	{ "reptile", "rootkit" }, { "azazel", "rootkit" }, { "jynx", "rootkit" }, { "bdvl", "rootkit" },
};
const int intr_nminers = (int)(sizeof intr_miners / sizeof intr_miners[0]);

int intr_name_is_miner(const char *name)
{
	if (!name || !*name) return 0;
	char lo[80];
	size_t k = 0;
	for (; name[k] && k < sizeof lo - 1; k++) lo[k] = (char)tolower((unsigned char)name[k]);
	lo[k] = 0;
	for (int i = 0; i < intr_nminers; i++) if (!strcmp(lo, intr_miners[i].name)) return 1;
	return 0;
}

/* ---------------------------------------------------------------- 可疑的指令與設定行 */
/* pat 全部都要出現（不分大小寫）；以 '#' 開頭的註解行不看（呼叫者處理）。sev：DR_SEV_*（HIGH＝很像惡意用法）。 */
const ISuspRule intr_susp_rules[] = {
	{ "revshell.devtcp", DR_SEV_CRIT, 85, N_("反向 shell（把殼層接到遠端的 /dev/tcp）"), { "/dev/tcp/", NULL }, N_("極少數管理腳本會用 /dev/tcp 測試埠是否開著；如果同一行有 bash -i 與 >& 就幾乎一定是反向 shell") },
	{ "revshell.nc", DR_SEV_CRIT, 80, N_("用 nc／ncat 開反向或綁定 shell"), { "nc -e", NULL }, N_("nc 的 -e 在新版已移除；出現在排程或啟動檔裡很不尋常") },
	{ "revshell.nc3", DR_SEV_CRIT, 80, N_("用 netcat 接殼層"), { "netcat -e", NULL }, "" },
	{ "revshell.nc2", DR_SEV_CRIT, 80, N_("用 ncat 接殼層"), { "ncat", "--exec", NULL }, "" },
	{ "revshell.mkfifo", DR_SEV_HIGH, 70, N_("用具名管道加 nc 接遠端 shell"), { "mkfifo", "nc ", NULL }, "" },
	{ "revshell.socat", DR_SEV_HIGH, 70, N_("用 socat 把殼層接出去"), { "socat", "exec:", NULL }, N_("socat 也有正當用途（轉接序列埠、測試），但 exec: 加 sh 很像後門") },
	{ "revshell.py", DR_SEV_HIGH, 75, N_("用 Python 開 socket 並接殼層"), { "socket", "pty.spawn", NULL }, "" },
	{ "revshell.py2", DR_SEV_HIGH, 75, N_("用 Python 開 socket 並把輸入輸出接到 sh"), { "socket", "dup2", "/bin/sh", NULL }, "" },
	{ "revshell.perl", DR_SEV_HIGH, 75, N_("用 Perl 開 socket 並接殼層"), { "perl", "socket", "exec", "/bin/sh" }, "" },
	{ "dl.pipe.sh", DR_SEV_HIGH, 65, N_("下載後直接交給 shell 執行（curl|sh）"), { "curl", "|", "sh", NULL }, N_("官方安裝腳本常教人這樣裝；但放進排程、啟動檔、服務就不尋常，因為內容隨時可以被對方換掉") },
	{ "dl.pipe.bash", DR_SEV_HIGH, 65, N_("下載後直接交給 bash 執行"), { "curl", "|", "bash", NULL }, N_("同上") },
	{ "dl.wget.pipe", DR_SEV_HIGH, 65, N_("下載後直接交給 shell 執行（wget|sh）"), { "wget", "|", "sh", NULL }, N_("同上") },
	{ "dl.wget.pipe2", DR_SEV_HIGH, 65, N_("下載後直接交給 bash 執行"), { "wget", "|", "bash", NULL }, N_("同上") },
	{ "dl.wget.O", DR_SEV_HIGH, 65, N_("下載後直接交給 shell 執行（wget -O- |）"), { "wget", "-o-", "|", NULL }, N_("同上") },
	{ "dl.curl.eval", DR_SEV_HIGH, 65, N_("把下載的內容用 eval 執行"), { "eval", "$(curl", NULL }, N_("同上") },
	{ "dl.wget.eval", DR_SEV_HIGH, 65, N_("把下載的內容用 eval 執行"), { "eval", "$(wget", NULL }, N_("同上") },
	{ "dl.tmp", DR_SEV_HIGH, 70, N_("下載檔案到暫存資料夾並執行"), { "chmod", "+x", "/tmp/", NULL }, "" },
	{ "dl.tmp2", DR_SEV_HIGH, 70, N_("下載檔案到暫存資料夾並執行"), { "wget", "/tmp/", "chmod", NULL }, "" },
	{ "dl.tmp3", DR_SEV_HIGH, 70, N_("下載檔案到暫存資料夾並執行"), { "curl", "-o", "/tmp/", NULL }, N_("安裝腳本有時會先下載到 /tmp 再安裝，但放在排程或啟動檔裡不尋常") },
	{ "b64.exec", DR_SEV_HIGH, 70, N_("把編碼過的內容解碼後直接執行（base64 -d | sh）"), { "base64", "-d", "|", "sh" }, N_("少數管理腳本為了跳脫字元會這樣做") },
	{ "b64.exec2", DR_SEV_HIGH, 70, N_("把編碼過的內容解碼後直接執行"), { "base64", "--decode", "|", "sh" }, "" },
	{ "b64.exec3", DR_SEV_HIGH, 70, N_("把編碼過的內容解碼後直接執行（bash）"), { "base64", "-d", "|", "bash" }, "" },
	{ "b64.eval", DR_SEV_HIGH, 70, N_("用 eval 執行解碼後的內容"), { "eval", "base64", "-d", NULL }, "" },
	{ "b64.py", DR_SEV_MED, 55, N_("Python 解碼後執行"), { "base64", "exec(", NULL }, "" },
	{ "miner.stratum", DR_SEV_HIGH, 80, N_("指令裡有挖礦礦池位址（stratum）"), { "stratum+tcp://", NULL }, "" },
	{ "miner.stratum2", DR_SEV_HIGH, 80, N_("指令裡有挖礦礦池位址（stratum）"), { "stratum+ssl://", NULL }, "" },
	{ "miner.donate", DR_SEV_HIGH, 75, N_("指令像是挖礦程式的參數"), { "--donate-level", NULL }, "" },
	{ "miner.xmrig", DR_SEV_HIGH, 75, N_("指令裡有 xmrig"), { "xmrig", NULL }, N_("你自己研究挖礦程式時會出現") },
	{ "hide.history", DR_SEV_MED, 50, N_("關掉或清除命令歷史（常見的掩蓋痕跡手法）"), { "unset", "histfile", NULL }, N_("有些人為了隱私會這樣設；只有放在不是你自己寫的地方才可疑") },
	{ "hide.history2", DR_SEV_MED, 50, N_("把命令歷史導到 /dev/null（掩蓋痕跡）"), { "histfile=/dev/null", NULL }, N_("同上") },
	{ "hide.history3", DR_SEV_MED, 45, N_("清除命令歷史"), { "history", "-c", NULL }, N_("同上") },
	{ "keylog.alias.sudo", DR_SEV_MED, 60, N_("把 sudo 換成別的程式（可能用來偷密碼）"), { "alias", "sudo=", NULL }, N_("有人會設 alias sudo='sudo '（為了讓別名可用）；指到別的路徑才可疑") },
	{ "keylog.alias.ssh", DR_SEV_MED, 60, N_("把 ssh 換成別的程式（可能用來偷密碼）"), { "alias", "ssh=", "/", NULL }, "" },
	{ "ldpreload.env", DR_SEV_HIGH, 65, N_("設定了 LD_PRELOAD（讓每個程式先載入某個函式庫，rootkit 常用）"), { "ld_preload", "=", NULL }, N_("libfaketime、jemalloc 等工具會設；請確認函式庫是你自己裝的") },
	{ "path.tmp", DR_SEV_MED, 55, N_("把暫存資料夾放進 PATH（讓裡面的程式優先被執行）"), { "path=/tmp", NULL }, "" },
	{ "path.tmp2", DR_SEV_MED, 55, N_("把暫存資料夾放進 PATH"), { "path=/dev/shm", NULL }, "" },
	{ "exec.devshm", DR_SEV_HIGH, 65, N_("執行 /dev/shm 裡的程式（記憶體磁碟，重開機就消失，惡意程式常用）"), { "/dev/shm/", NULL }, "" },
	{ "nohup.tmp", DR_SEV_HIGH, 65, N_("用 nohup 或背景執行暫存資料夾裡的程式"), { "nohup", "/tmp/", NULL }, "" },
	{ "tor.proxy", DR_SEV_MED, 50, N_("透過 Tor 執行下載（隱藏來源）"), { "torsocks", "curl", NULL }, N_("你自己用 Tor 的話是正常的") },
	{ "sshkey.append", DR_SEV_HIGH, 70, N_("把公開金鑰附加到 authorized_keys（留後門的常見手法）"), { ">>", "authorized_keys", NULL }, N_("你自己寫的部署腳本可能會這樣做") },
	{ "passwd.append", DR_SEV_HIGH, 75, N_("直接改 /etc/passwd 或 /etc/shadow（新增帳號）"), { ">>", "/etc/passwd", NULL }, "" },
	{ "passwd.useradd", DR_SEV_HIGH, 60, N_("新增 UID 0 帳號"), { "useradd", "-o", "-u 0", NULL }, "" },
	{ "chmod.suid", DR_SEV_HIGH, 70, N_("替檔案加上 setuid（變成任何人執行都以 root 身分）"), { "chmod", "u+s", NULL }, N_("安裝腳本有時會做；放在排程或啟動檔裡就很可疑") },
	{ "chmod.4755", DR_SEV_HIGH, 70, N_("替檔案加上 setuid（4755）"), { "chmod", "4755", NULL }, "" },
	{ "chmod.suid.bin", DR_SEV_HIGH, 75, N_("把 shell 複製後加上 setuid（提權後門）"), { "cp", "/bin/", "chmod", "+s" }, "" },
};
const int intr_nsusp = (int)(sizeof intr_susp_rules / sizeof intr_susp_rules[0]);

static int has_ci(const char *hay, const char *needle)
{
	size_t nl = strlen(needle);
	if (!nl) return 1;
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < nl && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
		if (i == nl) return 1;
		if (!p[i]) break;
	}
	return 0;
}

const ISuspRule *intr_susp_line(const char *line)
{
	const char *p = line;
	while (*p == ' ' || *p == '\t') p++;
	if (*p == '#' || !*p) return NULL;
	if (strlen(p) > 4000) return NULL;
	const ISuspRule *best = NULL;
	for (int i = 0; i < intr_nsusp; i++) {
		const ISuspRule *r = &intr_susp_rules[i];
		int ok = 1;
		for (int k = 0; k < 4 && r->pat[k]; k++) if (!has_ci(p, r->pat[k])) { ok = 0; break; }
		if (ok && (!best || r->sev > best->sev || (r->sev == best->sev && r->conf > best->conf))) best = r;
	}
	return best;
}

/* ---------------------------------------------------------------- 埠 */
static const int miner_ports[] = { 3333, 4444, 5555, 7777, 14444, 14433, 45700, 3032, 3357, 5556, 6666, 9999, 10128, 20535, 45560 };
int intr_port_is_miner(int port) { for (size_t i = 0; i < LEN(miner_ports); i++) if (miner_ports[i] == port) return 1; return 0; }
int intr_port_is_tor(int port) { return port == 9001 || port == 9030; }

/* ---------------------------------------------------------------- 核心 tainted */
static const struct { const char *t, *common; } taint[] = {
	/* 0 */ { N_("載入了專有（非自由）授權的模組"), N_("NVIDIA 顯示卡驅動、部分無線網卡與印表機驅動都會這樣；很常見") },
	/* 1 */ { N_("有模組被「強制載入」（忽略版本檢查）"), N_("自己編譯或舊驅動；一般桌面不會需要。請確認是你做的") },
	/* 2 */ { N_("在多處理器系統上載入了只為單處理器編譯的模組"), N_("非常少見，通常是很舊的驅動") },
	/* 3 */ { N_("有模組被「強制卸載」"), N_("開發或除錯時；一般使用不會") },
	/* 4 */ { N_("發生過硬體的機器檢查錯誤（MCE）"), N_("記憶體或 CPU 硬體問題，不是入侵") },
	/* 5 */ { N_("發生過記憶體分頁錯誤"), N_("硬體或驅動問題") },
	/* 6 */ { N_("使用者要求標記（例如測試）"), "" },
	/* 7 */ { N_("核心曾經發生 oops（嚴重錯誤）"), N_("驅動或硬體問題；攻擊嘗試利用核心漏洞時也可能留下") },
	/* 8 */ { N_("ACPI 表被覆寫"), N_("客製化的 ACPI；少見") },
	/* 9 */ { N_("核心曾經出現警告（WARN）"), N_("很常見：驅動小問題") },
	/* 10 */ { N_("載入了 staging（試驗中）驅動"), N_("部分筆電的驅動") },
	/* 11 */ { N_("用了韌體的變通辦法"), N_("硬體相容性") },
	/* 12 */ { N_("載入了核心之外編譯的模組（out-of-tree）"), N_("NVIDIA、VirtualBox、VMware、ZFS、DKMS 安裝的驅動都會這樣；很常見") },
	/* 13 */ { N_("載入了沒有簽章的模組"), N_("沒開 Secure Boot 時自己編譯的驅動；有簽章但金鑰不在清單上時也會；rootkit 通常也沒簽章") },
	/* 14 */ { N_("軟體鎖死（soft lockup）發生過"), N_("驅動或高負載") },
	/* 15 */ { N_("核心使用了即時修補（livepatch）"), N_("企業的核心熱更新服務") },
	/* 16 */ { N_("發生了輔助的污染（auxiliary）"), N_("與特定驅動有關") },
	/* 17 */ { N_("核心用了 randstruct 外掛"), N_("強化的核心") },
	/* 18 */ { N_("核心是測試模式"), "" },
};
const int intr_ntaint = (int)LEN(taint);
const char *intr_taint_text(int bit, const char **common)
{
	if (bit < 0 || bit >= (int)LEN(taint)) { if (common) *common = ""; return _("（未知的位元）"); }
	if (common) *common = taint[bit].common[0] ? _(taint[bit].common) : "";
	return _(taint[bit].t);
}

int intr_known_vendor_module(const char *m)
{
	static const char *v[] = { "nvidia", "nvidia_modeset", "nvidia_uvm", "nvidia_drm", "nvidia_peermem", "vboxdrv", "vboxnetflt", "vboxnetadp", "vboxpci", "vboxguest", "vboxsf", "vboxvideo",
		"vmw_vmci", "vmmon", "vmnet", "vmw_vsock_vmci_transport", "zfs", "zcommon", "znvpair", "zavl", "zunicode", "zlua", "icp", "spl", "wl", "v4l2loopback", "openrazer", "evdi", "akvcam",
		"8812au", "88x2bu", "rtl8821ce", "rtl88x2bu", "r8168", "r8125", "tuxedo_io", "clevo_wmi", "facetimehd", "bbswitch", "acpi_call", "xpad_noone", "hid_nintendo", "kvm", "kvm_intel", "kvm_amd" };
	for (size_t i = 0; i < LEN(v); i++) if (!strcmp(m, v[i])) return 1;
	return 0;
}

/* ---------------------------------------------------------------- 合理的例外 */
int intr_benign_tmp_exe(const char *exe)
{
	static const char *pat[] = { "/tmp/.mount_*", "/tmp/go-build*", "/tmp/_MEI*", "/tmp/.org.chromium.*", "/tmp/nix-build-*", "/tmp/pip-*", "/tmp/jna*", "/tmp/snap-private-tmp/*", "/tmp/.tmp*",
		"/tmp/tmp.*/node_modules/.bin/*", "/tmp/cargo-install*", "/tmp/rustup*", "/tmp/electron-*", "/tmp/.com.google.Chrome*", "/tmp/Rtmp*", "/tmp/hsperf*", "/tmp/cc*.o",
		"/tmp/buildkit*", "/tmp/containerd*", "/tmp/.net/*", "/var/tmp/portage/*", "/tmp/pytest-of-*", "/tmp/nvim.*" };
	for (size_t i = 0; i < LEN(pat); i++) if (!fnmatch(pat[i], exe, 0)) return 1;
	return 0;
}
int intr_benign_home_hidden(const char *exe)
{
	static const char *pat[] = { "/home/*/.vscode*", "/home/*/.cache/*", "/home/*/.local/share/*", "/home/*/.local/bin/*", "/home/*/.cargo/*", "/home/*/.rustup/*", "/home/*/.nvm/*", "/home/*/.pyenv/*",
		"/home/*/.sdkman/*", "/home/*/.asdf/*", "/home/*/.dropbox-dist/*", "/home/*/.var/*", "/home/*/.mozilla/*", "/home/*/.config/*", "/home/*/.steam/*", "/home/*/.wine/*", "/home/*/.npm/*",
		"/home/*/.conda/*", "/home/*/.julia/*", "/home/*/.gradle/*", "/home/*/.m2/*", "/home/*/.bun/*", "/home/*/.deno/*", "/home/*/.volta/*", "/home/*/.ghcup/*", "/home/*/.opam/*", "/home/*/.nix-profile/*",
		"/home/*/.pomelo*", "/home/*/.zoom/*", "/home/*/.antigravity*", "/home/*/.claude/*", "/home/*/.docker/*", "/home/*/.minikube/*", "/home/*/.krew/*", "/home/*/.pyenv*", "/home/*/.rbenv/*", "/home/*/.rvm/*",
		"/root/.cache/*", "/root/.local/*", "/root/.cargo/*", "/root/.nvm/*", "/root/.config/*", "/root/.vscode*" };
	for (size_t i = 0; i < LEN(pat); i++) if (!fnmatch(pat[i], exe, 0)) return 1;
	return 0;
}
int intr_benign_preload(const char *lib)
{
	static const char *b[] = { "libgtk3-nocsd", "gameoverlayrenderer", "libjemalloc", "libtcmalloc", "libfakeroot", "libfaketime", "libeatmydata", "libhugetlbfs", "libasan", "libtsan", "libmimalloc", "libsnoopy", "libvglfaker", "libdlfaker", "libgamemodeauto", "libmozsandbox", "libnss_wrapper", "libsocket_wrapper", "libuid_wrapper", "libpam_wrapper", "libresolv_wrapper", "libselinux", "libcoreclr" };
	const char *base = intr_base(lib);
	for (size_t i = 0; i < LEN(b); i++) if (!strncmp(base, b[i], strlen(b[i]))) return 1;
	return 0;
}
int intr_system_comm(const char *comm)
{
	static const char *n[] = { "sshd", "systemd", "systemd-journal", "systemd-logind", "systemd-udevd", "cron", "crond", "rsyslogd", "dbus-daemon", "init", "kthreadd", "agetty", "login",
		"NetworkManager", "polkitd", "udevd", "auditd", "irqbalance", "chronyd", "ntpd", "dhclient", "bash", "sh", "dash", "zsh", "apache2", "httpd", "nginx", "mysqld", "postgres", "kworker", "sudo", "su" };
	for (size_t i = 0; i < LEN(n); i++) if (!strcmp(comm, n[i])) return 1;
	return 0;
}
int intr_allowed_hidden(const char *dir, const char *name)
{
	/* 各資料夾裡合理的隱藏檔名 */
	static const char *common[] = { ".X11-unix", ".ICE-unix", ".XIM-unix", ".font-unix", ".Test-unix", ".X*-lock", ".org.chromium.*", ".mount_*", ".pki", ".snap", ".updated", ".pwd.lock", ".git", ".gitignore",
		".resolv.conf*", ".build-id", ".dwz", ".lock", ".keep", ".placeholder", ".tmp*", ".sys*", ".cache", ".java", ".esd_auth", ".flatpak*", ".com.google.Chrome*", ".xauth*", ".docker", ".xfsm-ICE", ".dbus*", ".gdm*", ".wine*",
		".fuse_hidden*", ".nfs*", ".kde*", ".vscode*", ".pomelo*", ".lock-*", ".#*", ".metadata*", ".etckeeper", ".stfolder", ".stignore", ".gnupg", ".sdkman" };
	(void)dir;
	for (size_t i = 0; i < LEN(common); i++) if (!fnmatch(common[i], name, 0)) return 1;
	return 0;
}
