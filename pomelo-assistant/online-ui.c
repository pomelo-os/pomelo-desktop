/* SPDX-License-Identifier: GPL-3.0-or-later */
/* online-ui.c — 小幫手設定裡的「大腦」區：本機／線上、服務、API 金鑰、模型、測試連線、同意說明
 * （由 pomelo-assistant.c 在 build_settings 之前 #include） */

static int consent_page;                  /* 正在看同意說明 */
static int show_key, adv_url;             /* 顯示金鑰、進階網址 */
static char fld_prov[12];                 /* 欄位現在載入的是哪個服務的內容 */
static char key_buf[420], model_buf[100], base_buf[260];
static char key_prev[420], model_prev[100], base_prev[260];   /* 上一格的內容（偵測有沒有在打字） */
static char key_saved[420], model_saved[100], base_saved[260];
static long edit_at;                      /* 最後一次改欄位的時間（停手一下才存） */
static char fld_warn[200];
static volatile int test_busy, test_dirty;   /* test_dirty：測試剛做完，要重畫（tick 看到就重畫） */
static char test_msg[400];
static int test_ok, test_shown;
static pthread_t test_th;

/* 把某個服務的設定載進欄位 */
static void fields_load(const char *prov)
{
	int pi = prov_index(prov);
	snprintf(fld_prov, sizeof fld_prov, "%s", provs[pi].id);
	key_load(provs[pi].id, key_buf, sizeof key_buf);
	snprintf(model_buf, sizeof model_buf, "%s", prov_conf("model", provs[pi].id, provs[pi].model));
	brain_base(provs[pi].id, prov_conf("base", provs[pi].id, ""), base_buf, sizeof base_buf);
	snprintf(key_saved, sizeof key_saved, "%s", key_buf);
	snprintf(model_saved, sizeof model_saved, "%s", model_buf);
	snprintf(base_saved, sizeof base_saved, "%s", base_buf);
	memcpy(key_prev, key_buf, sizeof key_prev);
	memcpy(model_prev, model_buf, sizeof model_prev);
	memcpy(base_prev, base_buf, sizeof base_prev);
	fld_warn[0] = 0;
	test_shown = 0;
	adv_url = strcmp(provs[pi].id, "openai") == 0 || strcmp(base_buf, provs[pi].base) != 0;
}

/* 欄位改了、停手 0.6 秒就存（金鑰存 0600 的檔案，不進 settings.conf） */
static void fields_sync(int force)
{
	const char *prov = fld_prov;
	int pi = prov_index(prov);
	if (strcmp(key_buf, key_prev) || strcmp(model_buf, model_prev) || strcmp(base_buf, base_prev)) {
		edit_at = pm_now_ms();
		memcpy(key_prev, key_buf, sizeof key_prev);
		memcpy(model_prev, model_buf, sizeof model_prev);
		memcpy(base_prev, base_buf, sizeof base_prev);
	}
	if (!force && pm_now_ms() - edit_at < 600) return;
	if (strcmp(key_buf, key_saved)) {
		if (!key_buf[0] || key_ok(key_buf)) {
			key_save(prov, key_buf);
			snprintf(key_saved, sizeof key_saved, "%s", key_buf);
			fld_warn[0] = 0;
		} else snprintf(fld_warn, sizeof fld_warn, "%s", _("金鑰的格式不對（只能是英文、數字與符號，不能有空白）；還沒有存。"));
	}
	if (strcmp(model_buf, model_saved)) {
		char k[64];
		conf_key_for(k, sizeof k, "model", prov);
		pm_conf_set(k, !strcmp(model_buf, provs[pi].model) ? "" : model_buf);
		snprintf(model_saved, sizeof model_saved, "%s", model_buf);
	}
	if (strcmp(base_buf, base_saved)) {
		char host[260];
		if (url_host(base_buf, host, sizeof host) >= 0) {
			char k[64], norm[260];
			conf_key_for(k, sizeof k, "base", prov);
			brain_base(prov, base_buf, norm, sizeof norm);
			pm_conf_set(k, !strcmp(norm, provs[pi].base) ? "" : norm);
			snprintf(base_saved, sizeof base_saved, "%s", base_buf);
			if (!strncasecmp(base_buf, "http://", 7) && !host_private(host))
				snprintf(fld_warn, sizeof fld_warn, "%s", _("這個網址不是 https：只有本機或內網的服務才能用 http，不然金鑰不會送出。"));
			else fld_warn[0] = 0;
		} else if (base_buf[0]) snprintf(fld_warn, sizeof fld_warn, "%s", _("服務網址要以 https:// 開頭。"));
	}
}

static void *test_thread(void *arg)
{
	Brain *b = arg;
	char msg[400];
	int rc = online_test(b, msg, sizeof msg);
	explicit_bzero(b, sizeof *b);
	free(b);
	snprintf(test_msg, sizeof test_msg, "%s", msg);
	test_ok = rc == 0;
	test_shown = 1;
	test_busy = 0;
	test_dirty = 1;
	return NULL;
}

/* 切到線上之前要看的說明 */
static void build_consent(PmUI *u)
{
	pm_ui_title(u, _("切換到線上大腦之前"), _("請先看過下面的說明，同意了才會啟用"));
	pm_ui_space(u, 14);
	pm_ui_note(u, _("會傳出去的資料"));
	pm_ui_bubble(u, _("你輸入的問題、前面的對話，以及小幫手為了回答而讀到的資訊（例如檔案名稱、系統狀態、網頁內容），會傳到你選的服務商。"), 0);
	pm_ui_space(u, 14);
	pm_ui_note(u, _("不會傳出去的"));
	pm_ui_bubble(u, _("「打開終端機」「音量調到 30」這類常用指令，還是只在這台電腦上處理，不經過線上服務。小幫手不會自動附上整個檔案、剪貼簿或螢幕截圖；要讀檔案時，每一次都會先問你。"), 0);
	pm_ui_space(u, 14);
	pm_ui_note(u, _("你的金鑰"));
	pm_ui_bubble(u, _("API 金鑰只存在這台電腦（~/.config/pomelo 底下，只有你的帳號讀得到），不會出現在命令列、日誌或錯誤訊息裡。連線一律驗證對方的憑證。"), 0);
	pm_ui_space(u, 14);
	pm_ui_note(u, _("費用"));
	pm_ui_bubble(u, _("線上服務通常按用量計費，費用由你的帳號負擔。小幫手每次回答有長度上限，工具最多連續用 8 輪，但實際花費以服務商的帳單為準。"), 0);
	pm_ui_space(u, 14);
	pm_ui_note(u, _("隨時可以回來"));
	pm_ui_bubble(u, _("可以隨時在設定切回本機；切回之後，就不會再有任何東西傳出去。"), 0);
	pm_ui_group(u, NULL);
	if (pm_ui_button(u, _("我了解了，要使用線上大腦"), _("同意並啟用"))) {
		pm_conf_set_int("assistant.online.consent", ONLINE_CONSENT_VER);
		pm_conf_set("assistant.brain", "online");
		consent_page = 0;
	}
	if (pm_ui_button(u, _("先不要，繼續用本機大腦"), _("取消"))) {
		pm_conf_set("assistant.brain", "local");
		consent_page = 0;
	}
	pm_ui_end(u);
}

/* 設定頁的「大腦」區 */
static void build_brain(PmUI *u)
{
	const char *bopts[] = { _("本機（預設）"), _("線上") };
	int online = online_chosen(), bsel = online;
	pm_ui_group(u, _("大腦"));
	if (pm_ui_segment(u, _("小幫手用哪一個大腦思考"), bopts, 2, &bsel)) {
		if (!bsel) pm_conf_set("assistant.brain", "local");
		else if (online_consented()) pm_conf_set("assistant.brain", "online");
		else consent_page = 1;   /* 還沒同意過：先看說明 */
	}
	pm_ui_end(u);
	online = online_chosen();
	if (!online) {
		pm_ui_note(u, _("本機：問題只在這台電腦上處理，不會傳到網路上。想讓小幫手能做更多事（查資料、讀網頁…），可以切到「線上」，用自己的 API 金鑰。"));
		return;
	}
	if (!online_consented()) {
		pm_ui_note(u, _("線上大腦還沒有經過你的同意。"));
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, _("看說明，同意後才會啟用"), _("看說明"))) consent_page = 1;
		pm_ui_end(u);
		return;
	}
	if (strcmp(fld_prov, cur_prov_id())) fields_load(cur_prov_id());
	int pi = prov_index(fld_prov);
	const char *names[LEN(provs)];
	for (unsigned i = 0; i < LEN(provs); i++) names[i] = _(provs[i].name);
	pm_ui_group(u, _("線上服務"));
	int sel = pi;
	if (pm_ui_choice(u, _("服務"), names, (int)LEN(provs), &sel)) {
		fields_sync(1);
		pm_conf_set("assistant.online.provider", provs[sel].id);
		fields_load(provs[sel].id);
		pi = sel;
	}
	pm_ui_entry(u, _("API 金鑰"), key_buf, sizeof key_buf, !show_key);
	pm_ui_switch(u, _("顯示金鑰"), &show_key);
	pm_ui_entry(u, _("模型名稱"), model_buf, sizeof model_buf, 0);
	if (!strcmp(provs[pi].id, "anthropic")) {
		const char *mo[LEN(claude_models) + 1] = { _("自訂（用上面填的名稱）") };
		int mi = 0;
		for (unsigned i = 0; i < LEN(claude_models); i++) { mo[i + 1] = claude_models[i]; if (!strcmp(model_buf, claude_models[i])) mi = (int)i + 1; }
		if (pm_ui_choice(u, _("常用的 Claude 模型"), mo, (int)LEN(mo), &mi) && mi > 0)
			snprintf(model_buf, sizeof model_buf, "%s", claude_models[mi - 1]);
	}
	if (strcmp(provs[pi].id, "openai")) pm_ui_switch(u, _("進階：自訂服務網址"), &adv_url);
	if (adv_url) pm_ui_entry(u, _("服務網址"), base_buf, sizeof base_buf, 0);
	pm_ui_end(u);
	fields_sync(0);
	if (fld_warn[0]) pm_ui_note(u, fld_warn);
	if (!strcmp(provs[pi].id, "openai"))
		pm_ui_note(u, _("OpenAI 相容：OpenAI、OpenRouter、Groq、DeepSeek、Together，或自己架的 Ollama、LM Studio、vLLM 都可以，把服務網址換成它們的（例如 http://localhost:11434/v1，自己架的可以不填金鑰）。"));
	pm_ui_group(u, NULL);
	if (test_busy) pm_ui_info(u, _("測試連線"), _("測試中…"));
	else if (pm_ui_button(u, _("送一個很短的請求，確認金鑰和網路都正常"), _("測試連線"))) {
		fields_sync(1);
		Brain *b = calloc(1, sizeof *b);
		brain_load(b);
		test_busy = 1;
		test_shown = 0;
		if (test_th) pthread_join(test_th, NULL);
		pthread_create(&test_th, NULL, test_thread, b);
	}
	pm_ui_end(u);
	if (test_shown && !test_busy) {
		char t[460];
		snprintf(t, sizeof t, "%s %s", test_ok ? "✓" : "⚠", test_msg);
		pm_ui_note(u, t);
	}
	int stream = pm_conf_int("assistant.online.stream", 1), fb = pm_conf_int("assistant.online.fallback", 1), ex = allow_exec();
	pm_ui_group(u, _("線上對話"));
	if (pm_ui_switch(u, _("邊想邊顯示（串流）"), &stream)) pm_conf_set_int("assistant.online.stream", stream);
	if (pm_ui_switch(u, _("連不上網路時，自動改用本機大腦"), &fb)) pm_conf_set_int("assistant.online.fallback", fb);
	if (pm_ui_switch(u, _("允許小幫手執行指令（進階，每次都會讓你確認）"), &ex)) pm_conf_set_int("assistant.allow_exec", ex);
	pm_ui_end(u);
	pm_ui_note(u, _("線上服務通常按用量計費，費用由你的帳號負擔。每次回答有長度上限，工具最多連續用 8 輪。傳出去的內容只有你的問題與小幫手需要的資訊；讀檔案、讀陌生網址都會先問你，高風險的動作（安裝套件、關機、寫檔、執行指令）一定要你按確認。"));
}
