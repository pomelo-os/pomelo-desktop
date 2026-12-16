/* SPDX-License-Identifier: GPL-3.0-or-later */
/* overview.c — 總覽（一眼看完跑了哪些容器、用多少）、應用詳情（容器、儲存、網址、Pod、快照）、快照、複製（被 pomelo-cluster.c #include）
 *
 * 快照＝把應用的定義（Deployment／StatefulSet 與它的 Service）存在本機，並且把它用到的每個磁碟區（PVC）用一個一次性的 Job
 * 整份複製到另一個 PVC（<原名>-snap-<時間>）。這個做法不靠 CSI 快照，local-path、NFS 都能用；代價是多占一份空間。
 * 複製＝同樣的搬運，只是複製成另一個名字的新應用（標籤、Service、PVC 名稱都換掉，兩邊不會互相搶流量）。
 * 資料庫這類正在寫入的資料，預設會先把應用暫停（副本數 0）再複製，複製完恢復，資料才一致。 */

/* ------------------------------------------------------------------ */
/* JSON 小工具：建立、刪除、取代鍵、深拷貝                                    */
/* ------------------------------------------------------------------ */

static Js *jmk(int type) { Js *j = calloc(1, sizeof *j); j->type = type; return j; }
static Js *jmk_str(const char *s) { Js *j = jmk(JS_STR); j->str = strdup(s); return j; }

static Js *jdup(const Js *j)
{
	if (!j) return NULL;
	Js *o = jmk(j->type);
	o->num = j->num; o->n = j->n;
	if (j->str) o->str = strdup(j->str);
	if (j->key) o->key = strdup(j->key);
	Js **tail = &o->kids;
	for (Js *k = j->kids; k; k = k->next) { *tail = jdup(k); tail = &(*tail)->next; }
	return o;
}

/* 刪掉物件裡的某個鍵 */
static void jdel(Js *obj, const char *key)
{
	if (!obj || obj->type != JS_OBJ) return;
	for (Js **pp = &obj->kids; *pp; pp = &(*pp)->next) {
		if ((*pp)->key && !strcmp((*pp)->key, key)) {
			Js *dead = *pp;
			*pp = dead->next;
			dead->next = NULL;
			js_free(dead);
			return;
		}
	}
}

/* 設定（取代或新增）物件裡的鍵，v 的擁有權交給 obj */
static void jset(Js *obj, const char *key, Js *v)
{
	if (!obj || obj->type != JS_OBJ) { js_free(v); return; }
	free(v->key);
	v->key = strdup(key);
	v->next = NULL;
	for (Js **pp = &obj->kids; *pp; pp = &(*pp)->next) {
		if ((*pp)->key && !strcmp((*pp)->key, key)) { v->next = (*pp)->next; (*pp)->next = NULL; js_free(*pp); *pp = v; return; }
	}
	Js **pp = &obj->kids;
	while (*pp) pp = &(*pp)->next;
	*pp = v;
}

static void jset_str(Js *obj, const char *key, const char *s) { jset(obj, key, jmk_str(s)); }

/* 取物件；沒有就建一個空的 */
static Js *jenc(Js *obj, const char *key)
{
	Js *k = js_get(obj, key);
	if (k && k->type == JS_OBJ) return k;
	jset(obj, key, jmk(JS_OBJ));
	return js_get(obj, key);
}


static char *jtext(const Js *j) { Buf b = { 0 }; js_dump(&b, j); return b.s ? b.s : strdup("null"); }

/* 把從叢集拿到的物件整理成可以重新建立的樣子 */
static void sanitize_obj(Js *o)
{
	jdel(o, "status");
	Js *m = js_get(o, "metadata");
	static const char *drop[] = { "uid", "resourceVersion", "creationTimestamp", "generation", "managedFields", "ownerReferences", "selfLink", "deletionTimestamp", "finalizers" };
	for (size_t i = 0; i < sizeof drop / sizeof drop[0]; i++) jdel(m, drop[i]);
	Js *an = js_get(m, "annotations");
	jdel(an, "kubectl.kubernetes.io/last-applied-configuration");
	jdel(an, "deployment.kubernetes.io/revision");
	Js *tm = js_get(js_get(js_get(o, "spec"), "template"), "metadata");
	jdel(tm, "creationTimestamp");
}

/* ------------------------------------------------------------------ */
/* 工作負載的參照與用量                                                      */
/* ------------------------------------------------------------------ */

typedef struct { char ns[64], kind[24], name[128]; } WRef;
static WRef ov_ref;               /* 目前看的應用 */

static int is_sys_ns(const char *ns) { return !strncmp(ns, "kube-", 5); }

typedef struct { int pods, ready, bad, cpu_m, mem_mi, use; } WUse;
static void work_use(const KWork *w, WUse *o)
{
	memset(o, 0, sizeof *o);
	for (int i = 0; i < kst.npod; i++) {
		const KPod *p = &kst.pod[i];
		if (strcmp(p->ns, w->ns) || strcmp(p->owner, w->name)) continue;
		if (!strcmp(p->phase, "Succeeded")) continue;
		o->pods++;
		if (!strcmp(p->phase, "Running") && p->ready >= p->total) o->ready++; else o->bad++;
		if (p->has_use) { o->cpu_m += p->cpu_m; o->mem_mi += p->mem_mi; o->use = 1; }
	}
}

static void fmt_cpu(char *o, size_t n, int m, int has) { if (!has) snprintf(o, n, "—"); else if (m >= 1000) snprintf(o, n, "%.1f 核", m / 1000.0); else snprintf(o, n, "%d m", m); }
static void fmt_mem(char *o, size_t n, int mi, int has) { if (!has) snprintf(o, n, "—"); else if (mi < 1) snprintf(o, n, "%s", _("不到 1 MiB")); else if (mi >= 1024) snprintf(o, n, "%.1f GiB", mi / 1024.0); else snprintf(o, n, "%d MiB", mi); }

static int find_work(const WRef *r)
{
	for (int i = 0; i < kst.nwork; i++)
		if (!strcmp(kst.work[i].ns, r->ns) && !strcmp(kst.work[i].name, r->name) && !strcmp(kst.work[i].kind, r->kind)) return i;
	return -1;
}

/* ------------------------------------------------------------------ */
/* 詳情：容器、儲存、服務（進詳情頁時在背景讀）                                  */
/* ------------------------------------------------------------------ */

typedef struct { char name[64], image[200], ports[100], res[120]; } DCtr;
typedef struct { char name[128], size[24], sc[48], status[16]; } DVol;
typedef struct { char name[128], line[200]; char url[200]; } DSvc;
typedef struct {
	DCtr ctr[8]; int nctr;
	DVol vol[12]; int nvol;
	DSvc svc[8]; int nsvc;
	int replicas;
	char selector[300];
} Detail;
static Detail ad, ad_new;
static volatile int ad_loading, ad_ready, ad_loaded;
static WRef ad_for;

/* 工作負載用到的 PVC 名稱（含 StatefulSet 的 volumeClaimTemplates 展開成各個 Pod 的磁碟區） */
static int wl_pvcs(const Js *wl, char out[][128], int max)
{
	int n = 0;
	const Js *spec = js_get(wl, "spec");
	const char *name = js_str(js_get(js_get(wl, "metadata"), "name"), "");
	const Js *vols = js_get(js_get(js_get(spec, "template"), "spec"), "volumes");
	for (const Js *v = vols ? vols->kids : NULL; v && n < max; v = v->next) {
		const char *cn = js_str(js_get(js_get(v, "persistentVolumeClaim"), "claimName"), NULL);
		if (cn) snprintf(out[n++], 128, "%s", cn);
	}
	const Js *tpls = js_get(spec, "volumeClaimTemplates");
	int reps = (int)js_num(js_get(spec, "replicas"), 1);
	for (const Js *t = tpls ? tpls->kids : NULL; t && n < max; t = t->next)
		for (int i = 0; i < reps && n < max; i++)
			snprintf(out[n++], 128, "%s-%s-%d", js_str(js_get(js_get(t, "metadata"), "name"), "data"), name, i);
	return n;
}

/* spec.selector.matchLabels → "k=v,k=v" */
static void wl_selector(const Js *wl, char *out, size_t n)
{
	out[0] = 0;
	const Js *ml = js_get(js_get(js_get(wl, "spec"), "selector"), "matchLabels");
	for (const Js *k = ml ? ml->kids : NULL; k; k = k->next)
		snprintf(out + strlen(out), n - strlen(out), "%s%s=%s", out[0] ? "," : "", k->key ? k->key : "", js_str(k, ""));
}

/* 這個 Service 是不是選到這個工作負載的 Pod（selector 的每一組都在 Pod 範本的標籤裡） */
static int svc_selects(const Js *svc, const Js *tpl_labels)
{
	const Js *sel = js_get(js_get(svc, "spec"), "selector");
	if (!sel || !sel->kids) return 0;
	for (const Js *k = sel->kids; k; k = k->next) {
		const Js *l = js_get(tpl_labels, k->key ? k->key : "");
		if (!l || strcmp(js_str(l, ""), js_str(k, "\x01"))) return 0;
	}
	return 1;
}

static void *detail_thread(void *arg)
{
	(void)arg;
	const Cluster *c = cc();
	WRef r = ad_for;
	Detail *d = &ad_new;
	memset(d, 0, sizeof *d);
	int rc;
	char args[400];
	snprintf(args, sizeof args, "get %s %s -n %s -o json", r.kind, r.name, r.ns);
	char *o = kube_run(c, args, &rc, 30);
	Js *wl = js_parse(o);
	free(o);
	if (wl && js_get(wl, "spec")) {
		const Js *spec = js_get(wl, "spec");
		d->replicas = (int)js_num(js_get(spec, "replicas"), 0);
		const Js *cs = js_get(js_get(js_get(spec, "template"), "spec"), "containers");
		for (const Js *k = cs ? cs->kids : NULL; k && d->nctr < 8; k = k->next) {
			DCtr *x = &d->ctr[d->nctr++];
			snprintf(x->name, sizeof x->name, "%s", js_str(js_get(k, "name"), ""));
			snprintf(x->image, sizeof x->image, "%s", js_str(js_get(k, "image"), ""));
			const Js *ps = js_get(k, "ports");
			for (const Js *p = ps ? ps->kids : NULL; p; p = p->next)
				snprintf(x->ports + strlen(x->ports), sizeof x->ports - strlen(x->ports), "%s%d/%s", x->ports[0] ? "、" : "", (int)js_num(js_get(p, "containerPort"), 0), js_str(js_get(p, "protocol"), "TCP"));
			const Js *rq = js_get(js_get(k, "resources"), "requests"), *lm = js_get(js_get(k, "resources"), "limits");
			if (rq || lm) snprintf(x->res, sizeof x->res, _("要求 %s／%s　上限 %s／%s"), js_str(js_get(rq, "cpu"), "—"), js_str(js_get(rq, "memory"), "—"), js_str(js_get(lm, "cpu"), "—"), js_str(js_get(lm, "memory"), "—"));
		}
		char pv[12][128];
		int np = wl_pvcs(wl, pv, 12);
		for (int i = 0; i < np && d->nvol < 12; i++) {
			DVol *v = &d->vol[d->nvol++];
			snprintf(v->name, sizeof v->name, "%s", pv[i]);
			for (int k = 0; k < kst.npvc; k++)
				if (!strcmp(kst.pvc[k].ns, r.ns) && !strcmp(kst.pvc[k].name, pv[i])) { snprintf(v->size, sizeof v->size, "%s", kst.pvc[k].size); snprintf(v->sc, sizeof v->sc, "%s", kst.pvc[k].sc); snprintf(v->status, sizeof v->status, "%s", kst.pvc[k].status); }
		}
		wl_selector(wl, d->selector, sizeof d->selector);
		/* 選到它的 Service */
		snprintf(args, sizeof args, "get services -n %s -o json", r.ns);
		char *so = kube_run(c, args, &rc, 30);
		Js *sj = js_parse(so);
		free(so);
		const Js *tl = js_get(js_get(js_get(spec, "template"), "metadata"), "labels");
		const Js *items = js_get(sj, "items");
		for (const Js *it = items ? items->kids : NULL; it && d->nsvc < 8; it = it->next) {
			if (!svc_selects(it, tl)) continue;
			DSvc *s = &d->svc[d->nsvc++];
			const Js *sp = js_get(it, "spec");
			snprintf(s->name, sizeof s->name, "%s", js_str(js_get(js_get(it, "metadata"), "name"), ""));
			char ports[100] = "";
			const Js *pl = js_get(sp, "ports");
			for (const Js *p = pl ? pl->kids : NULL; p; p = p->next) {
				int port = (int)js_num(js_get(p, "port"), 0), np2 = (int)js_num(js_get(p, "nodePort"), 0);
				if (np2) snprintf(ports + strlen(ports), sizeof ports - strlen(ports), "%s%d:%d", ports[0] ? "、" : "", port, np2);
				else snprintf(ports + strlen(ports), sizeof ports - strlen(ports), "%s%d", ports[0] ? "、" : "", port);
			}
			const Js *lb = js_get(js_get(js_get(it, "status"), "loadBalancer"), "ingress");
			const char *ext = lb && lb->kids ? js_str(js_get(lb->kids, "ip"), js_str(js_get(lb->kids, "hostname"), "")) : "";
			snprintf(s->line, sizeof s->line, "%s　%s　%s%s%s", js_str(js_get(sp, "type"), ""), js_str(js_get(sp, "clusterIP"), ""), ports, ext[0] ? "　" : "", ext);
			if (ext[0]) snprintf(s->url, sizeof s->url, "http://%s%s%.*s", ext, atoi(ports) && atoi(ports) != 80 ? ":" : "", atoi(ports) && atoi(ports) != 80 ? (int)strcspn(ports, "、:") : 0, ports);
		}
		js_free(sj);
	}
	js_free(wl);
	pthread_mutex_lock(&kube_mu);
	ad_ready = 1;
	pthread_mutex_unlock(&kube_mu);
	ad_loading = 0;
	return NULL;
}

static void detail_load(const Cluster *c)
{
	if (ad_loading) return;
	ad_loading = 1;
	ad_for = ov_ref;
	(void)c;
	pthread_t th;
	if (pthread_create(&th, NULL, detail_thread, NULL) == 0) pthread_detach(th); else ad_loading = 0;
}

static int detail_poll(void)
{
	int r = 0;
	pthread_mutex_lock(&kube_mu);
	if (ad_ready) { ad = ad_new; ad_ready = 0; ad_loaded = 1; r = 1; }
	pthread_mutex_unlock(&kube_mu);
	return r;
}

/* ------------------------------------------------------------------ */
/* 背景工作（快照、複製、還原）的狀態與日誌                                     */
/* ------------------------------------------------------------------ */

static volatile int ovt_running, ovt_done, ovt_ok;
static char ovt_title[160], ovt_log[6000];
static pthread_mutex_t ovt_mu = PTHREAD_MUTEX_INITIALIZER;

static void ovt_logf(const char *fmt, ...)
{
	char line[600];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	pthread_mutex_lock(&ovt_mu);
	size_t l = strlen(ovt_log), n = strlen(line);
	if (l + n + 2 >= sizeof ovt_log) { memmove(ovt_log, ovt_log + sizeof ovt_log / 2, l - sizeof ovt_log / 2 + 1); l = strlen(ovt_log); }
	snprintf(ovt_log + l, sizeof ovt_log - l, "%s\n", line);
	pthread_mutex_unlock(&ovt_mu);
	dep_logf("%s", line);
}

/* 格式化參數跑 kubectl */
static char *kf(const Cluster *c, int *rc, int to, const char *fmt, ...)
{
	char args[1200];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(args, sizeof args, fmt, ap);
	va_end(ap);
	return kube_run(c, args, rc, to);
}

static int valid_dns(const char *s)
{
	size_t l = strlen(s);
	if (!l || l > 40) return 0;
	for (size_t i = 0; i < l; i++) if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || (s[i] == '-' && i && i + 1 < l))) return 0;
	return 1;
}

/* 建一個跟 src 同規格（大小、儲存類別、存取模式）的空磁碟區 dst */
static int create_pvc_like(const Cluster *c, const char *ns, const char *src, const char *dst)
{
	int rc;
	char err[400];
	{
		char *o = kf(c, &rc, 30, "get pvc %s -n %s -o json", src, ns);
		Js *p = js_parse(o);
		free(o);
		if (!p || !js_get(p, "spec")) { js_free(p); ovt_logf(_("找不到磁碟區 %s"), src); return -1; }
		Js *spec = jdup(js_get(p, "spec"));
		js_free(p);
		jdel(spec, "volumeName");
		Js *obj = jmk(JS_OBJ);
		jset_str(obj, "apiVersion", "v1");
		jset_str(obj, "kind", "PersistentVolumeClaim");
		Js *meta = jmk(JS_OBJ);
		jset_str(meta, "name", dst);
		jset_str(meta, "namespace", ns);
		Js *lab = jmk(JS_OBJ);
		jset_str(lab, "pomelo.tw/copy-of", src);
		jset(meta, "labels", lab);
		jset(obj, "metadata", meta);
		jset(obj, "spec", spec);
		char *y = jtext(obj);
		js_free(obj);
		int r = kube_apply_text(c, y, err, sizeof err);
		free(y);
		if (r) { ovt_logf("%s", err); return -1; }
	}
	return 0;
}

/* 一個 Job 把 src 磁碟區的內容整份複製到 dst（create：dst 沒有就先建）。wipe：先清空 dst */
static int copy_pvc(const Cluster *c, const char *ns, const char *src, const char *dst, int create, int wipe, int serial)
{
	int rc;
	char err[400];
	if (create && create_pvc_like(c, ns, src, dst)) return -1;
	char job[80];
	snprintf(job, sizeof job, "pomelo-copy-%ld-%d", (long)time(NULL) % 1000000, serial);
	Buf y = { 0 };
	buf_printf(&y, "{\"apiVersion\":\"batch/v1\",\"kind\":\"Job\",\"metadata\":{\"name\":\"%s\",\"namespace\":\"%s\"},\"spec\":{\"backoffLimit\":0,\"ttlSecondsAfterFinished\":600,"
	               "\"template\":{\"spec\":{\"restartPolicy\":\"Never\",\"containers\":[{\"name\":\"copy\",\"image\":\"rancher/mirrored-library-busybox:1.37.0\","
	               "\"command\":[\"sh\",\"-c\",\"%scp -a /src/. /dst/\"],\"volumeMounts\":[{\"name\":\"src\",\"mountPath\":\"/src\",\"readOnly\":true},{\"name\":\"dst\",\"mountPath\":\"/dst\"}]}],"
	               "\"volumes\":[{\"name\":\"src\",\"persistentVolumeClaim\":{\"claimName\":\"%s\",\"readOnly\":true}},{\"name\":\"dst\",\"persistentVolumeClaim\":{\"claimName\":\"%s\"}}]}}}}",
	           job, ns, wipe ? "find /dst -mindepth 1 -delete; " : "", src, dst);
	int r = kube_apply_text(c, y.s, err, sizeof err);
	free(y.s);
	if (r) { ovt_logf("%s", err); return -1; }
	ovt_logf(_("複製資料：%s → %s"), src, dst);
	char *w = kf(c, &rc, 700, "wait --for=condition=complete job/%s -n %s --timeout=600s", job, ns);
	free(w);
	if (rc != 0) {
		char *lg = kf(c, &rc, 30, "logs job/%s -n %s --tail=5", job, ns);
		char *ev = kf(c, &rc, 30, "get events -n %s --field-selector involvedObject.kind=Pod --sort-by=.lastTimestamp", ns);
		ovt_logf(_("複製失敗（逾時或出錯）：%.200s"), lg && *lg ? lg : (ev ? ev : ""));
		free(lg); free(ev);
		free(kf(c, &rc, 30, "delete job %s -n %s --wait=false", job, ns));
		return -1;
	}
	free(kf(c, &rc, 30, "delete job %s -n %s --wait=false", job, ns));
	return 0;
}

/* 副本數設為 n；回傳之前的副本數（讀不到回傳 -1） */
static int set_replicas(const Cluster *c, const char *kind, const char *ns, const char *name, int n)
{
	int rc;
	char *o = kf(c, &rc, 30, "get %s %s -n %s -o jsonpath={.spec.replicas}", kind, name, ns);
	int old = o && *o ? atoi(o) : -1;
	free(o);
	free(kf(c, &rc, 60, "scale %s %s -n %s --replicas=%d", kind, name, ns, n));
	return old;
}

/* 等 Pod 都停掉（最多 90 秒） */
static void wait_pods_gone(const Cluster *c, const char *ns, const char *sel)
{
	int rc;
	if (!sel[0]) { sleep(5); return; }
	free(kf(c, &rc, 120, "wait --for=delete pod -l %s -n %s --timeout=90s", sel, ns));
}

/* ------------------------------------------------------------------ */
/* 快照紀錄（存在本機）                                                       */
/* ------------------------------------------------------------------ */

typedef struct { char id[32], ns[64], kind[24], name[128], title[100]; long time; int replicas, npvc; char src[8][128], snap[8][128]; } Snap;
#define MAXSNAP 24
static Snap snaps[MAXSNAP];
static int nsnap;

static int rm_cb(const char *path, const struct stat *sb, int flag, struct FTW *ftw)
{
	(void)sb; (void)flag; (void)ftw;
	return remove(path);
}
static void rmtree(const char *path) { nftw(path, rm_cb, 16, FTW_DEPTH | FTW_PHYS); }

static void snap_dir(const Cluster *c, char *out, size_t n)
{
	char d[700];
	cluster_dir(c, d, sizeof d);
	snprintf(out, n, "%s/snapshots", d);
}

static int snap_load(const char *dir, const char *id, Snap *s)
{
	char p[900];
	snprintf(p, sizeof p, "%s/%s/meta.txt", dir, id);
	FILE *f = fopen(p, "r");
	if (!f) return -1;
	memset(s, 0, sizeof *s);
	snprintf(s->id, sizeof s->id, "%s", id);
	char ln[600];
	while (fgets(ln, sizeof ln, f)) {
		ln[strcspn(ln, "\n")] = 0;
		char *eq = strchr(ln, '=');
		if (!eq) continue;
		*eq++ = 0;
		if (!strcmp(ln, "ns")) snprintf(s->ns, sizeof s->ns, "%s", eq);
		else if (!strcmp(ln, "kind")) snprintf(s->kind, sizeof s->kind, "%s", eq);
		else if (!strcmp(ln, "name")) snprintf(s->name, sizeof s->name, "%s", eq);
		else if (!strcmp(ln, "title")) snprintf(s->title, sizeof s->title, "%s", eq);
		else if (!strcmp(ln, "time")) s->time = atol(eq);
		else if (!strcmp(ln, "replicas")) s->replicas = atoi(eq);
		else if (!strcmp(ln, "pvc") && s->npvc < 8) {
			char *bar = strchr(eq, '|');
			if (bar) { *bar++ = 0; snprintf(s->src[s->npvc], 128, "%s", eq); snprintf(s->snap[s->npvc], 128, "%s", bar); s->npvc++; }
		}
	}
	fclose(f);
	return 0;
}

static int snap_cmp(const void *a, const void *b) { return ((const Snap *)b)->time > ((const Snap *)a)->time ? 1 : -1; }

static void snaps_refresh(const Cluster *c)
{
	char dir[800];
	snap_dir(c, dir, sizeof dir);
	nsnap = 0;
	DIR *d = opendir(dir);
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d)) && nsnap < MAXSNAP) {
		if (e->d_name[0] == '.') continue;
		if (snap_load(dir, e->d_name, &snaps[nsnap]) == 0) nsnap++;
	}
	closedir(d);
	qsort(snaps, (size_t)nsnap, sizeof snaps[0], snap_cmp);
}

/* ------------------------------------------------------------------ */
/* 建立快照                                                               */
/* ------------------------------------------------------------------ */

static char ovf_name[64], ovf_title[100];   /* 表單：新名字／快照名稱 */
static int ovf_pause = 1, ovf_data = 1;
static int ovf_mode;                          /* 0 建立快照 1 複製 2 從快照複製成新的 3 還原 */
static int ovf_snap = -1;                     /* 對應 snaps[] */

static void *snapshot_thread(void *arg)
{
	(void)arg;
	const Cluster *c = cc();
	WRef r = ov_ref;
	int rc;
	char err[300];
	ovt_logf(_("讀取 %s 的定義…"), r.name);
	char *o = kf(c, &rc, 30, "get %s %s -n %s -o json", r.kind, r.name, r.ns);
	Js *wl = js_parse(o);
	free(o);
	if (!wl || !js_get(wl, "spec")) { ovt_logf("%s", _("讀不到這個應用")); goto fail; }
	char pv[12][128];
	int npv = wl_pvcs(wl, pv, 8);
	char sel[300];
	wl_selector(wl, sel, sizeof sel);
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	char id[32];
	strftime(id, sizeof id, "%Y%m%d-%H%M%S", &tm);
	char dir[800], p[900];
	snap_dir(c, dir, sizeof dir);
	snprintf(p, sizeof p, "%s/%s", dir, id);
	char mk[900];
	mkdir_p(p);
	struct stat mkst;
	if (stat(p, &mkst) != 0 || !S_ISDIR(mkst.st_mode)) { ovt_logf("%s", _("沒辦法建立存放快照的資料夾")); goto fail; }
	int orig = -1, paused = 0;
	if (npv && ovf_pause && (!strcmp(r.kind, "Deployment") || !strcmp(r.kind, "StatefulSet"))) {
		ovt_logf("%s", _("先暫停這個應用（副本數 0），資料才不會一邊寫一邊複製…"));
		orig = set_replicas(c, r.kind, r.ns, r.name, 0);
		paused = orig > 0;
		if (paused) wait_pods_gone(c, r.ns, sel);
	}
	char idn[32]; int k = 0;
	for (const char *q = id; *q && k < 31; q++) if (*q != '-') idn[k++] = *q;
	idn[k] = 0;
	int okc = 0;
	char snapn[8][128];
	for (int i = 0; i < npv && i < 8; i++) {
		snprintf(snapn[i], 128, "%.100s-snap-%s", pv[i], idn);
		if (copy_pvc(c, r.ns, pv[i], snapn[i], 1, 0, i) == 0) okc++;
	}
	if (paused) { set_replicas(c, r.kind, r.ns, r.name, orig); ovt_logf("%s", _("應用已恢復")); }
	if (okc != npv) { ovt_logf("%s", _("有磁碟區沒複製成功，快照沒有建立。已經複製好的那幾份可以在「儲存」裡刪掉（名稱含 -snap-）。")); goto fail; }
	/* 定義：工作負載＋選到它的 Service，存成一份 List */
	Js *list = jmk(JS_OBJ);
	jset_str(list, "apiVersion", "v1");
	jset_str(list, "kind", "List");
	Js *items = jmk(JS_ARR);
	Js *w2 = jdup(wl);
	sanitize_obj(w2);
	items->kids = w2;
	Js **tail = &w2->next;
	snprintf(err, sizeof err, "get services -n %s -o json", r.ns);
	char *so = kube_run(c, err, &rc, 30);
	Js *sj = js_parse(so);
	free(so);
	const Js *tl = js_get(js_get(js_get(js_get(wl, "spec"), "template"), "metadata"), "labels");
	const Js *sit = js_get(sj, "items");
	for (const Js *it = sit ? sit->kids : NULL; it; it = it->next) {
		if (!svc_selects(it, tl)) continue;
		Js *sv = jdup(it);
		sanitize_obj(sv);
		jdel(js_get(sv, "spec"), "clusterIP");
		jdel(js_get(sv, "spec"), "clusterIPs");
		*tail = sv; tail = &sv->next;
	}
	js_free(sj);
	jset(list, "items", items);
	snprintf(mk, sizeof mk, "%s/workload.json", p);
	char *txt = jtext(list);
	FILE *f = fopen(mk, "w");
	if (f) { fputs(txt, f); fclose(f); }
	free(txt);
	js_free(list);
	snprintf(mk, sizeof mk, "%s/meta.txt", p);
	f = fopen(mk, "w");
	if (f) {
		fprintf(f, "ns=%s\nkind=%s\nname=%s\ntitle=%s\ntime=%ld\nreplicas=%d\n", r.ns, r.kind, r.name, ovf_title, (long)now, orig > 0 ? orig : (int)js_num(js_get(js_get(wl, "spec"), "replicas"), 1));
		for (int i = 0; i < npv && i < 8; i++) fprintf(f, "pvc=%s|%s\n", pv[i], snapn[i]);
		fclose(f);
	}
	ovt_logf(_("快照完成：%s（%d 個磁碟區）"), id, npv);
	js_free(wl);
	ovt_ok = 1;
	ovt_running = 0; ovt_done = 1;
	return NULL;
fail:
	js_free(wl);
	ovt_ok = 0;
	ovt_running = 0; ovt_done = 1;
	return NULL;
}

/* ------------------------------------------------------------------ */
/* 複製成新的應用                                                           */
/* ------------------------------------------------------------------ */

/* 名稱換成新的：包含舊名字就把那段換掉，不然在後面加 -新名字 */
static void rename_with(const char *old, const char *oldname, const char *nw, char *out, size_t n)
{
	const char *hit = strstr(old, oldname);
	if (hit && *oldname) snprintf(out, n, "%.*s%s%s", (int)(hit - old), old, nw, hit + strlen(oldname));
	else snprintf(out, n, "%s-%s", old, nw);
}

/* 讓標籤的值跟原本的不同：selector 用到的每個鍵都換，這樣新舊兩邊的 Service 不會互相選到對方的 Pod */
static void relabel(Js *labels, const Js *keys, const char *oldname, const char *nw)
{
	for (const Js *k = keys ? keys->kids : NULL; k; k = k->next) {
		Js *l = js_get(labels, k->key ? k->key : "");
		if (!l || l->type != JS_STR) continue;
		char v[200];
		rename_with(l->str, oldname, nw, v, sizeof v);
		free(l->str);
		l->str = strdup(v);
	}
}

/* 核心：把 items（List 的 items 陣列，第一個是工作負載）複製成 nw。srcpvc[i] 是第 i 個磁碟區要複製資料的來源（NULL＝只建空的） */
static int clone_core(const Cluster *c, const char *ns, Js *items, const char *nw, int copy_data, char srcpvc_map[][2][128], int nmap)
{
	Js *wl = items->kids;
	const char *kind = js_str(js_get(wl, "kind"), "Deployment");
	char oldname[128];
	snprintf(oldname, sizeof oldname, "%s", js_str(js_get(js_get(wl, "metadata"), "name"), ""));
	int rc;
	char err[400];
	char *ex = kf(c, &rc, 30, "get %s %s -n %s -o name", kind, nw, ns);
	if (rc == 0 && ex && *ex) { ovt_logf(_("已經有叫 %s 的 %s 了，換個名字"), nw, kind); free(ex); return -1; }
	free(ex);
	Js *spec = js_get(wl, "spec");
	Js *sel = js_get(js_get(spec, "selector"), "matchLabels");
	Js *keys = jdup(sel);
	/* 標籤 */
	Js *tmeta = jenc(jenc(spec, "template"), "metadata");
	Js *tlab = jenc(tmeta, "labels");
	Js *oldlab = jdup(tlab);   /* 原本的標籤：用來找出選到它的 Service */
	relabel(tlab, keys, oldname, nw);
	relabel(sel, keys, oldname, nw);
	jset_str(jenc(wl, "metadata"), "name", nw);
	jset(js_get(wl, "metadata") ? js_get(wl, "metadata") : wl, "labels", jmk(JS_OBJ));
	Js *mlab = js_get(js_get(wl, "metadata"), "labels");
	for (const Js *k = tlab->kids; k; k = k->next) jset_str(mlab, k->key, js_str(k, ""));
	/* 磁碟區：每個 PVC 換成新名字，需要的話把資料複製過去 */
	int serial = 0, failed = 0;
	Js *vols = js_get(js_get(js_get(spec, "template"), "spec"), "volumes");
	for (Js *v = vols ? vols->kids : NULL; v; v = v->next) {
		Js *pc = js_get(v, "persistentVolumeClaim");
		Js *cn = js_get(pc, "claimName");
		if (!cn) continue;
		char oldc[128], np[128];
		snprintf(oldc, sizeof oldc, "%s", cn->str);
		rename_with(cn->str, oldname, nw, np, sizeof np);
		const char *src = oldc;
		for (int m = 0; m < nmap; m++) if (!strcmp(srcpvc_map[m][0], oldc)) src = srcpvc_map[m][1];
		if (copy_data) { if (copy_pvc(c, ns, src, np, 1, 0, serial++)) failed = 1; }
		else if (create_pvc_like(c, ns, src, np)) failed = 1;   /* 只建空的同規格磁碟區 */
		free(cn->str); cn->str = strdup(np);
	}
	/* StatefulSet 的 volumeClaimTemplates：磁碟區是 Pod 起來才建，這裡先把「新名字」的那幾個建好並放資料 */
	if (!strcmp(kind, "StatefulSet") && copy_data) {
		Js *tpls = js_get(spec, "volumeClaimTemplates");
		int reps = (int)js_num(js_get(spec, "replicas"), 1);
		for (Js *t = tpls ? tpls->kids : NULL; t; t = t->next) {
			const char *tn = js_str(js_get(js_get(t, "metadata"), "name"), "data");
			for (int i = 0; i < reps && i < 8; i++) {
				char a[128], b[128];
				snprintf(a, sizeof a, "%s-%s-%d", tn, oldname, i);
				snprintf(b, sizeof b, "%s-%s-%d", tn, nw, i);
				for (int m = 0; m < nmap; m++) if (!strcmp(srcpvc_map[m][0], a)) snprintf(a, sizeof a, "%s", srcpvc_map[m][1]);
				if (copy_pvc(c, ns, a, b, 1, 0, serial++)) failed = 1;
			}
		}
	}
	if (failed) { ovt_logf("%s", _("磁碟區複製失敗，沒有建立新的應用。")); js_free(keys); js_free(oldlab); return -1; }
	/* StatefulSet 的 serviceName 跟著換 */
	char oldsvcname[128] = "";
	if (js_get(spec, "serviceName")) {
		snprintf(oldsvcname, sizeof oldsvcname, "%s", js_str(js_get(spec, "serviceName"), ""));
		char ns2[128];
		rename_with(oldsvcname, oldname, nw, ns2, sizeof ns2);
		jset_str(spec, "serviceName", ns2);
	}
	/* Service：名字換、selector 換成新標籤、不沿用 clusterIP／nodePort，對外的型別改 ClusterIP（不然埠會跟原本的搶） */
	int note_lb = 0;
	for (Js *it = wl->next; it; it = it->next) {
		if (strcmp(js_str(js_get(it, "kind"), ""), "Service")) continue;
		const char *sn = js_str(js_get(js_get(it, "metadata"), "name"), "");
		char nn[128];
		rename_with(sn, oldname, nw, nn, sizeof nn);
		jset_str(js_get(it, "metadata"), "name", nn);
		Js *ss = js_get(js_get(it, "spec"), "selector");
		relabel(ss, keys, oldname, nw);
		Js *sp = js_get(it, "spec");
		jdel(sp, "clusterIP"); jdel(sp, "clusterIPs");
		Js *ports = js_get(sp, "ports");
		for (Js *p = ports ? ports->kids : NULL; p; p = p->next) jdel(p, "nodePort");
		const char *ty = js_str(js_get(sp, "type"), "ClusterIP");
		if (!strcmp(ty, "LoadBalancer") || !strcmp(ty, "NodePort")) {
			jset_str(sp, "type", "ClusterIP"); note_lb = 1;
			/* 這幾個欄位只有 NodePort／LoadBalancer 才能有 */
			jdel(sp, "externalTrafficPolicy"); jdel(sp, "healthCheckNodePort"); jdel(sp, "allocateLoadBalancerNodePorts"); jdel(sp, "loadBalancerClass"); jdel(sp, "loadBalancerIP");
		}
		jdel(sp, "ipFamilies"); jdel(sp, "ipFamilyPolicy");
		jdel(js_get(it, "metadata"), "labels");
	}
	/* 套用 */
	Js *list = jmk(JS_OBJ);
	jset_str(list, "apiVersion", "v1");
	jset_str(list, "kind", "List");
	Js *arr = jmk(JS_ARR);
	arr->kids = items->kids;   /* 借用：下面套用完要把指標還回去 */
	jset(list, "items", arr);
	char *txt = jtext(list);
	arr->kids = NULL;   /* 還給呼叫端（它會整棵釋放） */
	js_free(list);
	int r = kube_apply_text(c, txt, err, sizeof err);
	free(txt);
	js_free(keys); js_free(oldlab);
	if (r) {
		ovt_logf("%s", err);
		free(kf(c, &rc, 60, "delete %s %s -n %s --wait=false", kind, nw, ns));   /* 半套不要留著 */
		return -1;
	}
	ovt_logf(_("已建立 %s %s"), kind, nw);
	if (note_lb) ovt_logf("%s", _("原本對外的 Service（LoadBalancer／NodePort）在新的應用上改成叢集內部用，不然會跟原本的搶同一個埠。需要對外請自己再設。"));
	return 0;
}

static void *clone_thread(void *arg)
{
	(void)arg;
	const Cluster *c = cc();
	WRef r = ov_ref;
	int rc;
	char sel[300] = "";
	Js *items = NULL, *wl = NULL, *list = NULL;
	char map[8][2][128];
	int nmap = 0, orig = -1, paused = 0;
	if (ovf_mode == 2 && ovf_snap >= 0 && ovf_snap < nsnap) {   /* 從快照 */
		Snap *s = &snaps[ovf_snap];
		char dir[800], p[900];
		snap_dir(c, dir, sizeof dir);
		snprintf(p, sizeof p, "%s/%s/workload.json", dir, s->id);
		FILE *f = fopen(p, "r");
		if (!f) { ovt_logf("%s", _("找不到快照的定義檔")); goto fail; }
		Buf b = { 0 };
		char tmp[4096]; size_t n;
		while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) buf_add(&b, tmp, n);
		fclose(f);
		list = js_parse(b.s ? b.s : "");
		free(b.s);
		for (int i = 0; i < s->npvc && nmap < 8; i++) { snprintf(map[nmap][0], 128, "%s", s->src[i]); snprintf(map[nmap][1], 128, "%s", s->snap[i]); nmap++; }
		snprintf(r.ns, sizeof r.ns, "%s", s->ns);
		snprintf(r.kind, sizeof r.kind, "%s", s->kind);
		snprintf(r.name, sizeof r.name, "%s", s->name);
	} else {
		ovt_logf(_("讀取 %s 的定義…"), r.name);
		char *o = kf(c, &rc, 30, "get %s %s -n %s -o json", r.kind, r.name, r.ns);
		wl = js_parse(o);
		free(o);
		if (!wl || !js_get(wl, "spec")) { ovt_logf("%s", _("讀不到這個應用")); goto fail; }
		wl_selector(wl, sel, sizeof sel);
		Js *w2 = jdup(wl);
		sanitize_obj(w2);
		list = jmk(JS_OBJ);
		Js *arr = jmk(JS_ARR);
		arr->kids = w2;
		Js **tail = &w2->next;
		char a[300];
		snprintf(a, sizeof a, "get services -n %s -o json", r.ns);
		char *so = kube_run(c, a, &rc, 30);
		Js *sj = js_parse(so);
		free(so);
		const Js *tl = js_get(js_get(js_get(js_get(wl, "spec"), "template"), "metadata"), "labels");
		const Js *sit = js_get(sj, "items");
		for (const Js *it = sit ? sit->kids : NULL; it; it = it->next) {
			if (!svc_selects(it, tl)) continue;
			Js *sv = jdup(it);
			sanitize_obj(sv);
			*tail = sv; tail = &sv->next;
		}
		js_free(sj);
		jset(list, "items", arr);
		char pv[12][128];
		int npv = wl_pvcs(wl, pv, 12);
		if (npv && ovf_data && ovf_pause && (!strcmp(r.kind, "Deployment") || !strcmp(r.kind, "StatefulSet"))) {
			ovt_logf("%s", _("先暫停原本的應用（副本數 0），資料才不會一邊寫一邊複製…"));
			orig = set_replicas(c, r.kind, r.ns, r.name, 0);
			paused = orig > 0;
			if (paused) wait_pods_gone(c, r.ns, sel);
		}
	}
	items = js_get(list, "items");
	if (!items || !items->kids) { ovt_logf("%s", _("沒有可以複製的內容")); goto fail; }
	if (clone_core(c, r.ns, items, ovf_name, ovf_data, map, nmap) != 0) goto fail;
	if (paused) { set_replicas(c, r.kind, r.ns, r.name, orig); ovt_logf("%s", _("原本的應用已恢復")); }
	js_free(list); js_free(wl);
	ovt_ok = 1; ovt_running = 0; ovt_done = 1;
	return NULL;
fail:
	if (paused) { set_replicas(c, r.kind, r.ns, r.name, orig); ovt_logf("%s", _("原本的應用已恢復")); }
	js_free(list); js_free(wl);
	ovt_ok = 0; ovt_running = 0; ovt_done = 1;
	return NULL;
}

/* 把快照的資料倒回原本的磁碟區（應用先暫停再恢復） */
static void *restore_thread(void *arg)
{
	(void)arg;
	const Cluster *c = cc();
	if (ovf_snap < 0 || ovf_snap >= nsnap) { ovt_ok = 0; ovt_running = 0; ovt_done = 1; return NULL; }
	Snap *s = &snaps[ovf_snap];
	int rc;
	char *o = kf(c, &rc, 30, "get %s %s -n %s -o json", s->kind, s->name, s->ns);
	Js *wl = js_parse(o);
	free(o);
	char sel[300] = "";
	int orig = -1;
	if (wl && js_get(wl, "spec")) {
		wl_selector(wl, sel, sizeof sel);
		ovt_logf("%s", _("先暫停這個應用…"));
		orig = set_replicas(c, s->kind, s->ns, s->name, 0);
		if (orig > 0) wait_pods_gone(c, s->ns, sel);
	} else ovt_logf("%s", _("原本的應用已經不在了，只把資料倒回磁碟區（磁碟區要還在）。"));
	int ok = 1;
	for (int i = 0; i < s->npvc; i++) if (copy_pvc(c, s->ns, s->snap[i], s->src[i], 0, 1, i)) ok = 0;
	if (orig >= 0) { set_replicas(c, s->kind, s->ns, s->name, orig > 0 ? orig : s->replicas); ovt_logf("%s", _("應用已恢復")); }
	js_free(wl);
	if (ok) ovt_logf("%s", _("還原完成"));
	ovt_ok = ok; ovt_running = 0; ovt_done = 1;
	return NULL;
}

static void ovt_start(const char *title, void *(*fn)(void *))
{
	if (ovt_running) return;
	snprintf(ovt_title, sizeof ovt_title, "%s", title);
	ovt_log[0] = 0;
	ovt_running = 1; ovt_done = 0; ovt_ok = 0;
	pthread_t th;
	if (pthread_create(&th, NULL, fn, NULL) == 0) pthread_detach(th); else ovt_running = 0;
}

/* ------------------------------------------------------------------ */
/* 畫面                                                                  */
/* ------------------------------------------------------------------ */

static int ov_view, ov_sys;   /* 檢視：0 依應用 1 依節點；是否顯示系統元件 */
static int ov_del_pending;

static WUse *sort_use;
static int sort_cmp_idx(const void *a, const void *b)
{
	int x = *(const int *)a, y = *(const int *)b;
	if (sort_use[y].mem_mi != sort_use[x].mem_mi) return sort_use[y].mem_mi - sort_use[x].mem_mi;
	return sort_use[y].cpu_m - sort_use[x].cpu_m;
}

static void open_detail(PmUI *u, int widx)
{
	KWork *w = &kst.work[widx];
	snprintf(ov_ref.ns, sizeof ov_ref.ns, "%s", w->ns);
	snprintf(ov_ref.kind, sizeof ov_ref.kind, "%s", w->kind);
	snprintf(ov_ref.name, sizeof ov_ref.name, "%s", w->name);
	ad_loaded = 0; memset(&ad, 0, sizeof ad);
	ov_del_pending = 0;
	status[0] = 0;
	detail_load(cc());
	snaps_refresh(cc());
	go(u, P_APPD);
}

static void build_overview(PmUI *u)
{
	Cluster *c = cc();
	if (dash_back(u, c->name, P_DASH)) return;
	pm_ui_title(u, _("總覽"), _("跑了哪些容器、用了多少、裡面是什麼"));
	/* 合計 */
	int run_pods = 0, run_ctrs = 0, cpu = 0, mem = 0, has = 0, napps = 0, bad = 0;
	for (int i = 0; i < kst.npod; i++) {
		KPod *p = &kst.pod[i];
		if (strcmp(p->phase, "Running")) continue;
		if (!ov_sys && is_sys_ns(p->ns)) continue;
		run_pods++; run_ctrs += p->total;
		if (p->has_use) { cpu += p->cpu_m; mem += p->mem_mi; has = 1; }
	}
	for (int i = 0; i < kst.nwork; i++) if (ov_sys || !is_sys_ns(kst.work[i].ns)) { napps++; WUse wu; work_use(&kst.work[i], &wu); if (wu.bad) bad++; }
	char t[200], sub[300], cs[32], ms[32];
	fmt_cpu(cs, sizeof cs, cpu, has); fmt_mem(ms, sizeof ms, mem, has);
	snprintf(t, sizeof t, _("%d 個應用、%d 個 Pod、%d 個容器在跑"), napps, run_pods, run_ctrs);
	snprintf(sub, sizeof sub, _("合計 CPU %s　記憶體 %s"), cs, ms);
	pm_ui_hero(u, bad ? PM_CHK_WARN : PM_CHK_OK, t, sub, NULL);
	/* 節點 */
	pm_ui_group(u, _("每台機器的使用率"));
	for (int i = 0; i < kst.nnode; i++) {
		KNode *k = &kst.node[i];
		char val[120], lab[140];
		snprintf(lab, sizeof lab, _("%s　CPU"), k->name);
		snprintf(val, sizeof val, _("%d%%　（%d 個 Pod）"), k->cpu_pct, k->pods);
		pm_ui_meter(u, lab, val, k->cpu_pct / 100.0, k->cpu_pct > 85 ? 0xe03157 : T->sel);
		snprintf(lab, sizeof lab, _("%s　記憶體"), k->name);
		snprintf(val, sizeof val, "%d%%", k->mem_pct);
		pm_ui_meter(u, lab, val, k->mem_pct / 100.0, k->mem_pct > 85 ? 0xe03157 : T->sel);
	}
	pm_ui_end(u);
	pm_ui_group(u, NULL);
	static const char *views[2];
	views[0] = _("依應用"); views[1] = _("依機器");
	pm_ui_segment(u, _("檢視"), views, 2, &ov_view);
	pm_ui_switch(u, _("顯示系統元件（kube-system）"), &ov_sys);
	pm_ui_end(u);
	if (ov_view == 0) {
		static int idx[KMAX];
		static WUse use[KMAX];
		int n = 0;
		for (int i = 0; i < kst.nwork; i++) {
			if (!ov_sys && is_sys_ns(kst.work[i].ns)) continue;
			work_use(&kst.work[i], &use[i]);
			idx[n++] = i;
		}
		sort_use = use;
		qsort(idx, (size_t)n, sizeof idx[0], sort_cmp_idx);
		pm_ui_group(u, _("應用（用記憶體最多的排前面，點一下看裡面）"));
		for (int k = 0; k < n; k++) {
			int i = idx[k];
			KWork *w = &kst.work[i];
			WUse *wu = &use[i];
			char cs2[32], ms2[32], line[400], right[32];
			fmt_cpu(cs2, sizeof cs2, wu->cpu_m, wu->use); fmt_mem(ms2, sizeof ms2, wu->mem_mi, wu->use);
			snprintf(line, sizeof line, _("%s　%s　%d 個 Pod　CPU %s　記憶體 %s　%s"), w->kind, w->ns, wu->pods, cs2, ms2, w->image);
			snprintf(right, sizeof right, "%d/%d", w->ready, w->replicas);
			if (pm_ui_item(u, NULL, w->name, line, right, 0)) { open_detail(u, i); pm_ui_end(u); return; }
		}
		if (!n) pm_ui_info(u, _("還沒有應用"), NULL);
		pm_ui_end(u);
	} else {
		for (int ni = 0; ni < kst.nnode; ni++) {
			KNode *nd = &kst.node[ni];
			char cap[160];
			snprintf(cap, sizeof cap, "%s　%s", nd->name, nd->roles);
			pm_ui_group(u, cap);
			int shown = 0;
			for (int i = 0; i < kst.npod; i++) {
				KPod *p = &kst.pod[i];
				if (strcmp(p->node, nd->name) || !strcmp(p->phase, "Succeeded")) continue;
				if (!ov_sys && is_sys_ns(p->ns)) continue;
				char cs2[32], ms2[32], line[400], right[32];
				fmt_cpu(cs2, sizeof cs2, p->cpu_m, p->has_use); fmt_mem(ms2, sizeof ms2, p->mem_mi, p->has_use);
				snprintf(line, sizeof line, _("%s　CPU %s　記憶體 %s　%s"), p->ns, cs2, ms2, p->image);
				snprintf(right, sizeof right, "%d/%d", p->ready, p->total);
				if (pm_ui_item(u, NULL, p->name, line, right, 0)) { pod_sel = i; log_text[0] = 0; go(u, P_POD); pm_ui_end(u); return; }
				if (++shown >= 80) break;
			}
			if (!shown) pm_ui_info(u, _("這台上面沒有 Pod"), NULL);
			pm_ui_end(u);
		}
	}
	pm_ui_group(u, _("新增"));
	if (pm_ui_button(u, _("從型錄部署（WordPress、Gitea…）或用自己的映像"), _("部署新應用"))) { go(u, P_APPS); pm_ui_end(u); return; }
	if (pm_ui_button(u, _("貼上或選一個 YAML 檔套用"), _("套用 YAML"))) { go(u, P_APPLY); pm_ui_end(u); return; }
	pm_ui_end(u);
	if (status[0]) pm_ui_note(u, status);
}

static void wl_do(const Arg *a)
{
	Cluster *c = cc();
	int rc;
	char *o;
	if (a->i == -1) o = kf(c, &rc, 30, "rollout restart %s -n %s %s", ov_ref.kind, ov_ref.ns, ov_ref.name);
	else if (a->i == -2) { o = kf(c, &rc, 60, "delete %s -n %s %s --wait=false", ov_ref.kind, ov_ref.ns, ov_ref.name); ad_loaded = 0; }
	else o = kf(c, &rc, 30, "scale %s -n %s %s --replicas=%d", ov_ref.kind, ov_ref.ns, ov_ref.name, a->i);
	snprintf(status, sizeof status, "%s", rc == 0 ? _("已送出") : (o && *o ? o : _("失敗")));
	free(o);
	kube_refresh_start(c);
}

static PmUI *ov_ui_for_go;

static void snap_menu_act(const Arg *a)
{
	ovf_snap = a->i / 10;
	int act = a->i % 10;
	if (ovf_snap < 0 || ovf_snap >= nsnap) return;
	Snap *s = &snaps[ovf_snap];
	if (act == 0) { ovf_mode = 3; }
	else if (act == 1) { ovf_mode = 2; snprintf(ovf_name, sizeof ovf_name, "%.40s-copy", s->name); ovf_data = 1; }
	else {
		/* 刪除：本機紀錄＋叢集裡的快照磁碟區 */
		Cluster *c = cc();
		int rc;
		for (int i = 0; i < s->npvc; i++) free(kf(c, &rc, 60, "delete pvc %s -n %s --wait=false", s->snap[i], s->ns));
		char dir[800], path[1000];
		snap_dir(c, dir, sizeof dir);
		snprintf(path, sizeof path, "%s/%s", dir, s->id);
		if (s->id[0] && !strchr(s->id, '/') && strcmp(s->id, "..")) rmtree(path);
		snaps_refresh(c);
		snprintf(status, sizeof status, "%s", _("快照已刪除"));
		ovf_snap = -1;
		return;
	}
	ovf_pause = 1;
	if (ov_ui_for_go) go(ov_ui_for_go, P_OVFORM);
}

static void build_appd(PmUI *u)
{
	Cluster *c = cc();
	ov_ui_for_go = u;
	if (dash_back(u, _("總覽"), P_OVERVIEW)) return;
	int wi = find_work(&ov_ref);
	pm_ui_title(u, ov_ref.name, ov_ref.ns);
	if (wi < 0) {
		pm_ui_hero(u, PM_CHK_SKIP, _("這個應用已經不在了"), NULL, NULL);
		if (ad_loaded || 1) { pm_ui_group(u, _("快照")); }
		for (int i = 0; i < nsnap; i++) {
			if (strcmp(snaps[i].ns, ov_ref.ns) || strcmp(snaps[i].name, ov_ref.name)) continue;
			char tm[40], line[200];
			strftime(tm, sizeof tm, "%Y-%m-%d %H:%M", localtime(&(time_t){ snaps[i].time }));
			snprintf(line, sizeof line, _("%s　%d 個磁碟區"), tm, snaps[i].npvc);
			pm_ui_item(u, NULL, snaps[i].title[0] ? snaps[i].title : snaps[i].id, line, "", 0);
		}
		pm_ui_end(u);
		return;
	}
	KWork *w = &kst.work[wi];
	WUse wu;
	work_use(w, &wu);
	char hs[200], ds[300], cs[32], ms[32];
	fmt_cpu(cs, sizeof cs, wu.cpu_m, wu.use); fmt_mem(ms, sizeof ms, wu.mem_mi, wu.use);
	snprintf(hs, sizeof hs, w->ready >= w->replicas && w->replicas > 0 ? _("運作中　%d／%d 個副本就緒") : w->replicas == 0 ? _("已暫停（副本數 0）") : _("%d／%d 個副本就緒"), w->ready, w->replicas);
	snprintf(ds, sizeof ds, _("%s　CPU %s　記憶體 %s　%d 個 Pod"), w->kind, cs, ms, wu.pods);
	pm_ui_hero(u, w->replicas == 0 ? PM_CHK_SKIP : (w->ready >= w->replicas ? PM_CHK_OK : PM_CHK_WARN), hs, ds, NULL);
	if (ovt_running) { pm_ui_hero(u, PM_CHK_SKIP, ovt_title, _("進行中…"), NULL); }

	/* 裡面跑什麼 */
	pm_ui_group(u, _("容器（裡面跑什麼）"));
	if (!ad_loaded) pm_ui_info(u, _("讀取中…"), NULL);
	for (int i = 0; i < ad.nctr; i++) {
		DCtr *x = &ad.ctr[i];
		char val[420];
		snprintf(val, sizeof val, "%s", x->image);
		pm_ui_info(u, x->name, val);
		if (x->ports[0]) pm_ui_info(u, _("　埠"), x->ports);
		if (x->res[0]) pm_ui_info(u, _("　資源"), x->res);
	}
	pm_ui_end(u);
	/* Pod 與即時用量 */
	pm_ui_group(u, _("Pod 與即時用量"));
	int maxmem = 1;
	for (int i = 0; i < kst.npod; i++) if (!strcmp(kst.pod[i].ns, w->ns) && !strcmp(kst.pod[i].owner, w->name) && kst.pod[i].mem_mi > maxmem) maxmem = kst.pod[i].mem_mi;
	int any = 0;
	for (int i = 0; i < kst.npod; i++) {
		KPod *p = &kst.pod[i];
		if (strcmp(p->ns, w->ns) || strcmp(p->owner, w->name) || !strcmp(p->phase, "Succeeded")) continue;
		char cs2[32], ms2[32], val[160];
		fmt_cpu(cs2, sizeof cs2, p->cpu_m, p->has_use); fmt_mem(ms2, sizeof ms2, p->mem_mi, p->has_use);
		snprintf(val, sizeof val, _("CPU %s　記憶體 %s　在 %s"), cs2, ms2, p->node);
		pm_ui_meter(u, !strncmp(p->name, w->name, strlen(w->name)) && p->name[strlen(w->name)] == '-' ? p->name + strlen(w->name) + 1 : p->name, val, p->has_use ? p->mem_mi / (double)maxmem : 0, !strcmp(p->phase, "Running") && p->ready >= p->total ? T->sel : 0xe0a030);
		any = 1;
	}
	if (!any) pm_ui_info(u, _("目前沒有 Pod"), NULL);
	{
		const char *btn[] = { _("看日誌"), _("進到容器（終端機）") };
		int b = any ? pm_ui_buttons(u, btn, 2, -1) : -1;
		if (b >= 0) {
			for (int i = 0; i < kst.npod; i++) {
				if (strcmp(kst.pod[i].ns, w->ns) || strcmp(kst.pod[i].owner, w->name)) continue;
				if (b == 0) { pod_sel = i; log_text[0] = 0; pod_logs(c, &kst.pod[i]); go(u, P_POD); pm_ui_end(u); return; }
				char cmd[1200];
				snprintf(cmd, sizeof cmd, "pomelo-terminal -t '%s' -e sh -c 'KUBECONFIG=\"%s\" %s kubectl exec -it -n %s %s -- sh -c \"command -v bash >/dev/null && exec bash || exec sh\"; echo; read x'", kst.pod[i].name, c->kubeconfig, k3s_local() ? k3s_local() : "k3s", kst.pod[i].ns, kst.pod[i].name);
				pm_spawn(cmd);
				break;
			}
		}
	}
	pm_ui_end(u);
	/* 網址與服務 */
	if (ad.nsvc) {
		pm_ui_group(u, _("服務與網址"));
		for (int i = 0; i < ad.nsvc; i++)
			if (pm_ui_item(u, NULL, ad.svc[i].name, ad.svc[i].line, ad.svc[i].url[0] ? _("打開") : "", 0) && ad.svc[i].url[0]) pm_open(ad.svc[i].url);
		for (int i = 0; i < kst.ning; i++) {
			KIng *g = &kst.ing[i];
			if (strcmp(g->ns, w->ns)) continue;
			char url[300];
			snprintf(url, sizeof url, "http://%s", g->hosts[0] ? g->hosts : "localhost");
			url[strcspn(url, "、")] = 0;
			if (pm_ui_item(u, NULL, g->hosts[0] ? g->hosts : g->name, "Ingress", _("打開"), 0)) pm_open(url);
		}
		pm_ui_end(u);
	}
	/* 儲存 */
	if (ad.nvol) {
		pm_ui_group(u, _("儲存（資料放在哪）"));
		for (int i = 0; i < ad.nvol; i++) {
			DVol *v = &ad.vol[i];
			char det[200];
			snprintf(det, sizeof det, "%s　%s", v->size, v->sc);
			pm_ui_status(u, !strcmp(v->status, "Bound") ? PM_CHK_OK : PM_CHK_WARN, v->name, det, NULL, NULL);
		}
		pm_ui_end(u);
	}
	/* 快照 */
	pm_ui_group(u, _("快照"));
	int ns_shown = 0;
	for (int i = 0; i < nsnap; i++) {
		Snap *s = &snaps[i];
		if (strcmp(s->ns, ov_ref.ns) || strcmp(s->name, ov_ref.name)) continue;
		char tm[40], line[200];
		time_t tt = (time_t)s->time;
		strftime(tm, sizeof tm, "%Y-%m-%d %H:%M", localtime(&tt));
		snprintf(line, sizeof line, _("%s　%d 個磁碟區　副本數 %d"), tm, s->npvc, s->replicas);
		pm_ui_item(u, NULL, s->title[0] ? s->title : s->id, line, "", 0);
		const char *sb[] = { _("還原"), _("複製成新的應用"), _("刪除快照") };
		int bi = pm_ui_buttons(u, sb, 3, -1);
		if (bi >= 0) { Arg sa = { .i = i * 10 + bi }; snap_menu_act(&sa); if (page != P_APPD) { pm_ui_end(u); return; } }
		ns_shown++;
	}
	if (!ns_shown) pm_ui_info(u, _("還沒有快照"), _("快照＝存下現在的設定與資料，之後可以還原或複製出新的"));
	if (pm_ui_button(u, _("把現在的設定與資料存起來（磁碟區會多一份）"), _("建立快照"))) {
		ovf_mode = 0; ovf_pause = 1;
		time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm);
		strftime(ovf_title, sizeof ovf_title, "%m/%d %H:%M", &tm);
		go(u, P_OVFORM); pm_ui_end(u); return;
	}
	pm_ui_end(u);
	/* 動作 */
	pm_ui_group(u, _("動作"));
	if (pm_ui_button(u, _("做一個一模一樣的（可以連資料一起）"), _("複製"))) {
		ovf_mode = 1; ovf_data = ad.nvol > 0; ovf_pause = 1;
		snprintf(ovf_name, sizeof ovf_name, "%.40s-copy", ov_ref.name);
		go(u, P_OVFORM); pm_ui_end(u); return;
	}
	if (ov_del_pending) {
		pm_ui_note(u, _("要刪掉這個應用嗎？它的磁碟區和快照磁碟區會留著，要的話之後再到「儲存」刪。"));
		const char *btn[] = { _("取消"), _("刪除") };
		int b = pm_ui_buttons(u, btn, 2, -1);
		if (b == 0) ov_del_pending = 0;
		else if (b == 1) { Arg a = { .i = -2 }; wl_do(&a); ov_del_pending = 0; go(u, P_OVERVIEW); pm_ui_end(u); return; }
	} else {
		const char *btn[] = { _("重新啟動"), _("副本數 0（暫停）"), _("副本數 1"), _("副本數 2"), _("副本數 3"), _("刪除") };
		int n = strcmp(w->kind, "DaemonSet") && strcmp(w->kind, "Job") ? 6 : 1;
		int b = pm_ui_buttons(u, btn, n, -1);
		if (b == 0) { Arg a = { .i = -1 }; wl_do(&a); }
		else if (b >= 1 && b <= 4) { Arg a = { .i = b - 1 }; wl_do(&a); }
		else if (b == 5) ov_del_pending = 1;
	}
	pm_ui_end(u);
	if (status[0]) pm_ui_note(u, status);
}

static void build_ovform(PmUI *u)
{
	if (dash_back(u, ov_ref.name, P_APPD)) return;
	const char *titles[] = { _("建立快照"), _("複製"), _("從快照複製成新的應用"), _("從快照還原") };
	pm_ui_title(u, titles[ovf_mode], ov_ref.name);
	int has_pv = ovf_mode == 0 ? ad.nvol > 0 : ovf_mode == 1 ? ad.nvol > 0 : 1;
	if (ovf_mode == 0) {
		pm_ui_group(u, NULL);
		pm_ui_entry(u, _("快照名稱"), ovf_title, sizeof ovf_title, 0);
		if (has_pv) pm_ui_switch(u, _("先暫停應用再複製（資料較一致，複製完自動恢復）"), &ovf_pause);
		pm_ui_end(u);
		pm_ui_note(u, has_pv ? _("會把應用的設定存在這台電腦，並把每個磁碟區整份複製成一個新的磁碟區（多占一份空間）。資料庫這類正在寫入的資料，建議保持「先暫停」。") : _("這個應用沒有磁碟區，只存設定。"));
	} else if (ovf_mode == 1 || ovf_mode == 2) {
		pm_ui_group(u, NULL);
		pm_ui_entry(u, _("新應用的名稱（小寫英數與 -）"), ovf_name, sizeof ovf_name, 0);
		if (has_pv) {
			pm_ui_switch(u, _("連資料一起複製（關掉就是空的新磁碟區）"), &ovf_data);
			if (ovf_mode == 1 && ovf_data) pm_ui_switch(u, _("先暫停原本的應用再複製（資料較一致，複製完自動恢復）"), &ovf_pause);
		}
		pm_ui_end(u);
		pm_ui_note(u, _("標籤、Service、磁碟區的名字都會換成新的，兩邊不會搶流量。設定檔（ConfigMap）、密碼（Secret）是共用的；對外的埠在新應用上改成叢集內部用。"));
	} else {
		pm_ui_note(u, _("會先暫停這個應用，把快照的資料整份倒回原本的磁碟區（原本的內容會被蓋掉），再恢復。"));
	}
	pm_ui_group(u, NULL);
	const char *go_label[] = { _("建立快照"), _("開始複製"), _("開始複製"), _("還原") };
	const char *btn[] = { _("取消"), go_label[ovf_mode] };
	int b = pm_ui_buttons(u, btn, 2, -1);
	pm_ui_end(u);
	if (b == 0) { go(u, P_APPD); return; }
	if (b == 1) {
		if (ovf_mode == 1 || ovf_mode == 2) {
			if (!valid_dns(ovf_name)) { snprintf(status, sizeof status, "%s", _("名稱只能用小寫英文、數字和 -，不能以 - 開頭或結尾")); return; }
			if (ovf_mode == 1 && !strcmp(ovf_name, ov_ref.name)) { snprintf(status, sizeof status, "%s", _("要跟原本的不一樣")); return; }
		}
		status[0] = 0;
		if (ovf_mode == 0) ovt_start(_("建立快照"), snapshot_thread);
		else if (ovf_mode == 3) ovt_start(_("還原"), restore_thread);
		else ovt_start(_("複製"), clone_thread);
		go(u, P_OVTASK);
		return;
	}
	if (status[0]) pm_ui_note(u, status);
}

static void build_ovtask(PmUI *u)
{
	if (!ovt_running && dash_back(u, ov_ref.name, P_APPD)) { kube_refresh_start(cc()); snaps_refresh(cc()); return; }
	pm_ui_title(u, ovt_title, ov_ref.name);
	if (ovt_running) pm_ui_hero(u, PM_CHK_SKIP, _("進行中…"), _("磁碟區大的話要一會兒，視窗可以先放著"), NULL);
	else pm_ui_hero(u, ovt_ok ? PM_CHK_OK : PM_CHK_BAD, ovt_ok ? _("完成") : _("失敗了"), ovt_ok ? NULL : _("看下面的紀錄"), NULL);
	pthread_mutex_lock(&ovt_mu);
	char copy[sizeof ovt_log];
	snprintf(copy, sizeof copy, "%s", ovt_log);
	pthread_mutex_unlock(&ovt_mu);
	pm_ui_space(u, 8);
	pm_ui_note(u, copy[0] ? copy : _("（還沒有）"));
	if (!ovt_running && ovf_mode >= 1 && ovf_mode <= 2 && ovt_ok) {
		pm_ui_group(u, NULL);
		if (pm_ui_button(u, ovf_name, _("到總覽看新的應用"))) { kube_refresh_start(cc()); go(u, P_OVERVIEW); pm_ui_end(u); return; }
		pm_ui_end(u);
	}
}
