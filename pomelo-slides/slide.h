/* SPDX-License-Identifier: GPL-3.0-or-later */
/* slide.h — pomelo-slides 的簡報模型：簡報、投影片、物件（文字方塊、圖片、矩形、橢圓、線）。
 *
 * 座標一律 pt（1pt = 1/72 吋），原點在投影片左上角。預設投影片大小是 16:9（960×540pt，
 * 跟 PowerPoint 新版預設的 13.333×7.5 吋一樣）。
 *
 * 已知限制：沒有簡報母片／版面配置可以編輯（存檔會寫出最小合法的母片，開啟時忽略讀進來
 * 的母片樣式）、沒有表格、圖表；文字方塊只有一種對齊套用在整個方塊，不能同一方塊內不同
 * 行不同格式；形狀不能旋轉、不能群組；物件進場動畫播放時機固定是「投影片出現時全部一起
 * 播放」，不支援依點擊順序逐一播放。設計主題見 design.h。
 */
#ifndef POMELO_SLIDES_SLIDE_H
#define POMELO_SLIDES_SLIDE_H
#include <stddef.h>

#define SCOLOR_NONE 0xff000002u   /* 無填滿／無框線 */

typedef enum { SHAPE_TEXT, SHAPE_IMAGE, SHAPE_RECT, SHAPE_OVAL, SHAPE_LINE } ShapeKind;
typedef enum { SALIGN_LEFT, SALIGN_CENTER, SALIGN_RIGHT } SAlign;
typedef enum { TRANS_NONE, TRANS_FADE, TRANS_SLIDE, TRANS_WIPE } Transition;
typedef enum { ANIM_NONE, ANIM_FADE, ANIM_FLY_LEFT, ANIM_FLY_BOTTOM } ShapeAnim;

typedef struct {
	int bold, italic, underline;
	unsigned color;    /* 0xRRGGBB */
	double size;          /* pt */
	char font[64];
	SAlign align;
} TextStyle;

typedef struct {
	ShapeKind kind;
	double x, y, w, h;     /* pt */

	char *text;              /* kind==SHAPE_TEXT：純文字，可含 '\n' 換行；擁有權歸這裡 */
	TextStyle style;

	unsigned char *img_data;   /* kind==SHAPE_IMAGE：原始檔案內容（PNG 或 JPEG）；擁有權歸這裡 */
	size_t img_len;
	int img_is_png;
	int img_pw, img_ph;          /* 圖片原始像素尺寸 */

	unsigned fill_color;    /* kind==SHAPE_RECT／SHAPE_OVAL：SCOLOR_NONE 表示無填滿 */
	unsigned line_color;     /* kind==SHAPE_RECT／SHAPE_OVAL／SHAPE_LINE：SCOLOR_NONE 表示無框線 */
	double line_width;         /* pt */

	ShapeAnim anim;            /* 播放時這個物件進場的動畫；在投影片出現當下一起播放，不分先後點擊 */
	int role;                  /* 文字方塊的角色 ROLE_*（換設計主題時用來決定位置與樣式） */
	char tag[48];              /* 檔案裡的物件名稱（讀檔時記下來；存檔時有就寫回去） */
} Shape;

enum { ROLE_NONE, ROLE_TITLE, ROLE_SUBTITLE, ROLE_BODY };
enum { DESIGN_COVER, DESIGN_CONTENT };   /* Slide.design_role：標題投影片或內容投影片的背景 */

typedef struct {
	Shape *shape; int nshape, shapecap;
	char design[24];      /* 設計主題的代號（design.h）；空字串＝沒有 */
	int design_role;       /* DESIGN_COVER／DESIGN_CONTENT */
	unsigned bg_color;    /* SCOLOR_NONE 表示白色（預設）；有設定時蓋過設計主題的背景 */
	Transition transition;   /* 播放時換到這張投影片用的轉場效果 */
	char *notes;              /* 備忘稿（講者專用，播放到觀眾螢幕不會顯示）；NULL 表示沒有；擁有權歸這裡 */
} Slide;

typedef struct {
	Slide *slide; int nslide, slidecap;
	int cur_slide;
	double page_w, page_h;   /* pt */
} Presentation;

Presentation *pres_new(void);         /* 一個空白簡報，裡面有一張空白投影片 */
void pres_free(Presentation *p);
Presentation *pres_clone(const Presentation *p);
size_t pres_size_estimate(const Presentation *p);

Slide *slide_init(Slide *s);
void slide_clear(Slide *s);            /* 釋放內容（不釋放 s 本身） */
void slide_copy_into(Slide *dst, const Slide *src);   /* 深層複製（dst 事先不用初始化） */

/* idx 插入後的索引（-1＝插在最後面）；回傳新投影片的索引 */
int pres_insert_slide(Presentation *p, int idx);
void pres_delete_slide(Presentation *p, int idx);   /* 最後一張不會被刪掉 */
void pres_move_slide(Presentation *p, int from, int to);

Shape *slide_add_shape(Slide *s, ShapeKind kind);   /* 附加一個預設大小／樣式的新物件，回傳指標 */
void slide_delete_shape(Slide *s, int idx);
void shape_clear(Shape *sh);
void shape_copy_into(Shape *dst, const Shape *src);

#endif
