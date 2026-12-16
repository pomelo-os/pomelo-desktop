/* SPDX-License-Identifier: GPL-3.0-or-later */
/* session.c — 遠端桌面的連線視窗（被 pomelo-remote.c #include）
 *
 * RDP 協定本身交給 FreeRDP 函式庫（libfreerdp 2 或 3，只用它的核心與頻道，不用它的介面）；
 * 視窗、畫面更新、鍵盤滑鼠、游標、剪貼簿、動態解析度、全螢幕工具列與各種對話框是自己用 Xlib + cairo 做的。
 *
 * 一個連線一個行程：pomelo-remote --connect 名稱  或  pomelo-remote 主機[:埠] [--user 使用者] …
 * 快捷鍵：Ctrl+Alt+Enter 切換全螢幕、Ctrl+Alt+End 送 Ctrl+Alt+Del、Ctrl+Alt+Home 顯示工具列
 */

#if FREERDP_VERSION_MAJOR >= 3
#define CB_HDR(s)            (s).common
#define KEY_EV(in, down, sc) freerdp_input_send_keyboard_event_ex(in, down, FALSE, sc)
#define EVARG                const
#define SHALL_DISCONNECT(i)  freerdp_shall_disconnect_context((i)->context)
#define PTR_CONST
#else
#define PTR_CONST            const
#define CB_HDR(s)            (s)
#define KEY_EV(in, down, sc) freerdp_input_send_keyboard_event_ex(in, down, sc)
#define EVARG
#define SHALL_DISCONNECT(i)  freerdp_shall_disconnect(i)
#endif
#ifndef OSMAJORTYPE_UNIX
#define OSMAJORTYPE_UNIX 0x0008
#define OSMINORTYPE_NATIVE_XSERVER 0x0007
#endif

enum { SIZE_FIT, SIZE_FULL, SIZE_FIXED };
/* 頻寬／網路品質：影響視覺效果（桌布、動畫、主題…）要不要關掉，省頻寬用 */
enum { BW_AUTO, BW_MODEM, BW_LOW, BW_HIGH, BW_LAN };

typedef struct {
	char name[64], host[128], user[64], domain[64];
	int size, w, h;            /* SIZE_FIT：解析度跟著視窗；SIZE_FULL：全螢幕；SIZE_FIXED：固定 w×h */
	int sound, clip, console;
	int depth;                 /* 顏色深度：16／24／32（0 = 預設 32） */
	int bandwidth;             /* BW_*：0 = 自動偵測 */
	int drive, printer;        /* 分享本機資料夾／印表機給遠端電腦（裝置對應） */
	char drive_path[256];      /* 要分享的資料夾（空 = 家目錄） */
} Host;

typedef struct {
#if FREERDP_VERSION_MAJOR >= 3
	rdpClientContext cc;       /* FreeRDP 規定要放第一個（3.x 要用它的 client context） */
#else
	rdpContext ctx;
#endif
	CliprdrClientContext *clip;
	DispClientContext *disp;
	int disp_ok;
	unsigned disp_maxw, disp_maxh;
} Rdp;

typedef struct {
	rdpPointer p;
	Cursor cur;                /* X11 */
	cairo_surface_t *img;      /* 原生 Wayland：自訂游標圖（pmwl_cursor_image） */
} PmPointer;

#define RCTX(r) ((rdpContext *)(r))
static Host H;                 /* 這次連線的設定 */
static char pending_pass[256]; /* 使用者剛輸入、要在連線成功後存進鑰匙圈的密碼 */
static Rdp *R;
static freerdp *inst;
static Window swin;            /* 連線視窗 */
static PmWl *swl;              /* 原生 Wayland 的視窗（NULL＝X11）。原生時 dpy 是 NULL，xsurf 是一張記憶體影像，畫好後由主迴圈送給 compositor */
static int wl_dirty;           /* xsurf 有新內容還沒送 */
static unsigned last_mods;     /* 最近一次鍵盤滑鼠事件的修飾鍵（原生：切回視窗時對 Caps／Num Lock 用） */
static pthread_mutex_t cq_mx = PTHREAD_MUTEX_INITIALIZER;   /* 原生：FreeRDP 2 的頻道執行緒不能碰 Wayland，剪貼簿的事丟給主迴圈 */
static int cq_wake[2] = { -1, -1 };
static int cq_formats, cq_request;   /* 要同步格式清單、遠端要我們的剪貼簿 */
static char *cq_text;                /* 遠端傳來、要放上本機剪貼簿的文字 */
static char *cq_last;                /* 最近一次放上去的文字（序號太舊被忽略時，下一次輸入再放一次） */
static int cq_retry;
#define FLUSH_X() do { if (dpy) XFlush(dpy); else wl_dirty = 1; } while (0)
static int ww, wh;             /* 視窗大小 */
static int dw, dh;             /* 遠端桌面大小 */
static cairo_surface_t *xsurf; /* 視窗 */
static double sc = 1;          /* 畫面縮放（視窗比遠端桌面小時） */
static int ox, oy;             /* 畫面在視窗裡的位置（置中） */
static int fullscreen, want_full;
static int connected, quit_req;
static long last_layout_ms, resize_due;
static long full_due;          /* 畫面安靜下來後整張補畫一次（有些更新 FreeRDP 不會標失效區域，例如 xrdp 的背景） */
static int layout_w, layout_h; /* 上次送給伺服器的解析度 */
static char logon_err[256];
static Atom a_sdelete, a_clipboard, a_utf8, a_targets, a_text, a_sel_prop, a_netname, a_netstate, a_netfull;
static int xfixes_base;
static unsigned keymap[256];   /* X keycode → RDP 掃描碼（0 = 不知道） */
static unsigned char pressed[256];
static cairo_surface_t *(*app_icon)(int);
/* 剪貼簿 */
static char *clip_text;        /* 我們握著 X 剪貼簿時的內容（從遠端來的） */
static int own_clip, clip_pending, clip_req_fmt;
static long clip_deadline;
/* 工具列 */
static int tb_visible;
static long tb_show_at, tb_hide_at;
static int tb_x, tb_y, tb_w, tb_h, tb_hover;
#define TB_N 3
static int pending_motion, pm_x, pm_y;

static void paint_all(void);
static void xsurf_resize(void);
static void paint_rect(int x, int y, int w, int h);
static void tb_draw(void);

/* ------------------------------------------------------------------ */
/* UTF-8 ⇄ UTF-16LE（剪貼簿用）                                         */
/* ------------------------------------------------------------------ */

static unsigned char *utf8_to_utf16le(const char *s, size_t *outlen)
{
	size_t n = strlen(s), cap = n * 4 + 2, k = 0;
	unsigned char *o = malloc(cap);
	for (size_t i = 0; i < n;) {
		unsigned c = (unsigned char)s[i];
		int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
		unsigned cp = len == 1 ? c : len == 2 ? c & 0x1f : len == 3 ? c & 0x0f : c & 0x07;
		for (int j = 1; j < len && i + j < n; j++) cp = (cp << 6) | ((unsigned char)s[i + j] & 0x3f);
		i += len;
		if (cp == '\n' && (k < 2 || o[k - 2] != '\r' || o[k - 1] != 0)) { o[k++] = '\r'; o[k++] = 0; }   /* Windows 用 CRLF */
		if (cp >= 0x10000) {
			cp -= 0x10000;
			unsigned hi = 0xd800 + (cp >> 10), lo = 0xdc00 + (cp & 0x3ff);
			o[k++] = hi & 0xff; o[k++] = hi >> 8; o[k++] = lo & 0xff; o[k++] = lo >> 8;
		} else { o[k++] = cp & 0xff; o[k++] = cp >> 8; }
	}
	o[k++] = 0; o[k++] = 0;
	*outlen = k;
	return o;
}

static char *utf16le_to_utf8(const unsigned char *s, size_t len)
{
	char *o = malloc(len / 2 * 3 + 1);
	size_t k = 0;
	for (size_t i = 0; i + 1 < len; i += 2) {
		unsigned cp = s[i] | (s[i + 1] << 8);
		if (!cp) break;
		if (cp >= 0xd800 && cp < 0xdc00 && i + 3 < len) {
			unsigned lo = s[i + 2] | (s[i + 3] << 8);
			if (lo >= 0xdc00 && lo < 0xe000) { cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00); i += 2; }
		}
		if (cp == '\r' && i + 3 < len && s[i + 2] == '\n' && s[i + 3] == 0) continue;   /* CRLF → LF */
		if (cp < 0x80) o[k++] = cp;
		else if (cp < 0x800) { o[k++] = 0xc0 | (cp >> 6); o[k++] = 0x80 | (cp & 0x3f); }
		else if (cp < 0x10000) { o[k++] = 0xe0 | (cp >> 12); o[k++] = 0x80 | ((cp >> 6) & 0x3f); o[k++] = 0x80 | (cp & 0x3f); }
		else { o[k++] = 0xf0 | (cp >> 18); o[k++] = 0x80 | ((cp >> 12) & 0x3f); o[k++] = 0x80 | ((cp >> 6) & 0x3f); o[k++] = 0x80 | (cp & 0x3f); }
	}
	o[k] = 0;
	return o;
}

/* ------------------------------------------------------------------ */
/* 對話框（憑證、帳號密碼、中斷）：借用 libpomelo 的設定元件開一個小視窗     */
/* ------------------------------------------------------------------ */

static void release_all_keys_fwd(void);
static void wl_present(int force);
static PmUI *dlg_ui;
static int dlg_result;
static char dlg_title[160], dlg_line[4][256];
static int dlg_nline;
static const char *dlg_btn[3];
static int dlg_nbtn;
static char *dlg_user, *dlg_pass, *dlg_domain;
static int dlg_remember, dlg_show_remember;
static size_t dlg_user_n, dlg_pass_n, dlg_domain_n;

static void dlg_close(PmUI *u) { pm_ui_close(u); }

static void dlg_build(PmUI *u)
{
	dlg_ui = u;
	pm_ui_title(u, dlg_title, NULL);
	/* 有 Tab 的是「標籤：值」放在群組裡；沒有的是說明文字，放在群組外（前面或後面） */
	int in_group = 0;
	for (int i = 0; i < dlg_nline; i++) {
		char *sep = strchr(dlg_line[i], '\t');
		if (sep) {
			if (!in_group) { pm_ui_group(u, NULL); in_group = 1; }
			*sep = 0; pm_ui_info(u, dlg_line[i], sep + 1); *sep = '\t';
		} else {
			if (in_group) { pm_ui_end(u); in_group = 0; }
			pm_ui_note(u, dlg_line[i]);
		}
	}
	if (in_group) pm_ui_end(u);
	if (dlg_user) {
		pm_ui_group(u, NULL);
		pm_ui_entry(u, _("使用者名稱"), dlg_user, dlg_user_n, 0);
		if (pm_ui_entry(u, _("密碼"), dlg_pass, dlg_pass_n, 1)) { dlg_result = 1; dlg_close(u); }
		pm_ui_entry(u, _("網域（可留空）"), dlg_domain, dlg_domain_n, 0);
		if (dlg_show_remember) pm_ui_switch(u, _("記住密碼（存在鑰匙圈）"), &dlg_remember);
		pm_ui_end(u);
	}
	pm_ui_group(u, NULL);
	for (int i = 0; i < dlg_nbtn; i++)
		if (pm_ui_button(u, "", dlg_btn[i])) { dlg_result = i + 1; dlg_close(u); }
	pm_ui_end(u);
	if (u->key == XK_Escape) { u->key = 0; dlg_result = 0; dlg_close(u); }
	else if ((u->key == XK_Return || u->key == XK_KP_Enter) && !dlg_user) { u->key = 0; dlg_result = 1; dlg_close(u); }   /* Enter = 第一個按鈕 */
}

/* 顯示對話框，回傳按了第幾個按鈕（1 起算；關閉／Esc = 0） */
static int dlg_run(const char *title, int h)
{
	snprintf(dlg_title, sizeof dlg_title, "%s", title);
	dlg_result = 0;
	dlg_ui = NULL;
	pm_ui_run(title, "pomelo-remote", 480, h, dlg_build, NULL, 0, app_icon);
	if (dlg_ui && dpy) { XDestroyWindow(dpy, dlg_ui->win); XFlush(dpy); }
	dlg_nline = 0; dlg_nbtn = 0; dlg_user = NULL;
	if (swl) { release_all_keys_fwd(); paint_all(); wl_present(1); }
	return dlg_result;
}

static void dlg_add(const char *label, const char *value)
{
	if (dlg_nline >= 4) return;
	if (label && value) snprintf(dlg_line[dlg_nline++], sizeof dlg_line[0], "%s\t%s", label, value);
	else snprintf(dlg_line[dlg_nline++], sizeof dlg_line[0], "%s", label ? label : value);
}

/* ------------------------------------------------------------------ */
/* FreeRDP 回呼：憑證、帳號密碼、登入錯誤                                  */
/* ------------------------------------------------------------------ */

static DWORD cb_verify_cert(freerdp *in, const char *host, UINT16 port, const char *cn, const char *subject,
                            const char *issuer, const char *fp, DWORD flags)
{
	char hp[200];
	snprintf(hp, sizeof hp, "%s:%u", host, (unsigned)port);
	dlg_add((flags & VERIFY_CERT_FLAG_CHANGED) ? _("這台電腦的憑證跟上次不一樣。如果不是你換了電腦或重灌，可能有人在中間攔截連線。")
	                                           : _("無法確認這台電腦的身分（憑證不是信任的機構簽發的；Windows 預設的遠端桌面憑證都是這樣）。"), NULL);
	dlg_add(_("電腦"), hp);
	if (cn && *cn) dlg_add(_("憑證名稱"), cn);
	if ((flags & VERIFY_CERT_FLAG_MISMATCH) && cn && *cn) {
		char m[300];
		snprintf(m, sizeof m, _("憑證上的名稱「%s」跟你連的位址不一樣（用 IP 連的話很常見）。"), cn);
		dlg_add(m, NULL);
	}
	if (fp && *fp) {
		char line[300];
		snprintf(line, sizeof line, "%s：%s", _("指紋"), fp);
		dlg_add(line, NULL);
	}
	if (getenv("POMELO_REMOTE_DEBUG")) fprintf(stderr, "pomelo-remote: verify cert flags=0x%x\n", (unsigned)flags);
	dlg_btn[0] = _("信任並記住"); dlg_btn[1] = _("只連這一次"); dlg_btn[2] = _("取消");
	dlg_nbtn = 3;
	int r = dlg_run(_("要信任這台電腦嗎？"), 420);
	return r == 1 ? 1 : r == 2 ? 2 : 0;   /* 1 = 接受並存起來、2 = 只這次、0 = 拒絕 */
}

#if FREERDP_VERSION_MAJOR >= 3
static DWORD cb_verify_changed(freerdp *in, const char *host, UINT16 port, const char *cn, const char *subject,
                               const char *issuer, const char *fp, const char *old_subject, const char *old_issuer,
                               const char *old_fp, DWORD flags)
{
	return cb_verify_cert(in, host, port, cn, subject, issuer, fp, flags | VERIFY_CERT_FLAG_CHANGED);
}
#endif

/* skip_ok：伺服器不是用 NLA（例如 xrdp），可以不輸入帳號、讓伺服器自己顯示登入畫面 */
static int ask_credentials(char **user, char **pass, char **domain, const char *why, int skip_ok)
{
	static char u[128], p[256], d[128];
	snprintf(u, sizeof u, "%s", *user ? *user : H.user);
	snprintf(d, sizeof d, "%s", *domain ? *domain : H.domain);
	p[0] = 0;
	if (why) dlg_add(why, NULL);
	dlg_add(_("電腦"), H.host);
	dlg_user = u; dlg_pass = p; dlg_domain = d;
	dlg_user_n = sizeof u; dlg_pass_n = sizeof p; dlg_domain_n = sizeof d;
	dlg_show_remember = secret_available();
	dlg_remember = dlg_show_remember;
	dlg_btn[0] = _("連線"); dlg_btn[1] = _("取消");
	dlg_nbtn = 2;
	if (skip_ok) { dlg_btn[1] = _("不輸入，在遠端畫面登入"); dlg_btn[2] = _("取消"); dlg_nbtn = 3; }
	int r = dlg_run(_("登入"), skip_ok ? 510 : 470);
	if (skip_ok && r == 2) {
		free(*user); free(*pass); free(*domain);
		*user = strdup(""); *pass = strdup(""); *domain = NULL;
		return 1;
	}
	if (r != 1 || !u[0]) return 0;
	free(*user); free(*pass); free(*domain);
	*user = strdup(u); *pass = strdup(p); *domain = d[0] ? strdup(d) : NULL;
	snprintf(H.user, sizeof H.user, "%s", u);
	/* 連上了才存（密碼錯的不存）；存的時候鑰匙圈可能要先解鎖、跳視窗，所以交給子行程做，不卡住連線 */
	if (dlg_show_remember && dlg_remember) snprintf(pending_pass, sizeof pending_pass, "%s", p);
	return 1;
}

#if FREERDP_VERSION_MAJOR >= 3
static BOOL cb_authenticate_ex(freerdp *in, char **user, char **pass, char **domain, rdp_auth_reason reason)
{
	const char *why = NULL;
	if (getenv("POMELO_REMOTE_DEBUG")) fprintf(stderr, "pomelo-remote: authenticate reason=%d user=%s\n", (int)reason, *user ? *user : "");
	if (reason == AUTH_SMARTCARD_PIN) return FALSE;
	if (reason == GW_AUTH_HTTP || reason == GW_AUTH_RDG || reason == GW_AUTH_RPC) why = _("遠端桌面閘道要求登入");
	else if (*pass && **pass) why = _("帳號或密碼不對，請再試一次");
	return ask_credentials(user, pass, domain, why, reason == AUTH_TLS || reason == AUTH_RDP);
}
#else
static BOOL cb_authenticate(freerdp *in, char **user, char **pass, char **domain)
{
	return ask_credentials(user, pass, domain, (*pass && **pass) ? _("帳號或密碼不對，請再試一次") : NULL, 0);
}
#endif

static int cb_logon_error(freerdp *in, UINT32 data, UINT32 type)
{
	const char *t = freerdp_get_logon_error_info_type(type), *d = freerdp_get_logon_error_info_data(data);
	if (type == LOGON_MSG_SESSION_CONTINUE) return 1;
	snprintf(logon_err, sizeof logon_err, "%s%s%s", t ? t : "", d ? " / " : "", d ? d : "");
	return 1;
}

/* ------------------------------------------------------------------ */
/* 畫面                                                                 */
/* ------------------------------------------------------------------ */

static void layout(void)
{
	if (!dw || !dh) return;
	double sx = (double)ww / dw, sy = (double)wh / dh;
	sc = MIN(sx, sy);
	if (sc > 1) sc = 1;   /* 視窗比桌面大時不放大（會糊），置中就好 */
	ox = (ww - (int)(dw * sc)) / 2;
	oy = (wh - (int)(dh * sc)) / 2;
	if (ox < 0) ox = 0;
	if (oy < 0) oy = 0;
}

static void make_surfaces(void)
{
	rdpGdi *gdi = RCTX(R)->gdi;
	dw = (int)gdi->width; dh = (int)gdi->height;
	layout();
}

/* 把遠端畫面的某一塊畫到視窗上。
 * FreeRDP 直接改 gdi 緩衝區的記憶體；cairo 對外部記憶體做的影像會快取上傳過的內容（mark_dirty 也救不回來），
 * 所以每次把要畫的那塊複製到一張小影像再畫，順便避免跟 FreeRDP 的緩衝區糾纏。 */
static void paint_rect(int x, int y, int w, int h)
{
	if (!xsurf) return;
	cairo_t *cr = cairo_create(xsurf);
	if (!connected || !R || !RCTX(R)->gdi || !RCTX(R)->gdi->primary_buffer) {
		cairo_set_source_rgb(cr, 0.11, 0.11, 0.12);
		cairo_paint(cr);
		pm_font(cr, 15, 0);
		cairo_set_source_rgb(cr, 0.75, 0.75, 0.78);
		char m[300];
		snprintf(m, sizeof m, _("正在連線到 %s…"), H.host);
		pm_text(cr, (ww - pm_textw(cr, m)) / 2, wh / 2.0, m);
		cairo_destroy(cr);
		cairo_surface_flush(xsurf);
		return;
	}
	rdpGdi *gdi = RCTX(R)->gdi;
	int x0 = CLAMP(x, 0, dw), y0 = CLAMP(y, 0, dh), x1 = CLAMP(x + w, x0, dw), y1 = CLAMP(y + h, y0, dh);
	if (x1 <= x0 || y1 <= y0) { cairo_destroy(cr); return; }
	cairo_surface_t *tmp = cairo_image_surface_create(CAIRO_FORMAT_RGB24, x1 - x0, y1 - y0);
	unsigned char *dst = cairo_image_surface_get_data(tmp);
	int dstride = cairo_image_surface_get_stride(tmp);
	for (int row = y0; row < y1; row++)
		memcpy(dst + (size_t)(row - y0) * dstride, gdi->primary_buffer + (size_t)row * gdi->stride + (size_t)x0 * 4, (size_t)(x1 - x0) * 4);
	cairo_surface_mark_dirty(tmp);
	cairo_rectangle(cr, ox + x0 * sc, oy + y0 * sc, (x1 - x0) * sc + 1, (y1 - y0) * sc + 1);
	cairo_clip(cr);
	cairo_translate(cr, ox, oy);
	cairo_scale(cr, sc, sc);
	cairo_set_source_surface(cr, tmp, x0, y0);
	cairo_pattern_set_filter(cairo_get_source(cr), sc == 1 ? CAIRO_FILTER_NEAREST : CAIRO_FILTER_GOOD);
	cairo_paint(cr);
	cairo_destroy(cr);
	cairo_surface_destroy(tmp);
	if (tb_visible) tb_draw();
	cairo_surface_flush(xsurf);   /* cairo 的 xlib 後端會先畫在自己的暫存影像，flush 才真的送到視窗 */
}

static void paint_all(void)
{
	if (!xsurf) return;
	if (connected && (ox || oy)) {   /* 四周留白填黑 */
		cairo_t *cr = cairo_create(xsurf);
		cairo_set_source_rgb(cr, 0, 0, 0);
		cairo_paint(cr);
		cairo_destroy(cr);
	}
	paint_rect(0, 0, dw ? dw : ww, dh ? dh : wh);
}

static BOOL cb_begin_paint(rdpContext *c)
{
	HGDI_WND hw = c->gdi->primary->hdc->hwnd;
	hw->invalid->null = TRUE;
	hw->ninvalid = 0;
	return TRUE;
}

static BOOL cb_end_paint(rdpContext *c)
{
	HGDI_WND hw = c->gdi->primary->hdc->hwnd;
	if (hw->invalid->null || hw->ninvalid < 1) return TRUE;
	/* 失效的小塊很多時直接畫整個外框，少時逐塊畫 */
	if (hw->ninvalid > 32) {
		GDI_RGN *r = hw->invalid;
		paint_rect(r->x, r->y, r->w, r->h);
	} else
		for (INT32 i = 0; i < hw->ninvalid; i++) {
			GDI_RGN *r = &hw->cinvalid[i];
			paint_rect(r->x, r->y, r->w, r->h);
		}
	FLUSH_X();
	full_due = pm_now_ms() + 400;
	return TRUE;
}

static void set_title(void)
{
	char t[300];
	if (H.name[0]) snprintf(t, sizeof t, "%s — %s", H.name, _("遠端桌面"));
	else snprintf(t, sizeof t, "%s — %s", H.host, _("遠端桌面"));
	if (swl) { pmwl_set_title(swl, t); return; }
	XStoreName(dpy, swin, t);
	XChangeProperty(dpy, swin, a_netname, a_utf8, 8, PropModeReplace, (unsigned char *)t, (int)strlen(t));
}

static BOOL cb_desktop_resize(rdpContext *c)
{
	UINT32 w = freerdp_settings_get_uint32(c->settings, FreeRDP_DesktopWidth);
	UINT32 h = freerdp_settings_get_uint32(c->settings, FreeRDP_DesktopHeight);
	if (!gdi_resize(c->gdi, w, h)) return FALSE;
	make_surfaces();
	if (!fullscreen && H.size == SIZE_FIXED && ((int)w != ww || (int)h != wh)) {
		if (swl) { pmwl_resize(swl, (int)w, (int)h); ww = (int)w; wh = (int)h; xsurf_resize(); layout(); }
		else XResizeWindow(dpy, swin, w, h);
	}
	paint_all();
	return TRUE;
}

/* ------------------------------------------------------------------ */
/* 滑鼠游標                                                              */
/* ------------------------------------------------------------------ */

static BOOL ptr_new(rdpContext *c, rdpPointer *p)
{
	PmPointer *pp = (PmPointer *)p;
	if (getenv("POMELO_REMOTE_DEBUG")) fprintf(stderr, "pomelo-remote: pointer new %ux%u hot %u,%u\n", (unsigned)p->width, (unsigned)p->height, (unsigned)p->xPos, (unsigned)p->yPos);
	if (swl) {
		/* 原生：解成 BGRA（沒有預乘），轉成 cairo 的預乘 ARGB32，之後 pmwl_cursor_image 整張複製給 compositor */
		int w = (int)p->width, h = (int)p->height;
		if (w < 1 || h < 1 || w > 256 || h > 256) return TRUE;   /* 太大的游標：不顯示自訂圖 */
		cairo_surface_t *im = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
		unsigned char *px = cairo_image_surface_get_data(im);
		int st = cairo_image_surface_get_stride(im);
		if (!freerdp_image_copy_from_pointer_data(px, PIXEL_FORMAT_BGRA32, (UINT32)st, 0, 0, p->width, p->height,
		                                          p->xorMaskData, p->lengthXorMask, p->andMaskData, p->lengthAndMask,
		                                          p->xorBpp, &c->gdi->palette)) {
			cairo_surface_destroy(im);
			return FALSE;
		}
		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++) {
				unsigned char *q = px + (size_t)y * st + (size_t)x * 4;
				unsigned a = q[3];
				if (a < 255) { q[0] = (unsigned char)(q[0] * a / 255); q[1] = (unsigned char)(q[1] * a / 255); q[2] = (unsigned char)(q[2] * a / 255); }
			}
		cairo_surface_mark_dirty(im);
		pp->img = im;
		return TRUE;
	}
	XcursorImage *img = XcursorImageCreate((int)p->width, (int)p->height);
	if (!img) return FALSE;
	img->xhot = p->xPos;
	img->yhot = p->yPos;
	if (!freerdp_image_copy_from_pointer_data((BYTE *)img->pixels, PIXEL_FORMAT_BGRA32, 0, 0, 0, p->width, p->height,
	                                          p->xorMaskData, p->lengthXorMask, p->andMaskData, p->lengthAndMask,
	                                          p->xorBpp, &c->gdi->palette)) {
		XcursorImageDestroy(img);
		return FALSE;
	}
	pp->cur = XcursorImageLoadCursor(dpy, img);
	XcursorImageDestroy(img);
	return TRUE;
}

static void ptr_free(rdpContext *c, rdpPointer *p)
{
	PmPointer *pp = (PmPointer *)p;
	if (pp->cur) XFreeCursor(dpy, pp->cur);
	pp->cur = 0;
	if (pp->img) cairo_surface_destroy(pp->img);
	pp->img = NULL;
}

static BOOL ptr_set(rdpContext *c, PTR_CONST rdpPointer *p)
{
	PmPointer *pp = (PmPointer *)p;
	if (getenv("POMELO_REMOTE_DEBUG")) fprintf(stderr, "pomelo-remote: pointer set img=%p\n", (void *)pp->img);
	if (swl) { if (pp->img) pmwl_cursor_image(swl, pp->img, (int)p->xPos, (int)p->yPos); else pmwl_cursor(swl, PMWL_CURSOR_DEFAULT); return TRUE; }
	if (pp->cur) XDefineCursor(dpy, swin, pp->cur);
	return TRUE;
}

static BOOL ptr_set_null(rdpContext *c)
{
	static Cursor blank;
	if (swl) { pmwl_cursor(swl, PMWL_CURSOR_HIDDEN); return TRUE; }
	if (!blank) {
		char z = 0;
		Pixmap pm = XCreateBitmapFromData(dpy, swin, &z, 1, 1);
		XColor col = { 0 };
		blank = XCreatePixmapCursor(dpy, pm, pm, &col, &col, 0, 0);
		XFreePixmap(dpy, pm);
	}
	XDefineCursor(dpy, swin, blank);
	return TRUE;
}

static BOOL ptr_set_default(rdpContext *c)
{
	if (swl) { pmwl_cursor(swl, PMWL_CURSOR_DEFAULT); return TRUE; }
	XUndefineCursor(dpy, swin);
	return TRUE;
}

static BOOL ptr_set_position(rdpContext *c, UINT32 x, UINT32 y)
{
	if (swl) return TRUE;   /* Wayland 不允許程式搬動游標（遠端伺服器改游標位置時，本機游標留在原地） */
	XWarpPointer(dpy, None, swin, 0, 0, 0, 0, ox + (int)(x * sc), oy + (int)(y * sc));
	return TRUE;
}

/* ------------------------------------------------------------------ */
/* 剪貼簿（cliprdr 頻道 ⇄ X 的 CLIPBOARD）                               */
/* ------------------------------------------------------------------ */

static void cq_poke(void) { if (cq_wake[1] >= 0) { char c = 1; if (write(cq_wake[1], &c, 1) < 0) { /* 管線滿了＝主迴圈已經要醒來 */ } } }

static void clip_send_formats(void)
{
	if (!R || !R->clip) return;
	CLIPRDR_FORMAT f[2] = { { CF_UNICODETEXT, NULL }, { CF_TEXT, NULL } };
	CLIPRDR_FORMAT_LIST fl = { 0 };
	CB_HDR(fl).msgType = CB_FORMAT_LIST;
	int have;
	if (swl) have = !pmwl_clip_owned() && (pmwl_clip_has_type("text/plain;charset=utf-8") || pmwl_clip_has_type("UTF8_STRING") || pmwl_clip_has_type("text/plain"));
	else { Window owner = XGetSelectionOwner(dpy, a_clipboard); have = owner != None && owner != swin; }
	fl.numFormats = have ? 2 : 0;
	fl.formats = f;
	R->clip->ClientFormatList(R->clip, &fl);
}

static UINT clip_monitor_ready(CliprdrClientContext *c, const CLIPRDR_MONITOR_READY *m)
{
	if (swl) { /* 頻道可能在別的執行緒：能力先回，格式清單交給主迴圈 */ }
	CLIPRDR_GENERAL_CAPABILITY_SET g = { 0 };
	CLIPRDR_CAPABILITIES caps = { 0 };
	g.capabilitySetType = CB_CAPSTYPE_GENERAL;
	g.capabilitySetLength = CB_CAPSTYPE_GENERAL_LEN;
	g.version = CB_CAPS_VERSION_2;
	g.generalFlags = CB_USE_LONG_FORMAT_NAMES;
	caps.cCapabilitiesSets = 1;
	caps.capabilitySets = (CLIPRDR_CAPABILITY_SET *)&g;
	c->ClientCapabilities(c, &caps);
	if (swl) { pthread_mutex_lock(&cq_mx); cq_formats = 1; pthread_mutex_unlock(&cq_mx); cq_poke(); }
	else clip_send_formats();
	return CHANNEL_RC_OK;
}

static UINT clip_server_caps(CliprdrClientContext *c, const CLIPRDR_CAPABILITIES *caps) { return CHANNEL_RC_OK; }
static UINT clip_server_list_response(CliprdrClientContext *c, const CLIPRDR_FORMAT_LIST_RESPONSE *r) { return CHANNEL_RC_OK; }

/* 遠端有新東西：先回應，再把文字抓過來（之後有程式貼上時才不用等） */
static UINT clip_server_formats(CliprdrClientContext *c, const CLIPRDR_FORMAT_LIST *fl)
{
	unsigned want = 0;
	for (UINT32 i = 0; i < fl->numFormats; i++) {
		if (fl->formats[i].formatId == CF_UNICODETEXT) want = CF_UNICODETEXT;
		else if (fl->formats[i].formatId == CF_TEXT && !want) want = CF_TEXT;
	}
	CLIPRDR_FORMAT_LIST_RESPONSE resp = { 0 };
	CB_HDR(resp).msgType = CB_FORMAT_LIST_RESPONSE;
	CB_HDR(resp).msgFlags = CB_RESPONSE_OK;
	c->ClientFormatListResponse(c, &resp);
	if (want) {
		CLIPRDR_FORMAT_DATA_REQUEST rq = { 0 };
		CB_HDR(rq).msgType = CB_FORMAT_DATA_REQUEST;
		rq.requestedFormatId = want;
		c->ClientFormatDataRequest(c, &rq);
	}
	return CHANNEL_RC_OK;
}

static UINT clip_server_data_response(CliprdrClientContext *c, const CLIPRDR_FORMAT_DATA_RESPONSE *r)
{
	if (CB_HDR(*r).msgFlags & CB_RESPONSE_FAIL) return CHANNEL_RC_OK;
	free(clip_text);
	size_t n = CB_HDR(*r).dataLen;
	const unsigned char *d = r->requestedFormatData;
	if (n > 1 && d[n - 1] == 0 && d[n - 2] == 0) clip_text = utf16le_to_utf8(d, n);   /* CF_UNICODETEXT */
	else {
		clip_text = malloc(n + 1);
		memcpy(clip_text, d, n);
		clip_text[n] = 0;
	}
	own_clip = 1;
	if (swl) {   /* 放上 Wayland 剪貼簿要在主執行緒（而且要在按鍵或按滑鼠之後：用最近一次的序號） */
		pthread_mutex_lock(&cq_mx);
		free(cq_text);
		cq_text = strdup(clip_text);
		pthread_mutex_unlock(&cq_mx);
		cq_poke();
		return CHANNEL_RC_OK;
	}
	XSetSelectionOwner(dpy, a_clipboard, swin, CurrentTime);
	return CHANNEL_RC_OK;
}

static void clip_send_data(const unsigned char *data, size_t n)
{
	CLIPRDR_FORMAT_DATA_RESPONSE resp = { 0 };
	CB_HDR(resp).msgType = CB_FORMAT_DATA_RESPONSE;
	CB_HDR(resp).msgFlags = data ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
	CB_HDR(resp).dataLen = (UINT32)n;
	resp.requestedFormatData = data;
	if (R && R->clip) R->clip->ClientFormatDataResponse(R->clip, &resp);
	clip_pending = 0;
}

/* 遠端要我們的剪貼簿：向 X 要內容，SelectionNotify 回來再送 */
static UINT clip_server_data_request(CliprdrClientContext *c, const CLIPRDR_FORMAT_DATA_REQUEST *rq)
{
	clip_req_fmt = (int)rq->requestedFormatId;
	clip_pending = 1;
	clip_deadline = pm_now_ms() + 3000;
	if (swl) { pthread_mutex_lock(&cq_mx); cq_request = 1; pthread_mutex_unlock(&cq_mx); cq_poke(); return CHANNEL_RC_OK; }
	XConvertSelection(dpy, a_clipboard, a_utf8, a_sel_prop, swin, CurrentTime);
	return CHANNEL_RC_OK;
}

static void clip_init(Rdp *r, CliprdrClientContext *c)
{
	r->clip = c;
	c->custom = r;
	c->MonitorReady = clip_monitor_ready;
	c->ServerCapabilities = clip_server_caps;
	c->ServerFormatList = clip_server_formats;
	c->ServerFormatListResponse = clip_server_list_response;
	c->ServerFormatDataRequest = clip_server_data_request;
	c->ServerFormatDataResponse = clip_server_data_response;
}

/* 原生：主迴圈處理頻道（可能是別的執行緒）留下的剪貼簿工作 */
static void clip_run_queue(void)
{
	int f, rq;
	char *t;
	pthread_mutex_lock(&cq_mx);
	f = cq_formats; cq_formats = 0;
	rq = cq_request; cq_request = 0;
	t = cq_text; cq_text = NULL;
	pthread_mutex_unlock(&cq_mx);
	if (t) { free(cq_last); cq_last = t; pmwl_clip_set(t); cq_retry = 1; }   /* 還沒有輸入（序號太舊）時 compositor 會忽略：下一次按鍵或按滑鼠再放一次 */
	if (f) clip_send_formats();
	if (rq) {
		char *txt = pmwl_clip_get();
		if (!txt) { clip_send_data(NULL, 0); return; }
		if (clip_req_fmt == CF_UNICODETEXT) {
			size_t len;
			unsigned char *u = utf8_to_utf16le(txt, &len);
			clip_send_data(u, len);
			free(u);
		} else clip_send_data((unsigned char *)txt, strlen(txt) + 1);
		free(txt);
	}
}

static void on_selection_notify(XSelectionEvent *e)
{
	if (!clip_pending) return;
	if (e->property == None) { clip_send_data(NULL, 0); return; }
	Atom type;
	int fmt;
	unsigned long n, left;
	unsigned char *data = NULL;
	if (XGetWindowProperty(dpy, swin, a_sel_prop, 0, 1 << 22, True, AnyPropertyType, &type, &fmt, &n, &left, &data) != Success || !data) {
		clip_send_data(NULL, 0);
		return;
	}
	char *text = malloc(n + 1);
	memcpy(text, data, n);
	text[n] = 0;
	XFree(data);
	if (clip_req_fmt == CF_UNICODETEXT) {
		size_t len;
		unsigned char *u = utf8_to_utf16le(text, &len);
		clip_send_data(u, len);
		free(u);
	} else
		clip_send_data((unsigned char *)text, strlen(text) + 1);
	free(text);
}

static void on_selection_request(XSelectionRequestEvent *rq)
{
	XSelectionEvent ev = { .type = SelectionNotify, .display = dpy, .requestor = rq->requestor, .selection = rq->selection,
	                       .target = rq->target, .property = None, .time = rq->time };
	Atom prop = rq->property ? rq->property : rq->target;
	if (clip_text && rq->target == a_targets) {
		Atom t[4] = { a_targets, a_utf8, a_text, XA_STRING };
		XChangeProperty(dpy, rq->requestor, prop, XA_ATOM, 32, PropModeReplace, (unsigned char *)t, 4);
		ev.property = prop;
	} else if (clip_text && (rq->target == a_utf8 || rq->target == a_text || rq->target == XA_STRING)) {
		XChangeProperty(dpy, rq->requestor, prop, rq->target == XA_STRING ? XA_STRING : a_utf8, 8, PropModeReplace,
		                (unsigned char *)clip_text, (int)strlen(clip_text));
		ev.property = prop;
	}
	XSendEvent(dpy, rq->requestor, False, 0, (XEvent *)&ev);
}

/* ------------------------------------------------------------------ */
/* 動態解析度（disp 頻道）                                                */
/* ------------------------------------------------------------------ */

static UINT disp_caps(DispClientContext *d, UINT32 maxmon, UINT32 maxw, UINT32 maxh)
{
	Rdp *r = d->custom;
	r->disp_ok = 1;
	r->disp_maxw = maxw;
	r->disp_maxh = maxh;
	resize_due = pm_now_ms() + 100;
	return CHANNEL_RC_OK;
}

static void disp_init(Rdp *r, DispClientContext *d)
{
	r->disp = d;
	d->custom = r;
	d->DisplayControlCaps = disp_caps;
}

/* 視窗大小穩定下來後，請伺服器把桌面改成視窗的大小 */
static void send_layout(void)
{
	resize_due = 0;
	if (!R || !R->disp || !R->disp_ok || !connected) return;
	if (H.size == SIZE_FIXED && !fullscreen) return;
	int w = ww & ~1, h = wh & ~1;
	w = CLAMP(w, 200, (int)(R->disp_maxw ? R->disp_maxw : 8192));
	h = CLAMP(h, 200, (int)(R->disp_maxh ? R->disp_maxh : 8192));
	if ((w == layout_w && h == layout_h) || (w == dw && h == dh)) return;
	long now = pm_now_ms();
	if (now - last_layout_ms < 500) { resize_due = last_layout_ms + 500; return; }
	DISPLAY_CONTROL_MONITOR_LAYOUT m = { 0 };
	m.Flags = DISPLAY_CONTROL_MONITOR_PRIMARY;
	m.Width = (UINT32)w;
	m.Height = (UINT32)h;
	m.Orientation = ORIENTATION_LANDSCAPE;
	m.PhysicalWidth = (UINT32)(w * 0.26);   /* 約 96 dpi */
	m.PhysicalHeight = (UINT32)(h * 0.26);
	m.DesktopScaleFactor = 100;
	m.DeviceScaleFactor = 100;
	if (R->disp->SendMonitorLayout(R->disp, 1, &m) == CHANNEL_RC_OK) { layout_w = w; layout_h = h; last_layout_ms = now; }
}

/* ------------------------------------------------------------------ */
/* 頻道                                                                 */
/* ------------------------------------------------------------------ */

static void on_channel_connected(void *ctx, EVARG ChannelConnectedEventArgs *e)
{
	Rdp *r = ctx;
	if (!strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME)) gdi_graphics_pipeline_init(RCTX(r)->gdi, (RdpgfxClientContext *)e->pInterface);
	else if (!strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME)) clip_init(r, (CliprdrClientContext *)e->pInterface);
	else if (!strcmp(e->name, DISP_DVC_CHANNEL_NAME)) disp_init(r, (DispClientContext *)e->pInterface);
}

static void on_channel_disconnected(void *ctx, EVARG ChannelDisconnectedEventArgs *e)
{
	Rdp *r = ctx;
	if (!strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME)) gdi_graphics_pipeline_uninit(RCTX(r)->gdi, (RdpgfxClientContext *)e->pInterface);
	else if (!strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME)) r->clip = NULL;
	else if (!strcmp(e->name, DISP_DVC_CHANNEL_NAME)) { r->disp = NULL; r->disp_ok = 0; }
}

/* ------------------------------------------------------------------ */
/* 連線前後                                                              */
/* ------------------------------------------------------------------ */

static BOOL cb_pre_connect(freerdp *in)
{
	rdpSettings *s = in->context->settings;
	freerdp_settings_set_uint32(s, FreeRDP_OsMajorType, OSMAJORTYPE_UNIX);
	freerdp_settings_set_uint32(s, FreeRDP_OsMinorType, OSMINORTYPE_NATIVE_XSERVER);
	PubSub_SubscribeChannelConnected(in->context->pubSub, on_channel_connected);
	PubSub_SubscribeChannelDisconnected(in->context->pubSub, on_channel_disconnected);
	return freerdp_client_load_addins(in->context->channels, s);
}

static BOOL cb_post_connect(freerdp *in)
{
	if (!gdi_init(in, PIXEL_FORMAT_BGRX32)) return FALSE;
	rdpUpdate *up = in->context->update;
	up->BeginPaint = cb_begin_paint;
	up->EndPaint = cb_end_paint;
	up->DesktopResize = cb_desktop_resize;
	rdpPointer p = { 0 };
	p.size = sizeof(PmPointer);
	p.New = ptr_new;
	p.Free = ptr_free;
	p.Set = ptr_set;
	p.SetNull = ptr_set_null;
	p.SetDefault = ptr_set_default;
	p.SetPosition = ptr_set_position;
	graphics_register_pointer(in->context->graphics, &p);
	make_surfaces();
	connected = 1;
	layout_w = dw; layout_h = dh;
	paint_all();
	FLUSH_X();
	wl_present(1);
	return TRUE;
}

static void cb_post_disconnect(freerdp *in)
{
	connected = 0;
	gdi_free(in);
}

static BOOL cb_client_new(freerdp *in, rdpContext *c)
{
	in->PreConnect = cb_pre_connect;
	in->PostConnect = cb_post_connect;
	in->PostDisconnect = cb_post_disconnect;
	in->VerifyCertificateEx = cb_verify_cert;
	in->LogonErrorInfo = cb_logon_error;
#if FREERDP_VERSION_MAJOR >= 3
	in->VerifyChangedCertificateEx = cb_verify_changed;
	in->AuthenticateEx = cb_authenticate_ex;
#else
	in->Authenticate = cb_authenticate;
#endif
	return TRUE;
}

static void cb_client_free(freerdp *in, rdpContext *c) {}

/* ------------------------------------------------------------------ */
/* 鍵盤：X keycode → RDP 掃描碼（用 XKB 的按鍵名稱，不管鍵盤配置）           */
/* ------------------------------------------------------------------ */

#define EXT 0x100
static const struct { const char *n; unsigned sc; } keynames[] = {
	{ "ESC", 0x01 }, { "AE01", 0x02 }, { "AE02", 0x03 }, { "AE03", 0x04 }, { "AE04", 0x05 }, { "AE05", 0x06 },
	{ "AE06", 0x07 }, { "AE07", 0x08 }, { "AE08", 0x09 }, { "AE09", 0x0a }, { "AE10", 0x0b }, { "AE11", 0x0c },
	{ "AE12", 0x0d }, { "BKSP", 0x0e }, { "TAB", 0x0f }, { "AD01", 0x10 }, { "AD02", 0x11 }, { "AD03", 0x12 },
	{ "AD04", 0x13 }, { "AD05", 0x14 }, { "AD06", 0x15 }, { "AD07", 0x16 }, { "AD08", 0x17 }, { "AD09", 0x18 },
	{ "AD10", 0x19 }, { "AD11", 0x1a }, { "AD12", 0x1b }, { "RTRN", 0x1c }, { "LCTL", 0x1d }, { "AC01", 0x1e },
	{ "AC02", 0x1f }, { "AC03", 0x20 }, { "AC04", 0x21 }, { "AC05", 0x22 }, { "AC06", 0x23 }, { "AC07", 0x24 },
	{ "AC08", 0x25 }, { "AC09", 0x26 }, { "AC10", 0x27 }, { "AC11", 0x28 }, { "TLDE", 0x29 }, { "LFSH", 0x2a },
	{ "BKSL", 0x2b }, { "AC12", 0x2b }, { "AB01", 0x2c }, { "AB02", 0x2d }, { "AB03", 0x2e }, { "AB04", 0x2f },
	{ "AB05", 0x30 }, { "AB06", 0x31 }, { "AB07", 0x32 }, { "AB08", 0x33 }, { "AB09", 0x34 }, { "AB10", 0x35 },
	{ "RTSH", 0x36 }, { "KPMU", 0x37 }, { "LALT", 0x38 }, { "SPCE", 0x39 }, { "CAPS", 0x3a }, { "FK01", 0x3b },
	{ "FK02", 0x3c }, { "FK03", 0x3d }, { "FK04", 0x3e }, { "FK05", 0x3f }, { "FK06", 0x40 }, { "FK07", 0x41 },
	{ "FK08", 0x42 }, { "FK09", 0x43 }, { "FK10", 0x44 }, { "NMLK", 0x45 }, { "SCLK", 0x46 }, { "KP7", 0x47 },
	{ "KP8", 0x48 }, { "KP9", 0x49 }, { "KPSU", 0x4a }, { "KP4", 0x4b }, { "KP5", 0x4c }, { "KP6", 0x4d },
	{ "KPAD", 0x4e }, { "KP1", 0x4f }, { "KP2", 0x50 }, { "KP3", 0x51 }, { "KP0", 0x52 }, { "KPDL", 0x53 },
	{ "LSGT", 0x56 }, { "FK11", 0x57 }, { "FK12", 0x58 }, { "KPEQ", 0x59 }, { "FK13", 0x64 }, { "FK14", 0x65 },
	{ "FK15", 0x66 }, { "FK16", 0x67 }, { "FK17", 0x68 }, { "FK18", 0x69 }, { "FK19", 0x6a }, { "FK20", 0x6b },
	{ "FK21", 0x6c }, { "FK22", 0x6d }, { "FK23", 0x6e }, { "FK24", 0x76 }, { "HKTG", 0x70 }, { "HJCV", 0x71 },
	{ "HNGL", 0x72 }, { "AB11", 0x73 }, { "HENK", 0x79 }, { "MUHE", 0x7b }, { "AE13", 0x7d }, { "KPPT", 0x7e },
	{ "KPEN", 0x1c | EXT }, { "RCTL", 0x1d | EXT }, { "KPDV", 0x35 | EXT }, { "PRSC", 0x37 | EXT }, { "SYRQ", 0x37 | EXT },
	{ "RALT", 0x38 | EXT }, { "ALGR", 0x38 | EXT }, { "LVL3", 0x38 | EXT }, { "HOME", 0x47 | EXT }, { "UP", 0x48 | EXT },
	{ "PGUP", 0x49 | EXT }, { "LEFT", 0x4b | EXT }, { "RGHT", 0x4d | EXT }, { "END", 0x4f | EXT }, { "DOWN", 0x50 | EXT },
	{ "PGDN", 0x51 | EXT }, { "INS", 0x52 | EXT }, { "DELE", 0x53 | EXT }, { "LWIN", 0x5b | EXT }, { "LMTA", 0x5b | EXT },
	{ "RWIN", 0x5c | EXT }, { "RMTA", 0x5c | EXT }, { "COMP", 0x5d | EXT }, { "MENU", 0x5d | EXT }, { "MUTE", 0x20 | EXT },
	{ "VOL-", 0x2e | EXT }, { "VOL+", 0x30 | EXT }, { "POWR", 0x5e | EXT }, { "SLEP", 0x5f | EXT }, { "WAKE", 0x63 | EXT },
	{ "I166", 0x6a | EXT }, { "I167", 0x69 | EXT }, { "I171", 0x19 | EXT }, { "I172", 0x22 | EXT }, { "I173", 0x10 | EXT },
	{ "I174", 0x24 | EXT }, { "I180", 0x32 | EXT }, { "I164", 0x66 | EXT }, { "I225", 0x65 | EXT }, { "I163", 0x6c | EXT },
	{ "I148", 0x21 | EXT }, { "I152", 0x6b | EXT }, { "PAUS", 0xffff },
};

static void keymap_init(void)
{
	memset(keymap, 0, sizeof keymap);
	if (swl) {   /* 原生：PMW_KEY 帶 evdev 按鍵碼（xkb 的 keycode＝evdev＋8），直接換成掃描碼，不管鍵盤配置 */
		for (unsigned code = 1; code < 248; code++) keymap[code + 8] = pmwl_scancode(code);
		return;
	}
	XkbDescPtr xkb = XkbGetMap(dpy, 0, XkbUseCoreKbd);
	if (xkb && XkbGetNames(dpy, XkbKeyNamesMask, xkb) == Success && xkb->names && xkb->names->keys) {
		for (int kc = xkb->min_key_code; kc <= xkb->max_key_code && kc < 256; kc++) {
			char n[XkbKeyNameLength + 1];
			memcpy(n, xkb->names->keys[kc].name, XkbKeyNameLength);
			n[XkbKeyNameLength] = 0;
			if (!n[0]) continue;
			for (size_t i = 0; i < LEN(keynames); i++)
				if (!strcmp(n, keynames[i].n)) { keymap[kc] = keynames[i].sc; break; }
		}
	}
	if (xkb) XkbFreeKeyboard(xkb, 0, True);
	/* 沒名字的按鍵：假設是 evdev（Linux 的按鍵碼 + 8），前 88 個跟 PC 掃描碼一樣 */
	for (int kc = 9; kc < 97; kc++)
		if (!keymap[kc]) keymap[kc] = (unsigned)(kc - 8);
	int detectable;
	XkbSetDetectableAutoRepeat(dpy, True, &detectable);
}

static void send_key(unsigned sc, int down)
{
	rdpInput *in = RCTX(R)->input;
	if (sc == 0xffff) { if (down) freerdp_input_send_keyboard_pause_event(in); return; }
	KEY_EV(in, down, sc);
}

static void release_all_keys(void)
{
	for (int kc = 0; kc < 256; kc++)
		if (pressed[kc]) { pressed[kc] = 0; if (connected) send_key(keymap[kc], 0); }
}
static void release_all_keys_fwd(void) { release_all_keys(); }

/* 把 Caps／Num／Scroll Lock 的狀態告訴遠端（切回視窗時） */
static void sync_locks(void)
{
	if (!connected) return;
	UINT32 f = 0;
	if (swl) {   /* Wayland 沒有查鎖定鍵狀態的 API：用最近一次事件的修飾鍵（Caps＝LockMask、Num＝Mod2Mask；Scroll Lock 不知道） */
		if (last_mods & LockMask) f |= KBD_SYNC_CAPS_LOCK;
		if (last_mods & Mod2Mask) f |= KBD_SYNC_NUM_LOCK;
		freerdp_input_send_synchronize_event(RCTX(R)->input, f);
		return;
	}
	XkbStateRec st;
	if (XkbGetState(dpy, XkbUseCoreKbd, &st) != Success) return;
	unsigned num = XkbKeysymToModifiers(dpy, XK_Num_Lock), scroll = XkbKeysymToModifiers(dpy, XK_Scroll_Lock);
	if (st.locked_mods & LockMask) f |= KBD_SYNC_CAPS_LOCK;
	if (num && (st.locked_mods & num)) f |= KBD_SYNC_NUM_LOCK;
	if (scroll && (st.locked_mods & scroll)) f |= KBD_SYNC_SCROLL_LOCK;
	freerdp_input_send_synchronize_event(RCTX(R)->input, f);
}

static void send_cad(void)
{
	if (!connected) return;
	send_key(0x1d, 1); send_key(0x38, 1); send_key(0x53 | EXT, 1);
	send_key(0x53 | EXT, 0); send_key(0x38, 0); send_key(0x1d, 0);
}

/* ------------------------------------------------------------------ */
/* 全螢幕與工具列                                                         */
/* ------------------------------------------------------------------ */

static long fs_toggled;

/* 全螢幕時系統快捷鍵（Alt+Tab、Super…）要交給遠端：X 用 XGrabKeyboard，Wayland 用 keyboard-shortcuts-inhibit */
static void grab_keys(int on)
{
	if (swl) { pmwl_shortcuts_inhibit(swl, on); pmwl_idle_inhibit(swl, on); }
	else if (on) XGrabKeyboard(dpy, swin, True, GrabModeAsync, GrabModeAsync, CurrentTime);
	else XUngrabKeyboard(dpy, CurrentTime);
}

static void set_fullscreen(int on)
{
	if (swl) { pmwl_fullscreen(swl, on, -1); fs_toggled = pm_now_ms(); }
	else {
		XEvent e = { 0 };
		e.xclient.type = ClientMessage;
		e.xclient.window = swin;
		e.xclient.message_type = a_netstate;
		e.xclient.format = 32;
		e.xclient.data.l[0] = on ? 1 : 0;
		e.xclient.data.l[1] = (long)a_netfull;
		e.xclient.data.l[3] = 1;
		XSendEvent(dpy, pm_root, False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
	}
	fullscreen = on;
	grab_keys(on);
	if (!on) tb_visible = 0;
	tb_hide_at = 0;
}

static const char *tb_labels[TB_N] = { N_("視窗"), "Ctrl+Alt+Del", N_("中斷連線") };

static void tb_layout(void)
{
	tb_h = 36;
	tb_w = 20;
	cairo_t *cr = cairo_create(xsurf);
	pm_font(cr, 13, 0);
	for (int i = 0; i < TB_N; i++) tb_w += (int)pm_textw(cr, i == 0 && !fullscreen ? _("全螢幕") : _(tb_labels[i])) + 28;
	cairo_destroy(cr);
	tb_x = (ww - tb_w) / 2;
	tb_y = 0;
}

static void tb_draw(void)
{
	if (!xsurf) return;
	tb_layout();
	cairo_t *cr = cairo_create(xsurf);
	pm_rrect(cr, tb_x, tb_y - 10, tb_w, tb_h + 10, 10, 10);
	cairo_set_source_rgba(cr, 0.12, 0.12, 0.14, 0.92);
	cairo_fill(cr);
	pm_font(cr, 13, 0);
	double x = tb_x + 10;
	for (int i = 0; i < TB_N; i++) {
		const char *l = i == 0 && !fullscreen ? _("全螢幕") : _(tb_labels[i]);
		double w = pm_textw(cr, l) + 28;
		if (tb_hover == i) {
			pm_rrect(cr, x + 2, tb_y + 4, w - 4, tb_h - 8, 7, 7);
			cairo_set_source_rgba(cr, 1, 1, 1, 0.18);
			cairo_fill(cr);
		}
		cairo_set_source_rgb(cr, 0.95, 0.95, 0.96);
		pm_text(cr, x + 14, tb_y + tb_h / 2.0, l);
		x += w;
	}
	cairo_destroy(cr);
	cairo_surface_flush(xsurf);
}

static void tb_set(int on)
{
	if (tb_visible == on) return;
	tb_visible = on;
	if (on) { tb_hover = -1; tb_draw(); }
	else {
		/* 把工具列底下的畫面補回來 */
		int x0 = (int)((tb_x - ox) / sc) - 1, y0 = 0, w0 = (int)(tb_w / sc) + 3, h0 = (int)((tb_h + 2) / sc) + 2;
		cairo_t *cr = cairo_create(xsurf);
		cairo_set_source_rgb(cr, 0, 0, 0);
		cairo_rectangle(cr, tb_x, tb_y, tb_w, tb_h + 1);
		cairo_fill(cr);
		cairo_destroy(cr);
		paint_rect(x0, y0, w0, h0);
	}
	FLUSH_X();
}

static int tb_hit(int x, int y)
{
	if (!tb_visible || y < tb_y || y >= tb_y + tb_h || x < tb_x || x >= tb_x + tb_w) return -1;
	cairo_t *cr = cairo_create(xsurf);
	pm_font(cr, 13, 0);
	double bx = tb_x + 10;
	int hit = -1;
	for (int i = 0; i < TB_N; i++) {
		double w = pm_textw(cr, i == 0 && !fullscreen ? _("全螢幕") : _(tb_labels[i])) + 28;
		if (x >= bx && x < bx + w) { hit = i; break; }
		bx += w;
	}
	cairo_destroy(cr);
	return hit;
}

static void tb_action(int i)
{
	if (i == 0) set_fullscreen(!fullscreen);
	else if (i == 1) send_cad();
	else if (i == 2) quit_req = 1;
	tb_set(0);
}

/* ------------------------------------------------------------------ */
/* X 事件                                                                */
/* ------------------------------------------------------------------ */

/* 原生：xsurf（記憶體影像，所有繪圖都畫在這裡）整張送給 compositor。上一張還沒顯示出去（frame callback 還沒回來）就先等，
 * 畫面更新很密的時候一次送最新的，不堆積；force＝不等（連線中、對話框之後） */
static void wl_present(int force)
{
	if (!swl || !wl_dirty || !xsurf) return;
	if (!force && pmwl_frame_wait(swl)) return;
	int w, h;
	cairo_t *cr = pmwl_begin(swl, &w, &h);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgb(cr, 0, 0, 0);
	cairo_paint(cr);
	cairo_set_source_surface(cr, xsurf, 0, 0);
	cairo_paint(cr);
	pmwl_frame_request(swl);
	pmwl_end(swl, cr);
	wl_dirty = 0;
}

static void to_remote(int x, int y, UINT16 *rx, UINT16 *ry)
{
	int X = (int)((x - ox) / sc), Y = (int)((y - oy) / sc);
	*rx = (UINT16)CLAMP(X, 0, MAX(dw - 1, 0));
	*ry = (UINT16)CLAMP(Y, 0, MAX(dh - 1, 0));
}

static void mouse(unsigned flags, int x, int y)
{
	if (!connected) return;
	UINT16 rx, ry;
	to_remote(x, y, &rx, &ry);
	freerdp_input_send_mouse_event(RCTX(R)->input, (UINT16)flags, rx, ry);
}

static void on_button(XButtonEvent *e, int down)
{
	last_mods = e->state;
	int hit = tb_hit(e->x, e->y);
	if (tb_visible && hit >= 0) { if (!down) tb_action(hit); return; }
	if (tb_visible && e->y < tb_y + tb_h && e->x >= tb_x && e->x < tb_x + tb_w) return;
	if (pending_motion) { pending_motion = 0; mouse(PTR_FLAGS_MOVE, pm_x, pm_y); }
	unsigned f = down ? PTR_FLAGS_DOWN : 0;
	switch (e->button) {
	case Button1: mouse(f | PTR_FLAGS_BUTTON1, e->x, e->y); break;
	case Button2: mouse(f | PTR_FLAGS_BUTTON3, e->x, e->y); break;
	case Button3: mouse(f | PTR_FLAGS_BUTTON2, e->x, e->y); break;
	case Button4: if (down) mouse(PTR_FLAGS_WHEEL | 0x78, e->x, e->y); break;
	case Button5: if (down) mouse(PTR_FLAGS_WHEEL | PTR_FLAGS_WHEEL_NEGATIVE | 0x88, e->x, e->y); break;
	case 6: if (down) mouse(PTR_FLAGS_HWHEEL | PTR_FLAGS_WHEEL_NEGATIVE | 0x88, e->x, e->y); break;
	case 7: if (down) mouse(PTR_FLAGS_HWHEEL | 0x78, e->x, e->y); break;
	case 8: case 9:
		if (connected) {
			UINT16 rx, ry;
			to_remote(e->x, e->y, &rx, &ry);
			freerdp_input_send_extended_mouse_event(RCTX(R)->input, (UINT16)((down ? PTR_XFLAGS_DOWN : 0) | (e->button == 8 ? PTR_XFLAGS_BUTTON1 : PTR_XFLAGS_BUTTON2)), rx, ry);
		}
		break;
	}
}

static void on_motion(XMotionEvent *e)
{
	long now = pm_now_ms();
	if (fullscreen) {
		if (e->y <= 0 && !tb_visible) { if (!tb_show_at) tb_show_at = now + 350; }
		else tb_show_at = 0;
	}
	if (tb_visible) {
		int h = tb_hit(e->x, e->y);
		if (h != tb_hover) { tb_hover = h; tb_draw(); }
		if (e->y < tb_y + tb_h + 8 && e->x >= tb_x - 8 && e->x < tb_x + tb_w + 8) { tb_hide_at = 0; return; }
		if (!tb_hide_at) tb_hide_at = now + 1200;
	}
	pending_motion = 1;
	pm_x = e->x; pm_y = e->y;
}

static int keysym_unicode(KeySym ks)
{
	if (ks >= 0x20 && ks <= 0x7e) return (int)ks;
	if (ks >= 0xa0 && ks <= 0xff) return (int)ks;
	if ((ks & 0xff000000) == 0x01000000) return (int)(ks & 0xffffff);
	return 0;
}

static void on_key(XKeyEvent *e, int down)
{
	KeySym ks, ks0;
	if (pmwl_xkey(e, NULL, 0, &ks, &ks0) < 0) ks = XLookupKeysym(e, 0); else ks = ks0;
	last_mods = e->state;
	unsigned mods = e->state & (ControlMask | Mod1Mask);
	/* 本機的快捷鍵 */
	if (down && mods == (ControlMask | Mod1Mask)) {
		if (ks == XK_Return || ks == XK_KP_Enter) { release_all_keys(); set_fullscreen(!fullscreen); return; }
		if (ks == XK_End || ks == XK_KP_End) { release_all_keys(); send_cad(); return; }
		if (ks == XK_Home || ks == XK_KP_Home) { release_all_keys(); tb_set(1); tb_hide_at = pm_now_ms() + 3000; return; }
	}
	if (!connected) return;
	unsigned kc = e->keycode & 0xff, sc = keymap[kc];
	if (sc) {
		if (down && pressed[kc] && sc != 0xffff) { send_key(sc, 1); return; }   /* 自動重複 */
		pressed[kc] = (unsigned char)down;
		send_key(sc, down);
		return;
	}
	int u = keysym_unicode(ks);
	if (u) freerdp_input_send_unicode_keyboard_event(RCTX(R)->input, down ? 0 : KBD_FLAGS_RELEASE, (UINT16)u);
}

static void handle_x(XEvent *ev)
{
	switch (ev->type) {
	case Expose:
		if (swl) { wl_dirty = 1; break; }   /* xsurf 一直保著內容 */
		if (!connected) { if (!ev->xexpose.count) paint_all(); break; }
		paint_rect((int)((ev->xexpose.x - ox) / sc) - 1, (int)((ev->xexpose.y - oy) / sc) - 1,
		           (int)(ev->xexpose.width / sc) + 3, (int)(ev->xexpose.height / sc) + 3);
		break;
	case ConfigureNotify:
		if (ev->xconfigure.width != ww || ev->xconfigure.height != wh) {
			ww = ev->xconfigure.width; wh = ev->xconfigure.height;
			if (swl) xsurf_resize(); else cairo_xlib_surface_set_size(xsurf, ww, wh);
			layout();
			paint_all();
			if (H.size != SIZE_FIXED || fullscreen) resize_due = pm_now_ms() + 400;
		}
		break;
	case KeyPress: on_key(&ev->xkey, 1); break;
	case KeyRelease: on_key(&ev->xkey, 0); break;
	case ButtonPress: on_button(&ev->xbutton, 1); break;
	case ButtonRelease: on_button(&ev->xbutton, 0); break;
	case MotionNotify: on_motion(&ev->xmotion); break;
	case FocusIn: sync_locks(); break;
	case FocusOut: release_all_keys(); break;
	case LeaveNotify: tb_show_at = 0; break;
	case SelectionRequest: on_selection_request(&ev->xselectionrequest); break;
	case SelectionNotify: on_selection_notify(&ev->xselection); break;
	case SelectionClear: own_clip = 0; break;
	case ClientMessage:
		if ((Atom)ev->xclient.data.l[0] == a_sdelete) quit_req = 1;
		break;
	case MappingNotify:
		if (swl) break;
		XRefreshKeyboardMapping(&ev->xmapping);
		keymap_init();
		break;
	case PropertyNotify:
		if (ev->xproperty.window == swin && ev->xproperty.atom == a_netstate) {
			/* 視窗管理員改了全螢幕狀態（例如使用者用 WM 的快捷鍵） */
			Atom st[16];
			int n = pm_getatoms(swin, a_netstate, st, 16), on = 0;
			for (int i = 0; i < n; i++) if (st[i] == a_netfull) on = 1;
			if (on != fullscreen) {
				fullscreen = on;
				grab_keys(on);
				if (!on) tb_set(0);
			}
		}
		break;
	default:
		if (ev->type == xfixes_base + XFixesSelectionNotify) {
			XFixesSelectionNotifyEvent *fe = (XFixesSelectionNotifyEvent *)ev;
			if (fe->owner != swin) { own_clip = 0; clip_send_formats(); }
		}
	}
}

/* 原生 Wayland 的事件：大部分轉成 X 事件交給 handle_x；剪貼簿、全螢幕狀態、頻道執行緒的工作自己處理 */
static void handle_pe(const PmwEvent *pe)
{
	XEvent ev;
	switch (pe->type) {
	case PMW_FD:
		if (pe->x == cq_wake[0]) { char b[64]; while (read(cq_wake[0], b, sizeof b) > 0) {} clip_run_queue(); }
		return;
	case PMW_CLIP:
		if (!pmwl_clip_owned()) clip_send_formats();   /* 本機剪貼簿換了（或視窗拿到焦點）：告訴遠端 */
		return;
	case PMW_SIZE: {
		int fs = pmwl_is_fullscreen(swl);
		if (fs != fullscreen && pm_now_ms() - fs_toggled > 800) {   /* compositor 自己切換了全螢幕（使用者按了視窗的最大化鈕、快捷鍵） */
			fullscreen = fs;
			grab_keys(fs);
			if (!fs) tb_set(0);
		}
		break;
	}
	case PMW_MOTION: last_mods = pe->state; break;
	case PMW_DOWN: case PMW_KEY:
		if (cq_retry && cq_last && pmwl_clip_owned()) { pmwl_clip_set(cq_last); cq_retry = 0; }
		break;
	}
	if (pmwl_to_xevent(pe, &ev)) handle_x(&ev);
}

/* ------------------------------------------------------------------ */
/* 視窗與主迴圈                                                           */
/* ------------------------------------------------------------------ */

static void xsurf_resize(void)
{
	if (!swl) return;
	if (xsurf) cairo_surface_destroy(xsurf);
	xsurf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, MAX(ww, 1), MAX(wh, 1));
}

static void create_window_wl(void)
{
	a_sdelete = PMWL_XCLOSE;
	swl = pmwl_window("", "pomelo-remote", ww, wh, 320, 200, NULL);
	if (!swl) { fprintf(stderr, "pomelo-remote: %s\n", _("無法開啟 Wayland 視窗")); exit(1); }
	swin = PMWL_XID(swl);
	pmwl_want(swl, PMWL_IN_KEYUP);
	pmwl_size(swl, &ww, &wh);
	xsurf_resize();
	set_title();
	if (pipe(cq_wake) == 0) {
		fcntl(cq_wake[0], F_SETFL, O_NONBLOCK); fcntl(cq_wake[1], F_SETFL, O_NONBLOCK);
		fcntl(cq_wake[0], F_SETFD, FD_CLOEXEC); fcntl(cq_wake[1], F_SETFD, FD_CLOEXEC);
		pmwl_watch_fd(cq_wake[0]);
	}
	wl_dirty = 1;
}

static void create_window(void)
{
	if (!dpy) { create_window_wl(); return; }
	a_sdelete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
	a_clipboard = XInternAtom(dpy, "CLIPBOARD", False);
	a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
	a_targets = XInternAtom(dpy, "TARGETS", False);
	a_text = XInternAtom(dpy, "text/plain;charset=utf-8", False);
	a_sel_prop = XInternAtom(dpy, "POMELO_REMOTE_SEL", False);
	a_netname = XInternAtom(dpy, "_NET_WM_NAME", False);
	a_netstate = XInternAtom(dpy, "_NET_WM_STATE", False);
	a_netfull = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
	XSetWindowAttributes wa = { .background_pixel = 0x1c1c1e, .bit_gravity = NorthWestGravity, .backing_store = WhenMapped,
	                            .event_mask = ExposureMask | KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask |
	                                          PointerMotionMask | LeaveWindowMask | StructureNotifyMask | FocusChangeMask | PropertyChangeMask };
	swin = XCreateWindow(dpy, pm_root, 0, 0, ww, wh, 0, CopyFromParent, InputOutput, CopyFromParent,
	                     CWBackPixel | CWBitGravity | CWBackingStore | CWEventMask, &wa);
	XClassHint ch = { "pomelo-remote", "Pomelo-remote" };
	XSizeHints *sz = XAllocSizeHints();
	sz->flags = PMinSize;
	sz->min_width = 320; sz->min_height = 200;
	XWMHints wm = { .flags = InputHint, .input = True };
	XSetWMProperties(dpy, swin, NULL, NULL, NULL, 0, sz, &wm, &ch);
	XFree(sz);
	XSetWMProtocols(dpy, swin, &a_sdelete, 1);
	long pid = getpid();
	XChangeProperty(dpy, swin, XInternAtom(dpy, "_NET_WM_PID", False), XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&pid, 1);
	if (app_icon) {
		cairo_surface_t *is = app_icon(64);
		cairo_surface_flush(is);
		unsigned long *d = malloc((2 + 64 * 64) * sizeof(unsigned long));
		d[0] = 64; d[1] = 64;
		unsigned *px = (unsigned *)cairo_image_surface_get_data(is);
		for (int i = 0; i < 64 * 64; i++) d[2 + i] = px[i];
		XChangeProperty(dpy, swin, XInternAtom(dpy, "_NET_WM_ICON", False), XA_CARDINAL, 32, PropModeReplace, (unsigned char *)d, 2 + 64 * 64);
		free(d);
		cairo_surface_destroy(is);
	}
	set_title();
	int ev, er;
	if (XFixesQueryExtension(dpy, &ev, &er)) {
		xfixes_base = ev;
		XFixesSelectSelectionInput(dpy, swin, a_clipboard, XFixesSetSelectionOwnerNotifyMask);
	}
	xsurf = cairo_xlib_surface_create(dpy, swin, DefaultVisual(dpy, scr), ww, wh);
	XMapWindow(dpy, swin);
	XFlush(dpy);
}

static void apply_settings(rdpSettings *s, const char *user, const char *pass)
{
	char host[128];
	snprintf(host, sizeof host, "%s", H.host);
	unsigned port = 3389;
	char *colon = strrchr(host, ':');
	if (colon && !strchr(host, ']') && strchr(host, ':') == colon) { *colon = 0; port = (unsigned)atoi(colon + 1); }
	if (host[0] == '[' && host[strlen(host) - 1] == ']') { memmove(host, host + 1, strlen(host)); host[strlen(host) - 1] = 0; }
	freerdp_settings_set_string(s, FreeRDP_ServerHostname, host);
	freerdp_settings_set_uint32(s, FreeRDP_ServerPort, port);
	if (user && *user) freerdp_settings_set_string(s, FreeRDP_Username, user);
	if (pass && *pass) freerdp_settings_set_string(s, FreeRDP_Password, pass);
	if (H.domain[0]) freerdp_settings_set_string(s, FreeRDP_Domain, H.domain);
	freerdp_settings_set_uint32(s, FreeRDP_DesktopWidth, (UINT32)dw);
	freerdp_settings_set_uint32(s, FreeRDP_DesktopHeight, (UINT32)dh);
	freerdp_settings_set_uint32(s, FreeRDP_ColorDepth, (UINT32)(H.depth == 16 || H.depth == 24 ? H.depth : 32));
	freerdp_settings_set_bool(s, FreeRDP_SupportGraphicsPipeline, TRUE);
	freerdp_settings_set_bool(s, FreeRDP_RemoteFxCodec, TRUE);
	freerdp_settings_set_bool(s, FreeRDP_NSCodec, TRUE);
	freerdp_settings_set_bool(s, FreeRDP_GfxH264, FALSE);       /* 發行版的 FreeRDP 多半沒編進 H.264 */
	freerdp_settings_set_bool(s, FreeRDP_GfxAVC444, FALSE);
	freerdp_settings_set_bool(s, FreeRDP_FastPathInput, TRUE);
	freerdp_settings_set_bool(s, FreeRDP_RedirectClipboard, H.clip ? TRUE : FALSE);
	freerdp_settings_set_bool(s, FreeRDP_AudioPlayback, H.sound ? TRUE : FALSE);
	freerdp_settings_set_bool(s, FreeRDP_SupportDisplayControl, TRUE);
	freerdp_settings_set_bool(s, FreeRDP_DynamicResolutionUpdate, H.size != SIZE_FIXED);
	freerdp_settings_set_bool(s, FreeRDP_AutoLogonEnabled, TRUE);
	freerdp_settings_set_bool(s, FreeRDP_ConsoleSession, H.console ? TRUE : FALSE);
	freerdp_settings_set_bool(s, FreeRDP_AutoReconnectionEnabled, TRUE);

	/* 頻寬／網路品質：照 Windows「遠端桌面連線」的「體驗」頁籤同樣的想法，
	 * 頻寬越窄，桌布、視窗拖曳預覽、選單動畫、佈景主題、游標陰影這些跟著關掉。 */
	static const UINT32 bw_type[] = { CONNECTION_TYPE_AUTODETECT, CONNECTION_TYPE_MODEM, CONNECTION_TYPE_BROADBAND_LOW,
	                                  CONNECTION_TYPE_BROADBAND_HIGH, CONNECTION_TYPE_LAN };
	static const UINT32 bw_flags[] = {
		PERF_DISABLE_WALLPAPER | PERF_DISABLE_FULLWINDOWDRAG | PERF_DISABLE_MENUANIMATIONS | PERF_DISABLE_CURSOR_SHADOW |
		    PERF_ENABLE_FONT_SMOOTHING | PERF_ENABLE_DESKTOP_COMPOSITION,                                              /* 自動偵測 */
		PERF_DISABLE_WALLPAPER | PERF_DISABLE_FULLWINDOWDRAG | PERF_DISABLE_MENUANIMATIONS | PERF_DISABLE_THEMING |
		    PERF_DISABLE_CURSOR_SHADOW | PERF_DISABLE_CURSORSETTINGS,                                                  /* 數據機 */
		PERF_DISABLE_WALLPAPER | PERF_DISABLE_FULLWINDOWDRAG | PERF_DISABLE_MENUANIMATIONS | PERF_DISABLE_CURSOR_SHADOW, /* 中速寬頻 */
		PERF_DISABLE_WALLPAPER | PERF_ENABLE_FONT_SMOOTHING | PERF_ENABLE_DESKTOP_COMPOSITION,                         /* 高速寬頻 */
		PERF_ENABLE_FONT_SMOOTHING | PERF_ENABLE_DESKTOP_COMPOSITION,                                                  /* 區域網路：全開 */
	};
	int bw = CLAMP(H.bandwidth, 0, (int)LEN(bw_type) - 1);
	freerdp_settings_set_uint32(s, FreeRDP_ConnectionType, bw_type[bw]);
	freerdp_settings_set_uint32(s, FreeRDP_PerformanceFlags, bw_flags[bw]);
	freerdp_settings_set_bool(s, FreeRDP_NetworkAutoDetect, bw == BW_AUTO ? TRUE : FALSE);

	/* 裝置對應：把本機的資料夾／印表機分享給遠端電腦（跟 xfreerdp 的 /drive、/printer 走同一條解析路徑） */
	if (H.drive || H.printer) {
		char path[300], argbuf[340];
		const char *home = getenv("HOME");
		snprintf(path, sizeof path, "%s", H.drive_path[0] ? H.drive_path : (home ? home : "/"));
		char *dev_argv[3];
		int dev_argc = 0;
		dev_argv[dev_argc++] = (char *)"pomelo-remote";
		if (H.drive) { snprintf(argbuf, sizeof argbuf, "/drive:home,%s", path); dev_argv[dev_argc++] = argbuf; }
		if (H.printer) dev_argv[dev_argc++] = (char *)"/printer";
		freerdp_client_settings_parse_command_line_arguments(s, dev_argc, dev_argv, TRUE);
	}

	/* 頻道（剪貼簿、聲音、動態頻道）的資料在主迴圈處理，不開執行緒：回呼裡才能放心呼叫 Xlib */
#ifdef THREADING_FLAGS_DISABLE_THREADS
	freerdp_settings_set_uint32(s, FreeRDP_ThreadingFlags, THREADING_FLAGS_DISABLE_THREADS);
#endif
	char hn[64] = "pomelo";
	gethostname(hn, sizeof hn - 1);
	freerdp_settings_set_string(s, FreeRDP_ClientHostname, hn);
#if FREERDP_VERSION_MAJOR >= 3
	freerdp_settings_set_bool(s, FreeRDP_CertificateCallbackPreferPEM, FALSE);
#endif
}

/* 一次連線（含中斷後的重連）；回傳 1 = 使用者要重連 */
static int run_session(const char *user0, const char *pass0)
{
	RDP_CLIENT_ENTRY_POINTS ep = { 0 };
	ep.Version = RDP_CLIENT_INTERFACE_VERSION;
	ep.Size = sizeof ep;
	ep.ContextSize = sizeof(Rdp);
	ep.ClientNew = cb_client_new;
	ep.ClientFree = cb_client_free;
	rdpContext *ctx = freerdp_client_context_new(&ep);
	if (!ctx) { fprintf(stderr, "pomelo-remote: %s\n", _("FreeRDP 初始化失敗")); return 0; }
	R = (Rdp *)ctx;
	inst = ctx->instance;
	apply_settings(ctx->settings, user0, pass0);
	logon_err[0] = 0;
	connected = 0;
	paint_all();
	FLUSH_X();
	wl_present(1);

	int again = 0;
	if (!freerdp_connect(inst)) {
		UINT32 err = freerdp_get_last_error(ctx);
		if (getenv("POMELO_REMOTE_DEBUG")) fprintf(stderr, "connect failed err=0x%x %s\n", (unsigned)err, freerdp_get_last_error_string(err));
		if (err != FREERDP_ERROR_CONNECT_CANCELLED && err != FREERDP_ERROR_AUTHENTICATION_FAILED && err != FREERDP_ERROR_CONNECT_LOGON_FAILURE
		    && !quit_req) {
			dlg_add(_("電腦"), H.host);
			dlg_add(_("原因"), logon_err[0] ? logon_err : freerdp_get_last_error_string(err));
			dlg_btn[0] = _("再試一次"); dlg_btn[1] = _("關閉");
			dlg_nbtn = 2;
			again = dlg_run(_("無法連線"), 300) == 1;
		} else if (err == FREERDP_ERROR_AUTHENTICATION_FAILED || err == FREERDP_ERROR_CONNECT_LOGON_FAILURE) {
			dlg_add(_("帳號或密碼不對。"), NULL);
			dlg_add(_("電腦"), H.host);
			dlg_btn[0] = _("再試一次"); dlg_btn[1] = _("關閉");
			dlg_nbtn = 2;
			if (dlg_run(_("登入失敗"), 300) == 1) { secret_forget(H.host, H.user); again = 2; }
		}
		freerdp_client_context_free(ctx);
		R = NULL; inst = NULL;
		return again;
	}
	/* 連線中視窗靠 backing store 保住「正在連線」的字（那時沒有在處理事件）；連上後自己重畫，關掉它
	 * （Xvfb 上開著 backing store 時 cairo 畫的更新不會顯示出來） */
	XSetWindowAttributes bs = { .backing_store = NotUseful };
	if (dpy) XChangeWindowAttributes(dpy, swin, CWBackingStore, &bs);
	/* 連線完成前（gdi 還沒建好時）送來的畫面會漏掉：請伺服器把整個桌面重送一次 */
	rdpUpdate *up = RCTX(R)->update;
	if (up && up->RefreshRect) {
		RECTANGLE_16 all = { 0, 0, (UINT16)dw, (UINT16)dh };
		up->RefreshRect(RCTX(R), 1, &all);
	}
	if (want_full) { set_fullscreen(1); want_full = 0; }
	sync_locks();
	if (pending_pass[0]) {
		if (fork() == 0) {
			if (dpy) close(ConnectionNumber(dpy));
			secret_store(H.host, H.user, pending_pass);
			_exit(0);
		}
		memset(pending_pass, 0, sizeof pending_pass);
	}

	HANDLE handles[64];
	handles[0] = CreateFileDescriptorEvent(NULL, FALSE, FALSE, dpy ? ConnectionNumber(dpy) : pmwl_fd(), WINPR_FD_READ);
	while (!quit_req) {
		DWORD n = freerdp_get_event_handles(ctx, &handles[1], 63);
		if (!n) break;
		long now = pm_now_ms(), wake = 0;
		long cands[] = { resize_due, tb_show_at, tb_hide_at, clip_pending ? clip_deadline : 0, full_due };
		for (size_t i = 0; i < LEN(cands); i++) if (cands[i] && (!wake || cands[i] < wake)) wake = cands[i];
		DWORD tmo = wake ? (DWORD)MAX(1, MIN(wake - now, 1000)) : 1000;
		if (pending_motion) tmo = MIN(tmo, 8);
		if (swl && wl_dirty) tmo = MIN(tmo, 16);   /* 等 frame callback（逾時了就直接送） */
		WaitForMultipleObjects(n + 1, handles, FALSE, tmo);
		while (dpy && XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			handle_x(&ev);
		}
		if (swl) {
			PmwEvent pe;
			while (pmwl_next(&pe, 0)) handle_pe(&pe);
		}
		if (pending_motion) { pending_motion = 0; mouse(PTR_FLAGS_MOVE, pm_x, pm_y); }
		if (!freerdp_check_event_handles(ctx)) break;
		if (SHALL_DISCONNECT(inst)) break;
		now = pm_now_ms();
		if (resize_due && now >= resize_due) send_layout();
		if (full_due && now >= full_due) { full_due = 0; paint_all(); FLUSH_X(); }
		wl_present(0);
		if (tb_show_at && now >= tb_show_at) { tb_show_at = 0; tb_set(1); }
		if (tb_hide_at && now >= tb_hide_at) { tb_hide_at = 0; tb_set(0); }
		if (clip_pending && now >= clip_deadline) clip_send_data(NULL, 0);
	}
	CloseHandle(handles[0]);
	UINT32 err = freerdp_get_last_error(ctx);
	int ultimatum = freerdp_get_disconnect_ultimatum(ctx);
	freerdp_disconnect(inst);
	if (fullscreen) set_fullscreen(0);
	bs.backing_store = WhenMapped;
	if (dpy) XChangeWindowAttributes(dpy, swin, CWBackingStore, &bs);
	paint_all();
	FLUSH_X();
	wl_present(1);
	if (!quit_req) {
		const char *why = logon_err[0] ? logon_err : err ? freerdp_get_last_error_string(err) : NULL;
		if (ultimatum == Disconnect_Ultimatum_user_requested) why = _("你在遠端登出或中斷了連線");
		else if (ultimatum == Disconnect_Ultimatum_provider_initiated) why = _("伺服器結束了這個工作階段（可能有人從別的地方登入）");
		if (!why) why = _("網路中斷，或伺服器關閉了連線");
		dlg_add(_("電腦"), H.host);
		dlg_add(_("原因"), why);
		dlg_btn[0] = _("重新連線"); dlg_btn[1] = _("關閉");
		dlg_nbtn = 2;
		again = dlg_run(_("連線已中斷"), 300) == 1;
	}
	freerdp_client_context_free(ctx);
	R = NULL; inst = NULL;
	return again;
}

/* 進入點：H 已填好 */
static int session_main(cairo_surface_t *(*icon)(int))
{
	app_icon = icon;
	/* Wayland 工作階段（POMELO_BACKEND=x11 可強制走 X）：原生視窗，不開 X 連線 */
	int native = pmwl_connect();
	if (!native) XInitThreads();   /* FreeRDP 2 的頻道有自己的執行緒，回呼裡會碰到 Xlib */
	struct sigaction sa = { .sa_handler = SIG_IGN, .sa_flags = SA_NOCLDWAIT };
	sigaction(SIGCHLD, &sa, NULL);   /* 存密碼的子行程結束時自動回收 */
	if (native) pm_ui_native = 1;
	else if (!(dpy = XOpenDisplay(NULL))) { fprintf(stderr, "pomelo-remote: %s\n", _("無法開啟 X display")); return 1; }
	pm_conf_load();
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), pm_conf_num("appearance.font_size", 13),
	        pm_conf_int("appearance.dark", 0), pm_conf_get("appearance.icon_theme", "Yaru"));
	pm_set_theme(pm_conf_int("appearance.dark", 0), (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16));
	Rect mon = { 0, 0, 1280, 720 };
	if (native) { Rect o[8]; if (pmwl_outputs(o, 8) > 0) mon = o[0]; }
	else { pm_update_monitors(); int m = pm_pointer_mon(); mon = mons[m < 0 ? 0 : m]; }
	if (mon.w < 200 || mon.h < 200) { mon.w = sw; mon.h = sh; }
	if (H.size == SIZE_FIXED && H.w >= 200 && H.h >= 200) { dw = H.w; dh = H.h; }
	else if (H.size == SIZE_FULL) { dw = mon.w; dh = mon.h; want_full = 1; }
	else { dw = (int)(mon.w * 0.85) & ~1; dh = (int)(mon.h * 0.85) & ~1; }
	ww = MIN(dw, mon.w); wh = MIN(dh, mon.h);
	create_window();
	keymap_init();

	char *user = H.user[0] ? strdup(H.user) : NULL;
	char *pass = secret_lookup(H.host, H.user);
	int r;
	while ((r = run_session(user, pass)) > 0 && !quit_req) {
		if (r == 2) { free(pass); pass = NULL; }   /* 密碼錯：下次重新問 */
	}
	free(user);
	free(pass);
	return 0;
}
