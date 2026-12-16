/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-restore.h — 還原頁（時間軸、檔案樹、誤刪救援）、紀錄頁、設定頁、背景工作的收尾、其餘對話框 */
static struct {
	int have; BkPlan plan; int pi;
	BkSnap *sn; int nsn, sel, tl_off;
	char rel[BK_PATH]; BkEntry *ents; int nent; int *view, nview; char search[64], search_old[64]; double scroll;
	char picks[48][BK_PATH]; int npick;
	int to_other; char to[BK_PATH]; int whole, ackwhole;
	int versions; char vfile[BK_PATH]; char vers[64][48]; BkEntry vents[64]; int nv;
	long load_ms; int ctx;
} R;
static void restore_free(void) { free(R.sn); free(R.ents); free(R.view); R.sn = NULL; R.ents = NULL; R.view = NULL; R.nsn = R.nent = R.nview = 0; }
static void restore_dir(const char *rel)
{
	struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
	free(R.ents); free(R.view); R.ents = NULL; R.view = NULL; R.nent = R.nview = 0; R.scroll = 0;
	bk_cpy(R.rel, sizeof R.rel, rel);
	if (R.sel >= 0 && R.sel < R.nsn && !R.sn[R.sel].archive) bk_snap_readdir(&R.plan, R.sn[R.sel].name, rel, &R.ents, &R.nent);
	R.view = malloc(sizeof(int) * (size_t)(R.nent + 1));
	for (int i = 0; i < R.nent; i++) R.view[i] = i;
	R.nview = R.nent; R.search[0] = R.search_old[0] = 0;
	clock_gettime(CLOCK_MONOTONIC, &b);
	R.load_ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
}
static void restore_filter(void)
{
	R.nview = 0;
	for (int i = 0; i < R.nent; i++) if (!R.search[0] || strcasestr(R.ents[i].name, R.search)) R.view[R.nview++] = i;
	R.scroll = 0;
}
static void restore_pick_snap(int i)
{
	R.sel = i; R.npick = 0; R.rel[0] = 0;
	restore_dir("");
}
static int restore_load_plan(const char *id)
{
	restore_free();
	R.have = 0; R.versions = 0; R.npick = 0;
	char err[200];
	if (bk_plan_load(id, &R.plan, err, sizeof err)) return -1;
	R.have = 1;
	R.nsn = bk_snap_list(&R.plan, &R.sn);
	R.sel = -1;
	for (int i = 0; i < R.nsn; i++) if (R.sn[i].ok) { R.sel = i; break; }
	R.tl_off = 0;
	snprintf(R.to, sizeof R.to, "%s/%s/%s", bk_home(), "還原的檔案", R.sel >= 0 ? R.sn[R.sel].name : "");
	R.to_other = 0;
	restore_pick_snap(R.sel);
	return 0;
}
static void restore_open_plan(const char *id) { tab = T_RESTORE; if (wiz_open) wiz_close(); restore_load_plan(id); }
static void restore_open_file(const char *path)
{
	/* 誤刪救援：找出涵蓋這個檔案的計畫，列出每個快照裡這個檔案的版本 */
	char (*ids)[40] = malloc(64 * 40);
	int n = bk_plan_list(ids, 64);
	for (int i = 0; i < n; i++) {
		BkPlan p;
		if (bk_plan_load(ids[i], &p, NULL, 0)) continue;
		int covered = 0; for (int s = 0; s < p.nsrc; s++) if (bk_path_within(path, p.src[s])) covered = 1;
		if (!covered) continue;
		if (restore_load_plan(ids[i])) continue;
		R.nv = bk_snap_find(&R.plan, path, R.vers, R.vents, 64);
		R.versions = 1; bk_cpy(R.vfile, sizeof R.vfile, path);
		break;
	}
	free(ids);
}
static void picks_toggle(const char *rel)
{
	for (int i = 0; i < R.npick; i++) if (!strcmp(R.picks[i], rel)) { for (int k = i; k < R.npick - 1; k++) bk_cpy(R.picks[k], BK_PATH, R.picks[k + 1]); R.npick--; return; }
	if (R.npick < 48) bk_cpy(R.picks[R.npick++], BK_PATH, rel); else toast("%s", _("一次最多選 48 項；可以改選上一層的資料夾"));
}
static int picked(const char *rel) { for (int i = 0; i < R.npick; i++) if (!strcmp(R.picks[i], rel)) return 1; return 0; }
static void restore_job(const char *snap, const char *const *items, int n, int whole)
{
	if (J.running) return;
	J.plan = R.plan; bk_cpy(J.snap, sizeof J.snap, snap); J.nitems = 0;
	for (int i = 0; i < n && i < 48; i++) bk_cpy(J.items[J.nitems++], BK_PATH, items[i]);
	J.has_to = R.to_other; bk_cpy(J.to, sizeof J.to, R.to); J.policy = BK_CF_SKIP;
	R.whole = whole; R.ackwhole = 0;
	job_start(J_RDRY);
}
static void restore_selected(void)
{
	if (R.sel < 0) return;
	const char *it[48]; for (int i = 0; i < R.npick; i++) it[i] = R.picks[i];
	restore_job(R.sn[R.sel].name, it, R.npick, 0);
}
static void restore_whole(void)
{
	if (R.sel < 0) return;
	static char labs[BK_MAXSRC][BK_PATH]; const char *it[BK_MAXSRC]; int n = 0;
	BkSnap s = R.sn[R.sel];
	if (s.archive) { for (int i = 0; i < s.nsrc && n < BK_MAXSRC; i++) { bk_cpy(labs[n], BK_PATH, s.orig[i] + 1); it[n] = labs[n]; n++; } }
	else for (int i = 0; i < s.nsrc && n < BK_MAXSRC; i++) { bk_cpy(labs[n], BK_PATH, s.label[i]); it[n] = labs[n]; n++; }
	restore_job(s.name, it, n, 1);
}
static void snap_do_delete(int idx) { char err[200]; if (idx >= 0 && idx < R.nsn && bk_delete_snapshot(&R.plan, R.sn[idx].name, err, sizeof err) == 0) { toast("%s", _("已刪除這份快照")); restore_load_plan(R.plan.id); reload_start(); } else open_msg(_("無法刪除"), err); }
static void ctx_snap_restore(const Arg *a) { (void)a; R.sel = R.ctx; restore_pick_snap(R.ctx); restore_whole(); }
static void ctx_snap_open(const Arg *a) { (void)a; char root[BK_PATH], p[BK_PATH * 2]; if (!bk_plan_root(&R.plan, root, sizeof root)) { snprintf(p, sizeof p, "%s/%s", root, R.sn[R.ctx].name); open_dir(R.sn[R.ctx].archive ? root : p); } }
static void ctx_snap_verify(const Arg *a) { if (J.running) return; J.plan = R.plan; bk_cpy(J.snap, sizeof J.snap, R.sn[R.ctx].name); J.full = a->i; job_start(J_VERIFY); }
static void ctx_snap_delete(const Arg *a) { (void)a; open_confirm(_("刪除這份快照？"), _("只會刪除這一份由 Pomelo 備份建立的快照；其他日期的快照不受影響（共用的檔案仍然保留在其他快照裡）。\n\n刪除後無法復原。"), _("刪除快照"), 1, snap_do_delete, R.ctx); }
static void snap_menu(int idx)
{
	static MenuItem m[6];
	R.ctx = idx;
	m[0] = (MenuItem){ _("還原整份快照…"), ctx_snap_restore, { 0 } };
	m[1] = (MenuItem){ _("在檔案管理員開啟"), ctx_snap_open, { 0 } };
	m[2] = (MenuItem){ _("驗證（快速）"), ctx_snap_verify, { .i = 0 } };
	m[3] = (MenuItem){ _("完整驗證（比對每個檔案）"), ctx_snap_verify, { .i = 1 } };
	m[4] = (MenuItem){ _("刪除此快照…"), ctx_snap_delete, { 0 } };
	U->mx = rc_x + 22; U->my = rc_y + 12; pm_ui_menu(U, m, 5);
}
static const char *snap_label(const BkSnap *s) { static char b[4][64]; static int k; char *o = b[k++ & 3]; bk_fmt_date(s->t, o, 64); return o; }
static void page_restore(cairo_t *cr, double cx, double cw)
{
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 26;
	txt(cr, x, y + 14, 24, 1, P.text, _("還原"));
	y += 52;
	if (!have_data) { txt(cr, x, y + 20, 14, 0, P.dim, _("載入中…")); return; }
	if (!DT.np) {
		card(cr, x, y, w, 150);
		txt(cr, x + 28, y + 40, 16, 1, P.text, _("還沒有備份計畫"));
		txt(cr, x + 28, y + 68, 13, 0, P.dim, _("設定備份並做過一次之後，就能在這裡挑日期、挑檔案還原。"));
		if (button(cr, x + 28, y + 92, 140, 38, _("設定備份"), B_PRIMARY)) wiz_open_new();
		return;
	}
	if (!R.have) { restore_load_plan(DT.ps[0].plan.id); }
	/* 計畫 */
	double px = x;
	for (int i = 0; i < DT.np; i++) {
		pm_font(cr, 13, 0);
		double bw = pm_textw(cr, DT.ps[i].plan.name) + 28;
		int sel = R.have && !strcmp(R.plan.id, DT.ps[i].plan.id);
		if (button(cr, px, y, bw, 32, DT.ps[i].plan.name, sel ? B_PRIMARY : B_NORMAL) && !sel) restore_load_plan(DT.ps[i].plan.id);
		px += bw + 8;
	}
	y += 46;
	if (!R.have) return;
	if (R.nsn == 0 || R.sel < 0) {
		card(cr, x, y, w, 120);
		txt(cr, x + 28, y + 44, 15, 1, P.text, _("這個計畫還沒有備份"));
		txt(cr, x + 28, y + 72, 13, 0, P.dim, _("到備份頁按「立即備份」做第一次備份，或檢查備份位置有沒有接上。"));
		return;
	}
	/* ---- 版本模式（誤刪救援） ---- */
	if (R.versions) {
		txte(cr, x, y + 12, w, 15, 1, P.text, R.vfile);
		txt(cr, x, y + 36, 13, 0, P.dim, R.nv ? _("這個檔案在以下的備份裡有舊版本。挑一個還原，現在的檔案不會被蓋掉（會另存成帶時間的副本）。") : _("備份裡找不到這個檔案的舊版本。"));
		y += 60;
		for (int i = 0; i < R.nv; i++) {
			card(cr, x, y, w, 56);
			char d[64], b[200], t[64]; time_t tt; bk_snap_name_parse(R.vers[i], &tt); bk_fmt_date(tt, d, sizeof d); bk_fmt_date(R.vents[i].mtime, t, sizeof t);
			txt(cr, x + 20, y + 22, 14, 1, P.text, d);
			snprintf(b, sizeof b, _("大小 %s　修改時間 %s"), fmt_bytes(R.vents[i].size), t);
			txte(cr, x + 20, y + 42, w - 360, 12.5, 0, P.dim, b);
			if (button(cr, x + w - 20 - 150, y + 12, 150, 32, _("還原這個版本"), B_PRIMARY)) {
				char rel[BK_PATH]; BkSnap *s = NULL; for (int k = 0; k < R.nsn; k++) if (!strcmp(R.sn[k].name, R.vers[i])) s = &R.sn[k];
				if (s && !bk_snap_abs_to_rel(s, R.vfile, rel, sizeof rel)) { const char *it[1] = { rel }; R.to_other = 0; restore_job(s->name, it, 1, 0); J.policy = BK_CF_BOTH; }
			}
			y += 64;
		}
		if (button(cr, x, y + 8, 200, 34, _("瀏覽整份備份…"), B_NORMAL)) R.versions = 0;
		return;
	}
	/* ---- 時間軸 ---- */
	double th = 128;
	card(cr, x, y, w, th);
	txt(cr, x + 20, y + 24, 14, 1, P.text, _("選一個日期"));
	int maxdots = (int)((w - 120) / 40);
	if (maxdots > R.nsn) maxdots = R.nsn;
	int first = R.tl_off; if (first > R.nsn - maxdots) first = R.nsn - maxdots; if (first < 0) first = 0;
	R.tl_off = first;
	double lx = x + 60, ly = y + 62;
	fillc(cr, P.line, 1); cairo_rectangle(cr, lx, ly - 1, maxdots * 40, 2); cairo_fill(cr);
	/* 由舊到新，新的在右邊 */
	for (int k = 0; k < maxdots; k++) {
		int idx = first + (maxdots - 1 - k);
		const BkSnap *s = &R.sn[idx];
		double dx = lx + 20 + k * 40;
		unsigned col = !s->ok ? P.bad : s->status ? P.warn : P.good;
		int sel = idx == R.sel;
		if (sel) { box(cr, dx - 11, ly - 11, 22, 22, 11, P.accent, 0.25); }
		cairo_new_path(cr); fillc(cr, col, 1); cairo_arc(cr, dx, ly, sel ? 7 : 5, 0, 7); cairo_fill(cr);
		if (sel) { cairo_new_path(cr); cairo_set_line_width(cr, 2); fillc(cr, P.accent, 1); cairo_arc(cr, dx, ly, 9, 0, 7); cairo_stroke(cr); }
		{ struct tm tm; localtime_r(&s->t, &tm); char dl[16]; strftime(dl, sizeof dl, "%m/%d", &tm); txtc(cr, dx, ly + 22, 11, sel, sel ? P.text : P.dim, dl); }
		if (clk(dx - 18, ly - 14, 36, 44) && s->ok) restore_pick_snap(idx);
		if (rc_in(dx - 18, ly - 14, 36, 44)) { snap_menu(idx); }
	}
	if (first + maxdots < R.nsn && button(cr, x + 14, ly - 14, 36, 28, "‹", B_GHOST)) R.tl_off += 8;
	if (first > 0 && button(cr, x + w - 56, ly - 14, 36, 28, "›", B_GHOST)) R.tl_off -= 8;
	if (R.sel >= 0) {
		const BkSnap *s = &R.sn[R.sel];
		char b[300]; snprintf(b, sizeof b, _("%s　%s　%ld 個檔案　%s"), snap_label(s), s->status ? _("有警告") : _("成功"), s->files, fmt_bytes(s->bytes));
		txte(cr, x + 20, y + th - 16, w - 40, 12.5, 0, P.dim, b);
	}
	y += th + 14;
	/* ---- 檔案瀏覽 ---- */
	const BkSnap *cs = &R.sn[R.sel];
	double ah = 126;
	double lh = H_ - y - ah - 28;
	if (lh < 160) lh = 160;
	card(cr, x, y, w, lh);
	/* 麵包屑與搜尋 */
	if (cs->archive) {
		para(cr, x + 24, y + 30, w - 48, 13.5, P.text, 21, _("這份是「封存檔」（tar 壓縮檔）：不能逐一瀏覽，但可以還原整份，或在終端機用 pomelo-backup --restore 指定路徑。\n還原整份時會依照上面的衝突規則處理，不會蓋掉現有的檔案。"), 1);
	} else {
		if (R.rel[0] && button(cr, x + 14, y + 10, 80, 30, _("‹ 上一層"), B_NORMAL)) { char p[BK_PATH]; bk_cpy(p, sizeof p, R.rel); char *sl = strrchr(p, '/'); if (sl) *sl = 0; else p[0] = 0; restore_dir(p); }
		char crumb[BK_PATH + 40]; snprintf(crumb, sizeof crumb, "%s/%s", _("備份內容"), R.rel);
		txte(cr, x + (R.rel[0] ? 104 : 20), y + 25, w - 420, 13, 1, P.text, R.rel[0] ? R.rel : _("備份內容"));
		if (input(cr, x + w - 260, y + 10, 244, 30, R.search, sizeof R.search, 830, _("搜尋這個資料夾的檔名"), 0) || strcmp(R.search, R.search_old)) { bk_cpy(R.search_old, sizeof R.search_old, R.search); restore_filter(); }
		/* 清單（虛擬捲動：只畫看得到的列） */
		double ly = y + 50, lh2 = lh - 50 - 36, rh = 30;
		box(cr, x + 1, ly, w - 2, lh2, 0, P.bg, 0.5);
		cairo_save(cr); cairo_rectangle(cr, x + 1, ly, w - 2, lh2); cairo_clip(cr);
		double ct = clip_top_, cb = clip_bot_; clip_top_ = ly; clip_bot_ = ly + lh2;
		if (inside(x, ly, w, lh2) && !modal_open) R.scroll += wheel_ * 60;
		double maxs = R.nview * rh - lh2; if (maxs < 0) maxs = 0; if (R.scroll < 0) R.scroll = 0; if (R.scroll > maxs) R.scroll = maxs;
		int i0 = (int)(R.scroll / rh), i1 = i0 + (int)(lh2 / rh) + 2;
		for (int vi = i0; vi < i1 && vi < R.nview; vi++) {
			const BkEntry *e = &R.ents[R.view[vi]];
			double ry = ly + vi * rh - R.scroll;
			char rel[BK_PATH * 2]; snprintf(rel, sizeof rel, "%s%s%s", R.rel, R.rel[0] ? "/" : "", e->name);
			int pk = picked(rel);
			if (hov(x, ry, w, rh)) box(cr, x + 4, ry + 1, w - 8, rh - 2, 6, P.hover, 1);
			if (pk) box(cr, x + 4, ry + 1, w - 8, rh - 2, 6, P.accent, 0.14);
			int pv = pk;
			if (checkbox(cr, x + 16, ry + rh / 2, "", &pv, 24)) picks_toggle(rel);
			if (e->isdir) ico_folder(cr, x + 48, ry + rh / 2, P.warn); else ico_file(cr, x + 48, ry + rh / 2, P.dim);
			txte(cr, x + 74, ry + rh / 2, w - 300, 13.5, e->isdir, P.text, e->name);
			if (!e->isdir) txtr(cr, x + w - 170, ry + rh / 2, 12.5, 0, P.dim, fmt_bytes(e->size));
			char d[40]; bk_fmt_date(e->mtime, d, sizeof d);
			txtr(cr, x + w - 20, ry + rh / 2, 12.5, 0, P.dim, d);
			if (e->isdir && clk(x + 70, ry, w - 300, rh)) { restore_dir(rel); break; }
			else if (!e->isdir && clk(x + 70, ry, w - 300, rh)) picks_toggle(rel);
		}
		if (!R.nview) txt(cr, x + 24, ly + 30, 13, 0, P.dim, R.nent ? _("沒有符合的檔名") : _("這個資料夾是空的"));
		clip_top_ = ct; clip_bot_ = cb;
		cairo_restore(cr);
		char b[200]; snprintf(b, sizeof b, _("%d 項　（載入 %ld 毫秒）"), R.nent, R.load_ms);
		txt(cr, x + 20, y + lh - 18, 12, 0, P.dim, b);
	}
	y += lh + 14;
	/* ---- 還原動作 ---- */
	card(cr, x, y, w, ah);
	txt(cr, x + 20, y + 26, 14, 1, P.text, _("還原到"));
	static const char *const to_names[2] = { N_("原位置（不會蓋掉現有檔案）"), N_("另一個資料夾") };
	int ts = R.to_other; if (segment(cr, x + 90, y + 10, 32, to_names, 2, &ts)) R.to_other = ts;
	if (R.to_other) { txte(cr, x + 20, y + 62, w - 200, 12.5, 0, P.dim, R.to); if (button(cr, x + w - 20 - 100, y + 48, 100, 30, _("變更…"), B_NORMAL)) open_folder(FT_RESTORE_TO, bk_home()); }
	else txte(cr, x + 20, y + 62, w - 40, 12.5, 0, P.dim, _("同名的檔案預設保留現有的；預覽時可以改成「用備份覆蓋」（現有的先移到「還原前備份」）或「兩者都保留」。"));
	double by = y + ah - 44;
	char l[100]; snprintf(l, sizeof l, _("還原所選的 %d 項…"), R.npick);
	if (R.npick && !cs->archive) { double bw = btn_w(cr, l) + 20; if (button(cr, x + w - 20 - bw, by, bw, 34, l, B_PRIMARY)) restore_selected(); }
	else if (!cs->archive) txt(cr, x + w - 20 - 220, by + 17, 12.5, 0, P.dim, _("在清單勾選要還原的檔案或資料夾"));
	if (button(cr, x + 20, by, 230, 34, _("還原整份快照…"), B_NORMAL)) restore_whole();
	if (cs->ok && button(cr, x + 262, by, 130, 34, _("開啟資料夾"), B_GHOST)) { Arg a0 = { 0 }; R.ctx = R.sel; ctx_snap_open(&a0); }
}
/* ---------------------------------------------------------------- 紀錄頁 */
typedef struct { BkResult r; char kind[12]; time_t ts; char plan[40], name[96]; } LgE;
static LgE *LG; static int nLG, lg_filter = -1, lg_open = -1, lg_loaded;
static void lg_load(void)
{
	free(LG); LG = NULL; nLG = 0;
	int cap = 0;
	for (int i = 0; i < DT.np; i++) {
		BkResult *rs = malloc(sizeof(BkResult) * 80); char (*kd)[12] = malloc(80 * 12); time_t *ts = malloc(sizeof(time_t) * 80);
		int n = bk_log_read(DT.ps[i].plan.id, rs, kd, ts, 80);
		for (int k = 0; k < n; k++) {
			if (nLG == cap) { cap = cap ? cap * 2 : 128; LG = realloc(LG, (size_t)cap * sizeof *LG); }
			LgE *e = &LG[nLG++]; e->r = rs[k]; bk_cpy(e->kind, sizeof e->kind, kd[k]); e->ts = ts[k]; bk_cpy(e->plan, sizeof e->plan, DT.ps[i].plan.id); bk_cpy(e->name, sizeof e->name, DT.ps[i].plan.name);
		}
		free(rs); free(kd); free(ts);
	}
	for (int i = 1; i < nLG; i++) { LgE v = LG[i]; int j = i - 1; while (j >= 0 && LG[j].ts < v.ts) { LG[j + 1] = LG[j]; j--; } LG[j + 1] = v; }
	lg_loaded = 1; lg_open = -1;
}
static void log_open_plan(const char *id) { tab = T_LOG; lg_filter = -1; for (int i = 0; i < DT.np; i++) if (!strcmp(DT.ps[i].plan.id, id)) lg_filter = i; lg_loaded = 0; }
static const char *kind_name(const char *k) { return !strcmp(k, "verify") ? _("驗證") : !strcmp(k, "restore") ? _("還原") : !strcmp(k, "skip") ? _("略過") : _("備份"); }
static double page_log(cairo_t *cr, double cx, double cw)
{
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 26;
	txt(cr, x, y + 14, 24, 1, P.text, _("紀錄"));
	y += 52;
	if (!have_data) return y;
	if (!lg_loaded) lg_load();
	double px = x;
	if (button(cr, px, y, 80, 32, _("全部"), lg_filter < 0 ? B_PRIMARY : B_NORMAL)) { lg_filter = -1; lg_open = -1; }
	px += 88;
	for (int i = 0; i < DT.np; i++) { pm_font(cr, 13, 0); double bw = pm_textw(cr, DT.ps[i].plan.name) + 28; if (button(cr, px, y, bw, 32, DT.ps[i].plan.name, lg_filter == i ? B_PRIMARY : B_NORMAL)) { lg_filter = i; lg_open = -1; } px += bw + 8; }
	y += 46;
	int shown = 0;
	for (int i = 0; i < nLG && shown < 120; i++) {
		LgE *e = &LG[i];
		if (lg_filter >= 0 && strcmp(e->plan, DT.ps[lg_filter].plan.id)) continue;
		int st = e->r.status == BK_EXIT_OK ? S_OK : e->r.status == BK_EXIT_WARN ? S_WARN : e->r.status == BK_EXIT_UNAVAIL ? S_OFF : S_BAD;
		int open = lg_open == i;
		double rh = open ? 62 + (e->r.nwarn + 2) * 20 : 62;
		card(cr, x, y, w, rh);
		badge(cr, st, x + 28, y + 31, 8);
		char d[64]; bk_fmt_date(e->ts, d, sizeof d);
		char t[200]; snprintf(t, sizeof t, "%s　%s　%s", d, kind_name(e->kind), e->name);
		txte(cr, x + 52, y + 24, w - 320, 13.5, 1, P.text, t);
		txte(cr, x + 52, y + 44, w - 100, 12.5, 0, P.dim, e->r.msg);
		char st2[160];
		if (!strcmp(e->kind, "run") && e->r.files) snprintf(st2, sizeof st2, _("%ld 個檔案　%s　耗時 %ld 秒"), e->r.files, fmt_bytes(e->r.bytes), (long)(e->r.end - e->r.start)); else st2[0] = 0;
		txtr(cr, x + w - 20, y + 24, 12.5, 0, P.dim, st2);
		if (open) {
			double oy = y + 70;
			if (e->r.snap[0]) { char b[100]; snprintf(b, sizeof b, _("快照：%s　結束碼 %d"), e->r.snap, e->r.status); txt(cr, x + 52, oy, 12.5, 0, P.dim, b); oy += 20; }
			for (int k = 0; k < e->r.nwarn; k++) { txte(cr, x + 52, oy, w - 100, 12.5, 0, P.warn, e->r.warn[k]); oy += 20; }
			if (e->r.skipped) { char b[100]; snprintf(b, sizeof b, _("略過 %d 個檔案"), e->r.skipped); txt(cr, x + 52, oy, 12.5, 0, P.dim, b); }
		}
		if (clk(x, y, w, 62)) lg_open = open ? -1 : i;
		y += rh + 8; shown++;
	}
	if (!shown) txt(cr, x, y + 20, 14, 0, P.dim, _("還沒有紀錄。備份、驗證與還原做過之後會記在這裡（只記時間、數量與訊息，不含檔案內容）。"));
	return y + 30;
}
/* ---------------------------------------------------------------- 設定頁 */
static double page_set(cairo_t *cr, double cx, double cw)
{
	double pad = 28, x = cx + pad, w = cw - pad * 2, y = 26;
	txt(cr, x, y + 14, 24, 1, P.text, _("設定"));
	y += 56;
	card(cr, x, y, w, 120);
	txt(cr, x + 20, y + 26, 14.5, 1, P.text, _("提醒"));
	txt(cr, x + 20, y + 66, 13.5, 0, P.text, _("超過幾天沒有備份就提醒"));
	int wd = bk_setting_get("warn_days", 7);
	if (stepper(cr, x + 260, y + 49, &wd, 1, 365, _("%d 天"))) { bk_setting_set("warn_days", wd); warn_days = wd; reload_start(); }
	para(cr, x + 20, y + 90, w - 40, 12, P.dim, 18, _("提醒會用桌面通知（同一件事 24 小時只通知一次），點通知會開啟這個程式。"), 1);
	y += 136;
	card(cr, x, y, w, 120);
	txt(cr, x + 20, y + 26, 14.5, 1, P.text, _("標為正常"));
	time_t u; int has = bk_ack_read(&u) && u > now_;
	char b[300];
	if (has) { char dt[64]; bk_fmt_date(u, dt, sizeof dt); snprintf(b, sizeof b, _("已標為正常（我用其他方式備份），%s 之前不再提醒。"), dt); } else snprintf(b, sizeof b, "%s", _("沒有標記。如果你用別的程式或服務備份，可以在備份頁的建議下方按「標為正常」，90 天後會再問。"));
	para(cr, x + 20, y + 40, w - 40, 13, P.dim, 20, b, 1);
	if (has && button(cr, x + 20, y + 76, 130, 32, _("取消標記"), B_NORMAL)) { bk_ack_set(0); reload_start(); }
	y += 136;
	card(cr, x, y, w, 188);
	txt(cr, x + 20, y + 26, 14.5, 1, P.text, _("排程與需要的程式"));
	int sd = bk_have_systemd_user();
	txte(cr, x + 20, y + 54, w - 40, 13, 0, sd ? P.good : P.warn, sd ? _("排程：systemd 使用者定時器（時間到才執行，跑完就結束；關機時錯過的，開機後補跑）") : _("排程：這個工作階段沒有 systemd 使用者服務，請用 crontab 或登入時執行 pomelo-backup --run-all-due"));
	static const char *const tools[5] = { "rsync", "tar", "zstd", "gzip", "gpg" };
	static const char *const why[5] = { N_("快照備份必須"), N_("封存檔必須"), N_("封存檔壓縮（建議）"), N_("封存檔壓縮的備用"), N_("加密封存檔（選用）") };
	for (int i = 0; i < 5; i++) {
		int ok = pm_have(tools[i]);
		badge(cr, ok ? S_OK : (i < 2 ? S_BAD : S_OFF), x + 30, y + 84 + i * 20, 5.5);
		char t[200]; snprintf(t, sizeof t, "%s　%s", tools[i], _(why[i]));
		txte(cr, x + 46, y + 84 + i * 20, w - 70, 12.5, 0, ok ? P.text : P.dim, ok ? t : (i < 2 ? _("找不到：請用軟體中心安裝") : t));
	}
	y += 204;
	card(cr, x, y, w, 120);
	txt(cr, x + 20, y + 26, 14.5, 1, P.text, _("資料放在哪裡"));
	char d1[BK_PATH], d2[BK_PATH]; bk_cfgdir(d1, sizeof d1); bk_statedir(d2, sizeof d2);
	snprintf(b, sizeof b, _("設定：%s"), d1); txte(cr, x + 20, y + 54, w - 40, 12.5, 0, P.dim, b);
	snprintf(b, sizeof b, _("紀錄：%s"), d2); txte(cr, x + 20, y + 74, w - 40, 12.5, 0, P.dim, b);
	if (button(cr, x + 20, y + 84, 150, 30, _("開啟設定資料夾"), B_NORMAL)) open_dir(d1);
	y += 136;
	card(cr, x, y, w, 88);
	txt(cr, x + 20, y + 26, 14.5, 1, P.text, _("主機醫生"));
	para(cr, x + 20, y + 40, w - 200, 12.5, P.dim, 18, _("主機醫生會檢查「有沒有備份」，並在總覽顯示備份卡片。"), 1);
	if (pm_have("pomelo-doctor") && button(cr, x + w - 20 - 170, y + 28, 170, 34, _("開啟主機醫生"), B_NORMAL)) pm_spawn("pomelo-doctor");
	y += 104;
	return y + 10;
}
/* ---------------------------------------------------------------- 背景工作收尾與對話框 */
static int job_poll(void)
{
	if (!J.running || !__atomic_load_n(&J.done, __ATOMIC_ACQUIRE)) return 0;
	pthread_join(J.th, NULL); J.running = 0;
	modal = M_NONE;
	if (J.kind == J_VERIFY) { snprintf(msg_text, sizeof msg_text, "%s", J.text); snprintf(msg_title, sizeof msg_title, "%s", J.full ? _("完整驗證結果") : _("驗證結果")); modal = M_MSG; reload_start(); }
	else if (J.kind == J_RDRY) { if (J.rc && !J.rr.files && !J.rr.dirs) open_msg(_("無法還原"), J.rr.first_err[0] ? J.rr.first_err : _("找不到要還原的項目")); else modal = M_RPREV; }
	else if (J.kind == J_RUN) {
		char b[1200];
		snprintf(b, sizeof b, _("複製了 %ld 個檔案（%s）。\n同名衝突 %ld 個，其中略過 %ld 個。%s%s"), J.rr.copied, fmt_bytes(J.rr.bytes), J.rr.conflicts, J.rr.skipped, J.rr.failed ? _("\n有檔案失敗：") : "", J.rr.failed ? J.rr.first_err : "");
		if (J.rr.prebackup[0]) { size_t l = strlen(b); snprintf(b + l, sizeof b - l, _("\n\n被覆蓋的檔案已先移到：\n%s"), J.rr.prebackup); }
		open_msg(J.cancel ? _("還原已取消") : J.rr.failed ? _("還原完成，但有問題") : _("還原完成"), b);
	} else if (J.kind == J_DELDATA) { toast("%s", J.text); reload_start(); }
	return 1;
}
static void modal_rprev(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 660, R.whole ? 480 : J.rr.conflicts ? 390 : 270, R.whole ? _("還原整份快照？") : _("還原預覽"), &x, &y, &w, &h);
	modal_open = 0;
	char b[500];
	snprintf(b, sizeof b, _("會還原 %ld 個檔案、%ld 個資料夾（%s）到：%s"), J.rr.files, J.rr.dirs, fmt_bytes(J.rr.bytes), J.has_to ? J.to : _("原來的位置"));
	para(cr, x + 26, y + 52, w - 52, 13.5, P.text, 21, b, 1);
	double yy = y + 112;
	if (J.rr.conflicts) {
		snprintf(b, sizeof b, _("其中 %ld 個檔案已經存在。要怎麼處理？"), J.rr.conflicts);
		txt(cr, x + 26, yy, 13.5, 1, P.warn, b); yy += 22;
		static const char *const pn[3] = { N_("保留現有的"), N_("用備份覆蓋"), N_("兩者都保留") };
		segment(cr, x + 26, yy, 34, pn, 3, &J.policy); yy += 46;
		para(cr, x + 26, yy, w - 52, 12.5, P.dim, 19, J.policy == BK_CF_SKIP ? _("同名的檔案不動，只還原現在沒有的。（最安全，預設）") : J.policy == BK_CF_OVERWRITE ? _("現有的同名檔案會先被移到「還原前備份」資料夾，再放回備份的版本；不會直接蓋掉。") : _("現有的檔案不動，備份的版本另存成帶時間後綴的副本。"), 1);
		yy += 52;
	} else { txt(cr, x + 26, yy, 13.5, 0, P.good, _("沒有同名的檔案，不會覆蓋任何東西。")); yy += 34; }
	if (R.whole) {
		para(cr, x + 26, yy, w - 52, 12.5, P.bad, 19, _("這是整份還原：資料量可能很大，會寫入很多檔案。建議先還原到「另一個資料夾」確認內容，再自己搬。"), 1);
		yy += 46;
		checkbox(cr, x + 26, yy + 8, _("我了解，繼續"), &R.ackwhole, w - 52);
	}
	int canrun = !R.whole || R.ackwhole;
	if (J.rr.files + J.rr.dirs == 0) canrun = 0;
	if (canrun) { if (button(cr, x + w - 26 - 120, y + h - 56, 120, 36, _("還原"), B_PRIMARY)) { J.kind = J_RUN; int pol = J.policy; modal = M_NONE; job_start(J_RUN); J.policy = pol; } }
	else { box(cr, x + w - 26 - 120, y + h - 56, 120, 36, 8, P.card, 0.6); txtc(cr, x + w - 26 - 60, y + h - 38, 13, 0, P.dim, _("還原")); }
	if (button(cr, x + w - 26 - 120 - 100, y + h - 56, 90, 36, _("取消"), B_NORMAL) || U->key == XK_Escape) modal = M_NONE;
	modal_open = 1;
}
static void folder_chosen(int target, const char *path)
{
	if (target == FT_CUSTOM_SRC) wiz_add_src(path);
	else if (target == FT_CUSTOM_DEST) wiz_set_cdest(path);
	else if (target == FT_RESTORE_TO) { bk_cpy(R.to, sizeof R.to, path); R.to_other = 1; }
}
static void draw_modal(cairo_t *cr)
{
	switch (modal) {
	case M_MSG: modal_msg(cr); break;
	case M_CONFIRM: modal_confirm(cr); break;
	case M_FOLDER: modal_folder(cr); break;
	case M_PASS: modal_pass(cr); break;
	case M_RPREV: modal_rprev(cr); break;
	case M_DELPLAN: modal_delplan(cr); break;
	case M_BUSY: modal_busy_draw(cr); break;
	}
}
