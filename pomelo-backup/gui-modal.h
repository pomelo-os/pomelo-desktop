/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-modal.h — 共用的對話框：訊息、確認、資料夾選擇、密碼 */
enum { M_NONE, M_MSG, M_CONFIRM, M_FOLDER, M_PASS, M_RPREV, M_DELPLAN, M_VERIFY, M_BUSY };
static int modal;
static void modal_frame(cairo_t *cr, double w, double h, const char *title, double *ox, double *oy, double *ow, double *oh)
{
	box(cr, 0, 0, W_, H_, 0, 0x000000, 0.5);
	if (w > W_ - 40) w = W_ - 40;
	if (h > H_ - 40) h = H_ - 40;
	double x = (W_ - w) / 2, y = (H_ - h) / 2;
	card(cr, x, y, w, h);
	txt(cr, x + 26, y + 32, 17, 1, P.text, title);
	*ox = x; *oy = y; *ow = w; *oh = h;
}
static char msg_title[120], msg_text[2400];
static void open_msg(const char *t, const char *m) { bk_cpy(msg_title, sizeof msg_title, t); bk_cpy(msg_text, sizeof msg_text, m); modal = M_MSG; }
static void modal_msg(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 580, 320, msg_title, &x, &y, &w, &h);
	modal_open = 0;
	para(cr, x + 26, y + 56, w - 52, 13.5, P.text, 21, msg_text, 1);
	if (button(cr, x + w - 26 - 100, y + h - 56, 100, 36, _("好"), B_PRIMARY) || U->key == XK_Escape || U->key == XK_Return) modal = M_NONE;
	modal_open = 1;
}
/* 確認對話框：fn(argi) 在按下確定時呼叫 */
static struct { char title[120], text[1800], ok[40]; int danger, argi; void (*fn)(int); } CF;
static void open_confirm(const char *title, const char *text, const char *ok, int danger, void (*fn)(int), int argi)
{
	bk_cpy(CF.title, sizeof CF.title, title); bk_cpy(CF.text, sizeof CF.text, text); bk_cpy(CF.ok, sizeof CF.ok, ok);
	CF.danger = danger; CF.fn = fn; CF.argi = argi; modal = M_CONFIRM;
}
static void modal_confirm(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 600, 330, CF.title, &x, &y, &w, &h);
	modal_open = 0;
	para(cr, x + 26, y + 56, w - 52, 13.5, P.text, 21, CF.text, 1);
	double bw = btn_w(cr, CF.ok) + 24;
	if (bw < 110) bw = 110;
	if (button(cr, x + w - 26 - bw, y + h - 56, bw, 36, CF.ok, CF.danger ? B_DANGER : B_PRIMARY)) { modal = M_NONE; if (CF.fn) CF.fn(CF.argi); }
	else if (button(cr, x + w - 26 - bw - 100, y + h - 56, 90, 36, _("取消"), B_NORMAL) || U->key == XK_Escape) modal = M_NONE;
	modal_open = 1;
}
/* ---- 資料夾選擇器：只列資料夾；用在新增要備份的資料夾、自訂備份位置、還原到哪裡 ---- */
enum { FT_CUSTOM_SRC, FT_CUSTOM_DEST, FT_RESTORE_TO };
static struct { char cur[BK_PATH]; BkEntry *e; int n, target; double scroll; int hidden; } FC;
static void folder_chosen(int target, const char *path);
static void fc_load(const char *dir)
{
	free(FC.e); FC.e = NULL; FC.n = 0; FC.scroll = 0;
	bk_cpy(FC.cur, sizeof FC.cur, dir);
	DIR *D = opendir(dir);
	if (!D) return;
	struct dirent *de; int cap = 0;
	while ((de = readdir(D))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		if (de->d_name[0] == '.' && !FC.hidden) continue;
		struct stat st; char f[BK_PATH * 2];
		snprintf(f, sizeof f, "%s/%s", dir, de->d_name);
		if (stat(f, &st) || !S_ISDIR(st.st_mode)) continue;
		if (FC.n == cap) { cap = cap ? cap * 2 : 64; FC.e = realloc(FC.e, (size_t)cap * sizeof *FC.e); }
		memset(&FC.e[FC.n], 0, sizeof FC.e[0]);
		bk_cpy(FC.e[FC.n].name, sizeof FC.e[0].name, de->d_name); FC.e[FC.n].isdir = 1;
		FC.n++;
	}
	closedir(D);
	for (int i = 1; i < FC.n; i++) { BkEntry v = FC.e[i]; int j = i - 1; while (j >= 0 && strcasecmp(FC.e[j].name, v.name) > 0) { FC.e[j + 1] = FC.e[j]; j--; } FC.e[j + 1] = v; }
}
static void open_folder(int target, const char *start)
{
	FC.target = target;
	fc_load(start && bk_is_dir(start) ? start : bk_home());
	modal = M_FOLDER;
}
static void modal_folder(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 640, 540, _("選擇資料夾"), &x, &y, &w, &h);
	modal_open = 0;
	/* 目前位置與上一層 */
	if (button(cr, x + 26, y + 52, 70, 32, _("↑ 上一層"), B_NORMAL)) { char p[BK_PATH]; bk_cpy(p, sizeof p, FC.cur); char *sl = strrchr(p, '/'); if (sl && sl != p) *sl = 0; else bk_cpy(p, sizeof p, "/"); fc_load(p); }
	if (button(cr, x + 104, y + 52, 90, 32, _("家目錄"), B_NORMAL)) fc_load(bk_home());
	txte(cr, x + 206, y + 68, w - 240, 12.5, 0, P.dim, FC.cur);
	double ly = y + 96, lh = h - 96 - 70;
	box(cr, x + 26, ly, w - 52, lh, 8, P.bg, 1);
	cairo_save(cr); cairo_rectangle(cr, x + 26, ly, w - 52, lh); cairo_clip(cr);
	double ct = clip_top_, cb = clip_bot_; clip_top_ = ly; clip_bot_ = ly + lh;
	if (inside(x + 26, ly, w - 52, lh)) { FC.scroll += wheel_ * 34; }
	double maxs = FC.n * 30.0 - lh; if (maxs < 0) maxs = 0; if (FC.scroll < 0) FC.scroll = 0; if (FC.scroll > maxs) FC.scroll = maxs;
	for (int i = 0; i < FC.n; i++) {
		double ry = ly + i * 30 - FC.scroll;
		if (ry + 30 < ly || ry > ly + lh) continue;
		if (hov(x + 26, ry, w - 52, 30)) box(cr, x + 30, ry + 1, w - 60, 28, 6, P.hover, 1);
		ico_folder(cr, x + 40, ry + 15, P.warn);
		txte(cr, x + 66, ry + 15, w - 120, 13.5, 0, P.text, FC.e[i].name);
		if (clk(x + 26, ry, w - 52, 30)) { char p[BK_PATH * 2]; snprintf(p, sizeof p, "%s%s%s", FC.cur, strcmp(FC.cur, "/") ? "/" : "", FC.e[i].name); fc_load(p); break; }
	}
	if (!FC.n) txt(cr, x + 44, ly + 30, 13, 0, P.dim, _("（這裡沒有其他資料夾）"));
	clip_top_ = ct; clip_bot_ = cb;
	cairo_restore(cr);
	checkbox(cr, x + 26, y + h - 34, _("顯示隱藏的資料夾"), &FC.hidden, 240);
	if (button(cr, x + w - 26 - 160, y + h - 56, 160, 36, _("選擇這個資料夾"), B_PRIMARY)) { modal = M_NONE; folder_chosen(FC.target, FC.cur); }
	else if (button(cr, x + w - 26 - 160 - 100, y + h - 56, 90, 36, _("取消"), B_NORMAL) || U->key == XK_Escape) modal = M_NONE;
	modal_open = 1;
}
/* ---- 密碼（加密備份：只存在記憶體，不寫入任何檔案） ---- */
static char pass_buf[160];
static int pass_ret;
static void (*pass_fn)(const char *pass, int arg);
static char pass_title[120], pass_hint[300];
static void open_pass(const char *title, const char *hint, void (*fn)(const char *, int), int arg)
{
	pass_buf[0] = 0; bk_cpy(pass_title, sizeof pass_title, title); bk_cpy(pass_hint, sizeof pass_hint, hint); pass_fn = fn; pass_ret = arg; modal = M_PASS; focus_id = 700;
}
static void modal_pass(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 560, 300, pass_title, &x, &y, &w, &h);
	modal_open = 0;
	para(cr, x + 26, y + 52, w - 52, 13, P.dim, 20, pass_hint, 1);
	/* 輸入框顯示成圓點 */
	char real[160]; bk_cpy(real, sizeof real, pass_buf);
	int ch = input(cr, x + 26, y + 150, w - 52, 38, pass_buf, sizeof pass_buf, 700, _("輸入密碼"), 0);
	(void)ch; (void)real;
	size_t n = 0; for (const char *p = pass_buf; *p; p++) if (((unsigned char)*p & 0xC0) != 0x80) n++;
	if (n) { box(cr, x + 27, y + 151, w - 54, 36, 7, P.card, 1); for (size_t i = 0; i < n && i < 40; i++) { cairo_new_path(cr); fillc(cr, P.text, 1); cairo_arc(cr, x + 40 + i * 12, y + 169, 3.5, 0, 7); cairo_fill(cr); } }
	if ((button(cr, x + w - 26 - 110, y + h - 56, 110, 36, _("確定"), B_PRIMARY) || U->key == XK_Return) && pass_buf[0]) { char p[160]; bk_cpy(p, sizeof p, pass_buf); pass_buf[0] = 0; modal = M_NONE; if (pass_fn) pass_fn(p, pass_ret); memset(p, 0, sizeof p); }
	else if (button(cr, x + w - 26 - 110 - 100, y + h - 56, 90, 36, _("取消"), B_NORMAL) || U->key == XK_Escape) { pass_buf[0] = 0; modal = M_NONE; }
	modal_open = 1;
}
/* ---- 背景工作：驗證、還原預估、還原、刪除備份資料（不卡畫面，可取消） ---- */
enum { J_NONE, J_VERIFY, J_RDRY, J_RUN, J_DELDATA };
typedef struct {
	pthread_t th; volatile int running, done, cancel;
	int kind, full, policy, has_to, rc;
	BkPlan plan; char snap[48];
	char items[48][BK_PATH]; int nitems; char to[BK_PATH];
	BkRestore rr; BkVerify vv;
	char text[2000];
} Job;
static Job J;
static void *job_main(void *a)
{
	(void)a;
	if (J.kind == J_VERIFY) {
		bk_verify(&J.plan, J.snap, J.full, &J.vv);
		BkResult r; memset(&r, 0, sizeof r); r.start = r.end = bk_now(); r.status = J.vv.mismatch ? 1 : 0; snprintf(r.msg, sizeof r.msg, "%s", J.vv.msg); bk_cpy(r.snap, sizeof r.snap, J.snap);
		bk_log_append(J.plan.id, &r, "verify");
		snprintf(J.text, sizeof J.text, "%s", J.vv.msg);
		for (int i = 0; i < J.vv.nfirst; i++) { size_t l = strlen(J.text); snprintf(J.text + l, sizeof J.text - l, "\n  %s", J.vv.first[i]); }
	} else if (J.kind == J_RDRY || J.kind == J_RUN) {
		const char *it[48];
		for (int i = 0; i < J.nitems; i++) it[i] = J.items[i];
		memset(&J.rr, 0, sizeof J.rr);
		J.rr.policy = J.policy; J.rr.dry = J.kind == J_RDRY; J.rr.cancel = &J.cancel;
		J.rc = bk_restore(&J.plan, J.snap, it, J.nitems, J.has_to ? J.to : NULL, &J.rr);
		if (J.kind == J_RUN) {
			BkResult r; memset(&r, 0, sizeof r); r.start = r.end = bk_now(); r.status = J.rc ? 2 : J.rr.skipped ? 1 : 0; r.files = J.rr.copied; r.bytes = J.rr.bytes; r.skipped = (int)J.rr.skipped; bk_cpy(r.snap, sizeof r.snap, J.snap);
			snprintf(r.msg, sizeof r.msg, _("還原：複製 %ld 個檔案，略過 %ld 個，失敗 %ld 個%s%s"), J.rr.copied, J.rr.skipped, J.rr.failed, J.rr.first_err[0] ? "；" : "", J.rr.first_err);
			bk_log_append(J.plan.id, &r, "restore");
		}
	} else if (J.kind == J_DELDATA) {
		BkSnap *sn; int n = bk_snap_list(&J.plan, &sn), del = 0;
		for (int i = 0; i < n && !J.cancel; i++) if (sn[i].ok) { if (bk_delete_snapshot(&J.plan, sn[i].name, NULL, 0) == 0) del++; }
		free(sn);
		char root[BK_PATH], f[BK_PATH + 32];
		if (!bk_plan_root(&J.plan, root, sizeof root)) {
			snprintf(f, sizeof f, "%s/latest", root); unlink(f);
			snprintf(f, sizeof f, "%s/.pomelo-plan", root);
			DIR *D = opendir(root); int left = 0; struct dirent *e;
			while (D && (e = readdir(D))) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && strcmp(e->d_name, ".pomelo-plan")) left = 1;
			if (D) closedir(D);
			if (!left) { unlink(f); rmdir(root); }
		}
		snprintf(J.text, sizeof J.text, _("已刪除 %d 份快照"), del);
	}
	__atomic_store_n(&J.done, 1, __ATOMIC_RELEASE);
	return NULL;
}
static void job_start(int kind)
{
	if (J.running) return;
	J.kind = kind; J.done = 0; J.cancel = 0; J.running = 1; J.text[0] = 0;
	if (pthread_create(&J.th, NULL, job_main, NULL)) { J.running = 0; open_msg(_("無法開始"), _("無法建立背景工作。")); return; }
	modal = M_BUSY;
}
static void modal_busy_draw(cairo_t *cr)
{
	double x, y, w, h;
	const char *t = J.kind == J_VERIFY ? _("正在驗證…") : J.kind == J_RDRY ? _("正在計算要還原的內容…") : J.kind == J_RUN ? _("正在還原…") : _("正在刪除…");
	modal_frame(cr, 460, 210, t, &x, &y, &w, &h);
	modal_open = 0;
	double ph = fmod(frames * 0.12, 1.0);
	box(cr, x + 26, y + 80, w - 52, 8, 4, P.dark ? 0x3a3a3d : 0xe8e8ec, 1);
	box(cr, x + 26 + (w - 52 - 120) * fabs(2 * ph - 1), y + 80, 120, 8, 4, P.accent, 1);
	txt(cr, x + 26, y + 112, 12.5, 0, P.dim, _("可以取消；已經還原的檔案不會被刪除"));
	if (button(cr, x + w - 26 - 100, y + h - 56, 100, 36, _("取消"), B_NORMAL)) J.cancel = 1;
	modal_open = 1;
}
