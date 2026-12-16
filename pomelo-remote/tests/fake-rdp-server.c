/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fake-rdp-server.c — 測試用的最小 RDP 伺服器（FreeRDP 3 的 server API），給 pomelo-remote 的端到端測試用。
 * 沒有真的 Windows 主機時，用它驗證：畫面顯示、縮放、鍵盤（掃描碼）與滑鼠回報、游標圖、剪貼簿。
 *
 * 用法：fake-rdp-server 埠 憑證.pem 金鑰.pem 記錄檔 [剪貼簿文字]
 * 畫面：深色背景＋網格，滑鼠位置畫一個紅色方塊，最近的事件列在左上角；伺服器的游標是一個黃色圓圈加十字（熱點在中心）。
 * 記錄檔每行一個事件：KEY 掃描碼 down|up、MOUSE 旗標 x y、CLIPFMT、CLIPDATA 文字…
 * 剪貼簿：連線後伺服器先宣告有一段文字（第 5 個參數），用戶端貼上會來要；用戶端宣告有文字時伺服器去要並記進記錄檔。
 * 只服務一個連線（連線結束就等下一個）。只能用在測試，沒有任何驗證。 */
#include <freerdp/freerdp.h>
#include <freerdp/listener.h>
#include <freerdp/peer.h>
#include <freerdp/input.h>
#include <freerdp/update.h>
#include <freerdp/settings.h>
#include <freerdp/crypto/certificate.h>
#include <freerdp/crypto/privatekey.h>
#include <freerdp/channels/wtsvc.h>
#include <freerdp/channels/channels.h>
#include <freerdp/channels/cliprdr.h>
#include <freerdp/server/cliprdr.h>
#include <winpr/synch.h>
#include <winpr/wtsapi.h>
#include <cairo.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>

typedef struct {
	rdpContext ctx;
	HANDLE vcm;
	CliprdrServerContext *clip;
} Peer;

static FILE *logf;
static const char *clip_text = "";
static int W = 1024, H = 768, mx = 100, my = 100, active;
static char lines[8][160];
static int nlines;
static cairo_surface_t *surf;
static freerdp_peer *cur;

static void note(const char *fmt, ...)
{
	char b[160];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	fprintf(logf, "%s\n", b);
	fflush(logf);
	if (nlines == 8) { memmove(lines[0], lines[1], sizeof lines[0] * 7); nlines = 7; }
	snprintf(lines[nlines++], sizeof lines[0], "%s", b);
}

static void send_frame(void)
{
	if (!active || !cur) return;
	rdpUpdate *up = cur->context->update;
	cairo_t *cr = cairo_create(surf);
	cairo_set_source_rgb(cr, 0.08, 0.12, 0.22);
	cairo_paint(cr);
	cairo_set_source_rgba(cr, 1, 1, 1, 0.12);
	for (int x = 0; x < W; x += 64) { cairo_rectangle(cr, x, 0, 1, H); cairo_fill(cr); }
	for (int y = 0; y < H; y += 64) { cairo_rectangle(cr, 0, y, W, 1); cairo_fill(cr); }
	/* 四個角落的色塊：確認縮放與位置 */
	cairo_set_source_rgb(cr, 1, 0.3, 0.3); cairo_rectangle(cr, 0, 0, 40, 40); cairo_fill(cr);
	cairo_set_source_rgb(cr, 0.3, 1, 0.3); cairo_rectangle(cr, W - 40, 0, 40, 40); cairo_fill(cr);
	cairo_set_source_rgb(cr, 0.3, 0.5, 1); cairo_rectangle(cr, 0, H - 40, 40, 40); cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 0.3); cairo_rectangle(cr, W - 40, H - 40, 40, 40); cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_select_font_face(cr, "monospace", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, 28);
	cairo_move_to(cr, 70, 70);
	char t[64];
	snprintf(t, sizeof t, "FAKE RDP %dx%d", W, H);
	cairo_show_text(cr, t);
	cairo_set_font_size(cr, 18);
	for (int i = 0; i < nlines; i++) { cairo_move_to(cr, 70, 110 + i * 26); cairo_show_text(cr, lines[i]); }
	cairo_set_source_rgb(cr, 1, 0.1, 0.1);
	cairo_rectangle(cr, mx - 8, my - 8, 16, 16);
	cairo_fill(cr);
	cairo_destroy(cr);
	cairo_surface_flush(surf);
	/* 逐條（64 行一條）送：未壓縮的 32 位元，由下往上 */
	const unsigned char *d = cairo_image_surface_get_data(surf);
	int st = cairo_image_surface_get_stride(surf);
	for (int y0 = 0; y0 < H; y0 += 64) {
		int h = H - y0 < 64 ? H - y0 : 64;
		unsigned char *buf = malloc((size_t)W * h * 4);
		for (int r = 0; r < h; r++) memcpy(buf + (size_t)(h - 1 - r) * W * 4, d + (size_t)(y0 + r) * st, (size_t)W * 4);
		SURFACE_BITS_COMMAND cmd = { 0 };
		cmd.cmdType = CMDTYPE_SET_SURFACE_BITS;
		cmd.skipCompression = TRUE;
		cmd.destLeft = 0; cmd.destTop = (UINT32)y0; cmd.destRight = (UINT32)W; cmd.destBottom = (UINT32)(y0 + h);
		cmd.bmp.bpp = 32;
		cmd.bmp.codecID = 0;
		cmd.bmp.width = (UINT16)W;
		cmd.bmp.height = (UINT16)h;
		cmd.bmp.bitmapDataLength = (UINT32)((size_t)W * h * 4);
		cmd.bmp.bitmapData = buf;
		up->SurfaceBits(up->context, &cmd);
		free(buf);
	}
}

static BOOL cb_key(rdpInput *in, UINT16 flags, UINT8 code)
{
	unsigned sc = code | ((flags & KBD_FLAGS_EXTENDED) ? 0x100 : 0);
	note("KEY 0x%x %s", sc, (flags & KBD_FLAGS_RELEASE) ? "up" : "down");
	send_frame();
	return TRUE;
}
static BOOL cb_unicode(rdpInput *in, UINT16 flags, UINT16 code) { note("UNICODE U+%04X %s", code, (flags & KBD_FLAGS_RELEASE) ? "up" : "down"); send_frame(); return TRUE; }
static BOOL cb_mouse(rdpInput *in, UINT16 flags, UINT16 x, UINT16 y)
{
	mx = x; my = y;
	if (flags & ~PTR_FLAGS_MOVE) note("MOUSE 0x%04x %d %d", flags, x, y);
	else { fprintf(logf, "MOVE %d %d\n", x, y); fflush(logf); }
	send_frame();
	return TRUE;
}
static BOOL cb_xmouse(rdpInput *in, UINT16 flags, UINT16 x, UINT16 y) { note("XMOUSE 0x%04x %d %d", flags, x, y); send_frame(); return TRUE; }
static BOOL cb_sync(rdpInput *in, UINT32 flags) { note("SYNC 0x%x", flags); return TRUE; }
static BOOL cb_focus(rdpInput *in, UINT32 flags) { return TRUE; }

static void send_pointer(void)
{
	rdpUpdate *up = cur->context->update;
	enum { PS = 32 };
	static unsigned char xorm[PS * PS * 4], andm[PS * 4];   /* AND 遮罩每行 32 位元（4 位元組） */
	memset(andm, 0, sizeof andm);
	for (int y = 0; y < PS; y++)
		for (int x = 0; x < PS; x++) {
			double d = (x - 15.5) * (x - 15.5) + (y - 15.5) * (y - 15.5);
			unsigned char *p = xorm + ((size_t)(PS - 1 - y) * PS + x) * 4;   /* 由下往上，BGRA */
			int cross = (x == 15 || x == 16 || y == 15 || y == 16);
			if (d < 14 * 14 && d > 11 * 11) { p[0] = 0; p[1] = 220; p[2] = 255; p[3] = 255; }       /* 黃色圈 */
			else if (cross && d < 11 * 11) { p[0] = 0; p[1] = 0; p[2] = 255; p[3] = 255; }           /* 紅十字 */
			else memset(p, 0, 4);
		}
	POINTER_NEW_UPDATE pn = { 0 };
	pn.xorBpp = 32;
	pn.colorPtrAttr.cacheIndex = 0;
	pn.colorPtrAttr.hotSpotX = 16; pn.colorPtrAttr.hotSpotY = 16;
	pn.colorPtrAttr.width = PS; pn.colorPtrAttr.height = PS;
	pn.colorPtrAttr.lengthAndMask = sizeof andm; pn.colorPtrAttr.lengthXorMask = sizeof xorm;
	pn.colorPtrAttr.xorMaskData = xorm; pn.colorPtrAttr.andMaskData = andm;
	up->pointer->PointerNew(up->context, &pn);
}

/* ---- 剪貼簿（cliprdr 伺服器端）---- */
static UINT clip_client_caps(CliprdrServerContext *c, const CLIPRDR_CAPABILITIES *caps) { return CHANNEL_RC_OK; }
static UINT clip_temp_dir(CliprdrServerContext *c, const CLIPRDR_TEMP_DIRECTORY *t) { return CHANNEL_RC_OK; }
static UINT clip_send_formats(CliprdrServerContext *c)
{
	CLIPRDR_FORMAT f = { CF_UNICODETEXT, NULL };
	CLIPRDR_FORMAT_LIST fl = { 0 };
	fl.common.msgType = CB_FORMAT_LIST;
	fl.numFormats = 1;
	fl.formats = &f;
	return c->ServerFormatList(c, &fl);
}
static UINT clip_client_formats(CliprdrServerContext *c, const CLIPRDR_FORMAT_LIST *fl)
{
	note("CLIPFMT %u 種格式", (unsigned)fl->numFormats);
	CLIPRDR_FORMAT_LIST_RESPONSE r = { 0 };
	r.common.msgType = CB_FORMAT_LIST_RESPONSE;
	r.common.msgFlags = CB_RESPONSE_OK;
	c->ServerFormatListResponse(c, &r);
	for (UINT32 i = 0; i < fl->numFormats; i++)
		if (fl->formats[i].formatId == CF_UNICODETEXT) {
			CLIPRDR_FORMAT_DATA_REQUEST rq = { 0 };
			rq.common.msgType = CB_FORMAT_DATA_REQUEST;
			rq.requestedFormatId = CF_UNICODETEXT;
			c->ServerFormatDataRequest(c, &rq);
			break;
		}
	return CHANNEL_RC_OK;
}
static UINT clip_client_list_resp(CliprdrServerContext *c, const CLIPRDR_FORMAT_LIST_RESPONSE *r) { return CHANNEL_RC_OK; }
static UINT clip_client_data_req(CliprdrServerContext *c, const CLIPRDR_FORMAT_DATA_REQUEST *rq)
{
	size_t n = strlen(clip_text);
	unsigned char *u = calloc(n * 2 + 2, 1);
	for (size_t i = 0; i < n; i++) u[i * 2] = (unsigned char)clip_text[i];   /* 測試文字只用 ASCII */
	CLIPRDR_FORMAT_DATA_RESPONSE r = { 0 };
	r.common.msgType = CB_FORMAT_DATA_RESPONSE;
	r.common.msgFlags = CB_RESPONSE_OK;
	r.common.dataLen = (UINT32)(n * 2 + 2);
	r.requestedFormatData = u;
	note("CLIPREQ 本機要伺服器的文字");
	UINT rc = c->ServerFormatDataResponse(c, &r);
	free(u);
	return rc;
}
static UINT clip_client_data_resp(CliprdrServerContext *c, const CLIPRDR_FORMAT_DATA_RESPONSE *r)
{
	char t[256] = "";
	size_t n = r->common.dataLen / 2, k = 0;
	for (size_t i = 0; i < n && k < sizeof t - 1; i++) { unsigned ch = r->requestedFormatData[i * 2] | (r->requestedFormatData[i * 2 + 1] << 8); if (!ch) break; t[k++] = ch < 128 ? (char)ch : '?'; }
	note("CLIPDATA %s", t);
	return CHANNEL_RC_OK;
}

static BOOL peer_post_connect(freerdp_peer *c)
{
	W = (int)freerdp_settings_get_uint32(c->context->settings, FreeRDP_DesktopWidth);
	H = (int)freerdp_settings_get_uint32(c->context->settings, FreeRDP_DesktopHeight);
	note("CONNECT %dx%d", W, H);
	if (surf) cairo_surface_destroy(surf);
	surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
	Peer *p = (Peer *)c->context;
	p->vcm = WTSOpenServerA((LPSTR)c->context);
	note("vcm=%p cliprdr joined=%d", (void *)p->vcm, p->vcm && p->vcm != INVALID_HANDLE_VALUE ? (int)WTSVirtualChannelManagerIsChannelJoined(p->vcm, "cliprdr") : -1);
	if (p->vcm && p->vcm != INVALID_HANDLE_VALUE && WTSVirtualChannelManagerIsChannelJoined(p->vcm, "cliprdr")) {
		p->clip = cliprdr_server_context_new(p->vcm);
		if (p->clip) {
			p->clip->useLongFormatNames = TRUE;
			p->clip->ClientCapabilities = clip_client_caps;
			p->clip->TempDirectory = clip_temp_dir;
			p->clip->ClientFormatList = clip_client_formats;
			p->clip->ClientFormatListResponse = clip_client_list_resp;
			p->clip->ClientFormatDataRequest = clip_client_data_req;
			p->clip->ClientFormatDataResponse = clip_client_data_resp;
			if (p->clip->Start(p->clip) != CHANNEL_RC_OK) { note("CLIP start failed"); p->clip = NULL; }
		}
	}
	return TRUE;
}

static BOOL peer_activate(freerdp_peer *c)
{
	active = 1;
	c->context->input->KeyboardEvent = cb_key;
	c->context->input->UnicodeKeyboardEvent = cb_unicode;
	c->context->input->MouseEvent = cb_mouse;
	c->context->input->ExtendedMouseEvent = cb_xmouse;
	c->context->input->SynchronizeEvent = cb_sync;
	c->context->input->FocusInEvent = cb_focus;
	note("ACTIVATE");
	send_pointer();
	send_frame();
	Peer *p = (Peer *)c->context;
	if (p->clip && *clip_text) { p->clip->ServerCapabilities = NULL; }
	return TRUE;
}

static BOOL peer_accepted(freerdp_listener *l, freerdp_peer *c)
{
	cur = c;
	c->ContextSize = sizeof(Peer);
	if (!freerdp_peer_context_new(c)) return FALSE;
	rdpSettings *s = c->context->settings;
	rdpPrivateKey *key = freerdp_key_new_from_file(getenv("FAKE_KEY"));
	rdpCertificate *cert = freerdp_certificate_new_from_file(getenv("FAKE_CERT"));
	if (!key || !cert) { fprintf(stderr, "金鑰或憑證讀不進來\n"); return FALSE; }
	freerdp_settings_set_pointer_len(s, FreeRDP_RdpServerRsaKey, key, 1);
	freerdp_settings_set_pointer_len(s, FreeRDP_RdpServerCertificate, cert, 1);
	if (getenv("FAKE_SAM")) freerdp_settings_set_string(s, FreeRDP_NtlmSamFile, getenv("FAKE_SAM"));   /* NLA 驗證用的 SAM 檔（md4hash.py 產生） */
	freerdp_settings_set_bool(s, FreeRDP_RdpSecurity, TRUE);
	freerdp_settings_set_bool(s, FreeRDP_TlsSecurity, TRUE);
	freerdp_settings_set_bool(s, FreeRDP_NlaSecurity, FALSE);
	freerdp_settings_set_bool(s, FreeRDP_SurfaceCommandsEnabled, TRUE);
	freerdp_settings_set_bool(s, FreeRDP_SurfaceFrameMarkerEnabled, TRUE);
	freerdp_settings_set_bool(s, FreeRDP_FrameMarkerCommandEnabled, TRUE);
	freerdp_settings_set_bool(s, FreeRDP_RemoteFxCodec, FALSE);
	freerdp_settings_set_bool(s, FreeRDP_NSCodec, FALSE);
	freerdp_settings_set_bool(s, FreeRDP_SupportGraphicsPipeline, FALSE);
	freerdp_settings_set_bool(s, FreeRDP_FastPathInput, TRUE);
	freerdp_settings_set_bool(s, FreeRDP_FastPathOutput, TRUE);
	freerdp_settings_set_uint32(s, FreeRDP_ColorDepth, 32);
	freerdp_settings_set_bool(s, FreeRDP_ServerMode, TRUE);
	c->PostConnect = peer_post_connect;
	c->Activate = peer_activate;
	fprintf(stderr, "NLA=%d TLS=%d RDP=%d\n", freerdp_settings_get_bool(s, FreeRDP_NlaSecurity), freerdp_settings_get_bool(s, FreeRDP_TlsSecurity), freerdp_settings_get_bool(s, FreeRDP_RdpSecurity));
	if (!c->Initialize(c)) return FALSE;
	int sent_clip = 0;
	for (;;) {
		HANDLE hs[64];
		DWORD n = c->GetEventHandles(c, hs, 64);
		Peer *p = (Peer *)c->context;
		if (p->vcm && p->vcm != INVALID_HANDLE_VALUE) hs[n++] = WTSVirtualChannelManagerGetEventHandle(p->vcm);
		if (!n) break;
		WaitForMultipleObjects(n, hs, FALSE, 200);
		if (!c->CheckFileDescriptor(c)) break;
		if (p->vcm && p->vcm != INVALID_HANDLE_VALUE) {
			if (!WTSVirtualChannelManagerCheckFileDescriptor(p->vcm)) break;
		}
		if (p->clip && !sent_clip && active && *clip_text) {
			/* 等用戶端的 MonitorReady 之後再宣告：簡單起見，啟動後 1 秒送一次 */
			static int ticks;
			if (++ticks > 5) { clip_send_formats(p->clip); sent_clip = 1; note("CLIPOFFER %s", clip_text); }
		}
		if (c->context->settings && freerdp_peer_context_free) { /* 保持迴圈 */ }
	}
	note("DISCONNECT");
	active = 0;
	c->Disconnect(c);
	freerdp_peer_context_free(c);
	freerdp_peer_free(c);
	return TRUE;
}

int main(int argc, char **argv)
{
	if (argc < 5) { fprintf(stderr, "用法：%s 埠 憑證.pem 金鑰.pem 記錄檔 [剪貼簿文字]\n", argv[0]); return 1; }
	setenv("FAKE_CERT", argv[2], 1);
	setenv("FAKE_KEY", argv[3], 1);
	logf = fopen(argv[4], "a");
	if (argc > 5) clip_text = argv[5];
	signal(SIGPIPE, SIG_IGN);
	WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi());   /* 靜態頻道（剪貼簿）用 */
	freerdp_listener *l = freerdp_listener_new();
	l->PeerAccepted = peer_accepted;
	if (!l->Open(l, "127.0.0.1", (UINT16)atoi(argv[1]))) { fprintf(stderr, "listen 失敗\n"); return 1; }
	fprintf(stderr, "fake-rdp-server 在 127.0.0.1:%s\n", argv[1]);
	for (;;) {
		HANDLE hs[32];
		DWORD n = l->GetEventHandles(l, hs, 32);
		WaitForMultipleObjects(n, hs, FALSE, INFINITE);
		if (!l->CheckFileDescriptor(l)) break;
	}
	return 0;
}
