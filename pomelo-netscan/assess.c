/* SPDX-License-Identifier: GPL-3.0-or-later */
/* assess.c — 整體網路安全評估（被動讀取＋標準握手；不猜密碼、不登入、不利用漏洞）、評分、找空 IP、IP 規劃、為何連不上、本機側修復
 *
 * 評分公式（透明）：見 assess_formula_text()。這是被動盤點，不等於滲透測試或合規稽核。 */
#include "ns.h"
#include "cve.h"
#include "pkt.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <sys/socket.h>

const char *ns_cat_assess_name(int c)
{
	static const char *const n[AC_N] = { N_("設備與服務"), N_("加密與憑證"), N_("無線網路"), N_("網路設計與分段"), N_("管理介面與預設設定"), N_("衝突與異常"), N_("封包行為") };
	return c >= 0 && c < AC_N ? _(n[c]) : "";
}
const char *assess_formula_text(void)
{
	return _("評分方法：\n"
	         "1. 每個發現項目依嚴重度有基本扣分：注意 3、警告 8、問題 18、嚴重 30（資訊 0），再乘以可信度（例如可信度 60% 就只扣 60%）。\n"
	         "2. 每一類從 100 分開始，各項以連乘方式扣分（分數 = 100 × Π(1 − 扣分/100)），所以多個問題不會扣成負數。\n"
	         "3. 防止「很多小事壓過一件大事」：每一類中，注意級合計最多扣 10 分、警告級合計最多扣 25 分；問題與嚴重級不設上限。\n"
	         "4. 總分 = 各類分數依權重平均（設備與服務 20、加密與憑證 15、無線 10、設計與分段 15、管理與預設 15、衝突與異常 15、封包行為 10）；沒有資料的類別（例如沒有無線網卡、沒有監聽封包）不計入並重新分配權重。\n"
	         "5. 上限：有任何「嚴重」項目，總分最高 59（F）；有任何「問題」項目，最高 79（B 以下）；有 3 個以上「警告」項目，最高 89（A 以下）。\n"
	         "6. 等級：A ≥ 90、B ≥ 80、C ≥ 70、D ≥ 60、F < 60。被忽略（寫了理由）的項目不計分，但報告會列出。\n"
	         "7. 這是被動與標準握手式的盤點，不等於滲透測試或合規稽核。");
}

static int sev_pts(int sev) { return sev <= 1 ? 0 : sev == 2 ? 3 : sev == 3 ? 8 : sev == 4 ? 18 : 30; }

void assess_score(const NsFindings *F, const NsEnv *env, NsScore *o)
{
	static const int W[AC_N] = { 20, 15, 10, 15, 15, 15, 10 };
	memset(o, 0, sizeof *o);
	double prod[AC_N], low[AC_N], mid[AC_N];
	int topsev[AC_N] = { 0 };
	for (int c = 0; c < AC_N; c++) { prod[c] = 1; low[c] = mid[c] = 0; }
	int any_high = 0, any_crit = 0, nmed = 0;
	for (int i = 0; i < F->n; i++) {
		const NsFinding *f = &F->f[i];
		if (f->ignored || f->sev <= 1) continue;
		int c = f->cat;
		double d = sev_pts(f->sev) * (f->conf > 0 ? f->conf : 50) / 100.0;
		if (f->sev == 2) { if (low[c] + d > 10) d = 10 - low[c]; low[c] += d; }
		else if (f->sev == 3) { if (mid[c] + d > 25) d = 25 - mid[c]; mid[c] += d; nmed++; }
		if (d < 0) d = 0;
		prod[c] *= 1.0 - d / 100.0;
		if (f->sev >= 5) { any_crit = 1; o->ncrit++; } else if (f->sev == 4) { any_high = 1; o->nhigh++; } else if (f->sev == 3) o->nmed++; else o->nlow++;
		if (f->sev > topsev[c]) { topsev[c] = f->sev; ns_cpy(o->top[c], sizeof o->top[c], f->title); }
	}
	int has_any = F->n > 0;
	(void)has_any;
	double sum = 0, wsum = 0;
	for (int c = 0; c < AC_N; c++) {
		int has = 1;
		if (c == AC_WIRELESS) has = env && env->nwifi > 0;
		if (c == AC_PACKET) has = env && env->pkt_watched;
		if (c == AC_CRYPTO) has = 1;
		o->has[c] = has;
		o->cat[c] = (int)(100.0 * prod[c] + 0.5);
		if (!has) continue;
		sum += o->cat[c] * W[c]; wsum += W[c];
	}
	int ov = wsum > 0 ? (int)(sum / wsum + 0.5) : 100;
	if (any_crit && ov > 59) ov = 59;
	else if (any_high && ov > 79) ov = 79;
	else if (nmed >= 3 && ov > 89) ov = 89;
	o->overall = ov;
	o->grade = ov >= 90 ? 'A' : ov >= 80 ? 'B' : ov >= 70 ? 'C' : ov >= 60 ? 'D' : 'F';
	if (o->ncrit) snprintf(o->headline, sizeof o->headline, _("整體 %c（%d 分）：有 %d 個嚴重問題需要立刻處理"), o->grade, ov, o->ncrit);
	else if (o->nhigh) snprintf(o->headline, sizeof o->headline, _("整體 %c（%d 分）：有 %d 個高風險項目需要處理"), o->grade, ov, o->nhigh);
	else if (o->nmed) snprintf(o->headline, sizeof o->headline, _("整體 %c（%d 分）：有 %d 件需要注意"), o->grade, ov, o->nmed);
	else snprintf(o->headline, sizeof o->headline, _("整體 %c（%d 分）：沒有發現需要處理的問題"), o->grade, ov);
}

/* ---------------------------------------------------------------- 安全檢查 */
typedef struct { const char *cond, *what, *note; } Eol;
/* 已知終止支援（EOL）或已很舊的版本字串。資料是依各家官方公布的生命週期日期自行整理（參考 endoflife.date 公開事實與廠商公告），
 * 不是任何第三方資料庫的複製；不含授權疑慮。比對的是 banner 字串，所以只標為「可能過舊」，不宣稱一定有漏洞。 */
static const Eol eols[] = {
	{ "ev=SSH/banner~OpenSSH_3.", "OpenSSH 3.x", N_("非常舊（2000 年代）") }, { "ev=SSH/banner~OpenSSH_4.", "OpenSSH 4.x", N_("已終止支援，有已知漏洞") },
	{ "ev=SSH/banner~OpenSSH_5.", "OpenSSH 5.x", N_("已終止支援") }, { "ev=SSH/banner~OpenSSH_6.", "OpenSSH 6.x", N_("已終止支援") },
	{ "ev=SSH/banner~OpenSSH_7.0", "OpenSSH 7.0", N_("已終止支援") }, { "ev=SSH/banner~OpenSSH_7.1", "OpenSSH 7.1", N_("已終止支援") }, { "ev=SSH/banner~OpenSSH_7.2", "OpenSSH 7.2", N_("已終止支援（Ubuntu 16.04 有套件修補，仍建議升級）") },
	{ "ev=SSH/banner~SSH-1.", "SSH 協定第 1 版", N_("SSHv1 有根本性弱點，請停用") }, { "ev=SSH/banner~dropbear_201", "Dropbear 2010–2019 年代版本", N_("可能過舊") },
	{ "ev=SMB/os~Windows 7", "Windows 7", N_("2020-01 終止支援") }, { "ev=SMB/os~Server 2008", "Windows Server 2008", N_("2020-01 終止支援") },
	{ "ev=SMB/os~Windows XP", "Windows XP", N_("2014 終止支援") }, { "ev=SMB/os~Server 2003", "Windows Server 2003", N_("2015 終止支援") },
	{ "ev=SMB/os~Windows 8／", "Windows 8／Server 2012", N_("Windows 8 於 2016、Server 2012 於 2023-10 終止支援") }, { "ev=SMB/os~Windows 8.1", "Windows 8.1／Server 2012 R2", N_("2023 年起終止支援") },
	{ "ev=SMB/os~build 10240", "Windows 10 初版", N_("2017 終止服務") }, { "ev=SMB/os~build 14393", "Windows 10 1607／Server 2016", N_("Windows 10 1607 已終止；Server 2016 延伸支援至 2027") },
	{ "ev=HTTP/server~Microsoft-IIS/6.0", "IIS 6.0", N_("Windows Server 2003，已終止支援") }, { "ev=HTTP/server~Microsoft-IIS/7", "IIS 7.x", N_("Windows Server 2008／R2，已終止支援") },
	{ "ev=HTTP/server~Microsoft-IIS/8", "IIS 8.x", N_("Windows Server 2012／R2，已終止支援") },
	{ "ev=HTTP/server~Apache/1.", "Apache 1.x", N_("早已終止支援") }, { "ev=HTTP/server~Apache/2.0", "Apache 2.0", N_("已終止支援") }, { "ev=HTTP/server~Apache/2.2", "Apache 2.2", N_("2017 終止支援") },
	{ "ev=HTTP/server~nginx/0.", "nginx 0.x", N_("非常舊") }, { "ev=HTTP/server~nginx/1.0.", "nginx 1.0", N_("非常舊") }, { "ev=HTTP/server~nginx/1.2.", "nginx 1.2", N_("非常舊") },
	{ "ev=HTTP/server~nginx/1.4.", "nginx 1.4", N_("非常舊") }, { "ev=HTTP/server~nginx/1.6.", "nginx 1.6", N_("非常舊") }, { "ev=HTTP/server~nginx/1.8.", "nginx 1.8", N_("非常舊") },
	{ "ev=HTTP/server~lighttpd/1.3", "lighttpd 1.3", N_("非常舊") }, { "ev=HTTP/x-powered-by~PHP/5.", "PHP 5.x", N_("2018 終止支援") }, { "ev=HTTP/x-powered-by~PHP/7.0", "PHP 7.0", N_("2018 終止支援") },
	{ "ev=HTTP/x-powered-by~PHP/7.1", "PHP 7.1", N_("2019 終止支援") }, { "ev=HTTP/x-powered-by~PHP/7.2", "PHP 7.2", N_("2020 終止支援") }, { "ev=HTTP/x-powered-by~PHP/7.3", "PHP 7.3", N_("2021 終止支援") },
	{ "ev=HTTP/server~OpenSSL/1.0", "OpenSSL 1.0.x", N_("2019 終止支援") }, { "ev=HTTP/server~Boa/0.9", "Boa 0.9", N_("早已無人維護（攝影機韌體常見）") },
	{ "ev=HTTP/server~mini_httpd/1.1", "mini_httpd 1.1x", N_("可能過舊") }, { "ev=HTTP/server~GoAhead-Webs", "GoAhead-Webs", N_("舊版有嚴重漏洞，嵌入式韌體常見，請確認韌體是否更新") },
	{ "ev=FTP/banner~vsFTPd 2.", "vsftpd 2.x", N_("可能過舊") }, { "ev=FTP/banner~ProFTPD 1.2", "ProFTPD 1.2", N_("非常舊") }, { "ev=FTP/banner~ProFTPD 1.3.3", "ProFTPD 1.3.3", N_("可能過舊") },
	{ "ev=FTP/banner~Microsoft FTP Service", "Microsoft FTP Service", N_("明文 FTP；可能是舊版 Windows") },
	{ "ev=SNMP/sysDescr~Windows Version 5", "Windows 2000／XP／2003", N_("終止支援") }, { "ev=SNMP/sysDescr~Windows Version 6.0", "Windows Vista／Server 2008", N_("終止支援") },
	{ "ev=SNMP/sysDescr~Windows Version 6.1", "Windows 7／Server 2008 R2", N_("終止支援") }, { "ev=SNMP/sysDescr~Linux version 2.", "Linux 核心 2.x", N_("非常舊") },
	{ "ev=SNMP/sysDescr~Linux version 3.", "Linux 核心 3.x", N_("已終止支援（部分廠商韌體仍用）") }, { "ev=SNMP/sysDescr~IOS Software, 12.", "Cisco IOS 12.x", N_("可能已終止支援") },
};

static const char *ndev_key(const NsDev *d) { return d->mac[0] ? d->mac : d->ip; }
static NsFinding *agg(NsFindings *F, const char *id, int kind, int cat, int sev, int conf, const char *title, const NsDev *d, int *cnt)
{
	NsFinding *f = fnd_add(F, id, id, kind, cat, sev, conf, title);
	if (f) { fnd_dev(f, d); if (cnt) (*cnt)++; }
	return f;
}
static void set_title_count(NsFinding *f, const char *fmt, int n) { if (f) snprintf(f->title, sizeof f->title, fmt, n); }
static int parse_date(const char *s, time_t *t)
{
	struct tm tm;
	memset(&tm, 0, sizeof tm);
	if (!strptime(s, "%Y-%m-%d", &tm)) return -1;
	tm.tm_isdst = -1; tm.tm_hour = 12;
	*t = mktime(&tm);
	return 0;
}

void find_assess(NsDevs *s, NsFindings *F)
{
	NsEnv *e = &s->env;
	time_t now = time(NULL);
	char nm_buf[100];
	int n_http = 0, n_telnet = 0, n_ftp = 0, n_pop = 0, n_snmp = 0, n_expired = 0, n_soon = 0, n_self = 0, n_weakkey = 0, n_sha1 = 0, n_legacy = 0, n_upnp = 0, n_default = 0;
	NsFinding *f_http = NULL, *f_telnet = NULL, *f_ftp = NULL, *f_pop = NULL, *f_snmp = NULL, *f_exp = NULL, *f_soon = NULL, *f_self = NULL, *f_wk = NULL, *f_sha1 = NULL, *f_leg = NULL, *f_upnp = NULL, *f_def = NULL;
	for (int i = 0; i < s->n; i++) {
		NsDev *d = s->d[i];
		if (d->flags & NS_F_GONE) continue;
		int mgmt_class = d->cat == NS_CAT_ROUTER || d->cat == NS_CAT_SWITCH || d->cat == NS_CAT_AP || d->cat == NS_CAT_CAMERA || d->cat == NS_CAT_PRINTER || d->cat == NS_CAT_NAS;
		int hasp = 0, has443 = 0;
		for (int k = 0; k < d->nport; k++) { if (d->ports[k].port == 80) hasp = 1; if (d->ports[k].port == 443 || d->ports[k].port == 8443) has443 = 1; }
		if (mgmt_class && hasp && !has443) f_http = agg(F, "sec-http-mgmt", FK_SECURITY, AC_CRYPTO, 2, 70, "", d, &n_http);
		if (nd_find_port(d, 23, 0) && !d->pol_bad) f_telnet = agg(F, "sec-telnet", FK_SECURITY, AC_MGMT, 4, 90, "", d, &n_telnet);
		if (nd_find_port(d, 21, 0) && !d->pol_bad) f_ftp = agg(F, "sec-ftp", FK_SECURITY, AC_MGMT, 3, 85, "", d, &n_ftp);
		if ((nd_find_port(d, 110, 0) && !nd_find_port(d, 995, 0)) || (nd_find_port(d, 143, 0) && !nd_find_port(d, 993, 0))) f_pop = agg(F, "sec-mail-plain", FK_SECURITY, AC_CRYPTO, 2, 70, "", d, &n_pop);
		if (nd_ev_get(d, "SNMP", "sysDescr")) f_snmp = agg(F, "sec-snmp", FK_SECURITY, AC_MGMT, 2, 80, "", d, &n_snmp);
		const char *na = nd_ev_get(d, "TLS", "notAfter");
		time_t t;
		if (na && !parse_date(na, &t)) {
			if (t < now) f_exp = agg(F, "sec-cert-expired", FK_SECURITY, AC_CRYPTO, 3, 90, "", d, &n_expired);
			else if (t < now + 30 * 86400) f_soon = agg(F, "sec-cert-soon", FK_SECURITY, AC_CRYPTO, 2, 90, "", d, &n_soon);
		}
		const char *sub = nd_ev_get(d, "TLS", "subject"), *iss = nd_ev_get(d, "TLS", "issuer");
		if (sub && iss && !strcmp(sub, iss)) f_self = agg(F, "sec-cert-self", FK_SECURITY, AC_CRYPTO, 2, 40, "", d, &n_self);      /* 自簽：IoT 常見，只是提示 */
		const char *key = nd_ev_get(d, "TLS", "key");
		if (key) {
			const char *r = strstr(key, "rsa=");
			if (r && atoi(r + 4) > 0 && atoi(r + 4) < 2048) f_wk = agg(F, "sec-cert-weakkey", FK_SECURITY, AC_CRYPTO, 3, 90, "", d, &n_weakkey);
			if (strstr(key, "sig=sha1") || strstr(key, "sig=md5")) f_sha1 = agg(F, "sec-cert-sha1", FK_SECURITY, AC_CRYPTO, 3, 90, "", d, &n_sha1);
		}
		if (nd_ev_get(d, "TLS", "legacy")) { f_leg = agg(F, "sec-tls-legacy", FK_SECURITY, AC_CRYPTO, 3, 85, "", d, &n_legacy); if (f_leg) f_leg->adv = 1; }
		const char *dt = nd_ev_get(d, "UPnP", "deviceType");
		if (dt && strcasestr(dt, "InternetGateway")) f_upnp = agg(F, "sec-upnp-igd", FK_SECURITY, AC_MGMT, 2, 55, "", d, &n_upnp);
		const char *tt = nd_ev_get(d, "HTTP", "title");
		if (tt && mgmt_class && (strcasestr(tt, "default") || strcasestr(tt, "login") || strcasestr(tt, "welcome to") ) && !(d->flags & NS_F_KNOWN)) f_def = agg(F, "sec-default-page", FK_SECURITY, AC_MGMT, 2, 35, "", d, &n_default);
		if (d->cat == NS_CAT_PRINTER && nd_find_port(d, 23, 0) == NULL && nd_find_port(d, 21, 0) && !d->pol_bad) {}
		/* EOL／過舊：同一設備的多個舊軟體合併成一項（逐項列在原因裡） */
		{
			char list[240] = "", ev[300] = "";
			int nm = 0, win = 0;
			for (size_t k = 0; k < LEN_(eols); k++) {
				if (!ns_cond_match(d, eols[k].cond)) continue;
				size_t l = strlen(list), e2 = strlen(ev);
				snprintf(list + l, sizeof list - l, "%s%s", nm ? "、" : "", eols[k].what);
				snprintf(ev + e2, sizeof ev - e2, "%s%s（%s）", nm ? "\n" : "", eols[k].what, _(eols[k].note));
				if (!strncmp(eols[k].what, "Windows", 7)) win = 1;
				nm++;
			}
			if (nm) {
				char id[100], t2[260];
				snprintf(id, sizeof id, "sec-eol:%s", ndev_key(d));
				snprintf(t2, sizeof t2, _("%s 可能使用過舊或已終止支援的軟體：%s"), ns_dev_title(d, nm_buf, sizeof nm_buf), list);
				NsFinding *f = fnd_add(F, id, id, FK_SECURITY, AC_SERVICES, win ? 4 : 3, 55, t2);
				if (f) {
					fnd_dev(f, d);
					snprintf(f->why, sizeof f->why, _("從服務回報的版本字串看，這台設備有 %d 項軟體可能過舊：\n%s\n這是依 banner／標頭推斷的「可能過舊」，不代表一定有漏洞，也可能是廠商已回補安全修補但沒改版本號。"), nm, ev);
					snprintf(f->how, sizeof f->how, "%s", _("確認實際版本並規劃升級；無法升級的設備請隔離到獨立網段並限制連線。"));
					ns_cpy(f->evidence, sizeof f->evidence, ev);
				}
			}
		}
	}
	/* 已公開 CVE 的保守比對（依 banner 版本與內建對照表；全部標「可能受影響、未驗證」，見 cve.c） */
	for (int i = 0; i < s->n; i++) {
		NsDev *d = s->d[i];
		if (d->flags & NS_F_GONE) continue;
		CveHit hits[24];
		int nh = cve_match_dev(d, hits, 24);
		if (!nh) continue;
		char list[300] = "", ev[900] = "", id[72], t2[260];
		unsigned h = 5381;
		int conf = 0, anyhi = 0, allbp = 1;
		for (int k = 0; k < nh; k++) {
			for (const char *c = hits[k].cve; *c; c++) h = h * 33 + (unsigned char)*c;
			if (hits[k].conf > conf) conf = hits[k].conf;
			if (hits[k].cvss >= 9.0 && !hits[k].backport) anyhi = 1;
			if (!hits[k].backport) allbp = 0;
			size_t l = strlen(list), e2 = strlen(ev);
			if (l < sizeof list - 40) snprintf(list + l, sizeof list - l, "%s%s", k ? "、" : "", hits[k].cve);
			snprintf(ev + e2, sizeof ev - e2, "%s%s（CVSS %.1f）%s %s；%s %s < %s%s%s%s", k ? "\n" : "", hits[k].cve, hits[k].cvss, hits[k].product, hits[k].summary,
			         _("banner 版本"), hits[k].version, hits[k].fixed[0] ? hits[k].fixed : "?",
			         hits[k].backport ? _("；有發行版標記，修補可能已回移") : "", hits[k].note[0] ? _("；條件：") : "", hits[k].note);
		}
		snprintf(id, sizeof id, "sec-cve:%s:%08x", ndev_key(d), h);
		snprintf(t2, sizeof t2, _("%s：依 banner 版本推斷，可能受影響於 %d 項已公開弱點（未驗證）"), ns_dev_title(d, nm_buf, sizeof nm_buf), nh);
		NsFinding *f = fnd_add(F, id, id, FK_SECURITY, AC_SERVICES, allbp ? 2 : anyhi ? 4 : 3, conf, t2);
		if (!f) continue;
		fnd_dev(f, d);
		snprintf(f->why, sizeof f->why, _("可能受影響（依 banner 版本推斷，未驗證）：%s。\n這是用服務 banner 裡的版本字串，對照一份手工整理的公開 CVE 表推斷出來的，沒有送任何攻擊封包、也沒有驗證漏洞真的存在。Ubuntu、Debian、RHEL 等發行版常把修補回移到舊版號（版本字串不變但已修補），所以可能是誤判；信心 %d%%。"), list, conf);
		snprintf(f->how, sizeof f->how, "%s", _("先到設備或發行版的安全公告查這個 CVE 在你的實際版本是否已修補（例如 apt changelog、rpm -q --changelog、廠商公告）；確認受影響再升級，不需要的服務請關閉。確認沒問題可按「不再提示」。"));
		ns_cpy(f->evidence, sizeof f->evidence, ev);
		ns_cpy(f->ctype, sizeof f->ctype, "cve-banner");
	}
	if (f_http) { set_title_count(f_http, _("%d 台設備的管理網頁只有明文 HTTP（沒有 HTTPS）"), n_http); snprintf(f_http->why, sizeof f_http->why, "%s", _("這些網路設備或 IoT 的管理頁面沒有加密，在同一網段的人可以看到登入時送出的密碼。")); snprintf(f_http->how, sizeof f_http->how, "%s", _("在設備設定中啟用 HTTPS 並關閉 HTTP；舊設備若不支援，請限制只有管理員電腦能連到它。")); ns_cpy(f_http->ctype, sizeof f_http->ctype, "plaintext-web"); }
	if (f_telnet) { set_title_count(f_telnet, _("%d 台設備開放 Telnet（明文遠端登入）"), n_telnet); snprintf(f_telnet->why, sizeof f_telnet->why, "%s", _("Telnet 以明文傳送帳號密碼，任何人在網路上都看得到；攝影機與路由器的 Telnet 常是入侵入口。")); snprintf(f_telnet->how, sizeof f_telnet->how, "%s", _("關閉 Telnet，改用 SSH；不能關的設備請隔離。")); }
	if (f_ftp) { set_title_count(f_ftp, _("%d 台設備開放 FTP（明文）"), n_ftp); snprintf(f_ftp->why, sizeof f_ftp->why, "%s", _("FTP 明文傳送帳號與檔案內容。")); snprintf(f_ftp->how, sizeof f_ftp->how, "%s", _("改用 SFTP／FTPS，或關閉。")); }
	if (f_pop) { set_title_count(f_pop, _("%d 台設備的信箱服務可能沒有加密（POP3／IMAP）"), n_pop); snprintf(f_pop->why, sizeof f_pop->why, "%s", _("有開 110／143 卻沒開對應的加密埠 995／993。")); snprintf(f_pop->how, sizeof f_pop->how, "%s", _("啟用 TLS 並關閉明文埠。")); }
	if (f_snmp) { set_title_count(f_snmp, _("%d 台設備回應 SNMP v1/v2c（明文團體字串）"), n_snmp); snprintf(f_snmp->why, sizeof f_snmp->why, "%s", _("SNMP v1/v2c 的團體字串以明文傳送。本工具只用你輸入的字串讀取，不會嘗試預設字串，所以無法判斷是否為預設值。")); snprintf(f_snmp->how, sizeof f_snmp->how, "%s", _("改用 SNMP v3；必須用 v2c 時請把團體字串改成難猜的值，並限制只有管理主機能查詢。")); }
	if (f_exp) { set_title_count(f_exp, _("%d 台設備的 TLS 憑證已過期"), n_expired); snprintf(f_exp->why, sizeof f_exp->why, "%s", _("憑證過期會讓瀏覽器警告，使用者養成忽略警告的習慣，就看不出真正的攔截。")); snprintf(f_exp->how, sizeof f_exp->how, "%s", _("更新憑證（或用自己的內部 CA 簽發）。")); }
	if (f_soon) { set_title_count(f_soon, _("%d 台設備的 TLS 憑證 30 天內到期"), n_soon); snprintf(f_soon->how, sizeof f_soon->how, "%s", _("在到期前更新憑證。")); snprintf(f_soon->why, sizeof f_soon->why, "%s", _("快到期的憑證常被忘記。")); }
	if (f_self) { set_title_count(f_self, _("%d 台設備使用自簽憑證（提示）"), n_self); snprintf(f_self->why, sizeof f_self->why, "%s", _("自簽憑證在 IoT、攝影機、路由器很常見，不一定是問題；但使用者無法確認自己連到的是真的設備。")); snprintf(f_self->how, sizeof f_self->how, "%s", _("重要設備可改用內部 CA 簽發的憑證。")); }
	if (f_wk) { set_title_count(f_wk, _("%d 台設備的憑證金鑰太短（RSA < 2048 位元）"), n_weakkey); snprintf(f_wk->why, sizeof f_wk->why, "%s", _("RSA 1024 位元以下已被認為不安全。")); snprintf(f_wk->how, sizeof f_wk->how, "%s", _("重新產生 2048 位元以上的金鑰與憑證。")); }
	if (f_sha1) { set_title_count(f_sha1, _("%d 台設備的憑證使用 SHA-1／MD5 簽章"), n_sha1); snprintf(f_sha1->why, sizeof f_sha1->why, "%s", _("SHA-1 簽章已不被瀏覽器信任。")); snprintf(f_sha1->how, sizeof f_sha1->how, "%s", _("重新簽發使用 SHA-256 的憑證。")); }
	if (f_leg) { set_title_count(f_leg, _("%d 台設備仍接受 TLS 1.0／1.1"), n_legacy); snprintf(f_leg->why, sizeof f_leg->why, "%s", _("這是進階探測（只送一個 ClientHello）得到的結果：舊版 TLS 有已知弱點。")); snprintf(f_leg->how, sizeof f_leg->how, "%s", _("在設備設定中把最低 TLS 版本設為 1.2。")); }
	if (f_upnp) { set_title_count(f_upnp, _("%d 台閘道公開 UPnP（IGD）描述"), n_upnp); snprintf(f_upnp->why, sizeof f_upnp->why, "%s", _("UPnP 讓區網內的程式可以自己在路由器上開放連入埠，惡意軟體也能用。這裡只讀取描述，沒有測試是否真的開放給外部。")); snprintf(f_upnp->how, sizeof f_upnp->how, "%s", _("不需要時在路由器關閉 UPnP。")); }
	if (f_def) { set_title_count(f_def, _("%d 台設備的管理頁像是預設或登入頁"), n_default); snprintf(f_def->why, sizeof f_def->why, "%s", _("只讀網頁標題，不嘗試登入。預設或通用的登入頁常表示設備還在用出廠設定。")); snprintf(f_def->how, sizeof f_def->how, "%s", _("確認管理密碼已更改，並限制管理介面只能從管理網段連。")); }
	/* 設計與分段 */
	/* 分段：同一個 /24 裡同時有伺服器、電腦與 3 台以上 IoT／攝影機／印表機才建議分段（已經分在不同網段的不算） */
	{
		uint32_t nets[32];
		int nn_ = 0;
		for (int i = 0; i < s->n && nn_ < 32; i++) {
			uint32_t ip;
			if (ns_ip_parse(s->d[i]->ip, &ip)) continue;
			int dup = 0;
			for (int k = 0; k < nn_; k++) if (nets[k] == (ip & 0xffffff00u)) dup = 1;
			if (!dup) nets[nn_++] = ip & 0xffffff00u;
		}
		for (int k = 0; k < nn_; k++) {
			int sv = 0, pc = 0, io = 0;
			for (int i = 0; i < s->n; i++) {
				uint32_t ip;
				NsDev *d = s->d[i];
				if (ns_ip_parse(d->ip, &ip) || (ip & 0xffffff00u) != nets[k] || (d->flags & NS_F_GONE)) continue;
				int c = d->cat;
				if (c == NS_CAT_SERVER || c == NS_CAT_NAS) sv++;
				if (c == NS_CAT_PC_WIN || c == NS_CAT_PC_LINUX || c == NS_CAT_PC_MAC) pc++;
				if (c == NS_CAT_CAMERA || c == NS_CAT_IOT || c == NS_CAT_PRINTER || c == NS_CAT_TV) io++;
			}
			if (sv >= 1 && io >= 3 && pc >= 1) {
				char nb[16], id[60];
				ns_ip_str(nets[k], nb);
				snprintf(id, sizeof id, "design-segment:%s", nb);
				NsFinding *f = fnd_add(F, id, id, FK_SECURITY, AC_DESIGN, 2, 55, _("IoT／攝影機／印表機與伺服器、電腦在同一個網段（建議分段）"));
				if (f) {
					for (int i = 0; i < s->n && f->ndev < 6; i++) {
						uint32_t ip;
						int c = s->d[i]->cat;
						if (!ns_ip_parse(s->d[i]->ip, &ip) && (ip & 0xffffff00u) == nets[k] && (c == NS_CAT_CAMERA || c == NS_CAT_IOT || c == NS_CAT_PRINTER || c == NS_CAT_TV)) fnd_dev(f, s->d[i]);
					}
					snprintf(f->why, sizeof f->why, _("網段 %s/24 同時有 %d 台伺服器／NAS、%d 台電腦與 %d 台 IoT／攝影機／印表機。IoT 設備通常更新少、較易被入侵，被攻陷後可以直接連到伺服器與電腦。這是從設備類別分布推論的。"), nb, sv, pc, io);
					snprintf(f->how, sizeof f->how, "%s", _("把 IoT／攝影機放到獨立 VLAN，並用防火牆只允許它們連到需要的伺服器。"));
				}
			}
		}
	}
	int nconsumer = 0;
	for (int i = 0; i < s->n; i++) {
		NsDev *d = s->d[i];
		if ((d->flags & (NS_F_GW | NS_F_GONE | NS_F_SELF)) || !(d->cat == NS_CAT_ROUTER || d->cat == NS_CAT_AP)) continue;
		if (strcasestr(d->vendor, "TP-Link") || strcasestr(d->vendor, "D-Link") || strcasestr(d->vendor, "Netgear") || strcasestr(d->vendor, "Linksys") || strcasestr(d->vendor, "Tenda") || strcasestr(d->vendor, "ASUS") || strcasestr(d->vendor, "Mercusys")) {
			NsFinding *f = fnd_add(F, "design-consumer", "design-consumer", FK_SECURITY, AC_DESIGN, 3, 45, _("有線網路上出現消費級路由器／分享器（可能是未管理的設備）"));
			if (f) { fnd_dev(f, d); nconsumer++; snprintf(f->why, sizeof f->why, "%s", _("消費級分享器常被員工自己接進網路，可能開出第二個 DHCP 或無線網路，繞過公司的管理與防火牆。這是由 MAC 廠商與設備類型推論的。")); snprintf(f->how, sizeof f->how, "%s", _("確認它是誰接的、有沒有開 DHCP／無線；沒有核准就移除，或改成 AP 模式。")); }
		}
	}
	if (e->noffer == 1 && e->gw_ip[0] && strcmp(e->offers[0].server, e->gw_ip)) {
		NsDev *dh = nd_find_ip(s, e->offers[0].server);
		NsFinding *f = fnd_add(F, "design-dhcp-single", "design-dhcp-single", FK_SECURITY, AC_DESIGN, 2, 50, _("網段只有一台 DHCP 伺服器，而且不是預設閘道"));
		if (f) { if (dh) fnd_dev(f, dh); snprintf(f->why, sizeof f->why, _("唯一回應 Offer 的 DHCP 是 %s，不是閘道 %s。若這是你預期的獨立 DHCP 伺服器就沒問題；若它是不明設備，單點故障或被替換都會影響全網段。"), e->offers[0].server, e->gw_ip); snprintf(f->how, sizeof f->how, "%s", _("確認這台 DHCP 的身分，重要網段建議有備援。")); }
	}
	/* 無線（本機無線網卡被動掃描） */
	for (int i = 0; i < e->nwifi; i++) {
		NsWifiApX *w = &e->wifi[i];
		char id[100], t2[200];
		if (!strcmp(w->sec, "--") || !w->sec[0]) {
			snprintf(id, sizeof id, "wifi-open:%s", w->ssid);
			snprintf(t2, sizeof t2, _("開放的無線網路（沒有加密）：%s"), w->ssid[0] ? w->ssid : _("（隱藏）"));
			NsFinding *f = fnd_add(F, id, id, FK_SECURITY, AC_WIRELESS, 4, 85, t2);
			if (f) { snprintf(f->why, sizeof f->why, _("附近的基地台 %s（%s）沒有任何加密，連上它的設備流量可被旁人讀取。這是本機無線網卡被動看到的廣播，訊號 %d%%。若是訪客網路，請確認它與內部網路隔離。"), w->ssid, w->bssid, w->signal); snprintf(f->how, sizeof f->how, "%s", _("啟用 WPA2／WPA3；訪客網路用 captive portal 並隔離。")); snprintf(f->evidence, sizeof f->evidence, "BSSID %s  SSID %s  安全性 %s", w->bssid, w->ssid, w->sec); }
		} else if (strstr(w->sec, "WEP")) {
			snprintf(id, sizeof id, "wifi-wep:%s", w->bssid);
			snprintf(t2, sizeof t2, _("使用 WEP 的無線網路：%s"), w->ssid);
			NsFinding *f = fnd_add(F, id, id, FK_SECURITY, AC_WIRELESS, 4, 90, t2);
			if (f) { snprintf(f->why, sizeof f->why, "%s", _("WEP 幾分鐘內就能被破解，等於沒有加密。")); snprintf(f->how, sizeof f->how, "%s", _("改用 WPA2／WPA3。")); }
		} else if (strstr(w->sec, "WPA1") && !strstr(w->sec, "WPA2") && !strstr(w->sec, "WPA3")) {
			snprintf(id, sizeof id, "wifi-wpa1:%s", w->bssid);
			snprintf(t2, sizeof t2, _("僅 WPA（TKIP）的無線網路：%s"), w->ssid);
			NsFinding *f = fnd_add(F, id, id, FK_SECURITY, AC_WIRELESS, 3, 85, t2);
			if (f) { snprintf(f->why, sizeof f->why, "%s", _("WPA1／TKIP 已被淘汰，有已知弱點。")); snprintf(f->how, sizeof f->how, "%s", _("改用 WPA2-AES 或 WPA3。")); }
		}
		/* 同 SSID 不同 BSSID 且加密不同 → evil twin 跡象 */
		for (int j = i + 1; j < e->nwifi; j++)
			if (w->ssid[0] && !strcmp(w->ssid, e->wifi[j].ssid) && strcmp(w->sec, e->wifi[j].sec)) {
				snprintf(id, sizeof id, "wifi-twin:%s", w->ssid);
				snprintf(t2, sizeof t2, _("同名無線網路「%s」使用不同的加密方式（可能的偽造基地台）"), w->ssid);
				NsFinding *f = fnd_add(F, id, id, FK_SECURITY, AC_WIRELESS, 4, 50, t2);
				if (f) { snprintf(f->why, sizeof f->why, _("看到同一個 SSID 有 %s（%s）與 %s（%s）兩種加密設定。可能是同一個網路的不同基地台設定不一致，也可能是有人架設同名的偽造基地台（evil twin）。"), w->bssid, w->sec, e->wifi[j].bssid, e->wifi[j].sec); snprintf(f->how, sizeof f->how, "%s", _("對照你自己的基地台清單，確認每個 BSSID 都是你的；不認得的請找出它的位置。")); }
			}
	}
	/* 資訊洩漏與無法判斷的項目（資訊級，不計分） */
	if (e->lldp_seen > 0) {
		NsFinding *f = fnd_add(F, "infra-lldp", "infra-lldp", FK_SECURITY, AC_DESIGN, 1, 70, _("網路設備在這個網段廣播 LLDP／CDP（設備資訊可被同網段看到）"));
		if (f) { snprintf(f->why, sizeof f->why, "%s", _("LLDP／CDP 會公布交換器的型號、軟體版本與埠名稱，對攻擊者很有用。")); snprintf(f->how, sizeof f->how, "%s", _("在連接使用者的埠上關閉 LLDP／CDP。")); }
	}
	NsFinding *dai = fnd_add(F, "infra-dai", "infra-dai", FK_SECURITY, AC_DESIGN, 1, 0, _("DHCP snooping／動態 ARP 檢測：無法從網路上直接判斷"));
	if (dai) { snprintf(dai->why, sizeof dai->why, "%s", _("這些是交換器上的防護，從一般電腦看不到。本工具無法判斷是否啟用。")); snprintf(dai->how, sizeof dai->how, "%s", _("登入交換器查看：show ip dhcp snooping、show ip arp inspection（Cisco 類指令，其他廠牌請查對應設定）。")); }
	int pub_dns = 0;
	for (int i = 0; i < e->ndns; i++) { uint32_t a; if (!ns_ip_parse(e->dns[i], &a) && !ns_ip_private(a)) pub_dns = 1; }
	if (pub_dns && e->gw_ip[0]) {
		NsFinding *f = fnd_add(F, "infra-dns", "infra-dns", FK_SECURITY, AC_DESIGN, 1, 60, _("本機的 DNS 直接指向外部伺服器（沒有經過內部 DNS／閘道）"));
		if (f) { snprintf(f->why, sizeof f->why, "%s", _("本機從 DHCP 或手動設定拿到公共 DNS。若網路有內部 DNS 或過濾服務，這會繞過它們；若是被導向不明 DNS，可能是 DHCP 被竄改。")); snprintf(f->how, sizeof f->how, "%s", _("確認這個 DNS 是你預期的。")); }
	}
	(void)n_upnp;
}

void find_all(NsDevs *s, NsDevs *prev, const Policy *pol, NsFindings *F)
{
	memset(F, 0, sizeof *F);
	find_conflicts(s, F);
	find_anomalies(s, prev, F);
	find_policy(s, pol, prev, F);
	find_packets(s, F);
	find_assess(s, F);
	time_t now = time(NULL);
	/* 去重：政策違規已經包含的埠，安全評估的同類項目不再另外扣分 */
	for (int i = 0; i < F->n; i++) {
		NsFinding *f = &F->f[i];
		if (f->kind == FK_SECURITY && f->cat == AC_MGMT && (!strcmp(f->id, "sec-telnet") || !strcmp(f->id, "sec-ftp"))) {
			int port = !strcmp(f->id, "sec-telnet") ? 23 : 21;
			int all = 1;
			for (int k = 0; k < f->ndev; k++) { NsDev *d = f->macs[k][0] ? nd_find_mac(s, f->macs[k]) : nd_find_ip(s, f->ips[k]); if (!d || !d->pol_bad || !nd_find_port(d, port, 0)) all = 0; }
			if (all && f->ndev) { f->ignored = 2; ns_cpy(f->ign_why, sizeof f->ign_why, _("已併入埠政策違規（不重複計分）")); }
		}
		find_where_of(f, s);
		/* 使用者忽略 */
		char key[100], why[100];
		snprintf(key, sizeof key, "finding:%s", f->id);
		if (!f->ignored && store_ignore_has(key, now, why, sizeof why)) { f->ignored = 1; ns_cpy(f->ign_why, sizeof f->ign_why, why); }
		/* 設備被「標為正常」：只忽略異常類 */
		if (f->kind == FK_ANOMALY && f->ndev) { snprintf(key, sizeof key, "anomaly:%s", f->macs[0][0] ? f->macs[0] : f->ips[0]); if (store_ignore_has(key, now, why, sizeof why)) { f->ignored = 1; ns_cpy(f->ign_why, sizeof f->ign_why, why); } }
	}
	/* 依嚴重度排序（同嚴重度：衝突 > 封包 > 政策 > 異常 > 安全） */
	for (int i = 1; i < F->n; i++) {
		NsFinding t = F->f[i];
		int j = i - 1;
		while (j >= 0 && (F->f[j].ignored > t.ignored || (F->f[j].ignored == t.ignored && (F->f[j].sev < t.sev || (F->f[j].sev == t.sev && F->f[j].conf < t.conf))))) { F->f[j + 1] = F->f[j]; j--; }
		F->f[j + 1] = t;
	}
}

/* ---------------------------------------------------------------- 找空 IP、規劃、為何連不上 */
static int arp_has(const char *ip)
{
	char *t = ns_read_file("/proc/net/arp", NULL);
	int r = 0;
	if (!t) return 0;
	for (char *l = strchr(t, '\n'); l && *l;) {
		l++;
		char a[64], hw[64], dv[32], mk[32];
		int ty, fl;
		if (sscanf(l, "%63s 0x%x 0x%x %63s %31s %31s", a, &ty, &fl, hw, mk, dv) == 6 && !strcmp(a, ip) && (fl & 2)) r = 1;
		l = strchr(l, '\n');
	}
	free(t);
	return r;
}
static int touch_tcp(const char *ip, int port, int ms, int *refused)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
	if (!ns_ip_allowed_str(ip) || inet_pton(AF_INET, ip, &a.sin_addr) != 1) return 0;
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) return 0;
	int r = connect(fd, (struct sockaddr *)&a, sizeof a), ok = 0;
	if (refused) *refused = 0;
	if (r == 0) ok = 1;
	else if (errno == EINPROGRESS) {
		struct pollfd pf = { fd, POLLOUT, 0 };
		if (poll(&pf, 1, ms) > 0) { int e = 0; socklen_t l = sizeof e; getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l); if (!e) ok = 1; else if (e == ECONNREFUSED && refused) *refused = 1; }
	} else if (errno == ECONNREFUSED && refused) *refused = 1;
	close(fd);
	return ok;
}
static int ip_in_use(const char *ip)
{
	int ref = 0;
	if (probe_ping(ip, 500, NULL)) return 1;
	touch_tcp(ip, 9, 400, &ref);
	touch_tcp(ip, 80, 300, &ref);
	if (ref) return 1;
	return arp_has(ip);
}
int free_ip_find(NsDevs *s, const NsCidr *r, int count, NsFreeIp *out, int use_helper, const char *iface)
{
	(void)use_helper; (void)iface;
	uint32_t m = r->prefix ? ~(0xffffffffu >> r->prefix) : 0, first = r->base + 1, last = (r->base | ~m) - 1;
	uint32_t ra = 0, rb = 0;
	char r1[40], r2[40];
	const char *rg = ns_conf_get("netscan.dhcp_range", "");
	int have_rg = rg[0] && sscanf(rg, "%39[^-]-%39s", r1, r2) == 2 && !ns_ip_parse(r1, &ra) && !ns_ip_parse(r2, &rb);
	int n = 0;
	for (uint32_t ip = last; ip >= first && n < count && ip > r->base; ip--) {
		char b[16];
		ns_ip_str(ip, b);
		if (nd_find_ip(s, b)) continue;
		if (have_rg && ip >= ra && ip <= rb) continue;
		if (!strcmp(b, s->env.gw_ip) || !strcmp(b, s->env.self_ip)) continue;
		if ((ip & 255) < 2 || (ip & 255) > 254) continue;
		if (ip_in_use(b)) continue;
		ns_cpy(out[n].ip, sizeof out[n].ip, b);
		out[n].how = 1;
		n++;
		if (ip == 0) break;
	}
	return n;
}
int ip_plan_text(NsDevs *s, char *out, size_t n, int csv)
{
	size_t o = 0;
	uint32_t nets[16];
	int nn = 0;
	for (int i = 0; i < s->n; i++) {
		uint32_t ip;
		if (ns_ip_parse(s->d[i]->ip, &ip)) continue;
		uint32_t net = ip & 0xffffff00u;
		int dup = 0;
		for (int k = 0; k < nn; k++) if (nets[k] == net) dup = 1;
		if (!dup && nn < 16) nets[nn++] = net;
	}
	const char *rg = ns_conf_get("netscan.dhcp_range", "");
	uint32_t ra = 0, rb = 0;
	char r1[40], r2[40];
	int have_rg = rg[0] && sscanf(rg, "%39[^-]-%39s", r1, r2) == 2 && !ns_ip_parse(r1, &ra) && !ns_ip_parse(r2, &rb);
	if (csv) o += (size_t)snprintf(out + o, n - o, "subnet,ip,status,name,mac,vendor\n");
	for (int k = 0; k < nn; k++) {
		char nb[16];
		ns_ip_str(nets[k], nb);
		int used = 0, dyn = 0, stat = 0;
		for (int i = 0; i < s->n; i++) {
			uint32_t ip;
			if (ns_ip_parse(s->d[i]->ip, &ip) || (ip & 0xffffff00u) != nets[k] || (s->d[i]->flags & NS_F_GONE)) continue;
			used++;
			int in_dhcp = have_rg && ip >= ra && ip <= rb;
			if (in_dhcp) dyn++; else stat++;
			if (csv) o += (size_t)snprintf(out + o, n - o, "%s/24,%s,%s,%s,%s,%s\n", nb, s->d[i]->ip, in_dhcp ? "dhcp" : "static", s->d[i]->name, s->d[i]->mac, s->d[i]->vendor);
		}
		if (!csv) {
			o += (size_t)snprintf(out + o, n - o, _("%s/24：已用 %d、靜態或範圍外 %d、DHCP 範圍內 %d、空閒 %d"), nb, used, stat, dyn, 254 - used);
			if (have_rg) o += (size_t)snprintf(out + o, n - o, _("（DHCP 範圍 %s）"), rg);
			o += (size_t)snprintf(out + o, n - o, "\n");
			/* 連續空閒區段（前 5 個） */
			int shown = 0, runs = 0;
			uint32_t rs = 0, rl = 0;
			for (uint32_t h = 2; h <= 255 && shown < 5; h++) {
				char b[16];
				ns_ip_str(nets[k] + h, b);
				int free_ = h < 255 && !nd_find_ip(s, b) && strcmp(b, s->env.gw_ip);
				if (free_) { if (!rl) rs = h; rl++; }
				if ((!free_ || h == 255) && rl) { if (rl >= 3) { o += (size_t)snprintf(out + o, n - o, "  空閒區段 .%u–.%u（%u 個）\n", rs, rs + rl - 1, rl); shown++; } rl = 0; runs++; }
			}
			(void)runs;
		}
	}
	if (!nn) o += (size_t)snprintf(out + o, n - o, "%s\n", _("沒有資料（請先掃描）"));
	return (int)o;
}
int why_unreachable(const char *ip, NsDevs *s, NsWhyStep *w, int max)
{
	int n = 0;
	uint32_t t;
#define STEP(okv, st, ...) do { if (n < max) { w[n].ok = (okv); snprintf(w[n].step, sizeof w[n].step, "%s", (st)); snprintf(w[n].detail, sizeof w[n].detail, __VA_ARGS__); n++; } } while (0)
	if (ns_ip_parse(ip, &t) || !ns_ip_private(t)) { STEP(0, _("位址檢查"), "%s", _("只能檢查私有網段內的位址")); return n; }
	NsIface ifs[8];
	int ni = ns_ifaces(ifs, 8), same = 0;
	char gw[16] = "";
	for (int i = 0; i < ni; i++) if ((t & ~(0xffffffffu >> ifs[i].prefix)) == ifs[i].net) same = 1;
	NsDevs tmp;
	(void)tmp;
	STEP(same, _("同網段檢查"), "%s", same ? _("這個 IP 和本機在同一個網段，可以直接用 ARP 找到") : _("這個 IP 不在本機任何網卡的網段內：要經過閘道，請確認閘道設定；若設備本身的遮罩或網段設錯（例如 192.168.0.x 接到 192.168.1.x 網路）也會這樣"));
	char *rt = ns_read_file("/proc/net/route", NULL);
	if (rt) { for (char *l = strtok(rt, "\n"); l; l = strtok(NULL, "\n")) { char ifn[32]; unsigned dst, gwv; if (sscanf(l, "%31s %x %x", ifn, &dst, &gwv) == 3 && dst == 0 && gwv) { snprintf(gw, sizeof gw, "%u.%u.%u.%u", gwv & 255, (gwv >> 8) & 255, (gwv >> 16) & 255, gwv >> 24); break; } } free(rt); }
	int gwok = gw[0] ? probe_ping(gw, 800, NULL) : 0;
	STEP(gwok, _("閘道可達"), gw[0] ? (gwok ? _("預設閘道 %s 有回應") : _("預設閘道 %s 沒有回應（可能擋 ping，或閘道本身有問題）")) : "%s", gw[0] ? gw : _("本機沒有預設閘道"));
	int ref = 0, tcpok = 0;
	static const int pp[] = { 80, 443, 22, 445, 3389 };
	int timeouts = 0;
	for (size_t i = 0; i < LEN_(pp); i++) { int r = 0; if (touch_tcp(ip, pp[i], 600, &r)) tcpok = 1; if (r) ref = 1; else if (!tcpok) timeouts++; }
	int arp = arp_has(ip);
	STEP(arp, _("ARP（二層）"), "%s", arp ? _("找到 MAC 位址，設備在網路上而且回應 ARP") : _("沒有 ARP 回應：設備可能關機、拔線、接錯網路孔、被交換器埠安全封鎖，或 IP 設錯"));
	int ping = probe_ping(ip, 800, NULL);
	STEP(ping, _("ICMP ping"), "%s", ping ? _("ping 有回應") : (arp ? _("ARP 有但 ping 沒回應：設備或防火牆擋掉 ping（正常的防護，不代表壞了）") : _("ping 沒回應")));
	STEP(tcpok || ref, _("TCP 埠"), "%s", tcpok ? _("有開放的埠，服務正常") : ref ? _("有埠回應「拒絕」：設備活著，只是那些服務沒開") : (arp ? _("全部逾時、沒有拒絕：防火牆丟棄封包的跡象（過濾而非關閉）") : _("沒有任何回應")));
	NsDev *d = nd_find_ip(s, ip);
	int conflict = d && (d->flags & NS_F_CONFLICT);
	STEP(!conflict, _("IP 衝突"), "%s", conflict ? _("這個 IP 有衝突紀錄（兩個 MAC 搶用），請看衝突頁") : _("最近一次掃描沒有發現衝突"));
	if (!n) return 0;
	return n;
#undef STEP
}

/* ---------------------------------------------------------------- 本機側修復（預設只顯示建議） */
static int run_argv(char *const *argv, char *out, size_t n)
{
	int pfd[2];
	if (pipe(pfd)) return -1;
	pid_t pid = fork();
	if (pid == 0) { dup2(pfd[1], 1); dup2(pfd[1], 2); close(pfd[0]); execvp(argv[0], argv); _exit(127); }
	close(pfd[1]);
	size_t o = 0;
	ssize_t r;
	while (o + 1 < n && (r = read(pfd[0], out + o, n - 1 - o)) > 0) o += (size_t)r;
	out[o] = 0;
	close(pfd[0]);
	int st = 0;
	waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static int active_con(char *con, size_t cn, char *dev, size_t dn)
{
	char *o = pm_run_ns("LC_ALL=C nmcli -t -f NAME,DEVICE,TYPE connection show --active 2>/dev/null");
	int r = -1;
	if (o) {
		for (char *l = strtok(o, "\n"); l; l = strtok(NULL, "\n")) {
			char *a = strchr(l, ':');
			if (!a) continue;
			*a++ = 0;
			char *b = strchr(a, ':');
			if (!b) continue;
			*b++ = 0;
			if (!strncmp(b, "802-3", 5) || !strncmp(b, "802-11", 6) || !strncmp(b, "ethernet", 8) || !strncmp(b, "wifi", 4)) { ns_cpy(con, cn, l); ns_cpy(dev, dn, a); r = 0; break; }
		}
		free(o);
	}
	return r;
}
int local_fix_plan(const char *kind, char *out, size_t n)
{
	char con[100] = "", dev[40] = "";
	if (active_con(con, sizeof con, dev, sizeof dev)) { snprintf(out, n, "%s", _("找不到使用中的網路連線（沒有 NetworkManager？）")); return -1; }
	if (!strcmp(kind, "renew")) { snprintf(out, n, _("將會執行：\n  nmcli device reapply %s\n（重新套用連線設定，等於重新向 DHCP 要一個 IP；只改變本機，不碰其他設備）"), dev); return 0; }
	if (!strncmp(kind, "static:", 7)) {
		const char *ip = kind + 7;
		uint32_t a;
		if (ns_ip_parse(ip, &a) || !ns_ip_private(a)) { snprintf(out, n, "%s", _("要改成的 IP 不合法或不是私有位址")); return -1; }
		snprintf(out, n, _("將會先用 ARP／ping 確認 %s 沒有人在用，然後執行：\n  nmcli connection modify \"%s\" ipv4.method manual ipv4.addresses %s/24\n  nmcli connection up \"%s\"\n（只改變本機的連線設定；網路會短暫中斷）"), ip, con, ip, con);
		return 0;
	}
	return -1;
}
int local_fix_apply(const char *kind, char *out, size_t n)
{
	const char *w = getenv("POMELO_NETSCAN_FIX_WRITE");
	if (!w || strcmp(w, "1")) { snprintf(out, n, "%s", _("修改本機網路的功能預設關閉（設定 POMELO_NETSCAN_FIX_WRITE=1 才會啟用）；目前只顯示建議。")); return -2; }
	int dry = getenv("POMELO_NETSCAN_DRYRUN") && !strcmp(getenv("POMELO_NETSCAN_DRYRUN"), "1");
	char con[100], dev[40];
	if (active_con(con, sizeof con, dev, sizeof dev)) { snprintf(out, n, "%s", _("找不到使用中的網路連線")); return -1; }
	if (!strcmp(kind, "renew")) {
		char *av[] = { "nmcli", "device", "reapply", dev, NULL };
		if (dry) { snprintf(out, n, "DRYRUN: nmcli device reapply %s", dev); return 0; }
		return run_argv(av, out, n);
	}
	if (!strncmp(kind, "static:", 7)) {
		const char *ip = kind + 7;
		uint32_t a;
		if (ns_ip_parse(ip, &a) || !ns_ip_private(a)) { snprintf(out, n, "%s", _("IP 不合法")); return -1; }
		if (ip_in_use(ip)) { snprintf(out, n, _("%s 已經有人在用，不套用"), ip); return -3; }
		char addr[40];
		snprintf(addr, sizeof addr, "%s/24", ip);
		char *a1[] = { "nmcli", "connection", "modify", con, "ipv4.method", "manual", "ipv4.addresses", addr, NULL };
		char *a2[] = { "nmcli", "connection", "up", con, NULL };
		if (dry) { snprintf(out, n, "DRYRUN: nmcli connection modify \"%s\" ipv4.method manual ipv4.addresses %s ; nmcli connection up \"%s\"", con, addr, con); return 0; }
		int r = run_argv(a1, out, n);
		if (r == 0) r = run_argv(a2, out, n);
		return r;
	}
	return -1;
}

/* ---------------------------------------------------------------- 衝突歷史 */
int conflict_hist_update(const NsFindings *F, int *nopen)
{
	char p[700];
	snprintf(p, sizeof p, "%s/conflicts.log", ns_data_dir());
	char *t = ns_read_file(p, NULL);
	size_t cap = (t ? strlen(t) : 0) + (size_t)F->n * 260 + 64, o = 0;
	char *out = malloc(cap);
	if (!out) { free(t); return -1; }
	out[0] = 0;
	time_t now = time(NULL);
	int open = 0;
	char *seen = calloc((size_t)F->n + 1, 1);
	if (t) for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) {
		char id[80], title[160] = "";
		long first = 0, last = 0, res = 0;
		char *c1 = strchr(l, '\t');
		if (!c1) continue;
		*c1 = 0;
		ns_cpy(id, sizeof id, l);
		if (sscanf(c1 + 1, "%ld\t%ld\t%ld\t%159[^\n]", &first, &last, &res, title) < 3) continue;
		int cur = -1;
		for (int i = 0; i < F->n; i++) if (F->f[i].kind == FK_CONFLICT && !F->f[i].ignored && !strcmp(F->f[i].id, id)) cur = i;
		if (cur >= 0 && !res) { last = now; seen[cur] = 1; open++; }
		else if (cur < 0 && !res) res = now;
		else if (cur >= 0 && res) { o += (size_t)snprintf(out + o, cap - o, "%s\t%ld\t%ld\t%ld\t%s\n", id, first, last, res, title); continue; }
		o += (size_t)snprintf(out + o, cap - o, "%s\t%ld\t%ld\t%ld\t%s\n", id, first, last, res, title);
	}
	for (int i = 0; i < F->n; i++)
		if (F->f[i].kind == FK_CONFLICT && !F->f[i].ignored && !seen[i]) {
			o += (size_t)snprintf(out + o, cap - o, "%s\t%ld\t%ld\t0\t%s\n", F->f[i].id, (long)now, (long)now, F->f[i].title);
			open++;
		}
	int r = ns_atomic_write(p, out, o);
	if (nopen) *nopen = open;
	free(out); free(t); free(seen);
	return r;
}
int conflict_hist_list(char *out, size_t n)
{
	char p[700];
	snprintf(p, sizeof p, "%s/conflicts.log", ns_data_dir());
	char *t = ns_read_file(p, NULL);
	size_t o = 0;
	out[0] = 0;
	if (!t) { snprintf(out, n, "%s", _("還沒有衝突紀錄")); return 0; }
	int c = 0;
	for (char *l = strtok(t, "\n"); l && o + 300 < n; l = strtok(NULL, "\n")) {
		char id[80], title[160] = "";
		long first, last, res;
		char *c1 = strchr(l, '\t');
		if (!c1) continue;
		*c1 = 0;
		ns_cpy(id, sizeof id, l);
		if (sscanf(c1 + 1, "%ld\t%ld\t%ld\t%159[^\n]", &first, &last, &res, title) < 3) continue;
		char a[32], b[32];
		struct tm tm;
		time_t ta = first, tb = res ? res : last;
		localtime_r(&ta, &tm); strftime(a, sizeof a, "%m-%d %H:%M", &tm);
		localtime_r(&tb, &tm); strftime(b, sizeof b, "%m-%d %H:%M", &tm);
		long dur = (res ? res : last) - first;
		o += (size_t)snprintf(out + o, n - o, "%s  %s  %s（%s，持續 %ld 分）\n", a, res ? _("已解除") : _("進行中"), title, res ? b : _("至今"), dur / 60);
		c++;
	}
	free(t);
	return c;
}
