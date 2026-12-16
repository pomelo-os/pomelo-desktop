/* SPDX-License-Identifier: GPL-3.0-or-later */
/* zh.h — 語音輸入的文字整理：簡體轉繁體（台灣、香港用字）、把聽錯的同音字改回已知的詞（程式名稱、指令） */
#ifndef POMELO_ASSISTANT_ZH_H
#define POMELO_ASSISTANT_ZH_H
#include <stddef.h>

enum { ZH_KEEP, ZH_TW, ZH_HK };   /* 不轉、轉成台灣用字、轉成香港用字 */

/* in → out（UTF-8）。詞組優先（以后→以後、头发→頭髮），其餘逐字轉 */
void zh_convert(const char *in, int to, char *out, size_t n);

/* 句子裡跟 words 裡某個詞讀音完全一樣（不分聲調）、字卻不同的地方，換成那個詞。
 * 只比兩個字以上的中文詞，長的詞優先；回傳換了幾處 */
int zh_fix_sound(char *s, size_t n, const char *const *words, int nwords);

/* 兩個字有沒有共同的讀音（測試用） */
int zh_same_sound(unsigned a, unsigned b);

/* zh-data.c */
extern const unsigned zh_s2t[][2], zh_tw[][2], zh_hk[][2];
extern const int zh_s2t_n, zh_tw_n, zh_hk_n;
extern const char zh_phr[];
extern const unsigned zh_phr_off[];
extern const int zh_phr_n;
extern const unsigned short zh_py_cp[], zh_py_off[], zh_py_rd[];
extern const int zh_py_n;

#endif
