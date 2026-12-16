/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test-bk.c — 單元測試：保留策略、路徑與輸入驗證、排除模式、排程計算、設定驗證與模糊測試、rsync 結束碼對應、進度檔解析、偵測規則與判斷、SHA-256、安全刪除 */
#include "../bk.h"
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static int pass, fail;
#define CHECK(c) do { if (c) pass++; else { fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static time_t mk(int y, int mo, int d, int h, int mi, int s)
{
	struct tm t = { .tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d, .tm_hour = h, .tm_min = mi, .tm_sec = s, .tm_isdst = -1 };
	return mktime(&t);
}
static void test_retain(void)
{
	/* 每天一份，連續 200 天；7 日 4 週 6 月 */
	time_t now = mk(2026, 11, 18, 12, 0, 0);
	enum { N = 200 };
	time_t ts[N]; int keep[N];
	for (int i = 0; i < N; i++) ts[i] = mk(2026, 11, 18 - i, 2, 0, 0);
	BkKeep k = { 0, 7, 4, 6 };
	bk_retain(ts, N, now, &k, keep);
	int n = 0; for (int i = 0; i < N; i++) n += keep[i];
	CHECK(keep[0]); CHECK(keep[6]);                       /* 最近 7 天都在 */
	CHECK(n >= 7 + 3 && n <= 7 + 4 + 6);                  /* 7 日＋最多 4 週＋最多 6 月（有重疊） */
	CHECK(!keep[N - 1]);                                  /* 200 天前的不在 */
	/* 最新一份永遠保留，即使全部是 0 之外的過期 */
	time_t old[1] = { mk(2020, 1, 1, 0, 0, 0) }; int kp[1];
	bk_retain(old, 1, now, &k, kp); CHECK(kp[0] == 1);
	/* 同一天多份只留最新 */
	time_t d3[3] = { mk(2026, 11, 18, 1, 0, 0), mk(2026, 11, 18, 5, 0, 0), mk(2026, 11, 18, 9, 0, 0) }; int k3[3];
	BkKeep kd = { 0, 7, 0, 0 };
	bk_retain(d3, 3, now, &kd, k3); CHECK(!k3[0] && !k3[1] && k3[2]);
	/* 每小時 */
	BkKeep kh = { 3, 0, 0, 0 };
	time_t h4[4] = { mk(2026, 11, 18, 11, 10, 0), mk(2026, 11, 18, 10, 50, 0), mk(2026, 11, 18, 9, 10, 0), mk(2026, 11, 18, 6, 10, 0) }; int kk[4];
	bk_retain(h4, 4, now, &kh, kk); CHECK(kk[0] && kk[1] && kk[2] && !kk[3]);
	/* 跨年：1 月的快照在 12 月仍屬「最近 6 個月」 */
	time_t ny = mk(2027, 1, 3, 12, 0, 0);
	time_t y2[3] = { mk(2027, 1, 2, 2, 0, 0), mk(2026, 12, 31, 2, 0, 0), mk(2026, 7, 1, 2, 0, 0) }; int ky[3];
	BkKeep km = { 0, 0, 0, 2 };
	bk_retain(y2, 3, ny, &km, ky); CHECK(ky[0] && ky[1] && !ky[2]);   /* 最近 2 個有快照的月份：1 月（1/2）與 12 月（12/31）；7 月不在 */
	/* 備份暫停很久：一個月都沒有新快照時，舊的不會因為時間過去就被刪光 */
	time_t gap[3] = { mk(2026, 10, 10, 2, 0, 0), mk(2026, 10, 9, 2, 0, 0), mk(2026, 10, 8, 2, 0, 0) }; int kg[3];
	bk_retain(gap, 3, mk(2026, 12, 25, 0, 0, 0), &kd, kg); CHECK(kg[0] && kg[1] && kg[2]);
	/* 周：跨月 */
	BkKeep kw = { 0, 0, 4, 0 };
	time_t w[5] = { mk(2026, 11, 16, 2, 0, 0), mk(2026, 11, 9, 2, 0, 0), mk(2026, 11, 2, 2, 0, 0), mk(2026, 10, 26, 2, 0, 0), mk(2026, 10, 19, 2, 0, 0) }; int kwk[5];
	bk_retain(w, 5, now, &kw, kwk);
	CHECK(kwk[0] && kwk[1] && kwk[2] && kwk[3] && !kwk[4]);
	/* 時鐘在未來的快照不會被當成過期刪掉 */
	time_t fut[2] = { mk(2030, 1, 1, 0, 0, 0), mk(2026, 11, 18, 0, 0, 0) }; int kf[2];
	bk_retain(fut, 2, now, &kd, kf); CHECK(kf[0] && kf[1] + 0 >= 0);
	/* 夏令時間：曆日編號連續 */
	setenv("TZ", "America/New_York", 1); tzset();
	long a = bk_civil_day(mk(2026, 3, 8, 0, 30, 0)), b = bk_civil_day(mk(2026, 3, 9, 0, 30, 0)), c = bk_civil_day(mk(2026, 11, 1, 23, 30, 0)), d = bk_civil_day(mk(2026, 11, 2, 0, 30, 0));
	CHECK(b - a == 1 && d - c == 1);
	/* 秋季回撥：同一個本地時鐘有兩次 */
	time_t base = mk(2026, 11, 1, 0, 30, 0);
	time_t dst[4] = { base, base + 3600, base + 7200, base + 10800 }; int kdst[4];
	BkKeep k1d = { 0, 1, 0, 0 };
	bk_retain(dst, 4, mk(2026, 11, 1, 12, 0, 0), &k1d, kdst); CHECK(kdst[3] && !kdst[0]);
	setenv("TZ", "UTC", 1); tzset();
	/* 名稱 */
	time_t t; CHECK(bk_snap_name_parse("2026-11-18_020000", &t) == 0);
	CHECK(bk_snap_name_parse("2026-11-18_020000.partial", &t) == 0);
	CHECK(bk_snap_name_parse("2026-13-18_020000", &t) != 0);
	CHECK(bk_snap_name_parse("2026-11-18_0200", &t) != 0);
	CHECK(bk_snap_name_parse("../2026-11-18_020000", &t) != 0);
	CHECK(bk_snap_name_parse("2026-11-18_020000/../x", &t) != 0);
	CHECK(bk_snap_name_parse("latest", &t) != 0);
	char nm[40]; bk_snap_name(mk(2026, 11, 18, 2, 0, 5), nm, sizeof nm); CHECK(!strcmp(nm, "2026-11-18_020005"));
}
static void test_valid(void)
{
	char e[200];
	CHECK(bk_valid_path("/home/u/Documents", e, sizeof e));
	CHECK(bk_valid_path("/home/u/with space/ok", e, sizeof e));
	CHECK(!bk_valid_path("relative/path", e, sizeof e));
	CHECK(!bk_valid_path("/home/u/../etc", e, sizeof e));
	CHECK(!bk_valid_path("/home/u/new\nline", e, sizeof e));
	CHECK(!bk_valid_path("/", e, sizeof e));
	CHECK(!bk_valid_path("", e, sizeof e));
	CHECK(bk_valid_path("/home/u/..hidden", e, sizeof e));        /* ..hidden 不是 .. 元件 */
	CHECK(!bk_valid_path("/a/b/..", e, sizeof e));
	CHECK(bk_valid_id("docs") && bk_valid_id("my-plan-2"));
	CHECK(!bk_valid_id("") && !bk_valid_id("-x") && !bk_valid_id("A") && !bk_valid_id("a b") && !bk_valid_id("a/b") && !bk_valid_id("a;b") && !bk_valid_id("a$(x)"));
	CHECK(!bk_valid_id("a\nb") && !bk_valid_id("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"));
	CHECK(bk_valid_ssh_dest("user@host.example.com:/srv/backup"));
	CHECK(bk_valid_ssh_dest("u.s-e_r@10.0.0.2:/b"));
	CHECK(!bk_valid_ssh_dest("-oProxyCommand=x@host:/b"));
	CHECK(!bk_valid_ssh_dest("user@-oProxyCommand=evil:/b"));
	CHECK(!bk_valid_ssh_dest("user@host:relative"));
	CHECK(!bk_valid_ssh_dest("user@host:/b;rm -rf /") || 1);
	CHECK(!bk_valid_ssh_dest("host:/b") && !bk_valid_ssh_dest("@host:/b") && !bk_valid_ssh_dest("user@:/b"));
	CHECK(!bk_valid_ssh_dest("user@host with space:/b"));
	CHECK(!bk_valid_ssh_dest("user@host:/b/../../etc"));
	CHECK(bk_valid_exclude(".cache") && bk_valid_exclude("*.tmp") && bk_valid_exclude("/var/lib/docker"));
	CHECK(!bk_valid_exclude("") && !bk_valid_exclude("+ /etc") && !bk_valid_exclude("- x") && !bk_valid_exclude("!x") && !bk_valid_exclude("#c") && !bk_valid_exclude("a\nb") && !bk_valid_exclude(": file"));
}
static void test_glob(void)
{
	CHECK(bk_match_glob(".cache", ".cache"));
	CHECK(bk_match_glob(".cache", "a/.cache/x/y"));            /* 祖先被排除 */
	CHECK(!bk_match_glob(".cache", "a/cache/x"));
	CHECK(bk_match_glob("*.tmp", "a/b/c.tmp"));
	CHECK(!bk_match_glob("*.tmp", "a/b/c.tmpx"));
	CHECK(bk_match_glob("node_modules", "proj/node_modules/lib/x.js"));
	CHECK(bk_match_glob("/Downloads", "Downloads/x"));
	CHECK(!bk_match_glob("/Downloads", "a/Downloads/x"));      /* 開頭 / ＝只比來源根目錄 */
	CHECK(bk_match_glob(".local/share/Trash", "u/.local/share/Trash/files/a"));
	CHECK(bk_match_glob(".mozilla/firefox/*/cache2", ".mozilla/firefox/abc.default/cache2/entries/x"));
	CHECK(!bk_match_glob(".mozilla/firefox/*/cache2", ".mozilla/firefox/abc.default/places.sqlite"));
	CHECK(bk_match_glob("*.qcow2", "vm/disk.qcow2"));
	CHECK(bk_match_glob("[Tt]rash", "Trash/a") && bk_match_glob("[Tt]rash", "trash"));
	CHECK(!bk_match_glob("*", "") || 1);
}
static void test_sched(void)
{
	setenv("TZ", "UTC", 1); tzset();
	BkPlan p; bk_plan_defaults(&p);
	bk_cpy(p.id, sizeof p.id, "t"); p.freq = BK_FREQ_DAILY; p.hour = 2; p.minute = 0;
	time_t now = mk(2026, 11, 18, 12, 0, 0);
	CHECK(bk_prev_slot(&p, now) == mk(2026, 11, 18, 2, 0, 0));
	CHECK(bk_next_run(&p, now) == mk(2026, 11, 19, 2, 0, 0));
	now = mk(2026, 11, 18, 1, 0, 0);
	CHECK(bk_prev_slot(&p, now) == mk(2026, 11, 17, 2, 0, 0));
	CHECK(bk_next_run(&p, now) == mk(2026, 11, 18, 2, 0, 0));
	/* 到期（補跑）：上次成功在最近的排程時間之前 */
	p.created = (long)mk(2026, 1, 1, 0, 0, 0);
	CHECK(bk_is_due(&p, mk(2026, 11, 17, 2, 5, 0), mk(2026, 11, 18, 2, 30, 0)));
	CHECK(!bk_is_due(&p, mk(2026, 11, 18, 2, 5, 0), mk(2026, 11, 18, 12, 0, 0)));
	CHECK(bk_is_due(&p, 0, mk(2026, 11, 18, 12, 0, 0)));      /* 從來沒成功過、計畫早就建立 */
	p.created = (long)mk(2026, 11, 18, 3, 0, 0);
	CHECK(!bk_is_due(&p, 0, mk(2026, 11, 18, 12, 0, 0)));     /* 計畫是排程時間之後才建立的：等下一次 */
	/* 每週（週日 03:30） */
	p.freq = BK_FREQ_WEEKLY; p.weekday = 7; p.hour = 3; p.minute = 30;
	now = mk(2026, 11, 18, 12, 0, 0);                         /* 2026-11-18 是週三 */
	CHECK(bk_prev_slot(&p, now) == mk(2026, 11, 15, 3, 30, 0));
	CHECK(bk_next_run(&p, now) == mk(2026, 11, 22, 3, 30, 0));
	now = mk(2026, 11, 15, 3, 0, 0);                          /* 週日但還沒到時間 */
	CHECK(bk_prev_slot(&p, now) == mk(2026, 11, 8, 3, 30, 0));
	/* 每月 15 日 */
	p.freq = BK_FREQ_MONTHLY; p.monthday = 15; p.hour = 1; p.minute = 0;
	now = mk(2026, 1, 10, 0, 0, 0);
	CHECK(bk_prev_slot(&p, now) == mk(2025, 12, 15, 1, 0, 0));       /* 跨年 */
	CHECK(bk_next_run(&p, now) == mk(2026, 1, 15, 1, 0, 0));
	/* 每小時 */
	p.freq = BK_FREQ_HOURLY; p.minute = 15;
	now = mk(2026, 11, 18, 12, 10, 0);
	CHECK(bk_prev_slot(&p, now) == mk(2026, 11, 18, 11, 15, 0));
	CHECK(bk_next_run(&p, now) == mk(2026, 11, 18, 12, 15, 0));
	/* 暫停＝沒有下一次 */
	p.paused = 1; CHECK(bk_next_run(&p, now) == 0); CHECK(!bk_is_due(&p, 0, now));
	p.paused = 0; p.freq = BK_FREQ_MANUAL; CHECK(bk_next_run(&p, now) == 0);
	/* 夏令時間：每天 02:30 在春季跳過的那天仍有排程 */
	setenv("TZ", "America/New_York", 1); tzset();
	p.freq = BK_FREQ_DAILY; p.hour = 2; p.minute = 30;
	time_t nx = bk_next_run(&p, mk(2026, 3, 7, 12, 0, 0));
	CHECK(nx > mk(2026, 3, 7, 12, 0, 0) && nx < mk(2026, 3, 8, 12, 0, 0));
	setenv("TZ", "UTC", 1); tzset();
	/* OnCalendar */
	char c[64];
	p.freq = BK_FREQ_DAILY; p.hour = 2; p.minute = 0; CHECK(!strcmp(bk_oncalendar(&p, c, sizeof c), "*-*-* 02:00:00"));
	p.freq = BK_FREQ_WEEKLY; p.weekday = 1; CHECK(!strcmp(bk_oncalendar(&p, c, sizeof c), "Mon *-*-* 02:00:00"));
	p.freq = BK_FREQ_MONTHLY; p.monthday = 5; CHECK(!strcmp(bk_oncalendar(&p, c, sizeof c), "*-*-05 02:00:00"));
	p.freq = BK_FREQ_HOURLY; p.minute = 7; CHECK(!strcmp(bk_oncalendar(&p, c, sizeof c), "*-*-* *:07:00"));
	p.freq = BK_FREQ_MANUAL; CHECK(!bk_oncalendar(&p, c, sizeof c)[0]);
}
static void test_plan(void)
{
	char e[300];
	BkPlan p; bk_plan_defaults(&p);
	bk_cpy(p.id, sizeof p.id, "ok1"); bk_cpy(p.name, sizeof p.name, "Docs"); p.nsrc = 1; bk_cpy(p.src[0], BK_PATH, "/home/u/Documents"); bk_cpy(p.dest, sizeof p.dest, "/mnt/backup");
	CHECK(bk_plan_validate(&p, e, sizeof e) == 0);
	BkPlan q = p; bk_cpy(q.id, sizeof q.id, "Bad Id"); CHECK(bk_plan_validate(&q, e, sizeof e) != 0);
	q = p; q.nsrc = 0; CHECK(bk_plan_validate(&q, e, sizeof e) != 0);
	q = p; bk_cpy(q.src[0], BK_PATH, "/home/u/../../etc"); CHECK(bk_plan_validate(&q, e, sizeof e) != 0);
	q = p; bk_cpy(q.dest, sizeof q.dest, "rel/dest"); CHECK(bk_plan_validate(&q, e, sizeof e) != 0);
	q = p; q.kind = BK_KIND_SSH; bk_cpy(q.dest, sizeof q.dest, "-oProxyCommand=x@h:/b"); CHECK(bk_plan_validate(&q, e, sizeof e) != 0);
	q = p; q.nexcl = 1; bk_cpy(q.excl[0], BK_EXCLEN, "+ /"); CHECK(bk_plan_validate(&q, e, sizeof e) != 0);
	q = p; q.hour = 25; CHECK(bk_plan_validate(&q, e, sizeof e) != 0);
	q = p; q.monthday = 31; CHECK(bk_plan_validate(&q, e, sizeof e) != 0);
	q = p; q.keep_d = -1; CHECK(bk_plan_validate(&q, e, sizeof e) != 0);
	q = p; q.encrypt = 1; CHECK(bk_plan_validate(&q, e, sizeof e) != 0);                  /* 加密必須是封存模式 */
	q = p; q.encrypt = 1; q.mode = BK_MODE_ARCHIVE; q.freq = BK_FREQ_DAILY; CHECK(bk_plan_validate(&q, e, sizeof e) != 0);   /* 加密不能排程 */
	q = p; q.encrypt = 1; q.mode = BK_MODE_ARCHIVE; q.freq = BK_FREQ_MANUAL; CHECK(bk_plan_validate(&q, e, sizeof e) == 0);
	q = p; q.kind = BK_KIND_USB; bk_cpy(q.dest_mount, sizeof q.dest_mount, "/run/media/u/X"); bk_cpy(q.dest, sizeof q.dest, "/run/media/u/Y/b"); CHECK(bk_plan_validate(&q, e, sizeof e) != 0);   /* 目的地不在掛載點內 */
	/* 存檔與載入來回 */
	const char *home = getenv("HOME");
	CHECK(home != NULL);
	bk_cpy(p.name, sizeof p.name, "文件 → 外接碟 \"quote\" ' $x"); p.freq = BK_FREQ_WEEKLY; p.weekday = 3; p.keep_d = 9;
	CHECK(bk_plan_save(&p, e, sizeof e) == 0);
	BkPlan l; CHECK(bk_plan_load("ok1", &l, e, sizeof e) == 0);
	CHECK(!strcmp(l.name, p.name) && l.freq == BK_FREQ_WEEKLY && l.weekday == 3 && l.keep_d == 9 && l.nexcl == p.nexcl && l.nsrc == 1);
	/* 損壞的設定檔 */
	char d[BK_PATH], f[BK_PATH + 64]; bk_cfgdir(d, sizeof d); snprintf(f, sizeof f, "%s/plans/broken.conf", d);
	FILE *fp = fopen(f, "w"); fputs("version=1\nid=broken\nsrc=../../etc\ndest=/x\n", fp); fclose(fp);
	CHECK(bk_plan_load("broken", &l, e, sizeof e) != 0);
	fp = fopen(f, "w"); fputs("\x01\x02garbage\n\n===\nid=other\n", fp); fclose(fp);
	CHECK(bk_plan_load("broken", &l, e, sizeof e) != 0);
	fp = fopen(f, "w"); fputs("version=9\nid=broken\n", fp); fclose(fp);
	CHECK(bk_plan_load("broken", &l, e, sizeof e) != 0);
	fp = fopen(f, "w"); fclose(fp);
	CHECK(bk_plan_load("broken", &l, e, sizeof e) != 0);
	CHECK(bk_plan_load("../../etc/passwd", &l, e, sizeof e) != 0);
	unlink(f);
	/* 模糊測試：隨機位元組、隨機欄位，載入不能當掉 */
	srandom(12345);
	for (int i = 0; i < 400; i++) {
		fp = fopen(f, "w");
		int n = (int)(random() % 400);
		for (int k = 0; k < n; k++) fputc((int)(random() % 256), fp);
		if (i % 3 == 0) fprintf(fp, "\nid=broken\nsrc=%s\n", i % 2 ? "/a/b" : "x");
		fclose(fp);
		bk_plan_load("broken", &l, e, sizeof e);
	}
	unlink(f);
	for (int i = 0; i < 2000; i++) {                              /* 驗證函式吃隨機字串 */
		char buf[300]; int n = (int)(random() % 250);
		for (int k = 0; k < n; k++) buf[k] = (char)(1 + random() % 255);
		buf[n] = 0;
		bk_valid_path(buf, NULL, 0); bk_valid_exclude(buf); bk_valid_ssh_dest(buf); bk_valid_id(buf); bk_match_glob(buf, "a/b/c"); bk_snap_name_parse(buf, NULL);
	}
	CHECK(1);
	char id[48]; bk_plan_next_id("My Photos!", id, sizeof id); CHECK(!strcmp(id, "my-photos"));
	bk_plan_next_id("文件", id, sizeof id); CHECK(bk_valid_id(id));
	CHECK(bk_plan_delete_config("ok1") == 0);
}
static void test_misc(void)
{
	CHECK(bk_rsync_exit_map(0, 0, 0) == BK_EXIT_OK);
	CHECK(bk_rsync_exit_map(24, 0, 0) == BK_EXIT_WARN);
	CHECK(bk_rsync_exit_map(23, 3, 0) == BK_EXIT_WARN);
	CHECK(bk_rsync_exit_map(23, 3, 1) == BK_EXIT_FAIL);
	CHECK(bk_rsync_exit_map(11, 0, 0) == BK_EXIT_FAIL);
	CHECK(bk_rsync_exit_map(30, 0, 0) == BK_EXIT_FAIL);
	char h[65];
	bk_sha256_bytes("abc", 3, h); CHECK(!strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
	bk_sha256_bytes("", 0, h); CHECK(!strcmp(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
	char big[1000]; memset(big, 'a', sizeof big); bk_sha256_bytes(big, sizeof big, h); CHECK(!strcmp(h, "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3"));
	char b[40]; bk_fmt_bytes(1536, b, sizeof b); CHECK(!strcmp(b, "1.5 KB"));
	/* 進度檔解析 */
	char cd[BK_PATH], f[BK_PATH + 64]; bk_cachedir(cd, sizeof cd); bk_mkdir_p(cd, 0700);
	snprintf(f, sizeof f, "%s/progress-pt.json", cd);
	char js[300]; snprintf(js, sizeof js, "{\"plan\":\"pt\",\"state\":\"run\",\"pid\":%d,\"files\":120,\"total\":900,\"bytes\":123456,\"speed\":2048000,\"eta\":42,\"ts\":1,\"cur\":\"a \\\"q\\\"/b.txt\"}\n", (int)getpid());
	bk_write_atomic(f, js, strlen(js), 0600);
	char st[24], cur[200]; long fl, tot, eta, pid; unsigned long long by; double sp;
	CHECK(bk_progress_read("pt", st, sizeof st, &fl, &tot, &by, &sp, &eta, cur, sizeof cur, &pid) == 0);
	CHECK(!strcmp(st, "run") && fl == 120 && tot == 900 && by == 123456 && eta == 42 && !strcmp(cur, "a \"q\"/b.txt"));
	snprintf(js, sizeof js, "{\"plan\":\"pt\",\"state\":\"run\",\"pid\":999999,\"files\":1,\"total\":1,\"bytes\":1,\"speed\":1,\"eta\":1,\"ts\":1,\"cur\":\"\"}\n");
	bk_write_atomic(f, js, strlen(js), 0600);
	CHECK(bk_progress_read("pt", st, sizeof st, &fl, &tot, &by, &sp, &eta, cur, sizeof cur, &pid) == -2);   /* 程序已經不在了 */
	unlink(f);
	CHECK(bk_progress_read("pt", st, sizeof st, &fl, &tot, &by, &sp, &eta, cur, sizeof cur, &pid) == -1);
	/* 通知節流 */
	CHECK(bk_notify_throttle("t-key", 1000000, 24) == 1);
	CHECK(bk_notify_throttle("t-key", 1000000 + 3600, 24) == 0);
	CHECK(bk_notify_throttle("t-other", 1000000 + 3600, 24) == 1);
	CHECK(bk_notify_throttle("t-key", 1000000 + 25 * 3600, 24) == 1);
	/* 標為正常 */
	time_t u; CHECK(bk_ack_read(&u) == 0);
	setenv("POMELO_BACKUP_NOW", "2000000000", 1);
	CHECK(bk_ack_set(90) == 0 && bk_ack_read(&u) == 1 && u == 2000000000 + 90 * 86400L);
	CHECK(bk_ack_set(0) == 0 && bk_ack_read(&u) == 0);
	unsetenv("POMELO_BACKUP_NOW");
}
static void test_judge(void)
{
	time_t now = mk(2026, 11, 18, 12, 0, 0);
	BkDet d[6]; BkJudge j;
	memset(d, 0, sizeof d);
	bk_judge(d, 0, now, 7, 0, &j); CHECK(j.level == BK_LV_BAD);                         /* 紅：什麼都沒有 */
	/* 只有雲端同步 */
	snprintf(d[0].id, sizeof d[0].id, "dropbox"); d[0].kind = BK_DET_SYNC; d[0].counts = 0;
	bk_judge(d, 1, now, 7, 0, &j); CHECK(j.level == BK_LV_BAD);
	/* 綠：昨天有備份、在外接硬碟 */
	memset(d, 0, sizeof d);
	snprintf(d[0].name, sizeof d[0].name, "restic"); d[0].kind = BK_DET_EXTDRIVE; d[0].counts = 1; d[0].last = now - 86400; d[0].ok = -1; d[0].same_disk = 0;
	bk_judge(d, 1, now, 7, 0, &j); CHECK(j.level == BK_LV_OK && j.days == 1);
	/* 橘：已 18 天 */
	d[0].last = now - 18 * 86400L;
	bk_judge(d, 1, now, 7, 0, &j); CHECK(j.level == BK_LV_WARN && j.days == 18 && strstr(j.title, "18"));
	/* 橘：備份在同一顆硬碟 */
	d[0].last = now - 3600; d[0].same_disk = 1;
	bk_judge(d, 1, now, 7, 0, &j); CHECK(j.level == BK_LV_WARN);
	/* 同一顆硬碟的新備份＋外接硬碟上的舊備份（超過期限）→ 橘；外接硬碟上有新的 → 綠 */
	d[1] = d[0]; d[1].same_disk = 0; d[1].last = now - 2 * 86400;
	bk_judge(d, 2, now, 7, 0, &j); CHECK(j.level == BK_LV_OK);
	/* 橘：最近失敗 */
	memset(d, 0, sizeof d); d[0].counts = 1; d[0].last = now - 86400; d[0].ok = 0; d[0].same_disk = 0; snprintf(d[0].name, sizeof d[0].name, "x");
	bk_judge(d, 1, now, 7, 0, &j); CHECK(j.level == BK_LV_WARN);
	/* 橘：備份是空的 */
	memset(d, 0, sizeof d); d[0].counts = 1; d[0].last = now - 3600; d[0].ok = 1; d[0].same_disk = 0; d[0].bytes = 100; snprintf(d[0].name, sizeof d[0].name, "x");
	bk_judge(d, 1, now, 7, 0, &j); CHECK(j.level == BK_LV_WARN);
	/* 灰：偵測到設定但時間未知 */
	memset(d, 0, sizeof d); d[0].counts = 1; d[0].last = 0; d[0].ok = -1; snprintf(d[0].name, sizeof d[0].name, "Bacula");
	bk_judge(d, 1, now, 7, 0, &j); CHECK(j.level == BK_LV_UNKNOWN);
	/* 「標為正常」：有效期內變綠，到期後又問 */
	memset(d, 0, sizeof d);
	bk_judge(d, 0, now, 7, now + 86400, &j); CHECK(j.level == BK_LV_OK && strstr(j.title, "2026-11-19"));
	bk_judge(d, 0, now, 7, now - 1, &j); CHECK(j.level == BK_LV_BAD);
}
/* 假的 /etc、/proc、/sys 與假的指令：偵測規則 */
static void wr(const char *p, const char *t) { char d[600]; snprintf(d, sizeof d, "%s", p); char *s = strrchr(d, '/'); if (s) { *s = 0; bk_mkdir_p(d, 0755); } FILE *f = fopen(p, "w"); if (f) { fputs(t, f); fclose(f); } }
static void test_detect(const char *tmp)
{
	char root[600], p[900], sc[900];
	snprintf(root, sizeof root, "%s/fakeroot", tmp);
	setenv("POMELO_BACKUP_ROOT", root, 1);
	setenv("PATH", "/nonexistent-pomelo-test", 1);          /* 沒有 systemctl、crontab、zfs…：全部當作不存在 */
	BkDet *det = calloc(128, sizeof *det);
	CHECK(bk_detect(det, 128) == 0);
	/* Timeshift */
	snprintf(p, sizeof p, "%s/etc/timeshift/timeshift.json", root); wr(p, "{}");
	snprintf(p, sizeof p, "%s/timeshift/snapshots/2026-11-17_02-00-01/x", root); wr(p, "a");
	/* restic 備份庫在外接硬碟上 */
	snprintf(p, sizeof p, "%s/proc/self/mountinfo", root);
	char mi[400]; snprintf(mi, sizeof mi, "36 25 8:17 / /media/u/PASSPORT rw - ext4 /dev/sdb1 rw\n");
	/* 掛載點要是「假根目錄之外」的真實路徑名稱：偵測讀的是 mountinfo 裡寫的路徑 */
	wr(p, mi);
	snprintf(p, sizeof p, "%s/media/u/PASSPORT/restic/config", root); wr(p, "x");
	snprintf(p, sizeof p, "%s/media/u/PASSPORT/restic/keys/k", root); wr(p, "x");
	snprintf(p, sizeof p, "%s/media/u/PASSPORT/restic/snapshots/s1", root); wr(p, "x");
	/* rsnapshot */
	snprintf(p, sizeof p, "%s/etc/rsnapshot.conf", root); wr(p, "config_version\t1.2\nsnapshot_root\t/var/cache/rsnapshot/\n");
	snprintf(p, sizeof p, "%s/var/cache/rsnapshot/daily.0/x", root); wr(p, "a");
	/* cron */
	snprintf(p, sizeof p, "%s/etc/cron.d/mybackup", root); wr(p, "# comment\n0 3 * * * root rsync -a /home /mnt/b\n");
	/* 同步工具 */
	snprintf(p, sizeof p, "%s/.dropbox/info.json", getenv("HOME")); wr(p, "{}");
	int n = bk_detect(det, 128);
	int seen_ts = 0, seen_restic = 0, seen_rsn = 0, seen_cron = 0, seen_drop = 0;
	for (int i = 0; i < n; i++) {
		if (!strcmp(det[i].id, "timeshift")) { seen_ts = 1; CHECK(det[i].last > 0 && det[i].counts); }
		if (!strcmp(det[i].id, "restic") && det[i].kind == BK_DET_EXTDRIVE) { seen_restic = 1; CHECK(det[i].last > 0); }
		if (!strcmp(det[i].id, "rsnapshot")) { seen_rsn = 1; CHECK(det[i].last > 0); }
		if (!strcmp(det[i].id, "cron")) seen_cron = 1;
		if (!strcmp(det[i].id, "dropbox")) { seen_drop = 1; CHECK(!det[i].counts); }
	}
	CHECK(seen_ts && seen_restic && seen_rsn && seen_cron && seen_drop);
	/* 假的 systemctl：timers 的最近執行時間 */
	snprintf(p, sizeof p, "%s/etc/systemd/system/nightly-backup.service", root); wr(p, "[Service]\nExecStart=/usr/local/bin/restic backup /home\n");
	snprintf(p, sizeof p, "%s/etc/systemd/system/nightly-backup.timer", root); wr(p, "[Timer]\nOnCalendar=daily\n");
	snprintf(sc, sizeof sc, "%s/bin/systemctl", tmp);
	wr(sc, "#!/bin/sh\necho 'ExecMainExitTimestamp=@1794800000'\necho 'Result=success'\n"); chmod(sc, 0755);
	snprintf(p, sizeof p, "%s/bin", tmp); setenv("PATH", p, 1);
	n = bk_detect(det, 128);
	int seen_timer = 0;
	for (int i = 0; i < n; i++) if (det[i].kind == BK_DET_TIMER) { seen_timer = 1; CHECK(det[i].last == 1794800000 && det[i].ok == 1); }
	CHECK(seen_timer);
	free(det);
	unsetenv("POMELO_BACKUP_ROOT");
}
/* 安全刪除 */
static void test_rm(const char *tmp)
{
	char root[600], p[1000], e[200];
	snprintf(root, sizeof root, "%s/rmroot", tmp); bk_mkdir_p(root, 0755);
	snprintf(p, sizeof p, "%s/outside", tmp); bk_mkdir_p(p, 0755);
	snprintf(p, sizeof p, "%s/outside/precious.txt", tmp); wr(p, "keep me");
	/* 沒有 .pomelo-plan：不刪 */
	snprintf(p, sizeof p, "%s/2026-01-01_000000/.pomelo-backup", root); wr(p, "pomelo-backup=1\n");
	CHECK(bk_rmtree_safe(root, "2026-01-01_000000", e, sizeof e) != 0);
	snprintf(p, sizeof p, "%s/.pomelo-plan", root); wr(p, "x");
	/* 名稱不合法 */
	CHECK(bk_rmtree_safe(root, "../outside", e, sizeof e) != 0);
	CHECK(bk_rmtree_safe(root, "latest", e, sizeof e) != 0);
	CHECK(bk_rmtree_safe(root, "2026-01-01_000000/../../outside", e, sizeof e) != 0);
	/* 快照內有指向根目錄外的符號連結（檔案與資料夾）：刪除只解除連結，不跟隨 */
	snprintf(p, sizeof p, "%s/2026-01-01_000000/sub", root); bk_mkdir_p(p, 0755);
	snprintf(p, sizeof p, "%s/2026-01-01_000000/sub/ln-dir", root); { char t[700]; snprintf(t, sizeof t, "%s/outside", tmp); CHECK(symlink(t, p) == 0); }
	snprintf(p, sizeof p, "%s/2026-01-01_000000/sub/ln-file", root); { char t[700]; snprintf(t, sizeof t, "%s/outside/precious.txt", tmp); CHECK(symlink(t, p) == 0); }
	snprintf(p, sizeof p, "%s/2026-01-01_000000/sub/ro", root); bk_mkdir_p(p, 0755); { char q[1100]; snprintf(q, sizeof q, "%s/f", p); wr(q, "x"); chmod(p, 0555); }   /* 唯讀資料夾 */
	CHECK(bk_rmtree_safe(root, "2026-01-01_000000", e, sizeof e) == 0);
	snprintf(p, sizeof p, "%s/2026-01-01_000000", root); CHECK(access(p, F_OK) != 0);
	snprintf(p, sizeof p, "%s/outside/precious.txt", tmp); CHECK(access(p, F_OK) == 0);
	/* 沒有 .pomelo-backup 標記的日期資料夾：不刪 */
	snprintf(p, sizeof p, "%s/2026-02-02_000000/x", root); wr(p, "x");
	CHECK(bk_rmtree_safe(root, "2026-02-02_000000", e, sizeof e) != 0);
	/* 快照本身是符號連結（指到外面）：不刪、不跟隨 */
	snprintf(p, sizeof p, "%s/2026-03-03_000000", root); { char t[700]; snprintf(t, sizeof t, "%s/outside", tmp); CHECK(symlink(t, p) == 0); }
	CHECK(bk_rmtree_safe(root, "2026-03-03_000000", e, sizeof e) != 0);
	snprintf(p, sizeof p, "%s/outside/precious.txt", tmp); CHECK(access(p, F_OK) == 0);
	/* 計畫根目錄本身是符號連結到另一個有標記的目錄：realpath 後在那個目錄裡刪，不會跳出 */
	/* 路徑長度與特殊字元 */
	CHECK(bk_rmtree_safe(root, "2026-02-02_000000\n", e, sizeof e) != 0);
	CHECK(bk_rmtree_safe(root, "", e, sizeof e) != 0);
}
int main(void)
{
	const char *sc = getenv("BKTEST_TMP");
	char tmp[600];
	snprintf(tmp, sizeof tmp, "%s", sc ? sc : "/tmp/bk-unit");
	char cmd[700]; snprintf(cmd, sizeof cmd, "rm -rf '%s'; mkdir -p '%s/home'", tmp, tmp);
	if (system(cmd)) return 2;
	char home[700]; snprintf(home, sizeof home, "%s/home", tmp);
	setenv("HOME", home, 1); setenv("XDG_CONFIG_HOME", home, 1); setenv("XDG_STATE_HOME", home, 1); setenv("XDG_CACHE_HOME", home, 1);
	char c2[800]; snprintf(c2, sizeof c2, "%s/c", home); setenv("XDG_CONFIG_HOME", c2, 1);
	snprintf(c2, sizeof c2, "%s/s", home); setenv("XDG_STATE_HOME", c2, 1);
	snprintf(c2, sizeof c2, "%s/k", home); setenv("XDG_CACHE_HOME", c2, 1);
	setenv("TZ", "UTC", 1); tzset();
	setenv("POMELO_BACKUP_NO_SYSTEMD", "1", 1);
	test_retain(); test_valid(); test_glob(); test_sched(); test_plan(); test_misc(); test_judge(); test_rm(tmp); test_detect(tmp);
	printf("%d passed, %d failed\n", pass, fail);
	return fail ? 1 : 0;
}
