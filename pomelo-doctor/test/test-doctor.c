/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test-doctor.c — 主機醫生核心的單元測試（不需要顯示器與 libpomelo）：make test
 * 歷史儲存（寫入、損壞重建、保留期限修剪、並行寫入）、趨勢與預測、診斷規則表、各發行版的日誌格式、安全解析與風險分數、採樣。 */
#ifndef DR_CORE_TEST
#define DR_CORE_TEST
#endif
#include <locale.h>
#include "../doctor.h"
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>

static int nfail, npass;
static const char *FIX;
#define CHECK(c) do { if (c) npass++; else { nfail++; printf("  失敗：%s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define SECTION(s) printf("== %s\n", s)

int dr_sec_cve_merge(DrFindings *f) { (void)f; return 0; }

static char *fixture(const char *name)
{
	char p[600];
	snprintf(p, sizeof p, "%s/%s", FIX, name);
	char *t = dr_slurp(p, NULL);
	if (!t) { printf("  找不到 fixture %s\n", p); nfail++; return strdup(""); }
	return t;
}

static char tmpdir[600];
static void fresh_dir(const char *name)
{
	snprintf(tmpdir, sizeof tmpdir, "%s/%s", getenv("TESTTMP") ? getenv("TESTTMP") : "/tmp", name);
	char cmd[700];
	snprintf(cmd, sizeof cmd, "rm -rf '%s' && mkdir -p '%s'", tmpdir, tmpdir);
	if (system(cmd)) {}
}

static DrSample mk_sample(time_t ts, double used_gb)
{
	DrSample s;
	memset(&s, 0, sizeof s);
	s.ts = ts; s.nmnt = 1;
	snprintf(s.mnt[0].path, sizeof s.mnt[0].path, "/");
	s.mnt[0].total = 100e9; s.mnt[0].avail = 100e9 - used_gb * 1e9;
	s.mem_total = 8000; s.mem_avail = 4000; s.swap_total = 2048; s.swap_used = 100; s.load1 = 1; s.ncpu = 4;
	s.boot_s = -1; s.bat_health = -1; s.temp = -1; s.upd = 3; s.failed = 0; s.pkgs = 1000; s.risk = 20;
	snprintf(s.kernel, sizeof s.kernel, "6.8.0-1");
	return s;
}

/* ---------------------------------------------------------------- 歷史儲存 */

static void t_store(void)
{
	SECTION("歷史儲存");
	fresh_dir("drt-store");
	time_t now = 1790000000;
	DrSample s = mk_sample(now, 50);
	snprintf(s.failed_names, sizeof s.failed_names, "nginx,ssh");
	s.boot_s = 23.4; s.temp = 61.5; s.bat_health = 88.2;
	snprintf(s.top, sizeof s.top, "firefox,code");
	CHECK(dr_store_add_sample(tmpdir, &s) == 0);
	DrCheck c;
	memset(&c, 0, sizeof c);
	c.ts = now + 10; c.score = 82; c.n[0] = 20; c.n[2] = 2; c.n[3] = 1; c.nissue = 2;
	snprintf(c.issue[0].id, 32, "sec.firewall"); c.issue[0].level = 3; snprintf(c.issue[0].title, sizeof c.issue[0].title, "防火牆沒有開，空白 與 逗號,都要保留 100%%");
	snprintf(c.issue[1].id, 32, "upd.pending"); c.issue[1].level = 2; snprintf(c.issue[1].title, sizeof c.issue[1].title, "有更新");
	CHECK(dr_store_add_check(tmpdir, &c) == 0);
	CHECK(dr_store_add_sec(tmpdir, &c) == 0);
	DrHist h;
	CHECK(dr_store_load(tmpdir, &h, 0) == 3);
	CHECK(h.ns == 1 && h.nc == 1 && h.nr == 1 && h.bad_lines == 0);
	CHECK(h.s[0].ts == now && h.s[0].nmnt == 1 && !strcmp(h.s[0].mnt[0].path, "/") && h.s[0].mnt[0].total == 100e9);
	CHECK(h.s[0].boot_s > 23.3 && h.s[0].boot_s < 23.5 && !strcmp(h.s[0].failed_names, "nginx,ssh") && !strcmp(h.s[0].top, "firefox,code"));
	CHECK(h.s[0].temp > 61 && h.s[0].bat_health > 88 && h.s[0].upd == 3 && h.s[0].risk == 20 && !strcmp(h.s[0].kernel, "6.8.0-1"));
	CHECK(h.c[0].score == 82 && h.c[0].nissue == 2 && !strcmp(h.c[0].issue[0].title, "防火牆沒有開，空白 與 逗號,都要保留 100%") && h.c[0].issue[1].level == 2);
	dr_hist_free(&h);
	/* 掛載點名稱有空白與逗號也要能還原 */
	DrSample s2 = mk_sample(now + 100, 51);
	snprintf(s2.mnt[0].path, sizeof s2.mnt[0].path, "/mnt/my disk,1");
	dr_store_add_sample(tmpdir, &s2);
	dr_store_load(tmpdir, &h, 0);
	CHECK(h.ns == 2 && !strcmp(h.s[1].mnt[0].path, "/mnt/my disk,1"));
	dr_hist_free(&h);

	SECTION("歷史儲存：損壞的行、寫到一半、整個檔壞掉");
	char p[700], cmd[900];
	snprintf(p, sizeof p, "%s/history.log", tmpdir);
	/* 1) 改壞中間一行的一個字元：校驗碼不符 → 跳過那一行，其他行不受影響 */
	char *t = dr_slurp(p, NULL);
	t[20] = t[20] == 'x' ? 'y' : 'x';
	FILE *f = fopen(p, "w"); fputs(t, f); fclose(f);
	free(t);
	CHECK(dr_store_load(tmpdir, &h, 0) == 3 && h.bad_lines == 1 && h.ns == 1);
	dr_hist_free(&h);
	/* 2) 修剪會把壞行重建掉 */
	int dropped = dr_store_prune(tmpdir, 365 * 100, 0, now + 1000);
	CHECK(dropped == 1);
	CHECK(dr_store_load(tmpdir, &h, 0) == 3 && h.bad_lines == 0);
	dr_hist_free(&h);
	/* 3) 寫到一半（沒有換行）：之後再寫，新的行不能黏在壞行後面 */
	f = fopen(p, "a"); fputs("deadbeef S 1790000999 m=/:1:", f); fclose(f);
	DrSample s3 = mk_sample(now + 200, 52);
	dr_store_add_sample(tmpdir, &s3);
	CHECK(dr_store_load(tmpdir, &h, 0) == 4 && h.bad_lines == 1);
	CHECK(h.ns == 2 && h.s[1].ts == now + 200);
	dr_hist_free(&h);
	/* 4) 整個檔都是垃圾：改名成 .bad、重新開始，不當掉 */
	f = fopen(p, "w"); fputs("這不是歷史檔\n\x01\x02\x03隨便\nrandom junk line here\n", f); fclose(f);
	CHECK(dr_store_load(tmpdir, &h, 0) == 0 && h.ns == 0);
	char bp[720];
	snprintf(bp, sizeof bp, "%s.bad", p);
	CHECK(access(bp, F_OK) == 0 && access(p, F_OK) != 0);
	CHECK(dr_store_add_sample(tmpdir, &s3) == 0);
	CHECK(dr_store_load(tmpdir, &h, 0) == 1 && h.ns == 1);
	dr_hist_free(&h);
	/* 5) 空檔與不存在 */
	snprintf(cmd, sizeof cmd, "rm -f '%s' '%s.bad'", p, p);
	if (system(cmd)) {}
	CHECK(dr_store_load(tmpdir, &h, 0) == 0 && h.ns == 0);
	dr_hist_free(&h);

	SECTION("歷史儲存：保留期限與大小上限");
	fresh_dir("drt-prune");
	for (int d = 0; d < 400; d++) { DrSample x = mk_sample(now - (time_t)(399 - d) * DR_DAY, 50 + d * 0.1); dr_store_add_sample(tmpdir, &x); }
	CHECK(dr_store_load(tmpdir, &h, 0) == 400);
	dr_hist_free(&h);
	dropped = dr_store_prune(tmpdir, 180, 0, now);
	CHECK(dropped >= 218 && dropped <= 220);
	dr_store_load(tmpdir, &h, 0);
	CHECK(h.ns >= 180 && h.ns <= 182);
	CHECK(h.s[0].ts >= now - 181 * DR_DAY);
	dr_hist_free(&h);
	CHECK(dr_store_prune(tmpdir, 180, 0, now) == 0);   /* 沒有東西可丟：不重寫檔案 */
	/* 大小上限：丟最舊的，至少留一筆 */
	dropped = dr_store_prune(tmpdir, 180, 5000, now);
	CHECK(dropped > 100);
	dr_store_load(tmpdir, &h, 0);
	CHECK(h.bytes <= 5000 + 800 && h.ns >= 1 && h.s[h.ns - 1].ts >= now - DR_DAY);
	dr_hist_free(&h);
	time_t old;
	CHECK(dr_hist_oldest(tmpdir, &old) == 0 && old > now - 60 * DR_DAY);

	SECTION("歷史儲存：並行寫入（8 個行程各 150 筆，同時修剪）");
	fresh_dir("drt-conc");
	pid_t kids[8];
	for (int k = 0; k < 8; k++) {
		kids[k] = fork();
		if (kids[k] == 0) {
			for (int i = 0; i < 150; i++) {
				DrSample x = mk_sample(now + k * 1000 + i, 50);
				dr_store_add_sample(tmpdir, &x);
				if (k == 7 && i % 50 == 0) dr_store_prune(tmpdir, 36500, 0, now + 100000);
			}
			_exit(0);
		}
	}
	for (int k = 0; k < 8; k++) { int st; waitpid(kids[k], &st, 0); }
	dr_store_load(tmpdir, &h, 0);
	CHECK(h.ns == 1200 && h.bad_lines == 0);
	dr_hist_free(&h);

	SECTION("歷史儲存：最近一次體檢的詳細項目");
	DrItem it[2];
	memset(it, 0, sizeof it);
	snprintf(it[0].id, 32, "sec.ufw"); it[0].level = 3; snprintf(it[0].title, sizeof it[0].title, "標題\t有 tab\n與換行 \\ 反斜線");
	snprintf(it[0].detail, sizeof it[0].detail, "第一行\n第二行"); snprintf(it[0].fix, 32, "sec.ufw"); snprintf(it[0].fix_label, 64, "開啟防火牆");
	snprintf(it[1].id, 32, "upd.pending"); it[1].level = 2; snprintf(it[1].title, sizeof it[1].title, "有更新");
	CHECK(dr_store_save_items(tmpdir, it, 2, now) == 0);
	DrItem *back = NULL;
	time_t its = 0;
	int n = dr_store_load_items(tmpdir, &back, &its);
	CHECK(n == 2 && its == now && !strcmp(back[0].title, it[0].title) && !strcmp(back[0].detail, "第一行\n第二行") && !strcmp(back[0].fix_label, "開啟防火牆") && back[1].level == 2);
	free(back);

	SECTION("歷史儲存：一年份歷史載入時間");
	fresh_dir("drt-year");
	for (int d = 0; d < 365; d++) {
		DrSample x = mk_sample(now - (time_t)(364 - d) * DR_DAY, 50 + d * 0.1);
		x.nmnt = 3; snprintf(x.mnt[1].path, 48, "/home"); x.mnt[1].total = 500e9; x.mnt[1].avail = 200e9; snprintf(x.mnt[2].path, 48, "/boot"); x.mnt[2].total = 1e9; x.mnt[2].avail = 5e8;
		dr_store_add_sample(tmpdir, &x);
		DrCheck ck;
		memset(&ck, 0, sizeof ck);
		ck.ts = x.ts + 5; ck.score = 80; ck.n[0] = 20; ck.nissue = 4;
		for (int k = 0; k < 4; k++) { snprintf(ck.issue[k].id, 32, "x.%d", k); ck.issue[k].level = 2; snprintf(ck.issue[k].title, sizeof ck.issue[k].title, "這是第 %d 個問題的標題文字", k); }
		dr_store_add_check(tmpdir, &ck);
	}
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	dr_store_load(tmpdir, &h, 0);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	double ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
	printf("  一年份（365 筆採樣＋365 次體檢，%ld KB）載入：%.2f ms\n", h.bytes / 1024, ms);
	CHECK(h.ns == 365 && h.nc == 365 && ms < 50);
	dr_hist_free(&h);
}

/* ---------------------------------------------------------------- 趨勢與預測 */

static DrHist synth(int days, double start_gb, double per_day, double noise, int gap_every)
{
	DrHist h;
	memset(&h, 0, sizeof h);
	time_t now = 1790000000;
	unsigned rs = 777;
	for (int d = days; d >= 0; d--) {
		if (gap_every && d % gap_every == 0) continue;
		rs = rs * 1664525u + 1013904223u;
		double r = ((rs >> 8) / 16777216.0 - 0.5) * 2;
		DrSample s = mk_sample(now - (time_t)d * DR_DAY, start_gb + (days - d) * per_day + r * noise);
		if (h.ns == h.cs) { h.cs = h.cs ? h.cs * 2 : 64; h.s = realloc(h.s, h.cs * sizeof *h.s); }
		h.s[h.ns++] = s;
	}
	return h;
}

static void t_trend(void)
{
	SECTION("趨勢與預測");
	time_t now = 1790000000;
	DrForecast fc;
	/* 線性成長：每天 0.5 GB，現在用 60 GB／100 GB（滿＝99.5%）→ 剩 39.5 GB／0.5 = 79 天 */
	DrHist h = synth(60, 30, 0.5, 0, 0);
	dr_forecast_disk(&h, NULL, now, 60, &fc);
	CHECK(fc.status == DR_FC_OK);
	CHECK(fc.days > 78 && fc.days < 80);
	CHECK(fc.rate > 0.49e9 && fc.rate < 0.51e9 && fc.r2 > 0.999);
	CHECK(fc.days_lo <= fc.days && fc.days <= fc.days_hi);   /* 信賴範圍包住預測，而且悲觀 ≤ 預測 ≤ 樂觀 */
	CHECK(!strcmp(fc.mnt, "/") && fc.used_pct > 59 && fc.used_pct < 61);
	char tx[400];
	dr_forecast_text(&fc, tx, sizeof tx);
	CHECK(strstr(tx, "79") != NULL && strstr(tx, "95%") != NULL);
	dr_hist_free(&h);
	/* 有雜訊的成長：預測仍成立，信賴範圍變寬 */
	h = synth(90, 20, 0.4, 1.5, 0);
	dr_forecast_disk(&h, NULL, now, 90, &fc);
	CHECK(fc.status == DR_FC_OK && fc.rate > 0.3e9 && fc.rate < 0.5e9);
	CHECK(fc.days_hi - fc.days_lo > 1);
	DrForecast tight;
	DrHist h0 = synth(90, 20, 0.4, 0, 0);
	dr_forecast_disk(&h0, NULL, now, 90, &tight);
	CHECK(fc.days_hi - fc.days_lo > tight.days_hi - tight.days_lo);
	dr_hist_free(&h0); dr_hist_free(&h);
	/* 平穩：不會寫滿 */
	h = synth(60, 40, 0, 0.2, 0);
	dr_forecast_disk(&h, NULL, now, 60, &fc);
	CHECK(fc.status == DR_FC_FLAT);
	dr_forecast_text(&fc, tx, sizeof tx);
	CHECK(strstr(tx, "不會寫滿") != NULL);
	dr_hist_free(&h);
	/* 下降 */
	h = synth(60, 70, -0.3, 0, 0);
	dr_forecast_disk(&h, NULL, now, 60, &fc);
	CHECK(fc.status == DR_FC_FALLING);
	dr_hist_free(&h);
	/* 波動太大：誠實說不預測 */
	h = synth(60, 50, 0.01, 15, 0);
	dr_forecast_disk(&h, NULL, now, 60, &fc);
	CHECK(fc.status == DR_FC_NOISY || fc.status == DR_FC_FLAT);
	CHECK(fc.status != DR_FC_OK);
	dr_hist_free(&h);
	/* 資料不夠：少於 7 天、少於 5 筆 */
	h = synth(5, 30, 1.0, 0, 0);
	dr_forecast_disk(&h, NULL, now, 30, &fc);
	CHECK(fc.status == DR_FC_NODATA);
	dr_forecast_text(&fc, tx, sizeof tx);
	CHECK(strstr(tx, "資料還不夠") != NULL);
	dr_hist_free(&h);
	h = synth(60, 30, 1.0, 0, 20);   /* 長但只有幾筆 */
	dr_forecast_disk(&h, NULL, now, 60, &fc);
	CHECK(fc.n >= 3 && (fc.n < 5 ? fc.status == DR_FC_NODATA : 1));
	dr_hist_free(&h);
	memset(&h, 0, sizeof h);
	dr_forecast_disk(&h, NULL, now, 30, &fc);
	CHECK(fc.status == DR_FC_NODATA);
	/* 已經滿了 */
	h = synth(30, 80, 0.6, 0, 0);
	dr_forecast_disk(&h, NULL, now, 30, &fc);
	CHECK(fc.status == DR_FC_FULL || (fc.status == DR_FC_OK && fc.days < 3));
	dr_hist_free(&h);
	/* 迴歸本身 */
	time_t tt[10]; double yy[10];
	for (int i = 0; i < 10; i++) { tt[i] = now + i * DR_DAY; yy[i] = 3 + 2.0 * i; }
	DrFit ft;
	CHECK(dr_fit(tt, yy, 10, &ft) == 0 && fabs(ft.slope - 2.0) < 1e-9 && fabs(ft.intercept - 3) < 1e-9 && ft.r2 > 0.999999 && fabs(ft.span_days - 9) < 1e-9);
	CHECK(dr_fit(tt, yy, 2, &ft) < 0);
	/* 異常點 */
	double v[40];
	for (int i = 0; i < 40; i++) v[i] = 22 + (i % 3) * 0.7;
	v[25] = 58; v[26] = 40; v[27] = 35;   /* 一個尖峰，後面兩天還是偏慢 → 同一群只標最嚴重那一天 */
	int idx[8];
	int na = dr_anomalies(v, 40, 1, 1.3, idx, 8);
	CHECK(na == 1 && idx[0] == 25);
	CHECK(dr_anomalies(v, 9, 1, 1.3, idx, 8) == 0);   /* 少於 10 點不判斷 */
	for (int i = 0; i < 40; i++) v[i] = 22 + (i % 3) * 0.7;
	CHECK(dr_anomalies(v, 40, 1, 1.3, idx, 8) == 0);   /* 平穩 */
	for (int i = 0; i < 40; i++) v[i] = 50 + (i % 4);
	v[30] = 15;
	CHECK(dr_anomalies(v, 40, -1, 1.25, idx, 8) == 1 && idx[0] == 30);
	CHECK(fabs(dr_median(v, 40) - 51.5) < 1.0);
	/* dr_series：磁碟選擇使用率最高的掛載點、記憶體、開機（-1 不算） */
	h = synth(10, 30, 1, 0, 0);
	for (int i = 0; i < h.ns; i++) { h.s[i].nmnt = 2; snprintf(h.s[i].mnt[1].path, 48, "/home"); h.s[i].mnt[1].total = 100e9; h.s[i].mnt[1].avail = 5e9; h.s[i].boot_s = (i % 2) ? 20 : -1; }
	time_t st[100]; double sy[100];
	int n = dr_series(&h, DR_M_DISK, NULL, 0, now + 1, st, sy, 100);
	CHECK(n == h.ns && sy[0] > 94 && sy[0] < 96);   /* /home 95% */
	n = dr_series(&h, DR_M_DISK, "/", 0, now + 1, st, sy, 100);
	CHECK(n == h.ns && sy[0] > 29 && sy[0] < 31);
	n = dr_series(&h, DR_M_BOOT, NULL, 0, now + 1, st, sy, 100);
	CHECK(n == h.ns / 2 && sy[0] == 20);
	n = dr_series(&h, DR_M_MEM, NULL, 0, now + 1, st, sy, 100);
	CHECK(n == h.ns && fabs(sy[0] - 50) < 1e-9);
	dr_hist_free(&h);
}

static void t_events(void)
{
	SECTION("異常日前後的變更（dpkg.log／dnf.rpm.log／核心與服務）");
	char *dp = fixture("dpkg.log"), *dn = fixture("dnf.rpm.log");
	struct tm tm = { 0 };
	tm.tm_year = 126; tm.tm_mon = 10; tm.tm_mday = 10; tm.tm_hour = 0; tm.tm_isdst = -1;
	time_t d10 = mktime(&tm);
	char out[16][160];
	int n = dr_parse_dpkg_log(dp, d10 - 2 * DR_DAY, d10 + 3 * DR_DAY, out, 16);
	CHECK(n == 3);
	CHECK(strstr(out[0], "安裝套件 docker.io 26.1.3-0ubuntu1") != NULL);
	CHECK(strstr(out[1], "更新套件 linux-image-6.8.0-51-generic → 6.8.0-51.52") != NULL);
	CHECK(strstr(out[2], "移除套件 cups-browsed 2.4.7-1") != NULL);
	CHECK(dr_parse_dpkg_log(dp, d10 - 2 * DR_DAY, d10 + 1 * DR_DAY, out, 16) == 2);
	n = dr_parse_dnf_log(dn, d10 - 2 * DR_DAY, d10 + 3 * DR_DAY, out, 16);
	CHECK(n == 3 && strstr(out[0], "安裝套件 docker-ce") != NULL && strstr(out[1], "更新套件 kernel") != NULL && strstr(out[2], "移除套件 cups-browsed") != NULL);
	free(dp); free(dn);
	/* 核心換版與失敗服務的變化 */
	DrHist h = synth(10, 30, 0.5, 0, 0);
	for (int i = 0; i < h.ns; i++) if (i >= 6) { snprintf(h.s[i].kernel, sizeof h.s[i].kernel, "6.8.0-2"); if (i == 6) { h.s[i].failed = 1; snprintf(h.s[i].failed_names, sizeof h.s[i].failed_names, "nginx"); } }
	setenv("POMELO_DOCTOR_ROOT", "/nonexistent-root", 1);
	n = dr_events_around(&h, dr_day_start(h.s[6].ts), 1, out, 16);
	int k = 0, f = 0;
	for (int i = 0; i < n; i++) { if (strstr(out[i], "核心換版")) k++; if (strstr(out[i], "失敗的服務變成：nginx")) f++; }
	CHECK(k == 1 && f == 1);
	n = dr_events_around(&h, dr_day_start(h.s[7].ts), 1, out, 16);
	f = 0;
	for (int i = 0; i < n; i++) if (strstr(out[i], "已經恢復")) f++;
	CHECK(f == 1);
	unsetenv("POMELO_DOCTOR_ROOT");
	dr_hist_free(&h);
}

/* ---------------------------------------------------------------- 診斷規則表 */

static DrSnap calm(void)
{
	DrSnap s;
	memset(&s, 0, sizeof s);
	s.ncpu = 8; s.cpu_busy = 10; s.iowait = 1; s.load1 = s.load5 = s.load15 = 0.8;
	s.psi_cpu = s.psi_io = s.psi_mem = 0;
	s.mem_total = 16000; s.mem_avail = 9000; s.swap_total = 4096; s.swap_used = 100;
	s.nmnt = 1; snprintf(s.mnt[0].path, 48, "/"); s.mnt[0].total = 500e9; s.mnt[0].avail = 300e9;
	s.temp = 55; s.freq_ratio = 0.95;
	s.uptime_s = 3 * 86400; s.boot_s = -1;
	s.base_boot = s.base_mem_avail = s.base_load = s.base_swap = -1;
	return s;
}

static int has(const DrFindings *f, const char *id)
{
	for (int i = 0; i < f->n; i++) if (!strcmp(f->f[i].id, id)) return 1;
	return 0;
}
static const DrFinding *get(const DrFindings *f, const char *id)
{
	for (int i = 0; i < f->n; i++) if (!strcmp(f->f[i].id, id)) return &f->f[i];
	return NULL;
}

static void t_rules(void)
{
	SECTION("診斷規則表（合成的系統快照）");
	DrFindings f;
	DrSnap s = calm();
	dr_diagnose(&s, &f);
	CHECK(f.n == 0);
	dr_findings_free(&f);
	CHECK(dr_rules_count() >= 15);
	for (int i = 0; i < dr_rules_count(); i++) CHECK(dr_rule_id(i) != NULL);

	/* cpu.hog */
	s = calm(); s.ncpu_p = 2; s.top_cpu[0] = (DrProc){ .pid = 4242, .comm = "ffmpeg", .cpu = 380, .uid = (int)getuid() }; s.top_cpu[1] = (DrProc){ .pid = 7, .comm = "x", .cpu = 20 }; s.cpu_busy = 55;
	dr_diagnose(&s, &f);
	CHECK(has(&f, "cpu.hog") && get(&f, "cpu.hog")->sev == DR_SEV_HIGH && strstr(get(&f, "cpu.hog")->title, "ffmpeg") && strstr(get(&f, "cpu.hog")->title, "380"));
	CHECK(strstr(get(&f, "cpu.hog")->evidence, "ffmpeg：處理器 380%") != NULL && !strcmp(get(&f, "cpu.hog")->fix, "kill") && !strcmp(get(&f, "cpu.hog")->fix_arg, "4242:ffmpeg"));
	CHECK(strstr(get(&f, "cpu.hog")->fix_label, "ffmpeg") != NULL);
	dr_findings_free(&f);
	s.top_cpu[0].cpu = 85; s.cpu_busy = 30;
	dr_diagnose(&s, &f);
	CHECK(has(&f, "cpu.hog") && get(&f, "cpu.hog")->sev == DR_SEV_MED);
	dr_findings_free(&f);
	s.top_cpu[0].cpu = 60;
	dr_diagnose(&s, &f);
	CHECK(!has(&f, "cpu.hog"));
	dr_findings_free(&f);

	/* cpu.load（沒有單一行程時才出現；有歷史基準時附上平常的值） */
	s = calm(); s.load1 = 30; s.load5 = 14; s.base_load = 0.25;
	dr_diagnose(&s, &f);
	CHECK(has(&f, "cpu.load") && get(&f, "cpu.load")->sev == DR_SEV_MED && strstr(get(&f, "cpu.load")->baseline, "平常") != NULL);
	dr_findings_free(&f);
	s.ncpu_p = 1; s.top_cpu[0] = (DrProc){ .pid = 9, .comm = "busy", .cpu = 200 };
	dr_diagnose(&s, &f);
	CHECK(!has(&f, "cpu.load") && has(&f, "cpu.hog"));
	dr_findings_free(&f);

	/* mem.low／mem.hog／swap */
	s = calm(); s.mem_avail = 1200; s.nmem_p = 1; s.top_mem[0] = (DrProc){ .pid = 1, .comm = "java", .rss_mb = 9000 }; s.base_mem_avail = 56;
	dr_diagnose(&s, &f);
	CHECK(has(&f, "mem.low") && get(&f, "mem.low")->sev == DR_SEV_MED && strstr(get(&f, "mem.low")->baseline, "56") != NULL && has(&f, "mem.hog"));
	dr_findings_free(&f);
	s.mem_avail = 400;
	dr_diagnose(&s, &f);
	CHECK(get(&f, "mem.low")->sev == DR_SEV_HIGH);
	dr_findings_free(&f);
	s = calm(); s.nmem_p = 1; s.top_mem[0] = (DrProc){ .pid = 1, .comm = "chrome", .rss_mb = 6400 };   /* 40%，記憶體還夠 → 不報 */
	dr_diagnose(&s, &f);
	CHECK(!has(&f, "mem.hog") && !has(&f, "mem.low"));
	dr_findings_free(&f);
	s = calm(); s.swap_used = 3000; s.swap_io = 400;
	dr_diagnose(&s, &f);
	CHECK(has(&f, "swap.heavy") && get(&f, "swap.heavy")->sev == DR_SEV_HIGH && !has(&f, "swap.used"));
	dr_findings_free(&f);
	s.swap_io = 5;
	dr_diagnose(&s, &f);
	CHECK(!has(&f, "swap.heavy") && has(&f, "swap.used") && get(&f, "swap.used")->sev == DR_SEV_LOW);
	dr_findings_free(&f);

	/* io.wait */
	s = calm(); s.iowait = 45; s.psi_io = 40; s.nio_p = 1; s.top_io[0] = (DrProc){ .pid = 55, .comm = "rsync", .io_mb = 80 };
	dr_diagnose(&s, &f);
	CHECK(has(&f, "io.wait") && get(&f, "io.wait")->sev == DR_SEV_HIGH && strstr(get(&f, "io.wait")->evidence, "rsync") != NULL);
	dr_findings_free(&f);
	s = calm(); s.iowait = 22;
	dr_diagnose(&s, &f);
	CHECK(has(&f, "io.wait") && get(&f, "io.wait")->sev == DR_SEV_MED && strstr(get(&f, "io.wait")->evidence, "管理員") != NULL);
	dr_findings_free(&f);

	/* 磁碟 */
	s = calm(); s.nmnt = 2; snprintf(s.mnt[1].path, 48, "/var"); s.mnt[1].total = 50e9; s.mnt[1].avail = 1.5e9;
	dr_diagnose(&s, &f);
	CHECK(has(&f, "disk.full") && get(&f, "disk.full")->sev == DR_SEV_HIGH && strstr(get(&f, "disk.full")->title, "/var") != NULL);
	dr_findings_free(&f);
	s.mnt[1].avail = 4e9;
	dr_diagnose(&s, &f);
	CHECK(has(&f, "disk.full") && get(&f, "disk.full")->sev == DR_SEV_MED);
	dr_findings_free(&f);
	s = calm(); s.mnt[0].inode_pct = 95;
	dr_diagnose(&s, &f);
	CHECK(has(&f, "disk.inode"));
	dr_findings_free(&f);

	/* 過熱 */
	s = calm(); s.temp = 97; s.freq_ratio = 0.4; s.throttle = 12; s.cpu_busy = 80;
	dr_diagnose(&s, &f);
	CHECK(has(&f, "thermal") && get(&f, "thermal")->sev == DR_SEV_HIGH && strstr(get(&f, "thermal")->evidence, "12") != NULL);
	dr_findings_free(&f);
	s = calm(); s.temp = 82; s.freq_ratio = 0.5; s.cpu_busy = 70;
	dr_diagnose(&s, &f);
	CHECK(has(&f, "thermal"));
	dr_findings_free(&f);
	s = calm(); s.temp = 82; s.freq_ratio = 0.95;
	dr_diagnose(&s, &f);
	CHECK(!has(&f, "thermal"));
	dr_findings_free(&f);
	s = calm(); s.temp = 84; s.freq_ratio = 0.2; s.cpu_busy = 5;   /* 閒置時頻率低是正常的，不是降速 */
	dr_diagnose(&s, &f);
	CHECK(!has(&f, "thermal"));
	dr_findings_free(&f);

	/* 顯卡（gpu.*；資料來自 pomelo-gpu --brief，沒有顯卡資料時 gpu_* 是 -1） */
	s = calm(); s.gpu_vram = 98; s.gpu_util = 50; s.gpu_temp = 70; snprintf(s.gpu_name, sizeof s.gpu_name, "NVIDIA GeForce RTX 4090");
	dr_diagnose(&s, &f);
	CHECK(has(&f, "gpu.mem") && get(&f, "gpu.mem")->sev == DR_SEV_HIGH && !has(&f, "gpu.busy") && !has(&f, "gpu.throttle"));
	CHECK(strstr(get(&f, "gpu.mem")->evidence, "RTX 4090") != NULL && strcmp(get(&f, "gpu.mem")->fix, "open") == 0 && strcmp(get(&f, "gpu.mem")->fix_arg, "pomelo-gpu") == 0);
	dr_findings_free(&f);
	s = calm(); s.gpu_vram = 92; s.gpu_util = 100; s.gpu_temp = 91; s.gpu_thr = 1; snprintf(s.gpu_name, sizeof s.gpu_name, "GPU");
	dr_diagnose(&s, &f);
	CHECK(has(&f, "gpu.mem") && get(&f, "gpu.mem")->sev == DR_SEV_MED && has(&f, "gpu.busy") && has(&f, "gpu.throttle") && get(&f, "gpu.throttle")->sev == DR_SEV_HIGH);
	dr_findings_free(&f);
	s = calm(); s.gpu_vram = 60; s.gpu_util = 97; s.gpu_thr = 2;
	dr_diagnose(&s, &f);
	CHECK(!has(&f, "gpu.mem") && !has(&f, "gpu.busy") && has(&f, "gpu.throttle") && get(&f, "gpu.throttle")->sev == DR_SEV_MED);
	dr_findings_free(&f);
	s = calm(); s.gpu_vram = s.gpu_util = s.gpu_temp = -1;      /* 沒有顯卡：完全不出現 */
	dr_diagnose(&s, &f);
	CHECK(!has(&f, "gpu.mem") && !has(&f, "gpu.busy") && !has(&f, "gpu.throttle"));
	dr_findings_free(&f);

	/* 背景工作 */
	s = calm(); s.nbg = 3; snprintf(s.bg[0], 32, "clamscan"); s.bgkind[0] = 's'; snprintf(s.bg[1], 32, "apt"); s.bgkind[1] = 'u'; snprintf(s.bg[2], 32, "updatedb.mlocate"); s.bgkind[2] = 'i';
	dr_diagnose(&s, &f);
	CHECK(has(&f, "bg.scan") && has(&f, "bg.update") && has(&f, "bg.index"));
	dr_findings_free(&f);

	/* 服務 */
	s = calm(); s.nsvc = 2; snprintf(s.svc[0].unit, 64, "myapp.service"); s.svc[0].restarting = 1; snprintf(s.svc[1].unit, 64, "certbot.service");
	dr_diagnose(&s, &f);
	CHECK(has(&f, "svc.restart") && get(&f, "svc.restart")->sev == DR_SEV_HIGH && !strcmp(get(&f, "svc.restart")->fix_arg, "myapp.service") && has(&f, "svc.failed") && !strcmp(get(&f, "svc.failed")->fix_arg, "certbot.service"));
	dr_findings_free(&f);

	/* 網路卡住、日誌、重新開機 */
	s = calm(); s.syn_sent = 40; s.close_wait = 300; s.journal_mb = 5000; s.reboot_required = 1;
	dr_diagnose(&s, &f);
	CHECK(has(&f, "net.stuck") && get(&f, "net.stuck")->sev == DR_SEV_MED && has(&f, "journal.big") && !strcmp(get(&f, "journal.big")->fix, "journal-vacuum") && has(&f, "reboot"));
	dr_findings_free(&f);
	s = calm(); s.uptime_s = 60 * 86400; s.mem_avail = 2800;
	dr_diagnose(&s, &f);
	CHECK(has(&f, "uptime.long"));
	dr_findings_free(&f);

	/* 排序：可信度×嚴重度；沒有行程可修時不給修正按鈕 */
	s = calm(); s.ncpu_p = 1; s.top_cpu[0] = (DrProc){ .pid = 3, .comm = "burn", .cpu = 400 }; s.cpu_busy = 90; s.nbg = 1; snprintf(s.bg[0], 32, "updatedb"); s.bgkind[0] = 'i'; s.iowait = 25;
	dr_diagnose(&s, &f);
	CHECK(f.n >= 3 && !strcmp(f.f[0].id, "cpu.hog"));
	for (int i = 1; i < f.n; i++) CHECK(f.f[i - 1].conf * (f.f[i - 1].sev + 1) >= f.f[i].conf * (f.f[i].sev + 1));
	CHECK(get(&f, "io.wait") && !get(&f, "io.wait")->fix[0] == 0);   /* io.wait 的修正是「打開活動監視器」 */
	dr_findings_free(&f);
	s = calm(); s.iowait = 30;
	dr_diagnose(&s, &f);
	CHECK(get(&f, "io.wait") && !strcmp(get(&f, "io.wait")->fix, "open"));
	dr_findings_free(&f);
	/* 文字與 JSON 輸出 */
	s = calm(); s.nmnt = 1; s.mnt[0].avail = 3e9;
	dr_diagnose(&s, &f);
	char *buf = NULL; size_t bl = 0;
	FILE *mf = open_memstream(&buf, &bl);
	dr_diagnose_text(&f, &s, mf); fclose(mf);
	CHECK(strstr(buf, "磁碟快滿了") != NULL && strstr(buf, "可信度") != NULL);
	free(buf);
	mf = open_memstream(&buf, &bl);
	dr_diagnose_json(&f, &s, mf); fclose(mf);
	CHECK(buf[0] == '{' && strstr(buf, "\"findings\":[{") != NULL && strstr(buf, "\"id\":\"disk.full\"") != NULL);
	free(buf);
	dr_findings_free(&f);

	SECTION("診斷：開機分析");
	char *t1 = fixture("analyze-time.txt"), *t2 = fixture("analyze-time2.txt"), *bl1 = fixture("blame.txt");
	double k, u, tot;
	CHECK(dr_parse_analyze_time(t1, &k, &u, &tot) == 0 && fabs(k - 2.416) < 1e-6 && fabs(u - 14.209) < 1e-6 && fabs(tot - 26.106) < 1e-6);
	CHECK(dr_parse_analyze_time(t2, &k, &u, &tot) == 0 && fabs(k - 2.1) < 1e-6 && fabs(u - 63.2) < 1e-6 && fabs(tot - 65.3) < 1e-6);
	CHECK(dr_parse_analyze_time("Bootup is not yet finished", &k, &u, &tot) < 0);
	CHECK(fabs(dr_parse_secs("1min 3.2s") - 63.2) < 1e-9 && fabs(dr_parse_secs("850ms") - 0.85) < 1e-9 && fabs(dr_parse_secs("2.5s") - 2.5) < 1e-9 && fabs(dr_parse_secs("120us") - 0.00012) < 1e-9);
	DrBlame bb[8];
	int nb = dr_parse_blame(bl1, bb, 8);
	CHECK(nb == 6 && !strcmp(bb[0].name, "NetworkManager-wait-online.service") && fabs(bb[0].secs - 24.511) < 1e-6 && fabs(bb[3].secs - 63.2) < 1e-6 && fabs(bb[4].secs - 0.85) < 1e-9);
	s = calm(); s.boot_s = 58; s.boot_kernel_s = 2.4; s.boot_user_s = 55.6; s.base_boot = 22; s.nblame = 3;
	snprintf(s.blame[0].name, 64, "NetworkManager-wait-online.service"); s.blame[0].secs = 24.5;
	snprintf(s.blame[1].name, 64, "docker.service"); s.blame[1].secs = 8;
	snprintf(s.blame[2].name, 64, "fast.service"); s.blame[2].secs = 1;
	memset(&f, 0, sizeof f);
	dr_boot_diagnose(&s, &f);
	CHECK(f.n == 3 && !strcmp(f.f[0].id, "boot.slow") && f.f[0].sev == DR_SEV_MED && strstr(f.f[0].baseline, "慢了 36 秒") != NULL);
	CHECK(!strcmp(f.f[1].id, "boot.unit") && !strcmp(f.f[1].fix, "svc-disable") && !strcmp(f.f[1].fix_arg, "NetworkManager-wait-online.service") && strstr(f.f[1].evidence, "等網路") != NULL);
	CHECK(!strcmp(f.f[2].id, "boot.unit") && !f.f[2].fix[0]);
	dr_findings_free(&f);
	s.boot_s = 23;
	memset(&f, 0, sizeof f);
	dr_boot_diagnose(&s, &f);
	CHECK(f.f[0].sev == DR_SEV_INFO && strstr(f.f[0].baseline, "差不多") != NULL);
	dr_findings_free(&f);
	s.boot_s = -1;
	memset(&f, 0, sizeof f);
	dr_boot_diagnose(&s, &f);
	CHECK(f.n == 0);
	free(t1); free(t2); free(bl1);
}

/* ---------------------------------------------------------------- 登入日誌 */

static void t_logs(void)
{
	SECTION("登入日誌格式（Ubuntu 22.04／24.04、Debian 13、Fedora、Rocky）");
	DrLogins l;
	struct tm tm = { 0 };
	char *t;
	/* Ubuntu 22.04：傳統時間 */
	memset(&l, 0, sizeof l);
	t = fixture("auth-ubuntu2204.log");
	int n = dr_parse_authlog(t, 2026, &l);
	int ok_ssh = 0, fail_ssh = 0, sudo_ok = 0, sudo_fail = 0, con_ok = 0, con_fail = 0;
	for (int i = 0; i < l.n; i++) {
		const DrLogin *e = &l.v[i];
		if (e->kind == 0) { if (e->ok) ok_ssh++; else fail_ssh++; }
		else if (e->kind == 2) { if (e->ok) sudo_ok++; else sudo_fail++; }
		else { if (e->ok) con_ok++; else con_fail++; }
	}
	printf("  Ubuntu 22.04：解析 %d 筆（ssh 成功 %d、失敗 %d；sudo %d／失敗 %d；console %d／失敗 %d）\n", n, ok_ssh, fail_ssh, sudo_ok, sudo_fail, con_ok, con_fail);
	CHECK(ok_ssh == 2 && fail_ssh == 10 && sudo_ok == 1 && sudo_fail == 1 && con_ok == 1 && con_fail == 1);   /* Invalid user、pam authentication failure 不重複計算 */
	CHECK(!strcmp(l.v[0].user, "alice") && !strcmp(l.v[0].from, "192.168.1.20") && !strcmp(l.v[0].method, "publickey") && l.v[0].ok);
	CHECK(!strcmp(l.v[1].detail, "/usr/bin/apt update") && !strcmp(l.v[1].user, "alice"));
	int inv = 0;
	for (int i = 0; i < l.n; i++) if (!l.v[i].ok && l.v[i].kind == 0 && !strcmp(l.v[i].user, "admin")) inv++;
	CHECK(inv == 1);   /* 「for invalid user admin」：使用者名稱是 admin，不是「invalid user admin」 */
	tm.tm_year = 126; tm.tm_mon = 10; tm.tm_mday = 14; tm.tm_hour = 9; tm.tm_min = 12; tm.tm_sec = 1; tm.tm_isdst = -1;
	CHECK(l.v[0].ts == mktime(&tm));
	/* 暴力破解：同一個來源 10 分鐘內失敗 10 次 */
	tm.tm_hour = 12; tm.tm_min = 0; tm.tm_sec = 0; tm.tm_isdst = -1;
	time_t now = mktime(&tm);
	DrLoginStat st;
	dr_login_stats(&l, now, &st);
	CHECK(st.brute == 1 && !strcmp(st.top_ip, "45.148.10.141") && st.top_fails == 10 && st.fails_24h == 11 && st.sudo_24h == 1 && st.ok_24h == 3);
	CHECK(st.night_ok == 1);   /* 03:20 的 bob 登入 */
	dr_login_stats(&l, now + 3 * DR_DAY, &st);   /* 三天後：24 小時內什麼都沒有 */
	CHECK(st.brute == 0 && st.fails_24h == 0);
	dr_logins_free(&l);
	free(t);
	/* Ubuntu 24.04：ISO 時間（含小數秒與時區）、sshd-session */
	memset(&l, 0, sizeof l);
	t = fixture("auth-ubuntu2404.log");
	n = dr_parse_authlog(t, 0, &l);
	CHECK(n == 5 && l.v[0].ok && !strcmp(l.v[0].user, "alice") && !strcmp(l.v[1].detail, "/usr/bin/systemctl restart nginx"));
	CHECK(!l.v[2].ok && !strcmp(l.v[2].from, "2001:db8::5") && !strcmp(l.v[2].user, "admin") && !l.v[3].ok && !strcmp(l.v[3].user, "root"));
	struct tm g = { 0 };
	g.tm_year = 126; g.tm_mon = 10; g.tm_mday = 14; g.tm_hour = 9 - 8; g.tm_min = 12; g.tm_sec = 1;
	CHECK(l.v[0].ts == timegm(&g));   /* +08:00 要換成 UTC */
	dr_logins_free(&l);
	free(t);
	/* Debian 13：journalctl -o short-iso（+0800） */
	memset(&l, 0, sizeof l);
	t = fixture("journal-debian13.txt");
	n = dr_parse_authlog(t, 0, &l);
	CHECK(n == 4 && l.v[0].ok && !strcmp(l.v[0].method, "password") && !strcmp(l.v[1].detail, "/usr/bin/apt-get upgrade") && !l.v[2].ok && !strcmp(l.v[2].user, "oracle") && !strcmp(l.v[3].from, "203.0.113.50"));
	g.tm_hour = 1;
	CHECK(l.v[0].ts == timegm(&g));
	dr_logins_free(&l);
	free(t);
	/* Fedora 與 Rocky：/var/log/secure */
	memset(&l, 0, sizeof l);
	t = fixture("secure-fedora.log");
	n = dr_parse_authlog(t, 2026, &l);
	CHECK(n == 5 && l.v[0].ok && l.v[1].kind == 2 && l.v[2].ok == 0 && l.v[3].ok == 0 && l.v[4].kind == 2 && l.v[4].ok == 0 && !strcmp(l.v[4].user, "alice"));
	dr_logins_free(&l);
	free(t);
	memset(&l, 0, sizeof l);
	t = fixture("secure-rocky.log");
	n = dr_parse_authlog(t, 2026, &l);
	CHECK(n == 4 && l.v[0].ok && !strcmp(l.v[0].user, "admin") && l.v[2].ok == 0 && !strcmp(l.v[2].from, "185.220.101.5"));   /* 「maximum authentication attempts exceeded」不是新的失敗 */
	tm.tm_hour = 10; tm.tm_min = 30; tm.tm_sec = 0; tm.tm_isdst = -1;
	dr_login_stats(&l, mktime(&tm), &st);
	CHECK(st.brute == 0 && st.fails_24h == 2);
	dr_logins_free(&l);
	free(t);
	/* 垃圾輸入不當掉 */
	memset(&l, 0, sizeof l);
	CHECK(dr_parse_authlog("", 2026, &l) == 0 && dr_parse_authlog("\n\n亂碼\nNov 99 99:99:99\n", 2026, &l) >= 0);
	dr_logins_free(&l);
}

/* ---------------------------------------------------------------- 安全解析與風險分數 */

static void t_sec(void)
{
	SECTION("安全：解析與分類");
	char *t = fixture("sshd_config");
	int rl, pa, ep;
	dr_parse_sshd(t, &rl, &pa, &ep);
	CHECK(rl == 2 && pa == 1 && ep == -1);   /* 第一個值勝出（prohibit-password）；Match 之後的略過 */
	free(t);
	t = fixture("sshd_config_secure");
	dr_parse_sshd(t, &rl, &pa, &ep);
	CHECK(rl == 0 && pa == 0 && ep == 0);
	free(t);
	dr_parse_sshd("PermitRootLogin yes\n", &rl, &pa, &ep);
	CHECK(rl == 1 && pa == -1);
	t = fixture("sudoers");
	char who[8][160];
	int n = dr_parse_sudoers_nopasswd(t, who, 8);
	CHECK(n == 2 && !strcmp(who[0], "alice") && !strcmp(who[1], "%wheel"));
	free(t);
	t = fixture("shadow");
	char acc[8][48];
	n = dr_parse_shadow_empty(t, acc, 8);
	CHECK(n == 2 && !strcmp(acc[0], "guest") && !strcmp(acc[1], "kiosk"));
	n = dr_parse_shadow_expired(t, 19500, acc, 8);
	CHECK(n == 1 && !strcmp(acc[0], "oldbob"));   /* locked（!）不算 */
	free(t);

	SECTION("安全：防火牆狀態");
	DrFirewall fw;
	t = fixture("ufw-status.txt");
	memset(&fw, 0, sizeof fw);
	CHECK(dr_parse_ufw(t, &fw) == 0 && fw.active && fw.ports_open == 3 && strstr(fw.summary, "擋掉所有進來") && strstr(fw.summary, "80/tcp（192.168.1.0/24）") && strstr(fw.summary, "22/tcp"));
	free(t);
	t = fixture("ufw-inactive.txt");
	memset(&fw, 0, sizeof fw);
	CHECK(dr_parse_ufw(t, &fw) == 0 && !fw.active && strstr(fw.summary, "沒有啟用"));
	free(t);
	t = fixture("firewalld-list.txt");
	memset(&fw, 0, sizeof fw);
	CHECK(dr_parse_firewalld(t, &fw) == 0 && fw.active && strstr(fw.summary, "public") && strstr(fw.summary, "dhcpv6-client ssh") && strstr(fw.summary, "8080/tcp") && fw.ports_open == 3);
	free(t);
	t = fixture("nft-ruleset.txt");
	memset(&fw, 0, sizeof fw);
	CHECK(dr_parse_nft(t, &fw) == 0 && fw.active && strstr(fw.summary, "擋掉") && strstr(fw.summary, "3 條規則"));
	free(t);
	memset(&fw, 0, sizeof fw);
	CHECK(dr_parse_nft("", &fw) == 0 && !fw.active);
	t = fixture("iptables-save.txt");
	memset(&fw, 0, sizeof fw);
	CHECK(dr_parse_iptables(t, &fw) == 0 && fw.active && strstr(fw.summary, "INPUT 預設：擋掉") && strstr(fw.summary, "22、443"));
	free(t);

	SECTION("安全：連線解析與範圍標示");
	DrSocks so = { 0 };
	t = fixture("proc-net-tcp.txt");
	n = dr_net_parse(t, "tcp", 0, &so);
	free(t);
	CHECK(n == 5);   /* TIME_WAIT 不列 */
	CHECK(so.v[0].listen && !strcmp(so.v[0].laddr, "127.0.0.1") && so.v[0].lport == 3306 && so.v[0].scope == 0 && so.v[0].uid == 120 && so.v[0].inode == 11111);
	CHECK(so.v[1].listen && !strcmp(so.v[1].laddr, "0.0.0.0") && so.v[1].lport == 22 && so.v[1].scope == 2);
	CHECK(so.v[2].listen && !strcmp(so.v[2].laddr, "192.168.1.10") && so.v[2].lport == 8080 && so.v[2].scope == 1);
	CHECK(!so.v[3].listen && !strcmp(so.v[3].state, "ESTABLISHED") && !strcmp(so.v[3].raddr, "184.229.216.34") && so.v[3].rport == 443 && so.v[3].scope == 3);
	CHECK(!so.v[4].listen && !strcmp(so.v[4].raddr, "192.168.1.1") && so.v[4].scope == 1);
	t = fixture("proc-net-tcp6.txt");
	n = dr_net_parse(t, "tcp6", 1, &so);
	free(t);
	CHECK(n == 2 && !strcmp(so.v[5].laddr, "::1") && so.v[5].scope == 0 && so.v[5].lport == 8081 && !strcmp(so.v[6].laddr, "::") && so.v[6].scope == 2 && so.v[6].lport == 80);
	t = fixture("proc-net-udp.txt");
	n = dr_net_parse(t, "udp", 0, &so);
	free(t);
	CHECK(n == 2 && so.v[7].listen && so.v[7].lport == 5353 && so.v[7].scope == 2 && so.v[8].scope == 0 && !strcmp(so.v[8].laddr, "127.0.0.53"));
	dr_socks_free(&so);
	CHECK(dr_addr_scope("127.0.0.1") == 0 && dr_addr_scope("::1") == 0 && dr_addr_scope("10.2.3.4") == 1 && dr_addr_scope("172.16.0.1") == 1 && dr_addr_scope("172.32.0.1") == 2
	      && dr_addr_scope("192.168.0.1") == 1 && dr_addr_scope("8.8.8.8") == 2 && dr_addr_scope("0.0.0.0") == 2 && dr_addr_scope("fe80::1") == 1 && dr_addr_scope("2001:db8::1") == 2 && dr_addr_scope("::ffff:127.0.0.1") == 0);

	SECTION("安全：風險分數");
	DrFindings f;
	memset(&f, 0, sizeof f);
	CHECK(dr_risk_score(&f) == 0);
	f.n = 4; f.f = calloc(4, sizeof *f.f);
	f.f[0].sev = DR_SEV_HIGH; f.f[1].sev = DR_SEV_MED; f.f[2].sev = DR_SEV_LOW; f.f[3].sev = DR_SEV_INFO;
	CHECK(dr_risk_score(&f) == 30);   /* 20＋8＋2 */
	f.f[3].sev = DR_SEV_CRIT; f.f[2].sev = DR_SEV_CRIT;
	CHECK(dr_risk_score(&f) == 100);   /* 上限 */
	f.n = 0;
	CHECK(!strcmp(dr_risk_name(0), "低") && !strcmp(dr_risk_name(24), "低") && !strcmp(dr_risk_name(25), "中") && !strcmp(dr_risk_name(50), "高") && !strcmp(dr_risk_name(80), "嚴重"));
	free(f.f);

	SECTION("安全：參數驗證與去識別化");
	CHECK(dr_valid_port("22") && dr_valid_port("8080/tcp") && dr_valid_port("53/udp") && !dr_valid_port("0") && !dr_valid_port("70000") && !dr_valid_port("22; rm -rf /") && !dr_valid_port("") && !dr_valid_port("22/icmp") && !dr_valid_port("abc"));
	CHECK(dr_valid_unit("nginx.service") && dr_valid_unit("user@1000.service") && !dr_valid_unit("a b") && !dr_valid_unit("x;y") && !dr_valid_unit("$(id)") && !dr_valid_unit(""));
	char host[128];
	dr_hostname(host, sizeof host);
	setenv("USER", "tester9", 1);
	char in[400], out[400];
	snprintf(in, sizeof in, "主機 %s 的 %s 從 203.0.113.77 登入，ssh 到 10.2.3.4:22；版本 1.2.3.4.5", host, "tester9");
	dr_anonymize(in, out, sizeof out);
	CHECK(strstr(out, "203.0.113.x") && strstr(out, "10.2.3.x:22") && strstr(out, "（主機）") && !strstr(out, "203.0.113.77") && !strstr(out, "10.2.3.4:22"));
	CHECK(strstr(out, "（使用者）") != NULL);
}

static void write_file(const char *dir, const char *rel, const char *content)
{
	char p[800], cmd[900];
	snprintf(p, sizeof p, "%s/%s", dir, rel);
	snprintf(cmd, sizeof cmd, "mkdir -p \"$(dirname '%s')\"", p);
	if (system(cmd)) {}
	FILE *f = fopen(p, "w");
	if (f) { fputs(content, f); fclose(f); }
}

static void t_scan(void)
{
	SECTION("安全：整體掃描（假根目錄）");
	char root[700];
	fresh_dir("drt-scan");
	snprintf(root, sizeof root, "%s/root", tmpdir);
	char hist[700];
	snprintf(hist, sizeof hist, "%s/hist", tmpdir);
	mkdir(hist, 0700);
	setenv("POMELO_DOCTOR_ROOT", root, 1);
	setenv("POMELO_DOCTOR_DIR", hist, 1);
	setenv("POMELO_DOCTOR_NOSYSTEMD", "1", 1);
	setenv("HOME", tmpdir, 1);
	char *t;
	t = fixture("proc-net-tcp.txt"); write_file(root, "proc/net/tcp", t); free(t);
	t = fixture("proc-net-tcp6.txt"); write_file(root, "proc/net/tcp6", t); free(t);
	t = fixture("proc-net-udp.txt"); write_file(root, "proc/net/udp", t); free(t);
	t = fixture("sshd_config"); write_file(root, "etc/ssh/sshd_config", t); free(t);
	t = fixture("auth-ubuntu2204.log"); write_file(root, "var/log/auth.log", t); free(t);
	write_file(root, "etc/ufw/ufw.conf", "ENABLED=no\n");
	/* 時間：auth.log 是「今年 11 月 14 日」；要讓統計落在 24 小時內，把檔案改成相對於現在的時間 */
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	char log[4096] = "";
	size_t ll = 0;
	for (int i = 0; i < 12; i++) {
		time_t ts = now - 300 + i * 10;
		struct tm x;
		localtime_r(&ts, &x);
		ll += strftime(log + ll, sizeof log - ll, "%b %e %H:%M:%S pc sshd[1]: ", &x);
		ll += snprintf(log + ll, sizeof log - ll, "Failed password for root from 45.148.10.141 port %d ssh2\n", 40000 + i);
	}
	write_file(root, "var/log/auth.log", log);
	mode_t m = umask(0);
	char p[800];
	snprintf(p, sizeof p, "%s/etc", root); chmod(p, 0777);
	umask(m);
	DrSecResult r;
	memset(&r, 0, sizeof r);
	dr_security_scan(&r, DR_SEC_LIGHT);
	int brute = 0, fwn = 0, pub = 0, pw = 0, world = 0;
	for (int i = 0; i < r.f.n; i++) {
		if (!strcmp(r.f.f[i].id, "sec.login.brute")) brute++;
		if (!strcmp(r.f.f[i].id, "sec.fw.none")) fwn++;
		if (!strcmp(r.f.f[i].id, "sec.net.public")) pub++;
		if (!strcmp(r.f.f[i].id, "sec.ssh.password")) pw++;
		if (!strcmp(r.f.f[i].id, "sec.perm.world")) world++;
	}
	printf("  發現：%d 項，風險分數 %d；防火牆 %s；登入日誌來源 %d\n", r.f.n, r.risk, r.fw.kind, r.log_source);
	CHECK(brute == 1 && fwn == 1 && pub == 1 && pw == 1 && world == 1);
	CHECK(r.log_source == 1 && r.ls.brute && r.ls.top_fails == 12);
	CHECK(r.risk > 50);
	/* 防火牆「改系統」預設關閉：主機醫生不自己改，修正動作是「開啟 Pomelo 防火牆」（open pomelo-firewall），不是改系統的動作 */
	for (int i = 0; i < r.f.n; i++) if (!strcmp(r.f.f[i].id, "sec.fw.none")) CHECK(r.f.f[i].sev == DR_SEV_HIGH && !strcmp(r.f.f[i].fix, "open") && !strcmp(r.f.f[i].fix_arg, "pomelo-firewall") && strstr(r.f.f[i].advice, "Pomelo 防火牆") != NULL);
	CHECK(!dr_fw_write());
	CHECK(!strcmp(r.fw.kind, "ufw") && !r.fw.active);
	int listen22 = 0;
	for (int i = 0; i < r.socks.n; i++) if (r.socks.v[i].listen && r.socks.v[i].lport == 22 && r.socks.v[i].scope == 2) listen22++;
	CHECK(listen22 == 1);
	dr_sec_free(&r);
	/* 開旗標（POMELO_DOCTOR_FW_WRITE=1）才有修正動作 */
	setenv("POMELO_DOCTOR_FW_WRITE", "1", 1);
	memset(&r, 0, sizeof r);
	dr_security_scan(&r, DR_SEC_LIGHT);
	CHECK(dr_fw_write());
	for (int i = 0; i < r.f.n; i++) if (!strcmp(r.f.f[i].id, "sec.fw.none")) CHECK(!strcmp(r.f.f[i].fix, "ufw-enable"));
	dr_sec_free(&r);
	unsetenv("POMELO_DOCTOR_FW_WRITE");
	/* 管理員那一份：用 POMELO_DOCTOR_ADMIN 指到本程式的 --admin-scan（假根目錄裡有 shadow 與 sudoers） */
	t = fixture("shadow"); write_file(root, "etc/shadow", t); free(t);
	t = fixture("sudoers"); write_file(root, "etc/sudoers", t); free(t);
	char *buf = NULL; size_t bl = 0;
	FILE *mf = open_memstream(&buf, &bl);
	dr_admin_scan(mf);
	fclose(mf);
	CHECK(strstr(buf, "empty_pw\tguest") && strstr(buf, "nopasswd\talice") && strstr(buf, "nopasswd\t%wheel") && strstr(buf, "expired\toldbob") && strstr(buf, "done\t1"));
	char adm[900];
	snprintf(adm, sizeof adm, "cat '%s/admin.out'", tmpdir);
	write_file(tmpdir, "admin.out", buf);
	free(buf);
	setenv("POMELO_DOCTOR_ADMIN", adm, 1);
	memset(&r, 0, sizeof r);
	dr_security_scan(&r, DR_SEC_LIGHT | DR_SEC_ADMIN);
	int np = 0, ea = 0, ex = 0;
	for (int i = 0; i < r.f.n; i++) { if (!strcmp(r.f.f[i].id, "sec.sudo.nopasswd")) np++; if (!strcmp(r.f.f[i].id, "sec.acct.empty")) ea++; if (!strcmp(r.f.f[i].id, "sec.acct.expired")) ex++; }
	CHECK(np == 1 && ea == 1 && ex == 1);
	for (int i = 0; i < r.f.n; i++) if (!strcmp(r.f.f[i].id, "sec.acct.empty")) CHECK(r.f.f[i].sev == DR_SEV_CRIT && strstr(r.f.f[i].evidence, "guest") != NULL);
	CHECK(r.risk == 100);
	dr_sec_free(&r);
	unsetenv("POMELO_DOCTOR_ADMIN");
	/* 乾淨的系統：風險低 */
	fresh_dir("drt-scan2");
	snprintf(root, sizeof root, "%s/root", tmpdir);
	snprintf(hist, sizeof hist, "%s/hist", tmpdir);
	mkdir(hist, 0700);
	setenv("POMELO_DOCTOR_ROOT", root, 1);
	setenv("POMELO_DOCTOR_DIR", hist, 1);
	t = fixture("sshd_config_secure"); write_file(root, "etc/ssh/sshd_config", t); free(t);
	write_file(root, "etc/ufw/ufw.conf", "ENABLED=yes\n");
	write_file(root, "proc/net/tcp", "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n   0: 0100007F:0CEA 00000000:0000 0A 00000000:00000000 00:00000000 00000000   120        0 11111 1 0000000000000000 100 0 0 10 0\n");
	write_file(root, "var/log/auth.log", "");
	memset(&r, 0, sizeof r);
	dr_security_scan(&r, DR_SEC_LIGHT);
	printf("  乾淨的系統：%d 項，風險分數 %d\n", r.f.n, r.risk);
	CHECK(r.risk < 25 && !r.ls.brute);
	dr_sec_free(&r);
	/* setuid 基準：第一次建立、之後新增的會被抓到 */
	write_file(root, "usr/bin/ping", "x");
	snprintf(p, sizeof p, "%s/usr/bin/ping", root); chmod(p, 04755);
	static char added[20][200];
	CHECK(dr_setuid_compare(hist, added, 20, 1) == -1);   /* 剛建立基準 */
	CHECK(dr_setuid_compare(hist, added, 20, 1) == 0);
	write_file(root, "usr/local/bin/backdoor", "x");
	snprintf(p, sizeof p, "%s/usr/local/bin/backdoor", root); chmod(p, 04755);
	int na = dr_setuid_compare(hist, added, 20, 1);
	CHECK(na == 1 && strstr(added[0], "usr/local/bin/backdoor") != NULL);
	unsetenv("POMELO_DOCTOR_ROOT"); unsetenv("POMELO_DOCTOR_DIR"); unsetenv("POMELO_DOCTOR_NOSYSTEMD");
}

static void t_sample(void)
{
	SECTION("採樣（假根目錄）與通知條件");
	char root[700], hist[700];
	fresh_dir("drt-sample");
	snprintf(root, sizeof root, "%s/root", tmpdir);
	snprintf(hist, sizeof hist, "%s/hist", tmpdir);
	mkdir(hist, 0700);
	setenv("POMELO_DOCTOR_ROOT", root, 1);
	setenv("POMELO_DOCTOR_DIR", hist, 1);
	setenv("POMELO_DOCTOR_NOSYSTEMD", "1", 1);
	setenv("HOME", tmpdir, 1);
	write_file(root, "proc/meminfo", "MemTotal:       16000000 kB\nMemFree:         1000000 kB\nMemAvailable:    4000000 kB\nSwapTotal:       4194304 kB\nSwapFree:        4000000 kB\n");
	write_file(root, "proc/loadavg", "1.50 1.20 1.00 2/300 12345\n");
	write_file(root, "proc/uptime", "7200.50 14000.00\n");
	write_file(root, "proc/mounts", "/dev/sda2 / ext4 rw 0 0\nproc /proc proc rw 0 0\n/dev/loop3 /snap/core squashfs ro 0 0\n/dev/sda2 /var/lib/docker/x ext4 rw 0 0\ntmpfs /run tmpfs rw 0 0\n");
	write_file(root, "sys/class/thermal/thermal_zone0/temp", "61000\n");
	write_file(root, "sys/class/thermal/thermal_zone1/temp", "72500\n");
	write_file(root, "sys/class/power_supply/BAT0/energy_full", "40000000\n");
	write_file(root, "sys/class/power_supply/BAT0/energy_full_design", "50000000\n");
	write_file(root, "var/lib/update-notifier/updates-available", "\n14 updates can be applied immediately.\n3 of these updates are standard security updates.\n");
	write_file(root, "var/lib/dpkg/status", "Package: a\nStatus: install ok installed\n\nPackage: b\nStatus: deinstall ok config-files\n\nPackage: c\nStatus: install ok installed\n");
	mkdir(root, 0700);
	DrConf c;
	dr_conf_default(&c);
	c.names = 0;
	DrSample s;
	dr_sample_collect(&s, &c);
	CHECK(fabs(s.mem_total - 15625) < 1 && fabs(s.mem_avail - 3906.25) < 1 && fabs(s.swap_used - 190.7) < 1 && s.load1 > 1.49 && s.load1 < 1.51);
	CHECK(fabs(s.uptime_s - 7200.5) < 0.01 && fabs(s.temp - 72.5) < 0.01 && fabs(s.bat_health - 80) < 0.01 && s.upd == 14 && s.pkgs == 2);
	CHECK(s.top[0] == 0);   /* 沒開「記錄行程名稱」：不記 */
	printf("  讀到 %d 個掛載點（假根目錄裡的 / 不存在，所以是 0 個）\n", s.nmnt);
	/* 沒有系統日誌可看時 sample_run 仍然成功、寫入一筆 */
	c.notify = 0;
	CHECK(dr_sample_run(&c, 1, 0) == 0);
	DrHist h;
	dr_store_load(hist, &h, 0);
	CHECK(h.ns == 1 && h.s[0].upd == 14);
	dr_hist_free(&h);
	/* 沒到時間就不採樣（排程每天一次、登入 6 小時） */
	CHECK(dr_sample_run(&c, 0, 0) == 0);
	dr_store_load(hist, &h, 0);
	CHECK(h.ns == 1);
	dr_hist_free(&h);
	c.interval = 0;
	CHECK(dr_sample_run(&c, 0, 0) == 0);
	dr_store_load(hist, &h, 0);
	CHECK(h.ns == 1);   /* 關閉採樣：什麼都不做 */
	dr_hist_free(&h);
	c.interval = 2;
	char v[40];
	snprintf(v, sizeof v, "%ld", (long)(time(NULL) - 7 * 3600));
	dr_state_set(hist, "last_sample", v);
	CHECK(dr_sample_run(&c, 0, 0) == 0);   /* 「只在登入時」：排程呼叫不採樣 */
	dr_store_load(hist, &h, 0);
	CHECK(h.ns == 1);
	dr_hist_free(&h);
	CHECK(dr_sample_run(&c, 0, 1) == 0);   /* 登入呼叫：上次是 7 小時前 → 採樣 */
	dr_store_load(hist, &h, 0);
	CHECK(h.ns == 2);
	dr_hist_free(&h);
	CHECK(dr_sample_run(&c, 0, 1) == 0);   /* 剛採過：不重複 */
	dr_store_load(hist, &h, 0);
	CHECK(h.ns == 2);
	dr_hist_free(&h);

	SECTION("通知：條件與節流");
	DrSample bad = mk_sample(time(NULL), 99);
	bad.failed = 2;
	snprintf(bad.failed_names, sizeof bad.failed_names, "nginx,myhobby");
	DrLoginStat ls;
	memset(&ls, 0, sizeof ls);
	ls.brute = 1; ls.top_fails = 40; snprintf(ls.top_ip, sizeof ls.top_ip, "1.2.3.4"); ls.fails_24h = 60;
	DrAlert al[12];
	int n = dr_alerts_from_sample(&bad, NULL, &ls, al, 12);
	int disk = 0, brute = 0, svc = 0, surge = 0;
	for (int i = 0; i < n; i++) { if (!strncmp(al[i].key, "disk:", 5)) disk++; if (!strcmp(al[i].key, "ssh-brute")) brute++; if (!strncmp(al[i].key, "svc:", 4)) svc++; if (!strcmp(al[i].key, "fail-surge")) surge++; }
	CHECK(disk == 1 && brute == 1 && svc == 1 && surge == 0);   /* myhobby 不是重要服務；暴力破解時不再重複發「失敗暴增」 */
	CHECK(strstr(al[0].title, "磁碟快滿了") != NULL && !strcmp(al[0].page, "trend"));
	for (int i = 0; i < n; i++) if (!strcmp(al[i].key, "ssh-brute")) CHECK(!strcmp(al[i].page, "security"));
	ls.brute = 0; ls.fails_24h = 80;
	n = dr_alerts_from_sample(&bad, NULL, &ls, al, 12);
	surge = 0;
	for (int i = 0; i < n; i++) if (!strcmp(al[i].key, "fail-surge")) surge++;
	CHECK(surge == 1);
	DrSample good = mk_sample(time(NULL), 50);
	memset(&ls, 0, sizeof ls);
	CHECK(dr_alerts_from_sample(&good, NULL, &ls, al, 12) == 0);
	time_t t0 = time(NULL);
	CHECK(dr_alert_throttle(hist, "disk:/", t0, 24) == 1);
	CHECK(dr_alert_throttle(hist, "disk:/", t0 + 3600, 24) == 0);
	CHECK(dr_alert_throttle(hist, "disk:/home", t0 + 3600, 24) == 1);   /* 不同問題各自計 */
	CHECK(dr_alert_throttle(hist, "disk:/", t0 + 25 * 3600, 24) == 1);   /* 24 小時後可以再發 */
	CHECK(dr_alert_check(hist, "never", t0, 24) == 1);
	unsetenv("POMELO_DOCTOR_ROOT"); unsetenv("POMELO_DOCTOR_DIR"); unsetenv("POMELO_DOCTOR_NOSYSTEMD");
}

static void t_snap(void)
{
	SECTION("目前狀態收集（假根目錄的 /proc）");
	char root[700];
	fresh_dir("drt-snap");
	snprintf(root, sizeof root, "%s/root", tmpdir);
	setenv("POMELO_DOCTOR_ROOT", root, 1);
	setenv("POMELO_DOCTOR_NOSYSTEMD", "1", 1);
	setenv("POMELO_DOCTOR_FAST", "1", 1);
	write_file(root, "proc/stat", "cpu  1000 0 500 8000 200 0 0 0 0 0\n");
	write_file(root, "proc/meminfo", "MemTotal: 8000000 kB\nMemAvailable: 6000000 kB\nSwapTotal: 0 kB\nSwapFree: 0 kB\n");
	write_file(root, "proc/loadavg", "0.50 0.40 0.30 1/100 5\n");
	write_file(root, "proc/uptime", "100.0 200.0\n");
	write_file(root, "proc/vmstat", "nr_free_pages 1\npswpin 10\npswpout 20\n");
	write_file(root, "proc/pressure/cpu", "some avg10=1.50 avg60=0.00 avg300=0.00 total=0\n");
	write_file(root, "proc/pressure/io", "some avg10=12.25 avg60=0.00 avg300=0.00 total=0\nfull avg10=0.00 avg60=0.00 avg300=0.00 total=0\n");
	write_file(root, "proc/100/stat", "100 (clamscan) S 1 1 1 0 -1 4194560 100 0 0 0 5 5 0 0 20 0 1 0 100 1000000 25000 18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0\n");
	write_file(root, "proc/200/stat", "200 (my (weird) name) S 1 1 1 0 -1 4194560 100 0 0 0 1 1 0 0 20 0 1 0 100 1000000 100000 18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0\n");
	write_file(root, "proc/net/tcp", "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n   0: 0100007F:0CEA 0101A8C0:0050 02 00000000:00000000 00:00000000 00000000   120        0 1 1 0\n   1: 0100007F:0CEB 0101A8C0:0050 02 00000000:00000000 00:00000000 00000000   120        0 2 1 0\n");
	write_file(root, "proc/mounts", "/dev/sda2 / ext4 rw 0 0\n");
	write_file(root, "var/run/reboot-required", "*** System restart required ***\n");
	DrSnap s;
	dr_snap_collect(&s, NULL, 0);
	CHECK(s.mem_total > 7800 && s.mem_total < 7900 && s.mem_avail > 5800 && s.mem_avail < 5900 && s.swap_total == 0);
	CHECK(s.psi_cpu > 1.4 && s.psi_cpu < 1.6 && s.psi_io > 12 && s.psi_io < 12.5 && s.psi_mem < 0);
	CHECK(s.load1 > 0.49 && s.load1 < 0.51 && s.reboot_required == 1 && s.syn_sent == 2 && s.uptime_s == 100.0);
	CHECK(s.nbg == 1 && !strcmp(s.bg[0], "clamscan") && s.bgkind[0] == 's');
	CHECK(s.nmem_p >= 1 && !strcmp(s.top_mem[0].comm, "my (weird) name"));   /* 行程名稱裡有括號也要解析對 */
	CHECK(s.base_boot < 0 && s.base_n == 0);
	/* 有歷史：基準是最近 90 天的中位數 */
	DrHist h = synth(30, 30, 0.5, 0, 0);
	for (int i = 0; i < h.ns; i++) h.s[i].boot_s = 20 + (i % 3);
	dr_snap_collect(&s, &h, 0);
	CHECK(s.base_boot >= 20 && s.base_boot <= 22 && fabs(s.base_mem_avail - 50) < 0.1 && s.base_n == h.ns && s.base_days >= 29);
	dr_hist_free(&h);
	unsetenv("POMELO_DOCTOR_ROOT"); unsetenv("POMELO_DOCTOR_NOSYSTEMD"); unsetenv("POMELO_DOCTOR_FAST");
}

int main(int argc, char **argv)
{
	FIX = argc > 1 ? argv[1] : "test/fixtures";
	setlocale(LC_ALL, "C");
	setenv("TZ", "Asia/Taipei", 1);
	tzset();
	t_store();
	t_trend();
	t_events();
	t_rules();
	t_logs();
	t_sec();
	t_scan();
	t_sample();
	t_snap();
	printf("\n通過 %d 項，失敗 %d 項\n", npass, nfail);
	return nfail ? 1 : 0;
}
