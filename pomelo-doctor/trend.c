/* SPDX-License-Identifier: GPL-3.0-or-later */
/* trend.c — 時間序列、線性迴歸預測（含 95% 信賴範圍）、異常點偵測
 *
 * 預測方法（畫面上也會說明）：對最近 N 天的資料做最小平方法直線迴歸（x＝天、y＝已用空間），
 * 斜率就是「每天增加多少」，標準誤差算出斜率的 95% 信賴範圍；「幾天後滿」＝剩餘空間 ÷ 斜率，
 * 範圍用斜率的上下界換算。誠實原則：資料少於 7 天或少於 5 筆不預測；直線解釋力（R²）太低、殘差又大時說「波動太大」，
 * 不給一個看起來很準的數字。 */
#include "doctor.h"

const char *dr_metric_name(int m)
{
	switch (m) {
	case DR_M_DISK: return _("磁碟使用率");
	case DR_M_MEM: return _("可用記憶體");
	case DR_M_SWAP: return _("交換空間使用率");
	case DR_M_BOOT: return _("開機耗時");
	case DR_M_LOAD: return _("系統負載");
	case DR_M_TEMP: return _("最高溫度");
	case DR_M_BAT: return _("電池健康度");
	case DR_M_UPD: return _("待安裝更新");
	case DR_M_FAILED: return _("失敗的服務");
	}
	return "";
}

const char *dr_metric_unit(int m)
{
	switch (m) {
	case DR_M_DISK: case DR_M_MEM: case DR_M_SWAP: case DR_M_BAT: return "%";
	case DR_M_BOOT: return _("秒");
	case DR_M_TEMP: return "°C";
	default: return "";
	}
}

static const char *pick_mount(const DrSample *s, const char *mnt)
{
	if (mnt && *mnt) return mnt;
	/* 預設：最新一筆裡使用率最高的掛載點 */
	const char *best = NULL;
	double bu = -1;
	for (int i = 0; i < s->nmnt; i++) {
		if (s->mnt[i].total <= 0) continue;
		double u = 1 - s->mnt[i].avail / s->mnt[i].total;
		if (u > bu) { bu = u; best = s->mnt[i].path; }
	}
	return best;
}

int dr_series(const DrHist *h, int metric, const char *mnt, time_t from, time_t to, time_t *t, double *y, int max)
{
	int n = 0;
	const char *m = NULL;
	if (metric == DR_M_DISK && h->ns) m = pick_mount(&h->s[h->ns - 1], mnt);
	for (int i = 0; i < h->ns && n < max; i++) {
		const DrSample *s = &h->s[i];
		if (s->ts < from || s->ts > to) continue;
		double v = -1;
		switch (metric) {
		case DR_M_DISK:
			if (!m) break;
			for (int k = 0; k < s->nmnt; k++) if (!strcmp(s->mnt[k].path, m) && s->mnt[k].total > 0) v = 100.0 * (1 - s->mnt[k].avail / s->mnt[k].total);
			break;
		case DR_M_MEM: if (s->mem_total > 0) v = 100.0 * s->mem_avail / s->mem_total; break;
		case DR_M_SWAP: if (s->swap_total > 0) v = 100.0 * s->swap_used / s->swap_total; else if (s->mem_total > 0) v = 0; break;
		case DR_M_BOOT: v = s->boot_s; break;
		case DR_M_LOAD: if (s->ncpu > 0) v = s->load1 / s->ncpu; break;
		case DR_M_TEMP: v = s->temp; break;
		case DR_M_BAT: v = s->bat_health; break;
		case DR_M_UPD: v = s->upd; break;
		case DR_M_FAILED: v = s->failed; break;
		}
		if (v < 0) continue;
		t[n] = s->ts;
		y[n] = v;
		n++;
	}
	return n;
}

int dr_fit(const time_t *t, const double *y, int n, DrFit *f)
{
	memset(f, 0, sizeof *f);
	f->n = n;
	if (n < 3) return -1;
	double x0 = (double)t[0], sx = 0, sy = 0;
	for (int i = 0; i < n; i++) { sx += (t[i] - x0) / 86400.0; sy += y[i]; }
	double mx = sx / n, my = sy / n, sxx = 0, sxy = 0, syy = 0;
	for (int i = 0; i < n; i++) {
		double dx = (t[i] - x0) / 86400.0 - mx, dy = y[i] - my;
		sxx += dx * dx; sxy += dx * dy; syy += dy * dy;
	}
	f->span_days = (t[n - 1] - t[0]) / 86400.0;
	if (sxx < 1e-9) return -1;
	f->slope = sxy / sxx;
	f->intercept = my - f->slope * mx;
	double sse = 0;
	for (int i = 0; i < n; i++) { double r = y[i] - (f->intercept + f->slope * ((t[i] - x0) / 86400.0)); sse += r * r; }
	f->resid_sd = sqrt(sse / (n - 2));
	f->se = f->resid_sd / sqrt(sxx);
	f->r2 = syy > 1e-12 ? 1 - sse / syy : 0;
	if (f->r2 < 0) f->r2 = 0;
	f->ok = 1;
	return 0;
}

/* 95% 雙尾 t 值（自由度 n-2；大於 30 用 1.96） */
static double tval(int df)
{
	static const double t[] = { 0, 12.71, 4.30, 3.18, 2.78, 2.57, 2.45, 2.36, 2.31, 2.26, 2.23, 2.20, 2.18, 2.16, 2.14, 2.13, 2.12, 2.11, 2.10, 2.09, 2.09,
	                            2.08, 2.07, 2.07, 2.06, 2.06, 2.06, 2.05, 2.05, 2.05, 2.04 };
	if (df < 1) return 12.71;
	if (df <= 30) return t[df];
	return 1.96;
}

void dr_forecast_series(const time_t *t, const double *y, int n, double limit, DrForecast *fc)
{
	memset(fc, 0, sizeof *fc);
	fc->n = n;
	fc->days = fc->days_lo = fc->days_hi = -1;
	DrFit f;
	if (n < 5 || dr_fit(t, y, n, &f) < 0 || f.span_days < 7.0) { fc->status = DR_FC_NODATA; fc->span_days = n >= 2 ? (t[n - 1] - t[0]) / 86400.0 : 0; return; }
	fc->r2 = f.r2;
	fc->span_days = f.span_days;
	double cur = f.intercept + f.slope * f.span_days;   /* 迴歸線在最後一天的值（比單一筆原始資料穩） */
	double last = y[n - 1];
	if (last >= limit) { fc->status = DR_FC_FULL; fc->days = 0; fc->days_lo = fc->days_hi = 0; return; }
	/* 波動太大：直線只解釋不到 25%，而且殘差比斜率在整段時間造成的變化還大 */
	double tv = tval(n - 2), half = tv * f.se;
	if (f.r2 < 0.25 && f.resid_sd > fabs(f.slope) * f.span_days * 0.8 && f.resid_sd > 0.03 * limit) { fc->status = DR_FC_NOISY; return; }   /* 殘差超過容量的 3% 而且斜率被淹沒 */
	fc->rate = f.slope;
	(void)cur;
	if (f.slope - half <= 0) { fc->status = f.slope + half < 0 ? DR_FC_FALLING : DR_FC_FLAT; return; }   /* 信賴範圍包含 0：看不出有在成長 */
	double room = limit - last;
	fc->days = room / f.slope;
	fc->days_lo = room / (f.slope + half);   /* 最悲觀：增加得比較快、比較早滿 */
	fc->days_hi = room / (f.slope - half);   /* 最樂觀 */
	fc->status = DR_FC_OK;
}

void dr_forecast_disk(const DrHist *h, const char *mnt, time_t now, int window, DrForecast *fc)
{
	memset(fc, 0, sizeof *fc);
	fc->days = fc->days_lo = fc->days_hi = -1;
	if (!h->ns) { fc->status = DR_FC_NODATA; return; }
	const char *m = pick_mount(&h->s[h->ns - 1], mnt);
	if (!m) { fc->status = DR_FC_NODATA; return; }
	snprintf(fc->mnt, sizeof fc->mnt, "%s", m);
	/* 用「已用位元組」做迴歸，剩餘位元組是 limit（total）與目前用量的差 */
	int cap = h->ns;
	time_t *t = malloc(cap * sizeof *t);
	double *y = malloc(cap * sizeof *y);
	double total = 0;
	int n = 0;
	for (int i = 0; i < h->ns; i++) {
		const DrSample *s = &h->s[i];
		if (s->ts < now - (time_t)window * DR_DAY || s->ts > now) continue;
		for (int k = 0; k < s->nmnt; k++) if (!strcmp(s->mnt[k].path, m) && s->mnt[k].total > 0) {
			t[n] = s->ts; y[n] = s->mnt[k].total - s->mnt[k].avail; total = s->mnt[k].total; n++;
		}
	}
	if (n) { fc->used_pct = 100.0 * y[n - 1] / total; fc->avail = total - y[n - 1]; }
	if (n) dr_forecast_series(t, y, n, total * 0.995, fc);   /* 用到 99.5% 算「滿」 */
	else fc->status = DR_FC_NODATA;
	snprintf(fc->mnt, sizeof fc->mnt, "%s", m);
	if (n) { fc->used_pct = 100.0 * y[n - 1] / total; fc->avail = total - y[n - 1]; fc->total = total; fc->room = total * 0.995 - y[n - 1]; }
	free(t); free(y);
}

double dr_forecast_text(const DrForecast *fc, char *out, size_t n)
{
	switch (fc->status) {
	case DR_FC_NODATA: snprintf(out, n, _("資料還不夠（至少要 7 天、5 筆紀錄），先不預測。目前有 %d 筆、跨 %.0f 天。"), fc->n, fc->span_days); return -1;
	case DR_FC_NOISY: snprintf(out, n, _("這段時間的用量忽高忽低（直線的解釋力只有 %.0f%%），預測不可靠，先不預測。"), fc->r2 * 100); return -1;
	case DR_FC_FLAT: snprintf(out, n, "%s", _("這段時間沒有明顯成長，預計不會寫滿。")); return -1;
	case DR_FC_FALLING: snprintf(out, n, _("用量正在下降（每天約減少 %.0f MB）。"), -fc->rate / 1048576.0); return -1;
	case DR_FC_FULL: snprintf(out, n, "%s", _("已經幾乎滿了。")); return 0;
	default: break;
	}
	char r[96];
	if (fc->days_hi > 3650) snprintf(r, sizeof r, "%s", _("最樂觀要很久以後"));
	else snprintf(r, sizeof r, _("最樂觀約 %.0f 天"), fc->days_hi);
	if (fc->days < 365) snprintf(out, n, _("依近 %.0f 天每天增加約 %.1f GB，預計約 %.0f 天後寫滿（95%% 信賴範圍：最悲觀約 %.0f 天，%s）。"),
	                              fc->span_days, fc->rate / 1073741824.0, fc->days, fc->days_lo, r);
	else snprintf(out, n, _("依近 %.0f 天的成長速度，預計一年以上才會寫滿。"), fc->span_days);
	return fc->days;
}

double dr_median(const double *y, int n)
{
	if (n <= 0) return 0;
	double *c = malloc(n * sizeof *c);
	memcpy(c, y, n * sizeof *c);
	for (int i = 1; i < n; i++) { double v = c[i]; int j = i - 1; while (j >= 0 && c[j] > v) { c[j + 1] = c[j]; j--; } c[j + 1] = v; }
	double m = n % 2 ? c[n / 2] : (c[n / 2 - 1] + c[n / 2]) / 2;
	free(c);
	return m;
}

int dr_anomalies(const double *y, int n, int dir, double min_ratio, int *idx, int max)
{
	if (n < 10) return 0;
	double med = dr_median(y, n);
	double *dev = malloc(n * sizeof *dev);
	for (int i = 0; i < n; i++) dev[i] = fabs(y[i] - med);
	double mad = dr_median(dev, n);
	free(dev);
	double sd = 1.4826 * mad;
	if (sd < 1e-9) sd = fabs(med) * 0.02 + 1e-6;
	/* 連續幾天都偏高的算同一群，只標最嚴重的那一天（「從哪一天開始變慢」） */
	int k = 0, last = -100, best = -1;
	double bz = 0;
	for (int i = 0; i < n; i++) {
		double z = (y[i] - med) / sd;
		int hit = dir > 0 ? (z > 3.5 && y[i] > med * min_ratio) : (z < -3.5 && y[i] < med / min_ratio);
		if (!hit) continue;
		double az = fabs(z);
		if (i - last > 3) {
			if (best >= 0 && k < max) idx[k++] = best;
			best = i; bz = az;
		} else if (az > bz) { best = i; bz = az; }
		last = i;
	}
	if (best >= 0 && k < max) idx[k++] = best;
	return k;
}
