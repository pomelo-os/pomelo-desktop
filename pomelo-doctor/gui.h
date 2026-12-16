/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DR_GUI_H
#define DR_GUI_H
cairo_surface_t *dr_app_icon(int size);
/* page：-1 預設（總覽）、0 總覽、1 體檢、2 趨勢、3 診斷、4 安全、5 病毒掃描、6 套件與漏洞、7 設定；check_cat：體檢頁直接打開某一類（network、security…）或 NULL */
int dr_gui_main(int page, int dark_force, const char *check_cat);
#endif
