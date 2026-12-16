/* SPDX-License-Identifier: GPL-3.0-or-later */
/* english.c — 小柚背單字：每天幾個單字、聽發音、中文翻譯、選擇題練習、跟著念判斷發音對不對
 *
 * 單字庫在 english-data.c（從 ECDICT 篩選，見 gen-words.py），音標、翻譯都是固定資料，不用網路。
 * 「聽」用 sound.c 的 snd_say_lang（固定念英文，不管介面語言）；「跟著念」用 listen.c 的
 * lsn_start_lang（固定用英文模型辨識），辨識出來的文字跟目標單字整字比對（忽略大小寫、標點），
 * 不做音節/音素層級的發音評分。
 *
 * 複習排程用簡化版 Leitner：答對 box+1（上限 5）、答錯回到 box 0，box 決定下次要等幾天
 * （1/2/4/7/14/30 天）。進度存在 $XDG_DATA_HOME/pomelo/assistant/english.tsv
 * （一行一個字：單字、box、下次複習日、答對次數、答錯次數，Tab 分隔）。
 */
#define _GNU_SOURCE
#include "english.h"
#include "english-data.h"
#include "sound.h"
#include "listen.h"
#include "zh.h"
#include <pomelo.h>
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define QCAP 32   /* 每天最多帶幾個字（assistant.english_daily 上限） */

typedef struct { int box; long due; int correct, wrong; } EngProg;   /* box < 0：還沒學過 */

static char prog_path[PATH_MAX];
static EngProg *prog;

static long today_num(void) { return (long)(time(NULL) / 86400); }

static int cmp_word_key(const void *a, const void *b) { return strcasecmp((const char *)a, ((const EngWord *)b)->word); }
static int find_word(const char *w)
{
	const EngWord *r = bsearch(w, eng_words, (size_t)eng_words_count, sizeof(EngWord), cmp_word_key);
	return r ? (int)(r - eng_words) : -1;
}

static void eng_mkdirs(const char *path)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s", path);
	for (char *c = p + 1; *c; c++) if (*c == '/') { *c = 0; mkdir(p, 0700); *c = '/'; }
	mkdir(p, 0700);
}

static void load_progress(void)
{
	FILE *f = fopen(prog_path, "r");
	if (!f) return;
	char line[512];
	while (fgets(line, sizeof line, f)) {
		char w[32];
		int box, correct, wrong;
		long due;
		if (sscanf(line, "%31[^\t]\t%d\t%ld\t%d\t%d", w, &box, &due, &correct, &wrong) == 5) {
			int i = find_word(w);
			if (i >= 0) { prog[i].box = box; prog[i].due = due; prog[i].correct = correct; prog[i].wrong = wrong; }
		}
	}
	fclose(f);
}

static void save_progress(void)
{
	char tmp[PATH_MAX + 8];
	snprintf(tmp, sizeof tmp, "%s.tmp", prog_path);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	for (int i = 0; i < eng_words_count; i++)
		if (prog[i].box >= 0)
			fprintf(f, "%s\t%d\t%ld\t%d\t%d\n", eng_words[i].word, prog[i].box, prog[i].due, prog[i].correct, prog[i].wrong);
	fclose(f);
	rename(tmp, prog_path);
}

void eng_init(const char *data_dir)
{
	snprintf(prog_path, sizeof prog_path, "%s/english.tsv", data_dir);
	prog = calloc((size_t)eng_words_count, sizeof *prog);
	if (!prog) return;
	for (int i = 0; i < eng_words_count; i++) prog[i].box = -1;
	eng_mkdirs(data_dir);
	load_progress();
}

static const int box_days[] = { 1, 2, 4, 7, 14, 30 };

static void eng_mark(int idx, int correct)
{
	if (!prog || idx < 0 || idx >= eng_words_count) return;
	EngProg *p = &prog[idx];
	if (correct) { p->box = p->box < 0 ? 0 : p->box < 5 ? p->box + 1 : 5; p->correct++; }
	else { p->box = 0; p->wrong++; }
	p->due = today_num() + box_days[p->box];
	save_progress();
}

/* ------------------------------------------------------------------ */
/* 今天要背的字                                                        */
/* ------------------------------------------------------------------ */

static int queue[QCAP], queue_n, qdone[QCAP], cur;

static void pick_today(void)
{
	int daily_n = pm_conf_int("assistant.english_daily", 10);
	daily_n = daily_n < 1 ? 1 : daily_n > QCAP ? QCAP : daily_n;
	long today = today_num();
	queue_n = 0;
	/* 1. 到期該複習的字 */
	for (int i = 0; i < eng_words_count && queue_n < daily_n; i++)
		if (prog[i].box >= 0 && prog[i].due <= today) queue[queue_n++] = i;
	/* 2. 不夠的話，從沒學過的字裡挑（每天從不同起點挑，比較不會每次都一樣） */
	if (queue_n < daily_n && eng_words_count > 0) {
		unsigned seed = (unsigned)today * 2654435761u;
		int start = (int)(seed % (unsigned)eng_words_count);
		for (int k = 0; k < eng_words_count && queue_n < daily_n; k++) {
			int i = (start + k) % eng_words_count;
			if (prog[i].box < 0) queue[queue_n++] = i;
		}
	}
	for (int i = 0; i < queue_n; i++) qdone[i] = 0;
	cur = 0;
}

/* 依介面語言決定顯示哪種翻譯：日文／韓文介面且這個字已經翻好就用它，否則退回中文（ECDICT，簡轉繁）。
 * 日文、韓文資料是陸續用本機 AI 模型翻的（translate_batch.py），還沒翻到的字 ja/ko 會是空字串。 */
/* src_label（可為 NULL）回傳這段翻譯的來源：字典反查的比較準、AI 翻的僅供參考，
 * 單字卡要把這個顯示在「意思」下面，讓使用者自己判斷可信度 */
static void pick_translation(const EngWord *w, char *out, size_t n, const char **src_label)
{
	const char *l = pm_lang();
	if (!strncmp(l, "ja", 2) && w->ja[0]) {
		snprintf(out, n, "%s", w->ja);
		if (src_label) *src_label = (w->src & ENG_SRC_JA_DICT) ? _("來源：JMdict 字典（CC BY-SA 4.0）") : _("來源：本機 AI 翻譯，僅供參考");
		return;
	}
	if (!strncmp(l, "ko", 2) && w->ko[0]) {
		snprintf(out, n, "%s", w->ko);
		if (src_label) *src_label = (w->src & ENG_SRC_KO_DICT) ? _("來源：字典") : _("來源：本機 AI 翻譯，僅供參考");
		return;
	}
	zh_convert(w->zh, ZH_TW, out, n);   /* ECDICT 的翻譯是簡體，轉成繁體（台灣用字） */
	if (src_label) *src_label = _("來源：ECDICT 字典（MIT 授權）");
}

/* 從 ECDICT 的翻譯裡取第一個簡短的意思（去掉詞性記號，到第一個逗號/分號/斜線為止） */
static void gloss(const char *zh, char *out, size_t n)
{
	if (!zh) { out[0] = 0; return; }
	const char *s = zh, *p = s;
	while (*p && isalpha((unsigned char)*p)) p++;
	if (*p == '.' && p[1] == ' ' && p - s <= 6) s = p + 2;
	size_t o = 0;
	for (; *s && o + 1 < n; s++) {
		if (*s == ',' || *s == ';' || *s == '/') break;
		out[o++] = *s;
	}
	while (o && out[o - 1] == ' ') o--;
	out[o] = 0;
	if (!out[0]) snprintf(out, n, "%s", zh);
}

/* 辨識出來的句子裡有沒有這個單字（忽略大小寫與標點，容許念成一小句話） */
static int heard_word(const char *text, const char *word)
{
	char buf[256], wl[40];
	size_t o = 0;
	for (const unsigned char *s = (const unsigned char *)text; *s && o + 1 < sizeof buf; s++)
		if (isalpha(*s) || *s == ' ') buf[o++] = (char)tolower(*s);
	buf[o] = 0;
	snprintf(wl, sizeof wl, "%s", word);
	for (char *p = wl; *p; p++) *p = (char)tolower((unsigned char)*p);
	for (char *tok = strtok(buf, " "); tok; tok = strtok(NULL, " "))
		if (!strcmp(tok, wl)) return 1;
	return 0;
}

/* 介面的 CJK 字型（Noto Sans CJK）沒有 IPA 音標符號（ɔ、ʒ、ə…），會變成缺字方塊；
 * DejaVu Sans 有完整的 IPA 擴展區，所以音標另外用它畫成一張小圖，用 pm_ui_image 顯示
 * （跟 pomelo-terminal 彩色 emoji、pomelo-calc 自畫上標是同一種「UI 字型沒有的符號自己想辦法」）。 */
static cairo_surface_t *render_latin(const char *text, double size, unsigned color)
{
	if (!text || !text[0]) return NULL;
	cairo_surface_t *probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *cr = cairo_create(probe);
	cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, size);
	cairo_text_extents_t ext;
	cairo_text_extents(cr, text, &ext);
	cairo_destroy(cr);
	cairo_surface_destroy(probe);
	int w = (int)ceil(ext.width + ext.x_bearing) + 2, h = (int)ceil(size * 1.4);
	if (w < 1) w = 1;
	cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	cr = cairo_create(surf);
	cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, size);
	cairo_set_source_rgba(cr, ((color >> 16) & 0xff) / 255.0, ((color >> 8) & 0xff) / 255.0, (color & 0xff) / 255.0, 1.0);
	cairo_move_to(cr, 1 - ext.x_bearing, h * 0.72);
	cairo_show_text(cr, text);
	cairo_destroy(cr);
	return surf;
}

/* 畫一行音標（在目前位置下面，自己的一個小群組） */
static void show_ipa(PmUI *u, const char *ipa)
{
	if (!ipa || !ipa[0]) return;
	unsigned color = pm_conf_int("appearance.dark", 0) ? 0xc8c8c8 : 0x6b6b6b;
	cairo_surface_t *s = render_latin(ipa, 15, color);
	if (!s) return;
	pm_ui_group(u, NULL);
	pm_ui_image(u, s, cairo_image_surface_get_width(s), cairo_image_surface_get_height(s));
	pm_ui_end(u);
	cairo_surface_destroy(s);
}

/* ------------------------------------------------------------------ */
/* 介面：今天的單字／單字卡／選擇題練習                                   */
/* ------------------------------------------------------------------ */

enum { PAGE_HOME, PAGE_CARD, PAGE_QUIZ };
static int page;
static int card_show_zh;
static char card_msg[256];

static int quiz_order[QCAP], quiz_n, quiz_pos, quiz_score;
static int quiz_choice[4], quiz_correct_pos, quiz_picked;

static int used_in_choices(int idx) { for (int i = 0; i < 4; i++) if (quiz_choice[i] == idx) return 1; return 0; }

static void new_question(void)
{
	quiz_picked = -1;
	if (quiz_pos >= quiz_n) return;
	int correct_idx = quiz_order[quiz_pos];
	quiz_correct_pos = rand() % 4;
	for (int i = 0; i < 4; i++) quiz_choice[i] = -1;
	quiz_choice[quiz_correct_pos] = correct_idx;
	for (int i = 0; i < 4; i++) {
		if (i == quiz_correct_pos) continue;
		int r, tries = 0;
		do { r = rand() % eng_words_count; tries++; } while (tries < 2000 && (r == correct_idx || used_in_choices(r)));
		quiz_choice[i] = r;
	}
}

static void start_quiz(void)
{
	quiz_n = queue_n;
	for (int i = 0; i < quiz_n; i++) quiz_order[i] = queue[i];
	for (int i = quiz_n - 1; i > 0; i--) { int j = rand() % (i + 1), t = quiz_order[i]; quiz_order[i] = quiz_order[j]; quiz_order[j] = t; }
	quiz_pos = 0;
	quiz_score = 0;
	new_question();
	page = PAGE_QUIZ;
}

static void open_card(int k)
{
	cur = k;
	card_show_zh = 0;
	card_msg[0] = 0;
	page = PAGE_CARD;
}

static void build_home(PmUI *u)
{
	if (queue_n == 0) pick_today();
	pm_ui_title(u, _("小柚背單字"), _("每天背幾個英文單字：聽發音、看翻譯、選擇題練習、跟著念給小柚聽"));

	static const char *opts[] = { "5", "10", "15", "20" };
	static const int vals[] = { 5, 10, 15, 20 };
	int daily_n = pm_conf_int("assistant.english_daily", 10), sel = 1;
	for (unsigned i = 0; i < LEN(vals); i++) if (vals[i] == daily_n) sel = (int)i;
	pm_ui_group(u, _("設定"));
	if (pm_ui_choice(u, _("每天幾個單字"), opts, (int)LEN(opts), &sel)) {
		pm_conf_set_int("assistant.english_daily", vals[sel]);
		queue_n = 0;   /* 重新挑今天的單字 */
	}
	pm_ui_end(u);

	int learned = 0, done = 0;
	for (int i = 0; i < eng_words_count; i++) if (prog[i].box >= 3) learned++;
	for (int i = 0; i < queue_n; i++) if (qdone[i]) done++;
	char lv[64];
	snprintf(lv, sizeof lv, _("%d 字（共 %d 字）"), learned, eng_words_count);
	pm_ui_group(u, _("進度"));
	pm_ui_info(u, _("已經學會"), lv);
	pm_ui_meter(u, _("今天"), NULL, queue_n ? (double)done / queue_n : 0, T->sel);
	if (queue_n > 0 && pm_ui_button(u, _("開始練習（選擇題）"), _("開始"))) start_quiz();
	pm_ui_end(u);

	pm_ui_group(u, _("今天的單字"));
	if (queue_n == 0) pm_ui_info(u, _("今天沒有要背的字"), NULL);
	for (int k = 0; k < queue_n; k++) {
		int i = queue[k];
		const char *right = prog[i].box < 0 ? _("新字") : qdone[k] ? _("已複習") : _("待複習");
		/* 音標有 IPA 符號，介面字型沒有這些字，列表這裡先不顯示（避免缺字方塊），點進單字卡才看得到 */
		if (pm_ui_item(u, NULL, eng_words[i].word, NULL, right, qdone[k])) open_card(k);
	}
	pm_ui_end(u);

	pm_ui_note(u, _("單字、音標、中文翻譯取自 ECDICT（MIT 授權）；日文翻譯優先取自 JMdict"
	                "（EDRDG，CC BY-SA 4.0），沒有的字和全部韓文翻譯由本機 AI 模型翻譯、僅供參考。"));
}

static void build_card(PmUI *u)
{
	if (pm_ui_back(u, _("‹ 回今天的單字"))) { page = PAGE_HOME; return; }
	int idx = queue[cur];
	const EngWord *w = &eng_words[idx];
	pm_ui_title(u, w->word, NULL);
	show_ipa(u, w->ipa);

	pm_ui_group(u, NULL);
	if (pm_ui_button(u, _("聽發音"), _("播放"))) snd_say_lang(w->word, "en", 1);
	const char *zh_src = NULL;
	char zh[320] = "";
	if (card_show_zh) {
		pick_translation(w, zh, sizeof zh, &zh_src);
		pm_ui_info(u, _("意思"), zh);
	} else if (pm_ui_button(u, _("顯示意思"), _("顯示"))) card_show_zh = 1;
	pm_ui_end(u);
	if (card_show_zh && zh_src) pm_ui_note(u, zh_src);

	pm_ui_group(u, _("跟著念"));
	int st = lsn_state();
	if (st == LSN_REC) {
		pm_ui_meter(u, _("在聽…"), _("說完會自動停"), lsn_level(), T->sel);
		if (pm_ui_button(u, _("說完了"), _("停止"))) lsn_stop();
	} else if (st == LSN_WORK) {
		pm_ui_info(u, _("聽聽看…"), NULL);
	} else if (pm_ui_button(u, _("念這個字給小柚聽"), _("開始"))) {
		char err[200] = "";
		if (lsn_start_lang("en", err, sizeof err)) { snprintf(card_msg, sizeof card_msg, "%s", err); }
		else card_msg[0] = 0;
	}
	pm_ui_end(u);
	if (card_msg[0]) pm_ui_note(u, card_msg);

	pm_ui_group(u, NULL);
	if (pm_ui_button(u, _("記住了"), _("標記"))) { eng_mark(idx, 1); qdone[cur] = 1; }
	if (pm_ui_button(u, _("還不熟"), _("標記"))) { eng_mark(idx, 0); qdone[cur] = 1; }
	pm_ui_end(u);

	pm_ui_group(u, NULL);
	if (pm_ui_button(u, _("上一個"), _("換")) && cur > 0) open_card(cur - 1);
	if (pm_ui_button(u, _("下一個"), _("換")) && cur < queue_n - 1) open_card(cur + 1);
	pm_ui_end(u);
}

static void build_quiz(PmUI *u)
{
	if (pm_ui_back(u, _("‹ 回今天的單字"))) { page = PAGE_HOME; return; }
	if (quiz_pos >= quiz_n) {
		char t[80];
		snprintf(t, sizeof t, _("練習結束：答對 %d / %d"), quiz_score, quiz_n);
		pm_ui_title(u, t, NULL);
		if (pm_ui_button(u, _("回今天的單字"), _("回去"))) page = PAGE_HOME;
		return;
	}
	int correct_idx = quiz_choice[quiz_correct_pos];
	const EngWord *w = &eng_words[correct_idx];
	char sub[64];
	snprintf(sub, sizeof sub, _("第 %d / %d 題"), quiz_pos + 1, quiz_n);
	pm_ui_title(u, w->word, sub);
	show_ipa(u, w->ipa);
	if (pm_ui_button(u, _("聽發音"), _("播放"))) snd_say_lang(w->word, "en", 1);

	pm_ui_group(u, _("這個字的意思是？"));
	for (int i = 0; i < 4; i++) {
		char zh[320], g[80];
		pick_translation(&eng_words[quiz_choice[i]], zh, sizeof zh, NULL);
		gloss(zh, g, sizeof g);
		const char *right = quiz_picked < 0 ? NULL : i == quiz_correct_pos ? _("✓ 正確答案") : i == quiz_picked ? _("✗ 你選的") : NULL;
		if (pm_ui_item(u, NULL, g, NULL, right, quiz_picked == i) && quiz_picked < 0) {
			quiz_picked = i;
			int ok = i == quiz_correct_pos;
			if (ok) quiz_score++;
			eng_mark(correct_idx, ok);
		}
	}
	pm_ui_end(u);

	if (quiz_picked >= 0) {
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, quiz_pos + 1 < quiz_n ? _("下一題") : _("看結果"), _("繼續"))) { quiz_pos++; new_question(); }
		pm_ui_end(u);
	}
}

static void build(PmUI *u)
{
	switch (page) {
	case PAGE_CARD: build_card(u); break;
	case PAGE_QUIZ: build_quiz(u); break;
	default: build_home(u); break;
	}
}

static void tick(PmUI *u)
{
	(void)u;
	if (page != PAGE_CARD || lsn_state() == LSN_IDLE) return;
	char text[256], err[200];
	int st = lsn_poll(text, sizeof text, err, sizeof err);
	if (st == LSN_DONE) {
		int idx = queue[cur];
		int ok = heard_word(text, eng_words[idx].word);
		eng_mark(idx, ok);
		qdone[cur] = 1;
		snprintf(card_msg, sizeof card_msg, ok ? _("念對了！聽到：「%s」") : _("再試試看，小柚聽到的是：「%s」"), text);
	} else if (st == LSN_FAIL) {
		snprintf(card_msg, sizeof card_msg, "%s", err);
	}
}

/* 視窗類別跟小幫手一樣（pomelo-assistant）：選單列才會顯示「小幫手」、Dock 用小幫手的圖示，
 * 不然會顯示類別原文 pomelo-assistant-english 和一個沒有圖示的「P」 */
int eng_run(cairo_surface_t *(*icon)(int size))
{
	srand((unsigned)time(NULL));
	page = PAGE_HOME;
	return pm_ui_run(_("小柚背單字"), "pomelo-assistant", 640, 640, build, tick, 300, icon);
}
