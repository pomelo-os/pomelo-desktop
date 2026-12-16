/* SPDX-License-Identifier: GPL-3.0-or-later */
/* topo.h — 拓樸圖：圖形資料、分層佈局（確定性）、命中測試、繪製（GUI 與無頭匯出共用） */
#ifndef NS_TOPO_H
#define NS_TOPO_H
#include "ns.h"
#include <cairo/cairo.h>

enum { TK_INTERNET, TK_GATEWAY, TK_SWITCH, TK_AP, TK_DEVICE, TK_HUB, TK_GROUP, TK_UNKNOWN_UP };
enum { TS_OK, TS_NEW, TS_WARN, TS_BAD, TS_GONE, TS_UNKNOWN };           /* 綠、藍、橘、紅、灰、紫 */
typedef struct {
	int dev;                      /* NsDevs 索引；-1＝虛擬節點 */
	int kind, state, cat, layer, parent;
	char label[72], sub[56], badge[16];
	double x, y, w, h;
	int nchild, collapsed, hidden, hl, dim;
	int danger;                   /* 危險埠警示 */
	int anomaly, policy, packet;
	int has_new;                  /* 與上次比較：新增 */
	int pinned;                   /* 使用者拖曳過（位置已記住） */
	int chg;                      /* 比較模式：換了上游連線或換了 IP */
} TNode;
typedef struct { int a, b, confirmed, bad, changed; char label[48]; } TEdge;
typedef struct { TNode *n; int nn, cap; TEdge *e; int ne, ecap; double minx, miny, maxx, maxy; int mode; int summarized; } TGraph;
typedef struct { int mode; int only_cat; int only_bad; int only_new; int focus_dev; char query[64]; int show_legend; int anonymize; int compare; double zoom, panx, pany; int collapsed_all; int emph; double pulse; int sel;
	const unsigned char *selmask; int sel_only;     /* 多選：選取的節點遮罩；sel_only＝只畫選取的節點與它們的上游路徑（匯出選取） */
	int drop1;                                       /* 拖曳中的放置目標（節點索引＋1；0＝無） */
	double box[4]; int box_on;                       /* 框選矩形（圖座標） */
} TView;

void tg_free(TGraph *g);
void tg_build(TGraph *g, NsDevs *s, const NsFindings *F, int mode);     /* mode 0 網路階層、1 位置 */
void tg_build_problems(TGraph *g, NsDevs *s, const NsFindings *F);   /* 總覽用：只留問題節點與上游路徑 */
void tg_layout(TGraph *g, double view_w);
void tg_bounds(TGraph *g);                                                  /* 重算外框（拖曳後） */
const char *tg_node_key(const TGraph *g, const NsDevs *s, int i, char *out, size_t n);   /* 節點的持久鍵（MAC／IP／g:位置）；沒有則 NULL */
int tg_pos_apply(TGraph *g, const NsDevs *s);                               /* 套用記住的位置；回傳套用數 */
int tg_pos_set(const TGraph *g, const NsDevs *s, const int *nodes, int cnt);   /* 記住這些節點目前的位置（原子寫入） */
int tg_pos_clear(int mode, const char *only_key);                          /* 清除自訂位置（重新排列）；only_key＝NULL 清全部 */
int tg_hit(const TGraph *g, double x, double y);                          /* 圖座標；回傳節點索引或 -1 */
int tg_path_to_gw(const TGraph *g, int node, int *out, int max);          /* 節點 → 閘道 → 網際網路的路徑 */
void tg_state_color(int state, int dark, double *r, double *gc, double *b);
const char *tg_state_name(int state);
void tg_draw(cairo_t *cr, const TGraph *g, const NsDevs *s, const TView *v, double w, double h, int dark, const char *family);
int tg_export(const TGraph *g, const NsDevs *s, const TView *v, const char *path, const char *fmt, const char *title);  /* png、svg、pdf、json；0 成功 */
void tg_fit(const TGraph *g, double w, double h, double *zoom, double *px, double *py);
double tg_overlap_ratio(const TGraph *g);                                  /* 節點重疊率（測試用） */
#endif
