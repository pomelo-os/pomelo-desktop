/* SPDX-License-Identifier: GPL-3.0-or-later */
/* timeline.c — 事件時間線：把「標記為證據」的日誌行與入侵檢查的發現放在同一條時間軸上，
 * 並從某個異常往前往後找關聯事件（同一使用者、同一來源 IP、同一行程、鄰近 10 分鐘內的安全事件），重建「何時開始、做了什麼」 */
#include "intr.h"
#include <ctype.h>

void tl_free(Timeline *t) { free(t->v); memset(t, 0, sizeof *t); }

int tl_add(Timeline *t, const TEvent *e)
{
	for (int i = 0; i < t->n; i++)
		if (t->v[i].ts == e->ts && !strcmp(t->v[i].text, e->text)) { t->v[i].evidence |= e->evidence; if (e->note[0]) snprintf(t->v[i].note, sizeof t->v[i].note, "%s", e->note); return i; }
	if (t->n == t->cap) { t->cap = t->cap ? t->cap * 2 : 32; t->v = realloc(t->v, (size_t)t->cap * sizeof *t->v); }
	int i = t->n;
	while (i > 0 && t->v[i - 1].ts > e->ts) { t->v[i] = t->v[i - 1]; i--; }
	t->v[i] = *e;
	t->n++;
	return i;
}

void tl_remove(Timeline *t, int i)
{
	if (i < 0 || i >= t->n) return;
	memmove(&t->v[i], &t->v[i + 1], (size_t)(t->n - i - 1) * sizeof *t->v);
	t->n--;
}

static void enc(FILE *f, const char *s) { char b[1400]; dr_pct_enc(s, b, sizeof b); fputs(b, f); }

int tl_save(const Timeline *t)
{
	const char *d = dr_dir();
	if (!d) return -1;
	char p[700], tmp[720];
	snprintf(p, sizeof p, "%s/intr-timeline.tsv", d);
	snprintf(tmp, sizeof tmp, "%s.tmp.%d", p, (int)getpid());
	FILE *f = fopen(tmp, "w");
	if (!f) return -1;
	for (int i = 0; i < t->n; i++) {
		const TEvent *e = &t->v[i];
		fprintf(f, "%ld\t%d\t%d\t%d\t%d\t%d\t%d\t", (long)e->ts, e->sev, e->ev, e->src, e->pid, e->evidence, e->from_finding);
		enc(f, e->text); fputc('\t', f); enc(f, e->user); fputc('\t', f); enc(f, e->ip); fputc('\t', f); enc(f, e->unit); fputc('\t', f); enc(f, e->note); fputc('\n', f);
	}
	fclose(f);
	return rename(tmp, p);
}

int tl_load(Timeline *t)
{
	const char *d = dr_dir();
	memset(t, 0, sizeof *t);
	if (!d) return 0;
	char p[700];
	snprintf(p, sizeof p, "%s/intr-timeline.tsv", d);
	char *s = intr_slurp_max(p, 8u << 20, NULL);
	if (!s) return 0;
	for (char *l = s; *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		char *f[13];
		int k = 0;
		char *q = l;
		while (k < 12) { f[k++] = q; char *tb = strchr(q, '\t'); if (!tb) break; *tb = 0; q = tb + 1; }
		if (k == 12) {
			TEvent e;
			memset(&e, 0, sizeof e);
			e.ts = atol(f[0]); e.sev = atoi(f[1]); e.ev = atoi(f[2]); e.src = atoi(f[3]); e.pid = atoi(f[4]); e.evidence = atoi(f[5]); e.from_finding = atoi(f[6]);
			dr_pct_dec(f[7], e.text, sizeof e.text); dr_pct_dec(f[8], e.user, sizeof e.user); dr_pct_dec(f[9], e.ip, sizeof e.ip); dr_pct_dec(f[10], e.unit, sizeof e.unit); dr_pct_dec(f[11], e.note, sizeof e.note);
			if (e.sev < 0 || e.sev > DR_SEV_CRIT) e.sev = 0;
			tl_add(t, &e);
		}
		if (!nl) break;
		l = nl + 1;
	}
	free(s);
	return t->n;
}

void tl_from_line(const ILine *l, TEvent *e)
{
	memset(e, 0, sizeof *e);
	e->ts = l->ts; e->src = l->src; e->ev = l->ev;
	IEvent ie;
	const char *body = l->text, *colon = strstr(l->text, ": ");
	if (colon && colon - l->text < 60) body = colon + 2;   /* 「程式[PID]: 」之後才是訊息本體 */
	intr_classify(l->unit, body, &ie);
	snprintf(e->user, sizeof e->user, "%s", ie.user);
	snprintf(e->ip, sizeof e->ip, "%s", ie.ip);
	snprintf(e->unit, sizeof e->unit, "%s", l->unit);
	/* 來自行程的 PID：「name[123]:」 */
	const char *b = strchr(l->text, '[');
	if (b && b - l->text < 50 && isdigit((unsigned char)b[1])) e->pid = atoi(b + 1);
	e->sev = l->ev >= 0 ? intr_ev_sev(l->ev, (l->evmask & 0x4000) != 0 || ie.root) : (l->level == 0 ? DR_SEV_LOW : DR_SEV_INFO);
	snprintf(e->text, sizeof e->text, "%.310s", l->text);
}

void tl_from_finding(const IFind *f, TEvent *e)
{
	memset(e, 0, sizeof *e);
	e->ts = f->when ? f->when : time(NULL);
	e->sev = f->sev; e->ev = -1; e->from_finding = 1; e->pid = f->pid;
	snprintf(e->text, sizeof e->text, "[%s] %.300s", _("入侵檢查"), f->title);
	snprintf(e->user, sizeof e->user, "%s", f->user);
	snprintf(e->ip, sizeof e->ip, "%s", f->ip);
}

typedef struct { TEvent e; int score; } Cand;
static int cmp_cand(const void *a, const void *b)
{
	const Cand *x = a, *y = b;
	if (x->score != y->score) return y->score - x->score;
	return x->e.ts < y->e.ts ? -1 : x->e.ts > y->e.ts;
}

int tl_suggest(IView *v, const TEvent *an, int window_s, TEvent *out, int max, int *score_out)
{
	if (window_s <= 0) window_s = 600;
	long i0 = intr_view_raw_find(v, an->ts - window_s), i1 = intr_view_raw_find(v, an->ts + window_s + 1);
	if (i1 - i0 > 400000) i1 = i0 + 400000;
	Cand *c = NULL;
	int nc = 0, cap = 0;
	for (long i = i0; i < i1; i++) {
		ILine l;
		if (intr_view_raw(v, i, &l)) continue;
		if (!(l.evmask & EV_ALL)) continue;   /* 只看安全事件 */
		TEvent e;
		tl_from_line(&l, &e);
		if (e.ts == an->ts && !strcmp(e.text, an->text)) continue;
		int score = 1;
		if (an->user[0] && !strcmp(an->user, e.user)) score += 4;
		if (an->ip[0] && !strcmp(an->ip, e.ip)) score += 4;
		if (an->pid && an->pid == e.pid) score += 3;
		if (an->unit[0] && !strcmp(an->unit, e.unit)) score += 1;
		long dt = (long)e.ts - (long)an->ts;
		if (dt < 0) dt = -dt;
		if (dt < 60) score += 2; else if (dt < 180) score += 1;
		if (e.sev >= DR_SEV_MED) score += 1;
		if (nc == cap) { cap = cap ? cap * 2 : 64; c = realloc(c, (size_t)cap * sizeof *c); }
		c[nc].e = e; c[nc].score = score; nc++;
	}
	/* 第二輪（間接關聯）：跟「已經直接關聯」的事件共用同一個來源位址或使用者的，也加分——
	 * 例如錨點只知道使用者，但那個使用者是從某個 IP 登入的，同一個 IP 之前的暴力破解也要抓出來 */
	char ips[16][64], users[16][48];
	int nip = 0, nus = 0;
	for (int i = 0; i < nc; i++) {
		if (c[i].score < 5) continue;
		if (c[i].e.ip[0] && nip < 16) { int dup = 0; for (int k = 0; k < nip; k++) if (!strcmp(ips[k], c[i].e.ip)) dup = 1; if (!dup) snprintf(ips[nip++], 64, "%s", c[i].e.ip); }
		if (c[i].e.user[0] && strcmp(c[i].e.user, "root") && nus < 16) { int dup = 0; for (int k = 0; k < nus; k++) if (!strcmp(users[k], c[i].e.user)) dup = 1; if (!dup) snprintf(users[nus++], 48, "%s", c[i].e.user); }
	}
	for (int i = 0; i < nc; i++) {
		if (c[i].score >= 5 && c[i].e.ip[0] == 0) continue;
		int bonus = 0;
		for (int k = 0; k < nip; k++) if (c[i].e.ip[0] && !strcmp(c[i].e.ip, ips[k])) bonus = 3;
		for (int k = 0; k < nus && !bonus; k++) if (c[i].e.user[0] && !strcmp(c[i].e.user, users[k]) && !(an->user[0] && !strcmp(an->user, users[k]))) bonus = 2;
		if (c[i].score < 5) c[i].score += bonus;
	}
	/* 沒有任何關聯、只是剛好在附近的事件，只保留比較重要的 */
	int w = 0;
	for (int i = 0; i < nc; i++) { if (c[i].score <= 2 && c[i].e.sev < DR_SEV_LOW) continue; c[w++] = c[i]; }
	nc = w;
	qsort(c, (size_t)nc, sizeof *c, cmp_cand);
	int n = nc < max ? nc : max;
	for (int i = 0; i < n; i++) { out[i] = c[i].e; if (score_out) score_out[i] = c[i].score; }
	free(c);
	return n;
}

void tl_narrative(const Timeline *t, char *out, size_t n)
{
	out[0] = 0;
	if (!t->n) { snprintf(out, n, "%s", _("時間線還是空的：在日誌上按右鍵「加入時間線」，或在入侵檢查的發現上按「加入時間線」。")); return; }
	/* 從第一個比較嚴重的（或標為證據的）事件說起 */
	int first = 0;
	for (int i = 0; i < t->n; i++) if (t->v[i].sev >= DR_SEV_MED || t->v[i].evidence) { first = i; break; }
	char ts[40];
	struct tm tm;
	time_t a = t->v[first].ts, z = t->v[t->n - 1].ts;
	localtime_r(&a, &tm);
	strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
	size_t o = (size_t)snprintf(out, n, _("可能的開始：%s — %.120s\n"), ts, t->v[first].text);
	int shown = 0;
	for (int i = first + 1; i < t->n && shown < 6 && o + 200 < n; i++) {
		struct tm t2;
		time_t b = t->v[i].ts;
		localtime_r(&b, &t2);
		strftime(ts, sizeof ts, "%H:%M:%S", &t2);
		long gap = (long)(b - a);
		o += (size_t)snprintf(out + o, n - o, _("%s（%ld 分鐘後）— %.100s\n"), ts, gap / 60, t->v[i].text);
		shown++;
	}
	localtime_r(&z, &tm);
	strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
	snprintf(out + o, n - o, _("共 %d 個事件，最後一個在 %s；跨越 %ld 分鐘。"), t->n, ts, (long)(z - t->v[0].ts) / 60);
}
