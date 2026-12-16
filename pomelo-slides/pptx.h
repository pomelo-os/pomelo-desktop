/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pptx.h — 讀寫 PowerPoint 的 .pptx（OOXML PresentationML）。
 * 已知限制：不處理母片／版面配置的自訂樣式（寫出最小合法的母片，讀取時忽略）、動畫、轉場、
 * 備忘稿、表格、圖表；形狀種類只認矩形／橢圓／線條／文字方塊／圖片，讀取外來檔案時用
 * prstGeom 跟有沒有文字內容判斷種類，不是每種情況都能準確分辨（例如含文字的矩形自選圖案
 * 可能被當成純文字方塊讀入，原本的填滿色會不見）。
 */
#ifndef POMELO_SLIDES_PPTX_H
#define POMELO_SLIDES_PPTX_H
#include "slide.h"

Presentation *pptx_read(const char *path);
int pptx_write(const Presentation *p, const char *path);   /* 成功回傳 1 */

#endif
