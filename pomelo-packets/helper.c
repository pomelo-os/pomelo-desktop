/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-packets-helper — 封包擷取的特權輔助程式
 *
 * 為什麼獨立成一個小程式：AF_PACKET socket 需要 CAP_NET_RAW，不要讓整個圖形介面以 root 執行。這個程式
 *   - 不是 setuid；經 pkexec（polkit 政策 tw.fedora.pomelo.packets）或管理員 setcap cap_net_raw+ep 取得權限；
 *   - 只有固定的子命令：list-ifaces、check、capture；不執行任何外部指令，不接受檔案路徑；
 *   - 所有參數嚴格驗證（網卡名稱白名單字元且必須存在、數值範圍、過濾運算式由本程式自己編譯並檢查長度與內容）；
 *   - 開好 socket、掛好核心過濾器、對映環形緩衝之後，立刻降權並清空 capability（經 pkexec 啟動就改回呼叫者的 uid）；
 *   - 只讀取封包，不送出任何封包。
 * 輸出：標準輸出是奈秒精度的 pcap 串流；標準錯誤是一行一筆的狀態（STAT／ERR／END，Tab 分隔）。
 *
 *   helper list-ifaces
 *   helper check
 *   helper capture 網卡 [--snaplen N] [--promisc] [--filter 運算式] [--count N] [--bytes N] [--seconds N]
 */
#define _GNU_SOURCE
#include "pk.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <pwd.h>
#include <grp.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <linux/if_packet.h>
#include <linux/if_ether.h>
#include <linux/filter.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/prctl.h>
#include <linux/capability.h>

static volatile sig_atomic_t quit;
static void on_sig(int s) { (void)s; quit = 1; }

static void drop_privs(void)
{
	const char *u = getenv("PKEXEC_UID");
	if (geteuid() == 0 && u) {
		uid_t uid = (uid_t)atoi(u);
		if (uid > 0) { struct passwd *pw = getpwuid(uid); if (pw) { setgroups(0, NULL); if (setgid(pw->pw_gid)) _exit(2); } if (setuid(uid)) { fprintf(stderr, "ERR\tdrop-privileges-failed\n"); _exit(2); } }
	}
	prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
	struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct d[2];
	memset(d, 0, sizeof d);
	syscall(SYS_capset, &h, d);
}
static int rd_sys(const char *ifn, const char *what, char *out, size_t n)
{
	char p[200]; snprintf(p, sizeof p, "/sys/class/net/%s/%s", ifn, what);
	FILE *f = fopen(p, "r"); if (!f) return -1;
	if (!fgets(out, (int)n, f)) { fclose(f); return -1; }
	fclose(f); out[strcspn(out, "\r\n")] = 0; return 0;
}
static int do_list(void)
{
	struct if_nameindex *ni = if_nameindex();
	if (!ni) return 2;
	struct ifaddrs *ifa; getifaddrs(&ifa);
	for (struct if_nameindex *i = ni; i->if_index; i++) {
		char st[32] = "", sp[32] = "", mac[40] = "", ty[16] = "";
		rd_sys(i->if_name, "operstate", st, sizeof st); rd_sys(i->if_name, "speed", sp, sizeof sp); rd_sys(i->if_name, "address", mac, sizeof mac); rd_sys(i->if_name, "type", ty, sizeof ty);
		char addrs[300] = "";
		for (struct ifaddrs *a = ifa; a; a = a->ifa_next) {
			if (!a->ifa_addr || strcmp(a->ifa_name, i->if_name)) continue;
			char b[64];
			if (a->ifa_addr->sa_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *)a->ifa_addr)->sin_addr, b, sizeof b);
			else if (a->ifa_addr->sa_family == AF_INET6) inet_ntop(AF_INET6, &((struct sockaddr_in6 *)a->ifa_addr)->sin6_addr, b, sizeof b);
			else continue;
			if (strlen(addrs) + strlen(b) + 2 < sizeof addrs) { if (addrs[0]) strcat(addrs, ","); strcat(addrs, b); }
		}
		printf("%s\t%s\t%s\t%s\t%s\t%s\n", i->if_name, st, atoi(sp) > 0 ? sp : "-", mac, addrs, ty);
	}
	if_freenameindex(ni); freeifaddrs(ifa);
	return 0;
}

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static int wr_all(int fd, const uint8_t *b, size_t n)
{
	while (n) { ssize_t w = write(fd, b, n); if (w < 0) { if (errno == EINTR) continue; if (errno == EAGAIN) { struct pollfd p = { fd, POLLOUT, 0 }; poll(&p, 1, 100); continue; } return -1; } b += w; n -= (size_t)w; }
	return 0;
}
static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000L; }

static int do_capture(const char *ifn, int snaplen, int promisc, const char *filt, long long maxpk, long long maxby, long maxsec)
{
	unsigned idx = if_nametoindex(ifn);
	if (!idx) { fprintf(stderr, "ERR\tno such interface\n"); return 2; }
	PkBpfInsn prog[400]; char err[200];
	int np = pk_bpf_compile(filt ? filt : "", prog, 400, err, sizeof err);
	if (np < 0) { fprintf(stderr, "ERR\tfilter: %s\n", err); return 2; }
	for (int i = 0; i < np; i++) if ((prog[i].code & 7) == 6 && prog[i].k) prog[i].k = (uint32_t)snaplen;       /* RET：擷取長度 = snaplen */
	struct sock_filter sf[400];
	for (int i = 0; i < np; i++) sf[i] = (struct sock_filter){ prog[i].code, prog[i].jt, prog[i].jf, prog[i].k };
	int fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, 0);
	if (fd < 0) { fprintf(stderr, "ERR\tno CAP_NET_RAW: %s\n", strerror(errno)); return 3; }
	int ver = TPACKET_V3;
	if (setsockopt(fd, SOL_PACKET, PACKET_VERSION, &ver, sizeof ver)) { fprintf(stderr, "ERR\ttpacket_v3 unsupported\n"); return 3; }
	struct sock_fprog fp = { (unsigned short)np, sf };
	if (setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &fp, sizeof fp)) { fprintf(stderr, "ERR\tfilter rejected by kernel: %s\n", strerror(errno)); return 3; }
	struct tpacket_req3 rq; memset(&rq, 0, sizeof rq);
	rq.tp_block_size = 1u << 20; rq.tp_block_nr = 32; rq.tp_frame_size = 2048; rq.tp_frame_nr = rq.tp_block_size / rq.tp_frame_size * rq.tp_block_nr; rq.tp_retire_blk_tov = 20;
	if (setsockopt(fd, SOL_PACKET, PACKET_RX_RING, &rq, sizeof rq)) { fprintf(stderr, "ERR\trx ring: %s\n", strerror(errno)); return 3; }
	size_t maplen = (size_t)rq.tp_block_size * rq.tp_block_nr;
	uint8_t *ring = mmap(NULL, maplen, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (ring == MAP_FAILED) { fprintf(stderr, "ERR\tmmap: %s\n", strerror(errno)); return 3; }
	struct sockaddr_ll sl = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL), .sll_ifindex = (int)idx };
	if (bind(fd, (struct sockaddr *)&sl, sizeof sl)) { fprintf(stderr, "ERR\tbind: %s\n", strerror(errno)); return 3; }
	if (promisc) { struct packet_mreq mr = { .mr_ifindex = (int)idx, .mr_type = PACKET_MR_PROMISC }; if (setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr, sizeof mr)) fprintf(stderr, "ERR\tpromisc: %s\n", strerror(errno)); }
	int link = 1; { char ty[16]; if (!rd_sys(ifn, "type", ty, sizeof ty)) { int t = atoi(ty); link = t == 1 || t == 772 ? 1 : t == 65534 ? 101 : t == 803 ? 127 : 1; } }
	drop_privs();                                   /* 之後只讀環形緩衝與寫標準輸出，不再需要任何權限 */
	{ char st[256] = ""; FILE *f = fopen("/proc/self/status", "r"); if (f) { char l[256]; while (fgets(l, sizeof l, f)) if (!strncmp(l, "CapEff:", 7)) snprintf(st, sizeof st, "%s", l + 8); fclose(f); st[strcspn(st, "\r\n")] = 0; } fprintf(stderr, "START\t%s\t%s\tcapeff=%s\n", ifn, promisc ? "promisc" : "normal", st); }
	uint8_t *ob = malloc(2 << 20); size_t on = 0;
	put32(ob, 0xa1b23c4d); ob[4] = 2; ob[5] = 0; ob[6] = 4; ob[7] = 0; put32(ob + 8, 0); put32(ob + 12, 0); put32(ob + 16, (uint32_t)snaplen); put32(ob + 20, (uint32_t)link); on = 24;
	unsigned bi = 0; unsigned long long npk = 0, nby = 0, drops = 0, pkts_k = 0;
	long t0 = now_ms(), stat_t = t0 + 1000;
	while (!quit) {
		struct tpacket_block_desc *bd = (struct tpacket_block_desc *)(ring + (size_t)bi * rq.tp_block_size);
		if (!(__atomic_load_n(&bd->hdr.bh1.block_status, __ATOMIC_ACQUIRE) & TP_STATUS_USER)) {
			if (on) { if (wr_all(1, ob, on)) break; on = 0; }
			struct pollfd p = { fd, POLLIN | POLLERR, 0 };
			poll(&p, 1, 100);
			long t = now_ms();
			if (t >= stat_t) {
				struct tpacket_stats_v3 st; socklen_t sl2 = sizeof st;
				if (!getsockopt(fd, SOL_PACKET, PACKET_STATISTICS, &st, &sl2)) { pkts_k += st.tp_packets; drops += st.tp_drops; }
				fprintf(stderr, "STAT\t%llu\t%llu\t%llu\t%llu\n", npk, nby, drops, pkts_k); fflush(stderr); stat_t = t + 1000;
			}
			if (maxsec && t - t0 >= maxsec * 1000L) break;
			continue;
		}
		struct tpacket3_hdr *h = (struct tpacket3_hdr *)((uint8_t *)bd + bd->hdr.bh1.offset_to_first_pkt);
		for (unsigned k = 0; k < bd->hdr.bh1.num_pkts; k++) {
			uint8_t *data = (uint8_t *)h + h->tp_mac; uint32_t cl = h->tp_snaplen, ln = h->tp_len;
			if (cl > (uint32_t)snaplen) cl = (uint32_t)snaplen;
			int vlan = (h->tp_status & TP_STATUS_VLAN_VALID) && cl >= 12;
			uint32_t add = vlan ? 4 : 0;
			if (on + 16 + cl + add > (2u << 20) - 16) { if (wr_all(1, ob, on)) { quit = 1; break; } on = 0; }
			put32(ob + on, h->tp_sec); put32(ob + on + 4, h->tp_nsec); put32(ob + on + 8, cl + add); put32(ob + on + 12, ln + add); on += 16;
			if (vlan) {
				memcpy(ob + on, data, 12); uint16_t tpid = (h->tp_status & TP_STATUS_VLAN_TPID_VALID) ? h->hv1.tp_vlan_tpid : 0x8100, tci = (uint16_t)h->hv1.tp_vlan_tci;
				ob[on + 12] = (uint8_t)(tpid >> 8); ob[on + 13] = (uint8_t)tpid; ob[on + 14] = (uint8_t)(tci >> 8); ob[on + 15] = (uint8_t)tci;
				memcpy(ob + on + 16, data + 12, cl - 12); on += cl + 4;
			} else { memcpy(ob + on, data, cl); on += cl; }
			npk++; nby += ln;
			h = (struct tpacket3_hdr *)((uint8_t *)h + h->tp_next_offset);
			if ((maxpk && (long long)npk >= maxpk) || (maxby && (long long)nby >= maxby)) { quit = 1; break; }
		}
		__atomic_store_n(&bd->hdr.bh1.block_status, TP_STATUS_KERNEL, __ATOMIC_RELEASE);
		bi = (bi + 1) % rq.tp_block_nr;
	}
	if (on) wr_all(1, ob, on);
	{ struct tpacket_stats_v3 st; socklen_t sl2 = sizeof st; if (!getsockopt(fd, SOL_PACKET, PACKET_STATISTICS, &st, &sl2)) { pkts_k += st.tp_packets; drops += st.tp_drops; } }
	fprintf(stderr, "END\t%llu\t%llu\t%llu\t%llu\n", npk, nby, drops, pkts_k);
	return 0;
}

int main(int argc, char **argv)
{
	signal(SIGINT, on_sig); signal(SIGTERM, on_sig); signal(SIGPIPE, SIG_IGN);
	if (argc < 2) { fprintf(stderr, "usage: pomelo-packets-helper list-ifaces | check | capture IFACE [options]\n"); return 64; }
	const char *cmd = argv[1];
	if (!strcmp(cmd, "list-ifaces") && argc == 2) return do_list();
	if (!strcmp(cmd, "check") && argc == 2) { int fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ARP)); if (fd < 0) return 3; close(fd); return 0; }
	if (!strcmp(cmd, "capture") && argc >= 3) {
		const char *ifn = argv[2];
		if (!pk_name_ok(ifn)) { fprintf(stderr, "ERR\tbad interface name\n"); return 64; }
		int snap = 262144, promisc = 0; const char *filt = ""; long long cnt = 0, by = 0; long sec = 0;
		for (int i = 3; i < argc; i++) {
			const char *a = argv[i];
			if (!strcmp(a, "--promisc")) promisc = 1;
			else if (i + 1 < argc && !strcmp(a, "--snaplen")) { snap = atoi(argv[++i]); if (snap < 64 || snap > 262144) { fprintf(stderr, "ERR\tsnaplen out of range\n"); return 64; } }
			else if (i + 1 < argc && !strcmp(a, "--filter")) { filt = argv[++i]; if (strlen(filt) > 500) { fprintf(stderr, "ERR\tfilter too long\n"); return 64; } }
			else if (i + 1 < argc && !strcmp(a, "--count")) { cnt = atoll(argv[++i]); if (cnt < 0 || cnt > 4000000000LL) return 64; }
			else if (i + 1 < argc && !strcmp(a, "--bytes")) { by = atoll(argv[++i]); if (by < 0) return 64; }
			else if (i + 1 < argc && !strcmp(a, "--seconds")) { sec = atol(argv[++i]); if (sec < 0 || sec > 86400L * 7) return 64; }
			else { fprintf(stderr, "ERR\tunknown option\n"); return 64; }
		}
		return do_capture(ifn, snap, promisc, filt, cnt, by, sec);
	}
	fprintf(stderr, "ERR\tunknown subcommand\n");
	return 64;
}
