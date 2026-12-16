/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-firewall-helper — 特權輔助程式（經 pkexec 以 root 執行）
 *
 * 只接受固定的子命令與已驗證的結構化參數；不接受任意 iptables 指令或檔案路徑：
 *   - 規則只能是「目前那條鏈裡原本就有的原文」或「通過 fw_parse_rule＋fw_rule_spec 往返驗證的結構化規則」；
 *   - 所有外部指令都用 argv 陣列執行（不經過 shell）；
 *   - 每次寫回都先建立備份，30 秒內沒有 confirm 就還原（systemd-run 暫時單元或脫離的子行程）。
 * 輸出：JSON（一行一個物件）或文字。結束碼：0 成功、1 一般失敗、2 規則被別人改動、3 預檢發現風險（沒有套用）、4 參數錯誤。
 *
 *   helper snapshot | env | backups | pending | history | bans | protect-status
 *   helper apply            （stdin：批次，見 parse_batch）
 *   helper confirm | revert | revert-pending | backup [原因] | restore 名稱 | persist
 *   helper protect-apply    （stdin：key=value）| protect-remove
 *   helper ban IP [秒|10m|1h|perm] [原因] | unban IP | allow IP | unallow IP
 *   helper boot-enable | boot-disable | boot-restore
 *   helper serve            （常駐的指令通道：GUI 只需要授權一次）
 */
#include "fw.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>
#include <signal.h>
#include <sys/wait.h>

static char self_path[256] = "/usr/libexec/pomelo/pomelo-firewall-helper";

static void jerr(Sb *o, int code, const char *msg)
{
	sb_printf(o, "{\"ok\":false,\"code\":%d,\"msg\":", code);
	sb_json_str(o, msg);
	sb_add(o, "}\n");
}
static void raw_snapshot(Sb *o)
{
	fw_ensure_filter();
	char *a4[] = { "iptables-save", "-c", NULL }, *a6[] = { "ip6tables-save", "-c", NULL };
	char *t = NULL;
	if (fw_run(a4, NULL, &t, 64 << 20, 20) == 0 && t) sb_add(o, t);
	free(t); t = NULL;
	sb_add(o, "\n#--v6--\n");
	if (fw_run(a6, NULL, &t, 64 << 20, 20) == 0 && t) sb_add(o, t);
	free(t);
}
/* 批次格式（每行一個指令）：
 *   POMELO-FW-BATCH 1 / TIMEOUT 秒 / ACCEPT-RISK 0|1 / FORCE 0|1 / CLIENT-IP 位址
 *   CHAIN 4|6 表 鏈 雜湊（16 位十六進位）/ POLICY ACCEPT|DROP / RULE -A 鏈 …（修改後該鏈的每一條規則，依序） */
static int parse_batch(const char *text, FwSnap *cur, FwEditSet *es, int *timeout, int *accept_risk, int *force, char *client, size_t cn, char *err, size_t en)
{
	*timeout = 30; *accept_risk = 0; *force = 0; client[0] = 0;
	if (strlen(text) > (32u << 20)) { snprintf(err, en, "批次太大"); return -1; }
	FwChainEdit *e = NULL;
	char *used = NULL; int nused = 0;
	int lineno = 0, first = 1;
	for (const char *p = text; *p; ) {
		const char *nl = strchr(p, '\n'); size_t l = nl ? (size_t)(nl - p) : strlen(p);
		p += l + (nl ? 1 : 0);
		lineno++;
		if (l == 0) continue;
		if (l > 8200) { snprintf(err, en, "第 %d 行太長", lineno); return -1; }
		char line[8300]; memcpy(line, p - l - (nl ? 1 : 0), l); line[l] = 0;
		if (first) { if (strcmp(line, "POMELO-FW-BATCH 1")) { snprintf(err, en, "批次標頭不對"); return -1; } first = 0; continue; }
		if (!strncmp(line, "TIMEOUT ", 8)) { int v = atoi(line + 8); if (v < 0 || v > 600) { snprintf(err, en, "TIMEOUT 要在 0–600 秒"); return -1; } *timeout = v; }
		else if (!strncmp(line, "ACCEPT-RISK ", 12)) *accept_risk = line[12] == '1';
		else if (!strncmp(line, "FORCE ", 6)) *force = line[6] == '1';
		else if (!strncmp(line, "CLIENT-IP ", 10)) { char n2[64]; if (fw_valid_target_ip(line + 10, n2, sizeof n2) == 0) fw_cpy(client, cn, n2); }
		else if (!strncmp(line, "CHAIN ", 6)) {
			char f[4], tb[16], ch[48], hs[32];
			if (sscanf(line + 6, "%3s %15s %47s %31s", f, tb, ch, hs) != 4 || (strcmp(f, "4") && strcmp(f, "6")) || !fw_valid_chain_name(tb) || !fw_valid_chain_name(ch) || strlen(hs) != 16) { snprintf(err, en, "第 %d 行：CHAIN 格式不對", lineno); return -1; }
			for (char *c = hs; *c; c++) if (!isxdigit((unsigned char)*c)) { snprintf(err, en, "第 %d 行：雜湊不對", lineno); return -1; }
			FwChain *c = fw_snap_chain(cur, f[0] == '6', tb, ch);
			if (!c) { snprintf(err, en, "第 %d 行：沒有這條鏈 %s/%s", lineno, tb, ch); return -1; }
			if (!*force && !fw_chain_editable(ch)) { snprintf(err, en, "鏈 %s 由 %s 管理，預設唯讀", ch, fw_chain_owner(ch)); return -1; }
			if (es->n >= es->cap) { es->cap = es->cap ? es->cap * 2 : 4; es->e = realloc(es->e, (size_t)es->cap * sizeof *es->e); }
			e = &es->e[es->n++];
			memset(e, 0, sizeof *e);
			e->v6 = c->v6; fw_cpy(e->table, sizeof e->table, c->table); fw_cpy(e->chain, sizeof e->chain, c->name);
			fw_cpy(e->policy, sizeof e->policy, c->policy); fw_cpy(e->policy0, sizeof e->policy0, c->policy);
			e->base_hash = strtoull(hs, NULL, 16);
			free(used); nused = c->nrules; used = calloc((size_t)nused + 1, 1);
		}
		else if (!strncmp(line, "POLICY ", 7)) {
			if (!e) { snprintf(err, en, "POLICY 之前要先有 CHAIN"); return -1; }
			FwChain *c = fw_snap_chain(cur, e->v6, e->table, e->chain);
			if (!c || !c->builtin || (strcmp(line + 7, "ACCEPT") && strcmp(line + 7, "DROP"))) { snprintf(err, en, "第 %d 行：政策只能是內建鏈的 ACCEPT 或 DROP", lineno); return -1; }
			fw_cpy(e->policy, sizeof e->policy, line + 7);
		}
		else if (!strncmp(line, "RULE ", 5)) {
			if (!e) { snprintf(err, en, "RULE 之前要先有 CHAIN"); return -1; }
			const char *rl = line + 5;
			FwChain *c = fw_snap_chain(cur, e->v6, e->table, e->chain);
			int ok = 0;
			unsigned long long pk = 0, by = 0;
			/* (a) 與這條鏈目前某條原文完全相同（含不認得的規則）→ 沿用，保留計數 */
			for (int i = 0; i < c->nrules; i++) {
				const FwRule *r = fw_chain_rule(cur, c, i);
				if (r && !used[i] && !strcmp(r->line, rl)) { used[i] = 1; ok = 1; pk = r->pkts; by = r->bytes; break; }
			}
			/* (b) 結構化並且通過往返驗證 */
			if (!ok) {
				FwRule r;
				if (fw_parse_rule(rl, &r) == 0 && r.structured && !strcmp(r.chain, e->chain)) {
					char sp[700], want[800];
					if (fw_rule_spec(&r.r, sp, sizeof sp, NULL, 0) == 0) {
						snprintf(want, sizeof want, "-A %s %s", e->chain, sp);
						if (!strcmp(want, rl)) {
							int fam_ok = 1;
							const char *a[2] = { r.r.src, r.r.dst };
							for (int k = 0; k < 2; k++) if (a[k][0] && (strchr(a[k], ':') != NULL) != e->v6) fam_ok = 0;
							ok = fam_ok;
						}
					}
				}
				fw_rule_free(&r);
			}
			if (!ok) { snprintf(err, en, "第 %d 行：規則沒有通過驗證（不是原有的規則，也不是合法的結構化規則）", lineno); return -1; }
			if (e->n + 1 >= e->cap) { e->cap = e->cap ? e->cap * 2 : 16; e->lines = realloc(e->lines, (size_t)e->cap * sizeof *e->lines); e->pk = realloc(e->pk, (size_t)e->cap * sizeof *e->pk); e->by = realloc(e->by, (size_t)e->cap * sizeof *e->by); }
			e->lines[e->n] = strdup(rl); e->pk[e->n] = pk; e->by[e->n] = by; e->n++;
		}
		else { snprintf(err, en, "第 %d 行：不認得的指令", lineno); return -1; }
	}
	free(used);
	if (first) { snprintf(err, en, "空的批次"); return -1; }
	return 0;
}
static int cmd_apply(const char *payload, Sb *o)
{
	char err[400], client[64];
	int timeout, risk, force;
	FwSnap cur; FwEditSet es; memset(&es, 0, sizeof es);
	if (fw_read_snapshot(&cur)) { jerr(o, 1, "無法讀取 iptables"); return 1; }
	if (parse_batch(payload, &cur, &es, &timeout, &risk, &force, client, sizeof client, err, sizeof err)) { jerr(o, 4, err); fw_edit_free(&es); fw_snap_free(&cur); return 4; }
	FwSession ses[24]; int ns = fw_sessions(ses, 23);
	if (client[0]) { fw_cpy(ses[ns].ip, sizeof ses[ns].ip, client); ses[ns].lport = 22; fw_cpy(ses[ns].what, sizeof ses[ns].what, "client"); ns++; }
	Sb warn; sb_init(&warn);
	int nw = fw_precheck(&es, &cur, ses, ns, &warn);
	if (nw && !risk) {
		sb_printf(o, "{\"ok\":false,\"code\":3,\"msg\":"); sb_json_str(o, _("預檢發現風險，沒有套用"));
		sb_add(o, ",\"warnings\":"); sb_json_str(o, warn.p); sb_add(o, "}\n");
		sb_free(&warn); fw_edit_free(&es); fw_snap_free(&cur);
		return 3;
	}
	sb_free(&warn);
	int r = fw_apply_edits(&es, err, sizeof err);
	if (r) { jerr(o, r == 2 ? 2 : 1, err); fw_edit_free(&es); fw_snap_free(&cur); return r == 2 ? 2 : 1; }
	/* 必須讀完所有備份再排序，names[0] 才是最新的（只讀前幾筆會挑到舊的備份：還原會還原到錯的版本） */
	static char names[200][48]; static long when[200];
	int nb = fw_backup_list(names, when, 200);
	long deadline = 0;
	if (timeout > 0 && nb > 0) {
		if (fw_pending_start(names[0], timeout, self_path, err, sizeof err)) { jerr(o, 1, err); return 1; }
		deadline = (long)time(NULL) + timeout;
	}
	Sb d; sb_init(&d);
	fw_edit_diff(&es, &cur, &d);
	fw_history_add("apply", d.p ? d.p : "");
	sb_free(&d);
	sb_printf(o, "{\"ok\":true,\"code\":0,\"backup\":\"%s\",\"deadline\":%ld}\n", nb ? names[0] : "", deadline);
	fw_edit_free(&es); fw_snap_free(&cur);
	return 0;
}
static int cmd_dispatch(const char *v, char **a, int na, const char *payload, Sb *o)
{
	char err[400] = "";
	if (!strcmp(v, "snapshot")) { raw_snapshot(o); return 0; }
	if (!strcmp(v, "env")) {
		FwEnv e; fw_env_detect(&e);
		sb_printf(o, "{\"ok\":true,\"iptables\":%d,\"ip6tables\":%d,\"ipset\":%d,\"nft\":%d,\"legacy\":%d,\"mixed\":%d,\"version\":", e.have_ipt, e.have_ip6t, e.have_ipset, e.nft_backend, e.legacy_backend, e.mixed);
		sb_json_str(o, e.version); sb_add(o, ",\"others\":"); sb_json_str(o, e.others); sb_add(o, ",\"persist\":"); sb_json_str(o, e.persist);
		sb_printf(o, ",\"persist_kind\":%d,\"protect\":%d}\n", e.persist_kind, fw_ops_protect_active());
		return 0;
	}
	if (!strcmp(v, "apply")) return cmd_apply(payload ? payload : "", o);
	if (!strcmp(v, "confirm")) { int r = fw_pending_confirm(); sb_printf(o, "{\"ok\":true,\"had_pending\":%d}\n", r == 0); return 0; }
	if (!strcmp(v, "revert")) { int r = fw_pending_revert(1); if (r == 1) { jerr(o, 1, "沒有待確認的變更"); return 1; } sb_printf(o, "{\"ok\":%s,\"code\":%d}\n", r == 0 ? "true" : "false", r); return r == 0 ? 0 : 1; }
	if (!strcmp(v, "revert-pending")) { int r = fw_pending_revert(0); sb_printf(o, "{\"ok\":true,\"code\":%d}\n", r); return 0; }
	if (!strcmp(v, "pending")) { long d; char b[64]; if (fw_pending_info(&d, b, sizeof b)) sb_add(o, "{\"pending\":false}\n"); else sb_printf(o, "{\"pending\":true,\"deadline\":%ld,\"backup\":\"%s\"}\n", d, b); return 0; }
	if (!strcmp(v, "backup")) { char n[48]; if (fw_backup_make(na > 0 ? a[0] : "手動備份", n, sizeof n)) { jerr(o, 1, "備份失敗"); return 1; } fw_history_add("backup", n); sb_printf(o, "{\"ok\":true,\"name\":\"%s\"}\n", n); return 0; }
	if (!strcmp(v, "backups")) {
		char names[100][48]; long when[100];
		int n = fw_backup_list(names, when, 100);
		sb_add(o, "[");
		for (int i = 0; i < n; i++) {
			char p[400], d[300]; fw_backup_dir(d, sizeof d); snprintf(p, sizeof p, "%s/%s.meta", d, names[i]);
			char *m = fw_slurp(p, 400, NULL); if (m) { char *nl = strchr(m, '\n'); if (nl) *nl = 0; }
			sb_printf(o, "%s{\"name\":\"%s\",\"time\":%ld,\"why\":", i ? "," : "", names[i], when[i]); sb_json_str(o, m ? m : ""); sb_add(o, "}");
			free(m);
		}
		sb_add(o, "]\n");
		return 0;
	}
	if (!strcmp(v, "restore")) {
		if (na < 1) { jerr(o, 4, "缺少備份名稱"); return 4; }
		char pre[48];
		fw_backup_make("還原前自動備份", pre, sizeof pre);
		int r = fw_restore_backup(a[0]);
		if (r) { jerr(o, 1, "還原失敗（名稱不存在或 iptables-restore 失敗）"); return 1; }
		fw_history_add("restore", a[0]);
		sb_printf(o, "{\"ok\":true,\"pre\":\"%s\"}\n", pre);
		return 0;
	}
	if (!strcmp(v, "persist")) { char m[400]; int r = fw_save_persist(m, sizeof m); sb_printf(o, "{\"ok\":%s,\"code\":%d,\"msg\":", r == 0 ? "true" : "false", r); sb_json_str(o, m); sb_add(o, "}\n"); if (r == 0) fw_history_add("persist", m); return r == 0 ? 0 : 1; }
	if (!strcmp(v, "history")) {
		char p[300]; snprintf(p, sizeof p, "%s/history.log", fw_var_dir());
		char *t = fw_slurp(p, 4 << 20, NULL);
		sb_add(o, "[");
		if (t) {
			int first = 1;
			for (char *sp, *line = strtok_r(t, "\n", &sp); line; line = strtok_r(NULL, "\n", &sp)) {
				char *f1 = strchr(line, '\t'); if (!f1) continue; *f1++ = 0;
				char *f2 = strchr(f1, '\t'); if (!f2) continue; *f2++ = 0;
				char *f3 = strchr(f2, '\t'); if (!f3) continue; *f3++ = 0;
				sb_printf(o, "%s{\"t\":%ld,\"uid\":", first ? "" : ",", atol(line)); sb_json_str(o, f1); sb_add(o, ",\"act\":"); sb_json_str(o, f2); sb_add(o, ",\"detail\":"); sb_json_str(o, f3); sb_add(o, "}");
				first = 0;
			}
		}
		free(t);
		sb_add(o, "]\n");
		return 0;
	}
	if (!strcmp(v, "bans")) { fw_ops_bans_json(o); sb_add(o, "\n"); return 0; }
	if (!strcmp(v, "ban")) {
		if (na < 1) { jerr(o, 4, "缺少 IP"); return 4; }
		long secs = 3600;
		if (na > 1 && fw_parse_duration(a[1], &secs)) { jerr(o, 4, "時間格式不對（例如 600、10m、1h、2d、perm）"); return 4; }
		char rs[80] = "manual"; if (na > 2) { rs[0] = 0; for (int i = 2; i < na && strlen(rs) + strlen(a[i]) + 2 < sizeof rs; i++) { if (rs[0]) strcat(rs, " "); strcat(rs, a[i]); } }
		if (fw_ops_ban(a[0], secs, rs, err, sizeof err)) { jerr(o, 1, err); return 1; }
		sb_add(o, "{\"ok\":true}\n"); return 0;
	}
	if (!strcmp(v, "unban")) { if (na < 1) { jerr(o, 4, "缺少 IP"); return 4; } if (fw_ops_unban(a[0], err, sizeof err)) { jerr(o, 1, err); return 1; } sb_add(o, "{\"ok\":true}\n"); return 0; }
	if (!strcmp(v, "allow") || !strcmp(v, "unallow")) { if (na < 1) { jerr(o, 4, "缺少 IP"); return 4; } if (fw_ops_allow(a[0], v[0] == 'a', err, sizeof err)) { jerr(o, 1, err); return 1; } sb_add(o, "{\"ok\":true}\n"); return 0; }
	if (!strcmp(v, "protect-status")) {
		FwProtect p; int have = fw_protect_load(&p) == 0;
		Sb kv; sb_init(&kv); fw_protect_format_kv(&p, &kv);
		sb_printf(o, "{\"ok\":true,\"active\":%d,\"configured\":%d,\"conf\":", fw_ops_protect_active(), have); sb_json_str(o, kv.p ? kv.p : ""); sb_add(o, "}\n");
		sb_free(&kv);
		return 0;
	}
	if (!strcmp(v, "protect-apply")) {
		FwProtect p;
		if (fw_protect_parse_kv(&p, payload ? payload : "", err, sizeof err)) { jerr(o, 4, err); return 4; }
		int r = fw_ops_protect_apply(&p, err, sizeof err);
		if (r == -1) { jerr(o, 1, err); return 1; }
		sb_printf(o, "{\"ok\":true,\"code\":%d,\"msg\":", r); sb_json_str(o, r ? err : ""); sb_add(o, "}\n");
		return 0;
	}
	if (!strcmp(v, "protect-remove")) { fw_ops_protect_remove(err, sizeof err); sb_add(o, "{\"ok\":true}\n"); return 0; }
	if (!strcmp(v, "boot-enable") || !strcmp(v, "boot-disable") || !strcmp(v, "boot-restore")) {
		char p4[300], p6[300];
		snprintf(p4, sizeof p4, "%s/boot.v4", fw_var_dir()); snprintf(p6, sizeof p6, "%s/boot.v6", fw_var_dir());
		if (!strcmp(v, "boot-enable")) {
			FwSnap s; FwEnv e; fw_env_detect(&e);
			if (fw_read_snapshot(&s)) { jerr(o, 1, "無法讀取規則"); return 1; }
			char own[200];
			if (fw_snap_owners(&s, own, sizeof own) || e.others[0] || e.persist_kind) { snprintf(err, sizeof err, "不建議啟用：%s %s %s", own, e.others, e.persist_kind ? "（系統已有持久化機制，請改用「同步存到系統規則檔」）" : ""); jerr(o, 3, err); fw_snap_free(&s); return 3; }
			fw_mkdir_p(fw_var_dir(), 0755);
			char *a4[] = { "iptables-save", "-c", NULL }, *a6[] = { "ip6tables-save", "-c", NULL };
			char *t = NULL;
			if (fw_run(a4, NULL, &t, 64 << 20, 20) == 0 && t) fw_atomic_write(p4, t, strlen(t), 0600);
			free(t); t = NULL;
			if (fw_run(a6, NULL, &t, 64 << 20, 20) == 0 && t) fw_atomic_write(p6, t, strlen(t), 0600);
			free(t);
			char *en[] = { "systemctl", "enable", "pomelo-firewall.service", NULL };
			char *eo = NULL; fw_run(en, NULL, &eo, 1000, 30); free(eo);
			fw_history_add("boot-enable", ""); fw_snap_free(&s);
			sb_add(o, "{\"ok\":true}\n"); return 0;
		}
		if (!strcmp(v, "boot-disable")) { char *di[] = { "systemctl", "disable", "pomelo-firewall.service", NULL }; char *eo = NULL; fw_run(di, NULL, &eo, 1000, 30); free(eo); unlink(p4); unlink(p6); fw_history_add("boot-disable", ""); sb_add(o, "{\"ok\":true}\n"); return 0; }
		/* boot-restore：載入失敗時維持目前規則（iptables-restore 本身是原子的），並記錄 */
		int rc = 0;
		const char *f[2] = { p4, p6 }, *tool[2] = { "iptables-restore", "ip6tables-restore" };
		for (int i = 0; i < 2; i++) {
			char *t = fw_slurp(f[i], 64 << 20, NULL);
			if (!t) continue;
			char *av[] = { (char *)tool[i], "-c", NULL }; char *eo = NULL;
			if (fw_run(av, t, &eo, 4000, 30) != 0) { rc = 1; fw_history_add("boot-restore-failed", eo ? eo : ""); }
			free(eo); free(t);
		}
		sb_printf(o, "{\"ok\":%s}\n", rc ? "false" : "true");
		return rc;
	}
	if (!strcmp(v, "logs")) {
		/* 讀核心日誌裡 iptables LOG 目標寫的行（前綴 PFW-／POMELO-）；只在紀錄頁開著時由 GUI 低頻呼叫 */
		char *t = NULL;
		char *a1[] = { "journalctl", "-k", "-n", "4000", "-o", "short-iso", "--no-pager", NULL };
		if (fw_run(a1, NULL, &t, 8 << 20, 20) != 0) { free(t); t = NULL; char *a2[] = { "dmesg", "--time-format", "iso", NULL }; if (fw_run(a2, NULL, &t, 8 << 20, 20) != 0) { free(t); t = NULL; } }
		sb_add(o, "[");
		int first = 1, cnt = 0;
		if (t) for (char *sp, *line = strtok_r(t, "\n", &sp); line && cnt < 3000; line = strtok_r(NULL, "\n", &sp)) {
			char src[48], dst[48], pr[12], pf[64]; int dp;
			if (!fw_log_parse_fw(line, src, dst, pr, &dp, pf, sizeof pf)) continue;
			struct tm tm; memset(&tm, 0, sizeof tm);
			long ts = 0;
			if (strptime(line, "%Y-%m-%dT%H:%M:%S%z", &tm)) ts = (long)timegm(&tm) - tm.tm_gmtoff;
			char ifc[20] = ""; const char *in = strstr(line, " IN="); if (in) { in += 4; size_t l = strcspn(in, " "); if (l < sizeof ifc) { memcpy(ifc, in, l); ifc[l] = 0; } }
			for (char *c = pf; *c; c++) if (*c == '"' || *c == '\\') *c = ' ';
			sb_printf(o, "%s{\"t\":%ld,\"prefix\":", first ? "" : ",", ts); sb_json_str(o, pf);
			sb_add(o, ",\"src\":"); sb_json_str(o, src); sb_add(o, ",\"dst\":"); sb_json_str(o, dst); sb_add(o, ",\"proto\":"); sb_json_str(o, pr);
			sb_printf(o, ",\"dport\":%d,\"iface\":", dp); sb_json_str(o, ifc); sb_add(o, "}");
			first = 0; cnt++;
		}
		free(t);
		sb_add(o, "]\n");
		return 0;
	}
	jerr(o, 4, "不認得的子命令");
	return 4;
}

/* 日誌式自動封鎖（選用常駐、事件驅動）：讀 journald（journalctl -f，沒有就 tail -F /var/log/auth.log、/var/log/secure）的 sshd 失敗登入，
 * 同一個 IP 在 window 秒內失敗 count 次就加入 ipset 封鎖清單 ban 秒。閒置時阻塞在讀取上（0 喚醒）。
 * 內建規則只有 SSH（不開放任意正規表示式，避免 ReDoS）；每來源計數表有上限（4096），私有網段與白名單不封（只通知）。
 *   helper watch [count window ban [stdin]]    stdin：測試用，從標準輸入讀日誌行 */
static int cmd_watch(int count, int window, long ban, int use_stdin)
{
	FILE *in = stdin;
	pid_t child = 0;
	if (!use_stdin) {
		int pf[2];
		if (pipe(pf)) return 1;
		child = fork();
		if (child == 0) {
			dup2(pf[1], 1); close(pf[0]);
			if (access("/run/systemd/journal/socket", F_OK) == 0) execlp("journalctl", "journalctl", "-f", "-n", "0", "-o", "short-iso", "-t", "sshd", "-t", "sshd-session", (char *)NULL);
			const char *f = access("/var/log/auth.log", R_OK) == 0 ? "/var/log/auth.log" : "/var/log/secure";
			execlp("tail", "tail", "-F", "-n", "0", f, (char *)NULL);
			_exit(127);
		}
		close(pf[1]);
		in = fdopen(pf[0], "r");
	}
	FwTracker t;
	fw_tracker_init(&t, count, window, 4096);
	char line[2100];
	long banned = 0, seen = 0;
	while (fgets(line, sizeof line, in)) {
		char ip[48];
		if (!fw_log_parse_ssh(line, ip, sizeof ip)) continue;
		seen++;
		time_t now = time(NULL);
		if (fw_ip_exempt(ip, 1)) continue;                       /* 私有網段、本機：不封（防誤傷） */
		if (!fw_tracker_hit(&t, ip, now)) continue;
		/* 白名單優先 */
		char *av[] = { "ipset", "test", strchr(ip, ':') ? "pomelo_allow6" : "pomelo_allow4", ip, NULL };
		char *o = NULL; int allow = fw_run(av, NULL, &o, 200, 5) == 0; free(o);
		if (allow) continue;
		char err[200];
		if (fw_ops_ban(ip, ban, "ssh-log", err, sizeof err) == 0) { banned++; fw_history_add("ban-log", ip); }
		if (t.n > 3000) fw_tracker_gc(&t, now);
	}
	fprintf(stderr, "watch: %ld lines parsed, %ld banned, table dropped %ld\n", seen, banned, t.dropped);
	fw_tracker_free(&t);
	if (child > 0) { kill(child, SIGTERM); waitpid(child, NULL, 0); }
	return 0;
}
static int serve(void)
{
	/* 協定：請求 "REQ 子命令 參數數 內容長度\n" 後面接 參數各一行、再接內容；回應 "RES 結束碼 長度\n" 加內容 */
	setvbuf(stdout, NULL, _IOFBF, 1 << 16);
	char line[512];
	while (fgets(line, sizeof line, stdin)) {
		char verb[40]; int na; long pl;
		if (sscanf(line, "REQ %39s %d %ld", verb, &na, &pl) != 3 || na < 0 || na > 8 || pl < 0 || pl > (32L << 20)) { printf("RES 4 0\n"); fflush(stdout); continue; }
		char *args[8] = { 0 };
		int bad = 0;
		for (int i = 0; i < na; i++) {
			char al[300];
			if (!fgets(al, sizeof al, stdin)) return 0;
			size_t l = strlen(al); while (l && (al[l - 1] == '\n' || al[l - 1] == '\r')) al[--l] = 0;
			args[i] = strdup(al);
		}
		char *pay = malloc((size_t)pl + 1);
		size_t got = 0;
		while (got < (size_t)pl) { size_t r = fread(pay + got, 1, (size_t)pl - got, stdin); if (r == 0) return 0; got += r; }
		pay[pl] = 0;
		Sb o; sb_init(&o);
		int rc = bad ? 4 : cmd_dispatch(verb, args, na, pl ? pay : NULL, &o);
		printf("RES %d %zu\n", rc, o.n);
		if (o.n) fwrite(o.p, 1, o.n, stdout);
		fflush(stdout);
		sb_free(&o); free(pay);
		for (int i = 0; i < na; i++) free(args[i]);
	}
	return 0;
}
int main(int argc, char **argv)
{
	ssize_t l = readlink("/proc/self/exe", self_path, sizeof self_path - 1);
	if (l > 0) self_path[l] = 0;
	if (geteuid() != 0 && !getenv("POMELO_FW_NOROOT")) { fprintf(stderr, "pomelo-firewall-helper：需要 root（請經由 pkexec 或 pomelo-firewall 執行）\n"); return 4; }
	if (argc < 2) { fprintf(stderr, "用法：pomelo-firewall-helper 子命令（見檔案開頭說明）\n"); return 4; }
	umask(022);
	if (!strcmp(argv[1], "serve")) return serve();
	if (!strcmp(argv[1], "watch")) {
		int c = argc > 2 ? atoi(argv[2]) : 5, w = argc > 3 ? atoi(argv[3]) : 60; long b = 3600;
		if (argc > 4 && fw_parse_duration(argv[4], &b)) { fprintf(stderr, "ban 時間格式不對\n"); return 4; }
		if (c < 2 || c > 1000 || w < 5 || w > 86400) { fprintf(stderr, "次數 2–1000、時間 5–86400 秒\n"); return 4; }
		return cmd_watch(c, w, b, argc > 5 && !strcmp(argv[5], "stdin"));
	}
	char *payload = NULL;
	if (!strcmp(argv[1], "apply") || !strcmp(argv[1], "protect-apply")) {
		Sb in; sb_init(&in);
		char buf[8192]; size_t r;
		while ((r = fread(buf, 1, sizeof buf, stdin)) > 0) { sb_addn(&in, buf, r); if (in.n > (32u << 20)) { fprintf(stderr, "輸入太大\n"); return 4; } }
		payload = in.p ? in.p : strdup("");
	}
	Sb o; sb_init(&o);
	int rc = cmd_dispatch(argv[1], argv + 2, argc - 2, payload, &o);
	if (o.n) fwrite(o.p, 1, o.n, stdout);
	return rc;
}
