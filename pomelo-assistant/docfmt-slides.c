/* SPDX-License-Identifier: GPL-3.0-or-later */
/* docfmt-slides.c — 簡報（.pptx、.odp）：直接用 pomelo-slides 的 pptx.c、odp.c、slide.c、design.c 讀寫（見 docfmt.h）。
 * 讀檔後跟 pomelo-slides 一樣呼叫 design_import、存檔前呼叫 design_export，設計主題的背景才會原樣保留。 */
#define _GNU_SOURCE
#include "docfmt.h"
#include "docfmt-util.h"
#include "../pomelo-slides/slide.h"
#include "../pomelo-slides/pptx.h"
#include "../pomelo-slides/odp.h"
#include "../pomelo-slides/design.h"
#include <ctype.h>
#include <math.h>

static int is_pptx(const char *p) { return !strcasecmp(df_ext(p), "pptx"); }

static Presentation *p_load(const char *path, char *err)
{
	Presentation *p = is_pptx(path) ? pptx_read(path) : odp_read(path);
	if (!p) { df_seterr(err, "打不開這個簡報（檔案可能損毀，或根本不是簡報檔）"); return NULL; }
	design_import(p);
	return p;
}

static int p_store(const Presentation *p, const char *path)
{
	Presentation *x = design_export(p);   /* 設計主題的背景畫成圖放在最底層，別的程式打開也一樣 */
	int ok = is_pptx(path) ? pptx_write(x, path) : odp_write(x, path);
	pres_free(x);
	return ok;
}

/* 標題文字方塊：有記角色就用；沒有就找最大的粗體字，再沒有找最上面、字級 28 以上的 */
static int title_idx(const Slide *s)
{
	for (int j = 0; j < s->nshape; j++) if (s->shape[j].kind == SHAPE_TEXT && s->shape[j].role == ROLE_TITLE) return j;
	int best = -1;
	double bs = -1;
	for (int j = 0; j < s->nshape; j++) {
		const Shape *sh = &s->shape[j];
		if (sh->kind == SHAPE_TEXT && sh->style.bold && sh->style.size > bs && sh->text && *sh->text) { bs = sh->style.size; best = j; }
	}
	if (best >= 0) return best;
	double top = 1e9;
	for (int j = 0; j < s->nshape; j++) {
		const Shape *sh = &s->shape[j];
		if (sh->kind == SHAPE_TEXT && sh->style.size >= 28 && sh->y < top && sh->text && *sh->text) { top = sh->y; best = j; }
	}
	return best;
}

/* 內文方塊：角色是內文／副標題的第一個，或標題以外第一個文字方塊 */
static int body_idx(const Slide *s, int title)
{
	for (int j = 0; j < s->nshape; j++)
		if (j != title && s->shape[j].kind == SHAPE_TEXT && (s->shape[j].role == ROLE_BODY || s->shape[j].role == ROLE_SUBTITLE)) return j;
	for (int j = 0; j < s->nshape; j++) if (j != title && s->shape[j].kind == SHAPE_TEXT) return j;
	return -1;
}

static char *p_fulltext(const Presentation *p)
{
	DfB b = { 0 };
	for (int i = 0; i < p->nslide; i++) {
		dfb_fmt(&b, "#%d\n", i + 1);
		for (int j = 0; j < p->slide[i].nshape; j++) {
			const Shape *sh = &p->slide[i].shape[j];
			if (sh->kind == SHAPE_TEXT) dfb_fmt(&b, "%d:%s\n", sh->role, sh->text ? sh->text : "");
		}
	}
	return dfb_take(&b);
}

char *dp_read(const char *path, int max_chars, char *err)
{
	Presentation *p = p_load(path, err);
	if (!p) return NULL;
	DfB b = { 0 };
	dfb_fmt(&b, "簡報共 %d 頁：\n", p->nslide);
	for (int i = 0; i < p->nslide; i++) {
		const Slide *s = &p->slide[i];
		if ((int)b.n > max_chars) { dfb_str(&b, "…（內容太長，後面沒有列出）\n"); break; }
		int t = title_idx(s), nimg = 0;
		for (int j = 0; j < s->nshape; j++) if (s->shape[j].kind == SHAPE_IMAGE) nimg++;
		dfb_fmt(&b, "[第 %d 頁] 標題：%s\n", i + 1, t >= 0 && s->shape[t].text && *s->shape[t].text ? s->shape[t].text : "（沒有標題）");
		int any = 0;
		for (int j = 0; j < s->nshape; j++) {
			const Shape *sh = &s->shape[j];
			if (j == t || sh->kind != SHAPE_TEXT || !sh->text || !*sh->text) continue;
			char *c = df_norm_nl(sh->text);
			for (char *l = c, *e; l; l = e ? e + 1 : NULL) {
				e = strchr(l, '\n');
				if (e) *e = 0;
				if (*l) { dfb_fmt(&b, "  %s%s\n", any ? "" : "內容：", l); any = 1; }
			}
			free(c);
		}
		if (s->notes && *s->notes) { char sn[300]; df_snip(sn, sizeof sn, s->notes, 80); dfb_fmt(&b, "  備忘稿：%s\n", sn); }
		if (nimg > 1 || (nimg == 1 && !s->design[0])) dfb_fmt(&b, "  （有 %d 張圖片）\n", s->design[0] ? nimg : nimg);
	}
	pres_free(p);
	if (b.n > (size_t)max_chars + 600) { b.n = df_u8len(b.s, max_chars); b.s[b.n] = 0; }
	return dfb_take(&b);
}

/* ---- 版面 ---- */

/* 字太多放不下就縮小字級（只縮不放大，最小 12 點）：估計每個字的寬度（中文＝字級，英數＝0.55 倍字級），行高 1.3 倍 */
static void fit_text(Shape *sh)
{
	if (sh->kind != SHAPE_TEXT || !sh->text || sh->w <= 20 || sh->h <= 20) return;
	double size = sh->style.size > 0 ? sh->style.size : 20;
	for (int iter = 0; iter < 20 && size > 12; iter++) {
		double need = 0;
		char *c = df_norm_nl(sh->text);
		for (char *l = c, *e; l; l = e ? e + 1 : NULL) {
			e = strchr(l, '\n');
			if (e) *e = 0;
			double w = 0;
			for (const unsigned char *q = (const unsigned char *)l; *q; q++) {
				if ((*q & 0xc0) == 0x80) continue;
				w += (*q >= 0x80 ? 1.0 : 0.55) * size;
			}
			int rows = (int)ceil(w / (sh->w - 24));
			need += (rows < 1 ? 1 : rows) * size * 1.3;
		}
		free(c);
		if (need <= sh->h - 8) break;
		size -= 2;
	}
	if (size < sh->style.size) sh->style.size = size;
}

static Shape *add_placeholder(Presentation *p, Slide *s, const SlideDesign *d, int cover, int role, const char *text)
{
	Shape *sh = slide_add_shape(s, SHAPE_TEXT);
	free(sh->text);
	sh->text = strdup(text);
	sh->role = role;
	design_style_text(sh, d, cover, p->page_w, p->page_h, 1, NULL);
	fit_text(sh);
	return sh;
}

/* 內文：每行去掉開頭的項目符號，再統一加上「• 」；最多 12 行 */
static char *bullets(const char *body)
{
	char *c = df_norm_nl(body);
	DfB b = { 0 };
	int n = 0;
	for (char *l = c, *e; l && n < 12; l = e ? e + 1 : NULL) {
		e = strchr(l, '\n');
		if (e) *e = 0;
		while (*l == ' ' || *l == '\t') l++;
		if (!strncmp(l, "- ", 2) || !strncmp(l, "* ", 2)) l += 2;
		else if (!strncmp(l, "• ", 4) || !strncmp(l, "・", 3)) l += l[0] == '\xe3' ? 3 : 4;
		else if (!strncmp(l, "•", 3)) l += 3;
		while (*l == ' ') l++;
		if (!*l) continue;
		if (n) dfb_str(&b, "\n");
		dfb_str(&b, "• ");
		dfb_str(&b, l);
		n++;
	}
	free(c);
	return dfb_take(&b);
}

static void set_text(Shape *sh, const char *t)
{
	free(sh->text);
	sh->text = strdup(t);
}

/* 在第 pos 個位置插入一張新的內容投影片（跟著參考投影片 ref 的設計主題） */
static int add_slide(Presentation *p, int pos, int ref, const char *title, const char *body)
{
	const SlideDesign *d = design_of(&p->slide[ref]);
	int idx = pres_insert_slide(p, pos);
	Slide *s = &p->slide[idx];
	snprintf(s->design, sizeof s->design, "%s", d->id ? d->id : "");
	s->design_role = DESIGN_CONTENT;
	if (title && *title) add_placeholder(p, s, d, 0, ROLE_TITLE, title);   /* 空的文字方塊存檔後讀回來會不見，所以沒有就不放 */
	if (body && *body) { char *bl = bullets(body); add_placeholder(p, s, d, 0, ROLE_BODY, bl); free(bl); }
	return idx;
}

int dp_edit(const char *src, const char *dst, const char *op, int n, const char *title, const char *body, int dry, char **desc, char *err)
{
	Presentation *p = p_load(src, err);
	if (!p) return -1;
	DfB out = { 0 };
	int rc = -1;
	char sn[200], sn2[200];
	if (title && !df_text_ok(title, 300)) { df_seterr(err, "標題有不能用的字元或太長"); goto done; }
	if (body && !df_text_ok(body, 3000)) { df_seterr(err, "內容有不能用的字元或太長"); goto done; }
	if (!strcmp(op, "set") && ((title && !*title) || (body && !*body))) { df_seterr(err, "標題或內容不能改成空的（想整頁不要請用刪除那一頁）"); goto done; }
	if (!strcmp(op, "add")) {
		if ((!title || !*title) && (!body || !*body)) { df_seterr(err, "新的一頁至少要有標題或內容"); goto done; }
		if (p->nslide >= 200) { df_seterr(err, "簡報頁數太多了"); goto done; }
		if (n < 0 || n > p->nslide) { df_seterr(err, "簡報只有 %d 頁，沒有第 %d 頁", p->nslide, n); goto done; }
		int pos = n == 0 ? -1 : n;        /* 插在第 n 頁之後 */
		int ref = n == 0 ? p->nslide - 1 : n - 1;
		/* 參考頁是封面時，新頁用封面後面那種內容版面：找最近一張內容頁的設計 */
		if (p->slide[ref].design_role == DESIGN_COVER) {
			for (int i = 0; i < p->nslide; i++) if (p->slide[i].design_role == DESIGN_CONTENT && p->slide[i].design[0]) { ref = i; break; }
		}
		int idx = add_slide(p, pos, ref, title, body);
		df_snip(sn, sizeof sn, title ? title : "", 40);
		dfb_fmt(&out, "新增第 %d 頁：標題「%s」", idx + 1, sn);
		if (body && *body) { df_snip(sn2, sizeof sn2, body, 60); dfb_fmt(&out, "，內容「%s」", sn2); }
	} else if (!strcmp(op, "delete")) {
		if (n < 1 || n > p->nslide) { df_seterr(err, "簡報只有 %d 頁，沒有第 %d 頁", p->nslide, n); goto done; }
		if (p->nslide == 1) { df_seterr(err, "簡報只剩一頁，不能再刪（想整份不要請用刪除檔案）"); goto done; }
		int t = title_idx(&p->slide[n - 1]);
		df_snip(sn, sizeof sn, t >= 0 && p->slide[n - 1].shape[t].text ? p->slide[n - 1].shape[t].text : "（沒有標題）", 40);
		dfb_fmt(&out, "刪除第 %d 頁：標題「%s」（刪完剩 %d 頁）", n, sn, p->nslide - 1);
		pres_delete_slide(p, n - 1);
	} else if (!strcmp(op, "set")) {
		if (n < 1 || n > p->nslide) { df_seterr(err, "簡報只有 %d 頁，沒有第 %d 頁", p->nslide, n); goto done; }
		if (!title && !body) { df_seterr(err, "沒有說要把標題或內容改成什麼"); goto done; }
		Slide *s = &p->slide[n - 1];
		const SlideDesign *d = design_of(s);
		int cover = s->design[0] ? s->design_role == DESIGN_COVER : 0;
		dfb_fmt(&out, "第 %d 頁：", n);
		int any = 0;
		if (title) {
			int t = title_idx(s);
			char old[300] = "（沒有標題）";
			if (t >= 0) { snprintf(old, sizeof old, "%s", s->shape[t].text ? s->shape[t].text : ""); set_text(&s->shape[t], title); fit_text(&s->shape[t]); }
			else add_placeholder(p, s, d, cover, ROLE_TITLE, title);
			df_snip(sn, sizeof sn, old, 40);
			df_snip(sn2, sizeof sn2, title, 40);
			dfb_fmt(&out, "標題「%s」→「%s」", sn, sn2);
			any = 1;
		}
		if (body) {
			int t = title_idx(s), bi = body_idx(s, t);
			char *bl = cover ? df_norm_nl(body) : bullets(body);
			char old[600] = "（沒有內容）";
			if (bi >= 0) { snprintf(old, sizeof old, "%s", s->shape[bi].text ? s->shape[bi].text : ""); set_text(&s->shape[bi], bl); fit_text(&s->shape[bi]); }
			else add_placeholder(p, s, d, cover, cover ? ROLE_SUBTITLE : ROLE_BODY, bl);
			df_snip(sn, sizeof sn, old, 50);
			df_snip(sn2, sizeof sn2, bl, 50);
			dfb_fmt(&out, "%s內容「%s」→「%s」", any ? "；" : "", sn, sn2);
			free(bl);
		}
	} else { df_seterr(err, "不認得的簡報編輯動作"); goto done; }

	if (!dry) {
		char *before = p_fulltext(p);
		if (!p_store(p, dst)) { free(before); df_seterr(err, "寫不出檔案（磁碟滿了或沒有權限）"); goto done; }
		Presentation *chk = is_pptx(src) ? pptx_read(dst) : odp_read(dst);
		char *after = NULL;
		if (chk) { design_import(chk); after = p_fulltext(chk); pres_free(chk); }
		int same = after && !strcmp(before, after);
		free(before); free(after);
		if (!same) { df_seterr(err, "改完重新讀入檢查時發現內容對不上，為了安全沒有儲存"); goto done; }
	}
	*desc = dfb_take(&out);
	out.s = NULL;
	rc = 0;
done:
	free(out.s);
	pres_free(p);
	return rc;
}

int dp_create(const char *dst, const char *deck_title, const char *subtitle, int nslides, const char *const *titles, const char *const *bodies,
              const char *theme, char **desc, char *err)
{
	if (nslides < 0 || nslides > 60) { df_seterr(err, "簡報頁數不合理"); return -1; }
	const SlideDesign *d = design_find(theme && *theme ? theme : "classic");
	if (!d) d = design_find("classic");
	if (!d) d = &design_plain;
	Presentation *p = pres_new();
	Slide *c = &p->slide[0];
	while (c->nshape) slide_delete_shape(c, 0);
	snprintf(c->design, sizeof c->design, "%s", d->id ? d->id : "");
	c->design_role = DESIGN_COVER;
	add_placeholder(p, c, d, 1, ROLE_TITLE, deck_title && *deck_title ? deck_title : "簡報");
	if (subtitle && *subtitle) add_placeholder(p, c, d, 1, ROLE_SUBTITLE, subtitle);
	for (int i = 0; i < nslides; i++) {
		const char *t = titles && titles[i] ? titles[i] : "", *bd = bodies && bodies[i] ? bodies[i] : "";
		if (!df_text_ok(t, 300) || !df_text_ok(bd, 3000)) { df_seterr(err, "第 %d 頁的內容有不能用的字元或太長", i + 2); pres_free(p); return -1; }
		add_slide(p, -1, 0, t, bd);
		p->slide[p->nslide - 1].design_role = DESIGN_CONTENT;
	}
	/* add_slide 用第 0 頁（封面）當參考，設計主題相同，版面照「內容頁」 */
	int rc = -1;
	char *before = p_fulltext(p);
	if (!p_store(p, dst)) df_seterr(err, "寫不出檔案（磁碟滿了或沒有權限）");
	else {
		Presentation *chk = is_pptx(dst) ? pptx_read(dst) : odp_read(dst);
		char *after = NULL;
		int np = 0;
		if (chk) { design_import(chk); after = p_fulltext(chk); np = chk->nslide; pres_free(chk); }
		if (after && !strcmp(before, after)) {
			rc = 0;
			if (desc) { DfB o = { 0 }; dfb_fmt(&o, "簡報共 %d 頁，設計主題「%s」", np, d->id && *d->id ? d->id : "plain"); *desc = dfb_take(&o); }
		} else df_seterr(err, "寫完重新讀入檢查時發現內容對不上，沒有儲存");
		free(after);
	}
	free(before);
	pres_free(p);
	return rc;
}
