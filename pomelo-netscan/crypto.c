/* SPDX-License-Identifier: GPL-3.0-or-later */
/* crypto.c — SNMPv3（USM）用的密碼學：MD5、SHA-1、SHA-2（224／256／384／512）、HMAC、AES（128／192／256，只用加密方向，給 CFB）、
 * RFC 3414 的密碼轉金鑰與金鑰本地化。
 *
 * 為什麼自己實作而不是 dlopen libcrypto：這幾個元件加起來不到 500 行、可以逐一用 RFC／FIPS／NIST 的測試向量驗證（見 test/test-netscan.c），
 * 不會因為某個發行版沒有裝 libssl 或版本不同（OpenSSL 3 把 MD5／DES 移到 legacy provider）而讓 v3 悄悄不能用，也不新增任何相依。
 * DES 沒有做（56 位元金鑰，已被淘汰，明說不支援）；HMAC-MD5-96 只為相容舊設備而保留，介面標示不安全。 */
#include "ns.h"

#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
#define ROR64(x, n) (((x) >> (n)) | ((x) << (64 - (n))))

/* ---------------------------------------------------------------- MD5（RFC 1321） */
static const uint32_t md5_k[64] = {
	0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
	0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
	0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
	0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
static const int md5_s[64] = { 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
	4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };
static void md5_block(uint32_t *h, const uint8_t *p)
{
	uint32_t w[16], a = h[0], b = h[1], c = h[2], d = h[3];
	for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] | (uint32_t)p[i * 4 + 1] << 8 | (uint32_t)p[i * 4 + 2] << 16 | (uint32_t)p[i * 4 + 3] << 24;
	for (int i = 0; i < 64; i++) {
		uint32_t f; int g;
		if (i < 16) { f = (b & c) | (~b & d); g = i; }
		else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
		else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
		else { f = c ^ (b | ~d); g = (7 * i) & 15; }
		uint32_t t = d; d = c; c = b;
		b = b + ROL(a + f + md5_k[i] + w[g], md5_s[i]);
		a = t;
	}
	h[0] += a; h[1] += b; h[2] += c; h[3] += d;
}

/* ---------------------------------------------------------------- SHA-1／SHA-256／SHA-224（FIPS 180-4） */
static void sha1_block(uint32_t *h, const uint8_t *p)
{
	uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
	for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
	for (int i = 16; i < 80; i++) w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	for (int i = 0; i < 80; i++) {
		uint32_t f, k;
		if (i < 20) { f = (b & c) | (~b & d); k = 0x5a827999; }
		else if (i < 40) { f = b ^ c ^ d; k = 0x6ed9eba1; }
		else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdc; }
		else { f = b ^ c ^ d; k = 0xca62c1d6; }
		uint32_t t = ROL(a, 5) + f + e + k + w[i];
		e = d; d = c; c = ROL(b, 30); b = a; a = t;
	}
	h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}
static const uint32_t k256[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
static void sha256_block(uint32_t *h, const uint8_t *p)
{
	uint32_t w[64], v[8];
	for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	memcpy(v, h, sizeof v);
	for (int i = 0; i < 64; i++) {
		uint32_t S1 = ROR(v[4], 6) ^ ROR(v[4], 11) ^ ROR(v[4], 25), ch = (v[4] & v[5]) ^ (~v[4] & v[6]), t1 = v[7] + S1 + ch + k256[i] + w[i];
		uint32_t S0 = ROR(v[0], 2) ^ ROR(v[0], 13) ^ ROR(v[0], 22), mj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]), t2 = S0 + mj;
		v[7] = v[6]; v[6] = v[5]; v[5] = v[4]; v[4] = v[3] + t1; v[3] = v[2]; v[2] = v[1]; v[1] = v[0]; v[0] = t1 + t2;
	}
	for (int i = 0; i < 8; i++) h[i] += v[i];
}
/* ---------------------------------------------------------------- SHA-512／SHA-384 */
static const uint64_t k512[80] = {
	0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
	0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL, 0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
	0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL, 0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
	0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
	0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL, 0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
	0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
	0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
	0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL, 0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
	0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
	0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL };
static void sha512_block(uint64_t *h, const uint8_t *p)
{
	uint64_t w[80], v[8];
	for (int i = 0; i < 16; i++) { w[i] = 0; for (int k = 0; k < 8; k++) w[i] = w[i] << 8 | p[i * 8 + k]; }
	for (int i = 16; i < 80; i++) {
		uint64_t s0 = ROR64(w[i - 15], 1) ^ ROR64(w[i - 15], 8) ^ (w[i - 15] >> 7), s1 = ROR64(w[i - 2], 19) ^ ROR64(w[i - 2], 61) ^ (w[i - 2] >> 6);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	memcpy(v, h, sizeof v);
	for (int i = 0; i < 80; i++) {
		uint64_t S1 = ROR64(v[4], 14) ^ ROR64(v[4], 18) ^ ROR64(v[4], 41), ch = (v[4] & v[5]) ^ (~v[4] & v[6]), t1 = v[7] + S1 + ch + k512[i] + w[i];
		uint64_t S0 = ROR64(v[0], 28) ^ ROR64(v[0], 34) ^ ROR64(v[0], 39), mj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]), t2 = S0 + mj;
		v[7] = v[6]; v[6] = v[5]; v[5] = v[4]; v[4] = v[3] + t1; v[3] = v[2]; v[2] = v[1]; v[1] = v[0]; v[0] = t1 + t2;
	}
	for (int i = 0; i < 8; i++) h[i] += v[i];
}

/* 串流式雜湊：給 1 MB 密碼擴展用（不用一次把 1 MB 放進記憶體） */
typedef struct { int alg; uint32_t h32[8]; uint64_t h64[8]; uint8_t buf[128]; size_t n; uint64_t total; } Hctx;
static int hash_len(int alg) { static const int l[] = { 0, 16, 20, 28, 32, 48, 64 }; return alg >= 1 && alg <= 6 ? l[alg] : 0; }
static int hash_blk(int alg) { return alg >= 5 ? 128 : 64; }
static void h_init(Hctx *c, int alg)
{
	memset(c, 0, sizeof *c);
	c->alg = alg;
	static const uint32_t m5[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 }, s1[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 },
		s224[8] = { 0xc1059ed8, 0x367cd507, 0x3070dd17, 0xf70e5939, 0xffc00b31, 0x68581511, 0x64f98fa7, 0xbefa4fa4 },
		s256[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
	static const uint64_t s384[8] = { 0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL, 0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL, 0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL, 0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL },
		s512[8] = { 0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL, 0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL };
	switch (alg) {
	case 1: memcpy(c->h32, m5, sizeof m5); break;
	case 2: memcpy(c->h32, s1, sizeof s1); break;
	case 3: memcpy(c->h32, s224, sizeof s224); break;
	case 4: memcpy(c->h32, s256, sizeof s256); break;
	case 5: memcpy(c->h64, s384, sizeof s384); break;
	case 6: memcpy(c->h64, s512, sizeof s512); break;
	}
}
static void h_block(Hctx *c, const uint8_t *p)
{
	switch (c->alg) { case 1: md5_block(c->h32, p); break; case 2: sha1_block(c->h32, p); break; case 3: case 4: sha256_block(c->h32, p); break; default: sha512_block(c->h64, p); }
}
static void h_update(Hctx *c, const uint8_t *d, size_t n)
{
	size_t bs = (size_t)hash_blk(c->alg);
	c->total += n;
	while (n) {
		size_t k = bs - c->n < n ? bs - c->n : n;
		memcpy(c->buf + c->n, d, k);
		c->n += k; d += k; n -= k;
		if (c->n == bs) { h_block(c, c->buf); c->n = 0; }
	}
}
static void h_final(Hctx *c, uint8_t *out)
{
	size_t bs = (size_t)hash_blk(c->alg), lenb = bs == 128 ? 16 : 8;
	uint64_t bits = c->total * 8;
	uint8_t pad[256] = { 0x80 };
	size_t padn = (c->n < bs - lenb ? bs - lenb - c->n : 2 * bs - lenb - c->n);
	uint8_t lb[16] = { 0 };
	for (int i = 0; i < 8; i++) lb[lenb - 1 - (size_t)i] = (uint8_t)(bits >> (8 * i));
	if (c->alg == 1) { for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (8 * i)); }       /* MD5 的長度是小端 */
	Hctx t = *c;
	h_update(&t, pad, padn);
	h_update(&t, lb, lenb);
	int L = hash_len(c->alg);
	if (c->alg == 1) { for (int i = 0; i < 4; i++) for (int k = 0; k < 4; k++) out[i * 4 + k] = (uint8_t)(t.h32[i] >> (8 * k)); }
	else if (c->alg <= 4) { uint8_t tmp[32]; for (int i = 0; i < 8; i++) for (int k = 0; k < 4; k++) tmp[i * 4 + k] = (uint8_t)(t.h32[i] >> (24 - 8 * k)); memcpy(out, tmp, (size_t)L); }
	else { uint8_t tmp[64]; for (int i = 0; i < 8; i++) for (int k = 0; k < 8; k++) tmp[i * 8 + k] = (uint8_t)(t.h64[i] >> (56 - 8 * k)); memcpy(out, tmp, (size_t)L); }
}
int ns_hash_len(int alg) { return hash_len(alg); }
int ns_hash(int alg, const uint8_t *d, size_t n, uint8_t *out) { Hctx c; h_init(&c, alg); h_update(&c, d, n); h_final(&c, out); return hash_len(alg); }
void ns_hmac(int alg, const uint8_t *key, size_t kl, const uint8_t *d, size_t n, uint8_t *out)
{
	size_t bs = (size_t)hash_blk(alg);
	uint8_t k[128] = { 0 }, ip[128], op[128], inner[64];
	if (kl > bs) ns_hash(alg, key, kl, k); else memcpy(k, key, kl);
	for (size_t i = 0; i < bs; i++) { ip[i] = k[i] ^ 0x36; op[i] = k[i] ^ 0x5c; }
	Hctx c;
	h_init(&c, alg); h_update(&c, ip, bs); h_update(&c, d, n); h_final(&c, inner);
	h_init(&c, alg); h_update(&c, op, bs); h_update(&c, inner, (size_t)hash_len(alg)); h_final(&c, out);
}

/* ---------------------------------------------------------------- AES（FIPS 197），只做加密；sbox 用 GF(2^8) 的反元素算出來，不手打表 */
static uint8_t sbox[256];
static int sbox_ok;
static uint8_t xt(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
static uint8_t gmul(uint8_t a, uint8_t b) { uint8_t r = 0; while (b) { if (b & 1) r ^= a; a = xt(a); b >>= 1; } return r; }
static void sbox_init(void)
{
	if (sbox_ok) return;
	uint8_t inv[256] = { 0 };
	for (int a = 1; a < 256; a++) for (int b = 1; b < 256; b++) if (gmul((uint8_t)a, (uint8_t)b) == 1) { inv[a] = (uint8_t)b; break; }
	for (int i = 0; i < 256; i++) {
		uint8_t x = inv[i], y = x;
		for (int k = 0; k < 4; k++) { x = (uint8_t)((x << 1) | (x >> 7)); y ^= x; }
		sbox[i] = y ^ 0x63;
	}
	sbox_ok = 1;
}
typedef struct { uint8_t rk[240]; int nr; } Aes;
static void aes_setkey(Aes *a, const uint8_t *key, int bits)
{
	sbox_init();
	int nk = bits / 32, nr = nk + 6, total = 4 * (nr + 1);
	a->nr = nr;
	memcpy(a->rk, key, (size_t)nk * 4);
	uint8_t rc = 1;
	for (int i = nk; i < total; i++) {
		uint8_t t[4];
		memcpy(t, a->rk + (i - 1) * 4, 4);
		if (i % nk == 0) { uint8_t x = t[0]; t[0] = sbox[t[1]] ^ rc; t[1] = sbox[t[2]]; t[2] = sbox[t[3]]; t[3] = sbox[x]; rc = xt(rc); }
		else if (nk > 6 && i % nk == 4) for (int k = 0; k < 4; k++) t[k] = sbox[t[k]];
		for (int k = 0; k < 4; k++) a->rk[i * 4 + k] = a->rk[(i - nk) * 4 + k] ^ t[k];
	}
}
static void aes_enc(const Aes *a, const uint8_t *in, uint8_t *out)
{
	uint8_t s[16], t[16];
	for (int i = 0; i < 16; i++) s[i] = in[i] ^ a->rk[i];
	for (int r = 1; r <= a->nr; r++) {
		for (int i = 0; i < 16; i++) t[i] = sbox[s[i]];
		static const int sh[16] = { 0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11 };
		for (int i = 0; i < 16; i++) s[i] = t[sh[i]];
		if (r < a->nr) for (int c = 0; c < 4; c++) {
			uint8_t *p = s + c * 4, x0 = p[0], x1 = p[1], x2 = p[2], x3 = p[3];
			p[0] = xt(x0) ^ (xt(x1) ^ x1) ^ x2 ^ x3; p[1] = x0 ^ xt(x1) ^ (xt(x2) ^ x2) ^ x3; p[2] = x0 ^ x1 ^ xt(x2) ^ (xt(x3) ^ x3); p[3] = (xt(x0) ^ x0) ^ x1 ^ x2 ^ xt(x3);
		}
		for (int i = 0; i < 16; i++) s[i] ^= a->rk[r * 16 + i];
	}
	memcpy(out, s, 16);
}
void ns_aes_encrypt_block(const uint8_t *key, int bits, const uint8_t *in, uint8_t *out) { Aes a; aes_setkey(&a, key, bits); aes_enc(&a, in, out); }
/* CFB128（RFC 3826）：加密 C = P xor E(前一個密文)；解密用同一個 E，所以 decrypt 只改「回饋的是密文」 */
void ns_aes_cfb(const uint8_t *key, int bits, const uint8_t *iv, const uint8_t *in, uint8_t *out, size_t n, int decrypt)
{
	Aes a;
	uint8_t reg[16], ks[16];
	aes_setkey(&a, key, bits);
	memcpy(reg, iv, 16);
	for (size_t i = 0; i < n; i += 16) {
		aes_enc(&a, reg, ks);
		size_t k = n - i < 16 ? n - i : 16;
		for (size_t j = 0; j < k; j++) {
			uint8_t c = decrypt ? in[i + j] : (uint8_t)(in[i + j] ^ ks[j]);
			out[i + j] = (uint8_t)(in[i + j] ^ ks[j]);
			if (k == 16) reg[j] = c;
		}
	}
}

/* ---------------------------------------------------------------- RFC 3414：密碼轉金鑰（1 MB 重複展開）與本地化 */
void usm_passkey(int alg, const char *pass, uint8_t *key)
{
	Hctx c;
	size_t pl = strlen(pass);
	uint8_t buf[64];
	if (!pl) { memset(key, 0, (size_t)hash_len(alg)); return; }
	h_init(&c, alg);
	size_t count = 0, idx = 0;
	while (count < 1048576) {
		for (int i = 0; i < 64; i++) buf[i] = (uint8_t)pass[idx++ % pl];
		h_update(&c, buf, 64);
		count += 64;
	}
	h_final(&c, key);
}
void usm_localize(int alg, const uint8_t *ku, const uint8_t *eid, size_t el, uint8_t *kul)
{
	uint8_t b[160];
	int L = hash_len(alg);
	memcpy(b, ku, (size_t)L); memcpy(b + L, eid, el); memcpy(b + L + el, ku, (size_t)L);
	ns_hash(alg, b, (size_t)L * 2 + el, kul);
}
