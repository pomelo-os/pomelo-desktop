/* SPDX-License-Identifier: GPL-3.0-or-later */
/* listen.h — 小柚聽你說話：麥克風錄音，在這台電腦上辨識成文字
 * （sherpa-onnx ＋ SenseVoice-Small，第一次用時下載；聲音不會傳到網路上） */
#ifndef POMELO_ASSISTANT_LISTEN_H
#define POMELO_ASSISTANT_LISTEN_H
#include <stddef.h>

enum { LSN_IDLE, LSN_REC, LSN_WORK, LSN_DONE, LSN_FAIL };

/* 要下載的檔案（固定版本與 SHA256） */
typedef struct { const char *url, *sha; long long size; } LsnFile;
extern const LsnFile lsn_runtime, lsn_model, lsn_tokens;

/* data_dir：小幫手的資料夾（辨識程式與模型放在 data_dir/listen） */
void lsn_init(const char *data_dir);
/* 辨識程式、模型、字表的位置 */
void lsn_paths(char *dir, char *bin, char *model, char *tokens, size_t n);
/* 介面語言對應的辨識語言（zh、en、ja、ko、auto）；這個語言還不能用說的時 NULL */
const char *lsn_lang(void);
/* 還要下載多少位元組（0 = 可以用了） */
long long lsn_missing(void);
/* 有沒有錄音程式（parecord、pw-record、arecord） */
int lsn_can_record(void);

/* 開始聽：錄到說完（安靜一秒）自動停止並辨識；0 = 開始了 */
int lsn_start(char *err, size_t en);
/* 不管介面語言，指定語言代碼（"en" 等）辨識這一次；背單字聽發音用這個 */
int lsn_start_lang(const char *lang, char *err, size_t en);
void lsn_stop(void);     /* 說完了：馬上停止錄音、開始辨識 */
void lsn_cancel(void);   /* 不要了 */
int lsn_state(void);
double lsn_level(void);  /* 現在的音量 0..1（畫動畫用） */
/* 介面每 50 毫秒左右叫一次：判斷說完了沒。辨識好時回傳 LSN_DONE 並把文字放進 text（只回一次，之後回到 LSN_IDLE）；
 * 失敗回傳 LSN_FAIL，原因在 err */
int lsn_poll(char *text, size_t n, char *err, size_t en);

/* 辨識一個 WAV 檔（同步；測試也用）：raw 是辨識出來的原文；0 = 成功 */
int lsn_transcribe(const char *wav, char *raw, size_t rn, char *err, size_t en);
/* 原文整理成要送出的句子：依介面語言轉成繁體、去掉句尾的句號 */
void lsn_tidy(const char *raw, char *out, size_t n);

#endif
