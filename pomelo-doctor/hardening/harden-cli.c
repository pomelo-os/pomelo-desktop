/* SPDX-License-Identifier: GPL-3.0-or-later */
/* harden-cli.c — 命令列：安全強化
 *   pomelo-doctor --hardening [--json]                       唯讀：列出各項目的狀態（已套用／未套用／不適用／需要確認）與建議
 *   pomelo-doctor --harden basic|recommended [--only 項目,…] [--confirm-risk] [--yes]
 *                                                            套用（需要管理員；非互動環境必須明確給 --yes，沒有 --yes 一律拒絕）
 *   pomelo-doctor --unharden [項目] [--yes]                  還原
 * 套用前一定先列出要做的事。小柚沒有任何工具會帶 --yes，所以它不能代替使用者按同意；--hardening 是唯讀的，小柚可以查詢。
 * 管理員那一份：不是 root 就經過 pkexec 執行 /usr/libexec/pomelo/pomelo-doctor-harden-admin（polkit 動作 tw.fedora.pomelo.doctor-harden，每次都要輸入密碼）。
 * 測試用：POMELO_DOCTOR_HARDEN_ADMIN＝整條指令（sh -c），取代 pkexec 與管理員那一份（絕不用在真的系統）。 */
#include "../doctor.h"
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <sys/wait.h>

/* 同步執行管理員那一份，收它的輸出。回傳結束碼（126／127＝沒有取得管理員權限）；呼叫者 free(*out) */
int dr_hard_run_admin(const char *op, const char *arg, int confirm_risk, char **out)
{
	int fd[2];
	*out = NULL;
	if (pipe2(fd, O_CLOEXEC)) return 127;
	const char *ov = getenv("POMELO_DOCTOR_HARDEN_ADMIN");
	void (*old_chld)(int) = signal(SIGCHLD, SIG_DFL);   /* 圖形程式若忽略 SIGCHLD，就拿不到結束碼（取消會被誤當成功） */
	pid_t p = fork();
	if (p < 0) { close(fd[0]); close(fd[1]); signal(SIGCHLD, old_chld); return 127; }
	if (p == 0) {
		int nul = open("/dev/null", O_RDWR);
		dup2(fd[1], 1);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
		const char *av[8];
		int k = 0;
		if (ov && *ov) {
			av[k++] = "sh"; av[k++] = "-c"; av[k++] = ov; av[k++] = "sh";
		} else if (geteuid() == 0) {
			av[k++] = "/usr/libexec/pomelo/pomelo-doctor-harden-admin";
		} else {
			av[k++] = "pkexec"; av[k++] = "/usr/libexec/pomelo/pomelo-doctor-harden-admin";
		}
		av[k++] = op;
		if (arg && *arg) av[k++] = arg;
		if (confirm_risk) av[k++] = "--confirm-risk";
		av[k] = NULL;
		execvp(av[0], (char *const *)av);
		_exit(127);
	}
	close(fd[1]);
	size_t cap = 4096, n = 0;
	char *b = malloc(cap);
	for (;;) {
		if (n + 2048 > cap) { cap *= 2; b = realloc(b, cap); }
		ssize_t r = read(fd[0], b + n, cap - n - 1);
		if (r <= 0) break;
		n += (size_t)r;
	}
	b[n] = 0;
	close(fd[0]);
	int st = 0;
	pid_t wr = waitpid(p, &st, 0);
	signal(SIGCHLD, old_chld);
	*out = b;
	if (wr < 0) return 127;
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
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
static const char *stname(int s) { return s == HD_ON ? "on" : s == HD_OFF ? "off" : s == HD_NA ? "na" : s == HD_WARN ? "warn" : "keep"; }

static int list_cmd(int json)
{
	DrHard d[DR_HARD_MAX];
	int n = dr_hard_detect(d, DR_HARD_MAX);
	if (json) {
		printf("{\"items\":[");
		for (int i = 0; i < n; i++) {
			printf("%s{\"id\":", i ? "," : "");
			jstr(stdout, d[i].id);
			printf(",\"level\":\"%s\",\"status\":\"%s\",\"can_apply\":%s,\"restorable\":%s,\"preset\":%s,\"title\":", d[i].level == 1 ? "basic" : "recommended", stname(d[i].status), d[i].can_apply ? "true" : "false", d[i].restorable ? "true" : "false", d[i].preset ? "true" : "false");
			jstr(stdout, d[i].title);
			printf(",\"what\":"); jstr(stdout, d[i].what);
			printf(",\"why\":"); jstr(stdout, d[i].why);
			printf(",\"side_effects\":"); jstr(stdout, d[i].side);
			printf(",\"note\":"); jstr(stdout, d[i].note);
			printf("}");
		}
		printf("],\"strict\":\"later\"}\n");
		return 0;
	}
	int on = 0, todo = 0;
	for (int i = 0; i < n; i++) { if (d[i].status == HD_ON) on++; if (d[i].can_apply) todo++; }
	printf(_("安全強化：%d 項已套用，%d 項可以處理（只讀取狀態，沒有改任何東西）\n\n"), on, todo);
	for (int i = 0; i < n; i++) {
		printf("[%s] %s（%s）%s\n", dr_hard_status_name(d[i].status), d[i].title, d[i].level == 1 ? _("基本") : _("建議"), d[i].preset ? _("　套件預設") : "");
		printf("    %s %s\n", _("檔案／設定："), d[i].what);
		printf("    %s %s\n", _("目前："), d[i].note);
		if (d[i].status == HD_OFF || d[i].status == HD_WARN) { printf("    %s %s\n", _("為什麼："), d[i].why); printf("    %s %s\n", _("可能的副作用："), d[i].side); }
	}
	printf("\n%s\n", _("要套用：pomelo-doctor --harden basic（或 recommended）；要還原：pomelo-doctor --unharden。「嚴格」等級之後的版本提供。"));
	printf("%s\n", _("需要你自己決定、這裡不提供套用的：關閉 SSH 密碼登入（沒有金鑰會把自己鎖在外面）、磁碟加密（裝好系統後不能補）、嚴格防火牆（連出去的連線也限制）。"));
	return 0;
}

static int confirm(int yes, const char *what)
{
	if (yes) return 1;
	if (!isatty(0) || !isatty(1)) {
		fprintf(stderr, "%s\n", _("非互動環境：套用或還原安全設定需要你明確同意，請加上 --yes（確認你已經看過要做的事）。沒有做任何事。"));
		return 0;
	}
	printf("%s\n%s ", what, _("要照這樣做嗎？輸入 yes 確認，其他任何輸入都會取消："));
	fflush(stdout);
	char buf[32] = "";
	if (!fgets(buf, sizeof buf, stdin)) return 0;
	buf[strcspn(buf, "\n")] = 0;
	return !strcmp(buf, "yes");
}

static void show_result(const char *text)
{
	for (const char *l = text; *l; ) {
		const char *nl = strchr(l, '\n');
		size_t ll = nl ? (size_t)(nl - l) : strlen(l);
		char line[900];
		snprintf(line, sizeof line, "%.*s", (int)(ll < sizeof line - 1 ? ll : sizeof line - 1), l);
		char id[40], st[12], msg[800];
		msg[0] = 0;
		if (sscanf(line, "ITEM\t%39[^\t]\t%11[^\t]\t%799[^\n]", id, st, msg) >= 2) printf("  %s：%s %s\n", id, !strcmp(st, "ok") ? _("成功") : !strcmp(st, "skip") ? _("略過") : _("失敗"), msg);
		l = nl ? nl + 1 : l + ll;
	}
}

static int run_and_report(const char *op, const char *arg, int risk, const char *act)
{
	char *out = NULL;
	int rc;
	if (geteuid() == 0 && !getenv("POMELO_DOCTOR_HARDEN_ADMIN")) {
		/* 已經是 root（sudo）：直接做，一樣走同一份程式與白名單檢查 */
		char *argv[4];
		int k = 0;
		argv[k++] = (char *)op;
		if (arg && *arg) argv[k++] = (char *)arg;
		if (risk) argv[k++] = "--confirm-risk";
		char *buf = NULL;
		size_t bl = 0;
		FILE *m = open_memstream(&buf, &bl);
		rc = dr_hard_admin_main(k, argv, m);
		fclose(m);
		out = buf ? buf : strdup("");
	} else rc = dr_hard_run_admin(op, arg, risk, &out);
	if (rc == 126 || rc == 127) { fprintf(stderr, "%s\n", _("沒有取得管理員權限（取消或沒有輸入密碼），沒有做任何事。")); free(out); return 1; }
	show_result(out);
	int ok = dr_hard_record_output(out, act, "cli");
	int bad = 0;
	if (strstr(out, "\tfail\t")) bad = 1;
	free(out);
	if (rc) return rc;
	(void)ok;
	return bad ? 1 : 0;
}

int dr_hard_cli(int argc, char **argv)
{
	int json = 0, yes = 0, risk = 0, mode = 0;
	for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--harden-admin")) return dr_hard_admin_main(argc - i - 1, argv + i + 1, stdout);
	const char *level = NULL, *only = NULL, *target = NULL;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--hardening")) mode = 1;
		else if (!strcmp(a, "--harden")) { mode = 2; if (i + 1 < argc && argv[i + 1][0] != '-') level = argv[++i]; }
		else if (!strcmp(a, "--unharden")) { mode = 3; if (i + 1 < argc && argv[i + 1][0] != '-') target = argv[++i]; }
		else if (!strcmp(a, "--json")) json = 1;
		else if (!strcmp(a, "--yes")) yes = 1;
		else if (!strcmp(a, "--confirm-risk")) risk = 1;
		else if (!strcmp(a, "--only") && i + 1 < argc) only = argv[++i];
	}
	if (!mode) return -1;
	setlocale(LC_ALL, "");
	if (mode == 1) return list_cmd(json);
	if (mode == 2) {
		int lv = level && !strcmp(level, "basic") ? 1 : level && !strcmp(level, "recommended") ? 2 : 0;
		if (!lv) {
			fprintf(stderr, "%s\n", _("用法：pomelo-doctor --harden basic|recommended [--only 項目,…] [--confirm-risk] [--yes]（「嚴格」之後的版本提供）"));
			return 2;
		}
		DrHard d[DR_HARD_MAX];
		int n = dr_hard_detect(d, DR_HARD_MAX);
		char ids[400] = "", plan[4000] = "";
		int sel = 0;
		for (int i = 0; i < n; i++) {
			if (d[i].level > lv && !only) continue;
			if (only) {
				char pat[60];
				snprintf(pat, sizeof pat, ",%s,", d[i].id);
				char hay[420];
				snprintf(hay, sizeof hay, ",%s,", only);
				if (!strstr(hay, pat)) continue;
			}
			if (!d[i].can_apply || (d[i].status != HD_OFF && !(d[i].status == HD_WARN && risk))) {
				if (d[i].status == HD_WARN) { size_t l = strlen(plan); snprintf(plan + l, sizeof plan - l, "- %s：%s %s\n", d[i].title, _("略過（有警告，要套用請加 --confirm-risk）"), d[i].note); }
				continue;
			}
			size_t l = strlen(ids);
			snprintf(ids + l, sizeof ids - l, "%s%s", l ? "," : "", d[i].id);
			l = strlen(plan);
			snprintf(plan + l, sizeof plan - l, "- %s\n    %s %s\n    %s %s\n    %s %s\n", d[i].title, _("檔案／設定："), d[i].what, _("為什麼："), d[i].why, _("可能的副作用："), d[i].side);
			sel++;
		}
		if (only) {   /* 驗證代號，免得打錯字什麼都沒做還以為成功 */
			char o[400];
			snprintf(o, sizeof o, "%s", only);
			for (char *t = strtok(o, ","); t; t = strtok(NULL, ",")) if (!dr_hard_valid_id(t)) { fprintf(stderr, "%s: %s\n", _("不認得的項目"), t); return 2; }
		}
		if (!sel) { printf("%s\n%s", _("沒有需要套用的項目（都已套用、不適用，或需要明確確認）。"), plan); return 0; }
		printf(_("要套用 %d 項：\n%s\n"), sel, plan);
		printf("%s\n", _("套用前會自動備份被動到的檔案（/var/lib/pomelo-doctor/hardening/），隨時可以用 pomelo-doctor --unharden 還原。"));
		if (!confirm(yes, "")) return 3;
		return run_and_report("apply", ids, risk, "apply");
	}
	/* --unharden */
	if (target && !dr_hard_valid_id(target)) { fprintf(stderr, "%s: %s\n", _("不認得的項目"), target); return 2; }
	DrHard d[DR_HARD_MAX];
	int n = dr_hard_detect(d, DR_HARD_MAX), cnt = 0;
	for (int i = 0; i < n; i++) if (d[i].restorable && (!target || !strcmp(target, d[i].id))) { printf("- %s\n", d[i].title); cnt++; }
	if (!cnt) { printf("%s\n", _("沒有可以還原的項目（主機醫生沒有套用過，或已經還原了）。")); return 0; }
	printf("%s\n", _("上面這些項目會照備份還原（你在套用後自己改過的檔案不會被蓋掉）。"));
	if (!confirm(yes, "")) return 3;
	return run_and_report("restore", target, 0, "restore");
}
