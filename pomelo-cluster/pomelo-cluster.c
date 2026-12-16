/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-cluster — Pomelo 容器叢集：用點選的方式建好、管好一個 Kubernetes 叢集（引擎是 k3s）
 *
 * 給「想玩 k8s 但不會架」的人：四步精靈（要幾台 → 體檢與建議 → 確認 → 建立），之後是儀表板（總覽、節點、Pod、
 * 工作負載、服務、儲存、事件）、套用 YAML、匯入別人的叢集（kubeconfig）。詳見 docs/容器叢集.md。
 *
 * 用法：pomelo-cluster [--cluster 名稱] [nodes|pods|probe 主機 帳號]   沒有參數開視窗
 *       --askpass：ssh 要密碼時叫的（內部用）
 * 測試：POMELO_CLUSTER_SSH、POMELO_CLUSTER_KUBECTL、POMELO_CLUSTER_K3S、POMELO_CLUSTER_DATA（見各 .c 開頭） */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <pthread.h>
#include <stdarg.h>
#include <locale.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/utsname.h>
#include <math.h>
#include <X11/Xlib.h>
#include <cairo/cairo.h>
#include <dirent.h>
#include <ftw.h>
#include <sys/stat.h>
#include "pomelo.h"
#include "pomelo-settings.h"
#include "pomelo-widgets.h"
#include "pomelo-check.h"

#define LEN(a) (sizeof(a) / sizeof((a)[0]))
#define MAXN 16
enum { R_SERVER, R_CLIENT, R_NFS, R_REDIS, R_DB, R_REGISTRY, R_NROLE };

typedef struct {
	char host[128], user[48], pw[128];   /* 密碼只在記憶體裡 */
	int port, local;                     /* local：這台電腦（pkexec） */
	/* 體檢 */
	int probed, ok;                      /* ok：0 未測、1 正常、2 有提醒、3 不行 */
	char err[200];
	char arch[16], os[80], os_id[24], hostname[64], ip[48], disk_dev[32], virt_name[24], dbs[80], pkg[8];
	int cpu, mem_mb, swap_mb, disk_gb, disk_free_gb, ssd, nic_mbps, virt, time_sync;
	int has_docker, has_k3s, selinux, firewalld, ufw;
	char busy[64];
	/* 角色 */
	int roles[R_NROLE], sugg[R_NROLE];
	char reason[300];
} Node;

typedef struct {
	char name[64];
	int mode;              /* 0 單機、1 多台、2 匯入 */
	Node n[MAXN];
	int nn;
	char kubeconfig[600];
	char token[160];
	char version[40];
	long created;
	int db_kind;           /* 0 PostgreSQL、1 MariaDB、2 MongoDB */
	char git_url[300], git_branch[64], git_path[120], git_commit[16], git_msg[200];   /* GitOps */
	int git_auto;
	long git_time;
} Cluster;

static cairo_surface_t *icon(int size);

#include "json.c"
#include "ssh.c"
#include "probe.c"
#include "advise.c"
#include "deploy.c"
#include "kube.c"
#include "services.c"
#include "ops.c"
#include "access.c"
#include "topology.c"

/* ------------------------------------------------------------------ */
/* 圖示：六角形的節點連成一圈                                               */
/* ------------------------------------------------------------------ */
static cairo_surface_t *icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, 128);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.26, 0.47, 0.96);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.13, 0.27, 0.70);
	pm_rrect(cr, 8, 8, 112, 112, 28, 28);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	/* 七個六角形：中間一個大的、周圍六個小的，用線連起來 */
	double cx = 64, cy = 64, R = 36;
	cairo_set_line_width(cr, 3);
	cairo_set_source_rgba(cr, 1, 1, 1, 0.55);
	for (int i = 0; i < 6; i++) {
		double a = i * M_PI / 3 - M_PI / 2;
		cairo_move_to(cr, cx, cy);
		cairo_line_to(cr, cx + R * cos(a), cy + R * sin(a));
	}
	cairo_stroke(cr);
	for (int i = 0; i < 7; i++) {
		double a = i * M_PI / 3 - M_PI / 2, x = i < 6 ? cx + R * cos(a) : cx, y = i < 6 ? cy + R * sin(a) : cy, r = i < 6 ? 11 : 16;
		for (int k = 0; k < 6; k++) {
			double b = k * M_PI / 3;
			if (k == 0) cairo_move_to(cr, x + r * cos(b), y + r * sin(b)); else cairo_line_to(cr, x + r * cos(b), y + r * sin(b));
		}
		cairo_close_path(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_fill_preserve(cr);
		cairo_set_source_rgba(cr, 0.1, 0.2, 0.5, 0.6);
		cairo_set_line_width(cr, 2);
		cairo_stroke(cr);
	}
	cairo_destroy(cr);
	return s;
}

/* ------------------------------------------------------------------ */
/* 叢集清單（clusters.json）                                               */
/* ------------------------------------------------------------------ */
static Cluster clusters[16];
static int ncl, cur = -1;   /* cur：現在看的叢集 */

static void clusters_path(char *out, size_t n) { snprintf(out, n, "%s/clusters.json", cluster_data_dir()); }

static void clusters_save(void)
{
	Buf b = { 0 };
	buf_str(&b, "[");
	for (int i = 0; i < ncl; i++) {
		const Cluster *c = &clusters[i];
		if (i) buf_str(&b, ",");
		buf_str(&b, "{\"name\":"); buf_quote(&b, c->name);
		buf_printf(&b, ",\"mode\":%d,\"created\":%ld,\"kubeconfig\":", c->mode, c->created); buf_quote(&b, c->kubeconfig);
		buf_str(&b, ",\"version\":"); buf_quote(&b, c->version);
		buf_str(&b, ",\"token\":"); buf_quote(&b, c->token);
		buf_printf(&b, ",\"db_kind\":%d", c->db_kind);
		buf_str(&b, ",\"git_url\":"); buf_quote(&b, c->git_url);
		buf_str(&b, ",\"git_branch\":"); buf_quote(&b, c->git_branch);
		buf_str(&b, ",\"git_path\":"); buf_quote(&b, c->git_path);
		buf_str(&b, ",\"git_commit\":"); buf_quote(&b, c->git_commit);
		buf_str(&b, ",\"git_msg\":"); buf_quote(&b, c->git_msg);
		buf_printf(&b, ",\"git_auto\":%d,\"git_time\":%ld", c->git_auto, c->git_time);
		buf_str(&b, ",\"nodes\":[");
		for (int k = 0; k < c->nn; k++) {
			const Node *n = &c->n[k];
			if (k) buf_str(&b, ",");
			buf_str(&b, "{\"host\":"); buf_quote(&b, n->host);
			buf_str(&b, ",\"user\":"); buf_quote(&b, n->user);
			buf_printf(&b, ",\"port\":%d,\"local\":%d,\"ip\":", n->port, n->local); buf_quote(&b, n->ip);
			buf_str(&b, ",\"hostname\":"); buf_quote(&b, n->hostname);
			buf_str(&b, ",\"arch\":"); buf_quote(&b, n->arch);
			buf_str(&b, ",\"roles\":[");
			for (int r = 0; r < R_NROLE; r++) buf_printf(&b, "%s%d", r ? "," : "", n->roles[r]);
			buf_str(&b, "]}");
		}
		buf_str(&b, "]}");
	}
	buf_str(&b, "]\n");
	char path[700];
	clusters_path(path, sizeof path);
	FILE *f = fopen(path, "w");
	if (f) { chmod(path, 0600); fputs(b.s ? b.s : "[]", f); fclose(f); }
	free(b.s);
}

static void cluster_save(const Cluster *c) { (void)c; clusters_save(); }

static void clusters_load(void)
{
	char path[700], *txt;
	clusters_path(path, sizeof path);
	FILE *f = fopen(path, "r");
	if (!f) return;
	fseek(f, 0, SEEK_END);
	long k = ftell(f);
	fseek(f, 0, SEEK_SET);
	txt = malloc(k + 1);
	if (!txt) { fclose(f); return; }
	size_t got = fread(txt, 1, k, f);
	txt[got] = 0;
	fclose(f);
	Js *j = js_parse(txt);
	free(txt);
	ncl = 0;
	for (Js *it = j && j->type == JS_ARR ? j->kids : NULL; it && ncl < 16; it = it->next) {
		Cluster *c = &clusters[ncl];
		memset(c, 0, sizeof *c);
		snprintf(c->name, sizeof c->name, "%s", js_str(js_get(it, "name"), "?"));
		c->mode = (int)js_num(js_get(it, "mode"), 1);
		c->created = (long)js_num(js_get(it, "created"), 0);
		snprintf(c->kubeconfig, sizeof c->kubeconfig, "%s", js_str(js_get(it, "kubeconfig"), ""));
		snprintf(c->version, sizeof c->version, "%s", js_str(js_get(it, "version"), ""));
		snprintf(c->token, sizeof c->token, "%s", js_str(js_get(it, "token"), ""));
		c->db_kind = (int)js_num(js_get(it, "db_kind"), 0);
		snprintf(c->git_url, sizeof c->git_url, "%s", js_str(js_get(it, "git_url"), ""));
		snprintf(c->git_branch, sizeof c->git_branch, "%s", js_str(js_get(it, "git_branch"), ""));
		snprintf(c->git_path, sizeof c->git_path, "%s", js_str(js_get(it, "git_path"), ""));
		snprintf(c->git_commit, sizeof c->git_commit, "%s", js_str(js_get(it, "git_commit"), ""));
		snprintf(c->git_msg, sizeof c->git_msg, "%s", js_str(js_get(it, "git_msg"), ""));
		c->git_auto = (int)js_num(js_get(it, "git_auto"), 0);
		c->git_time = (long)js_num(js_get(it, "git_time"), 0);
		Js *nodes = js_get(it, "nodes");
		for (Js *nd = nodes ? nodes->kids : NULL; nd && c->nn < MAXN; nd = nd->next) {
			Node *n = &c->n[c->nn];
			memset(n, 0, sizeof *n);
			snprintf(n->host, sizeof n->host, "%s", js_str(js_get(nd, "host"), ""));
			snprintf(n->user, sizeof n->user, "%s", js_str(js_get(nd, "user"), ""));
			n->port = (int)js_num(js_get(nd, "port"), 22);
			n->local = (int)js_num(js_get(nd, "local"), 0);
			snprintf(n->ip, sizeof n->ip, "%s", js_str(js_get(nd, "ip"), ""));
			snprintf(n->hostname, sizeof n->hostname, "%s", js_str(js_get(nd, "hostname"), ""));
			snprintf(n->arch, sizeof n->arch, "%s", js_str(js_get(nd, "arch"), ""));
			Js *roles = js_get(nd, "roles");
			int r = 0;
			for (Js *v = roles ? roles->kids : NULL; v && r < R_NROLE; v = v->next) n->roles[r++] = (int)js_num(v, 0);
			c->nn++;
		}
		ncl++;
	}
	js_free(j);
}

/* ------------------------------------------------------------------ */
/* 畫面狀態                                                              */
/* ------------------------------------------------------------------ */
enum { P_HOME, P_WIZ, P_DASH, P_NODES, P_PODS, P_POD, P_WORK, P_SVC, P_STORAGE, P_EVENTS, P_APPLY, P_CARD, P_APPS, P_APP_FORM, P_ADDNODE, P_OPS, P_ACCESS, P_GITOPS, P_OVERVIEW, P_APPD, P_OVFORM, P_OVTASK };
static int page = P_HOME;
static char status[512];
static Cluster wiz;                   /* 精靈裡正在建的 */
static int wiz_step, wiz_mode = -1, wiz_adv_mode;   /* wiz_mode：0 單機、1 多台 */
static char wiz_host[128], wiz_user[48] = "", wiz_pw[128], wiz_port[8] = "22", wiz_name[64];
static volatile int probing, probe_done;
static int wiz_show_adv;
static int pod_sel = -1, ns_sel;      /* P_POD 看哪個；命名空間篩選 */
static char log_text[16384];
static long last_refresh;
static char apply_url[300];

static void go(PmUI *u, int p) { page = p; u->scroll = 0; status[0] = 0; }

static Cluster *cc(void) { return cur >= 0 && cur < ncl ? &clusters[cur] : NULL; }

/* 名片、移除叢集、加入／移除節點的狀態（頁面函式彼此會用到，先宣告） */
static char card_pw[128], card_redis_pw[64], card_db_pw[64];
static int card_loaded;
static volatile int rm_running, rm_done;
static Node add_node;
static volatile int add_probing;
static int add_stage;            /* 0 填寫、1 體檢中、2 體檢完、3 加入中 */
static char add_pw[128];
static int rmn_idx = -1;         /* 要移除的 c->n index */
static volatile int rmn_running, rmn_done;
static char rmn_pw[128], rmn_msg[300], rmn_kname[80];
static void *rmnode_thread(void *arg);
static void ops_enter(PmUI *u);

/* 體檢全部節點（背景） */
static void *probe_thread(void *arg)
{
	(void)arg;
	for (int i = 0; i < wiz.nn; i++) node_probe(&wiz.n[i]);
	advise(&wiz, &wiz_adv_mode);
	probing = 0;
	probe_done = 1;
	return NULL;
}

static void probe_start(void)
{
	if (probing) return;
	probing = 1; probe_done = 0;
	pthread_t th;
	if (pthread_create(&th, NULL, probe_thread, NULL) == 0) pthread_detach(th); else probing = 0;
}

/* ------------------------------------------------------------------ */
/* 首頁                                                                  */
/* ------------------------------------------------------------------ */
static int wiz_registered;   /* 這次建好的叢集已經登記到清單了嗎 */
static int start_refresh_pending;   /* 直接開到某一頁時，第一次更新要等視窗起來 */

/* 部署完成就登記（不必等使用者按「到儀表板」：關掉視窗也不會讓叢集變成沒人管） */
static void wiz_register(void)
{
	if (wiz_registered || ncl >= 16) return;
	wiz_registered = 1;
	clusters[ncl] = wiz;
	for (int i = 0; i < clusters[ncl].nn; i++) clusters[ncl].n[i].pw[0] = 0;   /* 密碼不留 */
	cur = ncl++;
	clusters_save();
}

static void wiz_reset(void)
{
	wiz_registered = 0;
	memset(&wiz, 0, sizeof wiz);
	wiz_step = 0; wiz_mode = -1; wiz_show_adv = 0;
	wiz_host[0] = wiz_pw[0] = 0;
	snprintf(wiz_port, sizeof wiz_port, "22");
	snprintf(wiz_name, sizeof wiz_name, "%s", _("我的叢集"));
	wiz_user[0] = 0;   /* 不用本機登入帳號當預設：遠端電腦的帳號不一定一樣，要使用者自己填 */
}

static int import_kubeconfig(PmUI *u);
static int have_kubectl(void);

/* 首頁每個叢集旁的燈號：背景每 30 秒問一次各叢集的節點（多個叢集一眼看得出哪個有問題） */
static int hs_ready[16], hs_total[16], hs_state[16];   /* state：0 不知道、2 正常、3 有節點沒 Ready、4 連不上 */
static volatile int hs_running, hs_done;
static long hs_last;
static int have_kubectl(void);

static void *hs_thread(void *arg)
{
	(void)arg;
	for (int i = 0; i < ncl && i < 16; i++) {
		Cluster *c = &clusters[i];
		if (!c->kubeconfig[0] || !have_kubectl()) { hs_state[i] = 0; continue; }
		int rc, total = 0, ready = 0;
		char *o = kube_run(c, "get nodes --no-headers", &rc, 12);
		for (char *l = o; l && *l;) {
			char *nx = strchr(l, '\n');
			if (nx) *nx = 0;
			char nm[128], st[40];
			if (sscanf(l, "%127s %39s", nm, st) == 2) { total++; ready += !strcmp(st, "Ready"); }
			if (!nx) break;
			l = nx + 1;
		}
		free(o);
		hs_total[i] = total; hs_ready[i] = ready;
		hs_state[i] = rc != 0 || !total ? 4 : ready < total ? 3 : 2;
	}
	hs_running = 0;
	hs_done = 1;
	return NULL;
}

static void hs_start(void)
{
	if (hs_running || ncl < 1) return;
	hs_last = pm_now_ms();
	hs_running = 1;
	pthread_t th;
	if (pthread_create(&th, NULL, hs_thread, NULL) == 0) pthread_detach(th); else hs_running = 0;
}

static void build_home(PmUI *u)
{
	pm_ui_title(u, _("容器叢集"), _("用點選的方式建好、管好一個 Kubernetes 叢集"));
	if (!ncl) {
		pm_ui_hero(u, PM_CHK_INFO, _("還沒有叢集"), _("一台電腦就能玩；多台的話告訴我 IP 與帳號，其他交給我"), NULL);
	}
	if (ncl) {
		pm_ui_group(u, _("叢集"));
		for (int i = 0; i < ncl; i++) {
			Cluster *c = &clusters[i];
			char sub[200];
			int ns = 0, nc = 0;
			for (int k = 0; k < c->nn; k++) { ns += c->n[k].roles[R_SERVER]; nc += c->n[k].roles[R_CLIENT] || c->n[k].roles[R_SERVER]; }
			if (c->mode == 2) snprintf(sub, sizeof sub, "%s", _("匯入的叢集"));
			else if (c->mode == 0) snprintf(sub, sizeof sub, _("這台電腦　k3s %s"), c->version);
			else snprintf(sub, sizeof sub, _("%d 台 Server、%d 台跑容器　k3s %s"), ns, nc, c->version);
			char lamp[48] = "›";
			if (i < 16 && hs_state[i] == 2) snprintf(lamp, sizeof lamp, "%s %d／%d  ›", _("正常"), hs_ready[i], hs_total[i]);
			else if (i < 16 && hs_state[i] == 3) snprintf(lamp, sizeof lamp, "%s %d／%d  ›", _("注意"), hs_ready[i], hs_total[i]);
			else if (i < 16 && hs_state[i] == 4) snprintf(lamp, sizeof lamp, "%s  ›", _("連不上"));
			if (pm_ui_item(u, "@cluster", c->name, sub, lamp, 0)) { cur = i; kube_refresh_start(c); last_refresh = pm_now_ms(); go(u, P_DASH); pm_ui_end(u); return; }
		}
		pm_ui_end(u);
	}
	pm_ui_group(u, NULL);
	if (pm_ui_button(u, _("四步完成：要幾台 → 體檢與建議 → 確認 → 建立"), _("建立叢集"))) { wiz_reset(); go(u, P_WIZ); pm_ui_end(u); return; }
	if (pm_ui_button(u, _("已經有叢集了（自己架的或別人給的 kubeconfig）"), _("匯入"))) { if (import_kubeconfig(u)) { pm_ui_end(u); return; } }
	pm_ui_end(u);
	pm_ui_note(u, _("叢集引擎是 k3s（輕量的 Kubernetes，Apache 2.0 授權），第一次建立時才下載（約 70 MB）。底下就是標準的 Kubernetes：kubectl、Helm chart、別人的 YAML 都能直接用。"));
	if (status[0]) pm_ui_note(u, status);
}

/* ------------------------------------------------------------------ */
/* 精靈                                                                  */
/* ------------------------------------------------------------------ */
static void wiz_add_local(void)
{
	Node *n = &wiz.n[0];
	memset(n, 0, sizeof *n);
	snprintf(n->host, sizeof n->host, "%s", _("這台電腦"));
	n->local = 1;
	wiz.nn = 1;
}

static void build_wiz_step0(PmUI *u)
{
	pm_ui_hero(u, PM_CHK_INFO, _("第 1 步：要幾台？"), _("之後隨時可以再加"), NULL);
	pm_ui_group(u, NULL);
	pm_ui_entry(u, _("叢集名稱"), wiz_name, sizeof wiz_name, 0);
	pm_ui_end(u);
	pm_ui_group(u, NULL);
	if (pm_ui_item(u, "@one", _("只用這台電腦"), _("Server 與 Client 都裝在這台，一分鐘內能用；適合學習、開發"), "", wiz_mode == 0)) wiz_mode = 0;
	if (pm_ui_item(u, "@many", _("多台電腦"), _("填每台的 IP 與 SSH 帳號，體檢後建議每台當什麼角色"), "", wiz_mode == 1)) wiz_mode = 1;
	pm_ui_end(u);
	if (wiz_mode == 0) pm_ui_note(u, _("會在這台電腦安裝 k3s（systemd 服務，需要管理員密碼）；不用的時候可以在叢集頁按「移除」整個拿掉。"));
	const char *btn[] = { _("取消"), _("下一步") };
	int b = pm_ui_buttons(u, btn, 2, wiz_mode >= 0 ? 1 : -1);
	if (b == 0) go(u, P_HOME);
	else if (b == 1 && wiz_mode >= 0) {
		snprintf(wiz.name, sizeof wiz.name, "%s", wiz_name[0] ? wiz_name : _("我的叢集"));
		wiz.mode = wiz_mode;
		if (wiz_mode == 0) { wiz_add_local(); wiz_step = 2; probe_start(); }
		else wiz_step = 1;
		u->scroll = 0;
	}
}

static void build_wiz_step1(PmUI *u)
{
	pm_ui_hero(u, PM_CHK_INFO, _("第 2 步：有哪些電腦？"), _("每台都要能用 SSH 登入，帳號要有 sudo 權限（管理員帳號）；第一次用密碼，之後會改用金鑰"), NULL);
	if (wiz.nn) {
		pm_ui_group(u, _("已加入"));
		for (int i = 0; i < wiz.nn; i++) {
			Node *n = &wiz.n[i];
			char sub[200];
			snprintf(sub, sizeof sub, "%s@%s%s%s", n->user[0] ? n->user : "root", n->host, n->port != 22 ? ":" : "", n->port != 22 ? wiz_port : "");
			if (pm_ui_status(u, PM_CHK_SKIP, n->host, sub, NULL, _("移除"))) {
				memmove(&wiz.n[i], &wiz.n[i + 1], (wiz.nn - i - 1) * sizeof wiz.n[0]);
				wiz.nn--;
				pm_ui_end(u);
				return;
			}
		}
		pm_ui_end(u);
	}
	pm_ui_group(u, _("加入一台"));
	pm_ui_entry(u, _("IP 或主機名稱"), wiz_host, sizeof wiz_host, 0);
	pm_ui_entry(u, _("SSH 帳號（要有 sudo 權限）"), wiz_user, sizeof wiz_user, 0);
	pm_ui_entry(u, _("密碼（有 sudo 權限的管理員帳號的密碼）"), wiz_pw, sizeof wiz_pw, 1);
	pm_ui_entry(u, _("SSH 埠"), wiz_port, sizeof wiz_port, 0);
	int wclick = pm_ui_button(u, _("金鑰登入的話密碼留空"), _("加入"));
	if (wclick && wiz_host[0] && !wiz_user[0]) snprintf(status, sizeof status, "%s", _("請填 SSH 帳號：要用有 sudo 權限的管理員帳號"));
	if (wclick && wiz_host[0] && wiz_user[0] && wiz.nn < MAXN) {
		status[0] = 0;
		Node *n = &wiz.n[wiz.nn++];
		memset(n, 0, sizeof *n);
		snprintf(n->host, sizeof n->host, "%s", wiz_host);
		snprintf(n->user, sizeof n->user, "%s", wiz_user);
		snprintf(n->pw, sizeof n->pw, "%s", wiz_pw);
		n->port = atoi(wiz_port) > 0 ? atoi(wiz_port) : 22;
		wiz_host[0] = 0;
		wiz_pw[0] = 0;
	}
	pm_ui_end(u);
	if (status[0]) pm_ui_note(u, status);
	pm_ui_note(u, _("也可以把這台電腦加進去：下一步的建議會把它當成其中一台。"));
	pm_ui_group(u, NULL);
	int has_local = 0;
	for (int i = 0; i < wiz.nn; i++) has_local |= wiz.n[i].local;
	if (!has_local && wiz.nn < MAXN && pm_ui_button(u, _("這台電腦也要加入叢集"), _("加入這台"))) {
		Node *n = &wiz.n[wiz.nn++];
		memset(n, 0, sizeof *n);
		snprintf(n->host, sizeof n->host, "%s", _("這台電腦"));
		n->local = 1;
	}
	pm_ui_end(u);
	const char *btn[] = { _("上一步"), _("體檢") };
	int b = pm_ui_buttons(u, btn, 2, wiz.nn ? 1 : -1);
	if (b == 0) { wiz_step = 0; u->scroll = 0; }
	else if (b == 1 && wiz.nn) { wiz_step = 2; u->scroll = 0; probe_start(); }
}

static const char *mode_name(int m)
{
	return m == 0 ? _("單機學習") : m == 2 ? _("高可用（3 台 Server）") : _("小型（1 台 Server）");
}

static void build_wiz_step2(PmUI *u)
{
	if (probing) {
		int done = 0;
		for (int i = 0; i < wiz.nn; i++) done += wiz.n[i].probed;
		char sub[120];
		snprintf(sub, sizeof sub, _("已完成 %d／%d　只讀取，不會改任何設定"), done, wiz.nn);
		pm_ui_hero(u, PM_CHK_SKIP, _("正在體檢…"), sub, NULL);
		for (int i = 0; i < wiz.nn; i++) {
			Node *n = &wiz.n[i];
			pm_ui_status(u, n->probed ? (n->ok == 3 ? PM_CHK_BAD : n->ok == 2 ? PM_CHK_WARN : PM_CHK_OK) : PM_CHK_SKIP, n->host, n->probed ? (n->err[0] ? n->err : _("完成")) : _("檢查中…"), NULL, NULL);
		}
		return;
	}
	int nok = 0;
	for (int i = 0; i < wiz.nn; i++) nok += wiz.n[i].probed && wiz.n[i].ok != 3;
	char t[160], sub[200];
	if (!nok) { snprintf(t, sizeof t, "%s", _("沒有一台能用")); snprintf(sub, sizeof sub, "%s", _("看每台的原因，修好之後重新體檢")); }
	else { snprintf(t, sizeof t, _("建議：%s"), mode_name(wiz_adv_mode)); snprintf(sub, sizeof sub, _("第 3 步：%d 台可以用；角色已照建議勾好，可以自己改"), nok); }
	if (pm_ui_hero(u, nok ? PM_CHK_OK : PM_CHK_BAD, t, sub, _("重新體檢"))) { probe_start(); return; }
	if (nok) ui_topology(u, &wiz, NULL);   /* 規劃中的架構：勾角色就即時變 */
	static const char *rn[R_NROLE] = { N_("Server"), N_("Client"), N_("NFS 儲存"), N_("Redis"), N_("資料庫"), N_("映像庫") };
	for (int i = 0; i < wiz.nn; i++) {
		Node *n = &wiz.n[i];
		char title[200], summ[300];
		snprintf(title, sizeof title, "%s%s%s", n->host, n->hostname[0] && strcmp(n->hostname, n->host) ? "　" : "", n->hostname[0] && strcmp(n->hostname, n->host) ? n->hostname : "");
		pm_ui_group(u, title);
		if (!n->probed || n->ok == 3) {
			pm_ui_status(u, PM_CHK_BAD, _("不能加入"), n->err[0] ? n->err : _("體檢沒有完成"), NULL, NULL);
			pm_ui_end(u);
			continue;
		}
		node_summary(n, summ, sizeof summ);
		char sg[200] = "";
		for (int r = 0; r < R_NROLE; r++) if (n->sugg[r]) snprintf(sg + strlen(sg), sizeof sg - strlen(sg), "%s%s", sg[0] ? "＋" : "", _(rn[r]));
		char adv[520];
		snprintf(adv, sizeof adv, "%s　%s", sg[0] ? sg : _("不加入"), n->reason);
		pm_ui_status(u, n->ok == 2 ? PM_CHK_WARN : PM_CHK_OK, summ, n->ok == 2 ? n->err : NULL, adv, NULL);
		for (int r = 0; r < (wiz_show_adv ? R_NROLE : 3); r++) {
			char lab[120];
			snprintf(lab, sizeof lab, "%s　%s", _(rn[r]), role_desc(r));
			pm_ui_switch(u, lab, &n->roles[r]);
		}
		pm_ui_end(u);
	}
	pm_ui_group(u, NULL);
	pm_ui_switch(u, _("進階角色（Redis、資料庫、映像庫）"), &wiz_show_adv);
	int any_db = 0;
	for (int i = 0; i < wiz.nn; i++) any_db |= wiz.n[i].roles[R_DB];
	if (any_db) {
		static const char *dbopts[] = { "PostgreSQL", "MariaDB", "MongoDB" };
		pm_ui_choice(u, _("資料庫種類"), dbopts, 3, &wiz.db_kind);
	}
	pm_ui_end(u);
	char warn[1500];
	int lv = check_roles(&wiz, warn, sizeof warn);
	if (warn[0]) pm_ui_status(u, lv == 2 ? PM_CHK_BAD : PM_CHK_WARN, lv == 2 ? _("這樣不能建立") : _("提醒"), warn, NULL, NULL);
	const char *btn[] = { _("上一步"), _("下一步") };
	int b = pm_ui_buttons(u, btn, 2, lv < 2 && nok ? 1 : -1);
	if (b == 0) { wiz_step = wiz.mode == 0 ? 0 : 1; u->scroll = 0; }
	else if (b == 1 && lv < 2 && nok) { wiz_step = 3; u->scroll = 0; }
}

static void build_wiz_step3(PmUI *u)
{
	pm_ui_hero(u, PM_CHK_INFO, _("第 4 步：確認"), _("按「開始建立」之後會逐台安裝，大約 3～10 分鐘"), NULL);
	ui_topology(u, &wiz, NULL);
	pm_ui_group(u, _("會做什麼"));
	pm_ui_status(u, PM_CHK_SKIP, _("下載 k3s"), _("最新穩定版，約 70 MB，校驗 sha256；下載到這台電腦，再送到每一台"), NULL, NULL);
	for (int i = 0; i < wiz.nn; i++) {
		Node *n = &wiz.n[i];
		char roles[200] = "";
		for (int r = 0; r < R_NROLE; r++) if (n->roles[r]) snprintf(roles + strlen(roles), sizeof roles - strlen(roles), "%s%s", roles[0] ? "＋" : "", role_name(r));
		if (!roles[0]) continue;
		pm_ui_status(u, PM_CHK_SKIP, n->host, roles, NULL, NULL);
	}
	pm_ui_status(u, PM_CHK_SKIP, _("取得 kubeconfig、等所有節點 Ready"), NULL, NULL, NULL);
	pm_ui_end(u);
	int nfs = 0;
	for (int i = 0; i < wiz.nn; i++) nfs |= wiz.n[i].roles[R_NFS];
	char changes[700];
	snprintf(changes, sizeof changes, "%s%s%s", _("每台：/usr/local/bin/k3s、/etc/rancher/k3s/、systemd 的 k3s 或 k3s-agent 服務；防火牆開 6443、10250、8472。"),
	         nfs ? _("NFS 那台：裝 NFS 伺服器，共用資料夾 /srv/pomelo-nfs。") : "", _("這台電腦：~/.local/share/pomelo/cluster/ 存 kubeconfig 與節點清單。"));
	pm_ui_note(u, changes);
	const char *btn[] = { _("上一步"), _("開始建立") };
	int b = pm_ui_buttons(u, btn, 2, 1);
	if (b == 0) { wiz_step = 2; u->scroll = 0; }
	else if (b == 1) {
		/* 名稱不能跟現有的重複、不能有斜線 */
		for (char *p = wiz.name; *p; p++) if (*p == '/' || *p == '\\') *p = '-';
		for (int i = 0; i < ncl; i++) if (!strcmp(clusters[i].name, wiz.name)) snprintf(wiz.name + strlen(wiz.name), sizeof wiz.name - strlen(wiz.name), "-%d", (int)(time(NULL) % 1000));
		wiz_step = 4; u->scroll = 0;
		deploy_start(&wiz, 0);
	}
}

/* 步驟清單＋最後 25 行日誌 */
static void ui_deploy_progress(PmUI *u)
{
	pm_ui_group(u, _("步驟"));
	for (int i = 0; i < dnsteps; i++) {
		int lv = dsteps[i].status == 2 ? PM_CHK_OK : dsteps[i].status == 3 ? PM_CHK_BAD : dsteps[i].status == 1 ? PM_CHK_INFO : PM_CHK_SKIP;
		pm_ui_status(u, lv, dsteps[i].title, dsteps[i].status == 3 ? dsteps[i].err : dsteps[i].status == 1 ? _("進行中…") : NULL, NULL, NULL);
	}
	pm_ui_end(u);
	pthread_mutex_lock(&dep_mu);
	char tail[4096];
	int lines = 0, start = dep_loglen;
	while (start > 0 && lines < 25) { start--; if (dep_log[start] == '\n' && start < dep_loglen - 1) lines++; }
	if (start > 0) start++;
	snprintf(tail, sizeof tail, "%s", dep_log + start);
	pthread_mutex_unlock(&dep_mu);
	if (tail[0]) { char lt[4200]; snprintf(lt, sizeof lt, "%s\n%s", _("日誌："), tail); pm_ui_note(u, lt); }
}

static void build_wiz_step4(PmUI *u)
{
	if (dep_running) pm_ui_hero(u, PM_CHK_SKIP, _("正在建立…"), dcur >= 0 && dcur < dnsteps ? dsteps[dcur].title : "", NULL);
	else if (dep_failed) {
		if (pm_ui_hero(u, PM_CHK_BAD, _("建立失敗"), dcur >= 0 ? dsteps[dcur].err : "", _("重試這一步"))) deploy_start(&wiz, 1);
	} else if (dep_finished) pm_ui_hero(u, PM_CHK_OK, _("叢集建好了"), _("接下來到儀表板看看，或先部署一個應用"), NULL);
	ui_deploy_progress(u);
	if (dep_finished) {
		const char *btn[] = { _("到儀表板") };
		if (pm_ui_buttons(u, btn, 1, 0) == 0) {
			wiz_register();
			if (cc()) { kube_refresh_start(cc()); last_refresh = pm_now_ms(); }
			go(u, P_DASH);
		}
	} else if (dep_failed) {
		const char *btn[] = { _("放棄") };
		if (pm_ui_buttons(u, btn, 1, -1) == 0) go(u, P_HOME);
	}
}

static void build_wiz(PmUI *u)
{
	if (pm_ui_back(u, _("容器叢集")) && !dep_running) { go(u, P_HOME); return; }
	pm_ui_title(u, _("建立叢集"), wiz.name[0] ? wiz.name : NULL);
	switch (wiz_step) {
	case 0: build_wiz_step0(u); break;
	case 1: build_wiz_step1(u); break;
	case 2: build_wiz_step2(u); break;
	case 3: build_wiz_step3(u); break;
	default: build_wiz_step4(u); break;
	}
}

/* ------------------------------------------------------------------ */
/* 匯入 kubeconfig                                                        */
/* ------------------------------------------------------------------ */
/* 匯入一個 kubeconfig 檔（別人給的、自己架的）。回傳叢集在清單裡的 index，失敗回傳 -1（原因寫到 err）。
 * 別人的 kubeconfig 常常用「檔案路徑」指向憑證（certificate-authority: ca.crt、client-certificate: …），
 * 直接複製檔案就會找不到那些檔案；所以有 kubectl 的話用 `config view --flatten --minify --raw` 把憑證內容嵌進去、只留目前的 context。 */
static int import_kubeconfig_file(const char *path, const char *want_name, char *err, size_t en)
{
	if (ncl >= 16) { snprintf(err, en, "%s", _("叢集太多了")); return -1; }
	char txt[262144] = "";
	if (!read_file(path, txt, sizeof txt) || !strstr(txt, "apiVersion")) { snprintf(err, en, "%s", _("讀不到這個檔案，或不是 kubeconfig")); return -1; }
	if (!strstr(txt, "server:")) { snprintf(err, en, "%s", _("這個檔案裡沒有叢集的位址（server:）")); return -1; }
	Cluster *c = &clusters[ncl];
	memset(c, 0, sizeof *c);
	if (want_name && *want_name) snprintf(c->name, sizeof c->name, "%s", want_name);
	else {
		const char *base = strrchr(path, '/');
		snprintf(c->name, sizeof c->name, "%s", base ? base + 1 : path);
		char *dot = strrchr(c->name, '.');
		if (dot && dot != c->name) *dot = 0;
		if (!c->name[0] || !strcmp(c->name, "config")) snprintf(c->name, sizeof c->name, _("匯入的叢集 %d"), ncl + 1);
	}
	for (char *q = c->name; *q; q++) if (*q == '/' || *q == '\\') *q = '-';
	for (int i = 0; i < ncl; i++) if (!strcmp(clusters[i].name, c->name)) snprintf(c->name + strlen(c->name), sizeof c->name - strlen(c->name), "-%d", (int)(time(NULL) % 1000));
	c->mode = 2;
	char dir[700];
	cluster_dir(c, dir, sizeof dir);
	snprintf(c->kubeconfig, sizeof c->kubeconfig, "%s/kubeconfig", dir);
	/* 能用 kubectl 就整理成自己帶憑證的單一 context */
	int flattened = 0;
	if (have_kubectl()) {
		Cluster src;
		memset(&src, 0, sizeof src);
		snprintf(src.kubeconfig, sizeof src.kubeconfig, "%s", path);
		int rc;
		char *o = kube_run(&src, "config view --flatten --minify --raw", &rc, 30);
		if (rc == 0 && o && strstr(o, "apiVersion") && strstr(o, "server:")) {
			FILE *f = fopen(c->kubeconfig, "w");
			if (f) { chmod(c->kubeconfig, 0600); fputs(o, f); fclose(f); flattened = 1; }
		}
		free(o);
	}
	if (!flattened) {
		FILE *f = fopen(c->kubeconfig, "w");
		if (!f) { snprintf(err, en, "%s", _("沒辦法存 kubeconfig")); return -1; }
		chmod(c->kubeconfig, 0600);
		fputs(txt, f);
		fclose(f);
		if (strstr(txt, "certificate-authority:") || strstr(txt, "client-certificate:") || strstr(txt, "client-key:"))
			snprintf(err, en, "%s", _("這個 kubeconfig 用檔案路徑指向憑證，而主控台還沒有 kubectl 沒辦法把它們嵌進去；連線可能會失敗"));
	}
	c->created = (long)time(NULL);
	int idx = ncl++;
	clusters_save();
	return idx;
}

static int import_kubeconfig(PmUI *u)
{
	static const PmFileType types[] = { { "kubeconfig（YAML）", "yaml;yml;conf;config;kubeconfig" }, { "所有檔案", "*" } };
	int type = 0;
	char path[1024], home[600], err[300] = "";
	snprintf(home, sizeof home, "%s/.kube", getenv("HOME") ? getenv("HOME") : "/");
	if (access(home, R_OK)) snprintf(home, sizeof home, "%s", getenv("HOME") ? getenv("HOME") : "/");
	if (!pm_file_dialog(_("匯入 kubeconfig"), "pomelo-cluster", icon, 0, home, NULL, types, 2, &type, path, sizeof path)) return 0;
	int idx = import_kubeconfig_file(path, NULL, err, sizeof err);
	if (idx < 0) { snprintf(status, sizeof status, "%s", err); return 0; }
	cur = idx;
	if (!have_kubectl()) snprintf(status, sizeof status, "%s", _("主控台還沒有 kubectl：第一次連線時會先下載 k3s（約 70 MB）"));
	else snprintf(status, sizeof status, "%s", err);
	kube_refresh_start(cc());
	last_refresh = pm_now_ms();
	go(u, P_DASH);
	return 1;
}

/* 主控台沒有 k3s（匯入的叢集）：下載一份當 kubectl（背景） */
static volatile int dl_busy, dl_done;
static char dl_err[200];
static void *dl_thread(void *arg)
{
	(void)arg;
	char ver[40], path[700];
	dl_err[0] = 0;
	if (!k3s_stable_version(ver, sizeof ver)) snprintf(dl_err, sizeof dl_err, "%s", _("查不到 k3s 的版本（請確認網路有通）"));
	else {
		struct utsname un;
		uname(&un);
		k3s_binary(ver, un.machine, path, sizeof path, dl_err, sizeof dl_err);
	}
	dl_busy = 0; dl_done = 1;
	return NULL;
}

/* ------------------------------------------------------------------ */
/* 儀表板                                                                */
/* ------------------------------------------------------------------ */
static void access_enter(PmUI *u);
static void gitops_enter(PmUI *u);
static int dash_back(PmUI *u, const char *label, int to)
{
	if (pm_ui_back(u, label)) { go(u, to); return 1; }
	return 0;
}

static void pod_level(const KPod *p, int *lv, char *txt, size_t n)
{
	if (!strcmp(p->phase, "Succeeded")) { *lv = PM_CHK_SKIP; snprintf(txt, n, "%s", _("已完成")); return; }
	if (!strcmp(p->phase, "Running") && p->ready >= p->total && !p->reason[0]) { *lv = p->restarts >= 5 ? PM_CHK_WARN : PM_CHK_OK; snprintf(txt, n, "%s", _("運作中")); return; }
	if (!strcmp(p->phase, "Pending") && !p->reason[0]) { *lv = PM_CHK_INFO; snprintf(txt, n, "%s", _("等待中")); return; }
	if (p->reason[0]) {
		*lv = !strcmp(p->reason, "ContainerCreating") || !strcmp(p->reason, "PodInitializing") ? PM_CHK_INFO : PM_CHK_BAD;
		if (!strcmp(p->reason, "CrashLoopBackOff")) snprintf(txt, n, "%s", _("一直當掉重啟"));
		else if (!strcmp(p->reason, "ImagePullBackOff") || !strcmp(p->reason, "ErrImagePull")) snprintf(txt, n, "%s", _("抓不到映像"));
		else if (!strcmp(p->reason, "ContainerCreating")) snprintf(txt, n, "%s", _("建立容器中"));
		else if (!strcmp(p->reason, "OOMKilled")) snprintf(txt, n, "%s", _("記憶體不夠被砍掉"));
		else if (!strcmp(p->reason, "Completed")) { *lv = PM_CHK_SKIP; snprintf(txt, n, "%s", _("已完成")); }
		else snprintf(txt, n, "%s", p->reason);
		return;
	}
	if (!strcmp(p->phase, "Running")) { *lv = PM_CHK_WARN; snprintf(txt, n, "%s", _("還沒就緒")); return; }
	if (!strcmp(p->phase, "Failed")) { *lv = PM_CHK_BAD; snprintf(txt, n, "%s", _("失敗")); return; }
	*lv = PM_CHK_WARN;
	snprintf(txt, n, "%s", p->phase);
}

static void build_dash(PmUI *u)
{
	Cluster *c = cc();
	if (!c) { go(u, P_HOME); return; }
	if (dash_back(u, _("容器叢集"), P_HOME)) return;
	pm_ui_title(u, c->name, kst.version[0] ? kst.version : NULL);
	if (!k3s_local() && !getenv("POMELO_CLUSTER_KUBECTL")) {
		if (dl_busy) pm_ui_hero(u, PM_CHK_SKIP, _("正在下載 k3s（當 kubectl 用）…"), _("約 70 MB"), NULL);
		else if (pm_ui_hero(u, PM_CHK_INFO, _("主控台還沒有 kubectl"), dl_err[0] ? dl_err : _("下載一份 k3s（約 70 MB）就能連叢集"), _("下載"))) { dl_busy = 1; dl_done = 0; pthread_t th; if (pthread_create(&th, NULL, dl_thread, NULL) == 0) pthread_detach(th); else dl_busy = 0; }
		return;
	}
	if (!kst.at) { pm_ui_hero(u, PM_CHK_SKIP, _("正在連線…"), c->kubeconfig, NULL); return; }
	char t[200], sub[300];
	if (!kst.ok) {
		if (pm_ui_hero(u, PM_CHK_BAD, _("連不上叢集"), kst.err, _("重試"))) kube_refresh_start(c);
		pm_ui_note(u, _("Server 開著嗎？網路通嗎？匯入的叢集請確認 kubeconfig 裡的位址從這台電腦連得到。"));
	} else {
		int ready = 0;
		for (int i = 0; i < kst.nnode; i++) ready += kst.node[i].ready;
		int warns = kst.warn_nodes + kst.warn_pods + kst.warn_pvc;
		if (warns) snprintf(t, sizeof t, _("有 %d 個地方要注意"), warns); else snprintf(t, sizeof t, "%s", _("叢集運作正常"));
		snprintf(sub, sizeof sub, _("%d／%d 個節點 Ready　%d 個 Pod　%d 個工作負載"), ready, kst.nnode, kst.npod, kst.nwork);
		if (pm_ui_hero(u, kst.warn_nodes || kst.warn_pods >= 3 ? PM_CHK_BAD : warns ? PM_CHK_WARN : PM_CHK_OK, t, sub, _("重新整理"))) kube_refresh_start(c);
	}
	if (kst.ok) {
		ui_topology(u, c, &kst);
		/* 格子 */
		static char subs[14][96];
		const char *ic[14], *ti[14], *su[14];
		int lv[14], n = 0, ready = 0;
		for (int i = 0; i < kst.nnode; i++) ready += kst.node[i].ready;
		ic[n] = "@k-work"; ti[n] = _("總覽"); snprintf(subs[n], 96, "%s", _("一眼看完：哪些應用、容器、用量；快照與複製")); lv[n] = PM_CHK_INFO; su[n] = subs[n]; n++;
		ic[n] = "@k-node"; ti[n] = _("節點"); snprintf(subs[n], 96, _("%d 台，%d 台 Ready"), kst.nnode, ready); lv[n] = kst.warn_nodes ? PM_CHK_BAD : PM_CHK_OK; su[n] = subs[n]; n++;
		ic[n] = "@k-pod"; ti[n] = _("Pod"); snprintf(subs[n], 96, kst.warn_pods ? _("%d 個，%d 個有狀況") : _("%d 個"), kst.npod, kst.warn_pods); lv[n] = kst.warn_pods ? PM_CHK_WARN : PM_CHK_OK; su[n] = subs[n]; n++;
		ic[n] = "@k-work"; ti[n] = _("工作負載"); snprintf(subs[n], 96, _("%d 個（Deployment、StatefulSet…）"), kst.nwork); lv[n] = PM_CHK_SKIP; su[n] = subs[n]; n++;
		ic[n] = "@k-svc"; ti[n] = _("服務與網址"); snprintf(subs[n], 96, _("%d 個服務、%d 個 Ingress"), kst.nsvc, kst.ning); lv[n] = PM_CHK_SKIP; su[n] = subs[n]; n++;
		ic[n] = "@k-pvc"; ti[n] = _("儲存"); snprintf(subs[n], 96, kst.warn_pvc ? _("%d 個磁碟區，%d 個還沒接上") : _("%d 個磁碟區"), kst.npvc, kst.warn_pvc); lv[n] = kst.warn_pvc ? PM_CHK_WARN : PM_CHK_SKIP; su[n] = subs[n]; n++;
		ic[n] = "@k-event"; ti[n] = _("事件"); snprintf(subs[n], 96, kst.nev ? _("最近兩天 %d 個警告") : _("沒有警告"), kst.nev); lv[n] = kst.nev ? PM_CHK_WARN : PM_CHK_OK; su[n] = subs[n]; n++;
		int napps = 0;
		for (int i = 0; i < kst.nns; i++) napps += !strncmp(kst.ns[i], "app-", 4);
		ic[n] = "@k-app"; ti[n] = _("應用");
		if (napps) snprintf(subs[n], 96, _("已安裝 %d 個；型錄：WordPress、Gitea、MinIO…"), napps); else snprintf(subs[n], 96, "%s", _("型錄：WordPress、Gitea、MinIO…或用自己的映像"));
		lv[n] = PM_CHK_SKIP; su[n] = subs[n]; n++;
		{
			int cd = cert_days_cached(c, 0);
			Alert al[64];
			int nal = alerts_from(&kst, c, cd, al, 64);
			ic[n] = "@k-ops"; ti[n] = _("維運");
			if (nal) snprintf(subs[n], 96, _("%d 個提醒；憑證、升級、備份"), nal);
			else if (cd >= 0) snprintf(subs[n], 96, _("告警、憑證（還有 %d 天）、升級、備份"), cd);
			else snprintf(subs[n], 96, "%s", _("告警、憑證、升級、備份"));
			lv[n] = nal ? PM_CHK_WARN : PM_CHK_SKIP; su[n] = subs[n]; n++;
		}
		ic[n] = "@k-key"; ti[n] = _("帳號與權限"); snprintf(subs[n], 96, "%s", _("給同事唯讀、可改或管理員的 kubeconfig")); lv[n] = PM_CHK_SKIP; su[n] = subs[n]; n++;
		ic[n] = "@k-git"; ti[n] = "GitOps";
		if (c->git_url[0]) snprintf(subs[n], 96, "%s", c->git_auto ? _("跟著 Git 走（自動同步）") : _("跟著 Git 走（手動同步）")); else snprintf(subs[n], 96, "%s", _("讓叢集跟著 Git 倉庫走"));
		lv[n] = PM_CHK_SKIP; su[n] = subs[n]; n++;
		pm_ui_space(u, 4);
		int hit = pm_ui_tiles(u, ic, ti, su, lv, n, u->cw > 520 ? 2 : 1);
		if (hit == 0) { go(u, P_OVERVIEW); return; }
		if (hit == 1) { go(u, P_NODES); return; }
		if (hit == 2) { go(u, P_PODS); return; }
		if (hit == 3) { go(u, P_WORK); return; }
		if (hit == 4) { go(u, P_SVC); return; }
		if (hit == 5) { go(u, P_STORAGE); return; }
		if (hit == 6) { go(u, P_EVENTS); return; }
		if (hit == 7) { go(u, P_APPS); return; }
		if (hit == 8) { ops_enter(u); return; }
		if (hit == 9) { access_enter(u); return; }
		if (hit == 10) { gitops_enter(u); return; }
		/* 節點用量 */
		pm_ui_group(u, _("節點"));
		for (int i = 0; i < kst.nnode; i++) {
			KNode *k = &kst.node[i];
			char val[64];
			snprintf(val, sizeof val, _("CPU %d%%　記憶體 %d%%"), k->cpu_pct, k->mem_pct);
			if (!k->ready) pm_ui_status(u, PM_CHK_BAD, k->name, _("NotReady：這台沒有回應"), NULL, NULL);
			else pm_ui_meter(u, k->name, val, k->mem_pct / 100.0, k->mem_pct > 85 ? 0xe03157 : T->sel);   /* 角色在上面的架構圖看得到 */
		}
		pm_ui_end(u);
		/* 有狀況的 Pod */
		if (kst.warn_pods) {
			pm_ui_group(u, _("有狀況的 Pod"));
			int shown = 0;
			for (int i = 0; i < kst.npod && shown < 8; i++) {
				KPod *p = &kst.pod[i];
				int lv2; char txt[64];
				pod_level(p, &lv2, txt, sizeof txt);
				if (lv2 == PM_CHK_OK || lv2 == PM_CHK_SKIP) continue;
				char det[200];
				snprintf(det, sizeof det, _("%s　%s　就緒 %d／%d，重啟 %d 次"), p->ns, txt, p->ready, p->total, p->restarts);
				if (pm_ui_status(u, lv2, p->name, det, NULL, _("查看"))) { pod_sel = i; log_text[0] = 0; go(u, P_POD); pm_ui_end(u); return; }
				shown++;
			}
			pm_ui_end(u);
		}
	}
	pm_ui_group(u, _("動作"));
	if (pm_ui_button(u, _("套用 YAML 檔（別人的部署檔、Helm chart）"), _("套用…"))) { go(u, P_APPLY); pm_ui_end(u); return; }
	if (pm_ui_button(u, _("叢集名片：API 位址、kubeconfig、節點、服務的密碼"), _("查看"))) { card_loaded = 0; card_redis_pw[0] = card_db_pw[0] = 0; go(u, P_CARD); pm_ui_end(u); return; }
	if (pm_ui_button(u, _("在終端機用 kubectl"), _("開啟"))) {
		char cmd[1600];
		snprintf(cmd, sizeof cmd, "pomelo-terminal -t kubectl -e sh -c 'export KUBECONFIG=\"%s\"; alias kubectl=\"%s kubectl\"; echo \"kubectl 已經接到叢集 %s（例如 kubectl get pods -A）\"; exec ${SHELL:-sh}'", c->kubeconfig, k3s_local() ? k3s_local() : "k3s", c->name);
		pm_spawn(cmd);
	}
	pm_ui_end(u);
	if (status[0]) pm_ui_note(u, status);
}

static int rmn_pending = -1;   /* 按了移除、等確認的 kst.node index */

/* ---- 搜尋、篩選、排序（節點、Pod、工作負載、服務、磁碟區共用；跟容器管理一樣的做法） ---- */
typedef struct { char q[120]; int show, sort; } Flt;
static Flt flt_node, flt_pod, flt_work, flt_svc, flt_pvc;
static int flt_mode;
static int fl_ord[KMAX];

static int has_ci(const char *hay, const char *needle)
{
	if (!needle[0]) return 1;
	return strcasestr(hay, needle) != NULL;
}

/* 清單上方：搜尋框、顯示哪些、排序方式 */
static void filter_bar(PmUI *u, Flt *f, const char **show, int nshow, const char **sort, int nsort)
{
	pm_ui_group(u, NULL);
	pm_ui_entry(u, _("搜尋"), f->q, sizeof f->q, 0);
	pm_ui_segment(u, _("顯示"), show, nshow, &f->show);
	pm_ui_segment(u, _("排序"), sort, nsort, &f->sort);
	pm_ui_end(u);
}

static void flt_title(char *buf, size_t n, int shown, int total)
{
	snprintf(buf, n, _("符合的 %d 個（共 %d 個）"), shown, total);
}

/* 使用中的定義（白話）：節點＝是 Ready 而且上面有 Pod；Pod＝正在執行；工作負載＝至少有一個 Pod 在跑；磁碟區＝有 Pod 掛著 */
static int node_in_use(const KNode *k) { return k->ready && k->pods > 0; }
static int pod_in_use(const KPod *p) { return !strcmp(p->phase, "Running"); }
static int work_in_use(const KWork *w) { return w->ready > 0; }

static int node_ord_cmp(const void *a, const void *b)
{
	const KNode *x = &kst.node[*(const int *)a], *y = &kst.node[*(const int *)b];
	if (flt_mode == 1) return y->pods - x->pods ? y->pods - x->pods : strcasecmp(x->name, y->name);
	if (flt_mode == 2) return y->cpu_pct - x->cpu_pct ? y->cpu_pct - x->cpu_pct : strcasecmp(x->name, y->name);
	return strcasecmp(x->name, y->name);
}

static int pod_ord_cmp(const void *a, const void *b)
{
	const KPod *x = &kst.pod[*(const int *)a], *y = &kst.pod[*(const int *)b];
	if (flt_mode == 1) return x->age_s < y->age_s ? -1 : x->age_s > y->age_s ? 1 : 0;
	if (flt_mode == 2) return y->restarts - x->restarts ? y->restarts - x->restarts : strcasecmp(x->name, y->name);
	return strcasecmp(x->name, y->name);
}

static int work_ord_cmp(const void *a, const void *b)
{
	const KWork *x = &kst.work[*(const int *)a], *y = &kst.work[*(const int *)b];
	if (flt_mode == 1) return strcmp(x->kind, y->kind) ? strcmp(x->kind, y->kind) : strcasecmp(x->name, y->name);
	if (flt_mode == 2) return y->replicas - x->replicas ? y->replicas - x->replicas : strcasecmp(x->name, y->name);
	return strcasecmp(x->name, y->name);
}

static int svc_ord_cmp(const void *a, const void *b)
{
	const KSvc *x = &kst.svc[*(const int *)a], *y = &kst.svc[*(const int *)b];
	if (flt_mode == 1) return strcmp(x->ns, y->ns) ? strcmp(x->ns, y->ns) : strcasecmp(x->name, y->name);
	if (flt_mode == 2) return strcmp(x->type, y->type) ? strcmp(x->type, y->type) : strcasecmp(x->name, y->name);
	return strcasecmp(x->name, y->name);
}

static int pvc_ord_cmp(const void *a, const void *b)
{
	const KPvc *x = &kst.pvc[*(const int *)a], *y = &kst.pvc[*(const int *)b];
	if (flt_mode == 1) { double dx = q_gb(x->size), dy = q_gb(y->size); return dx < dy ? 1 : dx > dy ? -1 : strcasecmp(x->name, y->name); }
	if (flt_mode == 2) return strcmp(x->status, y->status) ? strcmp(x->status, y->status) : strcasecmp(x->name, y->name);
	return strcasecmp(x->name, y->name);
}


static void build_nodes(PmUI *u)
{
	Cluster *c = cc();
	if (dash_back(u, c->name, P_DASH)) return;
	pm_ui_title(u, _("節點"), NULL);
	if (rmn_running) pm_ui_hero(u, PM_CHK_SKIP, _("正在移除節點…"), rmn_kname, NULL);
	else if (rmn_pending >= 0 && rmn_pending < kst.nnode) {
		char t[200];
		snprintf(t, sizeof t, _("要移除 %s 嗎？"), kst.node[rmn_pending].name);
		pm_ui_hero(u, PM_CHK_WARN, t, _("上面的 Pod 會搬到別台；那台的 k3s 會拆掉（NFS 的資料留著）"), NULL);
		pm_ui_group(u, NULL);
		int ci = -1;
		for (int i = 0; i < c->nn; i++) if (!strcmp(c->n[i].hostname, kst.node[rmn_pending].name) || !strcmp(c->n[i].host, kst.node[rmn_pending].name)) ci = i;
		if (ci >= 0 && !c->n[ci].local) pm_ui_entry(u, _("sudo 密碼（有 sudo 權限的管理員帳號的密碼）"), rmn_pw, sizeof rmn_pw, 1);
		const char *btn[] = { _("取消"), _("移除") };
		int b = pm_ui_buttons(u, btn, 2, -1);
		if (b == 0) rmn_pending = -1;
		else if (b == 1) {
			rmn_idx = ci;
			snprintf(rmn_kname, sizeof rmn_kname, "%s", kst.node[rmn_pending].name);
			rmn_pending = -1;
			rmn_running = 1; rmn_done = 0;
			pthread_t th;
			if (pthread_create(&th, NULL, rmnode_thread, NULL) == 0) pthread_detach(th); else rmn_running = 0;
		}
		pm_ui_end(u);
	}
	{
		const char *fshow[] = { _("全部"), _("使用中"), _("未使用") };
		const char *fsort[] = { _("名稱"), _("Pod 數"), _("CPU 用量") };
		if (kst.nnode) filter_bar(u, &flt_node, fshow, 3, fsort, 3);
	}
	int nord = 0;
	for (int i = 0; i < kst.nnode; i++) {
		KNode *k = &kst.node[i];
		int use = node_in_use(k);
		if ((flt_node.show == 1 && !use) || (flt_node.show == 2 && use)) continue;
		if (!(has_ci(k->name, flt_node.q) || has_ci(k->roles, flt_node.q) || has_ci(k->version, flt_node.q))) continue;
		fl_ord[nord++] = i;
	}
	flt_mode = flt_node.sort;
	qsort(fl_ord, (size_t)nord, sizeof fl_ord[0], node_ord_cmp);
	if (kst.nnode) { char ft[120]; flt_title(ft, sizeof ft, nord, kst.nnode); pm_ui_note(u, ft); }
	if (kst.nnode && !nord) pm_ui_note(u, _("沒有符合的節點。"));
	for (int oi = 0; oi < nord; oi++) {
		int i = fl_ord[oi];
		KNode *k = &kst.node[i];
		pm_ui_group(u, k->name);
		char det[300], val[64];
		snprintf(det, sizeof det, _("%s　k3s %s　%.0f 核／%.0f GB　%d 個 Pod　加入 %s"), k->roles, k->version, k->cpu_cores, k->mem_gb, k->pods, k->age);
		if (!k->ready) pm_ui_status(u, PM_CHK_BAD, _("NotReady"), det, _("這台沒有回應：關機了？網路斷了？k3s 服務停了？"), NULL);
		else if (k->status[0]) pm_ui_status(u, PM_CHK_WARN, k->status, det, !strcmp(k->status, "DiskPressure") ? _("磁碟快滿了") : !strcmp(k->status, "MemoryPressure") ? _("記憶體快不夠了") : !strcmp(k->status, "PIDPressure") ? _("程序太多了") : _("網路有問題"), NULL);
		else pm_ui_status(u, PM_CHK_OK, _("Ready"), det, node_in_use(k) ? NULL : _("上面沒有 Pod，目前沒有在用"), NULL);
		snprintf(val, sizeof val, "%d%%", k->cpu_pct);
		pm_ui_meter(u, "CPU", val, k->cpu_pct / 100.0, k->cpu_pct > 85 ? 0xe03157 : T->sel);
		snprintf(val, sizeof val, "%d%%", k->mem_pct);
		pm_ui_meter(u, _("記憶體"), val, k->mem_pct / 100.0, k->mem_pct > 85 ? 0xe03157 : T->sel);
		if (kst.nnode > 1 && !rmn_running && c->mode != 2 && pm_ui_button(u, _("從叢集移除這台"), _("移除"))) rmn_pending = i;
		pm_ui_end(u);
	}
	if (!kst.nnode) pm_ui_note(u, _("還沒有資料"));
	if (c->mode != 2) {
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, _("再加一台 Client（工作節點）"), _("加入一台"))) { memset(&add_node, 0, sizeof add_node); add_pw[0] = 0; add_stage = 0; go(u, P_ADDNODE); pm_ui_end(u); return; }
		pm_ui_end(u);
	}
	if (status[0]) pm_ui_note(u, status);
}

static int ns_match(const char *ns)
{
	return !kube_ns_filter[0] || !strcmp(ns, kube_ns_filter);
}

static void ns_picker(PmUI *u)
{
	static const char *opts[66];
	static char all[32];
	snprintf(all, sizeof all, "%s", _("全部"));
	opts[0] = all;
	int n = 1;
	for (int i = 0; i < kst.nns && n < 65; i++) opts[n++] = kst.ns[i];
	if (ns_sel >= n) ns_sel = 0;
	pm_ui_group(u, NULL);
	int old = ns_sel;
	pm_ui_choice(u, _("命名空間"), opts, n, &ns_sel);
	if (ns_sel != old) snprintf(kube_ns_filter, sizeof kube_ns_filter, "%s", ns_sel ? opts[ns_sel] : "");
	pm_ui_end(u);
}

static void build_pods(PmUI *u)
{
	if (dash_back(u, cc()->name, P_DASH)) return;
	pm_ui_title(u, "Pod", NULL);
	const char *fshow[] = { _("全部"), _("使用中"), _("未使用") };
	const char *fsort[] = { _("名稱"), _("最新建立"), _("重啟次數") };
	if (kst.npod) filter_bar(u, &flt_pod, fshow, 3, fsort, 3);
	ns_picker(u);
	int nord = 0, total = 0;
	for (int i = 0; i < kst.npod; i++) {
		KPod *p = &kst.pod[i];
		if (!ns_match(p->ns)) continue;
		total++;
		int use = pod_in_use(p);
		if ((flt_pod.show == 1 && !use) || (flt_pod.show == 2 && use)) continue;
		if (!(has_ci(p->name, flt_pod.q) || has_ci(p->image, flt_pod.q) || has_ci(p->node, flt_pod.q) || has_ci(p->ns, flt_pod.q))) continue;
		fl_ord[nord++] = i;
	}
	flt_mode = flt_pod.sort;
	qsort(fl_ord, (size_t)nord, sizeof fl_ord[0], pod_ord_cmp);
	char ft[120];
	flt_title(ft, sizeof ft, nord, total);
	pm_ui_group(u, kst.npod ? ft : NULL);
	int shown = 0;
	for (int oi = 0; oi < nord; oi++) {
		int i = fl_ord[oi];
		KPod *p = &kst.pod[i];
		int lv; char txt[64], sub[300], age[16];
		pod_level(p, &lv, txt, sizeof txt);
		age_str(p->age_s, age, sizeof age);
		snprintf(sub, sizeof sub, _("%s　%s　就緒 %d／%d　重啟 %d　%s　%s"), p->ns, txt, p->ready, p->total, p->restarts, p->node, age);
		if (pm_ui_item(u, NULL, p->name, sub, lv == PM_CHK_OK ? "✓" : lv == PM_CHK_SKIP ? "–" : "!", 0)) { pod_sel = i; log_text[0] = 0; go(u, P_POD); pm_ui_end(u); return; }
		if (++shown >= 150) break;
	}
	if (!shown) pm_ui_info(u, kst.npod ? _("沒有符合的 Pod") : _("沒有 Pod"), NULL);
	pm_ui_end(u);
}

static void pod_logs(const Cluster *c, const KPod *p)
{
	char args[400];
	snprintf(args, sizeof args, "logs --tail=80 -n %s %s --all-containers", p->ns, p->name);
	int rc;
	char *o = kube_run(c, args, &rc, 30);
	snprintf(log_text, sizeof log_text, "%s", o && *o ? o : _("（沒有日誌）"));
	free(o);
}

/* ---- 刪除工作負載／沒人管的 Pod：確認步驟可以同時刪映像（預設不刪；別的還在用就保留） ---- */
static struct { int kind; char wkind[24], ns[64], name[128], image[200]; int shared; } del_pend;   /* kind：0 沒有、1 工作負載、2 沒人管的 Pod */
static int del_img;
static char del_pw[128];
static volatile int del_running, del_done, del_wake;
static char del_msg[400];

static void img_norm(const char *in, char *out, size_t n)
{
	if (!strncmp(in, "docker.io/library/", 18)) in += 18;
	else if (!strncmp(in, "docker.io/", 10)) in += 10;
	snprintf(out, n, "%s", in);
}

/* 這個映像還有沒有別的工作負載或 Pod 在用（不算正要刪的這個） */
static int image_used_elsewhere(const char *image, int kind, const char *ns, const char *name)
{
	char a[220], b[220];
	img_norm(image, a, sizeof a);
	for (int i = 0; i < kst.nwork; i++) {
		KWork *w = &kst.work[i];
		if (kind == 1 && !strcmp(w->ns, ns) && !strcmp(w->name, name)) continue;
		img_norm(w->image, b, sizeof b);
		if (!strcmp(a, b)) return 1;
	}
	for (int i = 0; i < kst.npod; i++) {
		KPod *p = &kst.pod[i];
		if (!strcmp(p->ns, ns) && (!strcmp(p->name, name) || (kind == 1 && !strcmp(p->owner, name)))) continue;
		img_norm(p->image, b, sizeof b);
		if (!strcmp(a, b)) return 1;
	}
	return 0;
}

static int image_name_safe(const char *s)
{
	if (!*s) return 0;
	for (; *s; s++) if (!isalnum((unsigned char)*s) && !strchr("._:/@-", *s)) return 0;
	return 1;
}

static int has_remote_node(const Cluster *c)
{
	for (int i = 0; i < c->nn; i++) if (!c->n[i].local) return 1;
	return 0;
}

static void *del_thread(void *arg)
{
	(void)arg;
	Cluster *c = cc();
	int rc;
	char args[500];
	if (del_pend.kind == 1) snprintf(args, sizeof args, "delete %s -n %s %s --wait=true --timeout=90s", del_pend.wkind, del_pend.ns, del_pend.name);
	else snprintf(args, sizeof args, "delete pod -n %s %s --wait=true --timeout=90s", del_pend.ns, del_pend.name);
	char *o = kube_run(c, args, &rc, 120);
	if (rc != 0) {
		snprintf(del_msg, sizeof del_msg, "%s", o && *o ? o : _("刪除失敗"));
		free(o);
		memset(del_pw, 0, sizeof del_pw);
		del_running = 0; del_done = 1;
		return NULL;
	}
	free(o);
	snprintf(del_msg, sizeof del_msg, _("已刪除 %s"), del_pend.name);
	/* 映像刪不掉不算失敗：資源已經刪了，只在訊息後面補一句原因 */
	if (del_img && del_pend.image[0]) {
		if (!image_name_safe(del_pend.image)) snprintf(del_msg + strlen(del_msg), sizeof del_msg - strlen(del_msg), "%s", _("；映像名稱有特殊字元，沒有刪映像"));
		else if (!c->nn) snprintf(del_msg + strlen(del_msg), sizeof del_msg - strlen(del_msg), "%s", _("；匯入的叢集沒有節點資料，沒有刪映像"));
		else {
			char script[600];
			snprintf(script, sizeof script, "K=$(command -v k3s || echo /usr/local/bin/k3s)\"$K\" crictl rmi '%s' 2>&1\necho POMELO-RMI-END\n", del_pend.image);
			int removed = 0, tried = 0;
			char why[200] = "";
			for (int i = 0; i < c->nn; i++) {
				Node n = c->n[i];
				int any = 0;
				for (int r = 0; r < R_NROLE; r++) any |= n.roles[r];
				if (!any) continue;
				if (!n.local) snprintf(n.pw, sizeof n.pw, "%s", del_pw);
				char *so = node_run_out(&n, script, 1, &rc, 120);
				tried++;
				if (so && (strstr(so, "Deleted") || strstr(so, "Untagged") || strstr(so, "Removed"))) removed++;
				else if (sudo_problem(so) && !why[0]) snprintf(why, sizeof why, "%s", sudo_problem(so));
				else if (so && strstr(so, "in use") && !why[0]) snprintf(why, sizeof why, "%s", _("還有容器在用"));
				free(so);
			}
			size_t l = strlen(del_msg);
			if (removed) snprintf(del_msg + l, sizeof del_msg - l, _("；映像 %s 已從 %d 台節點移除"), del_pend.image, removed);
			else if (why[0]) snprintf(del_msg + l, sizeof del_msg - l, _("；映像沒刪掉：%s"), why);
			else if (tried) snprintf(del_msg + l, sizeof del_msg - l, "%s", _("；映像沒有刪（節點上已經沒有這個映像，或刪不掉）"));
		}
	}
	memset(del_pw, 0, sizeof del_pw);
	del_running = 0; del_done = 1;
	return NULL;
}

static void del_ask(int kind, const char *wkind, const char *ns, const char *name, const char *image)
{
	memset(&del_pend, 0, sizeof del_pend);
	del_pend.kind = kind;
	snprintf(del_pend.wkind, sizeof del_pend.wkind, "%s", wkind);
	snprintf(del_pend.ns, sizeof del_pend.ns, "%s", ns);
	snprintf(del_pend.name, sizeof del_pend.name, "%s", name);
	snprintf(del_pend.image, sizeof del_pend.image, "%s", image);
	del_pend.shared = image[0] ? image_used_elsewhere(image, kind, ns, name) : 0;
	del_img = 0;
	del_pw[0] = 0;
	del_wake = 1;   /* 從選單進來沒有重畫：叫 tick 重畫，確認卡才會出現 */
}

/* 在頁面上方畫確認卡；回傳 1＝畫了確認卡或正在刪（呼叫者可以先不畫別的） */
static int del_confirm(PmUI *u, int back_page)
{
	Cluster *c = cc();
	if (del_done) {
		del_done = 0;
		del_pend.kind = 0;
		snprintf(status, sizeof status, "%s", del_msg);
		if (page == P_POD) { go(u, back_page); snprintf(status, sizeof status, "%s", del_msg); }
		kube_refresh_start(c);
	}
	if (del_running) { pm_ui_hero(u, PM_CHK_SKIP, _("正在刪除…"), del_pend.name, NULL); return 1; }
	if (!del_pend.kind) return 0;
	char t[300];
	snprintf(t, sizeof t, _("要刪除 %s 嗎？"), del_pend.name);
	pm_ui_hero(u, PM_CHK_WARN, t, del_pend.kind == 1 ? _("它的 Pod 會一起停止，不會再自動重建") : _("這個 Pod 沒有 Deployment 之類的管理者，刪掉就不會自動重建"), NULL);
	pm_ui_group(u, NULL);
	int remote = has_remote_node(c);
	if (del_pend.image[0]) {
		if (del_pend.shared) pm_ui_info(u, _("映像"), _("映像還有別的在用，會保留"));
		else {
			static char lab[300];
			snprintf(lab, sizeof lab, _("同時刪除映像 %s"), del_pend.image);
			pm_ui_switch(u, lab, &del_img);
			if (del_img && remote) pm_ui_entry(u, _("sudo 密碼（有 sudo 權限的管理員帳號的密碼）"), del_pw, sizeof del_pw, 1);
		}
	}
	pm_ui_end(u);
	if (del_img && !del_pend.shared && !remote) pm_ui_note(u, _("刪映像會跳出驗證視窗，請輸入管理員密碼。"));
	const char *btn[] = { _("取消"), _("刪除") };
	int b = pm_ui_buttons(u, btn, 2, -1);
	if (b == 0) del_pend.kind = 0;
	else if (b == 1) {
		if (del_img && !del_pend.shared && remote && !del_pw[0]) { snprintf(status, sizeof status, "%s", _("請先填 sudo 密碼（有 sudo 權限的管理員帳號的密碼）")); pm_ui_end(u); return 1; }
		if (del_pend.shared) del_img = 0;
		del_running = 1; del_done = 0;
		pthread_t th;
		if (pthread_create(&th, NULL, del_thread, NULL) == 0) pthread_detach(th); else { del_running = 0; del_pend.kind = 0; }
	}
	pm_ui_end(u);
	return 1;
}

static void build_pod(PmUI *u)
{
	Cluster *c = cc();
	if (dash_back(u, "Pod", P_PODS)) return;
	if (pod_sel < 0 || pod_sel >= kst.npod) { go(u, P_PODS); return; }
	KPod *p = &kst.pod[pod_sel];
	pm_ui_title(u, p->name, p->ns);
	if (del_confirm(u, P_PODS)) return;
	int lv; char txt[64], det[300];
	pod_level(p, &lv, txt, sizeof txt);
	snprintf(det, sizeof det, _("就緒 %d／%d　重啟 %d 次　在 %s"), p->ready, p->total, p->restarts, p->node[0] ? p->node : "?");
	pm_ui_hero(u, lv, txt, det, NULL);
	if (lv == PM_CHK_BAD) pm_ui_note(u, !strcmp(p->reason, "CrashLoopBackOff") ? _("程式一啟動就結束，Kubernetes 一直重啟它。看日誌通常能知道原因（設定錯、連不到資料庫…）。") :
	                                   !strcmp(p->reason, "ImagePullBackOff") || !strcmp(p->reason, "ErrImagePull") ? _("抓不到容器映像：名稱或標籤打錯、私有映像庫要登入、或節點連不上網。") :
	                                   _("看看下面的日誌與事件。"));
	pm_ui_group(u, _("資訊"));
	pm_ui_info(u, _("映像"), p->image);
	pm_ui_info(u, _("階段"), p->phase);
	if (p->reason[0]) pm_ui_info(u, _("原因"), p->reason);
	pm_ui_end(u);
	pm_ui_group(u, _("動作"));
	if (pm_ui_button(u, _("最後 80 行（所有容器）"), log_text[0] ? _("重新讀取") : _("看日誌"))) pod_logs(c, p);
	if (pm_ui_button(u, _("即時跟著看（在終端機）"), _("開啟"))) {
		char cmd[1200];
		snprintf(cmd, sizeof cmd, "pomelo-terminal -t '%s' -e sh -c 'KUBECONFIG=\"%s\" %s kubectl logs -f -n %s %s --all-containers; echo; read x'", p->name, c->kubeconfig, k3s_local() ? k3s_local() : "k3s", p->ns, p->name);
		pm_spawn(cmd);
	}
	if (pm_ui_button(u, _("進到容器裡（sh）"), _("終端機"))) {
		char cmd[1200];
		snprintf(cmd, sizeof cmd, "pomelo-terminal -t '%s' -e sh -c 'KUBECONFIG=\"%s\" %s kubectl exec -it -n %s %s -- sh -c \"command -v bash >/dev/null && exec bash || exec sh\"; echo; read x'", p->name, c->kubeconfig, k3s_local() ? k3s_local() : "k3s", p->ns, p->name);
		pm_spawn(cmd);
	}
	if (pm_ui_button(u, p->owner[0] ? _("刪掉這個 Pod（由 Deployment 管的會自動重建）") : _("刪掉這個 Pod（沒有人管它，刪掉就不會重建）"), _("刪除"))) {
		if (p->owner[0]) {
			char args[300];
			snprintf(args, sizeof args, "delete pod -n %s %s --wait=false", p->ns, p->name);
			int rc;
			char *o = kube_run(c, args, &rc, 30);
			snprintf(status, sizeof status, "%s", rc == 0 ? _("已送出刪除") : (o && *o ? o : _("失敗")));
			free(o);
			kube_refresh_start(c);
		} else del_ask(2, "pod", p->ns, p->name, p->image);
	}
	pm_ui_end(u);
	if (log_text[0]) { pm_ui_group(u, _("日誌")); pm_ui_note(u, log_text); pm_ui_end(u); }
	/* 這個 Pod 的事件 */
	int any = 0;
	for (int i = 0; i < kst.nev; i++) {
		KEvent *e = &kst.ev[i];
		if (strcmp(e->ns, p->ns) || !strstr(e->object, p->name)) continue;
		if (!any) { pm_ui_group(u, _("事件")); any = 1; }
		char age[16];
		age_str(e->age_s, age, sizeof age);
		char ti[120];
		snprintf(ti, sizeof ti, "%s　%s", e->reason, age);
		pm_ui_status(u, PM_CHK_WARN, ti, e->message, NULL, NULL);
	}
	if (any) pm_ui_end(u);
	if (status[0]) pm_ui_note(u, status);
}

static int work_sel = -1;
static void work_scale(const Arg *a)
{
	Cluster *c = cc();
	if (!c || work_sel < 0 || work_sel >= kst.nwork) return;
	KWork *w = &kst.work[work_sel];
	char args[300];
	int rc;
	if (a->i == -1) snprintf(args, sizeof args, "rollout restart %s -n %s %s", w->kind, w->ns, w->name);
	else if (a->i == -2) { del_ask(1, w->kind, w->ns, w->name, w->image); return; }   /* 刪除要先確認 */
	else snprintf(args, sizeof args, "scale %s -n %s %s --replicas=%d", w->kind, w->ns, w->name, a->i);
	char *o = kube_run(c, args, &rc, 30);
	snprintf(status, sizeof status, "%s", rc == 0 ? _("已送出") : (o && *o ? o : _("失敗")));
	free(o);
	kube_refresh_start(c);
}

static void build_work(PmUI *u)
{
	if (dash_back(u, cc()->name, P_DASH)) return;
	pm_ui_title(u, _("工作負載"), NULL);
	del_confirm(u, P_WORK);
	const char *fshow[] = { _("全部"), _("使用中"), _("未使用") };
	const char *fsort[] = { _("名稱"), _("種類"), _("副本數") };
	if (kst.nwork) filter_bar(u, &flt_work, fshow, 3, fsort, 3);
	ns_picker(u);
	int nord = 0, total = 0;
	for (int i = 0; i < kst.nwork; i++) {
		KWork *w = &kst.work[i];
		if (!ns_match(w->ns)) continue;
		total++;
		int use = work_in_use(w);
		if ((flt_work.show == 1 && !use) || (flt_work.show == 2 && use)) continue;
		if (!(has_ci(w->name, flt_work.q) || has_ci(w->image, flt_work.q) || has_ci(w->kind, flt_work.q) || has_ci(w->ns, flt_work.q))) continue;
		fl_ord[nord++] = i;
	}
	flt_mode = flt_work.sort;
	qsort(fl_ord, (size_t)nord, sizeof fl_ord[0], work_ord_cmp);
	char ft[120];
	flt_title(ft, sizeof ft, nord, total);
	pm_ui_group(u, kst.nwork ? ft : NULL);
	int shown = 0;
	for (int oi = 0; oi < nord; oi++) {
		int i = fl_ord[oi];
		KWork *w = &kst.work[i];
		char sub[300], right[32];
		snprintf(sub, sizeof sub, "%s　%s　%s%s", w->kind, w->ns, w->image, work_in_use(w) ? "" : _("　（沒有 Pod 在跑）"));
		snprintf(right, sizeof right, "%d/%d", w->ready, w->replicas);
		if (pm_ui_item(u, NULL, w->name, sub, right, 0)) {
			work_sel = i;
			static MenuItem m[6];
			static char l0[32], l1[32], l2[32], l3[32], l4[32];
			snprintf(l0, sizeof l0, "%s", _("重新啟動"));
			snprintf(l1, sizeof l1, "%s", _("副本數 1"));
			snprintf(l2, sizeof l2, "%s", _("副本數 2"));
			snprintf(l3, sizeof l3, "%s", _("副本數 3"));
			snprintf(l4, sizeof l4, "%s", _("刪除"));
			m[0] = (MenuItem){ l0, work_scale, { .i = -1 } };
			m[1] = (MenuItem){ l1, work_scale, { .i = 1 } };
			m[2] = (MenuItem){ l2, work_scale, { .i = 2 } };
			m[3] = (MenuItem){ l3, work_scale, { .i = 3 } };
			m[4] = (MenuItem){ l4, work_scale, { .i = -2 } };
			pm_ui_menu(u, m, strcmp(w->kind, "DaemonSet") && strcmp(w->kind, "Job") ? 5 : 1);
		}
		shown++;
	}
	if (!shown) pm_ui_info(u, kst.nwork ? _("沒有符合的工作負載") : _("沒有工作負載"), NULL);
	pm_ui_end(u);
	if (status[0]) pm_ui_note(u, status);
}

static void build_svc(PmUI *u)
{
	if (dash_back(u, cc()->name, P_DASH)) return;
	pm_ui_title(u, _("服務與網址"), NULL);
	ns_picker(u);
	if (kst.ning) {
		pm_ui_group(u, "Ingress");
		for (int i = 0; i < kst.ning; i++) {
			KIng *g = &kst.ing[i];
			if (!ns_match(g->ns)) continue;
			if (pm_ui_item(u, NULL, g->hosts[0] ? g->hosts : g->name, g->ns, _("打開"), 0)) {
				char url[300];
				snprintf(url, sizeof url, "http://%s", g->hosts[0] && strcmp(g->hosts, "*") ? g->hosts : (kst.nnode ? kst.node[0].name : "localhost"));
				pm_open(url);
			}
		}
		pm_ui_end(u);
	}
	{
		const char *fshow[] = { _("全部"), _("有對外位址"), _("只在叢集內") };
		const char *fsort[] = { _("名稱"), _("命名空間"), _("類型") };
		if (kst.nsvc) filter_bar(u, &flt_svc, fshow, 3, fsort, 3);
	}
	int nord = 0, total = 0;
	for (int i = 0; i < kst.nsvc; i++) {
		KSvc *v = &kst.svc[i];
		if (!ns_match(v->ns)) continue;
		total++;
		int ext = v->external[0] != 0;
		if ((flt_svc.show == 1 && !ext) || (flt_svc.show == 2 && ext)) continue;
		if (!(has_ci(v->name, flt_svc.q) || has_ci(v->ns, flt_svc.q) || has_ci(v->type, flt_svc.q) || has_ci(v->ports, flt_svc.q) || has_ci(v->cluster_ip, flt_svc.q))) continue;
		fl_ord[nord++] = i;
	}
	flt_mode = flt_svc.sort;
	qsort(fl_ord, (size_t)nord, sizeof fl_ord[0], svc_ord_cmp);
	char ft[120];
	flt_title(ft, sizeof ft, nord, total);
	pm_ui_group(u, kst.nsvc ? ft : _("服務"));
	int shown = 0;
	for (int oi = 0; oi < nord; oi++) {
		KSvc *v = &kst.svc[fl_ord[oi]];
		char sub[300];
		snprintf(sub, sizeof sub, "%s　%s　%s%s%s", v->ns, v->type, v->cluster_ip, v->ports[0] ? "　" : "", v->ports);
		int click = pm_ui_item(u, NULL, v->name, sub, v->external[0] ? v->external : "", 0);
		if (click && v->external[0]) {
			char url[300], ip[64];
			snprintf(ip, sizeof ip, "%s", v->external);
			ip[strcspn(ip, "、")] = 0;
			snprintf(url, sizeof url, "http://%s%s%.*s", ip, v->ports[0] && atoi(v->ports) != 80 ? ":" : "", v->ports[0] && atoi(v->ports) != 80 ? (int)strcspn(v->ports, "、:") : 0, v->ports);
			pm_open(url);
		}
		shown++;
	}
	if (!shown) pm_ui_info(u, kst.nsvc ? _("沒有符合的服務") : _("沒有服務"), NULL);
	pm_ui_end(u);
}

static void build_storage(PmUI *u)
{
	if (dash_back(u, cc()->name, P_DASH)) return;
	pm_ui_title(u, _("儲存"), NULL);
	const char *fshow[] = { _("全部"), _("使用中"), _("未使用") };
	const char *fsort[] = { _("名稱"), _("大小"), _("狀態") };
	if (kst.npvc) filter_bar(u, &flt_pvc, fshow, 3, fsort, 3);
	int nord = 0;
	for (int i = 0; i < kst.npvc; i++) {
		KPvc *p = &kst.pvc[i];
		if ((flt_pvc.show == 1 && !p->used) || (flt_pvc.show == 2 && p->used)) continue;
		if (!(has_ci(p->name, flt_pvc.q) || has_ci(p->ns, flt_pvc.q) || has_ci(p->sc, flt_pvc.q))) continue;
		fl_ord[nord++] = i;
	}
	flt_mode = flt_pvc.sort;
	qsort(fl_ord, (size_t)nord, sizeof fl_ord[0], pvc_ord_cmp);
	char ft[120];
	flt_title(ft, sizeof ft, nord, kst.npvc);
	pm_ui_group(u, kst.npvc ? ft : _("磁碟區（PVC）"));
	for (int oi = 0; oi < nord; oi++) {
		KPvc *p = &kst.pvc[fl_ord[oi]];
		char det[240];
		snprintf(det, sizeof det, "%s　%s　%s　%s", p->ns, p->size, p->sc, p->used ? _("有 Pod 在用") : _("沒有 Pod 在用"));
		int bound = !strcmp(p->status, "Bound");
		pm_ui_status(u, bound ? PM_CHK_OK : PM_CHK_WARN, p->name, det, bound ? NULL : _("還沒接上磁碟：沒有 StorageClass 能提供？（建叢集時勾 NFS 儲存，或用 local-path）"), NULL);
	}
	if (!kst.npvc) pm_ui_info(u, _("還沒有磁碟區"), NULL);
	else if (!nord) pm_ui_info(u, _("沒有符合的磁碟區"), NULL);
	pm_ui_end(u);
}

static void build_events(PmUI *u)
{
	if (dash_back(u, cc()->name, P_DASH)) return;
	pm_ui_title(u, _("事件"), _("最近兩天的警告"));
	pm_ui_group(u, NULL);
	for (int i = 0; i < kst.nev; i++) {
		KEvent *e = &kst.ev[i];
		char age[16], ti[200];
		age_str(e->age_s, age, sizeof age);
		snprintf(ti, sizeof ti, "%s　%s　%s", e->reason, e->object, age);
		pm_ui_status(u, PM_CHK_WARN, ti, e->message, NULL, NULL);
	}
	if (!kst.nev) pm_ui_info(u, _("沒有警告"), NULL);
	pm_ui_end(u);
}

static void build_apply(PmUI *u)
{
	Cluster *c = cc();
	if (dash_back(u, c->name, P_DASH)) return;
	pm_ui_title(u, _("套用 YAML"), _("別人的部署檔、Helm chart 都可以"));
	pm_ui_group(u, NULL);
	if (pm_ui_button(u, _("選一個 .yaml 檔（可以含多個資源）"), _("選檔案…"))) {
		static const PmFileType types[] = { { "YAML", "yaml;yml;json" }, { "所有檔案", "*" } };
		int type = 0;
		char path[1024];
		if (pm_file_dialog(_("套用 YAML"), "pomelo-cluster", icon, 0, NULL, NULL, types, 2, &type, path, sizeof path)) {
			char txt[262144] = "";
			if (read_file(path, txt, sizeof txt)) {
				char err[300];
				dep_loglen = 0; dep_log[0] = 0;
				if (kube_apply_text(c, txt, err, sizeof err)) snprintf(status, sizeof status, "%s", err);
				else snprintf(status, sizeof status, _("已套用 %s"), path);
				kube_refresh_start(c);
			} else snprintf(status, sizeof status, "%s", _("讀不到這個檔案"));
		}
	}
	pm_ui_entry(u, _("或貼網址"), apply_url, sizeof apply_url, 0);
	if (pm_ui_button(u, _("https://… 的 YAML（例如 GitHub 上的部署檔）"), _("套用")) && apply_url[0]) {
		char tmp[700];
		snprintf(tmp, sizeof tmp, "%s/apply.yaml", cluster_data_dir());
		char why[300];
		if (fetch(apply_url, tmp, why, sizeof why)) snprintf(status, sizeof status, _("下載失敗：%s"), why);
		else {
			char txt[262144] = "", err[300];
			read_file(tmp, txt, sizeof txt);
			dep_loglen = 0; dep_log[0] = 0;
			if (kube_apply_text(c, txt, err, sizeof err)) snprintf(status, sizeof status, "%s", err);
			else snprintf(status, sizeof status, "%s", _("已套用"));
			kube_refresh_start(c);
		}
	}
	pm_ui_end(u);
	pm_ui_note(u, _("Helm chart：貼一個 HelmChart 資源的 YAML 就會裝（k3s 內建 Helm 控制器），例如：\napiVersion: helm.cattle.io/v1\nkind: HelmChart\nmetadata: {name: wordpress, namespace: kube-system}\nspec: {repo: https://charts.bitnami.com/bitnami, chart: wordpress, targetNamespace: web, createNamespace: true}"));
	if (dep_loglen) pm_ui_note(u, dep_log);
	if (status[0]) pm_ui_note(u, status);
}

static void remove_cluster(PmUI *u);

static void build_card(PmUI *u)
{
	Cluster *c = cc();
	if (dash_back(u, c->name, P_DASH)) return;
	pm_ui_title(u, _("叢集名片"), c->name);
	ui_topology(u, c, kst.ok ? &kst : NULL);
	pm_ui_group(u, _("連線"));
	int first = first_server(c);
	if (first >= 0) { char api[200]; snprintf(api, sizeof api, "https://%s:6443", c->n[first].local ? "127.0.0.1" : c->n[first].host); pm_ui_info(u, "API", api); }   /* 跟 kubeconfig 一樣：主控台連得到的位址 */
	pm_ui_info(u, "kubeconfig", c->kubeconfig);
	if (c->version[0]) pm_ui_info(u, "k3s", c->version);
	pm_ui_end(u);
	if (c->nn) {
		pm_ui_group(u, _("節點"));
		for (int i = 0; i < c->nn; i++) {
			Node *n = &c->n[i];
			char roles[200] = "";
			for (int r = 0; r < R_NROLE; r++) if (n->roles[r]) snprintf(roles + strlen(roles), sizeof roles - strlen(roles), "%s%s", roles[0] ? "＋" : "", role_name(r));
			char lab[200];
			snprintf(lab, sizeof lab, "%s%s%s", n->host, n->ip[0] ? "　" : "", n->ip);
			pm_ui_info(u, lab, roles);
		}
		pm_ui_end(u);
	}
	int nfs = -1;
	for (int i = 0; i < c->nn; i++) if (c->n[i].roles[R_NFS]) nfs = i;
	if (nfs >= 0) { pm_ui_group(u, _("共用儲存")); char p[200]; snprintf(p, sizeof p, "%s:/srv/pomelo-nfs", node_addr(&c->n[nfs])); pm_ui_info(u, "NFS", p); pm_ui_info(u, "StorageClass", "nfs"); pm_ui_end(u); }
	/* 服務角色：密碼從叢集的 Secret 讀回來（不存在主控台） */
	int has_redis = 0, has_db = 0, reg = -1;
	for (int i = 0; i < c->nn; i++) { has_redis |= c->n[i].roles[R_REDIS]; has_db |= c->n[i].roles[R_DB]; if (c->n[i].roles[R_REGISTRY]) reg = i; }
	if ((has_redis || has_db) && !card_loaded && kst.ok) {
		card_loaded = 1;
		if (has_redis) kube_secret(c, "pomelo-redis", "redis", "password", card_redis_pw, sizeof card_redis_pw);
		if (has_db) kube_secret(c, "pomelo-db", "db", "password", card_db_pw, sizeof card_db_pw);
	}
	const char *api_host = first >= 0 ? node_addr(&c->n[first]) : "";
	if (has_redis) {
		pm_ui_group(u, "Redis");
		char v[200];
		snprintf(v, sizeof v, "%s:30379", api_host);
		pm_ui_info(u, _("對外位址"), v);
		pm_ui_info(u, _("叢集內"), "redis.pomelo-redis.svc:6379");
		pm_ui_info(u, _("密碼"), card_redis_pw[0] ? card_redis_pw : _("（連上叢集後才讀得到）"));
		pm_ui_end(u);
	}
	if (has_db) {
		pm_ui_group(u, db_kind_name(c->db_kind));
		char v[300];
		int k = c->db_kind;
		if (k == 2) snprintf(v, sizeof v, "mongodb://pomelo:%s@%s:%d/", card_db_pw[0] ? card_db_pw : "…", api_host, db_kind_nodeport(k));
		else if (k == 1) snprintf(v, sizeof v, "mysql://pomelo:%s@%s:%d/pomelo", card_db_pw[0] ? card_db_pw : "…", api_host, db_kind_nodeport(k));
		else snprintf(v, sizeof v, "postgresql://pomelo:%s@%s:%d/pomelo", card_db_pw[0] ? card_db_pw : "…", api_host, db_kind_nodeport(k));
		pm_ui_status(u, PM_CHK_SKIP, _("連線字串"), v, NULL, NULL);
		snprintf(v, sizeof v, "db.pomelo-db.svc:%d", db_kind_port(k));
		pm_ui_info(u, _("叢集內"), v);
		snprintf(v, sizeof v, "pomelo　/　%s", card_db_pw[0] ? card_db_pw : _("（連上叢集後才讀得到）"));
		pm_ui_info(u, _("帳號／密碼"), v);
		pm_ui_end(u);
	}
	if (reg >= 0) {
		pm_ui_group(u, _("映像庫"));
		char v[200];
		snprintf(v, sizeof v, "%s:30500", node_addr(&c->n[reg]));
		pm_ui_info(u, _("推送位址"), v);
		char how[400];
		snprintf(how, sizeof how, _("在你的電腦：docker tag 我的映像 %s/我的映像 && docker push %s/我的映像（Docker 的 insecure-registries 要加上 %s，因為是 http）；叢集裡的映像就寫 %s/我的映像。"), v, v, v, v);
		pm_ui_status(u, PM_CHK_SKIP, _("怎麼用"), how, NULL, NULL);
		pm_ui_end(u);
	}
	pm_ui_group(u, _("移除"));
	int remote = 0;
	for (int i = 0; i < c->nn; i++) remote |= !c->n[i].local;
	if (rm_running) pm_ui_info(u, _("正在從每台節點移除 k3s…"), NULL);
	else {
		if (c->mode != 2 && remote) pm_ui_entry(u, _("sudo 密碼（有 sudo 權限的管理員帳號的密碼；移除時要用）"), card_pw, sizeof card_pw, 1);
		if (pm_ui_button(u, c->mode == 2 ? _("只從清單拿掉（不動叢集本身）") : _("從每台節點移除 k3s 與資料，並從清單拿掉"), _("移除叢集"))) remove_cluster(u);
	}
	pm_ui_end(u);
	if (status[0]) pm_ui_note(u, status);
}

static int confirm_remove;
static char rm_msg[600];
static Cluster rm_target;

/* 節點上的 k3s 整個拆掉（沒有用 install.sh 裝，所以沒有 k3s-uninstall.sh：自己做同樣的事）；NFS 匯出與資料留著不動 */
static const char UNINSTALL_SCRIPT[] =
	"export LC_ALL=C\n"
	/* 先關掉自動重啟（Restart=always：殺掉之後五秒會自己又起來），不然會拆到一半被重新啟動 */
	"for u in k3s k3s-agent; do mkdir -p /run/systemd/system/$u.service.d; printf '[Service]\\nRestart=no\\n' > /run/systemd/system/$u.service.d/zz-pomelo-remove.conf; done; systemctl daemon-reload\n"
	"systemctl disable --now k3s k3s-agent 2>/dev/null || true\n"
	/* k3s.service 是 KillMode=process（升級時容器不中斷），所以停服務不會帶走容器程序：連 cgroup 一起殺（cgroup v2 的 cgroup.kill） */
	"systemctl kill --signal=SIGKILL k3s k3s-agent 2>/dev/null || true\n"
	"for cg in /sys/fs/cgroup/system.slice/k3s.service /sys/fs/cgroup/system.slice/k3s-agent.service /sys/fs/cgroup/kubepods.slice /sys/fs/cgroup/kubepods; do [ -w \"$cg/cgroup.kill\" ] && echo 1 > \"$cg/cgroup.kill\" 2>/dev/null; done\n"
	"pkill -9 -f '/usr/local/bin/k3s (server|agent)' 2>/dev/null || true\nsleep 2\n"
	"pkill -9 -f containerd-shim 2>/dev/null || true\n"
	"for pass in 1 2; do for m in $(awk '$2 ~ /^\\/(var\\/lib\\/kubelet|run\\/k3s|var\\/lib\\/rancher\\/k3s|run\\/netns\\/cni-)/ {print $2}' /proc/self/mounts | sort -r); do umount -l \"$m\" 2>/dev/null || true; done; sleep 1; done\n"
	"ip link delete cni0 2>/dev/null || true; ip link delete flannel.1 2>/dev/null || true; ip link delete flannel-v6.1 2>/dev/null || true\n"
	"rm -rf /etc/rancher/k3s /etc/rancher/node /var/lib/rancher/k3s /var/lib/kubelet /run/k3s /run/flannel /var/lib/cni /etc/systemd/system/k3s.service /etc/systemd/system/k3s-agent.service /usr/local/bin/k3s\n"
	"rm -rf /run/systemd/system/k3s.service.d /run/systemd/system/k3s-agent.service.d\n"
	"systemctl daemon-reload; systemctl reset-failed k3s k3s-agent 2>/dev/null || true\n"
	"echo POMELO-STEP-OK\n";

static void *remove_thread(void *arg)
{
	(void)arg;
	Cluster *c = &rm_target;
	rm_msg[0] = 0;
	for (int i = 0; i < c->nn; i++) {
		Node *n = &c->n[i];
		int any = 0;
		for (int r = 0; r < R_NROLE; r++) any |= n->roles[r];
		if (!any) continue;
		int rc;
		char *o = node_run_out(n, UNINSTALL_SCRIPT, 1, &rc, 300);
		if (!o || !strstr(o, "POMELO-STEP-OK")) {
			size_t l = strlen(rm_msg);
			snprintf(rm_msg + l, sizeof rm_msg - l, "%s%s", l ? "\n" : "", "");
			l = strlen(rm_msg);
			if (sudo_problem(o)) snprintf(rm_msg + l, sizeof rm_msg - l, _("%s：%s；k3s 還在那台上"), n->host, sudo_problem(o));
			else if (rc == -2) snprintf(rm_msg + l, sizeof rm_msg - l, _("%s：連線逾時，k3s 還在那台上"), n->host);
			else snprintf(rm_msg + l, sizeof rm_msg - l, _("%s：移除沒有完全成功，請手動檢查（%.80s）"), n->host, o && *o ? o : "?");
		}
		free(o);
	}
	rm_running = 0;
	rm_done = 1;
	return NULL;
}

static void remove_cluster(PmUI *u)
{
	Cluster *c = cc();
	if (!confirm_remove) { confirm_remove = 1; snprintf(status, sizeof status, "%s", _("再按一次「移除叢集」確認。這會刪掉叢集裡所有的應用與資料！")); return; }
	confirm_remove = 0;
	status[0] = 0;
	if (c->mode != 2) {
		rm_target = *c;
		for (int i = 0; i < rm_target.nn; i++) if (!rm_target.n[i].local) snprintf(rm_target.n[i].pw, sizeof rm_target.n[i].pw, "%s", card_pw);
		memset(card_pw, 0, sizeof card_pw);
		rm_running = 1; rm_done = 0;
		pthread_t th;
		if (pthread_create(&th, NULL, remove_thread, NULL) == 0) { pthread_detach(th); return; }
		rm_running = 0;
	}
	/* 匯入的：只從清單拿掉 */
	char cmd[800];
	snprintf(cmd, sizeof cmd, "rm -rf '%s/%s'", cluster_data_dir(), c->name);
	free(pm_run(cmd));
	memmove(&clusters[cur], &clusters[cur + 1], (ncl - cur - 1) * sizeof clusters[0]);
	ncl--;
	cur = -1;
	clusters_save();
	memset(&kst, 0, sizeof kst);
	go(u, P_HOME);
}

/* 移除做完（tick 裡呼叫）：從清單拿掉、回首頁 */
static void remove_finish(PmUI *u)
{
	rm_done = 0;
	Cluster *c = cc();
	if (c) {
		char cmd[800];
		snprintf(cmd, sizeof cmd, "rm -rf '%s/%s'", cluster_data_dir(), c->name);
		free(pm_run(cmd));
		memmove(&clusters[cur], &clusters[cur + 1], (ncl - cur - 1) * sizeof clusters[0]);
		ncl--;
	}
	cur = -1;
	clusters_save();
	memset(&kst, 0, sizeof kst);
	go(u, P_HOME);
	if (rm_msg[0]) snprintf(status, sizeof status, "%s", rm_msg);
	else snprintf(status, sizeof status, "%s", _("叢集已移除"));
}

/* ------------------------------------------------------------------ */
/* 應用：型錄與自己的映像                                                   */
/* ------------------------------------------------------------------ */
static AppForm app_form;
static int app_sel = -1, app_preview;   /* app_sel：-1 自訂映像、>= 0 型錄 */
static char app_msg[400];

static void default_host(const Cluster *c, const char *slug, char *out, size_t n)
{
	int first = first_server(c);
	const char *ip = first >= 0 ? node_addr(&c->n[first]) : (kst.nnode ? kst.node[0].name : "127.0.0.1");
	snprintf(out, n, "%s.%s.nip.io", slug, ip);
}

static void app_form_init(int sel)
{
	memset(&app_form, 0, sizeof app_form);
	app_sel = sel; app_preview = 0;
	const AppDef *a = sel >= 0 ? &APPS[sel] : NULL;
	snprintf(app_form.name, sizeof app_form.name, "%s", a ? a->id : "myapp");
	snprintf(app_form.port_s, sizeof app_form.port_s, "%d", a ? a->port : 80);
	snprintf(app_form.replicas_s, sizeof app_form.replicas_s, "1");
	snprintf(app_form.storage_s, sizeof app_form.storage_s, "%d", a ? a->storage_gb : 5);
	if (!a || a->has_password) gen_password(app_form.password, sizeof app_form.password);
	char slug[48];
	app_slug(app_form.name, slug, sizeof slug);
	default_host(cc(), slug, app_form.host, sizeof app_form.host);
}

static void build_apps(PmUI *u)
{
	Cluster *c = cc();
	if (dash_back(u, c->name, P_DASH)) return;
	pm_ui_title(u, _("應用"), _("型錄一鍵部署，或用自己的映像"));
	int any = 0;
	for (int i = 0; i < kst.nns; i++) {
		if (strncmp(kst.ns[i], "app-", 4)) continue;
		if (!any) { pm_ui_group(u, _("已安裝")); any = 1; }
		const char *ns = kst.ns[i];
		int ready = 0, total = 0;
		for (int k = 0; k < kst.npod; k++) if (!strcmp(kst.pod[k].ns, ns) && strcmp(kst.pod[k].phase, "Succeeded")) { total++; if (kst.pod[k].total && kst.pod[k].ready >= kst.pod[k].total) ready++; }
		const char *host = NULL;
		for (int k = 0; k < kst.ning; k++) if (!strcmp(kst.ing[k].ns, ns)) host = kst.ing[k].hosts;
		char sub[300];
		snprintf(sub, sizeof sub, _("Pod 就緒 %d／%d%s%s"), ready, total, host ? "　http://" : "", host ? host : "");
		int lv = total && ready == total ? PM_CHK_OK : PM_CHK_INFO;
		if (pm_ui_status(u, lv, ns + 4, sub, total && ready < total ? _("還在啟動或下載映像，通常一兩分鐘") : NULL, host ? _("打開") : NULL)) { char url[300]; snprintf(url, sizeof url, "http://%s", host); pm_open(url); }
	}
	if (any) pm_ui_end(u);
	pm_ui_group(u, _("型錄"));
	for (size_t i = 0; i < LEN(APPS); i++)
		if (pm_ui_item(u, "@k-app", APPS[i].name, _(APPS[i].desc), "›", 0)) { app_form_init((int)i); go(u, P_APP_FORM); pm_ui_end(u); return; }
	if (pm_ui_item(u, "@k-work", _("用我的映像"), _("填映像、埠、環境變數、要不要磁碟，幫你生出 Deployment＋Service＋網址"), "›", 0)) { app_form_init(-1); go(u, P_APP_FORM); pm_ui_end(u); return; }
	pm_ui_end(u);
	if (app_msg[0]) pm_ui_note(u, app_msg);
	pm_ui_note(u, _("網址用 nip.io：<名稱>.<Server 的 IP>.nip.io 會自動解析成那個 IP，同一個網路的電腦打開就能用；要用自己的網域就改主機名。要移除一個應用：在「工作負載」刪掉它，或在終端機 kubectl delete namespace app-<名稱>。"));
}

static void app_gen(Buf *b, char *ns, size_t nn)
{
	const AppDef *a = app_sel >= 0 ? &APPS[app_sel] : NULL;
	char slug[48];
	app_slug(app_form.name, slug, sizeof slug);
	if (!app_form.host[0]) default_host(cc(), slug, app_form.host, sizeof app_form.host);
	if (a) app_yaml(a, &app_form, b, ns, nn); else custom_yaml(&app_form, b, ns, nn);
}

static void build_app_form(PmUI *u)
{
	Cluster *c = cc();
	if (dash_back(u, _("應用"), P_APPS)) return;
	const AppDef *a = app_sel >= 0 ? &APPS[app_sel] : NULL;
	pm_ui_title(u, a ? a->name : _("用我的映像"), a ? _(a->desc) : NULL);
	pm_ui_group(u, NULL);
	pm_ui_entry(u, _("名稱"), app_form.name, sizeof app_form.name, 0);
	if (!a) {
		pm_ui_entry(u, _("映像（例如 ghcr.io/me/app:1.0）"), app_form.image, sizeof app_form.image, 0);
		pm_ui_entry(u, _("程式聽的埠"), app_form.port_s, sizeof app_form.port_s, 0);
		pm_ui_entry(u, _("環境變數（A=1;B=2）"), app_form.env, sizeof app_form.env, 0);
		pm_ui_entry(u, _("要保存資料的路徑（留空＝不用磁碟）"), app_form.path, sizeof app_form.path, 0);
	}
	if (!a || a->has_replicas) pm_ui_entry(u, _("副本數"), app_form.replicas_s, sizeof app_form.replicas_s, 0);
	if ((a && a->storage_gb) || (!a && app_form.path[0])) pm_ui_entry(u, _("磁碟大小（GB）"), app_form.storage_s, sizeof app_form.storage_s, 0);
	if (a && a->has_password) pm_ui_entry(u, _("管理員密碼（已隨機產生，可以改）"), app_form.password, sizeof app_form.password, 0);
	pm_ui_entry(u, _("網址主機名"), app_form.host, sizeof app_form.host, 0);
	pm_ui_end(u);
	if (a && a->needs_db) pm_ui_note(u, _("會一起裝一個自己的 MariaDB（StatefulSet，磁碟 5 GB），密碼同上。"));
	if (a && !strcmp(a->id, "minio")) pm_ui_note(u, _("網址是網頁主控台（帳號 admin）；S3 API 在節點 IP 的 30900 埠。"));
	if (a && !strcmp(a->id, "nextcloud")) pm_ui_note(u, _("管理員帳號 admin；第一次打開要等它初始化一兩分鐘。"));
	pm_ui_group(u, NULL);
	if (pm_ui_button(u, _("按下去就部署；之後在「應用」看狀態與網址"), _("部署"))) {
		if (!a && !app_form.image[0]) snprintf(app_msg, sizeof app_msg, "%s", _("請填映像"));
		else {
			Buf b = { 0 };
			char ns[64], err[300];
			app_gen(&b, ns, sizeof ns);
			dep_loglen = 0; dep_log[0] = 0;
			if (kube_apply_text(c, b.s ? b.s : "", err, sizeof err)) snprintf(app_msg, sizeof app_msg, "%s", err);
			else snprintf(app_msg, sizeof app_msg, _("已部署 %s；映像要先下載，等 Pod 就緒後打開 http://%s"), ns + 4, app_form.host);
			free(b.s);
			kube_refresh_start(c);
			go(u, P_APPS);
			pm_ui_end(u);
			return;
		}
	}
	if (pm_ui_button(u, _("看會套用的 YAML（用 kubectl 也看得懂）"), app_preview ? _("收起") : _("預覽"))) app_preview = !app_preview;
	pm_ui_end(u);
	if (app_msg[0]) pm_ui_note(u, app_msg);
	if (app_preview) {
		Buf b = { 0 };
		char ns[64];
		app_gen(&b, ns, sizeof ns);
		if (b.s) pm_ui_note(u, b.s);
		free(b.s);
	}
}

/* ------------------------------------------------------------------ */
/* 加入一台 Client／移除節點                                               */
/* ------------------------------------------------------------------ */
static volatile int tok_running;
static char tok_pw[128], tok_err[200];

static void *token_thread(void *arg)
{
	(void)arg;
	Cluster *c = cc();
	int first = first_server(c);
	Node n = c->n[first];
	if (!n.local) snprintf(n.pw, sizeof n.pw, "%s", tok_pw);
	int rc;
	char *o = node_run_out(&n, "cat /var/lib/rancher/k3s/server/node-token\n", 1, &rc, 60);
	memset(tok_pw, 0, sizeof tok_pw);
	const char *k = o ? strstr(o, "K10") : NULL;
	if (k) {
		snprintf(c->token, sizeof c->token, "%.*s", (int)strcspn(k, "\n\r "), k);
		clusters_save();
	} else snprintf(tok_err, sizeof tok_err, "%s", sudo_problem(o) ? sudo_problem(o) : _("讀不到 token（看得到那台嗎？）"));
	free(o);
	tok_running = 0;
	return NULL;
}

static void *add_probe_thread(void *arg)
{
	(void)arg;
	node_probe(&add_node);
	add_probing = 0;
	add_stage = 2;
	return NULL;
}

static void build_addnode(PmUI *u)
{
	Cluster *c = cc();
	if (add_stage != 3 && dash_back(u, _("節點"), P_NODES)) { add_stage = 0; return; }
	pm_ui_title(u, _("加入一台"), c->name);
	if (add_stage == 3) {
		if (dep_running) pm_ui_hero(u, PM_CHK_SKIP, _("正在加入…"), dcur >= 0 && dcur < dnsteps ? dsteps[dcur].title : "", NULL);
		else if (dep_failed) { if (pm_ui_hero(u, PM_CHK_BAD, _("加入失敗"), dcur >= 0 ? dsteps[dcur].err : "", _("重試這一步"))) deploy_start(c, 1); }
		else pm_ui_hero(u, PM_CHK_OK, _("已加入"), _("在節點頁可以看到它"), NULL);
		ui_deploy_progress(u);
		if (!dep_running) {
			const char *btn[] = { _("回節點頁") };
			if (pm_ui_buttons(u, btn, 1, 0) == 0) {
				if (dep_failed && c->nn) { c->nn--; clusters_save(); }   /* 沒加成：從清單拿掉 */
				dep_join_node = -1; add_stage = 0;
				kube_refresh_start(c);
				go(u, P_NODES);
			}
		}
		return;
	}
	if (!c->token[0]) {
		/* 舊版建的叢集沒存 token：從第一台 Server 讀 /var/lib/rancher/k3s/server/node-token（要那台的 sudo 密碼） */
		int first = first_server(c);
		if (first < 0 || c->mode == 2) { pm_ui_hero(u, PM_CHK_BAD, _("這個叢集沒有 token"), _("匯入的叢集：加節點請在終端機用 k3s 的 token 自己加"), NULL); return; }
		if (tok_running) { pm_ui_hero(u, PM_CHK_SKIP, _("正在從 Server 讀 token…"), c->n[first].host, NULL); return; }
		pm_ui_hero(u, PM_CHK_INFO, _("先從 Server 讀叢集的 token"), _("這個叢集是舊版建的，沒有存 token；讀一次之後就會記住"), NULL);
		pm_ui_group(u, NULL);
		pm_ui_info(u, _("Server"), c->n[first].host);
		if (!c->n[first].local) pm_ui_entry(u, _("sudo 密碼（Server 上有 sudo 權限的管理員帳號的密碼）"), tok_pw, sizeof tok_pw, 1);
		if (pm_ui_button(u, _("讀 /var/lib/rancher/k3s/server/node-token"), _("讀取"))) {
			tok_running = 1; tok_err[0] = 0;
			pthread_t th;
			if (pthread_create(&th, NULL, token_thread, NULL) == 0) pthread_detach(th); else tok_running = 0;
		}
		pm_ui_end(u);
		if (tok_err[0]) pm_ui_note(u, tok_err);
		return;
	}
	if (add_stage == 1 || add_probing) { pm_ui_hero(u, PM_CHK_SKIP, _("正在體檢…"), add_node.host, NULL); return; }
	pm_ui_hero(u, PM_CHK_INFO, _("填這台的 IP 與 SSH 帳號"), _("會裝成 Client（工作節點）並加入叢集"), NULL);
	pm_ui_group(u, NULL);
	pm_ui_entry(u, _("IP 或主機名稱"), add_node.host, sizeof add_node.host, 0);
	pm_ui_entry(u, _("SSH 帳號（要有 sudo 權限）"), add_node.user, sizeof add_node.user, 0);
	pm_ui_entry(u, _("密碼（有 sudo 權限的管理員帳號的密碼）"), add_pw, sizeof add_pw, 1);
	static char port_s[8] = "22";
	pm_ui_entry(u, _("SSH 埠"), port_s, sizeof port_s, 0);
	int aclick = pm_ui_button(u, _("先體檢，沒問題再加入"), _("體檢"));
	if (aclick && add_node.host[0] && !add_node.user[0]) snprintf(status, sizeof status, "%s", _("請填 SSH 帳號：要用有 sudo 權限的管理員帳號"));
	if (aclick && add_node.host[0] && add_node.user[0]) {
		status[0] = 0;
		add_node.port = atoi(port_s) > 0 ? atoi(port_s) : 22;
		snprintf(add_node.pw, sizeof add_node.pw, "%s", add_pw);
		add_stage = 1; add_probing = 1;
		pthread_t th;
		if (pthread_create(&th, NULL, add_probe_thread, NULL) == 0) pthread_detach(th); else { add_probing = 0; add_stage = 0; }
	}
	pm_ui_end(u);
	if (status[0] && add_stage == 0) pm_ui_note(u, status);
	if (add_stage == 2) {
		char summ[300];
		if (add_node.ok == 3) pm_ui_status(u, PM_CHK_BAD, add_node.host, add_node.err, NULL, NULL);
		else {
			node_summary(&add_node, summ, sizeof summ);
			pm_ui_status(u, add_node.ok == 2 ? PM_CHK_WARN : PM_CHK_OK, add_node.host, summ, add_node.ok == 2 ? add_node.err : NULL, NULL);
			const char *btn[] = { _("加入叢集") };
			if (pm_ui_buttons(u, btn, 1, 0) == 0 && c->nn < MAXN) {
				memset(add_node.roles, 0, sizeof add_node.roles);
				add_node.roles[R_CLIENT] = 1;
				c->n[c->nn] = add_node;
				dep_join_node = c->nn++;
				add_stage = 3;
				deploy_start(c, 0);
			}
		}
	}
}

/* 移除節點：先 drain、從叢集刪掉，再到那台拆 k3s */

static void *rmnode_thread(void *arg)
{
	(void)arg;
	Cluster *c = cc();
	rmn_msg[0] = 0;
	int rc;
	char args[300];
	snprintf(args, sizeof args, "drain %s --ignore-daemonsets --delete-emptydir-data --force --timeout=120s", rmn_kname);
	free(kube_run(c, args, &rc, 150));
	snprintf(args, sizeof args, "delete node %s", rmn_kname);
	free(kube_run(c, args, &rc, 60));
	if (rmn_idx >= 0 && rmn_idx < c->nn) {
		Node n = c->n[rmn_idx];
		if (!n.local) snprintf(n.pw, sizeof n.pw, "%s", rmn_pw);
		char *o = node_run_out(&n, UNINSTALL_SCRIPT, 1, &rc, 300);
		if (!o || !strstr(o, "POMELO-STEP-OK")) {
			if (sudo_problem(o)) snprintf(rmn_msg, sizeof rmn_msg, _("%s：已從叢集移除，但那台的 k3s 沒拆乾淨：%s"), n.host, sudo_problem(o));
			else snprintf(rmn_msg, sizeof rmn_msg, _("%s：已從叢集移除，但那台的 k3s 沒拆乾淨（要輸入有 sudo 權限的管理員帳號的密碼，對嗎？）"), n.host);
		}
		free(o);
	}
	memset(rmn_pw, 0, sizeof rmn_pw);
	rmn_running = 0;
	rmn_done = 1;
	return NULL;
}

static void rmnode_finish(PmUI *u)
{
	rmn_done = 0;
	Cluster *c = cc();
	if (c && rmn_idx >= 0 && rmn_idx < c->nn) {
		memmove(&c->n[rmn_idx], &c->n[rmn_idx + 1], (c->nn - rmn_idx - 1) * sizeof c->n[0]);
		c->nn--;
		clusters_save();
	}
	rmn_idx = -1;
	snprintf(status, sizeof status, "%s", rmn_msg[0] ? rmn_msg : _("節點已移除"));
	kube_refresh_start(c);
	(void)u;
}

/* ------------------------------------------------------------------ */
/* 維運頁：告警、憑證、升級、備份                                            */
/* ------------------------------------------------------------------ */
static char ops_dir[500], ops_pw[128], ops_msg[600], ops_latest[40], ops_restore_pending[40], ops_job_msg[600], ops_job_stamp[40];
static int ops_task, ops_cert_days = -1, ops_watch_on, bk_n, ops_job_kind;
static char bk_names[16][40], bk_info[16][100];
static volatile int ops_latest_busy, ops_job_running, ops_job_done;

static void *latest_thread(void *arg)
{
	(void)arg;
	char v[40] = "";
	k3s_target_version(v, sizeof v);
	snprintf(ops_latest, sizeof ops_latest, "%s", v);
	ops_latest_busy = 0;
	return NULL;
}

static void backups_refresh(const Cluster *c)
{
	bk_n = backups_list(c, bk_names, 16);
	char base[800];
	backups_dir(c, base, sizeof base);
	for (int i = 0; i < bk_n; i++) {
		char p[1000];
		struct stat st;
		double res = 0, nfs = 0;
		snprintf(p, sizeof p, "%s/%s/resources.json", base, bk_names[i]);
		if (!stat(p, &st)) res = st.st_size / 1048576.0;
		snprintf(p, sizeof p, "%s/%s/nfs-data.cpio.gz", base, bk_names[i]);
		if (!stat(p, &st)) nfs = st.st_size / 1048576.0;
		else { snprintf(p, sizeof p, "%s/%s/nfs-data.tar.gz", base, bk_names[i]); if (!stat(p, &st)) nfs = st.st_size / 1048576.0; }
		if (nfs > 0) snprintf(bk_info[i], sizeof bk_info[0], _("資源 %.1f MB、NFS 資料 %.1f MB"), res, nfs);
		else snprintf(bk_info[i], sizeof bk_info[0], _("資源 %.1f MB"), res);
	}
}

/* 進維運頁要先準備的資料（憑證天數、背景監看、備份清單、最新版本） */
static void ops_init(void)
{
	Cluster *c = cc();
	ops_cert_days = cert_days_cached(c, 1);
	ops_watch_on = watch_enabled();
	ops_msg[0] = 0; ops_restore_pending[0] = 0;
	backups_refresh(c);
	if (!ops_latest[0] && !ops_latest_busy) {
		ops_latest_busy = 1;
		pthread_t th;
		if (pthread_create(&th, NULL, latest_thread, NULL) == 0) pthread_detach(th); else ops_latest_busy = 0;
	}
}

static void ops_enter(PmUI *u)
{
	ops_init();
	go(u, P_OPS);
}

static void *ops_job_thread(void *arg)
{
	(void)arg;
	Cluster *c = cc();
	if (ops_job_kind == 1) backup_run(c, ops_pw, ops_job_msg, sizeof ops_job_msg);
	else if (ops_job_kind == 3) bundle_make(ops_dir, NULL, ops_job_msg, sizeof ops_job_msg);
	else if (ops_job_kind == 4) bundle_import(ops_dir, ops_job_msg, sizeof ops_job_msg);
	else restore_run(c, ops_job_stamp, ops_pw, ops_job_msg, sizeof ops_job_msg);
	ops_job_running = 0;
	ops_job_done = 1;
	return NULL;
}

static int cluster_has_remote(const Cluster *c)
{
	for (int i = 0; i < c->nn; i++) if (!c->n[i].local) return 1;
	return 0;
}

static void ops_job_start(int kind, const char *stamp)
{
	if (ops_job_running) return;
	ops_job_kind = kind;
	snprintf(ops_job_stamp, sizeof ops_job_stamp, "%s", stamp ? stamp : "");
	ops_job_msg[0] = 0;
	ops_job_running = 1; ops_job_done = 0;
	pthread_t th;
	if (pthread_create(&th, NULL, ops_job_thread, NULL) == 0) pthread_detach(th); else ops_job_running = 0;
}

/* 升級／更新憑證：用部署引擎逐台做，進度畫在同一頁 */
static void ops_task_start(int mode)
{
	Cluster *c = cc();
	for (int i = 0; i < c->nn; i++) if (!c->n[i].local) snprintf(c->n[i].pw, sizeof c->n[i].pw, "%s", ops_pw);
	dep_upgrade_mode = mode;
	dep_join_node = -1;
	ops_task = mode;
	deploy_start(c, 0);
}

static void ops_task_close(void)
{
	Cluster *c = cc();
	if (c) for (int i = 0; i < c->nn; i++) memset(c->n[i].pw, 0, sizeof c->n[i].pw);
	dep_upgrade_mode = 0;
	ops_task = 0;
	if (c) { ops_cert_days = cert_days_cached(c, 1); kube_refresh_start(c); }
}

static void build_ops(PmUI *u)
{
	Cluster *c = cc();
	if (!c) { go(u, P_HOME); return; }
	if (ops_task) {
		const char *what = ops_task == 2 ? _("更新憑證") : _("升級 k3s");
		char t[160];
		if (dep_running) { snprintf(t, sizeof t, _("正在%s…"), what); pm_ui_hero(u, PM_CHK_SKIP, t, dcur >= 0 && dcur < dnsteps ? dsteps[dcur].title : "", NULL); }
		else if (dep_failed) { snprintf(t, sizeof t, _("%s失敗"), what); if (pm_ui_hero(u, PM_CHK_BAD, t, dcur >= 0 ? dsteps[dcur].err : "", _("重試這一步"))) deploy_start(c, 1); }
		else { snprintf(t, sizeof t, _("%s完成"), what); pm_ui_hero(u, PM_CHK_OK, t, c->version, NULL); }
		ui_deploy_progress(u);
		if (!dep_running) {
			const char *btn[] = { _("回維運") };
			if (pm_ui_buttons(u, btn, 1, 0) == 0) ops_task_close();
		}
		return;
	}
	if (dash_back(u, c->name, P_DASH)) return;
	pm_ui_title(u, _("維運"), c->name);
	Alert al[64];
	int nal = alerts_from(&kst, c, ops_cert_days, al, 64);
	char t[200];
	if (nal) snprintf(t, sizeof t, _("有 %d 個提醒"), nal); else snprintf(t, sizeof t, "%s", _("沒有告警"));
	pm_ui_hero(u, nal ? PM_CHK_WARN : PM_CHK_OK, t, _("節點、Pod、磁碟區、連線憑證；有新的問題會跳通知"), NULL);
	if (nal) {
		pm_ui_group(u, _("需要注意的事"));
		for (int i = 0; i < nal; i++) pm_ui_status(u, al[i].bad ? PM_CHK_BAD : PM_CHK_WARN, al[i].text, NULL, NULL, NULL);
		pm_ui_end(u);
	}
	pm_ui_group(u, _("通知"));
	if (pm_have("systemctl") && pm_ui_switch(u, _("背景監看（視窗關著也每 5 分鐘看一次）"), &ops_watch_on)) watch_set(ops_watch_on);
	pm_ui_end(u);
	pm_ui_note(u, pm_have("notify-send") ? _("有新的問題就跳通知，同一個問題不會重複吵你。") : _("沒有 notify-send，通知跳不出來；請安裝 libnotify-bin。"));
	int remote = cluster_has_remote(c), busy = ops_job_running;
	if (remote) {
		pm_ui_group(u, NULL);
		pm_ui_entry(u, _("sudo 密碼（有 sudo 權限的管理員帳號的密碼）"), ops_pw, sizeof ops_pw, 1);
		pm_ui_end(u);
		pm_ui_note(u, _("要輸入有 sudo 權限的管理員帳號的密碼。升級、更新憑證、備份 NFS 資料要用（各台要一樣）；只放在記憶體，用完就清掉。"));
	}
	/* 憑證 */
	pm_ui_group(u, _("連線憑證"));
	if (ops_cert_days >= 0) { char d[64]; snprintf(d, sizeof d, _("還有 %d 天到期"), ops_cert_days); pm_ui_info(u, _("kubeconfig 的用戶端憑證"), d); }
	else pm_ui_info(u, _("kubeconfig 的用戶端憑證"), _("看不到到期日"));
	int can_renew = c->mode != 2 && ops_cert_days >= 0 && ops_cert_days < 90;
	if (can_renew && pm_ui_button(u, _("逐台重啟 Server，再重新取得 kubeconfig"), _("更新憑證"))) {
		if (remote && !ops_pw[0]) snprintf(ops_msg, sizeof ops_msg, "%s", _("請先填 sudo 密碼（有 sudo 權限的管理員帳號的密碼）"));
		else { ops_msg[0] = 0; ops_task_start(2); pm_ui_end(u); return; }
	}
	pm_ui_end(u);
	if (ops_cert_days >= 90) pm_ui_note(u, _("到期前 90 天內才需要更新；k3s 每次啟動也會自動換新。"));
	else if (can_renew) pm_ui_note(u, _("k3s 重啟時會自動換新到期前 90 天內的憑證。"));
	/* 升級 */
	if (c->mode != 2) {
		pm_ui_group(u, _("k3s 版本"));
		pm_ui_info(u, _("目前"), c->version[0] ? c->version : "?");
		pm_ui_info(u, _("最新穩定版"), ops_latest[0] ? ops_latest : (ops_latest_busy ? _("查詢中…") : _("查不到")));
		int newer = ops_latest[0] && c->version[0] && ver_num(ops_latest) > ver_num(c->version);
		if (newer && pm_ui_button(u, _("升到最新穩定版"), _("升級"))) {
			if (remote && !ops_pw[0]) snprintf(ops_msg, sizeof ops_msg, "%s", _("請先填 sudo 密碼（有 sudo 權限的管理員帳號的密碼）"));
			else { ops_msg[0] = 0; ops_task_start(1); pm_ui_end(u); return; }
		}
		pm_ui_end(u);
		if (newer) pm_ui_note(u, _("逐台升級：Server 一台一台來，再升 Client；每台都等到真的回來、版本對了才換下一台。"));
		else if (ops_latest[0]) pm_ui_note(u, _("已經是最新的穩定版。"));
	}
	/* 備份 */
	pm_ui_group(u, _("備份"));
	if (ops_job_running && ops_job_kind >= 3) pm_ui_info(u, ops_job_kind == 3 ? _("正在製作離線包（要下載約 600 MB，請稍等）…") : _("正在匯入離線包…"), NULL);
	else if (ops_job_running) pm_ui_info(u, ops_job_kind == 1 ? _("正在備份…") : _("正在還原…"), NULL);
	else if (pm_ui_button(u, _("備份叢集的資源與 NFS 資料"), _("立即備份"))) {
		int nfs = 0;
		for (int i = 0; i < c->nn; i++) nfs |= c->n[i].roles[R_NFS] && !c->n[i].local;
		if (nfs && !ops_pw[0]) snprintf(ops_msg, sizeof ops_msg, "%s", _("有 NFS 資料要備份：請先填 sudo 密碼（有 sudo 權限的管理員帳號的密碼；不填的話只備份資源）"));
		ops_job_start(1, NULL);
	}
	pm_ui_end(u);
	if (bk_n) {
		pm_ui_group(u, _("已有的備份"));
		for (int i = 0; i < bk_n; i++) {
			if (busy) { pm_ui_status(u, PM_CHK_SKIP, bk_names[i], bk_info[i], NULL, NULL); continue; }
			if (pm_ui_status(u, PM_CHK_SKIP, bk_names[i], bk_info[i], NULL, _("還原備份"))) snprintf(ops_restore_pending, sizeof ops_restore_pending, "%s", bk_names[i]);
		}
		pm_ui_end(u);
	}
	if (ops_restore_pending[0]) {
		char q[200];
		snprintf(q, sizeof q, _("要還原 %s 的備份嗎？"), ops_restore_pending);
		pm_ui_status(u, PM_CHK_WARN, q, _("會把備份裡的資源重新套用到叢集（同名的會被蓋掉）；NFS 資料會解開到共用資料夾"), NULL, NULL);
		const char *btn[] = { _("取消"), _("還原備份") };
		int b = pm_ui_buttons(u, btn, 2, -1);
		if (b == 0) ops_restore_pending[0] = 0;
		else if (b == 1) { char st[40]; snprintf(st, sizeof st, "%s", ops_restore_pending); ops_restore_pending[0] = 0; ops_job_start(2, st); }
	}
	pm_ui_note(u, _("備份包含應用、設定、Secret，以及有 NFS 儲存時共用資料夾裡的資料。存在 ~/.local/share/pomelo/cluster/<叢集>/backups/。資料庫這類正在寫入的資料，備份只是「某一刻的樣子」；重要的資料請另外用資料庫自己的匯出（pg_dump、mysqldump）。"));
	/* 離線包 */
	pm_ui_group(u, _("離線安裝包"));
	if (!ops_dir[0]) { const char *h = getenv("HOME"); snprintf(ops_dir, sizeof ops_dir, "%s/pomelo-offline", h ? h : "."); }
	pm_ui_entry(u, _("資料夾"), ops_dir, sizeof ops_dir, 0);
	if (!ops_job_running) {
		if (pm_ui_button(u, _("下載 k3s 與系統映像到這個資料夾（x86_64 與 arm64）"), _("製作"))) ops_job_start(3, NULL);
		if (pm_ui_button(u, _("把別人做好的離線包放進來，之後建叢集不需要網路"), _("匯入"))) ops_job_start(4, NULL);
	}
	pm_ui_end(u);
	pm_ui_note(u, _("沒有網路的環境：先在有網路的電腦「製作」，把資料夾搬過去再「匯入」；建叢集時會用裡面的 k3s 與系統映像。"));
	if (ops_msg[0]) pm_ui_note(u, ops_msg);
	if (ops_job_msg[0]) pm_ui_note(u, ops_job_msg);
}

/* ------------------------------------------------------------------ */
/* 帳號與權限                                                             */
/* ------------------------------------------------------------------ */
static char ac_name[48], ac_ns[64], ac_msg[500], ac_sel[48], ac_sel_ns[64], ac_arg_name[48], ac_arg_ns[64];
static int ac_n, ac_role, ac_kind, ac_arg_role, ac_del_pending;
static Acct ac_list[32];
static volatile int ac_running, ac_done;

static void *ac_thread(void *arg)
{
	(void)arg;
	Cluster *c = cc();
	char err[400] = "";
	if (ac_kind == 2) {
		if (acct_create(c, ac_arg_name, ac_arg_role, ac_arg_ns, err, sizeof err)) snprintf(ac_msg, sizeof ac_msg, "%s", err);
		else snprintf(ac_msg, sizeof ac_msg, _("已建立帳號 %s；按它旁邊的「管理」→「匯出 kubeconfig」"), ac_arg_name);
	} else if (ac_kind == 3) {
		char path[900];
		int tries = 0, rc;
		while ((rc = acct_export(c, ac_arg_name, path, sizeof path, err, sizeof err)) && ++tries < 8) sleep(2);
		if (rc) snprintf(ac_msg, sizeof ac_msg, "%s", err);
		else snprintf(ac_msg, sizeof ac_msg, _("kubeconfig 存在 %s（只有你能讀；拿到它的人就有這個帳號的權限，請小心交給對方）"), path);
	} else if (ac_kind == 4) {
		if (acct_delete(c, ac_arg_name, ac_arg_ns)) snprintf(ac_msg, sizeof ac_msg, "%s", _("刪不掉這個帳號"));
		else snprintf(ac_msg, sizeof ac_msg, _("已刪除帳號 %s（它的 kubeconfig 立刻失效）"), ac_arg_name);
	}
	Acct tmp[32];
	int n = acct_list(c, tmp, 32);
	memcpy(ac_list, tmp, sizeof tmp);
	ac_n = n;
	ac_running = 0;
	ac_done = 1;
	return NULL;
}

static void ac_start(int kind, const char *name, int role, const char *ns)
{
	if (ac_running) return;
	ac_kind = kind;
	snprintf(ac_arg_name, sizeof ac_arg_name, "%s", name);
	snprintf(ac_arg_ns, sizeof ac_arg_ns, "%s", ns);
	ac_arg_role = role;
	ac_running = 1; ac_done = 0;
	pthread_t th;
	if (pthread_create(&th, NULL, ac_thread, NULL) == 0) pthread_detach(th); else ac_running = 0;
}

static void access_enter(PmUI *u)
{
	ac_msg[0] = 0; ac_sel[0] = 0; ac_del_pending = 0;
	ac_start(1, "", 0, "");
	go(u, P_ACCESS);
}

static void build_access(PmUI *u)
{
	Cluster *c = cc();
	if (!c) { go(u, P_HOME); return; }
	if (dash_back(u, c->name, P_DASH)) return;
	pm_ui_title(u, _("帳號與權限"), c->name);
	pm_ui_hero(u, PM_CHK_INFO, _("給同事或工具一份有限的權限"), _("每個帳號一份 kubeconfig；可以只看、可以改、或管理員，範圍是一個命名空間或整個叢集"), NULL);
	if (ac_running) { pm_ui_info(u, _("處理中…"), NULL); return; }
	if (ac_n) {
		pm_ui_group(u, _("帳號"));
		for (int i = 0; i < ac_n; i++) {
			char d[200];
			snprintf(d, sizeof d, _("%s　範圍：%s"), acct_role_label(ac_list[i].role), ac_list[i].ns[0] ? ac_list[i].ns : _("整個叢集"));
			if (pm_ui_status(u, PM_CHK_OK, ac_list[i].name, d, NULL, _("管理"))) {
				snprintf(ac_sel, sizeof ac_sel, "%s", ac_list[i].name);
				snprintf(ac_sel_ns, sizeof ac_sel_ns, "%s", ac_list[i].ns);
				ac_del_pending = 0;
			}
		}
		pm_ui_end(u);
	}
	if (ac_sel[0]) {
		char q[200];
		snprintf(q, sizeof q, _("帳號 %s"), ac_sel);
		pm_ui_status(u, ac_del_pending ? PM_CHK_WARN : PM_CHK_INFO, q, ac_del_pending ? _("刪掉後它的 kubeconfig 立刻失效，確定嗎？") : _("匯出 kubeconfig 給對方；或刪除這個帳號"), NULL, NULL);
		if (ac_del_pending) {
			const char *btn[] = { _("取消"), _("刪除帳號") };
			int b = pm_ui_buttons(u, btn, 2, -1);
			if (b == 0) ac_del_pending = 0;
			else if (b == 1) { ac_del_pending = 0; char nm[48], ns[64]; snprintf(nm, sizeof nm, "%s", ac_sel); snprintf(ns, sizeof ns, "%s", ac_sel_ns); ac_sel[0] = 0; ac_start(4, nm, 0, ns); }
		} else {
			const char *btn[] = { _("收起"), _("刪除"), _("匯出 kubeconfig") };
			int b = pm_ui_buttons(u, btn, 3, 2);
			if (b == 0) ac_sel[0] = 0;
			else if (b == 1) ac_del_pending = 1;
			else if (b == 2) ac_start(3, ac_sel, 0, "");
		}
		pm_ui_space(u, 16);
	}
	pm_ui_group(u, _("新增帳號"));
	pm_ui_entry(u, _("名稱（小寫英文、數字、-）"), ac_name, sizeof ac_name, 0);
	const char *ro[] = { acct_role_label("view"), acct_role_label("edit"), acct_role_label("admin") };
	pm_ui_choice(u, _("權限"), ro, 3, &ac_role);
	pm_ui_entry(u, _("命名空間（留空＝整個叢集）"), ac_ns, sizeof ac_ns, 0);
	if (pm_ui_button(u, _("建好之後可以匯出 kubeconfig"), _("建立"))) {
		if (!ac_name[0]) snprintf(ac_msg, sizeof ac_msg, "%s", _("請先填帳號名稱"));
		else { ac_msg[0] = 0; ac_start(2, ac_name, ac_role, ac_ns); ac_name[0] = 0; }
	}
	pm_ui_end(u);
	pm_ui_note(u, _("帳號是 pomelo-users 命名空間裡的 ServiceAccount，權限用 Kubernetes 內建的 view／edit／admin 角色綁定；整個叢集的管理員是 cluster-admin。全部是標準物件，kubectl 看得到、也能自己改。"));
	if (ac_msg[0]) pm_ui_note(u, ac_msg);
}

/* ------------------------------------------------------------------ */
/* GitOps                                                                */
/* ------------------------------------------------------------------ */
static char gi_url[300], gi_branch[64], gi_path[120], gi_msg[600];
static int gi_auto;
static volatile int gi_running, gi_done;
static int gi_force;

static void *gi_thread(void *arg)
{
	(void)arg;
	Cluster *c = cc();
	char msg[600];
	gitops_sync(c, gi_force, msg, sizeof msg);
	snprintf(gi_msg, sizeof gi_msg, "%s", msg);
	gi_running = 0;
	gi_done = 1;
	return NULL;
}

static void gitops_enter(PmUI *u)
{
	Cluster *c = cc();
	snprintf(gi_url, sizeof gi_url, "%s", c->git_url);
	snprintf(gi_branch, sizeof gi_branch, "%s", c->git_branch);
	snprintf(gi_path, sizeof gi_path, "%s", c->git_path);
	gi_auto = c->git_auto;
	gi_msg[0] = 0;
	go(u, P_GITOPS);
}

static void gitops_save(Cluster *c)
{
	if (strcmp(c->git_url, gi_url)) c->git_commit[0] = 0;
	snprintf(c->git_url, sizeof c->git_url, "%s", gi_url);
	snprintf(c->git_branch, sizeof c->git_branch, "%s", gi_branch);
	snprintf(c->git_path, sizeof c->git_path, "%s", gi_path);
	c->git_auto = gi_auto;
	clusters_save();
}

static void build_gitops(PmUI *u)
{
	Cluster *c = cc();
	if (!c) { go(u, P_HOME); return; }
	if (dash_back(u, c->name, P_DASH)) return;
	pm_ui_title(u, "GitOps", c->name);
	if (gi_running) pm_ui_hero(u, PM_CHK_SKIP, _("正在同步…"), _("抓倉庫、套用到叢集"), NULL);
	else if (c->git_time) {
		char sub[300], t[100];
		struct tm tmv;
		time_t tt = c->git_time;
		localtime_r(&tt, &tmv);
		strftime(t, sizeof t, "%Y-%m-%d %H:%M", &tmv);
		snprintf(sub, sizeof sub, _("上次同步：%s　%s"), t, c->git_msg);
		pm_ui_hero(u, PM_CHK_OK, _("叢集跟著 Git 倉庫走"), sub, NULL);
	} else pm_ui_hero(u, PM_CHK_INFO, _("讓叢集跟著 Git 倉庫走"), _("把部署檔放在 Git，改了就同步到叢集；有紀錄、可以回復"), NULL);
	pm_ui_group(u, _("倉庫"));
	pm_ui_entry(u, _("倉庫網址"), gi_url, sizeof gi_url, 0);
	pm_ui_entry(u, _("分支（留空＝預設分支）"), gi_branch, sizeof gi_branch, 0);
	pm_ui_entry(u, _("資料夾（留空＝整個倉庫）"), gi_path, sizeof gi_path, 0);
	pm_ui_switch(u, _("自動同步（背景監看每 5 分鐘看一次，有新的提交才套用）"), &gi_auto);
	pm_ui_end(u);
	if (!gi_running) {
		const char *btn[] = { _("儲存設定"), _("儲存並立即同步") };
		int b = pm_ui_buttons(u, btn, 2, 1);
		if (b == 0) { gitops_save(c); snprintf(gi_msg, sizeof gi_msg, "%s", _("已儲存")); }
		else if (b == 1) {
			if (!gi_url[0]) snprintf(gi_msg, sizeof gi_msg, "%s", _("請先填倉庫網址"));
			else { gitops_save(c); gi_msg[0] = 0; gi_force = 1; gi_running = 1; pthread_t th; if (pthread_create(&th, NULL, gi_thread, NULL) == 0) pthread_detach(th); else gi_running = 0; }
		}
	}
	pm_ui_space(u, 24);
	pm_ui_note(u, _("倉庫裡放標準的 Kubernetes YAML（可以分很多檔、放子資料夾）；有 kustomization.yaml 就用 kustomize。私有倉庫：網址寫成 https://帳號:token@主機/…，或用 SSH 網址（要先把這台電腦的 SSH 金鑰加到倉庫）。同步只會新增與更新，不會刪掉倉庫裡已經拿掉的東西。"));
	if (gi_msg[0]) pm_ui_note(u, gi_msg);
}

/* ------------------------------------------------------------------ */
/* 主迴圈                                                                */
/* ------------------------------------------------------------------ */
#include "overview.c"

static void make_icons(void)
{
	static int done;
	if (done) return;
	done = 1;
	pm_check_icons();
	struct { const char *name; unsigned a, b; int shape; } ic[] = {
		{ "@cluster", 0x4a78f5, 0x2245b3, 0 }, { "@one", 0x3ccf7a, 0x1e9e55, 1 }, { "@many", 0x4a78f5, 0x2245b3, 2 },
		{ "@k-node", 0x6b7bff, 0x4148d6, 3 }, { "@k-pod", 0x3ccf7a, 0x1e9e55, 4 }, { "@k-work", 0xff9f43, 0xd97a16, 5 },
		{ "@k-svc", 0x4aa3ff, 0x0a6fe0, 6 }, { "@k-pvc", 0xb08968, 0x8a6442, 7 }, { "@k-event", 0xff6b81, 0xe03157, 8 }, { "@k-app", 0x9b59b6, 0x6c3483, 9 }, { "@k-ops", 0x34495e, 0x1b2631, 10 }, { "@k-key", 0xe6a23c, 0xb97a14, 11 }, { "@k-git", 0xf05133, 0xb83a20, 12 },
	};
	for (size_t i = 0; i < LEN(ic); i++) {
		cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 56, 56);
		cairo_t *cr = cairo_create(s);
		cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, 56);
		cairo_pattern_add_color_stop_rgb(g, 0, ((ic[i].a >> 16) & 255) / 255.0, ((ic[i].a >> 8) & 255) / 255.0, (ic[i].a & 255) / 255.0);
		cairo_pattern_add_color_stop_rgb(g, 1, ((ic[i].b >> 16) & 255) / 255.0, ((ic[i].b >> 8) & 255) / 255.0, (ic[i].b & 255) / 255.0);
		pm_rrect(cr, 2, 2, 52, 52, 13, 13);
		cairo_set_source(cr, g);
		cairo_fill(cr);
		cairo_pattern_destroy(g);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_set_line_width(cr, 3);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		switch (ic[i].shape) {
		case 0:   /* 三個點連成三角 */
			cairo_arc(cr, 28, 16, 4.5, 0, 2 * M_PI); cairo_fill(cr); cairo_arc(cr, 17, 38, 4.5, 0, 2 * M_PI); cairo_fill(cr); cairo_arc(cr, 39, 38, 4.5, 0, 2 * M_PI); cairo_fill(cr);
			cairo_move_to(cr, 28, 16); cairo_line_to(cr, 17, 38); cairo_line_to(cr, 39, 38); cairo_close_path(cr); cairo_stroke(cr); break;
		case 1:   /* 一台電腦 */
			pm_rrect(cr, 13, 15, 30, 20, 3, 3); cairo_stroke(cr); cairo_move_to(cr, 20, 41); cairo_line_to(cr, 36, 41); cairo_stroke(cr); break;
		case 2:   /* 三台 */
			pm_rrect(cr, 9, 20, 14, 10, 2, 2); cairo_stroke(cr); pm_rrect(cr, 33, 20, 14, 10, 2, 2); cairo_stroke(cr); pm_rrect(cr, 21, 34, 14, 10, 2, 2); cairo_stroke(cr);
			cairo_move_to(cr, 23, 25); cairo_line_to(cr, 33, 25); cairo_stroke(cr); break;
		case 3:   /* 節點：伺服器 */
			pm_rrect(cr, 14, 13, 28, 12, 3, 3); cairo_stroke(cr); pm_rrect(cr, 14, 31, 28, 12, 3, 3); cairo_stroke(cr); cairo_arc(cr, 20, 19, 2, 0, 2 * M_PI); cairo_fill(cr); cairo_arc(cr, 20, 37, 2, 0, 2 * M_PI); cairo_fill(cr); break;
		case 4:   /* Pod：六角 */
			for (int k = 0; k < 6; k++) { double b = k * M_PI / 3 - M_PI / 6; if (k == 0) cairo_move_to(cr, 28 + 15 * cos(b), 28 + 15 * sin(b)); else cairo_line_to(cr, 28 + 15 * cos(b), 28 + 15 * sin(b)); }
			cairo_close_path(cr); cairo_stroke(cr); break;
		case 5:   /* 工作負載：疊起來的方塊 */
			pm_rrect(cr, 12, 24, 20, 18, 3, 3); cairo_stroke(cr); pm_rrect(cr, 22, 14, 20, 18, 3, 3); cairo_stroke(cr); break;
		case 6:   /* 服務：地球 */
			cairo_arc(cr, 28, 28, 14, 0, 2 * M_PI); cairo_stroke(cr); cairo_move_to(cr, 14, 28); cairo_line_to(cr, 42, 28); cairo_stroke(cr);
			cairo_save(cr); cairo_translate(cr, 28, 28); cairo_scale(cr, 0.45, 1); cairo_arc(cr, 0, 0, 14, 0, 2 * M_PI); cairo_restore(cr); cairo_stroke(cr); break;
		case 7:   /* 儲存：圓柱 */
			cairo_save(cr); cairo_translate(cr, 28, 17); cairo_scale(cr, 1, 0.4); cairo_arc(cr, 0, 0, 13, 0, 2 * M_PI); cairo_restore(cr); cairo_stroke(cr);
			cairo_move_to(cr, 15, 17); cairo_line_to(cr, 15, 39); cairo_stroke(cr); cairo_move_to(cr, 41, 17); cairo_line_to(cr, 41, 39); cairo_stroke(cr);
			cairo_save(cr); cairo_translate(cr, 28, 39); cairo_scale(cr, 1, 0.4); cairo_arc(cr, 0, 0, 13, 0, M_PI); cairo_restore(cr); cairo_stroke(cr); break;
		case 8:   /* 事件：驚嘆號 */
			cairo_move_to(cr, 28, 14); cairo_line_to(cr, 28, 32); cairo_stroke(cr); cairo_arc(cr, 28, 41, 2.5, 0, 2 * M_PI); cairo_fill(cr); break;
		case 10:  /* 維運：盾牌＋勾 */
			cairo_move_to(cr, 28, 12); cairo_line_to(cr, 41, 17); cairo_curve_to(cr, 41, 32, 36, 40, 28, 45); cairo_curve_to(cr, 20, 40, 15, 32, 15, 17); cairo_close_path(cr); cairo_stroke(cr);
			cairo_move_to(cr, 21, 28); cairo_line_to(cr, 26, 33); cairo_line_to(cr, 35, 22); cairo_stroke(cr); break;
		case 11:  /* 帳號：鑰匙 */
			cairo_arc(cr, 20, 28, 7, 0, 2 * M_PI); cairo_stroke(cr); cairo_move_to(cr, 27, 28); cairo_line_to(cr, 44, 28); cairo_stroke(cr);
			cairo_move_to(cr, 37, 28); cairo_line_to(cr, 37, 35); cairo_stroke(cr); cairo_move_to(cr, 44, 28); cairo_line_to(cr, 44, 35); cairo_stroke(cr); break;
		case 12:  /* GitOps：分支 */
			cairo_move_to(cr, 20, 14); cairo_line_to(cr, 20, 42); cairo_stroke(cr);
			cairo_arc(cr, 20, 14, 4, 0, 2 * M_PI); cairo_fill(cr); cairo_arc(cr, 20, 42, 4, 0, 2 * M_PI); cairo_fill(cr); cairo_arc(cr, 38, 22, 4, 0, 2 * M_PI); cairo_fill(cr);
			cairo_move_to(cr, 38, 22); cairo_curve_to(cr, 38, 32, 20, 30, 20, 38); cairo_stroke(cr); break;
		default:  /* 應用：四個小方格 */
			pm_rrect(cr, 14, 14, 12, 12, 3, 3); cairo_fill(cr); pm_rrect(cr, 30, 14, 12, 12, 3, 3); cairo_fill(cr); pm_rrect(cr, 14, 30, 12, 12, 3, 3); cairo_fill(cr); pm_rrect(cr, 30, 30, 12, 12, 3, 3); cairo_stroke(cr); break;
		}
		cairo_destroy(cr);
		pm_ui_add_icon(ic[i].name, s);
	}
}

static void build(PmUI *u)
{
	make_icons();
	switch (page) {
	case P_HOME: build_home(u); break;
	case P_WIZ: build_wiz(u); break;
	case P_DASH: build_dash(u); break;
	case P_NODES: build_nodes(u); break;
	case P_PODS: build_pods(u); break;
	case P_POD: build_pod(u); break;
	case P_WORK: build_work(u); break;
	case P_SVC: build_svc(u); break;
	case P_STORAGE: build_storage(u); break;
	case P_EVENTS: build_events(u); break;
	case P_APPLY: build_apply(u); break;
	case P_CARD: build_card(u); break;
	case P_APPS: build_apps(u); break;
	case P_APP_FORM: build_app_form(u); break;
	case P_ADDNODE: build_addnode(u); break;
	case P_OPS: build_ops(u); break;
	case P_ACCESS: build_access(u); break;
	case P_GITOPS: build_gitops(u); break;
	case P_OVERVIEW: build_overview(u); break;
	case P_APPD: build_appd(u); break;
	case P_OVFORM: build_ovform(u); break;
	case P_OVTASK: build_ovtask(u); break;
	}
}

static void tick(PmUI *u)
{
	int redraw = 0;
	static int was_running, was_probing;
	if (page == P_WIZ && (probing || dep_running)) redraw = 1;
	if ((was_running && !dep_running) || (was_probing && !probing)) redraw = 1;   /* 剛結束：再畫一次才看得到結果 */
	was_running = dep_running; was_probing = probing;
	if (probe_done) { probe_done = 0; redraw = 1; }
	if (page == P_WIZ && wiz_step == 4 && dep_finished && !wiz_registered) { wiz_register(); redraw = 1; }
	if (kube_poll()) {
		redraw = 1;
		Cluster *cn = cc();
		if (cn && kst.ok) alerts_notify(cn, &kst, cert_days_cached(cn, 0));   /* 新出現的問題跳通知（同一個問題不重複） */
	}
	if (ops_job_running || ops_latest_busy) redraw = 1;
	if (ovt_running || ovt_done || detail_poll()) { redraw = 1; ovt_done = 0; }
	if (ops_job_done) { ops_job_done = 0; redraw = 1; if (cc()) backups_refresh(cc()); }
	if (ac_done) { ac_done = 0; redraw = 1; }
	if (del_wake || del_running || del_done) { del_wake = 0; redraw = 1; }
	if (hs_done) { hs_done = 0; redraw = 1; }
	if (page == P_HOME && ncl && !hs_running && (!hs_last || pm_now_ms() - hs_last > 30000) && !start_refresh_pending) hs_start();
	if (gi_done) { gi_done = 0; redraw = 1; }
	if (dl_done) { dl_done = 0; redraw = 1; if (cc() && !dl_err[0]) kube_refresh_start(cc()); }
	if (rm_running) redraw = 1;
	if (rm_done) { remove_finish(u); redraw = 1; }
	if (add_probing || rmn_running || tok_running || (page == P_ADDNODE && dep_running) || (page == P_OPS && dep_running) || (page == P_OPS && ops_job_running) || (page == P_ACCESS && ac_running) || (page == P_GITOPS && gi_running)) redraw = 1;
	if (rmn_done) { rmnode_finish(u); redraw = 1; }
	if (page == P_ADDNODE && add_stage == 3 && !dep_running && (dep_finished || dep_failed)) { static int done_once; if (!done_once) { done_once = 1; if (dep_finished) clusters_save(); redraw = 1; } if (dep_running) done_once = 0; }
	if (start_refresh_pending && cc() && (k3s_local() || getenv("POMELO_CLUSTER_KUBECTL"))) { start_refresh_pending = 0; kube_refresh_start(cc()); last_refresh = pm_now_ms(); }
	Cluster *c = cc();
	if (c && page >= P_DASH && !kube_busy && (k3s_local() || getenv("POMELO_CLUSTER_KUBECTL")) && pm_now_ms() - last_refresh > 6000) { kube_refresh_start(c); last_refresh = pm_now_ms(); }
	if (!captures_running) while (waitpid(-1, NULL, WNOHANG) > 0) ;   /* 回收 pm_spawn 出去的（終端機、瀏覽器） */
	if (redraw) pm_ui_redraw(u);
}

/* ------------------------------------------------------------------ */
/* 命令列                                                                */
/* ------------------------------------------------------------------ */

/* 等部署引擎做完，順便把新的日誌印出來 */
static void cli_wait_deploy(void)
{
	int shown = 0;
	for (;;) {
		pthread_mutex_lock(&dep_mu);
		int len = dep_loglen;
		if (len > shown) { fwrite(dep_log + shown, 1, len - shown, stdout); shown = len; fflush(stdout); }
		else if (len < shown) shown = len;   /* 日誌滿了被截掉前半 */
		pthread_mutex_unlock(&dep_mu);
		if (!dep_running) break;
		usleep(300000);
	}
	pthread_mutex_lock(&dep_mu);
	if (dep_loglen > shown) { fwrite(dep_log + shown, 1, dep_loglen - shown, stdout); fflush(stdout); }
	pthread_mutex_unlock(&dep_mu);
}

static int have_kubectl(void) { return k3s_local() != NULL || (getenv("POMELO_CLUSTER_KUBECTL") && *getenv("POMELO_CLUSTER_KUBECTL")); }

/* 一個叢集的狀況（給小柚與終端機用）：節點、Pod、告警、憑證 */
static int cmd_status(Cluster *c)
{
	if (!have_kubectl()) {
		printf(_("叢集「%s」（k3s %s）：\n"), c->name, c->version[0] ? c->version : "?");
		puts(_("這台電腦還沒有 kubectl（k3s 執行檔）：打開「容器叢集」第一次連線時會先下載。"));
		return 1;
	}
	kube_cluster = c;
	kube_thread(NULL);
	KState *s = &kst_new;
	printf(_("叢集「%s」（k3s %s）：\n"), c->name, c->version[0] ? c->version : (s->version[0] ? s->version : "?"));
	if (!s->ok) { printf(_("連不上：%s\n"), s->err); return 1; }
	int days = cert_days_cached(c, 1), ready = 0;
	for (int i = 0; i < s->nnode; i++) ready += s->node[i].ready;
	printf(_("%d／%d 個節點 Ready，%d 個 Pod，%d 個工作負載\n"), ready, s->nnode, s->npod, s->nwork);
	if (days >= 0) printf(_("連線憑證還有 %d 天到期\n"), days);
	Alert al[64];
	int nal = alerts_from(s, c, days, al, 64);
	if (!nal) puts(_("沒有發現問題"));
	else { puts(_("需要注意的：")); for (int i = 0; i < nal; i++) printf("・%s\n", al[i].text); }
	return 0;
}

/* 背景監看（systemd --user 的 timer 每 5 分鐘叫一次）：每個叢集看一下，新的問題跳通知 */
static int cmd_watch(void)
{
	if (!have_kubectl()) return 0;
	alerts_skip_api = 1;
	for (int k = 0; k < ncl; k++) {
		Cluster *c = &clusters[k];
		if (!c->kubeconfig[0] || access(c->kubeconfig, R_OK)) continue;
		kube_cluster = c;
		kube_thread(NULL);
		if (kst_new.ok) alerts_notify(c, &kst_new, cert_days_cached(c, 1));
		if (c->git_auto && c->git_url[0]) {   /* GitOps 自動同步：有新 commit 才套用；失敗只通知一次 */
			char msg[600], old[200];
			snprintf(old, sizeof old, "%s", c->git_msg);
			if (gitops_sync(c, 0, msg, sizeof msg) && strcmp(msg, old)) {
				notify_send(c->name, msg);
				snprintf(c->git_msg, sizeof c->git_msg, "%s", msg);
				clusters_save();
			}
		}
	}
	return 0;
}

static int cli(int argc, char **argv)
{
	setlocale(LC_ALL, "");
	clusters_load();
	const char *name = NULL;
	int i = 1;
	if (i + 1 < argc && !strcmp(argv[i], "--cluster")) { name = argv[i + 1]; i += 2; }
	if (i >= argc) return 2;
	const char *cmd = argv[i];
	if (!strcmp(cmd, "probe") && i + 1 < argc) {
		Node n;
		memset(&n, 0, sizeof n);
		snprintf(n.host, sizeof n.host, "%s", argv[i + 1]);
		snprintf(n.user, sizeof n.user, "%s", i + 2 < argc ? argv[i + 2] : "root");
		n.port = 22;
		if (!strcmp(n.host, "localhost") || !strcmp(n.host, "local")) n.local = 1;
		const char *pw = getenv("POMELO_CLUSTER_PW");   /* 測試用：第一次連線的密碼 */
		if (pw) snprintf(n.pw, sizeof n.pw, "%s", pw);
		node_probe(&n);
		char s[300];
		if (n.ok != 3) node_summary(&n, s, sizeof s); else snprintf(s, sizeof s, "%s", n.err);
		printf("%s\t%s\t%s\n", n.host, n.ok == 1 ? _("正常") : n.ok == 2 ? _("提醒") : _("不行"), n.ok == 2 ? n.err : s);
		return n.ok == 3;
	}
	if (!strcmp(cmd, "watch")) return cmd_watch();
	if (!strcmp(cmd, "import") && i + 1 < argc) {
		char err[300] = "";
		int idx = import_kubeconfig_file(argv[i + 1], i + 2 < argc ? argv[i + 2] : NULL, err, sizeof err);
		if (idx < 0) { fprintf(stderr, "%s\n", err); return 1; }
		printf(_("已匯入叢集「%s」\n"), clusters[idx].name);
		if (err[0]) printf("%s\n", err);
		return 0;
	}
	if (!strcmp(cmd, "bundle") && i + 1 < argc) {
		char msg[600];
		int rc = bundle_make(argv[i + 1], i + 2 < argc ? argv[i + 2] : NULL, msg, sizeof msg);
		fputs(dep_log, stdout);
		if (rc) fprintf(stderr, "%s\n", msg); else puts(msg);
		return rc ? 1 : 0;
	}
	if (!strcmp(cmd, "bundle-import") && i + 1 < argc) {
		char msg[600];
		int rc = bundle_import(argv[i + 1], msg, sizeof msg);
		if (rc) fprintf(stderr, "%s\n", msg); else puts(msg);
		return rc ? 1 : 0;
	}
	if (!strcmp(cmd, "status")) {
		int any = 0, rc = 0;
		for (int k = 0; k < ncl; k++) if (!name || !strcmp(clusters[k].name, name)) { any = 1; rc |= cmd_status(&clusters[k]); }
		if (!any) { fprintf(stderr, "%s\n", ncl ? _("沒有這個叢集") : _("還沒有叢集（打開「容器叢集」建立一個）")); return 1; }
		return rc;
	}
	Cluster *c = NULL;
	for (int k = 0; k < ncl; k++) if (!name || !strcmp(clusters[k].name, name)) { c = &clusters[k]; break; }
	if (!c) { fprintf(stderr, "%s\n", _("沒有這個叢集")); return 1; }
	if (!strcmp(cmd, "accounts")) {
		Acct a[32];
		int n = acct_list(c, a, 32);
		for (int k = 0; k < n; k++) printf("%s\t%s\t%s\n", a[k].name, a[k].role, a[k].ns[0] ? a[k].ns : "*");
		return 0;
	}
	if (!strcmp(cmd, "account-add") && i + 2 < argc) {
		int role = -1;
		for (int k = 0; k < 3; k++) if (!strcmp(ACCT_ROLES[k], argv[i + 2])) role = k;
		char err[300] = "";
		if (role < 0) { fprintf(stderr, "role: view|edit|admin\n"); return 2; }
		if (acct_create(c, argv[i + 1], role, i + 3 < argc && strcmp(argv[i + 3], "*") ? argv[i + 3] : "", err, sizeof err)) { fprintf(stderr, "%s\n", err); return 1; }
		printf(_("已建立帳號 %s\n"), argv[i + 1]);
		return 0;
	}
	if (!strcmp(cmd, "account-kubeconfig") && i + 1 < argc) {
		char path[900], err[300] = "";
		int tries = 0, rc;
		while ((rc = acct_export(c, argv[i + 1], path, sizeof path, err, sizeof err)) && ++tries < 10) sleep(2);
		if (rc) { fprintf(stderr, "%s\n", err); return 1; }
		puts(path);
		return 0;
	}
	if (!strcmp(cmd, "account-del") && i + 1 < argc) {
		Acct a[32];
		int n = acct_list(c, a, 32);
		const char *ns = "";
		for (int k = 0; k < n; k++) if (!strcmp(a[k].name, argv[i + 1])) ns = a[k].ns;
		if (acct_delete(c, argv[i + 1], ns)) { fprintf(stderr, "%s\n", _("刪不掉")); return 1; }
		printf(_("已刪除帳號 %s\n"), argv[i + 1]);
		return 0;
	}
	if (!strcmp(cmd, "gitops-set") && i + 1 < argc) {
		snprintf(c->git_url, sizeof c->git_url, "%s", argv[i + 1]);
		snprintf(c->git_branch, sizeof c->git_branch, "%s", i + 2 < argc ? argv[i + 2] : "");
		snprintf(c->git_path, sizeof c->git_path, "%s", i + 3 < argc ? argv[i + 3] : "");
		c->git_commit[0] = 0;
		clusters_save();
		puts(_("已儲存"));
		return 0;
	}
	if (!strcmp(cmd, "gitops-auto") && i + 1 < argc) {
		c->git_auto = !strcmp(argv[i + 1], "on");
		clusters_save();
		return 0;
	}
	if (!strcmp(cmd, "gitops-sync")) {
		char msg[600];
		int force = i + 1 < argc && !strcmp(argv[i + 1], "--force");
		int rc = gitops_sync(c, force, msg, sizeof msg);
		if (rc) fprintf(stderr, "%s\n", msg); else puts(msg);
		return rc ? 1 : 0;
	}
	if (!strcmp(cmd, "gitops")) {
		char show[300];
		git_url_show(c->git_url, show, sizeof show);
		printf("url\t%s\nbranch\t%s\npath\t%s\nauto\t%d\ncommit\t%s\nlast\t%s\n", show, c->git_branch, c->git_path, c->git_auto, c->git_commit, c->git_msg);
		return 0;
	}
	if (!strcmp(cmd, "backups")) {
		char names[16][40];
		int n = backups_list(c, names, 16);
		for (int k = 0; k < n; k++) printf("%s\n", names[k]);
		return 0;
	}
	if (!strcmp(cmd, "backup")) {
		char msg[600];
		const char *pw = getenv("POMELO_CLUSTER_PW");
		cur = (int)(c - clusters);
		int rc = backup_run(c, pw, msg, sizeof msg);
		puts(msg);
		return rc ? 1 : 0;
	}
	if (!strcmp(cmd, "restore") && i + 1 < argc) {
		char msg[600];
		const char *pw = getenv("POMELO_CLUSTER_PW");
		int rc = restore_run(c, argv[i + 1], pw, msg, sizeof msg);
		fputs(dep_log, stdout);
		puts(msg);
		return rc ? 1 : 0;
	}
	if (!strcmp(cmd, "cert")) {
		int d = cert_days_cached(c, 1);
		if (d < 0) { puts(_("看不到憑證到期日")); return 1; }
		printf(_("連線憑證還有 %d 天到期\n"), d);
		return 0;
	}
	if (!strcmp(cmd, "upgrade") || !strcmp(cmd, "renew-cert")) {
		/* 升級 k3s／更新憑證：逐台做，進度印出來；各台的 sudo 密碼用 POMELO_CLUSTER_PW */
		const char *pw = getenv("POMELO_CLUSTER_PW");
		for (int k = 0; k < c->nn; k++) if (!c->n[k].local && pw) snprintf(c->n[k].pw, sizeof c->n[k].pw, "%s", pw);
		dep_upgrade_mode = !strcmp(cmd, "upgrade") ? 1 : 2;
		deploy_start(c, 0);
		cli_wait_deploy();
		for (int k = 0; k < c->nn; k++) memset(c->n[k].pw, 0, sizeof c->n[k].pw);
		if (dep_failed) { fprintf(stderr, "%s\n", dcur >= 0 ? dsteps[dcur].err : "?"); return 1; }
		return 0;
	}
	if (!strcmp(cmd, "nodes") || !strcmp(cmd, "pods")) {
		kube_cluster = c;
		kube_thread(NULL);
		KState *s = &kst_new;
		if (!s->ok) { printf("%s: %s\n", c->name, s->err); return 1; }
		if (!strcmp(cmd, "nodes") || !strcmp(cmd, "status")) {
			for (int k = 0; k < s->nnode; k++) printf("%s\t%s\t%s\tCPU %d%%\t%s %d%%\t%d pods\n", s->node[k].name, s->node[k].ready ? "Ready" : "NotReady", s->node[k].roles, s->node[k].cpu_pct, _("記憶體"), s->node[k].mem_pct, s->node[k].pods);
		}
		if (!strcmp(cmd, "pods") || !strcmp(cmd, "status")) {
			for (int k = 0; k < s->npod; k++) {
				int lv; char txt[64];
				pod_level(&s->pod[k], &lv, txt, sizeof txt);
				if (!strcmp(cmd, "status") && (lv == PM_CHK_OK || lv == PM_CHK_SKIP)) continue;
				printf("%s/%s\t%s\t%d/%d\t%s %d\n", s->pod[k].ns, s->pod[k].name, txt, s->pod[k].ready, s->pod[k].total, _("重啟"), s->pod[k].restarts);
			}
		}
		if (!strcmp(cmd, "status")) printf("%s\n", s->warn_nodes + s->warn_pods + s->warn_pvc ? _("有狀況") : _("叢集運作正常"));
		return 0;
	}
	if (!strcmp(cmd, "yaml") && i + 1 < argc) {
		/* 印出型錄應用（或 custom）會套用的 YAML：yaml wordpress [名稱] / yaml custom 映像 埠 */
		cur = (int)(c - clusters);
		int sel = -1;
		for (size_t k = 0; k < LEN(APPS); k++) if (!strcmp(APPS[k].id, argv[i + 1])) sel = (int)k;
		if (sel < 0 && strcmp(argv[i + 1], "custom")) { fprintf(stderr, "%s\n", _("沒有這個應用")); return 2; }
		app_form_init(sel);
		if (sel < 0) { snprintf(app_form.image, sizeof app_form.image, "%s", i + 2 < argc ? argv[i + 2] : "docker.io/library/nginx:1.27-alpine"); if (i + 3 < argc) snprintf(app_form.port_s, sizeof app_form.port_s, "%s", argv[i + 3]); snprintf(app_form.path, sizeof app_form.path, "/data"); snprintf(app_form.env, sizeof app_form.env, "A=1;B=two words"); }
		else if (i + 2 < argc) { snprintf(app_form.name, sizeof app_form.name, "%s", argv[i + 2]); char slug[48]; app_slug(app_form.name, slug, sizeof slug); default_host(c, slug, app_form.host, sizeof app_form.host); }
		Buf b = { 0 };
		char ns[64];
		app_gen(&b, ns, sizeof ns);
		fputs(b.s ? b.s : "", stdout);
		free(b.s);
		return 0;
	}
	if (!strcmp(cmd, "apply") && i + 1 < argc) {
		char txt[262144] = "", err[300];
		if (!read_file(argv[i + 1], txt, sizeof txt)) { fprintf(stderr, "%s\n", _("讀不到這個檔案")); return 1; }
		if (kube_apply_text(c, txt, err, sizeof err)) { fprintf(stderr, "%s\n", err); return 1; }
		fputs(dep_log, stdout);
		return 0;
	}
	fprintf(stderr, "pomelo-cluster [--cluster NAME] nodes|pods|status|apply FILE|probe HOST [USER]\n");
	return 2;
}

int main(int argc, char *argv[])
{
	/* ssh 的 askpass：ssh 會把提示文字當第一個參數叫我們（SSH_ASKPASS 指到本程式） */
	if (getenv("POMELO_ASKPASS_FILE") && (argc == 2 || (argc > 1 && !strcmp(argv[1], "--askpass")))) return askpass_main();
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	ssize_t k = readlink("/proc/self/exe", self_exe, sizeof self_exe - 1);
	if (k > 0) self_exe[k] = 0; else snprintf(self_exe, sizeof self_exe, "pomelo-cluster");
	signal(SIGPIPE, SIG_IGN);
	pm_conf_load();
	/* 有指令字（nodes、status、watch…）就走命令列，否則開視窗 */
	static const char *const cli_cmds[] = { "nodes", "pods", "status", "probe", "yaml", "apply", "watch", "backup", "backups", "restore", "upgrade", "renew-cert", "cert", "import", "accounts", "account-add", "account-kubeconfig", "account-del", "gitops", "gitops-set", "gitops-sync", "gitops-auto", "bundle", "bundle-import", NULL };
	for (int i = 1; i < argc; i++) {
		if ((!strcmp(argv[i], "--cluster") || !strcmp(argv[i], "--page") || !strcmp(argv[i], "--app")) && i + 1 < argc) { i++; continue; }   /* 這些的值（例如 --page nodes）不是指令 */
		for (int k = 0; cli_cmds[k]; k++) if (!strcmp(argv[i], cli_cmds[k])) return cli(argc, argv);
	}
	clusters_load();
	/* 視窗的起始頁：--cluster 名稱 --page ops|apps|nodes|pods|dash　--app 應用代號（小柚「幫我部署 WordPress」用） */
	const char *want_cluster = NULL, *want_page = NULL, *want_app = NULL;
	for (int i = 1; i + 1 < argc; i++) {
		if (!strcmp(argv[i], "--cluster")) want_cluster = argv[i + 1];
		else if (!strcmp(argv[i], "--page")) want_page = argv[i + 1];
		else if (!strcmp(argv[i], "--app")) want_app = argv[i + 1];
	}
	if (want_page || want_app || want_cluster) {
		for (int k = 0; k < ncl; k++) if (!want_cluster || !strcmp(clusters[k].name, want_cluster)) { cur = k; break; }
		if (cur < 0 && ncl == 1) cur = 0;
		if (cur >= 0) start_refresh_pending = 1;   /* 第一次更新等視窗初始化好（tick）再開始：介面元件初始化時會改 SIGCHLD */
		if (cur >= 0 && want_app) {
			int sel = -2;
			for (size_t k = 0; k < LEN(APPS); k++) if (!strcmp(APPS[k].id, want_app)) sel = (int)k;
			if (!strcmp(want_app, "custom")) sel = -1;
			if (sel != -2) { app_form_init(sel); page = P_APP_FORM; }
		} else if (cur >= 0 && want_page) {
			if (!strcmp(want_page, "apps")) page = P_APPS;
			else if (!strcmp(want_page, "overview")) page = P_OVERVIEW;
			else if (!strcmp(want_page, "nodes")) page = P_NODES;
			else if (!strcmp(want_page, "pods")) page = P_PODS;
			else if (!strcmp(want_page, "dash")) page = P_DASH;
			else if (!strcmp(want_page, "work")) page = P_WORK;
			else if (!strcmp(want_page, "svc")) page = P_SVC;
			else if (!strcmp(want_page, "storage")) page = P_STORAGE;
			else if (!strcmp(want_page, "ops")) { ops_init(); page = P_OPS; }
			else if (!strcmp(want_page, "access")) { ac_start(1, "", 0, ""); page = P_ACCESS; }
			else if (!strcmp(want_page, "gitops")) { page = P_GITOPS; snprintf(gi_url, sizeof gi_url, "%s", clusters[cur].git_url); snprintf(gi_branch, sizeof gi_branch, "%s", clusters[cur].git_branch); snprintf(gi_path, sizeof gi_path, "%s", clusters[cur].git_path); gi_auto = clusters[cur].git_auto; }
		} else if (cur >= 0) page = P_DASH;
	}
	pm_ui_native = 1;   /* build()／tick() 沒有直接呼叫 X：Wayland 工作階段直接當原生程式 */
	return pm_ui_run(_("容器叢集"), "pomelo-cluster", 720, 760, build, tick, 250, icon);
}
