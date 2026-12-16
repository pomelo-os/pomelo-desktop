/* SPDX-License-Identifier: GPL-3.0-or-later */
/* priv.c — 設定、使用須知同意、本機稽核紀錄、去識別化
 *
 * 稽核紀錄只記「時間、動作、串流、結果」，絕不含封包或通話內容；檔案權限 0600，只在本機。 */
#include "pk.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ctype.h>

#define NOTICE_VER "0.41"
static void dir_of(char *out, size_t n, int data)
{
	const char *x = getenv(data ? "XDG_DATA_HOME" : "XDG_CONFIG_HOME"), *h = getenv("HOME");
	if (x && *x) snprintf(out, n, "%s/pomelo", x); else snprintf(out, n, "%s/%s/pomelo", h ? h : ".", data ? ".local/share" : ".config");
}
static void mkp(const char *d) { char t[600]; snprintf(t, sizeof t, "%s", d); for (char *p = t + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(t, 0700); *p = '/'; } mkdir(t, 0700); }
static void conf_path(char *o, size_t n) { char d[500]; dir_of(d, sizeof d, 0); mkp(d); snprintf(o, n, "%s/packets.conf", d); }
const char *pk_conf_get(const char *key, const char *def)
{
	static char val[256]; char p[600]; conf_path(p, sizeof p);
	FILE *f = fopen(p, "r"); if (!f) return def;
	char line[400]; size_t kl = strlen(key); int found = 0;
	while (fgets(line, sizeof line, f)) if (!strncmp(line, key, kl) && line[kl] == '=') { snprintf(val, sizeof val, "%s", line + kl + 1); val[strcspn(val, "\r\n")] = 0; found = 1; }
	fclose(f);
	return found ? val : def;
}
int pk_conf_int(const char *key, int def) { const char *v = pk_conf_get(key, NULL); return v ? atoi(v) : def; }
void pk_conf_set(const char *key, const char *val)
{
	char p[600], tmp[620]; conf_path(p, sizeof p); snprintf(tmp, sizeof tmp, "%s.new", p);
	FILE *in = fopen(p, "r"), *out = fopen(tmp, "w");
	if (!out) { if (in) fclose(in); return; }
	char line[400]; size_t kl = strlen(key);
	if (in) { while (fgets(line, sizeof line, in)) if (!(!strncmp(line, key, kl) && line[kl] == '=')) fputs(line, out); fclose(in); }
	if (val) fprintf(out, "%s=%s\n", key, val);
	fclose(out); chmod(tmp, 0600); rename(tmp, p);
}
int pk_notice_accepted(void) { const char *v = pk_conf_get("notice", ""); return !strcmp(v, NOTICE_VER); }
void pk_notice_accept(void) { pk_conf_set("notice", NOTICE_VER); pk_audit("notice-accepted", "-", NOTICE_VER); }

const char *pk_audit_path(void) { static char p[600]; char d[500]; dir_of(d, sizeof d, 1); snprintf(p, sizeof p, "%s/packets", d); return (snprintf(p, sizeof p, "%s/packets/audit.log", d), p); }
void pk_audit(const char *action, const char *target, const char *detail)
{
	char d[500]; dir_of(d, sizeof d, 1); strncat(d, "/packets", sizeof d - strlen(d) - 1); mkp(d);
	int fd = open(pk_audit_path(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
	if (fd < 0) return;
	fchmod(fd, 0600);
	time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm); char ts[40]; strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
	char line[700];
	char clean[3][200]; const char *src[3] = { action, target, detail };
	for (int i = 0; i < 3; i++) { snprintf(clean[i], sizeof clean[i], "%s", src[i] ? src[i] : ""); for (char *c = clean[i]; *c; c++) if (*c == '\t' || *c == '\n' || *c == '\r') *c = ' '; }
	int n = snprintf(line, sizeof line, "%s\t%s\t%s\t%s\n", ts, clean[0], clean[1], clean[2]);
	if (write(fd, line, (size_t)n) < 0) {}
	close(fd);
}
char *pk_audit_read(void)
{
	FILE *f = fopen(pk_audit_path(), "r"); if (!f) return strdup("");
	size_t cap = 4096, n = 0; char *b = malloc(cap);
	int ch; while ((ch = fgetc(f)) != EOF) { if (n + 2 > cap) { cap *= 2; b = realloc(b, cap); } b[n++] = (char)ch; if (n > (16u << 20)) break; }
	fclose(f); b[n] = 0; return b;
}
int pk_audit_clear(void) { int r = unlink(pk_audit_path()); pk_audit("audit-cleared", "-", ""); return r; }

/* ---------------------------------------------------------------- 去識別化 */
static void mask_digits(char *s, size_t len)               /* 保留前 3 與後 2，中間換成 * */
{
	if (len < 7) { for (size_t i = len > 2 ? 2 : 0; i < len; i++) s[i] = '*'; return; }
	for (size_t i = 3; i + 2 < len; i++) s[i] = '*';
}
void pk_anon_text(char *s, size_t n)
{
	char *o = malloc(n * 2 + 8); size_t on = 0, L = strlen(s), i = 0;
	while (i < L && on + 40 < n * 2) {
		/* MAC */
		if (i + 17 <= L && isxdigit((unsigned char)s[i]) && s[i + 2] == ':' && s[i + 5] == ':' && s[i + 8] == ':' && s[i + 11] == ':' && s[i + 14] == ':' && isxdigit((unsigned char)s[i + 15])) {
			memcpy(o + on, s + i, 8); on += 8; memcpy(o + on, ":**:**:**", 9); on += 9; i += 17; continue;
		}
		/* IPv4 */
		if (isdigit((unsigned char)s[i]) && (i == 0 || !(isalnum((unsigned char)s[i - 1]) || s[i - 1] == '.'))) {
			unsigned a, b, c, d; int k = 0;
			if (sscanf(s + i, "%u.%u.%u.%u%n", &a, &b, &c, &d, &k) == 4 && a < 256 && b < 256 && c < 256 && d < 256) {
				on += (size_t)snprintf(o + on, 40, "%u.%u.%u.x", a, b, c); i += (size_t)k; continue;
			}
		}
		/* sip: 帳號 */
		if ((!strncasecmp(s + i, "sip:", 4) || !strncasecmp(s + i, "sips:", 5) || !strncasecmp(s + i, "tel:", 4)) ) {
			size_t pl = (s[i + 3] == ':' ) ? 4 : 5; memcpy(o + on, s + i, pl); on += pl; i += pl;
			size_t us = i; while (i < L && s[i] != '@' && s[i] != ';' && s[i] != '>' && s[i] != ' ' && s[i] != '"') i++;
			if (i < L && s[i] == '@') {
				size_t ul = i - us; char u[100]; snprintf(u, sizeof u, "%.*s", (int)(ul < 99 ? ul : 99), s + us);
				int alld = 1; for (size_t q = 0; q < strlen(u); q++) if (!isdigit((unsigned char)u[q]) && u[q] != '+') alld = 0;
				if (alld) mask_digits(u, strlen(u)); else { for (size_t q = 1; q < strlen(u); q++) u[q] = '*'; }
				on += (size_t)snprintf(o + on, 110, "%s", u);
			} else { size_t ul = i - us; char u[100]; snprintf(u, sizeof u, "%.*s", (int)(ul < 99 ? ul : 99), s + us); mask_digits(u, strlen(u)); on += (size_t)snprintf(o + on, 110, "%s", u); }
			continue;
		}
		/* 長數字（電話號碼） */
		if (isdigit((unsigned char)s[i]) || (s[i] == '+' && i + 1 < L && isdigit((unsigned char)s[i + 1]))) {
			size_t j = i + (s[i] == '+'); while (j < L && isdigit((unsigned char)s[j])) j++;
			size_t dl = j - i;
			if (dl >= 7 && !(j < L && (s[j] == '.' || s[j] == ':'))) { char t[64]; snprintf(t, sizeof t, "%.*s", (int)(dl < 63 ? dl : 63), s + i); mask_digits(t, strlen(t)); on += (size_t)snprintf(o + on, 70, "%s", t); i = j; continue; }
		}
		/* 主機名稱（至少一個點、含字母、最後一段是字母） */
		if (isalpha((unsigned char)s[i]) && (i == 0 || !(isalnum((unsigned char)s[i - 1]) || s[i - 1] == '.' || s[i - 1] == '-'))) {
			size_t j = i; int dots = 0, alpha = 0; while (j < L && (isalnum((unsigned char)s[j]) || s[j] == '.' || s[j] == '-')) { if (s[j] == '.') dots++; if (isalpha((unsigned char)s[j])) alpha++; j++; }
			while (j > i && s[j - 1] == '.') { j--; dots--; }
			size_t lastdot = j; while (lastdot > i && s[lastdot - 1] != '.') lastdot--;
			if (dots >= 1 && alpha > 2 && j - lastdot >= 2 && isalpha((unsigned char)s[lastdot]) && j - i < 100) {
				size_t fd = i; while (fd < j && s[fd] != '.') fd++;
				memcpy(o + on, "***", 3); on += 3; memcpy(o + on, s + fd, j - fd); on += j - fd; i = j; continue;
			}
			memcpy(o + on, s + i, j > i ? j - i : 1); on += j > i ? j - i : 1; i = j > i ? j : i + 1; continue;
		}
		o[on++] = s[i++];
	}
	o[on] = 0;
	snprintf(s, n, "%s", o);
	free(o);
}
