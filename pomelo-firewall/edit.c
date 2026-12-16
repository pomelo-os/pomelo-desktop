/* SPDX-License-Identifier: GPL-3.0-or-later */
/* edit.c — 暫存修改（只動使用者編輯的鏈）、差異、iptables-restore 輸入
 *
 * 寫回的做法：對被修改的鏈，用 iptables-restore --noflush -c 的一個交易「清空那條鏈（-F）再把修改後的規則全部加回去」；
 * 沒被修改的鏈、表、其他程式的規則一概不碰；沒被編輯的規則用原文寫回（未經重新產生，語意不會改變），計數用 -c 保留。 */
#include "fw.h"
#include <ctype.h>

static FwChainEdit *find(FwEditSet *es, int v6, const char *table, const char *chain)
{
	for (int i = 0; i < es->n; i++) if (es->e[i].v6 == v6 && !strcmp(es->e[i].table, table) && !strcmp(es->e[i].chain, chain)) return &es->e[i];
	return NULL;
}
FwChainEdit *fw_edit_chain(FwEditSet *es, const FwSnap *s, const FwChain *c)
{
	FwChainEdit *e = find(es, c->v6, c->table, c->name);
	if (e) return e;
	if (es->n >= es->cap) { es->cap = es->cap ? es->cap * 2 : 4; es->e = realloc(es->e, (size_t)es->cap * sizeof *es->e); }
	e = &es->e[es->n++];
	memset(e, 0, sizeof *e);
	e->v6 = c->v6; fw_cpy(e->table, sizeof e->table, c->table); fw_cpy(e->chain, sizeof e->chain, c->name);
	fw_cpy(e->policy, sizeof e->policy, c->policy); fw_cpy(e->policy0, sizeof e->policy0, c->policy);
	e->base_hash = c->hash;
	e->cap = c->nrules + 8;
	e->lines = malloc((size_t)e->cap * sizeof *e->lines);
	e->pk = calloc((size_t)e->cap, sizeof *e->pk);
	e->by = calloc((size_t)e->cap, sizeof *e->by);
	for (int i = 0; i < c->nrules; i++) {
		const FwRule *r = fw_chain_rule(s, c, i);
		if (!r) break;
		e->lines[e->n] = strdup(r->line); e->pk[e->n] = r->pkts; e->by[e->n] = r->bytes; e->n++;
	}
	return e;
}
static void room(FwChainEdit *e)
{
	if (e->n + 1 < e->cap) return;
	e->cap *= 2;
	e->lines = realloc(e->lines, (size_t)e->cap * sizeof *e->lines);
	e->pk = realloc(e->pk, (size_t)e->cap * sizeof *e->pk);
	e->by = realloc(e->by, (size_t)e->cap * sizeof *e->by);
}
static int line_ok(const char *chain, const char *line)
{
	/* 寫回前最後一道關：必須是 -A 本鏈、單行、沒有控制字元 */
	size_t cl = strlen(chain);
	if (strncmp(line, "-A ", 3) || strncmp(line + 3, chain, cl) || line[3 + cl] != ' ') return 0;
	for (const unsigned char *c = (const unsigned char *)line; *c; c++) if (*c < 0x20 && *c != '\t') return 0;
	return strlen(line) < 8000;
}
int fw_edit_insert(FwChainEdit *e, int pos, const char *line)
{
	if (!line_ok(e->chain, line) || pos < 0 || pos > e->n) return -1;
	room(e);
	memmove(e->lines + pos + 1, e->lines + pos, (size_t)(e->n - pos) * sizeof *e->lines);
	memmove(e->pk + pos + 1, e->pk + pos, (size_t)(e->n - pos) * sizeof *e->pk);
	memmove(e->by + pos + 1, e->by + pos, (size_t)(e->n - pos) * sizeof *e->by);
	e->lines[pos] = strdup(line); e->pk[pos] = e->by[pos] = 0;
	e->n++;
	return 0;
}
int fw_edit_replace(FwChainEdit *e, int pos, const char *line)
{
	if (!line_ok(e->chain, line) || pos < 0 || pos >= e->n) return -1;
	free(e->lines[pos]); e->lines[pos] = strdup(line); e->pk[pos] = e->by[pos] = 0;
	return 0;
}
int fw_edit_delete(FwChainEdit *e, int pos)
{
	if (pos < 0 || pos >= e->n) return -1;
	free(e->lines[pos]);
	memmove(e->lines + pos, e->lines + pos + 1, (size_t)(e->n - pos - 1) * sizeof *e->lines);
	memmove(e->pk + pos, e->pk + pos + 1, (size_t)(e->n - pos - 1) * sizeof *e->pk);
	memmove(e->by + pos, e->by + pos + 1, (size_t)(e->n - pos - 1) * sizeof *e->by);
	e->n--;
	return 0;
}
int fw_edit_move(FwChainEdit *e, int from, int to)
{
	if (from < 0 || from >= e->n || to < 0 || to >= e->n) return -1;
	if (from == to) return 0;
	char *l = e->lines[from]; unsigned long long pk = e->pk[from], by = e->by[from];
	int d = from < to ? 1 : -1;
	for (int i = from; i != to; i += d) { e->lines[i] = e->lines[i + d]; e->pk[i] = e->pk[i + d]; e->by[i] = e->by[i + d]; }
	e->lines[to] = l; e->pk[to] = pk; e->by[to] = by;
	return 0;
}
void fw_edit_free(FwEditSet *es)
{
	for (int i = 0; i < es->n; i++) { for (int k = 0; k < es->e[i].n; k++) free(es->e[i].lines[k]); free(es->e[i].lines); free(es->e[i].pk); free(es->e[i].by); }
	free(es->e); memset(es, 0, sizeof *es);
}

/* 差異：用最長共同子序列（行數上限內），否則只報告數量 */
int fw_edit_diff(const FwEditSet *es, const FwSnap *s, Sb *out)
{
	int lines = 0;
	for (int ei = 0; ei < es->n; ei++) {
		const FwChainEdit *e = &es->e[ei];
		FwChain *c = fw_snap_chain((FwSnap *)s, e->v6, e->table, e->chain);
		int m = c ? c->nrules : 0;
		const char **old = calloc((size_t)m + 1, sizeof *old);
		for (int i = 0; i < m; i++) { const FwRule *r = fw_chain_rule(s, c, i); old[i] = r ? r->line : ""; }
		sb_printf(out, "%s %s／%s%s\n", e->v6 ? "IPv6" : "IPv4", e->table, e->chain, _("（這條鏈有改動）"));
		if ((long)m * e->n > 4000000L) { sb_printf(out, "  %s %d → %d\n", _("規則數"), m, e->n); free(old); continue; }
		int *L = calloc((size_t)(m + 1) * (size_t)(e->n + 1), sizeof *L);
#define LL(i, j) L[(i) * (e->n + 1) + (j)]
		for (int i = m - 1; i >= 0; i--) for (int j = e->n - 1; j >= 0; j--)
			LL(i, j) = !strcmp(old[i], e->lines[j]) ? LL(i + 1, j + 1) + 1 : (LL(i + 1, j) > LL(i, j + 1) ? LL(i + 1, j) : LL(i, j + 1));
		int i = 0, j = 0;
		while (i < m || j < e->n) {
			if (i < m && j < e->n && !strcmp(old[i], e->lines[j])) { i++; j++; }
			else if (i < m && (j >= e->n || LL(i + 1, j) >= LL(i, j + 1))) { sb_printf(out, "  - %s\n", old[i]); i++; lines++; }
			else { sb_printf(out, "  + %s\n", e->lines[j]); j++; lines++; }
		}
#undef LL
		free(L); free(old);
	}
	return lines;
}
int fw_edit_restore_text(const FwEditSet *es, int v6, Sb *out)
{
	/* 同一張表的鏈放在同一個區段 */
	char done[16][12]; int nd = 0, any = 0;
	for (int i = 0; i < es->n; i++) {
		if (es->e[i].v6 != v6) continue;
		int seen = 0;
		for (int k = 0; k < nd; k++) if (!strcmp(done[k], es->e[i].table)) seen = 1;
		if (seen || nd >= 16) continue;
		fw_cpy(done[nd++], 12, es->e[i].table);
		sb_printf(out, "*%s\n", es->e[i].table);
		for (int j = i; j < es->n; j++) {
			const FwChainEdit *e = &es->e[j];
			if (e->v6 != v6 || strcmp(e->table, es->e[i].table)) continue;
			if (strcmp(e->policy, e->policy0) && e->policy[0] != '-') sb_printf(out, ":%s %s [0:0]\n", e->chain, e->policy);
			sb_printf(out, "-F %s\n", e->chain);
			for (int k = 0; k < e->n; k++) sb_printf(out, "[%llu:%llu] %s\n", e->pk[k], e->by[k], e->lines[k]);
		}
		sb_add(out, "COMMIT\n");
		any = 1;
	}
	return any;
}

int fw_edit_prune(FwEditSet *es, const FwSnap *s)
{
	int k = 0;
	for (int i = 0; i < es->n; i++) {
		FwChainEdit *e = &es->e[i];
		FwChain *c = fw_snap_chain((FwSnap *)s, e->v6, e->table, e->chain);
		int same = c && c->nrules == e->n && !strcmp(e->policy, e->policy0);
		for (int r = 0; same && r < e->n; r++) { const FwRule *o = fw_chain_rule(s, c, r); if (!o || strcmp(o->line, e->lines[r])) same = 0; }
		if (same) { for (int r = 0; r < e->n; r++) free(e->lines[r]); free(e->lines); free(e->pk); free(e->by); continue; }
		es->e[k++] = *e;
	}
	es->n = k;
	return k;
}
