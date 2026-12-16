/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bpf.c — 擷取過濾（BPF）編譯器：把 host／net／port／portrange／tcp／udp／icmp／arp／ip／ip6／vlan／
 * and／or／not 與括號編譯成 classic BPF（cBPF）程式，由 AF_PACKET 的 socket filter 在核心執行。
 * 自己實作；不接受原始位元碼。位移假設乙太網路、沒有 VLAN 標籤（硬體剝離的標籤本來就不在資料裡）；
 * 帶內嵌標籤的封包要用 vlan 關鍵字。限制：運算式 ≤ 500 字元、≤ 100 個詞、程式 ≤ 400 條指令。 */
#include "pk.h"
#include <ctype.h>

#define B_LD 0x00
#define B_LDX 0x01
#define B_ALU 0x04
#define B_JMP 0x05
#define B_RET 0x06
#define B_W 0x00
#define B_H 0x08
#define B_B 0x10
#define B_ABS 0x20
#define B_IND 0x40
#define B_LEN 0x80
#define B_MSH 0xa0
#define B_AND 0x50
#define B_JEQ 0x10
#define B_JGT 0x20
#define B_JGE 0x30
#define B_JSET 0x40
#define B_K 0x00
#define SKF_AD_OFF (-0x1000)
#define SKF_AD_VLAN_TAG 44
#define SKF_AD_VLAN_TAG_PRESENT 48

int pk_name_ok(const char *s)
{
	size_t n = strlen(s);
	if (!n || n > 15 || s[0] == '-') return 0;
	for (; *s; s++) if (!(isalnum((unsigned char)*s) || *s == '.' || *s == '_' || *s == '-' || *s == '@')) return 0;
	return 1;
}

enum { N_ETH, N_P4, N_P6, N_H4, N_H6, N_N6, N_PORT4, N_PORT6, N_LEN, N_VLAN, N_AND, N_OR, N_NOT, N_TRUE };
typedef struct { int t; int a, b; uint32_t v, m; uint8_t ip6[16]; int plen; int dir; int lo, hi; } BNode;   /* dir: 0 任一、1 src、2 dst */
typedef struct { BNode n[200]; int nn; PkBpfInsn *prog; int *tt, *tf; int len, max; char *err; size_t en; int bad; int nl; const char *tok[120]; int nt, pos; char buf[520]; } Cg;
#define TRUE_ (-1)
#define FALSE_ (-2)
#define NEXT_ (-3)

static int nn_(Cg *g, int t) { if (g->nn >= 200) { g->bad = 1; snprintf(g->err, g->en, "%s", _("過濾運算式太複雜")); return 0; } memset(&g->n[g->nn], 0, sizeof(BNode)); g->n[g->nn].t = t; return g->nn++; }
static int mk2(Cg *g, int t, int a, int b) { int i = nn_(g, t); g->n[i].a = a; g->n[i].b = b; return i; }
static int eth(Cg *g, uint32_t t) { int i = nn_(g, N_ETH); g->n[i].v = t; return i; }
static int p4(Cg *g, int p) { int i = nn_(g, N_P4); g->n[i].v = (uint32_t)p; return mk2(g, N_AND, eth(g, 0x0800), i); }
static int p6(Cg *g, int p) { int i = nn_(g, N_P6); g->n[i].v = (uint32_t)p; return mk2(g, N_AND, eth(g, 0x86dd), i); }
static int proto_both(Cg *g, int p) { return mk2(g, N_OR, p4(g, p), p6(g, p)); }

static int parse_ip(const char *s, int *af, uint8_t *ip)
{
	unsigned a, b, c, d; char t;
	memset(ip, 0, 16);
	if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &t) == 4 && a < 256 && b < 256 && c < 256 && d < 256) { *af = 4; ip[0] = (uint8_t)a; ip[1] = (uint8_t)b; ip[2] = (uint8_t)c; ip[3] = (uint8_t)d; return 0; }
	if (strchr(s, ':') && strlen(s) < 46) {
		uint16_t gp[8] = { 0 }; int ng = 0, dbl = -1; const char *q = s;
		while (*q && ng < 9) { if (q[0] == ':' && q[1] == ':') { dbl = ng; q += 2; if (!*q) break; continue; } if (*q == ':') q++; char *e; unsigned long v = strtoul(q, &e, 16); if (e == q || v > 0xffff) return -1; if (ng < 8) gp[ng] = (uint16_t)v; ng++; q = e; if (*q && *q != ':') return -1; }
		if (ng > 8 || (dbl < 0 && ng != 8)) return -1;
		uint16_t o[8] = { 0 }; int fill = 8 - ng;
		for (int i = 0, j = 0; i < ng; i++) { if (dbl >= 0 && i == dbl) j += fill; o[j++] = gp[i]; }
		for (int i = 0; i < 8; i++) { ip[2 * i] = (uint8_t)(o[i] >> 8); ip[2 * i + 1] = (uint8_t)o[i]; }
		*af = 6; return 0;
	}
	return -1;
}
static const char *peek(Cg *g) { return g->pos < g->nt ? g->tok[g->pos] : NULL; }
static int is(Cg *g, const char *w) { const char *t = peek(g); return t && !strcasecmp(t, w); }
static int bfail(Cg *g, const char *fmt, const char *a) { if (!g->bad) { g->bad = 1; snprintf(g->err, g->en, fmt, a ? a : ""); } return 0; }

static int host_node(Cg *g, const char *addr, int dir, int plen)
{
	int af; uint8_t ip[16];
	char t[60]; snprintf(t, sizeof t, "%s", addr); char *sl = strchr(t, '/'); if (sl) { *sl = 0; plen = atoi(sl + 1); }
	if (parse_ip(t, &af, ip)) return bfail(g, _("「%s」不是 IP 位址（只支援位址，不做名稱解析）"), addr);
	if (af == 4) {
		if (plen < 0) plen = 32; if (plen > 32) return bfail(g, _("遮罩長度不合法：%s"), addr);
		int i = nn_(g, N_H4); g->n[i].dir = dir; g->n[i].v = (uint32_t)ip[0] << 24 | ip[1] << 16 | ip[2] << 8 | ip[3];
		g->n[i].m = plen ? 0xffffffffu << (32 - plen) : 0; g->n[i].v &= g->n[i].m;
		return mk2(g, N_AND, eth(g, 0x0800), i);
	}
	if (plen < 0) plen = 128; if (plen > 128) return bfail(g, _("遮罩長度不合法：%s"), addr);
	int i = nn_(g, N_H6); g->n[i].dir = dir; memcpy(g->n[i].ip6, ip, 16); g->n[i].plen = plen;
	return mk2(g, N_AND, eth(g, 0x86dd), i);
}
static int port_node(Cg *g, int lo, int hi, int dir, int proto)       /* proto：0 tcp 或 udp，6、17 */
{
	if (lo < 0 || hi > 65535 || lo > hi) return bfail(g, _("埠號必須在 0～65535 之間：%s"), "");
	int a = nn_(g, N_PORT4), b = nn_(g, N_PORT6);
	g->n[a].lo = g->n[b].lo = lo; g->n[a].hi = g->n[b].hi = hi; g->n[a].dir = g->n[b].dir = dir;
	int pa = proto ? p4(g, proto) : mk2(g, N_OR, p4(g, 6), p4(g, 17)), pb = proto ? p6(g, proto) : mk2(g, N_OR, p6(g, 6), p6(g, 17));
	return mk2(g, N_OR, mk2(g, N_AND, pa, a), mk2(g, N_AND, pb, b));
}
static int parse_or(Cg *g);
static int parse_prim(Cg *g)
{
	const char *t = peek(g);
	if (!t) return bfail(g, "%s", _("運算式不完整"));
	if (!strcmp(t, "(")) { g->pos++; int r = parse_or(g); if (!is(g, ")")) return bfail(g, "%s", _("少了右括號")); g->pos++; return r; }
	if (is(g, "not") || !strcmp(t, "!")) { g->pos++; int a = parse_prim(g); int i = nn_(g, N_NOT); g->n[i].a = a; return i; }
	int proto = 0, havep = 0, dir = 0;
	if (is(g, "tcp")) { proto = 6; havep = 1; g->pos++; } else if (is(g, "udp")) { proto = 17; havep = 1; g->pos++; }
	else if (is(g, "icmp")) { g->pos++; return p4(g, 1); } else if (is(g, "icmp6")) { g->pos++; return p6(g, 58); }
	else if (is(g, "arp")) { g->pos++; return eth(g, 0x0806); }
	else if (is(g, "ip6")) { g->pos++; return eth(g, 0x86dd); }
	else if (is(g, "ip")) { g->pos++; return eth(g, 0x0800); }
	else if (is(g, "vlan")) {
		g->pos++; int i = nn_(g, N_VLAN); g->n[i].v = 0xffffffffu;
		const char *v = peek(g); if (v && isdigit((unsigned char)v[0])) { int id = atoi(v); if (id < 0 || id > 4095) return bfail(g, "%s", _("VLAN ID 必須在 0～4095")); g->n[i].v = (uint32_t)id; g->pos++; }
		return i;
	}
	else if (is(g, "less") || is(g, "greater")) { int gt = is(g, "greater"); g->pos++; const char *v = peek(g); if (!v) return bfail(g, "%s", _("less／greater 後面要接長度")); int i = nn_(g, N_LEN); g->n[i].v = (uint32_t)atoi(v); g->n[i].dir = gt; g->pos++; return i; }
	if (is(g, "src")) { dir = 1; g->pos++; } else if (is(g, "dst")) { dir = 2; g->pos++; }
	t = peek(g);
	if (!t) { if (havep && !dir) return proto_both(g, proto); return bfail(g, "%s", _("運算式不完整")); }
	if (is(g, "host")) { g->pos++; const char *a = peek(g); if (!a) return bfail(g, "%s", _("host 後面要接位址")); g->pos++; return host_node(g, a, dir, -1); }
	if (is(g, "net")) { g->pos++; const char *a = peek(g); if (!a) return bfail(g, "%s", _("net 後面要接網段")); g->pos++; return host_node(g, a, dir, -1); }
	if (is(g, "port")) { g->pos++; const char *a = peek(g); if (!a || !isdigit((unsigned char)a[0])) return bfail(g, "%s", _("port 後面要接埠號")); g->pos++; int v = atoi(a); return port_node(g, v, v, dir, proto); }
	if (is(g, "portrange")) { g->pos++; const char *a = peek(g); int lo, hi; if (!a || sscanf(a, "%d-%d", &lo, &hi) != 2) return bfail(g, "%s", _("portrange 要寫成 起-迄")); g->pos++; return port_node(g, lo, hi, dir, proto); }
	if (havep && !dir) return proto_both(g, proto);
	{ int af; uint8_t ip[16]; char tb[60]; snprintf(tb, sizeof tb, "%.59s", t); char *sl = strchr(tb, '/'); if (sl) *sl = 0; if (!parse_ip(tb, &af, ip)) { g->pos++; return host_node(g, t, dir, -1); } }
	return bfail(g, _("看不懂「%s」"), t);
}
static int parse_and(Cg *g)
{
	int a = parse_prim(g);
	while (!g->bad && (is(g, "and") || is(g, "&&") || (peek(g) && strcmp(peek(g), ")") && !is(g, "or") && !is(g, "||")))) {
		if (is(g, "and") || is(g, "&&")) g->pos++;
		int b = parse_prim(g); a = mk2(g, N_AND, a, b);
	}
	return a;
}
static int parse_or(Cg *g)
{
	int a = parse_and(g);
	while (!g->bad && (is(g, "or") || is(g, "||"))) { g->pos++; int b = parse_and(g); a = mk2(g, N_OR, a, b); }
	return a;
}

static int emit(Cg *g, int code, int jt, int jf, uint32_t k)
{
	if (g->len >= g->max - 2) { g->bad = 1; snprintf(g->err, g->en, "%s", _("編譯後的程式太長")); return 0; }
	g->prog[g->len] = (PkBpfInsn){ (uint16_t)code, 0, 0, k }; g->tt[g->len] = jt; g->tf[g->len] = jf; return g->len++;
}
static void gen(Cg *g, int ni, int T, int F);
static void jeq(Cg *g, uint32_t k, int T, int F) { emit(g, B_JMP | B_JEQ | B_K, T, F, k); }
static void gen(Cg *g, int ni, int T, int F)
{
	BNode *n = &g->n[ni];
	switch (n->t) {
	case N_ETH: emit(g, B_LD | B_H | B_ABS, g->len + 1, g->len + 1, 12); jeq(g, n->v, T, F); break;
	case N_P4: emit(g, B_LD | B_B | B_ABS, g->len + 1, g->len + 1, 23); jeq(g, n->v, T, F); break;
	case N_P6: emit(g, B_LD | B_B | B_ABS, g->len + 1, g->len + 1, 20); jeq(g, n->v, T, F); break;
	case N_LEN: emit(g, B_LD | B_W | B_LEN, g->len + 1, g->len + 1, 0); emit(g, B_JMP | (n->dir ? B_JGE : B_JGT) | B_K, n->dir ? T : F, n->dir ? F : T, n->v); break;
	case N_H4: {
		int srcoff = 26, dstoff = 30;
		if (n->dir == 0) { emit(g, B_LD | B_W | B_ABS, g->len + 1, g->len + 1, (uint32_t)srcoff); if (n->m != 0xffffffffu) emit(g, B_ALU | B_AND | B_K, g->len + 1, g->len + 1, n->m); jeq(g, n->v, T, g->len + 1);
			emit(g, B_LD | B_W | B_ABS, g->len + 1, g->len + 1, (uint32_t)dstoff); if (n->m != 0xffffffffu) emit(g, B_ALU | B_AND | B_K, g->len + 1, g->len + 1, n->m); jeq(g, n->v, T, F); }
		else { emit(g, B_LD | B_W | B_ABS, g->len + 1, g->len + 1, (uint32_t)(n->dir == 1 ? srcoff : dstoff)); if (n->m != 0xffffffffu) emit(g, B_ALU | B_AND | B_K, g->len + 1, g->len + 1, n->m); jeq(g, n->v, T, F); }
		break; }
	case N_H6: {
		for (int pass = 0; pass < (n->dir == 0 ? 2 : 1); pass++) {
			int off = (n->dir == 2 || (n->dir == 0 && pass == 1)) ? 38 : 22, last = (n->dir != 0 || pass == 1);
			int words = (n->plen + 31) / 32; if (words < 1) words = 1;
			int lab = g->nl--; int fail = last ? F : lab;                  /* 下一段（任一方向的第二個檢查）；之後修補 */
			int startfix = g->len;
			for (int w = 0; w < words && w < 4; w++) {
				uint32_t v = (uint32_t)n->ip6[4 * w] << 24 | n->ip6[4 * w + 1] << 16 | n->ip6[4 * w + 2] << 8 | n->ip6[4 * w + 3];
				int bits = n->plen - 32 * w; uint32_t m = bits >= 32 ? 0xffffffffu : bits <= 0 ? 0 : 0xffffffffu << (32 - bits);
				emit(g, B_LD | B_W | B_ABS, g->len + 1, g->len + 1, (uint32_t)(off + 4 * w));
				if (m != 0xffffffffu) emit(g, B_ALU | B_AND | B_K, g->len + 1, g->len + 1, m);
				jeq(g, v & m, w == words - 1 || w == 3 ? T : g->len + 1, fail);
			}
			if (!last) for (int i = startfix; i < g->len; i++) { if (g->tf[i] == lab) g->tf[i] = g->len; }
		}
		break; }
	case N_PORT4: case N_PORT6: {
		int six = n->t == N_PORT6;
		if (!six) { emit(g, B_LD | B_H | B_ABS, g->len + 1, g->len + 1, 20); emit(g, B_JMP | B_JSET | B_K, F, g->len + 1, 0x1fff); emit(g, B_LDX | B_B | B_MSH, g->len + 1, g->len + 1, 14); }
		for (int pass = 0; pass < (n->dir == 0 ? 2 : 1); pass++) {
			int last = n->dir != 0 ? 1 : pass == 1, isdst = n->dir == 2 || (n->dir == 0 && pass == 1);
			if (six) emit(g, B_LD | B_H | B_ABS, g->len + 1, g->len + 1, isdst ? 56 : 54); else emit(g, B_LD | B_H | B_IND, g->len + 1, g->len + 1, isdst ? 16 : 14);
			int nextblk = g->nl--;
			if (n->lo == n->hi) jeq(g, (uint32_t)n->lo, T, last ? F : nextblk);
			else { emit(g, B_JMP | B_JGE | B_K, g->len + 1, last ? F : nextblk, (uint32_t)n->lo); emit(g, B_JMP | B_JGT | B_K, last ? F : nextblk, T, (uint32_t)n->hi); }
			if (!last) for (int i = g->len - 3; i < g->len; i++) { if (g->tt[i] == nextblk) g->tt[i] = g->len; if (g->tf[i] == nextblk) g->tf[i] = g->len; }
		}
		break; }
	case N_VLAN: {
		/* 硬體剝離的標籤（輔助資料）或內嵌 0x8100／0x88a8 標籤 */
		int hasid = n->v != 0xffffffffu;
		int base = g->len;
		emit(g, B_LD | B_W | B_ABS, g->len + 1, g->len + 1, (uint32_t)(SKF_AD_OFF + SKF_AD_VLAN_TAG_PRESENT));
		emit(g, B_JMP | B_JEQ | B_K, base + 2, base + (hasid ? 5 : 3) , 1);
		if (hasid) { emit(g, B_LD | B_W | B_ABS, g->len + 1, g->len + 1, (uint32_t)(SKF_AD_OFF + SKF_AD_VLAN_TAG)); emit(g, B_ALU | B_AND | B_K, g->len + 1, g->len + 1, 0xfff); jeq(g, n->v, T, g->len + 1); }
		else emit(g, B_JMP | B_JEQ | B_K, T, T, 0);
		/* 內嵌 */
		int b2 = g->len;
		if (!hasid) { g->tf[base + 1] = b2; }
		else g->tf[base + 1] = b2;
		emit(g, B_LD | B_H | B_ABS, g->len + 1, g->len + 1, 12);
		emit(g, B_JMP | B_JEQ | B_K, g->len + 2, g->len + 1, 0x8100);
		jeq(g, 0x88a8, g->len + 1, F);
		if (hasid) { emit(g, B_LD | B_H | B_ABS, g->len + 1, g->len + 1, 14); emit(g, B_ALU | B_AND | B_K, g->len + 1, g->len + 1, 0xfff); jeq(g, n->v, T, F); }
		else emit(g, B_JMP | B_JEQ | B_K, T, T, 0);
		/* 修補第一段「標籤存在」時直接成功的 T（沒指定 id） */
		break; }
	case N_AND: { int s = g->len, lab = g->nl--; gen(g, n->a, lab, F); int bs = g->len; for (int i = s; i < bs; i++) { if (g->tt[i] == lab) g->tt[i] = bs; if (g->tf[i] == lab) g->tf[i] = bs; } gen(g, n->b, T, F); break; }
	case N_OR: { int s = g->len, lab = g->nl--; gen(g, n->a, T, lab); int bs = g->len; for (int i = s; i < bs; i++) { if (g->tt[i] == lab) g->tt[i] = bs; if (g->tf[i] == lab) g->tf[i] = bs; } gen(g, n->b, T, F); break; }
	case N_NOT: gen(g, n->a, F, T); break;
	}
}

int pk_bpf_compile(const char *expr, PkBpfInsn *prog, int maxn, char *err, size_t en)
{
	Cg *g = calloc(1, sizeof *g);
	g->nl = -10; g->err = err; g->en = en; g->max = maxn > 400 ? 400 : maxn;
	if (err) err[0] = 0;
	size_t L = strlen(expr);
	if (L > 500) { snprintf(err, en, "%s", _("過濾運算式太長（上限 500 字元）")); free(g); return -1; }
	for (size_t i = 0; i < L; i++) if ((unsigned char)expr[i] < 32 && expr[i] != '\t') { snprintf(err, en, "%s", _("含有不合法的控制字元")); free(g); return -1; }
	/* 斷詞 */
	size_t o = 0;
	for (size_t i = 0; i < L && g->nt < 118;) {
		while (i < L && (expr[i] == ' ' || expr[i] == '\t')) i++;
		if (i >= L) break;
		g->tok[g->nt++] = g->buf + o;
		if (expr[i] == '(' || expr[i] == ')' || expr[i] == '!') { g->buf[o++] = expr[i++]; g->buf[o++] = 0; continue; }
		if ((expr[i] == '&' && expr[i + 1] == '&') || (expr[i] == '|' && expr[i + 1] == '|')) { g->buf[o++] = expr[i]; g->buf[o++] = expr[i]; g->buf[o++] = 0; i += 2; continue; }
		while (i < L && expr[i] != ' ' && expr[i] != '\t' && expr[i] != '(' && expr[i] != ')' && o < 510) g->buf[o++] = expr[i++];
		g->buf[o++] = 0;
	}
	if (g->nt >= 118) { snprintf(err, en, "%s", _("過濾運算式的詞太多")); free(g); return -1; }
	int root;
	if (!g->nt) root = nn_(g, N_TRUE);
	else { root = parse_or(g); if (!g->bad && g->pos < g->nt) bfail(g, _("多出來的「%s」"), g->tok[g->pos]); }
	if (g->bad) { free(g); return -1; }
	int *tt = calloc((size_t)g->max + 4, sizeof(int)), *tf = calloc((size_t)g->max + 4, sizeof(int));
	g->prog = prog; g->tt = tt; g->tf = tf;
	if (g->n[root].t == N_TRUE) { emit(g, B_RET | B_K, 0, 0, 262144); free(tt); free(tf); int r = g->len; free(g); return r; }
	gen(g, root, TRUE_, FALSE_);
	if (g->bad) { free(tt); free(tf); free(g); return -1; }
	int acc = g->len, rej = g->len + 1;
	prog[acc] = (PkBpfInsn){ B_RET | B_K, 0, 0, 262144 }; prog[rej] = (PkBpfInsn){ B_RET | B_K, 0, 0, 0 };
	int total = g->len + 2;
	for (int i = 0; i < g->len; i++) {
		if (!(prog[i].code & 0x07) || (prog[i].code & 7) != B_JMP) continue;
		int t = tt[i] == TRUE_ ? acc : tt[i] == FALSE_ ? rej : tt[i], f = tf[i] == TRUE_ ? acc : tf[i] == FALSE_ ? rej : tf[i];
		if (t < 0 || f < 0 || t <= i || f <= i || t - i - 1 > 255 || f - i - 1 > 255 || t >= total || f >= total) { snprintf(err, en, "%s", _("過濾運算式太長，無法編譯")); free(tt); free(tf); free(g); return -1; }
		prog[i].jt = (uint8_t)(t - i - 1); prog[i].jf = (uint8_t)(f - i - 1);
	}
	free(tt); free(tf); free(g);
	return total;
}

/* 使用者空間直譯（測試用）：支援本編譯器產生的指令 */
int pk_bpf_run(const PkBpfInsn *p, int n, const uint8_t *pkt, uint32_t len)
{
	uint32_t A = 0, X = 0;
	for (int pc = 0; pc < n; pc++) {
		const PkBpfInsn *i = &p[pc]; int cls = i->code & 7;
		if (cls == B_LD) {
			int mode = i->code & 0xe0, sz = i->code & 0x18;
			if (mode == B_LEN) { A = len; continue; }
			int64_t off = mode == B_IND ? (int64_t)X + i->k : (int32_t)i->k;
			if (off < 0) { A = 0; continue; }
			int w = sz == B_W ? 4 : sz == B_H ? 2 : 1;
			if ((uint64_t)off + (uint64_t)w > len) return 0;
			A = w == 4 ? (uint32_t)pkt[off] << 24 | pkt[off + 1] << 16 | pkt[off + 2] << 8 | pkt[off + 3] : w == 2 ? (uint32_t)(pkt[off] << 8 | pkt[off + 1]) : pkt[off];
		} else if (cls == B_LDX) { if (i->k + 1 > len) return 0; X = (pkt[i->k] & 0xf) * 4u; }
		else if (cls == B_ALU) A &= i->k;
		else if (cls == B_JMP) { int op = i->code & 0xf0; int c = op == B_JEQ ? A == i->k : op == B_JGT ? A > i->k : op == B_JGE ? A >= i->k : op == B_JSET ? (A & i->k) != 0 : 0; pc += c ? i->jt : i->jf; }
		else if (cls == B_RET) return (int)i->k;
		else return 0;
	}
	return 0;
}
