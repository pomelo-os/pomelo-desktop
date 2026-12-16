/* SPDX-License-Identifier: GPL-3.0-or-later */
/* engine.c — 影音播放器的播放引擎（被 pomelo-player.c #include）
 *
 * 聲音：MP3 用 libmpg123、FLAC／Ogg Vorbis／Opus／WAV／AIFF 用 libsndfile（這兩個函式庫裝 Pomelo 時本來就有），
 *       其他格式（M4A／AAC、WMA…）和影片的聲音交給 ffmpeg 指令解成 PCM。輸出到 PulseAudio（PipeWire 也是用這個介面）；
 *       沒有音效伺服器時照樣「播」（按時間前進），影片還是看得到。
 * 影片：ffmpeg 解成固定大小、固定張數的 BGRA 畫格從管線讀進來，依聲音的時間顯示（沒有聲音的影片用時鐘）。
 *       聲音和畫面各用一個 ffmpeg 行程，誰都不會卡住誰；跳到某個時間就是用 -ss 重新開始。
 *
 * 執行緒：audio_thread 負責聲音並提供「現在播到哪裡」，video_thread 讀畫格放進佇列，meta_thread 讀清單上各個檔案的資訊。
 * 這個檔案裡的東西都不能碰 Xlib。
 */
#include <mpg123.h>
#include <sndfile.h>
#include <pulse/simple.h>
#include <pulse/error.h>
#include <iconv.h>
#include <langinfo.h>
#include <poll.h>
#include <pthread.h>
#include <sys/wait.h>

#define FF_RATE 48000

static int notify_fd = -1;   /* 引擎有新消息時寫一個位元組，叫醒主迴圈 */
static void notify_main(void) { if (notify_fd >= 0 && write(notify_fd, "e", 1) < 0) { /* 管線滿了表示主迴圈本來就會醒 */ } }

/* ------------------------------------------------------------------ */
/* 執行外部程式（ffmpeg、ffprobe）                                      */
/* ------------------------------------------------------------------ */

/* 啟動程式，回傳 pid；*out 是它的標準輸出（讀端） */
static pid_t spawn_pipe(char *const argv[], int *out)
{
	int p[2];
	if (pipe(p)) return -1;
	pid_t pid = fork();
	if (pid < 0) { close(p[0]); close(p[1]); return -1; }
	if (pid == 0) {
		dup2(p[1], 1);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
		for (int fd = 3; fd < 1024; fd++) close(fd);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(p[1]);
	fcntl(p[0], F_SETFD, FD_CLOEXEC);
	*out = p[0];
	return pid;
}

static void kill_child(pid_t *pid, int *fd)
{
	if (*fd >= 0) { close(*fd); *fd = -1; }
	if (*pid > 0) { kill(*pid, SIGKILL); waitpid(*pid, NULL, 0); *pid = 0; }
}

/* 跑完並取回輸出（最多 1 MB）；呼叫者 free */
static char *run_capture(char *const argv[])
{
	int fd;
	pid_t pid = spawn_pipe(argv, &fd);
	if (pid < 0) return NULL;
	size_t cap = 8192, n = 0;
	char *buf = malloc(cap);
	ssize_t k;
	while (buf && (k = read(fd, buf + n, cap - n - 1)) > 0) {
		n += (size_t)k;
		if (cap - n < 1024 && cap < (1u << 20)) { char *b = realloc(buf, cap *= 2); if (!b) break; buf = b; }
		if (cap - n < 2) break;
	}
	close(fd);
	waitpid(pid, NULL, 0);
	if (buf) buf[n] = 0;
	return buf;
}

/* ------------------------------------------------------------------ */
/* 標籤文字：台灣的舊 MP3 常把 Big5 存成「Latin-1」，讀出來是亂碼          */
/* ------------------------------------------------------------------ */

static char legacy_cs[24];   /* 依介面語言決定：zh_TW → CP950、zh_CN → GB18030、ja → CP932、ko → CP949；其他語言不轉 */

static void fix_legacy(char *s, size_t n)
{
	/* 全部字元都在 U+0080～U+00FF（Latin-1 的範圍）才可能是被誤當成 Latin-1 的雙位元組編碼 */
	if (!legacy_cs[0]) return;
	unsigned char raw[512];
	size_t k = 0;
	int high = 0, other = 0;
	for (const unsigned char *p = (const unsigned char *)s; *p && k < sizeof raw - 1; ) {
		if (*p < 0x80) { if (*p != ' ') other++; raw[k++] = *p++; continue; }
		if ((*p & 0xe0) == 0xc0 && (p[1] & 0xc0) == 0x80) {
			unsigned cp = (unsigned)(*p & 0x1f) << 6 | (p[1] & 0x3f);
			if (cp > 0xff) return;
			raw[k++] = (unsigned char)cp;
			high++;
			p += 2;
			continue;
		}
		return;
	}
	/* 真的是 Big5 的話高位元組是成對的，而且通常佔大部分（「Für Elise」這種西文不要轉） */
	if (!high || high % 2 || high * 3 < other * 2) return;
	raw[k] = 0;
	iconv_t cd = iconv_open("UTF-8", legacy_cs);
	if (cd == (iconv_t)-1) return;
	char out[1024], *ip = (char *)raw, *op = out;
	size_t il = k, ol = sizeof out - 1;
	size_t r = iconv(cd, &ip, &il, &op, &ol);
	iconv_close(cd);
	if (r == (size_t)-1 || il) return;
	*op = 0;
	snprintf(s, n, "%s", out);
}

static void set_tag(char *dst, size_t n, const char *src, size_t len)
{
	if (!src || !*src) return;
	size_t k = MIN(len, n - 1);
	memcpy(dst, src, k);
	dst[k] = 0;
	dst[strcspn(dst, "\r\n")] = 0;
	/* 頭尾空白 */
	size_t l = strlen(dst);
	while (l && (dst[l - 1] == ' ' || dst[l - 1] == '\t')) dst[--l] = 0;
	char *b = dst;
	while (*b == ' ') b++;
	if (b != dst) memmove(dst, b, strlen(b) + 1);
	fix_legacy(dst, n);
}

/* ------------------------------------------------------------------ */
/* 檔案資訊                                                            */
/* ------------------------------------------------------------------ */

enum { DEC_MPG123, DEC_SNDFILE, DEC_FFMPEG };

typedef struct {
	char title[256], artist[256], album[256];
	double duration;
	int has_audio, has_video;
	int w, h;                    /* 影片畫面大小（已經考慮旋轉） */
	double fps;
	int dec;                     /* 聲音用哪個解碼器 */
	int need_ffmpeg;             /* 需要 ffmpeg 但沒有裝 */
	int ok;
	unsigned char *cover;        /* 內嵌的封面（JPEG／PNG 原始資料） */
	size_t cover_len;
	int track;                   /* 專輯裡的第幾首（0 = 不知道） */
	char vcodec[32];             /* 影片的編碼（h264、hevc…），播不了時顯示 */
	char acodec[32];             /* 第一條聲音的編碼（aac、mp3…） */
	struct { int index; char lang[16], title[96]; } subs[8];   /* 內嵌的文字字幕軌 */
	int nsubs;
} Info;

static const char *const audio_exts[] = { "mp3", "flac", "ogg", "oga", "opus", "wav", "wave", "aif", "aiff", "aifc", "m4a", "m4b", "aac", "wma", "ape", "wv", "mka", "alac", "mp2", "ac3", "dts", "amr", "mid" };
static const char *const video_exts[] = { "mp4", "m4v", "mkv", "webm", "avi", "mov", "wmv", "flv", "3gp", "3g2", "ts", "mts", "m2ts", "mpg", "mpeg", "ogv", "vob", "divx", "asf", "rm", "rmvb" };

static const char *ext_of(const char *p)
{
	const char *b = strrchr(p, '/'), *d = strrchr(p, '.');
	return d && (!b || d > b) ? d + 1 : "";
}

static int ext_in(const char *p, const char *const *list, size_t n)
{
	const char *e = ext_of(p);
	for (size_t i = 0; i < n; i++) if (!strcasecmp(e, list[i])) return 1;
	return 0;
}

static int is_audio_name(const char *p) { return ext_in(p, audio_exts, LEN(audio_exts)); }
static int is_video_name(const char *p) { return ext_in(p, video_exts, LEN(video_exts)); }
static int is_media_name(const char *p) { return is_audio_name(p) || is_video_name(p); }

static int have_ffmpeg(void) { return pm_have("ffmpeg") && pm_have("ffprobe"); }

static void probe_mpg123(const char *path, Info *in, int full)
{
	mpg123_handle *mh = mpg123_new(NULL, NULL);
	if (!mh) return;
	mpg123_param(mh, MPG123_ADD_FLAGS, MPG123_QUIET | (in->cover ? 0 : MPG123_PICTURE), 0);
	if (mpg123_open(mh, path) != MPG123_OK) { mpg123_delete(mh); return; }
	long rate; int ch, enc;
	if (mpg123_getformat(mh, &rate, &ch, &enc) != MPG123_OK || rate <= 0) { mpg123_close(mh); mpg123_delete(mh); return; }
	if (full) mpg123_scan(mh);   /* VBR 檔案沒有 Xing 標頭時，要掃過整個檔案才知道長度 */
	off_t len = mpg123_length(mh);
	if (len > 0) in->duration = (double)len / rate;
	mpg123_id3v1 *v1 = NULL;
	mpg123_id3v2 *v2 = NULL;
	if (mpg123_meta_check(mh) & MPG123_ID3 && mpg123_id3(mh, &v1, &v2) == MPG123_OK) {
		if (v2) {
			if (v2->title && v2->title->fill) set_tag(in->title, sizeof in->title, v2->title->p, strlen(v2->title->p));
			if (v2->artist && v2->artist->fill) set_tag(in->artist, sizeof in->artist, v2->artist->p, strlen(v2->artist->p));
			if (v2->album && v2->album->fill) set_tag(in->album, sizeof in->album, v2->album->p, strlen(v2->album->p));
			for (size_t i = 0; i < v2->texts; i++)
				if (!memcmp(v2->text[i].id, "TRCK", 4) && v2->text[i].text.fill) in->track = atoi(v2->text[i].text.p);
			for (size_t i = 0; i < v2->pictures && !in->cover; i++) {
				mpg123_picture *pic = &v2->picture[i];
				if (pic->size > 0 && pic->size < 16 * 1024 * 1024 && (pic->type == mpg123_id3_pic_front_cover || v2->pictures == 1 || i == v2->pictures - 1)) {
					in->cover = malloc(pic->size);
					if (in->cover) { memcpy(in->cover, pic->data, pic->size); in->cover_len = pic->size; }
				}
			}
		}
		if (v1) {
			/* ID3v1 只有 30 個位元組，沒有編碼資訊（台灣的舊檔多半是 Big5） */
			char t[64];
			if (!in->title[0]) { snprintf(t, sizeof t, "%.30s", v1->title); set_tag(in->title, sizeof in->title, t, strlen(t)); }
			if (!in->artist[0]) { snprintf(t, sizeof t, "%.30s", v1->artist); set_tag(in->artist, sizeof in->artist, t, strlen(t)); }
			if (!in->album[0]) { snprintf(t, sizeof t, "%.30s", v1->album); set_tag(in->album, sizeof in->album, t, strlen(t)); }
			if (!in->track && !v1->comment[28] && v1->comment[29]) in->track = (unsigned char)v1->comment[29];   /* ID3v1.1 */
		}
	}
	in->has_audio = 1;
	in->dec = DEC_MPG123;
	in->ok = 1;
	mpg123_close(mh);
	mpg123_delete(mh);
}

static void probe_sndfile(const char *path, Info *in)
{
	SF_INFO si = { 0 };
	SNDFILE *sf = sf_open(path, SFM_READ, &si);
	if (!sf) return;
	if (si.samplerate > 0 && si.frames > 0) in->duration = (double)si.frames / si.samplerate;
	const char *t;
	if ((t = sf_get_string(sf, SF_STR_TITLE))) set_tag(in->title, sizeof in->title, t, strlen(t));
	if ((t = sf_get_string(sf, SF_STR_ARTIST))) set_tag(in->artist, sizeof in->artist, t, strlen(t));
	if ((t = sf_get_string(sf, SF_STR_ALBUM))) set_tag(in->album, sizeof in->album, t, strlen(t));
	if ((t = sf_get_string(sf, SF_STR_TRACKNUMBER))) in->track = atoi(t);
	in->has_audio = 1;
	in->dec = DEC_SNDFILE;
	in->ok = si.samplerate > 0 && si.channels > 0;
	sf_close(sf);
}

/* ffprobe -of flat 的一行：streams.stream.0.codec_type="video" */
static const char *flat_val(char *line, char *out, size_t n)
{
	char *eq = strchr(line, '=');
	if (!eq) return NULL;
	*eq = 0;
	char *v = eq + 1;
	size_t l = strlen(v);
	while (l && (v[l - 1] == '\n' || v[l - 1] == '\r')) v[--l] = 0;
	if (l >= 2 && v[0] == '"' && v[l - 1] == '"') { v[l - 1] = 0; v++; }
	/* \" → " */
	size_t k = 0;
	for (; *v && k < n - 1; v++) { if (*v == '\\' && v[1]) v++; out[k++] = *v; }
	out[k] = 0;
	return line;
}

static double ratio(const char *s) { double a = 0, b = 1; if (sscanf(s, "%lf/%lf", &a, &b) == 2 && b > 0) return a / b; return atof(s); }

static void probe_ffprobe(const char *path, Info *in)
{
	char *argv[] = { "ffprobe", "-v", "error", "-show_format", "-show_streams", "-of", "flat", "--", (char *)path, NULL };
	char *out = run_capture(argv);
	if (!out) return;
	struct { char type[16], codec[32], lang[16], title[96]; int w, h, pic, rot, index; double fps, rfps; } st[32];
	memset(st, 0, sizeof st);
	int nst = 0;
	char *save = NULL;
	for (char *line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char v[512];
		const char *k = flat_val(line, v, sizeof v);
		if (!k) continue;
		if (!strncmp(k, "streams.stream.", 15)) {
			char *e;
			long i = strtol(k + 15, &e, 10);
			if (i < 0 || i >= 32 || *e != '.') continue;
			nst = MAX(nst, (int)i + 1);
			e++;
			if (!strcmp(e, "codec_type")) snprintf(st[i].type, sizeof st[i].type, "%s", v);
			else if (!strcmp(e, "codec_name")) snprintf(st[i].codec, sizeof st[i].codec, "%s", v);
			else if (!strcmp(e, "index")) st[i].index = atoi(v);
			else if (!strcasecmp(e, "tags.language")) snprintf(st[i].lang, sizeof st[i].lang, "%s", v);
			else if (!strcasecmp(e, "tags.title")) snprintf(st[i].title, sizeof st[i].title, "%s", v);
			else if (!strcmp(e, "width")) st[i].w = atoi(v);
			else if (!strcmp(e, "height")) st[i].h = atoi(v);
			else if (!strcmp(e, "avg_frame_rate")) st[i].fps = ratio(v);
			else if (!strcmp(e, "r_frame_rate")) st[i].rfps = ratio(v);
			else if (!strcmp(e, "disposition.attached_pic")) st[i].pic = atoi(v);
			else if (!strcasecmp(e, "tags.rotate")) st[i].rot = atoi(v);
			else if (strstr(e, "side_data") && strstr(e, ".rotation")) st[i].rot = atoi(v);
		} else if (!strcmp(k, "format.duration")) {
			double d = atof(v);
			if (d > 0) in->duration = d;
		} else if (!strncasecmp(k, "format.tags.", 12)) {
			const char *t = k + 12;
			if (!strcasecmp(t, "title")) set_tag(in->title, sizeof in->title, v, strlen(v));
			else if (!strcasecmp(t, "artist") || (!strcasecmp(t, "album_artist") && !in->artist[0])) set_tag(in->artist, sizeof in->artist, v, strlen(v));
			else if (!strcasecmp(t, "album")) set_tag(in->album, sizeof in->album, v, strlen(v));
			else if (!strcasecmp(t, "track")) in->track = atoi(v);
		}
	}
	free(out);
	/* 文字字幕可以轉成 .srt 顯示；圖片字幕（PGS、DVD）不行 */
	static const char *const textsub[] = { "subrip", "srt", "ass", "ssa", "mov_text", "webvtt", "text", "microdvd", "subviewer", "jacosub", NULL };
	for (int i = 0; i < nst; i++) {
		if (!strcmp(st[i].type, "audio")) { if (!in->has_audio) snprintf(in->acodec, sizeof in->acodec, "%s", st[i].codec); in->has_audio = 1; }
		else if (!strcmp(st[i].type, "video") && !st[i].pic && st[i].w > 0 && st[i].h > 0 && !in->has_video) {
			in->has_video = 1;
			int r = ((st[i].rot % 360) + 360) % 360;
			in->w = r == 90 || r == 270 ? st[i].h : st[i].w;
			in->h = r == 90 || r == 270 ? st[i].w : st[i].h;
			in->fps = st[i].fps > 0.5 ? st[i].fps : st[i].rfps;
			snprintf(in->vcodec, sizeof in->vcodec, "%s", st[i].codec);
			if (in->fps < 1 || in->fps > 240) in->fps = 25;
		}
	}
	for (int i = 0; i < nst && in->nsubs < (int)LEN(in->subs); i++) {
		if (strcmp(st[i].type, "subtitle")) continue;
		int text = 0;
		for (int k = 0; textsub[k]; k++) if (!strcmp(st[i].codec, textsub[k])) text = 1;
		if (!text) continue;
		in->subs[in->nsubs].index = st[i].index ? st[i].index : i;
		snprintf(in->subs[in->nsubs].lang, sizeof in->subs[0].lang, "%s", st[i].lang);
		snprintf(in->subs[in->nsubs].title, sizeof in->subs[0].title, "%s", st[i].title);
		in->nsubs++;
	}
	in->dec = DEC_FFMPEG;
	in->ok = in->has_audio || in->has_video;
}

/* 讀一個檔案的資訊。full = 準備播放（MP3 要掃出正確長度） */
static void probe(const char *path, Info *in, int full)
{
	memset(in, 0, sizeof *in);
	const char *e = ext_of(path);
	if (!strcasecmp(e, "mp3") || !strcasecmp(e, "mp2")) probe_mpg123(path, in, full);
	else if (!is_video_name(path) && strcasecmp(e, "m4a") && strcasecmp(e, "m4b") && strcasecmp(e, "aac") && strcasecmp(e, "wma"))
		probe_sndfile(path, in);
	if (!in->ok) {
		char t[256], a[256], al[256];
		snprintf(t, sizeof t, "%s", in->title); snprintf(a, sizeof a, "%s", in->artist); snprintf(al, sizeof al, "%s", in->album);
		unsigned char *cov = in->cover;
		size_t cl = in->cover_len;
		memset(in, 0, sizeof *in);
		if (have_ffmpeg()) probe_ffprobe(path, in);
		else in->need_ffmpeg = 1;
		if (!in->title[0]) snprintf(in->title, sizeof in->title, "%s", t);
		if (!in->artist[0]) snprintf(in->artist, sizeof in->artist, "%s", a);
		if (!in->album[0]) snprintf(in->album, sizeof in->album, "%s", al);
		if (!in->cover) { in->cover = cov; in->cover_len = cl; } else free(cov);
	}
}

/* ffmpeg 抽出內嵌的封面（M4A、FLAC、Ogg） */
static void ffmpeg_cover(const char *path, Info *in)
{
	if (in->cover || !have_ffmpeg()) return;
	char *argv[] = { "ffmpeg", "-nostdin", "-v", "error", "-i", (char *)path, "-an", "-map", "0:v:0", "-frames:v", "1", "-c:v", "copy", "-f", "image2pipe", "pipe:1", NULL };
	int fd;
	pid_t pid = spawn_pipe(argv, &fd);
	if (pid < 0) return;
	size_t cap = 65536, n = 0;
	unsigned char *b = malloc(cap);
	ssize_t k;
	while (b && (k = read(fd, b + n, cap - n)) > 0) {
		n += (size_t)k;
		if (n == cap) { if (cap >= 16u << 20) break; unsigned char *nb = realloc(b, cap *= 2); if (!nb) break; b = nb; }
	}
	close(fd);
	waitpid(pid, NULL, 0);
	if (b && n > 8) { in->cover = b; in->cover_len = n; } else free(b);
}

/* ------------------------------------------------------------------ */
/* 聲音來源                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
	int kind;
	mpg123_handle *mh;
	SNDFILE *sf;
	int sf_ch;
	pid_t pid;
	int fd;
	int rate;                 /* 輸出一律 16 位元立體聲，取樣率照來源 */
	unsigned char part[4];    /* ffmpeg 管線讀到不滿一個樣本的位元組 */
	int npart;
} Src;

static void src_close(Src *s)
{
	if (s->mh) { mpg123_close(s->mh); mpg123_delete(s->mh); s->mh = NULL; }
	if (s->sf) { sf_close(s->sf); s->sf = NULL; }
	kill_child(&s->pid, &s->fd);
	s->kind = -1;
}

static int src_open(Src *s, const char *path, int dec, double start)
{
	memset(s, 0, sizeof *s);
	s->fd = -1;
	s->kind = dec;
	if (dec == DEC_MPG123) {
		s->mh = mpg123_new(NULL, NULL);
		if (!s->mh) return -1;
		mpg123_param(s->mh, MPG123_ADD_FLAGS, MPG123_QUIET | MPG123_FORCE_STEREO, 0);
		mpg123_format_none(s->mh);
		static const long rates[] = { 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000 };
		for (unsigned i = 0; i < LEN(rates); i++) mpg123_format(s->mh, rates[i], MPG123_STEREO, MPG123_ENC_SIGNED_16);
		if (mpg123_open(s->mh, path) != MPG123_OK) { src_close(s); return -1; }
		long rate; int ch, enc;
		if (mpg123_getformat(s->mh, &rate, &ch, &enc) != MPG123_OK) { src_close(s); return -1; }
		s->rate = (int)rate;
		if (start > 0) mpg123_seek(s->mh, (off_t)(start * rate), SEEK_SET);
		return 0;
	}
	if (dec == DEC_SNDFILE) {
		SF_INFO si = { 0 };
		s->sf = sf_open(path, SFM_READ, &si);
		if (!s->sf || si.channels <= 0 || si.samplerate <= 0) { src_close(s); return -1; }
		s->sf_ch = si.channels;
		s->rate = si.samplerate;
		if (start > 0) sf_seek(s->sf, (sf_count_t)(start * si.samplerate), SEEK_SET);
		return 0;
	}
	char ss[32];
	snprintf(ss, sizeof ss, "%.3f", start);
	char rate[16];
	snprintf(rate, sizeof rate, "%d", FF_RATE);
	char *argv[] = { "ffmpeg", "-nostdin", "-v", "error", "-ss", ss, "-i", (char *)path, "-map", "0:a:0", "-vn", "-sn", "-dn",
	                 "-ac", "2", "-ar", rate, "-f", "s16le", "pipe:1", NULL };
	s->pid = spawn_pipe(argv, &s->fd);
	if (s->pid < 0) { s->pid = 0; return -1; }
	s->rate = FF_RATE;
	return 0;
}

/* 讀最多 frames 個立體聲樣本；回傳 0 = 結束、-1 = 錯誤、-2 = 暫時沒有資料（ffmpeg 還在找位置） */
static int src_read(Src *s, int16_t *buf, int frames)
{
	if (s->kind == DEC_MPG123) {
		size_t done = 0;
		int r = mpg123_read(s->mh, (unsigned char *)buf, (size_t)frames * 4, &done);
		if (done) return (int)(done / 4);
		if (r == MPG123_NEW_FORMAT) return -2;
		return r == MPG123_DONE ? 0 : r == MPG123_OK ? -2 : -1;
	}
	if (s->kind == DEC_SNDFILE) {
		if (s->sf_ch == 2) return (int)sf_readf_short(s->sf, buf, frames);
		static short tmp[4096 * 8];
		int want = MIN(frames, (int)(LEN(tmp) / s->sf_ch));
		int n = (int)sf_readf_short(s->sf, tmp, want);
		for (int i = 0; i < n; i++) {
			if (s->sf_ch == 1) buf[i * 2] = buf[i * 2 + 1] = tmp[i];
			else { buf[i * 2] = tmp[i * s->sf_ch]; buf[i * 2 + 1] = tmp[i * s->sf_ch + 1]; }   /* 多聲道：取前面的左右聲道 */
		}
		return n;
	}
	struct pollfd p = { s->fd, POLLIN, 0 };
	int pr = poll(&p, 1, 100);
	if (pr == 0) return -2;
	if (pr < 0) return errno == EINTR ? -2 : -1;
	unsigned char *b = (unsigned char *)buf;
	memcpy(b, s->part, (size_t)s->npart);
	ssize_t k = read(s->fd, b + s->npart, (size_t)frames * 4 - (size_t)s->npart);
	if (k <= 0) return k == 0 ? 0 : (errno == EINTR || errno == EAGAIN ? -2 : -1);
	size_t total = (size_t)k + (size_t)s->npart;
	s->npart = (int)(total % 4);
	memcpy(s->part, b + total - (size_t)s->npart, (size_t)s->npart);
	return (int)(total / 4) ? (int)(total / 4) : -2;
}

/* ------------------------------------------------------------------ */
/* 聲音輸出                                                            */
/* ------------------------------------------------------------------ */

static char app_name[128] = "Pomelo";
static pa_simple *pa;
static int pa_rate;
static long long null_start_us, null_written;   /* 沒有音效伺服器：用時鐘假裝在播 */
static int null_rate;
static int out_failed;                          /* 給畫面顯示「沒有聲音輸出」 */

static long long now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000; }

static void out_close(void)
{
	if (pa) { pa_simple_free(pa); pa = NULL; }
	pa_rate = 0;
	null_rate = 0;
}

static void out_open(int rate)
{
	if ((pa && pa_rate == rate) || (!pa && null_rate == rate)) return;
	out_close();
	pa_sample_spec ss = { PA_SAMPLE_S16LE, (uint32_t)rate, 2 };
	/* 緩衝 0.2 秒：按暫停時只會再多播一點點，跳到別的位置也很快 */
	pa_buffer_attr ba = { (uint32_t)-1, (uint32_t)(rate * 4 / 5), (uint32_t)-1, (uint32_t)-1, (uint32_t)-1 };
	int err;
	pa = pa_simple_new(NULL, app_name, PA_STREAM_PLAYBACK, NULL, "playback", &ss, NULL, &ba, &err);
	if (pa) { pa_rate = rate; out_failed = 0; return; }
	out_failed = 1;
	null_rate = rate;
	null_start_us = 0;
	null_written = 0;
}

static void out_write(const int16_t *buf, int frames)
{
	if (pa) {
		int err;
		if (pa_simple_write(pa, buf, (size_t)frames * 4, &err) >= 0) return;
		out_close();          /* 音效伺服器不見了（例如重新啟動）：先用時鐘撐著 */
		out_failed = 1;
		null_rate = pa_rate ? pa_rate : 48000;
		null_start_us = 0;
	}
	if (!null_rate) null_rate = 48000;
	long long now = now_us();
	if (!null_start_us) { null_start_us = now; null_written = 0; }
	null_written += frames;
	long long due = null_start_us + null_written * 1000000LL / null_rate - 150000;   /* 跟真的一樣，先「緩衝」0.15 秒 */
	if (due > now) usleep((useconds_t)MIN(due - now, 500000));
}

static double out_latency(void)
{
	if (pa) { int err; pa_usec_t l = pa_simple_get_latency(pa, &err); return l == (pa_usec_t)-1 ? 0 : l / 1e6; }
	if (!null_start_us || !null_rate) return 0;
	double ahead = null_written / (double)null_rate - (now_us() - null_start_us) / 1e6;
	return ahead > 0 ? ahead : 0;
}

static void out_flush(void)
{
	if (pa) { int err; pa_simple_flush(pa, &err); }
	null_start_us = 0;
	null_written = 0;
}

static void out_drain(void)
{
	if (pa) { int err; pa_simple_drain(pa, &err); return; }
	double l = out_latency();
	if (l > 0) usleep((useconds_t)(l * 1e6));
	null_start_us = 0;
	null_written = 0;
}

/* ------------------------------------------------------------------ */
/* 引擎狀態（主執行緒 ↔ 聲音、畫面執行緒）                               */
/* ------------------------------------------------------------------ */

#define NSLOT 4
enum { SLOT_FREE, SLOT_WRITING, SLOT_READY };

static pthread_mutex_t em = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ec = PTHREAD_COND_INITIALIZER;
static struct {
	int gen;                    /* 每次開新檔、跳位置、停止都加一 */
	char path[PATH_MAX];
	double start;
	int paused, volume, muted;
	int dec, has_audio, has_video;
	int vw, vh;                 /* 影片解碼的大小 */
	double fps;
	char sub[PATH_MAX];         /* 字幕（已經轉成 UTF-8、時間從這次的起點算的 .srt）；空的 = 沒有 */
	/* 聲音執行緒回報 */
	double pos, buf_end;        /* 已經播出的位置、緩衝裡最後的位置 */
	long long pos_us;
	int audio_started, audio_done, audio_err;
	/* 沒有聲音的影片：用時鐘 */
	double wall_pos;
	long long wall_us;
	/* 畫面執行緒回報 */
	int video_done, video_err;
	struct { unsigned char *data; double pts; int state, gen; } slot[NSLOT];
	int slot_w, slot_h;
} E;

static double eng_clock_locked(void)
{
	/* 沒有聲音（或聲音解不出來）的影片用時鐘 */
	if (!E.has_audio || (E.audio_done && !E.audio_started)) return E.wall_pos + (E.paused || !E.wall_us ? 0 : (now_us() - E.wall_us) / 1e6);
	if (!E.audio_started) return E.start;
	double p = E.pos + (E.paused ? 0 : (now_us() - E.pos_us) / 1e6);
	return E.audio_done ? p : MIN(p, E.buf_end);   /* 聲音先播完了：畫面照時鐘繼續 */
}

static double eng_clock(void)
{
	pthread_mutex_lock(&em);
	double c = eng_clock_locked();
	pthread_mutex_unlock(&em);
	return c;
}

static void *audio_thread(void *arg)
{
	(void)arg;
	static int16_t buf[4096 * 2];
	Src src = { .kind = -1, .fd = -1 };
	int my_gen = -1, active = 0;
	double base = 0;
	long long written = 0;
	for (;;) {
		pthread_mutex_lock(&em);
		while (E.gen == my_gen && (!active || E.paused)) {
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += 100 * 1000000L;
			if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
			pthread_cond_timedwait(&ec, &em, &ts);
		}
		if (E.gen != my_gen) {
			my_gen = E.gen;
			char path[PATH_MAX];
			snprintf(path, sizeof path, "%s", E.path);
			double start = E.start;
			int dec = E.dec, want = E.has_audio && path[0];
			pthread_mutex_unlock(&em);
			src_close(&src);
			out_flush();
			written = 0;
			base = start;
			active = 0;
			int err = 0;
			if (want) {
				if (src_open(&src, path, dec, start) == 0) { out_open(src.rate); active = 1; }
				else err = 1;
			}
			pthread_mutex_lock(&em);
			if (E.gen == my_gen) {
				E.audio_started = 0;
				E.audio_done = !active;
				E.audio_err = err;
				E.pos = start;
				E.buf_end = start;
			}
			pthread_mutex_unlock(&em);
			if (!active) notify_main();
			continue;
		}
		int vol = E.muted ? 0 : E.volume;
		pthread_mutex_unlock(&em);

		int n = src_read(&src, buf, 4096);
		if (n == -2) continue;   /* 還沒有資料：回去看看有沒有新指令 */
		if (n <= 0) {
			out_drain();
			src_close(&src);
			active = 0;
			pthread_mutex_lock(&em);
			if (E.gen == my_gen) { E.audio_done = 1; E.audio_err = n < 0 && !written; E.pos = E.buf_end; E.pos_us = now_us(); }
			pthread_mutex_unlock(&em);
			notify_main();
			continue;
		}
		if (vol < 100) {
			/* 音量用平方，聽起來比較線性 */
			int g = vol * vol;   /* 0～10000 */
			for (int i = 0; i < n * 2; i++) buf[i] = (int16_t)(buf[i] * g / 10000);
		}
		out_write(buf, n);
		written += n;
		double lat = out_latency();
		pthread_mutex_lock(&em);
		if (E.gen == my_gen) {
			int first = !E.audio_started;
			E.buf_end = base + written / (double)src.rate;
			E.pos = MAX(base, E.buf_end - lat);
			E.pos_us = now_us();
			E.audio_started = 1;
			if (first) notify_main();
		}
		pthread_mutex_unlock(&em);
	}
	return NULL;
}

/* ---------------- 畫面 ---------------- */

static int read_full(int fd, unsigned char *b, size_t n, int gen)
{
	size_t got = 0;
	while (got < n) {
		struct pollfd p = { fd, POLLIN, 0 };
		int pr = poll(&p, 1, 100);
		pthread_mutex_lock(&em);
		int stale = E.gen != gen;
		pthread_mutex_unlock(&em);
		if (stale) return -2;
		if (pr == 0 || (pr < 0 && errno == EINTR)) continue;
		if (pr < 0) return -1;
		ssize_t k = read(fd, b + got, n - got);
		if (k == 0) return 0;
		if (k < 0) { if (errno == EINTR || errno == EAGAIN) continue; return -1; }
		got += (size_t)k;
	}
	return 1;
}

static void *video_thread(void *arg)
{
	(void)arg;
	int my_gen = -1, fd = -1, active = 0;
	pid_t pid = 0;
	long nframe = 0;
	double start = 0, fps = 25;
	size_t fbytes = 0;
	unsigned char *scratch = NULL;
	for (;;) {
		pthread_mutex_lock(&em);
		int free_slot = -1;
		for (;;) {
			if (E.gen != my_gen) break;
			if (active) {
				free_slot = -1;
				for (int i = 0; i < NSLOT; i++) if (E.slot[i].state == SLOT_FREE) { free_slot = i; break; }
				if (free_slot >= 0) break;
			}
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += 50 * 1000000L;
			if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
			pthread_cond_timedwait(&ec, &em, &ts);
		}
		if (E.gen != my_gen) {
			my_gen = E.gen;
			char path[PATH_MAX];
			snprintf(path, sizeof path, "%s", E.path);
			int want = E.has_video && path[0] && E.vw > 0 && E.vh > 0;
			start = E.start;
			fps = E.fps > 0 ? E.fps : 25;
			int w = E.vw, h = E.vh;
			char sub[PATH_MAX];
			snprintf(sub, sizeof sub, "%s", E.sub);
			/* 舊的畫格都不要了（主執行緒拿去顯示的會先複製一份，不會用到這裡的記憶體） */
			for (int i = 0; i < NSLOT; i++) if (E.slot[i].state != SLOT_WRITING) E.slot[i].state = SLOT_FREE;
			if (want && (w != E.slot_w || h != E.slot_h)) {
				for (int i = 0; i < NSLOT; i++) { free(E.slot[i].data); E.slot[i].data = NULL; }
				E.slot_w = w; E.slot_h = h;
			}
			E.video_done = !want;
			E.video_err = 0;
			pthread_mutex_unlock(&em);
			kill_child(&pid, &fd);
			active = 0;
			nframe = 0;
			if (want) {
				fbytes = (size_t)w * h * 4;
				free(scratch);
				scratch = malloc(fbytes);
				char ss[32], vf[PATH_MAX + 200];
				snprintf(ss, sizeof ss, "%.3f", start);
				/* 字幕在縮放之後畫，字才會清楚（檔名只會有英數字與 / . _ -，不用跳脫） */
				if (sub[0]) snprintf(vf, sizeof vf, "fps=%.4f,scale=%d:%d:flags=bilinear,subtitles=filename=%s,format=bgra", fps, w, h, sub);
				else snprintf(vf, sizeof vf, "fps=%.4f,scale=%d:%d:flags=bilinear,format=bgra", fps, w, h);
				char *argv[] = { "ffmpeg", "-nostdin", "-v", "error", "-ss", ss, "-i", path, "-map", "0:V:0", "-an", "-sn", "-dn",
				                 "-vf", vf, "-f", "rawvideo", "pipe:1", NULL };
				pid = spawn_pipe(argv, &fd);
				if (pid > 0 && scratch) active = 1;
				else {
					pid = 0;
					pthread_mutex_lock(&em);
					if (E.gen == my_gen) { E.video_done = 1; E.video_err = 1; }
					pthread_mutex_unlock(&em);
					notify_main();
				}
			}
			continue;
		}
		/* 有空位：讀下一格 */
		if (!E.slot[free_slot].data) E.slot[free_slot].data = malloc(fbytes);
		unsigned char *dst = E.slot[free_slot].data;
		E.slot[free_slot].state = SLOT_WRITING;
		double pts = start + nframe / fps;
		/* 落後太多（電腦太慢）：這一格讀了直接丟掉 */
		int late = E.has_audio && E.audio_started && !E.paused && pts < eng_clock_locked() - 0.25;
		pthread_mutex_unlock(&em);
		int r = dst ? read_full(fd, late ? scratch : dst, fbytes, my_gen) : -1;
		pthread_mutex_lock(&em);
		E.slot[free_slot].state = SLOT_FREE;
		if (r == 1 && E.gen == my_gen && !late) {
			E.slot[free_slot].pts = pts;
			E.slot[free_slot].gen = my_gen;
			E.slot[free_slot].state = SLOT_READY;
		}
		if (r != 1 && r != -2 && E.gen == my_gen) {
			E.video_done = 1;
			E.video_err = r < 0 || nframe == 0;
			active = 0;
		}
		pthread_mutex_unlock(&em);
		if (r == 1) nframe++;
		if (r != -2) notify_main();
		if (r != 1 && r != -2) kill_child(&pid, &fd);
	}
	return NULL;
}

/* ---------------- 主執行緒用的指令 ---------------- */

static void eng_load(const char *path, const Info *in, double start, int paused, int vw, int vh, const char *sub)
{
	pthread_mutex_lock(&em);
	E.gen++;
	snprintf(E.sub, sizeof E.sub, "%s", sub ? sub : "");
	snprintf(E.path, sizeof E.path, "%s", path ? path : "");
	E.start = start;
	E.paused = paused;
	E.dec = in ? in->dec : 0;
	E.has_audio = in && in->has_audio;
	E.has_video = in && in->has_video;
	E.vw = vw; E.vh = vh;
	E.fps = in && in->fps > 0 ? MIN(in->fps, 60) : 25;
	E.audio_started = 0;
	E.audio_done = !E.has_audio;
	E.video_done = !E.has_video;
	E.audio_err = E.video_err = 0;
	E.pos = E.buf_end = start;
	E.wall_pos = start;
	E.wall_us = paused ? 0 : now_us();
	pthread_cond_broadcast(&ec);
	pthread_mutex_unlock(&em);
}

static void eng_seek(double t, int vw, int vh, const char *sub)
{
	pthread_mutex_lock(&em);
	if (!E.path[0]) { pthread_mutex_unlock(&em); return; }
	E.gen++;
	if (sub) snprintf(E.sub, sizeof E.sub, "%s", sub);
	E.start = MAX(0, t);
	if (vw > 0) { E.vw = vw; E.vh = vh; }
	E.audio_started = 0;
	E.audio_done = !E.has_audio;
	E.video_done = !E.has_video;
	E.audio_err = E.video_err = 0;
	E.pos = E.buf_end = E.start;
	E.wall_pos = E.start;
	E.wall_us = E.paused ? 0 : now_us();
	pthread_cond_broadcast(&ec);
	pthread_mutex_unlock(&em);
}

static void eng_pause(int p)
{
	pthread_mutex_lock(&em);
	if (p != E.paused) {
		if (p) {
			E.wall_pos = eng_clock_locked();
			if (E.has_audio && E.audio_started) E.pos = E.buf_end;   /* 緩衝裡剩下的會播完，停在那裡 */
		}
		E.paused = p;
		if (!p) { E.wall_us = now_us(); E.pos_us = now_us(); }
	}
	pthread_cond_broadcast(&ec);
	pthread_mutex_unlock(&em);
}

static void eng_stop(void) { eng_load(NULL, NULL, 0, 1, 0, 0, NULL); }

static void eng_volume(int v, int muted)
{
	pthread_mutex_lock(&em);
	E.volume = CLAMP(v, 0, 100);
	E.muted = muted;
	pthread_mutex_unlock(&em);
}

/* 這一軌播完了嗎（聲音播完、畫面也都顯示了） */
static int eng_finished(int *err)
{
	pthread_mutex_lock(&em);
	int ready = 0;
	for (int i = 0; i < NSLOT; i++) if (E.slot[i].state == SLOT_READY && E.slot[i].gen == E.gen) ready = 1;
	int done = E.path[0] && E.audio_done && E.video_done && !ready;
	/* 影片的聲音壞了但畫面好的：不算錯，照樣看 */
	if (err) *err = E.has_video ? E.video_err && (!E.has_audio || E.audio_err || !E.audio_started) : E.has_audio && E.audio_err;
	pthread_mutex_unlock(&em);
	return done;
}

/* 取出現在該顯示的畫格，複製到 dst（w×h BGRA）；回傳 1 = 有新的畫格。*next_due 是下一格還要等幾秒 */
static int eng_take_frame(unsigned char *dst, int w, int h, int first, double *next_due)
{
	pthread_mutex_lock(&em);
	double clock = eng_clock_locked();
	/* 聲音還沒開始出來的時候先不要動（除了跳位置後的第一格） */
	int waiting = E.has_audio && !E.audio_started && !E.audio_done;
	int best = -1;
	for (int i = 0; i < NSLOT; i++) {
		if (E.slot[i].state != SLOT_READY || E.slot[i].gen != E.gen) continue;
		int due = first || (!waiting && E.slot[i].pts <= clock + 0.008);
		if (due && (best < 0 || E.slot[i].pts > E.slot[best].pts)) best = i;
	}
	*next_due = 1;
	for (int i = 0; i < NSLOT; i++)
		if (E.slot[i].state == SLOT_READY && E.slot[i].gen == E.gen && i != best && (best < 0 || E.slot[i].pts > E.slot[best].pts))
			*next_due = MIN(*next_due, MAX(0.002, E.slot[i].pts - clock));
	int got = 0;
	if (best >= 0) {
		if (E.slot_w == w && E.slot_h == h && dst) { memcpy(dst, E.slot[best].data, (size_t)w * h * 4); got = 1; }
		double bp = E.slot[best].pts;
		for (int i = 0; i < NSLOT; i++)
			if (E.slot[i].state == SLOT_READY && (E.slot[i].gen != E.gen || E.slot[i].pts <= bp)) E.slot[i].state = SLOT_FREE;
		pthread_cond_broadcast(&ec);
	}
	/* 舊世代的畫格也清掉 */
	for (int i = 0; i < NSLOT; i++) if (E.slot[i].state == SLOT_READY && E.slot[i].gen != E.gen) { E.slot[i].state = SLOT_FREE; pthread_cond_broadcast(&ec); }
	pthread_mutex_unlock(&em);
	return got;
}

/* ------------------------------------------------------------------ */
/* 讀清單上各檔案的資訊（背景）                                          */
/* ------------------------------------------------------------------ */

typedef struct { int id; char path[PATH_MAX]; int cover; } MetaJob;
typedef struct { int id; Info in; int cover; } MetaResult;
static MetaJob *mjobs;
static int nmjobs, mjcap;
static MetaResult *mres;
static int nmres, mrcap;
static pthread_mutex_t mm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mc = PTHREAD_COND_INITIALIZER;

static void meta_request(int id, const char *path, int cover)
{
	pthread_mutex_lock(&mm);
	if (nmjobs == mjcap) { mjcap = MAX(64, mjcap * 2); mjobs = realloc(mjobs, (size_t)mjcap * sizeof *mjobs); }
	/* 封面（正在播的那首）優先 */
	int at = cover ? 0 : nmjobs;
	memmove(mjobs + at + 1, mjobs + at, (size_t)(nmjobs - at) * sizeof *mjobs);
	mjobs[at].id = id;
	mjobs[at].cover = cover;
	snprintf(mjobs[at].path, sizeof mjobs[0].path, "%s", path);
	nmjobs++;
	pthread_cond_signal(&mc);
	pthread_mutex_unlock(&mm);
}

static void meta_cancel_all(void)
{
	pthread_mutex_lock(&mm);
	nmjobs = 0;
	pthread_mutex_unlock(&mm);
}

static int meta_take(MetaResult *out)
{
	pthread_mutex_lock(&mm);
	int ok = nmres > 0;
	if (ok) { *out = mres[0]; memmove(mres, mres + 1, (size_t)(nmres - 1) * sizeof *mres); nmres--; }
	pthread_mutex_unlock(&mm);
	return ok;
}

static void *meta_thread(void *arg)
{
	(void)arg;
	for (;;) {
		pthread_mutex_lock(&mm);
		while (!nmjobs) pthread_cond_wait(&mc, &mm);
		MetaJob j = mjobs[0];
		memmove(mjobs, mjobs + 1, (size_t)(nmjobs - 1) * sizeof *mjobs);
		nmjobs--;
		pthread_mutex_unlock(&mm);
		MetaResult r;
		memset(&r, 0, sizeof r);
		r.id = j.id;
		r.cover = j.cover;
		probe(j.path, &r.in, j.cover);
		if (j.cover && !r.in.cover && !r.in.has_video) ffmpeg_cover(j.path, &r.in);
		if (!j.cover) { free(r.in.cover); r.in.cover = NULL; r.in.cover_len = 0; }
		pthread_mutex_lock(&mm);
		if (nmres == mrcap) { mrcap = MAX(64, mrcap * 2); mres = realloc(mres, (size_t)mrcap * sizeof *mres); }
		mres[nmres++] = r;
		pthread_mutex_unlock(&mm);
		notify_main();
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* 字幕（.srt）                                                         */
/* ------------------------------------------------------------------ */

static int valid_utf8(const unsigned char *s, size_t n)
{
	for (size_t i = 0; i < n; ) {
		unsigned c = s[i];
		int k = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : -1;
		if (k < 0 || i + k >= n + (k == 0)) return 0;
		for (int j = 1; j <= k; j++) if ((s[i + j] & 0xc0) != 0x80) return 0;
		i += (size_t)k + 1;
	}
	return 1;
}

static long srt_ms(const char *p, const char **end)
{
	int h, m, sec, ms;
	int nread = 0;
	if (sscanf(p, "%d:%d:%d%*[,.]%d%n", &h, &m, &sec, &ms, &nread) < 4) return -1;
	if (end) *end = p + nread;
	return ((long)h * 3600 + m * 60 + sec) * 1000 + ms;
}

static void srt_time(FILE *f, long ms)
{
	if (ms < 0) ms = 0;
	fprintf(f, "%02ld:%02ld:%02ld,%03ld", ms / 3600000, ms / 60000 % 60, ms / 1000 % 60, ms % 1000);
}

/* 把字幕轉成 UTF-8、時間減掉 start 秒，寫到 out（ffmpeg 從 -ss 的位置開始時，字幕的時間是從 0 算的） */
static int write_subtitle(const char *src, double start, const char *out)
{
	size_t n = 0;
	FILE *f = fopen(src, "rb");
	if (!f) return 0;
	size_t cap = 1 << 16;
	char *t = malloc(cap);
	size_t k;
	while (t && (k = fread(t + n, 1, cap - n - 1, f)) > 0) {
		n += k;
		if (cap - n < 2) { if (cap >= 16u << 20) break; char *nt = realloc(t, cap *= 2); if (!nt) break; t = nt; }
	}
	fclose(f);
	if (!t) return 0;
	t[n] = 0;
	char *text = t;
	if (n >= 3 && !memcmp(t, "\xef\xbb\xbf", 3)) { text += 3; n -= 3; }
	char *conv = NULL;
	if (!valid_utf8((unsigned char *)text, n)) {
		/* 台灣的舊字幕多半是 Big5 */
		iconv_t cd = iconv_open("UTF-8", legacy_cs[0] ? legacy_cs : "CP1252");
		if (cd != (iconv_t)-1) {
			size_t ol = n * 3 + 16, il = n;
			conv = malloc(ol + 1);
			char *ip = text, *op = conv;
			while (conv && il && iconv(cd, &ip, &il, &op, &ol) == (size_t)-1) {
				if (errno == EILSEQ || errno == EINVAL) { ip++; il--; } else break;   /* 壞掉的位元組跳過 */
			}
			if (conv) { *op = 0; text = conv; }
			iconv_close(cd);
		}
	}
	FILE *o = fopen(out, "w");
	if (!o) { free(t); free(conv); return 0; }
	long shift = (long)(start * 1000);
	int idx = 0, keep = 0;
	char *save = NULL;
	for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		size_t l = strlen(line);
		if (l && line[l - 1] == '\r') line[--l] = 0;
		const char *arrow = strstr(line, "-->");
		const char *e1;
		long a = arrow ? srt_ms(line, &e1) : -1, b = arrow ? srt_ms(arrow + 3 + strspn(arrow + 3, " "), NULL) : -1;
		if (a >= 0 && b >= 0) {
			keep = b - shift > 0;
			if (keep) {
				if (idx) fputc('\n', o);
				fprintf(o, "%d\n", ++idx);
				srt_time(o, a - shift);
				fputs(" --> ", o);
				srt_time(o, b - shift);
				fputc('\n', o);
			}
			continue;
		}
		if (!keep) continue;
		/* 字幕編號那一行（下一個時間行的前一行）不要；空行代表這一句結束 */
		int digits = l > 0 && strspn(line, "0123456789") == l;
		if (!l) { keep = 0; continue; }
		if (digits) continue;
		fprintf(o, "%s\n", line);
	}
	fclose(o);
	free(t);
	free(conv);
	return idx > 0;
}

/* 把影片裡的第 stream 軌字幕存成 .srt（要讀過整個檔案，在背景執行緒做） */
static int extract_subtitle(const char *video, int stream, const char *out)
{
	char map[32];
	snprintf(map, sizeof map, "0:%d", stream);
	char *argv[] = { "ffmpeg", "-nostdin", "-v", "error", "-y", "-i", (char *)video, "-map", map, "-f", "srt", (char *)out, NULL };
	int fd;
	pid_t pid = spawn_pipe(argv, &fd);
	if (pid < 0) return 0;
	char b[256];
	while (read(fd, b, sizeof b) > 0) {}
	close(fd);
	int st = 1;
	waitpid(pid, &st, 0);
	struct stat sb;
	return WIFEXITED(st) && WEXITSTATUS(st) == 0 && !stat(out, &sb) && sb.st_size > 0;
}

/* 影片旁邊所有同名的字幕檔（影片.srt、影片.zh-TW.srt…），中文的排前面；回傳個數 */
static int find_subtitles(const char *video, char out[][PATH_MAX], int max)
{
	char dir[PATH_MAX], stem[NAME_MAX + 1];
	snprintf(dir, sizeof dir, "%s", video);
	char *sl = strrchr(dir, '/');
	if (!sl) return 0;
	*sl = 0;
	snprintf(stem, sizeof stem, "%s", sl + 1);
	char *dot = strrchr(stem, '.');
	if (dot) *dot = 0;
	size_t sl_len = strlen(stem);
	DIR *d = opendir(dir[0] ? dir : "/");
	if (!d) return 0;
	struct dirent *e;
	int n = 0, score[16];
	while ((e = readdir(d)) && n < max && n < 16) {
		const char *nm = e->d_name;
		size_t l = strlen(nm);
		if (l < sl_len + 4 || strncmp(nm, stem, sl_len) || strcasecmp(nm + l - 4, ".srt") || nm[sl_len] != '.') continue;
		const char *mid = nm + sl_len;
		int sc = l == sl_len + 4 ? 2 : 1;
		if (strcasestr(mid, ".zh") || strcasestr(mid, ".cht") || strcasestr(mid, ".chi") || strcasestr(mid, ".tc") || strcasestr(mid, "big5") || strstr(mid, "中")) sc = 3;
		snprintf(out[n], PATH_MAX, "%s/%s", dir, nm);
		score[n++] = sc;
	}
	closedir(d);
	/* 依分數排序（簡單的插入排序） */
	for (int i = 1; i < n; i++)
		for (int j = i; j > 0 && score[j] > score[j - 1]; j--) {
			int t = score[j]; score[j] = score[j - 1]; score[j - 1] = t;
			char tmp[PATH_MAX];
			memcpy(tmp, out[j], PATH_MAX); memcpy(out[j], out[j - 1], PATH_MAX); memcpy(out[j - 1], tmp, PATH_MAX);
		}
	return n;
}

/* 畫面解不出來（例如 ffmpeg-free 沒有 HEVC 解碼器）：聲音可能照樣在播 */
static int eng_video_failed(void)
{
	pthread_mutex_lock(&em);
	int f = E.has_video && E.video_done && E.video_err;
	pthread_mutex_unlock(&em);
	return f;
}

/* 這台電腦的 ffmpeg 有沒有 codec 的解碼器（Fedora／Rocky 的 ffmpeg-free 因為專利沒有 H.264、HEVC 等）。
 * 查不到清單（ffmpeg 壞了）時當作有，免得誤報。AV1 另外看：ffmpeg 內建的 av1 只能用硬體，要 libdav1d／libaom 才能軟體解 */
static int ffmpeg_can_decode(const char *codec)
{
	static char *list;
	static int loaded;
	if (!codec || !*codec) return 1;
	if (!loaded) {
		loaded = 1;
		char *argv[] = { "ffmpeg", "-hide_banner", "-decoders", NULL };
		list = run_capture(argv);
	}
	if (!list || !strstr(list, "------")) return 1;
	char key[64];
	snprintf(key, sizeof key, "(codec %s)", codec);
	if (strstr(list, key)) return 1;
	if (!strcmp(codec, "av1")) return 0;
	char want[64];
	snprintf(want, sizeof want, " %s ", codec);
	for (const char *l = strstr(list, "------"); l && (l = strchr(l, '\n')); ) {
		l++;
		if (l[0] == ' ' && (l[1] == 'V' || l[1] == 'A' || l[1] == 'S')) {
			const char *sp = strchr(l + 1, ' ');
			if (sp && !strncmp(sp, want, strlen(want))) return 1;
		}
	}
	return 0;
}

/* 編碼名稱換成大家看得懂的寫法 */
static const char *codec_label(const char *c)
{
	static const struct { const char *id, *name; } L[] = {
		{ "h264", "H.264" }, { "hevc", "H.265（HEVC）" }, { "vp9", "VP9" }, { "vp8", "VP8" }, { "av1", "AV1" }, { "mpeg4", "MPEG-4" },
		{ "aac", "AAC" }, { "mp3", "MP3" }, { "opus", "Opus" }, { "vorbis", "Vorbis" }, { "flac", "FLAC" }, { "ac3", "AC-3" }, { "eac3", "E-AC-3" },
		{ "wmv3", "WMV" }, { "vc1", "VC-1" }, { "alac", "ALAC" },
	};
	for (unsigned i = 0; i < LEN(L); i++) if (!strcmp(c, L[i].id)) return L[i].name;
	return c;
}

static int ffmpeg_has_subtitles(void)
{
	static int cached = -1;
	if (cached >= 0) return cached;
	char *argv[] = { "ffmpeg", "-hide_banner", "-filters", NULL };
	char *out = run_capture(argv);
	cached = out && strstr(out, " subtitles ") ? 1 : 0;
	free(out);
	return cached;
}

static void engine_start(int wake_fd)
{
	notify_fd = wake_fd;
	mpg123_init();
	/* 舊 MP3 標籤的編碼，照介面語言猜 */
	const char *l = pm_lang();
	if (!strncmp(l, "zh_CN", 5) || !strncmp(l, "zh_SG", 5)) snprintf(legacy_cs, sizeof legacy_cs, "GB18030");
	else if (!strncmp(l, "ja", 2)) snprintf(legacy_cs, sizeof legacy_cs, "CP932");
	else if (!strncmp(l, "ko", 2)) snprintf(legacy_cs, sizeof legacy_cs, "CP949");
	else if (!strncmp(l, "zh", 2)) snprintf(legacy_cs, sizeof legacy_cs, "CP950");
	E.volume = 100;
	pthread_t t;
	pthread_create(&t, NULL, audio_thread, NULL);
	pthread_create(&t, NULL, video_thread, NULL);
	pthread_create(&t, NULL, meta_thread, NULL);
}
