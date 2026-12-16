/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cli.c — 命令列：pomelo-backup [--status] [--list] [--setup] [--run 計畫] [--run-all-due] ...
 * 結束碼：成功 0、警告 1、失敗 2、目的地不可用 3、被其他備份占用 4 */
#include "bk.h"
#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef BINDIR
#define BINDIR "/usr/bin"
#endif
static int json;

static void usage(void)
{
	printf("%s", _(
		"用法：pomelo-backup [選項]\n"
		"  （不加選項）          開啟備份視窗\n"
		"  --setup               開啟設定精靈\n"
		"  --status [--json]     有沒有備份、最近一次是什麼時候（給主機醫生讀取）\n"
		"  --list                列出備份計畫\n"
		"  --detect [--json]     偵測電腦上既有的備份跡象（唯讀）\n"
		"  --run 計畫            立刻備份（systemd 服務也是呼叫它）\n"
		"  --estimate 計畫       只預估這次要傳多少，不寫入\n"
		"  --run-all-due         補跑到期的計畫\n"
		"  --run-all             立刻跑全部（沒暫停、不需要密碼、備份位置有接上的計畫）\n"
		"  --pause 計畫 / --resume 計畫\n"
		"  --snapshots 計畫      列出快照\n"
		"  --restore 計畫 日期 路徑… [--to 資料夾] [--overwrite|--both] [--dry-run]\n"
		"                        還原；預設不覆蓋現有檔案。路徑可以是原本的完整路徑，或快照裡的「標籤/子路徑」\n"
		"  --verify 計畫 [日期] [--full]\n"
		"  --prune 計畫 [--dry-run]    依保留策略清掉舊快照\n"
		"  --delete-snapshot 計畫 日期 --yes\n"
		"  --new 計畫代號 --name 名稱 --src 資料夾… --dest 備份位置 [--freq daily|weekly|…] [--at HH:MM] …（建立計畫）\n"
		"  --delete-plan 計畫 [--yes]  只刪設定與排程，不刪既有備份\n"
		"  --install-timer 計畫 [--unit-dir 資料夾] [--no-systemctl]\n"
		"  --ack [天數] / --unack      標為正常（我用其他方式備份）\n"
		"  --notify-check        太久沒備份時通知（24 小時節流）\n"
		"  --json  --help\n"
		"結束碼：0 成功、1 警告、2 失敗、3 備份位置沒接上、4 另一個備份正在進行\n"));
}
static int load(const char *id, BkPlan *p)
{
	char err[300];
	if (bk_plan_load(id, p, err, sizeof err)) { fprintf(stderr, "pomelo-backup: %s\n", err); return -1; }
	return 0;
}
static const char *lvtxt(int l) { return l == BK_LV_OK ? _("正常") : l == BK_LV_WARN ? _("注意") : l == BK_LV_BAD ? _("沒有備份") : _("無法判斷"); }
static int cmd_status(void)
{
	BkDet *det = calloc(128, sizeof *det);
	int nd = bk_detect_with_plans(det, 128);
	BkPlanStatus *ps = calloc(32, sizeof *ps);
	int np = bk_status_all(ps, 32, 0);
	time_t ack; bk_ack_read(&ack);
	BkJudge j;
	bk_judge(det, nd, bk_now(), bk_setting_get("warn_days", 7), ack, &j);
	if (json) { Sb s; sb_init(&s); bk_status_json(&s, ps, np, det, nd, &j); fputs(s.p, stdout); sb_free(&s); }
	else {
		printf("[%s] %s\n", lvtxt(j.level), j.title);
		if (j.detail[0]) printf("%s\n", j.detail);
		if (j.level != BK_LV_OK && j.advice[0]) printf("\n%s\n", j.advice);
		for (int i = 0; i < np; i++) {
			char a[64], b[64];
			bk_fmt_ago(ps[i].last_ok, bk_now(), a, sizeof a); bk_fmt_date(ps[i].next, b, sizeof b);
			printf("  %-16s %s  最近成功：%s  下次：%s%s\n", ps[i].plan.id, ps[i].plan.name, a, ps[i].plan.paused ? "（已暫停）" : b, ps[i].running ? "  （備份中）" : "");
		}
	}
	int rc = j.level == BK_LV_OK ? 0 : j.level == BK_LV_BAD ? 2 : 1;
	free(det); free(ps);
	return rc;
}
static int cmd_list(void)
{
	BkPlanStatus *ps = calloc(32, sizeof *ps);
	int n = bk_status_all(ps, 32, 0);
	if (json) { Sb s; sb_init(&s); BkJudge j; memset(&j, 0, sizeof j); bk_status_json(&s, ps, n, NULL, 0, &j); fputs(s.p, stdout); sb_free(&s); free(ps); return 0; }
	if (!n) printf("%s\n", _("還沒有備份計畫。用 pomelo-backup --setup 建立。"));
	for (int i = 0; i < n; i++) {
		char a[64], b[64];
		bk_fmt_ago(ps[i].last_ok, bk_now(), a, sizeof a); bk_fmt_date(ps[i].next, b, sizeof b);
		printf("%s\t%s\t%s\t%s\t%s\t%s\t%d\n", ps[i].plan.id, ps[i].plan.name, ps[i].plan.dest, bk_freq_id(ps[i].plan.freq), a, ps[i].plan.paused ? "paused" : b, ps[i].nsnap);
	}
	free(ps);
	return 0;
}
static int cmd_detect(void)
{
	BkDet *det = calloc(128, sizeof *det);
	int nd = bk_detect(det, 128);
	if (json) {
		Sb s; sb_init(&s); BkJudge j; memset(&j, 0, sizeof j);
		bk_status_json(&s, NULL, 0, det, nd, &j); fputs(s.p, stdout); sb_free(&s);
	} else {
		if (!nd) printf("%s\n", _("沒有偵測到任何備份工具、排程或快照。"));
		for (int i = 0; i < nd; i++) {
			char a[64];
			bk_fmt_date(det[i].last, a, sizeof a);
			printf("%-12s %-22s %s  最後：%s  %s%s\n  %s\n", det[i].id, det[i].name, det[i].where, det[i].last ? a : "未知", det[i].counts ? "" : "（不算備份）", det[i].same_disk == 1 ? "（和系統同一顆硬碟）" : "", det[i].note);
		}
	}
	free(det);
	return 0;
}
static int read_pass(int fd, char *buf, size_t n)
{
	size_t k = 0;
	ssize_t r;
	while (k + 1 < n && (r = read(fd, buf + k, n - k - 1)) > 0) k += (size_t)r;
	while (k && (buf[k - 1] == '\n' || buf[k - 1] == '\r')) k--;
	buf[k] = 0;
	return (int)k;
}
static void sig(int s) { bk_engine_signal(s); }
static int cmd_run(const char *id, int dry, int passfd)
{
	BkPlan p;
	if (load(id, &p)) return BK_EXIT_FAIL;
	char pass[256] = "";
	if (passfd >= 0) { read_pass(passfd, pass, sizeof pass); bk_passphrase = pass; }
	else if (p.encrypt && getenv("POMELO_BACKUP_PASSPHRASE")) { bk_cpy(pass, sizeof pass, getenv("POMELO_BACKUP_PASSPHRASE")); bk_passphrase = pass; unsetenv("POMELO_BACKUP_PASSPHRASE"); }
	signal(SIGTERM, sig); signal(SIGINT, sig); signal(SIGHUP, sig);
	BkResult r; BkRunOpt o; memset(&o, 0, sizeof o); o.dry = dry;
	int code = bk_run(&p, &o, &r);
	if (json) {
		Sb s; sb_init(&s);
		sb_printf(&s, "{\"status\":%d,\"files\":%ld,\"bytes\":%llu,\"xfer\":%llu,\"skipped\":%d,\"snap\":", code, r.files, r.bytes, r.xfer, r.skipped);
		sb_json_str(&s, r.snap); sb_add(&s, ",\"message\":"); sb_json_str(&s, r.msg); sb_add(&s, "}\n");
		fputs(s.p, stdout); sb_free(&s);
	} else {
		if (dry) { char a[32], b[32]; bk_fmt_bytes(r.bytes, a, sizeof a); bk_fmt_bytes(r.xfer, b, sizeof b); printf(_("預估：來源共 %s、%ld 個檔案，這次大約要寫入 %s\n"), a, r.files, b); }
		printf("%s\n", r.msg);
		for (int i = 0; i < r.nwarn; i++) printf("  ! %s\n", r.warn[i]);
	}
	return code;
}
static int cmd_run_due(int all)
{
	char (*ids)[40] = malloc(64 * 40);
	int n = bk_plan_list(ids, 64), worst = 0;
	for (int i = 0; i < n; i++) {
		BkPlan p;
		if (bk_plan_load(ids[i], &p, NULL, 0)) continue;
		if (p.paused || p.freq == BK_FREQ_MANUAL || p.encrypt) continue;
		BkPlanStatus *ps = calloc(1, sizeof *ps);
		time_t last = 0;
		{ BkResult *lg = malloc(sizeof(BkResult) * 60); char (*k)[12] = malloc(60 * 12); time_t *ts = malloc(sizeof(time_t) * 60); int m = bk_log_read(p.id, lg, k, ts, 60); for (int q = 0; q < m; q++) if (!strcmp(k[q], "run") && (lg[q].status == 0 || lg[q].status == 1)) { last = lg[q].end ? lg[q].end : ts[q]; break; } free(lg); free(k); free(ts); }
		free(ps);
		char why[200];
		if (!all && !bk_is_due(&p, last, bk_now()) && p.freq != BK_FREQ_MOUNT) continue;
		if (!bk_dest_available(&p, why, sizeof why)) continue;
		if (!all && p.freq == BK_FREQ_MOUNT && last && bk_now() - last < 6 * 3600) continue;    /* 外接碟插上時：一次插上只備份一次 */
		printf("%s: ", p.id); fflush(stdout);
		int c = cmd_run(p.id, 0, -1);
		if (c > worst && c != BK_EXIT_BUSY) worst = c;
	}
	free(ids);
	return worst;
}
static int cmd_snapshots(const char *id)
{
	BkPlan p; if (load(id, &p)) return 2;
	BkSnap *sn; int n = bk_snap_list(&p, &sn);
	if (json) printf("[");
	for (int i = 0; i < n; i++) {
		char d[64]; bk_fmt_date(sn[i].t, d, sizeof d);
		if (json) printf("%s{\"name\":\"%s\",\"ok\":%d,\"status\":%d,\"files\":%ld,\"bytes\":%llu,\"archive\":%d}", i ? "," : "", sn[i].name, sn[i].ok, sn[i].status, sn[i].files, sn[i].bytes, sn[i].archive);
		else { char b[32]; bk_fmt_bytes(sn[i].bytes, b, sizeof b); printf("%s\t%s\t%s\t%ld\t%s\n", sn[i].name, d, sn[i].ok ? (sn[i].status ? "warn" : "ok") : "incomplete", sn[i].files, b); }
	}
	if (json) printf("]\n");
	free(sn);
	return 0;
}
static int cmd_restore(int argc, char **argv, int i0)
{
	if (argc - i0 < 3) { usage(); return 2; }
	const char *id = argv[i0], *date = argv[i0 + 1], *to = NULL;
	const char *items[64]; int ni = 0, pol = BK_CF_SKIP, dry = 0;
	BkPlan p; if (load(id, &p)) return 2;
	BkSnap *sn; int n = bk_snap_list(&p, &sn);
	const BkSnap *snap = NULL;
	for (int i = 0; i < n; i++) if (!strcmp(sn[i].name, date) || (!strcmp(date, "latest") && sn[i].ok)) { snap = &sn[i]; break; }
	if (!snap) { fprintf(stderr, "pomelo-backup: %s\n", _("找不到這份快照")); free(sn); return 2; }
	for (int i = i0 + 2; i < argc; i++) {
		if (!strcmp(argv[i], "--to") && i + 1 < argc) to = argv[++i];
		else if (!strcmp(argv[i], "--overwrite")) pol = BK_CF_OVERWRITE;
		else if (!strcmp(argv[i], "--both")) pol = BK_CF_BOTH;
		else if (!strcmp(argv[i], "--dry-run")) dry = 1;
		else if (!strcmp(argv[i], "--json")) json = 1;
		else if (!strncmp(argv[i], "--", 2)) { fprintf(stderr, "pomelo-backup: unknown option %s\n", argv[i]); free(sn); return 2; }
		else if (ni < 64) {
			static char rel[64][BK_PATH];
			if (argv[i][0] == '/') { if (bk_snap_abs_to_rel(snap, argv[i], rel[ni], BK_PATH)) { fprintf(stderr, _("這個路徑不在這份快照的來源裡：%s\n"), argv[i]); free(sn); return 2; } }
			else bk_cpy(rel[ni], BK_PATH, argv[i]);
			items[ni] = rel[ni]; ni++;
		}
	}
	if (!ni) { fprintf(stderr, "%s\n", _("請指定要還原的路徑")); free(sn); return 2; }
	char pass[256]; if (p.encrypt && getenv("POMELO_BACKUP_PASSPHRASE")) { bk_cpy(pass, sizeof pass, getenv("POMELO_BACKUP_PASSPHRASE")); bk_passphrase = pass; }
	BkRestore r; memset(&r, 0, sizeof r); r.policy = pol; r.dry = dry;
	int rc = bk_restore(&p, snap->name, items, ni, to, &r);
	printf(dry ? _("預估：%ld 個檔案（%llu 位元組），%ld 個同名衝突\n") : _("還原完成：複製 %ld 個檔案（%llu 位元組），同名衝突 %ld 個，略過 %ld 個，失敗 %ld 個\n"), dry ? r.files : r.copied, r.bytes, r.conflicts, r.skipped, r.failed);
	if (r.prebackup[0]) printf(_("被覆蓋的檔案已先移到：%s\n"), r.prebackup);
	free(sn);
	if (rc) fprintf(stderr, "%s\n", r.first_err);
	return rc ? 2 : (r.skipped ? 1 : 0);
}
static int parse_hm(const char *s, int *h, int *m)
{
	int a, b;
	if (sscanf(s, "%d:%d", &a, &b) != 2 || a < 0 || a > 23 || b < 0 || b > 59) return -1;
	*h = a; *m = b;
	return 0;
}
static int cmd_new(int argc, char **argv, int i0)
{
	BkPlan p;
	bk_plan_defaults(&p);
	bk_cpy(p.id, sizeof p.id, argv[i0]);
	bk_cpy(p.name, sizeof p.name, argv[i0]);
	p.nsrc = 0;
	int defexc = 1;
	for (int i = i0 + 1; i < argc; i++) {
		const char *a = argv[i];
		#define NEXT (i + 1 < argc ? argv[++i] : "")
		if (!strcmp(a, "--name")) bk_cpy(p.name, sizeof p.name, NEXT);
		else if (!strcmp(a, "--src")) { if (p.nsrc < BK_MAXSRC) bk_cpy(p.src[p.nsrc++], BK_PATH, NEXT); else { fprintf(stderr, "too many --src\n"); return 2; } }
		else if (!strcmp(a, "--exclude")) { if (defexc) { p.nexcl = 0; defexc = 0; } if (p.nexcl < BK_MAXEXC) bk_cpy(p.excl[p.nexcl++], BK_EXCLEN, NEXT); }
		else if (!strcmp(a, "--no-default-excludes")) { p.nexcl = 0; defexc = 0; }
		else if (!strcmp(a, "--dest")) bk_cpy(p.dest, sizeof p.dest, NEXT);
		else if (!strcmp(a, "--kind")) { const char *k = NEXT; p.kind = !strcmp(k, "usb") ? BK_KIND_USB : !strcmp(k, "net") ? BK_KIND_NET : !strcmp(k, "ssh") ? BK_KIND_SSH : BK_KIND_LOCAL; }
		else if (!strcmp(a, "--mount")) bk_cpy(p.dest_mount, sizeof p.dest_mount, NEXT);
		else if (!strcmp(a, "--uuid")) bk_cpy(p.dest_uuid, sizeof p.dest_uuid, NEXT);
		else if (!strcmp(a, "--label")) bk_cpy(p.dest_label, sizeof p.dest_label, NEXT);
		else if (!strcmp(a, "--mode")) p.mode = !strcmp(NEXT, "archive") ? BK_MODE_ARCHIVE : BK_MODE_SNAP;
		else if (!strcmp(a, "--gzip")) p.compress = 1;
		else if (!strcmp(a, "--encrypt")) p.encrypt = 1;
		else if (!strcmp(a, "--freq")) { const char *f = NEXT; p.freq = BK_FREQ_MANUAL; for (int k = 0; k < BK_FREQ_N; k++) if (!strcmp(f, bk_freq_id(k))) p.freq = k; }
		else if (!strcmp(a, "--at")) { if (parse_hm(NEXT, &p.hour, &p.minute)) { fprintf(stderr, "bad --at\n"); return 2; } }
		else if (!strcmp(a, "--weekday")) p.weekday = atoi(NEXT);
		else if (!strcmp(a, "--monthday")) p.monthday = atoi(NEXT);
		else if (!strcmp(a, "--keep")) { if (sscanf(NEXT, "%d,%d,%d,%d", &p.keep_h, &p.keep_d, &p.keep_w, &p.keep_m) != 4) { fprintf(stderr, "bad --keep (hourly,daily,weekly,monthly)\n"); return 2; } }
		else if (!strcmp(a, "--max-size-mb")) p.maxsize_mb = atol(NEXT);
		else if (!strcmp(a, "--autoprune")) p.autoprune = 1;
		else if (!strcmp(a, "--only-ac")) p.onlyac = 1;
		else if (!strcmp(a, "--no-lowprio")) p.lowprio = 0;
		else if (!strcmp(a, "--no-verify")) p.verify = 0;
		else if (!strcmp(a, "--notify")) { const char *k = NEXT; p.notify = !strcmp(k, "always") ? BK_NOTE_ALWAYS : !strcmp(k, "never") ? BK_NOTE_NEVER : BK_NOTE_FAIL; }
		else if (!strcmp(a, "--force")) {}
		else { fprintf(stderr, "pomelo-backup: unknown option %s\n", a); return 2; }
		#undef NEXT
	}
	char err[300];
	if (bk_plan_save(&p, err, sizeof err)) { fprintf(stderr, "pomelo-backup: %s\n", err); return 2; }
	printf(_("已建立計畫 %s\n"), p.id);
	return 0;
}
static int cmd_sched(const char *id, const char *unitdir, int use_sysctl, int remove)
{
	BkPlan p; if (load(id, &p)) return 2;
	char ud[BK_PATH], err[300];
	if (!unitdir) { const char *x = getenv("XDG_CONFIG_HOME"); if (x && *x == '/') snprintf(ud, sizeof ud, "%s/systemd/user", x); else snprintf(ud, sizeof ud, "%s/.config/systemd/user", bk_home()); unitdir = ud; }
	const char *bd = getenv("POMELO_BACKUP_BINDIR"); if (!bd) bd = BINDIR;
	if (remove) { bk_sched_remove(id, unitdir, use_sysctl); return 0; }
	if (bk_sched_install(&p, unitdir, bd, use_sysctl, err, sizeof err)) { fprintf(stderr, "pomelo-backup: %s\n", err); return 2; }
	if (!use_sysctl || !bk_have_systemd_user()) { char c[300]; bk_cron_line(&p, bd, c, sizeof c); if (c[0]) printf("%s\n", c); }
	return 0;
}

int bk_cli_main(int argc, char **argv)
{
	if (argc < 2) return -1;
	int dry = 0, passfd = -1, full = 0, yes = 0, nosys = 0;
	const char *unitdir = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--json")) json = 1;
		else if (!strcmp(argv[i], "--dry-run")) dry = 1;
		else if (!strcmp(argv[i], "--full")) full = 1;
		else if (!strcmp(argv[i], "--yes") || !strcmp(argv[i], "-y")) yes = 1;
		else if (!strcmp(argv[i], "--no-systemctl")) nosys = 1;
		else if (!strcmp(argv[i], "--unit-dir") && i + 1 < argc) unitdir = argv[i + 1];
		else if (!strcmp(argv[i], "--passphrase-fd") && i + 1 < argc) passfd = atoi(argv[i + 1]);
	}
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		#define NEED(n) do { if (i + (n) >= argc) { usage(); return BK_EXIT_FAIL; } } while (0)
		if (!strcmp(a, "--help") || !strcmp(a, "-h")) { usage(); return 0; }
		if (!strcmp(a, "--status")) return cmd_status();
		if (!strcmp(a, "--list")) return cmd_list();
		if (!strcmp(a, "--detect")) return cmd_detect();
		if (!strcmp(a, "--run")) { NEED(1); return cmd_run(argv[i + 1], 0, passfd); }
		if (!strcmp(a, "--estimate")) { NEED(1); return cmd_run(argv[i + 1], 1, passfd); }
		if (!strcmp(a, "--run-all-due")) return cmd_run_due(0);
		if (!strcmp(a, "--run-all")) return cmd_run_due(1);      /* 立刻跑全部（沒暫停、不需要密碼、備份位置有接上的計畫） */
		if (!strcmp(a, "--snapshots")) { NEED(1); return cmd_snapshots(argv[i + 1]); }
		if (!strcmp(a, "--ls")) {                       /* 列出快照裡的一層（還原頁用同一個函式；也用來量時間） */
			NEED(2);
			BkPlan p; if (load(argv[i + 1], &p)) return 2;
			BkEntry *e; int n;
			if (bk_snap_readdir(&p, argv[i + 2], i + 3 < argc && argv[i + 3][0] != '-' ? argv[i + 3] : "", &e, &n)) { fprintf(stderr, "%s\n", _("無法列出這個資料夾")); return 2; }
			for (int k = 0; k < n; k++) printf("%s%s\t%llu\t%ld\n", e[k].name, e[k].isdir ? "/" : "", e[k].size, (long)e[k].mtime);
			free(e);
			return 0;
		}
		if (!strcmp(a, "--restore")) { NEED(2); return cmd_restore(argc, argv, i + 1); }
		if (!strcmp(a, "--new")) { NEED(1); return cmd_new(argc, argv, i + 1); }
		if (!strcmp(a, "--pause") || !strcmp(a, "--resume")) {
			NEED(1);
			BkPlan p; char err[300];
			if (load(argv[i + 1], &p)) return 2;
			p.paused = !strcmp(a, "--pause");
			if (bk_plan_save(&p, err, sizeof err)) { fprintf(stderr, "%s\n", err); return 2; }
			cmd_sched(p.id, unitdir, !nosys && bk_have_systemd_user(), 0);
			printf(p.paused ? _("已暫停 %s\n") : _("已繼續 %s\n"), p.id);
			return 0;
		}
		if (!strcmp(a, "--install-timer")) { NEED(1); return cmd_sched(argv[i + 1], unitdir, !nosys && bk_have_systemd_user(), 0); }
		if (!strcmp(a, "--remove-timer")) { NEED(1); return cmd_sched(argv[i + 1], unitdir, !nosys && bk_have_systemd_user(), 1); }
		if (!strcmp(a, "--verify")) {
			NEED(1);
			BkPlan p; if (load(argv[i + 1], &p)) return 2;
			char snap[48] = "";
			if (i + 2 < argc && argv[i + 2][0] != '-') bk_cpy(snap, sizeof snap, argv[i + 2]);
			else { BkSnap *sn; int n = bk_snap_list(&p, &sn); for (int k = 0; k < n; k++) if (sn[k].ok) { bk_cpy(snap, sizeof snap, sn[k].name); break; } free(sn); }
			if (!snap[0]) { fprintf(stderr, "%s\n", _("沒有可驗證的快照")); return 2; }
			BkVerify v;
			int rc = bk_verify(&p, snap, full, &v);
			printf("%s\n", v.msg);
			for (int k = 0; k < v.nfirst; k++) printf("  %s\n", v.first[k]);
			BkResult r; memset(&r, 0, sizeof r); r.start = r.end = bk_now(); r.status = (rc || v.mismatch) ? 1 : 0; snprintf(r.msg, sizeof r.msg, "%s", v.msg); bk_cpy(r.snap, sizeof r.snap, snap);
			bk_log_append(p.id, &r, "verify");
			return rc ? 2 : (v.mismatch || v.missing) ? 1 : 0;
		}
		if (!strcmp(a, "--prune")) {
			NEED(1);
			BkPlan p; if (load(argv[i + 1], &p)) return 2;
			char rep[4000];
			int n = bk_prune(&p, dry, rep, sizeof rep);
			printf(dry ? _("會刪除 %d 份快照：\n%s") : _("已刪除 %d 份快照：\n%s"), n, rep);
			return 0;
		}
		if (!strcmp(a, "--delete-snapshot")) {
			NEED(2);
			if (!yes) { fprintf(stderr, "%s\n", _("這會永久刪除那份快照；確定的話加上 --yes")); return 2; }
			BkPlan p; if (load(argv[i + 1], &p)) return 2;
			char err[200];
			if (bk_delete_snapshot(&p, argv[i + 2], err, sizeof err)) { fprintf(stderr, "%s\n", err); return 2; }
			printf("%s\n", _("已刪除"));
			return 0;
		}
		if (!strcmp(a, "--delete-plan")) {
			NEED(1);
			BkPlan p; if (load(argv[i + 1], &p)) return 2;
			if (!yes) { fprintf(stderr, "%s\n", _("這會刪除計畫的設定與排程（不會刪除已經做好的備份）；確定的話加上 --yes")); return 2; }
			cmd_sched(p.id, unitdir, !nosys && bk_have_systemd_user(), 1);
			bk_plan_delete_config(p.id);
			printf("%s\n", _("已刪除計畫（備份資料沒有動）"));
			return 0;
		}
		if (!strcmp(a, "--covers")) {                   /* 檔案管理員右鍵用：這個路徑有沒有被某個計畫備份、而且備份位置現在讀得到、至少有一份快照 */
			NEED(1);
			char (*ids)[40] = malloc(64 * 40); int n = bk_plan_list(ids, 64), hit = 0;
			for (int k = 0; k < n && !hit; k++) {
				BkPlan p; char why[200];
				if (bk_plan_load(ids[k], &p, NULL, 0) || p.mode == BK_MODE_ARCHIVE) continue;
				int cov = 0; for (int q = 0; q < p.nsrc; q++) if (bk_path_within(argv[i + 1], p.src[q])) cov = 1;
				if (!cov || !bk_dest_available(&p, why, sizeof why)) continue;
				BkSnap *sn; int m = bk_snap_list(&p, &sn); for (int q = 0; q < m; q++) if (sn[q].ok) hit = 1; free(sn);
			}
			free(ids);
			return hit ? 0 : 1;
		}
		if (!strcmp(a, "--ack")) { int d = 90; if (i + 1 < argc && argv[i + 1][0] != '-') d = atoi(argv[i + 1]); if (d < 1 || d > 3650) d = 90; bk_ack_set(d); printf(_("已標為正常，%d 天後再提醒\n"), d); return 0; }
		if (!strcmp(a, "--unack")) { bk_ack_set(0); return 0; }
		if (!strcmp(a, "--notify-check")) { bk_notify_check(); return 0; }
		if (!strcmp(a, "--warn-days")) { NEED(1); bk_setting_set("warn_days", atoi(argv[i + 1])); return 0; }
		if (!strcmp(a, "--setup") || !strcmp(a, "--page") || !strcmp(a, "--icon") || !strcmp(a, "--restore-file") || !strcmp(a, "--edit")) return -1;
		#undef NEED
	}
	return -1;
}
