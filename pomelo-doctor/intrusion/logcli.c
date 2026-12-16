/* SPDX-License-Identifier: GPL-3.0-or-later */
/* logcli.c — 命令列的日誌檢視：pomelo-doctor --logs [--since 時間] [--until 時間] [--level 等級] [--unit 服務] [--grep 字串]
 *             [--security] [--source 來源] [--limit 行數] [--json] [--brief] [--anonymize] [--out 檔名] [--admin]
 * --brief 給小幫手用：安全事件的白話摘要（附「日誌可能被入侵者改過」的誠實說明）。 */
#include "intr.h"
#include <signal.h>
#include <sys/stat.h>

static volatile int g_cancel;
static void on_int(int s) { (void)s; g_cancel = 1; }

static const char *arg(int argc, char **argv, const char *f)
{
	for (int i = 1; i + 1 < argc; i++) if (!strcmp(argv[i], f)) return argv[i + 1];
	return NULL;
}
static int has(int argc, char **argv, const char *f)
{
	for (int i = 1; i < argc; i++) if (!strcmp(argv[i], f)) return 1;
	return 0;
}

/* 需要管理員權限才讀得到的來源：用管理員那一份（只輸出日誌行）存進暫存資料夾。回傳取得幾個來源 */
int intr_logs_fetch_admin(const char *dir, int secs, volatile int *cancel)
{
	ISource s[LS_N];
	int n = intr_sources(s, LS_N), got = 0;
	const char *override = getenv("POMELO_DOCTOR_INTR_ADMIN_LOG");   /* 測試用：指令前綴，後面接「log 來源 秒數」 */
	mkdir(dir, 0700);
	for (int i = 0; i < n; i++) {
		if (!s[i].need_admin) continue;
		char sec[16], cmd[900];
		snprintf(sec, sizeof sec, "%d", secs);
		char *o;
		if (override && *override) {
			snprintf(cmd, sizeof cmd, "%s log %s %s", override, s[i].name, sec);
			const char *av[] = { "sh", "-c", cmd, NULL };
			o = intr_run(av, 120000, cancel, 1);
		} else {
			const char *av[] = { "pkexec", "/usr/libexec/pomelo/pomelo-doctor-intr-admin", "log", s[i].name, sec, NULL };
			o = intr_run(av, 180000, cancel, 0);
		}
		if (!o) continue;
		char p[INTR_PATH + 80];
		snprintf(p, sizeof p, "%s/%s.txt", dir, s[i].name);
		FILE *f = fopen(p, "w");
		if (f) { fputs(o, f); fclose(f); chmod(p, 0600); got++; }
		free(o);
	}
	return got;
}

static const char *lvname(int l) { return l == 0 ? "error" : l == 1 ? "warning" : "info"; }

static void print_summary(FILE *out, IView *v, const IFilter *f, time_t from, time_t until)
{
#define printf(...) fprintf(out, __VA_ARGS__)
#define puts_(s) fputs(s, out)
	int ev[EV_N];
	long lv[3];
	intr_view_stats(v, ev, EV_N, lv);
	char a[40], b[40];
	struct tm tm;
	localtime_r(&from, &tm); strftime(a, sizeof a, "%Y-%m-%d %H:%M", &tm);
	localtime_r(&until, &tm); strftime(b, sizeof b, "%Y-%m-%d %H:%M", &tm);
	printf(_("日誌範圍：%s ～ %s（共 %ld 行，錯誤 %ld、警告 %ld）\n"), a, b, intr_view_total(v), lv[0], lv[1]);
	/* 失敗登入最多的來源、成功登入、root */
	typedef struct { char ip[64]; int n; } Ip;
	Ip fails[64], oks[64];
	int nf = 0, no = 0, root_ok = 0, newip = 0, ok_total = 0, fail_total = 0;
	char rootip[200] = "";
	IFilter ff = *f;
	ff.security = 1; ff.ev_mask = EV_BIT(EV_FAIL_LOGIN) | EV_BIT(EV_OK_LOGIN); ff.text[0] = 0; ff.unit[0] = 0;
	intr_view_filter(v, &ff, NULL);
	for (long i = 0; i < intr_view_count(v); i++) {
		ILine l;
		intr_view_line(v, i, &l);
		IEvent e;
		unsigned m = intr_classify(l.unit, l.text, &e);
		if (!m) { if (l.ev == EV_FAIL_LOGIN) m = EV_BIT(EV_FAIL_LOGIN); else if (l.ev == EV_OK_LOGIN) m = EV_BIT(EV_OK_LOGIN); }
		if (!e.ip[0]) { const char *h = strstr(l.text, " from "); if (h) { size_t k = 0; h += 6; while (h[k] && h[k] != ' ' && k < sizeof e.ip - 1) { e.ip[k] = h[k]; k++; } e.ip[k] = 0; } }
		if (m & EV_BIT(EV_FAIL_LOGIN)) {
			fail_total++;
			int j;
			for (j = 0; j < nf; j++) if (!strcmp(fails[j].ip, e.ip)) break;
			if (j == nf && nf < 64) { snprintf(fails[nf].ip, 64, "%s", e.ip); fails[nf++].n = 0; }
			if (j < 64) fails[j].n++;
		}
		if (m & EV_BIT(EV_OK_LOGIN)) {
			ok_total++;
			if (e.root) { root_ok++; if (strlen(rootip) < 150) snprintf(rootip + strlen(rootip), sizeof rootip - strlen(rootip), "%s%s", rootip[0] ? "、" : "", e.ip[0] ? e.ip : "?"); }
			if (l.evmask & 0x8000) newip++;
			int j;
			for (j = 0; j < no; j++) if (!strcmp(oks[j].ip, e.ip)) break;
			if (j == no && no < 64) { snprintf(oks[no].ip, 64, "%s", e.ip); oks[no++].n = 0; }
			if (j < 64) oks[j].n++;
		}
	}
	int top = -1;
	for (int j = 0; j < nf; j++) if (fails[j].ip[0] && (top < 0 || fails[j].n > fails[top].n)) top = j;
	printf(_("失敗登入：%d 次"), fail_total);
	if (top >= 0) printf(_("（最多的來源 %s，%d 次）"), fails[top].ip, fails[top].n);
	printf("\n");
	printf(_("成功登入：%d 次，其中 root %d 次；來自第一次出現的來源位址：%d 次\n"), ok_total, root_ok, newip);
	if (rootip[0]) printf(_("root 登入的來源：%s\n"), rootip);
	printf(_("sudo／su：%d 次；帳號與群組變更：%d 次；密碼變更：%d 次；SSH 金鑰登入：%d 次\n"), ev[EV_SUDO], ev[EV_ACCOUNT], ev[EV_PASSWD], ev[EV_SSHKEY]);
	printf(_("服務啟停：%d 次；核心錯誤與 OOM：%d 次；核心模組：%d 次；防火牆擋下：%d 次；程式當掉：%d 次；套件安裝與移除：%d 次；排程執行：%d 次；sshd 異常：%d 次\n"), ev[EV_SERVICE], ev[EV_KERNEL], ev[EV_MODULE], ev[EV_FIREWALL], ev[EV_SEGFAULT], ev[EV_PKG], ev[EV_CRON], ev[EV_SSHD_ODD]);
	{
		long jl;
		if (intr_view_partial(v, &jl)) printf(_("注意：journald 太大，只看了最近的 %ld 行（行數或時間上限；用 --max-lines 或 --time-limit 調整），更早的沒有統計。\n"), jl);
	}
	printf("%s\n", _("說明：日誌只是主機自己記下來的事件。入侵者可能刪除或改寫日誌；日誌乾淨不代表沒有被入侵，日誌異常也不一定是入侵（失敗登入多半是網路上的自動掃描）。"));
#undef printf
#undef puts_
}

/* 給報告用：最近一段時間的安全事件摘要（只讀一般權限讀得到的來源） */
int intr_logs_summary(FILE *out, time_t from, time_t until)
{
	IFilter f;
	intr_filter_default(&f);
	f.from = from; f.until = until; f.time_limit = 10; f.security = 1; f.journal_lines = 50000;   /* 報告：journald 只讀最近的、最多 10 秒 */
	IView *v = intr_view_new();
	if (intr_view_load(v, &f, NULL, NULL, NULL)) { intr_view_free(v); return -1; }
	print_summary(out, v, &f, from, until ? until : time(NULL));
	intr_view_free(v);
	return 0;
}

int intr_logs_cli(int argc, char **argv)
{
	time_t now = time(NULL);
	IFilter f;
	intr_filter_default(&f);
	const char *s;
	time_t from = now - 24 * 3600, until = 0;
	if ((s = arg(argc, argv, "--since"))) { if (!intr_parse_when(s, now, &from)) { fprintf(stderr, "%s\n", _("看不懂 --since 的時間（例：1h、24h、7d、today、2026-11-14 12:00）")); return 3; } }
	if ((s = arg(argc, argv, "--until"))) { if (!intr_parse_when(s, now, &until)) { fprintf(stderr, "%s\n", _("看不懂 --until 的時間")); return 3; } }
	f.from = from; f.until = until;
	if ((s = arg(argc, argv, "--level"))) f.level_max = (!strncmp(s, "err", 3) || !strcmp(s, "error")) ? 0 : (!strncmp(s, "warn", 4)) ? 1 : 2;
	if ((s = arg(argc, argv, "--unit"))) snprintf(f.unit, sizeof f.unit, "%s", s);
	if ((s = arg(argc, argv, "--grep"))) snprintf(f.text, sizeof f.text, "%s", s);
	f.security = has(argc, argv, "--security");
	/* journald 很大時不能掃整個 journal：--brief 預設最多讀 5 萬行、journald 總共 10 秒；其他預設 10 萬行 */
	if (has(argc, argv, "--brief")) { f.time_limit = 10; f.security = 1; f.journal_lines = 50000; }
	if ((s = arg(argc, argv, "--max-lines")) && atol(s) > 1000) f.journal_lines = atol(s) > 2000000 ? 2000000 : (int)atol(s);
	if ((s = arg(argc, argv, "--time-limit")) && atoi(s) >= 0) f.time_limit = atoi(s) > 3600 ? 3600 : atoi(s);
	if ((s = arg(argc, argv, "--source"))) {
		if (!intr_valid_srcname(s)) { fprintf(stderr, "%s\n", _("不認得的日誌來源")); return 3; }
		for (int i = 0; i < LS_N; i++) if (!strcmp(intr_source_name(i), s)) f.src_mask = 1u << i;
	}
	if ((s = arg(argc, argv, "--events"))) {
		f.ev_mask = 0;
		for (int i = 0; i < EV_N; i++) { char k[8]; snprintf(k, sizeof k, "%d", i); if (strstr(s, k)) f.ev_mask |= EV_BIT(i); }
		if (!f.ev_mask) f.ev_mask = EV_ALL;
	}
	long limit = 200;
	if ((s = arg(argc, argv, "--limit"))) limit = atol(s) > 0 ? atol(s) : 200;
	signal(SIGINT, on_int);
	char admindir[600] = "";
	if (has(argc, argv, "--admin")) {
		const char *rt = getenv("XDG_RUNTIME_DIR");
		snprintf(admindir, sizeof admindir, "%s/pomelo-doctor-logs-%d", rt && *rt ? rt : (dr_dir() ? dr_dir() : "/var/tmp"), (int)getpid());
		int secs = (int)(now - from) + 3600;
		if (secs < 3600) secs = 3600;
		intr_logs_fetch_admin(admindir, secs, &g_cancel);
	}
	IView *v = intr_view_new();
	if (intr_view_load(v, &f, admindir[0] ? admindir : NULL, &g_cancel, NULL)) { fprintf(stderr, "%s\n", _("讀取日誌被中斷")); intr_view_free(v); return 3; }
	if (has(argc, argv, "--brief")) {
		print_summary(stdout, v, &f, from, until ? until : now);
		intr_view_free(v);
		return 0;
	}
	intr_view_filter(v, &f, &g_cancel);
	int json = has(argc, argv, "--json"), anon = has(argc, argv, "--anonymize");
	if ((s = arg(argc, argv, "--out"))) {
		int rc = intr_view_export(v, s, json, anon, &f, limit < 200 ? 0 : limit);
		if (rc) printf("%s\n", _("匯出失敗")); else printf(_("已匯出 %ld 行到 %s\n"), intr_view_count(v), s);
		intr_view_free(v);
		return rc ? 3 : 0;
	}
	if (json || anon) {
		char tmpf[700];
		snprintf(tmpf, sizeof tmpf, "%s/pomelo-doctor-logs-%d.tmp", getenv("XDG_RUNTIME_DIR") ? getenv("XDG_RUNTIME_DIR") : (dr_dir() ? dr_dir() : "/var/tmp"), (int)getpid());
		intr_view_export(v, tmpf, json, anon, &f, limit);
		char *t = intr_slurp_max(tmpf, 64u << 20, NULL);
		if (t) { fputs(t, stdout); free(t); }
		unlink(tmpf);
	} else {
		long cnt = intr_view_count(v), start = cnt > limit ? cnt - limit : 0;
		if (start) printf("# "), printf(_("共 %ld 行，只顯示最後 %ld 行（用 --limit 調整）\n"), cnt, limit);
		for (long i = start; i < cnt; i++) {
			ILine l;
			intr_view_line(v, i, &l);
			char ts[40];
			struct tm tm;
			localtime_r(&l.ts, &tm);
			strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
			printf("%s %-7s [%s]%s%s%s %s\n", ts, lvname(l.level), intr_source_name(l.src), l.ev >= 0 ? " <" : "", l.ev >= 0 ? intr_ev_name(l.ev) : "", l.ev >= 0 ? ">" : "", l.text);
		}
		if (!cnt) printf("%s\n", _("這個條件下沒有日誌。可能是沒有權限讀取（試試 --admin）、時間範圍太小、或這個系統沒有這些日誌檔。"));
	}
	intr_view_free(v);
	if (admindir[0]) intr_rmtree(admindir);
	return 0;
}
