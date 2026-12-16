/* SPDX-License-Identifier: GPL-3.0-or-later */
/* intrusion.c — 入侵檢查的總指揮：依序跑各類檢查、套用「標為正常」、算結論與等級、輸出文字與 JSON、
 * 序列化（管理員那一份與「上次結果」）、併進安全總覽、產生通知
 *
 * 結論永遠只有三種：「沒有發現已知的入侵跡象」「發現 N 項可疑跡象」「發現強烈的入侵跡象」。
 * 不說「確定沒有被入侵」——本機上的檢查無法排除高明的入侵。 */
#include "intr.h"
#include <ctype.h>
#include <time.h>

void intr_opts_default(IOpts *o)
{
	memset(o, 0, sizeof *o);
	o->days = 0;   /* 0＝用設定頁的值（預設 7 天） */
}

void intr_result_free(IResult *r) { intr_finds_free(&r->f); memset(r, 0, sizeof *r); }

static int sev_rank(int s) { return s; }
static int cmp_find(const void *a, const void *b)
{
	const IFind *x = a, *y = b;
	if (x->acked != y->acked) return x->acked - y->acked;
	if (x->sev != y->sev) return sev_rank(y->sev) - sev_rank(x->sev);
	if (x->conf != y->conf) return y->conf - x->conf;
	if (x->cat != y->cat) return x->cat - y->cat;
	return strcmp(x->id, y->id);
}

void intr_summarize(IResult *r)
{
	r->n_crit = r->n_high = r->n_med = r->n_low = r->n_info = r->n_acked = 0;
	for (int i = 0; i < r->f.n; i++) {
		const IFind *f = &r->f.v[i];
		if (f->acked) { r->n_acked++; continue; }
		switch (f->sev) {
		case DR_SEV_CRIT: r->n_crit++; break;
		case DR_SEV_HIGH: r->n_high++; break;
		case DR_SEV_MED: r->n_med++; break;
		case DR_SEV_LOW: r->n_low++; break;
		default: r->n_info++;
		}
	}
	int hi = r->n_crit + r->n_high, total = hi + r->n_med + r->n_low;
	if (r->n_crit > 0 || r->n_high >= 3) r->verdict = IV_STRONG;
	else if (total > 0) r->verdict = IV_SUSPECT;
	else r->verdict = IV_NONE;
	if (r->verdict == IV_NONE) snprintf(r->headline, sizeof r->headline, "%s", _("沒有發現已知的入侵跡象"));
	else if (r->verdict == IV_STRONG) snprintf(r->headline, sizeof r->headline, "%s", _("發現強烈的入侵跡象，建議立刻處置"));
	else snprintf(r->headline, sizeof r->headline, _("發現 %d 項可疑跡象（高 %d、中 %d、低 %d）"), total, hi, r->n_med, r->n_low);
}

int intr_exit_code(const IResult *r)
{
	if (r->n_crit + r->n_high > 0) return 2;
	if (r->n_med + r->n_low > 0) return 1;
	return 0;
}

static double now_cpu(void)
{
	struct timespec t;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}
static double now_wall(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

int intr_scan(IResult *r, const IOpts *o_in)
{
	IOpts o = *o_in;
	memset(r, 0, sizeof *r);
	if (o.days <= 0) {
		/* 設定頁的「近期天數」（存在主機醫生自己的資料夾）；沒設就 7 天 */
		const char *d = dr_dir();
		char v[16] = "";
		if (d) dr_state_get(d, "intr.days", v, sizeof v);
		o.days = v[0] && atoi(v) > 0 && atoi(v) <= 365 ? atoi(v) : 7;
	}
	r->deep = o.deep; r->light = o.light; r->admin_part = o.admin;
	r->ts = o.now ? o.now : time(NULL);
	/* 預設唯讀、低優先權：這項檢查不該拖慢使用者正在做的事 */
	intr_lowprio_self();
	double w0 = now_wall(), c0 = now_cpu();
	ICtx c = { .o = &o, .out = &r->f, .now = r->ts, .dir = dr_dir() };
	c.pkg = intr_pkg_open(o.cancel);
	snprintf(r->pkgtool, sizeof r->pkgtool, "%s", intr_pkg_kind(c.pkg) == 1 ? "dpkg" : intr_pkg_kind(c.pkg) == 2 ? "rpm" : "-");
	if (o.progress) *o.progress = 0;
	static void (*const fn[IC_N])(ICtx *) = { intr_check_integrity, intr_check_persist, intr_check_procs, intr_check_net, intr_check_kernel, intr_check_fs };
	/* 順序：快的先做（持久化、行程、網路、核心、檔案系統），最重的完整性放最後；進度條的權重也照這個比例 */
	static const int order[IC_N] = { IC_PERSIST, IC_PROC, IC_NET, IC_KERNEL, IC_FS, IC_INTEG };
	static const int w_deep[IC_N] = { 60, 6, 6, 3, 15, 10 }, w_norm[IC_N] = { 20, 10, 10, 5, 25, 30 };
	int lo = 0;
	for (int oi = 0; oi < IC_N; oi++) {
		int cat = order[oi];
		int wt = (o.deep ? w_deep : w_norm)[cat];
		if (o.cancel && *o.cancel) break;
		if (o.stage) *o.stage = cat;
		if ((o.light) && cat == IC_INTEG) { r->skipped[cat] = 1; snprintf(r->skipped_why[cat], sizeof r->skipped_why[cat], "%s", _("輕量檢查不驗證系統檔案（比較耗磁碟）；要驗證請按「完整檢查」")); lo += wt; continue; }
		c.prog_lo = lo; c.prog_hi = lo + wt;
		c.skipped = 0; c.skip_why[0] = 0;
		int before = r->f.n;
		fn[cat](&c);
		for (int i = before; i < r->f.n; i++) r->f.v[i].cat = r->f.v[i].cat;   /* 各類自己填 cat */
		r->ran[cat] = 1;
		if (c.skipped) { r->skipped[cat] += c.skipped; snprintf(r->skipped_why[cat], sizeof r->skipped_why[cat], "%s", c.skip_why); }
		lo += wt;
		if (o.progress) *o.progress = lo > 99 ? 99 : lo;
	}
	if (o.stage) *o.stage = -1;
	r->bytes_hashed_mb = c.mbhashed;
	r->nproc = c.nproc; r->nfiles = c.nfiles;
	intr_procs_cleanup();
	intr_pkg_close(c.pkg);
	/* 去除重複（同一個 key 只留一個）、標為正常、排序 */
	int w = 0;
	for (int i = 0; i < r->f.n; i++) {
		int dup = 0;
		for (int j = 0; j < w; j++) if (!strcmp(r->f.v[j].key, r->f.v[i].key) && r->f.v[i].key[0]) { dup = 1; break; }
		if (dup) continue;
		if (w != i) r->f.v[w] = r->f.v[i];
		r->f.v[w].acked = r->f.v[w].key[0] && r->f.v[w].sev > DR_SEV_INFO && intr_ack_has(r->f.v[w].key);
		w++;
	}
	r->f.n = w;
	for (int i = 0; i < r->f.n; i++) { IFind *x = &r->f.v[i]; intr_utf8_fix(x->title); intr_utf8_fix(x->why); intr_utf8_fix(x->evidence); intr_utf8_fix(x->advice); intr_utf8_fix(x->fp); intr_utf8_fix(x->subject); intr_utf8_fix(x->key); }
	for (int i = 0; i < r->f.n; i++) if (!r->f.v[i].when && r->f.v[i].ip[0]) r->f.v[i].when = r->ts;   /* 連線類的發現：帶去封包分析器時用檢查的時間 */
	if (r->f.n) qsort(r->f.v, (size_t)r->f.n, sizeof *r->f.v, cmp_find);
	intr_summarize(r);
	r->secs = now_wall() - w0;
	r->cpu_secs = now_cpu() - c0;
	if (o.progress) *o.progress = 100;
	return (o.cancel && *o.cancel) ? 1 : 0;
}

/* ---------------------------------------------------------------- 文字輸出 */

static const char *sev_label(int s)
{
	switch (s) { case DR_SEV_CRIT: return _("嚴重"); case DR_SEV_HIGH: return _("高"); case DR_SEV_MED: return _("中"); case DR_SEV_LOW: return _("低"); }
	return _("資訊");
}

static void anon_or(const char *in, char *out, size_t n, int anon)
{
	if (anon) dr_anonymize(in, out, n); else snprintf(out, n, "%s", in);
}

void intr_print_text(const IResult *r, FILE *f, int brief, int anon)
{
	fprintf(f, "%s\n", r->headline);
	if (brief) {
		fprintf(f, _("高（含嚴重）%d、中 %d、低 %d；已標為正常 %d\n"), r->n_crit + r->n_high, r->n_med, r->n_low, r->n_acked);
		int shown = 0;
		for (int i = 0; i < r->f.n && shown < 5; i++) {
			const IFind *x = &r->f.v[i];
			if (x->acked || x->sev <= DR_SEV_LOW) continue;
			char t[400];
			anon_or(x->title, t, sizeof t, anon);
			fprintf(f, "- [%s] %s\n", sev_label(x->sev), t);
			shown++;
		}
		fprintf(f, "%s\n", intr_caveat());
		return;
	}
	fprintf(f, _("檢查範圍：%s；%d 個行程、約 %d 個檔案；耗時 %.1f 秒（處理器 %.1f 秒）\n"), r->deep ? _("完整") : r->light ? _("輕量") : _("標準"), r->nproc, r->nfiles, r->secs, r->cpu_secs);
	for (int c = 0; c < IC_N; c++) if (r->skipped[c]) fprintf(f, _("略過／不完整：%s — %s\n"), intr_cat_name(c), r->skipped_why[c]);
	for (int sv = DR_SEV_CRIT; sv >= DR_SEV_INFO; sv--) {
		for (int i = 0; i < r->f.n; i++) {
			const IFind *x = &r->f.v[i];
			if (x->sev != sv || x->acked) continue;
			char t[400], e[900];
			anon_or(x->title, t, sizeof t, anon);
			anon_or(x->evidence, e, sizeof e, anon);
			fprintf(f, "\n[%s｜%s｜%s %d%%] %s\n", sev_label(x->sev), intr_cat_name(x->cat), _("可信度"), x->conf, t);
			if (x->why[0]) fprintf(f, "  %s：%s\n", _("為什麼重要"), x->why);
			if (e[0]) { fprintf(f, "  %s：\n", _("證據")); for (const char *l = e; *l; ) { const char *nl = strchr(l, '\n'); int len = nl ? (int)(nl - l) : (int)strlen(l); fprintf(f, "    %.*s\n", len, l); l = nl ? nl + 1 : l + len; } }
			if (x->advice[0]) fprintf(f, "  %s：%s\n", _("建議"), x->advice);
			if (x->fp[0]) fprintf(f, "  %s：%s\n", _("可能的誤報"), x->fp);
		}
	}
	if (r->n_acked) fprintf(f, _("\n（另有 %d 項已被你標為正常，沒有列出。）\n"), r->n_acked);
	fprintf(f, "\n%s\n", intr_caveat());
}

static void jstr(FILE *f, const char *s)
{
	fputc('"', f);
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;
		if (c == '"' || c == '\\') { fputc('\\', f); fputc(c, f); }
		else if (c == '\n') fputs("\\n", f);
		else if (c < 0x20) fprintf(f, "\\u%04x", c);
		else fputc(c, f);
	}
	fputc('"', f);
}

void intr_print_json(const IResult *r, FILE *f, int anon)
{
	static const char *vn[] = { "none", "suspect", "strong" };
	fprintf(f, "{\"verdict\":\"%s\",\"headline\":", vn[r->verdict]);
	jstr(f, r->headline);
	fprintf(f, ",\"counts\":{\"critical\":%d,\"high\":%d,\"medium\":%d,\"low\":%d,\"info\":%d,\"acknowledged\":%d},\"exit_code\":%d,\"scope\":\"%s\",\"seconds\":%.2f,\"cpu_seconds\":%.2f,\"processes\":%d,\"files\":%d,\"hashed_mb\":%d,\"package_tool\":\"%s\",\"caveat\":",
	        r->n_crit, r->n_high, r->n_med, r->n_low, r->n_info, r->n_acked, intr_exit_code(r), r->deep ? "deep" : r->light ? "light" : "standard", r->secs, r->cpu_secs, r->nproc, r->nfiles, r->bytes_hashed_mb, r->pkgtool);
	jstr(f, intr_caveat());
	fprintf(f, ",\"skipped\":[");
	int first = 1;
	for (int c = 0; c < IC_N; c++) if (r->skipped[c]) { fprintf(f, "%s{\"category\":\"%d\",\"name\":", first ? "" : ",", c); jstr(f, intr_cat_name(c)); fprintf(f, ",\"reason\":"); jstr(f, r->skipped_why[c]); fputc('}', f); first = 0; }
	fprintf(f, "],\"findings\":[");
	static const char *sn[] = { "info", "low", "medium", "high", "critical" };
	for (int i = 0; i < r->f.n; i++) {
		const IFind *x = &r->f.v[i];
		char b[900];
		fprintf(f, "%s{\"id\":", i ? "," : ""); jstr(f, x->id);
		fprintf(f, ",\"category\":"); jstr(f, intr_cat_name(x->cat));
		fprintf(f, ",\"severity\":\"%s\",\"confidence\":%d,\"acknowledged\":%s,\"title\":", sn[x->sev], x->conf, x->acked ? "true" : "false");
		anon_or(x->title, b, sizeof b, anon); jstr(f, b);
		fprintf(f, ",\"why\":"); jstr(f, x->why);
		fprintf(f, ",\"evidence\":"); anon_or(x->evidence, b, sizeof b, anon); jstr(f, b);
		fprintf(f, ",\"advice\":"); jstr(f, x->advice);
		fprintf(f, ",\"false_positive_note\":"); jstr(f, x->fp);
		fprintf(f, ",\"duplicate_of\":"); jstr(f, x->dup_of);
		fprintf(f, ",\"key\":"); jstr(f, x->key);
		fprintf(f, ",\"time\":%ld,\"pid\":%d}", (long)x->when, x->pid);
	}
	fprintf(f, "]}\n");
}

/* ---------------------------------------------------------------- 序列化（管理員那一份、上次結果） */

static void put_f(FILE *f, const char *s)
{
	char b[2200];
	dr_pct_enc(s, b, sizeof b);
	fputs(b, f);
}

void intr_print_serial(const IResult *r, FILE *f)
{
	fprintf(f, "M\t%ld\t%d\t%d\t%d\t%d\t%d\t%d\t%.2f\t%.2f\t%d\t%s\n", (long)r->ts, r->deep, r->light, r->admin_part, r->nproc, r->nfiles, r->bytes_hashed_mb, r->secs, r->cpu_secs, r->verdict, r->pkgtool);
	for (int c = 0; c < IC_N; c++) {
		fprintf(f, "S\t%d\t%d\t%d\t", c, r->ran[c], r->skipped[c]);
		put_f(f, r->skipped_why[c]);
		fputc('\n', f);
	}
	for (int i = 0; i < r->f.n; i++) {
		const IFind *x = &r->f.v[i];
		fprintf(f, "F\t%d\t%d\t%d\t%ld\t%d\t%d\t", x->cat, x->sev, x->conf, (long)x->when, x->pid, x->acked);
		put_f(f, x->id); fputc('\t', f); put_f(f, x->dup_of); fputc('\t', f); put_f(f, x->key); fputc('\t', f); put_f(f, x->subject); fputc('\t', f);
		put_f(f, x->title); fputc('\t', f); put_f(f, x->why); fputc('\t', f); put_f(f, x->evidence); fputc('\t', f); put_f(f, x->advice); fputc('\t', f);
		put_f(f, x->fp); fputc('\t', f); put_f(f, x->user); fputc('\t', f); put_f(f, x->ip); fputc('\n', f);
	}
	fprintf(f, "done\t1\n");
}

int intr_result_parse(IResult *r, const char *text)
{
	int ok = 0;
	for (const char *l = text; *l; ) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		char *line = strndup(l, len);
		l = nl ? nl + 1 : l + len;
		if (!strncmp(line, "F\t", 2)) {
			char *fld[20];
			int k = 0;
			char *p = line + 2;
			while (k < 17) { fld[k++] = p; char *t = strchr(p, '\t'); if (!t) break; *t = 0; p = t + 1; }
			if (k == 17) {
				IFind *x = intr_add(&r->f, "x", atoi(fld[0]), atoi(fld[1]), atoi(fld[2]));
				x->when = atol(fld[3]); x->pid = atoi(fld[4]); x->acked = atoi(fld[5]);
				dr_pct_dec(fld[6], x->id, sizeof x->id); dr_pct_dec(fld[7], x->dup_of, sizeof x->dup_of); dr_pct_dec(fld[8], x->key, sizeof x->key); dr_pct_dec(fld[9], x->subject, sizeof x->subject);
				dr_pct_dec(fld[10], x->title, sizeof x->title); dr_pct_dec(fld[11], x->why, sizeof x->why); dr_pct_dec(fld[12], x->evidence, sizeof x->evidence); dr_pct_dec(fld[13], x->advice, sizeof x->advice);
				dr_pct_dec(fld[14], x->fp, sizeof x->fp); dr_pct_dec(fld[15], x->user, sizeof x->user); dr_pct_dec(fld[16], x->ip, sizeof x->ip);
				/* 最後一欄（ip）後面可能還有東西；fld[17] 不會有 */
				if (x->cat < 0 || x->cat >= IC_N) x->cat = IC_FS;
				if (x->sev < DR_SEV_INFO || x->sev > DR_SEV_CRIT) x->sev = DR_SEV_INFO;
			}
		} else if (!strncmp(line, "M\t", 2)) {
			long ts; int deep, light, adm, np, nf, mb, v; double secs, cpu; char tool[16] = "";
			if (sscanf(line + 2, "%ld %d %d %d %d %d %d %lf %lf %d %15s", &ts, &deep, &light, &adm, &np, &nf, &mb, &secs, &cpu, &v, tool) >= 10) {
				if (!r->ts) r->ts = ts;
				r->deep = deep; r->light = light; r->admin_part = adm || r->admin_part; r->nproc = np; r->nfiles = nf; r->bytes_hashed_mb = mb; r->secs = secs; r->cpu_secs = cpu;
				if (tool[0]) snprintf(r->pkgtool, sizeof r->pkgtool, "%s", tool);
			}
		} else if (!strncmp(line, "S\t", 2)) {
			int c, ran, sk;
			char why[200] = "";
			char *t = line + 2;
			if (sscanf(t, "%d %d %d", &c, &ran, &sk) == 3 && c >= 0 && c < IC_N) {
				r->ran[c] = ran || r->ran[c]; r->skipped[c] = sk;
				char *tab = t;
				for (int i = 0; i < 3 && tab; i++) tab = strchr(tab, '\t') ? strchr(tab, '\t') + 1 : NULL;
				if (tab) { dr_pct_dec(tab, why, sizeof why); snprintf(r->skipped_why[c], sizeof r->skipped_why[c], "%s", why); }
			}
		} else if (!strncmp(line, "done\t", 5)) ok = 1;
		free(line);
	}
	return ok ? 0 : -1;
}

/* 把管理員那一份的發現併進一般的結果：同一個 key 以管理員那份為準（它看得比較完整） */
static void merge_admin(IResult *r, IResult *adm)
{
	for (int i = 0; i < adm->f.n; i++) {
		IFind *a = &adm->f.v[i];
		int found = -1;
		for (int j = 0; j < r->f.n; j++) if (a->key[0] && !strcmp(r->f.v[j].key, a->key)) { found = j; break; }
		a->acked = a->key[0] && a->sev > DR_SEV_INFO && intr_ack_has(a->key);
		if (found >= 0) r->f.v[found] = *a;
		else { IFind *x = intr_add(&r->f, a->id, a->cat, a->sev, a->conf); *x = *a; }
	}
	for (int c = 0; c < IC_N; c++) { if (adm->ran[c]) { r->skipped[c] = adm->skipped[c]; snprintf(r->skipped_why[c], sizeof r->skipped_why[c], "%s", adm->skipped_why[c]); } }
	r->admin_part = 1;
	qsort(r->f.v, (size_t)r->f.n, sizeof *r->f.v, cmp_find);
	intr_summarize(r);
}

int intr_admin_run_scan(IResult *r, const IOpts *o)
{
	const char *override = getenv("POMELO_DOCTOR_INTR_ADMIN");   /* 測試用：整條指令（sh -c） */
	char *out;
	char args[64] = "scan";
	if (o && o->deep) snprintf(args, sizeof args, "scan-deep");
	if (override && *override) {
		const char *av[] = { "sh", "-c", override, NULL };
		out = intr_run(av, 600000, o ? o->cancel : NULL, 1);
	} else {
		const char *av[] = { "pkexec", "/usr/libexec/pomelo/pomelo-doctor-intr-admin", args, NULL };
		out = intr_run(av, 900000, o ? o->cancel : NULL, 0);
	}
	if (!out) return -1;
	IResult adm;
	memset(&adm, 0, sizeof adm);
	int rc = intr_result_parse(&adm, out);
	free(out);
	if (rc == 0) merge_admin(r, &adm);
	intr_result_free(&adm);
	return rc;
}

int intr_save_last(const IResult *r)
{
	const char *d = dr_dir();
	if (!d) return -1;
	char p[700], tmp[720];
	snprintf(p, sizeof p, "%s/intr-last.tsv", d);
	snprintf(tmp, sizeof tmp, "%s.tmp.%d", p, (int)getpid());
	FILE *f = fopen(tmp, "w");
	if (!f) return -1;
	intr_print_serial(r, f);
	fclose(f);
	return rename(tmp, p);
}
int intr_load_last(IResult *r)
{
	const char *d = dr_dir();
	memset(r, 0, sizeof *r);
	if (!d) return -1;
	char p[700];
	snprintf(p, sizeof p, "%s/intr-last.tsv", d);
	char *t = intr_slurp_max(p, 16u << 20, NULL);
	if (!t) return -1;
	int rc = intr_result_parse(r, t);
	free(t);
	if (rc) { intr_result_free(r); return -1; }
	for (int i = 0; i < r->f.n; i++) r->f.v[i].acked = r->f.v[i].key[0] && r->f.v[i].sev > DR_SEV_INFO && intr_ack_has(r->f.v[i].key);
	intr_summarize(r);
	return 0;
}

/* ---------------------------------------------------------------- 整合 */

int intr_merge_into_sec(DrFindings *sec, const IResult *r)
{
	int added = 0;
	for (int i = 0; i < r->f.n; i++) {
		const IFind *x = &r->f.v[i];
		if (x->acked || x->sev < DR_SEV_HIGH) continue;
		int dup = 0;
		for (int j = 0; j < sec->n; j++) {
			if (x->dup_of[0] && !strcmp(sec->f[j].id, x->dup_of)) dup = 1;
			if (!strcmp(sec->f[j].id, x->id) && !strncmp(sec->f[j].title, x->title, sizeof sec->f[j].title - 1)) dup = 1;
		}
		if (dup) continue;
		if (sec->n == sec->cap) { sec->cap = sec->cap ? sec->cap * 2 : 16; sec->f = realloc(sec->f, (size_t)sec->cap * sizeof *sec->f); }
		DrFinding *f = &sec->f[sec->n++];
		memset(f, 0, sizeof *f);
		snprintf(f->id, sizeof f->id, "%.31s", x->id);
		f->sev = x->sev; f->conf = x->conf;
		snprintf(f->title, sizeof f->title, "%s", x->title);
		snprintf(f->evidence, sizeof f->evidence, "%.470s", x->evidence);
		snprintf(f->advice, sizeof f->advice, "%.310s", x->advice);
		snprintf(f->why, sizeof f->why, "%s", x->why);
		snprintf(f->fix, sizeof f->fix, "%s", "@intrusion");   /* 介面把這個動作對應成「開啟入侵檢查頁」 */
		snprintf(f->fix_label, sizeof f->fix_label, "%s", _("查看入侵檢查"));
		added++;
	}
	return added;
}

/* 安全總覽用：載入上一次的入侵檢查結果，把高嚴重度的併進待辦清單（沒有結果就什麼都不做） */
int intr_merge_last(DrFindings *sec)
{
	IResult r;
	if (intr_load_last(&r)) return 0;
	int n = intr_merge_into_sec(sec, &r);
	intr_result_free(&r);
	return n;
}

int intr_alerts(const IResult *r, DrAlert *out, int max)
{
	int n = 0;
	for (int i = 0; i < r->f.n && n < max; i++) {
		const IFind *x = &r->f.v[i];
		if (x->acked || x->sev < DR_SEV_HIGH) continue;
		DrAlert *a = &out[n++];
		memset(a, 0, sizeof *a);
		char h[65];
		intr_str_sha256(x->key[0] ? x->key : x->title, h);
		snprintf(a->key, sizeof a->key, "intr.%.12s", h);
		snprintf(a->title, sizeof a->title, "%s", _("入侵檢查：發現可疑跡象"));
		snprintf(a->body, sizeof a->body, "%.300s", x->title);
		snprintf(a->page, sizeof a->page, "%s", "intrusion");
	}
	return n;
}
