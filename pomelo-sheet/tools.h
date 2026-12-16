/* SPDX-License-Identifier: GPL-3.0-or-later */
/* tools.h — 填滿（拖曳小方塊、Ctrl+D／Ctrl+R、序列）與排序。純資料操作，不碰畫面。 */
#ifndef POMELO_SHEET_TOOLS_H
#define POMELO_SHEET_TOOLS_H
#include "sheet.h"

typedef enum { FILL_DOWN, FILL_UP, FILL_RIGHT, FILL_LEFT } FillDir;

/* 以來源矩形（r0..r1、c0..c1，含）往 dir 方向再填 count 格。
 * copy=0：自動判斷——數字依趨勢（只有一格就 +1）、「第1名」「項目3」這類結尾數字遞增、
 *         星期／月份／天干等清單接下去、公式搬相對參照；其他文字照樣重複。
 * copy=1：只複製（公式仍會搬相對參照）。 */
void fill_extend(Sheet *s, int r0, int r1, int c0, int c1, FillDir dir, int count, int copy);

/* 序列：從 (r0,c0) 起 count 格，值 = start + step * k，方向 dir（只有 DOWN／RIGHT） */
void fill_series(Sheet *s, int r0, int c0, FillDir dir, double start, double step, int count);

/* 排序：rect 內的列依 key1（欄，0 起算，絕對欄號）排，同值再依 key2（<0 表示沒有）。
 * has_header=1 時第一列不動。空白一律排最後。公式會跟著搬相對參照。 */
void sort_rows(Sheet *s, int r0, int r1, int c0, int c1, int has_header, int key1, int desc1, int key2, int desc2);

/* 單格的「目前區域」：往四周擴到遇到全空白的列／欄為止 */
void current_region(Sheet *s, int r, int c, int *r0, int *r1, int *c0, int *c1);

/* 第一列像標題嗎（整列都是文字，而且下一列至少有一格不是文字） */
int region_has_header(Sheet *s, int r0, int r1, int c0, int c1);

#endif
