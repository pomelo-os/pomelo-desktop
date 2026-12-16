/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-report.h — 匯出報告：存到「下載」資料夾（沒有就存在家目錄）；不開檔案對話窗（X11 上巢狀對話窗會蓋掉外層狀態） */

static void export_report(int pdf)
{
	const char *home = getenv("HOME");
	char dir[500], path[700];
	snprintf(dir, sizeof dir, "%s/Downloads", home ? home : ".");
	if (access(dir, W_OK)) snprintf(dir, sizeof dir, "%s", home ? home : ".");
	struct tm tm;
	localtime_r(&now_, &tm);
	snprintf(path, sizeof path, "%s/pomelo-doctor-%04d%02d%02d%s.%s", dir, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, anon_on ? "-anon" : "", pdf ? "pdf" : "html");
	DrSecResult tmp;
	const DrSecResult *sr = sj.have ? &sj.r : NULL;
	if (!sr) { memset(&tmp, 0, sizeof tmp); dr_security_scan(&tmp, DR_SEC_LIGHT); sr = &tmp; }
	DrSnap snap;
	const DrSnap *sp = NULL;
	if (dj.have) sp = &dj.snap;
	else { dr_snap_collect(&snap, &H, 0); sp = &snap; }
	int rc = dr_report_write(path, &H, sr, sp, rng_days[rng_i], anon_on);
	if (sr == &tmp) dr_sec_free(&tmp);
	if (rc == 0) toast(_("已匯出報告：%s"), path); else toast("%s", _("匯出報告失敗"));
}
