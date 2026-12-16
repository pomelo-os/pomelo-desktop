/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sound.h — 小柚的聲音：音效（程式即時合成，不需要音效檔）與朗讀回答 */
#ifndef POMELO_ASSISTANT_SOUND_H
#define POMELO_ASSISTANT_SOUND_H
#include <stddef.h>

enum { SND_CALL, SND_REPLY, SND_ERROR, SND_PICK, SND_DROP, SND_BYE, SND_COUNT };

/* data_dir：小幫手的資料夾（語音放在 data_dir/voice） */
void snd_init(const char *data_dir);

/* 播一個音效（依設定 assistant.sfx、assistant.sfx_style、assistant.volume；關掉時什麼都不做） */
void snd_play(int kind);
/* 不管設定、用指定的音色與音量播（設定頁試聽用） */
void snd_play_with(int kind, int style, int volume);

/* 朗讀用的語音：Piper（離線神經網路語音，第一次用時下載）；這個語言沒有就是 NULL */
typedef struct { const char *lang, *name, *path, *sha, *json_sha; long long size, json_size; } SndVoice;
const SndVoice *snd_voice(void);
extern const struct SndRuntime { const char *url, *sha; long long size; } snd_piper;
/* 下載目的地：Piper 的資料夾、聲音檔、設定檔 */
void snd_voice_paths(char *dir, char *onnx, char *json, size_t n);
/* 還要下載多少位元組才能用 Piper 念（0 = 都好了；-1 = 這個語言沒有 Piper 聲音） */
long long snd_voice_missing(void);
/* 下載網址（Hugging Face） */
void snd_voice_url(const SndVoice *v, int json, char *out, size_t n);

/* 可用的朗讀方式：0 沒有、1 espeak-ng、2 speech-dispatcher、3 Piper */
int snd_tts_engine(void);
/* 依設定（assistant.speak、assistant.voice、assistant.rate、assistant.volume）念出 text；force = 不管開關 */
void snd_say(const char *text, int force);
/* 不管介面語言，指定語言代碼（"en" 等）念 text；背單字念英文單字用這個，不受 LANG 影響 */
void snd_say_lang(const char *text, const char *lang, int force);
void snd_stop(void);
int snd_speaking(void);

#endif
