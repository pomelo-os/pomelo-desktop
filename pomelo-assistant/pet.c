/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pet.c — 小柚：在桌面上走動的 3D 小幫手（由 pomelo-assistant.c 直接 #include）
 *
 * 機器人是一個 _NET_WM_WINDOW_TYPE_DOCK 的無邊框視窗（視窗管理員會讓它保持在最上面、
 * 不給焦點、全螢幕時自動讓開），用 Shape 擴充裁成機器人的形狀，形狀以外的地方點下去
 * 會直接穿透到底下的視窗。對話泡泡是另一個 override-redirect 視窗。
 *
 * 沒有合成器（compositor）時，機器人移動、改形狀，底下的視窗就得重畫露出來的地方；重畫得慢會留下殘影、
 * 有底色的會閃一下。所以每一格先把畫面與形狀都算好，再一次換上去（移動＋形狀＋畫面，XGrabServer 包起來，
 * 底下的視窗只收到一次重畫），形狀沒變（眨眼、天線發光）就不重設形狀，自己被蓋住時直接貼回存好的畫面。
 *
 * 平常會在工作區裡隨意走動；點它、按 Super+Shift+Space、或從「搜尋」問問題時才會
 * 停下來面向使用者，回答完、一陣子沒理它之後又繼續走。
 * 螢幕鎖定或使用者三分鐘沒動作時沒人在看：停下來、不眨眼，每秒只醒來一次（0.40 起；以前一直全速在畫，
 * 一整天下來吃掉單核心兩成的 CPU）。
 * 用說的：泡泡輸入框右邊的麥克風、或 Super+Shift+V（listen.c）；聽的時候天線跟著聲音亮、頭歪一邊。
 */
#include "robot.h"
#include "sound.h"
#include <stddef.h>
#include <time.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>
#include <X11/extensions/sync.h>
#include <sys/select.h>
#include <pomelo-wl.h>

enum { S_IDLE, S_WALK, S_ATTEND, S_DRAG, S_SIT, S_SLEEP };

static Window pw, bw;                 /* 機器人、泡泡 */
static int PW, PH;                    /* 機器人視窗大小 */
static int px, py;                    /* 視窗位置 */
static double gx0, gy0;               /* 腳底在視窗裡的位置 */
static cairo_surface_t *rimg, *wimg;  /* 機器人影像、整個視窗的影像 */
static Pixmap pbuf;                   /* 視窗目前的畫面（Expose 時直接貼回去） */
static cairo_surface_t *pbuf_s;
static Visual *pet_vis;               /* 有合成器時是 32 位元 ARGB，否則是預設 visual */
static int pet_depth, pet_alpha;
static GC pet_gc;
static unsigned char *last_bits;      /* 目前的形狀：沒變就不重設（重設會讓底下的視窗重畫） */
static int rimg_w, rimg_h;
static XIM pxim;
static XIC pxic;
static Atom a_pet, a_ask, a_utf8, a_workarea, a_locked;
static int locked, rest_now;          /* 螢幕鎖定中；沒人在看（鎖定或使用者閒置） */
static XSyncCounter idle_counter;
static Rect area;                     /* 可走動的區域 */
static int pet_scale = 130, pet_wander = 1;
/* 原生 Wayland（layer-shell；轉移階段 3 第 8 步）：小柚與泡泡是 top 層的 layer 視窗，X 連線（有的話）只做 IPC——
 * _POMELO_ASSISTANT 單一實例與轉交（pw 是一個沒 map 的 InputOnly 視窗）、_POMELO_LOCKED、IDLETIME；設定改了由 PMW_CONF 通知 */
static int pet_native;
static PmWl *wpet, *wbub;
static int wl_out;                    /* 小柚在哪個螢幕（pmwl_outputs 的編號） */
static int bbx, bby;                  /* 泡泡的位置（全域座標） */
static int bits_changed;              /* 這一格的形狀跟上一格不同（原生：重設可點的範圍） */
static void wl_pet_show(int moved, int redraw);
static void wl_bubble_place(void);
static void pet_conf_changed(void);

static int state;
static long state_until;              /* 這個狀態至少維持到何時 */
static double fx, fy;                 /* 腳底的螢幕座標 */
static double tx, ty;                 /* 走路的目標 */
static double yaw, yaw_target;
static double walk_phase, walk_amt;
static RobotPose pose, drawn_pose;
static double drawn_scale;
static long next_blink, blink_at, look_until, happy_until, last_frame;
static double look_yaw, look_pitch;
static int pressed, dragging, press_x, press_y, drag_ox, drag_oy;
static long press_at;

/* 泡泡 */
static int bubble_open, bw_w, bw_h, bubble_from, bubble_scroll, tail_up, bubble_focused;
static int bubble_argb;   /* 泡泡是 32 位元透明視窗（有合成器時）：外面畫透明，Shape 只管點擊 */
static int content_h, view_h;
static char binput[1024];
static long attend_last, last_raise;
static int reveal_msg = -1;
static double mic_cx, mic_cy;         /* 泡泡裡麥克風按鈕的中心（泡泡視窗的座標） */
static size_t reveal_n;
static long reveal_at;

#define BUBBLE_W 360
#define BUBBLE_PAD 14
#define INPUT_H 36
#define TAIL 10

static int xerror(Display *d, XErrorEvent *e) { (void)d; (void)e; return 0; }
static double frand(double lo, double hi) { return lo + (hi - lo) * rand() / (RAND_MAX + 1.0); }
static double clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }
static double approach(double v, double target, double step) { return v < target ? MIN(v + step, target) : MAX(v - step, target); }

static void read_workarea(void)
{
	Atom type;
	int fmt;
	unsigned long n, after;
	unsigned char *data = NULL;
	area = mons[0];
	if (pet_native) { area = mons[wl_out]; return; }   /* 原生：整個螢幕（面板保留的空間 Wayland 這邊拿不到） */
	if (XGetWindowProperty(dpy, pm_root, a_workarea, 0, 4, False, XA_CARDINAL, &type, &fmt, &n, &after, &data) == Success && data) {
		if (n >= 4 && fmt == 32) {
			long *v = (long *)data;
			area = (Rect){ (int)v[0], (int)v[1], (int)v[2], (int)v[3] };
		}
		XFree(data);
	}
	if (area.w < PW * 2 || area.h < PH * 2) area = mons[0];
}

static void load_pet_conf(void)
{
	pet_scale = pm_conf_int("assistant.size", 130);
	pet_scale = pet_scale < 80 ? 80 : pet_scale > 220 ? 220 : pet_scale;
	pet_wander = pm_conf_int("assistant.wander", 1);
}

/* 配色與眼睛顏色（設定頁改了會立刻反映，每個畫面都重新讀） */
static void apply_look(RobotPose *p)
{
	int look = pm_conf_int("assistant.look", 0);   /* 0 跟系統外觀、1 淺色、2 深色 */
	int style = pm_conf_int("assistant.style", 0);
	robot_skin(style < ROBOT_SKINS ? style : 0, look == 2 || (look == 0 && pm_dark), &p->skin);
	/* 6＝小柚：對話累積到 20 次長成小女孩、50 次長成成年（長大那一刻慢慢變 2.5 秒）；7、8、9 固定在某一階段 */
	p->mascot = 0;
	p->mascot_from = 0;
	p->mascot_grow = 1;
	if (style >= ROBOT_SKINS) {
		int target = style == 6 ? ROBOT_STAGE(pm_conf_int("assistant.chats", 0)) : style - 6;
		p->mascot = target;
		p->mascot_from = target;
		if (style == 6) {
			static long grow_start;
			static int growing_to;
			int shown = pm_conf_int("assistant.stage_shown", 1);
			if (shown < 1 || shown > 3) shown = 1;
			if (target > shown) {
				if (!robot_stage_changes(shown, target)) { pm_conf_set_int("assistant.stage_shown", target); }
				else {
					long now = pm_now_ms();
					if (growing_to != target) { growing_to = target; grow_start = now; }
					p->mascot_from = shown;
					p->mascot_grow = (now - grow_start) / 2500.0;
					if (p->mascot_grow >= 1) { p->mascot_grow = 1; pm_conf_set_int("assistant.stage_shown", target); }
				}
			} else if (target < shown) pm_conf_set_int("assistant.stage_shown", target);   /* 對話次數被歸零 */
		}
	}
	robot_mascot = p->mascot;
	p->accent = pm_conf_int("assistant.eye_follow", 1) ? pm_conf_color("appearance.accent", 0)
	                                                    : pm_conf_color("assistant.eye_color", 0x0a84ff);
}

/* 在螢幕上越高（越遠）畫得越小 */
static double scale_at(double y)
{
	double t = area.h > 0 ? clampd((y - area.y) / area.h, 0, 1) : 1;
	return pet_scale * (0.80 + 0.20 * t);
}

static void place_window(void)
{
	px = (int)lround(fx - gx0);
	py = (int)lround(fy - gy0);
	if (pet_native) { if (wpet) pmwl_layer_margin(wpet, py - mons[wl_out].y, 0, 0, px - mons[wl_out].x); return; }
	XMoveWindow(dpy, pw, px, py);
}

/* 算好這一格：影像畫進 pbuf；形狀跟上一格不同的話回傳新的遮罩（由 pet_show 套用並釋放） */
static Pixmap pet_render(void)
{
	double sc = scale_at(fy);
	int w = ROBOT_W(sc), h = ROBOT_H(sc);
	if (!rimg || rimg_w != w || rimg_h != h) {
		if (rimg) cairo_surface_destroy(rimg);
		rimg = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
		rimg_w = w; rimg_h = h;
	}
	robot_render(rimg, sc, &pose);
	double gx, gy;
	robot_ground(sc, &gx, &gy);
	cairo_t *cr = cairo_create(wimg);
	cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	cairo_set_source_surface(cr, rimg, gx0 - gx, gy0 - gy);
	cairo_paint(cr);
	cairo_destroy(cr);
	cairo_surface_flush(wimg);

	/* 形狀：蓋到一半以上的像素才算在視窗裡。門檻太低的話，輪廓線只蓋到一點點的像素會變成
	 * 斷斷續續的小點，走路時每一格都不同，在白底的視窗上看起來一直閃 */
	int bpl = (PW + 7) / 8;
	Pixmap bm = None;
	/* 有合成器時形狀只管點擊穿透，走路中不必每一格都重算、重送（合成器每次換形狀都要重做一次，是走路卡的主因之一）；
	 * 停下來時（姿勢、大小變了）才更新 */
	int skip_shape = pet_alpha && last_bits && state == S_WALK && fabs(drawn_scale - sc) < 0.5 && pose.posture == drawn_pose.posture;
	unsigned char *bits = skip_shape ? NULL : calloc((size_t)bpl * PH, 1);
	if (bits) {
		uint32_t *pix = (uint32_t *)cairo_image_surface_get_data(wimg);
		int stride = cairo_image_surface_get_stride(wimg) / 4;
		for (int y = 0; y < PH; y++)
			for (int x = 0; x < PW; x++)
				if ((pix[y * stride + x] >> 24) >= 128) bits[y * bpl + x / 8] |= (unsigned char)(1 << (x & 7));
	}
	if (!bits) {}
	else if (!last_bits || memcmp(bits, last_bits, (size_t)bpl * PH)) {
		if (!pet_native) bm = XCreateBitmapFromData(dpy, pw, (char *)bits, PW, PH);
		bits_changed = 1;
		free(last_bits);
		last_bits = bits;
	} else free(bits);
	if (pet_native) { drawn_pose = pose; drawn_scale = sc; return None; }   /* 畫面在 wimg，wl_pet_show 貼上去 */

	if (!pbuf) {
		pbuf = XCreatePixmap(dpy, pw, PW, PH, pet_depth);
		pbuf_s = cairo_xlib_surface_create(dpy, pbuf, pet_vis, PW, PH);
	}
	cairo_t *c2 = cairo_create(pbuf_s);
	if (pet_alpha) {   /* 有合成器：外圍透明，邊緣保留原本的半透明 */
		cairo_set_operator(c2, CAIRO_OPERATOR_SOURCE);
		cairo_set_source_rgba(c2, 0, 0, 0, 0);
	} else {
		pm_rgb(c2, pose.skin.outline);   /* 半透明邊緣疊在輪廓色上，看起來就是輪廓線 */
	}
	cairo_paint(c2);
	cairo_set_operator(c2, CAIRO_OPERATOR_OVER);
	cairo_set_source_surface(c2, wimg, 0, 0);
	cairo_paint(c2);
	cairo_destroy(c2);
	cairo_surface_flush(pbuf_s);
	drawn_pose = pose;
	drawn_scale = sc;
	return bm;
}

/* 一次換上去：移動、換形狀、貼畫面。包在 XGrabServer 裡，中間不會輪到其他程式重畫，
 * 底下的視窗只會收到一次「露出來了」，也看不到搬了一半、形狀還沒換的樣子 */
static void pet_show(int moved, int redraw, Pixmap bm)
{
	if (!moved && !redraw) return;
	if (pet_native) { wl_pet_show(moved, redraw); return; }
	XGrabServer(dpy);
	if (moved) XMoveWindow(dpy, pw, px, py);
	/* 有合成器時外觀靠透明度，Shape 只管點擊穿透：實機（GPU）的 XWayland 會把外觀形狀外面
	 * 畫成不透明的黑色，小柚周圍就是一個黑框 */
	if (bm) XShapeCombineMask(dpy, pw, pet_alpha ? ShapeInput : ShapeBounding, 0, 0, bm, ShapeSet);
	if (redraw && pbuf) XCopyArea(dpy, pbuf, pw, pet_gc, 0, 0, PW, PH, 0, 0);
	XUngrabServer(dpy);
	XFlush(dpy);
	if (bm) XFreePixmap(dpy, bm);
}

static void pet_draw(void) { Pixmap bm = pet_render(); pet_show(0, 1, bm); }

/* ------------------------------------------------------------------ */
/* 泡泡                                                                */
/* ------------------------------------------------------------------ */

typedef struct { const char *s; int n; } LineSpan;
static LineSpan wl[400];
static int nwl;

/* 把文字折成不超過 maxw 的行（中文逐字、英文儘量在空白處斷） */
static void wrap_text(cairo_t *cr, const char *s, double maxw)
{
	nwl = 0;
	while (*s && nwl < (int)LEN(wl)) {
		const char *end = strchr(s, '\n');
		int len = end ? (int)(end - s) : (int)strlen(s);
		int start = 0;
		while (start < len && nwl < (int)LEN(wl)) {
			int i = start, last_fit = start, last_space = -1;
			char tmp[1024];
			while (i < len) {
				int cl = ((unsigned char)s[i] & 0x80) == 0 ? 1 : ((unsigned char)s[i] & 0xe0) == 0xc0 ? 2 : ((unsigned char)s[i] & 0xf0) == 0xe0 ? 3 : 4;
				int ni = MIN(i + cl, len);
				int tl = MIN(ni - start, (int)sizeof tmp - 1);
				memcpy(tmp, s + start, (size_t)tl);
				tmp[tl] = 0;
				if (pm_textw(cr, tmp) > maxw && ni - start > 1) break;
				if (s[i] == ' ') last_space = i;
				last_fit = ni;
				i = ni;
			}
			int cut = last_fit;
			if (cut < len && last_space > start && (unsigned char)s[cut] < 0x80 && cut - last_space < 14) cut = last_space + 1;
			if (cut <= start) cut = start + 1;
			wl[nwl++] = (LineSpan){ s + start, cut - start };
			start = cut;
			while (start < len && s[start] == ' ') start++;
		}
		if (start >= len && len == 0) wl[nwl++] = (LineSpan){ s, 0 };
		if (!end) break;
		s = end + 1;
	}
}

static int utf8_prefix(const char *s, size_t nchars)
{
	size_t i = 0, k = 0;
	while (s[i] && k < nchars) {
		unsigned char c = (unsigned char)s[i];
		i += c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
		k++;
	}
	return (int)MIN(i, strlen(s));
}

/* 泡泡裡列出來可以點的檔案（快速通道「找到好幾個」時）：視窗座標 */
static struct { int y0, y1, n; } picks[8];
static int npicks;

/* 畫（或只量）泡泡內容，回傳內容高度 */
static int bubble_content(cairo_t *cr, int draw, double y0)
{
	double x = BUBBLE_PAD, w = bw_w - 2 * BUBBLE_PAD, y = y0;
	const double lh = 20;
	if (draw) npicks = 0;
	pthread_mutex_lock(&lock);
	for (int i = bubble_from; i < nmsgs; i++) {
		Msg *m = &msgs[i];
		if (m->role == R_TOOLCALL || (m->role == R_TOOL && m->quiet)) continue;
		if (m->role == R_USER) {
			pm_font(cr, 13, 0);
			wrap_text(cr, m->text, w * 0.8);
			double tw = 0;
			for (int k = 0; k < nwl; k++) { char t[1024]; snprintf(t, sizeof t, "%.*s", wl[k].n, wl[k].s); tw = MAX(tw, pm_textw(cr, t)); }
			double bh = nwl * lh + 8, bwid = tw + 20;
			if (draw) {
				pm_rgb(cr, T->sel);
				pm_rrect(cr, x + w - bwid, y, bwid, bh, 12, 12);
				cairo_fill(cr);
				pm_rgb(cr, 0xffffff);
				for (int k = 0; k < nwl; k++) { char t[1024]; snprintf(t, sizeof t, "%.*s", wl[k].n, wl[k].s); pm_text(cr, x + w - bwid + 10, y + 4 + lh * k + lh / 2, t); }
			}
			y += bh + 8;
		} else if (m->role == R_ASSISTANT) {
			char shown[4096];
			if (i == reveal_msg) snprintf(shown, sizeof shown, "%.*s", (int)MIN(reveal_n, sizeof shown - 1), m->text);
			else snprintf(shown, sizeof shown, "%s", m->text);
			pm_font(cr, 13.5, 0);
			wrap_text(cr, shown, w);
			if (draw) {
				int list = i == qlist_msg && qlist_n > 0, cur = 0;   /* cur：這一行屬於第幾個檔案（0 = 不是） */
				for (int k = 0; k < nwl; k++) {
					char t[1024];
					snprintf(t, sizeof t, "%.*s", wl[k].n, wl[k].s);
					if (list && (k == 0 || wl[k].s[-1] == '\n')) {   /* 新的一行（不是自動換行接下來的） */
						int n = 0;
						cur = sscanf(t, "%d. ", &n) == 1 && n >= 1 && n <= qlist_n ? n : 0;
					}
					if (cur && npicks < (int)LEN(picks)) {
						if (npicks && picks[npicks - 1].n == cur) picks[npicks - 1].y1 = (int)(y + lh * (k + 1));
						else { picks[npicks].y0 = (int)(y + lh * k); picks[npicks].y1 = (int)(y + lh * (k + 1)); picks[npicks++].n = cur; }
					}
					pm_rgb(cr, cur ? T->sel : T->menu_text);
					pm_text(cr, x, y + lh * k + lh / 2, t);
				}
			}
			y += MAX(nwl, 1) * lh + 8;
		} else {   /* 工具結果、提示：一行小字 */
			char t[600];
			snprintf(t, sizeof t, "%s %s", m->role == R_TOOL ? "✓" : !strncmp(m->text, "☁", 3) ? "" : "⚠", m->text);
			t[strcspn(t, "\n")] = 0;
			pm_font(cr, 11.5, 0);
			char e[600];
			pm_ellipsize(cr, t, w, e, sizeof e);
			if (draw) { pm_rgb(cr, T->dim); pm_text(cr, x, y + 8, e); }
			y += 18;
		}
	}
	int thinking = busy && (nmsgs == 0 || msgs[nmsgs - 1].role != R_ASSISTANT);
	char live[3000];
	snprintf(live, sizeof live, "%s", live_text);   /* 線上大腦串流：邊收邊顯示 */
	pthread_mutex_unlock(&lock);
	if (thinking && live[0]) {
		pm_font(cr, 13.5, 0);
		wrap_text(cr, live, w);
		if (draw)
			for (int k = 0; k < nwl; k++) {
				char t[1024];
				snprintf(t, sizeof t, "%.*s", wl[k].n, wl[k].s);
				pm_rgb(cr, T->menu_text);
				pm_text(cr, x, y + lh * k + lh / 2, t);
			}
		y += MAX(nwl, 1) * lh + 8;
	} else if (thinking) {
		static const char *odots[] = { N_("☁ 線上思考中（Esc 取消）"), N_("☁ 線上思考中．（Esc 取消）"), N_("☁ 線上思考中．．（Esc 取消）"), N_("☁ 線上思考中．．．（Esc 取消）") };
		pm_font(cr, 13.5, 0);
		char lab[700];
		if (ask_online) snprintf(lab, sizeof lab, "%s", _(odots[(pm_now_ms() / 400) % 4]));
		else {   /* 本機：現在在做什麼＋已等幾秒＋（Esc 取消）；等確認視窗時不用取消 */
			think_label(lab, sizeof lab);
			if (ask_stage != ST_CONFIRM) { size_t l = strlen(lab); snprintf(lab + l, sizeof lab - l, "%s", _("（Esc 取消）")); }
		}
		wrap_text(cr, lab, w);
		if (draw)
			for (int k = 0; k < nwl; k++) {
				char t[1024];
				snprintf(t, sizeof t, "%.*s", wl[k].n, wl[k].s);
				pm_rgb(cr, T->dim);
				pm_text(cr, x, y + lh * k + lh / 2, t);
			}
		y += MAX(nwl, 1) * lh + 8;
	}
	return (int)(y - y0);
}

static void bubble_place(void)
{
	bw_w = MIN(BUBBLE_W, sw - 20);
	cairo_surface_t *tmp = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *mc = cairo_create(tmp);
	content_h = bubble_content(mc, 0, 0);
	cairo_destroy(mc);
	cairo_surface_destroy(tmp);
	view_h = MIN(content_h, 300);
	int body = BUBBLE_PAD + (view_h ? view_h + 6 : 0) + INPUT_H + BUBBLE_PAD;
	bw_h = body + TAIL;
	bubble_scroll = MAX(0, content_h - view_h);   /* 永遠捲到最下面 */
	int bx = px + PW / 2 - bw_w / 2;
	bx = MAX(area.x + 4, MIN(bx, area.x + area.w - bw_w - 4));
	int by = py + (int)(PH * 0.12) - bw_h;
	tail_up = 0;
	if (by < area.y + 4) { tail_up = 1; by = py + (int)(PH * 0.96); }
	if (pet_native) { bbx = bx; bby = by; wl_bubble_place(); return; }
	XMoveResizeWindow(dpy, bw, bx, by, bw_w, bw_h);
}

/* 泡泡的外形（圓角本體加尾巴），填滿 */
static void bubble_path(cairo_t *cr, double top, double bodyh, int tailx)
{
	pm_rrect(cr, 0, top, bw_w, bodyh, 14, 14);
	cairo_fill(cr);
	if (tail_up) { cairo_move_to(cr, tailx - 9, top + 1); cairo_line_to(cr, tailx, 0); cairo_line_to(cr, tailx + 9, top + 1); }
	else { cairo_move_to(cr, tailx - 9, bodyh - 1); cairo_line_to(cr, tailx, bw_h); cairo_line_to(cr, tailx + 9, bodyh - 1); }
	cairo_fill(cr);
}

static void bubble_draw(void)
{
	if (!bubble_open) return;
	int bx = bbx, by = bby;
	if (!pet_native) {
		Window r;
		unsigned bwid, d;
		int w, h;
		XGetGeometry(dpy, bw, &r, &bx, &by, (unsigned *)&w, (unsigned *)&h, &bwid, &d);
	}
	int tailx = px + PW / 2 - bx;
	tailx = MAX(24, MIN(tailx, bw_w - 24));
	double top = tail_up ? TAIL : 0, bodyh = bw_h - TAIL;

	/* 形狀：圓角矩形加尾巴 */
	cairo_surface_t *mask = cairo_image_surface_create(CAIRO_FORMAT_A1, bw_w, bw_h);
	cairo_t *mc = cairo_create(mask);
	bubble_path(mc, top, bodyh, tailx);
	cairo_destroy(mc);
	cairo_surface_flush(mask);
	if (shape_ok && !pet_native) {
		int bpl = (bw_w + 7) / 8, mstride = cairo_image_surface_get_stride(mask);
		unsigned char *bits = calloc((size_t)bpl * bw_h, 1), *md = cairo_image_surface_get_data(mask);
		for (int y = 0; y < bw_h; y++)
			for (int x = 0; x < bw_w; x++) {
				uint32_t word = ((uint32_t *)(md + y * mstride))[x / 32];
				int on = (word >> (x & 31)) & 1;   /* cairo A1 是小端序的 32 位元字 */
				if (on) bits[y * bpl + x / 8] |= (unsigned char)(1 << (x & 7));
			}
		Pixmap bm = XCreateBitmapFromData(dpy, bw, (char *)bits, bw_w, bw_h);
		/* 透明視窗只設點擊的形狀：實機（GPU）的 XWayland 會把外觀形狀外面塗黑，泡泡四周就有黑影 */
		XShapeCombineMask(dpy, bw, bubble_argb ? ShapeInput : ShapeBounding, 0, 0, bm, ShapeSet);
		XFreePixmap(dpy, bm);
		free(bits);
	}
	cairo_surface_destroy(mask);

	Paint p;
	cairo_t *cr;
	if (pet_native) { if (!wbub) return; cr = pmwl_begin(wbub, NULL, NULL); if (!cr) return; }
	else cr = pm_paint_begin(&p, bw, bw_w, bw_h);
	if (bubble_argb) {
		cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
		cairo_paint(cr);
		cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
		pm_rgb(cr, T->menu);
		bubble_path(cr, top, bodyh, tailx);
	} else {
		pm_rgb(cr, T->menu);
		cairo_paint(cr);
	}
	/* 邊線 */
	pm_rrect(cr, 0.5, top + 0.5, bw_w - 1, bodyh - 1, 14, 14);
	pm_rgba(cr, 0x000000, pm_dark ? 0.5 : 0.15);
	cairo_set_line_width(cr, 1);
	cairo_stroke(cr);
	if (tail_up) { cairo_move_to(cr, tailx - 9, top + 1); cairo_line_to(cr, tailx, 0.5); cairo_line_to(cr, tailx + 9, top + 1); }
	else { cairo_move_to(cr, tailx - 9, bodyh - 1); cairo_line_to(cr, tailx, bw_h - 0.5); cairo_line_to(cr, tailx + 9, bodyh - 1); }
	cairo_stroke(cr);
	/* 把尾巴跟本體接起來（蓋掉邊線） */
	pm_rgb(cr, T->menu);
	if (tail_up) cairo_rectangle(cr, tailx - 8, top, 16, 2); else cairo_rectangle(cr, tailx - 8, bodyh - 2, 16, 2);
	cairo_fill(cr);

	/* 內容（可捲動） */
	double y = top + BUBBLE_PAD;
	if (view_h) {
		cairo_save(cr);
		cairo_rectangle(cr, 0, y, bw_w, view_h);
		cairo_clip(cr);
		bubble_content(cr, 1, y - bubble_scroll);
		cairo_restore(cr);
		if (content_h > view_h) {   /* 捲軸 */
			double bh = MAX(20.0, (double)view_h * view_h / content_h), bpos = y + (view_h - bh) * bubble_scroll / (content_h - view_h);
			pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.25);
			pm_rrect(cr, bw_w - 7, bpos, 3, bh, 1.5, 1.5);
			cairo_fill(cr);
		}
		y += view_h + 6;
	}
	/* 輸入框（右邊是麥克風） */
	double ix = BUBBLE_PAD, iw = bw_w - 2 * BUBBLE_PAD;
	int lst = lsn_lang() ? lsn_state() : -1;
	if (lst >= 0) iw -= 34;
	pm_rrect(cr, ix, y, iw, INPUT_H, 10, 10);
	pm_rgb(cr, pm_dark ? 0x1c1c1e : 0xf2f2f5);
	cairo_fill_preserve(cr);
	if (bubble_focused) { pm_rgb(cr, T->sel); cairo_set_line_width(cr, 1.5); } else { pm_rgba(cr, 0x000000, pm_dark ? 0.4 : 0.12); cairo_set_line_width(cr, 1); }
	cairo_stroke(cr);
	pm_font(cr, 13.5, 0);
	cairo_save(cr);
	cairo_rectangle(cr, ix + 4, y, iw - 8, INPUT_H);
	cairo_clip(cr);
	double tw = pm_textw(cr, binput), shift = MAX(0, tw - (iw - 24));
	if (lst == LSN_REC || lst == LSN_WORK) {
		/* 聽的時候：跟著音量跳的小長條 */
		double lv = lsn_level(), t = pm_now_ms() / 1000.0;
		pm_rgb(cr, T->sel);
		for (int k = 0; k < 5 && lst == LSN_REC; k++) {
			double h = 4 + (INPUT_H - 16) * lv * (0.55 + 0.45 * sin(t * 9 + k * 1.3));
			pm_rrect(cr, ix + 12 + k * 6, y + (INPUT_H - h) / 2, 3, h, 1.5, 1.5);
			cairo_fill(cr);
		}
		pm_rgb(cr, T->dim);
		pm_text(cr, ix + (lst == LSN_REC ? 50 : 12), y + INPUT_H / 2.0, lst == LSN_REC ? _("在聽…說完會自動送出") : _("聽懂中…"));
	} else if (!binput[0]) { pm_rgb(cr, T->dim); pm_text(cr, ix + 12, y + INPUT_H / 2.0, busy ? _("等一下，我在想…") : _("跟小柚說話…")); }
	pm_rgb(cr, T->menu_text);
	pm_text(cr, ix + 12 - shift, y + INPUT_H / 2.0, binput);
	if (bubble_focused && (pm_now_ms() / 500) % 2 == 0) {
		pm_rgb(cr, T->sel);
		cairo_rectangle(cr, ix + 13 + tw - shift, y + 9, 1.5, INPUT_H - 18);
		cairo_fill(cr);
	}
	cairo_restore(cr);
	if (lst >= 0) {   /* 麥克風按鈕：在聽的時候是紅色 */
		mic_cx = ix + iw + 4 + 15;
		mic_cy = y + INPUT_H / 2.0;
		double r = 15;
		cairo_new_path(cr);
		cairo_arc(cr, mic_cx, mic_cy, r, 0, 2 * M_PI);
		if (lst == LSN_REC) {
			pm_rgb(cr, 0xff3b30);
			cairo_fill(cr);
			cairo_arc(cr, mic_cx, mic_cy, r + 2 + 3 * lsn_level(), 0, 2 * M_PI);
			pm_rgba(cr, 0xff3b30, 0.35);
			cairo_set_line_width(cr, 2);
			cairo_stroke(cr);
		} else {
			pm_rgba(cr, lst == LSN_WORK ? T->sel : pm_dark ? 0xffffff : 0x000000, lst == LSN_WORK ? 0.9 : 0.08);
			cairo_fill(cr);
		}
		/* 麥克風的樣子 */
		unsigned fg = lst == LSN_REC || lst == LSN_WORK ? 0xffffff : T->menu_text;
		pm_rgb(cr, fg);
		pm_rrect(cr, mic_cx - 3.5, mic_cy - 9, 7, 11, 3.5, 3.5);
		cairo_fill(cr);
		cairo_set_line_width(cr, 1.6);
		cairo_new_path(cr);
		cairo_arc(cr, mic_cx, mic_cy - 2, 6.5, 0.15 * M_PI, 0.85 * M_PI);
		cairo_move_to(cr, mic_cx, mic_cy + 4.5);
		cairo_line_to(cr, mic_cx, mic_cy + 8);
		cairo_move_to(cr, mic_cx - 3.5, mic_cy + 8);
		cairo_line_to(cr, mic_cx + 3.5, mic_cy + 8);
		cairo_stroke(cr);
	}
	if (pet_native) {
		pmwl_end(wbub, cr);
		pmwl_ime(wbub, bubble_focused, (int)(ix + 13 + tw - shift), (int)y, INPUT_H);   /* 輸入法的選字列跟著游標 */
		return;
	}
	pm_paint_end(&p, cr, 0, 0);

	if (pxic) {   /* 輸入法的候選字視窗跟著游標 */
		XPoint spot = { (short)(ix + 13 + tw - shift), (short)(y + INPUT_H - 6) };
		XVaNestedList attr = XVaCreateNestedList(0, XNSpotLocation, &spot, NULL);
		XSetICValues(pxic, XNPreeditAttributes, attr, NULL);
		XFree(attr);
	}
}

/* 連上輸入法（XIM）。session 啟動時小幫手可能比 pomelo-input 先起來，
 * 那時連不上；所以每次打開對話框時沒有輸入法就再試一次 */
static void bubble_im_open(void)
{
	/* 只登記一次；輸入法還沒起來、或之後重新啟動，pm_xim_attach 都會自動連上 */
	static int attached;
	if (attached || pet_native) return;   /* 原生：text-input（pmwl_ime） */
	attached = 1;
	pm_xim_attach(dpy, &pxim, &pxic, bw);
}

/* 輸入框要鍵盤：跟視窗管理器正式要焦點（_NET_ACTIVE_WINDOW）。pomelo-compositor（wlroots）底下
 * 程式自己 XSetInputFocus 會被視窗管理器改回目前的視窗，打的字跑到別的程式去（第一個字進來、後面
 * 都不見）；正式要的話，之後點別的視窗焦點也會自然移過去。舊的 pomelo-wm 不管 Dock 類型的視窗，
 * 所以 XSetInputFocus 也照樣設。 */
static void bubble_take_keyboard(void)
{
	if (pet_native) { bubble_focused = 1; return; }   /* compositor：on_demand 的 layer 視窗出現、被點時給鍵盤 */
	XEvent ev = { 0 };
	ev.xclient.type = ClientMessage;
	ev.xclient.window = bw;
	ev.xclient.message_type = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
	ev.xclient.format = 32;
	ev.xclient.data.l[0] = 1;   /* 來源：一般程式 */
	ev.xclient.data.l[1] = CurrentTime;
	XSendEvent(dpy, pm_root, False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
	XSetInputFocus(dpy, bw, RevertToPointerRoot, CurrentTime);
	if (pxic) XSetICFocus(pxic);
	bubble_focused = 1;
}

static void bubble_release_keyboard(void)
{
	if (pet_native) { bubble_focused = 0; return; }
	if (pxic) XUnsetICFocus(pxic);
	bubble_focused = 0;
}

static void bubble_show(void)
{
	if (!bubble_open) {
		bubble_open = 1;
		bubble_from = nmsgs;
		binput[0] = 0;
	}
	bubble_im_open();
	bubble_place();
	if (!pet_native) XMapRaised(dpy, bw);
	bubble_take_keyboard();
	attend_last = pm_now_ms();
	bubble_draw();
}

static void bubble_hide(void)
{
	if (!bubble_open) return;
	bubble_open = 0;
	snd_stop();
	lsn_cancel();
	bubble_release_keyboard();
	if (pet_native) { if (wbub) { pmwl_destroy(wbub); wbub = NULL; } return; }
	XUnmapWindow(dpy, bw);
	XSetInputFocus(dpy, PointerRoot, RevertToPointerRoot, CurrentTime);
}

/* ------------------------------------------------------------------ */
/* 行為                                                                */
/* ------------------------------------------------------------------ */

static void prewarm(void)
{
	char *hb = NULL;
	if (http("GET", "/health", NULL, &hb) < 0) {
		char self[PATH_MAX];
		char *a[] = { (char *)self_exe(self, sizeof self), "--serve", NULL };
		spawn_detached(a);
	}
	free(hb);
	touch_last();
}

/* ---- 走路時避開會一直重畫的視窗 ----
 * 沒有合成器時，小柚走過一個視窗，那個視窗每一格都要重畫露出來的地方；有請 X 保留畫面（backing store）的
 * 視窗（Pomelo 自己的程式）由伺服器補回來，沒問題，其他程式（例如瀏覽器）就會閃、留下殘影。
 * 所以挑目的地時，路線不經過那些視窗；人已經站在那種視窗上面時，就走到外面去。 */
#define MAXAVOID 64
static Rect avoid[MAXAVOID];
static int navoid, escaping;          /* escaping：正從那種視窗上跑開（走快一點，早點離開） */
static long avoid_at;

/* 這個最上層的視窗（或視窗管理員外框裡的程式視窗）有沒有請 X 保留畫面；
 * 是外框的話，*top 是程式視窗上面那一條（標題列，外框自己畫的，還是會重畫）的高度 */
static int keeps_contents(Window w, const XWindowAttributes *a, int *top)
{
	*top = 0;
	if (a->backing_store != NotUseful) return 1;
	Window r, p, *kids = NULL;
	unsigned n = 0;
	int ok = 0;
	if (XQueryTree(dpy, w, &r, &p, &kids, &n))
		for (unsigned i = 0; i < n; i++) {   /* 外框裡最大的那個就是程式的視窗 */
			XWindowAttributes k;
			if (XGetWindowAttributes(dpy, kids[i], &k) && k.class == InputOutput && k.map_state == IsViewable &&
			    k.width * 2 >= a->width && k.height * 2 >= a->height) { ok = k.backing_store != NotUseful; *top = k.y; break; }
		}
	if (kids) XFree(kids);
	return ok;
}

static void scan_avoid(void)
{
	navoid = 0;
	avoid_at = pm_now_ms();
	if (pet_native) return;   /* compositor 底下底下的視窗不用重畫，沒有閃爍的問題 */
	Window r, p, *kids = NULL;
	unsigned n = 0;
	if (!XQueryTree(dpy, pm_root, &r, &p, &kids, &n)) return;
	for (unsigned i = 0; i < n && navoid < MAXAVOID; i++) {
		if (kids[i] == pw || kids[i] == bw) continue;
		XWindowAttributes a;
		if (!XGetWindowAttributes(dpy, kids[i], &a) || a.map_state != IsViewable || a.class != InputOutput || a.override_redirect) continue;
		int top;
		if (keeps_contents(kids[i], &a, &top)) {
			if (top > 0) avoid[navoid++] = (Rect){ a.x, a.y, a.width, top };   /* 只避開標題列 */
			continue;
		}
		avoid[navoid++] = (Rect){ a.x, a.y, a.width + 2 * a.border_width, a.height + 2 * a.border_width };
	}
	if (kids) XFree(kids);
}

/* 腳在 (x, y) 時機器人身體佔的範圍（比視窗小一點：視窗四周是空的） */
static int body_hits(double x, double y)
{
	double l = x - PW * 0.32, r = x + PW * 0.32, t = y - PH * 0.75, b = y + PH * 0.05;
	for (int i = 0; i < navoid; i++)
		if (r > avoid[i].x && l < avoid[i].x + avoid[i].w && b > avoid[i].y && t < avoid[i].y + avoid[i].h) return 1;
	return 0;
}

static int path_hits(double x0, double y0, double x1, double y1)
{
	double len = hypot(x1 - x0, y1 - y0);
	int steps = MAX(1, (int)(len / 15));
	for (int i = 0; i <= steps; i++)
		if (body_hits(x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps)) return 1;
	return 0;
}

static void pick_target(void)
{
	double m = PW * 0.6;
	scan_avoid();
	if (navoid && body_hits(fx, fy)) {
		/* 已經站在那種視窗上：走到最近的空地（經過的路越短，底下的視窗要重畫的越少）；沒有空地就待著 */
		double best = 1e18, bx = fx, by = fy;
		for (int tries = 0; tries < 400; tries++) {
			double x = frand(area.x + m, area.x + area.w - m), y = frand(area.y + PH * 0.9, area.y + area.h - PH * 0.12);
			double d = (x - fx) * (x - fx) + (y - fy) * (y - fy);
			if (d < best && !body_hits(x, y)) { best = d; bx = x; by = y; }
		}
		tx = bx; ty = by;
		escaping = 1;
		return;
	}
	escaping = 0;
	for (int tries = 0; tries < 40; tries++) {
		tx = frand(area.x + m, area.x + area.w - m);
		ty = frand(area.y + PH * 0.9, area.y + area.h - PH * 0.12);
		if (fabs(tx - fx) + fabs(ty - fy) < 120) tx = fx + (fx < area.x + area.w / 2 ? 1 : -1) * frand(160, 400);
		tx = clampd(tx, area.x + m, area.x + area.w - m);
		if (pose.mascot && robot_has_walk(pose.mascot)) {
			/* 走路圖是側面的：路線以左右為主，上下只緩緩偏一點（不然側身的人在畫面上垂直滑動，像整個平移）；至少走 250 像素 */
			if (fabs(tx - fx) < 250) tx = clampd(fx + (fx < area.x + area.w / 2 ? 1 : -1) * frand(250, 600), area.x + m, area.x + area.w - m);
			double dy = clampd(ty - fy, -0.2 * fabs(tx - fx), 0.2 * fabs(tx - fx));
			ty = clampd(fy + dy, area.y + PH * 0.9, area.y + area.h - PH * 0.12);
		}
		if (!navoid || (!body_hits(tx, ty) && !path_hits(fx, fy, tx, ty))) return;
	}
	tx = fx; ty = fy;   /* 沒有地方可以走：待在原地 */
}

/* 使用者多久沒動作（XWayland 底下 pomelo-compositor 會把原生程式的輸入也算進去）；每秒問一次就好 */
static long user_idle_ms(long now)
{
	static long checked, cached;
	if (now - checked < 1000) return cached;
	checked = now;
	XSyncValue v;
	if (!dpy || !idle_counter || !XSyncQueryCounter(dpy, idle_counter, &v)) return cached = 0;
	return cached = (long)XSyncValueLow32(v) + ((long)XSyncValueHigh32(v) << 32);
}

static void read_locked(void)
{
	Atom type; int fmt; unsigned long n = 0, extra;
	unsigned char *p = NULL;
	if (!dpy) { locked = 0; return; }
	locked = XGetWindowProperty(dpy, pm_root, a_locked, 0, 1, False, AnyPropertyType, &type, &fmt, &n, &extra, &p) == Success && n;
	if (p) XFree(p);
}

static long manual_rest_until;   /* 使用者叫牠躺下：在這之前一直當作「沒人在看」，不會自己醒來 */

static void set_state(int s, long ms)
{
	state = s;
	state_until = pm_now_ms() + ms;
	if (s == S_WALK) pick_target();
	if (s == S_ATTEND || s == S_DRAG) manual_rest_until = 0;   /* 喊牠、抓牠：叫醒 */
}

/* 現在這個造型有沒有這個姿勢（1 坐、2 睡）；pet_pose 工具回答「我還不會」用 */
static int pet_can(int posture) { return pose.mascot && robot_has_posture(pose.mascot, posture == 1 ? POSTURE_SIT : POSTURE_SLEEP); }

/* 喊牠：停下來、面向使用者、打開泡泡 */
static void call_pet(void)
{
	if (!bubble_open) snd_play(SND_CALL);
	set_state(S_ATTEND, 0);
	attend_last = pm_now_ms();
	if (ready() && !online_chosen()) prewarm();
	bubble_show();
}

static void pet_ask(const char *q);

/* 用說的：打開泡泡（不出聲，免得錄到叫聲）開始聽；正在聽就當作說完了 */
static void pet_listen(void)
{
	if (!bubble_open) {
		set_state(S_ATTEND, 0);
		if (ready() && !online_chosen()) prewarm();
		bubble_show();
	}
	attend_last = pm_now_ms();
	int st = lsn_state();
	if (st == LSN_REC) { lsn_stop(); return; }
	if (st != LSN_IDLE || busy) return;
	char err[256];
	if (start_listening(err, sizeof err) && err[0]) { add_msg(R_NOTE, err, NULL, NULL, NULL); snd_play(SND_ERROR); }
	bubble_place();
	bubble_draw();
}

/* 聽好了：送出（或放進輸入框讓使用者改）；失敗就說原因 */
static void pet_heard(void)
{
	char text[2048], err[256] = "";
	int st = lsn_poll(text, sizeof text, err, sizeof err);
	attend_last = pm_now_ms();
	if (st == LSN_DONE) {
		char q[2048];
		voice_text(text, q, sizeof q);
		if (pm_conf_int("assistant.listen_send", 1)) pet_ask(q);
		else snprintf(binput, sizeof binput, "%s", q);
	} else if (st == LSN_FAIL) {
		add_msg(R_NOTE, err, NULL, NULL, NULL);
		snd_play(SND_ERROR);
	}
}

static void pet_ask(const char *q)
{
	call_pet();
	snd_stop();   /* 新的問題：還在念上一個回答就停下來 */
	/* 模型還沒下載：快速指令照樣能用，其他的請使用者先下載 */
	if (!brain_ready() && !quick_would(q)) { add_msg(R_NOTE, _("我還沒準備好：請先到設定下載模型。"), NULL, NULL, NULL); snd_play(SND_ERROR); bubble_place(); bubble_draw(); return; }
	ask(q);
	bubble_place();
	bubble_draw();
}

static void pet_step(long now)
{
	double dt = last_frame ? MIN((now - last_frame) / 1000.0, 0.2) : 0.05;
	last_frame = now;
	double t = now / 1000.0;

	/* 剛想完、或泡泡裡多了訊息（包括「模型沒有成功啟動」這類錯誤）：重新計時，
	 * 不然想了 30 秒以上，一想完就因為「沒人理」收起泡泡，使用者連結果都看不到 */
	static int prev_busy, prev_nmsgs;
	if (busy != prev_busy || nmsgs != prev_nmsgs) { attend_last = now; prev_busy = busy; prev_nmsgs = nmsgs; }

	/* 狀態切換（沒人在看就不走） */
	/* 使用者用說的叫牠做動作（「坐下」「躺下」「站起來」「走走」） */
	if (pet_cmd) {
		int c = pet_cmd;
		pet_cmd = 0;
		if (c == 1 && pet_can(1)) { manual_rest_until = 0; set_state(S_SIT, 10 * 60000); }
		else if (c == 2 && pet_can(2)) { manual_rest_until = now + 30 * 60000; set_state(S_IDLE, 0); }   /* 下面的規則會先坐下再躺下（有逐格圖時） */
		else if (c == 3) { manual_rest_until = 0; set_state(S_IDLE, 4000); }
		else if (c == 4) { manual_rest_until = 0; set_state(S_WALK, 0); }
	}
	rest_now = locked || user_idle_ms(now) > 180000 || now < manual_rest_until;
	if (state == S_IDLE && now >= state_until && pet_wander && !bubble_open && !rest_now) set_state(S_WALK, 0);
	if (state == S_WALK && (!pet_wander || rest_now)) set_state(S_IDLE, 1000);
	/* 坐著休息：時間到就站起來；沒人在看（鎖定或閒置三分鐘）而且有睡姿的圖就躺下睡，有人動了才醒 */
	if (state == S_SIT && now >= state_until) set_state(S_IDLE, 0);
	if (rest_now && pose.mascot && robot_has_posture(pose.mascot, POSTURE_SLEEP)) {
		if (robot_has_sleepseq(pose.mascot)) {   /* 有逐格的躺下圖：先坐下，坐好了再慢慢躺下 */
			static long sit_since;
			if (state == S_IDLE) { set_state(S_SIT, 3600000); sit_since = now; }
			else if (state == S_SIT && now - sit_since > 2000 && pose.posture == POSTURE_SIT) set_state(S_SLEEP, 0);
		} else if (state == S_IDLE || state == S_SIT) set_state(S_SLEEP, 0);
	}
	if (state == S_SLEEP && !rest_now) { if (robot_has_sleepseq(pose.mascot)) set_state(S_SIT, 2600); else set_state(S_IDLE, 1500); }   /* 醒來：先坐起來，再站起來 */
	if (state == S_ATTEND && bubble_open && !busy && reveal_msg >= 0 && now - attend_last > 30000) {   /* 沒人理牠就走了 */
		bubble_hide();
		happy_until = now + 1500;
		set_state(S_IDLE, 1800);
	}
	if (state == S_ATTEND && !bubble_open) { happy_until = now + 1500; set_state(S_IDLE, 1800); }

	/* 走路中途有視窗開到路上（例如打開瀏覽器）：停下來，等一下重新挑路 */
	if (state == S_WALK && now - avoid_at > 1000) {
		int was_inside = body_hits(fx, fy);
		scan_avoid();
		if (!was_inside && path_hits(fx, fy, tx, ty)) set_state(S_IDLE, (long)frand(1500, 4000));
	}

	/* 走路 */
	double speed = 0;
	if (state == S_WALK) {
		double dx = tx - fx, dy = ty - fy, dist = sqrt(dx * dx + dy * dy);
		double sc = scale_at(fy) / pet_scale;
		speed = 75 * sc * (escaping ? 2.2 : 1) * (pose.mascot && robot_has_walk(pose.mascot) ? 1.8 : 1);   /* 逐格走路圖的步幅比較大，走快一點才不會像在滑 */
		if (escaping && !body_hits(fx, fy)) escaping = 0;   /* 離開了：恢復平常的速度 */
		if (dist < 3) {   /* 走一段休息一下；人物圖有坐姿的話一半的機會坐下休息 */
			int stage = pose.mascot;
			if (stage && robot_has_posture(stage, POSTURE_SIT) && frand(0, 1) < 0.5) set_state(S_SIT, (long)frand(8000, 25000));
			else set_state(S_IDLE, (long)frand(6000, 20000));
		}   /* 走一段休息一下（走路時每秒要畫 20 格） */
		else {
			yaw_target = atan2(dx, dy);
			double step = MIN(speed * dt, dist);
			fx += dx / dist * step; fy += dy / dist * step;
			if (pose.mascot && robot_has_walk(pose.mascot)) walk_phase += step / (0.95 * scale_at(fy)) * 2 * M_PI;   /* 腳步跟地面對上：走多遠換多少格（一輪≈0.95 倍身高） */
		}
	}
	/* 轉身：走最短的方向 */
	if (state == S_ATTEND || state == S_DRAG) yaw_target = 0;
	{
		double d = yaw_target - yaw;
		while (d > M_PI) d -= 2 * M_PI;
		while (d < -M_PI) d += 2 * M_PI;
		yaw += clampd(d, -7 * dt, 7 * dt);
	}
	walk_amt = approach(walk_amt, state == S_WALK ? 1 : 0, dt * 5);
	if (!(pose.mascot && robot_has_walk(pose.mascot)) && (state == S_WALK || walk_amt > 0)) walk_phase += dt * (speed > 0 ? speed : 60) * 0.11;
	if (state == S_DRAG) walk_phase += dt * 6;

	/* 眨眼 */
	if (now >= next_blink && !rest_now) { blink_at = now; next_blink = now + (long)frand(2500, 6000); }
	double blink = 1;
	if (now - blink_at < 160) { double u = (now - blink_at) / 160.0; blink = fabs(u - 0.5) * 2; }

	/* 站在會一直重畫的視窗（見 scan_avoid）上面：身體不起伏、頭不轉（外形不變，底下的視窗就不用重畫），
	 * 只動眼睛（在臉裡面，不改外形）、眨眼、天線發光 */
	static int quiet;
	if (state == S_IDLE && now - avoid_at > 2000) scan_avoid();
	quiet = state == S_IDLE && navoid && body_hits(fx, fy);

	/* 看哪裡：拖曳或對話時看使用者；閒著時偶爾看看四周或看滑鼠 */
	double hy = 0, hp = 0, edx = 0, edy = 0;
	if (state == S_ATTEND) { hp = 0.12; edy = 0.25; }
	else if (state == S_IDLE) {
		Window r, c;
		int rx, ry, wx, wy;
		unsigned m;
		if (now >= look_until) {
			if (frand(0, 1) < 0.02) { look_yaw = frand(-0.5, 0.5); look_pitch = frand(-0.15, 0.2); look_until = now + (long)frand(800, 2000); }
			else { look_yaw = 0; look_pitch = 0; }
		}
		if (!pet_native && XQueryPointer(dpy, pm_root, &r, &c, &rx, &ry, &wx, &wy, &m)) {
			double ddx = rx - (px + gx0), ddy = ry - (py + gy0 - PH * 0.55);
			double dd = sqrt(ddx * ddx + ddy * ddy);
			if (dd < 420 && fabs(yaw) < 1.2) {   /* 背對時不理 */
				hy = clampd(ddx / 420, -1, 1) * 0.55;
				hp = clampd(-ddy / 420, -1, 1) * 0.3;
				edx = clampd(ddx / 300, -1, 1);
				edy = clampd(-ddy / 300, -1, 1);
			} else { hy = look_yaw; hp = look_pitch; }
		} else { hy = look_yaw; hp = look_pitch; }   /* 原生：拿不到全域的滑鼠位置，只看看四周 */
	} else if (state == S_WALK) { hp = -0.03; }
	if (quiet) hy = hp = 0;

	pose.yaw = yaw;
	pose.walk = walk_phase;
	pose.walk_amt = walk_amt;
	pose.bob = state == S_DRAG ? 0 : 0.012 * fabs(sin(walk_phase)) * walk_amt + (quiet ? 0 : 0.004 * sin(t * 2.2) * (1 - walk_amt));
	pose.lean = 0.08 * walk_amt;
	pose.head_yaw = approach(pose.head_yaw, hy, dt * 3);
	pose.head_pitch = approach(pose.head_pitch, hp, dt * 2);
	pose.eye_dx = approach(pose.eye_dx, edx, dt * 6);
	pose.eye_dy = approach(pose.eye_dy, edy, dt * 6);
	pose.eye_open = blink;
	pose.carried = approach(pose.carried, state == S_DRAG ? 1 : 0, dt * 6);
	{   /* 人物圖的朝向：走路時朝往左或往右的那一側，其他時候面向前（上下走不翻面） */
		static double face = 1, last_dir = 1;
		if (state == S_WALK) { double sx_ = sin(yaw); if (sx_ > 0.25) last_dir = -1; else if (sx_ < -0.25) last_dir = 1; }
		double want_face = state == S_WALK || state == S_SIT || state == S_SLEEP ? last_dir : 1;   /* 坐下時維持剛才走的方向 */
		face = (pose.mascot && robot_has_walk(pose.mascot) && (state == S_WALK || state == S_SIT || state == S_SLEEP)) ? want_face : approach(face, want_face, dt * 5);   /* 逐格走路圖：一開始走就朝對的方向 */
		pose.facing = face;
	}
	{   /* 姿勢：站、坐、躺著睡，換的時候淡入淡出 0.4 秒 */
		static int posture;
		static double mix = 1;
		int want = state == S_SIT ? POSTURE_SIT : state == S_SLEEP ? POSTURE_SLEEP : POSTURE_STAND;
		if (want != posture) { pose.posture_from = posture; posture = want; mix = 0; }
		double dur = pose.mascot && robot_has_sitseq(pose.mascot) && (posture == POSTURE_SIT || pose.posture_from == POSTURE_SIT) ? 1.6 : (pose.mascot && robot_has_sleepseq(pose.mascot) && (posture == POSTURE_SLEEP || pose.posture_from == POSTURE_SLEEP)) ? 2.4 : 0.2;   /* 逐格坐下／站起來要慢一點才看得清楚；單張圖的姿勢切換很快就好（疊影太久像殘影） */
		mix = MIN(1, mix + dt / dur);
		pose.posture = posture;
		pose.posture_mix = mix;
	}
	pose.arm_l = pose.arm_r = 0;
	apply_look(&pose);

	/* 表情 */
	int thinking = busy && reveal_msg < nmsgs - 1;
	int speaking = snd_speaking();
	if (speaking) attend_last = now;   /* 念完之前不要走掉 */
	int talking = speaking || (bubble_open && reveal_msg >= 0 && reveal_msg < nmsgs && reveal_n < strlen(msgs[reveal_msg].text));
	int listening = lsn_state() == LSN_REC;
	if (listening) {   /* 歪著頭聽，天線跟著聲音亮 */
		pose.expr = 0;
		pose.glow = approach(pose.glow, 0.3 + 0.7 * lsn_level(), dt * 8);
		pose.head_roll = approach(pose.head_roll, -0.16, dt);
		pose.mouth = approach(pose.mouth, 0, dt * 8);
		attend_last = now;
	} else if (thinking) {
		pose.expr = 2;
		pose.glow = 0.55 + 0.45 * sin(t * 7);
		pose.head_roll = approach(pose.head_roll, 0.14, dt);
		pose.mouth = 0;
	} else if (talking) {
		pose.expr = 0;
		pose.glow = 0.5;
		pose.head_roll = approach(pose.head_roll, 0, dt * 2);
		pose.mouth = 0.25 + 0.6 * fabs(sin(t * 15));
	} else {
		pose.expr = now < happy_until ? 1 : 0;
		pose.glow = approach(pose.glow, state == S_ATTEND ? 0.35 : 0, dt * 2);
		pose.head_roll = approach(pose.head_roll, 0, dt * 2);
		pose.mouth = approach(pose.mouth, 0, dt * 8);
	}
	if (state == S_DRAG) { pose.expr = 0; pose.eye_open = 1; pose.eye_dy = 0.6; }

	/* 回答一個字一個字出現 */
	if (bubble_open) {
		char *say = NULL;
		pthread_mutex_lock(&lock);
		for (int i = MAX(bubble_from, reveal_msg + 1); i < nmsgs; i++)
			if (msgs[i].role == R_ASSISTANT) {
				reveal_msg = i; reveal_n = 0; reveal_at = now; happy_until = 0;
				say = strdup(msgs[i].text);
				break;
			}
		if (reveal_msg >= 0 && reveal_msg < nmsgs) {
			size_t full = strlen(msgs[reveal_msg].text);
			size_t want = (size_t)utf8_prefix(msgs[reveal_msg].text, (size_t)((now - reveal_at) / 28));
			if (reveal_n < full) {
				reveal_n = MIN(want, full);
				if (reveal_n >= full) happy_until = now + 2500;
				attend_last = now;
			}
		}
		pthread_mutex_unlock(&lock);
		if (say) {   /* 開了朗讀就念出來，不然響一聲「想好了」 */
			if (pm_conf_int("assistant.speak", 0) && snd_tts_engine()) snd_say(say, 0);
			else snd_play(SND_REPLY);
			free(say);
		}
	}
}

/* 需要多久畫一次 */
static int frame_interval(void)
{
	if (state == S_WALK || state == S_DRAG || walk_amt > 0.01 || busy || snd_speaking() || lsn_state() != LSN_IDLE) return 50;
	if (bubble_open) return 60;
	if (rest_now && state == S_IDLE) return 1000;   /* 沒人在看 */
	long now = pm_now_ms();
	if (now - blink_at < 200 || now < happy_until || pose.carried > 0.01) return 50;
	return 120;
}

static int pose_changed(void)
{
	if (fabs(drawn_scale - scale_at(fy)) > 0.2) return 1;
	const double *a = (const double *)&pose, *b = (const double *)&drawn_pose;
	for (size_t i = 0; i < offsetof(RobotPose, expr) / sizeof(double); i++)
		if (fabs(a[i] - b[i]) > 0.008) return 1;
	return pose.expr != drawn_pose.expr || pose.accent != drawn_pose.accent || memcmp(&pose.skin, &drawn_pose.skin, sizeof pose.skin);
}

/* ------------------------------------------------------------------ */
/* 事件                                                                */
/* ------------------------------------------------------------------ */

static void menu_call(const Arg *a) { (void)a; call_pet(); }
static void menu_wander(const Arg *a) { (void)a; pet_wander = !pet_wander; pm_conf_set_int("assistant.wander", pet_wander); if (!pet_wander && state == S_WALK) set_state(S_IDLE, 1000); }
static void menu_settings(const Arg *a) { (void)a; pm_spawn("pomelo-assistant --settings"); }
static void menu_english(const Arg *a) { (void)a; pm_spawn("pomelo-assistant --english"); }
static void menu_quit(const Arg *a) { (void)a; snd_stop(); snd_play(SND_BYE); exit(0); }

static void pet_menu(int x, int y)
{
	MenuItem m[] = {
		{ N_("跟小柚說話"), menu_call, { 0 } },
		{ N_("背單字…"), menu_english, { 0 } },
		{ pet_wander ? N_("停下來") : N_("繼續走動"), menu_wander, { 0 } },
		{ NULL, NULL, { 0 } },
		{ N_("小幫手設定…"), menu_settings, { 0 } },
		{ N_("回去休息"), menu_quit, { 0 } },
	};
	if (pet_native) { pmwl_menu(wpet, m, (int)LEN(m), x - px, y - py); return; }
	pm_popup(m, (int)LEN(m), x, y);
}

static void bubble_key_sym(KeySym ks, const char *buf, int len, unsigned state)
{
	attend_last = pm_now_ms();
	if (ks == XK_Escape) { if (lsn_state() != LSN_IDLE) lsn_cancel(); else if (busy && ask_stage != ST_CONFIRM) cancel_req = 1; else bubble_hide(); return; }
	if (ks == XK_Return || ks == XK_KP_Enter) {
		if (binput[0] && !busy) { pet_ask(binput); binput[0] = 0; }
		return;
	}
	size_t n = strlen(binput);
	if (ks == XK_BackSpace) {
		while (n && ((unsigned char)binput[n - 1] & 0xc0) == 0x80) binput[--n] = 0;
		if (n) binput[--n] = 0;
	} else if (state & ControlMask) {
		if (ks == XK_u || ks == XK_a) binput[0] = 0;
	} else if (len > 0 && (unsigned char)buf[0] >= 32 && buf[0] != 127 && n + (size_t)len < sizeof binput - 1) {
		memcpy(binput + n, buf, (size_t)len);
		binput[n + len] = 0;
	}
}

static void bubble_key(XKeyEvent *e)
{
	char buf[64];
	KeySym ks = NoSymbol;
	Status st = 0;
	int len = pxic ? Xutf8LookupString(pxic, e, buf, sizeof buf - 1, &ks, &st) : XLookupString(e, buf, sizeof buf - 1, &ks, NULL);
	if (len < 0 || st == XBufferOverflow) len = 0;
	buf[len] = 0;
	bubble_key_sym(ks, buf, len, e->state);
}

static void pet_event(XEvent *ev)
{
	switch (ev->type) {
	case Expose:
		if (ev->xexpose.count) break;
		if (ev->xexpose.window == pw) {
			if (pbuf) XCopyArea(dpy, pbuf, pw, pet_gc, 0, 0, PW, PH, 0, 0);   /* 存好的畫面直接貼回去 */
		} else if (ev->xexpose.window == bw) bubble_draw();
		break;
	case ButtonPress:
		if (ev->xbutton.window == pw) {
			if (ev->xbutton.button == Button1) {
				pressed = 1; dragging = 0;
				press_x = ev->xbutton.x_root; press_y = ev->xbutton.y_root; press_at = ev->xbutton.time;
				drag_ox = ev->xbutton.x_root - px; drag_oy = ev->xbutton.y_root - py;
			} else if (ev->xbutton.button == Button3) {
				pet_menu(ev->xbutton.x_root, ev->xbutton.y_root);
			}
		} else if (ev->xbutton.window == bw) {
			attend_last = pm_now_ms();
			if (ev->xbutton.button == Button4 || ev->xbutton.button == Button5) {
				bubble_scroll += ev->xbutton.button == Button4 ? -40 : 40;
				bubble_scroll = MAX(0, MIN(bubble_scroll, MAX(0, content_h - view_h)));
				bubble_draw();
			} else if (ev->xbutton.button == Button1) {
				int top = (tail_up ? TAIL : 0) + BUBBLE_PAD;
				if (lsn_lang() && hypot(ev->xbutton.x - mic_cx, ev->xbutton.y - mic_cy) <= 17) { pet_listen(); break; }
				for (int k = 0; k < npicks; k++)   /* 點了清單裡的檔案：等於說「第 N 個」 */
					if (ev->xbutton.y >= picks[k].y0 && ev->xbutton.y < picks[k].y1 && ev->xbutton.y >= top && ev->xbutton.y < top + view_h) {
						char q[32];
						snprintf(q, sizeof q, "第 %d 個", picks[k].n);   /* 不翻譯：快速通道認的是這個說法 */
						if (!busy) pet_ask(q);
						break;
					}
				bubble_take_keyboard();
				bubble_draw();
			}
		}
		break;
	case MotionNotify:
		if (pressed && ev->xmotion.window == pw) {
			if (!dragging && (abs(ev->xmotion.x_root - press_x) > 6 || abs(ev->xmotion.y_root - press_y) > 6)) {
				dragging = 1;
				set_state(S_DRAG, 0);
				bubble_hide();
				snd_play(SND_PICK);
			}
			if (dragging) {
				px = ev->xmotion.x_root - drag_ox; py = ev->xmotion.y_root - drag_oy;
				fx = px + gx0; fy = py + gy0;
				XMoveWindow(dpy, pw, px, py);
			}
		}
		break;
	case ButtonRelease:
		if (ev->xbutton.window == pw && ev->xbutton.button == Button1 && pressed) {
			pressed = 0;
			if (dragging) {
				dragging = 0;
				fy = clampd(fy, area.y + PH * 0.5, area.y + area.h + PH * 0.1);
				place_window();
				snd_play(SND_DROP);
				happy_until = pm_now_ms() + 1200;
				set_state(S_IDLE, 2500);
			} else if (state == S_ATTEND && bubble_open) {
				bubble_hide();   /* 再點一下：好，你去忙 */
			} else call_pet();
		}
		break;
	case KeyPress:
		if (ev->xkey.window == bw) { bubble_key(&ev->xkey); bubble_place(); bubble_draw(); }
		break;
	case FocusIn: if (ev->xfocus.window == bw) { bubble_focused = 1; if (pxic) XSetICFocus(pxic); bubble_draw(); } break;
	case FocusOut: if (ev->xfocus.window == bw) { bubble_focused = 0; bubble_draw(); } break;
	case ClientMessage:
		if (ev->xclient.message_type == a_pet) {
			if (ev->xclient.data.l[0] == 2) {
				Atom type;
				int fmt;
				unsigned long n, after;
				unsigned char *data = NULL;
				if (XGetWindowProperty(dpy, pw, a_ask, 0, 4096, True, a_utf8, &type, &fmt, &n, &after, &data) == Success && data) {
					if (n) pet_ask((const char *)data);
					XFree(data);
				}
			} else if (ev->xclient.data.l[0] == 3) pet_listen();
			else call_pet();
		}
		break;
	case PropertyNotify:
		if (ev->xproperty.window == pm_root && ev->xproperty.atom == a_workarea) read_workarea();
		else if (ev->xproperty.window == pm_root && ev->xproperty.atom == a_locked) read_locked();
		else if (pm_conf_changed(dpy, ev)) pet_conf_changed();
		break;
	case MappingNotify: XRefreshKeyboardMapping(&ev->xmapping); break;
	}
}

static void pet_conf_changed(void)
{
	pm_set_theme(pm_conf_int("appearance.dark", 0), pm_conf_color("appearance.accent", 0));
	if (!pm_conf_int("assistant.pet", 1)) exit(0);
	int old = pet_scale;
	load_pet_conf();
	if (old != pet_scale) {   /* 換大小：重建視窗尺寸 */
		PW = ROBOT_W(pet_scale); PH = ROBOT_H(pet_scale);
		robot_ground(pet_scale, &gx0, &gy0);
		cairo_surface_destroy(wimg);
		wimg = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, PW, PH);
		if (pbuf) {   /* 畫布也要跟著換尺寸，pet_render 會重建 */
			cairo_surface_destroy(pbuf_s);
			XFreePixmap(dpy, pbuf);
			pbuf = None;
		}
		free(last_bits);
		last_bits = NULL;
		if (pet_native) { if (wpet) pmwl_layer_resize(wpet, PW, PH); } else XResizeWindow(dpy, pw, PW, PH);
		place_window();
		drawn_scale = 0;
	}
	bubble_draw();
}

/* ---- 原生 Wayland：視窗、事件 ---- */

static void wl_pet_show(int moved, int redraw)
{
	if (!wpet || (!moved && !redraw)) return;
	Rect *o = &mons[wl_out];
	if (moved && !redraw) { pmwl_layer_margin(wpet, py - o->y, 0, 0, px - o->x); return; }
	if (moved) pmwl_layer_margin_defer(wpet, py - o->y, 0, 0, px - o->x);   /* 位置跟畫面同一格換上去 */
	if (bits_changed && last_bits) { pmwl_input_mask(wpet, last_bits, PW, PH); bits_changed = 0; }   /* 形狀以外點下去穿透 */
	cairo_t *cr = pmwl_begin(wpet, NULL, NULL);
	if (!cr) return;
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	cairo_set_source_surface(cr, wimg, 0, 0);
	cairo_paint(cr);
	pmwl_end(wpet, cr);
}

static void wl_bubble_place(void)
{
	Rect *o = &mons[wl_out];
	if (!wbub) {   /* on_demand 鍵盤：一出現 compositor 就給鍵盤，點別的視窗焦點會移走（跟 X 版 _NET_ACTIVE_WINDOW 一樣） */
		wbub = pmwl_layer("pomelo-assistant", 2, wl_out, PMWL_ANCHOR_TOP | PMWL_ANCHOR_LEFT, bw_w, bw_h, bby - o->y, 0, 0, bbx - o->x, -1, 2);
		return;
	}
	pmwl_layer_margin_defer(wbub, bby - o->y, 0, 0, bbx - o->x);
	pmwl_layer_resize(wbub, bw_w, bw_h);
}

static void pet_event_wl(PmwEvent *ev)
{
	long now = pm_now_ms();
	if (wpet && ev->win == wpet) {
		int rx = px + ev->x, ry = py + ev->y;   /* 全域座標（跟 X 的 x_root 一樣） */
		switch (ev->type) {
		case PMW_EXPOSE: case PMW_SIZE: wl_pet_show(0, 1); break;
		case PMW_DOWN:
			if (ev->button == 1) {
				pressed = 1; dragging = 0;
				press_x = rx; press_y = ry; press_at = ev->time;
				drag_ox = rx - px; drag_oy = ry - py;
			} else if (ev->button == 3) pet_menu(rx, ry);
			break;
		case PMW_MOTION:
			if (!pressed) break;
			if (!dragging && (abs(rx - press_x) > 6 || abs(ry - press_y) > 6)) {
				dragging = 1;
				set_state(S_DRAG, 0);
				bubble_hide();
				snd_play(SND_PICK);
			}
			if (dragging) { px = rx - drag_ox; py = ry - drag_oy; fx = px + gx0; fy = py + gy0; wl_pet_show(1, 0); }
			break;
		case PMW_UP:
			if (ev->button != 1 || !pressed) break;
			pressed = 0;
			if (dragging) {
				dragging = 0;
				fy = clampd(fy, area.y + PH * 0.5, area.y + area.h + PH * 0.1);
				place_window();
				snd_play(SND_DROP);
				happy_until = now + 1200;
				set_state(S_IDLE, 2500);
			} else if (state == S_ATTEND && bubble_open) bubble_hide();   /* 再點一下：好，你去忙 */
			else call_pet();
			break;
		}
		return;
	}
	if (wbub && ev->win == wbub) {
		switch (ev->type) {
		case PMW_EXPOSE: case PMW_SIZE: bubble_draw(); break;
		case PMW_SCROLL:
			attend_last = now;
			bubble_scroll += ev->button == 4 ? -40 : 40;
			bubble_scroll = MAX(0, MIN(bubble_scroll, MAX(0, content_h - view_h)));
			bubble_draw();
			break;
		case PMW_DOWN:
			if (ev->button != 1) break;
			attend_last = now;
			{
				int top = (tail_up ? TAIL : 0) + BUBBLE_PAD, picked = 0;
				if (lsn_lang() && hypot(ev->x - mic_cx, ev->y - mic_cy) <= 17) { pet_listen(); break; }
				for (int k = 0; k < npicks && !picked; k++)   /* 點了清單裡的檔案：等於說「第 N 個」 */
					if (ev->y >= picks[k].y0 && ev->y < picks[k].y1 && ev->y >= top && ev->y < top + view_h) {
						char q[32];
						snprintf(q, sizeof q, "第 %d 個", picks[k].n);
						if (!busy) pet_ask(q);
						picked = 1;
					}
			}
			bubble_focused = 1;
			bubble_draw();
			break;
		case PMW_KEY: bubble_key_sym(ev->key, ev->text, ev->textlen, ev->state); bubble_place(); bubble_draw(); break;
		case PMW_FOCUS_IN: bubble_focused = 1; bubble_draw(); break;
		case PMW_FOCUS_OUT: bubble_focused = 0; bubble_draw(); break;
		}
		return;
	}
	if (ev->type == PMW_CONF) pet_conf_changed();
	else if (ev->type == PMW_OUTPUTS) {   /* 螢幕插拔 */
		nmons = pmwl_outputs(mons, (int)LEN(mons));
		if (nmons <= 0) { nmons = 1; mons[0] = (Rect){ 0, 0, 1280, 800 }; }
		if (wl_out >= nmons) wl_out = 0;
		read_workarea();
		fx = clampd(fx, area.x + PW * 0.5, area.x + area.w - PW * 0.5);
		fy = clampd(fy, area.y + PH * 0.5, area.y + area.h + PH * 0.1);
		place_window();
	}
}

static int pet_main(const char *question, int call)
{
	pet_running = 1;
	setlocale(LC_ALL, "");   /* 沒設的話 Xlib 無法解碼輸入法送來的中文 */
	srand((unsigned)time(NULL) ^ (unsigned)getpid());
	pet_native = pmwl_has_layer();   /* Wayland 工作階段：layer 視窗；X 連線只做 IPC */
	dpy = XOpenDisplay(NULL);
	if (!dpy && !pet_native) { fputs(_("pomelo-assistant: 無法開啟 X display\n"), stderr); return 2; }
	if (dpy) XSetErrorHandler(xerror);
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), 13, pm_conf_int("appearance.dark", 0),
	        pm_conf_get("appearance.icon_theme", "Yaru"));
	pm_set_theme(pm_dark, pm_conf_color("appearance.accent", 0));
	if (pet_native) {
		nmons = pmwl_outputs(mons, (int)LEN(mons));
		if (nmons <= 0) { nmons = 1; mons[0] = (Rect){ 0, 0, 1280, 800 }; }
		wl_out = 0;
		pmon = 0;
	} else pm_update_monitors();
	if (dpy) {
		if (!pet_native) pm_conf_watch(dpy);   /* 原生：設定改了由 PMW_CONF 通知 */
		XSelectInput(dpy, pm_root, PropertyChangeMask);
		a_pet = XInternAtom(dpy, "_POMELO_ASSISTANT", False);
		a_ask = XInternAtom(dpy, "_POMELO_ASSISTANT_ASK", False);
		a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
		a_workarea = XInternAtom(dpy, "_NET_WORKAREA", False);
		a_locked = XInternAtom(dpy, "_POMELO_LOCKED", False);
		read_locked();
		{   /* 使用者閒置時間：XSync 的 IDLETIME 計數器 */
			int ev, er, n = 0;
			XSyncSystemCounter *c = XSyncInitialize(dpy, &ev, &er) ? XSyncListSystemCounters(dpy, &n) : NULL;
			for (int i = 0; i < n; i++) if (!strcmp(c[i].name, "IDLETIME")) idle_counter = c[i].counter;
			if (c) XSyncFreeSystemCounterList(c);
		}
	}
	load_pet_conf();

	PW = ROBOT_W(pet_scale); PH = ROBOT_H(pet_scale);
	robot_ground(pet_scale, &gx0, &gy0);
	read_workarea();
	wimg = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, PW, PH);

	robot_shadow = 0;   /* 見 robot.h（原本誤放在改變大小的分支裡，平常啟動時沒關到） */

	/* 機器人視窗。有合成器（pomelo-compositor，或 Xorg 下的 picom）時用 32 位元 ARGB 視窗，
	 * 形狀以外畫成透明：XWayland 不理會 Shape 擴充，原本整張填輪廓色、靠 Shape 裁掉外圍的
	 * 作法在 pomelo-compositor 下會露出一整個深色方框。沒有合成器時透明度沒人處理，照舊。 */
	fx = area.x + area.w + PW * 0.3;   /* 從右邊走進來 */
	fy = area.y + area.h - PH * 0.25;
	px = (int)(fx - gx0); py = (int)(fy - gy0);
	if (pet_native) {
		pet_alpha = 1;
		bubble_argb = 1;
		wpet = pmwl_layer("pomelo-assistant", 2, wl_out, PMWL_ANCHOR_TOP | PMWL_ANCHOR_LEFT, PW, PH, py - mons[wl_out].y, 0, 0, px - mons[wl_out].x, -1, 0);
		if (!wpet) { fputs("pomelo-assistant: 開不了 layer 視窗\n", stderr); return 2; }
		if (dpy) {   /* 單一實例與轉交用的 X 端點：一個沒 map 的 InputOnly 視窗，掛在 root 的 _POMELO_ASSISTANT */
			XSetWindowAttributes ia = { 0 };
			pw = XCreateWindow(dpy, pm_root, -1, -1, 1, 1, 0, 0, InputOnly, CopyFromParent, 0, &ia);
			XChangeProperty(dpy, pm_root, a_pet, XA_WINDOW, 32, PropModeReplace, (unsigned char *)&pw, 1);
			XFlush(dpy);
		}
		pose.eye_open = 1;
		apply_look(&pose);
		pet_draw();
		goto placed;
	}
	XVisualInfo vi;
	pet_alpha = XGetSelectionOwner(dpy, XInternAtom(dpy, "_NET_WM_CM_S0", False)) != None &&
	            XMatchVisualInfo(dpy, scr, 32, TrueColor, &vi);
	pet_vis = pet_alpha ? vi.visual : DefaultVisual(dpy, scr);
	pet_depth = pet_alpha ? 32 : DefaultDepth(dpy, scr);
	XSetWindowAttributes wa = { .background_pixmap = None, .border_pixel = 0,
	                            .colormap = pet_alpha ? XCreateColormap(dpy, pm_root, pet_vis, AllocNone)
	                                                  : DefaultColormap(dpy, scr),
	                            .event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask | StructureNotifyMask };
	pw = XCreateWindow(dpy, pm_root, px, py, PW, PH, 0, pet_depth, InputOutput, pet_vis,
	                   CWBackPixmap | CWBorderPixel | CWColormap | CWEventMask, &wa);
	pet_gc = XCreateGC(dpy, pw, 0, NULL);
	XSetGraphicsExposures(dpy, pet_gc, False);
	XClassHint ch = { "pomelo-assistant", "pomelo-assistant" };
	XSetClassHint(dpy, pw, &ch);
	XStoreName(dpy, pw, "小柚");
	Atom wtype = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False), wdock = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
	XChangeProperty(dpy, pw, wtype, XA_ATOM, 32, PropModeReplace, (unsigned char *)&wdock, 1);
	XChangeProperty(dpy, pm_root, a_pet, XA_WINDOW, 32, PropModeReplace, (unsigned char *)&pw, 1);
	pose.eye_open = 1;
	apply_look(&pose);
	pet_draw();   /* 先有形狀再顯示，免得閃一下方形 */
	XMapWindow(dpy, pw);

	/* 泡泡視窗（先建好，要用時才 map） */
	/* 不用 override_redirect：要讓視窗管理器能把焦點給它（見 bubble_take_keyboard）。Dock 類型＝不加外框、
	 * 位置照程式要求，跟小柚本體一樣。 */
	XSetWindowAttributes ba = { .background_pixel = T->menu,
	                            .event_mask = ExposureMask | ButtonPressMask | KeyPressMask | FocusChangeMask };
	bw = pet_alpha ? pm_round_window(0, 0, BUBBLE_W, 100, CWBackPixel | CWEventMask, &ba)
	               : XCreateWindow(dpy, pm_root, 0, 0, BUBBLE_W, 100, 0, CopyFromParent, InputOutput, CopyFromParent,
	                               CWBackPixel | CWEventMask, &ba);
	XChangeProperty(dpy, bw, wtype, XA_ATOM, 32, PropModeReplace, (unsigned char *)&wdock, 1);
	{
		XWindowAttributes bwa;
		bubble_argb = XGetWindowAttributes(dpy, bw, &bwa) && bwa.depth == 32;
	}
	XSetClassHint(dpy, bw, &ch);
	bubble_im_open();
	pm_dispatch = pet_event;

placed:
	if (call || (question && *question)) {   /* 使用者在叫牠：直接站到右下角聽 */
		fx = area.x + area.w - PW * 0.9;
		place_window();
		if (question && *question) pet_ask(question); else if (call == 2) pet_listen(); else call_pet();
	} else {
		set_state(S_WALK, 0);
		tx = area.x + area.w - PW * 1.2; ty = fy;
		/* 從右邊走進來的路上有會一直重畫的視窗（例如瀏覽器）：直接出現在最近的空地 */
		scan_avoid();
		if (navoid && (path_hits(fx, fy, tx, ty) || body_hits(tx, ty))) {
			double m = PW * 0.6, best = 1e18, bx = 0, by = 0;
			for (int tries = 0; tries < 400; tries++) {
				double x = frand(area.x + m, area.x + area.w - m), y = frand(area.y + PH * 0.9, area.y + area.h - PH * 0.12);
				double d = (x - tx) * (x - tx) + (y - ty) * (y - ty);
				if (d < best && !body_hits(x, y)) { best = d; bx = x; by = y; }
			}
			if (best < 1e18) { fx = tx = bx; fy = ty = by; place_window(); set_state(S_IDLE, 2500); }
		}
	}

	int fd = dpy ? ConnectionNumber(dpy) : -1;
	long next = pm_now_ms();
	for (;;) {
		if (pet_native) {   /* Wayland 事件；X 連線（IPC）有東西時 pmwl_next_fds 回傳 0 */
			long wait = next - pm_now_ms();
			struct pollfd pf = { fd, POLLIN, 0 };
			PmwEvent ev;
			if (pmwl_next_fds(&ev, wait > 0 ? wait : 0, &pf, dpy ? 1 : 0)) { pet_event_wl(&ev); while (pmwl_next(&ev, 0)) pet_event_wl(&ev); }
		}
		while (dpy && XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			if (XFilterEvent(&ev, None)) continue;
			pet_event(&ev);
		}
		long now = pm_now_ms();
		if (now >= next) {
			if (lsn_state() != LSN_IDLE) { pet_heard(); if (bubble_open) bubble_draw(); }
			pet_step(now);
			if (getenv("POMELO_PET_DEBUG")) fprintf(stderr, "state=%d carried=%.2f walk=%.2f busy=%d bubble=%d expr=%d glow=%.2f roll=%.2f reveal=%d/%zu\n", state, pose.carried, pose.walk, busy, bubble_open, pose.expr, pose.glow, pose.head_roll, reveal_msg, reveal_n);
			/* 位置與畫面一起換上去（見 pet_show） */
			int moved = 0;
			if (state != S_DRAG) {
				int nx = (int)lround(fx - gx0), ny = (int)lround(fy - gy0);
				moved = nx != px || ny != py;
				px = nx; py = ny;
			}
			int redraw = pose_changed();
			pet_show(moved, redraw, redraw ? pet_render() : None);
			if (bubble_open) {
				static int last_n = -1;
				static size_t last_reveal;
				static int last_busy;
				if (last_n != nmsgs || last_reveal != reveal_n || last_busy != busy || busy) { bubble_place(); bubble_draw(); }
				else if ((now / 500) % 2 != ((now - frame_interval()) / 500) % 2) bubble_draw();   /* 游標閃爍 */
				last_n = nmsgs; last_reveal = reveal_n; last_busy = busy;
				if (!pet_native && now - last_raise > 400) { XRaiseWindow(dpy, bw); last_raise = now; }
			}
			if (dpy) XFlush(dpy);
			next = now + frame_interval();
		}
		long wait = next - pm_now_ms();
		if (!pet_native && wait > 0) {
			fd_set rf;
			FD_ZERO(&rf);
			FD_SET(fd, &rf);
			struct timeval tv = { wait / 1000, (wait % 1000) * 1000 };
			select(fd + 1, &rf, NULL, NULL, &tv);
		}
	}
	return 0;
}

/* 桌面上已經有小柚的話，回傳牠的視窗（d0 為 NULL 時自己開一條連線） */
static Window pet_find(Display *d0)
{
	Display *d = d0 ? d0 : XOpenDisplay(NULL);
	if (!d) return None;
	XSetErrorHandler(xerror);
	Atom a = XInternAtom(d, "_POMELO_ASSISTANT", False), type;
	int fmt;
	unsigned long n, after;
	unsigned char *data = NULL;
	Window w = None;
	if (XGetWindowProperty(d, DefaultRootWindow(d), a, 0, 1, False, XA_WINDOW, &type, &fmt, &n, &after, &data) == Success && data) {
		w = n ? *(Window *)data : None;
		XFree(data);
		XWindowAttributes wa;
		if (w && !XGetWindowAttributes(d, w, &wa)) w = None;   /* 視窗還在就算（原生模式的 IPC 視窗沒有 map） */
	}
	if (!d0) XCloseDisplay(d);
	return w;
}

/* 已經有小柚在桌面上：把呼叫、問題或「開始聽」轉給牠。回傳 1 表示已轉交 */
static int pet_forward(const char *question, int listen)
{
	Display *d = XOpenDisplay(NULL);
	if (!d) return 0;
	Window w = pet_find(d);
	if (w) {
		Atom a = XInternAtom(d, "_POMELO_ASSISTANT", False);
		XEvent ev = { 0 };
		ev.xclient.type = ClientMessage;
		ev.xclient.window = w;
		ev.xclient.message_type = a;
		ev.xclient.format = 32;
		ev.xclient.data.l[0] = question && *question ? 2 : listen ? 3 : 1;
		if (question && *question)
			XChangeProperty(d, w, XInternAtom(d, "_POMELO_ASSISTANT_ASK", False), XInternAtom(d, "UTF8_STRING", False),
			                8, PropModeReplace, (const unsigned char *)question, (int)strlen(question));
		XSendEvent(d, w, False, NoEventMask, &ev);
		XSync(d, False);
	}
	XCloseDisplay(d);
	return w != None;
}
