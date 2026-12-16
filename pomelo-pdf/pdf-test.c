/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 只有命令列的版本（不需要 libpomelo）：開發時測試用 */
#include "pdf.h"
#include <stdio.h>
int pdf_cli(int argc, char **argv);
int main(int argc, char **argv)
{
	int r = pdf_cli(argc, argv);
	if (r < 0) { fprintf(stderr, "用法：pdf-test --render 檔案 頁 dpi 輸出.png｜--text 檔案 [頁]｜--info 檔案｜--pages 輸入 輸出 頁碼範圍｜--merge 輸出 輸入…｜\n       --rotate 輸入 輸出 頁 角度｜--number 輸入 輸出 格式 位置｜--annots 輸入 輸出\n"); return 2; }
	return r;
}
