/* SPDX-License-Identifier: GPL-3.0-or-later */
/* formula.h — 公式剖析與計算。語法跟 Excel／Google 試算表的公式大致相同：
 * 四則運算＋-* /、乘冪 ^、文字相接 &、比較 = <> < > <= >=、儲存格參照（A1、工作表2!A1）、
 * 範圍（A1:B10）、函式呼叫（SUM(A1:A10)）。
 *
 * 已知限制：不支援具名範圍、陣列公式、R1C1 表示法；工作表名稱裡有空白或驚嘆號要用
 * 單引號括起來（'我的 工作表'!A1）才抓得到，沒加引號、名稱裡又有空白會剖析失敗。
 */
#ifndef POMELO_SHEET_FORMULA_H
#define POMELO_SHEET_FORMULA_H
#include <stddef.h>

typedef struct Workbook Workbook;

typedef enum { FV_NUM, FV_STR, FV_BOOL, FV_ERR } FValueType;

typedef struct {
	FValueType type;
	double num;        /* FV_NUM、FV_BOOL 用 */
	char *str;           /* FV_STR（文字內容）、FV_ERR（錯誤代碼如 "#DIV/0!"）用；擁有權歸呼叫端，要 free */
} FValue;

void fvalue_free(FValue *v);

/* 計算一個公式字串（不含開頭的 "="），cur_sheet 是公式所在的工作表索引（沒有寫工作表名稱的
 * 參照會用這個）。一定會回傳一個 FValue（算不出來就回傳 FV_ERR）。 */
FValue formula_eval(Workbook *wb, int cur_sheet, const char *formula);

/* 把公式裡沒有 $ 鎖住的相對參照搬 dr 列、dc 欄（填滿、排序、貼上用）；回傳新配置的字串，呼叫端要 free */
char *formula_shift(const char *formula, int dr, int dc);

#endif
