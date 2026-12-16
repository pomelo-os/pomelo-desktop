/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-logs.h — 「日誌」分頁：日誌檢視器（虛擬捲動，只載入看得到的行）與事件時間線
 *
 * 效能：開啟分頁到第一個畫面不讀任何日誌；進入分頁後才在背景執行緒建立索引（串流，不載入記憶體）；
 * 篩選與搜尋在索引上做；閒置不輪詢（「即時追蹤」是使用者開啟、而且頁面可見時才用 inotify／journalctl -f）。 */

/* ---------------------------------------------------------------- 狀態 */

typedef struct {
	pthread_t th;
	volatile int running, done, cancel, progress;
	IFilter f;
	char admindir[600];
	int use_admin;
	IView *v;
	double secs;
} LgJob;
static LgJob lgj;
static IView *lg_v;
static int lg_sub;                          /* 0 日誌、1 時間線 */
static int lg_range = 1;                    /* 0 一小時、1 今天、2 七天、3 自訂 */
static char lg_from[32], lg_until[32];
static int lg_level;                        /* 0 全部、1 警告以上、2 只看錯誤 */
static char lg_text[200], lg_unit[48];
static int lg_sec;                          /* 只看安全事件 */
static unsigned lg_ev = EV_ALL;
static long lg_top, lg_sel = -1;            /* 第一個看得到的列、選取的列 */
static int lg_started, lg_anon, lg_follow, lg_drag;
static double lg_load_secs, lg_filter_secs;
static char lg_admin_dir[600];
static int lg_jlimit = 100000;                /* journald 最多讀幾行（由新到舊）；按「載入較早的日誌」放大 */
static int lg_need_admin;
static ILine lg_selline;
static char lg_ctx[7][320]; static int lg_nctx;
static int lg_ev_count[EV_N];
static long lg_lv[3];
static int lg_follow_fds[2], lg_nfollow;

static double lg_clock(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void lg_make_filter(IFilter *f)
{
	intr_filter_default(f);
	struct tm tm;
	time_t t = now_;
	switch (lg_range) {
	case 0: f->from = now_ - 3600; break;
	case 1: localtime_r(&t, &tm); tm.tm_hour = tm.tm_min = tm.tm_sec = 0; tm.tm_isdst = -1; f->from = mktime(&tm); break;
	case 2: f->from = now_ - 7 * DR_DAY; break;
	default:
		if (!intr_parse_when(lg_from, now_, &f->from)) f->from = now_ - DR_DAY;
		if (lg_until[0] && !intr_parse_when(lg_until, now_, &f->until)) f->until = 0;
	}
	f->level_max = lg_level == 0 ? 2 : lg_level == 1 ? 1 : 0;
	f->security = lg_sec;
	f->ev_mask = lg_ev ? lg_ev : EV_ALL;
	snprintf(f->unit, sizeof f->unit, "%s", lg_unit);
	snprintf(f->text, sizeof f->text, "%s", lg_text);
	f->journal_lines = lg_jlimit;
}

static void lg_apply(void)
{
	if (!lg_v) return;
	IFilter f;
	lg_make_filter(&f);
	double t0 = lg_clock();
	intr_view_filter(lg_v, &f, NULL);
	lg_filter_secs = lg_clock() - t0;
	long n = intr_view_count(lg_v);
	lg_top = n > 20 ? n - 20 : 0;      /* 從最新的開始看 */
	lg_sel = -1;
	lg_nctx = 0;
}

static void *lg_main(void *a)
{
	(void)a;
	double t0 = lg_clock();
	IView *v = intr_view_new();
	intr_view_load(v, &lgj.f, lgj.use_admin ? lgj.admindir : NULL, &lgj.cancel, &lgj.progress);
	lgj.v = v;
	lgj.secs = lg_clock() - t0;
	__atomic_store_n(&lgj.done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void lg_start(void)
{
	if (lgj.running) return;
	char keep[600];
	snprintf(keep, sizeof keep, "%s", lg_admin_dir);
	memset(&lgj, 0, sizeof lgj);
	lg_make_filter(&lgj.f);
	if (keep[0]) { snprintf(lgj.admindir, sizeof lgj.admindir, "%s", keep); lgj.use_admin = 1; }
	lgj.running = 1;
	if (lg_follow) { if (lg_v) intr_view_follow_stop(lg_v); lg_nfollow = 0; }
	if (pthread_create(&lgj.th, NULL, lg_main, NULL)) { lgj.running = 0; toast("%s", _("無法開始讀取日誌")); }
}

static void lg_after_load(void)
{
	intr_view_stats(lg_v, lg_ev_count, EV_N, lg_lv);
	lg_load_secs = lgj.secs;
	{
		ISource s[LS_N];
		int n = intr_sources(s, LS_N);
		lg_need_admin = 0;
		if (!lg_admin_dir[0]) for (int i = 0; i < n; i++) if (s[i].need_admin) lg_need_admin++;
	}
	lg_apply();
	if (lg_follow) lg_nfollow = intr_view_follow_start(lg_v, lg_follow_fds, 2);
}

static int lg_busy(void) { return lgj.running || (lg_follow && lg_nfollow && tab == T_LOGS && lg_sub == 0); }
static int lg_tick(void)
{
	int ch = 0;
	if (lgj.running && __atomic_load_n(&lgj.done, __ATOMIC_ACQUIRE)) {
		pthread_join(lgj.th, NULL);
		lgj.running = 0;
		if (lgj.cancel) { intr_view_free(lgj.v); lgj.v = NULL; }
		else {
			if (lg_v) intr_view_free(lg_v);
			lg_v = lgj.v;
			lgj.v = NULL;
			lg_after_load();
		}
		ch = 1;
	}
	/* 即時追蹤：只在開啟、頁面可見的時候才看 inotify 與 journalctl -f 的管道 */
	if (lg_follow && lg_v && lg_nfollow && tab == T_LOGS && lg_sub == 0 && !lgj.running) {
		struct pollfd pf[2];
		for (int i = 0; i < lg_nfollow; i++) { pf[i].fd = lg_follow_fds[i]; pf[i].events = POLLIN; pf[i].revents = 0; }
		if (poll(pf, (nfds_t)lg_nfollow, 0) > 0) {
			long before = intr_view_count(lg_v);
			int atend = lg_top + 20 >= before;
			if (intr_view_follow_pump(lg_v) > 0) {
				IFilter f;
				lg_make_filter(&f);
				f.until = 0;
				intr_view_filter(lg_v, &f, NULL);
				intr_view_stats(lg_v, lg_ev_count, EV_N, lg_lv);
				if (atend) { long n = intr_view_count(lg_v); lg_top = n > 20 ? n - 20 : 0; }
				ch = 1;
			}
		}
	}
	return ch || lgj.running;
}

/* ---------------------------------------------------------------- 取得選取行的詳細 */

static void lg_select(long row)
{
	lg_sel = row;
	lg_nctx = 0;
	if (!lg_v || row < 0 || row >= intr_view_count(lg_v)) return;
	intr_view_line(lg_v, row, &lg_selline);
	/* 前後文：未篩選索引中，這一行前後各 3 行 */
	long i0 = lg_selline.idx - 3;
	for (long i = i0; i <= lg_selline.idx + 3; i++) {
		ILine l;
		if (i < 0 || i >= intr_view_total(lg_v) || intr_view_raw(lg_v, i, &l)) continue;
		char ts[40];
		struct tm tm;
		localtime_r(&l.ts, &tm);
		strftime(ts, sizeof ts, "%H:%M:%S", &tm);
		snprintf(lg_ctx[lg_nctx], sizeof lg_ctx[0], "%s%s %s", i == lg_selline.idx ? "▶ " : "   ", ts, l.text);
		lg_nctx++;
	}
}

/* ---------------------------------------------------------------- 右鍵選單與動作 */

static void lg_fmt_line(const ILine *l, char *out, size_t n)
{
	char ts[40];
	struct tm tm;
	localtime_r(&l->ts, &tm);
	strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
	snprintf(out, n, "%s %s", ts, l->text);
}
static void lg_sel_event(IEvent *e)
{
	const char *body = lg_selline.text, *c = strstr(body, ": ");
	if (c && c - body < 60) body = c + 2;
	intr_classify(lg_selline.unit, body, e);
	if (!e->ip[0]) { const char *h = strstr(body, " from "); if (h) { size_t k = 0; h += 6; while (h[k] && h[k] != ' ' && k < sizeof e->ip - 1) { e->ip[k] = h[k]; k++; } e->ip[k] = 0; } }
}
static void lg_m_copy_line(const Arg *a) { (void)a; char b[1400]; lg_fmt_line(&lg_selline, b, sizeof b); ix_copy(b); }
static void lg_m_copy_ip(const Arg *a) { (void)a; IEvent e; lg_sel_event(&e); if (e.ip[0]) ix_copy(e.ip); else toast("%s", _("這一行沒有來源位址")); }
static void lg_m_copy_user(const Arg *a) { (void)a; IEvent e; lg_sel_event(&e); if (e.user[0]) ix_copy(e.user); else toast("%s", _("這一行沒有使用者")); }
static void lg_m_copy_unit(const Arg *a) { (void)a; ix_copy(lg_selline.unit); }
static void lg_m_copy_text(const Arg *a) { (void)a; ix_copy(lg_selline.text); }
static void lg_m_filter_ip(const Arg *a)
{
	(void)a;
	IEvent e;
	lg_sel_event(&e);
	if (!e.ip[0]) { toast("%s", _("這一行沒有來源位址")); return; }
	snprintf(lg_text, sizeof lg_text, "%s", e.ip);
	lg_apply();
}
static void lg_m_filter_user(const Arg *a)
{
	(void)a;
	IEvent e;
	lg_sel_event(&e);
	if (!e.user[0]) { toast("%s", _("這一行沒有使用者")); return; }
	snprintf(lg_text, sizeof lg_text, "%s", e.user);
	lg_apply();
}
static void lg_m_filter_unit(const Arg *a) { (void)a; snprintf(lg_unit, sizeof lg_unit, "%s", lg_selline.unit); lg_apply(); }
static void lg_m_clear(const Arg *a) { (void)a; lg_text[0] = 0; lg_unit[0] = 0; lg_ev = EV_ALL; lg_sec = 0; lg_apply(); }
static void lg_add_tl(int evidence)
{
	ix_tl_load();
	TEvent e;
	tl_from_line(&lg_selline, &e);
	e.evidence = evidence;
	tl_add(&ix_tl, &e);
	tl_save(&ix_tl);
	toast("%s", evidence ? _("已標記為證據並加入時間線") : _("已加入事件時間線"));
}
static void lg_m_tl(const Arg *a) { (void)a; lg_add_tl(0); }
static void lg_m_evidence(const Arg *a) { (void)a; lg_add_tl(1); }
static void lg_m_reveal(const Arg *a)
{
	(void)a;
	char path[600];
	if (lg_selline.file[0] != '/') { toast("%s", _("這一行來自 journald，沒有對應的檔案")); return; }
	snprintf(path, sizeof path, "%s", lg_selline.file);
	char *sl = strrchr(path, '/');
	if (sl && sl != path) *sl = 0;
	char cmd[700];
	snprintf(cmd, sizeof cmd, "pomelo-files '%s'", path);
	pm_spawn(cmd);
}

static void lg_m_packets(const Arg *a) { (void)a; IEvent e; lg_sel_event(&e); char nt[160]; snprintf(nt, sizeof nt, "%s %s", lg_selline.unit, e.user); ix_open_packets(e.ip, lg_selline.ts, nt); }
static void lg_m_netscan(const Arg *a) { (void)a; IEvent e; lg_sel_event(&e); ix_open_netscan(e.ip); }

static void lg_menu(long row, int x, int y)
{
	static MenuItem m[18];
	int n = 0;
	lg_select(row);
	IEvent ev0;
	lg_sel_event(&ev0);
	int ipok = ev0.ip[0] && intr_valid_ipaddr(ev0.ip);
	m[n++] = (MenuItem){ N_("複製這一行"), lg_m_copy_line, { 0 } };
	m[n++] = (MenuItem){ N_("複製訊息本文"), lg_m_copy_text, { 0 } };
	m[n++] = (MenuItem){ N_("複製來源位址"), lg_m_copy_ip, { 0 } };
	m[n++] = (MenuItem){ N_("複製使用者"), lg_m_copy_user, { 0 } };
	m[n++] = (MenuItem){ N_("複製服務名稱"), lg_m_copy_unit, { 0 } };
	m[n++] = (MenuItem){ NULL, NULL, { 0 } };
	m[n++] = (MenuItem){ N_("以此來源 IP 過濾"), lg_m_filter_ip, { 0 } };
	m[n++] = (MenuItem){ N_("以此使用者過濾"), lg_m_filter_user, { 0 } };
	m[n++] = (MenuItem){ N_("以此服務過濾"), lg_m_filter_unit, { 0 } };
	m[n++] = (MenuItem){ N_("清除所有過濾"), lg_m_clear, { 0 } };
	m[n++] = (MenuItem){ NULL, NULL, { 0 } };
	if (ipok && ix_have_pk()) m[n++] = (MenuItem){ N_("在封包分析器中查看（會開啟，需你自己確認後才開始擷取）"), lg_m_packets, { 0 } };
	if (ipok && ix_have_ns() && dr_addr_scope(ev0.ip) < 2) m[n++] = (MenuItem){ N_("在網路探索中查看這台設備"), lg_m_netscan, { 0 } };
	m[n++] = (MenuItem){ N_("加入事件時間線"), lg_m_tl, { 0 } };
	m[n++] = (MenuItem){ N_("標記為證據"), lg_m_evidence, { 0 } };
	m[n++] = (MenuItem){ N_("在檔案管理員顯示來源檔"), lg_m_reveal, { 0 } };
	U->mx = x + 4; U->my = y + 4;
	pm_ui_menu(U, m, n);
}

/* ---------------------------------------------------------------- 匯出 */

static void lg_export(void)
{
	if (!lg_v) return;
	char path[600];
	static const PmFileType ty[] = { { N_("文字檔"), "txt" }, { "JSON", "json" } };
	int t = 0;
	char name[120];
	struct tm tm;
	time_t nw = time(NULL);
	localtime_r(&nw, &tm);
	strftime(name, sizeof name, "logs-%Y%m%d-%H%M.txt", &tm);
	if (!pm_file_dialog(_("匯出日誌"), "pomelo-doctor", dr_app_icon, 1, getenv("HOME"), name, ty, 2, &t, path, sizeof path)) return;
	IFilter f;
	lg_make_filter(&f);
	int json = intr_ends(path, ".json");
	if (intr_view_export(lg_v, path, json, lg_anon, &f, 0) == 0) toast(_("已匯出 %ld 行：%s"), intr_view_count(lg_v), path);
	else toast("%s", _("匯出失敗"));
}

/* ---------------------------------------------------------------- 日誌頁 */

static const char *const lg_range_names[] = { N_("最近 1 小時"), N_("今天"), N_("7 天"), N_("自訂") };
static const char *const lg_level_names[] = { N_("全部"), N_("警告以上"), N_("只看錯誤") };

static unsigned lg_ev_col(int ev)
{
	int sv = intr_ev_sev(ev, 0);
	if (ev == EV_FAIL_LOGIN || ev == EV_SSHD_ODD || ev == EV_SEGFAULT) return P.warn;
	if (ev == EV_OK_LOGIN) return P.good;
	if (ev == EV_KERNEL || ev == EV_MODULE || ev == EV_ACCOUNT || ev == EV_PASSWD) return P.bad;
	return sv >= DR_SEV_MED ? P.bad : P.accent;
}

static void lg_toolbar(cairo_t *cr, double x, double *yp, double w)
{
	double y = *yp;
	int changed_text = 0, enter = 0;
	/* 第一列：時間範圍、等級、安全事件開關 */
	static const char *rl[4], *ll[3];
	for (int i = 0; i < 4; i++) rl[i] = _(lg_range_names[i]);
	for (int i = 0; i < 3; i++) ll[i] = _(lg_level_names[i]);
	double xx = x;
	int r = lg_range;
	pm_font(cr, 13, 0);
	if (segment(cr, xx, y, 32, rl, 4, &r, 0)) { lg_range = r; if (r != 3) { lg_start(); } pm_ui_redraw(U); }
	{ double sw = 0; for (int i = 0; i < 4; i++) sw += pm_textw(cr, rl[i]) + 26; xx += sw + 18; }
	int lv = lg_level;
	if (segment(cr, xx, y, 32, ll, 3, &lv, 0)) { lg_level = lv; lg_apply(); pm_ui_redraw(U); }
	{ double sw = 0; for (int i = 0; i < 3; i++) sw += pm_textw(cr, ll[i]) + 26; xx += sw + 18; }
	{   /* 兩個開關：太長（例如俄文）放不下就換到下一列 */
		pm_font(cr, 13, 0);
		double need = pm_textw(cr, _("只看安全事件")) + pm_textw(cr, _("即時追蹤")) + 10 + 56 + 10 + 42;
		if (xx + need > x + w) { y += 42; xx = x; }
	}
	txt(cr, xx, y + 16, 13, 0, P.text, _("只看安全事件"));
	pm_font(cr, 13, 0);
	xx += pm_textw(cr, _("只看安全事件")) + 10;
	int s = lg_sec;
	if (toggle(cr, xx, y + 4, &s)) { lg_sec = s; lg_apply(); pm_ui_redraw(U); }
	xx += 56;
	txt(cr, xx, y + 16, 13, 0, P.text, _("即時追蹤"));
	pm_font(cr, 13, 0);
	xx += pm_textw(cr, _("即時追蹤")) + 10;
	int fo = lg_follow;
	if (toggle(cr, xx, y + 4, &fo)) {
		lg_follow = fo;
		if (lg_v) { if (fo) lg_nfollow = intr_view_follow_start(lg_v, lg_follow_fds, 2); else { intr_view_follow_stop(lg_v); lg_nfollow = 0; } }
		pm_ui_redraw(U);
	}
	y += 42;
	if (lg_range == 3) {
		txt(cr, x, y + 16, 12.5, 0, P.dim, _("從"));
		int ch = 0;
		ix_tfield(cr, x + 24, y, 190, 32, lg_from, sizeof lg_from, "2026-11-14 08:00", 11, &ch, 0);
		txt(cr, x + 232, y + 16, 12.5, 0, P.dim, _("到"));
		ix_tfield(cr, x + 256, y, 190, 32, lg_until, sizeof lg_until, _("現在"), 12, &ch, 0);
		const char *ap = _("套用");
		double aw = btn_w(cr, ap);
		if (button(cr, x + 460, y, aw, 32, ap, B_PRIMARY) || (ch && ix_focus >= 11 && ix_focus <= 12 && U->key == XK_Return)) { lg_start(); pm_ui_redraw(U); }
		y += 42;
	}
	/* 第二列：搜尋與服務 */
	const char *sb = _("搜尋"), *cl = _("清除");
	double sbw = btn_w(cr, sb), clw = btn_w(cr, cl);
	double sw2 = w - 170 - 10 - sbw - 10 - clw - 10;
	if (sw2 < 200) sw2 = 200;
	enter = ix_tfield(cr, x, y, sw2, 34, lg_text, sizeof lg_text, _("搜尋：多個關鍵字（都要有）、-排除字、\"片語\"，不分大小寫；按 Enter"), 1, &changed_text, 0);
	int ch2 = 0;
	int enter2 = ix_tfield(cr, x + sw2 + 10, y, 170, 34, lg_unit, sizeof lg_unit, _("服務或程式（例：sshd）"), 2, &ch2, 0);
	if (button(cr, x + sw2 + 190, y, sbw, 34, sb, B_PRIMARY) || enter || enter2) { lg_apply(); pm_ui_redraw(U); }
	if (button(cr, x + sw2 + 200 + sbw, y, clw, 34, cl, B_NORMAL)) { lg_m_clear(NULL); pm_ui_redraw(U); }
	y += 46;
	/* 第三列：事件類別（可切換顯示） */
	{
		double cxp = x, cyp = y;
		for (int e = 0; e < EV_N; e++) {
			char b[96];
			snprintf(b, sizeof b, "%s %s %d", intr_ev_glyph(e), intr_ev_name(e), lg_ev_count[e]);
			pm_font(cr, 12, 0);
			double cw_ = pm_textw(cr, b) + 22;
			if (cxp + cw_ > x + w) { cxp = x; cyp += 32; }
			int on = (lg_ev & EV_BIT(e)) != 0;
			unsigned col = lg_ev_col(e);
			box(cr, cxp, cyp, cw_, 26, 13, on ? col : P.dim, on ? 0.18 : 0.08);
			if (on) box(cr, cxp, cyp, 4, 26, 2, col, 1);
			txtc(cr, cxp + cw_ / 2 + 1, cyp + 13, 12, on, on ? P.text : P.dim, b);
			if (clk(cxp, cyp, cw_, 26)) { lg_ev ^= EV_BIT(e); if (!lg_ev) lg_ev = EV_ALL; lg_apply(); pm_ui_redraw(U); }
			cxp += cw_ + 6;
		}
		y = cyp + 36;
	}
	*yp = y;
}

static void lg_detail(cairo_t *cr, double x, double y, double w, double h)
{
	card(cr, x, y, w, h);
	if (lg_sel < 0 || !lg_v) { txt(cr, x + 20, y + h / 2, 13, 0, P.dim, _("點一行看詳細內容（解析出來的欄位與前後文）；按右鍵有更多動作")); return; }
	const ILine *l = &lg_selline;
	char ts[48];
	struct tm tm;
	localtime_r(&l->ts, &tm);
	strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
	IEvent e;
	lg_sel_event(&e);
	char fields[500];
	intr_events_text(&e, fields, sizeof fields);
	double lx = x + 18, mid = x + w * 0.42;
	char hd[200];
	snprintf(hd, sizeof hd, "%s　%s", ts, intr_source_name(l->src));
	txt(cr, lx, y + 20, 13, 1, P.text, hd);
	if (l->ev >= 0) ix_tag(cr, lx + 4 + (pm_font(cr, 13, 1), pm_textw(cr, hd)), y + 20, intr_ev_name(l->ev), lg_ev_col(l->ev), 0);
	cairo_save(cr);
	cairo_rectangle(cr, x + 6, y + 34, mid - x - 14, h - 40);
	cairo_clip(cr);
	if (fields[0]) ix_para(cr, lx, y + 36, mid - x - 30, 12.5, 0, P.dim, 19, fields, 1);
	else txt(cr, lx, y + 50, 12.5, 0, P.dim, _("這一行沒有被辨認為安全事件"));
	cairo_restore(cr);
	dr_fillc(cr, P.line, 1); cairo_rectangle(cr, mid - 8, y + 12, 1, h - 24); cairo_fill(cr);
	txt(cr, mid + 6, y + 20, 12, 1, P.dim, _("前後文"));
	if (e.ip[0] && intr_valid_ipaddr(e.ip) && ix_have_pk()) txte(cr, lx, y + h - 12, mid - x - 30, 11, 0, P.dim, _("右鍵：在封包分析器中查看（需你自己確認後才開始擷取）"));
	for (int i = 0; i < lg_nctx && i < 7; i++) {
		int cur = strstr(lg_ctx[i], "▶") == lg_ctx[i];
		txte(cr, mid + 6, y + 38 + i * 18, x + w - mid - 22, 12, cur, cur ? P.text : P.dim, lg_ctx[i]);
	}
}

static void page_logs_list(cairo_t *cr, double cx, double cw, double x, double y, double w, int rc, int rx, int ry)
{
	(void)cx; (void)cw;
	double detail_h = 150, status_h = 26;
	double lh = 24, listh = H_ - y - detail_h - status_h - 22;
	if (listh < 120) listh = 120;
	card(cr, x, y, w, listh);
	long n = lg_v ? intr_view_count(lg_v) : 0;
	long vis = (long)((listh - 10) / lh);
	/* 捲動：滾輪、鍵盤、拖曳捲軸 */
	if (lg_v && n > 0) {
		if (wheel_) { lg_top += wheel_ * 3; wheel_ = 0; }
		if (!ix_focus && U->key) {
			if (U->key == XK_Page_Down) lg_top += vis - 1;
			else if (U->key == XK_Page_Up) lg_top -= vis - 1;
			else if (U->key == XK_Home) lg_top = 0;
			else if (U->key == XK_End) lg_top = n;
			else if (U->key == XK_Down) { if (lg_sel < n - 1) { lg_select(lg_sel + 1); if (lg_sel >= lg_top + vis) lg_top = lg_sel - vis + 1; } }
			else if (U->key == XK_Up) { if (lg_sel > 0) { lg_select(lg_sel - 1); if (lg_sel < lg_top) lg_top = lg_sel; } }
		}
		if (lg_top > n - vis) lg_top = n - vis;
		if (lg_top < 0) lg_top = 0;
	}
	cairo_save(cr);
	cairo_rectangle(cr, x, y, w, listh);
	cairo_clip(cr);
	double ty = y + 6;
	if (!lg_v) {
		if (lgj.running) {
			txt(cr, x + 24, y + 40, 15, 1, P.text, _("正在建立索引…"));
			txt(cr, x + 24, y + 66, 12.5, 0, P.dim, _("串流讀取日誌（不會全部載入記憶體）；可以先調整條件。"));
			box(cr, x + 24, y + 86, w - 48, 8, 4, P.dark ? 0x3a3a3d : 0xe8e8ec, 1);
			box(cr, x + 24, y + 86, (w - 48) * (lgj.progress < 2 ? 2 : lgj.progress) / 100.0, 8, 4, P.accent, 1);
		} else txt(cr, x + 24, y + 40, 14, 0, P.dim, _("進入這一頁之後才會讀取日誌。"));
	} else if (n == 0) {
		txt(cr, x + 24, y + 40, 15, 1, P.text, _("這個條件下沒有日誌"));
		ix_para(cr, x + 24, y + 56, w - 48, 12.5, 0, P.dim, 19, _("可能是時間範圍太小、條件太嚴格，或這個系統沒有這些日誌檔。有些來源需要管理員權限才讀得到。"), 1);
	} else {
		pm_font(cr, 12.5, 0);
		for (long i = 0; i < vis + 1 && lg_top + i < n; i++) {
			long row = lg_top + i;
			double ry0 = ty + i * lh;
			ILine l;
			if (intr_view_line(lg_v, row, &l)) continue;
			int sel = row == lg_sel, hvr = hov(x, ry0, w - 16, lh);
			if (sel) box(cr, x + 4, ry0, w - 24, lh, 6, P.accent, 0.22);
			else if (hvr) box(cr, x + 4, ry0, w - 24, lh, 6, P.hover, 1);
			char ts[40];
			struct tm tm;
			localtime_r(&l.ts, &tm);
			strftime(ts, sizeof ts, lg_range >= 2 ? "%m-%d %H:%M:%S" : "%H:%M:%S", &tm);
			unsigned tc = l.level == 0 ? P.bad : l.level == 1 ? P.warn : P.text;
			if (l.ev >= 0) {
				unsigned ec = lg_ev_col(l.ev);
				if ((l.evmask & 0x4000) && l.ev == EV_OK_LOGIN) ec = P.bad;
				box(cr, x + 6, ry0 + 3, 3, lh - 6, 1.5, ec, 1);
				txtc(cr, x + 24, ry0 + lh / 2, 13, 1, ec, intr_ev_glyph(l.ev));
			}
			txt(cr, x + 40, ry0 + lh / 2, 12, 0, P.dim, ts);
			double tx = x + 40 + (lg_range >= 2 ? 112 : 70);
			char un[48];
			snprintf(un, sizeof un, "%s", l.unit);
			txte(cr, tx, ry0 + lh / 2, 120, 12, 1, P.dim, un);
			double mx2 = tx + 128;
			if ((l.evmask & 0x8000)) { double tw2 = ix_tag(cr, mx2, ry0 + lh / 2, _("新來源"), P.warn, 0); mx2 += tw2 + 6; }
			if ((l.evmask & 0x4000)) { double tw2 = ix_tag(cr, mx2, ry0 + lh / 2, "root", P.bad, 0); mx2 += tw2 + 6; }
			const char *body = strstr(l.text, ": ");
			body = body && body - l.text < 60 ? body + 2 : l.text;
			txte(cr, mx2, ry0 + lh / 2, x + w - 30 - mx2, 12.5, 0, l.ev >= 0 || l.level < 2 ? tc : P.text, body);
			if (clk(x + 4, ry0, w - 24, lh)) { lg_select(row); pm_ui_redraw(U); }
			if (rc && rx >= x && rx < x + w - 16 && ry >= ry0 && ry < ry0 + lh) lg_menu(row, rx, ry);
		}
		/* 捲軸 */
		if (n > vis) {
			double th = (listh - 12) * (double)vis / (double)n;
			if (th < 28) th = 28;
			double tr = lg_top / (double)(n - vis > 0 ? n - vis : 1);
			double tyy = y + 6 + tr * (listh - 12 - th);
			int over = mx_ >= x + w - 16 && mx_ < x + w - 2 && my_ >= y && my_ < y + listh;
			if (over && U->down && !lg_drag && !modal_open) lg_drag = 1;
			if (!U->down) lg_drag = 0;
			if (lg_drag) { double f2 = (my_ - y - 6 - th / 2) / (listh - 12 - th); if (f2 < 0) f2 = 0; if (f2 > 1) f2 = 1; lg_top = (long)(f2 * (double)(n - vis)); pm_ui_redraw(U); }
			box(cr, x + w - 12, tyy, 6, th, 3, P.dim, over || lg_drag ? 0.7 : 0.4);
		}
	}
	cairo_restore(cr);
	/* 詳細 */
	lg_detail(cr, x, y + listh + 10, w, detail_h);
	/* 狀態列 */
	{
		char b[400], un[200] = "";
		if (lg_v) {
			char names[8][24];
			int nn = intr_view_sources_used(lg_v, names, 8);
			for (int i = 0; i < nn; i++) snprintf(un + strlen(un), sizeof un - strlen(un), "%s%s", i ? "、" : "", names[i]);
			snprintf(b, sizeof b, _("%ld 行（索引共 %ld 行）　來源：%s　載入 %.2f 秒　篩選 %.0f 毫秒　索引約 %.0f MB%s"), n, intr_view_total(lg_v), un, lg_load_secs, lg_filter_secs * 1000, intr_view_mem(lg_v) / 1048576.0, intr_view_truncated(lg_v) ? _("　（超過上限，只保留最新的）") : "");
			long jl2 = 0;
			if (intr_view_partial(lg_v, &jl2)) { char nb[240]; snprintf(nb, sizeof nb, _("（journald 只載入最近的 %ld 行，可按「載入較早的日誌」擴大）"), jl2); char old2[400]; snprintf(old2, sizeof old2, "%s", b); snprintf(b, sizeof b, "%s　%s", nb, old2); }
		} else snprintf(b, sizeof b, "%s", lgj.running ? _("讀取中…") : _("尚未讀取"));
		pm_font(cr, 12, 0);
		double aw2 = pm_textw(cr, _("匯出時去識別化")) + 56;
		txte(cr, x, y + listh + detail_h + 24, w - aw2 - 10, 11.5, 0, P.dim, b);
		{ int an = lg_anon; if (toggle(cr, x + w - 44, y + listh + detail_h + 14, &an)) { lg_anon = an; pm_ui_redraw(U); } txtr(cr, x + w - 52, y + listh + detail_h + 24, 12, 0, P.dim, _("匯出時去識別化")); }
	}
}

/* ---------------------------------------------------------------- 時間線 */

static double tl_t0, tl_span;     /* 目前看到的時間範圍 */
static int tl_sel = -1, tl_hover = -1, tl_scroll, tl_inited, tl_drag;
static double tl_drag_x; static double tl_drag_t0;
static TEvent tl_sug[24]; static int tl_nsug, tl_sug_score[24];
static char tl_note[120];

static void tl_fit(void)
{
	ix_tl_load();
	if (!ix_tl.n) { tl_t0 = now_ - 3600; tl_span = 3600; return; }
	double a = (double)ix_tl.v[0].ts, b = (double)ix_tl.v[ix_tl.n - 1].ts;
	double sp = b - a;
	if (sp < 600) sp = 600;
	tl_t0 = a - sp * 0.08;
	tl_span = sp * 1.16;
}

static void tl_tickfmt(double step, time_t t, char *out, size_t n)
{
	struct tm tm;
	localtime_r(&t, &tm);
	if (step >= 86400) strftime(out, n, "%m-%d", &tm);
	else if (step >= 3600) strftime(out, n, "%m-%d %H:%M", &tm);
	else strftime(out, n, "%H:%M:%S", &tm);
}

static void tl_suggest_for(int idx)
{
	tl_nsug = 0;
	if (!lg_v) { toast("%s", _("先到「日誌」頁讀取日誌（時間範圍要涵蓋這個事件），才能找關聯事件")); return; }
	tl_nsug = tl_suggest(lg_v, &ix_tl.v[idx], 600, tl_sug, 24, tl_sug_score);
	if (!tl_nsug) toast("%s", _("在這個事件前後 10 分鐘內沒有找到關聯的安全事件（也許日誌的時間範圍不夠）"));
}

static void tl_m_suggest(const Arg *a) { (void)a; if (tl_sel >= 0 && tl_sel < ix_tl.n) tl_suggest_for(tl_sel); }
static void tl_m_evidence(const Arg *a) { (void)a; if (tl_sel >= 0 && tl_sel < ix_tl.n) { ix_tl.v[tl_sel].evidence = !ix_tl.v[tl_sel].evidence; tl_save(&ix_tl); } }
static void tl_m_remove(const Arg *a) { (void)a; if (tl_sel >= 0 && tl_sel < ix_tl.n) { tl_remove(&ix_tl, tl_sel); tl_sel = -1; tl_nsug = 0; tl_save(&ix_tl); } }
static void tl_m_copy(const Arg *a) { (void)a; if (tl_sel >= 0 && tl_sel < ix_tl.n) ix_copy(ix_tl.v[tl_sel].text); }
static void tl_m_fit(const Arg *a) { (void)a; tl_fit(); }

static void tl_m_packets(const Arg *a) { (void)a; if (tl_sel >= 0 && tl_sel < ix_tl.n) { const TEvent *e = &ix_tl.v[tl_sel]; ix_open_packets(e->ip, e->ts, e->text); } }
static void tl_m_netscan(const Arg *a) { (void)a; if (tl_sel >= 0 && tl_sel < ix_tl.n) ix_open_netscan(ix_tl.v[tl_sel].ip); }

static void tl_menu(int idx, int x, int y)
{
	static MenuItem m[8];
	int n = 0;
	tl_sel = idx;
	m[n++] = (MenuItem){ N_("找關聯事件（前後 10 分鐘）"), tl_m_suggest, { 0 } };
	m[n++] = (MenuItem){ ix_tl.v[idx].evidence ? N_("取消證據標記") : N_("標記為證據"), tl_m_evidence, { 0 } };
	if (ix_tl.v[idx].ip[0] && intr_valid_ipaddr(ix_tl.v[idx].ip) && ix_have_pk()) m[n++] = (MenuItem){ N_("在封包分析器中查看（會開啟，需你自己確認後才開始擷取）"), tl_m_packets, { 0 } };
	if (ix_tl.v[idx].ip[0] && intr_valid_ipaddr(ix_tl.v[idx].ip) && ix_have_ns() && dr_addr_scope(ix_tl.v[idx].ip) < 2) m[n++] = (MenuItem){ N_("在網路探索中查看這台設備"), tl_m_netscan, { 0 } };
	m[n++] = (MenuItem){ N_("複製說明"), tl_m_copy, { 0 } };
	m[n++] = (MenuItem){ N_("從時間線移除"), tl_m_remove, { 0 } };
	m[n++] = (MenuItem){ N_("縮放到全部事件"), tl_m_fit, { 0 } };
	U->mx = x + 4; U->my = y + 4;
	pm_ui_menu(U, m, n);
}

static void lg_timeline(cairo_t *cr, double cx, double cw, double x, double y, double w, int rc, int rx, int ry)
{
	(void)cx; (void)cw;
	ix_tl_load();
	if (!tl_inited) { tl_inited = 1; tl_fit(); }
	/* 敘述 */
	char nar[1400];
	tl_narrative(&ix_tl, nar, sizeof nar);
	double nh = ix_para(cr, 0, 0, w - 40, 13, 0, P.text, 20, nar, 0) + 30;
	card(cr, x, y, w, nh);
	txt(cr, x + 20, y + 18, 12, 1, P.dim, _("重建：何時開始、做了什麼"));
	ix_para(cr, x + 20, y + 28, w - 40, 13, 0, P.text, 20, nar, 1);
	y += nh + 12;
	/* 時間軸 */
	double ah = 218;
	card(cr, x, y, w, ah);
	double ax = x + 24, aw = w - 48, ay = y + 20, axis_y = y + ah - 50;
	if (tl_span < 30) tl_span = 30;
	/* 刻度 */
	{
		static const double steps[] = { 1, 5, 10, 30, 60, 300, 600, 1800, 3600, 7200, 21600, 43200, 86400, 172800, 604800 };
		double step = steps[LEN(steps) - 1];
		for (size_t i = 0; i < LEN(steps); i++) if (tl_span / steps[i] <= aw / 110.0) { step = steps[i]; break; }
		double first = floor(tl_t0 / step) * step;
		for (double t = first; t < tl_t0 + tl_span + step; t += step) {
			double px = ax + (t - tl_t0) / tl_span * aw;
			if (px < ax - 1 || px > ax + aw + 1) continue;
			dr_fillc(cr, P.line, 1); cairo_rectangle(cr, px, ay, 1, axis_y - ay); cairo_fill(cr);
			char tb[40];
			tl_tickfmt(step, (time_t)t, tb, sizeof tb);
			txtc(cr, px, axis_y + 14, 11, 0, P.dim, tb);
		}
		dr_fillc(cr, P.dim, 1); cairo_rectangle(cr, ax, axis_y, aw, 1.5); cairo_fill(cr);
	}
	/* 事件點：同一位置擠在一起時錯開成多條橫帶 */
	static double lane_end[8];
	for (int i = 0; i < 8; i++) lane_end[i] = -1e9;
	int hov_i = -1;
	cairo_save(cr);
	cairo_rectangle(cr, ax - 6, y, aw + 12, ah);
	cairo_clip(cr);
	for (int i = 0; i < ix_tl.n; i++) {
		const TEvent *e = &ix_tl.v[i];
		double px = ax + ((double)e->ts - tl_t0) / tl_span * aw;
		if (px < ax - 20 || px > ax + aw + 20) continue;
		int lane = 0;
		while (lane < 7 && px - lane_end[lane] < 16) lane++;
		lane_end[lane] = px;
		double py = axis_y - 24 - lane * 20;
		unsigned col = e->from_finding ? P.accent : ix_sev_col(e->sev);
		if (e->sev <= DR_SEV_INFO && !e->from_finding) col = P.dim;
		/* 到軸的細線 */
		dr_fillc(cr, col, 0.35); cairo_rectangle(cr, px - 0.5, py, 1, axis_y - py); cairo_fill(cr);
		double rr = e->evidence ? 7 : 5.5;
		if (i == tl_sel) { dr_fillc(cr, P.accent, 0.25); cairo_arc(cr, px, py, rr + 5, 0, 2 * M_PI); cairo_fill(cr); }
		dot(cr, px, py, rr, col);
		if (e->evidence) { cairo_set_line_width(cr, 2); dr_fillc(cr, P.text, 1); cairo_arc(cr, px, py, rr + 2, 0, 2 * M_PI); cairo_stroke(cr); }
		if (e->from_finding) { dr_fillc(cr, 0xffffff, 1); cairo_rectangle(cr, px - 2, py - 2, 4, 4); cairo_fill(cr); }
		if (hov(px - 9, py - 9, 18, 18)) hov_i = i;
		if (clk(px - 9, py - 9, 18, 18)) { tl_sel = i; pm_ui_redraw(U); }
		if (rc && rx >= px - 9 && rx < px + 9 && ry >= py - 9 && ry < py + 9) tl_menu(i, rx, ry);
	}
	cairo_restore(cr);
	/* 拖曳平移、滾輪縮放 */
	int in_axis = mx_ >= ax && mx_ <= ax + aw && my_ >= y && my_ <= y + ah && !modal_open;
	if (in_axis && wheel_) {
		double frac = (mx_ - ax) / aw, tm = tl_t0 + frac * tl_span;
		double f2 = wheel_ > 0 ? 1.3 : 1 / 1.3;
		tl_span *= f2;
		if (tl_span > 86400.0 * 400) tl_span = 86400.0 * 400;
		tl_t0 = tm - frac * tl_span;
		wheel_ = 0;
		pm_ui_redraw(U);
	}
	if (in_axis && U->down && hov_i < 0 && !tl_drag) { tl_drag = 1; tl_drag_x = mx_; tl_drag_t0 = tl_t0; }
	if (!U->down) tl_drag = 0;
	if (tl_drag) { tl_t0 = tl_drag_t0 - (mx_ - tl_drag_x) / aw * tl_span; pm_ui_redraw(U); }
	/* 提示 */
	tl_hover = hov_i;
	if (hov_i >= 0) {
		const TEvent *e = &ix_tl.v[hov_i];
		char ts[40], b[420];
		struct tm tm;
		time_t tt = e->ts;
		localtime_r(&tt, &tm);
		strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
		snprintf(b, sizeof b, "%s  %s", ts, e->text);
		pm_font(cr, 12, 0);
		double bw = pm_textw(cr, b) + 24;
		if (bw > aw) bw = aw;
		double bx = mx_ + 14;
		if (bx + bw > x + w - 10) bx = x + w - 10 - bw;
		box(cr, bx, my_ + 16, bw, 30, 8, P.dark ? 0x4a4a4e : 0x2b2b30, 0.96);
		txte(cr, bx + 12, my_ + 31, bw - 24, 12, 0, 0xffffff, b);
	}
	if (!ix_tl.n) txtc(cr, x + w / 2, y + ah / 2 - 10, 14, 0, P.dim, _("時間線是空的：在日誌上按右鍵「加入時間線」或「標記為證據」"));
	txt(cr, x + 20, y + ah - 12, 11, 0, P.dim, _("滾輪縮放、拖曳平移；點事件看詳細；右鍵有更多動作。顏色：紅＝高、橘＝中、藍＝低、灰＝資訊；粗框＝證據；白點＝來自入侵檢查"));
	y += ah + 12;
	/* 事件清單與動作 */
	double lh = 30;
	char hd[100];
	snprintf(hd, sizeof hd, _("事件（%d）"), ix_tl.n);
	txt(cr, x + 4, y + 12, 14, 1, P.text, hd);
	/* 按鈕列 */
	{
		double bx = x + w;
		const char *b1 = _("縮放到全部"), *b2 = _("建立證據包…"), *b3 = _("清空時間線");
		double w1 = btn_w(cr, b1), w2 = btn_w(cr, b2), w3 = btn_w(cr, b3);
		if (button(cr, bx - w3, y - 4, w3, 30, b3, B_NORMAL)) { ix_tl.n = 0; tl_sel = -1; tl_nsug = 0; tl_save(&ix_tl); pm_ui_redraw(U); }
		bx -= w3 + 8;
		if (button(cr, bx - w2, y - 4, w2, 30, b2, B_PRIMARY)) { tab = T_RESP; U->scroll = 0; pm_ui_redraw(U); }
		bx -= w2 + 8;
		if (button(cr, bx - w1, y - 4, w1, 30, b1, B_NORMAL)) { tl_fit(); pm_ui_redraw(U); }
	}
	y += 34;
	double listy = y;
	double avail = H_ - y - 10;
	/* 選取的事件：動作區 */
	if (tl_sel >= 0 && tl_sel < ix_tl.n) {
		TEvent *e = &ix_tl.v[tl_sel];
		double dh = 88;
		card(cr, x, y, w, dh);
		char ts[40];
		struct tm tm;
		time_t tt = e->ts;
		localtime_r(&tt, &tm);
		strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
		txt(cr, x + 18, y + 20, 13, 1, P.text, ts);
		ix_tag(cr, x + 24 + (pm_font(cr, 13, 1), pm_textw(cr, ts)), y + 20, dr_sev_name(e->sev), ix_sev_col(e->sev), e->sev >= DR_SEV_HIGH);
		txte(cr, x + 18, y + 44, w - 40, 12.5, 0, P.text, e->text);
		double bx = x + 18;
		const char *s1 = _("找關聯事件"), *s2 = e->evidence ? _("取消證據標記") : _("標記為證據"), *s3 = _("移除");
		double w1 = btn_w(cr, s1), w2 = btn_w(cr, s2), w3 = btn_w(cr, s3);
		if (button(cr, bx, y + 52, w1, 28, s1, B_PRIMARY)) { tl_suggest_for(tl_sel); pm_ui_redraw(U); }
		if (button(cr, bx + w1 + 8, y + 52, w2, 28, s2, B_NORMAL)) { e->evidence = !e->evidence; tl_save(&ix_tl); pm_ui_redraw(U); }
		if (button(cr, bx + w1 + w2 + 16, y + 52, w3, 28, s3, B_NORMAL)) { tl_remove(&ix_tl, tl_sel); tl_sel = -1; tl_nsug = 0; tl_save(&ix_tl); pm_ui_redraw(U); }
		int chn = 0;
		if (ix_tfield(cr, x + w - 330, y + 50, 312, 30, tl_note, sizeof tl_note, _("備註（按 Enter 儲存）"), 21, &chn, 0)) { snprintf(e->note, sizeof e->note, "%s", tl_note); tl_save(&ix_tl); tl_note[0] = 0; }
		y += dh + 10;
	}
	/* 建議的關聯事件 */
	if (tl_nsug) {
		double sh = 34 + (tl_nsug > 6 ? 6 : tl_nsug) * 26 + 10;
		card(cr, x, y, w, sh);
		char b[400];
		snprintf(b, sizeof b, _("建議的關聯事件（%d）：同一使用者、同一來源 IP、同一行程，或前後 10 分鐘內的安全事件"), tl_nsug);
		txt(cr, x + 18, y + 20, 13, 1, P.text, b);
		const char *all = _("全部加入");
		double aw = btn_w(cr, all);
		if (button(cr, x + w - 18 - aw, y + 8, aw, 26, all, B_PRIMARY)) { for (int i = 0; i < tl_nsug; i++) tl_add(&ix_tl, &tl_sug[i]); tl_save(&ix_tl); tl_nsug = 0; pm_ui_redraw(U); return; }
		for (int i = 0; i < tl_nsug && i < 6; i++) {
			double ry0 = y + 34 + i * 26;
			char ts[40];
			struct tm tm;
			time_t tt = tl_sug[i].ts;
			localtime_r(&tt, &tm);
			strftime(ts, sizeof ts, "%H:%M:%S", &tm);
			dot(cr, x + 26, ry0 + 13, 4.5, ix_sev_col(tl_sug[i].sev));
			txt(cr, x + 38, ry0 + 13, 12, 0, P.dim, ts);
			char sc[24];
			snprintf(sc, sizeof sc, _("關聯 %d"), tl_sug_score[i]);
			txt(cr, x + 100, ry0 + 13, 11.5, 0, P.accent, sc);
			txte(cr, x + 160, ry0 + 13, w - 160 - 80, 12, 0, P.text, tl_sug[i].text);
			const char *ad = _("加入");
			double adw = btn_w(cr, ad) - 8;
			if (button(cr, x + w - 18 - adw, ry0 + 1, adw, 24, ad, B_GHOST)) { tl_add(&ix_tl, &tl_sug[i]); tl_save(&ix_tl); memmove(&tl_sug[i], &tl_sug[i + 1], (size_t)(tl_nsug - i - 1) * sizeof tl_sug[0]); memmove(&tl_sug_score[i], &tl_sug_score[i + 1], (size_t)(tl_nsug - i - 1) * sizeof(int)); tl_nsug--; pm_ui_redraw(U); return; }
		}
		y += sh + 10;
	}
	/* 清單 */
	avail = H_ - y - 10;
	if (avail > 60 && ix_tl.n) {
		long vis = (long)(avail / lh);
		long total = ix_tl.n;
		if (wheel_ && !in_axis) { tl_scroll += wheel_ * 2; wheel_ = 0; }
		if (tl_scroll > total - vis) tl_scroll = (int)(total - vis);
		if (tl_scroll < 0) tl_scroll = 0;
		card(cr, x, y, w, avail > total * lh + 10 ? total * lh + 10 : avail);
		for (long i = 0; i < vis && tl_scroll + i < total; i++) {
			int k = (int)(tl_scroll + i);
			const TEvent *e = &ix_tl.v[k];
			double ry0 = y + 5 + i * lh;
			if (k == tl_sel) box(cr, x + 4, ry0, w - 8, lh - 2, 6, P.accent, 0.2);
			else if (hov(x + 4, ry0, w - 8, lh - 2)) box(cr, x + 4, ry0, w - 8, lh - 2, 6, P.hover, 1);
			char ts[40];
			struct tm tm;
			time_t tt = e->ts;
			localtime_r(&tt, &tm);
			strftime(ts, sizeof ts, "%m-%d %H:%M:%S", &tm);
			dot(cr, x + 20, ry0 + lh / 2 - 1, 5, e->from_finding ? P.accent : ix_sev_col(e->sev));
			txt(cr, x + 34, ry0 + lh / 2 - 1, 12, 0, P.dim, ts);
			double tx = x + 150;
			if (e->evidence) { double tw2 = ix_tag(cr, tx, ry0 + lh / 2 - 1, _("證據"), P.accent, 1); tx += tw2 + 6; }
			txte(cr, tx, ry0 + lh / 2 - 1, x + w - tx - 20, 12.5, 0, P.text, e->text);
			if (clk(x + 4, ry0, w - 8, lh - 2)) { tl_sel = k; tl_nsug = 0; pm_ui_redraw(U); }
			if (rc && rx >= x && rx < x + w && ry >= ry0 && ry < ry0 + lh) tl_menu(k, rx, ry);
		}
	}
	(void)listy;
}

/* ---------------------------------------------------------------- 日誌分頁 */

static void page_logs(cairo_t *cr, double cx, double cw, int rc, int rx, int ry)
{
	double pad = 24, x = cx + pad, w = cw - pad * 2, y = 22;
	txt(cr, x, y + 14, 24, 1, P.text, _("日誌"));
	{
		static const char *sl[2];
		sl[0] = _("日誌檢視器"); sl[1] = _("事件時間線");
		int s = lg_sub;
		pm_font(cr, 24, 1);
		double tw0 = pm_textw(cr, _("日誌"));
		if (segment(cr, x + tw0 + 24, y, 32, sl, 2, &s, 0)) { lg_sub = s; pm_ui_redraw(U); }
		if (lg_sub == 0) {
			const char *b1 = _("匯出…"), *b2 = lgj.running ? _("取消讀取") : _("重新載入");
			double w1 = btn_w(cr, b1), w2 = btn_w(cr, b2) + 6;
			long jl = 0;
			if (lg_v && !lgj.running && intr_view_partial(lg_v, &jl) && lg_jlimit < 2000000) {
				const char *b4 = _("載入較早的日誌");
				double w4 = btn_w(cr, b4);
				if (button(cr, x + w - w2 - 8 - w1 - 8 - w4, y, w4, 32, b4, B_PRIMARY)) { lg_jlimit = lg_jlimit * 4 > 2000000 ? 2000000 : lg_jlimit * 4; lg_start(); pm_ui_redraw(U); }
			}
			if (button(cr, x + w - w2, y, w2, 32, b2, B_NORMAL)) { if (lgj.running) lgj.cancel = 1; else lg_start(); pm_ui_redraw(U); }
			if (button(cr, x + w - w2 - 8 - w1, y, w1, 32, b1, B_NORMAL) && lg_v) { lg_export(); pm_ui_redraw(U); }
		}
	}
	y += 46;
	/* 從入侵檢查跳來：以那個發現的時間與關鍵字查看 */
	if (lg_goto_pending) {
		lg_goto_pending = 0;
		lg_sub = 0;
		lg_range = 3;
		struct tm tm;
		time_t a = lg_goto_time - 3600, b = lg_goto_time + 3600;
		localtime_r(&a, &tm); strftime(lg_from, sizeof lg_from, "%Y-%m-%d %H:%M", &tm);
		localtime_r(&b, &tm); strftime(lg_until, sizeof lg_until, "%Y-%m-%d %H:%M", &tm);
		snprintf(lg_text, sizeof lg_text, "%s", lg_goto_text);
		lg_started = 1;
		lg_start();
	}
	/* 第一次進入才開始讀（先把這一幀畫完） */
	if (!lg_started && !lgj.running && frames > 2) { lg_started = 1; lg_start(); }
	if (lg_sub == 1) { lg_timeline(cr, cx, cw, x, y, w, rc, rx, ry); return; }
	lg_toolbar(cr, x, &y, w);
	/* 需要管理員權限的來源 */
	if (lg_need_admin && !lgj.running) {
		card(cr, x, y, w, 46);
		char b[200];
		snprintf(b, sizeof b, _("有 %d 個日誌來源需要管理員權限才讀得到（例如 /var/log/auth.log、btmp、系統 journal）。"), lg_need_admin);
		txte(cr, x + 18, y + 23, w - 280, 12.5, 0, P.dim, b);
		const char *ab = _("以管理員權限讀取");
		double abw = btn_w(cr, ab);
		if (button(cr, x + w - 18 - abw, y + 8, abw, 30, ab, B_NORMAL)) {
			const char *rt = getenv("XDG_RUNTIME_DIR");
			snprintf(lg_admin_dir, sizeof lg_admin_dir, "%s/pomelo-doctor-logs-%d", rt && *rt ? rt : (dr_dir() ? dr_dir() : "/var/tmp"), (int)getpid());
			toast("%s", _("正在以管理員權限讀取（只讀日誌行）…"));
			intr_logs_fetch_admin(lg_admin_dir, (int)(now_ - lgj.f.from) + 3600 > 3600 ? (int)(now_ - lgj.f.from) + 3600 : 7 * 86400, NULL);
			lg_start();
			pm_ui_redraw(U);
		}
		y += 56;
	}
	page_logs_list(cr, cx, cw, x, y, w, rc, rx, ry);
}
