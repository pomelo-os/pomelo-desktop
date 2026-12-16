/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cli.c — 命令列：摘要、過濾、對話、端點、RTP 串流、VoIP 呼叫、追蹤串流、匯出、擷取、--prepare
 * 結束碼：0 成功、1 用法錯誤、2 檔案或擷取錯誤、3 沒有授權或沒有權限、4 擷取失敗、5 參數（過濾運算式、時間、網卡名稱…）不合法。 */
#include "pk.h"
#include "capture.h"
#include "cli.h"
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>

PkPrep g_prep;
static int g_anon, g_json;
static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...)
{
	char b[4096]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
	if (g_anon) pk_anon_text(b, sizeof b);
	fputs(b, stdout);
}
static void jstr(char *o, size_t n, const char *s)
{
	size_t k = 0; o[k++] = '"';
	for (; *s && k + 8 < n; s++) { unsigned char c = (unsigned char)*s; if (c == '"' || c == '\\') { o[k++] = '\\'; o[k++] = (char)c; } else if (c < 32) k += (size_t)snprintf(o + k, 8, "\\u%04x", c); else o[k++] = (char)c; }
	o[k++] = '"'; o[k] = 0;
}

static void usage(void)
{
	puts(_("pomelo-packets — 封包分析器（pcap／pcapng 分析、擷取、RTP 與 VoIP 品質）"));
	puts("");
	puts(_("用法："));
	puts(_("  pomelo-packets [檔案]                              開啟視窗（可帶 pcap／pcapng／.gz 檔）"));
	puts(_("  pomelo-packets 檔案 --summary [--filter 表達式]     摘要（封包數、時間、協定、對話、專家資訊、RTP 品質）"));
	puts(_("  pomelo-packets 檔案 --conversations | --endpoints   對話表／端點表"));
	puts(_("  pomelo-packets 檔案 --rtp-streams [--json]          RTP 串流清單（遺失、抖動、MOS 估計）"));
	puts(_("  pomelo-packets 檔案 --voip-calls [--json]           VoIP 呼叫清單"));
	puts(_("  pomelo-packets 檔案 --follow tcp:N [--hex]          追蹤 TCP（或 udp:N）串流"));
	puts(_("  pomelo-packets 檔案 --export-rtp 串流ID --out 檔 --i-have-authorization [--format wav|payload|h264|ivf] [--mix stereo|both|a|b]"));
	puts(_("  pomelo-packets --capture 網卡 [-f BPF] [-c 數量] [-w 輸出.pcap] [-s 快照長度] [--promisc] [--seconds N]"));
	puts(_("  pomelo-packets --prepare [--iface 網卡] [--capture-filter BPF] [--display-filter 表達式] [--since 時間] [--until 時間] [--file 檔案] [--note 文字]"));
	puts("");
	puts(_("選項：--json 以 JSON 輸出；--anonymize 輸出時遮蔽 IP 末段、MAC 後半、SIP 帳號與號碼、主機名稱；--help 本說明"));
	puts(_("結束碼：0 成功、1 用法錯誤、2 檔案或擷取錯誤、3 沒有授權或權限、4 擷取失敗、5 參數不合法"));
	puts("");
	puts(_("還原成可聽音訊或影像等於還原通話內容：必須帶 --i-have-authorization，表示你已取得授權；操作會寫入本機稽核紀錄。"));
}

static const char *lamp_s(int l) { return l == 0 ? "green" : l == 1 ? "orange" : "red"; }
static const char *lamp_l(int l) { return l == 0 ? _("良好") : l == 1 ? _("注意") : _("不佳"); }

/* ---------------------------------------------------------------- 輸入驗證（--prepare 與擷取共用） */
int pk_valid_iso(const char *s, time_t *out_t)
{
	if (!s || !*s || strlen(s) > 40) return 0;
	for (const char *p = s; *p; p++) if (!(isdigit((unsigned char)*p) || strchr("-:T +Z.", *p))) return 0;
	struct tm tm; memset(&tm, 0, sizeof tm);
	const char *r = strptime(s, "%Y-%m-%dT%H:%M:%S", &tm);
	if (!r) { memset(&tm, 0, sizeof tm); r = strptime(s, "%Y-%m-%d %H:%M:%S", &tm); }
	if (!r) { memset(&tm, 0, sizeof tm); r = strptime(s, "%Y-%m-%dT%H:%M", &tm); }
	if (!r) return 0;
	if (*r == '.') { r++; while (isdigit((unsigned char)*r)) r++; }
	time_t off = 0; int utc = 0;
	if (*r == 'Z') { utc = 1; r++; }
	else if (*r == '+' || *r == '-') { int sg = *r == '-' ? -1 : 1, hh, mm; if (sscanf(r + 1, "%2d:%2d", &hh, &mm) != 2 || strlen(r) != 6) return 0; off = sg * (hh * 3600 + mm * 60); utc = 1; r += 6; }
	if (*r) return 0;
	tm.tm_isdst = -1;
	time_t t = utc ? timegm(&tm) - off : mktime(&tm);
	if (out_t) *out_t = t;
	return t > 0;
}
static int bad_text(const char *s, size_t max) { if (strlen(s) > max) return 1; for (; *s; s++) if ((unsigned char)*s < 32 && *s != '\t') return 1; return 0; }
/* 驗證 --prepare 的參數；失敗回傳 -1 並在 err 寫原因 */
int pk_prep_validate(const PkPrep *p, char *err, size_t en)
{
	if (p->iface[0] && !pk_name_ok(p->iface)) { snprintf(err, en, "%s", _("網卡名稱不合法（只允許英數字與 . _ - @，最長 15 字元）")); return -1; }
	if (p->bpf[0]) { PkBpfInsn pr[400]; char e2[200]; if (bad_text(p->bpf, 500)) { snprintf(err, en, "%s", _("擷取過濾含有不合法字元或太長")); return -1; } if (pk_bpf_compile(p->bpf, pr, 400, e2, sizeof e2) < 0) { snprintf(err, en, _("擷取過濾語法錯誤：%s"), e2); return -1; } }
	if (p->dfilter[0]) { char e2[200]; int ep; if (bad_text(p->dfilter, 1000)) { snprintf(err, en, "%s", _("顯示過濾含有不合法字元或太長")); return -1; } PkFilter *f = pk_filter_compile(p->dfilter, e2, sizeof e2, &ep); if (!f) { snprintf(err, en, _("顯示過濾語法錯誤：%s"), e2); return -1; } pk_filter_free(f); }
	if (p->since[0] && !pk_valid_iso(p->since, NULL)) { snprintf(err, en, "%s", _("--since 時間格式不合法（例如 2026-11-14T09:30:00 或 2026-11-14T09:30:00+08:00）")); return -1; }
	if (p->until[0] && !pk_valid_iso(p->until, NULL)) { snprintf(err, en, "%s", _("--until 時間格式不合法")); return -1; }
	if (p->since[0] && p->until[0]) { time_t a, b; pk_valid_iso(p->since, &a); pk_valid_iso(p->until, &b); if (b < a) { snprintf(err, en, "%s", _("--until 早於 --since")); return -1; } }
	if (p->file[0]) { if (strlen(p->file) > 500 || bad_text(p->file, 500)) { snprintf(err, en, "%s", _("檔案路徑不合法")); return -1; } if (access(p->file, R_OK)) { snprintf(err, en, _("無法讀取檔案：%s"), p->file); return -1; } }
	if (p->note[0] && bad_text(p->note, 300)) { snprintf(err, en, "%s", _("註解含有不合法字元或太長（上限 300 字元，不可換行）")); return -1; }
	return 0;
}

static int load(const char *path, PkCap *c, PkAn *a)
{
	char err[200];
	if (pk_open(c, path, err, sizeof err)) { fprintf(stderr, "pomelo-packets: %s\n", err); return 2; }
	pk_an_init(a);
	pk_an_run(a, c, 0, c->n, NULL, NULL);
	return 0;
}
static void fmt_dur(double s, char *o, size_t n) { if (s < 60) snprintf(o, n, "%.2f s", s); else snprintf(o, n, "%d:%02d:%02d", (int)s / 3600, (int)s / 60 % 60, (int)s % 60); }
static void addr_pair(const PkConv *c, char *o, size_t n) { char a[48], b[48]; pk_ip_str(c->af, c->a, a, sizeof a); pk_ip_str(c->af, c->b, b, sizeof b); if (c->pa || c->pb) snprintf(o, n, "%s:%u <-> %s:%u", a, c->pa, b, c->pb); else snprintf(o, n, "%s <-> %s", a, b); }

static int cmp_conv_by(const void *x, const void *y) { const PkConv *a = *(PkConv *const *)x, *b = *(PkConv *const *)y; uint64_t ta = a->by[0] + a->by[1], tb = b->by[0] + b->by[1]; return ta < tb ? 1 : ta > tb ? -1 : 0; }
static int cmp_hier(const void *x, const void *y) { const PkHier *a = x, *b = y; return a->pk < b->pk ? 1 : a->pk > b->pk ? -1 : 0; }

static void rtp_json(PkAn *a, PkRtp *s, int last)
{
	char sa[48], da[48], cd[80], nt[200]; pk_ip_str(s->af, s->sip, sa, sizeof sa); pk_ip_str(s->af, s->dip, da, sizeof da); jstr(cd, sizeof cd, s->codec); jstr(nt, sizeof nt, s->note);
	double lp = s->expected > 0 ? 100.0 * (double)s->lost / (double)s->expected : 0;
	out("  {\"id\": %d, \"src\": \"%s:%u\", \"dst\": \"%s:%u\", \"ssrc\": \"0x%08x\", \"payload_type\": %d, \"codec\": %s, \"packets\": %llu, \"expected\": %lld, \"lost\": %lld, \"loss_pct\": %.2f, \"out_of_order\": %u, \"duplicates\": %u, \"jitter_max_ms\": %.2f, \"jitter_mean_ms\": %.2f, \"delta_max_ms\": %.2f, \"delta_mean_ms\": %.2f, \"duration_s\": %.2f, \"mos_estimate\": %.2f, \"r_factor\": %.1f, \"quality\": \"%s\", \"identified_by\": \"%s\", \"srtp\": %s, \"call\": %d, \"note\": %s}%s\n",
	    s->id, sa, s->sport, da, s->dport, s->ssrc, s->pt, cd, (unsigned long long)s->pk, (long long)s->expected, (long long)s->lost, lp, s->ooo, s->dup, s->jitter_max, s->jit_n ? s->jitter_sum / (double)s->jit_n : 0, s->delta_max, s->delta_n ? s->delta_sum / (double)s->delta_n : 0, (double)(s->t1 - s->t0) / 1e9, s->mos, s->rfactor, lamp_s(s->lamp), s->heur ? "heuristic" : "sdp", s->srtp ? "true" : "false", s->call, nt, last ? "" : ",");
	(void)a;
}

int pk_cli_main(int argc, char **argv)
{
	const char *file = NULL, *filter = NULL, *outp = NULL, *fol = NULL, *capif = NULL, *bpf = "", *wfile = NULL, *fmt = "wav", *mix = "stereo";
	int dump_n = 0, do_sum = 0, do_conv = 0, do_end = 0, do_rtp = 0, do_voip = 0, auth = 0, export_id = -1, hex = 0, prepare = 0, dry = 0, promisc = 0, snap = 262144;
	long long count = 0; long secs = 0;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
#define NEXT (i + 1 < argc ? argv[++i] : (fprintf(stderr, "pomelo-packets: %s 需要一個值\n", a), (const char *)NULL))
		if (!strcmp(a, "--help") || !strcmp(a, "-h")) { usage(); return 0; }
		else if (!strcmp(a, "--summary")) do_sum = 1; else if (!strcmp(a, "--conversations")) do_conv = 1; else if (!strcmp(a, "--endpoints")) do_end = 1;
		else if (!strcmp(a, "--rtp-streams")) do_rtp = 1; else if (!strcmp(a, "--voip-calls")) do_voip = 1; else if (!strcmp(a, "--json")) g_json = 1; else if (!strcmp(a, "--anonymize")) g_anon = 1;
		else if (!strcmp(a, "--i-have-authorization")) auth = 1; else if (!strcmp(a, "--hex")) hex = 1; else if (!strcmp(a, "--promisc")) promisc = 1; else if (!strcmp(a, "--dry-run")) dry = 1;
		else if (!strcmp(a, "--prepare")) prepare = 1;
		else if (!strcmp(a, "--dump")) { const char *v = NEXT; if (!v) return 1; dump_n = atoi(v); }
		else if (!strcmp(a, "--filter") || !strcmp(a, "--display-filter")) { if (!(filter = NEXT)) return 1; if (!strcmp(a, "--display-filter")) snprintf(g_prep.dfilter, sizeof g_prep.dfilter, "%s", filter); }
		else if (!strcmp(a, "--out")) { if (!(outp = NEXT)) return 1; } else if (!strcmp(a, "--follow")) { if (!(fol = NEXT)) return 1; }
		else if (!strcmp(a, "--format")) { if (!(fmt = NEXT)) return 1; } else if (!strcmp(a, "--mix")) { if (!(mix = NEXT)) return 1; }
		else if (!strcmp(a, "--export-rtp")) { const char *v = NEXT; if (!v) return 1; export_id = atoi(v); }
		else if (!strcmp(a, "--capture")) { if (!(capif = NEXT)) return 1; }
		else if (!strcmp(a, "-f") || !strcmp(a, "--capture-filter")) { if (!(bpf = NEXT)) return 1; snprintf(g_prep.bpf, sizeof g_prep.bpf, "%s", bpf); }
		else if (!strcmp(a, "-c")) { const char *v = NEXT; if (!v) return 1; count = atoll(v); } else if (!strcmp(a, "-w")) { if (!(wfile = NEXT)) return 1; }
		else if (!strcmp(a, "-s")) { const char *v = NEXT; if (!v) return 1; snap = atoi(v); } else if (!strcmp(a, "--seconds")) { const char *v = NEXT; if (!v) return 1; secs = atol(v); }
		else if (!strcmp(a, "--iface")) { const char *v = NEXT; if (!v) return 1; snprintf(g_prep.iface, sizeof g_prep.iface, "%s", v); }
		else if (!strcmp(a, "--since")) { const char *v = NEXT; if (!v) return 1; snprintf(g_prep.since, sizeof g_prep.since, "%s", v); }
		else if (!strcmp(a, "--until")) { const char *v = NEXT; if (!v) return 1; snprintf(g_prep.until, sizeof g_prep.until, "%s", v); }
		else if (!strcmp(a, "--file")) { const char *v = NEXT; if (!v) return 1; if (strlen(v) >= sizeof g_prep.file) { fprintf(stderr, "pomelo-packets: %s\n", _("檔案路徑太長")); return 5; } snprintf(g_prep.file, sizeof g_prep.file, "%s", v); }
		else if (!strcmp(a, "--note")) { const char *v = NEXT; if (!v) return 1; if (strlen(v) >= sizeof g_prep.note) { fprintf(stderr, "pomelo-packets: %s\n", _("註解太長")); return 5; } snprintf(g_prep.note, sizeof g_prep.note, "%s", v); }
		else if (a[0] == '-') { fprintf(stderr, "pomelo-packets: 不認得的選項 %s（--help 看用法）\n", a); return 1; }
		else if (!file) file = a;
		else { fprintf(stderr, "pomelo-packets: 只能指定一個檔案\n"); return 1; }
	}
	/* --prepare：驗證後交給視窗（絕不自動擷取） */
	if (prepare) {
		char err[300];
		if (g_prep.iface[0] == 0 && g_prep.since[0] == 0 && 0) {}
		if (file && !g_prep.file[0]) snprintf(g_prep.file, sizeof g_prep.file, "%s", file);
		if (pk_prep_validate(&g_prep, err, sizeof err)) { fprintf(stderr, "pomelo-packets: %s\n", err); return 5; }
		g_prep.active = 1;
		if (dry) {
			char a1[600], a2[1100], a3[400];
			jstr(a1, sizeof a1, g_prep.bpf); jstr(a2, sizeof a2, g_prep.dfilter); jstr(a3, sizeof a3, g_prep.note);
			printf("{\"prepare\": true, \"auto_capture\": false, \"iface\": \"%s\", \"capture_filter\": %s, \"display_filter\": %s, \"since\": \"%s\", \"until\": \"%s\", \"file\": \"%s\", \"note\": %s}\n", g_prep.iface, a1, a2, g_prep.since, g_prep.until, g_prep.file, a3);
			return 0;
		}
		return -1;
	}
	/* 擷取 */
	if (capif) {
		char err[300];
		if (!pk_name_ok(capif)) { fprintf(stderr, "pomelo-packets: %s\n", _("網卡名稱不合法")); return 5; }
		PkBpfInsn pr[400]; if (*bpf && pk_bpf_compile(bpf, pr, 400, err, sizeof err) < 0) { fprintf(stderr, "pomelo-packets: %s\n", err); return 5; }
		if (snap < 64 || snap > 262144) { fprintf(stderr, "pomelo-packets: -s 必須在 64～262144\n"); return 5; }
		if (!pk_notice_accepted() && !getenv("POMELO_PACKETS_ACCEPT_NOTICE")) {
			fprintf(stderr, "%s\n", _("擷取並分析他人的通訊可能違法。請先在視窗中閱讀並同意使用須知（pomelo-packets），或在命令列設定環境變數 POMELO_PACKETS_ACCEPT_NOTICE=1，表示你只在自己有權管理或已取得授權的網路上使用。"));
			return 3;
		}
		if (getenv("POMELO_PACKETS_ACCEPT_NOTICE")) pk_audit("cli-capture-notice-env", capif, "");
		PkCap cap; pk_cap_init(&cap); PkCapture cp;
		if (pk_capture_start(&cp, &cap, capif, bpf, snap, promisc, count, 0, secs, 0, err, sizeof err)) { fprintf(stderr, "pomelo-packets: %s\n", err); return err[0] ? 4 : 4; }
		pk_audit("capture-start", capif, bpf);
		while (cp.running) { usleep(100000); }
		pk_capture_stop(&cp);
		if (cp.err[0]) { fprintf(stderr, "pomelo-packets: %s\n", cp.err); pk_cap_free(&cap); return cp.exit_code == 3 ? 3 : 4; }
		out(_("擷取 %zu 個封包，核心回報丟棄 %llu 個\n"), cap.n, cp.drops);
		if (wfile) { char e2[200]; if (pk_write(&cap, wfile, NULL, cap.n, PK_FMT_PCAPNS, 0, e2, sizeof e2)) { fprintf(stderr, "pomelo-packets: %s\n", e2); pk_cap_free(&cap); return 2; } out(_("已儲存到 %s（權限 0600）\n"), wfile); }
		pk_audit("capture-stop", capif, "");
		pk_cap_free(&cap);
		return 0;
	}
	if (file && !g_prep.active && !g_prep.file[0]) snprintf(g_prep.file, sizeof g_prep.file, "%s", file);
	if (!file) return -1;                                      /* 沒有命令列動作：開視窗 */
	if (!(do_sum || do_conv || do_end || do_rtp || do_voip || fol || export_id >= 0 || filter || dump_n)) { return -1; }
	PkCap cap; PkAn an; pk_cap_init(&cap);
	int r = load(file, &cap, &an);
	if (r) return r;
	PkFilter *flt = NULL;
	if (filter) {
		char err[300]; int ep;
		flt = pk_filter_compile(filter, err, sizeof err, &ep);
		if (!flt && *filter) { fprintf(stderr, "pomelo-packets: 顯示過濾錯誤（第 %d 字元）：%s\n", ep + 1, err); return 5; }
	}
	int rc = 0;
	if (dump_n) {                                            /* 逐層欄位樹（給交叉驗證與除錯） */
		if (dump_n < 1 || (size_t)dump_n > cap.n) { fprintf(stderr, "pomelo-packets: 封包編號超出範圍（1～%zu）\n", cap.n); rc = 5; goto done; }
		PkTree t = { 0 }; PkDis d; pk_dissect(&an.reg, &cap.rec[dump_n - 1], pk_data(&cap, (size_t)dump_n - 1), &d, &t);
		for (int i = 0; i < t.n; i++) out("%*s%s\n", t.f[i].depth * 2, "", t.f[i].text);
		out("# proto=%s info=%s\n", pk_proto_name(d.proto), d.info);
		pk_tree_free(&t); goto done;
	}
	if (export_id >= 0) {
		PkRtp *s = pk_rtp_by_id(&an, export_id);
		if (!s) { fprintf(stderr, "pomelo-packets: 沒有 ID 為 %d 的 RTP 串流（用 --rtp-streams 查看）\n", export_id); rc = 5; goto done; }
		if (!auth) {
			pk_audit("denied", "cli", "export-rtp without --i-have-authorization");
			fprintf(stderr, "%s\n", _("拒絕：把 RTP 還原成可聽音訊或影像等於還原通話內容，可能涉及他人通訊。\n只有在你已取得授權（自己的通話，或書面授權的測試與障礙排除）時，才可加上 --i-have-authorization 重新執行。"));
			rc = 3; goto done;
		}
		if (!outp) { fprintf(stderr, "pomelo-packets: 需要 --out 檔案\n"); rc = 1; goto done; }
		PkAuth au = { 1, "cli" }; char err[300];
		char meta[300], tb[40]; pk_ts_str(s->t0, tb, sizeof tb); snprintf(meta, sizeof meta, "pomelo-packets %s; source=%s; stream=%d ssrc=0x%08x; capture-time=%s; contains call content - handle with authorization", PK_VERSION, cap.path, s->id, s->ssrc, tb);
		if (!strcmp(fmt, "wav")) {
			PkAudio A, B; PkRtp *rev = NULL;
			for (int k = 0; k < an.nrtp; k++) { PkRtp *o = an.rtp[k]; if (o != s && o->af == s->af && o->sport == s->dport && o->dport == s->sport) { rev = o; break; } if (o != s && s->call >= 0 && o->call == s->call && !rev && o->ssrc != s->ssrc) rev = o; }
			int rA = pk_media_audio(&an, &cap, s, &au, 0, &A);
			if (rA) { fprintf(stderr, "pomelo-packets: %s\n", A.why[0] ? A.why : _("無法解碼")); rc = rA == -13 ? 3 : 2; goto done; }
			PkAudio B0; memset(&B0, 0, sizeof B0); int haveB = 0;
			if (rev && strcmp(mix, "a")) { if (!pk_media_audio(&an, &cap, rev, &au, 0, &B0)) haveB = 1; }
			int mode = !strcmp(mix, "both") ? PK_MIX_BOTH : !strcmp(mix, "a") ? PK_MIX_A : PK_MIX_STEREO;
			if (!haveB) mode = PK_MIX_A;
			(void)B;
			if (pk_media_wav(&A, haveB ? &B0 : NULL, mode, outp, meta, &au, err, sizeof err)) { fprintf(stderr, "pomelo-packets: %s\n", err); rc = 2; }
			else out(_("已匯出 %s（%zu 個樣本，%d Hz%s）；DTMF：%s\n"), outp, A.n, A.rate, haveB ? (mode == PK_MIX_STEREO ? "，雙聲道各一個方向" : "，混音") : "", A.dtmf_n ? A.dtmf : "-");
			if (A.dtmf_n) { A.dtmf[A.dtmf_n] = 0; }
			pk_audio_free(&A); pk_audio_free(&B0);
		} else if (!strcmp(fmt, "payload")) { if (pk_media_payload(&an, &cap, s, &au, outp, err, sizeof err)) { fprintf(stderr, "pomelo-packets: %s\n", err); rc = 2; } else out(_("已匯出原始負載到 %s\n"), outp); }
		else if (!strcmp(fmt, "h264") || !strcmp(fmt, "ivf")) { if (pk_media_video(&an, &cap, s, &au, outp, err, sizeof err)) { fprintf(stderr, "pomelo-packets: %s\n", err); rc = 2; } else out(_("已匯出影像到 %s（%s）\n"), outp, fmt); }
		else { fprintf(stderr, "pomelo-packets: 不認得的格式 %s\n", fmt); rc = 1; }
		goto done;
	}
	if (do_sum || (filter && !(do_conv || do_end || do_rtp || do_voip || fol))) {
		/* 套用過濾：統計符合的封包數 */
		size_t match = 0; PkDis *d = malloc(sizeof *d);
		for (size_t i = 0; i < cap.n; i++) { pk_dissect(&an.reg, &cap.rec[i], pk_data(&cap, i), d, NULL); if (!flt || pk_filter_eval(flt, d)) { match++; if (!do_sum && !g_json) { char t[40], s[48], dd[48]; pk_ts_str(cap.rec[i].ts, t, sizeof t); pk_ip_str(d->af, d->sip, s, sizeof s); pk_ip_str(d->af, d->dip, dd, sizeof dd); out("%zu\t%s\t%s\t%s\t%s\t%u\t%s\n", i + 1, t, s, dd, pk_proto_name(d->proto), d->len, d->info); } } }
		free(d);
		if (!do_sum) { if (g_json || filter) { out("# "); out(_("符合 %zu／%zu 個封包\n"), match, cap.n); } }
		else {
			char dur[40]; fmt_dur((double)(an.t1 - an.t0) / 1e9, dur, sizeof dur); char t0[40], t1[40]; pk_ts_str(an.t0, t0, sizeof t0); pk_ts_str(an.t1, t1, sizeof t1);
			int nbad = 0; for (int i = 0; i < an.nrtp; i++) if (an.rtp[i]->lamp) nbad++;
			if (g_json) {
				out("{\"file\": \"%s\", \"packets\": %zu, \"matched\": %zu, \"bytes\": %llu, \"start\": \"%s\", \"end\": \"%s\", \"conversations\": %d, \"endpoints\": %d, \"rtp_streams\": %d, \"rtp_problem_streams\": %d, \"voip_calls\": %d, \"expert\": {", file, cap.n, match, (unsigned long long)an.tot_bytes, t0, t1, an.nconv, an.nend, an.nrtp, nbad, an.ncall);
				for (int k = 0; k < 16; k++) if (an.ex_counts[k]) out("\"%d\": %d, ", 1 << k, an.ex_counts[k]);
				out("\"_\": 0}}\n");
			} else {
				out(_("檔案：%s%s\n"), file, cap.truncated ? _("（檔案有損毀或超過上限，只載入一部分）") : "");
				out(_("封包：%zu（符合過濾 %zu）　位元組：%llu　時間：%s\n"), cap.n, match, (unsigned long long)an.tot_bytes, dur);
				out(_("起訖：%s ～ %s\n"), t0, t1);
				PkHier h[PKP_N]; memcpy(h, an.hier, sizeof h); h[PKP_FRAME].pk = 0; qsort(h, PKP_N, sizeof h[0], cmp_hier);
				int pids[PKP_N]; for (int k = 0; k < PKP_N; k++) pids[k] = (int)(h + k - h);
				(void)pids;
				out("%s", _("協定分布："));
				int shown = 0; for (int k = 0; k < PKP_N && shown < 8; k++) if (h[k].pk) { int id = -1; for (int q = 0; q < PKP_N; q++) if (an.hier[q].pk == h[k].pk && an.hier[q].by == h[k].by && q != PKP_FRAME) { id = q; break; } out("%s%s %llu", shown ? "、" : "", id >= 0 ? pk_proto_name(id) : "?", (unsigned long long)h[k].pk); shown++; }
				out("\n");
				PkConv **cv = malloc((size_t)(an.nconv + 1) * sizeof *cv); for (int k = 0; k < an.nconv; k++) cv[k] = &an.conv[k];
				qsort(cv, (size_t)an.nconv, sizeof *cv, cmp_conv_by);
				out(_("主要對話（依流量）：\n"));
				for (int k = 0; k < an.nconv && k < 5; k++) { char ap[200]; addr_pair(cv[k], ap, sizeof ap); out("  %-6s %s  %llu 封包／%llu 位元組\n", cv[k]->proto == 6 ? "TCP" : cv[k]->proto == 17 ? "UDP" : "IP", ap, (unsigned long long)(cv[k]->pk[0] + cv[k]->pk[1]), (unsigned long long)(cv[k]->by[0] + cv[k]->by[1])); }
				free(cv);
				int nex = 0; for (int k = 0; k < 16; k++) nex += an.ex_counts[k];
				out(_("專家資訊：%d 項"), nex); for (int k = 0; k < 16; k++) if (an.ex_counts[k]) out("　%s %d", pk_expert_name(1 << k), an.ex_counts[k]); out("\n");
				out(_("RTP 串流：%d 條（品質不佳或需注意 %d 條）；VoIP 呼叫：%d 通\n"), an.nrtp, nbad, an.ncall);
			}
		}
	} else if (do_conv) {
		if (g_json) out("[\n"); else out("%-5s %-6s %-45s %9s %11s %9s\n", "ID", _("協定"), _("對話"), _("封包"), _("位元組"), _("時間(s)"));
		for (int k = 0; k < an.nconv; k++) { PkConv *c = &an.conv[k]; char ap[200]; addr_pair(c, ap, sizeof ap);
			if (g_json) out("  {\"id\": %d, \"proto\": %d, \"endpoints\": \"%s\", \"packets\": %llu, \"bytes\": %llu, \"duration_s\": %.3f}%s\n", k, c->proto, ap, (unsigned long long)(c->pk[0] + c->pk[1]), (unsigned long long)(c->by[0] + c->by[1]), (double)(c->t1 - c->t0) / 1e9, k + 1 < an.nconv ? "," : "");
			else out("%-5d %-6s %-45s %9llu %11llu %9.3f\n", k, c->proto == 6 ? "TCP" : c->proto == 17 ? "UDP" : "IP", ap, (unsigned long long)(c->pk[0] + c->pk[1]), (unsigned long long)(c->by[0] + c->by[1]), (double)(c->t1 - c->t0) / 1e9); }
		if (g_json) out("]\n");
	} else if (do_end) {
		if (g_json) out("[\n"); else out("%-40s %9s %9s %11s %11s\n", _("位址"), _("送出封包"), _("收到封包"), _("送出位元組"), _("收到位元組"));
		for (int k = 0; k < an.nend; k++) { PkEnd *e = &an.end[k]; char ip[48]; pk_ip_str(e->af, e->a, ip, sizeof ip);
			if (g_json) out("  {\"address\": \"%s\", \"tx_packets\": %llu, \"rx_packets\": %llu, \"tx_bytes\": %llu, \"rx_bytes\": %llu}%s\n", ip, (unsigned long long)e->txp, (unsigned long long)e->rxp, (unsigned long long)e->txb, (unsigned long long)e->rxb, k + 1 < an.nend ? "," : "");
			else out("%-40s %9llu %9llu %11llu %11llu\n", ip, (unsigned long long)e->txp, (unsigned long long)e->rxp, (unsigned long long)e->txb, (unsigned long long)e->rxb); }
		if (g_json) out("]\n");
	} else if (do_rtp) {
		if (g_json) { out("[\n"); for (int k = 0; k < an.nrtp; k++) rtp_json(&an, an.rtp[k], k + 1 == an.nrtp); out("]\n"); }
		else {
			out("%-3s %-23s %-23s %-10s %-8s %7s %13s %5s %5s %8s %8s %5s %s\n", "ID", _("來源"), _("目的"), "SSRC", _("編碼"), _("封包"), _("遺失"), _("亂序"), _("重複"), _("抖動max"), _("delta max"), "MOS*", _("品質"));
			for (int k = 0; k < an.nrtp; k++) { PkRtp *s = an.rtp[k]; char sa[48], da[48], s1[64], d1[64]; pk_ip_str(s->af, s->sip, sa, sizeof sa); pk_ip_str(s->af, s->dip, da, sizeof da); snprintf(s1, sizeof s1, "%s:%u", sa, s->sport); snprintf(d1, sizeof d1, "%s:%u", da, s->dport);
				double lp = s->expected > 0 ? 100.0 * (double)s->lost / (double)s->expected : 0;
				out("%-3d %-23s %-23s 0x%08x %-8s %7llu %6lld(%4.1f%%) %5u %5u %6.1fms %6.1fms %5.2f %s%s\n", s->id, s1, d1, s->ssrc, s->codec, (unsigned long long)s->pk, (long long)s->lost, lp, s->ooo, s->dup, s->jitter_max, s->delta_max, s->mos, lamp_l(s->lamp), s->heur ? _("（啟發式辨識）") : ""); }
			if (an.nrtp) out("%s\n", _("* MOS 是依 E-model 簡化版的估計值（不是實際聆聽測試）；擷取點在接收端時最接近使用者感受。"));
		}
	} else if (do_voip) {
		if (g_json) out("[\n");
		for (int k = 0; k < an.ncall; k++) {
			PkCall *c = &an.call[k]; char t0[40]; pk_ts_str(c->t0, t0, sizeof t0); double du = c->t_ans ? (double)(pk_call_end(&an, c) - c->t_ans) / 1e9 : 0;
			if (g_json) {
				char f[240], t[240], cid[240]; jstr(f, sizeof f, c->from); jstr(t, sizeof t, c->to); jstr(cid, sizeof cid, c->callid);
				out("  {\"id\": %d, \"call_id\": %s, \"state\": \"%s\", \"final_code\": %d, \"from\": %s, \"to\": %s, \"start\": \"%s\", \"duration_s\": %.1f, \"codec\": \"%s\", \"sip_messages\": %d, \"rtp_streams\": [", c->id, cid, pk_call_state_name(c->state), c->final_code, f, t, t0, du, c->codec, c->nmsg);
				for (int q = 0; q < c->nrtp; q++) out("%s%d", q ? ", " : "", c->rtp[q]);
				out("]}%s\n", k + 1 < an.ncall ? "," : "");
			} else {
				out("#%d  %s  %s -> %s  [%s%s]  %s  %.1fs  %s\n", c->id, t0, c->from, c->to, pk_call_state_name(c->state), c->final_code ? "" : "", c->codec[0] ? c->codec : "-", du, c->callid);
				for (int q = 0; q < c->nrtp; q++) { PkRtp *s = an.rtp[c->rtp[q]]; out("      RTP #%d %s MOS*=%.2f %s 遺失 %.1f%% 抖動 %.1fms\n", s->id, s->codec, s->mos, lamp_l(s->lamp), s->expected > 0 ? 100.0 * (double)s->lost / (double)s->expected : 0, s->jitter_max); }
				for (char *h = c->hint, *nl; *h && (nl = strchr(h, '\n')); h = nl + 1) { *nl = 0; char *t = strchr(h, '\t'); if (t) *t = 0; out("      ! %s\n", h); if (t) *t = '\t'; *nl = '\n'; }
			}
		}
		if (g_json) out("]\n");
		else if (!an.ncall) out("%s\n", _("沒有找到 SIP 呼叫"));
	} else if (fol) {
		int udp = !strncmp(fol, "udp:", 4);
		if (strncmp(fol, "tcp:", 4) && !udp) { fprintf(stderr, "pomelo-packets: --follow 要寫成 tcp:N 或 udp:N\n"); rc = 5; goto done; }
		char *e; long id = strtol(fol + 4, &e, 10);
		if (*e || id < 0 || id >= an.nconv) { fprintf(stderr, "pomelo-packets: 串流編號不合法（用 --conversations 查看）\n"); rc = 5; goto done; }
		PkFollow f; if (udp ? pk_follow_udp(&an, &cap, (uint32_t)id, &f) : pk_follow_tcp(&an, &cap, (uint32_t)id, &f)) { rc = 5; goto done; }
		out("# %s <-> %s  %llu / %llu 位元組%s\n", f.ends[0], f.ends[1], (unsigned long long)f.bytes[0], (unsigned long long)f.bytes[1], f.gaps ? "（有缺口）" : "");
		for (int k = 0; k < f.n; k++) {
			PkSeg *s = &f.s[k];
			if (s->gap) { out("[... 缺 %d 位元組 ...]\n", s->gap); continue; }
			out("%s", s->dir ? ">>> " : "<<< ");
			if (hex) { char hb[8192]; pk_hexdump(s->p, s->len < 512 ? s->len : 512, hb, sizeof hb); out("\n%s", hb); }
			else { char b[2048]; uint32_t l = s->len < 2000 ? s->len : 2000; for (uint32_t q = 0; q < l; q++) b[q] = isprint(s->p[q]) || s->p[q] == '\n' ? (char)s->p[q] : s->p[q] == '\r' ? ' ' : '.'; b[l] = 0; out("%s\n", b); }
		}
		pk_follow_free(&f);
	}
done:
	pk_filter_free(flt); pk_an_free(&an); pk_cap_free(&cap);
	return rc;
}
