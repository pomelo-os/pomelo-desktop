/* SPDX-License-Identifier: GPL-3.0-or-later */
/* plan.c — 備份計畫的設定檔（~/.config/pomelo/backup/plans/<代號>.conf）：版本化的 key=value，原子寫入，逐項驗證 */
#include "bk.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <unistd.h>

static const char *const freq_ids[BK_FREQ_N] = { "manual", "hourly", "daily", "weekly", "monthly", "mount" };
const char *bk_freq_id(int f) { return f >= 0 && f < BK_FREQ_N ? freq_ids[f] : "manual"; }
const char *bk_freq_name(int f)
{
	switch (f) {
	case BK_FREQ_HOURLY: return _("每小時");
	case BK_FREQ_DAILY: return _("每天");
	case BK_FREQ_WEEKLY: return _("每週");
	case BK_FREQ_MONTHLY: return _("每月");
	case BK_FREQ_MOUNT: return _("外接硬碟插上時");
	}
	return _("手動");
}
static const char *const kind_ids[] = { "local", "usb", "net", "ssh" };
const char *bk_dest_kind_id(int k) { return k >= 0 && k < 4 ? kind_ids[k] : "local"; }

void bk_plan_defaults(BkPlan *p)
{
	memset(p, 0, sizeof *p);
	p->version = 1;
	p->mode = BK_MODE_SNAP;
	p->freq = BK_FREQ_DAILY; p->hour = 2; p->minute = 0; p->weekday = 7; p->monthday = 1;
	p->keep_h = 0; p->keep_d = 7; p->keep_w = 4; p->keep_m = 6;
	p->lowprio = 1; p->verify = 1; p->notify = BK_NOTE_FAIL;
	p->created = (long)bk_now();
	bk_default_excludes(p->excl, BK_MAXEXC, &p->nexcl);
}

int bk_plan_validate(const BkPlan *p, char *err, size_t en)
{
	char e2[160];
	#define FAIL(...) do { if (err) snprintf(err, en, __VA_ARGS__); return -1; } while (0)
	if (!bk_valid_id(p->id)) FAIL("%s", _("計畫代號只能用小寫英文、數字與連字號（最長 32 字）"));
	if (!bk_valid_name(p->name)) FAIL("%s", _("計畫名稱不能是空的，也不能含換行"));
	if (p->nsrc < 1) FAIL("%s", _("請至少選一個要備份的資料夾"));
	if (p->nsrc > BK_MAXSRC) FAIL("%s", _("要備份的資料夾太多"));
	for (int i = 0; i < p->nsrc; i++) if (!bk_valid_path(p->src[i], e2, sizeof e2)) FAIL("%s：%s", p->src[i], e2);
	for (int i = 0; i < p->nexcl; i++) if (!bk_valid_exclude(p->excl[i])) FAIL(_("排除規則不合法：%s"), p->excl[i]);
	if (p->maxsize_mb < 0 || p->maxsize_mb > 10000000) FAIL("%s", _("檔案大小上限不合理"));
	if (p->kind == BK_KIND_SSH) {
		if (!bk_valid_ssh_dest(p->dest)) FAIL("%s", _("網路位置要寫成 使用者@主機:/路徑"));
	} else {
		if (!bk_valid_path(p->dest, e2, sizeof e2)) FAIL(_("備份位置：%s"), e2);
		if (p->kind == BK_KIND_USB || p->kind == BK_KIND_NET) {
			if (!bk_valid_path(p->dest_mount, e2, sizeof e2)) FAIL(_("掛載點：%s"), e2);
			if (!bk_path_within(p->dest, p->dest_mount)) FAIL("%s", _("備份位置必須在掛載點之內"));
		}
	}
	if (p->kind < 0 || p->kind > BK_KIND_SSH) FAIL("%s", _("不認得的備份位置種類"));
	if (p->mode != BK_MODE_SNAP && p->mode != BK_MODE_ARCHIVE) FAIL("%s", _("不認得的備份格式"));
	if (p->encrypt && p->mode != BK_MODE_ARCHIVE) FAIL("%s", _("加密只能用在封存模式"));
	if (p->freq < 0 || p->freq >= BK_FREQ_N) FAIL("%s", _("不認得的備份頻率"));
	if (p->hour < 0 || p->hour > 23 || p->minute < 0 || p->minute > 59) FAIL("%s", _("時間不合理"));
	if (p->weekday < 1 || p->weekday > 7 || p->monthday < 1 || p->monthday > 28) FAIL("%s", _("星期或日期不合理（每月只能選 1～28 日）"));
	if (p->keep_h < 0 || p->keep_h > 999 || p->keep_d < 0 || p->keep_d > 999 || p->keep_w < 0 || p->keep_w > 999 || p->keep_m < 0 || p->keep_m > 999) FAIL("%s", _("保留數量不合理"));
	if (p->bwlimit_kb < 0 || p->bwlimit_kb > 100000000) FAIL("%s", _("頻寬限制不合理"));
	if (p->encrypt && p->freq != BK_FREQ_MANUAL) FAIL("%s", _("加密的備份需要你輸入密碼，所以只能手動執行（密碼不會存在電腦上）"));
	return 0;
	#undef FAIL
}

/* 把值裡的換行與反斜線擋掉（驗證已拒絕換行；這裡只是保險） */
static void put(Sb *s, const char *k, const char *v)
{
	sb_add(s, k); sb_add(s, "=");
	for (; *v; v++) if (*v != '\n' && *v != '\r') sb_addn(s, v, 1);
	sb_add(s, "\n");
}
static void puti(Sb *s, const char *k, long v) { sb_printf(s, "%s=%ld\n", k, v); }

static char *plans_dir(char *out, size_t n) { char c[BK_PATH]; snprintf(out, n, "%s/plans", bk_cfgdir(c, sizeof c)); return out; }

int bk_plan_save(const BkPlan *p, char *err, size_t en)
{
	if (bk_plan_validate(p, err, en)) return -1;
	char d[BK_PATH], f[BK_PATH + 64];
	plans_dir(d, sizeof d);
	if (bk_mkdir_p(d, 0700)) { if (err) snprintf(err, en, "%s", _("無法建立設定資料夾")); return -1; }
	Sb s; sb_init(&s);
	sb_add(&s, "# Pomelo 備份計畫（由 pomelo-backup 管理；可以用文字編輯器看，但建議用程式修改）\n");
	puti(&s, "version", 1);
	put(&s, "id", p->id); put(&s, "name", p->name);
	puti(&s, "paused", p->paused);
	for (int i = 0; i < p->nsrc; i++) put(&s, "src", p->src[i]);
	for (int i = 0; i < p->nexcl; i++) put(&s, "exclude", p->excl[i]);
	puti(&s, "maxsize_mb", p->maxsize_mb);
	put(&s, "tpl", p->tpl);
	put(&s, "dest_kind", bk_dest_kind_id(p->kind));
	put(&s, "dest", p->dest); put(&s, "dest_mount", p->dest_mount); put(&s, "dest_uuid", p->dest_uuid); put(&s, "dest_label", p->dest_label);
	put(&s, "mode", p->mode == BK_MODE_ARCHIVE ? "archive" : "snapshot");
	put(&s, "compress", p->compress ? "gzip" : "zstd");
	puti(&s, "encrypt", p->encrypt);
	put(&s, "freq", bk_freq_id(p->freq));
	puti(&s, "hour", p->hour); puti(&s, "minute", p->minute); puti(&s, "weekday", p->weekday); puti(&s, "monthday", p->monthday);
	puti(&s, "keep_hourly", p->keep_h); puti(&s, "keep_daily", p->keep_d); puti(&s, "keep_weekly", p->keep_w); puti(&s, "keep_monthly", p->keep_m);
	puti(&s, "autoprune_space", p->autoprune);
	puti(&s, "only_ac", p->onlyac); puti(&s, "low_priority", p->lowprio); puti(&s, "bwlimit_kb", p->bwlimit_kb);
	puti(&s, "verify", p->verify);
	put(&s, "notify", p->notify == BK_NOTE_ALWAYS ? "always" : p->notify == BK_NOTE_NEVER ? "never" : "fail");
	puti(&s, "created", p->created);
	snprintf(f, sizeof f, "%s/%s.conf", d, p->id);
	int r = bk_write_atomic(f, s.p, s.n, 0600);
	sb_free(&s);
	if (r && err) snprintf(err, en, "%s", _("無法寫入設定檔"));
	return r;
}

static int idx(const char *const *names, int n, const char *v, int def)
{
	for (int i = 0; i < n; i++) if (!strcmp(names[i], v)) return i;
	return def;
}
int bk_plan_load(const char *id, BkPlan *p, char *err, size_t en)
{
	if (!bk_valid_id(id)) { if (err) snprintf(err, en, "%s", _("計畫代號不合法")); return -1; }
	char d[BK_PATH], f[BK_PATH + 64];
	plans_dir(d, sizeof d);
	snprintf(f, sizeof f, "%s/%s.conf", d, id);
	char *t = bk_read_file(f, 1 << 20, NULL);
	if (!t) { if (err) snprintf(err, en, "%s", _("找不到這個備份計畫")); return -1; }
	bk_plan_defaults(p);
	p->nexcl = 0; p->nsrc = 0; p->kind = BK_KIND_LOCAL; p->freq = BK_FREQ_MANUAL;
	p->id[0] = 0;
	char *save = NULL;
	for (char *l = strtok_r(t, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		if (l[0] == '#' || !strchr(l, '=')) continue;
		char *v = strchr(l, '='); *v++ = 0;
		const char *k = l;
		long n = atol(v);
		if (!strcmp(k, "version")) { p->version = (int)n; if (n > 1) { free(t); if (err) snprintf(err, en, "%s", _("這個設定檔是比較新的版本，請更新 Pomelo")); return -1; } }
		else if (!strcmp(k, "id")) bk_cpy(p->id, sizeof p->id, v);
		else if (!strcmp(k, "name")) bk_cpy(p->name, sizeof p->name, v);
		else if (!strcmp(k, "paused")) p->paused = n != 0;
		else if (!strcmp(k, "src")) { if (p->nsrc < BK_MAXSRC) bk_cpy(p->src[p->nsrc++], BK_PATH, v); }
		else if (!strcmp(k, "exclude")) { if (p->nexcl < BK_MAXEXC) bk_cpy(p->excl[p->nexcl++], BK_EXCLEN, v); }
		else if (!strcmp(k, "maxsize_mb")) p->maxsize_mb = n;
		else if (!strcmp(k, "tpl")) bk_cpy(p->tpl, sizeof p->tpl, v);
		else if (!strcmp(k, "dest_kind")) p->kind = idx(kind_ids, 4, v, 0);
		else if (!strcmp(k, "dest")) bk_cpy(p->dest, sizeof p->dest, v);
		else if (!strcmp(k, "dest_mount")) bk_cpy(p->dest_mount, sizeof p->dest_mount, v);
		else if (!strcmp(k, "dest_uuid")) bk_cpy(p->dest_uuid, sizeof p->dest_uuid, v);
		else if (!strcmp(k, "dest_label")) bk_cpy(p->dest_label, sizeof p->dest_label, v);
		else if (!strcmp(k, "mode")) p->mode = !strcmp(v, "archive") ? BK_MODE_ARCHIVE : BK_MODE_SNAP;
		else if (!strcmp(k, "compress")) p->compress = !strcmp(v, "gzip");
		else if (!strcmp(k, "encrypt")) p->encrypt = n != 0;
		else if (!strcmp(k, "freq")) p->freq = idx(freq_ids, BK_FREQ_N, v, 0);
		else if (!strcmp(k, "hour")) p->hour = (int)n;
		else if (!strcmp(k, "minute")) p->minute = (int)n;
		else if (!strcmp(k, "weekday")) p->weekday = (int)n;
		else if (!strcmp(k, "monthday")) p->monthday = (int)n;
		else if (!strcmp(k, "keep_hourly")) p->keep_h = (int)n;
		else if (!strcmp(k, "keep_daily")) p->keep_d = (int)n;
		else if (!strcmp(k, "keep_weekly")) p->keep_w = (int)n;
		else if (!strcmp(k, "keep_monthly")) p->keep_m = (int)n;
		else if (!strcmp(k, "autoprune_space")) p->autoprune = n != 0;
		else if (!strcmp(k, "only_ac")) p->onlyac = n != 0;
		else if (!strcmp(k, "low_priority")) p->lowprio = n != 0;
		else if (!strcmp(k, "bwlimit_kb")) p->bwlimit_kb = (int)n;
		else if (!strcmp(k, "verify")) p->verify = n != 0;
		else if (!strcmp(k, "notify")) p->notify = !strcmp(v, "always") ? BK_NOTE_ALWAYS : !strcmp(v, "never") ? BK_NOTE_NEVER : BK_NOTE_FAIL;
		else if (!strcmp(k, "created")) p->created = n;
		/* 不認得的鍵：略過（新版加的欄位不會讓舊版壞掉） */
	}
	free(t);
	if (strcmp(p->id, id)) { if (err) snprintf(err, en, "%s", _("設定檔損壞：代號與檔名不符")); return -1; }
	if (bk_plan_validate(p, err, en)) { char b[300]; snprintf(b, sizeof b, _("設定檔損壞或內容不合法：%s"), err ? err : ""); if (err) bk_cpy(err, en, b); return -1; }
	return 0;
}
int bk_plan_delete_config(const char *id)
{
	if (!bk_valid_id(id)) return -1;
	char d[BK_PATH], f[BK_PATH + 64];
	plans_dir(d, sizeof d);
	snprintf(f, sizeof f, "%s/%s.conf", d, id);
	return unlink(f);
}
static int cmpid(const void *a, const void *b) { return strcmp(a, b); }
int bk_plan_list(char ids[][40], int max)
{
	char d[BK_PATH];
	plans_dir(d, sizeof d);
	DIR *D = opendir(d);
	if (!D) return 0;
	int n = 0;
	struct dirent *e;
	while ((e = readdir(D)) && n < max) {
		size_t l = strlen(e->d_name);
		if (l < 6 || strcmp(e->d_name + l - 5, ".conf")) continue;
		char id[64]; snprintf(id, sizeof id, "%.*s", (int)(l - 5), e->d_name);
		if (!bk_valid_id(id)) continue;
		bk_cpy(ids[n++], 40, id);
	}
	closedir(D);
	qsort(ids, (size_t)n, 40, cmpid);
	return n;
}
void bk_plan_next_id(const char *name, char *id, size_t n)
{
	char base[40]; int k = 0;
	for (const char *p = name; *p && k < 24; p++) {
		unsigned char c = (unsigned char)*p;
		if (isalnum(c) && c < 128) base[k++] = (char)tolower(c);
		else if (k && base[k - 1] != '-' && (c == ' ' || c == '-' || c == '_')) base[k++] = '-';
	}
	while (k && base[k - 1] == '-') k--;
	base[k] = 0;
	if (!k) bk_cpy(base, sizeof base, "backup");
	for (int i = 0; i < 1000; i++) {
		char cand[48], f[BK_PATH + 64], d[BK_PATH];
		if (i) snprintf(cand, sizeof cand, "%s-%d", base, i + 1); else bk_cpy(cand, sizeof cand, base);
		plans_dir(d, sizeof d);
		snprintf(f, sizeof f, "%s/%s.conf", d, cand);
		if (access(f, F_OK) && bk_valid_id(cand)) { bk_cpy(id, n, cand); return; }
	}
	snprintf(id, n, "backup-%ld", (long)bk_now() % 100000);
}
