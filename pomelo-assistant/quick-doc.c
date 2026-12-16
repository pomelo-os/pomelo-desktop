/* SPDX-License-Identifier: GPL-3.0-or-later */
/* quick-doc.c — 快速通道：文件、試算表、簡報（由 quick.c 在 quick_parse 之前 #include；工具在 doctools.c）
 *
 * 只收「句型完全對得上、而且找得到那個文件」的說法，其他一律交給模型（寧可交給模型，也不要猜錯）：
 *   開啟：  「打開 報告.docx」「用試算表打開 開支.xlsx」「開啟開支表試算表」
 *   讀內容：「讀一下 報告.docx」「報告.docx 裡面寫什麼」「看一下簡報.pptx 有哪些頁」「看開支.xlsx 的 A1:D10」
 *   文件：  「把報告.docx 裡的「甲」改成「乙」」「在報告.docx 第 2 段後面加上「…」」「把報告.docx 第 3 段改成「…」」
 *           「刪除報告.docx 第 3 段」「在報告.docx 最後面加上「…」」
 *   試算表：「把開支.xlsx 的 B2 填 100」「開支.xlsx A1 到 A10 加總放 B1」「在開支.xlsx 新增一列：11/19、午餐、餐飲、120」
 *   簡報：  「在簡報.pptx 新增一頁，標題「…」，內容「…」」「把簡報.pptx 第 2 頁標題改成「…」」「刪除簡報.pptx 第 3 頁」
 *   建立：  「建立本月開支表」「建立空白試算表 成績」（要小柚「想內容」的，例如「寫一份關於…的文件」，交給模型）
 *   刪除：  「刪除報告.docx」「把開支表試算表丟到垃圾桶」；  還原：「還原剛剛刪掉的文件」「還原報告.docx」
 * 檔案要有文件類的副檔名，或句子裡說了「試算表」「簡報」「文件」而且找得到；光說「打開文件」是開「文件」資料夾（q_file）。
 * 所有會改東西的動作都由 doctools.c 跳確認視窗，這裡只決定「呼叫哪個工具、帶什麼參數」。 */

static int dq_ext_len(const char *s)
{
	static const char *const e[] = { ".docx", ".odt", ".xlsx", ".ods", ".pptx", ".odp", NULL };
	for (int i = 0; e[i]; i++) {
		size_t l = strlen(e[i]);
		if (!strncasecmp(s, e[i], l) && !isalnum((unsigned char)s[l])) return (int)l;
	}
	return 0;
}

/* 名稱字尾的種類詞 → 可能的格式：1 文件、2 試算表、4 簡報 */
static const struct { const char *w; int mask; } DQ_NOUN[] = {
	{ "試算表", 2 }, { "试算表", 2 }, { "表格", 2 }, { "簡報", 4 }, { "简报", 4 }, { "投影片", 4 }, { "文書", 1 }, { "文檔", 1 }, { "文档", 1 }, { "文件", 1 },
};

static const char *const *DQ_THIS = QL("這份", "這個", "這張", "那份", "那個", "那張", "剛剛那份", "剛剛那個", "剛才那份", "剛才那個", "剛剛的", "剛才的", "它",
	"目前的", "現在的", "剛剛建立的", "剛才建立的", "剛剛開啟的", "剛剛打開的", "這", "那", "该", "这份", "这个");

static int dq_mask_of_ext(const char *name)
{
	DfKind k = df_kind(name);
	return k == DF_NONE ? 0 : 1 << k;
}

/* 從 *px 開始找「文件名稱」：到文件的副檔名為止，或到「試算表／簡報／文件」這類詞為止。
 * 回傳 0 不是；1 找到（name 是名稱或路徑）。nounmask 是種類詞對應的格式（有副檔名時是那個格式）。*px 走到名稱後面。
 * 光說種類詞（沒有名稱）不算；說「這份文件」「它」是指最近談到的文件（30 分鐘內）。 */
static int dq_target(const char **px, char *name, size_t n, int *mask)
{
	const char *s = raw_sp(*px), *end = NULL, *after = NULL;
	int m = 0;
	/* 先找副檔名（「年度簡報.pptx」裡的「簡報」不能當成種類詞），沒有才找「試算表」「簡報」「文件」這類詞 */
	for (const char *q = s; *q && q - s < 160 && !end; q++) {
		if (quote_at(q) >= 0) break;
		int el;
		if (*q == '.' && (el = dq_ext_len(q))) { end = q + el; after = end; }
	}
	for (const char *q = s; *q && q - s < 160 && !end; q++) {
		if (quote_at(q) >= 0) break;
		for (unsigned i = 0; i < LEN(DQ_NOUN) && !end; i++) {
			size_t l = strlen(DQ_NOUN[i].w);
			if (!strncmp(q, DQ_NOUN[i].w, l)) { end = q; after = q + l; m = DQ_NOUN[i].mask; }
		}
	}
	if (!end) return 0;
	char nm[512];
	snprintf(nm, sizeof nm, "%.*s", (int)(end - s), s);
	trim_sp(nm);
	int has_ext = after == end;   /* 副檔名結尾的名稱已經包含副檔名 */
	if (has_ext) m = dq_mask_of_ext(nm);
	/* 去掉前面的「我的」「叫」「名為」 */
	const char *y = nm;
	while (reat_any(&y, QL("我的", "名為", "叫做", "叫", "那個叫", "名稱是")) ) y = raw_sp(y);
	char nm2[512];
	snprintf(nm2, sizeof nm2, "%s", y);
	trim_sp(nm2);
	if (nm2[0] == '\xe3' && quote_at(nm2) >= 0) unquote(nm2);
	cut_suffix(nm2, QL("的"));
	if (!nm2[0] && !has_ext) return 0;   /* 光說「文件」：那是「文件」資料夾，不是某一份文件 */
	if (!has_ext && eq_any(nm2, DQ_THIS)) {   /* 「這份文件」「它」：最近談到的文件 */
		if (!doc_last[0] || pm_now_ms() - doc_last_at > 30 * 60 * 1000L) return 0;
		if (m && !(m & dq_mask_of_ext(doc_last))) return 0;
		snprintf(name, n, "%s", doc_last);
		if (mask) *mask = m;
		*px = after;
		goto tail;
	}
	if (has_ext && eq_any(nm2, DQ_THIS)) return 0;
	if (strchr(nm2, '\n') || strlen(nm2) > 200) return 0;
	if (!has_ext) {
		/* 說了種類詞、沒有副檔名：要真的找得到，而且那個名稱不是句子的一部分（太長不像檔名） */
		if (df_u8count(nm2) > 30) return 0;
		if (q_live) {
			DtCand c[8];
			if (!dt_find(nm2, m, c, 8)) return 0;
		}
	}
	snprintf(name, n, "%s", nm2);
	if (mask) *mask = m;
	*px = after;
tail:
	{   /* 「裡面的」「裡的」「中的」「的」 */
		const char *t = raw_sp(*px);
		if (reat_any(&t, QL("裡面的", "裡面", "裡的", "中的", "內的", "里面的", "裡", "中", "內", "的", "之"))) *px = t;
	}
	return 1;
}

/* 句尾：只剩客套話與標點 */
static int dq_tail(const char *x)
{
	x = raw_sp(x);
	for (;;) {
		int skip = 0;
		for (const char *const *w = QL("。", ".", "！", "!", "吧", "啦", "喔", "哦", "囉", "謝謝", "拜託", "好嗎", "可以嗎", "一下", " ", "，", "~", "～"); *w && !skip; w++)
			if (!strncmp(x, *w, strlen(*w))) { x += strlen(*w); skip = 1; }
		if (!skip) break;
	}
	return !*x;
}

static int dq_plan(QPlan *p, const char *tool, const char *args_fmt, ...)
{
	char args[8000];
	va_list ap;
	va_start(ap, args_fmt);
	vsnprintf(args, sizeof args, args_fmt, ap);
	va_end(ap);
	set_tool(p, tool, "%s", args);
	return 1;
}

/* 引號裡的字（或後面剩下的整段）；回傳後面的位置，失敗 NULL */
static const char *dq_text(const char *x, char *out, size_t n, int need_quote)
{
	x = raw_sp(x);
	{   /* 「標題是「…」」「改成「…」」：動詞後面的「是」「為」「成」跳過 */
		const char *y = x;
		if (reat_any(&y, QL("是", "為", "成")) && quote_at(raw_sp(y)) >= 0) x = raw_sp(y);
	}
	if (quote_at(x) >= 0) {
		const char *e = quote_end(x);
		if (!e) return NULL;
		int q = quote_at(x);
		size_t ol = strlen(qopen[q]);
		snprintf(out, n, "%.*s", (int)(e - x - (long)ol), x + ol);
		return e + strlen(qclose[q]);
	}
	if (need_quote) return NULL;
	snprintf(out, n, "%s", x);
	trim_sp(out);
	for (const char *const *w = QL("，謝謝", ",謝謝", " 謝謝", "，拜託", "，好嗎"); *w; w++) {
		size_t l = strlen(*w), m = strlen(out);
		if (m > l && !strcmp(out + m - l, *w)) { out[m - l] = 0; break; }
	}
	return out[0] ? x + strlen(x) : NULL;
}

/* 第 N 段／頁：「第3段」「第三段」；回傳吃掉後的位置 */
static const char *dq_nth(const char *x, int *n, const char *const *units)
{
	x = raw_sp(x);
	if (!eat(&x, "第")) return NULL;
	x = raw_sp(x);
	int v, l = qnum(x, &v);
	if (!l || v < 1 || v > 500) return NULL;
	x = raw_sp(x + l);
	if (!reat_any(&x, units)) return NULL;
	*n = v;
	return x;
}

static const char *const *DQ_PARA = QL("段", "個段落", "段落", "行");
static const char *const *DQ_PAGE_U = QL("頁", "張", "页");

/* A1 或 A1:B3、A1到B3 */
static const char *dq_ref(const char *x, char *out, size_t n)
{
	x = raw_sp(x);
	const char *s = x;
	int letters = 0, digits = 0;
	while (isalpha((unsigned char)*x) && letters < 3) { x++; letters++; }
	while (isdigit((unsigned char)*x) && digits < 5) { x++; digits++; }
	if (!letters || !digits || isalnum((unsigned char)*x)) return NULL;
	size_t o = 0;
	for (const char *c = s; c < x && o + 1 < n; c++) out[o++] = (char)toupper((unsigned char)*c);
	out[o] = 0;
	return x;
}

static const char *dq_range(const char *x, char *out, size_t n)
{
	char a[24], b[24];
	const char *y = dq_ref(x, a, sizeof a);
	if (!y) return NULL;
	const char *z = y;
	while (*z == ' ') z++;   /* raw_sp 會把冒號也跳過，這裡冒號是範圍的符號 */
	if (!(eat(&z, "到") || eat(&z, "至") || eat(&z, "~") || eat(&z, "～") || eat(&z, ":") || eat(&z, "：") || eat(&z, "-") || eat(&z, "－"))) return NULL;
	const char *w = dq_ref(z, b, sizeof b);
	if (!w) return NULL;
	snprintf(out, n, "%s:%s", a, b);
	return w;
}

/* ---- 開啟、讀取 ---- */

static const char *const *DQ_V_READ = QL("讀出來", "讀出", "讀取", "讀一下", "讀", "看一下", "看看", "看", "查看", "顯示", "列出", "念出來", "念出", "念", "讀给我", "读", "看看");

static int q_doc_open(const char *r, QPlan *p)
{
	const char *x = r;
	char name[512];
	int app = 0;
	/* 「用試算表打開 X」「用小柚簡報開啟 X」 */
	if (reat_any(&x, QL("用", "使用", "拿"))) {
		reat_any(&x, QL("小柚"));
		if (!reat_any(&x, QL("文書處理器", "文書", "文字處理器", "試算表", "簡報", "投影片", "writer", "sheet", "slides"))) return 0;
		reat_any(&x, QL("程式", "軟體", "來"));
		app = 1;
	}
	if (!reat_any(&x, V_OPEN)) return 0;
	(void)app;
	int m;
	if (!dq_target(&x, name, sizeof name, &m) || !dq_tail(x)) return 0;
	return dq_plan(p, "doc_open", "{\"path\":%s}", jq(name));
}

static int q_doc_read(const char *r, QPlan *p)
{
	const char *x = r;
	char name[512], range[48] = "";
	int m;
	int verb = reat_any(&x, DQ_V_READ);
	if (verb) {
		/* 「讀一下」「看看」後面接名稱；打開的動詞不在這裡 */
		x = raw_sp(x);
		reat_any(&x, QL("一下", "一下子", "下"));
	}
	if (!dq_target(&x, name, sizeof name, &m)) return 0;
	const char *y = raw_sp(x);
	int has_word = 0;
	if (reat_any(&y, QL("的內容", "內容", "的摘要", "摘要", "裡面寫了什麼", "裡面寫什麼", "寫了什麼", "寫什麼", "有什麼", "有哪些內容", "有哪些頁", "有哪些投影片", "有哪些", "有哪幾頁", "有幾頁", "有幾張", "每一頁", "每頁",
	                     "每頁的標題", "的標題", "標題", "有什麼內容", "寫些什麼", "裡寫了什麼"))) has_word = 1;
	if (!verb && !has_word) return 0;
	y = raw_sp(y);
	{
		const char *z = y;
		reat_any(&z, QL("的"));
		const char *e = dq_range(z, range, sizeof range);
		if (e) y = e;
	}
	reat_any(&y, QL("是什麼", "有什麼", "的內容", "內容", "是多少", "有哪些"));
	if (!dq_tail(y)) return 0;
	if (range[0]) return dq_plan(p, "doc_read", "{\"path\":%s,\"range\":%s}", jq(name), jq(range));
	return dq_plan(p, "doc_read", "{\"path\":%s}", jq(name));
}

/* ---- 刪除、還原 ---- */

static int q_doc_trash(const char *r, QPlan *p)
{
	const char *x = r;
	char name[512];
	int m, lead = reat_any(&x, QL("把", "將", "将"));
	if (!lead && !reat_any(&x, QL("刪除", "刪掉", "刪", "移除", "丟掉", "丟棄", "刪除掉", "删除", "删掉", "丢掉", "丟進垃圾桶", "移到垃圾桶", "丟到垃圾桶"))) return 0;
	if (!dq_target(&x, name, sizeof name, &m)) return 0;
	x = raw_sp(x);
	if (lead) {
		if (!reat_any(&x, QL("丟到垃圾桶", "丟進垃圾桶", "丟垃圾桶", "移到垃圾桶", "移進垃圾桶", "放到垃圾桶", "刪除掉", "刪除", "刪掉", "刪", "移除", "丟掉", "丟棄", "丢到垃圾桶", "删除", "删掉"))) return 0;
	}
	if (!dq_tail(x)) return 0;
	return dq_plan(p, "doc_trash", "{\"path\":%s}", jq(name));
}

static int q_doc_restore(const char *r, QPlan *p)
{
	const char *x = r;
	char name[512] = "";
	int m, lead = reat_any(&x, QL("把", "將", "将"));
	x = raw_sp(x);
	if (!lead) {
		reat_any(&x, QL("從垃圾桶", "从垃圾桶", "從回收筒"));
		if (!reat_any(&x, QL("還原", "復原", "恢復", "拿回", "找回", "还原", "恢复"))) return 0;
	}
	x = raw_sp(x);
	reat_any(&x, QL("剛剛刪掉的", "剛才刪掉的", "剛剛刪除的", "剛才刪除的", "剛剛丟掉的", "剛才丟掉的", "剛剛被刪掉的", "剛才被刪掉的", "剛刪掉的", "剛刪的",
	                "剛剛丟到垃圾桶的", "剛剛丟進垃圾桶的", "刪掉的", "被刪掉的", "刪除的", "最近刪掉的", "最近刪除的", "最近丟掉的"));
	x = raw_sp(x);
	const char *y = x;
	int named = dq_target(&y, name, sizeof name, &m);
	if (named) {
		x = raw_sp(y);
		if (lead && !reat_any(&x, QL("還原", "復原", "恢復", "拿回來", "找回來", "放回來", "还原", "恢复"))) return 0;
		if (!dq_tail(x)) return 0;
		return dq_plan(p, "doc_restore", "{\"name\":%s}", jq(name));
	}
	if (lead) return 0;
	/* 只說「還原剛剛刪掉的文件／試算表／簡報」（沒有名稱）：種類詞一定要有，不然「還原檔案」是備份的還原 */
	int found = 0;
	for (unsigned i = 0; i < LEN(DQ_NOUN) && !found; i++) {
		const char *z = x;
		if (eat(&z, DQ_NOUN[i].w) && dq_tail(z)) found = 1;
	}
	if (!found) return 0;
	return dq_plan(p, "doc_restore", "{}");
}

/* ---- 編輯 ---- */

static const char *const *DQ_V_CHANGE = QL("改成", "改為", "換成", "換為", "取代成", "取代為", "取代", "替換成", "替換為", "替換", "改寫成", "改寫為", "改寫", "更正為", "更正成", "改", "换成", "改成為");
static const char *const *DQ_V_ADD = QL("加上", "加入", "新增", "插入", "補上", "加一段", "寫上", "寫入", "寫下", "加", "寫", "添加", "补上", "加入一段", "新增一段", "插入一段");

static int q_doc_edit_doc(const char *r, QPlan *p)
{
	const char *x = r;
	char name[512], t1[2048], t2[4096];
	int m, n;
	int lead = reat_any(&x, QL("把", "將", "将"));
	int at = !lead && reat_any(&x, QL("在", "於", "于"));
	int del = !lead && !at && reat_any(&x, QL("刪除", "刪掉", "刪", "移除", "删除", "删掉"));
	if (!lead && !at && !del) return 0;
	if (!dq_target(&x, name, sizeof name, &m)) return 0;
	if (m && !(m & 1)) return 0;
	x = raw_sp(x);
	if (del) {   /* 刪除 報告.docx 第 3 段 */
		const char *y = dq_nth(x, &n, DQ_PARA);
		if (!y || !dq_tail(y)) return 0;
		return dq_plan(p, "doc_edit", "{\"path\":%s,\"op\":\"delete_paragraph\",\"paragraph\":%d}", jq(name), n);
	}
	reat_any(&x, QL("裡面", "裡", "中", "內", "里面", "里"));
	x = raw_sp(x);
	const char *y = x;
	/* 取代：把 報告.docx 裡的「甲」改成「乙」 */
	reat_any(&y, QL("把", "將"));
	y = raw_sp(y);
	if (quote_at(y) >= 0) {
		const char *e = dq_text(y, t1, sizeof t1, 1);
		if (!e) return 0;
		e = raw_sp(e);
		if (!reat_any(&e, DQ_V_CHANGE)) return 0;
		e = dq_text(e, t2, sizeof t2, 0);
		if (!e || !dq_tail(e) || !t1[0]) return 0;
		return dq_plan(p, "doc_edit", "{\"path\":%s,\"op\":\"replace\",\"find\":%s,\"replace_with\":%s}", jq(name), jq(t1), jq(t2));
	}
	/* 第 N 段後面加上… / 第 N 段改成… */
	const char *z = dq_nth(y, &n, DQ_PARA);
	if (z) {
		z = raw_sp(z);
		if (lead) {
			if (!reat_any(&z, DQ_V_CHANGE)) return 0;
			z = dq_text(z, t1, sizeof t1, 0);
			if (!z || !t1[0]) return 0;
			return dq_plan(p, "doc_edit", "{\"path\":%s,\"op\":\"rewrite\",\"paragraph\":%d,\"text\":%s}", jq(name), n, jq(t1));
		}
		if (!reat_any(&z, QL("後面", "之後", "後", "下面", "底下", "的後面", "的下面"))) return 0;
		z = raw_sp(z);
		if (!reat_any(&z, DQ_V_ADD)) return 0;
		z = dq_text(z, t1, sizeof t1, 0);
		if (!z || !t1[0]) return 0;
		return dq_plan(p, "doc_edit", "{\"path\":%s,\"op\":\"insert_after\",\"paragraph\":%d,\"text\":%s}", jq(name), n, jq(t1));
	}
	/* 最後面加上… */
	if (at) {
		const char *w = y;
		if (!reat_any(&w, POS)) return 0;
		w = raw_sp(w);
		reat_any(&w, QL("的"));
		w = raw_sp(w);
		if (!reat_any(&w, DQ_V_ADD)) return 0;
		/* 「新增一列」「新增一頁」是試算表、簡報的說法，不是加字 */
		w = dq_text(w, t1, sizeof t1, 0);
		if (!w || !t1[0]) return 0;
		return dq_plan(p, "doc_edit", "{\"path\":%s,\"op\":\"append\",\"text\":%s}", jq(name), jq(t1));
	}
	return 0;
}

static const struct { const char *w, *fn; } DQ_FUNC[] = {
	{ "加總", "SUM" }, { "總和", "SUM" }, { "合計", "SUM" }, { "總計", "SUM" }, { "總數", "SUM" }, { "加起來", "SUM" }, { "平均值", "AVERAGE" }, { "平均", "AVERAGE" },
	{ "最大值", "MAX" }, { "最大", "MAX" }, { "最小值", "MIN" }, { "最小", "MIN" }, { "個數", "COUNT" }, { "筆數", "COUNT" }, { "有幾個數字", "COUNT" },
};

static int q_doc_edit_sheet(const char *r, QPlan *p)
{
	const char *x = r;
	char name[512] = "", ref[24], rng[48], val[2048];
	int m;
	int lead = reat_any(&x, QL("把", "將", "将"));
	int at = !lead && reat_any(&x, QL("在", "於", "于"));
	const char *start = x;
	int named = dq_target(&x, name, sizeof name, &m);
	if (named && m && !(m & 2)) return 0;
	if (!named) {   /* 沒說檔名：「A1 到 A10 加總放 B1」用最近談到的試算表 */
		x = start;
		if (!doc_last[0] || pm_now_ms() - doc_last_at > 30 * 60 * 1000L || !(dq_mask_of_ext(doc_last) & 2)) return 0;
		snprintf(name, sizeof name, "%s", doc_last);
	}
	x = raw_sp(x);
	reat_any(&x, QL("裡面", "裡", "中", "內"));
	x = raw_sp(x);
	/* 加總：A1 到 A10 加總放 B1 */
	const char *y = x;
	reat_any(&y, QL("把", "將"));
	reat_any(&y, QL("的"));
	const char *e = dq_range(y, rng, sizeof rng);
	if (e) {
		e = raw_sp(e);
		reat_any(&e, QL("的", "之"));
		const char *fn = NULL;
		for (unsigned i = 0; i < LEN(DQ_FUNC) && !fn; i++) { const char *z = e; if (eat(&z, DQ_FUNC[i].w)) { fn = DQ_FUNC[i].fn; e = z; } }
		if (!fn) return 0;
		e = raw_sp(e);
		reat_any(&e, QL("結果", "的結果", "的值", "是多少"));
		e = raw_sp(e);
		if (!reat_any(&e, QL("放", "填", "寫", "存", "算", "輸入", "顯示")) ) return 0;
		e = raw_sp(e);
		reat_any(&e, QL("在", "到", "入", "進", "於"));
		e = raw_sp(e);
		const char *e2 = dq_ref(e, ref, sizeof ref);
		if (!e2) return 0;
		reat_any(&e2, QL("格", "儲存格", "這格"));
		if (!dq_tail(e2)) return 0;
		char f[96];
		snprintf(f, sizeof f, "=%s(%s)", fn, rng);
		return dq_plan(p, "doc_edit", "{\"path\":%s,\"op\":\"set_cells\",\"cells\":[{\"cell\":%s,\"value\":%s}]}", jq(name), jq(ref), jq(f));
	}
	if (!named) return 0;
	/* 新增一列：在 開支.xlsx 新增一列：a、b、c */
	if (at || lead == 0) {
		const char *w = y;
		reat_any(&w, POS);
		w = raw_sp(w);
		reat_any(&w, QL("的"));
		w = raw_sp(w);
		if (reat_any(&w, DQ_V_ADD)) {
			w = raw_sp(w);
			if (reat_any(&w, QL("一列", "一行", "一筆", "一條", "1 列", "1列", "一筆資料", "一列資料"))) {
				w = raw_sp(w);
				if (!dq_text(w, val, sizeof val, 0) || !val[0]) return 0;
				/* 欄位用頓號、逗號、豎線分開 */
				char *parts[40];
				int np = 0;
				for (char *s = val; s && np < 40;) {
					char *cut = NULL;
					size_t cl = 0;
					for (const char *const *sep = QL("、", "，", ",", "｜", "|", "；", ";"); *sep; sep++) { char *h = strstr(s, *sep); if (h && (!cut || h < cut)) { cut = h; cl = strlen(*sep); } }
					if (cut) { *cut = 0; parts[np++] = s; s = cut + cl; } else { parts[np++] = s; break; }
				}
				Buf b = { 0 };
				for (int i = 0; i < np; i++) {
					trim_sp(parts[i]);
					if (i) bstr(&b, ",");
					bjson(&b, parts[i]);
				}
				int rc = dq_plan(p, "doc_edit", "{\"path\":%s,\"op\":\"append_row\",\"values\":[%s]}", jq(name), b.s ? b.s : "");
				free(b.s);
				return rc;
			}
		}
	}
	/* 把 開支.xlsx 的 B2 填 100 */
	const char *c = raw_sp(y);
	reat_any(&c, QL("的", "裡面的", "裡的"));
	const char *c2 = dq_ref(c, ref, sizeof ref);
	if (!c2) return 0;
	c2 = raw_sp(c2);
	reat_any(&c2, QL("格", "儲存格", "這格", "那格"));
	c2 = raw_sp(c2);
	if (!reat_any(&c2, QL("填入", "填上", "填", "設成", "設為", "設定成", "設定為", "改成", "改為", "寫入", "寫成", "輸入", "換成", "設置為", "放"))) return 0;
	if (!dq_text(c2, val, sizeof val, 0) || !val[0]) return 0;
	return dq_plan(p, "doc_edit", "{\"path\":%s,\"op\":\"set_cells\",\"cells\":[{\"cell\":%s,\"value\":%s}]}", jq(name), jq(ref), jq(val));
}

static int q_doc_edit_slides(const char *r, QPlan *p)
{
	const char *x = r;
	char name[512], t1[1024], t2[3000];
	int m, n = 0;
	int lead = reat_any(&x, QL("把", "將", "将"));
	int at = !lead && reat_any(&x, QL("在", "於", "于"));
	int del = !lead && !at && reat_any(&x, QL("刪除", "刪掉", "刪", "移除", "删除"));
	if (!lead && !at && !del) return 0;
	if (!dq_target(&x, name, sizeof name, &m)) return 0;
	if (m && !(m & 4)) return 0;
	x = raw_sp(x);
	reat_any(&x, QL("裡面", "裡", "中", "內"));
	x = raw_sp(x);
	if (del) {
		const char *y = dq_nth(x, &n, DQ_PAGE_U);
		if (!y || !dq_tail(y)) return 0;
		return dq_plan(p, "doc_edit", "{\"path\":%s,\"op\":\"delete_slide\",\"slide\":%d}", jq(name), n);
	}
	if (lead) {   /* 把 簡報.pptx 第 2 頁標題改成「…」／內容改成「…」 */
		const char *y = dq_nth(x, &n, DQ_PAGE_U);
		if (!y) return 0;
		y = raw_sp(y);
		reat_any(&y, QL("的"));
		int is_title = reat_any(&y, QL("標題", "題目", "主題"));
		if (!is_title && !reat_any(&y, QL("內容", "文字", "重點", "內文", "正文"))) return 0;
		y = raw_sp(y);
		if (!reat_any(&y, DQ_V_CHANGE)) return 0;
		y = dq_text(y, t1, sizeof t1, 0);
		if (!y || !t1[0]) return 0;
		return dq_plan(p, "doc_edit", "{\"path\":%s,\"op\":\"set_slide\",\"slide\":%d,\"%s\":%s}", jq(name), n, is_title ? "title" : "body", jq(t1));
	}
	/* 在 簡報.pptx（第 N 頁後面）新增一頁，標題「…」，內容「…」 */
	int after = 0;
	const char *y = x;
	const char *nz = dq_nth(y, &after, DQ_PAGE_U);
	if (nz) { y = raw_sp(nz); if (!reat_any(&y, QL("後面", "之後", "後", "的後面"))) return 0; }
	y = raw_sp(y);
	reat_any(&y, POS);
	y = raw_sp(y);
	reat_any(&y, QL("的"));
	y = raw_sp(y);
	if (!reat_any(&y, DQ_V_ADD)) return 0;
	y = raw_sp(y);
	if (!reat_any(&y, QL("一頁投影片", "一張投影片", "一頁", "一張", "一页", "1 頁", "1頁", "投影片", "一個頁面"))) return 0;
	t1[0] = t2[0] = 0;
	y = raw_sp(y);
	for (int i = 0; i < 2; i++) {
		y = raw_sp(y);
		reat_any(&y, QL("，", ",", "、", "並且", "並", "而且", "然後"));
		y = raw_sp(y);
		if (reat_any(&y, QL("標題", "題目", "主題"))) { y = dq_text(y, t1, sizeof t1, 1); if (!y) return 0; }
		else if (reat_any(&y, QL("內容", "重點", "文字", "內文"))) { y = dq_text(y, t2, sizeof t2, 1); if (!y) return 0; }
		else break;
	}
	if (!dq_tail(y) || (!t1[0] && !t2[0])) return 0;
	Buf b = { 0 };
	bstr(&b, "{\"path\":");
	bstr(&b, jq(name));
	char tmp[64];
	snprintf(tmp, sizeof tmp, ",\"op\":\"add_slide\",\"after_slide\":%d", after);
	bstr(&b, tmp);
	if (t1[0]) { bstr(&b, ",\"title\":"); bstr(&b, jq(t1)); }
	if (t2[0]) { bstr(&b, ",\"body\":"); bstr(&b, jq(t2)); }
	bstr(&b, "}");
	set_tool(p, "doc_edit", "%s", b.s);
	free(b.s);
	return 1;
}

/* ---- 建立 ---- */

static int q_doc_create(const char *r, QPlan *p)
{
	const char *x = r;
	if (!reat_any(&x, QL("建立", "新增", "新建", "建一個", "建一份", "做一個", "做一份", "做個", "做", "開一個", "開一份", "開個", "建", "建個", "弄一個", "弄一份", "弄個", "創建", "创建"))) return 0;
	x = raw_sp(x);
	reat_any(&x, QL("一份", "一個", "個", "一张", "一张"));
	x = raw_sp(x);
	/* 開支表範本：本月／這個月／某年某月 */
	char nm[160] = "";
	time_t now = time(NULL);
	struct tm t;
	localtime_r(&now, &t);
	int y = t.tm_year + 1900, mo = t.tm_mon + 1, dated = 0;
	if (reat_any(&x, QL("本月的", "本月", "這個月的", "這個月", "這個月份的", "這月的", "这个月的", "这个月"))) dated = 1;
	else {
		int v, l = qnum(x, &v);
		if (l && v >= 2000 && v <= 2100) {
			const char *z = x + l;
			if (eat(&z, "年")) { int mv, ml = qnum(z, &mv); if (ml && mv >= 1 && mv <= 12) { z += ml; if (eat(&z, "月份") || eat(&z, "月")) { y = v; mo = mv; x = z; dated = 1; reat_any(&x, QL("的")); } } }
		}
	}
	const char *base = NULL;
	for (const char *const *w = QL("開支表", "記帳表", "支出表", "花費表", "收支表", "開銷表", "开支表", "记账表"); *w && !base; w++) {
		const char *z = x;
		if (eat(&z, *w)) { base = *w; x = z; }
	}
	if (base) {
		if (!dq_tail(x)) return 0;
		if (dated) snprintf(nm, sizeof nm, "%d年%d月%s", y, mo, base);
		else snprintf(nm, sizeof nm, "%s", base);
		return dq_plan(p, "doc_create", "{\"kind\":\"spreadsheet\",\"name\":%s,\"template\":\"expense\"}", jq(nm));
	}
	/* 空白文件／試算表／簡報（名稱可有可無） */
	if (!reat_any(&x, QL("新的空白", "空白的", "空白", "新的"))) return 0;
	const char *kind = NULL;
	if (reat_any(&x, QL("試算表", "试算表"))) kind = "spreadsheet";
	else if (reat_any(&x, QL("簡報", "简报", "投影片"))) kind = "presentation";
	else if (reat_any(&x, QL("文件", "文檔", "文书", "文書", "文档"))) kind = "document";
	else return 0;
	x = raw_sp(x);
	reat_any(&x, QL("，", ",", "叫", "名稱是", "名稱為", "名為", "命名為", "叫做", "取名", "取名為", "取名叫"));
	x = raw_sp(x);
	char name[256];
	snprintf(name, sizeof name, "%s", x);
	trim_sp(name);
	unquote(name);
	cut_suffix(name, QL("的檔案", "吧", "啦"));
	if (df_u8count(name) > 40 || strchr(name, '/')) return 0;
	if (name[0] && (strstr(name, "關於") || strstr(name, "内容") || strstr(name, "內容") || strstr(name, "主題") || strstr(name, "寫"))) return 0;   /* 要寫內容的，交給模型 */
	if (!strcmp(kind, "spreadsheet")) {
		if (name[0]) return dq_plan(p, "doc_create", "{\"kind\":\"spreadsheet\",\"name\":%s,\"rows\":[[\"\"]],\"header\":false}", jq(name));
		return dq_plan(p, "doc_create", "{\"kind\":\"spreadsheet\",\"rows\":[[\"\"]],\"header\":false}");
	}
	if (!strcmp(kind, "presentation")) {
		if (name[0]) return dq_plan(p, "doc_create", "{\"kind\":\"presentation\",\"name\":%s,\"title\":%s,\"slides\":[]}", jq(name), jq(name));
		return dq_plan(p, "doc_create", "{\"kind\":\"presentation\",\"title\":\"新簡報\",\"slides\":[]}");
	}
	if (name[0]) return dq_plan(p, "doc_create", "{\"kind\":\"document\",\"name\":%s,\"title\":%s,\"content\":\"\"}", jq(name), jq(name));
	return dq_plan(p, "doc_create", "{\"kind\":\"document\",\"title\":\"新文件\",\"content\":\"\"}");
}


/* ---- 兩步以上：開文件並寫進去、寫一份…到文件、查…然後寫到文件並開啟（執行在 quick-compose.c） ----
 *   「開啟文件 並將自我介紹寫進去」「幫我開一份新文件寫自我介紹」「建立一份自我介紹文件」「寫一份自我介紹到文件」「寫一份關於旅遊的簡報」
 *   「開新文件」「開啟新簡報」（建空白檔，再開啟）
 *   「查詢今日股價 然後寫到文件內 並開啟文件」
 * 內容怎麼來：說的是「自我介紹」→ 程式組好（預設是小柚自己的；「我的自我介紹」是只有名字與空白欄位的範本，小柚不知道你的背景，不亂編）；
 * 引號裡的字 → 照寫；其他題目 → 請本機模型起草（draft）；要查的 → 先上網查再整理（query）。
 * 光說「開啟文件」仍是開「文件」資料夾（q_file）；要有「新」或寫入的字才是建文件。 */

static void qc_self_intro(int who, char *title, size_t tn, char *content, size_t cn);

static const char *const *DQ_DOCW = QL("文件", "文檔", "文書", "文书", "文档");
static const char *const *DQ_PRESW = QL("簡報", "简报", "投影片");
static const char *const *DQ_SHEETW = QL("試算表", "试算表");
static const char *const *DQ_OPENV = QL("開啟", "打開", "開", "啟動", "打开", "开启", "开");
static const char *const *DQ_MAKEV = QL("新增", "建立", "新建", "建一個", "建一份", "建", "創建", "创建", "產生", "生成", "做一份", "做一個", "做個", "做", "弄一份", "弄一個", "弄個", "弄", "準備", "擬一份", "擬", "草擬", "撰寫", "製作", "寫一份", "寫一篇", "寫個", "寫");
static const char *const *DQ_CONN = QL("，", ",", "、", "；", "並且", "並請", "並", "而且", "然後", "接著", "之後", "再", "且", "順便", "同時", "後");
static const char *const *DQ_WRITEV = QL("寫進", "寫入", "寫到", "寫在", "寫上", "寫", "放進", "放到", "放入", "輸入", "打進", "填進", "填入", "加進", "記進", "記到", "貼進", "貼到", "存進", "存到", "整理成", "整理進", "整理到", "做成");
static const char *const *DQ_DEST = QL("進去", "進來", "上去", "進", "入", "到", "在", "去", "來", "上面", "裡面", "裡", "內", "中", "上", "面", "文件", "文檔", "文書", "文书", "文档", "一份", "一個", "新的", "新", "這份", "那份", "這個", "它", "好", "就好", "即可", "謝謝", "拜託", "吧", "啦", "喔", "囉", "，", ",", "。", " ");
static const char *const *DQ_OPENTAIL = QL("文件", "文檔", "文書", "文书", "文档", "它", "起來", "出來", "來", "給我看", "讓我看", "來看", "看看", "看", "吧", "啦", "喔", "囉", "好", "謝謝", "拜託", "，", ",", "。", " ", "給我", "一下");

/* 整段只由這些詞組成 */
static int dq_only(const char *s, const char *const *fill)
{
	while (*s) {
		int ok = 0;
		for (const char *const *w = fill; *w && !ok; w++) {
			size_t l = strlen(*w);
			if (!strncmp(s, *w, l)) { s += l; ok = 1; }
		}
		if (!ok) return 0;
	}
	return 1;
}

/* 種類詞：1 文件、2 試算表、4 簡報 */
static int dq_kindword(const char **x)
{
	if (reat_any(x, DQ_DOCW)) return 1;
	if (reat_any(x, DQ_PRESW)) return 4;
	if (reat_any(x, DQ_SHEETW)) return 2;
	return 0;
}

static int dq_has_ext(const char *s)
{
	for (const char *q = s; *q; q++) if (*q == '.' && dq_ext_len(q)) return 1;
	return 0;
}

/* 句尾的「並開啟文件」「然後打開它」：切掉並回傳 1（前面一定要還有字） */
static int dq_strip_open_tail(char *s)
{
	size_t n = strlen(s);
	for (size_t i = n; i-- > 0;) {
		const char *h = s + i;
		const char *e = h;
		if (!reat_any(&e, DQ_OPENV)) continue;
		if (!dq_only(e, DQ_OPENTAIL)) continue;
		/* 前面是連接詞或標點：「…並開啟文件」；而且前面要有東西 */
		char *cut = s + i;
		while (cut > s && cut[-1] == ' ') cut--;
		size_t k = (size_t)(cut - s);
		for (int again = 1; again && k;) {
			again = 0;
			for (const char *const *w = DQ_CONN; *w; w++) {
				size_t l = strlen(*w);
				if (k >= l && !strncmp(s + k - l, *w, l)) { k -= l; again = 1; break; }
			}
			while (k && s[k - 1] == ' ') { k--; again = 1; }
		}
		if (!k || k == (size_t)(cut - s)) continue;   /* 前面沒有連接詞：「開啟文件」「幫我開文件」本身不是結尾的動作 */
		s[k] = 0;
		return 1;
	}
	return 0;
}

static void dq_clean_topic(char *t)
{
	trim_sp(t);
	for (int again = 1; again;) {
		again = 0;
		const char *x = raw_sp(t);
		if (reat_any(&x, QL("一份", "一篇", "一段", "一個", "個", "份", "篇", "關於", "有關於", "有關", "把", "將", "将"))) { memmove(t, x, strlen(x) + 1); again = 1; }
	}
	cut_suffix(t, QL("的內容", "的文件", "內容", "的"));
	trim_sp(t);
}

/* 不是「要寫的題目」而是「要加的文字、位置」：交給原本的加字句型（q_append）或模型 */
static int dq_topic_bad(const char *t)
{
	for (const char *const *w = QL("一行", "一句", "一段", "文字", "這段", "這句", "以下", "最後", "底下", "下面", "後面", "內容", "字"); *w; w++)
		if (!strncmp(t, *w, strlen(*w))) return 1;
	for (const char *const *w = QL("最後面", "底下", "下面", "後面"); *w; w++) if (strstr(t, *w)) return 1;
	return 0;
}

static int dq_self_who(const char *t)
{
	if (!strstr(t, "自我介紹") && !strstr(t, "自我簡介") && strcmp(t, "介紹自己") && strcmp(t, "介紹你自己") && strcmp(t, "簡短的自我介紹")) return 0;
	if (!strncmp(t, "我的", 6) || !strncmp(t, "我自己的", 12) || !strncmp(t, "本人的", 9)) return 2;
	return 1;   /* 沒說是誰的：預設是小柚自己的（回覆裡會說明，也教怎麼改成使用者的） */
}

/* 題目 → 計畫。kind：1 文件、4 簡報 */
static int dq_compose_plan(QPlan *p, int kind, const char *topic0, int then_open)
{
	char topic[320];
	snprintf(topic, sizeof topic, "%s", topic0);
	dq_clean_topic(topic);
	if (!topic[0] || df_u8count(topic) > 60 || strchr(topic, '\n') || strchr(topic, '/') || dq_has_ext(topic)) return 0;
	if (!strcmp(topic, "資料夾") || !strcmp(topic, "檔案") || !strcmp(topic, "新") || !strcmp(topic, "空白")) return 0;
	if (kind == 2) return 0;
	p->then_open = then_open;
	Buf b = { 0 };
	/* 引號裡的字：照寫 */
	if (quote_at(topic) >= 0 && kind == 1) {
		char lit[2048];
		snprintf(lit, sizeof lit, "%s", topic);
		if (!quote_end(lit)) return 0;
		unquote(lit);
		if (!lit[0]) return 0;
		char nm[80];
		snprintf(nm, sizeof nm, "%s", lit);
		nm[utf8_cut(nm, 24)] = 0;
		nm[strcspn(nm, "\n/")] = 0;
		bstr(&b, "{\"kind\":\"document\",\"name\":");
		bstr(&b, jq(nm));
		bstr(&b, ",\"title\":");
		bstr(&b, jq(nm));
		bstr(&b, ",\"content\":");
		bstr(&b, jq(lit));
		bstr(&b, "}");
		set_tool(p, "doc_create", "%s", b.s);
		free(b.s);
		return 1;
	}
	int who = kind == 1 ? dq_self_who(topic) : 0;
	if (who) {
		char title[200], content[1800];
		qc_self_intro(who, title, sizeof title, content, sizeof content);
		bstr(&b, "{\"kind\":\"document\",\"name\":");
		bstr(&b, jq(title));
		bstr(&b, ",\"title\":");
		bstr(&b, jq(title));
		bstr(&b, ",\"content\":");
		bstr(&b, jq(content));
		bstr(&b, "}");
		set_tool(p, "doc_create", "%s", b.s);
		free(b.s);
		if (who == 1) snprintf(p->note, sizeof p->note, "%s", _("你沒說是誰的自我介紹，我先寫了小柚自己的。要寫你的，請說「幫我寫我的自我介紹到文件」。"));
		else snprintf(p->note, sizeof p->note, "%s", _("小柚不知道你的背景，所以只放了你的名字和空白欄位，請自己補上。"));
		return 1;
	}
	/* 其他題目：請本機模型起草 */
	snprintf(p->draft, sizeof p->draft, "%s", topic);
	char nm[100];
	snprintf(nm, sizeof nm, "%s", topic);
	nm[utf8_cut(nm, 30)] = 0;
	bstr(&b, kind == 4 ? "{\"kind\":\"presentation\",\"name\":" : "{\"kind\":\"document\",\"name\":");
	bstr(&b, jq(nm));
	bstr(&b, ",\"title\":");
	bstr(&b, jq(topic));
	bstr(&b, kind == 4 ? ",\"slides\":[]}" : ",\"content\":\"\"}");
	set_tool(p, "doc_create", "%s", b.s);
	free(b.s);
	return 1;
}

/* 「把 TOPIC 寫進去」「TOPIC 寫到文件裡」：在 s 裡找寫入動詞，後面只剩去處的字，前面就是題目 */
static int dq_write_split(const char *s, char *topic, size_t tn)
{
	for (size_t i = 1; s[i]; i++) {
		for (const char *const *w = DQ_WRITEV; *w; w++) {
			size_t l = strlen(*w);
			if (strncmp(s + i, *w, l)) continue;
			if (dq_only(s + i + l, DQ_DEST)) {
				snprintf(topic, tn, "%.*s", (int)i, s);
				return 1;
			}
		}
	}
	return 0;
}

static int q_doc_compose(const char *r, QPlan *p)
{
	char s[1024];
	snprintf(s, sizeof s, "%s", r);
	trim_sp(s);
	if (dq_has_ext(s) || strlen(s) > 400) return 0;
	int tail_open = dq_strip_open_tail(s);
	const char *x = s;

	/* A. 查…然後寫到文件（並開啟） */
	{
		const char *y = x;
		if (reat_any(&y, QL("查詢", "查一下", "查查", "查", "搜尋", "搜索", "上網查詢", "上網查", "上網搜尋", "上網找"))) {
			y = raw_sp(y);
			for (size_t i = 1; y[i]; i++) {
				const char *t = y + i;
				const char *z = t;
				int conn = 0;
				while (reat_any(&z, DQ_CONN)) { conn = 1; z = raw_sp(z); }
				reat_any(&z, QL("把", "將", "将"));
				reat_any(&z, QL("查到的結果", "查到的資料", "查到的內容", "查詢的結果", "查詢結果", "搜尋結果", "結果", "資料", "內容", "答案", "它們", "它", "這些資料", "這些", "全部"));
				reat_any(&z, QL("整理", "彙整", "統整"));
				z = raw_sp(z);
				const char *v = z;
				if (!reat_any(&v, DQ_WRITEV)) continue;
				if (!dq_only(v, DQ_DEST)) continue;
				/* 後面一定要說到文件（不然「查天氣寫下來」不一定是文件） */
				if (!strstr(z, "文件") && !strstr(z, "文檔") && !strstr(z, "文書")) continue;
				(void)conn;
				char q[300];
				snprintf(q, sizeof q, "%.*s", (int)i, y);
				trim_sp(q);
				cut_suffix(q, QL("的結果", "的資料", "吧"));
				trim_sp(q);
				if (!q[0] || df_u8count(q) > 40 || strchr(q, '\n')) return 0;
				char nm[100];
				snprintf(nm, sizeof nm, "%s", q);
				nm[utf8_cut(nm, 30)] = 0;
				Buf b = { 0 };
				bstr(&b, "{\"kind\":\"document\",\"name\":");
				bstr(&b, jq(nm));
				bstr(&b, ",\"title\":");
				bstr(&b, jq(q));
				bstr(&b, ",\"content\":\"\"}");
				set_tool(p, "doc_create", "%s", b.s);
				free(b.s);
				snprintf(p->query, sizeof p->query, "%s", q);
				snprintf(p->draft, sizeof p->draft, "%s", q);
				p->then_open = tail_open;
				return 1;
			}
			return 0;
		}
	}

	/* C. 把 X 寫進文件（並開啟） */
	{
		const char *y = x;
		if (reat_any(&y, QL("把", "將", "将"))) {
			char topic[400];
			y = raw_sp(y);
			if (!dq_write_split(y, topic, sizeof topic) || dq_topic_bad(topic)) return 0;
			if (!strstr(y, "文件") && !strstr(y, "文檔") && !strstr(y, "文書")) return 0;
			return dq_compose_plan(p, 1, topic, tail_open);
		}
	}

	/* B. 動詞開頭：開啟／建立／新增／寫… */
	int v_open = reat_any(&x, DQ_OPENV);
	int v_make = !v_open && reat_any(&x, DQ_MAKEV);
	if (!v_open && !v_make) return 0;
	x = raw_sp(x);
	reat_any(&x, QL("一份", "一個", "一篇", "個", "一张", "份"));
	x = raw_sp(x);
	int fresh = reat_any(&x, QL("新的", "新"));
	x = raw_sp(x);
	int blank = reat_any(&x, QL("空白的", "空白"));
	x = raw_sp(x);

	/* B1. 動詞後面直接是種類詞：「開新文件」「開啟文件 並將…寫進去」「建立新簡報」 */
	const char *k = x;
	int kind = dq_kindword(&k);
	if (kind) {
		k = raw_sp(k);
		reat_any(&k, QL("的"));
		k = raw_sp(k);
		int open_it = v_open || tail_open;
		if (!*k) {   /* 只有「開新文件」這種：建空白檔（「開啟文件」沒有「新」是開資料夾，不在這裡；「寫一份文件」沒說寫什麼，交給模型去問） */
			if (v_open && !fresh && !blank) return 0;
			if (!strncmp(r, "寫", 3) || !strncmp(r, "擬", 3) || !strncmp(r, "草擬", 6) || !strncmp(r, "撰寫", 6)) return 0;
			if (kind == 2) return dq_plan(p, "doc_create", "{\"kind\":\"spreadsheet\",\"rows\":[[\"\"]],\"header\":false}") && (p->then_open = open_it, 1);
			if (kind == 4) return dq_plan(p, "doc_create", "{\"kind\":\"presentation\",\"title\":\"新簡報\",\"slides\":[]}") && (p->then_open = open_it, 1);
			return dq_plan(p, "doc_create", "{\"kind\":\"document\",\"title\":\"新文件\",\"content\":\"\"}") && (p->then_open = open_it, 1);
		}
		/* 後面還有字：寫入的部分。連接詞可有可無 */
		const char *w = k;
		while (reat_any(&w, DQ_CONN)) w = raw_sp(w);
		char topic[400];
		const char *lead = w;
		reat_any(&lead, QL("把", "將", "将"));
		lead = raw_sp(lead);
		int ok = 0;
		if (dq_write_split(lead, topic, sizeof topic)) ok = 1;
		else {   /* 「寫自我介紹」「輸入…」 */
			const char *v = lead;
			if (reat_any(&v, QL("寫入", "寫", "輸入", "打上", "填入"))) {
				v = raw_sp(v);
				reat_any(&v, QL("上去", "進去", "上"));
				snprintf(topic, sizeof topic, "%s", v);
				ok = topic[0] != 0;
			}
		}
		if (!ok || dq_topic_bad(topic)) return 0;
		if (kind == 2) return 0;
		return dq_compose_plan(p, kind, topic, open_it);
	}

	/* B2. 動詞 + 題目 + 種類詞：「建立一份自我介紹文件」「寫一份關於旅遊的簡報」「寫一份自我介紹到文件」 */
	if (v_open || fresh || blank) return 0;
	char topic[400];
	snprintf(topic, sizeof topic, "%s", x);
	trim_sp(topic);
	static const char *const dest_mark[] = { "寫到", "寫進", "寫入", "寫在", "放到", "放進", "存到", "存進", "整理成", "整理到", "做成", "到", "進", "入", "在", "成", NULL };
	/* 結尾是種類詞（可能有「裡面」「內」） */
	size_t tl = strlen(topic);
	char *cut = NULL;
	int kind2 = 0;
	for (const char *const *kw = DQ_DOCW; *kw; kw++) { size_t l = strlen(*kw); if (tl > l && !strcmp(topic + tl - l, *kw)) { cut = topic + tl - l; kind2 = 1; break; } }
	if (!kind2) for (const char *const *kw = DQ_PRESW; *kw; kw++) { size_t l = strlen(*kw); if (tl > l && !strcmp(topic + tl - l, *kw)) { cut = topic + tl - l; kind2 = 4; break; } }
	if (!kind2) {   /* 「…到文件裡」「…進文件內」 */
		for (const char *const *sfx = QL("裡面", "裡", "內", "中", "里面", "里"); *sfx && !kind2; sfx++) {
			size_t l = strlen(*sfx);
			if (tl > l && !strcmp(topic + tl - l, *sfx)) {
				for (const char *const *kw = DQ_DOCW; *kw; kw++) {
					size_t kl = strlen(*kw);
					if (tl > l + kl && !strncmp(topic + tl - l - kl, *kw, kl)) { cut = topic + tl - l - kl; kind2 = 1; break; }
				}
			}
		}
	}
	if (!kind2 || !cut) return 0;
	*cut = 0;
	/* 去掉「一份」「新的」，再看前面有沒有「寫到／存到」之類的 */
	for (int again = 1; again;) {
		again = 0;
		size_t n = strlen(topic);
		for (const char *const *w = QL("一份新的", "一個新的", "一份", "一個", "新的", "這份", "那份", "新", "一"); *w; w++) {
			size_t l = strlen(*w);
			if (n > l && !strcmp(topic + n - l, *w)) { topic[n - l] = 0; again = 1; break; }
		}
	}
	int dest = 0;
	for (int i = 0; dest_mark[i]; i++) {
		size_t l = strlen(dest_mark[i]), n = strlen(topic);
		if (n > l && !strcmp(topic + n - l, dest_mark[i])) { topic[n - l] = 0; dest = 1; break; }
	}
	(void)dest;
	if (!topic[0] || dq_topic_bad(topic)) return 0;
	return dq_compose_plan(p, kind2, topic, tail_open);
}


/* 「打開試算表」「開啟小柚簡報」「打開文書處理器」：開程式本身（光說「文件」是開文件資料夾，不在這裡） */
static int q_doc_app(const char *r, QPlan *p)
{
	const char *x = r;
	if (!reat_any(&x, DQ_OPENV)) return 0;
	x = raw_sp(x);
	reat_any(&x, QL("小柚"));
	const char *app = NULL;
	if (reat_any(&x, QL("試算表", "试算表"))) app = "Sheet";
	else if (reat_any(&x, QL("簡報", "简报", "投影片"))) app = "Slides";
	else if (reat_any(&x, QL("文書處理器", "文書處理", "文字處理器", "文字處理", "文书处理器", "文书处理"))) app = "Writer";
	if (!app) return 0;
	reat_any(&x, QL("應用程式", "程式", "軟體", "編輯器", "app"));
	if (!dq_tail(x)) return 0;
	return dq_plan(p, "open_app", "{\"name\":\"%s\"}", app);
}

static int q_doc(const char *raw, QPlan *p)
{
	char r[1024];
	raw_prefix(raw, r, sizeof r);
	if (!r[0] || strlen(r) > 900) return 0;
	/* 問「怎麼…」「為什麼…」「可以…嗎」的是問題，不是指令 */
	for (const char *const *w = QL("怎麼", "怎样", "怎樣", "如何", "為什麼", "為甚麼", "為何", "能不能", "可不可以", "是不是", "有沒有辦法", "how", "why"); *w; w++) if (strstr(r, *w)) return 0;
	return q_doc_trash(r, p) || q_doc_restore(r, p) || q_doc_edit_doc(r, p) || q_doc_edit_sheet(r, p) || q_doc_edit_slides(r, p) || q_doc_create(r, p) ||
	       q_doc_compose(r, p) || q_doc_app(r, p) || q_doc_open(r, p) || q_doc_read(r, p);
}
