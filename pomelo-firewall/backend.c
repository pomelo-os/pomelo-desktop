/* SPDX-License-Identifier: GPL-3.0-or-later */
/* backend.c — 與系統的 iptables 互動：讀取快照、備份、寫回（iptables-restore --noflush -c）、同步到系統的規則檔
 * 全部用 argv 陣列執行，不經過 shell；需要 root（helper 以 pkexec 執行）。 */
#include "fw.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *var_dir(void) { const char *e = getenv("POMELO_FW_VAR"); return e && *e ? e : "/var/lib/pomelo-firewall"; }
int fw_backup_dir(char *out, size_t n) { snprintf(out, n, "%s/backups", var_dir()); return fw_mkdir_p(out, 0755); }

static int have_cmd(const char *c)
{
	static const char *const dirs[] = { "/usr/sbin", "/sbin", "/usr/bin", "/bin" };
	char p[128];
	for (size_t i = 0; i < LEN_(dirs); i++) { snprintf(p, sizeof p, "%s/%s", dirs[i], c); if (access(p, X_OK) == 0) return 1; }
	return 0;
}
static int has_rules(const char *tool)
{
	if (!have_cmd(tool)) return 0;
	char *o = NULL;
	char *av[] = { (char *)tool, NULL };
	int rc = fw_run(av, NULL, &o, 4 << 20, 10);
	int r = 0;
	if (rc == 0 && o) for (const char *p = o; (p = strstr(p, "\n-A ")) != NULL; p += 4) { r = 1; break; }
	free(o);
	return r;
}
void fw_env_detect(FwEnv *e)
{
	memset(e, 0, sizeof *e);
	e->have_ipt = have_cmd("iptables-save");
	e->have_ip6t = have_cmd("ip6tables-save");
	e->have_ipset = have_cmd("ipset");
	char *o = NULL;
	char *av[] = { "iptables", "-V", NULL };
	if (fw_run(av, NULL, &o, 1000, 5) == 0 && o) {
		fw_cpy(e->version, sizeof e->version, o);
		char *nl = strchr(e->version, '\n'); if (nl) *nl = 0;
		e->nft_backend = strstr(o, "nf_tables") != NULL;
		e->legacy_backend = strstr(o, "legacy") != NULL;
	}
	free(o);
	if (e->nft_backend) e->mixed = has_rules("iptables-legacy-save");
	else if (e->legacy_backend) e->mixed = has_rules("iptables-nft-save");
	Sb s; sb_init(&s);
	if (access("/etc/ufw/ufw.conf", R_OK) == 0) { size_t l; char *t = fw_slurp("/etc/ufw/ufw.conf", 4096, &l); if (t && strstr(t, "ENABLED=yes")) sb_add(&s, "ufw "); free(t); }
	if (access("/run/firewalld.pid", F_OK) == 0) sb_add(&s, "firewalld ");
	if (s.p) { s.p[s.n ? s.n - 1 : 0] = 0; fw_cpy(e->others, sizeof e->others, s.p); }
	sb_free(&s);
	if (access("/etc/iptables/rules.v4", F_OK) == 0 || have_cmd("netfilter-persistent")) { e->persist_kind = 1; fw_cpy(e->persist4, sizeof e->persist4, "/etc/iptables/rules.v4"); fw_cpy(e->persist6, sizeof e->persist6, "/etc/iptables/rules.v6"); fw_cpy(e->persist, sizeof e->persist, "iptables-persistent／netfilter-persistent"); }
	else if (access("/usr/lib/systemd/system/iptables.service", F_OK) == 0 || access("/etc/sysconfig/iptables", F_OK) == 0) { e->persist_kind = 2; fw_cpy(e->persist4, sizeof e->persist4, "/etc/sysconfig/iptables"); fw_cpy(e->persist6, sizeof e->persist6, "/etc/sysconfig/ip6tables"); fw_cpy(e->persist, sizeof e->persist, "iptables-services"); }
}
int fw_snap_owners(const FwSnap *s, char *out, size_t n)
{
	char buf[200] = "";
	int cnt = 0;
	for (int i = 0; i < s->nc; i++) {
		const char *w = fw_chain_owner(s->c[i].name);
		if (!w || !strcmp(w, "Pomelo 防護") || strstr(buf, w)) continue;
		if (strlen(buf) + strlen(w) + 3 < sizeof buf) { if (buf[0]) strcat(buf, "、"); strcat(buf, w); cnt++; }
	}
	fw_cpy(out, n, buf);
	return cnt;
}
/* 全新的系統（例如 Debian 13 預設沒有防火牆）iptables-save 是空的：建立 filter 表的內建鏈（INPUT／FORWARD／OUTPUT，預設政策 ACCEPT，
 * 不含任何規則，行為完全不變），這樣才有鏈可以編輯。用建立再刪除一條暫時的鏈來觸發。 */
void fw_ensure_filter(void)
{
	for (int v6 = 0; v6 < 2; v6++) {
		char *sv[] = { v6 ? "ip6tables-save" : "iptables-save", NULL };
		char *o = NULL;
		int rc = fw_run(sv, NULL, &o, 4 << 20, 10);
		int has = rc == 0 && o && strstr(o, "*filter");
		free(o);
		if (rc != 0 || has) continue;
		char *n[] = { v6 ? "ip6tables" : "iptables", "-N", "POMELO_INIT_TMP", NULL };
		char *x[] = { v6 ? "ip6tables" : "iptables", "-X", "POMELO_INIT_TMP", NULL };
		char *e = NULL;
		fw_run(n, NULL, &e, 1000, 10); free(e); e = NULL;
		fw_run(x, NULL, &e, 1000, 10); free(e);
	}
}
int fw_read_snapshot(FwSnap *s)
{
	fw_ensure_filter();
	memset(s, 0, sizeof *s);
	char *o4 = NULL, *o6 = NULL;
	char *a4[] = { "iptables-save", "-c", NULL }, *a6[] = { "ip6tables-save", "-c", NULL };
	int r4 = fw_run(a4, NULL, &o4, 64 << 20, 20);
	int r6 = fw_run(a6, NULL, &o6, 64 << 20, 20);
	if (r4 != 0 && r6 != 0) { free(o4); free(o6); return -1; }
	if (r4 == 0) { fw_snap_parse(s, o4, 0); s->raw4 = o4; } else free(o4);
	if (r6 == 0) { fw_snap_parse(s, o6, 1); s->raw6 = o6; } else free(o6);
	return 0;
}

/* ------------------------------------------------------------ 備份 */
int fw_backup_make(const char *why, char *name, size_t n)
{
	char d[300];
	if (fw_backup_dir(d, sizeof d)) return -1;
	struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
	struct tm tm; localtime_r(&ts.tv_sec, &tm);
	char nm[48];
	snprintf(nm, sizeof nm, "%04d%02d%02d-%02d%02d%02d-%03ld", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000);
	char *o4 = NULL, *o6 = NULL;
	char *a4[] = { "iptables-save", "-c", NULL }, *a6[] = { "ip6tables-save", "-c", NULL };
	int r4 = fw_run(a4, NULL, &o4, 64 << 20, 20), r6 = fw_run(a6, NULL, &o6, 64 << 20, 20);
	char p[400];
	int rc = -1;
	if (r4 == 0 && o4) { snprintf(p, sizeof p, "%s/%s.v4", d, nm); rc = fw_atomic_write(p, o4, strlen(o4), 0600); }
	if (r6 == 0 && o6) { snprintf(p, sizeof p, "%s/%s.v6", d, nm); if (fw_atomic_write(p, o6, strlen(o6), 0600) == 0 && rc != 0) rc = 0; }
	free(o4); free(o6);
	if (rc) return -1;
	char meta[300]; 
	snprintf(meta, sizeof meta, "%s\n", why ? why : "");
	for (char *c = meta; *c; c++) if ((unsigned char)*c < 0x20 && *c != '\n') *c = ' ';
	snprintf(p, sizeof p, "%s/%s.meta", d, nm);
	fw_atomic_write(p, meta, strlen(meta), 0600);
	if (name) fw_cpy(name, n, nm);
	fw_backup_prune(30);
	return 0;
}
static int cmp_str(const void *a, const void *b) { return strcmp((const char *)b, (const char *)a); }
int fw_backup_list(char names[][48], long *when, int max)
{
	char d[300];
	if (fw_backup_dir(d, sizeof d)) return 0;
	DIR *dir = opendir(d);
	if (!dir) return 0;
	int n = 0;
	struct dirent *de;
	while ((de = readdir(dir)) && n < max) {
		size_t l = strlen(de->d_name);
		if (l < 5 || strcmp(de->d_name + l - 5, ".meta") || l - 5 >= 48) continue;
		memcpy(names[n], de->d_name, l - 5); names[n][l - 5] = 0;
		n++;
	}
	closedir(dir);
	qsort(names, (size_t)n, 48, cmp_str);
	if (when) for (int i = 0; i < n; i++) {
		struct tm tm = { 0 }; int ms;
		if (sscanf(names[i], "%4d%2d%2d-%2d%2d%2d-%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec, &ms) == 7) { tm.tm_year -= 1900; tm.tm_mon--; tm.tm_isdst = -1; when[i] = (long)mktime(&tm); } else when[i] = 0;
	}
	return n;
}
int fw_backup_prune(int keep)
{
	char names[200][48], d[300];
	int n = fw_backup_list(names, NULL, 200);
	if (fw_backup_dir(d, sizeof d)) return -1;
	for (int i = keep; i < n; i++) {
		const char *ext[] = { "v4", "v6", "meta" };
		for (int k = 0; k < 3; k++) { char p[400]; snprintf(p, sizeof p, "%s/%s.%s", d, names[i], ext[k]); unlink(p); }
	}
	return 0;
}
/* nft 後端的交易遇到別的程式同時在改規則時會回「Resource temporarily unavailable」：稍等再試（最多 6 次），不要直接失敗 */
static int run_restore(char *const av[], const char *text, char **o)
{
	int r = -1;
	for (int i = 0; i < 6; i++) {
		free(*o); *o = NULL;
		r = fw_run(av, text, o, 4000, 60);
		if (r == 0 || !*o || (!strstr(*o, "temporarily unavailable") && !strstr(*o, "try again") && !strstr(*o, "Try again"))) break;
		usleep(200000);
	}
	return r;
}
static int valid_backup_name(const char *n)
{
	if (strlen(n) != 19) return 0;
	for (int i = 0; i < 19; i++) { if (i == 8 || i == 15) { if (n[i] != '-') return 0; } else if (n[i] < '0' || n[i] > '9') return 0; }
	return 1;
}
int fw_restore_backup(const char *name)
{
	if (!valid_backup_name(name)) return -1;
	char d[300], p[400];
	if (fw_backup_dir(d, sizeof d)) return -1;
	int rc = -1;
	const char *ext[] = { "v4", "v6" }, *tool[] = { "iptables-restore", "ip6tables-restore" };
	for (int f = 0; f < 2; f++) {
		snprintf(p, sizeof p, "%s/%s.%s", d, name, ext[f]);
		char *t = fw_slurp(p, 64 << 20, NULL);
		if (!t) continue;
		char *av[] = { (char *)tool[f], "-c", NULL };
		char *o = NULL;
		int r = run_restore(av, t, &o);
		free(o); free(t);
		if (r == 0) { if (rc < 0) rc = 0; } else rc = 1;
	}
	return rc;
}
int fw_apply_edits(const FwEditSet *es, char *err, size_t en)
{
	FwSnap cur;
	if (fw_read_snapshot(&cur)) { snprintf(err, en, "%s", _("無法讀取目前的 iptables 規則")); return -1; }
	for (int i = 0; i < es->n; i++) {
		FwChain *c = fw_snap_chain(&cur, es->e[i].v6, es->e[i].table, es->e[i].chain);
		if (!c || c->hash != es->e[i].base_hash) { snprintf(err, en, "%s %s/%s %s", _("規則在你編輯期間被其他程式改動了："), es->e[i].table, es->e[i].chain, _("請重新載入後再編輯（為了避免蓋掉別人的修改，沒有寫入任何東西）")); fw_snap_free(&cur); return 2; }
	}
	fw_snap_free(&cur);
	char name[48];
	if (fw_backup_make("寫回前自動備份", name, sizeof name)) { snprintf(err, en, "%s", _("無法建立備份，已取消寫回")); return -1; }
	for (int v6 = 0; v6 < 2; v6++) {
		Sb t; sb_init(&t);
		if (fw_edit_restore_text(es, v6, &t)) {
			char *av[] = { v6 ? "ip6tables-restore" : "iptables-restore", "--noflush", "-c", NULL };
			char *o = NULL;
			int r = run_restore(av, t.p, &o);
			if (r != 0) {
				snprintf(err, en, "%s：%.200s", _("寫回失敗，已自動還原到寫回前的備份"), o ? o : "");
				fw_restore_backup(name);
				free(o); sb_free(&t);
				return 1;
			}
			free(o);
		}
		sb_free(&t);
	}
	return 0;
}
static int copy_backup(const char *src, const char *tag)
{
	char d[300], dst[420];
	if (access(src, R_OK)) return 0;
	if (fw_backup_dir(d, sizeof d)) return -1;
	struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
	snprintf(dst, sizeof dst, "%s/persist-%s-%ld", d, tag, (long)ts.tv_sec);
	char *t = fw_slurp(src, 64 << 20, NULL);
	if (!t) return -1;
	int r = fw_atomic_write(dst, t, strlen(t), 0600);
	free(t);
	return r;
}
int fw_save_persist(char *msg, size_t n)
{
	FwEnv e; fw_env_detect(&e);
	if (!e.persist_kind) { snprintf(msg, n, "%s", _("系統沒有偵測到規則持久化機制（iptables-persistent／iptables-services）")); return 1; }
	FwSnap s;
	if (fw_read_snapshot(&s)) { snprintf(msg, n, "%s", _("無法讀取規則")); return -1; }
	char own[200];
	if (fw_snap_owners(&s, own, sizeof own) || e.others[0]) {
		snprintf(msg, n, "%s（%s %s）。%s", _("為了避免把其他程式管理的規則存進檔案、造成重開機後衝突，沒有同步存檔"), own, e.others, _("請用那些程式自己的方式保存。"));
		fw_snap_free(&s);
		return 3;
	}
	fw_snap_free(&s);
	const char *files[2] = { e.persist4, e.persist6 };
	char *tools[2][3] = { { "iptables-save", NULL, NULL }, { "ip6tables-save", NULL, NULL } };
	for (int f = 0; f < 2; f++) {
		char *o = NULL;
		if (fw_run(tools[f], NULL, &o, 64 << 20, 20) != 0) { free(o); continue; }
		char d[300]; snprintf(d, sizeof d, "%s", files[f]);
		char *sl = strrchr(d, '/'); if (sl) { *sl = 0; fw_mkdir_p(d, 0755); }
		struct stat st; int mode = 0640;
		if (stat(files[f], &st) == 0) mode = st.st_mode & 0777;
		copy_backup(files[f], f ? "v6" : "v4");
		if (fw_atomic_write(files[f], o, strlen(o), mode)) { snprintf(msg, n, "%s %s", _("無法寫入"), files[f]); free(o); return -1; }
		free(o);
	}
	snprintf(msg, n, "%s %s / %s（%s）%s", _("已同步存到"), e.persist4, e.persist6, e.persist, e.persist_kind == 2 ? _("；請確認 iptables 與 ip6tables 服務已啟用（systemctl enable iptables ip6tables）") : "");
	return 0;
}
