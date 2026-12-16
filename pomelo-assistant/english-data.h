/* SPDX-License-Identifier: GPL-3.0-or-later */
/* english-data.h — 小柚背單字的單字庫（表格本身在自動產生的 english-data.c，見 gen-words.py） */
#ifndef POMELO_ASSISTANT_ENGLISH_DATA_H
#define POMELO_ASSISTANT_ENGLISH_DATA_H

/* level 位元：這個字出現在哪些程度分類（同一個字常常不只一種） */
#define ENG_ZK   1   /* 國中會考 */
#define ENG_GK   2   /* 高中學測 */
#define ENG_CET4 4   /* 大學英文（接近多益基礎） */
#define ENG_CET6 8   /* 大學英文（接近多益進階） */

/* src 位元：ja／ko 的翻譯是從字典反查來的（比較準），沒設就是本機 AI 模型翻的（僅供參考） */
#define ENG_SRC_JA_DICT 1   /* ja 來自 JMdict */
#define ENG_SRC_KO_DICT 2   /* ko 來自字典（目前還沒有，先留著） */

typedef struct {
	const char *word;    /* 英文單字 */
	const char *ipa;     /* 音標（IPA） */
	const char *zh;      /* 中文翻譯／說明（含詞性，ECDICT 原文格式） */
	unsigned char level; /* ENG_* 位元組合 */
	const char *ja, *ko; /* 日文、韓文翻譯；還沒翻好的字是空字串 */
	unsigned char src;   /* ENG_SRC_* 位元組合，見上面 */
} EngWord;

extern const EngWord eng_words[];
extern const int eng_words_count;

#endif
