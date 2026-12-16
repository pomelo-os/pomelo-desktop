/* SPDX-License-Identifier: GPL-3.0-or-later */
/* xlsx.h — 讀寫 Excel 的 .xlsx（OOXML SpreadsheetML）。
 * 已知限制：不處理具名範圍、樞紐分析表、圖表、條件式格式、凍結窗格、合併儲存格；
 * 數字格式只認得「一般」跟百分比（cellXfs 的 numFmtId 9/10），其他格式當一般數字讀。
 */
#ifndef POMELO_SHEET_XLSX_H
#define POMELO_SHEET_XLSX_H
#include "sheet.h"

Workbook *xlsx_read(const char *path);
int xlsx_write(const Workbook *wb, const char *path);   /* 成功回傳 1 */

#endif
