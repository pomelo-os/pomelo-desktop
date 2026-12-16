/* SPDX-License-Identifier: GPL-3.0-or-later */
/* report.c — 匯出報告：單一 HTML（圖是內嵌 SVG，沒有外部檔案、不連網）或 PDF（cairo-pdf，向量圖）；可選「去識別化」。
 * 先把內容整理成一串區塊（標題、段落、問題、圖），再交給 HTML 或 PDF 去畫，兩種輸出一樣的內容。 */
#include "ui.h"
#include <cairo/cairo-pdf.h>
#include <pwd.h>
#include "intrusion/intr.h"

/* ---------------------------------------------------------------- 區塊 */

enum { B_H1, B_H2, B_P, B_ISSUE, B_CHART, B_KV, B_SMALL };
typedef struct { int type, level, metric; char a[400], b[800]; } Blk;
typedef struct { Blk *v; int n, cap; int anon; } Doc;

static Blk *badd(Doc *d, int type)
{
	if (d->n == d->cap) { d->cap = d->cap ? d->cap * 2 : 32; d->v = realloc(d->v, d->cap * sizeof *d->v); }
	Blk *b = &d->v[d->n++];
	memset(b, 0, sizeof *b);
	b->type = type;
	return b;
}

static void sets(Doc *d, char *dst, size_t n, const char *s)
{
	if (d->anon) dr_anonymize(s, dst, n); else snprintf(dst, n, "%s", s);
}

static void add_text(Doc *d, int type, const char *a, const char *b)
{
	Blk *k = badd(d, type);
	sets(d, k->a, sizeof k->a, a ? a : "");
	sets(d, k->b, sizeof k->b, b ? b : "");
}

static void build_doc(Doc *d, const DrHist *h, const DrSecResult *sr, const DrSnap *snap, int days)
{
	time_t now = time(NULL);
	char host[128], buf[800], t1[100];
	dr_hostname(host, sizeof host);
	struct tm tm;
	localtime_r(&now, &tm);
	snprintf(t1, sizeof t1, "%04d-%02d-%02d %02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
	add_text(d, B_H1, _("主機醫生報告"), NULL);
	snprintf(buf, sizeof buf, _("主機：%s　產生時間：%s　範圍：最近 %d 天%s"), host, t1, days, d->anon ? _("　（已去識別化）") : "");
	add_text(d, B_SMALL, buf, NULL);
	/* 摘要 */
	add_text(d, B_H2, _("摘要"), NULL);
	const DrCheck *lc = h->nc ? &h->c[h->nc - 1] : NULL;
	if (lc) {
		snprintf(buf, sizeof buf, _("健康分數 %d／100（%d 項正常、%d 項提醒、%d 項注意、%d 項有問題）"), lc->score, lc->n[0], lc->n[1], lc->n[2], lc->n[3]);
		add_text(d, B_P, buf, NULL);
	} else add_text(d, B_P, _("還沒有完整體檢的紀錄。"), NULL);
	if (sr) { snprintf(buf, sizeof buf, _("風險分數 %d（%s）：%d 項待處理。防火牆：%s"), sr->risk, dr_risk_name(sr->risk), sr->f.n, sr->fw.summary); add_text(d, B_P, buf, NULL); }
	DrForecast fc;
	dr_forecast_disk(h, NULL, now, days < 30 ? 30 : days, &fc);
	char fb[400];
	dr_forecast_text(&fc, fb, sizeof fb);
	snprintf(buf, sizeof buf, "%s %s：%s", fc.mnt, _("磁碟預測"), fb);
	add_text(d, B_P, buf, NULL);
	add_text(d, B_SMALL, _("預測方法：最小平方法直線迴歸，附 95% 信賴範圍；資料少於 7 天或波動太大時不預測。"), NULL);
	/* 趨勢圖 */
	add_text(d, B_H2, _("趨勢"), NULL);
	static const int ms[] = { DR_M_DISK, DR_M_MEM, DR_M_BOOT, DR_M_LOAD };
	for (size_t i = 0; i < LEN(ms); i++) { Blk *k = badd(d, B_CHART); k->metric = ms[i]; k->level = days; }
	/* 異常 */
	{
		time_t *t = malloc(sizeof *t * (h->ns + 1));
		double *y = malloc(sizeof *y * (h->ns + 1));
		int n = dr_series(h, DR_M_BOOT, NULL, now - (time_t)days * DR_DAY, now, t, y, h->ns + 1);
		int an[8], na = dr_anomalies(y, n, 1, 1.3, an, 8);
		if (na) add_text(d, B_H2, _("異常的日子"), NULL);
		for (int i = 0; i < na; i++) {
			struct tm tm2; localtime_r(&t[an[i]], &tm2);
			snprintf(buf, sizeof buf, _("%d 月 %d 日：開機花了 %.0f 秒（平常約 %.0f 秒）"), tm2.tm_mon + 1, tm2.tm_mday, y[an[i]], dr_median(y, n));
			char ev[12][160];
			int ne = dr_events_around(h, dr_day_start(t[an[i]]), 2, ev, 12);
			char det[800] = "";
			for (int k = 0; k < ne && k < 8; k++) { size_t l = strlen(det); snprintf(det + l, sizeof det - l, "%s%s", l ? "\n" : "", ev[k]); }
			Blk *k = badd(d, B_ISSUE);
			k->level = 2;
			sets(d, k->a, sizeof k->a, buf);
			sets(d, k->b, sizeof k->b, ne ? det : _("前後兩天沒有找到套件或服務的變更。"));
		}
		free(t); free(y);
	}
	/* 目前的診斷 */
	if (snap) {
		DrFindings f;
		dr_diagnose(snap, &f);
		add_text(d, B_H2, _("現在的狀況（為什麼變慢）"), NULL);
		if (!f.n) add_text(d, B_P, _("目前看不出明顯的原因：處理器、記憶體、硬碟、溫度、背景工作與服務都在正常範圍。"), NULL);
		for (int i = 0; i < f.n && i < 6; i++) {
			Blk *k = badd(d, B_ISSUE);
			k->level = f.f[i].sev >= DR_SEV_HIGH ? 3 : f.f[i].sev == DR_SEV_MED ? 2 : 1;
			sets(d, k->a, sizeof k->a, f.f[i].title);
			snprintf(buf, sizeof buf, "%s%s%s", f.f[i].evidence, f.f[i].baseline[0] ? "\n" : "", f.f[i].baseline);
			sets(d, k->b, sizeof k->b, buf);
		}
		dr_findings_free(&f);
	}
	/* 安全 */
	if (sr) {
		add_text(d, B_H2, _("安全總覽"), NULL);
		if (!sr->f.n) add_text(d, B_P, _("沒有發現需要處理的問題。"), NULL);
		for (int sv = DR_SEV_CRIT; sv >= DR_SEV_INFO; sv--)
			for (int i = 0; i < sr->f.n; i++) {
				const DrFinding *x = &sr->f.f[i];
				if (x->sev != sv) continue;
				Blk *k = badd(d, B_ISSUE);
				k->level = sv >= DR_SEV_HIGH ? 3 : sv == DR_SEV_MED ? 2 : 1;
				snprintf(buf, sizeof buf, "[%s] %s", dr_sev_name(sv), x->title);
				sets(d, k->a, sizeof k->a, buf);
				snprintf(buf, sizeof buf, "%s%s%s%s%s", x->evidence, x->evidence[0] ? "\n" : "", x->why, x->advice[0] ? "\n→ " : "", x->advice);
				sets(d, k->b, sizeof k->b, buf);
			}
		add_text(d, B_H2, _("監聽中的埠"), NULL);
		for (int i = 0; i < sr->socks.n; i++) {
			const DrSock *s = &sr->socks.v[i];
			if (!s->listen) continue;
			int dup = 0;
			for (int j = 0; j < i; j++) { const DrSock *o = &sr->socks.v[j]; if (o->listen && !strcmp(o->proto, s->proto) && !strcmp(o->laddr, s->laddr) && o->lport == s->lport) { dup = 1; break; } }
			if (dup) continue;
			snprintf(buf, sizeof buf, "%s  %s:%d  %s  %s", s->proto, s->laddr, s->lport, s->scope == 0 ? _("只聽本機") : s->scope == 1 ? _("區網") : _("對所有網路開放"), s->proc);
			add_text(d, B_KV, buf, NULL);
		}
	}
	/* 入侵檢查（上一次的結果，不重新掃描；去識別化時遮蔽使用者名稱與 IP 末段）與日誌摘要 */
	{
		IResult ir;
		add_text(d, B_H2, _("入侵檢查"), NULL);
		if (intr_load_last(&ir) == 0) {
			char when[64];
			time_t tt = ir.ts;
			struct tm t2;
			localtime_r(&tt, &t2);
			strftime(when, sizeof when, "%Y-%m-%d %H:%M", &t2);
			snprintf(buf, sizeof buf, "%s（%s：%s；%s）", ir.headline, _("檢查時間"), when, ir.deep ? _("完整檢查") : ir.light ? _("輕量檢查") : _("標準檢查"));
			add_text(d, B_P, buf, NULL);
			snprintf(buf, sizeof buf, _("嚴重 %d、高 %d、中 %d、低 %d；已標為正常 %d"), ir.n_crit, ir.n_high, ir.n_med, ir.n_low, ir.n_acked);
			add_text(d, B_P, buf, NULL);
			for (int sv = DR_SEV_CRIT; sv >= DR_SEV_LOW; sv--)
				for (int i = 0; i < ir.f.n; i++) {
					const IFind *x = &ir.f.v[i];
					if (x->sev != sv || x->acked) continue;
					Blk *k = badd(d, B_ISSUE);
					k->level = sv >= DR_SEV_HIGH ? 3 : sv == DR_SEV_MED ? 2 : 1;
					snprintf(buf, sizeof buf, "[%s] %s", dr_sev_name(sv), x->title);
					sets(d, k->a, sizeof k->a, buf);
					snprintf(buf, sizeof buf, "%s%s%s%s%s", x->evidence, x->evidence[0] ? "\n" : "", x->why, x->advice[0] ? "\n→ " : "", x->advice);
					sets(d, k->b, sizeof k->b, buf);
				}
			add_text(d, B_SMALL, intr_caveat(), NULL);
			intr_result_free(&ir);
		} else add_text(d, B_P, _("還沒有做過入侵檢查。"), NULL);
		add_text(d, B_H2, _("日誌摘要（最近 7 天的安全事件）"), NULL);
		char *mem = NULL;
		size_t ml = 0;
		FILE *lf = open_memstream(&mem, &ml);
		if (lf) {
			intr_logs_summary(lf, now - 7 * DR_DAY, 0);
			fclose(lf);
			for (char *l = mem; l && *l; ) {
				char *nl = strchr(l, '\n');
				if (nl) *nl = 0;
				if (*l) add_text(d, !strncmp(l, "說明", 6) ? B_SMALL : B_P, l, NULL);
				if (!nl) break;
				l = nl + 1;
			}
			free(mem);
		}
	}
	add_text(d, B_SMALL, _("這份報告由 Pomelo 主機醫生在本機產生，沒有傳送到任何地方。"), NULL);
}

/* ---------------------------------------------------------------- HTML／SVG */

static void esc(FILE *f, const char *s)
{
	for (; *s; s++) {
		if (*s == '<') fputs("&lt;", f); else if (*s == '>') fputs("&gt;", f); else if (*s == '&') fputs("&amp;", f);
		else if (*s == '"') fputs("&quot;", f); else if (*s == '\n') fputs("<br>", f); else fputc(*s, f);
	}
}

static int chart_data(const DrHist *h, int metric, int days, time_t *t, double *y, int max)
{
	time_t now = time(NULL);
	return dr_series(h, metric, NULL, now - (time_t)days * DR_DAY, now, t, y, max);
}

static void svg_chart(FILE *f, const DrHist *h, int metric, int days)
{
	time_t *t = malloc(sizeof *t * (h->ns + 1));
	double *y = malloc(sizeof *y * (h->ns + 1));
	int n = chart_data(h, metric, days, t, y, h->ns + 1);
	double w = 520, hh = 190, l = 46, r = 12, tp = 34, b = 24;
	time_t now = time(NULL), from = now - (time_t)days * DR_DAY;
	double lo = 1e18, hi = -1e18;
	for (int i = 0; i < n; i++) { if (y[i] < lo) lo = y[i]; if (y[i] > hi) hi = y[i]; }
	if (n == 0) { lo = 0; hi = 1; }
	double pad = (hi - lo) * 0.12 + 1e-6;
	if (lo > 0 && lo < (hi - lo) * 0.6 + pad) lo = 0; else lo -= pad;
	hi += pad;
	fprintf(f, "<svg viewBox=\"0 0 %.0f %.0f\" xmlns=\"http://www.w3.org/2000/svg\" class=\"chart\"><text x=\"12\" y=\"20\" font-size=\"14\" font-weight=\"700\">", w, hh);
	esc(f, dr_metric_name(metric));
	fprintf(f, "</text>");
	for (int k = 0; k <= 4; k++) {
		double v = lo + (hi - lo) * k / 4, yy = tp + (hh - tp - b) * (1 - (double)k / 4);
		fprintf(f, "<line x1=\"%.0f\" y1=\"%.1f\" x2=\"%.0f\" y2=\"%.1f\" stroke=\"#e5e5ea\"/><text x=\"%.0f\" y=\"%.1f\" font-size=\"10\" text-anchor=\"end\" fill=\"#6e6e73\">%.*f</text>", l, yy, w - r, yy, l - 6, yy + 3.5, hi - lo < 10 ? 1 : 0, v);
	}
	if (n) {
		fprintf(f, "<polyline fill=\"none\" stroke=\"#0a84ff\" stroke-width=\"2\" stroke-linejoin=\"round\" points=\"");
		for (int i = 0; i < n; i++) {
			double px = l + (double)(t[i] - from) / (double)(now - from) * (w - l - r), py = tp + (hh - tp - b) * (1 - (y[i] - lo) / (hi - lo));
			fprintf(f, "%.1f,%.1f ", px, py);
		}
		fprintf(f, "\"/>");
		int an[8];
		int na = (metric == DR_M_BOOT) ? dr_anomalies(y, n, 1, 1.3, an, 8) : (metric == DR_M_MEM ? dr_anomalies(y, n, -1, 1.25, an, 8) : 0);
		for (int i = 0; i < na; i++) {
			double px = l + (double)(t[an[i]] - from) / (double)(now - from) * (w - l - r), py = tp + (hh - tp - b) * (1 - (y[an[i]] - lo) / (hi - lo));
			fprintf(f, "<circle cx=\"%.1f\" cy=\"%.1f\" r=\"4.5\" fill=\"#d93025\" stroke=\"#fff\" stroke-width=\"1.5\"/>", px, py);
		}
	} else fprintf(f, "<text x=\"%.0f\" y=\"%.0f\" text-anchor=\"middle\" fill=\"#6e6e73\" font-size=\"12\">", w / 2, hh / 2);
	if (!n) { esc(f, _("這段時間沒有資料")); fprintf(f, "</text>"); }
	for (int k = 0; k <= 4; k++) {
		time_t tt = from + (now - from) * k / 4;
		struct tm tm; localtime_r(&tt, &tm);
		fprintf(f, "<text x=\"%.1f\" y=\"%.0f\" font-size=\"10\" text-anchor=\"middle\" fill=\"#6e6e73\">%d/%d</text>", l + (w - l - r) * k / 4, hh - 6.0, tm.tm_mon + 1, tm.tm_mday);
	}
	fprintf(f, "</svg>");
	free(t); free(y);
}

static int write_html(const char *path, Doc *d, const DrHist *h)
{
	FILE *f = fopen(path, "w");
	if (!f) return -1;
	fprintf(f, "<!doctype html>\n<html lang=\"zh-Hant\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>");
	esc(f, _("主機醫生報告"));
	fprintf(f, "</title><style>:root{--bg:#f5f5f7;--card:#fff;--text:#1d1d1f;--dim:#6e6e73;--line:#e0e0e5}@media(prefers-color-scheme:dark){:root{--bg:#1c1c1e;--card:#2a2a2d;--text:#f2f2f2;--dim:#9a9aa0;--line:#3a3a3d}}"
	           "body{margin:0;background:var(--bg);color:var(--text);font:15px/1.6 'Noto Sans CJK TC','Noto Sans TC',system-ui,sans-serif}main{max-width:900px;margin:0 auto;padding:28px 20px 60px}"
	           "h1{font-size:28px;margin:0 0 4px}h2{font-size:19px;margin:30px 0 10px}.small{color:var(--dim);font-size:13px}.card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:14px 18px;margin:10px 0}"
	           ".charts{display:grid;grid-template-columns:repeat(auto-fit,minmax(380px,1fr));gap:12px}.chart{background:var(--card);border:1px solid var(--line);border-radius:12px;width:100%%;height:auto}.chart text{fill:var(--text)}"
	           ".lv1{border-left:5px solid #0a84ff}.lv2{border-left:5px solid #e08600}.lv3{border-left:5px solid #d93025}.t{font-weight:700}.kv{font-family:ui-monospace,monospace;font-size:13px;border-bottom:1px solid var(--line);padding:3px 0}"
	           "@media print{body{background:#fff}.card{break-inside:avoid}}</style></head><body><main>");
	int in_charts = 0;
	for (int i = 0; i < d->n; i++) {
		const Blk *b = &d->v[i];
		if (b->type != B_CHART && in_charts) { fprintf(f, "</div>"); in_charts = 0; }
		switch (b->type) {
		case B_H1: fprintf(f, "<h1>"); esc(f, b->a); fprintf(f, "</h1>"); break;
		case B_H2: fprintf(f, "<h2>"); esc(f, b->a); fprintf(f, "</h2>"); break;
		case B_P: fprintf(f, "<p>"); esc(f, b->a); fprintf(f, "</p>"); break;
		case B_SMALL: fprintf(f, "<p class=\"small\">"); esc(f, b->a); fprintf(f, "</p>"); break;
		case B_KV: fprintf(f, "<div class=\"kv\">"); esc(f, b->a); fprintf(f, "</div>"); break;
		case B_ISSUE: fprintf(f, "<div class=\"card lv%d\"><div class=\"t\">", b->level); esc(f, b->a); fprintf(f, "</div><div class=\"small\">"); esc(f, b->b); fprintf(f, "</div></div>"); break;
		case B_CHART: if (!in_charts) { fprintf(f, "<div class=\"charts\">"); in_charts = 1; } svg_chart(f, h, b->metric, b->level); break;
		}
	}
	if (in_charts) fprintf(f, "</div>");
	fprintf(f, "</main></body></html>\n");
	return fclose(f) ? -1 : 0;
}

/* ---------------------------------------------------------------- PDF */

static int write_pdf(const char *path, Doc *d, const DrHist *h)
{
	cairo_surface_t *s = cairo_pdf_surface_create(path, 595, 842);
	if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) return -1;
	cairo_t *cr = cairo_create(s);
	DrPal p;
	dr_pal_set(&p, 0);
	double L = 44, W = 595 - 88, y = 50;
	time_t now = time(NULL);
	for (int i = 0; i < d->n; i++) {
		const Blk *b = &d->v[i];
		double need = b->type == B_CHART ? 200 : 40;
		if (y + need > 800) { cairo_show_page(cr); y = 50; }
		switch (b->type) {
		case B_H1: pm_font(cr, 24, 1); dr_fillc(cr, p.text, 1); pm_text(cr, L, y, b->a); y += 34; break;
		case B_H2: y += 8; pm_font(cr, 15, 1); dr_fillc(cr, p.text, 1); pm_text(cr, L, y, b->a); y += 24; break;
		case B_P: case B_SMALL: case B_KV: {
			double sz = b->type == B_P ? 11.5 : 9.5;
			pm_font(cr, sz, 0);
			dr_fillc(cr, b->type == B_P ? p.text : p.dim, 1);
			size_t len = strlen(b->a), done = 0;
			while (done < len) {
				size_t k = pm_text_fit(cr, b->a + done, len - done, W);
				char ln[400];
				snprintf(ln, sizeof ln, "%.*s", (int)(k < 399 ? k : 399), b->a + done);
				if (y > 800) { cairo_show_page(cr); y = 50; pm_font(cr, sz, 0); dr_fillc(cr, p.text, 1); }
				pm_text(cr, L, y, ln);
				y += sz + 6;
				done += k;
			}
			y += 4;
			break;
		}
		case B_ISSUE: {
			unsigned col = b->level >= 3 ? p.bad : b->level == 2 ? p.warn : p.accent;
			dr_fillc(cr, col, 1);
			cairo_rectangle(cr, L, y - 10, 3, 12);
			cairo_fill(cr);
			pm_font(cr, 11.5, 1); dr_fillc(cr, p.text, 1);
			char ln[400];
			size_t len = strlen(b->a), done = 0;
			while (done < len) { size_t k = pm_text_fit(cr, b->a + done, len - done, W - 12); snprintf(ln, sizeof ln, "%.*s", (int)(k < 399 ? k : 399), b->a + done); pm_text(cr, L + 10, y, ln); y += 16; done += k; }
			pm_font(cr, 9.5, 0); dr_fillc(cr, p.dim, 1);
			for (const char *q = b->b; *q; ) {
				size_t el = strcspn(q, "\n"), dn = 0;
				while (dn < el || el == 0) {
					size_t k = el ? pm_text_fit(cr, q + dn, el - dn, W - 12) : 0;
					snprintf(ln, sizeof ln, "%.*s", (int)(k < 399 ? k : 399), q + dn);
					if (y > 800) { cairo_show_page(cr); y = 50; pm_font(cr, 9.5, 0); dr_fillc(cr, p.dim, 1); }
					pm_text(cr, L + 10, y, ln); y += 13; dn += k;
					if (!el) break;
				}
				q += el; if (*q) q++;
			}
			y += 8;
			break;
		}
		case B_CHART: {
			time_t *t = malloc(sizeof *t * (h->ns + 1));
			double *yv = malloc(sizeof *yv * (h->ns + 1));
			int n = dr_series(h, b->metric, NULL, now - (time_t)b->level * DR_DAY, now, t, yv, h->ns + 1);
			DrChart c = { .title = dr_metric_name(b->metric), .fmt = b->metric == DR_M_BOOT ? DR_FMT_SEC : b->metric == DR_M_DISK || b->metric == DR_M_MEM ? DR_FMT_PCT : DR_FMT_NUM,
			              .t = t, .y = yv, .n = n, .from = now - (time_t)b->level * DR_DAY, .to = now, .color = p.accent, .hover = -1 };
			int an[8];
			if (b->metric == DR_M_BOOT) { c.nanom = dr_anomalies(yv, n, 1, 1.3, an, 8); c.anom = an; }
			dr_chart_draw(cr, &p, L, y - 10, W, 190, &c);
			y += 200;
			free(t); free(yv);
			break;
		}
		}
	}
	cairo_destroy(cr);
	cairo_surface_finish(s);
	int rc = cairo_surface_status(s) == CAIRO_STATUS_SUCCESS ? 0 : -1;
	cairo_surface_destroy(s);
	return rc;
}

int dr_report_write(const char *path, const DrHist *h, const DrSecResult *sr, const DrSnap *snap, int days, int anon)
{
	Doc d;
	memset(&d, 0, sizeof d);
	d.anon = anon;
	build_doc(&d, h, sr, snap, days);
	size_t pl = strlen(path);
	int rc = (pl > 4 && !strcasecmp(path + pl - 4, ".pdf")) ? write_pdf(path, &d, h) : write_html(path, &d, h);
	free(d.v);
	return rc;
}
