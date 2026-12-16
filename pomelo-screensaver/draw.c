/* SPDX-License-Identifier: GPL-3.0-or-later */
/* draw.c — 繪圖小工具與種類清單 */
#include "saver.h"
#include <pomelo.h>
#include <string.h>

void sv_text_center(cairo_t *cr, const char *s, double cx, double cy, double size, int bold)
{
	pm_font(cr, size, bold);
	cairo_text_extents_t e;
	cairo_text_extents(cr, s, &e);
	cairo_move_to(cr, cx - e.width / 2 - e.x_bearing, cy - e.height / 2 - e.y_bearing);
	cairo_show_text(cr, s);
}

extern const SvKind sv_k_clock, sv_k_photos, sv_k_pet, sv_k_flow, sv_k_stars, sv_k_bubbles, sv_k_text, sv_k_black;
const SvKind *const sv_kinds[] = { &sv_k_clock, &sv_k_photos, &sv_k_pet, &sv_k_flow, &sv_k_stars, &sv_k_bubbles, &sv_k_text, &sv_k_black, NULL };

const SvKind *sv_kind_find(const char *id)
{
	for (int i = 0; sv_kinds[i]; i++) if (!strcmp(sv_kinds[i]->id, id)) return sv_kinds[i];
	return NULL;
}
int sv_kind_index(const char *id)
{
	for (int i = 0; sv_kinds[i]; i++) if (!strcmp(sv_kinds[i]->id, id)) return i;
	return -1;
}
