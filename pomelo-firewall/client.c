/* SPDX-License-Identifier: GPL-3.0-or-later */
/* client.c — 用戶端：經 pkexec 啟動一個常駐的 helper（只需要授權一次），以及匯出匯入、批次產生 */
#include "fw.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>

#ifndef HELPER_PATH
#define HELPER_PATH "/usr/libexec/pomelo/pomelo-firewall-helper"
#endif
const char *fw_helper_path(void) { const char *e = getenv("POMELO_FW_HELPER"); return e && *e ? e : HELPER_PATH; }

struct FwClient { pid_t pid; FILE *to, *from; int fake; char fakedir[300]; };
FwClient *fw_client_open(void)
{
	FwClient *c = calloc(1, sizeof *c);
	const char *f = getenv("POMELO_FW_FAKE");
	if (f && *f) { c->fake = 1; fw_cpy(c->fakedir, sizeof c->fakedir, f); }
	return c;
}
int fw_client_fake(const FwClient *c) { return c && c->fake; }
void fw_client_close(FwClient *c)
{
	if (!c) return;
	if (c->to) fclose(c->to);
	if (c->from) fclose(c->from);
	if (c->pid > 0) { kill(c->pid, SIGTERM); waitpid(c->pid, NULL, 0); }
	free(c);
}
static int start(FwClient *c)
{
	int in[2], ou[2];
	if (pipe2(in, O_CLOEXEC) || pipe2(ou, O_CLOEXEC)) return -1;
	pid_t p = fork();
	if (p < 0) return -1;
	if (p == 0) {
		dup2(in[0], 0); dup2(ou[1], 1);
		if (geteuid() == 0) execl(fw_helper_path(), "pomelo-firewall-helper", "serve", (char *)NULL);
		else execlp("pkexec", "pkexec", fw_helper_path(), "serve", (char *)NULL);
		_exit(127);
	}
	close(in[0]); close(ou[1]);
	c->pid = p; c->to = fdopen(in[1], "w"); c->from = fdopen(ou[0], "r");
	return c->to && c->from ? 0 : -1;
}
static char *fake_read(const FwClient *c, const char *name)
{
	char p[400]; snprintf(p, sizeof p, "%s/%s", c->fakedir, name);
	return fw_slurp(p, 8 << 20, NULL);
}
int fw_client_call(FwClient *c, const char *verb, const char *const *args, int nargs, const char *payload, char **out)
{
	*out = NULL;
	if (c->fake) {
		const char *file = NULL; int rc = 0;
		if (!strcmp(verb, "snapshot")) file = "snapshot.txt";
		else if (!strcmp(verb, "env")) file = "env.json";
		else if (!strcmp(verb, "bans")) file = "bans.json";
		else if (!strcmp(verb, "backups")) file = "backups.json";
		else if (!strcmp(verb, "history")) file = "history.json";
		else if (!strcmp(verb, "protect-status")) file = "protect.json";
		else if (!strcmp(verb, "logs")) file = "logs.json";
		else if (!strcmp(verb, "pending")) file = "pending.json";
		else if (!strcmp(verb, "apply")) {
			char p[400]; snprintf(p, sizeof p, "%s/last-batch.txt", c->fakedir);
			if (payload) fw_atomic_write(p, payload, strlen(payload), 0644);
			char *ac = fake_read(c, "apply-result.json");
			if (ac) { *out = ac; return atoi(strstr(ac, "\"code\":") ? strstr(ac, "\"code\":") + 7 : "0"); }
			*out = strdup("{\"ok\":true,\"code\":0,\"backup\":\"20261114-120000-000\",\"deadline\":0}\n");
			return 0;
		}
		else { *out = strdup("{\"ok\":true}\n"); return 0; }
		*out = fake_read(c, file);
		if (!*out) *out = strdup(!strcmp(verb, "snapshot") ? "" : "{\"ok\":true}\n");
		(void)args; (void)nargs;
		return rc;
	}
	if (!c->to && start(c)) return -1;
	size_t pl = payload ? strlen(payload) : 0;
	fprintf(c->to, "REQ %s %d %zu\n", verb, nargs, pl);
	for (int i = 0; i < nargs; i++) {
		for (const char *a = args[i]; *a; a++) if (*a == '\n' || *a == '\r') return -1;
		fprintf(c->to, "%s\n", args[i]);
	}
	if (pl) fwrite(payload, 1, pl, c->to);
	if (fflush(c->to)) return -1;
	char line[128]; int rc; size_t n;
	if (!fgets(line, sizeof line, c->from)) {
		int st = 0; waitpid(c->pid, &st, 0); c->pid = 0;
		fclose(c->to); fclose(c->from); c->to = c->from = NULL;
		return WIFEXITED(st) ? WEXITSTATUS(st) : -1;      /* pkexec：126＝沒有授權、127＝取消 */
	}
	if (sscanf(line, "RES %d %zu", &rc, &n) != 2 || n > (128u << 20)) return -1;
	char *b = malloc(n + 1);
	size_t got = 0;
	while (got < n) { size_t r = fread(b + got, 1, n - got, c->from); if (r == 0) { free(b); return -1; } got += r; }
	b[n] = 0;
	*out = b;
	return rc;
}
int fw_client_snapshot(FwClient *c, FwSnap *s)
{
	char *o;
	int rc = fw_client_call(c, "snapshot", NULL, 0, NULL, &o);
	if (rc != 0 || !o) { free(o); return rc ? rc : -1; }
	memset(s, 0, sizeof *s);
	char *m = strstr(o, "\n#--v6--\n");
	if (m) { *m = 0; fw_snap_parse(s, o, 0); fw_snap_parse(s, m + 9, 1); }
	else fw_snap_parse(s, o, 0);
	free(o);
	return 0;
}
int fw_batch_build(const FwEditSet *es, int timeout, int accept_risk, const char *client_ip, int force, Sb *o)
{
	sb_printf(o, "POMELO-FW-BATCH 1\nTIMEOUT %d\nACCEPT-RISK %d\nFORCE %d\n", timeout, accept_risk, force);
	if (client_ip && client_ip[0]) sb_printf(o, "CLIENT-IP %s\n", client_ip);
	for (int i = 0; i < es->n; i++) {
		const FwChainEdit *e = &es->e[i];
		sb_printf(o, "CHAIN %d %s %s %016llx\n", e->v6 ? 6 : 4, e->table, e->chain, (unsigned long long)e->base_hash);
		if (strcmp(e->policy, e->policy0) && (!strcmp(e->policy, "ACCEPT") || !strcmp(e->policy, "DROP"))) sb_printf(o, "POLICY %s\n", e->policy);
		for (int k = 0; k < e->n; k++) sb_printf(o, "RULE %s\n", e->lines[k]);
	}
	return 0;
}
/* ------------------------------------------------------------ 匯出 */
static void dump_family(const FwSnap *s, int v6, Sb *o)
{
	char done[16][12]; int nd = 0;
	for (int i = 0; i < s->nc; i++) {
		if (s->c[i].v6 != v6) continue;
		int seen = 0;
		for (int k = 0; k < nd; k++) if (!strcmp(done[k], s->c[i].table)) seen = 1;
		if (seen || nd >= 16) continue;
		fw_cpy(done[nd++], 12, s->c[i].table);
		sb_printf(o, "*%s\n", s->c[i].table);
		for (int j = 0; j < s->nc; j++) if (s->c[j].v6 == v6 && !strcmp(s->c[j].table, s->c[i].table)) sb_printf(o, ":%s %s [0:0]\n", s->c[j].name, s->c[j].policy);
		for (int j = 0; j < s->nr; j++) if (s->r[j].v6 == v6 && !strcmp(s->r[j].table, s->c[i].table)) sb_printf(o, "%s\n", s->r[j].line);
		sb_add(o, "COMMIT\n");
	}
}
int fw_export_iptables(const FwSnap *s, Sb *o)
{
	sb_printf(o, "# Pomelo 防火牆管理員匯出（iptables-save 格式，不含計數）\n");
	dump_family(s, 0, o);
	sb_add(o, "# ip6tables\n");
	dump_family(s, 1, o);
	return 0;
}
int fw_export_json(const FwSnap *s, Sb *o)
{
	sb_printf(o, "{\"format\":\"pomelo-firewall\",\"version\":1,\"exported\":%ld,\"chains\":[", (long)time(NULL));
	for (int i = 0; i < s->nc; i++) {
		const FwChain *c = &s->c[i];
		sb_printf(o, "%s{\"ipv6\":%s,\"table\":\"%s\",\"chain\":\"%s\",\"policy\":\"%s\",\"rules\":[", i ? "," : "", c->v6 ? "true" : "false", c->table, c->name, c->policy);
		for (int k = 0; k < c->nrules; k++) {
			const FwRule *r = fw_chain_rule(s, c, k);
			if (!r) break;
			char ex[300]; fw_rule_explain(r, ex, sizeof ex);
			sb_printf(o, "%s{\"line\":", k ? "," : ""); sb_json_str(o, r->line); sb_add(o, ",\"explain\":"); sb_json_str(o, ex);
			sb_printf(o, ",\"editable\":%s}", r->structured ? "true" : "false");
		}
		sb_add(o, "]}");
	}
	sb_add(o, "]}\n");
	return 0;
}
/* ------------------------------------------------------------ 匯入 */
static int import_chain(const FwSnap *cur, FwEditSet *es, int v6, const char *table, const char *chain, const char *policy, char **lines, int n, Sb *rep, int *nrej)
{
	FwChain *c = fw_snap_chain((FwSnap *)cur, v6, table, chain);
	if (!c) { sb_printf(rep, "略過：系統沒有這條鏈 %s %s/%s\n", v6 ? "IPv6" : "IPv4", table, chain); (*nrej)++; return 0; }
	if (!fw_chain_editable(chain)) { sb_printf(rep, "略過：鏈 %s 由 %s 管理（預設唯讀）\n", chain, fw_chain_owner(chain)); (*nrej)++; return 0; }
	FwChainEdit *e = fw_edit_chain(es, cur, c);
	while (e->n) fw_edit_delete(e, e->n - 1);
	for (int i = 0; i < n; i++) {
		FwRule r;
		char sp[700], want[800], canon[800];
		const char *use = lines[i];
		int ok = 0;
		/* 與目前這條鏈已有的原文相同（含不認得的規則）→ 沿用；否則必須是結構化並通過往返驗證 */
		for (int k = 0; k < c->nrules && !ok; k++) { const FwRule *o = fw_chain_rule(cur, c, k); if (o && !strcmp(o->line, lines[i])) ok = 2; }
		if (!ok && fw_parse_rule(lines[i], &r) == 0 && r.structured && !strcmp(r.chain, chain) && fw_rule_spec(&r.r, sp, sizeof sp, NULL, 0) == 0) {
			snprintf(want, sizeof want, "-A %s %s", chain, sp);
			if (!strcmp(want, lines[i])) ok = 1;
			else {      /* 寫法不同但意思相同（例如 icmp-type 8 與 echo-request）：改用標準寫法 */
				FwRule w;
				if (fw_parse_rule(want, &w) == 0 && w.structured && !memcmp(&w.r, &r.r, sizeof w.r)) { ok = 1; fw_cpy(canon, sizeof canon, want); use = canon; }
				fw_rule_free(&w);
			}
			if (ok) { const char *a[2] = { r.r.src, r.r.dst }; for (int k = 0; k < 2; k++) if (a[k][0] && (strchr(a[k], ':') != NULL) != v6) ok = 0; }
			fw_rule_free(&r);
		}
		if (!ok) { sb_printf(rep, "拒絕：%s/%s 第 %d 條無法驗證（不認得的選項、格式不對或位址家族不符）：%.100s\n", table, chain, i + 1, lines[i]); (*nrej)++; continue; }
		fw_edit_insert(e, e->n, use);
	}
	if (c->builtin && policy && (!strcmp(policy, "ACCEPT") || !strcmp(policy, "DROP"))) fw_cpy(e->policy, sizeof e->policy, policy);
	return 0;
}
int fw_import_text(const char *text, size_t len, const FwSnap *cur, FwEditSet *es, Sb *rep, int *nrej)
{
	*nrej = 0;
	if (len > (4u << 20)) { sb_add(rep, "檔案太大（上限 4 MB）\n"); return -1; }
	if (!fw_utf8_ok(text) && memchr(text, 0, len)) { sb_add(rep, "檔案含有二進位資料\n"); return -1; }
	const char *p = text;
	while (*p == ' ' || *p == '\n' || *p == '\t') p++;
	int total = 0;
	if (*p == '{') {
		char err[100];
		Jv *j = jv_parse(text, len, err, sizeof err);
		if (!j) { sb_printf(rep, "JSON 錯誤：%s\n", err); return -1; }
		const Jv *ch = jv_get(j, "chains");
		if (strcmp(jv_str(j, "format", ""), "pomelo-firewall") || !ch || ch->t != J_ARR || jv_num(j, "version", 0) != 1) { sb_add(rep, "不是 Pomelo 防火牆的匯出檔（format／version）\n"); jv_free(j); return -1; }
		for (int i = 0; i < ch->cnt; i++) {
			const Jv *c = ch->a[i], *rs = jv_get(c, "rules");
			const char *tb = jv_str(c, "table", ""), *cn = jv_str(c, "chain", "");
			if (!rs || rs->t != J_ARR || !fw_valid_chain_name(tb) || !fw_valid_chain_name(cn)) { sb_add(rep, "略過格式不對的鏈\n"); (*nrej)++; continue; }
			char **lines = calloc((size_t)rs->cnt + 1, sizeof *lines);
			int n = 0;
			for (int k = 0; k < rs->cnt; k++) { const char *l = jv_str(rs->a[k], "line", NULL); if (l && strlen(l) < 8000) lines[n++] = (char *)l; }
			total += n;
			if (total > 20000) { sb_add(rep, "規則太多（上限 20000）\n"); free(lines); jv_free(j); return -1; }
			const Jv *v6 = jv_get(c, "ipv6");
			import_chain(cur, es, v6 && v6->n != 0, tb, cn, jv_str(c, "policy", NULL), lines, n, rep, nrej);
			free(lines);
		}
		jv_free(j);
		return 0;
	}
	/* iptables-save 格式：用同一個解析器；"# ip6tables" 之後是 IPv6 */
	char *copy = malloc(len + 1); memcpy(copy, text, len); copy[len] = 0;
	char *v6 = strstr(copy, "\n# ip6tables");
	FwSnap imp; memset(&imp, 0, sizeof imp);
	if (v6) { *v6 = 0; fw_snap_parse(&imp, copy, 0); fw_snap_parse(&imp, v6 + 1, 1); } else fw_snap_parse(&imp, copy, 0);
	if (imp.nlines_bad) sb_printf(rep, "注意：有 %d 行格式不認得，已略過\n", imp.nlines_bad);
	if (imp.nr > 20000) { sb_add(rep, "規則太多（上限 20000）\n"); fw_snap_free(&imp); free(copy); return -1; }
	for (int i = 0; i < imp.nc; i++) {
		FwChain *c = &imp.c[i];
		char **lines = calloc((size_t)c->nrules + 1, sizeof *lines);
		for (int k = 0; k < c->nrules; k++) { const FwRule *r = fw_chain_rule(&imp, c, k); lines[k] = r ? r->line : ""; }
		import_chain(cur, es, c->v6, c->table, c->name, c->policy, lines, c->nrules, rep, nrej);
		free(lines);
	}
	fw_snap_free(&imp); free(copy);
	return 0;
}
