/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gui-data.h — 圖形介面的資料：載入（背景執行緒）、暫存修改、檢視模型、本機環境（區網、閘道、DNS） */
#ifndef FW_GUI_DATA_H
#define FW_GUI_DATA_H
#include <pthread.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <net/if.h>

typedef struct { char ip[64]; char kind[8]; long left; long since; char reason[80]; } BanRow;
typedef struct { char name[48]; long when; char why[80]; } BackupRow;
typedef struct { long t; char uid[16], act[24], detail[400]; } HistRow;
typedef struct { long t; char prefix[40], src[48], dst[48], proto[12], iface[16]; int dport; } LogRow;

static FwClient *CL;
static FwSnap SNAP;
static int have_snap, loading, load_failed;
static FwEditSet ES;
static char env_version[64], env_others[160], env_persist[160];
static int env_mixed, env_ipset, env_protect, env_persist_kind, env_nft, env_legacy;
static BanRow *BANS; static int nbans;
static BackupRow BK[60]; static int nbk;
static HistRow *HIST; static int nhist;
static LogRow *LOGS; static int nlogs;
static FwProtect PROT; static int prot_active, prot_conf;
static FwCtx CTX;
static char owners[200];
static char ignore_list[4000];
static time_t now_;
static char status[300]; static time_t status_until;
static long last_input_t;

static void toast(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void toast(const char *fmt, ...)
{
	va_list ap; va_start(ap, fmt); vsnprintf(status, sizeof status, fmt, ap); va_end(ap);
	status_until = time(NULL) + 6;
}
static const char *data_dir(void)
{
	static char d[300];
	if (d[0]) return d;
	const char *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
	if (x && *x) snprintf(d, sizeof d, "%s/pomelo/firewall", x); else snprintf(d, sizeof d, "%s/.local/share/pomelo/firewall", h ? h : "/tmp");
	fw_mkdir_p(d, 0755);
	return d;
}
static void load_ignore(void)
{
	char p[400]; snprintf(p, sizeof p, "%s/ignore.txt", data_dir());
	char *t = fw_slurp(p, sizeof ignore_list - 1, NULL);
	if (t) { fw_cpy(ignore_list, sizeof ignore_list, t); free(t); }
}
static void add_ignore(const char *id, const char *fp)
{
	if (strlen(ignore_list) + strlen(id) + strlen(fp) + 3 >= sizeof ignore_list) return;
	char l[200]; snprintf(l, sizeof l, "%s|%s\n", id, fp);
	strcat(ignore_list, l);
	char p[400]; snprintf(p, sizeof p, "%s/ignore.txt", data_dir());
	fw_atomic_write(p, ignore_list, strlen(ignore_list), 0600);
}
static void copy_text(const char *t)
{
	int pf[2];
	if (pipe(pf)) return;
	pid_t p = fork();
	if (p == 0) { dup2(pf[0], 0); close(pf[1]); if (dpy) close(ConnectionNumber(dpy)); execlp("sh", "sh", "-c", "wl-copy 2>/dev/null || xclip -selection clipboard 2>/dev/null", (char *)NULL); _exit(127); }
	close(pf[0]);
	if (write(pf[1], t, strlen(t)) < 0) {}
	close(pf[1]);
	if (p > 0) { signal(SIGCHLD, SIG_IGN); }
}

/* 本機環境：區網、閘道、DNS、我的連線來源（建議與預檢用） */
static void ctx_detect(void)
{
	memset(&CTX, 0, sizeof CTX);
	CTX.now = (long)time(NULL);
	const char *sc = getenv("SSH_CONNECTION");
	if (sc) sscanf(sc, "%47s", CTX.my_ip);
	struct ifaddrs *ifa, *p;
	if (getifaddrs(&ifa) == 0) {
		for (p = ifa; p; p = p->ifa_next) {
			if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET || (p->ifa_flags & IFF_LOOPBACK) || !(p->ifa_flags & IFF_UP)) continue;
			struct sockaddr_in *a = (struct sockaddr_in *)p->ifa_addr, *m = (struct sockaddr_in *)p->ifa_netmask;
			uint32_t ip = ntohl(a->sin_addr.s_addr), mk = ntohl(m->sin_addr.s_addr);
			int pre = __builtin_popcount(mk);
			if (!((ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8)) continue;
			uint32_t net = ip & mk; char b[32]; struct in_addr n = { htonl(net) };
			inet_ntop(AF_INET, &n, b, sizeof b);
			snprintf(CTX.lan, sizeof CTX.lan, "%s/%d", b, pre);
			break;
		}
		freeifaddrs(ifa);
	}
	FILE *f = fopen("/proc/net/route", "r");
	if (f) {
		char l[256]; if (fgets(l, sizeof l, f)) while (fgets(l, sizeof l, f)) {
			char ifn[32]; unsigned dst, gw, fl;
			if (sscanf(l, "%31s %x %x %x", ifn, &dst, &gw, &fl) == 4 && dst == 0 && (fl & 2)) { struct in_addr g = { gw }; inet_ntop(AF_INET, &g, CTX.gateway, sizeof CTX.gateway); break; }
		}
		fclose(f);
	}
	f = fopen("/etc/resolv.conf", "r");
	if (f) { char l[256]; while (fgets(l, sizeof l, f)) { char a[64]; if (sscanf(l, "nameserver %63s", a) == 1 && !fw_parse_ip(a, NULL, NULL) && !strchr(a, ':')) { fw_cpy(CTX.dns, sizeof CTX.dns, a); break; } } fclose(f); }
	if (getenv("POMELO_FW_FAKE_CTX")) sscanf(getenv("POMELO_FW_FAKE_CTX"), "%47[^,],%47[^,],%47[^,],%47s", CTX.my_ip, CTX.lan, CTX.gateway, CTX.dns);
}

/* ---------------------------------------------------------------- 載入（背景執行緒：pkexec 授權可能要等使用者輸入密碼） */
typedef struct {
	FwSnap snap; int snap_rc;
	char *env, *bans, *backups, *hist, *prot, *logs;
	int want_logs;
} Bundle;
static Bundle *NEWB;
static pthread_t load_th;
static volatile int load_done;
static pthread_mutex_t client_mu = PTHREAD_MUTEX_INITIALIZER;
static int want_logs_flag;

static void *load_main(void *a)
{
	Bundle *b = a;
	pthread_mutex_lock(&client_mu);
	b->snap_rc = fw_client_snapshot(CL, &b->snap);
	if (b->snap_rc == 0) {
		fw_client_call(CL, "env", NULL, 0, NULL, &b->env);
		fw_client_call(CL, "bans", NULL, 0, NULL, &b->bans);
		fw_client_call(CL, "backups", NULL, 0, NULL, &b->backups);
		fw_client_call(CL, "history", NULL, 0, NULL, &b->hist);
		fw_client_call(CL, "protect-status", NULL, 0, NULL, &b->prot);
		if (b->want_logs) fw_client_call(CL, "logs", NULL, 0, NULL, &b->logs);
	}
	pthread_mutex_unlock(&client_mu);
	__atomic_store_n(&load_done, 1, __ATOMIC_RELEASE);
	return NULL;
}
static void reload_start(void)
{
	if (loading) return;
	NEWB = calloc(1, sizeof *NEWB);
	NEWB->want_logs = want_logs_flag;
	loading = 1; load_done = 0;
	if (pthread_create(&load_th, NULL, load_main, NEWB)) { loading = 0; free(NEWB); NEWB = NULL; }
}
static void parse_bundle(Bundle *b)
{
	Jv *e = b->env ? jv_parse(b->env, strlen(b->env), NULL, 0) : NULL;
	fw_cpy(env_version, sizeof env_version, jv_str(e, "version", ""));
	fw_cpy(env_others, sizeof env_others, jv_str(e, "others", ""));
	fw_cpy(env_persist, sizeof env_persist, jv_str(e, "persist", ""));
	env_mixed = (int)jv_num(e, "mixed", 0); env_ipset = (int)jv_num(e, "ipset", 0); env_protect = (int)jv_num(e, "protect", 0);
	env_persist_kind = (int)jv_num(e, "persist_kind", 0); env_nft = (int)jv_num(e, "nft", 0); env_legacy = (int)jv_num(e, "legacy", 0);
	jv_free(e);
	free(BANS); BANS = NULL; nbans = 0;
	Jv *j = b->bans ? jv_parse(b->bans, strlen(b->bans), NULL, 0) : NULL;
	if (j && j->t == J_ARR) {
		BANS = calloc((size_t)j->cnt + 1, sizeof *BANS);
		for (int i = 0; i < j->cnt && i < 50000; i++) {
			BanRow *r = &BANS[nbans++];
			fw_cpy(r->ip, sizeof r->ip, jv_str(j->a[i], "ip", "")); fw_cpy(r->kind, sizeof r->kind, jv_str(j->a[i], "kind", "ban"));
			r->left = (long)jv_num(j->a[i], "left", -1); r->since = (long)jv_num(j->a[i], "since", 0); fw_cpy(r->reason, sizeof r->reason, jv_str(j->a[i], "reason", ""));
		}
	}
	jv_free(j);
	nbk = 0;
	j = b->backups ? jv_parse(b->backups, strlen(b->backups), NULL, 0) : NULL;
	if (j && j->t == J_ARR) for (int i = 0; i < j->cnt && nbk < 60; i++) { BackupRow *r = &BK[nbk++]; fw_cpy(r->name, sizeof r->name, jv_str(j->a[i], "name", "")); r->when = (long)jv_num(j->a[i], "time", 0); fw_cpy(r->why, sizeof r->why, jv_str(j->a[i], "why", "")); }
	jv_free(j);
	free(HIST); HIST = NULL; nhist = 0;
	j = b->hist ? jv_parse(b->hist, strlen(b->hist), NULL, 0) : NULL;
	if (j && j->t == J_ARR) {
		HIST = calloc((size_t)j->cnt + 1, sizeof *HIST);
		for (int i = j->cnt - 1; i >= 0 && nhist < 500; i--) { HistRow *r = &HIST[nhist++]; r->t = (long)jv_num(j->a[i], "t", 0); fw_cpy(r->uid, sizeof r->uid, jv_str(j->a[i], "uid", "")); fw_cpy(r->act, sizeof r->act, jv_str(j->a[i], "act", "")); fw_cpy(r->detail, sizeof r->detail, jv_str(j->a[i], "detail", "")); }
	}
	jv_free(j);
	j = b->prot ? jv_parse(b->prot, strlen(b->prot), NULL, 0) : NULL;
	prot_active = (int)jv_num(j, "active", 0); prot_conf = (int)jv_num(j, "configured", 0);
	{ char err[100]; const char *kv = jv_str(j, "conf", ""); if (!kv[0] || fw_protect_parse_kv(&PROT, kv, err, sizeof err)) fw_protect_defaults(&PROT, 1); }
	jv_free(j);
	if (b->logs) {
		free(LOGS); LOGS = NULL; nlogs = 0;
		j = jv_parse(b->logs, strlen(b->logs), NULL, 0);
		if (j && j->t == J_ARR) {
			LOGS = calloc((size_t)j->cnt + 1, sizeof *LOGS);
			for (int i = j->cnt - 1; i >= 0 && nlogs < 3000; i--) {
				LogRow *r = &LOGS[nlogs++];
				r->t = (long)jv_num(j->a[i], "t", 0); fw_cpy(r->prefix, sizeof r->prefix, jv_str(j->a[i], "prefix", "")); fw_cpy(r->src, sizeof r->src, jv_str(j->a[i], "src", ""));
				fw_cpy(r->dst, sizeof r->dst, jv_str(j->a[i], "dst", "")); fw_cpy(r->proto, sizeof r->proto, jv_str(j->a[i], "proto", "")); fw_cpy(r->iface, sizeof r->iface, jv_str(j->a[i], "iface", "")); r->dport = (int)jv_num(j->a[i], "dport", 0);
			}
		}
		jv_free(j);
	}
}

/* ---------------------------------------------------------------- 檢視模型：把快照＋暫存修改攤平成列 */
typedef struct { int v6; char table[12], name[40], policy[12]; int n, builtin; const FwChain *orig; FwChainEdit *ed; } VChain;
typedef struct { int kind; int ci; int pos; FwRule own; const FwRule *r; int is_new; unsigned long long pk, by; char ex[260]; } Row;
static VChain *VC; static int nvc;
static Row *ROWS; static int nrows;
static int f_table, f_fam, f_action, f_show_all;     /* 篩選：表、家族、動作、顯示全部鏈 */
static char f_search[64];
static int sel_row = -1;
static const char *const tables[] = { "filter", "nat", "mangle", "raw" };

static void view_free(void)
{
	for (int i = 0; i < nrows; i++) if (ROWS[i].kind == 1 && ROWS[i].r == &ROWS[i].own) fw_rule_free(&ROWS[i].own);
	free(ROWS); ROWS = NULL; nrows = 0;
	free(VC); VC = NULL; nvc = 0;
}
static int ci_contains(const char *h, const char *n)
{
	if (!n[0]) return 1;
	size_t nl = strlen(n);
	for (; *h; h++) if (!strncasecmp(h, n, nl)) return 1;
	return 0;
}
static FwChainEdit *edit_of(const FwChain *c)
{
	for (int i = 0; i < ES.n; i++) if (ES.e[i].v6 == c->v6 && !strcmp(ES.e[i].table, c->table) && !strcmp(ES.e[i].chain, c->name)) return &ES.e[i];
	return NULL;
}
static int target_class(const char *t) { return !strcmp(t, "ACCEPT") ? 1 : !strcmp(t, "DROP") ? 2 : !strcmp(t, "REJECT") ? 3 : 4; }
static void view_rebuild(void)
{
	view_free();
	if (!have_snap) return;
	VC = calloc((size_t)SNAP.nc + 1, sizeof *VC);
	/* 先算好最大列數：Row 裡有指向自己 own 的指標，不能 realloc */
	long cap = 16;
	for (int i = 0; i < SNAP.nc; i++) { FwChainEdit *e0 = edit_of(&SNAP.c[i]); cap += 1 + (e0 && e0->n > SNAP.c[i].nrules ? e0->n : SNAP.c[i].nrules); }
	ROWS = malloc((size_t)cap * sizeof *ROWS);
	for (int i = 0; i < SNAP.nc; i++) {
		const FwChain *c = &SNAP.c[i];
		if (strcmp(c->table, tables[f_table])) continue;
		if (f_fam == 1 && c->v6) continue;
		if (f_fam == 2 && !c->v6) continue;
		FwChainEdit *ed = edit_of(c);
		int n = ed ? ed->n : c->nrules;
		if (!f_show_all && !c->builtin && n == 0) continue;
		VChain *v = &VC[nvc++];
		v->v6 = c->v6; fw_cpy(v->table, sizeof v->table, c->table); fw_cpy(v->name, sizeof v->name, c->name); fw_cpy(v->policy, sizeof v->policy, ed ? ed->policy : c->policy);
		v->n = n; v->builtin = c->builtin; v->orig = c; v->ed = ed;
		Row *h = &ROWS[nrows++]; memset(h, 0, sizeof *h); h->kind = 0; h->ci = nvc - 1;
		for (int k = 0; k < n; k++) {
			Row *r = &ROWS[nrows]; memset(r, 0, sizeof *r);
			r->kind = 1; r->ci = nvc - 1; r->pos = k;
			if (ed) {
				fw_parse_rule(ed->lines[k], &r->own); r->own.v6 = c->v6; fw_cpy(r->own.table, sizeof r->own.table, c->table); r->own.idx = k + 1;
				r->r = &r->own; r->pk = ed->pk[k]; r->by = ed->by[k];
				const FwRule *o = k < c->nrules ? fw_chain_rule(&SNAP, c, k) : NULL;
				if (!(o && !strcmp(o->line, ed->lines[k]))) {
					int found = 0;
					for (int q = 0; q < c->nrules && !found; q++) { const FwRule *oo = fw_chain_rule(&SNAP, c, q); if (oo && !strcmp(oo->line, ed->lines[k])) found = 1; }
					r->is_new = !found ? 1 : 0;      /* 1＝新增或修改（位置變動只在差異預覽裡呈現） */
				}
			} else { r->r = fw_chain_rule(&SNAP, c, k); if (!r->r) continue; r->pk = r->r->pkts; r->by = r->r->bytes; }
			fw_rule_explain(r->r, r->ex, sizeof r->ex);
			/* 篩選 */
			if (f_action) {
				int tc = r->r->structured ? target_class(r->r->r.target) : 4;
				if (tc != f_action) { if (r->own.line) fw_rule_free(&r->own); continue; }
			}
			if (f_search[0] && !ci_contains(r->ex, f_search) && !ci_contains(r->r->line, f_search)) { if (r->own.line) fw_rule_free(&r->own); continue; }
			nrows++;
		}
		/* 有篩選時，沒有符合規則的鏈標頭也留著（讓使用者知道鏈存在），但內建鏈以外且沒有規則的就拿掉 */
		if ((f_action || f_search[0]) && ROWS[nrows - 1].kind == 0 && !c->builtin) nrows--;
	}
}
static __attribute__((unused)) int es_dirty(void) { return ES.n > 0; }
static char import_note[300];
static void es_clear(void) { fw_edit_free(&ES); view_rebuild(); sel_row = -1; import_note[0] = 0; }
static void apply_loaded(Bundle *b)
{
	if (have_snap && !ES.n) fw_snap_free(&SNAP);
	else if (have_snap) { fw_snap_free(&SNAP); }
	have_snap = 0;
	if (b->snap_rc == 0) { SNAP = b->snap; have_snap = 1; load_failed = 0; }
	else { load_failed = b->snap_rc ? b->snap_rc : 1; }
	if (b->snap_rc == 0) { parse_bundle(b); fw_snap_owners(&SNAP, owners, sizeof owners); }
	free(b->env); free(b->bans); free(b->backups); free(b->hist); free(b->prot); free(b->logs);
	free(b);
}
#endif
