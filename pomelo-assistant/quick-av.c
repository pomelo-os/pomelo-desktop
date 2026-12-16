/* SPDX-License-Identifier: GPL-3.0-or-later */
/* quick-av.c — 快速通道：主機醫生「檢測的問題」、病毒掃描、隔離、定期掃描排程（由 quick.c 在 quick_parse0 之前 #include；工具在 avscan.c、hostdoc.c）
 *
 * 說法都要「動詞＋對象」才走這裡；掃描範圍沒講清楚（只說「掃毒」「掃描病毒」）還是原來的行為（開病毒掃描頁），
 * 不猜範圍。掃描本身唯讀、不用確認；隔離與排程（新增、取消）一律由工具跳確認視窗。「隔離」只在剛掃完、有找到檔案時才算。 */

static int qa_has(const char *s, const char *const *ws) { return has_any(s, ws); }

/* 主機醫生檢測的問題：「處理主機醫生檢測的問題」「幫我修正主機醫生找到的問題」「主機醫生有什麼問題」…
 * 一律先跑檢查（host_doctor status）列出方案；剛診斷完、還有方案時，「處理」類的說法接到 host_fix（仍然經過確認視窗） */
static int q_hostdoc_issues(const char *s, QPlan *p)
{
	if (strlen(s) > 120) return 0;
	if (!qa_has(s, QL("主機醫生", "主机医生", "主機醫師", "hostdoctor", "thehostdoctor"))) return 0;
	if (qa_has(s, QL("打開", "開啟", "打开", "开启", "怎麼", "怎么", "如何", "是什麼", "是什么", "什麼是", "為什麼", "为什么", "設定", "设置", "功能", "介紹", "介绍", "howto", "whatis", "whatdoes", "open"))) return 0;
	static const char *const fixw[] = { "處理", "处理", "修正", "修復", "修复", "修好", "修理", "解決", "解决", "排除", "改善", "fix", "repair", "solve", "resolve", "handle", "dealwith", "takecareof", NULL };
	static const char *const probw[] = { "問題", "问题", "毛病", "異常", "异常", "錯誤", "错误", "警告", "issue", "problem", "error", "warning", "foundby", "detected", "found", NULL };
	int fix = qa_has(s, fixw), prob = qa_has(s, probw);
	int look = qa_has(s, QL("檢查", "检查", "診斷", "诊断", "看看", "列出", "有什麼", "有什么", "有哪些", "找到", "發現", "发现", "檢測", "检测", "check", "diagnose", "list", "show", "what"));
	if (!prob && !(look && !fix)) return 0;
	if (fix && hd_ctx.np > 0 && pm_now_ms() - hd_ctx.at < 30 * 60 * 1000L) {
		set_tool(p, "host_fix", hd_ctx.np == 1 ? "{\"id\":\"1\"}" : "{\"id\":\"all\"}");
		return 1;
	}
	set_tool(p, "host_doctor", "{\"topic\":\"status\"}");
	return 1;
}

/* ---- 病毒掃描 ---- */

/* 掃描範圍：家目錄／下載資料夾／外接裝置／指定的資料夾（~/… 或 /… 的路徑，或家目錄裡常見的資料夾） */
static int qa_scope(const char *raw, const char *s, char *scope, size_t sn, char *path, size_t pn)
{
	scope[0] = path[0] = 0;
	/* 路徑：~/xxx 或 /home/xxx（用原句，大小寫要保留） */
	for (const char *c = raw; *c; c++) {
		if ((*c == '~' && c[1] == '/') || (*c == '/' && (c == raw || c[-1] == ' ' || (unsigned char)c[-1] >= 0x80 || c[-1] == '"' || c[-1] == '\'') && isalnum((unsigned char)c[1]))) {
			size_t k = 0;
			char tmp[1024];
			while (c[k] && !isspace((unsigned char)c[k]) && (unsigned char)c[k] < 0x80 && c[k] != '"' && c[k] != '\'' && k < sizeof tmp - 1) { tmp[k] = c[k]; k++; }
			tmp[k] = 0;
			while (k > 1 && strchr(".,;:!?)", tmp[k - 1])) tmp[--k] = 0;
			const char *h = getenv("HOME");
			if (tmp[0] == '~' && h) snprintf(path, pn, "%s%s", h, tmp + 1); else snprintf(path, pn, "%s", tmp);
			snprintf(scope, sn, "folder");
			return 1;
		}
	}
	if (qa_has(s, QL("下載", "下载", "downloads"))) { snprintf(scope, sn, "downloads"); return 1; }
	if (qa_has(s, QL("外接", "隨身碟", "随身碟", "usb", "外部硬碟", "移動硬碟", "外置"))) { snprintf(scope, sn, "external"); return 1; }
	if (qa_has(s, QL("家目錄", "家目录", "家資料夾", "家文件夹", "主目錄", "個人資料夾", "home"))) { snprintf(scope, sn, "home"); return 1; }
	static const struct { const char *w1, *w2, *dir; } known[] = {
		{ "文件", "文档", "Documents" }, { "桌面", "desktop", "Desktop" }, { "圖片", "图片", "Pictures" }, { "音樂", "音乐", "Music" }, { "影片", "视频", "Videos" } };
	if (qa_has(s, QL("資料夾", "文件夾", "文件夹", "folder", "目錄"))) {
		const char *h = getenv("HOME");
		for (size_t i = 0; i < LEN(known); i++)
			if (h && (strstr(s, known[i].w1) || strstr(s, known[i].w2))) {
				char d[PATH_MAX];
				snprintf(d, sizeof d, "%s/%s", h, known[i].dir);
				if (!access(d, F_OK)) { snprintf(path, pn, "%s", d); snprintf(scope, sn, "folder"); return 1; }
			}
	}
	return 0;
}

/* 時間：「晚上九點」「下午 3:30」「早上八點半」「21:00」；沒有就用預設 */
static void qa_time(const char *s, int daily, char *out, size_t n)
{
	int hh = -1, mm = 0;
	const char *dflt = daily ? "21:00" : "20:00";
	int pm = qa_has(s, QL("晚上", "晚間", "下午", "傍晚", "夜裡", "夜里", "tonight", "evening", "afternoon", "pm"));
	int morning = qa_has(s, QL("早上", "上午", "早晨", "清晨", "morning"));
	for (const char *c = s; *c && hh < 0; c++) {
		int v = 0, k = qnum(c, &v);
		if (!k) continue;
		const char *e = c + k;
		if (*e == ':' && isdigit((unsigned char)e[1])) { hh = v; mm = atoi(e + 1); }
		else if (!strncmp(e, "點", 3) || !strncmp(e, "点", 3) || !strncmp(e, "時", 3) || !strncmp(e, "时", 3)) {
			hh = v;
			const char *m = e + 3;
			if (!strncmp(m, "半", 3)) mm = 30;
			else { int mv = 0, mk = qnum(m, &mv); if (mk && (!strncmp(m + mk, "分", 3))) mm = mv; }
		}
		if (hh >= 0) break;
		c += k - 1;
	}
	if (hh >= 0) {
		if (pm && hh < 12) hh += 12;
		if (hh > 23 || mm > 59) hh = -1;
	}
	if (hh < 0) {
		if (qa_has(s, QL("凌晨", "半夜", "深夜"))) { hh = 3; }
		else if (qa_has(s, QL("中午"))) hh = 12;
		else if (morning) hh = 8;
		else if (qa_has(s, QL("下午"))) hh = 15;
		else if (qa_has(s, QL("晚上", "晚間", "每晚", "每夜", "夜裡", "夜里", "tonight", "evening"))) hh = 21;
	}
	if (hh < 0) snprintf(out, n, "%s", dflt); else snprintf(out, n, "%02d:%02d", hh, mm);
}

static int qa_weekday(const char *s)
{
	static const char *const key[] = { "星期", "禮拜", "礼拜", "週", "周", NULL };
	static const char *const dn[] = { "日", "一", "二", "三", "四", "五", "六" };
	for (int i = 0; key[i]; i++) {
		const char *f = strstr(s, key[i]);
		if (!f) continue;
		const char *x = f + strlen(key[i]);
		if (!strncmp(x, "天", 3)) return 0;
		for (int d = 0; d < 7; d++) if (!strncmp(x, dn[d], 3)) return d;
	}
	return 0;
}

static int q_virus(const char *raw, const char *s, QPlan *p)
{
	if (strlen(s) > 160) return 0;
	if (qa_has(s, QL("怎麼", "怎么", "如何", "什麼是", "是什麼", "是什么", "為什麼", "为什么", "病毒碼", "病毒码", "howto", "whatis", "definitions"))) return 0;
	int virusw = qa_has(s, QL("病毒", "掃毒", "扫毒", "查毒", "有沒有毒", "有没有毒", "virus"));
	int scanw = qa_has(s, QL("掃", "扫", "scan"));
	int sched = qa_has(s, QL("排程", "排程", "定期", "定時", "定时", "自動", "自动", "每天", "每日", "天天", "每晚", "每夜", "每週", "每周", "每星期", "每個星期", "每个星期", "每禮拜", "每礼拜", "每隔", "每月", "everyday", "everyweek", "weekly", "daily", "schedule"));
	char scope[16], path[1024];
	int hasscope = qa_scope(raw, s, scope, sizeof scope, path, sizeof path);
	int cancelw = qa_has(s, QL("取消", "停止", "關閉", "关闭", "刪除", "删除", "移除", "不要再", "別再", "别再", "關掉", "关掉", "停掉", "cancel", "stop", "remove", "delete", "disable"));
	/* 排程：取消、查看、新增 */
	if (sched && (virusw || scanw) && cancelw) {
		set_tool(p, "virus_scan", "{\"action\":\"schedule_remove\"%s%s%s}", hasscope && strcmp(scope, "folder") ? ",\"scope\":\"" : "", hasscope && strcmp(scope, "folder") ? scope : "", hasscope && strcmp(scope, "folder") ? "\"" : "");
		return 1;
	}
	if ((virusw || scanw) && qa_has(s, QL("排程", "schedule")) && qa_has(s, QL("查看", "看", "列出", "有哪些", "有什麼", "有什么", "目前", "現在", "现在", "顯示", "显示", "有沒有", "有没有", "show", "list", "view", "check"))) {
		set_tool(p, "virus_scan", "{\"action\":\"schedule_list\"}");
		return 1;
	}
	if (sched && scanw && (virusw || hasscope)) {
		if (hasscope && !strcmp(scope, "folder")) return 0;   /* 排程只能掃家目錄、下載資料夾、外接裝置 */
		int daily = qa_has(s, QL("每天", "每日", "天天", "每晚", "每夜", "everyday", "daily", "everynight"));
		char tm[16], wd[4] = "";
		qa_time(s, daily, tm, sizeof tm);
		if (!daily) snprintf(wd, sizeof wd, "%d", qa_weekday(s));
		set_tool(p, "virus_scan", "{\"action\":\"schedule_add\",\"scope\":\"%s\",\"frequency\":\"%s\",\"time\":\"%s\"%s%s%s}", hasscope ? scope : "home", daily ? "daily" : "weekly", tm, daily ? "" : ",\"weekday\":\"", wd, daily ? "" : "\"");
		return 1;
	}
	if (sched) return 0;
	/* 停止、進度（只在掃描中） */
	if (av.state == AV_RUN && scanw && cancelw && !hasscope) { set_tool(p, "virus_scan", "{\"action\":\"cancel\"}"); return 1; }
	if (av.state == AV_RUN && scanw && qa_has(s, QL("進度", "进度", "到哪", "好了嗎", "好了吗", "完成了", "還要多久", "还要多久", "progress")) ) { set_tool(p, "virus_scan", "{\"action\":\"status\"}"); return 1; }
	/* 隔離：剛掃完、有找到檔案時 */
	if (av.state == AV_DONE && av.nhit > 0 && qa_has(s, QL("隔離", "隔离", "quarantine"))) {
		const char *x = strstr(s, "隔離"); if (!x) x = strstr(s, "隔离"); if (!x) x = strstr(s, "quarantine");
		int all = qa_has(s, QL("全部", "所有", "都", "這些", "这些", "all", "everything", "them"));
		int n = 0;
		for (const char *c = x; *c && !n; c++) { int k = qnum(c, &n); if (k) break; n = 0; }
		if (qa_has(s, QL("病毒碼", "隔離區", "隔离区")) ) return 0;
		if (all) { set_tool(p, "virus_scan", "{\"action\":\"quarantine\",\"id\":\"all\"}"); return 1; }
		if (n >= 1 && n <= 48) { set_tool(p, "virus_scan", "{\"action\":\"quarantine\",\"id\":\"%d\"}", n); return 1; }
		if (av.nhit == 1 && qa_has(s, QL("它", "他", "這個", "这个", "那個", "那个", "檔案", "文件", "it", "this", "file"))) { set_tool(p, "virus_scan", "{\"action\":\"quarantine\",\"id\":\"1\"}"); return 1; }
		return 0;
	}
	/* 掃描：一定要有「病毒」與明確的範圍 */
	if (virusw && hasscope && (scanw || qa_has(s, QL("檢查", "检查", "檢測", "检测", "查", "有沒有", "有没有", "有無", "有无", "check", "find")))) {
		if (!strcmp(scope, "folder")) set_tool(p, "virus_scan", "{\"action\":\"scan\",\"scope\":\"folder\",\"path\":%s}", jq(path));
		else set_tool(p, "virus_scan", "{\"action\":\"scan\",\"scope\":\"%s\"}", scope);
		return 1;
	}
	return 0;
}
