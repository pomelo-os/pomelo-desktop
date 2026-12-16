/* SPDX-License-Identifier: GPL-3.0-or-later */
/* backup-card.h — 主機醫生總覽頁的「備份」卡片（結論一句話；建議在下方；按鈕：設定備份／開啟備份／標為正常）
 * 在 gui-pages.h 的 ix_overview_card 之後呼叫；資料在背景載入一次（之後 60 秒內用快取），不阻塞畫面。 */
#include "backup.h"
static DrBackup bkc;
static int bkc_state;                         /* 0 還沒載入、1 載入中、2 好了 */
static pthread_t bkc_th;
static void *bkc_main(void *a) { (void)a; dr_backup_get(&bkc, 1); __atomic_store_n(&bkc_state, 3, __ATOMIC_RELEASE); return NULL; }
static void bk_overview_card(cairo_t *cr, double x, double *yp, double w)
{
	if (bkc_state == 0) { bkc_state = 1; if (pthread_create(&bkc_th, NULL, bkc_main, NULL)) bkc_state = 2; }
	if (__atomic_load_n(&bkc_state, __ATOMIC_ACQUIRE) == 3) { pthread_join(bkc_th, NULL); bkc_state = 2; }
	double y = *yp;
	int have = bkc_state == 2 && bkc.have;
	int lvl = have ? bkc.level : 3;
	unsigned col = !have ? P.dim : lvl == 0 ? P.good : lvl == 1 ? P.warn : lvl == 2 ? P.bad : P.dim;
	const char *advice = have && lvl != 0 ? bkc.advice : "";
	char why[400] = "", how[400] = "";
	if (advice[0]) { const char *nl = strchr(advice, '\n'); snprintf(why, sizeof why, "%.*s", (int)(nl ? nl - advice : (int)strlen(advice)), advice); if (nl) snprintf(how, sizeof how, "%s", nl + 1); }
	double h = 96;
	card(cr, x, y, w, h);
	dr_fillc(cr, col, 1);
	cairo_new_path(cr); cairo_arc(cr, x + 46, y + 48, 14, 0, 7); cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1); cairo_set_line_width(cr, 3);
	if (lvl == 0 && have) { cairo_move_to(cr, x + 39, y + 48); cairo_line_to(cr, x + 44, y + 54); cairo_line_to(cr, x + 54, y + 42); cairo_stroke(cr); }
	else if (lvl == 2 && have) { cairo_move_to(cr, x + 40, y + 42); cairo_line_to(cr, x + 52, y + 54); cairo_move_to(cr, x + 52, y + 42); cairo_line_to(cr, x + 40, y + 54); cairo_stroke(cr); }
	else { cairo_move_to(cr, x + 46, y + 40); cairo_line_to(cr, x + 46, y + 49); cairo_stroke(cr); cairo_new_path(cr); cairo_arc(cr, x + 46, y + 55, 1.8, 0, 7); cairo_fill(cr); }
	txt(cr, x + 88, y + 28, 15, 1, P.text, _("備份"));
	char t[300];
	if (bkc_state != 2) snprintf(t, sizeof t, "%s", _("正在檢查有沒有備份…"));
	else if (!have) snprintf(t, sizeof t, "%s", _("無法判斷有沒有備份（沒有安裝備份程式）"));
	else snprintf(t, sizeof t, "%s", bkc.title);
	const char *b1 = !have ? NULL : lvl == 0 ? _("開啟備份") : _("設定備份");
	double bw = b1 ? btn_w(cr, b1) + 8 : 0;
	const char *l2 = _("標為正常");
	double w2 = have && lvl != 0 ? btn_w(cr, l2) : 0;
	double rw = (bw > w2 ? bw : w2) + 24;
	txte(cr, x + 88, y + 52, w - 88 - 20 - rw, 14, 1, col, t);
	/* 建議在結論的下方：為什麼重要（完整的建議與 3-2-1 說明在體檢頁的「備份」項目與備份視窗） */
	const char *sub = have && lvl != 0 && why[0] ? why : have ? bkc.detail : "";
	if (sub[0]) txte(cr, x + 88, y + 74, w - 88 - 20 - rw, 12, 0, P.dim, sub);
	if (b1 && button(cr, x + w - 20 - bw, y + 14, bw, 34, b1, lvl == 0 ? B_NORMAL : B_PRIMARY)) pm_spawn(lvl == 0 ? "pomelo-backup" : "pomelo-backup --setup");
	if (have && lvl != 0 && button(cr, x + w - 20 - w2, y + 54, w2, 30, l2, B_GHOST)) { pm_spawn("pomelo-backup --ack 90"); bkc_state = 0; }
	*yp = y + h + 16;
}
