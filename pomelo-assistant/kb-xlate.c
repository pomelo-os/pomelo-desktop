/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kb-xlate.c — 知識庫的多國語言：非中文的問題先換成中文關鍵字再檢索（由 kb.c 引入）
 *
 * 知識庫（kb/faq.md 與 docs 裡的各份說明）只有繁體中文，檢索靠中文字的二元組。英文問題以前只靠 kb_syn 的幾十個單字，
 * 沒有出現在文件裡的英文詞又被當成「文件裡沒有的東西」而直接拒答。這裡用一張詞表（英文詞組 → 文件裡用的中文詞）把問題換成
 * 「怎麼 開啟 防火牆」這樣的中文關鍵字：
 *   - 詞表裡有的詞組（最長優先）換成中文；疑問詞（how、where、why…）換成「怎麼」「在哪裡」「為什麼」，讓後面的判斷（是不是在問 Pomelo）照舊運作
 *   - 英文的虛字（the、a、is、I…）和常見動詞（want、need…）直接丟掉
 *   - 都不是的英文詞原樣留下：文件裡也沒有的話，照舊會被當成「問了文件沒有的東西」而拒答（問不存在的軟體才不會亂答）
 * 其他語言（日、韓、德、法、西…）沒有詞表：模型可用時由模型把問題翻成中文關鍵字（kb_model_xlate，要在 ask 流程裡做），
 * 沒有模型時不攔（交給模型，跟以前一樣），不會裝作有查過。詞表沒有母語者校對，漏掉的說法只是查不到或拒答。 */

typedef struct { const char *en, *zh; } KbX;
static const KbX kb_xl[] = {
	/* 疑問詞 */
	{ "for me", "幫我" }, { "help me", "幫我" }, { "please", "請" }, { "right now", "我現在" }, { "at the moment", "我現在" }, { "currently", "我現在" },
	{ "do i have", "我有沒有" }, { "is my", "我的" }, { "what is new in", "新增了" }, { "what's new in", "新增了" }, { "what is new", "新增了" }, { "new in", "新增了" }, { "japanese", "日文" }, { "chinese", "中文" },
	{ "built in", "內建" }, { "built-in", "內建" }, { "idle", "閒置" }, { "memory", "記憶體" }, { "external hard drive", "外接硬碟" }, { "external drive", "外接硬碟" }, { "revoke", "撤銷" },
	{ "encrypted", "加密" }, { "encrypt", "加密" }, { "voice", "語音 用說的" }, { "talk to", "對話" }, { "style", "樣式" }, { "category", "分類" }, { "scan", "掃描" }, { "reassemble", "還原" },
	{ "how do i", "怎麼" }, { "how can i", "怎麼" }, { "how do you", "怎麼" }, { "how can you", "怎麼" }, { "how should i", "怎麼" }, { "how to", "怎麼" },
	{ "how does", "怎麼" }, { "how do", "怎麼" }, { "how is", "怎麼" }, { "how", "怎麼" },
	{ "where is", "在哪裡" }, { "where can i find", "在哪裡" }, { "where do i", "在哪裡" }, { "where are", "在哪裡" }, { "where", "在哪裡" },
	{ "what is", "是什麼" }, { "what's", "是什麼" }, { "what are", "有哪些" }, { "what does", "什麼" }, { "what", "什麼" },
	{ "which", "哪個" }, { "why is", "為什麼" }, { "why does", "為什麼" }, { "why", "為什麼" },
	{ "is there a way to", "怎麼" }, { "is there", "有沒有" }, { "are there", "有沒有" }, { "do you have", "有沒有" }, { "does pomelo have", "pomelo 有沒有" },
	{ "does it have", "有沒有" }, { "can i", "可以" }, { "can you", "可以" }, { "can pomelo", "pomelo 可以" }, { "can the", "可以" }, { "could i", "可以" },
	{ "is it possible to", "可以" }, { "is it possible", "可以" }, { "does it support", "支援" }, { "do you support", "支援" }, { "does pomelo support", "pomelo 支援" },
	{ "support", "支援" }, { "supports", "支援" }, { "supported", "支援" },
	/* 動詞 */
	{ "turn on", "開啟" }, { "switch on", "開啟" }, { "enable", "開啟" }, { "activate", "開啟" }, { "start", "開啟" }, { "launch", "開啟" }, { "open", "開啟" },
	{ "turn off", "關閉" }, { "switch off", "關閉" }, { "disable", "關閉" }, { "deactivate", "關閉" }, { "close", "關閉" }, { "quit", "關閉" },
	{ "change", "切換" }, { "switch", "切換" }, { "switching", "切換" }, { "toggle", "切換" }, { "customize", "設定" }, { "configure", "設定" }, { "setup", "設定" },
	{ "set up", "設定" }, { "setting", "設定" }, { "settings", "設定" }, { "adjust", "調整" }, { "install", "安裝" }, { "installing", "安裝" }, { "uninstall", "移除" },
	{ "remove", "移除" }, { "delete", "刪除" }, { "restore", "還原" }, { "recover", "還原" }, { "move", "移到" }, { "pin", "固定" }, { "unpin", "拿掉" },
	{ "take a screenshot", "截圖" }, { "take screenshots", "截圖" }, { "screenshots", "截圖" }, { "screenshot", "截圖" }, { "screen recording", "錄影" },
	{ "record the screen", "錄影" }, { "record my screen", "錄影" }, { "screen record", "錄影" }, { "recording", "錄影" },
	{ "lock the screen", "鎖定螢幕" }, { "lock my screen", "鎖定螢幕" }, { "lock screen", "鎖定螢幕" }, { "lock", "鎖定" },
	{ "log out", "登出" }, { "logout", "登出" }, { "sign out", "登出" }, { "restart pomelo", "重新啟動 Pomelo" }, { "reboot", "重新開機" }, { "restart", "重新啟動" },
	{ "update the system", "更新系統" }, { "update", "更新" }, { "updates", "更新" }, { "upgrade", "更新" },
	{ "back up", "備份" }, { "backup", "備份" }, { "backups", "備份" }, { "backing up", "備份" },
	/* 快捷鍵與操作 */
	{ "keyboard shortcuts", "快捷鍵" }, { "keyboard shortcut", "快捷鍵" }, { "key combination", "快捷鍵" }, { "key combo", "快捷鍵" }, { "hotkeys", "快捷鍵" },
	{ "hotkey", "快捷鍵" }, { "shortcuts", "快捷鍵" }, { "shortcut", "快捷鍵" }, { "copy and paste", "複製 貼上" }, { "paste", "貼上" }, { "copy", "複製" },
	{ "new tab", "新分頁" }, { "tabs", "分頁" }, { "tab", "分頁" }, { "right click", "右鍵" }, { "right-click", "右鍵" }, { "context menu", "右鍵選單" },
	{ "menu bar", "選單列" }, { "menu", "選單" }, { "button", "按鈕" }, { "buttons", "按鈕" },
	/* 桌面 */
	{ "virtual desktops", "虛擬桌面 多桌面" }, { "virtual desktop", "虛擬桌面 多桌面" }, { "workspaces", "多桌面 虛擬桌面" }, { "workspace", "多桌面 虛擬桌面" },
	{ "desktops", "桌面" }, { "desktop", "桌面" }, { "window", "視窗" }, { "windows", "視窗" }, { "overview", "總覽" },
	{ "wallpaper", "桌布 背景圖片" }, { "background image", "桌布 背景圖片" }, { "background", "背景圖片" }, { "dark mode", "深色模式" }, { "dark theme", "深色模式" },
	{ "light mode", "淺色模式" }, { "theme", "主題" }, { "appearance", "外觀" }, { "do not disturb", "勿擾" }, { "dnd", "勿擾" }, { "notifications", "通知" },
	{ "notification", "通知" }, { "dock", "Dock" }, { "launcher", "啟動器" }, { "app launcher", "啟動器" }, { "search", "搜尋" }, { "spotlight", "搜尋" },
	{ "control center", "控制中心" }, { "system settings", "系統設定" }, { "system preferences", "系統設定" }, { "preferences", "設定" },
	{ "autostart", "開機自動執行" }, { "start automatically", "開機自動執行" }, { "run at startup", "開機自動執行" }, { "startup", "開機" },
	{ "login screen", "登入畫面" }, { "login manager", "登入管理員" }, { "login", "登入" }, { "log in", "登入" }, { "black screen", "黑畫面" },
	{ "screensaver", "螢幕保護程式" }, { "screen saver", "螢幕保護程式" }, { "lock screen", "鎖定螢幕" },
	{ "language", "語言" }, { "input method", "輸入法" }, { "input methods", "輸入法" }, { "keyboard layout", "鍵盤" }, { "keyboard", "鍵盤" },
	{ "mouse", "滑鼠" }, { "touchpad", "觸控板" }, { "trackpad", "觸控板" }, { "display", "顯示器" }, { "monitor", "顯示器" }, { "brightness", "亮度" },
	{ "volume", "音量" }, { "sound", "音效" }, { "wifi", "Wi-Fi" }, { "wi-fi", "Wi-Fi" }, { "bluetooth", "藍牙" }, { "network", "網路" }, { "printer", "印表機" },
	{ "battery", "電池" }, { "power", "電源" }, { "camera", "攝影機" }, { "storage", "儲存空間" }, { "disk space", "儲存空間" }, { "users", "使用者" },
	/* 程式與功能 */
	{ "pomelo", "pomelo" }, { "the assistant", "小幫手" }, { "assistant", "小幫手" }, { "xiaoyou", "小柚" }, { "ai assistant", "小幫手" }, { "chatbot", "小幫手" },
	{ "online brain", "線上大腦" }, { "local model", "本機大腦 模型" }, { "ai model", "模型" }, { "voice input", "語音輸入" }, { "microphone", "麥克風" },
	{ "knowledge base", "知識庫" }, { "firewall manager", "防火牆管理員" }, { "firewall", "防火牆" }, { "ports", "埠" }, { "port", "埠" },
	{ "host doctor", "主機醫生" }, { "health check", "健康檢查" }, { "checkup", "健康檢查" }, { "slow", "變慢" }, { "slowness", "變慢" },
	{ "intrusion check", "入侵檢查" }, { "intrusion", "入侵檢查" }, { "malware", "入侵檢查" }, { "virus scan", "病毒掃描" }, { "antivirus", "病毒掃描" },
	{ "failed logins", "登入失敗" }, { "vpn server", "VPN伺服器" }, { "vpn", "VPN" }, { "tailscale", "Tailscale" }, { "openvpn", "OpenVPN" }, { "wireguard", "WireGuard" },
	{ "container cluster", "容器叢集" }, { "cluster", "容器叢集" }, { "kubernetes", "容器叢集" }, { "k8s", "容器叢集" }, { "k3s", "容器叢集" }, { "docker", "容器" },
	{ "containers", "容器" }, { "container", "容器" }, { "virtual machines", "虛擬機器" }, { "virtual machine", "虛擬機器" },
	{ "packet analyzer", "封包分析器" }, { "packet capture", "封包分析器" }, { "packets", "封包" }, { "network scanner", "網路探索" }, { "network discovery", "網路探索" },
	{ "network scan", "網路探索" }, { "archive manager", "壓縮管理員" }, { "compress", "壓縮" }, { "extract", "解壓縮" }, { "zip", "壓縮" },
	{ "calendar", "行事曆" }, { "keyring", "鑰匙圈" }, { "password manager", "鑰匙圈" }, { "passwords", "密碼" }, { "password", "密碼" },
	{ "gpu monitor", "顯卡監視" }, { "gpu", "顯卡" }, { "graphics card", "顯卡" }, { "web browser", "瀏覽器" }, { "browser", "瀏覽器" }, { "terminal", "終端機" },
	{ "file manager", "檔案管理員" }, { "files", "檔案" }, { "file", "檔案" }, { "folder", "資料夾" }, { "folders", "資料夾" }, { "text editor", "文字編輯器" },
	{ "calculator", "計算機" }, { "image viewer", "看圖" }, { "paint", "繪圖" }, { "video player", "影音播放器" }, { "media player", "影音播放器" },
	{ "pdf reader", "PDF 閱讀器" }, { "pdf viewer", "PDF 閱讀器" }, { "word processor", "文書處理" }, { "spreadsheet", "試算表" }, { "slides", "簡報" },
	{ "presentation", "簡報" }, { "documents", "文件" }, { "document", "文件" }, { "remote desktop", "遠端桌面" }, { "software center", "軟體中心" },
	{ "app store", "軟體中心" }, { "activity monitor", "活動監視器" }, { "task manager", "活動監視器" }, { "software", "軟體" }, { "apps", "程式" }, { "app", "程式" },
	{ "programs", "程式" }, { "program", "程式" }, { "applications", "程式" }, { "application", "程式" }, { "trash", "垃圾桶" }, { "recycle bin", "垃圾桶" },
	{ "version", "版本" }, { "new features", "新增了" }, { "what's new", "新增了" }, { "changelog", "更新紀錄" }, { "manual", "使用手冊" }, { "user manual", "使用手冊" },
	{ "documentation", "說明文件" }, { "faq", "常見問題" }, { "uninstalled", "移除" }, { "left", "左邊" }, { "right", "右邊" },
	{ NULL, NULL } };

/* 英文的虛字、常見動詞：丟掉（問題裡有沒有它們都不影響檢索） */
static const char *const kb_xl_stop[] = { "the", "a", "an", "i", "me", "my", "mine", "you", "your", "we", "our", "it", "its", "is", "are", "was", "were", "am", "be",
	"been", "do", "does", "did", "to", "of", "in", "on", "at", "for", "with", "and", "or", "but", "this", "that", "these", "those", "there", "here", "can", "could",
	"would", "should", "will", "shall", "may", "might", "please", "want", "need", "like", "get", "make", "use", "using", "used", "just", "also", "any", "some", "so", "if",
	"when", "then", "than", "as", "by", "from", "into", "about", "up", "out", "off", "over", "again", "still", "really", "very", "much", "many", "have", "has", "had",
	"hi", "hello", "hey", "thanks", "thank", "tell", "show", "know", "let", "way", "ways", "someone", "something", "anything", "everything", "not", "no", "yes", "pomi",
	"let's", "lets", "doing", "done", "going", "go", "does", "per", "via", "onto", "around", "within", "without", "through", "all", "each", "every", "other", "another",
	"new", "own", "which", "who", "whom", "whose", "shortcut's", "i'm", "i've", "i'd", "i'll", "don't", "doesn't", "didn't", "can't", "cannot", "won't", "isn't",
	"aren't", "wasn't", "it's", "that's", "there's", "here's", "you're", "we're", "they're", "they", "them", "their", "he", "she", "his", "her", "him", NULL };

static int kb_xl_is_stop(const char *w)
{
	for (int i = 0; kb_xl_stop[i]; i++) if (!strcmp(w, kb_xl_stop[i])) return 1;
	return 0;
}

/* 問題裡常見、但不代表「問了文件沒有的東西」的一般英文字（不留在關鍵字裡）。詞表長度有限，沒有母語者校對 */
static int kb_xl_is_generic(const char *w)
{
	static const char *const g[] = { "myself", "original", "formats", "format", "download", "downloads", "wizard", "steps", "engine", "subnets", "contents", "content",
		"default", "automatically", "certain", "system", "systems", "memory", "options", "option", "available", "different", "difference", "between", "choose",
		"choice", "another", "anything", "everything", "without", "directly", "instead", "problem", "problems", "issue", "issues", "working", "works", "button",
		"correct", "correctly", "possible", "exactly", "specific", "support", "device", "devices", "client", "clients", "server", "servers", "service", "services",
		"running", "whether", "should", "before", "after", "during", "because", "access", "allow", "allowed", "include", "includes", "included", "contain",
		"contains", "create", "created", "creating", "display", "shows", "showing", "appear", "appears", "opens", "opened", "start", "starts", "started", "stops",
		"provide", "provides", "enough", "usually", "normally", "already", "always", "never", "sometimes", "something", "someone", "somewhere", "anywhere",
		"mention", "described", "detail", "details", "explain", "example", "examples", "number", "numbers", "amount", "percent", "average", "typical",
		"detect", "detected", "detects", "check", "checks", "checked", "checking", "found", "finds", "search", "searching", "reminders", "reminder", "works",
		"unlock", "unlocked", "automatic", "manually", "manual", "remember", "forget", "forgot", "choose", "chosen", "select", "selected", "pomelo's", NULL };
	for (int i = 0; g[i]; i++) if (!strcmp(w, g[i])) return 1;
	return 0;
}

/* 英文的訊號：句子裡有幾個英文的虛字或疑問詞（the、is、can、how、what…）。德法西…的句子幾乎是 0 */
static int kb_en_signal(const char *q)
{
	static const char *const extra[] = { "how", "what", "where", "why", "which", "when", "who", "whats", "what's", NULL };
	int hits = 0;
	for (const char *c = q; *c;) {
		if (isalpha((unsigned char)*c)) {
			char w[24];
			int l = 0;
			while ((isalpha((unsigned char)*c) || *c == '\'') && l < 23) w[l++] = (char)tolower((unsigned char)*c++);
			w[l] = 0;
			int hit = kb_xl_is_stop(w);
			for (int i = 0; !hit && extra[i]; i++) if (!strcmp(w, extra[i])) hit = 1;
			hits += hit;
		} else c++;
	}
	return hits;
}

/* 問題是不是「英文為主」：拉丁字母（至少 3 個）比中日韓字多，而且有英文的虛字或疑問詞 */
static int kb_is_english_q(const char *q)
{
	int latin = 0, cjk = 0;
	for (const unsigned char *p = (const unsigned char *)q; *p;) {
		unsigned cp = kb_cp(&p);
		if (cp < 128 && isalpha((int)cp)) latin++;
		else if (kb_is_cjk(cp)) cjk++;
	}
	return latin >= 3 && latin > cjk * 2 && kb_en_signal(q) >= 1;
}

/* 問題裡有沒有任何詞表認得的詞（沒有的話，不是英文，或是別種拉丁字母的語言） */
static int kb_xlate_en(const char *q, char *out, size_t n, int *known)
{
	char low[700], words[96][48], orig[96][48];
	int nw = 0;
	size_t li = 0;
	if (known) *known = 0;
	for (const unsigned char *p = (const unsigned char *)q; *p && li + 2 < sizeof low; p++) low[li++] = (char)(*p < 128 ? tolower(*p) : *p);
	low[li] = 0;
	/* 切成字（字母、數字、- 、'；其他當分隔；問號留著） */
	int hasq = 0;
	for (const char *c = low; *c && nw < 96;) {
		if (isalnum((unsigned char)*c)) {
			int l = 0;
			size_t at = (size_t)(c - low);
			while ((isalnum((unsigned char)*c) || *c == '-' || *c == '\'' || *c == '+') && l < 47) words[nw][l++] = *c++;
			while (l > 1 && (words[nw][l - 1] == '-' || words[nw][l - 1] == '\'')) l--;
			words[nw][l] = 0;
			memcpy(orig[nw], q + at, (size_t)l);   /* 小寫版跟原句等長（只轉 ASCII），位置相同 */
			orig[nw][l] = 0;
			nw++;
		} else { if (*c == '?') hasq = 1; if (!strncmp(c, "？", 3)) hasq = 1; c++; }
	}
	size_t o = 0;
	for (int i = 0; i < nw && o + 64 < n;) {
		int best = 0, bi = -1;
		for (int k = 0; kb_xl[k].en; k++) {   /* 最長的詞組優先 */
			char tmp[200];
			int cnt = 0, used = 0;
			size_t tl = 0;
			const char *e = kb_xl[k].en;
			for (int w = i; w < nw && cnt < 5; w++) {
				tl += (size_t)snprintf(tmp + tl, sizeof tmp - tl, "%s%s", w > i ? " " : "", words[w]);
				cnt++;
				if (!strcmp(tmp, e)) used = cnt;
				if (tl > strlen(e)) break;
			}
			if (used > best) { best = used; bi = k; }
		}
		if (bi >= 0) {
			o += (size_t)snprintf(out + o, n - o, "%s ", kb_xl[bi].zh);
			if (strcmp(kb_xl[bi].zh, "pomelo")) { if (known) (*known)++; }
			i += best;
		} else {
			/* 詞表沒有的英文字：像產品或專有名稱的（大寫開頭而且不是句首、含數字、全大寫、有大小寫混用）才留下
			 * ——文件裡沒有的話，就是「問了文件沒提的東西」，會被拒答；一般的小寫字（myself、original…）丟掉 */
			int upper = 0, digit = 0, lowc = 0;
			for (const char *c = orig[i]; *c; c++) { if (isupper((unsigned char)*c)) upper++; if (isdigit((unsigned char)*c)) digit++; if (islower((unsigned char)*c)) lowc++; }
			/* 小寫的長字（blockchain、overclock）也留著：文件裡沒有的話多半是文件沒提的功能；常見的一般字（kb_xl_generic）不留 */
			int namelike = digit || (upper && (i > 0 || (upper > 1))) || (strlen(words[i]) >= 6 && !kb_xl_is_generic(words[i]));
			if (!kb_xl_is_stop(words[i]) && namelike) o += (size_t)snprintf(out + o, n - o, "%s ", words[i]);
			i++;
		}
	}
	if (hasq && o + 4 < n) o += (size_t)snprintf(out + o, n - o, "?");
	out[o] = 0;
	return 1;
}

/* 大陸用語 → 文件裡用的台灣用語（簡體轉繁體只換字，詞不一樣的換不到：窗口、設置、內存…）；長的在前 */
static const char *const kb_cn_words[][2] = {
	{ "登錄界面", "登入畫面" }, { "登錄", "登入" }, { "界面", "畫面" }, { "窗口", "視窗" }, { "設置", "設定" }, { "服務器", "伺服器" }, { "軟件", "軟體" },
	{ "內存", "記憶體" }, { "顯存", "顯示記憶體" }, { "硬盤", "硬碟" }, { "磁盤", "磁碟" }, { "文件夾", "資料夾" }, { "默認", "預設" }, { "數據包", "封包" }, { "抓包", "封包" },
	{ "數據", "資料" }, { "網絡", "網路" }, { "屏幕", "螢幕" }, { "程序", "程式" }, { "壁紙", "桌布" }, { "菜單", "選單" }, { "信息", "資訊" }, { "管理器", "管理員" },
	{ "日曆", "行事曆" }, { "標籤頁", "分頁" }, { "重啟", "重新啟動" }, { "恢復", "還原" }, { "集群", "叢集" }, { "連接", "連線" }, { "設備", "裝置" },
	{ "兼容", "相容" }, { "支持", "支援" }, { "用戶", "使用者" }, { "賬號", "帳號" }, { "賬戶", "帳號" }, { "在線", "線上" }, { "錄屏", "螢幕錄影" },
	{ "錄製", "錄影" }, { "截屏", "截圖" }, { "打印機", "印表機" }, { "鼠標", "滑鼠" }, { "視頻", "影片" }, { "配置文件", "設定檔" }, { "配置", "設定" },
	{ "電子表格", "試算表" }, { "內置", "內建" }, { "日誌查看器", "日誌檢視器" }, { "查看器", "檢視器" }, { "分析儀", "分析器" }, { "顯卡", "顯卡" }, { NULL, NULL } };

static void kb_cn_to_tw(char *s, size_t n)
{
	for (int i = 0; kb_cn_words[i][0]; i++) {
		size_t al = strlen(kb_cn_words[i][0]), bl = strlen(kb_cn_words[i][1]);
		if (!strcmp(kb_cn_words[i][0], kb_cn_words[i][1])) continue;
		for (char *f = strstr(s, kb_cn_words[i][0]); f; f = strstr(f + bl, kb_cn_words[i][0])) {
			if (strlen(s) - al + bl + 1 >= n) break;
			memmove(f + bl, f + al, strlen(f + al) + 1);
			memcpy(f, kb_cn_words[i][1], bl);
		}
	}
}

/* 檢索與判斷用的問題：簡體轉繁體；英文為主的問題換成中文關鍵字。translated：有沒有換過 */
static void kb_prepare(const char *q, char *out, size_t n, int *translated)
{
	char trad[1200];
	zh_convert(q, ZH_TW, trad, sizeof trad);
	if (strcmp(trad, q)) kb_cn_to_tw(trad, sizeof trad);   /* 只有輸入的是簡體字時才換大陸用語：繁體的問題一個字都不動（以前的成績不變） */
	if (translated) *translated = 0;
	const char *off = getenv("POMELO_KB_XLATE");   /* 設成 0：關掉英文換中文（量測「換之前」的成績用） */
	if (!(off && !strcmp(off, "0")) && kb_is_english_q(trad)) {
		char x[1300];
		int known = 0;
		kb_xlate_en(trad, x, sizeof x, &known);
		if (known) {
			snprintf(out, n, "%s", x);
			if (translated) *translated = 1;
			return;
		}
	}
	snprintf(out, n, "%s", trad);
}

/* 問題是不是用詞表沒有的語言寫的（日韓德法西…）：有假名、諺文、西里爾、泰文，或是沒有中文也不是詞表認得的英文。
 * 這種問題交給模型翻成中文（pomelo-assistant.c 的 kb_model_xlate），沒有模型就維持原樣 */
static int kb_needs_model_xlate(const char *q)
{
	int han = 0, other = 0, latin = 0;
	for (const unsigned char *p = (const unsigned char *)q; *p;) {
		unsigned cp = kb_cp(&p);
		if ((cp >= 0x3040 && cp <= 0x30ff) || (cp >= 0xac00 && cp <= 0xd7af) || (cp >= 0x0400 && cp <= 0x04ff) || (cp >= 0x0e00 && cp <= 0x0e7f)) other++;
		else if (kb_is_cjk(cp)) han++;
		else if (cp < 128 ? isalpha((int)cp) : (cp >= 0xc0 && cp <= 0x24f)) latin++;
	}
	if (other) return 1;
	if (han || latin < 3) return 0;
	return kb_en_signal(q) == 0;   /* 沒有英文的虛字、疑問詞：不是英文（德法西…）；英文的閒聊有，不用翻 */
}
