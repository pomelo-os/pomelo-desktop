/* SPDX-License-Identifier: GPL-3.0-or-later */
/* panel-wl.c — pomelo-panel 的原生 Wayland 後端（layer-shell；Wayland 轉移階段 3 第 7 步，0.40）
 *
 * 由 pomelo-panel.c 在 main() 之前 #include，直接用那邊的 static 狀態與畫圖函式：
 *   選單列：每個螢幕一個 top 層的 layer 視窗（貼上、左、右，保留 bar_h）；
 *   Dock：top 層、貼底置中，不自動隱藏時保留它的高度；自動隱藏時收起來＝把視窗拆掉；
 *   感應區：每個螢幕底邊 2 點高的透明 layer 視窗，滑鼠碰到（PMW_ENTER）就把 Dock 搬過去／叫出來；
 *   提示框：overlay 層，用邊距擺在 Dock 圖示上方；
 *   桌布：background 層，每個螢幕一張（pm_desktop_image），右鍵開桌面選單；
 *   視窗清單：wlr-foreign-toplevel（libpomelo 的 pmwl_toplevels），X 視窗與原生視窗 compositor 都會列；
 *   還在 X 上的程式（pomelo-input 的中英狀態、播放器、錄影、compositor 的 _POMELO_SPAWN）照舊讀 X 根視窗屬性，
 *   所以有 DISPLAY 時 X 連線照開，只是不在 X 上開視窗；XEmbed 系統匣（把 X 視窗嵌進選單列）在原生模式做不到，只有 SNI。 */

#define WLMAX 8
static PmWl *wbar[WLMAX], *wdesk[WLMAX], *whot[WLMAX], *wdock, *wtip;
static int wl_nout, wl_dock_out = -1;

static void popup(const MenuItem *m, int n, int gx, int gy)
{
	if (native) wl_popup(m, n, gx, gy);
	else pm_popup(m, n, gx, gy);
}

/* 螢幕清單：原生模式自己填 libpomelo 的 mons／pmon／sw／sh（X 版是 pm_update_monitors） */
static void wl_sync_outputs(void)
{
	nmons = pmwl_outputs(mons, (int)LEN(mons));
	if (nmons <= 0) { nmons = 1; mons[0] = (Rect){ 0, 0, 1280, 800 }; }
	wl_nout = MIN(nmons, WLMAX);
	pmon = 0;   /* 主要顯示器：包含原點的那個（pomelo-display 也把左上角那個當主要） */
	for (int i = 0; i < nmons; i++)
		if (mons[i].x <= 0 && mons[i].y <= 0 && mons[i].x + mons[i].w > 0 && mons[i].y + mons[i].h > 0) pmon = i;
	int x1 = 0, y1 = 0;
	for (int i = 0; i < nmons; i++) { x1 = MAX(x1, mons[i].x + mons[i].w); y1 = MAX(y1, mons[i].y + mons[i].h); }
	sw = x1; sh = y1;
}

/* ---- 選單列 ---- */

static void wl_paint_bar(int i)
{
	if (i < 0 || i >= WLMAX || !wbar[i]) return;
	int W, H;
	cairo_t *cr = pmwl_begin(wbar[i], &W, &H);
	if (!cr) return;
	bar_paint(cr, i, W, i == pmon);
	pmwl_end(wbar[i], cr);
}
static void wl_draw_bars(void) { for (int i = 0; i < wl_nout; i++) wl_paint_bar(i); }

/* ---- Dock ---- */

static int wl_dock_excl(void) { return dock_show && !dock_autohide ? dock_h() + dock_gap() + 4 : 0; }

static void wl_draw_dock(void)
{
	if (!wdock) return;
	int W, H;
	cairo_t *cr = pmwl_begin(wdock, &W, &H);
	if (!cr) return;
	dock_paint(cr, H, 1);
	pmwl_end(wdock, cr);
}

/* dock_layout() 已經算好 dock_w；Dock 換了螢幕就重建 */
static void wl_dock_update(void)
{
	if (!dock_visible) return;
	int H = dock_h();
	if (wdock && wl_dock_out != dmon) { pmwl_destroy(wdock); wdock = NULL; }
	if (!wdock) {
		wdock = pmwl_layer("pomelo-dock", 2, dmon, PMWL_ANCHOR_BOTTOM, dock_w, H, 0, 0, dock_gap(), 0, wl_dock_excl(), 0);
		wl_dock_out = dmon;
		if (!wdock) return;
	} else {
		pmwl_layer_margin(wdock, 0, 0, dock_gap(), 0);
		pmwl_layer_exclusive(wdock, wl_dock_excl());
		pmwl_layer_resize(wdock, dock_w, H);
	}
	wl_draw_dock();
}
static void wl_dock_show(void) { dock_layout(); wl_dock_update(); }
static void wl_dock_hide(void) { if (wdock) { pmwl_destroy(wdock); wdock = NULL; } }

/* ---- 提示框 ---- */

static void wl_tip_hide(void) { if (wtip) { pmwl_destroy(wtip); wtip = NULL; } }

static void wl_tip_show(int i, int w, int h)
{
	wl_tip_hide();
	Rect *P = &mons[dmon];
	int dx = (P->w - dock_w) / 2 + tip_item_x(i) + dock_icon / 2 - w / 2;
	dx = MAX(4, MIN(dx, P->w - w - 4));
	wtip = pmwl_layer("pomelo-tip", 3, dmon, PMWL_ANCHOR_BOTTOM | PMWL_ANCHOR_LEFT, w, h, 0, 0, dock_h() + dock_gap() + 8, dx, -1, 0);
	if (!wtip) return;
	pmwl_input_region(wtip, 0, 0, 1, 1);   /* 幾乎不收滑鼠：滑鼠移到提示框上不算離開 Dock */
	cairo_t *cr = pmwl_begin(wtip, NULL, NULL);
	if (!cr) return;
	tip_paint(cr, i, w, h, 1);
	pmwl_end(wtip, cr);
}

/* ---- 感應區、位置 ---- */

static void wl_place_hots(void)
{
	for (int i = 0; i < WLMAX; i++) {
		int want = i < wl_nout && dock_show && (i != dmon || dock_autohide);
		if (!want) { if (whot[i]) { pmwl_destroy(whot[i]); whot[i] = NULL; } continue; }
		if (whot[i]) continue;
		whot[i] = pmwl_layer("pomelo-hot", 2, i, PMWL_ANCHOR_BOTTOM | PMWL_ANCHOR_LEFT | PMWL_ANCHOR_RIGHT, 0, 2, 0, 0, 0, 0, -1, 0);
		if (whot[i]) pmwl_clear(whot[i]);
	}
}

static void wl_place_dock(void)
{
	wl_place_hots();
	dock_update();
}

static void wl_place_bar(void)
{
	for (int i = 0; i < WLMAX; i++) {
		if (i < wl_nout && !wbar[i])
			wbar[i] = pmwl_layer("pomelo-bar", 2, i, PMWL_ANCHOR_TOP | PMWL_ANCHOR_LEFT | PMWL_ANCHOR_RIGHT, 0, bar_h, 0, 0, 0, 0, bar_h, 0);
		else if (i >= wl_nout && wbar[i]) { pmwl_destroy(wbar[i]); wbar[i] = NULL; }
	}
	wl_place_dock();
	wl_draw_bars();
}

/* ---- 桌布 ---- */

static void wl_paint_desk(int i)
{
	if (!wdesk[i]) return;
	int W, H;
	cairo_t *cr = pmwl_begin(wdesk[i], &W, &H);
	if (!cr) return;
	pm_rgb(cr, 0x000000);
	cairo_paint(cr);
	cairo_surface_t *img = pm_desktop_image(W, H);   /* 圖片或 Pomelo 漸層（啟動器、鎖定畫面也用同一個） */
	if (img) {
		cairo_set_source_surface(cr, img, 0, 0);
		cairo_paint(cr);
		cairo_surface_destroy(img);
	}
	pmwl_end(wdesk[i], cr);
}

static void wl_draw_desktop(void)
{
	int none = !strcmp(pm_conf_get("desktop.wallpaper", "gradient"), "none");   /* 「無」：讓 compositor 自己的漸層露出來 */
	for (int i = 0; i < WLMAX; i++) {
		if (none || i >= wl_nout) { if (wdesk[i]) { pmwl_destroy(wdesk[i]); wdesk[i] = NULL; } continue; }
		if (!wdesk[i]) wdesk[i] = pmwl_layer("pomelo-desktop", 0, i, PMWL_ANCHOR_TOP | PMWL_ANCHOR_BOTTOM | PMWL_ANCHOR_LEFT | PMWL_ANCHOR_RIGHT,
		                                    0, 0, 0, 0, 0, 0, -1, 0);
		wl_paint_desk(i);
	}
}

/* ---- 選單：全域座標 → 掛在哪個 layer 視窗、視窗裡的座標 ---- */

static void wl_popup(const MenuItem *m, int n, int gx, int gy)
{
	Rect r;
	int o = pmwl_output_at(gx, gy, &r);
	if (o < 0) { o = bmon >= 0 && bmon < nmons ? bmon : 0; r = mons[o]; }
	Rect *P = &mons[dmon];
	int dock_top = P->y + P->h - dock_h() - dock_gap();
	if (wdock && o == dmon && gy >= dock_top - 400) {   /* Dock 附近的選單：掛在 Dock 下（座標相對於 Dock） */
		int dx = P->x + (P->w - dock_w) / 2;
		pmwl_menu(wdock, m, n, gx - dx, gy - dock_top);
	} else if (o < WLMAX && wbar[o]) {
		pmwl_menu(wbar[o], m, n, gx - r.x, gy - r.y);
	}
}

/* ---- 視窗清單（foreign-toplevel） ---- */

static void update_wins_wl(void)
{
	static PmwToplevel tl[256];
	int cnt = pmwl_toplevels(tl, (int)LEN(tl));
	Win nw[256];
	int nn = 0, unknown = 0;
	Window act = None;
	for (int i = 0; i < cnt && nn < (int)LEN(nw); i++) {
		if (tl[i].activated && !act) act = (Window)tl[i].id;
		Win *old = find_win((Window)tl[i].id), x;
		if (old) { x = *old; old->icon = NULL; }   /* 圖示移到新陣列 */
		else {
			memset(&x, 0, sizeof x);
			x.w = (Window)tl[i].id;
			snprintf(x.cls, sizeof x.cls, "%s", tl[i].app_id);
			x.app = pm_app_by_class(x.cls, "");
			if (!x.app) x.app = pm_app_by_id(x.cls);
			const char *tail = strrchr(x.cls, '.');
			if (!x.app && tail) x.app = pm_app_by_class(tail + 1, "");
		}
		snprintf(x.title, sizeof x.title, "%s", tl[i].title);
		x.hidden = tl[i].minimized;
		x.maxed = tl[i].maximized;
		x.fs = tl[i].fullscreen;
		x.ws = tl[i].workspace;
		x.skip = tl[i].parent != 0;   /* 對話框不上 Dock */
		if (!old) {
			if (!x.app && !x.skip) unknown = 1;
			read_icon(&x);
		}
		nw[nn++] = x;
	}
	for (int i = 0; i < nwins; i++)
		if (wins[i].icon) cairo_surface_destroy(wins[i].icon);
	memcpy(wins, nw, nn * sizeof *wins);
	nwins = nn;
	int k = 0;
	for (int i = 0; i < nmru; i++)
		if (find_win(mru[i])) mru[k++] = mru[i];
	nmru = k;
	if (unknown && pm_now_ms() - last_rescan > 30000) rescan_apps();
	if (act != active) {
		active = act;
		if (active) mru_touch(active);
	}
}

/* ---- 事件 ---- */

static int wl_index(PmWl **arr, PmWl *w) { for (int i = 0; i < WLMAX; i++) if (w && arr[i] == w) return i; return -1; }

static void handle_wl(PmwEvent *ev)
{
	int bi = wl_index(wbar, ev->win), hi = wl_index(whot, ev->win), di = wl_index(wdesk, ev->win);
	switch (ev->type) {
	case PMW_CONF: apply_settings(); break;
	case PMW_OUTPUTS: wl_sync_outputs(); place_bar(); draw_desktop(); break;
	case PMW_TOPLEVELS: ws_refresh(); update_wins(); st_tick(); dock_update(); draw_bar(); break;
	case PMW_WORKSPACE: ws_refresh(); dock_update(); draw_bar(); break;
	case PMW_EXPOSE: case PMW_SIZE:
		if (bi >= 0) wl_paint_bar(bi);
		else if (ev->win == wdock) wl_draw_dock();
		else if (di >= 0) wl_paint_desk(di);
		else if (hi >= 0) pmwl_clear(whot[hi]);
		else if (ev->win == wtip && tip_item >= 0) {
			int w, h;
			tip_measure(tip_item, &w, &h);
			cairo_t *cr = pmwl_begin(wtip, NULL, NULL);
			if (cr) { tip_paint(cr, tip_item, w, h, 1); pmwl_end(wtip, cr); }
		}
		break;
	case PMW_DOWN: case PMW_SCROLL:
		if (bi >= 0) {
			wl_paint_bar(bi);   /* 算出這條選單列上各個圖示的位置（也把 bmon 設成這個螢幕） */
			bar_click(bi, (int)pm_rtl_x(mons[bi].w, ev->x), ev->button, ev->state, mons[bi].x + ev->x, mons[bi].y + ev->y);
		} else if (ev->win == wdock) {
			if (ev->type == PMW_DOWN) dock_down((int)pm_rtl_x(dock_w, ev->x), ev->y, ev->button, ev->state, mons[dmon].x + (mons[dmon].w - dock_w) / 2 + ev->x);
		} else if (di >= 0 && ev->type == PMW_DOWN && ev->button == 3) {
			int n;
			const MenuItem *dm = pm_desktop_menu_items(&n);
			pmwl_menu(wdesk[di], dm, n, ev->x, ev->y);
		}
		break;
	case PMW_MOTION:
		if (ev->win == wdock) {
			if (dd.st) dock_move((int)pm_rtl_x(dock_w, ev->x), ev->y);
			else tip_show(dock_hit((int)pm_rtl_x(dock_w, ev->x)));
		}
		break;
	case PMW_UP:
		if (dd.st && ev->button == 1) dock_up((int)pm_rtl_x(dock_w, ev->x), ev->y, ev->win == wdock);
		break;
	case PMW_ENTER:
		if (ev->win == wdock && dd.st == 2) { dd.left = 0; dd.out = 0; }
		if (hi >= 0) hot_enter(hi);
		else if (ev->win == wdock && dock_autohide) hide_at = 0;
		break;
	case PMW_LEAVE:
		if (ev->win == wdock && dd.st == 2) { dd.left = 1; dd.out = 1; draw_dock(); }
		if (ev->win == wdock) {
			tip_hide();
			if (dock_autohide) hide_at = pm_now_ms() + 400;
		}
		break;
	case PMW_CLOSE:   /* 那個螢幕拔掉了（PMW_OUTPUTS 會接著來，重建） */
		if (bi >= 0) { pmwl_destroy(wbar[bi]); wbar[bi] = NULL; }
		else if (ev->win == wdock) { pmwl_destroy(wdock); wdock = NULL; }
		else if (di >= 0) { pmwl_destroy(wdesk[di]); wdesk[di] = NULL; }
		else if (hi >= 0) { pmwl_destroy(whot[hi]); whot[hi] = NULL; }
		else if (ev->win == wtip) { pmwl_destroy(wtip); wtip = NULL; tip_item = -1; }
		break;
	}
}

/* 還在 X 上的程式寫在根視窗的狀態 */
static void handle_x_native(XEvent *ev)
{
	if (ev->type != PropertyNotify || ev->xproperty.window != pm_root) return;
	XPropertyEvent *e = &ev->xproperty;
	if (e->atom == atom[PomeloSpawn]) { if (e->state == PropertyNewValue) run_spawns(); return; }
	static Atom a_mode, a_label, a_rec, a_ps;
	if (!a_ps) {
		a_ps = XInternAtom(dpy, "_POMELO_PLAYER_STATE", False);
		a_mode = XInternAtom(dpy, "_POMELO_INPUT_MODE", False);
		a_label = XInternAtom(dpy, "_POMELO_INPUT_LABEL", False);
		a_rec = XInternAtom(dpy, "_POMELO_RECORDING", False);
	}
	if (e->atom == a_mode || e->atom == a_label || e->atom == a_rec || e->atom == a_ps) draw_bar();
}

static int wl_main(void)
{
	if (dpy) {
		XInternAtoms(dpy, (char **)atomnames, AtomLast, False, atom);
		XSelectInput(dpy, pm_root, PropertyChangeMask);
		run_spawns();   /* 登入後、面板還沒開好之前按的快捷鍵 */
	}
	sni_popup = popup;
	wl_sync_outputs();
	load_pins();
	last_rescan = pm_now_ms();
	update_wins();
	read_network();
	read_volume();
	start_pactl();
	place_bar();
	draw_desktop();
	dock_set_visible(dock_show && !dock_autohide);
	sni_init();   /* 新式系統匣：已經有別的 watcher 就不做 */

	long last_net = pm_now_ms();
	int mfd = open("/proc/self/mounts", O_RDONLY | O_CLOEXEC);
	read_media();
	const char *hm = getenv("HOME") ? getenv("HOME") : "/";
	snprintf(trash_dir, sizeof trash_dir, "%s/.local/share/Trash/files", hm);
	snprintf(trash_info_dir, sizeof trash_info_dir, "%s/.local/share/Trash/info", hm);
	for (const char *d0 = trash_dir; d0; d0 = d0 == trash_dir ? trash_info_dir : NULL) {
		char dir[PATH_MAX];
		snprintf(dir, sizeof dir, "%s", d0);
		for (char *c = dir + 1; *c; c++) if (*c == '/') { *c = 0; mkdir(dir, 0700); *c = '/'; }
		mkdir(dir, 0700);
	}
	read_trash();
	dock_update();
	/* 螢幕使用時間的閒置計數器：X 連線有的話照用（compositor 有輸入時會把它歸零） */
	int sev, ser, smaj, smin, nc = 0;
	if (dpy && XSyncQueryExtension(dpy, &sev, &ser) && XSyncInitialize(dpy, &smaj, &smin)) {
		XSyncSystemCounter *cs = XSyncListSystemCounters(dpy, &nc);
		for (int i = 0; i < nc; i++) if (!strcmp(cs[i].name, "IDLETIME")) idle_counter = cs[i].counter;
		if (cs) XSyncFreeSystemCounterList(cs);
	}
	st_tick();
	long last_st = pm_now_ms();
	int tfd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (tfd >= 0) inotify_add_watch(tfd, trash_dir, IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO);
	int ready_sent = 0;
	for (;;) {
		if (!ready_sent) {   /* 第一次畫好了：pomelo-session 等這個才啟動其他自動啟動的程式 */
			if (dpy) {
				long me = (long)getpid();
				XChangeProperty(dpy, pm_root, XInternAtom(dpy, "_POMELO_PANEL_READY", False), XA_CARDINAL, 32,
				                PropModeReplace, (unsigned char *)&me, 1);
				XFlush(dpy);
			}
			ready_sent = 1;
		}
		time_t now = time(NULL);
		long wait = (60 - now % 60) * 1000L;
		long tnow = pm_now_ms();
		wait = MIN(wait, MAX(0, last_net + 10000 - tnow));
		if (hide_at) wait = MAX(0, MIN(wait, hide_at - tnow));
		if (pactl_retry) wait = MAX(0, MIN(wait, pactl_retry - tnow));
		if (rec_since) wait = MIN(wait, 1000 - tnow % 1000 + 5);
		long sw2 = sni_wait(tnow);
		if (sw2 >= 0) wait = MIN(wait, sw2);

		struct pollfd pf[24];
		int np = 0, ix = -1, ipa = -1, imf = -1, itf = -1;
		if (dpy) { ix = np; pf[np++] = (struct pollfd){ ConnectionNumber(dpy), POLLIN, 0 }; }
		int pfd = pactl_sub ? fileno(pactl_sub) : -1;
		if (pfd >= 0) { ipa = np; pf[np++] = (struct pollfd){ pfd, POLLIN, 0 }; }
		if (mfd >= 0) { imf = np; pf[np++] = (struct pollfd){ mfd, POLLPRI, 0 }; }
		if (tfd >= 0) { itf = np; pf[np++] = (struct pollfd){ tfd, POLLIN, 0 }; }
		fd_set sr, swr;
		FD_ZERO(&sr); FD_ZERO(&swr);
		int maxfd = sni_fds(&sr, &swr, -1), sni_first = np;
		for (int fd = 0; fd <= maxfd && np < (int)LEN(pf); fd++) {
			short e = (FD_ISSET(fd, &sr) ? POLLIN : 0) | (FD_ISSET(fd, &swr) ? POLLOUT : 0);
			if (e) pf[np++] = (struct pollfd){ fd, e, 0 };
		}
		PmwEvent ev;
		if (pmwl_next_fds(&ev, wait, pf, np)) {
			handle_wl(&ev);
			while (pmwl_next(&ev, 0)) handle_wl(&ev);   /* 手上的事件一次處理完 */
		}
		while (dpy && XPending(dpy)) {
			XEvent xe;
			XNextEvent(dpy, &xe);
			handle_x_native(&xe);
		}
		fd_set rr, ww;
		FD_ZERO(&rr); FD_ZERO(&ww);
		for (int i = sni_first; i < np; i++) {
			if (pf[i].revents & (POLLIN | POLLHUP | POLLERR)) FD_SET(pf[i].fd, &rr);
			if (pf[i].revents & POLLOUT) FD_SET(pf[i].fd, &ww);
		}
		sni_handle(&rr, &ww, pm_now_ms());
		if (itf >= 0 && (pf[itf].revents & POLLIN)) {
			char tb[4096];
			while (read(tfd, tb, sizeof tb) > 0) ;
			if (read_trash()) dock_update();
		}
		int redraw = 0;
		if (imf >= 0 && (pf[imf].revents & POLLPRI)) {
			char tmp[4096];
			lseek(mfd, 0, SEEK_SET);
			while (read(mfd, tmp, sizeof tmp) > 0) ;
			if (read_media()) redraw = 1;
		}
		if (ipa >= 0 && (pf[ipa].revents & (POLLIN | POLLHUP))) {
			char line[256];
			int changed = 0, eof = 0;
			for (;;) {
				if (!fgets(line, sizeof line, pactl_sub)) { eof = feof(pactl_sub); clearerr(pactl_sub); break; }
				if (strstr(line, "sink") || strstr(line, "server")) changed = 1;
			}
			if (eof) {
				fclose(pactl_sub);
				pactl_sub = NULL;
				waitpid(pactl_pid, NULL, WNOHANG);
				pactl_retry = pm_now_ms() + 10000;
			}
			if (changed) { read_volume(); redraw = 1; }
		}
		(void)ix;
		tnow = pm_now_ms();
		if (pactl_retry && tnow >= pactl_retry) { start_pactl(); read_volume(); redraw = 1; }
		if (tnow - last_net >= 10000) {
			int ok = net_kind, os = net_signal;
			read_network();
			last_net = tnow;
			if (ok != net_kind || os / 34 != net_signal / 34) redraw = 1;
		}
		if (hide_at && tnow >= hide_at) dock_set_visible(0);
		if (tnow - last_st >= 60000) { st_tick(); st_save(); last_st = tnow; }
		if (time(NULL) / 60 != now / 60) redraw = 1;
		if (rec_since && tnow / 1000 != (tnow - wait) / 1000) redraw = 1;
		if (sni_changed()) redraw = 1;
		if (redraw) draw_bar();
	}
	return 0;
}
