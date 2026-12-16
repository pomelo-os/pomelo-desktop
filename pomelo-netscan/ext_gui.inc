/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ext_gui.inc — 「外部檢測」分頁（由 gui.c 引入；共用 gui.c 的繪圖小工具與調色盤）
 *
 * 無代理的客戶網站／伺服器檢測。三個子頁：檢測、客戶與授權、設定。
 * 閘門在 ext_core.c：這裡只負責收集輸入並讓「執行者本人」按確認——沒有任何程式、腳本或小柚能代按。 */

enum { XP_SCAN, XP_CUST, XP_SET };
static int xp = XP_SCAN, xs_scroll[3], xs_h[3];
static char x_cust[64], x_targets[400];
static unsigned x_mods;
static int x_preset = 0;                    /* 0 快速、1 完整、2 含主機檢查、3 自訂 */
static ExtScope x_scope;
static int x_scope_ok;
static char x_scope_err[300], x_auth_err[300];
static ExtSettings x_set;
static int x_set_loaded;
static ExtResult x_R;
static int x_have;
static ExtDiff x_D;
static int x_have_diff;
static pthread_t x_th;
static volatile int x_busy, x_done, x_stop;
static int x_job_kind;                      /* 0 檢測、1 只驗證 */
static char x_vkey[64], x_ver_tg[400];
static char x_prog[200], x_ver_lines[8][300];
static int x_nver_lines;
static int x_confirm;                       /* 0 無、1 確認視窗、2 SSH 指紋視窗 */
static char x_accept_fp[96], x_fp_seen[120];
static int x_sel_row = -1;
static char x_run_cust[64];
static ExtTarget x_run_tg[EXT_MAXTGT];
static int x_run_nt;
static ExtRun x_run;
static ExtRules x_rules;
static int x_rules_loaded;
/* 客戶表單 */
static char xf_name[64], xf_by[96], xf_date[16], xf_until[16], xf_note[200], xf_allow[100], xf_ssh[300], xf_msg[300];
static int xf_new, x_wheel_used, x_list_scroll;
/* 設定表單 */
static char xs_rate[8], xs_conc[8], xs_ttl[8], xs_lang[8], xs_key[300], xs_known[300], xs_sshto[8], xs_keep[8], xs_modules[160], xs_msg[200];
static int xs_ver_file, xs_ver_dns, xs_ver_ssh, xs_rpt_src, xs_rpt_req, xs_preset, xs_fmt;
static int xs_inited;

static const char *const xmod_preset_names[] = { N_("快速"), N_("完整"), N_("含主機檢查"), N_("自訂") };
static const char *const xmod_preset_keys[] = { "quick", "full", "host", "custom" };

static int x_preset_of(const char *k) { for (int i = 0; i < 4; i++) if (!strcmp(xmod_preset_keys[i], k)) return i; return 0; }
static void x_apply_preset(int p) { x_preset = p; if (p < 3) x_mods = ext_mod_preset(xmod_preset_keys[p]); }

static void x_load_scope(void)
{
	x_scope_ok = 0; x_scope_err[0] = 0; x_auth_err[0] = 0;
	memset(&x_scope, 0, sizeof x_scope);
	if (!x_cust[0]) return;
	char p[700];
	if (ext_cust_scope_path(x_cust, p, sizeof p)) return;
	if (ext_scope_load(p, &x_scope, x_scope_err, sizeof x_scope_err)) return;
	ns_cpy(x_scope.customer, sizeof x_scope.customer, x_cust);
	x_scope_ok = 1;
	ext_auth_check(&x_scope, time(NULL), x_auth_err, sizeof x_auth_err);
	/* 這個客戶記住的模組組合；沒有就用全域預設 */
	if (x_scope.profile[0]) {
		x_preset = x_preset_of(x_scope.profile);
		if (x_preset == 3) { char e[100]; ext_mod_parse(x_scope.modules, &x_mods, e, sizeof e); } else x_mods = ext_mod_preset(x_scope.profile);
	} else x_apply_preset(x_preset_of(x_set.preset));
	ns_cpy(xf_name, sizeof xf_name, x_scope.customer); ns_cpy(xf_by, sizeof xf_by, x_scope.auth_by); ns_cpy(xf_date, sizeof xf_date, x_scope.auth_date);
	ns_cpy(xf_until, sizeof xf_until, x_scope.valid_until); ns_cpy(xf_note, sizeof xf_note, x_scope.note);
}
static void x_init(void)
{
	if (x_set_loaded) return;
	x_set_loaded = 1;
	ext_settings_load(&x_set);
	x_apply_preset(x_preset_of(x_set.preset));
	char names[64][64];
	int n = ext_cust_list(names, 64);
	if (n && !x_cust[0]) ns_cpy(x_cust, sizeof x_cust, names[0]);
	x_load_scope();
}
static void x_settings_to_form(void)
{
	snprintf(xs_rate, sizeof xs_rate, "%d", x_set.rate); snprintf(xs_conc, sizeof xs_conc, "%d", x_set.conc);
	snprintf(xs_ttl, sizeof xs_ttl, "%d", x_set.ver_ttl / 3600 ? x_set.ver_ttl / 3600 : 1);
	ns_cpy(xs_lang, sizeof xs_lang, x_set.lang); ns_cpy(xs_key, sizeof xs_key, x_set.ssh_key); ns_cpy(xs_known, sizeof xs_known, x_set.ssh_known);
	snprintf(xs_sshto, sizeof xs_sshto, "%d", x_set.ssh_timeout); snprintf(xs_keep, sizeof xs_keep, "%d", x_set.audit_keep_days);
	ns_cpy(xs_modules, sizeof xs_modules, x_set.modules);
	xs_ver_file = x_set.ver_file; xs_ver_dns = x_set.ver_dns; xs_ver_ssh = x_set.ver_ssh; xs_rpt_src = x_set.rpt_src; xs_rpt_req = x_set.rpt_req;
	xs_preset = x_preset_of(x_set.preset); xs_fmt = !strcmp(x_set.fmt, "json") ? 1 : !strcmp(x_set.fmt, "text") ? 2 : 0;
	xs_inited = 1;
}

/* ---------------------------------------------------------------- 工作執行緒 */
static void x_progress(void *u, const char *what, int i, int n) { (void)u; snprintf(x_prog, sizeof x_prog, "[%d/%d] %s", i + 1, n, what); }
static void *x_job_main(void *a)
{
	(void)a;
	ExtCtx *c = calloc(1, sizeof *c);
	ExtScope *sc = &x_scope;
	if (!c) { x_done = 1; return NULL; }
	ext_ctx_init(c, sc, x_set.rate, x_set.conc, &x_stop);
	c->ver_ttl = x_set.ver_ttl;
	ext_ctx_load_cache(c);
	ext_authorize(c, "dialog");                 /* 只在使用者按下確認視窗的按鈕之後才會進到這裡 */
	ns_cpy(c->ssh_accept_fp, sizeof c->ssh_accept_fp, x_accept_fp);
	if (!x_rules_loaded) { ext_rules_load(&x_rules); x_rules_loaded = 1; }
	if (x_job_kind == 1) {
		x_nver_lines = 0;
		for (int i = 0; i < x_run_nt && x_nver_lines < 8; i++) {
			char vw[400];
			ExtSshEnt *se = NULL;
			for (int k = 0; k < sc->nssh; k++) if (!strcmp(sc->ssh[k].host, x_run_tg[i].host)) se = &sc->ssh[k];
			if (!se && x_run.has_ssh) { se = &x_run.ssh; ns_cpy(se->host, sizeof se->host, x_run_tg[i].host); }
					int m = ext_verify(c, &x_run_tg[i], x_run.ver_methods ? x_run.ver_methods : (1u << EV_FILE | 1u << EV_DNS), se, vw, sizeof vw);
			if (m) snprintf(x_ver_lines[x_nver_lines++], sizeof x_ver_lines[0], "1\t%s\t%s", x_run_tg[i].host, m == EV_EXEMPT ? _("本機／私有目標，免驗證") : m == EV_FILE ? _("驗證通過：網站驗證檔") : m == EV_DNS ? _("驗證通過：DNS TXT") : _("驗證通過：SSH 登入"));
			else snprintf(x_ver_lines[x_nver_lines++], sizeof x_ver_lines[0], "0\t%s\t%s", x_run_tg[i].host, vw);
		}
		ExtResult vr;
		memset(&vr, 0, sizeof vr);
		ns_cpy(vr.customer, sizeof vr.customer, sc->customer);
		vr.t0 = time(NULL); vr.n_conn = c->n_conn; vr.n_dns = c->n_dns; ns_cpy(vr.modules, sizeof vr.modules, "verify");
		for (int i = 0; i < x_run_nt && vr.ntarget < EXT_MAXTGT; i++) ns_cpy(vr.target[vr.ntarget++], 256, x_run_tg[i].host);
		ext_audit(x_run_cust, "VERIFY", sc, &vr, "dialog");
	} else {
		ExtResult *R = &x_R;
		er_free(R);
		memset(R, 0, sizeof *R);
		ns_cpy(R->customer, sizeof R->customer, sc->customer);
		x_run.rules = &x_rules;
		ext_run(c, x_run_tg, x_run_nt, &x_run, R, x_progress, NULL);
	}
	ext_ctx_free(c);
	free(c);
	__atomic_store_n(&x_done, 1, __ATOMIC_RELEASE);
	return NULL;
}
static void x_finish(void)
{
	pthread_join(x_th, NULL);
	x_busy = 0; x_done = 0; x_prog[0] = 0; x_vkey[0] = 0;
	if (x_job_kind == 1) { ns_cpy(x_ver_tg, sizeof x_ver_tg, x_targets); return; }
	ExtScope *sc = &x_scope;
	ext_result_scrub(&x_R, sc);
	ext_audit(x_run_cust, x_R.interrupted ? "SCAN-interrupted" : "SCAN", sc, &x_R, "dialog");
	ExtResult prev;
	int hp = 0;
	char names[8][64];
	if (ext_hist_list(x_run_cust, names, 8) > 0 && !ext_hist_load(x_run_cust, names[0], &prev)) hp = 1;
	char path[800];
	ext_hist_save(x_run_cust, &x_R, path, sizeof path);
	ext_diff_free(&x_D);
	x_have_diff = 0;
	if (hp) { ext_diff(&prev, &x_R, &x_D); x_have_diff = 1; er_free(&prev); }
	x_have = 1; x_sel_row = -1; x_list_scroll = 0; x_fp_seen[0] = 0;
	for (int i = 0; i < x_R.n; i++) if (!strcmp(x_R.f[i].id, "ssh.hostkey.unconfirmed")) { const char *s = strstr(x_R.f[i].evidence, "SHA256:"); if (s) snprintf(x_fp_seen, sizeof x_fp_seen, "%.100s", s); }
	toast("%s", x_R.interrupted ? _("已停止：顯示已完成的部分") : _("檢測完成"));
}

/* 按下「開始」：只做檢查並開確認視窗；不送任何封包 */
static void x_prepare(int kind)
{
	x_job_kind = kind;
	if (!x_scope_ok) { toast("%s", _("請先選擇客戶（或到「客戶與授權」建立）")); return; }
	if (x_auth_err[0]) { toast("%s", x_auth_err); return; }
	x_run_nt = 0;
	char b[400];
	ns_cpy(b, sizeof b, x_targets);
	char *sv = NULL;
	for (char *tk = strtok_r(b, ", ", &sv); tk && x_run_nt < EXT_MAXTGT; tk = strtok_r(NULL, ", ", &sv)) {
		if (ext_target_parse(tk, &x_run_tg[x_run_nt])) { toast(_("看不懂的目標：%s"), tk); return; }
		if (!ext_scope_has(&x_scope, x_run_tg[x_run_nt].host)) { toast(_("「%s」不在這個客戶的範圍內：先到「客戶與授權」加入"), x_run_tg[x_run_nt].host); return; }
		x_run_nt++;
	}
	if (!x_run_nt) { toast("%s", _("請輸入要檢測的目標")); return; }
	if (!x_mods) { toast("%s", _("至少要選一個檢測項目")); return; }
	memset(&x_run, 0, sizeof x_run);
	x_run.mods = x_mods;
	x_run.ver_methods = (x_set.ver_file ? 1u << EV_FILE : 0) | (x_set.ver_dns ? 1u << EV_DNS : 0) | (x_set.ver_ssh ? 1u << EV_SSH : 0);
	if ((x_mods & (1u << EM_SSH)) && !x_scope.nssh && !x_set.ssh_key[0]) { toast("%s", _("選了主機檢查：請先在「客戶與授權」加入 SSH 登入資訊（主機、使用者、金鑰路徑）")); return; }
	if (x_set.ssh_key[0]) { x_run.has_ssh = 1; ns_cpy(x_run.ssh.key, sizeof x_run.ssh.key, x_set.ssh_key); x_run.ssh.port = 22; }
	ns_cpy(x_run.ssh_accept_fp, sizeof x_run.ssh_accept_fp, x_accept_fp);
	ns_cpy(x_run_cust, sizeof x_run_cust, x_cust);
	x_confirm = 1;
}
static void x_start_job(void)
{
	x_confirm = 0; x_stop = 0; x_busy = 1; x_done = 0; x_prog[0] = 0;
	if (x_job_kind == 0) { x_have = 0; }
	pthread_create(&x_th, NULL, x_job_main, NULL);
	pm_ui_redraw(U);
	pm_ui_tick_ms(250);          /* 背景執行緒在跑：下一次 tick 拉近到 250 ms（libpomelo 的 pm_ui_tick_ms 會把已排定的 tick 提前），才看得到進度與完成 */
}

/* ---------------------------------------------------------------- 動作 */
static void xact_copy(const Arg *a)
{
	if (x_sel_row < 0 || x_sel_row >= x_R.n) return;
	const ExtFinding *f = &x_R.f[x_sel_row];
	copy_text(a->i == 0 ? f->title : a->i == 1 ? f->evidence : f->how);
	toast("%s", _("已複製"));
}
static void xact_export_one(const Arg *a)
{
	(void)a;
	if (x_sel_row < 0 || x_sel_row >= x_R.n) return;
	ExtResult one;
	memset(&one, 0, sizeof one);
	one = x_R;
	one.f = &x_R.f[x_sel_row]; one.n = 1; one.cap = 1;
	memset(one.counts, 0, sizeof one.counts);
	one.counts[CLAMP_(one.f[0].sev, 1, 5)] = 1; one.pass = 0;
	char dir[700], p[900];
	snprintf(dir, sizeof dir, "%s/exports", ns_data_dir());
	ns_mkdir_p(dir);
	snprintf(p, sizeof p, "%s/ext-%s-%ld.json", dir, x_R.f[x_sel_row].id, (long)time(NULL));
	FILE *f = fopen(p, "w");
	if (f) { ext_report_json(&one, f); fclose(f); toast(_("已匯出：%s"), p); }
}
static void xact_noop(const Arg *a) { (void)a; }
static void xact_pick(const Arg *a)
{
	char names[64][64];
	int n = ext_cust_list(names, 64);
	if (a->i >= 0 && a->i < n) { ns_cpy(x_cust, sizeof x_cust, names[a->i]); x_load_scope(); x_have = 0; x_accept_fp[0] = 0; x_nver_lines = 0; }
}
static void x_export(int fmt)
{
	if (!x_have) return;
	char dir[700], p[900], ts[32];
	struct tm tm;
	time_t t = x_R.t0;
	localtime_r(&t, &tm);
	strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", &tm);
	snprintf(dir, sizeof dir, "%s/exports", ns_data_dir());
	ns_mkdir_p(dir);
	snprintf(p, sizeof p, "%s/ext-%s-%s.%s", dir, x_R.customer[0] ? x_R.customer : "adhoc", ts, fmt == 0 ? "html" : fmt == 1 ? "json" : "txt");
	FILE *f = fopen(p, "w");
	if (!f) { toast("%s", _("無法寫入匯出檔")); return; }
	if (fmt == 0) ext_report_html(&x_R, f, x_have_diff ? &x_D : NULL); else if (fmt == 1) ext_report_json(&x_R, f); else ext_report_text(&x_R, f, 0);
	fclose(f);
	toast(_("已匯出：%s"), p);
}

/* ---------------------------------------------------------------- 畫面：共用元件 */
static void x_field(cairo_t *cr, double x, double *y, double lw, double iw, const char *label, char *buf, size_t n, int id, const char *hint, const char *err)
{
	txt(cr, x, *y + 15, 13, 0, P.text, label);
	input(cr, x + lw, *y, iw, 30, buf, n, id, hint, 0);
	if (err && err[0]) txte(cr, x + lw + iw + 12, *y + 15, 420, 11.5, 0, P.bad, err);
	*y += 42;
}
static const char *x_auth_label(char *out, size_t n)
{
	if (!x_scope_ok) snprintf(out, n, "%s", x_scope_err[0] ? x_scope_err : _("尚未選擇客戶"));
	else if (x_auth_err[0]) snprintf(out, n, "%s", x_auth_err);
	else snprintf(out, n, _("授權人：%s ・ 授權日期 %s ・ 有效至 %s"), x_scope.auth_by, x_scope.auth_date, x_scope.valid_until);
	return out;
}
static const char *x_ver_status(const char *host, unsigned *col)
{
	static ExtCtx xc;
	static char key[64];
	(void)0;
	if (strcmp(key, x_vkey) || !xc.scope) { if (xc.scope) ext_ctx_free(&xc); memset(&xc, 0, sizeof xc); ext_ctx_init(&xc, &x_scope, 10, 2, NULL); xc.ver_ttl = x_set.ver_ttl; ext_ctx_load_cache(&xc); ns_cpy(x_vkey, sizeof x_vkey, x_cust); ns_cpy(key, sizeof key, x_cust); }
	static char b[200];
	ExtTarget t;
	memset(&t, 0, sizeof t);
	ns_cpy(t.host, sizeof t.host, host);
	if (xc.exempt_ok && ext_target_is_local(&xc, &t)) { *col = P.good; return _("本機／私有目標，免驗證"); }
	int m = 0;
	if (ext_verified(&xc, host, &m)) { *col = P.good; snprintf(b, sizeof b, _("已驗證（%s），24 小時內有效"), m == EV_FILE ? _("網站驗證檔") : m == EV_DNS ? "DNS TXT" : "SSH"); return b; }
	*col = P.warn;
	return _("尚未驗證：只有驗證本身的請求會送出，驗證通過前不會做任何檢測");
}

/* ---------------------------------------------------------------- 子頁：檢測 */
static void x_modal_confirm(cairo_t *cr);
static void x_actionbar(cairo_t *cr, double x, double w)
{
	double y = H_ - 58;
	char b[400];
	fillc(cr, P.line, 1); cairo_rectangle(cr, x - 24, y - 6, w + 48, 1); cairo_fill(cr);
	snprintf(b, sizeof b, _("速率上限：每秒 %d 個請求，每主機並行 %d（可在「設定」調整，有硬上限）"), x_set.rate, x_set.conc);
	txte(cr, x, y + 24, w - 300, 12, 0, P.dim, b);
	double bx = x + w - 150;
	if (button(cr, bx, y + 6, 150, 36, _("開始檢測"), x_busy ? B_NORMAL : B_PRIMARY) && !x_busy) x_prepare(0);
	bx -= 110;
	if (x_busy && button(cr, bx, y + 6, 100, 36, _("停止"), B_DANGER)) { x_stop = 1; snprintf(x_prog, sizeof x_prog, "%s", _("正在停止…")); }
}
static double x_page_scan(cairo_t *cr, double x, double w, double y0)
{
	double y = y0 - xs_scroll[XP_SCAN];
	char b[400];
	/* 客戶與目標 */
	card(cr, x, y, w, 150);
	txt(cr, x + 20, y + 24, 14, 1, P.text, _("客戶與目標"));
	char names[64][64];
	int nc = ext_cust_list(names, 64);
	snprintf(b, sizeof b, "%s", x_cust[0] ? x_cust : _("選擇客戶"));
	double bw = btn_w(cr, b) + 24;
	int pick = button(cr, x + 20, y + 40, bw, 32, b, B_NORMAL);
	cairo_move_to(cr, x + 20 + bw - 20, y + 54); cairo_rel_line_to(cr, 8, 0); cairo_rel_line_to(cr, -4, 5); cairo_close_path(cr); fillc(cr, P.dim, 1); cairo_fill(cr);
	if (pick) {
		static MenuItem m[66];
		int k = 0;
		for (int i = 0; i < nc && k < 64; i++) m[k++] = (MenuItem){ names[i], xact_pick, { .i = i } };
		if (!k) m[k++] = (MenuItem){ _("（還沒有客戶：到「客戶與授權」建立）"), xact_noop, { 0 } };
		pm_ui_menu(U, m, k);
	}
	unsigned ac = x_auth_err[0] || !x_scope_ok ? P.bad : P.dim;
	txte(cr, x + 30 + bw, y + 56, w - bw - 50, 12, x_auth_err[0] ? 1 : 0, ac, x_auth_label(b, sizeof b));
	txt(cr, x + 20, y + 96, 13, 1, P.text, _("目標"));
	input(cr, x + 80, y + 82, w - 100, 30, x_targets, sizeof x_targets, 201, _("example.com、203.0.113.5、https://host:8443（用逗號分隔；必須已在客戶範圍內）"), 0);
	txt(cr, x + 20, y + 130, 11.5, 0, P.dim, _("只會檢測你列出且在範圍檔內的目標：不接受萬用網段，不爬範圍外的子網域。"));
	y += 164;
	/* 檢測項目 */
	card(cr, x, y, w, 330);
	txt(cr, x + 20, y + 24, 14, 1, P.text, _("檢測項目"));
	int op = x_preset;
	segment(cr, x + w - 20 - 330, y + 8, 30, xmod_preset_names, 4, &x_preset);
	if (op != x_preset) {
		if (x_preset < 3) x_mods = ext_mod_preset(xmod_preset_keys[x_preset]);
		if (x_scope_ok && x_cust[0]) { char p[700]; ext_cust_scope_path(x_cust, p, sizeof p); ns_cpy(x_scope.profile, sizeof x_scope.profile, xmod_preset_keys[x_preset]); ext_scope_save(p, &x_scope); }
	}
	for (int m = 0; m < EM_N; m++) {
		double cx2 = x + 20 + (m % 2) * (w / 2 - 6), cy = y + 54 + (m / 2) * 60;
		int on = (x_mods >> m) & 1, was = on;
		toggle(cr, cx2, cy, &on);
		txte(cr, cx2 + 54, cy + 10, w / 2 - 90, 13, 1, P.text, ext_mod_title(m));
		para(cr, cx2 + 54, cy + 22, w / 2 - 80, 11.5, P.dim, 14.5, ext_mod_desc(m), 1);
		if (on != was) {
			x_mods = on ? (x_mods | (1u << m)) : (x_mods & ~(1u << m));
			x_preset = 3;
			char e[100];
			char lst[160] = "";
			for (int k = 0; k < EM_N; k++) if ((x_mods >> k) & 1) { if (lst[0]) strcat(lst, ","); strcat(lst, ext_mod_key[k]); }
			(void)e;
			if (x_scope_ok && x_cust[0]) { char p[700]; ext_cust_scope_path(x_cust, p, sizeof p); ns_cpy(x_scope.profile, sizeof x_scope.profile, "custom"); ns_cpy(x_scope.modules, sizeof x_scope.modules, lst); ext_scope_save(p, &x_scope); }
		}
	}
	txt(cr, x + 20, y + 306, 11.5, 0, P.dim, _("目前所有項目都是被動或低風險（L0）。主動檢測（送測試字串等）需要更高等級的驗證，之後版本提供。"));
	y += 344;
	/* 控制權驗證 */
	char tl[400];
	ns_cpy(tl, sizeof tl, x_targets);
	ExtTarget tg[8];
	int nt = 0;
	char *sv = NULL;
	for (char *tk = strtok_r(tl, ", ", &sv); tk && nt < 8; tk = strtok_r(NULL, ", ", &sv)) if (!ext_target_parse(tk, &tg[nt])) nt++;
	char tdisp[8][300];
	for (int i = 0; i < nt; i++) { if (tg[i].port) snprintf(tdisp[i], sizeof tdisp[i], "%s:%d", tg[i].host, tg[i].port); else ns_cpy(tdisp[i], sizeof tdisp[i], tg[i].host); }
	double vh = 74 + (nt ? nt : 1) * 26 + (x_nver_lines ? 0 : 0);
	card(cr, x, y, w, vh);
	txt(cr, x + 20, y + 24, 14, 1, P.text, _("控制權驗證"));
	if (button(cr, x + w - 20 - 110, y + 8, 110, 30, _("驗證"), B_NORMAL)) x_prepare(1);
	double vy = y + 52;
	for (int i = 0; i < nt; i++) {
		unsigned col = P.dim;
		const char *st = x_scope_ok ? x_ver_status(tg[i].host, &col) : "";
		txte(cr, x + 20, vy + 8, 240, 12.5, 1, P.text, tdisp[i]);
		char vl[400] = "";
		int fresh_line = !strcmp(x_ver_tg, x_targets) && i < x_nver_lines;
		if (fresh_line) {
			char *t1 = strchr(x_ver_lines[i], '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
			if (t2) { snprintf(vl, sizeof vl, "%s", t2 + 1); col = x_ver_lines[i][0] == '1' ? P.good : P.bad; st = vl; }
		}
		txte(cr, x + 270, vy + 8, w - 300, 12, fresh_line, col, st);
		vy += 26;
	}
	if (!nt) { txt(cr, x + 20, vy + 8, 12, 0, P.dim, _("輸入目標後，這裡會顯示每個目標的驗證狀態。")); vy += 26; }
	txte(cr, x + 20, vy + 6, w - 40, 11, 0, P.dim, _("驗證方式：網站根目錄放 /.well-known/pomelo-netscan-<token>.txt、DNS TXT 記錄 _pomelo-netscan.<網域>，或用 SSH 金鑰登入。做法與 token 在「客戶與授權」。"));
	y += vh + 14;
	if (x_busy) {
		card(cr, x, y, w, 44);
		static int ph;
		ph++;
		box(cr, x + 20, y + 30, w - 40, 6, 3, P.hover, 1);
		double pw = (w - 40) * 0.25, pos = fmod(ph * 12.0, (w - 40) - pw);
		box(cr, x + 20 + pos, y + 30, pw, 6, 3, P.accent, 1);
		txte(cr, x + 20, y + 15, w - 40, 12.5, 0, P.text, x_prog[0] ? x_prog : _("準備中…"));
		y += 58;
	}
	/* SSH 指紋提示 */
	if (x_fp_seen[0] && !x_busy) {
		card(cr, x, y, w, 56);
		txte(cr, x + 20, y + 28, w - 220, 12.5, 1, P.warn, _("SSH 主機指紋尚未確認，所以沒有登入。請與客戶確認指紋。"));
		if (button(cr, x + w - 20 - 170, y + 11, 170, 34, _("確認指紋…"), B_NORMAL)) x_confirm = 2;
		y += 70;
	}
	/* 結果 */
	if (x_have) {
		card(cr, x, y, w, 96);
		static const int ord[5] = { ES_CRIT, ES_HIGH, ES_MED, ES_LOW, ES_INFO };
		for (int i = 0; i < 5; i++) {
			double cx3 = x + 20 + i * 112;
			snprintf(b, sizeof b, "%d", x_R.counts[ord[i]]);
			txt(cr, cx3, y + 30, 26, 1, x_R.counts[ord[i]] ? sev_col(ord[i]) : P.dim, b);
			txt(cr, cx3, y + 62, 12, 0, P.dim, ext_sev_name(ord[i]));
		}
		snprintf(b, sizeof b, "%d", x_R.pass);
		txt(cr, x + 20 + 5 * 112, y + 30, 26, 1, P.good, b);
		txt(cr, x + 20 + 5 * 112, y + 62, 12, 0, P.dim, _("通過"));
		double ex = x + w - 20;
		ex -= 90; if (button(cr, ex, y + 10, 90, 32, "JSON", B_NORMAL)) x_export(1);
		ex -= 100; if (button(cr, ex, y + 10, 90, 32, "HTML", B_NORMAL)) x_export(0);
		if (x_have_diff) { snprintf(b, sizeof b, _("與上一次比較：新增 %d、已修復 %d、未變 %d"), x_D.added, x_D.fixed, x_D.same); txte(cr, x + 20 + 6 * 112 + 20, y + 70, w - 6 * 112 - 40, 12, 1, P.accent, b); }
		else txte(cr, x + 20 + 6 * 112 + 20, y + 70, w - 6 * 112 - 40, 12, 0, P.dim, _("第一次檢測：沒有上一次可比"));
		y += 108;
		/* 清單＋詳情 */
		double lw = w * 0.46, lh = 420;
		card(cr, x, y, lw, lh);
		cairo_save(cr);
		cairo_rectangle(cr, x, y + 2, lw, lh - 4);
		cairo_clip(cr);
		if (inside(x, y, lw, lh) && wheel_) { x_list_scroll = CLAMP(x_list_scroll + wheel_ * 48, 0, x_R.n * 48 + 16 > lh ? (int)(x_R.n * 48 + 16 - lh) : 0); x_wheel_used = 1; }
		double ry = y + 8 - x_list_scroll;
		for (int i = 0; i < x_R.n; i++) {
			const ExtFinding *f = &x_R.f[i];
			if (ry > y + lh) break;
			if (ry + 48 > y) {
				int hv = hov(x + 6, ry, lw - 12, 46);
				if (hv || x_sel_row == i) box(cr, x + 6, ry, lw - 12, 46, 8, P.hover, 1);
				box(cr, x + 14, ry + 15, 44, 18, 9, sev_col(f->sev), 1);
				txtc(cr, x + 36, ry + 24, 10.5, 1, 0xffffff, ext_sev_name(f->sev));
				txte(cr, x + 68, ry + 15, lw - 84, 12.5, 1, P.text, f->title);
				txte(cr, x + 68, ry + 34, lw - 84, 11, 0, P.dim, f->endpoint);
				if (clk(x + 6, ry, lw - 12, 46) && ry >= y) x_sel_row = i;
				if (rc_flag && rc_x >= x + 6 && rc_x < x + lw - 6 && rc_y >= ry && rc_y < ry + 46 && rc_y >= clip_top_) {
					rc_flag = 0;
					x_sel_row = i;
					static MenuItem m[6];
					m[0] = (MenuItem){ _("複製標題"), xact_copy, { .i = 0 } };
					m[1] = (MenuItem){ _("複製證據"), xact_copy, { .i = 1 } };
					m[2] = (MenuItem){ _("複製修補建議"), xact_copy, { .i = 2 } };
					m[3] = (MenuItem){ _("匯出此項（JSON）"), xact_export_one, { 0 } };
					pm_ui_menu(U, m, 4);
				}
			}
			ry += 48;
		}
		cairo_restore(cr);
		if (!x_R.n) txt(cr, x + 20, y + 40, 13, 0, P.dim, _("沒有發現項目。"));
		double dx = x + lw + 14, dw = w - lw - 14;
		card(cr, dx, y, dw, lh);
		if (x_sel_row >= 0 && x_sel_row < x_R.n) {
			const ExtFinding *f = &x_R.f[x_sel_row];
			double hh = para(cr, dx + 20, y + 14, dw - 40, 15, P.text, 21, f->title, 0);
			pm_font(cr, 15, 1);
			para(cr, dx + 20, y + 14, dw - 40, 15, P.text, 21, f->title, 1);
			double yy = y + 22 + hh;
			snprintf(b, sizeof b, "%s · %s · %s", ext_sev_name(f->sev), f->endpoint, f->module);
			txte(cr, dx + 20, yy + 6, dw - 40, 11.5, 0, sev_col(f->sev), b);
			yy += 26;
			struct { const char *k, *v; } secs[3] = { { N_("證據"), f->evidence }, { N_("為什麼要在意"), f->why }, { N_("怎麼修"), f->how } };
			for (int s = 0; s < 3; s++) {
				if (!secs[s].v[0]) continue;
				txt(cr, dx + 20, yy + 8, 12, 1, P.dim, _(secs[s].k));
				double ph2 = para(cr, dx + 20, yy + 20, dw - 40, 12.5, P.text, 18, secs[s].v, 0);
				para(cr, dx + 20, yy + 20, dw - 40, 12.5, P.text, 18, secs[s].v, 1);
				yy += 28 + ph2;
			}
		} else txt(cr, dx + 20, y + 40, 13, 0, P.dim, _("點左邊的項目看證據、原因與修補建議。右鍵可複製或匯出。"));
		y += lh + 14;
		/* 說明與未能檢查 */
		if (x_R.nnote) {
			double nh = 34 + x_R.nnote * 20;
			card(cr, x, y, w, nh);
			txt(cr, x + 20, y + 22, 13, 1, P.text, _("說明與未能檢查的項目"));
			for (int i = 0; i < x_R.nnote; i++) txte(cr, x + 20, y + 46 + i * 20, w - 40, 11.5, 0, P.dim, x_R.notes[i]);
			y += nh + 14;
		}
	}
	return y + xs_scroll[XP_SCAN] - y0 + 24;
}

/* ---------------------------------------------------------------- 子頁：客戶與授權 */
static const char *x_today(void)
{
	static char t[16];
	time_t n = time(NULL);
	struct tm tm;
	localtime_r(&n, &tm);
	strftime(t, sizeof t, "%Y-%m-%d", &tm);
	return t;
}
static int x_date_ok(const char *d)
{
	if (strlen(d) != 10) return 0;
	for (int i = 0; i < 10; i++) if (i == 4 || i == 7 ? d[i] != '-' : (d[i] < '0' || d[i] > '9')) return 0;
	int m = atoi(d + 5), dd = atoi(d + 8);
	return m >= 1 && m <= 12 && dd >= 1 && dd <= 31;
}
static void x_cust_save(void)
{
	char p[700], err[300];
	xf_msg[0] = 0;
	if (xf_new) {
		if (ext_cust_create(xf_name, xf_by, xf_date, xf_note, err, sizeof err)) { snprintf(xf_msg, sizeof xf_msg, "%s", err); return; }
		ns_cpy(x_cust, sizeof x_cust, xf_name);
		xf_new = 0;
	}
	if (ext_cust_scope_path(x_cust, p, sizeof p)) return;
	ExtScope s;
	if (ext_scope_load(p, &s, err, sizeof err)) { snprintf(xf_msg, sizeof xf_msg, "%s", err); return; }
	ns_cpy(s.auth_by, sizeof s.auth_by, xf_by); ns_cpy(s.auth_date, sizeof s.auth_date, xf_date); ns_cpy(s.valid_until, sizeof s.valid_until, xf_until); ns_cpy(s.note, sizeof s.note, xf_note);
	ns_cpy(s.customer, sizeof s.customer, x_cust);
	if (!x_date_ok(xf_date) || !x_date_ok(xf_until)) { snprintf(xf_msg, sizeof xf_msg, "%s", _("日期要寫成 YYYY-MM-DD")); return; }
	if (!xf_by[0]) { snprintf(xf_msg, sizeof xf_msg, "%s", _("授權人／書號必填")); return; }
	ext_scope_save(p, &s);
	x_load_scope();
	toast("%s", _("已儲存授權資料"));
}
static void x_scope_del(int i)
{
	char p[700];
	if (ext_cust_scope_path(x_cust, p, sizeof p) || i < 0 || i >= x_scope.n) return;
	memmove(&x_scope.e[i], &x_scope.e[i + 1], (size_t)(x_scope.n - i - 1) * sizeof x_scope.e[0]);
	x_scope.n--;
	ext_scope_save(p, &x_scope);
	x_load_scope();
}
static void x_scope_add(const char *v)
{
	char p[700], err[300];
	xf_msg[0] = 0;
	if (ext_cust_scope_path(x_cust, p, sizeof p)) return;
	char *t = ns_read_file(p, NULL);
	size_t l = t ? strlen(t) : 0;
	char *nt = malloc(l + 400);
	if (!nt) { free(t); return; }
	snprintf(nt, l + 400, "%s%sallow %s\n", t ? t : "", l && t[l - 1] != '\n' ? "\n" : "", v);
	ExtScope s2;
	if (ext_scope_parse(nt, &s2, err, sizeof err)) snprintf(xf_msg, sizeof xf_msg, "%s", err);
	else { ns_atomic_write(p, nt, strlen(nt)); xf_allow[0] = 0; x_load_scope(); toast("%s", _("已加入範圍")); }
	free(t); free(nt);
}
static void x_ssh_add(const char *v)
{
	char p[700], err[300];
	xf_msg[0] = 0;
	if (ext_cust_scope_path(x_cust, p, sizeof p)) return;
	char *t = ns_read_file(p, NULL);
	size_t l = t ? strlen(t) : 0;
	char *nt = malloc(l + 500);
	if (!nt) { free(t); return; }
	snprintf(nt, l + 500, "%s%sssh = %s\n", t ? t : "", l && t[l - 1] != '\n' ? "\n" : "", v);
	ExtScope s2;
	if (ext_scope_parse(nt, &s2, err, sizeof err)) snprintf(xf_msg, sizeof xf_msg, "%s", err);
	else if (!ext_scope_has(&s2, s2.ssh[s2.nssh - 1].host)) snprintf(xf_msg, sizeof xf_msg, "%s", _("SSH 主機必須先加入範圍"));
	else { ns_atomic_write(p, nt, strlen(nt)); xf_ssh[0] = 0; x_load_scope(); toast("%s", _("已加入 SSH 登入資訊")); }
	free(t); free(nt);
}
static double x_page_cust(cairo_t *cr, double x, double w, double y0)
{
	double y = y0 - xs_scroll[XP_CUST];
	char names[64][64];
	int nc = ext_cust_list(names, 64);
	double lw = 250;
	card(cr, x, y, lw, 90 + nc * 52);
	txt(cr, x + 18, y + 26, 14, 1, P.text, _("客戶"));
	if (button(cr, x + lw - 18 - 80, y + 10, 80, 30, _("新增"), B_NORMAL)) { xf_new = 1; xf_name[0] = xf_by[0] = xf_note[0] = xf_until[0] = 0; xf_msg[0] = 0; time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm); strftime(xf_date, sizeof xf_date, "%Y-%m-%d", &tm); }
	for (int i = 0; i < nc; i++) {
		double ry = y + 52 + i * 52;
		char p[700], why[200];
		ExtScope s;
		char er[100];
		ext_cust_scope_path(names[i], p, sizeof p);
		int ok = !ext_scope_load(p, &s, er, sizeof er);
		int bad = !ok || ext_auth_check(&s, time(NULL), why, sizeof why);
		int sel = !xf_new && !strcmp(names[i], x_cust);
		if (sel || hov(x + 6, ry, lw - 12, 48)) box(cr, x + 6, ry, lw - 12, 48, 8, P.hover, 1);
		txte(cr, x + 18, ry + 15, lw - 36, 13, 1, P.text, names[i]);
		txte(cr, x + 18, ry + 34, lw - 36, 11, bad, bad ? P.bad : P.dim, bad ? (ok && s.valid_until[0] && !ext_auth_check(&s, time(NULL), why, sizeof why) ? "" : _("授權過期或不完整：不能執行")) : _("授權有效"));
		if (clk(x + 6, ry, lw - 12, 48)) { xf_new = 0; ns_cpy(x_cust, sizeof x_cust, names[i]); x_load_scope(); xf_msg[0] = 0; }
	}
	if (!nc) txt(cr, x + 18, y + 64, 12, 0, P.dim, _("還沒有客戶"));
	double fx = x + lw + 14, fw = w - lw - 14, fy = y + 20;
	card(cr, fx, y, fw, xf_new ? 420 : 830);
	txt(cr, fx + 20, fy + 8, 15, 1, P.text, xf_new ? _("新增客戶") : _("客戶授權資料"));
	fy += 36;
	if (!xf_new && !x_cust[0]) { txt(cr, fx + 20, fy + 20, 13, 0, P.dim, _("請從左邊選擇或新增客戶。")); return 480; }
	double ix = fx + 20;
	if (xf_new) x_field(cr, ix, &fy, 120, 300, _("客戶名稱"), xf_name, sizeof xf_name, 211, _("例如：甲公司"), NULL);
	else { txt(cr, ix, fy + 15, 13, 1, P.text, _("客戶名稱")); txt(cr, ix + 120, fy + 15, 13, 0, P.text, x_cust); fy += 42; }
	x_field(cr, ix, &fy, 120, 300, _("授權人／書號"), xf_by, sizeof xf_by, 212, _("誰授權、授權書編號"), xf_by[0] ? NULL : _("必填"));
	x_field(cr, ix, &fy, 120, 160, _("授權日期"), xf_date, sizeof xf_date, 213, "YYYY-MM-DD", NULL);
	x_field(cr, ix, &fy, 120, 160, _("有效期限"), xf_until, sizeof xf_until, 214, "YYYY-MM-DD", !xf_until[0] ? _("必填：過期就不能執行") : x_date_ok(xf_until) ? (strcmp(xf_until, xf_date) < 0 ? _("早於授權日期") : strcmp(xf_until, x_today()) < 0 ? _("已過期：這個客戶不能執行檢測") : NULL) : _("日期格式不對"));
	x_field(cr, ix, &fy, 120, 300, _("備註"), xf_note, sizeof xf_note, 215, _("（選填）"), NULL);
	if (button(cr, fx + fw - 20 - 150, fy - 4, 150, 34, xf_new ? _("建立客戶") : _("儲存授權資料"), B_PRIMARY)) x_cust_save();
	if (xf_msg[0]) txte(cr, ix, fy + 14, fw - 240, 11.5, 0, P.bad, xf_msg);
	fy += 46;
	if (!xf_new && x_scope_ok) {
		fillc(cr, P.line, 1); cairo_rectangle(cr, ix, fy, fw - 40, 1); cairo_fill(cr);
		fy += 16;
		txt(cr, ix, fy + 8, 14, 1, P.text, _("範圍（只有這裡列出的目標能被檢測）"));
		fy += 28;
		for (int i = 0; i < x_scope.n; i++) {
			char b[300];
			if (x_scope.e[i].kind == 1 && x_scope.e[i].prefix < 32) { char ipb[20]; ns_ip_str(x_scope.e[i].base, ipb); snprintf(b, sizeof b, "%s/%d", ipb, x_scope.e[i].prefix); } else snprintf(b, sizeof b, "%s", x_scope.e[i].name);
			txte(cr, ix + 8, fy + 12, fw - 120, 12.5, 0, P.text, b);
			if (button(cr, fx + fw - 20 - 70, fy, 70, 26, _("移除"), B_GHOST)) { x_scope_del(i); return 900; }
			fy += 30;
		}
		if (!x_scope.n) { txt(cr, ix + 8, fy + 12, 12, 0, P.dim, _("（還沒有目標）")); fy += 30; }
		input(cr, ix, fy, 340, 30, xf_allow, sizeof xf_allow, 216, _("網域、IP，或 /29 以內的 IP 網段"), 0);
		if (button(cr, ix + 352, fy, 80, 30, _("加入"), B_NORMAL) && xf_allow[0]) x_scope_add(xf_allow);
		txt(cr, ix + 450, fy + 15, 11.5, 0, P.dim, _("不接受萬用字元與大網段"));
		fy += 48;
		fillc(cr, P.line, 1); cairo_rectangle(cr, ix, fy, fw - 40, 1); cairo_fill(cr);
		fy += 16;
		txt(cr, ix, fy + 8, 14, 1, P.text, _("主機檢查的 SSH 登入（選用）"));
		fy += 28;
		for (int i = 0; i < x_scope.nssh; i++) {
			char b[400];
			snprintf(b, sizeof b, "%s  %s@  %s  :%d", x_scope.ssh[i].host, x_scope.ssh[i].user, x_scope.ssh[i].key[0] ? x_scope.ssh[i].key : _("（ssh-agent）"), x_scope.ssh[i].port);
			txte(cr, ix + 8, fy + 10, fw - 60, 12, 0, P.text, b);
			fy += 24;
		}
		input(cr, ix, fy, 480, 30, xf_ssh, sizeof xf_ssh, 217, _("主機 使用者 金鑰路徑（或 -）[連接埠]"), 0);
		if (button(cr, ix + 492, fy, 80, 30, _("加入"), B_NORMAL) && xf_ssh[0]) x_ssh_add(xf_ssh);
		fy += 36;
		para(cr, ix, fy, fw - 40, 11.5, P.dim, 16, _("只用金鑰或 ssh-agent；不接受密碼、不猜帳密。第一次連線會顯示主機指紋，由你確認後才登入。連上去只執行寫死的唯讀指令白名單，不寫入任何檔案。"), 1);
		fy += 52;
		fillc(cr, P.line, 1); cairo_rectangle(cr, ix, fy, fw - 40, 1); cairo_fill(cr);
		fy += 16;
		txt(cr, ix, fy + 8, 14, 1, P.text, _("控制權驗證（token）"));
		fy += 22;
		char vb[1500];
		ext_verify_instructions(&x_scope, "（你的網域）", vb, sizeof vb);
		double ph = para(cr, ix, fy, fw - 40, 11.5, P.dim, 16, vb, 1);
		fy += ph + 10;
		return fy - y + 40;
	}
	return 480;
}

/* ---------------------------------------------------------------- 子頁：設定 */
static double x_page_set(cairo_t *cr, double x, double w, double y0)
{
	if (!xs_inited) x_settings_to_form();
	double y = y0 - xs_scroll[XP_SET];
	char m[200];
	double lw = 250, iw = 120;
	card(cr, x, y, w, 574);
	double yy = y + 22, ix = x + 24;
	txt(cr, ix, yy + 8, 14, 1, P.text, _("預設模組組合與速率"));
	yy += 30;
	txt(cr, ix, yy + 15, 13, 0, P.text, _("預設模組組合（每個客戶可另外覆寫）"));
	segment(cr, ix + lw + 100, yy, 30, xmod_preset_names, 4, &xs_preset);
	yy += 42;
#define CHK(key, buf) (!ext_settings_check(key, buf, m, sizeof m) ? "" : m)
	x_field(cr, ix, &yy, lw + 100, iw, _("每秒請求數（上限 20）"), xs_rate, sizeof xs_rate, 221, "10", CHK("rate", xs_rate));
	x_field(cr, ix, &yy, lw + 100, iw, _("每主機並行（上限 4）"), xs_conc, sizeof xs_conc, 222, "2", CHK("conc", xs_conc));
	fillc(cr, P.line, 1); cairo_rectangle(cr, ix, yy, w - 48, 1); cairo_fill(cr);
	yy += 14;
	txt(cr, ix, yy + 8, 14, 1, P.text, _("控制權驗證"));
	yy += 28;
	struct { const char *k; int *v; } vs[3] = { { N_("網站驗證檔"), &xs_ver_file }, { N_("DNS TXT 記錄"), &xs_ver_dns }, { N_("SSH 登入（只算被動檢測的驗證）"), &xs_ver_ssh } };
	for (int i = 0; i < 3; i++) { txt(cr, ix, yy + 12, 13, 0, P.text, _(vs[i].k)); toggle(cr, ix + lw + 100, yy, vs[i].v); yy += 34; }
	{
		int hrs = atoi(xs_ttl);
		char tv[16];
		snprintf(tv, sizeof tv, "%d", hrs * 3600);
		const char *e = hrs >= 1 && hrs <= 24 && strspn(xs_ttl, "0123456789") == strlen(xs_ttl) ? "" : _("1 到 24 小時（不能設成永久）");
		x_field(cr, ix, &yy, lw + 100, iw, _("驗證快取時效（小時，上限 24）"), xs_ttl, sizeof xs_ttl, 223, "24", e);
	}
	fillc(cr, P.line, 1); cairo_rectangle(cr, ix, yy, w - 48, 1); cairo_fill(cr);
	yy += 14;
	txt(cr, ix, yy + 8, 14, 1, P.text, _("報告"));
	yy += 28;
	static const char *const ff[] = { "HTML", "JSON", N_("文字") };
	txt(cr, ix, yy + 15, 13, 0, P.text, _("預設格式"));
	segment(cr, ix + lw + 100, yy, 30, ff, 3, &xs_fmt);
	yy += 40;
	txt(cr, ix, yy + 12, 13, 0, P.text, _("附掃描來源位址")); toggle(cr, ix + lw + 100, yy, &xs_rpt_src); yy += 34;
	txt(cr, ix, yy + 12, 13, 0, P.text, _("附請求摘要")); toggle(cr, ix + lw + 100, yy, &xs_rpt_req); yy += 34;
	x_field(cr, ix, &yy, lw + 100, iw, _("報告語言（auto 跟隨系統）"), xs_lang, sizeof xs_lang, 224, "auto", NULL);
	y += 594;
	card(cr, x, y, w, 330);
	yy = y + 22;
	txt(cr, ix, yy + 8, 14, 1, P.text, _("SSH 設定"));
	yy += 30;
	x_field(cr, ix, &yy, lw + 100, 420, _("金鑰路徑（選填）"), xs_key, sizeof xs_key, 225, "/home/你/.ssh/id_ed25519", CHK("ssh_key", xs_key));
	x_field(cr, ix, &yy, lw + 100, 420, _("known_hosts 位置（空白＝每客戶一份）"), xs_known, sizeof xs_known, 226, "", CHK("ssh_known", xs_known));
	x_field(cr, ix, &yy, lw + 100, iw, _("連線逾時（秒）"), xs_sshto, sizeof xs_sshto, 227, "15", CHK("ssh_timeout", xs_sshto));
	fillc(cr, P.line, 1); cairo_rectangle(cr, ix, yy, w - 48, 1); cairo_fill(cr);
	yy += 14;
	txt(cr, ix, yy + 8, 14, 1, P.text, _("稽核紀錄（不能關閉）"));
	yy += 28;
	char ap[700];
	ext_audit_path(NULL, ap, sizeof ap);
	txte(cr, ix, yy + 8, w - 60, 12, 0, P.dim, ap);
	yy += 26;
	x_field(cr, ix, &yy, lw + 100, iw, _("保留天數（至少 365，只能延長）"), xs_keep, sizeof xs_keep, 228, "365", CHK("audit_keep_days", xs_keep));
#undef CHK
	if (button(cr, x + w - 24 - 120, y + 330 - 52, 120, 34, _("儲存設定"), B_PRIMARY)) {
		ExtSettings ns = x_set;
		ns_cpy(ns.preset, sizeof ns.preset, xmod_preset_keys[xs_preset]);
		ns.rate = atoi(xs_rate); ns.conc = atoi(xs_conc); ns.ver_file = xs_ver_file; ns.ver_dns = xs_ver_dns; ns.ver_ssh = xs_ver_ssh; ns.ver_ttl = atoi(xs_ttl) * 3600;
		ns_cpy(ns.fmt, sizeof ns.fmt, xs_fmt == 1 ? "json" : xs_fmt == 2 ? "text" : "html"); ns.rpt_src = xs_rpt_src; ns.rpt_req = xs_rpt_req;
		ns_cpy(ns.lang, sizeof ns.lang, xs_lang[0] ? xs_lang : "auto"); ns_cpy(ns.ssh_key, sizeof ns.ssh_key, xs_key); ns_cpy(ns.ssh_known, sizeof ns.ssh_known, xs_known);
		ns.ssh_timeout = atoi(xs_sshto); ns.audit_keep_days = atoi(xs_keep);
		if (ext_settings_save(&ns, xs_msg, sizeof xs_msg) == 0) { x_set = ns; xs_msg[0] = 0; toast("%s", _("已儲存設定")); if (!x_scope.profile[0]) x_apply_preset(xs_preset); }
	}
	if (xs_msg[0]) txte(cr, ix, y + 330 - 34, w - 220, 12, 0, P.bad, xs_msg);
	return 960;
}

/* ---------------------------------------------------------------- 分頁本體與確認視窗 */
static void page_ext(cairo_t *cr, double cx, double cw)
{
	x_init();
	if (x_busy && __atomic_load_n(&x_done, __ATOMIC_ACQUIRE)) x_finish();
	double x = cx + 24, w = cw - 48, y = 22;
	txt(cr, x, y + 14, 20, 1, P.text, _("外部檢測"));
	txtr(cr, x + w, y + 14, 12, 0, P.dim, _("客戶網站與伺服器 · 無代理 · 被動與低風險 · 結果只存本機"));
	y += 40;
	static const char *const tabs[] = { N_("檢測"), N_("客戶與授權"), N_("設定") };
	segment(cr, x, y, 32, tabs, 3, &xp);
	y += 46;
	cairo_save(cr);
	double bot = xp == XP_SCAN ? H_ - 64 : H_;
	cairo_rectangle(cr, cx, y - 4, cw, bot - y + 4);
	cairo_clip(cr);
	double saved_top = clip_top_;
	clip_top_ = y - 4;
	double hh = xp == XP_SCAN ? x_page_scan(cr, x, w, y) : xp == XP_CUST ? x_page_cust(cr, x, w, y) : x_page_set(cr, x, w, y);
	clip_top_ = saved_top;
	cairo_restore(cr);
	xs_h[xp] = (int)hh;
	int maxs = xs_h[xp] - (int)(bot - y) + 20;
	xs_scroll[xp] = CLAMP(xs_scroll[xp] + (x_confirm || x_wheel_used ? 0 : wheel_ * 48), 0, maxs > 0 ? maxs : 0);
	x_wheel_used = 0;
	if (xp == XP_SCAN) x_actionbar(cr, x, w);
}
static void x_modal_confirm(cairo_t *cr)
{
	if (!x_confirm) return;
	modal_open = 1;
	box(cr, 0, 0, W_, H_, 0, 0x000000, 0.5);
	double w = 640;
	char b[1800], title[120];
	if (x_confirm == 1) {
		snprintf(title, sizeof title, "%s", x_job_kind ? _("確認：驗證控制權") : _("確認：開始外部檢測"));
		char tg[600] = "", mods[300] = "";
		for (int i = 0; i < x_run_nt; i++) { char hp[300]; if (x_run_tg[i].port) snprintf(hp, sizeof hp, "%s:%d", x_run_tg[i].host, x_run_tg[i].port); else ns_cpy(hp, sizeof hp, x_run_tg[i].host); strncat(tg, hp, sizeof tg - strlen(tg) - 1); if (i < x_run_nt - 1) strncat(tg, "、", sizeof tg - strlen(tg) - 1); }
		for (int i = 0; i < EM_N; i++) if ((x_run.mods >> i) & 1) { if (mods[0]) strncat(mods, "、", sizeof mods - strlen(mods) - 1); strncat(mods, ext_mod_title(i), sizeof mods - strlen(mods) - 1); }
		snprintf(b, sizeof b, _("目標：%s\n\n檢測項目：%s\n\n速率：每秒最多 %d 個請求，每主機並行 %d；隨時可按「停止」。\n\n授權資料：客戶 %s；授權人／書號 %s；授權日期 %s；有效至 %s\n%s\n\n我確認這些目標是我自己管理的，或我已取得客戶的授權。工具只做被動與低風險檢測，不猜密碼、不利用弱點、不做壓力測試；結果與紀錄只存在這台電腦，稽核紀錄不能關閉。\n軟體無法證明法律上的授權，只能用上面的技術驗證證明對方確實由你控制或同意。\n對方的 Web 存取紀錄會看到這些請求，建議事先通知客戶。"),
		         tg, x_job_kind ? _("（只做控制權驗證：最多每個目標一個請求）") : mods, x_set.rate, x_set.conc, x_scope.customer, x_scope.auth_by, x_scope.auth_date, x_scope.valid_until, x_accept_fp[0] ? _("已確認 SSH 主機指紋。") : "");
	} else {
		snprintf(title, sizeof title, "%s", _("確認 SSH 主機指紋"));
		snprintf(b, sizeof b, _("對方主機的指紋：\n\n%s\n\n請用另一個管道（電話、客戶提供的文件）向客戶確認這個指紋完全相同再按確認。工具不會自動接受；StrictHostKeyChecking 固定為 yes。確認後請再按一次「開始檢測」。"), x_fp_seen);
	}
	double ph = para(cr, 0, 0, w - 52, 12.5, P.text, 19, b, 0);
	double h = ph + 52 + 80, x = (W_ - w) / 2, y = (H_ - h) / 2;
	card(cr, x, y, w, h);
	txt(cr, x + 26, y + 36, 18, 1, P.text, title);
	para(cr, x + 26, y + 52, w - 52, 12.5, P.text, 19, b, 1);
	modal_open = 0;
	if (button(cr, x + w - 26 - 220, y + h - 56, 220, 36, x_confirm == 1 ? _("我確認，開始") : _("指紋已與客戶確認"), B_PRIMARY)) {
		if (x_confirm == 1) x_start_job();
		else { ns_cpy(x_accept_fp, sizeof x_accept_fp, x_fp_seen); x_fp_seen[0] = 0; x_confirm = 0; toast("%s", _("已記下指紋：請再按「開始檢測」")); }
	}
	if (x_confirm && button(cr, x + w - 26 - 220 - 100, y + h - 56, 90, 36, _("取消"), B_NORMAL)) x_confirm = 0;
	modal_open = x_confirm != 0;
}
