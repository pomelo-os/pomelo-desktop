/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cve.c — 保守的「服務版本 → 已公開 CVE」比對
 *
 * 為什麼不用 libpomelo 的 sbom.c 資料庫：那是各發行版「套件名稱＋套件版本」的安全公告（debsecan、Ubuntu OVAL、Rocky OSV、Fedora updateinfo），
 * 沒有 CPE，也對不上網路服務 banner 裡的上游版本字串（例如「OpenSSH_9.6p1」），硬對會大量誤判。所以這裡用自己整理的小表（data/cve-banner.tsv，
 * 內建一份在 cve-builtin.h，使用者可在資料夾放補充檔），並用明確的 CPE 風格對照（哪個 banner 欄位、哪個前綴、對應哪個產品）。
 *
 * 原則：只比對「banner 裡有明確版本」的服務；版本範圍用「起（含）～修正（不含）」；有發行版標記（Ubuntu、Debian、el9…）時信心降低，
 * 因為發行版常把修補回移到舊版號。所有結果都只能叫「可能受影響（依 banner 版本推斷，未驗證）」。 */
#include "ns.h"
#include "cve.h"
#include <ctype.h>
#include <locale.h>

#include "cve-builtin.h"

typedef struct { char cve[20], prod[40], from[24], fixed[24]; double cvss; char note[200], en[200], zh[200]; } Row;
static Row *rows;
static int nrows, rows_cap, loaded;
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;

static void add_text(const char *txt)
{
	char *t = strdup(txt);
	if (!t) return;
	for (char *ln = strtok(t, "\n"); ln; ln = strtok(NULL, "\n")) {
		if (!*ln || *ln == '#') continue;
		char *f[8];
		int n = 0;
		char *p = ln;
		while (n < 8) { f[n++] = p; char *tab = strchr(p, '\t'); if (!tab) break; *tab = 0; p = tab + 1; }
		if (n < 5 || strncmp(f[0], "CVE-", 4)) continue;
		if (nrows == rows_cap) { rows_cap = rows_cap ? rows_cap * 2 : 64; Row *r = realloc(rows, (size_t)rows_cap * sizeof *rows); if (!r) break; rows = r; }
		Row *r = &rows[nrows++];
		memset(r, 0, sizeof *r);
		ns_cpy(r->cve, sizeof r->cve, f[0]); ns_cpy(r->prod, sizeof r->prod, f[1]);
		ns_cpy(r->from, sizeof r->from, f[2]); ns_cpy(r->fixed, sizeof r->fixed, f[3]);
		r->cvss = atof(f[4]);
		if (n > 5) ns_cpy(r->note, sizeof r->note, f[5]);
		if (n > 6) ns_cpy(r->en, sizeof r->en, f[6]);
		if (n > 7) ns_cpy(r->zh, sizeof r->zh, f[7]);
	}
	free(t);
}
static void load_once(void)
{
	pthread_mutex_lock(&lk);
	if (!loaded) {
		loaded = 1;
		add_text(CVE_BUILTIN_TSV);
		char p[600];
		snprintf(p, sizeof p, "%s/cve-banner.tsv", ns_data_dir());
		char *t = ns_read_file(p, NULL);
		if (t) { add_text(t); free(t); }
	}
	pthread_mutex_unlock(&lk);
}
int cve_row_count(void) { load_once(); return nrows; }
void cve_reset(void) { pthread_mutex_lock(&lk); free(rows); rows = NULL; nrows = rows_cap = 0; loaded = 0; pthread_mutex_unlock(&lk); }
int cve_load_text(const char *txt) { load_once(); pthread_mutex_lock(&lk); int b = nrows; add_text(txt); int r = nrows - b; pthread_mutex_unlock(&lk); return r; }

/* 版本比較：數字段按數值、字母段按字典序；較短者較小（9.8 < 9.8p1、1.0.1 < 1.0.1a）。回傳 <0、0、>0 */
int cve_vcmp(const char *a, const char *b)
{
	while (*a || *b) {
		while (*a == '.') a++;
		while (*b == '.') b++;
		if (!*a && !*b) return 0;
		if (!*a) return -1;
		if (!*b) return 1;
		int na = isdigit((unsigned char)*a), nb = isdigit((unsigned char)*b);
		if (na && nb) {
			unsigned long long x = 0, y = 0;
			while (isdigit((unsigned char)*a)) x = x * 10 + (unsigned)(*a++ - '0');
			while (isdigit((unsigned char)*b)) y = y * 10 + (unsigned)(*b++ - '0');
			if (x != y) return x < y ? -1 : 1;
		} else if (!na && !nb) {
			char sa[16] = "", sb[16] = "";
			int i = 0, j = 0;
			while (isalpha((unsigned char)*a) && i < 15) sa[i++] = (char)tolower((unsigned char)*a++);
			while (isalpha((unsigned char)*b) && j < 15) sb[j++] = (char)tolower((unsigned char)*b++);
			int c = strcmp(sa, sb);
			if (c) return c < 0 ? -1 : 1;
		} else return na ? -1 : 1;                 /* 數字段 < 字母段 */
	}
	return 0;
}

/* banner → 產品對照（明確的 CPE 風格對照；不做模糊比對） */
typedef struct { const char *prod, *evsrc, *evkey, *prefix; } Map;
static const Map maps[] = {
	{ "openbsd:openssh", "SSH", "banner", "OpenSSH_" },
	{ "matt_johnston:dropbear", "SSH", "banner", "dropbear_" },
	{ "apache:http_server", "HTTP", "server", "Apache/" },
	{ "apache:tomcat", "HTTP", "server", "Apache Tomcat/" },
	{ "nginx:nginx", "HTTP", "server", "nginx/" },
	{ "openssl:openssl", "HTTP", "server", "OpenSSL/" },
	{ "microsoft:iis", "HTTP", "server", "Microsoft-IIS/" },
	{ "php:php", "HTTP", "x-powered-by", "PHP/" },
	{ "php:php", "HTTP", "server", "PHP/" },
	{ "vsftpd:vsftpd", "FTP", "banner", "vsFTPd " },
	{ "proftpd:proftpd", "FTP", "banner", "ProFTPD " },
	{ "exim:exim", "SMTP", "banner", "Exim " },
};

static int distro_marker(const char *s)
{
	static const char *const m[] = { "Ubuntu", "ubuntu", "Debian", "debian", "+deb", "~deb", "deb1", "deb9", "CentOS", "Red Hat", "RedHat", "el7", "el8", "el9", "fc3", "fc4", "Fedora", "Rocky", "AlmaLinux", "SUSE", "suse", "Alpine", "Raspbian", "Amazon", NULL };
	for (int i = 0; m[i]; i++) if (strstr(s, m[i])) return 1;
	return 0;
}

static int extract(const char *text, const char *prefix, char *ver, size_t vn)
{
	const char *p = strcasestr(text, prefix);
	if (!p) return 0;
	p += strlen(prefix);
	size_t k = 0;
	while (*p && (isalnum((unsigned char)*p) || *p == '.') && k + 1 < vn) ver[k++] = *p++;
	ver[k] = 0;
	/* 尾端的點去掉；必須以數字開頭 */
	while (k && ver[k - 1] == '.') ver[--k] = 0;
	return k > 0 && isdigit((unsigned char)ver[0]);
}

int cve_match_dev(const NsDev *d, CveHit *out, int max)
{
	load_once();
	int n = 0;
	const char *zh = getenv("LANGUAGE");
	if (!zh || !*zh) zh = getenv("LC_ALL");
	if (!zh || !*zh) zh = getenv("LANG");
	int use_zh = !zh || !strncmp(zh, "zh", 2) || !*zh;
	for (size_t m = 0; m < sizeof maps / sizeof *maps && n < max; m++) {
		const char *txt = nd_ev_get(d, maps[m].evsrc, maps[m].evkey);
		if (!txt) continue;
		char ver[32];
		if (!extract(txt, maps[m].prefix, ver, sizeof ver)) continue;
		int backport = distro_marker(txt) || distro_marker(d->os);
		for (int i = 0; i < nrows && n < max; i++) {
			const Row *r = &rows[i];
			if (strcmp(r->prod, maps[m].prod)) continue;
			if (r->from[0] && cve_vcmp(ver, r->from) < 0) continue;
			if (r->fixed[0] && cve_vcmp(ver, r->fixed) >= 0) continue;
			CveHit *h = &out[n++];
			memset(h, 0, sizeof *h);
			ns_cpy(h->cve, sizeof h->cve, r->cve); ns_cpy(h->product, sizeof h->product, r->prod);
			ns_cpy(h->version, sizeof h->version, ver); ns_cpy(h->fixed, sizeof h->fixed, r->fixed);
			ns_cpy(h->source, sizeof h->source, maps[m].evsrc);
			h->cvss = r->cvss; h->backport = backport;
			ns_cpy(h->note, sizeof h->note, r->note);
			ns_cpy(h->summary, sizeof h->summary, use_zh && r->zh[0] ? r->zh : r->en[0] ? r->en : r->zh);
			/* 信心：有明確版本且在範圍內約 50；發行版標記 → 25（修補可能已回移）；有「需特定設定」備註再 -10 */
			h->conf = backport ? 25 : 50;
			if (r->note[0] && strstr(r->note, "only")) h->conf -= 10;
		}
	}
	return n;
}
