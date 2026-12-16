/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-intr.h — 「入侵檢查」分頁（以及總覽的入侵檢查卡片、設定頁的入侵檢查區段、共用小元件）
 *
 * 由 gui.c 在 gui-sec.h 之後 #include（補丁 04-gui-pages.patch）；用 gui.c 的 static 工具（box／card／txt／para／button／segment…）。
 * 版面原則：先給結論與嚴重度，再展開細節；每個發現是「標題 → 為什麼重要 → 證據 → 建議做法 → 按鈕」；
 * 措辭只說「發現跡象」或「沒有發現已知跡象」，永遠附「本機檢查無法排除高明的入侵」。 */
#include "intr.h"
#include <pomelo-wl.h>
#include <glob.h>

/* ---------------------------------------------------------------- 共用小元件 */

static void ix_copy(const char *text)
{
	if (U && U->wl) { pmwl_clip_set(text); toast("%s", _("已複製")); return; }
	static const char *const tools[][3] = { { "xclip", "-selection", "clipboard" }, { "xsel", "-b", "-i" }, { "wl-copy", NULL, NULL } };
	for (size_t i = 0; i < LEN(tools); i++) {
		if (!dr_have(tools[i][0])) continue;
		int fd[2];
		if (pipe(fd)) return;
		pid_t p = fork();
		if (p == 0) {
			if (dpy) close(ConnectionNumber(dpy));
			dup2(fd[0], 0); close(fd[0]); close(fd[1]);
			int nul = open("/dev/null", O_RDWR);
			if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
			execlp(tools[i][0], tools[i][0], tools[i][1], tools[i][2], (char *)NULL);
			_exit(127);
		}
		close(fd[0]);
		if (write(fd[1], text, strlen(text)) < 0) {}
		close(fd[1]);
		if (p > 0) waitpid(p, NULL, WNOHANG);
		toast("%s", _("已複製"));
		return;
	}
	toast("%s", _("沒有可用的剪貼簿（需要 xclip 或在原生 Wayland 下使用）"));
}

/* 自動換行的段落（可粗體）；draw＝0 只量高度 */
static double ix_para(cairo_t *cr, double x, double y, double w, double size, int bold, unsigned col, double lh, const char *s, int draw)
{
	pm_font(cr, size, bold);
	double yy = y;
	const char *p = s;
	while (*p) {
		size_t ll = strcspn(p, "\n"), done = 0;
		if (ll == 0) { yy += lh; p++; continue; }
		while (done < ll) {
			size_t k = pm_text_fit(cr, p + done, ll - done, w);
			if (k == 0) k = ll - done;
			if (draw) {
				char b[400];
				snprintf(b, sizeof b, "%.*s", (int)(k < sizeof b - 1 ? k : sizeof b - 1), p + done);
				dr_fillc(cr, col, 1);
				pm_font(cr, size, bold);
				pm_text(cr, x, yy + lh / 2, b);
			}
			yy += lh;
			done += k;
			while (done < ll && p[done] == ' ') done++;
		}
		p += ll;
		if (*p) p++;
	}
	return yy - y;
}

/* 單行文字輸入框（支援 UTF-8 打字、Backspace、Enter、Esc）；回傳 1＝按了 Enter。changed 非 NULL 時，內容有改會設成 1 */
static int ix_focus;
static int ix_tfield(cairo_t *cr, double x, double y, double w, double h, char *buf, size_t n, const char *hint, int id, int *changed, int secret)
{
	int foc = ix_focus == id;
	box(cr, x - 1, y - 1, w + 2, h + 2, 9, foc ? P.accent : P.line, 1);
	box(cr, x, y, w, h, 8, P.card, 1);
	if (clk(x, y, w, h)) { ix_focus = id; pm_ui_redraw(U); }
	else if (U->clicked && !U->claimed && ix_focus == id) { ix_focus = 0; pm_ui_redraw(U); }
	int enter = 0;
	if (foc && U->key) {
		size_t l = strlen(buf);
		if (U->key == XK_BackSpace) {
			if (l) { do l--; while (l && ((unsigned char)buf[l] & 0xc0) == 0x80); buf[l] = 0; if (changed) *changed = 1; }
		} else if (U->key == XK_Return || U->key == XK_KP_Enter) enter = 1;
		else if (U->key == XK_Escape) { if (buf[0]) { buf[0] = 0; if (changed) *changed = 1; enter = 1; } else ix_focus = 0; }
		else if (U->keylen > 0 && (unsigned char)U->keybuf[0] >= 0x20 && !(U->keystate & ControlMask) && l + (size_t)U->keylen + 1 < n) {
			memcpy(buf + l, U->keybuf, (size_t)U->keylen);
			buf[l + (size_t)U->keylen] = 0;
			if (changed) *changed = 1;
		}
		pm_ui_redraw(U);
	}
	char shown[400];
	if (secret) { size_t k = 0; for (const char *q = buf; *q && k < sizeof shown - 4; q++) if (((unsigned char)*q & 0xc0) != 0x80) { shown[k++] = '*'; } shown[k] = 0; }
	else snprintf(shown, sizeof shown, "%s", buf);
	txte(cr, x + 10, y + h / 2, w - 20, 13, 0, shown[0] ? P.text : P.dim, shown[0] ? shown : hint);
	if (foc) {
		pm_font(cr, 13, 0);
		double cw_ = shown[0] ? pm_textw(cr, shown) : 0;
		if (cw_ > w - 22) cw_ = w - 22;
		dr_fillc(cr, P.accent, 1);
		cairo_rectangle(cr, x + 10 + cw_ + 1, y + 7, 1.5, h - 14);
		cairo_fill(cr);
	}
	return enter;
}

/* 一行粗體文字：太長就縮小字體（最小 minsz），再不行就截斷 */
static void ix_fit_txt(cairo_t *cr, double x, double yc, double avail, double size, double minsz, unsigned col, const char *s)
{
	pm_font(cr, size, 1);
	while (size > minsz && pm_textw(cr, s) > avail) { size -= 0.5; pm_font(cr, size, 1); }
	txte(cr, x, yc, avail, size, 1, col, s);
}

/* 小圓角標籤 */
static double ix_tag(cairo_t *cr, double x, double yc, const char *s, unsigned col, int solid)
{
	pm_font(cr, 11.5, 1);
	double w = pm_textw(cr, s) + 16;
	box(cr, x, yc - 11, w, 22, 11, col, solid ? 1 : 0.16);
	txtc(cr, x + w / 2, yc, 11.5, 1, solid ? 0xffffff : col, s);
	return w;
}

/* 帶去封包分析器／網路探索（crosstool.c）。PATH 有才顯示；只開啟並帶入條件，擷取要使用者在封包分析器裡自己確認才開始 */
static int ix_pk = -1, ix_ns = -1;
static int ix_have_pk(void) { if (ix_pk < 0) ix_pk = intr_have_packets(); return ix_pk; }
static int ix_have_ns(void) { if (ix_ns < 0) ix_ns = intr_have_netscan(); return ix_ns; }
static void ix_open_packets(const char *ip, time_t when, const char *note)
{
	int r = intr_packets_open(ip, when, note);
	if (r == 0) toast("%s", _("已開啟封包分析器：需要你在那個視窗裡自己確認（同意使用須知）後才會開始擷取"));
	else if (r == -1) toast("%s", _("來源位址的格式不合法，沒有開啟"));
	else toast("%s", _("沒有安裝封包分析器（pomelo-packets）"));
}
static void ix_open_netscan(const char *ip)
{
	int r = intr_netscan_open(ip);
	if (r == 0) toast("%s", _("已在網路探索中顯示這台設備"));
	else if (r == -1) toast("%s", _("位址的格式不合法，沒有開啟"));
	else toast("%s", _("沒有安裝網路探索（pomelo-netscan）"));
}
static const char *ix_xtool_hint(void) { return _("「在封包分析器中查看」只會開啟封包分析器並帶入條件，需要你自己確認（同意使用須知）後才開始擷取。"); }

static unsigned ix_sev_col(int sev) { return sev >= DR_SEV_HIGH ? P.bad : sev == DR_SEV_MED ? P.warn : sev == DR_SEV_LOW ? P.accent : P.dim; }
static unsigned ix_verdict_col(int v) { return v == IV_STRONG ? P.bad : v == IV_SUSPECT ? P.warn : P.good; }

/* 開關上方的圖示（側邊欄用）：T_INTR 盾牌加放大鏡、T_LOGS 文件、T_RESP 救生圈 */
static void ix_glyph(cairo_t *cr, int which)
{
	/* 呼叫時已經 translate／scale 好（座標 -10～10），線寬 1.9 */
	enum { K_INTR = 0, K_LOGS = 1, K_RESP = 2 };
	int k = which == T_INTR ? K_INTR : which == T_LOGS ? K_LOGS : K_RESP;
	if (k == K_INTR) {
		cairo_move_to(cr, 0, -9); cairo_line_to(cr, 8, -6); cairo_curve_to(cr, 8, 3, 5, 7, 0, 10); cairo_curve_to(cr, -5, 7, -8, 3, -8, -6); cairo_close_path(cr);
		cairo_stroke(cr);
		cairo_new_sub_path(cr); cairo_arc(cr, -1, -1, 3.2, 0, 2 * M_PI); cairo_stroke(cr);
		cairo_move_to(cr, 1.4, 1.4); cairo_line_to(cr, 4.5, 4.5); cairo_stroke(cr);
	} else if (k == K_LOGS) {
		cairo_rectangle(cr, -7, -9, 14, 18); cairo_stroke(cr);
		for (int i = 0; i < 4; i++) { cairo_move_to(cr, -4, -5 + i * 3.4); cairo_line_to(cr, i == 3 ? 0 : 4, -5 + i * 3.4); cairo_stroke(cr); }
	} else {
		cairo_new_sub_path(cr); cairo_arc(cr, 0, 0, 8, 0, 2 * M_PI); cairo_stroke(cr);
		cairo_new_sub_path(cr); cairo_arc(cr, 0, 0, 3.2, 0, 2 * M_PI); cairo_stroke(cr);
		for (int i = 0; i < 4; i++) { double a = i * M_PI / 2 + M_PI / 4; cairo_move_to(cr, 3.2 * cos(a), 3.2 * sin(a)); cairo_line_to(cr, 8 * cos(a), 8 * sin(a)); cairo_stroke(cr); }
	}
}

/* ---------------------------------------------------------------- 入侵檢查：背景工作 */

typedef struct {
	pthread_t th;
	volatile int running, done, cancel, progress, stage;
	int admin, deep, light;
	IResult r;
	time_t started;
} IxJob;
static IxJob ixj;
static IResult ixr;               /* 目前顯示的結果 */
static int ix_have, ix_tried_last;
static int ix_cat = -1;           /* 篩選：-1 全部、0～5 各類 */
static int ix_scroll, ix_content_h;
static unsigned char ix_exp[256], ix_info_open, ix_acked_open;
static IHist *ix_hist; static int ix_nhist;
static char ix_msg[200];
static int ix_sel = -1;           /* 右鍵選到的發現（索引） */

static void *ix_main(void *a)
{
	(void)a;
	IOpts o;
	intr_opts_default(&o);
	o.deep = ixj.deep; o.light = ixj.light; o.web = ixj.deep;
	o.cancel = &ixj.cancel; o.progress = &ixj.progress; o.stage = &ixj.stage;
	intr_scan(&ixj.r, &o);
	if (ixj.admin && !ixj.cancel) intr_admin_run_scan(&ixj.r, &o);
	if (!ixj.cancel) { intr_save_last(&ixj.r); intr_hist_add(&ixj.r, 0); }
	__atomic_store_n(&ixj.done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void ix_start(int deep, int admin, int light)
{
	if (ixj.running) return;
	memset(&ixj, 0, sizeof ixj);
	ixj.running = 1; ixj.deep = deep; ixj.admin = admin; ixj.light = light; ixj.started = time(NULL); ixj.stage = -1;
	if (pthread_create(&ixj.th, NULL, ix_main, NULL)) { ixj.running = 0; toast("%s", _("無法開始檢查")); }
}

static void ix_hist_reload(void)
{
	free(ix_hist);
	ix_nhist = intr_hist_load(&ix_hist, now_ - 180 * DR_DAY);
}

static void ix_load_last(void)
{
	if (ix_tried_last) return;
	ix_tried_last = 1;
	if (intr_load_last(&ixr) == 0) ix_have = 1;
	ix_hist_reload();
}

static int ix_busy(void) { return ixj.running; }
static int ix_tick(void)
{
	if (ixj.running && __atomic_load_n(&ixj.done, __ATOMIC_ACQUIRE)) {
		pthread_join(ixj.th, NULL);
		ixj.running = 0;
		if (!ixj.cancel) {
			intr_result_free(&ixr);
			ixr = ixj.r;
			memset(&ixj.r, 0, sizeof ixj.r);
			ix_have = 1;
			memset(ix_exp, 0, sizeof ix_exp);
			ix_hist_reload();
			toast("%s", ixr.headline);
		} else { intr_result_free(&ixj.r); toast("%s", _("已取消檢查")); }
		return 1;
	}
	return ixj.running;
}

/* 診斷頁「處理器吃重」的提示按鈕：切到入侵檢查頁並做一次輕量檢查（挖礦偵測就在那裡面） */
static void ix_hint_miner(void)
{
	tab = T_INTR; U->scroll = 0; ix_scroll = 0;
	if (!ixj.running) ix_start(0, 0, 0);
	pm_ui_redraw(U);
}

/* ---------------------------------------------------------------- 動作：標為正常、加入時間線、到日誌查看 */

static Timeline ix_tl;                 /* 事件時間線（日誌頁的時間線子頁也用這份） */
static int ix_tl_loaded;
static void ix_tl_load(void) { if (!ix_tl_loaded) { ix_tl_loaded = 1; tl_load(&ix_tl); } }

static void ix_ack(IFind *f)
{
	if (intr_ack_add(f->key, f->title) == 0) { f->acked = 1; intr_summarize(&ixr); intr_save_last(&ixr); toast(_("已標為正常並記住：%s"), f->subject[0] ? f->subject : f->id); }
	else toast("%s", _("無法儲存標記"));
}
static void ix_unack(IFind *f)
{
	intr_ack_remove(f->key);
	f->acked = 0;
	intr_summarize(&ixr);
	intr_save_last(&ixr);
	toast("%s", _("已取消標記"));
}
static void ix_to_timeline(const IFind *f)
{
	ix_tl_load();
	TEvent e;
	tl_from_finding(f, &e);
	snprintf(e.note, sizeof e.note, "%.150s", f->id);
	tl_add(&ix_tl, &e);
	tl_save(&ix_tl);
	toast("%s", _("已加入事件時間線"));
}

static int lg_goto_pending;            /* 要切到日誌頁，並以這個時間與關鍵字查看 */
static time_t lg_goto_time;
static char lg_goto_text[120];
static void ix_open_logs(const IFind *f)
{
	lg_goto_pending = 1;
	lg_goto_time = f->when ? f->when : now_;
	snprintf(lg_goto_text, sizeof lg_goto_text, "%s", f->ip[0] ? f->ip : f->user[0] && strncmp(f->user, "uid", 3) ? f->user : "");
	tab = T_LOGS;
	U->scroll = 0;
	pm_ui_redraw(U);
}

/* ---------------------------------------------------------------- 右鍵選單 */

static void ix_m_copy_title(const Arg *a) { (void)a; if (ix_sel >= 0 && ix_sel < ixr.f.n) ix_copy(ixr.f.v[ix_sel].title); }
static void ix_m_copy_ev(const Arg *a) { (void)a; if (ix_sel >= 0 && ix_sel < ixr.f.n) ix_copy(ixr.f.v[ix_sel].evidence); }
static void ix_m_copy_all(const Arg *a)
{
	(void)a;
	if (ix_sel < 0 || ix_sel >= ixr.f.n) return;
	const IFind *f = &ixr.f.v[ix_sel];
	char b[2000];
	snprintf(b, sizeof b, "[%s] %s\n%s\n%s\n%s", dr_sev_name(f->sev), f->title, f->why, f->evidence, f->advice);
	ix_copy(b);
}
static void ix_m_ack(const Arg *a) { (void)a; if (ix_sel >= 0 && ix_sel < ixr.f.n) { if (ixr.f.v[ix_sel].acked) ix_unack(&ixr.f.v[ix_sel]); else ix_ack(&ixr.f.v[ix_sel]); } }
static void ix_m_tl(const Arg *a) { (void)a; if (ix_sel >= 0 && ix_sel < ixr.f.n) ix_to_timeline(&ixr.f.v[ix_sel]); }
static void ix_m_logs(const Arg *a) { (void)a; if (ix_sel >= 0 && ix_sel < ixr.f.n) ix_open_logs(&ixr.f.v[ix_sel]); }
static void ix_m_files(const Arg *a)
{
	(void)a;
	if (ix_sel < 0 || ix_sel >= ixr.f.n) return;
	const char *s = ixr.f.v[ix_sel].subject;
	char path[600];
	if (s[0] != '/') { toast("%s", _("這一項沒有對應的檔案")); return; }
	snprintf(path, sizeof path, "%s", s);
	char *sl = strrchr(path, '/');
	if (sl && sl != path) *sl = 0; else snprintf(path, sizeof path, "/");
	snprintf(ix_msg, sizeof ix_msg, "pomelo-files '%s'", path);
	pm_spawn(ix_msg);
}
static void ix_m_packets(const Arg *a) { (void)a; if (ix_sel >= 0 && ix_sel < ixr.f.n) { const IFind *f = &ixr.f.v[ix_sel]; ix_open_packets(f->ip, f->when ? f->when : now_, f->title); } }
static void ix_m_netscan(const Arg *a) { (void)a; if (ix_sel >= 0 && ix_sel < ixr.f.n) ix_open_netscan(ixr.f.v[ix_sel].ip); }
static void ix_m_diag(const Arg *a) { (void)a; tab = T_DIAG; pm_ui_redraw(U); }

static void ix_menu(int idx, int x, int y)
{
	static MenuItem m[12];
	int n = 0;
	ix_sel = idx;
	const IFind *f = &ixr.f.v[idx];
	m[n++] = (MenuItem){ N_("複製標題"), ix_m_copy_title, { 0 } };
	m[n++] = (MenuItem){ N_("複製證據"), ix_m_copy_ev, { 0 } };
	m[n++] = (MenuItem){ N_("複製整項說明"), ix_m_copy_all, { 0 } };
	m[n++] = (MenuItem){ NULL, NULL, { 0 } };
	m[n++] = (MenuItem){ f->acked ? N_("取消「標為正常」") : N_("標為正常並記住"), ix_m_ack, { 0 } };
	m[n++] = (MenuItem){ N_("加入事件時間線"), ix_m_tl, { 0 } };
	m[n++] = (MenuItem){ N_("在日誌檢視器查看相關時間"), ix_m_logs, { 0 } };
	if (f->subject[0] == '/') m[n++] = (MenuItem){ N_("在檔案管理員顯示所在資料夾"), ix_m_files, { 0 } };
	if (f->ip[0] && intr_valid_ipaddr(f->ip) && ix_have_pk()) m[n++] = (MenuItem){ N_("在封包分析器中查看（會開啟，需你自己確認後才開始擷取）"), ix_m_packets, { 0 } };
	if (f->ip[0] && intr_valid_ipaddr(f->ip) && ix_have_ns() && dr_addr_scope(f->ip) < 2) m[n++] = (MenuItem){ N_("在網路探索中查看這台設備"), ix_m_netscan, { 0 } };
	if (!strncmp(f->id, "intr.proc.cpu", 13)) m[n++] = (MenuItem){ N_("到「診斷」頁看它造成的影響"), ix_m_diag, { 0 } };
	U->mx = x + 4; U->my = y + 4;
	pm_ui_menu(U, m, n);
}

/* ---------------------------------------------------------------- 發現卡片 */

static const char *ix_sev_label(int sev) { return sev == DR_SEV_CRIT ? _("嚴重") : sev == DR_SEV_HIGH ? _("高") : sev == DR_SEV_MED ? _("中") : sev == DR_SEV_LOW ? _("低") : _("資訊"); }

/* 畫（或量）一張發現卡片；回傳高度。rc＝這個畫面有右鍵 */
static double ix_card(cairo_t *cr, double x, double y, double w, int idx, int draw, int rc, int rx, int ry)
{
	IFind *f = &ixr.f.v[idx];
	int open = idx < 256 && (ix_exp[idx] == 2 || (ix_exp[idx] == 0 && f->sev >= DR_SEV_HIGH && !f->acked));
	double pad = 20, tw = w - pad * 2 - 40;
	double h = 16 + 22 + 6;
	double th = ix_para(cr, 0, 0, tw, 15, 1, P.text, 22, f->title, 0);
	h += th + 4;
	double lh = 20;
	double whyh = 0, evh = 0, advh = 0, fph = 0;
	if (open) {
		whyh = ix_para(cr, 0, 0, w - pad * 2, 13, 0, P.dim, lh, f->why, 0);
		if (f->evidence[0]) evh = ix_para(cr, 0, 0, w - pad * 2 - 16, 12.5, 0, P.text, 19, f->evidence, 0) + 10;
		advh = f->advice[0] ? ix_para(cr, 0, 0, w - pad * 2, 13, 0, P.text, lh, f->advice, 0) + 22 : 0;
		fph = f->fp[0] ? ix_para(cr, 0, 0, w - pad * 2, 12, 0, P.dim, 18, f->fp, 0) + 4 : 0;
		int xt = f->ip[0] && intr_valid_ipaddr(f->ip) && (ix_have_pk() || ix_have_ns());
		h += 8 + 18 + whyh + (evh ? evh + 22 : 0) + advh + fph + 56 + (xt ? 56 : 0);
	} else {
		h += 34;
	}
	if (!draw) return h;
	card(cr, x, y, w, h);
	unsigned col = f->acked ? P.dim : ix_sev_col(f->sev);
	box(cr, x, y + 10, 4, h - 20, 2, col, 1);
	/* 第一列：嚴重度標籤、類別、可信度、展開箭頭 */
	double yy = y + 16;
	double tx = x + pad;
	tx += ix_tag(cr, tx, yy + 11, f->acked ? _("已標為正常") : ix_sev_label(f->sev), col, f->sev >= DR_SEV_HIGH && !f->acked) + 8;
	txt(cr, tx, yy + 11, 12, 0, P.dim, intr_cat_name(f->cat));
	char cb[64];
	snprintf(cb, sizeof cb, _("可信度 %d%%"), f->conf);
	txtr(cr, x + w - pad - 24, yy + 11, 12, 0, P.dim, cb);
	/* 展開箭頭 */
	{
		double ax = x + w - pad - 8, ay = yy + 11;
		cairo_set_line_width(cr, 1.8);
		dr_fillc(cr, P.dim, 1);
		if (open) { cairo_move_to(cr, ax - 5, ay + 2); cairo_line_to(cr, ax, ay - 3); cairo_line_to(cr, ax + 5, ay + 2); }
		else { cairo_move_to(cr, ax - 5, ay - 3); cairo_line_to(cr, ax, ay + 2); cairo_line_to(cr, ax + 5, ay - 3); }
		cairo_stroke(cr);
	}
	yy += 22 + 6;
	ix_para(cr, x + pad, yy, tw, 15, 1, f->acked ? P.dim : P.text, 22, f->title, 1);
	yy += th + 4;
	if (!open) {
		char one[300];
		snprintf(one, sizeof one, "%.*s", (int)strcspn(f->why, "\n"), f->why);
		txte(cr, x + pad, yy + 10, w - pad * 2, 12.5, 0, P.dim, one);
	} else {
		yy += 8;
		txt(cr, x + pad, yy + 9, 11.5, 1, P.dim, _("為什麼重要"));
		yy += 18;
		yy += ix_para(cr, x + pad, yy, w - pad * 2, 13, 0, P.dim, lh, f->why, 1);
		if (f->evidence[0]) {
			yy += 8;
			txt(cr, x + pad, yy + 9, 11.5, 1, P.dim, _("證據"));
			yy += 18;
			box(cr, x + pad, yy, w - pad * 2, evh, 8, P.dark ? 0x2a2a2d : 0xf2f2f6, 1);
			ix_para(cr, x + pad + 10, yy + 5, w - pad * 2 - 20, 12.5, 0, P.text, 19, f->evidence, 1);
			yy += evh + 4;
		}
		if (f->advice[0]) {
			yy += 6;
			txt(cr, x + pad, yy + 9, 11.5, 1, P.accent, _("建議做法"));
			yy += 18;
			yy += ix_para(cr, x + pad, yy, w - pad * 2, 13, 0, P.text, lh, f->advice, 1);
		}
		if (f->fp[0]) {
			yy += 4;
			char fb[400];
			snprintf(fb, sizeof fb, "%s：%s", _("可能的誤報"), f->fp);
			yy += ix_para(cr, x + pad, yy, w - pad * 2, 12, 0, P.dim, 18, fb, 1);
		}
		/* 按鈕列 */
		yy += 12;
		double bx = x + pad;
		const char *l1 = f->acked ? _("取消標為正常") : _("標為正常"), *l2 = _("加入時間線"), *l3 = _("在日誌中查看");
		double b1 = btn_w(cr, l1), b2 = btn_w(cr, l2), b3 = btn_w(cr, l3);
		if (button(cr, bx, yy, b1, 32, l1, f->acked ? B_NORMAL : B_NORMAL)) { if (f->acked) ix_unack(f); else ix_ack(f); pm_ui_redraw(U); }
		if (button(cr, bx + b1 + 8, yy, b2, 32, l2, B_NORMAL)) { ix_to_timeline(f); pm_ui_redraw(U); }
		if (button(cr, bx + b1 + b2 + 16, yy, b3, 32, l3, B_NORMAL)) { ix_open_logs(f); }
		if (f->ip[0] && intr_valid_ipaddr(f->ip) && (ix_have_pk() || ix_have_ns())) {
			yy += 40;
			double xx = x + pad;
			if (ix_have_pk()) {
				const char *lp = _("在封包分析器中查看");
				double bp = btn_w(cr, lp);
				if (button(cr, xx, yy, bp, 32, lp, B_NORMAL)) { ix_open_packets(f->ip, f->when ? f->when : now_, f->pid && f->user[0] ? f->title : f->title); pm_ui_redraw(U); }
				xx += bp + 8;
			}
			if (ix_have_ns() && dr_addr_scope(f->ip) < 2) {
				const char *ln = _("在網路探索中查看這台設備");
				double bn = btn_w(cr, ln);
				if (button(cr, xx, yy, bn, 32, ln, B_NORMAL)) { ix_open_netscan(f->ip); pm_ui_redraw(U); }
				xx += bn + 8;
			}
			txte(cr, xx, yy + 16, x + w - pad - xx, 11.5, 0, P.dim, ix_xtool_hint());
			yy -= 40;
		}
		if (f->sev >= DR_SEV_HIGH && !f->acked) {
			const char *l4 = _("被攻擊時的處置");
			double b4 = btn_w(cr, l4);
			if (button(cr, x + w - pad - b4, yy, b4, 32, l4, B_DANGER)) { tab = T_RESP; U->scroll = 0; pm_ui_redraw(U); }
		}
	}
	/* 點標題區展開／收合；右鍵選單 */
	if (clk(x, y, w, open ? 56 + th : h) && idx < 256) { ix_exp[idx] = open ? 1 : 2; pm_ui_redraw(U); }
	if (rc && !modal_open && ry >= clip_top_ && rx >= x && rx < x + w && ry >= y && ry < y + h) ix_menu(idx, rx, ry);
	return h;
}

/* ---------------------------------------------------------------- 入侵檢查頁 */

static const char *const ix_cat_names[] = { N_("全部"), N_("系統檔案"), N_("自動執行"), N_("行程"), N_("網路"), N_("核心"), N_("檔案系統") };

static void ix_verdict_icon(cairo_t *cr, double cx, double cy, double r, int verdict, unsigned col)
{
	cairo_save(cr);
	cairo_translate(cr, cx, cy);
	dr_fillc(cr, col, 0.16);
	cairo_arc(cr, 0, 0, r, 0, 2 * M_PI);
	cairo_fill(cr);
	dr_fillc(cr, col, 1);
	double s = r / 26.0;
	cairo_scale(cr, s, s);
	cairo_set_line_width(cr, 3.2);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	cairo_move_to(cr, 0, -15); cairo_line_to(cr, 12, -10); cairo_curve_to(cr, 12, 6, 7, 12, 0, 16); cairo_curve_to(cr, -7, 12, -12, 6, -12, -10); cairo_close_path(cr);
	cairo_stroke(cr);
	if (verdict == IV_NONE) { cairo_move_to(cr, -5, 1); cairo_line_to(cr, -1, 5); cairo_line_to(cr, 6, -4); cairo_stroke(cr); }
	else { cairo_move_to(cr, 0, -6); cairo_line_to(cr, 0, 3); cairo_stroke(cr); cairo_arc(cr, 0, 8, 1.4, 0, 2 * M_PI); cairo_fill(cr); }
	cairo_restore(cr);
}

static void ix_count_cat(int *per)
{
	for (int i = 0; i < 7; i++) per[i] = 0;
	for (int i = 0; i < ixr.f.n; i++) {
		const IFind *f = &ixr.f.v[i];
		if (f->acked || f->sev <= DR_SEV_INFO) continue;
		per[0]++;
		if (f->cat >= 0 && f->cat < IC_N) per[1 + f->cat]++;
	}
}

static void ix_banner(cairo_t *cr, double x, double *y, double w)
{
	/* 高度可疑時的紅色橫幅：直接連到「被攻擊時的處置」 */
	double h = 74;
	box(cr, x, *y, w, h, 12, P.bad, 1);
	ix_fit_txt(cr, x + 20, *y + 24, w - 260, 15, 11, 0xffffff, _("發現強烈的入侵跡象。先別關機、也別刪檔。"));
	txte(cr, x + 20, *y + 48, w - 260, 12.5, 0, 0xfff0ee, _("建議立刻：保存證據、暫時斷網，再依步驟處理（不會自動執行任何破壞性動作）。"));
	const char *b = _("開啟處置步驟");
	double bw = btn_w(cr, b) + 10;
	box(cr, x + w - bw - 20, *y + 19, bw, 36, 9, 0xffffff, 1);
	txtc(cr, x + w - bw / 2 - 20, *y + 37, 13.5, 1, P.bad, b);
	if (clk(x + w - bw - 20, *y + 19, bw, 36)) { tab = T_RESP; U->scroll = 0; pm_ui_redraw(U); }
	*y += h + 14;
}

static void page_intr(cairo_t *cr, double cx, double cw, int rc, int rx, int ry)
{
	ix_load_last();
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 26, top = y;
	txt(cr, x, y + 14, 24, 1, P.text, _("入侵檢查"));
	/* 右上角的按鈕（語言比較長、放不下的話，換到標題下面一列） */
	{
		const char *b1 = ixj.running ? _("取消") : (ix_have ? _("重新檢查") : _("開始檢查"));
		const char *b2 = _("完整檢查"), *b3 = _("管理員權限檢查");
		double w1 = btn_w(cr, b1) + 12, w2 = btn_w(cr, b2) + 6, w3 = btn_w(cr, b3) + 6;
		pm_font(cr, 24, 1);
		double tw0 = pm_textw(cr, _("入侵檢查"));
		double total = w1 + (ixj.running ? 0 : w2 + w3 + 20);
		double by = y, bx = x + w;
		if (x + tw0 + 24 + total > x + w) { y += 44; by = y; bx = x + total; }
		if (button(cr, bx - w1, by, w1, 34, b1, ixj.running ? B_NORMAL : B_PRIMARY)) {
			if (ixj.running) ixj.cancel = 1; else ix_start(0, 0, 0);
			pm_ui_redraw(U);
		}
		if (!ixj.running) {
			if (button(cr, bx - w1 - 10 - w2, by, w2, 34, b2, B_NORMAL)) { ix_start(1, 0, 0); pm_ui_redraw(U); }
			if (button(cr, bx - w1 - w2 - 20 - w3, by, w3, 34, b3, B_NORMAL)) { ix_start(0, 1, 0); pm_ui_redraw(U); }
		}
	}
	y += 52;
	if (ixj.running) {
		static const char *const stages[] = { N_("系統檔案完整性"), N_("開機與登入時自動執行"), N_("行程異常"), N_("網路連線異常"), N_("核心與模組"), N_("檔案系統跡象") };
		card(cr, x, y, w, 118);
		txt(cr, x + 24, y + 30, 16, 1, P.text, ixj.deep ? _("正在做完整檢查…") : _("正在檢查…"));
		int st = ixj.stage >= 0 && ixj.stage < IC_N ? ixj.stage : -1;
		char b[400];
		snprintf(b, sizeof b, _("目前：%s（唯讀；優先權調到最低，不會拖慢你正在做的事；可以隨時取消）"), st >= 0 ? _(stages[st]) : _("準備中"));
		txt(cr, x + 24, y + 56, 12.5, 0, P.dim, b);
		box(cr, x + 24, y + 76, w - 48, 10, 5, P.dark ? 0x3a3a3d : 0xe8e8ec, 1);
		box(cr, x + 24, y + 76, (w - 48) * (ixj.progress < 3 ? 3 : ixj.progress) / 100.0, 10, 5, P.accent, 1);
		snprintf(b, sizeof b, "%d%%", ixj.progress);
		txtr(cr, x + w - 24, y + 100, 12, 0, P.dim, b);
		y += 132;
		if (!ix_have) return;
	}
	if (!ix_have) {
		card(cr, x, y, w, 250);
		ix_verdict_icon(cr, x + 56, y + 64, 32, IV_NONE, P.accent);
		txt(cr, x + 108, y + 52, 18, 1, P.text, _("找找看電腦上有沒有已知的入侵跡象"));
		ix_para(cr, x + 108, y + 66, w - 140, 13, 0, P.dim, 21,
		        _("按「開始檢查」。會唯讀地檢查：系統檔案有沒有被換掉、木馬常用的自動執行位置（排程、服務、shell 啟動檔、ld.so.preload、PAM、帳號與金鑰）、可疑或被藏起來的行程、"
		          "不尋常的網路連線、核心模組，以及檔案系統裡的可疑痕跡。每一項都會說明白話原因、證據和建議。\n"
		          "「完整檢查」會驗證所有系統檔案（較耗磁碟，以最低優先權執行）；「管理員權限檢查」會多看 root 與其他使用者的部分（只讀）。"), 1);
		ix_para(cr, x + 108, y + 178, w - 140, 12.5, 0, P.dim, 19, intr_caveat(), 1);
		return;
	}
	const IResult *r = &ixr;
	unsigned vc = ix_verdict_col(r->verdict);
	if (r->verdict == IV_STRONG) ix_banner(cr, x, &y, w);
	/* 結論卡 */
	{
		double hh = 166;
		card(cr, x, y, w, hh);
		box(cr, x, y + 10, 5, hh - 20, 2.5, vc, 1);
		ix_verdict_icon(cr, x + 62, y + 52, 30, r->verdict, vc);
		ix_fit_txt(cr, x + 112, y + 38, w - 112 - 250, 21, 13, vc, r->headline);
		char t[300], when[64];
		snprintf(t, sizeof t, _("嚴重 %d　高 %d　中 %d　低 %d　　資訊 %d　已標為正常 %d"), r->n_crit, r->n_high, r->n_med, r->n_low, r->n_info, r->n_acked);
		txt(cr, x + 112, y + 64, 13.5, 0, P.text, t);
		dr_fmt_ago(r->ts, now_, when, sizeof when);
		snprintf(t, sizeof t, _("上次檢查：%s　範圍：%s　%d 個行程、約 %d 個檔案　耗時 %.1f 秒%s"), when, r->deep ? _("完整") : r->light ? _("輕量") : _("標準"), r->nproc, r->nfiles, r->secs, r->admin_part ? _("　（含管理員權限的部分）") : "");
		txte(cr, x + 112, y + 86, w - 360, 12, 0, P.dim, t);
		ix_para(cr, x + 112, y + 96, w - 330, 11.5, 0, P.dim, 17, intr_caveat(), 1);
		/* 入侵跡象數量走勢 */
		txtr(cr, x + w - 20, y + 24, 11.5, 0, P.dim, _("入侵跡象數量（180 天）"));
		if (ix_nhist >= 2) {
			time_t tt[200]; double vv[200];
			int n = 0;
			for (int i = 0; i < ix_nhist && n < 200; i++) { tt[n] = ix_hist[i].ts; vv[n] = ix_hist[i].crit + ix_hist[i].high + ix_hist[i].med + ix_hist[i].low; n++; }
			spark(cr, x + w - 220, y + 38, 200, 56, tt, vv, n, vc, now_ - 180 * DR_DAY, now_);
			char nb[64];
			snprintf(nb, sizeof nb, _("%d 次檢查"), ix_nhist);
			txtr(cr, x + w - 20, y + hh - 18, 11.5, 0, P.dim, nb);
		} else txtr(cr, x + w - 20, y + 66, 12, 0, P.dim, _("之後每週檢查，走勢會畫在這裡"));
		y += hh + 14;
	}
	/* 略過／不完整 */
	{
		int any = 0;
		for (int c = 0; c < IC_N; c++) if (r->skipped[c]) any = 1;
		if (any) {
			char b[900] = "";
			for (int c = 0; c < IC_N; c++) if (r->skipped[c] && strlen(b) < 600) snprintf(b + strlen(b), sizeof b - strlen(b), "%s%s：%s", b[0] ? "\n" : "", intr_cat_name(c), r->skipped_why[c]);
			double bh = ix_para(cr, 0, 0, w - 200, 12.5, 0, P.dim, 19, b, 0);
			card(cr, x, y, w, bh + 34);
			txt(cr, x + 20, y + 20, 13, 1, P.warn, _("有些項目沒有檢查到，或看到的不完整"));
			ix_para(cr, x + 20, y + 32, w - 220, 12.5, 0, P.dim, 19, b, 1);
			if (!r->admin_part) { const char *lb = _("管理員權限檢查"); double bw = btn_w(cr, lb); if (button(cr, x + w - 20 - bw, y + 14, bw, 32, lb, B_NORMAL) && !ixj.running) { ix_start(0, 1, 0); pm_ui_redraw(U); } }
			y += bh + 48;
		}
	}
	/* 入口與暴露（來自安全總覽，不重複判斷） */
	if (sj.have) {
		const DrSecResult *sr = &sj.r;
		int npub = 0, seen[64], ns = 0;
		for (int i = 0; i < sr->socks.n; i++) {
			const DrSock *k = &sr->socks.v[i];
			if (!k->listen || k->scope != 2) continue;
			int dup = 0;
			for (int j = 0; j < ns; j++) if (seen[j] == k->lport) dup = 1;
			if (!dup && ns < 64) { seen[ns++] = k->lport; npub++; }
		}
		card(cr, x, y, w, 54);
		char b[300];
		snprintf(b, sizeof b, _("入口與暴露（安全總覽）：24 小時內失敗登入 %d 次%s　新 SSH 金鑰 %d 把　%d 個服務對所有網路開放"), sr->ls.fails_24h, sr->ls.brute ? _("（疑似暴力破解）") : "", sr->ls.newkeys, npub);
		txte(cr, x + 20, y + 27, w - 170, 13, 0, P.text, b);
		const char *lb = _("到安全總覽");
		double bw = btn_w(cr, lb);
		if (button(cr, x + w - 20 - bw, y + 11, bw, 32, lb, B_NORMAL)) { tab = T_SEC; U->scroll = 0; pm_ui_redraw(U); }
		y += 68;
	}
	/* 分類篩選 */
	int per[7];
	ix_count_cat(per);
	{
		static char lab[7][64];
		static const char *sl[7];
		for (int i = 0; i < 7; i++) { snprintf(lab[i], sizeof lab[i], "%s%s%d", _(ix_cat_names[i]), per[i] ? "  " : "", per[i] ? per[i] : 0); if (!per[i]) snprintf(lab[i], sizeof lab[i], "%s", _(ix_cat_names[i])); sl[i] = lab[i]; }
		int sel = ix_cat + 1;
		if (segment(cr, x, y, 34, sl, 7, &sel, 0)) { ix_cat = sel - 1; ix_scroll = 0; pm_ui_redraw(U); }
		y += 50;
	}
	/* 發現清單（可捲動） */
	double yy = y - ix_scroll;
	cairo_save(cr);
	cairo_rectangle(cr, cx, y - 6, cw, H_ - y + 6);
	cairo_clip(cr);
	clip_top_ = y - 6;
	int shown = 0;
	for (int pass = 0; pass < 3; pass++) {
		/* pass 0：可疑的（低以上、未標為正常）；pass 1：資訊；pass 2：已標為正常 */
		if (pass == 1) {
			int ninfo = 0;
			for (int i = 0; i < r->f.n; i++) if (!r->f.v[i].acked && r->f.v[i].sev <= DR_SEV_INFO && (ix_cat < 0 || r->f.v[i].cat == ix_cat)) ninfo++;
			if (!ninfo) continue;
			char b[400];
			snprintf(b, sizeof b, _("資訊與清單（%d）：不是入侵跡象，只是讓你看有哪些自動啟動項目、對外連線與核心狀態"), ninfo);
			card(cr, x, yy, w, 44);
			txt(cr, x + 20, yy + 22, 13, 1, P.text, b);
			txtr(cr, x + w - 20, yy + 22, 12.5, 0, P.accent, ix_info_open ? _("收合") : _("展開"));
			if (clk(x, yy, w, 44)) { ix_info_open = !ix_info_open; pm_ui_redraw(U); }
			yy += 56;
			if (!ix_info_open) continue;
		}
		if (pass == 2) {
			if (!r->n_acked) continue;
			char b[300];
			snprintf(b, sizeof b, _("已標為正常（%d）"), r->n_acked);
			card(cr, x, yy, w, 44);
			txt(cr, x + 20, yy + 22, 13, 1, P.text, b);
			txtr(cr, x + w - 20, yy + 22, 12.5, 0, P.accent, ix_acked_open ? _("收合") : _("展開"));
			if (clk(x, yy, w, 44)) { ix_acked_open = !ix_acked_open; pm_ui_redraw(U); }
			yy += 56;
			if (!ix_acked_open) continue;
		}
		for (int i = 0; i < r->f.n; i++) {
			const IFind *f = &r->f.v[i];
			if (ix_cat >= 0 && f->cat != ix_cat) continue;
			int want = pass == 0 ? (!f->acked && f->sev > DR_SEV_INFO) : pass == 1 ? (!f->acked && f->sev <= DR_SEV_INFO) : f->acked;
			if (!want) continue;
			double hh = ix_card(cr, x, yy, w, i, 0, 0, 0, 0);
			if (yy + hh > 0 && yy < H_) ix_card(cr, x, yy, w, i, 1, rc, rx, ry);
			yy += hh + 12;
			shown++;
		}
	}
	if (!shown && !r->n_info) {
		card(cr, x, yy, w, 92);
		dot(cr, x + 34, yy + 46, 9, P.good);
		txt(cr, x + 58, yy + 38, 16, 1, P.text, _("沒有發現已知的入侵跡象"));
		txt(cr, x + 58, yy + 62, 13, 0, P.dim, _("這代表已知的特徵都沒有出現；不代表一定沒有被入侵。"));
		yy += 106;
	}
	yy += 8;
	cairo_restore(cr);
	clip_top_ = 0;
	ix_content_h = (int)(yy + ix_scroll - y) + 10;
	scroll_apply(&ix_scroll, ix_content_h, H_ - (int)(y - top) - 8, cx + cw, y);
}

/* ---------------------------------------------------------------- 總覽頁的入侵檢查卡片 */

static void ix_overview_card(cairo_t *cr, double x, double *yp, double w)
{
	ix_load_last();
	double y = *yp, h = 96;
	card(cr, x, y, w, h);
	unsigned vc = ix_have ? ix_verdict_col(ixr.verdict) : P.dim;
	ix_verdict_icon(cr, x + 46, y + h / 2, 24, ix_have ? ixr.verdict : IV_NONE, vc);
	txt(cr, x + 88, y + 28, 15, 1, P.text, _("入侵檢查"));
	char t[260];
	if (ixj.running) snprintf(t, sizeof t, _("正在檢查…%d%%"), ixj.progress);
	else if (!ix_have) snprintf(t, sizeof t, "%s", _("還沒檢查過：找找看有沒有木馬、被換掉的系統檔案、可疑的自動執行項目"));
	else snprintf(t, sizeof t, "%s", ixr.headline);
	txte(cr, x + 88, y + 52, w - 88 - 190, 14, ix_have && !ixj.running ? 1 : 0, ix_have && !ixj.running ? vc : P.dim, t);
	if (ix_have && !ixj.running) {
		char when[64];
		dr_fmt_ago(ixr.ts, now_, when, sizeof when);
		snprintf(t, sizeof t, _("上次檢查：%s　高 %d　中 %d　低 %d"), when, ixr.n_crit + ixr.n_high, ixr.n_med, ixr.n_low);
		txte(cr, x + 88, y + 74, w - 88 - 190, 12, 0, P.dim, t);
	}
	const char *b = ixj.running ? _("查看進度") : _("一鍵檢查");
	double bw = btn_w(cr, b) + 8;
	if (button(cr, x + w - 20 - bw, y + h / 2 - 17, bw, 34, b, ixj.running || ix_have ? B_NORMAL : B_PRIMARY)) {
		if (!ixj.running) ix_start(0, 0, 0);
		tab = T_INTR; U->scroll = 0; pm_ui_redraw(U);
	} else if (clk(x, y, w - 20 - bw, h)) { tab = T_INTR; U->scroll = 0; pm_ui_redraw(U); }
	*yp = y + h + 16;
}

/* ---------------------------------------------------------------- 設定頁的入侵檢查區段 */

static int ix_weekly = -1, ix_days = 7;
static void ix_settings_section(cairo_t *cr, double x, double *yp, double w)
{
	const char *d = dr_dir();
	if (ix_weekly < 0) {
		char v[16] = "";
		if (d) dr_state_get(d, "intr.weekly", v, sizeof v);
		ix_weekly = v[0] ? atoi(v) : 1;
		if (d) { dr_state_get(d, "intr.days", v, sizeof v); if (v[0] && atoi(v) > 0) ix_days = atoi(v); }
	}
	double y = *yp;
	char acks[4][96];
	int nack = intr_ack_list(acks, 4);
	double h = 188;
	card(cr, x, y, w, h);
	txt(cr, x + 20, y + 26, 15, 1, P.text, _("入侵檢查"));
	txt(cr, x + 20, y + 58, 13.5, 0, P.text, _("每週自動做一次輕量檢查"));
	txt(cr, x + 20, y + 76, 12, 0, P.dim, _("只做不需要管理員、讀取很少磁碟的項目；高度可疑時通知你（同一件 24 小時內只通知一次）"));
	if (toggle(cr, x + w - 62, y + 48, &ix_weekly)) { if (d) dr_state_set(d, "intr.weekly", ix_weekly ? "1" : "0"); pm_ui_redraw(U); }
	dr_fillc(cr, P.line, 1); cairo_rectangle(cr, x + 20, y + 94, w - 40, 1); cairo_fill(cr);
	char b[400];
	snprintf(b, sizeof b, _("「近期」的天數：%d 天（近期被修改的重要檔案、新增的單元與排程）"), ix_days);
	txt(cr, x + 20, y + 120, 13.5, 0, P.text, b);
	static const char *dl[3] = { "3", "7", "30" };
	int sel = ix_days <= 3 ? 0 : ix_days <= 7 ? 1 : 2;
	pm_font(cr, 13, 0);
	if (segment(cr, x + w - 170, y + 104, 32, dl, 3, &sel, 44)) { ix_days = sel == 0 ? 3 : sel == 1 ? 7 : 30; char v[16]; snprintf(v, sizeof v, "%d", ix_days); if (d) dr_state_set(d, "intr.days", v); pm_ui_redraw(U); }
	dr_fillc(cr, P.line, 1); cairo_rectangle(cr, x + 20, y + 144, w - 40, 1); cairo_fill(cr);
	snprintf(b, sizeof b, nack ? _("已標為正常的項目：%d 項以上") : _("還沒有標為正常的項目"), nack);
	txt(cr, x + 20, y + 168, 13, 0, P.dim, b);
	const char *r1 = _("以目前狀態重建基準");
	double rw = btn_w(cr, r1);
	if (button(cr, x + w - 20 - rw, y + 152, rw, 32, r1, B_NORMAL)) {
		const char *av[] = { "pomelo-doctor", "--intrusion", "--rebase", NULL };
		(void)av;
		if (d) { glob_t g; char pat[700]; snprintf(pat, sizeof pat, "%s/intr-base-*.txt", d); if (glob(pat, 0, NULL, &g) == 0) { for (size_t i = 0; i < g.gl_pathc; i++) unlink(g.gl_pathv[i]); globfree(&g); } }
		toast("%s", _("已清除基準；下一次檢查會以目前的狀態重新建立"));
		pm_ui_redraw(U);
	}
	*yp = y + h + 16;
}
