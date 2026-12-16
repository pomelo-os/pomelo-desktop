/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ext_report.c — 稽核紀錄、掃描歷史、修復前後比較、報告（文字／JSON／HTML）
 *
 * 稽核紀錄（本機，不上傳，程式內沒有關閉的開關）：每次執行（含被拒絕的）一行 TSV，保留天數只能延長（至少 365）。
 * 歷史：customers/<名稱>/history/<時間>.tsv；比較只比兩次都跑過的模組與兩次都掃過的目標。 */
#include "ext.h"
#include <ctype.h>
#include <fcntl.h>
#include <pwd.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

/* ---------------------------------------------------------------- 稽核紀錄 */
int ext_audit_path(const char *customer, char *out, size_t n)
{
	if (customer && *customer) { char d[600]; if (ext_cust_dir(customer, d, sizeof d)) return -1; ns_mkdir_p(d); snprintf(out, n, "%s/audit.log", d); }
	else snprintf(out, n, "%s/ext-audit.log", ns_data_dir());
	return 0;
}
static void sanitize(char *s) { for (; *s; s++) if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' '; }
static void audit_prune(const char *path, int keep_days)
{
	size_t n;
	char *t = ns_read_file(path, &n);
	if (!t) return;
	time_t cut = time(NULL) - (time_t)keep_days * 86400;
	char *out = malloc(n + 1);
	size_t o = 0;
	int dropped = 0;
	if (out) {
		for (char *ln = strtok(t, "\n"); ln; ln = strtok(NULL, "\n")) {
			long ts = atol(ln);
			if (ts > 0 && ts < cut) { dropped++; continue; }
			size_t l = strlen(ln);
			memcpy(out + o, ln, l); o += l; out[o++] = '\n';
		}
		if (dropped) ns_atomic_write(path, out, o);
		free(out);
	}
	free(t);
}
int ext_audit(const char *customer, const char *kind, const ExtScope *s, const ExtResult *R, const char *how)
{
	char line[4000], user[64] = "?", tg[800] = "", ah[80] = "";
	struct passwd *pw = getpwuid(getuid());
	if (pw) ns_cpy(user, sizeof user, pw->pw_name);
	for (int i = 0; i < R->ntarget; i++) { if (i) strncat(tg, ",", sizeof tg - strlen(tg) - 1); strncat(tg, R->target[i], sizeof tg - strlen(tg) - 1); }
	{	/* 授權資料雜湊 */
		char b[500];
		snprintf(b, sizeof b, "%s|%s|%s|%s", s->customer, s->auth_by, s->auth_date, s->valid_until);
		uint8_t d[32];
		ns_hash(NSH_SHA256, (const uint8_t *)b, strlen(b), d);
		for (int i = 0; i < 8; i++) sprintf(ah + 2 * i, "%02x", d[i]);
	}
	snprintf(line, sizeof line, "%ld\t%s\t%s\t%s\ttargets=%s\tscope_sha256=%s\tauth_sha256_8=%s\tmodules=%s\trate=%d\tconc=%d\tauthorized_by_action=%s\tverification=%s\tconn=%ld\tdns=%ld\thttp=%ld\tdenied=%d\tinterrupted=%d\tfindings=%d",
	         (long)(R->t0 ? R->t0 : time(NULL)), user, customer && *customer ? customer : "-", kind, tg, s->hash, ah, R->modules, R->rate, R->conc, how ? how : "-", R->verif[0] ? R->verif : "-",
	         R->n_conn, R->n_dns, R->n_http, R->denied, R->interrupted, R->n);
	sanitize(line);
	strcat(line, "\n");
	ExtSettings st;
	ext_settings_load(&st);
	char p[700];
	int rc = -1;
	for (int pass = 0; pass < 2; pass++) {
		if (pass == 0) ext_audit_path(NULL, p, sizeof p);
		else if (customer && *customer) { if (ext_audit_path(customer, p, sizeof p)) continue; }
		else break;
		int fd = open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
		if (fd < 0) continue;
		if (write(fd, line, strlen(line)) > 0) rc = 0;
		close(fd);
		audit_prune(p, st.audit_keep_days);
	}
	return rc;
}

/* ---------------------------------------------------------------- 歷史 */
int ext_hist_save(const char *customer, const ExtResult *R, char *path, size_t pn)
{
	char d[700], p[800];
	if (!customer || !*customer) { snprintf(d, sizeof d, "%s/adhoc/history", ns_data_dir()); }
	else { char b[600]; if (ext_cust_dir(customer, b, sizeof b)) return -1; snprintf(d, sizeof d, "%s/history", b); }
	ns_mkdir_p(d);
	struct tm tm;
	time_t t = R->t0 ? R->t0 : time(NULL);
	localtime_r(&t, &tm);
	char ts[32];
	strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", &tm);
	snprintf(p, sizeof p, "%s/%s.tsv", d, ts);
	size_t cap = 4096 + (size_t)R->n * 1500;
	char *b = malloc(cap);
	if (!b) return -1;
	size_t o = 0;
#define W(...) do { if (o < cap) o += (size_t)snprintf(b + o, cap - o, __VA_ARGS__); } while (0)
	char tg[800] = "";
	for (int i = 0; i < R->ntarget; i++) { if (i) strcat(tg, ","); strncat(tg, R->target[i], sizeof tg - strlen(tg) - 1); }
	W("#time\t%ld\n#end\t%ld\n#targets\t%s\n#modules\t%s\n#pass\t%d\n#customer\t%s\n#scope\t%s\n", (long)R->t0, (long)R->t1, tg, R->modules, R->pass, R->customer, R->scope_hash);
	for (int i = 0; i < R->n; i++) {
		const ExtFinding *f = &R->f[i];
		char ti[200], ev[420];
		ns_cpy(ti, sizeof ti, f->title); ns_cpy(ev, sizeof ev, f->evidence);
		sanitize(ti); sanitize(ev);
		W("F\t%s\t%d\t%s\t%s\t%s\t%s\n", f->id, f->sev, f->module, f->endpoint, ti, ev);
	}
#undef W
	int rc = ns_atomic_write(p, b, o);
	free(b);
	if (path) ns_cpy(path, pn, p);
	return rc;
}
static void hist_dir(const char *customer, char *d, size_t n)
{
	if (!customer || !*customer) snprintf(d, n, "%s/adhoc/history", ns_data_dir());
	else { char b[600]; if (ext_cust_dir(customer, b, sizeof b)) { d[0] = 0; return; } snprintf(d, n, "%s/history", b); }
}
int ext_hist_list(const char *customer, char names[][64], int max)
{
	char d[700];
	hist_dir(customer, d, sizeof d);
	if (!d[0]) return 0;
	DIR *dp = opendir(d);
	if (!dp) return 0;
	int n = 0;
	struct dirent *de;
	while ((de = readdir(dp)) && n < max) { size_t l = strlen(de->d_name); if (l > 4 && l < 60 && !strcmp(de->d_name + l - 4, ".tsv")) ns_cpy(names[n++], 64, de->d_name); }
	closedir(dp);
	for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++) if (strcmp(names[i], names[j]) < 0) { char t[64]; memcpy(t, names[i], 64); memcpy(names[i], names[j], 64); memcpy(names[j], t, 64); }
	return n;
}
int ext_hist_load(const char *customer, const char *name, ExtResult *R)
{
	char d[700], p[800];
	hist_dir(customer, d, sizeof d);
	if (!d[0] || strchr(name, '/') || strstr(name, "..")) return -1;
	snprintf(p, sizeof p, "%s/%s", d, name);
	char *t = ns_read_file(p, NULL);
	if (!t) return -1;
	memset(R, 0, sizeof *R);
	for (char *ln = strtok(t, "\n"); ln; ln = strtok(NULL, "\n")) {
		char *f[8];
		int n = 0;
		char *q = ln;
		while (n < 8) { f[n++] = q; char *tab = strchr(q, '\t'); if (!tab) break; *tab = 0; q = tab + 1; }
		if (!strcmp(f[0], "#time") && n > 1) R->t0 = atol(f[1]);
		else if (!strcmp(f[0], "#end") && n > 1) R->t1 = atol(f[1]);
		else if (!strcmp(f[0], "#modules") && n > 1) ns_cpy(R->modules, sizeof R->modules, f[1]);
		else if (!strcmp(f[0], "#customer") && n > 1) ns_cpy(R->customer, sizeof R->customer, f[1]);
		else if (!strcmp(f[0], "#pass") && n > 1) R->pass = atoi(f[1]);
		else if (!strcmp(f[0], "#targets") && n > 1) { char *sv = NULL; for (char *tk = strtok_r(f[1], ",", &sv); tk && R->ntarget < EXT_MAXTGT; tk = strtok_r(NULL, ",", &sv)) ns_cpy(R->target[R->ntarget++], 256, tk); }
		else if (!strcmp(f[0], "F") && n >= 6) {
			ExtFinding *x = er_add(R, f[1], atoi(f[2]), f[3], f[4], f[5]);
			if (x && n > 6) ns_cpy(x->evidence, sizeof x->evidence, f[6]);
		}
	}
	free(t);
	return 0;
}

/* ---------------------------------------------------------------- 比較 */
static int mod_in(const char *list, const char *m)
{
	size_t l = strlen(m);
	for (const char *p = list; *p;) {
		const char *e = strchr(p, ',');
		size_t k = e ? (size_t)(e - p) : strlen(p);
		if (k == l && !strncmp(p, m, l)) return 1;
		if (!e) break;
		p = e + 1;
	}
	return 0;
}
static int tgt_common(const ExtResult *a, const ExtResult *b, const char *endpoint)
{
	for (int i = 0; i < a->ntarget; i++) {
		size_t l = strlen(a->target[i]);
		if (strncmp(endpoint, a->target[i], l) || (endpoint[l] && endpoint[l] != ':' && endpoint[l] != ' ')) continue;
		for (int j = 0; j < b->ntarget; j++) if (!strcmp(a->target[i], b->target[j])) return 1;
	}
	return 0;
}
static int comparable(const ExtResult *a, const ExtResult *b, const ExtFinding *f) { return f->sev > ES_INFO && mod_in(a->modules, f->module) && mod_in(b->modules, f->module) && tgt_common(a, b, f->endpoint); }
static int has_key(const ExtResult *r, const ExtFinding *f) { for (int i = 0; i < r->n; i++) if (!strcmp(r->f[i].id, f->id) && !strcmp(r->f[i].endpoint, f->endpoint)) return 1; return 0; }
int ext_diff(const ExtResult *old, const ExtResult *cur, ExtDiff *d)
{
	memset(d, 0, sizeof *d);
	d->f = calloc((size_t)(old->n + cur->n + 1), sizeof *d->f);
	d->kind = calloc((size_t)(old->n + cur->n + 1), sizeof *d->kind);
	if (!d->f || !d->kind) return -1;
	for (int i = 0; i < cur->n; i++) {
		const ExtFinding *f = &cur->f[i];
		if (!comparable(old, cur, f)) continue;
		d->f[d->n] = *f;
		d->kind[d->n] = has_key(old, f) ? 2 : 0;
		d->kind[d->n] ? d->same++ : d->added++;
		d->n++;
	}
	for (int i = 0; i < old->n; i++) {
		const ExtFinding *f = &old->f[i];
		if (!comparable(old, cur, f) || has_key(cur, f)) continue;
		d->f[d->n] = *f; d->kind[d->n] = 1; d->fixed++; d->n++;
	}
	return 0;
}
void ext_diff_free(ExtDiff *d) { free(d->f); free(d->kind); memset(d, 0, sizeof *d); }
int ext_result_scrub(ExtResult *r, const ExtScope *s)
{
	int dropped = 0, k = 0;
	for (int i = 0; i < r->n; i++) {
		char host[256];
		ns_cpy(host, sizeof host, r->f[i].endpoint);
		host[strcspn(host, ": ")] = 0;
		if (!ext_scope_has(s, host)) { dropped++; if (r->counts[CLAMP_(r->f[i].sev, 1, 5)] > 0) r->counts[CLAMP_(r->f[i].sev, 1, 5)]--; continue; }
		r->f[k++] = r->f[i];
	}
	r->n = k;
	for (int i = 0; i < r->ntarget; i++) if (!ext_scope_has(s, r->target[i])) { memmove(r->target[i], r->target[i + 1], (size_t)(r->ntarget - i - 1) * sizeof r->target[0]); r->ntarget--; i--; }
	return dropped;
}

/* ---------------------------------------------------------------- 報告 */
static void fmt_time(time_t t, char *o, size_t n) { struct tm tm; localtime_r(&t, &tm); strftime(o, n, "%Y-%m-%d %H:%M:%S", &tm); }
int ext_report_text(const ExtResult *R, FILE *f, int color)
{
	const char *c[6] = { "", "\033[90m", "\033[36m", "\033[33m", "\033[31m", "\033[1;31m" }, *z = color ? "\033[0m" : "";
	char t0[40], t1[40];
	fmt_time(R->t0, t0, sizeof t0); fmt_time(R->t1 ? R->t1 : R->t0, t1, sizeof t1);
	fprintf(f, "%s\n", _("pomelo-netscan 外部檢測報告"));
	if (R->customer[0]) fprintf(f, "%s：%s（%s：%s，%s：%s）\n", _("客戶"), R->customer, _("授權人"), R->auth_by, _("授權日期"), R->auth_date);
	fprintf(f, "%s：%s ～ %s\n", _("時間"), t0, t1);
	fprintf(f, "%s：", _("目標"));
	for (int i = 0; i < R->ntarget; i++) fprintf(f, "%s%s", i ? "、" : "", R->target[i]);
	fprintf(f, "\n%s：%s；%s：%d／%d\n", _("模組"), R->modules, _("速率上限（每秒）／每主機並行"), R->rate, R->conc);
	if (R->interrupted) fprintf(f, "%s\n", _("※ 檢測被中途停止，以下只有已完成的部分。"));
	fprintf(f, "%s：%d　%s：%d　%s：%d　%s：%d　%s：%d　%s：%d\n\n", _("嚴重"), R->counts[ES_CRIT], _("高"), R->counts[ES_HIGH], _("中"), R->counts[ES_MED], _("低"), R->counts[ES_LOW], _("資訊"), R->counts[ES_INFO], _("通過"), R->pass);
	for (int i = 0; i < R->n; i++) {
		const ExtFinding *x = &R->f[i];
		fprintf(f, "%s[%s]%s %s  (%s)\n", color ? c[CLAMP_(x->sev, 1, 5)] : "", ext_sev_name(x->sev), z, x->title, x->endpoint);
		if (x->evidence[0]) fprintf(f, "    %s：%s\n", _("證據"), x->evidence);
		if (x->why[0] && x->sev > ES_INFO) fprintf(f, "    %s：%s\n", _("說明"), x->why);
		if (x->how[0] && x->sev > ES_INFO) fprintf(f, "    %s：%s\n", _("建議"), x->how);
	}
	for (int i = 0; i < R->nnote; i++) fprintf(f, "※ %s\n", R->notes[i]);
	fprintf(f, "\n%s：%ld、DNS %ld、HTTP %ld\n", _("送出的 TCP 連線"), R->n_conn, R->n_dns, R->n_http);
	return 0;
}
int ext_report_diff_text(const ExtDiff *d, FILE *f)
{
	fprintf(f, "%s：%d　%s：%d　%s：%d\n", _("新增"), d->added, _("已修復"), d->fixed, _("未變"), d->same);
	for (int i = 0; i < d->n; i++) fprintf(f, "  %s [%s] %s (%s)\n", d->kind[i] == 0 ? _("＋新增") : d->kind[i] == 1 ? _("✓已修復") : _("＝未變"), ext_sev_name(d->f[i].sev), d->f[i].title, d->f[i].endpoint);
	return 0;
}
int ext_report_json(const ExtResult *R, FILE *f)
{
	char t0[40], t1[40];
	fmt_time(R->t0, t0, sizeof t0); fmt_time(R->t1 ? R->t1 : R->t0, t1, sizeof t1);
#define S(k, v) do { fprintf(f, "\"%s\":", k); json_str(f, v); } while (0)
	fprintf(f, "{");
	S("tool", "pomelo-netscan external check"); fprintf(f, ",");
	S("customer", R->customer); fprintf(f, ",");
	S("authorized_by", R->auth_by); fprintf(f, ",");
	S("authorized_date", R->auth_date); fprintf(f, ",");
	S("started", t0); fprintf(f, ",");
	S("finished", t1); fprintf(f, ",");
	S("scope_sha256", R->scope_hash); fprintf(f, ",");
	S("modules", R->modules); fprintf(f, ",");
	S("source_addresses", R->src_addr); fprintf(f, ",");
	fprintf(f, "\"interrupted\":%s,\"rate_per_sec\":%d,\"per_host_concurrency\":%d,", R->interrupted ? "true" : "false", R->rate, R->conc);
	fprintf(f, "\"requests\":{\"tcp_connections\":%ld,\"dns_queries\":%ld,\"http_requests\":%ld},", R->n_conn, R->n_dns, R->n_http);
	fprintf(f, "\"targets\":[");
	for (int i = 0; i < R->ntarget; i++) { if (i) fprintf(f, ","); json_str(f, R->target[i]); }
	fprintf(f, "],\"counts\":{\"critical\":%d,\"high\":%d,\"medium\":%d,\"low\":%d,\"info\":%d,\"pass\":%d},\"findings\":[", R->counts[ES_CRIT], R->counts[ES_HIGH], R->counts[ES_MED], R->counts[ES_LOW], R->counts[ES_INFO], R->pass);
	for (int i = 0; i < R->n; i++) {
		const ExtFinding *x = &R->f[i];
		fprintf(f, "%s{", i ? "," : "");
		S("id", x->id); fprintf(f, ",");
		S("severity", ext_sev_key(x->sev)); fprintf(f, ",");
		S("module", x->module); fprintf(f, ",");
		S("endpoint", x->endpoint); fprintf(f, ",");
		S("title", x->title); fprintf(f, ",");
		S("evidence", x->evidence); fprintf(f, ",");
		S("explanation", x->why); fprintf(f, ",");
		S("remediation", x->how);
		fprintf(f, "}");
	}
	fprintf(f, "],\"notes\":[");
	for (int i = 0; i < R->nnote; i++) { if (i) fprintf(f, ","); json_str(f, R->notes[i]); }
	fprintf(f, "]}\n");
#undef S
	return 0;
}
static void hx(FILE *f, const char *s)
{
	for (; *s; s++) { if (*s == '<') fputs("&lt;", f); else if (*s == '>') fputs("&gt;", f); else if (*s == '&') fputs("&amp;", f); else if (*s == '"') fputs("&quot;", f); else fputc(*s, f); }
}
int ext_report_html(const ExtResult *R, FILE *f, const ExtDiff *d)
{
	char t0[40], t1[40];
	fmt_time(R->t0, t0, sizeof t0); fmt_time(R->t1 ? R->t1 : R->t0, t1, sizeof t1);
	fprintf(f, "<!DOCTYPE html>\n<html lang=\"zh-Hant\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>");
	hx(f, _("外部檢測報告"));
	fputs("</title><style>:root{color-scheme:light dark;--bg:#f6f7f9;--card:#fff;--tx:#1d2330;--dim:#667085;--ln:#e2e6ec;--c5:#b42318;--c4:#d92d20;--c3:#dc6803;--c2:#1570ef;--c1:#667085;--ok:#079455}"
	      "@media(prefers-color-scheme:dark){:root{--bg:#16181d;--card:#20242c;--tx:#e8eaee;--dim:#9aa3b2;--ln:#343a46;--c5:#ff6b5e;--c4:#ff8277;--c3:#ffa94d;--c2:#6ea8ff;--c1:#9aa3b2;--ok:#47cd89}}"
	      "body{margin:0;background:var(--bg);color:var(--tx);font:15px/1.6 system-ui,'Noto Sans CJK TC','Noto Sans TC',sans-serif}main{max-width:960px;margin:0 auto;padding:28px 18px}"
	      "h1{font-size:24px;margin:0 0 4px}h2{font-size:18px;margin:28px 0 10px}.meta,.card{background:var(--card);border:1px solid var(--ln);border-radius:12px;padding:14px 18px}.meta{display:grid;grid-template-columns:max-content 1fr;gap:4px 16px}.meta b{color:var(--dim);font-weight:500}"
	      ".cnt{display:flex;gap:10px;flex-wrap:wrap;margin:14px 0}.cnt div{flex:1;min-width:92px;background:var(--card);border:1px solid var(--ln);border-radius:12px;padding:10px;text-align:center}.cnt span{display:block;font-size:26px;font-weight:700}"
	      "details{background:var(--card);border:1px solid var(--ln);border-left-width:5px;border-radius:10px;margin:8px 0;padding:8px 14px}summary{cursor:pointer;font-weight:600}.ep{color:var(--dim);font-weight:400;font-size:13px}"
	      ".s5{border-left-color:var(--c5)}.s4{border-left-color:var(--c4)}.s3{border-left-color:var(--c3)}.s2{border-left-color:var(--c2)}.s1{border-left-color:var(--c1)}"
	      ".tag{display:inline-block;font-size:12px;padding:1px 8px;border-radius:9px;margin-right:8px;color:#fff}.t5{background:var(--c5)}.t4{background:var(--c4)}.t3{background:var(--c3)}.t2{background:var(--c2)}.t1{background:var(--c1)}"
	      "dl{margin:8px 0 2px}dt{color:var(--dim);font-size:13px;margin-top:6px}dd{margin:0}code{font-family:ui-monospace,monospace;font-size:13px;word-break:break-all}.note{color:var(--dim);font-size:14px}.warn{background:var(--card);border:1px solid var(--c3);border-radius:10px;padding:8px 14px;margin:10px 0}"
	      "</style></head><body><main>", f);
	fputs("<h1>", f); hx(f, _("外部檢測報告")); fputs("</h1><div class=\"note\">", f); hx(f, _("pomelo-netscan · 無代理、被動與低風險檢測")); fputs("</div>", f);
	if (R->interrupted) { fputs("<div class=\"warn\">", f); hx(f, _("檢測被中途停止，以下只有已完成的部分。")); fputs("</div>", f); }
	fputs("<h2>", f); hx(f, _("檢測資訊")); fputs("</h2><div class=\"meta\">", f);
	struct { const char *k; const char *v; } rows[8];
	int nr = 0;
	char tm[100], rt[100], tg[1200] = "";
	snprintf(tm, sizeof tm, "%s ～ %s", t0, t1);
	snprintf(rt, sizeof rt, _("每秒最多 %d 個請求，每主機並行 %d"), R->rate, R->conc);
	for (int i = 0; i < R->ntarget; i++) { if (i) strncat(tg, "、", sizeof tg - strlen(tg) - 1); strncat(tg, R->target[i], sizeof tg - strlen(tg) - 1); }
	if (R->customer[0]) { rows[nr].k = _("客戶"); rows[nr++].v = R->customer; }
	if (R->auth_by[0]) { rows[nr].k = _("授權人／書號"); rows[nr++].v = R->auth_by; }
	rows[nr].k = _("時間"); rows[nr++].v = tm;
	rows[nr].k = _("檢測目標"); rows[nr++].v = tg;
	rows[nr].k = _("模組"); rows[nr++].v = R->modules;
	rows[nr].k = _("速率"); rows[nr++].v = rt;
	for (int i = 0; i < nr; i++) { fputs("<b>", f); hx(f, rows[i].k); fputs("</b><span>", f); hx(f, rows[i].v); fputs("</span>", f); }
	fputs("</div>", f);
	fputs("<div class=\"cnt\">", f);
	static const int ord[5] = { ES_CRIT, ES_HIGH, ES_MED, ES_LOW, ES_INFO };
	for (int i = 0; i < 5; i++) fprintf(f, "<div><span style=\"color:var(--c%d)\">%d</span>%s</div>", ord[i], R->counts[ord[i]], ext_sev_name(ord[i]));
	fprintf(f, "<div><span style=\"color:var(--ok)\">%d</span>%s</div></div>", R->pass, _("通過"));
	for (int si = 0; si < 5; si++) {
		int sev = ord[si], any = 0;
		for (int i = 0; i < R->n; i++) if (R->f[i].sev == sev) {
			if (!any) { fprintf(f, "<h2>%s</h2>", ext_sev_name(sev)); any = 1; }
			const ExtFinding *x = &R->f[i];
			fprintf(f, "<details class=\"s%d\"><summary><span class=\"tag t%d\">%s</span>", sev, sev, ext_sev_name(sev));
			hx(f, x->title); fputs(" <span class=\"ep\">", f); hx(f, x->endpoint); fputs("</span></summary><dl>", f);
			if (x->evidence[0]) { fprintf(f, "<dt>%s</dt><dd><code>", _("證據")); hx(f, x->evidence); fputs("</code></dd>", f); }
			if (x->why[0]) { fprintf(f, "<dt>%s</dt><dd>", _("為什麼要在意")); hx(f, x->why); fputs("</dd>", f); }
			if (x->how[0]) { fprintf(f, "<dt>%s</dt><dd>", _("怎麼修")); hx(f, x->how); fputs("</dd>", f); }
			fputs("</dl></details>", f);
		}
	}
	if (d) {
		fprintf(f, "<h2>%s</h2><div class=\"card\">%s：%d　%s：%d　%s：%d", _("與上一次比較"), _("新增"), d->added, _("已修復"), d->fixed, _("未變"), d->same);
		for (int i = 0; i < d->n; i++) { fputs("<div>", f); hx(f, d->kind[i] == 0 ? _("＋新增") : d->kind[i] == 1 ? _("✓已修復") : _("＝未變")); fputs(" [", f); hx(f, ext_sev_name(d->f[i].sev)); fputs("] ", f); hx(f, d->f[i].title); fputs(" <span class=\"ep\">", f); hx(f, d->f[i].endpoint); fputs("</span></div>", f); }
		fputs("</div>", f);
	}
	if (R->nnote) { fprintf(f, "<h2>%s</h2><div class=\"card note\">", _("說明與未能檢查的項目")); for (int i = 0; i < R->nnote; i++) { fputs("<div>", f); hx(f, R->notes[i]); fputs("</div>", f); } fputs("</div>", f); }
	fprintf(f, "<h2>%s</h2><div class=\"card note\"><div>", _("掃描來源與請求摘要（方便對照你的日誌）"));
	hx(f, _("掃描來源位址（本機介面；經過 NAT 時，對方看到的是對外位址）：")); hx(f, R->src_addr); fputs("</div><div>", f);
	char rq[300];
	snprintf(rq, sizeof rq, _("共送出 TCP 連線 %ld 次、DNS 查詢 %ld 次、HTTP 請求 %ld 次；User-Agent：pomelo-netscan/%s (authorized security check)"), R->n_conn, R->n_dns, R->n_http, NS_VERSION);
	hx(f, rq); fputs("</div>", f);
	for (int i = 0; i < R->nmstat; i++) { fputs("<div>", f); hx(f, R->mod_stat[i]); fputs("</div>", f); }
	fputs("<div>", f); hx(f, _("對方的 Web 存取紀錄會有上述請求；若做了主機檢查，對方的 auth.log 會有一筆 SSH 登入紀錄。")); fputs("</div></div>", f);
	fprintf(f, "<p class=\"note\">%s</p></main></body></html>\n", _("這份報告只依被動與低風險檢測產生：版本比對可能誤報（發行版會回移修補），沒有發現問題不代表沒有弱點。"));
	return 0;
}
