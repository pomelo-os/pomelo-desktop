/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gen-demo.c — 合成的歷史資料（截圖與測試用）：gen-demo 資料夾 [天數=90] [情境=demo|flat|short|noisy]
 * 同時在資料夾下建立假根目錄 root/var/log/dpkg.log（異常日前後有套件變更）。
 * demo 情境：根目錄用量每天長約 0.55 GB（中間清過一次）、第 ~N-19 天起記憶體變緊、核心更新後某天開機從 22 秒變 58 秒、
 * 該日有服務失敗。 */
#ifndef DR_CORE_TEST
#define DR_CORE_TEST
#endif
#include "../doctor.h"
#include <sys/stat.h>

static unsigned rs = 12345;
static double rnd(void) { rs = rs * 1664525u + 1013904223u; return (rs >> 8) / 16777216.0; }
static double nrm(void) { return (rnd() + rnd() + rnd() + rnd() - 2) * 1.7; }

int main(int argc, char **argv)
{
	if (argc < 2) { fprintf(stderr, "用法：gen-demo 資料夾 [天數] [情境]\n"); return 2; }
	int days = argc > 2 ? atoi(argv[2]) : 90;
	const char *sc = argc > 3 ? argv[3] : "demo";
	char d[600];
	snprintf(d, sizeof d, "%s", argv[1]);
	mkdir(d, 0700);
	setenv("POMELO_DOCTOR_DIR", d, 1);
	char p[700];
	snprintf(p, sizeof p, "%s/history.log", d);
	unlink(p);
	time_t now = time(NULL), day0 = dr_day_start(now);
	double G = 1073741824.0;
	double used = 118 * G, home_used = 310 * G;
	int anomaly = days - 19, cleaned = days / 3;
	char dp[700], dpkg[200000] = "";
	size_t dl = 0;
	for (int i = days; i >= 0; i--) {
		time_t day = day0 - (time_t)i * DR_DAY;
		int idx = days - i;
		if (!strcmp(sc, "short") && i > 4) continue;
		if (rnd() < 0.04 && i > 0) continue;   /* 偶爾沒開機 */
		DrSample s;
		memset(&s, 0, sizeof s);
		s.ts = day + 9 * 3600 + (long)(rnd() * 3000);
		double growth = !strcmp(sc, "flat") ? 0.02 : 0.95;
		used += (growth + nrm() * (!strcmp(sc, "noisy") ? 4.0 : 0.12)) * G;
		if (idx == cleaned && !strcmp(sc, "demo")) used -= 16 * G;
		home_used += (0.12 + nrm() * 0.05) * G;
		s.nmnt = 2;
		snprintf(s.mnt[0].path, sizeof s.mnt[0].path, "/");
		s.mnt[0].total = 256 * G; s.mnt[0].avail = 256 * G - used;
		snprintf(s.mnt[1].path, sizeof s.mnt[1].path, "/home");
		s.mnt[1].total = 800 * G; s.mnt[1].avail = 800 * G - home_used;
		s.mem_total = 15700;
		double tight = idx > days - 22 ? (idx - (days - 22)) * 1.1 : 0;   /* 最近三週可用記憶體慢慢變少 */
		s.mem_avail = 15700 * (0.52 + nrm() * 0.03 - tight / 100.0);
		s.swap_total = 4096;
		s.swap_used = 100 + (tight > 0 ? tight * 45 : 0) + rnd() * 40;
		s.ncpu = 8;
		s.load1 = 0.9 + rnd() * 0.8 + (idx == anomaly || idx == anomaly + 1 ? 3.2 : 0);
		s.boot_s = 21.5 + nrm() * 1.8;
		if (idx == anomaly) s.boot_s = 58.4;
		else if (idx > anomaly) s.boot_s = 34.0 + nrm() * 2.5;   /* 之後一直偏慢：裝了 docker 後多了一個服務 */
		if (idx % 3 == 1) s.boot_s = -1;   /* 不是每次採樣都剛好是開機後 */
		s.bat_health = 96.0 - idx * (5.0 / days) + nrm() * 0.15;
		s.temp = 54 + nrm() * 2.5 + (idx % 11 == 0 ? 8 : 0);
		s.upd = (idx % 12) < 5 ? (idx % 12) * 6 : 0;
		if (i == 0) s.upd = 18;
		s.failed = 0;
		s.pkgs = 1850 + idx * 2 + (idx > anomaly ? 40 : 0);
		snprintf(s.kernel, sizeof s.kernel, "%s", idx < anomaly ? "6.8.0-48-generic" : "6.8.0-51-generic");
		if (idx == anomaly || idx == anomaly + 1) { s.failed = 1; snprintf(s.failed_names, sizeof s.failed_names, "snap.firefox.service"); }
		s.risk = 22 + (idx > days - 30 ? 6 : 0) + (int)(rnd() * 4);
		s.uptime_s = 3600 * (1 + rnd() * 20);
		dr_store_add_sample(d, &s);
		/* 每週一次完整體檢 */
		if (idx % 7 == 0 || i == 0) {
			DrCheck c;
			memset(&c, 0, sizeof c);
			c.ts = s.ts + 600;
			int worse = idx > days - 22 ? 1 : 0;
			c.n[0] = 21; c.n[1] = 3; c.n[2] = 2 + worse + (idx > anomaly ? 1 : 0); c.n[3] = (idx == anomaly - 1 || i == 0) ? 1 : 0;
			c.score = dr_score_from(c.n);
			int k = 0;
			if (c.n[3]) { snprintf(c.issue[k].id, 32, "sec.firewall"); c.issue[k].level = 3; snprintf(c.issue[k].title, sizeof c.issue[k].title, "防火牆沒有開"); k++; }
			snprintf(c.issue[k].id, 32, "upd.pending"); c.issue[k].level = 2; snprintf(c.issue[k].title, sizeof c.issue[k].title, "有 %d 個更新還沒安裝", s.upd > 0 ? s.upd : 12); k++;
			if (worse) { snprintf(c.issue[k].id, 32, "perf.mem"); c.issue[k].level = 2; snprintf(c.issue[k].title, sizeof c.issue[k].title, "可用記憶體偏低"); k++; }
			snprintf(c.issue[k].id, 32, "sec.ssh.password"); c.issue[k].level = 2; snprintf(c.issue[k].title, sizeof c.issue[k].title, "SSH 允許用密碼登入"); k++;
			c.nissue = k;
			dr_store_add_check(d, &c);
			DrSec r;
			memset(&r, 0, sizeof r);
			r.ts = c.ts + 60;
			r.score = s.risk;
			r.n[1] = 2; r.n[2] = 3; r.n[3] = 1 + (idx > days - 30);
			snprintf(r.issue[0].id, 32, "sec.ssh.password"); r.issue[0].level = 3; snprintf(r.issue[0].title, sizeof r.issue[0].title, "SSH 允許用密碼登入");
			r.nissue = 1;
			dr_store_add_sec(d, &r);
		}
		/* 套件變更記錄（異常日前後） */
		if (idx >= anomaly - 2 && idx <= anomaly + 1) {
			struct tm tm;
			localtime_r(&day, &tm);
			char ds[32];
			strftime(ds, sizeof ds, "%Y-%m-%d", &tm);
			if (idx == anomaly - 1) {
				dl += snprintf(dpkg + dl, sizeof dpkg - dl, "%s 21:03:11 upgrade linux-image-6.8.0-51-generic:amd64 6.8.0-50.51 6.8.0-51.52\n", ds);
				dl += snprintf(dpkg + dl, sizeof dpkg - dl, "%s 21:03:40 install docker.io:amd64 <none> 26.1.3-0ubuntu1\n", ds);
				dl += snprintf(dpkg + dl, sizeof dpkg - dl, "%s 21:03:41 install containerd:amd64 <none> 1.7.12-0ubuntu4\n", ds);
			}
			if (idx == anomaly) dl += snprintf(dpkg + dl, sizeof dpkg - dl, "%s 08:12:55 upgrade snapd:amd64 2.63+24.04 2.64+24.04\n", ds);
			if (idx == anomaly - 2) dl += snprintf(dpkg + dl, sizeof dpkg - dl, "%s 18:40:02 remove cups-browsed:amd64 2.4.7-1 <none>\n", ds);
		}
	}
	snprintf(dp, sizeof dp, "%s/root/var/log", d);
	char m[700];
	snprintf(m, sizeof m, "%s/root", d); mkdir(m, 0700);
	snprintf(m, sizeof m, "%s/root/var", d); mkdir(m, 0700);
	mkdir(dp, 0700);
	snprintf(p, sizeof p, "%s/dpkg.log", dp);
	FILE *f = fopen(p, "w");
	if (f) { fputs(dpkg, f); fclose(f); }
	{
		DrItem it[4];
		memset(it, 0, sizeof it);
		snprintf(it[0].id, 32, "sec.firewall"); it[0].level = 3; snprintf(it[0].title, sizeof it[0].title, "防火牆沒有開，有 3 個服務對外開放");
		snprintf(it[0].detail, sizeof it[0].detail, "ssh（22）、nginx（80）、postgres（5432）可以從別的電腦連進來。");
		snprintf(it[0].advice, sizeof it[0].advice, "開啟防火牆，只放行需要的服務。"); snprintf(it[0].fix, 32, "sec.ufw"); snprintf(it[0].fix_label, 64, "開啟防火牆");
		snprintf(it[1].id, 32, "sec.ssh.password"); it[1].level = 2; snprintf(it[1].title, sizeof it[1].title, "SSH 允許用密碼登入");
		snprintf(it[1].advice, sizeof it[1].advice, "改用金鑰登入比較安全，密碼容易被一直猜。");
		snprintf(it[2].id, 32, "upd.pending"); it[2].level = 2; snprintf(it[2].title, sizeof it[2].title, "有 18 個更新還沒安裝（其中 4 個是安全性更新）");
		snprintf(it[2].advice, sizeof it[2].advice, "安裝更新可以修補已知的漏洞。"); snprintf(it[2].fix, 32, "upd.open"); snprintf(it[2].fix_label, 64, "開啟軟體更新");
		snprintf(it[3].id, 32, "perf.mem"); it[3].level = 2; snprintf(it[3].title, sizeof it[3].title, "可用記憶體偏低（19%）");
		snprintf(it[3].advice, sizeof it[3].advice, "關掉不用的程式，或看看是不是有程式一直吃記憶體。");
		dr_store_save_items(d, it, 4, now - 600);
	}
	DrHist h;
	dr_store_load(d, &h, 0);
	printf("寫入 %d 筆採樣、%d 筆體檢、%d 筆安全\n", h.ns, h.nc, h.nr);
	dr_hist_free(&h);
	return 0;
}
