/* SPDX-License-Identifier: GPL-3.0-or-later */
/* topology.c — 叢集架構圖（被 pomelo-cluster.c #include）
 *
 * 一張圖讓人一眼看懂：上面是主控台（這台電腦），中間一排 Server（控制平面；三台以上畫成 etcd 環），下面一排 Client（工作節點），
 * 每台的方塊上掛角色標籤（NFS 儲存、資料庫、Redis、映像庫）；有連線時顯示 Ready／NotReady 與 CPU、記憶體的用量條。
 * 精靈裡勾角色時即時重畫（規劃中），儀表板用叢集的真實狀態。畫成 cairo surface 交給 pm_ui_image 顯示。 */

#define C_SERVER 0x4a78f5
#define C_CLIENT 0x3ccf7a
#define C_NFS    0xb08968
#define C_DB     0x9b59b6
#define C_REDIS  0xff6b81
#define C_REG    0xff9f43
#define C_CONSOLE 0x8e8e93

typedef struct {
	char name[80], sub[80];
	int server, client, nfs, db, redis, reg;
	int live;              /* 0 規劃中、1 Ready、2 NotReady */
	int cpu, mem;          /* 百分比 */
} TNode;

static void tp_rgb(cairo_t *cr, unsigned c, double a)
{
	cairo_set_source_rgba(cr, ((c >> 16) & 255) / 255.0, ((c >> 8) & 255) / 255.0, (c & 255) / 255.0, a);
}

/* 小圓角標籤 */
static double tp_chip(cairo_t *cr, double x, double y, const char *text, unsigned color)
{
	pm_font(cr, 9.5, 1);
	double w = pm_textw(cr, text) + 12;
	pm_rrect(cr, x, y, w, 16, 8, 8);
	tp_rgb(cr, color, 0.18);
	cairo_fill(cr);
	tp_rgb(cr, color, 1);
	pm_text(cr, x + 6, y + 8, text);
	return w + 4;
}

/* 一台機器的方塊 */
static void tp_box(cairo_t *cr, double x, double y, double w, double h, const TNode *n, unsigned color, const char *kind)
{
	/* 底 */
	pm_rrect(cr, x, y, w, h, 10, 10);
	cairo_set_source_rgb(cr, pm_dark ? 0.16 : 1, pm_dark ? 0.16 : 1, pm_dark ? 0.17 : 1);
	cairo_fill_preserve(cr);
	if (n->live == 2) cairo_set_source_rgb(cr, 0.88, 0.19, 0.34);
	else tp_rgb(cr, color, 0.55);
	cairo_set_line_width(cr, n->live == 2 ? 2 : 1.2);
	cairo_stroke(cr);
	/* 頂端色條 */
	cairo_save(cr);
	pm_rrect(cr, x, y, w, 22, 10, 0);
	cairo_clip(cr);
	tp_rgb(cr, color, pm_dark ? 0.55 : 0.85);
	cairo_rectangle(cr, x, y, w, 22);
	cairo_fill(cr);
	cairo_restore(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	pm_font(cr, 10, 1);
	pm_text(cr, x + 9, y + 11, kind);
	/* 狀態燈 */
	if (n->live) {
		cairo_arc(cr, x + w - 12, y + 11, 4.5, 0, 2 * M_PI);
		cairo_set_source_rgb(cr, n->live == 1 ? 0.24 : 0.88, n->live == 1 ? 0.81 : 0.19, n->live == 1 ? 0.48 : 0.34);
		cairo_fill(cr);
		cairo_arc(cr, x + w - 12, y + 11, 4.5, 0, 2 * M_PI);
		cairo_set_source_rgba(cr, 1, 1, 1, 0.9);
		cairo_set_line_width(cr, 1.2);
		cairo_stroke(cr);
	}
	/* 名稱與說明 */
	pm_rgb(cr, T->text);
	pm_font(cr, 12.5, 1);
	char nm[80];
	snprintf(nm, sizeof nm, "%.*s", (int)pm_text_fit(cr, n->name, strlen(n->name), w - 18), n->name);
	pm_text(cr, x + 9, y + 36, nm);
	pm_rgb(cr, T->dim);
	pm_font(cr, 9.5, 0);
	char sb[80];
	snprintf(sb, sizeof sb, "%.*s", (int)pm_text_fit(cr, n->sub, strlen(n->sub), w - 18), n->sub);
	pm_text(cr, x + 9, y + 51, sb);
	/* 角色標籤 */
	double cx = x + 9, cy = y + 60;
	if (n->nfs) cx += tp_chip(cr, cx, cy, "NFS", C_NFS);
	if (n->db) cx += tp_chip(cr, cx, cy, "DB", C_DB);
	if (n->redis) cx += tp_chip(cr, cx, cy, "Redis", C_REDIS);
	if (n->reg) cx += tp_chip(cr, cx, cy, "Registry", C_REG);
	if (n->server && n->client) cx += tp_chip(cr, cx, cy, "+Client", C_CLIENT);
	/* 用量條 */
	if (n->live == 1) {
		double bx = x + 9, by = y + h - 12, bw = w - 18;
		pm_font(cr, 8.5, 0);
		pm_rgb(cr, T->dim);
		pm_text(cr, bx, by - 6, "CPU");
		pm_text(cr, bx + bw / 2 + 4, by - 6, "RAM");
		double half = bw / 2 - 6;
		pm_rrect(cr, bx + 24, by - 8, half - 24, 5, 2.5, 2.5); tp_rgb(cr, color, 0.15); cairo_fill(cr);
		pm_rrect(cr, bx + 24, by - 8, (half - 24) * CLAMP(n->cpu, 0, 100) / 100.0, 5, 2.5, 2.5); tp_rgb(cr, n->cpu > 85 ? 0xe03157 : color, 1); cairo_fill(cr);
		pm_rrect(cr, bx + bw / 2 + 30, by - 8, half - 26, 5, 2.5, 2.5); tp_rgb(cr, color, 0.15); cairo_fill(cr);
		pm_rrect(cr, bx + bw / 2 + 30, by - 8, (half - 26) * CLAMP(n->mem, 0, 100) / 100.0, 5, 2.5, 2.5); tp_rgb(cr, n->mem > 85 ? 0xe03157 : color, 1); cairo_fill(cr);
	}
}

/* 畫一條帶小圓點的連線 */
static void tp_link(cairo_t *cr, double x1, double y1, double x2, double y2, unsigned color, int dashed)
{
	tp_rgb(cr, color, 0.45);
	cairo_set_line_width(cr, 1.5);
	if (dashed) { double d[] = { 4, 4 }; cairo_set_dash(cr, d, 2, 0); }
	cairo_move_to(cr, x1, y1);
	/* 彎一下比較好看 */
	cairo_curve_to(cr, x1, (y1 + y2) / 2, x2, (y1 + y2) / 2, x2, y2);
	cairo_stroke(cr);
	cairo_set_dash(cr, NULL, 0, 0);
	cairo_arc(cr, x2, y2, 2.5, 0, 2 * M_PI);
	tp_rgb(cr, color, 0.8);
	cairo_fill(cr);
}

/* 從叢集設定（規劃中或已建好）＋即時狀態整理成要畫的節點 */
static int tp_collect(const Cluster *c, const KState *k, TNode *out, int max)
{
	int n = 0;
	if (c && c->nn) {
		for (int i = 0; i < c->nn && n < max; i++) {
			const Node *nd = &c->n[i];
			int any = 0;
			for (int r = 0; r < R_NROLE; r++) any |= nd->roles[r];
			if (!any) continue;
			TNode *t = &out[n];
			memset(t, 0, sizeof *t);
			snprintf(t->name, sizeof t->name, "%s", nd->hostname[0] ? nd->hostname : nd->host);
			if (nd->ip[0] && strcmp(nd->ip, t->name)) snprintf(t->sub, sizeof t->sub, "%s", nd->ip);
			else if (strcmp(nd->host, t->name)) snprintf(t->sub, sizeof t->sub, "%s", nd->host);
			else if (nd->probed) snprintf(t->sub, sizeof t->sub, _("%d 核 %d GB"), nd->cpu, (nd->mem_mb + 512) / 1024);
			t->server = nd->roles[R_SERVER]; t->client = nd->roles[R_CLIENT]; t->nfs = nd->roles[R_NFS];
			t->db = nd->roles[R_DB]; t->redis = nd->roles[R_REDIS]; t->reg = nd->roles[R_REGISTRY];
			if (k && k->ok) {
				for (int j = 0; j < k->nnode; j++) {
					if (strcmp(k->node[j].name, nd->hostname) && strcmp(k->node[j].name, nd->host)) continue;
					t->live = k->node[j].ready ? 1 : 2;
					t->cpu = k->node[j].cpu_pct; t->mem = k->node[j].mem_pct;
				}
				if (!t->live) t->live = 2;   /* 叢集裡沒有這台 */
			}
			n++;
		}
	} else if (k && k->ok) {
		/* 匯入的叢集：只知道叢集裡有哪些節點 */
		for (int j = 0; j < k->nnode && n < max; j++) {
			TNode *t = &out[n];
			memset(t, 0, sizeof *t);
			snprintf(t->name, sizeof t->name, "%s", k->node[j].name);
			snprintf(t->sub, sizeof t->sub, "%s", k->node[j].version);
			t->server = strstr(k->node[j].roles, "server") != NULL;
			t->client = !t->server || strstr(k->node[j].roles, "client") != NULL;
			t->nfs = strstr(k->node[j].roles, "nfs") != NULL; t->db = strstr(k->node[j].roles, "db") != NULL;
			t->redis = strstr(k->node[j].roles, "redis") != NULL; t->reg = strstr(k->node[j].roles, "registry") != NULL;
			t->live = k->node[j].ready ? 1 : 2;
			t->cpu = k->node[j].cpu_pct; t->mem = k->node[j].mem_pct;
			n++;
		}
	}
	return n;
}

/* 畫整張圖；回傳 surface（呼叫者 destroy）。h 會依內容決定（*hout） */
static cairo_surface_t *topology_draw(const Cluster *c, const KState *k, int w, int *hout)
{
	TNode nodes[MAXN * 2];
	int n = tp_collect(c, k, nodes, MAXN * 2);
	int ns = 0, nc = 0;
	for (int i = 0; i < n; i++) { if (nodes[i].server) ns++; else nc++; }
	double bh = 112, gap = 36, top = 14, ch0 = 34;
	double y0 = top + ch0 + 26;
	int h = (int)(y0 + (ns ? bh : 0) + (ns && nc ? gap : 0) + (nc ? bh : 0) + 16);
	if (n == 0) h = 80;
	*hout = h;
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	cairo_t *cr = cairo_create(s);
	/* 背景：卡片 */
	cairo_set_source_rgb(cr, pm_dark ? 0.11 : 0.965, pm_dark ? 0.11 : 0.965, pm_dark ? 0.12 : 0.975);
	cairo_paint(cr);
	/* 淡淡的格線 */
	cairo_set_source_rgba(cr, pm_dark ? 1 : 0, pm_dark ? 1 : 0, pm_dark ? 1 : 0, 0.035);
	cairo_set_line_width(cr, 1);
	for (int gx = 20; gx < w; gx += 20) { cairo_move_to(cr, gx + 0.5, 0); cairo_line_to(cr, gx + 0.5, h); }
	for (int gy = 20; gy < h; gy += 20) { cairo_move_to(cr, 0, gy + 0.5); cairo_line_to(cr, w, gy + 0.5); }
	cairo_stroke(cr);
	if (n == 0) {
		pm_rgb(cr, T->dim);
		pm_font(cr, 11, 0);
		pm_text(cr, 16, h / 2.0, _("還沒有節點"));
		cairo_destroy(cr);
		return s;
	}
	/* 主控台：左上角的小方塊 */
	double cw = 118, ch = ch0, cx = 16, cy = top;
	pm_rrect(cr, cx, cy, cw, ch, 8, 8);
	cairo_set_source_rgb(cr, pm_dark ? 0.16 : 1, pm_dark ? 0.16 : 1, pm_dark ? 0.17 : 1);
	cairo_fill_preserve(cr);
	tp_rgb(cr, C_CONSOLE, 0.6);
	cairo_set_line_width(cr, 1.2);
	cairo_stroke(cr);
	/* 小螢幕圖 */
	tp_rgb(cr, C_CONSOLE, 1);
	pm_rrect(cr, cx + 10, cy + 9, 16, 11, 2, 2); cairo_set_line_width(cr, 1.5); cairo_stroke(cr);
	cairo_move_to(cr, cx + 14, cy + 24); cairo_line_to(cr, cx + 22, cy + 24); cairo_stroke(cr);
	pm_rgb(cr, T->text);
	pm_font(cr, 11, 1);
	pm_text(cr, cx + 33, cy + ch / 2, _("主控台"));
	/* 右上角：一句總結 */
	char summ[160];
	if (ns >= 3) snprintf(summ, sizeof summ, _("%d 台 Server 高可用　%d 台 Client"), ns, nc);
	else if (ns) snprintf(summ, sizeof summ, _("%d 台 Server　%d 台 Client"), ns, nc);
	else snprintf(summ, sizeof summ, _("%d 個節點"), n);
	pm_font(cr, 10.5, 0);
	pm_rgb(cr, T->dim);
	pm_text(cr, w - 16 - pm_textw(cr, summ), cy + ch / 2, summ);
	/* 兩排：Server、Client */
	double rowy[2];
	int rown[2] = { ns, nc };
	rowy[0] = y0;
	rowy[1] = ns ? y0 + bh + gap : y0;
	double sx[MAXN * 2], sy[MAXN * 2], sw[MAXN * 2];
	for (int row = 0; row < 2; row++) {
		int cnt = rown[row];
		if (!cnt) continue;
		double avail = w - 32, bw = MIN(170, (avail - (cnt - 1) * 14) / cnt), x = 16 + (avail - (bw * cnt + (cnt - 1) * 14)) / 2;
		int idx = 0;
		for (int i = 0; i < n; i++) {
			if ((row == 0) != (nodes[i].server != 0)) continue;
			sx[i] = x + idx * (bw + 14); sy[i] = rowy[row]; sw[i] = bw;
			idx++;
		}
	}
	/* 連線：主控台 → 每台 Server（沒有 Server 就連到 Client）；Server ↔ Client */
	for (int i = 0; i < n; i++) {
		if (nodes[i].server || !ns) tp_link(cr, cx + cw / 2, cy + ch, sx[i] + sw[i] / 2, sy[i], C_CONSOLE, 0);
	}
	if (ns && nc) {
		/* 從 Server 排的中間拉到每台 Client */
		double mid = 0;
		int cntm = 0;
		for (int i = 0; i < n; i++) if (nodes[i].server) { mid += sx[i] + sw[i] / 2; cntm++; }
		mid /= cntm;
		for (int i = 0; i < n; i++) if (!nodes[i].server) tp_link(cr, mid, rowy[0] + bh, sx[i] + sw[i] / 2, sy[i], C_SERVER, 1);
	}
	/* etcd 環：三台以上 Server 之間畫一條虛線 */
	if (ns >= 3) {
		double x1 = 1e9, x2 = -1e9;
		for (int i = 0; i < n; i++) if (nodes[i].server) { if (sx[i] < x1) x1 = sx[i]; if (sx[i] + sw[i] > x2) x2 = sx[i] + sw[i]; }
		tp_rgb(cr, C_SERVER, 0.5);
		double d[] = { 3, 3 };
		cairo_set_dash(cr, d, 2, 0);
		cairo_set_line_width(cr, 1.2);
		pm_rrect(cr, x1 - 7, rowy[0] - 7, x2 - x1 + 14, bh + 14, 14, 14);
		cairo_stroke(cr);
		cairo_set_dash(cr, NULL, 0, 0);
		pm_font(cr, 9, 1);
		tp_rgb(cr, C_SERVER, 0.9);
		pm_text(cr, x1 - 2, rowy[0] - 14, _("控制平面（etcd 高可用）"));
	} else if (ns) {
		pm_font(cr, 9, 1);
		tp_rgb(cr, C_SERVER, 0.9);
		double x1 = 1e9;
		for (int i = 0; i < n; i++) if (nodes[i].server && sx[i] < x1) x1 = sx[i];
		pm_text(cr, x1, rowy[0] - 12, _("控制平面"));
	}
	if (nc) {
		pm_font(cr, 9, 1);
		tp_rgb(cr, C_CLIENT, 0.95);
		double x1 = 1e9;
		for (int i = 0; i < n; i++) if (!nodes[i].server && sx[i] < x1) x1 = sx[i];
		pm_text(cr, x1, rowy[1] - 12, _("工作節點"));
	}
	for (int i = 0; i < n; i++) tp_box(cr, sx[i], sy[i], sw[i], bh, &nodes[i], nodes[i].server ? C_SERVER : C_CLIENT, nodes[i].server ? "Server" : "Client");
	cairo_destroy(cr);
	return s;
}

/* 放進畫面 */
static void ui_topology(PmUI *u, const Cluster *c, const KState *k)
{
	int w = u->cw, h = 0;
	cairo_surface_t *s = topology_draw(c, k, w, &h);
	pm_ui_image(u, s, w, h);
	cairo_surface_destroy(s);
}
