/* SPDX-License-Identifier: GPL-3.0-or-later */
/* policy.c — 埠政策：範圍＋規則＋例外、範本、評估與說明
 *
 * 衝突解析規則（多條規則命中同一個埠時誰優先）：
 *   1. 範圍越具體越優先：某台設備(MAC) > 標籤群組 > 設備類別 > 網段 > 全部設備。
 *   2. 同一個具體度內，「禁止」贏過「允許」（保守：寧可多報）。
 *   3. 「允許清單」規則（allow_only）的意思是：這個範圍內，清單以外的埠都不允許。所以
 *      較具體範圍的允許清單，可以蓋掉較不具體範圍的禁止（例如全部禁止 23，但某台交換器的允許清單列了 23 → 這台允許）。
 *   4. 例外（設備＋理由＋到期日）只對該規則、該設備有效，到期後規則恢復。
 *   5. 沒有任何規則命中 → 「未規範」（不算違規；只提示常見高風險埠）。
 * 檔案格式（文字，一行一條，| 分隔；範本與匯入匯出同格式）：
 *   name|名稱            version|整數
 *   rule|scope=all|deny=23,21,512-514|sev=high|note=原因|except=aa:bb:cc:dd:ee:ff;理由;2026-12-31
 *   rule|scope=cat:printer|allow=631,9100,515,80,443|sev=mid|note=...
 *   scope：all、cidr:192.168.1.0/24、cat:server、mac:aa:bb:..、label:3樓機房
 */
#include "ns.h"
#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/file.h>

static const struct { const char *name; int port; int udp; } alias[] = {
	{ "telnet", 23, 0 }, { "ftp", 21, 0 }, { "ssh", 22, 0 }, { "smtp", 25, 0 }, { "dns", 53, 0 }, { "tftp", 69, 1 }, { "http", 80, 0 }, { "pop3", 110, 0 },
	{ "rpc", 135, 0 }, { "netbios", 139, 0 }, { "imap", 143, 0 }, { "snmp", 161, 1 }, { "ldap", 389, 0 }, { "https", 443, 0 }, { "smb", 445, 0 },
	{ "rsh", 514, 0 }, { "rdp", 3389, 0 }, { "vnc", 5900, 0 }, { "mysql", 3306, 0 }, { "postgres", 5432, 0 }, { "mssql", 1433, 0 }, { "oracle", 1521, 0 },
	{ "mongodb", 27017, 0 }, { "redis", 6379, 0 }, { "elasticsearch", 9200, 0 }, { "mqtt", 1883, 0 }, { "ipp", 631, 0 }, { "lpd", 515, 0 }, { "jetdirect", 9100, 0 },
	{ "rtsp", 554, 0 }, { "winrm", 5985, 0 }, { "docker", 2375, 0 }, { "adb", 5555, 0 }, { "nfs", 2049, 0 }, { "memcached", 11211, 0 },
};

/* 規格是否包含這個埠 */
int policy_port_match(const char *spec, int port, int udp)
{
	char t[200];
	ns_cpy(t, sizeof t, spec);
	for (char *tok = strtok(t, ","); tok; tok = strtok(NULL, ",")) {
		int proto = -1;     /* -1 兩者、0 tcp、1 udp */
		while (*tok == ' ') tok++;
		if (!strncasecmp(tok, "tcp:", 4)) { proto = 0; tok += 4; }
		else if (!strncasecmp(tok, "udp:", 4)) { proto = 1; tok += 4; }
		int a, b;
		if (isdigit((unsigned char)tok[0])) {
			if (sscanf(tok, "%d-%d", &a, &b) != 2) { a = b = atoi(tok); }
			if (proto == -1) proto = 0;                 /* 沒寫協定的數字：TCP */
			if (proto == udp && port >= a && port <= b) return 1;
		} else {
			for (size_t i = 0; i < LEN_(alias); i++)
				if (!strcasecmp(tok, alias[i].name)) {
					int pr = proto == -1 ? alias[i].udp : proto;
					if (alias[i].port == port && pr == udp) return 1;
					if (!strcmp(alias[i].name, "smb") && port == 139 && !udp) return 1;
				}
		}
	}
	return 0;
}
static int spec_valid(const char *spec)
{
	char t[200];
	ns_cpy(t, sizeof t, spec);
	int n = 0;
	for (char *tok = strtok(t, ","); tok; tok = strtok(NULL, ","), n++) {
		while (*tok == ' ') tok++;
		if (!strncasecmp(tok, "tcp:", 4) || !strncasecmp(tok, "udp:", 4)) tok += 4;
		if (isdigit((unsigned char)tok[0])) {
			int a, b;
			if (sscanf(tok, "%d-%d", &a, &b) == 2) { if (a < 1 || b > 65535 || a > b) return 0; }
			else if (atoi(tok) < 1 || atoi(tok) > 65535) return 0;
			for (const char *c = tok; *c; c++) if (!isdigit((unsigned char)*c) && *c != '-') return 0;
		} else {
			int ok = 0;
			for (size_t i = 0; i < LEN_(alias); i++) if (!strcasecmp(tok, alias[i].name)) ok = 1;
			if (!ok) return 0;
		}
	}
	return n > 0;
}

int policy_ports(const Policy *p, uint16_t *out, int max)
{
	int n = 0;
	for (int i = 0; i < p->n; i++) {
		char t[200];
		ns_cpy(t, sizeof t, p->r[i].ports);
		for (char *tok = strtok(t, ","); tok; tok = strtok(NULL, ",")) {
			while (*tok == ' ') tok++;
			if (!strncasecmp(tok, "udp:", 4)) continue;
			if (!strncasecmp(tok, "tcp:", 4)) tok += 4;
			int a = 0, b = 0;
			if (isdigit((unsigned char)tok[0])) { if (sscanf(tok, "%d-%d", &a, &b) != 2) a = b = atoi(tok); }
			else for (size_t k = 0; k < LEN_(alias); k++) if (!strcasecmp(tok, alias[k].name) && !alias[k].udp) a = b = alias[k].port;
			if (b - a > 64) b = a + 64;        /* 區間太大不全探測：避免政策把掃描變成全埠掃描 */
			for (int q = a; q <= b && q > 0; q++) {
				int dup = 0;
				for (int k = 0; k < n; k++) if (out[k] == q) dup = 1;
				if (!dup && n < max) out[n++] = (uint16_t)q;
			}
		}
	}
	return n;
}

static int scope_match(const PolRule *r, const NsDev *d)
{
	switch (r->scope_kind) {
	case PS_ALL: return 1;
	case PS_CAT: return !strcmp(ns_cat_key(d->cat), r->scope_arg);
	case PS_MAC: return !strcasecmp(d->mac, r->scope_arg);
	case PS_LABEL: return d->l_loc[0] && strcasestr(d->l_loc, r->scope_arg);
	case PS_CIDR: { NsCidr c; uint32_t ip; if (ns_range_parse(r->scope_arg, &c) || ns_ip_parse(d->ip, &ip)) return 0; uint32_t m = c.prefix ? ~(0xffffffffu >> c.prefix) : 0; return (ip & m) == c.base; }
	}
	return 0;
}
static int specificity(int k) { return k == PS_MAC ? 5 : k == PS_LABEL ? 4 : k == PS_CAT ? 3 : k == PS_CIDR ? 2 : 1; }

PolVerdict policy_eval(const Policy *p, const NsDev *d, int port, int udp, time_t now)
{
	PolVerdict v;
	memset(&v, 0, sizeof v);
	v.rule = -1;
	int best_spec = 0, best_v = PV_UNSPEC;
	for (int i = 0; i < p->n; i++) {
		const PolRule *r = &p->r[i];
		if (!scope_match(r, d)) continue;
		if (r->ex_mac[0] && !strcasecmp(r->ex_mac, d->mac) && (!r->ex_until || r->ex_until > now)) continue;   /* 例外有效 */
		int in = policy_port_match(r->ports, port, udp), cand;
		if (r->allow_only) cand = in ? PV_ALLOW : PV_DENY;
		else { if (!in) continue; cand = PV_DENY; }
		int sp = specificity(r->scope_kind);
		if (sp > best_spec || (sp == best_spec && cand == PV_DENY && best_v == PV_ALLOW)) { best_spec = sp; best_v = cand; v.rule = i; }
	}
	v.verdict = best_v;
	if (v.rule >= 0) {
		const PolRule *r = &p->r[v.rule];
		v.sev = r->sev;
		static const char *const sk[] = { "全部設備", "網段", "設備類別", "指定設備", "標籤群組" };
		char sc[140];
		int kk = r->scope_kind == PS_ALL ? 0 : r->scope_kind == PS_CIDR ? 1 : r->scope_kind == PS_CAT ? 2 : r->scope_kind == PS_MAC ? 3 : 4;
		if (r->scope_kind == PS_ALL) snprintf(sc, sizeof sc, "%s", _(sk[kk]));
		else snprintf(sc, sizeof sc, "%s「%s」", _(sk[kk]), r->scope_kind == PS_CAT ? ns_cat_name(ns_cat_from_key(r->scope_arg)) : r->scope_arg);
		if (v.verdict == PV_DENY && r->allow_only) snprintf(v.why, sizeof v.why, _("第 %d 條規則（範圍：%s）只允許 %s，這個埠不在清單內。%s"), v.rule + 1, sc, r->ports, r->note);
		else if (v.verdict == PV_DENY) snprintf(v.why, sizeof v.why, _("第 %d 條規則（範圍：%s）禁止 %s。%s"), v.rule + 1, sc, r->ports, r->note);
		else snprintf(v.why, sizeof v.why, _("第 %d 條規則（範圍：%s）允許這個埠。"), v.rule + 1, sc);
		if (v.verdict == PV_DENY) snprintf(v.how, sizeof v.how, "%s", _("處理：關閉該服務、改用加密版本、在防火牆封鎖；確屬必要就新增例外並寫明理由與到期日。"));
	}
	return v;
}

int ns_port_risk(int port, int udp, char *why, size_t n)
{
	static const struct { int p, udp, lv; const char *why; } t[] = {
		{ 23, 0, 2, N_("Telnet：明文傳送帳號密碼") }, { 21, 0, 2, N_("FTP：明文傳送帳號密碼") }, { 69, 1, 2, N_("TFTP：沒有驗證") }, { 512, 0, 2, N_("rexec：明文遠端執行") },
		{ 513, 0, 2, N_("rlogin：明文遠端登入") }, { 514, 0, 2, N_("rsh：明文遠端執行") }, { 135, 0, 1, N_("Windows RPC：不該對一般網段開放") },
		{ 139, 0, 1, N_("NetBIOS：舊式檔案分享") }, { 445, 0, 1, N_("SMB：檔案分享，常是勒索軟體橫向移動的路徑") }, { 3389, 0, 2, N_("遠端桌面：常被暴力破解") },
		{ 5900, 0, 2, N_("VNC：弱驗證的遠端桌面") }, { 3306, 0, 2, N_("MySQL 資料庫埠") }, { 5432, 0, 2, N_("PostgreSQL 資料庫埠") }, { 1433, 0, 2, N_("SQL Server 資料庫埠") },
		{ 1521, 0, 2, N_("Oracle 資料庫埠") }, { 27017, 0, 2, N_("MongoDB（舊版預設無驗證）") }, { 6379, 0, 2, N_("Redis（預設無驗證）") }, { 9200, 0, 2, N_("Elasticsearch（預設無驗證）") },
		{ 11211, 0, 2, N_("Memcached（無驗證，可被放大攻擊）") }, { 2375, 0, 2, N_("Docker API 未加密：等同 root") }, { 5555, 0, 2, N_("Android 偵錯橋：可被直接控制") },
		{ 161, 1, 1, N_("SNMP：v1/v2c 為明文團體字串") }, { 111, 0, 1, N_("RPC portmapper") }, { 2049, 0, 1, N_("NFS 檔案分享") }, { 5985, 0, 1, N_("WinRM 遠端管理") },
		{ 1883, 0, 1, N_("MQTT 未加密") }, { 80, 0, 0, N_("HTTP：網頁未加密（管理介面請改用 HTTPS）") }, { 8080, 0, 0, N_("HTTP 替代埠") }, { 22, 0, 0, N_("SSH：加密遠端登入") },
		{ 7547, 0, 1, N_("TR-069：ISP 遠端管理") }, { 8291, 0, 1, N_("MikroTik Winbox 管理") }, { 1900, 1, 1, N_("UPnP：不該對外") },
	};
	for (size_t i = 0; i < LEN_(t); i++) if (t[i].p == port && t[i].udp == udp) { if (why) ns_cpy(why, n, _(t[i].why)); return t[i].lv; }
	if (why) why[0] = 0;
	return 0;
}

/* ---------------------------------------------------------------- 文字格式 */
static const char *scope_name(int k) { return k == PS_ALL ? "all" : k == PS_CIDR ? "cidr" : k == PS_CAT ? "cat" : k == PS_MAC ? "mac" : "label"; }
int policy_format(const Policy *p, char *out, size_t n)
{
	size_t o = (size_t)snprintf(out, n, "# pomelo-netscan 埠政策\nname|%s\nversion|%d\n", p->name, p->ver);
	for (int i = 0; i < p->n && o + 600 < n; i++) {
		const PolRule *r = &p->r[i];
		o += (size_t)snprintf(out + o, n - o, "rule|scope=%s%s%s|%s=%s|sev=%s|note=%s", scope_name(r->scope_kind), r->scope_kind == PS_ALL ? "" : ":", r->scope_kind == PS_ALL ? "" : r->scope_arg,
		                      r->allow_only ? "allow" : "deny", r->ports, r->sev >= 3 ? "high" : r->sev == 2 ? "mid" : "low", r->note);
		if (r->ex_mac[0]) {
			char d[16] = "";
			if (r->ex_until) { struct tm tm; localtime_r(&r->ex_until, &tm); strftime(d, sizeof d, "%Y-%m-%d", &tm); }
			o += (size_t)snprintf(out + o, n - o, "|except=%s;%s;%s", r->ex_mac, r->ex_why, d);
		}
		o += (size_t)snprintf(out + o, n - o, "\n");
	}
	return (int)o;
}

int policy_parse(const char *text, Policy *p, char *err, size_t en)
{
	memset(p, 0, sizeof *p);
	p->ver = 1;
	if (!text || strlen(text) > 65536) { snprintf(err, en, "%s", _("檔案太大（上限 64 KB）")); return -1; }
	char *t = strdup(text);
	int ln = 0;
	char *sp;
	for (char *line = strtok_r(t, "\n", &sp); line; line = strtok_r(NULL, "\n", &sp)) {
		ln++;
		ns_trim(line);
		if (!line[0] || line[0] == '#') continue;
		if (strlen(line) > 600) { snprintf(err, en, _("第 %d 行太長"), ln); free(t); return -1; }
		if (!strncmp(line, "name|", 5)) { ns_cpy(p->name, sizeof p->name, line + 5); ns_clean(p->name); continue; }
		if (!strncmp(line, "version|", 8)) { p->ver = atoi(line + 8); continue; }
		if (strncmp(line, "rule|", 5)) { snprintf(err, en, _("第 %d 行不認得"), ln); free(t); return -1; }
		if (p->n >= 128) { snprintf(err, en, "%s", _("規則太多（上限 128 條）")); free(t); return -1; }
		PolRule *r = &p->r[p->n];
		memset(r, 0, sizeof *r);
		r->sev = 2;
		int have_ports = 0, have_scope = 0;
		char *sp2;
		for (char *f = strtok_r(line + 5, "|", &sp2); f; f = strtok_r(NULL, "|", &sp2)) {
			if (!strncmp(f, "scope=", 6)) {
				const char *s = f + 6;
				have_scope = 1;
				if (!strcmp(s, "all")) r->scope_kind = PS_ALL;
				else if (!strncmp(s, "cidr:", 5)) { NsCidr c; if (ns_range_parse(s + 5, &c) || !ns_ip_private(c.base)) { snprintf(err, en, _("第 %d 行：網段不合法"), ln); free(t); return -1; } r->scope_kind = PS_CIDR; ns_cpy(r->scope_arg, sizeof r->scope_arg, s + 5); }
				else if (!strncmp(s, "cat:", 4)) { int c = ns_cat_from_key(s + 4); if (!c) { snprintf(err, en, _("第 %d 行：未知的設備類別"), ln); free(t); return -1; } r->scope_kind = PS_CAT; ns_cpy(r->scope_arg, sizeof r->scope_arg, s + 4); }
				else if (!strncmp(s, "mac:", 4)) { char m[18]; ns_mac_norm(s + 4, m); if (!m[0]) { snprintf(err, en, _("第 %d 行：MAC 不合法"), ln); free(t); return -1; } r->scope_kind = PS_MAC; ns_cpy(r->scope_arg, sizeof r->scope_arg, m); }
				else if (!strncmp(s, "label:", 6)) { r->scope_kind = PS_LABEL; ns_cpy(r->scope_arg, sizeof r->scope_arg, s + 6); ns_clean(r->scope_arg); if (!r->scope_arg[0]) { snprintf(err, en, _("第 %d 行：標籤是空的"), ln); free(t); return -1; } }
				else { snprintf(err, en, _("第 %d 行：不認得的範圍"), ln); free(t); return -1; }
			} else if (!strncmp(f, "deny=", 5) || !strncmp(f, "allow=", 6)) {
				r->allow_only = f[0] == 'a';
				ns_cpy(r->ports, sizeof r->ports, strchr(f, '=') + 1);
				if (!spec_valid(r->ports)) { snprintf(err, en, _("第 %d 行：埠規格不合法"), ln); free(t); return -1; }
				have_ports = 1;
			} else if (!strncmp(f, "sev=", 4)) r->sev = !strcmp(f + 4, "high") ? 3 : !strcmp(f + 4, "mid") ? 2 : !strcmp(f + 4, "low") ? 1 : 2;
			else if (!strncmp(f, "note=", 5)) { ns_cpy(r->note, sizeof r->note, f + 5); ns_clean(r->note); }
			else if (!strncmp(f, "except=", 7)) {
				char *a = f + 7, *b = strchr(a, ';');
				if (!b) { snprintf(err, en, _("第 %d 行：例外格式是 MAC;理由;到期日"), ln); free(t); return -1; }
				*b++ = 0;
				char *c = strchr(b, ';');
				if (c) *c++ = 0;
				ns_mac_norm(a, r->ex_mac);
				if (!r->ex_mac[0]) { snprintf(err, en, _("第 %d 行：例外的 MAC 不合法"), ln); free(t); return -1; }
				ns_cpy(r->ex_why, sizeof r->ex_why, b); ns_clean(r->ex_why);
				if (c && c[0]) { struct tm tm; memset(&tm, 0, sizeof tm); if (!strptime(c, "%Y-%m-%d", &tm)) { snprintf(err, en, _("第 %d 行：到期日格式是 YYYY-MM-DD"), ln); free(t); return -1; } tm.tm_hour = 23; tm.tm_min = 59; tm.tm_isdst = -1; r->ex_until = mktime(&tm); }
			} else { snprintf(err, en, _("第 %d 行：不認得的欄位 %.20s"), ln, f); free(t); return -1; }
		}
		if (!have_scope || !have_ports) { snprintf(err, en, _("第 %d 行：缺少 scope 或 deny／allow"), ln); free(t); return -1; }
		p->n++;
	}
	free(t);
	return 0;
}

/* ---------------------------------------------------------------- 範本（建議，不是預設強制） */
static const struct { const char *id, *title, *text; } tpls[] = {
	{ "office", N_("一般辦公網路"),
	  "name|一般辦公網路\nversion|1\n"
	  "rule|scope=all|deny=23,21,69,512-514|sev=high|note=明文協定：帳號密碼會被看見，請改用 SSH／SFTP\n"
	  "rule|scope=all|deny=5900|sev=high|note=VNC 驗證弱，請改用有加密的遠端工具\n"
	  "rule|scope=all|deny=3389|sev=mid|note=遠端桌面只應開在授權設備\n"
	  "rule|scope=all|deny=3306,5432,1433,1521,27017,6379,9200,11211|sev=high|note=資料庫埠只應開在伺服器\n"
	  "rule|scope=cat:server|allow=22,80,443,3306,5432,1433,1521,27017,6379,9200,3389,5900,25,53,389,445,2049,8080,8443|sev=low|note=伺服器可以開資料庫與管理埠\n" },
	{ "printer", N_("印表機"),
	  "name|印表機\nversion|1\n"
	  "rule|scope=cat:printer|allow=631,9100,515,80,443,161,udp:161,5353,udp:5353,137,udp:137,3702|sev=mid|note=印表機只需要列印與管理網頁\n" },
	{ "camera", N_("攝影機／IoT"),
	  "name|攝影機／IoT\nversion|1\n"
	  "rule|scope=cat:camera|allow=554,80,443,8000,8080,8443,8554,37777|sev=mid|note=攝影機只需要串流與管理網頁\n"
	  "rule|scope=cat:iot|allow=80,443,8080,8883,1883,8000|sev=mid|note=IoT 只需要網頁與訊息協定\n"
	  "rule|scope=cat:camera|deny=23,21|sev=high|note=攝影機的 Telnet／FTP 常是入侵入口\n" },
	{ "strict", N_("嚴格"),
	  "name|嚴格\nversion|1\n"
	  "rule|scope=all|allow=22,80,443|sev=high|note=預設只允許 SSH、HTTP、HTTPS；其他服務逐一以較具體的規則開放\n"
	  "rule|scope=cat:server|allow=22,80,443,53,25,587,993,3306,5432,8080,8443|sev=mid|note=伺服器常用服務\n"
	  "rule|scope=cat:printer|allow=631,9100,515,80,443|sev=mid|note=印表機\n"
	  "rule|scope=cat:camera|allow=554,80,443|sev=mid|note=攝影機\n" },
	{ "loose", N_("寬鬆"),
	  "name|寬鬆\nversion|1\n"
	  "rule|scope=all|deny=23,512-514,69|sev=high|note=只擋最危險的明文管理協定\n" },
};
const char *policy_template_name(int i, const char **title) { if (i < 0 || i >= (int)LEN_(tpls)) return NULL; if (title) *title = _(tpls[i].title); return tpls[i].id; }
int policy_template(const char *name, Policy *p)
{
	for (size_t i = 0; i < LEN_(tpls); i++)
		if (!strcmp(name, tpls[i].id)) { char e[100]; return policy_parse(tpls[i].text, p, e, sizeof e); }
	return -1;
}

/* ---------------------------------------------------------------- 存取 */
static void ppath(char *o, size_t n, const char *f) { snprintf(o, n, "%s/%s", ns_data_dir(), f); }
int policy_load(Policy *p)
{
	char path[600];
	ppath(path, sizeof path, "policy.txt");
	char *t = ns_read_file(path, NULL);
	memset(p, 0, sizeof *p);
	if (!t) return -1;
	char e[120];
	int r = policy_parse(t, p, e, sizeof e);
	free(t);
	if (r) memset(p, 0, sizeof *p);
	return r;
}
int policy_save(const Policy *p, const char *why)
{
	char path[600], *buf = malloc(70000);
	if (!buf) return -1;
	ppath(path, sizeof path, "policy.txt");
	int n = policy_format(p, buf, 70000);
	int r = ns_atomic_write(path, buf, (size_t)n);
	free(buf);
	if (!r) {       /* 修改紀錄（本機）：時間、使用者、原因、規則數 */
		ppath(path, sizeof path, "policy.log");
		FILE *f = fopen(path, "a");
		if (f) {
			flock(fileno(f), LOCK_EX);
			const char *u = getenv("USER");
			fprintf(f, "%ld\t%s\t%s\t%d 條規則\n", (long)time(NULL), u ? u : "?", why ? why : "", p->n);
			fclose(f);
		}
	}
	return r;
}
