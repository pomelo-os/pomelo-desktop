/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hostdoc.c — 小柚的「主機醫生處理」：檢查主機狀態、修正登入問題、修正電腦變慢（由 pomelo-assistant.c 直接 #include）
 *
 * 流程：診斷（host_doctor，唯讀）→ 白話說明發現，每個發現下面緊跟建議 → 列出「處理方案」（編號）→ 使用者說「處理 1」
 * → host_fix：先跳確認視窗，使用者按下才執行 → 執行後重新檢查，回報這一項有沒有好。小柚不能代替使用者確認。
 *
 * 接上現有的東西，不重做：libpomelo 的體檢（pm_check_run，pomelo-check.h，八類）已經會產生「修正動作」（fix／fix_arg）與說明，
 * 這裡只是把它們編號、先確認再執行；登入問題、記憶體大戶、開機自動啟動太多這幾項體檢沒有，由這個檔案自己檢查。
 *
 * 安全（寫死的白名單，模型只能給「主題」與「方案編號」，不能給指令、路徑或程序編號）：
 *  - 只能執行這份診斷自己列出來的方案；方案過了 30 分鐘就作廢，要重新診斷。
 *  - 修正動作白名單：改成平衡模式、縮減系統日誌、開啟自動校時、重新啟動「非系統核心」的服務、結束「你自己的」程序、
 *    把壞掉的 .Xauthority／.ICEauthority 改名（不刪除）、修家目錄權限、把被 root 占走的家目錄或設定資料夾還給你、
 *    解除登入失敗鎖定、停用開機自動啟動的項目（可還原）、開啟 Pomelo 自己的工具。
 *  - 不做：刪使用者的檔案、改密碼、動 /etc/shadow、結束別人的程序、強制結束（只送正常結束 SIGTERM）、動防火牆、
 *    動 docker／容器、動登入管理員與合成器、重新啟動系統核心服務。
 *  - 要 root 的一律 pkexec（密碼視窗是 pomelo-polkit 或系統的 polkit 代理）；沒有密碼視窗時不動手，只告訴使用者指令。
 *  - 程序名稱等是「資料」不是指令：只留可顯示字元、長度有限，附上說明。
 * 測試：POMELO_DOCTOR_ROOT（假的根目錄：/proc、/etc、/var 都從那裡讀）、POMELO_CHECK_ROOT（體檢用）；設了假根目錄就絕不執行
 * 需要 root 的動作與結束程序；POMELO_HOSTDOC_TEST_YES=1（只在假根目錄時有效）讓確認視窗自動按「確定」，
 * 用 pomelo-assistant --hostdoc-test 主題 [方案編號…] 跑。 */

enum { HD_STATUS, HD_LOGIN, HD_SLOW };
#define HD_MAXF 48
#define HD_MAXP 24

typedef struct { int level; char key[48], title[200], detail[520], advice[420]; } HdFind;
typedef struct {
	char kind;                 /* 'c' 體檢的修正、'k' 結束程序、'x' 驗證檔改名、'm' 家目錄權限、'o' 還給你（chown）、'f' 解除鎖定、'a' 停用自動啟動、'n' 開啟 Pomelo 的工具 */
	int find, cat, admin, done;
	char label[96], desc[700], list[700], arg[300], key[48], comm[40];
	int pid;
	PmCheck pc;
} HdProp;
typedef struct { HdFind f[HD_MAXF]; int nf; HdProp p[HD_MAXP]; int np; int topic; long at; int skipped_admin; } HdCtx;

static HdCtx hd_ctx;
static pthread_mutex_t hd_lock = PTHREAD_MUTEX_INITIALIZER;

static void confirm_yes(void);
static const char *confirm_kind, *confirm_a, *confirm_b;
static int confirm_action(const char *kind, const char *a, const char *b);
static const char *tilde(const char *path);

/* ---- 假根目錄與小工具 ---- */

static const char *hd_root(void) { const char *r = getenv("POMELO_DOCTOR_ROOT"); return r && *r ? r : ""; }
static int hd_fixture(void) { return hd_root()[0] != 0 || (getenv("POMELO_CHECK_ROOT") && *getenv("POMELO_CHECK_ROOT")); }
static const char *hd_path(char *out, size_t n, const char *p) { snprintf(out, n, "%s%s", hd_root(), p); return out; }
static uid_t hd_uid(void)
{
	const char *u = getenv("POMELO_HOSTDOC_UID");   /* 只有測試用：假裝是別的帳號，才測得到「家目錄不是你的」 */
	return hd_root()[0] && u ? (uid_t)atoi(u) : getuid();
}

static char *hd_slurp(const char *path, size_t max)
{
	FILE *f = fopen(path, "r");
	if (!f) return NULL;
	char *b = malloc(max + 1);
	size_t n = fread(b, 1, max, f);
	fclose(f);
	b[n] = 0;
	return b;
}

/* 程序名稱之類來自系統的字串：只留可顯示的 ASCII 與 UTF-8 文字，不留控制字元，長度有限（資料，不是指令） */
static void hd_clean(char *out, size_t n, const char *in)
{
	size_t o = 0;
	for (const unsigned char *c = (const unsigned char *)in; *c && o + 1 < n && o < 40; c++)
		out[o++] = *c < 0x20 || *c == 0x7f || *c == '"' || *c == '\'' || *c == '`' || *c == '\\' ? '?' : (char)*c;
	/* 不要切在中文字中間 */
	while (o && ((unsigned char)out[o - 1] & 0xc0) == 0x80) o--;
	if (o && ((unsigned char)out[o - 1] & 0xc0) == 0xc0) o--;
	out[o] = 0;
}

static int hd_fmt_size(char *out, size_t n, double kb)
{
	if (kb >= 1048576) return snprintf(out, n, "%.1f GB", kb / 1048576);
	if (kb >= 1024) return snprintf(out, n, "%.0f MB", kb / 1024);
	return snprintf(out, n, "%.0f KB", kb);
}

static int hd_find(HdCtx *x, int level, const char *key, const char *title, const char *detail, const char *advice)
{
	if (x->nf >= HD_MAXF) return -1;
	HdFind *f = &x->f[x->nf];
	memset(f, 0, sizeof *f);
	f->level = level;
	snprintf(f->key, sizeof f->key, "%s", key);
	snprintf(f->title, sizeof f->title, "%s", title);
	snprintf(f->detail, sizeof f->detail, "%s", detail ? detail : "");
	snprintf(f->advice, sizeof f->advice, "%s", advice ? advice : "");
	return x->nf++;
}

static HdProp *hd_prop(HdCtx *x, int find, char kind, const char *label, const char *desc, int admin)
{
	if (find < 0 || x->np >= HD_MAXP) return NULL;
	HdProp *p = &x->p[x->np++];
	memset(p, 0, sizeof *p);
	p->kind = kind; p->find = find; p->cat = -1; p->admin = admin;
	snprintf(p->label, sizeof p->label, "%s", label);
	snprintf(p->desc, sizeof p->desc, "%s", desc);
	char kc[48];
	memcpy(kc, x->f[find].key, sizeof kc);
	snprintf(p->key, sizeof p->key, "%s", kc);
	return p;
}

/* ---- 登入問題（體檢沒有的，自己查）---- */

static const char *hd_home(void) { const char *h = getenv("HOME"); return h && h[0] == '/' && strlen(h) > 1 ? h : NULL; }

/* 家目錄真的是這個帳號的家（passwd 裡的家目錄跟 $HOME 是同一個地方）才准用 pkexec 動它：不是的話寧可不動 */
static int hd_home_is_mine(const char *home)
{
	if (hd_fixture()) return 1;
	struct passwd *pw = getpwuid(getuid());
	char a[PATH_MAX], b[PATH_MAX];
	if (!pw || !pw->pw_dir || !realpath(home, a) || !realpath(pw->pw_dir, b) || strcmp(a, b)) return 0;
	return getuid() != 0 && strcmp(a, "/") && strncmp(a, "/etc", 4) && strncmp(a, "/usr", 4) && strncmp(a, "/var", 4) && strncmp(a, "/boot", 5);
}

static void hd_login_own(HdCtx *x)
{
	const char *home = hd_home();
	char t[200], d[520], p[PATH_MAX];
	uid_t me = hd_uid();
	struct stat st;
	char hh[PATH_MAX];
	snprintf(hh, sizeof hh, "%s", home ? home : "");
	if (!home || stat(home, &st) || !S_ISDIR(st.st_mode)) {
		hd_find(x, PM_CHK_BAD, "login.home.missing", _("找不到你的家目錄"),
		        _("登入後桌面需要家目錄來放設定與暫存檔，找不到它就會登入失敗、或登入後一片黑又回到登入畫面。"),
		        _("請管理員確認家目錄還在、有沒有被改名或沒有掛載（外接硬碟或網路磁碟）。這個我沒辦法自動修。"));
	} else {
		int own_bad = st.st_uid != me;
		int mode_bad = !own_bad && (st.st_mode & 0700) != 0700;
		int wr = !own_bad && (st.st_mode & 0022);
		const char *th = tilde(home);
		if (own_bad) {
			int f = hd_find(x, PM_CHK_BAD, "login.home.owner", _("家目錄不是你的帳號擁有"),
			                _("家目錄的擁有者不是你，桌面存不進設定與暫存檔，常見的結果是登入後黑畫面或馬上回到登入畫面（例如用管理員身分複製、還原家目錄之後）。"),
			                _("把家目錄還給你的帳號就好，裡面的檔案不會被刪。這要管理員權限。"));
			if (hd_home_is_mine(home)) {
				HdProp *pr = hd_prop(x, f, 'o', _("把家目錄還給你的帳號"), _("會把家目錄和裡面的檔案的擁有者改成你的帳號（只改擁有者，不刪、不改內容）。"), 1);
				if (pr) { snprintf(pr->arg, sizeof pr->arg, "%s", hh); snprintf(pr->list, sizeof pr->list, _("%s（你的家目錄）"), th); }
			}
		}
		if (mode_bad) {
			int f = hd_find(x, PM_CHK_BAD, "login.home.mode", _("家目錄的權限不對，你自己都進不去"),
			                _("家目錄的權限把你自己擋在外面，登入後桌面存取不到設定，會黑畫面或回到登入畫面。"),
			                _("把你自己的讀寫與進入權限補回來就好，不會動到裡面的檔案。"));
			HdProp *pr = hd_prop(x, f, 'm', _("補回家目錄的權限"), _("會把家目錄加上「你自己可以讀、寫、進入」的權限（chmod u+rwx），不動裡面的檔案。"), 0);
			if (pr) { snprintf(pr->arg, sizeof pr->arg, "%s", hh); snprintf(pr->list, sizeof pr->list, _("%s（你的家目錄）"), th); }
		} else if (wr) {
			int f = hd_find(x, PM_CHK_WARN, "login.home.writable", _("家目錄開放別人寫入"),
			                _("家目錄允許同群組或其他人寫入，SSH 會因此拒絕金鑰登入，也不安全。"),
			                _("拿掉別人的寫入權限即可，你的檔案不受影響。"));
			HdProp *pr = hd_prop(x, f, 'm', _("拿掉別人的寫入權限"), _("會把家目錄的「群組與其他人可寫入」權限拿掉（chmod go-w），不動裡面的檔案。"), 0);
			if (pr) { snprintf(pr->arg, sizeof pr->arg, "%s", hh); snprintf(pr->list, sizeof pr->list, _("%s（你的家目錄）"), th); }
		}

		/* 磁碟滿了：家目錄所在的磁碟沒空間，登入時寫不進任何東西 */
		struct statvfs v;
		double free_mb = -1;
		int inode_zero = 0;
		if (getenv("POMELO_HOSTDOC_FREE_MB") && hd_fixture()) free_mb = atof(getenv("POMELO_HOSTDOC_FREE_MB"));
		else if (!statvfs(home, &v) && v.f_blocks) { free_mb = (double)v.f_bavail * (double)v.f_frsize / 1048576.0; inode_zero = v.f_files > 0 && v.f_favail == 0; }
		if (free_mb >= 0 && (free_mb < 50 || inode_zero)) {
			if (inode_zero) snprintf(t, sizeof t, "%s", _("家目錄所在的磁碟用完了檔案數量（inode）"));
			else snprintf(t, sizeof t, _("家目錄所在的磁碟只剩 %.0f MB"), free_mb);
			int f = hd_find(x, PM_CHK_BAD, "login.disk.full", t,
			                _("磁碟滿了，登入時要寫的暫存檔與設定寫不進去，會登入失敗、黑畫面，或登入後馬上被踢出來。"),
			                _("先清出空間：到「儲存空間」看哪些東西最佔位置、清掉不要的。我不會自己刪你的檔案。"));
			HdProp *pr = hd_prop(x, f, 'n', _("開啟儲存空間清理"), _("會開啟「儲存空間」的清理畫面，由你決定要清掉什麼；小柚不會自己刪任何檔案。"), 0);
			if (pr) snprintf(pr->arg, sizeof pr->arg, "pomelo-storage --cleanup");
		}

		/* .Xauthority／.ICEauthority：擁有者不對或讀不了，圖形程式連不上顯示、登入後黑畫面 */
		static const char *const auth[] = { ".Xauthority", ".ICEauthority" };
		for (int i = 0; i < 2; i++) {
			snprintf(p, sizeof p, "%s/%s", home, auth[i]);
			struct stat as;
			if (lstat(p, &as)) continue;
			if (as.st_uid == me && (as.st_mode & S_IRUSR) && !(S_ISLNK(as.st_mode) && stat(p, &as))) continue;
			snprintf(t, sizeof t, _("登入驗證檔 %s 壞了或不是你的"), auth[i]);
			snprintf(d, sizeof d, "%s", _("這個檔案負責讓圖形程式連上畫面。擁有者不對（通常是用 sudo 開過圖形程式之後留下的）或讀不了時，登入後會黑畫面或程式打不開。"));
			char key[48];
			snprintf(key, sizeof key, "login.auth.%d", i);
			int f = hd_find(x, PM_CHK_BAD, key, t, d, _("把它改名收起來就好（不刪除），下次登入會自動重新產生一份新的。"));
			HdProp *pr = hd_prop(x, f, 'x', _("把它改名收起來"), _("會把這個檔案改名成「原名.pomelo-備份-時間」放在原地（不刪除），登入時系統會自動產生新的。"), 0);
			if (pr) { snprintf(pr->arg, sizeof pr->arg, "%s", p); snprintf(pr->list, sizeof pr->list, "~/%s", auth[i]); }
		}

		/* 設定、快取資料夾被 root 占走（家目錄本身沒問題時才查）：桌面存不進設定，登入後常常馬上掉回登入畫面 */
		if (!own_bad) {
			static const char *const dirs[] = { ".config", ".cache", ".local" };
			char bad[PATH_MAX + 64] = "", ba[PATH_MAX * 3] = "";
			int nb = 0;
			for (int i = 0; i < 3; i++) {
				snprintf(p, sizeof p, "%s/%s", home, dirs[i]);
				struct stat ds;
				if (lstat(p, &ds) || S_ISLNK(ds.st_mode) || ds.st_uid == me) continue;
				snprintf(bad + strlen(bad), sizeof bad - strlen(bad), "%s~/%s", nb ? "、" : "", dirs[i]);
				snprintf(ba + strlen(ba), sizeof ba - strlen(ba), "%s%s", nb ? "\n" : "", p);
				nb++;
			}
			if (nb) {
				snprintf(t, sizeof t, _("%s 被別的帳號（多半是 root）占走了"), bad);
				int f = hd_find(x, PM_CHK_BAD, "login.dot.owner", t,
				                _("桌面登入時要把設定與暫存檔寫進這些資料夾；擁有者不是你就寫不進去，常見的結果是登入後黑畫面或馬上回到登入畫面。通常是用 sudo 開過圖形程式造成的。"),
				                _("把這些資料夾還給你的帳號就好，裡面的檔案不會被刪。這要管理員權限。"));
				if (hd_home_is_mine(home)) {
					HdProp *pr = hd_prop(x, f, 'o', _("把這些資料夾還給你的帳號"), _("會把這些資料夾和裡面的檔案的擁有者改成你的帳號（只改擁有者，不刪、不改內容）。"), 1);
					if (pr) { snprintf(pr->arg, sizeof pr->arg, "%s", ba); snprintf(pr->list, sizeof pr->list, "%s", bad); }
				}
			}
		}

		/* 登入時會跑的設定檔裡有 exit：一登入就被結束 */
		static const char *const rc[] = { ".profile", ".bash_profile", ".xprofile", ".xsession" };
		for (int i = 0; i < 4; i++) {
			snprintf(p, sizeof p, "%s/%s", home, rc[i]);
			char *tx = hd_slurp(p, 65536);
			if (!tx) continue;
			int hit = 0;
			for (char *l = strtok(tx, "\n"); l && !hit; l = strtok(NULL, "\n")) {
				while (*l == ' ' || *l == '\t') l++;
				if (!strncmp(l, "exit", 4) && (!l[4] || l[4] == ' ' || l[4] == ';' || l[4] == '\t')) hit = 1;
			}
			free(tx);
			if (!hit) continue;
			snprintf(t, sizeof t, _("~/%s 裡有一行直接 exit"), rc[i]);
			char key[48];
			snprintf(key, sizeof key, "login.rc.%d", i);
			hd_find(x, PM_CHK_WARN, key, t, _("登入時會執行這個檔案，裡面的 exit 會讓登入程序一開始就結束，看起來像登入後馬上被登出。"),
			        _("這是你自己的設定檔，我不會改。請用文字編輯器打開它，把那一行拿掉或加上條件；或先把檔案改名試試看。"));
		}
	}

	/* 系統層：全部是唯讀檢查，查到了也只能說明（要管理員處理） */
	char sp[PATH_MAX];
	if (!access(hd_path(sp, sizeof sp, "/etc/nologin"), F_OK) && me != 0)
		hd_find(x, PM_CHK_BAD, "login.nologin", _("系統放了 /etc/nologin，一般帳號不能登入"),
		        _("這個檔案存在時，除了管理員以外的帳號都不能登入。系統維護或剛開機的時候會暫時出現，開機完成後應該自己消失。"),
		        _("如果開機很久了還在，請管理員確認為什麼有人放這個檔案，再決定能不能移除。這個我不自動處理。"));
	struct passwd *pw = hd_fixture() ? NULL : getpwuid(getuid());
	char shell[200] = "";
	{
		char *pt = hd_slurp(hd_path(sp, sizeof sp, "/etc/passwd"), 262144);
		if (pt) {
			char want[16];
			snprintf(want, sizeof want, "%u", (unsigned)me);
			for (char *l = strtok(pt, "\n"); l; l = strtok(NULL, "\n")) {
				char *f[8] = { 0 };
				int k = 0;
				for (char *c = l; k < 7; k++) { f[k] = c; char *e = strchr(c, ':'); if (!e) { k++; break; } *e = 0; c = e + 1; }
				if (k >= 7 && f[2] && !strcmp(f[2], want)) { snprintf(shell, sizeof shell, "%s", f[6]); break; }
			}
			free(pt);
		}
	}
	(void)pw;
	if (shell[0]) {
		char *base = strrchr(shell, '/');
		int nologin = base && (!strcmp(base + 1, "nologin") || !strcmp(base + 1, "false"));
		char sh2[PATH_MAX];
		int missing = !nologin && !hd_fixture() && access(shell, X_OK);
		(void)sh2;
		if (nologin || missing) {
			snprintf(t, sizeof t, nologin ? _("你的帳號的登入殼層是 %s，不允許登入") : _("你的帳號的登入殼層 %s 不存在或不能執行"), shell);
			hd_find(x, PM_CHK_BAD, "login.shell", t,
			        _("帳號資料裡的登入殼層不能用的話，輸入完密碼還是進不去，或登入後馬上結束。"),
			        _("要請管理員用 chsh 或 usermod 改成 /bin/bash 之類能用的殼層。這會改到帳號資料，我不自動處理。"));
		}
	}
	/* 登入管理員的 PAM 設定檔在不在（沒有的話所有人都登不進去） */
	if (!access(hd_path(sp, sizeof sp, "/etc/pam.d"), F_OK)) {
		char sp2[PATH_MAX];
		int dm = hd_fixture() ? !access(hd_path(sp2, sizeof sp2, "/usr/bin/pomelo-dm"), F_OK) : (pm_have("pomelo-dm") != 0);
		if (dm && access(hd_path(sp, sizeof sp, "/etc/pam.d/pomelo-dm"), F_OK))
			hd_find(x, PM_CHK_BAD, "login.pam", _("登入管理員的驗證設定檔 /etc/pam.d/pomelo-dm 不見了"),
			        _("沒有這個設定檔，登入畫面無法驗證任何人的密碼，輸入正確的密碼也會被拒絕。"),
			        _("需要管理員把 pomelo-dm 套件重新安裝，或從備份還原這個檔案。這個我不自動處理。"));
	}
	/* 連續輸入錯誤密碼被鎖住（faillock）：沒有 root 讀不到計數，所以讀得到才判斷，讀不到就提供「解除鎖定」讓使用者自己決定 */
	struct passwd *me_pw = getpwuid(getuid());
	char user[64] = "";
	if (me_pw && me_pw->pw_name) snprintf(user, sizeof user, "%s", me_pw->pw_name);
	if (hd_fixture() && getenv("POMELO_HOSTDOC_USER")) snprintf(user, sizeof user, "%s", getenv("POMELO_HOSTDOC_USER"));
	int user_ok = user[0] != 0;
	for (const char *c = user; *c; c++) if (!isalnum((unsigned char)*c) && !strchr("._-", *c)) user_ok = 0;
	if (user_ok && (pm_have("faillock") || hd_fixture())) {
		char fp[PATH_MAX];
		snprintf(sp, sizeof sp, "/var/run/faillock/%s", user);
		hd_path(fp, sizeof fp, sp);
		char *tx = hd_slurp(fp, 16384);
		int locked = 0;
		if (tx) {
			int nv = 0;
			for (char *l = strtok(tx, "\n"); l; l = strtok(NULL, "\n")) { size_t n = strlen(l); if (n > 2 && l[n - 1] == 'V' ) nv++; else if (strstr(l, " V")) nv++; }
			free(tx);
			locked = nv >= 3;
		}
		if (locked) {
			int f = hd_find(x, PM_CHK_BAD, "login.faillock", _("你的帳號因為連續輸入錯誤密碼被暫時鎖住"),
			                _("輸入錯誤的密碼太多次，系統會暫時鎖住帳號（通常十五分鐘後自己解開），這段時間輸入正確的密碼也會被拒絕。"),
			                _("可以先等一下，或現在就解除鎖定。解除鎖定只是把錯誤次數歸零，不會動到密碼。"));
			HdProp *pr = hd_prop(x, f, 'f', _("解除帳號鎖定"), _("會把你的帳號的「密碼輸入錯誤次數」歸零（faillock --reset），不會動密碼。"), 1);
			if (pr) snprintf(pr->arg, sizeof pr->arg, "%s", user);
		}
	}
}

/* ---- 變慢：自己查的部分（記憶體大戶、開機自動啟動）---- */

static int hd_protected(const char *comm)
{
	/* 結束了會讓桌面、登入、容器或遠端連線一起掛掉的，一律不碰（也不列成建議） */
	static const char *const pre[] = { "pomelo-compositor", "pomelo-dm", "pomelo-session", "pomelo-wm", "pomelo-panel", "pomelo-assistant", "pomelo-greeter",
		"pomelo-lock", "pomelo-polkit", "pomelo-notify", "Xorg", "Xwayland", "Xvfb", "systemd", "dbus", "sshd", "ssh", "pipewire", "wireplumber",
		"pulseaudio", "docker", "containerd", "k3s", "kubelet", "init", "login", "sudo", "pkexec", "polkit", "gdm", "lightdm", "sddm", "NetworkManager", NULL };
	for (int i = 0; pre[i]; i++) if (!strncmp(comm, pre[i], strlen(pre[i]))) return 1;
	return 0;
}

static void hd_slow_own(HdCtx *x)
{
	char sp[PATH_MAX], t[200], d[520];
	/* 記憶體與交換空間 */
	double mt = 0, ma = 0, st = 0, sf = 0;
	char *mi = hd_slurp(hd_path(sp, sizeof sp, "/proc/meminfo"), 8192);
	if (mi) {
		char *p;
		if ((p = strstr(mi, "MemTotal:"))) mt = atof(p + 9);
		if ((p = strstr(mi, "MemAvailable:"))) ma = atof(p + 13);
		if ((p = strstr(mi, "SwapTotal:"))) st = atof(p + 10);
		if ((p = strstr(mi, "SwapFree:"))) sf = atof(p + 9);
		free(mi);
	}
	int tight = mt > 0 && ma / mt < 0.25;
	int swapping = st > 0 && (st - sf) / st > 0.30;
	if (swapping && !tight) {
		char u[32];
		hd_fmt_size(u, sizeof u, st - sf);
		snprintf(t, sizeof t, _("交換空間（swap）用了 %s"), u);
		hd_find(x, PM_CHK_INFO, "slow.swap", t, _("記憶體不夠時系統會把資料暫放到硬碟，硬碟比記憶體慢很多，就會一卡一卡的。"),
		        _("關掉用不到的程式或瀏覽器分頁就會改善；常常這樣的話，加記憶體是最有效的辦法（這個我沒辦法用軟體解決）。"));
	}
	/* 自己的程序裡吃最多記憶體的（記憶體吃緊或交換空間用很多時才列） */
	if (tight || swapping) {
		struct { int pid; char comm[40]; double rss; } top[3] = { { 0 } };
		DIR *dp = opendir(hd_path(sp, sizeof sp, "/proc"));
		for (struct dirent *e; dp && (e = readdir(dp));) {
			if (!isdigit((unsigned char)e->d_name[0])) continue;
			int pid = atoi(e->d_name);
			char pp[PATH_MAX];
			snprintf(pp, sizeof pp, "%s/proc/%d", hd_root(), pid);
			struct stat s;
			if (pid <= 1 || stat(pp, &s) || s.st_uid != hd_uid()) continue;
			snprintf(pp, sizeof pp, "%s/proc/%d/comm", hd_root(), pid);
			char *cm = hd_slurp(pp, 64);
			if (!cm) continue;
			cm[strcspn(cm, "\n")] = 0;
			snprintf(pp, sizeof pp, "%s/proc/%d/status", hd_root(), pid);
			char *stt = hd_slurp(pp, 4096), *v = stt ? strstr(stt, "VmRSS:") : NULL;
			double rss = v ? atof(v + 6) : 0;
			free(stt);
			if (rss >= 500 * 1024 && rss >= mt * 0.08 && !hd_protected(cm) && pid != (int)getpid() && pid != (int)getppid()) {
				for (int k = 0; k < 3; k++)
					if (rss > top[k].rss) {
						memmove(&top[k + 1], &top[k], (size_t)(2 - k) * sizeof top[0]);
						top[k].pid = pid; top[k].rss = rss; hd_clean(top[k].comm, sizeof top[k].comm, cm);
						break;
					}
			}
			free(cm);
		}
		if (dp) closedir(dp);
		for (int k = 0; k < 3; k++) {
			if (!top[k].pid) continue;
			char u[32], key[48];
			hd_fmt_size(u, sizeof u, top[k].rss);
			snprintf(t, sizeof t, _("「%s」用了 %s 的記憶體"), top[k].comm, u);
			snprintf(key, sizeof key, "slow.mem.%d", top[k].pid);
			int f = hd_find(x, PM_CHK_WARN, key, t, _("這個程式是你自己開的，現在是吃記憶體最多的幾個之一。"),
			                _("如果你已經不需要它，可以請它結束來讓出記憶體。結束前請先存檔，沒存的內容會不見。"));
			snprintf(d, sizeof d, _("會請「%s」（編號 %d）正常結束（SIGTERM），不會強制。它還沒存檔的資料會遺失。"), top[k].comm, top[k].pid);
			HdProp *pr = hd_prop(x, f, 'k', _("結束這個程式"), d, 0);
			if (pr) { pr->pid = top[k].pid; snprintf(pr->comm, sizeof pr->comm, "%s", top[k].comm); snprintf(pr->list, sizeof pr->list, _("%s（%s，編號 %d）"), top[k].comm, u, top[k].pid); }
		}
	}
	/* 開機自動啟動的項目（跟 pomelo-session 一樣：使用者資料夾的同名檔蓋過系統的，Hidden=true 就是停用） */
	const char *home = hd_home();
	const char *cfg = hd_fixture() ? NULL : getenv("XDG_CONFIG_HOME");
	char udir[PATH_MAX], sdir[PATH_MAX];
	if (cfg && *cfg) snprintf(udir, sizeof udir, "%s/autostart", cfg);
	else snprintf(udir, sizeof udir, "%s/.config/autostart", home ? home : "/nonexistent");
	hd_path(sdir, sizeof sdir, "/etc/xdg/autostart");
	struct { char file[96], name[64], dir[PATH_MAX]; int user, hidden; } ent[96];
	int ne = 0;
	const char *dirs[2] = { udir, sdir };
	for (int di = 0; di < 2; di++) {
		DIR *dp = opendir(dirs[di]);
		for (struct dirent *e; dp && (e = readdir(dp));) {
			size_t l = strlen(e->d_name);
			if (l < 9 || strcmp(e->d_name + l - 8, ".desktop") || l >= sizeof ent[0].file) continue;
			int dup = 0;
			for (int i = 0; i < ne; i++) dup |= !strcmp(ent[i].file, e->d_name);
			if (dup || ne >= 96) continue;
			char fp[PATH_MAX];
			snprintf(fp, sizeof fp, "%s/%s", dirs[di], e->d_name);
			char *tx = hd_slurp(fp, 65536);
			if (!tx) continue;
			ent[ne].hidden = strstr(tx, "\nHidden=true") != NULL || !strncmp(tx, "Hidden=true", 11) || strstr(tx, "X-GNOME-Autostart-enabled=false") != NULL;
			char *nm = strstr(tx, "\nName=");
			if (nm) { char nb[96]; snprintf(nb, sizeof nb, "%.*s", (int)strcspn(nm + 6, "\n"), nm + 6); hd_clean(ent[ne].name, sizeof ent[ne].name, nb); } else snprintf(ent[ne].name, sizeof ent[ne].name, "%.*s", (int)l - 8, e->d_name);
			char *ex = strstr(tx, "\nExec=");
			int mine = ex && !strncmp(ex + 6, "pomelo-", 7);
			/* 跟 pomelo-session 一樣：OnlyShowIn 沒有 Pomelo、或 NotShowIn 有 Pomelo 的項目，在 Pomelo 裡根本不會啟動 */
			char *os = strstr(tx, "\nOnlyShowIn="), *ns = strstr(tx, "\nNotShowIn=");
			int na = 0;
			if (os) { size_t ol = strcspn(os + 1, "\n"); char sv = os[1 + ol]; os[1 + ol] = 0; na |= !strstr(os, "Pomelo"); os[1 + ol] = sv; }
			if (ns) { size_t nl = strcspn(ns + 1, "\n"); char sv = ns[1 + nl]; ns[1 + nl] = 0; na |= strstr(ns, "Pomelo") != NULL; ns[1 + nl] = sv; }
			free(tx);
			if (na) continue;
			snprintf(ent[ne].file, sizeof ent[ne].file, "%s", e->d_name);
			snprintf(ent[ne].dir, sizeof ent[ne].dir, "%s", dirs[di]);
			ent[ne].user = di == 0;
			if (mine || !strncmp(e->d_name, "pomelo-", 7) || strstr(e->d_name, "polkit") || strstr(e->d_name, "pipewire") || strstr(e->d_name, "notif")) ent[ne].hidden = 2;   /* 2＝系統必要的，不列、不建議 */
			ne++;
		}
		if (dp) closedir(dp);
	}
	for (int i = 0; i < ne; i++)   /* 依名稱排，每次診斷順序一樣（方案編號才穩定） */
		for (int j = i + 1; j < ne; j++)
			if (strcmp(ent[j].file, ent[i].file) < 0) { __typeof__(ent[0]) tmp = ent[i]; ent[i] = ent[j]; ent[j] = tmp; }
	int on = 0;
	for (int i = 0; i < ne; i++) on += ent[i].hidden == 0;
	if (on >= 10) {
		char names[600] = "";
		int shown = 0;
		for (int i = 0; i < ne && shown < 8; i++) if (ent[i].hidden == 0) snprintf(names + strlen(names), sizeof names - strlen(names), "%s%s", shown++ ? "、" : "", ent[i].name);
		snprintf(t, sizeof t, _("開機會自動啟動 %d 個程式"), on);
		snprintf(d, sizeof d, _("有：%s%s。每個都會佔用一點開機時間與記憶體，累積起來電腦就變慢。"), names, on > 8 ? _("…") : "");
		int f = hd_find(x, on >= 15 ? PM_CHK_WARN : PM_CHK_INFO, "slow.autostart", t, d,
		                _("不需要一登入就開的程式可以停用它的自動啟動（程式本身不會被移除，隨時可以還原）。"));
		int np = 0;
		for (int i = 0; i < ne && np < 6; i++) {
			if (ent[i].hidden) continue;
			char lb[96], ds[700];
			snprintf(lb, sizeof lb, _("停用「%s」的開機自動啟動"), ent[i].name);
			snprintf(ds, sizeof ds, _("會讓「%s」登入時不再自動啟動；程式沒有被移除。要還原時，到 ~/.config/autostart 把 %s 的「.pomelo-停用」副檔名拿掉（或刪掉它）。"), ent[i].name, ent[i].file);
			HdProp *pr = hd_prop(x, f, 'a', lb, ds, 0);
			if (!pr) break;
			snprintf(pr->arg, sizeof pr->arg, "%s", ent[i].file);
			snprintf(pr->list, sizeof pr->list, "%s", ent[i].name);
			pr->cat = ent[i].user;   /* 借用：1＝使用者自己的檔（改名），0＝系統的（寫一個蓋過它的檔） */
			np++;
		}
	}
}

/* ---- 體檢的項目轉成方案 ---- */

static int hd_unit_ok(const char *u)
{
	size_t n = strlen(u);
	if (n < 3 || n > 80) return 0;
	for (const char *c = u; *c; c++) if (!isalnum((unsigned char)*c) && !strchr("._-@:", *c)) return 0;
	static const char *const deny[] = { "pomelo-dm", "display-manager", "gdm", "lightdm", "sddm", "getty", "systemd-", "user@", "user-runtime-dir", "dbus", "polkit",
		"docker", "containerd", "k3s", "kubelet", "sshd", "ssh.", "NetworkManager", "pomelo-", NULL };
	for (int i = 0; deny[i]; i++) if (!strncmp(u, deny[i], strlen(deny[i]))) return 0;
	return 1;
}

static int hd_open_ok(const char *cmd)
{
	static const char *const ok[] = { "pomelo-storage", "pomelo-software", "pomelo-system", "pomelo-monitor", "pomelo-sound", "pomelo-network", "pomelo-backup", "pomelo-gpu", "pomelo-doctor", NULL };
	if (strpbrk(cmd, ";|&$`<>\n\\\"'()*?~")) return 0;
	for (int i = 0; ok[i]; i++) { size_t l = strlen(ok[i]); if (!strncmp(cmd, ok[i], l) && (!cmd[l] || cmd[l] == ' ')) return 1; }
	return 0;
}

static int hd_login_id(const char *id)
{
	return !strncmp(id, "sys.failed", 10) || !strncmp(id, "sys.restarts", 12) || !strncmp(id, "sys.disk_err", 12) || !strncmp(id, "sys.space", 9) ||
	       !strncmp(id, "sys.journal", 11) || !strncmp(id, "sys.logs", 8);
}

static void hd_from_checks(HdCtx *x, int cat, int topic)
{
	PmReport r;
	pm_check_run(cat, &r, 0);
	for (int i = 0; i < r.n; i++) {
		const PmCheck *c = &r.c[i];
		if (c->level == PM_CHK_SKIP || c->level == PM_CHK_OK) continue;
		if (topic == HD_LOGIN && !hd_login_id(c->id)) continue;
		if (topic == HD_SLOW && cat == PM_CHK_STABILITY && strncmp(c->id, "sys.space", 9) && strncmp(c->id, "sys.journal", 11) && strncmp(c->id, "sys.logs", 8) &&
		    strncmp(c->id, "sys.restarts", 12) && strncmp(c->id, "sys.failed", 10) && strncmp(c->id, "sys.disk_err", 12)) continue;
		if (topic == HD_SLOW && cat == PM_CHK_PERFORMANCE && !strcmp(c->id, "perf.zombie")) continue;
		if (c->level == PM_CHK_INFO && !c->fix[0] && topic != HD_STATUS) continue;
		/* 這一項有沒有可以執行的方案 */
		char kind = 0;
		char *argv[32], msg[1024];
		int admin = 0, n = 0;
		if (c->fix[0] && strncmp(c->fix, "sec.ufw", 7) && strncmp(c->fix, "sec.firewalld", 13) && strncmp(c->fix, "sec.pomelo_fw", 13) && strcmp(c->fix, "sec.home")) {
			n = pm_check_fix_argv(c, argv, 30, &admin, msg, sizeof msg);
			if (n > 0) {
				if (!strcmp(argv[0], "@open")) kind = n >= 2 && hd_open_ok(argv[1]) ? 'n' : 0;
				else if (!strcmp(c->fix, "perf.kill")) kind = 'k';
				else if (!strcmp(c->fix, "perf.balanced") || !strcmp(c->fix, "sys.vacuum") || !strcmp(c->fix, "sys.ntp")) kind = 'c';
				else if (!strcmp(c->fix, "svc.restart") && hd_unit_ok(c->fix_arg)) kind = 'c';
			}
		}
		/* 不能自動處理的：一定要有建議（體檢沒寫就用備用的「可能原因、可以試試」） */
		int f = hd_find(x, c->level, c->id, c->title, c->detail, c->advice[0] || kind ? c->advice : pm_check_hint(c));
		if (f < 0) break;
		if (!kind) continue;
		HdProp *pr = hd_prop(x, f, kind, c->fix_label[0] ? c->fix_label : c->title, msg[0] ? msg : c->fix_label, admin);
		if (!pr) continue;
		pr->cat = cat;
		pr->pc = *c;
		if (kind == 'n') snprintf(pr->arg, sizeof pr->arg, "%s", argv[1]);
		if (kind == 'k') {
			/* fix_arg 是「PID 名稱」：只留編號與乾淨的名稱，執行前還會再驗證一次 */
			int pid = atoi(c->fix_arg);
			const char *nm = strchr(c->fix_arg, ' ');
			char cl[40];
			hd_clean(cl, sizeof cl, nm ? nm + 1 : "");
			if (pid <= 1 || !cl[0] || hd_protected(cl)) { x->np--; continue; }
			pr->pid = pid;
			snprintf(pr->comm, sizeof pr->comm, "%s", cl);
			snprintf(pr->desc, sizeof pr->desc, _("會請「%s」（編號 %d）正常結束（SIGTERM），不會強制。它還沒存檔的資料會遺失。"), cl, pid);
			snprintf(pr->list, sizeof pr->list, _("%s（編號 %d）"), cl, pid);
		}
		if (kind == 'c') snprintf(pr->list, sizeof pr->list, "%.*s", 300, msg);
	}
	if (r.admin == 0 && cat == PM_CHK_SECURITY) x->skipped_admin = 1;
	pm_report_free(&r);
}

static void hd_run(HdCtx *x, int topic)
{
	memset(x, 0, sizeof *x);
	x->topic = topic;
	x->at = pm_now_ms();
	if (topic == HD_LOGIN) { hd_login_own(x); hd_from_checks(x, PM_CHK_STABILITY, topic); }
	else if (topic == HD_SLOW) { hd_from_checks(x, PM_CHK_PERFORMANCE, topic); hd_from_checks(x, PM_CHK_STABILITY, topic); hd_slow_own(x); }
	else {
		for (int c = 0; c < PM_CHK_NCAT; c++) hd_from_checks(x, c, topic);
		hd_login_own(x);
		hd_slow_own(x);
	}
}

/* ---- 診斷結果的文字 ---- */

static const char *hd_topic_name(int t) { return t == HD_LOGIN ? _("登入問題") : t == HD_SLOW ? _("電腦變慢") : _("主機狀態"); }

static void hd_text(Buf *b, const HdCtx *x)
{
	char line[1400];
	int bad = 0, warn = 0, info = 0;
	for (int i = 0; i < x->nf; i++) { bad += x->f[i].level == PM_CHK_BAD; warn += x->f[i].level == PM_CHK_WARN; info += x->f[i].level == PM_CHK_INFO; }
	if (!x->nf) snprintf(line, sizeof line, _("已檢查完成（%s）：沒有發現問題。\n"), hd_topic_name(x->topic));
	else {
		size_t o = (size_t)snprintf(line, sizeof line, _("已檢查完成（%s）："), hd_topic_name(x->topic));
		if (bad) o += (size_t)snprintf(line + o, sizeof line - o, _("%d 個需要處理"), bad);
		if (warn) o += (size_t)snprintf(line + o, sizeof line - o, "%s%s", bad ? "、" : "", "");
		if (warn) o += (size_t)snprintf(line + o, sizeof line - o, _("%d 個建議注意"), warn);
		if (info) o += (size_t)snprintf(line + o, sizeof line - o, "%s", bad || warn ? "、" : "");
		if (info) o += (size_t)snprintf(line + o, sizeof line - o, _("%d 個提醒"), info);
		snprintf(line + o, sizeof line - o, "。\n");
	}
	bstr(b, line);
	int n = 0;
	for (int lv = PM_CHK_BAD; lv >= PM_CHK_INFO; lv--)
		for (int i = 0; i < x->nf; i++) {
			const HdFind *f = &x->f[i];
			if (f->level != lv) continue;
			n++;
			snprintf(line, sizeof line, "\n%d. %s%s\n", n, lv == PM_CHK_BAD ? _("【需要處理】") : lv == PM_CHK_WARN ? _("【建議注意】") : _("【提醒】"), f->title);
			bstr(b, line);
			if (f->detail[0]) { snprintf(line, sizeof line, _("　發現：%.*s\n"), (int)strcspn(f->detail, "\n"), f->detail); bstr(b, line); }
			if (f->advice[0]) { snprintf(line, sizeof line, _("　建議：%.*s\n"), (int)strcspn(f->advice, "\n"), f->advice); bstr(b, line); }
			int hasp = 0;
			for (int k = 0; k < x->np; k++) if (x->p[k].find == i) hasp = 1;
			if (!f->advice[0]) bstr(b, _("　建議：可能原因請看上面的發現；可以試試先照說明調整，不確定的話請管理員協助。\n"));
			if (!hasp) bstr(b, _("　需要你自己處理：這一項我沒辦法在這台電腦上自動修正，請照上面的建議做。\n"));
			for (int k = 0; k < x->np; k++) {
				const HdProp *p = &x->p[k];
				if (p->find != i) continue;
				snprintf(line, sizeof line, _("　可以處理：方案 %d「%s」%s%s\n"), k + 1, p->label, p->admin ? _("（要輸入管理員密碼）") : "", p->done ? _("（已處理）") : "");
				bstr(b, line);
			}
		}
	if (x->np) bstr(b, _("\n要處理的話，請說「處理 1」（方案編號）或「全部處理」。每一項都會先跳出確認視窗，要你按「同意處理」才會做；我不會自己決定。\n只有上面列出方案編號的項目我才能處理；沒有方案編號的，各項下面寫了可能原因與建議，要你自己處理。安全類的發現（病毒、漏洞、入侵）我只查詢或幫你開對應的頁面，不代為處理。\n"));
	else if (x->nf) bstr(b, _("\n這些我沒辦法自動處理，請照上面的建議做；需要的話我可以幫你打開對應的工具。\n"));
	bstr(b, _("我能查的是軟體與設定面的問題；硬體故障（硬碟壞軌、記憶體或風扇壞掉）、需要重新開機才會好的事，我沒辦法在這裡修。\n"));
	if (x->skipped_admin) bstr(b, _("（有幾項要管理員權限才查得到，這次沒有查；可以到主機醫生的「體檢」按「也檢查需要管理員的項目」。）\n"));
	bstr(b, _("（程式與服務名稱是從系統讀到的資料，只用來顯示。）"));
}

static char *tool_host_doctor(const char *topic)
{
	int t = !topic || !*topic || !strcmp(topic, "status") ? HD_STATUS : !strcmp(topic, "login") ? HD_LOGIN : !strcmp(topic, "slow") ? HD_SLOW : -1;
	if (t < 0) return strdup(_("不認得的主題（可以用 status、login、slow）"));
	static HdCtx tmp;   /* 一次只做一件重的事：診斷要幾秒，上鎖避免兩個一起跑 */
	pthread_mutex_lock(&hd_lock);
	hd_run(&tmp, t);
	hd_ctx = tmp;
	Buf b = { 0 };
	hd_text(&b, &hd_ctx);
	pthread_mutex_unlock(&hd_lock);
	return b.s;
}

/* ---- 執行 ---- */

/* 結束程序：只能是「現在還是同一個程序、擁有者是你、名稱沒變、不在保護名單」，只送 SIGTERM */
static int hd_kill_ok(const HdProp *p, char *why, size_t wn)
{
	char pp[PATH_MAX];
	struct stat s;
	if (p->pid <= 1 || p->pid == (int)getpid() || p->pid == (int)getppid()) { snprintf(why, wn, "%s", _("這個程序不能結束")); return 0; }
	snprintf(pp, sizeof pp, "%s/proc/%d", hd_root(), p->pid);
	if (stat(pp, &s)) { snprintf(why, wn, "%s", _("這個程式已經不在了")); return 0; }
	if (s.st_uid != hd_uid()) { snprintf(why, wn, "%s", _("這個程式不是你的，我不能動別人的程序")); return 0; }
	snprintf(pp, sizeof pp, "%s/proc/%d/comm", hd_root(), p->pid);
	char *cm = hd_slurp(pp, 64);
	if (!cm) { snprintf(why, wn, "%s", _("這個程式已經不在了")); return 0; }
	cm[strcspn(cm, "\n")] = 0;
	char cl[40];
	hd_clean(cl, sizeof cl, cm);
	free(cm);
	if (strncmp(cl, p->comm, 15) && strcmp(cl, p->comm)) { snprintf(why, wn, "%s", _("編號已經是別的程式了（原來那個已經結束），為了安全我不動它")); return 0; }
	if (hd_protected(cl)) { snprintf(why, wn, "%s", _("這是桌面或系統要用的程式，我不結束它")); return 0; }
	return 1;
}

static int hd_run_argv(char *const argv[], char *out, size_t on)
{
	return run_tail(argv, out, on);
}

/* 回傳 0＝成功，其他＝失敗（msg 是白話原因） */
static int hd_exec(HdProp *p, char *msg, size_t mn)
{
	char tail[800] = "";
	msg[0] = 0;
	int test = hd_fixture();
	switch (p->kind) {
	case 'n':
		if (!hd_open_ok(p->arg)) { snprintf(msg, mn, "%s", _("這個工具不在允許的清單裡")); return 1; }
		if (!test) pm_spawn(p->arg);
		return 0;
	case 'k': {
		if (!hd_kill_ok(p, msg, mn)) return 1;
		if (test && !getenv("POMELO_HOSTDOC_TEST_KILL")) { snprintf(msg, mn, "%s", _("（測試模式，沒有結束程式）")); return 0; }   /* TEST_KILL：測試用，假根目錄裡放自己開的 sleep 的編號 */
		if (kill(p->pid, SIGTERM)) { snprintf(msg, mn, _("請它結束失敗：%s"), strerror(errno)); return 1; }
		for (int i = 0; i < 30; i++) { usleep(100000); if (kill(p->pid, 0)) return 0; }
		snprintf(msg, mn, "%s", _("已經請它結束，但它還沒結束（可能在等你存檔）；我不會強制結束它，需要的話請你自己關掉"));
		return 2;
	}
	case 'x': {
		struct stat s;
		const char *home = hd_home();
		size_t hl = home ? strlen(home) : 0;
		if (!home || strncmp(p->arg, home, hl) || p->arg[hl] != '/' || strstr(p->arg, "..") || lstat(p->arg, &s)) { snprintf(msg, mn, "%s", _("找不到這個檔案了")); return 1; }
		char to[PATH_MAX + 64];
		time_t now = time(NULL);
		struct tm tmv;
		localtime_r(&now, &tmv);
		char ts[40];
		strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", &tmv);
		snprintf(to, sizeof to, _("%s.pomelo-備份-%s"), p->arg, ts);
		if (rename(p->arg, to)) { snprintf(msg, mn, _("改名失敗：%s"), strerror(errno)); return 1; }
		return 0;
	}
	case 'm': {
		struct stat s;
		const char *home = hd_home();
		if (!home || strcmp(p->arg, home) || stat(home, &s) || s.st_uid != hd_uid()) { snprintf(msg, mn, "%s", _("家目錄不是你的，這個要先還給你的帳號")); return 1; }
		mode_t m = (s.st_mode & 07777) | 0700;
		if (p->key[0] && !strcmp(p->key, "login.home.writable")) m &= (mode_t)~0022;
		if (chmod(home, m)) { snprintf(msg, mn, _("改權限失敗：%s"), strerror(errno)); return 1; }
		return 0;
	}
	case 'a': {
		const char *home = hd_home();
		const char *cfg = getenv("XDG_CONFIG_HOME");
		char udir[PATH_MAX];
		if (!home || strchr(p->arg, '/') || strstr(p->arg, "..") || strlen(p->arg) < 9) { snprintf(msg, mn, "%s", _("檔名不合法")); return 1; }
		if (cfg && *cfg && !hd_fixture()) snprintf(udir, sizeof udir, "%s/autostart", cfg); else snprintf(udir, sizeof udir, "%s/.config/autostart", home);
		char fp[PATH_MAX + 128];
		snprintf(fp, sizeof fp, "%s/%s", udir, p->arg);
		struct stat s;
		if (p->cat == 1 && !lstat(fp, &s)) {
			char to[PATH_MAX + 160];
			snprintf(to, sizeof to, _("%s.pomelo-停用"), fp);
			if (rename(fp, to)) { snprintf(msg, mn, _("停用失敗：%s"), strerror(errno)); return 1; }
			/* 同名的系統項目會因此跑出來（session 只看得到系統那份）：有的話再放一個 Hidden 的檔蓋住它 */
			char sys[PATH_MAX];
			snprintf(sys, sizeof sys, "%s/etc/xdg/autostart/%s", hd_root(), p->arg);
			p->cat = access(sys, F_OK) ? -2 : 0;
		}
		if (p->cat == 0) {
			mkdir(udir, 0700);
			FILE *f = fopen(fp, "wx");
			if (!f) { snprintf(msg, mn, _("停用失敗：%s"), strerror(errno)); return 1; }
			fprintf(f, "[Desktop Entry]\nType=Application\nName=%s\nHidden=true\nX-Pomelo-Disabled-By=assistant\n", p->list);
			fclose(f);
		}
		return 0;
	}
	case 'o': {
		if (test) { snprintf(msg, mn, "%s", _("（測試模式，沒有執行需要管理員的動作）")); return 0; }
		const char *home = hd_home();
		if (!home || !hd_home_is_mine(home)) { snprintf(msg, mn, "%s", _("這個家目錄不是你的帳號的家，為了安全我不動它")); return 1; }
		if (!pm_have("pkexec") || !has_polkit_agent()) { snprintf(msg, mn, "%s", _("沒有可以輸入管理員密碼的視窗，我沒有動手。請在終端機請管理員執行 chown")); return 1; }
		char own[40], *av[40];
		snprintf(own, sizeof own, "%u:%u", (unsigned)getuid(), (unsigned)getgid());
		int k = 0;
		av[k++] = "pkexec"; av[k++] = "chown"; av[k++] = "-R"; av[k++] = "-h"; av[k++] = own; av[k++] = "--";
		char paths[PATH_MAX * 3];
		snprintf(paths, sizeof paths, "%s", p->arg);
		size_t hl = strlen(home);
		for (char *l = strtok(paths, "\n"); l && k < 38; l = strtok(NULL, "\n")) {
			char rp[PATH_MAX], hr[PATH_MAX];
			/* 路徑一定要是家目錄本身或家目錄底下的 .config／.cache／.local，而且解析符號連結後還在家目錄裡 */
			if (!realpath(l, rp) || !realpath(home, hr)) continue;
			size_t rl = strlen(hr);
			int ok = !strcmp(rp, hr) || (!strncmp(rp, hr, rl) && rp[rl] == '/' && (!strcmp(rp + rl, "/.config") || !strcmp(rp + rl, "/.cache") || !strcmp(rp + rl, "/.local")));
			(void)hl;
			if (!ok) continue;
			av[k++] = strdup(rp);
		}
		av[k] = NULL;
		if (k <= 6) { snprintf(msg, mn, "%s", _("找不到要處理的資料夾")); return 1; }
		int rc = hd_run_argv(av, tail, sizeof tail);
		for (int i = 6; i < k; i++) free(av[i]);
		if (rc == 126 || rc == 127) { snprintf(msg, mn, "%s", _("沒有取得管理員授權，沒有動手")); return 1; }
		if (rc) { snprintf(msg, mn, _("失敗：%.300s"), tail); return 1; }
		return 0;
	}
	case 'f': {
		if (test) { snprintf(msg, mn, "%s", _("（測試模式，沒有執行需要管理員的動作）")); return 0; }
		struct passwd *pw = getpwuid(getuid());
		if (!pw || strcmp(pw->pw_name, p->arg)) { snprintf(msg, mn, "%s", _("帳號名稱對不上，沒有動手")); return 1; }
		if (!pm_have("pkexec") || !has_polkit_agent() || !pm_have("faillock")) { snprintf(msg, mn, "%s", _("沒有可以輸入管理員密碼的視窗（或沒有 faillock），我沒有動手。請管理員執行 faillock --user 你的帳號 --reset")); return 1; }
		char *av[] = { "pkexec", "faillock", "--user", p->arg, "--reset", NULL };
		int rc = hd_run_argv(av, tail, sizeof tail);
		if (rc == 126 || rc == 127) { snprintf(msg, mn, "%s", _("沒有取得管理員授權，沒有動手")); return 1; }
		if (rc) { snprintf(msg, mn, _("失敗：%.300s"), tail); return 1; }
		return 0;
	}
	case 'c': {
		PmCheck c = p->pc;
		char *argv[32], m2[1024];
		int admin = 0;
		int n = pm_check_fix_argv(&c, argv, 30, &admin, m2, sizeof m2);
		if (n <= 0 || !strcmp(argv[0], "@open")) { snprintf(msg, mn, "%s", _("這一項在這台電腦上不能自動處理")); return 1; }
		static const char *const allow[] = { "powerprofilesctl", "journalctl", "timedatectl", "systemctl", NULL };
		int okc = 0;
		for (int i = 0; allow[i]; i++) okc |= !strcmp(argv[0], allow[i]);
		if (!okc || (!strcmp(argv[0], "systemctl") && !(n == 3 && !strcmp(argv[1], "restart") && hd_unit_ok(argv[2])))) { snprintf(msg, mn, "%s", _("這個動作不在允許的清單裡")); return 1; }
		if (test) { snprintf(msg, mn, "%s", _("（測試模式，沒有執行）")); return 0; }
		char *full[36];
		int k = 0;
		if (admin) {
			if (!pm_have("pkexec") || !has_polkit_agent()) { snprintf(msg, mn, _("沒有可以輸入管理員密碼的視窗，我沒有動手。要自己做的話，在終端機執行（要 sudo）：%s"), argv[0]); return 1; }
			full[k++] = "pkexec";
		}
		for (int i = 0; i < n && k < 35; i++) full[k++] = argv[i];
		full[k] = NULL;
		int rc = hd_run_argv(full, tail, sizeof tail);
		if (rc == 126 || rc == 127) { snprintf(msg, mn, "%s", _("沒有取得管理員授權，沒有動手")); return 1; }
		if (rc) { snprintf(msg, mn, _("失敗：%.300s"), tail); return 1; }
		return 0;
	}
	}
	snprintf(msg, mn, "%s", _("不認得的方案"));
	return 1;
}

/* 重新檢查這一項：回報現在的狀況 */
static void hd_recheck(const HdProp *p, Buf *out)
{
	static HdCtx re;
	char line[600];
	int gone = 1;
	if (p->kind == 'n' || p->kind == 'a') { bstr(out, p->kind == 'a' ? "\n重新檢查：這個程式下次登入起不會再自動啟動。" : "\n已經幫你開啟工具，請在那裡完成後再叫我重新檢查。"); return; }
	if (p->kind == 'c' && p->cat >= 0) {
		PmReport r;
		pm_check_run(p->cat, &r, 0);
		int lv = PM_CHK_OK;
		for (int i = 0; i < r.n; i++) if (!strcmp(r.c[i].id, p->pc.id)) lv = r.c[i].level;
		gone = lv == PM_CHK_OK || lv == PM_CHK_SKIP;
		if (gone) bstr(out, "\n重新檢查：這一項現在正常了。");
		else { snprintf(line, sizeof line, "%s", _("\n重新檢查：這一項還是有狀況，要等一下才會看得出效果，或需要進一步處理。")); bstr(out, line); }
		pm_report_free(&r);
		return;
	}
	memset(&re, 0, sizeof re);
	if (p->kind == 'k' || !strncmp(p->key, "slow.", 5)) hd_slow_own(&re); else hd_login_own(&re);
	for (int i = 0; i < re.nf; i++) if (!strcmp(re.f[i].key, p->key) && re.f[i].level >= PM_CHK_WARN) gone = 0;
	if (p->kind == 'k') {
		HdProp tmp = *p;
		char why[100];
		gone = !hd_kill_ok(&tmp, why, sizeof why) && !strcmp(why, _("這個程式已經不在了"));
	}
	bstr(out, gone ? "\n重新檢查：這一項現在正常了。" : "\n重新檢查：這一項還是有狀況，可能需要重新開機、等一下再看，或交給管理員。");
}

/* 呼叫 host_fix 之前，名單要讓使用者看到：結束程序、停用自動啟動、還給你的資料夾。
 * 傳給確認視窗的說明有三行：做什麼（不含換行）、對象（可以空）、要不要管理員密碼（0 或 1） */
static int hd_confirm_with_list(const HdProp *p)
{
	if (hd_fixture() && getenv("POMELO_HOSTDOC_TEST_YES")) return 1;
	char body[2400], d[700], l[700];
	snprintf(d, sizeof d, "%s", p->desc);
	snprintf(l, sizeof l, "%s", p->list);
	for (char *c = d; *c; c++) if (*c == '\n') *c = ' ';
	for (char *c = l; *c; c++) if (*c == '\n') *c = ';';
	snprintf(body, sizeof body, "%s\n%s\n%d", d, l, p->admin ? 1 : 0);
	return confirm_action("hostfix", p->label, body);
}

static char *tool_host_fix(const char *idarg)
{
	char m[800];
	pthread_mutex_lock(&hd_lock);
	HdCtx *x = &hd_ctx;
	if (!x->np || pm_now_ms() - x->at > 30 * 60 * 1000L) {
		pthread_mutex_unlock(&hd_lock);
		return strdup(_("找不到可以處理的方案：請先說「檢查主機狀態」「修正登入問題」或「修正電腦變慢」，我診斷完會列出方案（方案過了 30 分鐘也會作廢，要重新診斷）"));
	}
	int all = idarg && (!strcmp(idarg, "all") || !strcmp(idarg, "全部"));
	int id = idarg ? atoi(idarg) : 0;
	if (!all && (id < 1 || id > x->np)) {
		snprintf(m, sizeof m, _("沒有「方案 %s」：目前的方案編號是 1 到 %d"), idarg ? idarg : "", x->np);
		pthread_mutex_unlock(&hd_lock);
		return strdup(m);
	}
	if (!all && x->p[id - 1].done) {
		pthread_mutex_unlock(&hd_lock);
		return strdup(_("這個方案已經處理過了；要再確認的話請重新說「檢查主機狀態」"));
	}
	Buf b = { 0 };
	int did = 0, todo = 0;
	for (int i = 0; i < x->np; i++) {
		if (!all && i != id - 1) continue;
		HdProp *p = &x->p[i];
		if (p->done) continue;
		todo++;
		char line[600];
		if (dry_run()) {
			snprintf(line, sizeof line, _("（測試模式，沒有執行）方案 %d「%s」：會先跳確認視窗，同意後執行。%s\n"), i + 1, p->label, p->desc);
			bstr(&b, line);
			continue;
		}
		/* 結束程序：先確認它還是原來那個，再問使用者 */
		if (p->kind == 'k') {
			char why[200];
			if (!hd_kill_ok(p, why, sizeof why)) { snprintf(line, sizeof line, _("方案 %d「%s」不能做：%s\n"), i + 1, p->label, why); bstr(&b, line); p->done = 1; continue; }
		}
		if (!hd_confirm_with_list(p)) { snprintf(line, sizeof line, _("使用者不同意，沒有處理方案 %d「%s」\n"), i + 1, p->label); bstr(&b, line); continue; }
		snprintf(line, sizeof line, _("正在處理：%s…"), p->label);
		note_msg(line);
		char why[800];
		int rc = hd_exec(p, why, sizeof why);
		if (rc == 0) {
			p->done = 1;
			did++;
			snprintf(line, sizeof line, _("已處理方案 %d「%s」。%s"), i + 1, p->label, why);
			bstr(&b, line);
			hd_recheck(p, &b);
			bstr(&b, "\n");
		} else {
			if (rc == 2) { snprintf(line, sizeof line, _("方案 %d「%s」還沒完成：%s"), i + 1, p->label, why); }
			else snprintf(line, sizeof line, _("方案 %d「%s」沒有成功：%s"), i + 1, p->label, why);
			bstr(&b, line);
			bstr(&b, "\n");
		}
	}
	pthread_mutex_unlock(&hd_lock);
	if (!todo) { free(b.s); return strdup(_("沒有還沒處理的方案了")); }
	return b.s ? b.s : strdup(_("沒有處理任何項目"));
}

/* ---- 確認視窗（pomelo-assistant --confirm hostfix 標題 說明）---- */

static void build_confirm_host(PmUI *u)
{
	static char title[200], desc[800], list[800], adm[200];
	if (!title[0]) {
		snprintf(title, sizeof title, _("小柚想幫你處理：%s"), confirm_a);
		const char *n1 = strchr(confirm_b, '\n'), *n2 = n1 ? strchr(n1 + 1, '\n') : NULL;
		snprintf(desc, sizeof desc, "%.*s", n1 ? (int)(n1 - confirm_b) : (int)strlen(confirm_b), confirm_b);
		if (n1) snprintf(list, sizeof list, "%.*s", n2 ? (int)(n2 - n1 - 1) : (int)strlen(n1 + 1), n1 + 1);
		if (n2 && n2[1] == '1') snprintf(adm, sizeof adm, "%s", _("按下去之後，系統會再問一次管理員密碼。"));
	}
	pm_ui_title(u, title, NULL);
	if (list[0]) {
		pm_ui_group(u, NULL);
		pm_ui_info(u, _("處理對象"), list);
		pm_ui_end(u);
	}
	pm_ui_note(u, desc);
	if (adm[0]) pm_ui_note(u, adm);
	pm_ui_note(u, _("按「同意處理」才會動手；按「取消」什麼都不會改。小柚不會替你按。"));
	pm_ui_group(u, NULL);
	if (pm_ui_button(u, _("要照這樣處理嗎？"), _("同意處理"))) confirm_yes();
	if (pm_ui_button(u, _("先不要"), _("取消"))) exit(1);
	pm_ui_end(u);
}

/* ---- 測試：pomelo-assistant --hostdoc-test 主題 [方案編號…]（不開畫面；要搭配假根目錄）---- */

static int hostdoc_test(int argc, char **argv)
{
	if (argc < 1) { fprintf(stderr, "用法：--hostdoc-test status|login|slow [方案編號|all …]\n"); return 2; }
	char *r = tool_host_doctor(argv[0]);
	printf("%s\n", r);
	free(r);
	for (int i = 1; i < argc; i++) {
		printf("== host_fix %s\n", argv[i]);
		r = tool_host_fix(argv[i]);
		printf("%s\n", r);
		free(r);
	}
	return 0;
}
