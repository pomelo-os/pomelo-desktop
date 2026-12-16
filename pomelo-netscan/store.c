/* SPDX-License-Identifier: GPL-3.0-or-later */
/* store.c — 本機儲存：位置標註、已知設備、隱藏、上次掃描快照、歷史、與歷史比對（新設備、消失、換 IP）
 * 全部在 ~/.local/share/pomelo/netscan/，原子寫入（先寫暫存檔再 rename），多行程用 flock 序列化，不上傳。 */
#include "ns.h"
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/file.h>
#include <stdarg.h>

static void path_of(char *o, size_t n, const char *f) { snprintf(o, n, "%s/%s", ns_data_dir(), f); }
static int lock_open(void)
{
	char p[600];
	path_of(p, sizeof p, ".lock");
	int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd >= 0) flock(fd, LOCK_EX);
	return fd;
}
static void lock_close(int fd) { if (fd >= 0) { flock(fd, LOCK_UN); close(fd); } }
static void tsv_clean(char *s) { for (; *s; s++) if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' '; }

/* ---------------------------------------------------------------- 標註 */
static int labels_read(NsLabel *l, int max)
{
	char p[600];
	path_of(p, sizeof p, "labels");
	char *t = ns_read_file(p, NULL);
	int n = 0;
	if (!t) return 0;
	for (char *line = strtok(t, "\n"); line && n < max; line = strtok(NULL, "\n")) {
		char *f[5] = { 0 };
		int k = 0;
		for (char *c = line; k < 5; ) { f[k++] = c; char *tb = strchr(c, '\t'); if (!tb) break; *tb = 0; c = tb + 1; }
		if (k < 1 || !f[0][0]) continue;       /* 損壞的行略過（自動重建：下次寫入就只留好的） */
		char m[18];
		ns_mac_norm(f[0], m);
		if (!m[0]) continue;
		NsLabel *o = &l[n++];
		memset(o, 0, sizeof *o);
		ns_cpy(o->mac, sizeof o->mac, m);
		if (k > 1) ns_cpy(o->loc, sizeof o->loc, f[1]);
		if (k > 2) ns_cpy(o->name, sizeof o->name, f[2]);
		if (k > 3) ns_cpy(o->owner, sizeof o->owner, f[3]);
		if (k > 4) ns_cpy(o->note, sizeof o->note, f[4]);
	}
	free(t);
	return n;
}
int store_label_set(const char *mac, const char *loc, const char *name, const char *owner, const char *note)
{
	char m[18];
	ns_mac_norm(mac, m);
	if (!m[0]) return -1;
	int lk = lock_open();
	NsLabel *l = calloc(2049, sizeof *l);
	if (!l) { lock_close(lk); return -1; }
	int n = labels_read(l, 2048), idx = -1;
	for (int i = 0; i < n; i++) if (!strcmp(l[i].mac, m)) idx = i;
	int empty = !(loc && *loc) && !(name && *name) && !(owner && *owner) && !(note && *note);
	if (idx < 0 && !empty) { idx = n++; memset(&l[idx], 0, sizeof l[idx]); ns_cpy(l[idx].mac, sizeof l[idx].mac, m); }
	if (idx >= 0) {
		if (empty) { l[idx] = l[--n]; }
		else {
			ns_cpy(l[idx].loc, sizeof l[idx].loc, loc ? loc : ""); ns_cpy(l[idx].name, sizeof l[idx].name, name ? name : "");
			ns_cpy(l[idx].owner, sizeof l[idx].owner, owner ? owner : ""); ns_cpy(l[idx].note, sizeof l[idx].note, note ? note : "");
			tsv_clean(l[idx].loc); tsv_clean(l[idx].name); tsv_clean(l[idx].owner); tsv_clean(l[idx].note);
		}
	}
	char *buf = malloc((size_t)n * 520 + 16);
	size_t o = 0;
	if (buf) { buf[0] = 0; for (int i = 0; i < n; i++) o += (size_t)snprintf(buf + o, 520, "%s\t%s\t%s\t%s\t%s\n", l[i].mac, l[i].loc, l[i].name, l[i].owner, l[i].note); }
	char p[600];
	path_of(p, sizeof p, "labels");
	int r = buf ? ns_atomic_write(p, buf, o) : -1;
	free(buf); free(l);
	lock_close(lk);
	return r;
}
int store_label_get(const char *mac, NsLabel *out)
{
	char m[18];
	ns_mac_norm(mac, m);
	NsLabel *l = calloc(2049, sizeof *l);
	if (!l || !m[0]) { free(l); return -1; }
	int n = labels_read(l, 2048), r = -1;
	for (int i = 0; i < n; i++) if (!strcmp(l[i].mac, m)) { *out = l[i]; r = 0; }
	free(l);
	return r;
}
int store_labels_apply(NsDevs *s)
{
	NsLabel *l = calloc(2049, sizeof *l);
	if (!l) return 0;
	int n = labels_read(l, 2048), c = 0;
	for (int i = 0; i < s->n; i++) {
		NsDev *d = s->d[i];
		for (int k = 0; k < n; k++)
			if (d->mac[0] && !strcmp(d->mac, l[k].mac)) {
				ns_cpy(d->l_loc, sizeof d->l_loc, l[k].loc); ns_cpy(d->l_name, sizeof d->l_name, l[k].name);
				ns_cpy(d->l_owner, sizeof d->l_owner, l[k].owner); ns_cpy(d->l_note, sizeof d->l_note, l[k].note);
				c++;
			}
	}
	free(l);
	return c;
}

/* ---------------------------------------------------------------- 已知／隱藏清單 */
static int list_has(const char *file, const char *mac)
{
	char p[600], m[18];
	ns_mac_norm(mac, m);
	path_of(p, sizeof p, file);
	char *t = ns_read_file(p, NULL);
	if (!t || !m[0]) { free(t); return 0; }
	int r = strstr(t, m) != NULL;
	free(t);
	return r;
}
static int list_set(const char *file, const char *mac, int on)
{
	char p[600], m[18];
	ns_mac_norm(mac, m);
	if (!m[0]) return -1;
	int lk = lock_open();
	path_of(p, sizeof p, file);
	char *t = ns_read_file(p, NULL);
	size_t cap = (t ? strlen(t) : 0) + 64, o = 0;
	char *out = malloc(cap);
	out[0] = 0;
	if (t) for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) if (strncmp(l, m, 17) && strlen(l) >= 17) o += (size_t)snprintf(out + o, cap - o, "%s\n", l);
	if (on) o += (size_t)snprintf(out + o, cap - o, "%s\t%ld\n", m, (long)time(NULL));
	int r = ns_atomic_write(p, out, o);
	free(out); free(t);
	lock_close(lk);
	return r;
}
int store_known_set(const char *mac, int k) { return list_set("known", mac, k); }
int store_known_has(const char *mac) { return list_has("known", mac); }
int store_hidden_set(const char *mac, int h) { return list_set("hidden", mac, h); }
int store_hidden_has(const char *mac) { return list_has("hidden", mac); }

/* ---------------------------------------------------------------- 快照 */
typedef struct { char *p; size_t n, cap; } Sb;
static void sb_add(Sb *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_add(Sb *b, const char *fmt, ...)
{
	char tmp[1024];
	va_list ap;
	va_start(ap, fmt);
	int l = vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	if (l < 0) return;
	if (l >= (int)sizeof tmp) l = sizeof tmp - 1;
	if (b->n + (size_t)l + 1 > b->cap) { b->cap = (b->cap + (size_t)l + 1) * 2; b->p = realloc(b->p, b->cap); }
	memcpy(b->p + b->n, tmp, (size_t)l);
	b->n += (size_t)l;
	b->p[b->n] = 0;
}
static void dev_line_old(const NsDev *d, char *out, size_t n);
static void dev_write(const NsDev *d, Sb *b)
{
	char line[1100];
	dev_line_old(d, line, sizeof line);
	sb_add(b, "%s", line);
	for (int i = 0; i < d->nport; i++) { char info[120], svc[24]; ns_cpy(info, sizeof info, d->ports[i].info); ns_cpy(svc, sizeof svc, d->ports[i].svc); tsv_clean(info); sb_add(b, "P\t%d\t%d\t%s\t%s\n", d->ports[i].port, d->ports[i].udp, svc, info); }
	for (int i = 0; i < d->nev; i++) { char v[180]; ns_cpy(v, sizeof v, d->ev[i].val); tsv_clean(v); if (!strcmp(d->ev[i].src, "推斷")) continue; sb_add(b, "E\t%s\t%s\t%s\n", d->ev[i].src, d->ev[i].key, v); }
	if (d->ip_prev[0]) {}
}
static void dev_line_old(const NsDev *d, char *out, size_t n)
{
	char ports[300] = "";
	size_t o = 0;
	for (int i = 0; i < d->nport && o + 8 < sizeof ports; i++) o += (size_t)snprintf(ports + o, sizeof ports - o, "%s%s%d", o ? "," : "", d->ports[i].udp ? "u" : "", d->ports[i].port);
	char name[96], model[128], os[96], vendor[64], loc[128], up[96];
	ns_cpy(name, sizeof name, d->name); ns_cpy(model, sizeof model, d->model); ns_cpy(os, sizeof os, d->os);
	ns_cpy(vendor, sizeof vendor, d->vendor); ns_cpy(loc, sizeof loc, d->loc_self); ns_cpy(up, sizeof up, d->uplink);
	tsv_clean(name); tsv_clean(model); tsv_clean(os); tsv_clean(vendor); tsv_clean(loc); tsv_clean(up);
	snprintf(out, n, "%s\t%s\t%s\t%s\t%s\t%s\t%d\t%s\t%ld\t%ld\t%s\t%s\t%s\t%d\t%d\n", d->mac, d->ip, name, vendor, ns_cat_key(d->cat), os, d->os_conf, model,
	         (long)d->first_seen, (long)d->last_seen, ports, up, loc, d->ttl, d->via);
}
static int snap_read(NsDevs *s, const char *path)
{
	char *t = ns_read_file(path, NULL);
	if (!t) return -1;
	NsDev *last = NULL;
	for (char *line = strtok(t, "\n"); line; line = strtok(NULL, "\n")) {
		char *f[16] = { 0 };
		int k = 0;
		for (char *c = line; k < 15; ) { f[k++] = c; char *tb = strchr(c, '\t'); if (!tb) break; *tb = 0; c = tb + 1; }
		if (k >= 4 && last && !strcmp(f[0], "P") ) { nd_port(last, atoi(f[1]), atoi(f[2]), f[3], k > 4 ? f[4] : NULL); continue; }
		if (k >= 4 && last && !strcmp(f[0], "E")) { nd_ev(last, f[1], f[2], "%s", f[3]); continue; }
		if (k < 10) continue;
		NsDev *d = nd_get(s, f[1][0] ? f[1] : NULL, f[0][0] ? f[0] : NULL, 1);
		if (!d) continue;
		last = d;
		ns_cpy(d->name, sizeof d->name, f[2]); ns_cpy(d->vendor, sizeof d->vendor, f[3]); d->cat = ns_cat_from_key(f[4]);
		ns_cpy(d->os, sizeof d->os, f[5]); d->os_conf = atoi(f[6]); ns_cpy(d->model, sizeof d->model, f[7]);
		d->first_seen = atol(f[8]); d->last_seen = atol(f[9]);
		if (k > 10) { char *sp; for (char *p = strtok_r(f[10], ",", &sp); p; p = strtok_r(NULL, ",", &sp)) nd_port(d, atoi(*p == 'u' ? p + 1 : p), *p == 'u', "", NULL); }
		if (k > 11) ns_cpy(d->uplink, sizeof d->uplink, f[11]);
		if (k > 12) ns_cpy(d->loc_self, sizeof d->loc_self, f[12]);
		if (k > 13) d->ttl = atoi(f[13]);
		if (k > 14) d->via = atoi(f[14]);
	}
	free(t);
	return 0;
}
int store_load_last(NsDevs *s) { char p[600]; path_of(p, sizeof p, "devices.tsv"); return snap_read(s, p); }
int store_save_last(NsDevs *s)
{
	Sb sb = { 0 };
	sb_add(&sb, "%s", "");
	for (int i = 0; i < s->n; i++) if (!(s->d[i]->flags & NS_F_GONE)) dev_write(s->d[i], &sb);
	char *buf = sb.p;
	size_t o = sb.n;
	char p[600];
	int lk = lock_open();
	path_of(p, sizeof p, "devices.tsv");
	int r = ns_atomic_write(p, buf, o);
	/* 歷史快照（時間比較用）：snap/<ts>.tsv，最多留 30 份 */
	char dir[600];
	path_of(dir, sizeof dir, "snap");
	ns_mkdir_p(dir);
	snprintf(p, sizeof p, "%s/%ld.tsv", dir, (long)time(NULL));
	ns_atomic_write(p, buf, o);
	time_t ts[64];
	int n = store_snap_list(ts, 64);
	for (int i = 30; i < n; i++) { snprintf(p, sizeof p, "%s/%ld.tsv", dir, (long)ts[i]); unlink(p); }
	lock_close(lk);
	free(buf);
	return r;
}
static int cmp_desc(const void *a, const void *b) { time_t x = *(const time_t *)a, y = *(const time_t *)b; return x < y ? 1 : x > y ? -1 : 0; }
int store_snap_list(time_t *out, int max)
{
	char dir[600];
	path_of(dir, sizeof dir, "snap");
	DIR *d = opendir(dir);
	int n = 0;
	if (!d) return 0;
	struct dirent *e;
	while ((e = readdir(d)) && n < max) { long t; if (sscanf(e->d_name, "%ld.tsv", &t) == 1 && t > 0) out[n++] = (time_t)t; }
	closedir(d);
	qsort(out, (size_t)n, sizeof *out, cmp_desc);
	return n;
}
int store_snap_load(NsDevs *s, time_t ts)
{
	char p[700];
	snprintf(p, sizeof p, "%s/snap/%ld.tsv", ns_data_dir(), (long)ts);
	return snap_read(s, p);
}

/* ---------------------------------------------------------------- 比對 */
int store_diff(NsDevs *cur, NsDevs *prev, NsDiff *out, int complete)
{
	memset(out, 0, sizeof *out);
	int have_prev = prev && prev->n > 0;
	int ncur = cur->n;
	for (int i = 0; i < ncur; i++) {
		NsDev *d = cur->d[i];
		if (d->flags & NS_F_GONE) continue;
		if (store_known_has(d->mac)) d->flags |= NS_F_KNOWN;
		if (store_hidden_has(d->mac)) d->flags |= NS_F_HIDDEN;
		if (!have_prev) continue;
		NsDev *p = d->mac[0] ? nd_find_mac(prev, d->mac) : nd_find_ip(prev, d->ip);
		if (!p) { if (!(d->flags & NS_F_SELF)) { d->flags |= NS_F_NEW; out->nnew++; } continue; }
		d->first_seen = p->first_seen ? p->first_seen : d->first_seen;
		if (p->uplink[0] && d->uplink[0] && strcmp(p->uplink, d->uplink)) { d->flags |= NS_F_LINKCHG; ns_cpy(d->uplink_prev, sizeof d->uplink_prev, p->uplink); }   /* 兩次都有上游資訊且不同才算（這次沒開 SNMP 不算變更） */
		if (p->ip[0] && d->ip[0] && strcmp(p->ip, d->ip)) { d->flags |= NS_F_IPCHG; ns_cpy(d->ip_prev, sizeof d->ip_prev, p->ip); out->nipchg++; }
	}
	if (have_prev && complete) {
		for (int i = 0; i < prev->n; i++) {
			NsDev *p = prev->d[i];
			NsDev *c = p->mac[0] ? nd_find_mac(cur, p->mac) : nd_find_ip(cur, p->ip);
			if (c) continue;
			NsDev *g = nd_get(cur, p->ip, p->mac, 1);
			if (!g) continue;
			*g = *p;
			g->flags |= NS_F_GONE;
			if (store_known_has(g->mac)) g->flags |= NS_F_KNOWN;
			if (store_hidden_has(g->mac)) g->flags |= NS_F_HIDDEN;
			out->ngone++;
		}
	}
	return 0;
}

int store_history_append(const NsDevs *s, const char *range, const NsDiff *df)
{
	char p[600];
	int lk = lock_open();
	path_of(p, sizeof p, "history.log");
	FILE *f = fopen(p, "a");
	if (f) {
		int live = 0;
		for (int i = 0; i < s->n; i++) if (!(s->d[i]->flags & NS_F_GONE)) live++;
		fprintf(f, "%ld\t%s\t%d\t%d\t%d\t%d\t%d\t%d\n", (long)time(NULL), range, live, df ? df->nnew : 0, df ? df->ngone : 0, df ? df->nipchg : 0, df ? df->nconf : 0, df ? df->nspoof : 0);
		fclose(f);
	}
	lock_close(lk);
	return 0;
}
int store_history_prune(int keep_days)
{
	char p[600];
	int lk = lock_open();
	path_of(p, sizeof p, "history.log");
	char *t = ns_read_file(p, NULL);
	if (t) {
		time_t lim = time(NULL) - (time_t)keep_days * 86400;
		size_t o = 0, cap = strlen(t) + 1;
		char *out = malloc(cap);
		for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) if (atol(l) >= lim) o += (size_t)snprintf(out + o, cap - o, "%s\n", l);
		ns_atomic_write(p, out, o);
		free(out); free(t);
	}
	lock_close(lk);
	return 0;
}
int store_forget(const char *mac)
{
	char m[18];
	ns_mac_norm(mac, m);
	if (!m[0]) return -1;
	char p[600];
	int lk = lock_open();
	path_of(p, sizeof p, "devices.tsv");
	char *t = ns_read_file(p, NULL);
	if (t) {
		size_t o = 0, cap = strlen(t) + 1;
		char *out = malloc(cap);
		for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) if (strncmp(l, m, 17)) o += (size_t)snprintf(out + o, cap - o, "%s\n", l);
		ns_atomic_write(p, out, o);
		free(out); free(t);
	}
	lock_close(lk);
	return 0;
}

/* ---------------------------------------------------------------- 忽略清單與基準 */
int store_ignore_set(const char *key, time_t until, const char *why)
{
	char p[600];
	int lk = lock_open();
	path_of(p, sizeof p, "ignore");
	char *t = ns_read_file(p, NULL);
	size_t cap = (t ? strlen(t) : 0) + 400, o = 0;
	char *out = malloc(cap);
	out[0] = 0;
	size_t kl = strlen(key);
	if (t) for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) if (!(strlen(l) > kl && !strncmp(l, key, kl) && l[kl] == '\t')) o += (size_t)snprintf(out + o, cap - o, "%s\n", l);
	if (until >= 0) { char w[100]; ns_cpy(w, sizeof w, why ? why : ""); tsv_clean(w); o += (size_t)snprintf(out + o, cap - o, "%s\t%ld\t%s\n", key, (long)until, w); }
	int r = ns_atomic_write(p, out, o);
	free(out); free(t);
	lock_close(lk);
	return r;
}
int store_ignore_has(const char *key, time_t now, char *why, size_t wn)
{
	char p[600];
	path_of(p, sizeof p, "ignore");
	char *t = ns_read_file(p, NULL);
	int r = 0;
	size_t kl = strlen(key);
	if (t) for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n"))
		if (strlen(l) > kl && !strncmp(l, key, kl) && l[kl] == '\t') {
			long u = atol(l + kl + 1);
			if (u == 0 || u > (long)now) { r = 1; if (why) { char *w = strchr(l + kl + 1, '\t'); ns_cpy(why, wn, w ? w + 1 : ""); } }
		}
	free(t);
	return r;
}
/* 基準：把目前的設備當作「已核准」（全部標為已知）並存一份快照；之後的行為變化與它比 */
int store_baseline_save(NsDevs *s)
{
	Sb sb = { 0 };
	sb_add(&sb, "%s", "");
	for (int i = 0; i < s->n; i++) {
		if (s->d[i]->flags & NS_F_GONE) continue;
		if (s->d[i]->mac[0]) store_known_set(s->d[i]->mac, 1);
		dev_write(s->d[i], &sb);
	}
	char *buf = sb.p;
	size_t o = sb.n;
	char p[600];
	path_of(p, sizeof p, "baseline.tsv");
	int r = ns_atomic_write(p, buf, o);
	free(buf);
	return r;
}
int store_baseline_load(NsDevs *s) { char p[600]; path_of(p, sizeof p, "baseline.tsv"); return snap_read(s, p); }

/* ---------------------------------------------------------------- 環境資訊（DHCP Offer、閘道、DNS、無線）的快照 */
int store_env_save(const NsDevs *s)
{
	const NsEnv *e = &s->env;
	Sb sb = { 0 };
	sb_add(&sb, "%s", "");
	sb_add(&sb, "R\t%s\t%s\t%s\t%s\t%s\t%s\t%ld\t%d\n", e->range, e->iface, e->self_ip, e->self_mac, e->gw_ip, e->gw_mac, (long)e->scan_time, e->raw_ok);
	for (int i = 0; i < e->noffer; i++) sb_add(&sb, "O\t%s\t%s\t%s\t%s\t%s\t%u\n", e->offers[i].server, e->offers[i].offered, e->offers[i].mask, e->offers[i].router, e->offers[i].dns, e->offers[i].lease);
	for (int i = 0; i < e->nwifi; i++) sb_add(&sb, "W\t%s\t%s\t%d\t%d\t%d\t%s\n", e->wifi[i].bssid, e->wifi[i].ssid, e->wifi[i].signal, e->wifi[i].freq, e->wifi[i].active, e->wifi[i].sec);
	for (int i = 0; i < e->ndns; i++) sb_add(&sb, "D\t%s\n", e->dns[i]);
	sb_add(&sb, "L\t%d\n", e->lldp_seen);
	char p[600];
	path_of(p, sizeof p, "env.tsv");
	int r = ns_atomic_write(p, sb.p, sb.n);
	free(sb.p);
	return r;
}
int store_env_load(NsDevs *s)
{
	NsEnv *e = &s->env;
	char p[600];
	path_of(p, sizeof p, "env.tsv");
	char *t = ns_read_file(p, NULL);
	if (!t) return -1;
	for (char *line = strtok(t, "\n"); line; line = strtok(NULL, "\n")) {
		char *f[10] = { 0 };
		int k = 0;
		for (char *c = line; k < 10; ) { f[k++] = c; char *tb = strchr(c, '\t'); if (!tb) break; *tb = 0; c = tb + 1; }
		if (!strcmp(f[0], "R") && k >= 9) { ns_cpy(e->range, sizeof e->range, f[1]); ns_cpy(e->iface, sizeof e->iface, f[2]); ns_cpy(e->self_ip, sizeof e->self_ip, f[3]); ns_cpy(e->self_mac, sizeof e->self_mac, f[4]); ns_cpy(e->gw_ip, sizeof e->gw_ip, f[5]); ns_cpy(e->gw_mac, sizeof e->gw_mac, f[6]); e->scan_time = atol(f[7]); e->raw_ok = atoi(f[8]); }
		else if (!strcmp(f[0], "O") && k >= 7 && e->noffer < 8) { NsOffer *o = &e->offers[e->noffer++]; ns_cpy(o->server, sizeof o->server, f[1]); ns_cpy(o->offered, sizeof o->offered, f[2]); ns_cpy(o->mask, sizeof o->mask, f[3]); ns_cpy(o->router, sizeof o->router, f[4]); ns_cpy(o->dns, sizeof o->dns, f[5]); o->lease = (unsigned)atol(f[6]); }
		else if (!strcmp(f[0], "W") && k >= 7 && e->nwifi < 48) { NsWifiApX *w = &e->wifi[e->nwifi++]; ns_cpy(w->bssid, sizeof w->bssid, f[1]); ns_cpy(w->ssid, sizeof w->ssid, f[2]); w->signal = atoi(f[3]); w->freq = atoi(f[4]); w->active = atoi(f[5]); ns_cpy(w->sec, sizeof w->sec, f[6]); e->wifi_checked = 1; }
		else if (!strcmp(f[0], "D") && k >= 2 && e->ndns < 3) ns_cpy(e->dns[e->ndns++], sizeof e->dns[0], f[1]);
		else if (!strcmp(f[0], "L") && k >= 2) e->lldp_seen = atoi(f[1]);
	}
	free(t);
	return 0;
}
