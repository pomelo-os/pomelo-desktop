/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sbompage.h — 套件清單（SBOM）與已知漏洞完整頁：從 pomelo-system.c 原樣搬來（載入與比對、更新漏洞資料、搜尋、嚴重度篩選、
 * 單一套件的 CVE、匯出 CycloneDX／CSV）。引擎是 libpomelo 的 pm_sbom_*（沒有複製）。 */

/* ------------------------------------------------------------------ */
/* 套件清單（SBOM）：套件名、版本、授權、說明，加上跟發行版漏洞資料比對的 CVE          */
/*   漏洞資料要使用者按「下載」才抓（整份存在本機比對，不會上傳套件清單）。            */
/* ------------------------------------------------------------------ */
static void vs_scope_path(int scope, char *out, size_t n);
static const char *tilde(const char *p, char *out, size_t n);
static PmSbom *sb;                     /* 目前的清單（主執行緒用） */
static PmSbom *volatile sb_new;        /* 背景執行緒讀好的 */
static volatile int sb_loading, sb_updating, sb_upd_done, sb_upd_n;
static char sb_upd_err[256];
static char sb_query[128], sb_msg[512];
static int sb_filter, sb_sel = -1;     /* 0 全部、1 有漏洞、2 有更新可裝 */
static int sb_msg_matching;            /* 訊息是「正在比對…」，比對完要換掉 */

static void *sb_load_thread(void *arg)
{
	(void)arg;
	PmSbom *s = pm_sbom_load();
	if (s) pm_sbom_match(s);
	sb_new = s;
	sb_loading = 0;
	return NULL;
}

static void sb_start_load(void)
{
	if (sb_loading) return;
	sb_loading = 1;
	pthread_t th;
	if (pthread_create(&th, NULL, sb_load_thread, NULL) == 0) pthread_detach(th);
	else sb_loading = 0;
}

static void *sb_update_thread(void *arg)
{
	(void)arg;
	sb_upd_n = pm_sbom_update(sb_upd_err, sizeof sb_upd_err);
	sb_upd_done = 1;
	return NULL;
}

/* tick：背景工作做完就換上新的清單；回傳 1 要重畫 */
static int sb_tick(void)
{
	int redraw = sb_loading || sb_updating;
	if (sb_new) {
		pm_sbom_free(sb);
		sb = sb_new;
		sb_new = NULL;
		if (sb_msg_matching) { snprintf(sb_msg, sizeof sb_msg, _("漏洞資料已更新（%d 筆）"), sb_upd_n); sb_msg_matching = 0; }
		redraw = 1;
	}
	if (sb_upd_done) {
		sb_upd_done = 0;
		sb_updating = 0;
		if (sb_upd_n < 0) snprintf(sb_msg, sizeof sb_msg, _("更新漏洞資料失敗：%s"), sb_upd_err);
		else { snprintf(sb_msg, sizeof sb_msg, _("漏洞資料已更新（%d 筆），正在比對…"), sb_upd_n); sb_msg_matching = 1; sb_start_load(); }
		redraw = 1;
	}
	return redraw;
}

static int sb_vuln_level(const PmVuln *v)
{
	if (v->status == PM_VULN_FIXABLE) return PM_CHK_BAD;
	if (v->status == PM_VULN_PRO) return PM_CHK_WARN;
	return v->sev >= 3 ? PM_CHK_WARN : PM_CHK_INFO;
}

/* 匯出到「下載」資料夾（CycloneDX JSON 或 CSV），檔名帶主機名稱與日期 */
static void sb_export(int fmt)
{
	char dir[1024], host[128] = "pc", d[32], path[1200];
	vs_scope_path(0, dir, sizeof dir);
	gethostname(host, sizeof host - 1);
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	strftime(d, sizeof d, "%Y%m%d", &tm);
	snprintf(path, sizeof path, "%s/sbom-%s-%s.%s", dir, host, d, fmt == PM_SBOM_CSV ? "csv" : "cdx.json");
	FILE *f = fopen(path, "w");
	if (!f) { snprintf(sb_msg, sizeof sb_msg, _("沒辦法寫入 %s"), path); return; }
	pm_sbom_export(sb, f, fmt);
	fclose(f);
	char tp[1300];
	snprintf(sb_msg, sizeof sb_msg, _("已匯出到 %s"), tilde(path, tp, sizeof tp));
}

static void sb_open_cve(const char *id)
{
	char url[300];
	if (pm_os_like("ubuntu")) snprintf(url, sizeof url, "https://ubuntu.com/security/%s", id);
	else if (pm_os_like("debian")) snprintf(url, sizeof url, "https://security-tracker.debian.org/tracker/%s", id);
	else if (!strncmp(id, "CVE-", 4)) snprintf(url, sizeof url, "https://www.cve.org/CVERecord?id=%s", id);
	else snprintf(url, sizeof url, "https://errata.rockylinux.org/%s", id);
	pm_open(url);
}

static void build_sbom_pkg(PmUI *u)
{
	if (sb_sel < 0 || sb_sel >= sb->n) { sb_sel = -1; return; }
	const PmPkg *p = &sb->p[sb_sel];
	if (pm_ui_back(u, _("套件清單"))) { sb_sel = -1; u->scroll = 0; return; }
	pm_ui_title(u, p->name, p->summary[0] ? p->summary : NULL);
	char t[200], sub[300];
	if (!sb->matched) pm_ui_hero(u, PM_CHK_SKIP, _("還沒有漏洞資料"), _("回到套件清單按「下載漏洞資料」就能比對"), NULL);
	else if (!p->nv) pm_ui_hero(u, PM_CHK_OK, _("沒有已知漏洞"), sb->data_src, NULL);
	else {
		snprintf(t, sizeof t, _("%d 個已知漏洞"), p->nv);
		if (p->nfix) snprintf(sub, sizeof sub, _("%d 個已經有更新可以裝，請盡快更新"), p->nfix);
		else snprintf(sub, sizeof sub, "%s", _("發行版還沒釋出修正；有更新時會列在「軟體更新」"));
		if (pm_ui_hero(u, p->nfix ? PM_CHK_BAD : PM_CHK_WARN, t, sub, p->nfix ? _("安裝更新") : NULL)) pm_spawn("pomelo-software --updates");
	}
	pm_ui_group(u, _("套件"));
	pm_ui_info(u, _("版本"), p->version);
	if (strcmp(p->source, p->name)) pm_ui_info(u, _("來源套件"), p->source);
	pm_ui_info(u, _("架構"), p->arch);
	pm_ui_info(u, _("授權"), p->license[0] ? p->license : _("（套件沒有附機器可讀的授權資訊）"));
	pm_ui_end(u);
	if (p->nv) {
		pm_ui_group(u, _("已知漏洞"));
		for (int i = 0; i < p->nv; i++) {
			const PmVuln *v = &p->v[i];
			char title[160], det[600];
			snprintf(title, sizeof title, _("%s　嚴重度：%s"), v->id, pm_vuln_sev_name(v->sev));
			if (v->fixed[0]) snprintf(det, sizeof det, "%s%s%s　%s %s", v->desc, v->desc[0] ? "\n" : "", pm_vuln_status_name(v->status), _("修正版本"), v->fixed);
			else snprintf(det, sizeof det, "%s%s%s", v->desc, v->desc[0] ? "\n" : "", pm_vuln_status_name(v->status));
			if (pm_ui_status(u, sb_vuln_level(v), title, det, NULL, _("詳細資料"))) sb_open_cve(v->id);
		}
		pm_ui_end(u);
	}
}

static void build_sbom(PmUI *u)
{
	if (!sb && !sb_loading) sb_start_load();
	if (sb && sb_sel >= 0) { build_sbom_pkg(u); return; }
	pm_ui_title(u, _("套件清單（SBOM）"), sb && sb->os[0] ? sb->os : NULL);
	if (!sb) {
		pm_ui_hero(u, PM_CHK_SKIP, _("正在讀取套件清單…"), _("套件名、版本、授權與說明"), NULL);
		return;
	}
	/* 漏洞資料的狀態 */
	char url[300], label[160], t[200], sub[400], d[32];
	long mb = 0;
	int type = pm_sbom_source(url, sizeof url, label, sizeof label, &mb);
	struct tm tm;
	if (sb_updating) {
		snprintf(sub, sizeof sub, _("從 %s 下載並整理，大約一分鐘"), label);
		pm_ui_hero(u, PM_CHK_SKIP, _("正在更新漏洞資料…"), sub, NULL);
	} else if (sb->matched) {
		localtime_r(&sb->data_time, &tm);
		strftime(d, sizeof d, "%Y-%m-%d", &tm);
		int days = (int)((time(NULL) - sb->data_time) / 86400);
		/* 可以馬上修的（有更新）才是紅燈；發行版還沒釋出修正的多半是低風險或還在評估，藍燈提一下 */
		int lv = sb->nfix_pkgs ? PM_CHK_BAD : sb->nopen_pkgs ? PM_CHK_INFO : PM_CHK_OK;
		if (sb->nfix_pkgs) snprintf(t, sizeof t, _("%d 個套件的漏洞已經有更新可以裝"), sb->nfix_pkgs);
		else if (sb->nopen_pkgs) snprintf(t, sizeof t, "%s", _("沒有可以馬上修的漏洞"));
		else snprintf(t, sizeof t, "%s", _("沒有已知漏洞"));
		if (sb->nopen_pkgs) snprintf(sub, sizeof sub, _("另有 %d 個套件等發行版修補　資料 %s"), sb->nopen_pkgs, d);
		else snprintf(sub, sizeof sub, _("共 %d 個套件　資料 %s"), sb->n, d);
		if (days >= 7) snprintf(sub + strlen(sub), sizeof sub - strlen(sub), _("（%d 天前，建議更新）"), days);
		if (pm_ui_hero(u, lv, t, sub, type == PM_VULN_SRC_NONE ? NULL : _("更新漏洞資料"))) {
			sb_updating = 1; sb_msg[0] = 0;
			pthread_t th;
			if (pthread_create(&th, NULL, sb_update_thread, NULL) == 0) pthread_detach(th); else sb_updating = 0;
		}
	} else {
		snprintf(t, sizeof t, _("%d 個套件，還沒有漏洞資料"), sb->n);
		if (type == PM_VULN_SRC_NONE) snprintf(sub, sizeof sub, "%s", _("這個發行版沒有公開的逐套件漏洞資料"));
		else if (type == PM_VULN_SRC_DNF) snprintf(sub, sizeof sub, "%s", _("用 dnf 的更新資訊比對：只能列出已經有修正的漏洞"));
		else snprintf(sub, sizeof sub, _("下載 %s（約 %ld MB）到這台電腦比對；不會上傳你的套件清單"), label, mb);
		if (pm_ui_hero(u, PM_CHK_INFO, t, sub, type == PM_VULN_SRC_NONE ? NULL : _("下載漏洞資料"))) {
			sb_updating = 1; sb_msg[0] = 0;
			pthread_t th;
			if (pthread_create(&th, NULL, sb_update_thread, NULL) == 0) pthread_detach(th); else sb_updating = 0;
		}
	}
	if (sb_msg[0]) pm_ui_note(u, sb_msg);
	/* 搜尋與篩選 */
	pm_ui_input(u, _("搜尋套件名稱或說明"), sb_query, sizeof sb_query);
	const char *opts[] = { _("全部"), _("有漏洞"), _("有更新可裝") };
	pm_ui_group(u, NULL);
	pm_ui_segment(u, _("顯示"), opts, sb->matched ? 3 : 1, &sb_filter);
	pm_ui_end(u);
	if (!sb->matched) sb_filter = 0;
	/* 清單：最多列 200 個（有漏洞的排前面） */
	char q[128];
	snprintf(q, sizeof q, "%s", sb_query);
	for (char *c = q; *c; c++) *c = (char)tolower((unsigned char)*c);
	int shown = 0, total = 0, limit = 200;
	pm_ui_group(u, NULL);
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 0; i < sb->n; i++) {
			const PmPkg *p = &sb->p[i];
			if ((pass == 0) != (p->nv > 0)) continue;   /* 第一輪：有漏洞的 */
			if (sb_filter == 1 && !p->nv) continue;
			if (sb_filter == 2 && !p->nfix) continue;
			if (q[0]) {
				char hay[600];
				snprintf(hay, sizeof hay, "%s %s %s", p->name, p->source, p->summary);
				for (char *c = hay; *c; c++) *c = (char)tolower((unsigned char)*c);
				if (!strstr(hay, q)) continue;
			}
			total++;
			if (shown >= limit) continue;
			char sub2[400], right[64] = "";
			snprintf(sub2, sizeof sub2, "%s%s%s%s%s", p->version, p->license[0] ? "　" : "", p->license, p->summary[0] ? "　" : "", p->summary);
			if (p->nfix) snprintf(right, sizeof right, _("%d 個可修"), p->nfix);
			else if (p->nv) snprintf(right, sizeof right, _("%d 個 CVE"), p->nv);
			if (pm_ui_item(u, NULL, p->name, sub2, right, 0)) { sb_sel = i; u->scroll = 0; pm_ui_end(u); return; }
			shown++;
		}
	}
	if (!total) pm_ui_info(u, q[0] ? _("沒有符合的套件") : _("沒有套件"), NULL);
	pm_ui_end(u);
	if (total > shown) {
		char more[160];
		snprintf(more, sizeof more, _("只列出前 %d 個（共 %d 個）；輸入關鍵字可以縮小範圍"), shown, total);
		pm_ui_note(u, more);
	}
	pm_ui_group(u, _("匯出"));
	if (pm_ui_button(u, _("CycloneDX JSON（給資安工具或稽核用的標準格式）"), _("匯出"))) sb_export(PM_SBOM_CYCLONEDX);
	if (pm_ui_button(u, _("CSV（試算表）"), _("匯出"))) sb_export(PM_SBOM_CSV);
	pm_ui_end(u);
}

