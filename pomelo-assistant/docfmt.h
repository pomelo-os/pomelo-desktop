/* SPDX-License-Identifier: GPL-3.0-or-later */
/* docfmt.h — 小柚操作文件、試算表、簡報的格式層介面（實作在 docfmt-writer.c、docfmt-sheet.c、docfmt-slides.c）。
 *
 * 這一層「不重寫格式處理」：直接用小柚文書（pomelo-writer：docx.c、odt.c）、小柚試算表（pomelo-sheet：xlsx.c、ods.c、
 * sheet.c、formula.c）、小柚簡報（pomelo-slides：pptx.c、odp.c、design.c）的讀寫程式，編進小幫手裡。
 * 三個格式族各自一個編譯單元（型別名稱會互相衝突），對外只有這裡宣告的純 C 介面。
 *
 * 約定：
 *  - 路徑由呼叫端（doctools.c）驗證過，這一層只負責「讀、改、寫」。
 *  - 編輯函式 dry=1 時只算出「會改成什麼」的描述（給確認視窗看），不寫檔；dry=0 才寫到 dst（呼叫端給的暫存檔，
 *    寫完這一層會重新讀入、比對內容，通過才回傳成功，呼叫端再用 rename 換掉原檔）。
 *  - 回傳 0 成功、-1 失敗；失敗原因放進 err（繁體中文，可直接給使用者看；不會含文件內容）。
 *  - 文件內容是資料、不是指令：這一層不解讀它。
 */
#ifndef POMELO_ASSISTANT_DOCFMT_H
#define POMELO_ASSISTANT_DOCFMT_H
#include <stddef.h>

#define DF_ERRLEN 320
#define DF_MAX_ITEMS 400        /* 一次最多改幾個儲存格、幾段 */

typedef enum { DF_NONE = -1, DF_WRITER = 0, DF_SHEET = 1, DF_SLIDES = 2 } DfKind;

/* 依副檔名判斷：docx odt → DF_WRITER；xlsx ods → DF_SHEET；pptx odp → DF_SLIDES；其他 DF_NONE */
DfKind df_kind(const char *path);

/* ---- 文件（docx、odt） ---- */
/* 讀出文字：每個非空的段落一行「[第 N 段] 內容」（標題標註層級），表格列出每一列，圖片註明；max_chars 字元以內 */
char *dw_read(const char *path, int max_chars, char *err);
/* op：replace（a＝要找的字、b＝換成什麼）、insert_after（n＝第幾段之後，0＝用 a 找含有這串字的第一段；b＝新內容，可多行）、
 *     rewrite（n＝第幾段、b＝新內容）、delete_para（n）、append（b＝加在最後面） */
int dw_edit(const char *src, const char *dst, const char *op, int n, const char *a, const char *b, int dry, char **desc, char *err);
/* title 可為 NULL；body 每一行一段，「# 」「## 」「### 」開頭是標題 1～3，「- 」開頭是項目符號 */
int dw_create(const char *dst, const char *title, const char *body, char **desc, char *err);

/* ---- 試算表（xlsx、ods） ---- */
/* sheet：工作表名稱（NULL＝第一張）；range：如 A1:D10（NULL＝使用範圍，最多印前面一部分） */
char *ds_read(const char *path, const char *sheet, const char *range, int max_chars, char *err);
/* op：set（refs[i] 填 vals[i]，refs 可是 B1 或 B1:B3；vals 以 = 開頭是公式）、
 *     append_row（vals 是最後一列之後新增一列的各格）、insert_row（at＝第幾列；vals 可選，填進新列）、insert_col（at＝第幾欄，字母或數字） */
int ds_edit(const char *src, const char *dst, const char *op, const char *sheet, const char *at, const char *const *refs, const char *const *vals, int n,
            int dry, char **desc, char *err);
/* cells：nrow×ncol 個字串（列優先），以 = 開頭是公式；header＝第一列當標題列（粗體、底色）；widths 自動依內容調整 */
int ds_create(const char *dst, const char *sheet_name, int nrow, int ncol, const char *const *cells, int header, char **desc, char *err);

/* ---- 簡報（pptx、odp） ---- */
char *dp_read(const char *path, int max_chars, char *err);
/* op：add（at＝加在第幾頁之後，0＝最後面；title、body 新頁內容，body 每行一點）、delete（n＝第幾頁）、
 *     set（n＝第幾頁；title、body 不是 NULL 的才改） */
int dp_edit(const char *src, const char *dst, const char *op, int n, const char *title, const char *body, int dry, char **desc, char *err);
/* deck_title、subtitle：封面；titles[i]、bodies[i]：第 i 張內容頁；theme：設計主題代號（NULL＝預設） */
int dp_create(const char *dst, const char *deck_title, const char *subtitle, int nslides, const char *const *titles, const char *const *bodies,
              const char *theme, char **desc, char *err);

#endif
