/* SPDX-License-Identifier: GPL-3.0-or-later */
/* oui.c — MAC 前綴 → 廠商
 *
 * 資料來源（依序）：
 *   1. 系統的 IEEE 登記表：Debian／Ubuntu 的 ieee-data（/usr/share/ieee-data/oui.csv）、舊版 hwdata 的 oui.txt、arp-scan 的 ieee-oui.txt
 *   2. 程式內附的精簡常見廠商表（oui-builtin.h，由 tools/gen-oui.py 從 ieee-data 的 IEEE MA-L 公開登記表篩出）。
 *      Fedora／Rocky 的 hwdata 不含 OUI，所以這兩個發行版靠這份。
 * 不從網路下載；更新靠發行版的 ieee-data 套件。
 */
#include "ns.h"
#include <ctype.h>
#include <pthread.h>
#include "oui-builtin.h"

static char sys_path[256];
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static struct { uint32_t pfx; uint32_t off; } *sys_tab;
static int sys_n, sys_state;     /* 0 未載入、1 已載入、2 沒有檔案 */
static char *sys_buf;
static char sys_used[256];

static const char *const paths[] = {
	"/usr/share/ieee-data/oui.csv", "/var/lib/ieee-data/oui.csv", "/usr/share/hwdata/oui.txt",
	"/usr/share/arp-scan/ieee-oui.txt", "/usr/share/misc/oui.txt", NULL };

void ns_oui_set_path(const char *p) { pthread_mutex_lock(&mu); ns_cpy(sys_path, sizeof sys_path, p ? p : ""); sys_state = 0; free(sys_tab); sys_tab = NULL; free(sys_buf); sys_buf = NULL; sys_n = 0; pthread_mutex_unlock(&mu); }
int ns_oui_builtin_count(void) { return (int)LEN_(oui_tab); }

static int cmp_tab(const void *a, const void *b)
{
	uint32_t x = ((const typeof(*sys_tab) *)a)->pfx, y = ((const typeof(*sys_tab) *)b)->pfx;
	return x < y ? -1 : x > y;
}

static void sys_load(void)
{
	if (sys_state) return;
	sys_state = 2;
	const char *cand[8];
	int nc = 0;
	if (sys_path[0]) cand[nc++] = sys_path;
	else for (int i = 0; paths[i]; i++) cand[nc++] = paths[i];
	for (int i = 0; i < nc; i++) {
		size_t len;
		char *t = ns_read_file(cand[i], &len);
		if (!t) continue;
		int csv = strstr(cand[i], ".csv") != NULL;
		int cap = 40000, n = 0;
		void *tab = malloc((size_t)cap * 8);
		typeof(*sys_tab) *tt = tab;
		for (char *p = t; p && *p;) {
			char *e = strchr(p, '\n');
			if (e) *e = 0;
			uint32_t pfx = 0;
			char *name = NULL;
			if (csv) {   /* MA-L,002272,American Micro-Fuel Device Corp.,地址 */
				if (!strncmp(p, "MA-L,", 5) && strlen(p) > 12 && isxdigit((unsigned char)p[5])) {
					pfx = (uint32_t)strtoul(p + 5, NULL, 16);
					name = p + 12;
				}
			} else {     /* "00-00-0C   (hex)\t\tCisco Systems, Inc" 或 "000000\tXerox" */
				char *h = strstr(p, "(hex)");
				if (h && strlen(p) > 8 && p[2] == '-') { char b[7] = { p[0], p[1], p[3], p[4], p[6], p[7], 0 }; pfx = (uint32_t)strtoul(b, NULL, 16); name = h + 5; while (*name == ' ' || *name == '\t') name++; }
				else if (isxdigit((unsigned char)p[0]) && strlen(p) > 7 && p[6] == '\t') { pfx = (uint32_t)strtoul(p, NULL, 16); name = p + 7; }
			}
			if (name && n < cap) {
				if (csv && name[0] == '"') { name++; char *q = strchr(name, '"'); if (q) *q = 0; }
				else if (csv) { char *c = strchr(name, ','); if (c) *c = 0; }
				tt[n].pfx = pfx; tt[n].off = (uint32_t)(name - t); n++;
			}
			p = e ? e + 1 : NULL;
		}
		if (n < 100) { free(tab); free(t); continue; }
		qsort(tab, (size_t)n, sizeof *tt, cmp_tab);
		sys_tab = tab; sys_n = n; sys_buf = t; sys_state = 1;
		ns_cpy(sys_used, sizeof sys_used, cand[i]);
		return;
	}
}

void ns_oui_release(void)
{
	pthread_mutex_lock(&mu);
	free(sys_tab); sys_tab = NULL; free(sys_buf); sys_buf = NULL; sys_n = 0; sys_state = 0;
	pthread_mutex_unlock(&mu);
}

const char *ns_oui_lookup(const char *mac, char *out, size_t n)
{
	uint8_t b[6];
	if (ns_mac_parse(mac, b)) return NULL;
	uint32_t pfx = (uint32_t)b[0] << 16 | (uint32_t)b[1] << 8 | b[2];
	const char *res = NULL;
	pthread_mutex_lock(&mu);
	sys_load();
	if (sys_state == 1) {
		int lo = 0, hi = sys_n - 1;
		while (lo <= hi) {
			int m = (lo + hi) / 2;
			if (sys_tab[m].pfx == pfx) { res = sys_buf + sys_tab[m].off; break; }
			if (sys_tab[m].pfx < pfx) lo = m + 1; else hi = m - 1;
		}
	}
	if (res) { ns_cpy(out, n, res); ns_trim(out); res = out; }
	else {
		int lo = 0, hi = (int)LEN_(oui_tab) - 1;
		while (lo <= hi) {
			int m = (lo + hi) / 2;
			if (oui_tab[m].pfx == pfx) { ns_cpy(out, n, oui_names[oui_tab[m].name]); res = out; break; }
			if (oui_tab[m].pfx < pfx) lo = m + 1; else hi = m - 1;
		}
	}
	pthread_mutex_unlock(&mu);
	return res;
}

int ns_oui_source(char *out, size_t n)
{
	pthread_mutex_lock(&mu);
	sys_load();
	if (sys_state == 1) snprintf(out, n, _("系統的 IEEE 登記表 %s（%d 筆），找不到時用內附的精簡表（%d 筆）"), sys_used, sys_n, (int)LEN_(oui_tab));
	else snprintf(out, n, _("系統沒有 IEEE 登記表（ieee-data），使用內附的精簡常見廠商表（%d 筆，來源：IEEE MA-L 公開登記表）"), (int)LEN_(oui_tab));
	int r = sys_state == 1;
	pthread_mutex_unlock(&mu);
	return r;
}
