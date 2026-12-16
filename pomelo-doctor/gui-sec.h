/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-sec.h — 安全頁：待辦清單、網路連線、登入紀錄、防火牆、設定與權限；風險分數與歷史走勢 */
#include <pwd.h>

typedef struct {
	pthread_t th;
	volatile int running, done;
	int admin;
	DrSecResult r;
	int have, admin_done;
	time_t when;
} SecJob;
static SecJob sj;
static int sec_sub, sec_scroll, sec_content_h;
static char fw_port[24] = "";
static int field_focus;

static void *sec_main(void *a)
{
	(void)a;
	DrSecResult r;
	memset(&r, 0, sizeof r);
	dr_security_scan(&r, sj.admin ? DR_SEC_ADMIN : 0);
	dr_sec_save(&r);
	sj.r = r;
	__atomic_store_n(&sj.done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void sec_start(int admin)
{
	if (sj.running) return;
	int had = sj.have, was_admin = sj.admin_done;
	DrSecResult old = sj.r;
	memset(&sj, 0, sizeof sj);
	sj.r = old;
	sj.have = had;
	sj.admin_done = was_admin;
	sj.running = 1;
	sj.admin = admin;
	if (pthread_create(&sj.th, NULL, sec_main, NULL)) sj.running = 0;
}

static int sj_busy(void) { return sj.running; }
static int sj_tick(void)
{
	if (sj.running && __atomic_load_n(&sj.done, __ATOMIC_ACQUIRE)) {
		pthread_join(sj.th, NULL);
		sj.running = 0;
		DrSecResult fresh = sj.r;
		(void)fresh;
		sj.have = 1;
		if (sj.admin) sj.admin_done = 1;
		sj.when = time(NULL);
		const char *d = dr_dir();
		dr_hist_free(&H);
		if (d) dr_store_load(d, &H, 0);
		return 1;
	}
	return sj.running;
}

static const char *user_name(int uid)
{
	static char cache[8][40];
	static int ids[8], n;
	for (int i = 0; i < n; i++) if (ids[i] == uid) return cache[i];
	struct passwd *pw = getpwuid(uid);
	int k = n < 8 ? n++ : 0;
	ids[k] = uid;
	snprintf(cache[k], sizeof cache[k], "%s", pw ? pw->pw_name : "?");
	return cache[k];
}

static const char *hosts_name(const char *ip)
{
	static char *hosts;
	static int loaded_hosts;
	static char out[80];
	if (!loaded_hosts) { loaded_hosts = 1; hosts = dr_slurp("/etc/hosts", NULL); }
	if (!hosts) return NULL;
	for (char *l = hosts; *l; ) {
		char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		char line[300];
		snprintf(line, sizeof line, "%.*s", (int)(len < 299 ? len : 299), l);
		l = nl ? nl + 1 : l + len;
		char a[80], b[80];
		if (line[0] != '#' && sscanf(line, "%79s %79s", a, b) == 2 && !strcmp(a, ip)) { snprintf(out, sizeof out, "%s", b); return out; }
	}
	return NULL;
}

static const char *scope_label(int scope) { return scope == 0 ? _("只聽本機") : scope == 1 ? _("區網") : scope == 2 ? _("對所有網路開放") : _("對外連線"); }
static unsigned scope_col(int scope) { return scope == 0 ? P.good : scope == 1 ? P.accent : scope == 2 ? P.warn : P.dim; }

static void pill(cairo_t *cr, double x, double yc, const char *s, unsigned col)
{
	pm_font(cr, 11.5, 1);
	double w = pm_textw(cr, s) + 16;
	box(cr, x, yc - 11, w, 22, 11, col, 0.16);
	txtc(cr, x + w / 2, yc, 11.5, 1, col, s);
}

/* 簡單的單行輸入框（埠號用）：點一下取得焦點，直接打字，Backspace 刪除 */
static int field(cairo_t *cr, double x, double y, double w, double h, char *buf, size_t n, const char *hint, int id)
{
	int foc = field_focus == id;
	box(cr, x - 1, y - 1, w + 2, h + 2, 9, foc ? P.accent : P.line, 1);
	box(cr, x, y, w, h, 8, P.card, 1);
	if (clk(x, y, w, h)) { field_focus = id; pm_ui_redraw(U); }
	else if (U->clicked && !U->claimed) { if (field_focus == id) field_focus = 0; }
	int enter = 0;
	if (foc && U->key) {
		if (U->key == XK_BackSpace) { size_t l = strlen(buf); if (l) buf[l - 1] = 0; }
		else if (U->key == XK_Return || U->key == XK_KP_Enter) enter = 1;
		else if (U->keylen > 0 && U->keybuf[0] >= '0' && (U->keybuf[0] <= '9' || U->keybuf[0] == '/' || U->keybuf[0] == 't' || U->keybuf[0] == 'c' || U->keybuf[0] == 'p' || U->keybuf[0] == 'u' || U->keybuf[0] == 'd') && strlen(buf) + 1 < n) { size_t l = strlen(buf); buf[l] = U->keybuf[0]; buf[l + 1] = 0; }
		else if (U->keylen > 0 && U->keybuf[0] == '/' && strlen(buf) + 1 < n) { size_t l = strlen(buf); buf[l] = '/'; buf[l + 1] = 0; }
	}
	txte(cr, x + 10, y + h / 2, w - 20, 13, 0, buf[0] ? P.text : P.dim, buf[0] ? buf : hint);
	if (foc) { pm_font(cr, 13, 0); double cwid = buf[0] ? pm_textw(cr, buf) : 0; dr_fillc(cr, P.accent, 1); cairo_rectangle(cr, x + 10 + cwid + 1, y + 8, 1.5, h - 16); cairo_fill(cr); }
	return enter;
}

static const char *const sec_sub_names[] = { N_("待辦清單"), N_("網路連線"), N_("登入紀錄"), N_("防火牆"), N_("設定與權限") };

static void sec_sub_list(cairo_t *cr, double x, double w, double *yy)
{
	const DrSecResult *r = &sj.r;
	int shown = 0;
	for (int sv = DR_SEV_CRIT; sv >= DR_SEV_INFO; sv--)
		for (int i = 0; i < r->f.n; i++) {
			const DrFinding *f = &r->f.f[i];
			if (f->sev != sv) continue;
			double hh = finding_card(cr, x, *yy, w, f, 0, 0);
			if (*yy + hh > 0 && *yy < H_) finding_card(cr, x, *yy, w, f, 1, 0);
			*yy += hh + 12;
			shown++;
		}
	if (!shown) {
		card(cr, x, *yy, w, 92);
		dot(cr, x + 34, *yy + 46, 9, P.good);
		txt(cr, x + 58, *yy + 38, 16, 1, P.text, _("沒有發現需要處理的問題"));
		txt(cr, x + 58, *yy + 62, 13, 0, P.dim, _("網路、登入、防火牆與權限的檢查都正常。"));
		*yy += 106;
	}
	if (r->skipped_admin) {
		char b[200];
		snprintf(b, sizeof b, _("有 %d 項檢查需要管理員權限而略過（sudoers、無密碼帳號、過期帳號等）；按上面的「以管理員權限掃描」。"), r->skipped_admin);
		para(cr, x, *yy, w, 12.5, P.dim, 19, b, 1);
		*yy += 40;
	}
}

static void sec_sub_net(cairo_t *cr, double x, double w, double *yy)
{
	const DrSecResult *r = &sj.r;
	int nl = 0, ne = 0;
	for (int i = 0; i < r->socks.n; i++) { if (r->socks.v[i].listen) nl++; else ne++; }
	if (r->unresolved > 0 && !sj.admin_done) {
		char b[220];
		snprintf(b, sizeof b, _("有 %d 條連線看不到是哪個行程（屬於別的使用者，要管理員權限才看得到）。"), r->unresolved);
		card(cr, x, *yy, w, 48);
		txt(cr, x + 18, *yy + 24, 13, 0, P.dim, b);
		*yy += 60;
	}
	/* 監聽 */
	char t[80];
	/* 先算合併後有幾列（卡片高度要先知道） */
	int nuniq = 0;
	{
		static int ux[512];
		for (int i = 0; i < r->socks.n && nuniq < 512; i++) {
			const DrSock *s = &r->socks.v[i];
			if (!s->listen) continue;
			int dup = 0;
			for (int j = 0; j < nuniq; j++) { const DrSock *u2 = &r->socks.v[ux[j]]; if (!strcmp(u2->proto, s->proto) && !strcmp(u2->laddr, s->laddr) && u2->lport == s->lport && u2->pid == s->pid) { dup = 1; break; } }
			if (!dup) ux[nuniq++] = i;
		}
	}
	snprintf(t, sizeof t, _("正在監聽的埠（%d）"), nuniq);
	txt(cr, x + 4, *yy + 12, 15, 1, P.text, t);
	*yy += 32;
	double rowh = 34;
	card(cr, x, *yy, w, rowh * (nuniq + 1) + 10);
	double ry = *yy + 8;
	const char *hd[] = { N_("通訊協定"), N_("位址：埠"), N_("服務"), N_("行程"), N_("使用者"), N_("範圍") };
	double cxs[] = { 18, 100, 290, 400, 530, 640 };
	for (int i = 0; i < 6; i++) txt(cr, x + cxs[i], ry + 12, 11.5, 1, P.dim, _(hd[i]));
	ry += rowh - 6;
	/* 同一個服務為了效能常開好幾個一樣的 socket（SO_REUSEPORT）：合併成一列，後面標 ×N */
	static int uniq[512], cnt[512];
	int nu = 0;
	for (int i = 0; i < r->socks.n && nu < 512; i++) {
		const DrSock *s = &r->socks.v[i];
		if (!s->listen) continue;
		int k = -1;
		for (int j = 0; j < nu; j++) {
			const DrSock *u2 = &r->socks.v[uniq[j]];
			if (!strcmp(u2->proto, s->proto) && !strcmp(u2->laddr, s->laddr) && u2->lport == s->lport && u2->pid == s->pid) { k = j; break; }
		}
		if (k >= 0) cnt[k]++; else { uniq[nu] = i; cnt[nu] = 1; nu++; }
	}
	int order[3] = { 2, 1, 0 };
	for (int oi = 0; oi < 3; oi++)
		for (int ui = 0; ui < nu; ui++) {
			const DrSock *s = &r->socks.v[uniq[ui]];
			if (s->scope != order[oi]) continue;
			if (ry > -rowh && ry < H_) {
				dr_fillc(cr, P.line, 1); cairo_rectangle(cr, x + 14, ry - 2, w - 28, 1); cairo_fill(cr);
				char la[100];
				snprintf(la, sizeof la, strchr(s->laddr, ':') ? "[%s]:%d" : "%s:%d", s->laddr, s->lport);
				txt(cr, x + cxs[0], ry + 14, 12.5, 0, P.text, s->proto);
				txte(cr, x + cxs[1], ry + 14, 180, 12.5, 0, P.text, la);
				const char *pn = NULL;
				static const struct { int p; const char *n; } known[] = { { 22, "ssh" }, { 25, "smtp" }, { 53, "dns" }, { 80, "http" }, { 443, "https" }, { 631, "cups" }, { 3306, "mysql" }, { 5432, "postgres" }, { 5353, "mdns" }, { 3389, "rdp" }, { 6379, "redis" } };
				for (size_t k = 0; k < LEN(known); k++) if (known[k].p == s->lport) pn = known[k].n;
				txt(cr, x + cxs[2], ry + 14, 12.5, 0, P.dim, pn ? pn : "—");
				txte(cr, x + cxs[3], ry + 14, 120, 12.5, 0, s->proc[0] ? P.text : P.dim, s->proc[0] ? s->proc : (s->pid < 0 ? _("（需要管理員）") : "—"));
				txte(cr, x + cxs[4], ry + 14, 100, 12.5, 0, P.dim, user_name(s->uid));
				pill(cr, x + cxs[5], ry + 14, scope_label(s->scope), scope_col(s->scope));
				if (cnt[ui] > 1) { char cb[16]; snprintf(cb, sizeof cb, "×%d", cnt[ui]); txt(cr, x + cxs[5] + 150, ry + 14, 12, 0, P.dim, cb); }
			}
			ry += rowh;
		}
	*yy = ry + 20;
	/* 對外連線 */
	snprintf(t, sizeof t, _("目前的連線（%d）"), ne);
	txt(cr, x + 4, *yy + 12, 15, 1, P.text, t);
	*yy += 32;
	int shown = 0;
	for (int i = 0; i < r->socks.n; i++) if (!r->socks.v[i].listen && shown < 40) shown++;
	card(cr, x, *yy, w, rowh * (shown + 1) + 10 + (ne > shown ? 24 : 0));
	ry = *yy + 8;
	const char *hd2[] = { N_("通訊協定"), N_("本機埠"), N_("遠端"), N_("行程"), N_("使用者"), N_("範圍") };
	for (int i = 0; i < 6; i++) txt(cr, x + cxs[i], ry + 12, 11.5, 1, P.dim, _(hd2[i]));
	ry += rowh - 6;
	int c = 0;
	for (int i = 0; i < r->socks.n && c < 40; i++) {
		const DrSock *s = &r->socks.v[i];
		if (s->listen) continue;
		c++;
		if (ry > -rowh && ry < H_) {
			dr_fillc(cr, P.line, 1); cairo_rectangle(cr, x + 14, ry - 2, w - 28, 1); cairo_fill(cr);
			char la[100];
			snprintf(la, sizeof la, "%d", s->lport);
			txt(cr, x + cxs[0], ry + 14, 12.5, 0, P.text, s->proto);
			txt(cr, x + cxs[1], ry + 14, 12.5, 0, P.text, la);
			const char *hn = s->scope == 3 ? hosts_name(s->raddr) : NULL;
			char ra[160];
			snprintf(ra, sizeof ra, strchr(s->raddr, ':') ? "[%s]:%d%s%s" : "%s:%d%s%s", s->raddr, s->rport, hn ? "  " : "", hn ? hn : "");
			txte(cr, x + cxs[1] + 70, ry + 14, 230, 12.5, 0, P.text, ra);
			txte(cr, x + cxs[3], ry + 14, 120, 12.5, 0, s->proc[0] ? P.text : P.dim, s->proc[0] ? s->proc : "—");
			txte(cr, x + cxs[4], ry + 14, 100, 12.5, 0, P.dim, user_name(s->uid));
			pill(cr, x + cxs[5], ry + 14, scope_label(s->scope), scope_col(s->scope));
		}
		ry += rowh;
	}
	if (ne > shown) { char b[80]; snprintf(b, sizeof b, _("…還有 %d 條"), ne - shown); txt(cr, x + 18, ry + 12, 12, 0, P.dim, b); ry += 24; }
	*yy = ry + 14;
	txt(cr, x + 4, *yy + 6, 12, 0, P.dim, _("不做線上位置查詢；遠端名稱只用本機 /etc/hosts 裡已有的對照。"));
	*yy += 30;
}

static void sec_sub_login(cairo_t *cr, double x, double w, double *yy)
{
	const DrSecResult *r = &sj.r;
	double bw = (w - 3 * 14) / 4;
	struct { const char *l; int v; unsigned c; } st[4] = {
		{ N_("成功登入（24 小時）"), r->ls.ok_24h, P.good }, { N_("失敗登入（24 小時）"), r->ls.fails_24h, r->ls.brute ? P.bad : r->ls.fails_24h >= 20 ? P.warn : P.text },
		{ N_("sudo（24 小時）"), r->ls.sudo_24h, P.text }, { N_("凌晨成功登入（7 天）"), r->ls.night_ok, r->ls.night_ok ? P.warn : P.text },
	};
	for (int i = 0; i < 4; i++) {
		double bx = x + i * (bw + 14);
		card(cr, bx, *yy, bw, 80);
		txt(cr, bx + 16, *yy + 22, 12.5, 0, P.dim, _(st[i].l));
		char v[24];
		snprintf(v, sizeof v, "%d", st[i].v);
		txt(cr, bx + 16, *yy + 54, 26, 1, st[i].c, v);
	}
	*yy += 94;
	if (r->ls.brute) {
		card(cr, x, *yy, w, 56);
		box(cr, x, *yy + 10, 4, 36, 2, P.bad, 1);
		char b[220];
		snprintf(b, sizeof b, _("可能有人在猜密碼：%s 在 24 小時內失敗 %d 次"), r->ls.top_ip, r->ls.top_fails);
		txt(cr, x + 24, *yy + 28, 14, 1, P.bad, b);
		*yy += 70;
	}
	const char *src = r->log_source == 1 ? "/var/log/auth.log" : r->log_source == 2 ? "/var/log/secure" : r->log_source == 3 ? "journalctl" : _("（讀不到日誌：要管理員權限或沒有日誌）");
	char hb[160];
	snprintf(hb, sizeof hb, _("最近的紀錄　來源：%s"), src);
	txt(cr, x + 4, *yy + 12, 15, 1, P.text, hb);
	*yy += 32;
	int n = r->logins.n < 40 ? r->logins.n : 40;
	double rowh = 32;
	card(cr, x, *yy, w, rowh * (n ? n : 1) + 14);
	double ry = *yy + 8;
	if (!n) txt(cr, x + 18, ry + 16, 13, 0, P.dim, _("沒有紀錄"));
	for (int k = 0; k < n; k++) {
		const DrLogin *e = &r->logins.v[r->logins.n - 1 - k];
		if (ry > -rowh && ry < H_) {
			if (k) { dr_fillc(cr, P.line, 1); cairo_rectangle(cr, x + 14, ry - 1, w - 28, 1); cairo_fill(cr); }
			char tm[40];
			fmt_when(e->ts, tm, sizeof tm);
			txt(cr, x + 18, ry + 16, 12.5, 0, P.dim, tm);
			const char *kind = e->kind == 2 ? "sudo" : e->kind == 1 ? _("本機") : "SSH";
			pill(cr, x + 120, ry + 16, kind, e->kind == 2 ? P.dim : P.accent);
			unsigned col = e->ok ? P.good : P.bad;
			txt(cr, x + 190, ry + 16, 12.5, 1, col, e->ok ? _("成功") : _("失敗"));
			char who[160];
			if (e->kind == 2) snprintf(who, sizeof who, "%s：%s", e->user, e->detail);
			else snprintf(who, sizeof who, "%s%s%s%s%s", e->user, e->from[0] ? _("　從 ") : "", e->from, e->method[0] ? "　" : "", e->method);
			txte(cr, x + 250, ry + 16, w - 270, 12.5, 0, P.text, who);
		}
		ry += rowh;
	}
	*yy = ry + 20;
}

static void sec_sub_fw(cairo_t *cr, double x, double w, double *yy)
{
	const DrFirewall *fw = &sj.r.fw;
	double h = 150;
	card(cr, x, *yy, w, h);
	int none = !strcmp(fw->kind, "none");
	dot(cr, x + 34, *yy + 40, 10, fw->active ? P.good : P.bad);
	char t[160];
	if (none) snprintf(t, sizeof t, "%s", _("沒有偵測到防火牆"));
	else snprintf(t, sizeof t, fw->active ? _("防火牆（%s）已啟用") : _("防火牆（%s）沒有啟用"), fw->kind);
	txt(cr, x + 58, *yy + 34, 17, 1, P.text, t);
	para(cr, x + 58, *yy + 52, w - 90, 13, P.dim, 21, fw->summary, 1);
	double by = *yy + h - 52;
	double bx = x + 58;
	int fwrite_ok = dr_fw_write();
	if (!fwrite_ok) {
		/* 不自己改防火牆：導向「防火牆管理員」（pomelo-firewall），由它處理預檢、差異預覽與 30 秒自動還原 */
		if (pm_have("pomelo-firewall")) {
			const char *lb = (none || !fw->active) ? _("開啟 Pomelo 防火牆") : _("管理防火牆");
			if (button(cr, bx, by, btn_w(cr, lb), 34, lb, (none || !fw->active) ? B_PRIMARY : B_NORMAL)) pm_spawn("pomelo-firewall");
			txt(cr, bx + btn_w(cr, lb) + 14, by + 17, 12.5, 0, P.dim, _("白話規則、風險建議、30 秒自動還原；不取代 ufw／firewalld"));
		} else txt(cr, bx, by + 17, 13, 0, P.dim, none ? _("請用終端機或系統設定安裝並啟用防火牆（ufw 或 firewalld），只放行需要的服務") : _("要改防火牆請用終端機或系統設定；這個程式只顯示狀態，不會改"));
	} else if (!strcmp(fw->kind, "ufw")) {
		const char *lb = fw->active ? _("關閉防火牆") : _("啟用防火牆");
		if (button(cr, bx, by, btn_w(cr, lb), 34, lb, fw->active ? B_NORMAL : B_PRIMARY)) { fix_ask_dr(lb, fw->active ? "ufw-disable" : "ufw-enable", ""); pm_ui_redraw(U); }
	} else if (!strcmp(fw->kind, "firewalld")) {
		txt(cr, bx, by + 17, 13, 0, P.dim, _("firewalld 由系統管理；下面可以放行或封鎖埠。"));
	} else if (none) {
		const char *lb = _("安裝防火牆");
		if (button(cr, bx, by, btn_w(cr, lb), 34, lb, B_PRIMARY)) { fix_ask_dr(lb, "fw-install", ""); pm_ui_redraw(U); }
		txt(cr, bx + btn_w(cr, lb) + 14, by + 17, 12.5, 0, P.dim, _("建議安裝，只放行需要的服務"));
	}
	*yy += h + 14;
	if (fwrite_ok && (!strcmp(fw->kind, "ufw") || !strcmp(fw->kind, "firewalld"))) {
		int isufw = !strcmp(fw->kind, "ufw");
		card(cr, x, *yy, w, 110);
		txt(cr, x + 20, *yy + 26, 14, 1, P.text, _("放行或封鎖某個埠"));
		txt(cr, x + 20, *yy + 46, 12, 0, P.dim, isufw ? _("例如 8080 或 8080/tcp；改系統設定前都會先問你，並需要管理員密碼") : _("firewalld 要寫協定，例如 8080/tcp；改系統設定前都會先問你"));
		int enter = field(cr, x + 20, *yy + 62, 190, 34, fw_port, sizeof fw_port, "8080/tcp", 1);
		double bx2 = x + 224;
		const char *a = _("允許"), *b = _("封鎖");
		if (button(cr, bx2, *yy + 62, btn_w(cr, a), 34, a, B_PRIMARY) || enter) { if (dr_valid_port(fw_port) && (isufw || strchr(fw_port, '/'))) fix_ask_dr(a, isufw ? "ufw-allow" : "fwd-allow", fw_port); else toast("%s", isufw ? _("請輸入埠號，例如 8080 或 8080/tcp") : _("請輸入埠號與協定，例如 8080/tcp")); pm_ui_redraw(U); }
		bx2 += btn_w(cr, a) + 8;
		if (button(cr, bx2, *yy + 62, btn_w(cr, b), 34, b, B_NORMAL)) { if (dr_valid_port(fw_port) && (isufw || strchr(fw_port, '/'))) fix_ask_dr(b, isufw ? "ufw-deny" : "fwd-block", fw_port); else toast("%s", isufw ? _("請輸入埠號，例如 8080 或 8080/tcp") : _("請輸入埠號與協定，例如 8080/tcp")); pm_ui_redraw(U); }
		*yy += 124;
	}
	para(cr, x + 4, *yy, w - 8, 12, P.dim, 19, _("規則的詳細內容（nftables、iptables、ufw 的每一條）要管理員權限才讀得到；按上面的「以管理員權限掃描」會讀取一次（只讀）。"), 1);
	*yy += 50;
}

static void sec_sub_cfg(cairo_t *cr, double x, double w, double *yy)
{
	const DrSecResult *r = &sj.r;
	static const struct { const char *ids[3]; const char *label; int admin; } rows[] = {
		{ { "sec.ssh.root", NULL }, N_("SSH 不允許 root 直接登入"), 0 },
		{ { "sec.ssh.password", "sec.ssh.empty", NULL }, N_("SSH 只用金鑰、不允許空白密碼"), 0 },
		{ { "sec.perm.world", "sec.perm.sshdir", NULL }, N_("重要位置沒有任何人都能寫入的權限"), 0 },
		{ { "sec.keys.new", NULL }, N_("沒有新增的 SSH 金鑰（跟基準比）"), 0 },
		{ { "sec.setuid.new", NULL }, N_("沒有新增的 setuid 程式（跟基準比）"), 0 },
		{ { "sec.sudo.nopasswd", NULL }, N_("sudo 都需要密碼（沒有 NOPASSWD）"), 1 },
		{ { "sec.acct.empty", NULL }, N_("沒有空密碼的帳號"), 1 },
		{ { "sec.acct.expired", NULL }, N_("沒有過期卻還在的帳號"), 1 },
		{ { "sec.cve.fixable", "sec.virus.found", "sec.cve.nodata" }, N_("沒有已知漏洞待更新、沒有可疑檔案"), 0 },
	};
	double rowh = 46;
	card(cr, x, *yy, w, rowh * LEN(rows) + 12);
	double ry = *yy + 6;
	for (size_t i = 0; i < LEN(rows); i++) {
		const DrFinding *hit = NULL;
		for (int k = 0; k < 3 && rows[i].ids[k]; k++) for (int j = 0; j < r->f.n; j++) if (!strcmp(r->f.f[j].id, rows[i].ids[k])) hit = &r->f.f[j];
		if (i) { dr_fillc(cr, P.line, 1); cairo_rectangle(cr, x + 18, ry, w - 36, 1); cairo_fill(cr); }
		int unchecked = !hit && rows[i].admin && !sj.admin_done;
		unsigned col = hit ? sev_col(hit->sev) : unchecked ? P.dim : P.good;
		dot(cr, x + 34, ry + rowh / 2, 7, col);
		txt(cr, x + 56, ry + rowh / 2 - (hit ? 7 : 0), 14, 0, P.text, _(rows[i].label));
		if (hit) txte(cr, x + 56, ry + rowh / 2 + 11, w - 200, 12, 0, P.dim, hit->title);
		const char *st = hit ? dr_sev_name(hit->sev) : unchecked ? _("需要管理員權限") : _("正常");
		pm_font(cr, 12.5, 1);
		txtr(cr, x + w - 24, ry + rowh / 2, 12.5, 1, col, st);
		ry += rowh;
	}
	*yy = ry + 24;
	para(cr, x + 4, *yy, w - 8, 12, P.dim, 19, _("setuid 與 SSH 金鑰是「跟第一次掃描的基準比」：第一次執行會把當時的狀態記為基準（信任當下），之後有新增才會提醒。"), 1);
	*yy += 50;
}

/* 整個網路的安全分數：網路探索（pomelo-netscan）每次評估寫的 summary.json（唯讀；沒有就不顯示）。
 * 主機醫生看「這台電腦」，網路探索看「整個網路」，兩個層次分開。 */
static int net_summary(int *score, char *grade, time_t *when, int *bad)
{
	const char *xd = getenv("XDG_DATA_HOME"), *hm = getenv("HOME");
	char p[512], b[700];
	if (xd && xd[0] == '/') snprintf(p, sizeof p, "%s/pomelo/netscan/summary.json", xd);
	else snprintf(p, sizeof p, "%s/.local/share/pomelo/netscan/summary.json", hm ? hm : "");
	FILE *f = fopen(p, "r");
	if (!f) return 0;
	size_t n = fread(b, 1, sizeof b - 1, f);
	fclose(f);
	b[n] = 0;
	const char *q;
	if (!(q = strstr(b, "\"score\":"))) return 0;
	*score = atoi(q + 8);
	if (!(q = strstr(b, "\"grade\":\""))) return 0;
	*grade = q[9];
	*when = (q = strstr(b, "\"time\":")) ? (time_t)atol(q + 7) : 0;
	*bad = (q = strstr(b, "\"critical\":")) ? atoi(q + 11) : 0;
	*bad += (q = strstr(b, "\"high\":")) ? atoi(q + 7) : 0;
	return 1;
}

static void page_sec(cairo_t *cr, double cx, double cw)
{
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 26, top = y;
	txt(cr, x, y + 14, 24, 1, P.text, _("安全"));
	const char *adm = _("以管理員權限掃描");
	const char *lbl = sj.running ? _("正在掃描…") : (sj.have ? _("重新掃描") : _("開始掃描"));
	double bw = btn_w(cr, lbl) + 12, aw = btn_w(cr, adm) + 6;
	if (button(cr, x + w - bw, y, bw, 34, lbl, sj.running || sj.have ? B_NORMAL : B_PRIMARY) && !sj.running) { sec_start(0); pm_ui_redraw(U); }
	if (button(cr, x + w - bw - 10 - aw, y, aw, 34, adm, B_NORMAL) && !sj.running) { sec_start(1); pm_ui_redraw(U); }
	y += 52;
	if (!sj.have) {
		card(cr, x, y, w, sj.running ? 100 : 170);
		if (sj.running) { txt(cr, x + 24, y + 36, 16, 1, P.text, _("正在掃描…")); txt(cr, x + 24, y + 64, 13, 0, P.dim, _("讀取連線、登入紀錄、防火牆與設定，也會用本機的漏洞資料比對套件。")); }
		else {
			txt(cr, x + 24, y + 36, 17, 1, P.text, _("看看這台電腦有沒有安全上的破口"));
			para(cr, x + 24, y + 54, w - 48, 13, P.dim, 21, _("按「開始掃描」：列出對外開放的服務、誰連進來、登入與失敗紀錄、防火牆狀態，\n檢查 SSH 設定與重要位置的權限，並併入套件的已知漏洞與病毒掃描結果，算出一個風險分數。\n全部在本機進行，不會連網；需要管理員權限的部分會另外問你。"), 1);
			/* 沒掃描過但有歷史的話，顯示上次的風險 */
			if (H.nr) { char b[120]; snprintf(b, sizeof b, _("上次掃描的風險分數：%d（%s）"), H.r[H.nr - 1].score, dr_risk_name(H.r[H.nr - 1].score)); txt(cr, x + 24, y + 140, 13, 1, P.text, b); }
		}
		return;
	}
	const DrSecResult *r = &sj.r;
	/* 分數卡 */
	double hh = 110;
	card(cr, x, y, w, hh);
	unsigned rc = r->risk >= 50 ? P.bad : r->risk >= 25 ? P.warn : P.good;
	{
		char b[16];
		snprintf(b, sizeof b, "%d", r->risk);
		ring_bs = 30; ring_ss = 11.5; ring_so = 22;
		ring(cr, x + 80, y + hh / 2, 40, r->risk / 100.0, rc, b, _("風險分數"));
		ring_bs = 34; ring_ss = 12; ring_so = 26;
	}
	char t[160];
	snprintf(t, sizeof t, _("風險%s"), dr_risk_name(r->risk));
	txt(cr, x + 150, y + 38, 20, 1, rc, t);
	int ncrit = 0, nhigh = 0, nmed = 0, nlow = 0;
	for (int i = 0; i < r->f.n; i++) { int sv = r->f.f[i].sev; if (sv == DR_SEV_CRIT) ncrit++; else if (sv == DR_SEV_HIGH) nhigh++; else if (sv == DR_SEV_MED) nmed++; else if (sv == DR_SEV_LOW) nlow++; }
	{
		int npub = 0, seen[128], ns = 0;
		for (int i = 0; i < r->socks.n; i++) {
			const DrSock *k = &r->socks.v[i];
			if (!k->listen || k->scope != 2) continue;
			int dup = 0;
			for (int j = 0; j < ns; j++) if (seen[j] == k->lport) dup = 1;
			if (!dup && ns < 128) { seen[ns++] = k->lport; npub++; }
		}
		snprintf(t, sizeof t, _("嚴重 %d　高 %d　中 %d　低 %d　　%d 個服務對所有網路開放　防火牆%s"), ncrit, nhigh, nmed, nlow, npub, r->fw.active ? _("已啟用") : _("沒有啟用"));
	}
	txt(cr, x + 150, y + 66, 13, 0, P.dim, t);
	char when[64];
	fmt_when(sj.when, when, sizeof when);
	snprintf(t, sizeof t, _("掃描時間 %s%s"), when, sj.admin_done ? _("　（含管理員權限的部分）") : "");
	txt(cr, x + 150, y + 90, 12, 0, P.dim, t);
	/* 風險走勢 */
	if (H.nr >= 2) {
		time_t tt[400]; double vv[400];
		int n = 0;
		for (int i = 0; i < H.nr && n < 400; i++) if (H.r[i].ts >= now_ - 90 * DR_DAY) { tt[n] = H.r[i].ts; vv[n] = H.r[i].score; n++; }
		txtr(cr, x + w - 20, y + 24, 11.5, 0, P.dim, _("風險走勢（90 天）"));
		spark(cr, x + w - 220, y + 38, 200, 50, tt, vv, n, rc, now_ - 90 * DR_DAY, now_);
	}
	y += hh + 14;
	{   /* 整個網路的安全（網路探索）：有評估過才顯示 */
		int ns = 0, nbad = 0;
		char ng = 0;
		time_t nw = 0;
		if (net_summary(&ns, &ng, &nw, &nbad)) {
			unsigned nc = ng <= 'B' ? P.good : ng == 'C' ? P.warn : P.bad;
			card(cr, x, y, w, 54);
			char nb[200], nt[64];
			fmt_when(nw, nt, sizeof nt);
			snprintf(nb, sizeof nb, _("整個網路的安全：%c（%d 分）%s　評估時間 %s"), ng, ns, nbad ? _("，有高風險項目") : "", nt);
			txt(cr, x + 24, y + 22, 14, 1, nc, nb);
			txt(cr, x + 24, y + 42, 11.5, 0, P.dim, _("這是整個網路的狀態，不是這台電腦（上面是這台電腦）。由「網路探索」評估。"));
			if (pm_have("pomelo-netscan")) { const char *l = _("開啟網路探索"); double bw2 = btn_w(cr, l); if (button(cr, x + w - bw2 - 16, y + 10, bw2, 34, l, B_NORMAL)) pm_spawn("pomelo-netscan"); }
			y += 68;
		}
	}
	/* 分頁 */
	static const char *sl[5];
	for (int i = 0; i < 5; i++) sl[i] = _(sec_sub_names[i]);
	if (segment(cr, x, y, 34, sl, 5, &sec_sub, 0)) { sec_scroll = 0; pm_ui_redraw(U); }
	y += 50;
	double yy = y - sec_scroll;
	cairo_save(cr);
	cairo_rectangle(cr, cx, y - 6, cw, H_ - y + 6);
	cairo_clip(cr);
	clip_top_ = y - 6;
	switch (sec_sub) {
	case 0: sec_sub_list(cr, x, w, &yy); break;
	case 1: sec_sub_net(cr, x, w, &yy); break;
	case 2: sec_sub_login(cr, x, w, &yy); break;
	case 3: sec_sub_fw(cr, x, w, &yy); break;
	default: sec_sub_cfg(cr, x, w, &yy); break;
	}
	cairo_restore(cr);
	clip_top_ = 0;
	sec_content_h = (int)(yy + sec_scroll - y) + 20;
	scroll_apply(&sec_scroll, sec_content_h, H_ - (int)(y - top) - 8, cx + cw, y);
}
