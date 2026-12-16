/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-software — Pomelo 軟體中心
 *
 *  探索：分類推薦的常用軟體（中文介紹），或用 appstreamcli 搜尋整個軟體庫
 *  已安裝：已安裝的應用程式，可以打開或移除（apt、dnf 或 snap）
 *  更新：檢查並安裝更新（apt 或 dnf，由 libpomelo 的 pm_pkg_* 判斷）
 *
 * 需要管理員權限的動作用 pkexec（polkit 會跳出密碼視窗）；
 * 沒有 polkit 認證代理時改開終端機用 sudo。
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <dirent.h>
#include <fcntl.h>
#include <glob.h>
#include <sys/wait.h>

/* ------------------------------------------------------------------ */
/* 推薦清單                                                            */
/* ------------------------------------------------------------------ */

typedef struct { const char *pkg, *name, *desc, *keywords, *cat; } Featured;
static const Featured featured[] = {
	{ "libreoffice-writer", "LibreOffice Writer", N_("文書處理，可開啟 Word 檔"), "文書 文件 word office 辦公 doc", N_("辦公") },
	{ "libreoffice-calc", "LibreOffice Calc", N_("試算表，可開啟 Excel 檔"), "試算表 表格 excel office 辦公 xls", N_("辦公") },
	{ "libreoffice-impress", "LibreOffice Impress", N_("簡報，可開啟 PowerPoint 檔"), "簡報 投影片 powerpoint office ppt", N_("辦公") },
	{ "evince", N_("文件檢視器"), N_("閱讀 PDF 與其他文件"), "pdf 閱讀 文件", N_("辦公") },
	{ "vlc", "VLC", N_("幾乎什麼影片、音樂格式都能播放"), "影片 播放 音樂 video mp4 mkv", N_("影音") },
	{ "audacious", "Audacious", N_("輕巧的音樂播放器"), "音樂 播放 mp3", N_("影音") },
	{ "audacity", "Audacity", N_("錄音與音訊編輯"), "錄音 剪輯 音訊", N_("影音") },
	{ "obs-studio", "OBS Studio", N_("螢幕錄影與直播"), "錄影 直播 螢幕", N_("影音") },
	{ "kdenlive", "Kdenlive", N_("影片剪輯"), "影片 剪輯 剪接", N_("影音") },
	{ "gimp", "GIMP", N_("影像編輯，類似 Photoshop"), "修圖 影像 圖片 photoshop", N_("圖像") },
	{ "inkscape", "Inkscape", N_("向量繪圖，類似 Illustrator"), "向量 繪圖 svg illustrator", N_("圖像") },
	{ "krita", "Krita", N_("數位繪畫"), "繪畫 畫畫 繪圖", N_("圖像") },
	{ "shotwell", "Shotwell", N_("相片管理"), "相片 照片 相簿", N_("圖像") },
	{ "filezilla", "FileZilla", N_("FTP / SFTP 檔案傳輸"), "ftp sftp 上傳 傳輸", N_("網路") },
	{ "transmission-gtk", "Transmission", N_("BT 下載"), "bt 下載 torrent", N_("網路") },
	{ "remmina", "Remmina", N_("遠端桌面（RDP、VNC）"), "遠端 桌面 rdp vnc", N_("網路") },
	{ "geany", "Geany", N_("輕巧的程式編輯器"), "程式 編輯器 開發 code", N_("開發") },
	{ "meld", "Meld", N_("比較檔案與資料夾的差異"), "比較 差異 diff", N_("開發") },
	{ "gnome-text-editor", N_("文字編輯器"), N_("簡單好用的純文字編輯器"), "文字 記事本 編輯 txt", N_("開發") },
	{ "file-roller", N_("壓縮檔管理"), N_("建立、解開 zip、rar、7z 等壓縮檔"), "壓縮 解壓縮 zip rar 7z", N_("工具") },
	{ "gnome-calculator", N_("計算機"), N_("一般、工程與程式設計計算"), "計算機 計算", N_("工具") },
	{ "gnome-disk-utility", N_("磁碟"), N_("管理硬碟與隨身碟、製作開機碟"), "磁碟 硬碟 隨身碟 格式化", N_("工具") },
	{ "gnome-system-monitor", N_("系統監控"), N_("查看 CPU、記憶體與執行中的程式"), "系統 監控 cpu 記憶體 工作管理員", N_("工具") },
	{ "fcitx5-chewing", N_("新酷音輸入法"), N_("注音輸入法"), "注音 輸入法 中文 新酷音", N_("工具") },
};
static const char *cats[] = { N_("辦公"), N_("影音"), N_("圖像"), N_("網路"), N_("開發"), N_("工具") };

/* ------------------------------------------------------------------ */
/* 資料                                                                */
/* ------------------------------------------------------------------ */

typedef struct { char pkg[128], name[160], summary[256], icon[PATH_MAX]; int installed; } Item;

static Item found[64];          /* 搜尋結果 */
static int nfound, searched;
static Item feat[LEN(featured)];
static Item upd[256];           /* 可更新的套件 */
static int nupd, upd_loaded;
static Item inst[256];          /* 已安裝的應用程式 */
static int ninst, inst_loaded;
static char query[128], last_query[128];
static int tab;
static const char *tabs[] = { N_("探索"), N_("已安裝"), N_("更新") };

/* 背景工作 */
static pid_t job;
static int job_fd = -1;
static char job_title[256], job_line[256], status[300];
static char job_out[8192];
static int job_len;

/* AppStream 的圖示：<目錄>/<來源>/64x64/<名稱>（Debian 系在 /var/lib/swcatalog，Fedora 在 /usr/share/swcatalog） */
static void find_icon(const char *pkg, const char *file, char *out, size_t n)
{
	static const char *const bases[] = { "/var/lib/swcatalog/icons", "/usr/share/swcatalog/icons", "/usr/share/app-info/icons" };
	out[0] = 0;
	for (unsigned b = 0; b < LEN(bases) && !out[0]; b++) {
		char pat[PATH_MAX];
		if (file && *file) snprintf(pat, sizeof pat, "%s/*/64x64/%s", bases[b], file);
		else snprintf(pat, sizeof pat, "%s/*/64x64/%s_*.png", bases[b], pkg);
		glob_t g;
		if (glob(pat, 0, NULL, &g) == 0 && g.gl_pathc) snprintf(out, n, "%s", g.gl_pathv[0]);
		globfree(&g);
	}
	if (!out[0]) snprintf(out, n, "%s", "package-x-generic");
}

/* 一次查多個套件是否已安裝（apt 或 dnf） */
static void check_installed(Item *v, int n)
{
	if (!n) return;
	const char *names[256];
	int ok[256];
	for (int i = 0; i < n && i < 256; i++) names[i] = v[i].pkg;
	pm_pkg_check(names, n < 256 ? n : 256, ok);
	for (int i = 0; i < n && i < 256; i++) v[i].installed = ok[i];
}

static void load_featured(void)
{
	for (unsigned i = 0; i < LEN(featured); i++) {
		Item *it = &feat[i];
		snprintf(it->pkg, sizeof it->pkg, "%s", featured[i].pkg);
		snprintf(it->name, sizeof it->name, "%s", _(featured[i].name));
		snprintf(it->summary, sizeof it->summary, "%s", _(featured[i].desc));
		find_icon(it->pkg, NULL, it->icon, sizeof it->icon);
	}
	check_installed(feat, LEN(featured));
}

/* 只允許套件名稱用到的字元，避免把奇怪的字串交給 shell */
static int safe_word(const char *s)
{
	for (; *s; s++)
		if (!isalnum((unsigned char)*s) && !strchr("+-._ ", *s) && !((unsigned char)*s & 0x80)) return 0;
	return 1;
}

static void search(void)
{
	nfound = 0;
	searched = 1;
	snprintf(last_query, sizeof last_query, "%s", query);
	if (!query[0]) return;
	/* 先找推薦清單（中文關鍵字） */
	for (unsigned i = 0; i < LEN(featured) && nfound < (int)LEN(found); i++)
		if (strcasestr(featured[i].keywords, query) || strcasestr(_(featured[i].name), query) ||
		    strcasestr(featured[i].pkg, query) || strcasestr(_(featured[i].desc), query))
			found[nfound++] = feat[i];
	/* 再查 AppStream */
	if (!safe_word(query)) return;
	char cmd[300];
	snprintf(cmd, sizeof cmd, "appstreamcli search '%s'", query);
	char *t = pm_run(cmd);
	char *save = NULL;
	Item cur = { 0 };
	int app = 0;
	for (char *l = t ? strtok_r(t, "\n", &save) : NULL;; l = strtok_r(NULL, "\n", &save)) {
		if (!l || !strcmp(l, "---")) {
			/* 一筆結束：只收應用程式，而且不重複 */
			if (app && cur.pkg[0] && nfound < (int)LEN(found)) {
				int dup = 0;
				for (int i = 0; i < nfound; i++) if (!strcmp(found[i].pkg, cur.pkg)) dup = 1;
				if (!dup) {
					find_icon(cur.pkg, cur.icon[0] ? cur.icon : NULL, cur.icon, sizeof cur.icon);
					found[nfound++] = cur;
				}
			}
			memset(&cur, 0, sizeof cur);
			app = 0;
			if (!l) break;
			continue;
		}
		if (!strncmp(l, "Identifier: ", 12)) app = strstr(l, "[desktop-application]") != NULL;
		else if (!strncmp(l, "Name: ", 6)) snprintf(cur.name, sizeof cur.name, "%s", l + 6);
		else if (!strncmp(l, "Summary: ", 9)) snprintf(cur.summary, sizeof cur.summary, "%s", l + 9);
		else if (!strncmp(l, "Package: ", 9)) snprintf(cur.pkg, sizeof cur.pkg, "%s", l + 9);
		else if (!strncmp(l, "Icon: ", 6)) snprintf(cur.icon, sizeof cur.icon, "%s", l + 6);
	}
	free(t);
	check_installed(found, nfound);
}

static void load_installed(void)
{
	ninst = 0;
	inst_loaded = 1;
	pm_apps_free();
	int n;
	PmApp *a = pm_apps(&n);
	/* 找出每個 .desktop 屬於哪個套件（dpkg -S 或 rpm 一次查完）；snap 看檔名 */
	const char **paths = malloc(sizeof *paths * (size_t)(n ? n : 1));
	int np = 0;
	const char *home = getenv("HOME") ? getenv("HOME") : "/nonexistent";
	for (int i = 0; i < n && ninst < (int)LEN(inst); i++) {
		/* 使用者自己建立的捷徑（家目錄裡的）不是套件，略過 */
		if (a[i].hidden || !strncmp(a[i].path, home, strlen(home))) continue;
		Item *it = &inst[ninst++];
		memset(it, 0, sizeof *it);
		snprintf(it->name, sizeof it->name, "%s", a[i].name);
		snprintf(it->summary, sizeof it->summary, "%s", a[i].comment ? a[i].comment : a[i].generic ? a[i].generic : "");
		snprintf(it->icon, sizeof it->icon, "%s", a[i].icon ? a[i].icon : "application-x-executable");
		it->installed = 1;
		if (strstr(a[i].path, "/snapd/")) {
			snprintf(it->pkg, sizeof it->pkg, "snap:%.*s", (int)strcspn(a[i].id, "_"), a[i].id);
		} else if (paths) {
			paths[np++] = a[i].path;
			snprintf(it->pkg, sizeof it->pkg, "?%s", a[i].path);   /* 暫存路徑，等等換成套件名稱 */
		}
	}
	char *t = np ? pm_pkg_owners(paths, np) : NULL;
	free(paths);
	for (int i = 0; i < ninst; i++) {
		if (inst[i].pkg[0] != '?') continue;
		char key[PATH_MAX + 2];
		snprintf(key, sizeof key, "%s\t", inst[i].pkg + 1);
		inst[i].pkg[0] = 0;
		for (char *hit = t ? strstr(t, key) : NULL; hit; hit = strstr(hit + 1, key)) {
			if (hit != t && hit[-1] != '\n') continue;
			char *pkg = hit + strlen(key);
			snprintf(inst[i].pkg, sizeof inst[i].pkg, "%.*s", (int)strcspn(pkg, "\n"), pkg);
			break;
		}
	}
	free(t);
}

static void load_updates(void)
{
	nupd = 0;
	upd_loaded = 1;
	char *t = pm_pkg_upgradable(), *save = NULL;
	for (char *l = t ? strtok_r(t, "\n", &save) : NULL; l && nupd < (int)LEN(upd); l = strtok_r(NULL, "\n", &save)) {
		/* 名稱<Tab>新版本 */
		char *tab = strchr(l, '\t');
		if (!tab) continue;
		Item *it = &upd[nupd++];
		memset(it, 0, sizeof *it);
		snprintf(it->pkg, sizeof it->pkg, "%.*s", (int)(tab - l), l);
		strcpy(it->name, it->pkg);   /* pkg 比 name 短，不會溢位 */
		snprintf(it->summary, sizeof it->summary, "→ %s", tab + 1);
		snprintf(it->icon, sizeof it->icon, "%s", "package-x-generic");
	}
	free(t);
}

/* ------------------------------------------------------------------ */
/* 安裝 / 移除 / 更新                                                  */
/* ------------------------------------------------------------------ */

static int has_polkit_agent(void)
{
	static const char *agents[] = { "pomelo-polkit", "polkit-gnome-au", "lxpolkit", "lxqt-policykit-", "polkit-kde-auth",
	                                "polkit-mate-aut", "gnome-shell", "xfce-polkit" };
	DIR *d = opendir("/proc");
	struct dirent *e;
	int found_agent = 0;
	while (d && (e = readdir(d)) && !found_agent) {
		if (!isdigit((unsigned char)e->d_name[0])) continue;
		char p[64], c[32] = "";
		snprintf(p, sizeof p, "/proc/%s/comm", e->d_name);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		if (fgets(c, sizeof c, f)) c[strcspn(c, "\n")] = 0;
		fclose(f);
		for (unsigned i = 0; i < LEN(agents); i++) if (!strcmp(c, agents[i])) found_agent = 1;
	}
	if (d) closedir(d);
	return found_agent;
}

/* 執行需要管理員權限的指令（argv 不經過 shell） */
static void run_admin(char *const argv[], const char *title)
{
	if (job > 0) return;
	snprintf(job_title, sizeof job_title, "%s", title);
	job_line[0] = status[0] = 0;
	if (!has_polkit_agent()) {
		/* 沒有密碼視窗可用：開終端機跑 sudo */
		char cmd[2048] = "sudo";
		for (int i = 0; argv[i]; i++) { strcat(cmd, " "); strcat(cmd, argv[i]); }
		strcat(cmd, "; echo; echo '");
		strcat(cmd, _("完成，按 Enter 關閉這個視窗"));
		strcat(cmd, "'; read x");
		if (fork() == 0) {
			if (dpy) close(ConnectionNumber(dpy));   /* 原生 Wayland（pm_ui_native）時沒有 X 連線 */
			setsid();
			execlp("pomelo-terminal", "pomelo-terminal", "-t", title, "-e", "sh", "-c", cmd, (char *)NULL);
			_exit(127);
		}
		snprintf(status, sizeof status, "%s", _("已在終端機中執行，請在那裡輸入密碼。"));
		return;
	}
	int fds[2];
	if (pipe(fds)) return;
	signal(SIGCHLD, SIG_DFL);   /* 需要 waitpid 取得結果 */
	job = fork();
	if (job == 0) {
		dup2(fds[1], 1);
		dup2(fds[1], 2);
		close(fds[0]);
		if (dpy) close(ConnectionNumber(dpy));   /* 原生 Wayland（pm_ui_native）時沒有 X 連線 */
		char *full[32] = { "pkexec", "env", "DEBIAN_FRONTEND=noninteractive", "LC_ALL=C" };
		int k = 4;
		for (int i = 0; argv[i] && k < 31; i++) full[k++] = argv[i];
		full[k] = NULL;
		execvp("pkexec", full);
		_exit(127);
	}
	close(fds[1]);
	job_fd = fds[0];
	fcntl(job_fd, F_SETFL, O_NONBLOCK);
	job_len = 0;
}

static char act_pkg[160], act_name[160];

static void do_install(const Arg *a)
{
	(void)a;
	char title[300];
	snprintf(title, sizeof title, _("正在安裝「%s」…"), act_name);
	static char *argv[12];
	const char *p = act_pkg;
	if (pm_pkg_argv("install", &p, 1, argv, 12)) run_admin(argv, title);
	else snprintf(status, sizeof status, "%s", _("這個系統沒有這個套件"));
}

static void do_remove(const Arg *a)
{
	(void)a;
	char title[300];
	snprintf(title, sizeof title, _("正在移除「%s」…"), act_name);
	if (!strncmp(act_pkg, "snap:", 5)) {
		char *argv[] = { "snap", "remove", act_pkg + 5, NULL };
		run_admin(argv, title);
	} else {
		static char *argv[12];
		const char *p = act_pkg;
		if (pm_pkg_argv("remove", &p, 1, argv, 12)) run_admin(argv, title);
	}
}

static void do_open(const Arg *a)
{
	(void)a;
	int n;
	PmApp *v = pm_apps(&n);
	for (int i = 0; i < n; i++)
		if (!strcmp(v[i].name, act_name)) { pm_app_launch(&v[i]); return; }
}

static void item_menu(PmUI *u, Item *it)
{
	snprintf(act_pkg, sizeof act_pkg, "%s", it->pkg);
	snprintf(act_name, sizeof act_name, "%s", it->name);
	if (!it->pkg[0] || job > 0) return;
	static char l1[256], l2[256];
	MenuItem m[4];
	int k = 0;
	if (it->installed) {
		if (tab == 1) m[k++] = (MenuItem){ _("打開"), do_open, {0} };
		snprintf(l2, sizeof l2, _("移除「%s」…"), it->name);
		m[k++] = (MenuItem){ l2, do_remove, {0} };
	} else {
		snprintf(l1, sizeof l1, _("安裝「%s」"), it->name);
		m[k++] = (MenuItem){ l1, do_install, {0} };
	}
	m[k++] = (MenuItem){ NULL, NULL, {0} };
	m[k++] = (MenuItem){ _("取消"), NULL, {0} };
	pm_ui_menu(u, m, k);
}

static void tick(PmUI *u)
{
	if (job <= 0) { while (waitpid(-1, NULL, WNOHANG) > 0); return; }
	ssize_t k;
	while ((k = read(job_fd, job_out + job_len, sizeof job_out - job_len - 1)) > 0) {
		job_len += (int)k;
		if (job_len > (int)sizeof job_out - 512) {   /* 只留最後一段 */
			memmove(job_out, job_out + job_len - 1024, 1024);
			job_len = 1024;
		}
	}
	job_out[job_len] = 0;
	/* 最後一行有內容的輸出當作進度 */
	char *end = job_out + job_len;
	while (end > job_out && (end[-1] == '\n' || end[-1] == '\r')) end--;
	char *start = end;
	while (start > job_out && start[-1] != '\n' && start[-1] != '\r') start--;
	snprintf(job_line, sizeof job_line, "%.*s", (int)(end - start), start);
	int st;
	if (waitpid(job, &st, WNOHANG) == job) {
		int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
		int cancelled = WIFEXITED(st) && (WEXITSTATUS(st) == 126 || WEXITSTATUS(st) == 127);
		snprintf(status, sizeof status, "%s", ok ? _("完成") : cancelled ? _("已取消（沒有輸入密碼）") : job_line[0] ? job_line : _("失敗"));
		close(job_fd);
		job_fd = -1;
		job = 0;
		job_title[0] = 0;
		/* 重新整理狀態 */
		check_installed(feat, LEN(featured));
		if (nfound) check_installed(found, nfound);
		if (inst_loaded) load_installed();
		if (upd_loaded) load_updates();
	}
	pm_ui_redraw(u);
}

/* ------------------------------------------------------------------ */
/* 畫面                                                                */
/* ------------------------------------------------------------------ */

static void list(PmUI *u, Item *v, int n)
{
	for (int i = 0; i < n; i++)
		if (pm_ui_item(u, v[i].icon, v[i].name, v[i].summary[0] ? v[i].summary : v[i].pkg,
		               v[i].installed ? _("已安裝") : _("取得"), 0))
			item_menu(u, &v[i]);
}

static void build(PmUI *u)
{
	pm_ui_title(u, _("軟體中心"), NULL);
	pm_ui_group(u, NULL);
	int otab = tab;
	pm_ui_segment(u, NULL, tabs, LEN(tabs), &tab);
	if (tab != otab) {
		if (tab == 1 && !inst_loaded) load_installed();
		if (tab == 2 && !upd_loaded) load_updates();
	}
	if (tab == 0) {
		if (pm_ui_entry(u, _("搜尋軟體"), query, sizeof query, 0) || (!query[0] && searched)) {
			if (strcmp(query, last_query) || !query[0]) search();
			if (!query[0]) searched = 0;
		}
	}
	pm_ui_end(u);

	if (job > 0 || status[0]) {
		pm_ui_group(u, NULL);
		pm_ui_info(u, job > 0 ? job_title : _("上一個工作"), job > 0 ? job_line : status);
		pm_ui_end(u);
	}

	if (tab == 0) {
		if (searched && query[0]) {
			pm_ui_group(u, _("搜尋結果"));
			list(u, found, nfound);
			if (!nfound) pm_ui_info(u, _("找不到符合的軟體"), NULL);
			pm_ui_end(u);
		} else {
			for (unsigned c = 0; c < LEN(cats); c++) {
				pm_ui_group(u, cats[c]);
				for (unsigned i = 0; i < LEN(featured); i++)
					if (!strcmp(featured[i].cat, cats[c])) list(u, &feat[i], 1);
				pm_ui_end(u);
			}
			pm_ui_note(u, _("輸入英文名稱可以搜尋整個軟體庫，例如 chrome、zoom、python。"));
		}
	} else if (tab == 1) {
		pm_ui_group(u, NULL);
		list(u, inst, ninst);
		pm_ui_end(u);
	} else {
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, nupd ? _("有可用的更新") : _("系統已是最新"), _("檢查更新")) && job <= 0) {
			static char *argv[8];
			if (pm_pkg_argv("refresh", NULL, 0, argv, 8)) run_admin(argv, _("正在檢查更新…"));
		}
		if (nupd && pm_ui_button(u, NULL, _("全部更新")) && job <= 0) {
			static char *argv[8];
			if (pm_pkg_argv("upgrade", NULL, 0, argv, 8)) run_admin(argv, _("正在安裝更新…"));
		}
		pm_ui_end(u);
		if (nupd) {
			pm_ui_group(u, NULL);
			for (int i = 0; i < nupd; i++) pm_ui_item(u, upd[i].icon, upd[i].name, upd[i].summary, NULL, 0);
			pm_ui_end(u);
		}
	}
}

static cairo_surface_t *icon(int size)
{
	/* 程式圖示：購物袋 */
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	pm_rrect(cr, 10, 10, 108, 108, 26, 26);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 10, 0, 118);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.20, 0.68, 1.0);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.04, 0.42, 0.90);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	cairo_set_source_rgb(cr, 1, 1, 1);
	pm_rrect(cr, 34, 48, 60, 50, 8, 8);
	cairo_fill(cr);
	cairo_set_line_width(cr, 6);
	cairo_arc(cr, 64, 50, 15, M_PI, 2 * M_PI);
	cairo_stroke(cr);
	cairo_set_source_rgb(cr, 0.07, 0.50, 0.95);
	cairo_set_line_width(cr, 5);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_move_to(cr, 64, 60); cairo_line_to(cr, 64, 84);
	cairo_move_to(cr, 54, 75); cairo_line_to(cr, 64, 85); cairo_line_to(cr, 74, 75);
	cairo_stroke(cr);
	cairo_destroy(cr);
	return s;
}

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	setlocale(LC_ALL, "");
	pm_conf_load();
	load_featured();
	if (argc > 1 && !strcmp(argv[1], "--updates")) { tab = 2; load_updates(); }   /* 系統設定的「軟體更新」 */
	else if (argc > 1) { snprintf(query, sizeof query, "%s", argv[1]); search(); }
	pm_ui_native = 1;   /* build() 裡沒有直接呼叫 X：Wayland 工作階段直接當原生程式 */
	return pm_ui_run(_("軟體中心"), "pomelo-software", 720, 760, build, tick, 300, icon);
}
