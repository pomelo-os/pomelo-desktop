/* SPDX-License-Identifier: GPL-3.0-or-later */
/* store.c — 行事曆檔案：每個行事曆一個 .ics，原子寫入、留備份、檔案鎖 */
#define _GNU_SOURCE
#include "cal.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static void mkdirs(const char *path)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s", path);
	for (char *c = p + 1; *c; c++)
		if (*c == '/') { *c = 0; mkdir(p, 0700); *c = '/'; }
	mkdir(p, 0700);
}

const char *cal_dir(void)
{
	static char d[PATH_MAX];
	if (d[0]) return d;
	const char *o = getenv("POMELO_CAL_DIR"), *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
	if (o && *o) snprintf(d, sizeof d, "%s", o);
	else if (x && *x) snprintf(d, sizeof d, "%s/pomelo/calendar", x);
	else snprintf(d, sizeof d, "%s/.local/share/pomelo/calendar", h ? h : "/tmp");
	mkdirs(d);
	return d;
}

const char *cal_state_dir(void)
{
	static char d[PATH_MAX];
	if (d[0]) return d;
	const char *o = getenv("POMELO_CAL_STATE"), *x = getenv("XDG_STATE_HOME"), *h = getenv("HOME");
	if (o && *o) snprintf(d, sizeof d, "%s", o);
	else if (x && *x) snprintf(d, sizeof d, "%s/pomelo", x);
	else snprintf(d, sizeof d, "%s/.local/state/pomelo", h ? h : "/tmp");
	mkdirs(d);
	return d;
}

int cal_store_lock(void)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/.lock", cal_dir());
	int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0) return -1;
	if (flock(fd, LOCK_EX) < 0) { close(fd); return -1; }
	return fd;
}

void cal_store_unlock(int fd) { if (fd >= 0) { flock(fd, LOCK_UN); close(fd); } }

static char *slurp(const char *path, size_t *n)
{
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long l = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (l < 0 || l > 512L * 1024 * 1024) { fclose(f); return NULL; }
	char *b = malloc(l + 1);
	size_t r = fread(b, 1, l, f);
	fclose(f);
	b[r] = 0;
	*n = r;
	return b;
}

void cal_free(CalCal *c)
{
	for (int i = 0; c->ev && i < c->nev; i++) cal_ev_free(c->ev[i]);
	free(c->ev); free(c->others); free(c->remote); free(c->account);
	c->ev = NULL; c->nev = c->cap = 0; c->others = c->remote = c->account = NULL;
}

/* 內容看起來完整嗎（有結尾）：檢查最後的 END:VCALENDAR */
static int complete(const char *t, size_t n)
{
	while (n && (t[n - 1] == '\r' || t[n - 1] == '\n' || t[n - 1] == ' ')) n--;
	return n >= 13 && !strncasecmp(t + n - 13, "END:VCALENDAR", 13);
}

static unsigned palette[] = { 0x3B82F6, 0xEF4444, 0x10B981, 0xF59E0B, 0x8B5CF6, 0xEC4899, 0x14B8A6, 0xF97316 };

unsigned cal_palette(int i) { return palette[i % 8]; }

static int load_file(CalCal *c, const char *path)
{
	size_t n;
	char *t = slurp(path, &n);
	if (!t) return -1;
	if (n && !complete(t, n)) { free(t); return -2; }
	cal_free(c);
	char keep_name[160];
	snprintf(keep_name, sizeof keep_name, "%s", c->name);
	c->name[0] = 0; c->color = 0;
	cal_ics_parse(c, t, n);
	free(t);
	if (!c->name[0]) snprintf(c->name, sizeof c->name, "%s", keep_name[0] ? keep_name : c->id);
	for (int i = 0; i < c->nev; i++) c->ev[i]->cal = 0;
	cal_link(c);
	return 0;
}

int cal_store_load_one(CalCal *c)
{
	struct stat st;
	int r = load_file(c, c->file);
	if (r) {   /* 壞掉或不完整：用備份 */
		char bak[PATH_MAX + 8];
		snprintf(bak, sizeof bak, "%s.bak", c->file);
		int r2 = load_file(c, bak);
		if (r2 == 0) {
			fprintf(stderr, "pomelo-calendar: %s 損壞，已從備份還原\n", c->file);
			c->dirty = 1;   /* 下次存檔把好的內容寫回去 */
		} else if (r == -2) {
			char bad[PATH_MAX + 32];
			snprintf(bad, sizeof bad, "%s.corrupt-%ld", c->file, (long)time(NULL));
			rename(c->file, bad);
			cal_free(c);
			c->readonly = 0;
			r = 0;
		}
		if (r2 == 0) r = 0;
	}
	if (!stat(c->file, &st)) { c->mtime = st.st_mtime; c->msize = st.st_size; }
	return r;
}

int cal_store_changed(const CalCal *c)
{
	struct stat st;
	if (stat(c->file, &st)) return c->msize != 0;
	return st.st_mtime != c->mtime || st.st_size != c->msize;
}

static int cmp_cal(const void *a, const void *b) { return strcmp(((const CalCal *)a)->id, ((const CalCal *)b)->id); }

int cal_store_load(CalCal **out, int *n)
{
	DIR *d = opendir(cal_dir());
	CalCal *v = NULL;
	int cnt = 0;
	struct dirent *de;
	while (d && (de = readdir(d))) {
		size_t l = strlen(de->d_name);
		if (de->d_name[0] == '.' || l < 5 || strcmp(de->d_name + l - 4, ".ics")) continue;
		v = realloc(v, sizeof(CalCal) * (cnt + 1));
		CalCal *c = &v[cnt];
		memset(c, 0, sizeof *c);
		snprintf(c->id, sizeof c->id, "%.*s", (int)(l - 4), de->d_name);
		snprintf(c->file, sizeof c->file, "%s/%s", cal_dir(), de->d_name);
		c->visible = 1;
		cal_store_load_one(c);
		if (!c->color) c->color = cal_palette(cnt);
		cnt++;
	}
	if (d) closedir(d);
	if (cnt) qsort(v, cnt, sizeof(CalCal), cmp_cal);
	for (int i = 0; i < cnt; i++) for (int j = 0; j < v[i].nev; j++) v[i].ev[j]->cal = i;
	*out = v;
	*n = cnt;
	return cnt;
}

static void sync_dir(void)
{
	int fd = open(cal_dir(), O_RDONLY | O_DIRECTORY);
	if (fd >= 0) { fsync(fd); close(fd); }
}

int cal_store_save(CalCal *c)
{
	size_t n;
	char *data = cal_ics_write(c, &n);
	char tmp[PATH_MAX + 32], bak[PATH_MAX + 8];
	snprintf(tmp, sizeof tmp, "%s.tmp%d", c->file, (int)getpid());
	snprintf(bak, sizeof bak, "%s.bak", c->file);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) { free(data); return -1; }
	size_t off = 0;
	while (off < n) {
		ssize_t w = write(fd, data + off, n - off);
		if (w < 0) { if (errno == EINTR) continue; close(fd); unlink(tmp); free(data); return -1; }
		off += w;
	}
	if (fsync(fd) < 0) { close(fd); unlink(tmp); free(data); return -1; }
	close(fd);
	free(data);
	if (access(c->file, F_OK) == 0) {   /* 舊檔留成 .bak（硬連結，不用複製） */
		unlink(bak);
		if (link(c->file, bak) < 0) {
			size_t on;
			char *old = slurp(c->file, &on);
			if (old) {
				FILE *f = fopen(bak, "wb");
				if (f) { fwrite(old, 1, on, f); fclose(f); }
				free(old);
			}
		}
	}
	if (rename(tmp, c->file) < 0) { unlink(tmp); return -1; }
	sync_dir();
	struct stat st;
	if (!stat(c->file, &st)) { c->mtime = st.st_mtime; c->msize = st.st_size; }
	c->dirty = 0;
	return 0;
}

static void make_id(const char *name, char *id, size_t n, const CalCal *cals, int ncal)
{
	char b[96];
	size_t k = 0;
	for (const unsigned char *p = (const unsigned char *)name; *p && k + 4 < sizeof b; p++) {
		if (isalnum(*p) || *p == '-' || *p == '_') b[k++] = tolower(*p);
		else if (k && b[k - 1] != '-') b[k++] = '-';
	}
	b[k] = 0;
	/* 中文等名稱沒有英數字可用：改用時間 */
	if (!strpbrk(b, "abcdefghijklmnopqrstuvwxyz0123456789")) snprintf(b, sizeof b, "cal-%ld", (long)time(NULL));
	snprintf(id, n, "%s", b);
	for (int tries = 2; tries < 1000; tries++) {
		int dup = 0;
		for (int i = 0; i < ncal; i++) if (!strcmp(cals[i].id, id)) dup = 1;
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%s.ics", cal_dir(), id);
		if (!dup && access(p, F_OK)) break;
		snprintf(id, n, "%.80s-%d", b, tries);
	}
}

CalCal *cal_new(CalCal **cals, int *n, const char *name, unsigned color)
{
	*cals = realloc(*cals, sizeof(CalCal) * (*n + 1));
	/* realloc 之後行程的 cal 欄位不受影響（是索引），但 master 的 ovr 指向行程本身，也不變 */
	CalCal *c = &(*cals)[*n];
	memset(c, 0, sizeof *c);
	make_id(name, c->id, sizeof c->id, *cals, *n);
	snprintf(c->name, sizeof c->name, "%s", name);
	snprintf(c->file, sizeof c->file, "%s/%s.ics", cal_dir(), c->id);
	c->color = color ? color : cal_palette(*n);
	c->visible = 1;
	(*n)++;
	return c;
}

int cal_delete_file(CalCal *c)
{
	char bak[PATH_MAX + 8], sync[PATH_MAX + 8];
	snprintf(bak, sizeof bak, "%s.bak", c->file);
	snprintf(sync, sizeof sync, "%s.sync", c->file);
	/* 刪除前留一份 .deleted，誤刪還救得回來 */
	char del[PATH_MAX + 16];
	snprintf(del, sizeof del, "%s.deleted", c->file);
	unlink(del);
	if (rename(c->file, del) < 0 && access(c->file, F_OK) == 0) return -1;
	unlink(bak);
	unlink(sync);
	return 0;
}

/* ---------------------------------------------------------------- 行程操作 */

CalEvent *cal_find(CalCal *c, const char *uid, int has_rid, time_t rid)
{
	for (int i = 0; i < c->nev; i++) {
		CalEvent *e = c->ev[i];
		if (e->uid && !strcmp(e->uid, uid) && (!!e->has_recurid == !!has_rid) && (!has_rid || e->recurid == rid)) return e;
	}
	return NULL;
}

void cal_add(CalCal *c, CalEvent *e)
{
	if (c->nev == c->cap) { c->cap = c->cap ? c->cap * 2 : 64; c->ev = realloc(c->ev, sizeof(CalEvent *) * c->cap); }
	c->ev[c->nev++] = e;
	c->dirty = 1;
	cal_link(c);
}

int cal_remove(CalCal *c, const char *uid, int has_rid, time_t rid)
{
	int removed = 0;
	for (int i = 0; i < c->nev; i++) {
		CalEvent *e = c->ev[i];
		if (!e->uid || strcmp(e->uid, uid)) continue;
		/* 刪 master 時，修改版一起刪（has_rid = 0 且要求全刪） */
		if (has_rid ? (e->has_recurid && e->recurid == rid) : 1) {
			cal_ev_free(e);
			c->ev[i] = c->ev[--c->nev];
			i--;
			removed++;
		}
	}
	if (removed) { c->dirty = 1; cal_link(c); }
	return removed;
}

/* 雜湊：uid + recurid */
static unsigned hkey(const char *uid, int has, time_t r)
{
	unsigned h = 2166136261u;
	for (const char *p = uid; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
	return h ^ (has ? (unsigned)r * 2654435761u : 0);
}

int cal_import_file(CalCal *c, const char *path)
{
	size_t n;
	char *t = slurp(path, &n);
	if (!t) return -1;
	CalCal tmp = { 0 };
	int cnt = cal_ics_parse(&tmp, t, n);
	free(t);
	(void)cnt;
	size_t hs = 1;
	while (hs < (size_t)(c->nev + tmp.nev) * 2 + 16) hs <<= 1;
	int *tab = malloc(sizeof(int) * hs);
	memset(tab, 0xff, sizeof(int) * hs);
	for (int i = 0; i < c->nev; i++) {
		size_t h = hkey(c->ev[i]->uid, c->ev[i]->has_recurid, c->ev[i]->recurid) & (hs - 1);
		while (tab[h] >= 0) h = (h + 1) & (hs - 1);
		tab[h] = i;
	}
	int imported = 0;
	for (int i = 0; i < tmp.nev; i++) {
		CalEvent *e = tmp.ev[i];
		size_t h = hkey(e->uid, e->has_recurid, e->recurid) & (hs - 1);
		int found = -1;
		while (tab[h] >= 0) {
			CalEvent *o = c->ev[tab[h]];
			if (o && !strcmp(o->uid, e->uid) && !!o->has_recurid == !!e->has_recurid && (!e->has_recurid || o->recurid == e->recurid)) { found = tab[h]; break; }
			h = (h + 1) & (hs - 1);
		}
		if (found >= 0) { cal_ev_free(c->ev[found]); c->ev[found] = e; }
		else {
			if (c->nev == c->cap) { c->cap = c->cap ? c->cap * 2 : 64; c->ev = realloc(c->ev, sizeof(CalEvent *) * c->cap); }
			c->ev[c->nev] = e;
			tab[h] = c->nev;
			c->nev++;
		}
		tmp.ev[i] = NULL;
		imported++;
	}
	free(tab);
	free(tmp.ev);
	/* 沒處理的元件也帶過來 */
	if (tmp.others) {
		size_t a = c->others ? strlen(c->others) : 0;
		c->others = realloc(c->others, a + strlen(tmp.others) + 1);
		strcpy(c->others + a, tmp.others);
	}
	free(tmp.others); free(tmp.remote); free(tmp.account);
	if (imported) { c->dirty = 1; cal_link(c); }
	return imported;
}

int cal_export_file(const CalCal *c, const char *path)
{
	size_t n;
	char *d = cal_ics_write(c, &n);
	char tmp[PATH_MAX + 8];
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f) { free(d); return -1; }
	int ok = fwrite(d, 1, n, f) == n;
	ok = fclose(f) == 0 && ok;
	free(d);
	if (!ok || rename(tmp, path) < 0) { unlink(tmp); return -1; }
	return 0;
}
