/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf-doc.c — 文件結構：大綱（書籤）、連結、目的地、名稱樹 */
#define _GNU_SOURCE
#include "pdf.h"
#include <stdlib.h>
#include <string.h>

/* 名稱樹（/Names /Dests）裡找 key */
static PObj *name_tree(Pdf *p, PObj *node, const char *key, int klen, int depth)
{
	node = pdf_resolve(p, node);
	if (node->t != PO_DICT || depth > 32) return &pdf_null;
	PObj *names = pdf_get(p, node, "Names");
	for (int i = 0; i + 1 < pdf_len(names); i += 2) {
		PObj *k = pdf_at(p, names, i);
		if ((k->t == PO_STR || k->t == PO_NAME) && k->u.s.n == klen && !memcmp(k->u.s.s, key, (size_t)klen)) return pdf_at(p, names, i + 1);
	}
	PObj *kids = pdf_get(p, node, "Kids");
	for (int i = 0; i < pdf_len(kids); i++) {
		PObj *kid = pdf_at(p, kids, i);
		PObj *lim = pdf_get(p, kid, "Limits");
		if (pdf_len(lim) >= 2) {
			PObj *lo = pdf_at(p, lim, 0), *hi = pdf_at(p, lim, 1);
			if (lo->t == PO_STR && hi->t == PO_STR) {
				int c1 = memcmp(key, lo->u.s.s, (size_t)(klen < lo->u.s.n ? klen : lo->u.s.n));
				int c2 = memcmp(key, hi->u.s.s, (size_t)(klen < hi->u.s.n ? klen : hi->u.s.n));
				if (c1 < 0 || (c1 == 0 && klen < lo->u.s.n) || c2 > 0 || (c2 == 0 && klen > hi->u.s.n)) continue;
			}
		}
		PObj *r = name_tree(p, kid, key, klen, depth + 1);
		if (r->t != PO_NULL) return r;
	}
	return &pdf_null;
}

int pdf_dest_page(Pdf *p, PObj *dest, double *y)
{
	if (y) *y = -1;
	dest = pdf_resolve(p, dest);
	for (int guard = 0; guard < 4 && (dest->t == PO_STR || dest->t == PO_NAME); guard++) {
		const char *k = dest->u.s.s;
		int kl = dest->u.s.n;
		PObj *d = name_tree(p, pdf_get(p, pdf_get(p, p->root, "Names"), "Dests"), k, kl, 0);
		if (d->t == PO_NULL && dest->t == PO_NAME) d = pdf_get(p, pdf_get(p, p->root, "Dests"), k);
		dest = pdf_resolve(p, d);
		if (dest->t == PO_DICT) dest = pdf_get(p, dest, "D");
	}
	if (dest->t != PO_ARRAY || !dest->u.a.n) return -1;
	int pg = pdf_page_index(p, dest->u.a.v[0]);
	if (pg < 0) return -1;
	const char *kind = pdf_name(pdf_at(p, dest, 1));
	if (y && kind) {
		if (!strcmp(kind, "XYZ")) { PObj *t = pdf_at(p, dest, 3); if (t->t == PO_INT || t->t == PO_REAL) *y = pdf_num(t, -1); }
		else if (!strcmp(kind, "FitH") || !strcmp(kind, "FitBH")) { PObj *t = pdf_at(p, dest, 2); if (t->t == PO_INT || t->t == PO_REAL) *y = pdf_num(t, -1); }
		else if (!strcmp(kind, "FitR")) *y = pdf_num(pdf_at(p, dest, 5), -1);
	}
	return pg;
}

/* 動作：GoTo、URI；回傳頁碼或 -1（uri 有值 = 網址） */
static int action(Pdf *p, PObj *a, double *y, char **uri)
{
	*uri = NULL;
	a = pdf_resolve(p, a);
	const char *s = pdf_name(pdf_get(p, a, "S"));
	if (!s) return -1;
	if (!strcmp(s, "GoTo")) return pdf_dest_page(p, pdf_get(p, a, "D"), y);
	if (!strcmp(s, "URI")) {
		PObj *u = pdf_get(p, a, "URI");
		if (u->t == PO_STR) *uri = pdf_text_utf8(u);
		return -1;
	}
	if (!strcmp(s, "Named")) {
		const char *n = pdf_name(pdf_get(p, a, "N"));
		if (n && !strcmp(n, "FirstPage")) return 0;
		if (n && !strcmp(n, "LastPage")) return p->npages - 1;
	}
	return -1;
}

static PdfOutline *outline_level(Pdf *p, PObj *first, int depth, int *budget)
{
	PdfOutline *head = NULL, **tail = &head;
	PObj *it = pdf_resolve(p, first);
	PObj *seen[4096];
	int nseen = 0;
	while (it->t == PO_DICT && depth < 32 && *budget > 0) {
		for (int i = 0; i < nseen; i++) if (seen[i] == it) return head;
		if (nseen < 4096) seen[nseen++] = it;
		(*budget)--;
		PdfOutline *o = calloc(1, sizeof *o);
		if (!o) break;
		o->title = pdf_text_utf8(pdf_get(p, it, "Title"));
		for (char *c = o->title; *c; c++) if (*c == '\r' || *c == '\n' || *c == '\t') *c = ' ';
		o->y = -1;
		PObj *d = pdf_get(p, it, "Dest");
		o->page = d->t != PO_NULL ? pdf_dest_page(p, d, &o->y) : action(p, pdf_get(p, it, "A"), &o->y, &o->uri);
		o->open = pdf_int(pdf_get(p, it, "Count"), 0) > 0;
		o->kids = outline_level(p, pdf_get(p, it, "First"), depth + 1, budget);
		*tail = o;
		tail = &o->next;
		it = pdf_get(p, it, "Next");
	}
	return head;
}

PdfOutline *pdf_outline(Pdf *p)
{
	int budget = 20000;
	return outline_level(p, pdf_get(p, pdf_get(p, p->root, "Outlines"), "First"), 0, &budget);
}

void pdf_outline_free(PdfOutline *o)
{
	while (o) {
		PdfOutline *n = o->next;
		pdf_outline_free(o->kids);
		free(o->title);
		free(o->uri);
		free(o);
		o = n;
	}
}

int pdf_links(Pdf *p, int page, PdfLink **out)
{
	*out = NULL;
	if (page < 0 || page >= p->npages) return 0;
	PObj *annots = pdf_get(p, p->pages[page].dict, "Annots");
	int n = 0, cap = 0;
	for (int i = 0; i < pdf_len(annots); i++) {
		PObj *a = pdf_at(p, annots, i);
		if (!pdf_is_name(pdf_get(p, a, "Subtype"), "Link")) continue;
		PdfLink l = { .page = -1, .y = -1 };
		if (!pdf_rect(p, pdf_get(p, a, "Rect"), l.r)) continue;
		PObj *d = pdf_get(p, a, "Dest");
		if (d->t != PO_NULL) l.page = pdf_dest_page(p, d, &l.y);
		else l.page = action(p, pdf_get(p, a, "A"), &l.y, &l.uri);
		if (l.page < 0 && !l.uri) continue;
		if (n == cap) {
			cap = cap ? cap * 2 : 8;
			PdfLink *nl = realloc(*out, (size_t)cap * sizeof *nl);
			if (!nl) { free(l.uri); break; }
			*out = nl;
		}
		(*out)[n++] = l;
	}
	return n;
}

void pdf_links_free(PdfLink *l, int n)
{
	for (int i = 0; i < n; i++) free(l[i].uri);
	free(l);
}
