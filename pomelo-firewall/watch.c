/* SPDX-License-Identifier: GPL-3.0-or-later */
/* watch.c — 日誌式自動封鎖的核心：失敗登入解析、滑動視窗計數（有上限、會清理）、豁免判斷
 *
 * 不用正規表示式（避免 ReDoS）：全部是固定字串比對與逐字掃描，每行長度有上限，複雜度 O(行長)。
 * 防日誌注入：使用者名稱可以是攻擊者寫的（例如 "x from 9.9.9.9"），所以位址只取「最後一個 ' port N' 前面的那個詞」，
 * 那一段是 sshd 自己附加的，攻擊者無法控制。 */
#include "fw.h"
#include <ctype.h>

void fw_tracker_init(FwTracker *t, int count, int window, int max)
{
	memset(t, 0, sizeof *t);
	t->count = count; t->window = window; t->max = max > 0 ? max : 4096;
}
void fw_tracker_free(FwTracker *t) { free(t->t); memset(t, 0, sizeof *t); }
void fw_tracker_gc(FwTracker *t, time_t now)
{
	int k = 0;
	for (int i = 0; i < t->n; i++) {
		if (t->t[i].banned_until > now) { t->t[k++] = t->t[i]; continue; }
		if (now - t->t[i].last > t->window) continue;
		t->t[k++] = t->t[i];
	}
	t->n = k;
}
int fw_tracker_hit(FwTracker *t, const char *ip, time_t now)
{
	FwTrack *f = NULL;
	for (int i = 0; i < t->n; i++) if (!strcmp(t->t[i].ip, ip)) { f = &t->t[i]; break; }
	if (!f) {
		if (t->n >= t->max) {
			fw_tracker_gc(t, now);
			if (t->n >= t->max) {                      /* 還是滿的：丟掉最舊的一筆（不會讓表無限長大） */
				int old = 0;
				for (int i = 1; i < t->n; i++) if (t->t[i].last < t->t[old].last) old = i;
				t->t[old] = t->t[--t->n];
				t->dropped++;
			}
		}
		if (t->n >= t->cap) { t->cap = t->cap ? t->cap * 2 : 64; if (t->cap > t->max + 1) t->cap = t->max + 1; t->t = realloc(t->t, (size_t)t->cap * sizeof *t->t); }
		f = &t->t[t->n++];
		memset(f, 0, sizeof *f);
		fw_cpy(f->ip, sizeof f->ip, ip);
		f->first = now;
	}
	if (f->banned_until > now) return 0;                 /* 已經封鎖中：不重複觸發 */
	if (now - f->first > t->window) { f->first = now; f->fails = 0; }
	f->fails++; f->last = now;
	if (f->fails >= t->count) { f->fails = 0; f->first = now; f->banned_until = now + 1; return 1; }
	return 0;
}
int fw_ip_exempt(const char *ip, int priv)
{
	uint8_t b[16]; int v6;
	if (fw_parse_ip(ip, &v6, b)) return 1;               /* 看不懂的位址：不封 */
	if (!v6) {
		if (b[0] == 127 || b[0] == 0) return 1;
		if (!priv) return 0;
		return b[0] == 10 || (b[0] == 172 && (b[1] & 0xF0) == 16) || (b[0] == 192 && b[1] == 168) || (b[0] == 169 && b[1] == 254);
	}
	static const uint8_t lo[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
	if (!memcmp(b, lo, 16)) return 1;
	if (!priv) return 0;
	return (b[0] == 0xfe && (b[1] & 0xC0) == 0x80) || (b[0] & 0xFE) == 0xFC;
}
int fw_log_parse_ssh(const char *line, char *ip, size_t n)
{
	size_t len = strlen(line);
	if (len > 2000 || len < 20) return 0;
	const char *sd = strstr(line, "sshd");
	if (!sd) return 0;
	/* 行程名稱必須是 sshd[ 或 sshd-session[（後面緊接 [ 或 :），避免主機名稱或訊息內容含 sshd */
	const char *q = sd + 4;
	if (!strncmp(q, "-session", 8)) q += 8;
	if (*q != '[' && *q != ':') return 0;
	const char *msg = strstr(q, ": ");
	if (!msg) return 0;
	msg += 2;
	static const char *const bad[] = { "Failed password for", "Failed publickey for", "Invalid user ", "authentication failure", "Connection closed by authenticating user", "Disconnected from authenticating user",
		"maximum authentication attempts exceeded", "Connection reset by authenticating user", "Failed keyboard-interactive", "Unable to negotiate", "Did not receive identification string", "Bad protocol version identification", "Connection closed by invalid user", "Disconnected from invalid user" };
	int hit = 0;
	for (size_t i = 0; i < LEN_(bad); i++) if (strstr(msg, bad[i])) { hit = 1; break; }
	if (!hit) return 0;
	/* 最後一個 " port " 之前的詞 */
	const char *p = NULL, *s = msg;
	while ((s = strstr(s, " port ")) != NULL) { p = s; s += 6; }
	const char *end;
	if (p) {
		if (!isdigit((unsigned char)p[6])) return 0;
		end = p;
	} else {
		/* 沒有 port 的格式：「... from IP」在行尾 */
		const char *f = NULL; s = msg;
		while ((s = strstr(s, " from ")) != NULL) { f = s; s += 6; }
		if (!f) return 0;
		end = f + 6 + strcspn(f + 6, " \t\r\n");
		const char *st = f + 6;
		char tmp[64];
		size_t l = (size_t)(end - st);
		if (l == 0 || l >= sizeof tmp) return 0;
		memcpy(tmp, st, l); tmp[l] = 0;
		if (strchr(end, ' ') && strncmp(end, " ", 1) == 0 && end[1] && !isspace((unsigned char)end[1])) return 0;
		if (fw_parse_ip(tmp, NULL, NULL)) return 0;
		fw_cpy(ip, n, tmp);
		return 1;
	}
	const char *st = end;
	while (st > msg && st[-1] != ' ') st--;
	char tmp[64]; size_t l = (size_t)(end - st);
	if (l == 0 || l >= sizeof tmp) return 0;
	memcpy(tmp, st, l); tmp[l] = 0;
	/* 有些格式是 [IP] 或 IP:port，這裡只接受純位址 */
	if (fw_parse_ip(tmp, NULL, NULL)) return 0;
	fw_cpy(ip, n, tmp);
	return 1;
}
static int field(const char *line, const char *key, char *out, size_t n)
{
	const char *p = line;
	size_t kl = strlen(key);
	while ((p = strstr(p, key)) != NULL) {
		if (p == line || p[-1] == ' ') { p += kl; size_t l = strcspn(p, " \r\n"); if (l >= n) return 0; memcpy(out, p, l); out[l] = 0; return 1; }
		p += kl;
	}
	return 0;
}
int fw_log_parse_fw(const char *line, char *src, char *dst, char *proto, int *dport, char *prefix, size_t n)
{
	if (strlen(line) > 2000) return 0;
	const char *in = strstr(line, " IN=");
	if (!in) return 0;
	prefix[0] = 0;
	const char *k = strstr(line, "kernel: ");
	const char *ps = k ? k + 8 : line;
	/* 前綴：kernel: 之後、IN= 之前，去掉 [123.456] 時間戳 */
	if (*ps == '[') { const char *c = strchr(ps, ']'); if (c && c < in) ps = c + 1; }
	while (*ps == ' ') ps++;
	size_t pl = (size_t)(in - ps);
	while (pl && ps[pl - 1] == ' ') pl--;
	if (pl >= n) pl = n - 1;
	if (pl) { memcpy(prefix, ps, pl); prefix[pl] = 0; }
	char tmp[64], sp[16];
	if (!field(in, "SRC=", src, 48) || fw_parse_ip(src, NULL, NULL)) return 0;
	if (!field(in, "DST=", dst, 48) || fw_parse_ip(dst, NULL, NULL)) return 0;
	proto[0] = 0;
	if (field(in, "PROTO=", tmp, sizeof tmp)) fw_cpy(proto, 12, tmp);
	*dport = 0;
	if (field(in, "DPT=", sp, sizeof sp)) *dport = atoi(sp);
	return 1;
}
