/* SPDX-License-Identifier: GPL-3.0-or-later */
/* saver-idle.h — 閒置時間表：螢幕保護程式 → 鎖定 → 關螢幕 → 睡眠
 *
 * 純計算（沒有任何相依），pomelo-power、pomelo-system 的電源頁、螢幕保護程式的設定頁與單元測試共用，
 * 所以大家對「會不會出現螢幕保護程式」「哪些設定互相矛盾」的看法一致。
 * 時間單位都是分鐘，0 = 從不。
 */
#ifndef SAVER_IDLE_H
#define SAVER_IDLE_H
#include <stdio.h>

typedef struct {
	int saver_on;     /* saver.enable */
	int saver_min;    /* saver.after */
	int lock_min;     /* power.lock_after */
	int off_min;      /* power.screen_off_after */
	int susp_min;     /* 目前電源狀態適用的睡眠時間 */
} SvIdle;

enum {
	SVW_OFF_FIRST  = 1,   /* 關螢幕早於（或同時）螢幕保護程式：保護程式不會出現 */
	SVW_LOCK_FIRST = 2,   /* 鎖定早於（或同時）螢幕保護程式：鎖定後就看不到保護程式 */
	SVW_SUSP_FIRST = 4,   /* 睡眠早於（或同時）螢幕保護程式 */
};

/* 螢幕保護程式在這組時間下真的會出現嗎？ */
static inline int sv_idle_saver_runs(const SvIdle *t)
{
	if (!t->saver_on || t->saver_min <= 0) return 0;
	if (t->lock_min > 0 && t->lock_min <= t->saver_min) return 0;
	if (t->off_min > 0 && t->off_min <= t->saver_min) return 0;
	if (t->susp_min > 0 && t->susp_min <= t->saver_min) return 0;
	return 1;
}

/* 互相矛盾的設定（位元旗標）；螢幕保護程式沒開或沒設時間就沒有矛盾 */
static inline int sv_idle_warn(const SvIdle *t)
{
	int w = 0;
	if (!t->saver_on || t->saver_min <= 0) return 0;
	if (t->off_min > 0 && t->off_min <= t->saver_min) w |= SVW_OFF_FIRST;
	if (t->lock_min > 0 && t->lock_min <= t->saver_min) w |= SVW_LOCK_FIRST;
	if (t->susp_min > 0 && t->susp_min <= t->saver_min) w |= SVW_SUSP_FIRST;
	return w;
}

/* 一句話說明整個流程。fmt 都用 _() 翻譯過（呼叫者傳進來，這個標頭才不必相依 libpomelo）：
 * 依序最多四段：保護程式（%d）、鎖定（%d）、關螢幕（%d）、睡眠（%d） */
static inline void sv_idle_sentence(const SvIdle *t, char *out, size_t n,
                                    const char *f_saver, const char *f_lock, const char *f_off, const char *f_susp,
                                    const char *f_none, const char *sep, const char *end)
{
	struct { int m; const char *f; } st[4] = {
		{ sv_idle_saver_runs(t) ? t->saver_min : 0, f_saver },
		{ t->lock_min, f_lock }, { t->off_min, f_off }, { t->susp_min, f_susp },
	};
	/* 依時間排序（插入排序，只有四項） */
	for (int i = 1; i < 4; i++)
		for (int j = i; j > 0 && ((st[j].m > 0) && (st[j - 1].m <= 0 || st[j].m < st[j - 1].m)); j--) {
			__typeof__(st[0]) x = st[j]; st[j] = st[j - 1]; st[j - 1] = x;
		}
	size_t len = 0;
	int cnt = 0;
	if (n) out[0] = 0;
	for (int i = 0; i < 4; i++) {
		if (st[i].m <= 0) continue;
		if (cnt++ && len < n) len += (size_t)snprintf(out + len, n - len, "%s", sep);
		if (len < n) len += (size_t)snprintf(out + len, n - len, st[i].f, st[i].m);
	}
	if (!cnt) { snprintf(out, n, "%s", f_none); return; }
	if (len < n) snprintf(out + len, n - len, "%s", end);
}

/* 合法的「閒置幾分鐘後啟動」 */
static inline int sv_after_valid(int m)
{
	static const int ok[] = { 0, 1, 2, 5, 10, 15, 30 };
	for (unsigned i = 0; i < sizeof ok / sizeof *ok; i++) if (ok[i] == m) return 1;
	return 0;
}
#endif
