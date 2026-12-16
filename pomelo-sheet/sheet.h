/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sheet.h — pomelo-sheet 的試算表模型：活頁簿、工作表、儲存格、格式。
 *
 * 儲存格的位址一律 0 起算（row=0 是第 1 列，col=0 是 A 欄）；"A1" 這種表示法只在
 * UI 顯示跟公式剖析時轉換，模型內部不使用。
 *
 * 已知限制（第一版）：沒有凍結窗格、條件式格式、資料驗證、樞紐分析表、圖表；
 * 數字格式只有「預設」（整數／小數直接顯示）跟百分比兩種，不支援貨幣、日期格式化字串。
 */
#ifndef POMELO_SHEET_SHEET_H
#define POMELO_SHEET_SHEET_H
#include <stddef.h>

#define SCOLOR_AUTO 0xff000001u   /* 文字「自動」顏色 */
#define SCOLOR_NONE 0xff000002u   /* 背景「無填滿」 */

typedef enum { CELL_EMPTY, CELL_NUMBER, CELL_TEXT, CELL_BOOL, CELL_ERROR } CellType;
typedef enum { HALIGN_DEFAULT, HALIGN_LEFT, HALIGN_CENTER, HALIGN_RIGHT } HAlign;
typedef enum { NUMFMT_GENERAL, NUMFMT_PERCENT } NumFmt;

typedef struct {
	int bold, italic, underline;
	unsigned color;        /* 文字顏色：0xRRGGBB 或 SCOLOR_AUTO */
	unsigned bg;             /* 背景顏色：0xRRGGBB 或 SCOLOR_NONE */
	double size;               /* pt；0 = 跟著工作表預設 */
	char font[64];              /* 空字串 = 跟著工作表預設字型 */
	HAlign align;
	NumFmt numfmt;
} CellStyle;

typedef struct {
	char *formula;          /* 公式（不含開頭的 "="）；NULL 表示這格是直接輸入的值，不是公式 */
	CellType type;            /* 目前顯示值的型別（公式格是算出來的結果，一般格是輸入當下判斷出來的型別） */
	double num;                 /* type==CELL_NUMBER 或 CELL_BOOL（0／1）時有效 */
	char *text;                   /* type==CELL_TEXT 或 CELL_ERROR（錯誤代碼如 "#DIV/0!"）時有效；擁有權歸這裡 */
	CellStyle style;
} Cell;

typedef struct {
	char name[64];
	int nrow, ncol;           /* 目前配置的格數（不是「有資料」的範圍，是陣列大小，含空白儲存格） */
	Cell *cell;                 /* nrow*ncol，列優先 */
	double *colw;                /* ncol 個欄寬（pt）；0 表示用 default_colw */
	double *rowh;                 /* nrow 個列高（pt）；0 表示用 default_rowh */
	double default_colw, default_rowh;
} Sheet;

typedef struct Workbook {
	Sheet *sheet; int nsheet, sheetcap;
	int cur_sheet;              /* 目前顯示中的工作表（UI 狀態，但存在這裡方便存檔時記住） */
	char default_font[64];
	double default_size;
} Workbook;

/* ---- 建立／釋放 ---- */
Workbook *workbook_new(void);                  /* 一個空白活頁簿，裡面有一張「工作表1」 */
void workbook_free(Workbook *wb);
int workbook_add_sheet(Workbook *wb, const char *name);   /* 回傳新工作表的索引 */
void workbook_delete_sheet(Workbook *wb, int idx);          /* 最後一張不會被刪掉 */
Workbook *workbook_clone(const Workbook *wb);     /* 深層複製，undo/redo 用 */
size_t workbook_size_estimate(const Workbook *wb);   /* 粗估占用位元組數，undo 的容量預算用 */

Sheet *sheet_init(Sheet *s, const char *name, int nrow, int ncol);
void sheet_clear(Sheet *s);                     /* 釋放內容（不釋放 s 本身） */

/* ---- 儲存格存取 ---- */
void sheet_ensure(Sheet *s, int row, int col);    /* 確保至少有這麼大，不夠就長大（空白儲存格補 0） */
Cell *sheet_cell(Sheet *s, int row, int col);       /* row/col 在目前範圍內才回傳，否則 NULL（唯讀查詢用；不會長大） */
Cell *sheet_cell_grow(Sheet *s, int row, int col);   /* 一定會成功：不夠大就先 sheet_ensure 再回傳 */
void cell_clear(Cell *c);                             /* 釋放 formula／text，變回 CELL_EMPTY */
void cell_copy_into(Cell *dst, const Cell *src);         /* 深層複製（dst 事先不用初始化） */

/* 使用者輸入：自動判斷是公式（"="開頭）、數字、TRUE/FALSE、還是文字；
 * 公式格只存公式字串，實際的 type/num/text 要呼叫 workbook_recalc() 才會算出來。 */
void cell_set_input(Cell *c, const char *input);
char *cell_input_text(const Cell *c);     /* 目前這格「編輯時」應該顯示的文字（公式格給 "=..."，其他給顯示值）；呼叫者要 free */
char *cell_display_text(const Cell *c);    /* 目前這格「唯讀顯示」的文字（數字依格式、TRUE/FALSE、錯誤代碼…）；呼叫者要 free */

/* ---- 重新計算：把所有公式格的值算出來（簡單暴力：重複算到收斂或偵測到循環參照為止） ---- */
void workbook_recalc(Workbook *wb);

/* ---- 列欄：插入／刪除 ---- */
void sheet_insert_row(Sheet *s, int at);
void sheet_delete_row(Sheet *s, int at);
void sheet_insert_col(Sheet *s, int at);
void sheet_delete_col(Sheet *s, int at);

/* ---- A1 表示法 ---- */
void col_to_letters(int col, char *out, size_t n);     /* 0 -> "A"，25 -> "Z"，26 -> "AA" */
int letters_to_col(const char *s, int *consumed);        /* 回傳欄號；consumed 給剖析器知道吃了幾個字 */
void cell_ref_text(int row, int col, char *out, size_t n);  /* 0,0 -> "A1" */

#endif
