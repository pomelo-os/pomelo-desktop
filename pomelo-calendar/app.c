/* SPDX-License-Identifier: GPL-3.0-or-later */
/* app.c — 行事曆清單與寫入（鎖＋重讀＋存檔） */
#define _GNU_SOURCE
#include <pomelo.h>
#include "app.h"
#include <dirent.h>

CalCal *g_cals;
int g_ncal;

void app_set_hidden_from_conf(void)
{
	const char *h = pm_conf_get("calendar.hidden", "");
	for (int i = 0; i < g_ncal; i++) {
		char key[130];
		snprintf(key, sizeof key, ",%s,", g_cals[i].id);
		char all[1024];
		snprintf(all, sizeof all, ",%s,", h);
		g_cals[i].visible = strstr(all, key) == NULL;
	}
}

void app_save_hidden_to_conf(void)
{
	char b[1024] = "";
	for (int i = 0; i < g_ncal; i++)
		if (!g_cals[i].visible) {
			if (b[0]) strncat(b, ",", sizeof b - strlen(b) - 1);
			strncat(b, g_cals[i].id, sizeof b - strlen(b) - 1);
		}
	pm_conf_set("calendar.hidden", b);
}

void app_load(void)
{
	cal_store_load(&g_cals, &g_ncal);
	if (!g_ncal) {
		CalCal *c = cal_new(&g_cals, &g_ncal, _("個人"), 0x3B82F6);
		snprintf(c->id, sizeof c->id, "personal");   /* 中文名稱做不出檔名：預設的行事曆固定叫 personal.ics */
		snprintf(c->file, sizeof c->file, "%s/personal.ics", cal_dir());
		int fd = cal_store_lock();
		cal_store_save(c);
		cal_store_unlock(fd);
	}
	app_set_hidden_from_conf();
}

int app_refresh(void)
{
	int changed = 0;
	for (int i = 0; i < g_ncal; i++)
		if (cal_store_changed(&g_cals[i])) {
			int vis = g_cals[i].visible;
			cal_store_load_one(&g_cals[i]);
			g_cals[i].visible = vis;
			for (int j = 0; j < g_cals[i].nev; j++) g_cals[i].ev[j]->cal = i;
			changed = 1;
		}
	/* 新增或刪除的檔案 */
	DIR *d = opendir(cal_dir());
	if (d) {
		int files = 0;
		struct dirent *de;
		while ((de = readdir(d))) {
			size_t l = strlen(de->d_name);
			if (de->d_name[0] != '.' && l > 4 && !strcmp(de->d_name + l - 4, ".ics")) files++;
		}
		closedir(d);
		if (files != g_ncal) {
			CalCal *old = g_cals; int on = g_ncal;
			g_cals = NULL; g_ncal = 0;
			cal_store_load(&g_cals, &g_ncal);
			for (int i = 0; i < on; i++) { cal_free(&old[i]); }
			free(old);
			app_set_hidden_from_conf();
			changed = 1;
		}
	}
	return changed;
}

int app_cal_index(const char *s)
{
	if (!s || !*s) return -1;
	for (int i = 0; i < g_ncal; i++) if (!strcmp(g_cals[i].id, s)) return i;
	for (int i = 0; i < g_ncal; i++) if (!strcmp(g_cals[i].name, s)) return i;
	return -1;
}

static void fix_cal_index(CalCal *c, int ci) { for (int j = 0; j < c->nev; j++) c->ev[j]->cal = ci; }

/* 拿鎖、重讀（如果磁碟上的比較新）、套用 fn、存檔 */
static int mutate(int ci, int (*fn)(CalCal *, void *), void *arg)
{
	if (ci < 0 || ci >= g_ncal) return -1;
	CalCal *c = &g_cals[ci];
	int fd = cal_store_lock();
	if (cal_store_changed(c)) { int v = c->visible; cal_store_load_one(c); c->visible = v; }
	int r = fn(c, arg);
	if (r == 0) r = cal_store_save(c);
	fix_cal_index(c, ci);
	cal_store_unlock(fd);
	return r;
}

static int do_put(CalCal *c, void *a)
{
	const CalEvent *src = a;
	CalEvent *cp = cal_ev_dup(src);
	cp->stamp = time(NULL);
	cp->seq = src->seq + 1;
	CalEvent *old = cal_find(c, cp->uid, cp->has_recurid, cp->recurid);
	if (old) {
		for (int i = 0; i < c->nev; i++) if (c->ev[i] == old) { cal_ev_free(old); c->ev[i] = cp; break; }
		c->dirty = 1;
		cal_link(c);
	} else cal_add(c, cp);
	return 0;
}
int app_put_event(int ci, const CalEvent *e) { return mutate(ci, do_put, (void *)e); }

static int do_del(CalCal *c, void *a) { cal_remove(c, a, 0, 0); return 0; }
int app_delete_event(int ci, const char *uid) { return mutate(ci, do_del, (void *)uid); }

int app_move_event(int from, int to, const CalEvent *e)
{
	if (app_put_event(to, e)) return -1;
	if (from != to) {
		/* 帶著所有修改版一起搬 */
		CalEvent *old = cal_find(&g_cals[from], e->uid, 0, 0);
		if (old) for (int i = 0; i < old->novr; i++) app_put_event(to, old->ovr[i]);
		return app_delete_event(from, e->uid);
	}
	return 0;
}

typedef struct { const char *uid; time_t t; } UidT;
static int do_del_ovr(CalCal *c, void *a) { UidT *u = a; cal_remove(c, u->uid, 1, u->t); return 0; }
int app_delete_override(int ci, const char *uid, time_t t) { UidT u = { uid, t }; return mutate(ci, do_del_ovr, &u); }

static int do_del_occ(CalCal *c, void *a)
{
	UidT *u = a;
	cal_remove(c, u->uid, 1, u->t);
	CalEvent *m = cal_find(c, u->uid, 0, 0);
	if (!m) return -1;
	cal_ev_add_ex(m, u->t);
	m->seq++;
	m->stamp = time(NULL);
	c->dirty = 1;
	cal_link(c);
	return 0;
}
int app_delete_occurrence(int ci, const char *uid, time_t t) { UidT u = { uid, t }; return mutate(ci, do_del_occ, &u); }

static int do_meta(CalCal *c, void *a) { (void)a; c->dirty = 1; return 0; }
int app_save_cal_meta(int ci)
{
	CalCal keep = g_cals[ci];
	/* meta 已經在記憶體裡改好；重讀磁碟會蓋掉，所以先不重讀：直接鎖住存檔 */
	int fd = cal_store_lock();
	int r = do_meta(&g_cals[ci], NULL) ? -1 : cal_store_save(&g_cals[ci]);
	cal_store_unlock(fd);
	(void)keep;
	return r;
}

int app_import(int ci, const char *path)
{
	if (ci < 0 || ci >= g_ncal) return -1;
	CalCal *c = &g_cals[ci];
	int fd = cal_store_lock();
	if (cal_store_changed(c)) { int v = c->visible; cal_store_load_one(c); c->visible = v; }
	int n = cal_import_file(c, path);
	if (n > 0 && cal_store_save(c)) n = -1;
	fix_cal_index(c, ci);
	cal_store_unlock(fd);
	return n;
}

CalEvent *app_find_event(const char *uid, int has_rid, time_t rid, int *ci)
{
	for (int i = 0; i < g_ncal; i++) {
		CalEvent *e = cal_find(&g_cals[i], uid, has_rid, rid);
		if (e) { if (ci) *ci = i; return e; }
	}
	return NULL;
}

void app_fmt_range(const CalInst *in, char *out, size_t n)
{
	if (in->e->allday) { snprintf(out, n, "%s", _("全天")); return; }
	char a[8], b[8];
	cal_fmt_hhmm(in->s, a, sizeof a);
	cal_fmt_hhmm(in->t, b, sizeof b);
	if (in->s == in->t) snprintf(out, n, "%s", a);
	else snprintf(out, n, "%s–%s", a, b);
}

void app_iso(time_t t, char *out, size_t n)
{
	struct tm tm;
	localtime_r(&t, &tm);
	char z[16];
	strftime(z, sizeof z, "%z", &tm);
	snprintf(out, n, "%04d-%02d-%02dT%02d:%02d:%02d%.3s:%.2s", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, z, z + 3);
}
