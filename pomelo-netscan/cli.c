/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cli.c — pomelo-netscan 命令列 */
#include "ns.h"
#include "topo.h"
#include "pkt.h"
#include "ext.h"
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>
#include <ctype.h>

const char *ns_notice_text(void)
{
	return _("使用須知\n\n"
	         "這是給網路管理者在「自己有權管理的網路」上做資產盤點與診斷的工具。它會對你選定的私有網段送出探測封包（ARP、ping、TCP 連線、mDNS／SSDP 詢問等），並讀取設備自己公開的資訊。\n\n"
	         "它不會：猜密碼、嘗試預設帳密、利用漏洞、癱瘓設備、欺騙 ARP、竄改任何設備的設定，也不會掃描公網位址。\n\n"
	         "請確認這是你有權限掃描的網路。結果只存放在你的電腦上，不會上傳。");
}

static void usage(void)
{
	printf("%s",
	       "用法：pomelo-netscan [選項]\n"
	       "  不帶選項：開啟視窗。\n\n"
	       "掃描：\n"
	       "  --range CIDR           掃描範圍，例如 192.168.1.0/24（預設：本機介面所在的私有網段；最大 /22；/22–/23 需 --confirm-range；公網位址一律拒絕）\n"
	       "  --speed gentle|normal|fast   速度（溫和／標準／快速，都有每秒探測數上限）\n"
	       "  --ports common|top1000|1-1024,8080   TCP 埠清單（預設 common；全 65535 只能對單一主機於視窗內進階操作）\n"
	       "  --ports IP             列出該設備的埠表與政策判定（只掃描這一台）\n"
	       "  --passive 秒           mDNS／SSDP／LLDP 聆聽秒數（預設 4）\n"
	       "  --snmp-community 字串  SNMP v1/v2c 團體字串（只有你輸入才會送；絕不嘗試 public／private）\n"
	       "  --snmp-file 檔案       從檔案讀團體字串（建議：命令列參數會被 ps 看到）。也可用環境變數 POMELO_NETSCAN_SNMP_COMMUNITY\n"
	       "  --snmp-version 1|2c|3  預設 2c\n"
	       "  --snmp-v3-file 檔案    SNMPv3 帳密檔（key=value：user、auth、authpass、priv、privpass）；環境變數 POMELO_NETSCAN_SNMP_V3_FILE\n"
	       "                       auth：md5（不安全，只為相容）|sha|sha224|sha256|sha384|sha512；priv：aes|aes192|aes256（不支援 DES）\n"
	       "  --snmp-test IP       只送兩個 GET 驗證帳密對這台有效（不掃描）\n"
	       "  --snmp-ap-clients IP 讀 AP 的無線用戶端清單（只支援 MikroTik；其他廠商會明說不支援）\n"
	       "  --snmp-port N        SNMP 連接埠（預設 161；測試用）\n"
	       "  --no-helper            不使用特權輔助程式（降級模式）\n"
	       "  --exclude IP,IP        完全不探測這些位址（脆弱設備、自己的監控主機）\n"
	       "  --pkexec               輔助程式沒有權限時，用 pkexec 取得（會跳出管理員授權）\n"
	       "  --tls-deep             進階探測：測試 TLS 1.0／1.1 是否仍開放（會多送幾個握手）\n"
	       "  --accept-notice        同意使用須知（非互動環境第一次使用要加）\n"
	       "  --assistant            給小幫手用：已由確認視窗取得這一次的同意（不記成永久同意）\n"
	       "  --cached               不掃描，使用最近一次的結果\n\n"
	       "輸出：\n"
	       "  --json | --csv         設備清單輸出\n"
	       "  --topology [--format png|svg|pdf|json] [--out 檔案] [--anonymize] [--compare] [--at N]   產生拓樸圖（不開視窗）；--compare＝與上一份掃描比較（新增綠光暈、消失灰虛線、連線變更橘線）；--at N＝第 N 份歷史快照（0＝最近）\n"
	       "  --summary [--format text|json|html|pdf]   一頁式網路狀態摘要（text 一屏可讀）\n"
	       "  --assess [--format text|json|html|pdf] [--out 檔案] [--anonymize] [--full]   整體網路安全評估（結束碼：A/B=0、C=1、D 以下=2）\n"
	       "  --conflicts            衝突偵測（IP、MAC、主機名稱、DHCP、閘道…）與處理建議\n"
	       "  --anomalies [--json]   異常設備\n"
	       "  --list-known           列出已知設備\n"
	       "  --label MAC=位置       標註設備位置（存在本機）\n\n"
	       "輔助：\n"
	       "  --free-ip [--count N]  找沒人用的 IP（用 ARP／ping 確認）\n"
	       "  --plan [--csv]         IP 規劃表\n"
	       "  --why-unreachable IP   檢查某台設備為什麼連不上\n"
	       "  --history-conflicts    衝突歷史\n\n"
	       "埠政策：\n"
	       "  --policy-check [--policy 檔案] [--json]   對最近一次掃描結果做政策檢查（結束碼：無違規 0、有違規 1）\n"
	       "  --policy-template 名稱 （office printer camera strict loose）  輸出範本\n"
	       "  --policy-import 檔案   匯入政策（驗證後存成本機政策）     --policy-export 檔案   匯出目前政策\n"
	       "  --baseline             把目前網路設為已知基準\n\n"
	       "封包監聽（需要輔助程式權限）：\n"
	       "  --watch [秒數] [--iface 網卡] [--promisc] [--json]   被動監聽並輸出封包異常警示（只看標頭，不存內容；交換式網路預設只看得到進出本機與廣播／多播的流量）\n"
	       "  --packet-anomalies [--json]   顯示最近的封包異常\n\n"
	       "其他：  --no-gui   --help\n\n"
	       "SNMP 團體字串請用 --snmp-file 或環境變數傳入；本工具不會把它寫進任何日誌。\n");
}

static int cmp_dev(const void *a, const void *b)
{
	const NsDev *x = *(NsDev *const *)a, *y = *(NsDev *const *)b;
	uint32_t ia = 0, ib = 0;
	ns_ip_parse(x->ip, &ia); ns_ip_parse(y->ip, &ib);
	return ia < ib ? -1 : ia > ib;
}

/* ---------------------------------------------------------------- 通知（節流；點通知開視窗不在 CLI 實作） */
void ns_notify(const char *title, const char *body)
{
	pid_t pid = fork();
	if (pid == 0) {
		int nul = open("/dev/null", O_RDWR);
		dup2(nul, 1); dup2(nul, 2);
		execlp("notify-send", "notify-send", "-a", "pomelo-netscan", "-i", "network-workgroup", title, body, (char *)NULL);
		_exit(127);
	}
	if (pid > 0) { int st; waitpid(pid, &st, 0); }
}
int ns_notify_throttled(const char *key, int secs, const char *title, const char *body)
{
	char p[700];
	snprintf(p, sizeof p, "%s/notify.log", ns_data_dir());
	char *t = ns_read_file(p, NULL);
	time_t now = time(NULL);
	size_t kl = strlen(key);
	int skip = 0;
	size_t cap = (t ? strlen(t) : 0) + kl + 64, o = 0;
	char *out = malloc(cap);
	out[0] = 0;
	if (t) for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) {
		char *tb = strchr(l, '\t');
		if (!tb) continue;
		long ts = atol(tb + 1);
		if (now - ts > 7 * 86400) continue;
		if ((size_t)(tb - l) == kl && !strncmp(l, key, kl)) { if (now - ts < secs) skip = 1; continue; }
		o += (size_t)snprintf(out + o, cap - o, "%s\t%ld\n", l, ts);
	}
	if (!skip) { o += (size_t)snprintf(out + o, cap - o, "%s\t%ld\n", key, (long)now); ns_atomic_write(p, out, o); ns_notify(title, body); }
	else if (o) ns_atomic_write(p, out, o);
	free(out); free(t);
	return !skip;
}

/* ---------------------------------------------------------------- 整合流程 */
int ns_load_at(NsDevs *cur, NsDevs *prev, int idx)
{
	time_t sn[64];
	int nsn = store_snap_list(sn, 64);
	if (idx <= 0) { if (store_load_last(cur) || cur->n == 0) return -1; }
	else { if (idx >= nsn || store_snap_load(cur, sn[idx]) || cur->n == 0) return -1; }
	if (prev && idx + 1 < nsn && store_snap_load(prev, sn[idx + 1]) == 0) {   /* 與前一份快照比：新出現、消失、換 IP、連線變更 */
		NsDiff df;
		store_diff(cur, prev, &df, 1);
	}
	store_env_load(cur);
	for (int i = 0; i < cur->n; i++) ns_infer_all(cur->d[i]);
	for (int i = 0; i < cur->n; i++) { if (cur->env.gw_ip[0] && !strcmp(cur->d[i]->ip, cur->env.gw_ip)) cur->d[i]->flags |= NS_F_GW; if (cur->env.self_ip[0] && !strcmp(cur->d[i]->ip, cur->env.self_ip)) cur->d[i]->flags |= NS_F_SELF; }
	store_labels_apply(cur);
	topo_infer(cur);
	ns_oui_release();
	return 0;
}
int ns_load_cached(NsDevs *cur, NsDevs *prev) { return ns_load_at(cur, prev, 0); }
void ns_analyze(NsDevs *cur, NsDevs *prev, NsDevs *base, NsFindings *F, NsScore *sc, int persist)
{
	Policy pol;
	int have = policy_load(&pol) == 0;
	NsDevs *cmp = base && base->n ? base : prev;
	find_all(cur, cmp, have ? &pol : NULL, F);
	assess_score(F, &cur->env, sc);
	if (persist) {
		int nopen;
		conflict_hist_update(F, &nopen);
		NsCounts c;
		ns_counts(cur, F, &c);
		summary_write_file(sc, &c);
		char hp[700];
		snprintf(hp, sizeof hp, "%s/score-history.tsv", ns_data_dir());
		FILE *hf = fopen(hp, "a");
		if (hf) { fprintf(hf, "%ld\t%d\n", (long)time(NULL), sc->overall); fclose(hf); }
	}
}
int ns_run_full(NsDevs *cur, NsDevs *prev, NsDevs *base, const NsScanOpt *o, NsProgress *pg, NsFindings *F, NsScore *sc, NsDiff *df)
{
	store_load_last(prev);
	store_baseline_load(base);
	int r = ns_scan(cur, o, pg);
	if (r) return r;
	int complete = !pg->stop && !o->only_ip_set;
	store_diff(cur, prev, df, complete);
	ns_analyze(cur, prev, base, F, sc, 1);
	df->nconf = 0;
	for (int i = 0; i < F->n; i++) if (F->f[i].kind == FK_CONFLICT && !F->f[i].ignored) df->nconf++;
	if (!o->only_ip_set && complete) {
		store_save_last(cur);
		store_env_save(cur);
		store_history_append(cur, o->range, df);
		store_history_prune(ns_conf_int("netscan.keep_days", 180));
	}
	/* 通知（選用；節流） */
	if (ns_conf_int("netscan.notify", 0)) {
		for (int i = 0; i < F->n; i++) {
			const NsFinding *f = &F->f[i];
			if (f->ignored || f->sev < 4 || f->kind == FK_HINT) continue;
			char key[100];
			snprintf(key, sizeof key, "%s", f->id);
			ns_notify_throttled(key, f->kind == FK_PACKET ? 600 : 86400, f->title, f->how);
		}
	}
	return 0;
}

/* ---------------------------------------------------------------- 小工具 */
static const char *arg_val(int argc, char **argv, const char *name)
{
	for (int i = 1; i < argc - 1; i++) if (!strcmp(argv[i], name)) return argv[i + 1];
	return NULL;
}
static int has(int argc, char **argv, const char *name) { for (int i = 1; i < argc; i++) if (!strcmp(argv[i], name)) return 1; return 0; }
static int notice_ok(int argc, char **argv)
{
	if (ns_conf_int("netscan.notice_ok", 0)) return 1;
	if (has(argc, argv, "--assistant")) return 1;     /* 小幫手：掃描前已經跳過確認視窗（只這一次有效，不記成同意） */
	if (has(argc, argv, "--accept-notice")) { ns_conf_set("netscan.notice_ok", "1"); return 1; }
	if (isatty(0)) {
		printf("%s\n\n%s ", ns_notice_text(), _("同意並繼續？[y/N]"));
		fflush(stdout);
		char b[16];
		if (fgets(b, sizeof b, stdin) && (b[0] == 'y' || b[0] == 'Y')) { ns_conf_set("netscan.notice_ok", "1"); return 1; }
	} else fprintf(stderr, "%s\n", _("第一次使用請先閱讀使用須知並加上 --accept-notice 表示同意（pomelo-netscan --help）。"));
	return 0;
}
static int default_range(char *out, size_t n)
{
	NsIface ifs[8];
	int k = ns_ifaces(ifs, 8);
	for (int i = 0; i < k; i++) {
		int pr = ifs[i].prefix < 24 ? 24 : ifs[i].prefix;       /* 預設限 /24 */
		uint32_t m = ~(0xffffffffu >> pr);
		char b[16];
		ns_ip_str(ifs[i].addr & m, b);
		snprintf(out, n, "%s/%d", b, pr);
		return 0;
	}
	return -1;
}
static void print_findings(NsFindings *F, int kinds_mask, int json)
{
	int n = 0;
	if (json) { printf("["); }
	for (int i = 0; i < F->n; i++) {
		NsFinding *f = &F->f[i];
		if (!(kinds_mask & (1 << f->kind)) || f->ignored) continue;
		if (json) { printf("%s", n ? "," : ""); extern void json_str(FILE *, const char *); printf("{\"id\":"); json_str(stdout, f->id); printf(",\"severity\":%d,\"confidence\":%d,\"title\":", f->sev, f->conf); json_str(stdout, f->title); printf(",\"why\":"); json_str(stdout, f->why); printf(",\"how\":"); json_str(stdout, f->how); printf(",\"where\":"); json_str(stdout, f->where); printf("}"); }
		else {
			printf("[%s] %s\n", f->sev >= 5 ? _("嚴重") : f->sev == 4 ? _("問題") : f->sev == 3 ? _("警告") : _("注意"), f->title);
			if (f->why[0]) printf("  %s %s\n", _("原因："), f->why);
			if (f->where[0]) printf("  %s %s\n", _("怎麼找到它："), f->where);
			if (f->how[0]) printf("  %s %s\n", _("建議："), f->how);
			if (f->evidence[0]) printf("  %s %s\n", _("證據："), f->evidence);
			printf("  %s %d%%\n\n", _("可信度："), f->conf);
		}
		n++;
	}
	if (json) printf("]\n");
	else if (!n) printf("%s\n", _("沒有發現。"));
}

typedef struct { const NsFindings *F; NsPktEvt *ev; int *n; int *sampling; unsigned long long *pk; int json; } WatchCtx;
static volatile int g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }
static void watch_cb(void *u, const char *kind, char **f, int nf)
{
	WatchCtx *w = u;
	if (!strcmp(kind, "EVT") && nf >= 7) {
		if (w->json) { printf("{\"time\":%s,\"rule\":\"%s\",\"severity\":%s,\"src\":\"%s\",\"dst\":\"%s\",\"count\":%s,\"detail\":", f[0], f[1], f[2], f[3], f[4], f[5]); json_str(stdout, f[6]); printf("}\n"); }
		else { printf("[%s] %s  %s → %s  %s\n", atoi(f[2]) >= 4 ? _("問題") : _("注意"), _(pkt_rule_title(f[1])), f[3], f[4][0] ? f[4] : "-", f[6]); }
		fflush(stdout);
		if (*w->n < 96) { NsPktEvt *e = &w->ev[(*w->n)++]; e->ts = atol(f[0]); ns_cpy(e->rule, sizeof e->rule, f[1]); e->sev = atoi(f[2]); ns_cpy(e->src, sizeof e->src, f[3]); ns_cpy(e->dst, sizeof e->dst, f[4]); e->count = atoi(f[5]); ns_cpy(e->detail, sizeof e->detail, f[6]); }
	} else if (!strcmp(kind, "STAT") && nf >= 4) { *w->pk = strtoull(f[1], NULL, 10); *w->sampling = atoi(f[3]); }
}
static int save_pkt_events(NsPktEvt *ev, int n)
{
	char p[700];
	snprintf(p, sizeof p, "%s/packet-events.tsv", ns_data_dir());
	char *old = ns_read_file(p, NULL);
	size_t cap = (old ? strlen(old) : 0) + (size_t)n * 400 + 64, o = 0;
	char *out = malloc(cap);
	out[0] = 0;
	for (int i = 0; i < n; i++) o += (size_t)snprintf(out + o, cap - o, "%ld\t%s\t%d\t%s\t%s\t%d\t%s\n", (long)ev[i].ts, ev[i].rule, ev[i].sev, ev[i].src, ev[i].dst, ev[i].count, ev[i].detail);
	if (old) { int keep = 0; for (char *l = strtok(old, "\n"); l && keep < 200; l = strtok(NULL, "\n"), keep++) if (atol(l) > (long)time(NULL) - 7 * 86400) o += (size_t)snprintf(out + o, cap - o, "%s\n", l); }
	int r = ns_atomic_write(p, out, o);
	free(out); free(old);
	return r;
}
int load_pkt_events(NsDevs *d)
{
	char p[700];
	snprintf(p, sizeof p, "%s/packet-events.tsv", ns_data_dir());
	char *t = ns_read_file(p, NULL);
	if (!t) return 0;
	NsEnv *e = &d->env;
	for (char *l = strtok(t, "\n"); l && e->npev < 96; l = strtok(NULL, "\n")) {
		char *f[8] = { 0 };
		int k = 0;
		for (char *c = l; k < 7; ) { f[k++] = c; char *tb = strchr(c, '\t'); if (!tb) break; *tb = 0; c = tb + 1; }
		if (k < 7) continue;
		NsPktEvt *v = &e->pev[e->npev++];
		v->ts = atol(f[0]); ns_cpy(v->rule, sizeof v->rule, f[1]); v->sev = atoi(f[2]); ns_cpy(v->src, sizeof v->src, f[3]); ns_cpy(v->dst, sizeof v->dst, f[4]); v->count = atoi(f[5]); ns_cpy(v->detail, sizeof v->detail, f[6]);
	}
	free(t);
	return e->npev;
}

char ns_show_device[64], ns_show_findings[16];
int ns_cli_main(int argc, char **argv)
{
	{	/* 給封包分析器等外部程式用的入口：開視窗並聚焦；參數嚴格驗證，無效就拒絕（不開視窗） */
		const char *sd = arg_val(argc, argv, "--show-device"), *sfi = arg_val(argc, argv, "--show-findings");
		if (has(argc, argv, "--show-device") && !sd) { fprintf(stderr, "%s\n", _("--show-device 需要一個 IP 或 MAC")); return 2; }
		if (sd) {
			if (!ns_valid_ip(sd) && !ns_valid_mac(sd)) { fprintf(stderr, "%s\n", _("無效的設備：請給 IP 位址或 MAC（aa:bb:cc:dd:ee:ff）")); return 2; }
			ns_cpy(ns_show_device, sizeof ns_show_device, sd);
			for (char *p = ns_show_device; *p; p++) *p = (char)tolower((unsigned char)*p);
		}
		if (has(argc, argv, "--show-findings") && !sfi) { fprintf(stderr, "%s\n", _("--show-findings 需要類別：conflicts、anomalies、packets、policy、assess")); return 2; }
		if (sfi) {
			static const char *const ok[] = { "conflicts", "anomalies", "packets", "policy", "assess", NULL };
			int good = 0;
			for (int i = 0; ok[i]; i++) if (!strcmp(sfi, ok[i])) good = 1;
			if (!good) { fprintf(stderr, "%s\n", _("無效的類別：只接受 conflicts、anomalies、packets、policy、assess")); return 2; }
			ns_cpy(ns_show_findings, sizeof ns_show_findings, sfi);
		}
		if (sd || sfi) return -1;
	}
	{	/* 外部檢測（客戶網站與伺服器；獨立的授權閘門）：見 ext_cli.c。--web 之外的客戶管理選項也在那裡 */
		int er = ext_web_cli(argc, argv);
		if (er >= 0) return er;
	}
	if (has(argc, argv, "--help") || has(argc, argv, "-h")) { usage(); return 0; }
	static const char *const actions[] = { "--range", "--json", "--csv", "--topology", "--summary", "--assess", "--conflicts", "--anomalies", "--list-known", "--label", "--free-ip", "--plan", "--why-unreachable",
		"--history-conflicts", "--policy-check", "--policy-template", "--policy-import", "--policy-export", "--baseline", "--watch", "--packet-anomalies", "--no-gui", "--ports", "--cached", "--traffic-top", "--snmp-test", "--snmp-ap-clients", NULL };
	int any = 0;
	for (int i = 0; actions[i]; i++) if (has(argc, argv, actions[i])) any = 1;
	if (!any) return -1;
	setlocale(LC_ALL, "");
	/* 政策檔案類（不掃描） */
	if (has(argc, argv, "--policy-template")) {
		const char *n = arg_val(argc, argv, "--policy-template");
		Policy p;
		if (!n || policy_template(n, &p)) { fprintf(stderr, "%s\n", _("範本名稱：office printer camera strict loose")); return 2; }
		char *b = malloc(70000);
		policy_format(&p, b, 70000);
		printf("%s", b);
		free(b);
		return 0;
	}
	if (has(argc, argv, "--policy-import")) {
		const char *f = arg_val(argc, argv, "--policy-import");
		size_t l;
		char *t = f ? ns_read_file(f, &l) : NULL;
		Policy p;
		char err[160];
		if (!t) { fprintf(stderr, "%s\n", _("讀不到檔案")); return 2; }
		if (policy_parse(t, &p, err, sizeof err)) { fprintf(stderr, "%s：%s\n", _("拒絕匯入"), err); free(t); return 2; }
		free(t);
		policy_save(&p, "import");
		printf(_("已匯入 %d 條規則：%s\n"), p.n, p.name);
		return 0;
	}
	if (has(argc, argv, "--policy-export")) {
		const char *f = arg_val(argc, argv, "--policy-export");
		Policy p;
		if (policy_load(&p)) { fprintf(stderr, "%s\n", _("目前沒有政策")); return 2; }
		char *b = malloc(70000);
		int n = policy_format(&p, b, 70000);
		int r = f ? ns_atomic_write(f, b, (size_t)n) : -1;
		free(b);
		return r ? 2 : 0;
	}
	if (has(argc, argv, "--label")) {
		const char *a = arg_val(argc, argv, "--label");
		char *eq = a ? strchr(a, '=') : NULL;
		if (!eq) { fprintf(stderr, "用法：--label MAC=位置\n"); return 2; }
		char mac[40];
		snprintf(mac, sizeof mac, "%.*s", (int)(eq - a), a);
		NsLabel l;
		memset(&l, 0, sizeof l);
		store_label_get(mac, &l);
		return store_label_set(mac, eq + 1, l.name, l.owner, l.note) ? 2 : 0;
	}
	if (has(argc, argv, "--list-known")) {
		NsDevs cur;
		nd_init(&cur);
		store_load_last(&cur);
		qsort(cur.d, (size_t)cur.n, sizeof *cur.d, cmp_dev);
		for (int i = 0; i < cur.n; i++) if (store_known_has(cur.d[i]->mac)) printf("%s\t%s\t%s\t%s\n", cur.d[i]->mac, cur.d[i]->ip, cur.d[i]->name, cur.d[i]->vendor);
		nd_free(&cur);
		return 0;
	}
	/* 封包監聽 */
	if (has(argc, argv, "--watch")) {
		int secs = 30;
		for (int i = 1; i < argc - 1; i++) if (!strcmp(argv[i], "--watch") && argv[i + 1][0] != '-') secs = atoi(argv[i + 1]);
		NsIface ifs[8];
		int k = ns_ifaces(ifs, 8);
		const char *ifn = arg_val(argc, argv, "--iface");
		if (!ifn && k) ifn = ifs[0].name;
		if (!ifn) { fprintf(stderr, "%s\n", _("找不到網卡")); return 2; }
		NsHelperInfo hi;
		int ok = helper_available(&hi);
		if (!ok && !has(argc, argv, "--pkexec")) { fprintf(stderr, "%s：%s\n", _("封包監聽需要輔助程式權限"), hi.why); return 3; }
		signal(SIGINT, on_sig);
		NsPktEvt ev[96];
		int nev = 0, samp = 0;
		unsigned long long pk = 0;
		WatchCtx w = { NULL, ev, &nev, &samp, &pk, has(argc, argv, "--json") };
		if (!w.json) printf("%s\n", _("被動監聽中（只看標頭與統計，不儲存封包內容）。在交換式網路上預設只看得到進出本機的流量與廣播／多播；要看整個網段需要鏡像埠（SPAN）或混雜模式搭配。"));
		helper_watch(ifn, secs, has(argc, argv, "--promisc"), k ? ifs[0].ip : NULL, &g_stop, !ok, watch_cb, &w);
		if (nev) save_pkt_events(ev, nev);
		if (!w.json) printf(_("結束：共 %llu 個封包，%d 個異常%s\n"), pk, nev, samp ? _("（流量很大，抽樣分析中）") : "");
		return nev ? 1 : 0;
	}
	if (has(argc, argv, "--packet-anomalies")) {
		NsDevs d;
		nd_init(&d);
		load_pkt_events(&d);
		for (int i = 0; i < d.env.npev; i++) { NsPktEvt *e = &d.env.pev[i]; printf("%ld\t%s\t%s → %s\t%s\n", (long)e->ts, _(pkt_rule_title(e->rule)), e->src, e->dst, e->detail); }
		if (!d.env.npev) printf("%s\n", _("沒有封包異常紀錄。"));
		nd_free(&d);
		return 0;
	}
	if (has(argc, argv, "--traffic-top")) { fprintf(stderr, "%s\n", _("--traffic-top 尚未實作（輔助程式目前只輸出異常事件與總量統計）。")); return 2; }
	/* 以下都要資料：快取或掃描 */
	NsDevs cur, prev, base;
	nd_init(&cur); nd_init(&prev); nd_init(&base);
	NsFindings F;
	NsScore sc;
	NsDiff df;
	memset(&F, 0, sizeof F);
	int use_cache = has(argc, argv, "--cached") || has(argc, argv, "--policy-check") || has(argc, argv, "--topology") || has(argc, argv, "--baseline") || has(argc, argv, "--plan") || has(argc, argv, "--history-conflicts") || has(argc, argv, "--list-known");
	if (has(argc, argv, "--summary") || has(argc, argv, "--assess") || has(argc, argv, "--conflicts") || has(argc, argv, "--anomalies") || has(argc, argv, "--free-ip") || has(argc, argv, "--why-unreachable") || has(argc, argv, "--json") || has(argc, argv, "--csv") || has(argc, argv, "--ports")) use_cache = has(argc, argv, "--cached");
	NsScanOpt o;
	ns_scan_opt_default(&o);
	const char *rg = arg_val(argc, argv, "--range");
	const char *pv = arg_val(argc, argv, "--ports");
	int single_port_view = pv && !ns_ip_parse(pv, &(uint32_t){ 0 });
	if (rg) ns_cpy(o.range, sizeof o.range, rg);
	else if (default_range(o.range, sizeof o.range)) { fprintf(stderr, "%s\n", _("本機沒有私有網段的網路介面")); return 2; }
	const char *sp = arg_val(argc, argv, "--speed");
	if (sp) o.speed = !strcmp(sp, "gentle") ? 0 : !strcmp(sp, "fast") ? 2 : 1;
	if (pv && !single_port_view) ns_cpy(o.ports, sizeof o.ports, pv);
	if (single_port_view) { o.only_ip_set = 1; ns_cpy(o.only_ip, sizeof o.only_ip, pv); snprintf(o.range, sizeof o.range, "%s/32", pv); }
	const char *ps = arg_val(argc, argv, "--passive");
	if (ps) o.passive = atoi(ps);
	if (has(argc, argv, "--no-helper")) o.use_helper = 0;
	const char *ex = arg_val(argc, argv, "--exclude");
	if (ex) ns_cpy(o.exclude, sizeof o.exclude, ex);
	o.use_pkexec = has(argc, argv, "--pkexec");
	cur.env.tls_deep = has(argc, argv, "--tls-deep");
	const char *com = arg_val(argc, argv, "--snmp-community");
	if (!com) com = getenv("POMELO_NETSCAN_SNMP_COMMUNITY");
	const char *sf = arg_val(argc, argv, "--snmp-file");
	char cbuf[96] = "";
	if (sf) { char *t = ns_read_file(sf, NULL); if (t) { ns_trim(t); ns_cpy(cbuf, sizeof cbuf, t); free(t); com = cbuf; } else { fprintf(stderr, "%s\n", _("讀不到 SNMP 檔案")); return 2; } }
	const char *sver = arg_val(argc, argv, "--snmp-version");
	const char *v3f = arg_val(argc, argv, "--snmp-v3-file");
	if (!v3f) v3f = getenv("POMELO_NETSCAN_SNMP_V3_FILE");
	if (v3f || (sver && !strcmp(sver, "3"))) {
		if (!v3f) { fprintf(stderr, "%s\n", _("SNMPv3 請用 --snmp-v3-file 提供帳密（不接受命令列密碼）")); return 2; }
		int lr = snmp3_load_file(v3f, &o.snmp);
		if (lr == -1) { fprintf(stderr, "%s\n", _("讀不到 SNMPv3 帳密檔")); return 2; }
		if (lr == -2) { fprintf(stderr, "%s\n", _("SNMPv3 帳密檔的 auth／priv 值不合法（priv 不支援 DES）")); return 2; }
		if (!o.snmp.user[0]) { fprintf(stderr, "%s\n", _("SNMPv3 帳密檔缺少 user")); return 2; }
		o.do_snmp = 1;
		if (snmp3_insecure(&o.snmp)) fprintf(stderr, "%s\n", _("警告：HMAC-MD5 已不安全，只為相容舊設備；請改用 SHA 系列。"));
	} else if (com && *com) { o.do_snmp = 1; ns_cpy(o.snmp.community, sizeof o.snmp.community, com); o.snmp.ver = sver && !strcmp(sver, "1") ? 0 : 1; }
	const char *sport = arg_val(argc, argv, "--snmp-port");
	if (sport) o.snmp.port = atoi(sport);
	const char *stest = arg_val(argc, argv, "--snmp-test");
	if (stest) {                                           /* 只送兩個 GET：確認你給的帳密對這台設備有效（不掃描、不寫資料） */
		if (!o.do_snmp) { fprintf(stderr, "%s\n", _("請先提供 SNMP 團體字串或 --snmp-v3-file")); return 2; }
		static const uint32_t oidd[] = { 1,3,6,1,2,1,1,1,0 }, oidn[] = { 1,3,6,1,2,1,1,5,0 };
		NsVarbind vb;
		char t[400];
		int bad = 0;
		if (snmp_get(stest, &o.snmp, oidd, 9, &vb) == 0) { snmp_vb_text(&vb, t, sizeof t); printf("sysDescr: %s\n", t); } else bad = 1;
		if (!bad && snmp_get(stest, &o.snmp, oidn, 9, &vb) == 0) { snmp_vb_text(&vb, t, sizeof t); printf("sysName: %s\n", t); }
		if (bad) { printf("%s%s%s\n", _("失敗"), o.snmp.ver == 3 && snmp3_status()[0] ? "：" : "", o.snmp.ver == 3 ? snmp3_status() : ""); return 1; }
		return 0;
	}
	const char *sap = arg_val(argc, argv, "--snmp-ap-clients");
	if (sap) {                                             /* 讀 AP 的無線用戶端清單（目前只支援 MikroTik），只讀、不掃描 */
		if (!o.do_snmp) { fprintf(stderr, "%s\n", _("請先提供 SNMP 團體字串或 --snmp-v3-file")); return 2; }
		NsDev ap;
		memset(&ap, 0, sizeof ap);
		ns_cpy(ap.ip, sizeof ap.ip, sap);
		if (snmp_collect(&ap, &o.snmp) != 0) { printf("%s\n", _("失敗：這台沒有回應 SNMP")); return 1; }
		NsApc ac;
		if (snmp_ap_clients(&ap, &o.snmp, &ac) != 0) { printf("%s\n", _("這個廠商不支援讀取無線用戶端清單（目前只支援 MikroTik）")); return 3; }
		for (int i = 0; i < ac.n; i++) printf("%02x:%02x:%02x:%02x:%02x:%02x %s %d dBm\n", ac.cl[i].mac[0], ac.cl[i].mac[1], ac.cl[i].mac[2], ac.cl[i].mac[3], ac.cl[i].mac[4], ac.cl[i].mac[5], ac.cl[i].iface, ac.cl[i].signal);
		free(ac.cl);
		return 0;
	}
	NsCidr cidr;
	if (!use_cache) {
		if (!notice_ok(argc, argv)) return 2;
		if (ns_range_parse(o.range, &cidr)) { fprintf(stderr, "%s\n", _("範圍格式不對")); return 2; }
		int chk = ns_range_check(&cidr);
		if (chk == NS_R_PUBLIC) { fprintf(stderr, "%s\n", _("拒絕：這不是私有網段。本工具不掃描公網位址。")); return 2; }
		if (chk == NS_R_TOOBIG || chk == NS_R_BAD) { fprintf(stderr, "%s\n", _("拒絕：範圍太大（最大 /22）。")); return 2; }
		if (chk == NS_R_CONFIRM && !has(argc, argv, "--confirm-range")) { fprintf(stderr, "%s\n", _("這個範圍超過 /24（最多 /22）。請確認這是你有權限掃描的網路，並加上 --confirm-range。")); return 2; }
		NsProgress pg;
		signal(SIGINT, on_sig);
		memset(&pg, 0, sizeof pg);
		if (ns_run_full(&cur, &prev, &base, &o, &pg, &F, &sc, &df)) { fprintf(stderr, "%s\n", pg.msg); return 2; }
		if (pg.helper_state == 2 && !has(argc, argv, "--json") && !has(argc, argv, "--csv")) fprintf(stderr, "%s\n%s\n\n", _("注意：以降級模式掃描。"), pg.degrade);
	} else {
		const char *atv = arg_val(argc, argv, "--at");
		if (ns_load_at(&cur, &prev, atv ? atoi(atv) : 0)) { fprintf(stderr, "%s\n", _("還沒有掃描結果：請先執行一次掃描。")); return 2; }
		store_baseline_load(&base);
		load_pkt_events(&cur);
		ns_analyze(&cur, NULL, &base, &F, &sc, 0);
	}
	qsort(cur.d, (size_t)cur.n, sizeof *cur.d, cmp_dev);
	int anon = has(argc, argv, "--anonymize");
	const char *fmt = arg_val(argc, argv, "--format");
	const char *out = arg_val(argc, argv, "--out");
	int rc = 0;
	if (has(argc, argv, "--baseline")) { store_baseline_save(&cur); printf(_("已把目前的 %d 台設備設為已知基準。\n"), cur.n); }
	else if (single_port_view) {
		NsDev *d = nd_find_ip(&cur, pv);
		Policy pol;
		int hp = policy_load(&pol) == 0;
		if (!d) { fprintf(stderr, "%s\n", _("找不到這台設備（可能沒有回應）。")); rc = 2; }
		else if (has(argc, argv, "--json")) { export_dev_json(d, stdout, anon); printf("\n"); }
		else {
			printf("%s  %s  %s\n", d->ip, d->mac, d->vendor);
			printf("%-8s %-12s %-26s %-8s %s\n", _("埠"), _("服務"), _("用途"), _("政策"), _("資訊"));
			for (int i = 0; i < d->nport; i++) {
				NsPort *p = &d->ports[i];
				PolVerdict v = hp ? policy_eval(&pol, d, p->port, p->udp, time(NULL)) : (PolVerdict){ 0 };
				char risk[100];
				int rl = ns_port_risk(p->port, p->udp, risk, sizeof risk);
				printf("%-8d %-12s %-26s %-8s %s%s\n", p->port, p->svc, ns_port_purpose(p->port), v.verdict == PV_DENY ? "✖" : v.verdict == PV_ALLOW ? "✔" : "?", p->info, rl >= 2 ? "  [高風險]" : "");
				if (v.verdict == PV_DENY) printf("         %s\n", v.why);
			}
		}
	}
	else if (has(argc, argv, "--topology")) {
		TGraph g;
		memset(&g, 0, sizeof g);
		tg_build(&g, &cur, &F, 0);
		tg_layout(&g, 0);
		TView v;
		memset(&v, 0, sizeof v);
		v.only_cat = -1; v.focus_dev = -1; v.show_legend = 1; v.anonymize = anon; v.emph = !has(argc, argv, "--compare"); v.compare = has(argc, argv, "--compare");
		const char *f2 = fmt ? fmt : "png";
		char def[700];
		snprintf(def, sizeof def, "%s/topology.%s", ns_data_dir(), f2);
		if (tg_export(&g, &cur, &v, out ? out : def, f2, NULL)) { fprintf(stderr, "%s\n", _("匯出失敗")); rc = 2; }
		else printf("%s\n", out ? out : def);
		tg_free(&g);
	}
	else if (has(argc, argv, "--assess") || has(argc, argv, "--summary")) {
		int full = has(argc, argv, "--full") || has(argc, argv, "--assess");
		FILE *f = stdout;
		const char *ff = fmt ? fmt : "text";
		if (out && strcmp(ff, "pdf")) { f = fopen(out, "w"); if (!f) { fprintf(stderr, "%s\n", _("無法寫入輸出檔")); rc = 2; goto done; } }
		if (!strcmp(ff, "text")) report_text(&cur, &F, &sc, f, isatty(1) && !out, has(argc, argv, "--full"));
		else if (!strcmp(ff, "json")) report_json(&cur, &F, &sc, f, anon);
		else if (!strcmp(ff, "html")) report_html(&cur, &F, &sc, f, anon, has(argc, argv, "--assess"));
		else if (!strcmp(ff, "pdf")) { char def[700]; snprintf(def, sizeof def, "%s/report.pdf", ns_data_dir()); report_pdf(&cur, &F, &sc, out ? out : def, anon); printf("%s\n", out ? out : def); }
		(void)full;
		if (f != stdout) fclose(f);
		if (has(argc, argv, "--assess")) { rc = assess_exit_code(&sc); if (has(argc, argv, "--notify") && sc.grade >= 'C') ns_notify_throttled("weekly-assess", 6 * 86400, _("網路安全評估"), sc.headline); }
	}
	else if (has(argc, argv, "--conflicts")) { print_findings(&F, 1 << FK_CONFLICT, has(argc, argv, "--json")); for (int i = 0; i < F.n; i++) if (F.f[i].kind == FK_CONFLICT && !F.f[i].ignored) rc = 1; }
	else if (has(argc, argv, "--anomalies")) {
		if (has(argc, argv, "--json")) print_findings(&F, 1 << FK_ANOMALY, 1);
		else { char h[200]; if (!base.n) { anom_baseline_hint(h, sizeof h); printf("%s\n\n", h); } print_findings(&F, 1 << FK_ANOMALY, 0); }
	}
	else if (has(argc, argv, "--policy-check")) {
		Policy pol;
		const char *pf = arg_val(argc, argv, "--policy");
		int ok = 0;
		if (pf) { char *t = ns_read_file(pf, NULL); char e[160]; if (t && !policy_parse(t, &pol, e, sizeof e)) ok = 1; else fprintf(stderr, "%s\n", _("政策檔案讀不到或格式不對")); free(t); }
		else ok = policy_load(&pol) == 0;
		if (!ok) { fprintf(stderr, "%s\n", _("沒有政策可檢查：先用 --policy-template 取得範本並 --policy-import 匯入。")); rc = 2; }
		else {
			NsFindings PF;
			memset(&PF, 0, sizeof PF);
			find_policy(&cur, &pol, NULL, &PF);
			print_findings(&PF, 1 << FK_POLICY, has(argc, argv, "--json"));
			for (int i = 0; i < PF.n; i++) if (PF.f[i].kind == FK_POLICY) rc = 1;
			fnd_free(&PF);
		}
	}
	else if (has(argc, argv, "--free-ip")) {
		const char *cn = arg_val(argc, argv, "--count");
		NsFreeIp fi[16];
		NsCidr c2;
		ns_range_parse(o.range, &c2);
		int n = free_ip_find(&cur, &c2, cn ? CLAMP_(atoi(cn), 1, 16) : 3, fi, 0, NULL);
		for (int i = 0; i < n; i++) printf("%s%s\n", fi[i].ip, fi[i].how ? _("  （已用 ARP／ping 確認沒人使用）") : "");
		if (!n) printf("%s\n", _("找不到空的 IP"));
	}
	else if (has(argc, argv, "--plan")) { char *b = malloc(30000); ip_plan_text(&cur, b, 30000, has(argc, argv, "--csv")); printf("%s", b); free(b); }
	else if (has(argc, argv, "--why-unreachable")) {
		const char *ip = arg_val(argc, argv, "--why-unreachable");
		NsWhyStep w[12];
		int n = ip ? why_unreachable(ip, &cur, w, 12) : 0;
		for (int i = 0; i < n; i++) printf("%s %s：%s\n", w[i].ok ? "✔" : "✖", w[i].step, w[i].detail);
	}
	else if (has(argc, argv, "--history-conflicts")) { char *b = malloc(30000); conflict_hist_list(b, 30000); printf("%s", b); free(b); }
	else if (has(argc, argv, "--json")) export_json(&cur, stdout, anon, 1);
	else if (has(argc, argv, "--csv")) export_csv(&cur, stdout, anon);
	else {
		printf("%-16s %-18s %-22s %-14s %-24s %s\n", "IP", "MAC", _("名稱"), _("類別"), _("OS（可信度）"), _("開放埠"));
		for (int i = 0; i < cur.n; i++) {
			NsDev *d = cur.d[i];
			char nm[100], ports[120] = "";
			ns_dev_title(d, nm, sizeof nm);
			size_t k = 0;
			for (int p = 0; p < d->nport && k + 8 < sizeof ports; p++) k += (size_t)snprintf(ports + k, sizeof ports - k, "%s%d", k ? "," : "", d->ports[p].port);
			printf("%-16s %-18s %-22.22s %-14s %s(%d%%) %s %s\n", d->ip, d->mac, nm, ns_cat_name(d->cat), d->os, d->os_conf, ports, d->model);
		}
	}
done:
	fnd_free(&F);
	nd_free(&cur); nd_free(&prev); nd_free(&base);
	return rc;
}
