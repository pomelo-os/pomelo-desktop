/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-fix.h — 修正動作：先在畫面中間問「要…嗎？」（取消／確定），確定才執行；需要管理員的經過 pkexec。
 * 兩種來源：體檢項目（libpomelo 的 pm_check_fix_*）與診斷／安全總覽自己的修正（dr_fix_argv／dr_fw_argv）。 */

typedef struct {
	int on, kind;            /* kind：1 體檢項目（PmCheck）、2 自己的修正 */
	PmCheck pc;
	char fix[32], arg[256], label[64], msg[1024];
	int admin;
} Pending;
static Pending pend;
static int fixfd = -1, fix_last = -1;
static char fix_running[64];

/* 改防火牆的修正（體檢項目 sec.ufw／sec.firewalld、我們自己的 ufw-*／fwd-*／fw-install）：預設不提供 */
static int fix_is_fw(const char *fix) { return !strncmp(fix, "sec.ufw", 7) || !strncmp(fix, "sec.firewalld", 13) || !strncmp(fix, "ufw-", 4) || !strncmp(fix, "fwd-", 4) || !strcmp(fix, "fw-install"); }
static int fix_hidden(const char *fix) { return fix[0] && fix_is_fw(fix) && !dr_fw_write(); }

static int fix_modal_open(void) { return pend.on; }

/* 這一項在這台電腦上真的能自動修正嗎？先判斷、再決定畫不畫按鈕（不要按了才說「不能自動修正」）。
 * 回傳 0＝不能（不畫按鈕，畫「需要你自己處理」與建議）、1＝能（按鈕「同意處理」，*admin＝要管理員密碼）、2＝只是打開某個工具（不改系統，按鈕用工具自己的名稱）。
 * 結果快取幾秒：畫面每一格都會問。 */
static int fix_can_cached(int kind, const char *fix, const char *arg, const PmCheck *pc, int *admin)
{
	static struct { char key[300]; long at; int r, admin; } cache[96];
	static int next;
	char key[300];
	snprintf(key, sizeof key, "%d|%s|%s", kind, fix, arg ? arg : "");
	long now = pm_now_ms();
	for (int i = 0; i < 96; i++)
		if (cache[i].key[0] && !strcmp(cache[i].key, key) && now - cache[i].at < 5000) { if (admin) *admin = cache[i].admin; return cache[i].r; }
	char *argv[32], msg[1024];
	int ad = 0, n;
	if (kind == 1) { PmCheck c = *pc; n = pm_check_fix_argv(&c, argv, 30, &ad, msg, sizeof msg); }
	else {
		n = dr_fix_argv(fix, arg, argv, 30, &ad, msg, sizeof msg);
		if (n <= 0) n = dr_fw_argv(fix, arg, argv, 30, &ad, msg, sizeof msg);
	}
	int r = n <= 0 ? 0 : !strcmp(argv[0], "@open") ? 2 : 1;
	int k = next++ % 96;
	snprintf(cache[k].key, sizeof cache[k].key, "%s", key);
	cache[k].at = now; cache[k].r = r; cache[k].admin = ad;
	if (admin) *admin = ad;
	return r;
}
static int fix_can_pc(const PmCheck *c, int *admin)
{
	if (admin) *admin = 0;
	if (!c->fix[0] || fix_hidden(c->fix)) return 0;
	return fix_can_cached(1, c->fix, c->fix_arg, c, admin);
}
static int fix_can_dr(const char *fix, const char *arg, int *admin)
{
	if (admin) *admin = 0;
	if (!fix[0] || fix_hidden(fix)) return 0;
	return fix_can_cached(2, fix, arg, NULL, admin);
}
/* 能自動修正的才有按鈕：標準的按鈕文字與需要管理員的說明（畫在按鈕右邊）；不能修正的畫「需要你自己處理」 */
#define FIX_OK_LABEL _("同意處理")
static double fix_note_h(void) { return 26; }
static void fix_draw_manual(cairo_t *cr, double x, double y)
{
	txt(cr, x, y + 14, 12.5, 1, P.warn, _("需要你自己處理（我沒辦法在這台電腦上自動修正，建議在上面）"));
}
static void fix_draw_admin_tag(cairo_t *cr, double x, double y, double bh)
{
	txt(cr, x, y + bh / 2, 12.5, 0, P.dim, _("需要管理員密碼"));
}

static void pc_from_item(PmCheck *c, const DrItem *it)
{
	memset(c, 0, sizeof *c);
	snprintf(c->id, sizeof c->id, "%s", it->id);
	c->level = it->level;
	snprintf(c->title, sizeof c->title, "%s", it->title);
	snprintf(c->detail, sizeof c->detail, "%s", it->detail);
	snprintf(c->advice, sizeof c->advice, "%s", it->advice);
	snprintf(c->fix, sizeof c->fix, "%s", it->fix);
	snprintf(c->fix_arg, sizeof c->fix_arg, "%s", it->fix_arg);
	snprintf(c->fix_label, sizeof c->fix_label, "%s", it->fix_label);
}

static int fix_origin_cat = -1;   /* 從「體檢」某一類按的修正：做完要重新檢查那一類 */

static void fix_ask_pc(const PmCheck *src)
{
	if (fixfd >= 0) { toast("%s", _("還有一個修正正在進行")); return; }
	if (fix_hidden(src->fix)) return;
	PmCheck c = *src;
	char *argv[32], msg[1024];
	int admin = 0;
	int n = pm_check_fix_argv(&c, argv, 30, &admin, msg, sizeof msg);
	if (n <= 0) { toast("%s", _("這一項在這台電腦上不能自動修正")); return; }
	if (!strcmp(argv[0], "@open")) { pm_check_fix_exec(&c); return; }
	memset(&pend, 0, sizeof pend);
	pend.on = 1; pend.kind = 1; pend.pc = c; pend.admin = admin;
	snprintf(pend.label, sizeof pend.label, "%s", c.fix_label);
	snprintf(pend.msg, sizeof pend.msg, "%s", msg);
}

static void fix_ask_item(const DrItem *it)
{
	PmCheck c;
	pc_from_item(&c, it);
	fix_origin_cat = -1;
	fix_ask_pc(&c);
}

static void fix_ask_dr(const char *label, const char *fix, const char *arg)
{
	if (fixfd >= 0) { toast("%s", _("還有一個修正正在進行")); return; }
	char *argv[32], msg[1024];
	int admin = 0;
	int n = dr_fix_argv(fix, arg, argv, 30, &admin, msg, sizeof msg);
	if (n <= 0) n = dr_fw_argv(fix, arg, argv, 30, &admin, msg, sizeof msg);
	if (n <= 0) { toast("%s", _("這一項在這台電腦上不能自動修正")); return; }
	if (!strcmp(argv[0], "@open")) { if (strstr(argv[1], "://")) pm_open(argv[1]); else pm_spawn(argv[1]); return; }
	memset(&pend, 0, sizeof pend);
	pend.on = 1; pend.kind = 2; pend.admin = admin;
	snprintf(pend.fix, sizeof pend.fix, "%s", fix);
	snprintf(pend.arg, sizeof pend.arg, "%s", arg ? arg : "");
	snprintf(pend.label, sizeof pend.label, "%s", label);
	snprintf(pend.msg, sizeof pend.msg, "%s", msg);
}

/* 在背景執行指令（pkexec 要的話），結束碼從管道回來 */
static int run_argv_bg(char **argv, int n, int admin)
{
	int fd[2];
	if (pipe2(fd, O_CLOEXEC)) return -1;
	pid_t p = fork();
	if (p < 0) { close(fd[0]); close(fd[1]); return -1; }
	if (p == 0) {
		if (dpy) close(ConnectionNumber(dpy));
		close(fd[0]);
		setsid();
		signal(SIGCHLD, SIG_DFL);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
		pid_t q = fork();
		if (q == 0) {
			char *full[36];
			int k = 0;
			if (admin) full[k++] = "pkexec";
			for (int i = 0; i < n && k < 35; i++) full[k++] = argv[i];
			full[k] = NULL;
			execvp(full[0], full);
			_exit(127);
		}
		int st = 0, code = 127;
		if (q > 0 && waitpid(q, &st, 0) == q) code = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
		if (write(fd[1], &code, sizeof code) < 0) {}
		_exit(0);
	}
	close(fd[1]);
	return fd[0];
}

static void fix_go(void)
{
	snprintf(fix_running, sizeof fix_running, "%s", pend.label);
	fix_last = -1;
	if (pend.kind == 1) {
		fixfd = pm_check_fix_exec(&pend.pc);
		if (fixfd == -2) { fixfd = -1; fix_last = 0; }
	} else {
		char *argv[32], msg[1024];
		int admin = 0;
		int n = dr_fix_argv(pend.fix, pend.arg, argv, 30, &admin, msg, sizeof msg);
		if (n <= 0) n = dr_fw_argv(pend.fix, pend.arg, argv, 30, &admin, msg, sizeof msg);
		fixfd = n > 0 ? run_argv_bg(argv, n, admin) : -1;
	}
	if (fixfd < 0 && fix_last < 0) toast("%s", _("沒有辦法執行這個修正"));
	pend.on = 0;
}

static void fix_draw_modal(cairo_t *cr)
{
	if (!pend.on) return;
	dr_fillc(cr, 0x000000, P.dark ? 0.55 : 0.32);
	cairo_rectangle(cr, 0, 0, W_, H_);
	cairo_fill(cr);
	double w = 520, pad = 24;
	char q[200];
	snprintf(q, sizeof q, _("要%s嗎？"), pend.label);
	double mh = para(cr, 0, 0, w - pad * 2, 13, P.dim, 20, pend.msg, 0);
	double h = pad + 28 + 12 + mh + (pend.admin ? 30 : 0) + 20 + 40 + pad;
	double x = (W_ - w) / 2, y = (H_ - h) / 2;
	card(cr, x, y, w, h);
	txt(cr, x + pad, y + pad + 12, 17, 1, P.text, q);
	double yy = y + pad + 40;
	yy += para(cr, x + pad, yy, w - pad * 2, 13, P.dim, 20, pend.msg, 1);
	if (pend.admin) { txt(cr, x + pad, yy + 14, 12.5, 0, P.warn, _("需要輸入管理員密碼。")); yy += 30; }
	double by = y + h - pad - 36, bw = 96;
	const char *ok = FIX_OK_LABEL;
	double okw = btn_w(cr, ok) < 110 ? 110 : btn_w(cr, ok);
	int old = modal_open;
	modal_open = 0;
	if (button(cr, x + w - pad - okw, by, okw, 36, ok, B_PRIMARY) || (U->key == XK_Return && !U->keylen)) { fix_go(); pm_ui_redraw(U); }
	else if (button(cr, x + w - pad - okw - 12 - bw, by, bw, 36, _("取消"), B_NORMAL) || U->key == XK_Escape) { pend.on = 0; pm_ui_redraw(U); }
	modal_open = old;
	if (U->clicked) U->claimed = 1;
}

/* tick 裡呼叫：修正做完回傳 1 */
static int fix_poll_done(void)
{
	if (fixfd < 0) return 0;
	int r = pm_check_fix_poll(fixfd);
	if (r == -1) return 0;
	fixfd = -1;
	fix_last = r;
	if (r == 0) toast(_("「%s」已完成，建議重新檢查"), fix_running);
	else if (r == 126 || r == 127) toast("%s", _("已取消（沒有取得管理員權限）"));
	else toast("%s", _("沒有成功完成"));
	return 1;
}
