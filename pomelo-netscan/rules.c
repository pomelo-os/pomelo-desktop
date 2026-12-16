/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rules.c — 常見埠表、作業系統推斷規則表、設備分類規則表、型號融合
 *
 * 規則是資料（條件→標籤→權重），不是程式邏輯。權重 0～100 是「這條證據單獨成立時有幾成把握」，
 * 同一標籤的多條證據用 noisy-or 合併：conf = 1 − Π(1 − w)，上限 97%。證據不足（最高 < 30%）就顯示「無法判斷」。
 *
 * 條件語法（用 & 連接，全部成立才算）：
 *   ttl=64          推測的初始 TTL（觀察到的 TTL 往上取 64／128／255）
 *   port=445,3389   這些 TCP 埠全部開放          noport=80  這個埠沒開
 *   ev=SSH/banner~Ubuntu   某來源／欄位（* 代表任何欄位）包含字串（不分大小寫）
 *   any~字串        任一條證據含字串     vendor~字串    MAC 廠商含字串     name~字串   主機名稱含字串
 *   gw=1            是預設閘道
 */
#include "ns.h"
#include <ctype.h>

/* ---------------------------------------------------------------- 埠表 */
static const struct { uint16_t port; uint8_t udp; const char *name, *purpose; uint8_t common; } ports[] = {
	{ 21, 0, "ftp", N_("檔案傳輸"), 1 }, { 22, 0, "ssh", N_("遠端登入（加密）"), 1 }, { 23, 0, "telnet", N_("遠端登入（明文，不建議）"), 1 },
	{ 25, 0, "smtp", N_("寄信"), 1 }, { 53, 0, "dns", N_("網域名稱"), 1 }, { 53, 1, "dns", N_("網域名稱"), 1 },
	{ 67, 1, "dhcp", N_("DHCP 伺服器"), 1 }, { 69, 1, "tftp", N_("簡易檔案傳輸"), 0 }, { 80, 0, "http", N_("網頁"), 1 },
	{ 81, 0, "http-alt", N_("網頁（替代埠）"), 0 }, { 88, 0, "kerberos", N_("Kerberos 驗證"), 1 }, { 110, 0, "pop3", N_("收信"), 1 },
	{ 111, 0, "rpcbind", N_("遠端程序呼叫（NFS 用）"), 1 }, { 123, 1, "ntp", N_("校時"), 1 }, { 135, 0, "msrpc", N_("Windows 遠端程序呼叫"), 1 },
	{ 137, 1, "netbios-ns", N_("NetBIOS 名稱"), 1 }, { 139, 0, "netbios-ssn", N_("NetBIOS 工作階段"), 1 }, { 143, 0, "imap", N_("收信（IMAP）"), 1 },
	{ 161, 1, "snmp", N_("網路管理（SNMP）"), 1 }, { 179, 0, "bgp", N_("BGP 路由"), 0 }, { 389, 0, "ldap", N_("目錄服務"), 1 },
	{ 427, 0, "svrloc", N_("服務定位"), 0 }, { 443, 0, "https", N_("網頁（加密）"), 1 }, { 445, 0, "smb", N_("檔案分享（SMB）"), 1 },
	{ 465, 0, "smtps", N_("寄信（加密）"), 1 }, { 500, 1, "ike", N_("VPN（IKE）"), 0 }, { 502, 0, "modbus", N_("工業控制（Modbus）"), 0 },
	{ 514, 0, "syslog", N_("系統日誌／rsh"), 1 }, { 515, 0, "lpd", N_("列印（LPD）"), 1 }, { 548, 0, "afp", N_("檔案分享（AFP）"), 1 },
	{ 554, 0, "rtsp", N_("串流（攝影機）"), 1 }, { 587, 0, "submission", N_("寄信（提交）"), 1 }, { 631, 0, "ipp", N_("網路列印（IPP／CUPS）"), 1 },
	{ 636, 0, "ldaps", N_("目錄服務（加密）"), 0 }, { 646, 0, "ldp", N_("MPLS"), 0 }, { 873, 0, "rsync", N_("檔案同步"), 1 },
	{ 902, 0, "vmware-auth", N_("VMware 管理"), 0 }, { 989, 0, "ftps-data", N_("FTPS 資料"), 0 }, { 990, 0, "ftps", N_("FTPS"), 0 },
	{ 993, 0, "imaps", N_("收信（IMAP 加密）"), 1 }, { 995, 0, "pop3s", N_("收信（POP3 加密）"), 1 }, { 1080, 0, "socks", N_("SOCKS 代理"), 0 },
	{ 1194, 0, "openvpn", N_("OpenVPN"), 0 }, { 1433, 0, "mssql", N_("Microsoft SQL Server"), 1 }, { 1521, 0, "oracle", N_("Oracle 資料庫"), 1 },
	{ 1701, 0, "l2tp", N_("L2TP"), 0 }, { 1723, 0, "pptp", N_("PPTP VPN"), 1 }, { 1883, 0, "mqtt", N_("MQTT（物聯網）"), 1 },
	{ 1900, 1, "ssdp", N_("UPnP 裝置探索"), 1 }, { 2049, 0, "nfs", N_("NFS 檔案分享"), 1 }, { 2082, 0, "cpanel", N_("cPanel"), 0 },
	{ 2375, 0, "docker", N_("Docker API（未加密）"), 0 }, { 2376, 0, "docker-tls", N_("Docker API（加密）"), 0 }, { 3000, 0, "http-dev", N_("開發用網頁"), 0 },
	{ 3128, 0, "squid", N_("網頁代理"), 0 }, { 3260, 0, "iscsi", N_("iSCSI 儲存"), 0 }, { 3306, 0, "mysql", N_("MySQL／MariaDB"), 1 },
	{ 3389, 0, "rdp", N_("Windows 遠端桌面"), 1 }, { 3478, 1, "stun", N_("STUN／語音"), 0 }, { 3689, 0, "daap", N_("iTunes 分享"), 0 },
	{ 3702, 1, "ws-discovery", N_("WS-Discovery"), 0 }, { 4443, 0, "https-alt", N_("網頁（加密，替代埠）"), 0 }, { 4500, 1, "ipsec-nat", N_("IPsec NAT-T"), 0 },
	{ 5000, 0, "upnp-http", N_("網頁／NAS／UPnP"), 1 }, { 5001, 0, "synology-https", N_("NAS 管理（加密）"), 0 }, { 5060, 0, "sip", N_("網路電話（SIP）"), 1 },
	{ 5061, 0, "sips", N_("網路電話（加密）"), 0 }, { 5222, 0, "xmpp", N_("即時通訊"), 0 }, { 5353, 1, "mdns", N_("mDNS 名稱探索"), 1 },
	{ 5357, 0, "wsd", N_("Windows 網路裝置探索"), 0 }, { 5432, 0, "postgres", N_("PostgreSQL"), 1 }, { 5555, 0, "adb", N_("Android 偵錯橋（不建議對外）"), 0 },
	{ 5601, 0, "kibana", N_("Kibana"), 0 }, { 5672, 0, "amqp", N_("RabbitMQ"), 0 }, { 5900, 0, "vnc", N_("VNC 遠端桌面"), 1 },
	{ 5985, 0, "winrm", N_("Windows 遠端管理"), 1 }, { 5986, 0, "winrm-tls", N_("Windows 遠端管理（加密）"), 0 }, { 6379, 0, "redis", N_("Redis"), 1 },
	{ 6443, 0, "k8s-api", N_("Kubernetes API"), 0 }, { 7547, 0, "tr-069", N_("路由器遠端管理（TR-069）"), 0 }, { 8000, 0, "http-alt", N_("網頁（替代埠）"), 1 },
	{ 8008, 0, "chromecast", N_("Chromecast／網頁"), 1 }, { 8009, 0, "googlecast", N_("Google Cast"), 0 }, { 8080, 0, "http-proxy", N_("網頁（替代埠）"), 1 },
	{ 8081, 0, "http-alt", N_("網頁（替代埠）"), 0 }, { 8083, 0, "http-alt", N_("網頁（替代埠）"), 0 }, { 8086, 0, "influxdb", N_("InfluxDB"), 0 },
	{ 8088, 0, "http-alt", N_("網頁（替代埠）"), 0 }, { 8123, 0, "homeassistant", N_("Home Assistant"), 0 }, { 8200, 0, "dlna", N_("DLNA 媒體伺服器"), 0 },
	{ 8291, 0, "winbox", N_("MikroTik Winbox"), 0 }, { 8443, 0, "https-alt", N_("網頁（加密，替代埠）"), 1 }, { 8472, 1, "vxlan", N_("VXLAN"), 0 },
	{ 8554, 0, "rtsp-alt", N_("串流（攝影機）"), 0 }, { 8728, 0, "routeros-api", N_("MikroTik API"), 0 }, { 8883, 0, "mqtts", N_("MQTT（加密）"), 1 },
	{ 8888, 0, "http-alt", N_("網頁（替代埠）"), 0 }, { 9000, 0, "http-alt", N_("網頁（替代埠）"), 0 }, { 9090, 0, "http-alt", N_("網頁／管理（替代埠）"), 0 },
	{ 9100, 0, "jetdirect", N_("印表機直接列印（JetDirect）"), 1 }, { 9200, 0, "elasticsearch", N_("Elasticsearch"), 1 }, { 9443, 0, "https-alt", N_("網頁（加密，替代埠）"), 0 },
	{ 10000, 0, "webmin", N_("Webmin"), 0 }, { 10001, 0, "ubnt-discovery", N_("Ubiquiti 探索"), 0 }, { 11211, 0, "memcached", N_("Memcached"), 0 },
	{ 17500, 0, "dropbox", N_("Dropbox 區網同步"), 0 }, { 27017, 0, "mongodb", N_("MongoDB"), 1 }, { 32400, 0, "plex", N_("Plex 媒體伺服器"), 0 },
	{ 34567, 0, "xmeye", N_("攝影機（XMEye 類）"), 0 }, { 37777, 0, "dahua-dvr", N_("攝影機／錄影機（Dahua）"), 1 }, { 49152, 0, "upnp", N_("UPnP 裝置描述"), 0 },
	{ 50000, 0, "db2-sap", N_("DB2／網頁管理"), 0 }, { 5004, 0, "rtp", N_("RTP 串流"), 0 }, { 6667, 0, "irc", N_("IRC"), 0 }, { 7000, 0, "airplay", N_("AirPlay"), 0 },
	{ 7070, 0, "realserver", N_("串流伺服器"), 0 }, { 8010, 0, "http-alt", N_("網頁（替代埠）"), 0 }, { 8090, 0, "http-alt", N_("網頁（替代埠）"), 0 },
};
const char *ns_port_name(int port, int udp) { for (size_t i = 0; i < LEN_(ports); i++) if (ports[i].port == port && ports[i].udp == udp) return ports[i].name; return ""; }
const char *ns_port_purpose(int port)
{
	for (size_t i = 0; i < LEN_(ports); i++) if (ports[i].port == port) return _(ports[i].purpose);
	return "";
}
int ns_port_common(uint16_t *out, int max)
{
	int n = 0;
	for (size_t i = 0; i < LEN_(ports) && n < max; i++) if (!ports[i].udp) out[n++] = ports[i].port;
	return n;
}
/* 前 1000 個：常見埠＋ 1–1024＋各種常見管理埠（不是 nmap 的資料，是自己整理的近似集合） */
static int add_range(uint16_t *o, int n, int max, int a, int b)
{
	for (int p = a; p <= b && n < max; p++) { int dup = 0; for (int i = 0; i < n; i++) if (o[i] == p) { dup = 1; break; } if (!dup) o[n++] = (uint16_t)p; }
	return n;
}
int ns_port_list(const char *spec, uint16_t *out, int max)
{
	if (!spec || !*spec || !strcmp(spec, "common")) return ns_port_common(out, max);
	int n = 0;
	if (!strcmp(spec, "top1000")) {
		n = ns_port_common(out, max);
		n = add_range(out, n, max, 1, 1024);
		for (size_t i = 0; i < LEN_(ports); i++) if (!ports[i].udp) n = add_range(out, n, max, ports[i].port, ports[i].port);
		n = add_range(out, n, max, 5000, 5100);
		return n > 1000 ? 1000 : n;
	}
	char t[256];
	ns_cpy(t, sizeof t, spec);
	for (char *tok = strtok(t, ","); tok; tok = strtok(NULL, ",")) {
		int a, b;
		if (sscanf(tok, "%d-%d", &a, &b) == 2) { if (a < 1 || b > 65535 || a > b) return -1; n = add_range(out, n, max, a, b); }
		else if (sscanf(tok, "%d", &a) == 1) { if (a < 1 || a > 65535) return -1; n = add_range(out, n, max, a, a); }
		else return -1;
	}
	return n;
}

/* ---------------------------------------------------------------- 規則引擎 */
typedef struct { const char *cond; const char *label; const char *detail; int w; const char *why; } Rule;

int ns_ttl_initial(int ttl) { return ttl <= 0 ? 0 : ttl <= 64 ? 64 : ttl <= 128 ? 128 : 255; }

static int port_open(const NsDev *d, int p) { for (int i = 0; i < d->nport; i++) if (d->ports[i].port == p && !d->ports[i].udp) return 1; return 0; }
static int ev_has(const NsDev *d, const char *src, const char *key, const char *sub)
{
	for (int i = 0; i < d->nev; i++) {
		if (src && *src && strcmp(src, "*") && strcmp(d->ev[i].src, src)) continue;
		if (key && *key && strcmp(key, "*") && strcmp(d->ev[i].key, key)) continue;
		if (strcasestr(d->ev[i].val, sub)) return 1;
	}
	return 0;
}
static int cond_one(const NsDev *d, char *tok);
int ns_cond_match(const NsDev *d, const char *cond)
{
	char t[240], *sp;
	ns_cpy(t, sizeof t, cond);
	for (char *tok = strtok_r(t, "&", &sp); tok; tok = strtok_r(NULL, "&", &sp)) {
		int neg = 0;
		if (*tok == '!') { neg = 1; tok++; }
		if (cond_one(d, tok) == neg) return 0;
	}
	return 1;
}
static int cond_match(const NsDev *d, const char *cond) { return ns_cond_match(d, cond); }
/* 單一條件：1 成立、0 不成立 */
static int cond_one(const NsDev *d, char *tok)
{
	{
		if (!strncmp(tok, "ttl=", 4)) { if (!d->ttl || ns_ttl_initial(d->ttl) != atoi(tok + 4)) return 0; }
		else if (!strncmp(tok, "port=", 5)) { char *s = tok + 5; for (char *p = strtok_r(s, ",", &s); p; p = strtok_r(NULL, ",", &s)) if (!port_open(d, atoi(p))) return 0; }
		else if (!strncmp(tok, "noport=", 7)) { if (port_open(d, atoi(tok + 7))) return 0; }
		else if (!strncmp(tok, "ev=", 3)) {
			char *tl = strchr(tok + 3, '~');
			if (!tl) return 0;
			*tl = 0;
			char *sl = strchr(tok + 3, '/');
			const char *src = tok + 3, *key = "*";
			if (sl) { *sl = 0; key = sl + 1; }
			if (!ev_has(d, src, key, tl + 1)) return 0;
		}
		else if (!strncmp(tok, "any~", 4)) { if (!ev_has(d, NULL, NULL, tok + 4)) return 0; }
		else if (!strncmp(tok, "vendor~", 7)) { if (!strcasestr(d->vendor, tok + 7)) return 0; }
		else if (!strncmp(tok, "name~", 5)) { if (!strcasestr(d->name, tok + 5) && !ev_has(d, "mDNS", "hostname", tok + 5)) return 0; }
		else if (!strncmp(tok, "gw=", 3)) { if (!!(d->flags & NS_F_GW) != atoi(tok + 3)) return 0; }
		else if (!strncmp(tok, "mac=", 4)) { if (!!d->mac_rand != atoi(tok + 4)) return 0; }
		else if (!strncmp(tok, "portany=", 8)) { char *s = tok + 8; int any = 0; for (char *p = strtok_r(s, ",", &s); p; p = strtok_r(NULL, ",", &s)) if (port_open(d, atoi(p))) any = 1; if (!any) return 0; }
		else if (!strncmp(tok, "cat=", 4)) { int ok = 0; char *s = tok + 4; for (char *p = strtok_r(s, ",", &s); p; p = strtok_r(NULL, ",", &s)) if (!strcmp(ns_cat_key(d->cat), p)) ok = 1; if (!ok) return 0; }
		else if (!strncmp(tok, "flag=", 5)) {
			static const struct { const char *n; int f; } fl[] = { { "new", NS_F_NEW }, { "known", NS_F_KNOWN }, { "gone", NS_F_GONE }, { "ipchg", NS_F_IPCHG }, { "conflict", NS_F_CONFLICT },
				{ "self", NS_F_SELF }, { "gw", NS_F_GW }, { "hidden", NS_F_HIDDEN }, { "fragile", NS_F_FRAGILE }, { "spoof", NS_F_SPOOF } };
			int ok = 0;
			for (size_t i = 0; i < LEN_(fl); i++) if (!strcmp(tok + 5, fl[i].n) && (d->flags & fl[i].f)) ok = 1;
			if (!ok) return 0;
		}
		else if (!strncmp(tok, "noopen=", 7)) { int none = 1; for (int i = 0; i < d->nport; i++) if (!d->ports[i].udp) none = 0; if (none != atoi(tok + 7)) return 0; }
		else if (!strncmp(tok, "hasmac=", 7)) { if (!!d->mac[0] != atoi(tok + 7)) return 0; }
		else return 0;
	}
	return 1;
}

/* ---------------------------------------------------------------- 作業系統規則表 */
static const Rule os_rules[] = {
	/* TTL：只是弱證據 */
	{ "ttl=128", "Windows", NULL, 45, N_("TTL 初始值 128（Windows 常見）") },
	{ "ttl=64", "Linux／Unix 類", NULL, 18, N_("TTL 初始值 64（Linux、Android、macOS、多數嵌入式）") },
	{ "ttl=64", "macOS／iOS", NULL, 8, N_("TTL 初始值 64") },
	{ "ttl=64", "Android", NULL, 8, N_("TTL 初始值 64") },
	{ "ttl=255", "網路設備韌體", NULL, 35, N_("TTL 初始值 255（交換器、路由器、印表機等網路設備常見）") },
	{ "ttl=255", "Solaris／其他 Unix", NULL, 8, N_("TTL 初始值 255") },
	/* 埠組合 */
	{ "port=135,445", "Windows", NULL, 55, N_("同時開放 135 與 445（Windows RPC＋SMB）") },
	{ "port=3389", "Windows", NULL, 50, N_("開放 3389（遠端桌面）") },
	{ "port=5985", "Windows", NULL, 40, N_("開放 5985（WinRM）") },
	{ "port=139,445&noport=135", "Linux／Unix 類", "Samba", 20, N_("有 SMB 但沒有 135（較像 Samba）") },
	{ "port=135", "Windows", NULL, 35, N_("開放 135（Windows RPC）") },
	{ "port=22&port=631", "Linux／Unix 類", "CUPS 列印伺服器", 40, N_("同時開放 22 與 631（Linux＋CUPS）") },
	{ "port=548", "macOS／iOS", NULL, 25, N_("開放 548（AFP，常見於 Mac／舊 NAS）") },
	{ "port=62078", "macOS／iOS", "iPhone／iPad", 70, N_("開放 62078（iOS 裝置同步服務）") },
	{ "port=5555", "Android", NULL, 25, N_("開放 5555（Android 偵錯橋）") },
	{ "port=8291", "網路設備韌體", "MikroTik RouterOS", 60, N_("開放 8291（Winbox）") },
	{ "port=8728", "網路設備韌體", "MikroTik RouterOS", 55, N_("開放 8728（RouterOS API）") },
	/* 服務字串 */
	{ "ev=SSH/banner~Ubuntu", "Linux", "Ubuntu", 88, N_("SSH banner 含 Ubuntu") },
	{ "ev=SSH/banner~Debian", "Linux", "Debian", 88, N_("SSH banner 含 Debian") },
	{ "ev=SSH/banner~Raspbian", "Linux", "Raspberry Pi OS", 88, N_("SSH banner 含 Raspbian") },
	{ "ev=SSH/banner~FreeBSD", "FreeBSD／Unix", "FreeBSD", 88, N_("SSH banner 含 FreeBSD") },
	{ "ev=SSH/banner~OpenBSD", "FreeBSD／Unix", "OpenBSD", 80, N_("SSH banner 含 OpenBSD") },
	{ "ev=SSH/banner~for_Windows", "Windows", "OpenSSH for Windows", 90, N_("SSH banner 含 for_Windows") },
	{ "ev=SSH/banner~dropbear", "Linux", "嵌入式（Dropbear SSH）", 60, N_("SSH 是 Dropbear（路由器、嵌入式 Linux 常見）") },
	{ "ev=SSH/banner~OpenSSH", "Linux／Unix 類", NULL, 28, N_("SSH 是 OpenSSH") },
	{ "ev=SSH/banner~Cisco", "網路設備韌體", "Cisco IOS", 85, N_("SSH banner 含 Cisco") },
	{ "ev=SSH/banner~ROSSSH", "網路設備韌體", "MikroTik RouterOS", 90, N_("SSH banner 是 ROSSSH") },
	{ "ev=HTTP/server~Microsoft-IIS", "Windows", "Windows Server", 82, N_("HTTP Server 標頭是 IIS") },
	{ "ev=HTTP/server~Microsoft-HTTPAPI", "Windows", NULL, 70, N_("HTTP Server 標頭是 Microsoft-HTTPAPI") },
	{ "ev=HTTP/server~Ubuntu", "Linux", "Ubuntu", 85, N_("HTTP Server 標頭含 Ubuntu") },
	{ "ev=HTTP/server~Debian", "Linux", "Debian", 85, N_("HTTP Server 標頭含 Debian") },
	{ "ev=HTTP/server~(CentOS", "Linux", "CentOS／RHEL 系", 85, N_("HTTP Server 標頭含 CentOS") },
	{ "ev=HTTP/server~(Fedora", "Linux", "Fedora", 85, N_("HTTP Server 標頭含 Fedora") },
	{ "ev=HTTP/server~(Rocky", "Linux", "Rocky Linux", 85, N_("HTTP Server 標頭含 Rocky") },
	{ "ev=HTTP/server~(Win", "Windows", NULL, 85, N_("HTTP Server 標頭含 Win") },
	{ "ev=HTTP/server~lighttpd", "Linux", "嵌入式", 25, N_("HTTP 是 lighttpd（嵌入式常見）") },
	{ "ev=HTTP/server~GoAhead", "網路設備韌體", "嵌入式", 55, N_("HTTP 是 GoAhead（嵌入式韌體）") },
	{ "ev=HTTP/server~mini_httpd", "網路設備韌體", "嵌入式", 55, N_("HTTP 是 mini_httpd（嵌入式韌體）") },
	{ "ev=HTTP/server~RouterOS", "網路設備韌體", "MikroTik RouterOS", 90, N_("HTTP Server 標頭含 RouterOS") },
	{ "ev=HTTP/server~CUPS", "Linux／Unix 類", "CUPS", 45, N_("HTTP 是 CUPS（Linux／macOS 的列印服務）") },
	{ "ev=UPnP/server~Windows", "Windows", NULL, 85, N_("UPnP Server 字串含 Windows") },
	{ "ev=UPnP/server~Linux", "Linux", NULL, 70, N_("UPnP Server 字串含 Linux（路由器、電視、NAS 常見）") },
	{ "ev=UPnP/server~Darwin", "macOS／iOS", NULL, 70, N_("UPnP Server 字串含 Darwin") },
	{ "ev=UPnP/server~Android", "Android", NULL, 85, N_("UPnP Server 字串含 Android") },
	{ "ev=SMB/os~Windows", "Windows", NULL, 95, N_("SMB／NTLM 回報的作業系統版本是 Windows") },
	{ "ev=SMB/os~Samba", "Linux／Unix 類", "Samba", 60, N_("SMB 回報是 Samba") },
	{ "ev=SMB/dialect~3.1.1", "Windows", "Windows 10／Server 2016 以後", 30, N_("SMB 方言 3.1.1（Windows 10／Server 2016 以後；Samba 4.x 也支援）") },
	{ "ev=NetBIOS/role~檔案伺服器", "Windows", NULL, 30, N_("NetBIOS 有檔案伺服器名稱（Windows 或 Samba）") },
	{ "ev=DHCP/vendor-class~MSFT", "Windows", NULL, 90, N_("DHCP 廠商類別 MSFT") },
	{ "ev=DHCP/vendor-class~android", "Android", NULL, 90, N_("DHCP 廠商類別 android-dhcp") },
	{ "ev=mDNS/service~_airplay", "macOS／iOS", NULL, 30, N_("廣播 AirPlay 服務") },
	{ "ev=mDNS/service~_companion-link", "macOS／iOS", NULL, 60, N_("廣播 companion-link（Apple 裝置）") },
	{ "ev=mDNS/service~_apple-mobdev", "macOS／iOS", NULL, 70, N_("廣播 apple-mobdev（Apple 裝置）") },
	{ "ev=mDNS/service~_googlecast", "Android", "Google Cast／Android TV", 40, N_("廣播 Google Cast") },
	{ "ev=mDNS/service~_workstation", "Linux／Unix 類", NULL, 40, N_("廣播 _workstation（Avahi，Linux 桌面）") },
	{ "ev=Telnet/banner~Cisco", "網路設備韌體", "Cisco IOS", 70, N_("Telnet banner 含 Cisco") },
	{ "ev=Telnet/banner~Linux", "Linux", NULL, 60, N_("Telnet banner 含 Linux") },
	{ "ev=Telnet/banner~BusyBox", "Linux", "嵌入式（BusyBox）", 70, N_("Telnet banner 含 BusyBox") },
	{ "ev=FTP/banner~Microsoft FTP", "Windows", NULL, 85, N_("FTP banner 是 Microsoft FTP Service") },
	{ "ev=FTP/banner~vsFTPd", "Linux", NULL, 50, N_("FTP 是 vsftpd（Linux）") },
	{ "ev=SMTP/banner~Postfix", "Linux／Unix 類", NULL, 25, N_("SMTP 是 Postfix") },
	{ "ev=SMTP/banner~Microsoft ESMTP", "Windows", NULL, 80, N_("SMTP 是 Microsoft ESMTP") },
	{ "ev=SNMP/sysDescr~Linux", "Linux", NULL, 85, N_("SNMP sysDescr 含 Linux") },
	{ "ev=SNMP/sysDescr~Windows", "Windows", NULL, 90, N_("SNMP sysDescr 含 Windows") },
	{ "ev=SNMP/sysDescr~Darwin", "macOS／iOS", NULL, 85, N_("SNMP sysDescr 含 Darwin") },
	{ "ev=SNMP/sysDescr~Cisco IOS", "網路設備韌體", "Cisco IOS", 92, N_("SNMP sysDescr 含 Cisco IOS") },
	{ "ev=SNMP/sysDescr~RouterOS", "網路設備韌體", "MikroTik RouterOS", 92, N_("SNMP sysDescr 含 RouterOS") },
	{ "ev=SNMP/sysDescr~FreeBSD", "FreeBSD／Unix", "FreeBSD", 85, N_("SNMP sysDescr 含 FreeBSD") },
	{ "ev=LLDP/sysdesc~Linux", "Linux", NULL, 60, N_("LLDP 系統描述含 Linux") },
	{ "ev=LLDP/sysdesc~Cisco IOS", "網路設備韌體", "Cisco IOS", 90, N_("LLDP 系統描述含 Cisco IOS") },
	{ "ev=CDP/sysdesc~Cisco IOS", "網路設備韌體", "Cisco IOS", 92, N_("CDP 軟體版本含 Cisco IOS") },
	{ "ev=HTTP/title~Synology", "Linux", "Synology DSM", 75, N_("網頁標題含 Synology（DSM 是 Linux）") },
	{ "ev=HTTP/title~QNAP", "Linux", "QTS／QuTS", 70, N_("網頁標題含 QNAP") },
	{ "ev=HTTP/title~OpenWrt", "Linux", "OpenWrt", 90, N_("網頁標題含 OpenWrt") },
	{ "ev=HTTP/title~LuCI", "Linux", "OpenWrt", 90, N_("網頁標題含 LuCI（OpenWrt）") },
	{ "ev=TCP/fp~wscale=8", "Windows", NULL, 15, N_("TCP 視窗縮放 8（Windows 常見）") },
	{ "ev=TCP/fp~wscale=7", "Linux／Unix 類", NULL, 12, N_("TCP 視窗縮放 7（Linux 常見）") },
	{ "ev=TCP/fp~wscale=6&ev=TCP/fp~ts", "macOS／iOS", NULL, 15, N_("TCP 視窗縮放 6 加時間戳（Apple 常見）") },
	{ "vendor~Apple&ttl=64", "macOS／iOS", NULL, 50, N_("MAC 廠商是 Apple 且 TTL 64") },
	{ "vendor~Microsoft", "Windows", NULL, 35, N_("MAC 廠商是 Microsoft") },
	{ "vendor~Raspberry", "Linux", "Raspberry Pi OS", 60, N_("MAC 廠商是 Raspberry Pi") },
	{ "vendor~Espressif", "網路設備韌體", "嵌入式（IoT 晶片）", 60, N_("MAC 廠商是 Espressif（ESP 系列 IoT 晶片）") },
	{ "vendor~Samsung&mac=1", "Android", NULL, 25, N_("三星 MAC 且使用隨機 MAC（手機常見）") },
	{ "mac=1&ttl=64&noport=22&noport=80", "Android", NULL, 20, N_("隨機 MAC、TTL 64 且沒有開放服務（手機常見）") },
};
int ns_os_rule_count(void) { return (int)LEN_(os_rules); }

typedef struct { char label[48]; double miss; int n; char detail[64]; int dw; char why[6][96]; int nw; } Acc;

void ns_infer_os(NsDev *d)
{
	Acc acc[24];
	int na = 0;
	for (size_t i = 0; i < LEN_(os_rules); i++) {
		const Rule *r = &os_rules[i];
		if (!cond_match(d, r->cond)) continue;
		Acc *a = NULL;
		for (int k = 0; k < na; k++) if (!strcmp(acc[k].label, r->label)) a = &acc[k];
		if (!a) { if (na >= 24) continue; a = &acc[na++]; memset(a, 0, sizeof *a); ns_cpy(a->label, sizeof a->label, r->label); a->miss = 1; }
		a->miss *= 1.0 - r->w / 100.0;
		a->n++;
		if (r->detail && r->w > a->dw) { a->dw = r->w; ns_cpy(a->detail, sizeof a->detail, r->detail); }
		if (a->nw < 6) ns_cpy(a->why[a->nw++], sizeof a->why[0], _(r->why));
	}
	d->os[0] = 0; d->os_conf = 0; d->os_alt[0] = 0; d->os_alt_conf = 0;
	if (!na) { ns_cpy(d->os, sizeof d->os, _("無法判斷")); return; }
	/* 「Linux／Unix 類」是 Linux 的上位概念：有明確 Linux 證據就把弱的泛稱併進去 */
	int b = 0, s = -1;
	double conf[24];
	for (int k = 0; k < na; k++) conf[k] = 1.0 - acc[k].miss;
	for (int k = 0; k < na; k++) {
		if (!strcmp(acc[k].label, "Linux") ) for (int j = 0; j < na; j++) if (!strcmp(acc[j].label, "Linux／Unix 類")) conf[k] = 1.0 - acc[k].miss * acc[j].miss;
	}
	for (int k = 1; k < na; k++) if (conf[k] > conf[b]) b = k;
	for (int k = 0; k < na; k++) if (k != b && (s < 0 || conf[k] > conf[s])) { if (!(strcmp(acc[k].label, "Linux／Unix 類") == 0 && strcmp(acc[b].label, "Linux") == 0)) s = k; }
	double c = conf[b];
	if (s >= 0) c *= 1.0 - 0.45 * conf[s];     /* 有勢均力敵的對手就降低把握 */
	if (c > 0.97) c = 0.97;
	if (c < 0.30) { ns_cpy(d->os, sizeof d->os, _("無法判斷")); d->os_conf = (int)(c * 100); if (s >= 0) snprintf(d->os_alt, sizeof d->os_alt, "%s?", _(acc[b].label)); return; }
	if (acc[b].detail[0]) snprintf(d->os, sizeof d->os, "%s（%s）", _(acc[b].label), acc[b].detail);
	else ns_cpy(d->os, sizeof d->os, _(acc[b].label));
	d->os_conf = (int)(c * 100 + 0.5);
	if (s >= 0 && conf[s] >= 0.25) { ns_cpy(d->os_alt, sizeof d->os_alt, _(acc[s].label)); d->os_alt_conf = (int)(conf[s] * 100); }
	/* 依據清單記成證據 */
	for (int i = 0; i < acc[b].nw; i++) nd_ev(d, "推斷", "os-why", "%s", acc[b].why[i]);
}

/* ---------------------------------------------------------------- 分類規則表 */
static const Rule cat_rules[] = {
	{ "port=9100", "printer", NULL, 55, N_("開放 9100（JetDirect 列印）") },
	{ "port=515", "printer", NULL, 40, N_("開放 515（LPD 列印）") },
	{ "port=631&port=9100", "printer", NULL, 35, N_("同時有 631 與 9100") },
	{ "ev=IPP/make-and-model~", "printer", NULL, 90, N_("IPP 回報印表機型號") },
	{ "ev=mDNS/service~_printer", "printer", NULL, 75, N_("廣播 _printer 服務") },
	{ "ev=mDNS/service~_ipp", "printer", NULL, 50, N_("廣播 _ipp 服務") },
	{ "ev=mDNS/service~_pdl-datastream", "printer", NULL, 70, N_("廣播 _pdl-datastream 服務") },
	{ "ev=UPnP/deviceType~Printer", "printer", NULL, 90, N_("UPnP 裝置類型是 Printer") },
	{ "ev=SNMP/hrDeviceDescr~Printer", "printer", NULL, 60, N_("SNMP 裝置描述含 Printer") },
	{ "ev=HTTP/title~LaserJet", "printer", NULL, 80, N_("網頁標題含 LaserJet") },
	{ "ev=HTTP/title~printer", "printer", NULL, 55, N_("網頁標題含 printer") },
	{ "ev=HTTP/server~HP-ChaiSOE", "printer", NULL, 85, N_("HTTP 伺服器是 HP 印表機內嵌網頁") },
	{ "ev=HTTP/server~Virata-EmWeb", "printer", NULL, 50, N_("HTTP 伺服器是 EmWeb（印表機常見）") },
	{ "vendor~Epson&port=80", "printer", NULL, 25, N_("廠商是 Epson（印表機大廠）") },
	{ "vendor~Brother", "printer", NULL, 50, N_("廠商是 Brother") },
	{ "vendor~Canon&noport=22&noport=3389", "printer", NULL, 22, N_("廠商是 Canon 且沒有電腦常見服務") },
	{ "vendor~Ricoh", "printer", NULL, 45, N_("廠商是 Ricoh") },
	{ "vendor~Kyocera", "printer", NULL, 55, N_("廠商是 Kyocera") },
	{ "vendor~Lexmark", "printer", NULL, 60, N_("廠商是 Lexmark") },
	{ "vendor~Xerox", "printer", NULL, 40, N_("廠商是 Xerox") },
	{ "vendor~Konica", "printer", NULL, 55, N_("廠商是 Konica Minolta") },
	{ "port=554", "camera", NULL, 45, N_("開放 554（RTSP 串流）") },
	{ "port=37777", "camera", NULL, 60, N_("開放 37777（Dahua 攝影機）") },
	{ "port=34567", "camera", NULL, 60, N_("開放 34567（XMEye 類攝影機）") },
	{ "ev=RTSP/server~", "camera", NULL, 50, N_("RTSP 伺服器有回應") },
	{ "vendor~Hikvision", "camera", NULL, 75, N_("廠商是 Hikvision") },
	{ "vendor~Dahua", "camera", NULL, 75, N_("廠商是 Dahua") },
	{ "vendor~Axis", "camera", NULL, 70, N_("廠商是 Axis") },
	{ "vendor~Vivotek", "camera", NULL, 70, N_("廠商是 Vivotek") },
	{ "vendor~Reolink", "camera", NULL, 70, N_("廠商是 Reolink") },
	{ "ev=HTTP/title~Network Camera", "camera", NULL, 75, N_("網頁標題含 Network Camera") },
	{ "ev=HTTP/title~NVR", "camera", NULL, 65, N_("網頁標題含 NVR") },
	{ "ev=HTTP/server~App-webs", "camera", NULL, 40, N_("HTTP 伺服器是 App-webs（攝影機韌體常見）") },
	{ "ev=HTTP/server~Hikvision", "camera", NULL, 80, N_("HTTP 伺服器含 Hikvision") },
	{ "ev=HTTP/server~DNVRS", "camera", NULL, 75, N_("HTTP 伺服器是 DNVRS-Webs（Dahua 類錄影機）") },
	{ "ev=UPnP/deviceType~NetworkCamera", "camera", NULL, 85, N_("UPnP 裝置類型是網路攝影機") },
	{ "vendor~Synology", "nas", NULL, 65, N_("廠商是 Synology") },
	{ "vendor~QNAP", "nas", NULL, 65, N_("廠商是 QNAP") },
	{ "vendor~Western Digital&port=80", "nas", NULL, 35, N_("廠商是 WD 且有網頁") },
	{ "ev=HTTP/title~Synology", "nas", NULL, 85, N_("網頁標題含 Synology") },
	{ "ev=HTTP/title~QNAP", "nas", NULL, 85, N_("網頁標題含 QNAP") },
	{ "ev=HTTP/title~NAS", "nas", NULL, 55, N_("網頁標題含 NAS") },
	{ "ev=mDNS/service~_afpovertcp", "nas", NULL, 25, N_("廣播 AFP 服務") },
	{ "ev=mDNS/service~_adisk", "nas", NULL, 45, N_("廣播 Time Machine 磁碟服務") },
	{ "ev=UPnP/deviceType~MediaServer", "nas", NULL, 35, N_("UPnP 媒體伺服器") },
	{ "port=5000,5001&port=445", "nas", NULL, 40, N_("5000／5001 加 445（NAS 管理介面常見組合）") },
	{ "port=2049&port=445", "nas", NULL, 30, N_("NFS 加 SMB（檔案伺服器）") },
	{ "ev=UPnP/deviceType~InternetGatewayDevice", "router", NULL, 85, N_("UPnP 裝置類型是網際網路閘道") },
	{ "gw=1", "router", NULL, 70, N_("是這個網段的預設閘道") },
	{ "ev=HTTP/title~Router", "router", NULL, 55, N_("網頁標題含 Router") },
	{ "ev=HTTP/title~Gateway", "router", NULL, 45, N_("網頁標題含 Gateway") },
	{ "ev=SNMP/sysDescr~router", "router", NULL, 70, N_("SNMP sysDescr 含 router") },
	{ "port=7547", "router", NULL, 45, N_("開放 7547（TR-069，ISP 路由器）") },
	{ "port=53&port=67&port=80&noport=22", "router", NULL, 20, N_("DNS＋網頁（路由器常見）") },
	{ "ev=HTTP/server~RouterOS", "router", NULL, 70, N_("HTTP 伺服器含 RouterOS") },
	{ "port=8291", "router", NULL, 60, N_("開放 8291（MikroTik Winbox）") },
	{ "vendor~MikroTik", "router", NULL, 45, N_("廠商是 MikroTik") },
	{ "vendor~DrayTek", "router", NULL, 55, N_("廠商是 DrayTek") },
	{ "vendor~Fortinet", "router", NULL, 45, N_("廠商是 Fortinet（防火牆）") },
	{ "vendor~SonicWall", "router", NULL, 45, N_("廠商是 SonicWall（防火牆）") },
	{ "vendor~Arris", "router", NULL, 40, N_("廠商是 ARRIS（數據機）") },
	{ "vendor~Sagemcom", "router", NULL, 50, N_("廠商是 Sagemcom（閘道器）") },
	{ "vendor~AVM", "router", NULL, 55, N_("廠商是 AVM（Fritz!Box）") },
	{ "ev=LLDP/caps~路由器", "router", NULL, 80, N_("LLDP 能力宣告含路由器") },
	{ "ev=CDP/caps~路由器", "router", NULL, 80, N_("CDP 能力宣告含路由器") },
	{ "ev=LLDP/caps~無線基地台", "ap", NULL, 85, N_("LLDP 能力宣告是無線基地台") },
	{ "ev=LLDP/caps~交換器", "switch", NULL, 85, N_("LLDP 能力宣告含交換器（橋接）") },
	{ "ev=CDP/caps~交換器", "switch", NULL, 85, N_("CDP 能力宣告含交換器") },
	{ "ev=LLDP/caps~中繼器", "switch", NULL, 60, N_("LLDP 能力宣告含中繼器（集線器）") },
	{ "ev=SNMP/sysDescr~switch", "switch", NULL, 80, N_("SNMP sysDescr 含 switch") },
	{ "ev=SNMP/sysDescr~Switch", "switch", NULL, 80, N_("SNMP sysDescr 含 Switch") },
	{ "ev=SNMP/lldpRemSysName~", "switch", NULL, 40, N_("SNMP 讀得到 LLDP 鄰居表（管理型交換器或路由器）") },
	{ "ev=SNMP/ethernetPorts~", "switch", NULL, 25, N_("SNMP 有多個乙太網路埠") },
	{ "ev=HTTP/title~Switch", "switch", NULL, 65, N_("網頁標題含 Switch") },
	{ "ev=HTTP/title~Smart Managed", "switch", NULL, 60, N_("網頁標題含 Smart Managed Switch") },
	{ "ev=HTTP/realm~Switch", "switch", NULL, 60, N_("HTTP 驗證領域含 Switch") },
	{ "vendor~Cisco&ttl=255&port=22", "switch", NULL, 25, N_("Cisco 網路設備（SSH、TTL 255）") },
	{ "vendor~Accton", "switch", NULL, 45, N_("廠商是 Accton（交換器代工）") },
	{ "vendor~Allied Telesis", "switch", NULL, 55, N_("廠商是 Allied Telesis") },
	{ "vendor~Planet", "switch", NULL, 40, N_("廠商是 Planet") },
	{ "vendor~Moxa", "switch", NULL, 45, N_("廠商是 Moxa（工業交換器）") },
	{ "ev=HTTP/title~Access Point", "ap", NULL, 75, N_("網頁標題含 Access Point") },
	{ "ev=HTTP/title~Wireless", "ap", NULL, 45, N_("網頁標題含 Wireless") },
	{ "ev=HTTP/title~UniFi", "ap", NULL, 55, N_("網頁標題含 UniFi") },
	{ "ev=HTTP/title~AP", "ap", NULL, 20, N_("網頁標題含 AP") },
	{ "ev=UPnP/deviceType~WLANAccessPoint", "ap", NULL, 85, N_("UPnP 裝置類型是 WLANAccessPoint") },
	{ "ev=Wi-Fi/ssid~", "ap", NULL, 70, N_("這個 MAC 是本機看得到的 Wi-Fi 基地台（BSSID 相符）") },
	{ "ev=SNMP/sysDescr~Access Point", "ap", NULL, 80, N_("SNMP sysDescr 含 Access Point") },
	{ "vendor~Ubiquiti&port=22&noport=3389", "ap", NULL, 30, N_("廠商是 Ubiquiti（交換器、基地台、路由器都有）") },
	{ "vendor~Ruckus", "ap", NULL, 45, N_("廠商是 Ruckus") },
	{ "vendor~Aruba", "ap", NULL, 35, N_("廠商是 Aruba") },
	{ "vendor~Meraki", "ap", NULL, 35, N_("廠商是 Meraki") },
	{ "vendor~TP-Link&noport=445&noport=3389", "ap", NULL, 20, N_("廠商是 TP-Link（路由器、基地台、攝影機、燈泡都有）") },
	{ "vendor~VMware", "vm", NULL, 80, N_("MAC 前綴屬於 VMware") },
	{ "vendor~QEMU", "vm", NULL, 80, N_("MAC 前綴屬於 QEMU／KVM") },
	{ "vendor~Parallels", "vm", NULL, 80, N_("MAC 前綴屬於 Parallels") },
	{ "vendor~Xen", "vm", NULL, 75, N_("MAC 前綴屬於 Xen") },
	{ "vendor~Microsoft&any~Hyper-V", "vm", NULL, 80, N_("Hyper-V 虛擬網卡") },
	{ "any~VirtualBox", "vm", NULL, 80, N_("VirtualBox 虛擬網卡") },
	{ "ev=SMB/os~Windows", "pc-windows", NULL, 40, N_("SMB 回報作業系統是 Windows") },
	{ "port=3389", "pc-windows", NULL, 35, N_("開放 3389（遠端桌面）") },
	{ "port=135,445", "pc-windows", NULL, 40, N_("135＋445（Windows）") },
	{ "ev=DHCP/vendor-class~MSFT", "pc-windows", NULL, 55, N_("DHCP 廠商類別 MSFT") },
	{ "ttl=128", "pc-windows", NULL, 25, N_("TTL 128") },
	{ "ev=NetBIOS/name~", "pc-windows", NULL, 20, N_("有 NetBIOS 名稱") },
	{ "ev=SSH/banner~Ubuntu", "pc-linux", NULL, 40, N_("SSH banner 含 Ubuntu") },
	{ "ev=SSH/banner~Debian", "pc-linux", NULL, 40, N_("SSH banner 含 Debian") },
	{ "ev=mDNS/service~_workstation", "pc-linux", NULL, 55, N_("廣播 _workstation（Avahi，Linux 桌面）") },
	{ "port=22&ttl=64&noport=80&noport=443", "pc-linux", NULL, 28, N_("只有 SSH、TTL 64（Linux 主機）") },
	{ "vendor~Raspberry", "pc-linux", NULL, 60, N_("廠商是 Raspberry Pi") },
	{ "ev=mDNS/service~_companion-link", "phone", NULL, 40, N_("Apple 同伴連線服務（手機、平板、電腦、電視盒）") },
	{ "vendor~Apple&ev=mDNS/service~_workstation", "pc-mac", NULL, 60, N_("Apple 廠商加 _workstation") },
	{ "vendor~Apple&port=548", "pc-mac", NULL, 45, N_("Apple 廠商加 AFP") },
	{ "vendor~Apple&port=22", "pc-mac", NULL, 35, N_("Apple 廠商加 SSH") },
	{ "vendor~Apple&port=5900", "pc-mac", NULL, 40, N_("Apple 廠商加螢幕分享") },
	{ "vendor~Apple&ev=mDNS/service~_airplay", "tv", NULL, 20, N_("Apple 廠商加 AirPlay（Apple TV／HomePod／Mac）") },
	{ "port=62078", "phone", NULL, 75, N_("開放 62078（iPhone／iPad）") },
	{ "mac=1&noport=22&noport=80&noport=443&noport=445", "phone", NULL, 40, N_("隨機 MAC 且沒有開放服務（手機常見）") },
	{ "vendor~Samsung&noport=22&noport=445&noport=9100", "phone", NULL, 25, N_("三星裝置（手機、電視、家電都有）") },
	{ "vendor~Xiaomi", "phone", NULL, 30, N_("廠商是 Xiaomi") },
	{ "vendor~OnePlus", "phone", NULL, 55, N_("廠商是 OnePlus") },
	{ "vendor~OPPO", "phone", NULL, 50, N_("廠商是 OPPO") },
	{ "vendor~vivo", "phone", NULL, 50, N_("廠商是 vivo") },
	{ "ev=DHCP/vendor-class~android", "phone", NULL, 60, N_("DHCP 廠商類別 android-dhcp") },
	{ "ev=mDNS/service~_googlecast", "tv", NULL, 55, N_("廣播 Google Cast（Chromecast、電視、喇叭）") },
	{ "port=8008,8009", "tv", NULL, 70, N_("開放 8008／8009（Chromecast）") },
	{ "ev=UPnP/deviceType~MediaRenderer", "tv", NULL, 55, N_("UPnP MediaRenderer（電視、喇叭）") },
	{ "vendor~Roku", "tv", NULL, 80, N_("廠商是 Roku") },
	{ "vendor~Sonos", "tv", NULL, 55, N_("廠商是 Sonos（喇叭）") },
	{ "vendor~Sony&ev=UPnP/deviceType~MediaRenderer", "tv", NULL, 25, N_("Sony 的 MediaRenderer") },
	{ "vendor~LG&ev=UPnP/deviceType~MediaRenderer", "tv", NULL, 30, N_("LG 的 MediaRenderer") },
	{ "vendor~Amazon", "tv", NULL, 35, N_("廠商是 Amazon（Echo、Fire TV、Kindle）") },
	{ "vendor~Nintendo", "tv", NULL, 40, N_("廠商是 Nintendo（遊戲機）") },
	{ "vendor~PlayStation", "tv", NULL, 40, N_("廠商是 Sony PlayStation") },
	{ "vendor~Espressif", "iot", NULL, 70, N_("廠商是 Espressif（IoT 晶片）") },
	{ "vendor~Tuya", "iot", NULL, 75, N_("廠商是 Tuya（智慧家電）") },
	{ "vendor~Philips", "iot", NULL, 55, N_("廠商是 Philips／Signify") },
	{ "vendor~Nest", "iot", NULL, 60, N_("廠商是 Nest") },
	{ "vendor~ecobee", "iot", NULL, 70, N_("廠商是 ecobee") },
	{ "vendor~Wyze", "iot", NULL, 65, N_("廠商是 Wyze") },
	{ "vendor~Honeywell", "iot", NULL, 40, N_("廠商是 Honeywell") },
	{ "vendor~Siemens", "iot", NULL, 30, N_("廠商是 Siemens") },
	{ "port=1883", "iot", NULL, 40, N_("開放 1883（MQTT）") },
	{ "port=8883", "iot", NULL, 35, N_("開放 8883（MQTT 加密）") },
	{ "port=502", "iot", NULL, 60, N_("開放 502（Modbus 工業控制）") },
	{ "port=8123", "iot", NULL, 60, N_("開放 8123（Home Assistant）") },
	{ "ev=mDNS/service~_hap", "iot", NULL, 65, N_("廣播 HomeKit 附件服務") },
	{ "ev=mDNS/service~_matter", "iot", NULL, 65, N_("廣播 Matter 服務") },
	{ "ev=mDNS/service~_homekit", "iot", NULL, 65, N_("廣播 HomeKit") },
	{ "port=3306", "server", NULL, 40, N_("開放資料庫埠 3306") },
	{ "port=5432", "server", NULL, 40, N_("開放資料庫埠 5432") },
	{ "port=6379", "server", NULL, 40, N_("開放 Redis") },
	{ "port=27017", "server", NULL, 40, N_("開放 MongoDB") },
	{ "port=1433", "server", NULL, 40, N_("開放 SQL Server") },
	{ "port=9200", "server", NULL, 40, N_("開放 Elasticsearch") },
	{ "port=2375", "server", NULL, 45, N_("開放 Docker API") },
	{ "port=6443", "server", NULL, 45, N_("開放 Kubernetes API") },
	{ "port=25", "server", NULL, 35, N_("開放 SMTP") },
	{ "port=389", "server", NULL, 40, N_("開放 LDAP") },
	{ "port=88&port=389", "server", NULL, 55, N_("Kerberos＋LDAP（網域控制站）") },
	{ "ev=HTTP/server~nginx&port=22", "server", NULL, 30, N_("nginx＋SSH（網頁伺服器）") },
	{ "ev=HTTP/server~Apache&port=22", "server", NULL, 30, N_("Apache＋SSH（網頁伺服器）") },
	{ "ev=HTTP/server~Microsoft-IIS", "server", NULL, 45, N_("IIS 網頁伺服器") },
	{ "port=902", "server", NULL, 45, N_("開放 902（VMware 主機管理）") },
	{ "port=8006", "server", NULL, 50, N_("開放 8006（Proxmox）") },
};

static int cat_by_label(const char *s) { return ns_cat_from_key(s); }

void ns_infer_cat(NsDev *d)
{
	double miss[NS_CAT_N];
	const char *why[NS_CAT_N];
	for (int i = 0; i < NS_CAT_N; i++) { miss[i] = 1; why[i] = NULL; }
	int bestw[NS_CAT_N] = { 0 };
	for (size_t i = 0; i < LEN_(cat_rules); i++) {
		const Rule *r = &cat_rules[i];
		if (!cond_match(d, r->cond)) continue;
		int c = cat_by_label(r->label);
		miss[c] *= 1.0 - r->w / 100.0;
		if (r->w > bestw[c]) { bestw[c] = r->w; why[c] = r->why; }
	}
	/* 一台 Windows 電腦同時有 SMB 與 RDP：只留 PC；有網路設備、印表機等強證據時，電腦類要打折 */
	int b = 0;
	double best = 0, c[NS_CAT_N];
	for (int i = 1; i < NS_CAT_N; i++) c[i] = 1.0 - miss[i];
	if (c[NS_CAT_PRINTER] > 0.5 || c[NS_CAT_CAMERA] > 0.5 || c[NS_CAT_SWITCH] > 0.5 || c[NS_CAT_AP] > 0.5)
		for (int i = NS_CAT_PC_WIN; i <= NS_CAT_PC_MAC; i++) c[i] *= 0.4;
	if (c[NS_CAT_VM] > 0.6) for (int i = NS_CAT_PC_WIN; i <= NS_CAT_SERVER; i++) if (i != NS_CAT_SERVER) c[i] *= 0.5;
	for (int i = 1; i < NS_CAT_N; i++) if (c[i] > best) { best = c[i]; b = i; }
	if (best < 0.25) { d->cat = NS_CAT_UNKNOWN; d->cat_conf = (int)(best * 100); d->cat_why[0] = 0; return; }
	if (best > 0.97) best = 0.97;
	d->cat = b; d->cat_conf = (int)(best * 100 + 0.5);
	ns_cpy(d->cat_why, sizeof d->cat_why, _(why[b]));
}

/* ---------------------------------------------------------------- 型號融合 */
static const struct { const char *src, *key; int conf; int is_model; } model_pri[] = {
	{ "IPP", "make-and-model", 95, 1 }, { "SNMP", "entModel", 92, 1 }, { "UPnP", "modelName", 88, 1 }, { "mDNS", "txt:ty", 85, 1 },
	{ "mDNS", "txt:usb_MDL", 85, 1 }, { "mDNS", "txt:model", 80, 1 }, { "mDNS", "txt:md", 80, 1 }, { "SNMP", "prtMarker", 85, 1 },
	{ "SNMP", "hrDeviceDescr", 70, 1 }, { "CDP", "platform", 85, 1 }, { "LLDP", "sysdesc", 62, 1 }, { "SNMP", "sysDescr", 62, 1 },
	{ "SMB", "os", 55, 0 }, { "HTTP", "realm", 45, 1 }, { "HTTP", "title", 40, 1 }, { "TLS", "subject", 35, 1 }, { "RTSP", "server", 30, 1 },
	{ "HTTP", "server", 20, 0 },
};
void ns_infer_model(NsDev *d)
{
	d->model[0] = 0; d->model_src[0] = 0; d->model_conf = 0; d->make[0] = 0;
	/* 型號：不夠具體（只是通用網頁標題）的不採用 */
	for (size_t i = 0; i < LEN_(model_pri); i++) {
		const char *v = nd_ev_get(d, model_pri[i].src, model_pri[i].key);
		if (!v || !*v) continue;
		if (!model_pri[i].is_model) continue;
		if (!strcmp(model_pri[i].key, "title")) {
			static const char *const generic[] = { "index", "login", "welcome", "home", "it works", "404", "403", "401", "default", "nginx", "apache", "iis", "web", "login page", "document", "untitled" };
			int g = 0;
			for (size_t k = 0; k < LEN_(generic); k++) if (!strcasecmp(v, generic[k]) || (strlen(v) < 4)) g = 1;
			if (g) continue;
		}
		if (!strcmp(model_pri[i].key, "sysDescr") || !strcmp(model_pri[i].key, "sysdesc")) {
			/* 系統描述通常很長：取第一行／逗號前 */
			char t[128];
			ns_cpy(t, sizeof t, v);
			char *c = strchr(t, ',');
			if (c && c - t > 6) *c = 0;
			ns_cpy(d->model, sizeof d->model, t);
		} else ns_cpy(d->model, sizeof d->model, v);
		ns_cpy(d->model_src, sizeof d->model_src, model_pri[i].src);
		d->model_conf = model_pri[i].conf;
		break;
	}
	/* 廠商：UPnP manufacturer > SNMP entMfg／enterprise > IPP 型號第一個字 > OUI */
	const char *m = nd_ev_get(d, "UPnP", "manufacturer");
	if (!m) m = nd_ev_get(d, "SNMP", "entMfg");
	if (m && *m) ns_cpy(d->make, sizeof d->make, m);
	else if (d->vendor[0]) ns_cpy(d->make, sizeof d->make, d->vendor);
	if (!d->model[0] && d->vendor[0] && d->cat != NS_CAT_UNKNOWN && d->cat != NS_CAT_PC_WIN && d->cat != NS_CAT_PC_LINUX && d->cat != NS_CAT_PHONE) { /* 沒有型號就留空：不要硬猜 */ }
}

void ns_infer_all(NsDev *d)
{
	if (d->mac[0]) {
		char v[64];
		d->mac_rand = ns_mac_is_random(d->mac);
		if (!d->mac_rand && ns_oui_lookup(d->mac, v, sizeof v)) { ns_cpy(d->vendor, sizeof d->vendor, v); nd_ev(d, "OUI", "vendor", "%s", v); }
		else if (d->mac_rand) { d->vendor[0] = 0; nd_ev(d, "OUI", "vendor", "%s", _("隨機（本地管理）MAC，手機常用的隱私位址，查不到廠商")); }
	}
	ns_infer_os(d);
	ns_infer_cat(d);
	ns_infer_model(d);
	/* 分類與作業系統互相參考：已確定是 Windows 電腦卻被分到 Linux 之類的不處理，以證據為準 */
}
