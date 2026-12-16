/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-launcher — Pomelo 啟動器
 *
 * 全螢幕列出所有應用程式（.desktop），可打字搜尋（支援輸入法），分頁瀏覽。
 * 點程式開啟；右鍵可保留在 Dock / 從 Dock 移除；點空白處或按 Esc 關閉。
 * 已經開著時再執行一次就會關閉（方便綁在快捷鍵上切換）。
 * Wayland 工作階段是 layer-shell 的 overlay 視窗（原生）；X11 工作階段是 override-redirect 視窗＋搶住鍵盤滑鼠。
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <pomelo-wl.h>
#include <sys/select.h>
#include <sys/wait.h>

#define ICON 72
#define CW   132
#define CH   124
#define GTOP 150    /* 方格上緣（搜尋框、分類頁籤在它上面） */

static Window win;
static Rect M;
static cairo_surface_t *bg;
static PmApp *apps;
static int napps;
static int vis[1024], nvis, page, sel = -1, cols, rows;
static cairo_surface_t *icons[1024];
static char icon_tried[1024];
static char query[256];
static int cat = -1;            /* 目前的分類頁籤：-1 = 全部，其餘是 PM_CAT_* */
static unsigned char acat[1024];   /* 每個程式的分類（自動對應，或使用者右鍵改過的） */
static int ccount[PM_CAT_N];    /* 各分類有幾個程式（沒有程式的頁籤不顯示） */
static XIC xic;
static Atom a_running;
static int native;              /* Wayland 工作階段：原生 */
static PmWl *wl;
static char pidfile[PATH_MAX];  /* 原生：已經開著的話記著 PID（再執行一次就關閉） */
static const char *def_dock = "pomelo-launcher,pomelo-files,pomelo-terminal,pomelo-browser,firefox_firefox,firefox,"
                              "pomelo-software,pomelo-system";

static int xerror(Display *d, XErrorEvent *e) { (void)d; (void)e; return 0; }

static void load_cats(void)
{
	memset(ccount, 0, sizeof ccount);
	for (int i = 0; i < napps && i < (int)LEN(acat); i++) {
		acat[i] = (unsigned char)pm_app_category(&apps[i]);
		if (!apps[i].hidden) ccount[acat[i]]++;
	}
}

static void filter(void)
{
	int score[1024];
	nvis = 0;
	if (!query[0] && cat >= 0) {   /* 分類頁籤：照使用者排的順序（設定 launcher.order.<分類>），沒排過的依名稱 */
		PmApp *o[1024];
		int n = pm_apps_in_category(cat, 0, o, (int)LEN(o));
		for (int i = 0; i < n && nvis < (int)LEN(vis); i++) vis[nvis++] = (int)(o[i] - apps);
		page = 0;
		sel = -1;
		return;
	}
	for (int i = 0; i < napps && nvis < (int)LEN(vis); i++) {
		if (apps[i].hidden) continue;
		if (!query[0] && cat >= 0 && acat[i] != cat) continue;   /* 打字搜尋時找所有分類 */
		int s = pm_app_match(&apps[i], query);
		if (!s) continue;
		/* 依分數插入（同分維持名稱順序） */
		int k = nvis++;
		while (k > 0 && query[0] && score[k - 1] < s) { vis[k] = vis[k - 1]; score[k] = score[k - 1]; k--; }
		vis[k] = i;
		score[k] = s;
	}
	page = 0;
	sel = query[0] && nvis ? 0 : -1;
}

static int per_page(void) { return MAX(1, cols * rows); }
static int pages(void) { return MAX(1, (nvis + per_page() - 1) / per_page()); }

static void grid_origin(int *x0, int *y0)
{
	*x0 = (M.w - cols * CW) / 2;
	*y0 = GTOP + (M.h - GTOP - 70 - rows * CH) / 2;
}

/* 畫面上 (px,py) 是第幾個 vis；沒有回傳 -1 */
static int hit(int px, int py)
{
	int x0, y0;
	grid_origin(&x0, &y0);
	if (px < x0 || py < y0) return -1;
	int c = (px - x0) / CW, r = (py - y0) / CH;
	if (c >= cols || r >= rows) return -1;
	int i = page * per_page() + r * cols + c;
	return i < nvis ? i : -1;
}

/* ---- 分類頁籤：全部、工具類、辦公類… 沒有程式的分類不顯示 ---- */

#define TAB_Y 92
#define TAB_H 30
#define TAB_PAD 16
#define TAB_GAP 6

static int tabs[PM_CAT_N + 1], ntabs;

static void tab_list(void)
{
	ntabs = 0;
	tabs[ntabs++] = -1;
	for (int c = 0; c < PM_CAT_N; c++) if (ccount[c]) tabs[ntabs++] = c;
}

/* 頁籤的左右位置（置中排列）；cr 用來量文字寬度 */
static void tab_layout(cairo_t *cr, double *x, double *w)
{
	pm_font(cr, 13.5, 0);
	double total = 0;
	for (int i = 0; i < ntabs; i++) {
		w[i] = pm_textw(cr, pm_category_name(tabs[i])) + 2 * TAB_PAD;
		total += w[i] + (i ? TAB_GAP : 0);
	}
	double xx = (M.w - total) / 2;
	for (int i = 0; i < ntabs; i++) { x[i] = xx; xx += w[i] + TAB_GAP; }
}

/* (px,py) 在第幾個頁籤上；沒有 -1 */
static int tab_hit(int px, int py)
{
	if (py < TAB_Y || py > TAB_Y + TAB_H) return -1;
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *cr = cairo_create(s);
	double x[PM_CAT_N + 1], w[PM_CAT_N + 1];
	tab_layout(cr, x, w);
	cairo_destroy(cr);
	cairo_surface_destroy(s);
	for (int i = 0; i < ntabs; i++) if (px >= x[i] && px <= x[i] + w[i]) return i;
	return -1;
}

static void set_cat(int c)
{
	cat = c;
	query[0] = 0;
	filter();
}

static void cycle_cat(int dir)
{
	int cur = 0;
	for (int i = 0; i < ntabs; i++) if (tabs[i] == cat) cur = i;
	set_cat(tabs[(cur + dir + ntabs) % ntabs]);
}

/* ---- 拖曳：圖示拖到上面的分類頁籤＝改分類、在同一分類裡拖＝排順序、拖到底下的 Dock 列＝保留在 Dock ---- */

#define DK 44          /* 拖曳時出現的 Dock 列：圖示大小 */
static struct {
	int st;            /* 0 沒有、1 按住（還沒動）、2 拖曳中 */
	int vi, x0, y0, ox, oy;
	int to_tab, to_ins, to_dock;   /* 放開會怎樣：頁籤的 index、清單插入位置、Dock 的位置（-1 = 都不是） */
	int mx, my;
} dg;

static int dock_ids(char ids[][256], int max)
{
	char list[8192];
	snprintf(list, sizeof list, "%s", pm_conf_get("dock.apps", def_dock));
	int n = 0;
	char *save = NULL;
	for (char *id = strtok_r(list, ",", &save); id && n < max; id = strtok_r(NULL, ",", &save)) {
		while (*id == ' ') id++;
		if (!*id || !strcmp(id, "-")) continue;
		int dup = 0;
		for (int i = 0; i < n; i++) if (!strcmp(ids[i], id)) dup = 1;
		if (!dup) snprintf(ids[n++], 256, "%s", id);
	}
	return n;
}

/* 把 id 放到 Dock 第 at 個（已經在 Dock 的就是移動；at < 0 放最後） */
static void dock_put(const char *id, int at)
{
	static char ids[129][256];
	int n = dock_ids(ids, 128);
	for (int i = 0; i < n; i++)
		if (!strcmp(ids[i], id)) {
			for (int k = i; k + 1 < n; k++) memcpy(ids[k], ids[k + 1], 256);
			n--;
			if (at > i) at--;
			break;
		}
	if (at < 0 || at > n) at = n;
	if (n >= 128) return;
	for (int k = n; k > at; k--) memcpy(ids[k], ids[k - 1], 256);
	snprintf(ids[at], 256, "%s", id);
	char list[8192] = "";
	size_t l = 0;
	for (int i = 0; i <= n; i++) l += snprintf(list + l, sizeof list - l, "%s%s", l ? "," : "", ids[i]);
	pm_conf_set("dock.apps", list);
}

/* Dock 列（拖曳時才出現）：在視窗底部、頁數圓點上面；回傳目前有幾個圖示 */
static int dk_ids_n;
static char dk_ids[128][256];
static PmApp *dk_app[128];
static int dk_vis[128], dk_nvis;
static void dk_load(void)
{
	dk_ids_n = dock_ids(dk_ids, 128);
	dk_nvis = 0;
	for (int i = 0; i < dk_ids_n; i++) {
		dk_app[i] = pm_app_by_id(dk_ids[i]);
		if (dk_app[i]) dk_vis[dk_nvis++] = i;
	}
}
static void dk_rect(int *x, int *y, int *w, int *h)
{
	*w = MAX(dk_nvis, 1) * (DK + 12) + 28;
	*h = DK + 24;
	*x = (M.w - *w) / 2;
	*y = M.h - 118;
}

static cairo_surface_t *icon_of(int ai)
{
	if (!icon_tried[ai]) {
		icon_tried[ai] = 1;
		if (apps[ai].icon) icons[ai] = pm_icon_load(apps[ai].icon, ICON);
	}
	return icons[ai];
}

static struct { char name[200]; cairo_surface_t *s; } dkc[96];
static int ndkc;
static cairo_surface_t *dk_icon(const char *name)
{
	if (!name) name = "application-x-executable";
	for (int i = 0; i < ndkc; i++) if (!strcmp(dkc[i].name, name)) return dkc[i].s;
	if (ndkc >= (int)LEN(dkc)) return NULL;
	snprintf(dkc[ndkc].name, sizeof dkc[0].name, "%s", name);
	dkc[ndkc].s = pm_icon_load(name, DK);
	return dkc[ndkc++].s;
}

/* 拖曳中的畫面：目標頁籤的框、插入位置的線、Dock 列、跟著游標的圖示 */
static void draw_drag(cairo_t *cr)
{
	if (dg.st != 2 || dg.vi < 0 || dg.vi >= nvis) return;
	int ai = vis[dg.vi];
	cairo_new_path(cr);
	if (dg.to_tab >= 0) {
		double tx[PM_CAT_N + 1], tw[PM_CAT_N + 1];
		tab_layout(cr, tx, tw);
		int i = dg.to_tab;
		pm_rrect(cr, tx[i] - 2, TAB_Y - 2, tw[i] + 4, TAB_H + 4, (TAB_H + 4) / 2.0, (TAB_H + 4) / 2.0);
		pm_rgba(cr, 0xffffff, 0.35);
		cairo_fill_preserve(cr);
		pm_rgba(cr, 0xffffff, 0.95);
		cairo_set_line_width(cr, 2);
		cairo_stroke(cr);
	}
	if (dg.to_ins >= 0) {
		int x0, y0, pp = per_page();
		grid_origin(&x0, &y0);
		int last = MIN(nvis, (page + 1) * pp), rel = dg.to_ins - page * pp;
		double x, y;
		if (dg.to_ins >= last && last > page * pp) {
			int prev = last - 1 - page * pp;
			x = x0 + (prev % cols + 1) * CW - 4;
			y = y0 + (prev / cols) * CH;
		} else {
			x = x0 + (rel % cols) * CW + 4;
			y = y0 + (rel / cols) * CH;
		}
		pm_rrect(cr, x - 1.5, y + 6, 3, CH - 20, 1.5, 1.5);
		pm_rgba(cr, 0xffffff, 0.95);
		cairo_fill(cr);
	}
	/* Dock 列 */
	dk_load();
	int dx, dy, dw, dh;
	dk_rect(&dx, &dy, &dw, &dh);
	pm_rrect(cr, dx, dy, dw, dh, 18, 18);
	pm_rgba(cr, 0x000000, dg.to_dock >= 0 ? 0.55 : 0.38);
	cairo_fill_preserve(cr);
	pm_rgba(cr, 0xffffff, dg.to_dock >= 0 ? 0.9 : 0.35);
	cairo_set_line_width(cr, dg.to_dock >= 0 ? 2 : 1);
	cairo_stroke(cr);
	pm_font(cr, 12, 0);
	const char *hint = _("拖到這裡，保留在 Dock");
	{
		double hw = pm_textw(cr, hint) + 24;
		pm_rrect(cr, dx + (dw - hw) / 2, dy - 26, hw, 22, 11, 11);
		pm_rgba(cr, 0x000000, 0.5);
		cairo_fill(cr);
	}
	pm_rgba(cr, 0xffffff, 0.9);
	pm_text(cr, dx + (dw - pm_textw(cr, hint)) / 2, dy - 15, hint);
	for (int i = 0; i < dk_nvis; i++) {
		cairo_surface_t *ic = dk_icon(dk_app[dk_vis[i]]->icon);
		double ix = dx + 14 + i * (DK + 12);
		if (ic) { cairo_set_source_surface(cr, ic, ix, dy + 12); cairo_paint(cr); }
	}
	if (dg.to_dock >= 0) {
		int slot = dk_nvis;
		for (int i = 0; i < dk_nvis; i++) if (dk_vis[i] >= dg.to_dock) { slot = i; break; }
		double lx = dx + 14 + slot * (DK + 12) - 6;
		pm_rrect(cr, lx - 1.5, dy + 8, 3, DK + 8, 1.5, 1.5);
		pm_rgba(cr, 0xffffff, 0.95);
		cairo_fill(cr);
	}
	/* 跟著游標的圖示 */
	cairo_surface_t *g = icon_of(ai);
	double s = ICON * 0.85;
	if (g) {
		cairo_save(cr);
		cairo_translate(cr, dg.mx - dg.ox * 0.85, dg.my - dg.oy * 0.85);
		cairo_scale(cr, 0.85, 0.85);
		cairo_set_source_surface(cr, g, 0, 0);
		cairo_paint_with_alpha(cr, 0.85);
		cairo_restore(cr);
	}
	const char *t = dg.to_dock >= 0 ? _("保留在 Dock") : dg.to_tab >= 0 ? NULL : dg.to_ins >= 0 ? _("排在這裡") : NULL;
	char tb[120];
	if (dg.to_tab >= 0) { snprintf(tb, sizeof tb, _("移到%s"), pm_category_name(tabs[dg.to_tab])); t = tb; }
	if (t) {
		pm_font(cr, 12.5, 1);
		double tw = pm_textw(cr, t) + 22, tx = dg.mx - dg.ox * 0.85 + s + 6, ty = dg.my - dg.oy * 0.85 + s / 2 - 13;
		if (tx + tw > M.w - 8) tx = dg.mx - dg.ox * 0.85 - tw - 6;
		pm_rrect(cr, tx, ty, tw, 26, 13, 13);
		pm_rgba(cr, 0x0a84ff, 0.95);
		cairo_fill(cr);
		pm_rgb(cr, 0xffffff);
		pm_text(cr, tx + 11, ty + 13, t);
	}
}

static void draw(void)
{
	Paint p;
	cairo_t *cr = native ? pmwl_begin(wl, NULL, NULL) : pm_paint_begin(&p, win, M.w, M.h);
	cairo_set_source_surface(cr, bg, 0, 0);
	cairo_paint(cr);
	pm_rtl_begin(cr, M.w);   /* RTL：版面鏡射（字與圖示由 libpomelo 翻回來） */

	/* 搜尋框 */
	double sw2 = 280, sh2 = 32, sx = (M.w - sw2) / 2, sy = 44;
	pm_rrect(cr, sx, sy, sw2, sh2, 9, 9);
	pm_rgba(cr, 0xffffff, 0.22);
	cairo_fill_preserve(cr);
	pm_rgba(cr, 0xffffff, 0.35);
	cairo_set_line_width(cr, 1);
	cairo_stroke(cr);
	pm_rgba(cr, 0xffffff, 0.85);
	cairo_set_line_width(cr, 1.6);
	cairo_arc(cr, sx + 18, sy + sh2 / 2 - 1, 5.5, 0, 2 * M_PI);
	cairo_stroke(cr);
	cairo_move_to(cr, sx + 22, sy + sh2 / 2 + 3);
	cairo_line_to(cr, sx + 26, sy + sh2 / 2 + 7);
	cairo_stroke(cr);
	pm_font(cr, 14, 0);
	int caret = (int)(sx + 35 + (query[0] ? pm_textw(cr, query) : 0));   /* 輸入法選字列跟著這裡 */
	if (query[0]) {
		pm_rgb(cr, 0xffffff);
		pm_text(cr, sx + 34, sy + sh2 / 2, query);
		cairo_rectangle(cr, sx + 35 + pm_textw(cr, query), sy + 8, 1.5, sh2 - 16);
		cairo_fill(cr);
	} else {
		pm_rgba(cr, 0xffffff, 0.7);
		pm_text(cr, sx + 34, sy + sh2 / 2, _("搜尋"));
	}

	/* 分類頁籤 */
	{
		double tx[PM_CAT_N + 1], tw[PM_CAT_N + 1];
		tab_layout(cr, tx, tw);
		for (int i = 0; i < ntabs; i++) {
			int on = query[0] ? tabs[i] == -1 : tabs[i] == cat;   /* 打字搜尋時是在全部裡找 */
			pm_rrect(cr, tx[i], TAB_Y, tw[i], TAB_H, TAB_H / 2.0, TAB_H / 2.0);
			if (on) { pm_rgba(cr, 0xffffff, 0.30); cairo_fill(cr); }
			else { pm_rgba(cr, 0xffffff, 0.0); cairo_new_path(cr); }
			const char *nm = pm_category_name(tabs[i]);
			pm_rgba(cr, 0x000000, 0.35);
			pm_text(cr, tx[i] + TAB_PAD + 1, TAB_Y + TAB_H / 2.0 + 1, nm);
			pm_rgba(cr, 0xffffff, on ? 1.0 : 0.78);
			pm_text(cr, tx[i] + TAB_PAD, TAB_Y + TAB_H / 2.0, nm);
		}
	}

	/* 程式方格 */
	int x0, y0;
	grid_origin(&x0, &y0);
	int start = page * per_page();
	char buf[256];
	for (int k = 0; k < per_page() && start + k < nvis; k++) {
		int ai = vis[start + k];
		double cx = x0 + (k % cols) * CW, cy = y0 + (k / cols) * CH;
		if (start + k == sel) {
			pm_rrect(cr, cx + 10, cy + 2, CW - 20, CH - 6, 16, 16);
			pm_rgba(cr, 0xffffff, 0.2);
			cairo_fill(cr);
		}
		cairo_surface_t *ic = icon_of(ai);
		double ix = cx + (CW - ICON) / 2.0, iy = cy + 10;
		int lifted = dg.st == 2 && dg.vi == start + k;
		if (ic) {
			cairo_set_source_surface(cr, ic, ix, iy);
			cairo_paint_with_alpha(cr, lifted ? 0.3 : 1.0);
		} else {
			pm_rrect(cr, ix + 4, iy + 4, ICON - 8, ICON - 8, 16, 16);
			pm_rgba(cr, 0xffffff, 0.3);
			cairo_fill(cr);
		}
		pm_font(cr, 12.5, 0);
		pm_ellipsize(cr, apps[ai].name, CW - 12, buf, sizeof buf);
		double tw = pm_textw(cr, buf);
		/* 文字加一點陰影，在淺色桌布上也看得清楚 */
		pm_rgba(cr, 0x000000, 0.45);
		pm_text(cr, cx + (CW - tw) / 2 + 1, cy + ICON + 28, buf);
		pm_rgb(cr, 0xffffff);
		pm_text(cr, cx + (CW - tw) / 2, cy + ICON + 27, buf);
	}
	if (!nvis) {
		pm_font(cr, 16, 0);
		pm_rgba(cr, 0xffffff, 0.8);
		const char *m = _("沒有符合的應用程式");
		pm_text(cr, (M.w - pm_textw(cr, m)) / 2, M.h / 2.0, m);
	}

	/* 頁數圓點 */
	int np = pages();
	if (np > 1) {
		double dx = 18, start_x = M.w / 2.0 - (np - 1) * dx / 2;
		for (int i = 0; i < np; i++) {
			cairo_arc(cr, start_x + i * dx, M.h - 40, 4, 0, 2 * M_PI);
			pm_rgba(cr, 0xffffff, i == page ? 0.95 : 0.35);
			cairo_fill(cr);
		}
	}
	draw_drag(cr);
	if (native) {
		pmwl_end(wl, cr);
		pmwl_ime(wl, 1, caret, (int)sy, (int)sh2);
	} else {
		pm_paint_end(&p, cr, 0, 0);
	}
}

__attribute__((noreturn)) static void quit(void)
{
	if (native) unlink(pidfile);
	else { XDeleteProperty(dpy, pm_root, a_running); XFlush(dpy); }
	exit(0);
}

static void launch(int vi)
{
	if (vi < 0 || vi >= nvis) return;
	pm_app_launch(&apps[vis[vi]]);
	quit();
}

/* ------------------------------------------------------------------ */
/* Dock 固定項目（設定 dock.apps）                                      */
/* ------------------------------------------------------------------ */

static int pinned(const char *id)
{
	char list[2048];
	snprintf(list, sizeof list, ",%s,", pm_conf_get("dock.apps", def_dock));
	char key[300];
	snprintf(key, sizeof key, ",%s,", id);
	return strstr(list, key) != NULL;
}

static const char *menu_id;

static void m_open(const Arg *a) { (void)a; PmApp *x = pm_app_by_id(menu_id); if (x) { pm_app_launch(x); quit(); } }

static void m_pin(const Arg *a) { (void)a; dock_put(menu_id, -1); }

static void m_unpin(const Arg *a)
{
	(void)a;
	static char ids[128][256];
	int n = dock_ids(ids, 128);
	char out[8192] = "";
	size_t l = 0;
	for (int i = 0; i < n; i++) {
		if (!strcmp(ids[i], menu_id)) continue;
		l += snprintf(out + l, sizeof out - l, "%s%s", l ? "," : "", ids[i]);
	}
	pm_conf_set("dock.apps", l ? out : "-");   /* 空字串會被當成「沒設定」而變回預設，全拿掉時寫 - */
}

/* 在系統設定的「應用程式選單」編輯這個程式（名稱、圖示、指令、隱藏） */
static void m_edit(const Arg *a)
{
	(void)a;
	char cmd[400];
	snprintf(cmd, sizeof cmd, "pomelo-system --edit-app '%s'", menu_id);
	if (!strchr(menu_id, '\'')) pm_spawn(cmd);
	quit();   /* 啟動器關起來，讓設定視窗在前面 */
}

/* 把某個程式移到分類：-1 = 恢復自動（依程式的類型），0～5 = 指定。記在設定 launcher.cat.<ID>，其他程式也看得到 */
static void set_cat_of(const char *id, int c)
{
	char key[300], val[4] = "";
	snprintf(key, sizeof key, "launcher.cat.%s", id);
	if (c >= 0) snprintf(val, sizeof val, "%d", c);
	pm_conf_set(key, val);
	load_cats();
	tab_list();
	if (cat >= 0 && !ccount[cat]) cat = -1;   /* 那個分類空了：回到全部 */
	int keep = page;
	filter();
	page = MIN(keep, pages() - 1);
}

static void m_cat(const Arg *a) { set_cat_of(menu_id, a->i); }

/* 重新讀設定與應用程式清單（別的程式改過） */
static void reload(void)
{
	pm_conf_load();
	for (int i = 0; i < napps && i < (int)LEN(icons); i++) {
		if (icons[i]) cairo_surface_destroy(icons[i]);
		icons[i] = NULL;
		icon_tried[i] = 0;
	}
	pm_apps_free();
	apps = pm_apps(&napps);
	load_cats();
	tab_list();
	if (cat >= 0 && !ccount[cat]) cat = -1;
	int keep = page;
	filter();
	page = MIN(keep, pages() - 1);
	dg.st = 0;
}

/* 執行一個不開視窗的 pomelo-system 動作並等它做完（啟動器的 SIGCHLD 設成不留殭屍，所以要暫時還原才等得到） */
static int run_system(const char *verb, const char *id)
{
	struct sigaction old, dfl = { .sa_handler = SIG_DFL };
	sigaction(SIGCHLD, &dfl, &old);
	pid_t pid = fork();
	if (pid == 0) {
		if (dpy) close(ConnectionNumber(dpy));
		execlp("pomelo-system", "pomelo-system", verb, id, (char *)NULL);
		_exit(127);
	}
	int st = 1;
	if (pid > 0) waitpid(pid, &st, 0);
	sigaction(SIGCHLD, &old, NULL);
	return pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static void m_hide(const Arg *a)
{
	(void)a;
	if (run_system("--hide-app", menu_id)) reload();
}

/* 刪除自己加的程式：先關掉啟動器（它握著鍵盤滑鼠），確認視窗由系統設定開 */
static void m_delete(const Arg *a)
{
	(void)a;
	char cmd[400];
	snprintf(cmd, sizeof cmd, "pomelo-system --delete-app '%s'", menu_id);
	if (!strchr(menu_id, '\'')) pm_spawn(cmd);
	quit();
}

static void m_new(const Arg *a) { (void)a; pm_spawn("pomelo-system --new-app"); quit(); }
static void m_menu_page(const Arg *a) { (void)a; pm_spawn("pomelo-system --page apps"); quit(); }

/* 自己加的程式：只在使用者資料夾有，系統裡沒有同名的 .desktop */
static int is_custom(const PmApp *a)
{
	static const char *const sysdirs[] = { "/var/lib/flatpak/exports/share/applications", "/var/lib/snapd/desktop/applications",
	                                       "/usr/local/share/applications", "/usr/share/applications" };
	char p[PATH_MAX + 300];
	for (unsigned i = 0; i < LEN(sysdirs); i++) {
		snprintf(p, sizeof p, "%s/%s.desktop", sysdirs[i], a->id);
		if (access(p, R_OK) == 0) return 0;
	}
	const char *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
	char ud[PATH_MAX];
	if (x && *x) snprintf(ud, sizeof ud, "%s/applications/", x);
	else snprintf(ud, sizeof ud, "%s/.local/share/applications/", h ? h : "");
	return a->path && !strncmp(a->path, ud, strlen(ud));
}

static void show_menu(const MenuItem *m, int n, int px, int py, int rx, int ry)
{
	if (native) { pmwl_menu(wl, m, n, px, py); return; }
	pm_popup(m, n, rx, ry);
	/* 選單結束後重新抓住鍵盤滑鼠 */
	XGrabPointer(dpy, win, False, ButtonPressMask | ButtonReleaseMask | ButtonMotionMask, GrabModeAsync, GrabModeAsync, None, pm_cursor, CurrentTime);
	XGrabKeyboard(dpy, win, True, GrabModeAsync, GrabModeAsync, CurrentTime);
}

/* px、py 是視窗裡的座標（原生用），rx、ry 是螢幕座標（X 用） */
static void context_menu(int vi, int px, int py, int rx, int ry)
{
	menu_id = apps[vis[vi]].id;
	int ai = vis[vi], cur = acat[ai];
	char ckey[300];
	snprintf(ckey, sizeof ckey, "launcher.cat.%s", menu_id);
	int manual = pm_conf_get(ckey, "")[0] != 0;
	static char lab[PM_CAT_N][96], autolab[96], movelab[PM_CAT_N][112];
	char autocat[80];
	snprintf(autocat, sizeof autocat, _("自動分類（%s）"), pm_category_name(pm_app_auto_category(&apps[ai])));
	snprintf(autolab, sizeof autolab, "%c%s", manual ? '\2' : '\1', autocat);
	(void)lab;
	MenuItem m[16 + PM_CAT_N];
	int n = 0;
	m[n++] = (MenuItem){ _("打開"), m_open, {0} };
	m[n++] = (MenuItem){ NULL, NULL, {0} };
	m[n++] = pinned(menu_id) ? (MenuItem){ _("從 Dock 移除"), m_unpin, {0} } : (MenuItem){ _("保留在 Dock"), m_pin, {0} };
	m[n++] = (MenuItem){ NULL, NULL, {0} };
	m[n++] = (MenuItem){ _("編輯…"), m_edit, {0} };
	m[n++] = (MenuItem){ _("從選單隱藏"), m_hide, {0} };
	m[n++] = is_custom(&apps[ai]) ? (MenuItem){ _("刪除…"), m_delete, {0} }
	                              : (MenuItem){ _("刪除（系統提供的程式不能刪，請用「從選單隱藏」）"), pm_menu_off, {0} };
	m[n++] = (MenuItem){ NULL, NULL, {0} };
	m[n++] = (MenuItem){ autolab, m_cat, { .i = -1 } };
	for (int c = 0; c < PM_CAT_N; c++) {
		snprintf(movelab[c], sizeof movelab[c], "%c%s", manual && c == cur ? '\1' : '\2', "");
		snprintf(movelab[c] + 1, sizeof movelab[c] - 1, _("移到%s"), pm_category_name(c));
		m[n++] = (MenuItem){ movelab[c], m_cat, { .i = c } };
	}
	show_menu(m, n, px, py, rx, ry);
}

/* 在空白處按右鍵 */
static void blank_menu(int px, int py, int rx, int ry)
{
	MenuItem m[] = {
		{ _("新增程式或指令…"), m_new, {0} },
		{ _("編輯應用程式選單…"), m_menu_page, {0} },
	};
	show_menu(m, LEN(m), px, py, rx, ry);
}

/* ------------------------------------------------------------------ */
/* 事件                                                                */
/* ------------------------------------------------------------------ */

/* ks：keysym（輸入法打好的字是 NoSymbol，只有 buf） */
static void key(KeySym ks, const char *buf, int len)
{
	size_t ql = strlen(query);
	switch (ks) {
	case XK_Escape:
		if (dg.st) { dg.st = 0; break; }
		if (query[0]) { query[0] = 0; filter(); break; }
		quit();
	case XK_Return: case XK_KP_Enter:
		launch(sel >= 0 ? sel : 0);
		break;
	case XK_BackSpace:
		while (ql && ((unsigned char)query[ql - 1] & 0xc0) == 0x80) query[--ql] = 0;
		if (ql) query[--ql] = 0;
		filter();
		break;
	case XK_Left: case XK_Right: case XK_Up: case XK_Down: {
		if (sel < 0) { sel = page * per_page(); break; }
		int d = ks == XK_Left ? -1 : ks == XK_Right ? 1 : ks == XK_Up ? -cols : cols;
		sel = CLAMP(sel + d, 0, nvis - 1);
		page = sel / per_page();
		break;
	}
	case XK_Tab: case XK_ISO_Left_Tab: cycle_cat(ks == XK_Tab ? 1 : -1); break;
	case XK_Page_Up: page = MAX(0, page - 1); break;
	case XK_Page_Down: page = MIN(pages() - 1, page + 1); break;
	default:
		if (len > 0 && (unsigned char)buf[0] >= 32 && buf[0] != 127 && ql + len < sizeof query - 1) {
			strcat(query, buf);
			filter();
		}
	}
	draw();
}

static void keypress(XKeyEvent *e)
{
	char buf[64];
	KeySym ks = NoSymbol;
	Status st = 0;
	int len = xic ? Xutf8LookupString(xic, e, buf, sizeof buf - 1, &ks, &st) : XLookupString(e, buf, sizeof buf - 1, &ks, NULL);
	if (xic && st == XBufferOverflow) return;
	if (len < 0) len = 0;
	buf[len] = 0;
	key(ks, buf, len);
}

/* px、py：視窗裡的座標；rx、ry：螢幕座標（X 的右鍵選單用） */
static void button(int b, int px, int py, int rx, int ry)
{
	px = (int)pm_rtl_x(M.w, px);   /* RTL：畫面鏡射，滑鼠 x 換成鏡射後的座標 */
	if (b == 4 || b == 5) {   /* 滾輪翻頁 */
		page = CLAMP(page + (b == 5 ? 1 : -1), 0, pages() - 1);
		draw();
		return;
	}
	/* 點分類頁籤（只換分類，不關閉啟動器） */
	if (b == Button1) {
		int t = tab_hit(px, py);
		if (t >= 0) { set_cat(tabs[t]); draw(); return; }
	}
	/* 點頁數圓點 */
	int np = pages();
	if (np > 1 && abs(py - (M.h - 40)) < 12) {
		double dx = 18, start_x = M.w / 2.0 - (np - 1) * dx / 2;
		for (int i = 0; i < np; i++)
			if (fabs(px - (start_x + i * dx)) < 9) { page = i; draw(); return; }
	}
	int vi = hit(px, py);
	if (b == Button3 && vi >= 0) { dg.st = 0; context_menu(vi, px, py, rx, ry); draw(); return; }
	if (b == Button3) { dg.st = 0; blank_menu(px, py, rx, ry); draw(); return; }
	if (b != Button1) return;
	if (vi >= 0) {
		/* 按在程式上：放開沒動就是打開；拖動就是改分類、排順序、放進 Dock */
		int x0, y0;
		grid_origin(&x0, &y0);
		memset(&dg, 0, sizeof dg);
		dg.st = 1; dg.vi = vi; dg.x0 = px; dg.y0 = py; dg.mx = px; dg.my = py;
		dg.ox = CLAMP((px - x0) % CW - (CW - ICON) / 2, 0, ICON);
		dg.oy = CLAMP((py - y0) % CH - 10, 0, ICON);
		dg.to_tab = dg.to_ins = dg.to_dock = -1;
		sel = vi;
		draw();
		return;
	}
	quit();
}

/* 拖曳中：算出現在放開會怎樣 */
static void motion(int px, int py)
{
	px = (int)pm_rtl_x(M.w, px);
	if (!dg.st) return;
	dg.mx = px; dg.my = py;
	if (dg.st == 1 && (abs(px - dg.x0) > 6 || abs(py - dg.y0) > 6)) dg.st = 2;
	if (dg.st != 2) return;
	dg.to_tab = dg.to_ins = dg.to_dock = -1;
	if (dg.vi < 0 || dg.vi >= nvis) return;
	int ai = vis[dg.vi];
	dk_load();
	int dx, dy, dw, dh;
	dk_rect(&dx, &dy, &dw, &dh);
	if (px >= dx && px < dx + dw && py >= dy - 16 && py < dy + dh) {
		int slot = CLAMP((px - (dx + 14) + (DK + 12) / 2) / (DK + 12), 0, dk_nvis);
		dg.to_dock = slot < dk_nvis ? dk_vis[slot] : dk_ids_n;
	} else {
		int t = tab_hit(px, py);
		if (t >= 0 && tabs[t] >= 0 && tabs[t] != acat[ai]) dg.to_tab = t;
		else if (cat >= 0 && !query[0] && acat[ai] == cat) {   /* 同一個分類頁籤裡：排順序 */
			int x0, y0, pp = per_page();
			grid_origin(&x0, &y0);
			if (px >= x0 && py >= y0 - 10 && px < x0 + cols * CW && py < y0 + rows * CH) {
				int c = CLAMP((px - x0) / CW, 0, cols - 1), r = CLAMP((py - y0) / CH, 0, rows - 1);
				int idx = page * pp + r * cols + c + ((px - x0) % CW > CW / 2 ? 1 : 0);
				dg.to_ins = CLAMP(idx, page * pp, MIN(nvis, (page + 1) * pp));
			}
		}
	}
	draw();
}

/* 放開左鍵 */
static void release(int px, int py)
{
	px = (int)pm_rtl_x(M.w, px);
	if (!dg.st) return;
	motion(px, py);
	int st = dg.st, vi = dg.vi;
	if (st == 1) { dg.st = 0; launch(vi); return; }
	if (vi >= 0 && vi < nvis) {
		int ai = vis[vi];
		char id[256];
		snprintf(id, sizeof id, "%s", apps[ai].id);
		if (dg.to_dock >= 0) dock_put(id, dg.to_dock);
		else if (dg.to_tab >= 0) set_cat_of(id, tabs[dg.to_tab]);
		else if (dg.to_ins >= 0) {
			int to = dg.to_ins > vi ? dg.to_ins - 1 : dg.to_ins;
			if (to != vi) {
				PmApp *tmp[1024];
				int k = 0;
				for (int i = 0; i < nvis; i++) if (i != vi) tmp[k++] = &apps[vis[i]];
				for (int i = k; i > to; i--) tmp[i] = tmp[i - 1];
				tmp[to] = &apps[ai];
				pm_app_order_set(cat, tmp, nvis);
				int keep = page;
				filter();
				page = MIN(keep, pages() - 1);
				sel = -1;
			}
		}
	}
	dg.st = 0;
	draw();
}

static void bpress(XButtonEvent *e) { button((int)e->button, e->x_root - M.x, e->y_root - M.y, e->x_root, e->y_root); }

static void make_background(void)
{
	bg = cairo_image_surface_create(CAIRO_FORMAT_RGB24, M.w, M.h);
	cairo_t *cr = cairo_create(bg);
	cairo_set_source_rgb(cr, 0.15, 0.15, 0.2);
	cairo_paint(cr);
	Atom type; int fmt; unsigned long n = 0, extra;
	unsigned char *p = NULL;
	Pixmap pm = None;
	if (!native && XGetWindowProperty(dpy, pm_root, XInternAtom(dpy, "_XROOTPMAP_ID", False), 0, 1, False, XA_PIXMAP,
	                                  &type, &fmt, &n, &extra, &p) == Success && p) {
		if (n) pm = *(Pixmap *)p;
		XFree(p);
	}
	/* 原生：沒有 X 的根視窗圖，直接用桌布（跟桌面畫的一樣，libpomelo 的 pm_desktop_image） */
	/* 桌布是漸層（預設）時直接畫成縮小的尺寸：結果跟「全尺寸再縮小」一樣，但不用先畫一整個螢幕（約 30 ms） */
	int k = 20, w = MAX(M.w / k, 1), h = MAX(M.h / k, 1);
	int grad = native && !strcmp(pm_conf_get("desktop.wallpaper", "gradient"), "gradient");
	cairo_surface_t *desk = native ? pm_desktop_image(grad ? w : M.w, grad ? h : M.h) : NULL;
	if (pm || desk) {
		/* 縮小再放大＝便宜的模糊 */
		cairo_surface_t *src = desk ? desk : cairo_xlib_surface_create(dpy, pm, DefaultVisual(dpy, scr), sw, sh);
		cairo_surface_t *small;
		if (grad && desk) {
			small = desk;
			src = NULL;
		} else {
			small = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
			cairo_t *c2 = cairo_create(small);
			cairo_scale(c2, (double)w / M.w, (double)h / M.h);
			cairo_set_source_surface(c2, src, desk ? 0 : -M.x, desk ? 0 : -M.y);
			cairo_pattern_set_filter(cairo_get_source(c2), CAIRO_FILTER_GOOD);
			cairo_paint(c2);
			cairo_destroy(c2);
		}
		cairo_scale(cr, (double)M.w / w, (double)M.h / h);
		cairo_set_source_surface(cr, small, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
		cairo_paint(cr);
		cairo_identity_matrix(cr);
		cairo_surface_destroy(small);
		if (src) cairo_surface_destroy(src);
	}
	cairo_set_source_rgba(cr, 0, 0, 0, 0.3);
	cairo_paint(cr);
	cairo_destroy(cr);
}

static cairo_surface_t *icon(int size)
{
	/* 程式圖示：九宮格 */
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	pm_rrect(cr, 10, 10, 108, 108, 26, 26);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 10, 0, 118);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.55, 0.60, 0.70);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.33, 0.37, 0.46);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	static const unsigned cols9[] = { 0xff5f57, 0xfebc2e, 0x28c840, 0x0a84ff, 0xbf5af2, 0xff9f0a, 0x64d2ff, 0xffd60a, 0xff375f };
	for (int i = 0; i < 9; i++) {
		pm_rrect(cr, 30 + (i % 3) * 25, 30 + (i / 3) * 25, 18, 18, 5, 5);
		pm_rgb(cr, cols9[i]);
		cairo_fill(cr);
	}
	cairo_destroy(cr);
	return s;
}

/* 原生（Wayland 工作階段）：overlay 層、貼滿游標所在的螢幕、獨佔鍵盤 */
static int run_native(void)
{
	pm_conf_load();
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), pm_conf_num("appearance.font_size", 13),
	        pm_conf_int("appearance.dark", 0), pm_conf_get("appearance.icon_theme", "Yaru"));
	/* 已經開著：關掉它就好（切換）。用 XDG_RUNTIME_DIR 裡的 PID 檔，確認那個 PID 真的是啟動器 */
	const char *rt = getenv("XDG_RUNTIME_DIR");
	snprintf(pidfile, sizeof pidfile, "%s/pomelo-launcher.pid", rt && *rt ? rt : "/tmp");
	FILE *f = fopen(pidfile, "r");
	if (f) {
		long pid = 0;
		if (fscanf(f, "%ld", &pid) != 1) pid = 0;
		fclose(f);
		char path[64], comm[32] = "";
		snprintf(path, sizeof path, "/proc/%ld/comm", pid);
		FILE *c = pid > 1 && pid != getpid() ? fopen(path, "r") : NULL;
		if (c) { if (!fgets(comm, sizeof comm, c)) comm[0] = 0; fclose(c); }
		if (!strcmp(comm, "pomelo-launcher\n") && kill((pid_t)pid, SIGTERM) == 0) { unlink(pidfile); return 0; }
	}
	if ((f = fopen(pidfile, "w"))) { fprintf(f, "%ld\n", (long)getpid()); fclose(f); }

	wl = pmwl_layer("pomelo-launcher", 3, -1, PMWL_ANCHOR_TOP | PMWL_ANCHOR_BOTTOM | PMWL_ANCHOR_LEFT | PMWL_ANCHOR_RIGHT,
	                0, 0, 0, 0, 0, 0, -1, 1);
	if (!wl) { unlink(pidfile); return 1; }
	pmwl_size(wl, &M.w, &M.h);
	cols = CLAMP((M.w - 160) / CW, 3, 8);
	rows = CLAMP((M.h - GTOP - 90) / CH, 2, 6);
	apps = pm_apps(&napps);
	load_cats();
	tab_list();
	filter();
	make_background();
	draw();
	signal(SIGTERM, SIG_DFL);
	for (;;) {
		PmwEvent ev;
		if (!pmwl_next(&ev, -1)) continue;
		switch (ev.type) {
		case PMW_SIZE:   /* 螢幕解析度變了（開啟時 compositor 回報的第一個尺寸和一開始拿到的一樣：背景與畫面都畫過了，不重做） */
			if (ev.w == M.w && ev.h == M.h) break;
			M.w = ev.w; M.h = ev.h;
			cols = CLAMP((M.w - 160) / CW, 3, 8);
			rows = CLAMP((M.h - GTOP - 90) / CH, 2, 6);
			cairo_surface_destroy(bg);
			make_background();
			draw();
			break;
		case PMW_EXPOSE: draw(); break;
		case PMW_KEY: key(ev.key, ev.text, ev.textlen); break;
		case PMW_DOWN: case PMW_SCROLL: button(ev.button, ev.x, ev.y, ev.x, ev.y); break;
		case PMW_MOTION: motion(ev.x, ev.y); break;
		case PMW_UP: if (ev.button == 1) release(ev.x, ev.y); break;
		case PMW_CLOSE: quit(); break;
		case PMW_CONF: draw(); break;
		}
	}
}

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	setlocale(LC_ALL, "");
	struct sigaction sa = { .sa_handler = SIG_IGN, .sa_flags = SA_NOCLDWAIT };
	sigaction(SIGCHLD, &sa, NULL);
	native = pmwl_has_layer();
	if (native) return run_native();
	if (!(dpy = XOpenDisplay(NULL))) { fputs(_("pomelo-launcher: 無法開啟 X display\n"), stderr); return 1; }
	XSetErrorHandler(xerror);
	pm_conf_load();
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), pm_conf_num("appearance.font_size", 13),
	        pm_conf_int("appearance.dark", 0), pm_conf_get("appearance.icon_theme", "Yaru"));

	/* 已經開著：關掉它就好（切換） */
	a_running = XInternAtom(dpy, "_POMELO_LAUNCHER", False);
	Atom type; int fmt; unsigned long n = 0, extra;
	unsigned char *prop = NULL;
	if (XGetWindowProperty(dpy, pm_root, a_running, 0, 1, False, XA_CARDINAL, &type, &fmt, &n, &extra, &prop) == Success && prop) {
		long pid = n ? *(long *)prop : 0;
		XFree(prop);
		if (pid > 0 && kill((pid_t)pid, 0) == 0) {
			kill((pid_t)pid, SIGTERM);
			XDeleteProperty(dpy, pm_root, a_running);
			XFlush(dpy);
			return 0;
		}
	}
	long pid = getpid();
	XChangeProperty(dpy, pm_root, a_running, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&pid, 1);

	pm_update_monitors();
	M = mons[pm_pointer_mon()];
	cols = CLAMP((M.w - 160) / CW, 3, 8);
	rows = CLAMP((M.h - GTOP - 90) / CH, 2, 6);
	apps = pm_apps(&napps);
	load_cats();
	tab_list();
	filter();
	make_background();

	XSetWindowAttributes wa = { .override_redirect = True, .background_pixel = BlackPixel(dpy, scr),
	                            .event_mask = ExposureMask | KeyPressMask | ButtonPressMask };
	win = XCreateWindow(dpy, pm_root, M.x, M.y, M.w, M.h, 0, CopyFromParent, InputOutput, CopyFromParent,
	                    CWOverrideRedirect | CWBackPixel | CWEventMask, &wa);
	XStoreName(dpy, win, "pomelo-launcher");
	static XIM xim;
	pm_xim_attach(dpy, &xim, &xic, win);   /* 輸入法重新啟動也不會當掉 */
	XMapRaised(dpy, win);
	XSync(dpy, False);
	XSetInputFocus(dpy, win, RevertToPointerRoot, CurrentTime);
	if (xic) XSetICFocus(xic);
	for (int i = 0; i < 100; i++) {
		if (XGrabKeyboard(dpy, win, True, GrabModeAsync, GrabModeAsync, CurrentTime) == GrabSuccess) break;
		usleep(2000);
	}
	XGrabPointer(dpy, win, False, ButtonPressMask | ButtonReleaseMask | ButtonMotionMask, GrabModeAsync, GrabModeAsync, None, pm_cursor, CurrentTime);
	draw();

	signal(SIGTERM, SIG_DFL);
	for (;;) {
		XEvent ev;
		XNextEvent(dpy, &ev);
		if (XFilterEvent(&ev, None)) continue;
		if (ev.type == Expose && !ev.xexpose.count) draw();
		else if (ev.type == KeyPress) keypress(&ev.xkey);
		else if (ev.type == ButtonPress) bpress(&ev.xbutton);
		else if (ev.type == MotionNotify) motion(ev.xmotion.x_root - M.x, ev.xmotion.y_root - M.y);
		else if (ev.type == ButtonRelease && ev.xbutton.button == Button1) release(ev.xbutton.x_root - M.x, ev.xbutton.y_root - M.y);
	}
}
