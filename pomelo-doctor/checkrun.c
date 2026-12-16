/* SPDX-License-Identifier: GPL-3.0-or-later */
/* checkrun.c — 完整體檢（跑 libpomelo 的八類檢查）並存進歷史：命令列 --check 與視窗的「立即體檢」共用 */
#include "doctor.h"
#include <pomelo.h>
#include <pomelo-check.h>
#include "backup.h"

/* 八類（或其中幾類）的報告整理成摘要與項目並記進歷史：reps 是 PM_CHK_NCAT 個，只有 have[cat] 為 1 的算。回傳 0 */
int dr_check_finish(const void *repsv, const int *have, int source, DrCheck *out, DrItem **items, int *nitems, int save)
{
	const PmReport *reps = repsv;
	DrCheck c;
	memset(&c, 0, sizeof c);
	c.ts = time(NULL);
	c.source = source;
	DrItem *v = NULL;
	int n = 0, cap = 0;
	DrIssue all[160];
	int na = 0;
	for (int cat = 0; cat < PM_CHK_NCAT; cat++) {
		if (!have[cat]) continue;
		const PmReport *r = &reps[cat];
		for (int i = 0; i < r->n; i++) {
			const PmCheck *k = &r->c[i];
			if (k->level == PM_CHK_SKIP) continue;
			c.n[k->level]++;
			if (k->level == PM_CHK_OK) continue;
			if (n == cap) { cap = cap ? cap * 2 : 32; v = realloc(v, cap * sizeof *v); }
			DrItem *it = &v[n++];
			memset(it, 0, sizeof *it);
			snprintf(it->id, sizeof it->id, "%s", k->id);
			it->level = k->level;
			snprintf(it->title, sizeof it->title, "%s", k->title);
			snprintf(it->detail, sizeof it->detail, "%s", k->detail);
			snprintf(it->advice, sizeof it->advice, "%s", k->advice);
			snprintf(it->fix, sizeof it->fix, "%s", k->fix);
			snprintf(it->fix_arg, sizeof it->fix_arg, "%s", k->fix_arg);
			snprintf(it->fix_label, sizeof it->fix_label, "%s", k->fix_label);
			if (na < 160) {
				snprintf(all[na].id, sizeof all[na].id, "%s", k->id);
				all[na].level = k->level;
				snprintf(all[na].title, sizeof all[na].title, "%s", k->title);
				na++;
			}
		}
	}
	c.score = dr_score_from(c.n);
	for (int lv = 3; lv >= 1 && c.nissue < DR_MAXISS; lv--)
		for (int i = 0; i < na && c.nissue < DR_MAXISS; i++) if (all[i].level == lv) c.issue[c.nissue++] = all[i];
	const char *dir = dr_dir();
	if (dir && save) {
		dr_store_add_check(dir, &c);
		dr_store_save_items(dir, v, n, c.ts);
	}
	if (out) *out = c;
	if (items) *items = v; else free(v);
	if (nitems) *nitems = n;
	return 0;
}

int dr_check_all(int source, int flags, volatile int *progress, DrCheck *out, DrItem **items, int *nitems)
{
	PmReport reps[PM_CHK_NCAT];
	int have[PM_CHK_NCAT];
	for (int cat = 0; cat < PM_CHK_NCAT; cat++) {
		if (progress) *progress = cat;
		dr_check_run(cat, &reps[cat], flags);
		have[cat] = 1;
	}
	if (progress) *progress = PM_CHK_NCAT;
	dr_check_finish(reps, have, source, out, items, nitems, 1);
	for (int cat = 0; cat < PM_CHK_NCAT; cat++) pm_report_free(&reps[cat]);
	return 0;
}
