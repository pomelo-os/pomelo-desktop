/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui.h — 主機醫生的畫面共用：配色與圖表（chart.c） */
#ifndef DR_UI_H
#define DR_UI_H
#include <pomelo.h>
#include "doctor.h"

typedef struct {
	unsigned bg, side, card, line, text, dim, faint, accent, good, warn, bad, grid, hover;
	int dark;
} DrPal;
void dr_pal_set(DrPal *p, int dark);
void dr_fillc(cairo_t *cr, unsigned c, double a);
unsigned dr_mix(unsigned a, unsigned b, double t);

enum { DR_FMT_NUM, DR_FMT_PCT, DR_FMT_SEC, DR_FMT_INT };
typedef struct {
	const char *title, *subtitle;
	int fmt;
	const time_t *t; const double *y; int n;
	time_t from, to;                 /* 橫軸的範圍（過去）；有預測時右邊會再延伸 */
	unsigned color;
	double ymin, ymax;               /* ymin == ymax：自動 */
	const int *anom; int nanom;      /* 異常點（索引） */
	double ref;                      /* 平常的水準（虛線；0＝不畫） */
	double limit;                    /* 上限線（例如 100%；0＝不畫） */
	int fc_on; double fc_y0, fc_slope, fc_slope_lo, fc_slope_hi, fc_future;   /* 預測：起點、每天斜率（中、悲觀、樂觀）、往右延伸幾天 */
	time_t sel;                      /* 選取的日期（0＝沒有） */
	int hover;                       /* 滑鼠指到的點（-1＝沒有） */
	const char *empty;               /* 沒有資料時顯示的字 */
	int big;                         /* 1＝大圖（字大一點） */
} DrChart;
void dr_chart_draw(cairo_t *cr, const DrPal *p, double x, double y, double w, double h, const DrChart *c);
int dr_chart_nearest(const DrChart *c, double x, double y, double w, double h, double mx, double my);   /* 最近的點索引；太遠回傳 -1 */
void dr_fmt_value(int fmt, double v, char *out, size_t n);
void dr_fmt_ago(time_t t, time_t now, char *out, size_t n);
#endif
