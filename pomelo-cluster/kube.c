/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kube.c — 跟叢集講話：用 k3s 內建的 kubectl（主控台快取裡的 k3s 執行檔），輸出 JSON 解析成畫面用的資料（被 pomelo-cluster.c #include）
 * 更新在背景執行緒做（kube_refresh_start），畫面每次重畫只讀快照。
 * 測試：POMELO_CLUSTER_KUBECTL＝假的 kubectl（收到跟 kubectl 一樣的參數） */

typedef struct { char name[80], roles[80], version[32], status[24]; int ready, cpu_pct, mem_pct, pods; double cpu_cores, mem_gb; char age[16]; } KNode;
typedef struct { char ns[64], name[128], phase[24], node[80], reason[48], image[200], owner[128]; int ready, total, restarts, cpu_m, mem_mi, has_use; long age_s; char claims[300]; } KPod;   /* owner：這個 Pod 屬於哪個工作負載；cpu_m／mem_mi：kubectl top 的即時用量 */
typedef struct { char kind[24], ns[64], name[128], image[200]; int ready, replicas; } KWork;
typedef struct { char ns[64], name[128], type[24], cluster_ip[48], ports[120], external[120]; } KSvc;
typedef struct { char ns[64], name[128], hosts[200]; } KIng;
typedef struct { char ns[64], type[16], reason[48], object[128], message[300]; long age_s; } KEvent;
typedef struct { char ns[64], name[128], status[24], size[24], sc[48]; int used; } KPvc;   /* used：有 Pod 掛著 */

#define KMAX 400
typedef struct {
	KNode node[MAXN * 2]; int nnode;
	KPod pod[KMAX]; int npod;
	KWork work[KMAX]; int nwork;
	KSvc svc[KMAX]; int nsvc;
	KIng ing[64]; int ning;
	KEvent ev[64]; int nev;
	KPvc pvc[64]; int npvc;
	char ns[64][64]; int nns;
	int ok;                     /* 連得上 */
	char err[200];
	long at;                    /* 更新時間 ms */
	int warn_nodes, warn_pods, warn_pvc;
	char version[32];
} KState;

static KState kst, kst_new;
static volatile int kube_busy, kube_ready;
static pthread_mutex_t kube_mu = PTHREAD_MUTEX_INITIALIZER;
static char kube_ns_filter[64];   /* 空＝全部 */

/* 執行 kubectl；args 是空白分隔的參數（沒有引號處理：不要放使用者輸入） */
static char *kube_run(const Cluster *c, const char *args, int *rc, int timeout_s)
{
	const char *fake = getenv("POMELO_CLUSTER_KUBECTL");
	const char *bin = fake && *fake ? fake : k3s_local();
	if (!bin) { if (rc) *rc = -1; return strdup(""); }
	char *argv[64];
	int k = 0;
	argv[k++] = (char *)bin;
	if (!fake || !*fake) argv[k++] = "kubectl";
	char buf[2048];
	snprintf(buf, sizeof buf, "%s", args);
	for (char *t = strtok(buf, " "); t && k < 62; t = strtok(NULL, " ")) argv[k++] = t;
	argv[k] = NULL;
	Out o = { 0 };
	int r = run_capture(argv, "", 0, out_line, &o, timeout_s, "KUBECONFIG", c->kubeconfig);
	if (rc) *rc = r;
	if (!o.s) o.s = strdup("");
	return o.s;
}

/* kubectl apply -f -（stdin 餵 YAML） */
static int kube_apply_text(const Cluster *c, const char *yaml, char *err, size_t en)
{
	const char *fake = getenv("POMELO_CLUSTER_KUBECTL");
	const char *bin = fake && *fake ? fake : k3s_local();
	if (!bin) { snprintf(err, en, "%s", _("主控台還沒有 kubectl（k3s 執行檔）")); return -1; }
	char *argv[8];
	int k = 0;
	argv[k++] = (char *)bin;
	if (!fake || !*fake) argv[k++] = "kubectl";
	argv[k++] = "--request-timeout=180s";   /* 預設 32 秒；慢的叢集（或剛重啟）光抓 API 定義就超過了 */
	argv[k++] = "apply"; argv[k++] = "-f"; argv[k++] = "-"; argv[k] = NULL;
	Out o = { 0 };
	int r = run_capture(argv, yaml, strlen(yaml), out_line, &o, 120, "KUBECONFIG", c->kubeconfig);
	for (char *p = o.s, *nx; p && *p; p = nx) { nx = strchr(p, '\n'); if (nx) *nx++ = 0; if (*p) dep_logf("%s", p); }
	if (r != 0) { const char *t = o.s ? o.s : ""; size_t tl = strlen(t); snprintf(err, en, _("kubectl apply 失敗：%.300s"), tl > 300 ? t + tl - 300 : t); }
	free(o.s);
	return r == 0 ? 0 : -1;
}

/* RFC3339 → 幾秒前 */
static long age_from(const char *ts)
{
	if (!ts || strlen(ts) < 19) return 0;
	struct tm tm;
	memset(&tm, 0, sizeof tm);
	if (!strptime(ts, "%Y-%m-%dT%H:%M:%S", &tm)) return 0;
	time_t t = timegm(&tm);
	long a = (long)(time(NULL) - t);
	return a < 0 ? 0 : a;
}

static void age_str(long s, char *out, size_t n)
{
	if (s < 60) snprintf(out, n, "%lds", s);
	else if (s < 3600) snprintf(out, n, "%ldm", s / 60);
	else if (s < 86400) snprintf(out, n, "%ldh", s / 3600);
	else snprintf(out, n, "%ldd", s / 86400);
}

/* 「500m」「2」→ 核心數；「8Gi」「8192Ki」「1024M」→ GB */
static double q_cpu(const char *s)
{
	if (!s) return 0;
	double v = atof(s);
	size_t l = strlen(s);
	if (l && s[l - 1] == 'm') return v / 1000;
	if (l && s[l - 1] == 'n') return v / 1e9;
	return v;
}
static double q_gb(const char *s)
{
	if (!s) return 0;
	double v = atof(s);
	const char *u = s + strspn(s, "0123456789.");
	if (!strcmp(u, "Ki")) return v / 1048576;
	if (!strcmp(u, "Mi")) return v / 1024;
	if (!strcmp(u, "Gi")) return v;
	if (!strcmp(u, "Ti")) return v * 1024;
	if (!strcmp(u, "k") || !strcmp(u, "K")) return v / 1e6;
	if (!strcmp(u, "M")) return v / 1e3;
	if (!strcmp(u, "G")) return v;
	return v / 1073741824.0;
}

static void parse_nodes(const Cluster *c, KState *s)
{
	int rc;
	char *o = kube_run(c, "get nodes -o json", &rc, 30);
	Js *j = js_parse(o);
	free(o);
	s->nnode = 0;
	Js *items = js_get(j, "items");
	for (Js *it = items ? items->kids : NULL; it && s->nnode < MAXN * 2; it = it->next) {
		KNode *n = &s->node[s->nnode];
		memset(n, 0, sizeof *n);
		Js *meta = js_get(it, "metadata"), *st = js_get(it, "status");
		snprintf(n->name, sizeof n->name, "%s", js_str(js_get(meta, "name"), "?"));
		Js *labels = js_get(meta, "labels");
		for (Js *l = labels ? labels->kids : NULL; l; l = l->next) {
			if (l->key && !strncmp(l->key, "pomelo.tw/role.", 15)) snprintf(n->roles + strlen(n->roles), sizeof n->roles - strlen(n->roles), "%s%s", n->roles[0] ? "、" : "", l->key + 15);
		}
		if (!n->roles[0]) {
			if (js_get(labels, "node-role.kubernetes.io/control-plane") || js_get(labels, "node-role.kubernetes.io/master")) snprintf(n->roles, sizeof n->roles, "server");
			else snprintf(n->roles, sizeof n->roles, "client");
		}
		Js *conds = js_get(st, "conditions");
		for (Js *cd = conds ? conds->kids : NULL; cd; cd = cd->next) {
			const char *ct = js_str(js_get(cd, "type"), "");
			if (!strcmp(ct, "Ready")) n->ready = !strcmp(js_str(js_get(cd, "status"), ""), "True");
			else if (!strcmp(js_str(js_get(cd, "status"), ""), "True") && (!strcmp(ct, "MemoryPressure") || !strcmp(ct, "DiskPressure") || !strcmp(ct, "PIDPressure") || !strcmp(ct, "NetworkUnavailable")))
				snprintf(n->status, sizeof n->status, "%s", ct);   /* 有壓力的那幾種才算狀況（EtcdIsVoter 這類是正常的） */
		}
		snprintf(n->version, sizeof n->version, "%s", js_str(js_get(js_get(st, "nodeInfo"), "kubeletVersion"), ""));
		Js *cap = js_get(st, "allocatable");
		n->cpu_cores = q_cpu(js_str(js_get(cap, "cpu"), "0"));
		n->mem_gb = q_gb(js_str(js_get(cap, "memory"), "0"));
		age_str(age_from(js_str(js_get(meta, "creationTimestamp"), "")), n->age, sizeof n->age);
		s->nnode++;
	}
	js_free(j);
	if (s->nnode && !s->version[0]) snprintf(s->version, sizeof s->version, "%s", s->node[0].version);
	/* 用量：kubectl top nodes */
	o = kube_run(c, "top nodes --no-headers", &rc, 30);
	for (char *p = o, *nx; p && *p; p = nx) {
		nx = strchr(p, '\n');
		if (nx) *nx++ = 0;
		char name[80], cpu[24], cpup[24], mem[24], memp[24];
		if (sscanf(p, "%79s %23s %23s %23s %23s", name, cpu, cpup, mem, memp) < 5) continue;
		for (int i = 0; i < s->nnode; i++) if (!strcmp(s->node[i].name, name)) { s->node[i].cpu_pct = atoi(cpup); s->node[i].mem_pct = atoi(memp); }
	}
	free(o);
}

static void parse_pods(const Cluster *c, KState *s)
{
	int rc;
	char *o = kube_run(c, "get pods -A -o json", &rc, 60);
	Js *j = js_parse(o);
	free(o);
	s->npod = 0;
	for (int i = 0; i < s->nnode; i++) s->node[i].pods = 0;
	Js *items = js_get(j, "items");
	for (Js *it = items ? items->kids : NULL; it && s->npod < KMAX; it = it->next) {
		KPod *p = &s->pod[s->npod];
		memset(p, 0, sizeof *p);
		Js *meta = js_get(it, "metadata"), *st = js_get(it, "status"), *spec = js_get(it, "spec");
		snprintf(p->ns, sizeof p->ns, "%s", js_str(js_get(meta, "namespace"), ""));
		snprintf(p->name, sizeof p->name, "%s", js_str(js_get(meta, "name"), "?"));
		snprintf(p->phase, sizeof p->phase, "%s", js_str(js_get(st, "phase"), ""));
		snprintf(p->node, sizeof p->node, "%s", js_str(js_get(spec, "nodeName"), ""));
		p->age_s = age_from(js_str(js_get(meta, "creationTimestamp"), ""));
		Js *cs = js_get(st, "containerStatuses");
		for (Js *k = cs ? cs->kids : NULL; k; k = k->next) {
			p->total++;
			if (js_num(js_get(k, "ready"), 0)) p->ready++;
			p->restarts += (int)js_num(js_get(k, "restartCount"), 0);
			Js *w = js_get(js_get(k, "state"), "waiting");
			if (w && !p->reason[0]) snprintf(p->reason, sizeof p->reason, "%s", js_str(js_get(w, "reason"), ""));
			Js *t = js_get(js_get(k, "state"), "terminated");
			if (t && !p->reason[0]) snprintf(p->reason, sizeof p->reason, "%s", js_str(js_get(t, "reason"), ""));
			if (!p->image[0]) snprintf(p->image, sizeof p->image, "%s", js_str(js_get(k, "image"), ""));
		}
		if (!p->total) {
			Js *conts = js_get(spec, "containers");
			for (Js *k = conts ? conts->kids : NULL; k; k = k->next) { p->total++; if (!p->image[0]) snprintf(p->image, sizeof p->image, "%s", js_str(js_get(k, "image"), "")); }
		}
		if (!p->reason[0] && js_get(st, "reason")) snprintf(p->reason, sizeof p->reason, "%s", js_str(js_get(st, "reason"), ""));
		Js *own = js_get(meta, "ownerReferences");
		if (own && own->kids) {
			const char *ok = js_str(js_get(own->kids, "kind"), ""), *on = js_str(js_get(own->kids, "name"), "");
			snprintf(p->owner, sizeof p->owner, "%s", on);
			if (!strcmp(ok, "ReplicaSet")) { char *dash = strrchr(p->owner, '-'); if (dash) *dash = 0; }   /* web-5d9f7c → web（Deployment） */
		}
		Js *vols = js_get(spec, "volumes");
		for (Js *v = vols ? vols->kids : NULL; v; v = v->next) {
			Js *pv = js_get(v, "persistentVolumeClaim");
			if (!pv) continue;
			size_t l = strlen(p->claims);
			snprintf(p->claims + l, sizeof p->claims - l, "%s,%s,", l ? "" : ",", js_str(js_get(pv, "claimName"), ""));
		}
		for (int i = 0; i < s->nnode; i++) if (!strcmp(s->node[i].name, p->node)) s->node[i].pods++;
		s->npod++;
	}
	js_free(j);
	/* 即時用量：kubectl top pods（沒有 metrics-server 就沒有，畫面上顯示「—」） */
	o = kube_run(c, "top pods -A --no-headers", &rc, 30);
	for (char *ln = o, *nx; ln && *ln; ln = nx) {
		nx = strchr(ln, '\n');
		if (nx) *nx++ = 0;
		char ns[64], name[128], cpu[24], mem[24];
		if (sscanf(ln, "%63s %127s %23s %23s", ns, name, cpu, mem) < 4) continue;
		for (int i = 0; i < s->npod; i++) {
			KPod *p = &s->pod[i];
			if (strcmp(p->ns, ns) || strcmp(p->name, name)) continue;
			p->cpu_m = (int)(q_cpu(cpu) * 1000 + 0.5);
			p->mem_mi = (int)(q_gb(mem) * 1024 + 0.5);
			p->has_use = 1;
			break;
		}
	}
	free(o);
}

static void parse_work_kind(const Cluster *c, KState *s, const char *kind, const char *args)
{
	int rc;
	char *o = kube_run(c, args, &rc, 60);
	Js *j = js_parse(o);
	free(o);
	Js *items = js_get(j, "items");
	for (Js *it = items ? items->kids : NULL; it && s->nwork < KMAX; it = it->next) {
		KWork *w = &s->work[s->nwork];
		memset(w, 0, sizeof *w);
		snprintf(w->kind, sizeof w->kind, "%s", kind);
		Js *meta = js_get(it, "metadata"), *st = js_get(it, "status"), *spec = js_get(it, "spec");
		snprintf(w->ns, sizeof w->ns, "%s", js_str(js_get(meta, "namespace"), ""));
		snprintf(w->name, sizeof w->name, "%s", js_str(js_get(meta, "name"), "?"));
		if (!strcmp(kind, "DaemonSet")) { w->replicas = (int)js_num(js_get(st, "desiredNumberScheduled"), 0); w->ready = (int)js_num(js_get(st, "numberReady"), 0); }
		else if (!strcmp(kind, "Job")) { w->replicas = (int)js_num(js_get(spec, "completions"), 1); w->ready = (int)js_num(js_get(st, "succeeded"), 0); }
		else { w->replicas = (int)js_num(js_get(spec, "replicas"), 0); w->ready = (int)js_num(js_get(st, "readyReplicas"), 0); }
		Js *tpl = js_get(js_get(js_get(spec, "template"), "spec"), "containers");
		if (tpl && tpl->kids) snprintf(w->image, sizeof w->image, "%s", js_str(js_get(tpl->kids, "image"), ""));
		s->nwork++;
	}
	js_free(j);
}

static void parse_services(const Cluster *c, KState *s)
{
	int rc;
	char *o = kube_run(c, "get services -A -o json", &rc, 60);
	Js *j = js_parse(o);
	free(o);
	s->nsvc = 0;
	Js *items = js_get(j, "items");
	for (Js *it = items ? items->kids : NULL; it && s->nsvc < KMAX; it = it->next) {
		KSvc *v = &s->svc[s->nsvc];
		memset(v, 0, sizeof *v);
		Js *meta = js_get(it, "metadata"), *spec = js_get(it, "spec"), *st = js_get(it, "status");
		snprintf(v->ns, sizeof v->ns, "%s", js_str(js_get(meta, "namespace"), ""));
		snprintf(v->name, sizeof v->name, "%s", js_str(js_get(meta, "name"), "?"));
		snprintf(v->type, sizeof v->type, "%s", js_str(js_get(spec, "type"), ""));
		snprintf(v->cluster_ip, sizeof v->cluster_ip, "%s", js_str(js_get(spec, "clusterIP"), ""));
		Js *ports = js_get(spec, "ports");
		for (Js *p = ports ? ports->kids : NULL; p; p = p->next) {
			int port = (int)js_num(js_get(p, "port"), 0), np = (int)js_num(js_get(p, "nodePort"), 0);
			size_t l = strlen(v->ports);
			if (np) snprintf(v->ports + l, sizeof v->ports - l, "%s%d:%d", l ? "、" : "", port, np);
			else snprintf(v->ports + l, sizeof v->ports - l, "%s%d", l ? "、" : "", port);
		}
		Js *ing = js_get(js_get(st, "loadBalancer"), "ingress");
		for (Js *p = ing ? ing->kids : NULL; p; p = p->next) {
			size_t l = strlen(v->external);
			snprintf(v->external + l, sizeof v->external - l, "%s%s", l ? "、" : "", js_str(js_get(p, "ip"), js_str(js_get(p, "hostname"), "")));
		}
		s->nsvc++;
	}
	js_free(j);
	o = kube_run(c, "get ingress -A -o json", &rc, 60);
	j = js_parse(o);
	free(o);
	s->ning = 0;
	items = js_get(j, "items");
	for (Js *it = items ? items->kids : NULL; it && s->ning < 64; it = it->next) {
		KIng *g = &s->ing[s->ning];
		memset(g, 0, sizeof *g);
		Js *meta = js_get(it, "metadata"), *spec = js_get(it, "spec");
		snprintf(g->ns, sizeof g->ns, "%s", js_str(js_get(meta, "namespace"), ""));
		snprintf(g->name, sizeof g->name, "%s", js_str(js_get(meta, "name"), "?"));
		Js *rules = js_get(spec, "rules");
		for (Js *r = rules ? rules->kids : NULL; r; r = r->next) {
			size_t l = strlen(g->hosts);
			snprintf(g->hosts + l, sizeof g->hosts - l, "%s%s", l ? "、" : "", js_str(js_get(r, "host"), "*"));
		}
		s->ning++;
	}
	js_free(j);
}

static void parse_events(const Cluster *c, KState *s)
{
	int rc;
	char *o = kube_run(c, "get events -A --field-selector type=Warning -o json", &rc, 60);
	Js *j = js_parse(o);
	free(o);
	s->nev = 0;
	Js *items = js_get(j, "items");
	/* 最新的在前：items 本來是舊→新，倒著放 */
	Js *arr[256];
	int na = 0;
	for (Js *it = items ? items->kids : NULL; it && na < 256; it = it->next) arr[na++] = it;
	for (int i = na - 1; i >= 0 && s->nev < 64; i--) {
		Js *it = arr[i];
		KEvent *e = &s->ev[s->nev];
		memset(e, 0, sizeof *e);
		Js *obj = js_get(it, "involvedObject");
		snprintf(e->ns, sizeof e->ns, "%s", js_str(js_get(obj, "namespace"), ""));
		snprintf(e->type, sizeof e->type, "%s", js_str(js_get(it, "type"), ""));
		snprintf(e->reason, sizeof e->reason, "%s", js_str(js_get(it, "reason"), ""));
		snprintf(e->object, sizeof e->object, "%s/%s", js_str(js_get(obj, "kind"), ""), js_str(js_get(obj, "name"), ""));
		snprintf(e->message, sizeof e->message, "%s", js_str(js_get(it, "message"), ""));
		const char *ts = js_str(js_get(it, "lastTimestamp"), NULL);
		if (!ts) ts = js_str(js_get(js_get(it, "series"), "lastObservedTime"), NULL);
		if (!ts) ts = js_str(js_get(it, "eventTime"), js_str(js_get(js_get(it, "metadata"), "creationTimestamp"), ""));
		e->age_s = age_from(ts);
		if (e->age_s > 86400 * 2) continue;   /* 太舊的不看 */
		s->nev++;
	}
	js_free(j);
}

static void parse_pvc_ns(const Cluster *c, KState *s)
{
	int rc;
	char *o = kube_run(c, "get pvc -A -o json", &rc, 60);
	Js *j = js_parse(o);
	free(o);
	s->npvc = 0;
	Js *items = js_get(j, "items");
	for (Js *it = items ? items->kids : NULL; it && s->npvc < 64; it = it->next) {
		KPvc *p = &s->pvc[s->npvc];
		memset(p, 0, sizeof *p);
		Js *meta = js_get(it, "metadata"), *spec = js_get(it, "spec"), *st = js_get(it, "status");
		snprintf(p->ns, sizeof p->ns, "%s", js_str(js_get(meta, "namespace"), ""));
		snprintf(p->name, sizeof p->name, "%s", js_str(js_get(meta, "name"), "?"));
		snprintf(p->status, sizeof p->status, "%s", js_str(js_get(st, "phase"), ""));
		snprintf(p->size, sizeof p->size, "%s", js_str(js_get(js_get(js_get(spec, "resources"), "requests"), "storage"), ""));
		snprintf(p->sc, sizeof p->sc, "%s", js_str(js_get(spec, "storageClassName"), ""));
		char key[140];
		snprintf(key, sizeof key, ",%s,", p->name);
		for (int i = 0; i < s->npod; i++) if (!strcmp(s->pod[i].ns, p->ns) && strstr(s->pod[i].claims, key)) { p->used = 1; break; }
		s->npvc++;
	}
	js_free(j);
	o = kube_run(c, "get namespaces -o json", &rc, 30);
	j = js_parse(o);
	free(o);
	s->nns = 0;
	items = js_get(j, "items");
	for (Js *it = items ? items->kids : NULL; it && s->nns < 64; it = it->next)
		snprintf(s->ns[s->nns++], sizeof s->ns[0], "%s", js_str(js_get(js_get(it, "metadata"), "name"), "?"));
	js_free(j);
}

static const Cluster *kube_cluster;

static void *kube_thread(void *arg)
{
	(void)arg;
	KState *s = &kst_new;
	memset(s, 0, sizeof *s);
	int rc;
	char *o = kube_run(kube_cluster, "get --raw /readyz", &rc, 20);
	/* 輸出就是「ok」就表示 API 通了；不看結束碼（介面元件有時把 SIGCHLD 設成忽略，waitpid 拿不到結束碼） */
	s->ok = o && !strncmp(o, "ok", 2);
	if (!s->ok) {
		if (rc == -2) snprintf(s->err, sizeof s->err, "%s", _("連線逾時"));
		else if (o && strstr(o, "refused")) snprintf(s->err, sizeof s->err, "%s", _("API 沒有回應（server 沒在跑？）"));
		else if (o && strstr(o, "certificate")) snprintf(s->err, sizeof s->err, "%s", _("憑證不對（kubeconfig 跟叢集不合）"));
		else snprintf(s->err, sizeof s->err, "%.190s", o && *o ? o : _("連不上"));
	}
	free(o);
	if (s->ok) {
		parse_nodes(kube_cluster, s);
		parse_pods(kube_cluster, s);
		s->nwork = 0;
		parse_work_kind(kube_cluster, s, "Deployment", "get deployments -A -o json");
		parse_work_kind(kube_cluster, s, "StatefulSet", "get statefulsets -A -o json");
		parse_work_kind(kube_cluster, s, "DaemonSet", "get daemonsets -A -o json");
		parse_work_kind(kube_cluster, s, "Job", "get jobs -A -o json");
		parse_services(kube_cluster, s);
		parse_events(kube_cluster, s);
		parse_pvc_ns(kube_cluster, s);
		for (int i = 0; i < s->nnode; i++) if (!s->node[i].ready || s->node[i].status[0]) s->warn_nodes++;
		for (int i = 0; i < s->npod; i++) {
			KPod *p = &s->pod[i];
			if (!strcmp(p->phase, "Succeeded")) continue;
			if (strcmp(p->phase, "Running") || p->ready < p->total || p->restarts >= 5 || p->reason[0]) s->warn_pods++;
		}
		for (int i = 0; i < s->npvc; i++) if (strcmp(s->pvc[i].status, "Bound")) s->warn_pvc++;
	}
	s->at = pm_now_ms();
	pthread_mutex_lock(&kube_mu);
	kube_ready = 1;
	pthread_mutex_unlock(&kube_mu);
	kube_busy = 0;
	return NULL;
}

static void kube_refresh_start(const Cluster *c)
{
	if (kube_busy) return;
	kube_busy = 1;
	kube_cluster = c;
	pthread_t th;
	if (pthread_create(&th, NULL, kube_thread, NULL) == 0) pthread_detach(th);
	else kube_busy = 0;
}

/* tick 裡呼叫：有新快照就換上；回傳 1 要重畫 */
static int kube_poll(void)
{
	int r = 0;
	pthread_mutex_lock(&kube_mu);
	if (kube_ready) { kst = kst_new; kube_ready = 0; r = 1; }
	pthread_mutex_unlock(&kube_mu);
	return r;
}
