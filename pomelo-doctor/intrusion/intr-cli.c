/* SPDX-License-Identifier: GPL-3.0-or-later */
/* intr-cli.c — 命令列：--intrusion、--logs、--evidence、--intr-admin
 *
 *   pomelo-doctor --intrusion [--json] [--brief] [--deep] [--light] [--web] [--days N] [--admin] [--no-cache] [--readonly]
 *                             [--quiet] [--notify] [--anonymize] [--no-save] [--ack 鍵] [--unack 鍵] [--rebase]
 *   pomelo-doctor --logs [--since 時間] [--until 時間] [--level 等級] [--unit 服務] [--grep 字串] [--security] [--json]
 *                        [--source 來源] [--limit N] [--anonymize] [--out 檔名]
 *   pomelo-doctor --evidence 資料夾 [--passphrase-file 檔案] / --verify-evidence 檔案
 * 結束碼（--intrusion）：沒有跡象 0、有中低度跡象 1、有高度跡象 2；其他錯誤 3。
 * 回傳 -1＝不是這一組的參數（呼叫者繼續處理）。 */
#include "intr.h"
#include <glob.h>
#include <signal.h>
#include <unistd.h>

static volatile int g_cancel;
static void on_int(int s) { (void)s; g_cancel = 1; }

int intr_logs_cli(int argc, char **argv);
int intr_evidence_cli(int argc, char **argv);

static int has(int argc, char **argv, const char *f)
{
	for (int i = 1; i < argc; i++) if (!strcmp(argv[i], f)) return 1;
	return 0;
}
static const char *arg(int argc, char **argv, const char *f)
{
	for (int i = 1; i + 1 < argc; i++) if (!strcmp(argv[i], f)) return argv[i + 1];
	return NULL;
}

#ifndef DR_CORE_TEST
static void notify_high(const IResult *r)
{
	DrAlert al[4];
	int n = intr_alerts(r, al, 4);
	const char *d = dr_dir();
	if (!d) return;
	for (int i = 0; i < n; i++)
		if (dr_alert_throttle(d, al[i].key, time(NULL), 24)) dr_notify_send(&al[i]);
}
#endif

static int cmd_intrusion(int argc, char **argv)
{
	/* 排程呼叫：使用者在設定裡關掉每週檢查就直接結束（不做任何事） */
	if (has(argc, argv, "--scheduled")) {
		const char *d = dr_dir();
		char v[16] = "";
		if (d) dr_state_get(d, "intr.weekly", v, sizeof v);
		if (v[0] == '0') return 0;
	}
	if (arg(argc, argv, "--ack")) { return intr_ack_add(arg(argc, argv, "--ack"), "cli") ? 3 : 0; }
	if (arg(argc, argv, "--unack")) { return intr_ack_remove(arg(argc, argv, "--unack")) ? 3 : 0; }
	if (has(argc, argv, "--rebase")) {
		const char *d = dr_dir();
		if (!d) return 3;
		glob_t g;
		char pat[700];
		snprintf(pat, sizeof pat, "%s/intr-base-*.txt", d);
		if (glob(pat, 0, NULL, &g) == 0) { for (size_t i = 0; i < g.gl_pathc; i++) unlink(g.gl_pathv[i]); globfree(&g); }
		snprintf(pat, sizeof pat, "%s/intr-integ-cache.tsv", d);
		unlink(pat);
		printf("%s\n", _("已清除基準；下一次檢查會以目前的狀態重新建立。（基準代表「你當時信任的狀態」，如果當時已經被入侵，基準也會包含入侵留下的東西。）"));
		return 0;
	}
	IOpts o;
	intr_opts_default(&o);
	o.deep = has(argc, argv, "--deep");
	o.light = has(argc, argv, "--light");
	o.web = has(argc, argv, "--web");
	o.no_cache = has(argc, argv, "--no-cache");
	o.no_baseline_write = has(argc, argv, "--readonly");
	const char *dy = arg(argc, argv, "--days");
	if (dy && atoi(dy) > 0 && atoi(dy) < 3650) o.days = atoi(dy);
	o.cancel = &g_cancel;
	signal(SIGINT, on_int);
	signal(SIGTERM, on_int);
	IResult r;
	intr_scan(&r, &o);
	if (has(argc, argv, "--admin") && !o.light) {
		if (intr_admin_run_scan(&r, &o) != 0 && !has(argc, argv, "--quiet")) fprintf(stderr, "%s\n", _("管理員那一份沒有取得（沒有授權或取消）；只顯示一般權限的結果。"));
	}
	/* --only miner：只看挖礦相關的跡象（名稱、礦池埠、暫存資料夾執行的行程、長時間吃滿處理器） */
	const char *only = arg(argc, argv, "--only");
	if (only && !strcmp(only, "miner")) {
		int w = 0;
		for (int i = 0; i < r.f.n; i++) {
			const char *id = r.f.v[i].id;
			if (!strncmp(id, "intr.proc.miner", 15) || !strncmp(id, "intr.net.minerport", 18) || !strncmp(id, "intr.proc.cpu", 13) || !strncmp(id, "intr.proc.tmpexec", 17) || !strncmp(id, "intr.net.tmpconn", 16)) r.f.v[w++] = r.f.v[i];
		}
		r.f.n = w;
		intr_summarize(&r);
		if (r.verdict == IV_NONE) snprintf(r.headline, sizeof r.headline, "%s", _("沒有發現已知的挖礦程式跡象（只比對已知名稱、礦池埠，以及長時間佔滿處理器的行程）"));
	}
	if (!has(argc, argv, "--no-save") && !g_cancel && !only) {
		intr_save_last(&r);
		intr_hist_add(&r, (o.light || has(argc, argv, "--quiet")) ? 1 : 0);
	}
	if (!has(argc, argv, "--quiet")) {
		if (has(argc, argv, "--json")) intr_print_json(&r, stdout, has(argc, argv, "--anonymize"));
		else intr_print_text(&r, stdout, has(argc, argv, "--brief"), has(argc, argv, "--anonymize"));
	}
#ifndef DR_CORE_TEST
	if (has(argc, argv, "--notify")) notify_high(&r);
#endif
	int rc = g_cancel ? 3 : intr_exit_code(&r);
	intr_result_free(&r);
	return rc;
}

/* 回傳 -1＝不是我們的參數 */
int dr_intr_cli(int argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[1], "--intr-admin")) return intr_admin_main(argc - 2, argv + 2, stdout);
	if (has(argc, argv, "--intrusion")) return cmd_intrusion(argc, argv);
	if (has(argc, argv, "--logs")) return intr_logs_cli(argc, argv);
	if (has(argc, argv, "--evidence") || has(argc, argv, "--verify-evidence")) return intr_evidence_cli(argc, argv);
	return -1;
}
