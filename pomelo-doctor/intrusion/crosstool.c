/* SPDX-License-Identifier: GPL-3.0-or-later */
/* crosstool.c — 主機醫生這一側的「帶去別的工具看」：封包分析器（pomelo-packets）與網路探索（pomelo-netscan）
 *
 * 命令列契約（不改對方的程式；用 argv 陣列呼叫，不經 shell）：
 *   pomelo-packets --prepare --capture-filter "host <IP>" --display-filter "ip.addr == <IP>" --since <ISO8601> --note "由主機醫生帶入：<說明>"
 *   pomelo-netscan --show-device <IP>
 * 契約重點：--prepare 絕不自動開始擷取；使用者要在封包分析器的視窗裡先同意使用須知、自己確認才開始。
 * 所以這裡只「開啟並帶入條件」。所有值先驗證：IP 要是合法的 IPv4／IPv6 文字、時間要是 UTC 的 ISO 8601、說明清掉控制字元與換行並限制長度。
 * 條件：PATH 找得到那個程式才提供（找不到就不顯示按鈕）。 */
#include "intr.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <fcntl.h>
#include <sys/wait.h>

int intr_valid_ipaddr(const char *s)
{
	unsigned char b[16];
	if (!s || !*s || strlen(s) > 45) return 0;
	return inet_pton(AF_INET, s, b) == 1 || inet_pton(AF_INET6, s, b) == 1;
}

/* 2026-11-14T08:30:00Z */
int intr_valid_iso8601(const char *s)
{
	if (!s || strlen(s) != 20) return 0;
	for (int i = 0; i < 20; i++) {
		char c = s[i];
		if (i == 4 || i == 7) { if (c != '-') return 0; }
		else if (i == 10) { if (c != 'T') return 0; }
		else if (i == 13 || i == 16) { if (c != ':') return 0; }
		else if (i == 19) { if (c != 'Z') return 0; }
		else if (!isdigit((unsigned char)c)) return 0;
	}
	return 1;
}

void intr_iso8601(time_t t, char *out, size_t n)
{
	struct tm tm;
	gmtime_r(&t, &tm);
	strftime(out, n, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* 說明：控制字元與換行換成空白、壓掉連續空白、限制長度（UTF-8 不截半個字） */
void intr_clean_note(const char *in, char *out, size_t n)
{
	size_t o = 0;
	int sp = 0;
	for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < n && o < 140; p++) {
		if (*p < 0x20 || *p == 0x7f) { if (!sp && o) { out[o++] = ' '; sp = 1; } continue; }
		if (*p == ' ') { if (!sp && o) { out[o++] = ' '; sp = 1; } continue; }
		out[o++] = (char)*p; sp = 0;
	}
	while (o && out[o - 1] == ' ') o--;
	out[o] = 0;
	intr_utf8_fix(out);
}

/* 組出 argv（回傳個數，-1＝輸入不合法）。buf 放字串本體；argv[0] 是程式名稱 */
int intr_packets_argv(const char *ip, time_t when, const char *note, char (*a)[200], int max)
{
	if (max < 12 || !intr_valid_ipaddr(ip)) return -1;
	char iso[24];
	intr_iso8601(when > 0 ? when : time(NULL), iso, sizeof iso);
	if (!intr_valid_iso8601(iso)) return -1;
	char nt[200], full[256];
	intr_clean_note(note ? note : "", nt, sizeof nt);
	snprintf(full, sizeof full, "%s%s", "由主機醫生帶入：", nt);
	int v6 = strchr(ip, ':') != NULL, k = 0;
	snprintf(a[k++], 200, "pomelo-packets");
	snprintf(a[k++], 200, "--prepare");
	snprintf(a[k++], 200, "--capture-filter");
	snprintf(a[k++], 200, "host %s", ip);
	snprintf(a[k++], 200, "--display-filter");
	snprintf(a[k++], 200, "%s == %s", v6 ? "ipv6.addr" : "ip.addr", ip);
	snprintf(a[k++], 200, "--since");
	snprintf(a[k++], 200, "%s", iso);
	snprintf(a[k++], 200, "--note");
	snprintf(a[k++], 200, "%.190s", full);
	return k;
}

int intr_netscan_argv(const char *ip, char (*a)[200], int max)
{
	if (max < 4 || !intr_valid_ipaddr(ip)) return -1;
	snprintf(a[0], 200, "pomelo-netscan");
	snprintf(a[1], 200, "--show-device");
	snprintf(a[2], 200, "%s", ip);
	return 3;
}

int intr_have_packets(void) { return dr_have("pomelo-packets"); }
int intr_have_netscan(void) { return dr_have("pomelo-netscan"); }

static int spawn_detached(char (*a)[200], int n)
{
	char *av[16];
	for (int i = 0; i < n && i < 15; i++) av[i] = a[i];
	av[n] = NULL;
	pid_t p = fork();
	if (p < 0) return -1;
	if (p == 0) {
		setsid();
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
		pid_t q = fork();
		if (q == 0) { execvp(av[0], av); _exit(127); }
		_exit(0);   /* 孫行程交給 init；不等它（視窗要開多久不干我們的事） */
	}
	int st;
	waitpid(p, &st, 0);
	return 0;
}

int intr_packets_open(const char *ip, time_t when, const char *note)
{
	char a[12][200];
	if (!intr_have_packets()) return -2;
	int n = intr_packets_argv(ip, when, note, a, 12);
	return n < 0 ? -1 : spawn_detached(a, n);
}

int intr_netscan_open(const char *ip)
{
	char a[4][200];
	if (!intr_have_netscan()) return -2;
	int n = intr_netscan_argv(ip, a, 4);
	return n < 0 ? -1 : spawn_detached(a, n);
}
