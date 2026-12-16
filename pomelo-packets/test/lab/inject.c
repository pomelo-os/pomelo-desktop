/* SPDX-License-Identifier: GPL-3.0-or-later */
/* inject.c — 測試用封包注入器：把 pcap 檔的封包依序送到指定網卡（只在隔離的測試容器內使用，絕不碰真實網卡），
 * 或以最大速度送出固定大小的合成 UDP 封包（吞吐量測試）。
 *   inject 網卡 replay 檔案.pcap [次數]
 *   inject 網卡 blast 封包位元組 秒數            → 印出實際送出的封包數與位元組 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/socket.h>
#include <linux/if_packet.h>
#include <linux/if_ether.h>

static int sock_for(const char *ifn, struct sockaddr_ll *sl)
{
	int fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (fd < 0) { perror("socket"); exit(2); }
	memset(sl, 0, sizeof *sl); sl->sll_family = AF_PACKET; sl->sll_ifindex = (int)if_nametoindex(ifn); sl->sll_halen = 6; sl->sll_protocol = htons(ETH_P_ALL);
	if (!sl->sll_ifindex) { fprintf(stderr, "no such interface\n"); exit(2); }
	if (strncmp(ifn, "vp", 2) && strncmp(ifn, "veth", 4) && strncmp(ifn, "dummy", 5)) { fprintf(stderr, "refusing: only test interfaces vp*/veth*/dummy* allowed\n"); exit(2); }
	return fd;
}
int main(int argc, char **argv)
{
	if (argc < 4) return 64;
	struct sockaddr_ll sl; int fd = sock_for(argv[1], &sl);
	if (!strcmp(argv[2], "replay")) {
		FILE *f = fopen(argv[3], "rb"); if (!f) return 2; uint8_t gh[24]; if (fread(gh, 1, 24, f) != 24) return 2;
		fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 24, SEEK_SET); uint8_t *b = malloc((size_t)n); size_t bl = fread(b, 1, (size_t)n, f);
		int times = argc > 4 ? atoi(argv[4]) : 1; unsigned long long sent = 0;
		for (int k = 0; k < times; k++) for (size_t p = 0; p + 16 <= bl;) { uint32_t cl; memcpy(&cl, b + p + 8, 4); if (p + 16 + cl > bl) break; if (sendto(fd, b + p + 16, cl, 0, (struct sockaddr *)&sl, sizeof sl) < 0) { perror("send"); } else sent++; p += 16 + cl; }
		printf("sent %llu\n", sent); return 0;
	}
	if (!strcmp(argv[2], "blast") && argc >= 5) {
		int sz = atoi(argv[3]), secs = atoi(argv[4]); if (sz < 60 || sz > 1514) return 64;
		uint8_t fr[1514]; memset(fr, 0, sizeof fr); memset(fr, 0xff, 6); fr[6] = 2; fr[11] = 1; fr[12] = 8; fr[13] = 0; fr[14] = 0x45; fr[16] = (uint8_t)((sz - 14) >> 8); fr[17] = (uint8_t)(sz - 14); fr[22] = 64; fr[23] = 17; fr[26] = 10; fr[27] = 77; fr[29] = 1; fr[30] = 10; fr[31] = 77; fr[33] = 2; fr[34] = 0x13; fr[35] = 0x88; fr[36] = 0x13; fr[37] = 0x89; fr[38] = (uint8_t)((sz - 34) >> 8); fr[39] = (uint8_t)(sz - 34);
		struct timespec t0, t; clock_gettime(CLOCK_MONOTONIC, &t0); unsigned long long sent = 0;
		for (;;) { for (int i = 0; i < 256; i++) { fr[50] = (uint8_t)sent; fr[51] = (uint8_t)(sent >> 8); if (sendto(fd, fr, (size_t)sz, 0, (struct sockaddr *)&sl, sizeof sl) >= 0) sent++; }
			clock_gettime(CLOCK_MONOTONIC, &t); if ((t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9 >= secs) break; }
		double el = (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9;
		printf("sent %llu packets %.1f Mbit/s\n", sent, (double)sent * (double)sz * 8 / el / 1e6); return 0;
	}
	return 64;
}
