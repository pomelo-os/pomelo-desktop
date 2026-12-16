/* SPDX-License-Identifier: GPL-3.0-or-later */
/* parse.c — 解析器：OpenVPN 狀態檔、easy-rsa 的 index.txt、日期、JSON（Tailscale 狀態）、netcheck。
 * 輸入都當作不可信：有大小與深度上限，欄位缺漏、未知欄位、截斷都不會當掉。 */
#include "vpn.h"
#include <ctype.h>
#include <math.h>

/* ---- 日期 */
static time_t tm_utc(int Y, int M, int D, int h, int m, int s)
{
	struct tm t = { .tm_year = Y - 1900, .tm_mon = M - 1, .tm_mday = D, .tm_hour = h, .tm_min = m, .tm_sec = s };
	if (M < 1 || M > 12 || D < 1 || D > 31 || h > 23 || m > 59 || s > 60) return 0;
	return timegm(&t);
}
time_t vp_parse_asn1_time(const char *s)
{
	if (!s) return 0;
	size_t l = strspn(s, "0123456789");
	if (s[l] != 'Z' || s[l + 1] > ' ') return 0;
	int v[7] = { 0 };
	if (l == 12) {
		for (int i = 0; i < 6; i++) v[i] = (s[i * 2] - '0') * 10 + (s[i * 2 + 1] - '0');
		return tm_utc(v[0] < 50 ? 2000 + v[0] : 1900 + v[0], v[1], v[2], v[3], v[4], v[5]);
	}
	if (l == 14) {
		int Y = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
		for (int i = 0; i < 5; i++) v[i] = (s[4 + i * 2] - '0') * 10 + (s[5 + i * 2] - '0');
		return tm_utc(Y, v[0], v[1], v[2], v[3], v[4]);
	}
	return 0;
}
time_t vp_parse_openssl_date(const char *s)
{
	if (!s) return 0;
	const char *eq = strchr(s, '=');
	if (eq) s = eq + 1;
	static const char *const mon[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
	char m[8]; int d, h, mi, se, y;
	if (sscanf(s, " %3s %d %d:%d:%d %d", m, &d, &h, &mi, &se, &y) != 6) return 0;
	for (int i = 0; i < 12; i++) if (!strcmp(m, mon[i])) return tm_utc(y, i + 1, d, h, mi, se);
	return 0;
}

/* ---- OpenVPN status-version 3（以 Tab 分隔） */
int vp_parse_status_v3(const char *text, VpnConn *out, int max)
{
	int k = 0;
	if (!text) return 0;
	const char *p = text;
	while (*p && k < max) {
		const char *nl = strchr(p, '\n');
		size_t ll = nl ? (size_t)(nl - p) : strlen(p);
		if (ll > 600) { p = nl ? nl + 1 : p + ll; continue; }
		char line[640]; memcpy(line, p, ll); line[ll] = 0;
		if (ll && line[ll - 1] == '\r') line[ll - 1] = 0;
		p = nl ? nl + 1 : p + ll;
		if (strncmp(line, "CLIENT_LIST\t", 12)) continue;
		char *f[16]; int nf = 0;
		char *q = line + 12;
		f[nf++] = q;
		for (; *q && nf < 16; q++) if (*q == '\t') { *q = 0; f[nf++] = q + 1; }
		if (nf < 8) continue;
		VpnConn *c = &out[k];
		memset(c, 0, sizeof *c);
		vp_cpy(c->name, sizeof c->name, f[0]);
		vp_cpy(c->real, sizeof c->real, f[1]);
		vp_cpy(c->virt, sizeof c->virt, f[2]);
		c->rx = atoll(f[4]); c->tx = atoll(f[5]);
		c->since = nf > 7 ? (time_t)atoll(f[7]) : 0;
		if (!strcmp(c->name, "UNDEF")) continue;
		k++;
	}
	return k;
}

/* ---- easy-rsa 的 index.txt：「狀態<Tab>到期<Tab>撤銷時間<Tab>序號<Tab>檔名<Tab>/CN=名稱」 */
int vp_parse_index(const char *text, VpnClient *out, int max)
{
	int k = 0;
	if (!text) return 0;
	const char *p = text;
	while (*p && k < max) {
		const char *nl = strchr(p, '\n');
		size_t ll = nl ? (size_t)(nl - p) : strlen(p);
		char line[512];
		if (ll >= sizeof line) { p = nl ? nl + 1 : p + ll; continue; }
		memcpy(line, p, ll); line[ll] = 0;
		p = nl ? nl + 1 : p + ll;
		char *f[7]; int nf = 0; char *q = line;
		f[nf++] = q;
		for (; *q && nf < 7; q++) if (*q == '\t') { *q = 0; f[nf++] = q + 1; }
		if (nf < 6 || !f[0][0]) continue;
		char *cn = strstr(f[5], "/CN=");
		if (!cn) continue;
		cn += 4;
		char *end = strchr(cn, '/'); if (end) *end = 0;
		if (!vp_valid_name(cn)) continue;                 /* 伺服器（server）與保留名稱不列入客戶端 */
		VpnClient *c = &out[k++];
		memset(c, 0, sizeof *c);
		c->st = f[0][0];
		vp_cpy(c->name, sizeof c->name, cn);
		c->notafter = vp_parse_asn1_time(f[1]);
		c->revoked = c->st == 'R' ? vp_parse_asn1_time(f[2]) : 0;
		vp_cpy(c->serial, sizeof c->serial, f[3]);
	}
	return k;
}

/* ---- 版本比較 */
int vp_ver_cmp(const char *a0, const char *b0)
{
	char ab[64], bb[64];
	snprintf(ab, sizeof ab, "%.*s", (int)strspn(a0, "0123456789."), a0);
	snprintf(bb, sizeof bb, "%.*s", (int)strspn(b0, "0123456789."), b0);
	const char *a = ab, *b = bb;
	while (*a || *b) {
		while (*a && !isdigit((unsigned char)*a)) a++;
		while (*b && !isdigit((unsigned char)*b)) b++;
		long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
		if (x != y) return x < y ? -1 : 1;
		if (!*a && !*b) break;
	}
	return 0;
}

/* ---- JSON */
struct JNode { int t; char *s; double n; int b; JNode **kid; char **key; int nk, cap; };
enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
#define J_MAXDEPTH 24
#define J_MAXNODES 20000
typedef struct { const char *p, *end; int depth, nodes; } JP;

static JNode *jnew(JP *jp, int t)
{
	if (++jp->nodes > J_MAXNODES) return NULL;
	JNode *n = calloc(1, sizeof *n);
	if (n) n->t = t;
	return n;
}
void vp_json_free(JNode *n)
{
	if (!n) return;
	for (int i = 0; i < n->nk; i++) { vp_json_free(n->kid[i]); if (n->key) free(n->key[i]); }
	free(n->kid); free(n->key); free(n->s); free(n);
}
static void ws(JP *j) { while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++; }
static char *jstr(JP *j)
{
	if (j->p >= j->end || *j->p != '"') return NULL;
	j->p++;
	size_t cap = 32, l = 0;
	char *b = malloc(cap);
	if (!b) return NULL;
	while (j->p < j->end && *j->p != '"') {
		unsigned char c = (unsigned char)*j->p++;
		if (c < 0x20) { free(b); return NULL; }
		if (c == '\\') {
			if (j->p >= j->end) { free(b); return NULL; }
			char e = *j->p++;
			switch (e) {
			case 'n': c = '\n'; break; case 't': c = '\t'; break; case 'r': c = '\r'; break; case 'b': c = '\b'; break; case 'f': c = '\f'; break;
			case '"': case '\\': case '/': c = (unsigned char)e; break;
			case 'u': {
				if (j->end - j->p < 4) { free(b); return NULL; }
				unsigned cp = 0;
				for (int i = 0; i < 4; i++) { char h = j->p[i]; if (!isxdigit((unsigned char)h)) { free(b); return NULL; } cp = cp * 16 + (unsigned)(isdigit((unsigned char)h) ? h - '0' : (tolower((unsigned char)h) - 'a' + 10)); }
				j->p += 4;
				if (cp >= 0xD800 && cp < 0xE000) cp = '?';
				char u[4]; int ul;
				if (cp < 0x80) { u[0] = (char)cp; ul = 1; } else if (cp < 0x800) { u[0] = (char)(0xC0 | cp >> 6); u[1] = (char)(0x80 | (cp & 63)); ul = 2; } else { u[0] = (char)(0xE0 | cp >> 12); u[1] = (char)(0x80 | ((cp >> 6) & 63)); u[2] = (char)(0x80 | (cp & 63)); ul = 3; }
				if (l + (size_t)ul + 1 >= cap) { cap = cap * 2 + 8; b = realloc(b, cap); if (!b) return NULL; }
				memcpy(b + l, u, (size_t)ul); l += (size_t)ul;
				continue;
			}
			default: free(b); return NULL;
			}
		}
		if (l + 2 >= cap) { cap *= 2; char *nb = realloc(b, cap); if (!nb) { free(b); return NULL; } b = nb; }
		b[l++] = (char)c;
	}
	if (j->p >= j->end) { free(b); return NULL; }
	j->p++;
	b[l] = 0;
	return b;
}
static int jadd(JNode *o, char *key, JNode *kid)
{
	if (o->nk >= o->cap) {
		int nc = o->cap ? o->cap * 2 : 8;
		JNode **nk = realloc(o->kid, (size_t)nc * sizeof *nk); if (!nk) return -1; o->kid = nk;
		char **nkey = realloc(o->key, (size_t)nc * sizeof *nkey); if (!nkey) return -1; o->key = nkey;
		o->cap = nc;
	}
	o->kid[o->nk] = kid; o->key[o->nk] = key; o->nk++;
	return 0;
}
static JNode *jval(JP *j)
{
	ws(j);
	if (j->p >= j->end) return NULL;
	if (++j->depth > J_MAXDEPTH) return NULL;
	JNode *n = NULL;
	char c = *j->p;
	if (c == '{' || c == '[') {
		int obj = c == '{';
		j->p++;
		n = jnew(j, obj ? J_OBJ : J_ARR);
		if (!n) { j->depth--; return NULL; }
		ws(j);
		if (j->p < j->end && *j->p == (obj ? '}' : ']')) { j->p++; j->depth--; return n; }
		for (;;) {
			ws(j);
			char *key = NULL;
			if (obj) { key = jstr(j); if (!key) goto bad; ws(j); if (j->p >= j->end || *j->p != ':') { free(key); goto bad; } j->p++; }
			JNode *k = jval(j);
			if (!k) { free(key); goto bad; }
			if (jadd(n, key, k)) { free(key); vp_json_free(k); goto bad; }
			ws(j);
			if (j->p >= j->end) goto bad;
			if (*j->p == ',') { j->p++; continue; }
			if (*j->p == (obj ? '}' : ']')) { j->p++; break; }
			goto bad;
		}
	} else if (c == '"') {
		n = jnew(j, J_STR);
		if (!n) { j->depth--; return NULL; }
		n->s = jstr(j);
		if (!n->s) goto bad;
	} else if (!strncmp(j->p, "true", 4) && j->end - j->p >= 4) { n = jnew(j, J_BOOL); if (!n) { j->depth--; return NULL; } n->b = 1; j->p += 4; }
	else if (!strncmp(j->p, "false", 5) && j->end - j->p >= 5) { n = jnew(j, J_BOOL); if (!n) { j->depth--; return NULL; } j->p += 5; }
	else if (!strncmp(j->p, "null", 4) && j->end - j->p >= 4) { n = jnew(j, J_NULL); if (!n) { j->depth--; return NULL; } j->p += 4; }
	else if (c == '-' || isdigit((unsigned char)c)) {
		char b[40]; size_t l = 0;
		while (j->p < j->end && l < sizeof b - 1 && (isdigit((unsigned char)*j->p) || strchr("+-.eE", *j->p))) b[l++] = *j->p++;
		b[l] = 0;
		n = jnew(j, J_NUM);
		if (!n) { j->depth--; return NULL; }
		n->n = atof(b);
	} else { j->depth--; return NULL; }
	j->depth--;
	return n;
bad:
	vp_json_free(n);
	j->depth--;
	return NULL;
}
JNode *vp_json_parse(const char *s, size_t len)
{
	if (!s || len == 0 || len > 4u * 1024 * 1024) return NULL;
	JP j = { s, s + len, 0, 0 };
	JNode *n = jval(&j);
	if (n) { ws(&j); if (j.p != j.end) { vp_json_free(n); return NULL; } }
	return n;
}
JNode *vp_json_get(const JNode *o, const char *key)
{
	if (!o || o->t != J_OBJ) return NULL;
	for (int i = 0; i < o->nk; i++) if (o->key[i] && !strcmp(o->key[i], key)) return o->kid[i];
	return NULL;
}
const char *vp_json_str(const JNode *n) { return n && n->t == J_STR ? n->s : NULL; }
double vp_json_num(const JNode *n, double d) { return n && n->t == J_NUM ? n->n : d; }
int vp_json_bool(const JNode *n, int d) { return n && n->t == J_BOOL ? n->b : d; }
int vp_json_len(const JNode *n) { return n && (n->t == J_ARR || n->t == J_OBJ) ? n->nk : 0; }
JNode *vp_json_at(const JNode *n, int i, const char **key)
{
	if (!n || (n->t != J_ARR && n->t != J_OBJ) || i < 0 || i >= n->nk) return NULL;
	if (key) *key = n->key ? n->key[i] : NULL;
	return n->kid[i];
}

/* ---- tailscale status --json */
static void strip_dot(char *s) { size_t l = strlen(s); while (l && s[l - 1] == '.') s[--l] = 0; }
static void ips(const JNode *a, char *v4, size_t n4, char *v6, size_t n6)
{
	for (int i = 0; i < vp_json_len(a); i++) {
		const char *s = vp_json_str(vp_json_at(a, i, NULL));
		if (!s) continue;
		if (strchr(s, ':')) { if (!v6[0]) vp_cpy(v6, n6, s); } else if (!v4[0]) vp_cpy(v4, n4, s);
	}
}
static void peer_fill(VpnPeer *p, const JNode *n)
{
	const char *s;
	if ((s = vp_json_str(vp_json_get(n, "HostName")))) vp_cpy(p->name, sizeof p->name, s);
	if ((s = vp_json_str(vp_json_get(n, "DNSName")))) { vp_cpy(p->dns, sizeof p->dns, s); strip_dot(p->dns); }
	if (!p->name[0]) vp_cpy(p->name, sizeof p->name, p->dns);
	if ((s = vp_json_str(vp_json_get(n, "OS")))) vp_cpy(p->os, sizeof p->os, s);
	if ((s = vp_json_str(vp_json_get(n, "LastSeen")))) vp_cpy(p->lastseen, sizeof p->lastseen, s);
	if ((s = vp_json_str(vp_json_get(n, "Relay")))) vp_cpy(p->relay, sizeof p->relay, s);
	if ((s = vp_json_str(vp_json_get(n, "CurAddr")))) vp_cpy(p->curaddr, sizeof p->curaddr, s);
	ips(vp_json_get(n, "TailscaleIPs"), p->ip4, sizeof p->ip4, p->ip6, sizeof p->ip6);
	p->online = vp_json_bool(vp_json_get(n, "Online"), 0);
	p->exit_option = vp_json_bool(vp_json_get(n, "ExitNodeOption"), 0);
	p->exit_active = vp_json_bool(vp_json_get(n, "ExitNode"), 0);
	p->direct = p->curaddr[0] != 0;
	const JNode *t = vp_json_get(n, "Tags");
	for (int i = 0; i < vp_json_len(t); i++) {
		const char *tg = vp_json_str(vp_json_at(t, i, NULL));
		if (!tg) continue;
		size_t l = strlen(p->tags);
		snprintf(p->tags + l, sizeof p->tags - l, "%s%.40s", l ? "," : "", tg);
	}
}
int vp_ts_parse_status(const char *json, size_t len, VpnTsState *st)
{
	memset(st, 0, sizeof *st);
	JNode *r = vp_json_parse(json, len);
	if (!r || r->t != J_OBJ) { vp_json_free(r); return -1; }
	const char *s;
	if ((s = vp_json_str(vp_json_get(r, "BackendState")))) vp_cpy(st->backend, sizeof st->backend, s);
	if ((s = vp_json_str(vp_json_get(r, "Version")))) vp_cpy(st->version, sizeof st->version, s);
	if ((s = vp_json_str(vp_json_get(r, "AuthURL")))) { if (vp_valid_https_url(s)) vp_cpy(st->authurl, sizeof st->authurl, s); }
	const JNode *ct = vp_json_get(r, "CurrentTailnet");
	if ((s = vp_json_str(vp_json_get(ct, "Name")))) vp_cpy(st->tailnet, sizeof st->tailnet, s);
	if ((s = vp_json_str(vp_json_get(ct, "MagicDNSSuffix")))) vp_cpy(st->suffix, sizeof st->suffix, s);
	if (!st->suffix[0] && (s = vp_json_str(vp_json_get(r, "MagicDNSSuffix")))) vp_cpy(st->suffix, sizeof st->suffix, s);
	ips(vp_json_get(r, "TailscaleIPs"), st->ip4, sizeof st->ip4, st->ip6, sizeof st->ip6);
	const JNode *self = vp_json_get(r, "Self");
	if (self) {
		if ((s = vp_json_str(vp_json_get(self, "HostName")))) vp_cpy(st->self_name, sizeof st->self_name, s);
		if ((s = vp_json_str(vp_json_get(self, "DNSName")))) { vp_cpy(st->self_dns, sizeof st->self_dns, s); strip_dot(st->self_dns); }
		if (!st->ip4[0] && !st->ip6[0]) ips(vp_json_get(self, "TailscaleIPs"), st->ip4, sizeof st->ip4, st->ip6, sizeof st->ip6);
		st->self_online = vp_json_bool(vp_json_get(self, "Online"), 0);
		st->self_exit_offer = vp_json_bool(vp_json_get(self, "ExitNodeOption"), 0);
		const JNode *pr = vp_json_get(self, "PrimaryRoutes");
		for (int i = 0; i < vp_json_len(pr) && st->nroutes < 8; i++) { s = vp_json_str(vp_json_at(pr, i, NULL)); if (s) vp_cpy(st->routes[st->nroutes++], sizeof st->routes[0], s); }
	}
	const JNode *h = vp_json_get(r, "Health");
	for (int i = 0; i < vp_json_len(h) && st->nhealth < 4; i++) { s = vp_json_str(vp_json_at(h, i, NULL)); if (s) vp_cpy(st->health[st->nhealth++], sizeof st->health[0], s); }
	const JNode *peers = vp_json_get(r, "Peer");
	for (int i = 0; i < vp_json_len(peers) && st->npeers < 64; i++) {
		const JNode *pn = vp_json_at(peers, i, NULL);
		if (!pn || pn->t != J_OBJ) continue;
		VpnPeer *p = &st->peers[st->npeers];
		memset(p, 0, sizeof *p);
		peer_fill(p, pn);
		if (p->exit_active) { vp_cpy(st->exit_name, sizeof st->exit_name, p->name); st->self_exit_active = 1; }
		st->npeers++;
	}
	st->valid = 1;
	vp_json_free(r);
	return 0;
}

int vp_ts_parse_netcheck(const char *t, VpnNetcheck *nc)
{
	memset(nc, 0, sizeof *nc);
	if (!t) return -1;
	vp_cpy(nc->report, sizeof nc->report, t);
	char *c = strdup(t), *save = NULL;
	if (!c) return -1;
	int got = 0;
	char near_name[48] = "";
	for (char *l = strtok_r(c, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		while (*l == ' ' || *l == '\t' || *l == '*' || *l == '-') l++;
		if (!strncmp(l, "UDP:", 4)) { nc->udp = strstr(l, "true") != NULL; got = 1; }
		else if (!strncmp(l, "IPv4:", 5)) nc->ipv4 = !strncmp(l + 5, " yes", 4);
		else if (!strncmp(l, "IPv6:", 5)) nc->ipv6 = !strncmp(l + 5, " yes", 4);
		else if (!strncmp(l, "MappingVariesByDestIP:", 22)) nc->mapping_varies = strstr(l, "true") != NULL;
		else if (!strncmp(l, "HairPinning:", 12)) nc->hair = strstr(l, "true") != NULL;
		else if (!strncmp(l, "Nearest DERP:", 13)) { char *v = l + 13; while (*v == ' ') v++; vp_cpy(near_name, sizeof near_name, v); vp_cpy(nc->nearest, sizeof nc->nearest, v); }
		else if (near_name[0] && !nc->nearest_ms) {
			char *ms = strstr(l, "ms"), *par = strchr(l, '(');
			if (ms && par && strstr(par, near_name)) { char *col = strchr(l, ':'); if (col) nc->nearest_ms = (int)(atof(col + 1) + 0.5); }
		}
	}
	free(c);
	return got ? 0 : -1;
}
