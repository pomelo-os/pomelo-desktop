/* SPDX-License-Identifier: GPL-3.0-or-later */
/* protect.c — 攻擊防護：只用自己的 POMELO_* 鏈（INPUT 最前面一條跳轉），可以一鍵移除乾淨
 *
 * 做法（核心內執行，不需要常駐行程）：
 *   POMELO_INPUT   主鏈：loopback 略過 → 白名單（ipset）放行 → 封鎖清單（ipset）丟棄 → 無效／畸形封包 → 反欺騙 →
 *                  已建立連線略過 → ICMP 限速 → SYN 洪水（hashlimit，每來源）→ 並行連線上限（connlimit）→
 *                  新連線速率 → 掃描／暴力連線偵測與自動封鎖（hashlimit 偵測、-j SET --add-set 加入有逾時的 ipset）
 *   POMELO_DROP    （可選）限速記錄再丟棄
 *   POMELO_BAN1/2/3 重犯加重：1 次＝基本時間、2 次＝×6、3 次以上＝×24（strike ipset 記住 7 天）
 * 限制（誠實）：沒有 ipset 時不產生自動封鎖（手動封鎖退回逐條規則）；hashlimit 的資料表有大小上限（攻擊者用大量
 * 偽造來源可以把它塞滿）；沒有 psd 模組，所以「掃描」用「每來源新連線速率」近似，分不出是不是不同埠；
 * 本機防火牆擋不住塞滿頻寬的洪水（需要上游處理）。 */
#include "fw.h"
#include <ctype.h>

void fw_protect_defaults(FwProtect *p, int level)
{
	memset(p, 0, sizeof *p);
	p->level = level;
	p->invalid = p->badflags = p->spoof_on = 1;
	p->syn_on = p->conn_on = p->icmp_on = p->ab_on = 1;
	p->exempt_private = 1;
	strcpy(p->ab_ports, "22");
	p->ab_escalate = 1;
	p->log_on = 1;
	switch (level) {
	case 0: p->syn_rate = 100; p->syn_burst = 200; p->conn_max = 200; p->icmp_rate = 20; p->ab_count = 10; p->ab_window = 60; p->ab_ban = 600; p->scan_on = 0; p->scan_rate = 200; break;
	case 2: p->syn_rate = 20; p->syn_burst = 40; p->conn_max = 30; p->icmp_rate = 2; p->ab_count = 4; p->ab_window = 60; p->ab_ban = 86400; p->scan_on = 1; p->scan_rate = 60; p->newrate_on = 1; p->newrate = 20; break;
	default: p->syn_rate = 50; p->syn_burst = 100; p->conn_max = 100; p->icmp_rate = 5; p->ab_count = 6; p->ab_window = 60; p->ab_ban = 3600; p->scan_on = 1; p->scan_rate = 120; p->level = 1; break;
	}
}
int fw_parse_duration(const char *s, long *secs)
{
	if (!s || !*s) return -1;
	if (!strcmp(s, "perm") || !strcmp(s, "permanent") || !strcmp(s, "0") || !strcmp(s, "永久")) { *secs = 0; return 0; }
	char *e; long v = strtol(s, &e, 10);
	if (e == s || v <= 0 || v > 3650L * 86400) return -1;
	long m = 1;
	if (!*e || !strcmp(e, "s")) m = 1; else if (!strcmp(e, "m")) m = 60; else if (!strcmp(e, "h")) m = 3600; else if (!strcmp(e, "d")) m = 86400; else return -1;
	if (v * m > 3650L * 86400) return -1;
	*secs = v * m;
	return 0;
}
void fw_fmt_duration(long s, char *o, size_t n)
{
	if (s <= 0) snprintf(o, n, "%s", _("永久"));
	else if (s % 86400 == 0) snprintf(o, n, "%ld %s", s / 86400, _("天"));
	else if (s % 3600 == 0) snprintf(o, n, "%ld %s", s / 3600, _("小時"));
	else if (s >= 120) snprintf(o, n, "%ld %s", s / 60, _("分鐘"));
	else snprintf(o, n, "%ld %s", s, _("秒"));
}
int fw_protect_validate(const FwProtect *p, char *err, size_t en)
{
#define E(m) do { snprintf(err, en, "%s", m); return -1; } while (0)
	char o[80];
	if (p->syn_rate < 1 || p->syn_rate > 100000 || p->syn_burst < 1 || p->syn_burst > 1000000) E(_("SYN 速率要在 1 到 100000 之間"));
	if (p->conn_max < 1 || p->conn_max > 1000000) E(_("連線數上限不合理"));
	if (p->icmp_rate < 0 || p->icmp_rate > 100000) E(_("ICMP 速率不合理"));
	if (p->conn_ports[0] && (fw_valid_port_spec(p->conn_ports, o, sizeof o, 0, NULL) || strcmp(o, p->conn_ports))) E(_("連線限制的埠格式不對"));
	if (p->ab_ports[0] && (fw_valid_port_spec(p->ab_ports, o, sizeof o, 0, NULL) || strcmp(o, p->ab_ports))) E(_("自動封鎖的埠格式不對"));
	if (p->ab_count < 2 || p->ab_count > 1000 || p->ab_window < 5 || p->ab_window > 86400) E(_("自動封鎖：次數 2–1000、時間 5–86400 秒"));
	if (p->ab_ban < 0 || p->ab_ban > 3650L * 86400) E(_("封鎖時間不合理"));
	if (p->scan_rate < 5 || p->scan_rate > 100000) E(_("掃描偵測：每分鐘 5–100000 次"));
	if (p->newrate_on && (p->newrate < 1 || p->newrate > 100000)) E(_("新連線速率不合理"));
	return 0;
#undef E
}

/* hashlimit 速率：N 次／W 秒 → 每分鐘（或每小時、每天）上限 */
static void rate_str(int n, int w, char *o, size_t sz)
{
	long per_min = ((long)n * 60 + w - 1) / w;
	if (w <= 60 || per_min >= 1) { if (per_min < 1) per_min = 1; snprintf(o, sz, "%ld/min", per_min); return; }
	long per_hour = ((long)n * 3600 + w - 1) / w;
	snprintf(o, sz, "%ld/hour", per_hour < 1 ? 1 : per_hour);
}
static void hl(Sb *s, const char *name, const char *rate, int burst, int v6, int expire_ms)
{
	sb_printf(s, "-m hashlimit --hashlimit-name %s --hashlimit-mode srcip --hashlimit-srcmask %d --hashlimit-above %s --hashlimit-burst %d --hashlimit-htable-max 32768 --hashlimit-htable-expire %d ", name, v6 ? 128 : 32, rate, burst, expire_ms);
}
static const char *const priv4[] = { "10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "169.254.0.0/16", "127.0.0.0/8" };
static const char *const priv6[] = { "fe80::/10", "fc00::/7", "::1/128" };

int fw_protect_restore_text(const FwProtect *p, int v6, int use_ipset, const char *const *allow, int nallow, Sb *o)
{
	(void)allow; (void)nallow;
	const char *x = v6 ? "6" : "4";
	char rate[40];
	sb_add(o, "*filter\n");
	const char *chains[] = { "POMELO_INPUT", "POMELO_DROP", "POMELO_BAN1", "POMELO_BAN2", "POMELO_BAN3", "POMELO_BANS" };
	for (size_t i = 0; i < LEN_(chains); i++) sb_printf(o, ":%s - [0:0]\n-F %s\n", chains[i], chains[i]);
	/* 丟棄：可選限速記錄 */
	if (p->log_on) sb_add(o, "-A POMELO_DROP -m limit --limit 6/min --limit-burst 10 -j LOG --log-prefix \"POMELO-DROP \"\n");
	sb_add(o, "-A POMELO_DROP -j DROP\n");
	/* 重犯加重 */
	if (use_ipset && p->ab_on) {
		long t1 = p->ab_ban, t2 = t1 ? t1 * 6 : 0, t3 = t1 ? t1 * 24 : 0;
		long cap = 30L * 86400;
		if (t2 > cap) t2 = cap;
		if (t3 > cap) t3 = cap;
		long ts[3] = { t1, t2, t3 };
		for (int i = 0; i < 3; i++) {
			if (!p->ab_escalate && i > 0) { ts[i] = ts[0]; }
			if (p->ab_escalate && i < 2 && t1) sb_printf(o, "-A POMELO_BAN%d -j SET --add-set pomelo_strike%d_%s src --exist --timeout 604800\n", i + 1, i + 1, x);
			if (ts[i]) sb_printf(o, "-A POMELO_BAN%d -j SET --add-set pomelo_ban%s src --exist --timeout %ld\n", i + 1, x, ts[i]);
			else sb_printf(o, "-A POMELO_BAN%d -j SET --add-set pomelo_ban%s src --exist\n", i + 1, x);
			sb_printf(o, "-A POMELO_BAN%d -j POMELO_DROP\n", i + 1);
		}
		if (p->scan_on) {
			long ts2 = p->ab_ban ? p->ab_ban : 0;
			if (ts2) sb_printf(o, "-A POMELO_BANS -j SET --add-set pomelo_scan%s src --exist --timeout %ld\n", x, ts2);
			else sb_printf(o, "-A POMELO_BANS -j SET --add-set pomelo_scan%s src --exist\n", x);
			sb_add(o, "-A POMELO_BANS -j POMELO_DROP\n");
		}
	}
	/* 主鏈 */
	sb_add(o, "-A POMELO_INPUT -i lo -j RETURN\n");
	if (use_ipset) {
		sb_printf(o, "-A POMELO_INPUT -m set --match-set pomelo_allow%s src -j ACCEPT\n", x);
		sb_printf(o, "-A POMELO_INPUT -m set --match-set pomelo_ban%s src -j DROP\n", x);
		sb_printf(o, "-A POMELO_INPUT -m set --match-set pomelo_scan%s src -j DROP\n", x);
	}
	if (p->invalid) sb_add(o, "-A POMELO_INPUT -m conntrack --ctstate INVALID -j POMELO_DROP\n");
	if (p->badflags) {
		static const char *const f[][2] = { { "FIN,SYN,RST,PSH,ACK,URG", "NONE" }, { "FIN,SYN", "FIN,SYN" }, { "SYN,RST", "SYN,RST" }, { "FIN,RST", "FIN,RST" },
			{ "FIN,ACK", "FIN" }, { "ACK,PSH", "PSH" }, { "ACK,URG", "URG" }, { "FIN,SYN,RST,PSH,ACK,URG", "FIN,SYN,RST,PSH,ACK,URG" }, { "FIN,SYN,RST,PSH,ACK,URG", "FIN,PSH,URG" } };
		for (size_t i = 0; i < LEN_(f); i++) sb_printf(o, "-A POMELO_INPUT -p tcp -m tcp --tcp-flags %s %s -j POMELO_DROP\n", f[i][0], f[i][1]);
	}
	if (p->spoof_on) {
		if (!v6) sb_add(o, "-A POMELO_INPUT ! -i lo -s 127.0.0.0/8 -j POMELO_DROP\n-A POMELO_INPUT -s 0.0.0.0/8 -j POMELO_DROP\n-A POMELO_INPUT -s 224.0.0.0/4 -j POMELO_DROP\n-A POMELO_INPUT -s 240.0.0.0/4 -j POMELO_DROP\n");
		else sb_add(o, "-A POMELO_INPUT ! -i lo -s ::1/128 -j POMELO_DROP\n-A POMELO_INPUT -s ff00::/8 -j POMELO_DROP\n");
		sb_add(o, "-A POMELO_INPUT ! -i lo -m addrtype --src-type LOCAL -j POMELO_DROP\n");
	}
	sb_add(o, "-A POMELO_INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j RETURN\n");
	if (p->icmp_on && p->icmp_rate > 0) {
		const char *pr = v6 ? "-p ipv6-icmp -m icmp6 --icmpv6-type echo-request" : "-p icmp -m icmp --icmp-type echo-request";
		sb_printf(o, "-A POMELO_INPUT %s -m limit --limit %d/sec --limit-burst %d -j RETURN\n", pr, p->icmp_rate, p->icmp_rate * 2);
		sb_printf(o, "-A POMELO_INPUT %s -j POMELO_DROP\n", pr);
	}
	/* SYN 洪水（每來源） */
	if (p->syn_on) {
		snprintf(rate, sizeof rate, "%d/sec", p->syn_rate);
		sb_add(o, "-A POMELO_INPUT -p tcp -m tcp --syn "); hl(o, v6 ? "pomelo_syn6" : "pomelo_syn4", rate, p->syn_burst, v6, 10000); sb_add(o, "-j POMELO_DROP\n");
	}
	/* 並行連線上限 */
	if (p->conn_on) {
		sb_add(o, "-A POMELO_INPUT -p tcp ");
		if (p->conn_ports[0]) sb_printf(o, "-m multiport --dports %s ", p->conn_ports);
		sb_printf(o, "-m tcp --syn -m connlimit --connlimit-above %d --connlimit-mask %d --connlimit-saddr -j REJECT --reject-with tcp-reset\n", p->conn_max, v6 ? 128 : 32);
	}
	if (p->newrate_on) {
		snprintf(rate, sizeof rate, "%d/sec", p->newrate);
		sb_add(o, "-A POMELO_INPUT -m conntrack --ctstate NEW "); hl(o, v6 ? "pomelo_new6" : "pomelo_new4", rate, p->newrate * 2, v6, 10000); sb_add(o, "-j POMELO_DROP\n");
	}
	/* 自動封鎖（需要 ipset） */
	if (use_ipset && p->ab_on) {
		if (p->exempt_private) {
			if (!v6) for (size_t i = 0; i < LEN_(priv4); i++) sb_printf(o, "-A POMELO_INPUT -s %s -j RETURN\n", priv4[i]);
			else for (size_t i = 0; i < LEN_(priv6); i++) sb_printf(o, "-A POMELO_INPUT -s %s -j RETURN\n", priv6[i]);
		}
		rate_str(p->ab_count, p->ab_window, rate, sizeof rate);
		const char *pre = "-A POMELO_INPUT -p tcp ";
		char mp[100] = "";
		if (p->ab_ports[0]) snprintf(mp, sizeof mp, "-m multiport --dports %s ", p->ab_ports);
		if (p->ab_escalate && p->ab_ban) {
			sb_printf(o, "%s%s-m conntrack --ctstate NEW -m set --match-set pomelo_strike2_%s src ", pre, mp, x); hl(o, v6 ? "pomelo_ab3_6" : "pomelo_ab3_4", rate, p->ab_count, v6, 600000); sb_add(o, "-j POMELO_BAN3\n");
			sb_printf(o, "%s%s-m conntrack --ctstate NEW -m set --match-set pomelo_strike1_%s src ", pre, mp, x); hl(o, v6 ? "pomelo_ab2_6" : "pomelo_ab2_4", rate, p->ab_count, v6, 600000); sb_add(o, "-j POMELO_BAN2\n");
		}
		sb_printf(o, "%s%s-m conntrack --ctstate NEW ", pre, mp);
		if (p->ab_escalate && p->ab_ban) sb_printf(o, "-m set ! --match-set pomelo_strike1_%s src ", x);
		hl(o, v6 ? "pomelo_ab1_6" : "pomelo_ab1_4", rate, p->ab_count, v6, 600000); sb_add(o, "-j POMELO_BAN1\n");
		if (p->scan_on) {
			snprintf(rate, sizeof rate, "%d/min", p->scan_rate);
			sb_add(o, "-A POMELO_INPUT -p tcp -m tcp --syn "); hl(o, v6 ? "pomelo_scan6" : "pomelo_scan4", rate, p->scan_rate / 2 > 5 ? p->scan_rate / 2 : 5, v6, 600000); sb_add(o, "-j POMELO_BANS\n");
		}
	}
	sb_add(o, "COMMIT\n");
	return 0;
}
int fw_protect_describe(const FwProtect *p, Sb *o)
{
	char d[40];
	sb_printf(o, "%s\n", _("以下防護在核心內執行，不需要常駐程式；只作用在連入本機的封包。"));
	if (p->invalid) sb_printf(o, "- %s\n", _("丟棄無效封包（連線狀態不正常的封包）"));
	if (p->badflags) sb_printf(o, "- %s\n", _("丟棄畸形 TCP 封包（SYN+FIN、全部旗標、無旗標等掃描與攻擊用的組合）"));
	if (p->spoof_on) sb_printf(o, "- %s\n", _("反欺騙：丟棄不可能的來源位址（loopback、保留位址、自己的位址從外面進來）"));
	if (p->syn_on) sb_printf(o, "- %s %d %s（%s %d）\n", _("SYN 洪水：同一個 IP 每秒新連線超過"), p->syn_rate, _("次就丟棄"), _("容許瞬間"), p->syn_burst);
	if (p->icmp_on && p->icmp_rate) sb_printf(o, "- %s %d %s\n", _("ping 速率限制：每秒超過"), p->icmp_rate, _("個就丟棄"));
	if (p->conn_on) sb_printf(o, "- %s %d %s\n", _("同一個 IP 同時連線數超過"), p->conn_max, _("就拒絕新連線"));
	if (p->newrate_on) sb_printf(o, "- %s %d %s\n", _("同一個 IP 每秒新連線超過"), p->newrate, _("次就丟棄"));
	if (p->ab_on) { fw_fmt_duration(p->ab_ban, d, sizeof d); sb_printf(o, "- %s %s：%d %s %d %s %s%s\n", _("自動封鎖（埠"), p->ab_ports[0] ? p->ab_ports : _("所有 TCP"), p->ab_count, _("次新連線／"), p->ab_window, _("秒就封鎖"), d, p->ab_escalate ? _("，重犯加重 ×6、×24") : ""); }
	if (p->scan_on) sb_printf(o, "- %s %d %s\n", _("掃描／暴力連線：每分鐘新連線超過"), p->scan_rate, _("次就封鎖"));
	if (p->exempt_private) sb_printf(o, "- %s\n", _("私有網段與本機不會被自動封鎖（防誤傷）"));
	return 0;
}
