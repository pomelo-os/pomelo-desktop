/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cli.c — 命令列：pomelo-doctor [--sample] [--diagnose] [--security] [--history 天數] [--json] [--help]
 * 回傳 -1＝不是命令列模式（開視窗）。 */
#include <pomelo.h>
#include <pomelo-check.h>
#include "doctor.h"
#include "backup.h"

static void help(FILE *f)
{
	fprintf(f, "%s\n", _("pomelo-doctor — 主機醫生：體檢歷史與趨勢、為什麼變慢、安全總覽"));
	fprintf(f, "\n%s\n", _("用法：pomelo-doctor [選項]（沒有選項就開視窗）"));
	fprintf(f, "  --sample            %s\n", _("採樣一次（讀幾個數字就結束；給排程與登入用）。--force 不管上次採樣的時間"));
	fprintf(f, "  --check [類別…]     %s\n", _("體檢（類別：network security updates stability services performance hardware battery，沒寫＝八類全跑並記進歷史）。--admin 也跑需要管理員的項目，--json 輸出 JSON"));
	fprintf(f, "  --diagnose          %s\n", _("為什麼變慢：找出最可能的原因與建議。--boot 一併分析開機"));
	fprintf(f, "  --security          %s\n", _("安全總覽：連線、登入、防火牆、權限與風險分數。--admin 也跑需要管理員權限的部分"));
	fprintf(f, "  --history 天數      %s\n", _("看最近幾天的趨勢與預測（預設 30 天）"));
	fprintf(f, "  --report 檔名       %s\n", _("匯出報告（HTML；檔名結尾是 .pdf 就輸出 PDF）。--anonymize 去識別化"));
	fprintf(f, "  --png 檔名 指標     %s\n", _("把趨勢圖存成 PNG（指標：disk mem swap boot load temp bat upd failed）"));
	fprintf(f, "  --brief             %s\n", _("簡短輸出（給小幫手用：只有數字與行程名稱）"));
	fprintf(f, "  --sbom [--json|--csv|--text] [--update]  %s\n", _("套件清單與已知漏洞（--update 先下載這個發行版的漏洞資料；只有 --update 時不輸出清單）"));
	fprintf(f, "  --intrusion [--deep] [--light] [--brief] [--json] [--admin]  %s\n", _("入侵檢查（唯讀）：系統檔案完整性、自動執行位置、行程、網路連線、核心模組、檔案系統跡象；結束碼 0＝沒有發現已知跡象、1＝有中低度跡象、2＝有高度跡象。--only miner 只看挖礦跡象，--ack 鍵／--unack 鍵 標為正常，--rebase 重建基準"));
	fprintf(f, "  --logs [--since 時間] [--until 時間] [--level 等級] [--unit 服務] [--grep 字串] [--security] [--json]  %s\n", _("日誌檢視：journald、auth.log、secure、syslog、wtmp、btmp…；--brief 安全事件摘要，--out 檔名 匯出，--anonymize 去識別化"));
	fprintf(f, "  --evidence 資料夾 [--passphrase-file 檔]  %s\n", _("建立證據包（.tar.gz，附 SHA-256；--verify-evidence 檔 驗證）"));
	fprintf(f, "  --scan-virus 範圍   %s\n", _("病毒掃描（唯讀，需要 ClamAV）：範圍是 home、downloads、external 或資料夾的完整路徑；--machine 逐行輸出給程式讀，--notify 掃完發通知。結束碼 0 沒找到、1 找到、3 沒裝 ClamAV；不會自動刪除或隔離"));
	fprintf(f, "  --quarantine-virus 檔案  %s\n", _("把檔案搬到隔離區（可在「病毒掃描」頁還原）"));
	fprintf(f, "  --virus-schedule 範圍 daily|weekly HH:MM [星期]  %s\n", _("建立定期病毒掃描（使用者的 systemd 定時器）；--virus-schedule-list 查看、--virus-schedule-remove 範圍 取消"));
	fprintf(f, "  --hardening [--json]  %s\n", _("安全強化現況（唯讀）：各項目已套用／未套用／不適用、檔案、原因與可能的副作用"));
	fprintf(f, "  --harden basic|recommended [--only 項目,…] [--confirm-risk] [--yes]  %s\n", _("套用安全強化（需要管理員；先列出要做的事，非互動環境一定要加 --yes；套用前自動備份）。--unharden [項目] 還原。「嚴格」等級之後的版本提供"));
	fprintf(f, "  --json              %s\n", _("以 JSON 輸出"));
	fprintf(f, "  --page 頁面         %s\n", _("開視窗並直接進入某一頁（overview trend diagnose security settings intrusion logs respond）"));
	fprintf(f, "  --help              %s\n", _("顯示這個說明"));
	fprintf(f, "\n%s\n", _("資料只存在本機（~/.local/share/pomelo/doctor/），不會上傳。"));
}

static void jstr(FILE *f, const char *s)
{
	fputc('"', f);
	for (; *s; s++) {
		if (*s == '"' || *s == '\\') { fputc('\\', f); fputc(*s, f); }
		else if (*s == '\n') fputs("\\n", f);
		else if ((unsigned char)*s < 0x20) fprintf(f, "\\u%04x", *s);
		else fputc(*s, f);
	}
	fputc('"', f);
}

static int history_cmd(int days, int json, int brief)
{
	const char *dir = dr_dir();
	DrHist h;
	if (!dir) return 1;
	time_t now = time(NULL);
	dr_store_load(dir, &h, now - (time_t)days * DR_DAY);
	DrHist all;
	dr_store_load(dir, &all, 0);
	DrForecast fc;
	dr_forecast_disk(&all, NULL, now, days < 30 ? 30 : days, &fc);
	char fb[400];
	dr_forecast_text(&fc, fb, sizeof fb);
	time_t *t = malloc(sizeof *t * (h.ns + 1));
	double *y = malloc(sizeof *y * (h.ns + 1));
	if (brief) {
		/* 給小幫手用的摘要：只有數字與一句話預測，沒有行程名稱、路徑 */
		printf(_("最近 %d 天：%d 筆採樣、%d 次體檢\n"), days, h.ns, h.nc);
		if (h.nc) printf(_("體檢分數：%d → %d（%d 次）\n"), h.c[0].score, h.c[h.nc - 1].score, h.nc);
		if (h.nr) printf(_("安全風險分數：%d → %d\n"), h.r[0].score, h.r[h.nr - 1].score);
		static const int ms[] = { DR_M_DISK, DR_M_MEM, DR_M_BOOT };
		for (size_t k = 0; k < LEN(ms); k++) {
			int n = dr_series(&h, ms[k], NULL, now - (time_t)days * DR_DAY, now, t, y, h.ns + 1);
			if (!n) continue;
			double sum = 0;
			for (int i = 0; i < n; i++) sum += y[i];
			printf("%s：%s %.1f%s，%s %.1f%s\n", dr_metric_name(ms[k]), _("目前"), y[n - 1], dr_metric_unit(ms[k]), _("平均"), sum / n, dr_metric_unit(ms[k]));
		}
		printf("%s %s：%s\n", fc.mnt, _("磁碟預測"), fb);
		int n = dr_series(&h, DR_M_BOOT, NULL, now - (time_t)days * DR_DAY, now, t, y, h.ns + 1), an[8];
		int na = dr_anomalies(y, n, 1, 1.3, an, 8);
		if (na) printf(_("開機異常慢的日子：%d 天\n"), na);
		free(t); free(y); dr_hist_free(&h); dr_hist_free(&all);
		return 0;
	}
	if (json) {
		printf("{\"days\":%d,\"samples\":%d,\"checks\":%d,\"security\":%d,\"disk_forecast\":{\"mount\":", days, h.ns, h.nc, h.nr);
		jstr(stdout, fc.mnt);
		static const char *st[] = { "nodata", "noisy", "flat", "falling", "ok", "full" };
		printf(",\"status\":\"%s\",\"days_to_full\":%.1f,\"days_pessimistic\":%.1f,\"days_optimistic\":%.1f,\"growth_gb_per_day\":%.3f,\"r2\":%.3f,\"text\":", st[fc.status], fc.days, fc.days_lo, fc.days_hi, fc.rate / 1073741824.0, fc.r2);
		jstr(stdout, fb);
		printf("},\"metrics\":{");
		for (int m = 0; m < DR_M_N; m++) {
			int n = dr_series(&h, m, NULL, now - (time_t)days * DR_DAY, now, t, y, h.ns + 1);
			double mn = 1e18, mx = -1e18, sum = 0;
			for (int i = 0; i < n; i++) { if (y[i] < mn) mn = y[i]; if (y[i] > mx) mx = y[i]; sum += y[i]; }
			printf("%s\"%d\":{\"name\":", m ? "," : "", m);
			jstr(stdout, dr_metric_name(m));
			if (n) printf(",\"n\":%d,\"min\":%.2f,\"max\":%.2f,\"avg\":%.2f,\"last\":%.2f}", n, mn, mx, sum / n, y[n - 1]); else printf(",\"n\":0}");
		}
		printf("},\"checks_scores\":[");
		for (int i = 0; i < h.nc; i++) printf("%s{\"ts\":%ld,\"score\":%d}", i ? "," : "", (long)h.c[i].ts, h.c[i].score);
		printf("]}\n");
	} else {
		printf(_("== 最近 %d 天：%d 筆採樣、%d 次體檢、%d 次安全掃描\n"), days, h.ns, h.nc, h.nr);
		if (!h.ns) printf("%s\n", _("還沒有採樣紀錄。先執行 pomelo-doctor --sample。"));
		for (int m = 0; m < DR_M_N; m++) {
			int n = dr_series(&h, m, NULL, now - (time_t)days * DR_DAY, now, t, y, h.ns + 1);
			if (!n) continue;
			double mn = 1e18, mx = -1e18, sum = 0;
			for (int i = 0; i < n; i++) { if (y[i] < mn) mn = y[i]; if (y[i] > mx) mx = y[i]; sum += y[i]; }
			printf("  %-14s 目前 %-8.1f 最低 %-8.1f 最高 %-8.1f 平均 %-8.1f %s\n", dr_metric_name(m), y[n - 1], mn, mx, sum / n, dr_metric_unit(m));
		}
		if (h.nc) printf(_("  體檢分數：%d（%d 次體檢，最近一次是 %d 天前）\n"), h.c[h.nc - 1].score, h.nc, (int)((now - h.c[h.nc - 1].ts) / DR_DAY));
		printf("\n%s %s：%s\n", fc.mnt, _("磁碟預測"), fb);
		int an[16];
		int n = dr_series(&h, DR_M_BOOT, NULL, now - (time_t)days * DR_DAY, now, t, y, h.ns + 1);
		int na = dr_anomalies(y, n, 1, 1.3, an, 16);
		for (int i = 0; i < na; i++) {
			struct tm tm; localtime_r(&t[an[i]], &tm);
			printf(_("  異常：%d/%d 開機花了 %.0f 秒（平常約 %.0f 秒）\n"), tm.tm_mon + 1, tm.tm_mday, y[an[i]], dr_median(y, n));
			char ev[12][160];
			int ne = dr_events_around(&all, dr_day_start(t[an[i]]), 2, ev, 12);
			for (int k = 0; k < ne && k < 6; k++) printf("      %s\n", ev[k]);
		}
	}
	free(t); free(y);
	dr_hist_free(&h); dr_hist_free(&all);
	return 0;
}

static int sec_cmd(int admin, int json)
{
	DrSecResult r;
	memset(&r, 0, sizeof r);
	dr_security_scan(&r, admin ? DR_SEC_ADMIN : 0);
	dr_sec_save(&r);
	if (json) {
		printf("{\"risk\":%d,\"risk_name\":", r.risk);
		jstr(stdout, dr_risk_name(r.risk));
		printf(",\"firewall\":{\"kind\":\"%s\",\"active\":%s,\"summary\":", r.fw.kind, r.fw.active ? "true" : "false");
		jstr(stdout, r.fw.summary);
		printf("},\"logins\":{\"fails_24h\":%d,\"ok_24h\":%d,\"sudo_24h\":%d,\"brute\":%s,\"night_ok\":%d},\"listening\":[", r.ls.fails_24h, r.ls.ok_24h, r.ls.sudo_24h, r.ls.brute ? "true" : "false", r.ls.night_ok);
		int c = 0;
		for (int i = 0; i < r.socks.n; i++) {
			const DrSock *s = &r.socks.v[i];
			if (!s->listen) continue;
			printf("%s{\"proto\":\"%s\",\"addr\":\"%s\",\"port\":%d,\"scope\":\"%s\",\"proc\":", c++ ? "," : "", s->proto, s->laddr, s->lport, s->scope == 0 ? "local" : s->scope == 1 ? "lan" : "public");
			jstr(stdout, s->proc);
			printf("}");
		}
		printf("],\"findings\":[");
		for (int i = 0; i < r.f.n; i++) {
			const DrFinding *x = &r.f.f[i];
			printf("%s{\"id\":\"%s\",\"severity\":\"%s\",\"title\":", i ? "," : "", x->id, x->sev >= DR_SEV_CRIT ? "critical" : x->sev == DR_SEV_HIGH ? "high" : x->sev == DR_SEV_MED ? "medium" : x->sev == DR_SEV_LOW ? "low" : "info");
			jstr(stdout, x->title);
			printf(",\"evidence\":"); jstr(stdout, x->evidence);
			printf(",\"why\":"); jstr(stdout, x->why);
			printf(",\"advice\":"); jstr(stdout, x->advice);
			printf("}");
		}
		printf("]}\n");
	} else {
		printf(_("== 安全總覽：風險分數 %d（%s）\n"), r.risk, dr_risk_name(r.risk));
		printf(_("防火牆：%s\n"), r.fw.summary);
		printf(_("登入（過去 24 小時）：成功 %d 次、失敗 %d 次、sudo %d 次\n"), r.ls.ok_24h, r.ls.fails_24h, r.ls.sudo_24h);
		int np = 0;
		for (int i = 0; i < r.socks.n; i++) if (r.socks.v[i].listen) np++;
		printf(_("監聽中的埠：%d 個（看不到行程名稱的連線：%d 條，需要管理員權限）\n"), np, r.unresolved);
		if (!r.f.n) printf("\n%s\n", _("沒有發現需要處理的問題。"));
		for (int sv = DR_SEV_CRIT; sv >= DR_SEV_INFO; sv--)
			for (int i = 0; i < r.f.n; i++) {
				const DrFinding *x = &r.f.f[i];
				if (x->sev != sv) continue;
				printf("\n[%s] %s\n", dr_sev_name(x->sev), x->title);
				for (const char *p = x->evidence; *p; ) { size_t l = strcspn(p, "\n"); printf("    %.*s\n", (int)l, p); p += l; if (*p) p++; }
				if (x->why[0]) printf("    %s %s\n", _("為什麼重要："), x->why);
				if (x->advice[0]) printf("  → %s\n", x->advice);
			}
		if (r.skipped_admin && !admin) printf("\n%s\n", _("有幾項檢查需要管理員權限而略過；加上 --admin 會要求輸入管理員密碼後再掃一次（只讀）。"));
	}
	dr_sec_free(&r);
	return 0;
}

static int diag_cmd(int json, int boot, int brief)
{
	DrHist h;
	const char *dir = dr_dir();
	if (dir) dr_store_load(dir, &h, 0); else memset(&h, 0, sizeof h);
	DrSnap s;
	dr_snap_collect(&s, &h, boot);
	DrFindings f;
	dr_diagnose(&s, &f);
	if (boot) dr_boot_diagnose(&s, &f);
	if (brief) {
		/* 給小幫手用（線上大腦時也會傳出去）：只留數字與行程名稱，拿掉行程編號 */
		printf(_("處理器 %.0f%%、I/O 等待 %.0f%%、可用記憶體 %.0f%%\n"), s.cpu_busy, s.iowait, s.mem_total > 0 ? 100.0 * s.mem_avail / s.mem_total : 0.0);
		if (!f.n) printf("%s\n", _("目前看不出明顯的原因。"));
		for (int i = 0; i < f.n; i++) {
			printf("%d. [%s] %s\n", i + 1, dr_sev_name(f.f[i].sev), f.f[i].title);
			for (const char *p = f.f[i].evidence; *p; ) {
				size_t l = strcspn(p, "\n");
				char ln[300];
				snprintf(ln, sizeof ln, "%.*s", (int)(l < 299 ? l : 299), p);
				char *no = strstr(ln, "（編號");
				if (no) *no = 0;
				if (ln[0]) printf("   %s\n", ln);
				p += l; if (*p) p++;
			}
			if (f.f[i].baseline[0]) printf("   %s\n", f.f[i].baseline);
			if (f.f[i].advice[0]) printf("   → %s\n", f.f[i].advice);
		}
	} else if (json) dr_diagnose_json(&f, &s, stdout);
	else {
		dr_diagnose_text(&f, &s, stdout);
		if (s.base_n) printf("\n%s", _("（已跟你這台電腦的歷史比較）"));
		else printf("\n%s", _("（還沒有歷史，沒有跟平常比較；先採樣幾天就會有）"));
		printf("\n");
	}
	dr_findings_free(&f);
	dr_hist_free(&h);
	return 0;
}

/* 小幫手用的文字（跟以前小幫手自己組的一樣：結論、【需要處理】【建議注意】【提醒】，每項附第一行建議） */
static void check_assistant_text(PmReport *rep, const int *cats, int nc)
{
	int bad = 0, warn = 0;
	for (int i = 0; i < nc; i++) { bad += pm_report_count(&rep[cats[i]], PM_CHK_BAD); warn += pm_report_count(&rep[cats[i]], PM_CHK_WARN); }
	const char *what = nc == 1 ? pm_check_cat_name(cats[0]) : _("電腦健康");
	if (bad && warn) printf(_("%s檢查完成：%d 個需要處理、%d 個建議注意。\n"), what, bad, warn);
	else if (bad) printf(_("%s檢查完成：%d 個需要處理。\n"), what, bad);
	else if (warn) printf(_("%s檢查完成：%d 個地方建議注意。\n"), what, warn);
	else printf(_("%s檢查完成：沒有發現問題。\n"), what);
	static const char *const heads[] = { NULL, N_("【提醒】"), N_("【建議注意】"), N_("【需要處理】") };
	for (int lv = PM_CHK_BAD; lv >= (nc == 1 ? PM_CHK_INFO : PM_CHK_WARN); lv--) {
		int any = 0;
		for (int i = 0; i < nc; i++) any |= pm_report_count(&rep[cats[i]], lv) > 0;
		if (!any) continue;
		printf("\n%s\n", _(heads[lv]));
		for (int i = 0; i < nc; i++)
			for (int j = 0; j < rep[cats[i]].n; j++) {
				const PmCheck *c = &rep[cats[i]].c[j];
				if (c->level != lv) continue;
				if (nc > 1) printf("・%s：%s\n", pm_check_cat_name(cats[i]), c->title); else printf("・%s\n", c->title);
				if (c->advice[0] && lv >= PM_CHK_WARN) printf(_("　建議：%.*s\n"), (int)strcspn(c->advice, "\n"), c->advice);
			}
	}
	if (bad || warn) printf("%s", _("\n完整的報告與修正按鈕在「主機醫生」的「體檢」；也可以跟我說「打開主機醫生」。"));
}

int dr_virus_cli(int argc, char **argv);   /* virus-cli.c：--scan-virus、--quarantine-virus、--virus-schedule* */
int dr_intr_cli(int argc, char **argv);   /* intrusion/intr-cli.c：--intrusion、--logs、--evidence、--intr-admin */
int dr_cli_main(int argc, char **argv)
{
	{ int rv = dr_virus_cli(argc, argv); if (rv >= 0) return rv; }
	{ int ri = dr_intr_cli(argc, argv); if (ri >= 0) return ri; }
	{ int rh = dr_hard_cli(argc, argv); if (rh >= 0) return rh; }
	const char *cat_arg[16]; int ncat_arg = 0, assistant = 0;
	int sbom = 0, csv = 0, text = 0, update = 0;
	int brief = 0, sample = 0, check = 0, diag = 0, sec = 0, hist = 0, json = 0, boot = 0, admin = 0, force = 0, login = 0, quiet = 0, anon = 0;
	const char *report = NULL, *png = NULL, *png_metric = "disk";
	int days = 30;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--help") || !strcmp(a, "-h")) { setlocale(LC_ALL, ""); pm_conf_load(); help(stdout); return 0; }
		else if (!strcmp(a, "--sample")) sample = 1;
		else if (!strcmp(a, "--check")) check = 1;
		else if (!strcmp(a, "--diagnose")) diag = 1;
		else if (!strcmp(a, "--security")) sec = 1;
		else if (!strcmp(a, "--history")) { hist = 1; if (i + 1 < argc && isdigit((unsigned char)argv[i + 1][0])) days = atoi(argv[++i]); }
		else if (!strcmp(a, "--json")) json = 1;
		else if (!strcmp(a, "--boot")) boot = 1;
		else if (!strcmp(a, "--brief")) brief = 1;
		else if (!strcmp(a, "--sbom")) sbom = 1;
		else if (!strcmp(a, "--csv")) csv = 1;
		else if (!strcmp(a, "--text")) text = 1;
		else if (!strcmp(a, "--update")) update = 1;
		else if (!strcmp(a, "--assistant")) assistant = 1;
		else if (a[0] != '-' && ncat_arg < 16 && (!strcmp(a, "all") || pm_check_cat_from_id(a) >= 0)) cat_arg[ncat_arg++] = a;
		else if (!strcmp(a, "--admin")) admin = 1;
		else if (!strcmp(a, "--force")) force = 1;
		else if (!strcmp(a, "--login")) login = 1;
		else if (!strcmp(a, "--quiet") || !strcmp(a, "-q")) quiet = 1;
		else if (!strcmp(a, "--anonymize")) anon = 1;
		else if (!strcmp(a, "--report") && i + 1 < argc) report = argv[++i];
		else if (!strcmp(a, "--png") && i + 1 < argc) { png = argv[++i]; if (i + 1 < argc && argv[i + 1][0] != '-') png_metric = argv[++i]; }
		else if (!strcmp(a, "--admin-scan")) { if (geteuid() != 0 && !getenv("POMELO_DOCTOR_ROOT")) { fprintf(stderr, "pomelo-doctor --admin-scan: need root\n"); return 1; } return dr_admin_scan(stdout); }
		else if (!strcmp(a, "--page") || !strcmp(a, "--icon") || !strcmp(a, "--path") || !strcmp(a, "--category")) { i++; }
		else if (a[0] == '-') { setlocale(LC_ALL, ""); fprintf(stderr, "%s: %s\n\n", _("不認得的選項"), a); help(stderr); return 2; }
	}
	if (!(sample || check || diag || sec || hist || report || png || sbom)) return -1;
	setlocale(LC_ALL, "");
	DrConf c;
	dr_conf_load(&c);
	int rc = 0;
	if (sample) {
		rc = dr_sample_run(&c, force, login);
		if (!quiet && rc == 0) printf("%s\n", _("採樣完成。"));
		if (rc != 0) fprintf(stderr, "%s\n", _("採樣失敗：無法寫入歷史資料夾"));
	}
	if (check) {
		/* 取代舊的 pomelo-system --check：pomelo-doctor --check [類別…｜all] [--json] [--admin] [--assistant]。
		 * 八類都跑才記進歷史（排程用 --quiet）；只查幾類不記。 */
		int cats[PM_CHK_NCAT], nc = 0;
		for (int i = 0; i < ncat_arg; i++) {
			if (!strcmp(cat_arg[i], "all")) { nc = 0; break; }
			int k = pm_check_cat_from_id(cat_arg[i]);
			if (k >= 0 && nc < PM_CHK_NCAT) cats[nc++] = k;
		}
		if (!nc) for (int k = 0; k < PM_CHK_NCAT; k++) cats[nc++] = k;
		PmReport reps[PM_CHK_NCAT];
		int have[PM_CHK_NCAT] = { 0 };
		if (json && nc > 1) fputs("[", stdout);
		for (int i = 0; i < nc; i++) {
			dr_check_run(cats[i], &reps[cats[i]], admin ? PM_CHK_ADMIN : 0);
			have[cats[i]] = 1;
			if (json) { if (i && nc > 1) fputs(",", stdout); pm_report_json(&reps[cats[i]], stdout); }
			else if (!quiet && !assistant) { if (i) fputs("\n", stdout); pm_report_text(&reps[cats[i]], stdout); }
			fflush(stdout);
		}
		if (json && nc > 1) fputs("]\n", stdout);
		if (assistant) check_assistant_text(reps, cats, nc);
		if (nc == PM_CHK_NCAT) {
			DrCheck ck;
			dr_check_finish(reps, have, quiet || assistant ? 1 : 0, &ck, NULL, NULL, 1);
			if (!quiet && !json && !assistant) printf(_("\n體檢完成：分數 %d（%d 項正常、%d 項提醒、%d 項注意、%d 項有問題）\n"), ck.score, ck.n[0], ck.n[1], ck.n[2], ck.n[3]);
		}
		for (int i = 0; i < nc; i++) pm_report_free(&reps[cats[i]]);
	}
	if (sbom) {
		/* 取代舊的 pomelo-system --sbom [--json|--csv|--text] [--update]（引擎是 libpomelo 的 pm_sbom_*） */
		int fmt = json ? PM_SBOM_CYCLONEDX : csv ? PM_SBOM_CSV : PM_SBOM_TEXT, list = json || csv || text;
		if (update) {
			char err[256];
			int n = pm_sbom_update(err, sizeof err);
			if (n < 0) { fprintf(stderr, "%s\n", err); rc |= 1; }
			else fprintf(stderr, _("漏洞資料已更新：%d 筆\n"), n);
		}
		if (!update) list = 1;
		if (list && !rc) {
			PmSbom *sb = pm_sbom_load();
			if (!sb) rc |= 1;
			else { pm_sbom_match(sb); pm_sbom_export(sb, stdout, fmt); pm_sbom_free(sb); }
		}
	}
	if (diag) rc |= diag_cmd(json, boot, brief);
	if (sec) rc |= sec_cmd(admin, json);
	if (hist) rc |= history_cmd(days, json, brief);
	if (png) {
		static const char *names[] = { "disk", "mem", "swap", "boot", "load", "temp", "bat", "upd", "failed" };
		int m = 0;
		for (int i = 0; i < 9; i++) if (!strcmp(png_metric, names[i])) m = i;
		DrHist h;
		dr_store_load(dr_dir(), &h, 0);
		rc |= dr_png_chart(png, &h, m, NULL, days) ? 1 : 0;
		if (!quiet) printf("%s %s\n", _("已儲存圖片："), png);
		dr_hist_free(&h);
	}
	if (report) {
		DrHist h;
		dr_store_load(dr_dir(), &h, 0);
		DrSecResult sr;
		memset(&sr, 0, sizeof sr);
		dr_security_scan(&sr, DR_SEC_LIGHT);
		DrSnap snap;
		dr_snap_collect(&snap, &h, 0);
		extern int dr_report_write(const char *path, const DrHist *h, const DrSecResult *sr, const DrSnap *snap, int days, int anon);
		int r2 = dr_report_write(report, &h, &sr, &snap, days, anon);
		if (!quiet) printf(r2 == 0 ? "%s %s\n" : "%s %s (failed)\n", _("已匯出報告："), report);
		rc |= r2 ? 1 : 0;
		dr_sec_free(&sr);
		dr_hist_free(&h);
	}
	return rc;
}
