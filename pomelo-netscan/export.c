/* SPDX-License-Identifier: GPL-3.0-or-later */
/* export.c — CSV／JSON 匯出、一頁式摘要（文字、JSON、HTML、PDF）、安全評估報告。可去識別化（遮蔽 MAC 後半與主機名稱）。 */
#include "ns.h"
#include "topo.h"
#include <cairo/cairo-pdf.h>
#include <math.h>

static const char *ip_show(const NsDev *d, int anon, char *b, size_t n)
{
	if (!anon) return d->ip;
	uint32_t ip;
	if (ns_ip_parse(d->ip, &ip)) return d->ip;
	snprintf(b, n, "%u.%u.%u.x", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255);
	return b;
}
static void csv_cell(FILE *f, const char *s)
{
	fputc('"', f);
	for (; s && *s; s++) { if (*s == '"') fputc('"', f); fputc(*s, f); }
	fputc('"', f);
}
void json_str(FILE *f, const char *s)
{
	char b[800];
	ns_json_esc(s, b, sizeof b);
	fprintf(f, "\"%s\"", b);
}
static void open_ports(const NsDev *d, char *o, size_t n)
{
	size_t k = 0;
	o[0] = 0;
	for (int i = 0; i < d->nport && k + 12 < n; i++) k += (size_t)snprintf(o + k, n - k, "%s%d%s", k ? " " : "", d->ports[i].port, d->ports[i].udp ? "/udp" : "");
}
int export_csv(const NsDevs *s, FILE *f, int anon)
{
	fprintf(f, "name,ip,mac,vendor,category,model,os,os_confidence,open_ports,location,uplink,first_seen,last_seen,flags\n");
	for (int i = 0; i < s->n; i++) {
		const NsDev *d = s->d[i];
		char nm[100], mac[18], ip[40], p[300], t[100];
		ns_dev_title(d, nm, sizeof nm);
		if (anon) { ns_mask_text(d->name[0] ? d->name : nm, nm, sizeof nm); ns_mask_mac(d->mac, mac); } else ns_cpy(mac, sizeof mac, d->mac);
		open_ports(d, p, sizeof p);
		csv_cell(f, nm); fputc(',', f);
		csv_cell(f, ip_show(d, anon, ip, sizeof ip)); fputc(',', f);
		csv_cell(f, mac); fputc(',', f);
		csv_cell(f, d->vendor); fputc(',', f);
		csv_cell(f, ns_cat_key(d->cat)); fputc(',', f);
		csv_cell(f, d->model); fputc(',', f);
		csv_cell(f, d->os); fprintf(f, ",%d,", d->os_conf);
		csv_cell(f, p); fputc(',', f);
		csv_cell(f, d->l_loc[0] ? d->l_loc : d->loc_guess[0] ? d->loc_guess : d->loc_self); fputc(',', f);
		csv_cell(f, d->uplink); fputc(',', f);
		struct tm tm; time_t a = d->first_seen, b = d->last_seen;
		localtime_r(&a, &tm); strftime(t, sizeof t, "%Y-%m-%d %H:%M", &tm); csv_cell(f, t); fputc(',', f);
		localtime_r(&b, &tm); strftime(t, sizeof t, "%Y-%m-%d %H:%M", &tm); csv_cell(f, t);
		fprintf(f, ",%d\n", d->flags);
	}
	return 0;
}
int export_dev_json(const NsDev *d, FILE *f, int anon)
{
	char ip[40], mac[18];
	if (anon) ns_mask_mac(d->mac, mac); else ns_cpy(mac, sizeof mac, d->mac);
	fprintf(f, "{\"ip\":"); json_str(f, ip_show(d, anon, ip, sizeof ip));
	fprintf(f, ",\"mac\":"); json_str(f, mac);
	char nm[100];
	if (anon) ns_mask_text(d->name, nm, sizeof nm); else ns_cpy(nm, sizeof nm, d->name);
	fprintf(f, ",\"name\":"); json_str(f, nm);
	fprintf(f, ",\"vendor\":"); json_str(f, d->vendor);
	fprintf(f, ",\"category\":\"%s\",\"category_confidence\":%d", ns_cat_key(d->cat), d->cat_conf);
	fprintf(f, ",\"model\":"); json_str(f, d->model);
	fprintf(f, ",\"model_source\":"); json_str(f, d->model_src);
	fprintf(f, ",\"os\":"); json_str(f, d->os);
	fprintf(f, ",\"os_confidence\":%d", d->os_conf);
	fprintf(f, ",\"location_self\":"); json_str(f, d->loc_self);
	fprintf(f, ",\"location_guess\":"); json_str(f, d->loc_guess);
	fprintf(f, ",\"location_confidence\":%d,\"uplink\":", d->loc_conf); json_str(f, d->uplink);
	fprintf(f, ",\"ttl\":%d,\"anomaly_score\":%d,\"flags\":%d,\"ports\":[", d->ttl, d->anom_score, d->flags);
	for (int i = 0; i < d->nport; i++) {
		fprintf(f, "%s{\"port\":%d,\"proto\":\"%s\",\"service\":", i ? "," : "", d->ports[i].port, d->ports[i].udp ? "udp" : "tcp");
		json_str(f, d->ports[i].svc);
		fprintf(f, ",\"info\":"); json_str(f, d->ports[i].info);
		fprintf(f, "}");
	}
	fprintf(f, "],\"evidence\":[");
	for (int i = 0; i < d->nev; i++) { fprintf(f, "%s{\"source\":", i ? "," : ""); json_str(f, d->ev[i].src); fprintf(f, ",\"field\":"); json_str(f, d->ev[i].key); fprintf(f, ",\"value\":"); json_str(f, d->ev[i].val); fprintf(f, "}"); }
	fprintf(f, "]}");
	return 0;
}
int export_json(const NsDevs *s, FILE *f, int anon, int full)
{
	fprintf(f, "{\"generated\":%ld,\"range\":", (long)time(NULL));
	json_str(f, s->env.range);
	fprintf(f, ",\"anonymized\":%s,\"devices\":[\n", anon ? "true" : "false");
	for (int i = 0; i < s->n; i++) {
		if (i) fprintf(f, ",\n");
		export_dev_json(s->d[i], f, anon);
		(void)full;
	}
	fprintf(f, "\n]}\n");
	return 0;
}

/* ---------------------------------------------------------------- 計數與一頁式摘要 */
void ns_counts(const NsDevs *s, const NsFindings *F, NsCounts *c)
{
	memset(c, 0, sizeof *c);
	for (int i = 0; i < s->n; i++) {
		const NsDev *d = s->d[i];
		if (d->flags & NS_F_GONE) { c->ngone++; continue; }
		c->total++;
		c->online++;
		if (d->flags & NS_F_NEW) c->nnew++;
		if (d->flags & NS_F_IPCHG) c->nipchg++;
		if (d->anom_score >= 50 && !(d->flags & NS_F_KNOWN)) c->nunknown++;
		if (nd_find_port((NsDev *)d, 23, 0) || d->pol_bad) c->ndanger++;
	}
	c->ndhcp = s->env.noffer;
	if (F) for (int i = 0; i < F->n; i++) {
		const NsFinding *f = &F->f[i];
		if (f->ignored) continue;
		if (f->kind == FK_CONFLICT && f->sev >= 3) c->nconf++;
		if (f->kind == FK_POLICY) c->npol++;
		if (f->kind == FK_ANOMALY) c->nano++;
		if (f->kind == FK_PACKET) c->npkt++;
	}
}
int assess_exit_code(const NsScore *sc) { return sc->grade <= 'B' ? 0 : sc->grade == 'C' ? 1 : 2; }
static const char *sev_name(int s) { return s >= 5 ? _("嚴重") : s == 4 ? _("問題") : s == 3 ? _("警告") : s == 2 ? _("注意") : _("資訊"); }
static const char *sev_color(int s, int c) { if (!c) return ""; return s >= 4 ? "\033[1;31m" : s == 3 ? "\033[33m" : s == 2 ? "\033[36m" : "\033[2m"; }

int report_text(const NsDevs *s, const NsFindings *F, const NsScore *sc, FILE *f, int color, int full)
{
	NsCounts c;
	ns_counts(s, F, &c);
	const char *st = sc->ncrit || sc->nhigh ? "\033[1;41;97m" : sc->nmed ? "\033[1;43;30m" : "\033[1;42;30m";
	if (!color) st = "";
	const char *rs = color ? "\033[0m" : "";
	int nprob = sc->ncrit + sc->nhigh;
	fprintf(f, "%s %s %s\n", st, nprob ? (sc->ncrit ? _("有嚴重問題需要處理") : _("有問題需要處理")) : sc->nmed ? _("有事情需要注意") : _("一切正常"), rs);
	fprintf(f, "%s\n", sc->headline);
	fprintf(f, _("設備 %d 台｜新出現 %d｜消失 %d｜換 IP %d｜衝突 %d｜不明設備 %d｜危險埠 %d｜DHCP 伺服器 %d｜埠政策違規 %d｜封包異常 %d\n"), c.total, c.nnew, c.ngone, c.nipchg, c.nconf, c.nunknown, c.ndanger, c.ndhcp, c.npol, c.npkt);
	fprintf(f, "%s", _("分類："));
	for (int a = 0; a < AC_N; a++) if (sc->has[a]) fprintf(f, " %s %d", ns_cat_assess_name(a), sc->cat[a]); else fprintf(f, " %s -", ns_cat_assess_name(a));
	fprintf(f, "\n");
	int shown = 0;
	for (int i = 0; i < F->n && shown < (full ? 200 : 8); i++) {
		const NsFinding *x = &F->f[i];
		if (x->ignored || x->sev <= 1) continue;
		fprintf(f, "%s[%s]%s %s\n", sev_color(x->sev, color), sev_name(x->sev), color ? "\033[0m" : "", x->title);
		if (full || shown < 3) { if (x->where[0]) fprintf(f, "    %s %s\n", _("位置："), x->where); if (x->how[0]) fprintf(f, "    %s %s\n", _("建議："), x->how); }
		shown++;
	}
	if (!shown) fprintf(f, "%s\n", _("沒有待處理項目"));
	return 0;
}
static void jsev(FILE *f, const NsFinding *x)
{
	fprintf(f, "{\"id\":"); json_str(f, x->id);
	fprintf(f, ",\"kind\":%d,\"severity\":%d,\"confidence\":%d,\"category\":\"%s\",\"advanced_probe\":%s,\"ignored\":%d,\"title\":", x->kind, x->sev, x->conf, ns_cat_assess_name(x->cat), x->adv ? "true" : "false", x->ignored);
	json_str(f, x->title); fprintf(f, ",\"why\":"); json_str(f, x->why); fprintf(f, ",\"how\":"); json_str(f, x->how); fprintf(f, ",\"where\":"); json_str(f, x->where);
	fprintf(f, ",\"devices\":["); for (int k = 0; k < x->ndev; k++) { fprintf(f, "%s", k ? "," : ""); json_str(f, x->ips[k][0] ? x->ips[k] : x->macs[k]); } fprintf(f, "]}");
}
int report_json(const NsDevs *s, const NsFindings *F, const NsScore *sc, FILE *f, int anon)
{
	NsCounts c;
	ns_counts(s, F, &c);
	fprintf(f, "{\"generated\":%ld,\"anonymized\":%s,\"score\":%d,\"grade\":\"%c\",\"headline\":", (long)time(NULL), anon ? "true" : "false", sc->overall, sc->grade);
	json_str(f, sc->headline);
	fprintf(f, ",\"counts\":{\"devices\":%d,\"new\":%d,\"gone\":%d,\"ip_changed\":%d,\"conflicts\":%d,\"unknown\":%d,\"danger_ports\":%d,\"dhcp_servers\":%d,\"policy\":%d,\"packet_anomalies\":%d},\"categories\":{", c.total, c.nnew, c.ngone, c.nipchg, c.nconf, c.nunknown, c.ndanger, c.ndhcp, c.npol, c.npkt);
	for (int a = 0; a < AC_N; a++) { fprintf(f, "%s\"%s\":", a ? "," : "", ns_cat_assess_name(a)); if (sc->has[a]) fprintf(f, "%d", sc->cat[a]); else fprintf(f, "null"); }
	fprintf(f, "},\"findings\":[");
	int first = 1;
	for (int i = 0; i < F->n; i++) { if (!first) fprintf(f, ","); first = 0; jsev(f, &F->f[i]); }
	fprintf(f, "]}\n");
	return 0;
}
static void hesc(FILE *f, const char *s) { for (; s && *s; s++) { if (*s == '<') fputs("&lt;", f); else if (*s == '>') fputs("&gt;", f); else if (*s == '&') fputs("&amp;", f); else if (*s == '\n') fputs("<br>", f); else fputc(*s, f); } }
int report_html(const NsDevs *s, const NsFindings *F, const NsScore *sc, FILE *f, int anon, int full)
{
	NsCounts c;
	ns_counts(s, F, &c);
	const char *bar = sc->ncrit || sc->nhigh ? "#c92a2a" : sc->nmed ? "#c77412" : "#1f8a4c";
	fprintf(f, "<!doctype html><html lang=\"zh-TW\"><head><meta charset=\"utf-8\"><title>%s</title><style>"
	        "@page{size:A4;margin:12mm}body{font:13px/1.5 'Noto Sans CJK TC',sans-serif;color:#1b1f27;margin:0 auto;max-width:820px}"
	        ".bar{background:%s;color:#fff;padding:14px 18px;border-radius:10px;font-size:20px;font-weight:700}.sub{margin:6px 0 12px;color:#444}"
	        ".cards{display:grid;grid-template-columns:repeat(5,1fr);gap:8px;margin:10px 0}.card{border:1px solid #d3d8e0;border-radius:8px;padding:6px 10px}.card b{font-size:20px;display:block}"
	        "table{border-collapse:collapse;width:100%%}td,th{border-bottom:1px solid #e1e5ea;padding:4px 6px;text-align:left;vertical-align:top}h2{font-size:15px;margin:14px 0 4px}"
	        ".s5,.s4{color:#c92a2a;font-weight:700}.s3{color:#c77412;font-weight:700}.s2{color:#1f6fa0}.dim{color:#666;font-size:12px}</style></head><body>", _("網路狀態與安全評估報告"), bar);
	fprintf(f, "<div class=\"bar\">%c　%d / 100　", sc->grade, sc->overall);
	hesc(f, sc->ncrit || sc->nhigh ? _("有問題需要處理") : sc->nmed ? _("有事情需要注意") : _("一切正常"));
	fprintf(f, "</div><div class=\"sub\">");
	hesc(f, sc->headline);
	time_t now = time(NULL);
	char ts[40];
	struct tm tm;
	localtime_r(&now, &tm);
	strftime(ts, sizeof ts, "%Y-%m-%d %H:%M", &tm);
	fprintf(f, "　<span class=\"dim\">%s　%s%s</span></div>", ts, s->env.range, anon ? _("　（已去識別化）") : "");
	fprintf(f, "<div class=\"cards\">");
	const struct { const char *l; int v; } cs[] = { { N_("設備"), c.total }, { N_("新出現"), c.nnew }, { N_("消失"), c.ngone }, { N_("衝突"), c.nconf }, { N_("不明設備"), c.nunknown },
		{ N_("危險埠"), c.ndanger }, { N_("DHCP 伺服器"), c.ndhcp }, { N_("埠政策違規"), c.npol }, { N_("封包異常"), c.npkt }, { N_("換 IP"), c.nipchg } };
	for (size_t i = 0; i < LEN_(cs); i++) fprintf(f, "<div class=\"card\"><b>%d</b>%s</div>", cs[i].v, _(cs[i].l));
	fprintf(f, "</div><h2>%s</h2><table><tr>", _("分類分數"));
	for (int a = 0; a < AC_N; a++) fprintf(f, "<th>%s</th>", ns_cat_assess_name(a));
	fprintf(f, "</tr><tr>");
	for (int a = 0; a < AC_N; a++) { if (sc->has[a]) fprintf(f, "<td>%d</td>", sc->cat[a]); else fprintf(f, "<td class=\"dim\">%s</td>", _("無資料")); }
	fprintf(f, "</tr></table><h2>%s</h2><table><tr><th>%s</th><th>%s</th><th>%s</th></tr>", _("待處理項目"), _("嚴重度"), _("項目"), _("建議"));
	int shown = 0;
	for (int i = 0; i < F->n && shown < (full ? 300 : 12); i++) {
		const NsFinding *x = &F->f[i];
		if (x->ignored || x->sev <= 1) continue;
		fprintf(f, "<tr><td class=\"s%d\">%s</td><td>", x->sev, sev_name(x->sev));
		hesc(f, x->title);
		if (x->where[0]) { fprintf(f, "<div class=\"dim\">"); hesc(f, x->where); fprintf(f, "</div>"); }
		fprintf(f, "</td><td>");
		hesc(f, x->how);
		fprintf(f, "</td></tr>");
		shown++;
	}
	if (!shown) fprintf(f, "<tr><td colspan=3>%s</td></tr>", _("沒有待處理項目"));
	fprintf(f, "</table>");
	int ig = 0;
	for (int i = 0; i < F->n; i++) if (F->f[i].ignored == 1) ig++;
	if (ig) { fprintf(f, "<h2>%s</h2><table>", _("被忽略的項目（不計分）")); for (int i = 0; i < F->n; i++) if (F->f[i].ignored == 1) { fprintf(f, "<tr><td>"); hesc(f, F->f[i].title); fprintf(f, "</td><td class=\"dim\">"); hesc(f, F->f[i].ign_why); fprintf(f, "</td></tr>"); } fprintf(f, "</table>"); }
	if (full) {
		fprintf(f, "<h2>%s</h2><table><tr><th>%s</th><th>IP</th><th>MAC</th><th>%s</th><th>%s</th><th>OS</th><th>%s</th></tr>", _("設備清單"), _("名稱"), _("廠商"), _("類別／型號"), _("開放埠"));
		for (int i = 0; i < s->n; i++) {
			const NsDev *d = s->d[i];
			char nm[100], ip[40], mac[18], p[300];
			ns_dev_title(d, nm, sizeof nm);
			if (anon) { ns_mask_text(nm, nm, sizeof nm); ns_mask_mac(d->mac, mac); } else ns_cpy(mac, sizeof mac, d->mac);
			open_ports(d, p, sizeof p);
			fprintf(f, "<tr><td>"); hesc(f, nm); fprintf(f, "</td><td>%s</td><td>%s</td><td>", ip_show(d, anon, ip, sizeof ip), mac); hesc(f, d->vendor); fprintf(f, "</td><td>%s %s</td><td>", ns_cat_name(d->cat), d->model); hesc(f, d->os); fprintf(f, "</td><td>%s</td></tr>", p);
		}
		fprintf(f, "</table>");
		fprintf(f, "<h2>%s</h2><p class=\"dim\">", _("附錄：評分方法與免責聲明"));
		hesc(f, assess_formula_text());
		fprintf(f, "</p>");
	}
	fprintf(f, "<p class=\"dim\">%s</p></body></html>\n", _("本報告由 pomelo-netscan 產生：被動與標準握手式的網路盤點，不等於滲透測試或合規稽核；結果只存在本機。"));
	return 0;
}

/* A4 單頁 PDF：狀態橫幅、數字卡、前幾項問題、縮小的拓樸圖 */
int report_pdf(NsDevs *s, const NsFindings *F, const NsScore *sc, const char *path, int anon)
{
	const double W = 595, H = 842;
	cairo_surface_t *sf = cairo_pdf_surface_create(path, W, H);
	if (cairo_surface_status(sf)) return -1;
	cairo_t *cr = cairo_create(sf);
	NsCounts c;
	ns_counts(s, F, &c);
	const char *fam = "Noto Sans CJK TC";
	unsigned bar = sc->ncrit || sc->nhigh ? 0xc92a2a : sc->nmed ? 0xc77412 : 0x1f8a4c;
	cairo_set_source_rgb(cr, ((bar >> 16) & 255) / 255.0, ((bar >> 8) & 255) / 255.0, (bar & 255) / 255.0);
	cairo_rectangle(cr, 28, 28, W - 56, 52); cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_select_font_face(cr, fam, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, 20);
	char t[300];
	snprintf(t, sizeof t, "%c  %d / 100   %s", sc->grade, sc->overall, sc->ncrit || sc->nhigh ? _("有問題需要處理") : sc->nmed ? _("有事情需要注意") : _("一切正常"));
	cairo_move_to(cr, 42, 62); cairo_show_text(cr, t);
	cairo_set_source_rgb(cr, 0.1, 0.12, 0.16);
	cairo_select_font_face(cr, fam, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, 11);
	cairo_move_to(cr, 30, 100); cairo_show_text(cr, sc->headline);
	snprintf(t, sizeof t, _("設備 %d｜新出現 %d｜消失 %d｜衝突 %d｜不明設備 %d｜危險埠 %d｜DHCP %d｜政策違規 %d｜封包異常 %d%s"), c.total, c.nnew, c.ngone, c.nconf, c.nunknown, c.ndanger, c.ndhcp, c.npol, c.npkt, anon ? _("｜已去識別化") : "");
	cairo_move_to(cr, 30, 120); cairo_show_text(cr, t);
	double y = 150;
	int shown = 0;
	cairo_set_font_size(cr, 10.5);
	for (int i = 0; i < F->n && shown < 9; i++) {
		const NsFinding *x = &F->f[i];
		if (x->ignored || x->sev <= 1) continue;
		cairo_set_source_rgb(cr, x->sev >= 4 ? 0.79 : x->sev == 3 ? 0.78 : 0.2, x->sev >= 4 ? 0.16 : x->sev == 3 ? 0.45 : 0.4, x->sev >= 4 ? 0.16 : x->sev == 3 ? 0.07 : 0.6);
		snprintf(t, sizeof t, "[%s] %s", sev_name(x->sev), x->title);
		{ cairo_text_extents_t te; cairo_text_extents(cr, t, &te); while (te.x_advance > W - 60 && strlen(t) > 4) { size_t l = strlen(t) - 1; while (l > 0 && ((unsigned char)t[l] & 0xC0) == 0x80) l--; t[l] = 0; cairo_text_extents(cr, t, &te); } }
		cairo_move_to(cr, 30, y); cairo_show_text(cr, t);
		cairo_set_source_rgb(cr, 0.35, 0.37, 0.42);
		char how[140];
		ns_cpy(how, sizeof how, x->how);
		{ cairo_text_extents_t te; cairo_text_extents(cr, how, &te); while (te.x_advance > W - 90 && strlen(how) > 4) { size_t l = strlen(how) - 1; while (l > 0 && ((unsigned char)how[l] & 0xC0) == 0x80) l--; how[l] = 0; cairo_text_extents(cr, how, &te); } }
		cairo_move_to(cr, 44, y + 13); cairo_show_text(cr, how);
		y += 30; shown++;
	}
	/* 縮小拓樸圖 */
	TGraph g;
	memset(&g, 0, sizeof g);
	tg_build(&g, s, F, 0);
	tg_layout(&g, 0);
	TView v;
	memset(&v, 0, sizeof v);
	v.only_cat = -1; v.focus_dev = -1; v.anonymize = anon; v.show_legend = 0; v.emph = 1;
	cairo_save(cr);
	cairo_translate(cr, 28, y + 10);
	cairo_rectangle(cr, 0, 0, W - 56, H - y - 56); cairo_clip(cr);
	tg_draw(cr, &g, s, &v, W - 56, H - y - 56, 0, fam);
	cairo_restore(cr);
	tg_free(&g);
	cairo_set_source_rgb(cr, 0.45, 0.47, 0.52);
	cairo_set_font_size(cr, 8.5);
	cairo_move_to(cr, 28, H - 22); cairo_show_text(cr, _("pomelo-netscan：被動與標準握手式盤點，不等於滲透測試或合規稽核。"));
	cairo_destroy(cr);
	cairo_surface_finish(sf);
	cairo_surface_destroy(sf);
	return 0;
}
int summary_write_file(const NsScore *sc, const NsCounts *c)
{
	char p[700], b[600];
	snprintf(p, sizeof p, "%s/summary.json", ns_data_dir());
	snprintf(b, sizeof b, "{\"time\":%ld,\"score\":%d,\"grade\":\"%c\",\"devices\":%d,\"conflicts\":%d,\"policy\":%d,\"anomalies\":%d,\"packet_anomalies\":%d,\"critical\":%d,\"high\":%d}\n", (long)time(NULL), sc->overall, sc->grade, c->total, c->nconf, c->npol, c->nano, c->npkt, sc->ncrit, sc->nhigh);
	return ns_atomic_write(p, b, strlen(b));
}
