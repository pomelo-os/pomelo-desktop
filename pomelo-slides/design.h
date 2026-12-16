/* SPDX-License-Identifier: GPL-3.0-or-later */
/* design.h — 簡報的設計主題：背景與裝飾圖形（標題投影片、內容投影片各一種）、標題／副標題／內文的位置、字型、
 * 字級、顏色。投影片記住自己用哪個主題（Slide.design），新增的投影片跟著目前的主題；文字方塊記住自己的角色
 * （Shape.role：標題、副標題、內文），換主題時才知道要搬到哪裡。
 *
 * 存檔：背景與裝飾畫成一張圖，放在投影片最底層（名稱 pomelo-design:<代號>:<0 封面｜1 內容>），PowerPoint、
 * LibreOffice 打開看起來一樣；Pomelo 讀回來時認得這張圖，換回主題（design_import）。 */
#ifndef POMELO_SLIDES_DESIGN_H
#define POMELO_SLIDES_DESIGN_H
#include <cairo/cairo.h>
#include "slide.h"

typedef struct { double x, y, w, h; } DBox;   /* 投影片大小的比例（0～1） */

typedef struct {
	const char *id, *name;
	const char *title_font, *body_font;
	unsigned cover_title, cover_sub;      /* 標題投影片的文字顏色 */
	unsigned title, body;                 /* 內容投影片的文字顏色 */
	unsigned accent;                      /* 新插入的矩形、橢圓用的顏色 */
	SAlign cover_align, title_align;
	double cover_title_size, cover_sub_size, title_size, body_size;
	DBox cover_title_box, cover_sub_box, title_box, body_box;
	/* 畫背景與裝飾（座標是 pt，w×h＝投影片大小）；NULL＝白色 */
	void (*draw)(cairo_t *cr, int role, double w, double h);
} SlideDesign;

#define N_SLIDE_DESIGNS 12
extern const SlideDesign slide_designs[N_SLIDE_DESIGNS];
extern const int n_slide_designs;
extern const SlideDesign design_plain;   /* 沒有主題時的版面（白底黑字） */

const SlideDesign *design_find(const char *id);    /* 找不到或空字串＝NULL */
const SlideDesign *design_of(const Slide *s);        /* 這張投影片的主題；沒有＝&design_plain */
int design_index(const char *id);                    /* slide_designs 裡的第幾個；沒有＝-1 */

/* 畫投影片的背景（自訂背景色優先，再來是主題，都沒有就白色），x／y／w／h 是畫面上的位置 */
void design_draw_bg(cairo_t *cr, const Slide *s, double page_w, double page_h, double x, double y, double w, double h);
/* 畫某個主題的背景（預覽用） */
void design_paint(cairo_t *cr, const SlideDesign *d, int role, double page_w, double page_h, double x, double y, double w, double h);

/* 依主題設定文字方塊的樣式；move＝也搬到主題的位置（box 給 NULL 就用角色預設的位置） */
void design_style_text(Shape *sh, const SlideDesign *d, int cover, double page_w, double page_h, int move, const DBox *box);

/* 套用主題：slide＝-1 套到全部投影片，否則只套那一張；d＝NULL 拿掉主題 */
void design_apply(Presentation *p, int slide, const SlideDesign *d);

/* 存檔前：複製一份簡報，有主題的投影片最底層多一張畫好的背景圖（同一個主題同一種只畫一次） */
Presentation *design_export(const Presentation *p);
/* 讀檔後：把 pomelo-design 背景圖換回主題，文字方塊的名稱換回角色 */
void design_import(Presentation *p);

#endif
