/* SPDX-License-Identifier: GPL-3.0-or-later */
/* backend.h — 螢幕保護程式的視窗後端：原生 Wayland（layer-shell overlay）與 X11（override-redirect 視窗）
 * 每個螢幕一個全螢幕視窗；多螢幕各自畫。 */
#ifndef SAVER_BACKEND_H
#define SAVER_BACKEND_H
#include <cairo.h>
enum { BE_TIMEOUT, BE_ACTIVITY, BE_MOTION, BE_EXPOSE, BE_OUTPUTS, BE_SIGNAL, BE_FD };
typedef struct { int type, out, x, y, sig; } BeEvent;
/* 回傳螢幕個數（0 = 開不起來）。native：1 = 原生 Wayland，0 = X11，-1 = 自動 */
int be_open(int native);
int be_native(void);
int be_choose(void);   /* 決定後端（X11 時先連上 X）；要在 pm_init 之前呼叫 */
int be_count(void);
void be_size(int i, int *w, int *h);
cairo_t *be_begin(int i, int *w, int *h);
void be_end(int i, cairo_t *cr);
/* 等事件最多 timeout_ms（-1 = 一直等）。信號（SIGTERM、SIGUSR1…）也從這裡回傳 BE_SIGNAL */
int be_wait(BeEvent *ev, int timeout_ms);
void be_close(void);
/* 切換螢幕保護程式期間要關掉的信號（SIGTERM／SIGINT／SIGHUP／SIGUSR1）：改用 signalfd 收 */
void be_block_signals(void);
#endif
/* X11：放開鍵盤與滑鼠的抓取（交棒給鎖定畫面之前；視窗還留著蓋住桌面） */
void be_release_grabs(void);
