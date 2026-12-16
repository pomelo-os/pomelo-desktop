/* SPDX-License-Identifier: GPL-3.0-or-later */
/* english.h — 小柚背單字：每天幾個單字、聽、中文翻譯、練習、跟著念判斷發音對不對 */
#ifndef POMELO_ASSISTANT_ENGLISH_H
#define POMELO_ASSISTANT_ENGLISH_H

#include <cairo/cairo.h>

/* data_dir：小幫手的資料夾（學習進度存在 data_dir/english.tsv） */
void eng_init(const char *data_dir);
/* 開「背單字」視窗、跑事件迴圈；回傳值給 main() 當 exit code */
int eng_run(cairo_surface_t *(*icon)(int size));

#endif
