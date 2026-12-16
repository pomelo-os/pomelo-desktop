/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lldp.c — LLDP（IEEE 802.1AB，EtherType 0x88CC）與 CDP（01:00:0c:cc:cc:cc）框的解碼。純被動：只解析收到的廣播。 */
#include "ns.h"
#include <ctype.h>

static void put_text(char *dst, size_t n, const uint8_t *p, size_t l)
{
	size_t k = 0;
	for (size_t i = 0; i < l && k + 1 < n; i++) dst[k++] = (p[i] >= 32 && p[i] != 127) ? (char)p[i] : ' ';
	dst[k] = 0;
	ns_clean(dst);
}
static void put_hexmac(char *dst, size_t n, const uint8_t *p) { char m[18]; ns_mac_str(p, m); ns_cpy(dst, n, m); }

int lldp_decode(const uint8_t *f, size_t len, NsLldp *o)
{
	memset(o, 0, sizeof *o);
	if (len < 14 + 4 || f[12] != 0x88 || f[13] != 0xcc) return -1;
	memcpy(o->src, f + 6, 6);
	o->kind = 1; o->vlan = -1;
	const uint8_t *p = f + 14;
	size_t l = len - 14;
	int got = 0;
	while (l >= 2) {
		int type = p[0] >> 1, tl = ((p[0] & 1) << 8) | p[1];
		p += 2; l -= 2;
		if (type == 0) break;
		if ((size_t)tl > l) return got >= 3 ? 0 : -1;
		switch (type) {
		case 1:
			if (tl >= 2) {
				if (p[0] == 4 && tl == 7) put_hexmac(o->chassis, sizeof o->chassis, p + 1);
				else put_text(o->chassis, sizeof o->chassis, p + 1, (size_t)tl - 1);
				got |= 1;
			}
			break;
		case 2:
			if (tl >= 2) {
				if (p[0] == 3 && tl == 7) put_hexmac(o->portid, sizeof o->portid, p + 1);
				else put_text(o->portid, sizeof o->portid, p + 1, (size_t)tl - 1);
				got |= 2;
			}
			break;
		case 3: if (tl == 2) { o->ttl = p[0] << 8 | p[1]; got |= 4; } break;
		case 4: put_text(o->portdesc, sizeof o->portdesc, p, (size_t)tl); break;
		case 5: put_text(o->sysname, sizeof o->sysname, p, (size_t)tl); break;
		case 6: put_text(o->sysdesc, sizeof o->sysdesc, p, (size_t)tl); break;
		case 7: if (tl >= 4) o->caps = (p[2] << 8 | p[3]) ? (p[2] << 8 | p[3]) : (p[0] << 8 | p[1]); break;
		case 8:
			if (tl >= 7 && p[0] >= 2 && p[1] == 1 && p[0] == 5) snprintf(o->mgmt, sizeof o->mgmt, "%u.%u.%u.%u", p[2], p[3], p[4], p[5]);
			break;
		case 127:
			if (tl >= 6 && p[0] == 0x00 && p[1] == 0x80 && p[2] == 0xc2 && p[3] == 1) o->vlan = p[4] << 8 | p[5];
			break;
		}
		p += tl; l -= (size_t)tl;
	}
	return (got & 3) == 3 ? 0 : -1;
}

int cdp_decode(const uint8_t *f, size_t len, NsLldp *o)
{
	memset(o, 0, sizeof *o);
	/* 14 位元組乙太網路標頭（長度欄）＋ LLC/SNAP 8 位元組 ＋ CDP 4 位元組標頭 */
	if (len < 14 + 8 + 4) return -1;
	static const uint8_t cd[6] = { 0x01, 0x00, 0x0c, 0xcc, 0xcc, 0xcc };
	if (memcmp(f, cd, 6)) return -1;
	const uint8_t *s = f + 14;
	if (s[0] != 0xaa || s[1] != 0xaa || s[2] != 3 || s[3] || s[4] || s[5] != 0x0c || s[6] != 0x20 || s[7] != 0x00) return -1;
	memcpy(o->src, f + 6, 6);
	o->kind = 2; o->vlan = -1;
	o->ttl = s[9];
	const uint8_t *p = s + 12;
	size_t l = len - 14 - 12;
	int got = 0;
	while (l >= 4) {
		int type = p[0] << 8 | p[1], tl = p[2] << 8 | p[3];
		if (tl < 4 || (size_t)tl > l) break;
		const uint8_t *v = p + 4;
		size_t vl = (size_t)tl - 4;
		switch (type) {
		case 1: put_text(o->sysname, sizeof o->sysname, v, vl); got |= 1; break;
		case 2:
			if (vl >= 13 && v[3] == 1 && v[4] == 1 && v[5] == 0xcc && v[6] == 0 && v[7] == 4)
				snprintf(o->mgmt, sizeof o->mgmt, "%u.%u.%u.%u", v[8], v[9], v[10], v[11]);
			break;
		case 3: put_text(o->portid, sizeof o->portid, v, vl); got |= 2; break;
		case 4: if (vl >= 4) {   /* 轉成 LLDP 的位元：路由器 16、交換／橋接 4、主機 128、中繼器 2 */
				unsigned c = (unsigned)(v[0] << 24 | v[1] << 16 | v[2] << 8 | v[3]);
				o->caps = ((c & 1) ? 16 : 0) | ((c & 0x0e) ? 4 : 0) | ((c & 0x10) ? 128 : 0) | ((c & 0x40) ? 2 : 0);
			}
			break;
		case 5: put_text(o->sysdesc, sizeof o->sysdesc, v, vl); break;
		case 6: put_text(o->platform, sizeof o->platform, v, vl); ns_cpy(o->model, sizeof o->model, o->platform); break;
		case 10: if (vl >= 2) o->vlan = v[0] << 8 | v[1]; break;
		}
		p += tl; l -= (size_t)tl;
	}
	return got == 3 ? 0 : -1;
}

const char *lldp_caps_str(int caps, char *out, size_t n)
{
	/* LLDP：1 other 2 repeater 4 bridge 8 AP 16 router 32 phone 64 docsis 128 station */
	out[0] = 0;
	static const struct { int b; const char *s; } m[] = { { 2, "中繼器／集線器" }, { 4, "交換器" }, { 8, "無線基地台" }, { 16, "路由器" }, { 32, "電話" }, { 128, "工作站" } };
	for (size_t i = 0; i < LEN_(m); i++)
		if (caps & m[i].b) { if (out[0]) strncat(out, "、", n - strlen(out) - 1); strncat(out, _(m[i].s), n - strlen(out) - 1); }
	return out;
}
