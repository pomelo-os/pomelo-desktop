/* SPDX-License-Identifier: GPL-3.0-or-later */
/* quick-ctl.c — 快速通道：防火牆、備份、VPN、容器、虛擬機器、外接裝置、系統更新、登入失敗統計
 *（由 quick.c 在 quick_parse 之前 #include；工具在 ctl.c：pomelo_query 查詢、pomelo_act 處理）
 *
 * 這些以前都走 run_command（要先打開「允許小幫手執行指令」，預設是關的，所以其實用不了）；現在查詢走 pomelo_query（唯讀，不用確認），
 * 處理走 pomelo_act（一律跳確認視窗，使用者按下才做）。這裡只決定「呼叫哪個工具、帶什麼參數」，埠與 IP 先嚴格驗證，
 * 不是合法值就不處理（交給模型，由工具再驗證一次）。說法都是整句比對，有歧義的（例如「關閉 80 port」是擋掉還是停程式）
 * 一律進確認視窗，視窗裡寫清楚「擋掉哪個埠、對誰、協定」。簡體與英文的常見說法一起收。 */

/* ---- 埠與 IP ---- */

/* 「埠」的各種寫法 */
static const char *const *QC_PORTW = QL("連接埠", "連線埠", "通訊埠", "通信埠", "埠口", "端口", "埠", "port", "號", "号");

/* 從 z 開始讀埠：可以先寫 tcp／udp，數字（也可以 8000-8100），然後可有可無的「埠」「port」，然後可有可無的「/tcp」「tcp」。
 * 成功回傳後面的位置；had_word＝有沒有說「埠」；失敗回傳 NULL */
static const char *qc_port(const char *z, char *port, size_t pn, char *proto, size_t prn, int *had_word)
{
	char buf[24];
	size_t k = 0;
	const char *y = z;
	proto[0] = 0;
	*had_word = 0;
	if (!strncmp(y, "tcp", 3) || !strncmp(y, "udp", 3)) { snprintf(proto, prn, "%.3s", y); y += 3; eat_any(&y, QL("埠", "port")); }
	else if (!strncmp(y, "port", 4) && isdigit((unsigned char)y[4])) y += 4;   /* port 443 */
	if (!isdigit((unsigned char)*y)) return NULL;
	int d = 0;
	while (isdigit((unsigned char)*y) && d < 5) { buf[k++] = *y++; d++; }
	if (*y == '-' && isdigit((unsigned char)y[1])) {
		buf[k++] = *y++;
		d = 0;
		while (isdigit((unsigned char)*y) && d < 5) { buf[k++] = *y++; d++; }
	}
	buf[k] = 0;
	if (isdigit((unsigned char)*y)) return NULL;
	*had_word = eat_any(&y, QC_PORTW);
	if (*y == '/') y++;
	if (!proto[0] && (!strncmp(y, "tcp", 3) || !strncmp(y, "udp", 3))) { snprintf(proto, prn, "%.3s", y); y += 3; }
	if (!ctl_port_ok(buf, port, pn)) return NULL;
	return y;
}

/* 從 z 開始讀 IPv4（可以加 /前綴長度）；成功回傳後面的位置 */
static const char *qc_ip(const char *z, char *ip, size_t n)
{
	char buf[40];
	size_t k = 0;
	const char *y = z;
	while ((isdigit((unsigned char)*y) || *y == '.') && k < 16) buf[k++] = *y++;
	if (*y == '/' && isdigit((unsigned char)y[1])) {
		buf[k++] = *y++;
		int d = 0;
		while (isdigit((unsigned char)*y) && d < 2) { buf[k++] = *y++; d++; }
	}
	buf[k] = 0;
	if (k < 7 || !strchr(buf, '.') || !ctl_ip_ok(buf, 1, ip, n)) return NULL;
	return y;
}

static int qc_fw(QPlan *p, const char *act, const char *port, const char *proto, const char *src)
{
	set_tool(p, "pomelo_act", "{\"action\":\"%s\",\"target\":\"%s\",\"protocol\":\"%s\",\"source\":\"%s\"}", act, port, proto[0] ? proto : "tcp", src ? src : "");
	return 1;
}

static int q_firewall(const char *s, QPlan *p)
{
	const char *x = s;
	for (int k = 0; k < 3 && eat_any(&x, QL("請問", "請幫我", "幫我", "帮我", "請", "请", "小柚", "可以幫我", "查一下", "看一下", "一下", "把", "將")); k++) {}
	/* 查詢 */
	if (eq_any(x, QL("防火牆開著", "防火牆有開", "防火牆有沒有開", "防火牆開了", "防火牆狀態", "防火牆怎麼樣", "防火牆正常", "防火墙开着", "防火墙状态", "firewallstatus", "isthefirewallon", "防火牆有啟用", "防火牆啟用了"))) { set_tool(p, "pomelo_query", "{\"item\":\"firewall_status\"}"); return 1; }
	if (eq_any(x, QL("防火牆有哪些規則", "列出防火牆規則", "防火牆規則", "防火牆規則有哪些", "看防火牆規則", "顯示防火牆規則", "防火牆開了哪些埠", "防火牆開放了哪些埠", "防火牆有開哪些埠", "防火牆開了哪些port", "哪些埠被開放", "哪些埠有開",
	                 "防火墙规则", "列出防火墙规则", "防火墙有哪些规则", "listfirewallrules", "firewallrules", "showfirewallrules", "whichportsareopen"))) { set_tool(p, "pomelo_query", "{\"item\":\"firewall_rules\"}"); return 1; }
	if (eq_any(x, QL("有哪些ip被封鎖", "有哪些ip被封鎖了", "封鎖了哪些ip", "封鎖清單", "誰被封鎖了", "哪些ip被封鎖", "被封鎖的ip", "封鎖的ip有哪些", "目前封鎖了哪些ip", "封鎖名單", "有哪些ip被封锁", "bannedips", "whoisbanned", "listbannedips"))) { set_tool(p, "pomelo_query", "{\"item\":\"firewall_bans\"}"); return 1; }
	/* 解除封鎖 IP */
	{
		const char *y = x;
		char ip[48];
		if (eat_any(&y, QL("解除封鎖", "解除封锁", "解封", "取消封鎖", "unban")) && qc_ip(y, ip, sizeof ip) && !*qc_ip(y, ip, sizeof ip)) {
			set_tool(p, "pomelo_act", "{\"action\":\"firewall_unban\",\"target\":\"%s\"}", ip);
			return 1;
		}
	}
	const char *const *allow_strong = QL("只允許", "只允许", "只開放", "只开放", "只讓", "只让", "開放", "开放", "允許", "允许", "放行", "讓", "让", "onlyallow", "allow", "open");
	const char *const *allow_weak = QL("打開", "打开", "開啟", "开启", "啟用", "启用", "開", "开");   /* 要說了「埠」才算（「打開 8080」不一定是埠） */
	const char *const *deny_ban = QL("封鎖", "封锁", "擋掉", "挡掉", "擋住", "挡住", "ban", "block");
	const char *const *deny_port = QL("封閉", "封闭", "關閉", "关闭", "關掉", "关掉", "拒絕", "拒绝", "禁止", "deny", "close");
	const char *const *connect = QL("連線到", "連線至", "連到", "連上", "連進", "連入", "連線", "連", "存取", "訪問", "访问", "進入", "连到", "连上", "连", "toconnectto", "connectto", "toaccess", "accessto", "to", "onport");
	const char *const *give = QL("只開放給", "只允許", "只給", "開放給", "只开放给", "給", "给", "for", "to");
	for (int pass = 0; pass < 3; pass++) {   /* 0：開放（強）　1：開放（弱）　2：擋掉 */
		const char *y = x;
		int is_ban = 0, is_deny = 0;
		if (pass == 0 && !eat_any(&y, allow_strong)) continue;
		if (pass == 1 && !eat_any(&y, allow_weak)) continue;
		if (pass == 2) {
			if (eat_any(&y, deny_ban)) is_ban = 1;
			else if (eat_any(&y, deny_port)) is_deny = 1;
			else continue;
		}
		char port[16], proto[8], ip[48];
		int word = 0;
		const char *e = qc_ip(y, ip, sizeof ip);   /* 先看是不是 IP（「1.2.3.4」開頭的 1 不是埠） */
		if (e) {
			if (!*e && pass == 2 && is_ban) { set_tool(p, "pomelo_act", "{\"action\":\"firewall_ban\",\"target\":\"%s\"}", ip); return 1; }
			/* 「只允許 1.2.3.4 連 443」「開放 IP 連到 443 埠」「擋掉 1.2.3.4 連 80 port」 */
			const char *c = e;
			eat_any(&c, connect);
			const char *r2 = qc_port(c, port, sizeof port, proto, sizeof proto, &word);
			if (r2 && !*r2 && (c != e || word)) return qc_fw(p, pass == 2 ? "firewall_deny" : "firewall_allow", port, proto, ip);
			continue;
		}
		const char *r = qc_port(y, port, sizeof port, proto, sizeof proto, &word);
		if (r) {
			/* 「開放 443」「打開 443 port」「封鎖 80 埠」「關閉 80 port」；「443 只開放給 IP」 */
			if (!*r && (word || pass == 0)) return qc_fw(p, pass == 2 ? "firewall_deny" : "firewall_allow", port, proto, "");
			const char *g = r;
			if (pass != 2 && eat_any(&g, give) && qc_ip(g, ip, sizeof ip) && !*qc_ip(g, ip, sizeof ip)) return qc_fw(p, "firewall_allow", port, proto, ip);
		}
		(void)is_deny;
	}
	/* 「80 port 擋掉」「把 443 埠打開」：埠在前面、動作在後面（要說了「埠」） */
	{
		char port[16], proto[8];
		int word = 0;
		const char *r = qc_port(x, port, sizeof port, proto, sizeof proto, &word);
		if (r && word) {
			if (eq_any(r, QL("打開", "打开", "開啟", "开启", "開放", "开放", "允許", "允许", "放行", "開起來", "打開來", "open", "allow"))) return qc_fw(p, "firewall_allow", port, proto, "");
			if (eq_any(r, QL("關閉", "关闭", "封閉", "封闭", "擋掉", "挡掉", "擋住", "挡住", "關掉", "关掉", "封鎖", "封锁", "拒絕", "拒绝", "禁止", "關起來", "close", "block", "deny"))) return qc_fw(p, "firewall_deny", port, proto, "");
		}
	}
	return 0;
}

/* 備份（pomelo-backup）：查詢走 pomelo_query、「幫我備份」走 pomelo_act（跳確認視窗）、開視窗走 open_settings。
 * 「幫我備份」只會跑已經設定好的備份計畫，不會自己決定備份什麼、備份到哪裡。 */
static int q_backup(const char *s, QPlan *p)
{
	const char *x = s;
	for (int k = 0; k < 3 && eat_any(&x, QL("請問", "請幫我", "幫我", "帮我", "請", "请", "小柚", "可以幫我", "查一下", "看一下", "一下", "我", "電腦")); k++) {}
	const struct { const char *tool, *args; const char *const *say; } t[] = {
		{ "pomelo_query", "{\"item\":\"backup_status\"}",
		  QL("有沒有備份", "有備份", "有沒有做備份", "有做備份", "有沒有備份過", "有備份過", "有在備份", "有沒有在備份", "檢查備份", "備份狀態", "備份狀況", "備份正常", "備份正常嗎",
		     "上次備份是什麼時候", "上次備份什麼時候", "上次備份是幾號", "上次備份", "最後一次備份", "最近一次備份", "最後一次備份是什麼時候", "最近一次備份是什麼時候", "多久沒備份了", "有幾天沒備份",
		     "有没有备份", "有备份", "上次备份是什么时候", "最后一次备份", "备份状态", "isthereabackup", "doihaveabackup", "whenwasmylastbackup", "lastbackup", "backupstatus", "ismydatabackedup") },
		{ "pomelo_query", "{\"item\":\"backup_list\"}",
		  QL("有哪些備份計畫", "備份計畫", "列出備份計畫", "備份計畫有哪些", "有什麼備份計畫", "有幾個備份計畫", "備份計劃", "有哪些备份计划", "备份计划", "backupplans", "listbackupplans", "whatbackupplansdoihave") },
		{ "pomelo_act", "{\"action\":\"backup_run\"}",
		  QL("備份", "立刻備份", "立即備份", "現在備份", "馬上備份", "開始備份", "備份一下", "備份電腦", "備份資料", "備份檔案", "做備份", "做一次備份", "现在备份", "立即备份", "备份一下", "backupnow", "backupmycomputer", "runbackup", "startbackup") },
		{ "open_settings", "{\"page\":\"backup_setup\"}",
		  QL("備份設定", "設定備份", "設定自動備份", "設定備份計畫", "新增備份", "新增備份計畫", "怎麼備份", "如何備份", "備份要怎麼設定", "設定備份要怎麼做", "备份设置", "设置备份", "setupbackup", "setupbackups", "configurebackup", "howdoibackup", "howtobackup") },
		{ "open_settings", "{\"page\":\"backup\"}",
		  QL("開啟備份", "打開備份", "開啟備份程式", "打開備份程式", "備份程式", "備份管理", "打开备份", "openbackup", "backupapp") },
		{ "open_settings", "{\"page\":\"backup_restore\"}",
		  QL("還原檔案", "還原備份", "還原誤刪的檔案", "找回誤刪的檔案", "找回刪掉的檔案", "找回被刪掉的檔案", "還原刪掉的檔案", "還原被刪掉的檔案", "從備份還原", "從備份還原檔案", "還原檔案從備份", "还原文件", "还原备份", "找回误删的文件", "restorefiles", "restorefromabackup", "restorebackup", "recoverdeletedfiles", "undeletefiles") },
	};
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
		if (!eq_any(x, t[i].say)) continue;
		set_tool(p, t[i].tool, "%s", t[i].args);
		return 1;
	}
	return 0;
}

/* VPN 伺服器（pomelo-vpn）：「VPN 有幾個人連線」走 pomelo_query；建立、設定只「開啟精靈」，不自動執行任何設定，由使用者在精靈裡逐步確認。
 * 不處理「VPN 連線」這類客戶端用語（連上別人的 VPN 是網路設定的事，不在這裡）。 */
static int q_vpn(const char *s, QPlan *p)
{
	const char *x = s;
	for (int k = 0; k < 3 && eat_any(&x, QL("請問", "請幫我", "幫我", "帮我", "請", "请", "小柚", "可以幫我", "查一下", "看一下", "一下", "我", "電腦", "這台")); k++) {}
	const struct { const char *tool, *args; const char *const *say; } t[] = {
		{ "pomelo_query", "{\"item\":\"vpn_status\"}",
		  QL("vpn有幾個人連線", "vpn有幾個人連線了", "vpn有幾個人連線中", "vpn有幾個人連上", "vpn有多少人連線", "vpn有幾台連線", "vpn有幾個客戶端連線", "有幾個人連上vpn", "有幾個人連vpn", "有幾個人連線vpn",
		     "vpn伺服器有幾個人連線", "openvpn有幾個人連線", "vpn狀態", "vpn伺服器狀態", "vpn伺服器正常嗎", "vpn正常嗎", "openvpn狀態", "openvpn正常嗎", "tailscale狀態", "tailscale正常嗎", "vpn伺服器有在運作嗎", "vpn有在運作嗎",
		     "vpn服务器状态", "vpn有几个人连线", "howmanypeopleareconnectedtothevpn", "vpnstatus", "openvpnstatus", "tailscalestatus", "isthevpnserverrunning") },
		{ "pomelo_query", "{\"item\":\"vpn_diagnose\"}",
		  QL("為什麼vpn連不上", "vpn為什麼連不上", "vpn連不上", "vpn連不上怎麼辦", "vpn診斷", "診斷vpn", "vpn伺服器診斷", "vpn為什麼不能連", "vpn为什么连不上", "vpn连不上", "diagnosevpn", "vpndiagnose", "whycanticonnecttothevpn", "whycantconnecttovpn") },
		{ "pomelo_query", "{\"item\":\"vpn_clients\"}",
		  QL("vpn客戶端清單", "vpn有哪些使用者", "vpn使用者清單", "列出vpn客戶端", "vpn有哪些客戶端", "vpn客戶端有哪些", "vpn客户端清单", "列出vpn使用者", "vpnclients", "listvpnclients", "listvpnusers") },
		{ "open_settings", "{\"page\":\"vpn_openvpn\"}",
		  QL("建立vpn", "建立vpn伺服器", "建立openvpn伺服器", "設定vpn伺服器", "設定openvpn", "設定openvpn伺服器", "架設vpn", "架設vpn伺服器", "架設openvpn", "我想要有vpn伺服器", "怎麼架vpn", "怎麼建立vpn", "新增vpn使用者", "新增vpn客戶端",
		     "新增openvpn使用者", "新增openvpn客戶端", "建立vpn使用者", "建立vpn客戶端", "撤銷vpn使用者", "vpn使用者", "建立vpn服务器", "设置openvpn", "setupavpnserver", "createavpnserver", "setupopenvpn", "addavpnuser", "addvpnclient") },
		{ "open_settings", "{\"page\":\"vpn_tailscale\"}",
		  QL("設定tailscale", "安裝tailscale", "tailscale設定", "開啟tailscale", "打開tailscale", "setuptailscale", "installtailscale", "opentailscale") },
		{ "open_settings", "{\"page\":\"vpn\"}",
		  QL("vpn伺服器", "開啟vpn伺服器", "打開vpn伺服器", "vpn設定精靈", "openvpn", "openvpn伺服器", "vpnserver", "openvpnserver", "打开vpn服务器") },
	};
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
		if (!eq_any(x, t[i].say)) continue;
		set_tool(p, t[i].tool, "%s", t[i].args);
		return 1;
	}
	return 0;
}

/* ---- 名稱（虛擬機器、容器、外接裝置）：從原句裡取（qnorm 會把空白、大小寫抹掉，名稱要原樣） ---- */

/* 在原句 q（不分大小寫）裡找 verbs 之一，後面可以接 nouns 之一，其餘就是名稱；名稱頭尾的空白、標點、「吧」「一下」去掉 */
static int qc_name(const char *q, const char *const *verbs, const char *const *nouns, char *out, size_t n)
{
	size_t ql = strlen(q);
	if (ql > 300) return 0;
	for (const char *const *v = verbs; *v; v++) {
		const char *at = strcasestr(q, *v);
		if (!at) continue;
		const char *y = at + strlen(*v);
		while (*y == ' ') y++;
		int hadn = 0;
		for (const char *const *nn = nouns; *nn; nn++) {
			size_t l = strlen(*nn);
			if (!strncasecmp(y, *nn, l)) { y += l; hadn = 1; break; }
		}
		if (!hadn) continue;
		while (*y == ' ' || !strncmp(y, "：", 3) || !strncmp(y, "「", 3) || !strncmp(y, "『", 3) || *y == ':' || *y == '"') y += *y == ' ' || *y == ':' || *y == '"' ? 1 : 3;
		snprintf(out, n, "%s", y);
		for (int ch = 1; ch;) {
			ch = 0;
			size_t l = strlen(out);
			while (l && (out[l - 1] == ' ' || out[l - 1] == '.' || out[l - 1] == '!' || out[l - 1] == '?' || out[l - 1] == '"')) out[--l] = 0, ch = 1;
			static const char *const tail[] = { "」", "』", "。", "！", "？", "吧", "一下", "好嗎", "嗎", "啦", "喔", "囉", "吗", "please", NULL };
			for (int i = 0; tail[i]; i++) {
				size_t tl = strlen(tail[i]);
				if (l > tl && !strcasecmp(out + l - tl, tail[i])) { out[l - tl] = 0; ch = 1; break; }
			}
		}
		if (out[0] && strlen(out) <= 80) return 1;
	}
	return 0;
}

static int q_ctl(const char *q, const char *s, QPlan *p)
{
	const char *x = s;
	for (int k = 0; k < 3 && eat_any(&x, QL("請問", "請幫我", "幫我", "帮我", "請", "请", "小柚", "可以幫我", "查一下", "看一下", "檢查一下", "一下", "我的", "我", "電腦")); k++) {}
	/* 查詢 */
	const struct { const char *item; const char *const *say; } t[] = {
		{ "docker_list", QL("有哪些容器", "docker有哪些容器", "docker容器", "列出容器", "列出docker容器", "容器清單", "哪些容器在跑", "有哪些docker容器", "docker狀態", "有哪些容器在執行", "有哪些容器正在執行", "容器有哪些", "docker容器有哪些", "docker有哪些", "有哪些容器在跑",
		                    "有哪些容器正在跑", "docker容器清單", "docker容器列表", "有哪些容器", "有哪些docker容器在跑", "有哪些容器在运行", "有哪些docker容器", "listcontainers", "dockercontainers", "whatcontainersarerunning", "listdockercontainers", "mydockercontainers") },
		{ "vm_list", QL("有哪些虛擬機器", "虛擬機器清單", "列出虛擬機器", "有哪些虛擬機", "虛擬機器有哪些", "虛擬機器狀態", "有哪些vm", "列出虛擬機", "有幾台虛擬機器", "有什麼虛擬機器", "虛擬機器列表", "有哪些虛擬機器在跑", "哪些虛擬機器在跑",
		                "有哪些虚拟机", "虚拟机列表", "列出虚拟机", "listvms", "listvirtualmachines", "myvirtualmachines", "whatvirtualmachinesdoihave", "whichvmsarerunning") },
		{ "storage_devices", QL("有哪些外接裝置", "有哪些外接硬碟", "外接裝置", "有哪些隨身碟", "有接什麼隨身碟", "有哪些儲存裝置", "有哪些磁碟", "列出外接裝置", "有接什麼外接裝置", "有接外接硬碟嗎", "有接隨身碟嗎", "有哪些硬碟", "外接硬碟有哪些", "有沒有接外接硬碟", "有沒有接隨身碟",
		                        "有哪些外接设备", "有哪些外接设备", "有哪些u盘", "listexternaldrives", "whatdrivesareconnected", "externaldrives", "listdrives", "whatusbdrivesareconnected") },
		{ "storage_usage", QL("硬碟空間用在哪", "空間都用在哪", "什麼佔了最多空間", "什麼佔用空間", "哪些檔案最佔空間", "哪個資料夾最大", "哪個資料夾佔最多空間", "硬碟被什麼佔滿了", "硬碟被什麼佔滿", "空間被什麼用掉了", "硬碟空間被什麼用掉了", "什麼東西佔最多空間", "硬碟空間都用到哪去了",
		                      "磁碟空間用在哪", "空間用在哪", "空間用到哪去了", "哪裡佔最多空間", "磁盘空间用在哪", "空间用在哪", "whatistakingupspace", "whatsusingmydiskspace", "whatisusingdiskspace", "whereisallmydiskspacegoing") },
		{ "update_check", QL("有哪些更新", "有什麼更新", "有哪些可以更新的", "有哪些可更新的套件", "更新清單", "有哪些套件可以更新", "可以更新哪些套件", "有哪些套件要更新", "有哪些软件可以更新", "whatupdatesareavailable", "listupdates", "whatcanbeupdated", "showupdates") },
		{ "network_diagnose", QL("診斷網路", "網路診斷", "診斷一下網路", "诊断网络", "网络诊断", "diagnosenetwork", "diagnosethenetwork", "networkdiagnosis") },
	};
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
		if (!eq_any(x, t[i].say)) continue;
		set_tool(p, "pomelo_query", "{\"item\":\"%s\"}", t[i].item);
		return 1;
	}
	/* 開日誌檢視器 */
	if (eq_any(x, QL("打開日誌", "開啟日誌", "看日誌", "看系統日誌", "系統日誌", "日誌檢視器", "查看日誌", "打開系統日誌", "开启日志", "打开日志", "系统日志", "openlogs", "viewlogs", "showlogs", "systemlogs")))
	{ set_tool(p, "open_settings", "{\"page\":\"doctor_logs\"}"); return 1; }
	/* 安裝系統更新 */
	if (eq_any(x, QL("安裝系統更新", "安裝更新", "更新系統", "全部更新", "把系統更新", "更新電腦", "安裝全部更新", "安裝所有更新", "更新全部", "更新所有套件", "系統升級", "升級系統", "更新系統套件", "把更新裝一裝", "安装系统更新", "安装更新", "更新系统", "全部更新",
	                 "upgradethesystem", "installupdates", "updatemycomputer", "updateeverything", "installallupdates", "updatethesystem", "installsystemupdates", "applyupdates")))
	{ set_tool(p, "pomelo_act", "{\"action\":\"update_apply\"}"); return 1; }
	/* 退出外接裝置（「退出全螢幕」「卸載 htop」不是：後面一定要是裝置的名稱詞） */
	{
		const char *y = x;
		if (eat_any(&y, QL("安全移除", "安全退出", "退出", "彈出", "弹出", "eject", "safelyremove", "safelyeject"))) {
			eat_any(&y, QL("我的", "那個", "這個", "那个", "这个", "the", "my"));
			if (eq_any(y, QL("隨身碟", "外接硬碟", "外接裝置", "外接碟", "usb", "usb隨身碟", "usb裝置", "外接储存", "u盘", "外接設備", "外接硬盘", "externaldrive", "usbdrive", "usbstick", "drive", "externalharddrive", "externalharddisk")))
			{ set_tool(p, "pomelo_act", "{\"action\":\"storage_eject\"}"); return 1; }
			char name[100];
			static const char *const nv[] = { "安全移除", "安全退出", "退出", "彈出", "eject", NULL };
			static const char *const nn[] = { "外接硬碟", "隨身碟", "外接裝置", "外接碟", "usb隨身碟", "usb", "裝置", "drive", NULL };
			if (qc_name(q, nv, nn, name, sizeof name) && strlen(name) >= 2 && name[0] != '/') { set_tool(p, "pomelo_act", "{\"action\":\"storage_eject\",\"target\":%s}", jq(name)); return 1; }
		}
	}
	/* 虛擬機器、容器：啟動、關閉（強制關閉要明講）；名稱照原句 */
	{
		static const char *const vm_noun[] = { "虛擬機器", "虛擬機", "虛擬主機", "虚拟机", "virtualmachine", "virtual machine", "vm", NULL };
		static const char *const dk_noun[] = { "docker容器", "docker 容器", "容器", "container", NULL };
		static const char *const start_v[] = { "啟動", "開啟", "打開", "開機", "啟用", "启动", "开启", "打开", "开机", "power on", "poweron", "turn on", "turnon", "start", "boot", NULL };
		static const char *const stop_v[] = { "關閉", "關機", "停止", "關掉", "关闭", "关机", "停掉", "shut down", "shutdown", "power off", "poweroff", "turn off", "turnoff", "stop", NULL };
		static const char *const kill_v[] = { "強制關閉", "強制關機", "強制停止", "強制結束", "强制关闭", "强制关机", "force stop", "force shutdown", "force off", "kill", NULL };
		char name[100];
		/* 強制關閉要先比對（不然「強制關閉」會被當成「關閉」） */
		if (qc_name(q, kill_v, vm_noun, name, sizeof name)) { set_tool(p, "pomelo_act", "{\"action\":\"vm_kill\",\"target\":%s}", jq(name)); return 1; }
		if (qc_name(q, start_v, vm_noun, name, sizeof name)) { set_tool(p, "pomelo_act", "{\"action\":\"vm_start\",\"target\":%s}", jq(name)); return 1; }
		if (qc_name(q, stop_v, vm_noun, name, sizeof name)) { set_tool(p, "pomelo_act", "{\"action\":\"vm_stop\",\"target\":%s}", jq(name)); return 1; }
		int clus = strstr(q, "叢集") || strstr(q, "集群") || strcasestr(q, "cluster");
		if (!clus && qc_name(q, start_v, dk_noun, name, sizeof name)) { set_tool(p, "pomelo_act", "{\"action\":\"docker_start\",\"target\":%s}", jq(name)); return 1; }
		if (!clus && qc_name(q, stop_v, dk_noun, name, sizeof name)) { set_tool(p, "pomelo_act", "{\"action\":\"docker_stop\",\"target\":%s}", jq(name)); return 1; }
	}
	/* 登入失敗之後說「封鎖第 1 個」：用上一次統計出來的 IP（沒有統計就請他先問） */
	{
		const char *y = x;
		int n = 0, l;
		if (eat_any(&y, QL("封鎖", "封锁", "擋掉", "ban", "block")) && eat_any(&y, QL("第", "no", "number", "#")) && (l = qnum(y, &n)) && n >= 1 && n <= 10) {
			y += l;
			eat_any(&y, QL("個", "个", "名", "個ip", "個來源", "號"));
			if (!*y) {
				if (ctl_last_n >= n && pm_now_ms() - ctl_last_at < 30 * 60 * 1000L) set_tool(p, "pomelo_act", "{\"action\":\"firewall_ban\",\"target\":\"%s\"}", ctl_last_ips[n - 1]);
				else { snprintf(p->reply, sizeof p->reply, "%s", _("我手上沒有剛列出來的 IP 清單。先說「有哪些 IP 登入失敗」，我列出來之後，你再說「封鎖第 1 個」。")); p->kind = Q_REPLY; }
				return 1;
			}
		}
	}
	return 0;
}

/* 異常登入、登入失敗、有人猜密碼 → 依來源 IP 統計（唯讀；可以接著說「封鎖第 1 個」，封鎖會跳確認視窗） */
static int q_failed_logins(const char *s, QPlan *p)
{
	static const char *const key[] = { "登入失敗", "登入失败", "登錄失敗", "登录失败", "異常登入", "异常登录", "異常登錄", "可疑登入", "可疑登录", "失敗登入", "失败登录", "登入嘗試", "嘗試登入", "试图登录", "想登入我", "想登入電腦",
		"想登錄", "試著登入", "想連進我的電腦", "想連進來", "猜我的密碼", "猜密碼", "猜我密碼", "猜我的密码", "破解我的密碼", "暴力破解", "暴力登入", "failedlogin", "failedtolog", "failedlogon", "loginattempts", "bruteforce", "guessingmypassword", "guessmypassword", "invalidlogin", NULL };
	static const char *const how[] = { "怎麼", "怎么", "為什麼", "为什么", "如何", "什麼意思", "什么意思", "要怎樣", "怎樣", NULL };
	int hit = 0;
	for (int i = 0; key[i]; i++) if (strstr(s, key[i])) hit = 1;
	if (!hit) return 0;
	for (int i = 0; how[i]; i++) if (strstr(s, how[i])) return 0;   /* 「怎麼防止登入失敗」這類問做法的，交給知識庫與模型 */
	if (!strncmp(s, "how", 3) || !strncmp(s, "why", 3) || !strncmp(s, "whatdoes", 8) || !strncmp(s, "whatis", 6)) return 0;
	if (strlen(s) > 120) return 0;
	set_tool(p, "pomelo_query", "{\"item\":\"failed_logins\"}");
	return 1;
}

/* 封包分析器：只開視窗（不自動擷取；要在視窗內同意使用須知並自己按開始） */
static int q_packets(const char *s, QPlan *p)
{
	const char *x = s;
	for (int k = 0; k < 3 && eat_any(&x, QL("請問", "請幫我", "可以幫我", "幫我", "帮我", "請", "请", "小柚", "查一下", "看一下", "一下")); k++) {}
	static const char *const say[] = { "抓網路封包", "抓封包", "擷取封包", "截取封包", "抓取封包", "分析這個pcap", "分析pcap", "分析這個封包檔", "看看voip通話品質", "看voip通話品質", "voip通話品質", "通話品質", "打開封包分析器", "開封包分析器", "封包分析器", "capturepackets", "analyzepcap", "packetanalyzer", NULL };
	for (int i = 0; say[i]; i++) {
		const char *y = x;
		const char *w[2] = { say[i], NULL };
		if (!eat_any(&y, w)) continue;
		eat_any(&y, QL("了", "一下", "吧", "嗎", "吗", "呢", "啊", "呀"));
		if (*y) continue;
		set_tool(p, "open_settings", "{\"page\":\"packets\"}");
		return 1;
	}
	return 0;
}
