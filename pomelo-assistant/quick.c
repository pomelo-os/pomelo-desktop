/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dirent.h>
#include <stdarg.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/utsname.h>

/* quick.c — 快速通道：常見的固定說法直接執行，不經過模型（由 pomelo-assistant.c 直接 #include）
 *
 * 開程式、關閉／切換／縮小程式的視窗、開網站、開「文件」「下載」裡的檔案、在文字檔最後加字、音量、亮度、
 * 深色模式、Wi-Fi、藍牙、勿擾、鎖定、提醒、時間日期、天氣、電量／空間／記憶體、設定頁，
 * 還有打招呼、「你是誰」「你是哪個模型」這類閒聊。比對到就直接做（不到 0.1 秒），比對不到才交給模型。
 * 0.41 再加：明天星期幾、算術、單位換算、IP／主機名稱／版本／開機多久、截圖、找檔案、
 * 關機／重新開機／登出／睡眠（先確認）、安裝／移除套件（先確認，再問管理員密碼），說法也放寬（見檔案後半）。
 *
 * 原則：寧可交給模型，也不要猜錯。只有完全符合句型、而且對象確實存在（程式有裝、檔案找得到、
 * 網站在清單裡或本身就是網址）才自己做。動作一律透過 run_tool()，安全限制跟模型呼叫時完全一樣。
 */

enum { Q_NONE, Q_REPLY, Q_TOOL, Q_LIST };
typedef struct {
	int kind;
	char reply[2048];          /* Q_REPLY、Q_LIST：要回答的文字 */
	char tool[32], args[8192]; /* Q_TOOL：工具與參數（JSON） */
	int nfiles;
	char files[5][PATH_MAX];   /* Q_LIST：讓使用者挑的檔案 */
	int list_append;           /* Q_LIST：挑的是要加字的檔案（不是要打開的） */
	char text[2048];           /*   要加上的文字（空的：挑完再問） */
	char pend[PATH_MAX];       /* Q_REPLY：問了「要加上什麼？」，下一句話就是要加在這個檔案的文字 */
	int used_list;             /* 用掉了上一次列的清單（加字只做一次） */
	/* 「開文件並寫進去」這類兩步以上的句型（quick-doc.c 的 q_doc_compose 排好，quick-compose.c 的 compose_run 執行）：
	 * tool／args 是要建立的文件（內容由程式組好的已經放在 args 裡）；draft：要請本機模型寫的題目；query：要先上網查的問題；
	 * then_open：建好之後開啟；note：做完之後要補充說明的話（例如「這份是小柚的自我介紹」） */
	char draft[300], query[300], note[400];
	int then_open;
} QPlan;

/* 上一次列出來讓使用者挑的檔案（說「第 2 個」或在泡泡裡點一下） */
static char qlist[5][PATH_MAX];
static int qlist_n, qlist_append;
static long qlist_at;
static char qlist_text[2048];

/* 問了「要在 xxx 最後面加上什麼？」：下一句話就是內容 */
static char qpend_path[PATH_MAX];
static long qpend_at;

/* 句型對了、但找不到檔案（交給模型；模型還沒下載時就直接回答這句） */
static char q_miss[PATH_MAX + 256];

/* 這句的格式有沒有翻譯：沒有的話，要塞進去的詞（星期、今天…）也維持原文，免得「Today是 11 月 20 日，Friday。」中英夾雜 */
static int q_tr_ok(const char *zh) { return strcmp(pm_tr(zh), zh) != 0; }

#define QL(...) ((const char *const[]){ __VA_ARGS__, NULL })

static const char *const *V_OPEN = QL("打開", "開啟", "啟動", "執行", "打开", "开启", "启动", "执行", "open", "launch", "start", "開", "开");
static const char *const *V_ON = QL("打開", "開啟", "啟用", "打开", "开启", "启用", "turnon", "enable", "開", "开");
static const char *const *V_OFF = QL("關閉", "關掉", "關上", "停用", "关闭", "关掉", "turnoff", "disable", "關", "关");

static int eat(const char **p, const char *w)
{
	size_t l = strlen(w);
	if (strncmp(*p, w, l)) return 0;
	*p += l;
	return 1;
}

static int eat_any(const char **p, const char *const *ws)
{
	for (; *ws; ws++) if (eat(p, *ws)) return 1;
	return 0;
}

static int eq_any(const char *s, const char *const *ws)
{
	for (; *ws; ws++) if (!strcmp(s, *ws)) return 1;
	return 0;
}

/* 去掉結尾的某些字（一次） */
static int cut_suffix(char *s, const char *const *ws)
{
	size_t n = strlen(s);
	for (; *ws; ws++) {
		size_t l = strlen(*ws);
		if (l && n > l && !strcmp(s + n - l, *ws)) { s[n - l] = 0; return 1; }
	}
	return 0;
}

/* 小寫、去掉空白（比對程式名稱、檔名用） */
static void squash(const char *in, char *out, size_t n)
{
	size_t o = 0;
	for (const unsigned char *c = (const unsigned char *)in; *c && o + 1 < n; c++)
		if (!isspace(*c)) out[o++] = (char)tolower(*c);
	out[o] = 0;
}

/* 整理句子：去掉空白、標點、客套話，全形英數換成半形，英文換小寫 */
static void qnorm(const char *in, char *out, size_t n)
{
	static const char *const punct[] = { "，", "。", "！", "？", "、", "；", "：", "「", "」", "『", "』", "～", "…", "（", "）", "　", NULL };
	size_t o = 0;
	const unsigned char *s = (const unsigned char *)in;
	while (*s && o + 5 < n) {
		int skip = 0;
		for (int i = 0; punct[i]; i++) {
			size_t l = strlen(punct[i]);
			if (!strncmp((const char *)s, punct[i], l)) { s += l; skip = 1; break; }
		}
		if (skip) continue;
		if (s[0] == 0xef && (s[1] == 0xbc || s[1] == 0xbd) && s[2]) {   /* 全形 ！～ｚ → 半形 */
			unsigned cp = (unsigned)(s[0] & 0x0f) << 12 | (unsigned)(s[1] & 0x3f) << 6 | (s[2] & 0x3f);
			if (cp >= 0xff01 && cp <= 0xff5e) { out[o++] = (char)tolower((int)(cp - 0xfee0)); s += 3; continue; }
		}
		if (*s < 0x80) {
			if (!isspace(*s) && *s != '"' && *s != '\'') out[o++] = (char)tolower(*s);
			s++;
			continue;
		}
		int l = *s < 0xe0 ? 2 : *s < 0xf0 ? 3 : 4;
		for (int i = 0; i < l && s[i]; i++) out[o++] = (char)s[i];
		for (int i = 0; i < l && *s; i++) s++;
	}
	out[o] = 0;
	while (o && strchr(".,!?~", out[o - 1])) out[--o] = 0;
	static const char *const pre[] = { "小柚", "pomi", "嘿", "欸", "哈囉", "請問", "我想知道", "想知道", "告訴我", "跟我說", "你知道", "查一下", "查詢",
		"看一下", "幫我查", "幫我看", "可不可以幫我", "能不能幫我", "可以幫我", "能幫我", "麻煩你",
		"麻煩", "請你", "請幫我", "幫我", "幫忙", "替我", "我想要", "我要", "我想", "給我", "可以帮我", "麻烦你", "麻烦", "请你",
		"请帮我", "帮我", "please", "canyou", "couldyou", NULL };
	static const char *const suf[] = { "好不好", "好嗎", "可以嗎", "謝謝你", "謝謝", "謝啦", "一下下", "一下", "吧", "喔", "哦", "囉",
		"啦", "呀", "嗎", "好吗", "可以吗", "谢谢", "吗", "please", "thanks", NULL };
	for (int changed = 1; changed;) {
		changed = 0;
		for (int i = 0; pre[i]; i++) {
			size_t l = strlen(pre[i]);
			if (!strncmp(out, pre[i], l) && out[l]) { memmove(out, out + l, strlen(out + l) + 1); changed = 1; }
		}
		/* 「請」只在後面不是「勿」時才是客套話（請勿打擾） */
		if (!strncmp(out, "請", 3) && strncmp(out, "請勿", 6) && out[3]) { memmove(out, out + 3, strlen(out + 3) + 1); changed = 1; }
		if (!strncmp(out, "请", 3) && out[3]) { memmove(out, out + 3, strlen(out + 3) + 1); changed = 1; }
		changed |= cut_suffix(out, suf);
	}
}

/* 數字：阿拉伯數字或中文（三十五、一百、兩）；回傳吃掉的位元組數，0 = 不是數字 */
static int qnum(const char *s, int *v)
{
	const char *p = s;
	if (isdigit((unsigned char)*p)) {
		char *e;
		long x = strtol(p, &e, 10);
		if (x > 100000) return 0;
		*v = (int)x;
		return (int)(e - s);
	}
	static const char *const dig[] = { "零", "一", "二", "三", "四", "五", "六", "七", "八", "九" };
	int total = 0, cur = 0, any = 0;
	for (;;) {
		int d = -1;
		for (int i = 0; i < 10; i++) if (!strncmp(p, dig[i], 3)) d = i;
		if (!strncmp(p, "兩", 3) || !strncmp(p, "两", 3)) d = 2;
		if (!strncmp(p, "〇", 3)) d = 0;
		if (d >= 0) { cur = d; p += 3; any = 1; continue; }
		if (!strncmp(p, "十", 3)) { total += (cur ? cur : 1) * 10; cur = 0; p += 3; any = 1; continue; }
		if (!strncmp(p, "百", 3)) { total += (cur ? cur : 1) * 100; cur = 0; p += 3; any = 1; continue; }
		break;
	}
	if (!any) return 0;
	*v = total + cur;
	return (int)(p - s);
}

static void set_tool(QPlan *p, const char *tool, const char *fmt, ...)
{
	p->kind = Q_TOOL;
	snprintf(p->tool, sizeof p->tool, "%s", tool);
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(p->args, sizeof p->args, fmt, ap);
	va_end(ap);
}

/* JSON 字串（給 set_tool 的參數用） */
static const char *jq(const char *s)
{
	static char buf[4][6000];
	static int k;
	char *o = buf[k = (k + 1) % 4];
	Buf b = { 0 };
	bjson(&b, s);
	snprintf(o, sizeof buf[0], "%s", b.s ? b.s : "\"\"");
	free(b.s);
	return o;
}

/* ---- 時間、日期 ---------------------------------------------------------- */

/* 整句只由「關鍵字」和「可有可無的字」組成（每次吃最長的那個）；回傳吃到幾個關鍵字，0 = 有別的字（交給模型） */
static int bag(const char *s, const char *const *keys, const char *const *fill)
{
	int nk = 0;
	while (*s) {
		size_t best = 0;
		int isk = 0;
		for (const char *const *w = keys; *w; w++) { size_t l = strlen(*w); if (l > best && !strncmp(s, *w, l)) best = l, isk = 1; }
		for (const char *const *w = fill; *w; w++) { size_t l = strlen(*w); if (l > best && !strncmp(s, *w, l)) best = l, isk = 0; }
		if (!best) return 0;
		nk += isk;
		s += best;
	}
	return nk;
}


/* 星期名稱（整個一起翻譯：「星期五」→ Friday）；tr＝這一句的格式有翻譯 */
static const char *q_wday(int d, int tr)
{
	switch (d) {
	case 0: return tr ? _("星期日") : "星期日";
	case 1: return tr ? _("星期一") : "星期一";
	case 2: return tr ? _("星期二") : "星期二";
	case 3: return tr ? _("星期三") : "星期三";
	case 4: return tr ? _("星期四") : "星期四";
	case 5: return tr ? _("星期五") : "星期五";
	default: return tr ? _("星期六") : "星期六";
	}
}

/* 「今天」「明天」…（格式有翻譯時才翻） */
static const char *q_day(const char *say, int tr)
{
	if (!tr) return say;
	if (!strcmp(say, "今天")) return _("今天");
	if (!strcmp(say, "明天")) return _("明天");
	if (!strcmp(say, "後天")) return _("後天");
	if (!strcmp(say, "大後天")) return _("大後天");
	if (!strcmp(say, "昨天")) return _("昨天");
	if (!strcmp(say, "前天")) return _("前天");
	return say;
}

static int q_time(const char *s, QPlan *p)
{
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	if (eq_any(s, QL("現在幾點", "現在幾點了", "幾點了", "現在幾點鐘", "現在時間", "現在是幾點", "现在几点", "现在几点了", "几点了",
	                 "现在时间", "whattimeisit", "whattime")) ||
	    bag(s, QL("幾點幾分", "幾點鐘", "幾點", "時間", "几点", "时间", "whattimeisit", "currenttime", "thetime"),
	        QL("現在", "目前", "現在的", "是", "了", "的", "台灣", "臺灣", "這裡", "呢", "啊", "现在", "now", "rightnow", "whatis", "whats"))) {
		int h = tm.tm_hour;
		int tok = q_tr_ok("現在是%s %d:%02d。");
		const char *part = h < 6 ? (tok ? _("凌晨") : "凌晨") : h < 12 ? (tok ? _("上午") : "上午") : h < 13 ? (tok ? _("中午") : "中午") :
		                   h < 18 ? (tok ? _("下午") : "下午") : (tok ? _("晚上") : "晚上");
		snprintf(p->reply, sizeof p->reply, _("現在是%s %d:%02d。"), part, h % 12 ? h % 12 : 12, tm.tm_min);
	} else if (eq_any(s, QL("今天幾號", "今天是幾號", "今天幾月幾號", "今天是幾月幾號", "今天日期", "今天的日期", "今天几号", "今天是几号",
	                        "今天几月几号", "whatsthedate", "whatisthedate", "whatdateisit", "whatstodaysdate"))) {
		snprintf(p->reply, sizeof p->reply, _("今天是 %d 月 %d 日，%s。"), tm.tm_mon + 1, tm.tm_mday, q_wday(tm.tm_wday, q_tr_ok("今天是 %d 月 %d 日，%s。")));
	} else if (eq_any(s, QL("今天星期幾", "今天是星期幾", "今天禮拜幾", "今天是禮拜幾", "今天週幾", "今天是週幾", "今天星期几", "今天是星期几",
	                        "今天礼拜几", "今天周几", "whatdayisit", "whatdayistoday", "whatdayisittoday"))) {
		snprintf(p->reply, sizeof p->reply, _("今天是%s。"), q_wday(tm.tm_wday, q_tr_ok("今天是%s。")));
	} else return 0;
	p->kind = Q_REPLY;
	return 1;
}

/* ---- 打招呼、「你是誰」「你是哪個模型」這類閒聊：固定的回答，不用等模型 ---------- */

/* 有沒有問使用者問題（「要我幫你搜尋嗎？」）：有的話「好」是回答它，要交給模型 */
static int last_reply_asked(void)
{
	int asked = 0;
	pthread_mutex_lock(&lock);
	for (int i = nmsgs - 1; i >= 0; i--) {
		if (msgs[i].role == R_USER) continue;
		if (msgs[i].role != R_ASSISTANT) break;
		const char *t = msgs[i].text;
		size_t n = strlen(t);
		asked = (n >= 3 && (!strcmp(t + n - 3, "？") || !strcmp(t + n - 3, "嗎"))) || (n && t[n - 1] == '?');
		break;
	}
	pthread_mutex_unlock(&lock);
	return asked;
}

static int q_chat(const char *s, QPlan *p)
{
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	int r = (int)(t % 3);   /* 每次說法稍微不一樣 */
	const char *rep = NULL;
	/* 整理句子時會去掉結尾的「囉」「嗎」：「哈囉」變成「哈」、「你好嗎」變成「你」 */
	if (eq_any(s, QL("你好", "妳好", "您好", "你好啊", "妳好啊", "您好啊", "你好喔", "哈囉", "哈嘍", "哈", "嗨", "嗨嗨", "嘿", "安安", "你好小柚",
	                 "妳好小柚", "嗨小柚", "hi", "hello", "hey", "hihi", "hellopomi", "hipomi", "你好呀", "哈喽", "嗨喽"))) {
		const char *const g[] = { _("你好！我是小柚，想做什麼跟我說就好。"), _("嗨！今天想做什麼呢？"), _("你好～有什麼需要幫忙的嗎？") };
		rep = g[r];
	} else if (eq_any(s, QL("早安", "早", "早上好", "早啊", "早阿", "goodmorning", "morning")))
		rep = _("早安！今天也一起加油。");
	else if (eq_any(s, QL("午安", "中午好", "goodafternoon")))
		rep = _("午安！吃過飯了嗎？");
	else if (eq_any(s, QL("晚上好", "goodevening")))
		rep = _("晚上好！");
	else if (eq_any(s, QL("晚安", "我要睡了", "我去睡了", "去睡了", "睡了", "goodnight", "晚安小柚")))
		rep = _("晚安，好好休息！");
	else if (eq_any(s, QL("小柚", "pomi", "在", "你在", "妳在", "在不在", "你在不在", "有人在", "有人在不在", "還在", "你還在")))
		rep = _("我在！有什麼事嗎？");
	else if (eq_any(s, QL("你", "妳", "您", "你最近", "最近", "你今天", "最近好", "最近還好", "最近怎麼樣", "最近如何", "你今天好", "今天好", "你還好",
	                      "你過得好", "你過得怎麼樣", "你今天過得怎麼樣",
	                      "howareyou", "howareyoudoing", "howsitgoing", "最近怎么样", "你还好")))
		rep = _("我很好，謝謝關心！你呢？");
	else if (eq_any(s, QL("你是誰", "妳是誰", "您是誰", "你叫什麼", "你叫什麼名字", "妳叫什麼名字", "你叫啥", "你的名字", "你的名字是什麼", "你有名字",
	                      "你是什麼", "你是什麼東西", "自我介紹", "介紹一下你自己", "介紹你自己", "介紹一下自己", "你是做什麼的", "你是谁", "你叫什么",
	                      "你叫什么名字", "你是什么", "自我介绍", "whoareyou", "whatsyourname", "whatisyourname", "introduceyourself")))
		rep = _("我是小柚，Pomelo 桌面內建的小幫手。可以幫你開關程式、開網站、找檔案、在文字檔加字、調音量亮度、設提醒、查天氣，也可以陪你聊天。");
	else if (eq_any(s, QL("你是哪個模型", "你是什麼模型", "你是哪一個模型", "你用什麼模型", "你用哪個模型", "你是用什麼模型", "你用的是什麼模型",
	                      "你是哪個ai", "你是什麼ai", "你是哪家的ai", "你是哪個語言模型", "你是什麼語言模型", "什麼模型", "哪個模型", "用什麼模型",
	                      "你的模型", "你的模型是什麼", "模型是什麼", "你是chatgpt", "你是gpt", "你是claude", "你是gemini", "你是qwen", "你是通義千問",
	                      "你是ai", "你是人工智慧", "你是機器人", "你是真人", "你是人", "你是真的人", "誰做的", "誰做了你", "誰開發你的", "誰開發的",
	                      "你是誰做的", "你是誰開發的", "誰創造了你", "你是哪家公司的", "你是什么模型", "你是哪个模型", "你用什么模型", "什么模型",
	                      "哪个模型", "你是机器人", "whatmodelareyou", "whichmodelareyou", "whatmodel", "areyouchatgpt", "areyouhuman"))) {
		char label[128];
		const char *nm = cur_model()->name, *a = strstr(nm, "（"), *b = a ? strstr(a, "）") : NULL;
		if (a && b) snprintf(label, sizeof label, "%.*s", (int)(b - a - 3), a + 3);
		else snprintf(label, sizeof label, "%s", nm);
		if (online_usable())
			snprintf(p->reply, sizeof p->reply, _("我是小柚，Pomelo 桌面的 AI 小幫手，不是真人。你開了「線上大腦」，所以現在回答比較複雜的問題時用的是「%s」（%s）；"
			         "那些問題會傳到服務商那邊，常用的指令仍然只在這台電腦上處理。可以到小幫手設定切回本機。"),
			         pm_conf_get("assistant.online.provider", "openai"), prov_conf("model", cur_prov_id(), provs[prov_index(cur_prov_id())].model));
		else if (ready())
			snprintf(p->reply, sizeof p->reply, _("我是小柚，Pomelo 桌面的 AI 小幫手，不是真人。我用的語言模型是 %s（阿里巴巴通義千問團隊的開源模型），"
			         "整個在這台電腦上執行，對話內容不會傳到網路上。"), label);
		else
			snprintf(p->reply, sizeof p->reply, "%s", _("我是小柚，Pomelo 桌面的 AI 小幫手。語言模型還沒下載（可以在小柚的設定裡選 Qwen3-VL 2B 或 4B），"
			         "現在只能做固定的指令，例如「打開終端機」「音量調到 30」。"));
	} else if (eq_any(s, QL("你會做什麼", "你能做什麼", "你可以做什麼", "你會什麼", "你有什麼功能", "有什麼功能", "你可以幫我做什麼", "你能幫我做什麼",
	                        "你會幫我做什麼", "可以做什麼", "能做什麼", "你會哪些", "你會做哪些事", "怎麼用", "怎麼用你", "要怎麼用", "如何使用", "使用說明",
	                        "說明", "幫助", "教我怎麼用", "你会做什么", "你能做什么", "你可以做什么", "怎么用", "帮助", "help", "whatcanyoudo")))
		rep = _("我可以幫你：\n"
		      "· 開關程式：「打開終端機」「關閉瀏覽器」「切換到 Firefox」\n"
		      "· 開網站、開檔案：「上 YouTube」「打開文件裡的報價單」\n"
		      "· 在文字檔最後加字：「在 待辦.txt 最後面加上 買牛奶」\n"
		      "· 建立、複製、移動檔案或丟到垃圾桶（動手前會先問你）\n"
		      "· 音量、亮度、深色模式、Wi-Fi、藍牙、勿擾\n"
		      "· 提醒、時間、天氣、電量、播放音樂\n"
		      "· 電腦健康檢查、空間／記憶體／IP、截圖、找檔案：「幫電腦做健康檢查」「找檔案 報價單」\n"
		      "· 安裝、移除套件：「安裝 vlc」「移除 vlc」（會先問你，再輸入管理員密碼）\n"
		      "· 關機、重新開機、登出、鎖定螢幕（關機這類會先問你）\n"
		      "· 簡單的計算與單位換算：「12 乘以 34」「5 公里是幾英里」\n"
		      "其他問題也可以直接問我。");
	else if (eq_any(s, QL("謝謝", "謝謝你", "謝謝妳", "謝謝您", "謝謝小柚", "謝啦", "謝啦小柚", "感謝", "感謝你", "感恩", "多謝", "3q", "thx", "thanks",
	                      "thankyou", "thankyouverymuch", "辛苦了", "你辛苦了", "谢谢", "谢谢你", "感谢", "谢啦"))) {
		const char *const g[] = { _("不客氣！"), _("不會～有需要再叫我。"), _("很高興幫得上忙！") };
		rep = g[r];
	} else if (eq_any(s, QL("再見", "掰掰", "拜拜", "881", "bye", "byebye", "goodbye", "下次見", "先這樣", "沒事了", "沒事", "不用了", "再见", "没事了",
	                        "没事", "先这样")))
		rep = _("好，有需要再叫我！");
	else if (eq_any(s, QL("你好棒", "好棒", "你很棒", "很棒", "你真棒", "棒", "你好厲害", "好厲害", "厲害", "你很厲害", "你真厲害", "太厲害了", "讚", "太讚了",
	                      "好讚", "做得好", "幹得好", "你好可愛", "好可愛", "可愛", "你很可愛", "你真可愛", "好厉害", "你真棒", "goodjob", "nice", "cool",
	                      "awesome", "great")))
		rep = _("謝謝誇獎！我會繼續努力的。");
	else if (eq_any(s, QL("對不起", "抱歉", "sorry", "对不起")))
		rep = _("沒關係！");
	else if (eq_any(s, QL("我愛你", "我喜歡你", "iloveyou", "我爱你", "我喜欢你")))
		rep = _("謝謝你！我也很喜歡幫你的忙。");
	else if (eq_any(s, QL("你幾歲", "你幾歲了", "你多大", "你多大了", "howoldareyou", "你几岁")))
		rep = "我是跟著 Pomelo " POMELO_VERSION " 版一起出生的，還很年輕！";
	else if (eq_any(s, QL("你吃飯了", "你吃飯了沒", "吃飽了沒", "你吃飽了", "你吃飽了沒", "你吃了", "你吃饭了")))
		rep = _("我不用吃飯，有電就飽了！你也記得吃飯喔。");
	else if (eq_any(s, QL("好", "好的", "好喔", "ok", "okay", "嗯", "嗯嗯", "了解", "知道了", "收到", "沒問題", "好的谢谢", "明白")) && !last_reply_asked())
		rep = _("好的！有需要再叫我。");
	else return 0;
	if (rep) snprintf(p->reply, sizeof p->reply, "%s", rep);   /* 問模型的那一句已經寫好 p->reply 了 */
	p->kind = Q_REPLY;
	return 1;
}

/* ---- 「第 2 個」：接著上一次列出來的檔案 ------------------------------------ */

static int q_follow(const char *s, QPlan *p)
{
	if (!qlist_n || pm_now_ms() - qlist_at > 10 * 60 * 1000) return 0;
	const char *x = s;
	int v, l;
	eat_any(&x, V_OPEN);
	eat(&x, "第");
	if (!(l = qnum(x, &v))) return 0;
	x += l;
	eat_any(&x, QL("個", "个", "份", "項", "项", "號", "号", "筆"));
	if (*x || v < 1 || v > qlist_n) return 0;
	if (!qlist_append) { set_tool(p, "open_file", "{\"path\":%s}", jq(qlist[v - 1])); return 1; }
	p->used_list = 1;
	if (qlist_text[0]) { set_tool(p, "append_file", "{\"path\":%s,\"text\":%s}", jq(qlist[v - 1]), jq(qlist_text)); return 1; }
	const char *b = strrchr(qlist[v - 1], '/');
	snprintf(p->reply, sizeof p->reply, _("要在「%s」最後面加上什麼文字？直接打給我就好（不加了就說「取消」）"), b ? b + 1 : qlist[v - 1]);
	snprintf(p->pend, sizeof p->pend, "%s", qlist[v - 1]);
	p->kind = Q_REPLY;
	return 1;
}

/* ---- 設定頁 ------------------------------------------------------------- */

static int q_settings(const char *s, QPlan *p)
{
	const struct { const char *const *w; const char *page; } pages[] = {   /* 不能是 static：裡面有複合字面值 */
		{ QL("音效", "聲音", "声音", "音量", "sound"), "sound" },
		{ QL("健康檢查", "健檢", "健康检查", "体检"), "health_check" },
		{ QL("網路", "網絡", "网络", "wifi", "wi-fi", "無線網路"), "network" },
		{ QL("藍牙", "藍芽", "蓝牙", "bluetooth"), "bluetooth" },
		{ QL("顯示器", "螢幕", "显示器", "屏幕", "display"), "display" },
		{ QL("鍵盤", "键盘", "keyboard"), "keyboard" },
		{ QL("滑鼠", "觸控板", "滑鼠與觸控板", "鼠标", "触控板", "mouse"), "mouse" },
		{ QL("外觀", "外观", "主題", "appearance"), "appearance" },
		{ QL("桌布", "背景圖片", "背景", "壁纸", "wallpaper"), "wallpaper" },
		{ QL("通知", "notification", "notifications"), "notifications" },
		{ QL("電源", "電池", "电源", "电池", "power"), "power" },
		{ QL("語言", "輸入法", "語言與輸入法", "语言", "输入法", "language"), "language" },
		{ QL("日期與時間", "日期", "時間", "日期时间", "时间"), "date_time" },
		{ QL("印表機", "打印机", "printer", "printers"), "printers" },
		{ QL("使用者", "帳號", "使用者與群組", "用户", "账户", "users"), "users" },
		{ QL("dock", "桌面與dock"), "dock" },
		{ QL("選單列", "菜单栏", "menubar"), "menu_bar" },
		{ QL("搜尋", "搜索", "search"), "spotlight" },
		{ QL("儲存空間", "存储空间", "storage"), "storage" },
		{ QL("軟體更新", "更新", "软件更新"), "software_update" },
		{ QL("攝影機", "相機", "視訊", "摄像头", "camera"), "camera" },
		{ QL("螢幕使用時間", "屏幕使用时间"), "screen_time" },
		{ QL("一般", "通用", "general"), "general" },
		{ QL("多桌面", "虛擬桌面", "工作區", "多桌面設定", "workspaces"), "workspace" },
		{ QL("登入畫面", "登入", "登录画面", "登录", "login"), "login_screen" },
		{ QL("應用程式選單", "应用程序菜单"), "app_menu" },
		{ QL("鑰匙圈", "密碼與鑰匙圈", "钥匙圈", "keyring"), "keyring" },
		{ QL("小幫手", "小柚", "小帮手", "assistant"), "assistant_settings" },
		{ QL("主機醫生", "主机医生", "hostdoctor"), "doctor_settings" },
		{ QL("防火牆", "防火墙", "firewall"), "firewall_settings" },
		{ QL("vpn", "vpn伺服器"), "vpn_settings" },
		{ QL("行事曆", "日历", "calendar"), "calendar" },
	};
	char x[512];
	const char *y = s;
	eat_any(&y, V_OPEN);
	snprintf(x, sizeof x, "%s", y);
	if (!cut_suffix(x, QL("偏好設定", "的設定", "設定頁", "設定", "的设置", "设置", "settings"))) return 0;
	cut_suffix(x, QL("的"));
	if (!x[0] || eq_any(x, QL("系統", "系统", "電腦", "電腦的", "system"))) { set_tool(p, "open_settings", "{\"page\":\"\"}"); return 1; }
	for (unsigned i = 0; i < LEN(pages); i++)
		if (eq_any(x, pages[i].w)) { set_tool(p, "open_settings", "{\"page\":\"%s\"}", pages[i].page); return 1; }
	return 0;
}

/* ---- 開關：深色模式、勿擾、Wi-Fi、藍牙 ------------------------------------ */

static int q_toggle(const char *s, QPlan *p)
{
	const struct { const char *const *w; const char *tool; int invert; } targets[] = {
		{ QL("深色模式", "深色", "暗色模式", "夜間模式", "黑暗模式", "深色主題", "darkmode"), "set_dark_mode", 0 },
		{ QL("淺色模式", "亮色模式", "淺色", "浅色模式", "lightmode"), "set_dark_mode", 1 },
		{ QL("勿擾模式", "勿擾", "請勿打擾", "勿打擾", "免打擾", "勿扰模式", "勿扰", "免打扰", "donotdisturb", "dnd"), "set_do_not_disturb", 0 },
		{ QL("wifi", "wi-fi", "無線網路", "無線網絡", "无线网络", "無線"), "set_wifi", 0 },
		{ QL("藍牙", "藍芽", "蓝牙", "bluetooth"), "set_bluetooth", 0 },
	};
	const char *x = s;
	eat_any(&x, QL("把", "將", "将"));
	int on = -1;
	const char *rest = x;
	if (eat_any(&rest, QL("切換到", "切換成", "切換", "換成", "改成", "改用", "切到", "切换到", "换成", "改为", "switchto"))) on = 1;
	else if (eat_any(&rest, V_ON)) on = 1;
	else if (eat_any(&rest, V_OFF)) on = 0;
	for (unsigned i = 0; i < LEN(targets); i++) {
		if (on >= 0 && eq_any(rest, targets[i].w)) {
			set_tool(p, targets[i].tool, "{\"on\":%s}", (on ^ targets[i].invert) ? "true" : "false");
			return 1;
		}
		/* 「藍牙打開」「wifi 關掉」 */
		for (const char *const *w = targets[i].w; *w; w++) {
			const char *y = x;
			if (!eat(&y, *w)) continue;
			int o = eq_any(y, V_ON) ? 1 : eq_any(y, V_OFF) ? 0 : -1;
			if (o < 0) continue;
			set_tool(p, targets[i].tool, "{\"on\":%s}", (o ^ targets[i].invert) ? "true" : "false");
			return 1;
		}
	}
	return 0;
}

static int q_mute(const char *s, QPlan *p)
{
	if (eq_any(s, QL("靜音", "静音", "mute", "把聲音關掉", "聲音關掉", "關掉聲音", "關聲音", "關閉聲音", "关闭声音", "关掉声音", "開靜音", "開啟靜音",
	                 "打開靜音", "靜音模式", "設成靜音", "調成靜音", "電腦靜音", "把電腦靜音", "不要有聲音", "不要出聲音", "聲音關閉", "把聲音關閉",
	                 "把聲音關了", "聲音關了", "安靜", "安靜一點", "muteaudio", "mutesound")))
		set_tool(p, "set_mute", "{\"on\":true}");
	else if (eq_any(s, QL("取消靜音", "解除靜音", "取消静音", "解除静音", "unmute", "打開聲音", "開聲音", "聲音打開", "打开声音", "關靜音", "關閉靜音",
	                      "關掉靜音", "靜音關掉", "靜音取消", "不要靜音", "把聲音打開", "恢復聲音", "聲音開啟", "開啟聲音", "把靜音關掉")))
		set_tool(p, "set_mute", "{\"on\":false}");
	else return 0;
	return 1;
}

/* ---- 叫小柚做動作：坐下、躺下、站起來、走走 --------------------------------- */

static int q_pose(const char *s, QPlan *p)
{
	const struct { const char *const *w; const char *act; } m[] = {
		{ QL("坐下", "坐下來", "坐著", "坐一下", "你坐下", "請坐下", "去坐著", "坐下吧", "小柚坐下", "sit", "sit down", "sitdown"), "sit" },
		{ QL("躺下", "躺下來", "躺著", "躺一下", "去睡覺", "睡覺", "去睡", "睡吧", "睡覺吧", "你躺下", "請躺下", "小柚躺下", "去躺著", "lie down", "liedown", "sleep", "go to sleep", "gotosleep"), "lie" },
		{ QL("站起來", "站起", "起來", "站好", "起床", "醒來", "站起来", "起来", "stand up", "standup", "wake up", "wakeup"), "stand" },
		{ QL("走走", "去走走", "去逛逛", "逛逛", "走動", "走一走", "去玩", "go for a walk"), "walk" },
	};
	for (unsigned i = 0; i < LEN(m); i++)
		if (eq_any(s, m[i].w)) { char a[64]; snprintf(a, sizeof a, "{\"action\":\"%s\"}", m[i].act); set_tool(p, "pet_pose", a); return 1; }
	return 0;
}

/* ---- 影音播放器 ---------------------------------------------------------- */

static int q_media(const char *s, QPlan *p)
{
	const struct { const char *const *w; const char *act; } m[] = {
		{ QL("播放音樂", "放音樂", "播音樂", "放歌", "播歌", "放首歌", "播放歌曲", "聽音樂", "聽歌", "來點音樂", "來首歌", "播放音樂資料夾",
		     "播放音樂資料夾的歌", "播放音樂資料夾裡的歌", "播放我的音樂", "播放音乐", "放音乐", "听音乐", "听歌", "playmusic"), "play" },
		{ QL("暫停", "暫停音樂", "暫停播放", "音樂暫停", "暫停影片", "影片暫停", "先暫停", "停一下", "暂停", "暂停音乐", "暂停播放", "pause",
		     "pausemusic"), "pause" },
		{ QL("繼續播放", "繼續放", "繼續播", "繼續音樂", "繼續放音樂", "继续播放", "继续", "resume", "resumemusic"), "play" },
		{ QL("下一首", "下一首歌", "換一首", "換一首歌", "換下一首", "換首歌", "跳過這首", "切歌", "播下一首", "下一首音樂", "下一部影片", "下一个", "下一首吧",
		     "换一首", "nextsong", "next", "skip"), "next" },
		{ QL("上一首", "上一首歌", "前一首", "回上一首", "播上一首", "上一部影片", "上一曲", "previoussong", "previous"), "previous" },
		{ QL("停止播放", "停止音樂", "關掉音樂", "關閉音樂", "不要放了", "停止放音樂", "音樂停止", "停止影片", "停止播放音樂", "停止播放影片",
		     "关掉音乐", "停止音乐", "stopmusic", "stopplaying"), "stop" },
	};
	for (unsigned i = 0; i < LEN(m); i++)
		if (eq_any(s, m[i].w)) { set_tool(p, "media_control", "{\"action\":\"%s\"}", m[i].act); return 1; }
	return 0;
}

/* ---- 音量、亮度 --------------------------------------------------------- */

static int current_volume(void)
{
	char out[1024] = "";
	char *a[] = { "pactl", "get-sink-volume", "@DEFAULT_SINK@", NULL };
	if (run_capture(a, out, sizeof out)) return -1;
	char *pc = strchr(out, '%');
	if (!pc) return -1;
	char *b = pc;
	while (b > out && isdigit((unsigned char)b[-1])) b--;
	return atoi(b);
}

static int current_brightness(void)
{
	char out[512] = "";
	char *a[] = { "brightnessctl", "-m", NULL };
	if (!pm_have("brightnessctl") || run_capture(a, out, sizeof out)) return -1;
	/* 裝置,類別,目前值,百分比%,最大值 */
	char *f = out;
	for (int i = 0; i < 3 && f; i++) { f = strchr(f, ','); if (f) f++; }
	return f ? atoi(f) : -1;
}

/* 「音量 30」「把音量調到三十」「請調整音量大聲40」「喇叭聲音調成百分之四十」「把聲音開到四十」「大聲一點」
 * 句中有「音量／聲音（亮度）」加上 0–100 的數字就設定成那個數字（「大聲」「調整」「到」「成」都只是語氣）；
 * 「加／減 N」才是在現在的基礎上加減；「大聲／小聲一點」「調高／調低」維持 ±10；超過 100 或後面還有別的字就交給模型。 */
static int q_level(const char *s, QPlan *p, const char *const *noun, const char *const *up, const char *const *down,
                   const char *const *up_after, const char *const *down_after, const char *tool, int (*current)(void), int lo)
{
	static const char *const pre[] = { "請幫我", "请帮我", "請你", "请你", "請", "请", "麻煩你", "麻煩", "可以幫我", "幫我", "帮我", "小柚", "把", "將", "将", "調整", "调整", "設定", "设置", "set", "the", "my", NULL };
	/* 「到、成、為」之類的語氣詞，每次吃最長的；「大聲」「小聲」在數字前面只是語氣（音量大聲40＝音量 40） */
	static const char *const fill[] = { "增加到", "提高到", "調高到", "调高到", "降低到", "減少到", "调低到", "調低到", "調整成", "調整為", "調整到", "调整到", "调整成", "setto",
		"大聲到", "小聲到", "大声", "大聲", "小聲", "小声", "調亮到", "調暗到", "加到", "減到", "降到", "升到", "開到", "拉到", "放到", "維持在", "保持在",
		"調成", "調為", "調到", "設定為", "設定成", "設成", "設為", "設到", "改成", "改為", "调成", "调为", "调到", "设成", "设为", "设到", "改为", "to", "調", "设", "設", "到", "為", "为", "成", "在", NULL };
	static const char *const rel_up[] = { "增加", "提高", "調高", "调高", "加大", "調大", "加", NULL };
	static const char *const rel_dn[] = { "減少", "降低", "調低", "调低", "減小", "調小", "減", NULL };
	const char *x = s;
	int v, l, delta = 0;
	for (int k = 0; k < 4 && eat_any(&x, pre); k++) {}
	if (eat_any(&x, noun)) {
		/* 先看「調高」「調大一點」，不是的話再吃掉「調到」之類的字，看後面是不是數字 */
		if (eq_any(x, up_after)) delta = 10;
		else if (eq_any(x, down_after)) delta = -10;
		else {
			int rel = 0;
			{   /* 「加 10」「調高 10」是加減；「加到 10」「調高到 10」是設成 10 */
				const char *y = x;
				int r = eat_any(&y, rel_up) ? 1 : eat_any(&y, rel_dn) ? -1 : 0;
				if (r && strncmp(y, "到", 3) && (qnum(y, &v) || !strncmp(y, "百分之", 9))) { rel = r; x = y; }
			}
			for (int k = 0; !rel && k < 4 && eat_any(&x, fill); k++) {}
			eat(&x, "百分之");
			if ((l = qnum(x, &v))) {
				x += l;
				eat_any(&x, QL("%", "趴", "percent"));
				if (*x || v > 100) return 0;
				if (rel) {
					int cur = current();
					if (cur < 0) cur = 50;
					v = cur + rel * v;
					v = v < lo ? lo : v > 100 ? 100 : v;
				}
				set_tool(p, tool, "{\"percent\":%d}", v < lo ? lo : v);
				return 1;
			}
			if (eq_any(x, up_after)) delta = 10;
			else if (eq_any(x, down_after)) delta = -10;
			else return 0;
		}
	} else if (eq_any(x, up)) delta = 10;
	else if (eq_any(x, down)) delta = -10;
	else return 0;
	int cur = current();
	if (cur < 0) cur = 50;
	v = cur + delta;
	v = v < lo ? lo : v > 100 ? 100 : v;
	set_tool(p, tool, "{\"percent\":%d}", v);
	return 1;
}

static int q_volume(const char *s, QPlan *p)
{
	return q_level(s, p, QL("喇叭聲音", "喇叭音量", "音量", "聲音", "声音", "喇叭", "volume"),
	               QL("大聲一點", "大聲點", "大聲", "調大聲", "調大聲一點", "大声一点", "大声点", "louder", "volumeup"),
	               QL("小聲一點", "小聲點", "小聲", "調小聲", "調小聲一點", "小声一点", "小声点", "quieter", "volumedown"),
	               QL("調高", "調大", "大一點", "加大", "高一點", "大聲一點", "调高", "调大", "大一点", "up"),
	               QL("調低", "調小", "小一點", "降低", "低一點", "小聲一點", "调低", "调小", "小一点", "down"),
	               "set_volume", current_volume, 0);
}

static int q_brightness(const char *s, QPlan *p)
{
	return q_level(s, p, QL("螢幕亮度", "亮度", "屏幕亮度", "brightness"),
	               QL("調亮", "調亮一點", "亮一點", "螢幕調亮", "螢幕調亮一點", "螢幕亮一點", "调亮", "亮一点", "屏幕调亮", "屏幕亮一点", "brighter"),
	               QL("調暗", "調暗一點", "暗一點", "螢幕調暗", "螢幕調暗一點", "螢幕暗一點", "调暗", "暗一点", "屏幕调暗", "屏幕暗一点", "dimmer"),
	               QL("調高", "高一點", "調亮", "亮一點", "调高", "高一点", "up"),
	               QL("調低", "低一點", "調暗", "暗一點", "调低", "低一点", "down"),
	               "set_brightness", current_brightness, 5);
}

static int q_lock(const char *s, QPlan *p)
{
	if (!eq_any(s, QL("鎖定螢幕", "鎖螢幕", "鎖住螢幕", "鎖定電腦", "鎖電腦", "螢幕鎖定", "锁定屏幕", "锁屏", "锁定电脑", "lockscreen",
	                  "lockthescreen", "lock", "鎖定", "鎖起來", "上鎖", "鎖住電腦", "鎖畫面", "鎖定畫面", "把螢幕鎖起來", "把電腦鎖起來", "把螢幕鎖住",
	                  "把電腦鎖住", "螢幕鎖起來", "電腦鎖起來", "螢幕上鎖", "電腦上鎖", "鎖屏", "把螢幕鎖定", "把電腦鎖定", "電腦鎖定", "锁定", "锁电脑",
	                  "lockthecomputer", "lockcomputer", "lockmycomputer")))
		return 0;
	set_tool(p, "lock_screen", "{}");
	return 1;
}

/* ---- 螢幕保護程式：「啟動螢幕保護程式」「設定螢幕保護程式」「螢幕保護程式改成照片」「10 分鐘後啟動螢幕保護」 ---- */

static int q_saver(const char *s, QPlan *p)
{
	if (!strstr(s, "螢幕保護") && !strstr(s, "屏幕保护") && !strstr(s, "screensaver")) return 0;
	if (eq_any(s, QL("啟動螢幕保護程式", "開始螢幕保護程式", "啟動螢幕保護", "開啟螢幕保護程式", "螢幕保護程式開始", "螢幕保護", "螢幕保護程式",
	                 "啟動屏幕保护程序", "startscreensaver", "screensaver"))) {
		set_tool(p, "screensaver", "{\"action\":\"start\"}");
		return 1;
	}
	if (eq_any(s, QL("設定螢幕保護程式", "螢幕保護程式設定", "開啟螢幕保護程式設定", "打開螢幕保護程式設定", "螢幕保護程式設定頁"))) {
		set_tool(p, "screensaver", "{\"action\":\"settings\"}");
		return 1;
	}
	static const struct { const char *w, *id; } kinds[] = { { "時鐘", "clock" }, { "照片", "photos" }, { "相片", "photos" }, { "幻燈片", "photos" },
		{ "小柚", "pet" }, { "流動", "flow" }, { "色彩", "flow" }, { "星空", "stars" }, { "氣泡", "bubbles" }, { "文字", "text" },
		{ "純黑", "black" }, { "全黑", "black" }, { "隨機", "random" }, { NULL, NULL } };
	const char *chg = strstr(s, "改成");
	if (!chg) chg = strstr(s, "換成");
	if (!chg) chg = strstr(s, "改用");
	if (chg) {
		for (int i = 0; kinds[i].w; i++)
			if (strstr(chg, kinds[i].w)) { set_tool(p, "screensaver", "{\"action\":\"kind\",\"value\":\"%s\"}", kinds[i].id); return 1; }
		return 0;
	}
	/* 「10分鐘後啟動螢幕保護」「螢幕保護程式 5 分鐘」：只接受設定頁有的選項（1、2、5、10、15、30，0＝從不） */
	for (const char *c = s; *c; c++)
		if (*c >= '0' && *c <= '9') {
			int v = atoi(c);
			if ((strstr(s, "分鐘") || strstr(s, "分钟") || strstr(s, "min")) && (v == 1 || v == 2 || v == 5 || v == 10 || v == 15 || v == 30)) {
				set_tool(p, "screensaver", "{\"action\":\"after\",\"value\":\"%d\"}", v);
				return 1;
			}
			return 0;
		}
	if (strstr(s, "關閉") || strstr(s, "停用") || strstr(s, "不要") || strstr(s, "從不")) { set_tool(p, "screensaver", "{\"action\":\"after\",\"value\":\"0\"}"); return 1; }
	return 0;
}

/* ---- 提醒：「10 分鐘後提醒我喝水」「提醒我半小時後休息」 ------------------- */

static int q_timer(const char *s, QPlan *p)
{
	const char *x = s;
	int v, l;
	double min;
	int pre = eat_any(&x, QL("提醒我", "叫我", "remindme"));
	eat_any(&x, QL("在", "過", "过", "in"));
	if (eat_any(&x, QL("半個小時", "半个小时", "半小時", "半小时"))) min = 30;
	else {
		if (!(l = qnum(x, &v))) return 0;
		x += l;
		if (eat_any(&x, QL("分鐘", "分钟", "minutes", "minute", "mins", "min", "分"))) min = v;
		else if (eat_any(&x, QL("秒鐘", "秒钟", "seconds", "second", "secs", "sec", "秒"))) min = v / 60.0;
		else if (eat_any(&x, QL("個小時", "个小时", "小時", "小时", "鐘頭", "钟头", "hours", "hour"))) min = v * 60 + (eat(&x, "半") ? 30 : 0);
		else return 0;
	}
	eat_any(&x, QL("之後", "以後", "過後", "之后", "以后", "後", "后", "later"));
	if (!pre && !eat_any(&x, QL("提醒我", "叫我", "提醒", "remindme"))) return 0;
	eat_any(&x, QL("要", "去", "該", "该", "to"));
	if (min <= 0 || min > 24 * 60) return 0;
	set_tool(p, "set_timer", "{\"minutes\":%g,\"message\":%s}", min, jq(*x ? x : "時間到了"));
	return 1;
}

/* ---- 天氣 --------------------------------------------------------------- */

static int q_weather(const char *s, QPlan *p)
{
	const struct { const char *const *zh; const char *en; } cities[] = {
		{ QL("台北", "臺北"), "Taipei" }, { QL("新北"), "New Taipei" }, { QL("桃園"), "Taoyuan" }, { QL("台中", "臺中"), "Taichung" },
		{ QL("台南", "臺南"), "Tainan" }, { QL("高雄"), "Kaohsiung" }, { QL("新竹"), "Hsinchu" }, { QL("基隆"), "Keelung" },
		{ QL("宜蘭"), "Yilan" }, { QL("花蓮"), "Hualien" }, { QL("台東", "臺東"), "Taitung" }, { QL("嘉義"), "Chiayi" },
		{ QL("彰化"), "Changhua" }, { QL("屏東"), "Pingtung" }, { QL("南投"), "Nantou" }, { QL("苗栗"), "Miaoli" },
		{ QL("雲林"), "Yunlin" }, { QL("澎湖"), "Penghu" }, { QL("金門"), "Kinmen" }, { QL("馬祖"), "Matsu" },
		{ QL("東京", "东京"), "Tokyo" }, { QL("大阪"), "Osaka" }, { QL("京都"), "Kyoto" }, { QL("首爾", "首尔"), "Seoul" },
		{ QL("香港"), "Hong Kong" }, { QL("上海"), "Shanghai" }, { QL("北京"), "Beijing" }, { QL("新加坡"), "Singapore" },
		{ QL("曼谷"), "Bangkok" }, { QL("紐約", "纽约"), "New York" }, { QL("倫敦", "伦敦"), "London" }, { QL("巴黎"), "Paris" },
		{ QL("雪梨", "悉尼"), "Sydney" }, { QL("洛杉磯", "洛杉矶"), "Los Angeles" }, { QL("舊金山", "旧金山"), "San Francisco" },
	};
	/* 只會查「現在」的天氣；明天、這週末、預報交給模型（它會說明或幫你搜尋） */
	static const char *const later[] = { "明天", "後天", "后天", "週末", "周末", "下週", "下周", "預報", "预报", "tomorrow", "forecast", NULL };
	for (int i = 0; later[i]; i++) if (strstr(s, later[i])) return 0;
	const char *x = s;
	eat_any(&x, QL("今天", "現在", "今日", "目前", "现在", "這裡", "这里", "外面"));
	const char *w = strstr(x, "天氣");
	if (!w) w = strstr(x, "天气");
	size_t wl = 6;
	if (!w && (w = strstr(x, "weather"))) wl = 7;
	if (!w) return 0;
	char city[128];
	snprintf(city, sizeof city, "%.*s", (int)(w - x), x);
	cut_suffix(city, QL("的"));
	cut_suffix(city, QL("市", "縣", "县"));
	const char *after = w + wl;
	if (*after && !eq_any(after, QL("如何", "怎樣", "怎麼樣", "怎么样", "怎样", "好", "好不好", "狀況", "状况", "呢", "多少度", "幾度", "几度", "in")))
		return 0;
	const char *en = city[0] ? NULL : "Taipei";
	for (unsigned i = 0; i < LEN(cities) && !en; i++) if (eq_any(city, cities[i].zh)) en = cities[i].en;
	if (!en) {   /* 英文城市名照用；不認得的中文地名交給模型 */
		int ascii = 1;
		for (const char *c = city; *c; c++) if (!isalpha((unsigned char)*c)) ascii = 0;
		if (!ascii) return 0;
		en = city;
	}
	set_tool(p, "get_weather", "{\"city\":%s}", jq(en));
	return 1;
}

/* ---- 電量、空間、記憶體 ------------------------------------------------- */

static int q_status(const char *s, QPlan *p)
{
	/* 整句只有「電量／空間／記憶體／CPU」加上「還剩、多少、夠不夠、電腦的…」這些字才算；「記憶體是什麼」「硬碟怎麼分割」交給模型 */
	const char *const *F = QL("這台電腦", "我的電腦", "電腦", "筆電", "主機", "系統", "本機", "這台", "我的", "的", "現在", "目前", "還有", "還",
		"剩下", "剩餘", "剩", "有", "多少", "幾", "趴", "%", "百分之幾", "可用", "可以用", "能用", "用掉了", "用掉", "用了", "已用", "使用", "用量", "使用量",
		"使用率", "占用", "佔用", "狀況", "狀態", "夠不夠用", "夠不夠", "夠用", "夠", "是", "查", "看", "顯示", "了", "呢", "大小", "總共", "一共", "全部",
		"滿了", "快滿了", "會不會滿", "充電", "在充電", "充飽", "沒電", "快沒電", "这台电脑", "我的电脑", "电脑", "还有", "还", "剩余", "howmuch", "left",
		"usage", "status", "my", "check", "show");
	const char *key, *none = NULL;
	int whole = 0;
	if (bag(s, QL("電量", "電池", "電力", "電", "电量", "电池", "battery", "batterylevel"), F))
		key = "電池", none = "這台電腦沒有偵測到電池（可能是桌上型電腦）。";
	else if (bag(s, QL("硬碟空間", "磁碟空間", "儲存空間", "硬碟", "磁碟", "空間", "容量", "ssd", "硬盘", "磁盘", "空间", "磁盘空间", "diskspace", "freespace",
	                   "disk", "storage"), F))
		key = "磁碟";
	else if (bag(s, QL("記憶體", "內存", "内存", "ram", "memory"), F))
		key = "記憶體";
	else if (bag(s, QL("cpu", "處理器", "系統負載", "負載", "cpu使用率", "cpu負載", "处理器", "load", "loading"), F))
		key = "CPU";
	else if (eq_any(s, QL("系統狀態", "電腦狀態", "電腦狀況", "系統狀況", "主機狀態", "主機狀況", "系統資訊", "電腦資訊", "系統資源", "資源使用狀況", "資源用量",
	                      "電腦的狀態", "系統的狀態", "系统状态", "电脑状态", "systemstatus", "systeminfo", "status")))
		key = "", whole = 1;
	else return 0;
	char *all = tool_system_status();
	size_t o = 0;
	for (char *sent = all; *sent;) {
		char *end = strstr(sent, "。");
		size_t len = end ? (size_t)(end - sent) + 3 : strlen(sent);
		if ((whole || memmem(sent, len, key, strlen(key))) && o + len < sizeof p->reply) { memcpy(p->reply + o, sent, len); o += len; }
		sent += len;
	}
	p->reply[o] = 0;
	free(all);
	if (!o) snprintf(p->reply, sizeof p->reply, "%s", none ? none : "查不到。");
	p->kind = Q_REPLY;
	return 1;
}

/* ---- 容器叢集（k8s）：問狀況、部署應用 ------------------------------------- */

static int q_cluster(const char *s, QPlan *p)
{
	/* 「叢集怎麼了」：讀 pomelo-cluster status（寫好的程式在看，小柚只負責轉述） */
	const char *x = s;
	eat_any(&x, QL("請幫我", "幫我", "帮我", "請", "请", "可以幫我", "可以帮我"));
	eat_any(&x, QL("檢查一下", "檢查", "看一下", "看看", "查一下", "查", "检查一下", "检查", "看一下"));
	if (eq_any(x, QL("叢集怎麼了", "叢集狀態", "叢集狀況", "叢集有問題嗎", "叢集正常嗎", "叢集", "容器叢集", "容器叢集怎麼了", "容器叢集狀態", "k8s", "k8s怎麼了", "k8s狀態",
	                 "k8s有問題嗎", "k3s", "k3s怎麼了", "kubernetes", "kubernetes怎麼了", "集群怎么了", "集群状态", "集群", "叢集還好嗎", "叢集還正常嗎",
	                 "clusterstatus", "k8sstatus"))) {
		set_tool(p, "cluster_status", "{}");
		return 1;
	}
	/* 「幫我部署 WordPress」：打開那個應用的部署畫面（要改名稱、網址、密碼都在畫面上） */
	const char *y = s;
	eat_any(&y, QL("請幫我", "幫我", "帮我", "請", "请", "可以幫我", "可以帮我"));
	int pkgverb = !strncmp(y, "安裝", 6) || !strncmp(y, "安装", 6) || !strncmp(y, "裝", 3) || !strncmp(y, "装", 3) || !strncmp(y, "install", 7);
	if (!eat_any(&y, QL("部署", "安裝", "安装", "裝", "装", "架設", "架设", "架一個", "架一个", "裝一個", "装一个", "deploy", "install"))) return 0;
	eat_any(&y, QL("一個", "一个", "個", "个"));
	const struct { const char *id; const char *const *say; } apps[] = {
		{ "wordpress", QL("wordpress", "wp", "部落格", "博客") },
		{ "gitea", QL("gitea", "git服務", "git服务", "git伺服器", "git服务器") },
		{ "minio", QL("minio", "物件儲存", "对象存储") },
		{ "nextcloud", QL("nextcloud", "私人雲端", "私人云盘", "私有雲") },
		{ "nginx", QL("nginx") },
		{ "uptime-kuma", QL("uptimekuma", "uptime-kuma", "監控網站", "监控网站") },
	};
	for (size_t i = 0; i < sizeof apps / sizeof apps[0]; i++) {
		const char *z = y;
		if (!eat_any(&z, apps[i].say)) continue;
		int oncluster = eat_any(&z, QL("到叢集", "在叢集", "到叢集上", "到k8s", "在k8s", "到集群", "到容器叢集", "在容器叢集"));
		if (*z) continue;
		if (pkgverb && !oncluster && !strcmp(apps[i].id, "nginx")) return 0;   /* 「安裝 nginx」：裝套件（q_package） */
		set_tool(p, "deploy_app", "{\"app\":\"%s\"}", apps[i].id);
		return 1;
	}
	return 0;
}

/* ---- 電腦健康檢查（資安檢查、網路、更新…）-------------------------------- */

/* 主機醫生（pomelo-doctor）：「電腦好慢」「為什麼這麼卡」「開機變慢了」「磁碟還夠用多久」「這個月體檢狀況如何」→ 直接跑診斷／歷史摘要，不經 AI。
 * 放在 q_check 前面（「電腦好慢」以前是 health_check 的 performance，現在改成會跟歷史比較的診斷）。都是整句比對，沒有多餘的字才算。 */
static int q_doctor(const char *s, QPlan *p)
{
	const char *x = s;
	/* 句首的客氣話（可以接好幾個：「幫我看一下」「請問」「小柚，幫我查一下」） */
	for (int k = 0; k < 3 && eat_any(&x, QL("請問", "請幫我", "可以幫我", "可以帮我", "幫我", "帮我", "請", "请", "小柚", "查一下", "看一下", "診斷一下", "诊断一下", "查查", "看看", "一下")); k++) {}
	const struct { const char *tool, *args; const char *const *say; } t[] = {
		/* 安全強化：只打開那一頁（要套用什麼、按不按同意，都由使用者在那一頁自己決定；小柚不套用也不代按同意） */
		{ "open_settings", "{\"page\":\"doctor_hardening\"}",
		  QL("怎麼讓系統更安全", "怎麼讓電腦更安全", "怎麼讓我的電腦更安全", "怎麼讓系統更安全一點", "怎麼強化系統安全", "怎麼強化電腦安全", "系統安全強化", "安全強化", "強化系統安全", "強化電腦安全",
		     "強化安全", "幫我強化安全", "幫我強化系統安全", "幫我強化電腦安全", "打開安全強化", "開啟安全強化", "打開系統安全強化", "加強系統安全", "加強電腦安全", "加強安全",
		     "怎么让系统更安全", "怎么让电脑更安全", "系统安全强化", "安全强化", "强化系统安全", "加强系统安全", "howdoimakemycomputermoresecure", "hardenmysystem", "hardensecurity", "systemhardening",
		     "securityhardening", "makemycomputermoresecure", "makemysystemmoresecure", "hardenmycomputer") },
		{ "diagnose_slowness", "{\"boot\":\"1\"}",
		  QL("開機變慢了", "開機變慢", "開機變得好慢", "開機越來越慢", "開機好慢", "開機很慢", "開機怎麼這麼慢", "開機怎麼變慢了", "為什麼開機變慢", "為什麼開機這麼慢",
		     "為什麼開機變慢了", "開機太慢了", "开机变慢了", "开机变慢", "开机越来越慢", "为什么开机变慢", "为什么开机这么慢", "bootisslow", "whyisbootslow") },
		{ "diagnose_slowness", "{\"boot\":\"0\"}",
		  QL("電腦好慢", "電腦很慢", "電腦好卡", "電腦很卡", "電腦變慢了", "電腦變慢", "電腦變卡了", "電腦怎麼這麼慢", "電腦怎麼這麼卡", "電腦怎麼好慢",
		     "為什麼這麼卡", "為什麼好卡", "為什麼很卡", "為什麼這麼慢", "為什麼好慢", "為什麼變慢", "為什麼變慢了", "為什麼變卡", "為什麼變卡了",
		     "電腦為什麼變慢", "電腦為什麼變慢了", "電腦為什麼這麼慢", "電腦為什麼這麼卡", "電腦為什麼好卡", "怎麼這麼卡", "怎麼這麼慢", "怎麼好卡",
		     "好卡", "好慢", "太卡了", "太慢了", "診斷變慢", "診斷電腦為什麼慢", "电脑好慢", "电脑很慢", "电脑好卡", "电脑变慢了", "为什么这么卡",
		     "为什么这么慢", "为什么变慢", "电脑为什么变慢", "电脑为什么这么卡", "怎么这么卡", "怎么这么慢", "whyisitslow", "whyismycomputerslow",
		     "whyismycomputersoslow", "whyissoslow", "whyisitsolaggy", "computerisslow", "mycomputerisslow") },
		{ "host_history", "{\"what\":\"disk\"}",
		  QL("磁碟還夠用多久", "硬碟還夠用多久", "磁碟還能用多久", "硬碟還能用多久", "磁碟還夠用多久了", "磁碟什麼時候會滿", "硬碟什麼時候會滿",
		     "磁碟什麼時候滿", "硬碟什麼時候滿", "磁碟會不會滿", "硬碟會不會滿", "磁碟多久會滿", "硬碟多久會滿", "磁碟預測", "硬碟預測", "磁碟空間還夠用多久",
		     "硬盘还够用多久", "磁盘还够用多久", "磁盘什么时候会满", "硬盘什么时候会满", "howlongwillmydisklast", "whenwillthediskbefull", "whenwillmydiskbefull") },
		{ "host_history", "{\"what\":\"month\"}",
		  QL("這個月體檢狀況如何", "這個月的體檢狀況", "這個月體檢如何", "這個月體檢狀況", "這個月電腦狀況如何", "這個月的電腦狀況", "本月體檢狀況", "本月體檢狀況如何",
		     "最近一個月體檢狀況", "最近一個月體檢狀況如何", "最近體檢狀況如何", "體檢歷史", "體檢趨勢", "電腦最近一個月怎麼樣", "電腦這個月怎麼樣",
		     "这个月体检状况如何", "这个月的体检状况", "本月体检状况", "体检历史", "体检趋势", "healthhistory", "healthtrend", "howwasmycomputerthismonth") },
	};
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
		const char *y = x;
		if (!eat_any(&y, t[i].say)) continue;
		eat_any(&y, QL("了", "一下", "吧", "嗎", "吗", "呢", "啊", "呀"));
		if (*y) continue;
		set_tool(p, t[i].tool, "%s", t[i].args);
		return 1;
	}
	return 0;
}

/* 主機醫生「處理」：「檢查主機狀態」「修正登入問題」「修正電腦變慢」→ host_doctor（診斷，列出方案）；「處理 1」「全部處理」→ host_fix（先跳確認視窗，使用者按了才做）。
 * 說法要明確才走這裡（動詞＋對象）；單獨一句「處理」只有在剛診斷完、還有方案可處理時才算。 */
static int has_any(const char *s, const char *const *ws)
{
	for (; *ws; ws++) if (strstr(s, *ws)) return 1;
	return 0;
}

static int q_hostdoc(const char *s, QPlan *p)
{
	if (strlen(s) > 90) return 0;
	static const char *const fixv[] = { "修正", "修復", "修理", "修好", "解決", "处理", "處理", "排除", "改善", "修一修", "修一下", "fix", "repair", "solve", "resolve", NULL };
	/* 診斷後處理：「處理方案 2」「處理第 1 項」「全部處理」 */
	static const char *const allv[] = { "全部處理", "全部处理", "都處理", "都处理", "全部修復", "全部修正", "全部修好", "照建議處理", "按建議處理", "照建議做", "按照建議處理", "依建議處理", "處理全部", "處理這些", "全都處理", "fixall", "fixthemall", NULL };
	if (eq_any(s, allv)) { set_tool(p, "host_fix", "{\"id\":\"all\"}"); return 1; }
	{
		const char *x = s;
		if (eat_any(&x, QL("處理", "处理", "修復", "修正", "修好", "執行", "执行", "照", "按", "fix", "apply", "do"))) {
			static const char *const noise[] = { "方案", "第", "項", "项", "個", "个", "號", "号", "解法", "plan", "option", "number", "#", NULL };
			int guard = 0;
			while (guard++ < 4 && eat_any(&x, noise)) {}
			static const char *const cn[] = { "一", "二", "三", "四", "五", "六", "七", "八", "九", "十", NULL };
			int n = 0;
			if (isdigit((unsigned char)*x)) { n = atoi(x); while (isdigit((unsigned char)*x)) x++; }
			else for (int i = 0; cn[i]; i++) if (eat(&x, cn[i])) { n = i + 1; break; }
			guard = 0;
			while (guard++ < 3 && eat_any(&x, QL("項", "项", "個", "个", "號", "号", "吧", "看看", "好了", "就好"))) {}
			if (n >= 1 && n <= 24 && !*x) { set_tool(p, "host_fix", "{\"id\":\"%d\"}", n); return 1; }
		}
	}
	/* 剛診斷完、還有方案時，單獨一句「處理」「好，處理」「幫我處理」 */
	if (hd_ctx.np > 0 && pm_now_ms() - hd_ctx.at < 30 * 60 * 1000L && eq_any(s, QL("處理", "处理", "處理它", "處理看看", "處理吧", "好處理", "好處理吧", "好處理看看", "好請處理", "修復", "修正", "修好它", "處理好", "好處理它", "請處理", "幫我處理", "好幫我處理", "好修復", "修復它", "修吧", "修一修", "fix", "fixit", "fixthem"))) {
		set_tool(p, "host_fix", hd_ctx.np == 1 ? "{\"id\":\"1\"}" : "{\"id\":\"all\"}");
		return 1;
	}
	/* 診斷：檢查主機狀態 */
	if (eq_any(s, QL("檢查主機狀態", "檢查電腦狀態", "檢查系統狀態", "主機狀態", "主機狀態如何", "主機狀態怎麼樣", "主機狀態好嗎", "看主機狀態", "看看主機狀態", "電腦狀態如何",
	                 "檢查主機的狀態", "檢查電腦的狀態", "檢查系統的狀態", "檢查主機狀態並處理", "檢查主機狀態並給建議", "檢查主機狀態給建議", "主機醫生檢查", "主機醫生檢查主機", "請主機醫生檢查",
	                 "主機醫生看看", "叫主機醫生檢查", "檢查主機並給建議", "檢查電腦並給建議", "檢查主機給建議", "檢查電腦給建議", "诊断主机状态", "检查主机状态", "检查电脑状态", "检查系统状态", "主机状态",
	                 "checkhoststatus", "checkmyhoststatus", "checkthehoststatus", "checkcomputerstatus", "hoststatus", "doctor"))) {
		set_tool(p, "host_doctor", "{\"topic\":\"status\"}");
		return 1;
	}
	/* 診斷＋提方案：修正登入問題 */
	static const char *const logn[] = { "登入", "登录", "登錄", "login", "log in", "loginscreen", NULL };
	static const char *const logsym[] = { "問題", "问题", "不了", "不能", "無法", "无法", "黑屏", "黑畫面", "黑画面", "一片黑", "失敗", "失败", "迴圈", "循環", "回到登入", "又回到", "進不去", "进不去",
		"登不進", "登不进", "problem", "issue", "fail", "loop", "blackscreen", "stuck", NULL };
	if (has_any(s, logn) && !has_any(s, QL("怎麼設定", "如何設定", "設定自動登入", "自動登入", "記住", "忘記密碼", "改密碼", "換密碼", "背景", "桌布", "壁紙", "圖示", "頭像", "ssh", "sshd", "紀錄", "记录", "歷史", "歷程", "誰登入", "有誰", "登入的人", "入侵", "駭客", "暴力破解")) &&
	    (has_any(s, fixv) || has_any(s, QL("檢查", "检查", "診斷", "诊断", "怎麼辦", "怎么办", "怎麼處理", "check", "diagnose")) || eq_any(s, QL("登入不了", "登入不了了", "不能登入", "無法登入", "登不進去", "登入失敗", "登入畫面一直出現", "登入後黑屏", "登入後黑畫面", "登入後一片黑", "登入後又回到登入畫面", "登入後回到登入畫面", "登入後馬上被登出", "登入後馬上登出", "登入有問題", "登入出問題", "登入出現問題", "登入畫面有問題", "登入怎麼了", "電腦登入不了", "電腦無法登入", "電腦不能登入", "电脑登入不了", "无法登入", "登入迴圈", "登入循環"))) &&
	    has_any(s, logsym)) {
		set_tool(p, "host_doctor", "{\"topic\":\"login\"}");
		return 1;
	}
	/* 診斷＋提方案：修正電腦變慢 */
	static const char *const slowo[] = { "變慢", "变慢", "太慢", "很慢", "好慢", "變卡", "变卡", "太卡", "很卡", "好卡", "卡頓", "卡顿", "慢吞吞", "拖慢", "slow", "lag", NULL };
	if (has_any(s, slowo) && has_any(s, fixv) && !has_any(s, QL("開機", "开机", "網路", "网络", "網頁", "网页", "瀏覽器", "浏览器", "遊戲", "游戏", "上傳", "下載", "手機", "手机", "boot", "browser", "network", "internet")) && !has_any(s, QL("為什麼", "为什么", "怎麼會", "怎么会", "原因", "why"))) {
		set_tool(p, "host_doctor", "{\"topic\":\"slow\"}");
		return 1;
	}
	if (eq_any(s, QL("加速電腦", "電腦加速", "讓電腦變快", "讓電腦快一點", "讓電腦跑快一點", "把電腦變快", "電腦變快", "電腦快一點", "加速我的電腦", "优化电脑", "優化電腦", "電腦優化", "最佳化電腦", "清理並加速電腦", "電腦太卡怎麼辦", "電腦好卡怎麼辦", "電腦變慢怎麼辦", "電腦好慢怎麼辦", "電腦很慢怎麼辦", "电脑变慢怎么办", "电脑好慢怎么办", "電腦卡卡的怎麼辦", "電腦卡頓怎麼辦", "speedupmycomputer", "speedupthecomputer", "makemycomputerfaster", "fixmyslowcomputer", "fixslowcomputer"))) {
		set_tool(p, "host_doctor", "{\"topic\":\"slow\"}");
		return 1;
	}
	return 0;
}

/* 網路探索（pomelo-netscan）：「這個網路有哪些裝置」「找印表機」「192.168.1.20 是什麼設備」「網路有沒有 IP 衝突」「找一個空的 IP」「確認整個網路安全」…
 * 都是整句比對；掃描前小幫手的工具會先跳確認視窗（將掃描你目前的網段）。 */
static int find_ipv4(const char *s, char *ip, char *rest, size_t n)
{
	for (const char *p = s; *p; p++) {
		if (*p < '0' || *p > '9' || (p > s && ((p[-1] >= '0' && p[-1] <= '9') || p[-1] == '.'))) continue;
		int a, b, c, d, k = 0;
		if (sscanf(p, "%d.%d.%d.%d%n", &a, &b, &c, &d, &k) == 4 && a < 256 && b < 256 && c < 256 && d < 256) {
			snprintf(ip, 16, "%d.%d.%d.%d", a, b, c, d);
			snprintf(rest, n, "%.*s%s", (int)(p - s), s, p + k);
			return 1;
		}
	}
	return 0;
}
static int q_netscan(const char *s, QPlan *p)
{
	const char *x = s;
	for (int k = 0; k < 3 && eat_any(&x, QL("請問", "請幫我", "可以幫我", "幫我", "帮我", "請", "请", "小柚", "查一下", "看一下", "查查", "看看", "一下")); k++) {}
	char ip[16], rest[256];
	if (find_ipv4(x, ip, rest, sizeof rest)) {
		if (eq_any(rest, QL("是什麼設備", "是什麼裝置", "是什麼", "是誰", "是甚麼設備", "是什么设备", "是什么", "whatisthis", "是什麼設備呢", "是什麼設備啊", "誰用了", "誰在用", "誰用", "誰佔用了", "誰佔用", "谁用了", "谁在用")) ||
		    eq_any(rest, QL("誰用了", "誰在用", "誰用", "誰佔用了", "誰佔用", "谁用了", "谁在用"))) {
			set_tool(p, "network_scan", "{\"what\":\"device\",\"ip\":\"%s\"}", ip);
			return 1;
		}
		return 0;
	}
	/* 「哪些設備開了 23 埠」 */
	const char *q = strstr(x, "哪些設備開了");
	if (q && strstr(q, "埠")) {
		const char *d = q + strlen("哪些設備開了");
		while (*d == ' ') d++;
		if (*d >= '0' && *d <= '9') {
			int v = atoi(d);
			if (v > 0 && v < 65536) { set_tool(p, "network_scan", "{\"what\":\"port\",\"port\":\"%d\"}", v); return 1; }
		}
	}
	const struct { const char *what; const char *const *say; } t[] = {
		{ "overview", QL("這個網路有哪些裝置", "這個網路有哪些設備", "網路有哪些裝置", "網路有哪些設備", "網路上有哪些裝置", "網路上有哪些設備", "掃描網路", "掃描一下網路", "掃描我的網路", "掃一下網路", "盤點網路", "網路盤點", "這個網路有什麼設備", "这个网络有哪些设备", "扫描网络", "scanthenetwork", "scannetwork", "whatsonmynetwork", "whatdevicesareonmynetwork") },
		{ "printers", QL("找印表機", "找一下印表機", "找網路印表機", "網路上有哪些印表機", "網路上有印表機嗎", "有哪些印表機", "找打印机", "findprinters", "findaprinter") },
		{ "conflicts", QL("網路有沒有IP衝突", "網路有沒有ip衝突", "有沒有IP衝突", "有沒有ip衝突", "有沒有ip重複", "有沒有IP重複", "網路有沒有衝突", "檢查IP衝突", "檢查ip衝突", "網路有沒有ip衝突嗎", "网络有没有ip冲突", "有没有ip冲突", "isthereanipconflict", "anyipconflicts") },
		{ "free_ip", QL("找一個空的IP", "找一個空的ip", "找個空的IP", "找個空的ip", "找一個沒人用的IP", "找一個沒人用的ip", "有沒有空的IP", "有沒有空的ip", "找个空的ip", "findafreeip", "findanunusedip") },
		{ "anomalies", QL("網路上有沒有異常設備", "有沒有異常設備", "有沒有陌生裝置", "有沒有陌生設備", "網路上有沒有陌生裝置", "網路上有沒有陌生設備", "有沒有可疑設備", "网络上有没有异常设备", "有没有陌生设备", "anyunknowndevices", "anysuspiciousdevices") },
		{ "packets", QL("網路有沒有異常封包", "有沒有異常封包", "有沒有人在掃描網路", "有沒有人在掃網路", "有沒有人在掃描", "网络有没有异常封包", "有没有人在扫描网络", "isanyonescanningthenetwork") },
		{ "assess", QL("確認整個網路安全", "確認整個網路的安全", "確認網路安全", "網路安全評估", "整體網路安全評估", "評估網路安全", "检查整个网络安全", "网络安全评估", "networksecurityassessment", "assessnetworksecurity") },
		{ "policy", QL("有沒有設備開了不該開的埠", "有沒有設備開了不該開的port", "有沒有不該開的埠", "埠政策有沒有違規", "有沒有違反埠政策", "有没有设备开了不该开的端口") },
	};
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
		const char *y = x;
		if (!eat_any(&y, t[i].say)) continue;
		eat_any(&y, QL("了", "一下", "吧", "嗎", "吗", "呢", "啊", "呀"));
		if (*y) continue;
		set_tool(p, "network_scan", "{\"what\":\"%s\"}", t[i].what);
		return 1;
	}
	return 0;
}

/* 入侵檢查與登入紀錄（主機醫生）：「有沒有被入侵」「電腦有沒有木馬」「檢查有沒有挖礦程式」「最近有誰登入」「看一下 SSH 登入紀錄」→ 唯讀檢查，不經 AI。
 * 都是整句比對。結果一律附誠實說明（本機檢查無法排除高明的入侵）。 */
static int q_intrusion(const char *s, QPlan *p)
{
	const char *x = s;
	for (int k = 0; k < 3 && eat_any(&x, QL("請問", "請幫我", "可以幫我", "可以帮我", "幫我", "帮我", "請", "请", "小柚", "查一下", "看一下", "檢查一下", "检查一下", "看看", "一下")); k++) {}
	const struct { const char *what; const char *const *say; } t[] = {
		{ "intrusion",
		  QL("有沒有被入侵", "電腦有沒有被入侵", "我的電腦有沒有被入侵", "電腦被入侵了嗎", "我的電腦被入侵了嗎", "電腦有被入侵嗎", "電腦是不是被入侵了", "電腦是不是被駭了", "電腦有被駭嗎", "我被駭了嗎",
		     "電腦有沒有木馬", "電腦有木馬嗎", "有沒有木馬", "有木馬嗎", "電腦有沒有中木馬", "電腦中木馬了嗎", "入侵檢查", "檢查入侵", "檢查有沒有被入侵", "檢查電腦有沒有被入侵", "檢查有沒有木馬", "檢查電腦有沒有木馬",
		     "有没有被入侵", "电脑有没有被入侵", "电脑有没有木马", "电脑有木马吗", "入侵检查", "amihacked", "ismycomputerhacked", "hasmycomputerbeenhacked", "isthereatrojanonmycomputer", "checkforintrusion") },
		{ "miners",
		  QL("檢查有沒有挖礦程式", "有沒有挖礦程式", "電腦有沒有挖礦程式", "電腦有沒有被挖礦", "有沒有被挖礦", "電腦有沒有挖礦病毒", "檢查挖礦程式", "檢查電腦有沒有挖礦程式", "有挖礦程式嗎",
		     "检查有没有挖矿程序", "有没有挖矿程序", "电脑有没有被挖矿", "checkforminers", "checkforcryptominers", "isthereaminerrunning") },
		{ "logins",
		  QL("看一下ssh登入紀錄", "ssh登入紀錄", "看ssh登入紀錄", "ssh登入記錄", "最近有誰登入", "最近誰登入過", "最近有誰登入過", "有誰登入過我的電腦", "誰登入過我的電腦", "登入紀錄", "登入記錄", "誰登入過",
		     "最近有人登入嗎", "最近有人登入我的電腦嗎", "看登入紀錄", "ssh登录记录", "最近有谁登录", "登录记录", "recentlogins", "sshloginhistory", "whologgedin", "whologgedinrecently") },
	};
	/* 整句比對（qnorm 已經去掉結尾的「嗎」「吧」，所以也試「加回嗎」與「去掉了」的版本；eat_any 只取第一個前綴，不適合比整句） */
	char xm[300], xs[300];
	snprintf(xm, sizeof xm, "%s嗎", x);
	snprintf(xs, sizeof xs, "%s", x);
	cut_suffix(xs, QL("了", "一下", "吧", "嗎", "吗", "呢", "啊", "呀"));
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
		if (!eq_any(x, t[i].say) && !eq_any(xm, t[i].say) && !eq_any(xs, t[i].say)) continue;
		set_tool(p, "intrusion_check", "{\"what\":\"%s\"}", t[i].what);
		return 1;
	}
	return 0;
}

static int q_check(const char *s, QPlan *p)
{
	/* 「打開健康檢查」：開系統設定的那一頁，不是馬上檢查 */
	const char *o = s;
	if (eat_any(&o, V_OPEN) && eq_any(o, QL("健康檢查", "健檢", "健康檢查頁", "健康检查", "体检"))) {
		set_tool(p, "open_settings", "{\"page\":\"health_check\"}");
		return 1;
	}
	/* 掃毒：打開病毒掃描頁（掃描要幾分鐘，在那一頁看進度、處理找到的檔案） */
	const char *v = s;
	eat_any(&v, QL("請幫我", "幫我", "帮我", "請", "请"));
	eat_any(&v, QL("做一下", "做", "跑一下", "跑"));
	if (eq_any(v, QL("掃毒", "掃描病毒", "病毒掃描", "掃一下病毒", "檢查病毒", "查毒", "防毒", "扫毒", "扫描病毒", "病毒扫描", "virusscan", "scanforviruses"))) {
		set_tool(p, "open_settings", "{\"page\":\"virus_scan\"}");
		return 1;
	}
	/* 套件清單（SBOM）與已知漏洞：打開那一頁（下載漏洞資料、匯出都在那裡） */
	const char *w = s;
	eat_any(&w, QL("請幫我", "幫我", "帮我", "請", "请"));
	eat_any(&w, V_OPEN);
	if (eq_any(w, QL("套件清單", "SBOM", "sbom", "軟體清單", "套件列表", "软件包清单", "软件包列表", "已知漏洞", "漏洞清單", "CVE", "cve",
	                 "有哪些套件有漏洞", "哪些套件有漏洞", "套件有沒有漏洞", "有沒有已知漏洞", "匯出sbom", "匯出套件清單", "导出sbom", "exportsbom"))) {
		set_tool(p, "open_settings", "{\"page\":\"package_list\"}");
		return 1;
	}
	const char *x = s;
	eat_any(&x, QL("請幫我", "幫我", "帮我", "請", "请", "可以幫我", "可以帮我"));
	eat_any(&x, QL("做一下", "做個", "做", "跑一下", "跑", "進行", "进行"));
	eat_any(&x, QL("我的", "我這台", "這台", "我的", "这台"));
	const struct { const char *cat; const char *const *say; } t[] = {
		{ "security", QL("資安檢查", "安全檢查", "安全性檢查", "資安健檢", "檢查資安", "檢查安全", "檢查電腦安全", "電腦安全嗎", "電腦安不安全",
		                 "電腦安全", "安不安全", "有沒有中毒", "有沒有被入侵", "有沒有駭客", "资安检查", "安全检查", "检查安全", "电脑安全吗", "有没有中毒",
		                 "securitycheck", "securityaudit") },
		{ "network", QL("網路檢查", "檢查網路", "網路怎麼了", "網路有問題", "上不了網", "不能上網", "沒辦法上網", "網路好慢", "網路很慢",
		                "網路斷了", "連不上網路", "网络检查", "检查网络", "网络怎么了", "上不了网", "不能上网", "网络很慢", "networkcheck") },
		{ "updates", QL("檢查更新", "有沒有更新", "系統更新", "軟體更新", "更新檢查", "要不要更新", "检查更新", "有没有更新", "系统更新",
		                "checkupdates") },
		{ "performance", QL("電腦為什麼變慢", "電腦為什麼這麼慢", "電腦變慢了", "電腦好慢", "電腦很慢", "為什麼這麼慢", "為什麼變慢",
		                    "电脑为什么变慢", "电脑好慢", "电脑很慢", "为什么这么慢") },
		{ "stability", QL("開機很慢", "開機好慢", "為什麼開機這麼慢", "系統穩定嗎", "常常當機", "一直當機", "开机很慢", "为什么开机这么慢") },
		{ "services", QL("服務檢查", "檢查服務", "網站打不開", "網站掛了", "伺服器檢查", "服务检查", "网站打不开") },
		{ "hardware", QL("硬體檢查", "檢查硬體", "驅動檢查", "檢查驅動", "硬件检查", "驱动检查") },
		{ "battery", QL("電池健康", "電池還好嗎", "檢查電池", "电池健康", "检查电池") },
		{ "all", QL("健康檢查", "電腦健檢", "健檢", "檢查電腦", "檢查一下電腦", "電腦檢查", "全面檢查", "健康检查", "电脑体检", "体检",
		            "检查电脑", "healthcheck", "checkup",
		            "主機健康檢查", "主機健檢", "主機檢查", "檢查主機", "檢查一下主機", "系統健康檢查", "系統健檢", "系統檢查", "檢查系統", "檢查一下系統",
		            "電腦健康檢查", "檢查這台電腦", "檢查我的電腦", "檢查這台主機", "檢查電腦健康", "檢查電腦狀況", "檢查主機健康", "檢查主機狀況",
		            "檢查系統健康", "電腦有沒有問題", "電腦有問題", "電腦有沒有怎樣", "電腦還好", "電腦還正常", "電腦正常", "電腦怎麼了", "電腦健康",
		            "電腦健不健康", "電腦健康狀況", "電腦健康狀態", "主機有沒有問題", "主機有問題", "主機還好", "主機還正常", "主機正常", "主機怎麼了",
		            "主機健康", "主機健不健康", "主機健康狀況", "主機健康狀態", "系統有沒有問題", "系統有問題", "系統還好", "系統正常", "系統怎麼了",
		            "系統健康", "系統健不健康", "系統健康狀況", "系統健康狀態", "健康狀況", "健康狀態", "體檢", "電腦體檢", "主機體檢", "完整檢查",
		            "全機檢查", "整體檢查", "診斷電腦", "電腦診斷", "系統診斷", "主機診斷", "检查主机", "检查系统", "主机体检", "系统体检",
		            "电脑有没有问题", "电脑怎么了", "systemcheck", "checkmycomputer", "checkthecomputer", "checksystem", "checkthesystem",
		            "runhealthcheck", "runahealthcheck", "diagnose", "diagnostics") },
	};
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
		const char *y = x;
		if (!eat_any(&y, t[i].say)) continue;
		eat_any(&y, QL("一下", "吧", "嗎", "吗", "呢"));
		if (*y) continue;
		set_tool(p, "health_check", "{\"category\":\"%s\"}", t[i].cat);
		return 1;
	}
	/* 「幫這台電腦做個健康檢查」「對主機進行一次完整的健檢」：只有這些字的排列組合（「健康檢查是什麼」交給模型） */
	if (bag(s, QL("健康檢查", "健檢", "體檢", "健康診斷", "健康检查", "体检", "healthcheck", "checkup"),
	        QL("幫", "對", "給", "替", "把", "這台電腦", "我的電腦", "這台主機", "這台", "我的", "電腦", "主機", "系統", "本機", "伺服器", "做個", "做一次",
	           "做一下", "做", "進行", "執行", "跑個", "跑一次", "跑一下", "跑", "來個", "來一次", "來", "一次", "一下", "全面", "完整", "整體", "整個", "的",
	           "開始", "重新", "再", "現在", "馬上", "电脑", "主机", "系统", "run", "do", "a", "system", "full", "start"))) {
		set_tool(p, "health_check", "{\"category\":\"all\"}");
		return 1;
	}
	return 0;
}

/* ---- 開網站 ------------------------------------------------------------- */

static int looks_like_url(const char *s)
{
	if (!strncmp(s, "http://", 7) || !strncmp(s, "https://", 8)) return strlen(s) > 10;
	if (!strchr(s, '.')) return 0;
	/* 「打開 報告.pdf」是檔案不是網址（.md、.sh、.py 也是網域，就不管了） */
	const char *dot = strrchr(s, '.');
	if (eq_any(dot + 1, QL("txt", "pdf", "doc", "docx", "xls", "xlsx", "ppt", "pptx", "odt", "ods", "odp", "csv", "log", "jpg", "jpeg", "png", "gif",
	                       "webp", "heic", "mp3", "mp4", "mkv", "avi", "wav", "flac", "zip", "rar", "7z", "deb", "rpm", "iso")))
		return 0;
	for (const char *c = s; *c; c++) if (!isalnum((unsigned char)*c) && !strchr(".-/_?=&%#:~+", *c)) return 0;
	const char *end = s + strcspn(s, "/?#:"), *last = end;   /* 頂級網域：至少兩個英文字母 */
	while (last > s && last[-1] != '.') last--;
	if (last == s || end - last < 2) return 0;
	for (const char *c = last; c < end; c++) if (!isalpha((unsigned char)*c)) return 0;
	return 1;
}

/* 常用網站（也是語音輸入校正用的詞） */
static const struct { const char *const *names; const char *url; } sites[] = {
	{ QL("yahoo", "雅虎", "yahoo奇摩", "奇摩"), "https://tw.yahoo.com" },
	{ QL("google", "谷歌", "估狗"), "https://www.google.com" },
	{ QL("youtube", "yt", "油管"), "https://www.youtube.com" },
	{ QL("facebook", "fb", "臉書", "脸书"), "https://www.facebook.com" },
	{ QL("instagram", "ig"), "https://www.instagram.com" },
	{ QL("ptt", "批踢踢"), "https://www.ptt.cc/bbs/" },
	{ QL("dcard"), "https://www.dcard.tw" },
	{ QL("蝦皮", "shopee", "虾皮"), "https://shopee.tw" },
	{ QL("momo", "momo購物"), "https://www.momoshop.com.tw" },
	{ QL("pchome", "pchome24h"), "https://24h.pchome.com.tw" },
	{ QL("博客來"), "https://www.books.com.tw" },
	{ QL("露天", "露天拍賣"), "https://www.ruten.com.tw" },
	{ QL("維基百科", "维基百科", "wikipedia", "wiki"), "https://zh.wikipedia.org" },
	{ QL("gmail"), "https://mail.google.com" },
	{ QL("google地圖", "googlemaps", "谷歌地图"), "https://www.google.com/maps" },
	{ QL("google翻譯", "googletranslate", "谷歌翻译"), "https://translate.google.com" },
	{ QL("netflix", "網飛"), "https://www.netflix.com" },
	{ QL("twitter", "推特"), "https://x.com" },
	{ QL("threads"), "https://www.threads.net" },
	{ QL("github"), "https://github.com" },
	{ QL("chatgpt"), "https://chatgpt.com" },
	{ QL("claude"), "https://claude.ai" },
	{ QL("104", "104人力銀行"), "https://www.104.com.tw" },
	{ QL("巴哈", "巴哈姆特"), "https://www.gamer.com.tw" },
	{ QL("中央氣象署", "氣象署", "氣象局", "中央氣象局", "氣象"), "https://www.cwa.gov.tw" },
	{ QL("聯合新聞網", "udn"), "https://udn.com" },
	{ QL("自由時報"), "https://www.ltn.com.tw" },
	{ QL("中央社"), "https://www.cna.com.tw" },
	{ QL("公視新聞", "公視"), "https://news.pts.org.tw" },
	{ QL("bilibili", "b站"), "https://www.bilibili.com" },
	{ QL("百度"), "https://www.baidu.com" },
	{ QL("amazon", "亞馬遜", "亚马逊"), "https://www.amazon.com" },
};

static const char *site_url(const char *name)
{
	for (unsigned i = 0; i < LEN(sites); i++) if (eq_any(name, sites[i].names)) return sites[i].url;
	return NULL;
}

static PmApp *default_browser(void)
{
	char out[256] = "";
	if (pm_default_app("x-scheme-handler/https", out, sizeof out)) {   /* 不用 xdg-settings（xdg-utils） */
		PmApp *b = pm_app_by_id(out);
		if (b) return b;
	}
	int n;
	PmApp *v = pm_apps(&n);
	for (int i = 0; i < n; i++)
		if (!v[i].hidden && v[i].categories && strstr(v[i].categories, "WebBrowser")) return &v[i];
	return NULL;
}

static const char *const *BROWSER = QL("網頁瀏覽器", "瀏覽器", "遊覽器", "浏览器", "网页浏览器", "游览器", "browser");   /* 「遊覽器」是常見的錯字 */

static int q_url(const char *s, QPlan *p)
{
	const char *x = s;
	int verb = eat_any(&x, V_OPEN), browser = 0;
	if (eat_any(&x, BROWSER)) {
		browser = 1;
		eat_any(&x, QL("並且", "並", "然後", "然后", "並且", "并且", "并", "再", "後", "后", "and", "then"));
	}
	if (eat_any(&x, QL("連線到", "連到", "連上", "連去", "前往", "進入", "瀏覽", "打開", "開啟", "连到", "连上", "前往", "进入", "浏览",
	                   "打开", "开启", "goto", "visit", "open", "去", "到", "上", "看", "開", "开")))
		verb = 1;
	if (!verb && !browser) return 0;
	char site[600];
	snprintf(site, sizeof site, "%s", x);
	cut_suffix(site, QL("的網站", "的網頁", "的首頁", "網站", "網頁", "首頁", "官網", "网站", "网页", "首页", "官网", "website", "homepage", "site"));
	if (!site[0]) {
		if (!browser) return 0;
		PmApp *b = default_browser();   /* 只說「開瀏覽器」 */
		if (!b) return 0;
		set_tool(p, "open_app", "{\"name\":%s}", jq(b->name));
		return 1;
	}
	const char *url = site_url(site);
	if (!url && looks_like_url(site)) url = site;
	if (!url) return 0;
	set_tool(p, "open_url", "{\"url\":%s}", jq(url));
	return 1;
}

/* ---- 開程式（名稱要完全對得上） ------------------------------------------ */

/* 程式的別名（也是語音輸入校正同音字用的詞）；簡體的說法轉成繁體後（文本编辑器→文本編輯器）也要認得 */
static const struct { const char *alias, *id; } app_alias[] = {
	{ "終端機", "pomelo-terminal" }, { "終端", "pomelo-terminal" }, { "命令列", "pomelo-terminal" }, { "终端", "pomelo-terminal" },
	{ "终端机", "pomelo-terminal" }, { "terminal", "pomelo-terminal" },
	{ "容器叢集", "pomelo-cluster" }, { "叢集", "pomelo-cluster" }, { "容器集群", "pomelo-cluster" }, { "集群", "pomelo-cluster" },
	{ "k8s", "pomelo-cluster" }, { "kubernetes", "pomelo-cluster" }, { "k3s", "pomelo-cluster" },
	{ "檔案", "pomelo-files" }, { "檔案管理員", "pomelo-files" }, { "檔案總管", "pomelo-files" }, { "文件管理器", "pomelo-files" },
	{ "files", "pomelo-files" },
	{ "設定", "pomelo-system" }, { "系統設定", "pomelo-system" }, { "设置", "pomelo-system" }, { "settings", "pomelo-system" },
	{ "文字編輯器", "pomelo-edit" }, { "記事本", "pomelo-edit" }, { "編輯器", "pomelo-edit" }, { "文本编辑器", "pomelo-edit" },
	{ "记事本", "pomelo-edit" },
	{ "軟體中心", "pomelo-software" }, { "應用程式商店", "pomelo-software" }, { "软件中心", "pomelo-software" },
	{ "活動監視器", "pomelo-monitor" }, { "工作管理員", "pomelo-monitor" }, { "任務管理器", "pomelo-monitor" },
	{ "任务管理器", "pomelo-monitor" },
	{ "截圖", "pomelo-screenshot" }, { "螢幕截圖", "pomelo-screenshot" }, { "截图", "pomelo-screenshot" },
	{ "啟動器", "pomelo-launcher" }, { "启动器", "pomelo-launcher" },
	{ "計算機", "pomelo-calc" }, { "計算器", "pomelo-calc" }, { "小算盤", "pomelo-calc" }, { "计算器", "pomelo-calc" },
	{ "计算机", "pomelo-calc" }, { "calculator", "pomelo-calc" },
	{ "看圖", "pomelo-viewer" }, { "看圖程式", "pomelo-viewer" }, { "圖片檢視器", "pomelo-viewer" }, { "看图", "pomelo-viewer" },
	{ "图片查看器", "pomelo-viewer" },
	{ "播放器", "pomelo-player" }, { "影音播放器", "pomelo-player" }, { "音樂播放器", "pomelo-player" }, { "影片播放器", "pomelo-player" },
	{ "音乐播放器", "pomelo-player" }, { "视频播放器", "pomelo-player" }, { "musicplayer", "pomelo-player" },
	{ "pdf閱讀器", "pomelo-pdf" }, { "pdf", "pomelo-pdf" }, { "pdf檢視器", "pomelo-pdf" }, { "pdf阅读器", "pomelo-pdf" }, { "pdfreader", "pomelo-pdf" },
	{ "設置", "pomelo-system" }, { "系統設置", "pomelo-system" }, { "文本編輯器", "pomelo-edit" }, { "軟件中心", "pomelo-software" },
	{ "任務管理器", "pomelo-monitor" }, { "圖片查看器", "pomelo-viewer" }, { "視頻播放器", "pomelo-player" },
	{ "繪圖", "pomelo-paint" }, { "畫圖", "pomelo-paint" }, { "小畫家", "pomelo-paint" }, { "畫畫", "pomelo-paint" },
	{ "繪圖程式", "pomelo-paint" }, { "画图", "pomelo-paint" }, { "绘图", "pomelo-paint" }, { "画画", "pomelo-paint" },
	{ "paint", "pomelo-paint" },
};

static PmApp *strict_app(const char *name)
{
	char want[256], f[256];
	squash(name, want, sizeof want);
	if (!want[0]) return NULL;
	if (eq_any(want, BROWSER)) return default_browser();
	for (unsigned i = 0; i < LEN(app_alias); i++)
		if (!strcmp(want, app_alias[i].alias)) { PmApp *a = pm_app_by_id(app_alias[i].id); if (a) return a; }
	int n;
	PmApp *v = pm_apps(&n), *byname = NULL, *other = NULL;
	int nother = 0;
	for (int i = 0; i < n; i++) {
		if (v[i].hidden) continue;
		const char *names[] = { v[i].name, v[i].name_en };
		for (int k = 0; k < 2; k++)
			if (names[k]) { squash(names[k], f, sizeof f); if (!strcmp(f, want) && !byname) byname = &v[i]; }
		const char *more[] = { v[i].generic, v[i].id };
		for (int k = 0; k < 2; k++)
			if (more[k]) { squash(more[k], f, sizeof f); if (!strcmp(f, want) && other != &v[i]) { other = &v[i]; nother++; } }
	}
	if (byname) return byname;
	return nother == 1 ? other : NULL;   /* 通稱（例如「網頁瀏覽器」）對到好幾個程式：不猜 */
}

static int lev(const char *a, const char *b)   /* 編輯距離（短字串） */
{
	int la = (int)strlen(a), lb = (int)strlen(b), d[40];
	if (la > 38 || lb > 38) return 99;
	for (int j = 0; j <= lb; j++) d[j] = j;
	for (int i = 1; i <= la; i++) {
		int prev = d[0];
		d[0] = i;
		for (int j = 1; j <= lb; j++) {
			int t = d[j], c = prev + (a[i - 1] != b[j - 1]);
			if (d[j] + 1 < c) c = d[j] + 1;
			if (d[j - 1] + 1 < c) c = d[j - 1] + 1;
			d[j] = c;
			prev = t;
		}
	}
	return d[lb];
}

/* 語音輸入的英文：聽成拼錯的程式、網站名稱（「fifox」「fi fox」→「Firefox」、「youtu」→「youtube」）。
 * 連續一到三個英文字跟名稱比（不分大小寫、不管空白），拼字只差一點點、而且只像其中一個名稱才換 */
static void latin_fix(char *s, size_t n, const char *const *names, int nn)
{
	char out[2048];
	size_t o = 0;
	const char *p = s;
	while (*p && o + 1 < sizeof out) {
		if (!isalpha((unsigned char)*p)) { out[o++] = *p++; continue; }
		/* 一串英文字：最多看三個字 */
		const char *wb[3], *we[3];
		int nwd = 0;
		const char *q = p;
		while (nwd < 3 && isalpha((unsigned char)*q)) {
			wb[nwd] = q;
			while (isalnum((unsigned char)*q)) q++;
			we[nwd++] = q;
			if (*q == ' ' && isalpha((unsigned char)q[1])) q++; else break;
		}
		int best_w = 0, best_d = 99, best_i = -1, tie = 0;
		for (int k = nwd; k >= 1; k--) {
			char cand[64];
			size_t cl = 0;
			for (const char *c = wb[0]; c < we[k - 1] && cl + 1 < sizeof cand; c++) if (isalnum((unsigned char)*c)) cand[cl++] = (char)tolower((unsigned char)*c);
			cand[cl] = 0;
			if (cl < 3) continue;
			for (int i = 0; i < nn; i++) {
				char nm[64];
				size_t ml = 0, ascii = 1;
				for (const char *c = names[i]; *c && ml + 1 < sizeof nm; c++) {
					if ((unsigned char)*c >= 0x80) { ascii = 0; break; }
					if (isalnum((unsigned char)*c)) nm[ml++] = (char)tolower((unsigned char)*c);
				}
				nm[ml] = 0;
				if (!ascii || ml < 4) continue;
				int d = lev(cand, nm), lim = ml <= 5 ? 0 : ml <= 9 ? 2 : 3;   /* 短的名稱要拼對（只合併被空白拆開的） */
				if (d > lim) continue;
				if (d < best_d || (d == best_d && k > best_w)) { best_d = d; best_i = i; best_w = k; tie = 0; }
				else if (d == best_d && k == best_w && strcasecmp(names[i], names[best_i])) tie = 1;
			}
		}
		/* 拼字一樣、也沒有被空白拆開：原樣保留 */
		if (best_i >= 0 && !tie && (best_d > 0 || best_w > 1)) {
			size_t l = strlen(names[best_i]);
			if (o + l + 1 < sizeof out) { memcpy(out + o, names[best_i], l); o += l; }
			p = we[best_w - 1];
		} else {
			size_t l = (size_t)(we[0] - p);
			if (o + l + 1 < sizeof out) { memcpy(out + o, p, l); o += l; }
			p = we[0];
		}
	}
	out[o] = 0;
	snprintf(s, n, "%s", out);
}

/* 語音輸入：聽成同音別字的程式名稱、指令詞、常用資料夾裡的檔名改回來（「打開中斷劑」→「打開終端機」、
 * 「在代班最後面加上…」→「在待辦最後面加上…」）。比對的是讀音，所以只收兩個字以上的中文詞 */
static void voice_fix(char *s, size_t n)
{
	static const char *const extra[] = { "打開", "開啟", "關閉", "關掉", "切換", "小柚", "深色模式", "淺色模式", "勿擾模式", "螢幕截圖", "鎖定螢幕", "取消靜音", "記憶體",
		"資料夾", "下載資料夾", "文件資料夾", "垃圾桶", "瀏覽器", "網頁瀏覽器", "上一首", "下一首", "浅色模式", "勿扰模式", "屏幕截图", "浏览器",
		"健康檢查", "重新開機", "安裝", "移除", "解除安裝", "登出", "關機", "記憶體", "等於多少" };
	static char names[200][64];
	const char *w[700];
	int nw = 0, nn = 0;
	for (unsigned i = 0; i < LEN(app_alias); i++) w[nw++] = app_alias[i].alias;
	for (unsigned i = 0; i < LEN(extra); i++) w[nw++] = extra[i];
	for (unsigned i = 0; i < LEN(sites); i++)
		for (int k = 0; sites[i].names[k] && nw < 300; k++) w[nw++] = sites[i].names[k];
	int na;
	PmApp *v = pm_apps(&na);
	for (int i = 0; i < na && nw + 2 < 500; i++) {
		if (v[i].hidden) continue;
		if (v[i].name) w[nw++] = v[i].name;
		if (v[i].generic) w[nw++] = v[i].generic;
	}
	static const char *const dirs[] = { "DOCUMENTS", "DESKTOP", "DOWNLOAD" };
	for (unsigned d = 0; d < LEN(dirs); d++) {
		char dir[PATH_MAX];
		if (!user_dir(dirs[d], dir, sizeof dir)) continue;
		DIR *dp = opendir(dir);
		for (struct dirent *e; dp && (e = readdir(dp)) && nn < (int)LEN(names);) {
			if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof names[0]) continue;
			snprintf(names[nn], sizeof names[0], "%s", e->d_name);
			char *dot = strrchr(names[nn], '.');
			if (dot && dot != names[nn]) *dot = 0;
			if (nw < (int)LEN(w)) w[nw++] = names[nn++];
		}
		if (dp) closedir(dp);
	}
	zh_fix_sound(s, n, w, nw);
	latin_fix(s, n, w, nw);
}

static int q_app(const char *s, QPlan *p)
{
	const char *x = s;
	char name[256];
	if (eat_any(&x, V_OPEN) || eat_any(&x, QL("叫出", "跑", "run", "使用", "用"))) {
		eat_any(&x, QL("一下", "一個", "個", "一个", "个", "the"));   /* 「開一下終端機」「開個終端機」 */
		snprintf(name, sizeof name, "%s", x);
		cut_suffix(name, QL("出來", "給我", "给我"));
	} else {
		/* 「把終端機打開」「終端機開起來」「計算機叫出來」 */
		eat_any(&x, QL("把", "將", "将"));
		snprintf(name, sizeof name, "%s", x);
		if (!cut_suffix(name, QL("打開來", "打開", "開啟", "開起來", "開出來", "叫出來", "啟動", "打开", "开启", "启动"))) return 0;
	}
	cut_suffix(name, QL("應用程式", "程式", "程序", "應用", "视窗", "視窗", "app"));
	PmApp *a = strict_app(name);
	if (!a) return 0;
	set_tool(p, "open_app", "{\"name\":%s}", jq(a->name));
	return 1;
}

/* ---- 關閉、縮小、切換到某個程式的視窗（「關閉終端機」「把瀏覽器關掉」「切換到 Firefox」） ---- */

static int q_window(const char *s, QPlan *p)
{
	const char *x = s;
	int act = -1;   /* 0 關閉、1 縮到最小、2 切換過去 */
	eat_any(&x, QL("可不可以", "能不能", "可以", "你可以", "能"));
	eat_any(&x, QL("把", "將", "将"));
	/* 「隱藏」「縮小」放在前面容易是別的意思（隱藏檔案、縮小檔案），只認放在後面的說法 */
	if (eat_any(&x, QL("關閉", "關掉", "關上", "結束", "退出", "離開", "关闭", "关掉", "结束", "离开", "close", "quit", "exit", "關", "关"))) act = 0;
	else if (eat_any(&x, QL("縮到最小", "最小化", "缩到最小", "minimize"))) act = 1;
	else if (eat_any(&x, QL("切換到", "切換至", "切到", "換到", "跳到", "回到", "切回", "切换到", "换到", "switchto"))) act = 2;
	char name[256];
	snprintf(name, sizeof name, "%s", x);
	if (act < 0) {
		if (cut_suffix(name, QL("關起來", "關掉", "關閉", "關上", "關了", "关起来", "关掉", "关闭", "关了"))) act = 0;
		else if (cut_suffix(name, QL("縮到最小", "最小化", "縮小", "藏起來", "收起來", "缩到最小", "缩小", "藏起来"))) act = 1;
		else return 0;
	}
	cut_suffix(name, QL("的視窗", "視窗", "的窗口", "窗口", "應用程式", "程式", "程序", "app", "window", "windows"));
	for (const char *const *w = QL("所有的", "全部的", "所有", "全部", "all"); *w; w++) {
		size_t l = strlen(*w);
		if (!strncmp(name, *w, l) && name[l]) { memmove(name, name + l, strlen(name + l) + 1); break; }
	}
	PmApp *a = strict_app(name);
	if (!a) return 0;
	set_tool(p, act == 0 ? "close_window" : act == 1 ? "minimize_window" : "switch_to_window", "{\"name\":%s}", jq(a->name));
	return 1;
}

/* ---- 開「文件」「下載」…裡的檔案 ------------------------------------------ */

static int user_dir(const char *key, char *out, size_t n)
{
	static const struct { const char *key, *dflt; } fb[] = {
		{ "DOCUMENTS", "Documents" }, { "DOWNLOAD", "Downloads" }, { "DESKTOP", "Desktop" },
		{ "PICTURES", "Pictures" }, { "VIDEOS", "Videos" }, { "MUSIC", "Music" },
	};
	const char *home = getenv("HOME");
	char cfg[PATH_MAX], line[PATH_MAX + 64];
	const char *x = getenv("XDG_CONFIG_HOME");
	snprintf(cfg, sizeof cfg, "%s/user-dirs.dirs", x && *x ? x : "");
	if (!(x && *x)) snprintf(cfg, sizeof cfg, "%s/.config/user-dirs.dirs", home ? home : "");
	out[0] = 0;
	FILE *f = fopen(cfg, "r");
	char want[64];
	snprintf(want, sizeof want, "XDG_%s_DIR=\"", key);
	while (f && fgets(line, sizeof line, f)) {
		if (strncmp(line, want, strlen(want))) continue;
		char *v = line + strlen(want), *q = strchr(v, '"');
		if (q) *q = 0;
		if (!strncmp(v, "$HOME", 5)) snprintf(out, n, "%s%s", home ? home : "", v + 5);
		else snprintf(out, n, "%s", v);
	}
	if (f) fclose(f);
	if (!out[0])
		for (unsigned i = 0; i < LEN(fb); i++) if (!strcmp(fb[i].key, key)) snprintf(out, n, "%s/%s", home ? home : "", fb[i].dflt);
	struct stat st;
	return out[0] && !stat(out, &st) && S_ISDIR(st.st_mode) && (!home || strcmp(out, home));
}

typedef struct { char path[PATH_MAX]; time_t mt; int exact, text; } QHit;
static QHit qhits[64];
static int nqhits, qscanned;

/* exact_files：只要檔名（去不去掉副檔名都可以）完全一樣的一般檔案；否則檔名包含 want 的都算 */
static void qsearch(const char *dir, const char *want, int depth, int exact_files)
{
	if (depth > 6 || qscanned > 20000 || nqhits >= (int)LEN(qhits)) return;
	DIR *d = opendir(dir);
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d)) && nqhits < (int)LEN(qhits)) {
		if (e->d_name[0] == '.') continue;   /* 隱藏檔不碰 */
		qscanned++;
		char path[PATH_MAX], nm[512];
		snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
		struct stat st;
		if (lstat(path, &st)) continue;
		squash(e->d_name, nm, sizeof nm);
		char stem[512];
		snprintf(stem, sizeof stem, "%s", nm);
		char *dot = strrchr(stem, '.');
		if (dot && dot != stem) *dot = 0;
		int exact = !strcmp(stem, want) || !strcmp(nm, want);
		if (exact_files ? S_ISREG(st.st_mode) && exact : strstr(nm, want) != NULL) {
			QHit *h = &qhits[nqhits++];
			snprintf(h->path, sizeof h->path, "%s", path);
			h->mt = st.st_mtime;
			h->exact = exact;
		}
		if (S_ISDIR(st.st_mode)) qsearch(path, want, depth + 1, exact_files);   /* lstat：不跟著捷徑走，不會繞圈 */
	}
	closedir(d);
}

static int cmp_hit(const void *a, const void *b)
{
	const QHit *x = a, *y = b;
	if (x->exact != y->exact) return y->exact - x->exact;
	return x->mt < y->mt ? 1 : x->mt > y->mt ? -1 : 0;
}

static int q_file(const char *s, QPlan *p)
{
	const struct { const char *const *w; const char *key; } folders[] = {
		{ QL("我的文件", "文件", "文檔", "文档", "documents"), "DOCUMENTS" },
		{ QL("下載", "下载", "downloads", "download"), "DOWNLOAD" },
		{ QL("桌面", "desktop"), "DESKTOP" },
		{ QL("圖片", "照片", "相片", "图片", "pictures", "photos"), "PICTURES" },
		{ QL("影片", "視訊", "视频", "videos"), "VIDEOS" },
		{ QL("音樂", "音乐", "music"), "MUSIC" },
	};
	const char *x = s;
	if (!eat_any(&x, V_OPEN)) return 0;
	eat_any(&x, QL("我的", "在"));
	const char *key = NULL, *word = NULL;
	int zh_cn = !strncmp(pm_lang(), "zh_CN", 5);   /* 簡體中文的「文件」是檔案，不是「文件」資料夾 */
	for (unsigned i = 0; i < LEN(folders) && !key; i++)
		for (const char *const *w = folders[i].w; *w; w++) {
			if (zh_cn && !strcmp(*w, "文件")) continue;
			if (eat(&x, *w)) { key = folders[i].key; word = *w; break; }
		}
	if (!key) return 0;
	eat_any(&x, QL("資料夾", "文件夾", "文件夹", "目錄", "目录", "folder"));
	eat_any(&x, QL("裡面的", "裡的", "中的", "內的", "上的", "里面的", "里的", "裡面", "里面", "裡", "中", "內", "里", "上", "的"));
	char name[256];
	snprintf(name, sizeof name, "%s", x);
	cut_suffix(name, QL("這個檔案", "這份檔案", "那個檔案", "那份檔案", "的檔案", "這份", "那份", "檔案", "这个文件", "file"));
	char dir[PATH_MAX];
	if (!user_dir(key, dir, sizeof dir)) return 0;
	if (!name[0]) { set_tool(p, "open_file", "{\"path\":%s}", jq(dir)); return 1; }   /* 「打開下載」：開資料夾 */
	char want[256];
	squash(name, want, sizeof want);
	nqhits = qscanned = 0;
	qsearch(dir, want, 0, 0);
	if (!nqhits) return 0;   /* 找不到：交給模型，它會在整個家目錄找 */
	qsort(qhits, nqhits, sizeof *qhits, cmp_hit);
	if (nqhits == 1 || (qhits[0].exact && !qhits[1].exact)) {
		set_tool(p, "open_file", "{\"path\":%s}", jq(qhits[0].path));
		return 1;
	}
	int show = nqhits < 5 ? nqhits : 5;
	size_t o = (size_t)snprintf(p->reply, sizeof p->reply, _("在「%s」找到 %d 個符合「%s」的檔案，要開哪一個？（點一下，或說「第 2 個」）"),
	                            word, nqhits, name);
	size_t dl = strlen(dir);
	for (int i = 0; i < show && o < sizeof p->reply; i++) {
		char when[32];
		strftime(when, sizeof when, "%-m/%-d %H:%M", localtime(&qhits[i].mt));
		const char *rel = qhits[i].path + dl + (qhits[i].path[dl] == '/');
		o += (size_t)snprintf(p->reply + o, sizeof p->reply - o, "\n%d. %s（%s）", i + 1, rel, when);
		snprintf(p->files[i], sizeof p->files[i], "%s", qhits[i].path);
	}
	if (nqhits > show && o < sizeof p->reply)
		snprintf(p->reply + o, sizeof p->reply - o, _("\n（還有 %d 個，可以說得更清楚一點）"), nqhits - show);
	p->nfiles = show;
	p->kind = Q_LIST;
	return 1;
}

/* ---- 在文字檔最後面加字 ------------------------------------------------- */

/* 「這個檔案」：文字編輯器裡目前的檔案，或小柚剛打開的檔案 */
static const char *const *THIS_FILE = QL("這個檔案", "這份檔案", "這個文件", "這份文件", "這個文字檔", "目前的檔案", "目前的文件", "現在的檔案",
	"現在這個檔案", "剛剛的檔案", "剛才的檔案", "剛剛那個檔案", "剛才那個檔案", "剛剛打開的檔案", "剛剛那個", "剛才那個", "這個", "這份", "它",
	"檔案", "文件", "文字檔", "这个文件", "这份文件", "当前文件", "刚才的文件", "这个", "thisfile", "it");

static int name_is(const char *path, const char *want)
{
	const char *b = strrchr(path, '/');
	char nm[512];
	squash(b ? b + 1 : path, nm, sizeof nm);
	if (!strcmp(nm, want)) return 1;
	char *dot = strrchr(nm, '.');
	if (!dot || dot == nm) return 0;
	*dot = 0;
	return !strcmp(nm, want);
}

static int looks_text(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) return 0;
	char b[4096];
	ssize_t n = read(fd, b, sizeof b);
	close(fd);
	return n >= 0 && !memchr(b, 0, (size_t)n);
}

static void trim_sp(char *s)
{
	size_t n = strlen(s), i = 0;
	while (s[i] == ' ' || s[i] == '\t' || !strncmp(s + i, "　", 3)) i += s[i] == ' ' || s[i] == '\t' ? 1 : 3;
	memmove(s, s + i, n - i + 1);
	for (n = strlen(s); n;) {
		if (s[n - 1] == ' ' || s[n - 1] == '\t') s[--n] = 0;
		else if (n >= 3 && !strcmp(s + n - 3, "　")) s[n -= 3] = 0;
		else break;
	}
}

/* 開頭是引號：只留引號裡面的字（「買牛奶」、"buy milk"） */
static const char *const qopen[] = { "「", "『", "“", "\"", "'", "‘", "《", NULL };
static const char *const qclose[] = { "」", "』", "”", "\"", "'", "’", "》", NULL };
static int quote_at(const char *s)
{
	for (int i = 0; qopen[i]; i++) if (!strncmp(s, qopen[i], strlen(qopen[i]))) return i;
	return -1;
}
static const char *quote_end(const char *s)   /* s 在開頭的引號上：回傳結尾引號的位置 */
{
	int q = quote_at(s);
	return q < 0 ? NULL : strstr(s + strlen(qopen[q]), qclose[q]);
}
static void unquote(char *s)
{
	int q = quote_at(s);
	const char *e = quote_end(s);
	if (q < 0 || !e) return;
	size_t ol = strlen(qopen[q]);
	size_t n = (size_t)(e - s) - ol;
	memmove(s, s + ol, n);
	s[n] = 0;
}

/* 找要修改的文字檔：完整路徑、檔名（編輯器開著的、小柚剛開的、文件／桌面／下載、整個家目錄），或「這個檔案」。
 * 回傳找到幾個（cand 最多放 max 個）；0 = 找不到，原因寫在 err */
static int find_text_file(const char *name, char cand[][PATH_MAX], int max, char *err, size_t en)
{
	char nm[512], want[512];
	snprintf(nm, sizeof nm, "%s", name ? name : "");
	trim_sp(nm);
	unquote(nm);
	squash(nm, want, sizeof want);
	EdDoc ed[64];
	int ne = editor_docs(ed, 64);
	if (!want[0] || eq_any(want, THIS_FILE)) {
		int pick = -1;
		for (int i = 0; i < ne && pick < 0; i++) if (ed[i].active && ed[i].win_active) pick = i;
		for (int i = 0; i < ne && pick < 0; i++) if (ed[i].active) pick = i;
		if (pick >= 0) { snprintf(cand[0], PATH_MAX, "%s", ed[pick].path); return 1; }
		if (last_opened[0]) { snprintf(cand[0], PATH_MAX, "%s", last_opened); return 1; }
		snprintf(err, en, "找不到要改的檔案：文字編輯器裡沒有開著檔案，請說檔名（例如「在 待辦.txt 最後面加上 買牛奶」）");
		return 0;
	}
	struct stat st;
	if (strchr(nm, '/') || nm[0] == '~') {
		char path[PATH_MAX];
		if (!safe_path(nm, path, sizeof path) || stat(path, &st) || !S_ISREG(st.st_mode)) { snprintf(err, en, "找不到這個檔案：%s", nm); return 0; }
		snprintf(cand[0], PATH_MAX, "%s", path);
		return 1;
	}
	int k = 0;
	for (int i = 0; i < ne; i++) {
		if (!name_is(ed[i].path, want)) continue;
		int dup = 0;
		for (int j = 0; j < k && j < max; j++) dup |= !strcmp(cand[j], ed[i].path);
		if (dup) continue;
		if (k < max) snprintf(cand[k], PATH_MAX, "%s", ed[i].path);
		k++;
	}
	if (k) return k;
	if (last_opened[0] && name_is(last_opened, want)) { snprintf(cand[0], PATH_MAX, "%s", last_opened); return 1; }
	nqhits = 0;
	static const char *const keys[] = { "DOCUMENTS", "DESKTOP", "DOWNLOAD" };
	char dir[PATH_MAX];
	for (unsigned i = 0; i < LEN(keys); i++) if (user_dir(keys[i], dir, sizeof dir)) { qscanned = 0; qsearch(dir, want, 0, 1); }
	if (!nqhits && getenv("HOME")) { qscanned = 0; qsearch(getenv("HOME"), want, 0, 1); }
	if (!nqhits) { snprintf(err, en, "找不到叫「%s」的檔案", nm); return 0; }
	/* 「報告」同時有 報告.txt 與 報告.docx：只留文字檔 */
	int ntext = 0;
	for (int i = 0; i < nqhits; i++) ntext += qhits[i].text = looks_text(qhits[i].path);
	if (ntext) {
		int o = 0;
		for (int i = 0; i < nqhits; i++) if (qhits[i].text) qhits[o++] = qhits[i];
		nqhits = o;
	}
	qsort(qhits, nqhits, sizeof *qhits, cmp_hit);
	for (int i = 0; i < nqhits && i < max; i++) snprintf(cand[i], PATH_MAX, "%s", qhits[i].path);
	return nqhits;
}

/* 原句（不能用整理過的：要加的文字得保留空白、大小寫與標點） */
static const char *raw_sp(const char *s)
{
	for (;;) {
		if (*s == ' ' || *s == '\t' || *s == ',' || *s == ':') { s++; continue; }
		int skip = 0;
		for (const char *const *w = QL("　", "，", "：", "、"); *w && !skip; w++)
			if (!strncmp(s, *w, strlen(*w))) { s += strlen(*w); skip = 1; }
		if (!skip) return s;
	}
}

static int reat_any(const char **p, const char *const *ws)
{
	for (; *ws; ws++) if (!strncasecmp(*p, *ws, strlen(*ws))) { *p += strlen(*ws); return 1; }
	return 0;
}

static void raw_prefix(const char *in, char *out, size_t n)
{
	const char *x = raw_sp(in);
	while (reat_any(&x, QL("小柚", "pomi", "嘿", "欸", "哈囉", "可不可以幫我", "能不能幫我", "可以幫我", "能幫我", "麻煩你", "麻煩", "請你", "請幫我",
	                       "請", "幫我", "幫忙", "替我", "我想要", "我要", "我想", "可以帮我", "麻烦你", "麻烦", "请你", "请帮我", "请", "帮我",
	                       "please", "can you", "could you")))
		x = raw_sp(x);
	snprintf(out, n, "%s", x);
	trim_sp(out);
}

static const char *const *POS = QL("的最後面", "的最後", "的最下面", "的最底下", "的最底部", "的最尾端", "的底下", "的下面", "的後面", "的結尾",
	"的末尾", "的尾巴", "最後面", "最後", "最下面", "最底下", "最底部", "最尾端", "底下", "下面", "後面", "結尾", "末尾", "尾巴", "的最后面",
	"的最后", "的后面", "的结尾", "最后面", "最后", "后面", "结尾", "底部");
static const char *const *V_ADD = QL("加上", "加入", "增加", "新增", "補上", "補充", "寫上", "寫入", "寫下", "記下", "記上", "填上", "添加", "附加", "附上",
	"打上", "多加", "加一行", "加一句", "加一段", "加一項", "寫一行", "补上", "补充", "写上", "写入", "写下", "记下", "加", "寫", "写");
static const char *const *V_ADD_TO = QL("加到", "加在", "加進", "加入到", "寫到", "寫在", "寫進", "寫入", "記在", "記到", "記進", "附加到", "新增到",
	"添加到", "補到", "貼到", "加至", "写到", "写在", "写进", "记在", "记到", "加进", "添加到");

/* 動詞後面要加的文字：去掉「一行」「這段話：」之類的字，有引號就只拿引號裡的 */
static void take_text(const char *x, char *out, size_t n)
{
	x = raw_sp(x);
	for (const char *const *w = QL("以下的文字", "以下文字", "以下內容", "下面的文字", "下面這段話", "下面這段", "這段文字", "這段話", "這句話", "這行字",
	                                "這些字", "一行文字", "一行字", "一段文字", "一段話", "一句話", "一行", "一段", "一句", "文字", "內容", "字", "以下内容",
	                                "这段话", "这句话", "内容"); *w; w++) {
		const char *y = x;
		if (strncmp(y, *w, strlen(*w))) continue;
		y += strlen(*w);
		const char *z = raw_sp(y);
		if (!*y || z != y || quote_at(y) >= 0) { x = z; break; }   /* 後面接標點、空白、引號或句子結束才算（「字典」的「字」不算） */
		if (!strncmp(y, "說", 3) || !strncmp(y, "说", 3)) { x = raw_sp(y + 3); break; }
	}
	snprintf(out, n, "%s", x);
	if (quote_at(out) >= 0 && quote_end(out)) { unquote(out); return; }
	trim_sp(out);
	/* 「…，謝謝」：前面有標點或空白才當客套話去掉 */
	for (const char *const *w = QL("，謝謝", ",謝謝", " 謝謝", "，謝啦", "，好嗎", "，拜託", "，谢谢", " thanks", ", thanks", " please"); *w; w++) {
		size_t l = strlen(*w), m = strlen(out);
		if (m > l && !strcmp(out + m - l, *w)) { out[m - l] = 0; break; }
	}
	trim_sp(out);
}

/* 檔名：去掉「a 文件」的「文件」、「文件裡的」「桌面上的」、結尾的「裡」「的」 */
static void clean_name(char *f)
{
	trim_sp(f);
	unquote(f);
	const char *x = f;
	reat_any(&x, QL("我的"));
	const char *y = x;
	if (reat_any(&y, QL("文件資料夾", "文件夾", "文件夹", "文件", "桌面", "下載資料夾", "下載", "下载", "documents", "desktop", "downloads")) &&
	    reat_any(&y, QL("裡面的", "裡的", "中的", "上的", "內的", "里面的", "里的", "的")) && *y)
		x = y;
	memmove(f, x, strlen(x) + 1);
	cut_suffix(f, QL("裡面", "里面", "裡", "里", "的"));
	cut_suffix(f, QL("這個檔案", "這份檔案", "這個文件", "這份文件", "這個文字檔", "的檔案", "的文件", "這個", "這份", "檔案", "文件", "文字檔", "文檔",
	                 "文本", "这个文件", "文档"));
	trim_sp(f);
}

static int q_append(const char *raw, QPlan *p)
{
	char r[1024], fname[512] = "", text[2048] = "";
	raw_prefix(raw, r, sizeof r);
	const char *x = r;
	int pos = 0, put = 0, need_pos = 0;
	if (reat_any(&x, QL("在", "於")) || (need_pos = reat_any(&x, QL("再")))) {   /* 「再」是常見的錯字，要有「最後面」這類字才算 */
		/* 「在 a.txt 最後面加上 …」：先找位置詞（最後面、底下…），沒有的話要有兩個字以上的動詞（加上、新增…） */
		const char *best = NULL, *after = NULL;
		for (const char *const *w = POS; *w; w++) {
			const char *h = strstr(x, *w);
			if (h && (!best || h < best || (h == best && h + strlen(*w) > after))) { best = h; after = h + strlen(*w); }
		}
		const char *v;
		if (best) {
			pos = 1;
			snprintf(fname, sizeof fname, "%.*s", (int)(best - x), x);
			v = raw_sp(after);
			reat_any(&v, QL("再幫我", "幫我", "帮我", "再", "給我", "给我"));
			v = raw_sp(v);
			if (!reat_any(&v, V_ADD)) return 0;
		} else {
			if (need_pos) return 0;
			const char *vb = NULL;
			size_t vl = 0;
			for (const char *const *w = V_ADD; *w; w++) {
				const char *h = strlen(*w) > 3 ? strstr(x, *w) : NULL;
				if (h && (!vb || h < vb)) { vb = h; vl = strlen(*w); }
			}
			if (!vb) return 0;
			snprintf(fname, sizeof fname, "%.*s", (int)(vb - x), x);
			v = vb + vl;
		}
		take_text(v, text, sizeof text);
	} else if (reat_any(&x, QL("把", "將", "将"))) {
		/* 「把 … 加到 a.txt 最後面」：要加的文字有引號的話，動詞要在引號後面找 */
		put = 1;
		x = raw_sp(x);
		const char *scan = x, *qe = quote_at(x) >= 0 ? quote_end(x) : NULL;
		if (qe) scan = qe;
		const char *vb = NULL;
		size_t vl = 0;
		for (const char *const *w = V_ADD_TO; *w; w++) {
			const char *h = strstr(scan, *w);
			if (h && (!vb || h < vb)) { vb = h; vl = strlen(*w); }
		}
		if (!vb) return 0;
		snprintf(text, sizeof text, "%.*s", (int)(vb - x), x);
		if (quote_at(text) >= 0 && quote_end(text)) unquote(text);
		trim_sp(text);
		snprintf(fname, sizeof fname, "%s", vb + vl);
		trim_sp(fname);
		cut_suffix(fname, QL("裡面", "里面", "裡", "里", "中", "去", "上"));
		for (const char *const *w = POS; *w; w++) {
			size_t l = strlen(*w), m = strlen(fname);
			if (m >= l && !strcmp(fname + m - l, *w)) { fname[m - l] = 0; pos = 1; break; }
		}
		if (!text[0]) return 0;
	} else return 0;
	/* 「在文件裡新增一個檔案叫報告」是要建立檔案、「把這個檔案加到…」是別的事：交給模型 */
	char tq[512], want[512];
	squash(text, tq, sizeof tq);
	for (const char *const *w = QL("一個檔案", "一個新檔案", "新檔案", "新的檔案", "一個資料夾", "資料夾", "一個文件夾", "文件夾", "檔案", "一个文件",
	                                "文件夹"); *w; w++)
		if (!strncmp(tq, *w, strlen(*w))) return 0;
	if (put && eq_any(tq, THIS_FILE)) return 0;
	clean_name(fname);
	squash(fname, want, sizeof want);
	int this = !want[0] || eq_any(want, THIS_FILE);
	if (this && !pos) return 0;   /* 「這個檔案」一定要說加在哪裡（最後面），免得猜錯 */
	if (!q_live) return 1;        /* 主執行緒只是先判斷：句型對了就算，找檔案留給回答的時候 */
	char cand[5][PATH_MAX], err[PATH_MAX + 256];
	int k = find_text_file(this ? "" : fname, cand, 5, err, sizeof err);
	if (!k) {   /* 找不到：交給模型，它會用 search_files 找（說了「最後面」才確定是要加字，模型還沒下載時就直接回答找不到） */
		if (pos) snprintf(q_miss, sizeof q_miss, "%s", err);
		return 0;
	}
	const char *home = getenv("HOME");
	size_t hl = home ? strlen(home) : 0;
	if (k > 1) {
		int show = k < 5 ? k : 5;
		size_t o = (size_t)snprintf(p->reply, sizeof p->reply, _("找到 %d 個叫「%s」的檔案，要加在哪一個？（點一下，或說「第 2 個」）"), k, fname);
		for (int i = 0; i < show && o < sizeof p->reply; i++) {
			struct stat st;
			char when[32] = "";
			if (!stat(cand[i], &st)) strftime(when, sizeof when, "%-m/%-d %H:%M", localtime(&st.st_mtime));
			int in_home = home && !strncmp(cand[i], home, hl) && cand[i][hl] == '/';
			o += (size_t)snprintf(p->reply + o, sizeof p->reply - o, "\n%d. %s%s（%s）", i + 1, in_home ? "~" : "", cand[i] + (in_home ? hl : 0), when);
			snprintf(p->files[i], sizeof p->files[i], "%s", cand[i]);
		}
		p->nfiles = show;
		p->list_append = 1;
		snprintf(p->text, sizeof p->text, "%s", text);
		p->kind = Q_LIST;
		return 1;
	}
	if (!text[0]) {
		const char *b = strrchr(cand[0], '/');
		snprintf(p->reply, sizeof p->reply, _("要在「%s」最後面加上什麼文字？直接打給我就好（不加了就說「取消」）"), b ? b + 1 : cand[0]);
		snprintf(p->pend, sizeof p->pend, "%s", cand[0]);
		p->kind = Q_REPLY;
		return 1;
	}
	set_tool(p, "append_file", "{\"path\":%s,\"text\":%s}", jq(cand[0]), jq(text));
	return 1;
}

/* 剛剛問了「要加上什麼？」：這一句就是要加的文字 */
static int q_pending(const char *raw, const char *s, QPlan *p)
{
	if (!qpend_path[0] || pm_now_ms() - qpend_at > 10 * 60 * 1000) return 0;
	if (eq_any(s, QL("取消", "算了", "不用了", "不要了", "不用", "不要", "不加了", "不加", "沒事", "沒事了", "cancel", "nevermind", "没事"))) {
		snprintf(p->reply, sizeof p->reply, "%s", _("好，不加了。"));
		p->kind = Q_REPLY;
		return 1;
	}
	char t[2048];
	snprintf(t, sizeof t, "%s", raw);
	trim_sp(t);
	if (quote_at(t) >= 0 && quote_end(t)) unquote(t);
	if (!t[0]) return 0;
	set_tool(p, "append_file", "{\"path\":%s,\"text\":%s}", jq(qpend_path), jq(t));
	return 1;
}

/* ---- 打開「a 文件」「待辦.txt」：文件、桌面、下載裡檔名完全一樣的檔案 ---------------- */

static int has_ext(const char *name)
{
	const char *dot = strrchr(name, '.');
	if (!dot || dot == name || !dot[1] || strlen(dot + 1) > 5) return 0;
	for (const char *c = dot + 1; *c; c++) if (!isalnum((unsigned char)*c)) return 0;
	return 1;
}

static int q_named_file(const char *s, QPlan *p)
{
	const char *x = s;
	if (!eat_any(&x, V_OPEN)) return 0;
	char name[256];
	snprintf(name, sizeof name, "%s", x);
	int said = cut_suffix(name, QL("這個檔案", "這份檔案", "這個文件", "這份文件", "的檔案", "的文件", "檔案", "文件", "文檔", "文字檔", "这个文件", "文档"));
	if (!name[0] || (!said && !has_ext(name))) return 0;
	static const char *const keys[] = { "DOCUMENTS", "DESKTOP", "DOWNLOAD" };
	char dir[PATH_MAX];
	nqhits = 0;
	for (unsigned i = 0; i < LEN(keys); i++) if (user_dir(keys[i], dir, sizeof dir)) { qscanned = 0; qsearch(dir, name, 0, 1); }
	if (!nqhits) return 0;   /* 找不到：交給模型，它會在整個家目錄找 */
	qsort(qhits, nqhits, sizeof *qhits, cmp_hit);
	if (nqhits == 1) { set_tool(p, "open_file", "{\"path\":%s}", jq(qhits[0].path)); return 1; }
	const char *home = getenv("HOME");
	size_t hl = home ? strlen(home) : 0;
	int show = nqhits < 5 ? nqhits : 5;
	size_t o = (size_t)snprintf(p->reply, sizeof p->reply, _("找到 %d 個叫「%s」的檔案，要開哪一個？（點一下，或說「第 2 個」）"), nqhits, name);
	for (int i = 0; i < show && o < sizeof p->reply; i++) {
		char when[32];
		strftime(when, sizeof when, "%-m/%-d %H:%M", localtime(&qhits[i].mt));
		int in_home = home && !strncmp(qhits[i].path, home, hl) && qhits[i].path[hl] == '/';
		o += (size_t)snprintf(p->reply + o, sizeof p->reply - o, "\n%d. %s%s（%s）", i + 1, in_home ? "~" : "", qhits[i].path + (in_home ? hl : 0), when);
		snprintf(p->files[i], sizeof p->files[i], "%s", qhits[i].path);
	}
	p->nfiles = show;
	p->kind = Q_LIST;
	return 1;
}

/* ==== 0.41：更多日常問題不用等模型 ==========================================
 * 日期（明天星期幾）、算術、單位換算、IP／主機名稱／版本／開機多久、截圖、找檔案、
 * 關機／重新開機／登出／睡眠（先確認）、安裝／移除套件（先確認，再由 pkexec 問管理員密碼）。
 * 一樣是「寧可交給模型，也不要猜錯」：整句都要對得上，問「為什麼」「怎麼」的句子不會被當成指令。 */

/* ---- 日期：今天／明天／後天／昨天 幾號、星期幾；現在幾月、今年哪一年 ------------ */

static int q_date(const char *s, QPlan *p)
{
	const struct { const char *const *w; int off; const char *say; } days[] = {
		{ QL("大後天", "大后天"), 3, "大後天" }, { QL("後天", "后天"), 2, "後天" }, { QL("明天", "明日", "tomorrow"), 1, "明天" },
		{ QL("今天", "今日", "today"), 0, "今天" }, { QL("昨天", "昨日", "yesterday"), -1, "昨天" }, { QL("前天"), -2, "前天" },
	};
	enum { A_DATE = 1, A_WDAY = 2, A_MONTH = 4, A_YEAR = 8 };
	const struct { const char *const *w; int ask; } asks[] = {
		{ QL("幾月幾號", "幾月幾日", "幾號", "幾日", "日期", "几月几号", "几月几日", "几号", "whatsthedate", "whatisthedate", "whatdateisit",
		     "thedate"), A_DATE },
		{ QL("星期幾", "禮拜幾", "週幾", "周幾", "拜幾", "星期几", "礼拜几", "周几", "whatdayisit", "whatday", "whichday", "dayoftheweek"), A_WDAY },
		{ QL("幾月份", "幾月", "几月"), A_MONTH },
		{ QL("民國幾年", "西元幾年", "哪一年", "哪年", "幾年", "什麼年", "公元几年", "哪一年", "几年", "whatyearisit", "whatyear"), A_YEAR },
	};
	int off = 0, ask = 0, said_day = 0, this_year = 0;
	const char *say = "今天";
	const char *x = s;
	while (*x) {
		size_t best = 0;
		int kind = -1, idx = 0;   /* 0 哪一天、1 問什麼、2 可有可無 */
		for (unsigned i = 0; i < LEN(days); i++)
			for (const char *const *w = days[i].w; *w; w++) { size_t l = strlen(*w); if (l > best && !strncmp(x, *w, l)) best = l, kind = 0, idx = (int)i; }
		for (unsigned i = 0; i < LEN(asks); i++)
			for (const char *const *w = asks[i].w; *w; w++) { size_t l = strlen(*w); if (l > best && !strncmp(x, *w, l)) best = l, kind = 1, idx = (int)i; }
		for (const char *const *w = QL("現在", "目前", "這個月", "今年", "今年度", "是", "的", "了", "呢", "啊", "现在", "这个月", "is", "it"); *w; w++) {
			size_t l = strlen(*w);
			if (l > best && !strncmp(x, *w, l)) { best = l; kind = 2; idx = !strncmp(*w, "今年", 6); }
		}
		if (!best) return 0;
		if (kind == 0) { if (said_day) return 0; said_day = 1; off = days[idx].off; say = days[idx].say; }
		else if (kind == 1) ask |= asks[idx].ask;
		else this_year |= idx;
		x += best;
	}
	if (!ask) return 0;
	if ((ask & A_YEAR) && (said_day || (ask & ~A_YEAR))) return 0;        /* 「明天幾年」：聽不懂 */
	if ((ask & A_MONTH) && !(ask & A_DATE) && off) return 0;
	(void)this_year;
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	tm.tm_mday += off;
	tm.tm_hour = 12;
	mktime(&tm);
	if (ask & A_YEAR) snprintf(p->reply, sizeof p->reply, _("今年是 %d 年（民國 %d 年）。"), tm.tm_year + 1900, tm.tm_year + 1900 - 1911);
	else if (ask & A_DATE) snprintf(p->reply, sizeof p->reply, _("%s是 %d 月 %d 日，%s。"), q_day(say, q_tr_ok("%s是 %d 月 %d 日，%s。")), tm.tm_mon + 1, tm.tm_mday, q_wday(tm.tm_wday, q_tr_ok("%s是 %d 月 %d 日，%s。")));
	else if (ask & A_WDAY) snprintf(p->reply, sizeof p->reply, _("%s是%s。"), q_day(say, q_tr_ok("%s是%s。")), q_wday(tm.tm_wday, q_tr_ok("%s是%s。")));
	else snprintf(p->reply, sizeof p->reply, _("現在是 %d 月。"), tm.tm_mon + 1);
	p->kind = Q_REPLY;
	return 1;
}

/* ---- 算術：「12*34」「一百除以七等於多少」「3 的平方」「200 的 15%」 -------------- */

static void fmt_num(char *out, size_t n, double v, int dec)
{
	if (!isfinite(v)) { snprintf(out, n, "（算不出來）"); return; }
	if (fabs(v) >= 1e15 || (v != 0 && fabs(v) < 1e-6)) { snprintf(out, n, "%.6g", v); return; }
	snprintf(out, n, "%.*f", dec, v);
	if (strchr(out, '.')) {
		size_t l = strlen(out);
		while (l && out[l - 1] == '0') out[--l] = 0;
		if (l && out[l - 1] == '.') out[--l] = 0;
	}
	if (!strcmp(out, "-0")) snprintf(out, n, "0");
}

typedef struct { const char *p; int ops, hard, err; } Calc;   /* hard：有 + * ^ 這類不會是日期、編號的運算 */

/* 數字：123、1,000、3.14、三十五，後面可以接 萬、億、%（趴） */
static int calc_number(Calc *c, double *v)
{
	const char *p = c->p;
	if (isdigit((unsigned char)*p) || (*p == '.' && isdigit((unsigned char)p[1]))) {
		char buf[64];
		size_t o = 0;
		int dot = 0;
		while (o + 1 < sizeof buf) {
			if (isdigit((unsigned char)*p)) buf[o++] = *p++;
			else if (*p == '.' && !dot && isdigit((unsigned char)p[1])) { dot = 1; buf[o++] = *p++; }
			else if (*p == ',' && !dot && isdigit((unsigned char)p[1]) && isdigit((unsigned char)p[2]) && isdigit((unsigned char)p[3]) &&
			         !isdigit((unsigned char)p[4])) p++;
			else break;
		}
		buf[o] = 0;
		*v = strtod(buf, NULL);
	} else {
		int iv, l = qnum(p, &iv);
		if (!l) return 0;
		*v = iv;
		p += l;
	}
	for (;;) {
		if (eat_any(&p, QL("萬", "万"))) *v *= 1e4;
		else if (eat_any(&p, QL("億", "亿"))) *v *= 1e8;
		else if (eat_any(&p, QL("%", "趴", "percent"))) *v /= 100;
		else break;
	}
	c->p = p;
	return 1;
}

static int calc_expr(Calc *c, double *v, int depth);

static int calc_unary(Calc *c, double *v, int depth)
{
	if (depth > 20) return 0;
	if (eat_any(&c->p, QL("-", "−", "負", "负"))) { if (!calc_unary(c, v, depth + 1)) return 0; *v = -*v; return 1; }
	if (eat_any(&c->p, QL("根號", "根号", "開根號", "sqrt", "√"))) {
		if (!calc_unary(c, v, depth + 1)) return 0;
		if (*v < 0) c->err = 1;
		*v = sqrt(*v);
		c->ops++, c->hard++;
		return 1;
	}
	if (eat(&c->p, "(")) return calc_expr(c, v, depth + 1) && eat(&c->p, ")");
	return calc_number(c, v);
}

static int calc_factor(Calc *c, double *v, int depth)
{
	if (!calc_unary(c, v, depth)) return 0;
	for (;;) {
		const char *save = c->p;
		double e;
		if (eat_any(&c->p, QL("的平方根", "開根號", "开根号", "的根號"))) { if (*v < 0) c->err = 1; *v = sqrt(*v); }
		else if (eat_any(&c->p, QL("的平方", "平方"))) *v *= *v;
		else if (eat_any(&c->p, QL("的立方", "立方"))) *v = *v * *v * *v;
		else if (eat_any(&c->p, QL("^", "**"))) { if (!calc_unary(c, &e, depth + 1)) return 0; *v = pow(*v, e); }
		else if (eat(&c->p, "的")) {
			/* 「2 的 10 次方」「200 的 15%」 */
			const char *q = c->p;
			if (!calc_number(c, &e)) { c->p = save; return 1; }
			if (eat_any(&c->p, QL("次方", "次幂"))) *v = pow(*v, e);
			else if (c->p > q && (c->p[-1] == '%' || !strncmp(c->p - 3, "趴", 3))) *v *= e;
			else { c->p = save; return 1; }
		} else return 1;
		c->ops++, c->hard++;
	}
}

static int calc_term(Calc *c, double *v, int depth)
{
	if (!calc_factor(c, v, depth)) return 0;
	for (;;) {
		double r;
		int div = 0;
		if (eat_any(&c->p, QL("*", "×", "乘以", "乘上", "乘", "times"))) c->hard++;
		else if (*c->p == 'x' && (isdigit((unsigned char)c->p[1]) || c->p[1] == '(')) { c->p++; c->hard++; }
		else if (eat_any(&c->p, QL("÷", "除以", "除", "dividedby"))) { div = 1; c->hard++; }
		else if (eat(&c->p, "/")) div = 1;
		else return 1;
		if (!calc_factor(c, &r, depth)) return 0;
		if (div && r == 0) c->err = 1;
		*v = div ? *v / (r ? r : 1) : *v * r;
		c->ops++;
	}
}

static int calc_expr(Calc *c, double *v, int depth)
{
	if (!calc_term(c, v, depth)) return 0;
	for (;;) {
		double r;
		int sub = 0;
		if (eat_any(&c->p, QL("+", "加上", "加", "plus"))) c->hard++;
		else if (eat_any(&c->p, QL("減去", "減掉", "減", "减去", "减", "minus"))) { sub = 1; c->hard++; }
		else if (eat_any(&c->p, QL("-", "−"))) sub = 1;
		else return 1;
		if (!calc_term(c, &r, depth)) return 0;
		*v = sub ? *v - r : *v + r;
		c->ops++;
	}
}

static int q_calc(const char *s, QPlan *p)
{
	char e[400];
	const char *x = s;
	int cue = 0;
	while (eat_any(&x, QL("計算", "算一下", "算算看", "算算", "算", "计算", "calculate", "calc", "compute", "whatis", "whats", "howmuchis"))) cue = 1;
	snprintf(e, sizeof e, "%s", x);
	while (cut_suffix(e, QL("等於多少", "等於幾", "等於什麼", "是多少", "是幾", "得多少", "答案是多少", "多少", "等於", "等于多少", "等于几", "等于",
	                        "=?", "=", "equals", "是"))) cue = 1;
	if (!e[0] || !strncmp(e, "0x", 2)) return 0;
	Calc c = { e, 0, 0, 0 };
	double v;
	if (!calc_expr(&c, &v, 0) || *c.p || !c.ops) return 0;
	if (!cue && !c.hard) return 0;   /* 只有「-」「/」：可能是日期、電話、編號（2026-11-11） */
	char num[64];
	fmt_num(num, sizeof num, v, 8);
	if (c.err || !isfinite(v)) snprintf(p->reply, sizeof p->reply, _("%s 算不出來（除以 0，或對負數開根號）。"), e);
	else snprintf(p->reply, sizeof p->reply, "%s = %s", e, num);
	p->kind = Q_REPLY;
	return 1;
}

/* ---- 單位換算：「5 公里是幾英里」「100 華氏是攝氏幾度」「30 坪幾平方公尺」 --------- */

enum { U_LEN, U_WEIGHT, U_AREA, U_VOL, U_DATA, U_TIME, U_TEMP };

static int q_convert(const char *s, QPlan *p)
{
	const struct { int cat; double f; const char *const *w; } units[] = {   /* 第一個名稱是回答時用的 */
		{ U_LEN, 1000, QL("公里", "千米", "km", "kilometers", "kilometer") }, { U_LEN, 1, QL("公尺", "米", "m", "meters", "meter") },
		{ U_LEN, 0.01, QL("公分", "厘米", "cm") }, { U_LEN, 0.001, QL("公釐", "毫米", "mm") },
		{ U_LEN, 1609.344, QL("英里", "英哩", "哩", "miles", "mile", "mi") }, { U_LEN, 0.3048, QL("英尺", "英呎", "呎", "feet", "foot", "ft") },
		{ U_LEN, 0.0254, QL("英吋", "英寸", "吋", "inches", "inch", "in") }, { U_LEN, 0.9144, QL("碼", "yards", "yard", "yd") },
		{ U_LEN, 1852, QL("海里", "海浬", "浬") }, { U_LEN, 0.30303, QL("台尺", "臺尺") },
		{ U_WEIGHT, 1, QL("公斤", "千克", "kg") }, { U_WEIGHT, 0.001, QL("公克", "克", "g") }, { U_WEIGHT, 1e-6, QL("毫克", "mg") },
		{ U_WEIGHT, 1000, QL("公噸", "噸", "吨") }, { U_WEIGHT, 0.45359237, QL("磅", "英磅", "pounds", "pound", "lbs", "lb") },
		{ U_WEIGHT, 0.028349523125, QL("盎司", "oz") }, { U_WEIGHT, 0.6, QL("台斤", "臺斤", "斤") }, { U_WEIGHT, 0.0375, QL("台兩", "臺兩") },
		{ U_AREA, 3.305785, QL("坪") }, { U_AREA, 1, QL("平方公尺", "平方米", "平米", "m2") }, { U_AREA, 10000, QL("公頃") },
		{ U_AREA, 9699.17, QL("甲") }, { U_AREA, 1e6, QL("平方公里") }, { U_AREA, 0.09290304, QL("平方英尺", "平方英呎", "平方呎") },
		{ U_AREA, 4046.8564224, QL("英畝") }, { U_AREA, 1e-4, QL("平方公分") },
		{ U_VOL, 1, QL("公升", "升", "liters", "liter", "l") }, { U_VOL, 0.001, QL("毫升", "ml", "cc", "c.c.") },
		{ U_VOL, 3.785411784, QL("加侖", "gallons", "gallon", "gal") },
		{ U_DATA, 1, QL("bytes", "byte", "位元組") }, { U_DATA, 1024, QL("KB", "kb") }, { U_DATA, 1048576, QL("MB", "mb") },
		{ U_DATA, 1073741824.0, QL("GB", "gb") }, { U_DATA, 1099511627776.0, QL("TB", "tb") },
		{ U_TIME, 1, QL("秒", "秒鐘", "seconds", "second") }, { U_TIME, 60, QL("分鐘", "分", "minutes", "minute") },
		{ U_TIME, 3600, QL("小時", "個小時", "鐘頭", "个小时", "小时", "hours", "hour") }, { U_TIME, 86400, QL("天", "日", "days", "day") },
		{ U_TIME, 604800, QL("週", "周", "星期", "個星期", "禮拜", "個禮拜", "weeks", "week") }, { U_TIME, 31536000, QL("年", "years", "year") },
		{ U_TEMP, 0, QL("攝氏", "摄氏", "度c", "°c", "℃", "celsius", "c") }, { U_TEMP, 1, QL("華氏", "华氏", "度f", "°f", "℉", "fahrenheit", "f") },
	};
#define UNIT_AT(px, out) do { size_t best_ = 0; (out) = -1; \
	for (unsigned i_ = 0; i_ < LEN(units); i_++) for (const char *const *w_ = units[i_].w; *w_; w_++) { size_t l_ = strlen(*w_); \
		if (l_ > best_ && !strncmp(*(px), *w_, l_)) best_ = l_, (out) = (int)i_; } \
	*(px) += best_; } while (0)
	const char *x = s;
	eat_any(&x, QL("換算", "轉換", "换算", "convert"));
	int a = -1, b = -1;
	const char *t0 = x;
	UNIT_AT(&x, a);   /* 「華氏 100 度」：單位在前面（只有溫度這樣說） */
	if (a >= 0 && units[a].cat != U_TEMP) { a = -1; x = t0; }
	Calc c = { x, 0, 0, 0 };
	double v;
	int neg = eat_any(&c.p, QL("零下", "-", "負"));
	if (!calc_number(&c, &v)) return 0;
	if (neg) v = -v;
	x = c.p;
	if (a >= 0) eat(&x, "度");
	else {
		eat(&x, "度");   /* 「100 度 F」 */
		UNIT_AT(&x, a);
		if (a < 0) return 0;
		if (units[a].cat == U_TEMP) eat(&x, "度");
	}
	/* 中間的「是、等於、換算成、幾、多少、to、in」可有可無，但整句至少要有一個；「in」也可能是英吋，所以先試單位 */
	int cue = 0;
	for (int i = 0; i < 4 && b < 0; i++) {
		const char *y = x;
		int u;
		UNIT_AT(&y, u);
		if (u >= 0 && u != a && units[u].cat == units[a].cat) {
			int c2 = 0;
			for (int k = 0; k < 2; k++) c2 |= eat_any(&y, QL("是多少", "是幾度", "幾度", "多少度", "是幾", "多少", "度", "幾", "呢"));
			if (!*y) { b = u; cue |= c2; x = y; break; }
		}
		if (!eat_any(&x, QL("是多少", "等於多少", "換算成", "換算為", "換算", "轉換成", "轉換為", "轉換", "換成", "轉成", "轉為", "相當於", "大約是",
		                    "大概是", "等於", "等于", "换算成", "换成", "转成", "是", "約", "有", "為", "=", "to", "in", "幾個", "幾", "多少", "几")))
			break;
		cue = 1;
	}
	if (b < 0 || *x || !cue) return 0;
	double r;
	char n1[64], n2[64];
	if (units[a].cat == U_TEMP) {
		r = units[a].f == 0 ? v * 9 / 5 + 32 : (v - 32) * 5 / 9;
		fmt_num(n1, sizeof n1, v, 2);
		fmt_num(n2, sizeof n2, r, 1);
		snprintf(p->reply, sizeof p->reply, _("%s %s 度 %s %s %s 度"), units[a].w[0], n1, fabs(r * 10 - round(r * 10)) < 1e-9 ? "=" : "≈", units[b].w[0], n2);
	} else {
		r = v * units[a].f / units[b].f;
		fmt_num(n1, sizeof n1, v, 6);
		fmt_num(n2, sizeof n2, r, fabs(r) >= 100 ? 2 : 4);
		char exact[64];
		fmt_num(exact, sizeof exact, r, 9);
		snprintf(p->reply, sizeof p->reply, "%s %s %s %s %s", n1, units[a].w[0], strcmp(exact, n2) ? "≈" : "=", n2, units[b].w[0]);
	}
#undef UNIT_AT
	p->kind = Q_REPLY;
	return 1;
}

/* ---- 這台電腦的 IP、名稱、系統版本、開機多久 --------------------------------- */

static int q_info(const char *s, QPlan *p)
{
	const char *const *who = QL("這台電腦", "這台主機", "這台機器", "我的電腦", "我這台", "本機", "電腦", "主機", "系統", "筆電", "我的", "这台电脑",
	                                   "我的电脑", "电脑", "的", "是", "現在", "目前", "查", "看", "顯示", "多少", "幾號", "呢", "my", "whatsmy", "show");
	if (bag(s, QL("ip位址", "ip地址", "ip位置", "ip", "ipaddress", "網路位址", "區域網路ip", "內網ip", "內部ip"), who)) {
		struct ifaddrs *ifs = NULL;
		size_t o = 0;
		int n = 0, lan = 1;
		if (!getifaddrs(&ifs))
			for (struct ifaddrs *i = ifs; i; i = i->ifa_next) {
				if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
				/* 容器、虛擬機器的橋接介面不是「這台電腦的 IP」 */
				static const char *const skip[] = { "docker", "br-", "veth", "virbr", "cni", "flannel", "lxc", "podman", "vnet", NULL };
				int sk = 0;
				for (int k = 0; skip[k]; k++) sk |= !strncmp(i->ifa_name, skip[k], strlen(skip[k]));
				if (sk) continue;
				char ip[INET_ADDRSTRLEN];
				if (!inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof ip)) continue;
				unsigned long h = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
				lan &= h >> 24 == 10 || h >> 20 == 0xac1 || h >> 16 == 0xc0a8 || h >> 22 == 0x191 || h >> 16 == 0xa9fe;   /* 10/8、172.16/12、192.168/16、100.64/10、169.254/16 */
				o += (size_t)snprintf(p->reply + o, sizeof p->reply - o, "%s%s（%s）", n++ ? "、" : "這台電腦的 IP 位址是 ", ip, i->ifa_name);
				if (o > 600) break;
			}
		if (ifs) freeifaddrs(ifs);
		if (n) snprintf(p->reply + o, sizeof p->reply - o, lan ? "。\n這是區域網路裡的位址；對外的 IP 要連到外面的網站才查得到。" : "。");
		else snprintf(p->reply, sizeof p->reply, "%s", _("找不到 IP 位址，這台電腦目前可能沒有連上網路。"));
	} else if (bag(s, QL("電腦名稱", "主機名稱", "主機名", "機器名稱", "hostname", "叫什麼名字", "计算机名", "主机名"), who)) {
		char h[256] = "";
		gethostname(h, sizeof h - 1);
		snprintf(p->reply, sizeof p->reply, _("這台電腦的名稱是 %s。"), h[0] ? h : "（查不到）");
	} else if (bag(s, QL("系統版本", "作業系統版本", "作業系統", "什麼系統", "哪個系統", "什麼作業系統", "哪個版本", "什麼版本", "版本", "pomelo版本",
	                    "核心版本", "kernel版本", "linux版本", "发行版", "發行版", "操作系统", "系统版本", "osversion", "kernelversion"),
	               QL("這台電腦", "我的電腦", "電腦", "主機", "系統", "本機", "我用的", "用的", "跑的", "裝的", "這", "的", "是", "現在", "目前", "幾", "多少",
	                  "pomelo", "linux", "桌面", "呢", "查", "看"))) {
		char pretty[160] = "Linux", line[256];
		FILE *f = fopen("/etc/os-release", "r");
		while (f && fgets(line, sizeof line, f))
			if (!strncmp(line, "PRETTY_NAME=", 12)) {
				char *v = line + 12;
				v[strcspn(v, "\n")] = 0;
				if (*v == '"') { v++; char *q = strrchr(v, '"'); if (q) *q = 0; }
				snprintf(pretty, sizeof pretty, "%s", v);
			}
		if (f) fclose(f);
		struct utsname un;
		if (uname(&un)) un.release[0] = 0;
		snprintf(p->reply, sizeof p->reply, "這台電腦是 %s，Pomelo 桌面 " POMELO_VERSION " 版，Linux 核心 %s。", pretty, un.release);
	} else if (bag(s, QL("開機多久", "開多久", "開了多久", "開機時間", "運作多久", "跑多久", "跑了多久", "uptime", "开机多久"),
	               QL("這台電腦", "我的電腦", "電腦", "主機", "系統", "本機", "已經", "的", "是", "了", "現在", "目前", "呢", "查", "看"))) {
		double up = 0;
		FILE *f = fopen("/proc/uptime", "r");
		if (f) { if (fscanf(f, "%lf", &up) != 1) up = 0; fclose(f); }
		long m = (long)(up / 60), d = m / 1440, h = m % 1440 / 60;
		size_t o = (size_t)snprintf(p->reply, sizeof p->reply, "%s", _("這台電腦已經開機 "));
		if (d) o += (size_t)snprintf(p->reply + o, sizeof p->reply - o, _("%ld 天 "), d);
		if (d || h) o += (size_t)snprintf(p->reply + o, sizeof p->reply - o, _("%ld 小時 "), h);
		snprintf(p->reply + o, sizeof p->reply - o, _("%ld 分鐘。"), m % 60);
	} else return 0;
	p->kind = Q_REPLY;
	return 1;
}

/* ---- 截圖 --------------------------------------------------------------- */

static int q_shot(const char *s, QPlan *p)
{
	const char *x = s;
	eat_any(&x, QL("來", "拍", "做", "進行"));
	const struct { const char *const *w; const char *mode; } m[] = {
		{ QL("截圖", "螢幕截圖", "截個圖", "截一張圖", "截張圖", "截一下圖", "截取螢幕", "擷取螢幕", "擷取畫面", "截取畫面", "抓圖", "螢幕擷取", "截屏", "截图",
		     "屏幕截图", "screenshot", "takeascreenshot", "takescreenshot", "capturescreen"), "" },
		{ QL("截全螢幕", "全螢幕截圖", "截整個螢幕", "截取整個螢幕", "整個螢幕截圖", "截整個畫面", "截下整個螢幕", "把整個螢幕截下來", "把螢幕截下來", "螢幕截下來",
		     "全屏截图", "截全屏", "fullscreenshot", "screenshotfullscreen"), "full" },
		{ QL("截取區域", "區域截圖", "截一塊", "截一部分", "截部分畫面", "範圍截圖", "截取範圍", "選取範圍截圖", "框選截圖", "截選取範圍", "区域截图",
		     "screenshotarea", "areascreenshot"), "area" },
		{ QL("截視窗", "視窗截圖", "截這個視窗", "截取視窗", "截一個視窗", "截目前的視窗", "窗口截图", "screenshotwindow", "windowscreenshot"), "window" },
	};
	for (unsigned i = 0; i < LEN(m); i++)
		if (eq_any(x, m[i].w)) { set_tool(p, "take_screenshot", "{\"mode\":\"%s\"}", m[i].mode); return 1; }
	return 0;
}

/* ---- 關機、重新開機、登出、睡眠（關機、重新開機、登出會先跳確認視窗） ------------- */

static int q_power(const char *s, QPlan *p)
{
	const char *x = s;
	eat_any(&x, QL("現在", "馬上", "立刻", "直接", "now"));
	eat_any(&x, QL("把", "讓", "將"));
	const struct { const char *const *w; const char *act; } m[] = {
		{ QL("關機", "電腦關機", "關電腦", "關掉電腦", "關閉電腦", "電腦關掉", "電腦關閉", "電腦關了", "電腦關起來", "關閉系統", "系統關機", "主機關機", "關主機",
		     "關掉主機", "关机", "关电脑", "关闭电脑", "电脑关机", "shutdown", "shutdownthecomputer", "poweroff", "turnoffthecomputer", "turnoffcomputer"),
		  "shutdown" },
		{ QL("重開機", "重新開機", "重啟", "重新啟動", "重啟電腦", "重新啟動電腦", "電腦重開機", "電腦重新開機", "電腦重開", "電腦重啟", "系統重開機",
		     "主機重開機", "重開電腦", "重启", "重启电脑", "重新启动", "reboot", "restartthecomputer", "rebootthecomputer", "restartcomputer"),
		  "reboot" },
		{ QL("登出", "登出帳號", "登出系統", "登出電腦", "登出桌面", "登出使用者", "帳號登出", "注銷", "注销", "退出登录", "退出登錄", "logout", "logoff",
		     "signout"), "logout" },
		{ QL("睡眠", "休眠", "待機", "電腦睡眠", "電腦休眠", "電腦待機", "進入睡眠", "進入休眠", "進入待機", "電腦進入睡眠", "電腦進入休眠", "睡眠模式", "休眠模式",
		     "電腦去睡覺", "电脑睡眠", "进入睡眠", "suspend", "sleepmode", "putthecomputertosleep"), "suspend" },
	};
	for (unsigned i = 0; i < LEN(m); i++)
		if (eq_any(x, m[i].w)) { set_tool(p, "power_action", "{\"action\":\"%s\"}", m[i].act); return 1; }
	return 0;
}

/* ---- 找檔案（一定要說是「檔案」「資料夾」或有副檔名：「幫我找餐廳」不是找檔案） ------- */

static int q_find(const char *s, QPlan *p)
{
	const char *x = s;
	int verb = eat_any(&x, QL("尋找", "搜尋", "搜索", "查找", "找找看", "找找", "找出", "找", "寻找", "find", "searchfor", "search", "locate"));
	int where = !verb && eat_any(&x, QL("whereis", "whereare"));
	int fileword = 0;
	if (verb && eat_any(&x, QL("檔案名稱是", "檔案名稱叫", "檔案名稱有", "檔名是", "檔名叫", "檔名有", "檔名包含", "檔名裡有", "名稱是", "名稱有", "檔案",
	                           "文件", "資料夾", "文件夹", "file", "files", "folder")))
		fileword = 1;
	eat_any(&x, QL("一下", "一個", "我的", "名叫", "叫做", "叫", "名為", "一個", "那個", "那份", "一份", "有沒有", "看看", "my"));
	char name[256];
	snprintf(name, sizeof name, "%s", x);
	where |= cut_suffix(name, QL("放在哪裡", "放在哪個資料夾", "在哪個資料夾", "存在哪裡", "存到哪裡了", "存到哪裡", "存在哪", "在哪裡", "在哪里", "在哪邊",
	                             "在哪兒", "在哪", "放哪裡", "放哪", "跑去哪裡了", "跑去哪了", "跑去哪", "跑哪去了", "去哪了", "在什麼地方"));
	if (!verb && !where) return 0;
	while (cut_suffix(name, QL("這個檔案", "那個檔案", "這份檔案", "那份檔案", "的檔案", "的文件", "這個資料夾", "那個資料夾", "的資料夾", "檔案", "文件",
	                           "文檔", "文档", "資料夾", "文件夹", "file", "folder")))
		fileword = 1;
	cut_suffix(name, QL("的"));
	if (!strncmp(name, "我的", 6) && name[6]) memmove(name, name + 6, strlen(name + 6) + 1);
	if (!name[0] || strlen(name) > 90 || (!fileword && !has_ext(name))) return 0;
	for (const char *const *w = QL("怎麼", "如何", "為什麼", "什麼", "哪", "嗎", "不到", "不見", "怎么", "为什么", "什么", "/", "*", "?"); *w; w++)
		if (strstr(name, *w)) return 0;
	if (eq_any(name, QL("了", "的", "不", "到", "一下", "一些", "這個", "那個"))) return 0;
	set_tool(p, "search_files", "{\"query\":%s}", jq(name));
	return 1;
}

/* ---- 安裝、移除套件（apt 或 dnf；確認後由 pkexec 問管理員密碼）、問某個套件裝了沒 ------ */

static void commas(const char **x) { while (**x == ',') (*x)++; }

static int q_package(const char *raw, QPlan *p)
{
	/* 套件名稱之間的空白要留著（整理句子時會去掉）：先把空白、頓號換成逗號 */
	char pre[1024], s[1024];
	size_t o = 0;
	for (const char *c = raw; *c && o + 2 < sizeof pre;) {
		if (!strncmp(c, "、", 3) || !strncmp(c, "，", 3) || !strncmp(c, "　", 3)) { pre[o++] = ','; c += 3; }
		else if (*c == ' ' || *c == '\t') { pre[o++] = ','; c++; }
		else pre[o++] = *c++;
	}
	pre[o] = 0;
	qnorm(pre, s, sizeof s);
	for (size_t l = strlen(s); l && s[l - 1] == ','; ) s[--l] = 0;
	const char *x = s;
	commas(&x);
	while (eat_any(&x, QL("can,you,", "could,you,", "please,", "小柚", "可不可以幫我", "能不能幫我", "可以幫我", "能幫我", "麻煩你", "麻煩", "請你",
	                      "請幫我", "幫我", "幫忙", "替我", "我想要", "我要", "我想", "給我", "請", "帮我", "请")))
		commas(&x);
	const char *const *V_INST = QL("下載並安裝", "下載安裝", "下载安装", "安裝一下", "安裝一個", "安裝個", "安裝", "安装", "裝一下", "裝一個", "裝個",
	                                      "裝", "装", "灌", "install");
	const char *const *V_REMOVE = QL("解除安裝", "反安裝", "卸載", "卸载", "移除掉", "移除", "刪除套件", "刪除軟體", "刪除程式", "删除软件",
	                                        "uninstall", "remove");
	const char *const *KIND = QL("這個套件", "這套軟體", "這個軟體", "這個程式", "套件", "軟體", "程式", "软件", "package", "packages");
	int inst = -1;
	char rest[512] = "";
	if (eat_any(&x, QL("把", "將", "将"))) {
		/* 「把 vlc 裝起來」「把 vlc 移除掉」 */
		commas(&x);
		snprintf(rest, sizeof rest, "%s", x);
		for (size_t l = strlen(rest); l && rest[l - 1] == ','; ) rest[--l] = 0;
		if (cut_suffix(rest, QL("安裝起來", "裝起來", "安裝好", "裝好", "安裝上去", "裝上去", "安裝上", "裝上", "安裝", "灌起來", "装起来", "安装"))) inst = 1;
		else if (cut_suffix(rest, QL("解除安裝", "反安裝", "卸載掉", "卸載", "移除掉", "移除", "卸载"))) inst = 0;
		else return 0;
	} else {
		eat(&x, "sudo");
		commas(&x);
		int mgr = eat_any(&x, QL("apt-get", "apt", "dnf", "yum"));
		commas(&x);
		if (eat_any(&x, V_INST)) inst = 1;
		else if (eat_any(&x, V_REMOVE)) inst = 0;
		else return 0;
		commas(&x);
		if (mgr) { eat(&x, "-y"); commas(&x); }
		eat_any(&x, KIND);
		commas(&x);
		snprintf(rest, sizeof rest, "%s", x);
	}
	for (size_t l = strlen(rest); l && rest[l - 1] == ','; ) rest[--l] = 0;
	cut_suffix(rest, QL("到這台電腦", "到電腦上", "到電腦裡", "到電腦", "進來", "起來"));
	cut_suffix(rest, KIND);
	/* 名稱：逗號或「和、跟、與、及、還有」隔開；每一個都要像套件名稱（小寫英數與 + - . _） */
	char names[400] = "";
	int n = 0;
	for (const char *c = rest; *c;) {
		while (*c == ',') c++;
		if (!*c) break;
		if (eat_any(&c, QL("還有", "以及", "和", "跟", "與", "及", "and,", "还有"))) continue;
		size_t l = 0;
		while (c[l] && (islower((unsigned char)c[l]) || isdigit((unsigned char)c[l]) || strchr("+-._", c[l]))) l++;
		if (l < 2 || l > 64 || !isalnum((unsigned char)*c) || ++n > 6) return 0;
		/* 英文句子裡的虛字不是套件名稱（"remove all files"、"remove the old kernel"） */
		char w1[65];
		snprintf(w1, sizeof w1, "%.*s", (int)l, c);
		if (eq_any(w1, QL("the", "all", "old", "my", "an", "this", "that", "files", "file", "everything", "it", "me", "some", "unused", "kernel",
		                  "kernels", "packages", "software", "program", "app", "apps", "update", "updates", "upgrade", "system")))
			return 0;
		snprintf(names + strlen(names), sizeof names - strlen(names), "%s%.*s", names[0] ? " " : "", (int)l, c);
		c += l;
	}
	if (!n) return 0;
	set_tool(p, inst ? "install_package" : "remove_package", "{\"names\":%s}", jq(names));
	return 1;
}

static int q_pkg_have(const char *s, QPlan *p)
{
	char name[128] = "";
	const char *x = s;
	if (eat_any(&x, QL("有沒有安裝", "有沒有裝", "有沒有灌", "是否安裝", "是否有安裝", "有安裝", "有裝", "有没有安装", "有没有装", "isthere")))
		snprintf(name, sizeof name, "%s", x);
	else {
		snprintf(name, sizeof name, "%s", s);
		if (!cut_suffix(name, QL("有沒有安裝", "有沒有裝", "有安裝", "有裝", "裝了沒", "安裝了沒", "裝好了沒", "安裝好了沒", "裝了", "安裝了", "裝過了",
		                         "有没有安装", "有没有装", "装了没", "isinstalled")))
			return 0;
	}
	cut_suffix(name, QL("這個套件", "這個軟體", "這個程式", "套件", "軟體", "程式"));
	if (!pkg_name_ok(name) || pm_pkg_kind() == PM_PKG_NONE) return 0;
	if (pm_pkg_installed(name)) snprintf(p->reply, sizeof p->reply, _("有，這台電腦已經安裝 %s。"), name);
	else snprintf(p->reply, sizeof p->reply, _("還沒安裝 %s。要裝的話跟我說「安裝 %s」。"), name, name);
	p->kind = Q_REPLY;
	return 1;
}

/* ------------------------------------------------------------------ */

/* 只判斷，不執行（讀檔案清單、查目前音量這類不會改變任何東西的事可以做） */
/* ---- 多桌面（虛擬桌面）：「切到第二個桌面」「把這個視窗移到桌面三」「現在在第幾個桌面」 ---------------
 * 走 pomelo-msg（pomelo-compositor 附的命令列，見 pomelo-compositor/pomelo-msg.c）。「工作區」「虛擬桌面」也聽得懂。
 * 一定要有「桌面」這個詞（單獨說「桌面」是顯示桌面，不是這裡）。 */
static const char *const DESK_NOUN = "桌面";

/* 吃掉桌面的名稱：桌面、虛擬桌面、工作區、工作空間、desktop、workspace；回傳 1 */
static int eat_desk(const char **p)
{
	return eat_any(p, QL("虛擬桌面", "虚拟桌面", "桌面", "工作區", "工作区", "工作空間", "工作空间", "workspace", "desktop"));
}

/* 「第二個桌面」「桌面三」「桌面2」「第3個工作區」：*n 是 1 起算的編號；回傳 1 */
static int desk_number(const char **p, int *n)
{
	const char *x = *p;
	int hadd = eat_any(&x, QL("第"));
	int v = 0, l = qnum(x, &v);
	if (l > 0 && v >= 1 && v <= 10) {
		x += l;
		eat_any(&x, QL("個", "个"));
		if (eat_desk(&x)) { *p = x; *n = v; return 1; }
	}
	x = *p;
	if (eat_desk(&x)) {
		eat_any(&x, QL("第"));
		l = qnum(x, &v);
		if (l > 0 && v >= 1 && v <= 10) { x += l; eat_any(&x, QL("號", "号")); *p = x; *n = v; return 1; }
	}
	(void)hadd;
	return 0;
}

/* 「下一個桌面」「上個桌面」：*d 是 +1／-1 */
static int desk_step(const char **p, int *d)
{
	const char *x = *p;
	int dir = 0;
	if (eat_any(&x, QL("下一個", "下一个", "下個", "下个", "後一個", "后一个", "右邊的", "右边的", "next"))) dir = 1;
	else if (eat_any(&x, QL("上一個", "上一个", "上個", "上个", "前一個", "前一个", "左邊的", "左边的", "previous", "prev"))) dir = -1;
	if (!dir || !eat_desk(&x)) return 0;
	*p = x; *d = dir;
	return 1;
}

static int q_desktop(const char *s, QPlan *p)
{
	if (!strstr(s, DESK_NOUN) && !strstr(s, "工作區") && !strstr(s, "工作区") && !strstr(s, "工作空") && !strstr(s, "workspace") && !strstr(s, "desktop"))
		return 0;
	int n = 0, d = 0;
	const char *x = s;
	/* 問現在在哪：現在在第幾個桌面、目前在哪個桌面、有幾個桌面 */
	if (eq_any(s, QL("現在在第幾個桌面", "目前在第幾個桌面", "現在是第幾個桌面", "目前是第幾個桌面", "我在第幾個桌面", "我現在在第幾個桌面", "我在哪個桌面", "現在在哪個桌面",
	                 "目前在哪個桌面", "現在是哪個桌面", "第幾個桌面", "現在桌面是第幾個", "現在在桌面幾", "目前在桌面幾", "現在是桌面幾", "目前的桌面是第幾個",
	                 "現在在第幾個虛擬桌面", "現在在第幾個工作區", "目前在第幾個工作區", "在第幾個桌面", "現在在哪一個桌面", "我在哪一個桌面",
	                 "whichdesktopamiin", "whatdesktopami", "currentdesktop", "whichworkspace", "whatworkspaceami")) ) {
		set_tool(p, "desktop", "{\"action\":\"current\"}");
		return 1;
	}
	if (eq_any(s, QL("有幾個桌面", "共有幾個桌面", "總共有幾個桌面", "目前有幾個桌面", "現在有幾個桌面", "桌面有幾個", "有多少個桌面", "有多少桌面", "howmanydesktops"))) {
		set_tool(p, "desktop", "{\"action\":\"count\"}");
		return 1;
	}
	if (eq_any(s, QL("桌面總覽", "開啟桌面總覽", "打開桌面總覽", "顯示桌面總覽", "看桌面總覽", "開桌面總覽", "顯示所有桌面", "看所有桌面", "看看所有桌面", "所有桌面",
	                 "顯示全部桌面", "全部桌面", "桌面全覽", "工作區總覽", "desktopoverview", "workspaceoverview"))) {
		set_tool(p, "desktop", "{\"action\":\"overview\"}");
		return 1;
	}
	if (eq_any(s, QL("新增桌面", "新增一個桌面", "增加桌面", "增加一個桌面", "多開一個桌面", "加一個桌面", "再加一個桌面", "多一個桌面", "建立新桌面", "開新桌面", "新增虛擬桌面"))) {
		set_tool(p, "desktop", "{\"action\":\"add\"}");
		return 1;
	}
	/* 在所有桌面顯示（這個視窗） */
	{
		const char *y = s;
		eat_any(&y, QL("把這個視窗", "把視窗", "把目前的視窗", "把這個", "讓這個視窗", "讓視窗", "讓這個", "這個視窗", "目前的視窗", "視窗"));
		int off = eat_any(&y, QL("取消", "不要", "不再", "關閉", "關掉"));
		const char *z = y;
		if (eat_any(&z, QL("在所有桌面都顯示", "在所有桌面顯示", "在每個桌面都顯示", "在每個桌面顯示", "所有桌面都顯示", "所有桌面顯示", "顯示在所有桌面", "顯示在每個桌面",
		                   "出現在所有桌面", "固定在所有桌面", "釘在所有桌面", "在所有桌面都出現", "在所有工作區顯示", "在所有虛擬桌面顯示", "在所有桌面")) && !*z) {
			set_tool(p, "desktop", off ? "{\"action\":\"unstick\"}" : "{\"action\":\"stick\"}");
			return 1;
		}
	}
	/* 移動視窗：把這個視窗移到桌面三、移到下一個桌面 */
	{
		const char *y = s;
		eat_any(&y, QL("把這個視窗", "把視窗", "把目前的視窗", "把現在的視窗", "把這個", "把它", "這個視窗", "目前的視窗", "視窗"));
		if (eat_any(&y, QL("移動到", "移到", "搬到", "送到", "丟到", "放到", "挪到", "移去", "搬去", "送去", "moveto", "movethiswindowto", "sendto"))) {
			const char *z = y;
			if (desk_number(&z, &n) && !*z) { set_tool(p, "desktop", "{\"action\":\"move\",\"n\":%d}", n); return 1; }
			z = y;
			if (desk_step(&z, &d) && !*z) { set_tool(p, "desktop", "{\"action\":\"move_step\",\"n\":%d}", d); return 1; }
			z = y;
			if (eat_any(&z, QL("新的桌面", "新桌面", "新的虛擬桌面")) && !*z) { set_tool(p, "desktop", "{\"action\":\"move_new\"}"); return 1; }
		}
	}
	/* 切換：切到第二個桌面、到桌面三、下一個桌面 */
	eat_any(&x, QL("切換到", "切換至", "切換去", "切換", "切到", "切去", "換到", "換去", "跳到", "跳去", "回到", "前往", "轉到", "去到", "到", "去", "switchto", "goto", "jumpto"));
	{
		const char *z = x;
		if (desk_number(&z, &n) && (!*z || eq_any(z, QL("去", "看看", "那邊")))) { set_tool(p, "desktop", "{\"action\":\"goto\",\"n\":%d}", n); return 1; }
		z = x;
		if (desk_step(&z, &d) && !*z) { set_tool(p, "desktop", "{\"action\":\"step\",\"n\":%d}", d); return 1; }
	}
	return 0;
}

/* 執行：呼叫 pomelo-msg。回傳要告訴使用者的話（malloc） */
static char *desktop_tool(J *args)
{
	const char *act = jstr(jget(args, "action"));
	int n = (int)jnum(jget(args, "n"), 0);
	char m[256], out[64] = "";
	if (!act) return strdup("不知道要做什麼");
	char *c1[] = { "pomelo-msg", "workspace", "count", NULL };
	int rc = run_capture(c1, out, sizeof out);
	int count = atoi(out);
	if (rc == 127) return strdup("這台電腦沒有多桌面功能（找不到 pomelo-msg，需要 Pomelo 的畫面核心）");
	if (rc != 0 || count < 1) return strdup("現在的畫面環境沒有多桌面功能（要在 Pomelo 桌面上才有）");
	char cur[64] = "";
	char *c2[] = { "pomelo-msg", "workspace", "current", NULL };
	run_capture(c2, cur, sizeof cur);
	int now = atoi(cur);
	if (!strcmp(act, "current")) { snprintf(m, sizeof m, "現在在桌面 %d（一共有 %d 個桌面）", now, count); return strdup(m); }
	if (!strcmp(act, "count")) { snprintf(m, sizeof m, "一共有 %d 個桌面，現在在桌面 %d", count, now); return strdup(m); }
	if (!strcmp(act, "overview")) { char *c[] = { "pomelo-msg", "overview", NULL }; run_capture(c, NULL, 0); return strdup("已打開桌面總覽"); }
	if (!strcmp(act, "add")) {
		if (count >= 10) return strdup("桌面最多 10 個，不能再新增了");
		char *c[] = { "pomelo-msg", "workspace", "add", NULL };
		run_capture(c, NULL, 0);
		snprintf(m, sizeof m, "已新增桌面，現在有 %d 個桌面", count + 1);
		return strdup(m);
	}
	if (!strcmp(act, "stick") || !strcmp(act, "unstick")) {
		char *c[] = { "pomelo-msg", "workspace", (char *)act, NULL };
		run_capture(c, NULL, 0);
		return strdup(!strcmp(act, "stick") ? "好，這個視窗會在所有桌面顯示" : "好，這個視窗只在目前的桌面顯示");
	}
	char arg[16];
	if (!strcmp(act, "step") || !strcmp(act, "move_step")) {
		int to = now + (n < 0 ? -1 : 1);
		if (to < 1 || to > count) { snprintf(m, sizeof m, "已經是%s一個桌面了（一共 %d 個）", n < 0 ? "第" : "最後", count); return strdup(n < 0 ? "已經是第一個桌面了" : m); }
		n = to;
		act = !strcmp(act, "step") ? "goto" : "move";
	}
	if (!strcmp(act, "move_new")) {
		if (count >= 10) return strdup("桌面最多 10 個，不能再新增了");
		char *c[] = { "pomelo-msg", "workspace", "add", NULL };
		run_capture(c, NULL, 0);
		n = count + 1; count++;
		act = "move";
	}
	if (!strcmp(act, "goto") || !strcmp(act, "move")) {
		if (n < 1 || n > count) { snprintf(m, sizeof m, "只有 %d 個桌面，沒有桌面 %d", count, n); return strdup(m); }
		snprintf(arg, sizeof arg, "%d", n);
		char *c[] = { "pomelo-msg", "workspace", (char *)act, arg, NULL };
		run_capture(c, NULL, 0);
		snprintf(m, sizeof m, !strcmp(act, "goto") ? "已切換到桌面 %d" : "已把目前的視窗移到桌面 %d", n);
		return strdup(m);
	}
	return strdup("不知道要做什麼");
}

/* ---- 行事曆：「明天下午三點開會」「下週一早上九點看醫生」「我今天有什麼行程」「下週有什麼事」 ----------
 * 只認「日期＋幾點＋事情」或明確說「行程／行事曆」的句子；寫入與查詢都交給 pomelo-calendar 的命令列
 * （--add、--list --json，見 docs/行事曆.md），這裡只負責聽懂時間。解析本身不動任何東西（quick_parse 會被重複呼叫）。 */

typedef struct { int ok; struct tm d; int has_range; int range_days; int wd_only; char label[48]; } QCalDate;
static int cal_month_days_left(struct tm *t);

static int qcal_wday(const char *x, int *wd, int *len)
{
	static const char *const pre[] = { "星期", "禮拜", "礼拜", "週", "周", NULL };
	static const char *const dn[] = { "日", "一", "二", "三", "四", "五", "六", "天" };
	for (int i = 0; pre[i]; i++) {
		size_t l = strlen(pre[i]);
		if (strncmp(x, pre[i], l)) continue;
		for (int d = 0; d < 8; d++) if (!strncmp(x + l, dn[d], 3)) { *wd = d == 7 ? 0 : d; *len = (int)(l + 3); return 1; }
	}
	return 0;
}

static void qcal_day_label(char *out, size_t n, const struct tm *t, const char *prefix)
{
	static const char *const wn[] = { "日", "一", "二", "三", "四", "五", "六" };
	snprintf(out, n, "%s%d 月 %d 日（週%s）", prefix, t->tm_mon + 1, t->tm_mday, wn[t->tm_wday]);
}

/* 日期：吃掉開頭的說法，*px 往後移。list = 1：也接受「這週」「下週」「這個月」這種範圍 */
static int qcal_date(const char **px, QCalDate *r, int list)
{
	const char *x = *px;
	time_t now = time(NULL);
	struct tm t;
	localtime_r(&now, &t);
	t.tm_hour = 12; t.tm_min = 0; t.tm_sec = 0; t.tm_isdst = -1;
	memset(r, 0, sizeof *r);
	int off = -1, wd, l;
	if (eat_any(&x, QL("大後天", "大后天"))) off = 3;
	else if (eat_any(&x, QL("後天", "后天"))) off = 2;
	else if (eat_any(&x, QL("明天", "明日"))) off = 1;
	else if (eat_any(&x, QL("今天", "今日", "今晚", "今早", "今晨"))) off = 0;
	if (off >= 0) {
		t.tm_mday += off;
		mktime(&t);
		r->d = t;
		r->ok = 1;
		r->range_days = 1;
		snprintf(r->label, sizeof r->label, "%s", off == 0 ? "今天" : off == 1 ? "明天" : off == 2 ? "後天" : "大後天");
		*px = x;
		return 1;
	}
	int weeks = -1;
	if (eat_any(&x, QL("下下", "下下個"))) weeks = 2;
	else if (eat_any(&x, QL("下個", "下个", "下"))) weeks = 1;
	else if (eat_any(&x, QL("這個", "这个", "這", "这", "本"))) weeks = 0;
	if (weeks >= 0) {
		if (qcal_wday(x, &wd, &l)) {   /* 下週一、這週五 */
			x += l;
			int dow = t.tm_wday == 0 ? 7 : t.tm_wday;          /* 週一 = 1 … 週日 = 7 */
			int want = wd == 0 ? 7 : wd;
			t.tm_mday += weeks * 7 + (want - dow);
			mktime(&t);
			r->d = t; r->ok = 1; r->range_days = 1;
			qcal_day_label(r->label, sizeof r->label, &t, "");
			*px = x;
			return 1;
		}
		if (list) {
			const char *y = x;
			if (eat_any(&y, QL("星期", "禮拜", "礼拜", "週", "周")) && !strncmp(y, "末", 3)) return 0;
			int dow = t.tm_wday == 0 ? 7 : t.tm_wday;
			if (eat_any(&x, QL("星期", "禮拜", "礼拜", "週", "周"))) {
				if (weeks == 0) { r->range_days = 8 - dow; snprintf(r->label, sizeof r->label, "這週"); }
				else { t.tm_mday += weeks * 7 - (dow - 1); mktime(&t); r->range_days = 7; snprintf(r->label, sizeof r->label, weeks == 1 ? "下週" : "下下週"); }
				r->d = t; r->ok = 1; r->has_range = 1;
				*px = x;
				return 1;
			}
			if (eat_any(&x, QL("月", "個月", "个月"))) {
				if (weeks == 0) { r->range_days = cal_month_days_left(&t); snprintf(r->label, sizeof r->label, "這個月"); }
				else {
					t.tm_mon += weeks; t.tm_mday = 1; mktime(&t);
					r->range_days = cal_month_days_left(&t);
					snprintf(r->label, sizeof r->label, weeks == 1 ? "下個月" : "下下個月");
				}
				r->d = t; r->ok = 1; r->has_range = 1;
				*px = x;
				return 1;
			}
		}
		return 0;
	}
	if (qcal_wday(x, &wd, &l)) {   /* 週五：最近的那一天 */
		x += l;
		t.tm_mday += (wd - t.tm_wday + 7) % 7;
		mktime(&t);
		r->d = t; r->ok = 1; r->range_days = 1; r->wd_only = 1;
		qcal_day_label(r->label, sizeof r->label, &t, "");
		*px = x;
		return 1;
	}
	int v, v2;
	if ((l = qnum(x, &v)) && v >= 1 && v <= 12) {   /* 11 月 20 日 */
		const char *y = x + l;
		if (eat_any(&y, QL("月")) && (l = qnum(y, &v2)) && v2 >= 1 && v2 <= 31) {
			y += l;
			if (!eat_any(&y, QL("日", "號", "号"))) y = y;
			struct tm u = t;
			u.tm_mon = v - 1; u.tm_mday = v2;
			if (mktime(&u) < now - 86400) u.tm_year++;
			mktime(&u);
			if (u.tm_mon != v - 1) return 0;
			r->d = u; r->ok = 1; r->range_days = 1;
			qcal_day_label(r->label, sizeof r->label, &u, "");
			*px = y;
			return 1;
		}
	}
	if ((l = qnum(x, &v)) && v >= 1 && v <= 31) {   /* 20 號 */
		const char *y = x + l;
		if (eat_any(&y, QL("號", "号", "日"))) {
			struct tm u = t;
			u.tm_mday = v;
			if (mktime(&u) < now - 86400) { u = t; u.tm_mon++; u.tm_mday = v; mktime(&u); }
			if (u.tm_mday != v) return 0;
			r->d = u; r->ok = 1; r->range_days = 1;
			qcal_day_label(r->label, sizeof r->label, &u, "");
			*px = y;
			return 1;
		}
	}
	if (list && eat_any(&x, QL("最近", "接下來", "接下来", "這幾天", "这几天", "近期", "未來幾天", "未来几天"))) {
		r->d = t; r->ok = 1; r->has_range = 1; r->range_days = 7;
		snprintf(r->label, sizeof r->label, "接下來七天");
		*px = x;
		return 1;
	}
	return 0;
}

/* 幾點：早上九點、下午三點半、晚上七點 30 分、15:30。回傳 1 並設 *h、*m */
static int qcal_time(const char **px, int *h, int *m)
{
	const char *x = *px;
	int period = -1;   /* 0 凌晨、1 早上、2 中午、3 下午、4 晚上 */
	if (eat_any(&x, QL("凌晨", "半夜"))) period = 0;
	else if (eat_any(&x, QL("早上", "早晨", "上午", "早"))) period = 1;
	else if (eat_any(&x, QL("中午"))) period = 2;
	else if (eat_any(&x, QL("下午", "午後", "午后"))) period = 3;
	else if (eat_any(&x, QL("傍晚", "晚上", "晚間", "晚间", "夜裡", "夜里", "晚"))) period = 4;
	int v, l = qnum(x, &v);
	if (!l || v > 24) return 0;
	x += l;
	int hh = v, mm = 0;
	if (*x == ':') {   /* 15:30 */
		int mv, ml = qnum(x + 1, &mv);
		if (!ml || mv > 59) return 0;
		mm = mv;
		x += 1 + ml;
	} else if (eat_any(&x, QL("點鐘", "点钟", "點", "点", "時", "时"))) {
		if (eat(&x, "半")) mm = 30;
		else if (eat(&x, "整")) mm = 0;
		else if (eat(&x, "一刻")) mm = 15;
		else if (eat(&x, "三刻")) mm = 45;
		else {
			int mv, ml = qnum(x, &mv);
			if (ml && mv <= 59) {
				const char *y = x + ml;
				if (eat_any(&y, QL("分"))) { mm = mv; x = y; }
				else if (ml >= 2 && ml <= 3) { mm = mv; x += ml; }   /* 3點30 */
			}
		}
	} else return 0;
	if (period == 3 || period == 4) { if (hh < 12) hh += 12; }
	else if (period == 2) { if (hh < 11) hh += 12; }
	else if (period < 0 && hh >= 1 && hh <= 6) hh += 12;   /* 沒說早晚的「三點」：多半是下午 */
	if (hh > 24 || (hh == 24 && mm)) return 0;
	*h = hh % 24; *m = mm;
	*px = x;
	return 1;
}

static int cal_month_days_left(struct tm *t)
{
	struct tm u = *t;
	u.tm_mon++; u.tm_mday = 1;
	time_t a = mktime(t), b = mktime(&u);
	int n = (int)((b - a) / 86400 + 0.5);
	return n < 1 ? 1 : n;
}

static int q_calendar(const char *s, QPlan *p)
{
	const char *x = s;
	/* ---- 查詢：「我今天有什麼行程」「下週有什麼事」「明天行程」 ---- */
	int asks = strstr(s, "有什麼") || strstr(s, "有哪些") || strstr(s, "有沒有") || strstr(s, "是什麼") || strstr(s, "有什么") || strstr(s, "有没有") || strstr(s, "有哪些");
	int thing = strstr(s, "行程") || strstr(s, "行事曆") || strstr(s, "行事历") || strstr(s, "事情") || strstr(s, "什麼事") || strstr(s, "什么事") ||
	            strstr(s, "安排") || strstr(s, "活動") || strstr(s, "活动") || strstr(s, "會議") || strstr(s, "会议") || strstr(s, "有事");
	QCalDate d;
	if (thing && (asks || strstr(s, "行程") || strstr(s, "行事曆"))) {
		const char *y = x;
		eat_any(&y, QL("我", "查", "看", "看看", "查查"));
		if (qcal_date(&y, &d, 1) || (eat_any(&y, QL("我")), qcal_date(&y, &d, 1))) {
			eat_any(&y, QL("的"));
			/* 剩下的只能是「有什麼行程」這類字，不能還有別的事（「明天有什麼好吃的」交給模型） */
			static const char *const rest[] = { "有什麼", "有什么", "有哪些", "有沒有", "有没有", "是什麼", "是什么", "還有什麼", "还有什么", "有", "行程", "行事曆", "行事历",
			                                    "事情", "什麼事", "什么事", "事", "安排", "活動", "活动", "會議", "会议", "約", "约", "的", "要", "需要", "待辦", "待办",
			                                    "嗎", "呢", "呀", "排程", "之類的", "計畫", "计划", "計劃", NULL };
			const char *z = y;
			int any = 0;
			while (*z) {
				size_t best = 0;
				for (int i = 0; rest[i]; i++) { size_t l = strlen(rest[i]); if (l > best && !strncmp(z, rest[i], l)) best = l; }
				if (!best) { any = -1; break; }
				any = 1;
				z += best;
			}
			if (any >= 0 && thing) {
				char f[16], t2[16];
				struct tm a = d.d, b = d.d;
				strftime(f, sizeof f, "%Y-%m-%d", &a);
				b.tm_mday += d.range_days - 1;   /* pomelo-calendar 的 --to 只給日期時含那一天 */
				mktime(&b);
				strftime(t2, sizeof t2, "%Y-%m-%d", &b);
				set_tool(p, "calendar", "{\"action\":\"list\",\"from\":\"%s\",\"to\":\"%s\",\"label\":%s}", f, t2, jq(d.label));
				return 1;
			}
		}
	}
	/* ---- 新增：「明天下午三點開會」「新增行程 下週一早上九點看醫生」 ---- */
	int verb = 0;
	static const char *const cmd_pre[] = { "提醒我", "叫我", "新增行程", "新增一個行程", "新增", "加入行事曆", "加到行事曆", "加進行事曆", "加入行程", "加一個行程", "加個行程",
	                                      "安排行程", "安排", "排一個", "排個", "預約", "预约", "記得", "记得", "行事曆", "行程", "約", NULL };
	for (const char *const *c = cmd_pre; *c; c++) if (!strncmp(x, *c, strlen(*c))) { x += strlen(*c); verb = 1; break; }
	if (verb) { eat_any(&x, QL("一個", "一个", "個", "个")); eat_any(&x, QL("：", ":")); }
	if (!qcal_date(&x, &d, 0)) return 0;
	int h = 0, m = 0, has_time = 0;
	eat_any(&x, QL("的"));
	if (qcal_time(&x, &h, &m)) has_time = 1;
	else if (!verb) return 0;                  /* 沒有幾點、也沒說要加行程：不是我們的事 */
	/* 事情：去掉開頭的「要」「去」「有」等 */
	for (int again = 1; again;) {
		again = 0;
		const char *before = x;
		eat_any(&x, QL("我要", "我有", "我", "要去", "要", "去", "有一個", "有一个", "有個", "有个", "有", "的", "，", "、"));
		again = x != before;
	}
	char title[200];
	snprintf(title, sizeof title, "%s", x);
	size_t tl = strlen(title);
	static const char *const tail[] = { "的行程", "行程", "到行事曆", "到行事历", "加入行事曆", "加到行事曆", "記到行事曆", "記錄", "的提醒", NULL };
	for (int i = 0; tail[i]; i++) { size_t l = strlen(tail[i]); if (tl > l && !strcmp(title + tl - l, tail[i])) { title[tl - l] = 0; tl -= l; i = -1; } }
	if (tl < 3 || tl > 150) return 0;                                    /* 沒有事情可記 */
	if (strstr(title, "嗎") || strstr(title, "什麼") || strstr(title, "天氣") || strstr(title, "幾點") || strstr(title, "怎麼")) return 0;   /* 問句：交給模型 */
	char start[40];
	struct tm a = d.d;
	if (has_time) {
		a.tm_hour = h; a.tm_min = m; a.tm_isdst = -1;
		if (d.wd_only && mktime(&a) < time(NULL)) { a.tm_mday += 7; mktime(&a); }   /* 「週五下午兩點」今天已經過了：說的是下個週五 */
		strftime(start, sizeof start, "%Y-%m-%d %H:%M", &a);
	}
	else strftime(start, sizeof start, "%Y-%m-%d", &a);
	set_tool(p, "calendar", "{\"action\":\"add\",\"title\":%s,\"start\":\"%s\",\"allday\":%d}", jq(title), start, has_time ? 0 : 1);
	return 1;
}

/* 顯卡（pomelo-gpu，唯讀）：「顯卡使用多少」「有幾張顯卡」「顯示記憶體還剩多少」「顯卡溫度多少」「現在載入了哪些模型」「GPU 在跑什麼」。
 * 整句比對（不是關鍵字），所以「顯卡驅動怎麼裝」「顯示記憶體是什麼」會交給模型。一律走 run_command：小幫手要先有「允許執行指令」，每次都會跳確認視窗說明要執行什麼；
 * pomelo-gpu 只讀取、不改任何設定。要放在 q_status 之前，不然「顯示記憶體還剩多少」會被當成一般的記憶體問題。 */
static int q_gpu(const char *s, QPlan *p)
{
	const char *x = s;
	for (int k = 0; k < 4 && eat_any(&x, QL("請問", "請幫我", "可以幫我", "可以帮我", "幫我", "帮我", "請", "请", "小柚", "查一下", "看一下", "查查", "看看", "一下", "現在", "目前", "我的", "這台電腦", "这台电脑", "電腦", "电脑", "我")); k++) {}
	const struct { const char *cmd; const char *const *say; } t[] = {
		{ "pomelo-gpu --summary",
		  QL("顯卡使用多少", "顯卡用了多少", "顯卡使用率", "顯卡使用率多少", "顯卡使用情況", "顯卡狀況", "顯卡狀態", "顯卡怎麼樣", "顯卡忙不忙", "顯卡負載", "顯卡負載多少",
		     "顯示卡使用多少", "顯示卡使用率", "顯示卡狀況", "gpu使用多少", "gpu使用率", "gpu使用率多少", "gpu狀況", "gpu狀態", "gpu負載", "gpu用了多少",
		     "顯示記憶體還剩多少", "顯示記憶體剩多少", "顯示記憶體用了多少", "顯示記憶體使用多少", "顯示記憶體使用量", "顯示記憶體使用率", "顯示記憶體夠不夠", "顯存還剩多少", "顯存用了多少", "顯存使用率",
		     "vram還剩多少", "vram用了多少", "vram使用多少", "vram使用率", "顯卡溫度多少", "顯卡溫度", "顯卡幾度", "顯卡熱不熱", "顯卡會不會太熱", "顯卡溫度正常", "gpu溫度多少", "gpu溫度", "gpu幾度",
		     "显卡使用多少", "显卡使用率", "显存还剩多少", "显卡温度", "gpuusage", "gpuutilization", "howbusyisthegpu", "gputemperature", "vramusage", "howmuchvramisleft", "howmuchvramisfree") },
		{ "pomelo-gpu --list",
		  QL("有幾張顯卡", "有幾張顯示卡", "有幾個顯卡", "有幾顆顯卡", "有幾張gpu", "有幾個gpu", "有幾顆gpu", "有哪些顯卡", "有什麼顯卡", "顯卡型號", "顯卡是什麼型號", "用的是什麼顯卡", "裝了什麼顯卡",
		     "有幾张显卡", "howmanygpus", "howmanygpusdoihave", "whatgpudoihave", "whatgpuisinstalled", "listgpus") },
		{ "pomelo-gpu --models",
		  QL("載入了哪些模型", "載入了什麼模型", "載入哪些模型", "顯卡裡有哪些模型", "顯卡上有哪些模型", "顯卡載入了哪些模型", "gpu載入了哪些模型", "gpu上有哪些模型", "哪些模型在顯卡上", "有哪些模型在跑",
		     "哪些模型正在跑", "有跑什麼模型", "有跑哪些模型", "裝了哪些模型", "有哪些ai模型", "已載入哪些模型", "载入了哪些模型", "whatmodelsareloaded", "whichmodelsareloaded", "whatmodelsareonthegpu", "whatmodelsarerunning") },
		{ "pomelo-gpu --processes",
		  QL("gpu在跑什麼", "gpu在跑什麼程式", "gpu在做什麼", "gpu在忙什麼", "gpu被誰用", "誰在用gpu", "誰在用顯卡", "哪個程式在用顯卡", "哪些程式在用顯卡", "什麼程式在用顯卡", "顯卡在跑什麼", "顯卡在做什麼",
		     "顯卡在忙什麼", "顯卡被誰用", "誰佔用了顯卡", "誰佔用顯卡", "誰佔用了gpu", "誰佔用gpu", "gpu在跑什么", "显卡在跑什么", "whatisthegpudoing", "whatisusingthegpu", "whatsrunningonthegpu", "whoisusingthegpu") },
	};
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
		for (const char *const *w = t[i].say; *w; w++) {        /* 每個說法都試（有的說法是另一個的開頭：「顯卡使用率」與「顯卡使用率多少」） */
			const char *y = x;
			if (!eat(&y, *w)) continue;
			eat_any(&y, QL("了", "一下", "吧", "嗎", "吗", "呢", "啊", "呀"));
			if (*y) continue;
			set_tool(p, "run_command", "{\"command\":\"%s\"}", t[i].cmd);
			return 1;
		}
	return 0;
}

#include "quick-ctl.c"
#include "quick-av.c"
#include "quick-doc.c"
#include "quick-compose.c"

#include "quick-lex.c"

/* 繁體中文（標準中文）的比對；其他語言先換成標準中文再來這裡（quick-lex.c） */
static int quick_parse0(const char *q, QPlan *p)
{
	memset(p, 0, sizeof *p);
	char s[1024];
	qnorm(q, s, sizeof s);
	if (!s[0] || strlen(s) > 300) return 0;
	return q_pending(q, s, p) || q_follow(s, p) || q_doc(q, p) || q_desktop(s, p) || q_chat(s, p) || q_time(s, p) || q_date(s, p) || q_mute(s, p) || q_media(s, p) ||
	       q_settings(s, p) || q_toggle(s, p) || q_volume(s, p) || q_brightness(s, p) || q_saver(s, p) || q_lock(s, p) || q_power(s, p) || q_shot(s, p) ||
	       q_pose(s, p) || q_timer(s, p) || q_calendar(s, p) || q_weather(s, p) || q_convert(s, p) || q_calc(s, p) || q_hostdoc_issues(s, p) || q_virus(q, s, p) || q_ctl(q, s, p) || q_failed_logins(s, p) || q_vpn(s, p) || q_cluster(s, p) || q_netscan(s, p) || q_gpu(s, p) || q_backup(s, p) || q_packets(s, p) || q_intrusion(s, p) || q_hostdoc(s, p) || q_doctor(s, p) || q_firewall(s, p) || q_check(s, p) ||
	       q_status(s, p) || q_info(s, p) || q_pkg_have(s, p) || q_package(q, p) ||
	       q_append(q, p) || q_window(s, p) || q_file(s, p) || q_app(s, p) || q_named_file(s, p) || q_find(s, p) || q_url(s, p);
}

static int quick_parse(const char *q, QPlan *p)
{
	return qlex_first(q, p) || quick_parse0(q, p) || qlex_parse(q, p);
}

static int quick_enabled(void) { return pm_conf_int("assistant.quick", 1); }

/* 會不會走快速通道（模型還沒下載時，用來決定要不要讓小柚接這句話） */
static int quick_would(const char *q)
{
	static QPlan tmp;
	return quick_enabled() && quick_parse(q, &tmp);
}

/* 動作的結果直接拿來回答時，講得口語一點 */
static char *direct_reply(const char *tool, const char *r)
{
	if (!strcmp(tool, "web_search")) return strdup(_("已在瀏覽器開啟搜尋頁面，請看瀏覽器。"));
	const char *no = "使用者不同意，";   /* 在確認視窗按了取消（繁體中文原文的說法；別的語言直接顯示翻譯後的結果） */
	if (!strncmp(r, no, strlen(no))) {
		char m[300];
		snprintf(m, sizeof m, "好，%s。", r + strlen(no));
		return strdup(m);
	}
	if (!strcmp(tool, "open_file") && !tool_failed && !tool_denied && strrchr(r, '/')) {   /* 只顯示檔名，不顯示整串路徑 */
		char m[600];
		snprintf(m, sizeof m, _("已開啟 %s"), strrchr(r, '/') + 1);
		return strdup(m);
	}
	return strdup(r);
}

/* 行事曆工具（只給快速通道用，不開放給模型）：呼叫 pomelo-calendar 命令列，參數用 argv 傳，不經過 shell */
static char *calendar_tool(J *args)
{
	const char *act = jstr(jget(args, "action"));
	static const char *const wn[] = { "日", "一", "二", "三", "四", "五", "六" };
	char m[2400], out[65536];
	if (!act) return strdup("不知道要做什麼");
	if (!strcmp(act, "add")) {
		const char *title = jstr(jget(args, "title")), *start = jstr(jget(args, "start"));
		int allday = (int)jnum(jget(args, "allday"), 0);
		if (!title || !start) return strdup("缺少標題或時間");
		char rem[16] = "", dur[16] = "";
		int rm = pm_conf_int("calendar.remind", 10);
		snprintf(dur, sizeof dur, "%d", pm_conf_int("calendar.duration", 60));
		if (!allday && rm >= 0) snprintf(rem, sizeof rem, "%dm", rm);
		char *argv[16];
		int n = 0;
		argv[n++] = "pomelo-calendar"; argv[n++] = "--add"; argv[n++] = (char *)title; argv[n++] = "--start"; argv[n++] = (char *)start;
		if (allday) argv[n++] = "--allday"; else { argv[n++] = "--duration"; argv[n++] = dur; }
		if (rem[0]) { argv[n++] = "--remind"; argv[n++] = rem; }
		argv[n] = NULL;
		int rc = run_capture(argv, out, sizeof out);
		if (rc == 127) return strdup("找不到 pomelo-calendar（行事曆還沒安裝）");
		if (rc != 0) return strdup("沒能加進行事曆（行事曆檔案寫不進去）");
		int y, mo, d, h = 0, mi = 0;
		sscanf(start, "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi);
		struct tm t = { .tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d, .tm_hour = 12, .tm_isdst = -1 };
		mktime(&t);
		if (allday) snprintf(m, sizeof m, "好，已把「%s」加進行事曆：%d 月 %d 日（週%s）全天。", title, mo, d, wn[t.tm_wday]);
		else snprintf(m, sizeof m, "好，已把「%s」加進行事曆：%d 月 %d 日（週%s）%02d:%02d%s。", title, mo, d, wn[t.tm_wday], h, mi, rem[0] ? "，會提前提醒你" : "");
		return strdup(m);
	}
	if (!strcmp(act, "list")) {
		const char *from = jstr(jget(args, "from")), *to = jstr(jget(args, "to")), *label = jstr(jget(args, "label"));
		if (!from || !to) return strdup("缺少日期");
		char *argv[] = { "pomelo-calendar", "--list", "--from", (char *)from, "--to", (char *)to, "--json", NULL };
		int rc = run_capture(argv, out, sizeof out);
		if (rc == 127) return strdup("找不到 pomelo-calendar（行事曆還沒安裝）");
		if (rc != 0) return strdup("讀不到行事曆");
		J *arr = jparse(out);
		int n = 0;
		while (jat(arr, n)) n++;
		/* pomelo-calendar --to 只給日期時含那一天；這裡的 to 是「排他」的下一天，所以往前一天算不到的情況交給 --list 自己判斷 */
		if (!n) { snprintf(m, sizeof m, "%s沒有行程。", label ? label : "這段時間"); jfree(arr); return strdup(m); }
		size_t o = (size_t)snprintf(m, sizeof m, "%s有 %d 個行程：", label ? label : "這段時間", n);
		for (int i = 0; i < n && i < 12 && o < sizeof m - 200; i++) {
			J *e = jat(arr, i);
			const char *t = jstr(jget(e, "title")), *st = jstr(jget(e, "start")), *loc = jstr(jget(e, "location"));
			int ad = (int)jnum(jget(e, "allday"), 0);
			int mo = 0, d = 0, h = 0, mi = 0, y = 0;
			if (st) sscanf(st, "%d-%d-%d", &y, &mo, &d);
			if (st && strchr(st, 'T')) sscanf(strchr(st, 'T') + 1, "%d:%d", &h, &mi);
			char when[48];
			if (ad) snprintf(when, sizeof when, "%d/%d 全天", mo, d);
			else snprintf(when, sizeof when, "%d/%d %02d:%02d", mo, d, h, mi);
			o += (size_t)snprintf(m + o, sizeof m - o, "\n· %s　%s%s%s%s", when, t ? t : "", loc && *loc ? "（" : "", loc && *loc ? loc : "", loc && *loc ? "）" : "");
		}
		if (n > 12) snprintf(m + o, sizeof m - o, "\n…還有 %d 個。", n - 12);
		jfree(arr);
		return strdup(m);
	}
	return strdup("不知道要做什麼");
}

/* 在 ask_thread 裡呼叫：處理了就回傳 1 */
static int quick_handle(const char *q)
{
	static QPlan p;
	q_miss[0] = 0;
	int hit = quick_enabled() && quick_parse(q, &p);
	qpend_path[0] = 0;   /* 「要加上什麼？」只等下一句話 */
	if (!hit) {
		if (!q_miss[0] || brain_ready()) return 0;
		add_msg(R_ASSISTANT, q_miss, NULL, NULL, NULL);
		return 1;
	}
	if (p.pend[0]) { snprintf(qpend_path, sizeof qpend_path, "%s", p.pend); qpend_at = pm_now_ms(); }
	if (p.used_list) { pthread_mutex_lock(&lock); qlist_n = 0; pthread_mutex_unlock(&lock); }   /* 加字只做一次，不要點兩下加兩次 */
	if (p.kind == Q_REPLY || p.kind == Q_LIST) {
		add_msg(R_ASSISTANT, p.reply, NULL, NULL, NULL);
		if (p.kind == Q_LIST) {
			pthread_mutex_lock(&lock);
			for (int i = 0; i < p.nfiles; i++) snprintf(qlist[i], sizeof qlist[i], "%s", p.files[i]);
			qlist_n = p.nfiles;
			qlist_at = pm_now_ms();
			qlist_msg = nmsgs - 1;
			qlist_append = p.list_append;
			snprintf(qlist_text, sizeof qlist_text, "%s", p.text);
			pthread_mutex_unlock(&lock);
		}
		return 1;
	}
	if (!strcmp(p.tool, "doc_create") && (p.draft[0] || p.query[0] || p.then_open || p.note[0])) return compose_run(&p);   /* 兩步以上：建立文件＋（查資料、請模型寫）＋開啟 */
	char id[48];
	snprintf(id, sizeof id, "quick-%ld", pm_now_ms());
	add_msg(R_TOOLCALL, NULL, id, p.tool, p.args);
	J *a = jparse(p.args);
	ctl_from_quick = !strncmp(p.tool, "pomelo_", 7);
	doc_from_quick = !strncmp(p.tool, "doc_", 4);   /* 文件工具的結果直接顯示給使用者（doctools.c） */
	tool_failed = tool_denied = 0;
	char *r = !strcmp(p.tool, "desktop") ? desktop_tool(a) : !strcmp(p.tool, "calendar") ? calendar_tool(a) : run_tool(p.tool, a);   /* 多桌面：pomelo-msg */
	doc_from_quick = 0;
	ctl_from_quick = 0;
	jfree(a);
	add_msg(R_TOOL, r, id, p.tool, NULL);
	quiet_last();
	if (!strcmp(p.tool, "search_files") && r[0] == '/') {
		/* 找到的檔案列成清單：點一下或說「第 2 個」就打開（跟「打開文件裡的…」一樣） */
		static char found[5][PATH_MAX];
		char list[5 * PATH_MAX / 4 + 256], *save = NULL, *tailnote = NULL;
		const char *home = getenv("HOME");
		size_t hl = home ? strlen(home) : 0, o = 0;
		int nf = 0;
		for (char *l = strtok_r(r, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
			if (*l != '/') { tailnote = l; continue; }
			if (nf < 5) snprintf(found[nf++], PATH_MAX, "%s", l);
			else if (!tailnote) tailnote = "（還有更多，可以說得更清楚一點）";
		}
		o = (size_t)snprintf(list, sizeof list, nf == 1 ? "找到了，要打開的話點一下，或說「第 1 個」：" : "找到這些，要開哪一個？（點一下，或說「第 2 個」）");
		for (int i = 0; i < nf && o < sizeof list; i++) {
			int in_home = hl && !strncmp(found[i], home, hl) && found[i][hl] == '/';
			o += (size_t)snprintf(list + o, sizeof list - o, "\n%d. %s%.300s", i + 1, in_home ? "~" : "", found[i] + (in_home ? hl : 0));
		}
		if (tailnote && o < sizeof list) snprintf(list + o, sizeof list - o, "\n%s", tailnote);
		add_msg(R_ASSISTANT, list, NULL, NULL, NULL);
		pthread_mutex_lock(&lock);
		for (int i = 0; i < nf; i++) snprintf(qlist[i], sizeof qlist[i], "%s", found[i]);
		qlist_n = nf;
		qlist_at = pm_now_ms();
		qlist_msg = nmsgs - 1;
		qlist_append = 0;
		qlist_text[0] = 0;
		pthread_mutex_unlock(&lock);
		free(r);
		return 1;
	}
	char *reply = direct_reply(p.tool, r);
	add_msg(R_ASSISTANT, reply, NULL, NULL, NULL);
	free(reply);
	free(r);
	return 1;
}

/* pomelo-assistant --quick-lang：每種語言一行（語言、支援程度 0 只有格式／1 部分／2 完整、說法條數） */
static int quick_lang_list(void)
{
	for (size_t i = 0; i < LEN(qlex_langs); i++) printf("%s\t%d\t%d\n", qlex_langs[i].lang, ql_level(qlex_langs[i].lang), qlex_langs[i].n);
	return 0;
}

/* pomelo-assistant --quick-test：每行一句，印出會怎麼處理（不執行） */
static int quick_test(void)
{
	char line[1024];
	static QPlan p;
	q_live = 1;   /* 跟回答問題時一樣判斷（沒有 X 連線，所以看不到文字編輯器開著的檔案） */
	while (fgets(line, sizeof line, stdin)) {
		line[strcspn(line, "\n")] = 0;
		if (!line[0] || line[0] == '#') continue;
		/* 測試用的前提：「@ctx 句子」＝剛診斷完、有兩個方案；「@av 句子」＝剛掃完、找到兩個檔案；「@run 句子」＝正在掃描 */
		memset(&hd_ctx, 0, sizeof hd_ctx); av.state = AV_IDLE; av.nhit = 0;
		char *sent = line;
		if (!strncmp(line, "@ctx ", 5)) { hd_ctx.np = 2; hd_ctx.at = pm_now_ms(); sent = line + 5; }
		else if (!strncmp(line, "@av ", 4)) { av.state = AV_DONE; av.nhit = 2; sent = line + 4; }
		else if (!strncmp(line, "@run ", 5)) { av.state = AV_RUN; sent = line + 5; }
		long t0 = pm_now_ms();
		int hit = quick_parse(sent, &p);
		long dt = pm_now_ms() - t0;
		if (!hit) printf("模型\t%s\n", line);
		else if (p.kind == Q_TOOL) {
			char cmd[1024];
			J *a = jparse(p.args);
			int has = tool_preview(p.tool, a, cmd, sizeof cmd);   /* 安裝／移除／電源／截圖：會執行的指令（這裡不執行） */
			jfree(a);
			char extra[800] = "";   /* 兩步以上的句型（quick-compose.c）：另外要做的事 */
			if (p.query[0]) snprintf(extra + strlen(extra), sizeof extra - strlen(extra), " ＋上網查「%s」", p.query);
			if (p.draft[0] && !p.query[0]) snprintf(extra + strlen(extra), sizeof extra - strlen(extra), " ＋模型起草「%s」", p.draft);
			if (p.then_open) snprintf(extra + strlen(extra), sizeof extra - strlen(extra), " ＋開啟");
			printf("快速\t%s\t→ %s %s%s%s%s（%ld ms）\n", line, p.tool, p.args, extra, has ? " 指令：" : "", has ? cmd : "", dt);
		}
		else {
			char r[2048];
			snprintf(r, sizeof r, "%s", p.reply);
			for (char *c = r; *c; c++) if (*c == '\n') *c = '|';
			printf("快速\t%s\t→ 回答：%s（%ld ms）\n", line, r, dt);
		}
	}
	return 0;
}

/* 用說的測試：pomelo-assistant --listen-test 錄音.wav…
 * 每個檔案印出：檔名、辨識原文、轉繁體後、校正同音字後、快速通道怎麼處理（模型＝交給模型）。
 * 檔名寫「-」：從標準輸入一行一行讀「辨識出來的原文」（測試轉繁體與校正會不會改壞原本對的句子） */
static int listen_test(int n, char **files)
{
	static QPlan p;
	q_live = 1;
	char line[2048];
	int from_stdin = n == 1 && !strcmp(files[0], "-");   /* 「-」：每一行當作辨識出來的原文（測試整理與校正） */
	for (int i = 0; from_stdin || i < n; i++) {
		char raw[2048], tidy[2048], fixed[2048], err[256] = "";
		if (from_stdin) {
			if (!fgets(line, sizeof line, stdin)) break;
			line[strcspn(line, "\n")] = 0;
			snprintf(raw, sizeof raw, "%s", line);
			files[0] = "-";
		} else if (lsn_transcribe(files[i], raw, sizeof raw, err, sizeof err)) { printf("%s\t失敗：%s\n", files[i], err); continue; }
		lsn_tidy(raw, tidy, sizeof tidy);
		snprintf(fixed, sizeof fixed, "%s", tidy);
		voice_fix(fixed, sizeof fixed);
		int hit = quick_parse(fixed, &p);
		printf("%s\t%s\t%s\t%s\t", from_stdin ? "-" : files[i], raw, tidy, fixed);
		if (!hit) printf("模型\n");
		else if (p.kind == Q_TOOL) printf("快速 %s %s\n", p.tool, p.args);
		else printf("快速 回答\n");
		fflush(stdout);
	}
	return 0;
}
