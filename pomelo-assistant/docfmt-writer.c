/* SPDX-License-Identifier: GPL-3.0-or-later */
/* docfmt-writer.c — 文件（.docx、.odt）：直接用 pomelo-writer 的 docx.c、odt.c、doc.c 讀寫（見 docfmt.h） */
#define _GNU_SOURCE
#include "docfmt.h"
#include "docfmt-util.h"
#include "../pomelo-writer/doc.h"
#include "../pomelo-writer/docx.h"
#include "../pomelo-writer/odt.h"

DfKind df_kind(const char *path)
{
	const char *e = df_ext(path);
	if (!strcasecmp(e, "docx") || !strcasecmp(e, "odt")) return DF_WRITER;
	if (!strcasecmp(e, "xlsx") || !strcasecmp(e, "ods")) return DF_SHEET;
	if (!strcasecmp(e, "pptx") || !strcasecmp(e, "odp")) return DF_SLIDES;
	return DF_NONE;
}

static Document *w_load(const char *path, char *err)
{
	Document *d = !strcasecmp(df_ext(path), "odt") ? odt_read(path) : docx_read(path);
	if (!d) df_seterr(err, "打不開這個文件（檔案可能損毀，或根本不是文件檔）");
	return d;
}

static int w_store(const Document *d, const char *path)
{
	return !strcasecmp(df_ext(path), "odt") ? odt_write(d, path) : docx_write(d, path);
}

/* 全文（段落、表格儲存格）：寫檔後重新讀入比對用 */
static char *w_fulltext(const Document *d)
{
	DfB b = { 0 };
	for (int i = 0; i < d->nblock; i++) {
		const Block *k = &d->block[i];
		if (k->kind == BLOCK_PARA) {
			char *t = para_text(&k->para);
			dfb_str(&b, t);
			dfb_str(&b, "\n");
			free(t);
		} else if (k->kind == BLOCK_TABLE) {
			for (int j = 0; j < k->table.nrow * k->table.ncol; j++) {
				char *t = para_text(&k->table.cell[j]);
				dfb_str(&b, t);
				dfb_str(&b, "\t");
				free(t);
			}
			dfb_str(&b, "\n");
		} else dfb_str(&b, "[image]\n");
	}
	return dfb_take(&b);
}

/* 第 k 個「非空段落」（從 1 算）是哪個區塊；沒有回傳 -1。空段落、表格、圖片不算段落編號 */
static int w_nth_para(const Document *d, int k)
{
	int c = 0;
	for (int i = 0; i < d->nblock; i++) {
		if (d->block[i].kind != BLOCK_PARA || !para_text_len(&d->block[i].para)) continue;
		if (++c == k) return i;
	}
	return -1;
}

static int w_para_count(const Document *d)
{
	int c = 0;
	for (int i = 0; i < d->nblock; i++) if (d->block[i].kind == BLOCK_PARA && para_text_len(&d->block[i].para)) c++;
	return c;
}

static const char *style_name(PStyle s) { return s == PSTYLE_H1 ? "標題1" : s == PSTYLE_H2 ? "標題2" : s == PSTYLE_H3 ? "標題3" : ""; }

char *dw_read(const char *path, int max_chars, char *err)
{
	Document *d = w_load(path, err);
	if (!d) return NULL;
	DfB b = { 0 };
	int np = 0, nt = 0, ni = 0;
	for (int i = 0; i < d->nblock; i++) {
		if (d->block[i].kind == BLOCK_PARA) { if (para_text_len(&d->block[i].para)) np++; }
		else if (d->block[i].kind == BLOCK_TABLE) nt++;
		else ni++;
	}
	dfb_fmt(&b, "文件共 %d 段文字、%d 個表格、%d 張圖片：\n", np, nt, ni);
	int k = 0, shown_all = 1;
	for (int i = 0; i < d->nblock && shown_all; i++) {
		const Block *blk = &d->block[i];
		if ((int)b.n > max_chars) { shown_all = 0; break; }
		if (blk->kind == BLOCK_PARA) {
			if (!para_text_len(&blk->para)) continue;
			char *t = para_text(&blk->para);
			k++;
			const char *st = style_name(blk->para.style);
			dfb_fmt(&b, "[第 %d 段%s%s%s] %s\n", k, *st ? "，" : "", st, blk->para.list_type != LIST_NONE ? "，清單項目" : "", t);
			free(t);
		} else if (blk->kind == BLOCK_TABLE) {
			dfb_fmt(&b, "[表格 %d 列 × %d 欄]\n", blk->table.nrow, blk->table.ncol);
			for (int r = 0; r < blk->table.nrow && r < 30; r++) {
				dfb_str(&b, "  | ");
				for (int c = 0; c < blk->table.ncol && c < 12; c++) {
					char *t = para_text(&blk->table.cell[r * blk->table.ncol + c]);
					dfb_str(&b, t);
					dfb_str(&b, " | ");
					free(t);
				}
				dfb_str(&b, "\n");
			}
		} else dfb_str(&b, "[圖片]\n");
	}
	if (!shown_all) dfb_str(&b, "…（後面還有，內容太長沒有全部列出）\n");
	doc_free(d);
	if (b.n > (size_t)max_chars + 600) { b.n = df_u8len(b.s, max_chars); b.s[b.n] = 0; }
	return dfb_take(&b);
}

/* ---- 編輯 ---- */

/* 在區塊 blk 之後插入一個新段落（內容 text，不含換行）；回傳新段落的區塊編號，失敗 -1。
 * 前一個區塊是表格或圖片時（doc.h 沒有直接插入區塊的函式），改成在下一個段落前面切開 */
static int w_insert_para_after(Document *d, int blk, const char *text)
{
	Block *k = &d->block[blk];
	int nb;
	if (k->kind == BLOCK_PARA) {
		Pos at = doc_unit_end(d, blk, 0, 0);
		Pos np = doc_insert_para_break(d, at);
		nb = np.block;
		Para *p = &d->block[nb].para;
		if (p->style != PSTYLE_BODY) p->style = PSTYLE_BODY;   /* 標題後面的新段落是內文 */
	} else {
		int nx = blk + 1;
		if (nx >= d->nblock || d->block[nx].kind != BLOCK_PARA) return -1;
		Pos at = doc_unit_start(d, nx, 0, 0);
		doc_insert_para_break(d, at);   /* 原本的段落整個移到後面，nx 變成空段落 */
		nb = nx;
		d->block[nb].para.style = PSTYLE_BODY;
		d->block[nb].para.list_type = LIST_NONE;
	}
	Para *p = &d->block[nb].para;
	para_clear(p);
	para_init(p);
	if (*text) para_insert(p, 0, text, strlen(text), NULL);
	return nb;
}

/* 改寫整段文字，保留第一個字元樣式與段落格式 */
static void w_set_para_text(Para *p, const char *text)
{
	Run style;
	memset(&style, 0, sizeof style);
	int have = 0;
	if (p->nrun > 0) { style = p->run[0]; style.text = NULL; style.len = 0; have = 1; }
	para_delete(p, 0, (int)para_text_len(p));
	if (*text) para_insert(p, 0, text, strlen(text), have ? &style : NULL);
}

/* 每個 \n 切一行；呼叫 fn 的次數＝行數（最多 40 行） */
static int split_lines(const char *text, char ***out)
{
	char *c = df_norm_nl(text);
	int n = 0, cap = 8;
	char **v = malloc((size_t)cap * sizeof *v);
	for (char *p = c, *e; ; p = e + 1) {
		e = strchr(p, '\n');
		if (n == 40) break;
		if (n == cap) { cap *= 2; v = realloc(v, (size_t)cap * sizeof *v); }
		v[n++] = e ? strndup(p, (size_t)(e - p)) : strdup(p);
		if (!e) break;
	}
	free(c);
	*out = v;
	return n;
}
static void free_lines(char **v, int n) { for (int i = 0; i < n; i++) free(v[i]); free(v); }

static int replace_in_para(Para *p, const char *from, const char *to, int *first_pos, char *ctx, size_t cn)
{
	char *t = para_text(p);
	size_t fl = strlen(from), tl = strlen(to);
	int cnt = 0;
	int pos[256];
	for (char *q = t; (q = strstr(q, from)) && cnt < 256; q += fl) pos[cnt++] = (int)(q - t);
	if (cnt && first_pos && ctx) {
		/* 前後各留一小段，讓使用者看得出改的是哪一句 */
		int b = pos[0];
		size_t s0 = (size_t)b, st = 0;
		for (int back = 0; back < 8 && s0 > 0; back++) { s0--; while (s0 > 0 && ((unsigned char)t[s0] & 0xc0) == 0x80) s0--; }
		st = s0;
		char tmp[200];
		size_t ee = (size_t)b + fl;
		size_t el = df_u8len(t + ee, 8);
		snprintf(tmp, sizeof tmp, "%s%.*s【%s】%.*s%s", st ? "…" : "", (int)((size_t)b - st), t + st, from, (int)el, t + ee, t[ee + el] ? "…" : "");
		snprintf(ctx, cn, "%s", tmp);
	}
	for (int i = cnt - 1; i >= 0; i--) {
		para_delete(p, pos[i], pos[i] + (int)fl);
		if (tl) para_insert(p, pos[i], to, tl, NULL);
	}
	free(t);
	return cnt;
}

int dw_edit(const char *src, const char *dst, const char *op, int n, const char *a, const char *b, int dry, char **desc, char *err)
{
	Document *d = w_load(src, err);
	if (!d) return -1;
	DfB out = { 0 };
	char sn[200], sn2[200];
	int rc = -1;
	if (!strcmp(op, "replace")) {
		if (!a || !*a) { df_seterr(err, "沒有說要找哪一段文字"); goto done; }
		if (!b) b = "";
		if (strchr(a, '\n') || strchr(b, '\n')) { df_seterr(err, "取代只能用在同一段裡的文字（不能換行），要換整段請用改寫某一段"); goto done; }
		int total = 0, paras = 0, listed = 0, pk = 0;
		DfB where = { 0 };
		char ex[200] = "";
		for (int i = 0; i < d->nblock; i++) {
			Block *blk = &d->block[i];
			if (blk->kind == BLOCK_PARA) {
				int visible = para_text_len(&blk->para) > 0;
				if (visible) pk++;
				int fp = 0;
				char ctx[200] = "";
				int c = replace_in_para(&blk->para, a, b, &fp, ctx, sizeof ctx);
				if (c) {
					total += c; paras++;
					if (!ex[0]) snprintf(ex, sizeof ex, "%s", ctx);
					if (listed < 10) { dfb_fmt(&where, "%s第 %d 段", listed ? "、" : "", pk); listed++; }
				}
			} else if (blk->kind == BLOCK_TABLE) {
				int cc = 0;
				for (int j = 0; j < blk->table.nrow * blk->table.ncol; j++) cc += replace_in_para(&blk->table.cell[j], a, b, NULL, NULL, 0);
				if (cc) { total += cc; paras++; if (listed < 10) { dfb_str(&where, listed ? "、表格" : "表格"); listed++; } }
			}
		}
		if (!total) { df_seterr(err, "文件裡找不到「%.60s」（注意要完全一樣，包括大小寫與標點）", a); free(where.s); goto done; }
		if (total >= 256 && !dry) { /* 一段超過 256 處的極端情況：照做（上面已逐段處理） */ }
		dfb_fmt(&out, "把「%.60s」改成「%.60s」，共 %d 處（%s%s）", a, b, total, where.s ? where.s : "", paras > listed ? "…" : "");
		if (ex[0]) dfb_fmt(&out, "\n第一處：%s", ex);
		free(where.s);
	} else if (!strcmp(op, "insert_after") || !strcmp(op, "append")) {
		if (!b || !*b) { df_seterr(err, "沒有要新增的內容"); goto done; }
		int blk;
		int app = !strcmp(op, "append");
		if (app) blk = d->nblock - 1;
		else if (n > 0) {
			blk = w_nth_para(d, n);
			if (blk < 0) { df_seterr(err, "文件只有 %d 段文字，沒有第 %d 段", w_para_count(d), n); goto done; }
		} else if (a && *a) {
			blk = -1;
			for (int i = 0; i < d->nblock; i++) {
				if (d->block[i].kind != BLOCK_PARA) continue;
				char *t = para_text(&d->block[i].para);
				int hit = strstr(t, a) != NULL;
				free(t);
				if (hit) { blk = i; break; }
			}
			if (blk < 0) { df_seterr(err, "找不到含有「%.60s」的段落", a); goto done; }
		} else { df_seterr(err, "沒有說要加在哪一段後面"); goto done; }
		char anchor_txt[400] = "";
		if (d->block[blk].kind == BLOCK_PARA) { char *t = para_text(&d->block[blk].para); snprintf(anchor_txt, sizeof anchor_txt, "%s", t); free(t); }
		char **ln;
		int nl = split_lines(b, &ln);
		if (app && d->block[blk].kind == BLOCK_PARA && !para_text_len(&d->block[blk].para)) {
			/* 最後是空段落（新文件、或文末留白）：直接用它 */
			int cur = blk;
			for (int i = 0; i < nl; i++) {
				if (i) { cur = w_insert_para_after(d, cur, ln[i]); if (cur < 0) break; }
				else para_insert(&d->block[cur].para, 0, ln[i], strlen(ln[i]), NULL);
			}
		} else {
			int cur = blk;
			for (int i = 0; i < nl && cur >= 0; i++) cur = w_insert_para_after(d, cur, ln[i]);
			if (cur < 0) { free_lines(ln, nl); df_seterr(err, "這個位置（表格或圖片後面）沒辦法插入新段落，請改在前一段文字後面插入"); goto done; }
		}
		free_lines(ln, nl);
		df_snip(sn, sizeof sn, b, 60);
		if (app) dfb_fmt(&out, "在文件最後面新增 %d 段：「%s」", nl, sn);
		else if (n > 0) {
			df_snip(sn2, sizeof sn2, anchor_txt, 20);
			dfb_fmt(&out, "在第 %d 段（「%s」）後面新增 %d 段：「%s」", n, sn2, nl, sn);
		} else dfb_fmt(&out, "在含有「%.40s」的那一段後面新增 %d 段：「%s」", a, nl, sn);
	} else if (!strcmp(op, "rewrite")) {
		int blk = w_nth_para(d, n);
		if (!b || !*b) { df_seterr(err, "沒有新的內容"); goto done; }
		if (blk < 0) { df_seterr(err, "文件只有 %d 段文字，沒有第 %d 段", w_para_count(d), n); goto done; }
		char *old = para_text(&d->block[blk].para);
		char **ln;
		int nl = split_lines(b, &ln);
		w_set_para_text(&d->block[blk].para, ln[0]);
		int cur = blk;
		for (int i = 1; i < nl && cur >= 0; i++) cur = w_insert_para_after(d, cur, ln[i]);
		free_lines(ln, nl);
		df_snip(sn, sizeof sn, old, 50);
		df_snip(sn2, sizeof sn2, b, 50);
		dfb_fmt(&out, "第 %d 段改寫：\n原本：「%s」\n改成：「%s」", n, sn, sn2);
		free(old);
	} else if (!strcmp(op, "delete_para")) {
		int blk = w_nth_para(d, n);
		if (blk < 0) { df_seterr(err, "文件只有 %d 段文字，沒有第 %d 段", w_para_count(d), n); goto done; }
		char *old = para_text(&d->block[blk].para);
		df_snip(sn, sizeof sn, old, 60);
		dfb_fmt(&out, "刪除第 %d 段：「%s」", n, sn);
		free(old);
		doc_delete_block(d, blk);
	} else { df_seterr(err, "不認得的編輯動作"); goto done; }

	if (!dry) {
		char *before = w_fulltext(d);
		if (!w_store(d, dst)) { free(before); df_seterr(err, "寫不出檔案（磁碟滿了或沒有權限）"); goto done; }
		Document *chk = !strcasecmp(df_ext(src), "odt") ? odt_read(dst) : docx_read(dst);
		char *after = chk ? w_fulltext(chk) : NULL;
		int same = after && !strcmp(before, after);
		free(before); free(after);
		if (chk) doc_free(chk);
		if (!same) { df_seterr(err, "改完重新讀入檢查時發現內容對不上，為了安全沒有儲存"); goto done; }
	}
	*desc = dfb_take(&out);
	out.s = NULL;
	rc = 0;
done:
	free(out.s);
	doc_free(d);
	return rc;
}

/* ---- 建立 ---- */

static void append_block(Document *d, const char *line, PStyle st, ListType lt)
{
	/* 一律在最後面加新段落（原本就有的第一個空段落最後再刪） */
	Pos at = doc_unit_end(d, d->nblock - 1, 0, 0);
	int blk = doc_insert_para_break(d, at).block;
	Para *p = &d->block[blk].para;
	p->style = st;
	p->list_type = lt;
	p->list_level = 0;
	p->list_id = 0;
	if (lt == LIST_BULLET) p->list_id = doc_new_list_id(d);
	if (*line) para_insert(p, 0, line, strlen(line), NULL);
}

int dw_create(const char *dst, const char *title, const char *body, char **desc, char *err)
{
	Document *d = doc_new();
	int count = 0;
	if (title && *title) { append_block(d, title, PSTYLE_H1, LIST_NONE); count++; }
	char **ln;
	int nl = split_lines(body ? body : "", &ln);
	for (int i = 0; i < nl; i++) {
		const char *l = ln[i];
		if (!*l) continue;
		PStyle st = PSTYLE_BODY;
		ListType lt = LIST_NONE;
		if (!strncmp(l, "### ", 4)) { st = PSTYLE_H3; l += 4; }
		else if (!strncmp(l, "## ", 3)) { st = PSTYLE_H2; l += 3; }
		else if (!strncmp(l, "# ", 2)) { st = PSTYLE_H1; l += 2; }
		else if (!strncmp(l, "- ", 2) || !strncmp(l, "* ", 2) || !strncmp(l, "・", 3)) { lt = LIST_BULLET; l += l[0] == '-' || l[0] == '*' ? 2 : 3; }
		if (!*l) continue;
		append_block(d, l, st, lt);
		count++;
	}
	free_lines(ln, nl);
	if (!count) { doc_free(d); df_seterr(err, "沒有內容可以寫"); return -1; }
	doc_delete_block(d, 0);   /* 最前面那個本來就有的空段落 */
	char *before = w_fulltext(d);
	int ok = w_store(d, dst);
	int rc = -1;
	if (!ok) df_seterr(err, "寫不出檔案（磁碟滿了或沒有權限）");
	else {
		Document *chk = !strcasecmp(df_ext(dst), "odt") ? odt_read(dst) : docx_read(dst);
		char *after = chk ? w_fulltext(chk) : NULL;
		if (after && !strcmp(before, after)) { rc = 0; if (desc) { DfB o = { 0 }; dfb_fmt(&o, "文件共 %d 段", count); *desc = dfb_take(&o); } }
		else df_seterr(err, "寫完重新讀入檢查時發現內容對不上，沒有儲存");
		free(after);
		if (chk) doc_free(chk);
	}
	free(before);
	doc_free(d);
	return rc;
}
