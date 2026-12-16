/* SPDX-License-Identifier: GPL-3.0-or-later */
/* odp.h — 讀寫 LibreOffice／OpenOffice Impress 的 .odp（OpenDocument Presentation）。
 * 已知限制同 pptx.h；物件位置／大小用公分（cm）存放（ODF 的慣例），讀寫時跟 pt 互相換算。
 */
#ifndef POMELO_SLIDES_ODP_H
#define POMELO_SLIDES_ODP_H
#include "slide.h"

Presentation *odp_read(const char *path);
int odp_write(const Presentation *p, const char *path);

#endif
