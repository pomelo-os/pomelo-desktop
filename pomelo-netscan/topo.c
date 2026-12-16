/* SPDX-License-Identifier: GPL-3.0-or-later */
/* topo.c — 拓樸推論（上游交換器與埠、位置群組）與圖形資料建立、分層佈局
 *
 * 誠實說明：這是「網路上的相對位置」，不是實體位置。
 *  - 有確定證據的連線（實線）：SNMP 交換器的 MAC 位址表（哪個 MAC 在哪個埠）、LLDP／CDP 鄰居（本機直接接的交換器）、SNMP 的 LLDP 鄰居表。
 *  - 沒有證據的連線（虛線）：依躍點數與設備類別推論——沒有二層資訊時，只能畫「設備→閘道」的推論，不代表真的接在閘道上。
 *  - 一個交換器埠後面有很多 MAC，且其中有 AP／消費級分享器，推論那裡有集線器或 AP（虛擬節點）。
 */
#include "topo.h"
#include <ctype.h>
#include <math.h>
#include <unistd.h>

/* ---------------------------------------------------------------- 位置與上游推論 */
static int is_switch(const NsDev *d) { return d->cat == NS_CAT_SWITCH || (d->flags & NS_F_SWITCHMGMT); }
static void name_hint(NsDev *d)
{
	/* 主機名稱常含房間、樓層或人名：只當「自述位置的線索」 */
	const char *n = d->name;
	if (!n[0] || d->loc_self[0]) return;
	for (const char *p = n; *p; p++) {
		if ((p == n || !isalnum((unsigned char)p[-1])) && isdigit((unsigned char)*p)) {
			const char *q = p;
			while (isdigit((unsigned char)*q)) q++;
			if ((*q == 'f' || *q == 'F') && !isalnum((unsigned char)q[1])) { snprintf(d->loc_self, sizeof d->loc_self, _("主機名稱含樓層線索「%.*s」"), (int)(q + 1 - p), p); return; }
		}
		if ((p == n || !isalnum((unsigned char)p[-1])) && !strncasecmp(p, "room", 4)) { snprintf(d->loc_self, sizeof d->loc_self, "%s", _("主機名稱含房間線索")); return; }
	}
}

void topo_infer(NsDevs *s)
{
	NsEnv *e = &s->env;
	/* 1. 本機直接接的交換器：被動 LLDP／CDP（自己的上游） */
	NsDev *self = NULL;
	for (int i = 0; i < s->n; i++) if (s->d[i]->flags & NS_F_SELF) self = s->d[i];
	for (int i = 0; i < s->n; i++) {
		NsDev *d = s->d[i];
		for (int k = 0; k < d->nev; k++) {
			if (strcmp(d->ev[k].key, "sysname") || (strcmp(d->ev[k].src, "LLDP") && strcmp(d->ev[k].src, "CDP"))) continue;
			const char *pid = nd_ev_get(d, d->ev[k].src, "portid");
			if (self && !self->uplink[0]) { snprintf(self->uplink, sizeof self->uplink, "%s / %s", d->ev[k].val, pid ? pid : "?"); snprintf(self->group, sizeof self->group, "port:%s:%s", d->ev[k].val, pid ? pid : "?"); nd_ev(self, "LLDP", "uplink", "%s / %s", d->ev[k].val, pid ? pid : "?"); }
			if (d->cat == NS_CAT_UNKNOWN || d->cat == NS_CAT_ROUTER) {}
			d->flags |= NS_F_SWITCHMGMT;
		}
	}
	/* 2. SNMP MAC 位址表：每個 MAC 選「該埠上 MAC 最少」的交換器埠（最接近設備的那個埠） */
	for (int i = 0; i < s->n; i++) {
		NsDev *d = s->d[i];
		if (!d->mac[0] || (d->flags & NS_F_GONE)) continue;
		uint8_t m[6];
		if (ns_mac_parse(d->mac, m)) continue;
		int best_sw = -1, best_port = -1, best_cnt = 1 << 30;
		for (int f = 0; f < e->nfdb; f++) {
			NsFdb *fd = &e->fdb[f];
			for (int k = 0; k < fd->nfdb; k++) {
				if (memcmp(fd->fdb[k].mac, m, 6)) continue;
				int port = fd->fdb[k].port, cnt = 0;
				for (int q = 0; q < fd->nfdb; q++) if (fd->fdb[q].port == port) cnt++;
				if (cnt < best_cnt) { best_cnt = cnt; best_sw = f; best_port = port; }
			}
		}
		if (best_sw >= 0) {
			NsFdb *fd = &e->fdb[best_sw];
			const char *pn = best_port < fd->nport ? fd->portname[best_port] : "?";
			snprintf(d->uplink, sizeof d->uplink, "%s / %s", fd->sw_name, pn);
			snprintf(d->group, sizeof d->group, "%s:%s:%s", ns_is_wifi_port(pn) ? "ap" : "port", fd->sw_name, pn);   /* 無線埠 → AP 群組（同 AP 推論 60%） */
			nd_ev(d, "SNMP", "fdb", "在交換器 %s 的埠 %s（該埠共學到 %d 個 MAC）", fd->sw_name, pn, best_cnt);
		}
	}
	/* 2b. AP 的無線用戶端清單（MikroTik 註冊表）：比交換器 MAC 位址表更精確，覆蓋前面的結果 */
	for (int a = 0; a < e->napc; a++) {
		NsApc *ac = &e->apc[a];
		for (int k = 0; k < ac->n; k++) {
			char mac[18];
			snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x", ac->cl[k].mac[0], ac->cl[k].mac[1], ac->cl[k].mac[2], ac->cl[k].mac[3], ac->cl[k].mac[4], ac->cl[k].mac[5]);
			NsDev *d = nd_find_mac(s, mac);
			if (!d || d == nd_find_ip(s, ac->ap_ip)) continue;
			snprintf(d->uplink, sizeof d->uplink, "%s / %s", ac->ap_name, ac->cl[k].iface);
			snprintf(d->group, sizeof d->group, "ap:%s:%s", ac->ap_name, ac->cl[k].iface);
			nd_ev(d, "SNMP", "ap-client", "在 AP %s 的無線介面 %s（%s 註冊表，訊號 %d dBm）", ac->ap_name, ac->cl[k].iface, ac->vendor, ac->cl[k].signal);
		}
	}
	/* 3. 名稱線索 */
	for (int i = 0; i < s->n; i++) name_hint(s->d[i]);
	topo_labels_infer(s);
}

/* 以使用者標註推論同群組設備的位置 */
void topo_labels_infer(NsDevs *s)
{
	for (int i = 0; i < s->n; i++) if (!s->d[i]->group[0] && s->d[i]->uplink[0]) {   /* 從快取載入時沒有 MAC 位址表，由上游字串還原群組 */
		const char *sl = strstr(s->d[i]->uplink, " / ");
		snprintf(s->d[i]->group, sizeof s->d[i]->group, "%s:%s", sl && ns_is_wifi_port(sl + 3) ? "ap" : "port", s->d[i]->uplink);
	}
	for (int i = 0; i < s->n; i++) {
		NsDev *d = s->d[i];
		d->loc_guess[0] = 0; d->loc_conf = 0; d->loc_why[0] = 0;
		if (d->l_loc[0] || !d->group[0]) continue;
		/* 同群組已標註的位置：取最多的那個 */
		char best[96] = "";
		int bn = 0, tot = 0, lab = 0;
		for (int j = 0; j < s->n; j++) {
			NsDev *o = s->d[j];
			if (o == d || strcmp(o->group, d->group)) continue;
			tot++;
			if (!o->l_loc[0]) continue;
			lab++;
			int c = 0;
			for (int k = 0; k < s->n; k++) if (!strcmp(s->d[k]->group, d->group) && !strcmp(s->d[k]->l_loc, o->l_loc)) c++;
			if (c > bn) { bn = c; ns_cpy(best, sizeof best, o->l_loc); }
		}
		if (!bn) continue;
		int conf = !strncmp(d->group, "port:", 5) ? 70 : !strncmp(d->group, "ap:", 3) ? 60 : 35;
		if (tot > 12) conf -= 15;
		if (lab * 2 < tot) conf -= 10;
		if (conf < 20) continue;
		snprintf(d->loc_guess, sizeof d->loc_guess, "%s", best);
		d->loc_conf = conf;
		snprintf(d->loc_why, sizeof d->loc_why, _("依據：和已標註設備在同一群組（%s），其中 %d／%d 台標了「%s」。這是推論，不是 GPS。"), d->uplink[0] ? d->uplink : d->group, bn, tot + 1, best);
	}
}

/* ---------------------------------------------------------------- 圖形 */
void tg_free(TGraph *g) { free(g->n); free(g->e); memset(g, 0, sizeof *g); }
static int add_node(TGraph *g, int dev, int kind, const char *label, const char *sub)
{
	if (g->nn == g->cap) { int nc = g->cap ? g->cap * 2 : 64; TNode *nn = realloc(g->n, (size_t)nc * sizeof *nn); if (!nn) return -1; g->n = nn; g->cap = nc; }
	TNode *n = &g->n[g->nn];
	memset(n, 0, sizeof *n);
	n->dev = dev; n->kind = kind; n->parent = -1;
	ns_cpy(n->label, sizeof n->label, label ? label : "");
	ns_cpy(n->sub, sizeof n->sub, sub ? sub : "");
	n->w = 144; n->h = 56;
	return g->nn++;
}
static void add_edge(TGraph *g, int a, int b, int confirmed, const char *label)
{
	if (g->ne == g->ecap) { int nc = g->ecap ? g->ecap * 2 : 64; TEdge *ne = realloc(g->e, (size_t)nc * sizeof *ne); if (!ne) return; g->e = ne; g->ecap = nc; }
	TEdge *e = &g->e[g->ne++];
	memset(e, 0, sizeof *e);
	e->a = a; e->b = b; e->confirmed = confirmed;
	ns_cpy(e->label, sizeof e->label, label ? label : "");
	g->n[b].parent = a;
	g->n[a].nchild++;
}
static int dev_state(const NsDev *d, const NsFindings *F)
{
	if (d->flags & NS_F_GONE) return TS_GONE;
	int bad = 0, warn = 0;
	if (F) for (int i = 0; i < F->n; i++) {
		const NsFinding *f = &F->f[i];
		if (f->ignored || f->sev < 3) continue;
		for (int k = 0; k < f->ndev; k++) if ((f->macs[k][0] && !strcmp(f->macs[k], d->mac)) || (!f->macs[k][0] && !strcmp(f->ips[k], d->ip))) { if (f->sev >= 4) bad = 1; else warn = 1; }
	}
	if ((d->flags & NS_F_CONFLICT) || bad) return TS_BAD;
	if (d->anom_score >= 50 && !(d->flags & NS_F_KNOWN)) return TS_UNKNOWN;
	if (warn || d->pol_bad || d->anom_score >= 30) return TS_WARN;
	if (d->flags & NS_F_NEW) return TS_NEW;
	return TS_OK;
}
static int node_for_dev(TGraph *g, NsDevs *s, int di, const NsFindings *F)
{
	NsDev *d = s->d[di];
	char lab[72], sub[56], t[100];
	ns_dev_title(d, t, sizeof t);
	ns_cpy(lab, sizeof lab, t);
	snprintf(sub, sizeof sub, "%s", d->ip[0] ? d->ip : d->mac);
	int kind = (d->flags & NS_F_GW) ? TK_GATEWAY : d->cat == NS_CAT_AP ? TK_AP : is_switch(d) ? TK_SWITCH : TK_DEVICE;
	int id = add_node(g, di, kind, lab, sub);
	if (id < 0) return -1;
	TNode *n = &g->n[id];
	n->cat = d->cat; n->state = dev_state(d, F);
	n->anomaly = d->anom_score >= 30; n->policy = d->pol_bad > 0;
	n->danger = nd_find_port(d, 23, 0) != NULL || (nd_find_port(d, 445, 0) && d->cat == NS_CAT_PRINTER);
	n->has_new = !!(d->flags & NS_F_NEW);
	n->chg = !!(d->flags & (NS_F_LINKCHG | NS_F_IPCHG));
	return id;
}
static int cmp_dev_order(const void *a, const void *b)
{
	const NsDev *x = *(NsDev *const *)a, *y = *(NsDev *const *)b;
	if (x->cat != y->cat) return x->cat - y->cat;
	uint32_t ia = 0, ib = 0;
	ns_ip_parse(x->ip, &ia); ns_ip_parse(y->ip, &ib);
	if (ia != ib) return ia < ib ? -1 : 1;
	return strcmp(x->mac, y->mac);
}

void tg_build(TGraph *g, NsDevs *s, const NsFindings *F, int mode)
{
	tg_free(g);
	g->mode = mode;
	int inet = add_node(g, -1, TK_INTERNET, _("網際網路／上游"), "");
	g->n[inet].state = TS_OK;
	if (mode == 1) {
		/* 位置視圖：每個位置（使用者標註、或推論）一個群組節點，設備掛在下面 */
		char names[64][96];
		int cnt[64] = { 0 }, nl = 0, inferred[64] = { 0 };
		int idx[2048];
		int ni = 0;
		(void)inet;
		for (int i = 0; i < s->n && ni < 2048; i++) idx[ni++] = i;
		int gid[64];
		for (int k = 0; k < ni; k++) {
			NsDev *d = s->d[idx[k]];
			const char *loc = d->l_loc[0] ? d->l_loc : d->loc_guess[0] ? d->loc_guess : "";
			int inf = !d->l_loc[0] && d->loc_guess[0];
			char key[96];
			snprintf(key, sizeof key, "%s", loc[0] ? loc : _("未知位置"));
			int f = -1;
			for (int q = 0; q < nl; q++) if (!strcmp(names[q], key)) f = q;
			if (f < 0 && nl < 64) { f = nl++; ns_cpy(names[f], sizeof names[f], key); inferred[f] = 0; gid[f] = add_node(g, -1, TK_GROUP, key, ""); }
			if (f >= 0) { cnt[f]++; if (inf) inferred[f] = 1; int nd = node_for_dev(g, s, idx[k], F); if (nd >= 0) add_edge(g, gid[f], nd, !inf && loc[0] ? 1 : 0, ""); }
		}
		for (int q = 0; q < nl; q++) { snprintf(g->n[gid[q]].sub, sizeof g->n[gid[q]].sub, "%d%s", cnt[q], inferred[q] ? _(" 台（含推論）") : _(" 台")); g->n[gid[q]].state = TS_OK; }
		for (int q = 0; q < nl; q++) g->n[gid[q]].parent = -1;
		return;
	}
	/* 階層視圖：網際網路 → 閘道 → 交換器 → 設備 */
	NsDev **order = malloc((size_t)(s->n + 1) * sizeof *order);
	for (int i = 0; i < s->n; i++) order[i] = s->d[i];
	qsort(order, (size_t)s->n, sizeof *order, cmp_dev_order);
	int *map = calloc((size_t)s->n + 1, sizeof *map);
	for (int i = 0; i < s->n; i++) map[i] = -1;
	int gw = -1;
	for (int pass = 0; pass < 2; pass++)
		for (int oi = 0; oi < s->n; oi++) {
			NsDev *d = order[oi];
			int di = -1;
			for (int k = 0; k < s->n; k++) if (s->d[k] == d) di = k;
			int kind = (d->flags & NS_F_GW) ? 0 : is_switch(d) ? 1 : 2;
			if (kind != pass || (d->flags & NS_F_HIDDEN)) continue;
			int id = node_for_dev(g, s, di, F);
			map[di] = id;
			if (pass == 0) { if (gw < 0) gw = id; add_edge(g, inet, id, 0, ""); }
		}
	if (gw < 0) { gw = add_node(g, -1, TK_GATEWAY, _("閘道（沒有掃描到）"), ""); g->n[gw].state = TS_UNKNOWN; add_edge(g, inet, gw, 0, ""); }
	/* 交換器 → 上游：有 LLDP 就連到那個交換器；否則推論連到閘道 */
	int unk = -1;
	for (int i = 0; i < s->n; i++) {
		if (map[i] < 0 || g->n[map[i]].kind != TK_SWITCH || g->n[map[i]].parent >= 0) continue;
		add_edge(g, gw, map[i], 0, "");
	}
	/* 設備：連到它的上游交換器埠（確認），沒有就掛在閘道（推論）或「未知上游」 */
	int have_l2 = s->env.nfdb > 0 || s->env.napc > 0;
	typedef struct { char key[80]; int node; int cnt; } Port;
	Port *ports = calloc(256, sizeof *ports);
	int np = 0;
	for (int oi = 0; oi < s->n; oi++) {
		NsDev *d = order[oi];
		int di = -1;
		for (int k = 0; k < s->n; k++) if (s->d[k] == d) di = k;
		if ((d->flags & NS_F_HIDDEN) || map[di] >= 0) continue;
		int id = node_for_dev(g, s, di, F);
		map[di] = id;
		int parent = gw, conf = 0;
		char lab[48] = "";
		if (d->uplink[0]) {
			char swn[64], pn[40];
			if (sscanf(d->uplink, "%63[^/] / %39[^\n]", swn, pn) == 2) {
				ns_trim(swn);
				int sw = -1;
				for (int k = 0; k < s->n; k++) if (map[k] >= 0 && (g->n[map[k]].kind == TK_SWITCH || g->n[map[k]].kind == TK_AP) && (!strcasecmp(s->d[k]->name, swn) || !strcmp(s->d[k]->ip, swn))) sw = map[k];
				if (sw >= 0) { parent = sw; conf = 1; snprintf(lab, sizeof lab, "%s", pn); }
			}
		} else if (have_l2 && d->hops == 0) { if (unk < 0) { unk = add_node(g, -1, TK_UNKNOWN_UP, _("未知上游"), ""); g->n[unk].state = TS_UNKNOWN; add_edge(g, gw, unk, 0, ""); } parent = unk; }
		add_edge(g, parent, id, conf, lab);
		if (d->flags & NS_F_LINKCHG) g->e[g->ne - 1].changed = 1;      /* 比較模式：上游連線和上次不一樣 */
		if (conf && lab[0]) {
			for (int p = 0; p < np; p++) if (!strcmp(ports[p].key, d->group)) { ports[p].cnt++; goto found; }
			if (np < 256) { ns_cpy(ports[np].key, sizeof ports[np].key, d->group); ports[np].cnt = 1; np++; }
		found:;
		}
	}
	/* 一個埠後面有 3 台以上 → 虛擬的「集線器或 AP」節點（推論） */
	for (int p = 0; p < np; p++) {
		if (ports[p].cnt < 3 || !strncmp(ports[p].key, "ap:", 3)) continue;     /* 已確認的 AP 不需要再推斷虛擬集線器 */
		int hub = -1, par = -1;
		for (int e = 0; e < g->ne; e++) {
			TNode *c = &g->n[g->e[e].b];
			if (c->dev >= 0 && !strcmp(s->d[c->dev]->group, ports[p].key) && g->e[e].confirmed) {
				if (hub < 0) {
					char t[72];
					snprintf(t, sizeof t, _("推斷有集線器或 AP（埠下 %d 台）"), ports[p].cnt);
					par = g->e[e].a;
					hub = add_node(g, -1, TK_HUB, t, g->e[e].label);
					g->n[hub].state = TS_OK;
					g->n[hub].parent = par;
					g->e[e].a = par;
				}
			}
		}
		if (hub >= 0) {
			add_edge(g, par, hub, 0, "");
			g->n[hub].parent = par;
			/* 把該埠的設備改掛到 hub：只改邊的起點（hub 節點的虛線連回交換器）*/
			for (int e = 0; e < g->ne; e++) {
				TNode *c = &g->n[g->e[e].b];
				if (c->dev >= 0 && !strcmp(s->d[c->dev]->group, ports[p].key) && g->e[e].confirmed && g->e[e].a == par) { g->e[e].a = hub; c->parent = hub; g->n[hub].nchild++; g->n[par].nchild--; }
			}
		}
	}
	free(ports); free(map); free(order);
}

/* ---------------------------------------------------------------- 分層佈局（確定性：同樣的資料每次一樣） */
static double CW = 160, CH = 78;
void tg_layout(TGraph *g, double view_w)
{
	(void)view_w;
	if (!g->nn) return;
	int nn = g->nn;
	/* 層：網際網路 0、閘道 1、交換器／未知上游／AP／hub 2、設備 3（群組視圖：群組 1、設備 2） */
	int *layer = calloc((size_t)nn, sizeof *layer);
	for (int i = 0; i < nn; i++) {
		int d = 0, p = g->n[i].parent;
		while (p >= 0 && d < 8) { d++; p = g->n[p].parent; }
		layer[i] = d;
		g->n[i].layer = d;
	}
	double *width = calloc((size_t)nn, sizeof *width);
	int *kids = malloc((size_t)(nn + 1) * sizeof *kids);
	int maxl = 0;
	for (int i = 0; i < nn; i++) if (layer[i] > maxl) maxl = layer[i];
	/* 自下而上算子樹寬度：葉子成群擺成方塊 */
	typedef struct { int cols, rows; } Blk;
	Blk *blk = calloc((size_t)nn, sizeof *blk);
	for (int l = maxl; l >= 0; l--)
		for (int i = 0; i < nn; i++) {
			if (layer[i] != l) continue;
			int nk = 0, leafkids = 0, branchkids = 0;
			for (int j = 0; j < nn; j++) if (g->n[j].parent == i) { kids[nk++] = j; if (g->n[j].nchild == 0) leafkids++; else branchkids++; }
			if (!nk) { width[i] = CW; continue; }
			double w = 0;
			for (int k = 0; k < nk; k++) if (g->n[kids[k]].nchild > 0) w += width[kids[k]];
			if (leafkids) {
				int cols = (int)ceil(sqrt((double)leafkids * 1.15));
				if (cols < 1) cols = 1;
				if (leafkids <= 6) cols = leafkids;
				if (g->summarized && cols > 3) cols = 3;          /* 總覽的縮小版：窄一點、高一點，縮放比例才大 */
				blk[i].cols = cols; blk[i].rows = (leafkids + cols - 1) / cols;
				w += cols * CW;
			}
			width[i] = w < CW ? CW : w;
		}
	/* 自上而下配置 */
	double *left = calloc((size_t)nn, sizeof *left);
	double xcur = 0;
	/* 每層的 y：葉子方塊有多行，所以累加 */
	double *y = calloc((size_t)nn, sizeof *y);
	char *placed = calloc((size_t)nn, 1);
	for (int i = 0; i < nn; i++) if (g->n[i].parent < 0) { left[i] = xcur; xcur += width[i] + 40; y[i] = 40; }
	for (int l = 0; l <= maxl; l++)
		for (int i = 0; i < nn; i++) {
			if (layer[i] != l) continue;
			TNode *n = &g->n[i];
			if (placed[i]) continue;        /* 葉子已經由父節點放在方塊裡 */
			n->x = left[i] + width[i] / 2 - n->w / 2;
			n->y = y[i];
			int nk = 0, leafi = 0;
			double lx = left[i];
			/* 先放有子節點的（分支），再放葉子方塊 */
			for (int j = 0; j < nn; j++) if (g->n[j].parent == i && g->n[j].nchild > 0) { left[j] = lx; lx += width[j]; y[j] = y[i] + CH + 44; }
			double leaf_left = lx;
			for (int j = 0; j < nn; j++) if (g->n[j].parent == i && g->n[j].nchild == 0) {
				int cols = blk[i].cols ? blk[i].cols : 1;
				int r = leafi / cols, c = leafi % cols;
				g->n[j].x = leaf_left + c * CW + (CW - g->n[j].w) / 2;
				g->n[j].y = y[i] + CH + 44 + r * CH;
				placed[j] = 1;
				leafi++; nk++;
			}
		}
	tg_bounds(g);
	free(placed); free(layer); free(width); free(kids); free(blk); free(left); free(y);
}
void tg_bounds(TGraph *g)
{
	g->minx = g->miny = 1e18; g->maxx = g->maxy = -1e18;
	for (int i = 0; i < g->nn; i++) {
		const TNode *n = &g->n[i];
		if (n->x < g->minx) g->minx = n->x;
		if (n->y < g->miny) g->miny = n->y;
		if (n->x + n->w > g->maxx) g->maxx = n->x + n->w;
		if (n->y + n->h > g->maxy) g->maxy = n->y + n->h;
	}
	if (!g->nn) g->minx = g->miny = g->maxx = g->maxy = 0;
}
int tg_hit(const TGraph *g, double x, double y)
{
	for (int i = g->nn - 1; i >= 0; i--) { const TNode *n = &g->n[i]; if (!n->hidden && x >= n->x && x <= n->x + n->w && y >= n->y && y <= n->y + n->h) return i; }
	return -1;
}
int tg_path_to_gw(const TGraph *g, int node, int *out, int max)
{
	int n = 0;
	while (node >= 0 && n < max) { out[n++] = node; node = g->n[node].parent; }
	return n;
}
double tg_overlap_ratio(const TGraph *g)
{
	int ov = 0;
	for (int i = 0; i < g->nn; i++)
		for (int j = i + 1; j < g->nn; j++) {
			const TNode *a = &g->n[i], *b = &g->n[j];
			if (a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h) ov++;
		}
	return g->nn > 1 ? (double)ov / g->nn : 0;
}

/* 總覽用的縮小版：只留「有問題的節點」、基礎設備（網際網路、閘道、交換器、AP、集線器）與它們的上游路徑；其餘正常的設備併成一個「其餘 N 台正常」的節點。
 * 節點少，縮放比例就大，一眼可讀。完整的圖在「拓樸圖」頁。 */
void tg_build_problems(TGraph *g, NsDevs *s, const NsFindings *F)
{
	TGraph full;
	memset(&full, 0, sizeof full);
	tg_build(&full, s, F, 0);
	tg_free(g);
	int nn = full.nn;
	char *keep = calloc((size_t)nn + 1, 1);
	int *hidden_cnt = calloc((size_t)nn + 1, sizeof *hidden_cnt), *map = malloc((size_t)(nn + 1) * sizeof *map);
	for (int i = 0; i < nn; i++) {
		const TNode *n = &full.n[i];
		int infra = n->kind != TK_DEVICE;
		int problem = n->state == TS_BAD || n->state == TS_WARN || n->state == TS_UNKNOWN || n->state == TS_NEW || n->state == TS_GONE;
		if (infra || problem) keep[i] = 1;
	}
	for (int i = 0; i < nn; i++) if (keep[i]) for (int p = full.n[i].parent, k = 0; p >= 0 && k < 16; p = full.n[p].parent, k++) keep[p] = 1;
	for (int i = 0; i < nn; i++) if (!keep[i] && full.n[i].parent >= 0) hidden_cnt[full.n[i].parent]++;
	g->mode = 0;
	g->summarized = 1;
	for (int i = 0; i < nn; i++) {
		map[i] = -1;
		if (!keep[i]) continue;
		map[i] = add_node(g, full.n[i].dev, full.n[i].kind, full.n[i].label, full.n[i].sub);
		TNode *d = &g->n[map[i]];
		*d = full.n[i];
		d->nchild = 0;
		d->parent = -1;
	}
	for (int e = 0; e < full.ne; e++) {
		int a = map[full.e[e].a], b = map[full.e[e].b];
		if (a < 0 || b < 0) continue;
		add_edge(g, a, b, full.e[e].confirmed, full.e[e].label);
	}
	for (int i = 0; i < nn; i++) {
		if (!keep[i] || !hidden_cnt[i]) continue;
		char t[80];
		snprintf(t, sizeof t, _("其餘 %d 台正常"), hidden_cnt[i]);
		int v = add_node(g, -1, TK_GROUP, t, _("（完整的圖在拓樸圖頁）"));
		g->n[v].state = TS_OK;
		add_edge(g, map[i], v, 0, "");
	}
	tg_free(&full);
	free(keep); free(hidden_cnt); free(map);
}

/* ---------------------------------------------------------------- 自訂節點位置（拖曳後記住）
 * 檔案：資料夾/topo-pos，每行「視圖\t鍵\tx\ty」；鍵是設備的 MAC（沒有就 IP）或位置方塊的「g:名稱」。
 * 寫入一律「寫暫存檔再 rename」，不會留下寫一半的檔案；重新排列＝刪掉該視圖的記錄。 */
typedef struct { int mode; char key[100]; double x, y; } PosRec;
static void pos_path(char *o, size_t n) { snprintf(o, n, "%s/topo-pos", ns_data_dir()); }
static int pos_read(PosRec **out)
{
	char p[700];
	pos_path(p, sizeof p);
	char *t = ns_read_file(p, NULL);
	*out = NULL;
	if (!t) return 0;
	int n = 0, cap = 0;
	for (char *ln = strtok(t, "\n"); ln; ln = strtok(NULL, "\n")) {
		PosRec r;
		memset(&r, 0, sizeof r);
		char *f[4];
		int k = 0;
		char *q = ln;
		while (k < 4) { f[k++] = q; char *tab = strchr(q, '\t'); if (!tab) break; *tab = 0; q = tab + 1; }
		if (k < 4 || !f[1][0]) continue;
		r.mode = atoi(f[0]); r.x = atof(f[2]); r.y = atof(f[3]);
		if (!(fabs(r.x) < 1e5 && fabs(r.y) < 1e5)) continue;
		ns_cpy(r.key, sizeof r.key, f[1]);
		if (n == cap) { cap = cap ? cap * 2 : 64; PosRec *nr = realloc(*out, (size_t)cap * sizeof **out); if (!nr) break; *out = nr; }
		(*out)[n++] = r;
	}
	free(t);
	return n;
}
static int pos_write(const PosRec *r, int n)
{
	char p[700], tmp[720];
	pos_path(p, sizeof p);
	snprintf(tmp, sizeof tmp, "%s.tmp.%d", p, (int)getpid());
	FILE *f = fopen(tmp, "w");
	if (!f) return -1;
	for (int i = 0; i < n; i++) fprintf(f, "%d\t%s\t%.1f\t%.1f\n", r[i].mode, r[i].key, r[i].x, r[i].y);
	if (fflush(f) || fsync(fileno(f))) { fclose(f); unlink(tmp); return -1; }
	fclose(f);
	if (rename(tmp, p)) { unlink(tmp); return -1; }
	return 0;
}
const char *tg_node_key(const TGraph *g, const NsDevs *s, int i, char *out, size_t n)
{
	const TNode *nd = &g->n[i];
	if (nd->dev >= 0 && nd->dev < s->n) { const NsDev *d = s->d[nd->dev]; ns_cpy(out, n, d->mac[0] ? d->mac : d->ip); return out[0] ? out : NULL; }
	if (nd->kind == TK_GROUP && nd->label[0]) { snprintf(out, n, "g:%s", nd->label); return out; }
	return NULL;
}
int tg_pos_apply(TGraph *g, const NsDevs *s)
{
	PosRec *r;
	int nr = pos_read(&r), hit = 0;
	for (int i = 0; i < g->nn && nr; i++) {
		char key[100];
		if (!tg_node_key(g, s, i, key, sizeof key)) continue;
		for (int k = 0; k < nr; k++) if (r[k].mode == g->mode && !strcmp(r[k].key, key)) { g->n[i].x = r[k].x; g->n[i].y = r[k].y; g->n[i].pinned = 1; hit++; }
	}
	free(r);
	if (hit) tg_bounds(g);
	return hit;
}
int tg_pos_set(const TGraph *g, const NsDevs *s, const int *nodes, int cnt)
{
	PosRec *r;
	int nr = pos_read(&r);
	for (int c = 0; c < cnt; c++) {
		char key[100];
		if (!tg_node_key(g, s, nodes[c], key, sizeof key)) continue;
		int k;
		for (k = 0; k < nr; k++) if (r[k].mode == g->mode && !strcmp(r[k].key, key)) break;
		if (k == nr) {
			PosRec *nrr = realloc(r, (size_t)(nr + 1) * sizeof *r);
			if (!nrr) continue;
			r = nrr; memset(&r[nr], 0, sizeof r[nr]); r[nr].mode = g->mode; ns_cpy(r[nr].key, sizeof r[nr].key, key); nr++;
		}
		r[k].x = g->n[nodes[c]].x; r[k].y = g->n[nodes[c]].y;
	}
	int rc = pos_write(r, nr);
	free(r);
	return rc;
}
int tg_pos_clear(int mode, const char *only_key)
{
	PosRec *r;
	int nr = pos_read(&r), w = 0;
	for (int i = 0; i < nr; i++) if (!(r[i].mode == mode && (!only_key || !strcmp(r[i].key, only_key)))) r[w++] = r[i];
	int rc = pos_write(r, w);
	free(r);
	return rc;
}
