/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-player — Pomelo 影音播放器
 *
 * 打開音樂、影片或整個資料夾就開始播，有播放清單、隨機、重複，記得上次播到哪裡。
 * MP3、FLAC、Ogg、Opus、WAV 不用另外裝東西；M4A／AAC 與影片（mp4、mkv、webm、avi、mov…）需要 ffmpeg
 * （使用者自己另外裝、不在套件相依裡；第一次遇到時會問要不要安裝，Rocky／Alma 會先啟用 EPEL 與 CRB）。
 * 同時只開一個視窗：從檔案管理員再打開別的檔案，會交給已經開著的播放器。
 * 選單列會出現播放中的小圖示，鍵盤上的媒體鍵（播放／暫停、上一首、下一首）也能用。
 *
 * 用法：pomelo-player [--enqueue] [檔案或資料夾…]
 *       pomelo-player --toggle | --play | --pause | --next | --prev | --stop   （控制已經開著的播放器）
 * 快捷鍵：空白鍵 播放／暫停、←／→ 倒退／快轉 5 秒（加 Shift 30 秒）、↑／↓ 音量、M 靜音、
 *   N／P 下一首／上一首、F 全螢幕、L 播放清單、S 隨機、R 重複、V 字幕開關、Delete 從清單移除、Ctrl+W／Q 關閉
 * 字幕：影片旁邊同名的 .srt（影片.srt、影片.zh-TW.srt…），Big5 的舊字幕會自動轉成 UTF-8。
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <pomelo-wl.h>
#include <pomelo-dnd.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/select.h>

#include "engine.c"
#include "library.c"

#define CTRL_H 96
#define ROW_H 46
#define HEAD_H 52
#define SUB_H 40

enum { CMD_TOGGLE = 1, CMD_PLAY, CMD_PAUSE, CMD_NEXT, CMD_PREV, CMD_STOP, CMD_RAISE };

/* ------------------------------------------------------------------ */
/* 播放清單                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
	char *path;
	char title[256], artist[256], album[256];
	double dur;
	int video;          /* 1 影片、0 聲音 */
	int meta;           /* 0 還沒讀、1 讀取中、2 讀好了 */
	int id;
} Item;

static Item *items;
static int nitems, icap, cur = -1, next_id = 1;
static int *order, norder;        /* 播放順序（隨機時打亂） */
static int shuffle, repeat;       /* repeat：0 不重複、1 全部、2 單曲 */

static const char *base_of(const char *p) { const char *b = strrchr(p, '/'); return b ? b + 1 : p; }

/* 顯示用的名稱：沒有標籤就用檔名（去掉副檔名） */
static void item_title(const Item *it, char *out, size_t n)
{
	if (it->title[0]) { snprintf(out, n, "%s", it->title); return; }
	snprintf(out, n, "%s", base_of(it->path));
	char *dot = strrchr(out, '.');
	if (dot && dot != out) *dot = 0;
}

static int find_item(int id) { for (int i = 0; i < nitems; i++) if (items[i].id == id) return i; return -1; }

static void build_order(void)
{
	free(order);
	order = malloc((size_t)MAX(1, nitems) * sizeof *order);
	norder = nitems;
	for (int i = 0; i < nitems; i++) order[i] = i;
	if (shuffle && nitems > 1) {
		for (int i = nitems - 1; i > 0; i--) { int j = rand() % (i + 1), t = order[i]; order[i] = order[j]; order[j] = t; }
		/* 正在播的那首放在最前面，接下來才是打亂的 */
		for (int i = 0; i < nitems; i++) if (order[i] == cur) { order[i] = order[0]; order[0] = cur; break; }
	}
}

static int order_pos(int idx) { for (int i = 0; i < norder; i++) if (order[i] == idx) return i; return -1; }

static void add_item(const char *path)
{
	if (nitems >= 20000) return;
	if (nitems == icap) { icap = MAX(64, icap * 2); items = realloc(items, (size_t)icap * sizeof *items); }
	Item *it = &items[nitems++];
	memset(it, 0, sizeof *it);
	it->path = strdup(path);
	it->video = is_video_name(path);
	it->id = next_id++;
	it->meta = 1;
	meta_request(it->id, path, 0);
}

static void clear_items(void)
{
	meta_cancel_all();
	for (int i = 0; i < nitems; i++) free(items[i].path);
	nitems = 0;
	cur = -1;
}

static int cmp_paths(const void *a, const void *b)
{
	char x[PATH_MAX], y[PATH_MAX];
	snprintf(x, sizeof x, "%s", *(char *const *)a);
	snprintf(y, sizeof y, "%s", *(char *const *)b);
	for (char *p = x; *p; p++) *p = (char)tolower((unsigned char)*p);
	for (char *p = y; *p; p++) *p = (char)tolower((unsigned char)*p);
	return strverscmp(x, y);
}

static void collect(const char *dir, char ***v, int *n, int *cap, int depth)
{
	if (depth > 6 || *n >= 20000) return;
	DIR *d = opendir(dir);
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d)) && *n < 20000) {
		if (e->d_name[0] == '.') continue;
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%s", strcmp(dir, "/") ? dir : "", e->d_name);
		struct stat st;
		if (stat(p, &st)) continue;
		if (S_ISDIR(st.st_mode)) { collect(p, v, n, cap, depth + 1); continue; }
		if (!S_ISREG(st.st_mode) || !is_media_name(p)) continue;
		if (*n == *cap) { *cap = MAX(64, *cap * 2); *v = realloc(*v, (size_t)*cap * sizeof **v); }
		(*v)[(*n)++] = strdup(p);
	}
	closedir(d);
}

static void add_m3u(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) return;
	char dir[PATH_MAX], line[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", path);
	char *sl = strrchr(dir, '/');
	if (sl) *sl = 0;
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!line[0] || line[0] == '#') continue;
		if (!strncmp(line, "file://", 7)) memmove(line, line + 7, strlen(line + 6));
		char p[PATH_MAX];
		if (line[0] == '/') snprintf(p, sizeof p, "%s", line); else snprintf(p, sizeof p, "%s/%s", dir, line);
		if (!access(p, R_OK)) add_item(p);
	}
	fclose(f);
}

/* 把一個路徑（檔案、資料夾、.m3u）加進清單 */
static void add_path(const char *in)
{
	char p[PATH_MAX];
	char *r = realpath(in, NULL);
	snprintf(p, sizeof p, "%s", r ? r : in);
	free(r);
	struct stat st;
	if (stat(p, &st)) return;
	if (S_ISDIR(st.st_mode)) {
		char **v = NULL;
		int n = 0, cap = 0;
		collect(p, &v, &n, &cap, 0);
		qsort(v, (size_t)n, sizeof *v, cmp_paths);
		for (int i = 0; i < n; i++) { add_item(v[i]); free(v[i]); }
		free(v);
		return;
	}
	const char *e = ext_of(p);
	if (!strcasecmp(e, "m3u") || !strcasecmp(e, "m3u8")) { add_m3u(p); return; }
	add_item(p);
}

/* ------------------------------------------------------------------ */
/* 狀態                                                                */
/* ------------------------------------------------------------------ */

static Window win;
static PmWl *wl;                   /* 原生 Wayland 的視窗（NULL＝X11）；原生時 dpy 是 NULL，X 只用來給選單列寫狀態（xdpy，連不上就算了） */
static Display *xdpy;
static int xdpy_tried, ipc_fd = -1;   /* ipc_fd：原生的「同時只開一個視窗」socket */
static int idle_inhibited;
static int W = 920, H = 580;
static Atom a_delete, a_utf8, a_netname, a_state, a_fs, a_player, a_pstate, a_cmd, a_open, a_active;
static Cursor blank_cursor;

static Info info;                 /* 正在播的這首 */
static int loaded, paused = 1;    /* loaded：引擎裡有檔案 */
static int need_first;            /* 跳位置後要先顯示一格（暫停時也要） */
static int miss_v, miss_a;        /* 這台電腦的 ffmpeg 沒有這個檔案的影片／聲音解碼器 */
static int fails;                 /* 連續播放失敗的次數（全部都壞的話停下來） */
static long skip_at;              /* 播放失敗：過一下自動跳下一首 */
static int volume = 80, muted;
/* 字幕軌：影片旁邊的 .srt 檔，以及影片裡內嵌的文字字幕（第一次選到時在背景抽成 .srt） */
enum { SUB_READY, SUB_EXTRACTING, SUB_FAILED, SUB_NOT_YET };
typedef struct { int embedded, stream, state; char src[PATH_MAX], label[200]; } SubTrack;
static SubTrack subtr[12];
static int nsubtr, sub_cur = -1, sub_gen;   /* sub_cur -1 = 關閉；sub_gen：換影片就加一，背景抽到一半的結果丟掉 */
static int subs_on = 1;
static pthread_mutex_t xm = PTHREAD_MUTEX_INITIALIZER;
static int sub_finished = -1;   /* 背景抽好的字幕軌（主迴圈處理） */
static int fullscreen, controls_shown = 1, cursor_hidden, show_list = -1;   /* show_list -1 = 依版面自動 */
static long controls_hide_at, last_saver_reset, last_session_save;
static cairo_surface_t *vframe;   /* 影片目前的畫格 */
static int vw, vh, have_frame;
static cairo_surface_t *cover;    /* 專輯封面 */
static int cover_for = -1;
static char toast[300];
static long toast_until;
static int sel = -1, list_scroll, hover_row = -1, hover_btn = -1;
/* 右邊的面板：播放清單或音樂庫 */
static int panel_tab;                  /* 0 播放清單、1 音樂庫 */
static int lib_view;                   /* 0 歌曲、1 歌手、2 專輯 */
static int lib_drill = -1, lib_drill_kind;   /* 點進某位歌手（1）或某張專輯（2） */
static int lib_scroll, lib_sel = -1, lib_started;
static int list_y0;                    /* 清單第一列的 y（畫的時候記下來） */
static int seek_drag, vol_drag;
static double seek_preview = -1;
static Time last_click;
static int last_click_row = -1;
static long last_open_ms;         /* 檔案管理員一次打開好幾個檔案：1.5 秒內的都加進清單 */
static int dirty;

static unsigned col_bg, col_panel, col_text, col_dim, col_line, col_hover;

static void colors(void)
{
	col_bg = pm_dark ? 0x1c1c1e : 0xffffff;
	col_panel = pm_dark ? 0x242426 : 0xf5f5f7;
	col_text = pm_dark ? 0xf2f2f2 : 0x1d1d1f;
	col_dim = pm_dark ? 0x98989d : 0x86868b;
	col_line = pm_dark ? 0x3a3a3c : 0xdcdce0;
	col_hover = pm_dark ? 0x2f2f32 : 0xececf0;
}

static int is_video_now(void) { return loaded && info.has_video; }

static void say(const char *m) { snprintf(toast, sizeof toast, "%s", m); toast_until = pm_now_ms() + 3000; dirty = 1; }

/* 播不出來的友善說明（壞檔、截斷、不支援的格式都是這句），停久一點讓人看得完 */
static void say_open_fail(const char *path)
{
	char m[400];
	snprintf(m, sizeof m, _("「%s」打不開：檔案可能已損壞，或是不支援的格式"), base_of(path));
	say(m);
	toast_until = pm_now_ms() + 5000;
}

static void fmt_time(double t, char *out, size_t n)
{
	if (t < 0 || t != t) t = 0;
	long s = (long)t;
	if (s >= 3600) snprintf(out, n, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
	else snprintf(out, n, "%ld:%02ld", s / 60, s % 60);
}

/* ------------------------------------------------------------------ */
/* 跟其他程式溝通：選單列的小圖示、媒體鍵、檔案管理員                     */
/* ------------------------------------------------------------------ */

/* 原生 Wayland：選單列（pomelo-panel）從 X 根視窗的 _POMELO_PLAYER_STATE 讀播放狀態，所以有 XWayland 就寫一份；
 * 連不上 X（DISPLAY 沒設）就略過，播放器照常運作 */
static void x_publish(const char *buf)
{
	if (!xdpy && !xdpy_tried) { xdpy_tried = 1; xdpy = XOpenDisplay(NULL); if (xdpy) fcntl(ConnectionNumber(xdpy), F_SETFD, FD_CLOEXEC); }
	if (!xdpy) return;
	Atom a = XInternAtom(xdpy, "_POMELO_PLAYER_STATE", False), u = XInternAtom(xdpy, "UTF8_STRING", False);
	if (buf) XChangeProperty(xdpy, DefaultRootWindow(xdpy), a, u, 8, PropModeReplace, (const unsigned char *)buf, (int)strlen(buf));
	else XDeleteProperty(xdpy, DefaultRootWindow(xdpy), a);
	XFlush(xdpy);
}

static void publish_state(void)
{
	char buf[1024], t[256] = "";
	const char *st = !loaded ? "stopped" : paused ? "paused" : "playing";
	if (cur >= 0 && cur < nitems) item_title(&items[cur], t, sizeof t);
	snprintf(buf, sizeof buf, "%ld\t%s\t%s\t%s", (long)getpid(), st, t, cur >= 0 && cur < nitems ? items[cur].artist : "");
	if (wl) x_publish(buf);
	else XChangeProperty(dpy, pm_root, a_pstate, a_utf8, 8, PropModeReplace, (unsigned char *)buf, (int)strlen(buf));
	/* 視窗標題 */
	char title[600];
	if (cur >= 0 && cur < nitems) {
		if (items[cur].artist[0]) snprintf(title, sizeof title, "%s — %s", t, items[cur].artist);
		else snprintf(title, sizeof title, "%s", t);
	} else snprintf(title, sizeof title, "%s", _("影音播放器"));
	if (wl) { pmwl_set_title(wl, title); return; }
	XStoreName(dpy, win, title);
	XChangeProperty(dpy, win, a_netname, a_utf8, 8, PropModeReplace, (unsigned char *)title, (int)strlen(title));
}

static void session_save(void);

static void cleanup(void)
{
	if (!wl && (!dpy || !win)) return;
	if (nitems) session_save();
	/* 字幕暫存檔：pomelo-player-<pid>*.srt */
	const char *rt = getenv("XDG_RUNTIME_DIR");
	const char *dirs[] = { rt && *rt ? rt : "/tmp", "/tmp" };
	char pre[64], pre2[64];
	snprintf(pre, sizeof pre, "pomelo-player-%ld", (long)getpid());
	snprintf(pre2, sizeof pre2, "pomelo-player-%u-%ld", (unsigned)getuid(), (long)getpid());
	for (int i = 0; i < 2; i++) {
		DIR *d = opendir(dirs[i]);
		struct dirent *e;
		while (d && (e = readdir(d))) {
			size_t l = strlen(e->d_name);
			if (l > 4 && !strcmp(e->d_name + l - 4, ".srt") && (!strncmp(e->d_name, pre, strlen(pre)) || !strncmp(e->d_name, pre2, strlen(pre2)))) {
				const char *nx = e->d_name + (!strncmp(e->d_name, pre, strlen(pre)) ? strlen(pre) : strlen(pre2));
				if (*nx == '.' || *nx == '-') { char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", dirs[i], e->d_name); unlink(p); }
			}
		}
		if (d) closedir(d);
	}
	if (wl) { x_publish(NULL); return; }
	Atom type; int fmt; unsigned long n = 0, after; unsigned char *d = NULL;
	if (XGetWindowProperty(dpy, pm_root, a_player, 0, 1, False, XA_WINDOW, &type, &fmt, &n, &after, &d) == Success && d) {
		if (n && *(Window *)d == win) { XDeleteProperty(dpy, pm_root, a_player); XDeleteProperty(dpy, pm_root, a_pstate); }
		XFree(d);
	}
	XFlush(dpy);
}

static void on_signal(int s) { (void)s; exit(0); }

/* 已經開著的播放器視窗（沒有就回傳 None） */
static Window running_player(void)
{
	Atom type; int fmt; unsigned long n = 0, after; unsigned char *d = NULL;
	Window w = None;
	if (XGetWindowProperty(dpy, pm_root, a_player, 0, 1, False, XA_WINDOW, &type, &fmt, &n, &after, &d) == Success && d) {
		if (n) w = *(Window *)d;
		XFree(d);
	}
	if (!w) return None;
	/* 視窗還在、而且真的是播放器（舊的屬性可能是當掉的程式留下的） */
	XClassHint ch = { 0 };
	int ok = XGetClassHint(dpy, w, &ch) && ch.res_name && !strcmp(ch.res_name, "pomelo-player");
	if (ch.res_name) XFree(ch.res_name);
	if (ch.res_class) XFree(ch.res_class);
	return ok ? w : None;
}

static int xerr_quiet(Display *d, XErrorEvent *e) { (void)d; (void)e; return 0; }

/* ------------------------------------------------------------------ */
/* 記住上次的清單與位置                                                 */
/* ------------------------------------------------------------------ */

static void session_path(char *out, size_t n)
{
	const char *x = getenv("XDG_DATA_HOME");
	if (x && *x) snprintf(out, n, "%s/pomelo/player-session", x);
	else snprintf(out, n, "%s/.local/share/pomelo/player-session", getenv("HOME") ? getenv("HOME") : "/tmp");
}

static void session_save(void)
{
	char p[PATH_MAX], tmp[PATH_MAX + 8];
	session_path(p, sizeof p);
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", p);
	*strrchr(dir, '/') = 0;
	for (char *q = dir + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(dir, 0755); *q = '/'; }
	mkdir(dir, 0755);
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	double pos = loaded ? eng_clock() : 0;
	fprintf(f, "pos %d %.1f\n", cur, pos);
	for (int i = 0; i < nitems; i++) fprintf(f, "%s\n", items[i].path);
	if (fclose(f) == 0) rename(tmp, p); else unlink(tmp);
	last_session_save = pm_now_ms();
}

static double resume_pos;

static void session_load(void)
{
	char p[PATH_MAX], line[PATH_MAX];
	session_path(p, sizeof p);
	FILE *f = fopen(p, "r");
	if (!f) return;
	int idx = -1;
	double pos = 0;
	if (fgets(line, sizeof line, f)) sscanf(line, "pos %d %lf", &idx, &pos);
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = 0;
		if (line[0] == '/' && !access(line, R_OK)) add_item(line);
		else if (line[0] == '/' && idx >= nitems) idx--;   /* 不見的檔案：後面的位置往前移 */
	}
	fclose(f);
	if (idx >= 0 && idx < nitems) { cur = idx; resume_pos = pos; }
}

/* ------------------------------------------------------------------ */
/* 播放                                                                */
/* ------------------------------------------------------------------ */

/* 影片要解成多大：放得進畫面就好（至少 1280×720，比原始小就用原始大小），寬高要是偶數 */
static void video_dims(int *w, int *h)
{
	int aw = MAX(W, 1280), ah = MAX(fullscreen ? H : H - CTRL_H, 720);
	double k = MIN(1.0, MIN((double)aw / info.w, (double)ah / info.h));
	*w = MAX(2, (int)(info.w * k) & ~1);
	*h = MAX(2, (int)(info.h * k) & ~1);
}

static void load_cover(void);

static void sub_tmp_path(char *p, size_t n, const char *what)
{
	const char *rt = getenv("XDG_RUNTIME_DIR");
	snprintf(p, n, "%s/pomelo-player-%ld%s.srt", rt && *rt ? rt : "/tmp", (long)getpid(), what);
	/* 傳給 ffmpeg 的濾鏡參數不跳脫，所以路徑只能有安全的字元 */
	for (const char *c = p; *c; c++)
		if (!isalnum((unsigned char)*c) && !strchr("/._-", *c)) { snprintf(p, n, "/tmp/pomelo-player-%u-%ld%s.srt", (unsigned)getuid(), (long)getpid(), what); break; }
}

/* 準備給 ffmpeg 的字幕檔（從 start 秒開始算的時間）；沒有字幕或關掉了回傳空字串 */
static const char *prepare_sub(double start)
{
	static char out[PATH_MAX];
	out[0] = 0;
	pthread_mutex_lock(&xm);
	int ok = sub_cur >= 0 && sub_cur < nsubtr && subtr[sub_cur].state == SUB_READY;
	char src[PATH_MAX];
	if (ok) snprintf(src, sizeof src, "%s", subtr[sub_cur].src);
	pthread_mutex_unlock(&xm);
	if (!ok || !ffmpeg_has_subtitles()) return out;
	char p[PATH_MAX];
	sub_tmp_path(p, sizeof p, "");
	if (write_subtitle(src, start, p)) snprintf(out, sizeof out, "%s", p);
	return out;
}

static const char *lang_name(const char *c)
{
	static const struct { const char *code, *name; } L[] = {
		{ "chi", "中文" }, { "zho", "中文" }, { "zh", "中文" }, { "cht", "中文" }, { "chs", "中文" }, { "zh-TW", "中文" }, { "zh-tw", "中文" },
		{ "eng", "English" }, { "en", "English" }, { "jpn", "日本語" }, { "ja", "日本語" }, { "kor", "한국어" }, { "ko", "한국어" },
		{ "fre", "Français" }, { "fra", "Français" }, { "ger", "Deutsch" }, { "deu", "Deutsch" }, { "spa", "Español" }, { "ita", "Italiano" },
		{ "por", "Português" }, { "rus", "Русский" }, { "tha", "ไทย" }, { "vie", "Tiếng Việt" }, { "ind", "Bahasa Indonesia" },
	};
	for (unsigned i = 0; i < LEN(L); i++) if (!strcasecmp(c, L[i].code)) return L[i].name;
	return c;
}

typedef struct { int gen, track, stream; char video[PATH_MAX], out[PATH_MAX]; } XJob;

static void *extract_thread(void *arg)
{
	XJob *j = arg;
	int ok = extract_subtitle(j->video, j->stream, j->out);
	pthread_mutex_lock(&xm);
	if (j->gen == sub_gen && j->track < nsubtr) {
		subtr[j->track].state = ok ? SUB_READY : SUB_FAILED;
		snprintf(subtr[j->track].src, sizeof subtr[0].src, "%s", j->out);
		sub_finished = j->track;
	}
	pthread_mutex_unlock(&xm);
	notify_main();
	free(j);
	return NULL;
}

/* 內嵌字幕第一次選到：在背景抽出來（要讀過整個影片檔，可能要幾秒） */
static void sub_start_extract(int t)
{
	if (t < 0 || t >= nsubtr || subtr[t].state != SUB_NOT_YET || cur < 0) return;
	XJob *j = calloc(1, sizeof *j);
	j->gen = sub_gen;
	j->track = t;
	j->stream = subtr[t].stream;
	snprintf(j->video, sizeof j->video, "%s", items[cur].path);
	char what[32];
	snprintf(what, sizeof what, "-s%d", subtr[t].stream);
	sub_tmp_path(j->out, sizeof j->out, what);
	subtr[t].state = SUB_EXTRACTING;
	pthread_t th;
	if (pthread_create(&th, NULL, extract_thread, j)) { free(j); subtr[t].state = SUB_FAILED; return; }
	pthread_detach(th);
}

/* 這部影片有哪些字幕；預設選中文的（外掛的優先），沒有中文就選第一個 */
static void build_sub_tracks(void)
{
	pthread_mutex_lock(&xm);
	sub_gen++;
	nsubtr = 0;
	sub_cur = -1;
	char ext[8][PATH_MAX];
	int ne = find_subtitles(items[cur].path, ext, 8);
	for (int i = 0; i < ne && nsubtr < (int)LEN(subtr); i++) {
		SubTrack *t = &subtr[nsubtr++];
		memset(t, 0, sizeof *t);
		t->state = SUB_READY;
		snprintf(t->src, sizeof t->src, "%s", ext[i]);
		snprintf(t->label, sizeof t->label, "%s", base_of(ext[i]));
	}
	int zh_embedded = -1;
	for (int i = 0; i < info.nsubs && nsubtr < (int)LEN(subtr); i++) {
		SubTrack *t = &subtr[nsubtr];
		memset(t, 0, sizeof *t);
		t->embedded = 1;
		t->stream = info.subs[i].index;
		t->state = SUB_NOT_YET;
		const char *ln = info.subs[i].lang[0] ? lang_name(info.subs[i].lang) : "";
		char name[160];
		if (ln[0] && info.subs[i].title[0]) snprintf(name, sizeof name, "%s — %s", ln, info.subs[i].title);
		else if (ln[0] || info.subs[i].title[0]) snprintf(name, sizeof name, "%s", ln[0] ? ln : info.subs[i].title);
		else snprintf(name, sizeof name, _("字幕 %d"), i + 1);
		snprintf(t->label, sizeof t->label, _("%s（內嵌）"), name);
		if (zh_embedded < 0 && !strcmp(ln, "中文")) zh_embedded = nsubtr;
		nsubtr++;
	}
	if (subs_on && nsubtr) {
		/* 外掛的已經把中文排在前面；外掛的不是中文、內嵌的有中文時選內嵌的 */
		const char *l = ne ? subtr[0].label : "";
		int zh_ext = ne && (strcasestr(l, ".zh") || strstr(l, "中") || strcasestr(l, ".cht") || strcasestr(l, ".chi") || strcasestr(l, ".tc.") || strcasestr(l, "big5"));
		sub_cur = zh_ext ? 0 : zh_embedded >= 0 ? zh_embedded : 0;
	}
	int c = sub_cur;
	pthread_mutex_unlock(&xm);
	if (c >= 0 && subtr[c].embedded && ffmpeg_has_subtitles()) sub_start_extract(c);
}

static void play_item(int idx, double start, int start_paused)
{
	if (idx < 0 || idx >= nitems) return;
	cur = idx;
	sel = idx;
	resume_pos = 0;
	free(info.cover);
	probe(items[idx].path, &info, 0);
	have_frame = 0;
	skip_at = 0;
	miss_v = miss_a = 0;
	if (info.need_ffmpeg) {
		/* M4A、影片…：沒有 ffmpeg 就不能播，畫面上會出現「安裝」按鈕 */
		eng_stop();
		loaded = 0;
		paused = 1;
		publish_state();
		dirty = 1;
		return;
	}
	if (!info.ok) {
		say_open_fail(items[idx].path);
		eng_stop();
		loaded = 0;
		paused = 1;
		if (++fails < nitems) skip_at = pm_now_ms() + 1200;
		publish_state();
		return;
	}
	if (!items[idx].title[0] && info.title[0]) snprintf(items[idx].title, sizeof items[0].title, "%s", info.title);
	if (!items[idx].artist[0] && info.artist[0]) snprintf(items[idx].artist, sizeof items[0].artist, "%s", info.artist);
	if (info.duration > 0) items[idx].dur = info.duration;
	items[idx].video = info.has_video;
	/* 這台電腦的 ffmpeg 解不解得了？（Fedora／Rocky 的 ffmpeg-free 沒有 H.264、HEVC 等） */
	miss_v = info.dec == DEC_FFMPEG && info.has_video && !ffmpeg_can_decode(info.vcodec);
	miss_a = info.dec == DEC_FFMPEG && info.has_audio && !ffmpeg_can_decode(info.acodec);
	if (!info.has_video && miss_a) {
		/* 只有聲音又解不了（例如 M4A 的 AAC）：不用試了，畫面上說明怎麼辦 */
		eng_stop();
		loaded = 0;
		paused = 1;
		if (nitems > 1 && ++fails < nitems) skip_at = pm_now_ms() + 3500;
		publish_state();
		dirty = 1;
		return;
	}
	int w = 0, h = 0;
	pthread_mutex_lock(&xm);
	nsubtr = 0;
	sub_cur = -1;
	sub_gen++;
	pthread_mutex_unlock(&xm);
	if (info.has_video) {
		video_dims(&w, &h);
		if (!vframe || w != vw || h != vh) {
			if (vframe) cairo_surface_destroy(vframe);
			vframe = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
			vw = w; vh = h;
		}
		build_sub_tracks();
	}
	eng_volume(volume, muted);
	eng_load(items[idx].path, &info, start, start_paused, w, h, info.has_video ? prepare_sub(start) : NULL);
	loaded = 1;
	paused = start_paused;
	need_first = 1;
	cover_for = -1;   /* 清單換過的話，同一個位置可能是別首歌 */
	load_cover();
	meta_request(items[idx].id, items[idx].path, 1);   /* 封面、正確的長度 */
	publish_state();
	dirty = 1;
}

static void stop_playback(void)
{
	eng_stop();
	loaded = 0;
	paused = 1;
	have_frame = 0;
	publish_state();
	dirty = 1;
}

static void next_track(int automatic)
{
	if (!nitems) return;
	if (automatic && repeat == 2 && cur >= 0) { play_item(cur, 0, 0); return; }
	if (norder != nitems) build_order();
	int k = order_pos(cur);
	if (k + 1 < norder) { play_item(order[k + 1], 0, 0); return; }
	if (repeat || !automatic) {
		if (shuffle && automatic) { cur = -1; build_order(); }
		play_item(order[0], 0, 0);
		return;
	}
	/* 清單播完了：停在第一首 */
	stop_playback();
	cur = order[0];
	publish_state();
}

static void prev_track(void)
{
	if (!nitems) return;
	if (loaded && eng_clock() > 3) { eng_seek(0, 0, 0, info.has_video ? prepare_sub(0) : NULL); need_first = 1; return; }   /* 播超過 3 秒：回到這首的開頭 */
	if (norder != nitems) build_order();
	int k = order_pos(cur);
	play_item(order[k > 0 ? k - 1 : norder - 1], 0, 0);
}

static void toggle_play(void)
{
	if (!loaded) {
		if (!nitems) return;
		play_item(cur >= 0 ? cur : (norder ? order[0] : 0), resume_pos, 0);
		resume_pos = 0;
		return;
	}
	paused = !paused;
	eng_pause(paused);
	publish_state();
	dirty = 1;
}

static void seek_to(double t)
{
	if (!loaded) return;
	double d = info.duration > 0 ? info.duration : items[cur].dur;
	if (d > 0) t = MIN(t, d - 0.5);
	t = MAX(0, t);
	int w = 0, h = 0;
	if (info.has_video) video_dims(&w, &h);
	if (info.has_video && (w != vw || h != vh)) {
		if (vframe) cairo_surface_destroy(vframe);
		vframe = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
		vw = w; vh = h;
		have_frame = 0;
	}
	eng_seek(t, w, h, info.has_video ? prepare_sub(t) : NULL);
	need_first = 1;
	dirty = 1;
}

/* 換字幕軌：-1 = 關閉 */
static void select_sub(int t)
{
	if (!nsubtr) { say(_("這部影片沒有字幕")); return; }
	if (!ffmpeg_has_subtitles()) { say(_("這台電腦的 ffmpeg 不能顯示字幕")); return; }
	if (t >= nsubtr) t = -1;
	sub_cur = t;
	subs_on = t >= 0;
	pm_conf_set_int("player.subtitles", subs_on);
	char m[300];
	if (t < 0) snprintf(m, sizeof m, "%s", _("字幕：關"));
	else if (subtr[t].state == SUB_NOT_YET || subtr[t].state == SUB_EXTRACTING) {
		sub_start_extract(t);
		snprintf(m, sizeof m, _("正在讀取字幕：%s"), subtr[t].label);
	} else if (subtr[t].state == SUB_FAILED) snprintf(m, sizeof m, _("讀不出這個字幕：%s"), subtr[t].label);
	else snprintf(m, sizeof m, _("字幕：%s"), subtr[t].label);
	say(m);
	if (loaded) seek_to(eng_clock());
}

static void toggle_subs(void) { select_sub(sub_cur + 1); }   /* V：關 → 第一軌 → 第二軌… → 關 */

/* save = 0：拖曳音量條中，只改引擎與畫面；放開滑鼠才寫設定（pm_conf_set 每次要寫檔、通知別的程式） */
static void set_volume_ex(int v, int save)
{
	volume = CLAMP(v, 0, 100);
	if (volume > 0) muted = 0;
	eng_volume(volume, muted);
	if (save) pm_conf_set_int("player.volume", volume);
	dirty = 1;
}
static void set_volume(int v) { set_volume_ex(v, 1); }

static void remove_item(int i)
{
	if (i < 0 || i >= nitems) return;
	int was_cur = i == cur;
	free(items[i].path);
	memmove(items + i, items + i + 1, (size_t)(nitems - i - 1) * sizeof *items);
	nitems--;
	if (cur > i) cur--;
	if (sel >= nitems) sel = nitems - 1;
	build_order();
	if (was_cur) {
		stop_playback();
		cur = nitems ? MIN(i, nitems - 1) : -1;
		if (cur >= 0 && !paused) play_item(cur, 0, 0);
	}
	dirty = 1;
}

/* 打開檔案（命令列或別的播放器行程轉過來的）。enqueue = 加在清單後面，不然就換掉整個清單 */
static void open_paths(char **paths, int n, int enqueue)
{
	long now = pm_now_ms();
	if (!enqueue && nitems && now - last_open_ms < 1500) enqueue = 1;   /* 一次選好幾個檔案打開 */
	last_open_ms = now;
	int first = nitems;
	if (!enqueue) { stop_playback(); clear_items(); first = 0; }
	for (int i = 0; i < n; i++) add_path(paths[i]);
	build_order();
	if (nitems > first && (!enqueue || !loaded)) { fails = 0; play_item(first, 0, 0); }
	else if (nitems == first && n) say(_("沒有找到可以播放的音樂或影片"));
	dirty = 1;
}

/* ------------------------------------------------------------------ */
/* 封面                                                                */
/* ------------------------------------------------------------------ */

static cairo_status_t read_mem(void *c, unsigned char *d, unsigned int n)
{
	struct { const unsigned char *p; size_t left; } *m = c;
	if (n > m->left) return CAIRO_STATUS_READ_ERROR;
	memcpy(d, m->p, n);
	m->p += n;
	m->left -= n;
	return CAIRO_STATUS_SUCCESS;
}

static cairo_surface_t *decode_cover(const unsigned char *d, size_t n)
{
	if (n > 3 && d[0] == 0xff && d[1] == 0xd8) return pm_image_jpeg_mem(d, n, 600);
	if (n > 8 && !memcmp(d, "\x89PNG", 4)) {
		struct { const unsigned char *p; size_t left; } m = { d, n };
		cairo_surface_t *s = cairo_image_surface_create_from_png_stream(read_mem, &m);
		if (cairo_surface_status(s) == CAIRO_STATUS_SUCCESS) return s;
		cairo_surface_destroy(s);
	}
	return NULL;
}

/* 先找資料夾裡的 cover.jpg、folder.jpg…（內嵌的封面等背景執行緒讀出來再換） */
static void load_cover(void)
{
	if (cover_for == cur) return;
	if (cover) cairo_surface_destroy(cover);
	cover = NULL;
	cover_for = cur;
	if (cur < 0 || info.has_video) return;
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", items[cur].path);
	char *sl = strrchr(dir, '/');
	if (!sl) return;
	*sl = 0;
	static const char *names[] = { "cover", "folder", "front", "album", "Cover", "Folder", "Front", "AlbumArt" };
	static const char *exts[] = { "jpg", "jpeg", "png", "JPG", "PNG" };
	for (unsigned i = 0; i < LEN(names) && !cover; i++)
		for (unsigned k = 0; k < LEN(exts) && !cover; k++) {
			char p[PATH_MAX];
			snprintf(p, sizeof p, "%s/%s.%s", dir, names[i], exts[k]);
			if (!access(p, R_OK)) cover = pm_image_load_fit(p, 600, 600, 0);
		}
}

static void apply_meta(MetaResult *r)
{
	int i = find_item(r->id);
	if (i >= 0) {
		Item *it = &items[i];
		if (r->in.title[0]) snprintf(it->title, sizeof it->title, "%s", r->in.title);
		if (r->in.artist[0]) snprintf(it->artist, sizeof it->artist, "%s", r->in.artist);
		if (r->in.album[0]) snprintf(it->album, sizeof it->album, "%s", r->in.album);
		if (r->in.duration > 0) it->dur = r->in.duration;
		if (r->in.ok) it->video = r->in.has_video;
		it->meta = 2;
		if (r->cover && i == cur) {
			if (r->in.duration > 0) info.duration = r->in.duration;
			if (r->in.cover) {
				cairo_surface_t *s = decode_cover(r->in.cover, r->in.cover_len);
				if (s) { if (cover) cairo_surface_destroy(cover); cover = s; cover_for = cur; }
			}
			publish_state();
		}
	}
	free(r->in.cover);
	dirty = 1;
}

/* ------------------------------------------------------------------ */
/* 安裝 ffmpeg                                                         */
/* ------------------------------------------------------------------ */

/* 放進 sh 的單引號裡（譯文裡可能有「'」） */
static void sh_quote(char *out, size_t n, const char *s)
{
	size_t k = 0;
	for (; *s && k + 5 < n; s++) {
		if (*s == '\'') { memcpy(out + k, "'\\''", 4); k += 4; }
		else out[k++] = *s;
	}
	out[k] = 0;
}

static void install_ffmpeg(void)
{
	/* apt：ffmpeg（Debian main、Ubuntu universe，解碼器齊全）；Fedora：ffmpeg-free（H.264 靠 openh264，沒有 HEVC）；
	 * Rocky／Alma 9：預設庫沒有 ffmpeg，要先啟用 EPEL 與 CRB（EPEL 的 ffmpeg-free 需要 CRB 的 ladspa） */
	char full[1400], *cmd = pm_pkg_cmdline("install-min", "ffmpeg");
	int el = pm_pkg_kind() == PM_PKG_DNF && pm_os_like("rhel");
	char q1[300], q2[300];
	sh_quote(q1, sizeof q1, _("Rocky／Alma 的預設套件庫沒有 ffmpeg，先啟用 EPEL 與 CRB（都是免費的社群套件庫）…"));
	sh_quote(q2, sizeof q2, _("完成，按 Enter 關閉這個視窗"));
	full[0] = 0;
	if (el) snprintf(full, sizeof full, "echo '%s'; sudo dnf install -y epel-release && sudo /usr/bin/crb enable && ", q1);
	snprintf(full + strlen(full), sizeof full - strlen(full), "%s; echo; echo '%s'; read x", cmd ? cmd : "false", q2);
	free(cmd);
	if (fork() == 0) {
		if (fork() == 0) {
			setsid();
			if (dpy) close(ConnectionNumber(dpy));
			execlp("pomelo-terminal", "pomelo-terminal", "-t", _("安裝"), "-e", "sh", "-c", full, (char *)NULL);
			execlp("x-terminal-emulator", "x-terminal-emulator", "-e", "sh", "-c", full, (char *)NULL);
			_exit(127);
		}
		_exit(0);
	}
	wait(NULL);
	say(_("裝好之後再按一次播放"));
}

/* ------------------------------------------------------------------ */
/* 畫圖                                                                */
/* ------------------------------------------------------------------ */

enum { B_SHUFFLE, B_PREV, B_PLAY, B_NEXT, B_REPEAT, B_VOL, B_LIST, B_FULL, B_INSTALL, B_MUSICDIR, B_VIDEODIR,
       B_TAB_LIST, B_TAB_LIB, B_LV_SONGS, B_LV_ARTISTS, B_LV_ALBUMS, B_BACK, B_PLAYALL, B_REFRESH, B_OPENLIB, NBTN };
static Rect btn[NBTN];
static Rect seek_r, vol_r, list_r;

static int list_visible(void)
{
	if (is_video_now()) return show_list == 1;
	if (show_list >= 0) return show_list;
	return W >= 720;
}

static void icon_play(cairo_t *cr, double cx, double cy, double s)
{
	cairo_new_path(cr);
	cairo_move_to(cr, cx - s * 0.38, cy - s * 0.55);
	cairo_line_to(cr, cx + s * 0.6, cy);
	cairo_line_to(cr, cx - s * 0.38, cy + s * 0.55);
	cairo_close_path(cr);
	cairo_fill(cr);
}

static void icon_pause(cairo_t *cr, double cx, double cy, double s)
{
	pm_rrect(cr, cx - s * 0.45, cy - s * 0.55, s * 0.3, s * 1.1, 1.5, 1.5);
	pm_rrect(cr, cx + s * 0.15, cy - s * 0.55, s * 0.3, s * 1.1, 1.5, 1.5);
	cairo_fill(cr);
}

static void icon_skip(cairo_t *cr, double cx, double cy, double s, int dir)
{
	cairo_new_path(cr);
	double d = dir;
	cairo_move_to(cr, cx - d * s * 0.5, cy - s * 0.5);
	cairo_line_to(cr, cx + d * s * 0.3, cy);
	cairo_line_to(cr, cx - d * s * 0.5, cy + s * 0.5);
	cairo_close_path(cr);
	cairo_fill(cr);
	cairo_rectangle(cr, dir > 0 ? cx + s * 0.32 : cx - s * 0.32 - s * 0.16, cy - s * 0.5, s * 0.16, s);
	cairo_fill(cr);
}

static void icon_shuffle(cairo_t *cr, double cx, double cy)
{
	cairo_new_path(cr);
	cairo_set_line_width(cr, 1.7);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_move_to(cr, cx - 9, cy - 5); cairo_curve_to(cr, cx - 2, cy - 5, cx + 1, cy + 5, cx + 8, cy + 5);
	cairo_move_to(cr, cx - 9, cy + 5); cairo_curve_to(cr, cx - 2, cy + 5, cx + 1, cy - 5, cx + 8, cy - 5);
	cairo_stroke(cr);
	for (int k = -1; k <= 1; k += 2) {
		cairo_move_to(cr, cx + 5, cy + 5 * k - 3); cairo_line_to(cr, cx + 9, cy + 5 * k); cairo_line_to(cr, cx + 5, cy + 5 * k + 3);
		cairo_stroke(cr);
	}
}

static void icon_repeat(cairo_t *cr, double cx, double cy, int one)
{
	cairo_new_path(cr);
	cairo_set_line_width(cr, 1.7);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	cairo_move_to(cr, cx - 8, cy + 1); cairo_line_to(cr, cx - 8, cy - 2); cairo_curve_to(cr, cx - 8, cy - 5, cx - 6, cy - 6, cx - 3, cy - 6); cairo_line_to(cr, cx + 8, cy - 6);
	cairo_move_to(cr, cx + 5, cy - 9); cairo_line_to(cr, cx + 8, cy - 6); cairo_line_to(cr, cx + 5, cy - 3);
	cairo_move_to(cr, cx + 8, cy - 1); cairo_line_to(cr, cx + 8, cy + 2); cairo_curve_to(cr, cx + 8, cy + 5, cx + 6, cy + 6, cx + 3, cy + 6); cairo_line_to(cr, cx - 8, cy + 6);
	cairo_move_to(cr, cx - 5, cy + 3); cairo_line_to(cr, cx - 8, cy + 6); cairo_line_to(cr, cx - 5, cy + 9);
	cairo_stroke(cr);
	if (one) {
		pm_font(cr, 8, 1);
		pm_text(cr, cx - 2.2, cy + 0.5, "1");
	}
}

static void icon_speaker(cairo_t *cr, double cx, double cy, int level)
{
	cairo_new_path(cr);
	cairo_move_to(cr, cx - 8, cy - 3); cairo_line_to(cr, cx - 5, cy - 3); cairo_line_to(cr, cx - 1, cy - 7);
	cairo_line_to(cr, cx - 1, cy + 7); cairo_line_to(cr, cx - 5, cy + 3); cairo_line_to(cr, cx - 8, cy + 3);
	cairo_close_path(cr);
	cairo_fill(cr);
	cairo_set_line_width(cr, 1.5);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	if (level < 0) {
		cairo_move_to(cr, cx + 2, cy - 3); cairo_line_to(cr, cx + 8, cy + 3);
		cairo_move_to(cr, cx + 8, cy - 3); cairo_line_to(cr, cx + 2, cy + 3);
		cairo_stroke(cr);
		return;
	}
	for (int i = 0; i < level; i++) {
		cairo_new_sub_path(cr);
		cairo_arc(cr, cx - 1, cy, 4.5 + i * 3.5, -0.8, 0.8);
		cairo_stroke(cr);
	}
}

static void icon_list(cairo_t *cr, double cx, double cy)
{
	for (int i = -1; i <= 1; i++) {
		cairo_arc(cr, cx - 7, cy + i * 5, 1.4, 0, 2 * M_PI);
		cairo_fill(cr);
		cairo_rectangle(cr, cx - 3.5, cy + i * 5 - 0.8, 11, 1.6);
		cairo_fill(cr);
	}
}

static void icon_full(cairo_t *cr, double cx, double cy, int out)
{
	cairo_new_path(cr);
	cairo_set_line_width(cr, 1.7);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	for (int sx = -1; sx <= 1; sx += 2)
		for (int sy = -1; sy <= 1; sy += 2) {
			double x = cx + sx * 7, y = cy + sy * 6, d = out ? -3.5 : 3.5;
			if (out) { x = cx + sx * 3.5; y = cy + sy * 2.5; d = 3.5; }
			cairo_move_to(cr, x, y - sy * d);
			cairo_line_to(cr, x, y);
			cairo_line_to(cr, x - sx * d, y);
		}
	cairo_stroke(cr);
}

static void icon_note(cairo_t *cr, double cx, double cy, double s)
{
	cairo_new_path(cr);
	cairo_save(cr);
	cairo_translate(cr, cx - s * 0.32, cy + s * 0.42);
	cairo_scale(cr, 1.25, 1);
	cairo_arc(cr, 0, 0, s * 0.17, 0, 2 * M_PI);
	cairo_restore(cr);
	cairo_fill(cr);
	cairo_save(cr);
	cairo_translate(cr, cx + s * 0.38, cy + s * 0.3);
	cairo_scale(cr, 1.25, 1);
	cairo_arc(cr, 0, 0, s * 0.17, 0, 2 * M_PI);
	cairo_restore(cr);
	cairo_fill(cr);
	cairo_set_line_width(cr, s * 0.08);
	cairo_move_to(cr, cx - s * 0.13, cy + s * 0.42); cairo_line_to(cr, cx - s * 0.13, cy - s * 0.42);
	cairo_line_to(cr, cx + s * 0.58, cy - s * 0.55); cairo_line_to(cr, cx + s * 0.58, cy + s * 0.3);
	cairo_stroke(cr);
	cairo_set_line_width(cr, s * 0.14);
	cairo_move_to(cr, cx - s * 0.13, cy - s * 0.36); cairo_line_to(cr, cx + s * 0.58, cy - s * 0.49);
	cairo_stroke(cr);
}

/* 沒有封面時：依專輯名稱挑一個漸層，中間一個音符 */
static void draw_art(cairo_t *cr, double x, double y, double s)
{
	cairo_save(cr);
	pm_rrect(cr, x, y, s, s, 14, 14);
	cairo_clip(cr);
	if (cover) {
		int cw = cairo_image_surface_get_width(cover), ch = cairo_image_surface_get_height(cover);
		double k = MAX(s / cw, s / ch);
		cairo_translate(cr, x + (s - cw * k) / 2, y + (s - ch * k) / 2);
		cairo_scale(cr, k, k);
		cairo_set_source_surface(cr, cover, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
		cairo_paint(cr);
	} else {
		unsigned h = 5381;
		const char *key = cur >= 0 && cur < nitems ? (items[cur].album[0] ? items[cur].album : items[cur].path) : "";
		for (const char *p = key; *p; p++) h = h * 33 + (unsigned char)*p;
		static const unsigned pal[][2] = { { 0xff9f0a, 0xff375f }, { 0x5e5ce6, 0x0a84ff }, { 0x30d158, 0x0a84ff }, { 0xbf5af2, 0xff375f },
		                                   { 0x64d2ff, 0x5e5ce6 }, { 0xffd60a, 0xff9f0a }, { 0xff6482, 0xbf5af2 } };
		const unsigned *c = pal[h % LEN(pal)];
		cairo_pattern_t *g = cairo_pattern_create_linear(x, y, x + s, y + s);
		cairo_pattern_add_color_stop_rgb(g, 0, ((c[0] >> 16) & 255) / 255.0, ((c[0] >> 8) & 255) / 255.0, (c[0] & 255) / 255.0);
		cairo_pattern_add_color_stop_rgb(g, 1, ((c[1] >> 16) & 255) / 255.0, ((c[1] >> 8) & 255) / 255.0, (c[1] & 255) / 255.0);
		cairo_rectangle(cr, x, y, s, s);
		cairo_set_source(cr, g);
		cairo_fill(cr);
		cairo_pattern_destroy(g);
		cairo_set_source_rgba(cr, 1, 1, 1, 0.85);
		if (cur >= 0 && cur < nitems && items[cur].video) {   /* 影片（還沒開始播）：膠卷框裡一個播放鍵 */
			cairo_set_line_width(cr, s * 0.03);
			pm_rrect(cr, x + s * 0.25, y + s * 0.3, s * 0.5, s * 0.4, s * 0.05, s * 0.05);
			cairo_stroke(cr);
			icon_play(cr, x + s / 2 + s * 0.01, y + s / 2, s * 0.12);
		} else icon_note(cr, x + s / 2, y + s / 2, s * 0.32);
	}
	cairo_restore(cr);
}

static void draw_button_bg(cairo_t *cr, int b, int on_dark)
{
	if (b != hover_btn) return;
	Rect r = btn[b];
	pm_rrect(cr, r.x, r.y, r.w, r.h, r.h / 2.0, r.h / 2.0);
	pm_rgba(cr, on_dark || pm_dark ? 0xffffff : 0x000000, on_dark ? 0.2 : 0.07);
	cairo_fill(cr);
}

static void draw_controls(cairo_t *cr, double top, int overlay)
{
	unsigned fg = overlay ? 0xffffff : col_text, dim = overlay ? 0xd0d0d0 : col_dim;
	if (overlay) {
		cairo_pattern_t *g = cairo_pattern_create_linear(0, top - 40, 0, H);
		cairo_pattern_add_color_stop_rgba(g, 0, 0, 0, 0, 0);
		cairo_pattern_add_color_stop_rgba(g, 1, 0, 0, 0, 0.75);
		cairo_rectangle(cr, 0, top - 40, W, H - top + 40);
		cairo_set_source(cr, g);
		cairo_fill(cr);
		cairo_pattern_destroy(g);
	} else {
		pm_rgb(cr, col_panel);
		cairo_rectangle(cr, 0, top, W, CTRL_H);
		cairo_fill(cr);
		pm_rgb(cr, col_line);
		cairo_rectangle(cr, 0, top, W, 1);
		cairo_fill(cr);
	}
	/* 進度條 */
	double dur = cur >= 0 && cur < nitems ? (loaded && info.duration > 0 ? info.duration : items[cur].dur) : 0;
	double pos = seek_preview >= 0 ? seek_preview : loaded ? eng_clock() : resume_pos;
	if (dur > 0) pos = MIN(pos, dur);
	char t1[32], t2[32];
	fmt_time(pos, t1, sizeof t1);
	if (dur > 0) fmt_time(dur, t2, sizeof t2); else snprintf(t2, sizeof t2, "--:--");
	pm_font(cr, 11.5, 0);
	double tw = MAX(pm_textw(cr, t2), pm_textw(cr, "00:00")) + 4;
	double sy = top + 22, sx0 = 20 + tw + 10, sx1 = W - 20 - tw - 10;
	pm_rgb(cr, dim);
	pm_text(cr, 20 + tw - pm_textw(cr, t1), sy, t1);
	pm_text(cr, W - 20 - tw, sy, t2);
	seek_r = (Rect){ (int)sx0, (int)sy - 9, (int)(sx1 - sx0), 18 };
	pm_rrect(cr, sx0, sy - 2, sx1 - sx0, 4, 2, 2);
	pm_rgba(cr, fg, overlay ? 0.3 : 0.15);
	cairo_fill(cr);
	double frac = dur > 0 ? CLAMP(pos / dur, 0, 1) : 0;
	if (frac > 0) {
		pm_rrect(cr, sx0, sy - 2, (sx1 - sx0) * frac, 4, 2, 2);
		pm_rgb(cr, overlay ? 0xffffff : T->sel);
		cairo_fill(cr);
	}
	if (dur > 0 && (hover_btn == -2 || seek_drag)) {
		cairo_arc(cr, sx0 + (sx1 - sx0) * frac, sy, 7, 0, 2 * M_PI);
		pm_rgb(cr, overlay ? 0xffffff : T->sel);
		cairo_fill(cr);
	}
	/* 中間的按鍵 */
	double cy = top + 62, cx = W / 2.0;
	btn[B_SHUFFLE] = (Rect){ (int)cx - 132, (int)cy - 17, 34, 34 };
	btn[B_PREV] = (Rect){ (int)cx - 76, (int)cy - 19, 38, 38 };
	btn[B_PLAY] = (Rect){ (int)cx - 23, (int)cy - 23, 46, 46 };
	btn[B_NEXT] = (Rect){ (int)cx + 38, (int)cy - 19, 38, 38 };
	btn[B_REPEAT] = (Rect){ (int)cx + 98, (int)cy - 17, 34, 34 };
	for (int b = B_SHUFFLE; b <= B_REPEAT; b++) if (b != B_PLAY) draw_button_bg(cr, b, overlay);
	pm_rgba(cr, shuffle ? (overlay ? 0xffffff : T->sel) : dim, shuffle ? 1 : 0.9);
	icon_shuffle(cr, cx - 115, cy);
	pm_rgb(cr, fg);
	icon_skip(cr, cx - 57, cy, 15, -1);
	icon_skip(cr, cx + 57, cy, 15, 1);
	pm_rgba(cr, repeat ? (overlay ? 0xffffff : T->sel) : dim, 1);
	icon_repeat(cr, cx + 115, cy, repeat == 2);
	cairo_arc(cr, cx, cy, 23, 0, 2 * M_PI);
	pm_rgb(cr, overlay ? 0xffffff : T->sel);
	cairo_fill(cr);
	if (hover_btn == B_PLAY) { cairo_arc(cr, cx, cy, 23, 0, 2 * M_PI); pm_rgba(cr, 0xffffff, 0.15); cairo_fill(cr); }
	pm_rgb(cr, overlay ? 0x000000 : 0xffffff);
	if (loaded && !paused) icon_pause(cr, cx, cy, 16); else icon_play(cr, cx + 1, cy, 17);
	/* 右邊：音量 */
	int narrow = W < 600;
	double vx = W - (narrow ? 44 : 150);
	btn[B_VOL] = (Rect){ (int)vx - 16, (int)cy - 16, 32, 32 };
	draw_button_bg(cr, B_VOL, overlay);
	pm_rgb(cr, fg);
	icon_speaker(cr, vx + 1, cy, muted || !volume ? -1 : volume < 34 ? 1 : volume < 67 ? 2 : 3);
	vol_r = (Rect){ 0, 0, 0, 0 };
	if (!narrow) {
		double x0 = vx + 22, x1 = W - 24;
		vol_r = (Rect){ (int)x0, (int)cy - 9, (int)(x1 - x0), 18 };
		pm_rrect(cr, x0, cy - 2, x1 - x0, 4, 2, 2);
		pm_rgba(cr, fg, overlay ? 0.3 : 0.15);
		cairo_fill(cr);
		double vf = muted ? 0 : volume / 100.0;
		pm_rrect(cr, x0, cy - 2, (x1 - x0) * vf, 4, 2, 2);
		pm_rgba(cr, fg, 0.75);
		cairo_fill(cr);
		cairo_arc(cr, x0 + (x1 - x0) * vf, cy, 6, 0, 2 * M_PI);
		pm_rgb(cr, overlay ? 0xffffff : pm_dark ? 0xdddddd : 0xffffff);
		cairo_fill_preserve(cr);
		pm_rgba(cr, 0x000000, 0.25);
		cairo_set_line_width(cr, 1);
		cairo_stroke(cr);
	}
	/* 左邊：播放清單、全螢幕 */
	btn[B_LIST] = (Rect){ 16, (int)cy - 16, 34, 32 };
	draw_button_bg(cr, B_LIST, overlay);
	if (list_visible()) { pm_rrect(cr, 16, cy - 16, 34, 32, 16, 16); pm_rgba(cr, overlay ? 0xffffff : T->sel, overlay ? 0.25 : 0.15); cairo_fill(cr); }
	pm_rgb(cr, list_visible() && !overlay ? T->sel : fg);
	icon_list(cr, 33, cy);
	btn[B_FULL] = (Rect){ 0, 0, 0, 0 };
	if (is_video_now()) {
		btn[B_FULL] = (Rect){ 56, (int)cy - 16, 34, 32 };
		draw_button_bg(cr, B_FULL, overlay);
		pm_rgb(cr, fg);
		icon_full(cr, 73, cy, fullscreen);
	}
}

/* ---------------- 音樂庫的資料 ---------------- */

static void music_dir(char *out, size_t n);
static void spawn_argv(char *const argv[]);

/* 目前看到的清單有幾列；每列是哪首歌（歌曲列）或第幾位歌手／第幾張專輯 */
static int lv_kind(void) { return lib_drill >= 0 ? 0 : lib_view; }   /* 0 歌曲、1 歌手、2 專輯 */

static int lv_count(void)
{
	if (lib_drill >= 0) return lib_drill_kind == 1 ? (lib_drill < nartists ? artists[lib_drill].n : 0) : (lib_drill < nalbums ? albums[lib_drill].n : 0);
	return lib_view == 0 ? nlib : lib_view == 1 ? nartists : nalbums;
}

/* 歌曲列 → lib 的索引 */
static int lv_song(int r)
{
	if (lib_drill >= 0) {
		if (lib_drill_kind == 1) return lib_drill < nartists ? artists[lib_drill].first + r : -1;
		return lib_drill < nalbums ? by_album[albums[lib_drill].first + r] : -1;
	}
	return lib_view == 0 ? r : -1;
}

static const char *artist_label(const char *a) { return !a[0] ? _("未知的歌手") : a[0] == 1 ? _("多位歌手") : a; }

static void lib_start(void)
{
	if (lib_started) return;
	lib_started = 1;
	char d[PATH_MAX];
	music_dir(d, sizeof d);
	lib_scan(d);
}

/* 用音樂庫裡的歌換掉播放清單，從第 start 首開始播；enqueue = 加在後面 */
static void play_songs(const int *idx, int n, int start, int enqueue)
{
	if (!n) return;
	if (!enqueue) { stop_playback(); clear_items(); }
	int first = nitems;
	for (int i = 0; i < n && nitems < 20000; i++) {
		const Song *g = &lib[idx[i]];
		if (nitems == icap) { icap = MAX(64, icap * 2); items = realloc(items, (size_t)icap * sizeof *items); }
		Item *it = &items[nitems++];
		memset(it, 0, sizeof *it);
		it->path = strdup(g->path);
		snprintf(it->title, sizeof it->title, "%s", g->title);
		snprintf(it->artist, sizeof it->artist, "%s", g->artist);
		snprintf(it->album, sizeof it->album, "%s", g->album);
		it->dur = g->dur;
		it->id = next_id++;
		it->meta = 2;   /* 音樂庫已經讀過了，不用再讀 */
	}
	cur = -1;
	build_order();
	if (!enqueue || !loaded) { fails = 0; play_item(first + MAX(0, start), 0, 0); }
	else { char m[96]; snprintf(m, sizeof m, _("已加入 %d 首到播放清單"), n); say(m); }
	dirty = 1;
}

/* 目前清單（某位歌手、某張專輯或全部歌曲）的所有歌 */
static int *lv_all_songs(int *n)
{
	int c = lv_count();
	int *v = malloc((size_t)MAX(1, c) * sizeof *v);
	*n = 0;
	if (lv_kind() == 0) for (int r = 0; r < c; r++) { int k = lv_song(r); if (k >= 0) v[(*n)++] = k; }
	return v;
}

/* 一位歌手或一張專輯的所有歌 */
static int *group_songs(int kind, int g, int *n)
{
	*n = 0;
	if (kind == 1 && g >= 0 && g < nartists) {
		int *v = malloc((size_t)artists[g].n * sizeof *v);
		for (int i = 0; i < artists[g].n; i++) v[(*n)++] = artists[g].first + i;
		return v;
	}
	if (kind == 2 && g >= 0 && g < nalbums) {
		int *v = malloc((size_t)albums[g].n * sizeof *v);
		for (int i = 0; i < albums[g].n; i++) v[(*n)++] = by_album[albums[g].first + i];
		return v;
	}
	return NULL;
}

static void lib_activate(int r)
{
	int k = lv_kind();
	if (k == 0) {
		int n, *v = lv_all_songs(&n);
		int song = lv_song(r), start = 0;
		for (int i = 0; i < n; i++) if (v[i] == song) start = i;
		play_songs(v, n, start, 0);
		free(v);
	} else {
		lib_drill_kind = k;
		lib_drill = r;
		lib_scroll = 0;
		lib_sel = -1;
	}
	dirty = 1;
}

static void m_lib_play(const Arg *a)
{
	int n, *v;
	if (a->i < 0) { v = lv_all_songs(&n); play_songs(v, n, 0, 0); free(v); return; }
	v = group_songs(lv_kind(), a->i, &n);
	play_songs(v, n, 0, 0);
	free(v);
}

static void m_lib_enqueue(const Arg *a)
{
	int n, *v;
	if (lv_kind() == 0) { int k = lv_song(a->i); if (k < 0) return; play_songs(&k, 1, 0, 1); return; }
	v = group_songs(lv_kind(), a->i, &n);
	play_songs(v, n, 0, 1);
	free(v);
}

static void m_lib_playsong(const Arg *a) { lib_activate(a->i); }

static void m_lib_show(const Arg *a)
{
	int k = lv_song(a->i);
	if (k < 0) return;
	char dir[PATH_MAX];
	song_dir(&lib[k], dir, sizeof dir);
	char *v[] = { pm_have("pomelo-files") ? "pomelo-files" : "pomelo-open", dir, NULL };
	spawn_argv(v);
}

/* ---------------- 畫右邊的面板 ---------------- */

/* 小小的分段按鈕（播放清單／音樂庫、歌曲／歌手／專輯） */
static double draw_segments(cairo_t *cr, double x, double yc, const int *ids, const char *const *labels, int n, int on, double fs)
{
	pm_font(cr, fs, 0);
	double segw = 0;
	for (int i = 0; i < n; i++) segw = MAX(segw, pm_textw(cr, labels[i]) + 22);
	double h = fs + 13;
	pm_rrect(cr, x, yc - h / 2, segw * n, h, 7, 7);
	pm_rgb(cr, col_hover);
	cairo_fill(cr);
	for (int i = 0; i < n; i++) {
		double sx = x + i * segw;
		btn[ids[i]] = (Rect){ (int)sx, (int)(yc - h / 2), (int)segw, (int)h };
		if (i == on) {
			pm_rrect(cr, sx + 2, yc - h / 2 + 2, segw - 4, h - 4, 5.5, 5.5);
			pm_rgb(cr, pm_dark ? 0x48484a : 0xffffff);
			cairo_fill(cr);
		} else if (hover_btn == ids[i]) {
			pm_rrect(cr, sx + 2, yc - h / 2 + 2, segw - 4, h - 4, 5.5, 5.5);
			pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.05);
			cairo_fill(cr);
		}
		pm_rgb(cr, i == on ? col_text : col_dim);
		pm_text(cr, sx + (segw - pm_textw(cr, labels[i])) / 2, yc, labels[i]);
	}
	return x + segw * n;
}

static void scrollbar(cairo_t *cr, double x, double y, double h, int total, int vis, int scroll)
{
	if (total <= vis || vis <= 0) return;
	double bh = MAX(24.0, h * vis / total), by = y + (h - bh) * scroll / MAX(1, total - vis);
	pm_rrect(cr, x, by + 2, 4, bh - 4, 2, 2);
	pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.25);
	cairo_fill(cr);
}

static void mini_art(cairo_t *cr, double x, double y, double s, const char *key)
{
	unsigned h = 5381;
	for (const char *p = key; *p; p++) h = h * 33 + (unsigned char)*p;
	static const unsigned pal[][2] = { { 0xff9f0a, 0xff375f }, { 0x5e5ce6, 0x0a84ff }, { 0x30d158, 0x0a84ff }, { 0xbf5af2, 0xff375f },
	                                   { 0x64d2ff, 0x5e5ce6 }, { 0xffd60a, 0xff9f0a }, { 0xff6482, 0xbf5af2 } };
	const unsigned *c = pal[h % LEN(pal)];
	cairo_pattern_t *g = cairo_pattern_create_linear(x, y, x + s, y + s);
	cairo_pattern_add_color_stop_rgb(g, 0, ((c[0] >> 16) & 255) / 255.0, ((c[0] >> 8) & 255) / 255.0, (c[0] & 255) / 255.0);
	cairo_pattern_add_color_stop_rgb(g, 1, ((c[1] >> 16) & 255) / 255.0, ((c[1] >> 8) & 255) / 255.0, (c[1] & 255) / 255.0);
	pm_rrect(cr, x, y, s, s, 5, 5);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	cairo_set_source_rgba(cr, 1, 1, 1, 0.85);
	icon_note(cr, x + s / 2, y + s / 2, s * 0.36);
}

static cairo_surface_t *album_cover(Album *a)
{
	if (a->cover_tried) return a->cover;
	a->cover_tried = 1;
	static const char *names[] = { "cover", "folder", "front", "album", "Cover", "Folder", "Front", "AlbumArt" };
	static const char *exts[] = { "jpg", "jpeg", "png", "JPG", "PNG" };
	for (unsigned i = 0; i < LEN(names) && !a->cover; i++)
		for (unsigned k = 0; k < LEN(exts) && !a->cover; k++) {
			char p[PATH_MAX];
			snprintf(p, sizeof p, "%s/%s.%s", a->dir, names[i], exts[k]);
			if (!access(p, R_OK)) a->cover = pm_image_load_fit(p, 72, 72, 0);
		}
	return a->cover;
}

static void draw_playlist_rows(cairo_t *cr, double x, double ly, double w, double lh)
{
	int vis = (int)(lh / ROW_H);
	list_scroll = CLAMP(list_scroll, 0, MAX(0, nitems - vis));
	cairo_save(cr);
	cairo_rectangle(cr, x + 1, ly, w - 1, lh);
	cairo_clip(cr);
	for (int r = 0; r <= vis && list_scroll + r < nitems; r++) {
		int i = list_scroll + r;
		Item *it = &items[i];
		double ry = ly + r * ROW_H;
		if (i == sel || i == hover_row) {
			pm_rrect(cr, x + 8, ry + 2, w - 16, ROW_H - 4, 8, 8);
			if (i == sel) pm_rgba(cr, T->sel, pm_dark ? 0.3 : 0.14); else pm_rgb(cr, col_hover);
			cairo_fill(cr);
		}
		int playing = i == cur;
		/* 左邊：第幾首，或正在播的喇叭 */
		if (playing && loaded) {
			pm_rgb(cr, T->sel);
			if (paused) icon_pause(cr, x + 30, ry + ROW_H / 2.0, 10);
			else icon_speaker(cr, x + 31, ry + ROW_H / 2.0, 2);
		} else {
			char n[16];
			snprintf(n, sizeof n, "%d", i + 1);
			pm_font(cr, 11, 0);
			pm_rgb(cr, col_dim);
			pm_text(cr, x + 30 - pm_textw(cr, n) / 2, ry + ROW_H / 2.0, n);
		}
		char t[300], d[32] = "", b[300];
		item_title(it, t, sizeof t);
		if (it->dur > 0) fmt_time(it->dur, d, sizeof d);
		pm_font(cr, 11.5, 0);
		double dw = d[0] ? pm_textw(cr, d) : 0;
		pm_rgb(cr, col_dim);
		if (d[0]) pm_text(cr, x + w - 20 - dw, ry + ROW_H / 2.0, d);
		double tx = x + 52, maxw = w - 52 - 28 - dw;
		pm_font(cr, 13, playing);
		pm_ellipsize(cr, t, maxw, b, sizeof b);
		pm_rgb(cr, playing ? T->sel : col_text);
		const char *sub2 = it->artist[0] ? it->artist : it->video ? _("影片") : "";
		if (sub2[0]) {
			pm_text(cr, tx, ry + ROW_H / 2.0 - 8, b);
			pm_font(cr, 11, 0);
			pm_ellipsize(cr, sub2, maxw, b, sizeof b);
			pm_rgb(cr, col_dim);
			pm_text(cr, tx, ry + ROW_H / 2.0 + 9, b);
		} else pm_text(cr, tx, ry + ROW_H / 2.0, b);
	}
	cairo_restore(cr);
	if (!nitems) {
		pm_font(cr, 13, 0);
		pm_rgb(cr, col_dim);
		const char *m = _("清單是空的");
		pm_text(cr, x + (w - pm_textw(cr, m)) / 2, ly + 40, m);
	}
	scrollbar(cr, x + w - 7, ly, lh, nitems, vis, list_scroll);
}

static void two_lines(cairo_t *cr, double tx, double yc, double maxw, const char *a, const char *b, int bold, unsigned col)
{
	char buf[400];
	pm_font(cr, 13, bold);
	pm_ellipsize(cr, a, maxw, buf, sizeof buf);
	pm_rgb(cr, col);
	pm_text(cr, tx, b && b[0] ? yc - 8 : yc, buf);
	if (b && b[0]) {
		pm_font(cr, 11, 0);
		pm_ellipsize(cr, b, maxw, buf, sizeof buf);
		pm_rgb(cr, col_dim);
		pm_text(cr, tx, yc + 9, buf);
	}
}

static void draw_library_rows(cairo_t *cr, double x, double ly, double w, double lh)
{
	int total = lv_count(), vis = (int)(lh / ROW_H), kind = lv_kind();
	lib_scroll = CLAMP(lib_scroll, 0, MAX(0, total - vis));
	const char *playing_path = loaded && cur >= 0 && cur < nitems ? items[cur].path : NULL;
	cairo_save(cr);
	cairo_rectangle(cr, x + 1, ly, w - 1, lh);
	cairo_clip(cr);
	for (int r = 0; r <= vis && lib_scroll + r < total; r++) {
		int i = lib_scroll + r;
		double ry = ly + r * ROW_H, yc = ry + ROW_H / 2.0;
		if (i == lib_sel || i == hover_row) {
			pm_rrect(cr, x + 8, ry + 2, w - 16, ROW_H - 4, 8, 8);
			if (i == lib_sel) pm_rgba(cr, T->sel, pm_dark ? 0.3 : 0.14); else pm_rgb(cr, col_hover);
			cairo_fill(cr);
		}
		char sub[400], d[32] = "";
		if (kind == 0) {
			const Song *g = &lib[lv_song(i)];
			int playing = playing_path && !strcmp(playing_path, g->path);
			if (playing) { pm_rgb(cr, T->sel); icon_speaker(cr, x + 31, yc, 2); }
			else {
				char n[16];
				snprintf(n, sizeof n, "%d", lib_drill_kind == 2 && lib_drill >= 0 && g->track ? g->track : i + 1);
				pm_font(cr, 11, 0);
				pm_rgb(cr, col_dim);
				pm_text(cr, x + 30 - pm_textw(cr, n) / 2, yc, n);
			}
			if (g->dur > 0) fmt_time(g->dur, d, sizeof d);
			pm_font(cr, 11.5, 0);
			double dw = d[0] ? pm_textw(cr, d) : 0;
			pm_rgb(cr, col_dim);
			if (d[0]) pm_text(cr, x + w - 20 - dw, yc, d);
			if (lib_drill_kind == 2 && lib_drill >= 0) snprintf(sub, sizeof sub, "%s", g->artist);
			else if (g->album[0]) snprintf(sub, sizeof sub, "%s — %s", artist_label(g->artist), g->album);
			else snprintf(sub, sizeof sub, "%s", artist_label(g->artist));
			two_lines(cr, x + 52, yc, w - 80 - dw, g->title, sub, playing, playing ? T->sel : col_text);
		} else if (kind == 1) {
			const Artist *a = &artists[i];
			/* 圓形頭像：名字的第一個字 */
			cairo_arc(cr, x + 30, yc, 15, 0, 2 * M_PI);
			pm_rgba(cr, T->sel, 0.18);
			cairo_fill(cr);
			const char *nm = artist_label(a->name);
			char first[8] = "";
			int l = (unsigned char)nm[0] < 0x80 ? 1 : (unsigned char)nm[0] < 0xe0 ? 2 : (unsigned char)nm[0] < 0xf0 ? 3 : 4;
			snprintf(first, sizeof first, "%.*s", l, nm);
			if (l == 1) first[0] = (char)toupper((unsigned char)first[0]);
			pm_font(cr, 13, 1);
			pm_rgb(cr, T->sel);
			pm_text(cr, x + 30 - pm_textw(cr, first) / 2, yc, first);
			snprintf(sub, sizeof sub, _("%d 首 · %d 張專輯"), a->n, a->nalbums);
			two_lines(cr, x + 54, yc, w - 74, nm, sub, 0, col_text);
		} else {
			Album *a = &albums[i];
			cairo_surface_t *cv = album_cover(a);
			if (cv) {
				cairo_save(cr);
				pm_rrect(cr, x + 14, yc - 17, 34, 34, 5, 5);
				cairo_clip(cr);
				int cw = cairo_image_surface_get_width(cv), ch = cairo_image_surface_get_height(cv);
				cairo_translate(cr, x + 14, yc - 17);
				cairo_scale(cr, 34.0 / cw, 34.0 / ch);
				cairo_set_source_surface(cr, cv, 0, 0);
				cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
				cairo_paint(cr);
				cairo_restore(cr);
			} else mini_art(cr, x + 14, yc - 17, 34, a->dir);
			snprintf(sub, sizeof sub, _("%s · %d 首"), artist_label(a->artist), a->n);
			two_lines(cr, x + 58, yc, w - 78, album_name(a), sub, 0, col_text);
		}
	}
	cairo_restore(cr);
	if (!total) {
		pm_font(cr, 13, 0);
		pm_rgb(cr, col_dim);
		const char *m = lib_scanning ? _("正在整理音樂庫…") : _("「音樂」資料夾裡還沒有音樂");
		pm_text(cr, x + (w - pm_textw(cr, m)) / 2, ly + 40, m);
		if (!lib_scanning) {
			char d[PATH_MAX], b[PATH_MAX];
			music_dir(d, sizeof d);
			pm_font(cr, 11, 0);
			pm_ellipsize(cr, d, w - 40, b, sizeof b);
			pm_text(cr, x + (w - pm_textw(cr, b)) / 2, ly + 62, b);
			pm_font(cr, 12.5, 0);
			const char *l = _("打開「音樂」資料夾");
			double bw = pm_textw(cr, l) + 28;
			btn[B_OPENLIB] = (Rect){ (int)(x + (w - bw) / 2), (int)ly + 82, (int)bw, 30 };
			pm_rrect(cr, btn[B_OPENLIB].x, btn[B_OPENLIB].y, bw, 30, 8, 8);
			pm_rgb(cr, col_hover);
			cairo_fill(cr);
			pm_rgb(cr, col_text);
			pm_text(cr, btn[B_OPENLIB].x + 14, btn[B_OPENLIB].y + 15, l);
		}
	}
	scrollbar(cr, x + w - 7, ly, lh, total, vis, lib_scroll);
}

static void icon_refresh(cairo_t *cr, double cx, double cy)
{
	cairo_new_path(cr);
	cairo_set_line_width(cr, 1.6);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_arc(cr, cx, cy, 6.5, -M_PI * 0.35, M_PI * 1.45);
	cairo_stroke(cr);
	cairo_move_to(cr, cx + 1.5, cy - 9.5); cairo_line_to(cr, cx + 4.8, cy - 6.2); cairo_line_to(cr, cx + 0.8, cy - 4.2);
	cairo_stroke(cr);
}

static void draw_playlist(cairo_t *cr, double x, double y, double w, double h)
{
	list_r = (Rect){ (int)x, (int)y, (int)w, (int)h };
	for (int b = B_TAB_LIST; b <= B_OPENLIB; b++) btn[b] = (Rect){ 0, 0, 0, 0 };
	pm_rgb(cr, is_video_now() ? (pm_dark ? 0x1c1c1e : 0xffffff) : col_bg);
	cairo_rectangle(cr, x, y, w, h);
	cairo_fill(cr);
	pm_rgb(cr, col_line);
	cairo_rectangle(cr, x, y, 1, h);
	cairo_fill(cr);
	/* 上面：播放清單／音樂庫，右邊是數量 */
	static const int tabs[] = { B_TAB_LIST, B_TAB_LIB };
	const char *tl[] = { _("播放清單"), _("音樂庫") };
	double ex = draw_segments(cr, x + 16, y + HEAD_H / 2.0, tabs, tl, 2, panel_tab, 12.5);
	char sub[128];
	if (panel_tab == 0) {
		double total = 0;
		for (int i = 0; i < nitems; i++) total += items[i].dur;
		if (total >= 3600) snprintf(sub, sizeof sub, _("%d 項 · %d 小時 %d 分"), nitems, (int)(total / 3600), (int)(total / 60) % 60);
		else snprintf(sub, sizeof sub, _("%d 項 · %d 分鐘"), nitems, (int)(total / 60 + 0.5));
	} else if (lib_scanning) snprintf(sub, sizeof sub, _("整理中… %d 首"), lib_progress);
	else snprintf(sub, sizeof sub, _("%d 首"), nlib);
	pm_font(cr, 11.5, 0);
	char b[160];
	pm_ellipsize(cr, sub, x + w - 16 - ex - 12 - (panel_tab ? 30 : 0), b, sizeof b);
	pm_rgb(cr, col_dim);
	double sw = pm_textw(cr, b);
	pm_text(cr, x + w - 18 - (panel_tab ? 30 : 0) - sw, y + HEAD_H / 2.0, b);
	if (panel_tab == 0) {
		list_y0 = (int)(y + HEAD_H);
		draw_playlist_rows(cr, x, y + HEAD_H, w, h - HEAD_H);
		return;
	}
	/* 音樂庫：重新整理按鈕 */
	btn[B_REFRESH] = (Rect){ (int)(x + w - 42), (int)(y + HEAD_H / 2.0 - 14), 28, 28 };
	if (hover_btn == B_REFRESH) { pm_rrect(cr, btn[B_REFRESH].x, btn[B_REFRESH].y, 28, 28, 7, 7); pm_rgb(cr, col_hover); cairo_fill(cr); }
	pm_rgb(cr, lib_scanning ? col_dim : col_text);
	icon_refresh(cr, x + w - 28, y + HEAD_H / 2.0 + 1);
	/* 第二列：歌曲／歌手／專輯，或「‹ 返回」＋名稱＋播放全部 */
	double sy = y + HEAD_H + SUB_H / 2.0 - 4;
	if (lib_drill >= 0) {
		btn[B_BACK] = (Rect){ (int)x + 10, (int)(sy - 14), 30, 28 };
		if (hover_btn == B_BACK) { pm_rrect(cr, x + 10, sy - 14, 30, 28, 7, 7); pm_rgb(cr, col_hover); cairo_fill(cr); }
		pm_rgb(cr, col_text);
		cairo_new_path(cr);
		cairo_set_line_width(cr, 2);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_move_to(cr, x + 28, sy - 7); cairo_line_to(cr, x + 21, sy); cairo_line_to(cr, x + 28, sy + 7);
		cairo_stroke(cr);
		const char *pl = _("播放全部");
		pm_font(cr, 12, 0);
		double pw = pm_textw(cr, pl) + 24;
		btn[B_PLAYALL] = (Rect){ (int)(x + w - 16 - pw), (int)(sy - 13), (int)pw, 26 };
		pm_rrect(cr, btn[B_PLAYALL].x, btn[B_PLAYALL].y, pw, 26, 13, 13);
		pm_rgb(cr, T->sel);
		cairo_fill(cr);
		if (hover_btn == B_PLAYALL) { pm_rrect(cr, btn[B_PLAYALL].x, btn[B_PLAYALL].y, pw, 26, 13, 13); pm_rgba(cr, 0xffffff, 0.15); cairo_fill(cr); }
		pm_rgb(cr, 0xffffff);
		pm_text(cr, btn[B_PLAYALL].x + 12, sy, pl);
		const char *nm = lib_drill_kind == 1 ? artist_label(artists[lib_drill].name) : album_name(&albums[lib_drill]);
		pm_font(cr, 14, 1);
		pm_ellipsize(cr, nm, btn[B_PLAYALL].x - (x + 46) - 10, b, sizeof b);
		pm_rgb(cr, col_text);
		pm_text(cr, x + 46, sy, b);
	} else {
		static const int views[] = { B_LV_SONGS, B_LV_ARTISTS, B_LV_ALBUMS };
		const char *vl[] = { _("歌曲"), _("歌手"), _("專輯") };
		draw_segments(cr, x + 16, sy, views, vl, 3, lib_view, 12);
	}
	list_y0 = (int)(y + HEAD_H + SUB_H);
	draw_library_rows(cr, x, y + HEAD_H + SUB_H, w, h - HEAD_H - SUB_H);
}

static void center_text(cairo_t *cr, double cx, double y, double maxw, const char *s, double size, int bold, unsigned col)
{
	char b[600];
	pm_font(cr, size, bold);
	pm_ellipsize(cr, s, maxw, b, sizeof b);
	pm_rgb(cr, col);
	pm_text(cr, cx - pm_textw(cr, b) / 2, y, b);
}

/* 置中、自動換行的文字（中文逐字換行，英文盡量在空白處換）；回傳下一行的 y */
static double wrap_text(cairo_t *cr, double cx, double y, double maxw, const char *s, double size, int bold, unsigned col)
{
	pm_font(cr, size, bold);
	const char *p = s;
	while (*p) {
		const char *q = p, *last_sp = NULL;
		char line[400];
		while (*q) {
			const char *nx = q + 1;
			while ((*nx & 0xc0) == 0x80) nx++;
			size_t n = (size_t)(nx - p);
			if (n >= sizeof line) break;
			memcpy(line, p, n); line[n] = 0;
			if (pm_textw(cr, line) > maxw && q > p) break;
			if (*q == ' ') last_sp = q;
			q = nx;
		}
		if (*q && last_sp && last_sp > p && (unsigned char)*q < 0x80) q = last_sp + 1;   /* 英文單字不要從中間切開 */
		size_t n = (size_t)(q - p);
		if (n >= sizeof line) n = sizeof line - 1;
		memcpy(line, p, n); line[n] = 0;
		while (n && line[n - 1] == ' ') line[--n] = 0;
		pm_rgb(cr, col);
		pm_text(cr, cx - pm_textw(cr, line) / 2, y, line);
		y += size * 1.65;
		p = q;
		while (*p == ' ') p++;
	}
	return y;
}

/* 這台電腦的 ffmpeg 少了解碼器：說明是哪一種、怎麼補上（apt 與 dnf 不一樣），其他格式照樣能播 */
static void draw_codec_notice(cairo_t *cr, double cx, double y, double maxw, int dark)
{
	char names[96] = "", l1[200];
	if (miss_v) snprintf(names, sizeof names, "%s", codec_label(info.vcodec));
	if (miss_a) snprintf(names + strlen(names), sizeof names - strlen(names), "%s%s", names[0] ? "、" : "", codec_label(info.acodec));
	snprintf(l1, sizeof l1, _("這台電腦的 ffmpeg 不能解 %s"), names);
	unsigned c1 = dark ? 0xeeeeee : col_text, c2 = dark ? 0xaaaaaa : col_dim;
	maxw = MIN(maxw, 560);
	y = wrap_text(cr, cx, y, maxw, l1, 16, 1, c1) + 6;
	if (pm_pkg_kind() == PM_PKG_DNF) {
		int h264 = miss_v && !strcmp(info.vcodec, "h264"), full = (miss_v && !h264) || miss_a;
		if (h264) {
			y = wrap_text(cr, cx, y, maxw, _("H.264 要靠 Cisco 免費提供的 openh264，請安裝："), 12.5, 0, c2);
			y = wrap_text(cr, cx, y + 2, maxw, "sudo dnf install openh264", 12.5, 1, c1) + 4;
		}
		if (full) {
			y = wrap_text(cr, cx, y, maxw, _("Fedora、Rocky 的 ffmpeg-free 因為專利授權，沒有這種編碼的解碼器。啟用 RPM Fusion 套件庫後，執行："), 12.5, 0, c2);
			y = wrap_text(cr, cx, y + 2, maxw, "sudo dnf swap ffmpeg-free ffmpeg --allowerasing", 12.5, 1, c1);
		}
	} else {
		y = wrap_text(cr, cx, y, maxw, _("這個 ffmpeg 版本少了這個解碼器，請安裝完整版的 ffmpeg："), 12.5, 0, c2);
		y = wrap_text(cr, cx, y + 2, maxw, "sudo apt install ffmpeg", 12.5, 1, c1);
	}
	wrap_text(cr, cx, y + 10, maxw, _("VP9、AV1、Opus、Vorbis、MP3、FLAC 的檔案不受影響，照樣能播"), 12, 0, c2);
}

static void pill_button(cairo_t *cr, int b, double cx, double y, const char *label, int primary)
{
	pm_font(cr, 13, 0);
	double w = pm_textw(cr, label) + 32, h = 32;
	btn[b] = (Rect){ (int)(cx - w / 2), (int)y, (int)w, (int)h };
	pm_rrect(cr, cx - w / 2, y, w, h, 8, 8);
	if (primary) pm_rgb(cr, T->sel); else pm_rgb(cr, col_hover);
	cairo_fill(cr);
	if (hover_btn == b) { pm_rrect(cr, cx - w / 2, y, w, h, 8, 8); pm_rgba(cr, primary ? 0xffffff : 0x000000, 0.1); cairo_fill(cr); }
	pm_rgb(cr, primary ? 0xffffff : col_text);
	pm_text(cr, cx - pm_textw(cr, label) / 2, y + h / 2, label);
}

static void draw(void)
{
	Paint p;
	cairo_t *cr = wl ? pmwl_begin(wl, &W, &H) : pm_paint_begin(&p, win, W, H);
	int video = is_video_now();
	pm_rgb(cr, video ? 0x000000 : col_bg);
	cairo_paint(cr);
	for (int b = B_INSTALL; b <= B_VIDEODIR; b++) btn[b] = (Rect){ 0, 0, 0, 0 };
	list_r = (Rect){ 0, 0, 0, 0 };
	int lv = list_visible();
	double ctrl_top = H - CTRL_H;
	double main_h = fullscreen && video ? H : ctrl_top;
	double list_w = lv ? (video ? MIN(360, W * 0.45) : (W >= 720 ? W - MIN(400, W * 0.42) : W)) : 0;
	double area_w = W - (video ? 0 : list_w);
	if (video) {
		/* 影片：等比例放大到整個區域 */
		if (have_frame && vframe) {
			double k = MIN(W / (double)vw, main_h / (double)vh);
			double dw = vw * k, dh = vh * k, x0 = (W - dw) / 2, y0 = (main_h - dh) / 2;
			cairo_save(cr);
			cairo_translate(cr, x0, y0);
			cairo_scale(cr, k, k);
			cairo_set_source_surface(cr, vframe, 0, 0);
			cairo_pattern_set_filter(cairo_get_source(cr), fabs(k - 1) < 0.01 ? CAIRO_FILTER_FAST : CAIRO_FILTER_BILINEAR);
			cairo_paint(cr);
			cairo_restore(cr);
		}
	} else if (cur >= 0 && cur < nitems && (!lv || W >= 720)) {
		/* 音樂：封面、歌名、歌手 */
		double cs = MIN(area_w - 80, main_h - 150);
		cs = MAX(cs, 80);
		double cx = area_w / 2, y0 = MAX(24, (main_h - cs - 90) / 2);
		if (miss_a && !info.has_video) {
			draw_codec_notice(cr, cx, main_h / 2 - 60, area_w - 40, 0);
		} else if (info.need_ffmpeg) {
			center_text(cr, cx, main_h / 2 - 52, area_w - 40, _("播放這種檔案需要 ffmpeg"), 16, 1, col_text);
			center_text(cr, cx, main_h / 2 - 26, area_w - 40, _("M4A、AAC 和影片都要用 ffmpeg 解碼"), 12, 0, col_dim);
			center_text(cr, cx, main_h / 2 - 8, area_w - 40, _("MP3、FLAC、Ogg、Opus、WAV 不用安裝，現在就能播"), 12, 0, col_dim);
			pill_button(cr, B_INSTALL, cx, main_h / 2 + 14, _("安裝 ffmpeg"), 1);
		} else {
			draw_art(cr, cx - cs / 2, y0, cs);
			char t[300];
			item_title(&items[cur], t, sizeof t);
			center_text(cr, cx, y0 + cs + 30, area_w - 40, t, 17, 1, col_text);
			char sub[600] = "";
			if (items[cur].artist[0] && items[cur].album[0]) snprintf(sub, sizeof sub, "%s — %s", items[cur].artist, items[cur].album);
			else snprintf(sub, sizeof sub, "%s", items[cur].artist[0] ? items[cur].artist : items[cur].album);
			if (sub[0]) center_text(cr, cx, y0 + cs + 56, area_w - 40, sub, 13, 0, col_dim);
		}
	} else if (!nitems) {
		double cx = area_w / 2, y = main_h / 2 - 50;
		pm_rgb(cr, col_dim);
		icon_note(cr, cx, y - 30, 44);
		center_text(cr, cx, y + 20, area_w - 40, _("在檔案管理員裡按兩下音樂或影片就會開始播放"), 14, 0, col_text);
		center_text(cr, cx, y + 44, area_w - 40, _("也可以在資料夾上按右鍵，選「用影音播放器播放」"), 12, 0, col_dim);
		pill_button(cr, B_MUSICDIR, cx - 80, y + 72, _("播放「音樂」資料夾"), 1);
		pill_button(cr, B_VIDEODIR, cx + 80, y + 72, _("打開「影片」資料夾"), 0);
		/* 兩個按鈕不要疊在一起 */
		if (btn[B_MUSICDIR].x + btn[B_MUSICDIR].w + 10 > btn[B_VIDEODIR].x) {
			double gap = btn[B_MUSICDIR].x + btn[B_MUSICDIR].w + 10 - btn[B_VIDEODIR].x;
			btn[B_MUSICDIR].x -= (int)(gap / 2); btn[B_VIDEODIR].x += (int)(gap / 2);
			pm_rgb(cr, col_bg);
			cairo_rectangle(cr, 0, y + 70, area_w, 36);
			cairo_fill(cr);
			pill_button(cr, B_MUSICDIR, btn[B_MUSICDIR].x + btn[B_MUSICDIR].w / 2.0, y + 72, _("播放「音樂」資料夾"), 1);
			pill_button(cr, B_VIDEODIR, btn[B_VIDEODIR].x + btn[B_VIDEODIR].w / 2.0, y + 72, _("打開「影片」資料夾"), 0);
		}
	}
	if (video && loaded && (miss_v || eng_video_failed())) {
		/* 畫面解不出來（聲音可能照樣在播） */
		if (miss_v) {
			pm_rgb(cr, 0x000000);
			cairo_rectangle(cr, 0, 0, W, main_h);
			cairo_fill(cr);
			draw_codec_notice(cr, W / 2.0, main_h / 2 - 50, W - 40, 1);
		}
		else {
			char m[200];
			snprintf(m, sizeof m, _("無法顯示這部影片的畫面（%s 編碼）"), info.vcodec[0] ? codec_label(info.vcodec) : "?");
			center_text(cr, W / 2.0, main_h / 2 - 22, W - 40, m, 15, 1, 0xdddddd);
			center_text(cr, W / 2.0, main_h / 2 + 4, W - 40, _("檔案可能已損壞，或這台電腦的 ffmpeg 不支援這種編碼"), 12.5, 0, 0xaaaaaa);
		}
	} else if (video && !have_frame && loaded) {
		const char *m = _("正在載入…");
		center_text(cr, W / 2.0, main_h / 2, W - 40, m, 14, 0, 0xbbbbbb);
	}
	if (lv) draw_playlist(cr, W - list_w, 0, list_w, (fullscreen && video ? H - CTRL_H : ctrl_top));
	if (!(fullscreen && video)) draw_controls(cr, ctrl_top, 0);
	else if (controls_shown) draw_controls(cr, ctrl_top, 1);
	if (miss_a && info.has_video && loaded) {
		char m[200];
		snprintf(m, sizeof m, _("沒有聲音：這台電腦的 ffmpeg 不能解 %s"), codec_label(info.acodec));
		pm_font(cr, 11.5, 0);
		double tw = pm_textw(cr, m);
		pm_rrect(cr, 12, 12, tw + 24, 26, 13, 13);
		pm_rgba(cr, 0x000000, 0.6);
		cairo_fill(cr);
		pm_rgb(cr, 0xffffff);
		pm_text(cr, 24, 25, m);
	} else 	if (out_failed && loaded && !paused && info.has_audio) {
		const char *m = _("沒有聲音輸出（音效服務沒有在執行）");
		pm_font(cr, 11.5, 0);
		double tw = pm_textw(cr, m);
		pm_rrect(cr, 12, 12, tw + 24, 26, 13, 13);
		pm_rgba(cr, 0x000000, 0.6);
		cairo_fill(cr);
		pm_rgb(cr, 0xffffff);
		pm_text(cr, 24, 25, m);
	}
	if (toast_until > pm_now_ms()) {
		pm_font(cr, 13, 0);
		char b[300];
		pm_ellipsize(cr, toast, W - 80, b, sizeof b);
		double tw = pm_textw(cr, b), ty = (fullscreen && video ? H : ctrl_top) - 54;
		pm_rrect(cr, (W - tw) / 2 - 16, ty, tw + 32, 34, 17, 17);
		pm_rgba(cr, 0x000000, 0.75);
		cairo_fill(cr);
		pm_rgb(cr, 0xffffff);
		pm_text(cr, (W - tw) / 2, ty + 17, b);
	}
	if (wl) { if (video && !paused) pmwl_frame_request(wl); pmwl_end(wl, cr); return; }
	pm_paint_end(&p, cr, 0, 0);
	XFlush(dpy);
}

/* ------------------------------------------------------------------ */
/* 事件                                                                */
/* ------------------------------------------------------------------ */

static void hide_cursor(void) { if (wl) pmwl_cursor(wl, PMWL_CURSOR_HIDDEN); else XDefineCursor(dpy, win, blank_cursor); cursor_hidden = 1; }
static void show_cursor(void) { if (wl) pmwl_cursor(wl, PMWL_CURSOR_DEFAULT); else XUndefineCursor(dpy, win); cursor_hidden = 0; }

static long fs_toggled;
static void set_fullscreen(int on)
{
	if (on == fullscreen) return;
	fs_toggled = pm_now_ms();
	fullscreen = on;
	if (wl) pmwl_fullscreen(wl, on, -1);
	else {
		XEvent ev = { .type = ClientMessage };
		ev.xclient.window = win;
		ev.xclient.message_type = a_state;
		ev.xclient.format = 32;
		ev.xclient.data.l[0] = on ? 1 : 0;
		ev.xclient.data.l[1] = (long)a_fs;
		ev.xclient.data.l[3] = 1;
		XSendEvent(dpy, pm_root, False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
	}
	controls_shown = 1;
	controls_hide_at = pm_now_ms() + 2500;
	if (!on && cursor_hidden) { show_cursor(); }
	dirty = 1;
}

static void raise_window(void)
{
	if (wl) {
		PmwToplevel t[64];
		int n = pmwl_toplevels(t, 64);
		for (int i = 0; i < n; i++) if (!strcmp(t[i].app_id, "pomelo-player")) { pmwl_toplevel_do(t[i].id, PMWL_TL_ACTIVATE); return; }
		return;
	}
	XMapRaised(dpy, win);
	XEvent ev = { .type = ClientMessage };
	ev.xclient.window = win;
	ev.xclient.message_type = a_active;
	ev.xclient.format = 32;
	ev.xclient.data.l[0] = 2;
	XSendEvent(dpy, pm_root, False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
}

static void spawn_argv(char *const argv[])
{
	if (fork() == 0) {
		if (fork() == 0) {
			setsid();
			if (dpy) close(ConnectionNumber(dpy));
			execvp(argv[0], argv);
			_exit(127);
		}
		_exit(0);
	}
	wait(NULL);
}

/* XDG 使用者資料夾（音樂、影片） */
static void xdg_dir(const char *key, const char *fallback, char *out, size_t n)
{
	const char *home = getenv("HOME") ? getenv("HOME") : "/";
	snprintf(out, n, "%s/%s", home, fallback);
	char cfg[PATH_MAX], line[PATH_MAX];
	const char *xc = getenv("XDG_CONFIG_HOME");
	if (xc && *xc) snprintf(cfg, sizeof cfg, "%s/user-dirs.dirs", xc); else snprintf(cfg, sizeof cfg, "%s/.config/user-dirs.dirs", home);
	FILE *f = fopen(cfg, "r");
	size_t kl = strlen(key);
	while (f && fgets(line, sizeof line, f)) {
		if (strncmp(line, key, kl) || line[kl] != '=') continue;
		char *v = line + kl + 1;
		v[strcspn(v, "\n")] = 0;
		if (*v == '"') { v++; v[strcspn(v, "\"")] = 0; }
		if (!strncmp(v, "$HOME", 5)) snprintf(out, n, "%s%s", home, v + 5); else snprintf(out, n, "%s", v);
	}
	if (f) fclose(f);
}

static void music_dir(char *out, size_t n) { xdg_dir("XDG_MUSIC_DIR", "Music", out, n); }

static void play_folder(const char *key, const char *fallback, int open_in_files)
{
	char d[PATH_MAX];
	xdg_dir(key, fallback, d, sizeof d);
	if (open_in_files) { char *v[] = { pm_have("pomelo-files") ? "pomelo-files" : "pomelo-open", d, NULL }; spawn_argv(v); return; }
	char *v[] = { d };
	last_open_ms = 0;
	open_paths(v, 1, 0);
}

static void m_play(const Arg *a) { play_item(a->i, 0, 0); }
static void m_remove(const Arg *a) { remove_item(a->i); }
static void m_clear(const Arg *a) { (void)a; stop_playback(); clear_items(); build_order(); dirty = 1; }
static void m_show(const Arg *a)
{
	if (a->i < 0 || a->i >= nitems) return;
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", items[a->i].path);
	char *sl = strrchr(dir, '/');
	if (sl && sl != dir) *sl = 0;
	char *v[] = { pm_have("pomelo-files") ? "pomelo-files" : "pomelo-open", dir, NULL };
	spawn_argv(v);
}
static void m_full(const Arg *a) { (void)a; set_fullscreen(!fullscreen); }
static void m_subsel(const Arg *a) { select_sub(a->i); }
static void m_list(const Arg *a) { (void)a; show_list = !list_visible(); dirty = 1; }

/* 滑鼠下面是清單的第幾列（播放清單或音樂庫，看 panel_tab） */
static int row_at(int x, int y)
{
	if (!list_r.w || x < list_r.x || x >= list_r.x + list_r.w || y < list_y0 || y >= list_r.y + list_r.h) return -1;
	int r = (y - list_y0) / ROW_H;
	if (panel_tab == 0) { int i = list_scroll + r; return i < nitems ? i : -1; }
	int i = lib_scroll + r;
	return i < lv_count() ? i : -1;
}

static int btn_at(int x, int y)
{
	if (fullscreen && is_video_now() && !controls_shown) return -1;
	for (int b = 0; b < NBTN; b++)
		if (btn[b].w && x >= btn[b].x && x < btn[b].x + btn[b].w && y >= btn[b].y && y < btn[b].y + btn[b].h) return b;
	if (seek_r.w && x >= seek_r.x - 6 && x < seek_r.x + seek_r.w + 6 && y >= seek_r.y && y < seek_r.y + seek_r.h) return -2;
	if (vol_r.w && x >= vol_r.x - 6 && x < vol_r.x + vol_r.w + 6 && y >= vol_r.y && y < vol_r.y + vol_r.h) return -3;
	return -1;
}

static double seek_at(int x)
{
	double dur = loaded ? (info.duration > 0 ? info.duration : items[cur].dur) : 0;
	return dur * CLAMP((x - seek_r.x) / (double)MAX(1, seek_r.w), 0, 1);
}

static void press_btn(int b)
{
	switch (b) {
	case B_PLAY: toggle_play(); break;
	case B_PREV: prev_track(); break;
	case B_NEXT: next_track(0); break;
	case B_SHUFFLE: shuffle = !shuffle; build_order(); pm_conf_set_int("player.shuffle", shuffle); say(shuffle ? _("隨機播放：開") : _("隨機播放：關")); break;
	case B_REPEAT: repeat = (repeat + 1) % 3; pm_conf_set_int("player.repeat", repeat); say(repeat == 0 ? _("重複：關") : repeat == 1 ? _("重複：整個清單") : _("重複：這一首")); break;
	case B_VOL: muted = !muted; eng_volume(volume, muted); break;
	case B_LIST: m_list(NULL); break;
	case B_FULL: set_fullscreen(!fullscreen); break;
	case B_INSTALL: install_ffmpeg(); break;
	case B_MUSICDIR: play_folder("XDG_MUSIC_DIR", "Music", 0); break;
	case B_TAB_LIST: panel_tab = 0; hover_row = -1; pm_conf_set_int("player.panel", 0); break;
	case B_TAB_LIB: panel_tab = 1; hover_row = -1; lib_start(); pm_conf_set_int("player.panel", 1); break;
	case B_LV_SONGS: case B_LV_ARTISTS: case B_LV_ALBUMS: lib_view = b - B_LV_SONGS; lib_scroll = 0; lib_sel = -1; break;
	case B_BACK: lib_drill = -1; lib_scroll = 0; lib_sel = -1; break;
	case B_PLAYALL: { Arg a = { .i = -1 }; m_lib_play(&a); break; }
	case B_REFRESH: lib_started = 0; lib_start(); break;
	case B_OPENLIB: { char d[PATH_MAX]; music_dir(d, sizeof d); mkdir(d, 0755); char *v[] = { pm_have("pomelo-files") ? "pomelo-files" : "pomelo-open", d, NULL }; spawn_argv(v); break; }
	case B_VIDEODIR: play_folder("XDG_VIDEOS_DIR", "Videos", 1); break;
	}
	dirty = 1;
}

static void show_controls(void)
{
	if (cursor_hidden) show_cursor();
	if (!controls_shown) { controls_shown = 1; dirty = 1; }
	controls_hide_at = pm_now_ms() + 2500;
}

static void keypress(XKeyEvent *e)
{
	char buf[16];
	KeySym ks = NoSymbol;
	KeySym k0;
	if (pmwl_xkey(e, buf, sizeof buf, &ks, &k0) < 0) { XLookupString(e, buf, sizeof buf, &ks, NULL); k0 = XLookupKeysym(e, 0); }
	int ctrl = !!(e->state & (ControlMask | Mod4Mask)), shift = !!(e->state & ShiftMask);
	show_controls();
	if (ctrl) {
		if (k0 == XK_w || k0 == XK_q) exit(0);
		return;
	}
	double pos = loaded ? eng_clock() : 0;
	switch (ks) {
	case XK_space: case XK_k: case XK_K: toggle_play(); return;
	case XK_Left: seek_to(pos - (shift ? 30 : 5)); return;
	case XK_Right: seek_to(pos + (shift ? 30 : 5)); return;
	case XK_Up: case XK_Down: {
		set_volume(volume + (ks == XK_Up ? 5 : -5));
		char m[64];
		snprintf(m, sizeof m, _("音量 %d%%"), volume);
		say(m);
		return;
	}
	case XK_m: case XK_M: muted = !muted; eng_volume(volume, muted); say(muted ? _("靜音") : _("取消靜音")); return;
	case XK_n: case XK_N: case XK_Page_Down: next_track(0); return;
	case XK_p: case XK_P: case XK_Page_Up: prev_track(); return;
	case XK_f: case XK_F: case XK_F11: if (is_video_now()) set_fullscreen(!fullscreen); return;
	case XK_Escape:
		if (fullscreen) set_fullscreen(0);
		else if (panel_tab == 1 && lib_drill >= 0) { lib_drill = -1; lib_scroll = 0; lib_sel = -1; }
		return;
	case XK_l: case XK_L: m_list(NULL); return;
	case XK_s: case XK_S: press_btn(B_SHUFFLE); return;
	case XK_r: case XK_R: press_btn(B_REPEAT); return;
	case XK_Home: seek_to(0); return;
	case XK_v: case XK_V: case XK_c: case XK_C: if (is_video_now()) toggle_subs(); return;
	case XK_Delete: if (sel >= 0 && panel_tab == 0) remove_item(sel); return;
	case XK_Return: case XK_KP_Enter:
		if (panel_tab == 1 && lib_sel >= 0 && list_visible()) lib_activate(lib_sel);
		else if (sel >= 0 && list_visible()) play_item(sel, 0, 0);
		return;
	case XK_BackSpace: if (panel_tab == 1 && lib_drill >= 0) { lib_drill = -1; lib_scroll = 0; lib_sel = -1; } return;
	case XK_bracketleft: if (sel > 0) sel--; return;
	case XK_bracketright: if (sel < nitems - 1) sel++; return;
	}
	if (ks >= XK_0 && ks <= XK_9 && loaded) {   /* 0～9：跳到 0%～90% */
		double dur = info.duration > 0 ? info.duration : items[cur].dur;
		if (dur > 0) seek_to(dur * (ks - XK_0) / 10.0);
	}
}

static void m_toggle(const Arg *a) { (void)a; toggle_play(); }
static void m_prev(const Arg *a) { (void)a; prev_track(); }
static void m_next(const Arg *a) { (void)a; next_track(0); }
static void m_shuffle(const Arg *a) { (void)a; press_btn(B_SHUFFLE); }
static void m_repeat(const Arg *a) { (void)a; press_btn(B_REPEAT); }
static void m_mute(const Arg *a) { (void)a; muted = !muted; eng_volume(volume, muted); say(muted ? _("靜音") : _("取消靜音")); dirty = 1; }
static void m_musicdir(const Arg *a) { (void)a; play_folder("XDG_MUSIC_DIR", "Music", 0); }
static void m_videodir(const Arg *a) { (void)a; play_folder("XDG_VIDEOS_DIR", "Videos", 1); }
static void m_showcur(const Arg *a) { (void)a; Arg b = { .i = cur }; m_show(&b); }

/* 影片畫面、封面區、空白處的右鍵選單：播放控制、全螢幕、字幕、清單 */
static void show_stage_menu(int xr, int yr)
{
	static char labels[12][230], l_shuf[96], l_rep[96], l_mute[96], l_off[96], l_full[96], l_list[96], l_play[96];
	MenuItem m[32];
	int k = 0, video = is_video_now();
	if (nitems) {
		snprintf(l_play, sizeof l_play, "%s", loaded && !paused ? _("暫停") : _("播放"));
		m[k++] = (MenuItem){ l_play, m_toggle, { 0 } };
		m[k++] = (MenuItem){ N_("上一首"), m_prev, { 0 } };
		m[k++] = (MenuItem){ N_("下一首"), m_next, { 0 } };
		m[k++] = (MenuItem){ NULL, NULL, { 0 } };
	}
	if (video) {
		snprintf(l_full, sizeof l_full, "%s", fullscreen ? _("離開全螢幕") : _("全螢幕"));
		m[k++] = (MenuItem){ l_full, m_full, { 0 } };
	}
	snprintf(l_list, sizeof l_list, "%s", list_visible() ? _("隱藏播放清單") : _("顯示播放清單"));
	m[k++] = (MenuItem){ l_list, m_list, { 0 } };
	if (nitems) {
		m[k++] = (MenuItem){ NULL, NULL, { 0 } };
		snprintf(l_shuf, sizeof l_shuf, "%s%s", shuffle ? "✓ " : "　 ", _("隨機播放"));
		snprintf(l_rep, sizeof l_rep, "%s%s", repeat ? "✓ " : "　 ", repeat == 2 ? _("重複這一首") : repeat == 1 ? _("重複整個清單") : _("重複播放"));
		snprintf(l_mute, sizeof l_mute, "%s%s", muted ? "✓ " : "　 ", _("靜音"));
		m[k++] = (MenuItem){ l_shuf, m_shuffle, { 0 } };
		m[k++] = (MenuItem){ l_rep, m_repeat, { 0 } };
		m[k++] = (MenuItem){ l_mute, m_mute, { 0 } };
	}
	if (video) {
		m[k++] = (MenuItem){ NULL, NULL, { 0 } };
		if (!nsubtr) m[k++] = (MenuItem){ N_("這部影片沒有字幕"), NULL, { 0 } };
		else {
			snprintf(l_off, sizeof l_off, "%s%s", sub_cur < 0 ? "✓ " : "　 ", _("關閉字幕"));
			m[k++] = (MenuItem){ l_off, m_subsel, { .i = -1 } };
			for (int i = 0; i < nsubtr && i < 12 && k < (int)LEN(m) - 4; i++) {
				snprintf(labels[i], sizeof labels[0], "%s%s", i == sub_cur ? "✓ " : "　 ", subtr[i].label);
				m[k++] = (MenuItem){ labels[i], m_subsel, { .i = i } };
			}
		}
	}
	if (cur >= 0 && cur < nitems) {
		m[k++] = (MenuItem){ NULL, NULL, { 0 } };
		m[k++] = (MenuItem){ N_("在檔案管理員中顯示"), m_showcur, { 0 } };
	}
	if (nitems) m[k++] = (MenuItem){ N_("清除播放清單"), m_clear, { 0 } };
	if (!nitems) {
		m[k++] = (MenuItem){ NULL, NULL, { 0 } };
		m[k++] = (MenuItem){ N_("播放「音樂」資料夾"), m_musicdir, { 0 } };
		m[k++] = (MenuItem){ N_("打開「影片」資料夾"), m_videodir, { 0 } };
	}
	PMWL_POPUP(wl, m, k, xr, yr);
}

static void bpress(XButtonEvent *e)
{
	show_controls();
	int b = btn_at(e->x, e->y);
	int row = row_at(e->x, e->y);
	if (e->button == 4 || e->button == 5) {
		int d = e->button == 4 ? -1 : 1;
		if (row >= 0 || (list_r.w && e->x >= list_r.x && e->y < list_r.y + list_r.h)) { if (panel_tab) lib_scroll += d * 3; else list_scroll += d * 3; }
		else if (b == -2 && loaded) seek_to(eng_clock() - d * 5);
		else set_volume(volume - d * 5);
		return;
	}
	if (e->button == 3) {
		if (row >= 0 && panel_tab == 1) {
			lib_sel = row;
			if (lv_kind() == 0) {
				MenuItem m[] = {
					{ N_("播放"), m_lib_playsong, { .i = row } },
					{ N_("加到播放清單"), m_lib_enqueue, { .i = row } },
					{ N_("在檔案管理員中顯示"), m_lib_show, { .i = row } },
				};
				PMWL_POPUP(wl, m, LEN(m), e->x_root, e->y_root);
			} else {
				MenuItem m[] = {
					{ N_("播放"), m_lib_play, { .i = row } },
					{ N_("加到播放清單"), m_lib_enqueue, { .i = row } },
				};
				PMWL_POPUP(wl, m, LEN(m), e->x_root, e->y_root);
			}
		} else if (row >= 0) {
			sel = row;
			MenuItem m[] = {
				{ N_("播放"), m_play, { .i = row } },
				{ N_("從清單移除"), m_remove, { .i = row } },
				{ N_("在檔案管理員中顯示"), m_show, { .i = row } },
				{ NULL, NULL, { 0 } },
				{ N_("清除播放清單"), m_clear, { 0 } },
			};
			PMWL_POPUP(wl, m, LEN(m), e->x_root, e->y_root);
		} else show_stage_menu(e->x_root, e->y_root);
		return;
	}
	if (e->button != 1) return;
	if (b == -2 && loaded) { seek_drag = 1; seek_preview = seek_at(e->x); return; }
	if (b == -3) { vol_drag = 1; set_volume_ex((int)lround(100.0 * (e->x - vol_r.x) / MAX(1, vol_r.w)), 0); return; }
	if (b >= 0) { press_btn(b); return; }
	if (row >= 0 && panel_tab == 1) {
		/* 音樂庫：歌曲按兩下播放，歌手／專輯按一下就點進去 */
		if (lv_kind() != 0) { lib_activate(row); return; }
		if (e->time - last_click < 400 && last_click_row == row + 100000) { lib_activate(row); last_click = 0; }
		else { lib_sel = row; last_click = e->time; last_click_row = row + 100000; }
		return;
	}
	if (row >= 0) {
		if (e->time - last_click < 400 && last_click_row == row) { play_item(row, 0, 0); last_click = 0; }
		else { sel = row; last_click = e->time; last_click_row = row; }
		return;
	}
	/* 影片畫面：按一下暫停／繼續，按兩下全螢幕 */
	if (is_video_now() && e->y < (fullscreen ? H - (controls_shown ? CTRL_H : 0) : H - CTRL_H) && (!list_r.w || e->x < list_r.x)) {
		if (e->time - last_click < 350 && last_click_row == -5) { set_fullscreen(!fullscreen); toggle_play(); last_click = 0; }
		else { toggle_play(); last_click = e->time; last_click_row = -5; }
	}
}

/* 原生：觸控板、滾輪的精細捲動（1/256 像素，滾輪一格 15 像素）：清單照一格 3 列的比例、音量一格 5%（累積到整數才動），
 * 進度列上一格 5 秒（累積到一格才跳，免得每個小量都重新解碼） */
static void scroll_fine(const PmwEvent *e)
{
	static double acc_list, acc_vol, acc_seek;
	double notch = e->h / (15.0 * 256.0);   /* 往下為正 */
	if (!notch) return;
	show_controls();
	int b = btn_at(e->x, e->y), row = row_at(e->x, e->y);
	if (row >= 0 || (list_r.w && e->x >= list_r.x && e->y < list_r.y + list_r.h)) {
		acc_list += notch * 3;
		int d = (int)acc_list;
		if (d) { acc_list -= d; if (panel_tab) lib_scroll += d; else list_scroll += d; dirty = 1; }
	} else if (b == -2 && loaded) {
		acc_seek += notch;
		if (acc_seek >= 1 || acc_seek <= -1) { int d = (int)acc_seek; acc_seek -= d; seek_to(eng_clock() - d * 5); }
	} else {
		acc_vol -= notch * 5;
		int d = (int)acc_vol;
		if (d) { acc_vol -= d; set_volume(volume + d); dirty = 1; }
	}
}

static void brelease(XButtonEvent *e)
{
	if (e->button != 1) return;
	if (seek_drag) { seek_drag = 0; seek_to(seek_at(e->x)); seek_preview = -1; }
	if (vol_drag) { vol_drag = 0; pm_conf_set_int("player.volume", volume); }
}

static void motion(int x, int y)
{
	if (seek_drag) { seek_preview = seek_at(x); dirty = 1; return; }
	if (vol_drag) { set_volume_ex((int)lround(100.0 * (x - vol_r.x) / MAX(1, vol_r.w)), 0); return; }
	int ob = hover_btn, orow = hover_row;
	hover_btn = btn_at(x, y);
	hover_row = row_at(x, y);
	if (ob != hover_btn || orow != hover_row) dirty = 1;
	if (fullscreen) show_controls();
}

/* 別的 pomelo-player 行程轉過來的檔案：「R\n路徑\n路徑…」或「E\n…」，多筆用 \0 隔開 */
static void handle_open_msg(char *p, size_t n)
{
	char *end = p + n;
	while (p < end) {
		size_t l = strnlen(p, (size_t)(end - p));
		if (l > 2 && p[1] == '\n') {
			int enq = p[0] == 'E';
			char *body = strndup(p + 2, l - 2);
			char *paths[4096];
			int np = 0;
			for (char *s = strtok(body, "\n"); s && np < 4096; s = strtok(NULL, "\n")) paths[np++] = s;
			if (np) open_paths(paths, np, enq);
			free(body);
		}
		p += l + 1;
	}
	raise_window();
}

static void handle_open_prop(void)
{
	Atom type; int fmt; unsigned long n = 0, after; unsigned char *d = NULL;
	if (XGetWindowProperty(dpy, win, a_open, 0, 1 << 22, True, AnyPropertyType, &type, &fmt, &n, &after, &d) != Success || !d) return;
	handle_open_msg((char *)d, n);
	XFree(d);
}

/* 原生 Wayland 的「同時只開一個視窗」：沒有根視窗屬性可用，改成抽象 Unix socket（不佔檔案、行程結束就消失；
 * 名稱帶使用者與 XDG_RUNTIME_DIR 的雜湊，收連線時用 SO_PEERCRED 確認是同一個使用者）。
 * 訊息：第一個位元組 'C'＋指令編號（CMD_*），或 'R'／'E'＋'\n'＋路徑（\n 分隔）；連線關掉就是結束 */
static socklen_t ipc_addr(struct sockaddr_un *a)
{
	const char *rt = getenv("XDG_RUNTIME_DIR");
	unsigned h = 5381;
	for (const char *c = rt ? rt : ""; *c; c++) h = h * 33 + (unsigned char)*c;
	memset(a, 0, sizeof *a);
	a->sun_family = AF_UNIX;
	int n = snprintf(a->sun_path + 1, sizeof a->sun_path - 1, "pomelo-player-%u-%08x", (unsigned)getuid(), h);
	return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)n);
}

/* 交給已經開著的播放器：成功回傳 1 */
static int ipc_send(int cmd, int enqueue, char **paths, int n)
{
	struct sockaddr_un a;
	socklen_t al = ipc_addr(&a);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return 0;
	if (connect(fd, (struct sockaddr *)&a, al) < 0) { close(fd); return 0; }
	char head[3] = { 'C', (char)('0' + cmd), '\n' };
	if (cmd && write(fd, head, 3) != 3) goto done;
	if (n > 0) {
		char h2[2] = { enqueue ? 'E' : 'R', '\n' };
		if (write(fd, h2, 2) != 2) goto done;
		for (int i = 0; i < n; i++) {
			size_t l = strlen(paths[i]);
			if (write(fd, paths[i], l) != (ssize_t)l || write(fd, "\n", 1) != 1) break;
		}
	}
done:
	close(fd);
	return 1;
}

static void ipc_listen(void)
{
	struct sockaddr_un a;
	socklen_t al = ipc_addr(&a);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) return;
	if (bind(fd, (struct sockaddr *)&a, al) < 0 || listen(fd, 8) < 0) { close(fd); return; }
	ipc_fd = fd;
	pmwl_watch_fd(fd);
}

static void handle_cmd(long c);

static void ipc_accept(void)
{
	int fd = accept4(ipc_fd, NULL, NULL, SOCK_CLOEXEC);
	if (fd < 0) return;
	struct ucred cr;
	socklen_t cl = sizeof cr;
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &cl) < 0 || cr.uid != getuid()) { close(fd); return; }
	static char buf[1 << 20];
	size_t n = 0;
	struct pollfd pf = { fd, POLLIN, 0 };
	while (n < sizeof buf - 1 && poll(&pf, 1, 200) > 0) {
		ssize_t k = read(fd, buf + n, sizeof buf - 1 - n);
		if (k <= 0) break;
		n += (size_t)k;
	}
	close(fd);
	buf[n] = 0;
	char *p = buf;
	if (n >= 3 && p[0] == 'C') { handle_cmd(p[1] - '0'); p += 3; n -= 3; }
	if (n >= 2 && (p[0] == 'R' || p[0] == 'E') && p[1] == '\n') {
		/* 轉成 handle_open_msg 要的格式：「R\n路徑\n路徑…」以 \0 結尾 */
		handle_open_msg(p, strlen(p) + 1);
	}
}

static void handle_cmd(long c)
{
	switch (c) {
	case CMD_TOGGLE: toggle_play(); break;
	case CMD_PLAY: if (!loaded || paused) toggle_play(); break;
	case CMD_PAUSE: if (loaded && !paused) toggle_play(); break;
	case CMD_NEXT: next_track(0); break;
	case CMD_PREV: prev_track(); break;
	case CMD_STOP: stop_playback(); break;
	case CMD_RAISE: raise_window(); break;
	}
	dirty = 1;
}

/* ------------------------------------------------------------------ */

static cairo_surface_t *icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	/* 圓角方塊（粉紅到橘的漸層），中間白色的音符與播放鍵 */
	cairo_pattern_t *g = cairo_pattern_create_linear(14, 10, 114, 118);
	cairo_pattern_add_color_stop_rgb(g, 0, 1.0, 0.36, 0.45);
	cairo_pattern_add_color_stop_rgb(g, 1, 1.0, 0.62, 0.18);
	pm_rrect(cr, 12, 12, 104, 104, 24, 24);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	cairo_set_source_rgb(cr, 1, 1, 1);
	icon_note(cr, 56, 56, 52);
	cairo_arc(cr, 88, 88, 18, 0, 2 * M_PI);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 1.0, 0.45, 0.35);
	icon_play(cr, 90, 88, 17);
	cairo_destroy(cr);
	return s;
}

static void dispatch(XEvent *ev);

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	setlocale(LC_ALL, "");
	setlocale(LC_NUMERIC, "C");   /* ffmpeg 的 -ss 要用「.」當小數點 */
	int cmd = 0, enqueue = 0;
	char **paths = malloc((size_t)argc * sizeof *paths);
	int npaths = 0;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
			printf("%s: pomelo-player [--enqueue] [%s…]\n       pomelo-player --toggle | --play | --pause | --next | --prev | --stop\n", _("用法"), _("檔案或資料夾"));
			return 0;
		}
		if (!strcmp(a, "--toggle")) cmd = CMD_TOGGLE;
		else if (!strcmp(a, "--play")) cmd = CMD_PLAY;
		else if (!strcmp(a, "--pause")) cmd = CMD_PAUSE;
		else if (!strcmp(a, "--next")) cmd = CMD_NEXT;
		else if (!strcmp(a, "--prev") || !strcmp(a, "--previous")) cmd = CMD_PREV;
		else if (!strcmp(a, "--stop")) cmd = CMD_STOP;
		else if (!strcmp(a, "--enqueue") || !strcmp(a, "-e")) enqueue = 1;
		else if (a[0] != '-' || !strcmp(a, "--")) {
			if (!strcmp(a, "--")) continue;
			/* file:// 網址（有些程式會這樣傳） */
			char *p = !strncmp(a, "file://", 7) ? strdup(a + 7) : strdup(a);
			for (char *s = p, *o = p; ; s++) {
				if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) { char h[3] = { s[1], s[2], 0 }; *o++ = (char)strtol(h, NULL, 16); s += 2; }
				else if (!(*o++ = *s)) break;
			}
			char *r = realpath(p, NULL);
			paths[npaths++] = r ? r : p;
			if (r) free(p);
		}
	}
	/* Wayland 工作階段（POMELO_BACKEND=x11 可強制走 X）：原生視窗，不一定要有 X 連線 */
	int native = pmwl_connect();
	if (native) { pm_ui_native = 1; a_delete = PMWL_XCLOSE; }
	else if (!(dpy = XOpenDisplay(NULL))) { fprintf(stderr, "pomelo-player: %s\n", _("無法開啟 X display")); return 1; }
	if (dpy) XSetErrorHandler(xerr_quiet);
	pm_conf_load();
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), pm_conf_num("appearance.font_size", 13),
	        pm_conf_int("appearance.dark", 0), pm_conf_get("appearance.icon_theme", "Yaru"));
	unsigned accent = (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16);
	pm_set_theme(pm_conf_int("appearance.dark", 0), accent);
	colors();
	if (dpy) {
		a_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
		a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
		a_netname = XInternAtom(dpy, "_NET_WM_NAME", False);
		a_state = XInternAtom(dpy, "_NET_WM_STATE", False);
		a_fs = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
		a_active = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
		a_player = XInternAtom(dpy, "_POMELO_PLAYER", False);
		a_pstate = XInternAtom(dpy, "_POMELO_PLAYER_STATE", False);
		a_cmd = XInternAtom(dpy, "_POMELO_PLAYER_CMD", False);
		a_open = XInternAtom(dpy, "_POMELO_PLAYER_OPEN", False);
	}

	/* 同時只開一個：先拿鎖（檔案管理員一次打開好幾個檔案時，第一個建好視窗之前其他的先等） */
	char lockp[PATH_MAX];
	const char *rt = getenv("XDG_RUNTIME_DIR");
	if (rt && *rt) snprintf(lockp, sizeof lockp, "%s/pomelo-player.lock", rt);
	else snprintf(lockp, sizeof lockp, "/tmp/pomelo-player-%u.lock", (unsigned)getuid());
	int lockfd = open(lockp, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lockfd >= 0) flock(lockfd, LOCK_EX);
	if (native) {
		if (ipc_send(cmd ? cmd : (npaths ? 0 : CMD_RAISE), enqueue, paths, npaths)) return 0;
		if (cmd && !npaths) return 0;   /* 沒有在播放：媒體鍵就不用理 */
	}
	Window other = native ? None : running_player();
	if (other) {
		if (npaths) {
			size_t len = 3;
			for (int i = 0; i < npaths; i++) len += strlen(paths[i]) + 1;
			char *msg = malloc(len), *q = msg;
			*q++ = enqueue ? 'E' : 'R';
			*q++ = '\n';
			for (int i = 0; i < npaths; i++) { size_t l = strlen(paths[i]); memcpy(q, paths[i], l); q += l; *q++ = '\n'; }
			*q++ = 0;
			XChangeProperty(dpy, other, a_open, a_utf8, 8, PropModeAppend, (unsigned char *)msg, (int)(q - msg));
			free(msg);
		}
		if (cmd || !npaths) {
			XEvent ev = { .type = ClientMessage };
			ev.xclient.window = other;
			ev.xclient.message_type = a_cmd;
			ev.xclient.format = 32;
			ev.xclient.data.l[0] = cmd ? cmd : CMD_RAISE;
			XSendEvent(dpy, other, False, NoEventMask, &ev);
		}
		XSync(dpy, False);
		return 0;
	}
	if (cmd && !npaths) return 0;   /* 沒有在播放：媒體鍵就不用理 */

	srand((unsigned)time(NULL) ^ (unsigned)getpid());
	snprintf(app_name, sizeof app_name, "%s", _("影音播放器"));
	int wake[2];
	if (pipe(wake) == 0) { fcntl(wake[0], F_SETFL, O_NONBLOCK); fcntl(wake[1], F_SETFL, O_NONBLOCK); }
	engine_start(wake[1]);
	volume = CLAMP(pm_conf_int("player.volume", 80), 0, 100);
	shuffle = pm_conf_int("player.shuffle", 0);
	repeat = CLAMP(pm_conf_int("player.repeat", 0), 0, 2);
	subs_on = pm_conf_int("player.subtitles", 1);
	panel_tab = pm_conf_int("player.panel", 0) == 1;
	eng_volume(volume, 0);

	Rect m = { 0, 0, 1280, 720 };
	if (native) { Rect o[8]; if (pmwl_outputs(o, 8) > 0) m = o[0]; }
	else { pm_update_monitors(); m = mons[pm_pointer_mon()]; }
	W = MIN(920, (int)(m.w * 0.8));
	H = MIN(580, (int)(m.h * 0.8));
	if (native) {
		wl = pmwl_window(_("影音播放器"), "pomelo-player", W, H, 420, 320, NULL);
		if (!wl) { fprintf(stderr, "pomelo-player: %s\n", _("無法開啟 Wayland 視窗")); return 1; }
		win = PMWL_XID(wl);
		pmwl_want(wl, PMWL_IN_SCROLL_FINE);
		static const char *const uri[] = { "text/uri-list" };
		pmwl_dnd_target(wl, uri, 1, PMWL_DND_COPY);   /* 收拖進來的音樂、影片 */
		pmwl_watch_fd(wake[0]);
		ipc_listen();
		atexit(cleanup);
		signal(SIGTERM, on_signal);
		signal(SIGINT, on_signal);
		signal(SIGHUP, on_signal);
		signal(SIGPIPE, SIG_IGN);
		if (lockfd >= 0) { flock(lockfd, LOCK_UN); close(lockfd); }
		goto started;
	}
	/* backing store：被別的視窗（例如走過去的小柚）蓋住再露出來時，X 伺服器自己補回來，不用重畫 */
	XSetWindowAttributes wa = { .background_pixel = col_bg, .bit_gravity = NorthWestGravity, .backing_store = WhenMapped,
	                            .event_mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask |
	                                          PointerMotionMask | LeaveWindowMask | StructureNotifyMask | PropertyChangeMask };
	win = XCreateWindow(dpy, pm_root, m.x + (m.w - W) / 2, m.y + (m.h - H) / 2, W, H, 0, CopyFromParent, InputOutput, CopyFromParent,
	                    CWBackPixel | CWBitGravity | CWBackingStore | CWEventMask, &wa);
	XClassHint ch = { "pomelo-player", "Pomelo-player" };
	XSizeHints *sz = XAllocSizeHints();
	sz->flags = PMinSize;
	sz->min_width = 420; sz->min_height = 320;
	XWMHints wm = { .flags = InputHint, .input = True };
	XSetWMProperties(dpy, win, NULL, NULL, NULL, 0, sz, &wm, &ch);
	XFree(sz);
	XSetWMProtocols(dpy, win, &a_delete, 1);
	pm_dnd_accept(dpy, win);   /* 收拖進來的檔案 */
	long pid = getpid();
	XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_PID", False), XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&pid, 1);
	cairo_surface_t *is = icon(64);
	unsigned long *d = malloc((2 + 64 * 64) * sizeof(unsigned long));
	d[0] = 64; d[1] = 64;
	unsigned *px = (unsigned *)cairo_image_surface_get_data(is);
	for (int i = 0; i < 64 * 64; i++) d[2 + i] = px[i];
	XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_ICON", False), XA_CARDINAL, 32, PropModeReplace, (unsigned char *)d, 2 + 64 * 64);
	free(d);
	cairo_surface_destroy(is);
	Pixmap bp = XCreatePixmap(dpy, win, 1, 1, 1);
	XColor black = { 0 };
	blank_cursor = XCreatePixmapCursor(dpy, bp, bp, &black, &black, 0, 0);
	XFreePixmap(dpy, bp);

	XChangeProperty(dpy, pm_root, a_player, XA_WINDOW, 32, PropModeReplace, (unsigned char *)&win, 1);
	atexit(cleanup);
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGHUP, on_signal);
	signal(SIGPIPE, SIG_IGN);
	XSync(dpy, False);
	if (lockfd >= 0) { flock(lockfd, LOCK_UN); close(lockfd); }

	if (npaths) { open_paths(paths, npaths, 0); }
	else { session_load(); build_order(); sel = cur; load_cover(); }   /* 沒指定檔案：接著上次的清單（暫停在上次的位置） */
	publish_state();
	if (panel_tab) lib_start();
	pm_conf_watch(dpy);
	pm_dispatch = dispatch;
	XMapWindow(dpy, win);
	goto loop_start;
started:
	if (npaths) { open_paths(paths, npaths, 0); }
	else { session_load(); build_order(); sel = cur; load_cover(); }
	publish_state();
	if (panel_tab) lib_start();
loop_start:;
	int xfd = dpy ? ConnectionNumber(dpy) : -1;
	for (;;) {
		while (dpy && XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			dispatch(&ev);
		}
		long now = pm_now_ms();
		MetaResult mr;
		while (meta_take(&mr)) apply_meta(&mr);
		if (lib_poll()) { if (lib_drill >= (lib_drill_kind == 1 ? nartists : nalbums)) lib_drill = -1; dirty = 1; }
		/* 內嵌字幕抽好了：正在用的就套上去（從現在的位置重新解） */
		pthread_mutex_lock(&xm);
		int sf = sub_finished;
		sub_finished = -1;
		pthread_mutex_unlock(&xm);
		if (sf >= 0 && sf == sub_cur && loaded && info.has_video) {
			char m[300];
			if (subtr[sf].state == SUB_READY) { snprintf(m, sizeof m, _("字幕：%s"), subtr[sf].label); seek_to(eng_clock()); }
			else snprintf(m, sizeof m, _("讀不出這個字幕：%s"), subtr[sf].label);
			say(m);
		}
		double next_due = 1;
		if (loaded && info.has_video && vframe) {
			cairo_surface_flush(vframe);
			if (eng_take_frame(cairo_image_surface_get_data(vframe), vw, vh, need_first, &next_due)) {
				cairo_surface_mark_dirty(vframe);
				have_frame = 1;
				need_first = 0;
				dirty = 1;
			}
		}
		int err;
		if (loaded && eng_finished(&err)) {
			if (err) {
				say_open_fail(items[cur].path);
				stop_playback();
				if (++fails < nitems) skip_at = now + 1200;
			} else { fails = 0; next_track(1); }
			dirty = 1;
		}
		if (skip_at && now >= skip_at) { skip_at = 0; next_track(1); }
		/* 播影片時不要讓螢幕變暗或鎖定 */
		if (wl) {
			int want_inh = loaded && !paused && info.has_video;
			if (want_inh != idle_inhibited) { pmwl_idle_inhibit(wl, want_inh); idle_inhibited = want_inh; }
		} else if (loaded && !paused && info.has_video && now - last_saver_reset > 30000) { XResetScreenSaver(dpy); last_saver_reset = now; }
		if (loaded && !paused && now - last_session_save > 30000) session_save();
		if (fullscreen && is_video_now() && controls_shown && controls_hide_at && now >= controls_hide_at && !seek_drag && !paused) {
			controls_shown = 0;
			if (!cursor_hidden) hide_cursor();
			dirty = 1;
		}
		if (toast_until && now >= toast_until) { toast_until = 0; dirty = 1; }
		/* 播放中每 0.25 秒更新時間 */
		static long last_tick;
		if (loaded && !paused && now - last_tick >= 250) { last_tick = now; dirty = 1; }
		if (dirty && wl && is_video_now() && !paused && pmwl_frame_wait(wl)) { /* 上一張還沒顯示出去：等 PMW_FRAME，不白白丟格 */ }
		else if (dirty) { draw(); dirty = 0; }

		long wait_ms = -1;
		if (loaded && !paused) wait_ms = 250;
		if (loaded && info.has_video) wait_ms = (long)CLAMP(next_due * 1000, 2, 40);
		if (toast_until) wait_ms = wait_ms < 0 ? MAX(1, toast_until - now) : MIN(wait_ms, MAX(1, toast_until - now));
		if (skip_at) wait_ms = wait_ms < 0 ? MAX(1, skip_at - now) : MIN(wait_ms, MAX(1, skip_at - now));
		if (fullscreen && controls_shown && controls_hide_at) wait_ms = wait_ms < 0 ? MAX(1, controls_hide_at - now) : MIN(wait_ms, MAX(1, controls_hide_at - now));
		if (wl) {
			PmwEvent pe;
			int got = pmwl_next(&pe, wait_ms);
			while (got) {
				XEvent ev;
				switch (pe.type) {
				case PMW_FD: {
					char b[256];
					if (pe.x == wake[0]) { while (read(wake[0], b, sizeof b) > 0) {} }
					else if (pe.x == ipc_fd) ipc_accept();
					break;
				}
				case PMW_FRAME: break;   /* 上一張顯示出去了：回到迴圈頂端，有 dirty 就畫 */
				case PMW_CONF: {
					unsigned accent = (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16);
					pm_set_theme(pm_conf_int("appearance.dark", 0), accent);
					colors();
					dirty = 1;
					break;
				}
				case PMW_SCROLL_FINE: scroll_fine(&pe); break;
				case PMW_DND_DROP: {   /* 拖進來的音樂、影片（或資料夾）：換成播這些 */
					char **dropped;
					int nd = pmwl_dnd_files(&dropped);
					if (nd > 0) { open_paths(dropped, nd, 0); pm_dnd_free(dropped, nd); }
					dirty = 1;
					break;
				}
				case PMW_SIZE: {
					int fs = pmwl_is_fullscreen(wl);
					if (fs != fullscreen && pm_now_ms() - fs_toggled > 800) {   /* compositor 自己切換了全螢幕 */
						fullscreen = fs;
						controls_shown = 1;
						controls_hide_at = pm_now_ms() + 2500;
						if (!fs && cursor_hidden) show_cursor();
					}
					if (pmwl_to_xevent(&pe, &ev)) dispatch(&ev);
					break;
				}
				default: if (pmwl_to_xevent(&pe, &ev)) dispatch(&ev);
				}
				got = pmwl_next(&pe, 0);
			}
			continue;
		}
		fd_set fds;
		FD_ZERO(&fds);
		FD_SET(xfd, &fds);
		FD_SET(wake[0], &fds);
		struct timeval tv = { wait_ms / 1000, (wait_ms % 1000) * 1000 };
		if (select(MAX(xfd, wake[0]) + 1, &fds, NULL, NULL, wait_ms >= 0 ? &tv : NULL) > 0 && FD_ISSET(wake[0], &fds)) {
			char b[256];
			while (read(wake[0], b, sizeof b) > 0) {}
		}
	}
}

static void dispatch(XEvent *ev)
{
	char **dropped;
	int nd = pm_dnd_event(dpy, ev, &dropped);
	if (nd >= 0) {   /* 拖進來的音樂、影片（或資料夾）：換成播這些 */
		if (nd > 0) { open_paths(dropped, nd, 0); pm_dnd_free(dropped, nd); }
		return;
	}
	switch (ev->type) {
	case Expose: if (!ev->xexpose.count) dirty = 1; break;
	case ConfigureNotify:
		if (ev->xconfigure.window == win && (ev->xconfigure.width != W || ev->xconfigure.height != H)) {
			W = ev->xconfigure.width; H = ev->xconfigure.height;
			/* 視窗變大很多（例如全螢幕）：影片用比較高的解析度重新解 */
			if (loaded && info.has_video) {
				int w, h;
				video_dims(&w, &h);
				if (w > vw * 1.2 || h > vh * 1.2) seek_to(eng_clock());
			}
			dirty = 1;
		}
		break;
	case KeyPress: keypress(&ev->xkey); dirty = 1; break;
	case ButtonPress: bpress(&ev->xbutton); dirty = 1; break;
	case ButtonRelease: brelease(&ev->xbutton); dirty = 1; break;
	case MotionNotify: motion(ev->xmotion.x, ev->xmotion.y); break;
	case LeaveNotify: if (!seek_drag && !vol_drag) { hover_btn = hover_row = -1; dirty = 1; } break;
	case ClientMessage:
		if (ev->xclient.message_type == a_cmd) handle_cmd(ev->xclient.data.l[0]);
		else if ((Atom)ev->xclient.data.l[0] == a_delete) exit(0);
		break;
	case MappingNotify: XRefreshKeyboardMapping(&ev->xmapping); break;
	case PropertyNotify:
		if (ev->xproperty.window == win && ev->xproperty.atom == a_open && ev->xproperty.state == PropertyNewValue) { handle_open_prop(); break; }
		if (pm_conf_changed(dpy, ev)) {
			unsigned accent = (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16);
			pm_set_theme(pm_conf_int("appearance.dark", 0), accent);
			colors();
			XSetWindowBackground(dpy, win, col_bg);
			dirty = 1;
		}
		break;
	}
}
