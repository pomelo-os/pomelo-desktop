/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ext_cli.c — 外部檢測的命令列（與視窗同等完整，不需要圖形環境）
 *
 * 結束碼：0 沒有中以上的發現；1 有中風險；2 有高或嚴重；3 被拒絕（授權資料過期、不在範圍、沒有確認、驗證失敗）；
 *        64 用法錯誤；130 被 SIGINT／SIGTERM 中止（已輸出完成的部分）。
 * 沒有「--yes」這種繞過：非互動時需要範圍檔列了該目標、授權資料未過期，而且明確帶 --i-am-authorized。 */
#include "ext.h"
#include <ctype.h>
#include <signal.h>
#include <unistd.h>
#include <locale.h>

static volatile int g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }
const char *ext_exit_text(void)
{
	return _("結束碼：0＝沒有中以上的發現；1＝有中風險；2＝有高或嚴重；3＝被拒絕（授權過期、目標不在範圍、沒有確認、驗證失敗）；64＝用法錯誤；130＝被中止（已輸出完成的部分）。");
}
static const char *arg(int argc, char **argv, const char *k)
{
	for (int i = 1; i < argc - 1; i++) if (!strcmp(argv[i], k)) return argv[i + 1];
	return NULL;
}
static int has(int argc, char **argv, const char *k) { for (int i = 1; i < argc; i++) if (!strcmp(argv[i], k)) return 1; return 0; }
static void usage(void)
{
	printf("%s", _(
	"外部檢測（無代理、被動與低風險；用在你被授權的客戶網站與伺服器）\n\n"
	"用法：pomelo-netscan --web 目標[,目標…] (--customer 客戶 | --scope 範圍檔) [選項]\n"
	"  目標：網域、IP、host:port、http(s)://host[:port]。目標必須在範圍檔內明確列出。\n"
	"  --modules 清單          ports,tls,http,files,dns,axfr,cve,ssh；或組合 quick（Port＋TLS＋標頭）、full（階段 1 全部）、host（full＋SSH 唯讀）\n"
	"  --profile 檔            設定檔（modules=、rate=、conc=、ports=）\n"
	"  --ports 清單            Port 掃描清單（預設 common）\n"
	"  --rate N  --conc N      每秒請求數（預設 10、上限 20）與每主機並行（預設 2、上限 4）；超過上限會被拒絕\n"
	"  --i-am-authorized       我確認我有權限檢測這些目標（非互動執行必須帶；互動時會要你輸入 yes）\n"
	"  --verify-methods 清單   控制權驗證方式 file,dns,ssh（預設 file,dns）\n"
	"  --ssh-user 使用者  --ssh-key 金鑰   SSH 主機檢查的登入（也可寫在範圍檔 ssh = 行；不接受密碼，金鑰或 ssh-agent）\n"
	"  --ssh-accept-hostkey SHA256:…   已與客戶確認的 SSH 主機指紋（第一次連線；工具不會自動接受）\n"
	"  --all-targets           檢測範圍檔裡所有目標\n"
	"  --json 檔 | --html 檔 | --text   輸出（預設文字到標準輸出）；--compare 與上一次同客戶的掃描比較\n"
	"  --no-history            不寫歷史（稽核紀錄一定會寫，不能關）\n"
	"  --web-verify 目標       只做控制權驗證（最多一個請求）\n"
	"客戶管理：\n"
	"  --customer-add 名稱 --authorized-by 授權人或書號 --authorized-date YYYY-MM-DD --valid-until YYYY-MM-DD [--note 備註]\n"
	"  --customer-list | --customer-show 名稱 | --customer-allow 名稱 目標 | --customer-profile 名稱 quick|full|host|custom [--modules 清單]\n"
	"  --verify-info 客戶 目標     顯示驗證檔／DNS TXT 的做法與 token\n"
	"  --web-history 客戶          列出歷史；--web-compare 客戶 比較最近兩次\n"
	"  --web-settings              顯示設定；--web-set 鍵 值 修改（寫入前檢查；rate／conc／ver_ttl 有硬上限）\n"));
	printf("%s\n", ext_exit_text());
}
static int prompt_yes(const char *msg)
{
	fprintf(stderr, "%s\n%s ", msg, _("輸入 yes 確認，其他任何輸入取消："));
	char b[40];
	if (!fgets(b, sizeof b, stdin)) return 0;
	ns_trim(b);
	return !strcmp(b, "yes");
}
static int load_scope(int argc, char **argv, ExtScope *s, char *cust, size_t cn)
{
	const char *c = arg(argc, argv, "--customer"), *sf = arg(argc, argv, "--scope");
	char p[700], err[300];
	cust[0] = 0;
	if (c) {
		if (ext_cust_scope_path(c, p, sizeof p)) { fprintf(stderr, "%s\n", _("客戶名稱不合法")); return 64; }
		if (access(p, R_OK)) { fprintf(stderr, _("沒有這個客戶：%s（用 --customer-add 建立）\n"), c); return 64; }
		ns_cpy(cust, cn, c);
	} else if (sf) ns_cpy(p, sizeof p, sf);
	else { fprintf(stderr, "%s\n", _("需要 --customer 客戶 或 --scope 範圍檔：外部檢測只對範圍檔明確列出的目標運作")); return 64; }
	if (ext_scope_load(p, s, err, sizeof err)) { fprintf(stderr, _("範圍檔有問題：%s\n"), err); return 64; }
	if (c) ns_cpy(s->customer, sizeof s->customer, c);
	return 0;
}
static void add_targets(const char *list, ExtTarget *tg, int *nt)
{
	char b[1500];
	ns_cpy(b, sizeof b, list);
	char *sv = NULL;
	for (char *tk = strtok_r(b, ",", &sv); tk && *nt < EXT_MAXTGT; tk = strtok_r(NULL, ",", &sv)) { ns_trim(tk); if (*tk && !ext_target_parse(tk, &tg[*nt])) (*nt)++; else if (*tk) fprintf(stderr, _("略過看不懂的目標：%s\n"), tk); }
}
static void progress(void *u, const char *what, int i, int n)
{
	(void)u;
	if (isatty(2)) fprintf(stderr, "\r[%d/%d] %-40.40s", i + 1, n, what);
}
static int cust_cmds(int argc, char **argv)
{
	char err[300];
	const char *n;
	if ((n = arg(argc, argv, "--customer-add"))) {
		const char *by = arg(argc, argv, "--authorized-by"), *ad = arg(argc, argv, "--authorized-date"), *vu = arg(argc, argv, "--valid-until"), *nt = arg(argc, argv, "--note");
		if (!by || !ad || !vu) { fprintf(stderr, "%s\n", _("需要 --authorized-by、--authorized-date、--valid-until（授權人或書號、授權日期、有效期限）")); return 64; }
		if (ext_cust_create(n, by, ad, nt, err, sizeof err)) { fprintf(stderr, "%s\n", err); return 64; }
		char p[700];
		ExtScope s;
		ext_cust_scope_path(n, p, sizeof p);
		if (ext_scope_load(p, &s, err, sizeof err)) { fprintf(stderr, "%s\n", err); return 64; }
		ns_cpy(s.valid_until, sizeof s.valid_until, vu);
		ext_scope_save(p, &s);
		if (ext_scope_load(p, &s, err, sizeof err)) { fprintf(stderr, _("日期格式不對：%s\n"), err); return 64; }
		printf(_("已建立客戶「%s」：%s\n下一步：--customer-allow \"%s\" 目標 加入範圍；--verify-info \"%s\" 目標 看驗證方式。\n"), n, p, n, n);
		return 0;
	}
	if (has(argc, argv, "--customer-list")) {
		char names[64][64];
		int k = ext_cust_list(names, 64);
		for (int i = 0; i < k; i++) {
			char p[700], why[200];
			ExtScope s;
			ext_cust_scope_path(names[i], p, sizeof p);
			const char *st = _("正常");
			if (ext_scope_load(p, &s, err, sizeof err)) st = _("範圍檔有誤");
			else if (ext_auth_check(&s, time(NULL), why, sizeof why)) st = s.n ? _("授權過期或不完整：不能執行") : _("尚未加入任何目標");
			printf("%s\t%s\t%s %s\n", names[i], st, _("有效至"), s.valid_until[0] ? s.valid_until : "-");
		}
		if (!k) printf("%s\n", _("還沒有客戶。用 --customer-add 建立。"));
		return 0;
	}
	if ((n = arg(argc, argv, "--customer-show"))) {
		char p[700];
		ExtScope s;
		if (ext_cust_scope_path(n, p, sizeof p) || ext_scope_load(p, &s, err, sizeof err)) { fprintf(stderr, "%s\n", err[0] ? err : _("沒有這個客戶")); return 64; }
		char *t = ns_read_file(p, NULL);
		printf("%s", t ? t : "");
		free(t);
		return 0;
	}
	if ((n = arg(argc, argv, "--customer-allow"))) {
		const char *tg = NULL;
		for (int i = 1; i < argc - 2; i++) if (!strcmp(argv[i], "--customer-allow")) tg = argv[i + 2];
		char p[700];
		ExtScope s;
		if (!tg || ext_cust_scope_path(n, p, sizeof p) || ext_scope_load(p, &s, err, sizeof err)) { fprintf(stderr, "%s\n", err[0] ? err : _("用法：--customer-allow 客戶 目標")); return 64; }
		char *t = ns_read_file(p, NULL), *nt = malloc((t ? strlen(t) : 0) + 400);
		if (!nt) return 1;
		snprintf(nt, (t ? strlen(t) : 0) + 400, "%s%sallow %s\n", t ? t : "", t && *t && t[strlen(t) - 1] != '\n' ? "\n" : "", tg);
		ExtScope s2;
		if (ext_scope_parse(nt, &s2, err, sizeof err)) { fprintf(stderr, _("不接受：%s\n"), err); free(t); free(nt); return 64; }
		ns_atomic_write(p, nt, strlen(nt));
		printf(_("已加入範圍：%s\n"), tg);
		free(t); free(nt);
		return 0;
	}
	if ((n = arg(argc, argv, "--customer-profile"))) {
		const char *pf = NULL;
		for (int i = 1; i < argc - 2; i++) if (!strcmp(argv[i], "--customer-profile")) pf = argv[i + 2];
		char p[700];
		ExtScope s;
		if (!pf || ext_cust_scope_path(n, p, sizeof p) || ext_scope_load(p, &s, err, sizeof err)) { fprintf(stderr, "%s\n", err[0] ? err : _("用法：--customer-profile 客戶 quick|full|host|custom")); return 64; }
		char m[200];
		if (ext_settings_check("preset", pf, m, sizeof m)) { fprintf(stderr, "%s\n", m); return 64; }
		ns_cpy(s.profile, sizeof s.profile, pf);
		const char *ml = arg(argc, argv, "--modules");
		if (ml) { unsigned mk; if (ext_mod_parse(ml, &mk, m, sizeof m)) { fprintf(stderr, "%s\n", m); return 64; } ns_cpy(s.modules, sizeof s.modules, ml); }
		ext_scope_save(p, &s);
		printf(_("已設定客戶「%s」的預設模組組合：%s\n"), n, pf);
		return 0;
	}
	if ((n = arg(argc, argv, "--verify-info"))) {
		const char *h = NULL;
		for (int i = 1; i < argc - 2; i++) if (!strcmp(argv[i], "--verify-info")) h = argv[i + 2];
		char p[700], b[1500];
		ExtScope s;
		if (!h || ext_cust_scope_path(n, p, sizeof p) || ext_scope_load(p, &s, err, sizeof err)) { fprintf(stderr, "%s\n", err[0] ? err : _("用法：--verify-info 客戶 目標")); return 64; }
		ext_verify_instructions(&s, h, b, sizeof b);
		printf("%s\n", b);
		return 0;
	}
	if ((n = arg(argc, argv, "--web-history")) || (n = arg(argc, argv, "--web-compare"))) {
		char names[64][64];
		int k = ext_hist_list(n, names, 64);
		if (has(argc, argv, "--web-history")) { for (int i = 0; i < k; i++) printf("%s\n", names[i]); if (!k) printf("%s\n", _("沒有歷史")); return 0; }
		if (k < 2) { fprintf(stderr, "%s\n", _("需要至少兩次掃描才能比較")); return 64; }
		ExtResult a, b;
		ExtDiff d;
		if (ext_hist_load(n, names[1], &a) || ext_hist_load(n, names[0], &b)) return 64;
		ext_diff(&a, &b, &d);
		printf(_("比較 %s → %s\n"), names[1], names[0]);
		ext_report_diff_text(&d, stdout);
		ext_diff_free(&d); er_free(&a); er_free(&b);
		return 0;
	}
	if (has(argc, argv, "--web-settings")) {
		ExtSettings s;
		ext_settings_load(&s);
		printf("preset=%s\nmodules=%s\nrate=%d（上限 %d）\nconc=%d（上限 %d）\nver_file=%d\nver_dns=%d\nver_ssh=%d\nver_ttl=%d（上限 %d）\nfmt=%s\nrpt_src=%d\nrpt_req=%d\nlang=%s\nssh_key=%s\nssh_known=%s\nssh_timeout=%d\naudit_keep_days=%d（只能延長）\n",
		       s.preset, s.modules, s.rate, EXT_RATE_MAX, s.conc, EXT_CONC_MAX, s.ver_file, s.ver_dns, s.ver_ssh, s.ver_ttl, EV_TTL_MAX, s.fmt, s.rpt_src, s.rpt_req, s.lang, s.ssh_key, s.ssh_known, s.ssh_timeout, s.audit_keep_days);
		char p[700];
		ext_audit_path(NULL, p, sizeof p);
		printf("audit_log=%s\n", p);
		return 0;
	}
	if (has(argc, argv, "--web-set")) {
		const char *k = NULL, *v = NULL;
		for (int i = 1; i < argc - 2; i++) if (!strcmp(argv[i], "--web-set")) { k = argv[i + 1]; v = argv[i + 2]; }
		char m[200];
		if (!k || !v) { fprintf(stderr, "%s\n", _("用法：--web-set 鍵 值")); return 64; }
		if (ext_settings_check(k, v, m, sizeof m)) { fprintf(stderr, "%s\n", m); return 64; }
		char key[80];
		snprintf(key, sizeof key, "ext.%s", k);
		ns_conf_set(key, v);
		printf(_("已設定 %s=%s\n"), k, v);
		return 0;
	}
	return -1;
}
int ext_web_cli(int argc, char **argv)
{
	setlocale(LC_ALL, "");
	if (has(argc, argv, "--web-help")) { usage(); return 0; }
	int rc0 = cust_cmds(argc, argv);
	if (rc0 >= 0) return rc0;
	const char *tl = arg(argc, argv, "--web"), *vt = arg(argc, argv, "--web-verify");
	if (!tl && !vt) return -1;
	if (has(argc, argv, "--help") || has(argc, argv, "-h")) { usage(); return 0; }
	ExtScope sc;
	char cust[64];
	int r = load_scope(argc, argv, &sc, cust, sizeof cust);
	if (r) return r;
	ExtSettings st;
	ext_settings_load(&st);
	ExtTarget tg[EXT_MAXTGT];
	int nt = 0;
	if (tl) add_targets(tl, tg, &nt);
	if (vt) add_targets(vt, tg, &nt);
	if (has(argc, argv, "--all-targets")) {
		for (int i = 0; i < sc.n && nt < EXT_MAXTGT; i++) {
			if (sc.e[i].kind == 0) { snprintf(tg[nt].host, sizeof tg[nt].host, "%s", sc.e[i].name); tg[nt].port = 0; tg[nt].scheme = 0; nt++; }
			else for (uint32_t a = sc.e[i].base; a < sc.e[i].base + (1u << (32 - sc.e[i].prefix)) && nt < EXT_MAXTGT; a++) { memset(&tg[nt], 0, sizeof tg[nt]); ns_ip_str(a, tg[nt].host); nt++; }
		}
	}
	if (!nt) { fprintf(stderr, "%s\n", _("沒有可用的目標")); return 64; }
	ExtRun run;
	memset(&run, 0, sizeof run);
	int rate = st.rate, conc = st.conc;
	char err[300], m[200];
	/* 模組：--modules > --profile > 客戶設定 > 全域預設 */
	unsigned mk = 0;
	const char *ml = arg(argc, argv, "--modules"), *pf = arg(argc, argv, "--profile");
	if (pf) { if (ext_profile_load(pf, &run, &rate, &conc, err, sizeof err)) { fprintf(stderr, "%s\n", err); return 64; } mk = run.mods; }
	if (ml) { if (ext_mod_parse(ml, &mk, m, sizeof m)) { fprintf(stderr, "%s\n", m); return 64; } }
	if (!mk) {
		if (!strcmp(sc.profile, "custom") && sc.modules[0]) ext_mod_parse(sc.modules, &mk, m, sizeof m);
		else if (sc.profile[0] && strcmp(sc.profile, "custom")) mk = ext_mod_preset(sc.profile);
		else if (!strcmp(st.preset, "custom") && st.modules[0]) ext_mod_parse(st.modules, &mk, m, sizeof m);
		else mk = ext_mod_preset(st.preset);
	}
	run.mods = mk ? mk : ext_mod_preset("quick");
	const char *rs = arg(argc, argv, "--rate"), *cs = arg(argc, argv, "--conc");
	if (rs) { if (ext_settings_check("rate", rs, m, sizeof m)) { fprintf(stderr, "%s\n", m); return 64; } rate = atoi(rs); }
	if (cs) { if (ext_settings_check("conc", cs, m, sizeof m)) { fprintf(stderr, "%s\n", m); return 64; } conc = atoi(cs); }
	if (arg(argc, argv, "--ports")) ns_cpy(run.ports, sizeof run.ports, arg(argc, argv, "--ports"));
	run.ver_methods = (st.ver_file ? 1u << EV_FILE : 0) | (st.ver_dns ? 1u << EV_DNS : 0) | (st.ver_ssh ? 1u << EV_SSH : 0);
	const char *vm = arg(argc, argv, "--verify-methods");
	if (vm) {
		run.ver_methods = 0;
		char b[100];
		ns_cpy(b, sizeof b, vm);
		char *sv = NULL;
		for (char *tk = strtok_r(b, ",", &sv); tk; tk = strtok_r(NULL, ",", &sv)) {
			if (!strcmp(tk, "file")) run.ver_methods |= 1u << EV_FILE; else if (!strcmp(tk, "dns")) run.ver_methods |= 1u << EV_DNS; else if (!strcmp(tk, "ssh")) run.ver_methods |= 1u << EV_SSH;
			else { fprintf(stderr, _("不認得的驗證方式：%s（file、dns、ssh）\n"), tk); return 64; }
		}
	}
	const char *su = arg(argc, argv, "--ssh-user"), *sk = arg(argc, argv, "--ssh-key"), *fp = arg(argc, argv, "--ssh-accept-hostkey");
	if (su || sk) {
		run.has_ssh = 1;
		if (su) ns_cpy(run.ssh.user, sizeof run.ssh.user, su);
		if (sk) ns_cpy(run.ssh.key, sizeof run.ssh.key, sk);
		else if (st.ssh_key[0]) ns_cpy(run.ssh.key, sizeof run.ssh.key, st.ssh_key);
		run.ssh.port = 22;
		if (su && strspn(su, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.") != strlen(su)) { fprintf(stderr, "%s\n", _("SSH 使用者名稱不合法")); return 64; }
	}
	if (fp) { if (strncmp(fp, "SHA256:", 7) || strlen(fp) > 90) { fprintf(stderr, "%s\n", _("指紋要寫成 SHA256:…")); return 64; } ns_cpy(run.ssh_accept_fp, sizeof run.ssh_accept_fp, fp); }
	if ((run.mods & (1u << EM_SSH)) && !run.has_ssh && !sc.nssh) { fprintf(stderr, "%s\n", _("選了 ssh 模組，但沒有登入資訊：在範圍檔加 ssh = 主機 使用者 金鑰，或帶 --ssh-user／--ssh-key")); return 64; }
	/* 預檢：授權資料、範圍（尚未送任何封包） */
	char why[300];
	ExtResult R;
	memset(&R, 0, sizeof R);
	ns_cpy(R.customer, sizeof R.customer, sc.customer);
	R.t0 = time(NULL);
	if (ext_auth_check(&sc, time(NULL), why, sizeof why)) {
		fprintf(stderr, _("拒絕：%s\n"), why);
		ns_cpy(R.modules, sizeof R.modules, "-"); R.denied = 1;
		ext_audit(cust, "DENY-auth", &sc, &R, "-");
		return 3;
	}
	for (int i = 0; i < nt; i++) if (!ext_scope_has(&sc, tg[i].host)) {
		fprintf(stderr, _("拒絕：目標「%s」不在範圍檔內。沒有送出任何封包。\n"), tg[i].host);
		for (int k = 0; k < nt && R.ntarget < EXT_MAXTGT; k++) ns_cpy(R.target[R.ntarget++], 256, tg[k].host);
		ns_cpy(R.modules, sizeof R.modules, "-"); R.denied = 1;
		ext_audit(cust, "DENY-scope", &sc, &R, "-");
		return 3;
	}
	/* 確認：這一次執行，執行者本人 */
	char sum[2000];
	char tgs[700] = "", mods[160] = "";
	for (int i = 0; i < nt; i++) { strncat(tgs, tg[i].host, sizeof tgs - strlen(tgs) - 1); if (i < nt - 1) strncat(tgs, "、", sizeof tgs - strlen(tgs) - 1); }
	for (int i = 0; i < ext_mod_count(); i++) if (run.mods & (1u << i)) { if (mods[0]) strcat(mods, ","); strncat(mods, ext_mod_key[i < EM_N ? i : 0], sizeof mods - strlen(mods) - 1); }
	snprintf(sum, sizeof sum, _("即將檢測：%s\n模組：%s；速率上限 %d／秒，每主機並行 %d\n授權資料：客戶 %s；授權人 %s；授權日期 %s；有效至 %s\n只做被動與低風險檢測；不猜密碼、不利用弱點、不做壓力測試。結果與紀錄只存在本機。"), tgs, mods, rate, conc, sc.customer, sc.auth_by, sc.auth_date, sc.valid_until);
	const char *how = "cli-flag";
	if (!has(argc, argv, "--i-am-authorized")) {
		if (!isatty(0)) {
			fprintf(stderr, "%s\n", _("拒絕：非互動執行必須帶 --i-am-authorized（並且目標已在範圍檔、授權資料未過期）。沒有送出任何封包。"));
			ns_cpy(R.modules, sizeof R.modules, "-"); R.denied = 1;
			for (int k = 0; k < nt && R.ntarget < EXT_MAXTGT; k++) ns_cpy(R.target[R.ntarget++], 256, tg[k].host);
			ext_audit(cust, "DENY-noconfirm", &sc, &R, "-");
			return 3;
		}
		if (!prompt_yes(sum)) { fprintf(stderr, "%s\n", _("已取消，沒有送出任何封包。")); return 3; }
		how = "cli-prompt";
	}
	ExtCtx c;
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	ext_ctx_init(&c, &sc, rate, conc, &g_stop);
	c.ver_ttl = st.ver_ttl;
	ext_ctx_load_cache(&c);
	ext_authorize(&c, how);
	ExtRules rules;
	ext_rules_load(&rules);
	run.rules = &rules;
	for (int i = 0; i < rules.nerr && i < 8; i++) fprintf(stderr, "%s\n", rules.err[i]);
	if (vt && !tl) {
		/* 只做驗證 */
		int rc = 0;
		for (int i = 0; i < nt; i++) {
			char vw[400];
			ExtSshEnt *se = NULL;
			for (int k = 0; k < sc.nssh; k++) if (!strcmp(sc.ssh[k].host, tg[i].host)) se = &sc.ssh[k];
			if (!se && run.has_ssh) { se = &run.ssh; ns_cpy(se->host, sizeof se->host, tg[i].host); }
			ns_cpy(c.ssh_accept_fp, sizeof c.ssh_accept_fp, run.ssh_accept_fp);
			int mth = ext_verify(&c, &tg[i], run.ver_methods ? run.ver_methods : 1u << EV_FILE | 1u << EV_DNS, se, vw, sizeof vw);
			if (mth) printf(_("%s：驗證通過（%s）\n"), tg[i].host, mth == EV_EXEMPT ? _("本機／私有目標，免驗證") : mth == EV_FILE ? _("網站驗證檔") : mth == EV_DNS ? "DNS TXT" : "SSH");
			else { printf(_("%s：驗證失敗：%s\n"), tg[i].host, vw); rc = 3; }
		}
		ExtResult vr;
		memset(&vr, 0, sizeof vr);
		vr.t0 = time(NULL); vr.n_conn = c.n_conn; vr.n_dns = c.n_dns; vr.denied = rc ? 1 : 0;
		ns_cpy(vr.modules, sizeof vr.modules, "verify");
		for (int i = 0; i < nt && vr.ntarget < EXT_MAXTGT; i++) ns_cpy(vr.target[vr.ntarget++], 256, tg[i].host);
		ext_audit(cust, "VERIFY", &sc, &vr, how);
		ext_rules_free(&rules);
		return rc;
	}
	/* 與上一次比較用：先讀最近的歷史（儲存前） */
	ExtResult prev;
	int have_prev = 0;
	if (has(argc, argv, "--compare")) { char names[8][64]; if (ext_hist_list(cust, names, 8) > 0 && !ext_hist_load(cust, names[0], &prev)) have_prev = 1; }
	memset(&R, 0, sizeof R);
	ext_run(&c, tg, nt, &run, &R, progress, NULL);
	if (isatty(2)) fprintf(stderr, "\r%60s\r", "");
	ext_result_scrub(&R, &sc);
	ext_audit(cust, R.interrupted ? "SCAN-interrupted" : "SCAN", &sc, &R, how);
	if (!has(argc, argv, "--no-history")) { char hp[800]; ext_hist_save(cust, &R, hp, sizeof hp); }
	ExtDiff d;
	memset(&d, 0, sizeof d);
	if (have_prev) ext_diff(&prev, &R, &d);
	const char *jf = arg(argc, argv, "--json"), *hf = arg(argc, argv, "--html");
	int printed = 0;
	if (jf) { FILE *f = !strcmp(jf, "-") ? stdout : fopen(jf, "w"); if (f) { ext_report_json(&R, f); if (f != stdout) fclose(f); printed = 1; } else fprintf(stderr, _("無法寫入 %s\n"), jf); }
	if (hf) { FILE *f = !strcmp(hf, "-") ? stdout : fopen(hf, "w"); if (f) { ext_report_html(&R, f, have_prev ? &d : NULL); if (f != stdout) fclose(f); printed = 1; } else fprintf(stderr, _("無法寫入 %s\n"), hf); }
	if (!printed || has(argc, argv, "--text")) ext_report_text(&R, stdout, isatty(1));
	if (have_prev) { printf("\n%s\n", _("與上一次掃描比較：")); ext_report_diff_text(&d, stdout); }
	int rc = R.interrupted ? 130 : R.denied ? 3 : ext_exit_code(&R);
	if (R.interrupted) fprintf(stderr, "%s\n", _("已中止：上面是已完成的部分。"));
	ext_diff_free(&d);
	if (have_prev) er_free(&prev);
	er_free(&R);
	ext_rules_free(&rules);
	ext_ctx_free(&c);
	return rc;
}
