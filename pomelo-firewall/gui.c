/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui.c — Pomelo 防火牆管理員的視窗（全部自繪；用 libpomelo 的 pm_ui_run，X11 與原生 Wayland 都能跑）
 *
 * 定位：iptables 的好用管理介面——就地讀取、就地寫回系統現有的規則，不取代、不接管 ufw／firewalld／iptables。
 * 設計原則「一眼看懂」：總覽先給結論（綠／橘／紅橫幅＋一句白話）與七個最常做的動作（新增、編輯、刪除、狀態、基本規則、
 * 匯入匯出、紀錄），再展開細節；規則一律用白話句子顯示，可展開看等價的 iptables 指令；有風險的設定在該處下方先給建議。
 * 色彩語意與網路探索一致：綠＝正常、藍＝新或資訊、橘＝注意、紅＝問題、灰＝停用、紫＝可疑；每種狀態同時有不同形狀的徽章。
 *
 * 效能：開啟時只畫外框，規則在背景執行緒讀取（pkexec 授權可能要等使用者輸入密碼）；閒置時 tick 1 秒一次，
 * 只有總覽或規則頁、而且最近有操作時，才每 5 秒低頻重讀命中計數；沒有暫存修改時才更新。 */
#define _GNU_SOURCE
#include <pomelo.h>
#include "fw.h"
#include <math.h>
#include <signal.h>
#include <unistd.h>
#include "gui-kit.h"
#include "gui-data.h"

enum { T_OVER, T_RULES, T_PROT, T_LISTS, T_LOG, T_BACKUP, T_SET, T_N };
static const char *const tab_names[T_N] = { N_("總覽"), N_("規則"), N_("防護"), N_("封鎖與允許"), N_("紀錄"), N_("備份與歷史"), N_("設定與說明") };
static int tab = T_OVER;
static int frames, loaded_once;
static double scroll_[T_N];
enum { M_NONE, M_EDIT, M_DIFF, M_COUNT, M_WIZ, M_BASIC, M_IMPORT, M_EXPORT, M_MSG, M_BAN, M_RESTORE };
static int modal = M_NONE;
static int rc_x, rc_y, rc_flag;
static char msg_title[120], msg_text[1200];

#define SIDE_W 196
static struct timespec t_start;

/* ---------------------------------------------------------------- 小工具 */
static int rc_in(double x, double y, double w, double h) { return rc_flag && rc_x >= x && rc_x < x + w && rc_y >= y && rc_y < y + h && rc_y >= clip_top_ && rc_y < clip_bot_; }
static void goto_tab(int t) { tab = t; if (t == T_LOG) { want_logs_flag = 1; reload_start(); } }
static void open_msg(const char *t, const char *m) { fw_cpy(msg_title, sizeof msg_title, t); fw_cpy(msg_text, sizeof msg_text, m); modal = M_MSG; }
static const char *fmt_ago(long t)
{
	static char b[48];
	long d = (long)now_ - t;
	if (!t) snprintf(b, sizeof b, "—");
	else if (d < 90) snprintf(b, sizeof b, "%s", _("剛剛"));
	else if (d < 5400) snprintf(b, sizeof b, "%ld %s", d / 60, _("分鐘前"));
	else if (d < 129600) snprintf(b, sizeof b, "%ld %s", d / 3600, _("小時前"));
	else snprintf(b, sizeof b, "%ld %s", d / 86400, _("天前"));
	return b;
}
static const char *fmt_num(unsigned long long v)
{
	static char b[4][32]; static int k;
	char *o = b[k++ & 3];
	if (v >= 1000000000ULL) snprintf(o, 32, "%.1f G", v / 1e9); else if (v >= 1000000) snprintf(o, 32, "%.1f M", v / 1e6); else if (v >= 10000) snprintf(o, 32, "%.1f K", v / 1e3); else snprintf(o, 32, "%llu", v);
	return o;
}
static const char *fmt_bytes(unsigned long long v)
{
	static char b[4][32]; static int k;
	char *o = b[k++ & 3];
	if (v >= (1ULL << 30)) snprintf(o, 32, "%.1f GB", v / 1073741824.0); else if (v >= (1ULL << 20)) snprintf(o, 32, "%.1f MB", v / 1048576.0); else if (v >= 1024) snprintf(o, 32, "%.1f KB", v / 1024.0); else snprintf(o, 32, "%llu B", v);
	return o;
}
static unsigned target_col(const char *t)
{
	if (!strcmp(t, "ACCEPT")) return P.good;
	if (!strcmp(t, "DROP") || !strcmp(t, "REJECT")) return P.bad;
	if (!strcmp(t, "LOG") || !strcmp(t, "NFLOG")) return P.info;
	if (!strcmp(t, "RETURN")) return P.gray;
	return P.purple;
}
static const char *target_name(const char *t)
{
	if (!strcmp(t, "ACCEPT")) return _("允許");
	if (!strcmp(t, "DROP")) return _("丟棄");
	if (!strcmp(t, "REJECT")) return _("拒絕");
	if (!strcmp(t, "LOG")) return _("記錄");
	if (!strcmp(t, "RETURN")) return _("返回");
	if (!t[0]) return _("計數");
	return _("跳轉");
}

/* ---------------------------------------------------------------- 圖示（簡單形狀） */
cairo_surface_t *fw_app_icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	double k = size / 64.0;
	cairo_scale(cr, k, k);
	pm_rrect(cr, 2, 2, 60, 60, 14, 14);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, 64);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.98, 0.72, 0.20);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.90, 0.45, 0.10);
	cairo_set_source(cr, g); cairo_fill(cr); cairo_pattern_destroy(g);
	/* 盾牌 */
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_move_to(cr, 32, 12); cairo_curve_to(cr, 40, 17, 46, 18, 50, 18); cairo_line_to(cr, 50, 32);
	cairo_curve_to(cr, 50, 44, 42, 52, 32, 56); cairo_curve_to(cr, 22, 52, 14, 44, 14, 32); cairo_line_to(cr, 14, 18);
	cairo_curve_to(cr, 18, 18, 24, 17, 32, 12); cairo_close_path(cr); cairo_fill(cr);
	/* 磚牆（防火牆）線條 */
	cairo_set_source_rgba(cr, 0.90, 0.45, 0.10, 1); cairo_set_line_width(cr, 2.6);
	for (int i = 0; i < 3; i++) { double y = 26 + i * 8; cairo_move_to(cr, 19, y); cairo_line_to(cr, 45, y); }
	cairo_move_to(cr, 28, 26); cairo_line_to(cr, 28, 34); cairo_move_to(cr, 38, 34); cairo_line_to(cr, 38, 42); cairo_move_to(cr, 32, 42); cairo_line_to(cr, 32, 48);
	cairo_stroke(cr);
	cairo_destroy(cr);
	return s;
}
static void glyph(cairo_t *cr, int i, double cx, double cy, double r, unsigned col)
{
	cairo_new_path(cr); fillc(cr, col, 1); cairo_set_line_width(cr, 1.8);
	switch (i) {
	case T_OVER: cairo_move_to(cr, cx, cy - r); cairo_curve_to(cr, cx + r * .5, cy - r * .6, cx + r * .8, cy - r * .6, cx + r * .8, cy - r * .6); cairo_line_to(cr, cx + r * .8, cy + r * .1); cairo_curve_to(cr, cx + r * .8, cy + r * .6, cx + r * .3, cy + r * .9, cx, cy + r); cairo_curve_to(cr, cx - r * .3, cy + r * .9, cx - r * .8, cy + r * .6, cx - r * .8, cy + r * .1); cairo_line_to(cr, cx - r * .8, cy - r * .6); cairo_curve_to(cr, cx - r * .8, cy - r * .6, cx - r * .5, cy - r * .6, cx, cy - r); cairo_stroke(cr); break;
	case T_RULES: for (int k = 0; k < 3; k++) { cairo_move_to(cr, cx - r * .5, cy - r * .6 + k * r * .6); cairo_line_to(cr, cx + r * .8, cy - r * .6 + k * r * .6); cairo_stroke(cr); cairo_new_sub_path(cr); cairo_arc(cr, cx - r * .85, cy - r * .6 + k * r * .6, 1.6, 0, 7); cairo_fill(cr); } break;
	case T_PROT: cairo_new_sub_path(cr); cairo_arc(cr, cx, cy, r * .8, 0, 7); cairo_stroke(cr); cairo_move_to(cr, cx, cy - r * .45); cairo_line_to(cr, cx, cy + r * .1); cairo_stroke(cr); cairo_new_sub_path(cr); cairo_arc(cr, cx, cy + r * .42, 1.5, 0, 7); cairo_fill(cr); break;
	case T_LISTS: cairo_new_sub_path(cr); cairo_arc(cr, cx, cy, r * .8, 0, 7); cairo_stroke(cr); cairo_move_to(cr, cx - r * .56, cy + r * .56); cairo_line_to(cr, cx + r * .56, cy - r * .56); cairo_stroke(cr); break;
	case T_LOG: pm_rrect(cr, cx - r * .7, cy - r * .85, r * 1.4, r * 1.7, 2, 2); cairo_stroke(cr); for (int k = 0; k < 3; k++) { cairo_move_to(cr, cx - r * .35, cy - r * .4 + k * r * .4); cairo_line_to(cr, cx + r * .35, cy - r * .4 + k * r * .4); cairo_stroke(cr); } break;
	case T_BACKUP: cairo_new_sub_path(cr); cairo_arc(cr, cx, cy, r * .8, M_PI * .2, M_PI * 1.85); cairo_stroke(cr); cairo_move_to(cr, cx + r * .55, cy - r * .85); cairo_line_to(cr, cx + r * .9, cy - r * .35); cairo_line_to(cr, cx + r * .3, cy - r * .3); cairo_stroke(cr); break;
	default: cairo_new_sub_path(cr); cairo_arc(cr, cx, cy, r * .35, 0, 7); cairo_stroke(cr); for (int k = 0; k < 8; k++) { double a = k * M_PI / 4; cairo_move_to(cr, cx + cos(a) * r * .6, cy + sin(a) * r * .6); cairo_line_to(cr, cx + cos(a) * r * .9, cy + sin(a) * r * .9); cairo_stroke(cr); } break;
	}
}

/* ---------------------------------------------------------------- 建議卡片（固定格式：標題、為什麼、建議做法、按鈕） */
typedef struct { FwAdvice a; char fp[20]; } Adv;
static double advice_card(cairo_t *cr, double x, double y, double w, const FwAdvice *a, const char *fp, const char **act_out, int *ignore_out, int draw)
{
	unsigned col = a->level == FA_BAD ? P.bad : a->level == FA_WARN ? P.warn : P.info;
	double tw = w - 64;
	char fpt[260] = "";
	if (a->fp[0]) snprintf(fpt, sizeof fpt, "%s%s", _("可能的誤報："), a->fp);
	double h1 = para(cr, 0, 0, tw, 12.5, P.dim, 18, a->why, 0), h2 = para(cr, 0, 0, tw, 12.5, P.text, 18, a->how, 0);
	double h3 = fpt[0] ? para(cr, 0, 0, tw, 11.5, P.dim, 16, fpt, 0) : 0;
	double hh = 16 + 22 + 4 + h1 + 8 + 18 + h2 + (h3 ? 6 + h3 : 0) + 12 + 30 + 14;
	if (!draw) return hh;
	box(cr, x, y, w, hh, 10, col, P.dark ? 0.12 : 0.08);
	box(cr, x, y, 5, hh, 2.5, col, 1);
	badge(cr, a->level == FA_BAD ? S_BAD : a->level == FA_WARN ? S_WARN : S_NEW, x + 28, y + 27, 8);
	double yy = y + 16;
	txte(cr, x + 48, yy + 11, w - 64, 14.5, 1, P.text, a->title);
	yy += 22 + 4;
	yy += para(cr, x + 48, yy, tw, 12.5, P.dim, 18, a->why, 1) + 8;
	txt(cr, x + 48, yy + 9, 12, 1, col, _("建議做法"));
	yy += 18;
	yy += para(cr, x + 48, yy, tw, 12.5, P.text, 18, a->how, 1);
	if (h3) { yy += 6; yy += para(cr, x + 48, yy, tw, 11.5, P.dim, 16, fpt, 1); }
	yy += 12;
	double bx = x + 48;
	if (a->btn) { double bw = btn_w(cr, _(a->btn)); if (button(cr, bx, yy, bw, 30, _(a->btn), B_PRIMARY) && act_out) *act_out = a->act; bx += bw + 10; }
	if (fp && fp[0]) { double bw = btn_w(cr, _("不再提示這一條")); if (button(cr, bx, yy, bw, 30, _("不再提示這一條"), B_GHOST) && ignore_out) *ignore_out = 1; }
	(void)fp;
	return hh;
}

/* ---------------------------------------------------------------- 狀態與建議（整份快照） */
static FwAdvice SADV[16]; static int nsadv;
static int status_level = S_OFF;            /* 綠＝S_OK、橘＝S_WARN、紅＝S_BAD、灰＝S_OFF */
static char status_title[200], status_sub[300];
static void recompute_status(void)
{
	nsadv = 0;
	if (!have_snap) { status_level = S_OFF; snprintf(status_title, sizeof status_title, "%s", load_failed ? _("尚未取得管理員授權，無法讀取規則") : _("正在讀取規則…")); status_sub[0] = 0; return; }
	ctx_detect();
	FwAdvice tmp[16]; int n = fw_advise_snap(&SNAP, &CTX, tmp, 16);
	for (int i = 0; i < n; i++) { if (fw_ignore_has(ignore_list, tmp[i].id, "snap")) continue; SADV[nsadv] = tmp[i]; nsadv++; }
	/* 現有規則本身的風險（高風險埠對全網開放等）也算進來 */
	for (int v6 = 0; v6 < 2; v6++) {
		FwChain *ic = fw_snap_chain(&SNAP, v6, "filter", "INPUT");
		for (int i = 0; ic && i < ic->nrules && nsadv < 14; i++) {
			const FwRule *r = fw_chain_rule(&SNAP, ic, i);
			if (!r || !r->structured) continue;
			FwAdvice ra[3]; int k = fw_advise_rule(&r->r, "INPUT", &CTX, ra, 3);
			for (int q = 0; q < k && nsadv < 14; q++) {
				char fp[20]; fw_advise_fp(&r->r, fp, sizeof fp);
				if (fw_ignore_has(ignore_list, ra[q].id, fp)) continue;
				if (!strcmp(ra[q].id, "managed-chain")) continue;
				char t[160]; snprintf(t, sizeof t, "%s %d %s：%s", _("INPUT 第"), r->idx, v6 ? "(IPv6)" : "", ra[q].title);
				fw_cpy(ra[q].title, sizeof ra[q].title, t);
				SADV[nsadv++] = ra[q];
			}
		}
	}
	int nrules = 0, has_input_drop = 0;
	FwChain *in = fw_snap_chain(&SNAP, 0, "filter", "INPUT");
	for (int i = 0; i < SNAP.nc; i++) if (SNAP.c[i].builtin) nrules += SNAP.c[i].nrules;
	if (in) has_input_drop = !strcmp(in->policy, "DROP") || !strcmp(in->policy, "REJECT");
	if (getenv("POMELO_FW_DEBUG")) for (int i = 0; i < nsadv; i++) fprintf(stderr, "advice[%d] %s %d %s\n", i, SADV[i].id, SADV[i].level, SADV[i].title);
	int bad = 0, warn = 0;
	for (int i = 0; i < nsadv; i++) { if (SADV[i].level == FA_BAD) bad++; else if (SADV[i].level == FA_WARN) warn++; }
	int guarded = has_input_drop || owners[0] || env_others[0] || prot_active;
	if (nrules == 0 && !guarded) { status_level = S_BAD; snprintf(status_title, sizeof status_title, "%s", _("防火牆沒有任何規則")); snprintf(status_sub, sizeof status_sub, "%s", _("所有連入本機的連線都會被允許。建議套用「基本規則」：只開放需要的服務。")); }
	else if (bad) { status_level = S_BAD; snprintf(status_title, sizeof status_title, "%s", _("防火牆有明確的問題需要處理")); snprintf(status_sub, sizeof status_sub, "%s %d %s", _("發現"), bad, _("個問題，請看下面的建議（每一條都有白話說明與建議做法）。")); }
	else if (warn || (!has_input_drop && !owners[0] && !env_others[0])) { status_level = S_WARN; snprintf(status_title, sizeof status_title, "%s", has_input_drop ? _("防火牆已啟用，有幾點可以更好") : _("防火牆已啟用，但入站預設是「允許」")); snprintf(status_sub, sizeof status_sub, "%s", _("沒有被特別擋下的連線都會通過。可以套用基本規則，或看下面的建議。")); }
	else { status_level = S_OK; snprintf(status_title, sizeof status_title, "%s", _("防火牆已啟用，保護中")); snprintf(status_sub, sizeof status_sub, "%s", has_input_drop ? _("入站預設拒絕，只放行你開放的服務。") : _("規則由其他防火牆程式把關。")); }
}

/* ---------------------------------------------------------------- 暫存修改的操作 */
static FwChainEdit *chain_edit(int v6, const char *table, const char *name)
{
	FwChain *c = fw_snap_chain(&SNAP, v6, table, name);
	if (!c) return NULL;
	return fw_edit_chain(&ES, &SNAP, c);
}
static __attribute__((unused)) int row_editable(int ri)
{
	if (ri < 0 || ri >= nrows || ROWS[ri].kind != 1) return 0;
	return ROWS[ri].r->structured || 1;
}
static int chain_user_editable(const VChain *v) { return fw_chain_editable(v->name) && strcmp(v->name, "POMELO_INPUT"); }
static void stage_delete(int ri)
{
	if (ri < 0 || ri >= nrows || ROWS[ri].kind != 1) return;
	VChain *v = &VC[ROWS[ri].ci];
	if (!chain_user_editable(v)) { toast("%s", _("這條鏈由其他程式管理，預設唯讀（直接改會在它重新載入時被覆蓋）")); return; }
	FwChainEdit *e = chain_edit(v->v6, v->table, v->name);
	if (!e) return;
	int pos = ROWS[ri].pos;
	fw_edit_delete(e, pos);
	view_rebuild();
	sel_row = -1;
	toast("%s", _("已加入待套用的變更（還沒有寫入系統）"));
}
static void stage_move(int ri, int delta)
{
	if (ri < 0 || ri >= nrows || ROWS[ri].kind != 1) return;
	VChain *v = &VC[ROWS[ri].ci];
	if (!chain_user_editable(v)) { toast("%s", _("這條鏈由其他程式管理，預設唯讀")); return; }
	FwChainEdit *e = chain_edit(v->v6, v->table, v->name);
	int pos = ROWS[ri].pos, to = pos + delta;
	if (!e || to < 0 || to >= e->n) return;
	fw_edit_move(e, pos, to);
	view_rebuild();
	for (int i = 0; i < nrows; i++) if (ROWS[i].kind == 1 && ROWS[i].ci >= 0 && !strcmp(VC[ROWS[i].ci].name, v->name) && VC[ROWS[i].ci].v6 == v->v6 && ROWS[i].pos == to) sel_row = i;
}
static void stage_move_to(int ri, int target_pos)
{
	VChain *v = &VC[ROWS[ri].ci];
	if (!chain_user_editable(v)) { toast("%s", _("這條鏈由其他程式管理，預設唯讀")); return; }
	FwChainEdit *e = chain_edit(v->v6, v->table, v->name);
	if (!e || target_pos < 0 || target_pos >= e->n) return;
	fw_edit_move(e, ROWS[ri].pos, target_pos);
	view_rebuild();
	for (int i = 0; i < nrows; i++) if (ROWS[i].kind == 1 && !strcmp(VC[ROWS[i].ci].name, v->name) && VC[ROWS[i].ci].v6 == v->v6 && ROWS[i].pos == target_pos) sel_row = i;
}
/* 停用：從鏈裡拿掉並記在「停用區」（使用者資料夾），之後可以啟用放回原位 */
static char *stash_text(void) { char p[400]; snprintf(p, sizeof p, "%s/disabled.tsv", data_dir()); return fw_slurp(p, 1 << 20, NULL); }
static void stage_disable(int ri)
{
	if (ri < 0 || ri >= nrows || ROWS[ri].kind != 1) return;
	VChain *v = &VC[ROWS[ri].ci];
	if (!chain_user_editable(v)) { toast("%s", _("這條鏈由其他程式管理，預設唯讀")); return; }
	char line[8400], p[400];
	snprintf(line, sizeof line, "%d\t%s\t%s\t%d\t%s\n", v->v6, v->table, v->name, ROWS[ri].pos, ROWS[ri].r->line);
	char *old = stash_text();
	Sb o; sb_init(&o); if (old) sb_add(&o, old); sb_add(&o, line);
	snprintf(p, sizeof p, "%s/disabled.tsv", data_dir());
	fw_atomic_write(p, o.p, o.n, 0600);
	sb_free(&o); free(old);
	stage_delete(ri);
	toast("%s", _("已停用：規則收進「停用區」，套用後從系統移除；要用時可以啟用放回原位"));
}
static __attribute__((unused)) void stage_enable_stash(int idx)
{
	char *t = stash_text();
	if (!t) return;
	int n = 0; Sb keep; sb_init(&keep);
	for (char *sp, *l = strtok_r(t, "\n", &sp); l; l = strtok_r(NULL, "\n", &sp), n++) {
		if (n != idx) { sb_add(&keep, l); sb_add(&keep, "\n"); continue; }
		int v6, pos; char tb[16], ch[48], rule[8300];
		if (sscanf(l, "%d\t%15[^\t]\t%47[^\t]\t%d\t%8299[^\n]", &v6, tb, ch, &pos, rule) == 5) {
			FwChainEdit *e = chain_edit(v6, tb, ch);
			if (e) { if (pos > e->n) pos = e->n; if (fw_edit_insert(e, pos, rule)) toast("%s", _("這條規則無法放回（鏈名不符）")); else toast("%s", _("已啟用：放回原來的位置（待套用）")); }
			else toast("%s", _("系統目前沒有這條鏈"));
		}
	}
	char p[400]; snprintf(p, sizeof p, "%s/disabled.tsv", data_dir());
	fw_atomic_write(p, keep.p ? keep.p : "", keep.n, 0600);
	sb_free(&keep); free(t);
	view_rebuild();
}

/* ---------------------------------------------------------------- 編輯表單 */
typedef struct {
	int editing;                 /* 正在編輯的列（-1＝新增） */
	int v6, ci;                  /* 家族、鏈（0 INPUT、1 OUTPUT、2 FORWARD、3 DOCKER-USER） */
	int action, proto, pos_mode, nsrc, log, ndst;
	char src[100], dst[100], dports[64], sports[64], iif[24], oif[24], state[40], limit[24], comment[100], pos_n[8];
	char chain[40], err[160], cmd[900], ex[300];
	FwAdvice adv[6]; int nadv; char fps[6][20];
	int dirty_calc; int editing_pos; int new_unstructured;
} Form;
static Form F;
static const char *const act_names[] = { N_("允許"), N_("丟棄"), N_("拒絕"), N_("只記錄") };
static const char *const act_targets[] = { "ACCEPT", "DROP", "REJECT", "LOG" };
static const char *const proto_names[] = { N_("全部"), N_("TCP"), N_("UDP"), N_("ICMP") };
static const char *const pos_names[] = { N_("自動（建議）"), N_("最前面"), N_("最後面"), N_("指定位置") };
static const char *const chain_names[] = { "INPUT", "OUTPUT", "FORWARD", "DOCKER-USER" };
static const char *const fam_names[] = { "IPv4", "IPv6" };
static int form_have_dockeruser(void) { return have_snap && fw_snap_chain(&SNAP, 0, "filter", "DOCKER-USER") != NULL; }

static void form_reset(void)
{
	memset(&F, 0, sizeof F);
	F.editing = -1; F.pos_mode = 0; F.proto = 1;
	fw_cpy(F.chain, sizeof F.chain, "INPUT");
}
static int form_to_r(FwR *r)
{
	memset(r, 0, sizeof *r);
	fw_cpy(r->target, sizeof r->target, act_targets[F.action]);
	static const char *const pn[] = { "", "tcp", "udp", "icmp" };
	fw_cpy(r->proto, sizeof r->proto, F.v6 && F.proto == 3 ? "icmpv6" : pn[F.proto]);
	char o[200];
	if (F.dports[0]) { if (fw_valid_port_spec(F.dports, o, sizeof o, 1, NULL)) { snprintf(F.err, sizeof F.err, "%s", _("目的埠格式不對（例如 22、80,443、8000-8100 或 ssh）")); return -1; } fw_cpy(r->dports, sizeof r->dports, o); }
	if (F.sports[0]) { if (fw_valid_port_spec(F.sports, o, sizeof o, 1, NULL)) { snprintf(F.err, sizeof F.err, "%s", _("來源埠格式不對")); return -1; } fw_cpy(r->sports, sizeof r->sports, o); }
	if (F.src[0] && strcmp(F.src, "any") && strcmp(F.src, "任何")) { if (fw_valid_addr_list(F.src, F.v6, o, sizeof o) || strchr(o, ',')) { snprintf(F.err, sizeof F.err, "%s", _("來源要是單一 IP 或網段（例如 192.168.1.0/24）；多個來源請分成多條規則")); return -1; } fw_cpy(r->src, sizeof r->src, o); r->nsrc = F.nsrc; }
	if (F.dst[0]) { if (fw_valid_addr_list(F.dst, F.v6, o, sizeof o) || strchr(o, ',')) { snprintf(F.err, sizeof F.err, "%s", _("目的要是單一 IP 或網段")); return -1; } fw_cpy(r->dst, sizeof r->dst, o); r->ndst = F.ndst; }
	fw_cpy(r->iif, sizeof r->iif, F.iif); fw_cpy(r->oif, sizeof r->oif, F.oif);
	fw_cpy(r->state, sizeof r->state, F.state); fw_cpy(r->limit, sizeof r->limit, F.limit); fw_cpy(r->comment, sizeof r->comment, F.comment);
	if (F.action == 2 && r->proto[0] && !strcmp(r->proto, "tcp")) fw_cpy(r->reject_with, sizeof r->reject_with, "tcp-reset");
	if (F.action == 3) { fw_cpy(r->log_prefix, sizeof r->log_prefix, "POMELO-LOG "); }
	if (fw_rule_validate(r, F.chain, F.err, sizeof F.err)) return -1;
	return 0;
}
static void form_recalc(void)
{
	F.err[0] = 0; F.cmd[0] = 0; F.ex[0] = 0; F.nadv = 0;
	FwR r;
	if (form_to_r(&r)) return;
	char sp[700];
	if (fw_rule_spec(&r, sp, sizeof sp, F.err, sizeof F.err)) return;
	fw_r_cmd(&r, F.v6, "filter", F.chain, 0, F.cmd, sizeof F.cmd);
	fw_r_explain(&r, F.chain, F.ex, sizeof F.ex);
	FwAdvice tmp[6]; int n = fw_advise_rule(&r, F.chain, &CTX, tmp, 6);
	for (int i = 0; i < n; i++) {
		char fp[20]; fw_advise_fp(&r, fp, sizeof fp);
		if (fw_ignore_has(ignore_list, tmp[i].id, fp)) continue;
		F.adv[F.nadv] = tmp[i]; fw_cpy(F.fps[F.nadv], sizeof F.fps[0], fp); F.nadv++;
	}
}
static void form_open_new(void)
{
	form_reset();
	ctx_detect();
	modal = M_EDIT; focus_id = 0; form_recalc();
}
static void form_load_row(int ri, int copy)
{
	if (ri < 0 || ri >= nrows || ROWS[ri].kind != 1) return;
	const FwRule *r = ROWS[ri].r;
	VChain *v = &VC[ROWS[ri].ci];
	if (!r->structured) { open_msg(_("進階規則（唯讀）"), _("這條規則含有無法用欄位表達的選項（例如特殊模組或目標），為了不改變它原本的意思，這裡只能檢視、停用或刪除，不能用表單編輯。\n\n你可以用「複製為指令」取得它的 iptables 指令。")); return; }
	if (!chain_user_editable(v)) { toast("%s", _("這條鏈由其他程式管理，預設唯讀；請到該程式修改")); return; }
	form_reset();
	ctx_detect();
	F.v6 = v->v6; F.editing = copy ? -1 : ri; F.editing_pos = ROWS[ri].pos;
	F.ci = !strcmp(v->name, "INPUT") ? 0 : !strcmp(v->name, "OUTPUT") ? 1 : !strcmp(v->name, "FORWARD") ? 2 : 3;
	fw_cpy(F.chain, sizeof F.chain, v->name);
	const FwR *x = &r->r;
	F.action = !strcmp(x->target, "ACCEPT") ? 0 : !strcmp(x->target, "DROP") ? 1 : !strcmp(x->target, "REJECT") ? 2 : !strcmp(x->target, "LOG") ? 3 : 0;
	F.proto = !strcmp(x->proto, "tcp") ? 1 : !strcmp(x->proto, "udp") ? 2 : (!strcmp(x->proto, "icmp") || !strcmp(x->proto, "icmpv6")) ? 3 : 0;
	fw_cpy(F.src, sizeof F.src, x->src); F.nsrc = x->nsrc; fw_cpy(F.dst, sizeof F.dst, x->dst); F.ndst = x->ndst;
	fw_cpy(F.dports, sizeof F.dports, x->dports); fw_cpy(F.sports, sizeof F.sports, x->sports); fw_cpy(F.iif, sizeof F.iif, x->iif); fw_cpy(F.oif, sizeof F.oif, x->oif);
	fw_cpy(F.state, sizeof F.state, x->state); fw_cpy(F.limit, sizeof F.limit, x->limit); fw_cpy(F.comment, sizeof F.comment, x->comment);
	F.pos_mode = 3; snprintf(F.pos_n, sizeof F.pos_n, "%d", ROWS[ri].pos + 1);
	if (copy) { F.pos_mode = 3; snprintf(F.pos_n, sizeof F.pos_n, "%d", ROWS[ri].pos + 2); }
	modal = M_EDIT; focus_id = 0; form_recalc();
}
static int insert_pos_auto(FwChainEdit *e, int action)
{
	if (action != 0) return 0;      /* 丟棄／拒絕：放最前面，才一定會生效 */
	int pos = e->n;
	for (int i = e->n - 1; i >= 0; i--) {
		FwRule r;
		if (fw_parse_rule(e->lines[i], &r)) break;
		int catch_all = r.structured && (!strcmp(r.r.target, "DROP") || !strcmp(r.r.target, "REJECT")) && !r.r.proto[0] && !r.r.src[0] && !r.r.dports[0] && !r.r.state[0] && !r.r.iif[0];
		fw_rule_free(&r);
		if (catch_all) pos = i; else break;
	}
	return pos;
}
static int form_commit(void)
{
	FwR r;
	if (form_to_r(&r)) return -1;
	char sp[700];
	if (fw_rule_spec(&r, sp, sizeof sp, F.err, sizeof F.err)) return -1;
	char line[800]; snprintf(line, sizeof line, "-A %s %s", F.chain, sp);
	FwChainEdit *e = chain_edit(F.v6, "filter", F.chain);
	if (!e) { snprintf(F.err, sizeof F.err, "%s", _("系統沒有這條鏈")); return -1; }
	if (F.editing >= 0) { if (fw_edit_replace(e, F.editing_pos, line)) { snprintf(F.err, sizeof F.err, "%s", _("無法更新這條規則")); return -1; } }
	else {
		int pos = F.pos_mode == 0 ? insert_pos_auto(e, F.action) : F.pos_mode == 1 ? 0 : F.pos_mode == 2 ? e->n : atoi(F.pos_n) - 1;
		if (pos < 0) pos = 0;
		if (pos > e->n) pos = e->n;
		if (F.log) {
			char lg[900], lsp[700]; FwR l = r;
			fw_cpy(l.target, sizeof l.target, "LOG"); l.reject_with[0] = 0; l.comment[0] = 0; fw_cpy(l.limit, sizeof l.limit, "6/min"); l.limit_burst = 10;
			snprintf(l.log_prefix, sizeof l.log_prefix, "PFW-%s-%s: ", F.action == 0 ? "ALLOW" : "DROP", F.chain);
			l.log_prefix[29] = 0;
			if (!fw_rule_spec(&l, lsp, sizeof lsp, F.err, sizeof F.err)) { snprintf(lg, sizeof lg, "-A %s %s", F.chain, lsp); if (fw_edit_insert(e, pos, lg) == 0) pos++; }
		}
		if (fw_edit_insert(e, pos, line)) { snprintf(F.err, sizeof F.err, "%s", _("無法插入規則")); return -1; }
	}
	view_rebuild();
	return 0;
}
static void form_apply_advice(const char *act)
{
	if (!act) return;
	if (!strcmp(act, "only_lan")) { fw_cpy(F.src, sizeof F.src, CTX.lan[0] ? CTX.lan : "192.168.0.0/16"); F.nsrc = 0; }
	else if (!strcmp(act, "narrow_src")) { if (CTX.my_ip[0]) snprintf(F.src, sizeof F.src, "%s", CTX.my_ip); else fw_cpy(F.src, sizeof F.src, CTX.lan[0] ? CTX.lan : "192.168.1.0/24"); }
	else if (!strcmp(act, "goto_protect")) { modal = M_NONE; goto_tab(T_PROT); return; }
	else if (!strcmp(act, "apply_basic")) { modal = M_BASIC; return; }
	form_recalc();
}

/* 版面小幫手 */
static void modal_frame(cairo_t *cr, double w, double h, const char *title, double *ox, double *oy, double *ow, double *oh)
{
	box(cr, 0, 0, W_, H_, 0, 0x000000, 0.5);
	if (w > W_ - 40) w = W_ - 40;
	if (h > H_ - 40) h = H_ - 40;
	double x = (W_ - w) / 2, y = (H_ - h) / 2;
	card(cr, x, y, w, h);
	txt(cr, x + 26, y + 32, 17, 1, P.text, title);
	*ox = x; *oy = y; *ow = w; *oh = h;
}
static void label(cairo_t *cr, double x, double y, const char *s) { txt(cr, x, y, 12.5, 0, P.dim, s); }

static void modal_edit(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 760, 770, F.editing >= 0 ? _("編輯規則") : _("新增規則"), &x, &y, &w, &h);
	modal_open = 0;
	double lx = x + 26, fy = y + 60, fw = w - 52;
	int ch = 0;
	/* 第一排：家族、鏈、動作 */
	label(cr, lx, fy, _("套用到")); 
	fy += 14;
	if (F.editing < 0) { if (segment(cr, lx, fy, 32, fam_names, 2, &F.v6)) { ch = 1; } }
	else txt(cr, lx, fy + 16, 13, 1, P.text, F.v6 ? "IPv6" : "IPv4");
	double sx = lx + (F.editing < 0 ? segment_w(cr, fam_names, 2) + 16 : 70);
	int nch = form_have_dockeruser() ? 4 : 3;
	if (F.editing < 0) { if (segment(cr, sx, fy, 32, chain_names, nch, &F.ci)) { fw_cpy(F.chain, sizeof F.chain, chain_names[F.ci]); ch = 1; } }
	else txt(cr, sx, fy + 16, 13, 1, P.text, F.chain);
	txt(cr, sx + segment_w(cr, chain_names, nch) + 14, fy + 16, 12, 0, P.dim, F.ci == 0 ? _("連入本機的封包") : F.ci == 1 ? _("從本機連出的封包") : F.ci == 2 ? _("經過本機轉送的封包") : _("Docker 官方建議放使用者規則的地方"));
	fy += 48;
	label(cr, lx, fy, _("動作")); fy += 14;
	if (segment(cr, lx, fy, 32, act_names, 4, &F.action)) ch = 1;
	double ax = lx + segment_w(cr, act_names, 4) + 16;
	label(cr, ax, fy + 16, _("協定")); 
	if (segment(cr, ax + 44, fy, 32, proto_names, 4, &F.proto)) ch = 1;
	fy += 48;
	/* 埠、來源 */
	double cw2 = (fw - 16) / 2;
	label(cr, lx, fy, F.proto == 3 ? _("目的埠（ICMP 不用填）") : _("目的埠（服務名稱、80,443、8000-8100）")); label(cr, lx + cw2 + 16, fy, _("來源（空白＝任何；IP 或網段）"));
	fy += 12;
	if (input(cr, lx, fy, cw2, 32, F.dports, sizeof F.dports, 11, "22  ssh  80,443", 0)) ch = 1;
	if (input(cr, lx + cw2 + 16, fy, cw2 - 108, 32, F.src, sizeof F.src, 12, "192.168.1.0/24", 0)) ch = 1;
	if (checkbox(cr, lx + fw - 92, fy + 16, _("相反"), &F.nsrc, 92)) ch = 1;
	fy += 46;
	label(cr, lx, fy, _("連入的網路介面（空白＝任何）")); label(cr, lx + cw2 + 16, fy, _("速率限制（空白＝不限；例如 5/sec）"));
	fy += 12;
	if (input(cr, lx, fy, cw2, 32, F.iif, sizeof F.iif, 13, "eth0", 0)) ch = 1;
	if (input(cr, lx + cw2 + 16, fy, cw2, 32, F.limit, sizeof F.limit, 14, "30/min", 0)) ch = 1;
	fy += 46;
	label(cr, lx, fy, _("備註（出現在規則裡，之後好維護）")); label(cr, lx + cw2 + 16, fy, F.editing < 0 ? _("放在哪裡（規則由上往下比對，先符合的先生效）") : _("位置"));
	fy += 12;
	if (input(cr, lx, fy, cw2, 32, F.comment, sizeof F.comment, 15, _("例如：辦公室 SSH"), 0)) ch = 1;
	if (F.editing < 0) {
		if (segment(cr, lx + cw2 + 16, fy, 32, pos_names, F.pos_mode == 3 ? 4 : 4, &F.pos_mode)) ch = 1;
		if (F.pos_mode == 3) { if (input(cr, lx + fw - 56, fy, 56, 32, F.pos_n, sizeof F.pos_n, 16, "1", 0)) ch = 1; }
	} else txt(cr, lx + cw2 + 16, fy + 16, 13, 0, P.dim, _("維持在原來的位置（可在列表上下移動）"));
	fy += 46;
	if (F.editing < 0) { if (checkbox(cr, lx, fy + 6, _("記錄命中（限速每分鐘 6 筆，加前綴，可在「紀錄」頁查看）"), &F.log, fw)) ch = 1; fy += 28; }
	if (ch) form_recalc();
	/* 預覽 */
	double py = fy + 2;
	box(cr, lx, py, fw, 92, 10, P.dark ? 0x1b1e23 : 0xf0f3f7, 1);
	if (F.err[0]) { badge(cr, S_BAD, lx + 20, py + 22, 7); para(cr, lx + 38, py + 10, fw - 52, 13, P.bad, 18, F.err, 1); }
	else {
		txt(cr, lx + 16, py + 18, 11.5, 1, P.dim, _("白話說明"));
		txte(cr, lx + 90, py + 18, fw - 106, 13.5, 1, P.text, F.ex);
		txt(cr, lx + 16, py + 46, 11.5, 1, P.dim, _("等價指令"));
		pm_font(cr, 12, 0);
		para(cr, lx + 90, py + 36, fw - 106, 12, P.text, 17, F.cmd, 1);
	}
	py += 104;
	/* 建議（固定放在下方） */
	const char *act = NULL; int ign = -1;
	double ay = py;
	double avail = y + h - 80 - ay;
	for (int i = 0; i < F.nadv && ay - py < avail - 80; i++) {
		const char *a = NULL; int ig = 0;
		double hh = advice_card(cr, lx, ay, fw, &F.adv[i], F.fps[i], &a, &ig, 1);
		if (a) act = a;
		if (ig) ign = i;
		ay += hh + 8;
		if (hh > avail) break;
	}
	if (act) form_apply_advice(act);
	if (ign >= 0) { add_ignore(F.adv[ign].id, F.fps[ign]); form_recalc(); }
	/* 按鈕 */
	double by = y + h - 56;
	if (button(cr, x + w - 26 - 140, by, 140, 36, F.editing >= 0 ? _("儲存到待套用") : _("加入待套用"), B_PRIMARY)) { form_recalc(); if (!F.err[0] && form_commit() == 0) { modal = M_NONE; toast("%s", _("已加入待套用的變更（還沒有寫入系統），請按下方「查看差異並套用」")); } }
	if (button(cr, x + w - 26 - 140 - 100, by, 90, 36, _("取消"), B_NORMAL) || U->key == XK_Escape) modal = M_NONE;
	txt(cr, x + 26, by + 18, 12, 0, P.dim, _("不會立刻改動系統：先加入待套用，看過差異並預檢之後才寫入。"));
	modal_open = 1;
}

/* ---------------------------------------------------------------- 套用：差異預覽、預檢、安全網 */
static const int timeouts[] = { 15, 30, 60, 120, 0 };
static const char *const timeout_names[] = { N_("15 秒"), N_("30 秒"), N_("60 秒"), N_("120 秒"), N_("不設") };
static int timeout_idx = 1;
static char diff_text[60000]; static int ndiff_lines;
static char warn_text[1600]; static int risk_ok;
static FwAdvice DADV[8]; static char DFP[8][20]; static int ndadv;
static long count_deadline; static int count_total = 30, count_phase;      /* 0 倒數、1 時間到已還原、2 已保留 */
static pthread_t apply_th; static volatile int apply_done; static int applying;
static char *apply_out; static int apply_rc; static char *apply_payload;
static int diff_show_cmd;

static void *apply_main(void *a)
{
	(void)a;
	pthread_mutex_lock(&client_mu);
	apply_rc = fw_client_call(CL, "apply", NULL, 0, apply_payload, &apply_out);
	pthread_mutex_unlock(&client_mu);
	__atomic_store_n(&apply_done, 1, __ATOMIC_RELEASE);
	return NULL;
}
static void diff_open(void)
{
	fw_edit_prune(&ES, &SNAP);
	if (!ES.n) { view_rebuild(); toast("%s", _("沒有需要套用的變更")); return; }
	ctx_detect();
	Sb d; sb_init(&d);
	ndiff_lines = fw_edit_diff(&ES, &SNAP, &d);
	fw_cpy(diff_text, sizeof diff_text, d.p ? d.p : "");
	sb_free(&d);
	/* 預檢 */
	FwSession ses[24]; int ns = fw_sessions(ses, 22);
	if (CTX.my_ip[0]) { fw_cpy(ses[ns].ip, sizeof ses[ns].ip, CTX.my_ip); ses[ns].lport = 22; fw_cpy(ses[ns].what, sizeof ses[ns].what, "SSH"); ns++; }
	Sb w; sb_init(&w);
	int nw = fw_precheck(&ES, &SNAP, ses, ns, &w);
	fw_cpy(warn_text, sizeof warn_text, nw && w.p ? w.p : "");
	sb_free(&w);
	risk_ok = 0;
	/* 對新增或修改的規則給建議 */
	ndadv = 0;
	for (int i = 0; i < ES.n && ndadv < 8; i++) {
		FwChain *c = fw_snap_chain(&SNAP, ES.e[i].v6, ES.e[i].table, ES.e[i].chain);
		for (int k = 0; k < ES.e[i].n && ndadv < 8; k++) {
			int existed = 0;
			for (int q = 0; c && q < c->nrules && !existed; q++) { const FwRule *o = fw_chain_rule(&SNAP, c, q); if (o && !strcmp(o->line, ES.e[i].lines[k])) existed = 1; }
			if (existed) continue;
			FwRule r; if (fw_parse_rule(ES.e[i].lines[k], &r) || !r.structured) { fw_rule_free(&r); continue; }
			FwAdvice tmp[4]; int n = fw_advise_rule(&r.r, ES.e[i].chain, &CTX, tmp, 4);
			for (int a = 0; a < n && ndadv < 8; a++) { char fp[20]; fw_advise_fp(&r.r, fp, sizeof fp); if (fw_ignore_has(ignore_list, tmp[a].id, fp)) continue; DADV[ndadv] = tmp[a]; fw_cpy(DFP[ndadv], sizeof DFP[0], fp); ndadv++; }
			fw_rule_free(&r);
		}
	}
	diff_show_cmd = 0;
	modal = M_DIFF;
}
static void apply_start(void)
{
	if (applying) return;
	Sb b; sb_init(&b);
	int to = timeouts[timeout_idx];
	fw_batch_build(&ES, to, risk_ok || !warn_text[0] ? 1 : 0, CTX.my_ip, 0, &b);
	/* 預檢警告時，必須勾選「我了解」才會帶 ACCEPT-RISK 1；沒勾選就不帶 */
	if (warn_text[0] && !risk_ok) { b.p[strstr(b.p, "ACCEPT-RISK ") - b.p + 12] = '0'; }
	free(apply_payload); apply_payload = b.p;
	count_total = to; applying = 1; apply_done = 0;
	pthread_create(&apply_th, NULL, apply_main, NULL);
}
static void apply_finish(void)
{
	pthread_join(apply_th, NULL);
	applying = 0;
	Jv *j = apply_out ? jv_parse(apply_out, strlen(apply_out), NULL, 0) : NULL;
	int code = (int)jv_num(j, "code", apply_rc);
	if (apply_rc == 0 && jv_num(j, "ok", 0)) {
		long dl = (long)jv_num(j, "deadline", 0);
		fw_edit_free(&ES);
		have_snap ? (void)0 : (void)0;
		sel_row = -1;
		if (dl > 0 || timeouts[timeout_idx] > 0) { count_deadline = dl ? dl : (long)time(NULL) + timeouts[timeout_idx]; count_phase = 0; modal = M_COUNT; }
		else { modal = M_NONE; toast("%s", _("已寫回系統的 iptables（沒有設自動還原）")); }
		reload_start();
	} else if (code == 3) {
		const char *w = jv_str(j, "warnings", "");
		fw_cpy(warn_text, sizeof warn_text, w[0] ? w : _("預檢發現風險"));
		risk_ok = 0;
		toast("%s", _("預檢發現風險，沒有套用。請看橘色說明，確認後勾選「我了解」再套用"));
	} else if (code == 2) {
		modal = M_NONE; es_clear(); reload_start();
		open_msg(_("規則在你編輯期間被其他程式改動了"), _("為了避免蓋掉別人的修改，沒有寫入任何東西。已重新讀取目前的規則，請再編輯一次。\n\n（Docker、ufw、firewalld、fail2ban 等程式可能在背景更新規則。）"));
	} else if (apply_rc == 126 || apply_rc == 127) toast("%s", _("沒有取得管理員授權（或已取消）"));
	else { open_msg(_("套用失敗"), jv_str(j, "msg", _("無法執行 helper")));  }
	jv_free(j); free(apply_out); apply_out = NULL;
}
static void modal_diff(cairo_t *cr)
{
	double x, y, w, h;
	int nl = 0; for (const char *q = diff_text; *q; q++) if (*q == '\n') nl++;
	double dh0 = 22.0 * nl + 20; if (dh0 < 80) dh0 = 80; if (dh0 > 230) dh0 = 230;
	double need = 52 + 14 + (import_note[0] ? 24 : 0) + (warn_text[0] ? para(cr, 0, 0, 880 - 52 - 60, 13, P.text, 19, warn_text, 0) + 72 : 34) + dh0 + 8 + 34 + 90;
	if (ndadv) need += 22 + advice_card(cr, 0, 0, 880 - 52, &DADV[0], DFP[0], NULL, NULL, 0) + 8 + (ndadv > 1 ? 24 * ((ndadv > 5 ? 5 : ndadv) - 1) + 24 : 0);
	modal_frame(cr, 880, need > 780 ? 780 : need, _("套用前先看看會改什麼"), &x, &y, &w, &h);
	modal_open = 0;
	double lx = x + 26, fw = w - 52, yy = y + 52;
	char sub[200]; snprintf(sub, sizeof sub, "%d %s", ES.n, _("條鏈有變更；寫回前會自動備份，只動這些鏈，其他規則一概不碰。"));
	txt(cr, lx, yy, 12.5, 0, P.dim, sub); yy += 14;
	if (import_note[0]) { badge(cr, S_WARN, lx + 8, yy + 10, 6); txte(cr, lx + 24, yy + 10, fw - 30, 12.5, 0, P.warn, import_note); yy += 24; }
	/* 預檢警告 */
	if (warn_text[0]) {
		double ph = para(cr, 0, 0, fw - 60, 13, P.text, 19, warn_text, 0) + 62;
		box(cr, lx, yy, fw, ph, 10, P.warn, P.dark ? 0.16 : 0.10); box(cr, lx, yy, 5, ph, 2.5, P.warn, 1);
		badge(cr, S_WARN, lx + 26, yy + 22, 8);
		txt(cr, lx + 44, yy + 22, 14, 1, P.text, _("預檢：這個變更可能讓你連不回來"));
		para(cr, lx + 44, yy + 32, fw - 60, 13, P.text, 19, warn_text, 1);
		checkbox(cr, lx + 44, yy + ph - 18, _("我了解這個風險，仍要套用（30 秒內沒按「保留」仍會自動還原）"), &risk_ok, fw - 60);
		yy += ph + 10;
	} else { badge(cr, S_OK, lx + 8, yy + 14, 7); txt(cr, lx + 24, yy + 14, 12.5, 0, P.good, _("預檢通過：不會切斷你目前的連線（SSH、遠端桌面）")); yy += 34; }
	/* 差異 */
	double dh = dh0;
	box(cr, lx, yy, fw, dh, 10, P.dark ? 0x1b1e23 : 0xf0f3f7, 1);
	cairo_save(cr); cairo_rectangle(cr, lx, yy, fw, dh); cairo_clip(cr);
	double ly = yy + 8; int li = 0;
	for (const char *p = diff_text; *p && ly < yy + dh; ) {
		const char *e = strchr(p, '\n'); size_t l = e ? (size_t)(e - p) : strlen(p);
		char line[600]; snprintf(line, sizeof line, "%.*s", (int)(l < 599 ? l : 599), p);
		p += l + (e ? 1 : 0);
		unsigned col = line[2] == '+' || (line[0] == ' ' && line[2] == '+') ? P.good : (line[2] == '-' ? P.bad : P.dim);
		int isrule = line[0] == ' ' && (line[2] == '+' || line[2] == '-');
		if (!isrule) { txt(cr, lx + 12, ly + 9, 12, 1, P.text, line); ly += 22; li++; continue; }
		if (col == P.good) box(cr, lx + 4, ly - 2, fw - 8, 20, 4, P.good, 0.10); else if (col == P.bad) box(cr, lx + 4, ly - 2, fw - 8, 20, 4, P.bad, 0.10);
		if (diff_show_cmd) { char c2[700]; snprintf(c2, sizeof c2, "%s %s", line[2] == '+' ? "+ iptables -A" : "- iptables -D", line + 7); txte(cr, lx + 12, ly + 8, fw - 24, 12, 0, col, c2); }
		else {
			FwRule r; char ex[260] = "";
			if (fw_parse_rule(line + 4, &r) == 0) { fw_rule_explain(&r, ex, sizeof ex); fw_rule_free(&r); }
			char t2[400]; snprintf(t2, sizeof t2, "%s  %s", line[2] == '+' ? "＋" : "－", ex[0] ? ex : line + 4);
			txte(cr, lx + 12, ly + 8, fw - 24, 12.5, 0, col, t2);
		}
		ly += 22; li++;
	}
	cairo_restore(cr);
	yy += dh + 8;
	if (button(cr, lx, yy, 150, 28, diff_show_cmd ? _("顯示白話說明") : _("顯示等價指令"), B_GHOST)) diff_show_cmd = !diff_show_cmd;
	yy += 34;
	/* 這次新增規則的建議 */
	if (ndadv) {
		txt(cr, lx, yy + 8, 13, 1, P.text, _("建議（針對這次新增或修改的規則）")); yy += 22;
		double hh = advice_card(cr, lx, yy, fw, &DADV[0], DFP[0], NULL, NULL, 0);
		const char *act = NULL; int ig = 0;
		if (yy + hh < y + h - 80) advice_card(cr, lx, yy, fw, &DADV[0], DFP[0], &act, &ig, 1);
		if (ig) { add_ignore(DADV[0].id, DFP[0]); diff_open(); }
		yy += hh + 8;
		if (ndadv > 1) {
			char hd[80]; snprintf(hd, sizeof hd, "%s %d %s", _("另外還有"), ndadv - 1, _("項提醒："));
			txt(cr, lx, yy + 8, 12.5, 1, P.dim, hd); yy += 22;
			for (int i = 1; i < ndadv && i < 5; i++) { badge(cr, DADV[i].level == FA_BAD ? S_BAD : DADV[i].level == FA_WARN ? S_WARN : S_NEW, lx + 12, yy + 9, 6); txte(cr, lx + 28, yy + 9, fw - 40, 12.5, 0, P.text, DADV[i].title); yy += 24; }
		}
	}
	/* 底部 */
	double by = y + h - 58;
	txt(cr, lx, by + 18, 12.5, 0, P.dim, _("套用後倒數：")); 
	segment(cr, lx + 80, by + 2, 32, timeout_names, 5, &timeout_idx);
	txt(cr, lx + 80 + segment_w(cr, timeout_names, 5) + 10, by + 18, 12, 0, P.dim, timeouts[timeout_idx] ? _("沒按「保留」就自動還原") : _("不會自動還原（不建議）"));
	int blocked = warn_text[0] && !risk_ok;
	if (applying) { box(cr, x + w - 26 - 150, by, 150, 36, 8, P.gray, 1); txtc(cr, x + w - 26 - 75, by + 18, 13, 1, 0xffffff, _("正在寫回…")); }
	else if (blocked) { box(cr, x + w - 26 - 150, by, 150, 36, 8, P.gray, 0.6); txtc(cr, x + w - 26 - 75, by + 18, 13, 1, 0xffffff, _("請先勾選「我了解」")); }
	else if (button(cr, x + w - 26 - 150, by, 150, 36, _("套用（可還原）"), B_PRIMARY)) apply_start();
	if (button(cr, x + w - 26 - 150 - 100, by, 90, 36, _("返回"), B_NORMAL) || U->key == XK_Escape) { if (!applying) modal = M_NONE; }
	modal_open = 1;
}
static void modal_count(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 560, 330, count_phase == 0 ? _("已套用，請確認網路與連線正常") : count_phase == 1 ? _("時間到，已自動還原") : _("已保留變更"), &x, &y, &w, &h);
	modal_open = 0;
	long left = count_deadline - (long)time(NULL);
	if (left < 0) left = 0;
	if (count_phase == 0) {
		double frac = count_total > 0 ? (double)left / count_total : 0;
		cairo_new_path(cr); cairo_set_line_width(cr, 10);
		fillc(cr, P.line, 1); cairo_arc(cr, x + 110, y + 150, 58, 0, 2 * M_PI); cairo_stroke(cr);
		unsigned c = left <= 10 ? P.bad : P.warn;
		cairo_new_path(cr); fillc(cr, c, 1); cairo_arc(cr, x + 110, y + 150, 58, -M_PI / 2, -M_PI / 2 + 2 * M_PI * frac); cairo_stroke(cr);
		char b[16]; snprintf(b, sizeof b, "%ld", left);
		txtc(cr, x + 110, y + 148, 40, 1, c, b); txtc(cr, x + 110, y + 182, 12, 0, P.dim, _("秒"));
		para(cr, x + 210, y + 80, w - 240, 14, P.text, 22, _("新規則已經寫入。如果網路和你的連線都正常，請按「保留」。\n\n沒有在倒數結束前按保留，系統會自動回復到套用前的規則——即使這個視窗當掉、連線中斷也會還原。"), 1);
		if (button(cr, x + w - 26 - 150, y + h - 60, 150, 38, _("保留變更"), B_PRIMARY)) {
			char *o = NULL; pthread_mutex_lock(&client_mu); fw_client_call(CL, "confirm", NULL, 0, NULL, &o); pthread_mutex_unlock(&client_mu); free(o);
			count_phase = 2; toast("%s", _("已保留")); reload_start();
		}
		if (button(cr, x + w - 26 - 150 - 140, y + h - 60, 130, 38, _("現在就還原"), B_DANGER)) {
			char *o = NULL; pthread_mutex_lock(&client_mu); fw_client_call(CL, "revert", NULL, 0, NULL, &o); pthread_mutex_unlock(&client_mu); free(o);
			count_phase = 1; reload_start();
		}
		if (left == 0 && (long)time(NULL) > count_deadline + 1) { count_phase = 1; reload_start(); }
	} else {
		para(cr, x + 30, y + 80, w - 60, 14, P.text, 22, count_phase == 1 ? _("規則已回復到套用前的狀態。你的修改沒有保留；可以重新編輯再試一次。") : _("新的規則已經生效並保留。若之後出問題，可以在「備份與歷史」回復到任何一個舊版本。"), 1);
		if (button(cr, x + w - 26 - 120, y + h - 60, 120, 38, _("關閉"), B_PRIMARY) || U->key == XK_Escape) modal = M_NONE;
	}
	modal_open = 1;
}

/* ---------------------------------------------------------------- 基本規則、精靈、匯入匯出、封鎖、訊息 */
static int basic_sel;
static void basic_stage(const char *id)
{
	ctx_detect();
	for (int f = 0; f < 2; f++) {
		FwChain *ch = fw_snap_chain(&SNAP, f, "filter", "INPUT");
		if (!ch) continue;
		char **ls; int n;
		if (fw_template_lines(id, &SNAP, f, &ls, &n, CTX.my_ip) < 0) continue;
		FwChainEdit *e = fw_edit_chain(&ES, &SNAP, ch);
		for (int i = 0; i < n; i++) fw_edit_insert(e, i, ls[i]);
		fw_lines_free(ls, n);
		fw_cpy(e->policy, sizeof e->policy, "DROP");
	}
	view_rebuild();
}
static void modal_basic(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 860, 700, _("基本規則（開箱即用）"), &x, &y, &w, &h);
	modal_open = 0;
	const FwTemplateInfo *ti; int nt = fw_templates(&ti);
	double lx = x + 26, fw = w - 52, yy = y + 56;
	para(cr, lx, yy, fw, 13, P.dim, 19, _("一組常用的入站規則：允許本機內部通訊、已建立的連線、DHCP、ping（限速）與 SSH，丟棄無效封包，其餘入站預設拒絕。已經存在的規則不會重複加入；套用前會先給你看差異，並有 30 秒自動還原。"), 1);
	yy += 60;
	for (int i = 0; i < nt; i++) {
		double cw = (fw - 3 * 12) / 4;
		double cx = lx + i * (cw + 12);
		int sel = basic_sel == i;
		card(cr, cx, yy, cw, 120);
		if (sel) { box(cr, cx - 1, yy - 1, cw + 2, 122, 12, P.accent, 0.35); box(cr, cx, yy, cw, 120, 11.5, P.card, 1); }
		txt(cr, cx + 14, yy + 22, 14, 1, P.text, _(ti[i].name));
		para(cr, cx + 14, yy + 36, cw - 28, 11.5, P.dim, 16, _(ti[i].desc), 1);
		if (clk(cx, yy, cw, 120)) basic_sel = i;
	}
	yy += 136;
	/* 預覽將加入的規則 */
	txt(cr, lx, yy + 6, 13.5, 1, P.text, _("將加入 INPUT 最前面的規則（IPv4）"));
	yy += 24;
	char **ls; int n = 0;
	ctx_detect();
	if (fw_template_lines(ti[basic_sel].id, &SNAP, 0, &ls, &n, CTX.my_ip) == 0) {
		double bh = 20 * (n > 0 ? n : 1) + 14;
		if (bh > 170) bh = 170;
		box(cr, lx, yy, fw, bh, 10, P.dark ? 0x1b1e23 : 0xf0f3f7, 1);
		if (!n) txt(cr, lx + 14, yy + 20, 12.5, 0, P.dim, _("這些規則已經都存在，不需要新增"));
		for (int i = 0; i < n && i < 8; i++) { FwRule r; char ex[260] = ""; if (fw_parse_rule(ls[i], &r) == 0) { fw_rule_explain(&r, ex, sizeof ex); fw_rule_free(&r); } txte(cr, lx + 14, yy + 17 + i * 20, fw - 28, 12.5, 0, P.good, ex); }
		fw_lines_free(ls, n);
		yy += bh + 8;
	}
	/* 套用前的建議 */
	FwAdvice a; memset(&a, 0, sizeof a); a.level = FA_WARN;
	int strict = !strcmp(ti[basic_sel].id, "strict");
	char title[160]; snprintf(title, sizeof title, "%s", strict ? _("嚴格範本會把 SSH 也關掉") : _("入站預設政策會改成「拒絕」"));
	fw_cpy(a.title, sizeof a.title, title);
	fw_cpy(a.why, sizeof a.why, strict ? _("沒有列出的連線都會被擋下，包括遠端登入。") : _("沒有列在規則裡的連入都會被丟棄；如果這台主機提供別的服務（網站、資料庫…），要另外開放。"));
	snprintf(a.how, sizeof a.how, "%s", CTX.my_ip[0] ? _("你目前連線的來源位址會自動加入「一律允許」，所以不會把你鎖在門外；套用後仍有 30 秒自動還原。") : _("套用後有 30 秒自動還原；沒按「保留」就回復，不會把你鎖在門外。"));
	double ah = advice_card(cr, lx, yy, fw, &a, "", NULL, NULL, 0);
	if (yy + ah < y + h - 70) advice_card(cr, lx, yy, fw, &a, "", NULL, NULL, 1);
	double by = y + h - 56;
	if (button(cr, x + w - 26 - 190, by, 190, 36, _("加入待套用並看差異"), B_PRIMARY)) { basic_stage(ti[basic_sel].id); if (ES.n) diff_open(); else { modal = M_NONE; toast("%s", _("這些規則都已經存在")); } }
	if (button(cr, x + w - 26 - 190 - 100, by, 90, 36, _("取消"), B_NORMAL) || U->key == XK_Escape) modal = M_NONE;
	modal_open = 1;
}
static int wiz_step, wiz_kind, wiz_svc = 2;
static char wiz_ip[100], wiz_net[100];
static const struct { const char *name; const char *ports; int proto; const char *hint; } wiz_svcs[] = {
	{ N_("SSH 遠端登入"), "22", 1, N_("遠端管理用") }, { N_("網站 HTTP"), "80", 1, "" }, { N_("網站 HTTPS"), "443", 1, "" }, { N_("DNS"), "53", 2, "" },
	{ N_("檔案分享 SMB"), "445", 1, N_("高風險，建議只開區網") }, { N_("遠端桌面 RDP"), "3389", 1, N_("高風險，建議只開特定 IP") }, { N_("VNC"), "5900", 1, N_("高風險") }, { N_("MQTT"), "1883", 1, "" },
	{ N_("列印 IPP"), "631", 1, "" }, { N_("MySQL"), "3306", 1, N_("資料庫，建議不要對全網開放") },
};
static int wiz_who;
static const char *const who_names[] = { N_("任何人"), N_("只有區網"), N_("只有指定 IP") };
static void modal_wiz(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 780, 560, _("新手精靈"), &x, &y, &w, &h);
	modal_open = 0;
	double lx = x + 26, fw = w - 52, yy = y + 58;
	if (wiz_step == 0) {
		para(cr, lx, yy, fw, 13, P.dim, 19, _("選一件你想做的事，我會一步一步帶你，最後給你看將產生的規則與差異，確認後才會寫入。"), 1);
		yy += 52;
		static const char *const t[3] = { N_("我要開放一個服務"), N_("我想擋掉某個 IP"), N_("我想只讓公司網路連進來") };
		static const char *const d[3] = { N_("例如讓別人連到你的網站、SSH 或遠端桌面。"), N_("例如有人一直嘗試登入，或不想讓某個位址連到這台主機。"), N_("只允許指定的網段（例如 192.168.10.0/24）連到常用服務。") };
		for (int i = 0; i < 3; i++) {
			double cy = yy + i * 104;
			card(cr, lx, cy, fw, 92);
			if (hov(lx, cy, fw, 92)) box(cr, lx, cy, fw, 92, 11.5, P.hover, 1);
			badge(cr, i == 1 ? S_BAD : S_OK, lx + 36, cy + 46, 12);
			txt(cr, lx + 70, cy + 32, 16, 1, P.text, _(t[i])); txt(cr, lx + 70, cy + 58, 12.5, 0, P.dim, _(d[i]));
			txtr(cr, lx + fw - 20, cy + 46, 22, 0, P.dim, "›");
			if (clk(lx, cy, fw, 92)) { wiz_kind = i; wiz_step = 1; focus_id = 0; }
		}
	} else if (wiz_kind == 0) {
		txt(cr, lx, yy + 8, 14, 1, P.text, _("1. 開放哪個服務？")); yy += 26;
		for (int i = 0; i < (int)LEN_(wiz_svcs); i++) {
			double bw = 168, bx = lx + (i % 4) * (bw + 10), by = yy + (i / 4) * 44;
			int sel = wiz_svc == i;
			box(cr, bx - 0.5, by - 0.5, bw + 1, 38, 9, sel ? P.accent : P.line, 1); box(cr, bx, by, bw, 37, 8.5, sel ? mix(P.card, P.accent, 0.15) : P.card, 1);
			txte(cr, bx + 12, by + 19, bw - 20, 13, sel, P.text, _(wiz_svcs[i].name));
			if (clk(bx, by, bw, 38)) wiz_svc = i;
		}
		yy += 3 * 44 + 8;
		txt(cr, lx, yy + 8, 14, 1, P.text, _("2. 讓誰連進來？")); yy += 24;
		segment(cr, lx, yy, 34, who_names, 3, &wiz_who);
		if (wiz_who == 2) input(cr, lx + segment_w(cr, who_names, 3) + 14, yy + 1, 300, 32, wiz_ip, sizeof wiz_ip, 30, "203.0.113.5", 0);
		yy += 48;
		if (wiz_svcs[wiz_svc].hint[0]) { badge(cr, S_WARN, lx + 8, yy + 8, 7); txt(cr, lx + 24, yy + 8, 12.5, 0, P.warn, _(wiz_svcs[wiz_svc].hint)); }
	} else if (wiz_kind == 1) {
		txt(cr, lx, yy + 8, 14, 1, P.text, _("要擋掉哪個 IP 或網段？")); yy += 30;
		input(cr, lx, yy, 360, 34, wiz_ip, sizeof wiz_ip, 31, "198.51.100.7  或  198.51.100.0/24", 0);
		yy += 54;
		para(cr, lx, yy, fw, 13, P.dim, 19, _("會在 INPUT 最前面加一條「丟棄」規則（對方不會收到任何回應）。如果想要有時限的封鎖（例如 1 小時後自動解除），請到「封鎖與允許」頁，使用 Pomelo 的封鎖清單。"), 1);
	} else {
		txt(cr, lx, yy + 8, 14, 1, P.text, _("允許哪個網段？")); yy += 30;
		input(cr, lx, yy, 360, 34, wiz_net, sizeof wiz_net, 32, CTX.lan[0] ? CTX.lan : "192.168.10.0/24", 0);
		yy += 54;
		para(cr, lx, yy, fw, 13, P.dim, 19, _("會加一條規則：只有這個網段能連到 SSH、HTTP、HTTPS（22、80、443）。其他來源連這些埠不會被這條規則放行；要完全擋掉其他人，請搭配「基本規則」把入站預設改成拒絕。"), 1);
	}
	double by = y + h - 56;
	if (wiz_step > 0) {
		if (button(cr, x + w - 26 - 190, by, 190, 36, _("下一步：看規則與建議"), B_PRIMARY)) {
			form_open_new();
			if (wiz_kind == 0) {
				fw_cpy(F.dports, sizeof F.dports, wiz_svcs[wiz_svc].ports); F.proto = wiz_svcs[wiz_svc].proto; F.action = 0;
				if (wiz_who == 1) fw_cpy(F.src, sizeof F.src, CTX.lan[0] ? CTX.lan : "192.168.0.0/16"); else if (wiz_who == 2) fw_cpy(F.src, sizeof F.src, wiz_ip);
				snprintf(F.comment, sizeof F.comment, "%s", _(wiz_svcs[wiz_svc].name));
			} else if (wiz_kind == 1) { F.action = 1; F.proto = 0; fw_cpy(F.src, sizeof F.src, wiz_ip); F.v6 = strchr(wiz_ip, ':') != NULL; fw_cpy(F.comment, sizeof F.comment, "blocked by wizard"); F.pos_mode = 1; }
			else { F.action = 0; F.proto = 1; fw_cpy(F.dports, sizeof F.dports, "22,80,443"); fw_cpy(F.src, sizeof F.src, wiz_net[0] ? wiz_net : (CTX.lan[0] ? CTX.lan : "")); fw_cpy(F.comment, sizeof F.comment, "company network"); }
			form_recalc(); modal = M_EDIT;
		}
		if (button(cr, x + w - 26 - 190 - 90, by, 80, 36, _("上一步"), B_NORMAL)) wiz_step = 0;
	}
	if (button(cr, lx, by, 90, 36, _("取消"), B_NORMAL) || U->key == XK_Escape) modal = M_NONE;
	modal_open = 1;
}
static char io_path[300], io_report[2000]; static int io_fmt;
static void default_io_path(void)
{
	const char *h = getenv("HOME");
	time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm);
	snprintf(io_path, sizeof io_path, "%s/pomelo-firewall-%04d%02d%02d.%s", h ? h : ".", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, io_fmt == 0 ? "rules" : "json");
}
static void do_export(void)
{
	Sb o; sb_init(&o);
	if (io_fmt == 0) fw_export_iptables(&SNAP, &o); else fw_export_json(&SNAP, &o);
	if (fw_atomic_write(io_path, o.p, o.n, 0600) == 0) snprintf(io_report, sizeof io_report, "%s %s（%zu %s）", _("已匯出到"), io_path, o.n, _("位元組"));
	else snprintf(io_report, sizeof io_report, "%s %s", _("無法寫入"), io_path);
	sb_free(&o);
}
static void do_import(void)
{
	size_t len; char *t = fw_slurp(io_path, 4u << 20, &len);
	if (!t) { snprintf(io_report, sizeof io_report, "%s", _("讀不到檔案，或超過 4 MB 上限")); return; }
	Sb rep; sb_init(&rep); int nrej = 0;
	fw_edit_free(&ES);
	if (fw_import_text(t, len, &SNAP, &ES, &rep, &nrej)) { snprintf(io_report, sizeof io_report, "%s", rep.p ? rep.p : _("格式不對")); }
	else {
		fw_edit_prune(&ES, &SNAP);
		import_note[0] = 0; if (nrej) snprintf(import_note, sizeof import_note, "%s %d %s", _("匯入時有"), nrej, _("條規則被拒絕（不認得的選項、格式不對、唯讀的鏈），不會寫入；其餘通過驗證的部分在下面。"));
		Sb d; sb_init(&d); int n = fw_edit_diff(&ES, &SNAP, &d);
		snprintf(io_report, sizeof io_report, "%s %d %s%s\n%s", _("驗證完成：將改動"), n, _("行"), nrej ? _("（有規則被拒絕，不會寫入）") : "", rep.p ? rep.p : "");
		sb_free(&d);
		view_rebuild();
		if (ES.n) { modal = M_NONE; diff_open(); }
	}
	sb_free(&rep); free(t);
}
static void modal_io(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 720, 470, _("匯入與匯出規則"), &x, &y, &w, &h);
	modal_open = 0;
	double lx = x + 26, fw = w - 52, yy = y + 58;
	txt(cr, lx, yy + 8, 12.5, 0, P.dim, _("格式"));
	static const char *const fm[] = { N_("iptables-save（相容所有工具）"), N_("Pomelo JSON（含白話說明）") };
	if (segment(cr, lx + 50, yy - 8, 32, fm, 2, &io_fmt)) default_io_path();
	yy += 40;
	txt(cr, lx, yy + 8, 12.5, 0, P.dim, _("檔案路徑")); yy += 20;
	if (!io_path[0]) default_io_path();
	input(cr, lx, yy, fw, 34, io_path, sizeof io_path, 40, "", 0);
	yy += 52;
	if (button(cr, lx, yy, 150, 36, _("匯出目前規則"), B_PRIMARY)) do_export();
	if (button(cr, lx + 162, yy, 190, 36, _("匯入並先看差異"), B_NORMAL)) do_import();
	yy += 52;
	para(cr, lx, yy, fw, 12.5, P.dim, 18, _("匯出：目前系統的規則（IPv4 與 IPv6、所有表；不含計數）。\n匯入：先驗證格式（大小上限 4 MB、規則上限 20000 條），不認得的選項、模組或目標會被拒絕而不是亂寫；通過的部分只會改動檔案裡出現的鏈，顯示差異後才寫入，寫入前自動備份，並有 30 秒自動還原。"), 1);
	yy += 100;
	if (io_report[0]) { double hh = para(cr, 0, 0, fw - 28, 12.5, P.text, 18, io_report, 0) + 20; box(cr, lx, yy, fw, hh, 10, P.dark ? 0x1b1e23 : 0xf0f3f7, 1); para(cr, lx + 14, yy + 10, fw - 28, 12.5, P.text, 18, io_report, 1); }
	if (button(cr, x + w - 26 - 100, y + h - 56, 100, 36, _("關閉"), B_NORMAL) || U->key == XK_Escape) modal = M_NONE;
	modal_open = 1;
}
static char ban_ip[100]; static int ban_dur = 1;
static const char *const ban_dur_names[] = { N_("10 分鐘"), N_("1 小時"), N_("24 小時"), N_("永久") };
static const char *const ban_dur_arg[] = { "10m", "1h", "24h", "perm" };
static void helper_call(const char *verb, const char *const *a, int na, const char *pay, int toast_ok)
{
	char *o = NULL; int rc;
	pthread_mutex_lock(&client_mu); rc = fw_client_call(CL, verb, a, na, pay, &o); pthread_mutex_unlock(&client_mu);
	Jv *j = o ? jv_parse(o, strlen(o), NULL, 0) : NULL;
	if (rc == 0) { if (toast_ok) toast("%s", _("完成")); }
	else if (rc == 126 || rc == 127) toast("%s", _("沒有取得管理員授權（或已取消）"));
	else toast("%s", j ? jv_str(j, "msg", _("失敗")) : _("失敗"));
	jv_free(j); free(o);
	reload_start();
}
static void modal_ban(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 560, 340, _("封鎖一個 IP"), &x, &y, &w, &h);
	modal_open = 0;
	double lx = x + 26, fw = w - 52, yy = y + 58;
	txt(cr, lx, yy + 8, 12.5, 0, P.dim, _("IP 或網段")); yy += 20;
	char o[100]; int bad = ban_ip[0] && fw_valid_target_ip(ban_ip, o, sizeof o);
	input(cr, lx, yy, fw, 34, ban_ip, sizeof ban_ip, 50, "198.51.100.7  或  198.51.100.0/24", bad);
	if (bad) txt(cr, lx, yy + 48, 12, 0, P.bad, _("格式不對"));
	yy += 62;
	txt(cr, lx, yy + 8, 12.5, 0, P.dim, _("封鎖多久（到期自動解除，由 ipset 處理，不需常駐程式）")); yy += 22;
	segment(cr, lx, yy, 34, ban_dur_names, 4, &ban_dur);
	yy += 52;
	if (!env_ipset) { badge(cr, S_WARN, lx + 8, yy + 8, 7); para(cr, lx + 24, yy - 2, fw - 24, 12, P.warn, 17, _("系統沒有安裝 ipset：會退回成逐條 iptables 規則（沒有逾時，數量多時較慢）。建議安裝 ipset 套件。"), 1); }
	if (button(cr, x + w - 26 - 130, y + h - 56, 130, 36, _("封鎖"), B_DANGER) && ban_ip[0] && !bad) {
		const char *a[3] = { ban_ip, ban_dur_arg[ban_dur], "manual" };
		helper_call("ban", a, 3, NULL, 1); ban_ip[0] = 0; modal = M_NONE;
	}
	if (button(cr, x + w - 26 - 130 - 100, y + h - 56, 90, 36, _("取消"), B_NORMAL) || U->key == XK_Escape) modal = M_NONE;
	modal_open = 1;
}
static void modal_msg(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 560, 300, msg_title, &x, &y, &w, &h);
	modal_open = 0;
	para(cr, x + 26, y + 56, w - 52, 13.5, P.text, 21, msg_text, 1);
	if (button(cr, x + w - 26 - 100, y + h - 56, 100, 36, _("好"), B_PRIMARY) || U->key == XK_Escape || U->key == XK_Return) modal = M_NONE;
	modal_open = 1;
}
static char restore_name[48];
static void modal_restore(cairo_t *cr)
{
	double x, y, w, h;
	modal_frame(cr, 580, 300, _("回復到這份備份？"), &x, &y, &w, &h);
	modal_open = 0;
	para(cr, x + 26, y + 56, w - 52, 13.5, P.text, 21, _("會把 iptables 的規則整個回復成這份備份的內容（IPv4 與 IPv6）。回復前會先自動備份目前的狀態，所以隨時可以再換回來。\n\n注意：Docker、ufw 等程式在備份之後新增的規則會一併消失，直到它們重新載入。"), 1);
	if (button(cr, x + w - 26 - 130, y + h - 56, 130, 36, _("回復"), B_PRIMARY)) { const char *a[1] = { restore_name }; helper_call("restore", a, 1, NULL, 1); modal = M_NONE; }
	if (button(cr, x + w - 26 - 130 - 100, y + h - 56, 90, 36, _("取消"), B_NORMAL) || U->key == XK_Escape) modal = M_NONE;
	modal_open = 1;
}

/* ---------------------------------------------------------------- 側欄與共用元件 */
static void draw_side(cairo_t *cr)
{
	box(cr, 0, 0, SIDE_W, H_, 0, P.side, 1);
	fillc(cr, P.line, 1); cairo_rectangle(cr, SIDE_W - 1, 0, 1, H_); cairo_fill(cr);
	cairo_surface_t *ic = fw_app_icon(34);
	cairo_set_source_surface(cr, ic, 16, 16); cairo_paint(cr); cairo_surface_destroy(ic);
	txte(cr, 58, 28, SIDE_W - 66, 15, 1, P.text, _("防火牆管理員"));
	txte(cr, 58, 46, SIDE_W - 66, 11, 0, P.dim, _("iptables 的好用介面"));
	for (int i = 0; i < T_N; i++) {
		double y = 70 + i * 38 + (i == T_SET ? 8 : 0);
		int sel = tab == i, hv = hov(10, y, SIDE_W - 20, 36);
		if (sel) box(cr, 10, y, SIDE_W - 20, 36, 9, P.accent, 1); else if (hv) box(cr, 10, y, SIDE_W - 20, 36, 9, P.hover, 1);
		glyph(cr, i, 30, y + 18, 8.5, sel ? 0xffffff : P.dim);
		txte(cr, 48, y + 18, SIDE_W - 90, 13.5, sel, sel ? 0xffffff : P.text, _(tab_names[i]));
		if (i == T_RULES && ES.n) { char b[8]; snprintf(b, sizeof b, "%d", ES.n); box(cr, SIDE_W - 44, y + 8, 24, 20, 10, P.warn, 1); txtc(cr, SIDE_W - 32, y + 18, 11.5, 1, 0xffffff, b); }
		if (clk(10, y, SIDE_W - 20, 36)) goto_tab(i);
	}
	/* 底部：連線狀態 */
	double by = H_ - 70;
	box(cr, 14, by, SIDE_W - 28, 54, 10, P.card, 1);
	badge(cr, have_snap ? (env_mixed ? S_WARN : S_OK) : S_OFF, 30, by + 18, 6);
	txte(cr, 44, by + 18, SIDE_W - 66, 11.5, 1, P.text, have_snap ? (env_nft ? "iptables-nft" : env_legacy ? "iptables-legacy" : "iptables") : _("未連線"));
	txte(cr, 24, by + 38, SIDE_W - 48, 11, 0, P.dim, have_snap ? (env_mixed ? _("nft 與 legacy 並存！") : (env_others[0] ? env_others : _("系統現有規則（就地編輯）"))) : "");
}
static void page_title(cairo_t *cr, double cx, double cw, const char *t, const char *sub)
{
	txt(cr, cx + 28, 38, 22, 1, P.text, t);
	if (sub) txte(cr, cx + 28, 62, cw - 60, 12.5, 0, P.dim, sub);
}
static void pending_bar(cairo_t *cr, double cx, double cw)
{
	if (!ES.n) return;
	double h = 52, y = H_ - h - 14;
	box(cr, cx + 20, y, cw - 40, h, 12, P.dark ? 0x3a2f1a : 0xfff3df, 1);
	box(cr, cx + 20, y, 5, h, 2.5, P.warn, 1);
	badge(cr, S_WARN, cx + 46, y + h / 2, 8);
	char b[200]; snprintf(b, sizeof b, "%d %s", ES.n, _("條鏈有待套用的變更（還沒有寫入系統）"));
	txt(cr, cx + 66, y + h / 2, 13.5, 1, P.text, b);
	double bx = cx + cw - 40 - 20;
	bx -= 90; if (button(cr, bx, y + 10, 90, 32, _("放棄"), B_NORMAL)) { es_clear(); toast("%s", _("已放棄待套用的變更")); }
	bx -= 190; if (button(cr, bx, y + 10, 180, 32, _("查看差異並套用"), B_PRIMARY)) diff_open();
}

/* ---------------------------------------------------------------- 規則頁 */
static int drag_row = -1, drag_on;
static char search_buf[64];
static const char *const tbl_names[] = { "filter", "nat", "mangle", "raw" };
static const char *const fam_f_names[] = { N_("全部"), "IPv4", "IPv6" };
static const char *const act_f_names[] = { N_("全部動作"), N_("允許"), N_("丟棄"), N_("拒絕"), N_("其他") };
static void act_edit(const Arg *a) { (void)a; form_load_row(sel_row, 0); }
static void act_copy(const Arg *a) { (void)a; form_load_row(sel_row, 1); }
static void act_del(const Arg *a) { (void)a; stage_delete(sel_row); }
static void act_dis(const Arg *a) { (void)a; stage_disable(sel_row); }
static void act_up(const Arg *a) { (void)a; stage_move(sel_row, -1); }
static void act_down(const Arg *a) { (void)a; stage_move(sel_row, 1); }
static void act_cmd(const Arg *a) { (void)a; if (sel_row >= 0 && ROWS[sel_row].kind == 1) { char c[8400]; fw_rule_cmd(ROWS[sel_row].r, c, sizeof c); copy_text(c); toast("%s", _("已複製指令")); } }
static void act_new(const Arg *a) { (void)a; form_open_new(); }
static void act_import(const Arg *a) { (void)a; io_report[0] = 0; modal = M_IMPORT; }
static __attribute__((unused)) void act_wiz(const Arg *a) { (void)a; wiz_step = 0; modal = M_WIZ; }
static void act_basic(const Arg *a) { (void)a; modal = M_BASIC; }
static void act_hits(const Arg *a) { (void)a; goto_tab(T_LOG); }
static void act_first(const Arg *a) { (void)a; if (sel_row >= 0) stage_move_to(sel_row, 0); }
static void act_last(const Arg *a) { (void)a; if (sel_row >= 0 && ROWS[sel_row].kind == 1) stage_move_to(sel_row, VC[ROWS[sel_row].ci].n - 1); }
static void rule_menu(int x, int y)
{
	static MenuItem m[16]; int n = 0;
	if (sel_row < 0 || ROWS[sel_row].kind != 1) {
		m[n++] = (MenuItem){ _("新增規則…"), act_new, { 0 } };
		m[n++] = (MenuItem){ _("基本規則…"), act_basic, { 0 } };
		m[n++] = (MenuItem){ _("匯入／匯出…"), act_import, { 0 } };
		U->mx = rc_x + 22; U->my = rc_y + 12; pm_ui_menu(U, m, n); (void)x; (void)y;
		return;
	}
	int ed = chain_user_editable(&VC[ROWS[sel_row].ci]);
	int us = ROWS[sel_row].r->structured;
	m[n++] = (MenuItem){ _("編輯…"), ed && us ? act_edit : pm_menu_off, { 0 } };
	m[n++] = (MenuItem){ _("複製這條規則…"), ed && us ? act_copy : pm_menu_off, { 0 } };
	m[n++] = (MenuItem){ _("停用（收進停用區）"), ed ? act_dis : pm_menu_off, { 0 } };
	m[n++] = (MenuItem){ _("上移"), ed ? act_up : pm_menu_off, { 0 } };
	m[n++] = (MenuItem){ _("下移"), ed ? act_down : pm_menu_off, { 0 } };
	m[n++] = (MenuItem){ _("移到最前面"), ed ? act_first : pm_menu_off, { 0 } };
	m[n++] = (MenuItem){ _("移到最後面"), ed ? act_last : pm_menu_off, { 0 } };
	m[n++] = (MenuItem){ _("刪除"), ed ? act_del : pm_menu_off, { 0 } };
	m[n++] = (MenuItem){ _("複製為指令"), act_cmd, { 0 } };
	m[n++] = (MenuItem){ _("顯示命中紀錄"), act_hits, { 0 } };
	m[n++] = (MenuItem){ _("新增規則…"), act_new, { 0 } };
	U->mx = rc_x + 22; U->my = rc_y + 12; pm_ui_menu(U, m, n); (void)x; (void)y;
}
static void toolbar_btn(cairo_t *cr, double *x, double y, const char *l, int style, void (*fn)(const Arg *), int enabled)
{
	double w = btn_w(cr, l);
	if (!enabled) { box(cr, *x, y, w, 34, 8, P.card, 0.5); txtc(cr, *x + w / 2, y + 17, 13, 0, P.dim, l); }
	else if (button(cr, *x, y, w, 34, l, style)) fn(NULL);
	*x += w + 8;
}
static void page_rules(cairo_t *cr, double cx, double cw)
{
	page_title(cr, cx, cw, _("規則"), _("系統現有的 iptables 規則：由上往下比對，先符合的先生效；就地讀取、就地寫回"));
	double x = cx + 28, y = 80;
	int has = sel_row >= 0 && sel_row < nrows && ROWS[sel_row].kind == 1;
	int ed = has && chain_user_editable(&VC[ROWS[sel_row].ci]);
	toolbar_btn(cr, &x, y, _("＋ 新增規則"), B_PRIMARY, act_new, have_snap);
	toolbar_btn(cr, &x, y, _("編輯"), B_NORMAL, act_edit, ed && ROWS[sel_row].r->structured);
	toolbar_btn(cr, &x, y, _("複製"), B_NORMAL, act_copy, ed && ROWS[sel_row].r->structured);
	toolbar_btn(cr, &x, y, _("停用"), B_NORMAL, act_dis, ed);
	toolbar_btn(cr, &x, y, _("↑"), B_NORMAL, act_up, ed);
	toolbar_btn(cr, &x, y, _("↓"), B_NORMAL, act_down, ed);
	toolbar_btn(cr, &x, y, _("刪除"), B_DANGER, act_del, ed);
	if (input(cr, cx + cw - 28 - 220, y + 1, 220, 32, search_buf, sizeof search_buf, 60, _("搜尋規則、埠、IP…"), 0)) { fw_cpy(f_search, sizeof f_search, search_buf); view_rebuild(); sel_row = -1; }
	y += 46;
	int ch = 0;
	double fx = cx + 28;
	if (segment(cr, fx, y, 30, tbl_names, 4, &f_table)) ch = 1;
	fx += segment_w(cr, tbl_names, 4) + 12;
	if (segment(cr, fx, y, 30, fam_f_names, 3, &f_fam)) ch = 1;
	fx += segment_w(cr, fam_f_names, 3) + 12;
	if (segment(cr, fx, y, 30, act_f_names, 5, &f_action)) ch = 1;
	fx += segment_w(cr, act_f_names, 5) + 14;
	if (checkbox(cr, fx, y + 15, _("顯示空的鏈"), &f_show_all, 140)) ch = 1;
	if (ch) { view_rebuild(); sel_row = -1; }
	y += 44;
	/* 列表 */
	has = sel_row >= 0 && sel_row < nrows && ROWS[sel_row].kind == 1;      /* 工具列的動作可能剛重建了列 */
	/* 選取規則的建議（固定放在白話說明與指令下方）：先算高度，列表才知道還剩多少空間 */
	FwAdvice dav; char dfp[20] = ""; int have_dav = 0;
	double detail_h = 0;
	if (has) {
		Row *sr = &ROWS[sel_row];
		detail_h = 112;
		if (sr->r->structured && !fw_chain_owner(VC[sr->ci].name)) {
			FwAdvice av[3]; int na = fw_advise_rule(&sr->r->r, VC[sr->ci].name, &CTX, av, 3);
			for (int i = 0; i < na && !have_dav; i++) { fw_advise_fp(&sr->r->r, dfp, sizeof dfp); if (!fw_ignore_has(ignore_list, av[i].id, dfp)) { dav = av[i]; have_dav = 1; } }
			if (have_dav) detail_h = 74 + advice_card(cr, 0, 0, cw - 68, &dav, dfp, NULL, NULL, 0) + 12;
		}
	}
	double bottom = H_ - (ES.n ? 76 : 20) - detail_h - (has ? 10 : 0);
	double lx = cx + 20, lw = cw - 40;
	if (!have_snap) {
		card(cr, lx, y, lw, 140);
		txt(cr, lx + 24, y + 40, 16, 1, P.text, load_failed ? _("需要管理員授權才能讀取 iptables 規則") : _("正在讀取規則…"));
		txt(cr, lx + 24, y + 70, 13, 0, P.dim, _("第一次會跳出密碼視窗（polkit）；授權後在這個視窗開著的期間不會再問。"));
		if (load_failed && button(cr, lx + 24, y + 90, 160, 34, _("授權並讀取"), B_PRIMARY)) reload_start();
		return;
	}
	clip_top_ = y; clip_bot_ = bottom;
	cairo_save(cr); cairo_rectangle(cr, lx, y, lw, bottom - y); cairo_clip(cr);
	double total = 0;
	for (int i = 0; i < nrows; i++) total += ROWS[i].kind == 0 ? 44 : 50;
	if (!nrows) {
		txt(cr, lx + 20, y + 40, 14, 0, P.dim, _("沒有符合的規則"));
		if (f_action || f_search[0]) txt(cr, lx + 20, y + 66, 12.5, 0, P.dim, _("清除上面的篩選或搜尋看看"));
	}
	double view_h = bottom - y;
	if (scroll_[T_RULES] > total - view_h) scroll_[T_RULES] = total - view_h;
	if (scroll_[T_RULES] < 0) scroll_[T_RULES] = 0;
	if (inside(lx, y, lw, view_h)) scroll_[T_RULES] -= wheel_ * 56;
	if (scroll_[T_RULES] < 0) scroll_[T_RULES] = 0;
	double yy = y - scroll_[T_RULES];
	int drop_to = -1;
	for (int i = 0; i < nrows; i++) {
		Row *r = &ROWS[i];
		double rh = r->kind == 0 ? 44 : 50;
		if (yy + rh < y || yy > bottom) { yy += rh; continue; }
		if (r->kind == 0) {
			VChain *v = &VC[r->ci];
			const char *own = fw_chain_owner(v->name);
			txt(cr, lx + 6, yy + 24, 15, 1, P.text, v->name);
			double px = lx + 16 + 8 + (pm_font(cr, 15, 1), pm_textw(cr, v->name)), pw;
			char fam[24]; snprintf(fam, sizeof fam, "%s", v->v6 ? "IPv6" : "IPv4");
			pill(cr, px, yy + 24, fam, P.gray, &pw); px += pw + 6;
			if (v->builtin) { int deny = !strcmp(v->policy, "DROP") || !strcmp(v->policy, "REJECT"); char pt[60]; snprintf(pt, sizeof pt, "%s", deny ? _("預設拒絕") : _("預設允許")); int notable = !strcmp(v->table, "filter") && strcmp(v->name, "OUTPUT"); pill(cr, px, yy + 24, pt, deny ? P.good : notable ? P.warn : P.gray, &pw); px += pw + 6; }
			if (own) { char ow[80]; snprintf(ow, sizeof ow, "%s %s", _("由"), own); strcat(ow, _(" 管理（唯讀）")); pill(cr, px, yy + 24, own[0] == 'D' && !strcmp(v->name, "DOCKER-USER") ? _("Docker 建議放使用者規則") : ow, P.purple, &pw); px += pw + 6; }
			char cn[40]; snprintf(cn, sizeof cn, "%d %s", v->n, _("條規則"));
			txtr(cr, lx + lw - 12, yy + 24, 12, 0, P.dim, cn);
			if (v->orig && v->builtin) { char hh[60]; snprintf(hh, sizeof hh, "%s %s", fmt_num(v->orig->pkts), _("封包經過")); txtr(cr, lx + lw - 100, yy + 24, 12, 0, P.dim, hh); }
			fillc(cr, P.line, 1); cairo_rectangle(cr, lx, yy + 40, lw, 1); cairo_fill(cr);
		} else {
			int sel = sel_row == i;
			int hv = hov(lx, yy, lw, rh - 2);
			if (sel) box(cr, lx, yy, lw, rh - 4, 10, P.accent, P.dark ? 0.22 : 0.12);
			else if (hv) box(cr, lx, yy, lw, rh - 4, 10, P.hover, 1);
			int editable = chain_user_editable(&VC[r->ci]);
			/* 握把 */
			if (editable) { fillc(cr, P.dim, 0.7); for (int k = 0; k < 2; k++) for (int q = 0; q < 3; q++) { cairo_new_sub_path(cr); cairo_arc(cr, lx + 12 + k * 5, yy + 17 + q * 6, 1.4, 0, 7); cairo_fill(cr); } }
			if (editable && hov(lx + 4, yy, 24, rh) && U->clicked && !U->claimed) { drag_row = i; drag_on = 1; U->claimed = 1; sel_row = i; }
			char num[12]; snprintf(num, sizeof num, "%d", r->pos + 1);
			txtr(cr, lx + 56, yy + 20, 11.5, 0, P.dim, num);
			const char *tg = r->r->structured ? r->r->r.target : (r->r->r.target[0] ? r->r->r.target : "");
			double pw;
			const char *tn = r->r->structured || r->r->r.target[0] ? target_name(tg) : _("進階");
			pill(cr, lx + 66, yy + 20, tn, r->r->structured || r->r->r.target[0] ? target_col(tg) : P.purple, &pw);
			double tx = lx + 66 + pw + 12;
			double avail = lx + lw - tx - 150;
			txte(cr, tx, yy + 17, avail, 13.5, 0, P.text, r->ex);
			char sub[300] = "";
			if (r->r->structured && r->r->r.comment[0]) snprintf(sub, sizeof sub, "# %s", r->r->r.comment);
			else if (!r->r->structured) snprintf(sub, sizeof sub, "%s", r->r->why);
			if (r->is_new == 1) { double w2; pill(cr, tx, yy + 36, _("新增／修改"), P.info, &w2); txte(cr, tx + w2 + 8, yy + 36, avail - w2 - 8, 11.5, 0, P.dim, sub); }
			else if (r->is_new == 2) { double w2; pill(cr, tx, yy + 36, _("位置變更"), P.info, &w2); txte(cr, tx + w2 + 8, yy + 36, avail - w2 - 8, 11.5, 0, P.dim, sub); }
			else txte(cr, tx, yy + 36, avail, 11.5, 0, P.dim, sub);
			if (!r->r->structured) { double w2; pill(cr, lx + lw - 270, yy + 20, _("唯讀"), P.purple, &w2); }
			if (r->pk) { char h1[40]; snprintf(h1, sizeof h1, "%s %s", fmt_num(r->pk), _("封包")); txtr(cr, lx + lw - 14, yy + 17, 12.5, 1, P.text, h1); txtr(cr, lx + lw - 14, yy + 36, 11.5, 0, P.dim, fmt_bytes(r->by)); }
			else txtr(cr, lx + lw - 14, yy + 24, 12, 0, P.dim, _("尚未命中"));
			if (!drag_on && clk(lx + 28, yy, lw - 28, rh - 4)) { sel_row = i; if (U->dbl && editable && r->r->structured) form_load_row(i, 0); }
			if (drag_on && hov(lx, yy, lw, rh) && ROWS[drag_row].ci == r->ci) drop_to = i;
			if (rc_in(lx, yy, lw, rh - 4)) { sel_row = i; rule_menu(rc_x, rc_y); rc_flag = 0; }
		}
		yy += rh;
	}
	if (drag_on) {
		if (drop_to >= 0 && drop_to != drag_row) {
			double ty = y - scroll_[T_RULES];
			for (int i = 0; i < drop_to; i++) ty += ROWS[i].kind == 0 ? 44 : 50;
			if (drop_to > drag_row) ty += 46;
			box(cr, lx, ty - 2, lw, 3, 1.5, P.accent, 1);
		}
		if (U->released || !U->down) {
			if (drop_to >= 0 && drop_to != drag_row && drag_row >= 0 && drag_row < nrows) stage_move_to(drag_row, ROWS[drop_to].pos);
			drag_on = 0; drag_row = -1;
		}
	}
	if (rc_in(lx, y, lw, view_h)) { sel_row = -1; rule_menu(rc_x, rc_y); rc_flag = 0; }
	cairo_restore(cr);
	clip_top_ = 0; clip_bot_ = 1e9;
	/* 選取的規則：白話、指令、建議 */
	if (has) {
		Row *r = &ROWS[sel_row];
		double dy = bottom + 10;
		card(cr, lx, dy, lw, detail_h);
		const char *own = fw_chain_owner(VC[r->ci].name);
		txte(cr, lx + 18, dy + 22, 126, 11.5, 1, P.dim, _("白話說明"));
		txte(cr, lx + 150, dy + 22, lw - 170, 14, 1, P.text, r->ex);
		txte(cr, lx + 18, dy + 48, 126, 11.5, 1, P.dim, _("等價指令"));
		char c[900]; fw_rule_cmd(r->r, c, sizeof c);
		txte(cr, lx + 150, dy + 48, lw - 260, 12, 0, P.text, c);
		if (button(cr, lx + lw - 100, dy + 34, 82, 28, _("複製"), B_GHOST)) { copy_text(c); toast("%s", _("已複製指令")); }
		if (own) { badge(cr, S_WARN, lx + 24, dy + 82, 7); txte(cr, lx + 42, dy + 82, lw - 60, 12.5, 0, P.warn, own[0] == 'D' ? _("Docker 管理的鏈：DOCKER-USER 可以放自己的規則，其他 Docker 鏈請不要改動") : _("由其他程式管理：直接修改會在它重新載入時被覆蓋，建議到該工具設定（預設唯讀）")); }
		else if (!r->r->structured) { badge(cr, S_SUS, lx + 24, dy + 82, 7); txte(cr, lx + 42, dy + 82, lw - 60, 12.5, 0, P.purple, _("進階規則：含有無法用欄位表達的選項，原樣保留；可以停用、刪除或移動，但不能用表單編輯")); }
		else if (have_dav) {
			const char *act = NULL; int ig = 0;
			advice_card(cr, lx + 14, dy + 70, lw - 28, &dav, dfp, &act, &ig, 1);
			if (ig) { add_ignore(dav.id, dfp); recompute_status(); }
			if (act && !strcmp(act, "only_lan")) { form_load_row(sel_row, 0); form_apply_advice("only_lan"); }
			else if (act && !strcmp(act, "goto_protect")) goto_tab(T_PROT);
		}
		else { badge(cr, S_OK, lx + 24, dy + 82, 7); txt(cr, lx + 42, dy + 82, 12.5, 0, P.dim, _("這條規則沒有發現明確的風險")); }
		if (r->r->structured && !own) { }
	}
	/* 這條鏈的整體建議（被遮蔽、矛盾）：以小徽章提示在列上不重複，放在總覽 */
}

/* ---------------------------------------------------------------- 總覽 */
static void tile(cairo_t *cr, double x, double y, double w, double h, int idx, const char *title, const char *sub, void (*fn)(const Arg *), int primary)
{
	card(cr, x, y, w, h);
	int hv = hov(x, y, w, h);
	if (hv) box(cr, x, y, w, h, 11.5, P.hover, 1);
	if (primary) box(cr, x, y, w, h, 11.5, P.accent, hv ? 0.9 : 1);
	unsigned fg = primary ? 0xffffff : P.text;
	/* 圖示圓 */
	box(cr, x + 14, y + 14, 36, 36, 18, primary ? 0xffffff : P.accent, primary ? 0.25 : 0.14);
	fillc(cr, primary ? 0xffffff : P.accent, 1); cairo_set_line_width(cr, 2.2);
	double cx = x + 32, cy = y + 32;
	cairo_set_source_rgba(cr, primary ? 1 : ((P.accent >> 16) & 255) / 255.0, primary ? 1 : ((P.accent >> 8) & 255) / 255.0, primary ? 1 : (P.accent & 255) / 255.0, 1);
	switch (idx) {
	case 0: cairo_move_to(cr, cx - 8, cy); cairo_line_to(cr, cx + 8, cy); cairo_move_to(cr, cx, cy - 8); cairo_line_to(cr, cx, cy + 8); cairo_stroke(cr); break;
	case 1: cairo_move_to(cr, cx - 8, cy + 8); cairo_line_to(cr, cx - 8, cy + 3); cairo_line_to(cr, cx + 4, cy - 9); cairo_line_to(cr, cx + 9, cy - 4); cairo_line_to(cr, cx - 3, cy + 8); cairo_close_path(cr); cairo_stroke(cr); break;
	case 2: cairo_move_to(cr, cx - 7, cy - 8); cairo_line_to(cr, cx + 7, cy - 8); cairo_line_to(cr, cx + 5, cy + 9); cairo_line_to(cr, cx - 5, cy + 9); cairo_close_path(cr); cairo_stroke(cr); cairo_move_to(cr, cx - 9, cy - 8); cairo_line_to(cr, cx + 9, cy - 8); cairo_stroke(cr); break;
	case 3: cairo_move_to(cr, cx, cy - 9); cairo_line_to(cr, cx + 8, cy - 6); cairo_line_to(cr, cx + 7, cy + 3); cairo_curve_to(cr, cx + 5, cy + 7, cx + 2, cy + 8, cx, cy + 9); cairo_curve_to(cr, cx - 2, cy + 8, cx - 5, cy + 7, cx - 7, cy + 3); cairo_line_to(cr, cx - 8, cy - 6); cairo_close_path(cr); cairo_stroke(cr); break;
	case 4: cairo_move_to(cr, cx, cy - 9); cairo_line_to(cr, cx, cy + 5); cairo_move_to(cr, cx - 6, cy); cairo_line_to(cr, cx, cy + 6); cairo_line_to(cr, cx + 6, cy); cairo_move_to(cr, cx - 9, cy + 9); cairo_line_to(cr, cx + 9, cy + 9); cairo_stroke(cr); break;
	default: for (int k = 0; k < 3; k++) { cairo_move_to(cr, cx - 8, cy - 6 + k * 6); cairo_line_to(cr, cx + 8, cy - 6 + k * 6); } cairo_stroke(cr); break;
	}
	txte(cr, x + 14, y + 74, w - 28, 14.5, 1, fg, title);
	txte(cr, x + 14, y + 96, w - 28, 11.5, 0, primary ? 0xffffffcc : P.dim, sub);
	if (fn && clk(x, y, w, h)) fn(NULL);
}
static void act_new_wizard_port(const Arg *a) { (void)a; wiz_kind = 0; wiz_step = 1; modal = M_WIZ; }
static void act_new_wizard_ip(const Arg *a) { (void)a; wiz_kind = 1; wiz_step = 1; modal = M_WIZ; }
static void act_export_quick(const Arg *a) { (void)a; io_fmt = 0; io_path[0] = 0; io_report[0] = 0; modal = M_EXPORT; }
static void act_status(const Arg *a) { (void)a; goto_tab(T_SET); }
static void act_edit_goto(const Arg *a) { (void)a; goto_tab(T_RULES); toast("%s", _("在規則上點一下，再按「編輯」，或直接按兩下")); }
static void act_del_goto(const Arg *a) { (void)a; goto_tab(T_RULES); toast("%s", _("在規則上點一下，再按「刪除」")); }
static void act_log_goto(const Arg *a) { (void)a; goto_tab(T_LOG); }
static double page_overview(cairo_t *cr, double cx, double cw)
{
	page_title(cr, cx, cw, _("總覽"), NULL);
	double lx = cx + 28, lw = cw - 56, y = 80;
	/* 狀態橫幅 */
	unsigned col = state_col(status_level);
	double bh = 104;
	box(cr, lx, y, lw, bh, 14, col, P.dark ? 0.16 : 0.10);
	box(cr, lx, y, 6, bh, 3, col, 1);
	badge(cr, status_level, lx + 52, y + bh / 2, 20);
	txte(cr, lx + 92, y + 36, lw - 360, 20, 1, P.text, status_title);
	para(cr, lx + 92, y + 52, lw - 360, 13, P.dim, 19, status_sub, 1);
	if (!have_snap && load_failed && button(cr, lx + lw - 190, y + 34, 170, 36, _("授權並讀取"), B_PRIMARY)) reload_start();
	else if (have_snap && status_level != S_OK && button(cr, lx + lw - 210, y + 34, 190, 36, _("套用基本規則…"), B_PRIMARY)) modal = M_BASIC;
	y += bh + 16;
	/* 七個核心動作：新增、編輯、刪除、狀態、基本規則、匯入匯出、紀錄 */
	double tw = (lw - 6 * 12) / 7;
	tile(cr, lx + 0 * (tw + 12), y, tw, 112, 0, _("新增規則"), _("開放埠、允許 IP"), act_new, 1);
	tile(cr, lx + 1 * (tw + 12), y, tw, 112, 1, _("編輯規則"), _("改埠、來源、動作"), act_edit_goto, 0);
	tile(cr, lx + 2 * (tw + 12), y, tw, 112, 2, _("刪除規則"), _("可先看差異"), act_del_goto, 0);
	tile(cr, lx + 3 * (tw + 12), y, tw, 112, 3, _("狀態"), _("政策、命中、並存"), act_status, 0);
	tile(cr, lx + 4 * (tw + 12), y, tw, 112, 3, _("基本規則"), _("一鍵套用常用組"), act_basic, 0);
	tile(cr, lx + 5 * (tw + 12), y, tw, 112, 4, _("匯入／匯出"), _("iptables 與 JSON"), act_import, 0);
	tile(cr, lx + 6 * (tw + 12), y, tw, 112, 5, _("紀錄"), _("被擋下的連線"), act_log_goto, 0);
	y += 128;
	/* 三步內完成的常見任務 */
	txt(cr, lx, y + 10, 14, 1, P.text, _("三步內完成")); y += 26;
	double cw3 = (lw - 2 * 12) / 3;
	const char *tt[3] = { N_("開放一個埠"), N_("封鎖一個 IP"), N_("匯出目前規則") };
	const char *ts[3] = { N_("選服務、選誰能連、確認 → 完成"), N_("輸入 IP、選時間 → 完成"), N_("選格式 → 存成檔案") };
	void (*fns[3])(const Arg *) = { act_new_wizard_port, act_new_wizard_ip, act_export_quick };
	for (int i = 0; i < 3; i++) {
		double bx = lx + i * (cw3 + 12);
		card(cr, bx, y, cw3, 62);
		if (hov(bx, y, cw3, 62)) box(cr, bx, y, cw3, 62, 11.5, P.hover, 1);
		box(cr, bx + 14, y + 17, 28, 28, 14, P.accent, 1); char n[4]; snprintf(n, sizeof n, "%d", i + 1); txtc(cr, bx + 28, y + 31, 14, 1, 0xffffff, n);
		txte(cr, bx + 54, y + 24, cw3 - 70, 14, 1, P.text, _(tt[i])); txte(cr, bx + 54, y + 44, cw3 - 70, 11.5, 0, P.dim, _(ts[i]));
		if (clk(bx, y, cw3, 62)) fns[i](NULL);
	}
	y += 78;
	/* 數字卡 */
	int nin = 0, nout = 0, nfw = 0; unsigned long long hits = 0; const char *pin = "?", *pfw = "?", *pout = "?";
	if (have_snap) for (int i = 0; i < SNAP.nc; i++) {
		const FwChain *c = &SNAP.c[i];
		if (c->v6 || strcmp(c->table, "filter")) continue;
		if (!strcmp(c->name, "INPUT")) { nin = c->nrules; pin = c->policy; } else if (!strcmp(c->name, "OUTPUT")) { nout = c->nrules; pout = c->policy; } else if (!strcmp(c->name, "FORWARD")) { nfw = c->nrules; pfw = c->policy; }
		for (int k = 0; k < c->nrules; k++) { const FwRule *rr = fw_chain_rule(&SNAP, c, k); if (rr) hits += rr->pkts; }
	}
	int nbn = 0; for (int i = 0; i < nbans; i++) if (!strcmp(BANS[i].kind, "ban") || !strcmp(BANS[i].kind, "scan")) nbn++;
	double cw5 = (lw - 4 * 12) / 5;
	struct { const char *t; char v[48]; const char *s; unsigned c; } cards[5];
	cards[0].t = _("入站 INPUT"); snprintf(cards[0].v, 48, "%d", nin); cards[0].s = !strcmp(pin, "ACCEPT") ? _("預設：允許（注意）") : (!strcmp(pin, "?") ? "" : _("預設：拒絕")); cards[0].c = !strcmp(pin, "ACCEPT") ? P.warn : P.good;
	cards[1].t = _("轉送 FORWARD"); snprintf(cards[1].v, 48, "%d", nfw); cards[1].s = !strcmp(pfw, "ACCEPT") ? _("預設：允許") : _("預設：拒絕（Docker 常見）"); cards[1].c = P.dim;
	cards[2].t = _("出站 OUTPUT"); snprintf(cards[2].v, 48, "%d", nout); cards[2].s = !strcmp(pout, "ACCEPT") ? _("預設：允許") : _("預設：拒絕"); cards[2].c = P.dim;
	cards[3].t = _("命中的封包"); snprintf(cards[3].v, 48, "%s", fmt_num(hits)); cards[3].s = _("filter 表累計"); cards[3].c = P.dim;
	cards[4].t = _("被封鎖的 IP"); snprintf(cards[4].v, 48, "%d", nbn); cards[4].s = prot_active ? _("Pomelo 防護開啟") : _("Pomelo 防護關閉"); cards[4].c = prot_active ? P.good : P.dim;
	for (int i = 0; i < 5; i++) {
		double bx = lx + i * (cw5 + 12);
		card(cr, bx, y, cw5, 96);
		txt(cr, bx + 16, y + 22, 12, 0, P.dim, cards[i].t);
		txt(cr, bx + 16, y + 52, 26, 1, P.text, cards[i].v);
		txte(cr, bx + 16, y + 80, cw5 - 28, 11.5, 0, cards[i].c, cards[i].s);
	}
	y += 112;
	/* 並存與環境 */
	if (have_snap && (env_mixed || env_others[0] || owners[0])) {
		char b[400];
		snprintf(b, sizeof b, "%s%s%s%s%s", env_mixed ? _("同時有 iptables-nft 與 iptables-legacy 兩套規則集，兩邊都會評估（常見問題）。") : "", env_mixed ? " " : "", env_others[0] ? env_others : "", env_others[0] ? _(" 正在運作，兩邊的規則都會生效。") : "", owners[0] ? owners : "");
		if (owners[0]) { snprintf(b, sizeof b, "%s%s%s", env_mixed ? _("同時有 iptables-nft 與 iptables-legacy 兩套規則集，兩邊都會評估。 ") : "", _("這些規則由其他程式管理，預設唯讀："), owners); if (env_others[0]) { strcat(b, "、"); strcat(b, env_others); } strcat(b, _("。直接改它們的鏈，下次它們重新載入就會被覆蓋，建議到該工具設定。")); }
		double hh = para(cr, 0, 0, lw - 70, 13, P.text, 19, b, 0) + 26;
		box(cr, lx, y, lw, hh, 12, P.purple, P.dark ? 0.16 : 0.09); box(cr, lx, y, 5, hh, 2.5, P.purple, 1);
		badge(cr, S_SUS, lx + 30, y + hh / 2, 9);
		para(cr, lx + 56, y + 13, lw - 70, 13, P.text, 19, b, 1);
		y += hh + 12;
	}
	/* 建議（固定格式，放在狀態下方） */
	int shown = 0;
	if (nsadv) txt(cr, lx, y + 10, 14, 1, P.text, _("建議")); 
	if (nsadv) y += 26;
	for (int i = 0; i < nsadv && shown < 3; i++) {
		const char *act = NULL; int ig = 0;
		double hh = advice_card(cr, lx, y, lw, &SADV[i], "snap", NULL, NULL, 0);
		if (y + hh > H_ + 200) break;
		advice_card(cr, lx, y, lw, &SADV[i], "snap", &act, &ig, 1);
		if (ig) { add_ignore(SADV[i].id, "snap"); recompute_status(); }
		if (act && !strcmp(act, "apply_basic")) modal = M_BASIC;
		else if (act && !strcmp(act, "goto_protect")) goto_tab(T_PROT);
		y += hh + 10; shown++;
	}
	return y + 20;
}

/* ---------------------------------------------------------------- 防護頁 */
static char numbuf[40][14]; static int numinit[40];
static int numfield(cairo_t *cr, double x, double y, double w, int *val, int id, const char *unit)
{
	if (!numinit[id]) { snprintf(numbuf[id], sizeof numbuf[id], "%d", *val); numinit[id] = 1; }
	int ch = input(cr, x, y, w, 30, numbuf[id], sizeof numbuf[id], 100 + id, "", 0);
	for (char *c = numbuf[id]; *c; c++) if (!(*c >= '0' && *c <= '9')) { memmove(c, c + 1, strlen(c)); c--; ch = 1; }
	if (ch) *val = atoi(numbuf[id]);
	if (unit) txt(cr, x + w + 8, y + 15, 12.5, 0, P.dim, unit);
	return ch;
}
static void prot_row(cairo_t *cr, double lx, double *y, double lw, const char *title, const char *desc, int *on, int *changed)
{
	if (toggle(cr, lx + lw - 56, *y + 8, on)) { *changed = 1; PROT.level = 3; }
	txte(cr, lx + 18, *y + 18, lw - 100, 14, 1, P.text, title);
	txte(cr, lx + 18, *y + 38, lw - 100, 12, 0, P.dim, desc);
	*y += 56;
}
static int prot_dirty;
static void prot_apply(void)
{
	PROT.on = 1; PROT.v6 = 1;
	Sb kv; sb_init(&kv); fw_protect_format_kv(&PROT, &kv);
	char err[100];
	if (fw_protect_validate(&PROT, err, sizeof err)) { toast("%s", err); sb_free(&kv); return; }
	char *o = NULL; int rc;
	pthread_mutex_lock(&client_mu); rc = fw_client_call(CL, "protect-apply", NULL, 0, kv.p, &o); pthread_mutex_unlock(&client_mu);
	Jv *j = o ? jv_parse(o, strlen(o), NULL, 0) : NULL;
	if (rc == 0) { const char *m = jv_str(j, "msg", ""); if (m[0]) open_msg(_("防護已套用（部分功能受限）"), m); else toast("%s", _("防護已套用")); prot_dirty = 0; }
	else toast("%s", rc == 126 || rc == 127 ? _("沒有取得管理員授權（或已取消）") : (j ? jv_str(j, "msg", _("失敗")) : _("失敗")));
	jv_free(j); free(o); sb_free(&kv);
	reload_start();
}
static double page_prot(cairo_t *cr, double cx, double cw)
{
	page_title(cr, cx, cw, _("防護"), _("洪水限速、連線數限制、自動封鎖——在核心內執行（iptables＋ipset），不需要常駐程式；只使用自己的 POMELO_* 鏈"));
	double lx = cx + 28, lw = cw - 56, y = 84;
	static int init_for; if (init_for != (int)(PROT.syn_rate + PROT.ab_count * 7 + PROT.conn_max)) { memset(numinit, 0, sizeof numinit); init_for = (int)(PROT.syn_rate + PROT.ab_count * 7 + PROT.conn_max); }
	/* 狀態＋等級 */
	card(cr, lx, y, lw, 92);
	badge(cr, prot_active ? S_OK : S_OFF, lx + 34, y + 30, 11);
	txt(cr, lx + 58, y + 28, 16, 1, P.text, prot_active ? _("Pomelo 防護：開啟中") : _("Pomelo 防護：尚未開啟"));
	txte(cr, lx + 58, y + 50, lw - 460, 12.5, 0, P.dim, prot_active ? _("INPUT 最前面有一條跳轉到 POMELO_INPUT；可以一鍵移除乾淨") : _("開啟後才會建立 POMELO_* 鏈與 ipset；不會動你現有的規則"));
	static const char *const lv[] = { N_("寬鬆"), N_("標準"), N_("嚴格"), N_("自訂") };
	int lvl = PROT.level < 0 || PROT.level > 3 ? 1 : PROT.level;
	txt(cr, lx + 18, y + 76, 12, 0, P.dim, _("保護等級"));
	if (segment(cr, lx + 90, y + 58, 28, lv, 4, &lvl)) { if (lvl < 3) { char keep[64]; fw_cpy(keep, sizeof keep, PROT.ab_ports); fw_protect_defaults(&PROT, lvl); fw_cpy(PROT.ab_ports, sizeof PROT.ab_ports, keep); memset(numinit, 0, sizeof numinit); } PROT.level = lvl; prot_dirty = 1; }
	double bx = lx + lw - 18;
	bx -= 150; if (button(cr, bx, y + 28, 140, 36, prot_active ? _("更新並套用") : _("開啟防護"), B_PRIMARY)) prot_apply();
	if (prot_active) { bx -= 130; if (button(cr, bx, y + 28, 120, 36, _("一鍵移除"), B_NORMAL)) { char *o = NULL; pthread_mutex_lock(&client_mu); fw_client_call(CL, "protect-remove", NULL, 0, NULL, &o); pthread_mutex_unlock(&client_mu); free(o); toast("%s", _("已移除 Pomelo 的防護鏈與 ipset，系統其他規則沒有動")); reload_start(); } }
	y += 108;
	if (!env_ipset && have_snap) { box(cr, lx, y, lw, 46, 10, P.warn, P.dark ? 0.16 : 0.10); badge(cr, S_WARN, lx + 26, y + 23, 8); txt(cr, lx + 46, y + 23, 12.5, 0, P.text, _("沒有安裝 ipset：自動封鎖與封鎖清單需要它（逾時、數萬筆）。洪水限速與連線數限制不受影響。請安裝 ipset 套件。")); y += 58; }
	int ch = 0;
	/* 洪水與畸形封包 */
	txt(cr, lx, y + 10, 14, 1, P.text, _("洪水與畸形封包")); y += 28;
	card(cr, lx, y, lw, 56 * 4 + 4);
	double yy = y + 2;
	prot_row(cr, lx, &yy, lw, _("丟棄無效與畸形封包"), _("連線狀態不正常的封包，以及 SYN+FIN、全部旗標、無旗標等掃描與攻擊用的 TCP 組合"), &PROT.badflags, &ch); PROT.invalid = PROT.badflags;
	prot_row(cr, lx, &yy, lw, _("反欺騙"), _("丟棄不可能的來源：loopback、保留位址、自己的位址從外面進來"), &PROT.spoof_on, &ch);
	prot_row(cr, lx, &yy, lw, _("SYN 洪水限速（每個來源 IP）"), _("同一個 IP 每秒新連線超過下面的數字就丟棄（容許瞬間突發）"), &PROT.syn_on, &ch);
	if (PROT.syn_on) { txt(cr, lx + 18, yy - 56 + 56 + 0, 1, 0, P.dim, ""); }
	prot_row(cr, lx, &yy, lw, _("ping 速率限制"), _("每秒超過上限的 ping 直接丟棄；必要的 ICMP 錯誤通知與 IPv6 鄰居探索不受影響"), &PROT.icmp_on, &ch);
	y += 56 * 4 + 14;
	card(cr, lx, y, lw, 74);
	txt(cr, lx + 18, y + 24, 13, 1, P.text, _("門檻（建議值已依等級設好，自訂時再調整）"));
	double fx = lx + 18; int c2 = 0;
	txt(cr, fx, y + 54, 12.5, 0, P.dim, _("SYN／秒")); c2 |= numfield(cr, fx + 62, y + 40, 70, &PROT.syn_rate, 1, NULL); fx += 150;
	txt(cr, fx, y + 54, 12.5, 0, P.dim, _("突發")); c2 |= numfield(cr, fx + 40, y + 40, 70, &PROT.syn_burst, 2, NULL); fx += 130;
	txt(cr, fx, y + 54, 12.5, 0, P.dim, _("ping／秒")); c2 |= numfield(cr, fx + 62, y + 40, 60, &PROT.icmp_rate, 3, NULL); fx += 150;
	txt(cr, fx, y + 54, 12.5, 0, P.dim, _("同時連線上限")); c2 |= numfield(cr, fx + 92, y + 40, 70, &PROT.conn_max, 4, NULL); fx += 190;
	{ int on = PROT.conn_on; if (toggle(cr, fx, y + 42, &on)) { PROT.conn_on = on; ch = 1; } txt(cr, fx + 50, y + 54, 12.5, 0, P.dim, _("啟用連線數限制")); }
	if (c2) { PROT.level = 3; ch = 1; }
	y += 90;
	/* 自動封鎖 */
	txt(cr, lx, y + 10, 14, 1, P.text, _("自動封鎖（類似 fail2ban，在核心內執行）")); y += 28;
	card(cr, lx, y, lw, 56 + 56 + 120);
	yy = y + 2;
	prot_row(cr, lx, &yy, lw, _("同一個 IP 連線太頻繁就封鎖"), _("在時間窗內對指定埠建立超過次數的新連線 → 加入有逾時的封鎖清單（ipset），到期自動解除"), &PROT.ab_on, &ch);
	prot_row(cr, lx, &yy, lw, _("掃描／暴力連線偵測"), _("同一個 IP 每分鐘新連線超過上限就封鎖（沒有 psd 模組，所以用新連線速率近似）"), &PROT.scan_on, &ch);
	fx = lx + 18;
	txt(cr, fx, yy + 14, 12.5, 0, P.dim, _("埠"));
	if (input(cr, fx + 24, yy, 120, 30, PROT.ab_ports, sizeof PROT.ab_ports, 70, "22", 0)) { ch = 1; PROT.level = 3; } fx += 170;
	txt(cr, fx, yy + 14, 12.5, 0, P.dim, _("次數")); c2 = numfield(cr, fx + 40, yy, 56, &PROT.ab_count, 5, NULL); fx += 112;
	txt(cr, fx, yy + 14, 12.5, 0, P.dim, _("在")); c2 |= numfield(cr, fx + 22, yy, 60, &PROT.ab_window, 6, _("秒內")); fx += 130;
	txt(cr, fx, yy + 14, 12.5, 0, P.dim, _("掃描上限/分")); c2 |= numfield(cr, fx + 84, yy, 60, &PROT.scan_rate, 7, NULL); fx += 170;
	if (c2) { PROT.level = 3; ch = 1; }
	static const char *const bn[] = { N_("10 分鐘"), N_("1 小時"), N_("24 小時"), N_("永久") };
	int bi = PROT.ab_ban == 600 ? 0 : PROT.ab_ban == 3600 ? 1 : PROT.ab_ban == 86400 ? 2 : PROT.ab_ban == 0 ? 3 : 1;
	txt(cr, lx + 18, yy + 56, 12.5, 0, P.dim, _("封鎖時間"));
	if (segment(cr, lx + 90, yy + 42, 28, bn, 4, &bi)) { PROT.ab_ban = bi == 0 ? 600 : bi == 1 ? 3600 : bi == 2 ? 86400 : 0; PROT.level = 3; ch = 1; }
	double tx = lx + 90 + segment_w(cr, bn, 4) + 24;
	checkbox(cr, tx, yy + 56, _("重犯加重（×6、×24）"), &PROT.ab_escalate, 200); tx += 220;
	if (checkbox(cr, tx, yy + 56, _("私有網段不自動封鎖（防誤傷）"), &PROT.exempt_private, 260)) ch = 1;
	y += 56 + 56 + 120 + 16;
	if (ch) prot_dirty = 1;
	/* 說明 */
	Sb d; sb_init(&d); fw_protect_describe(&PROT, &d);
	double dh = para(cr, 0, 0, lw - 36, 12.5, P.text, 19, d.p ? d.p : "", 0) + 54;
	card(cr, lx, y, lw, dh);
	txt(cr, lx + 18, y + 24, 13, 1, P.text, _("目前設定的白話說明"));
	para(cr, lx + 18, y + 38, lw - 36, 12.5, P.text, 19, d.p ? d.p : "", 1);
	sb_free(&d);
	y += dh + 14;
	/* 誠實說明 */
	const char *hon = _("關於 DDoS：本機防火牆只能降低到達本機的洪水對本機的影響、擋掉可以識別的異常來源。\n如果攻擊把你的網路頻寬塞滿（volumetric DDoS），封包在到達這台主機之前就已經把線路占滿，本機防火牆無能為力——需要上游處理：聯絡 ISP、使用雲端或 CDN 的 DDoS 防護、在路由器上限速。這個工具不能「防止 DDoS」。");
	double hh = para(cr, 0, 0, lw - 70, 13, P.text, 19, hon, 0) + 26;
	box(cr, lx, y, lw, hh, 12, P.info, P.dark ? 0.15 : 0.08); box(cr, lx, y, 5, hh, 2.5, P.info, 1);
	badge(cr, S_NEW, lx + 30, y + hh / 2, 9);
	para(cr, lx + 56, y + 13, lw - 70, 13, P.text, 19, hon, 1);
	y += hh + 20;
	return y;
}

/* ---------------------------------------------------------------- 封鎖與允許 */
static int sel_ban = -1;
static void fmt_left(long left, char *o, size_t n) { if (left < 0) snprintf(o, n, "%s", _("永久")); else if (left < 90) snprintf(o, n, "%ld %s", left, _("秒")); else if (left < 5400) snprintf(o, n, "%ld %s", left / 60, _("分鐘")); else if (left < 172800) snprintf(o, n, "%ld %s", left / 3600, _("小時")); else snprintf(o, n, "%ld %s", left / 86400, _("天")); }
static void act_unban(const Arg *a) { (void)a; if (sel_ban >= 0 && sel_ban < nbans) { const char *x[1] = { BANS[sel_ban].ip }; helper_call("unban", x, 1, NULL, 1); } }
static void act_perm(const Arg *a) { (void)a; if (sel_ban >= 0 && sel_ban < nbans) { const char *x[3] = { BANS[sel_ban].ip, "perm", BANS[sel_ban].reason[0] ? BANS[sel_ban].reason : "manual" }; helper_call("ban", x, 3, NULL, 1); } }
static void act_allow_ip(const Arg *a) { (void)a; if (sel_ban >= 0 && sel_ban < nbans) { const char *x[1] = { BANS[sel_ban].ip }; helper_call("allow", x, 1, NULL, 0); helper_call("unban", x, 1, NULL, 1); } }
static void act_copy_ip(const Arg *a) { (void)a; if (sel_ban >= 0 && sel_ban < nbans) { copy_text(BANS[sel_ban].ip); toast("%s", _("已複製")); } }
static void act_ban_new(const Arg *a) { (void)a; modal = M_BAN; focus_id = 0; }
static void act_export_bans(const Arg *a)
{
	(void)a;
	Sb o; sb_init(&o);
	for (int i = 0; i < nbans; i++) if (strcmp(BANS[i].kind, "allow")) sb_printf(&o, "%s\t%s\t%ld\t%s\n", BANS[i].ip, BANS[i].kind, BANS[i].left, BANS[i].reason);
	char p[400]; snprintf(p, sizeof p, "%s/bans-%ld.tsv", getenv("HOME") ? getenv("HOME") : ".", (long)time(NULL));
	if (fw_atomic_write(p, o.p ? o.p : "", o.n, 0600) == 0) toast("%s %s", _("已匯出封鎖清單到"), p); else toast("%s", _("無法寫入"));
	sb_free(&o);
}
static void ban_menu(int x, int y)
{
	static MenuItem m[8]; int n = 0;
	if (sel_ban < 0) { m[n++] = (MenuItem){ _("封鎖一個 IP…"), act_ban_new, { 0 } }; m[n++] = (MenuItem){ _("匯出封鎖清單"), act_export_bans, { 0 } }; U->mx = rc_x + 22; U->my = rc_y + 12; pm_ui_menu(U, m, n); (void)x; (void)y; return; }
	int allow = !strcmp(BANS[sel_ban].kind, "allow");
	m[n++] = (MenuItem){ allow ? _("從白名單移除") : _("解除封鎖"), allow ? act_unban : act_unban, { 0 } };
	if (!allow) m[n++] = (MenuItem){ _("改成永久封鎖"), act_perm, { 0 } };
	if (!allow) m[n++] = (MenuItem){ _("加入白名單（並解除封鎖）"), act_allow_ip, { 0 } };
	m[n++] = (MenuItem){ _("複製 IP"), act_copy_ip, { 0 } };
	m[n++] = (MenuItem){ _("封鎖一個 IP…"), act_ban_new, { 0 } };
	U->mx = rc_x + 22; U->my = rc_y + 12; pm_ui_menu(U, m, n); (void)x; (void)y;
}
static char allow_ip[100];
static double page_lists(cairo_t *cr, double cx, double cw)
{
	page_title(cr, cx, cw, _("封鎖與允許"), _("用 ipset 實作：數萬筆也快，到期自動解除；白名單優先於封鎖，不會被自動封鎖"));
	double lx = cx + 28, lw = cw - 56, y = 80;
	double x = lx;
	toolbar_btn(cr, &x, y, _("＋ 封鎖一個 IP"), B_DANGER, act_ban_new, 1);
	toolbar_btn(cr, &x, y, _("匯出封鎖清單"), B_NORMAL, act_export_bans, 1);
	y += 52;
	double lw2 = lw * 0.62 - 8, rw = lw - lw2 - 16;
	txt(cr, lx, y + 8, 14, 1, P.text, _("封鎖清單"));
	txt(cr, lx + lw2 + 16, y + 8, 14, 1, P.text, _("允許清單（白名單）"));
	y += 26;
	double top = y, bottom = H_ - 20;
	card(cr, lx, top, lw2, bottom - top); card(cr, lx + lw2 + 16, top, rw, 190);
	clip_top_ = top; clip_bot_ = bottom;
	cairo_save(cr); cairo_rectangle(cr, lx, top, lw2, bottom - top); cairo_clip(cr);
	int nb = 0;
	double yy = top + 6 - scroll_[T_LISTS];
	if (inside(lx, top, lw2, bottom - top)) scroll_[T_LISTS] -= wheel_ * 56;
	if (scroll_[T_LISTS] < 0) scroll_[T_LISTS] = 0;
	for (int i = 0; i < nbans; i++) {
		if (!strcmp(BANS[i].kind, "allow")) continue;
		nb++;
		if (yy + 52 < top || yy > bottom) { yy += 52; continue; }
		int sel = sel_ban == i, hv = hov(lx + 4, yy, lw2 - 8, 48);
		if (sel) box(cr, lx + 6, yy, lw2 - 12, 48, 9, P.accent, P.dark ? 0.22 : 0.12); else if (hv) box(cr, lx + 6, yy, lw2 - 12, 48, 9, P.hover, 1);
		badge(cr, !strcmp(BANS[i].kind, "scan") ? S_SUS : BANS[i].left < 0 ? S_BAD : S_WARN, lx + 28, yy + 24, 8);
		txt(cr, lx + 48, yy + 17, 14, 1, P.text, BANS[i].ip);
		const char *rs = BANS[i].reason[0] ? BANS[i].reason : (!strcmp(BANS[i].kind, "scan") ? _("掃描／連線過於頻繁（自動）") : _("連線過於頻繁（自動）"));
		txte(cr, lx + 48, yy + 36, lw2 - 260, 12, 0, P.dim, rs);
		char lf[48]; fmt_left(BANS[i].left, lf, sizeof lf);
		char tl[80]; snprintf(tl, sizeof tl, "%s %s", BANS[i].left < 0 ? "" : _("剩"), lf);
		double pw; pill(cr, lx + lw2 - 160, yy + 17, !strcmp(BANS[i].kind, "scan") ? _("自動：掃描") : (BANS[i].reason[0] && strcmp(BANS[i].reason, "ssh-log") ? _("手動") : _("自動")), !strcmp(BANS[i].kind, "scan") ? P.purple : P.gray, &pw);
		txtr(cr, lx + lw2 - 16, yy + 17, 13, 1, P.text, tl);
		if (BANS[i].since) txtr(cr, lx + lw2 - 16, yy + 36, 11.5, 0, P.dim, fmt_ago(BANS[i].since));
		if (clk(lx + 6, yy, lw2 - 12, 48)) sel_ban = i;
		if (rc_in(lx + 6, yy, lw2 - 12, 48)) { sel_ban = i; ban_menu(rc_x, rc_y); rc_flag = 0; }
		yy += 52;
	}
	if (!nb) { txt(cr, lx + 24, top + 40, 14, 0, P.dim, _("目前沒有被封鎖的 IP")); para(cr, lx + 24, top + 56, lw2 - 48, 12.5, P.dim, 18, _("手動封鎖、Pomelo 防護的自動封鎖（連線太頻繁）與日誌式自動封鎖都會出現在這裡。可以右鍵：解除封鎖、改永久、加入白名單、複製 IP。"), 1); }
	if (rc_in(lx, top, lw2, bottom - top)) { sel_ban = -1; ban_menu(rc_x, rc_y); rc_flag = 0; }
	cairo_restore(cr); clip_top_ = 0; clip_bot_ = 1e9;
	/* 白名單 */
	double rx = lx + lw2 + 16;
	input(cr, rx + 14, top + 12, rw - 120, 32, allow_ip, sizeof allow_ip, 80, _("加入允許的 IP 或網段"), 0);
	if (button(cr, rx + rw - 96, top + 12, 82, 32, _("加入"), B_PRIMARY) && allow_ip[0]) { const char *a[1] = { allow_ip }; helper_call("allow", a, 1, NULL, 1); allow_ip[0] = 0; }
	double ay = top + 56; int na = 0;
	for (int i = 0; i < nbans; i++) {
		if (strcmp(BANS[i].kind, "allow") || na >= 4) continue;
		na++;
		badge(cr, S_OK, rx + 28, ay + 14, 7); txt(cr, rx + 46, ay + 14, 13, 1, P.text, BANS[i].ip);
		if (button(cr, rx + rw - 80, ay, 64, 26, _("移除"), B_GHOST)) { const char *a[1] = { BANS[i].ip }; helper_call("unallow", a, 1, NULL, 1); }
		ay += 32;
	}
	if (!na) txt(cr, rx + 18, ay + 14, 12.5, 0, P.dim, _("白名單是空的"));
	para(cr, rx + 14, top + 200, rw - 28, 12, P.dim, 17, _("白名單的 IP 永遠不會被封鎖。開啟防護時，你目前連線的來源會自動加入。\n\n白名單用 ipset 實作，在 Pomelo 防護的最前面放行；要讓某個 IP 連到特定埠，請到「規則」頁新增規則。"), 1);
	return 0;
}

/* ---------------------------------------------------------------- 紀錄 */
static char log_filter[64];
static void act_export_log(const Arg *a)
{
	(void)a;
	Sb o; sb_init(&o); sb_add(&o, "time,prefix,src,dst,proto,dport,iface\n");
	for (int i = 0; i < nlogs; i++) sb_printf(&o, "%ld,%s,%s,%s,%s,%d,%s\n", LOGS[i].t, LOGS[i].prefix, LOGS[i].src, LOGS[i].dst, LOGS[i].proto, LOGS[i].dport, LOGS[i].iface);
	char p[400]; snprintf(p, sizeof p, "%s/pomelo-firewall-log-%ld.csv", getenv("HOME") ? getenv("HOME") : ".", (long)time(NULL));
	if (fw_atomic_write(p, o.p, o.n, 0600) == 0) toast("%s %s", _("已匯出到"), p); else toast("%s", _("無法寫入"));
	sb_free(&o);
}
static double page_log(cairo_t *cr, double cx, double cw)
{
	page_title(cr, cx, cw, _("紀錄"), _("被擋下（也可選擇被允許）的連線；只有在這一頁開著時才會每 5 秒讀一次核心日誌，離開就不再讀"));
	double lx = cx + 28, lw = cw - 56, y = 80;
	double x = lx;
	input(cr, x, y + 1, 300, 32, log_filter, sizeof log_filter, 90, _("篩選：IP、埠、動作、前綴…"), 0); x += 312;
	toolbar_btn(cr, &x, y, _("匯出 CSV"), B_NORMAL, act_export_log, nlogs > 0);
	toolbar_btn(cr, &x, y, _("重新讀取"), B_NORMAL, (void (*)(const Arg *))reload_start, 1);
	y += 48;
	double top = y, bottom = H_ - 20;
	card(cr, lx, top, lw, bottom - top);
	txt(cr, lx + 18, top + 20, 11.5, 1, P.dim, _("時間")); txt(cr, lx + 150, top + 20, 11.5, 1, P.dim, _("動作／前綴")); txt(cr, lx + 330, top + 20, 11.5, 1, P.dim, _("來源")); txt(cr, lx + 520, top + 20, 11.5, 1, P.dim, _("目的埠")); txt(cr, lx + 650, top + 20, 11.5, 1, P.dim, _("協定")); txt(cr, lx + 730, top + 20, 11.5, 1, P.dim, _("介面"));
	fillc(cr, P.line, 1); cairo_rectangle(cr, lx, top + 32, lw, 1); cairo_fill(cr);
	clip_top_ = top + 34; clip_bot_ = bottom;
	cairo_save(cr); cairo_rectangle(cr, lx, top + 34, lw, bottom - top - 34); cairo_clip(cr);
	double yy = top + 36 - scroll_[T_LOG];
	if (inside(lx, top, lw, bottom - top)) scroll_[T_LOG] -= wheel_ * 56;
	if (scroll_[T_LOG] < 0) scroll_[T_LOG] = 0;
	int shown = 0;
	for (int i = 0; i < nlogs; i++) {
		char line[400]; snprintf(line, sizeof line, "%s %s %s %d %s", LOGS[i].prefix, LOGS[i].src, LOGS[i].dst, LOGS[i].dport, LOGS[i].proto);
		if (log_filter[0] && !ci_contains(line, log_filter)) continue;
		shown++;
		if (yy + 32 < top || yy > bottom) { yy += 32; continue; }
		if (shown & 1) box(cr, lx + 6, yy, lw - 12, 30, 6, P.hover, 0.5);
		struct tm tm; time_t t = LOGS[i].t; localtime_r(&t, &tm);
		char tb[32]; strftime(tb, sizeof tb, "%m-%d %H:%M:%S", &tm);
		txt(cr, lx + 18, yy + 15, 12.5, 0, P.dim, tb);
		int drop = strstr(LOGS[i].prefix, "DROP") || strstr(LOGS[i].prefix, "REJECT") || strstr(LOGS[i].prefix, "BLOCK");
		double pw; pill(cr, lx + 150, yy + 15, LOGS[i].prefix[0] ? LOGS[i].prefix : "LOG", drop ? P.bad : P.good, &pw);
		txt(cr, lx + 330, yy + 15, 13, 1, P.text, LOGS[i].src);
		char dp[40]; snprintf(dp, sizeof dp, "%d", LOGS[i].dport); const char *sn = fw_service_name(LOGS[i].dport, NULL);
		if (sn) snprintf(dp, sizeof dp, "%d  %s", LOGS[i].dport, sn);
		txt(cr, lx + 520, yy + 15, 12.5, 0, P.text, LOGS[i].dport ? dp : "—"); txt(cr, lx + 650, yy + 15, 12.5, 0, P.dim, LOGS[i].proto); txt(cr, lx + 730, yy + 15, 12.5, 0, P.dim, LOGS[i].iface);
		yy += 32;
	}
	if (!shown) {
		txt(cr, lx + 24, top + 70, 14, 0, P.dim, nlogs ? _("沒有符合篩選的紀錄") : _("還沒有紀錄"));
		para(cr, lx + 24, top + 88, lw - 48, 12.5, P.dim, 18, _("要看到連線，請在規則上勾選「記錄命中」（新增規則表單），或在「防護」頁開啟記錄。記錄用 iptables 的 LOG 目標，加了速率限制（每分鐘 6 筆）與前綴，不會把磁碟寫爆；容器內的網路命名空間預設不會輸出核心日誌，要在實機上看。"), 1);
	}
	cairo_restore(cr); clip_top_ = 0; clip_bot_ = 1e9;
	return 0;
}

/* ---------------------------------------------------------------- 備份與歷史 */
static void act_backup_now(const Arg *a) { (void)a; const char *x[1] = { "手動備份" }; helper_call("backup", x, 1, NULL, 1); }
static double page_backup(cairo_t *cr, double cx, double cw)
{
	page_title(cr, cx, cw, _("備份與歷史"), _("每次寫回前都自動備份（iptables-save 的完整輸出，保留最近 30 份）；可以回復到任何一個舊版本"));
	double lx = cx + 28, lw = cw - 56, y = 80, x = lx;
	toolbar_btn(cr, &x, y, _("立即備份"), B_PRIMARY, act_backup_now, have_snap);
	y += 52;
	double half = (lw - 16) / 2;
	txt(cr, lx, y + 8, 14, 1, P.text, _("備份")); txt(cr, lx + half + 16, y + 8, 14, 1, P.text, _("變更紀錄（誰、何時、改了什麼）")); y += 26;
	card(cr, lx, y, half, H_ - y - 20); card(cr, lx + half + 16, y, half, H_ - y - 20);
	double yy = y + 6;
	clip_top_ = y; clip_bot_ = H_ - 20;
	cairo_save(cr); cairo_rectangle(cr, lx, y, lw, H_ - y - 20); cairo_clip(cr);
	if (!nbk) txt(cr, lx + 20, y + 36, 13, 0, P.dim, _("還沒有備份"));
	for (int i = 0; i < nbk && yy < H_; i++) {
		struct tm tm; time_t t = BK[i].when; localtime_r(&t, &tm); char tb[40]; strftime(tb, sizeof tb, "%Y-%m-%d %H:%M:%S", &tm);
		txt(cr, lx + 18, yy + 18, 13, 1, P.text, tb); txte(cr, lx + 18, yy + 38, half - 130, 12, 0, P.dim, BK[i].why[0] ? BK[i].why : BK[i].name);
		if (button(cr, lx + half - 92, yy + 8, 76, 30, _("回復"), B_NORMAL)) { fw_cpy(restore_name, sizeof restore_name, BK[i].name); modal = M_RESTORE; }
		yy += 56;
	}
	double hy = y + 6 - 0;
	if (!nhist) txt(cr, lx + half + 36, y + 36, 13, 0, P.dim, _("還沒有紀錄"));
	for (int i = 0; i < nhist && hy < H_; i++) {
		struct tm tm; time_t t = HIST[i].t; localtime_r(&t, &tm); char tb[40]; strftime(tb, sizeof tb, "%m-%d %H:%M", &tm);
		const char *an = !strcmp(HIST[i].act, "apply") ? _("寫回規則") : !strcmp(HIST[i].act, "confirm") ? _("按了保留") : !strcmp(HIST[i].act, "auto-revert") ? _("時間到，自動還原") : !strcmp(HIST[i].act, "restore") ? _("回復備份") : !strcmp(HIST[i].act, "ban") ? _("封鎖 IP") : !strcmp(HIST[i].act, "unban") ? _("解除封鎖") : !strcmp(HIST[i].act, "protect-apply") ? _("套用防護") : !strcmp(HIST[i].act, "protect-remove") ? _("移除防護") : !strcmp(HIST[i].act, "persist") ? _("同步存到系統規則檔") : HIST[i].act;
		unsigned c = !strcmp(HIST[i].act, "auto-revert") ? P.warn : P.text;
		txt(cr, lx + half + 34, hy + 18, 12, 0, P.dim, tb); txt(cr, lx + half + 120, hy + 18, 13, 1, c, an);
		char who[60]; snprintf(who, sizeof who, "uid %s", HIST[i].uid); txtr(cr, lx + lw - 18, hy + 18, 11.5, 0, P.dim, who);
		char first[160]; fw_cpy(first, sizeof first, HIST[i].detail); char *nl = strchr(first, '\n'); if (nl) *nl = 0;
		txte(cr, lx + half + 120, hy + 38, half - 140, 11.5, 0, P.dim, first);
		hy += 54;
	}
	cairo_restore(cr); clip_top_ = 0; clip_bot_ = 1e9;
	return 0;
}

/* ---------------------------------------------------------------- 設定與說明 */
static void act_persist(const Arg *a) { (void)a; char *o = NULL; pthread_mutex_lock(&client_mu); fw_client_call(CL, "persist", NULL, 0, NULL, &o); pthread_mutex_unlock(&client_mu); Jv *j = o ? jv_parse(o, strlen(o), NULL, 0) : NULL; open_msg(jv_num(j, "ok", 0) ? _("已同步存檔") : _("沒有同步存檔"), jv_str(j, "msg", "")); jv_free(j); free(o); reload_start(); }
static void act_boot(const Arg *a) { (void)a; const char *v = "boot-enable"; char *o = NULL; pthread_mutex_lock(&client_mu); fw_client_call(CL, v, NULL, 0, NULL, &o); pthread_mutex_unlock(&client_mu); Jv *j = o ? jv_parse(o, strlen(o), NULL, 0) : NULL; open_msg(jv_num(j, "ok", 0) ? _("已啟用開機還原") : _("沒有啟用"), jv_num(j, "ok", 0) ? _("開機時 pomelo-firewall.service 會把現在的規則還原（載入失敗時維持現狀並記錄）。") : jv_str(j, "msg", "")); jv_free(j); free(o); }
static void act_reset_ignore(const Arg *a) { (void)a; ignore_list[0] = 0; char p[400]; snprintf(p, sizeof p, "%s/ignore.txt", data_dir()); unlink(p); recompute_status(); toast("%s", _("已清除「不再提示」的記憶")); }
static double page_set(cairo_t *cr, double cx, double cw)
{
	page_title(cr, cx, cw, _("設定與說明"), NULL);
	double lx = cx + 28, lw = cw - 56, y = 80;
	/* 環境 */
	card(cr, lx, y, lw, 150);
	txt(cr, lx + 18, y + 24, 14, 1, P.text, _("目前的系統"));
	char b[300];
	snprintf(b, sizeof b, "%s：%s", _("後端"), env_version[0] ? env_version : "—");
	txt(cr, lx + 18, y + 52, 13, 0, P.text, b);
	txt(cr, lx + 18, y + 74, 12.5, 0, P.dim, env_nft ? _("iptables-nft：iptables 指令寫進 nftables 核心，和 nft、firewalld、ufw 看到同一份規則") : env_legacy ? _("iptables-legacy：舊式 xtables 規則集，和 nftables 是各自獨立的兩套") : "");
	snprintf(b, sizeof b, "ipset：%s    %s：%s", env_ipset ? _("已安裝") : _("沒有（自動封鎖需要）"), _("持久化"), env_persist[0] ? env_persist : _("沒有偵測到（iptables-persistent／iptables-services）"));
	txt(cr, lx + 18, y + 96, 12.5, 0, env_ipset ? P.dim : P.warn, b);
	snprintf(b, sizeof b, "%s：%s", _("並存的防火牆"), env_others[0] ? env_others : _("沒有偵測到 ufw 或 firewalld"));
	txt(cr, lx + 18, y + 118, 12.5, 0, P.dim, b);
	if (env_mixed) txt(cr, lx + 18, y + 138, 12.5, 1, P.warn, _("！iptables-nft 與 iptables-legacy 兩邊都有規則：兩套規則集同時生效，容易互相矛盾"));
	y += 166;
	/* 持久化 */
	card(cr, lx, y, lw, 150);
	txt(cr, lx + 18, y + 24, 14, 1, P.text, _("讓規則在重新開機後還在"));
	para(cr, lx + 18, y + 36, lw - 36, 12.5, P.dim, 18, env_persist_kind ? _("系統已經有持久化機制：寫回後可以「同步存到系統的規則檔」。存檔前會先備份舊檔，不會靜默覆蓋；如果有 Docker、k3s、ufw 等管理的鏈就不會存（避免重開機後衝突）。") : _("系統沒有偵測到持久化機制。可以讓 Pomelo 在開機時還原（會新增並啟用 pomelo-firewall.service；預設不啟用，同意才建立）。"), 1);
	double bx = lx + 18;
	if (env_persist_kind) { double w = btn_w(cr, _("同步存到系統規則檔")); if (button(cr, bx, y + 100, w, 34, _("同步存到系統規則檔"), B_PRIMARY)) act_persist(NULL); bx += w + 10; }
	else { double w = btn_w(cr, _("啟用開機還原")); if (button(cr, bx, y + 100, w, 34, _("啟用開機還原"), B_NORMAL)) act_boot(NULL); bx += w + 10; }
	y += 166;
	/* 並存 */
	const char *co = _("與 ufw、firewalld、Docker 並存：\n• 它們在 nftables 之上運作，iptables-nft 的規則和它們一起評估——任何一邊丟棄，封包就被丟棄。\n• 它們管理的鏈（ufw-*、DOCKER*、KUBE-*、f2b-* 等）在這裡標示「由某某管理」，預設唯讀；直接改，下次它們重新載入就會被覆蓋。ufw 請用 ufw allow，firewalld 請用 firewall-cmd --permanent --add-port=…。\n• DOCKER-USER 是 Docker 官方建議放使用者規則的地方，可以編輯。\n• Pomelo 不會停用任何一個。");
	double ch = para(cr, 0, 0, lw - 36, 12.5, P.text, 18, co, 0) + 40;
	card(cr, lx, y, lw, ch); para(cr, lx + 18, y + 16, lw - 36, 12.5, P.text, 18, co, 1);
	y += ch + 16;
	/* 緊急還原 */
	const char *em = _("鎖住自己時（在本機終端機或救援模式）：\n  pomelo-firewall --reset        只移除 Pomelo 的防護鏈與 ipset\n  pomelo-firewall --revert       立刻還原到寫回前的備份\n  pomelo-firewall --restore 名稱  回復到某份備份（備份在 /var/lib/pomelo-firewall/backups/）\n  iptables -P INPUT ACCEPT; iptables -F INPUT   最後手段");
	ch = para(cr, 0, 0, lw - 36, 12.5, P.text, 18, em, 0) + 40;
	card(cr, lx, y, lw, ch); para(cr, lx + 18, y + 16, lw - 36, 12.5, P.text, 18, em, 1);
	y += ch + 16;
	if (button(cr, lx, y, btn_w(cr, _("清除「不再提示」的記憶")), 34, _("清除「不再提示」的記憶"), B_NORMAL)) act_reset_ignore(NULL);
	y += 54;
	return y;
}

/* ---------------------------------------------------------------- 主畫面 */
static void build(PmUI *u)
{
	U = u;
	pal_set(pm_dark);
	cairo_t *cr = u->cr;
	W_ = u->w; H_ = u->h; mx_ = u->mx; my_ = u->my;
	now_ = time(NULL);
	wheel_ = pm_ui_wheel_steps; pm_ui_wheel_steps = 0;
	if (u->clicked || u->keylen || wheel_) last_input_t = (long)now_;
	pm_font(cr, 13, 0);
	fillc(cr, P.bg, 1); cairo_paint(cr);
	if (frames == 0 && getenv("POMELO_FW_DEBUG")) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); fprintf(stderr, "first-frame %ld ms\n", (t.tv_sec - t_start.tv_sec) * 1000 + (t.tv_nsec - t_start.tv_nsec) / 1000000); }
	if (frames == 1) { reload_start(); load_ignore(); }
	frames++;
	rc_flag = pm_ui_rclick_at(u, &rc_x, &rc_y);
	if (rc_flag) last_input_t = (long)now_;
	modal_open = modal != M_NONE;
	draw_side(cr);
	double cx = SIDE_W, cw = W_ - SIDE_W;
	cairo_save(cr); cairo_rectangle(cr, cx, 0, cw, H_); cairo_clip(cr);
	if (frames <= 1) txt(cr, cx + 32, 48, 14, 0, P.dim, _("載入中…"));
	else {
		int scrollable = tab == T_OVER || tab == T_PROT || tab == T_SET;
		double off = 0;
		if (scrollable) {
			off = scroll_[tab];
			if (inside(cx, 0, cw, H_) && !modal_open) { scroll_[tab] -= wheel_ * 56; if (scroll_[tab] < 0) scroll_[tab] = 0; }
			off = scroll_[tab];
			cairo_save(cr); cairo_translate(cr, 0, -off); my_ += (int)off;
		}
		double ph = 0;
		switch (tab) {
		case T_OVER: ph = page_overview(cr, cx, cw); break;
		case T_RULES: page_rules(cr, cx, cw); break;
		case T_PROT: ph = page_prot(cr, cx, cw); break;
		case T_LISTS: page_lists(cr, cx, cw); break;
		case T_LOG: page_log(cr, cx, cw); break;
		case T_BACKUP: page_backup(cr, cx, cw); break;
		case T_SET: ph = page_set(cr, cx, cw); break;
		}
		if (scrollable) {
			cairo_restore(cr); my_ -= (int)off;
			double maxs = ph - H_ + (ES.n ? 80 : 10);
			if (maxs < 0) maxs = 0;
			if (scroll_[tab] > maxs) scroll_[tab] = maxs;
		}
		if (tab == T_OVER || tab == T_PROT || tab == T_SET || tab == T_LISTS) pending_bar(cr, cx, cw);
		else if (tab == T_RULES) pending_bar(cr, cx, cw);
	}
	cairo_restore(cr);
	if (status[0] && now_ < status_until) {
		pm_font(cr, 13, 0);
		double tw = pm_textw(cr, status) + 32, tx = cx + (cw - tw) / 2, ty = H_ - (ES.n ? 120 : 54);
		box(cr, tx, ty, tw, 36, 18, P.dark ? 0x4a4e57 : 0x2b2f38, 0.96);
		txt(cr, tx + 16, ty + 18, 13, 0, 0xffffff, status);
	}
	switch (modal) {
	case M_EDIT: modal_edit(cr); break;
	case M_DIFF: modal_diff(cr); break;
	case M_COUNT: modal_count(cr); break;
	case M_BASIC: modal_basic(cr); break;
	case M_WIZ: modal_wiz(cr); break;
	case M_IMPORT: case M_EXPORT: modal_io(cr); break;
	case M_BAN: modal_ban(cr); break;
	case M_MSG: modal_msg(cr); break;
	case M_RESTORE: modal_restore(cr); break;
	}
	modal_open = modal != M_NONE;
	if (!loaded_once && have_snap) { loaded_once = 1; view_rebuild(); recompute_status(); }
}
static long last_refresh_t;
static void tick(PmUI *u)
{
	now_ = time(NULL);
	if (status[0] && now_ >= status_until) { status[0] = 0; pm_ui_redraw(u); }
	if (applying && __atomic_load_n(&apply_done, __ATOMIC_ACQUIRE)) { apply_finish(); pm_ui_redraw(u); }
	if (loading && __atomic_load_n(&load_done, __ATOMIC_ACQUIRE)) {
		pthread_join(load_th, NULL);
		Bundle *b = NEWB; NEWB = NULL; loading = 0;
		apply_loaded(b);
		view_rebuild(); recompute_status();
		numinit[0] = 0; memset(numinit, 0, sizeof numinit);
		pm_ui_redraw(u);
	}
	if (loading || applying) { pm_ui_tick_ms(150); pm_ui_redraw(u); return; }
	if (modal == M_COUNT && count_phase == 0) { pm_ui_redraw(u); pm_ui_tick_ms(250); return; }
	focus_id ? (void)(pulse_phase++, pm_ui_redraw(u)) : (void)0;
	/* 低頻重讀命中計數：只在總覽或規則頁、最近 60 秒內有操作、沒有暫存修改時 */
	int live = (tab == T_OVER || tab == T_RULES || (tab == T_LOG)) && !ES.n && modal == M_NONE && have_snap && (long)now_ - last_input_t < 60;
	if (live && (long)now_ - last_refresh_t >= (tab == T_LOG ? 5 : 5)) { last_refresh_t = (long)now_; if (!getenv("POMELO_FW_NO_LIVE")) { want_logs_flag = tab == T_LOG; reload_start(); } }
	pm_ui_tick_ms(focus_id ? 500 : 1000);
}
int fw_gui_icon(const char *path) { return pm_ui_write_icon(fw_app_icon, path); }
int fw_gui_main(int argc, char **argv)
{
	clock_gettime(CLOCK_MONOTONIC, &t_start);
	setlocale(LC_ALL, "");
	form_reset();
	CL = fw_client_open();
	for (int i = 1; i + 1 < argc; i++) {
		if (!strcmp(argv[i], "--page")) { const char *p = argv[i + 1]; tab = !strcmp(p, "rules") ? T_RULES : !strcmp(p, "protect") ? T_PROT : !strcmp(p, "lists") ? T_LISTS : !strcmp(p, "log") ? T_LOG : !strcmp(p, "backup") ? T_BACKUP : !strcmp(p, "settings") ? T_SET : T_OVER; }
	}
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--new-rule")) { modal = M_EDIT; }
	}
	if (tab == T_LOG) want_logs_flag = 1;
	pm_ui_native = 1;
	return pm_ui_run(_("防火牆管理員"), "pomelo-firewall", 1240, 840, build, tick, 1000, fw_app_icon);
}
