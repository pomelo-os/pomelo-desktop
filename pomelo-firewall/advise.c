/* SPDX-License-Identifier: GPL-3.0-or-later */
/* advise.c — 資料驅動的風險建議
 *
 * 原則：只標有明確依據的風險；每則建議有「發生什麼、為什麼、怎麼做、可能的誤報」，可以「對這條不再提示」。
 * 高風險埠是一張資料表（改表就能增減），結構性的檢查（被遮蔽、預設政策…）是少數幾個函式。 */
#include "fw.h"
#include <arpa/inet.h>
#include <ctype.h>

/* ------------------------------------------------------------ 位址包含 */
static int cidr_parse(const char *s, uint8_t b[16], int *pre, int *v6)
{
	char t[64]; fw_cpy(t, sizeof t, s);
	char *sl = strchr(t, '/');
	if (sl) *sl++ = 0;
	if (fw_parse_ip(t, v6, b)) return -1;
	*pre = sl ? atoi(sl) : (*v6 ? 128 : 32);
	if (*pre < 0 || *pre > (*v6 ? 128 : 32)) return -1;
	return 0;
}
int fw_cidr_contains(const char *outer, const char *inner)
{
	uint8_t a[16], b[16]; int pa, pb, va, vb;
	if (cidr_parse(outer, a, &pa, &va) || cidr_parse(inner, b, &pb, &vb) || va != vb) return 0;
	if (pa > pb) return 0;
	for (int i = 0; i < pa; i++) if (((a[i / 8] ^ b[i / 8]) >> (7 - i % 8)) & 1) return 0;
	return 1;
}
static int cidr_prefix(const char *s) { uint8_t b[16]; int p, v; return cidr_parse(s, b, &p, &v) ? -1 : p; }

/* ------------------------------------------------------------ 高風險埠資料表 */
typedef struct { int lo, hi; int udp; int level; const char *name; const char *why; const char *how; } RiskPort;
static const RiskPort risk[] = {
	{ 23, 23, 0, FA_BAD, "Telnet", N_("Telnet 沒有加密，密碼會用明碼在網路上傳送。"), N_("改用 SSH（22 埠）；若一定要用，只允許特定 IP。") },
	{ 21, 21, 0, FA_BAD, "FTP", N_("FTP 沒有加密，帳號密碼與檔案都能被旁人看到。"), N_("改用 SFTP（走 SSH）或 FTPS；若一定要用，只允許特定網段。") },
	{ 69, 69, 1, FA_BAD, "TFTP", N_("TFTP 完全沒有認證，任何人都能讀寫檔案。"), N_("除非在開機安裝網路中，否則請關閉；需要時只允許特定 IP。") },
	{ 512, 514, 0, FA_BAD, "rsh／rlogin", N_("rsh、rlogin 是過時且不安全的遠端登入，沒有加密。"), N_("改用 SSH，並關閉這個埠。") },
	{ 445, 445, 0, FA_BAD, "SMB", N_("SMB（檔案分享）暴露在網路上是勒索軟體與漏洞攻擊最常見的入口。"), N_("只允許區網（例如 192.168.0.0/16）或特定 IP，不要對全網開放。") },
	{ 139, 139, 0, FA_BAD, "NetBIOS", N_("NetBIOS 是舊式檔案分享，常被用來探測與攻擊。"), N_("只允許區網，或直接關閉。") },
	{ 3389, 3389, 0, FA_BAD, "遠端桌面 RDP", N_("RDP 是被暴力破解與漏洞攻擊最多的服務之一。"), N_("只允許特定 IP 或透過 VPN 連線；不要對全網開放。") },
	{ 5900, 5905, 0, FA_BAD, "VNC", N_("VNC 的加密與認證通常很弱。"), N_("只允許特定 IP，或改走 SSH 隧道／VPN。") },
	{ 3306, 3306, 0, FA_BAD, "MySQL", N_("資料庫直接對全網開放，會被暴力破解與掃描。"), N_("只允許應用程式主機的 IP 或區網；不要對全網開放。") },
	{ 5432, 5432, 0, FA_BAD, "PostgreSQL", N_("資料庫直接對全網開放，會被暴力破解與掃描。"), N_("只允許應用程式主機的 IP 或區網。") },
	{ 1433, 1433, 0, FA_BAD, "SQL Server", N_("資料庫直接對全網開放，會被暴力破解與掃描。"), N_("只允許應用程式主機的 IP 或區網。") },
	{ 1521, 1521, 0, FA_BAD, "Oracle", N_("資料庫直接對全網開放，會被暴力破解與掃描。"), N_("只允許應用程式主機的 IP 或區網。") },
	{ 27017, 27017, 0, FA_BAD, "MongoDB", N_("MongoDB 對全網開放且沒設密碼，是資料外洩最常見的原因。"), N_("只允許應用程式主機的 IP，並確認有開啟認證。") },
	{ 6379, 6379, 0, FA_BAD, "Redis", N_("Redis 預設沒有密碼，對全網開放等於讓別人控制你的主機。"), N_("只允許本機或特定 IP。") },
	{ 9200, 9200, 0, FA_BAD, "Elasticsearch", N_("Elasticsearch 對全網開放常導致資料被讀取或刪除。"), N_("只允許特定 IP，並開啟認證。") },
	{ 1883, 1883, 0, FA_WARN, "MQTT", N_("MQTT 預設沒有加密，裝置資料與控制指令可能被看到或竄改。"), N_("改用 8883（TLS），或只允許區網／特定 IP。") },
	{ 161, 161, 1, FA_WARN, "SNMP", N_("SNMP v1／v2c 用明碼社群字串，資訊容易外洩。"), N_("只允許監控主機的 IP，並改用 SNMPv3。") },
	{ 2375, 2375, 0, FA_BAD, "Docker API", N_("Docker 沒加密的 API 等於把整台主機的管理員權限交給任何人。"), N_("不要對外開放；需要時用 TLS（2376）並限制來源。") },
	{ 11211, 11211, 0, FA_WARN, "Memcached", N_("Memcached 沒有認證，且曾被用來放大 DDoS 攻擊。"), N_("只允許本機或特定 IP。") },
};
static int spec_hits(const char *ports, int lo, int hi)
{
	char t[80]; fw_cpy(t, sizeof t, ports);
	for (char *sp, *k = strtok_r(t, ",", &sp); k; k = strtok_r(NULL, ",", &sp)) {
		int a = atoi(k), b = a; char *c = strchr(k, ':'); if (c) b = atoi(c + 1);
		if (a <= hi && b >= lo) return 1;
	}
	return 0;
}
static int spec_subset(const char *inner, const char *outer)      /* inner 的每個埠都在 outer 內 */
{
	char t[80]; fw_cpy(t, sizeof t, inner);
	for (char *sp, *k = strtok_r(t, ",", &sp); k; k = strtok_r(NULL, ",", &sp)) {
		int a = atoi(k), b = a; char *c = strchr(k, ':'); if (c) b = atoi(c + 1);
		int ok = 0;
		char u[80]; fw_cpy(u, sizeof u, outer);
		for (char *sp2, *q = strtok_r(u, ",", &sp2); q; q = strtok_r(NULL, ",", &sp2)) {
			int x = atoi(q), y = x; char *d = strchr(q, ':'); if (d) y = atoi(d + 1);
			if (a >= x && b <= y) ok = 1;
		}
		if (!ok) return 0;
	}
	return 1;
}
static int is_any_src(const FwR *r) { return !r->src[0] || (!r->nsrc && (!strcmp(r->src, "0.0.0.0/0") || !strcmp(r->src, "::/0"))); }
static int is_open(const FwR *r) { return !strcmp(r->target, "ACCEPT"); }
static int is_nonlocal_chain(const char *chain) { return !strcmp(chain, "INPUT") || !strcmp(chain, "DOCKER-USER") || !strcmp(chain, "FORWARD"); }

const char *fw_advise_fp(const FwR *r, char *buf, size_t n)
{
	char sp[600];
	if (fw_rule_spec(r, sp, sizeof sp, NULL, 0)) { fw_cpy(buf, n, "?"); return buf; }
	snprintf(buf, n, "%016llx", (unsigned long long)fw_hash64(sp, strlen(sp), 0));
	return buf;
}
static FwAdvice *add(FwAdvice *o, int *n, int max, const char *id, int level, const char *title, const char *why, const char *how, const char *fp, const char *btn, const char *act, int idx)
{
	if (*n >= max) return NULL;
	FwAdvice *a = &o[(*n)++];
	memset(a, 0, sizeof *a);
	a->id = id; a->level = level; a->btn = btn; a->act = act; a->rule_idx = idx;
	fw_cpy(a->title, sizeof a->title, title); fw_cpy(a->why, sizeof a->why, why); fw_cpy(a->how, sizeof a->how, how); fw_cpy(a->fp, sizeof a->fp, fp ? fp : "");
	return a;
}
static time_t parse_exp(const char *c)
{
	const char *p = strstr(c, "exp=");
	if (!p) p = strstr(c, "exp:");
	if (!p) return 0;
	int y, m, d;
	if (sscanf(p + 4, "%d-%d-%d", &y, &m, &d) != 3 || y < 2000 || m < 1 || m > 12 || d < 1 || d > 31) return 0;
	struct tm tm = { .tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d + 1, .tm_isdst = -1 };
	return mktime(&tm);
}

int fw_advise_rule(const FwR *r, const char *chain, const FwCtx *ctx, FwAdvice *out, int max)
{
	int n = 0;
	char t[200];
	int tu = !strcmp(r->proto, "tcp") || !strcmp(r->proto, "udp");
	int inbound = is_nonlocal_chain(chain);
	/* 1. 高風險埠對所有來源開放 */
	if (is_open(r) && inbound && tu && r->dports[0] && is_any_src(r) && !r->state[0] && !r->setname[0]) {
		int udp = !strcmp(r->proto, "udp");
		for (size_t i = 0; i < LEN_(risk); i++) {
			if (risk[i].udp != udp || !spec_hits(r->dports, risk[i].lo, risk[i].hi)) continue;
			snprintf(t, sizeof t, "%s（%s）%s", _("對所有來源開放"), risk[i].name, _("這個埠"));
			FwAdvice *a = add(out, &n, max, "risky-port", risk[i].level, t, _(risk[i].why), _(risk[i].how), _("如果這台主機就是專門提供這個服務、而且前面有其他保護（VPN、上游防火牆），可以保留並選「不再提示」。"), _("改成只允許區網"), "only_lan", -1);
			if (a) break;
		}
	}
	/* 2. 管理埠（SSH）對任何人、沒有限制 */
	if (is_open(r) && inbound && !strcmp(r->proto, "tcp") && r->dports[0] && is_any_src(r) && !r->limit[0] && spec_hits(r->dports, 22, 22) && !r->state[0])
		add(out, &n, max, "ssh-open", FA_WARN, _("SSH 對所有來源開放，而且沒有速率限制"), _("網路上的機器人會不停嘗試猜密碼。"), _("開啟「Pomelo 防護」的自動封鎖與連線數限制，或只允許特定 IP；並建議改用金鑰登入。"), _("如果 sshd 已經設定只能用金鑰登入，風險小很多。"), _("開啟自動封鎖"), "goto_protect", -1);
	/* 3. 範圍過大 */
	if (is_open(r) && inbound && r->src[0] && !r->nsrc) {
		int p = cidr_prefix(r->src);
		if (p >= 0 && p <= 8 && !(r->state[0]) && strcmp(r->src, "0.0.0.0/0") && strcmp(r->src, "::/0"))
			add(out, &n, max, "wide-src", FA_WARN, _("允許的來源範圍很大"), _("這個網段包含上千萬個位址，不太可能全部都是你信任的。"), _("縮小成真正需要的網段或 IP。"), _("如果這是公司內部的大網段（例如 10.0.0.0/8），可以保留。"), _("縮小來源"), "narrow_src", -1);
	}
	if (is_open(r) && inbound && !r->proto[0] && is_any_src(r) && !r->dports[0] && !r->state[0] && !r->iif[0] && !r->setname[0] && !r->dst[0])
		add(out, &n, max, "allow-all", FA_BAD, _("這條規則允許所有來源連入所有埠"), _("等於沒有防火牆。"), _("改成只允許需要的埠（例如 22、80、443），或限制來源。"), _("只有在這條規則是故意放在最後當作「預設允許」時才是正常的。"), NULL, NULL, -1);
	/* 4. 全部 ICMP */
	if (is_open(r) && inbound && !strcmp(r->proto, "icmp") && !r->icmptype[0] && !r->state[0])
		add(out, &n, max, "icmp-all", FA_WARN, _("允許了全部種類的 ICMP"), _("除了 ping 與必要的錯誤通知之外，其他 ICMP（例如重新導向）可能被拿來攻擊。"), _("只允許 echo-request（ping）、destination-unreachable、time-exceeded。"), _("這裡只檢查 IPv4 的 ICMP；IPv6 需要 ICMPv6（鄰居探索）才能運作，允許全部 ICMPv6 是正常的。"), NULL, NULL, -1);
	/* 5. 過期的臨時規則 */
	if (ctx && ctx->now && r->comment[0]) {
		time_t e = parse_exp(r->comment);
		if (e && e < ctx->now)
			add(out, &n, max, "expired", FA_WARN, _("這是臨時規則，已經過期但還在生效"), _("備註裡的到期日已過，這條規則可能被遺忘了。"), _("確認不再需要後刪除或停用。"), _("備註的日期只是文字，系統不會自動移除這條規則。"), NULL, NULL, -1);
	}
	/* 6. 備註與內容不符 */
	if (r->comment[0] && r->dports[0] && tu) {
		static const struct { const char *kw; int port; } kw[] = { { "ssh", 22 }, { "http", 80 }, { "https", 443 }, { "dns", 53 }, { "rdp", 3389 }, { "smb", 445 }, { "mysql", 3306 } };
		char lc[130]; size_t k;
		for (k = 0; r->comment[k] && k < sizeof lc - 1; k++) lc[k] = (char)tolower((unsigned char)r->comment[k]);
		lc[k] = 0;
		int nk = 0, hit = 0, which = -1;
		for (size_t i = 0; i < LEN_(kw); i++) {
			char *f = strstr(lc, kw[i].kw);
			if (f && !(!strcmp(kw[i].kw, "http") && f[4] == 's')) { nk++; which = (int)i; if (spec_hits(r->dports, kw[which].port, kw[which].port)) hit = 1; }
		}
		if (nk == 1 && !hit && !strchr(r->dports, ',') && !strchr(r->dports, ':') && fw_service_name(atoi(r->dports), NULL)) {
			snprintf(t, sizeof t, "%s「%s」%s %s", _("備註寫的是"), kw[which].kw, _("但埠是"), r->dports);
			add(out, &n, max, "comment-mismatch", FA_WARN, t, _("備註和實際內容不一致，之後維護的人容易看錯。"), _("確認要開的是哪個埠，並修正備註或埠。"), _("如果服務改用了非標準埠（例如 SSH 改成 2222），這是正常的。"), NULL, NULL, -1);
		}
	}
	/* 7. 封鎖自己、區網、閘道或 DNS */
	if (ctx && (!strcmp(r->target, "DROP") || !strcmp(r->target, "REJECT")) && !r->nsrc && r->src[0] && !r->state[0]) {
		const struct { const char *ip; const char *who; } c[] = { { ctx->my_ip, N_("你目前連線的位址") }, { ctx->gateway, N_("預設閘道（路由器）") }, { ctx->dns, N_("DNS 伺服器") } };
		for (int i = 0; i < 3; i++)
			if (c[i].ip[0] && fw_cidr_contains(r->src, c[i].ip) && !strcmp(chain, "INPUT")) {
				snprintf(t, sizeof t, "%s：%s", _("這條規則會擋掉"), _(c[i].who));
				add(out, &n, max, "block-self", FA_BAD, t, _("擋掉之後可能立刻斷線、無法上網或無法連回這台主機。"), _("改成更精確的來源，或確認真的要封鎖。"), _("如果你是從別的位址連線，這條可能不影響你。"), NULL, NULL, -1);
				break;
			}
		if (ctx->lan[0] && fw_cidr_contains(r->src, ctx->lan) && !strcmp(chain, "INPUT") && cidr_prefix(r->src) < cidr_prefix(ctx->lan) + 1 && (!ctx->my_ip[0] || !fw_cidr_contains(r->src, ctx->my_ip)))
			add(out, &n, max, "block-lan", FA_WARN, _("這條規則會擋掉整個區網"), _("區網內的電腦、印表機都連不到這台主機。"), _("確認真的要封鎖整個區網。"), _("如果這台是對外伺服器、不需要區網連入，這是正常的。"), NULL, NULL, -1);
	}
	/* 8. 與其他防火牆管理的鏈衝突 */
	if (fw_chain_owner(chain) && strcmp(chain, "DOCKER-USER"))
		add(out, &n, max, "managed-chain", FA_WARN, _("這條鏈是由其他程式管理的"), _("直接修改，下次該程式重新載入規則時會被覆蓋。"), _("建議到該工具（ufw、firewalld、Docker…）設定；或改放在 INPUT 或 DOCKER-USER。"), NULL, NULL, NULL, -1);
	return n;
}

/* ------------------------------------------------------------ 整份快照 */
static int terminal(const FwR *r) { return !strcmp(r->target, "ACCEPT") || !strcmp(r->target, "DROP") || !strcmp(r->target, "REJECT"); }
/* e 是否涵蓋 l（l 命中的封包 e 一定也命中） */
static int covers(const FwR *e, const FwR *l)
{
	if (e->limit[0] || e->setname[0] || e->tcpflags[0] || e->syn || e->nsrc || e->ndst || e->niif || e->noif) return 0;
	if (l->nsrc || l->ndst || l->niif || l->noif) return 0;
	if (e->proto[0] && strcmp(e->proto, "all") && strcmp(e->proto, l->proto)) return 0;
	if (e->src[0] && (!l->src[0] || !fw_cidr_contains(e->src, l->src))) return 0;
	if (e->dst[0] && (!l->dst[0] || !fw_cidr_contains(e->dst, l->dst))) return 0;
	if (e->iif[0] && strcmp(e->iif, l->iif)) return 0;
	if (e->oif[0] && strcmp(e->oif, l->oif)) return 0;
	if (e->dports[0] && (!l->dports[0] || !spec_subset(l->dports, e->dports))) return 0;
	if (e->sports[0] && (!l->sports[0] || !spec_subset(l->sports, e->sports))) return 0;
	if (e->icmptype[0] && strcmp(e->icmptype, l->icmptype)) return 0;
	if (e->state[0]) {
		if (!l->state[0]) return 0;
		char t[80]; fw_cpy(t, sizeof t, l->state);
		for (char *sp, *k = strtok_r(t, ",", &sp); k; k = strtok_r(NULL, ",", &sp)) if (!strstr(e->state, k)) return 0;
	}
	return 1;
}
int fw_advise_snap(const FwSnap *s, const FwCtx *ctx, FwAdvice *out, int max)
{
	int n = 0;
	char t[200];
	(void)ctx;
	for (int ci = 0; ci < s->nc; ci++) {
		const FwChain *c = &s->c[ci];
		if (strcmp(c->table, "filter")) continue;
		/* 預設政策 */
		if (!c->v6 && !strcmp(c->name, "INPUT") && !strcmp(c->policy, "ACCEPT")) {
			int guarded = 0;
			for (int i = 0; i < c->nrules; i++) {
				const FwRule *r = fw_chain_rule(s, c, i);
				if (r && r->structured && (!strcmp(r->r.target, "DROP") || !strcmp(r->r.target, "REJECT")) && !r->r.dports[0] && !r->r.src[0] && !r->r.state[0]) guarded = 1;
				if (r && !r->structured) guarded = 1;
				if (r && fw_chain_owner(r->r.target)) guarded = 1;      /* 跳到 ufw／firewalld／Docker 的鏈：由它們把關 */
			}
			if (!guarded) add(out, &n, max, "policy-accept", FA_WARN, _("入站的預設政策是「允許」，而且最後沒有全部擋掉的規則"), _("沒有被特別擋掉的埠都是開放的。"), _("套用「基本規則」：允許已建立的連線與 SSH，其餘預設拒絕（會先給你看差異，並有 30 秒自動還原）。"), _("如果這台主機的防火牆在別處（路由器、雲端安全群組、上游設備），這個提示可以忽略。"), _("套用基本規則"), "apply_basic", -1);
		}
		/* 被遮蔽的規則 */
		for (int j = 1; j < c->nrules; j++) {
			const FwRule *l = fw_chain_rule(s, c, j);
			if (!l || !l->structured) continue;
			for (int i = 0; i < j; i++) {
				const FwRule *e = fw_chain_rule(s, c, i);
				if (!e || !e->structured || !terminal(&e->r) || !covers(&e->r, &l->r)) continue;
				int same = !strcmp(e->r.target, l->r.target) || (strcmp(e->r.target, "ACCEPT") && strcmp(l->r.target, "ACCEPT"));
				snprintf(t, sizeof t, "%s %d %s %d %s", _("第"), l->idx, _("條規則永遠不會生效：被第"), e->idx, _("條擋在前面"));
				add(out, &n, max, same ? "shadowed" : "contradiction", same ? FA_WARN : FA_BAD, t,
				    same ? _("前面的規則已經處理了同樣的封包，這條多餘。") : _("前面的規則做了相反的處理，這條的意圖不會實現。"),
				    _("調整順序（把比較具體的規則放前面），或刪除多餘的規則。"), _("如果這條是故意保留備用，可以選「不再提示」。"), NULL, NULL, l->idx - 1);
				break;
			}
		}
		/* 出站全開且無記錄 */
		if (!c->v6 && !strcmp(c->name, "OUTPUT") && !strcmp(c->policy, "ACCEPT") && c->nrules == 0)
			add(out, &n, max, "out-open", FA_INFO, _("出站全部允許，而且沒有任何記錄"), _("如果主機被入侵，向外連線的行為不會留下紀錄。"), _("需要時可以對新的出站連線加一條限速的「記錄」規則。"), _("一般桌面電腦這樣設定很普遍，不一定要處理。"), NULL, NULL, -1);
	}
	return n;
}
int fw_ignore_has(const char *list, const char *id, const char *fp)
{
	if (!list) return 0;
	char key[200]; snprintf(key, sizeof key, "%s|%s", id, fp);
	size_t kl = strlen(key);
	for (const char *p = list; *p; ) {
		const char *e = strchr(p, '\n'); size_t l = e ? (size_t)(e - p) : strlen(p);
		if (l == kl && !strncmp(p, key, l)) return 1;
		p += l + (e ? 1 : 0);
	}
	return 0;
}
