/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 多桌面（虛擬桌面）：預設 4 個桌面、可調 2～10 個。
 *
 *  - 每個一般視窗（decorated）屬於一個桌面（view->ws），或設成 sticky 在所有桌面顯示；面板、Dock、桌布、桌寵、
 *    選單這類不受管理的視窗在每個桌面都在。切換桌面＝把不在目前桌面的視窗的 scene 節點關掉（跟最小化同一招，
 *    X 與 Wayland 視窗一視同仁），視窗的最大化、全螢幕、位置都留在 view 裡，所以各桌面各自保留。
 *  - 焦點：views 清單本來就是「最近用過」的順序，切到某桌面就挑清單裡最前面、屬於那個桌面的視窗，
 *    等於每個桌面都記得上次的焦點（sticky 視窗排在後面，不搶桌面自己的視窗）。
 *  - 切換動畫：新舊桌面的視窗左右滑動 220 ms、ease-out；觸控板三指／四指左右滑是跟手的版本（同一套 transition）。
 *  - 桌面總覽：把每個桌面畫成一張小桌面卡片，視窗用真正的視窗畫面縮小放進去（wlr_scene 的 dest_size，所以是即時畫面，
 *    不是簡化方塊），可以點、拖到別的卡片、新增、右鍵關閉空的桌面。
 *  - 右鍵選單（標題列、總覽）是 compositor 自己畫的，所以可以直接列出「移到桌面 1／2／3…」。
 *  - EWMH：_NET_NUMBER_OF_DESKTOPS／_NET_CURRENT_DESKTOP／_NET_DESKTOP_NAMES／_NET_WM_DESKTOP 寫到 XWayland，
 *    原生視窗的替身（xbridge）也一樣；自訂協定 pomelo_workspace_v1 讓原生的面板與 pomelo-msg 讀寫。
 *  - 設定從使用者的 settings.conf 讀（inotify 監看），登入時（pomelo-dm 的 SETUID）改讀該使用者的檔案。 */
#define _GNU_SOURCE
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <sys/inotify.h>
#include <linux/input-event-codes.h>
#include <cairo/cairo.h>
#include "pomelo-compositor.h"
#include "protocol/pomelo-workspace-v1-protocol.h"

#define WS_MAX 10
#define WS_MIN 2
#define MAXV(a, b) ((a) > (b) ? (a) : (b))
#define MINV(a, b) ((a) < (b) ? (a) : (b))
#define STICKY_ALL 0xffffffffu
#define FONT "Noto Sans CJK TC"
#define ACCENT 0x0a84ff

static struct pomelo_server *S;

/* ------------------------------------------------------------------ */
/* 設定與介面翻譯                                                      */
/* ------------------------------------------------------------------ */

static struct { int count, anim, follow, alt_all, newwin, gesture; char lang[48]; } cfg = { 4, 1, 1, 0, 0, 1, "" };
static char conf_dir[PATH_MAX], conf_file[PATH_MAX];
static int conf_count_seen = -1;
static struct wl_event_source *inotify_src;
static int inotify_fd = -1;

typedef struct { char *k, *v; } Tr;
static Tr *trs;
static int ntrs;
static char tr_lang[48] = "?";

static int trcmp(const void *a, const void *b) { return strcmp(((const Tr *)a)->k, ((const Tr *)b)->k); }

static char *unesc(const char *s)
{
	char *o = malloc(strlen(s) + 1), *w = o;
	for (; *s; s++) {
		if (*s == '\\' && s[1]) { s++; *w++ = *s == 't' ? '\t' : *s == 'n' ? '\n' : *s; }
		else *w++ = *s;
	}
	*w = 0;
	return o;
}

static int tr_try(const char *lang)
{
	const char *dirs[] = { getenv("POMELO_I18N_DIR"), "/usr/share/pomelo/i18n", "/usr/local/share/pomelo/i18n" };
	for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; i++) {
		if (!dirs[i]) continue;
		char path[PATH_MAX];
		snprintf(path, sizeof path, "%s/%s.tsv", dirs[i], lang);
		FILE *f = fopen(path, "r");
		if (!f) continue;
		char line[4096];
		int cap = 0;
		while (fgets(line, sizeof line, f)) {
			line[strcspn(line, "\r\n")] = 0;
			char *tab = strchr(line, '\t');
			if (line[0] == '#' || !tab || !tab[1]) continue;
			*tab = 0;
			if (ntrs == cap) { cap = cap ? cap * 2 : 512; trs = realloc(trs, (size_t)cap * sizeof *trs); }
			trs[ntrs].k = unesc(line);
			trs[ntrs].v = unesc(tab + 1);
			ntrs++;
		}
		fclose(f);
		if (ntrs) qsort(trs, (size_t)ntrs, sizeof *trs, trcmp);
		return 1;
	}
	return 0;
}

/* 跟 libpomelo 的 pm_tr 同一套規則：原文是繁體中文，依語言載入 i18n/<語言>.tsv；沒有譯文就傳回原文 */
static void tr_load(const char *v)
{
	for (int i = 0; i < ntrs; i++) { free(trs[i].k); free(trs[i].v); }
	free(trs);
	trs = NULL;
	ntrs = 0;
	snprintf(tr_lang, sizeof tr_lang, "%s", v ? v : "");
	if (!v || !*v) return;
	char list[96];
	snprintf(list, sizeof list, "%s", v);
	char *save = NULL;
	for (char *l = strtok_r(list, ":", &save); l; l = strtok_r(NULL, ":", &save)) {
		char full[48];
		snprintf(full, sizeof full, "%s", l);
		full[strcspn(full, ".@")] = 0;
		if (!strcmp(full, "C") || !strcmp(full, "POSIX")) snprintf(full, sizeof full, "en");
		if (!strncmp(full, "zh_TW", 5) || !strncmp(full, "zh_HK", 5) || !strncmp(full, "zh_MO", 5)) return;
		if (!strncmp(full, "zh_SG", 5) || !strncmp(full, "zh_Hans", 7)) snprintf(full, sizeof full, "zh_CN");
		char shortl[48];
		snprintf(shortl, sizeof shortl, "%s", full);
		shortl[strcspn(shortl, "_")] = 0;
		if (tr_try(full) || tr_try(shortl)) return;
	}
}

const char *pomelo_tr(const char *s)
{
	if (!s || !ntrs) return s;
	Tr key = { (char *)s, NULL };
	Tr *r = bsearch(&key, trs, (size_t)ntrs, sizeof *trs, trcmp);
	return r ? r->v : s;
}

static void conf_parse(void)
{
	FILE *f = conf_file[0] ? fopen(conf_file, "r") : NULL;
	int count = 4, anim = 1, follow = 1, alt = 0, newwin = 0, gesture = 1;
	char lang[48] = "";
	if (f) {
		char line[512];
		while (fgets(line, sizeof line, f)) {
			char *eq = strchr(line, '=');
			if (!eq || line[0] == '#') continue;
			*eq = 0;
			char *k = line, *v = eq + 1;
			while (*k == ' ' || *k == '\t') k++;
			for (char *e = k + strlen(k); e > k && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
			while (*v == ' ' || *v == '\t') v++;
			v[strcspn(v, "\r\n")] = 0;
			int on = !strcmp(v, "1") || !strcmp(v, "true") || !strcmp(v, "yes") || !strcmp(v, "on");
			if (!strcmp(k, "workspace.count")) count = atoi(v);
			else if (!strcmp(k, "workspace.animation")) anim = on;
			else if (!strcmp(k, "workspace.move_follow")) follow = on;
			else if (!strcmp(k, "workspace.alt_tab_all")) alt = on;
			else if (!strcmp(k, "workspace.new_window")) newwin = atoi(v);
			else if (!strcmp(k, "workspace.gesture")) gesture = on;
			else if (!strcmp(k, "region.lang")) snprintf(lang, sizeof lang, "%s", v);
		}
		fclose(f);
	}
	if (count < WS_MIN) count = WS_MIN;
	if (count > WS_MAX) count = WS_MAX;
	cfg.anim = anim; cfg.follow = follow; cfg.alt_all = alt; cfg.newwin = newwin; cfg.gesture = gesture;
	if (!lang[0]) {
		const char *e[] = { "LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG" };
		for (unsigned i = 0; i < 4 && !lang[0]; i++) if (getenv(e[i]) && *getenv(e[i])) snprintf(lang, sizeof lang, "%s", getenv(e[i]));
	}
	if (strcmp(lang, tr_lang)) tr_load(lang);
	snprintf(cfg.lang, sizeof cfg.lang, "%s", lang);
	/* 設定裡的數量變了才套用：使用者在總覽按「＋」新增的桌面不會被別的設定變動洗掉 */
	if (count != conf_count_seen) {
		conf_count_seen = count;
		cfg.count = count;
		if (S) pomelo_ws_set_count_internal(count);
	}
}

static int conf_event(int fd, uint32_t mask, void *data)
{
	(void)mask; (void)data;
	char buf[4096] __attribute__((aligned(8)));
	ssize_t n = read(fd, buf, sizeof buf);
	int hit = 0;
	for (char *p = buf; n > 0 && p < buf + n; ) {
		struct inotify_event *e = (struct inotify_event *)p;
		if (e->len && !strcmp(e->name, "settings.conf")) hit = 1;
		p += sizeof *e + e->len;
	}
	if (hit) conf_parse();
	return 0;
}

static void conf_watch(const char *dir, const char *file)
{
	snprintf(conf_dir, sizeof conf_dir, "%s", dir);
	snprintf(conf_file, sizeof conf_file, "%s", file);
	if (inotify_fd < 0) {
		inotify_fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
		if (inotify_fd >= 0 && S)
			inotify_src = wl_event_loop_add_fd(S->wl_event_loop, inotify_fd, WL_EVENT_READABLE, conf_event, NULL);
	}
	if (inotify_fd >= 0) {
		static int wd = -1;
		if (wd >= 0) inotify_rm_watch(inotify_fd, wd);
		wd = inotify_add_watch(inotify_fd, conf_dir, IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
	}
}

void pomelo_ws_conf_user(uid_t uid)
{
	struct passwd *pw = getpwuid(uid);
	if (!pw || !pw->pw_dir) return;
	char dir[PATH_MAX], file[PATH_MAX + 16];
	snprintf(dir, sizeof dir, "%s/.config/pomelo", pw->pw_dir);
	snprintf(file, sizeof file, "%s/settings.conf", dir);
	conf_watch(dir, file);
	conf_count_seen = -1;
	conf_parse();
}

int pomelo_ws_alt_tab_all(void) { return cfg.alt_all; }

/* ------------------------------------------------------------------ */
/* 狀態、可見性                                                         */
/* ------------------------------------------------------------------ */

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* 切換動畫（含觸控板跟手）：from 的視窗往一邊滑出、to 的視窗從另一邊滑入，p＝0..1 */
static struct {
	int active, from, to, dir;       /* dir：+1＝新的桌面從右邊進來 */
	double p, p0, target;
	long long t0;
	int dur;
	int interactive;
	struct wl_event_source *timer;
} tr;

int pomelo_ws_visible(struct pomelo_view *v)
{
	return !v->decorated || v->sticky || v->ws == S->ws_cur;
}

static int render_visible(struct pomelo_view *v)
{
	if (pomelo_ws_visible(v)) return 1;
	if (S->overview_active) return 1;
	return tr.active && !v->sticky && (v->ws == tr.from || v->ws == tr.to);
}

void pomelo_ws_refresh(struct pomelo_view *v)
{
	if (!v->frame_tree) return;
	wlr_scene_node_set_enabled(&v->frame_tree->node, !v->minimized && render_visible(v));
}

static void refresh_all(void)
{
	struct pomelo_view *v;
	wl_list_for_each(v, &S->views, link) pomelo_ws_refresh(v);
}

static int mon_w(struct pomelo_view *v)
{
	int x = v->x + pomelo_fw(v) / 2, y = v->y + pomelo_fh(v) / 2;
	return S->mons[pomelo_mon_at(S, x, y)].w;
}

/* 這個視窗往上追到最上層的主視窗（對話框跟著主視窗走） */
static struct pomelo_view *root_of(struct pomelo_view *v)
{
	for (int guard = 0; guard < 8; guard++) {
		struct pomelo_view *p = NULL, *c;
		wl_list_for_each(c, &S->views, link)
			if (c != v && c->decorated && c->frame_tree && pomelo_view_is_child_of(v, c)) { p = c; break; }
		if (!p) return v;
		v = p;
	}
	return v;
}

/* ---- 對外通知：EWMH、自訂協定 ---- */
static void notify_state(void);
static void notify_window(struct pomelo_view *v);

void pomelo_ws_view_map(struct pomelo_view *v)
{
	v->ws = S->ws_cur;
	v->sticky = 0;
	if (!v->decorated) return;
	struct pomelo_view *c, *p = NULL;
	wl_list_for_each(c, &S->views, link)
		if (c != v && c->decorated && c->frame_tree && pomelo_view_is_child_of(v, c)) { p = c; break; }
	if (p) { v->ws = p->ws; v->sticky = p->sticky; }
	else if (cfg.newwin == 1 && pomelo_view_class(v)[0]) {
		/* 設定「跟同一個程式的視窗放同一個桌面」 */
		wl_list_for_each(c, &S->views, link)
			if (c != v && c->decorated && c->frame_tree && !strcmp(pomelo_view_class(c), pomelo_view_class(v))) {
				v->ws = c->ws; v->sticky = c->sticky;
				break;
			}
	}
	if (v->ws >= S->ws_count) v->ws = S->ws_cur;
	pomelo_ws_x_view(v);
}

/* ------------------------------------------------------------------ */
/* 切換動畫                                                            */
/* ------------------------------------------------------------------ */

/* 動畫時間 220 ms；POMELO_WS_ANIM_MS 只給開發時放慢來截圖用 */
static int anim_ms(void) { const char *e = getenv("POMELO_WS_ANIM_MS"); return e && atoi(e) > 0 ? atoi(e) : 220; }

static double ease_out(double t) { t = 1 - t; return 1 - t * t * t; }

static void tr_apply(double p)
{
	tr.p = p;
	struct pomelo_view *v;
	wl_list_for_each(v, &S->views, link) {
		if (!v->decorated || !v->frame_tree || v->sticky) continue;
		double off;
		int W = mon_w(v);
		if (v->ws == tr.from) off = -tr.dir * p * W;
		else if (v->ws == tr.to) off = tr.dir * (1 - p) * W;
		else continue;
		wlr_scene_node_set_position(&v->frame_tree->node, v->x + (int)off, v->y);
	}
	pomelo_xbridge_stack(S);
}

static void tr_end_now(void)
{
	if (!tr.active) return;
	tr.active = 0;
	if (tr.timer) wl_event_source_timer_update(tr.timer, 0);
	struct pomelo_view *v;
	wl_list_for_each(v, &S->views, link)
		if (v->decorated && v->frame_tree && !S->overview_active) wlr_scene_node_set_position(&v->frame_tree->node, v->x, v->y);
	refresh_all();
	pomelo_cursor_refresh(S);
}

static int tr_tick(void *data)
{
	(void)data;
	if (!tr.active) return 0;
	double t = tr.dur > 0 ? (double)(now_ms() - tr.t0) / tr.dur : 1;
	if (t >= 1) { tr_apply(tr.target); tr_end_now(); return 0; }
	tr_apply(tr.p0 + (tr.target - tr.p0) * ease_out(t));
	wl_event_source_timer_update(tr.timer, 8);
	return 0;
}

static void tr_start(int from, int to, int dir, double p)
{
	tr_end_now();
	tr.active = 1; tr.from = from; tr.to = to; tr.dir = dir; tr.interactive = 0;
	refresh_all();
	tr_apply(p);
}

static void tr_animate(double target, int dur)
{
	if (!tr.timer) tr.timer = wl_event_loop_add_timer(S->wl_event_loop, tr_tick, NULL);
	tr.p0 = tr.p; tr.target = target; tr.t0 = now_ms(); tr.dur = dur;
	wl_event_source_timer_update(tr.timer, 8);
}

/* ------------------------------------------------------------------ */
/* 切換、移動、sticky、新增、關閉                                        */
/* ------------------------------------------------------------------ */

static void ov_close(struct pomelo_view *focus, int goto_ws);
static void ov_relayout(void);
static void menu_close(void);
static int ov_is_open(void);

static struct pomelo_view *pick_focus(int ws)
{
	struct pomelo_view *v, *sticky = NULL;
	wl_list_for_each(v, &S->views, link) {
		if (!v->decorated || !v->frame_tree || v->minimized) continue;
		if (v->sticky) { if (!sticky) sticky = v; continue; }
		if (v->ws == ws) return v;
	}
	return sticky;
}

struct pomelo_view *pomelo_ws_pick(void) { return pick_focus(S->ws_cur); }

void pomelo_ws_goto(int n, struct pomelo_view *prefer)
{
	if (n < 0 || n >= S->ws_count || pomelo_locked()) return;
	if (ov_is_open()) ov_close(NULL, -1);
	menu_close();
	if (n == S->ws_cur) {
		if (tr.active && tr.interactive) { tr.interactive = 0; tr_animate(0, 160); }   /* 手勢在原桌面結束 */
		if (prefer && prefer != S->sel && pomelo_ws_visible(prefer)) pomelo_focus(S, prefer);
		return;
	}
	int from = S->ws_cur;
	int resume = tr.active && tr.interactive && tr.from == from && tr.to == n;
	S->ws_cur = n;
	if (S->cursor_mode != POMELO_CURSOR_PASSTHROUGH) { S->cursor_mode = POMELO_CURSOR_PASSTHROUGH; S->grabbed_view = NULL; }
	if (cfg.anim) {
		if (resume) { tr.interactive = 0; }
		else tr_start(from, n, n > from ? 1 : -1, 0);
	} else tr_end_now();
	refresh_all();
	pomelo_focus(S, prefer && pomelo_ws_visible(prefer) ? prefer : NULL);
	if (cfg.anim) tr_animate(1.0, anim_ms());
	pomelo_ws_x_root();
	notify_state();
	pomelo_cursor_refresh(S);
}

void pomelo_ws_step(const Arg *a)
{
	int n = S->ws_cur + a->i;
	if (n < 0 || n >= S->ws_count) return;   /* 到頭不繞回 */
	pomelo_ws_goto(n, NULL);
}

void pomelo_ws_goto_key(const Arg *a) { if (a->i < S->ws_count) pomelo_ws_goto(a->i, NULL); }

static void set_ws_of(struct pomelo_view *v, int n)
{
	v->ws = n;
	pomelo_ws_x_view(v);
	notify_window(v);
	pomelo_ws_refresh(v);
}

void pomelo_ws_move(struct pomelo_view *v, int n, int follow)
{
	if (!v || !v->decorated || n < 0 || n >= S->ws_count) return;
	v = root_of(v);
	int was_sel = S->sel && (S->sel == v || root_of(S->sel) == v);
	struct pomelo_view *c;
	v->sticky = 0;
	set_ws_of(v, n);
	wl_list_for_each(c, &S->views, link)
		if (c != v && c->decorated && c->frame_tree && root_of(c) == v) { c->sticky = 0; set_ws_of(c, n); }
	if (follow && n != S->ws_cur) { pomelo_ws_goto(n, v); }
	else if (was_sel && n != S->ws_cur) pomelo_focus(S, NULL);
	else if (!ov_is_open()) pomelo_restack(S);
	if (ov_is_open()) ov_relayout();
}

void pomelo_ws_move_key(const Arg *a)
{
	if (S->sel && a->i < S->ws_count) pomelo_ws_move(S->sel, a->i, cfg.follow);
}

void pomelo_ws_move_step(const Arg *a)
{
	int n = S->ws_cur + a->i;
	if (S->sel && n >= 0 && n < S->ws_count) pomelo_ws_move(S->sel, n, cfg.follow);
}

void pomelo_ws_sticky(struct pomelo_view *v, int mode)
{
	if (!v || !v->decorated) return;
	v = root_of(v);
	int on = mode == 2 ? !v->sticky : mode;
	struct pomelo_view *c;
	wl_list_for_each(c, &S->views, link)
		if (c->decorated && c->frame_tree && (c == v || root_of(c) == v)) {
			c->sticky = on;
			if (!on) c->ws = S->ws_cur;   /* 取消：留在目前的桌面 */
			pomelo_ws_x_view(c);
			notify_window(c);
			pomelo_ws_refresh(c);
		}
	if (ov_is_open()) ov_relayout();
}

int pomelo_ws_add(void)
{
	if (S->ws_count >= WS_MAX) return -1;
	S->ws_count++;
	pomelo_ws_x_root();
	notify_state();
	return S->ws_count - 1;
}

static int ws_empty(int n)
{
	struct pomelo_view *v;
	wl_list_for_each(v, &S->views, link)
		if (v->decorated && v->frame_tree && !v->sticky && v->ws == n) return 0;
	return 1;
}

int pomelo_ws_remove(int n)
{
	if (n < 0 || n >= S->ws_count || S->ws_count <= WS_MIN || !ws_empty(n)) return -1;
	struct pomelo_view *v;
	wl_list_for_each(v, &S->views, link) {
		if (!v->decorated || v->sticky || v->ws <= n) continue;
		v->ws--;
		pomelo_ws_x_view(v);
		notify_window(v);
	}
	S->ws_count--;
	if (S->ws_cur > n || S->ws_cur >= S->ws_count) {
		S->ws_cur--;
		if (S->ws_cur < 0) S->ws_cur = 0;
	} else if (S->ws_cur == n) {
		/* 目前的桌面被關掉（空的）：留在原編號，視窗清單變成原本的下一桌 */
		refresh_all();
		pomelo_focus(S, NULL);
	}
	refresh_all();
	pomelo_ws_x_root();
	notify_state();
	if (ov_is_open()) ov_relayout();
	return 0;
}

void pomelo_ws_set_count_internal(int n)
{
	if (n < WS_MIN) n = WS_MIN;
	if (n > WS_MAX) n = WS_MAX;
	if (n == S->ws_count) return;
	S->ws_count = n;
	struct pomelo_view *v;
	wl_list_for_each(v, &S->views, link)
		if (v->decorated && !v->sticky && v->ws >= n) { v->ws = n - 1; pomelo_ws_x_view(v); notify_window(v); }
	if (S->ws_cur >= n) S->ws_cur = n - 1;
	refresh_all();
	if (!wl_list_empty(&S->views)) pomelo_focus(S, NULL);
	pomelo_ws_x_root();
	notify_state();
	if (ov_is_open()) ov_relayout();
}

/* ------------------------------------------------------------------ */
/* 觸控板手勢：三指、四指左右滑（跟手），三指／四指往上滑開桌面總覽              */
/* ------------------------------------------------------------------ */

#define SWIPE_DIST 520.0   /* 手指移動多少（libinput 的單位）等於整個畫面寬 */
static struct { int on, fingers; double dx, dy; int dir; } sw;

void pomelo_ws_swipe_begin(int fingers)
{
	sw.on = 0;
	if (!cfg.gesture || fingers < 3 || pomelo_locked() || ov_is_open()) return;
	sw.on = 1; sw.fingers = fingers; sw.dx = sw.dy = 0; sw.dir = 0;
}

void pomelo_ws_swipe_update(double dx, double dy)
{
	if (!sw.on) return;
	sw.dx += dx; sw.dy += dy;
	if (fabs(sw.dx) < 8 || fabs(sw.dx) < fabs(sw.dy)) return;   /* 還沒看出是橫向 */
	int dir = sw.dx < 0 ? 1 : -1;   /* 手指往左＝下一個桌面從右邊進來 */
	int to = S->ws_cur + dir;
	if (dir != sw.dir) {
		sw.dir = dir;
		tr_end_now();
		tr.interactive = 1;
		tr.active = 1; tr.from = S->ws_cur; tr.to = (to >= 0 && to < S->ws_count) ? to : -1; tr.dir = dir;
		refresh_all();
	}
	double p = fabs(sw.dx) / SWIPE_DIST;
	if (p > 1) p = 1;
	if (tr.to < 0) p *= 0.18;   /* 到頭了：只讓畫面橡皮筋似地動一點 */
	if (cfg.anim || 1) tr_apply(p);
}

void pomelo_ws_swipe_end(int cancelled)
{
	if (!sw.on) return;
	sw.on = 0;
	if (!cancelled && fabs(sw.dy) > 220 && fabs(sw.dy) > fabs(sw.dx) * 1.5 && sw.dy < 0) { pomelo_overview(NULL); return; }
	if (!tr.active || !tr.interactive) return;
	if (!cancelled && tr.to >= 0 && tr.p > 0.28) {
		int to = tr.to;
		pomelo_ws_goto(to, NULL);   /* 接著原本的位置滑完 */
	} else {
		tr.interactive = 1;
		tr_animate(0, 180);   /* 彈回去：tr_tick 結束時還原 */
	}
}

/* 開發用：POMELO_WS_TEST=1 時，SIGUSR1／SIGUSR2 模擬一次三指滑動（headless 沒有觸控板）：
 * SIGUSR1 往左滑 400 單位（切到下一個桌面）、SIGUSR2 往右滑 100 單位（不夠遠，彈回原位）。走的是跟 libinput 事件同一組函式 */
static struct { int step, total; double per; struct wl_event_source *timer; } simsw;
static int sim_tick(void *data)
{
	(void)data;
	if (simsw.step == 0) pomelo_ws_swipe_begin(3);
	if (simsw.step < simsw.total) {
		pomelo_ws_swipe_update(simsw.per, 0);
		simsw.step++;
		wl_event_source_timer_update(simsw.timer, 16);
	} else {
		pomelo_ws_swipe_end(0);
		simsw.step = 0;
	}
	return 0;
}
static int sim_signal(int sig, void *data)
{
	(void)data;
	if (simsw.step) return 0;
	simsw.total = 10;
	simsw.per = sig == SIGUSR1 ? -40 : 10;
	wl_event_source_timer_update(simsw.timer, 1);
	return 0;
}

/* ------------------------------------------------------------------ */
/* 畫圖小工具                                                          */
/* ------------------------------------------------------------------ */

static void rgb(cairo_t *cr, unsigned c, double a)
{
	cairo_set_source_rgba(cr, ((c >> 16) & 0xff) / 255.0, ((c >> 8) & 0xff) / 255.0, (c & 0xff) / 255.0, a);
}

static void rrect(cairo_t *cr, double x, double y, double w, double h, double r)
{
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -M_PI_2, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI_2);
	cairo_arc(cr, x + r, y + h - r, r, M_PI_2, M_PI);
	cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI_2);
	cairo_close_path(cr);
}

static void font(cairo_t *cr, double size, int bold)
{
	cairo_select_font_face(cr, FONT, CAIRO_FONT_SLANT_NORMAL, bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, size);
}

static double text_w(const char *s, double size, int bold)
{
	cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_A8, 1, 1);
	cairo_t *cr = cairo_create(sf);
	font(cr, size, bold);
	cairo_text_extents_t e;
	cairo_text_extents(cr, s, &e);
	cairo_destroy(cr);
	cairo_surface_destroy(sf);
	return e.x_advance;
}

static void set_buf(struct wlr_scene_buffer *sb, cairo_surface_t *sf)
{
	struct wlr_buffer *b = pomelo_cairo_to_buffer(sf);
	wlr_scene_buffer_set_buffer(sb, b);
	wlr_buffer_drop(b);
}

/* ------------------------------------------------------------------ */
/* 右鍵選單                                                            */
/* ------------------------------------------------------------------ */

enum { MK_MOVE, MK_STICKY, MK_NEWWS, MK_GOTO, MK_CLOSEWS, MK_CLOSEWIN, MK_SEP };
struct mitem { char label[96]; int kind, arg, enabled, checked; };
#define ITEM_H 30
#define MPAD 6

static struct {
	int open, n, hover, x, y, w, h;
	struct pomelo_view *view;
	struct wlr_scene_tree *tree;
	struct wlr_scene_buffer *buf;
	struct mitem it[24];
	int swallow;
} M;

static int item_y(int i)
{
	int y = MPAD;
	for (int k = 0; k < i; k++) y += M.it[k].kind == MK_SEP ? 9 : ITEM_H;
	return y;
}

static void menu_draw(void)
{
	cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, M.w, M.h);
	cairo_t *cr = cairo_create(sf);
	rrect(cr, 0.5, 0.5, M.w - 1, M.h - 1, 10);
	rgb(cr, 0xf7f7f9, 0.98);
	cairo_fill_preserve(cr);
	rgb(cr, 0x000000, 0.18);
	cairo_set_line_width(cr, 1);
	cairo_stroke(cr);
	font(cr, 14, 0);
	for (int i = 0; i < M.n; i++) {
		int y = item_y(i);
		if (M.it[i].kind == MK_SEP) {
			rgb(cr, 0x000000, 0.12);
			cairo_rectangle(cr, 12, y + 4, M.w - 24, 1);
			cairo_fill(cr);
			continue;
		}
		int hot = i == M.hover && M.it[i].enabled;
		if (hot) { rrect(cr, MPAD, y, M.w - 2 * MPAD, ITEM_H - 2, 6); rgb(cr, ACCENT, 1); cairo_fill(cr); }
		rgb(cr, hot ? 0xffffff : 0x1c1c1e, M.it[i].enabled ? 1 : 0.38);
		if (M.it[i].checked) { cairo_move_to(cr, MPAD + 8, y + 20); cairo_show_text(cr, "\xe2\x9c\x93"); }
		cairo_move_to(cr, MPAD + 28, y + 20);
		cairo_show_text(cr, M.it[i].label);
	}
	cairo_destroy(cr);
	set_buf(M.buf, sf);
	cairo_surface_destroy(sf);
}

static void menu_close(void)
{
	if (!M.open) return;
	M.open = 0;
	if (M.tree) { wlr_scene_node_destroy(&M.tree->node); M.tree = NULL; M.buf = NULL; }
	M.view = NULL;
	pomelo_cursor_refresh(S);
}

static void menu_add(const char *label, int kind, int arg, int enabled, int checked)
{
	if (M.n >= (int)(sizeof M.it / sizeof M.it[0])) return;
	struct mitem *m = &M.it[M.n++];
	snprintf(m->label, sizeof m->label, "%s", label ? label : "");
	m->kind = kind; m->arg = arg; m->enabled = enabled; m->checked = checked;
}

static void menu_show(double x, double y)
{
	double mw = 0;
	for (int i = 0; i < M.n; i++) mw = MAXV(mw, text_w(M.it[i].label, 14, 0));
	M.w = (int)mw + 28 + 24 + 2 * MPAD;
	M.h = item_y(M.n) + MPAD;
	int mon = pomelo_mon_at(S, (int)x, (int)y);
	Rect r = S->mons[mon];
	M.x = (int)MINV(x, r.x + r.w - M.w - 4);
	M.y = (int)MINV(y, r.y + r.h - M.h - 4);
	if (M.x < r.x) M.x = r.x;
	if (M.y < r.y) M.y = r.y;
	if (M.tree) wlr_scene_node_destroy(&M.tree->node);
	M.tree = wlr_scene_tree_create(&S->scene->tree);
	M.buf = wlr_scene_buffer_create(M.tree, NULL);
	wlr_scene_node_set_position(&M.tree->node, M.x, M.y);
	M.hover = -1;
	M.open = 1;
	M.swallow = 0;
	menu_draw();
	wlr_seat_pointer_clear_focus(S->seat);
	wlr_cursor_set_xcursor(S->cursor, S->xcursor_mgr, "default");
	pomelo_ws_stack_fix();
}

static void add_move_items(struct pomelo_view *v)
{
	char b[96];
	for (int i = 0; i < S->ws_count; i++) {
		snprintf(b, sizeof b, _("移到桌面 %d"), i + 1);
		menu_add(b, MK_MOVE, i, v->sticky || v->ws != i, !v->sticky && v->ws == i);
	}
	if (S->ws_count < WS_MAX) menu_add(_("移到新桌面"), MK_NEWWS, 0, 1, 0);
	menu_add("", MK_SEP, 0, 0, 0);
	menu_add(_("在所有桌面顯示"), MK_STICKY, 0, 1, v->sticky);
}

void pomelo_ws_open_view_menu(struct pomelo_view *v, double x, double y)
{
	if (!v || !v->decorated || pomelo_locked()) return;
	menu_close();
	M.n = 0;
	M.view = v;
	add_move_items(v);
	menu_add("", MK_SEP, 0, 0, 0);
	menu_add(_("關閉視窗"), MK_CLOSEWIN, 0, 1, 0);
	menu_show(x, y);
}

static void menu_act(struct mitem it)
{
	struct pomelo_view *v = M.view;
	menu_close();
	switch (it.kind) {
	case MK_MOVE: if (v) pomelo_ws_move(v, it.arg, ov_is_open() ? 0 : cfg.follow); break;
	case MK_NEWWS: { int n = pomelo_ws_add(); if (n >= 0 && v) pomelo_ws_move(v, n, ov_is_open() ? 0 : cfg.follow); break; }
	case MK_STICKY: if (v) pomelo_ws_sticky(v, 2); break;
	case MK_GOTO: if (ov_is_open()) ov_close(NULL, it.arg); else pomelo_ws_goto(it.arg, NULL); break;
	case MK_CLOSEWS: pomelo_ws_remove(it.arg); break;
	case MK_CLOSEWIN: if (v) pomelo_view_close(v); break;
	}
}

static int menu_at(double x, double y)
{
	double lx = x - M.x, ly = y - M.y;
	if (lx < 0 || ly < 0 || lx >= M.w || ly >= M.h) return -2;
	for (int i = 0; i < M.n; i++) {
		int y0 = item_y(i);
		if (M.it[i].kind != MK_SEP && ly >= y0 && ly < y0 + ITEM_H) return i;
	}
	return -1;
}

/* ------------------------------------------------------------------ */
/* 桌面總覽                                                            */
/* ------------------------------------------------------------------ */

#define OV_MAXTH 64
static struct {
	int open, mon;
	Rect M;
	struct wlr_scene_tree *tree;
	struct wlr_scene_rect *dim;
	struct wlr_scene_buffer *card_buf[WS_MAX], *label_buf[WS_MAX], *plus_buf;
	struct { double x, y, w, h; } card[WS_MAX], plus;
	double k;
	int hover, hover_plus, sel;
	struct { struct pomelo_view *v; double x, y, w, h; } th[OV_MAXTH];
	int nth;
	struct pomelo_view *press_v;
	double press_x, press_y, grab_dx, grab_dy;
	int dragging, press_card, press_plus;
	double alpha;
	long long t0;
	struct wl_event_source *timer;
} OV;

static int ov_is_open(void) { return OV.open; }

static int in_rect(double px, double py, double x, double y, double w, double h)
{
	return px >= x && py >= y && px < x + w && py < y + h;
}

static int ws_windows(int n)
{
	int c = 0;
	for (int i = 0; i < OV.nth; i++) if (OV.th[i].v->ws == n && !OV.th[i].v->sticky) c++;
	return c;
}

static void card_draw(int i)
{
	int w = (int)OV.card[i].w, h = (int)OV.card[i].h;
	cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	cairo_t *cr = cairo_create(sf);
	rrect(cr, 0, 0, w, h, 14);
	cairo_clip(cr);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, h);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.26, 0.31, 0.42);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.15, 0.17, 0.25);
	cairo_set_source(cr, g);
	cairo_paint(cr);
	cairo_pattern_destroy(g);
	/* 小桌面的樣子：上面一條選單列、下面一個 Dock 的小膠囊 */
	rgb(cr, 0x000000, 0.28);
	cairo_rectangle(cr, 0, 0, w, MAXV(4, h * 0.035));
	cairo_fill(cr);
	rrect(cr, w * 0.36, h - MAXV(7, h * 0.05) - 4, w * 0.28, MAXV(5, h * 0.036), MAXV(3, h * 0.018));
	rgb(cr, 0xffffff, 0.30);
	cairo_fill(cr);
	if (!ws_windows(i)) {
		font(cr, 14, 0);
		const char *t = _("（沒有視窗）");
		cairo_text_extents_t e;
		cairo_text_extents(cr, t, &e);
		rgb(cr, 0xffffff, 0.45);
		cairo_move_to(cr, (w - e.x_advance) / 2, h / 2 + 5);
		cairo_show_text(cr, t);
	}
	cairo_reset_clip(cr);
	int cur = i == S->ws_cur;
	double bw = cur ? 3 : (i == OV.hover || i == OV.sel ? 2 : 1);
	rrect(cr, bw / 2, bw / 2, w - bw, h - bw, 14 - bw / 2);
	if (cur) rgb(cr, ACCENT, 1);
	else if (i == OV.hover || i == OV.sel) rgb(cr, 0xffffff, 0.7);
	else rgb(cr, 0xffffff, 0.22);
	cairo_set_line_width(cr, bw);
	cairo_stroke(cr);
	cairo_destroy(cr);
	set_buf(OV.card_buf[i], sf);
	cairo_surface_destroy(sf);

	/* 卡片下面的名稱 */
	char b[64];
	snprintf(b, sizeof b, _("桌面 %d"), i + 1);
	int lw = (int)OV.card[i].w, lh = 30;
	sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, lw, lh);
	cr = cairo_create(sf);
	font(cr, 15, cur);
	cairo_text_extents_t e;
	cairo_text_extents(cr, b, &e);
	rgb(cr, 0xffffff, cur ? 1 : 0.82);
	cairo_move_to(cr, (lw - e.x_advance) / 2, 21);
	cairo_show_text(cr, b);
	cairo_destroy(cr);
	set_buf(OV.label_buf[i], sf);
	cairo_surface_destroy(sf);
}

static void plus_draw(void)
{
	if (!OV.plus_buf) return;
	int w = (int)OV.plus.w, h = (int)OV.plus.h;
	cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	cairo_t *cr = cairo_create(sf);
	rrect(cr, 0.5, 0.5, w - 1, h - 1, h / 2.0 - 0.5);
	rgb(cr, 0xffffff, OV.hover_plus ? 0.30 : 0.16);
	cairo_fill_preserve(cr);
	rgb(cr, 0xffffff, OV.hover_plus ? 0.8 : 0.4);
	cairo_set_line_width(cr, 1);
	cairo_stroke(cr);
	font(cr, 15, 0);
	const char *t = _("新增桌面");
	cairo_text_extents_t e;
	cairo_text_extents(cr, t, &e);
	double tw = e.x_advance + 24;
	rgb(cr, 0xffffff, 1);
	double x0 = (w - tw) / 2;
	cairo_set_line_width(cr, 2);
	cairo_move_to(cr, x0 + 4, h / 2.0); cairo_line_to(cr, x0 + 16, h / 2.0);
	cairo_move_to(cr, x0 + 10, h / 2.0 - 6); cairo_line_to(cr, x0 + 10, h / 2.0 + 6);
	cairo_stroke(cr);
	cairo_move_to(cr, x0 + 24, h / 2.0 + 5);
	cairo_show_text(cr, t);
	cairo_destroy(cr);
	set_buf(OV.plus_buf, sf);
	cairo_surface_destroy(sf);
}

static void thumb_place(int i, double x, double y)
{
	struct pomelo_view *v = OV.th[i].v;
	double k = OV.k;
	double w = MAXV(6, pomelo_fw(v) * k), h = MAXV(6, pomelo_fh(v) * k);
	OV.th[i].x = x; OV.th[i].y = y; OV.th[i].w = w; OV.th[i].h = h;
	wlr_scene_node_set_position(&v->frame_tree->node, (int)x, (int)y);
	int bw = pomelo_bw(v), th = pomelo_th(v);
	struct wlr_scene_buffer *cb = pomelo_content_buffer(v);
	int gx, gy;
	pomelo_view_geo_offset(v, &gx, &gy);
	struct wlr_surface *sfc = pomelo_view_surface(v);
	if (v->decorated && !v->csd) {
		pomelo_frame_overview(v, (int)w, (int)h);
		if (v->deco_buffer) wlr_scene_buffer_set_dest_size(v->deco_buffer, (int)w, MAXV(3, (int)(th * k)));
	}
	wlr_scene_node_set_position(&v->content_tree->node, (int)((bw - gx) * k), (int)((th - gy) * k));
	if (cb) {
		if (v->csd && sfc) wlr_scene_buffer_set_dest_size(cb, MAXV(1, (int)(sfc->current.width * k)), MAXV(1, (int)(sfc->current.height * k)));
		else wlr_scene_buffer_set_dest_size(cb, MAXV(1, (int)(v->w * k)), MAXV(1, (int)(v->h * k)));
	}
	v->ov_w = (int)(v->w * k);
	v->ov_h = (int)(v->h * k);
	if (v->popup_tree) wlr_scene_node_set_enabled(&v->popup_tree->node, false);
	wlr_scene_node_set_enabled(&v->frame_tree->node, true);
}

static void ov_layout(void)
{
	Rect U = pomelo_workarea(S, OV.mon);
	int N = S->ws_count;
	int cols = N <= 2 ? N : N <= 4 ? 2 : N <= 6 ? 3 : N <= 8 ? 4 : 5;
	int rows = (N + cols - 1) / cols;
	double padx = 56, padt = 22, padb = 96, gapx = 36, gapy = 14, labh = 32;
	double areaw = U.w - 2 * padx, areah = U.h - padt - padb - (S->ws_count < WS_MAX ? 46 : 0);
	double cellw = (areaw - gapx * (cols - 1)) / cols;
	double cellh = (areah - gapy * (rows - 1)) / rows;
	double cw = MINV(cellw, (cellh - labh) * OV.M.w / OV.M.h);
	if (cw > OV.M.w * 0.62) cw = OV.M.w * 0.62;
	double ch = cw * OV.M.h / OV.M.w;
	OV.k = cw / OV.M.w;
	double totw = cols * cw + (cols - 1) * gapx;
	double toth = rows * (ch + labh) + (rows - 1) * gapy;
	double ox = U.x + (U.w - totw) / 2, oy = U.y + padt + (areah - toth) / 2;
	if (oy < U.y + padt) oy = U.y + padt;
	for (int i = 0; i < WS_MAX; i++) {
		if (i >= N) {   /* 超過的卡片（剛關掉桌面）收起來 */
			if (OV.card_buf[i]) { wlr_scene_node_destroy(&OV.card_buf[i]->node); OV.card_buf[i] = NULL; }
			if (OV.label_buf[i]) { wlr_scene_node_destroy(&OV.label_buf[i]->node); OV.label_buf[i] = NULL; }
			continue;
		}
		int c = i % cols, r = i / cols;
		OV.card[i].x = ox + c * (cw + gapx);
		OV.card[i].y = oy + r * (ch + labh + gapy);
		OV.card[i].w = cw; OV.card[i].h = ch;
		if (!OV.card_buf[i]) {
			OV.card_buf[i] = wlr_scene_buffer_create(OV.tree, NULL);
			OV.label_buf[i] = wlr_scene_buffer_create(OV.tree, NULL);
			wlr_scene_node_lower_to_bottom(&OV.label_buf[i]->node);
			wlr_scene_node_lower_to_bottom(&OV.card_buf[i]->node);
			wlr_scene_node_lower_to_bottom(&OV.dim->node);
		}
		wlr_scene_node_set_position(&OV.card_buf[i]->node, (int)OV.card[i].x, (int)OV.card[i].y);
		wlr_scene_node_set_position(&OV.label_buf[i]->node, (int)OV.card[i].x, (int)(OV.card[i].y + ch + 4));
	}
	if (S->ws_count < WS_MAX) {
		OV.plus.w = 168; OV.plus.h = 36;
		OV.plus.x = U.x + (U.w - OV.plus.w) / 2;
		OV.plus.y = oy + toth + 12;
		if (OV.plus.y + OV.plus.h > U.y + U.h - 60) OV.plus.y = U.y + U.h - 60 - OV.plus.h;
		if (!OV.plus_buf) OV.plus_buf = wlr_scene_buffer_create(OV.tree, NULL);
		wlr_scene_node_set_position(&OV.plus_buf->node, (int)OV.plus.x, (int)OV.plus.y);
	} else if (OV.plus_buf) { wlr_scene_node_destroy(&OV.plus_buf->node); OV.plus_buf = NULL; OV.plus.w = 0; }
	/* 縮圖：每個桌面的視窗依各自在螢幕上的位置縮進卡片（排在後面的先放，前面的蓋在上面） */
	for (int i = 0; i < OV.nth; i++) {
		struct pomelo_view *v = OV.th[i].v;
		int ws = v->sticky ? S->ws_cur : v->ws;
		if (ws >= N) ws = N - 1;
		double x = OV.card[ws].x + (v->x - OV.M.x) * OV.k, y = OV.card[ws].y + (v->y - OV.M.y) * OV.k;
		thumb_place(i, x, y);
	}
	for (int i = 0; i < N; i++) card_draw(i);
	plus_draw();
	pomelo_ws_stack_fix();
}

static void ov_relayout(void) { if (OV.open) ov_layout(); }

static void ov_fade(double a)
{
	OV.alpha = a;
	float c[4] = { 0.03f, 0.04f, 0.07f, (float)(0.62 * a) };
	wlr_scene_rect_set_color(OV.dim, c);
	for (int i = 0; i < WS_MAX; i++) {
		if (OV.card_buf[i]) wlr_scene_buffer_set_opacity(OV.card_buf[i], (float)a);
		if (OV.label_buf[i]) wlr_scene_buffer_set_opacity(OV.label_buf[i], (float)a);
	}
	if (OV.plus_buf) wlr_scene_buffer_set_opacity(OV.plus_buf, (float)a);
	for (int i = 0; i < OV.nth; i++) {
		struct pomelo_view *v = OV.th[i].v;
		pomelo_frame_set_opacity(v, a);
		struct wlr_scene_buffer *cb = pomelo_content_buffer(v);
		if (cb) wlr_scene_buffer_set_opacity(cb, (float)a);
	}
}

static int ov_tick(void *data)
{
	(void)data;
	if (!OV.open) return 0;
	double t = (double)(now_ms() - OV.t0) / 170.0;
	if (t >= 1) { ov_fade(1); return 0; }
	ov_fade(ease_out(t));
	wl_event_source_timer_update(OV.timer, 12);
	return 0;
}

void pomelo_overview(const Arg *a)
{
	(void)a;
	if (OV.open) { ov_close(NULL, -1); return; }
	if (pomelo_locked() || !S->nmons) return;
	menu_close();
	tr_end_now();
	if (S->cursor_mode != POMELO_CURSOR_PASSTHROUGH) { S->cursor_mode = POMELO_CURSOR_PASSTHROUGH; S->grabbed_view = NULL; }
	OV.mon = pomelo_pointer_mon(S);
	OV.M = S->mons[OV.mon];
	OV.nth = 0;
	struct pomelo_view *v;
	/* 清單前面是最近用的：反過來放，最近用的縮圖在最上面 */
	wl_list_for_each_reverse(v, &S->views, link) {
		if (!v->decorated || !v->frame_tree || v->minimized || OV.nth >= OV_MAXTH) continue;
		int cx = v->x + pomelo_fw(v) / 2, cy = v->y + pomelo_fh(v) / 2;
		if (pomelo_mon_at(S, cx, cy) != OV.mon) continue;
		OV.th[OV.nth++].v = v;
	}
	S->overview_active = 1;
	OV.open = 1;
	OV.hover = -1; OV.hover_plus = 0; OV.sel = S->ws_cur;
	OV.press_v = NULL; OV.dragging = 0; OV.press_card = -1; OV.press_plus = 0;
	OV.tree = wlr_scene_tree_create(&S->scene->tree);
	float c[4] = { 0.03f, 0.04f, 0.07f, 0.0f };
	OV.dim = wlr_scene_rect_create(OV.tree, OV.M.w, OV.M.h, c);
	wlr_scene_node_set_position(&OV.dim->node, OV.M.x, OV.M.y);
	memset(OV.card_buf, 0, sizeof OV.card_buf);
	memset(OV.label_buf, 0, sizeof OV.label_buf);
	OV.plus_buf = NULL;
	wlr_seat_pointer_clear_focus(S->seat);
	wlr_cursor_set_xcursor(S->cursor, S->xcursor_mgr, "default");
	ov_layout();
	ov_fade(0);
	if (!OV.timer) OV.timer = wl_event_loop_add_timer(S->wl_event_loop, ov_tick, NULL);
	OV.t0 = now_ms();
	wl_event_source_timer_update(OV.timer, 12);
}

/* focus：結束後要拿焦點的視窗；goto_ws：結束後要切到的桌面（-1＝留在目前） */
static void ov_close(struct pomelo_view *focus, int goto_ws)
{
	if (!OV.open) return;
	OV.open = 0;
	if (OV.timer) wl_event_source_timer_update(OV.timer, 0);
	if (OV.tree) { wlr_scene_node_destroy(&OV.tree->node); OV.tree = NULL; }
	memset(OV.card_buf, 0, sizeof OV.card_buf);
	memset(OV.label_buf, 0, sizeof OV.label_buf);
	OV.plus_buf = NULL;
	menu_close();
	S->overview_active = 0;
	for (int i = 0; i < OV.nth; i++) {
		struct pomelo_view *v = OV.th[i].v;
		if (!v->frame_tree) continue;
		struct wlr_scene_buffer *cb = pomelo_content_buffer(v);
		if (cb) { wlr_scene_buffer_set_dest_size(cb, 0, 0); wlr_scene_buffer_set_opacity(cb, 1.0f); }
		if (v->decorated && v->deco_buffer) wlr_scene_buffer_set_dest_size(v->deco_buffer, 0, 0);
		pomelo_frame_set_opacity(v, 1.0);
		if (v->popup_tree) wlr_scene_node_set_enabled(&v->popup_tree->node, true);
		v->ov_w = v->ov_h = 0;
	}
	for (int i = 0; i < OV.nth; i++) {   /* 位置、外框、圓角、陰影都恢復 */
		struct pomelo_view *v = OV.th[i].v;
		if (!v->frame_tree) continue;
		pomelo_apply_geom(v);
		pomelo_frame_layout(v);
		pomelo_shadow_refresh(v);
	}
	OV.nth = 0;
	refresh_all();
	if (goto_ws >= 0 && goto_ws != S->ws_cur) pomelo_ws_goto(goto_ws, focus);
	else if (focus) pomelo_activate_view(focus);
	else pomelo_focus(S, S->sel);
	pomelo_cursor_refresh(S);
}

void pomelo_overview_cancel(struct pomelo_server *server) { (void)server; ov_close(NULL, -1); }

static int card_at(double x, double y)
{
	for (int i = 0; i < S->ws_count; i++)
		if (in_rect(x, y, OV.card[i].x, OV.card[i].y, OV.card[i].w, OV.card[i].h + 30)) return i;
	return -1;
}

static int thumb_at(double x, double y)
{
	for (int i = OV.nth - 1; i >= 0; i--) {   /* 最近用的在最後面、也在最上面 */
		if (in_rect(x, y, OV.th[i].x, OV.th[i].y, OV.th[i].w, OV.th[i].h)) return i;
	}
	return -1;
}

static void ov_hover(double x, double y)
{
	int h = card_at(x, y), hp = OV.plus.w > 0 && in_rect(x, y, OV.plus.x, OV.plus.y, OV.plus.w, OV.plus.h);
	if (h == OV.hover && hp == OV.hover_plus) return;
	int old = OV.hover;
	OV.hover = h;
	OV.hover_plus = hp;
	if (old >= 0 && old < S->ws_count) card_draw(old);
	if (h >= 0) card_draw(h);
	plus_draw();
}

int pomelo_ws_pointer_motion(double x, double y)
{
	if (M.open) {
		int i = menu_at(x, y);
		if (i < 0) i = -1;
		if (i != M.hover) { M.hover = i; menu_draw(); }
		return 1;
	}
	if (!OV.open) return 0;
	if (OV.press_v) {
		if (!OV.dragging && (fabs(x - OV.press_x) > 6 || fabs(y - OV.press_y) > 6)) {
			OV.dragging = 1;
			for (int i = 0; i < OV.nth; i++)
				if (OV.th[i].v == OV.press_v) { OV.grab_dx = x - OV.th[i].x; OV.grab_dy = y - OV.th[i].y; }
			wlr_scene_node_raise_to_top(&OV.press_v->frame_tree->node);
		}
		if (OV.dragging) {
			wlr_scene_node_set_position(&OV.press_v->frame_tree->node, (int)(x - OV.grab_dx), (int)(y - OV.grab_dy));
			ov_hover(x, y);
		}
		return 1;
	}
	ov_hover(x, y);
	return 1;
}

int pomelo_ws_pointer_button(uint32_t button, int pressed, double x, double y)
{
	if (M.open) {
		if (pressed) {
			int i = menu_at(x, y);
			if (i >= 0 && M.it[i].enabled && button == BTN_LEFT) { struct mitem it = M.it[i]; menu_act(it); }
			else if (i == -1 && button == BTN_LEFT) return 1;   /* 分隔線：不關 */
			else menu_close();
			M.swallow = 1;
		}
		return 1;
	}
	if (M.swallow && !pressed) { M.swallow = 0; return 1; }
	if (!OV.open) return 0;
	if (pressed) {
		int ti = thumb_at(x, y);
		if (button == BTN_RIGHT) {
			if (ti >= 0) {
				M.n = 0; M.view = OV.th[ti].v;
				add_move_items(M.view);
				menu_add("", MK_SEP, 0, 0, 0);
				menu_add(_("關閉視窗"), MK_CLOSEWIN, 0, 1, 0);
				menu_show(x, y);
			} else {
				int c = card_at(x, y);
				if (c >= 0) {
					M.n = 0; M.view = NULL;
					menu_add(_("切換到此桌面"), MK_GOTO, c, 1, c == S->ws_cur);
					menu_add(_("關閉此桌面"), MK_CLOSEWS, c, S->ws_count > WS_MIN && ws_windows(c) == 0, 0);
					menu_show(x, y);
				}
			}
			return 1;
		}
		if (button != BTN_LEFT) return 1;
		OV.press_v = NULL; OV.dragging = 0; OV.press_card = -1; OV.press_plus = 0;
		if (ti >= 0) { OV.press_v = OV.th[ti].v; OV.press_x = x; OV.press_y = y; }
		else if (OV.plus.w > 0 && in_rect(x, y, OV.plus.x, OV.plus.y, OV.plus.w, OV.plus.h)) OV.press_plus = 1;
		else OV.press_card = card_at(x, y);
		if (!OV.press_v && !OV.press_plus && OV.press_card < 0) ov_close(NULL, -1);   /* 點空白處＝離開 */
		return 1;
	}
	/* 放開 */
	if (OV.press_v) {
		struct pomelo_view *v = OV.press_v;
		OV.press_v = NULL;
		if (OV.dragging) {
			OV.dragging = 0;
			int c = card_at(x, y);
			if (c >= 0 && (v->sticky || c != v->ws)) pomelo_ws_move(v, c, 0);
			else ov_layout();
			ov_hover(x, y);
		} else {
			ov_close(v, v->sticky ? S->ws_cur : v->ws);   /* 點縮圖：切到它的桌面並叫出它 */
		}
	} else if (OV.press_plus) {
		OV.press_plus = 0;
		if (OV.plus.w > 0 && in_rect(x, y, OV.plus.x, OV.plus.y, OV.plus.w, OV.plus.h)) {
			if (pomelo_ws_add() >= 0) { ov_layout(); ov_fade(1); }
		}
	} else if (OV.press_card >= 0) {
		int c = OV.press_card;
		OV.press_card = -1;
		if (card_at(x, y) == c) ov_close(NULL, c);
	}
	return 1;
}

int pomelo_ws_pointer_axis(double dy)
{
	if (!OV.open && !M.open) return 0;
	return 1;
}

static int is_modifier(xkb_keysym_t s)
{
	return s == XKB_KEY_Shift_L || s == XKB_KEY_Shift_R || s == XKB_KEY_Control_L || s == XKB_KEY_Control_R ||
	       s == XKB_KEY_Alt_L || s == XKB_KEY_Alt_R || s == XKB_KEY_Super_L || s == XKB_KEY_Super_R ||
	       s == XKB_KEY_Meta_L || s == XKB_KEY_Meta_R || s == XKB_KEY_Caps_Lock || s == XKB_KEY_Num_Lock;
}

int pomelo_ws_key(xkb_keysym_t sym, unsigned mods)
{
	if (is_modifier(sym)) return 0;
	if (M.open) {
		if (sym == XKB_KEY_Escape) menu_close();
		return 1;
	}
	if (!OV.open) return 0;
	/* 帶 Super／Ctrl／Alt 的組合鍵（Super+1、Ctrl+Alt+→…）照一般快捷鍵處理，只有 Tab／E 是離開 */
	if ((mods & (WLR_MODIFIER_LOGO | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT)) && sym != XKB_KEY_Tab && sym != XKB_KEY_e) return 0;
	int old = OV.sel;
	int N = S->ws_count;
	int cols = N <= 2 ? N : N <= 4 ? 2 : N <= 6 ? 3 : N <= 8 ? 4 : 5;
	switch (sym) {
	case XKB_KEY_Escape: case XKB_KEY_Tab: case XKB_KEY_e: ov_close(NULL, -1); return 1;
	case XKB_KEY_Return: case XKB_KEY_KP_Enter: case XKB_KEY_space: ov_close(NULL, OV.sel); return 1;
	case XKB_KEY_Left: if (OV.sel > 0) OV.sel--; break;
	case XKB_KEY_Right: if (OV.sel < N - 1) OV.sel++; break;
	case XKB_KEY_Up: if (OV.sel >= cols) OV.sel -= cols; break;
	case XKB_KEY_Down: if (OV.sel + cols < N) OV.sel += cols; break;
	case XKB_KEY_plus: case XKB_KEY_equal: case XKB_KEY_KP_Add: if (pomelo_ws_add() >= 0) ov_layout(); return 1;
	default:
		if (sym >= XKB_KEY_1 && sym <= XKB_KEY_9) { if ((int)(sym - XKB_KEY_1) < N) ov_close(NULL, (int)(sym - XKB_KEY_1)); return 1; }
		return 1;
	}
	if (old != OV.sel) { if (old >= 0 && old < N) card_draw(old); card_draw(OV.sel); }
	return 1;
}

/* pomelo_restack 之後：總覽、選單拉回最上層（面板與 Dock 還是在總覽上面） */
void pomelo_ws_stack_fix(void)
{
	if (OV.open && OV.tree) {
		wlr_scene_node_raise_to_top(&OV.tree->node);
		for (int i = 0; i < OV.nth; i++)
			if (OV.th[i].v->frame_tree) wlr_scene_node_raise_to_top(&OV.th[i].v->frame_tree->node);
		if (OV.dragging && OV.press_v && OV.press_v->frame_tree) wlr_scene_node_raise_to_top(&OV.press_v->frame_tree->node);
		pomelo_layers_raise_top();
	}
	if (M.open && M.tree) wlr_scene_node_raise_to_top(&M.tree->node);
}

void pomelo_ws_view_gone(struct pomelo_view *v)
{
	if (M.open && M.view == v) menu_close();
	if (OV.press_v == v) { OV.press_v = NULL; OV.dragging = 0; }
}

/* ------------------------------------------------------------------ */
/* EWMH（XWayland）                                                     */
/* ------------------------------------------------------------------ */

enum { XA_NDESK, XA_CDESK, XA_WMDESK, XA_NAMES, XA_VIEWPORT, XA_GEOM, XA_SUPPORTED, XA_LAST };
static xcb_atom_t xa[XA_LAST];

void pomelo_ws_x_view(struct pomelo_view *v)
{
	if (!S->xc || !xa[XA_WMDESK] || !v->decorated) return;
	uint32_t d = v->sticky ? STICKY_ALL : (uint32_t)v->ws;
	if (v->xsurface)
		xcb_change_property(S->xc, XCB_PROP_MODE_REPLACE, v->xsurface->window_id, xa[XA_WMDESK], XCB_ATOM_CARDINAL, 32, 1, &d);
	if (v->xproxy)
		xcb_change_property(S->xc, XCB_PROP_MODE_REPLACE, v->xproxy, xa[XA_WMDESK], XCB_ATOM_CARDINAL, 32, 1, &d);
	xcb_flush(S->xc);
}

void pomelo_ws_x_root(void)
{
	if (!S || !S->xc || !xa[XA_NDESK]) return;
	uint32_t n = (uint32_t)S->ws_count, c = (uint32_t)S->ws_cur;
	xcb_change_property(S->xc, XCB_PROP_MODE_REPLACE, S->x_root, xa[XA_NDESK], XCB_ATOM_CARDINAL, 32, 1, &n);
	xcb_change_property(S->xc, XCB_PROP_MODE_REPLACE, S->x_root, xa[XA_CDESK], XCB_ATOM_CARDINAL, 32, 1, &c);
	char names[WS_MAX * 48];
	int len = 0;
	for (int i = 0; i < S->ws_count; i++) len += snprintf(names + len, sizeof names - (size_t)len, _("桌面 %d"), i + 1) + 1;
	xcb_change_property(S->xc, XCB_PROP_MODE_REPLACE, S->x_root, xa[XA_NAMES], S->utf8_string, 8, (uint32_t)len, names);
	uint32_t vp[WS_MAX * 2] = { 0 };
	xcb_change_property(S->xc, XCB_PROP_MODE_REPLACE, S->x_root, xa[XA_VIEWPORT], XCB_ATOM_CARDINAL, 32, (uint32_t)(2 * S->ws_count), vp);
	uint32_t geom[2] = { (uint32_t)S->mons[S->pmon].w, (uint32_t)S->mons[S->pmon].h };
	xcb_change_property(S->xc, XCB_PROP_MODE_REPLACE, S->x_root, xa[XA_GEOM], XCB_ATOM_CARDINAL, 32, 2, geom);
	xcb_flush(S->xc);
}

void pomelo_ws_x_setup(struct pomelo_server *s)
{
	static const char *names[XA_LAST] = { "_NET_NUMBER_OF_DESKTOPS", "_NET_CURRENT_DESKTOP", "_NET_WM_DESKTOP",
	                                      "_NET_DESKTOP_NAMES", "_NET_DESKTOP_VIEWPORT", "_NET_DESKTOP_GEOMETRY", "_NET_SUPPORTED" };
	xcb_intern_atom_cookie_t ck[XA_LAST];
	for (int i = 0; i < XA_LAST; i++) ck[i] = xcb_intern_atom(s->xc, 0, (uint16_t)strlen(names[i]), names[i]);
	for (int i = 0; i < XA_LAST; i++) {
		xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(s->xc, ck[i], NULL);
		xa[i] = r ? r->atom : XCB_ATOM_NONE;
		free(r);
	}
	/* 附加到 wlroots 的 xwm 寫的 _NET_SUPPORTED：wmctrl 之類的工具會看這個 */
	xcb_atom_t sup[6] = { xa[XA_NDESK], xa[XA_CDESK], xa[XA_WMDESK], xa[XA_NAMES], xa[XA_VIEWPORT], xa[XA_GEOM] };
	xcb_change_property(s->xc, XCB_PROP_MODE_APPEND, s->x_root, xa[XA_SUPPORTED], XCB_ATOM_ATOM, 32, 6, sup);
	pomelo_ws_x_root();
	struct pomelo_view *v;
	wl_list_for_each(v, &s->views, link) pomelo_ws_x_view(v);
}

int pomelo_ws_x_message(struct pomelo_server *s, xcb_client_message_event_t *cm)
{
	if (cm->format != 32 || !xa[XA_CDESK]) return 0;
	const uint32_t *d = cm->data.data32;
	if (cm->type == xa[XA_CDESK]) { pomelo_ws_goto((int)d[0], NULL); return 1; }
	if (cm->type == xa[XA_NDESK]) { pomelo_ws_set_count_internal((int)d[0]); return 1; }
	if (cm->type == xa[XA_WMDESK]) {
		struct pomelo_view *v;
		wl_list_for_each(v, &s->views, link)
			if (v->decorated && v->frame_tree && ((v->xsurface && v->xsurface->window_id == cm->window) || (v->xproxy && v->xproxy == cm->window))) {
				if (d[0] == STICKY_ALL) pomelo_ws_sticky(v, 1);
				else if ((int)d[0] < s->ws_count) pomelo_ws_move(v, (int)d[0], 0);
				return 1;
			}
		return 1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* 自訂協定 pomelo_workspace_v1                                         */
/* ------------------------------------------------------------------ */

struct wsres { struct wl_list link; struct wl_resource *res; };
static struct wl_list wsres_list;
static struct wl_global *ws_global;

static void notify_state(void)
{
	struct wsres *r;
	wl_list_for_each(r, &wsres_list, link)
		pomelo_workspace_manager_v1_send_state(r->res, (uint32_t)S->ws_count, (uint32_t)S->ws_cur);
}

/* 這位客戶端那邊、這個視窗的視窗清單 handle 的物件編號（沒綁視窗清單就是 0） */
static uint32_t toplevel_id_for(struct pomelo_view *v, struct wl_client *c)
{
	if (!v->ftl) return 0;
	struct wl_resource *res;
	wl_resource_for_each(res, &v->ftl->resources)
		if (wl_resource_get_client(res) == c) return wl_resource_get_id(res);
	return 0;
}

static void send_window(struct wsres *r, struct pomelo_view *v)
{
	uint32_t id = toplevel_id_for(v, wl_resource_get_client(r->res));
	if (id) pomelo_workspace_manager_v1_send_window(r->res, id, v->sticky ? STICKY_ALL : (uint32_t)v->ws);
}

static void notify_window(struct pomelo_view *v)
{
	struct wsres *r;
	wl_list_for_each(r, &wsres_list, link) send_window(r, v);
}

void pomelo_ws_notify_window(struct pomelo_view *v) { notify_window(v); }

static struct pomelo_view *view_by_id(struct wl_client *c, uint32_t id)
{
	struct pomelo_view *v;
	if (!id) return S->sel;
	wl_list_for_each(v, &S->views, link)
		if (v->ftl && toplevel_id_for(v, c) == id) return v;
	return NULL;
}

static void req_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void req_goto(struct wl_client *c, struct wl_resource *r, uint32_t i) { (void)c; (void)r; pomelo_ws_goto((int)i, NULL); }
static void req_step(struct wl_client *c, struct wl_resource *r, int32_t d) { (void)c; (void)r; Arg a = { .i = d < 0 ? -1 : 1 }; pomelo_ws_step(&a); }
static void req_move(struct wl_client *c, struct wl_resource *r, uint32_t id, uint32_t i, uint32_t follow)
{
	(void)r;
	struct pomelo_view *v = view_by_id(c, id);
	if (v && v->decorated) pomelo_ws_move(v, (int)i, (int)follow);
}
static void req_sticky(struct wl_client *c, struct wl_resource *r, uint32_t id, uint32_t mode)
{
	(void)r;
	struct pomelo_view *v = view_by_id(c, id);
	if (v) pomelo_ws_sticky(v, (int)mode);
}
static void req_add(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; pomelo_ws_add(); }
static void req_remove(struct wl_client *c, struct wl_resource *r, uint32_t i) { (void)c; (void)r; pomelo_ws_remove((int)i); }
static void req_overview(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; pomelo_overview(NULL); }
static void req_sync(struct wl_client *c, struct wl_resource *r)
{
	(void)c;
	pomelo_workspace_manager_v1_send_state(r, (uint32_t)S->ws_count, (uint32_t)S->ws_cur);
	struct wsres *w;
	wl_list_for_each(w, &wsres_list, link)
		if (w->res == r) {
			struct pomelo_view *v;
			wl_list_for_each(v, &S->views, link) if (v->decorated && v->ftl) send_window(w, v);
		}
}

static const struct pomelo_workspace_manager_v1_interface ws_impl = {
	.destroy = req_destroy, .switch_to = req_goto, .step = req_step, .move_window = req_move, .set_sticky = req_sticky,
	.add = req_add, .remove = req_remove, .overview = req_overview, .sync = req_sync,
};

static void res_destroy(struct wl_resource *r)
{
	struct wsres *w = wl_resource_get_user_data(r);
	wl_list_remove(&w->link);
	free(w);
}

static void ws_bind(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	(void)data;
	struct wl_resource *res = wl_resource_create(c, &pomelo_workspace_manager_v1_interface, 1, id);
	if (!res) { wl_client_post_no_memory(c); return; }
	struct wsres *w = calloc(1, sizeof *w);
	w->res = res;
	wl_list_insert(&wsres_list, &w->link);
	wl_resource_set_implementation(res, &ws_impl, w, res_destroy);
	pomelo_workspace_manager_v1_send_state(res, (uint32_t)S->ws_count, (uint32_t)S->ws_cur);
}

/* ------------------------------------------------------------------ */

void pomelo_ws_init(struct pomelo_server *server)
{
	S = server;
	server->ws_count = 4;
	server->ws_cur = 0;
	wl_list_init(&wsres_list);
	ws_global = wl_global_create(server->wl_display, &pomelo_workspace_manager_v1_interface, 1, NULL, ws_bind);
	pomelo_privileged(ws_global);
	const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	char dir[PATH_MAX], file[PATH_MAX + 16];
	if (xdg && *xdg) snprintf(dir, sizeof dir, "%s/pomelo", xdg);
	else if (home && *home) snprintf(dir, sizeof dir, "%s/.config/pomelo", home);
	else dir[0] = 0;
	if (dir[0]) {
		snprintf(file, sizeof file, "%s/settings.conf", dir);
		conf_watch(dir, file);
	}
	conf_parse();
	pomelo_ws_set_count_internal(cfg.count);
	if (getenv("POMELO_WS_TEST")) {
		simsw.timer = wl_event_loop_add_timer(server->wl_event_loop, sim_tick, NULL);
		wl_event_loop_add_signal(server->wl_event_loop, SIGUSR1, sim_signal, NULL);
		wl_event_loop_add_signal(server->wl_event_loop, SIGUSR2, sim_signal, NULL);
	}
}

void pomelo_ws_finish(void)
{
	if (!S) return;
	menu_close();
	if (OV.open) ov_close(NULL, -1);
	if (ws_global) wl_global_remove(ws_global);
	if (inotify_src) wl_event_source_remove(inotify_src);
	inotify_src = NULL;
	if (tr.timer) wl_event_source_remove(tr.timer);
	tr.timer = NULL;
	if (OV.timer) wl_event_source_remove(OV.timer);
	OV.timer = NULL;
	if (inotify_fd >= 0) close(inotify_fd);
	inotify_fd = -1;
}
