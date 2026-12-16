/* SPDX-License-Identifier: GPL-3.0-or-later */
/* slide.c — 見 slide.h */
#define _GNU_SOURCE
#include "slide.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static TextStyle default_text_style(void)
{
	TextStyle st = { 0 };
	st.color = 0x000000;
	st.size = 24;
	st.align = SALIGN_LEFT;
	return st;
}

void shape_clear(Shape *sh)
{
	free(sh->text);
	free(sh->img_data);
	memset(sh, 0, sizeof *sh);
}

void shape_copy_into(Shape *dst, const Shape *src)
{
	*dst = *src;
	dst->text = src->text ? strdup(src->text) : NULL;
	if (src->img_data && src->img_len) {
		dst->img_data = malloc(src->img_len);
		memcpy(dst->img_data, src->img_data, src->img_len);
	} else {
		dst->img_data = NULL;
	}
}

Shape *slide_add_shape(Slide *s, ShapeKind kind)
{
	if (s->nshape >= s->shapecap) {
		s->shapecap = s->shapecap ? s->shapecap * 2 : 4;
		s->shape = realloc(s->shape, (size_t)s->shapecap * sizeof(Shape));
	}
	Shape *sh = &s->shape[s->nshape++];
	memset(sh, 0, sizeof *sh);
	sh->kind = kind;
	sh->x = 80; sh->y = 80; sh->w = 300; sh->h = kind == SHAPE_TEXT ? 60 : 150;
	sh->style = default_text_style();
	sh->fill_color = kind == SHAPE_RECT || kind == SHAPE_OVAL ? 0x4a90d9 : SCOLOR_NONE;
	sh->line_color = kind == SHAPE_TEXT || kind == SHAPE_IMAGE ? SCOLOR_NONE : 0x2c3e50;
	sh->line_width = 1.5;
	if (kind == SHAPE_TEXT) sh->text = strdup("");
	return sh;
}

void slide_delete_shape(Slide *s, int idx)
{
	if (idx < 0 || idx >= s->nshape) return;
	shape_clear(&s->shape[idx]);
	memmove(&s->shape[idx], &s->shape[idx + 1], (size_t)(s->nshape - idx - 1) * sizeof(Shape));
	s->nshape--;
}

Slide *slide_init(Slide *s)
{
	memset(s, 0, sizeof *s);
	s->bg_color = SCOLOR_NONE;
	return s;
}

void slide_clear(Slide *s)
{
	for (int i = 0; i < s->nshape; i++) shape_clear(&s->shape[i]);
	free(s->shape);
	free(s->notes);
	memset(s, 0, sizeof *s);
}

void slide_copy_into(Slide *dst, const Slide *src)
{
	dst->nshape = src->nshape;
	dst->shapecap = src->nshape;
	dst->shape = src->nshape ? malloc((size_t)src->nshape * sizeof(Shape)) : NULL;
	for (int i = 0; i < src->nshape; i++) shape_copy_into(&dst->shape[i], &src->shape[i]);
	dst->bg_color = src->bg_color;
	memcpy(dst->design, src->design, sizeof dst->design);
	dst->design_role = src->design_role;
	dst->transition = src->transition;
	dst->notes = src->notes ? strdup(src->notes) : NULL;
}

Presentation *pres_new(void)
{
	Presentation *p = calloc(1, sizeof *p);
	p->page_w = 960; p->page_h = 540;
	p->slidecap = 4;
	p->slide = malloc((size_t)p->slidecap * sizeof(Slide));
	slide_init(&p->slide[0]);
	p->nslide = 1;
	return p;
}

void pres_free(Presentation *p)
{
	if (!p) return;
	for (int i = 0; i < p->nslide; i++) slide_clear(&p->slide[i]);
	free(p->slide);
	free(p);
}

Presentation *pres_clone(const Presentation *p)
{
	Presentation *np = calloc(1, sizeof *np);
	np->page_w = p->page_w; np->page_h = p->page_h; np->cur_slide = p->cur_slide;
	np->nslide = p->nslide;
	np->slidecap = p->nslide;
	np->slide = p->nslide ? malloc((size_t)p->nslide * sizeof(Slide)) : NULL;
	for (int i = 0; i < p->nslide; i++) slide_copy_into(&np->slide[i], &p->slide[i]);
	return np;
}

size_t pres_size_estimate(const Presentation *p)
{
	size_t total = sizeof(Presentation);
	for (int i = 0; i < p->nslide; i++) {
		total += sizeof(Slide);
		const Slide *s = &p->slide[i];
		if (s->notes) total += strlen(s->notes) + 1;
		for (int j = 0; j < s->nshape; j++) {
			total += sizeof(Shape);
			if (s->shape[j].text) total += strlen(s->shape[j].text) + 1;
			total += s->shape[j].img_len;
		}
	}
	return total;
}

int pres_insert_slide(Presentation *p, int idx)
{
	if (idx < 0 || idx > p->nslide) idx = p->nslide;
	if (p->nslide >= p->slidecap) {
		p->slidecap = p->slidecap ? p->slidecap * 2 : 4;
		p->slide = realloc(p->slide, (size_t)p->slidecap * sizeof(Slide));
	}
	memmove(&p->slide[idx + 1], &p->slide[idx], (size_t)(p->nslide - idx) * sizeof(Slide));
	slide_init(&p->slide[idx]);
	p->nslide++;
	return idx;
}

void pres_delete_slide(Presentation *p, int idx)
{
	if (p->nslide <= 1 || idx < 0 || idx >= p->nslide) return;
	slide_clear(&p->slide[idx]);
	memmove(&p->slide[idx], &p->slide[idx + 1], (size_t)(p->nslide - idx - 1) * sizeof(Slide));
	p->nslide--;
	if (p->cur_slide >= p->nslide) p->cur_slide = p->nslide - 1;
}

void pres_move_slide(Presentation *p, int from, int to)
{
	if (from < 0 || from >= p->nslide || to < 0 || to >= p->nslide || from == to) return;
	Slide tmp = p->slide[from];
	if (from < to) memmove(&p->slide[from], &p->slide[from + 1], (size_t)(to - from) * sizeof(Slide));
	else memmove(&p->slide[to + 1], &p->slide[to], (size_t)(from - to) * sizeof(Slide));
	p->slide[to] = tmp;
}
