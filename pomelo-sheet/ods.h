/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ods.h — 讀寫 LibreOffice／OpenOffice Calc 的 .ods（OpenDocument Spreadsheet）。
 * 已知限制同 xlsx.h；公式用 ODF 的 ［.A1］表示法跟 Excel 的 A1 表示法要互相轉換
 * （見 ods.c 的 odf_formula_to_excel／excel_formula_to_odf），只處理單一儲存格與
 * 矩形範圍參照，不支援具名範圍。
 */
#ifndef POMELO_SHEET_ODS_H
#define POMELO_SHEET_ODS_H
#include "sheet.h"

Workbook *ods_read(const char *path);
int ods_write(const Workbook *wb, const char *path);

#endif
