/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ber.c — BER 編解碼（SNMP 與 X.509 憑證共用），自己實作，不依賴 net-snmp */
#include "ns.h"
#include <ctype.h>

void nb_init(NsBuf *b) { memset(b, 0, sizeof *b); }
void nb_free(NsBuf *b) { free(b->p); memset(b, 0, sizeof *b); }
void nb_put(NsBuf *b, const void *d, size_t n)
{
	if (b->err) return;
	if (b->len + n > b->cap) {
		size_t nc = b->cap ? b->cap * 2 : 256;
		while (nc < b->len + n) nc *= 2;
		if (nc > (1u << 20)) { b->err = 1; return; }
		uint8_t *np = realloc(b->p, nc);
		if (!np) { b->err = 1; return; }
		b->p = np; b->cap = nc;
	}
	if (n) memcpy(b->p + b->len, d, n);
	b->len += n;
}
void nb_byte(NsBuf *b, int v) { uint8_t c = (uint8_t)v; nb_put(b, &c, 1); }

size_t ber_len_enc(uint8_t *o, size_t len)
{
	if (len < 128) { o[0] = (uint8_t)len; return 1; }
	if (len < 256) { o[0] = 0x81; o[1] = (uint8_t)len; return 2; }
	o[0] = 0x82; o[1] = (uint8_t)(len >> 8); o[2] = (uint8_t)len;
	return 3;
}
void ber_tlv(NsBuf *b, int tag, const void *d, size_t n)
{
	uint8_t h[4];
	nb_byte(b, tag);
	size_t l = ber_len_enc(h, n);
	nb_put(b, h, l);
	nb_put(b, d, n);
}
void ber_int(NsBuf *b, long long v)
{
	uint8_t t[9];
	int n = 0;
	unsigned long long u = (unsigned long long)v;
	for (int i = 7; i >= 0; i--) t[n++] = (uint8_t)(u >> (i * 8));
	int s = 0;
	while (s < 7 && ((t[s] == 0 && !(t[s + 1] & 0x80)) || (t[s] == 0xff && (t[s + 1] & 0x80)))) s++;
	ber_tlv(b, 0x02, t + s, (size_t)(n - s));
}
void ber_str(NsBuf *b, const char *s, size_t n) { ber_tlv(b, 0x04, s, n); }
void ber_null(NsBuf *b) { ber_tlv(b, 0x05, "", 0); }
int ber_oid_enc(NsBuf *b, const uint32_t *oid, int n)
{
	uint8_t t[SNMP_MAXOID * 5 + 2];
	int k = 0;
	if (n < 2) return -1;
	t[k++] = (uint8_t)(oid[0] * 40 + oid[1]);
	for (int i = 2; i < n; i++) {
		uint32_t v = oid[i];
		uint8_t tmp[5];
		int m = 0;
		do { tmp[m++] = (uint8_t)(v & 0x7f); v >>= 7; } while (v);
		while (m) { m--; t[k++] = (uint8_t)(tmp[m] | (m ? 0x80 : 0)); }
	}
	ber_tlv(b, 0x06, t, (size_t)k);
	return 0;
}

int ber_next(const uint8_t *p, size_t len, int *tag, const uint8_t **val, size_t *vlen)
{
	if (len < 2) return -1;
	*tag = p[0];
	if ((p[0] & 0x1f) == 0x1f) return -1;      /* 不支援多位元組 tag */
	size_t l = p[1], hl = 2;
	if (l & 0x80) {
		int nb = (int)(l & 0x7f);
		if (nb < 1 || nb > 3 || (size_t)nb + 2 > len) return -1;
		l = 0;
		for (int i = 0; i < nb; i++) l = (l << 8) | p[2 + i];
		hl = 2 + (size_t)nb;
	}
	if (l > len - hl) return -1;
	*val = p + hl; *vlen = l;
	return (int)(hl + l);
}
int ber_oid_dec(const uint8_t *v, size_t n, uint32_t *oid, int max)
{
	if (!n || max < 2) return -1;
	int k = 0;
	oid[k++] = v[0] / 40 > 2 ? 2 : v[0] / 40;
	oid[k++] = v[0] - oid[0] * 40;
	uint32_t cur = 0;
	for (size_t i = 1; i < n; i++) {
		cur = (cur << 7) | (v[i] & 0x7f);
		if (!(v[i] & 0x80)) { if (k >= max) return -1; oid[k++] = cur; cur = 0; }
	}
	return k;
}
long long ber_int_dec(const uint8_t *v, size_t n)
{
	if (!n) return 0;
	unsigned long long r = (v[0] & 0x80) ? ~0ull : 0;
	for (size_t i = 0; i < n && i < 8; i++) r = (r << 8) | v[i];
	return (long long)r;
}
int oid_str(const uint32_t *o, int n, char *out, size_t sz)
{
	size_t k = 0;
	out[0] = 0;
	for (int i = 0; i < n && k + 12 < sz; i++) k += (size_t)snprintf(out + k, sz - k, "%s%u", i ? "." : "", o[i]);
	return (int)k;
}
int oid_parse(const char *s, uint32_t *oid, int max)
{
	int n = 0;
	if (*s == '.') s++;
	while (*s && n < max) {
		char *e;
		unsigned long v = strtoul(s, &e, 10);
		if (e == s) return -1;
		oid[n++] = (uint32_t)v;
		if (*e == '.') e++;
		else if (*e) return -1;
		s = e;
	}
	return n;
}
