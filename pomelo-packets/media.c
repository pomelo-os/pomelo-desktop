/* SPDX-License-Identifier: GPL-3.0-or-later */
/* media.c — RTP 重組與還原（受授權護欄限制）
 *
 * 所有函式第一件事就是檢查 PkAuth.granted：沒有授權就拒絕（回 -13）並在稽核紀錄寫「拒絕」。
 * 成功時寫稽核紀錄（時間、動作、串流、輸出檔名；不含內容）。
 * 音訊：依序號重排、去重、抖動緩衝模擬（遲到封包丟棄）、補洞（靜音或簡單的封包遺失隱藏）、解碼 G.711（A-law／μ-law）、
 * L16、Opus（執行時 dlopen libopus，沒有就明說不支援）、telephone-event（DTMF）、舒適雜訊（以靜音表示）。
 * G.722 與 G.729／AMR／iLBC 等不實作（標示「不支援」，可匯出原始負載）。
 * 影像：H.264（RFC 6184：單一 NAL、STAP-A、FU-A）存成 Annex B；VP8 存成 IVF；都不解碼。 */
#include "pk.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>

#define EACCES_ 13
#define PKMAX(a, b) ((a) > (b) ? (a) : (b))
static int deny(const PkAuth *au, const char *what, const PkRtp *s)
{
	if (au && au->granted) return 0;
	char t[80]; snprintf(t, sizeof t, "stream %d ssrc 0x%08x", s ? s->id : -1, s ? s->ssrc : 0);
	pk_audit("denied", t, what);
	return -EACCES_;
}
void pk_audio_free(PkAudio *a) { free(a->pcm); memset(a, 0, sizeof *a); }

static int16_t ulaw(uint8_t u)
{
	u = (uint8_t)~u;
	int t = ((u & 0x0f) << 3) + 0x84;
	t <<= (u & 0x70) >> 4;
	return (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
}
static int16_t alaw(uint8_t a)
{
	a ^= 0x55;
	int t = (a & 0x0f) << 4, seg = (a & 0x70) >> 4;
	switch (seg) { case 0: t += 8; break; case 1: t += 0x108; break; default: t += 0x108; t <<= seg - 1; }
	return (int16_t)((a & 0x80) ? t : -t);
}

typedef struct { uint32_t pkt, ext; uint32_t ts; uint64_t arr; const uint8_t *pay; uint32_t len; uint8_t pt, marker; } RP;
static int cmp_rp(const void *x, const void *y) { const RP *a = x, *b = y; return a->ext < b->ext ? -1 : a->ext > b->ext ? 1 : 0; }

static int collect(const PkAn *an, const PkCap *c, const PkRtp *s, RP **out, size_t *n)
{
	RP *v = malloc((s->npk + 1) * sizeof *v); size_t k = 0;
	PkDis *d = malloc(sizeof *d);
	uint32_t cyc = 0; int have = 0; uint16_t last = 0;
	for (size_t i = 0; i < s->npk; i++) {
		pk_dissect(&an->reg, &c->rec[s->pkts[i]], pk_data(c, s->pkts[i]), d, NULL);
		if (!(d->layers & PL_RTP)) continue;
		if (have && d->rtp_seq < 0x1000 && last > 0xf000) cyc += 65536;
		have = 1; last = d->rtp_seq;
		uint32_t ext = cyc + d->rtp_seq;
		if (have && d->rtp_seq > 0xf000 && cyc && 0) {}
		v[k++] = (RP){ s->pkts[i], ext, d->rtp_ts, c->rec[s->pkts[i]].ts, d->rtp_pay, d->rtp_paylen, d->rtp_pt, d->rtp_marker };
	}
	free(d);
	qsort(v, k, sizeof *v, cmp_rp);
	size_t m = 0;
	for (size_t i = 0; i < k; i++) if (!m || v[i].ext != v[m - 1].ext) v[m++] = v[i];      /* 去重 */
	*out = v; *n = m; return 0;
}

static void *opus_lib;
int pk_audio_play(const PkAudio *a, int *pid)
{
	if (!a->pcm || !a->n) return -1;
	char path[] = "/tmp/pomelo-pkt-XXXXXX.wav";
	const char *rt = getenv("XDG_RUNTIME_DIR");
	char tmpl[300]; snprintf(tmpl, sizeof tmpl, "%s/pomelo-pkt-XXXXXX", rt ? rt : "/tmp"); (void)path;
	int fd = mkstemp(tmpl); if (fd < 0) return -1;
	uint8_t h[44]; uint32_t dl = (uint32_t)(a->n * 2), rate = (uint32_t)a->rate;
	memcpy(h, "RIFF", 4); uint32_t v = 36 + dl; memcpy(h + 4, &v, 4); memcpy(h + 8, "WAVEfmt ", 8); v = 16; memcpy(h + 16, &v, 4);
	uint16_t w = 1; memcpy(h + 20, &w, 2); memcpy(h + 22, &w, 2); memcpy(h + 24, &rate, 4); v = rate * 2; memcpy(h + 28, &v, 4); w = 2; memcpy(h + 32, &w, 2); w = 16; memcpy(h + 34, &w, 2); memcpy(h + 36, "data", 4); memcpy(h + 40, &dl, 4);
	if (write(fd, h, 44) < 0 || write(fd, a->pcm, dl) < 0) { close(fd); return -1; }
	close(fd);
	pid_t p = fork();
	if (p < 0) return -1;
	if (!p) {
		setsid();
		int dn = open("/dev/null", O_RDWR); dup2(dn, 0); dup2(dn, 1); dup2(dn, 2);
		execlp("paplay", "paplay", tmpl, (char *)NULL);
		execlp("pw-play", "pw-play", tmpl, (char *)NULL);
		execlp("aplay", "aplay", "-q", tmpl, (char *)NULL);
		_exit(127);
	}
	if (pid) *pid = (int)p;
	/* 檔案由系統在播放後清理：這裡不能立刻刪（播放器還在讀）。用延遲刪除的子程序 */
	pid_t q = fork();
	if (q == 0) { setsid(); int st; waitpid(p, &st, 0); unlink(tmpl); _exit(0); }
	return 0;
}

int pk_media_audio(const PkAn *an, const PkCap *c, PkRtp *s, const PkAuth *au, int jb_ms, PkAudio *out)
{
	memset(out, 0, sizeof *out);
	if (deny(au, "decode-audio", s)) return -EACCES_;
	char tg[80]; snprintf(tg, sizeof tg, "stream %d ssrc 0x%08x", s->id, s->ssrc);
	if (s->srtp) { out->unsupported = 1; snprintf(out->why, sizeof out->why, "%s", _("SRTP 已加密：只做統計，不解密")); pk_audit("decode-audio-refused", tg, "srtp"); return -1; }
	const char *cn = s->codec;
	int kind = !strcasecmp(cn, "PCMU") ? 1 : !strcasecmp(cn, "PCMA") ? 2 : !strcasecmp(cn, "L16") ? 3 : !strcasecmp(cn, "opus") ? 4 : 0;
	if (!kind) { out->unsupported = 1; snprintf(out->why, sizeof out->why, _("不支援（編碼：%s）；可匯出原始負載"), cn); pk_audit("decode-audio-unsupported", tg, cn); return -2; }
	RP *v; size_t n; collect(an, c, s, &v, &n);
	if (!n) { free(v); return -3; }
	int rate = kind == 4 ? 48000 : kind == 3 ? 44100 : 8000;
	void *dec = NULL; void *(*ocreate)(int, int, int *) = NULL; int (*odec)(void *, const uint8_t *, int, int16_t *, int, int) = NULL; void (*odestroy)(void *) = NULL;
	if (kind == 4) {
		if (!opus_lib) opus_lib = dlopen("libopus.so.0", RTLD_NOW);
		if (opus_lib) { ocreate = dlsym(opus_lib, "opus_decoder_create"); odec = dlsym(opus_lib, "opus_decode"); odestroy = dlsym(opus_lib, "opus_decoder_destroy"); }
		int e = 0; if (ocreate && odec) dec = ocreate(48000, 1, &e);
		if (!dec) { free(v); out->unsupported = 1; snprintf(out->why, sizeof out->why, "%s", _("不支援 Opus：系統沒有 libopus（請安裝 libopus0）")); return -2; }
	}
	/* 抖動緩衝：深度 ms；自適應＝3 倍平均抖動，限制在 20～200 ms */
	double depth = jb_ms > 0 ? jb_ms : 3.0 * (s->jit_n ? s->jitter_sum / (double)s->jit_n : 0), clockrate = s->rate ? s->rate : 8000;
	if (jb_ms <= 0) depth = depth < 20 ? 20 : depth > 200 ? 200 : depth;
	/* DTMF 的負載類型：登記表中名稱為 telephone-event 的，沒有登記就用 101 */
	int dtmf_pt = 101;
	PkEp *ep = pk_reg_find(&an->reg, s->af, s->dip, s->dport); if (!ep) ep = pk_reg_find(&an->reg, s->af, s->sip, s->sport);
	if (ep) for (int i = 0; i < ep->npt; i++) if (!strncasecmp(ep->map[i].name, "telephone-event", 15)) dtmf_pt = ep->map[i].pt;
	uint32_t ts0 = 0; uint64_t arr0 = 0; int first = 1;
	size_t cap = 0, len = 0; int16_t *pcm = NULL;
	uint32_t last_dtmf_ts = 0xffffffff;
	int16_t lastframe[960]; size_t lastn = 0;
	for (size_t i = 0; i < n; i++) {
		RP *r = &v[i];
		if (r->pt == dtmf_pt && r->len >= 4) {
			static const char K[] = "0123456789*#ABCD";
			if (r->ts != last_dtmf_ts && r->pay[0] < 16 && out->dtmf_n < 60) {
				last_dtmf_ts = r->ts; out->dtmf[out->dtmf_n] = K[r->pay[0]]; out->dtmf_t[out->dtmf_n] = (uint64_t)((r->ts - ts0) * 1000.0 / clockrate); out->dtmf_n++;
			}
			continue;
		}
		if (r->pt == 13) continue;                      /* 舒適雜訊：以靜音表示 */
		if (r->pt != s->pt && s->pt) continue;
		if (first) { ts0 = r->ts; arr0 = r->arr; first = 0; }
		/* 遲到判斷：到達時間超過 (首封包到達 + 該封包相對時間 + 深度) 就丟棄 */
		double due = (double)arr0 / 1e6 + (double)(int32_t)(r->ts - ts0) * 1000.0 / clockrate + depth;
		if ((double)r->arr / 1e6 > due && i > 0) { out->late++; continue; }
		int16_t frame[1920]; size_t fn = 0;
		if (kind == 1) { fn = r->len < 1920 ? r->len : 1920; for (size_t k = 0; k < fn; k++) frame[k] = ulaw(r->pay[k]); }
		else if (kind == 2) { fn = r->len < 1920 ? r->len : 1920; for (size_t k = 0; k < fn; k++) frame[k] = alaw(r->pay[k]); }
		else if (kind == 3) { fn = r->len / 2 < 1920 ? r->len / 2 : 1920; for (size_t k = 0; k < fn; k++) frame[k] = (int16_t)(r->pay[2 * k] << 8 | r->pay[2 * k + 1]); }
		else { int m = odec(dec, r->pay, (int)r->len, frame, 1920, 0); if (m < 0) continue; fn = (size_t)m; }
		double pos_d = (double)(int32_t)(r->ts - ts0) * rate / clockrate;
		if (pos_d < 0) continue;
		size_t pos = (size_t)pos_d;
		if (pos + fn > cap) { size_t nc = (pos + fn) * 2 + 16000; if (nc > (size_t)rate * 7200) nc = (size_t)rate * 7200; if (pos + fn > nc) break; pcm = realloc(pcm, nc * 2); memset(pcm + cap, 0, (nc - cap) * 2); cap = nc; }
		if (pos > len) {                                 /* 補洞：封包遺失隱藏 — 重複上一幀並逐步衰減，超過 60 ms 改靜音 */
			size_t gap = pos - len, fill = 0;
			if (lastn && gap < (size_t)rate * 60 / 1000) { for (size_t k = 0; k < gap; k++) { double att = 1.0 - (double)k / (double)gap * 0.8; pcm[len + k] = (int16_t)(lastframe[k % lastn] * att * 0.7); } fill = gap; }
			out->lost_fill += gap; (void)fill;
		}
		memcpy(pcm + pos, frame, fn * 2);
		if (pos + fn > len) len = pos + fn;
		lastn = fn < 960 ? fn : 960; memcpy(lastframe, frame, lastn * 2);
	}
	if (dec && odestroy) odestroy(dec);
	free(v);
	out->pcm = pcm; out->n = len; out->rate = rate;
	char det[160]; snprintf(det, sizeof det, "codec %s, %zu samples, jitter-buffer %.0f ms", cn, len, depth);
	pk_audit("decode-audio", tg, det);
	return 0;
}

static void w16(FILE *f, unsigned v) { fputc((int)(v & 255), f); fputc((int)((v >> 8) & 255), f); }
static void w32(FILE *f, unsigned v) { w16(f, v & 0xffff); w16(f, v >> 16); }
int pk_media_wav(const PkAudio *a0, const PkAudio *a1, int mode, const char *path, const char *meta, const PkAuth *au, char *err, size_t en)
{
	if (!au || !au->granted) { pk_audit("denied", path, "export-wav"); snprintf(err, en, "%s", _("未取得授權：不能匯出可聽音訊")); return -EACCES_; }
	const PkAudio *A = a0 && a0->pcm ? a0 : NULL, *B = a1 && a1->pcm ? a1 : NULL;
	if (!A && !B) { snprintf(err, en, "%s", _("沒有可匯出的音訊")); return -1; }
	int rate = A ? A->rate : B->rate;
	if (A && B && A->rate != B->rate) { snprintf(err, en, "%s", _("兩個方向的取樣率不同，無法合併")); return -1; }
	size_t n = PKMAX(A ? A->n : 0, B ? B->n : 0);
	int ch = mode == PK_MIX_STEREO ? 2 : 1;
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	FILE *f = fd >= 0 ? fdopen(fd, "wb") : NULL;
	if (!f) { snprintf(err, en, _("無法寫入：%s"), strerror(errno)); return -1; }
	char info[400]; snprintf(info, sizeof info, "%s", meta ? meta : ""); size_t il = strlen(info) + 1, ilp = (il + 1) & ~1u;
	unsigned dl = (unsigned)(n * 2 * (size_t)ch);
	fwrite("RIFF", 1, 4, f); w32(f, 4 + 24 + 8 + dl + 12 + (unsigned)ilp + 8); fwrite("WAVEfmt ", 1, 8, f); w32(f, 16); w16(f, 1); w16(f, (unsigned)ch); w32(f, (unsigned)rate); w32(f, (unsigned)(rate * 2 * ch)); w16(f, (unsigned)(2 * ch)); w16(f, 16);
	fwrite("LIST", 1, 4, f); w32(f, 4 + 8 + (unsigned)ilp); fwrite("INFOICMT", 1, 8, f); w32(f, (unsigned)il); fwrite(info, 1, il, f); if (il & 1) fputc(0, f);
	fwrite("data", 1, 4, f); w32(f, dl);
	for (size_t i = 0; i < n; i++) {
		int x = A && i < A->n ? A->pcm[i] : 0, y = B && i < B->n ? B->pcm[i] : 0;
		if (mode == PK_MIX_STEREO) { w16(f, (unsigned)(x & 0xffff)); w16(f, (unsigned)(y & 0xffff)); }
		else { int m = mode == PK_MIX_A ? x : mode == PK_MIX_B ? y : (x + y); if (m > 32767) m = 32767; if (m < -32768) m = -32768; w16(f, (unsigned)(m & 0xffff)); }
	}
	if (fclose(f)) { snprintf(err, en, "%s", _("寫入失敗")); return -1; }
	pk_audit("export-wav", path, mode == PK_MIX_STEREO ? "stereo" : mode == PK_MIX_BOTH ? "mix" : "single");
	return 0;
}

int pk_media_payload(const PkAn *an, const PkCap *c, PkRtp *s, const PkAuth *au, const char *path, char *err, size_t en)
{
	if (deny(au, "export-payload", s)) { snprintf(err, en, "%s", _("未取得授權：不能匯出內容")); return -EACCES_; }
	RP *v; size_t n; collect(an, c, s, &v, &n);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600); FILE *f = fd >= 0 ? fdopen(fd, "wb") : NULL;
	if (!f) { free(v); snprintf(err, en, _("無法寫入：%s"), strerror(errno)); return -1; }
	for (size_t i = 0; i < n; i++) fwrite(v[i].pay, 1, v[i].len, f);
	fclose(f); free(v);
	char tg[80]; snprintf(tg, sizeof tg, "stream %d ssrc 0x%08x", s->id, s->ssrc); pk_audit("export-payload", tg, path);
	return 0;
}

int pk_media_video(const PkAn *an, const PkCap *c, PkRtp *s, const PkAuth *au, const char *path, char *err, size_t en)
{
	if (deny(au, "export-video", s)) { snprintf(err, en, "%s", _("未取得授權：不能還原影像")); return -EACCES_; }
	int h264 = !strcasecmp(s->codec, "H264"), vp8 = !strcasecmp(s->codec, "VP8");
	if (!h264 && !vp8) { snprintf(err, en, _("不支援的影像編碼：%s（支援 H264、VP8）"), s->codec); return -2; }
	RP *v; size_t n; collect(an, c, s, &v, &n);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600); FILE *f = fd >= 0 ? fdopen(fd, "wb") : NULL;
	if (!f) { free(v); snprintf(err, en, _("無法寫入：%s"), strerror(errno)); return -1; }
	static const uint8_t SC[4] = { 0, 0, 0, 1 };
	if (h264) {
		int in_fu = 0;
		for (size_t i = 0; i < n; i++) {
			const uint8_t *p = v[i].pay; uint32_t l = v[i].len; if (!l) continue;
			int t = p[0] & 31;
			if (t >= 1 && t <= 23) { fwrite(SC, 1, 4, f); fwrite(p, 1, l, f); in_fu = 0; }
			else if (t == 24) { uint32_t o = 1; while (o + 2 <= l) { uint32_t sz = (uint32_t)(p[o] << 8 | p[o + 1]); o += 2; if (o + sz > l) break; fwrite(SC, 1, 4, f); fwrite(p + o, 1, sz, f); o += sz; } in_fu = 0; }
			else if (t == 28 && l >= 2) {
				if (p[1] & 0x80) { fwrite(SC, 1, 4, f); uint8_t hd = (uint8_t)((p[0] & 0xe0) | (p[1] & 31)); fwrite(&hd, 1, 1, f); in_fu = 1; }
				if (in_fu) fwrite(p + 2, 1, l - 2, f);
				if (p[1] & 0x40) in_fu = 0;
			}
		}
	} else {
		/* IVF：先找第一個關鍵幀取寬高 */
		unsigned wd = 640, ht = 480;
		uint8_t *fr = NULL; size_t frn = 0, frc = 0; unsigned nfr = 0; uint64_t t0 = n ? v[0].ts : 0;
		fseek(f, 32, SEEK_SET);
		for (size_t i = 0; i < n; i++) {
			const uint8_t *p = v[i].pay; uint32_t l = v[i].len; if (!l) continue;
			uint32_t o = 1;
			if (p[0] & 0x80) { if (l < 2) continue; uint8_t x = p[1]; o = 2; if (x & 0x80) { if (o < l && (p[o] & 0x80)) o += 2; else o += 1; } if (x & 0x40) o += 1; if (x & 0x30) o += 1; }
			int start = p[0] & 0x10;
			if (start && frn) frn = 0;
			if (o > l) continue;
			if (frn + (l - o) > frc) { frc = (frn + l) * 2; fr = realloc(fr, frc); }
			memcpy(fr + frn, p + o, l - o); frn += l - o;
			if (v[i].marker && frn) {
				if (!(fr[0] & 1) && frn >= 10 && fr[3] == 0x9d && fr[4] == 0x01 && fr[5] == 0x2a && !nfr) { wd = (fr[6] | fr[7] << 8) & 0x3fff; ht = (fr[8] | fr[9] << 8) & 0x3fff; }
				w32(f, (unsigned)frn); w32(f, (unsigned)((v[i].ts - (uint32_t)0) & 0xffffffff)); w32(f, 0); fwrite(fr, 1, frn, f); nfr++; frn = 0;
			}
		}
		(void)t0;
		fseek(f, 0, SEEK_SET); fwrite("DKIF", 1, 4, f); w16(f, 0); w16(f, 32); fwrite("VP80", 1, 4, f); w16(f, wd); w16(f, ht); w32(f, 90000); w32(f, 1); w32(f, nfr); w32(f, 0);
		free(fr);
	}
	fclose(f); free(v);
	char tg[80]; snprintf(tg, sizeof tg, "stream %d ssrc 0x%08x", s->id, s->ssrc); pk_audit("export-video", tg, path);
	return 0;
}
