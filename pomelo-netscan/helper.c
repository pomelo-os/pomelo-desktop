/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-netscan-helper — 特權輔助程式：只做 ARP 探測、被動收 LLDP／CDP、DHCP Discover（只聽 Offer）、被動封包監聽
 *
 * 為什麼獨立成一個小程式：raw socket 需要 CAP_NET_RAW，不要讓整個圖形介面以 root 執行。這個程式
 *   - 只有幾個固定的子命令，不執行外部指令，不接受檔案路徑；
 *   - 開好 socket 之後立刻放棄所有權限（若是 root 經 pkexec 啟動，就改回呼叫者的 uid，並清空 capability）；
 *   - 只對私有位址送封包：ARP 範圍必須在網卡自己的網段內；ARP 只送 who-has（探測，不宣告、不回應別人的請求）；
 *   - 不送 ARP reply、不偽造來源位址、不注入任何其他封包；DHCP 只送 Discover，不送 Request；
 * 輸出一行一筆事件，tab 分隔，給 pomelo-netscan 讀。
 *
 *   helper arp    IFACE CIDR [每秒封包數≤200]
 *   helper listen IFACE 秒            LLDP／CDP
 *   helper dhcp   IFACE 秒            偵測 DHCP 伺服器（rogue DHCP）
 *   helper watch  IFACE 秒 [promisc] [own_ip]   被動封包監聽與異常偵測（秒 = 0 表示持續）
 */
#define _GNU_SOURCE
#include "ns.h"
#include "pkt.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <pwd.h>
#include <grp.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <net/ethernet.h>
#include <linux/if_packet.h>
#include <linux/filter.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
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
		if (uid > 0) { struct passwd *pw = getpwuid(uid); if (pw) { setgroups(0, NULL); if (setgid(pw->pw_gid)) _exit(2); } if (setuid(uid)) { fprintf(stderr, "ERR\t無法降權\n"); _exit(2); } }
	}
	prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
	struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct d[2];
	memset(d, 0, sizeof d);
	syscall(SYS_capset, &h, d);
}

static int ifinfo(const char *name, int *idx, uint8_t *mac, uint32_t *ip, uint32_t *mask)
{
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct ifreq ifr;
	if (s < 0) return -1;
	memset(&ifr, 0, sizeof ifr);
	snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", name);
	if (ioctl(s, SIOCGIFINDEX, &ifr)) { close(s); return -1; }
	*idx = ifr.ifr_ifindex;
	if (ioctl(s, SIOCGIFHWADDR, &ifr)) { close(s); return -1; }
	memcpy(mac, ifr.ifr_hwaddr.sa_data, 6);
	*ip = 0; *mask = 0;
	if (ioctl(s, SIOCGIFADDR, &ifr) == 0) *ip = ntohl(((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr);
	if (ioctl(s, SIOCGIFNETMASK, &ifr) == 0) *mask = ntohl(((struct sockaddr_in *)&ifr.ifr_netmask)->sin_addr.s_addr);
	close(s);
	return 0;
}
static int pkt_sock(int idx, int proto)
{
	int fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons((uint16_t)proto));
	if (fd < 0) return -1;
	struct sockaddr_ll sl = { .sll_family = AF_PACKET, .sll_protocol = htons((uint16_t)proto), .sll_ifindex = idx };
	if (bind(fd, (struct sockaddr *)&sl, sizeof sl)) { close(fd); return -1; }
	return fd;
}
static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000L; }
static double wall(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* ---------------------------------------------------------------- ARP 探測（RFC 5227 風格的 who-has；不宣告） */
static int do_arp(const char *ifn, const char *cidr, int rate)
{
	int idx; uint8_t mac[6]; uint32_t ip, mask;
	if (ifinfo(ifn, &idx, mac, &ip, &mask) || !ip) { fprintf(stderr, "ERR\t網卡無法使用\n"); return 2; }
	NsCidr r;
	if (ns_range_parse(cidr, &r) || ns_range_check(&r) == NS_R_PUBLIC || ns_range_check(&r) == NS_R_BAD) { fprintf(stderr, "ERR\t範圍不合法或不是私有位址\n"); return 2; }
	uint32_t m = r.prefix ? ~(0xffffffffu >> r.prefix) : 0;
	if ((r.base & mask) != (ip & mask) || (m & mask) != mask) { fprintf(stderr, "ERR\t範圍必須在網卡自己的網段內（ARP 只能探測同一個廣播網域）\n"); return 2; }
	if (r.prefix < 22) { fprintf(stderr, "ERR\t範圍過大\n"); return 2; }
	int fd = pkt_sock(idx, ETH_P_ARP);
	if (fd < 0) { fprintf(stderr, "ERR\t沒有 CAP_NET_RAW 權限：%s\n", strerror(errno)); return 3; }
	drop_privs();
	if (rate < 1) rate = 50;
	if (rate > 200) rate = 200;
	struct sockaddr_ll sl = { .sll_family = AF_PACKET, .sll_ifindex = idx, .sll_halen = 6, .sll_protocol = htons(ETH_P_ARP) };
	memset(sl.sll_addr, 0xff, 6);
	uint32_t first = r.base, last = r.base | ~m;
	long next = now_ms(), end = 0;
	uint32_t cur = first;
	uint8_t buf[128];
	while (!quit) {
		long t = now_ms();
		if (cur <= last && cur >= first && t >= next) {
			if (cur != ip && (r.prefix >= 31 || (cur != first && cur != last))) {            /* 不探測網路位址與廣播位址 */
				uint8_t f[42];
				memset(f, 0xff, 6); memcpy(f + 6, mac, 6); f[12] = 0x08; f[13] = 0x06;
				f[14] = 0; f[15] = 1; f[16] = 8; f[17] = 0; f[18] = 6; f[19] = 4; f[20] = 0; f[21] = 1;   /* who-has */
				memcpy(f + 22, mac, 6);
				for (int i = 0; i < 4; i++) f[28 + i] = (uint8_t)(ip >> (24 - 8 * i));
				memset(f + 32, 0, 6);
				for (int i = 0; i < 4; i++) f[38 + i] = (uint8_t)(cur >> (24 - 8 * i));
				sendto(fd, f, sizeof f, 0, (struct sockaddr *)&sl, sizeof sl);
			}
			cur++;
			next = t + 1000 / rate;
			if (cur > last || cur == 0) end = t + 1800;
		}
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, 5) > 0) {
			ssize_t n = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
			if (n >= 42 && buf[12] == 8 && buf[13] == 6 && buf[20] == 0 && buf[21] == 2) {      /* reply */
				char ms[18]; ns_mac_str(buf + 22, ms);
				printf("ARP\t%u.%u.%u.%u\t%s\n", buf[28], buf[29], buf[30], buf[31], ms);
				fflush(stdout);
			}
		}
		if (end && now_ms() > end) break;
	}
	return 0;
}

/* ---------------------------------------------------------------- LLDP／CDP */
static int do_listen(const char *ifn, int secs)
{
	int idx; uint8_t mac[6]; uint32_t ip, mask;
	if (ifinfo(ifn, &idx, mac, &ip, &mask)) { fprintf(stderr, "ERR\t網卡無法使用\n"); return 2; }
	int fd = pkt_sock(idx, ETH_P_ALL);
	if (fd < 0) { fprintf(stderr, "ERR\t沒有 CAP_NET_RAW 權限：%s\n", strerror(errno)); return 3; }
	/* 核心端過濾：只留 EtherType 0x88CC 或目的位址 01:00:0c:cc:cc:cc */
	struct sock_filter prog[] = {
		BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 12), BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x88cc, 4, 0),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 0), BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x01000ccc, 0, 3),
		BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 4), BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0xcccc, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, 2048), BPF_STMT(BPF_RET | BPF_K, 0) };
	struct sock_fprog fp = { sizeof prog / sizeof prog[0], prog };
	setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &fp, sizeof fp);
	/* 讓網卡接收這兩個多播位址（只是接收，不送出任何東西） */
	static const uint8_t addrs[2][6] = { { 0x01, 0x80, 0xc2, 0x00, 0x00, 0x0e }, { 0x01, 0x00, 0x0c, 0xcc, 0xcc, 0xcc } };
	for (int i = 0; i < 2; i++) {
		struct packet_mreq mr = { .mr_ifindex = idx, .mr_type = PACKET_MR_MULTICAST, .mr_alen = 6 };
		memcpy(mr.mr_address, addrs[i], 6);
		setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr, sizeof mr);
	}
	drop_privs();
	long end = secs > 0 ? now_ms() + secs * 1000L : 0;
	uint8_t buf[2048];
	while (!quit && (!end || now_ms() < end)) {
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, 500) <= 0) continue;
		ssize_t n = recv(fd, buf, sizeof buf, 0);
		if (n < 20) continue;
		NsLldp l;
		int ok = lldp_decode(buf, (size_t)n, &l) == 0 || cdp_decode(buf, (size_t)n, &l) == 0;
		if (!ok) continue;
		char ms[18];
		ns_mac_str(l.src, ms);
		printf("%s\t%s\t%s\t%s\t%s\t%s\t%s\t%d\t%d\t%s\n", l.kind == 1 ? "LLDP" : "CDP", ms, l.sysname, l.portid, l.portdesc, l.mgmt, l.sysdesc, l.vlan, l.caps, l.model);
		fflush(stdout);
	}
	return 0;
}

/* ---------------------------------------------------------------- DHCP Discover（只聽 Offer） */
static int do_dhcp(const char *ifn, int secs)
{
	int idx; uint8_t mac[6]; uint32_t ip, mask;
	if (ifinfo(ifn, &idx, mac, &ip, &mask)) { fprintf(stderr, "ERR\t網卡無法使用\n"); return 2; }
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
	setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, ifn, (socklen_t)strlen(ifn));
	struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(68) };
	if (bind(fd, (struct sockaddr *)&me, sizeof me)) { fprintf(stderr, "ERR\t無法綁定 UDP 68（需要 CAP_NET_BIND_SERVICE 或 root，或本機已有 DHCP 用戶端占用）：%s\n", strerror(errno)); return 3; }
	drop_privs();
	uint8_t p[300];
	memset(p, 0, sizeof p);
	p[0] = 1; p[1] = 1; p[2] = 6;
	uint32_t xid = 0x504e5331u ^ (uint32_t)getpid();
	p[4] = (uint8_t)(xid >> 24); p[5] = (uint8_t)(xid >> 16); p[6] = (uint8_t)(xid >> 8); p[7] = (uint8_t)xid;
	p[10] = 0x80;                      /* broadcast flag */
	memcpy(p + 28, mac, 6);
	p[236] = 99; p[237] = 130; p[238] = 83; p[239] = 99;
	int k = 240;
	p[k++] = 53; p[k++] = 1; p[k++] = 1;                     /* Discover */
	p[k++] = 55; p[k++] = 4; p[k++] = 1; p[k++] = 3; p[k++] = 6; p[k++] = 51;
	p[k++] = 60; p[k++] = 12; memcpy(p + k, "pomelo-scan ", 12); k += 12;
	p[k++] = 255;
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(67), .sin_addr.s_addr = htonl(0xffffffffu) };
	sendto(fd, p, (size_t)k + 8 > 300 ? 300 : 300, 0, (struct sockaddr *)&to, sizeof to);
	long end = now_ms() + secs * 1000L;
	while (!quit && now_ms() < end) {
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, 200) <= 0) continue;
		uint8_t r[1500];
		struct sockaddr_in from; socklen_t fl = sizeof from;
		ssize_t n = recvfrom(fd, r, sizeof r, 0, (struct sockaddr *)&from, &fl);
		if (n < 240 || r[0] != 2 || memcmp(r + 4, p + 4, 4) || r[236] != 99) continue;
		uint32_t mk = 0, rt = 0, dns = 0, lease = 0, sid = 0;
		int mt = 0;
		for (int i = 240; i + 1 < n;) {
			if (r[i] == 255) break;
			if (r[i] == 0) { i++; continue; }
			int l = r[i + 1];
			if (i + 2 + l > n) break;
			uint32_t v4 = l >= 4 ? (uint32_t)r[i + 2] << 24 | r[i + 3] << 16 | r[i + 4] << 8 | r[i + 5] : 0;
			if (r[i] == 53) mt = r[i + 2]; else if (r[i] == 1) mk = v4; else if (r[i] == 3) rt = v4; else if (r[i] == 6) dns = v4; else if (r[i] == 51) lease = v4; else if (r[i] == 54) sid = v4;
			i += 2 + l;
		}
		if (mt != 2) continue;
		char mc[18];
		ns_mac_str(r + 6 + 0 * 6, mc);
		uint32_t y = (uint32_t)r[16] << 24 | r[17] << 16 | r[18] << 8 | r[19];
		if (!sid) sid = ntohl(from.sin_addr.s_addr);
		printf("DHCPOFFER\t%u.%u.%u.%u\t%u.%u.%u.%u\t%u.%u.%u.%u\t%u.%u.%u.%u\t%u.%u.%u.%u\t%u\n",
		       sid >> 24, (sid >> 16) & 255, (sid >> 8) & 255, sid & 255, y >> 24, (y >> 16) & 255, (y >> 8) & 255, y & 255,
		       mk >> 24, (mk >> 16) & 255, (mk >> 8) & 255, mk & 255, rt >> 24, (rt >> 16) & 255, (rt >> 8) & 255, rt & 255,
		       dns >> 24, (dns >> 16) & 255, (dns >> 8) & 255, dns & 255, lease);
		fflush(stdout);
	}
	return 0;
}

/* ---------------------------------------------------------------- 被動封包監聽 */
static void on_evt(void *u, const PktEvt *e)
{
	(void)u;
	char d[220];
	snprintf(d, sizeof d, "%s", e->detail);
	for (char *c = d; *c; c++) if (*c == '\t' || *c == '\n') *c = ' ';
	printf("EVT\t%ld\t%s\t%d\t%s\t%s\t%d\t%s\n", (long)e->ts, e->rule, e->sev, e->src, e->dst, e->count, d);
	fflush(stdout);
}
static int do_watch(const char *ifn, int secs, int promisc, uint32_t own_ip_arg)
{
	int idx; uint8_t mac[6]; uint32_t ip, mask;
	if (ifinfo(ifn, &idx, mac, &ip, &mask)) { fprintf(stderr, "ERR\t網卡無法使用\n"); return 2; }
	int fd = pkt_sock(idx, ETH_P_ALL);
	if (fd < 0) { fprintf(stderr, "ERR\t沒有 CAP_NET_RAW 權限：%s\n", strerror(errno)); return 3; }
	if (promisc) {
		struct packet_mreq mr = { .mr_ifindex = idx, .mr_type = PACKET_MR_PROMISC };
		setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr, sizeof mr);
	}
	int rb = 4 << 20, one = 1;
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rb, sizeof rb);
	setsockopt(fd, SOL_PACKET, PACKET_AUXDATA, &one, sizeof one);       /* 核心常把最外層 VLAN 標籤拿掉（網卡卸載）：靠 auxdata 知道有沒有被拿掉，才認得出雙層標籤（QinQ） */
	drop_privs();
	PktCfg c;
	pkt_cfg_default(&c);
	if (getenv("NS_WATCH_WINDOW")) c.window = atof(getenv("NS_WATCH_WINDOW")) > 1 ? atof(getenv("NS_WATCH_WINDOW")) : c.window;   /* 測試用：縮短統計視窗 */
	{ const char *g = getenv("POMELO_NETSCAN_GW"); uint32_t gi = 0;
	  if (g && !ns_ip_parse(g, &gi)) c.gw_ip = gi;
	  else { char *rt = ns_read_file("/proc/net/route", NULL); if (rt) { for (char *l = strtok(rt, "\n"); l; l = strtok(NULL, "\n")) { char ifn[32]; unsigned dst, gw; if (sscanf(l, "%31s %x %x", ifn, &dst, &gw) == 3 && dst == 0 && gw) { c.gw_ip = ((gw & 255) << 24) | (((gw >> 8) & 255) << 16) | (((gw >> 16) & 255) << 8) | (gw >> 24); break; } } free(rt); } } }
	c.own_ip = own_ip_arg ? own_ip_arg : ip;
	memcpy(c.own_mac, mac, 6);
	PktEng *e = pkt_eng_new(&c, on_evt, NULL);
	pkt_eng_ignore(e, c.own_ip);       /* 本機自己（本工具的探測）不算掃描來源 */
	printf("START\t%s\t%s\t%d\n", ifn, promisc ? "promisc" : "normal", c.max_pps);
	fflush(stdout);
	long end = secs > 0 ? now_ms() + secs * 1000L : 0, stat_t = now_ms() + 5000;
	uint64_t pk = 0, by = 0, skipped = 0, win_pk = 0;
	int skip_n = 1, sampling = 0, ctr = 0;
	long sec_t = now_ms();
	uint8_t buf[2048];
	while (!quit && (!end || now_ms() < end)) {
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, 500) > 0) {
			for (int burst = 0; burst < 256; burst++) {
				uint8_t cb[128];
				struct iovec iov = { buf, sizeof buf };
				struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb };
				ssize_t n = recvmsg(fd, &mh, MSG_DONTWAIT | MSG_TRUNC);
				if (n < 0) break;
				int stripped = 0;
				for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
					if (cm->cmsg_level == SOL_PACKET && cm->cmsg_type == PACKET_AUXDATA) { struct tpacket_auxdata *au = (struct tpacket_auxdata *)CMSG_DATA(cm); if (au->tp_status & TP_STATUS_VLAN_VALID) stripped = 1; }
				pk++; by += (uint64_t)n; win_pk++;
				if (skip_n > 1 && (++ctr % skip_n)) { skipped++; continue; }
				NsPkt p;
				if (pkt_decode(buf, (size_t)(n > (ssize_t)sizeof buf ? (ssize_t)sizeof buf : n), &p) == 0) { p.vlan_tags += stripped; pkt_eng_feed(e, &p, wall()); }
			}
		}
		long t = now_ms();
		pkt_eng_tick(e, wall());
		if (t - sec_t >= 1000) {            /* 每秒檢查一次：封包率過高就抽樣降級 */
			double pps = win_pk * 1000.0 / (double)(t - sec_t);
			int want = c.max_pps && pps > c.max_pps ? (int)(pps / c.max_pps) + 1 : 1;
			if (want != skip_n) { skip_n = want; sampling = want > 1; pkt_eng_set_mult(e, want); }
			win_pk = 0; sec_t = t;
		}
		if (t >= stat_t) {
			printf("STAT\t%ld\t%llu\t%llu\t%d\n", (long)wall(), (unsigned long long)pk, (unsigned long long)by, sampling ? skip_n : 0);
			fflush(stdout);
			stat_t = t + 5000;
		}
	}
	printf("END\t%llu\t%llu\t%llu\n", (unsigned long long)pk, (unsigned long long)by, (unsigned long long)skipped);
	pkt_eng_free(e);
	return 0;
}

int main(int argc, char **argv)
{
	signal(SIGINT, on_sig); signal(SIGTERM, on_sig); signal(SIGPIPE, SIG_IGN);
	if (argc < 3) { fprintf(stderr, "用法：pomelo-netscan-helper arp|listen|dhcp|watch 網卡 …\n"); return 64; }
	const char *cmd = argv[1], *ifn = argv[2];
	if (!strcmp(cmd, "check")) { int fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ARP)); if (fd < 0) return 3; close(fd); return 0; }
	if (strlen(ifn) >= IFNAMSIZ || strchr(ifn, '/')) return 64;
	if (!strcmp(cmd, "arp") && argc >= 4) return do_arp(ifn, argv[3], argc > 4 ? atoi(argv[4]) : 50);
	if (!strcmp(cmd, "listen") && argc >= 4) return do_listen(ifn, CLAMP_(atoi(argv[3]), 1, 3600));
	if (!strcmp(cmd, "dhcp") && argc >= 4) return do_dhcp(ifn, CLAMP_(atoi(argv[3]), 1, 30));
	if (!strcmp(cmd, "watch") && argc >= 4) {
		uint32_t oi = 0;
		if (argc > 5) ns_ip_parse(argv[5], &oi);
		return do_watch(ifn, CLAMP_(atoi(argv[3]), 0, 86400), argc > 4 && !strcmp(argv[4], "promisc"), oi);
	}
	fprintf(stderr, "ERR\t不認得的子命令\n");
	return 64;
}
