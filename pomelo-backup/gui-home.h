/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-home.h — 備份頁：橫幅、數字卡、計畫清單（右鍵選單完整）、其他備份跡象、空狀態 */
static int wiz_open;
static void wiz_open_new(void);
static void wiz_open_edit(const char *id);
static void wiz_close(void);
static void restore_open_plan(const char *id);
static void log_open_plan(const char *id);
static void goto_tab(int t) { tab = t; if (t == T_HOME || t == T_LOG) reload_start(); }
static int cp = -1;                      /* 右鍵／按鈕作用的計畫（DT.ps 的索引） */

static int plan_state(int i)
{
	const BkPlanStatus *s = &DT.ps[i];
	if (!s->loaded) return S_BAD;
	if (PG[i].on) return S_NEW;
	if (s->plan.paused) return S_OFF;
	if (!s->last_try) return S_OFF;
	if (s->last_status == BK_EXIT_OK) return S_OK;
	if (s->last_status == BK_EXIT_WARN || s->last_status == BK_EXIT_UNAVAIL) return S_WARN;
	return S_BAD;
}
static void src_summary(const BkPlan *p, char *out, size_t n)
{
	out[0] = 0;
	for (int i = 0; i < p->nsrc && i < 2; i++) {
		const char *b = strrchr(p->src[i], '/'); b = b ? b + 1 : p->src[i];
		if (i && !strcmp(b, strrchr(p->src[i - 1], '/') ? strrchr(p->src[i - 1], '/') + 1 : p->src[i - 1])) continue;   /* 同名的資料夾只列一次 */
		size_t l = strlen(out);
		snprintf(out + l, n - l, "%s%s", l ? "、" : "", strcmp(p->src[i], bk_home()) ? b : _("整個家目錄"));
	}
	if (p->nsrc > 2) { size_t l = strlen(out); snprintf(out + l, n - l, _(" 等 %d 個資料夾"), p->nsrc); }
}
static void dest_summary(const BkPlan *p, char *out, size_t n)
{
	if (p->dest_label[0]) snprintf(out, n, "%s", p->dest_label);
	else { const char *b = strrchr(p->dest, '/'); snprintf(out, n, "%s", p->kind == BK_KIND_USB || p->kind == BK_KIND_NET ? p->dest_mount : p->dest); (void)b; }
}
static void sched_text(const BkPlan *p, char *out, size_t n)
{
	switch (p->freq) {
	case BK_FREQ_HOURLY: snprintf(out, n, _("每小時（第 %d 分）"), p->minute); break;
	case BK_FREQ_DAILY: snprintf(out, n, _("每天 %02d:%02d"), p->hour, p->minute); break;
	case BK_FREQ_WEEKLY: snprintf(out, n, _("每週%s %02d:%02d"), wd_name(p->weekday) + 0, p->hour, p->minute); break;
	case BK_FREQ_MONTHLY: snprintf(out, n, _("每月 %d 日 %02d:%02d"), p->monthday, p->hour, p->minute); break;
	case BK_FREQ_MOUNT: snprintf(out, n, "%s", _("外接硬碟插上時")); break;
	default: snprintf(out, n, "%s", _("只在手動時備份")); break;
	}
}

/* ---- 計畫動作 ---- */
/* 加密的計畫：密碼只經過一條管線交給獨立的 pomelo-backup --run 程序（--passphrase-fd 0），不寫入任何檔案、不放在指令列或環境變數 */
static void run_with_pass(const char *pass, int idx)
{
	if (idx < 0 || idx >= DT.np) return;
	int pf[2];
	if (pipe(pf)) return;
	pid_t pid = fork();
	if (pid == 0) {
		if (pm_dpy) close(ConnectionNumber(pm_dpy));
		setsid(); dup2(pf[0], 0); close(pf[0]); close(pf[1]);
		execl(self_path(), self_path(), "--run", DT.ps[idx].plan.id, "--passphrase-fd", "0", (char *)NULL);
		_exit(127);
	}
	close(pf[0]);
	if (write(pf[1], pass, strlen(pass)) < 0) {}
	close(pf[1]);
	toast(_("開始備份：%s"), DT.ps[idx].plan.name); last_load_t = 0; any_running = 1;
}
static void act_run(const Arg *a)
{
	(void)a; if (cp < 0) return;
	BkPlan *p = &DT.ps[cp].plan;
	if (p->encrypt) { open_pass(_("輸入備份密碼"), _("這個計畫的備份是加密的。密碼不會存在這台電腦上；忘記就無法找回備份，請務必記好。"), run_with_pass, cp); return; }
	start_backup(p->id); toast(_("開始備份：%s"), p->name); last_load_t = 0; PG[cp].on = 1; any_running = 1;
}
static void act_cancel(const Arg *a) { (void)a; if (cp >= 0) { cancel_backup(DT.ps[cp].plan.id); toast("%s", _("正在取消…")); } }
static void act_pause(const Arg *a)
{
	(void)a; if (cp < 0) return;
	BkPlan p = DT.ps[cp].plan; char err[200];
	p.paused = !p.paused;
	if (bk_plan_save(&p, err, sizeof err)) { open_msg(_("無法儲存"), err); return; }
	const char *ud = getenv("XDG_CONFIG_HOME"); char u2[BK_PATH]; if (ud && *ud == '/') snprintf(u2, sizeof u2, "%s/systemd/user", ud); else snprintf(u2, sizeof u2, "%s/.config/systemd/user", bk_home());
	bk_sched_install(&p, u2, getenv("POMELO_BACKUP_BINDIR") ? getenv("POMELO_BACKUP_BINDIR") : "/usr/bin", bk_have_systemd_user(), NULL, 0);
	toast(p.paused ? _("已暫停：%s") : _("已繼續：%s"), p.name);
	reload_start();
}
static void act_edit(const Arg *a) { (void)a; if (cp >= 0) wiz_open_edit(DT.ps[cp].plan.id); }
static void act_restore(const Arg *a) { (void)a; if (cp >= 0) restore_open_plan(DT.ps[cp].plan.id); }
static void act_log(const Arg *a) { (void)a; if (cp >= 0) log_open_plan(DT.ps[cp].plan.id); }
static void act_openfolder(const Arg *a)
{
	(void)a; if (cp < 0) return;
	char root[BK_PATH];
	if (bk_plan_root(&DT.ps[cp].plan, root, sizeof root) == 0 && bk_is_dir(root)) open_dir(root); else toast("%s", _("找不到備份資料夾（外接硬碟沒接上？）"));
}
static void act_verify(const Arg *a)
{
	(void)a; if (cp < 0 || J.running) return;
	BkSnap *sn; int n = bk_snap_list(&DT.ps[cp].plan, &sn);
	const char *name = NULL; for (int i = 0; i < n; i++) if (sn[i].ok) { name = sn[i].name; break; }
	if (!name) { free(sn); toast("%s", _("還沒有可以驗證的快照")); return; }
	J.plan = DT.ps[cp].plan; bk_cpy(J.snap, sizeof J.snap, name); J.full = 0; free(sn);
	job_start(J_VERIFY);
}
static void act_copy(const Arg *a)
{
	(void)a; if (cp < 0) return;
	BkPlan p = DT.ps[cp].plan; char err[200];
	char nm[96]; snprintf(nm, sizeof nm, _("%s（複本）"), p.name);
	bk_cpy(p.name, sizeof p.name, nm); bk_plan_next_id(nm, p.id, sizeof p.id); p.paused = 1; p.created = (long)bk_now();
	if (bk_plan_save(&p, err, sizeof err)) { open_msg(_("無法複製"), err); return; }
	toast(_("已複製為新計畫（已暫停）：%s"), p.name); reload_start();
}
static int del_data;
static void do_delete_plan(int argi)
{
	(void)argi;
	if (cp < 0) return;
	BkPlan p = DT.ps[cp].plan;
	const char *ud = getenv("XDG_CONFIG_HOME"); char u2[BK_PATH]; if (ud && *ud == '/') snprintf(u2, sizeof u2, "%s/systemd/user", ud); else snprintf(u2, sizeof u2, "%s/.config/systemd/user", bk_home());
	bk_sched_remove(p.id, u2, bk_have_systemd_user());
	bk_plan_delete_config(p.id);
	if (del_data) { J.plan = p; job_start(J_DELDATA); }
	else toast("%s", _("已刪除計畫（備份資料沒有動）"));
	reload_start();
}
static void act_del(const Arg *a)
{
	(void)a; if (cp < 0) return;
	del_data = 0; modal = M_DELPLAN;
}
static void modal_delplan(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 620, 360, _("刪除這個備份計畫？"), &x, &y, &w, &h);
	modal_open = 0;
	para(cr, x + 26, y + 56, w - 52, 13.5, P.text, 21, _("只會刪除計畫的設定與排程，之後不再自動備份。已經做好的備份資料夾預設不會動，你仍然可以用檔案管理員取回檔案。"), 1);
	checkbox(cr, x + 26, y + 168, _("同時刪除這個計畫所有的備份資料（無法復原）"), &del_data, w - 52);
	if (del_data) para(cr, x + 26, y + 190, w - 52, 12.5, P.bad, 19, _("會刪除所有由 Pomelo 備份建立的快照。刪除之前請確定你不再需要它們。其他不是這個工具建立的檔案不會被刪除。"), 1);
	if (button(cr, x + w - 26 - 130, y + h - 56, 130, 36, _("刪除計畫"), B_DANGER)) { modal = M_NONE; do_delete_plan(0); }
	else if (button(cr, x + w - 26 - 130 - 100, y + h - 56, 90, 36, _("取消"), B_NORMAL) || U->key == XK_Escape) modal = M_NONE;
	modal_open = 1;
}
static void plan_menu(void)
{
	static MenuItem m[12]; int n = 0;
	const BkPlanStatus *s = &DT.ps[cp];
	m[n++] = (MenuItem){ PG[cp].on ? _("取消備份") : _("立即備份"), PG[cp].on ? act_cancel : act_run, { 0 } };
	m[n++] = (MenuItem){ s->plan.paused ? _("繼續") : _("暫停"), act_pause, { 0 } };
	m[n++] = (MenuItem){ _("編輯…"), act_edit, { 0 } };
	m[n++] = (MenuItem){ _("還原…"), act_restore, { 0 } };
	m[n++] = (MenuItem){ _("複製為新計畫"), act_copy, { 0 } };
	m[n++] = (MenuItem){ _("開啟備份資料夾"), act_openfolder, { 0 } };
	m[n++] = (MenuItem){ _("驗證最新的快照"), act_verify, { 0 } };
	m[n++] = (MenuItem){ _("檢視紀錄"), act_log, { 0 } };
	m[n++] = (MenuItem){ _("刪除計畫…"), act_del, { 0 } };
	U->mx = rc_x + 22; U->my = rc_y + 12 - (int)scroll_[T_HOME]; pm_ui_menu(U, m, n);
}

/* ---- 數字卡 ---- */
static void numcard(cairo_t *cr, double x, double y, double w, double h, const char *label, const char *value, const char *sub, unsigned subcol)
{
	card(cr, x, y, w, h);
	txt(cr, x + 16, y + 20, 12.5, 0, P.dim, label);
	txte(cr, x + 16, y + 47, w - 32, 22, 1, P.text, value);
	if (sub && sub[0]) txte(cr, x + 16, y + h - 14, w - 32, 11.5, 0, subcol, sub);
}
static unsigned lv_col(int l) { return l == BK_LV_OK ? P.good : l == BK_LV_WARN ? P.warn : l == BK_LV_BAD ? P.bad : P.gray; }
static int lv_badge(int l) { return l == BK_LV_OK ? S_OK : l == BK_LV_WARN ? S_WARN : l == BK_LV_BAD ? S_BAD : S_OFF; }

static void ack_do(int arg) { (void)arg; bk_ack_set(90); toast("%s", _("已標為正常，90 天後再提醒")); reload_start(); }
static void ack_ask(const Arg *a) { (void)a; open_confirm(_("標為正常？"), _("如果你已經用別的方式備份（例如另一個備份程式、雲端備份服務、公司的備份系統），可以標為正常。90 天後會再問你一次。\n\n要記得：同步（Dropbox、Nextcloud 之類）不是備份。"), _("標為正常"), 0, ack_do, 0); }

static double page_home(cairo_t *cr, double cx, double cw)
{
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 26;
	txt(cr, x, y + 14, 24, 1, P.text, _("備份"));
	if (have_data && DT.np) { const char *l = _("立即備份全部"); double bw = btn_w(cr, l) + 6; Arg a0 = { 0 };
		if (button(cr, x + w - 150 - 10 - bw, y, bw, 34, l, B_NORMAL)) { for (int i = 0; i < DT.np; i++) if (!DT.ps[i].plan.encrypt && DT.ps[i].loaded) { start_backup(DT.ps[i].plan.id); PG[i].on = 1; any_running = 1; } toast("%s", _("開始備份")); last_load_t = 0; }
		(void)a0; }
	if (button(cr, x + w - 150, y, 150, 34, DT.np ? _("＋ 新增計畫") : _("設定備份"), B_PRIMARY)) wiz_open_new();
	y += 56;
	if (!have_data) { txt(cr, x, y + 20, 14, 0, P.dim, _("正在檢查電腦上的備份…")); return y + 60; }
	/* ---- 橫幅 ---- */
	int lvl = DT.j.level; char t1[300], t2[600];
	int never = 0;
	for (int i = 0; i < DT.np; i++) if (DT.ps[i].loaded && !DT.ps[i].last_ok && !DT.ps[i].plan.paused && !PG[i].on) never = 1;
	if (DT.np == 0 && lvl == BK_LV_BAD) {
		snprintf(t1, sizeof t1, "%s", _("沒有設定備份"));
		snprintf(t2, sizeof t2, "%s", _("電腦壞掉、誤刪檔案或中了勒索軟體時，沒有備份就救不回來。設定只要三步，之後會自動執行。"));
	} else if (any_running) {
		lvl = BK_LV_OK; snprintf(t1, sizeof t1, "%s", _("正在備份…")); snprintf(t2, sizeof t2, "%s", _("備份在背景進行，可以關掉這個視窗；進度會在下面顯示。"));
	} else if (DT.np && never && lvl != BK_LV_OK) {
		lvl = BK_LV_WARN; snprintf(t1, sizeof t1, "%s", _("還沒有成功備份過")); snprintf(t2, sizeof t2, "%s", _("計畫已經設定好了。按計畫上的「立即備份」做第一次備份。"));
	} else if (lvl == BK_LV_OK && DT.j.last && !DT.ack) {
		snprintf(t1, sizeof t1, _("備份正常：最近一次 %s成功"), fmt_ago(DT.j.last)); snprintf(t2, sizeof t2, "%s", DT.j.detail);
	} else { snprintf(t1, sizeof t1, "%s", DT.j.title); snprintf(t2, sizeof t2, "%s", DT.j.detail); }
	unsigned col = lv_col(lvl);
	double bh = 104;
	card(cr, x, y, w, bh);
	box(cr, x, y, 8, bh, 4, col, 1);
	box(cr, x + 8, y + 1, w - 9, bh - 2, 10, mix(P.card, col, P.dark ? 0.12 : 0.07), 1);
	badge(cr, any_running ? S_NEW : lv_badge(lvl), x + 54, y + bh / 2, 20);
	txte(cr, x + 100, y + 36, w - 130, 22, 1, col, t1);
	para(cr, x + 100, y + 50, w - 130, 13, P.dim, 20, t2, 1);
	y += bh + 16;
	/* ---- 建議（放在發現的下方）---- */
	if (DT.np && lvl != BK_LV_OK && DT.j.advice[0] && !any_running && !never) {
		const char *adv = DT.j.advice;
		const char *nl = strchr(adv, '\n');
		char why[400], how[400];
		snprintf(why, sizeof why, "%.*s", (int)(nl ? nl - adv : (int)strlen(adv)), adv);
		snprintf(how, sizeof how, "%s", nl ? nl + 1 : "");
		pm_font(cr, 13, 0);
		double ah = 52 + para(cr, x + 24, 0, w - 48, 13, P.text, 20, why, 0) + (how[0] ? 12 + para(cr, x + 24, 0, w - 48, 13, P.text, 20, how, 0) : 0) + 60;
		card(cr, x, y, w, ah);
		txt(cr, x + 24, y + 26, 14, 1, P.text, _("為什麼重要，怎麼做"));
		double ty = y + 40;
		ty += para(cr, x + 24, ty, w - 48, 13, P.text, 20, why, 1);
		if (how[0]) { ty += 12; ty += para(cr, x + 24, ty, w - 48, 13, P.dim, 20, how, 1); }
		double by = y + ah - 52;
		if (button(cr, x + 24, by, 140, 36, _("設定備份"), B_PRIMARY)) wiz_open_new();
		if (DT.np || DT.nd) { double bw = btn_w(cr, _("標為正常（我用其他方式備份）")) + 6; if (button(cr, x + 176, by, bw, 36, _("標為正常（我用其他方式備份）"), B_NORMAL)) ack_ask(NULL); }
		y += ah + 16;
	}
	if (DT.ack > now_ && DT.np == 0) { char b[200], dt[64]; bk_fmt_date(DT.ack, dt, sizeof dt); snprintf(b, sizeof b, _("已標為正常，%s 前不再提醒"), dt); txt(cr, x, y + 10, 12.5, 0, P.dim, b); if (button(cr, x + w - 130, y - 6, 130, 30, _("取消標記"), B_GHOST)) { bk_ack_set(0); reload_start(); } y += 34; }
	if (DT.np == 0) {
		/* ---- 空狀態：友善引導 ---- */
		double eh = 272;
		card(cr, x, y, w, eh);
		txt(cr, x + 28, y + 36, 17, 1, P.text, _("為什麼要備份？"));
		static const char *const why[3] = { N_("硬碟壞掉：硬碟遲早會壞，壞了裡面的照片與文件就拿不回來。"), N_("誤刪或改壞：備份可以回到昨天、上個月的樣子。"), N_("勒索軟體、被入侵：檔案被加密時，沒被碰到的備份是唯一的出路。") };
		for (int i = 0; i < 3; i++) { cairo_new_path(cr); fillc(cr, P.accent, 1); cairo_arc(cr, x + 36, y + 70 + i * 30, 4, 0, 7); cairo_fill(cr); txte(cr, x + 52, y + 70 + i * 30, w - 100, 13.5, 0, P.text, _(why[i])); }
		txt(cr, x + 28, y + 184, 13.5, 0, P.dim, _("三步設定：選要備份什麼 → 選存到哪裡 → 選多久備份一次。之後由系統排程自動執行，不用一直開著。"));
		if (button(cr, x + 28, y + eh - 62, 160, 40, _("設定備份"), B_PRIMARY)) wiz_open_new();
		y += eh + 16;
	} else {
		/* ---- 數字卡 ---- */
		time_t last = 0, next = 0; unsigned long long bytes = 0, avail = 0; int nsnap = 0, ok30 = 0, fail30 = 0, have_av = 0;
		for (int i = 0; i < DT.np; i++) {
			const BkPlanStatus *s = &DT.ps[i];
			if (s->last_ok > last) last = s->last_ok;
			if (s->next && (!next || s->next < next)) next = s->next;
			bytes += s->bytes; nsnap += s->nsnap; ok30 += s->ok30; fail30 += s->fail30;
			if (s->avail_known && (!have_av || s->avail < avail)) { avail = s->avail; have_av = 1; }
		}
		double gap = 14, cw3 = (w - gap * 2) / 3, ch = 82;
		char v[64], sb[100];
		snprintf(v, sizeof v, "%s", last ? fmt_ago(last) : "—"); numcard(cr, x, y, cw3, ch, _("最近備份"), v, last ? fmt_when(last) : _("還沒有成功的備份"), P.dim);
		snprintf(v, sizeof v, "%s", next ? fmt_when(next) : "—"); numcard(cr, x + cw3 + gap, y, cw3, ch, _("下次排程"), v, next ? "" : _("沒有自動排程"), P.dim);
		snprintf(v, sizeof v, "%s", bytes ? fmt_bytes(bytes) : "—"); numcard(cr, x + (cw3 + gap) * 2, y, cw3, ch, _("備份資料量"), v, _("最新一份快照"), P.dim);
		y += ch + gap;
		snprintf(v, sizeof v, "%d", nsnap); numcard(cr, x, y, cw3, ch, _("快照數"), v, _("每份都是完整的資料夾"), P.dim);
		snprintf(v, sizeof v, "%s", have_av ? fmt_bytes(avail) : "—"); snprintf(sb, sizeof sb, "%s", have_av ? "" : _("備份位置沒接上")); numcard(cr, x + cw3 + gap, y, cw3, ch, _("備份位置剩餘空間"), v, sb, P.warn);
		if (ok30 + fail30) snprintf(v, sizeof v, "%d%%", ok30 * 100 / (ok30 + fail30)); else snprintf(v, sizeof v, "—");
		snprintf(sb, sizeof sb, _("近 30 天 %d 次成功、%d 次失敗"), ok30, fail30);
		numcard(cr, x + (cw3 + gap) * 2, y, cw3, ch, _("成功率"), v, ok30 + fail30 ? sb : _("還沒有紀錄"), fail30 ? P.warn : P.dim);
		y += ch + 22;
		/* ---- 計畫清單 ---- */
		txt(cr, x, y + 10, 16, 1, P.text, _("備份計畫"));
		y += 30;
		for (int i = 0; i < DT.np; i++) {
			const BkPlanStatus *s = &DT.ps[i];
			const Prog *pg = &PG[i];
			double rh = pg->on ? 196 : 140;
			card(cr, x, y, w, rh);
			int stt = plan_state(i);
			badge(cr, stt, x + 30, y + 30, 9);
			txte(cr, x + 52, y + 26, w - 400, 15, 1, P.text, s->plan.name);
			if (s->plan.paused) { pm_font(cr, 15, 1); double nw = pm_textw(cr, s->plan.name); if (nw > w - 400) nw = w - 400; double pw; pill(cr, x + 52 + nw + 10, y + 26, _("已暫停"), P.gray, &pw); }
			char a[300], b[300], c[300], d[200];
			src_summary(&s->plan, a, sizeof a); dest_summary(&s->plan, b, sizeof b); sched_text(&s->plan, c, sizeof c);
			snprintf(d, sizeof d, _("%s　→　%s"), a, b);
			txte(cr, x + 52, y + 50, w - 440, 12.5, 0, P.dim, d);
			snprintf(d, sizeof d, _("%s　下次：%s"), c, s->plan.paused ? _("已暫停") : s->next ? fmt_when(s->next) : "—");
			txte(cr, x + 52, y + 70, w - 440, 12.5, 0, P.dim, d);
			/* 右側：最近結果 */
			char res[300];
			if (!s->loaded) snprintf(res, sizeof res, "%s", s->last_msg);
			else if (pg->on) snprintf(res, sizeof res, "%s", _("備份中"));
			else if (!s->last_try) snprintf(res, sizeof res, "%s", _("還沒有執行過"));
			else if (s->last_status == BK_EXIT_UNAVAIL) snprintf(res, sizeof res, "%s", s->last_msg);
			else snprintf(res, sizeof res, _("最近：%s　%s"), fmt_ago(s->last_try), s->last_status == BK_EXIT_OK ? _("成功") : s->last_status == BK_EXIT_WARN ? _("成功（有警告）") : _("失敗"));
			txtr(cr, x + w - 20, y + 28, 13, 1, stt == S_OK ? P.good : stt == S_BAD ? P.bad : stt == S_WARN ? P.warn : P.dim, res);
			if (s->last_msg[0] && !pg->on && s->last_status != BK_EXIT_UNAVAIL) txtr(cr, x + w - 20, y + 52, 12, 0, P.dim, s->last_msg);
			if (pg->on) {
				double pw = w - 104, frac = pg->total > 0 ? (double)pg->files / (double)pg->total : 0;
				if (frac > 1) frac = 1;
				box(cr, x + 52, y + 94, pw, 8, 4, P.dark ? 0x3a3a3d : 0xe8e8ec, 1);
				box(cr, x + 52, y + 94, pw * frac, 8, 4, P.accent, 1);
				char pr[300];
				snprintf(pr, sizeof pr, _("%s：已處理 %ld／%ld 個檔案　%s　速度 %s/秒　剩下約 %s"), !strcmp(pg->state, "scan") ? _("計算中") : !strcmp(pg->state, "verify") ? _("驗證") : !strcmp(pg->state, "prune") ? _("整理") : _("備份中"), pg->files, pg->total, fmt_bytes(pg->bytes), fmt_bytes((unsigned long long)pg->speed), fmt_eta(pg->eta));
				txte(cr, x + 52, y + 116, w - 104, 12.5, 0, P.text, pr);
				txte(cr, x + 52, y + 136, w - 104, 12, 0, P.dim, pg->cur);
			}
			/* 按鈕列 */
			double by = y + rh - 46, bx = x + 52;
			struct { const char *l; void (*fn)(const Arg *); int st; } bt[6] = {
				{ pg->on ? _("取消備份") : _("立即備份"), pg->on ? act_cancel : act_run, pg->on ? B_DANGER : B_PRIMARY },
				{ s->plan.paused ? _("繼續") : _("暫停"), act_pause, B_NORMAL }, { _("編輯"), act_edit, B_NORMAL }, { _("還原"), act_restore, B_NORMAL }, { _("紀錄"), act_log, B_NORMAL }, { _("刪除計畫"), act_del, B_GHOST } };
			for (int k = 0; k < 6; k++) {
				double bw = btn_w(cr, bt[k].l) + 4;
				if (button(cr, bx, by, bw, 32, bt[k].l, bt[k].st)) { cp = i; bt[k].fn(NULL); }
				bx += bw + 8;
			}
			if (rc_in(x, y, w, rh)) { cp = i; plan_menu(); }
			y += rh + 12;
		}
		y += 8;
	}
	/* ---- 其他備份跡象 ---- */
	int others = 0;
	for (int i = 0; i < DT.nd; i++) if (DT.det[i].kind != BK_DET_POMELO) others++;
	if (others) {
		txt(cr, x, y + 10, 16, 1, P.text, _("電腦上其他的備份跡象"));
		txte(cr, x + 210, y + 11, w - 210, 12.5, 0, P.dim, _("偵測到備份工具的設定，不等於備份有效；只有「最後一次」的時間可信。"));
		y += 30;
		int shown = 0;
		double rh = 52;
		for (int i = 0; i < DT.nd && shown < 8; i++) {
			const BkDet *d = &DT.det[i];
			if (d->kind == BK_DET_POMELO) continue;
			card(cr, x, y, w, rh);
			int st = !d->counts ? S_OFF : !d->last ? S_WARN : (now_ - d->last) / 86400 > warn_days ? S_WARN : d->same_disk == 1 ? S_WARN : S_OK;
			badge(cr, st, x + 28, y + rh / 2, 8);
			txte(cr, x + 50, y + 20, 220, 13.5, 1, P.text, d->name);
			char l[160];
			if (!d->counts) snprintf(l, sizeof l, "%s", _("同步，不算備份"));
			else if (d->last) snprintf(l, sizeof l, _("最後一次：%s"), fmt_ago(d->last));
			else snprintf(l, sizeof l, "%s", _("最後一次：未知"));
			txte(cr, x + 50, y + 38, 220, 12, 0, P.dim, l);
			txte(cr, x + 280, y + 20, w - 300, 12.5, 0, P.text, d->where);
			txte(cr, x + 280, y + 38, w - 300, 12, 0, d->same_disk == 1 ? P.warn : P.dim, d->same_disk == 1 && d->counts ? _("和系統在同一顆硬碟上：硬碟壞掉就一起不見") : d->note);
			y += rh + 8; shown++;
		}
		y += 8;
	}
	return y + 20;
}
