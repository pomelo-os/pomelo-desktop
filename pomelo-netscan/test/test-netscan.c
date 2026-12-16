/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test-netscan.c — pomelo-netscan 核心單元測試（不需要顯示器、不需要網路、不需要特權）
 * 編譯：make test；全部在暫存資料夾（TESTTMP）裡做，HOME／XDG 指到那裡。 */
#include "../ns.h"
#include "../topo.h"
#include "../pkt.h"
#include "../cve.h"
#include <unistd.h>
#include <sys/stat.h>
#include <math.h>

static int nfail, npass;
#define CHECK(c) do { if (c) npass++; else { nfail++; fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static NsDev *mk(NsDevs *s, const char *ip, const char *mac) { return nd_get(s, ip, mac, 1); }
static void ports(NsDev *d, ...) { va_list ap; va_start(ap, d); int p; while ((p = va_arg(ap, int)) > 0) nd_port(d, p, 0, "", NULL); va_end(ap); }

static void t_ber_snmp(void)
{
	NsBuf b; nb_init(&b);
	ber_int(&b, 300); ber_int(&b, -1); ber_int(&b, 0);
	int tag; const uint8_t *v; size_t vl; int n = ber_next(b.p, b.len, &tag, &v, &vl);
	CHECK(n > 0 && tag == 2 && ber_int_dec(v, vl) == 300);
	n = ber_next(b.p + n, b.len - (size_t)n, &tag, &v, &vl);
	CHECK(ber_int_dec(v, vl) == -1);
	uint32_t o[8] = { 1, 3, 6, 1, 2, 1, 1, 5 }, o2[16];
	NsBuf ob; nb_init(&ob); ber_oid_enc(&ob, o, 8);
	ber_next(ob.p, ob.len, &tag, &v, &vl);
	int k = ber_oid_dec(v, vl, o2, 16);
	CHECK(k == 8 && !memcmp(o, o2, sizeof o));
	char s[64]; oid_str(o2, k, s, sizeof s); CHECK(!strcmp(s, "1.3.6.1.2.1.1.5"));
	nb_free(&b); nb_free(&ob);
	/* 編碼 GET 再解碼；大 OID 分量（> 127）要用多位元組 */
	NsSnmpMsg m = { .ver = 1, .pdu = 0, .reqid = 12345 };
	snprintf(m.community, sizeof m.community, "labro");
	uint32_t oids[1][SNMP_MAXOID] = { { 1, 3, 6, 1, 4, 1, 14988, 1, 1 } };
	int ns[1] = { 9 };
	uint8_t buf[300];
	int len = snmp_encode(&m, (const uint32_t (*)[SNMP_MAXOID])oids, ns, 1, 0, buf, sizeof buf);
	CHECK(len > 20 && buf[0] == 0x30);
	NsSnmpMsg d;
	CHECK(snmp_decode(buf, (size_t)len, &d) == 0 && d.reqid == 12345 && !strcmp(d.community, "labro") && d.vb[0].oid[6] == 14988);
	/* 手工依 RFC 3416 組出的 v2c GetResponse（sysName.0 = "SW1"）：不是從真實設備擷取，是格式樣本 */
	static const uint8_t resp[] = { 0x30, 0x28, 0x02, 0x01, 0x01, 0x04, 0x05, 'l', 'a', 'b', 'r', 'o', 0xa2, 0x1c, 0x02, 0x02, 0x30, 0x39, 0x02, 0x01, 0x00, 0x02, 0x01, 0x00, 0x30, 0x10, 0x30, 0x0e, 0x06, 0x07, 0x2b, 0x06, 0x01, 0x02, 0x01, 0x01, 0x05, 0x04, 0x03, 'S', 'W', '1' };
	CHECK(snmp_decode(resp, sizeof resp, &d) == 0 && d.pdu == 2 && d.nvb == 1 && d.vb[0].tag == 4);
	char t[40]; snmp_vb_text(&d.vb[0], t, sizeof t); CHECK(!strcmp(t, "SW1"));
	/* 截斷、亂碼不可當機 */
	for (size_t i = 0; i < sizeof resp; i++) snmp_decode(resp, i, &d);
	uint8_t junk[64]; for (int i = 0; i < 64; i++) junk[i] = (uint8_t)(i * 37 + 11);
	CHECK(snmp_decode(junk, sizeof junk, &d) != 0);
	/* SET 不存在：編碼器只會產生 GET／GETNEXT／GETBULK */
	NsSnmpMsg ms = { .ver = 1, .pdu = 3 }; snprintf(ms.community, sizeof ms.community, "x");
	len = snmp_encode(&ms, (const uint32_t (*)[SNMP_MAXOID])oids, ns, 1, 0, buf, sizeof buf);
	CHECK(len > 0 && buf[len - 1 - 11 - 2 - 2] != 0xA3);
	NsBuf pb; (void)pb;
	CHECK(snmp_get("8.8.8.8", &(NsSnmpCfg){ .ver = 1, .timeout_ms = 100, .community = "x" }, oids[0], 9, &d.vb[0]) == -1);   /* 公網位址：不送 */
}

/* ---- SNMPv3／密碼學：用公開標準測試向量逐項驗證 ---- */
static void hx(const uint8_t *b, size_t n, char *o) { for (size_t i = 0; i < n; i++) sprintf(o + 2 * i, "%02x", b[i]); }
static int hexeq(const uint8_t *b, size_t n, const char *want) { char o[200]; hx(b, n, o); return !strcmp(o, want); }
static void unhex(const char *h, uint8_t *o) { for (; h[0] && h[1]; h += 2) { unsigned v; sscanf(h, "%2x", &v); *o++ = (uint8_t)v; } }
static void t_crypto(void)
{
	uint8_t o[64];
	const char *abc = "abc";
	ns_hash(NSH_MD5, (const uint8_t *)abc, 3, o);    CHECK(hexeq(o, 16, "900150983cd24fb0d6963f7d28e17f72"));
	ns_hash(NSH_SHA1, (const uint8_t *)abc, 3, o);   CHECK(hexeq(o, 20, "a9993e364706816aba3e25717850c26c9cd0d89d"));
	ns_hash(NSH_SHA224, (const uint8_t *)abc, 3, o); CHECK(hexeq(o, 28, "23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da7"));
	ns_hash(NSH_SHA256, (const uint8_t *)abc, 3, o); CHECK(hexeq(o, 32, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
	ns_hash(NSH_SHA384, (const uint8_t *)abc, 3, o); CHECK(hexeq(o, 48, "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7"));
	ns_hash(NSH_SHA512, (const uint8_t *)abc, 3, o); CHECK(hexeq(o, 64, "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"));
	/* 跨區塊邊界（55／56／64／111／112／128 位元組）要和 sha256sum 等一致：用 "a"*N 的已知值 */
	{ uint8_t a[200]; memset(a, 'a', sizeof a);
	  ns_hash(NSH_SHA256, a, 56, o);  CHECK(hexeq(o, 32, "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a"));
	  ns_hash(NSH_SHA1, a, 64, o);    CHECK(hexeq(o, 20, "0098ba824b5c16427bd7a1122a5a442a25ec644d"));
	  ns_hash(NSH_MD5, a, 64, o);     CHECK(hexeq(o, 16, "014842d480b571495a4a0363793f7367")); }
	/* HMAC：RFC 2202（MD5、SHA-1）與 RFC 4231（SHA-2）案例 1 */
	uint8_t k20[20]; memset(k20, 0x0b, 20);
	ns_hmac(NSH_MD5, k20, 16, (const uint8_t *)"Hi There", 8, o);    CHECK(hexeq(o, 16, "9294727a3638bb1c13f48ef8158bfc9d"));
	ns_hmac(NSH_SHA1, k20, 20, (const uint8_t *)"Hi There", 8, o);   CHECK(hexeq(o, 20, "b617318655057264e28bc0b6fb378c8ef146be00"));
	ns_hmac(NSH_SHA224, k20, 20, (const uint8_t *)"Hi There", 8, o); CHECK(hexeq(o, 28, "896fb1128abbdf196832107cd49df33f47b4b1169912ba4f53684b22"));
	ns_hmac(NSH_SHA256, k20, 20, (const uint8_t *)"Hi There", 8, o); CHECK(hexeq(o, 32, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));
	ns_hmac(NSH_SHA384, k20, 20, (const uint8_t *)"Hi There", 8, o); CHECK(hexeq(o, 48, "afd03944d84895626b0825f4ab46907f15f9dadbe4101ec682aa034c7cebc59cfaea9ea9076ede7f4af152e8b2fa9cb6"));
	ns_hmac(NSH_SHA512, k20, 20, (const uint8_t *)"Hi There", 8, o); CHECK(hexeq(o, 64, "87aa7cdea5ef619d4ff0b4241a1d6cb02379f4e2ce4ec2787ad0b30545e17cdedaa833b7d6b8a702038b274eaea3f4e4be9d914eeb61f1702e696c203a126854"));
	/* RFC 3414 附錄 A.3：密碼 maplesyrup、engineID 000000000000000000000002 */
	uint8_t eid[12], ku[64], kl[64];
	unhex("000000000000000000000002", eid);
	usm_passkey(NSH_MD5, "maplesyrup", ku);  CHECK(hexeq(ku, 16, "9faf3283884e92834ebc9847d8edd963"));
	usm_localize(NSH_MD5, ku, eid, 12, kl);  CHECK(hexeq(kl, 16, "526f5eed9fcce26f8964c2930787d82b"));
	usm_passkey(NSH_SHA1, "maplesyrup", ku); CHECK(hexeq(ku, 20, "9fb5cc0381497b3793528939ff788d5d79145211"));
	usm_localize(NSH_SHA1, ku, eid, 12, kl); CHECK(hexeq(kl, 20, "6695febc9288e36282235fc7151f128497b38f3f"));
	/* AES：FIPS-197 附錄 C 的三種金鑰長度 */
	uint8_t key[32], pt[16], ct[16];
	for (int i = 0; i < 32; i++) key[i] = (uint8_t)i;
	unhex("00112233445566778899aabbccddeeff", pt);
	ns_aes_encrypt_block(key, 128, pt, ct); CHECK(hexeq(ct, 16, "69c4e0d86a7b0430d8cdb78070b4c55a"));
	ns_aes_encrypt_block(key, 192, pt, ct); CHECK(hexeq(ct, 16, "dda97ca4864cdfe06eaf70a0ec0d7191"));
	ns_aes_encrypt_block(key, 256, pt, ct); CHECK(hexeq(ct, 16, "8ea2b7ca516745bfeafc49904b496089"));
	/* AES-CFB128：NIST SP 800-38A F.3.13／F.3.15／F.3.17 */
	uint8_t iv[16], p2[32], c2[32], back[32];
	unhex("000102030405060708090a0b0c0d0e0f", iv);
	unhex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51", p2);
	unhex("2b7e151628aed2a6abf7158809cf4f3c", key);
	ns_aes_cfb(key, 128, iv, p2, c2, 32, 0);
	CHECK(hexeq(c2, 32, "3b3fd92eb72dad20333449f8e83cfb4ac8a64537a0b3a93fcde3cdad9f1ce58b"));
	ns_aes_cfb(key, 128, iv, c2, back, 32, 1); CHECK(!memcmp(back, p2, 32));
	unhex("8e73b0f7da0e6452c810f32b809079e562f8ead2522c6b7b", key);
	ns_aes_cfb(key, 192, iv, p2, c2, 16, 0); CHECK(hexeq(c2, 16, "cdc80d6fddf18cab34c25909c99a4174"));
	unhex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4", key);
	ns_aes_cfb(key, 256, iv, p2, c2, 16, 0); CHECK(hexeq(c2, 16, "dc7e84bfda79164b7ecd8486985d3860"));
	/* 非 16 倍數長度（SNMP 的 ScopedPDU 長度任意）要能來回 */
	{ uint8_t a[37], b[37], c[37]; for (int i = 0; i < 37; i++) a[i] = (uint8_t)(i * 7);
	  ns_aes_cfb(key, 256, iv, a, b, 37, 0); ns_aes_cfb(key, 256, iv, b, c, 37, 1); CHECK(!memcmp(a, c, 37) && memcmp(a, b, 37)); }
	/* 帳密檔解析與不安全標示 */
	{ char path[512]; snprintf(path, sizeof path, "%s/v3.cfg", getenv("TESTTMP") ? getenv("TESTTMP") : "."); FILE *f = fopen(path, "w");
	  if (f) { fputs("# c\nuser = labuser\nauth=sha256\nauthpass = authpass1234\npriv=aes\nprivpass=privpass1234\n", f); fclose(f);
	    NsSnmpCfg c = { 0 }; CHECK(snmp3_load_file(path, &c) == 0 && c.ver == 3 && !strcmp(c.user, "labuser") && c.auth == 4 && c.priv == 1 && !strcmp(c.privpass, "privpass1234") && !snmp3_insecure(&c));
	    f = fopen(path, "w"); fputs("user=u\nauth=md5\n", f); fclose(f);
	    memset(&c, 0, sizeof c); CHECK(snmp3_load_file(path, &c) == 0 && snmp3_insecure(&c));
	    f = fopen(path, "w"); fputs("user=u\npriv=des\n", f); fclose(f);
	    memset(&c, 0, sizeof c); CHECK(snmp3_load_file(path, &c) == -2);                  /* DES 不支援 */
	    unlink(path); }
	  CHECK(snmp3_auth_parse("sha512") == 6 && snmp3_auth_parse("bogus") == -1 && snmp3_priv_parse("aes256") == 3 && snmp3_priv_parse("des") == -1); }
	/* 設定不合法時不送包：缺密碼、只加密不驗證、密碼太短 */
	{ NsSnmpMsg r; uint32_t oid[SNMP_MAXOID] = { 1,3,6,1,2,1,1,5,0 }; int n = 9;
	  NsSnmpCfg c = { .ver = 3, .timeout_ms = 100, .port = 1 };
	  CHECK(snmp3_request("192.168.1.1", &c, 0, (const uint32_t (*)[SNMP_MAXOID])oid, &n, 1, 0, &r) == -2);
	  ns_cpy(c.user, sizeof c.user, "u"); c.priv = 1; ns_cpy(c.privpass, sizeof c.privpass, "longenoughpass");
	  CHECK(snmp3_request("192.168.1.1", &c, 0, (const uint32_t (*)[SNMP_MAXOID])oid, &n, 1, 0, &r) == -2);
	  c.priv = 0; c.auth = 4; ns_cpy(c.authpass, sizeof c.authpass, "short");
	  CHECK(snmp3_request("192.168.1.1", &c, 0, (const uint32_t (*)[SNMP_MAXOID])oid, &n, 1, 0, &r) == -2);
	  ns_cpy(c.authpass, sizeof c.authpass, "longenoughpass");
	  CHECK(snmp3_request("8.8.8.8", &c, 0, (const uint32_t (*)[SNMP_MAXOID])oid, &n, 1, 0, &r) == -1); }   /* 公網位址不送 */
}

/* ---- CVE 保守比對 ---- */
static NsDev *cvedev(NsDevs *s, const char *ip, const char *src, const char *key, const char *val, const char *os)
{
	NsDev *d = nd_get(s, ip, NULL, 1);
	nd_ev(d, src, key, "%s", val);
	if (os) ns_cpy(d->os, sizeof d->os, os);
	return d;
}
static int has_cve(const CveHit *h, int n, const char *id) { for (int i = 0; i < n; i++) if (!strcmp(h[i].cve, id)) return 1; return 0; }
static void t_cve(void)
{
	CHECK(cve_row_count() > 20);
	CHECK(cve_vcmp("9.8p1", "9.8") > 0 && cve_vcmp("9.8", "9.8p1") < 0 && cve_vcmp("9.7p1", "9.8p1") < 0 && cve_vcmp("9.10p1", "9.8p1") > 0);
	CHECK(cve_vcmp("1.0.1f", "1.0.1g") < 0 && cve_vcmp("1.0.1", "1.0.1a") < 0 && cve_vcmp("1.0.2zd", "1.0.2zc") > 0 && cve_vcmp("1.1.1n", "1.1.1m") > 0);
	CHECK(cve_vcmp("2.4.9", "2.4.10") < 0 && cve_vcmp("2016.74", "2016.74") == 0 && cve_vcmp("3.0.2", "3.0.10") < 0);
	NsDevs s; nd_init(&s);
	CveHit h[24];
	/* 已知版本：OpenSSH 8.9p1（沒有發行版標記）→ regreSSHion、Terrapin；不含 9.8 才修的舊分支 */
	NsDev *d = cvedev(&s, "10.0.0.1", "SSH", "banner", "SSH-2.0-OpenSSH_8.9p1", NULL);
	int n = cve_match_dev(d, h, 24);
	CHECK(has_cve(h, n, "CVE-2024-6387") && has_cve(h, n, "CVE-2023-48795") && !has_cve(h, n, "CVE-2018-15473") && !has_cve(h, n, "CVE-2023-38408") == 0);
	for (int i = 0; i < n; i++) if (!strcmp(h[i].cve, "CVE-2024-6387")) { CHECK(h[i].conf >= 30 && h[i].conf <= 60 && !h[i].backport && strstr(h[i].version, "8.9p1")); }
	/* 邊界：修正版本本身不受影響；起始版本受影響；起始前一版不受影響 */
	d = cvedev(&s, "10.0.0.2", "SSH", "banner", "SSH-2.0-OpenSSH_9.8p1", NULL);
	n = cve_match_dev(d, h, 24); CHECK(!has_cve(h, n, "CVE-2024-6387") && !has_cve(h, n, "CVE-2023-48795"));
	d = cvedev(&s, "10.0.0.3", "SSH", "banner", "SSH-2.0-OpenSSH_9.7p1", NULL);
	n = cve_match_dev(d, h, 24); CHECK(has_cve(h, n, "CVE-2024-6387"));
	d = cvedev(&s, "10.0.0.4", "SSH", "banner", "SSH-2.0-OpenSSH_8.4p1", NULL);
	n = cve_match_dev(d, h, 24); CHECK(!has_cve(h, n, "CVE-2024-6387") && has_cve(h, n, "CVE-2023-48795"));       /* 8.4 < 8.5p1：不在 8.5–9.7 範圍 */
	d = cvedev(&s, "10.0.0.5", "SSH", "banner", "SSH-2.0-OpenSSH_8.5p1", NULL);
	n = cve_match_dev(d, h, 24); CHECK(has_cve(h, n, "CVE-2024-6387"));
	/* 回移：發行版標記 → 仍列出但信心降低且標 backport，不當成確認 */
	d = cvedev(&s, "10.0.0.6", "SSH", "banner", "SSH-2.0-OpenSSH_8.9p1 Ubuntu-3ubuntu0.1", NULL);
	n = cve_match_dev(d, h, 24); CHECK(n > 0);
	for (int i = 0; i < n; i++) CHECK(h[i].backport && h[i].conf <= 25);
	d = cvedev(&s, "10.0.0.7", "HTTP", "server", "Apache/2.4.52 (Debian)", NULL);
	n = cve_match_dev(d, h, 24); CHECK(has_cve(h, n, "CVE-2024-38475") && h[0].backport && h[0].conf <= 25);
	d = cvedev(&s, "10.0.0.8", "HTTP", "server", "nginx/1.18.0", "Ubuntu 20.04");               /* banner 沒標記，但 OS 是發行版 → 也降信心 */
	n = cve_match_dev(d, h, 24); CHECK(has_cve(h, n, "CVE-2021-23017") && h[0].backport);
	/* 只有 2.4.49 受 CVE-2021-41773 影響 */
	d = cvedev(&s, "10.0.0.9", "HTTP", "server", "Apache/2.4.49", NULL);
	n = cve_match_dev(d, h, 24); CHECK(has_cve(h, n, "CVE-2021-41773") && has_cve(h, n, "CVE-2021-42013"));
	d = cvedev(&s, "10.0.0.10", "HTTP", "server", "Apache/2.4.50", NULL);
	n = cve_match_dev(d, h, 24); CHECK(!has_cve(h, n, "CVE-2021-41773") && has_cve(h, n, "CVE-2021-42013"));
	d = cvedev(&s, "10.0.0.11", "HTTP", "server", "Apache/2.4.51", NULL);
	n = cve_match_dev(d, h, 24); CHECK(!has_cve(h, n, "CVE-2021-41773") && !has_cve(h, n, "CVE-2021-42013"));
	/* 字母版本：OpenSSL 1.0.1f 受 Heartbleed 影響、1.0.1g 不受 */
	d = cvedev(&s, "10.0.0.12", "HTTP", "server", "Apache/2.4.7 OpenSSL/1.0.1f", NULL);
	n = cve_match_dev(d, h, 24); CHECK(has_cve(h, n, "CVE-2014-0160"));
	d = cvedev(&s, "10.0.0.13", "HTTP", "server", "Apache/2.4.7 OpenSSL/1.0.1g", NULL);
	n = cve_match_dev(d, h, 24); CHECK(!has_cve(h, n, "CVE-2014-0160"));
	/* 沒有版本、沒有資料、不認識的產品：不產生任何結果（優雅降級） */
	d = cvedev(&s, "10.0.0.14", "HTTP", "server", "Apache", NULL);
	CHECK(cve_match_dev(d, h, 24) == 0);
	d = cvedev(&s, "10.0.0.15", "HTTP", "server", "SomeVendorHTTPd/1.0", NULL);
	CHECK(cve_match_dev(d, h, 24) == 0);
	d = nd_get(&s, "10.0.0.16", NULL, 1);
	CHECK(cve_match_dev(d, h, 24) == 0);
	d = cvedev(&s, "10.0.0.17", "SSH", "banner", "SSH-2.0-OpenSSH_", NULL);
	CHECK(cve_match_dev(d, h, 24) == 0);
	/* 補充資料：使用者可載入自己的列；不存在的資料不影響內建 */
	int before = cve_row_count();
	CHECK(cve_load_text("CVE-2099-0001\tnginx:nginx\t1.18.0\t1.18.1\t5.0\tonly test\tx\tx\n") == 1 && cve_row_count() == before + 1);
	d = cvedev(&s, "10.0.0.18", "HTTP", "server", "nginx/1.18.0", NULL);
	n = cve_match_dev(d, h, 24); CHECK(has_cve(h, n, "CVE-2099-0001"));
	cve_reset();
	CHECK(cve_row_count() == before);
	CHECK(cve_load_text("not a row\n# comment\nCVE-bad\n") == 0);
	/* 整合：找到的項目是「可能受影響」、有信心、可忽略，並含誤判說明 */
	NsFindings F; memset(&F, 0, sizeof F);
	find_assess(&s, &F);
	int fc = 0;
	for (int i = 0; i < F.n; i++) if (!strncmp(F.f[i].id, "sec-cve:", 8)) {
		fc++;
		if (getenv("DBGCVE")) fprintf(stderr, "T=%s\nW=%s\n", F.f[i].title, F.f[i].why); CHECK(strstr(F.f[i].title, "未驗證") && strstr(F.f[i].why, "回移") && strstr(F.f[i].why, "信心") && F.f[i].conf > 0 && F.f[i].sev <= 4);
	}
	CHECK(fc >= 8);
	fnd_free(&F);
	nd_free(&s);
}

/* ---- AP 無線用戶端：放到所屬 AP 底下、同 AP 位置推論 60%、AP→用戶端為確認的實線邊 ---- */
static void t_ap_clients(void)
{
	NsDevs s; nd_init(&s);
	NsDev *gw = mk(&s, "10.7.0.1", "aa:07:00:00:00:01"); gw->flags |= NS_F_GW; gw->cat = NS_CAT_ROUTER;
	NsDev *ap = mk(&s, "10.7.0.2", "aa:07:00:00:00:02"); ap->cat = NS_CAT_AP; snprintf(ap->name, sizeof ap->name, "ap-lab-1");
	NsDev *c[4];
	for (int i = 0; i < 4; i++) { char ip[20], mac[20]; snprintf(ip, sizeof ip, "10.7.0.%d", 20 + i); snprintf(mac, sizeof mac, "aa:bb:cc:00:00:%02x", 0x11 + i); c[i] = mk(&s, ip, mac); c[i]->cat = NS_CAT_PHONE; }
	NsApc *ac = &s.env.apc[s.env.napc++];
	snprintf(ac->ap_ip, sizeof ac->ap_ip, "10.7.0.2"); snprintf(ac->ap_name, sizeof ac->ap_name, "ap-lab-1"); snprintf(ac->vendor, sizeof ac->vendor, "MikroTik");
	ac->cl = calloc(3, sizeof *ac->cl); ac->n = 3;       /* 只有前三台在清單裡 */
	for (int i = 0; i < 3; i++) { uint8_t m[6] = { 0xaa, 0xbb, 0xcc, 0, 0, (uint8_t)(0x11 + i) }; memcpy(ac->cl[i].mac, m, 6); snprintf(ac->cl[i].iface, sizeof ac->cl[i].iface, "wlan1"); ac->cl[i].signal = -50 - i; }
	snprintf(c[0]->l_loc, sizeof c[0]->l_loc, "3 樓會議室");                  /* 使用者只標了一台 */
	topo_infer(&s);
	CHECK(!strcmp(c[1]->uplink, "ap-lab-1 / wlan1") && !strncmp(c[1]->group, "ap:", 3) && !strcmp(c[1]->group, c[2]->group));
	CHECK(c[3]->uplink[0] == 0 && strncmp(c[3]->group, "ap:", 3));          /* 不在清單裡的不亂放 */
	CHECK(nd_ev_get(c[1], "SNMP", "ap-client") != NULL);
	CHECK(!strcmp(c[1]->loc_guess, "3 樓會議室") && c[1]->loc_conf == 60);       /* 同 AP 群組：60% */
	TGraph g; memset(&g, 0, sizeof g);
	tg_build(&g, &s, NULL, 0); tg_layout(&g, 0);
	int apn = -1, cn = -1;
	for (int i = 0; i < g.nn; i++) { if (g.n[i].dev >= 0 && s.d[g.n[i].dev] == ap) apn = i; if (g.n[i].dev >= 0 && s.d[g.n[i].dev] == c[1]) cn = i; }
	CHECK(apn >= 0 && cn >= 0 && g.n[cn].parent == apn);
	int solid = 0; for (int e = 0; e < g.ne; e++) if (g.e[e].a == apn && g.e[e].b == cn && g.e[e].confirmed) solid = 1;
	CHECK(solid);
	int hubs = 0; for (int i = 0; i < g.nn; i++) if (g.n[i].kind == TK_HUB) hubs++;
	CHECK(hubs == 0);                                                        /* 已確認的 AP 不再推斷虛擬集線器 */
	tg_free(&g);
	/* 快取載入（沒有清單）：由上游字串還原成 ap: 群組 */
	for (int i = 0; i < 3; i++) c[i]->group[0] = 0;
	s.env.napc = 0; free(ac->cl); ac->cl = NULL;
	topo_labels_infer(&s);
	CHECK(!strncmp(c[1]->group, "ap:", 3));
	/* 通用輔助：橋接表裡出現在無線埠的 MAC 也歸 AP 群組 */
	CHECK(ns_is_wifi_port("wlan0") && ns_is_wifi_port("ath1") && ns_is_wifi_port("ra0") && ns_is_wifi_port("Dot11Radio0") && ns_is_wifi_port("wifi0") && ns_is_wifi_port("wl0.1"));
	CHECK(!ns_is_wifi_port("ether1") && !ns_is_wifi_port("Gi1/0/3") && !ns_is_wifi_port("range") && !ns_is_wifi_port("") && !ns_is_wifi_port("lan4"));
	char v[24];
	NsDev x; memset(&x, 0, sizeof x); nd_ev(&x, "SNMP", "sysObjectID", "1.3.6.1.4.1.14988.1");
	CHECK(ns_snmp_ap_vendor_supported(&x, v, sizeof v) && !strcmp(v, "MikroTik"));
	NsDev y; memset(&y, 0, sizeof y); nd_ev(&y, "SNMP", "sysObjectID", "1.3.6.1.4.1.41112.1.6");   /* Ubiquiti：不支援 */
	CHECK(!ns_snmp_ap_vendor_supported(&y, v, sizeof v));
	NsDev z; memset(&z, 0, sizeof z); nd_ev(&z, "SNMP", "sysObjectID", "1.3.6.1.4.1.149880.1");    /* 前綴相近但不同企業號 */
	CHECK(!ns_snmp_ap_vendor_supported(&z, v, sizeof v));
	nd_free(&s);
}

/* ---- 拓樸圖：自訂位置的記憶（原子寫入、視圖分開、壞檔不當掉）與選取匯出 ---- */
static void t_topo_pos(const char *tmp)
{
	NsDevs s; nd_init(&s);
	NsDev *gw = mk(&s, "10.8.0.1", "aa:08:00:00:00:01"); gw->flags |= NS_F_GW; gw->cat = NS_CAT_ROUTER;
	for (int i = 0; i < 6; i++) { char ip[20], mac[20]; snprintf(ip, sizeof ip, "10.8.0.%d", 10 + i); snprintf(mac, sizeof mac, "aa:08:00:00:01:%02x", i); NsDev *d = mk(&s, ip, mac); d->cat = NS_CAT_PC_LINUX; }
	tg_pos_clear(0, NULL); tg_pos_clear(1, NULL);
	TGraph g; memset(&g, 0, sizeof g);
	tg_build(&g, &s, NULL, 0); tg_layout(&g, 0);
	CHECK(tg_pos_apply(&g, &s) == 0);                                          /* 還沒有記錄 */
	int mv[2] = { 3, 4 };
	double ox = g.n[3].x, oy = g.n[3].y;
	g.n[3].x = 1234.5; g.n[3].y = -321.0; g.n[4].x = 50; g.n[4].y = 60;
	CHECK(tg_pos_set(&g, &s, mv, 2) == 0);
	tg_free(&g); memset(&g, 0, sizeof g);
	tg_build(&g, &s, NULL, 0); tg_layout(&g, 0);                               /* 重建（像重新啟動）後套用 */
	CHECK(tg_pos_apply(&g, &s) == 2 && g.n[3].pinned && fabs(g.n[3].x - 1234.5) < 0.2 && fabs(g.n[3].y + 321.0) < 0.2 && fabs(g.n[4].x - 50) < 0.2);
	CHECK(g.maxx >= 1234.5 && g.miny <= -321.0);                              /* 外框跟著更新（適應視窗才不會裁掉） */
	CHECK(!g.n[2].pinned && fabs(g.n[2].x - ox) < 1e6);
	(void)oy;
	/* 另一個視圖（位置）的記錄互不影響 */
	TGraph g2; memset(&g2, 0, sizeof g2);
	tg_build(&g2, &s, NULL, 1); tg_layout(&g2, 0);
	CHECK(tg_pos_apply(&g2, &s) == 0);
	tg_free(&g2);
	/* 沒有暫存檔殘留（原子寫入：寫暫存再 rename） */
	char pth[600]; snprintf(pth, sizeof pth, "%s", ns_data_dir());
	int tmpfiles = 0; { char cmd[700]; snprintf(cmd, sizeof cmd, "ls %s 2>/dev/null | grep -c 'topo-pos.tmp'", pth); FILE *f = popen(cmd, "r"); if (f) { if (fscanf(f, "%d", &tmpfiles) != 1) tmpfiles = 0; pclose(f); } }
	CHECK(tmpfiles == 0);
	/* 壞檔：亂碼、超大座標、少欄位 → 忽略不當掉，其餘好的行仍可用 */
	{ char fp[700]; snprintf(fp, sizeof fp, "%s/topo-pos", pth); FILE *f = fopen(fp, "w");
	  if (f) { fprintf(f, "garbage line\n0\taa:08:00:00:01:05\t1e99\t5\n0\taa:08:00:00:01:01\t77.0\t88.0\n0\n\t\t\t\n"); fclose(f); }
	  tg_free(&g); memset(&g, 0, sizeof g); tg_build(&g, &s, NULL, 0); tg_layout(&g, 0);
	  int pn = -1; CHECK(tg_pos_apply(&g, &s) == 1); for (int q = 0; q < g.nn; q++) if (g.n[q].pinned) pn = q; CHECK(pn >= 0 && fabs(g.n[pn].x - 77.0) < 0.2 && fabs(g.n[pn].y - 88.0) < 0.2); }
	/* 清除：單一鍵與整個視圖 */
	CHECK(tg_pos_set(&g, &s, mv, 2) == 0);
	char k3[100]; CHECK(tg_node_key(&g, &s, 3, k3, sizeof k3) && !strcmp(k3, s.d[g.n[3].dev]->mac));
	CHECK(tg_pos_clear(0, k3) == 0);
	tg_free(&g); memset(&g, 0, sizeof g); tg_build(&g, &s, NULL, 0); tg_layout(&g, 0);
	CHECK(tg_pos_apply(&g, &s) >= 1);
	CHECK(tg_pos_clear(0, NULL) == 0);
	tg_free(&g); memset(&g, 0, sizeof g); tg_build(&g, &s, NULL, 0); tg_layout(&g, 0);
	CHECK(tg_pos_apply(&g, &s) == 0);
	/* 匯出選取：只含選取的節點（JSON），上游路徑仍保留在圖中 */
	unsigned char sel[64] = { 0 }; sel[3] = 1; sel[4] = 1;
	TView v; memset(&v, 0, sizeof v); v.only_cat = -1; v.focus_dev = -1; v.selmask = sel; v.sel_only = 1;
	char out[700]; snprintf(out, sizeof out, "%s/sel.json", tmp);
	CHECK(tg_export(&g, &s, &v, out, "json", "t") == 0);
	char *js = ns_read_file(out, NULL);
	int nodes = 0; for (const char *p = js; js && (p = strstr(p, "\"id\":")); p += 5) nodes++;
	CHECK(js && nodes == 2 && strstr(js, "\"nodes\""));
	free(js);
	v.sel_only = 0; v.selmask = NULL; tg_export(&g, &s, &v, out, "json", "t"); js = ns_read_file(out, NULL);
	nodes = 0; for (const char *p = js; js && (p = strstr(p, "\"id\":")); p += 5) nodes++;
	CHECK(nodes == g.nn);
	free(js);
	{ char png[700]; snprintf(png, sizeof png, "%s/sel.png", tmp); v.sel_only = 1; v.selmask = sel; CHECK(tg_export(&g, &s, &v, png, "png", "t") == 0); size_t l = 0; char *pt = ns_read_file(png, &l); CHECK(pt && l > 500); free(pt); }
	tg_free(&g);
	nd_free(&s);
}

/* ---- 比較模式：新增、消失、連線變更 ---- */
static void t_compare(void)
{
	NsDevs cur, prev; nd_init(&cur); nd_init(&prev);
	NsDev *a = mk(&cur, "10.9.0.2", "aa:09:00:00:00:02"), *b = mk(&cur, "10.9.0.3", "aa:09:00:00:00:03"), *c = mk(&cur, "10.9.0.4", "aa:09:00:00:00:04"), *n = mk(&cur, "10.9.0.9", "aa:09:00:00:00:09");
	NsDev *pa = mk(&prev, "10.9.0.2", "aa:09:00:00:00:02"), *pb = mk(&prev, "10.9.0.3", "aa:09:00:00:00:03"), *pc = mk(&prev, "10.9.0.4", "aa:09:00:00:00:04"); mk(&prev, "10.9.0.7", "aa:09:00:00:00:07");
	snprintf(a->uplink, sizeof a->uplink, "SW1 / Gi1/0/3"); snprintf(pa->uplink, sizeof pa->uplink, "SW1 / Gi1/0/9");   /* 換了埠 */
	snprintf(b->uplink, sizeof b->uplink, "SW1 / Gi1/0/4"); snprintf(pb->uplink, sizeof pb->uplink, "SW1 / Gi1/0/4");   /* 沒變 */
	c->uplink[0] = 0; snprintf(pc->uplink, sizeof pc->uplink, "SW1 / Gi1/0/5");                                        /* 這次沒有上游資訊（沒開 SNMP）：不算變更 */
	NsDiff df; store_diff(&cur, &prev, &df, 1);
	CHECK((a->flags & NS_F_LINKCHG) && !strcmp(a->uplink_prev, "SW1 / Gi1/0/9"));
	CHECK(!(b->flags & NS_F_LINKCHG) && !(c->flags & NS_F_LINKCHG));
	CHECK((n->flags & NS_F_NEW) && df.nnew == 1 && df.ngone == 1);
	NsDev *gone = nd_find_mac(&cur, "aa:09:00:00:00:07"); CHECK(gone && (gone->flags & NS_F_GONE));
	TGraph g; memset(&g, 0, sizeof g); tg_build(&g, &cur, NULL, 0); tg_layout(&g, 0);
	int ch = 0, nw = 0, gn = 0, chn = 0;
	for (int i = 0; i < g.ne; i++) if (g.e[i].changed) ch++;
	for (int i = 0; i < g.nn; i++) { if (g.n[i].has_new) nw++; if (g.n[i].state == TS_GONE) gn++; if (g.n[i].chg) chn++; }
	CHECK(nw == 1 && gn == 1 && chn >= 1);
	(void)ch;
	/* 比較模式匯出（圖例與樣式不當掉） */
	TView v; memset(&v, 0, sizeof v); v.only_cat = -1; v.focus_dev = -1; v.compare = 1; v.show_legend = 1;
	char p[400]; snprintf(p, sizeof p, "%s/cmp.svg", getenv("TESTTMP") ? getenv("TESTTMP") : ".");
	CHECK(tg_export(&g, &cur, &v, p, "svg", "t") == 0);
	tg_free(&g); nd_free(&cur); nd_free(&prev);
}

static void t_oui(void)
{
	ns_oui_set_path("/nonexistent/oui.csv");
	char v[64];
	CHECK(ns_oui_lookup("f4:bd:9e:00:00:01", v, sizeof v) && !strcmp(v, "Cisco"));
	CHECK(ns_oui_lookup("F4-BD-9E-AA-BB-CC", v, sizeof v) != NULL);
	CHECK(ns_oui_lookup("fa:ce:b0:00:00:01", v, sizeof v) == NULL);
	CHECK(ns_oui_lookup("garbage", v, sizeof v) == NULL);
	CHECK(ns_oui_builtin_count() > 5000);
	const char *sys = getenv("NS_OUI_FILE");        /* 發行版測試：系統的 OUI 檔（ieee-data 或 hwdata）也要能讀 */
	if (sys && *sys) { ns_oui_set_path(sys); CHECK(ns_oui_lookup("00:00:0c:11:22:33", v, sizeof v) && strcasestr(v, "cisco")); CHECK(ns_oui_lookup("3c:d9:2b:00:00:01", v, sizeof v) != NULL); ns_oui_release(); }
	CHECK(ns_mac_is_random("02:42:ac:11:00:02") && !ns_mac_is_random("f4:bd:9e:00:00:01"));
	ns_oui_release();
}
static void t_os_cat(void)
{
	NsDevs s; nd_init(&s);
	NsDev *w = mk(&s, "10.0.0.5", "70:bc:10:00:00:05"); w->ttl = 128; ports(w, 135, 445, 3389, 0); ns_infer_all(w);
	CHECK(!strncmp(w->os, "Windows", 7) && w->os_conf >= 80 && w->cat == NS_CAT_PC_WIN);
	NsDev *l = mk(&s, "10.0.0.6", "ac:ed:5c:00:00:06"); l->ttl = 64; ports(l, 22, 0); nd_ev(l, "SSH", "banner", "SSH-2.0-OpenSSH_9.6p1 Ubuntu-3ubuntu13.5"); ns_infer_all(l);
	CHECK(strstr(l->os, "Ubuntu") && l->os_conf >= 80);
	NsDev *u = mk(&s, "10.0.0.7", "ac:ed:5c:00:00:07"); ns_infer_all(u);
	CHECK(!strcmp(u->os, "無法判斷") && u->cat == NS_CAT_UNKNOWN);               /* 證據不足：不亂猜 */
	NsDev *p = mk(&s, "10.0.0.8", "9c:7b:ef:00:00:08"); p->ttl = 64; ports(p, 9100, 631, 80, 0); nd_ev(p, "IPP", "make-and-model", "HP LaserJet Pro M404dn"); ns_infer_all(p);
	CHECK(p->cat == NS_CAT_PRINTER && p->cat_conf >= 90 && !strcmp(p->model, "HP LaserJet Pro M404dn") && !strcmp(p->model_src, "IPP"));
	NsDev *sw = mk(&s, "10.0.0.9", "f4:bd:9e:00:00:09"); sw->ttl = 255; nd_ev(sw, "SNMP", "sysDescr", "Cisco IOS Software, C2960 switch"); nd_ev(sw, "SNMP", "entModel", "WS-C2960-24TT-L"); ns_infer_all(sw);
	CHECK(sw->cat == NS_CAT_SWITCH && !strcmp(sw->model, "WS-C2960-24TT-L") && strstr(sw->os, "Cisco"));
	NsDev *vm = mk(&s, "10.0.0.10", "00:1c:14:00:00:0a"); ns_infer_all(vm); CHECK(vm->cat == NS_CAT_VM);
	CHECK(ns_os_rule_count() > 60);
	CHECK(ns_ttl_initial(57) == 64 && ns_ttl_initial(120) == 128 && ns_ttl_initial(250) == 255);
	uint16_t pl[1100];
	fprintf(stderr, "common ports = %d\n", ns_port_common(pl, 1100)); CHECK(ns_port_common(pl, 1100) > 50 && ns_port_common(pl, 1100) < 140);
	CHECK(ns_port_list("22,80,1000-1003", pl, 100) == 6 && ns_port_list("0", pl, 10) < 0 && ns_port_list("99999", pl, 10) < 0);
	nd_free(&s);
}
static void t_range(void)
{
	NsCidr c;
	struct { const char *s; int want; } T[] = { { "192.168.1.0/24", NS_R_OK }, { "10.1.2.3", NS_R_OK }, { "8.8.8.0/24", NS_R_PUBLIC }, { "172.32.0.0/24", NS_R_PUBLIC }, { "172.15.255.0/24", NS_R_PUBLIC },
		{ "172.16.0.0/24", NS_R_OK }, { "10.0.0.0/23", NS_R_CONFIRM }, { "10.0.0.0/22", NS_R_CONFIRM }, { "10.0.0.0/21", NS_R_TOOBIG }, { "100.64.0.0/10", NS_R_TOOBIG },
		{ "169.254.1.0/24", NS_R_OK }, { "10.0.0.250-10.0.1.5", NS_R_CONFIRM }, { "0.0.0.0/0", NS_R_PUBLIC }, { "192.168.0.0/15", NS_R_PUBLIC }, { "11.0.0.0/24", NS_R_PUBLIC }, { "100.128.0.0/24", NS_R_PUBLIC },
		{ "10.0.0.1-40", NS_R_OK } };
	for (size_t i = 0; i < LEN_(T); i++) { int r = ns_range_parse(T[i].s, &c); CHECK(r == 0); if (!r) { int g = ns_range_check(&c); if (g != T[i].want) fprintf(stderr, "range %s got %d want %d\n", T[i].s, g, T[i].want); CHECK(g == T[i].want); } }
	CHECK(ns_range_parse("abc", &c) != 0 && ns_range_parse("10.0.0.0/33", &c) != 0 && ns_range_parse("", &c) != 0);
	CHECK(ns_ip_allowed_str("192.168.1.5") && !ns_ip_allowed_str("1.1.1.1") && ns_ip_allowed_str("fe80::1") && ns_ip_allowed_str("fd00::5") && !ns_ip_allowed_str("2001:db8::1") && !ns_ip_allowed_str("evil.example.com"));
	CHECK(ns_range_count(&(NsCidr){ 0xc0a80100, 24 }) == 254);
	/* 探測函式本身也要拒絕公網（防禦縱深） */
	NsDev d; memset(&d, 0, sizeof d); snprintf(d.ip, sizeof d.ip, "8.8.8.8");
	uint16_t pl[2] = { 80, 443 };
	CHECK(probe_tcp_ports(&d, pl, 2, &ns_speeds[0], &(NsLimiter){ 0 }, NULL) < 0);
	CHECK(probe_ping("8.8.8.8", 100, NULL) == 0);
}
static void *lim_thr(void *a) { NsLimiter *l = a; for (int i = 0; i < 20; i++) nl_take(l, 0); return NULL; }
static void t_limiter(void)
{
	NsLimiter l; nl_init(&l, 100);
	int got = 0; while (nl_try(&l)) got++;
	CHECK(got >= 9 && got <= 11);                   /* 突發上限 10 */
	long t0 = ns_ms(); pthread_t th[4];
	for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, lim_thr, &l);
	for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
	long dt = ns_ms() - t0;                          /* 80 個令牌，每秒 100 個 → 至少約 0.7 秒 */
	CHECK(dt >= 600 && dt < 2500);
	for (int i = 0; i < 3; i++) { NsSpeed s = ns_speeds[i]; CHECK(s.rate <= 400 && s.port_conc <= 8 && s.host_conc <= 24); }
	CHECK(ns_speeds[0].rate < ns_speeds[1].rate && ns_speeds[1].rate < ns_speeds[2].rate);
}
static void *label_thr(void *a)
{
	int i = (int)(long)a;
	char mac[24], loc[40];
	snprintf(mac, sizeof mac, "aa:bb:cc:00:00:%02x", i);
	snprintf(loc, sizeof loc, "room %d", i);
	for (int k = 0; k < 5; k++) store_label_set(mac, loc, "n", "o", "note");
	return NULL;
}
static void t_store(const char *tmp)
{
	char dir[300]; snprintf(dir, sizeof dir, "%s/store", tmp); store_set_dir(dir); ns_mkdir_p(dir);
	pthread_t th[24];
	for (long i = 0; i < 24; i++) pthread_create(&th[i], NULL, label_thr, (void *)i);
	for (int i = 0; i < 24; i++) pthread_join(th[i], NULL);
	int ok = 0; NsLabel l;
	for (int i = 0; i < 24; i++) { char mac[24]; snprintf(mac, sizeof mac, "aa:bb:cc:00:00:%02x", i); if (!store_label_get(mac, &l) && !strncmp(l.loc, "room ", 5)) ok++; }
	CHECK(ok == 24);                                 /* 並行寫入沒有互相覆蓋 */
	/* 損壞的檔案：壞行略過、下次寫入重建 */
	char p[400]; snprintf(p, sizeof p, "%s/labels", dir);
	FILE *f = fopen(p, "a"); fputs("###garbage line without tab\n\xff\xfe\n:::\t\t\n", f); fclose(f);
	CHECK(store_label_set("11:22:33:44:55:66", "lobby", "", "", "") == 0 && store_label_get("11:22:33:44:55:66", &l) == 0 && !strcmp(l.loc, "lobby"));
	char *t = ns_read_file(p, NULL); CHECK(t && !strstr(t, "garbage")); free(t);
	CHECK(store_label_set("11:22:33:44:55:66", "", "", "", "") == 0 && store_label_get("11:22:33:44:55:66", &l) != 0);   /* 清空＝刪除 */
	CHECK(store_label_set("zz", "x", "", "", "") != 0);
	store_known_set("aa:bb:cc:00:00:01", 1); CHECK(store_known_has("aa:bb:cc:00:00:01") && !store_known_has("aa:bb:cc:00:00:02")); store_known_set("aa:bb:cc:00:00:01", 0); CHECK(!store_known_has("aa:bb:cc:00:00:01"));
	/* 比對：新、消失、換 IP */
	NsDevs prev, cur; nd_init(&prev); nd_init(&cur);
	mk(&prev, "10.0.0.2", "aa:00:00:00:00:02"); mk(&prev, "10.0.0.3", "aa:00:00:00:00:03"); mk(&prev, "10.0.0.4", "aa:00:00:00:00:04");
	mk(&cur, "10.0.0.2", "aa:00:00:00:00:02"); mk(&cur, "10.0.0.33", "aa:00:00:00:00:03"); mk(&cur, "10.0.0.9", "aa:00:00:00:00:09");
	NsDiff df; store_diff(&cur, &prev, &df, 1);
	CHECK(df.nnew == 1 && df.ngone == 1 && df.nipchg == 1);
	CHECK((nd_find_mac(&cur, "aa:00:00:00:00:09")->flags & NS_F_NEW) && (nd_find_mac(&cur, "aa:00:00:00:00:04")->flags & NS_F_GONE) && (nd_find_mac(&cur, "aa:00:00:00:00:03")->flags & NS_F_IPCHG));
	NsDevs first; nd_init(&first); mk(&first, "10.0.0.2", "aa:00:00:00:00:02"); NsDevs empty; nd_init(&empty);
	store_diff(&first, &empty, &df, 1); CHECK(df.nnew == 0);   /* 第一次掃描：全部都是新的沒有意義，不標 */
	/* 設備快照往返：證據與埠要完整 */
	NsDev *d = nd_find_mac(&cur, "aa:00:00:00:00:02"); nd_port(d, 22, 0, "ssh", "SSH-2.0-x"); nd_ev(d, "SSH", "banner", "SSH-2.0-x");
	CHECK(store_save_last(&cur) == 0);
	NsDevs back; nd_init(&back); CHECK(store_load_last(&back) == 0);
	NsDev *b = nd_find_mac(&back, "aa:00:00:00:00:02"); CHECK(b && b->nport == 1 && !strcmp(nd_ev_get(b, "SSH", "banner"), "SSH-2.0-x"));
	nd_free(&prev); nd_free(&cur); nd_free(&first); nd_free(&empty); nd_free(&back);
	/* 忽略清單：到期 */
	store_ignore_set("finding:x", time(NULL) + 100, "why"); CHECK(store_ignore_has("finding:x", time(NULL), NULL, 0));
	CHECK(!store_ignore_has("finding:x", time(NULL) + 200, NULL, 0));
	store_ignore_set("finding:x", -1, ""); CHECK(!store_ignore_has("finding:x", time(NULL), NULL, 0));
}
static void t_location(void)
{
	NsDevs s; nd_init(&s);
	NsDev *a = mk(&s, "10.0.0.2", "aa:00:00:00:00:02"), *b = mk(&s, "10.0.0.3", "aa:00:00:00:00:03"), *c = mk(&s, "10.0.0.4", "aa:00:00:00:00:04"), *e = mk(&s, "10.0.0.5", "aa:00:00:00:00:05");
	snprintf(a->group, sizeof a->group, "port:SW1:Gi1/0/12"); snprintf(b->group, sizeof b->group, "port:SW1:Gi1/0/12"); snprintf(c->group, sizeof c->group, "port:SW1:Gi1/0/12"); snprintf(e->group, sizeof e->group, "port:SW1:Gi1/0/3");
	snprintf(a->l_loc, sizeof a->l_loc, "3 樓機房");
	topo_labels_infer(&s);
	CHECK(!strcmp(b->loc_guess, "3 樓機房") && b->loc_conf >= 55 && b->loc_conf <= 80 && strstr(b->loc_why, "推論"));
	CHECK(c->loc_guess[0] && !e->loc_guess[0] && !a->loc_guess[0]);   /* 不同埠不推論；已標註的不需要推論 */
	nd_free(&s);
}
static void t_policy(void)
{
	Policy p; char err[200];
	CHECK(policy_template("office", &p) == 0 && p.n >= 4);
	NsDevs s; nd_init(&s);
	NsDev *w = mk(&s, "10.0.0.5", "aa:00:00:00:00:05"); w->cat = NS_CAT_PC_WIN; ports(w, 23, 445, 3306, 0);
	NsDev *srv = mk(&s, "10.0.0.6", "aa:00:00:00:00:06"); srv->cat = NS_CAT_SERVER; ports(srv, 3306, 23, 0);
	time_t now = time(NULL);
	CHECK(policy_eval(&p, w, 23, 0, now).verdict == PV_DENY);
	CHECK(policy_eval(&p, w, 3306, 0, now).verdict == PV_DENY);                 /* 資料庫埠只允許伺服器 */
	CHECK(policy_eval(&p, srv, 3306, 0, now).verdict == PV_ALLOW);              /* 較具體（類別）的允許清單蓋掉全部的禁止 */
	CHECK(policy_eval(&p, srv, 23, 0, now).verdict == PV_DENY);                 /* 伺服器的允許清單沒有 23 → 不允許 */
	CHECK(policy_eval(&p, w, 445, 0, now).verdict == PV_UNSPEC);                /* 沒有規範 */
	PolVerdict v = policy_eval(&p, w, 23, 0, now); CHECK(v.rule >= 0 && strstr(v.why, "23") && v.how[0]);
	/* 同具體度：禁止贏過允許 */
	const char *txt = "name|t\nrule|scope=all|allow=80|sev=low|note=a\nrule|scope=all|deny=80|sev=high|note=b\n";
	CHECK(policy_parse(txt, &p, err, sizeof err) == 0 && policy_eval(&p, w, 80, 0, now).verdict == PV_DENY);
	/* 更具體的範圍（MAC）勝過較不具體 */
	txt = "name|t\nrule|scope=all|deny=23|sev=high|note=a\nrule|scope=mac:aa:00:00:00:00:05|allow=23|sev=low|note=b\n";
	CHECK(policy_parse(txt, &p, err, sizeof err) == 0 && policy_eval(&p, w, 23, 0, now).verdict == PV_ALLOW && policy_eval(&p, srv, 23, 0, now).verdict == PV_DENY);
	/* 例外與到期 */
	char ex[400]; struct tm tm; time_t fut = now + 86400 * 5, past = now - 86400 * 5;
	localtime_r(&fut, &tm); char fd[16]; strftime(fd, sizeof fd, "%Y-%m-%d", &tm); localtime_r(&past, &tm); char pd[16]; strftime(pd, sizeof pd, "%Y-%m-%d", &tm);
	snprintf(ex, sizeof ex, "name|t\nrule|scope=all|deny=23|sev=high|note=a|except=aa:00:00:00:00:05;legacy;%s\n", fd);
	CHECK(policy_parse(ex, &p, err, sizeof err) == 0 && policy_eval(&p, w, 23, 0, now).verdict == PV_UNSPEC && policy_eval(&p, srv, 23, 0, now).verdict == PV_DENY);
	snprintf(ex, sizeof ex, "name|t\nrule|scope=all|deny=23|sev=high|note=a|except=aa:00:00:00:00:05;legacy;%s\n", pd);
	CHECK(policy_parse(ex, &p, err, sizeof err) == 0 && policy_eval(&p, w, 23, 0, now).verdict == PV_DENY);   /* 例外過期：重新違規 */
	/* UDP 與服務名稱 */
	txt = "name|t\nrule|scope=all|deny=udp:161,telnet,smb|sev=mid|note=x\n";
	CHECK(policy_parse(txt, &p, err, sizeof err) == 0 && policy_port_match("udp:161", 161, 1) && !policy_port_match("udp:161", 161, 0) && policy_port_match("telnet", 23, 0) && policy_port_match("smb", 139, 0));
	/* 匯入驗證：拒絕壞的與過大的 */
	CHECK(policy_parse("rule|scope=bogus|deny=1\n", &p, err, sizeof err) != 0);
	CHECK(policy_parse("rule|scope=all|deny=99999\n", &p, err, sizeof err) != 0);
	CHECK(policy_parse("rule|scope=cidr:8.8.8.0/24|deny=22\n", &p, err, sizeof err) != 0);        /* 公網網段不收 */
	CHECK(policy_parse("rule|scope=all|deny=22|evil=1\n", &p, err, sizeof err) != 0);
	CHECK(policy_parse("hello world\n", &p, err, sizeof err) != 0);
	char *big = malloc(70000); memset(big, 'a', 69999); big[69999] = 0; CHECK(policy_parse(big, &p, err, sizeof err) != 0); free(big);
	char *many = calloc(1, 20000); for (int i = 0; i < 200; i++) strcat(many, "rule|scope=all|deny=22|sev=low|note=x\n"); CHECK(policy_parse(many, &p, err, sizeof err) != 0); free(many);
	/* 匯出再匯入一致 */
	policy_template("camera", &p); char *buf = malloc(70000); policy_format(&p, buf, 70000); Policy q; CHECK(policy_parse(buf, &q, err, sizeof err) == 0 && q.n == p.n); free(buf);
	/* 掃描清單合併：政策提到的埠 */
	uint16_t extra[256]; policy_template("office", &p); int ne = policy_ports(&p, extra, 256); int has512 = 0; for (int i = 0; i < ne; i++) if (extra[i] == 512) has512 = 1; CHECK(ne > 10 && has512);
	nd_free(&s);
}
static int evn;
static char evr[64][24];
static void on_ev(void *u, const PktEvt *e) { (void)u; if (evn < 64) snprintf(evr[evn++], 24, "%s", e->rule); }
static int saw(const char *r) { for (int i = 0; i < evn; i++) if (!strcmp(evr[i], r)) return 1; return 0; }
static size_t eth(uint8_t *f, const uint8_t *dst, const uint8_t *src, int et) { memcpy(f, dst, 6); memcpy(f + 6, src, 6); f[12] = (uint8_t)(et >> 8); f[13] = (uint8_t)et; return 14; }
static size_t arp(uint8_t *f, const uint8_t *smac, uint32_t sip, uint32_t tip, int op)
{
	static const uint8_t bc[6] = { 255, 255, 255, 255, 255, 255 };
	size_t o = eth(f, bc, smac, 0x0806);
	uint8_t a[28] = { 0, 1, 8, 0, 6, 4, 0, (uint8_t)op };
	memcpy(a + 8, smac, 6); for (int i = 0; i < 4; i++) { a[14 + i] = (uint8_t)(sip >> (24 - 8 * i)); a[24 + i] = (uint8_t)(tip >> (24 - 8 * i)); }
	memcpy(f + o, a, 28); return o + 28;
}
static size_t tcp(uint8_t *f, const uint8_t *smac, uint32_t sip, uint32_t dip, int sp, int dp, int flags)
{
	static const uint8_t dm[6] = { 2, 0, 0, 0, 0, 9 };
	size_t o = eth(f, dm, smac, 0x0800);
	uint8_t ip[40] = { 0x45, 0, 0, 40, 0, 0, 0, 0, 64, 6, 0, 0 };
	for (int i = 0; i < 4; i++) { ip[12 + i] = (uint8_t)(sip >> (24 - 8 * i)); ip[16 + i] = (uint8_t)(dip >> (24 - 8 * i)); }
	ip[20] = (uint8_t)(sp >> 8); ip[21] = (uint8_t)sp; ip[22] = (uint8_t)(dp >> 8); ip[23] = (uint8_t)dp; ip[32] = 0x50; ip[33] = (uint8_t)flags;
	memcpy(f + o, ip, 40); return o + 40;
}
static void feed(PktEng *e, uint8_t *f, size_t n, double t) { NsPkt p; if (pkt_decode(f, n, &p) == 0) pkt_eng_feed(e, &p, t); }
static void t_pkt(void)
{
	uint8_t f[200]; NsPkt p;
	static const uint8_t m1[6] = { 2, 0, 0, 0, 0, 1 }, m2[6] = { 2, 0, 0, 0, 0, 2 };
	size_t n = tcp(f, m1, 0x0a000005, 0x0a000009, 40000, 22, 2);
	CHECK(pkt_decode(f, n, &p) == 0 && p.ipver == 4 && p.proto == 6 && p.dport == 22 && p.tcpflags == 2 && !p.malformed);
	n = tcp(f, m1, 0x0a000005, 0x0a000009, 40000, 22, 3); pkt_decode(f, n, &p); CHECK(p.malformed && strstr(p.mal_why, "SYN"));
	n = tcp(f, m1, 0x0a000005, 0x0a000009, 40000, 22, 0); pkt_decode(f, n, &p); CHECK(p.malformed && strstr(p.mal_why, "NULL"));
	n = tcp(f, m1, 0x0a000005, 0x0a000009, 40000, 22, 0x29); pkt_decode(f, n, &p); CHECK(p.malformed && strstr(p.mal_why, "XMAS"));
	n = arp(f, m1, 0x0a000001, 0x0a000002, 1); pkt_decode(f, n, &p); CHECK(p.arp_op == 1 && p.arp_sip == 0x0a000001);
	CHECK(pkt_decode(f, 5, &p) != 0);                                                          /* 太短 */
	for (size_t i = 0; i < 80; i++) pkt_decode(f, i, &p);                                       /* 截斷不當機 */
	PktCfg c; pkt_cfg_default(&c); c.window = 10;
	/* 1. ARP 中毒：同一個 IP 換了 MAC */
	evn = 0; PktEng *e = pkt_eng_new(&c, on_ev, NULL);
	n = arp(f, m1, 0x0a000001, 0x0a000050, 2); feed(e, f, n, 100);
	n = arp(f, m2, 0x0a000001, 0x0a000050, 2); feed(e, f, n, 101);
	CHECK(saw("arp-spoof")); pkt_eng_free(e);
	/* 2. 水平掃描：1 秒內對 60 台送 SYN；正常瀏覽（3 台、多連線）不報 */
	evn = 0; e = pkt_eng_new(&c, on_ev, NULL);
	for (int i = 0; i < 60; i++) { n = tcp(f, m1, 0x0a000005, 0x0a000100 + (uint32_t)i, 40000 + i, 445, 2); feed(e, f, n, 200 + i * 0.05); }
	pkt_eng_tick(e, 211); CHECK(saw("scan-hosts")); pkt_eng_free(e);
	evn = 0; e = pkt_eng_new(&c, on_ev, NULL);
	for (int i = 0; i < 200; i++) { n = tcp(f, m1, 0x0a000005, 0x0a000100 + (uint32_t)(i % 3), 40000 + i, 443, 2); feed(e, f, n, 300 + i * 0.04); }
	for (int i = 0; i < 100; i++) { n = arp(f, m2, 0x0a000002, 0x0a000001, 1); feed(e, f, n, 300 + i * 0.05); }       /* 一般 ARP 詢問量 */
	pkt_eng_tick(e, 311); CHECK(evn == 0); pkt_eng_free(e);                                     /* 不誤報 */
	/* 3. 垂直掃描 */
	evn = 0; e = pkt_eng_new(&c, on_ev, NULL);
	for (int i = 0; i < 80; i++) { n = tcp(f, m1, 0x0a000005, 0x0a000009, 40000, 1000 + i, 2); feed(e, f, n, 400 + i * 0.05); }
	pkt_eng_tick(e, 411); CHECK(saw("scan-ports")); pkt_eng_free(e);
	/* 4. 本工具自己（加入忽略清單）的掃描不報 */
	evn = 0; e = pkt_eng_new(&c, on_ev, NULL); pkt_eng_ignore(e, 0x0a000005);
	for (int i = 0; i < 60; i++) { n = tcp(f, m1, 0x0a000005, 0x0a000100 + (uint32_t)i, 40000 + i, 445, 2); feed(e, f, n, 500 + i * 0.05); }
	pkt_eng_tick(e, 511); CHECK(!saw("scan-hosts")); pkt_eng_free(e);
	/* 5. 免費 ARP 洪水、廣播風暴 */
	evn = 0; e = pkt_eng_new(&c, on_ev, NULL);
	for (int i = 0; i < 40; i++) { n = arp(f, m1, 0x0a000007, 0x0a000007, 2); feed(e, f, n, 600 + i * 0.1); }
	pkt_eng_tick(e, 611); CHECK(saw("arp-gratuitous")); pkt_eng_free(e);
	evn = 0; e = pkt_eng_new(&c, on_ev, NULL);
	for (int i = 0; i < 12000; i++) { n = arp(f, m1, 0x0a000007 + (uint32_t)(i % 5), 0x0a000001, 1); feed(e, f, n, 700 + i * 0.0008); }
	pkt_eng_tick(e, 711); CHECK(saw("bcast-storm") && saw("arp-storm")); pkt_eng_free(e);
	/* 6. 畸形封包事件 */
	evn = 0; e = pkt_eng_new(&c, on_ev, NULL); n = tcp(f, m1, 0x0a000005, 0x0a000009, 1, 2, 3); feed(e, f, n, 800); CHECK(saw("malformed")); pkt_eng_free(e);
	/* 7. 明文協定：只報埠，不碰內容 */
	evn = 0; e = pkt_eng_new(&c, on_ev, NULL); n = tcp(f, m1, 0x0a000005, 0x0a000009, 5555, 23, 2); feed(e, f, n, 900); CHECK(saw("plaintext")); pkt_eng_free(e);
	/* 8. 流量暴增：前面 8 個視窗每個 1 個封包，之後一個視窗一大堆 */
	evn = 0; c.spike_min_bytes = 5000; e = pkt_eng_new(&c, on_ev, NULL);
	for (int w = 0; w < 8; w++) { n = tcp(f, m1, 0x0a000005, 0x0a000009, 5555, 443, 16); feed(e, f, n, 1000 + w * 10 + 1); pkt_eng_tick(e, 1000 + w * 10 + 10.5); }
	for (int i = 0; i < 400; i++) { n = tcp(f, m1, 0x0a000005, 0x0a000009, 5555, 443, 16); feed(e, f, n, 1081 + i * 0.02); }
	pkt_eng_tick(e, 1092); CHECK(saw("traffic-spike")); pkt_eng_free(e);
	/* 9. 信標：每 5 秒一次連到外部位址 */
	evn = 0; c.beacon_min = 8; e = pkt_eng_new(&c, on_ev, NULL);
	for (int i = 0; i < 10; i++) { n = tcp(f, m1, 0x0a000005, 0x08080808, 40000 + i, 443, 2); feed(e, f, n, 2000 + i * 5.0); }
	pkt_eng_tick(e, 2000); pkt_eng_tick(e, 2051); CHECK(saw("beacon")); pkt_eng_free(e);
	/* 10. 行為剛好跨在視窗邊界：兩組錯開半個視窗的統計，至少有一組抓得到完整的量 */
	evn = 0; e = pkt_eng_new(&c, on_ev, NULL);
	for (int i = 0; i < 60; i++) { n = tcp(f, m1, 0x0a000005, 0x0a000200 + (uint32_t)i, 40000 + i, 445, 2); feed(e, f, n, 3000 + 9.5 + i * 0.02); if (i == 0) pkt_eng_tick(e, 3000 + 9.5); pkt_eng_tick(e, 3000 + 9.5 + i * 0.02 + 0.001); }   /* 前 25 個在視窗結尾前、其餘在後 */
	pkt_eng_tick(e, 3012); pkt_eng_tick(e, 3020); pkt_eng_tick(e, 3031); CHECK(saw("scan-hosts")); pkt_eng_free(e);
	/* 11. BPDU：開始監聽的第一個視窗內的來源當作正常交換器（學習），之後才出現的新來源才報 */
	{ uint8_t bf[80]; evn = 0; e = pkt_eng_new(&c, on_ev, NULL); uint8_t bp[38]; memset(bp, 0, sizeof bp); bp[0] = 0x42; bp[1] = 0x42; bp[2] = 3;
	  size_t o = eth(bf, (const uint8_t *)"\x01\x80\xc2\x00\x00\x00", m1, (int)sizeof bp); memcpy(bf + o, bp, sizeof bp);
	  feed(e, bf, o + sizeof bp, 4000); feed(e, bf, o + sizeof bp, 4005); CHECK(!saw("stp-bpdu"));
	  o = eth(bf, (const uint8_t *)"\x01\x80\xc2\x00\x00\x00", m2, (int)sizeof bp); memcpy(bf + o, bp, sizeof bp);
	  feed(e, bf, o + sizeof bp, 4030); CHECK(saw("stp-bpdu")); pkt_eng_free(e); }
	CHECK(pkt_rule_title("arp-spoof")[0] && pkt_rule_advice("scan-hosts")[0]);
}
static void t_lldp(void)
{
	/* LLDP：chassis(MAC)、port id、TTL、port desc、sys name、sys desc、caps、mgmt IP、VLAN */
	static const uint8_t lldp[] = { 0x01, 0x80, 0xc2, 0x00, 0x00, 0x0e, 0xf4, 0xbd, 0x9e, 0x00, 0x00, 0x04, 0x88, 0xcc,
		0x02, 0x07, 0x04, 0xf4, 0xbd, 0x9e, 0x00, 0x00, 0x04, 0x04, 0x08, 0x05, 'G', 'i', '1', '/', '0', '/', '1', 0x06, 0x02, 0x00, 0x78,
		0x0a, 0x06, 'S', 'W', '-', 'F', '3', 'A', 0x0e, 0x04, 0x00, 0x14, 0x00, 0x14,
		0x10, 0x0c, 0x05, 0x01, 10, 0, 0, 4, 0x02, 0, 0, 0, 1, 0, 0xfe, 0x06, 0x00, 0x80, 0xc2, 0x01, 0x00, 0x1e, 0x00, 0x00 };
	NsLldp l;
	CHECK(lldp_decode(lldp, sizeof lldp, &l) == 0 && l.kind == 1 && !strcmp(l.sysname, "SW-F3A") && !strcmp(l.portid, "Gi1/0/1") && l.caps == 0x14 && !strcmp(l.chassis, "f4:bd:9e:00:00:04") && l.vlan == 30 && !strcmp(l.mgmt, "10.0.0.4"));
	for (size_t i = 0; i < sizeof lldp; i++) lldp_decode(lldp, i, &l);          /* 截斷不當機 */
	CHECK(lldp_decode(lldp, 10, &l) != 0);
	static const uint8_t cdp[] = { 0x01, 0x00, 0x0c, 0xcc, 0xcc, 0xcc, 0xf4, 0xbd, 0x9e, 0x00, 0x00, 0x04, 0x00, 0x40, 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x0c, 0x20, 0x00,
		0x02, 0xb4, 0x00, 0x00, 0x00, 0x01, 0x00, 0x0a, 'S', 'W', '-', 'F', '3', 'A', 0x00, 0x03, 0x00, 0x0b, 'G', 'i', '1', '/', '0', '/', '1',
		0x00, 0x04, 0x00, 0x08, 0x00, 0x00, 0x00, 0x28, 0x00, 0x06, 0x00, 0x0c, 'c', 'i', 's', 'c', 'o', ' ', 'W', 'S', 0x00, 0x0a, 0x00, 0x06, 0x00, 0x1e };
	CHECK(cdp_decode(cdp, sizeof cdp, &l) == 0 && l.kind == 2 && !strcmp(l.sysname, "SW-F3A") && !strcmp(l.portid, "Gi1/0/1") && l.vlan == 30 && (l.caps & 4));
	for (size_t i = 0; i < sizeof cdp; i++) cdp_decode(cdp, i, &l);
}
static void add_find(NsFindings *F, int i, int sev, int conf, int cat)
{
	char id[40]; snprintf(id, sizeof id, "f%d", i);
	fnd_add(F, id, id, FK_SECURITY, cat, sev, conf, id);
}
static void t_score(void)
{
	NsFindings F; memset(&F, 0, sizeof F); NsScore sc; NsEnv env; memset(&env, 0, sizeof env);
	assess_score(&F, &env, &sc); CHECK(sc.overall == 100 && sc.grade == 'A');                    /* 沒有資料 */
	add_find(&F, 1, 5, 90, AC_MGMT); assess_score(&F, &env, &sc); CHECK(sc.overall <= 59 && sc.grade == 'F');   /* 單一嚴重問題 */
	NsFindings G; memset(&G, 0, sizeof G);
	for (int i = 0; i < 60; i++) add_find(&G, i, 2, 80, i % AC_N);                                 /* 大量低風險 */
	assess_score(&G, &env, &sc); int low_score = sc.overall; CHECK(low_score >= 80);
	NsFindings H; memset(&H, 0, sizeof H); add_find(&H, 1, 4, 90, AC_MGMT); assess_score(&H, &env, &sc);
	CHECK(sc.overall <= 79 && sc.overall < low_score + 20 && sc.grade >= 'B');
	/* 忽略的項目不計分 */
	H.f[0].ignored = 1; assess_score(&H, &env, &sc); CHECK(sc.overall == 100);
	/* 沒有無線、沒有封包資料的類別不計入 */
	CHECK(!sc.has[AC_WIRELESS] && !sc.has[AC_PACKET]);
	env.nwifi = 1; env.pkt_watched = 1; assess_score(&H, &env, &sc); CHECK(sc.has[AC_WIRELESS] && sc.has[AC_PACKET]);
	NsFindings K; memset(&K, 0, sizeof K); for (int i = 0; i < 4; i++) add_find(&K, i, 3, 90, i); assess_score(&K, &env, &sc); CHECK(sc.overall <= 89);
	CHECK(strlen(assess_formula_text()) > 200);
	fnd_free(&F); fnd_free(&G); fnd_free(&H); fnd_free(&K);
}
static void t_topo(const char *tmp)
{
	NsDevs s; nd_init(&s);
	char ip[20], mac[24];
	NsDev *gw = mk(&s, "10.0.0.1", "aa:00:00:00:01:01"); gw->flags |= NS_F_GW; gw->cat = NS_CAT_ROUTER;
	NsDev *sw = mk(&s, "10.0.0.2", "aa:00:00:00:01:02"); sw->cat = NS_CAT_SWITCH; snprintf(sw->name, sizeof sw->name, "SW1"); sw->flags |= NS_F_SWITCHMGMT;
	for (int i = 0; i < 500; i++) {
		snprintf(ip, sizeof ip, "10.0.%d.%d", 1 + i / 250, 10 + i % 240); snprintf(mac, sizeof mac, "aa:00:00:01:%02x:%02x", i >> 8, i & 255);
		NsDev *d = mk(&s, ip, mac); d->cat = (i % 7) + 1; if (i % 3 == 0) snprintf(d->uplink, sizeof d->uplink, "SW1 / Gi1/0/%d", 1 + i % 24);
		if (i % 50 == 7) d->flags |= NS_F_CONFLICT;
	}
	TGraph g1, g2; memset(&g1, 0, sizeof g1); memset(&g2, 0, sizeof g2);
	long t0 = ns_ms(); tg_build(&g1, &s, NULL, 0); tg_layout(&g1, 0); long dt = ns_ms() - t0;
	CHECK(dt < 1000);                                                                              /* 500 台：佈局 < 1 秒 */
	tg_build(&g2, &s, NULL, 0); tg_layout(&g2, 0);
	int same = g1.nn == g2.nn; for (int i = 0; same && i < g1.nn; i++) if (g1.n[i].x != g2.n[i].x || g1.n[i].y != g2.n[i].y) same = 0;
	CHECK(same);                                                                                   /* 確定性：同樣資料同樣的圖 */
	CHECK(tg_overlap_ratio(&g1) == 0);                                                             /* 沒有重疊 */
	int hit_ok = 1; for (int i = 0; i < g1.nn; i++) { TNode *n = &g1.n[i]; if (tg_hit(&g1, n->x + n->w / 2, n->y + n->h / 2) != i) hit_ok = 0; }
	CHECK(hit_ok && tg_hit(&g1, -1000, -1000) == -1);                                              /* 命中測試 */
	int path[16]; int np = tg_path_to_gw(&g1, g1.nn - 1, path, 16); CHECK(np >= 2 && g1.n[path[np - 1]].kind == TK_INTERNET);
	/* 沒有 L2 資訊：全部掛閘道（虛線）；有 uplink 的掛交換器（實線） */
	int solid = 0, dashed = 0; for (int i = 0; i < g1.ne; i++) { if (g1.e[i].confirmed) solid++; else dashed++; } CHECK(solid > 100 && dashed > 100);
	/* 匯出格式 */
	char p[400]; TView v; memset(&v, 0, sizeof v); v.only_cat = -1; v.focus_dev = -1; v.show_legend = 1;
	const char *fm[] = { "svg", "pdf", "png", "json" };
	for (int i = 0; i < 4; i++) {
		snprintf(p, sizeof p, "%s/topo.%s", tmp, fm[i]);
		CHECK(tg_export(&g1, &s, &v, p, fm[i], "t") == 0);
		size_t tl = 0; char *t = ns_read_file(p, &tl);
		CHECK(t && tl > 100);
		if (t && i == 0) CHECK(strstr(t, "<svg") && strstr(t, "</svg>"));
		if (t && i == 1) CHECK(!strncmp(t, "%PDF-", 5));
		if (t && i == 3) CHECK(t[0] == '{' && strstr(t, "\"nodes\""));
		free(t);
	}
	v.anonymize = 1; snprintf(p, sizeof p, "%s/topo-anon.json", tmp); tg_export(&g1, &s, &v, p, "json", "t");
	char *t = ns_read_file(p, NULL); CHECK(t && !strstr(t, "aa:00:00:01")); free(t);
	tg_free(&g1); tg_free(&g2);
	/* 位置視圖 */
	snprintf(s.d[5]->l_loc, sizeof s.d[5]->l_loc, "3 樓機房"); tg_build(&g1, &s, NULL, 1); tg_layout(&g1, 0); CHECK(g1.nn > 100 && tg_overlap_ratio(&g1) == 0); tg_free(&g1);
	nd_free(&s);
}
static void t_net(void)
{
	/* 不用網路的協定解析：IPP 回應、HTTP 憑證 DER */
	uint8_t ipp[256]; size_t o = 0;
	ipp[o++] = 2; ipp[o++] = 0; ipp[o++] = 0; ipp[o++] = 0; ipp[o++] = 0; ipp[o++] = 0; ipp[o++] = 0; ipp[o++] = 1; ipp[o++] = 4;
	const char *nm = "printer-make-and-model", *vl = "Brother HL-L2350DW series";
	ipp[o++] = 0x41; ipp[o++] = 0; ipp[o++] = (uint8_t)strlen(nm); memcpy(ipp + o, nm, strlen(nm)); o += strlen(nm);
	ipp[o++] = 0; ipp[o++] = (uint8_t)strlen(vl); memcpy(ipp + o, vl, strlen(vl)); o += strlen(vl); ipp[o++] = 3;
	NsDev d; memset(&d, 0, sizeof d);
	extern int ipp_parse(const uint8_t *, size_t, NsDev *);
	CHECK(ipp_parse(ipp, o, &d) == 0 && !strcmp(nd_ev_get(&d, "IPP", "make-and-model"), "Brother HL-L2350DW series"));
	CHECK(ipp_parse(ipp, 5, &d) != 0);
	extern int tls_parse_cert(const uint8_t *, size_t, char *, size_t, char *, size_t, char *, size_t, char *, size_t);
	char s[200], is[200], na[40], ex[60];
	CHECK(tls_parse_cert((const uint8_t *)"\x30\x03\x02\x01\x00", 5, s, sizeof s, is, sizeof is, na, sizeof na, ex, sizeof ex) != 0);
	ns_utf8_fix((char *)memcpy(s, "ab\xe6\xa8", 5));  CHECK(!strcmp(s, "ab??"));
	char u[32]; ns_cpy(u, 5, "abc樓"); CHECK(!strcmp(u, "abc"));          /* 截斷不切在 UTF-8 中間 */
	NsDev e; memset(&e, 0, sizeof e);
	for (int i = 0; i < 100; i++) nd_ev(&e, "X", "k", "v%d", i); CHECK(e.nev == NS_MAXEV);
}
static void t_dedupe(void)
{
	NsDevs s; nd_init(&s);
	NsDev *o = mk(&s, "10.0.0.12", "98:e7:43:00:00:0c"); snprintf(o->name, sizeof o->name, "olddev.lab"); o->ttl = 64; ports(o, 22, 80, 0);
	nd_ev(o, "SSH", "banner", "SSH-2.0-OpenSSH_5.3"); nd_ev(o, "HTTP", "server", "Apache/2.2.15 (CentOS)"); ns_infer_all(o);
	NsDev *o2 = mk(&s, "10.0.0.13", "98:e7:43:00:00:0d"); nd_ev(o2, "HTTP", "server", "Apache/2.2.15"); ns_infer_all(o2);
	NsFindings F; find_all(&s, NULL, NULL, &F);
	int eol_o = 0, eol_o2 = 0, dup_titles = 0;
	for (int i = 0; i < F.n; i++) {
		if (!strncmp(F.f[i].id, "sec-eol:", 8)) { if (strstr(F.f[i].id, "0c")) eol_o++; else eol_o2++; }
		for (int j = i + 1; j < F.n; j++) if (!strcmp(F.f[i].title, F.f[j].title)) dup_titles++;
	}
	CHECK(eol_o == 1 && eol_o2 == 1 && dup_titles == 0);          /* 同一設備多個舊軟體：合併成一項 */
	for (int i = 0; i < F.n; i++) if (strstr(F.f[i].id, "0c") && !strncmp(F.f[i].id, "sec-eol:", 8)) CHECK(strstr(F.f[i].title, "OpenSSH 5.x") && strstr(F.f[i].title, "Apache 2.2") && !strchr(F.f[i].title, '.') == 0);
	/* 徽章數字＝清單項數：忽略的、資訊級、建議不算 */
	int manual = 0; for (int i = 0; i < F.n; i++) if (!F.f[i].ignored && F.f[i].sev >= 2 && F.f[i].kind != FK_HINT) manual++;
	CHECK(fnd_pending_count(&F) == manual && manual >= 2);
	F.f[0].ignored = 1; CHECK(fnd_pending_count(&F) == manual - (F.f[0].sev >= 2 && F.f[0].kind != FK_HINT ? 1 : 0));
	fnd_free(&F); nd_free(&s);
}
/* ---- upload-volume：往私有網段外大量送出才報；內網傳輸、下載不報 ---- */
static void t_upload(void)
{
	uint8_t f[200]; NsPkt p;
	static const uint8_t m1[6] = { 2, 0, 0, 0, 0, 1 };
	PktCfg c; pkt_cfg_default(&c); c.window = 10; c.upload_mb = 1;
	/* 私有 → 公網（8.8.8.8）：1500 位元組 × 800 ≈ 1.1 MB */
	evn = 0; PktEng *e = pkt_eng_new(&c, on_ev, NULL);
	size_t n = tcp(f, m1, 0x0a000005, 0x08080808, 40000, 443, 0x10);
	for (int i = 0; i < 800; i++) { if (pkt_decode(f, n, &p)) break; p.len = 1500; pkt_eng_feed(e, &p, 1000 + i * 0.005); }
	pkt_eng_tick(e, 1011); CHECK(saw("upload-volume")); pkt_eng_free(e);
	/* 同樣的量但目的地是私有位址（內網備份）：不報 */
	evn = 0; e = pkt_eng_new(&c, on_ev, NULL);
	n = tcp(f, m1, 0x0a000005, 0x0a000063, 40000, 445, 0x10);
	for (int i = 0; i < 800; i++) { pkt_decode(f, n, &p); p.len = 1500; pkt_eng_feed(e, &p, 2000 + i * 0.005); }
	pkt_eng_tick(e, 2011); CHECK(!saw("upload-volume")); pkt_eng_free(e);
	/* 公網 → 私有（下載）：不報 */
	evn = 0; e = pkt_eng_new(&c, on_ev, NULL);
	n = tcp(f, m1, 0x08080808, 0x0a000005, 443, 40000, 0x10);
	for (int i = 0; i < 800; i++) { pkt_decode(f, n, &p); p.len = 1500; pkt_eng_feed(e, &p, 3000 + i * 0.005); }
	pkt_eng_tick(e, 3011); CHECK(!saw("upload-volume")); pkt_eng_free(e);
	/* 低於門檻：不報 */
	evn = 0; e = pkt_eng_new(&c, on_ev, NULL);
	n = tcp(f, m1, 0x0a000005, 0x08080808, 40000, 443, 0x10);
	for (int i = 0; i < 200; i++) { pkt_decode(f, n, &p); p.len = 1500; pkt_eng_feed(e, &p, 4000 + i * 0.005); }
	pkt_eng_tick(e, 4011); CHECK(!saw("upload-volume")); pkt_eng_free(e);
}

/* ---- Wi-Fi：nmcli -t 輸出解析（合成樣本）與安全性評估 ---- */
static void t_wifi(void)
{
	char txt[] =
		"yes:AA\\:BB\\:CC\\:00\\:00\\:01:Office-5G:82:5180 MHz:WPA3\n"
		"no:AA\\:BB\\:CC\\:00\\:00\\:02:Home-Mixed:70:2437 MHz:WPA2 WPA3\n"
		"no:AA\\:BB\\:CC\\:00\\:00\\:03:Corp-Enterprise:64:5745 MHz:WPA2 802.1X\n"
		"no:AA\\:BB\\:CC\\:00\\:00\\:04:OldRouter:55:2412 MHz:WEP\n"
		"no:AA\\:BB\\:CC\\:00\\:00\\:05:Guest:58:2462 MHz:\n"
		"no:AA\\:BB\\:CC\\:00\\:00\\:06:Cafe\\:Net:41:2412 MHz:WPA1 WPA2\n"
		"no:AA\\:BB\\:CC\\:00\\:00\\:07::33:2412 MHz:WPA1\n"
		"garbage line without separators\n"
		"yes:AA\\:BB\\:CC\n";
	NsWifiAp ap[16];
	int n = wifi_parse(txt, ap, 16);
	CHECK(n == 7);
	CHECK(ap[0].active && !strcmp(ap[0].bssid, "aa:bb:cc:00:00:01") && !strcmp(ap[0].ssid, "Office-5G") && ap[0].signal == 82 && ap[0].freq == 5180 && !strcmp(ap[0].sec, "WPA3"));
	CHECK(!ap[1].active && !strcmp(ap[1].sec, "WPA2 WPA3") && ap[1].freq == 2437);
	CHECK(!strcmp(ap[2].sec, "WPA2 802.1X") && ap[2].freq == 5745);
	CHECK(!strcmp(ap[3].sec, "WEP"));
	CHECK(ap[4].sec[0] == 0 && !strcmp(ap[4].ssid, "Guest"));                                    /* 沒加密（nmcli 以空白或 -- 表示） */
	CHECK(!strcmp(ap[5].ssid, "Cafe:Net") && ap[5].signal == 41);                             /* SSID 內含冒號 */
	CHECK(ap[6].ssid[0] == 0 && ap[6].signal == 33);                                             /* 隱藏 SSID */
	CHECK(wifi_parse(NULL, ap, 16) == 0);
	char tiny[] = "yes:AA\\:BB\\:CC\\:00\\:00\\:01:X:1:2412 MHz:WPA3\nno:AA\\:BB\\:CC\\:00\\:00\\:02:Y:1:2412 MHz:WPA3\n";
	CHECK(wifi_parse(tiny, ap, 1) == 1);                                                         /* 上限 */
	CHECK(wifi_est_distance(82, 5180) > 1 && wifi_est_distance(30, 2412) > wifi_est_distance(80, 2412) && wifi_est_distance(0, 2412) < 0);
	/* 評估：開放、WEP、WPA1 各自出項目；WPA3、WPA2／WPA3、企業版不出 */
	NsDevs s; nd_init(&s);
	for (int i = 0; i < 7; i++) { NsWifiApX *w = &s.env.wifi[i]; snprintf(w->bssid, sizeof w->bssid, "%s", ap[i].bssid); snprintf(w->ssid, sizeof w->ssid, "%s", ap[i].ssid); w->signal = ap[i].signal; w->freq = ap[i].freq; snprintf(w->sec, sizeof w->sec, "%s", ap[i].sec); }
	s.env.nwifi = 7; s.env.wifi_checked = 1;
	NsFindings F; memset(&F, 0, sizeof F);
	find_assess(&s, &F);
	int open = 0, wep = 0, wpa1 = 0, other = 0;
	for (int i = 0; i < F.n; i++) { const char *id = F.f[i].id; if (!strncmp(id, "wifi-open:Guest", 15)) open++; else if (!strcmp(id, "wifi-wep:aa:bb:cc:00:00:04")) wep++; else if (!strcmp(id, "wifi-wpa1:aa:bb:cc:00:00:07")) wpa1++; else if (!strncmp(id, "wifi", 4)) other++; }
	CHECK(open == 1 && wep == 1 && wpa1 == 1 && other == 0);      /* WPA3、WPA2/WPA3、WPA2 企業版、WPA1+WPA2 混合：不出項目 */
	fnd_free(&F); nd_free(&s);
}

/* ---- 與封包分析器的關聯：驗證、過濾器產生、argv 傳遞與注入防護 ---- */
static char *slurp_wait(const char *p, const char *needle)
{
	for (int i = 0; i < 40; i++) { char *t = ns_read_file(p, NULL); if (t && strstr(t, needle)) return t; free(t); usleep(50000); }
	return ns_read_file(p, NULL);
}
static void t_link(const char *tmp)
{
	setenv("NS_TEST_FIREWALLD", "1", 1); CHECK(ns_firewalld_active() == 1); setenv("NS_TEST_FIREWALLD", "0", 1); CHECK(ns_firewalld_active() == 0); unsetenv("NS_TEST_FIREWALLD");
	{ int fw = ns_firewalld_active(); CHECK(fw == 0 || fw == 1); }                            /* 真的偵測不當掉（只讀）*/
	CHECK(ns_valid_ip("192.168.1.20") && ns_valid_ip("fe80::1") && !ns_valid_ip("192.168.1.20;ls") && !ns_valid_ip("1.2.3") && !ns_valid_ip("") && !ns_valid_ip("$(id)") && !ns_valid_ip("999.1.1.1"));
	CHECK(ns_valid_mac("aa:bb:cc:dd:ee:ff") && ns_valid_mac("AA:BB:CC:DD:EE:0F") && !ns_valid_mac("aa:bb:cc:dd:ee") && !ns_valid_mac("aa-bb-cc-dd-ee-ff") && !ns_valid_mac("zz:bb:cc:dd:ee:ff") && !ns_valid_mac("aa:bb:cc:dd:ee:ff;x"));
	CHECK(ns_valid_iface("eth0") && ns_valid_iface("enp3s0") && ns_valid_iface("wlan0.10") && !ns_valid_iface("eth0;reboot") && !ns_valid_iface("a b") && !ns_valid_iface("") && !ns_valid_iface("0123456789abcdefg"));
	char note[200];
	ns_clean_note("路由器\n--iface\teth9\r\x01\x1b[31m'; touch pwn; $(id) `id`", note, sizeof note);
	CHECK(!strpbrk(note, "\n\r\t\x01\x1b") && strlen(note) < 125);
	char longn[600]; memset(longn, 'x', 599); longn[599] = 0; ns_clean_note(longn, note, sizeof note); CHECK(strlen(note) <= 120);
	char cj[800] = ""; for (int i = 0; i < 100; i++) strcat(cj, "設備"); ns_clean_note(cj, note, sizeof note); CHECK(strlen(note) <= 120 && (strcpy(cj, note), ns_utf8_fix(cj), !strcmp(cj, note)));
	/* 過濾器產生 */
	char cap[96], disp[96];
	CHECK(ns_bpf_for_rule("arp-spoof", "10.0.0.1", "", cap, sizeof cap, disp, sizeof disp) && !strcmp(cap, "arp"));
	CHECK(ns_bpf_for_rule("dhcp-starve", "", "", cap, sizeof cap, disp, sizeof disp) && !strcmp(cap, "udp port 67 or udp port 68"));
	CHECK(ns_bpf_for_rule("scan-hosts", "10.0.0.5", "", cap, sizeof cap, disp, sizeof disp) && !strcmp(cap, "host 10.0.0.5") && !strcmp(disp, "ip.addr == 10.0.0.5"));
	CHECK(!ns_bpf_for_rule("scan-hosts", "10.0.0.5;rm -rf /", "", cap, sizeof cap, disp, sizeof disp) && !cap[0]);       /* 來源不是合法 IP：不產生 */
	CHECK(ns_bpf_for_rule("rogue-ra", "", "", cap, sizeof cap, disp, sizeof disp) && !strcmp(cap, "icmp6"));
	CHECK(ns_bpf_for_rule("syn-flood", "多個來源", "10.0.0.9", cap, sizeof cap, disp, sizeof disp) && !strcmp(cap, "host 10.0.0.9"));
	CHECK(!ns_bpf_for_rule("unknown-rule", "10.0.0.5", "", cap, sizeof cap, disp, sizeof disp));
	CHECK(ns_bpf_for_ip_conflict("10.0.0.7", cap, sizeof cap, disp, sizeof disp) && !strcmp(cap, "arp or host 10.0.0.7") && !ns_bpf_for_ip_conflict("x;y", cap, sizeof cap, disp, sizeof disp));
	/* PATH 沒有 pomelo-packets：入口隱藏、不啟動 */
	char oldpath[2000]; snprintf(oldpath, sizeof oldpath, "%s", getenv("PATH") ? getenv("PATH") : "/usr/bin:/bin");
	setenv("PATH", "/nonexistent-ns-test", 1);
	CHECK(!ns_packets_available() && ns_packets_prepare("eth0", "arp", NULL, 0, 0, "x") != 0);
	setenv("PATH", oldpath, 1);
	/* 假的 pomelo-packets 放進 PATH */
	char cwd[600]; { ssize_t rl = readlink("/proc/self/exe", cwd, sizeof cwd - 1); if (rl < 0) rl = 0; cwd[rl] = 0; char *sl = strrchr(cwd, '/'); if (sl) *sl = 0; sl = strrchr(cwd, '/'); if (sl) *sl = 0; }   /* 專案根目錄（執行檔在 test/ 下） */
	char pp[900]; snprintf(pp, sizeof pp, "%s/test/lab:%s", cwd, oldpath);
	char bindir[700]; snprintf(bindir, sizeof bindir, "%s/fakebin", tmp); mkdir(bindir, 0755);
	{ char cmd[1600]; snprintf(cmd, sizeof cmd, "cp %s/test/lab/fake-pomelo-packets %s/pomelo-packets && chmod +x %s/pomelo-packets", cwd, bindir, bindir); if (system(cmd)) {} }
	snprintf(pp, sizeof pp, "%s:%s", bindir, oldpath);
	setenv("PATH", pp, 1);
	char logp[800]; snprintf(logp, sizeof logp, "%s/pp.log", tmp); unlink(logp); setenv("FAKE_PP_LOG", logp, 1);
	CHECK(ns_packets_available());
	CHECK(ns_packets_prepare("eth0", "host 10.0.0.5", NULL, 0, 0, "由網路探索帶入：印表機") == 0);
	char *lg = slurp_wait(logp, "END");
	CHECK(lg && strstr(lg, "ARGS 7") && strstr(lg, "[--prepare]") && strstr(lg, "[--iface]\n[eth0]") && strstr(lg, "[--capture-filter]\n[host 10.0.0.5]") && strstr(lg, "[--note]\n[由網路探索帶入：印表機]"));
	CHECK(lg && !strstr(lg, "--start") && !strstr(lg, "--capture\n") && !strstr(lg, "--auto"));                   /* 絕不帶「自動開始」類參數 */
	free(lg);
	/* 範圍與顯示過濾 */
	unlink(logp);
	CHECK(ns_packets_prepare("eth0", "arp", "arp", 1700000000, 1700000120, "x") == 0);
	lg = slurp_wait(logp, "END");
	CHECK(lg && strstr(lg, "[--since]\n[2023-11-14T22:13:20Z]") && strstr(lg, "[--until]\n[2023-11-14T22:15:20Z]") && strstr(lg, "[--display-filter]\n[arp]"));
	free(lg);
	/* 注入：note 含換行／引號／分號／反引號／$()：argv 裡仍是「單一個參數」，且 shell 不會執行 */
	unlink(logp);
	char pwn[800]; snprintf(pwn, sizeof pwn, "%s/pwned", tmp); unlink(pwn);
	char evil[900]; snprintf(evil, sizeof evil, "名稱\n--capture-filter 'not host 1'; touch %s; $(touch %s) `touch %s`\x01", pwn, pwn, pwn);
	CHECK(ns_packets_prepare("eth0", "host 10.0.0.5", NULL, 0, 0, evil) == 0);
	lg = slurp_wait(logp, "END");
	int nlines = 0; for (const char *q = lg; lg && *q; q++) if (*q == '\n') nlines++;
	CHECK(lg && strstr(lg, "ARGS 7") && access(pwn, F_OK) != 0);
	CHECK(lg && !strstr(lg, "[--capture-filter]\n[not host 1"));
	(void)nlines;
	free(lg);
	/* 不合法的 iface／過濾器：不啟動 */
	unlink(logp);
	CHECK(ns_packets_prepare("eth0;reboot", "arp", NULL, 0, 0, "x") != 0 && ns_packets_prepare("eth0", "host 1.1.1.1; reboot", NULL, 0, 0, "x") != 0 && ns_packets_prepare("eth0", "arp", "ip.addr == `id`", 0, 0, "x") != 0);
	usleep(200000);
	CHECK(access(logp, F_OK) != 0);
	setenv("PATH", oldpath, 1);
}
int main(int argc, char **argv)
{
	(void)argc; (void)argv;
	char tmp[300];
	snprintf(tmp, sizeof tmp, "%s/nstest.%d", getenv("TESTTMP") ? getenv("TESTTMP") : "/tmp", (int)getpid());
	ns_mkdir_p(tmp);
	setenv("HOME", tmp, 1); setenv("XDG_DATA_HOME", tmp, 1); setenv("XDG_CONFIG_HOME", tmp, 1);
	t_ber_snmp(); t_crypto(); t_cve(); t_ap_clients(); t_topo_pos(tmp); t_compare(); t_upload(); t_wifi(); t_link(tmp); t_oui(); t_os_cat(); t_range(); t_limiter(); t_store(tmp); t_location(); t_policy(); t_pkt(); t_lldp(); t_score(); t_topo(tmp); t_net(); t_dedupe();
	printf("通過 %d 項，失敗 %d 項\n", npass, nfail);
	return nfail ? 1 : 0;
}
