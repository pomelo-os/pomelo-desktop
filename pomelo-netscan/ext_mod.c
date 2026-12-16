/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ext_mod.c — 外部檢測的階段 1 模組（全部是 L0：被動／低風險）與執行流程
 *
 * 模組表有 level 欄位；ext_run 對每個模組先過閘門（ext_gate_level），不過就一個封包都不送。本輪沒有 L1（主動驗證）模組。
 * 硬性界線：不猜密碼、不利用、不取出資料、不提權、不做 DoS／壓力測試、不規避防火牆／WAF、不爬範圍外子網域、不送 SQLi／XSS 測試字串。 */
#include "ext.h"
#include "cve.h"
#include "ext-rules-builtin.h"
#include <ctype.h>
#include <unistd.h>
#include <dirent.h>

/* ---------------------------------------------------------------- 規則載入 */
const char *ext_user_rules_dir(void)
{
	static char d[600];
	const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
	if (x && x[0] == '/') snprintf(d, sizeof d, "%s/pomelo/netscan/ext", x);
	else snprintf(d, sizeof d, "%s/.config/pomelo/netscan/ext", h ? h : "/tmp");
	return d;
}
static void rerr(ExtRules *r, const char *origin, int ln, const char *msg)
{
	if (r->nerr < 8) snprintf(r->err[r->nerr], sizeof r->err[0], _("規則檔 %s 第 %d 行：%s（已略過）"), origin, ln, msg);
	r->nerr++;
}
#define GROW(arr, n, T) do { T *np = realloc(r->arr, ((size_t)r->n + 1) * sizeof(T)); if (!np) goto done; r->arr = np; } while (0)
static int bad_path(const char *p)
{
	if (p[0] != '/' || strlen(p) > 90 || strstr(p, "..")) return 1;
	for (const unsigned char *c = (const unsigned char *)p; *c; c++) if (*c <= 32 || *c >= 127 || strchr("'\"<>`\\{}|", *c)) return 1;
	static const char *const deny[] = { "union", "select", "%27", "%22", "%3c", "%3e", "script", "../", NULL };
	char l[100];
	ns_cpy(l, sizeof l, p);
	for (char *c = l; *c; c++) *c = (char)tolower((unsigned char)*c);
	for (int i = 0; deny[i]; i++) if (strstr(l, deny[i])) return 1;
	return 0;
}
int ext_rules_parse(ExtRules *r, const char *kind, const char *text, const char *origin)
{
	char *t = strdup(text), *sv = NULL;
	if (!t) return 0;
	int ln = 0, added = 0;
	const char *p = text;
	(void)p;
	/* 保留空行的行號：逐行手動切 */
	char *cur = t;
	while (cur && *cur) {
		char *nl = strchr(cur, '\n');
		if (nl) *nl = 0;
		char *line = cur;
		cur = nl ? nl + 1 : NULL;
		ln++;
		size_t L = strlen(line);
		if (L && line[L - 1] == '\r') line[L - 1] = 0;
		if (!*line || *line == '#') continue;
		char *f[9];
		int n = 0;
		char *q = line;
		while (n < 9) { f[n++] = q; char *tab = strchr(q, '\t'); if (!tab) break; *tab = 0; q = tab + 1; }
		char m[120];
		if (!strcmp(kind, "web-headers")) {
			if (n < 8) { snprintf(m, sizeof m, "%s", _("欄位不足（需要 8 欄）")); rerr(r, origin, ln, m); continue; }
			int sev = atoi(f[4]);
			if (sev < 1 || sev > 5 || !*f[0] || !*f[1]) { rerr(r, origin, ln, _("嚴重度要 1 到 5，id 與標頭不可空白")); continue; }
			if (strcmp(f[2], "missing") && strcmp(f[2], "present") && strcmp(f[2], "leak") && strcmp(f[2], "bad")) { rerr(r, origin, ln, _("種類只能是 missing、present、leak、bad")); continue; }
			for (const char *c = f[1]; *c; c++) if (!(isalnum((unsigned char)*c) || *c == '-')) { rerr(r, origin, ln, _("標頭名稱不合法")); goto nextline; }
			GROW(hdr, nhdr, ExtHdrRule);
			ExtHdrRule *x = &r->hdr[r->nhdr++];
			memset(x, 0, sizeof *x);
			ns_cpy(x->id, sizeof x->id, f[0]); ns_cpy(x->hdr, sizeof x->hdr, f[1]); ns_cpy(x->kind, sizeof x->kind, f[2]); ns_cpy(x->cond, sizeof x->cond, f[3]);
			x->sev = sev; ns_cpy(x->title, sizeof x->title, f[5]); ns_cpy(x->why, sizeof x->why, f[6]); ns_cpy(x->how, sizeof x->how, f[7]);
			added++;
		} else if (!strcmp(kind, "web-paths")) {
			if (n < 7) { rerr(r, origin, ln, _("欄位不足（需要 7 欄）")); continue; }
			int sev = atoi(f[3]);
			if (sev < 1 || sev > 5 || !*f[0] || !*f[2]) { rerr(r, origin, ln, _("嚴重度要 1 到 5，id 與特徵字串不可空白（沒有特徵字串會造成大量誤報）")); continue; }
			if (bad_path(f[1])) { rerr(r, origin, ln, _("路徑不合法（要以 / 開頭，不可含引號、角括號、..，也不接受含測試字串的路徑——這個版本只做被動檢測）")); continue; }
			GROW(path, npath, ExtPathRule);
			ExtPathRule *x = &r->path[r->npath++];
			memset(x, 0, sizeof *x);
			ns_cpy(x->id, sizeof x->id, f[0]); ns_cpy(x->path, sizeof x->path, f[1]); ns_cpy(x->sig, sizeof x->sig, f[2]);
			x->sev = sev; ns_cpy(x->title, sizeof x->title, f[4]); ns_cpy(x->why, sizeof x->why, f[5]); ns_cpy(x->how, sizeof x->how, f[6]);
			added++;
		} else if (!strcmp(kind, "tls-weak")) {
			if (n < 6) { rerr(r, origin, ln, _("欄位不足（需要 6 欄）")); continue; }
			int sev = atoi(f[2]);
			if (sev < 1 || sev > 5 || !*f[0] || !*f[1]) { rerr(r, origin, ln, _("嚴重度要 1 到 5")); continue; }
			for (const char *c = f[1]; *c; c++) if (!(isalnum((unsigned char)*c) || strchr(":!+-@_", *c))) { rerr(r, origin, ln, _("密碼組字串不合法")); goto nextline; }
			GROW(tls, ntls, ExtTlsRule);
			ExtTlsRule *x = &r->tls[r->ntls++];
			memset(x, 0, sizeof *x);
			ns_cpy(x->id, sizeof x->id, f[0]); ns_cpy(x->ciphers, sizeof x->ciphers, f[1]); x->sev = sev;
			ns_cpy(x->title, sizeof x->title, f[3]); ns_cpy(x->why, sizeof x->why, f[4]); ns_cpy(x->how, sizeof x->how, f[5]);
			added++;
		} else if (!strcmp(kind, "pkg-cve")) {
			if (n < 6 || strncmp(f[0], "CVE-", 4) || !*f[1] || !*f[3]) { rerr(r, origin, ln, _("欄位不足或 CVE 編號不對（需要 6 欄）")); continue; }
			GROW(pkg, npkg, ExtPkgRule);
			ExtPkgRule *x = &r->pkg[r->npkg++];
			memset(x, 0, sizeof *x);
			ns_cpy(x->cve, sizeof x->cve, f[0]); ns_cpy(x->pkg, sizeof x->pkg, f[1]); ns_cpy(x->distro, sizeof x->distro, f[2]); ns_cpy(x->fixed, sizeof x->fixed, f[3]);
			x->cvss = atof(f[4]); ns_cpy(x->summary, sizeof x->summary, f[5]);
			added++;
		}
nextline:;
	}
done:
	free(t);
	(void)sv;
	return added;
}
void ext_rules_load(ExtRules *r)
{
	memset(r, 0, sizeof *r);
	ext_rules_parse(r, "web-headers", EXT_RULES_WEB_HEADERS, "內建 web-headers");
	ext_rules_parse(r, "web-paths", EXT_RULES_WEB_PATHS, "內建 web-paths");
	ext_rules_parse(r, "tls-weak", EXT_RULES_TLS_WEAK, "內建 tls-weak");
	ext_rules_parse(r, "pkg-cve", EXT_RULES_PKG_CVE, "內建 pkg-cve");
	static const char *const kinds[] = { "web-headers", "web-paths", "tls-weak", "pkg-cve" };
	for (int i = 0; i < 4; i++) {
		char p[700];
		snprintf(p, sizeof p, "%s/%s.tsv", ext_user_rules_dir(), kinds[i]);
		size_t n;
		char *t = ns_read_file(p, &n);
		if (!t) continue;
		ext_rules_parse(r, kinds[i], t, p);
		free(t);
	}
}
void ext_rules_free(ExtRules *r) { free(r->hdr); free(r->path); free(r->tls); free(r->pkg); memset(r, 0, sizeof *r); }

/* ---------------------------------------------------------------- 共用 */
static int is_web_port(int p) { return p == 80 || p == 8080 || p == 8000 || p == 8008 || p == 8888 || p == 443 || p == 8443; }
static int is_tls_port(int p) { return p == 443 || p == 8443 || p == 993 || p == 995 || p == 465; }
static void ep_name(char *out, size_t n, const ExtTarget *t, int port) { snprintf(out, n, "%s:%d", t->host, port); }
static const char *first_ip(const ExtHost *h) { return h->nips ? h->ips[0] : NULL; }
/* 網站端點：開放的 web 埠；使用者指定埠時以該埠為準 */
static int web_eps(const ExtTarget *t, ExtHost *h, int *ports, int *tls, int max)
{
	int n = 0;
	if (t->port && max > 0) {       /* 使用者指定了埠：只檢查那一個（協定看 http://、https://；標準 TLS 埠自動判斷） */
		ports[0] = t->port;
		tls[0] = t->scheme == 2 || (t->scheme == 0 && is_tls_port(t->port));
		for (int i = 0; i < h->n; i++) if (h->o[i].port == t->port && h->o[i].tls) tls[0] = 1;
		return 1;
	}
	for (int i = 0; i < h->n && n < max; i++) {
		if (!h->o[i].web) continue;
		ports[n] = h->o[i].port; tls[n] = h->o[i].tls; n++;
	}
	return n;
}

/* ---------------------------------------------------------------- 模組：Port 掃描 */
typedef struct { ExtCtx *c; const ExtTarget *t; ExtHost *h; const char *ip; uint16_t *ports; int np; volatile int next; pthread_mutex_t mu; } PortJob;
static void *port_worker(void *a)
{
	PortJob *j = a;
	for (;;) {
		int i = __atomic_fetch_add(&j->next, 1, __ATOMIC_RELAXED);
		if (i >= j->np || ext_stopped(j->c)) break;
		int fd = ext_connect(j->c, j->t->host, j->ip, j->ports[i], 1500);
		if (fd < 0) continue;
		char ban[160] = "";
		int p = j->ports[i];
		if (!is_web_port(p) && p != 3389) {         /* 被動：只讀對方主動送出的 banner（SSH、FTP、SMTP…），自己不送任何資料 */
			ExtConn k = { fd, NULL, NULL };
			char b[200];
			int n = ext_conn_read(&k, b, sizeof b - 1, 700);
			if (n > 0) { b[n] = 0; for (int q = 0; q < n; q++) if ((unsigned char)b[q] < 32 && b[q] != ' ') b[q] = ' '; ns_clean(b); ns_cpy(ban, sizeof ban, b); }
		}
		close(fd);
		pthread_mutex_lock(&j->mu);
		if (j->h->n < 64) {
			ExtOpen *o = &j->h->o[j->h->n++];
			o->port = (uint16_t)p; ns_cpy(o->banner, sizeof o->banner, ban);
			o->tls = (p == 443 || p == 8443 || (p == j->t->port && j->t->scheme == 2)); o->web = is_web_port(p) || (p == j->t->port && j->t->scheme != 0) || (p == j->t->port && is_web_port(p));
		}
		pthread_mutex_unlock(&j->mu);
	}
	return NULL;
}
static int cmp_open(const void *a, const void *b) { return ((const ExtOpen *)a)->port - ((const ExtOpen *)b)->port; }
int ext_mod_ports(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R)
{
	const char *ip = first_ip(h);
	if (!ip) { er_note(R, _("%s：解析不到位址，略過 Port 掃描"), t->host); return -1; }
	uint16_t ports[1200];
	int np = ns_port_list(r->ports[0] ? r->ports : "common", ports, 1024);
	if (np <= 0) np = ns_port_common(ports, 1024);
	if (t->port) { int have = 0; for (int i = 0; i < np; i++) if (ports[i] == t->port) have = 1; if (!have && np < 1190) ports[np++] = (uint16_t)t->port; }
	PortJob j = { c, t, h, ip, ports, np, 0, PTHREAD_MUTEX_INITIALIZER };
	pthread_t th[EXT_CONC_MAX];
	int nt = c->conc;
	for (int i = 0; i < nt; i++) pthread_create(&th[i], NULL, port_worker, &j);
	for (int i = 0; i < nt; i++) pthread_join(th[i], NULL);
	qsort(h->o, (size_t)h->n, sizeof h->o[0], cmp_open);
	char ep[128], list[400] = "";
	for (int i = 0; i < h->n; i++) { char b[24]; snprintf(b, sizeof b, "%s%d", i ? "," : "", h->o[i].port); if (strlen(list) + strlen(b) < sizeof list) strcat(list, b); }
	snprintf(ep, sizeof ep, "%s", t->host);
	ExtFinding *f = er_add(R, "ports.list", ES_INFO, "ports", ep, _("開放的 TCP 埠"));
	if (f) { er_why(f, "%s", _("對外開放的埠就是攻擊面；這份清單用來確認是否只開了該開的。")); er_how(f, "%s", _("關閉不需要對外的服務，或用防火牆限制來源。")); er_evid(f, _("掃描 %d 個埠，開放：%s"), np, list[0] ? list : _("（無）")); }
	for (int i = 0; i < h->n; i++) {
		int p = h->o[i].port;
		char why[200];
		int risk = ns_port_risk(p, 0, why, sizeof why);
		if (risk >= 1) {
			char id[48], title[160];
			snprintf(id, sizeof id, "ports.exposed.%d", p);
			ep_name(ep, sizeof ep, t, p);
			snprintf(title, sizeof title, _("對外開放 %s（%d）"), ns_port_name(p, 0) ? ns_port_name(p, 0) : "?", p);
			f = er_add(R, id, risk >= 2 ? ES_HIGH : ES_MED, "ports", ep, title);
			if (f) { er_why(f, "%s", why[0] ? why : _("這類服務不應直接暴露在網際網路。")); er_how(f, "%s", _("用防火牆限制只有需要的來源位址能連線，或改走 VPN／SSH 通道。")); er_evid(f, _("TCP %d 可連線%s%s"), p, h->o[i].banner[0] ? _("；banner：") : "", h->o[i].banner); }
		} else er_pass(R);
		if (!strncmp(h->o[i].banner, "SSH-", 4)) ns_cpy(h->ssh_banner, sizeof h->ssh_banner, h->o[i].banner);
	}
	return 0;
}

/* ---------------------------------------------------------------- 模組：TLS／憑證 */
int ext_mod_tls(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R)
{
	const char *ip = first_ip(h);
	if (!ip) return -1;
	int ports[8], tls[8];
	int ne = 0;
	for (int i = 0; i < h->n && ne < 8; i++) if (h->o[i].tls) ports[ne++] = h->o[i].port;
	if (!ne && t->port && (t->scheme == 2 || (t->scheme == 0 && !is_web_port(t->port)))) {
		/* 使用者指定的非標準埠：握手一次判斷是不是 TLS */
		ExtTlsInfo ti;
		if (ext_tls_available() && ext_tls_handshake(c, t->host, ip, t->port, 0x0301, 0x0304, NULL, t->host, &ti) == 0) ports[ne++] = t->port;
	} else if (!ne && t->port && t->scheme == 2) ports[ne++] = t->port;
	(void)tls;
	if (!ne) { if (t->scheme != 1) er_note(R, _("%s：沒有偵測到 TLS 服務，略過 TLS 檢查"), t->host); return 0; }
	for (int e = 0; e < ne && !ext_stopped(c); e++) {
		int port = ports[e];
		for (int i = 0; i < h->n; i++) if (h->o[i].port == port) h->o[i].tls = 1;
		char ep[128];
		ep_name(ep, sizeof ep, t, port);
		ExtFinding *f;
		/* 舊協定 */
		static const struct { int ver; const char *name, *id; int sev; } old[] = { { 0x0300, "SSLv3", "tls.sslv3", ES_HIGH }, { 0x0301, "TLS 1.0", "tls.tls10", ES_MED }, { 0x0302, "TLS 1.1", "tls.tls11", ES_MED } };
		for (int i = 0; i < 3 && !ext_stopped(c); i++) {
			int ok = ext_tls_raw_version(c, t->host, ip, port, old[i].ver);
			if (ok == 1) {
				char title[160];
				snprintf(title, sizeof title, _("伺服器仍接受 %s"), old[i].name);
				f = er_add(R, old[i].id, old[i].sev, "tls", ep, title);
				if (f) { er_why(f, _("%s 已被淘汰，有已知的協定弱點，現代瀏覽器也已停止支援；啟用它只會讓降級攻擊更容易。"), old[i].name); er_how(f, "%s", _("只保留 TLS 1.2 與 TLS 1.3（nginx：ssl_protocols TLSv1.2 TLSv1.3;）。")); er_evid(f, _("送出 %s ClientHello，伺服器回覆 ServerHello（版本相符）"), old[i].name); }
			} else if (ok == 0) er_pass(R);
		}
		if (!ext_tls_available()) { er_note(R, "%s", _("本機沒有 libssl：只做了舊協定檢查，憑證與加密套件檢查無法進行（不是通過）")); continue; }
		ExtTlsInfo ti;
		int rc = ext_tls_handshake(c, t->host, ip, port, 0x0301, 0x0304, NULL, t->host, &ti);
		if (rc == 0) {
			char ev[380];
			snprintf(ev, sizeof ev, "%s %s；%s", ti.version, ti.cipher, ti.subj);
			if (ti.has_cert) {
				int se = ti.verify_err;
				if (ti.expired) { f = er_add(R, "tls.cert.expired", ES_HIGH, "tls", ep, _("憑證已過期")); if (f) { er_why(f, "%s", _("過期的憑證會讓瀏覽器顯示嚴重警告，使用者被訓練成忽略警告，也代表憑證更新流程失效。")); er_how(f, "%s", _("立即更新憑證；建議用 ACME（Let's Encrypt）自動續期並監控到期日。")); er_evid(f, _("到期已 %ld 天；主體：%s"), -ti.days_left, ti.subj); } }
				else if (ti.days_left < 14) { f = er_add(R, "tls.cert.expiring", ES_MED, "tls", ep, _("憑證即將到期（不到 14 天）")); if (f) { er_why(f, "%s", _("到期後網站會對所有訪客顯示安全警告。")); er_how(f, "%s", _("盡快續期，並設定自動續期與到期告警。")); er_evid(f, _("剩 %ld 天；主體：%s"), ti.days_left, ti.subj); } }
				else if (ti.days_left < 30) { f = er_add(R, "tls.cert.expiring", ES_LOW, "tls", ep, _("憑證將在 30 天內到期")); if (f) { er_why(f, "%s", _("需要安排續期。")); er_how(f, "%s", _("確認自動續期有在運作。")); er_evid(f, _("剩 %ld 天"), ti.days_left); } }
				else er_pass(R);
				if (ti.not_yet) { f = er_add(R, "tls.cert.notyet", ES_MED, "tls", ep, _("憑證尚未生效")); if (f) { er_why(f, "%s", _("憑證的生效時間在未來（或伺服器時鐘錯誤）。")); er_how(f, "%s", _("檢查伺服器時間與憑證有效期。")); } }
				if (ti.host_match == 0) { f = er_add(R, "tls.cert.mismatch", ES_MED, "tls", ep, _("憑證的名稱與網站不符")); if (f) { er_why(f, "%s", _("憑證主體與 SAN 都不包含這個網域，瀏覽器會警告。")); er_how(f, "%s", _("換發涵蓋這個網域的憑證（把網域加入 SAN）。")); er_evid(f, _("檢查的網域：%s；憑證主體：%s"), t->host, ti.subj); } }
				else if (ti.host_match == 1) er_pass(R);
				if (se == 18 || (ti.self_signed && se)) { f = er_add(R, "tls.cert.selfsigned", ES_MED, "tls", ep, _("使用自簽憑證")); if (f) { er_why(f, "%s", _("使用者與用戶端無法驗證伺服器身分，容易被中間人冒充。")); er_how(f, "%s", _("改用公開 CA（例如 Let's Encrypt）簽發的憑證。")); er_evid(f, _("簽發者與主體相同：%s"), ti.subj); } }
				else if (se == 20 || se == 21 || se == 19) { f = er_add(R, "tls.cert.chain", ES_MED, "tls", ep, _("憑證鏈不完整或無法驗證")); if (f) { er_why(f, "%s", _("伺服器沒有送出完整的中繼憑證，部分用戶端（尤其行動裝置、API 用戶端）會連線失敗。")); er_how(f, "%s", _("在伺服器設定中使用 fullchain（葉憑證＋中繼憑證）。")); er_evid(f, _("驗證結果：%s"), ti.verify_msg); } }
				else if (se && se != 10 && se != 62) { f = er_add(R, "tls.cert.untrusted", ES_LOW, "tls", ep, _("憑證沒有通過驗證")); if (f) { er_why(f, "%s", _("憑證無法被信任（原因見證據）。")); er_how(f, "%s", _("依證據修正憑證或憑證鏈。")); er_evid(f, _("驗證結果：%s（代碼 %d）"), ti.verify_msg, se); } }
				else if (!se) er_pass(R);
				if (strcasestr(ti.sig, "md5") || strcasestr(ti.sig, "sha1WithRSA") || !strcasecmp(ti.sig, "sha1WithRSAEncryption")) { f = er_add(R, "tls.cert.weaksig", ES_MED, "tls", ep, _("憑證使用弱簽章演算法")); if (f) { er_why(f, "%s", _("MD5／SHA-1 簽章可被偽造，瀏覽器已不信任。")); er_how(f, "%s", _("換發使用 SHA-256 以上簽章的憑證。")); er_evid(f, _("簽章演算法：%s"), ti.sig); } }
				if (ti.keybits >= 512 && ti.keybits < 2048 && ti.keybits != 521) { f = er_add(R, "tls.cert.shortkey", ES_MED, "tls", ep, _("憑證金鑰太短")); if (f) { er_why(f, "%s", _("RSA 金鑰短於 2048 位元已不安全。")); er_how(f, "%s", _("換發 RSA 2048 以上或 ECDSA P-256 的憑證。")); er_evid(f, _("金鑰長度：%d 位元"), ti.keybits); } }
			}
			f = er_add(R, "tls.negotiated", ES_INFO, "tls", ep, _("協商結果"));
			if (f) { er_why(f, "%s", _("預設協商得到的協定與加密套件。")); er_how(f, "%s", _("（資訊）")); er_evid(f, "%s", ev); }
			if (!strcmp(ti.version, "TLSv1") || !strcmp(ti.version, "TLSv1.1")) {}
		} else if (rc == -1) er_note(R, _("%s：TLS 握手失敗（伺服器可能只接受本機 OpenSSL 不支援的設定，憑證未檢查）"), ep);
		/* 弱加密套件（資料檔）。已知的幾類用原始 ClientHello 測（不受本機 OpenSSL 移除弱套件的影響）；使用者自訂的才走 OpenSSL */
		static const struct { const char *cs; uint16_t s[8]; int n; } raw[] = {
			{ "RC4", { 0x0005, 0x0004, 0xc011, 0xc007 }, 4 }, { "3DES", { 0x000a, 0xc012, 0x0016 }, 3 }, { "eNULL", { 0x0001, 0x0002, 0x003b, 0xc006, 0xc010 }, 5 },
			{ "aNULL", { 0x0018, 0x001b, 0x003a, 0xc018 }, 4 }, { "DES:!3DES", { 0x0009, 0x0015 }, 2 }, { "EXPORT", { 0x0003, 0x0006, 0x0008, 0x0014, 0x0011 }, 5 } };
		for (int i = 0; i < r->rules->ntls && !ext_stopped(c); i++) {
			const ExtTlsRule *tr = &r->rules->tls[i];
			int w = -9;
			char how[80] = "";
			for (size_t q = 0; q < LEN_(raw); q++) if (!strcmp(raw[q].cs, tr->ciphers)) { w = ext_tls_raw_suites(c, t->host, ip, port, raw[q].s, raw[q].n); w = w == 1 ? 0 : w == 0 ? -1 : -2; snprintf(how, sizeof how, "%s", _("原始 ClientHello")); }
			ExtTlsInfo wi;
			memset(&wi, 0, sizeof wi);
			if (w == -9) { w = ext_tls_handshake(c, t->host, ip, port, 0x0301, 0x0303, tr->ciphers, t->host, &wi); snprintf(how, sizeof how, "OpenSSL"); }
			if (w == 0) {
				f = er_add(R, tr->id, tr->sev, "tls", ep, tr->title);
				if (f) { er_why(f, "%s", tr->why); er_how(f, "%s", tr->how); er_evid(f, _("只提供「%s」類套件時，伺服器仍接受（%s）%s %s"), tr->ciphers, how, wi.version, wi.cipher); }
			} else if (w == -3) er_note(R, _("無法檢查「%s」類套件：本機 OpenSSL 不支援（不是通過）"), tr->ciphers);
			else if (w == -1 || w == -2) er_pass(R);
		}
	}
	return 0;
}

/* ---------------------------------------------------------------- 模組：HTTP 標頭與 Cookie */
static int has_version(const char *v)
{
	for (const char *p = v; *p; p++) if (*p == '/' && isdigit((unsigned char)p[1])) return 1;
	return 0;
}
static int session_like(const char *n)
{
	static const char *const k[] = { "sess", "sid", "auth", "token", "login", "jwt", "phpsessid", "jsessionid", NULL };
	char l[100];
	ns_cpy(l, sizeof l, n);
	for (char *c = l; *c; c++) *c = (char)tolower((unsigned char)*c);
	for (int i = 0; k[i]; i++) if (strstr(l, k[i])) return 1;
	return 0;
}
static void analyze_headers(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R, const ExtHttp *rs, int port, int tls)
{
	char ep[128], v[400];
	ep_name(ep, sizeof ep, t, port);
	int has_fa = 0;
	if (ext_http_hdr(rs, "Content-Security-Policy", v, sizeof v) && strcasestr(v, "frame-ancestors")) has_fa = 1;
	for (int i = 0; i < r->rules->nhdr; i++) {
		const ExtHdrRule *x = &r->rules->hdr[i];
		int have = ext_http_hdr(rs, x->hdr, v, sizeof v) != NULL;
		int hit = 0;
		char ev[300] = "";
		if (!strcmp(x->kind, "missing")) {
			if (!strcmp(x->cond, "https") && !tls) continue;
			if (!strcasecmp(x->hdr, "X-Frame-Options") && has_fa) { er_pass(R); continue; }
			hit = !have;
			if (hit) snprintf(ev, sizeof ev, _("HTTP %d 回應中沒有 %s 標頭"), rs->status, x->hdr);
		} else if (!strcmp(x->kind, "present")) { hit = have; if (hit) snprintf(ev, sizeof ev, "%s: %s", x->hdr, v); }
		else if (!strcmp(x->kind, "leak")) { hit = have && has_version(v); if (hit) snprintf(ev, sizeof ev, "%s: %s", x->hdr, v); }
		else if (!strcmp(x->kind, "bad")) { hit = have && x->cond[0] && strcasestr(v, x->cond); if (hit) snprintf(ev, sizeof ev, "%s: %s", x->hdr, v); }
		if (hit) { ExtFinding *f = er_add(R, x->id, x->sev, "http", ep, x->title); if (f) { er_why(f, "%s", x->why); er_how(f, "%s", x->how); er_evid(f, "%s", ev); } }
		else er_pass(R);
	}
	char sv[400];
	if (ext_http_hdr(rs, "Server", sv, sizeof sv)) ns_cpy(h->banner_srv, sizeof h->banner_srv, sv);
	if (ext_http_hdr(rs, "X-Powered-By", sv, sizeof sv)) ns_cpy(h->xpb, sizeof h->xpb, sv);
	/* HSTS 太短 */
	if (tls && ext_http_hdr(rs, "Strict-Transport-Security", v, sizeof v)) {
		const char *m = strcasestr(v, "max-age=");
		if (m && atol(m + 8) < 15552000) { ExtFinding *f = er_add(R, "http.hsts.short", ES_LOW, "http", ep, _("HSTS 有效期太短")); if (f) { er_why(f, "%s", _("HSTS 的 max-age 建議至少 6 個月（15552000 秒）。")); er_how(f, "%s", _("把 max-age 調到 31536000。")); er_evid(f, "Strict-Transport-Security: %s", v); } }
	}
	/* Cookie（只記名稱與旗標，不記值） */
	char ck[8][400];
	int nc = ext_http_hdrs(rs, "Set-Cookie", ck, 8);
	for (int i = 0; i < nc; i++) {
		char name[80];
		size_t nl = strcspn(ck[i], "=;");
		snprintf(name, sizeof name, "%.*s", (int)(nl < 79 ? nl : 79), ck[i]);
		int sess = session_like(name);
		int sec = strcasestr(ck[i], "; secure") != NULL, ho = strcasestr(ck[i], "httponly") != NULL, ss = strcasestr(ck[i], "samesite") != NULL;
		char id[64], title[160];
		if (!sec && tls) { snprintf(id, sizeof id, "cookie.secure.%s", name); snprintf(title, sizeof title, _("Cookie「%s」沒有 Secure 旗標"), name); ExtFinding *f = er_add(R, id, sess ? ES_MED : ES_LOW, "http", ep, title); if (f) { er_why(f, "%s", _("沒有 Secure 的 Cookie 可能經由未加密的 HTTP 連線送出而被竊聽。")); er_how(f, "%s", _("為 Cookie 加上 Secure。")); er_evid(f, _("Set-Cookie 名稱：%s；旗標：Secure=否 HttpOnly=%s SameSite=%s（值已略去）"), name, ho ? _("是") : _("否"), ss ? _("是") : _("否")); } }
		else er_pass(R);
		if (!ho) { snprintf(id, sizeof id, "cookie.httponly.%s", name); snprintf(title, sizeof title, _("Cookie「%s」沒有 HttpOnly 旗標"), name); ExtFinding *f = er_add(R, id, sess ? ES_MED : ES_LOW, "http", ep, title); if (f) { er_why(f, "%s", _("沒有 HttpOnly 的 Cookie 可被頁面腳本讀取，XSS 時會被偷走。")); er_how(f, "%s", _("為 Cookie 加上 HttpOnly（前端不需要讀它時）。")); er_evid(f, _("Set-Cookie 名稱：%s（值已略去）"), name); } }
		else er_pass(R);
		if (!ss) { snprintf(id, sizeof id, "cookie.samesite.%s", name); snprintf(title, sizeof title, _("Cookie「%s」沒有 SameSite 屬性"), name); ExtFinding *f = er_add(R, id, ES_LOW, "http", ep, title); if (f) { er_why(f, "%s", _("沒有 SameSite 時，瀏覽器預設行為因版本而異，跨站請求偽造（CSRF）防護較弱。")); er_how(f, "%s", _("加上 SameSite=Lax（或 Strict）。")); er_evid(f, _("Set-Cookie 名稱：%s"), name); } }
		else er_pass(R);
	}
}
int ext_mod_http(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R)
{
	const char *ip = first_ip(h);
	if (!ip) return -1;
	int ports[6], tls[6];
	int ne = web_eps(t, h, ports, tls, 6);
	if (!ne) { er_note(R, _("%s：沒有偵測到網站服務（沒有開放的 80／443 等埠），略過 HTTP 檢查"), t->host); return 0; }
	int have_https = 0, plain_port = 0;
	for (int i = 0; i < ne; i++) if (tls[i]) have_https = 1;
	for (int e = 0; e < ne && !ext_stopped(c); e++) {
		ExtHttp rs;
		char ep[128];
		ep_name(ep, sizeof ep, t, ports[e]);
		if (ext_http_get(c, t->host, ip, ports[e], tls[e], t->host, "/", NULL, &rs)) {
			if (!tls[e] && ports[e] == t->port && t->scheme == 0 && ext_tls_available()) {}
			er_note(R, _("%s：沒有得到 HTTP 回應"), ep);
			continue;
		}
		if (!tls[e]) plain_port = ports[e];
		analyze_headers(c, t, r, h, R, &rs, ports[e], tls[e]);
		/* HTTP → HTTPS 轉址 */
		if (!tls[e] && have_https) {
			char loc[400] = "";
			ext_http_hdr(&rs, "Location", loc, sizeof loc);
			int redir = (rs.status == 301 || rs.status == 302 || rs.status == 307 || rs.status == 308) && !strncasecmp(loc, "https://", 8);
			if (!redir) { ExtFinding *f = er_add(R, "http.no-redirect", ES_MED, "http", ep, _("HTTP 沒有導向 HTTPS")); if (f) { er_why(f, "%s", _("網站有 HTTPS，但用 http:// 進來的連線沒有被轉到 HTTPS，使用者可能一直停留在未加密連線。")); er_how(f, "%s", _("對 80 埠設定永久轉址（301）到 https://。")); er_evid(f, _("GET / 回應 HTTP %d%s%s"), rs.status, loc[0] ? _("，Location：") : "", loc); } }
			else er_pass(R);
		}
		/* CORS：一個帶 Origin 的請求；不送任何攻擊內容 */
		ExtHttp co;
		if (!ext_stopped(c) && !ext_http_get(c, t->host, ip, ports[e], tls[e], t->host, "/", "Origin: https://pomelo-netscan.invalid\r\n", &co)) {
			char ao[300], ac[60];
			int has_ao = ext_http_hdr(&co, "Access-Control-Allow-Origin", ao, sizeof ao) != NULL;
			int cred = ext_http_hdr(&co, "Access-Control-Allow-Credentials", ac, sizeof ac) && !strcasecmp(ac, "true");
			if (has_ao) {
				int star = !strcmp(ao, "*"), refl = strstr(ao, "pomelo-netscan.invalid") != NULL;
				if ((star || refl) && cred) { ExtFinding *f = er_add(R, "http.cors.credentials", ES_HIGH, "http", ep, _("CORS 允許任意來源並帶憑證")); if (f) { er_why(f, "%s", _("任何網站都能用訪客的登入狀態讀取這個網站的回應內容。")); er_how(f, "%s", _("只允許明確列出的來源；不要同時回傳 Access-Control-Allow-Credentials: true 與萬用或反射的來源。")); er_evid(f, _("Origin: https://pomelo-netscan.invalid → Access-Control-Allow-Origin: %s；Allow-Credentials: true"), ao); } }
				else if (star || refl) { ExtFinding *f = er_add(R, "http.cors.wide", ES_LOW, "http", ep, star ? _("CORS 允許所有來源（*）") : _("CORS 會反射任意來源")); if (f) { er_why(f, "%s", _("任何網站都能讀取這個網址的回應；若回應含非公開資料就有風險。")); er_how(f, "%s", _("只對需要的來源開放；公開資源才用 *。")); er_evid(f, _("Access-Control-Allow-Origin: %s"), ao); } }
				else er_pass(R);
			} else er_pass(R);
		}
	}
	(void)plain_port;
	return 0;
}

/* ---------------------------------------------------------------- 模組：敏感檔案 */
static int sig_hit(const char *body, int n, const char *sig)
{
	char s[160];
	ns_cpy(s, sizeof s, sig);
	char *sv = NULL;
	for (char *tok = strtok_r(s, "|", &sv); tok; tok = strtok_r(NULL, "|", &sv)) {
		if (!*tok) continue;
		for (int i = 0; i + (int)strlen(tok) <= n; i++) if (!strncmp(body + i, tok, strlen(tok))) return 1;
	}
	return 0;
}
int ext_mod_files(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R)
{
	const char *ip = first_ip(h);
	if (!ip) return -1;
	int ports[6], tls[6];
	int ne = web_eps(t, h, ports, tls, 6);
	if (!ne) return 0;
	int e = 0;
	for (int i = 0; i < ne; i++) if (tls[i]) { e = i; break; }      /* 有 HTTPS 就只查 HTTPS */
	char ep[128];
	ep_name(ep, sizeof ep, t, ports[e]);
	/* 偵測「什麼路徑都回 200」的網站：只用特徵字串判斷 */
	ExtHttp nx;
	char rp[64];
	snprintf(rp, sizeof rp, "/pomelo-nx-%08x", (unsigned)(ns_ms() * 2654435761u));
	int wildcard = !ext_http_get(c, t->host, ip, ports[e], tls[e], t->host, rp, NULL, &nx) && nx.status == 200;
	for (int i = 0; i < r->rules->npath && !ext_stopped(c); i++) {
		const ExtPathRule *pr = &r->rules->path[i];
		ExtHttp rs;
		if (ext_http_get(c, t->host, ip, ports[e], tls[e], t->host, pr->path, "Range: bytes=0-1023\r\n", &rs)) continue;
		int dirp = pr->path[strlen(pr->path) - 1] == '/';
		int hit = (rs.status == 200 || rs.status == 206) && sig_hit(rs.body, rs.body_len, pr->sig);
		/* 什麼路徑都回 200 的網站：內容跟「不存在的路徑」的回應相同（或是 HTML 首頁／錯誤頁）就不算；正常網站不做這個排除（phpinfo 本來就是 HTML） */
		if (hit && wildcard && !dirp) {
			int cmp = rs.body_len < nx.body_len ? rs.body_len : nx.body_len;
			if (cmp > 200) cmp = 200;
			if ((cmp > 0 && !strncmp(rs.body, nx.body, (size_t)cmp)) || !strncasecmp(rs.body, "<!", 2) || !strncasecmp(rs.body, "<html", 5)) hit = 0;
		}
		if (hit && wildcard && !dirp && !strcmp(pr->path, "/")) hit = 0;
		if (hit) {
			ExtFinding *f = er_add(R, pr->id, pr->sev, "files", ep, pr->title);
			char ct[100] = "";
			ext_http_hdr(&rs, "Content-Type", ct, sizeof ct);
			if (f) { er_why(f, "%s", pr->why); er_how(f, "%s", pr->how); er_evid(f, _("GET %s → HTTP %d，Content-Type：%s，內容符合特徵（內容未保存）"), pr->path, rs.status, ct[0] ? ct : "?"); }
		} else er_pass(R);
	}
	if (wildcard) er_note(R, _("%s：網站對不存在的路徑也回 200，敏感檔案只以內容特徵判斷"), ep);
	return 0;
}

/* ---------------------------------------------------------------- 模組：DNS */
int ext_spf_check(const char (*txt)[600], int n, char *why, size_t wn)
{
	int cnt = 0, bad = 0, soft = 0;
	for (int i = 0; i < n; i++) {
		if (strncasecmp(txt[i], "v=spf1", 6)) continue;
		cnt++;
		if (strcasestr(txt[i], " +all") || (strcasestr(txt[i], " all") && !strcasestr(txt[i], "-all") && !strcasestr(txt[i], "~all") && !strcasestr(txt[i], "?all"))) bad = 1;
		if (strcasestr(txt[i], "?all")) bad = 1;
		if (strcasestr(txt[i], "~all")) soft = 1;
	}
	if (!cnt) { snprintf(why, wn, "%s", _("沒有 SPF 記錄")); return 1; }
	if (cnt > 1) { snprintf(why, wn, "%s", _("有多筆 SPF 記錄（規範要求只能有一筆，否則驗證會失敗）")); return 4; }
	if (bad) { snprintf(why, wn, "%s", _("SPF 以 +all／?all 結尾，等於允許任何人冒用這個網域寄信")); return 2; }
	if (soft) { snprintf(why, wn, "%s", _("SPF 以 ~all（軟失敗）結尾")); return 3; }
	snprintf(why, wn, "%s", _("SPF 設定良好"));
	return 0;
}
int ext_dmarc_check(const char *txt, char *why, size_t wn)
{
	if (!txt || strncasecmp(txt, "v=DMARC1", 8)) { snprintf(why, wn, "%s", _("沒有 DMARC 記錄")); return 1; }
	if (strcasestr(txt, "p=none")) { snprintf(why, wn, "%s", _("DMARC 政策是 p=none（只監控，不攔截）")); return 2; }
	snprintf(why, wn, "%s", _("DMARC 已啟用攔截政策"));
	return 0;
}
static void extra_name(ExtCtx *c, const char *n) { if (c->ndns_extra < 8) ns_cpy(c->dns_extra[c->ndns_extra++], 256, n); }
int ext_mod_dns(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R)
{
	uint32_t x;
	if (!ns_ip_parse(t->host, &x)) { er_note(R, _("%s：是 IP 位址，DNS 模組不適用"), t->host); return 0; }
	const char *d = t->host;
	ExtRR rr[16];
	int rcode = 0, ad = 0;
	ExtFinding *f;
	char why[200], ep[128];
	snprintf(ep, sizeof ep, "%s", d);
	/* MX（判斷這個網域有沒有收信：影響 SPF／DMARC 的嚴重度） */
	int nmx = ext_dns(c, d, 15, rr, 16, &rcode, &ad);
	int has_mx = 0;
	for (int i = 0; i < nmx; i++) if (rr[i].type == 15 && strcmp(rr[i].data + strcspn(rr[i].data, " ") + 1, ".")) has_mx = 1;
	/* SPF */
	ExtRR tx[16];
	int nt = ext_dns(c, d, 16, tx, 16, &rcode, &ad);
	char txt[16][600];
	int ntxt = 0;
	for (int i = 0; i < nt && ntxt < 16; i++) if (tx[i].type == 16) ns_cpy(txt[ntxt++], 600, tx[i].data);
	int s = ext_spf_check((const char (*)[600])txt, ntxt, why, sizeof why);
	if (s == 0) er_pass(R);
	else if (nt >= 0) {
		f = er_add(R, s == 1 ? "dns.spf.missing" : s == 2 ? "dns.spf.open" : s == 3 ? "dns.spf.softfail" : "dns.spf.multi", s == 2 ? ES_HIGH : s == 1 ? (has_mx ? ES_MED : ES_LOW) : s == 4 ? ES_MED : ES_LOW, "dns", ep, why);
		if (f) { er_why(f, "%s", _("SPF 告訴收信方哪些伺服器可以代表這個網域寄信；沒設好時，別人比較容易冒用你的網域寄詐騙信。")); er_how(f, "%s", s == 1 ? _("新增 TXT 記錄，例如 v=spf1 include:你的寄信服務 -all；不寄信的網域用 v=spf1 -all。") : _("把結尾改成 -all（確認寄信來源都已列入後）。")); er_evid(f, "TXT %s：%s", d, ntxt ? txt[0] : _("（沒有 SPF）")); }
	}
	/* DMARC */
	char dq[300];
	snprintf(dq, sizeof dq, "_dmarc.%s", d);
	int nd = ext_dns(c, dq, 16, tx, 16, &rcode, &ad);
	const char *dm = NULL;
	for (int i = 0; i < nd; i++) if (tx[i].type == 16 && !strncasecmp(tx[i].data, "v=DMARC1", 8)) dm = tx[i].data;
	int ds = ext_dmarc_check(dm, why, sizeof why);
	if (ds == 0) er_pass(R);
	else if (nd >= 0) { f = er_add(R, ds == 1 ? "dns.dmarc.missing" : "dns.dmarc.none", ds == 1 ? (has_mx ? ES_MED : ES_LOW) : ES_LOW, "dns", ep, why); if (f) { er_why(f, "%s", _("DMARC 讓收信方知道驗證失敗的信要怎麼處理，並回報冒用情形。")); er_how(f, "%s", _("新增 _dmarc 的 TXT 記錄，例如 v=DMARC1; p=quarantine; rua=mailto:你的信箱；觀察後改成 p=reject。")); er_evid(f, "TXT _dmarc.%s：%s", d, dm ? dm : _("（沒有 DMARC）")); } }
	/* DKIM：只問幾個常見 selector，只列出存在的 */
	static const char *const sel[] = { "default", "google", "selector1", "selector2", "k1", "s1", NULL };
	char found[200] = "";
	for (int i = 0; sel[i] && !ext_stopped(c); i++) {
		char q[300];
		snprintf(q, sizeof q, "%s._domainkey.%s", sel[i], d);
		int k = ext_dns(c, q, 16, tx, 16, &rcode, &ad);
		for (int j = 0; j < k; j++) if (tx[j].type == 16 && strcasestr(tx[j].data, "p=")) { if (strlen(found) + 20 < sizeof found) { if (found[0]) strcat(found, ", "); strcat(found, sel[i]); } break; }
	}
	f = er_add(R, "dns.dkim.known", ES_INFO, "dns", ep, found[0] ? _("找到 DKIM 金鑰") : _("沒有在常見 selector 找到 DKIM"));
	if (f) { er_why(f, "%s", _("只檢查幾個常見 selector；找不到不代表沒有 DKIM（selector 名稱可自訂）。")); er_how(f, "%s", _("（資訊）")); er_evid(f, _("存在的 selector：%s"), found[0] ? found : _("（無）")); }
	/* CAA */
	int nc = ext_dns(c, d, 257, rr, 16, &rcode, &ad);
	if (nc > 0) er_pass(R);
	else if (nc == 0) { f = er_add(R, "dns.caa.missing", ES_LOW, "dns", ep, _("沒有 CAA 記錄")); if (f) { er_why(f, "%s", _("CAA 限制哪些憑證機構可以為你的網域簽發憑證。")); er_how(f, "%s", _("新增 CAA 記錄，例如 0 issue \"letsencrypt.org\"。")); er_evid(f, _("查詢 CAA %s：沒有記錄"), d); } }
	/* DNSSEC */
	int nk = ext_dns(c, d, 48, rr, 16, &rcode, &ad);
	int signedz = 0;
	for (int i = 0; i < nk; i++) if (rr[i].type == 48) signedz = 1;
	if (signedz) er_pass(R);
	else if (nk >= 0) { f = er_add(R, "dns.dnssec.off", ES_LOW, "dns", ep, _("沒有啟用 DNSSEC")); if (f) { er_why(f, "%s", _("沒有 DNSSEC 時，解析結果可被偽造（快取投毒）而無法偵測。")); er_how(f, "%s", _("在 DNS 代管商啟用 DNSSEC 並到網域註冊商設定 DS 記錄。")); er_evid(f, _("查詢 DNSKEY %s：沒有記錄"), d); } }
	/* NS（AXFR 與懸空 CNAME 用） */
	int nn = ext_dns(c, d, 2, rr, 16, &rcode, &ad);
	h->resolved = 1;
	/* 懸空 CNAME：只看範圍內名稱自己的 CNAME 目標有沒有解析（目標只做 DNS 查詢，不連線） */
	int ncn = ext_dns(c, d, 5, rr, 16, &rcode, &ad);
	for (int i = 0; i < ncn; i++) if (rr[i].type == 5) {
		char tgt[300];
		ns_cpy(tgt, sizeof tgt, rr[i].data);
		size_t L = strlen(tgt);
		if (L && tgt[L - 1] == '.') tgt[L - 1] = 0;
		extra_name(c, tgt);
		ExtRR a[4];
		int rc2 = 0, ad2 = 0;
		int na = ext_dns(c, tgt, 1, a, 4, &rc2, &ad2);
		if (rc2 == 3 || (na == 0 && rc2 == 0 && 0)) {
			f = er_add(R, "dns.cname.dangling", ES_HIGH, "dns", ep, _("懸空的 CNAME（可能被子網域接管）"));
			if (f) { er_why(f, "%s", _("這個名稱指向一個已不存在的目標；若目標是可註冊的外部服務，他人可以註冊後接管你的網域內容。")); er_how(f, "%s", _("刪除不再使用的 CNAME，或重新建立它指向的資源。")); er_evid(f, _("%s CNAME → %s，目標查詢結果：NXDOMAIN"), d, tgt); }
		}
	}
	/* 保存 NS 位址給 AXFR 模組（只解析名稱，不連線） */
	if (r->mods & (1u << EM_AXFR)) {
		c->nns_ok = 0;
		for (int i = 0; i < nn && i < 4; i++) if (rr[i].type == 2) {}
	}
	(void)nn;
	return 0;
}

/* ---------------------------------------------------------------- 模組：區域傳輸（低風險唯讀；預設關閉） */
int ext_mod_axfr(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R)
{
	uint32_t x;
	(void)r; (void)h;
	if (!ns_ip_parse(t->host, &x)) return 0;
	ExtRR rr[16];
	int rcode = 0, ad = 0;
	int nn = ext_dns(c, t->host, 2, rr, 16, &rcode, &ad);
	c->allow_axfr_ns = 1;
	c->nns_ok = 0;
	for (int i = 0; i < nn && i < 4; i++) {
		if (rr[i].type != 2) continue;
		char nsn[300];
		ns_cpy(nsn, sizeof nsn, rr[i].data);
		size_t L = strlen(nsn);
		if (L && nsn[L - 1] == '.') nsn[L - 1] = 0;
		extra_name(c, nsn);
		ExtRR a[4];
		int na = ext_dns(c, nsn, 1, a, 4, &rcode, &ad);
		for (int k = 0; k < na && c->nns_ok < 8; k++) if (a[k].type == 1) ns_cpy(c->ns_ok[c->nns_ok++], 46, a[k].data);
	}
	char ep[128];
	snprintf(ep, sizeof ep, "%s", t->host);
	int allowed = 0;
	for (int i = 0; i < c->nns_ok && !ext_stopped(c); i++) {
		char out[100];
		int nrec = 0;
		if (ext_dns_axfr(c, t->host, c->ns_ok[i], out, sizeof out, &nrec) == 0) {
			ExtFinding *f = er_add(R, "dns.axfr", ES_HIGH, "axfr", ep, _("名稱伺服器允許區域傳輸（AXFR）"));
			if (f) { er_why(f, "%s", _("任何人都能下載整個網域的記錄，洩漏所有主機名稱與內部架構。")); er_how(f, "%s", _("限制 AXFR 只允許次要名稱伺服器的位址（allow-transfer）。")); er_evid(f, _("%s 回應：%s（只計算筆數，內容未保存）"), c->ns_ok[i], out); }
			allowed = 1;
		}
	}
	if (!allowed && c->nns_ok) er_pass(R);
	if (!c->nns_ok) er_note(R, _("%s：沒有找到授權名稱伺服器位址，略過區域傳輸檢查"), t->host);
	c->allow_axfr_ns = 0;
	return 0;
}

/* ---------------------------------------------------------------- 模組：已知 CVE 的保守版本比對 */
int ext_mod_cve(ExtCtx *c, const ExtTarget *t, const ExtRun *r, ExtHost *h, ExtResult *R)
{
	(void)c; (void)r;
	NsDev *d = calloc(1, sizeof *d);
	if (!d) return -1;
	if (h->banner_srv[0]) nd_ev(d, "HTTP", "server", "%s", h->banner_srv);
	if (h->xpb[0]) nd_ev(d, "HTTP", "x-powered-by", "%s", h->xpb);
	for (int i = 0; i < h->n; i++) {
		const char *b = h->o[i].banner;
		if (!b[0]) continue;
		if (!strncmp(b, "SSH-", 4)) nd_ev(d, "SSH", "banner", "%s", b);
		else if (h->o[i].port == 21) nd_ev(d, "FTP", "banner", "%s", b);
		else if (h->o[i].port == 25 || h->o[i].port == 587) nd_ev(d, "SMTP", "banner", "%s", b);
	}
	CveHit hits[24];
	int n = d->nev ? cve_match_dev(d, hits, 24) : 0;
	for (int i = 0; i < n; i++) {
		char id[64], title[200], ep[128];
		snprintf(id, sizeof id, "cve.%s.%s", hits[i].cve, hits[i].product);
		snprintf(title, sizeof title, _("服務版本可能受 %s 影響（%s %s）"), hits[i].cve, hits[i].product, hits[i].version);
		snprintf(ep, sizeof ep, "%s", t->host);
		int sev = hits[i].cvss >= 9 ? ES_HIGH : hits[i].cvss >= 7 ? ES_MED : hits[i].cvss >= 4 ? ES_LOW : ES_INFO;
		ExtFinding *f = er_add(R, id, sev, "cve", ep, title);
		if (f) {
			er_why(f, _("依服務自己公開的版本（%s）比對到已公開弱點：%s。僅依版本推斷，可能誤報——發行版常把修補回移到舊版號（此項%s）。條件：%s"), hits[i].source, hits[i].summary, hits[i].backport ? _("版本字串帶發行版標記，誤報機率較高") : _("版本字串沒有發行版標記"), hits[i].note[0] ? hits[i].note : "-");
			er_how(f, _("確認實際套件版本與發行版安全公告；若確實受影響，升級到 %s 或以上（或發行版的修正版本）。"), hits[i].fixed[0] ? hits[i].fixed : _("廠商修正版"));
			er_evid(f, _("%s；CVSS %.1f；信心 %d%%"), hits[i].version, hits[i].cvss, hits[i].conf);
		}
	}
	if (!n) er_pass(R);
	free(d);
	return 0;
}

/* ---------------------------------------------------------------- 模組表與分級 */
typedef struct { const char *key; int level, def; int (*fn)(ExtCtx *, const ExtTarget *, const ExtRun *, ExtHost *, ExtResult *); } ModDef;
const char *const ext_mod_key[EM_N] = { "ports", "tls", "http", "files", "dns", "axfr", "cve", "ssh" };
static ModDef mods[EM_MAX] = {
	{ "ports", EL_L0, 1, ext_mod_ports }, { "tls", EL_L0, 1, ext_mod_tls }, { "http", EL_L0, 1, ext_mod_http }, { "files", EL_L0, 1, ext_mod_files },
	{ "dns", EL_L0, 1, ext_mod_dns }, { "axfr", EL_L0, 0, ext_mod_axfr }, { "cve", EL_L0, 1, ext_mod_cve }, { "ssh", EL_L0, 0, ext_mod_ssh },
};
static int nmods = EM_N;
int ext_mod_count(void) { return nmods; }
int ext_mod_level(int m) { return m >= 0 && m < nmods ? mods[m].level : EL_L1; }
int ext_mod_default(int m) { return m >= 0 && m < nmods ? mods[m].def : 0; }
const char *ext_mod_title(int m)
{
	static const char *const t[EM_N] = { N_("Port 掃描"), N_("TLS／憑證"), N_("HTTP 標頭與 Cookie"), N_("敏感檔案"), N_("DNS 與郵件驗證"), N_("DNS 區域傳輸"), N_("已知 CVE（依版本）"), N_("主機檢查（SSH 唯讀）") };
	return m >= 0 && m < EM_N ? _(t[m]) : m >= 0 && m < nmods ? mods[m].key : "";
}
const char *ext_mod_desc(int m)
{
	static const char *const t[EM_N] = {
		N_("TCP 連線常見埠，看哪些服務對外開放；只讀服務主動送出的 banner。"),
		N_("舊協定（SSLv3／TLS 1.0／1.1）、弱加密套件、憑證有效期、名稱、鏈、自簽、簽章。"),
		N_("安全標頭、版本洩漏、Cookie 旗標、HTTP→HTTPS 轉址、CORS。"),
		N_("對一份短清單發 GET（.git、.env、備份檔、phpinfo、目錄列表…），只看狀態與特徵，不存內容。"),
		N_("SPF、DMARC、常見 DKIM selector、CAA、DNSSEC、懸空 CNAME。"),
		N_("對範圍內網域自己的授權名稱伺服器試區域傳輸（低風險唯讀；預設關閉）。"),
		N_("把服務 banner 的版本對到已公開 CVE（僅依版本，可能誤報）。"),
		N_("用你提供的 SSH 金鑰登入，只執行寫死的唯讀指令白名單（套件、設定、防火牆、監聽埠…）。") };
	return m >= 0 && m < EM_N ? _(t[m]) : "";
}
static int (*test_fn)(ExtCtx *, const ExtTarget *, const ExtRun *, ExtHost *, ExtResult *);
int ext_mod_register_test(const char *key, int level, int (*fn)(ExtCtx *, const ExtTarget *, const struct ExtRun_ *, struct ExtHost_ *, ExtResult *))
{
	if (nmods >= EM_MAX) return -1;
	mods[nmods].key = key; mods[nmods].level = level; mods[nmods].def = 0; mods[nmods].fn = fn;
	test_fn = fn;
	return nmods++;
}
void ext_mod_unregister_test(void) { nmods = EM_N; test_fn = NULL; }
unsigned ext_mod_preset(const char *n)
{
	if (!strcmp(n, "quick")) return 1u << EM_PORTS | 1u << EM_TLS | 1u << EM_HTTP;
	if (!strcmp(n, "full") || !strcmp(n, "default")) return 1u << EM_PORTS | 1u << EM_TLS | 1u << EM_HTTP | 1u << EM_FILES | 1u << EM_DNS | 1u << EM_CVE;
	if (!strcmp(n, "host")) return 1u << EM_PORTS | 1u << EM_TLS | 1u << EM_HTTP | 1u << EM_FILES | 1u << EM_DNS | 1u << EM_CVE | 1u << EM_SSH;
	return 0;
}
int ext_mod_parse(const char *list, unsigned *mask, char *err, size_t en)
{
	*mask = 0;
	char b[200];
	ns_cpy(b, sizeof b, list);
	char *sv = NULL;
	for (char *tok = strtok_r(b, ", ", &sv); tok; tok = strtok_r(NULL, ", ", &sv)) {
		unsigned p = ext_mod_preset(tok);
		if (p) { *mask |= p; continue; }
		int k = -1;
		for (int i = 0; i < nmods; i++) if (!strcmp(mods[i].key, tok)) k = i;
		if (k < 0) { if (err) snprintf(err, en, _("不認得的模組「%s」（可用：ports tls http files dns axfr cve ssh；組合：quick full host）"), tok); return -1; }
		*mask |= 1u << k;
	}
	if (!*mask) { if (err) snprintf(err, en, "%s", _("沒有選任何模組")); return -1; }
	return 0;
}
int ext_profile_load(const char *path, ExtRun *r, int *rate, int *conc, char *err, size_t en)
{
	size_t n;
	char *t = ns_read_file(path, &n);
	if (!t) { snprintf(err, en, _("讀不到設定檔：%s"), path); return -1; }
	int ln = 0, rc = 0;
	for (char *line = strtok(t, "\n"); line && !rc; line = strtok(NULL, "\n")) {
		ln++;
		char *h = strchr(line, '#');
		if (h) *h = 0;
		ns_trim(line);
		if (!*line) continue;
		char *eq = strchr(line, '=');
		if (!eq) { snprintf(err, en, _("%s 第 %d 行看不懂（要寫 鍵=值）"), path, ln); rc = -1; break; }
		*eq = 0;
		char *k = line, *v = eq + 1;
		ns_trim(k); ns_trim(v);
		char m[200];
		if (!strcmp(k, "modules")) { if (ext_mod_parse(v, &r->mods, m, sizeof m)) { snprintf(err, en, "%s：%s", k, m); rc = -1; } }
		else if (!strcmp(k, "rate")) { if (ext_settings_check("rate", v, m, sizeof m)) { snprintf(err, en, "%s", m); rc = -1; } else *rate = atoi(v); }
		else if (!strcmp(k, "conc")) { if (ext_settings_check("conc", v, m, sizeof m)) { snprintf(err, en, "%s", m); rc = -1; } else *conc = atoi(v); }
		else if (!strcmp(k, "ports")) ns_cpy(r->ports, sizeof r->ports, v);
		else { snprintf(err, en, _("%s 第 %d 行：不認得的設定「%s」"), path, ln, k); rc = -1; }
	}
	free(t);
	return rc;
}

/* ---------------------------------------------------------------- 執行 */
void ext_src_addrs(char *out, size_t n)
{
	NsIface ifs[8];
	int k = ns_ifaces(ifs, 8);
	out[0] = 0;
	for (int i = 0; i < k; i++) { char b[40]; snprintf(b, sizeof b, "%s%s", i ? ", " : "", ifs[i].ip); if (strlen(out) + strlen(b) < n) strcat(out, b); }
	if (!out[0]) snprintf(out, n, "%s", _("（無法判斷；經過 NAT 時，對方看到的是你的對外位址）"));
}
int ext_run(ExtCtx *c, const ExtTarget *tg, int nt, const ExtRun *run, ExtResult *R, void (*progress)(void *, const char *, int, int), void *pu)
{
	R->t0 = time(NULL);
	R->rate = c->rate; R->conc = c->conc;
	ns_cpy(R->customer, sizeof R->customer, c->scope->customer); ns_cpy(R->auth_by, sizeof R->auth_by, c->scope->auth_by);
	ns_cpy(R->auth_date, sizeof R->auth_date, c->scope->auth_date); ns_cpy(R->scope_hash, sizeof R->scope_hash, c->scope->hash);
	R->modules[0] = 0;
	for (int i = 0; i < nmods; i++) if (run->mods & (1u << i)) { if (R->modules[0]) strcat(R->modules, ","); strncat(R->modules, mods[i].key, sizeof R->modules - strlen(R->modules) - 1); }
	ext_src_addrs(R->src_addr, sizeof R->src_addr);
	ns_cpy(c->ssh_accept_fp, sizeof c->ssh_accept_fp, run->ssh_accept_fp);
	for (int ti = 0; ti < nt && !ext_stopped(c); ti++) {
		const ExtTarget *t = &tg[ti];
		if (R->ntarget < EXT_MAXTGT) ns_cpy(R->target[R->ntarget++], 256, t->host);
		char why[300];
		if (progress) progress(pu, t->host, ti, nt);
		/* 這台主機的 SSH 登入資訊：範圍檔的 ssh = 行優先；否則用 run 的範本（只有使用者與金鑰，主機空白） */
		ExtRun lr = *run;
		lr.has_ssh = 0;
		for (int i = 0; i < c->scope->nssh; i++) if (!strcmp(c->scope->ssh[i].host, t->host)) { lr.ssh = c->scope->ssh[i]; lr.has_ssh = 1; }
		if (!lr.has_ssh && run->has_ssh && !run->ssh.host[0]) { lr.ssh = run->ssh; ns_cpy(lr.ssh.host, sizeof lr.ssh.host, t->host); lr.has_ssh = 1; }
		if (lr.has_ssh && strcmp(lr.ssh.host, t->host)) lr.has_ssh = 0;
		/* 1. 授權資料、範圍、確認；2. 控制權驗證（私有／loopback 免）。驗證之外一個封包都不送 */
		if (!ext_target_ok(c, t, why, sizeof why)) {
			if (!c->authorized || ext_auth_check(c->scope, ext_now(c), why, sizeof why) || !ext_scope_has(c->scope, t->host)) {
				er_note(R, _("%s：拒絕（%s）"), t->host, c->authorized && !ext_scope_has(c->scope, t->host) ? _("不在範圍檔內") : why);
				R->denied++;
				continue;
			}
			unsigned vm = run->ver_methods ? run->ver_methods : (1u << EV_FILE) | (1u << EV_DNS);
			char vw[400];
			if (!ext_verify(c, t, vm, lr.has_ssh ? &lr.ssh : NULL, vw, sizeof vw)) { er_note(R, _("%s：控制權驗證失敗，沒有進行任何檢測（%s）"), t->host, vw); R->denied++; continue; }
		}
		int seen = 0;
		for (int i = 0; i < ti; i++) if (!strcmp(tg[i].host, t->host)) seen = 1;
		ExtHost *h = calloc(1, sizeof *h);
		if (!h) break;
		h->nips = ext_resolve(c, t->host, h->ips, 8);
		if (!h->nips) er_note(R, _("%s：解析不到位址（或只解析到不在範圍內的私有位址），只做不需連線的檢查"), t->host);
		for (int m = 0; m < nmods && !ext_stopped(c); m++) {
			if (!(run->mods & (1u << m))) continue;
			if (seen && (m == EM_DNS || m == EM_AXFR || m == EM_SSH)) continue;       /* 主機層級的檢查，同一台只做一次 */
			if (progress) progress(pu, ext_mod_title(m), ti, nt);
			char gw[300];
			if (!ext_gate_level(c, t->host, mods[m].level, gw, sizeof gw)) { er_note(R, _("%s：模組「%s」被拒絕（%s）"), t->host, mods[m].key, gw); R->denied++; continue; }
			ext_mod_begin(c, mods[m].key);
			long cc = c->n_conn, dd = c->n_dns;
			if (mods[m].fn) mods[m].fn(c, t, &lr, h, R);
			if (R->nmstat < 16) snprintf(R->mod_stat[R->nmstat++], sizeof R->mod_stat[0], _("%s：連線 %ld、DNS 查詢 %ld"), mods[m].key, c->n_conn - cc, c->n_dns - dd);
		}
		free(h);
	}
	R->interrupted = ext_stopped(c);
	R->t1 = time(NULL);
	R->n_conn = c->n_conn; R->n_dns = c->n_dns; R->n_http = c->n_http;
	/* 驗證方式摘要（稽核用） */
	for (int i = 0; i < R->ntarget; i++) {
		int mth = 0;
		ExtTarget tt;
		memset(&tt, 0, sizeof tt);
		ns_cpy(tt.host, sizeof tt.host, R->target[i]);
		const char *mn = "none";
		if (ext_verified(c, R->target[i], &mth)) mn = mth == EV_FILE ? "file" : mth == EV_DNS ? "dns" : "ssh";
		else if (ext_scope_has(c->scope, R->target[i]) && ext_target_is_local(c, &tt)) mn = "exempt-local";
		char b[300];
		snprintf(b, sizeof b, "%s%s:%s", R->verif[0] ? "," : "", R->target[i], mn);
		strncat(R->verif, b, sizeof R->verif - strlen(R->verif) - 1);
	}
	/* 同一台主機的多個目標（不同埠）會重複的發現項目只留一個 */
	{ int k = 0; for (int i = 0; i < R->n; i++) { int dup = 0; for (int j = 0; j < k; j++) if (!strcmp(R->f[j].id, R->f[i].id) && !strcmp(R->f[j].endpoint, R->f[i].endpoint)) dup = 1; if (dup) { R->counts[CLAMP_(R->f[i].sev, 1, 5)]--; continue; } R->f[k++] = R->f[i]; } R->n = k; }
	er_sort(R);
	return 0;
}
