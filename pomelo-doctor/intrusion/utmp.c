/* SPDX-License-Identifier: GPL-3.0-or-later */
/* utmp.c — 自己解析 utmp／wtmp／btmp 二進位檔（登入記錄，last、lastb 的來源），不呼叫外部指令
 *
 * glibc 的 struct utmp 在 x86_64、aarch64、i386、armhf 上都是 384 位元組：glibc 為了讓 32 位元與 64 位元共用同一種檔案格式，
 * 在所有架構上都把 ut_tv 定義成兩個 int32（秒、微秒），所以欄位偏移一樣；真正會不同的只有「位元組序」（s390x、大端的 ppc64 是大端）。
 * 這裡支援小端與大端，用內容的合理性（類型 0～9、時間在 2100 年之前）自動判斷；位址欄位在檔案裡本來就是網路序，不受影響。
 *
 * 結構（384 位元組）：
 *   0 short ut_type（補齊到 4）   4 int32 ut_pid        8 char ut_line[32]     40 char ut_id[4]
 *   44 char ut_user[32]           76 char ut_host[256]   332 exit_status(2×short)
 *   336 int32 ut_session          340 int32 tv_sec       344 int32 tv_usec      348 int32 ut_addr_v6[4]    364 unused[20]
 * 抗畸形：長度不是 384 的倍數時只處理完整的筆；類型或時間不合理的筆跳過；字串一律限制在欄位內並把不可印字元換成「?」。 */
#include "intr.h"
#include <arpa/inet.h>
#include <ctype.h>

#define UT_SZ 384

static uint32_t rd32(const unsigned char *p, int be) { return be ? (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3] : (uint32_t)p[3] << 24 | p[2] << 16 | p[1] << 8 | p[0]; }
static uint16_t rd16(const unsigned char *p, int be) { return be ? (uint16_t)(p[0] << 8 | p[1]) : (uint16_t)(p[1] << 8 | p[0]); }

static void cpstr(char *out, size_t n, const unsigned char *p, size_t max)
{
	size_t k = 0;
	for (; k < max && p[k] && k + 1 < n; k++) out[k] = isprint(p[k]) || p[k] >= 0x80 ? (char)p[k] : '?';
	out[k] = 0;
}

static int plausible(const unsigned char *p, int be)
{
	unsigned type = rd16(p, be);
	if (type > 9) return 0;
	uint32_t t = rd32(p + 340, be);
	if (t > 4102444800u) return 0;   /* 2100 年 */
	return 1;
}

int intr_utmp_detect(const unsigned char *buf, size_t len)
{
	if (len < UT_SZ) return 0;
	size_t n = len / UT_SZ;
	if (n > 16) n = 16;
	int le = 0, be = 0;
	for (size_t i = 0; i < n; i++) { if (plausible(buf + i * UT_SZ, 0)) le++; if (plausible(buf + i * UT_SZ, 1)) be++; }
	if (!le && !be) return 0;
	return le >= be ? 1 : 3;
}

int intr_utmp_parse(const unsigned char *buf, size_t len, int layout, intr_utmp_cb cb, void *ud)
{
	if (layout == 0) layout = intr_utmp_detect(buf, len);
	if (!layout) return 0;
	int be = layout == 3, n = 0;
	for (size_t off = 0; off + UT_SZ <= len; off += UT_SZ) {
		const unsigned char *p = buf + off;
		if (!plausible(p, be)) continue;
		IUtmp u;
		memset(&u, 0, sizeof u);
		u.type = rd16(p, be);
		u.pid = (int)rd32(p + 4, be);
		cpstr(u.line, sizeof u.line, p + 8, 32);
		cpstr(u.id, sizeof u.id, p + 40, 4);
		cpstr(u.user, sizeof u.user, p + 44, 32);
		cpstr(u.host, sizeof u.host, p + 76, 256);
		u.ts = (time_t)rd32(p + 340, be);
		uint32_t a0 = rd32(p + 348, be), a1 = rd32(p + 352, be), a2 = rd32(p + 356, be), a3 = rd32(p + 360, be);
		if (a1 == 0 && a2 == 0 && a3 == 0) {
			if (a0) { struct in_addr ia; memcpy(&ia, p + 348, 4); inet_ntop(AF_INET, &ia, u.addr, sizeof u.addr); }
		} else {
			unsigned char b[16];
			memcpy(b, p + 348, 16);
			inet_ntop(AF_INET6, b, u.addr, sizeof u.addr);
		}
		n++;
		if (cb && cb(&u, ud)) break;
	}
	return n;
}
