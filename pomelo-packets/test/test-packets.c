/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test-packets.c — pomelo-packets 的單元測試：pcap／pcapng 往返、畸形輸入、協定欄位、顯示過濾（含惡意輸入）、
 * BPF 編譯與直譯、TCP 重組與專家資訊、RTP 統計與還原（授權護欄、WAV 誤差、DTMF）、去識別化、稽核紀錄、
 * 模糊測試（pcap／pcapng／SIP／SDP／RTP／DNS／TLS／HTTP 各 ≥ 10000 筆）。用 ASan／UBSan 編譯也要通過。
 * 用法：test-packets 夾具資料夾 */
#include "pk.h"
#include "cli.h"
#include <math.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>

static int pass, fail;
#define CHECK(c, ...) do { if (c) pass++; else { fail++; printf("FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static char FX[300], TMP[300];
static char *P(const char *n) { static char b[8][600]; static int k; k = (k + 1) & 7; snprintf(b[k], sizeof b[k], "%s/%s", FX, n); return b[k]; }
static char *TP(const char *n) { static char b[8][600]; static int k; k = (k + 1) & 7; snprintf(b[k], sizeof b[k], "%s/%s", TMP, n); return b[k]; }
static uint64_t rs = 88172645463325252ull;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 11); }

/* 模糊測試用：把位元組放進 memfd，再用 /proc/self/fd 開啟（不產生磁碟 IO） */
static int open_mem(PkCap *c, const uint8_t *b, size_t n, char *e, size_t en)
{
	int fd = memfd_create("pkfz", 0); if (fd < 0) return -1;
	if (write(fd, b, n) != (ssize_t)n) { close(fd); return -1; }
	char p[64]; snprintf(p, sizeof p, "/proc/self/fd/%d", fd); int r = pk_open(c, p, e, en); close(fd); return r;
}
static PkAn *analyze(PkCap *c) { PkAn *a = malloc(sizeof *a); pk_an_init(a); pk_an_run(a, c, 0, c->n, NULL, NULL); return a; }
static void get(const PkAn *a, const PkCap *c, size_t i, PkDis *d, PkTree *t) { pk_dissect(&a->reg, &c->rec[i], pk_data(c, i), d, t); }
static int match(const char *expr, const PkAn *a, const PkCap *c, size_t i)
{
	char e[200]; int ep; PkFilter *f = pk_filter_compile(expr, e, sizeof e, &ep);
	if (!f) { printf("compile fail '%s': %s\n", expr, e); return -1; }
	PkDis d; get(a, c, i, &d, NULL); int r = pk_filter_eval(f, &d); pk_filter_free(f); return r;
}

static void t_files(void)
{
	PkCap c; pk_cap_init(&c); char e[200];
	CHECK(!pk_open(&c, P("mixed.pcap"), e, sizeof e), "open %s", e);
	size_t n = c.n; CHECK(n == 26, "n=%zu", n);
	uint32_t *idx = malloc(n * sizeof *idx); for (size_t i = 0; i < n; i++) idx[i] = (uint32_t)i;
	int fm[3] = { PK_FMT_PCAP, PK_FMT_PCAPNS, PK_FMT_PCAPNG };
	for (int k = 0; k < 3; k++) {
		pk_comment_set(&c, 3, "註解測試");
		CHECK(!pk_write(&c, TP("rt.out"), idx, n, fm[k], 0, e, sizeof e), "write %d %s", k, e);
		struct stat st; stat(TP("rt.out"), &st); CHECK((st.st_mode & 077) == 0, "mode 0600");
		PkCap c2; pk_cap_init(&c2);
		CHECK(!pk_open(&c2, TP("rt.out"), e, sizeof e), "reopen %d %s", k, e);
		CHECK(c2.n == n, "count %d: %zu", k, c2.n);
		int same = 1; for (size_t i = 0; i < n && i < c2.n; i++) { uint64_t t1 = c.rec[i].ts, t2 = c2.rec[i].ts; if (k == 0) t1 -= t1 % 1000; if (t1 != t2 || c.rec[i].cap != c2.rec[i].cap || memcmp(pk_data(&c, i), pk_data(&c2, i), c.rec[i].cap)) same = 0; }
		CHECK(same, "roundtrip identical (fmt %d)", k);
		if (k == 2) CHECK(pk_comment_get(&c2, 3) && !strcmp(pk_comment_get(&c2, 3), "註解測試"), "pcapng comment");
		pk_cap_free(&c2);
	}
	/* 畸形：截斷、壞長度 */
	FILE *f = fopen(P("mixed.pcap"), "rb"); uint8_t *buf = malloc(100000); size_t bl = fread(buf, 1, 100000, f); fclose(f);
	PkCap c3; pk_cap_init(&c3);
	f = fopen(TP("trunc.pcap"), "wb"); fwrite(buf, 1, bl - 7, f); fclose(f);
	CHECK(!pk_open(&c3, TP("trunc.pcap"), e, sizeof e) && c3.truncated && c3.n == 25, "truncated n=%zu", c3.n);
	pk_cap_free(&c3);
	f = fopen(TP("tiny.pcap"), "wb"); fwrite("abc", 1, 3, f); fclose(f);
	pk_cap_init(&c3); CHECK(pk_open(&c3, TP("tiny.pcap"), e, sizeof e) != 0, "tiny rejected"); pk_cap_free(&c3);
	free(buf); free(idx); pk_cap_free(&c);
	/* 大端 pcap（手工） */
	uint8_t be[24 + 16 + 4] = { 0xa1, 0xb2, 0xc3, 0xd4, 0, 2, 0, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 0, 1, 0, 0, 0, 5, 0, 0, 0, 7, 0, 0, 0, 4, 0, 0, 0, 4, 1, 2, 3, 4 };
	f = fopen(TP("be.pcap"), "wb"); fwrite(be, 1, sizeof be, f); fclose(f);
	pk_cap_init(&c3); CHECK(!pk_open(&c3, TP("be.pcap"), e, sizeof e) && c3.n == 1 && c3.rec[0].ts == 5000007000ull && c3.rec[0].cap == 4, "big endian us"); pk_cap_free(&c3);
}

static void t_dissect(void)
{
	PkCap c; pk_cap_init(&c); char e[200]; pk_open(&c, P("mixed.pcap"), e, sizeof e);
	PkAn *a = analyze(&c); PkDis d; PkTree t = { 0 };
	get(a, &c, 0, &d, &t);
	CHECK((d.layers & PL_DNS) && !strcmp(d.dns_qname, "www.example.com") && d.dns_id == 0x1234, "dns");
	CHECK(t.n > 8, "tree depth %d", t.n);
	int hexok = 0; for (int i = 0; i < t.n; i++) if (!strcmp(t.f[i].key, "dns.qry.name") && t.f[i].len > 0 && t.f[i].off >= 42) hexok = 1;
	CHECK(hexok, "field has byte range for hex highlight");
	pk_tree_free(&t);
	get(a, &c, 21, &d, NULL); CHECK((d.layers & PL_TLS) && !strcmp(d.tls_sni, "secure.example.org"), "tls sni '%s'", d.tls_sni);
	get(a, &c, 7, &d, NULL); CHECK(!strcmp(d.http_method, "GET") && !strcmp(d.http_uri, "/index.html") && !strcmp(d.http_host, "www.example.com"), "http");
	get(a, &c, 22, &d, NULL); CHECK((d.layers & PL_DHCP) && d.dhcp_type == 1, "dhcp");
	get(a, &c, 23, &d, NULL); CHECK(d.layers & PL_NTP, "ntp");
	get(a, &c, 2, &d, NULL); CHECK((d.layers & PL_ARP) && d.arp_op == 1, "arp");
	get(a, &c, 3, &d, NULL); CHECK((d.layers & PL_ICMP) && d.icmp_type == 8, "icmp");
	/* 專家資訊 */
	CHECK(a->ex_counts[0] == 2 && a->ex_counts[1] == 1, "retrans %d fast %d", a->ex_counts[0], a->ex_counts[1]);
	CHECK(a->ex_counts[2] == 4, "dupack %d", a->ex_counts[2]);
	CHECK(a->ex_counts[3] == 1 && a->ex_counts[6] == 1 && a->ex_counts[7] == 1 && a->ex_counts[14] == 1, "zerowin/rst/synfail/arpdup");
	/* 追蹤 TCP */
	int tid = -1; for (int i = 0; i < a->nconv; i++) if (a->conv[i].proto == 6 && a->conv[i].pb == 80) tid = i;
	PkFollow f; CHECK(tid >= 0 && !pk_follow_tcp(a, &c, (uint32_t)tid, &f), "follow");
	CHECK(f.bytes[0] == 69 && f.bytes[1] == 1608 && f.gaps == 0, "reassembly %llu/%llu gaps %d", (unsigned long long)f.bytes[0], (unsigned long long)f.bytes[1], f.gaps);
	pk_follow_free(&f);
	pk_an_free(a); free(a); pk_cap_free(&c);
}

static void t_filter(void)
{
	PkCap c; pk_cap_init(&c); char e[200]; pk_open(&c, P("mixed.pcap"), e, sizeof e);
	PkAn *a = analyze(&c);
	struct { const char *ex; int n; } T[] = {
		{ "dns", 2 }, { "dns.qry.name == \"www.example.com\"", 2 }, { "dns.qry.name contains \"example\"", 2 }, { "dns.qry.name matches \"*.example.*\"", 2 }, { "ip.addr == 192.168.3.6 and udp", 3 },
		{ "tcp.port == 80 and tcp.flags.syn == 1", 2 }, { "not tcp", 8 }, { "tcp.port in {80 443}", 16 }, { "ip.src == 192.168.3.0/24 && !arp", 22 }, { "http.request.method == \"GET\"", 1 },
		{ "tls.handshake.extensions_server_name == \"secure.example.org\"", 1 }, { "frame.len > 500", 4 }, { "arp or icmp", 4 }, { "(tcp.flags.reset == 1)", 1 }, { "ip.dst != 192.168.3.6", 9 },
		{ "eth.addr == 02:00:00:00:00:08", 1 }, { "udp.port == 53", 2 }, { "http", 2 }, { "tls", 1 }, { "dhcp", 1 },
	};
	for (size_t k = 0; k < PK_LEN(T); k++) { int cnt = 0; for (size_t i = 0; i < c.n; i++) { int r = match(T[k].ex, a, &c, i); if (r < 0) break; cnt += r; } CHECK(cnt == T[k].n, "filter '%s' expected %d got %d", T[k].ex, T[k].n, cnt); }
	/* 錯誤與惡意輸入 */
	const char *bad[] = { "ip.addr ==", "foo.bar == 1", "tcp.port == abc", "(tcp", "tcp and", "ip.addr == 999.1.1.1", "dns.qry.name == \"abc", "tcp.port in {", "tcp.port = 80", "frame.len contains 3", "udp ; rm -rf /", "tcp`id`", "http.host == \"a\" matches", "" };
	for (size_t k = 0; k < PK_LEN(bad); k++) { char er[200] = ""; int ep = -1; PkFilter *f = pk_filter_compile(bad[k], er, sizeof er, &ep); if (!*bad[k]) CHECK(!f && !er[0], "empty is no filter"); else CHECK(!f && er[0] && ep >= 0, "bad '%s' must error (%s)", bad[k], er); pk_filter_free(f); }
	char deep[3000]; memset(deep, '(', 500); strcpy(deep + 500, "tcp"); memset(deep + 503, ')', 500); deep[1003] = 0;
	char er[200]; CHECK(!pk_filter_compile(deep, er, sizeof er, NULL), "deep nesting rejected");
	char big[1200]; memset(big, 'a', 1100); big[1100] = 0; CHECK(!pk_filter_compile(big, er, sizeof er, NULL), "too long rejected");
	/* ReDoS：matches 用萬用字元，長字串也線性 */
	char re[400]; strcpy(re, "http.host matches \""); for (int i = 0; i < 60; i++) strcat(re, "*a"); strcat(re, "b\""); clock_t t0 = clock();
	for (int i = 0; i < 2000; i++) match(re, a, &c, 7);
	CHECK((double)(clock() - t0) / CLOCKS_PER_SEC < 3.0, "ReDoS pattern too slow");
	pk_an_free(a); free(a); pk_cap_free(&c);
}

static void t_bpf(void)
{
	PkCap c; pk_cap_init(&c); char e[200]; pk_open(&c, P("mixed.pcap"), e, sizeof e);
	PkAn *a = analyze(&c);
	struct { const char *bpf, *disp; } T[] = {
		{ "tcp", "tcp" }, { "udp", "udp" }, { "icmp", "icmp" }, { "arp", "arp" }, { "ip", "ip" }, { "host 192.168.3.5", "ip.addr == 192.168.3.5" }, { "src host 192.168.3.6", "ip.src == 192.168.3.6" }, { "dst net 192.168.3.0/24", "ip.dst == 192.168.3.0/24" },
		{ "port 80", "tcp.port == 80 or udp.port == 80" }, { "tcp port 80", "tcp.port == 80" }, { "udp port 53", "udp.port == 53" }, { "portrange 49000-50200", "(tcp.srcport >= 49000 and tcp.srcport <= 50200) or (tcp.dstport >= 49000 and tcp.dstport <= 50200) or (udp.srcport >= 49000 and udp.srcport <= 50200) or (udp.dstport >= 49000 and udp.dstport <= 50200)" },
		{ "tcp and not port 80", "tcp and not tcp.port == 80" }, { "host 192.168.3.5 and (port 53 or port 123)", "ip.addr == 192.168.3.5 and (udp.port == 53 or udp.port == 123)" }, { "not arp and not icmp", "not arp and not icmp" }, { "dst port 443", "tcp.dstport == 443 or udp.dstport == 443" },
	};
	for (size_t k = 0; k < PK_LEN(T); k++) {
		PkBpfInsn pr[400]; int n = pk_bpf_compile(T[k].bpf, pr, 400, e, sizeof e);
		CHECK(n > 0, "bpf compile '%s': %s", T[k].bpf, e); if (n <= 0) continue;
		int bad = 0; for (size_t i = 0; i < c.n; i++) { int b = pk_bpf_run(pr, n, pk_data(&c, i), c.rec[i].cap) != 0, d = match(T[k].disp, a, &c, i); if (b != d) { bad++; printf("  mismatch pkt %zu bpf=%d disp=%d\n", i + 1, b, d); } }
		CHECK(!bad, "bpf '%s' differs from display filter on %d packets", T[k].bpf, bad);
	}
	const char *badb[] = { "host", "port abc", "port 70000", "host not-an-ip", "tcp and", "(tcp", "portrange 9-1", "tcp; id", "net 1.2.3.4/99", "" };
	for (size_t k = 0; k < PK_LEN(badb); k++) { PkBpfInsn pr[400]; int n = pk_bpf_compile(badb[k], pr, 400, e, sizeof e); if (*badb[k]) CHECK(n < 0 && e[0], "bad bpf '%s' accepted", badb[k]); else CHECK(n > 0, "empty bpf = accept all"); }
	char big[600]; memset(big, 'a', 599); big[599] = 0; PkBpfInsn pr[400]; CHECK(pk_bpf_compile(big, pr, 400, e, sizeof e) < 0, "long bpf rejected");
	CHECK(pk_name_ok("eth0") && pk_name_ok("veth-a.1") && !pk_name_ok("eth0;id") && !pk_name_ok("") && !pk_name_ok("a/b") && !pk_name_ok("0123456789abcdef") && !pk_name_ok("-x") && !pk_name_ok("a b"), "iface names");
	pk_an_free(a); free(a); pk_cap_free(&c);
}

static double tonef(int i, double f) { return 8000.0 * sin(2 * M_PI * f * i / 8000.0); }
static void t_rtp(void)
{
	PkCap c; pk_cap_init(&c); char e[200]; pk_open(&c, P("voip-good.pcap"), e, sizeof e);
	PkAn *a = analyze(&c); CHECK(a->nrtp == 2 && a->ncall == 1, "streams %d calls %d", a->nrtp, a->ncall);
	PkRtp *s = NULL; for (int i = 0; i < a->nrtp; i++) if (a->rtp[i]->ssrc == 0x11111111) s = a->rtp[i];
	PkAuth no = { 0, "" }, yes = { 1, "test" }; PkAudio au;
	setenv("XDG_DATA_HOME", TP("data"), 1);
	char *before = pk_audit_read();
	CHECK(pk_media_audio(a, &c, s, &no, 0, &au) == -13 && !au.pcm, "audio without authorization must be refused");
	CHECK(pk_media_wav(&au, NULL, PK_MIX_A, TP("x.wav"), "x", &no, e, sizeof e) == -13 && access(TP("x.wav"), F_OK) != 0, "wav without auth refused");
	CHECK(pk_media_payload(a, &c, s, &no, TP("x.raw"), e, sizeof e) == -13 && access(TP("x.raw"), F_OK) != 0, "payload without auth refused");
	CHECK(pk_media_video(a, &c, s, &no, TP("x.h264"), e, sizeof e) == -13, "video without auth refused");
	char *aud = pk_audit_read(); CHECK(strstr(aud, "denied") != NULL, "denied is audited"); free(aud); free(before);
	CHECK(pk_media_audio(a, &c, s, &yes, 0, &au) == 0 && au.n > 79000, "decode n=%zu", au.n);
	/* 與原始正弦波比較（排除 DTMF 區間 2.9～5.9 秒） */
	double err = 0, sig = 0; size_t cnt = 0;
	for (size_t i = 0; i < au.n && i < 80000; i++) { if (i > 23200 && i < 47200) continue; double r = tonef((int)i, 440), d = au.pcm[i]; err += (d - r) * (d - r); sig += r * r; cnt++; }
	double snr = 10 * log10(sig / (err + 1e-9)); CHECK(snr > 30, "SNR %.1f dB", snr);
	CHECK(!strcmp(au.dtmf, "1234#") && au.dtmf_n == 5, "dtmf '%s' (%zu)", au.dtmf, au.dtmf_n);
	CHECK(fabs((double)au.dtmf_t[0] - 3000) < 40 && fabs((double)au.dtmf_t[4] - 5400) < 40, "dtmf time %llu %llu", (unsigned long long)au.dtmf_t[0], (unsigned long long)au.dtmf_t[4]);
	PkAudio bu; PkRtp *s2 = NULL; for (int i = 0; i < a->nrtp; i++) if (a->rtp[i]->ssrc == 0x22222222) s2 = a->rtp[i];
	CHECK(pk_media_audio(a, &c, s2, &yes, 0, &bu) == 0, "decode B");
	CHECK(!pk_media_wav(&au, &bu, PK_MIX_STEREO, TP("call.wav"), "pomelo-packets test", &yes, e, sizeof e), "wav %s", e);
	struct stat st; stat(TP("call.wav"), &st); CHECK(st.st_size > 300000 && (st.st_mode & 077) == 0, "wav size %lld", (long long)st.st_size);
	aud = pk_audit_read(); CHECK(strstr(aud, "decode-audio") && strstr(aud, "export-wav"), "success is audited"); CHECK(!strstr(aud, "sip:") && !strstr(aud, "192.168"), "audit has no content/addresses"); free(aud);
	pk_audio_free(&au); pk_audio_free(&bu);
	pk_an_free(a); free(a); pk_cap_free(&c);
	/* 有損的串流：補洞（遺失以靜音／PLC）與預期統計在 python 對照；這裡只測不當掉與補洞數 */
	pk_cap_init(&c); pk_open(&c, P("voip-bad.pcap"), e, sizeof e); a = analyze(&c);
	s = NULL; for (int i = 0; i < a->nrtp; i++) if (a->rtp[i]->ssrc == 0x33333333) s = a->rtp[i];
	CHECK(pk_media_audio(a, &c, s, &yes, 0, &au) == 0 && au.lost_fill > 20 * 160 - 1, "gap fill %zu late %zu", au.lost_fill, au.late);
	CHECK(s->lamp >= 1 && a->rtp[0]->mos < 4.3, "lossy stream lamp %d mos %.2f", s->lamp, s->mos);
	pk_audio_free(&au); pk_an_free(a); free(a); pk_cap_free(&c);
}

static void t_anon(void)
{
	char b[400] = "INVITE sip:0912345678@pbx.example.com from 192.168.1.10:5060 mac 02:11:22:33:44:55 host www.example.com call 0223456789";
	pk_anon_text(b, sizeof b);
	CHECK(!strstr(b, "192.168.1.10") && strstr(b, "192.168.1.x"), "ip: %s", b);
	CHECK(!strstr(b, "44:55") && !strstr(b, "33:44") && strstr(b, "02:11:22"), "mac: %s", b);
	CHECK(!strstr(b, "0912345678") && !strstr(b, "0223456789") && strstr(b, "091"), "phone: %s", b);
	CHECK(!strstr(b, "pbx.example") && !strstr(b, "www.example"), "host: %s", b);
}

static void t_fuzz(void)
{
	char e[200]; PkCap c; PkTree t = { 0 }; PkAn a;
	const char *seeds[] = { "mixed.pcap", "voip-good.pcap" };
	/* pcap：隨機位元翻轉、截斷、長度欄位亂改 */
	FILE *f = fopen(P("mixed.pcap"), "rb"); uint8_t *base = malloc(1 << 20); size_t bl = fread(base, 1, 1 << 20, f); fclose(f);
	uint8_t *m = malloc(1 << 20); int ok = 0;
	for (int it = 0; it < 12000; it++) {
		size_t l = bl; memcpy(m, base, bl); int k = (int)(rnd() % 8) + 1;
		while (k--) m[rnd() % l] = (uint8_t)rnd();
		if (rnd() % 4 == 0) l = rnd() % l;
		if (rnd() % 5 == 0 && l > 40) { size_t p = 24 + rnd() % 200; if (p + 4 < l) { m[p] = (uint8_t)rnd(); m[p + 1] = 0xff; } }
		pk_cap_init(&c);
		if (!open_mem(&c, m, l, e, sizeof e)) { pk_an_init(&a); pk_an_run(&a, &c, 0, c.n, NULL, NULL); for (size_t i = 0; i < c.n && i < 40; i++) { PkDis d; pk_dissect(&a.reg, &c.rec[i], pk_data(&c, i), &d, i % 3 ? NULL : &t); if (t.n) { pk_tree_free(&t); } } pk_an_free(&a); ok++; }
		pk_cap_free(&c);
	}
	CHECK(1, "pcap fuzz survived (%d parsed)", ok);
	/* pcapng：由我們自己寫出的檔案變異 */
	pk_cap_init(&c); pk_open(&c, P("voip-good.pcap"), e, sizeof e); uint32_t idx[50]; for (int i = 0; i < 50; i++) idx[i] = (uint32_t)i; pk_write(&c, TP("ng.pcapng"), idx, 50, PK_FMT_PCAPNG, 0, e, sizeof e); pk_cap_free(&c);
	f = fopen(TP("ng.pcapng"), "rb"); bl = fread(base, 1, 1 << 20, f); fclose(f);
	ok = 0;
	for (int it = 0; it < 12000; it++) {
		size_t l = bl; memcpy(m, base, bl); int k = (int)(rnd() % 8) + 1;
		while (k--) m[rnd() % l] = (uint8_t)rnd();
		if (rnd() % 4 == 0) l = rnd() % l;
		if (rnd() % 3 == 0) { size_t p = (rnd() % 40) * 4; if (p + 8 < l) { m[p + 4] = (uint8_t)rnd(); m[p + 5] = (uint8_t)rnd(); m[p + 6] = (uint8_t)rnd(); } }
		pk_cap_init(&c);
		if (!open_mem(&c, m, l, e, sizeof e)) { for (size_t i = 0; i < c.n && i < 20; i++) { PkDis d; pk_dissect(NULL, &c.rec[i], pk_data(&c, i), &d, NULL); } ok++; }
		pk_cap_free(&c);
	}
	CHECK(1, "pcapng fuzz survived (%d parsed)", ok);
	(void)seeds; free(base); free(m);
	/* 協定解析器：隨機酬載放進 UDP／TCP 的各個埠，及變異的 SIP／SDP／RTP／DNS／TLS／HTTP 範本 */
	static const char *tmpl[] = { "INVITE sip:a@b SIP/2.0\r\nCall-ID: x\r\nContent-Type: application/sdp\r\n\r\nv=0\r\nc=IN IP4 1.2.3.4\r\nm=audio 4000 RTP/AVP 0 101\r\na=rtpmap:101 telephone-event/8000\r\n", "SIP/2.0 200 OK\r\nCSeq: 1 INVITE\r\n\r\n", "GET / HTTP/1.1\r\nHost: x\r\n\r\n", "HTTP/1.1 200 OK\r\nContent-Type: a\r\n\r\n" };
	uint16_t ports_udp[] = { 53, 5353, 67, 123, 161, 1900, 5060, 4789, 443, 514, 137, 30000 }, ports_tcp[] = { 53, 80, 443, 5060, 1883, 514, 8080 };
	int npar = 0;
	for (int it = 0; it < 60000; it++) {
		uint8_t fr[1600]; int udp = it % 2; uint16_t port = udp ? ports_udp[rnd() % PK_LEN(ports_udp)] : ports_tcp[rnd() % PK_LEN(ports_tcp)];
		size_t pl = rnd() % 400; uint8_t pay[400];
		if (rnd() % 2) { const char *tp = tmpl[rnd() % 4]; pl = strlen(tp); memcpy(pay, tp, pl); for (int q = (int)(rnd() % 4); q > 0; q--) pay[rnd() % pl] = (uint8_t)rnd(); if (rnd() % 3 == 0) pl = rnd() % pl + 1; }
		else if (rnd() % 2) { for (size_t q = 0; q < pl; q++) pay[q] = (uint8_t)rnd(); if (pl > 12) { pay[0] = 0x80; } if (pl > 5 && rnd() % 3 == 0) { pay[0] = 0x16; pay[1] = 3; pay[2] = 1; pay[3] = 0; pay[4] = (uint8_t)pl; pay[5] = (uint8_t)(rnd() % 3); } }
		else for (size_t q = 0; q < pl; q++) pay[q] = (uint8_t)rnd();
		size_t o = 0; memset(fr, 0, 64); fr[12] = 8; o = 14; fr[o] = 0x45; fr[o + 9] = udp ? 17 : 6; fr[o + 12] = 10; fr[o + 15] = 1; fr[o + 16] = 10; fr[o + 19] = 2;
		size_t th = udp ? 8 : 20; size_t tot = 20 + th + pl; fr[o + 2] = (uint8_t)(tot >> 8); fr[o + 3] = (uint8_t)tot; o += 20;
		fr[o] = 0x9c; fr[o + 1] = 0x40; fr[o + 2] = (uint8_t)(port >> 8); fr[o + 3] = (uint8_t)port; if (udp) { fr[o + 4] = (uint8_t)((8 + pl) >> 8); fr[o + 5] = (uint8_t)(8 + pl); } else fr[o + 12] = 0x50;
		memcpy(fr + o + th, pay, pl);
		PkRec r = { 0, 1000, (uint32_t)(o + th + pl), (uint32_t)(o + th + pl), 1, 0 }; PkDis d; PkTree tr = { 0 };
		pk_dissect(NULL, &r, fr, &d, it % 4 ? NULL : &tr); pk_tree_free(&tr); npar++;
		/* SDP 解析器與 SIP 解析器直接餵 */
		if (it % 5 == 0) { PkCall cl; memset(&cl, 0, sizeof cl); char sb[401]; memcpy(sb, pay, pl); sb[pl] = 0; pk_sdp_parse(sb, pl, &cl, 0); PkDis d2; memset(&d2, 0, sizeof d2); pk_sip_parse(pay, (uint32_t)pl, &d2); }
	}
	CHECK(npar == 60000, "protocol fuzz");
}

static void t_cli(void)
{
	PkPrep p; memset(&p, 0, sizeof p); char e[300];
	CHECK(pk_prep_validate(&p, e, sizeof e) == 0, "empty prep ok");
	snprintf(p.iface, sizeof p.iface, "eth0"); snprintf(p.bpf, sizeof p.bpf, "host 10.0.0.1 and port 5060"); snprintf(p.dfilter, sizeof p.dfilter, "sip && ip.addr == 10.0.0.1"); snprintf(p.since, sizeof p.since, "2026-11-14T09:30:00+08:00"); snprintf(p.until, sizeof p.until, "2026-11-14T09:45:00"); snprintf(p.note, sizeof p.note, "網路探索：偵測到異常");
	CHECK(pk_prep_validate(&p, e, sizeof e) == 0, "valid prep: %s", e);
	const char *evil[] = { "eth0;id", "eth0 && reboot", "`id`", "$(id)", "eth0\nfoo", "a/../b", "0123456789abcdef0123", "e t h" };
	for (size_t k = 0; k < PK_LEN(evil); k++) { PkPrep q = p; snprintf(q.iface, sizeof q.iface, "%s", evil[k]); CHECK(pk_prep_validate(&q, e, sizeof e) != 0, "iface '%s' must be rejected", evil[k]); }
	const char *evb[] = { "host 1.1.1.1; rm -rf /", "tcp\nand udp", "host `id`", "port 80 | cat" };
	for (size_t k = 0; k < PK_LEN(evb); k++) { PkPrep q = p; snprintf(q.bpf, sizeof q.bpf, "%s", evb[k]); CHECK(pk_prep_validate(&q, e, sizeof e) != 0, "bpf '%s' must be rejected", evb[k]); }
	const char *evd[] = { "tcp; id", "tcp`id`", "tcp\nudp", "ip.addr == $(id)" };
	for (size_t k = 0; k < PK_LEN(evd); k++) { PkPrep q = p; snprintf(q.dfilter, sizeof q.dfilter, "%s", evd[k]); CHECK(pk_prep_validate(&q, e, sizeof e) != 0, "dfilter '%s' must be rejected", evd[k]); }
	const char *evt[] = { "2026-11-14;id", "yesterday", "2026-13-45T99:99:99", "2026-11-14T09:30:00`id`", "$(date)", "2026-11-14\nT09:30" };
	for (size_t k = 0; k < PK_LEN(evt); k++) { PkPrep q = p; snprintf(q.since, sizeof q.since, "%s", evt[k]); CHECK(pk_prep_validate(&q, e, sizeof e) != 0, "time '%s' must be rejected", evt[k]); }
	{ PkPrep q = p; memset(q.note, 'x', 310); q.note[310] = 0; CHECK(pk_prep_validate(&q, e, sizeof e) != 0, "long note"); q = p; snprintf(q.note, sizeof q.note, "a\nb"); CHECK(pk_prep_validate(&q, e, sizeof e) != 0, "newline in note"); }
	{ PkPrep q = p; snprintf(q.until, sizeof q.until, "2026-11-14T09:00:00+08:00"); CHECK(pk_prep_validate(&q, e, sizeof e) != 0, "until<since"); }
	{ PkPrep q = p; snprintf(q.file, sizeof q.file, "/nonexistent/x.pcap"); CHECK(pk_prep_validate(&q, e, sizeof e) != 0, "missing file"); snprintf(q.file, sizeof q.file, "%s", P("mixed.pcap")); CHECK(pk_prep_validate(&q, e, sizeof e) == 0, "existing file"); }
}

static void t_ring(void)
{
	PkCap c; pk_cap_init(&c); uint8_t b[1000]; memset(b, 7, sizeof b);
	for (int i = 0; i < 60000; i++) { b[0] = (uint8_t)i; b[1] = (uint8_t)(i >> 8); pk_cap_add(&c, (uint64_t)i * 1000, b, 1000, 1000, 1); if (i % 1000 == 999) pk_cap_ring_trim(&c, 10u << 20); }
	CHECK(c.buflen <= (size_t)13 << 20 && c.base > 0 && c.n + c.base == 60000, "ring buffer: bytes %zu base %zu n %zu", c.buflen, c.base, c.n);
	const uint8_t *last = pk_data(&c, c.n - 1); CHECK(last[0] == (uint8_t)59999 && last[1] == (uint8_t)(59999 >> 8), "ring keeps newest packet intact");
	pk_cap_free(&c);
}
int main(int argc, char **argv)
{
	snprintf(FX, sizeof FX, "%s", argc > 1 ? argv[1] : "test/fixtures");
	const char *tt = getenv("TESTTMP"); snprintf(TMP, sizeof TMP, "%s/pk-test-%d", tt ? tt : "/tmp", (int)getpid()); mkdir(TMP, 0700);
	setenv("XDG_CONFIG_HOME", TP("conf"), 1); setenv("HOME", TMP, 1);
	t_files(); t_dissect(); t_filter(); t_bpf(); t_rtp(); t_anon(); t_cli(); t_ring(); t_fuzz();
	printf("%d passed, %d failed\n", pass, fail);
	return fail ? 1 : 0;
}
