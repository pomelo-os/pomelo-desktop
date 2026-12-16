/* SPDX-License-Identifier: GPL-3.0-or-later */
/* status.c — 各計畫的狀態（最近成功時間、下次排程、快照數、成功率）、--status --json、設定值、通知檢查 */
#include "bk.h"
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

static char *settings_path(char *out, size_t n) { char d[BK_PATH]; snprintf(out, n, "%s/settings.conf", bk_cfgdir(d, sizeof d)); return out; }
int bk_setting_get(const char *key, int def)
{
	char f[BK_PATH + 32];
	char *t = bk_read_file(settings_path(f, sizeof f), 8192, NULL);
	if (!t) return def;
	size_t kl = strlen(key);
	char *sv = NULL;
	int v = def;
	for (char *l = strtok_r(t, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) if (!strncmp(l, key, kl) && l[kl] == '=') v = atoi(l + kl + 1);
	free(t);
	return v;
}
int bk_setting_set(const char *key, int v)
{
	char f[BK_PATH + 32], d[BK_PATH];
	settings_path(f, sizeof f);
	bk_mkdir_p(bk_cfgdir(d, sizeof d), 0700);
	char *t = bk_read_file(f, 8192, NULL);
	Sb s; sb_init(&s);
	size_t kl = strlen(key);
	int done = 0;
	if (t) {
		char *sv = NULL;
		for (char *l = strtok_r(t, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
			if (!strncmp(l, key, kl) && l[kl] == '=') { sb_printf(&s, "%s=%d\n", key, v); done = 1; }
			else if (strchr(l, '=')) sb_printf(&s, "%s\n", l);
		}
	}
	if (!done) sb_printf(&s, "%s=%d\n", key, v);
	int r = bk_write_atomic(f, s.p, s.n, 0600);
	sb_free(&s); free(t);
	return r;
}

int bk_status_all(BkPlanStatus *out, int max, int light)
{
	char (*ids)[40] = malloc(64 * 40);
	int n = ids ? bk_plan_list(ids, 64) : 0, k = 0;
	time_t now = bk_now();
	BkResult *lg = malloc(sizeof(BkResult) * 120);
	char (*kinds)[12] = malloc(120 * 12);
	time_t *ts = malloc(sizeof(time_t) * 120);
	for (int i = 0; i < n && k < max; i++) {
		BkPlanStatus *s = &out[k];
		memset(s, 0, sizeof *s);
		char err[200];
		if (bk_plan_load(ids[i], &s->plan, err, sizeof err)) { s->loaded = 0; bk_cpy(s->plan.id, sizeof s->plan.id, ids[i]); bk_cpy(s->plan.name, sizeof s->plan.name, ids[i]); bk_cpy(s->last_msg, sizeof s->last_msg, err); k++; continue; }
		s->loaded = 1;
		int nl = bk_log_read(ids[i], lg, kinds, ts, 120);
		s->last_status = -1;
		for (int j = 0; j < nl; j++) {
			if (strcmp(kinds[j], "run")) continue;
			if (!s->last_try) { s->last_try = ts[j]; s->last_status = lg[j].status; bk_cpy(s->last_msg, sizeof s->last_msg, lg[j].msg); }
			if (!s->last_ok && (lg[j].status == BK_EXIT_OK || lg[j].status == BK_EXIT_WARN)) { s->last_ok = lg[j].end ? lg[j].end : ts[j]; s->bytes = lg[j].bytes; }
			if (ts[j] > now - 30 * 86400L) { if (lg[j].status == BK_EXIT_OK || lg[j].status == BK_EXIT_WARN) s->ok30++; else if (lg[j].status == BK_EXIT_FAIL) s->fail30++; }
		}
		s->next = bk_next_run(&s->plan, now);
		snprintf(s->sched, sizeof s->sched, "%s", bk_freq_name(s->plan.freq));
		char st[24], cur[300]; long f, t2, pid, eta; unsigned long long b; double sp;
		s->running = bk_progress_read(ids[i], st, sizeof st, &f, &t2, &b, &sp, &eta, cur, sizeof cur, &pid) == 0;
		if (!light) {
			char why[200];
			s->dest_ok = bk_dest_available(&s->plan, why, sizeof why);
			if (s->dest_ok) {
				BkSnap *sn; s->nsnap = bk_snap_list(&s->plan, &sn);
				int cnt = 0; for (int q = 0; q < s->nsnap; q++) if (sn[q].ok) { cnt++; if (q == 0 || !s->bytes) s->bytes = s->bytes ? s->bytes : sn[q].bytes; }
				s->nsnap = cnt;
				free(sn);
				BkDest d; bk_dest_probe(s->plan.dest, &s->plan, &d);
				s->avail_known = 1; s->avail = d.avail;
			}
		}
		k++;
	}
	free(ids); free(lg); free(kinds); free(ts);
	return k;
}
static const char *lvname(int l) { return l == BK_LV_OK ? "ok" : l == BK_LV_WARN ? "warn" : l == BK_LV_BAD ? "bad" : "unknown"; }
void bk_status_json(Sb *s, const BkPlanStatus *ps, int n, const BkDet *det, int nd, const BkJudge *j)
{
	sb_printf(s, "{\"version\":1,\"now\":%ld,\"level\":\"%s\",\"last\":%ld,\"days\":%d,\"title\":", (long)bk_now(), lvname(j->level), (long)j->last, j->last ? j->days : -1);
	sb_json_str(s, j->title); sb_add(s, ",\"detail\":"); sb_json_str(s, j->detail); sb_add(s, ",\"advice\":"); sb_json_str(s, j->advice);
	sb_add(s, ",\"where\":"); sb_json_str(s, j->where);
	sb_add(s, ",\"plans\":[");
	for (int i = 0; i < n; i++) {
		const BkPlanStatus *p = &ps[i];
		if (i) sb_add(s, ",");
		sb_add(s, "{\"id\":"); sb_json_str(s, p->plan.id);
		sb_add(s, ",\"name\":"); sb_json_str(s, p->plan.name);
		sb_printf(s, ",\"loaded\":%d,\"paused\":%d,\"freq\":\"%s\",\"next\":%ld,\"last_ok\":%ld,\"last_try\":%ld,\"last_status\":%d,\"snapshots\":%d,\"bytes\":%llu,\"running\":%d,\"dest_ok\":%d,\"ok30\":%d,\"fail30\":%d", p->loaded, p->plan.paused, bk_freq_id(p->plan.freq), (long)p->next, (long)p->last_ok, (long)p->last_try, p->last_status, p->nsnap, p->bytes, p->running, p->dest_ok, p->ok30, p->fail30);
		if (p->avail_known) sb_printf(s, ",\"avail\":%llu", p->avail);
		sb_add(s, ",\"dest\":"); sb_json_str(s, p->plan.dest);
		sb_add(s, ",\"message\":"); sb_json_str(s, p->last_msg);
		sb_add(s, "}");
	}
	sb_add(s, "],\"detected\":[");
	for (int i = 0; i < nd; i++) {
		const BkDet *d = &det[i];
		if (i) sb_add(s, ",");
		sb_add(s, "{\"id\":"); sb_json_str(s, d->id); sb_add(s, ",\"name\":"); sb_json_str(s, d->name);
		sb_add(s, ",\"where\":"); sb_json_str(s, d->where);
		sb_printf(s, ",\"kind\":%d,\"last\":%ld,\"ok\":%d,\"bytes\":%llu,\"same_disk\":%d,\"counts\":%d,\"note\":", d->kind, (long)d->last, d->ok, d->bytes, d->same_disk, d->counts);
		sb_json_str(s, d->note); sb_add(s, "}");
	}
	sb_add(s, "]}\n");
}
int bk_notify_check(void)
{
	BkPlanStatus *ps = calloc(32, sizeof *ps);
	int n = ps ? bk_status_all(ps, 32, 0) : 0, sent = 0;
	time_t now = bk_now();
	int wd = bk_setting_get("warn_days", 7);
	for (int i = 0; i < n; i++) {
		const BkPlanStatus *s = &ps[i];
		if (!s->loaded || s->plan.paused || s->plan.freq == BK_FREQ_MANUAL) continue;
		time_t ref = s->last_ok ? s->last_ok : (time_t)s->plan.created;
		long days = (long)((now - ref) / 86400);
		char key[80], title[200], body[400];
		if (!s->dest_ok && days >= 3 && (s->plan.kind == BK_KIND_USB || s->plan.kind == BK_KIND_NET)) {
			snprintf(key, sizeof key, "unavail-%s", s->plan.id);
			snprintf(title, sizeof title, _("備份用的硬碟已經 %ld 天沒有接上"), days);
			snprintf(body, sizeof body, _("「%s」要接上備份位置才會備份。"), s->plan.name);
			sent += bk_notify(key, title, body, "backup");
		} else if (days >= wd) {
			snprintf(key, sizeof key, "stale-%s", s->plan.id);
			snprintf(title, sizeof title, _("已經 %ld 天沒有備份了"), days);
			snprintf(body, sizeof body, _("「%s」超過 %d 天沒有成功備份。"), s->plan.name, wd);
			sent += bk_notify(key, title, body, "backup");
		}
	}
	free(ps);
	return sent;
}
