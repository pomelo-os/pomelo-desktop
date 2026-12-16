/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-wiz.h — 設定精靈：一頁一件事（備份什麼 → 備份到哪裡 → 多久備份一次、保留多久 → 摘要） */
typedef struct { char path[BK_PATH]; unsigned long long size; volatile int state; int complete; } Sz;   /* state：0 沒有、1 排隊中、2 算完了 */
static Sz SZ[48];
static pthread_t sz_th; static volatile int sz_run; static volatile int sz_cancel;
static BkPlan sz_plan;
static void *sz_main(void *a)
{
	(void)a;
	for (;;) {
		int k = -1;
		for (int i = 0; i < 48; i++) if (__atomic_load_n(&SZ[i].state, __ATOMIC_ACQUIRE) == 1) { k = i; break; }
		if (k < 0 || sz_cancel) break;
		int comp = 1;
		SZ[k].size = bk_dir_estimate(SZ[k].path, &sz_plan, &sz_cancel, 6000, &comp);   /* 節制：每個資料夾最多算 6 秒，之後標「至少」 */
		SZ[k].complete = comp;
		__atomic_store_n(&SZ[k].state, 2, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&sz_run, 0, __ATOMIC_RELEASE);
	return NULL;
}
static Sz *sz_get(const char *path)
{
	for (int i = 0; i < 48; i++) if (SZ[i].state && !strcmp(SZ[i].path, path)) return &SZ[i];
	for (int i = 0; i < 48; i++) if (!SZ[i].state) {
		bk_cpy(SZ[i].path, sizeof SZ[i].path, path); SZ[i].size = 0; SZ[i].complete = 1;
		__atomic_store_n(&SZ[i].state, 1, __ATOMIC_RELEASE);
		if (!sz_run) { if (sz_th) pthread_join(sz_th, NULL); sz_th = 0; sz_run = 1; sz_cancel = 0; if (pthread_create(&sz_th, NULL, sz_main, NULL)) sz_run = 0; }
		return &SZ[i];
	}
	return NULL;
}
typedef struct { const char *id, *name, *desc; int ndir; char dir[6][BK_PATH]; int on; int exists; } Tpl;
typedef struct { char label[96], path[BK_PATH], mnt[BK_PATH], uuid[64], fstype[32]; int kind, removable, same, writable, hardlink; unsigned long long avail, total; } DCand;
static struct {
	int step, editing; char id[40];
	Tpl tpl[10]; int ntpl;
	char custom[8][BK_PATH]; int ncustom;
	char excl[BK_MAXEXC][BK_EXCLEN]; int nexcl; char excl_in[96]; int maxsel;
	DCand dst[12]; int ndst; int dsel; char cdest[BK_PATH];
	int freq, hour, minute, weekday, monthday, kh, kd, kw, km;
	int autoprune, onlyac, lowprio, verify, notify, mode, encrypt, sysexp;
	char name[96]; int name_edited;
	char err[300]; long created; int paused;
} W;
static const long maxsz_opts[] = { 0, 100, 1024, 5120 };
static const char *const maxsz_names[] = { N_("不限"), N_("略過大於 100 MB"), N_("略過大於 1 GB"), N_("略過大於 5 GB") };
static const char *xdg_dir(const char *key, const char *fallback, char *out, size_t n)
{
	char f[BK_PATH]; snprintf(f, sizeof f, "%s/.config/user-dirs.dirs", bk_home());
	const char *xc = getenv("XDG_CONFIG_HOME"); if (xc && *xc == '/') snprintf(f, sizeof f, "%s/user-dirs.dirs", xc);
	char *t = bk_read_file(f, 16384, NULL);
	snprintf(out, n, "%s/%s", bk_home(), fallback);
	if (t) {
		char pat[64]; snprintf(pat, sizeof pat, "%s=\"", key);
		char *p = strstr(t, pat);
		if (p) { p += strlen(pat); char *e = strchr(p, '"'); if (e) { *e = 0; if (!strncmp(p, "$HOME", 5)) snprintf(out, n, "%s%s", bk_home(), p + 5); else if (p[0] == '/') bk_cpy(out, n, p); } }
		free(t);
	}
	return out;
}
static void tpl_add(const char *id, const char *name, const char *desc, int n, const char *const *dirs)
{
	Tpl *t = &W.tpl[W.ntpl++];
	memset(t, 0, sizeof *t);
	t->id = id; t->name = name; t->desc = desc;
	for (int i = 0; i < n && t->ndir < 6; i++) if (bk_is_dir(dirs[i])) bk_cpy(t->dir[t->ndir++], BK_PATH, dirs[i]);
	t->exists = t->ndir > 0;
}
static void tpl_init(void)
{
	W.ntpl = 0;
	char d[8][BK_PATH]; const char *p[8];
	const char *h = bk_home();
	xdg_dir("XDG_DOCUMENTS_DIR", "Documents", d[0], BK_PATH); p[0] = d[0]; tpl_add("docs", N_("文件"), N_("文件、試算表、簡報"), 1, p);
	xdg_dir("XDG_PICTURES_DIR", "Pictures", d[0], BK_PATH); tpl_add("pics", N_("圖片"), N_("照片與圖片"), 1, p);
	xdg_dir("XDG_VIDEOS_DIR", "Videos", d[0], BK_PATH); tpl_add("videos", N_("影片"), N_("影片檔案（通常很大）"), 1, p);
	xdg_dir("XDG_MUSIC_DIR", "Music", d[0], BK_PATH); tpl_add("music", N_("音樂"), N_("音樂檔案"), 1, p);
	xdg_dir("XDG_DESKTOP_DIR", "Desktop", d[0], BK_PATH); tpl_add("desktop", N_("桌面"), N_("放在桌面上的檔案"), 1, p);
	xdg_dir("XDG_DOWNLOAD_DIR", "Downloads", d[0], BK_PATH); tpl_add("down", N_("下載"), N_("下載資料夾（常常只是暫時的）"), 1, p);
	snprintf(d[0], BK_PATH, "%s/.mozilla", h); snprintf(d[1], BK_PATH, "%s/.config/chromium", h); snprintf(d[2], BK_PATH, "%s/.config/google-chrome", h); snprintf(d[3], BK_PATH, "%s/.thunderbird", h); snprintf(d[4], BK_PATH, "%s/.local/share/pomelo-browser", h);
	for (int i = 0; i < 5; i++) p[i] = d[i];
	tpl_add("browser", N_("瀏覽器與郵件資料"), N_("書籤、密碼庫、郵件（快取會自動排除）"), 5, p);
	snprintf(d[0], BK_PATH, "%s/.config/pomelo", h); snprintf(d[1], BK_PATH, "%s/.local/share/pomelo", h);
	p[0] = d[0]; p[1] = d[1];
	tpl_add("pomelo", N_("Pomelo 設定"), N_("桌面設定、行事曆等（~/.config/pomelo、~/.local/share/pomelo）"), 2, p);
	snprintf(d[0], BK_PATH, "/var/lib/pomelo-backup/%u/system", (unsigned)getuid()); p[0] = d[0];
	tpl_add("system", N_("系統設定（選用，需要管理員權限）"), N_("/etc、已安裝套件清單、crontab、系統單元、使用者清單"), 1, p);
	W.tpl[W.ntpl - 1].exists = 1;
	bk_cpy(W.tpl[W.ntpl - 1].dir[0], BK_PATH, d[0]); W.tpl[W.ntpl - 1].ndir = 1;
	tpl_add("home", N_("整個家目錄"), N_("家目錄裡的全部（自動排除快取與垃圾桶）"), 1, (const char *const[]){ h });
}
static void wiz_defaults(void)
{
	memset(&W, 0, sizeof W);
	tpl_init();
	for (int i = 0; i < W.ntpl; i++) if (!strcmp(W.tpl[i].id, "docs") || !strcmp(W.tpl[i].id, "pics") || !strcmp(W.tpl[i].id, "pomelo")) W.tpl[i].on = W.tpl[i].exists;
	bk_default_excludes(W.excl, BK_MAXEXC, &W.nexcl);
	W.freq = BK_FREQ_DAILY; W.hour = 2; W.weekday = 7; W.monthday = 1;
	W.kd = 7; W.kw = 4; W.km = 6; W.lowprio = 1; W.verify = 1; W.notify = BK_NOTE_FAIL; W.dsel = -1;
	W.created = (long)bk_now();
}
static void wiz_scan_dests(void)
{
	W.ndst = 0;
	char f[BK_PATH]; bk_path(f, sizeof f, "/proc/self/mountinfo");
	char *t = bk_read_file(f, 4 << 20, NULL);
	BkPlan probe; bk_plan_defaults(&probe); probe.nsrc = 0;
	for (int i = 0; i < W.ntpl; i++) if (W.tpl[i].on) for (int k = 0; k < W.tpl[i].ndir && probe.nsrc < BK_MAXSRC; k++) bk_cpy(probe.src[probe.nsrc++], BK_PATH, W.tpl[i].dir[k]);
	for (int i = 0; i < W.ncustom && probe.nsrc < BK_MAXSRC; i++) bk_cpy(probe.src[probe.nsrc++], BK_PATH, W.custom[i]);
	if (t) {
		char *sv = NULL;
		for (char *l = strtok_r(t, "\n", &sv); l && W.ndst < 10; l = strtok_r(NULL, "\n", &sv)) {
			char mm[24], root[BK_PATH], mnt[BK_PATH]; int id, par;
			if (sscanf(l, "%d %d %23s %1023s %1023s", &id, &par, mm, root, mnt) != 5) continue;
			for (char *s = mnt, *o = mnt; ; s++) { if (s[0] == '\\' && s[1] == '0' && s[2] == '4' && s[3] == '0') { *o++ = ' '; s += 3; } else if (!(*o++ = *s)) break; }
			if (strncmp(mnt, "/media/", 7) && strncmp(mnt, "/run/media/", 11) && strncmp(mnt, "/mnt/", 5)) continue;
			char mp[BK_PATH]; bk_path(mp, sizeof mp, mnt);
			BkDest d; bk_dest_probe(mp, &probe, &d);
			DCand *c = &W.dst[W.ndst++];
			memset(c, 0, sizeof *c);
			const char *b = strrchr(mnt, '/');
			bk_cpy(c->label, sizeof c->label, d.label[0] ? d.label : b ? b + 1 : mnt);
			bk_cpy(c->path, sizeof c->path, mnt); bk_cpy(c->mnt, sizeof c->mnt, mnt); bk_cpy(c->uuid, sizeof c->uuid, d.uuid); bk_cpy(c->fstype, sizeof c->fstype, d.fstype);
			c->kind = (!strcmp(d.fstype, "cifs") || !strcmp(d.fstype, "nfs") || !strcmp(d.fstype, "nfs4") || strstr(d.fstype, "sshfs")) ? BK_KIND_NET : BK_KIND_USB;
			c->removable = d.removable; c->same = d.same_dev_as_src; c->writable = d.writable; c->hardlink = d.hardlink; c->avail = d.avail; c->total = d.total;
		}
		free(t);
	}
	/* 本機另一個資料夾（和家目錄同一顆硬碟時會警示） */
	DCand *c = &W.dst[W.ndst++];
	memset(c, 0, sizeof *c);
	snprintf(c->path, sizeof c->path, "%s/Backups", bk_home());
	bk_cpy(c->label, sizeof c->label, _("本機的「Backups」資料夾"));
	BkDest d; bk_dest_probe(c->path, &probe, &d);
	c->kind = BK_KIND_LOCAL; c->same = d.same_dev_as_src; c->writable = d.writable; c->hardlink = d.hardlink; c->avail = d.avail; c->total = d.total; bk_cpy(c->fstype, sizeof c->fstype, d.fstype);
	if (W.cdest[0] && bk_valid_path(W.cdest, NULL, 0)) {
		c = &W.dst[W.ndst++];
		memset(c, 0, sizeof *c);
		bk_cpy(c->path, sizeof c->path, W.cdest);
		const char *b = strrchr(W.cdest, '/'); bk_cpy(c->label, sizeof c->label, b ? b + 1 : W.cdest);
		bk_dest_probe(W.cdest, &probe, &d);
		c->kind = BK_KIND_LOCAL; c->same = d.same_dev_as_src; c->writable = d.writable; c->hardlink = d.hardlink; c->avail = d.avail; c->total = d.total; c->removable = d.removable; bk_cpy(c->fstype, sizeof c->fstype, d.fstype);
		if (d.mnt[0] && strcmp(d.mnt, "/") && strncmp(W.cdest, bk_home(), strlen(bk_home())) && !d.removable) { /* 自訂路徑在另一個掛載上（例如網路磁碟）：照本機處理 */ }
	}
}
static void wiz_open_new(void)
{
	if (wiz_open) return;
	wiz_defaults();
	for (int i = 0; i < W.ntpl; i++) if (W.tpl[i].on) for (int k = 0; k < W.tpl[i].ndir; k++) sz_get(W.tpl[i].dir[k]);
	wiz_open = 1; scroll_[0] = 0; W.step = 0; W.id[0] = 0;
	{ BkPlan p; bk_plan_defaults(&p); sz_plan = p; }
}
static void wiz_close(void) { wiz_open = 0; sz_cancel = 1; if (sz_th) { pthread_join(sz_th, NULL); sz_th = 0; } sz_run = 0; for (int i = 0; i < 48; i++) SZ[i].state = 0; modal = M_NONE; }
static int tab_busy(void) { return wiz_open && (sz_run || 0); }
static void wiz_open_edit(const char *id)
{
	BkPlan p; char err[300];
	if (bk_plan_load(id, &p, err, sizeof err)) { open_msg(_("無法開啟計畫"), err); return; }
	wiz_defaults();
	W.editing = 1; bk_cpy(W.id, sizeof W.id, id); bk_cpy(W.name, sizeof W.name, p.name); W.name_edited = 1; W.created = p.created; W.paused = p.paused;
	for (int i = 0; i < W.ntpl; i++) W.tpl[i].on = 0;
	W.ncustom = 0;
	for (int s = 0; s < p.nsrc; s++) {
		int hit = 0;
		for (int i = 0; i < W.ntpl && !hit; i++) for (int k = 0; k < W.tpl[i].ndir; k++) if (!strcmp(W.tpl[i].dir[k], p.src[s])) { W.tpl[i].on = 1; hit = 1; break; }
		if (!hit && W.ncustom < 8) bk_cpy(W.custom[W.ncustom++], BK_PATH, p.src[s]);
	}
	W.nexcl = p.nexcl; for (int i = 0; i < p.nexcl; i++) bk_cpy(W.excl[i], BK_EXCLEN, p.excl[i]);
	for (int i = 0; i < 4; i++) if (maxsz_opts[i] == p.maxsize_mb) W.maxsel = i;
	W.freq = p.freq; W.hour = p.hour; W.minute = p.minute; W.weekday = p.weekday; W.monthday = p.monthday;
	W.kh = p.keep_h; W.kd = p.keep_d; W.kw = p.keep_w; W.km = p.keep_m;
	W.autoprune = p.autoprune; W.onlyac = p.onlyac; W.lowprio = p.lowprio; W.verify = p.verify; W.notify = p.notify; W.mode = p.mode; W.encrypt = p.encrypt;
	if (p.kind == BK_KIND_LOCAL) bk_cpy(W.cdest, sizeof W.cdest, p.dest);
	wiz_scan_dests();
	W.dsel = -1;
	for (int i = 0; i < W.ndst; i++) if (!strcmp(W.dst[i].path, p.dest)) W.dsel = i;
	if (W.dsel < 0) { bk_cpy(W.cdest, sizeof W.cdest, p.dest); wiz_scan_dests(); for (int i = 0; i < W.ndst; i++) if (!strcmp(W.dst[i].path, p.dest)) W.dsel = i; }
	for (int i = 0; i < W.ntpl; i++) if (W.tpl[i].on) for (int k = 0; k < W.tpl[i].ndir; k++) sz_get(W.tpl[i].dir[k]);
	for (int i = 0; i < W.ncustom; i++) sz_get(W.custom[i]);
	sz_plan = p;
	wiz_open = 1; scroll_[0] = 0; W.step = 0;
	tab = T_HOME;
}

/* ---------------------------------------------------------------- 選擇結果 */
static void wiz_add_src(const char *path)
{
	char e[200];
	if (!bk_valid_path(path, e, sizeof e)) { open_msg(_("不能用這個資料夾"), e); return; }
	for (int i = 0; i < W.ncustom; i++) if (!strcmp(W.custom[i], path)) return;
	if (W.ncustom >= 8) { toast("%s", _("自訂資料夾最多 8 個")); return; }
	bk_cpy(W.custom[W.ncustom++], BK_PATH, path); sz_get(path);
}
static void wiz_set_cdest(const char *path)
{
	char e[200];
	if (!bk_valid_path(path, e, sizeof e)) { open_msg(_("不能用這個位置"), e); return; }
	bk_cpy(W.cdest, sizeof W.cdest, path);
	wiz_scan_dests();
	for (int i = 0; i < W.ndst; i++) if (!strcmp(W.dst[i].path, path)) W.dsel = i;
}

/* ---------------------------------------------------------------- 控制元件 */
static int stepper(cairo_t *cr, double x, double y, int *v, int lo, int hi, const char *fmt)
{
	int ch = 0;
	if (button(cr, x, y, 34, 34, "−", B_NORMAL) && *v > lo) { (*v)--; ch = 1; }
	char b[64]; snprintf(b, sizeof b, fmt, *v);
	box(cr, x + 40, y, 78, 34, 8, P.card, 1);
	txtc(cr, x + 79, y + 17, 14, 1, P.text, b);
	if (button(cr, x + 124, y, 34, 34, "+", B_NORMAL) && *v < hi) { (*v)++; ch = 1; }
	return ch;
}
static unsigned long long wiz_total(int *complete, int *pending)
{
	unsigned long long t = 0; *complete = 1; *pending = 0;
	int home = 0;
	for (int i = 0; i < W.ntpl; i++) if (W.tpl[i].on && !strcmp(W.tpl[i].id, "home")) home = 1;
	for (int i = 0; i < W.ntpl; i++) {
		if (!W.tpl[i].on || !W.tpl[i].exists || (home && strcmp(W.tpl[i].id, "home") && strcmp(W.tpl[i].id, "system"))) continue;
		for (int k = 0; k < W.tpl[i].ndir; k++) { Sz *s = sz_get(W.tpl[i].dir[k]); if (!s) continue; if (s->state == 2) { t += s->size; if (!s->complete) *complete = 0; } else *pending = 1; }
	}
	for (int i = 0; i < W.ncustom; i++) { Sz *s = sz_get(W.custom[i]); if (!s) continue; if (s->state == 2) { t += s->size; if (!s->complete) *complete = 0; } else *pending = 1; }
	return t;
}
static int wiz_nsources(void)
{
	int n = 0, home = 0;
	for (int i = 0; i < W.ntpl; i++) if (W.tpl[i].on && !strcmp(W.tpl[i].id, "home")) home = 1;
	for (int i = 0; i < W.ntpl; i++) if (W.tpl[i].on && W.tpl[i].exists && !(home && strcmp(W.tpl[i].id, "home") && strcmp(W.tpl[i].id, "system"))) n += W.tpl[i].ndir;
	return n + W.ncustom;
}
static void step_bar(cairo_t *cr, double x, double y, double w, int step)
{
	static const char *const nm[4] = { N_("備份什麼"), N_("備份到哪裡"), N_("多久備份一次"), N_("確認") };
	double sw = w / 4;
	for (int i = 0; i < 4; i++) {
		double cx = x + sw * i + 16;
		int done = i < step, cur = i == step;
		box(cr, cx - 14, y - 14, 28, 28, 14, cur ? P.accent : done ? P.good : P.card, 1);
		if (!cur && !done) { box(cr, cx - 14.5, y - 14.5, 29, 29, 14.5, P.line, 0); cairo_new_path(cr); cairo_set_line_width(cr, 1); fillc(cr, P.line, 1); cairo_arc(cr, cx, y, 14, 0, 7); cairo_stroke(cr); }
		char n[4]; snprintf(n, sizeof n, "%d", i + 1);
		txtc(cr, cx, y, 13, 1, cur || done ? 0xffffff : P.dim, n);
		txte(cr, cx + 22, y, sw - 48, 13.5, cur, cur ? P.text : P.dim, _(nm[i]));
		if (i < 3) { fillc(cr, P.line, 1); cairo_rectangle(cr, x + sw * (i + 1) - 24, y, 12, 1); cairo_fill(cr); }
	}
}
/* 目的地的健檢文字與嚴重度：回傳 0 好、1 提醒、2 不能用 */
static int dest_check(const DCand *c, unsigned long long need, char *msg, size_t n)
{
	if (!c->writable) { snprintf(msg, n, "%s", _("不能寫入：請檢查權限，或選別的位置")); return 2; }
	if (c->avail && need && c->avail < need + need / 2) { char a[32], b[32]; bk_fmt_bytes(need * 3 / 2, a, sizeof a); bk_fmt_bytes(c->avail, b, sizeof b); snprintf(msg, n, _("空間可能不夠：預估要 %s（含餘量），只剩 %s"), a, b); return 2; }
	if (c->same && !c->removable && c->kind == BK_KIND_LOCAL) { snprintf(msg, n, "%s", _("備份在同一顆硬碟上，硬碟壞掉就一起不見——最好選外接硬碟或另一台電腦")); return 1; }
	if (c->same) { snprintf(msg, n, "%s", _("和要備份的資料在同一顆硬碟上，硬碟壞掉就一起不見")); return 1; }
	if (!c->hardlink) { snprintf(msg, n, "%s", _("這個檔案系統（例如 FAT／exFAT）不支援硬連結與權限：會改用「封存模式」（壓縮成 tar 檔）")); return 1; }
	snprintf(msg, n, "%s", _("可以寫入，空間夠"));
	return 0;
}
static const char *dest_kind_name(const DCand *c) { return c->kind == BK_KIND_USB ? (c->removable ? _("外接硬碟") : _("磁碟")) : c->kind == BK_KIND_NET ? _("網路位置") : _("本機"); }

/* ---------------------------------------------------------------- 儲存 */
static void wiz_build_plan(BkPlan *p)
{
	if (W.editing) { char e[200]; bk_plan_load(W.id, p, e, sizeof e); } else bk_plan_defaults(p);
	p->nsrc = 0; p->nexcl = 0;
	int home = 0;
	for (int i = 0; i < W.ntpl; i++) if (W.tpl[i].on && !strcmp(W.tpl[i].id, "home")) home = 1;
	p->tpl[0] = 0;
	for (int i = 0; i < W.ntpl; i++) {
		if (!W.tpl[i].on || !W.tpl[i].exists || (home && strcmp(W.tpl[i].id, "home") && strcmp(W.tpl[i].id, "system"))) continue;
		for (int k = 0; k < W.tpl[i].ndir && p->nsrc < BK_MAXSRC; k++) bk_cpy(p->src[p->nsrc++], BK_PATH, W.tpl[i].dir[k]);
		size_t l = strlen(p->tpl); snprintf(p->tpl + l, sizeof p->tpl - l, "%s%s", l ? "," : "", W.tpl[i].id);
	}
	for (int i = 0; i < W.ncustom && p->nsrc < BK_MAXSRC; i++) bk_cpy(p->src[p->nsrc++], BK_PATH, W.custom[i]);
	for (int i = 0; i < W.nexcl; i++) bk_cpy(p->excl[p->nexcl++], BK_EXCLEN, W.excl[i]);
	p->maxsize_mb = maxsz_opts[W.maxsel];
	const DCand *c = W.dsel >= 0 ? &W.dst[W.dsel] : NULL;
	if (c) {
		p->kind = c->kind; bk_cpy(p->dest, sizeof p->dest, c->path); p->dest_mount[0] = 0; p->dest_uuid[0] = 0; bk_cpy(p->dest_label, sizeof p->dest_label, c->kind == BK_KIND_LOCAL ? "" : c->label);
		if (c->kind == BK_KIND_USB || c->kind == BK_KIND_NET) { bk_cpy(p->dest_mount, sizeof p->dest_mount, c->mnt); bk_cpy(p->dest_uuid, sizeof p->dest_uuid, c->uuid); }
		p->mode = c->hardlink && W.mode == BK_MODE_SNAP ? BK_MODE_SNAP : BK_MODE_ARCHIVE;
	}
	p->freq = W.freq; p->hour = W.hour; p->minute = W.minute; p->weekday = W.weekday; p->monthday = W.monthday;
	p->keep_h = W.freq == BK_FREQ_HOURLY ? (W.kh ? W.kh : 24) : 0; p->keep_d = W.kd; p->keep_w = W.kw; p->keep_m = W.km;
	p->autoprune = W.autoprune; p->onlyac = W.onlyac; p->lowprio = W.lowprio; p->verify = W.verify; p->notify = W.notify;
	p->encrypt = W.encrypt && p->mode == BK_MODE_ARCHIVE; if (p->encrypt) p->freq = BK_FREQ_MANUAL;
	bk_cpy(p->name, sizeof p->name, W.name);
	if (!W.editing) { bk_plan_next_id(W.name, p->id, sizeof p->id); p->created = (long)bk_now(); }
	p->paused = W.paused;
}
/* 登入的帳號是管理員嗎（在 sudo、wheel 或 admin 群組）：不是的話，pkexec 要的是別的管理員帳號的密碼 */
static int is_admin_user(void)
{
	gid_t g[256];
	int n = getgroups(256, g);
	for (int i = 0; i < n; i++) {
		struct group *gr = getgrgid(g[i]);
		if (gr && (!strcmp(gr->gr_name, "sudo") || !strcmp(gr->gr_name, "wheel") || !strcmp(gr->gr_name, "admin"))) return 1;
	}
	return geteuid() == 0;
}
static void spawn_admin(void)
{
	/* 系統設定：由 pkexec 安裝每天一次的系統定時器（使用者同意才做）；背景執行，驗證視窗由 polkit 代理程式顯示 */
	const char *paths[] = { "/usr/libexec/pomelo/pomelo-backup-admin", "/usr/local/libexec/pomelo/pomelo-backup-admin" };
	for (int i = 0; i < 2; i++) if (!access(paths[i], X_OK)) { char u[16]; snprintf(u, sizeof u, "%u", (unsigned)getuid()); const char *a[] = { "pkexec", paths[i], "install-timer", u, NULL }; spawn_argv(a); return; }
	toast("%s", _("找不到 pomelo-backup-admin：系統設定的備份需要安裝它"));
}
static void wiz_finish(int run_now)
{
	BkPlan p; char err[300];
	wiz_build_plan(&p);
	if (W.sysexp) spawn_admin();
	if (bk_plan_save(&p, err, sizeof err)) { open_msg(_("無法儲存"), err); return; }
	const char *xc = getenv("XDG_CONFIG_HOME"); char ud[BK_PATH];
	if (xc && *xc == '/') snprintf(ud, sizeof ud, "%s/systemd/user", xc); else snprintf(ud, sizeof ud, "%s/.config/systemd/user", bk_home());
	char e2[300] = "";
	int sd = bk_have_systemd_user();
	if (bk_sched_install(&p, ud, getenv("POMELO_BACKUP_BINDIR") ? getenv("POMELO_BACKUP_BINDIR") : "/usr/bin", sd, e2, sizeof e2)) { char b[600]; char cron[300]; bk_cron_line(&p, "/usr/bin", cron, sizeof cron); snprintf(b, sizeof b, _("計畫已儲存，但無法建立排程：%s\n\n沒有 systemd 使用者服務時，可以把這一行加進 crontab（crontab -e）：\n%s\n\n登入時執行 pomelo-backup --run-all-due 也能補跑錯過的備份。"), e2, cron); open_msg(_("排程需要手動設定"), b); }
	else if (!sd && p.freq != BK_FREQ_MANUAL) { char b[600], cron[300]; bk_cron_line(&p, "/usr/bin", cron, sizeof cron); snprintf(b, sizeof b, _("這個登入工作階段沒有 systemd 使用者服務，所以沒有自動建立排程。\n\n請把這一行加進 crontab（crontab -e）：\n%s\n\n也可以讓登入時執行 pomelo-backup --run-all-due，補跑錯過的備份。"), cron); open_msg(_("排程需要手動設定"), b); }
	wiz_close();
	if (run_now && !p.encrypt) { start_backup(p.id); toast(_("已儲存，開始第一次備份：%s"), p.name); }
	else toast(_("已儲存：%s"), p.name);
	tab = T_HOME; last_load_t = 0; reload_start();
	any_running = run_now;
}

/* ---------------------------------------------------------------- 各步驟 */
static void wiz_name_auto(void)
{
	if (W.name_edited) return;
	char b[96] = ""; int n = 0;
	for (int i = 0; i < W.ntpl && n < 2; i++) if (W.tpl[i].on && W.tpl[i].exists) { size_t l = strlen(b); snprintf(b + l, sizeof b - l, "%s%s", n ? "、" : "", _(W.tpl[i].name)); n++; }
	if (!n && W.ncustom) { const char *s = strrchr(W.custom[0], '/'); snprintf(b, sizeof b, "%s", s ? s + 1 : W.custom[0]); }
	if (!b[0]) snprintf(b, sizeof b, "%s", _("我的備份"));
	if (W.dsel >= 0) { size_t l = strlen(b); snprintf(b + l, sizeof b - l, " → %s", W.dst[W.dsel].label); }
	bk_cpy(W.name, sizeof W.name, b);
}
static double wiz_step0(cairo_t *cr, double x, double y, double w)
{
	txt(cr, x, y + 12, 20, 1, P.text, _("要備份什麼？"));
	txt(cr, x, y + 38, 13, 0, P.dim, _("勾選要保護的東西。右邊的大小是估計值，在背景計算，不會卡住畫面。"));
	y += 62;
	int home = 0;
	for (int i = 0; i < W.ntpl; i++) if (W.tpl[i].on && !strcmp(W.tpl[i].id, "home")) home = 1;
	for (int i = 0; i < W.ntpl; i++) {
		Tpl *t = &W.tpl[i];
		double rh = 52;
		card(cr, x, y, w, rh);
		int dis = !t->exists || (home && strcmp(t->id, "home") && strcmp(t->id, "system"));
		int on = t->on;
		if (dis && !t->exists) on = 0;
		if (checkbox(cr, x + 18, y + rh / 2, "", &on, 24) && !dis) {
			t->on = on;
			if (on && !strcmp(t->id, "home")) { for (int k = 0; k < W.ntpl; k++) if (strcmp(W.tpl[k].id, "home") && strcmp(W.tpl[k].id, "system")) W.tpl[k].on = 0; }
			if (on) for (int k = 0; k < t->ndir; k++) sz_get(t->dir[k]);
			if (on && !strcmp(t->id, "system")) { W.sysexp = 1; }
			if (!on && !strcmp(t->id, "system")) W.sysexp = 0;
			wiz_name_auto();
		}
		if (home && strcmp(t->id, "home") && strcmp(t->id, "system")) { txte(cr, x + 56, y + 19, w - 300, 14, 1, P.dim, _(t->name)); txte(cr, x + 56, y + 37, w - 300, 12, 0, P.dim, _("已包含在「整個家目錄」裡")); }
		else {
			txte(cr, x + 56, y + 19, w - 300, 14, 1, dis ? P.dim : P.text, _(t->name));
			txte(cr, x + 56, y + 37, w - 300, 12, 0, P.dim, t->exists ? _(t->desc) : _("找不到這個資料夾"));
		}
		if (t->on && t->exists && !(home && strcmp(t->id, "home") && strcmp(t->id, "system"))) {
			unsigned long long sum = 0; int pend = 0, comp = 1;
			for (int k = 0; k < t->ndir; k++) { Sz *s = sz_get(t->dir[k]); if (s && s->state == 2) { sum += s->size; if (!s->complete) comp = 0; } else pend = 1; }
			char b[64];
			if (!strcmp(t->id, "system") && !bk_is_dir(t->dir[0])) snprintf(b, sizeof b, "%s", _("需要管理員同意"));
			else if (pend) snprintf(b, sizeof b, "%s", _("估計中…"));
			else snprintf(b, sizeof b, comp ? "%s" : "≥ %s", fmt_bytes(sum));
			txtr(cr, x + w - 20, y + rh / 2, 14, 1, pend ? P.dim : P.text, b);
		}
		if (!strcmp(t->id, "videos") && t->on) { txte(cr, x + w - 380, y + 42, 360, 11.5, 0, P.warn, ""); }
		y += rh + 6;
	}
	/* 自訂資料夾 */
	txt(cr, x, y + 14, 15, 1, P.text, _("自訂資料夾"));
	if (button(cr, x + w - 170, y, 170, 32, _("＋ 新增資料夾…"), B_NORMAL)) open_folder(FT_CUSTOM_SRC, bk_home());
	y += 40;
	for (int i = 0; i < W.ncustom; i++) {
		card(cr, x, y, w, 46);
		ico_folder(cr, x + 18, y + 23, P.warn);
		txte(cr, x + 46, y + 23, w - 320, 13.5, 0, P.text, W.custom[i]);
		Sz *s = sz_get(W.custom[i]);
		char b[64]; if (s && s->state == 2) snprintf(b, sizeof b, s->complete ? "%s" : "≥ %s", fmt_bytes(s->size)); else snprintf(b, sizeof b, "%s", _("估計中…"));
		txtr(cr, x + w - 110, y + 23, 13.5, 1, P.text, b);
		if (button(cr, x + w - 90, y + 7, 74, 32, _("移除"), B_GHOST)) { for (int k = i; k < W.ncustom - 1; k++) bk_cpy(W.custom[k], BK_PATH, W.custom[k + 1]); W.ncustom--; break; }
		y += 54;
	}
	if (!W.ncustom) { txt(cr, x, y + 8, 12.5, 0, P.dim, _("可以加入任何資料夾；沒有加也沒關係。")); y += 28; }
	y += 12;
	/* 排除 */
	txt(cr, x, y + 14, 15, 1, P.text, _("不備份這些"));
	txte(cr, x + 130, y + 15, w - 130, 12.5, 0, P.dim, _("快取、垃圾桶、虛擬機與容器的大型映像檔預設不備份（那些請在各自的程式裡備份）"));
	y += 38;
	double cx = x, cy = y;
	for (int i = 0; i < W.nexcl; i++) {
		pm_font(cr, 12.5, 0);
		double cw_ = pm_textw(cr, W.excl[i]) + 40;
		if (cx + cw_ > x + w) { cx = x; cy += 36; }
		box(cr, cx, cy, cw_, 28, 14, P.dark ? 0x353941 : 0xe6eaf0, 1);
		txt(cr, cx + 12, cy + 14, 12.5, 0, P.text, W.excl[i]);
		txtc(cr, cx + cw_ - 14, cy + 14, 13, 1, P.dim, "×");
		if (clk(cx + cw_ - 26, cy, 26, 28)) { for (int k = i; k < W.nexcl - 1; k++) bk_cpy(W.excl[k], BK_EXCLEN, W.excl[k + 1]); W.nexcl--; break; }
		cx += cw_ + 8;
	}
	y = cy + 42;
	input(cr, x, y, w - 250, 36, W.excl_in, sizeof W.excl_in, 810, _("新增排除規則，例如 *.iso 或 node_modules（萬用字元 * ?，不是正規表示式）"), 0);
	if (button(cr, x + w - 236, y, 100, 36, _("新增"), B_NORMAL) || (focus_id == 810 && U->key == XK_Return)) {
		if (W.excl_in[0]) { if (!bk_valid_exclude(W.excl_in)) toast("%s", _("這個規則不合法（不能以空白或 + - ! # ; : 開頭）")); else if (W.nexcl < BK_MAXEXC) { bk_cpy(W.excl[W.nexcl++], BK_EXCLEN, W.excl_in); W.excl_in[0] = 0; } }
	}
	if (button(cr, x + w - 126, y, 126, 36, _("還原預設"), B_GHOST)) bk_default_excludes(W.excl, BK_MAXEXC, &W.nexcl);
	y += 52;
	txt(cr, x, y + 14, 13.5, 0, P.text, _("大檔案："));
	segment(cr, x + 80, y, 32, maxsz_names, 4, &W.maxsel);
	y += 56;
	return y;
}
static double wiz_step1(cairo_t *cr, double x, double y, double w)
{
	int comp, pend;
	unsigned long long total = wiz_total(&comp, &pend);
	txt(cr, x, y + 12, 20, 1, P.text, _("要備份到哪裡？"));
	txt(cr, x, y + 38, 13, 0, P.dim, _("最好是另一顆硬碟（例如外接硬碟）；和資料在同一顆硬碟上，硬碟壞掉時就一起不見。"));
	y += 62;
	for (int i = 0; i < W.ndst; i++) {
		DCand *c = &W.dst[i];
		char msg[300]; int sev = dest_check(c, total, msg, sizeof msg);
		double rh = 82;
		int sel = W.dsel == i;
		card(cr, x, y, w, rh);
		if (sel) { box(cr, x - 1.5, y - 1.5, w + 3, rh + 3, 13, P.accent, 1); box(cr, x, y, w, rh, 11.5, P.card, 1); }
		if (hov(x, y, w, rh) && !sel) box(cr, x, y, w, rh, 11.5, P.hover, 0.5);
		ico_disk(cr, x + 20, y + 28, c->kind == BK_KIND_USB ? P.good : c->kind == BK_KIND_NET ? P.info : P.gray, c->removable);
		txte(cr, x + 56, y + 24, w - 340, 14.5, 1, P.text, c->label);
		char sub[300]; bk_fmt_bytes(c->avail, sub, sizeof sub);
		char t2[300], tt[40]; bk_fmt_bytes(c->total, tt, sizeof tt);
		snprintf(t2, sizeof t2, _("%s　可用 %s／共 %s　%s"), dest_kind_name(c), sub, tt, c->fstype);
		txte(cr, x + 56, y + 46, w - 100, 12.5, 0, P.dim, t2);
		badge(cr, sev == 0 ? S_OK : sev == 1 ? S_WARN : S_BAD, x + 28, y + 64, 6);
		txte(cr, x + 44, y + 64, w - 70, 12.5, 0, sev == 0 ? P.good : sev == 1 ? P.warn : P.bad, msg);
		if (c->kind == BK_KIND_LOCAL && !c->removable && !c->mnt[0] && sev != 2) { }
		if (sel) badge(cr, S_OK, x + w - 28, y + 24, 9);
		if (clk(x, y, w, rh)) { W.dsel = i; if (!c->hardlink) W.mode = BK_MODE_ARCHIVE; else if (W.mode == BK_MODE_ARCHIVE && !W.encrypt) W.mode = BK_MODE_SNAP; wiz_name_auto(); }
		y += rh + 10;
	}
	if (W.ndst == 1) { txte(cr, x, y + 8, w, 12.5, 0, P.dim, _("沒有偵測到外接硬碟。插上硬碟之後按「重新偵測」，或選下面的自訂位置。")); y += 28; }
	if (button(cr, x, y, 110, 32, _("重新偵測"), B_NORMAL)) { int keep = W.dsel >= 0 ? 1 : 0; (void)keep; char sel[BK_PATH] = ""; if (W.dsel >= 0) bk_cpy(sel, sizeof sel, W.dst[W.dsel].path); wiz_scan_dests(); W.dsel = -1; for (int i = 0; i < W.ndst; i++) if (!strcmp(W.dst[i].path, sel)) W.dsel = i; }
	if (button(cr, x + 122, y, 190, 32, _("選擇其他資料夾…"), B_NORMAL)) open_folder(FT_CUSTOM_DEST, bk_home());
	txt(cr, x + 326, y + 16, 12.5, 0, P.dim, _("網路位置請先掛載（SMB、NFS、sshfs）再選它；SSH 目的地目前還不支援。"));
	y += 56;
	/* 備份格式 */
	DCand *c = W.dsel >= 0 ? &W.dst[W.dsel] : NULL;
	card(cr, x, y, w, 78);
	txt(cr, x + 20, y + 24, 14, 1, P.text, _("備份格式"));
	int forced = c && !c->hardlink;
	const char *fm[2] = { N_("快照（建議）"), N_("封存檔（tar＋壓縮）") };
	if (forced) W.mode = BK_MODE_ARCHIVE;
	int mm = W.mode;
	if (segment(cr, x + 130, y + 8, 32, fm, 2, &mm) && !forced) { W.mode = mm; if (mm == BK_MODE_SNAP) W.encrypt = 0; }
	para(cr, x + 20, y + 44, w - 40, 12.5, P.dim, 18, W.mode == BK_MODE_SNAP ? _("每次備份是一個完整的資料夾，用檔案管理員就能瀏覽；沒有變的檔案共用硬連結，不佔額外空間。") : _("每次備份壓縮成一個 .tar 檔，可以選擇加密；不需要檔案系統支援硬連結，但每次都是完整備份，比較佔空間。"), 1);
	y += 94;
	return y;
}
static double wiz_step2(cairo_t *cr, double x, double y, double w)
{
	txt(cr, x, y + 12, 20, 1, P.text, _("多久備份一次，保留多久？"));
	txt(cr, x, y + 38, 13, 0, P.dim, _("時間到會由系統排程自動備份；電腦關機時錯過的，開機後會補跑。"));
	y += 66;
	int fh = 150 + (W.freq == BK_FREQ_WEEKLY || W.freq == BK_FREQ_MONTHLY ? 48 : 0);
	card(cr, x, y, w, fh);
	txt(cr, x + 20, y + 24, 14.5, 1, P.text, _("頻率"));
	static const char *const fr[6] = { N_("每小時"), N_("每天"), N_("每週"), N_("每月"), N_("外接硬碟插上時"), N_("手動") };
	static const int fmap[6] = { BK_FREQ_HOURLY, BK_FREQ_DAILY, BK_FREQ_WEEKLY, BK_FREQ_MONTHLY, BK_FREQ_MOUNT, BK_FREQ_MANUAL };
	int fi = 1; for (int i = 0; i < 6; i++) if (fmap[i] == W.freq) fi = i;
	if (segment(cr, x + 20, y + 40, 34, fr, 6, &fi)) W.freq = fmap[fi];
	double ty = y + 94;
	if (W.freq == BK_FREQ_WEEKLY) { static const char *const wd[7] = { N_("週一"), N_("週二"), N_("週三"), N_("週四"), N_("週五"), N_("週六"), N_("週日") }; int v = W.weekday - 1; txt(cr, x + 20, ty + 17, 13.5, 0, P.text, _("星期")); if (segment(cr, x + 100, ty, 34, wd, 7, &v)) W.weekday = v + 1; ty += 48; }
	if (W.freq == BK_FREQ_MONTHLY) { txt(cr, x + 20, ty + 17, 13.5, 0, P.text, _("每月")); stepper(cr, x + 100, ty, &W.monthday, 1, 28, _("%d 日")); ty += 48; }
	if (W.freq == BK_FREQ_HOURLY) { txt(cr, x + 20, ty + 17, 13.5, 0, P.text, _("每小時的第")); stepper(cr, x + 130, ty, &W.minute, 0, 59, _("%d 分")); }
	else if (W.freq != BK_FREQ_MANUAL && W.freq != BK_FREQ_MOUNT) { txt(cr, x + 20, ty + 17, 13.5, 0, P.text, _("時間")); stepper(cr, x + 100, ty, &W.hour, 0, 23, "%02d 時"); stepper(cr, x + 280, ty, &W.minute, 0, 59, "%02d 分"); txt(cr, x + 470, ty + 17, 12.5, 0, P.dim, _("預設凌晨 2 點，電腦通常沒人用")); }
	else if (W.freq == BK_FREQ_MOUNT) para(cr, x + 20, ty, w - 40, 12.5, P.dim, 19, _("備份用的外接硬碟插上之後，每 30 分鐘內會偵測到並備份一次（目的地沒接上時會立刻結束，不耗電）。一次插上只備份一次。"), 1);
	else para(cr, x + 20, ty, w - 40, 12.5, P.dim, 19, _("不自動備份，需要時按「立即備份」。很容易忘記，建議選一個頻率。"), 1);
	y += fh + 16;
	/* 保留 */
	card(cr, x, y, w, 232);
	txt(cr, x + 20, y + 24, 14.5, 1, P.text, _("保留多久"));
	{
		double c3 = (w - 40) / 3;
		txt(cr, x + 20, y + 58, 13.5, 0, P.text, _("每天一份，保留最近"));
		stepper(cr, x + 20, y + 70, &W.kd, 0, 99, _("%d 天"));
		txt(cr, x + 20 + c3, y + 58, 13.5, 0, P.text, _("每週一份，保留"));
		stepper(cr, x + 20 + c3, y + 70, &W.kw, 0, 99, _("%d 週"));
		txt(cr, x + 20 + c3 * 2, y + 58, 13.5, 0, P.text, _("每月一份，保留"));
		stepper(cr, x + 20 + c3 * 2, y + 70, &W.km, 0, 99, _("%d 月"));
	}
	int comp, pend; unsigned long long tot = wiz_total(&comp, &pend);
	int nsnap = W.kd + W.kw + W.km;
	char lo[32], hi[32]; bk_fmt_bytes(tot, lo, sizeof lo); bk_fmt_bytes(tot + (unsigned long long)((double)tot * 0.05 * (nsnap > 0 ? nsnap - 1 : 0)), hi, sizeof hi);
	char b[400];
	if (W.mode == BK_MODE_ARCHIVE) snprintf(b, sizeof b, _("封存模式每份都是完整的壓縮檔，保留 %d 份大約會佔用 %s（沒壓縮前的資料量乘以份數）。"), nsnap, nsnap ? fmt_bytes(tot * (unsigned long long)nsnap) : lo);
	else snprintf(b, sizeof b, _("大約會佔用 %s ～ %s：第一份是全部資料，之後只多出有變動的檔案（沒變的共用硬連結）。照每天約 5%% 的檔案有變動估計。"), lo, hi);
	para(cr, x + 20, y + 120, w - 40, 13, P.dim, 20, b, 1);
	checkbox(cr, x + 20, y + 184, _("空間不足時，自動刪掉最舊的快照（預設關閉）"), &W.autoprune, w - 40);
	para(cr, x + 50, y + 196, w - 70, 12, P.dim, 18, _("關閉時，空間不夠就停止備份並通知你，不會動既有的備份。"), 1);
	y += 248;
	/* 其他選項 */
	card(cr, x, y, w, 240);
	txt(cr, x + 20, y + 24, 14.5, 1, P.text, _("其他選項"));
	double oy = y + 56;
	checkbox(cr, x + 20, oy, _("只在插電時備份"), &W.onlyac, (w - 60) / 2); checkbox(cr, x + 20 + (w - 40) / 2, oy, _("低優先權（不拖慢你正在做的事）"), &W.lowprio, (w - 60) / 2); oy += 36;
	checkbox(cr, x + 20, oy, _("備份後快速驗證（比對檔案數與抽樣內容）"), &W.verify, w - 40); oy += 36;
	txt(cr, x + 20, oy + 16, 13.5, 0, P.text, _("通知"));
	static const char *const nt[3] = { N_("只在失敗時"), N_("每次都通知"), N_("不通知") };
	segment(cr, x + 100, oy, 32, nt, 3, &W.notify); oy += 48;
	int can_enc = W.mode == BK_MODE_ARCHIVE;
	int en = W.encrypt && can_enc;
	if (can_enc) { if (checkbox(cr, x + 20, oy, _("用密碼加密（gpg）"), &en, w - 40)) { W.encrypt = en; if (en) W.freq = BK_FREQ_MANUAL; } }
	else { txte(cr, x + 20, oy, w - 40, 13, 0, P.dim, _("加密只能用在「封存檔」格式（上一步可以選）；也可以把備份放在已加密的硬碟上。")); }
	if (en) para(cr, x + 50, oy + 14, w - 70, 12, P.warn, 18, _("密碼不會存在這台電腦上，每次備份與還原都要你輸入；忘記就無法找回。加密的備份只能手動執行。"), 1);
	y += 256;
	/* 計畫名稱 */
	txt(cr, x, y + 18, 13.5, 0, P.text, _("計畫名稱"));
	wiz_name_auto();
	if (input(cr, x + 100, y, w - 100, 36, W.name, sizeof W.name, 820, _("例如：文件 → 外接硬碟"), 0)) W.name_edited = 1;
	y += 56;
	return y;
}
static double wiz_step3(cairo_t *cr, double x, double y, double w)
{
	BkPlan p; wiz_build_plan(&p);
	int comp, pend; unsigned long long tot = wiz_total(&comp, &pend);
	txt(cr, x, y + 12, 20, 1, P.text, _("確認"));
	txt(cr, x, y + 38, 13, 0, P.dim, _("看一下摘要，沒問題就儲存。之後隨時可以在備份頁修改。"));
	y += 66;
	card(cr, x, y, w, 330);
	double ly = y + 32, lx = x + 24;
	char b[400], s1[300], s2[200];
	txt(cr, lx, ly, 12.5, 0, P.dim, _("備份什麼"));
	s1[0] = 0;
	{
		int home = 0, nn = 0;
		for (int i = 0; i < W.ntpl; i++) if (W.tpl[i].on && !strcmp(W.tpl[i].id, "home")) home = 1;
		for (int i = 0; i < W.ntpl; i++) {
			if (!W.tpl[i].on || !W.tpl[i].exists || (home && strcmp(W.tpl[i].id, "home") && strcmp(W.tpl[i].id, "system"))) continue;
			size_t l = strlen(s1); snprintf(s1 + l, sizeof s1 - l, "%s%s", nn++ ? "、" : "", _(W.tpl[i].name));
		}
		for (int i = 0; i < W.ncustom; i++) { size_t l = strlen(s1); if (l > 200) break; const char *bn = strrchr(W.custom[i], '/'); snprintf(s1 + l, sizeof s1 - l, "%s%s", nn++ ? "、" : "", bn ? bn + 1 : W.custom[i]); }
	}
	snprintf(b, sizeof b, _("%s　（%s%s）"), s1, comp ? "" : "≥ ", pend ? _("估計中…") : fmt_bytes(tot));
	txte(cr, lx + 130, ly, w - 180, 14, 1, P.text, b); ly += 36;
	txt(cr, lx, ly, 12.5, 0, P.dim, _("備份到"));
	snprintf(b, sizeof b, "%s　(%s)", W.dsel >= 0 ? W.dst[W.dsel].label : "—", W.dsel >= 0 ? W.dst[W.dsel].path : "");
	txte(cr, lx + 130, ly, w - 180, 14, 1, P.text, b); ly += 36;
	txt(cr, lx, ly, 12.5, 0, P.dim, _("格式"));
	txte(cr, lx + 130, ly, w - 180, 14, 1, P.text, p.mode == BK_MODE_SNAP ? _("快照（可用檔案管理員瀏覽）") : p.encrypt ? _("封存檔，加密") : _("封存檔（tar＋壓縮）")); ly += 36;
	txt(cr, lx, ly, 12.5, 0, P.dim, _("多久一次"));
	sched_text(&p, s2, sizeof s2);
	time_t nx = bk_next_run(&p, now_);
	snprintf(b, sizeof b, _("%s　下次：%s"), s2, nx ? fmt_when(nx) : "—");
	txte(cr, lx + 130, ly, w - 180, 14, 1, P.text, b); ly += 36;
	txt(cr, lx, ly, 12.5, 0, P.dim, _("保留"));
	snprintf(b, sizeof b, _("最近 %d 天每天一份、%d 週每週一份、%d 個月每月一份"), p.keep_d, p.keep_w, p.keep_m);
	txte(cr, lx + 130, ly, w - 180, 14, 1, P.text, b); ly += 36;
	txt(cr, lx, ly, 12.5, 0, P.dim, _("第一次備份"));
	long secs = (long)(tot / (60ULL << 20));
	snprintf(b, sizeof b, _("約 %s（依硬碟速度而定；之後只傳有變動的檔案，通常很快）"), secs < 60 ? _("1 分鐘內") : fmt_eta(secs));
	txte(cr, lx + 130, ly, w - 180, 14, 1, P.text, b); ly += 36;
	txt(cr, lx, ly, 12.5, 0, P.dim, _("不備份"));
	snprintf(b, sizeof b, _("%d 項排除規則%s"), p.nexcl, p.maxsize_mb ? _("，並略過大檔案") : "");
	txte(cr, lx + 130, ly, w - 180, 14, 0, P.text, b); ly += 36;
	y += 346;
	if (W.sysexp) {
		if (is_admin_user()) para(cr, x, y, w, 12.5, P.warn, 19, _("你勾選了「系統設定」：按儲存後會跳出密碼視窗，輸入你自己的密碼，由 pomelo-backup-admin 安裝每天一次的匯出（只讀 /etc 與套件清單）。不同意的話，這一項就不會有內容，其他備份照常進行。"), 1);
		else para(cr, x, y, w, 12.5, P.warn, 19, _("你勾選了「系統設定」，但你的帳號沒有 sudo 管理員權限：按儲存後會跳出密碼視窗，要輸入有 sudo 權限的管理員帳號的密碼（不是你自己的）。沒有的話請取消這一項，其他備份照常進行，你自己的檔案不需要管理員權限。"), 1);
		y += 52;
	}
	if (p.encrypt) { para(cr, x, y, w, 12.5, P.warn, 19, _("加密的備份只能手動執行（按「立即備份」會問你密碼）。記好密碼：忘記就無法找回。"), 1); y += 40; }
	/* 防呆檢查 */
	char er[300] = "";
	if (bk_plan_validate(&p, er, sizeof er)) { para(cr, x, y, w, 13, P.bad, 20, er, 1); y += 30; }
	else if (bk_check_overlap(&p, er, sizeof er)) { para(cr, x, y, w, 13, P.bad, 20, er, 1); y += 44; }
	return y;
}
static double page_wizard(cairo_t *cr, double cx, double cw)
{
	double pad = 32, x = cx + pad, w = cw - pad * 2, y = 24;
	txt(cr, x, y + 12, 12.5, 0, P.dim, W.editing ? _("編輯備份計畫") : _("設定備份"));
	if (button(cr, x + w - 90, y - 4, 90, 32, _("取消"), B_GHOST)) { wiz_close(); return 0; }
	step_bar(cr, x, y + 52, w, W.step);
	y += 92;
	switch (W.step) {
	case 0: y = wiz_step0(cr, x, y, w); break;
	case 1: y = wiz_step1(cr, x, y, w); break;
	case 2: y = wiz_step2(cr, x, y, w); break;
	default: y = wiz_step3(cr, x, y, w); break;
	}
	/* 下方按鈕 */
	BkPlan p; int ok = 1; char er[300];
	if (W.step == 0) ok = wiz_nsources() > 0;
	if (W.step == 1) { int c2, p2; unsigned long long t = wiz_total(&c2, &p2); char m[300]; ok = W.dsel >= 0 && dest_check(&W.dst[W.dsel], t, m, sizeof m) != 2; }
	if (W.step == 3) { wiz_build_plan(&p); ok = bk_plan_validate(&p, er, sizeof er) == 0 && bk_check_overlap(&p, er, sizeof er) == 0; }
	double by = y + 10;
	if (W.step > 0 && button(cr, x, by, 110, 40, _("上一步"), B_NORMAL)) W.step--;
	if (W.step < 3) {
		if (!ok) { box(cr, x + w - 130, by, 130, 40, 8, P.card, 0.6); txtc(cr, x + w - 65, by + 20, 13, 0, P.dim, _("下一步")); txte(cr, x + w - 130 - 440, by + 20, 420, 12.5, 0, P.warn, W.step == 0 ? _("請至少選一項要備份的東西") : _("請選一個可以用的備份位置")); }
		else if (button(cr, x + w - 130, by, 130, 40, _("下一步"), B_PRIMARY)) { if (W.step == 0) { wiz_scan_dests(); if (W.dsel < 0) { for (int i = 0; i < W.ndst; i++) if (W.dst[i].kind != BK_KIND_LOCAL) { W.dsel = i; break; } } if (W.dsel >= 0 && !W.dst[W.dsel].hardlink) W.mode = BK_MODE_ARCHIVE; wiz_name_auto(); } W.step++; scroll_[0] = 0; }
	} else {
		if (button(cr, x + w - 130, by, 130, 40, _("只儲存"), B_NORMAL) && ok) wiz_finish(0);
		const char *l = _("儲存並現在備份第一次"); double bw = btn_w(cr, l) + 24;
		if (button(cr, x + w - 130 - 12 - bw, by, bw, 40, l, ok ? B_PRIMARY : B_NORMAL) && ok) wiz_finish(1);
	}
	return by + 70;
}
