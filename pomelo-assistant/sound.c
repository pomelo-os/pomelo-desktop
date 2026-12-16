/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sound.c — 小柚的聲音
 *
 * 音效：每次播放時用程式合成一小段 WAV（22050 Hz 單聲道，幾 KB），寫進 memfd，
 * 交給 paplay／pw-play／aplay 其中一個播放，不需要任何音效檔。音色有三種：
 * 電子（帶一點奇次諧波的方波感）、鈴聲（正弦加上不協和泛音、慢慢消失）、泡泡（每個音往上滑）。
 *
 * 朗讀：有 espeak-ng 就直接用（可以調音高、語速），沒有就用 speech-dispatcher 的 spd-say。
 * 朗讀的行程有自己的行程群組，停止時整組結束；snd_speaking() 讓機器人說話時嘴巴跟著動。
 */
#define _GNU_SOURCE
#include "sound.h"
#include <pomelo.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RATE 22050

typedef struct { double f0, f1; int ms; } Note;
static const Note seqs[SND_COUNT][3] = {
	[SND_CALL]  = { { 880, 880, 70 }, { 1320, 1320, 100 } },                  /* 嗶嗶↑：來了 */
	[SND_REPLY] = { { 1047, 1047, 75 }, { 1319, 1319, 75 }, { 1568, 1568, 130 } },   /* Do Mi Sol：想好了 */
	[SND_ERROR] = { { 660, 660, 110 }, { 440, 440, 180 } },                   /* 嗚嗚↓ */
	[SND_PICK]  = { { 520, 1250, 150 } },                                       /* 咻↑：被抱起來 */
	[SND_DROP]  = { { 950, 430, 120 } },                                        /* 啵↓：放下 */
	[SND_BYE]   = { { 1568, 1568, 75 }, { 1319, 1319, 75 }, { 1047, 1047, 160 } },   /* Sol Mi Do：掰掰 */
};
#define GAP_MS 25

static const char *player(void)
{
	static const char *p;
	if (!p) p = pm_have("paplay") ? "paplay" : pm_have("pw-play") ? "pw-play" : pm_have("aplay") ? "aplay" : "";
	return p;
}

static void put16(unsigned char *p, unsigned v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); }
static void put32(unsigned char *p, unsigned v) { put16(p, v & 0xffff); put16(p + 2, v >> 16); }

/* 合成一段音效，回傳 WAV（呼叫者 free），*len 為位元組數 */
static unsigned char *synth(int kind, int style, int volume, size_t *len)
{
	const Note *seq = seqs[kind];
	int notes = 0, total_ms = 0;
	for (int i = 0; i < 3 && seq[i].ms; i++) { notes++; total_ms += seq[i].ms + GAP_MS; }
	int tail_ms = style == 1 ? 380 : 30;
	int n = (total_ms + tail_ms) * RATE / 1000;
	double *mix = calloc((size_t)n, sizeof *mix);
	if (!mix) return NULL;
	int start = 0;
	for (int k = 0; k < notes; k++) {
		const Note *nt = &seq[k];
		double d = nt->ms / 1000.0, ph = 0;
		int len_s = (nt->ms + (style == 1 ? 360 : 0)) * RATE / 1000;
		for (int i = 0; i < len_s && start + i < n; i++) {
			double t = (double)i / RATE, u = t / d < 1 ? t / d : 1;
			double f = nt->f0 + (nt->f1 - nt->f0) * u, s, env;
			if (style == 2) f *= 0.75 + 0.6 * u;          /* 泡泡：往上滑 */
			ph += 2 * M_PI * f / RATE;
			if (style == 1) {                              /* 鈴聲 */
				s = sin(ph) + 0.25 * sin(2.76 * ph) * exp(-t * 14);
				env = (t < 0.003 ? t / 0.003 : 1) * exp(-t * 7);
			} else if (style == 2) {                       /* 泡泡 */
				if (t > d) break;
				s = sin(ph);
				env = pow(sin(M_PI * u), 0.7);
			} else {                                       /* 電子 */
				if (t > d) break;
				s = (sin(ph) + 0.6 * sin(3 * ph) / 3 + 0.4 * sin(5 * ph) / 5) / 1.25;
				env = t < 0.004 ? t / 0.004 : d - t < 0.018 ? (d - t) / 0.018 : 1;
			}
			mix[start + i] += s * env;
		}
		start += (nt->ms + GAP_MS) * RATE / 1000;
	}
	double v = volume < 0 ? 0 : volume > 100 ? 1 : volume / 100.0;
	double gain = 0.55 * pow(v, 1.6);
	*len = 44 + (size_t)n * 2;
	unsigned char *w = malloc(*len);
	if (!w) { free(mix); return NULL; }
	memcpy(w, "RIFF", 4); put32(w + 4, (unsigned)(*len - 8)); memcpy(w + 8, "WAVEfmt ", 8);
	put32(w + 16, 16); put16(w + 20, 1); put16(w + 22, 1); put32(w + 24, RATE); put32(w + 28, RATE * 2);
	put16(w + 32, 2); put16(w + 34, 16); memcpy(w + 36, "data", 4); put32(w + 40, (unsigned)n * 2);
	for (int i = 0; i < n; i++) {
		double x = mix[i] * gain;
		x = x > 1 ? 1 : x < -1 ? -1 : x;
		put16(w + 44 + i * 2, (unsigned)(int16_t)lrint(x * 32000) & 0xffff);
	}
	free(mix);
	return w;
}

void snd_play_with(int kind, int style, int volume)
{
	if (kind < 0 || kind >= SND_COUNT || volume <= 0 || !*player()) return;
	size_t len;
	unsigned char *w = synth(kind, style, volume, &len);
	if (!w) return;
	int fd = memfd_create("pomelo-assistant-sound", 0);
	if (fd < 0 || write(fd, w, len) != (ssize_t)len) { if (fd >= 0) close(fd); free(w); return; }
	free(w);
	char path[32];
	snprintf(path, sizeof path, "/dev/fd/%d", fd);
	pid_t pid = fork();
	if (pid == 0) {   /* 兩次 fork：播放程式不會變成殭屍，也不用等它 */
		if (fork() == 0) {
			setsid();
			int nul = open("/dev/null", O_RDWR);
			if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
			const char *p = player();
			if (!strcmp(p, "aplay")) execlp(p, p, "-q", path, (char *)NULL);
			else execlp(p, p, path, (char *)NULL);
			_exit(127);
		}
		_exit(0);
	}
	if (pid > 0) waitpid(pid, NULL, 0);
	close(fd);
}

void snd_play(int kind)
{
	if (!pm_conf_int("assistant.sfx", 1)) return;
	snd_play_with(kind, pm_conf_int("assistant.sfx_style", 0), pm_conf_int("assistant.volume", 60));
}

/* ------------------------------------------------------------------ */
/* 朗讀                                                                */
/* ------------------------------------------------------------------ */

/* Piper 2023.11.14-2（C++ 版，內附修好普通話的 espeak-ng 1.52）；只收這版能用的聲音（piper_version 1.0.0） */
const struct SndRuntime snd_piper = {
	"https://github.com/rhasspy/piper/releases/download/2023.11.14-2/piper_linux_x86_64.tar.gz",
	"a50cb45f355b7af1f6d758c1b360717877ba0a398cc8cbe6d2a7a3a26e225992", 26460462,
};
static const SndVoice voices[] = {
	{ "zh", "zh_CN-huayan-medium", "zh/zh_CN/huayan/medium", "9929917bf8cabb26fd528ea44d3a6699c11e87317a14765312420be230be0f3d", "d521dc45504a8ccc99e325822b35946dd701840bfb07e3dbb31a40929ed6a82b", 63201294, 4822 },
	{ "en", "en_US-amy-medium", "en/en_US/amy/medium", "b3a6e47b57b8c7fbe6a0ce2518161a50f59a9cdd8a50835c02cb02bdd6206c18", "95a23eb4d42909d38df73bb9ac7f45f597dbfcde2d1bf9526fdeaf5466977d77", 63201294, 4882 },
	{ "de", "de_DE-thorsten-medium", "de/de_DE/thorsten/medium", "7e64762d8e5118bb578f2eea6207e1a35a8e0c30595010b666f983fc87bb7819", "974adee790533adb273a1ac88f49027d2a1b8f0f2cf4905954a4791e79264e85", 63201294, 4819 },
	{ "es", "es_ES-davefx-medium", "es/es_ES/davefx/medium", "6658b03b1a6c316ee4c265a9896abc1393353c2d9e1bca7d66c2c442e222a917", "0e0dda87c732f6f38771ff274a6380d9252f327dca77aa2963d5fbdf9ec54842", 63201294, 4817 },
	{ "fr", "fr_FR-siwis-medium", "fr/fr_FR/siwis/medium", "641d1ab097da2b81128c076810edb052b385decc8be3381814802a64a73baf99", "39479916c2db192b5ac9764daddd0c744d83e023ad890c6976c0633ae4df8959", 63201294, 4875 },
	{ "it", "it_IT-paola-medium", "it/it_IT/paola/medium", "6fc918b5a0ea6137382833dddfa567bffbe6a5060c02043c87192ee59c04210c", "aea19c0a7fce29fbc359b93f10e7902854401e4c95ae2ea328ae516b15d296cf", 63511038, 7099 },
	{ "pt", "pt_BR-faber-medium", "pt/pt_BR/faber/medium", "858555e3a064209c57088fe6bd70c4c3dc54d03eaa00c45d5ecaf43a33f95aa7", "7e694de195ae3fc36dd732c445eb04fb49b649854893cb5506b978f0d50a1d6f", 63201294, 4855 },
	{ "ru", "ru_RU-irina-medium", "ru/ru_RU/irina/medium", "8ff38212d23da300bbe3705c645e6e5b9475f0bfde01558eb17813e22acaaaaa", "c2ec28bb38e2b59e93b959b3e40348c1afebbd272f30fed5d41205d08e98a9d7", 63201294, 4765 },
	{ "vi", "vi_VN-vais1000-medium", "vi/vi_VN/vais1000/medium", "ec7c89e2c85f4d1edc24b6120c18aaf1bda614f06b511567eb9c7c0de15e2dab", "fafb9da1354ed4b77c31af228ed41fb41cd825c14cffa105454b25e6ae751ee0", 63201294, 4860 },
};
#define PIPER_RATE 22050

static char voice_dir[4096];
static pid_t tts_pid, tts_pid2;   /* 播放程式（念完的時候）、Piper（合成完就結束） */
static const char *lang_override;   /* 非 NULL 時取代 pm_lang()（snd_say_lang 用，念完這一句就清掉） */

void snd_init(const char *data_dir) { snprintf(voice_dir, sizeof voice_dir, "%s/voice", data_dir); }

/* 平常跟介面語言一樣；snd_say_lang 念一句指定語言時改用這個 */
static const char *eff_lang(void) { return lang_override ? lang_override : pm_lang(); }

const SndVoice *snd_voice(void)
{
	const char *l = eff_lang();
	for (unsigned i = 0; i < sizeof voices / sizeof voices[0]; i++)
		if (!strncmp(l, voices[i].lang, 2)) return &voices[i];
	return NULL;
}

void snd_voice_paths(char *dir, char *onnx, char *json, size_t n)
{
	const SndVoice *v = snd_voice();
	if (dir) snprintf(dir, n, "%s", voice_dir);
	if (onnx) snprintf(onnx, n, "%s/%s.onnx", voice_dir, v ? v->name : "none");
	if (json) snprintf(json, n, "%s/%s.onnx.json", voice_dir, v ? v->name : "none");
}

void snd_voice_url(const SndVoice *v, int json, char *out, size_t n)
{
	snprintf(out, n, "https://huggingface.co/rhasspy/piper-voices/resolve/main/%s/%s.onnx%s", v->path, v->name, json ? ".json" : "");
}

static long long fsize(const char *p)
{
	struct stat st;
	return stat(p, &st) ? -1 : (long long)st.st_size;
}

long long snd_voice_missing(void)
{
	const SndVoice *v = snd_voice();
	if (!v || !voice_dir[0]) return -1;
	char p[4200], onnx[4200], json[4200];
	long long need = 0;
	snprintf(p, sizeof p, "%s/piper/piper", voice_dir);
	if (access(p, X_OK)) need += snd_piper.size;
	snd_voice_paths(NULL, onnx, json, sizeof onnx);
	if (fsize(onnx) != v->size) need += v->size;
	if (fsize(json) != v->json_size) need += v->json_size;
	return need;
}

/* 有沒有能播「原始音訊」的程式（Piper 一邊合成一邊輸出） */
static const char *raw_player(void)
{
	static const char *p;
	if (!p) p = pm_have("paplay") ? "paplay" : pm_have("aplay") ? "aplay" : "";
	return p;
}

/* espeak-ng 1.51（Ubuntu 24.04）的普通話會把聲調數字用英文念，日文漢字也念不出來，這些語言不用它 */
static int espeak_ok_for_lang(void)
{
	const char *l = eff_lang();
	return strncmp(l, "zh", 2) && strncmp(l, "ja", 2) && strncmp(l, "th", 2);
}

int snd_tts_engine(void)
{
	if (snd_voice_missing() == 0 && *raw_player()) return 3;
	static int e = -1;
	if (e < 0) e = !espeak_ok_for_lang() ? 0 : pm_have("espeak-ng") ? 1 : pm_have("spd-say") ? 2 : 0;
	return e;
}

/* 介面語言 → espeak-ng 聲音、speech-dispatcher 語言 */
static void voice_for_lang(const char **espeak, const char **spd)
{
	static const struct { const char *lang, *espeak, *spd; } m[] = {
		{ "zh", "cmn", "zh" }, { "ja", "ja", "ja" }, { "ko", "ko", "ko" }, { "en", "en-us", "en" },
		{ "de", "de", "de" }, { "es", "es", "es" }, { "fr", "fr-fr", "fr" }, { "id", "id", "id" },
		{ "it", "it", "it" }, { "pt", "pt-br", "pt" }, { "ru", "ru", "ru" }, { "th", "th", "th" }, { "vi", "vi", "vi" },
	};
	const char *l = eff_lang();
	*espeak = "en-us"; *spd = "en";
	for (unsigned i = 0; i < sizeof m / sizeof m[0]; i++)
		if (!strncmp(l, m[i].lang, 2)) { *espeak = m[i].espeak; *spd = m[i].spd; return; }
}

/* 念之前整理：去掉網址、Markdown 符號、表情符號，最多念大約 900 位元組 */
static void speech_text(const char *in, char *out, size_t n)
{
	size_t o = 0;
	const unsigned char *s = (const unsigned char *)in;
	while (*s && o + 5 < n && o < 900) {
		if (!strncmp((const char *)s, "http://", 7) || !strncmp((const char *)s, "https://", 8)) {
			while (*s && *s != ' ' && *s != '\n') s++;
			continue;
		}
		unsigned c = *s;
		int cl = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
		for (int i = 1; i < cl; i++) if (!s[i]) { cl = i; break; }
		unsigned cp = c;
		if (cl == 2) cp = (c & 0x1f) << 6 | (s[1] & 0x3f);
		else if (cl == 3) cp = (c & 0x0f) << 12 | (s[1] & 0x3f) << 6 | (s[2] & 0x3f);
		else if (cl == 4) cp = (c & 0x07) << 18 | (s[1] & 0x3f) << 12 | (s[2] & 0x3f) << 6 | (s[3] & 0x3f);
		int drop = c < 0x80 && c && strchr("*#`_~>|[]", (int)c);
		drop |= cp >= 0x1f000 || (cp >= 0x2600 && cp <= 0x27bf) || cp == 0xfe0f || cp == 0x200d || (cp >= 0x2190 && cp <= 0x21ff);
		if (c == '\n' || c == '\t' || c == '\r') { if (o && out[o - 1] != ' ') out[o++] = ' '; }
		else if (!drop && !(c == ' ' && o && out[o - 1] == ' ')) { memcpy(out + o, s, (size_t)cl); o += (size_t)cl; }
		s += cl;
	}
	out[o] = 0;
}

static int reap(pid_t *p)
{
	if (*p <= 0) return 1;
	if (waitpid(*p, NULL, WNOHANG) == 0) return 0;
	*p = 0;   /* 結束了（或 SIGCHLD 設成自動回收，已經不在了） */
	return 1;
}

void snd_stop(void)
{
	if (tts_pid <= 0 && tts_pid2 <= 0) return;
	pid_t g = tts_pid2 > 0 ? tts_pid2 : tts_pid;   /* 行程群組 = 第一個開的行程 */
	kill(-g, SIGTERM);
	if (tts_pid > 0) kill(tts_pid, SIGTERM);
	for (int i = 0; i < 40 && !(reap(&tts_pid) & reap(&tts_pid2)); i++)   /* 最多等 0.2 秒 */
		nanosleep(&(struct timespec){ 0, 5000000 }, NULL);
	if (tts_pid > 0 || tts_pid2 > 0) {
		kill(-g, SIGKILL);
		if (tts_pid > 0) waitpid(tts_pid, NULL, 0);
		if (tts_pid2 > 0) waitpid(tts_pid2, NULL, 0);
		tts_pid = tts_pid2 = 0;
	}
}

int snd_speaking(void)
{
	reap(&tts_pid2);
	return !reap(&tts_pid);
}

static pid_t start(char *const argv[], int in, int out, pid_t group)
{
	pid_t pid = fork();
	if (pid == 0) {
		setpgid(0, group);
		int nul = open("/dev/null", O_RDWR);
		dup2(in >= 0 ? in : nul, 0);
		dup2(out >= 0 ? out : nul, 1);
		dup2(nul, 2);
		for (int fd = 3; fd < 64; fd++) close(fd);
		execvp(argv[0], argv);
		_exit(127);
	}
	if (pid > 0) setpgid(pid, group ? group : pid);
	return pid;
}

void snd_say(const char *text, int force)
{
	static int registered;
	if (!force && !pm_conf_int("assistant.speak", 0)) return;
	int eng = snd_tts_engine();
	if (!eng || !text) return;
	snd_stop();
	char t[1024];
	speech_text(text, t, sizeof t);
	if (!t[0]) return;
	if (!registered) { atexit(snd_stop); registered = 1; }

	int voice = pm_conf_int("assistant.voice", 0), rate = pm_conf_int("assistant.rate", 1), vol = pm_conf_int("assistant.volume", 60);
	voice = voice < 0 || voice > 2 ? 0 : voice;
	rate = rate < 0 || rate > 2 ? 1 : rate;
	vol = vol < 0 ? 0 : vol > 100 ? 100 : vol;
	char a1[64], a2[64], a3[64], a4[64];
	int tin[2];
	if (pipe(tin)) return;

	if (eng == 3) {
		/* Piper 沒有音高可以調：用比較高（低）的取樣率播放就變高（低），語速再反過來補回來 */
		static const double pitch[] = { 1.18, 1.0, 0.87 }, length[] = { 1.25, 1.0, 0.8 };
		char bin[4200], onnx[4200], json[4200], data[4200];
		snd_voice_paths(NULL, onnx, json, sizeof onnx);
		snprintf(bin, sizeof bin, "%s/piper/piper", voice_dir);
		snprintf(data, sizeof data, "%s/piper/espeak-ng-data", voice_dir);
		snprintf(a1, sizeof a1, "%.3f", length[rate] * pitch[voice]);
		char *pv[] = { bin, "--model", onnx, "--config", json, "--espeak_data", data, "--length_scale", a1, "--output-raw", NULL };
		int aud[2];
		if (pipe(aud)) { close(tin[0]); close(tin[1]); return; }
		tts_pid2 = start(pv, tin[0], aud[1], 0);
		int r = (int)lround(PIPER_RATE * pitch[voice]);
		const char *pl = raw_player();
		char *qv[12];
		int k = 0;
		if (!strcmp(pl, "paplay")) {
			snprintf(a2, sizeof a2, "--rate=%d", r);
			snprintf(a3, sizeof a3, "--volume=%d", vol * 65536 / 100);
			qv[k++] = "paplay"; qv[k++] = "--raw"; qv[k++] = "--format=s16le"; qv[k++] = "--channels=1"; qv[k++] = a2; qv[k++] = a3;
		} else {
			snprintf(a2, sizeof a2, "%d", r);
			qv[k++] = "aplay"; qv[k++] = "-q"; qv[k++] = "-t"; qv[k++] = "raw"; qv[k++] = "-f"; qv[k++] = "S16_LE";
			qv[k++] = "-c"; qv[k++] = "1"; qv[k++] = "-r"; qv[k++] = a2; qv[k++] = "-";
		}
		qv[k] = NULL;
		tts_pid = tts_pid2 > 0 ? start(qv, aud[0], -1, tts_pid2) : -1;
		close(aud[0]); close(aud[1]);
	} else if (eng == 1) {
		static const int pitch[] = { 78, 50, 28 }, speed[] = { 130, 165, 205 };
		static const char *variant[] = { "+f3", "", "+m3" };
		const char *ev, *sl;
		voice_for_lang(&ev, &sl);
		snprintf(a1, sizeof a1, "%s%s", ev, variant[voice]);
		snprintf(a2, sizeof a2, "%d", pitch[voice]);
		snprintf(a3, sizeof a3, "%d", speed[rate]);
		snprintf(a4, sizeof a4, "%d", vol * 14 / 10);
		char *ev_[] = { "espeak-ng", "--stdin", "-v", a1, "-p", a2, "-s", a3, "-a", a4, NULL };
		tts_pid = start(ev_, tin[0], -1, 0);
	} else {
		static const int pitch[] = { 60, 0, -50 }, speed[] = { -35, 0, 35 };
		static char *type[] = { "child_female", NULL, "male1" };
		const char *ev, *sl;
		voice_for_lang(&ev, &sl);
		snprintf(a2, sizeof a2, "%d", pitch[voice]);
		snprintf(a3, sizeof a3, "%d", speed[rate]);
		snprintf(a4, sizeof a4, "%d", vol * 2 - 100);
		char *sv[20];
		int k = 0;
		sv[k++] = "spd-say"; sv[k++] = "-w"; sv[k++] = "-l"; sv[k++] = (char *)sl;
		sv[k++] = "-p"; sv[k++] = a2; sv[k++] = "-r"; sv[k++] = a3; sv[k++] = "-i"; sv[k++] = a4;
		if (type[voice]) { sv[k++] = "-t"; sv[k++] = type[voice]; }
		sv[k++] = "--"; sv[k++] = t; sv[k] = NULL;
		tts_pid = start(sv, -1, -1, 0);
	}
	close(tin[0]);
	if (eng != 2) {   /* 文字從 stdin 送進去（不會被當成選項） */
		size_t L = strlen(t);
		t[L] = '\n';
		ssize_t w = write(tin[1], t, L + 1);
		(void)w;
	}
	close(tin[1]);
}

void snd_say_lang(const char *text, const char *lang, int force)
{
	lang_override = lang;
	snd_say(text, force);   /* 組指令列時就用完 lang_override 了（fork 之前），回來前清掉沒關係 */
	lang_override = NULL;
}
