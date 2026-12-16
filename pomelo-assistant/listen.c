/* SPDX-License-Identifier: GPL-3.0-or-later */
/* listen.c — 小柚聽你說話
 *
 * 錄音：用系統的 parecord（PulseAudio／PipeWire）、pw-record 或 arecord 錄成 16 kHz 單聲道 WAV，
 * 檔案放在 $XDG_RUNTIME_DIR（只有自己讀得到、在記憶體裡），辨識完就刪掉。
 * 一邊錄一邊讀檔案的尾巴算音量：先量環境的雜音，聲音比雜音大一截、持續 0.2 秒算開始說話，
 * 說話之後安靜 1 秒就當作說完了，自動停止。8 秒都沒說話、或說了 20 秒，也會停下來。
 * 辨識：sherpa-onnx 的 sherpa-onnx-offline ＋ SenseVoice-Small（int8），一句話不到一秒，完全離線。
 */
#define _GNU_SOURCE
#include "listen.h"
#include "zh.h"
#include <pomelo.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RATE 16000

const LsnFile lsn_runtime = {
	"https://github.com/k2-fsa/sherpa-onnx/releases/download/v1.13.8/sherpa-onnx-v1.13.8-linux-x64-shared-no-tts.tar.bz2",
	"d0f96c8b65c6cd0974fada22737e337de81bc8cd2abbec2e39caf358b1eec5fc", 24802494,
};
#define MODEL_REPO "https://huggingface.co/csukuangfj/sherpa-onnx-sense-voice-zh-en-ja-ko-yue-2024-07-17/resolve/2365baeacb507f821a0c8120fcee3d484dba7a07"
const LsnFile lsn_model = { MODEL_REPO "/model.int8.onnx", "c71f0ce00bec95b07744e116345e33d8cbbe08cef896382cf907bf4b51a2cd51", 239233841 };
const LsnFile lsn_tokens = { MODEL_REPO "/tokens.txt", "f449eb28dc567533d7fa59be34e2abca8784f771850c78a47fb731a31429a1dc", 315894 };

static char base[4096], wav[4096];
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int state;
static pid_t rec_pid;
static pthread_t worker;
static int worker_on;
static char result[2048], failure[256];
/* 音量與說完了沒 */
static long t_start, last_size;
static double level, floor_rms;
static int frames, voiced_ms, silent_ms, spoke;
static char rec_lang[8] = "auto";   /* 這次錄音要用哪種語言辨識（lsn_start_lang 指定，lsn_start 用介面語言） */

static long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

void lsn_init(const char *data_dir)
{
	snprintf(base, sizeof base, "%s/listen", data_dir);
	const char *rt = getenv("XDG_RUNTIME_DIR");
	snprintf(wav, sizeof wav, "%s/pomelo-listen-%d.wav", rt && *rt ? rt : data_dir, (int)getpid());
}

void lsn_paths(char *dir, char *bin, char *model, char *tokens, size_t n)
{
	if (dir) snprintf(dir, n, "%s", base);
	if (bin) snprintf(bin, n, "%s/bin/sherpa-onnx-offline", base);
	if (model) snprintf(model, n, "%s/model.int8.onnx", base);
	if (tokens) snprintf(tokens, n, "%s/tokens.txt", base);
}

const char *lsn_lang(void)
{
	const char *l = pm_lang();
	if (!strncmp(l, "zh", 2)) return strstr(l, "HK") || strstr(l, "MO") ? "auto" : "zh";   /* 香港：國語、粵語都可能 */
	if (!strncmp(l, "en", 2)) return "en";
	if (!strncmp(l, "ja", 2)) return "ja";
	if (!strncmp(l, "ko", 2)) return "ko";
	return NULL;
}

static long long fsize(const char *p)
{
	struct stat st;
	return stat(p, &st) ? -1 : (long long)st.st_size;
}

long long lsn_missing(void)
{
	char bin[4096], model[4096], tokens[4096];
	lsn_paths(NULL, bin, model, tokens, sizeof bin);
	long long need = 0;
	if (access(bin, X_OK)) need += lsn_runtime.size;
	if (fsize(model) != lsn_model.size) need += lsn_model.size;
	if (fsize(tokens) != lsn_tokens.size) need += lsn_tokens.size;
	return need;
}

static const char *recorder(void)
{
	return pm_have("parecord") ? "parecord" : pm_have("pw-record") ? "pw-record" : pm_have("arecord") ? "arecord" : NULL;
}

int lsn_can_record(void) { return recorder() != NULL; }
int lsn_state(void) { pthread_mutex_lock(&mu); int s = state; pthread_mutex_unlock(&mu); return s; }
double lsn_level(void) { return level; }

int lsn_start(char *err, size_t en) { return lsn_start_lang(lsn_lang(), err, en); }

int lsn_start_lang(const char *lang, char *err, size_t en)
{
	const char *r = recorder();
	if (!r) { snprintf(err, en, "%s", _("找不到錄音程式（parecord、pw-record 或 arecord）")); return -1; }
	if (lsn_state() != LSN_IDLE) return -1;
	snprintf(rec_lang, sizeof rec_lang, "%s", lang ? lang : "auto");
	unlink(wav);
	pid_t p = fork();
	if (p < 0) { snprintf(err, en, "%s", _("沒辦法開始錄音")); return -1; }
	if (!p) {
		setpgid(0, 0);
		int fd = open("/dev/null", O_RDWR);
		if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); }
		umask(077);
		if (!strcmp(r, "parecord"))
			execlp(r, r, "--rate=16000", "--channels=1", "--format=s16le", "--file-format=wav", "--latency-msec=50", wav, (char *)NULL);
		else if (!strcmp(r, "pw-record"))
			execlp(r, r, "--rate", "16000", "--channels", "1", "--format", "s16", "--latency", "50ms", wav, (char *)NULL);
		else execlp(r, r, "-q", "-t", "wav", "-f", "S16_LE", "-r", "16000", "-c", "1", wav, (char *)NULL);
		_exit(127);
	}
	setpgid(p, p);
	pthread_mutex_lock(&mu);
	rec_pid = p;
	state = LSN_REC;
	result[0] = failure[0] = 0;
	pthread_mutex_unlock(&mu);
	t_start = now_ms();
	last_size = 44;   /* WAV 檔頭 */
	level = 0;
	floor_rms = -1;
	frames = voiced_ms = silent_ms = spoke = 0;
	return 0;
}

/* 錄音程式被強制結束時檔頭的長度可能還是 0：照檔案大小補上 */
static void fix_wav(const char *path)
{
	int fd = open(path, O_RDWR);
	if (fd < 0) return;
	unsigned char h[256];
	ssize_t n = pread(fd, h, sizeof h, 0);
	long long sz = fsize(path);
	if (n >= 44 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVE", 4)) {
		for (ssize_t i = 12; i + 8 <= n;) {
			uint32_t cl = h[i + 4] | h[i + 5] << 8 | h[i + 6] << 16 | (uint32_t)h[i + 7] << 24;
			if (!memcmp(h + i, "data", 4)) {
				uint32_t want = (uint32_t)(sz - i - 8), riff = (uint32_t)(sz - 8);
				unsigned char b[4];
				if (cl != want) { b[0] = want & 255; b[1] = want >> 8 & 255; b[2] = want >> 16 & 255; b[3] = want >> 24; if (pwrite(fd, b, 4, i + 4) != 4) break; }
				b[0] = riff & 255; b[1] = riff >> 8 & 255; b[2] = riff >> 16 & 255; b[3] = riff >> 24;
				if (pwrite(fd, b, 4, 4) != 4) break;
				break;
			}
			if (cl > 0x7fffffff) break;
			i += 8 + cl + (cl & 1);
		}
	}
	close(fd);
}

/* 從一行 JSON 裡拿出 "text" 的值 */
static int json_text(const char *line, char *out, size_t n)
{
	const char *p = strstr(line, "\"text\"");
	if (!p) return -1;
	p = strchr(p + 6, ':');
	if (!p) return -1;
	while (*++p == ' ') ;
	if (*p != '"') return -1;
	size_t o = 0;
	for (p++; *p && *p != '"' && o + 4 < n; p++) {
		if (*p != '\\') { out[o++] = *p; continue; }
		p++;
		if (*p == 'n' || *p == 't') out[o++] = ' ';
		else if (*p == 'u' && p[1] && p[2] && p[3] && p[4]) {
			char hx[5] = { p[1], p[2], p[3], p[4], 0 };
			unsigned c = (unsigned)strtoul(hx, NULL, 16);
			p += 4;
			if (c < 0x80) out[o++] = (char)c;
			else if (c < 0x800) { out[o++] = (char)(0xc0 | c >> 6); out[o++] = (char)(0x80 | (c & 63)); }
			else { out[o++] = (char)(0xe0 | c >> 12); out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63)); }
		} else if (*p) out[o++] = *p;
		else break;
	}
	out[o] = 0;
	return 0;
}

static int transcribe_core(const char *path, const char *lang, char *raw, size_t rn, char *err, size_t en)
{
	char bin[4096], model[4096], tokens[4096], a1[4200], a2[4200], a3[64], a4[32];
	lsn_paths(NULL, bin, model, tokens, sizeof bin);
	raw[0] = 0;
	if (access(bin, X_OK) || fsize(model) != lsn_model.size) { snprintf(err, en, "%s", _("還沒下載語音辨識：請先到小幫手的設定下載")); return -1; }
	long nproc = sysconf(_SC_NPROCESSORS_ONLN);
	snprintf(a1, sizeof a1, "--tokens=%s", tokens);
	snprintf(a2, sizeof a2, "--sense-voice-model=%s", model);
	snprintf(a3, sizeof a3, "--sense-voice-language=%s", lang ? lang : "auto");
	snprintf(a4, sizeof a4, "--num-threads=%ld", nproc > 4 ? 4 : nproc < 1 ? 1 : nproc);
	int pfd[2];
	if (pipe(pfd)) { snprintf(err, en, "%s", _("辨識失敗")); return -1; }
	pid_t p = fork();
	if (!p) {
		setpgid(0, 0);
		dup2(pfd[1], 1);
		int fd = open("/dev/null", O_RDWR);
		if (fd >= 0) { dup2(fd, 0); dup2(fd, 2); }
		close(pfd[0]);
		close(pfd[1]);
		execl(bin, bin, a1, a2, a3, "--sense-voice-use-itn=1", a4, path, (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	if (p < 0) { close(pfd[0]); snprintf(err, en, "%s", _("辨識失敗")); return -1; }
	/* 讀結果（最多等 60 秒） */
	char buf[16384];
	size_t got = 0;
	long until = now_ms() + 60000;
	fcntl(pfd[0], F_SETFL, O_NONBLOCK);
	for (;;) {
		ssize_t k = read(pfd[0], buf + got, sizeof buf - 1 - got);
		if (k > 0) { got += (size_t)k; if (got >= sizeof buf - 1) break; continue; }
		if (k == 0) break;
		if (errno != EAGAIN && errno != EINTR) break;
		if (now_ms() > until) { kill(-p, SIGKILL); break; }
		usleep(20000);
	}
	buf[got] = 0;
	close(pfd[0]);
	int st = 0;
	waitpid(p, &st, 0);
	/* 最後一個有 "text" 的那一行 */
	char *line = NULL;
	for (char *s = buf; s && *s;) {
		char *e = strchr(s, '\n');
		if (e) *e = 0;
		if (*s == '{' && strstr(s, "\"text\"")) line = s;
		s = e ? e + 1 : NULL;
	}
	if (!line || json_text(line, raw, rn)) {
		snprintf(err, en, "%s", WIFEXITED(st) && WEXITSTATUS(st) == 127 ? _("語音辨識程式沒辦法執行") : _("辨識失敗"));
		return -1;
	}
	return 0;
}

int lsn_transcribe(const char *path, char *raw, size_t rn, char *err, size_t en)
{
	return transcribe_core(path, lsn_lang(), raw, rn, err, en);
}

void lsn_tidy(const char *raw, char *out, size_t n)
{
	const char *l = pm_lang();
	int to = strncmp(l, "zh", 2) ? ZH_KEEP : strstr(l, "HK") || strstr(l, "MO") ? ZH_HK : strstr(l, "CN") || strstr(l, "SG") ? ZH_KEEP : ZH_TW;
	zh_convert(raw, to, out, n);
	/* 去掉前後空白與句尾的句號（問號、驚嘆號留著） */
	size_t s = strspn(out, " ");
	if (s) memmove(out, out + s, strlen(out + s) + 1);
	for (size_t k = strlen(out); k;) {
		if (out[k - 1] == ' ' || out[k - 1] == '.') out[--k] = 0;
		else if (k >= 3 && !strcmp(out + k - 3, "。")) { k -= 3; out[k] = 0; }
		else break;
	}
}

static void *work(void *arg)
{
	(void)arg;
	pid_t p;
	pthread_mutex_lock(&mu);
	p = rec_pid;
	pthread_mutex_unlock(&mu);
	/* 等錄音程式寫完檔案（SIGINT 之後正常結束），太久就強制結束 */
	if (p > 0) {
		int st;
		long until = now_ms() + 2000;
		while (waitpid(p, &st, WNOHANG) == 0) {
			if (now_ms() > until) { kill(-p, SIGKILL); waitpid(p, &st, 0); break; }
			usleep(20000);
		}
	}
	fix_wav(wav);
	char raw[2048], err[256] = "";
	int r = transcribe_core(wav, rec_lang, raw, sizeof raw, err, sizeof err);
	unlink(wav);   /* 錄下來的聲音不留 */
	pthread_mutex_lock(&mu);
	rec_pid = 0;
	if (r) { snprintf(failure, sizeof failure, "%s", err); state = LSN_FAIL; }
	else {
		lsn_tidy(raw, result, sizeof result);
		if (!result[0]) { snprintf(failure, sizeof failure, "%s", _("沒有聽清楚，可以再說一次嗎？")); state = LSN_FAIL; }
		else state = LSN_DONE;
	}
	pthread_mutex_unlock(&mu);
	return NULL;
}

void lsn_stop(void)
{
	pthread_mutex_lock(&mu);
	if (state != LSN_REC) { pthread_mutex_unlock(&mu); return; }
	state = LSN_WORK;
	if (rec_pid > 0) kill(-rec_pid, SIGINT);
	pthread_mutex_unlock(&mu);
	if (worker_on) pthread_join(worker, NULL);
	worker_on = !pthread_create(&worker, NULL, work, NULL);
	if (!worker_on) { pthread_mutex_lock(&mu); state = LSN_FAIL; snprintf(failure, sizeof failure, "%s", _("辨識失敗")); pthread_mutex_unlock(&mu); }
}

void lsn_cancel(void)
{
	pthread_mutex_lock(&mu);
	int s = state;
	pid_t p = rec_pid;
	if (s == LSN_REC) { state = LSN_IDLE; rec_pid = 0; }
	pthread_mutex_unlock(&mu);
	if (s == LSN_REC && p > 0) {
		kill(-p, SIGKILL);
		waitpid(p, NULL, 0);
		unlink(wav);
	}
	/* 辨識中：讓它做完，結果丟掉 */
	if (s == LSN_WORK || s == LSN_DONE || s == LSN_FAIL) {
		if (worker_on) { pthread_join(worker, NULL); worker_on = 0; }
		pthread_mutex_lock(&mu);
		state = LSN_IDLE;
		pthread_mutex_unlock(&mu);
	}
	level = 0;
}

/* 讀錄音檔新增的部分，每 20 毫秒一格算音量，判斷開始說話、說完了 */
static void analyse(void)
{
	long long sz = fsize(wav);
	if (sz <= last_size) return;
	int fd = open(wav, O_RDONLY);
	if (fd < 0) return;
	long long from = last_size;
	if (sz - from > RATE * 2 * 2) from = sz - RATE * 2 * 2;   /* 落後太多：只看最後兩秒 */
	from &= ~1LL;
	size_t len = (size_t)(sz - from) & ~(size_t)1;
	int16_t *s = malloc(len);
	ssize_t k = s ? pread(fd, s, len, from) : -1;
	close(fd);
	if (k <= 0) { free(s); return; }
	int ns = (int)(k / 2), fl = RATE / 50;
	int used = 0;
	for (int i = 0; i + fl <= ns; i += fl, used += fl) {
		double e = 0;
		for (int j = 0; j < fl; j++) e += (double)s[i + j] * s[i + j];
		double rms = sqrt(e / fl) / 32768.0;
		frames++;
		/* 雜音：一開始的最小值，之後慢慢往上追 */
		if (floor_rms < 0 || rms < floor_rms) floor_rms = rms;
		else floor_rms += (rms - floor_rms) * 0.002;
		double on = fmax(0.012, floor_rms * 4), off = fmax(0.007, floor_rms * 2.5);
		if (rms > on) { voiced_ms += 20; if (voiced_ms >= 200) spoke = 1; }
		else if (!spoke) voiced_ms = voiced_ms > 20 ? voiced_ms - 20 : 0;
		if (spoke) silent_ms = rms < off ? silent_ms + 20 : 0;
		double db = rms > 0 ? 20 * log10(rms) : -100, lv = (db + 55) / 45;
		lv = lv < 0 ? 0 : lv > 1 ? 1 : lv;
		level = lv > level ? lv : level * 0.85 + lv * 0.15;
	}
	free(s);
	last_size = from + (long long)used * 2;
}

int lsn_poll(char *text, size_t n, char *err, size_t en)
{
	pthread_mutex_lock(&mu);
	int s = state;
	pid_t p = rec_pid;
	pthread_mutex_unlock(&mu);
	if (s == LSN_REC) {
		analyse();
		long el = now_ms() - t_start;
		int st;
		if (p > 0 && waitpid(p, &st, WNOHANG) == p) {   /* 錄音程式自己結束了：大概是沒有麥克風或音訊服務 */
			pthread_mutex_lock(&mu);
			rec_pid = 0;
			pthread_mutex_unlock(&mu);
			if (fsize(wav) < RATE) {   /* 不到半秒 */
				pthread_mutex_lock(&mu);
				state = LSN_FAIL;
				snprintf(failure, sizeof failure, "%s", _("錄不到聲音：請確認麥克風有接上，而且沒有被靜音"));
				pthread_mutex_unlock(&mu);
				return lsn_poll(text, n, err, en);
			}
			lsn_stop();
		} else if (spoke && silent_ms >= 1000) lsn_stop();          /* 說完了 */
		else if (!spoke && el > 8000) {                             /* 一直沒說話 */
			lsn_cancel();
			snprintf(err, en, "%s", _("沒有聽到聲音：請確認麥克風有接上、音量夠大"));
			return LSN_FAIL;
		} else if (el > 20000) lsn_stop();                          /* 說太久了 */
		return lsn_state();
	}
	if (s == LSN_DONE || s == LSN_FAIL) {
		if (worker_on) { pthread_join(worker, NULL); worker_on = 0; }
		pthread_mutex_lock(&mu);
		if (s == LSN_DONE) snprintf(text, n, "%s", result);
		else snprintf(err, en, "%s", failure);
		state = LSN_IDLE;
		pthread_mutex_unlock(&mu);
		level = 0;
	}
	return s;
}
