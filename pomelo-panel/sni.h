/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sni.h — 選單列的新式系統匣（StatusNotifierItem／AppIndicator），見 sni.c */
#ifndef POMELO_SNI_H
#define POMELO_SNI_H

#include <cairo/cairo.h>
#include <sys/select.h>

int sni_init(void);                               /* 連上 session bus 當 StatusNotifierWatcher；不行回傳 -1 */
int sni_fds(fd_set *r, fd_set *w, int maxfd);     /* 要等的 fd 加進去，回傳新的 maxfd */
long sni_wait(long now);                          /* 下一個 D-Bus 逾時還有幾毫秒；沒有回傳 -1 */
void sni_handle(fd_set *r, fd_set *w, long now);  /* select 之後 */
int sni_changed(void);                            /* 圖示有變（拿了就清掉），要重畫選單列 */
int sni_count(void);                              /* 要顯示的圖示數（Passive 的不算） */
cairo_surface_t *sni_icon(int i, int size);       /* 第 i 個圖示（快取著，不要釋放）；NULL = 還沒有圖 */
const char *sni_title(int i);
void sni_click(int i, int button, int x_root, int y_root, int menu_x, int menu_y);
extern void (*sni_popup)(const MenuItem *m, int n, int x, int y);   /* 開選單的方法（預設 pm_popup） */

#endif
