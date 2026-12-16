/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cli.c — 命令列：pomelo-firewall [選項]（沒有選項就開啟視窗）。改變類指令經 pkexec 呼叫 helper。
 * 結束碼：0 成功、1 失敗、2 規則在中途被別人改動、3 預檢發現風險（沒有套用）、4 用法錯誤、5 沒有授權或取消 */
#define _GNU_SOURCE
#include "fw.h"
#include <unistd.h>
#include <errno.h>
#include <sys/select.h>

static int json_out;
static void usage(FILE *f)
{
	fprintf(f, _("Pomelo 防火牆管理員 — iptables 的圖形管理介面（不取代 iptables、ufw、firewalld，就地讀取、就地寫回）\n\n"
		"用法：pomelo-firewall [選項]      沒有選項時開啟視窗\n\n"
		"查看\n"
		"  --status                  防火牆狀態（各鏈政策、規則數、命中、防護、並存的防火牆）\n"
		"  --list [--json]           列出所有規則：白話說明與等價的 iptables 指令\n"
		"  --bans                    封鎖清單（Pomelo 防護的 ipset）\n"
		"  --backups                 備份清單\n\n"
		"修改（需要管理員；寫回前自動備份、預檢、%d 秒內沒有 --confirm 就自動還原）\n"
		"  --allow 埠[/協定] [--from CIDR]    允許連入（預設 tcp）。例：--allow 80、--allow 53/udp --from 192.168.1.0/24\n"
		"  --deny 埠[/協定]|IP|CIDR           拒絕：埠（丟棄該埠的連入）或 IP（丟棄來自該 IP 的封包）\n"
		"  --remove 鏈:編號 [--table 表] [--ipv6]   刪除規則（預設 filter 表、IPv4；編號見 --list）\n"
		"  --basic [basic|desktop|web|strict]   套用基本規則範本（預設 basic；INPUT 預設政策改為拒絕，並保留你目前連線的來源）\n"
		"  --timeout 秒              自訂自動還原秒數（0＝不設，預設 30）；--yes 略過互動確認；--i-understand 接受預檢警告\n"
		"  --confirm                 保留剛才的變更（取消自動還原）\n"
		"  --revert                  立刻還原到寫回前的備份\n\n"
		"防護（POMELO_* 鏈與 ipset；只管自己的鏈）\n"
		"  --protect 等級            loose｜standard｜strict｜off（SYN 洪水、連線數上限、無效封包、反欺騙、自動封鎖）\n"
		"  --ban IP [--for 時間]     封鎖 IP（時間例：10m、1h、2d、perm；預設 1h）\n"
		"  --unban IP                解除封鎖\n\n"
		"備份、匯入匯出\n"
		"  --backup [原因]           建立備份（iptables-save 完整輸出）\n"
		"  --restore 名稱            回復到某份備份\n"
		"  --export 檔               匯出 Pomelo JSON（含白話說明）\n"
		"  --export-iptables 檔      匯出 iptables-save 格式（IPv4；IPv6 接在 \"# ip6tables\" 之後）\n"
		"  --import 檔｜--import-iptables 檔   匯入（驗證格式與大小上限、顯示差異、匯入前自動備份；不認得的規則會被拒絕而不是亂寫）\n\n"
		"緊急還原（鎖住自己時，在本機終端機或救援模式執行）\n"
		"  pomelo-firewall --reset   只移除 Pomelo 自己的防護鏈與 ipset，不碰系統其他規則\n"
		"  pomelo-firewall --disable 同上，並取消「開機還原」\n"
		"  pomelo-firewall --restore 名稱   或直接用 iptables-restore < /var/lib/pomelo-firewall/backups/名稱.v4\n"
		"  最後手段：iptables -P INPUT ACCEPT; iptables -F INPUT\n\n"
		"  --json                    機器可讀輸出（--status／--list／--bans／--backups）\n"
		"  --help                    顯示這個說明\n"), 30);
}
static int need(int argc, char **argv, int i) { if (i + 1 >= argc) { fprintf(stderr, "%s %s %s\n", _("選項"), argv[i], _("缺少參數")); return 0; } return 1; }
static int fail_call(int rc, const char *out)
{
	if (rc == 126 || rc == 127) { fprintf(stderr, "%s\n", _("沒有取得管理員授權（或已取消）")); return 5; }
	if (rc == -1) { fprintf(stderr, "%s\n", _("無法啟動 pomelo-firewall-helper")); return 1; }
	if (out && *out) {
		Jv *j = jv_parse(out, strlen(out), NULL, 0);
		if (j) {
			fprintf(stderr, "%s\n", jv_str(j, "msg", ""));
			const char *w = jv_str(j, "warnings", NULL);
			if (w) fprintf(stderr, "%s%s\n", _("預檢警告：\n"), w);
			jv_free(j);
		} else fprintf(stderr, "%s\n", out);
	}
	return rc == 2 || rc == 3 || rc == 4 ? rc : 1;
}
static int do_call(FwClient *c, const char *verb, const char *const *a, int na, const char *pay, char **out)
{
	int rc = fw_client_call(c, verb, a, na, pay, out);
	if (rc) return fail_call(rc, *out);
	return 0;
}
static const char *tname(int v6, const char *t) { static char b[40]; snprintf(b, sizeof b, "%s %s", v6 ? "IPv6" : "IPv4", t); return b; }
static int cmd_status(FwClient *c)
{
	FwSnap s; FwEnv dummy; (void)dummy;
	if (fw_client_snapshot(c, &s)) return 5;
	char *eo = NULL; fw_client_call(c, "env", NULL, 0, NULL, &eo);
	Jv *env = eo ? jv_parse(eo, strlen(eo), NULL, 0) : NULL;
	char own[200]; fw_snap_owners(&s, own, sizeof own);
	if (json_out) {
		Sb o; sb_init(&o);
		sb_add(&o, "{\"chains\":[");
		int first = 1;
		for (int i = 0; i < s.nc; i++) if (s.c[i].builtin || s.c[i].nrules) {
			sb_printf(&o, "%s{\"family\":\"%s\",\"table\":\"%s\",\"chain\":\"%s\",\"policy\":\"%s\",\"rules\":%d,\"packets\":%llu,\"managed_by\":", first ? "" : ",", s.c[i].v6 ? "ip6" : "ip", s.c[i].table, s.c[i].name, s.c[i].policy, s.c[i].nrules, s.c[i].pkts);
			const char *w = fw_chain_owner(s.c[i].name); if (w) sb_json_str(&o, w); else sb_add(&o, "null");
			sb_add(&o, "}"); first = 0;
		}
		sb_add(&o, "],\"backend\":"); sb_json_str(&o, jv_str(env, "version", ""));
		sb_printf(&o, ",\"protect\":%s,\"others\":", jv_num(env, "protect", 0) ? "true" : "false"); sb_json_str(&o, own);
		sb_add(&o, "}\n");
		fputs(o.p, stdout); sb_free(&o);
	} else {
		printf("%s：%s\n", _("後端"), env ? jv_str(env, "version", "?") : "?");
		if (env && jv_num(env, "mixed", 0)) printf("%s\n", _("！警告：iptables-nft 與 iptables-legacy 兩邊都有規則，兩套規則集會同時評估。"));
		if (own[0]) printf("%s：%s（%s）\n", _("其他程式管理的規則"), own, _("預設唯讀"));
		if (env && jv_str(env, "others", "")[0]) printf("%s：%s\n", _("並存的防火牆（兩邊的規則都會生效）"), jv_str(env, "others", ""));
		printf("%s：%s\n", _("Pomelo 防護"), env && jv_num(env, "protect", 0) ? _("開啟") : _("關閉"));
		unsigned long long hits = 0; int rules = 0;
		for (int i = 0; i < s.nc; i++) {
			if (!s.c[i].builtin) continue;
			printf("  %-5s %-8s %-11s 政策 %-6s 規則 %3d  命中 %llu 個封包\n", s.c[i].v6 ? "IPv6" : "IPv4", s.c[i].table, s.c[i].name, s.c[i].policy, s.c[i].nrules, s.c[i].pkts);
			rules += s.c[i].nrules; hits += s.c[i].pkts;
		}
		printf("%s %d（%s %llu）\n", _("內建鏈規則總數"), rules, _("封包"), hits);
		FwChain *in = fw_snap_chain(&s, 0, "filter", "INPUT");
		if (in && !strcmp(in->policy, "ACCEPT")) printf("%s\n", _("提示：INPUT 預設政策是「允許」。可用 --basic 套用基本規則（會先備份，並有自動還原安全網）。"));
	}
	jv_free(env); free(eo); fw_snap_free(&s);
	return 0;
}
static int cmd_list(FwClient *c)
{
	FwSnap s;
	if (fw_client_snapshot(c, &s)) return 5;
	if (json_out) { Sb o; sb_init(&o); fw_export_json(&s, &o); fputs(o.p, stdout); sb_free(&o); fw_snap_free(&s); return 0; }
	for (int i = 0; i < s.nc; i++) {
		const FwChain *ch = &s.c[i];
		if (!ch->nrules && !ch->builtin) continue;
		const char *w = fw_chain_owner(ch->name);
		printf("\n%s／%s  %s  %s%s\n", tname(ch->v6, ch->table), ch->name, ch->builtin ? ch->policy : "", w ? _("由 ") : "", w ? w : "");
		for (int k = 0; k < ch->nrules; k++) {
			const FwRule *r = fw_chain_rule(&s, ch, k);
			if (!r) break;
			char ex[300], cmd[8400]; fw_rule_explain(r, ex, sizeof ex); fw_rule_cmd(r, cmd, sizeof cmd);
			printf("%3d. %s\n       %s   [%llu 封包 %llu 位元組]\n       $ %s\n", r->idx, ex, r->structured ? "" : _("（唯讀）"), r->pkts, r->bytes, cmd);
		}
	}
	fw_snap_free(&s);
	return 0;
}
/* 在 INPUT 裡找插入位置：最後一條「全部丟棄」之前（沒有就是最後） */
static int insert_pos(const FwSnap *s, FwChain *c)
{
	int pos = c->nrules;
	for (int i = c->nrules - 1; i >= 0; i--) {
		const FwRule *r = fw_chain_rule(s, c, i);
		if (r && r->structured && (!strcmp(r->r.target, "DROP") || !strcmp(r->r.target, "REJECT")) && !r->r.proto[0] && !r->r.src[0] && !r->r.dports[0] && !r->r.state[0] && !r->r.iif[0]) pos = i; else break;
	}
	return pos;
}
static int apply_es(FwClient *c, FwSnap *s, FwEditSet *es, int timeout, int risk, int yes)
{
	fw_edit_prune(es, s);
	if (!es->n) { printf("%s\n", _("沒有需要改動的地方。")); return 0; }
	Sb d; sb_init(&d); fw_edit_diff(es, s, &d);
	printf("%s\n%s", _("將會改動："), d.p);
	sb_free(&d);
	if (!yes && isatty(0)) {
		printf("%s", _("套用嗎？[y/N] "));
		fflush(stdout);
		char b[8]; if (!fgets(b, sizeof b, stdin) || (b[0] != 'y' && b[0] != 'Y')) { printf("%s\n", _("已取消，沒有改動任何東西。")); return 1; }
	}
	Sb b; sb_init(&b);
	const char *sc = getenv("SSH_CONNECTION"); char cip[64] = "";
	if (sc) sscanf(sc, "%63s", cip);
	fw_batch_build(es, timeout, risk, cip, 0, &b);
	char *out = NULL;
	int rc = do_call(c, "apply", NULL, 0, b.p, &out);
	sb_free(&b);
	if (rc) { if (rc == 3) fprintf(stderr, "%s\n", _("沒有套用。確認風險後可加上 --i-understand 重試。")); free(out); return rc; }
	if (timeout > 0) {
		printf("%s %d %s\n", _("已套用。如果網路與連線正常，請在"), timeout, _("秒內執行：pomelo-firewall --confirm（否則自動還原到套用前）"));
		if (isatty(0) && !yes) {
			printf("%s", _("現在按 Enter 保留變更，Ctrl-C 或不動則自動還原… "));
			fflush(stdout);
			fd_set f; FD_ZERO(&f); FD_SET(0, &f); struct timeval tv = { timeout, 0 };
			if (select(1, &f, NULL, NULL, &tv) > 0) { char x[8]; if (fgets(x, sizeof x, stdin)) { char *o2 = NULL; fw_client_call(c, "confirm", NULL, 0, NULL, &o2); free(o2); printf("%s\n", _("已保留。")); } }
			else printf("\n%s\n", _("時間到，已自動還原。"));
		}
	} else printf("%s\n", _("已套用（沒有設定自動還原）。"));
	free(out);
	return 0;
}
int fw_cli_main(int argc, char **argv)
{
	if (argc < 2) return -1;
	int timeout = 30, risk = 0, yes = 0, v6 = 0;
	const char *table = "filter", *from = NULL, *dur = NULL;
	const char *action = NULL, *arg = NULL;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--help") || !strcmp(a, "-h")) { usage(stdout); return 0; }
		else if (!strcmp(a, "--json")) json_out = 1;
		else if (!strcmp(a, "--yes") || !strcmp(a, "-y")) yes = 1;
		else if (!strcmp(a, "--i-understand")) risk = 1;
		else if (!strcmp(a, "--ipv6")) v6 = 1;
		else if (!strcmp(a, "--timeout")) { if (!need(argc, argv, i)) return 4; timeout = atoi(argv[++i]); if (timeout < 0 || timeout > 600) { fprintf(stderr, "%s\n", _("--timeout 要在 0–600 秒")); return 4; } }
		else if (!strcmp(a, "--table")) { if (!need(argc, argv, i)) return 4; table = argv[++i]; if (!fw_valid_chain_name(table)) return 4; }
		else if (!strcmp(a, "--from")) { if (!need(argc, argv, i)) return 4; from = argv[++i]; }
		else if (!strcmp(a, "--for")) { if (!need(argc, argv, i)) return 4; dur = argv[++i]; }
		else if (!strcmp(a, "--icon") || !strcmp(a, "--page")) return -1;
		else if (!strncmp(a, "--", 2) && !strcmp(a, "--status") ) action = "status";
		else if (!strcmp(a, "--list") || !strcmp(a, "--bans") || !strcmp(a, "--backups") || !strcmp(a, "--confirm") || !strcmp(a, "--revert") || !strcmp(a, "--reset") || !strcmp(a, "--disable") || !strcmp(a, "--backup") || !strcmp(a, "--basic") || !strcmp(a, "--apply")) { action = a + 2; if (i + 1 < argc && argv[i + 1][0] != '-') arg = argv[++i]; }
		else if (!strcmp(a, "--allow") || !strcmp(a, "--deny") || !strcmp(a, "--remove") || !strcmp(a, "--protect") || !strcmp(a, "--ban") || !strcmp(a, "--unban") || !strcmp(a, "--restore") || !strcmp(a, "--export") || !strcmp(a, "--export-iptables") || !strcmp(a, "--import") || !strcmp(a, "--import-iptables")) { if (!need(argc, argv, i)) return 4; action = a + 2; arg = argv[++i]; }
		else { fprintf(stderr, "%s %s\n", _("不認得的選項："), a); usage(stderr); return 4; }
	}
	if (!action) { usage(stderr); return 4; }
	FwClient *c = fw_client_open();
	int rc = 0;
	char *out = NULL;
	if (!strcmp(action, "status")) rc = cmd_status(c);
	else if (!strcmp(action, "list")) rc = cmd_list(c);
	else if (!strcmp(action, "bans")) { rc = do_call(c, "bans", NULL, 0, NULL, &out); if (!rc) fputs(out, stdout); }
	else if (!strcmp(action, "backups")) { rc = do_call(c, "backups", NULL, 0, NULL, &out); if (!rc) fputs(out, stdout); }
	else if (!strcmp(action, "confirm")) { rc = do_call(c, "confirm", NULL, 0, NULL, &out); if (!rc) printf("%s\n", _("已保留變更。")); }
	else if (!strcmp(action, "revert")) { rc = do_call(c, "revert", NULL, 0, NULL, &out); if (!rc) printf("%s\n", _("已還原到寫回前的備份。")); }
	else if (!strcmp(action, "reset") || !strcmp(action, "disable")) {
		rc = do_call(c, "protect-remove", NULL, 0, NULL, &out);
		if (!rc && !strcmp(action, "disable")) { free(out); out = NULL; do_call(c, "boot-disable", NULL, 0, NULL, &out); }
		if (!rc) printf("%s\n", _("已移除 Pomelo 的防護鏈與 ipset（系統其他規則沒有動）。"));
	}
	else if (!strcmp(action, "backup")) { const char *a[1] = { arg ? arg : "手動備份" }; rc = do_call(c, "backup", a, 1, NULL, &out); if (!rc) { Jv *j = jv_parse(out, strlen(out), NULL, 0); printf("%s %s\n", _("已備份："), jv_str(j, "name", "?")); jv_free(j); } }
	else if (!strcmp(action, "restore")) { const char *a[1] = { arg }; rc = do_call(c, "restore", a, 1, NULL, &out); if (!rc) printf("%s\n", _("已回復。")); }
	else if (!strcmp(action, "ban")) { const char *a[3] = { arg, dur ? dur : "1h", "cli" }; rc = do_call(c, "ban", a, 3, NULL, &out); if (!rc) printf("%s %s\n", _("已封鎖"), arg); }
	else if (!strcmp(action, "unban")) { const char *a[1] = { arg }; rc = do_call(c, "unban", a, 1, NULL, &out); if (!rc) printf("%s %s\n", _("已解除封鎖"), arg); }
	else if (!strcmp(action, "protect")) {
		if (!strcmp(arg, "off")) { rc = do_call(c, "protect-remove", NULL, 0, NULL, &out); if (!rc) printf("%s\n", _("防護已關閉。")); }
		else {
			int lv = !strcmp(arg, "loose") ? 0 : !strcmp(arg, "standard") ? 1 : !strcmp(arg, "strict") ? 2 : -1;
			if (lv < 0) { fprintf(stderr, "%s\n", _("等級要是 loose、standard、strict 或 off")); rc = 4; }
			else {
				FwProtect p; fw_protect_defaults(&p, lv); p.on = 1; p.v6 = 1;
				Sb kv; sb_init(&kv); fw_protect_format_kv(&p, &kv);
				rc = do_call(c, "protect-apply", NULL, 0, kv.p, &out);
				sb_free(&kv);
				if (!rc) { Jv *j = jv_parse(out, strlen(out), NULL, 0); printf("%s\n%s\n", _("防護已套用。"), jv_str(j, "msg", "")); jv_free(j); }
			}
		}
	}
	else if (!strcmp(action, "export") || !strcmp(action, "export-iptables")) {
		FwSnap s;
		if (fw_client_snapshot(c, &s)) rc = 5;
		else {
			Sb o; sb_init(&o);
			if (action[6]) fw_export_iptables(&s, &o); else fw_export_json(&s, &o);
			if (fw_atomic_write(arg, o.p, o.n, 0600)) { fprintf(stderr, "%s %s\n", _("無法寫入"), arg); rc = 1; }
			else printf("%s %s\n", _("已匯出到"), arg);
			sb_free(&o); fw_snap_free(&s);
		}
	}
	else if (!strcmp(action, "import") || !strcmp(action, "import-iptables")) {
		size_t len; char *t = fw_slurp(arg, 4u << 20, &len);
		FwSnap s;
		if (!t) { fprintf(stderr, "%s\n", _("讀不到檔案，或超過 4 MB")); rc = 1; }
		else if (fw_client_snapshot(c, &s)) rc = 5;
		else {
			FwEditSet es; memset(&es, 0, sizeof es);
			Sb rep; sb_init(&rep); int nrej = 0;
			if (fw_import_text(t, len, &s, &es, &rep, &nrej)) { fputs(rep.p ? rep.p : "", stderr); rc = 1; }
			else {
				if (rep.p) fputs(rep.p, stdout);
				if (nrej && !yes) { printf("%s\n", _("有規則被拒絕（不會寫入）。加上 --yes 才會套用其餘的部分。")); rc = 1; }
				else rc = apply_es(c, &s, &es, timeout, risk, yes);
			}
			sb_free(&rep); fw_edit_free(&es); fw_snap_free(&s);
		}
		free(t);
	}
	else if (!strcmp(action, "allow") || !strcmp(action, "deny") || !strcmp(action, "basic") || !strcmp(action, "apply") || !strcmp(action, "remove")) {
		FwSnap s;
		if (fw_client_snapshot(c, &s)) { rc = 5; goto end; }
		FwEditSet es; memset(&es, 0, sizeof es);
		char err[120] = "";
		if (!strcmp(action, "basic") || !strcmp(action, "apply")) {
			const char *id = arg ? arg : "basic";
			FwSession ses[8]; int ns = fw_sessions(ses, 8);
			const char *sc = getenv("SSH_CONNECTION"); char my[64] = "";
			if (sc) sscanf(sc, "%63s", my); else if (ns) fw_cpy(my, sizeof my, ses[0].ip);
			for (int f = 0; f < 2; f++) {
				FwChain *ch = fw_snap_chain(&s, f, "filter", "INPUT");
				if (!ch) continue;
				char **ls; int n;
				if (fw_template_lines(id, &s, f, &ls, &n, my) < 0) { fprintf(stderr, "%s\n", _("範本要是 basic、desktop、web 或 strict")); rc = 4; goto done; }
				FwChainEdit *e = fw_edit_chain(&es, &s, ch);
				for (int i = 0; i < n; i++) fw_edit_insert(e, i, ls[i]);
				fw_lines_free(ls, n);
				fw_cpy(e->policy, sizeof e->policy, "DROP");
			}
		} else if (!strcmp(action, "remove")) {
			char ch[48]; int idx;
			if (sscanf(arg, "%47[^:]:%d", ch, &idx) != 2 || !fw_valid_chain_name(ch)) { fprintf(stderr, "%s\n", _("規則編號格式是 鏈:編號，例如 INPUT:3")); rc = 4; goto done; }
			FwChain *c0 = fw_snap_chain(&s, v6, table, ch);
			if (!c0 || idx < 1 || idx > c0->nrules) { fprintf(stderr, "%s\n", _("沒有這條規則")); rc = 4; goto done; }
			FwChainEdit *e = fw_edit_chain(&es, &s, c0);
			fw_edit_delete(e, idx - 1);
		} else {
			/* allow／deny：埠[/協定] 或 IP */
			FwR r; memset(&r, 0, sizeof r);
			int is_allow = !strcmp(action, "allow");
			fw_cpy(r.target, sizeof r.target, is_allow ? "ACCEPT" : "DROP");
			char a2[80]; fw_cpy(a2, sizeof a2, arg);
			char *sl = strchr(a2, '/');
			int ip_arg = strchr(a2, '.') || strchr(a2, ':');
			if (ip_arg && !is_allow) { char nrm[100]; if (fw_valid_target_ip(arg, nrm, sizeof nrm)) { fprintf(stderr, "%s\n", _("IP 格式不對")); rc = 4; goto done; } fw_cpy(r.src, sizeof r.src, nrm); v6 = strchr(nrm, ':') != NULL; }
			else {
				const char *proto = "tcp";
				if (sl) { *sl++ = 0; proto = sl; }
				if (strcmp(proto, "tcp") && strcmp(proto, "udp")) { fprintf(stderr, "%s\n", _("協定要是 tcp 或 udp")); rc = 4; goto done; }
				char o[100];
				if (fw_valid_port_spec(a2, o, sizeof o, 1, NULL)) { fprintf(stderr, "%s\n", _("埠格式不對（例如 80、ssh、8000-8100）")); rc = 4; goto done; }
				fw_cpy(r.proto, sizeof r.proto, proto); fw_cpy(r.dports, sizeof r.dports, o);
			}
			if (from) { char nrm[100]; if (fw_valid_target_ip(from, nrm, sizeof nrm)) { fprintf(stderr, "%s\n", _("--from 的格式不對")); rc = 4; goto done; } fw_cpy(r.src, sizeof r.src, nrm); v6 = strchr(nrm, ':') != NULL; }
			fw_cpy(r.comment, sizeof r.comment, is_allow ? "pomelo-cli allow" : "pomelo-cli deny");
			char sp[700];
			if (fw_rule_spec(&r, sp, sizeof sp, err, sizeof err)) { fprintf(stderr, "%s\n", err); rc = 4; goto done; }
			FwCtx ctx; memset(&ctx, 0, sizeof ctx); ctx.now = (long)time(NULL);
			FwAdvice adv[4]; int na = fw_advise_rule(&r, "INPUT", &ctx, adv, 4);
			for (int i = 0; i < na; i++) fprintf(stderr, "%s：%s\n    %s\n    %s\n", adv[i].level == FA_BAD ? _("建議（重要）") : _("建議"), adv[i].title, adv[i].why, adv[i].how);
			FwChain *ch = fw_snap_chain(&s, v6, "filter", "INPUT");
			if (!ch) { fprintf(stderr, "%s\n", _("沒有 filter/INPUT 鏈")); rc = 1; goto done; }
			FwChainEdit *e = fw_edit_chain(&es, &s, ch);
			char line[800]; snprintf(line, sizeof line, "-A INPUT %s", sp);
			fw_edit_insert(e, is_allow ? insert_pos(&s, ch) : 0, line);
		}
		rc = apply_es(c, &s, &es, timeout, risk, yes);
done:
		fw_edit_free(&es); fw_snap_free(&s);
	}
end:
	free(out);
	fw_client_close(c);
	return rc;
}
