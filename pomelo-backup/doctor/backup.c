/* SPDX-License-Identifier: GPL-3.0-or-later */
/* backup.c — 主機醫生的「備份」檢查：呼叫 pomelo-backup --status --json（唯讀；偵測既有備份工具、判斷最近一次備份），
 * 併入體檢的「開機與系統穩定」類（不改 libpomelo），並把「最後一次備份距今天數」記進歷史（backup-hist.tsv）。
 * 沒有安裝 pomelo-backup 時顯示「無法判斷」，不假裝有備份。 */
#include "doctor.h"
#include <pomelo.h>
#include <pomelo-check.h>
#include "backup.h"

static char *jstr(const char *j, const char *key, char *out, size_t n)
{
	char pat[40];
	snprintf(pat, sizeof pat, "\"%s\":", key);
	const char *p = strstr(j, pat);
	out[0] = 0;
	if (!p) return out;
	p += strlen(pat);
	size_t k = 0;
	if (*p == '"') {
		for (p++; *p && *p != '"' && k + 1 < n; p++) {
			if (*p == '\\' && p[1]) { p++; out[k++] = *p == 'n' ? '\n' : *p; }
			else out[k++] = *p;
		}
	} else while (*p && *p != ',' && *p != '}' && k + 1 < n) out[k++] = *p++;
	out[k] = 0;
	return out;
}
static DrBackup cache;
static time_t cache_t;
int dr_backup_get(DrBackup *b, int refresh)
{
	time_t now = time(NULL);
	if (!refresh && cache_t && now - cache_t < 60) { *b = cache; return cache.have ? 0 : -1; }
	memset(&cache, 0, sizeof cache);
	cache_t = now;
	if (!pm_have("pomelo-backup")) { *b = cache; return -1; }
	char *o = pm_run("pomelo-backup --status --json 2>/dev/null");
	if (o && strstr(o, "\"version\":1")) {
		char v[64];
		jstr(o, "level", v, sizeof v);
		cache.level = !strcmp(v, "ok") ? 0 : !strcmp(v, "warn") ? 1 : !strcmp(v, "bad") ? 2 : 3;
		jstr(o, "last", v, sizeof v); cache.last = (time_t)atol(v);
		jstr(o, "days", v, sizeof v); cache.days = atoi(v);
		jstr(o, "title", cache.title, sizeof cache.title);
		jstr(o, "detail", cache.detail, sizeof cache.detail);
		jstr(o, "advice", cache.advice, sizeof cache.advice);
		cache.nplans = 0;
		for (const char *p = o; (p = strstr(p, "\"loaded\":")) ; p++) cache.nplans++;
		cache.have = 1;
	}
	free(o);
	*b = cache;
	return cache.have ? 0 : -1;
}
/* 體檢項目 */
void dr_backup_check(PmCheck *c)
{
	DrBackup b;
	memset(c, 0, sizeof *c);
	snprintf(c->id, sizeof c->id, "stability.backup");
	if (dr_backup_get(&b, 1)) {
		c->level = PM_CHK_INFO;
		snprintf(c->title, sizeof c->title, "%s", _("無法判斷有沒有備份"));
		snprintf(c->detail, sizeof c->detail, "%s", pm_have("pomelo-backup") ? _("備份檢查沒有回應。") : _("沒有安裝「備份」程式，主機醫生沒辦法檢查備份。"));
		snprintf(c->advice, sizeof c->advice, "%s", _("硬碟故障、誤刪、勒索軟體、被入侵時，備份是唯一能救回資料的方法。安裝 Pomelo 備份就能自動備份，並由主機醫生追蹤。"));
		return;
	}
	c->level = b.level == 0 ? PM_CHK_OK : b.level == 1 ? PM_CHK_WARN : b.level == 2 ? PM_CHK_BAD : PM_CHK_INFO;
	snprintf(c->title, sizeof c->title, "%s", b.title);
	snprintf(c->detail, sizeof c->detail, "%s", b.detail);
	snprintf(c->advice, sizeof c->advice, "%s", b.advice);
	if (c->level != PM_CHK_OK) {
		snprintf(c->fix, sizeof c->fix, "open");
		snprintf(c->fix_arg, sizeof c->fix_arg, "pomelo-backup --setup");
		snprintf(c->fix_label, sizeof c->fix_label, "%s", _("設定備份"));
	}
}
/* 歷史：最後一次備份距今天數與是否正常（6 小時最多記一筆） */
void dr_backup_hist_add(const DrBackup *b)
{
	const char *dir = dr_dir();
	if (!dir || !b->have) return;
	char f[600], line[96];
	snprintf(f, sizeof f, "%s/backup-hist.tsv", dir);
	time_t now = time(NULL);
	FILE *r = fopen(f, "r");
	long lastts = 0;
	if (r) { char l[96]; while (fgets(l, sizeof l, r)) lastts = atol(l); fclose(r); }
	if (lastts && now - lastts < 6 * 3600) return;
	snprintf(line, sizeof line, "%ld\t%d\t%d\n", (long)now, b->last ? b->days : -1, b->level == 0);
	FILE *a = fopen(f, "a");
	if (a) { fputs(line, a); fclose(a); }
}
/* 取代 pm_check_run：八類照跑，「開機與系統穩定」多一項備份 */
void dr_check_run(int cat, PmReport *r, int flags)
{
	pm_check_run(cat, r, flags);
	if (cat != PM_CHK_STABILITY) return;
	PmCheck c;
	dr_backup_check(&c);
	if (r->n == r->cap) { r->cap = r->cap ? r->cap * 2 : 16; r->c = realloc(r->c, (size_t)r->cap * sizeof *r->c); }
	r->c[r->n++] = c;
	DrBackup b;
	if (!dr_backup_get(&b, 0)) dr_backup_hist_add(&b);
}
